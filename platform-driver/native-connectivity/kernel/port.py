#!/usr/bin/env python3
"""Ports a copy of MediaTek's connectivity sources from their 6.1 tree to Linux 7.2 for the Titan 2.
   port.py CONNECTIVITY_DIR CONNADP_DIR CFG80211_DIR BLUETOOTH_DIR SDK_DIR OUTPUT_NETDEVICE_H
Each edit must apply: a change in the sources stops the build here and not on the phone."""
import pathlib, re, sys

conn, connadp, cfg80211, bluetooth, sdk, netdev = map(pathlib.Path, sys.argv[1:7])


def rd(p):
    return p.read_text(errors='surrogateescape')


def wr(p, s):
    p.write_text(s, errors='surrogateescape')


def sub(path, pattern, replacement, count=0, flags=0):
    p = conn / path if not isinstance(path, pathlib.Path) else path
    s, n = re.subn(pattern, replacement, rd(p), count=count, flags=flags)
    if not n:
        raise SystemExit('no match in %s: %s' % (p, pattern))
    wr(p, s)


def lit(path, old, new, count=0):
    p = conn / path if not isinstance(path, pathlib.Path) else path
    s = rd(p)
    if old not in s:
        raise SystemExit('no match in %s: %r' % (p, old[:60]))
    wr(p, s.replace(old, new, count or -1))


def append(path, text):
    p = conn / path
    wr(p, rd(p) + text)


# Kbuild: 7.2 makes src relative. A warning from a vendor file must not stop the build, as in the audio port.
KO = '$(if $(filter /%,$(src)),,$(srctree)/)$(src)'
for f in ('conninfra/Kbuild', 'connfem/Kbuild'):
    lit(f, KO, '$(M)')
    lit(f, 'ccflags-y += -Werror\n', 'ccflags-y += -Wno-error\n')
for f in ('wlan/core/gen4m/Kbuild', 'wlan/core/gen4m/Kbuild.6878', 'wlan/core/gen4m/Kbuild.main'):
    lit(f, KO, '$(M)')
lit('wlan/core/gen4m/Kbuild.main', '$(wildcard $(srctree)/$(PLAT_PRIV_C))', '$(wildcard $(M)/$(PLAT_PRIV_C))')
lit('wlan/core/gen4m/Kbuild.main', 'ccflags-y += -Werror ', 'ccflags-y += ')
lit('bt/mt66xx/6878/Kbuild', '$(srctree)/$(src)/../btif/Kbuild', '$(M)/../btif/Kbuild')
sub('bt/mt66xx/btif/Kbuild', r'(?m)^KO_PATH := .*', 'KO_PATH := $(M)')
lit(connadp / 'Makefile', 'subdir-ccflags-y += -Werror -I', 'subdir-ccflags-y += -I')
# Station mode needs neither of these. NAN is not built, and battery-voltage TX backoff needs MediaTek's lbat.
sub('wlan/core/gen4m/Kbuild.main', r'(?m)^(\s*)CONFIG_MTK_WIFI_NAN=y', r'\1CONFIG_MTK_WIFI_NAN=n')
lit('wlan/core/gen4m/Kbuild.main', 'CONFIG_MODIFY_TX_POWER_BY_BAT_VOLT=y', 'CONFIG_MODIFY_TX_POWER_BY_BAT_VOLT=n')

# platform_driver.remove returns void since 6.11.
for f, name in (('conninfra/conn_drv/connv2/src/connv2_drv.c', 'mtk_conninfra_remove'),
                ('conninfra/conn_drv/connv3/src/connv3_drv.c', 'mtk_connv3_remove'),
                ('connfem/connfem_module.c', 'connfem_plat_remove')):
    lit(f, '.remove = %s,' % name, '.remove = %s_v,' % name)
    sub(f, r'(static int %s\(struct platform_device \*pdev\);)' % name,
        r'\1\nstatic void %s_v(struct platform_device *pdev);' % name, count=1)
    append(f, '\nstatic void %s_v(struct platform_device *pdev)\n{\n\t%s(pdev);\n}\n' % (name, name))
lit('bt/mt66xx/btif/btmtk_btif_main.c', 'mtkbt_btif_driver.remove = btmtk_cif_remove;',
    'mtkbt_btif_driver.remove = btmtk_cif_remove_v;')
