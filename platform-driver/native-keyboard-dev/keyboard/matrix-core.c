// SPDX-License-Identifier: GPL-2.0-only
/* Original portable implementation from independently recovered board
 * protocol, not copied vendor C. Provenance: recovered-contract.json.
 */
#include "matrix-core.h"

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

#define AW_INPUT 0x00U
#define AW_OUTPUT 0x02U
#define AW_DIRECTION 0x04U
#define AW_GPIO_MODE 0x12U

/* Input-major table: input ordinal * 7 + output ordinal. Literal Linux
 * keycodes include stock vendor events 251/253/580 and stock aliases.
 * ELF has a 64th CUT/137 record, unreachable with the reviewed 9x7 masks.
 */
static const unsigned short keycodes[TITAN2_MATRIX_KEYS] = {
	21, 20, 34, 35, 57, 48, 59,
	22, 19, 33, 36, 47, 49, 22,
	23, 18, 32, 37, 46, 50, 37,
	24, 17, 31, 38, 45, 28, 33,
	25, 16, 30, 14, 44, 44, 45,
	42, 29, 1, 125, 68, 49, 50,
	56, 108, 103, 28, 87, 183, 222,
	52, 105, 106, 57, 115, 128, 129,
	100, 131, 132, 133, 134, 135, 136,
};

unsigned int titan2_matrix_keycode(unsigned int input, unsigned int output)
{
	if (input >= TITAN2_MATRIX_INPUTS || output >= TITAN2_MATRIX_OUTPUTS)
		return 0;
	return keycodes[input * TITAN2_MATRIX_OUTPUTS + output];
}

static bool any_pressed(const struct titan2_matrix *matrix)
{
	unsigned int output;

	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		if (matrix->samples[output] != TITAN2_MATRIX_INPUT_MASK)
			return true;
	return false;
}

static int available(const struct titan2_matrix *matrix)
{
	if (matrix->stopped)
		return -ENODEV;
	if (matrix->faulted)
		return -EIO;
	if (matrix->paused)
		return -EAGAIN;
	return 0;
}

static void clear_result(const struct titan2_matrix *matrix,
			 struct titan2_matrix_result *result)
{
	memset(result, 0, sizeof(*result));
	result->any_pressed = any_pressed(matrix);
}

int titan2_matrix_init(struct titan2_matrix *matrix,
		       const struct titan2_matrix_io *io)
{
	unsigned int output;

	if (!matrix || !io || !io->read_pair || !io->write_pair || !io->event)
		return -EINVAL;
	memset(matrix, 0, sizeof(*matrix));
	matrix->io = *io;
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		matrix->samples[output] = TITAN2_MATRIX_INPUT_MASK;
	return 0;
}

int titan2_matrix_enable_logical_keys(struct titan2_matrix *matrix)
{
	int error;

	if (!matrix || !matrix->io.read_pair || !matrix->io.write_pair ||
	    !matrix->io.event)
		return -EINVAL;
	error = available(matrix);
	if (error)
		return error;
	if (any_pressed(matrix))
		return -EBUSY;
	matrix->logical_keys = true;
	return 0;
}

/* Snapshot-based logical lifetime: no persistent per-key counter to drift on
 * a failed scan. Report at the first changed position of this literal code,
 * but only if its complete old/new occupancy differs. The caller validates
 * the entire sample before invoking this helper and serializes callbacks.
 */
static bool logical_key_edge(const struct titan2_matrix *matrix,
			     const unsigned short samples[TITAN2_MATRIX_OUTPUTS],
			     unsigned int input, unsigned int output)
{
	unsigned int i, o, code = titan2_matrix_keycode(input, output);
	bool old_held = false, new_held = false;

	for (o = 0; o < TITAN2_MATRIX_OUTPUTS; ++o)
		for (i = 0; i < TITAN2_MATRIX_INPUTS; ++i) {
			unsigned short bit = (unsigned short)(1U << i);

			if (titan2_matrix_keycode(i, o) != code)
				continue;
			if ((o < output || (o == output && i < input)) &&
			    ((matrix->samples[o] ^ samples[o]) & bit))
				return false;
			old_held |= !(matrix->samples[o] & bit);
			new_held |= !(samples[o] & bit);
		}
	return old_held != new_held;
}

static void position_event(struct titan2_matrix *matrix, unsigned int input,
			   unsigned int output, bool pressed)
{
	matrix->io.event(matrix->io.context, 1,
			titan2_matrix_keycode(input, output), pressed ? 1 : 0);
	matrix->io.event(matrix->io.context, 0, 0, 0);
}

int titan2_matrix_apply(struct titan2_matrix *matrix,
			const unsigned short samples[TITAN2_MATRIX_OUTPUTS],
			struct titan2_matrix_result *result)
{
	unsigned int output, input;
	int error;

