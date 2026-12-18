#!/usr/bin/env python3
# Applies the mechanical 6.1 -> 7.2 edits to a fresh copy of the vendor CCCI sources.
# kernel/build.sh runs it, then port2.py. Run with: python3 -I port.py VENDOR_ROOT OUT_DIR COMPAT_DIR
import pathlib, re, shutil, sys
vendor, out, compat = map(pathlib.Path, sys.argv[1:4])
base = out / 'drivers/misc/mediatek'
if out.exists():
    shutil.rmtree(out)
base.mkdir(parents=True)
for m in ('eccci', 'ccci_util', 'ccmni'):
    shutil.copytree(vendor / 'drivers/misc/mediatek' / m, base / m)
(base / 'include').mkdir()
shutil.copytree(vendor / 'drivers/misc/mediatek/include/mt-plat', base / 'include/mt-plat')
stubs = out / 'stubs'
(stubs / 'soc/mediatek').mkdir(parents=True)
for h in ('emi.h', 'smpu.h'):
    shutil.copy(vendor / 'include/soc/mediatek' / h, stubs / 'soc/mediatek')
for h in ('rps_perf.h', 'slbc_ops.h'):
    (stubs / h).write_text('/* empty: feature dropped for the compile probe */\n')
(stubs / 'linux').mkdir()
(stubs / 'linux/of_gpio.h').write_text('''#ifndef PROBE_OF_GPIO_H
#define PROBE_OF_GPIO_H
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/of.h>
/* of_gpio.h left the tree. The vendor code only reads a pin, so find its number and claim nothing. */
static inline int of_get_named_gpio(const struct device_node *np, const char *n, int i)
{
	struct of_phandle_args a;
	struct gpio_device *g;
	int base, ret;

	ret = of_parse_phandle_with_args(np, n, "#gpio-cells", i, &a);
	if (ret)
		return ret;
	g = gpio_device_find_by_fwnode(of_fwnode_handle(a.np));
	of_node_put(a.np);
	if (!g)
		return -EPROBE_DEFER;
	base = gpio_device_get_base(g);
	gpio_device_put(g);
	return base + a.args[0];
}
#endif
''')
shutil.copy(compat / 'ccci-compat-7.2.h', stubs / 'ccci-compat-7.2.h')

def sub(rel, pat, rep, count=0, flags=0):
    p = base / rel
    s = p.read_text(errors='surrogateescape')
    n, k = re.subn(pat, rep, s, count=count, flags=flags)
    if k == 0:
        raise SystemExit(f'no match in {rel}: {pat}')
    p.write_text(n, errors='surrogateescape')
    return k

# class_create(THIS_MODULE, name)
for rel in ('eccci/ccci_core.c', 'ccci_util/ccci_util_pin_broadcast.c', 'ccci_util/ccci_util_broadcast.c'):
    sub(rel, r'class_create\(THIS_MODULE,\s*', 'class_create(')
# hrtimer_init + .function = -> hrtimer_setup
sub('eccci/hif/ccci_dpmaif_com.c',
    r'hrtimer_init\(&txq->txq_done_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL\);\s*txq->txq_done_timer\.function = txq_done_timer_action;',
    'hrtimer_setup(&txq->txq_done_timer, txq_done_timer_action, CLOCK_MONOTONIC, HRTIMER_MODE_REL);')
sub('eccci/port/port_smem.c',
    r'hrtimer_init\(&smem_port->notify_timer,\s*CLOCK_MONOTONIC, HRTIMER_MODE_REL\);\s*smem_port->notify_timer\.function = smem_tx_timer_func;',
    'hrtimer_setup(&smem_port->notify_timer, smem_tx_timer_func, CLOCK_MONOTONIC, HRTIMER_MODE_REL);')
# skb frag page
sub('eccci/hif/ccci_dpmaif_com.c',
    r'__skb_frag_set_page\(frag, page\);\s*skb_frag_off_set\(frag, first_offset\);\s*skb_frag_size_set\(frag, first_size\);',
    'skb_frag_fill_page_desc(frag, page, first_offset, first_size);')
# dma_set_max_seg_size() returns void
sub('eccci/hif/ccci_dpmaif_com.c',
    r'if \(dma_set_max_seg_size\(dev, UINT_MAX\)\)\s*CCCI_ERROR_LOG\(0, TAG,\s*"\[%s\] warning: dma_set_max_seg_size\(\) fail\.\\n", __func__\);',
    'dma_set_max_seg_size(dev, UINT_MAX);')
# syscore ops
for rel, name in (('eccci/fsm/modem_sys1.c', 'ccci_modem'), ('eccci/hif/ccci_hif_cldma.c', 'ccci_cldma')):
    s = (base / rel).read_text(errors='surrogateescape')
    print(rel, re.findall(r'static struct syscore_ops \w+ = \{[^}]*\}', s))