lit('bt/mt66xx/btif/btmtk_btif_main.c', 'int btmtk_cif_register(void)\n{',
    'static void btmtk_cif_remove_v(struct platform_device *pdev)\n{\n\tbtmtk_cif_remove(pdev);\n}\n\n'
    'int btmtk_cif_register(void)\n{', count=1)
GEN4M = 'wlan/core/gen4m/'
GEN4M_SOC = GEN4M + 'chips/soc7_0/soc7_0.c'
AXI = GEN4M + 'os/linux/hif/axi/axi.c'
lit(AXI, 'mtk_axi_driver.remove = mtk_axi_remove;', 'mtk_axi_driver.remove = mtk_axi_remove_v;')
lit(AXI, 'static probe_card pfWlanProbe;',
    'static void mtk_axi_remove_v(struct platform_device *pdev);\nstatic probe_card pfWlanProbe;', count=1)
append(AXI, '\nstatic void mtk_axi_remove_v(struct platform_device *pdev)\n{\n\tmtk_axi_remove(pdev);\n}\n')

# A module with an init and no exit cannot be removed, so a stray rmmod gets EBUSY. Unloading was never safe: conninfra's
# exit calls a NULL release for each config field and unregisters a connv3 driver that its failed probe already did, and
# an earlier reload in one boot hung this phone. The way to retry is a reboot.
lit('conninfra/adaptor/conninfra_dev.c', 'module_exit(conninfra_dev_deinit);\n', '')
lit('bt/mt66xx/btmtk_main.c', 'module_exit(main_driver_exit);\n', '')
lit(GEN4M + 'os/linux/gl_init.c', 'module_exit(exitWlan);\n', '')

# alarmtimer callbacks return void and alarm_start_relative became alarm_start_timer in 7.x.
LOG = 'conninfra/conn_drv/connv2/debug_utility/connsyslog/connsyslog.c'
lit(LOG, 'alarm_start_relative(&gLogAlarm.alarm_timer, kt);', 'alarm_start_timer(&gLogAlarm.alarm_timer, kt, true);')
lit(LOG, 'static enum alarmtimer_restart connlog_alarm_timer_handler(struct alarm *alarm,',
    'static void connlog_alarm_timer_handler(struct alarm *alarm,')
lit(LOG, 'return ALARMTIMER_NORESTART;', 'return;')

# The regmaps come from t2-conn-plat. The vendor takes them from MFD parents R89 does not have, so they would stay NULL
# and the first update_bits at power-on would oops.
PMIC = 'conninfra/conn_drv/connv2/platform/pmic_mng.c'
lit(PMIC, '\tif (consys_platform_pmic_ops == NULL)\n\t\tconsys_platform_pmic_ops =',
    '\tg_regmap_mt6363 = t2_conn_regmap(4);\n\tg_regmap_mt6369 = t2_conn_regmap(5);\n'
    '\tif (!g_regmap_mt6363 || !g_regmap_mt6369)\n\t\treturn -ENODEV;\n\n'
    '\tif (consys_platform_pmic_ops == NULL)\n\t\tconsys_platform_pmic_ops =', count=1)
CLOCK = 'conninfra/conn_drv/connv2/platform/clock_mng.c'
lit(CLOCK, '\treturn g_regmap_mt6685;\n', '\treturn t2_conn_regmap(9);\n')
# And no drivers for those parents. With no device they would never set the regmap that decides whether they get
# unregistered, so unloading conninfra would leave them on the bus in freed memory.
lit(PMIC, '\tpmic_mng_register_device();\n', '', count=1)
lit(PMIC, '\tpmic_mng_unregister_device();\n', '', count=1)
lit(CLOCK, '\treturn clock_mng_register_device();\n', '\treturn 0;\n')
lit(CLOCK, '\tclock_mng_unregister_device();\n', '')

# A failed domain must stop the power-on here. The vendor overwrites this result with the wakeup call's, which always
# succeeds on R89, and goes on to read the CONN bus with the domain off, which hangs it. Its rollback does the put.
lit('conninfra/conn_drv/connv2/platform/mt6878/mt6878_soc.c', '''		if (ret)
			pr_info("pm_runtime_get_sync() fail(%d)\\n", ret);
		else
			pr_info("pm_runtime_get_sync() CONSYS ok\\n");
''', '''		if (ret < 0) {
			pr_err("pm_runtime_get_sync() fail(%d)\\n", ret);
			return ret;
		}
''')

