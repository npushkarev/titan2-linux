// SPDX-License-Identifier: GPL-2.0-only
/*
 * MT6878 LVTS thermal monitor and MCUPM CPU clock kernel interface for Titan 2.
 *
 * Replaces direct /dev/mem MMIO mapping from user-space titan2-thermald on
 * kernels without CONFIG_THERMAL / CONFIG_CPU_FREQ. LVTS registers are strictly
 * read-only; MCUPM writes are strictly limited to PERF0 (A55) and PERF1 (A78)
 * quantized against the firmware's own OPP LUTs.
 */
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>

#include "lvts-core.h"

#define DRIVER_NAME	"titan2-thermal"
#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");
#define FROZEN_MS	10000

struct titan2_thermal {
	struct device *dev;
	struct mutex lock; /* serializes LVTS stall tracking and MCUPM clock writes */
	void __iomem *lvts_soc;
	void __iomem *lvts_cpu;
	void __iomem *dvfs0;
	void __iomem *dvfs1;
	struct titan2_lvts_cal cal;
	bool calibrated;
	u32 lut_a55[TITAN2_DVFS_LUT0_MAX];
	u32 lut_a78[TITAN2_DVFS_LUT1_MAX];
	int lut_a55_n;
	int lut_a78_n;
	u32 last_a78_khz;
	u32 last_a55_khz;
	u16 last_raw[TITAN2_LVTS_GUARDED_SENSORS];
	unsigned long last_moved_jiffies;
	bool raw_seeded;
#ifdef CONFIG_THERMAL
	struct thermal_zone_device *tz;
#endif
#ifdef CONFIG_CPU_FREQ
	struct cpufreq_frequency_table freq_table_a55[TITAN2_DVFS_LUT0_MAX + 1];
	struct cpufreq_frequency_table freq_table_a78[TITAN2_DVFS_LUT1_MAX + 1];
	bool cpufreq_registered;
#endif
};

static struct platform_device *titan2_thermal_pdev;
#ifdef CONFIG_CPU_FREQ
static struct titan2_thermal *g_thermal;

static bool enable_cpufreq = true;
module_param(enable_cpufreq, bool, 0444);
MODULE_PARM_DESC(enable_cpufreq, "Register native Linux cpufreq policies for A55 and A78");
#endif

static void __iomem *lvts_tc_base(struct titan2_thermal *t, int tc_idx)
{
	u32 phys = titan2_lvts_tcs[tc_idx].base;

	if ((phys & ~0xfffU) == TITAN2_LVTS_BANK_CPU_BASE)
		return t->lvts_cpu + (phys - TITAN2_LVTS_BANK_CPU_BASE);
	return t->lvts_soc + (phys - TITAN2_LVTS_BANK_SOC_BASE);
}

static int mcupm_write_perf(struct titan2_thermal *t, u32 off, u32 khz)
{
	if (!titan2_mcupm_write_allowed(off))
		return -EACCES;
	writel(khz, t->dvfs0 + off);
	return 0;
}

static int apply_clocks_locked(struct titan2_thermal *t, u32 want_a78, u32 want_a55,
			       bool force)
{
	u32 a78 = 0;
	u32 a55 = 0;
	int ret = 0;

	if (want_a78) {
		if (want_a78 < TITAN2_DVFS_MIN_KHZ || want_a78 > TITAN2_DVFS_MAX_A78_KHZ)
			return -EINVAL;
		a78 = titan2_mcupm_select_lut_khz(t->lut_a78, t->lut_a78_n, want_a78);
		if (!a78)
			return -EINVAL;
	}
	if (want_a55) {
		if (want_a55 < TITAN2_DVFS_MIN_KHZ || want_a55 > TITAN2_DVFS_MAX_A55_KHZ)
			return -EINVAL;
		a55 = titan2_mcupm_select_lut_khz(t->lut_a55, t->lut_a55_n, want_a55);
		if (!a55)
			return -EINVAL;
	}
	if (a78 && (force || a78 != t->last_a78_khz)) {
		ret = mcupm_write_perf(t, TITAN2_DVFS_PERF1_OFF, a78);
		if (ret)
			return ret;
		t->last_a78_khz = a78;
	}
	if (a55 && (force || a55 != t->last_a55_khz)) {
		ret = mcupm_write_perf(t, TITAN2_DVFS_PERF0_OFF, a55);
		if (ret)
			return ret;
		t->last_a55_khz = a55;
	}
	return 0;
}

