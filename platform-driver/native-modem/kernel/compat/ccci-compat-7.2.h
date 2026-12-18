/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Every vendor 6.1 -> 7.2 API gap the CCCI stack hit, in one place.
 */
#ifndef CCCI_COMPAT_72_H
#define CCCI_COMPAT_72_H
#include <linux/arm-smccc.h>
#include <linux/hrtimer.h>
#include <linux/preempt.h>
#include <linux/sched/clock.h>
#include <linux/skbuff.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/string.h>
#include <linux/syscore_ops.h>
#include <linux/timer.h>
#include <linux/vmalloc.h>
#include <linux/device/class.h>

/* MTK SiP service ids not carried by the 7.2 header (vendor mtk_sip_svc.h:92) */
#define MTK_SIP_KERNEL_CCCI_CONTROL MTK_SIP_SMC_CMD(0x505)

/* class_create() lost its owner argument (6.4) */
#define ccci_class_create_6_1(owner, name) class_create(name)

/* timers (6.16) */
#define from_timer(var, t, field) timer_container_of(var, t, field)
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)

/* irq context helper removed */
#define in_irq() in_hardirq()

/* strncpy() removed from the kernel API */
#define strncpy(d, s, n) strscpy_pad((d), (s), (n))

#endif
