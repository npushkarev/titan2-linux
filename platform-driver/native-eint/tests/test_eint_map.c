/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

struct mtk_eint_pin {
	unsigned short number;
	unsigned char instance;
	unsigned char index;
	bool debounce;
	bool dual_edge;
	bool present;
	bool valid;
};

#include "../mtk-eint-map.h"
#include "mt6878-map-fixture.h"
#include "mt8196-map-fixture.h"

static void test_mt6878_sparse_map(void)
{
	struct mtk_eint_pin dense[216];
	unsigned int bank_counts[4];
	unsigned int i;
	static const unsigned int expected[] = { 58, 47, 12, 20 };

	assert(sizeof(mt6878_fixture) / sizeof(mt6878_fixture[0]) == 137);
	assert(mtk_eint_expand_map(mt6878_fixture, 137, dense, 216,
				   bank_counts, 4, 36) == 0);
	for (i = 0; i < 4; i++)
		assert(bank_counts[i] == expected[i]);

	for (i = 0; i < 216; i++) {
		bool expected_valid = i <= 116 || i >= 196;

		assert(dense[i].valid == expected_valid);
		if (expected_valid)
			assert(dense[i].number == i);
	}
	assert(dense[0].instance == 0 && dense[0].index == 0);
	assert(dense[116].instance == 1 && dense[116].index == 46);
	assert(dense[196].instance == 3 && dense[196].index == 0);
	assert(dense[215].instance == 3 && dense[215].index == 19);

	/* A real sparse IRQ hole and a partial final bank word must be rejected. */
	assert(!mtk_eint_status_line_valid(0, 58, 117, 216, dense));
	assert(!mtk_eint_status_line_valid(58, 58, 116, 216, dense));
	assert(mtk_eint_status_line_valid(57, 58, 115, 216, dense));
	assert(!mtk_eint_hwirq_valid(117, 216, dense));
	assert(!mtk_eint_hwirq_valid(~0UL, 216, dense));
}

static void test_mt8196_sparse_map(void)
{
	struct mtk_eint_pin dense[293];
	unsigned int bank_counts[5];
	static const unsigned int expected[] = { 75, 29, 58, 46, 22 };
	unsigned int i;

	assert(sizeof(mt8196_fixture) / sizeof(mt8196_fixture[0]) == 293);
	assert(mtk_eint_expand_map(mt8196_fixture, 293, dense, 293,
				   bank_counts, 5, 0) == 0);
	for (i = 0; i < 5; i++)
		assert(bank_counts[i] == expected[i]);
	assert(dense[0].valid && dense[51].valid && !dense[52].valid);
	assert(!dense[244].valid && dense[245].valid);
	assert(dense[292].valid);
	assert(!mtk_eint_hwirq_valid(52, 293, dense));
	assert(!mtk_eint_hwirq_valid(293, 293, dense));
}

static void assert_invalid_and_cleared(const struct mtk_eint_pin *src,
				       unsigned int count)
{
	struct mtk_eint_pin dense[8];
	unsigned int banks[2];
	unsigned int i;

	for (i = 0; i < 8; i++)
		dense[i].valid = true;
	banks[0] = banks[1] = 99;
	assert(mtk_eint_expand_map(src, count, dense, 8, banks, 2, 0) == -EINVAL);
	for (i = 0; i < 8; i++)
		assert(!dense[i].valid);
	assert(banks[0] == 0 && banks[1] == 0);
}

static void test_invalid_maps(void)
{
	static const struct mtk_eint_pin duplicate_hwirq[] = {
		{ .number = 2, .instance = 0, .index = 0 },
		{ .number = 2, .instance = 1, .index = 0 },
	};
	static const struct mtk_eint_pin out_of_range[] = {
		{ .number = 8, .instance = 0, .index = 0 },
	};
	static const struct mtk_eint_pin invalid_instance[] = {
		{ .number = 1, .instance = 2, .index = 0 },
	};
	static const struct mtk_eint_pin duplicate_line[] = {
		{ .number = 0, .instance = 0, .index = 0 },
		{ .number = 1, .instance = 0, .index = 0 },
	};
	static const struct mtk_eint_pin gapped_bank[] = {
		{ .number = 0, .instance = 0, .index = 0 },
		{ .number = 1, .instance = 0, .index = 2 },
	};

	assert_invalid_and_cleared(duplicate_hwirq, 2);
	assert_invalid_and_cleared(out_of_range, 1);
	assert_invalid_and_cleared(invalid_instance, 1);
	assert_invalid_and_cleared(duplicate_line, 2);
	assert_invalid_and_cleared(gapped_bank, 2);
}

static void test_legacy_dense_map(void)
{
	struct mtk_eint_pin dense[4];
	unsigned int banks[2];

	assert(mtk_eint_expand_map(NULL, 0, dense, 4, banks, 2, 2) == 0);
	assert(banks[0] == 4 && banks[1] == 0);
	assert(dense[0].valid && dense[3].valid);
	assert(dense[1].debounce && !dense[2].debounce);
}

int main(void)
{
	test_mt6878_sparse_map();
	test_mt8196_sparse_map();
	test_invalid_maps();
	test_legacy_dense_map();
	puts("EINT map tests passed");
	return 0;
}