static int read_hottest_locked(struct titan2_thermal *t, int *out_mc)
{
	int tc_idx, j, s = 0, big = 0;
	int best = INT_MIN;
	bool moved = false;

	if (!t->calibrated)
		return -ENODEV;

	for (tc_idx = 0; tc_idx < TITAN2_LVTS_GUARDED_TCS; tc_idx++) {
		void __iomem *base = lvts_tc_base(t, tc_idx);
		u32 protctl = readl(base + TITAN2_LVTS_PROTCTL);
		u32 monctl0 = readl(base + TITAN2_LVTS_MONCTL0);

		if ((protctl & 0xffffU) || !(monctl0 & 0xfU))
			return -EIO;
		for (j = 0; j < titan2_lvts_tcs[tc_idx].sensor_count; j++, s++) {
			u32 raw = readl(base + TITAN2_LVTS_MSR0 + 4 * j) & 0xffffU;
			int mc;

			if (!t->raw_seeded || raw != t->last_raw[s])
				moved = true;
			t->last_raw[s] = (u16)raw;
			if (!raw || !t->cal.coef[s])
				continue;
			mc = titan2_lvts_raw_to_mc(t->cal.coef[s], raw, t->cal.golden);
			if (mc < -20000 || mc > 130000)
				continue;
			if (mc > best)
				best = mc;
			if (s < TITAN2_LVTS_BIG_SENSORS)
				big++;
		}
	}

	if (!t->raw_seeded || moved) {
		t->raw_seeded = true;
		t->last_moved_jiffies = jiffies;
	} else if (time_after_eq(jiffies, t->last_moved_jiffies + msecs_to_jiffies(FROZEN_MS))) {
		return -EIO;
	}

	if (big < TITAN2_LVTS_BIG_SENSORS / 2 || best == INT_MIN)
		return -EIO;
	*out_mc = best;
	return 0;
}

static ssize_t calibrated_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", t->calibrated ? 1 : 0);
}
static DEVICE_ATTR_RO(calibrated);

static ssize_t golden_mc_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", t->cal.golden * 500);
}
static DEVICE_ATTR_RO(golden_mc);

static ssize_t temp_max_mc_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	int mc, ret;

	mutex_lock(&t->lock);
	ret = read_hottest_locked(t, &mc);
	mutex_unlock(&t->lock);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%d\n", mc);
}
static DEVICE_ATTR_RO(temp_max_mc);

static ssize_t temps_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	int tc_idx, j, s = 0, len = 0;

	for (tc_idx = 0; tc_idx < TITAN2_LVTS_NTCS; tc_idx++) {
		void __iomem *base = lvts_tc_base(t, tc_idx);

		for (j = 0; j < titan2_lvts_tcs[tc_idx].sensor_count; j++, s++) {
			u32 raw = readl(base + TITAN2_LVTS_MSR0 + 4 * j) & 0xffffU;
			int mc = (raw && t->cal.coef[s]) ?
				 titan2_lvts_raw_to_mc(t->cal.coef[s], raw, t->cal.golden) : 0;

			len += sysfs_emit_at(buf, len, "%s %d\n", titan2_lvts_names[s], mc);
		}
	}
	return len;
}
static DEVICE_ATTR_RO(temps);

static ssize_t a78_cur_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", readl(t->dvfs1 + TITAN2_DVFS_CUR_KHZ_B_OFF));
}
static DEVICE_ATTR_RO(a78_cur_khz);

static ssize_t a55_cur_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", readl(t->dvfs1 + TITAN2_DVFS_CUR_KHZ_L_OFF));
}
static DEVICE_ATTR_RO(a55_cur_khz);

