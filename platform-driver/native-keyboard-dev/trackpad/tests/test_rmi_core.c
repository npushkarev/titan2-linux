// SPDX-License-Identifier: GPL-2.0-only
/* Synthetic RMI packet-register pad. No hardware and no captured data: the register values
 * are made up to exercise ../module/rmi-core.c, so a pass says nothing about the real pad.
 *
 * cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
 *    ../module/rmi-core.c test_rmi_core.c -o /tmp/test-rmi && /tmp/test-rmi
 */
#include "../module/rmi-core.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

struct packet { unsigned int address, length; unsigned char bytes[128]; };
struct write { unsigned int address, value; };
struct pad {
	struct packet packet[64];
	struct write writes[16];
	unsigned int packets, nwrites, cursor, transfers, reports, longest, fail_at;
	int failure, page, stream;
	struct titan2_rmi_contact frame[TITAN2_RMI_SLOTS];
	unsigned int frame_slots;
};

static struct packet *find(struct pad *p, unsigned int address)
{
	unsigned int i;

	for (i = 0; i < p->packets; ++i)
		if (p->packet[i].address == address)
			return &p->packet[i];
	return NULL;
}

static void put(struct pad *p, unsigned int address, const void *bytes, unsigned int length)
{
	struct packet *packet = find(p, address);

	if (!packet) {
		assert(p->packets < 64);
		packet = &p->packet[p->packets++];
	}
	assert(length <= 128);
	packet->address = address;
	packet->length = length;
	memcpy(packet->bytes, bytes, length);
}

static void put8(struct pad *p, unsigned int address, unsigned int value)
{
	unsigned char byte = value;

	put(p, address, &byte, 1);
}

static int send(void *context, const rmi_u8 *data, size_t length)
{
	struct pad *p = context;

	assert(length <= 16);
	if (length > p->longest)
		p->longest = length;
	if (p->fail_at && ++p->transfers == p->fail_at)
		return p->failure;
	if (length == 2 && data[0] == 0xff) {
		p->page = data[1];
		return 2;
	}
	if (length == 1) {
		p->stream = (p->page << 8) | data[0];
		p->cursor = 0;
		return 1;
	}
	assert(length == 2);
	assert(p->nwrites < 16);
	p->writes[p->nwrites].address = (p->page << 8) | data[0];
	p->writes[p->nwrites++].value = data[1];
	put8(p, (p->page << 8) | data[0], data[1]);
	return 2;
}

static int recv(void *context, rmi_u8 *data, size_t length)
{
	struct pad *p = context;
	struct packet *packet = find(p, p->stream);
	size_t i;

	assert(length <= 8);
	if (p->fail_at && ++p->transfers == p->fail_at)
		return p->failure;
	for (i = 0; i < length; ++i) {
		data[i] = packet && p->cursor < packet->length ? packet->bytes[p->cursor] : 0;
		++p->cursor;
	}
	return length;
}

static void report(void *context, const struct titan2_rmi_contact *contacts, unsigned int slots)
{
	struct pad *p = context;

	++p->reports;
	p->frame_slots = slots;
	memcpy(p->frame, contacts, slots * sizeof(*contacts));
}

enum {
	F01_QUERY = 0x40, F01_COMMAND = 0x30, F01_CONTROL = 0x20, F01_DATA = 0x10,
	F12_QUERY = 0x60, F12_CONTROL = 0x70, F12_DATA = 0x80,
	/* Presence bits: controls 0, 8, 23, 28 give offsets 0, 1, 2, 3 at ...+1, +2, +3. */
	CONTROL8 = F12_CONTROL + 1, CONTROL23 = F12_CONTROL + 2, CONTROL28 = F12_CONTROL + 3,
	DATA1 = F12_DATA + 1,
};

static void entry(struct pad *p, unsigned int address, unsigned int query, unsigned int command,
		  unsigned int control, unsigned int data, unsigned int irqs, unsigned int number)
{
	unsigned char e[6] = { query, command, control, data, irqs, number };

	put(p, address, e, 6);
}