# This word is read before the MCU has run in this boot and taken as an offset. The driver's log init zeroes it at load,
# but it held ffffffff on R89 before that, and with that value the vendor would ioremap the page before the EMI, which is
# ordinary RAM: a WARN, and a read of what is not its memory. So a value outside the EMI gets no version string.
lit('bt/mt66xx/btif/btmtk_mt66xx.c', '\tif (fw_version_addr)\n\t\tbt_read_remap_region(',
    '\tif (fw_version_addr && fw_version_addr <= 0xc00000 - MAX_FW_VER_STR_LEN)\n\t\tbt_read_remap_region(', count=1)

# R89 manages no clock for these two blocks, so stop at a closed gate rather than hang the bus. See t2-conn-plat.c.
lit('bt/mt66xx/include/btif/platform_6878.h', '\tREG_WRITEL(bgf2md_base + 0x14, 0xFF);\n',
    '\tif (t2_ccif_gate_open(10))\n\t\tREG_WRITEL(bgf2md_base + 0x14, 0xFF);\n')
lit(GEN4M_SOC, '\tret = wf_ioremap_write(0x1024c014, 0x0ff);\n',
    '\tif (t2_ccif_gate_open(29))\n\t\tret = wf_ioremap_write(0x1024c014, 0x0ff);\n')

# BT API: struct sched_param is in uapi, and hci_dev.dev_type went with AMP.
lit('bt/mt66xx/include/btif/btmtk_btif.h', 'struct sched_param {\n\tint sched_priority;\n};\n',
    '#include <uapi/linux/sched/types.h>\n')
lit('bt/mt66xx/btmtk_main.c', '\thdev->dev_type = 0x00;\n', '')

# gen4m API.
KAL = GEN4M + 'os/linux/gl_kal.c'
P2P = GEN4M + 'os/linux/gl_p2p_kal.c'
PRV = GEN4M + 'os/linux/plat/mt6878/plat_priv.c'
lit(KAL, 'MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);',
    'MODULE_IMPORT_NS("VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver");')
# GRO state moved into struct gro_node.
lit(KAL, '''	if (napi->rx_count) {
		netif_receive_skb_list(&napi->rx_list);
		INIT_LIST_HEAD(&napi->rx_list);
		napi->rx_count = 0;
	}''', '''	if (napi->gro.rx_count) {
		netif_receive_skb_list(&napi->gro.rx_list);
		INIT_LIST_HEAD(&napi->gro.rx_list);
		napi->gro.rx_count = 0;
	}''')
lit(KAL, 'prGlueInfo->napi.rx_count;', 'prGlueInfo->napi.gro.rx_count;')
lit(KAL, '#include "precomp.h"', '#include "precomp.h"\n#include <net/gro.h>\n#include <net/rps.h>\n'
    '#include <net/netdev_rx_queue.h>', count=1)
# init_dummy_netdev is gone and net_device can no longer be embedded.
lit(GEN4M + 'os/linux/include/gl_os.h', 'struct net_device dummy_dev;', 'struct net_device *dummy_dev;')
lit(KAL, 'dev_set_threaded(&prGlueInfo->dummy_dev, TRUE)', 'dev_set_threaded(prGlueInfo->dummy_dev, TRUE)')
lit(KAL, 'init_dummy_netdev(&prGlueInfo->dummy_dev);',
    'prGlueInfo->dummy_dev = alloc_netdev_dummy(0);\n\tif (!prGlueInfo->dummy_dev)\n\t\treturn FALSE;')
lit(KAL, 'netif_napi_add(&prGlueInfo->dummy_dev, &prGlueInfo->napi,\n\t\t\tkalNapiPoll);',
    'netif_napi_add(prGlueInfo->dummy_dev, &prGlueInfo->napi,\n\t\t\tkalNapiPoll);')
lit(KAL, '\tnetif_napi_del(&prGlueInfo->napi);\n', '\tnetif_napi_del(&prGlueInfo->napi);\n\tfree_netdev(prGlueInfo->dummy_dev);\n')
# cfg80211 notify calls.
lit(KAL, 'cfg80211_ch_switch_notify(prDevHandler, &chandef,\n\t\tlinkIdx, 0);',
    'cfg80211_ch_switch_notify(prDevHandler, &chandef,\n\t\tlinkIdx);')
