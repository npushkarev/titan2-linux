// SPDX-License-Identifier: GPL-2.0-only
/* Independently reconstructed from stock aw9523_key, not copied vendor C.
 * Frozen matrix provenance: recovered-contract.json. Adapter provenance and
 * lifecycle deviations are recorded separately in candidate-proof.json.
 */
#include "control-core.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

static int read_bytes(struct titan2_keyboard *keyboard, unsigned char reg,
		      unsigned char *bytes, unsigned int length)
{
	int ret = keyboard->io.read(keyboard->io.context, reg, bytes, length);

	return ret < 0 ? ret : (ret == 2 ? 0 : -EIO);
}

static int write_bytes(struct titan2_keyboard *keyboard, unsigned char reg,
		       unsigned short value, unsigned int length)
{
	unsigned char bytes[3] = {reg, (unsigned char)value,
				 (unsigned char)(value >> 8)};
	int ret = keyboard->io.write(keyboard->io.context, bytes, length);

	return ret < 0 ? ret : (ret == (int)length ? 0 : -EIO);
}

static int matrix_read(void *context, unsigned char reg, unsigned char bytes[2])
{
	struct titan2_keyboard *keyboard = context;

	return keyboard->io.read(keyboard->io.context, reg, bytes, 2);
}

static int matrix_write(void *context, const unsigned char bytes[3])
{
	struct titan2_keyboard *keyboard = context;

	return keyboard->io.write(keyboard->io.context, bytes, 3);
}

static void matrix_event(void *context, unsigned int type, unsigned int code,
			 int value)
{
	struct titan2_keyboard *keyboard = context;

	keyboard->io.event(keyboard->io.context, type, code, value);
}

static void result_clear(struct titan2_keyboard_result *result)
{
	memset(result, 0, sizeof(*result));
}

static int zero_status(int ret)
{
	return ret > 0 ? -EIO : ret;
}

static int cleanup(struct titan2_keyboard *keyboard)
{
	int first = 0, ret;

	if (keyboard->reset_touched && !keyboard->reset_asserted) {
		ret = zero_status(keyboard->io.reset(keyboard->io.context, false));
		if (!ret)
			keyboard->reset_asserted = true;
		else
			first = ret;
	}
	if (keyboard->supply_owned) {
		ret = zero_status(keyboard->io.supply(keyboard->io.context, false));
		if (!ret)
			keyboard->supply_owned = false;
		else if (!first)
			first = ret;
	}
	return first;
}

static int fault(struct titan2_keyboard *keyboard, int error,
		 struct titan2_keyboard_result *result)
{
	keyboard->faulted = true;
	keyboard->initialized = false;
	/* A fault must not leave keys held in userspace. No partial failed scan
	 * is published by matrix-core; previously reported holds are released.
	 */
	titan2_matrix_stop(&keyboard->matrix);
	result->cleanup_error = cleanup(keyboard);
	return error;
}

static int acknowledge(struct titan2_keyboard *keyboard)
{
	unsigned char value;
	int ret = read_bytes(keyboard, 0, &value, 1);

	return ret ? ret : read_bytes(keyboard, 1, &value, 1);
}

int titan2_keyboard_init(struct titan2_keyboard *keyboard,
			 const struct titan2_keyboard_io *io)
{
	struct titan2_matrix_io matrix_io;

	if (!keyboard || !io || !io->read || !io->write || !io->supply ||
	    !io->reset || !io->delay_us || !io->event)
		return -EINVAL;
	memset(keyboard, 0, sizeof(*keyboard));
	keyboard->io = *io;
	matrix_io.context = keyboard;
	matrix_io.read_pair = matrix_read;
	matrix_io.write_pair = matrix_write;
	matrix_io.event = matrix_event;
	return titan2_matrix_init(&keyboard->matrix, &matrix_io);
}

int titan2_keyboard_start(struct titan2_keyboard *keyboard,
			  struct titan2_keyboard_result *result)
{
	unsigned char id = 0, control = 0;
	unsigned int attempt;
	int ret;

	if (!keyboard || !result)
		return -EINVAL;
	result_clear(result);
	if (keyboard->stopped)
		return -ENODEV;
	if (keyboard->faulted)
		return -EIO;
	if (keyboard->initialized || keyboard->supply_owned)
		return -EBUSY;
	ret = zero_status(keyboard->io.supply(keyboard->io.context, true));
	if (ret)
		return fault(keyboard, ret, result);
	keyboard->supply_owned = true;
	/* A failed GPIO operation may still have changed the line. */
	keyboard->reset_touched = true;
	ret = zero_status(keyboard->io.reset(keyboard->io.context, true));
	if (ret)
		goto fail;
	keyboard->io.delay_us(keyboard->io.context, 1000);
	ret = zero_status(keyboard->io.reset(keyboard->io.context, false));
	if (ret)
		goto fail;
	keyboard->reset_asserted = true;
	keyboard->io.delay_us(keyboard->io.context, 1000);
	/* Mark unknown before a possibly partial transition. */
	keyboard->reset_asserted = false;
	ret = zero_status(keyboard->io.reset(keyboard->io.context, true));
	if (ret)
		goto fail;
	keyboard->io.delay_us(keyboard->io.context, 6000);
	for (attempt = 0; attempt < 5; ++attempt) {
		ret = read_bytes(keyboard, 0x10, &id, 1);
		if (ret)
			goto fail;
		if (id == 0x23)
			break;
		if (attempt != 4)
			keyboard->io.delay_us(keyboard->io.context, 5000);
	}
	if (id != 0x23) {
		ret = -ENODEV;
		goto fail;
	}
	ret = write_bytes(keyboard, 6, 0xffff, 3);
	if (ret)
		goto fail;
	/* Stock's misleading set_gpio_low_output helper writes I2C latches2/3;
	 * it never drives SoC GPIO21. Zero latches before selecting outputs.
	 */
	ret = write_bytes(keyboard, 2, 0, 3);
	if (ret)
		goto fail;
	ret = write_bytes(keyboard, 0x12, 0xffff, 3);
	if (ret)
		goto fail;
	ret = write_bytes(keyboard, 4, TITAN2_MATRIX_INPUT_MASK, 3);
	if (ret)
		goto fail;
	ret = read_bytes(keyboard, 0x11, &control, 1);
	if (ret)
		goto fail;
	ret = write_bytes(keyboard, 0x11, control | 0x10U, 2);
	if (ret)
		goto fail;
	ret = acknowledge(keyboard);
	if (ret)
		goto fail;
	keyboard->initialized = true;
	return 0;
fail:
	return fault(keyboard, ret, result);
}

