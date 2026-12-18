/* SPDX-License-Identifier: GPL-2.0 */
/* Force-included in every connectivity object: Linux 6.1 names the vendor sources still use, and what R89 leaves out. */
#ifndef T2_CONN_COMPAT_H
#define T2_CONN_COMPAT_H
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/vmalloc.h>
#include <net/iw_handler.h>
#include "mtk_disp_notify.h"

#define from_timer(var, t, field) timer_container_of(var, t, field)
#define del_timer timer_delete
#define del_timer_sync timer_delete_sync
#define strlcpy strscpy
#define class_create(owner, name) class_create(name)

/* strncpy left the kernel. These sources rely on its zero padding. */
static inline char *t2_strncpy(char *dst, const char *src, size_t n)
{
	size_t i;

	for (i = 0; i < n && src[i]; i++)
		dst[i] = src[i];
	for (; i < n; i++)
		dst[i] = 0;
	return dst;
}
#define strncpy t2_strncpy

/* The vendor mtk_sip_svc.h has this one, 0xC2000534 on arm64. The header of the same name in 7.2 does not. */
#define MTK_SIP_KERNEL_CONNSYS_CONTROL MTK_SIP_SMC_CMD(0x534)

/* R89 has no firmware loader, so its header gives stubs that fail. t2-conn-plat reads the small config files instead. */
int t2_request_firmware(const struct firmware **fw, const char *name, struct device *dev);
void t2_release_firmware(const struct firmware *fw);
#define request_firmware t2_request_firmware
#define request_firmware_direct t2_request_firmware
#define release_firmware t2_release_firmware

/* The regmaps the vendor takes from MFD parents that R89 does not have. */
struct regmap;
struct regmap *t2_conn_regmap(unsigned int sid);

/* Whether a write to a radio's PCCIF block can reach it. See t2-conn-plat.c. */
bool t2_ccif_gate_open(unsigned int bit);

/* sched_setscheduler is not exported since 5.9. */
#define sched_setscheduler(p, policy, param) ({ sched_set_fifo(p); 0; })

/* No panel notifier here, so the radios always see the screen on. */
#define mtk_disp_notifier_register(name, nb) (0)
#define mtk_disp_notifier_unregister(nb) (0)

/* Wireless extensions are off on R89, and station mode through nl80211 does not use these events. */
#define wireless_send_event(dev, cmd, wrqu, extra) do { (void)(dev); (void)(wrqu); } while (0)

/*
 * R89 has no CONFIG_PM_SLEEP, so the kernel's wakeup_source_register() is a stub that always returns NULL, and the
 * vendor code reads fields of what it got: conninfra's osal_wake_lock_count() returns ws->active. On 2026-11-07 that
 * oopsed conninfra's core thread on the first power-on, before any PMIC write. A zeroed source stands in for each one:
 * without PM_SLEEP, __pm_stay_awake(), __pm_relax() and __pm_wakeup_event() do nothing with it, and ->active stays 0.
 */
#include <linux/pm_wakeup.h>
#include <linux/slab.h>
#ifndef CONFIG_PM_SLEEP
static inline struct wakeup_source *t2_wakeup_source_register(struct device *dev, const char *name)
{
	struct wakeup_source *ws = kzalloc(sizeof(*ws), GFP_KERNEL);

	if (ws)
		ws->name = name;
	return ws;
}

static inline void t2_wakeup_source_unregister(struct wakeup_source *ws)
{
	kfree(ws);
}
#define wakeup_source_register(dev, name) t2_wakeup_source_register(dev, name)
#define wakeup_source_unregister(ws) t2_wakeup_source_unregister(ws)
#endif
#endif
