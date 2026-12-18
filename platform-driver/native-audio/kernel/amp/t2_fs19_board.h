/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Titan 2: where the speaker amp sits, for the two modules that talk to it. Addresses: the device tree's i2c6 and pio
 * nodes, and pinctrl-mt6878.c for the GPIO29 fields.
 */
#ifndef T2_FS19_BOARD_H
#define T2_FS19_BOARD_H

#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>

#define T2_AMP_BUS_PATH "/soc/i2c@11e01000"
#define T2_AMP_NODE_PATH T2_AMP_BUS_PATH "/speaker_amp@34"
#define T2_AMP_ADDR 0x34
#define T2_AMP_REG_DEVID 0x03

#define T2_GPIO_BASE 0x10005000
#define T2_GPIO_DIR0 0x000
#define T2_GPIO_DO0 0x100
#define T2_GPIO_DIN0 0x200
#define T2_GPIO_MODE24 0x330
#define T2_SDZ_BIT BIT(29)
#define T2_SDZ_MODE_SHIFT 20

struct t2_sdz_state {
	u32 mode;
	bool output, driven_high, line_high;
};

/* Only reads: this runs before anything may touch GPIO29, which the display's node also names as an LCD bias. */
static inline int t2_sdz_read(struct t2_sdz_state *state)
{
	void __iomem *gpio = ioremap(T2_GPIO_BASE, SZ_4K);

	if (!gpio)
		return -ENOMEM;
	state->mode = (readl(gpio + T2_GPIO_MODE24) >> T2_SDZ_MODE_SHIFT) & 0xf;
	state->output = readl(gpio + T2_GPIO_DIR0) & T2_SDZ_BIT;
	state->driven_high = readl(gpio + T2_GPIO_DO0) & T2_SDZ_BIT;
	state->line_high = readl(gpio + T2_GPIO_DIN0) & T2_SDZ_BIT;
	iounmap(gpio);
	return 0;
}

static inline int t2_find_adapter(struct device *dev, void *data)
{
	struct i2c_adapter *found = i2c_verify_adapter(dev);

	if (!found)
		return 0;
	*(struct i2c_adapter **)data = found;
	return 1;
}

/* titan2-i2c6-dev keeps the adapter off the device tree on purpose, so only its parent's node leads to it. */
static inline struct i2c_adapter *t2_amp_adapter_get(void)
{
	struct device_node *np = of_find_node_by_path(T2_AMP_BUS_PATH);
	struct platform_device *bus = np ? of_find_device_by_node(np) : NULL;
	struct i2c_adapter *found = NULL;
	int nr;

	of_node_put(np);
	if (!bus)
		return NULL;
	device_for_each_child(&bus->dev, &found, t2_find_adapter);
	nr = found ? found->nr : -1;
	put_device(&bus->dev);
	return nr < 0 ? NULL : i2c_get_adapter(nr);
}

#endif
