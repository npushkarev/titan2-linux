/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_SWIPE_CORE_H
#define TITAN2_SWIPE_CORE_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/* The constants of SurfaceArrows in keyboard/titan2-keys.py. */
#define TITAN2_SWIPE_MAX_X 1440
#define TITAN2_SWIPE_MAX_Y 720
#define TITAN2_SWIPE_STEP_X 120
#define TITAN2_SWIPE_STEP_Y 110
#define TITAN2_SWIPE_GUARD_NS 400000000LL
/* A last key press that is long past at any time since boot. */
#define TITAN2_SWIPE_NO_KEY (-1000000000000000000LL)

enum titan2_swipe_direction {
	TITAN2_SWIPE_LEFT,
	TITAN2_SWIPE_RIGHT,
	TITAN2_SWIPE_UP,
	TITAN2_SWIPE_DOWN,
};

enum titan2_swipe_axis {
	TITAN2_SWIPE_AXIS_NONE,
	TITAN2_SWIPE_AXIS_X,
	TITAN2_SWIPE_AXIS_Y,
};

struct titan2_swipe {
	long long key_ns; /* the last key press this touch has seen */
	int anchor_x, anchor_y;
	enum titan2_swipe_axis axis;
	bool down, ignored, anchored;
};

void titan2_swipe_init(struct titan2_swipe *swipe);
/* One frame from the pad. The result is how many arrows to type, in *direction if it is not 0.
 * last_key_ns is the time of the last key press, on the same clock as now_ns.
 */
unsigned int titan2_swipe_frame(struct titan2_swipe *swipe, bool touching, unsigned int x,
				unsigned int y, long long now_ns, long long last_key_ns,
				enum titan2_swipe_direction *direction);
#endif