sub('eccci/fsm/modem_sys1.c', r'int ccci_modem_syssuspend\(void\)', 'int ccci_modem_syssuspend(void *d)')
sub('eccci/fsm/modem_sys1.c', r'void ccci_modem_sysresume\(void\)', 'void ccci_modem_sysresume(void *d)')
sub('eccci/fsm/md_sys1_platform.h', r'int ccci_modem_syssuspend\(void\);', 'int ccci_modem_syssuspend(void *d);')
sub('eccci/fsm/md_sys1_platform.h', r'void ccci_modem_sysresume\(void\);', 'void ccci_modem_sysresume(void *d);')
sub('eccci/fsm/modem_sys1.c', r'static struct syscore_ops ccci_modem_sysops = \{', 'static const struct syscore_ops ccci_modem_sysops = {')
sub('eccci/fsm/modem_sys1.c', r'register_syscore_ops\(&ccci_modem_sysops\);',
    '{ static struct syscore s = { .ops = &ccci_modem_sysops }; register_syscore(&s); }')
# platform_driver.remove returns void
sub('eccci/fsm/md_sys1_platform.c', r'static int ccci_modem_remove\(struct platform_device \*dev\)\s*\{\s*return 0;\s*\}',
    'static void ccci_modem_remove(struct platform_device *dev)\n{\n}')
# en_flight_timeout lives under the DEVAPC feature
sub('eccci/fsm/ccci_fsm_ee.c', r'\t\tatomic_set\(&en_flight_timeout, 0\);\n', '')
# rps: drop the vendor-private set_rps_map call
sub('ccmni/ccmni.c', r'set_rps_map\(ccmni_ctl_blk->ccmni_inst\[i\]->dev->_rx, value\);', ';')
sub('ccmni/ccmni.c', r'if \(g_init_rps_value\)\s*set_rps_map\(dev->_rx, g_init_rps_value\);\s*else\s*set_rps_map\(dev->_rx, 0x0F\);', '')
# cldma syscore too
sub('eccci/hif/ccci_hif_cldma.c', r'static int ccci_cldma_syssuspend\(void\)', 'static int ccci_cldma_syssuspend(void *d)')
sub('eccci/hif/ccci_hif_cldma.c', r'static void ccci_cldma_sysresume\(void\)', 'static void ccci_cldma_sysresume(void *d)')
sub('eccci/hif/ccci_hif_cldma.c', r'static struct syscore_ops ccci_cldma_sysops = \{', 'static const struct syscore_ops ccci_cldma_sysops = {')
sub('eccci/hif/ccci_hif_cldma.c', r'register_syscore_ops\(&ccci_cldma_sysops\);',
    '{ static struct syscore s = { .ops = &ccci_cldma_sysops }; register_syscore(&s); }')
# ccmni: plain receive path first, no workqueue GRO; the tcp_pacing sysctl is an Android tuning knob
sub('ccmni/ccmni.h', r'#define ENABLE_WQ_GRO', '/* #define ENABLE_WQ_GRO */')
sub('ccmni/ccmni.c', r'static struct ctl_table tcp_pacing_sysctl_root\[\] = \{.*?\n\};\n', '', flags=re.S)
sub('ccmni/ccmni.c', r'sysctl_header = register_sysctl_table\(tcp_pacing_sysctl_root\);', 'sysctl_header = register_sysctl("net", tcp_pacing_table);')
sub('ccmni/ccmni.c', r'(\.proc_handler\s*=\s*proc_dointvec_minmax,\n\s*\},\n)\s*\{\}\n', r'\1')
# swtp: SAR antenna-tuning EINT, gpio_set_debounce() is gone and the feature is not needed to boot
sub('eccci/port/ccci_swtp.c', r'gpio_set_debounce\(swtp_data\.gpiopin\[i\],\s*swtp_data\.setdebounce\[i\]\);', ';')
# mrdump (AEE minidump) is absent; the only caller registers the MDSS debug region with it
sub('eccci/fsm/ap_md_mem.c', r'if \(regions\[i\]\.id == SMEM_USER_RAW_MDSS_DBG\)\s*mrdump_mini_add_extra_file\([^;]*;', '')
# dpmaif calls ccmni_clr_flush_timer, which only exists with ENABLE_WQ_GRO
sub('eccci/hif/ccci_dpmaif_com.c', r'ccmni_clr_flush_timer\(\);', ';')
# Kbuild for the whole tree
(out / 'Kbuild').write_text('''# The vendor 6.1 CCCI stack against the R89 7.2 SDK. port.py and port2.py generate this tree.
export DEVICE_MODULES_PATH := $(src)
export CONFIG_MTK_ECCCI_DRIVER := m
export CONFIG_MTK_NET_CCMNI := m
export CONFIG_MTK_CCCI_DEVICES := y
export CONFIG_DEVICE_MODULES_MEDIATEK_MT6577_AUXADC := m
subdir-ccflags-y += -I$(src)/stubs -I$(src)/drivers/misc/mediatek/include -include $(src)/stubs/ccci-compat-7.2.h -DCONFIG_MTK_ECCCI_DRIVER_MODULE=1 -DCONFIG_MTK_NET_CCMNI_MODULE=1 -fmax-errors=0 -Wno-error
obj-m += drivers/misc/mediatek/ccci_util/
obj-m += drivers/misc/mediatek/ccmni/
obj-m += drivers/misc/mediatek/eccci/
''')
