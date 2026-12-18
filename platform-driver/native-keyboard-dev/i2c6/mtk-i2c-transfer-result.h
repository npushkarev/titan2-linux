/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MTK_I2C_TRANSFER_RESULT_H
#define MTK_I2C_TRANSFER_RESULT_H
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

/* Callers supply the real controller masks. This is a software disposition,
 * not proof of physical completion or a change to the existing IRQ handler.
 */
static inline int t2_i2c_transfer_result(int waited, unsigned short status,
				       unsigned short completion_mask,
				       unsigned short arbitration_mask,
				       unsigned short nack_mask)
{
	/* ARLO may arrive alone: the unchanged IRQ handler then does not wake. */
	if (status & arbitration_mask)
		return -EAGAIN;
	if (waited <= 0)
		return -ETIMEDOUT;
	if (status & nack_mask)
		return -ENXIO;
	if (!(status & completion_mask))
		return -EIO;
	return 0;
}
#endif
