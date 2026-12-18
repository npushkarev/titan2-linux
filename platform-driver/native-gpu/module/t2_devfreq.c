// SPDX-License-Identifier: GPL-2.0-only
/*
 * The clock belongs to GPUEB, so R89's missing devfreq is no loss: this measures
 * how busy the GPU is like panthor_devfreq.c and asks titan2-gpueb for an OPP.
 * OPP 0 is the fastest.
 *
 * Frequency rises at once to what the load needs and falls one step at a time, so a frame after a
 * quiet moment is the only slow one. Between frames the GPU suspends and this stops ticking.
 */
#include <drm/drm_managed.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include "panthor_device.h"
#include "panthor_devfreq.h"
#include "titan2-gpueb.h"

#define TICK_MS		16
#define BUSY_TARGET_PCT	70
#define FALL_TICKS	6	/* quiet ticks before each step down */
#define RESUME_KEEP_MS	500	/* a gap up to this long resumes at the OPP from before it */

/*
 * Stock TTJ is 95 C and the chip resets at 119 C. Between these, the limit moves
 * one step per second.
 */
#define HOT_C		85
#define COOL_C		78
#define CRITICAL_C	95
#define THERMAL_TICKS	(1000 / TICK_MS)

static uint hot_c = HOT_C;
module_param(hot_c, uint, 0644);
MODULE_PARM_DESC(hot_c, "GPU temperature in C above which the highest allowed frequency falls");

/* To read what the governor chose. */
static int cur_opp = -1;
module_param(cur_opp, int, 0444);
MODULE_PARM_DESC(cur_opp, "OPP index the governor last chose, lower is faster");

struct panthor_devfreq {
	struct panthor_device *ptdev;
	struct delayed_work tick;
	spinlock_t lock;	/* busy, last, busy_ns, idle_ns */
	bool busy;
	ktime_t last;
	u64 busy_ns, idle_ns;
	bool running;
	ktime_t suspended_at;
	int lowest;		/* slowest index */
	int cur;		/* index asked for */
	int limit;		/* fastest index the temperature allows */
	int quiet;
	int thermal;
};

static void account(struct panthor_devfreq *d)
{
	ktime_t now = ktime_get();
	u64 delta = ktime_to_ns(ktime_sub(now, d->last));

	if (d->busy)
		d->busy_ns += delta;
	else
		d->idle_ns += delta;
	d->last = now;
}

static void set_state(struct panthor_devfreq *d, bool busy)
{
	unsigned long flags;

	spin_lock_irqsave(&d->lock, flags);
	account(d);
	d->busy = busy;
	spin_unlock_irqrestore(&d->lock, flags);
}

static void thermal_step(struct panthor_devfreq *d)
{
	int temp;

	if (++d->thermal < THERMAL_TICKS)
		return;
	d->thermal = 0;
	/*
	 * The vendor refreshes the published temperature on a commit, and a steady
	 * load sends none.
	 */
	titan2_gpueb_commit(d->cur);
	temp = titan2_gpueb_temperature();
	if (temp >= CRITICAL_C) {
		d->limit = d->lowest;
	} else if (temp >= (int)hot_c) {
		if (d->limit < d->lowest)
			d->limit++;
	} else if (temp <= COOL_C && d->limit > 0) {
		d->limit--;
	}
}

/* The slowest OPP at or above this frequency. The table runs from fastest to slowest. */
static int index_for(struct panthor_devfreq *d, u64 khz)
{
	int i;

	for (i = d->lowest; i > 0; i--)
		if (titan2_gpueb_opp_khz(i) >= khz)
			return i;
	return 0;
}