static ssize_t dsu_cur_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", readl(t->dvfs1 + TITAN2_DVFS_CUR_KHZ_DSU_OFF));
}
static DEVICE_ATTR_RO(dsu_cur_khz);

static ssize_t a78_target_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", readl(t->dvfs0 + TITAN2_DVFS_PERF1_OFF));
}

static ssize_t a78_target_khz_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	u32 khz;
	int ret;

	ret = kstrtou32(buf, 0, &khz);
	if (ret)
		return ret;
	mutex_lock(&t->lock);
	ret = apply_clocks_locked(t, khz, 0, true);
	mutex_unlock(&t->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(a78_target_khz);

static ssize_t a55_target_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", readl(t->dvfs0 + TITAN2_DVFS_PERF0_OFF));
}

static ssize_t a55_target_khz_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	u32 khz;
	int ret;

	ret = kstrtou32(buf, 0, &khz);
	if (ret)
		return ret;
	mutex_lock(&t->lock);
	ret = apply_clocks_locked(t, 0, khz, true);
	mutex_unlock(&t->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(a55_target_khz);

static ssize_t clocks_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u %u %u %u\n",
			  readl(t->dvfs0 + TITAN2_DVFS_PERF1_OFF),
			  readl(t->dvfs0 + TITAN2_DVFS_PERF0_OFF),
			  readl(t->dvfs1 + TITAN2_DVFS_CUR_KHZ_B_OFF),
			  readl(t->dvfs1 + TITAN2_DVFS_CUR_KHZ_L_OFF));
}

static ssize_t clocks_khz_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	unsigned int a78, a55;
	int ret;

	if (sscanf(buf, "%u %u", &a78, &a55) != 2)
		return -EINVAL;
	mutex_lock(&t->lock);
	ret = apply_clocks_locked(t, a78, a55, false);
	mutex_unlock(&t->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(clocks_khz);

static ssize_t safe_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&t->lock);
	ret = apply_clocks_locked(t, TITAN2_DVFS_SAFE_A78_KHZ, TITAN2_DVFS_SAFE_A55_KHZ, true);
	mutex_unlock(&t->lock);
	return ret ?: count;
}
static DEVICE_ATTR_WO(safe);

static ssize_t format_lut(const u32 *lut, int n, char *buf)
{
	int i, len = 0;

	for (i = 0; i < n; i++)
		len += sysfs_emit_at(buf, len, "%s%u", i ? " " : "", (lut[i] & 0xfffU) * 1000U);
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

static ssize_t lut_a78_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return format_lut(t->lut_a78, t->lut_a78_n, buf);
}
static DEVICE_ATTR_RO(lut_a78_khz);

static ssize_t lut_a55_khz_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);

	return format_lut(t->lut_a55, t->lut_a55_n, buf);
}
static DEVICE_ATTR_RO(lut_a55_khz);

static struct attribute *titan2_thermal_attrs[] = {
	&dev_attr_calibrated.attr,
	&dev_attr_golden_mc.attr,
	&dev_attr_temp_max_mc.attr,
	&dev_attr_temps.attr,
	&dev_attr_a78_cur_khz.attr,
	&dev_attr_a55_cur_khz.attr,
	&dev_attr_dsu_cur_khz.attr,
	&dev_attr_a78_target_khz.attr,
	&dev_attr_a55_target_khz.attr,
	&dev_attr_clocks_khz.attr,
	&dev_attr_safe.attr,
	&dev_attr_lut_a78_khz.attr,
	&dev_attr_lut_a55_khz.attr,
	NULL,
};
ATTRIBUTE_GROUPS(titan2_thermal);