/* Page 0: F34 with one interrupt, F1A with three, F01 with one, F12 with one. */
static void fixture(struct pad *p, struct titan2_rmi_core *core, unsigned int max_slots)
{
	struct titan2_rmi_io io = { p, send, recv };
	unsigned char basic[21] = { 1, 0 }, query5[5] = { 4, 0x01, 0x01, 0x80, 0x10 };
	unsigned char query8[2] = { 10, 0x03 }, control8[14] = { 0xa0, 0x05, 0xd0, 0x02 };
	unsigned char control23[2] = { 1, 10 }, status[2] = { 0x81, 0 };

	memset(p, 0, sizeof(*p));
	p->page = -1;
	entry(p, 0xe9, 0x50, 0x51, 0x52, 0x53, 1, 0x34);
	entry(p, 0xe3, 0x54, 0x55, 0x56, 0x57, 3, 0x1a);
	entry(p, 0xdd, F01_QUERY, F01_COMMAND, F01_CONTROL, F01_DATA, 1, 0x01);
	entry(p, 0xd7, F12_QUERY, 0, F12_CONTROL, F12_DATA, 1, 0x12);
	memcpy(basic + 11, "TEST-PAD\0", 9);
	put(p, F01_QUERY, basic, 21);
	put(p, F01_DATA, status, 2);
	put8(p, F01_CONTROL, 0);
	put8(p, F12_QUERY + 4, 5);
	put(p, F12_QUERY + 5, query5, 5);
	put8(p, F12_QUERY + 7, 2);
	put(p, F12_QUERY + 8, query8, 2);
	put(p, CONTROL8, control8, 14);
	put(p, CONTROL23, control23, 2);
	put8(p, CONTROL28, 0);
	assert(!titan2_rmi_init(core, &io, report, p, max_slots));
}

static void set_status(struct pad *p, unsigned int status, unsigned int irq)
{
	unsigned char bytes[2] = { status, irq };

	put(p, F01_DATA, bytes, 2);
}

static void set_finger(struct pad *p, unsigned int status, unsigned int x, unsigned int y)
{
	unsigned char record[70] = { status, x & 0xff, x >> 8, y & 0xff, y >> 8, 3, 3 };

	put(p, DATA1, record, 70);
}

static void test_discovery_is_reads_only(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	fixture(&p, &core, 2);
	assert(!titan2_rmi_discover(&core));
	assert(!p.nwrites);
	assert(core.layout.f01.irq_mask == 1u << 4);
	assert(core.layout.f12.irq_mask == 1u << 5);
	assert(core.layout.irq_bytes == 1);
	assert(core.layout.control28 == CONTROL28);
	assert(core.layout.data1 == DATA1);
	assert(core.layout.max_x == 1440 && core.layout.max_y == 720);
	assert(core.layout.slots == 2);
	assert(core.layout.status == 0x81);
	assert(!memcmp(core.layout.product, "TEST-PAD", 8));
}

static void test_configure_writes_exactly_stock(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	fixture(&p, &core, 2);
	assert(titan2_rmi_configure(&core) == -ENODEV);
	assert(!titan2_rmi_discover(&core));
	put8(&p, F01_CONTROL, 0x05); /* no-sleep set, sensor sleep set */
	assert(!titan2_rmi_configure(&core));
	assert(p.nwrites == 3);
	assert(p.writes[0].address == CONTROL28 && p.writes[0].value == 0xdf);
	assert(p.writes[1].address == F01_CONTROL + 1 && p.writes[1].value == ((1u << 4) | (1u << 5)));
	assert(p.writes[2].address == F01_CONTROL && p.writes[2].value == 0x84);
	assert(p.longest <= 2);
}

