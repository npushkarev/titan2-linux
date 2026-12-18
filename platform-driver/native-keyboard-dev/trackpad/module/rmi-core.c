// SPDX-License-Identifier: GPL-2.0-only
/*
 * Development variant of ../../../rmi-touch/rmi-core.c for a pad this driver powers and
 * resets itself. The candidate there accepts only a pad somebody else configured and whose
 * layout is pinned in a device tree; after our own reset the pad is unconfigured, and no
 * layout has been captured yet. So this one takes the layout it reads and performs the
 * stock driver's configuration writes.
 *
 * Register contract, from synaptics_1403_touch.ko (build ID d5388913...):
 * PDT, F01 and F12 offsets: synaptics_rmi4_query_device, 0x11da8.
 * Writes: 0x12764 Control28 = 0xdf, 0x12c54 F01 interrupt enable, 0x12d4c F01 control | 0x80.
 * Reset: 0x11f78 F01 command = 1, 0x11f84 200 ms, then the status check of 0x11f9c..0x120b8.
 * Frames: touch_event_handler, 0x114dc..0x11544, seven bytes per object.
 */
#include "rmi-core.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

static unsigned int count_bits(rmi_u32 bits)
{
	unsigned int n = 0;

	while (bits) {
		n += bits & 1;
		bits >>= 1;
	}
	return n;
}

static rmi_u16 word(const rmi_u8 *data)
{
	return data[0] | ((rmi_u16)data[1] << 8);
}

static rmi_u32 irq_word(const rmi_u8 *data, unsigned int count)
{
	rmi_u32 value = 0;
	unsigned int i;

	for (i = 0; i < count; ++i)
		value |= (rmi_u32)data[i] << (8 * i);
	return value;
}

int titan2_rmi_init(struct titan2_rmi_core *core, const struct titan2_rmi_io *io,
		    void (*report)(void *, const struct titan2_rmi_contact *, unsigned int),
		    void *report_context, unsigned int max_slots)
{
	if (!core || !io || !io->send || !io->recv || !report || !max_slots ||
	    max_slots > TITAN2_RMI_SLOTS)
		return -EINVAL;
	memset(core, 0, sizeof(*core));
	core->io = *io;
	core->report = report;
	core->report_context = report_context;
	core->max_slots = max_slots;
	core->page = -1;
	return 0;
}

static int select_page(struct titan2_rmi_core *core, rmi_u16 address)
{
	rmi_u8 select[2] = { 0xff, address >> 8 };
	int result;

	if (core->page == select[1])
		return 0;
	result = core->io.send(core->io.context, select, 2);
	if (result != 2) {
		core->page = -1;
		return result < 0 ? result : -EIO;
	}
	core->page = select[1];
	return 0;
}

int titan2_rmi_read(struct titan2_rmi_core *core, rmi_u16 address,
		    rmi_u8 *data, size_t length)
{
	rmi_u8 offset = address & 0xff;
	size_t done = 0, chunk;
	int result;

	if (!core || !data || !length || length > 128 || offset == 0xff ||
	    length > (size_t)(0xff - offset))
		return -EINVAL;
	if (core->stopped || core->faulted)
		return -ENODEV;
	result = select_page(core, address);
	if (result)
		return result;
	result = core->io.send(core->io.context, &offset, 1);
	if (result != 1)
		goto failed;
	/*
	 * Stock splits a read stream into eight-byte receives. It also keeps every transfer
	 * inside the controller's 16-byte FIFO.
	 */
	while (done < length) {
		chunk = length - done;
		if (chunk > 8)
			chunk = 8;
		result = core->io.recv(core->io.context, data + done, chunk);
		if (result != (int)chunk)
			goto failed;
		done += chunk;
	}
	return 0;
failed:
	core->page = -1;
	return result < 0 ? result : -EIO;
}

static int write_byte(struct titan2_rmi_core *core, rmi_u16 address, rmi_u8 value)
{
	rmi_u8 bytes[2] = { address & 0xff, value };
	int result;

	if (bytes[0] == 0xff || core->stopped || core->faulted)
		return -EINVAL;
	result = select_page(core, address);
	if (result)
		return result;
	result = core->io.send(core->io.context, bytes, 2);
	if (result != 2) {
		core->page = -1;
		return result < 0 ? result : -EIO;
	}
	return 0;
}

