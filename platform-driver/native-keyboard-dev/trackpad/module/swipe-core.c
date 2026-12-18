// SPDX-License-Identifier: GPL-2.0-only
/*
 * Finger movement on the keyboard surface to arrow keys: SurfaceArrows of
 * keyboard/titan2-keys.py, which did this in userspace on the old system, with its rules and
 * constants. It works on whole frames instead of evdev events, so a key press reaches it as a
 * time that has changed rather than as a call.
 *
 * One arrow per step of travel, in the axis of the first step only, so a long swipe moves the
 * cursor several characters. A sample at 0 or at the sensor's maximum is skipped: the first
 * sample of a touch is often pinned there. A touch that starts within the guard time of a key
 * press, or that sees a key press, is typing and produces nothing.
 */
#include "swipe-core.h"

static int magnitude(int value)
{
	return value < 0 ? -value : value;
}

void titan2_swipe_init(struct titan2_swipe *swipe)
{
	swipe->key_ns = TITAN2_SWIPE_NO_KEY;
	swipe->anchor_x = 0;
	swipe->anchor_y = 0;
	swipe->axis = TITAN2_SWIPE_AXIS_NONE;
	swipe->down = false;
	swipe->ignored = false;
	swipe->anchored = false;
}

unsigned int titan2_swipe_frame(struct titan2_swipe *swipe, bool touching, unsigned int x,
				unsigned int y, long long now_ns, long long last_key_ns,
				enum titan2_swipe_direction *direction)
{
	unsigned int steps;
	int dx, dy, size_x, size_y;

	if (!touching) {
		titan2_swipe_init(swipe);
		return 0;
	}
	if (!swipe->down) {
		titan2_swipe_init(swipe);
		swipe->down = true;
		swipe->ignored = now_ns - last_key_ns < TITAN2_SWIPE_GUARD_NS;
	} else if (last_key_ns != swipe->key_ns) {
		swipe->ignored = true;
	}
	swipe->key_ns = last_key_ns;
	if (swipe->ignored || !x || x >= TITAN2_SWIPE_MAX_X || !y || y >= TITAN2_SWIPE_MAX_Y)
		return 0;
	if (!swipe->anchored) {
		swipe->anchor_x = x;
		swipe->anchor_y = y;
		swipe->anchored = true;
		return 0;
	}
	dx = (int)x - swipe->anchor_x;
	dy = (int)y - swipe->anchor_y;
	size_x = magnitude(dx);
	size_y = magnitude(dy);
	/* A size counts when it is at least 1.5 times the other one. */
	if (swipe->axis != TITAN2_SWIPE_AXIS_Y && size_x >= TITAN2_SWIPE_STEP_X &&
	    2 * size_x >= 3 * size_y) {
		swipe->axis = TITAN2_SWIPE_AXIS_X;
		steps = size_x / TITAN2_SWIPE_STEP_X;
		*direction = dx > 0 ? TITAN2_SWIPE_RIGHT : TITAN2_SWIPE_LEFT;
		swipe->anchor_x += (dx > 0 ? 1 : -1) * (int)steps * TITAN2_SWIPE_STEP_X;
		swipe->anchor_y = y;
		return steps;
	}
	if (swipe->axis != TITAN2_SWIPE_AXIS_X && size_y >= TITAN2_SWIPE_STEP_Y &&
	    2 * size_y >= 3 * size_x) {
		swipe->axis = TITAN2_SWIPE_AXIS_Y;
		steps = size_y / TITAN2_SWIPE_STEP_Y;
		*direction = dy > 0 ? TITAN2_SWIPE_DOWN : TITAN2_SWIPE_UP;
		swipe->anchor_y += (dy > 0 ? 1 : -1) * (int)steps * TITAN2_SWIPE_STEP_Y;
		swipe->anchor_x = x;
		return steps;
	}
	return 0;
}