static void test_soft_reset(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	fixture(&p, &core, 2);
	assert(titan2_rmi_soft_reset(&core) == -ENODEV); /* no address to send it to yet */
	assert(!p.nwrites);
	assert(!titan2_rmi_discover(&core));
	assert(!titan2_rmi_soft_reset(&core));
	assert(p.nwrites == 1);
	assert(p.writes[0].address == F01_COMMAND && p.writes[0].value == 1);
	/* The old layout is not good enough to configure from, and the page is selected anew. */
	assert(titan2_rmi_configure(&core) == -ENODEV);
	p.page = -1;
	assert(!titan2_rmi_discover(&core));
	assert(p.page == 0);
	assert(!titan2_rmi_configure(&core));
	assert(p.nwrites == 4);
}

static void test_refusals(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	fixture(&p, &core, 2);
	set_status(&p, 0x06, 0);
	assert(titan2_rmi_discover(&core) == -EAGAIN);
	set_status(&p, 0x01, 0);
	assert(!titan2_rmi_discover(&core));

	fixture(&p, &core, 2);
	set_status(&p, 0x40, 0);
	assert(titan2_rmi_discover(&core) == -EPROTONOSUPPORT);
	assert(!p.nwrites);

	fixture(&p, &core, 2);
	put8(&p, F12_QUERY + 4, 0);
	assert(titan2_rmi_discover(&core) == -EPROTONOSUPPORT);

	fixture(&p, &core, 2);
	entry(&p, 0xe9, 0, 0, 0, 0, 0, 0xff);
	assert(titan2_rmi_discover(&core) == -EPROTO);

	fixture(&p, &core, 2);
	entry(&p, 0xd7, 0, 0, 0, 0, 0, 0); /* no F12 */
	assert(titan2_rmi_discover(&core) == -ENODEV);
}

static void test_maxima_fall_back_to_stock(void)
{
	struct titan2_rmi_core core;
	unsigned char zero[14] = { 0 };
	struct pad p;

	fixture(&p, &core, 2);
	put(&p, CONTROL8, zero, 14);
	assert(!titan2_rmi_discover(&core));
	assert(core.layout.max_x == TITAN2_RMI_STOCK_MAX_X && core.layout.max_y == TITAN2_RMI_STOCK_MAX_Y);
}

static void started(struct pad *p, struct titan2_rmi_core *core, unsigned int max_slots)
{
	fixture(p, core, max_slots);
	assert(!titan2_rmi_discover(core));
	assert(!titan2_rmi_configure(core));
	set_status(p, 0, 0);
	set_finger(p, 0, 0, 0);
	assert(!titan2_rmi_start(core));
	assert(!titan2_rmi_poll(core, true));
	p->reports = 0;
}

static void test_frames(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	started(&p, &core, 1);

	/* Attention for another function reads no frame. */
	set_status(&p, 0, 1u << 4);
	assert(!titan2_rmi_poll(&core, false));
	assert(!p.reports);

	/* A first sample pinned to the maximum on either axis is held back. */
	set_status(&p, 0, 1u << 5);
	set_finger(&p, 1, 1440, 300);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.reports == 1 && !p.frame[0].active);
	set_finger(&p, 1, 700, 720);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.reports == 2 && !p.frame[0].active);

	set_finger(&p, 1, 700, 300);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame[0].active && p.frame[0].x == 700 && p.frame[0].y == 300);

	/* Past the maximum is clamped, and once down the edge is a real position. */
	set_finger(&p, 1, 2000, 800);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame[0].active && p.frame[0].x == 1440 && p.frame[0].y == 720);

	/* Stock semantics: only bit 0 of the status byte. */
	set_finger(&p, 2, 10, 10);
	assert(!titan2_rmi_poll(&core, false));
	assert(!p.frame[0].active);
}

