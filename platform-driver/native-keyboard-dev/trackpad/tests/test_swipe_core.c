// SPDX-License-Identifier: GPL-2.0-only
/* The cases of SurfaceTests in keyboard/tests/test_keys.py, and what frames add to them. Synthetic
 * touches only: a pass says nothing about the real pad.
 *
 * cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *    ../module/swipe-core.c test_swipe_core.c -o /tmp/test-swipe && /tmp/test-swipe
 */
#include "../module/swipe-core.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define MS 1000000LL
#define START (10000 * MS)
#define STEP_MS 20

struct point { unsigned int x, y; };

/* Arrows as letters, l r u d, in the order they were typed. */
struct typed { char keys[64]; unsigned int count; };

static void frame(struct titan2_swipe *swipe, bool touching, struct point p, long long now,
		  long long last_key, struct typed *out)
{
	enum titan2_swipe_direction direction = TITAN2_SWIPE_LEFT;
	unsigned int steps = titan2_swipe_frame(swipe, touching, p.x, p.y, now, last_key, &direction);

	while (steps--) {
		assert(out->count < sizeof(out->keys) - 1);
		out->keys[out->count++] = "lrud"[direction];
	}
}

/* A whole touch, then the lift, with last_key as the time of the last key press. */
static const char *touch(const struct point *points, unsigned int count, long long last_key)
{
	static struct typed out;
	struct titan2_swipe swipe;
	const struct point none = { 0, 0 };
	unsigned int i;

	memset(&out, 0, sizeof(out));
	titan2_swipe_init(&swipe);
	for (i = 0; i < count; ++i)
		frame(&swipe, true, points[i], START + i * STEP_MS * MS, last_key, &out);
	frame(&swipe, false, none, START + count * STEP_MS * MS, last_key, &out);
	return out.keys;
}

#define POINTS(...) (const struct point[]){ __VA_ARGS__ }
#define COUNT(...) (sizeof((const struct point[]){ __VA_ARGS__ }) / sizeof(struct point))
#define TOUCH(key, ...) touch(POINTS(__VA_ARGS__), COUNT(__VA_ARGS__), (key))
#define NO_KEY TITAN2_SWIPE_NO_KEY

static void test_horizontal_swipes_step_per_distance(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {300, 400}, {420, 405}, {560, 410}, {700, 400}), "rrr"));
	assert(!strcmp(TOUCH(NO_KEY, {1200, 300}, {1000, 310}, {900, 300}), "ll"));
}

static void test_vertical_swipes(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {600, 600}, {610, 480}, {600, 360}), "uu"));
	assert(!strcmp(TOUCH(NO_KEY, {600, 100}, {605, 230}), "d"));
}

static void test_first_sample_pinned_to_the_maximum_is_skipped(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {1440, 720}, {1100, 650}, {980, 650}, {860, 650}), "ll"));
}

static void test_axis_locks_after_the_first_step(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {300, 400}, {430, 400}, {440, 250}, {450, 100}), "r"));
}

static void test_taps_and_small_moves_do_nothing(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {500, 300}), ""));
	assert(!strcmp(TOUCH(NO_KEY, {500, 300}, {560, 330}, {520, 290}), ""));
}

static void test_touch_right_after_typing_is_ignored(void)
{
	assert(!strcmp(TOUCH(START - 100 * MS, {300, 400}, {700, 400}), ""));
	assert(!strcmp(TOUCH(START - 900 * MS, {300, 400}, {700, 400}), "rrr"));
	/* The guard ends at exactly its length, as now - last < guard does in the original. */
	assert(!strcmp(TOUCH(START - TITAN2_SWIPE_GUARD_NS + 1, {300, 400}, {700, 400}), ""));
	assert(!strcmp(TOUCH(START - TITAN2_SWIPE_GUARD_NS, {300, 400}, {700, 400}), "rrr"));
}

static void test_one_frame_can_carry_several_arrows(void)
{
	assert(!strcmp(TOUCH(NO_KEY, {100, 400}, {500, 400}), "rrr"));
	assert(!strcmp(TOUCH(NO_KEY, {500, 100}, {500, 500}), "ddd"));
}

static void test_movement_without_a_dominant_axis_waits(void)
{
	/* 130 across and 130 down is neither; it stays anchored until one axis wins. */
	assert(!strcmp(TOUCH(NO_KEY, {300, 300}, {430, 430}), ""));
	assert(!strcmp(TOUCH(NO_KEY, {300, 300}, {430, 430}, {700, 430}), "rrr"));
}

static void test_samples_at_the_edges_are_skipped_midway(void)
{
	/* The sample at 0 and the one at the maximum neither anchor nor step. */
	assert(!strcmp(TOUCH(NO_KEY, {0, 400}, {300, 0}, {300, 400}, {1440, 400}, {430, 400}), "r"));
}

static void test_key_press_during_a_touch_ends_it(void)
{
	struct titan2_swipe swipe;
	struct typed out;

	memset(&out, 0, sizeof(out));
	titan2_swipe_init(&swipe);
	frame(&swipe, true, (struct point){ 300, 400 }, START, NO_KEY, &out);
	frame(&swipe, true, (struct point){ 430, 400 }, START + MS, NO_KEY, &out);
	assert(out.count == 1);
	frame(&swipe, true, (struct point){ 440, 400 }, START + 2 * MS, START + 2 * MS, &out);
	frame(&swipe, true, (struct point){ 900, 400 }, START + 900 * MS, START + 2 * MS, &out);
	assert(out.count == 1);
	/* The next touch starts clean once the guard has passed. */
	frame(&swipe, false, (struct point){ 0, 0 }, START + 901 * MS, START + 2 * MS, &out);
	frame(&swipe, true, (struct point){ 300, 400 }, START + 902 * MS, START + 2 * MS, &out);
	frame(&swipe, true, (struct point){ 430, 400 }, START + 903 * MS, START + 2 * MS, &out);
	assert(out.count == 2);
}

static void test_a_lift_forgets_the_touch(void)
{
	struct titan2_swipe swipe;
	struct typed out;

	memset(&out, 0, sizeof(out));
	titan2_swipe_init(&swipe);
	frame(&swipe, true, (struct point){ 300, 400 }, START, NO_KEY, &out);
	frame(&swipe, true, (struct point){ 430, 400 }, START + MS, NO_KEY, &out);
	frame(&swipe, false, (struct point){ 0, 0 }, START + 2 * MS, NO_KEY, &out);
	/* A new anchor and a new axis: no jump from the old position, and vertical is allowed. */
	frame(&swipe, true, (struct point){ 1000, 100 }, START + 3 * MS, NO_KEY, &out);
	frame(&swipe, true, (struct point){ 1000, 220 }, START + 4 * MS, NO_KEY, &out);
	assert(out.count == 2 && !memcmp(out.keys, "rd", 2));
}

int main(void)
{
	test_horizontal_swipes_step_per_distance();
	test_vertical_swipes();
	test_first_sample_pinned_to_the_maximum_is_skipped();
	test_axis_locks_after_the_first_step();
	test_taps_and_small_moves_do_nothing();
	test_touch_right_after_typing_is_ignored();
	test_one_frame_can_carry_several_arrows();
	test_movement_without_a_dominant_axis_waits();
	test_samples_at_the_edges_are_skipped_midway();
	test_key_press_during_a_touch_ends_it();
	test_a_lift_forgets_the_touch();
	puts("swipe-core: all groups passed");
	return 0;
}