lit(P2P, 'cfg80211_ch_switch_notify(prNetdevice, &chandef,\n\t\tlinkIdx, 0);',
    'cfg80211_ch_switch_notify(prNetdevice, &chandef,\n\t\tlinkIdx);')
lit(P2P, 'cfg80211_ch_switch_started_notify(prNetdevice, &chandef,\n\t\t\t\t  ucLinkIdx, ucCsaCount, fgQuiet, 0);',
    'cfg80211_ch_switch_started_notify(prNetdevice, &chandef,\n\t\t\t\t  ucLinkIdx, ucCsaCount, fgQuiet);')
lit(P2P, 'cfg80211_new_sta(prP2pGlueInfo->aprRoleHandler,', 'cfg80211_new_sta(prP2pGlueInfo->aprRoleHandler->ieee80211_ptr,')
lit(P2P, 'cfg80211_del_sta(prP2pGlueInfo->aprRoleHandler,', 'cfg80211_del_sta(prP2pGlueInfo->aprRoleHandler->ieee80211_ptr,')
# Only a log line reads these AP settings. The fields moved.
sub(GEN4M + 'os/linux/gl_p2p_cfg80211.c', r'settings->(?:ht|vht|he|sae_h2e)_required', '0')
# Not exported to modules on 7.2.
lit(PRV, 'ret = sched_setattr(p, &attr);', 'ret = sched_setattr_nocheck(p, &attr);')
sub(PRV, r'rcu_read_lock\(\);\s*p = find_task_by_vpid\(pid\);\s*if \(likely\(p\)\)\s*get_task_struct\(p\);\s*rcu_read_unlock\(\);',
    '''{
		struct pid *kpid = find_get_pid(pid);

		p = kpid ? get_pid_task(kpid, PIDTYPE_PID) : NULL;
		put_pid(kpid);
	}''', count=1)

