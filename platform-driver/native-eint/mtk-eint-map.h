/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shared validation/expansion for MediaTek EINT pin maps.
 *
 * The source tables are keyed by the Linux hardware IRQ number.  They are
 * not necessarily dense: expand them into an ap_num-sized map before any
 * interrupt-controller registers are touched.
 */
#ifndef MTK_EINT_MAP_H
#define MTK_EINT_MAP_H

#define MTK_EINT_INSTANCE_INVALID 0xff

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

static inline void mtk_eint_clear_map(struct mtk_eint_pin *pins,
				      unsigned int ap_num,
				      unsigned int *base_pin_num,
				      unsigned int nbase)
{
	unsigned int i;

	for (i = 0; i < ap_num; i++) {
		memset(&pins[i], 0, sizeof(pins[i]));
		pins[i].number = i;
	}
	memset(base_pin_num, 0, nbase * sizeof(*base_pin_num));
}

/*
 * Expand keyed entries into dense hwirq slots.  A zero source count means
 * the legacy implicit layout: one EINT per hwirq on instance zero.
 * On error, outputs are cleared, so callers cannot accidentally use a
 * partially accepted map.
 */
static inline int
mtk_eint_expand_map(const struct mtk_eint_pin *src, unsigned int src_count,
		    struct mtk_eint_pin *pins, unsigned int ap_num,
		    unsigned int *base_pin_num, unsigned int nbase,
		    unsigned int db_cnt)
{
	unsigned int i, j, inst;

	if (!pins || !base_pin_num || !ap_num || !nbase)
		return -EINVAL;

	mtk_eint_clear_map(pins, ap_num, base_pin_num, nbase);
	if (src_count > ap_num || (src_count && !src))
		goto invalid;

	if (!src_count) {
		for (i = 0; i < ap_num; i++) {
			pins[i].instance = 0;
			pins[i].index = i;
			pins[i].debounce = i < db_cnt;
			pins[i].present = true;
			pins[i].valid = true;
		}
		base_pin_num[0] = ap_num;
		return 0;
	}

	for (i = 0; i < src_count; i++) {
		if (src[i].number >= ap_num || pins[src[i].number].present)
			goto invalid;
		pins[src[i].number].present = true;
		pins[src[i].number].number = src[i].number;

		/* MediaTek uses 0xff to mark a defined but non-EINT pin. */
		if (src[i].instance == MTK_EINT_INSTANCE_INVALID) {
			if (src[i].index || src[i].debounce || src[i].dual_edge)
				goto invalid;
			continue;
		}
		if (src[i].instance >= nbase)
			goto invalid;

		/* A physical line may appear only once in an instance. */
		for (j = 0; j < i; j++)
			if (src[j].instance != MTK_EINT_INSTANCE_INVALID &&
			    src[j].instance == src[i].instance &&
			    src[j].index == src[i].index)
				goto invalid;

		pins[src[i].number] = src[i];
		pins[src[i].number].present = true;
		pins[src[i].number].valid = true;
		base_pin_num[src[i].instance]++;
	}

	/* Unique indexes below the per-instance count must form 0..count-1. */
	for (i = 0; i < src_count; i++) {
		if (src[i].instance == MTK_EINT_INSTANCE_INVALID)
			continue;
		inst = src[i].instance;
		if (src[i].index >= base_pin_num[inst])
			goto invalid;
	}

	return 0;

invalid:
	mtk_eint_clear_map(pins, ap_num, base_pin_num, nbase);
	return -EINVAL;
}

static inline int mtk_eint_hwirq_valid(unsigned long hwirq,
				       unsigned int ap_num,
				       const struct mtk_eint_pin *pins)
{
	return pins && hwirq < ap_num && pins[hwirq].valid;
}

/* True only when a status bit maps to an actual line in its bank. */
static inline int mtk_eint_status_line_valid(unsigned int bit,
					     unsigned int bank_pin_count,
					     unsigned int hwirq,
					     unsigned int ap_num,
					     const struct mtk_eint_pin *pins)
{
	return bit < bank_pin_count && mtk_eint_hwirq_valid(hwirq, ap_num, pins);
}

#endif /* MTK_EINT_MAP_H */