static int choose(struct panthor_devfreq *d, u64 busy, u64 idle)
{
	u64 total = busy + idle;
	unsigned int load;

	if (!total)
		return d->cur;
	load = div64_u64(busy * 100, total);
	if (load > BUSY_TARGET_PCT) {
		d->quiet = 0;
		return min(d->cur, index_for(d, div_u64((u64)titan2_gpueb_opp_khz(d->cur) * load,
							BUSY_TARGET_PCT)));
	}
	if (load < BUSY_TARGET_PCT / 2 && ++d->quiet >= FALL_TICKS) {
		d->quiet = 0;
		return min(d->cur + 1, d->lowest);
	}
	return d->cur;
}

static void tick_work(struct work_struct *work)
{
	struct panthor_devfreq *d = container_of(to_delayed_work(work),
						 struct panthor_devfreq, tick);
	unsigned long flags;
	u64 busy, idle;
	int next;

	spin_lock_irqsave(&d->lock, flags);
	account(d);
	busy = d->busy_ns;
	idle = d->idle_ns;
	d->busy_ns = 0;
	d->idle_ns = 0;
	spin_unlock_irqrestore(&d->lock, flags);

	thermal_step(d);
	next = max(choose(d, busy, idle), d->limit);
	if (next != d->cur && !titan2_gpueb_commit(next))
		WRITE_ONCE(d->cur, next);
	WRITE_ONCE(cur_opp, READ_ONCE(d->cur));
	if (READ_ONCE(d->running))
		schedule_delayed_work(&d->tick, msecs_to_jiffies(TICK_MS));
}

int panthor_devfreq_init(struct panthor_device *ptdev)
{
	struct panthor_devfreq *d = drmm_kzalloc(&ptdev->base, sizeof(*d), GFP_KERNEL);

	if (!d)
		return -ENOMEM;
	d->ptdev = ptdev;
	spin_lock_init(&d->lock);
	INIT_DELAYED_WORK(&d->tick, tick_work);
	d->last = ktime_get();
	d->lowest = max(titan2_gpueb_opp_count() - 1, 0);
	WRITE_ONCE(d->cur, d->lowest);
	ptdev->devfreq = d;
	ptdev->fast_rate = (unsigned long)titan2_gpueb_opp_khz(0) * 1000UL;
	titan2_gpueb_commit(d->cur);
	return 0;
}

void panthor_devfreq_resume(struct panthor_device *ptdev)
{
	struct panthor_devfreq *d = ptdev->devfreq;
	unsigned long flags;

	if (!d)
		return;
	spin_lock_irqsave(&d->lock, flags);
	d->busy = false;
	d->busy_ns = 0;
	d->idle_ns = 0;
	d->last = ktime_get();
	spin_unlock_irqrestore(&d->lock, flags);
	/* The voltage came down for the gap. After a short one the load is probably the same. */
	if (ktime_ms_delta(ktime_get(), d->suspended_at) > RESUME_KEEP_MS)
		WRITE_ONCE(d->cur, d->lowest);
	if (d->cur != d->lowest)
		titan2_gpueb_commit(max(d->cur, d->limit));
	WRITE_ONCE(d->running, true);
	schedule_delayed_work(&d->tick, msecs_to_jiffies(TICK_MS));
}

void panthor_devfreq_suspend(struct panthor_device *ptdev)
{
	struct panthor_devfreq *d = ptdev->devfreq;

	if (!d)
		return;
	WRITE_ONCE(d->running, false);
	cancel_delayed_work_sync(&d->tick);
	d->suspended_at = ktime_get();
	titan2_gpueb_commit(d->lowest);
}

void panthor_devfreq_record_busy(struct panthor_device *ptdev)
{
	if (ptdev->devfreq)
		set_state(ptdev->devfreq, true);
}

void panthor_devfreq_record_idle(struct panthor_device *ptdev)
{
	if (ptdev->devfreq)
		set_state(ptdev->devfreq, false);
}

unsigned long panthor_devfreq_get_freq(struct panthor_device *ptdev)
{
	struct panthor_devfreq *d = ptdev->devfreq;

	if (!d || !READ_ONCE(d->running))
		return 0;
	return (unsigned long)titan2_gpueb_opp_khz(READ_ONCE(d->cur)) * 1000UL;
}