# cfg80211_ops: station ops take a wireless_dev and new radio or link arguments on 7.2. Only the signatures differ.
INIT = GEN4M + 'os/linux/gl_init.c'
lit(INIT, '\nstatic struct cfg80211_ops mtk_cfg_ops = {', """
static int t2_add_key(struct wiphy *w, struct wireless_dev *wd, int l, u8 k, bool p, const u8 *m, struct key_params *kp)
{ return mtk_cfg_add_key(w, wd->netdev, l, k, p, m, kp); }
static int t2_get_key(struct wiphy *w, struct wireless_dev *wd, int l, u8 k, bool p, const u8 *m, void *c,
		      void (*cb)(void *, struct key_params *))
{ return mtk_cfg_get_key(w, wd->netdev, l, k, p, m, c, cb); }
static int t2_del_key(struct wiphy *w, struct wireless_dev *wd, int l, u8 k, bool p, const u8 *m)
{ return mtk_cfg_del_key(w, wd->netdev, l, k, p, m); }
static int t2_set_default_mgmt_key(struct wiphy *w, struct wireless_dev *wd, int l, u8 k)
{ return mtk_cfg_set_default_mgmt_key(w, wd->netdev, l, k); }
static int t2_get_station(struct wiphy *w, struct wireless_dev *wd, const u8 *m, struct station_info *si)
{ return mtk_cfg_get_station(w, wd->netdev, m, si); }
#if CFG_SUPPORT_TDLS
static int t2_change_station(struct wiphy *w, struct wireless_dev *wd, const u8 *m, struct station_parameters *sp)
{ return mtk_cfg_change_station(w, wd->netdev, m, sp); }
static int t2_add_station(struct wiphy *w, struct wireless_dev *wd, const u8 *m, struct station_parameters *sp)
{ return mtk_cfg_add_station(w, wd->netdev, m, sp); }
static int t2_tdls_mgmt(struct wiphy *w, struct net_device *n, const u8 *peer, int link_id, u8 a, u8 d, u16 st, u32 pc,
			bool i, const u8 *b, size_t len)
{ return mtk_cfg_tdls_mgmt(w, n, peer, a, d, st, pc, i, b, len); }
#endif
static int t2_del_station(struct wiphy *w, struct wireless_dev *wd, struct station_del_parameters *p)
{ return mtk_cfg_del_station(w, wd->netdev, p); }
static int t2_remain_on_channel(struct wiphy *w, struct wireless_dev *wd, struct ieee80211_channel *c, unsigned int d,
				u64 *cookie, const u8 *addr)
{ return mtk_cfg_remain_on_channel(w, wd, c, d, cookie); }
#if (CFG_SUPPORT_DFS_MASTER == 1)
static int t2_start_radar_detection(struct wiphy *w, struct net_device *n, struct cfg80211_chan_def *cd, u32 cac,
				    int link_id)
{ return mtk_cfg_start_radar_detection(w, n, cd, cac); }
#endif
#if (CFG_ENABLE_WIFI_DIRECT_CFG_80211 != 0)
static int t2_change_beacon(struct wiphy *w, struct net_device *n, struct cfg80211_ap_update *u)
{ return mtk_cfg_change_beacon(w, n, &u->beacon); }
static int t2_set_wiphy_params(struct wiphy *w, int radio_idx, u32 changed)
{ return mtk_cfg_set_wiphy_params(w, changed); }
static int t2_set_tx_power(struct wiphy *w, struct wireless_dev *wd, int radio_idx, enum nl80211_tx_power_setting t,
			   int mbm)
{ return mtk_cfg_set_txpower(w, wd, t, mbm); }
static int t2_get_tx_power(struct wiphy *w, struct wireless_dev *wd, int radio_idx, unsigned int link_id, int *dbm)
{ return mtk_cfg_get_txpower(w, wd, dbm); }
#endif

static struct cfg80211_ops mtk_cfg_ops = {""", count=1)
for field, old, new in (('add_key', 'mtk_cfg_add_key', 't2_add_key'), ('get_key', 'mtk_cfg_get_key', 't2_get_key'),
                        ('del_key', 'mtk_cfg_del_key', 't2_del_key'),
                        ('set_default_mgmt_key', 'mtk_cfg_set_default_mgmt_key', 't2_set_default_mgmt_key'),
                        ('get_station', 'mtk_cfg_get_station', 't2_get_station'),
                        ('change_station', 'mtk_cfg_change_station', 't2_change_station'),
                        ('add_station', 'mtk_cfg_add_station', 't2_add_station'),
                        ('tdls_mgmt', 'mtk_cfg_tdls_mgmt', 't2_tdls_mgmt'),
                        ('del_station', 'mtk_cfg_del_station', 't2_del_station'),
                        ('remain_on_channel', 'mtk_cfg_remain_on_channel', 't2_remain_on_channel'),
                        ('start_radar_detection', 'mtk_cfg_start_radar_detection', 't2_start_radar_detection'),
                        ('change_beacon', 'mtk_cfg_change_beacon', 't2_change_beacon'),
                        ('set_wiphy_params', 'mtk_cfg_set_wiphy_params', 't2_set_wiphy_params'),
                        ('set_tx_power', 'mtk_cfg_set_txpower', 't2_set_tx_power'),
                        ('get_tx_power', 'mtk_cfg_get_txpower', 't2_get_tx_power')):
    sub(INIT, r'\.%s = %s,' % (field, old), '.%s = %s,' % (field, new))

# No address reaches the kernel log from this stack. Reports from the phone are pasted around, and the owner asked for
# this. The formats stay valid: "%.0s" takes one argument and prints none of it.
lit(GEN4M + 'include/config.h', '#define CFG_SHOW_MACADDR_SOURCE\t\t\t1', '#define CFG_SHOW_MACADDR_SOURCE\t\t\t0')
sub(GEN4M + 'include/debug.h', r'#if CFG_SHOW_FULL_MACADDR\n.*?#define MAC2STR\(a\).*?#endif\n',
    '#define MACSTR "%.0s**:**:**:**:**:**"\n#define MAC2STR(a) ""\n', count=1, flags=re.S)
# The factory tool's way to burn the Wi-Fi chip's fuses, which cannot be undone. Nothing on this phone has a reason to.
sub(GEN4M + 'common/wlan_oid.c',
    r'(wlanoidQueryProcessAccessEfuseWrite\(struct ADAPTER \*prAdapter,\s*void \*pvSetBuffer,\s*uint32_t u4SetBufferLen,'
    r'\s*uint32_t \*pu4SetInfoLen\) \{\n)', r'\1\tif (1)\n\t\treturn WLAN_STATUS_NOT_SUPPORTED;\n', count=1)