static void function(struct titan2_rmi_function *fn, const rmi_u8 *entry,
		     unsigned int page, unsigned int first_irq)
{
	unsigned int i;

	fn->query = (page << 8) | entry[0];
	fn->command = (page << 8) | entry[1];
	fn->control = (page << 8) | entry[2];
	fn->data = (page << 8) | entry[3];
	for (i = 0; i < (entry[4] & 7); ++i)
		fn->irq_mask |= (rmi_u32)1 << (first_irq + i);
}

static int read_functions(struct titan2_rmi_core *core, struct titan2_rmi_layout *l)
{
	unsigned int page, index, interrupts = 0, f01 = 0, f12 = 0;
	rmi_u8 entry[6];
	int result;

	for (page = 0; page < TITAN2_RMI_PAGES; ++page) {
		for (index = 0; index < 5; ++index) {
			result = titan2_rmi_read(core, (page << 8) | (0xe9 - index * 6), entry, 6);
			if (result)
				return result;
			if (!entry[5])
				break;
			if (entry[5] == 0xff || interrupts + (entry[4] & 7) > 32)
				return -EPROTO;
			/*
			 * Other functions, such as F34, F54 or the stock driver's F1A, are
			 * never queried; they only count towards the interrupt bits.
			 */
			if (entry[5] == 1 && !f01++)
				function(&l->f01, entry, page, interrupts);
			else if (entry[5] == 0x12 && !f12++)
				function(&l->f12, entry, page, interrupts);
			interrupts += entry[4] & 7;
		}
	}
	if (!f01 || !f12 || !l->f12.irq_mask)
		return -ENODEV;
	l->irq_bytes = (interrupts + 7) / 8;
	return 0;
}

/* One F12 presence register: a size byte, then the structure size and the bitmap. */
static int read_presence(struct titan2_rmi_core *core, rmi_u16 address, rmi_u8 *data,
			 unsigned int capacity)
{
	rmi_u8 size;
	int result = titan2_rmi_read(core, address, &size, 1);

	if (result)
		return result;
	if (!size)
		return -EPROTONOSUPPORT;
	return titan2_rmi_read(core, address + 1, data, size < capacity ? size : capacity);
}

static int read_layout(struct titan2_rmi_core *core, struct titan2_rmi_layout *l)
{
	rmi_u8 basic[21], status[5];
	rmi_u32 presence;
	unsigned int offset8, offset23, offset28;
	int result;

	memset(l, 0, sizeof(*l));
	result = read_functions(core, l);
	if (result)
		return result;
	/* The F12 reads below reach eleven bytes past the query base on one page. */
	if ((l->f12.query & 0xff) + 11 > 0xff)
		return -EPROTONOSUPPORT;
	result = titan2_rmi_read(core, l->f01.query, basic, sizeof(basic));
	if (result)
		return result;
	memcpy(l->product, basic + 11, TITAN2_RMI_PRODUCT_BYTES);
	if (basic[0] != 1) /* Synaptics manufacturer ID */
		return -EPROTONOSUPPORT;
	result = titan2_rmi_read(core, l->f01.data, status, 1 + l->irq_bytes);
	if (result)
		return result;
	l->status = status[0];
	if (status[0] & 0x40) /* flash programming mode: only a firmware path could use it */
		return -EPROTONOSUPPORT;
	if ((status[0] & 0x0f) == 6) /* configuration CRC still in progress */
		return -EAGAIN;
	result = titan2_rmi_read(core, l->f01.control, &l->control0, 1);
	if (result)
		return result;
	result = read_presence(core, l->f12.query + 4, l->query5, sizeof(l->query5));
	if (result)
		return result;
	presence = irq_word(l->query5 + 1, 4);
	if (!(presence & ((rmi_u32)1 << 8)) || !(presence & ((rmi_u32)1 << 23)) ||
	    !(presence & ((rmi_u32)1 << 28)))
		return -EPROTONOSUPPORT;
	offset8 = count_bits(presence & 0xff);
	offset23 = count_bits(presence & 0x7fffff);
	offset28 = count_bits(presence & 0xfffffff);
	if ((l->f12.control & 0xff) + offset28 >= 0xff)
		return -EPROTONOSUPPORT;
	l->control28 = l->f12.control + offset28;
	result = titan2_rmi_read(core, l->f12.control + offset23, l->control23, 2);
	if (result)
		return result;
	l->slots = l->control23[1] ? l->control23[1] : 1;
	if (l->slots > core->max_slots)
		l->slots = core->max_slots;
	result = titan2_rmi_read(core, l->control28, &l->control28_value, 1);
	if (result)
		return result;
	result = read_presence(core, l->f12.query + 7, l->query8, sizeof(l->query8));
	if (result)
		return result;
	if (!(l->query8[1] & 2)) /* no Data1: the pad reports no objects */
		return -EPROTONOSUPPORT;
	l->data1 = l->f12.data + (l->query8[1] & 1);
	if ((l->data1 & 0xff) + l->slots * TITAN2_RMI_F12_RECORD > 0xff)
		return -EPROTONOSUPPORT;
	result = titan2_rmi_read(core, l->f12.control + offset8, l->control8, sizeof(l->control8));
	if (result)
		return result;
	l->max_x = word(l->control8);
	l->max_y = word(l->control8 + 2);
	if (!l->max_x || !l->max_y) {
		l->max_x = TITAN2_RMI_STOCK_MAX_X;
		l->max_y = TITAN2_RMI_STOCK_MAX_Y;
	}
	return 0;
}