static int load_calibration(struct titan2_thermal *t)
{
	struct device_node *chosen;
	const u32 *prop;
	int prop_len, tc_idx, ok = 0;
	u32 fuses[TITAN2_LVTS_FUSE_WORDS];

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;
	prop = of_get_property(chosen, "atag,devinfo", &prop_len);
	if (!prop || prop_len < 8) {
		of_node_put(chosen);
		return -ENODEV;
	}
	if (titan2_lvts_parse_devinfo(prop, (size_t)prop_len / 4U, fuses)) {
		of_node_put(chosen);
		return -EINVAL;
	}
	of_node_put(chosen);

	titan2_lvts_compute_cal(fuses, &t->cal);
	for (tc_idx = 0; tc_idx < TITAN2_LVTS_GUARDED_TCS; tc_idx++) {
		u32 have = readl(lvts_tc_base(t, tc_idx) + TITAN2_LVTS_PROTTC);

		if (titan2_lvts_check_prottc(&t->cal, tc_idx, have))
			ok++;
		else
			dev_warn(t->dev, "LVTS TC%d PROTTC %#x mismatches fuses\n", tc_idx, have);
	}
	t->calibrated = (ok == TITAN2_LVTS_GUARDED_TCS);
	return t->calibrated ? 0 : -EINVAL;
}

static int read_luts(struct titan2_thermal *t)
{
	u32 scaling = readl(t->dvfs1 + TITAN2_DVFS_SCALING_OFF);
	u32 hw0 = readl(t->dvfs0 + TITAN2_DVFS_HW0_OFF);
	u32 hw1 = readl(t->dvfs0 + TITAN2_DVFS_HW1_OFF);
	u32 lut0_top = readl(t->dvfs0 + TITAN2_DVFS_LUT0_OFF);
	u32 lut1_top = readl(t->dvfs0 + TITAN2_DVFS_LUT1_OFF);
	u32 prev;
	int i;

	if (!titan2_mcupm_check_dvfs(scaling, hw0, hw1, lut0_top, lut1_top)) {
		dev_err(t->dev, "MCUPM DVFS check failed: scaling=%#x hw=%#x,%#x top=%u,%u\n",
			scaling, hw0, hw1, lut0_top & 0xfffU, lut1_top & 0xfffU);
		return -ENODEV;
	}
	prev = 0;
	for (i = 0; i < TITAN2_DVFS_LUT0_MAX; i++) {
		u32 v = readl(t->dvfs0 + TITAN2_DVFS_LUT0_OFF + 4 * i);
		u32 mhz = v & 0xfffU;

		if (!mhz || mhz == prev)
			break;
		t->lut_a55[i] = v;
		prev = mhz;
	}
	t->lut_a55_n = i;

	prev = 0;
	for (i = 0; i < TITAN2_DVFS_LUT1_MAX; i++) {
		u32 v = readl(t->dvfs0 + TITAN2_DVFS_LUT1_OFF + 4 * i);
		u32 mhz = v & 0xfffU;

		if (!mhz || mhz == prev)
			break;
		t->lut_a78[i] = v;
		prev = mhz;
	}
	t->lut_a78_n = i;
	return (t->lut_a55_n > 0 && t->lut_a78_n > 0) ? 0 : -ENODEV;
}

#ifdef CONFIG_HWMON
static int lvts_read_sensor_mc(struct titan2_thermal *t, int idx, int *out_mc)
{
	int tc_idx;

	if (idx < 0 || idx >= TITAN2_LVTS_GUARDED_SENSORS)
		return -EINVAL;
	if (!t->calibrated || !t->cal.coef[idx])
		return -ENODEV;
	for (tc_idx = 0; tc_idx < TITAN2_LVTS_GUARDED_TCS; tc_idx++) {
		int start = titan2_lvts_tcs[tc_idx].sensor_start;
		int count = titan2_lvts_tcs[tc_idx].sensor_count;

		if (idx >= start && idx < start + count) {
			void __iomem *base = lvts_tc_base(t, tc_idx);
			u32 raw = readl(base + TITAN2_LVTS_MSR0 + 4 * (idx - start)) & 0xffffU;

			if (!raw)
				return -EIO;
			*out_mc = titan2_lvts_raw_to_mc(t->cal.coef[idx], raw, t->cal.golden);
			return 0;
		}
	}
	return -EINVAL;
}