# Hex dumps of frames and of the NVRAM record, whatever the log level.
for name in ('dumpMemory8', 'dumpMemory32', 'dumpMemory128'):
    sub(GEN4M + 'common/dump.c', r'(void %s\([^)]*\)\n\{\n)' % name, r'\1\tif (1)\n\t\treturn;\n', count=1)
# The BT driver prints its last HCI commands and events on an error. They carry addresses, and the set-address command.
lit('bt/mt66xx/include/btmtk_define.h', '#endif /* __BTMTK_DEFINE_H__ */', '''#undef BTMTK_INFO_RAW
#undef BTMTK_DBG_RAW
#define BTMTK_INFO_RAW(p, l, fmt, ...) do { } while (0)
#define BTMTK_DBG_RAW(p, l, fmt, ...) do { } while (0)
#endif /* __BTMTK_DEFINE_H__ */''')
lit('bt/mt66xx/btif/btmtk_beif.c', '\tchar *p_str = NULL;\n\n\tif (string != NULL)\n\t\tpr_info("========dump',
    '\tchar *p_str = NULL;\n\n\tif (1)\n\t\treturn 0;\n\tif (string != NULL)\n\t\tpr_info("========dump', count=1)
# The adaptor prints the start of each write as text. For the NVRAM record that reaches into the MAC address at offset 4.
lit('wlan/adaptor/wmt_cdev_wifi.c', '''WIFI_INFO_FUNC("WIFI_write %s, length %zu, copy_size %u\\n",
			local, count, copy_size);''', '''WIFI_INFO_FUNC("WIFI_write length %zu, copy_size %u\\n",
			count, copy_size);''')
# These words are unit-specific calibration.
sub('conninfra/conn_drv/connv2/platform/mt6878/mt6878.c', r'#if PRINT_THERMAL_LOG', '#if 0')
# And these are the A-die's fuses, printed at every first power-on: calibration, and two words of chip info that the
# vendor reads from a separate fuse block and hands out as an identity. The hardware still gets them, the log does not.
POS = 'conninfra/conn_drv/connv2/platform/mt6878/mt6878_pos.c'
sub(POS, r'\tpr_info\("slop_molecule=.*?\);\n\tpr_info\("Chip info = .*?\);\n', '', count=1, flags=re.S)
lit(POS, '\tif (ret > 0)\n\t\tpr_info("%s", buf_p);\n', '')
sub('conninfra/conn_drv/connv2/platform/mt6878/mt6878_pos_gen.c', r'\t\tpr_info\("efuse = \[.*?\);\n', '', flags=re.S)
trees = [conn / 'wlan/core/gen4m/os', conn / 'wlan/core/gen4m/common', conn / 'wlan/core/gen4m/mgmt',
         conn / 'wlan/core/gen4m/nic', conn / 'wlan/core/gen4m/chips', conn / 'conninfra', conn / 'connfem',
         conn / 'bt/mt66xx', connadp, cfg80211, bluetooth]
for tree in trees:
    for p in tree.rglob('*.c'):
        s = rd(p)
        # A hashed pointer in place of the address behind it, here and in cfg80211 and the Bluetooth core.
        t = re.sub(r'%p[mM][FR]?', '%p', s)
        if t != s:
            wr(p, t)

# cfg80211 needs net_device.ieee80211_ptr, which R89 lacks because CONFIG_CFG80211 was off when it was built. This copy
# puts the pointer in a union with ml_priv, which nothing on this kernel sets on a Wi-Fi interface, so every field stays
# where R89 has it. inside.sh checks that. Its include guard keeps the real header out of cfg80211 and gen4m.
s = rd(sdk / 'include/linux/netdevice.h')
for old, new in (('#if IS_ENABLED(CONFIG_CFG80211)\n\tstruct wireless_dev\t*ieee80211_ptr;\n#endif\n', ''),
                 ('\tvoid\t\t\t\t*ml_priv;\n',
                  '\tunion {\n\t\tvoid\t\t\t*ml_priv;\n\t\tstruct wireless_dev\t*ieee80211_ptr;\n\t};\n')):
    if old not in s:
        raise SystemExit('no match in netdevice.h: %r' % old[:40])
    s = s.replace(old, new)
wr(netdev, 'struct wireless_dev;\n' + s)