int titan2_rmi_discover(struct titan2_rmi_core *core)
{
	int result;

	if (core->active || core->stopped || core->faulted)
		return -ENODEV;
	core->discovered = false;
	result = read_layout(core, &core->layout);
	if (result)
		return result;
	core->discovered = true;
	return 0;
}

int titan2_rmi_soft_reset(struct titan2_rmi_core *core)
{
	int result;

	if (!core->discovered)
		return -ENODEV;
	result = write_byte(core, core->layout.f01.command, 0x01);
	/* The pad restarts on page 0. Nothing it reported before the reset holds any more. */
	core->page = -1;
	core->discovered = false;
	return result;
}

int titan2_rmi_configure(struct titan2_rmi_core *core)
{
	const struct titan2_rmi_layout *l = &core->layout;
	rmi_u32 enable = l->f01.irq_mask | l->f12.irq_mask;
	rmi_u8 control;
	unsigned int i;
	int result;

	if (!core->discovered)
		return -ENODEV;
	result = write_byte(core, l->control28, 0xdf);
	if (result)
		return result;
	for (i = 0; i < l->irq_bytes; ++i) {
		rmi_u8 bits = (enable >> (8 * i)) & 0xff;

		/* Stock skips empty bytes rather than writing them. */
		if (!bits)
			continue;
		result = write_byte(core, l->f01.control + 1 + i, bits);
		if (result)
			return result;
	}
	result = titan2_rmi_read(core, l->f01.control, &control, 1);
	if (result)
		return result;
	/* Configured; normal operation, the same as stock asks for on resume. */
	return write_byte(core, l->f01.control, (control & ~0x03) | 0x80);
}

int titan2_rmi_start(struct titan2_rmi_core *core)
{
	if (!core->discovered || core->active || core->stopped || core->faulted)
		return -ENODEV;
	core->active = true;
	return 0;
}

void titan2_rmi_decode_f12(const rmi_u8 *data, unsigned int slots,
			   rmi_u16 max_x, rmi_u16 max_y,
			   struct titan2_rmi_contact *contacts)
{
	unsigned int i;

	for (i = 0; i < slots; ++i) {
		const rmi_u8 *p = data + i * TITAN2_RMI_F12_RECORD;
		rmi_u16 x = word(p + 1), y = word(p + 3);

		contacts[i].active = p[0] & 1;
		contacts[i].x = x > max_x ? max_x : x;
		contacts[i].y = y > max_y ? max_y : y;
	}
}

