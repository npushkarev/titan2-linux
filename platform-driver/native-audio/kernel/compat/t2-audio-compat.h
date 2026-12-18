#ifndef T2_AUDIO_COMPAT_H
#define T2_AUDIO_COMPAT_H
#include <linux/arm-smccc.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/of_platform.h>
#include <linux/gpio/consumer.h>
#include <linux/gpio.h>
#include <linux/uio.h>
#include <linux/timer.h>
#include <linux/hrtimer.h>
#define MTK_SIP_AUDIO_CONTROL MTK_SIP_SMC_CMD(0x517) /* vendor mtk_sip_svc.h:96 */
#define asoc_rtd_to_cpu(r, n) snd_soc_rtd_to_cpu(r, n)
#define asoc_rtd_to_codec(r, n) snd_soc_rtd_to_codec(r, n)
#define asoc_substream_to_rtd(s) snd_soc_substream_to_rtd(s)
#define snd_soc_kcontrol_component(k) ((struct snd_soc_component *)snd_kcontrol_chip(k))
#define dapm_kcontrol_get_value(k) snd_soc_dapm_kcontrol_get_value(k)
#define in_irq() in_hardirq()
#define from_timer(var, t, field) timer_container_of(var, t, field)
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)
#endif