	if (!matrix || !samples || !result)
		return -EINVAL;
	clear_result(matrix, result);
	error = available(matrix);
	if (error)
		return error;
	/* Validate the entire transaction before changing state or reporting. */
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		if (samples[output] & ~TITAN2_MATRIX_INPUT_MASK)
			return -EINVAL;
	/* Stock scan/report order is output first, then ascending input pin. */
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output) {
		unsigned short changed = matrix->samples[output] ^ samples[output];

		for (input = 0; input < TITAN2_MATRIX_INPUTS; ++input) {
			unsigned short bit = (unsigned short)(1U << input);

			if (changed & bit) {
				if (!matrix->logical_keys ||
				    logical_key_edge(matrix, samples, input, output))
					position_event(matrix, input, output,
						       !(samples[output] & bit));
				++result->changed_positions;
			}
		}
	}
	memcpy(matrix->samples, samples, sizeof(matrix->samples));
	result->any_pressed = any_pressed(matrix);
	return 0;
}

static int read_pair(struct titan2_matrix *matrix, unsigned char reg,
		     unsigned short *value)
{
	unsigned char bytes[2] = { 0, 0 };
	int count = matrix->io.read_pair(matrix->io.context, reg, bytes);

	if (count < 0)
		return count;
	if (count != 2)
		return -EIO;
	*value = (unsigned short)(bytes[0] | ((unsigned int)bytes[1] << 8));
	return 0;
}

static int write_direction(struct titan2_matrix *matrix, unsigned short value)
{
	unsigned char bytes[3] = { AW_DIRECTION, (unsigned char)value,
				  (unsigned char)(value >> 8) };
	int count = matrix->io.write_pair(matrix->io.context, bytes);

	if (count < 0)
		return count;
	return count == 3 ? 0 : -EIO;
}

int titan2_matrix_scan(struct titan2_matrix *matrix,
		       struct titan2_matrix_result *result)
{
	unsigned short samples[TITAN2_MATRIX_OUTPUTS];
	unsigned short direction, entry_direction, value;
	unsigned int output;
	int error;
	bool touched = false;

	if (!matrix || !result)
		return -EINVAL;
	clear_result(matrix, result);
	error = available(matrix);
	if (error)
		return error;
	/* These are read-only admission checks, not chip initialization. Never
	 * turn an LED into an output or drive a high latch into another output.
	 */
	error = read_pair(matrix, AW_GPIO_MODE, &value);
	if (error)
		return error;
	if (value != 0xffffU)
		return -EINVAL;
	error = read_pair(matrix, AW_OUTPUT, &value);
	if (error)
		return error;
	if (value & TITAN2_MATRIX_OUTPUT_MASK)
		return -EINVAL;
	error = read_pair(matrix, AW_DIRECTION, &entry_direction);
	if (error)
		return error;
	if ((entry_direction & TITAN2_MATRIX_INPUT_MASK) !=
	    TITAN2_MATRIX_INPUT_MASK)
		return -EINVAL;

	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output) {
		error = read_pair(matrix, AW_DIRECTION, &direction);
		if (error)
			break;
		if ((direction & TITAN2_MATRIX_INPUT_MASK) !=
		    TITAN2_MATRIX_INPUT_MASK) {
			error = -EIO;
			break;
		}
		direction |= TITAN2_MATRIX_OUTPUT_MASK;
		direction &= (unsigned short)~(1U << (output + 9U));
		/* A failed/short write can still change hardware. Restore even then. */
		touched = true;
		error = write_direction(matrix, direction);
		if (error)
			break;
		error = read_pair(matrix, AW_INPUT, &value);
		if (error)
			break;
		samples[output] = value & TITAN2_MATRIX_INPUT_MASK;
	}
	if (touched) {
		result->cleanup_error = write_direction(matrix, entry_direction);
		if (result->cleanup_error) {
			matrix->faulted = true;
			if (!error)
				error = result->cleanup_error;
		}
	}
	if (error)
		return error;
	return titan2_matrix_apply(matrix, samples, result);
}

void titan2_matrix_pause(struct titan2_matrix *matrix)
{
	if (matrix && !matrix->stopped)
		matrix->paused = true;
}

void titan2_matrix_resume(struct titan2_matrix *matrix)
{
	if (matrix && !matrix->stopped)
		matrix->paused = false;
}

static void logical_key_stop(struct titan2_matrix *matrix)
{
	unsigned short released[TITAN2_MATRIX_OUTPUTS];
	unsigned int input, output;

	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		released[output] = TITAN2_MATRIX_INPUT_MASK;
	/* Keep the whole old snapshot intact until every edge is decided. */
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output)
		for (input = 0; input < TITAN2_MATRIX_INPUTS; ++input)
			if (!(matrix->samples[output] & (1U << input)) &&
			    logical_key_edge(matrix, released, input, output))
				position_event(matrix, input, output, false);
	memcpy(matrix->samples, released, sizeof(matrix->samples));
}

void titan2_matrix_stop(struct titan2_matrix *matrix)
{
	unsigned int input, output;

	if (!matrix || matrix->stopped)
		return;
	matrix->stopped = true;
	if (matrix->logical_keys) {
		logical_key_stop(matrix);
		return;
	}
	for (output = 0; output < TITAN2_MATRIX_OUTPUTS; ++output) {
		for (input = 0; input < TITAN2_MATRIX_INPUTS; ++input)
			if (!(matrix->samples[output] & (1U << input)))
				position_event(matrix, input, output, false);
		matrix->samples[output] = TITAN2_MATRIX_INPUT_MASK;
	}
}
