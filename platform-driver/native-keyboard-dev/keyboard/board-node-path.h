/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TITAN2_BOARD_NODE_PATH_H
#define TITAN2_BOARD_NODE_PATH_H

#include <linux/of.h>

/* of_node->full_name is not an absolute path on the reviewed 6.1 FDT kernel.
 * Compare the node object returned by the OF path lookup instead, and balance
 * the lookup reference on every successful lookup.
 */
static inline bool titan2_node_is_at_path(const struct device_node *node,
						  const char *path)
{
	struct device_node *expected;
	bool matches;

	if (!node || !path)
		return false;
	expected = of_find_node_by_path(path);
	if (!expected)
		return false;
	matches = expected == node;
	of_node_put(expected);
	return matches;
}

#endif /* TITAN2_BOARD_NODE_PATH_H */