static umode_t titan2_hwmon_is_visible(const void *drvdata, enum hwmon_sensor_types type,
				       u32 attr, int channel)
{
	if (type != hwmon_temp || channel < 0 || channel >= TITAN2_LVTS_GUARDED_SENSORS)
		return 0;
	if (attr == hwmon_temp_input || attr == hwmon_temp_label)
		return 0444;
	return 0;
}

static int titan2_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			     u32 attr, int channel, long *val)
{
	struct titan2_thermal *t = dev_get_drvdata(dev);
	int mc, ret;

	if (type != hwmon_temp || attr != hwmon_temp_input)
		return -EOPNOTSUPP;
	ret = lvts_read_sensor_mc(t, channel, &mc);
	if (ret)
		return ret;
	*val = mc;
	return 0;
}

static int titan2_hwmon_read_string(struct device *dev, enum hwmon_sensor_types type,
				    u32 attr, int channel, const char **str)
{
	if (type != hwmon_temp || attr != hwmon_temp_label ||
	    channel < 0 || channel >= TITAN2_LVTS_GUARDED_SENSORS)
		return -EOPNOTSUPP;
	*str = titan2_lvts_names[channel];
	return 0;
}

static const struct hwmon_ops titan2_hwmon_ops = {
	.is_visible = titan2_hwmon_is_visible,
	.read = titan2_hwmon_read,
	.read_string = titan2_hwmon_read_string,
};

static const struct hwmon_channel_info * const titan2_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL, HWMON_T_INPUT | HWMON_T_LABEL,
			   HWMON_T_INPUT | HWMON_T_LABEL),
	NULL,
};

static const struct hwmon_chip_info titan2_hwmon_chip = {
	.ops = &titan2_hwmon_ops,
	.info = titan2_hwmon_info,
};
#endif

#ifdef CONFIG_THERMAL
static int titan2_tz_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct titan2_thermal *t = thermal_zone_device_priv(tz);
	int ret;

	mutex_lock(&t->lock);
	ret = read_hottest_locked(t, temp);
	mutex_unlock(&t->lock);
	return ret;
}

static const struct thermal_zone_device_ops titan2_tz_ops = {
	.get_temp = titan2_tz_get_temp,
};

static const struct thermal_trip titan2_tz_trips[] = {
	{ .temperature = 80000, .hysteresis = 2000, .type = THERMAL_TRIP_PASSIVE },
	{ .temperature = 85000, .hysteresis = 2000, .type = THERMAL_TRIP_PASSIVE },
	{ .temperature = 90000, .hysteresis = 2000, .type = THERMAL_TRIP_PASSIVE },
	{ .temperature = 95000, .hysteresis = 2000, .type = THERMAL_TRIP_PASSIVE },
	{ .temperature = 115000, .hysteresis = 2000, .type = THERMAL_TRIP_CRITICAL },
};
#endif

#ifdef CONFIG_CPU_FREQ
static void build_freq_table(const u32 *lut, int n, struct cpufreq_frequency_table *tbl)
{
	int i;

	for (i = 0; i < n; i++) {
		tbl[i].driver_data = (u32)i;
		tbl[i].frequency = (lut[i] & 0xfffU) * 1000U;
	}
	tbl[n].frequency = CPUFREQ_TABLE_END;
}

static int titan2_cpufreq_init(struct cpufreq_policy *policy)
{
	struct titan2_thermal *t = g_thermal;
	int c;

	if (!t || policy->cpu >= 8)
		return -ENODEV;
	if (policy->cpu < 4) {
		for (c = 0; c < 4; c++)
			if (cpu_possible(c))
				cpumask_set_cpu(c, policy->cpus);
		policy->freq_table = t->freq_table_a55;
	} else {
		for (c = 4; c < 8; c++)
			if (cpu_possible(c))
				cpumask_set_cpu(c, policy->cpus);
		policy->freq_table = t->freq_table_a78;
	}
	policy->driver_data = t;
	policy->cpuinfo.transition_latency = 500000;
	policy->fast_switch_possible = true;
	return 0;
}