static void test_two_fingers_and_long_read(void)
{
	unsigned char record[70] = { 1, 10, 0, 20, 0, 3, 3, 1, 30, 0, 40, 0, 3, 3 };
	struct titan2_rmi_core core;
	struct pad p;

	started(&p, &core, 10);
	assert(core.layout.slots == 10);
	put(&p, DATA1, record, 70);
	set_status(&p, 0, 1u << 5);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame_slots == 10);
	assert(p.frame[0].active && p.frame[0].x == 10 && p.frame[0].y == 20);
	assert(p.frame[1].active && p.frame[1].x == 30 && p.frame[1].y == 40);
	assert(!p.frame[2].active);
}

static void test_spontaneous_reset(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	started(&p, &core, 1);
	set_status(&p, 0, 1u << 5);
	set_finger(&p, 1, 100, 100);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame[0].active);
	p.nwrites = 0;
	set_status(&p, 0x81, 0);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.nwrites == 3);
	assert(!p.frame[0].active); /* the held finger was released */
}

static void test_stuck_attention(void)
{
	struct titan2_rmi_core core;
	unsigned int i;
	struct pad p;

	started(&p, &core, 1);
	set_status(&p, 0, 0);
	for (i = 0; i < TITAN2_RMI_IDLE_LIMIT; ++i)
		assert(!titan2_rmi_poll(&core, false));
	assert(titan2_rmi_poll(&core, false) == -EIO);
	assert(core.faulted);
	assert(titan2_rmi_poll(&core, false) == -ENODEV);
}

static void test_transfer_errors(void)
{
	struct titan2_rmi_core core;
	unsigned int at;
	struct pad p;

	/* Fail each transfer of discovery in turn. Nothing crashes and nothing is written. */
	for (at = 1; at < 80; ++at) {
		int result;

		fixture(&p, &core, 2);
		p.fail_at = at;
		p.failure = -ENXIO;
		result = titan2_rmi_discover(&core);
		assert(result == -ENXIO || !result);
		assert(!p.nwrites);
	}
	/* A short receive is an error, never partial data. */
	fixture(&p, &core, 2);
	p.fail_at = 3;
	p.failure = 0;
	assert(titan2_rmi_discover(&core) == -EIO);

	/* An error during a frame releases the held finger once and is terminal. */
	started(&p, &core, 1);
	set_status(&p, 0, 1u << 5);
	set_finger(&p, 1, 100, 100);
	assert(!titan2_rmi_poll(&core, false));
	p.reports = 0;
	p.transfers = 0;
	p.fail_at = 1;
	p.failure = -ETIMEDOUT;
	assert(titan2_rmi_poll(&core, false) == -ETIMEDOUT);
	assert(p.reports == 1 && !p.frame[0].active);
	assert(titan2_rmi_poll(&core, false) == -ENODEV);
	titan2_rmi_stop(&core);
	assert(p.reports == 1);
}

static void test_page_selection(void)
{
	struct titan2_rmi_core core;
	struct pad p;

	fixture(&p, &core, 2);
	/* The F12 of this pad lives on page 1: only the addresses change. */
	entry(&p, 0xd7, 0, 0, 0, 0, 0, 0);
	entry(&p, 0x100 | 0xe9, F12_QUERY, 0, F12_CONTROL, F12_DATA, 1, 0x12);
	{
		unsigned char query5[5] = { 4, 0x01, 0x01, 0x80, 0x10 }, query8[2] = { 10, 0x03 };
		unsigned char control8[14] = { 0xa0, 0x05, 0xd0, 0x02 }, control23[2] = { 1, 10 };

		put8(&p, 0x100 | (F12_QUERY + 4), 5);
		put(&p, 0x100 | (F12_QUERY + 5), query5, 5);
		put8(&p, 0x100 | (F12_QUERY + 7), 2);
		put(&p, 0x100 | (F12_QUERY + 8), query8, 2);
		put(&p, 0x100 | CONTROL8, control8, 14);
		put(&p, 0x100 | CONTROL23, control23, 2);
		put8(&p, 0x100 | CONTROL28, 0);
	}
	assert(!titan2_rmi_discover(&core));
	assert(core.layout.control28 == (0x100 | CONTROL28));
	assert(core.layout.data1 == (0x100 | DATA1));
	assert(!titan2_rmi_configure(&core));
	assert(p.writes[0].address == (0x100 | CONTROL28));
	assert(p.writes[1].address == F01_CONTROL + 1);
	assert(p.writes[2].address == F01_CONTROL);
}