static void release(struct titan2_rmi_core *core)
{
	unsigned int i;
	bool held = false;

	for (i = 0; i < core->layout.slots; ++i)
		held |= core->contacts[i].active;
	memset(core->contacts, 0, sizeof(core->contacts));
	if (held)
		core->report(core->report_context, core->contacts, core->layout.slots);
}

int titan2_rmi_sleep(struct titan2_rmi_core *core)
{
	const struct titan2_rmi_layout *l = &core->layout;
	rmi_u8 control;
	int result;

	if (!core->discovered || !core->active || core->stopped || core->faulted)
		return -ENODEV;
	if (core->sleeping)
		return 0;
	release(core);
	result = titan2_rmi_read(core, l->f01.control, &control, 1);
	if (result)
		return result;
	core->saved_nosleep = control & 0x04;
	/* Clear nosleep (bit 2) and sleep mode (bits 1..0), request Sensor Sleep (0x01). */
	result = write_byte(core, l->f01.control, (control & ~0x07) | 0x81);
	if (result)
		return result;
	core->sleeping = true;
	core->idle_polls = 0;
	return 0;
}

int titan2_rmi_wake(struct titan2_rmi_core *core)
{
	const struct titan2_rmi_layout *l = &core->layout;
	rmi_u8 control;
	int result;

	if (!core->discovered || !core->active || core->stopped || core->faulted)
		return -ENODEV;
	if (!core->sleeping)
		return 0;
	/* Re-select the page in case the controller dropped its latch while asleep. */
	core->page = -1;
	result = titan2_rmi_read(core, l->f01.control, &control, 1);
	if (result)
		return result;
	result = write_byte(core, l->f01.control,
			    (control & ~0x07) | 0x80 | core->saved_nosleep);
	if (result)
		return result;
	core->sleeping = false;
	core->idle_polls = 0;
	return 0;
}

static int fault(struct titan2_rmi_core *core, int error)
{
	core->faulted = true;
	core->page = -1;
	release(core);
	return error;
}

int titan2_rmi_poll(struct titan2_rmi_core *core, bool force)
{
	const struct titan2_rmi_layout *l = &core->layout;
	rmi_u8 status[5], data[TITAN2_RMI_SLOTS * TITAN2_RMI_F12_RECORD];
	struct titan2_rmi_contact scratch[TITAN2_RMI_SLOTS];
	unsigned int i;
	int result;

	if (core->stopped || core->faulted || !core->active)
		return -ENODEV;
	if (core->sleeping)
		return 0;
	result = titan2_rmi_read(core, l->f01.data, status, 1 + l->irq_bytes);
	if (result)
		return fault(core, result);
	if ((status[0] & 0xc0) == 0x80) {
		/* Unconfigured again: the pad reset itself. Stock configures it again. */
		release(core);
		result = titan2_rmi_configure(core);
		if (result)
			return fault(core, result);
		force = false;
		memset(status + 1, 0, 4);
	}
	if (!force && !(irq_word(status + 1, l->irq_bytes) & l->f12.irq_mask)) {
		/* A stuck attention line would otherwise spin here forever. */
		if (++core->idle_polls > TITAN2_RMI_IDLE_LIMIT)
			return fault(core, -EIO);
		return 0;
	}
	core->idle_polls = 0;
	result = titan2_rmi_read(core, l->data1, data, l->slots * TITAN2_RMI_F12_RECORD);
	if (result)
		return fault(core, result);
	titan2_rmi_decode_f12(data, l->slots, l->max_x, l->max_y, scratch);
	/*
	 * The first sample of a touch is often pinned to the maximum (docs/keyboard.md, seen
	 * with the stock driver). Hold the touch back until a real position arrives.
	 */
	for (i = 0; i < l->slots; ++i)
		if (scratch[i].active && !core->contacts[i].active &&
		    (scratch[i].x >= l->max_x || scratch[i].y >= l->max_y))
			scratch[i].active = false;
	memcpy(core->contacts, scratch, l->slots * sizeof(*scratch));
	core->report(core->report_context, core->contacts, l->slots);
	return 0;
}

void titan2_rmi_stop(struct titan2_rmi_core *core)
{
	if (core->stopped)
		return;
	core->stopped = true;
	core->sleeping = false;
	core->page = -1;
	if (core->active)
		release(core);
}