static unsigned int titan2_cpufreq_get(unsigned int cpu)
{
	struct titan2_thermal *t = g_thermal;

	if (!t || cpu >= 8)
		return 0;
	return readl(t->dvfs1 + (cpu < 4 ? TITAN2_DVFS_CUR_KHZ_L_OFF : TITAN2_DVFS_CUR_KHZ_B_OFF));
}

static int titan2_cpufreq_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	struct titan2_thermal *t = policy->driver_data;
	u32 freq = policy->freq_table[index].frequency;
	u32 off = policy->cpu < 4 ? TITAN2_DVFS_PERF0_OFF : TITAN2_DVFS_PERF1_OFF;

	return mcupm_write_perf(t, off, freq);
}

static unsigned int titan2_cpufreq_fast_switch(struct cpufreq_policy *policy,
					       unsigned int target_freq)
{
	struct titan2_thermal *t = policy->driver_data;
	int idx = cpufreq_table_find_index_dl(policy, target_freq, false);
	u32 freq = policy->freq_table[idx].frequency;
	u32 off = policy->cpu < 4 ? TITAN2_DVFS_PERF0_OFF : TITAN2_DVFS_PERF1_OFF;

	if (mcupm_write_perf(t, off, freq))
		return 0;
	return freq;
}

static struct cpufreq_driver titan2_cpufreq_driver = {
	.name = "titan2-mcupm",
	.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_NEED_INITIAL_FREQ_CHECK,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = titan2_cpufreq_target_index,
	.fast_switch = titan2_cpufreq_fast_switch,
	.get = titan2_cpufreq_get,
	.init = titan2_cpufreq_init,
};
#endif

static int titan2_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *lvts_np;
	struct titan2_thermal *t;
	int ret, mc = 0;

	lvts_np = of_find_node_by_path("/soc/lvts@10315000");
	if (!lvts_np || !of_device_is_compatible(lvts_np, "mediatek,mt6878-lvts")) {
		of_node_put(lvts_np);
		return -ENODEV;
	}
	of_node_put(lvts_np);

	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	t->dev = dev;
	ret = devm_mutex_init(dev, &t->lock);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, t);

	t->lvts_soc = devm_ioremap(dev, TITAN2_LVTS_BANK_SOC_BASE, SZ_4K);
	t->lvts_cpu = devm_ioremap(dev, TITAN2_LVTS_BANK_CPU_BASE, SZ_4K);
	t->dvfs0 = devm_ioremap(dev, TITAN2_DVFS_PAGE0_BASE, SZ_4K);
	t->dvfs1 = devm_ioremap(dev, TITAN2_DVFS_PAGE1_BASE, SZ_4K);
	if (!t->lvts_soc || !t->lvts_cpu || !t->dvfs0 || !t->dvfs1)
		return -ENOMEM;

	ret = read_luts(t);
	if (ret)
		return ret;
	ret = load_calibration(t);
	if (ret)
		dev_warn(dev, "LVTS calibration failed (%d); only safe clocks allowed\n", ret);

	mutex_lock(&t->lock);
	read_hottest_locked(t, &mc);
	mutex_unlock(&t->lock);

#ifdef CONFIG_HWMON
	if (t->calibrated) {
		struct device *hdev = devm_hwmon_device_register_with_info(dev, "titan2_lvts", t,
									   &titan2_hwmon_chip,
									   NULL);
		if (IS_ERR(hdev))
			dev_warn(dev, "hwmon registration failed (%ld)\n", PTR_ERR(hdev));
	}
#endif

#ifdef CONFIG_THERMAL
	if (t->calibrated) {
		t->tz = thermal_zone_device_register_with_trips("titan2-soc", titan2_tz_trips,
								ARRAY_SIZE(titan2_tz_trips), t,
								&titan2_tz_ops, NULL, 1000, 0);
		if (IS_ERR(t->tz)) {
			dev_warn(dev, "thermal zone registration failed (%ld)\n", PTR_ERR(t->tz));
			t->tz = NULL;
		} else {
			thermal_zone_device_enable(t->tz);
		}
	}
#endif