static void test_sleep_and_wake(void)
{
	struct titan2_rmi_core core;
	struct pad p;
	unsigned int xfers;

	/* Before start, sleep and wake refuse. */
	fixture(&p, &core, 1);
	assert(!titan2_rmi_discover(&core));
	assert(titan2_rmi_sleep(&core) == -ENODEV);
	assert(titan2_rmi_wake(&core) == -ENODEV);

	/* Start with nosleep (0x04) set in F01 Control0 and an active finger. */
	started(&p, &core, 1);
	put8(&p, F01_CONTROL, 0x84);
	set_status(&p, 0, 1u << 5);
	set_finger(&p, 1, 200, 150);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame[0].active && p.frame[0].x == 200 && p.frame[0].y == 150);

	p.nwrites = 0;
	p.reports = 0;
	assert(!titan2_rmi_sleep(&core));
	assert(core.sleeping);
	assert(p.reports == 1 && !p.frame[0].active); /* held finger released */
	assert(p.nwrites == 1);
	assert(p.writes[0].address == F01_CONTROL && p.writes[0].value == 0x81);

	/* Idempotent sleep and silent no-op polls while asleep. */
	xfers = p.transfers;
	assert(!titan2_rmi_sleep(&core));
	assert(!titan2_rmi_poll(&core, false));
	assert(!titan2_rmi_poll(&core, true));
	assert(p.transfers == xfers);
	assert(p.nwrites == 1 && p.reports == 1);

	/* Wake forces page re-selection and restores saved nosleep bit. */
	p.page = 3;
	p.nwrites = 0;
	assert(!titan2_rmi_wake(&core));
	assert(!core.sleeping);
	assert(p.page == 0);
	assert(p.nwrites == 1);
	assert(p.writes[0].address == F01_CONTROL && p.writes[0].value == 0x84);

	/* Idempotent wake. */
	assert(!titan2_rmi_wake(&core));
	assert(p.nwrites == 1);

	/* Normal polling resumes after wake. */
	set_finger(&p, 1, 300, 220);
	assert(!titan2_rmi_poll(&core, false));
	assert(p.frame[0].active && p.frame[0].x == 300 && p.frame[0].y == 220);

	/* Transient I2C errors on sleep/wake do not fault the core and allow retry. */
	put8(&p, F01_CONTROL, 0x80); /* nosleep clear */
	p.transfers = 0;
	p.fail_at = 1;
	p.failure = -ENXIO;
	assert(titan2_rmi_sleep(&core) == -ENXIO);
	assert(!core.sleeping && !core.faulted);

	p.fail_at = 0;
	p.nwrites = 0;
	assert(!titan2_rmi_sleep(&core));
	assert(core.sleeping && p.writes[0].value == 0x81);

	p.transfers = 0;
	p.fail_at = 1;
	p.failure = -ENXIO;
	assert(titan2_rmi_wake(&core) == -ENXIO);
	assert(core.sleeping && !core.faulted);

	p.fail_at = 0;
	p.nwrites = 0;
	assert(!titan2_rmi_wake(&core));
	assert(!core.sleeping && p.writes[0].value == 0x80);
}

int main(void)
{
	test_discovery_is_reads_only();
	test_configure_writes_exactly_stock();
	test_soft_reset();
	test_refusals();
	test_maxima_fall_back_to_stock();
	test_frames();
	test_two_fingers_and_long_read();
	test_spontaneous_reset();
	test_stuck_attention();
	test_transfer_errors();
	test_page_selection();
	test_sleep_and_wake();
	puts("rmi-core: all groups passed");
	return 0;
}
