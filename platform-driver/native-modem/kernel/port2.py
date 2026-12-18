#!/usr/bin/env python3
"""Runtime changes over the mechanical port: run port.py first, then this, on the same output tree."""
import pathlib, re, shutil, sys
out = pathlib.Path(sys.argv[1]); here = pathlib.Path(sys.argv[2])
base = out / 'drivers/misc/mediatek'

def sub(rel, pat, rep, count=0, flags=0):
    p = base / rel
    s = p.read_text(errors='surrogateescape')
    n, k = re.subn(pat, rep, s, count=count, flags=flags)
    if k == 0:
        raise SystemExit(f'no match in {rel}: {pat}')
    p.write_text(n, errors='surrogateescape')

# The modem's power domain, before the driver registers.
shutil.copy(here / 't2_md_power.c', base / 'eccci/fsm/t2_md_power.c')
sub('eccci/Makefile', r'(\s)fsm/md_sys1_platform\.o \\', r'\1fsm/md_sys1_platform.o \\\n\t\t\tfsm/t2_md_power.o \\')
sub('eccci/fsm/md_sys1_platform.c',
    r'(static int __init modem_cd_init\(void\)\s*\{\s*int ret;\s*)(ret = platform_driver_register\(&ccci_modem_driver\);)',
    r'\1ret = t2_md_power_attach();\n\tif (ret)\n\t\treturn ret;\n\n\t\2')
sub('eccci/fsm/md_sys1_platform.c', r'(static struct ccci_plat_ops md_cd_plat_ptr = \{)', r'\1')
sub('eccci/fsm/md_sys1_platform.c', r'#define TAG "mcd"', '#define TAG "mcd"\nint t2_md_power_attach(void);\nint t2_md_power_off(void);\nint t2_md_power_on(void);')
# The first start's power cycle, without going through runtime PM's counts.
sub('eccci/fsm/md_sys1_platform.c', r'ret = pm_runtime_put_sync\(&md->plat_dev->dev\);', 'ret = t2_md_power_off();')
sub('eccci/fsm/md_sys1_platform.c', r'ret = pm_runtime_get_sync\(&md->plat_dev->dev\);', 'ret = t2_md_power_on();')

# R89 has no PM_SLEEP, so wakeup_source_register() returns NULL and the calls on it do nothing.
for rel, field in (('eccci/fsm/ccci_fsm.c', r'ctl->wakelock'), ('eccci/port/port_proxy.c', r'port->rx_wakelock'),
                   ('eccci/fsm/modem_sys1.c', r'md->trm_wake_lock'), ('eccci/fsm/modem_sys1.c', r'md_info->peer_wake_lock')):
    sub(rel, r'if \(!' + field + r'\) \{\s*CCCI_ERROR_LOG\([^;]*;\s*return -1;\s*\}\s*', '')

# The same for the network device's wakeup source: its failure stops one ccmni block at init.
sub('ccmni/ccmni.c', r'if \(!ctlb->ccmni_wakelock\) \{[^}]*\}', '')

# Every CCIF access goes through a flag that only a real clock sets, and R89 has no clock provider, so
# writes vanish and reads give 0: the interrupt is never acknowledged and storms at a million a second.
# The gates are open, as measured, and the driver has a mode for clocks that run freely.
sub('eccci/hif/ccci_hif_ccif.c', r'ccif_ctrl->ccif_clk_free_run = 0;', 'ccif_ctrl->ccif_clk_free_run = 1;')

# Identity data must not reach the CCCI history log: these two flags copy port traffic into it.
sub('eccci/port/port_t.h', r'#define PORT_F_CH_TRAFFIC\s*\(1<<5\)', '#define PORT_F_CH_TRAFFIC\t0 /* (1<<5) would log traffic */')
sub('eccci/port/port_t.h', r'#define PORT_F_DUMP_RAW_DATA\s*\(1<<6\)', '#define PORT_F_DUMP_RAW_DATA\t0 /* (1<<6) would log payloads */')