#ifdef CONFIG_CPU_FREQ
	if (enable_cpufreq) {
		build_freq_table(t->lut_a55, t->lut_a55_n, t->freq_table_a55);
		build_freq_table(t->lut_a78, t->lut_a78_n, t->freq_table_a78);
		g_thermal = t;
		ret = cpufreq_register_driver(&titan2_cpufreq_driver);
		if (ret) {
			dev_warn(dev, "cpufreq driver registration failed (%d)\n", ret);
			g_thermal = NULL;
		} else {
			t->cpufreq_registered = true;
		}
	}
#endif

	dev_info(dev, "MT6878 LVTS (%s, golden=%d.%dC, max=%d mC) + MCUPM (%d/%d OPPs) ready\n",
		 t->calibrated ? "calibrated" : "UNCALIBRATED",
		 t->cal.golden / 2, (t->cal.golden % 2) * 5, mc,
		 t->lut_a78_n, t->lut_a55_n);
	return 0;
}

static void titan2_thermal_remove(struct platform_device *pdev)
{
	struct titan2_thermal *t = platform_get_drvdata(pdev);

#ifdef CONFIG_CPU_FREQ
	if (t->cpufreq_registered) {
		cpufreq_unregister_driver(&titan2_cpufreq_driver);
		t->cpufreq_registered = false;
		g_thermal = NULL;
	}
#endif
#ifdef CONFIG_THERMAL
	if (t->tz) {
		thermal_zone_device_unregister(t->tz);
		t->tz = NULL;
	}
#endif
	mutex_lock(&t->lock);
	apply_clocks_locked(t, TITAN2_DVFS_SAFE_A78_KHZ, TITAN2_DVFS_SAFE_A55_KHZ, true);
	mutex_unlock(&t->lock);
}

static void titan2_thermal_shutdown(struct platform_device *pdev)
{
	struct titan2_thermal *t = platform_get_drvdata(pdev);

	mutex_lock(&t->lock);
	apply_clocks_locked(t, TITAN2_DVFS_SAFE_A78_KHZ, TITAN2_DVFS_SAFE_A55_KHZ, true);
	mutex_unlock(&t->lock);
}

static struct platform_driver titan2_thermal_driver = {
	.probe = titan2_thermal_probe,
	.remove = titan2_thermal_remove,
	.shutdown = titan2_thermal_shutdown,
	.driver = {
		.name = DRIVER_NAME,
		.dev_groups = titan2_thermal_groups,
	},
};

static bool right_device(void)
{
	struct device_node *root = of_find_node_by_path("/");
	const char *serial = NULL;
	bool ok;

	if (!root)
		return false;
	of_property_read_string(root, "unihertz,reviewed-device-serial", &serial);
	ok = serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	return ok;
}

static int __init titan2_thermal_init(void)
{
	const struct platform_device_info info = {
		.name = DRIVER_NAME,
		.id = PLATFORM_DEVID_NONE,
	};
	int ret;

	if (!right_device())
		return -ENODEV;
	ret = platform_driver_register(&titan2_thermal_driver);
	if (ret)
		return ret;
	titan2_thermal_pdev = platform_device_register_full(&info);
	if (IS_ERR(titan2_thermal_pdev)) {
		ret = PTR_ERR(titan2_thermal_pdev);
		platform_driver_unregister(&titan2_thermal_driver);
		return ret;
	}
	if (!titan2_thermal_pdev->dev.driver) {
		platform_device_unregister(titan2_thermal_pdev);
		platform_driver_unregister(&titan2_thermal_driver);
		return -ENODEV;
	}
	return 0;
}

static void __exit titan2_thermal_exit(void)
{
	platform_device_unregister(titan2_thermal_pdev);
	platform_driver_unregister(&titan2_thermal_driver);
}

module_init(titan2_thermal_init);
module_exit(titan2_thermal_exit);

MODULE_DESCRIPTION("Titan 2 MT6878 LVTS thermal sensors and MCUPM CPU clock sysfs driver");
MODULE_LICENSE("GPL");
