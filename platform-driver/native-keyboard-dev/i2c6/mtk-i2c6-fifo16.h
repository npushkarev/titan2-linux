/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef T2_I2C6_FIFO16_H
#define T2_I2C6_FIFO16_H
#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/string.h>
#include <linux/types.h>

#define T2_I2C6_FIFO_BYTES 16
/* Kernel DMA-safe buffer hint is not a wire-protocol modifier. */
#define T2_I2C6_MSG_FLAGS_OK (I2C_M_RD | I2C_M_DMA_SAFE)

/* Private byte-I/O contract, not an ownership or bus-fault recovery API.
 * The real adapter below uses readb/writeb; a bus exception cannot magically
 * become errno. 0 means one complete byte request, positive status is invalid.
 */
struct t2_i2c6_fifo_io {
	void *context;
	int (*read_byte)(void *context, u8 *value);
	int (*write_byte)(void *context, u8 value);
};

static inline int t2_i2c6_shape(const struct i2c_msg *msgs, int num,
			       bool *fifo)
{
	bool small = true;
	int i;

	if (!msgs || !fifo || (num != 1 && num != 2))
		return -EOPNOTSUPP;
	for (i = 0; i < num; i++) {
		if (!msgs[i].buf || !msgs[i].len || msgs[i].addr > 0x7f ||
		    (msgs[i].flags & ~T2_I2C6_MSG_FLAGS_OK))
			return -EOPNOTSUPP;
		if (msgs[i].len > T2_I2C6_FIFO_BYTES)
			small = false;
	}
	if (num == 2 && ((msgs[0].flags & ~I2C_M_DMA_SAFE) ||
			(msgs[1].flags & ~I2C_M_DMA_SAFE) != I2C_M_RD ||
			msgs[0].addr != msgs[1].addr))
		return -EOPNOTSUPP;
	*fifo = small;
	return 0;
}

static inline int t2_i2c6_fifo_out(const struct t2_i2c6_fifo_io *io,
				  const u8 *bytes, unsigned int length)
{
	unsigned int i;
	int ret;

	if (!io || !io->write_byte || !bytes || !length ||
	    length > T2_I2C6_FIFO_BYTES)
		return -EINVAL;
	for (i = 0; i < length; i++) {
		ret = io->write_byte(io->context, bytes[i]);
		if (ret)
			return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static inline int t2_i2c6_fifo_in(const struct t2_i2c6_fifo_io *io,
				 u8 *bytes, unsigned int length)
{
	u8 pending[T2_I2C6_FIFO_BYTES] = { 0 };
	unsigned int i;
	int ret;

	if (!io || !io->read_byte || !bytes || !length ||
	    length > T2_I2C6_FIFO_BYTES)
		return -EINVAL;
	for (i = 0; i < length; i++) {
		ret = io->read_byte(io->context, &pending[i]);
		if (ret)
			return ret < 0 ? ret : -EIO;
	}
	memcpy(bytes, pending, length);
	return 0;
}
#endif