# A bad frame or a modem crash hex-dumps port bytes and modem memory into /proc/ccci_dump: NVRAM writes and AT
# answers among them. Exception file, line and codes still reach the kernel log.
sub('ccci_util/ccci_private_log.c', r'(/\* parameter check \*/\s*)(if \(unlikely\(buf_type >= CCCI_DUMP_MAX\)\))',
    r'\1if (buf_type == CCCI_DUMP_MEM_DUMP)\n\t\treturn 0;\n\t\2')
# A wakeup report prints both addresses of the packet that woke the modem.
sub('eccci/hif/ccci_dpmaif_com.c', r'"%s %s %s %s %pI4->%pI4, %u->%u, ipid: 0x%04X, len: %u\\n",\s*time_str, is_rx \? "\[RX\]" : "\[TX\]", ip_ver, prot_str,\s*&iph->saddr, &iph->daddr, src_port',
    r'"%s %s %s %s %u->%u, ipid: 0x%04X, len: %u\\n",\n\t\t\ttime_str, is_rx ? "[RX]" : "[TX]", ip_ver, prot_str,\n\t\t\tsrc_port')
sub('eccci/hif/ccci_dpmaif_com.c', r'"%s %s %s %s %pI6->%pI6, %u->%u, len: %u\\n",\s*time_str, is_rx \? "\[RX\]" : "\[TX\]", ip_ver, prot_str,\s*&ip6h->saddr, &ip6h->daddr, src_port',
    r'"%s %s %s %s %u->%u, len: %u\\n",\n\t\t\ttime_str, is_rx ? "[RX]" : "[TX]", ip_ver, prot_str,\n\t\t\tsrc_port')
# Debug files for root only: crash text, port events and a switch that turns on packet tracing.
sub('eccci/fsm/ccci_fsm_sys.c', r'CCCI_ATTR\(mdee, 0444,', 'CCCI_ATTR(mdee, 0400,')
sub('eccci/fsm/ccci_fsm_sys.c', r'CCCI_ATTR\(ecid, 0444,', 'CCCI_ATTR(ecid, 0400,')
sub('ccci_util/ccci_util_lib_sys.c', r'CCCI_ATTR\(md_chn, 0444,', 'CCCI_ATTR(md_chn, 0400,')
sub('eccci/hif/ccci_dpmaif_debug.c', r'proc_create\("dpmaif_debug", 0664,', 'proc_create("dpmaif_debug", 0600,')
# The AT port keeps 32 unread lines while closed, then its packet blocks the receive queue it shares with the data
# call's control port. An unread line here is an unsolicited report nobody wants, or an SMS nobody should keep.
sub('eccci/port/port_cfg.c', r'\(PORT_F_WITH_CHAR_NODE \|\s*PORT_F_CLOSE_NO_DROP_PKT \| PORT_F_CH_TRAFFIC\),(\s*&char_port_ops, 3, "ttyC0")',
    r'(PORT_F_WITH_CHAR_NODE | PORT_F_CH_TRAFFIC),\1')

# This is a phone. The stock check reads an ADC channel that needs a driver R89 does not have.
sub('eccci/fsm/ccci_fsm.c',
    r'adc_val = ccci_get_adc_mV\(\);\s*/\* 0V ~ 0\.1V is EVB \*/\s*if \(adc_val >= 100\) \{\s*CCCI_BOOTUP_LOG\(0, FSM,\s*"ADC val:%d, Phone\\n", adc_val\);\s*/\* bit 1: 0: EVB 1: Phone \*/\s*boot_info\.boot_attributes \|= \(1 << 1\);\s*\} else\s*CCCI_BOOTUP_LOG\(0, FSM,\s*"ADC val:%d, EVB\\n", adc_val\);',
    '/* bit 1: 0: EVB 1: Phone */\n\t\t\t\tboot_info.boot_attributes |= (1 << 1);')

# ccmni without IPv6: R89 has CONFIG_IPV6 off, and this is only a TX queue choice for TCP ACKs.
sub('ccmni/ccmni.c', r'l4_off = ipv6_skip_exthdr\(skb,\s*sizeof\(struct ipv6hdr\),\s*&nexthdr, &frag_off\);', 'l4_off = sizeof(struct ipv6hdr);')
print('runtime changes applied')