bool titan2_keyboard_active(const struct titan2_keyboard *keyboard)
{
	return keyboard && keyboard->initialized && !keyboard->stopped &&
		!keyboard->faulted && !keyboard->pm_paused &&
		!keyboard->display_paused;
}

bool titan2_keyboard_quiesced(const struct titan2_keyboard *keyboard)
{
	return keyboard && (keyboard->faulted || keyboard->stopped) &&
		keyboard->reset_asserted;
}

static int ready(const struct titan2_keyboard *keyboard)
{
	if (keyboard->stopped)
		return -ENODEV;
	if (keyboard->faulted || !keyboard->initialized)
		return -EIO;
	return titan2_keyboard_active(keyboard) ? 0 : -EAGAIN;
}

int titan2_keyboard_interrupt(struct titan2_keyboard *keyboard,
			      struct titan2_keyboard_result *result)
{
	int ret;

	if (!keyboard || !result)
		return -EINVAL;
	result_clear(result);
	ret = ready(keyboard);
	if (ret)
		return ret;
	ret = write_bytes(keyboard, 6, 0xffff, 3);
	if (!ret)
		ret = acknowledge(keyboard);
	if (ret)
		return fault(keyboard, ret, result);
	result->wait = TITAN2_KEYBOARD_IRQ_DELAY_US;
	return 0;
}

int titan2_keyboard_step(struct titan2_keyboard *keyboard,
			 struct titan2_keyboard_result *result)
{
	unsigned char bytes[2];
	unsigned short value;
	int ret;

	if (!keyboard || !result)
		return -EINVAL;
	result_clear(result);
	ret = ready(keyboard);
	if (ret)
		return ret;
	ret = write_bytes(keyboard, 6, 0xffff, 3);
	if (ret)
		goto fail;
	ret = titan2_matrix_scan(&keyboard->matrix, &result->matrix);
	if (ret)
		goto fail;
	if (result->matrix.any_pressed) {
		result->wait = TITAN2_KEYBOARD_POLL_US;
		return 0;
	}
	ret = write_bytes(keyboard, 4, TITAN2_MATRIX_INPUT_MASK, 3);
	if (!ret)
		ret = acknowledge(keyboard);
	if (!ret)
		ret = write_bytes(keyboard, 6, TITAN2_MATRIX_OUTPUT_MASK, 3);
	if (!ret)
		ret = read_bytes(keyboard, 0, bytes, 2);
	if (ret)
		goto fail;
	value = (unsigned short)(bytes[0] | ((unsigned int)bytes[1] << 8));
	if ((value & TITAN2_MATRIX_INPUT_MASK) != TITAN2_MATRIX_INPUT_MASK) {
		ret = write_bytes(keyboard, 6, 0xffff, 3);
		if (ret)
			goto fail;
		result->wait = TITAN2_KEYBOARD_POLL_US;
	}
	return 0;
fail:
	return fault(keyboard, ret, result);
}

int titan2_keyboard_pause(struct titan2_keyboard *keyboard, bool display,
			  bool pause, struct titan2_keyboard_result *result)
{
	bool was_paused, now_paused;
	int ret;

	if (!keyboard || !result)
		return -EINVAL;
	result_clear(result);
	if (keyboard->stopped)
		return -ENODEV;
	if (keyboard->faulted)
		return -EIO;
	was_paused = keyboard->pm_paused || keyboard->display_paused;
	if (display)
		keyboard->display_paused = pause;
	else
		keyboard->pm_paused = pause;
	now_paused = keyboard->pm_paused || keyboard->display_paused;
	if (was_paused == now_paused)
		return 0;
	if (!now_paused) {
		titan2_matrix_resume(&keyboard->matrix);
		return 0;
	}
	titan2_matrix_pause(&keyboard->matrix);
	if (!keyboard->initialized)
		return 0;
	ret = write_bytes(keyboard, 6, 0xffff, 3);
	return ret ? fault(keyboard, ret, result) : 0;
}

int titan2_keyboard_stop(struct titan2_keyboard *keyboard,
			 struct titan2_keyboard_result *result)
{
	if (!keyboard || !result)
		return -EINVAL;
	result_clear(result);
	keyboard->stopped = true;
	keyboard->initialized = false;
	titan2_matrix_stop(&keyboard->matrix);
	if (!keyboard->terminal_cleanup_done) {
		keyboard->terminal_cleanup_done = true;
		result->cleanup_error = cleanup(keyboard);
	}
	return result->cleanup_error;
}
