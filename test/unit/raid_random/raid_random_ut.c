/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The interleavings that nobody thought of. Each case draws a sequence from its seed: I/O of two
 * threads of the host, RPCs that add, remove, rebuild and delete, disks that go, come back, grow,
 * hold their I/O, fail a write or their flushes, a target short of memory, or that stops, each some
 * polls after the one before. Whatever the sequence:
 *  - each I/O and each RPC is answered, once, and nothing is left under way;
 *  - the host reads what it wrote last, and the last write is on every member that serves;
 *  - a disk that goes is let go of, and so are all the legs once the raid is deleted;
 *  - a raid created again of the same legs gives what was acknowledged;
 *  - one created of what is left, when the legs that had it all are lost in the middle of a copy,
 *    does not serve the leg that was being filled.
 *
 * A case runs in a process of its own: a crash is one failure among the others. The suite runs the
 * same cases each time, and one more, whose seed it prints. A case that failed is run again, with
 * all that it does told, by RAID_RANDOM_SEED=<seed>; RAID_RANDOM_FROM and RAID_RANDOM_COUNT run
 * others. */

#include "ut_raid_service.h"

#include <setjmp.h>
#include <sys/wait.h>

#define NUM_CASES	400
#define NUM_WORKERS	4
/* s, for a case, which takes some ms */
#define CASE_TIMEOUT	60

static bool g_told;
#define TELL(...) do { if (g_told) { printf(__VA_ARGS__); } } while (0)

/* What the case is, but for its sequence */
static struct {
	uint32_t	num_ops;
	uint8_t		num_legs;
	bool		raid5f;
	/* the disks fail and the memory is short, the disks hold their I/O */
	bool		faults;
	bool		holds;
	/* the raid is deleted, or the target stops, in the middle of it */
	bool		deletes;
	/* it ends with a copy, whose source is lost for good in the middle of it */
	bool		loses;
} g_case;

static uint32_t g_random;

static uint32_t
draw(uint32_t n)
{
	g_random = g_random * 1103515245u + 12345u;
	return ((g_random >> 12) & 0x7ffff) % n;
}

/* ── The legs ──────────────────────────────────────────────────────── */

static enum {
	LEG_PLUGGED,
	/* its bdev is unregistered, and waits for who has it open */
	LEG_GOING,
	LEG_GONE,
} g_leg_state[UT_MAX_LEGS];

/* A leg that takes no FLUSH, no UNMAP, or no WRITE_ZEROES, which the bdev layer then writes */
static uint32_t g_leg_lacks[UT_MAX_LEGS];

static void
leg_gone(void *ctx, int rc)
{
	g_leg_state[(uintptr_t)ctx] = LEG_GONE;
}

static void
leg_pull(uint8_t leg)
{
	TELL("  leg%u goes\n", leg);
	g_leg_state[leg] = LEG_GOING;
	spdk_bdev_unregister(&g_legs[leg]->bdev, leg_gone, (void *)(uintptr_t)leg);
}

static void
leg_plug(uint8_t leg)
{
	TELL("  leg%u is back\n", leg);
	spdk_io_device_unregister(g_legs[leg], NULL);
	settle();
	ut_disk_plug(g_legs[leg]);
	leg_plugged(g_legs[leg]);
	g_legs[leg]->bdev.io_type_supported &= ~g_leg_lacks[leg];
	g_leg_state[leg] = LEG_PLUGGED;
}

/* ── The host ──────────────────────────────────────────────────────── */

#define MAX_BLOCKS	(DATA + 6 * WINDOW)

/* What each block may hold: that of the last write, and those that failed or have no answer yet. A
 * stripe of a raid5f that was half written may be anything, a member less. */
static uint32_t g_may[MAX_BLOCKS];
#define ANYTHING	(1u << 16)

static uint64_t g_num_blocks;
/* The blocks that the host writes at a time: a block, or a stripe */
static uint32_t g_unit;

/* Each of the two has its own blocks, and one I/O at a time */
static struct io_thread {
	int			thread;
	struct spdk_bdev_desc	*desc;
	struct spdk_io_channel	*ch;
	uint8_t			*buf;
	bool			busy;
	bool			failed;
	enum spdk_bdev_io_type	type;
	uint64_t		lba;
	uint8_t			fill;
} g_io[2];

static bool
is_write(enum spdk_bdev_io_type type)
{
	return type == SPDK_BDEV_IO_TYPE_WRITE || type == SPDK_BDEV_IO_TYPE_WRITE_ZEROES ||
	       type == SPDK_BDEV_IO_TYPE_UNMAP;
}

static void
check_read(const struct io_thread *io)
{
	const uint8_t *data = io->buf;
	uint32_t i;

	for (i = 0; i < g_unit; i++, data += UT_BLOCKLEN) {
		if (g_may[io->lba + i] & ANYTHING) {
			continue;
		}
		if (memcmp(data, data + 1, UT_BLOCKLEN - 1) != 0 ||
		    !(g_may[io->lba + i] & FILL(data[0]))) {
			printf("  WRONG DATA in the block %" PRIu64 ": %02x, wanted %05x\n",
			       io->lba + i, data[0], g_may[io->lba + i]);
			CU_ASSERT(false);
			return;
		}
	}
}

static void
io_done(struct spdk_bdev_io *bdev_io, bool success, void *ctx)
{
	struct io_thread *io = ctx;
	uint32_t i;

	TELL("    I/O of the thread %d: %s\n", io->thread, success ? "done" : "failed");
	CU_ASSERT(io->busy);
	io->busy = false;
	io->failed = !success;
	if (success && io->type == SPDK_BDEV_IO_TYPE_READ) {
		check_read(io);
	}
	/* what is unmapped may read as before: the raid unmaps nothing while a member cannot */
	if (success && is_write(io->type) && io->type != SPDK_BDEV_IO_TYPE_UNMAP) {
		for (i = 0; i < g_unit; i++) {
			g_may[io->lba + i] = FILL(io->fill);
		}
	}
	spdk_bdev_free_io(bdev_io);
}

static void
io_start(struct io_thread *io, enum spdk_bdev_io_type type, uint64_t lba, uint8_t fill)
{
	uint32_t i;
	int rc = 0;

	if (io->busy) {
		return;
	}
	io->busy = true;
	io->type = type;
	io->lba = lba;
	io->fill = type == SPDK_BDEV_IO_TYPE_WRITE ? fill : 0;
	TELL("  I/O of the thread %d: type %d at %" PRIu64 ", %02x\n", io->thread, type, lba,
	     io->fill);
	for (i = 0; is_write(type) && i < g_unit; i++) {
		g_may[lba + i] |= g_case.raid5f ? ANYTHING : FILL(io->fill);
	}

	set_thread(io->thread);
	switch (type) {
	case SPDK_BDEV_IO_TYPE_READ:
		rc = spdk_bdev_read_blocks(io->desc, io->ch, io->buf, lba, g_unit, io_done, io);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		memset(io->buf, fill, g_unit * UT_BLOCKLEN);
		rc = spdk_bdev_write_blocks(io->desc, io->ch, io->buf, lba, g_unit, io_done, io);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		rc = spdk_bdev_write_zeroes_blocks(io->desc, io->ch, lba, g_unit, io_done, io);
		break;
	case SPDK_BDEV_IO_TYPE_UNMAP:
		rc = spdk_bdev_unmap_blocks(io->desc, io->ch, lba, g_unit, io_done, io);
		break;
	default:
		rc = spdk_bdev_flush_blocks(io->desc, io->ch, lba, g_unit, io_done, io);
		break;
	}
	set_thread(0);
	if (rc != 0) {
		/* the raid is gone, or has no member with the command */
		TELL("    refused: %d\n", rc);
		io->busy = false;
		io->failed = true;
	}
}

static void
host_event(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
}

static void
host_opens(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		memset(&g_io[i], 0, sizeof(g_io[i]));
		set_thread(i);
		g_io[i].thread = i;
		g_io[i].buf = calloc(g_unit, UT_BLOCKLEN);
		SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext("r", true, host_event, NULL,
							&g_io[i].desc) == 0);
		g_io[i].ch = spdk_bdev_get_io_channel(g_io[i].desc);
		SPDK_CU_ASSERT_FATAL(g_io[i].buf != NULL && g_io[i].ch != NULL);
	}
	set_thread(0);
	settle();
}

static void
host_closes(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		set_thread(i);
		spdk_put_io_channel(g_io[i].ch);
		spdk_bdev_close(g_io[i].desc);
		free(g_io[i].buf);
	}
	set_thread(0);
}

/* ── The RPCs ──────────────────────────────────────────────────────── */

static struct spdk_jsonrpc_request *g_requests[64];
static uint32_t g_num_requests;

#define SEND(handler, ...) do { \
	SPDK_CU_ASSERT_FATAL(g_num_requests < SPDK_COUNTOF(g_requests)); \
	g_requests[g_num_requests] = calloc(1, sizeof(*g_requests[0])); \
	SPDK_CU_ASSERT_FATAL(g_requests[g_num_requests] != NULL); \
	TELL("  request %u: %s ", g_num_requests, #handler); \
	TELL(__VA_ARGS__); \
	TELL("\n"); \
	rpc_start(g_requests[g_num_requests++], handler, __VA_ARGS__); \
} while (0)

static void
check_requests(void)
{
	uint32_t i;

	for (i = 0; i < g_num_requests; i++) {
		if (g_requests[i]->answers != 1) {
			printf("  REQUEST %u has %u answers\n", i, g_requests[i]->answers);
			CU_ASSERT(false);
		}
	}
}

/* ── What each leg is ──────────────────────────────────────────────── */

/* By leg, a bit each: those that served last, that were being filled and never served since, and
 * whose disk is another now */
static uint32_t g_had_all, g_half, g_lost;

static uint32_t
legs_needed(void)
{
	return g_case.raid5f ? g_num_legs - 1u : 1;
}

static void
note_legs(void)
{
	const struct raid_bdev *raid = raid_bdev_find_by_name("r");
	const struct raid_base_bdev_info *m;
	uint32_t serving = 0;
	uint8_t i;

	if (raid == NULL || raid != g_raid || raid->state != SPDK_BDEV_RAID_STATE_ONLINE) {
		return;
	}
	for (i = 0; i < g_num_legs; i++) {
		m = member(g_legs[i]);
		if (m != NULL && m->is_configured && (m->is_process_target || m->read_excluded)) {
			g_half |= 1u << i;
		} else if (serves(g_legs[i]) && !m->missed_write) {
			serving |= 1u << i;
		}
	}
	g_half &= ~serving;
	/* too few of them are a raid that ends, not one that goes on without the others */
	if ((uint32_t)__builtin_popcount(serving) >= legs_needed()) {
		g_had_all = serving;
	}
}

/* ── The time ──────────────────────────────────────────────────────── */

/* What there is to see changed, when the case is told */
static void
tell_raid(void)
{
	static uint32_t answered;
	static char last[512];
	const struct raid_bdev *raid = raid_bdev_find_by_name("r");
	const struct raid_base_bdev_info *m;
	char now[512] = "no raid";
	int len;

	if (!g_told) {
		return;
	}
	for (; answered < g_num_requests && g_requests[answered]->answers > 0; answered++) {
		printf("    request %u answered: %d %.60s\n", answered, g_requests[answered]->rc,
		       g_requests[answered]->text);
	}
	if (raid != NULL) {
		len = snprintf(now, sizeof(now), "raid %s, %u holds%s",
			       raid_bdev_state_to_str(raid->state), raid->num_holds,
			       raid->process != NULL ? ", process" : "");
		RAID_FOR_EACH_BASE_BDEV(raid, m) {
			len += snprintf(now + len, sizeof(now) - len,
					" [%s%s%s%s%s%s gen %" PRIu64 "]",
					m->name != NULL ? m->name : "-",
					m->is_configured ? "" : " out",
					m->remove_scheduled ? " leaving" : "",
					m->is_failed ? " failed" : "",
					m->read_excluded ? " write-only" : "",
					m->is_process_target ? " target" : "",
					m->content_generation);
		}
	}
	if (strcmp(now, last) != 0) {
		printf("    = %s\n", now);
		snprintf(last, sizeof(last), "%s", now);
	}
}

static bool
poll_all(void)
{
	bool busy = ut_raid_poll_process_threads();

	busy |= poll_thread_times(0, 1);
	busy |= poll_thread_times(1, 1);
	note_legs();
	tell_raid();
	return busy;
}

/* All that is under way ends, and what is to be tried again was. */
static void
come_to_rest(void)
{
	uint32_t i, polls;

	for (i = 0; i < 30; i++) {
		for (polls = 0; poll_all(); polls++) {
			if (polls == 20000) {
				printf("  NEVER AT REST\n");
				CU_FAIL_FATAL("polls that never end");
			}
		}
		spdk_delay_us(50 * 1000);
	}
}

/* ── The sequence ──────────────────────────────────────────────────── */

static void
do_io(void)
{
	static const enum spdk_bdev_io_type types[] = {
		SPDK_BDEV_IO_TYPE_WRITE, SPDK_BDEV_IO_TYPE_WRITE, SPDK_BDEV_IO_TYPE_WRITE,
		SPDK_BDEV_IO_TYPE_READ, SPDK_BDEV_IO_TYPE_READ, SPDK_BDEV_IO_TYPE_FLUSH,
		SPDK_BDEV_IO_TYPE_WRITE_ZEROES, SPDK_BDEV_IO_TYPE_UNMAP,
	};
	enum spdk_bdev_io_type type = types[draw(SPDK_COUNTOF(types))];
	uint64_t num_units = g_num_blocks / g_unit;
	uint32_t thread = draw(2);
	uint64_t unit = draw(num_units) / 2 * 2 + thread;

	if (unit >= num_units) {
		unit = thread;
	}
	if (g_case.raid5f && type == SPDK_BDEV_IO_TYPE_UNMAP) {
		type = SPDK_BDEV_IO_TYPE_WRITE;
	}
	io_start(&g_io[thread], type, unit * g_unit, (1 + draw(15)) << 4 | 0);
}

static void
do_add(uint8_t leg)
{
	if (!g_case.raid5f && draw(4) == 0) {
		SEND(rpc_bdev_raid_add_base_bdev,
		     "{'raid_bdev':'r','base_bdev':'leg%u','write_only':true}", leg);
	} else {
		SEND(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg%u'}", leg);
	}
}

static void
do_grow(void)
{
	uint8_t i;

	if (g_case.raid5f || g_num_blocks + WINDOW > MAX_BLOCKS) {
		return;
	}
	for (i = 0; i < g_num_legs; i++) {
		if (g_leg_state[i] != LEG_PLUGGED) {
			return;
		}
	}
	TELL("  the legs grow\n");
	for (i = 0; i < g_num_legs; i++) {
		ut_disk_grow_start(g_legs[i], g_legs[i]->bdev.blockcnt + WINDOW);
	}
}

static bool g_unregistered;

static void
raid_unregistered(void *ctx, int rc)
{
	g_unregistered = true;
}

/* The bdev layer unregisters the raid, then its legs. */
static bool
stop_target(void)
{
	const struct raid_bdev *raid = raid_bdev_find_by_name("r");
	uint32_t polls;
	uint8_t i;

	if (raid == NULL || raid->state != SPDK_BDEV_RAID_STATE_ONLINE) {
		return false;
	}
	TELL("  the target stops\n");
	g_shutdown_started = true;
	g_unregistered = false;
	spdk_bdev_unregister(&g_raid->bdev, raid_unregistered, NULL);
	for (i = 0; i < g_num_legs; i++) {
		for (polls = draw(20); polls > 0; polls--) {
			poll_all();
		}
		if (g_leg_state[i] == LEG_PLUGGED) {
			leg_pull(i);
		}
	}
	return true;
}

/* A delete that clears them */
static bool g_superblocks_cleared;

/* Returns whether the raid is to go. */
static bool
do_one(void)
{
	uint8_t leg = draw(g_num_legs);

	switch (draw(25)) {
	case 0 ... 5:
		do_io();
		break;
	case 6 ... 7:
		SEND(rpc_bdev_raid_remove_base_bdev, "{'name':'leg%u'}", leg);
		break;
	case 8 ... 11:
		do_add(leg);
		break;
	case 12:
		if (g_leg_state[leg] == LEG_PLUGGED) {
			leg_pull(leg);
		}
		break;
	case 13 ... 14:
		if (g_leg_state[leg] == LEG_GONE) {
			leg_plug(leg);
		}
		break;
	case 15:
		SEND(rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg%u',"
		     "'rebuild_token':'t%u','ranges':[{'offset_blocks':0,'length_blocks':%"
		     PRIu64 "}]}",
		     leg, g_num_requests, g_num_blocks);
		break;
	case 16:
		if (g_case.faults) {
			TELL("  leg%u fails its next write\n", leg);
			g_legs[leg]->fail_next_writes = 1;
		}
		break;
	case 17:
		if (g_case.faults) {
			g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_FLUSH] ^= true;
			TELL("  leg%u fails its flushes: %d\n", leg,
			     g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_FLUSH]);
		}
		break;
	case 18:
		if (g_case.holds) {
			g_legs[leg]->hold ^= true;
			TELL("  leg%u holds its I/O: %d\n", leg, g_legs[leg]->hold);
		}
		break;
	case 19:
		TELL("  leg%u ends the %u I/O it holds\n", leg, g_legs[leg]->held);
		leg_release(g_legs[leg]);
		break;
	case 20:
		if (draw(3) == 0) {
			do_grow();
		}
		break;
	case 21:
		if (g_case.faults) {
			g_ut_no_quiesce ^= true;
			TELL("  no memory for a quiesce: %d\n", g_ut_no_quiesce);
		}
		break;
	case 22 ... 23:
		if (g_case.faults) {
			g_ut_faults.mode = UT_FAULT_ONCE;
			g_ut_faults.at = 1 + draw(12);
			ut_faults_on();
			TELL("  a call that can fail is to fail: %" PRIu64 "\n", g_ut_faults.at);
		}
		break;
	default:
		if (!g_case.deletes || draw(4) != 0) {
			break;
		}
		if (draw(3) == 0) {
			return stop_target();
		}
		g_superblocks_cleared = draw(3) == 0;
		SEND(rpc_bdev_raid_delete, "{'name':'r'%s}",
		     g_superblocks_cleared ? ",'clear_sb':true" : "");
		return true;
	}
	return false;
}

/* The next one comes at once, some polls later, or once the thing is over. */
static void
wait_some(void)
{
	uint32_t polls = draw(3) == 0 ? 200 : draw(3) == 0 ? draw(40) : draw(6);
	const struct raid_bdev *raid;

	while (polls-- > 0 && poll_all()) {
	}
	if (draw(4) == 0) {
		spdk_delay_us(draw(20 * 1000));
	}
	raid = raid_bdev_find_by_name("r");
	if (raid != NULL && raid->state == SPDK_BDEV_RAID_STATE_ONLINE) {
		g_num_blocks = spdk_max(g_num_blocks, raid->bdev.blockcnt);
	}
}

/* ── The checks ────────────────────────────────────────────────────── */

static void
check_io(enum spdk_bdev_io_type type, uint64_t lba, uint8_t fill)
{
	io_start(&g_io[0], type, lba, fill);
	come_to_rest();
	if (g_io[0].busy || g_io[0].failed) {
		printf("  I/O FAILED: type %d at %" PRIu64 " of a raid that serves\n", type, lba);
		CU_ASSERT(false);
	}
}

/* A member of a raid1 holds what the host may read, one of a raid5f what the others make it. */
static void
check_members(void)
{
	const uint8_t *data[UT_MAX_LEGS];
	uint64_t blocks = g_case.raid5f ? g_num_blocks / (g_num_legs - 1) : g_num_blocks, i;
	uint8_t leg, all, num_data = 0;

	for (leg = 0; leg < g_num_legs; leg++) {
		if (serves(g_legs[leg])) {
			data[num_data++] = leg_data(g_legs[leg]);
		}
	}
	if (g_case.raid5f && num_data < g_num_legs) {
		return;
	}
	for (i = 0; i < blocks; i++) {
		for (leg = 0, all = 0; leg < num_data; leg++) {
			all ^= data[leg][i * UT_BLOCKLEN];
			if (!g_case.raid5f && !(g_may[i] & FILL(data[leg][i * UT_BLOCKLEN]))) {
				printf("  a member serves WITHOUT the block %" PRIu64 ": %02x\n", i,
				       data[leg][i * UT_BLOCKLEN]);
				CU_ASSERT(false);
				return;
			}
		}
		if (g_case.raid5f && all != 0 && !(g_may[i * (g_num_legs - 1)] & ANYTHING)) {
			printf("  WRONG PARITY of the block %" PRIu64 "\n", i);
			CU_ASSERT(false);
			return;
		}
	}
}

/* The raid serves, with nothing under way, and its members are alike. */
static void
check_raid_serves(const struct raid_bdev *raid)
{
	const uint8_t *data;
	uint64_t lba, i;
	uint8_t leg;

	CU_ASSERT(raid->process == NULL && raid->sb_write == NULL && raid->num_holds == 0);
	CU_ASSERT(raid->held_writes == NULL);
	for (leg = 0; leg < g_num_legs; leg++) {
		if (g_leg_state[leg] == LEG_GOING) {
			printf("  leg%u NEVER GONE\n", leg);
			CU_ASSERT(false);
		}
	}
	check_members();
	for (lba = 0; lba < g_num_blocks; lba += g_unit) {
		check_io(SPDK_BDEV_IO_TYPE_READ, lba, 0);
		check_io(SPDK_BDEV_IO_TYPE_WRITE, lba, 0x70);
	}
	for (leg = 0; leg < g_num_legs && !g_case.raid5f; leg++) {
		data = leg_data(g_legs[leg]);
		for (i = 0; serves(g_legs[leg]) && i < g_num_blocks; i++) {
			if (data[i * UT_BLOCKLEN] != 0x70) {
				printf("  leg%u serves WITHOUT THE LAST WRITE of %" PRIu64 "\n",
				       leg, i);
				CU_ASSERT(false);
				break;
			}
		}
	}
}

/* A raid1 is created in a view of its volume, which tells its legs from one another. A raid5f has
 * none: its superblocks say what it is made of, to a target that starts. */
static void
create_again(void)
{
	uint32_t first = draw(g_num_legs);
	uint8_t i;

	if (!g_case.raid5f) {
		CU_ASSERT(create(g_num_legs, 9) == 0);
	}
	for (i = 0; g_case.raid5f && i < g_num_legs; i++) {
		CU_ASSERT(spdk_bdev_examine(g_legs[(first + i) % g_num_legs]->name) == 0);
		come_to_rest();
	}
	g_raid = raid_bdev_find_by_name("r");
}

/* The legs that had it all are lost, or one too many for a raid5f. */
static void
check_what_is_left(void)
{
	uint32_t serving = 0;
	uint8_t i;

	if (!g_case.raid5f) {
		(void)create(g_num_legs, 9);
	} else {
		create_again();
	}
	for (i = 0; g_raid != NULL && i < g_num_legs; i++) {
		if (g_raid->state == SPDK_BDEV_RAID_STATE_ONLINE && serves(g_legs[i])) {
			serving |= 1u << i;
		}
	}
	TELL("  what is left: served %x, half filled %x, lost %x\n", serving, g_half, g_lost);
	if (serving & g_half) {
		printf("  a leg that was being filled SERVES\n");
		CU_ASSERT(false);
	}
	if (g_raid != NULL) {
		SEND(rpc_bdev_raid_delete, "{'name':'r'}");
		come_to_rest();
	}
}

static void
check_created_again(void)
{
	uint64_t lba;

	if ((uint32_t)__builtin_popcount(g_had_all & ~g_lost) < legs_needed()) {
		check_what_is_left();
		return;
	}
	create_again();
	if (g_raid == NULL || g_raid->state != SPDK_BDEV_RAID_STATE_ONLINE) {
		printf("  NOT CREATED AGAIN: %s\n", g_case.raid5f ? "" : g_rpc.text);
		CU_FAIL_FATAL("no raid");
	}
	host_opens();
	for (lba = 0; lba < spdk_min(g_num_blocks, g_raid->bdev.blockcnt); lba += g_unit) {
		check_io(SPDK_BDEV_IO_TYPE_READ, lba, 0);
	}
	host_closes();
	SEND(rpc_bdev_raid_delete, "{'name':'r'}");
	come_to_rest();
}

/* ── The source of a copy is lost ──────────────────────────────────── */

/* A leg that is out is filled, while the host writes, and the legs that it is copied from go. They
 * do not come back. */
static void
lose_the_source(void)
{
	const struct raid_bdev *raid = raid_bdev_find_by_name("r");
	uint8_t leg, target = draw(g_num_legs);
	uint32_t polls;

	if (raid == NULL || raid->state != SPDK_BDEV_RAID_STATE_ONLINE) {
		return;
	}
	for (leg = 0; leg < g_num_legs; leg++) {
		if (!serves(g_legs[leg])) {
			target = leg;
		}
	}
	TELL("  leg%u is filled\n", target);
	if (g_leg_state[target] == LEG_GONE) {
		leg_plug(target);
	}
	if (member(g_legs[target]) != NULL) {
		SEND(rpc_bdev_raid_remove_base_bdev, "{'name':'leg%u'}", target);
		come_to_rest();
	}
	do_io();
	come_to_rest();
	do_add(target);
	for (polls = draw(60); polls > 0; polls--) {
		poll_all();
		if (draw(10) == 0) {
			do_io();
		}
	}
	for (leg = 0; leg < g_num_legs; leg++) {
		if (leg != target && g_leg_state[leg] == LEG_PLUGGED &&
		    (g_lost == 0 || !g_case.raid5f)) {
			g_lost |= 1u << leg;
			leg_pull(leg);
		}
	}
	come_to_rest();
}

/* ── A case ────────────────────────────────────────────────────────── */

static void
draw_case(uint32_t seed)
{
	static const uint32_t types[] = {
		SPDK_BDEV_IO_TYPE_FLUSH, SPDK_BDEV_IO_TYPE_UNMAP, SPDK_BDEV_IO_TYPE_WRITE_ZEROES
	};
	uint8_t i;

	g_random = seed * 7919 + 17;
	g_case.num_ops = 6 + draw(50);
	g_case.raid5f = draw(4) == 0;
	g_case.num_legs = g_case.raid5f ? 3 : 2 + draw(2);
	g_case.faults = draw(2) == 0;
	g_case.holds = draw(2) == 0;
	g_case.deletes = draw(3) == 0;
	g_case.loses = seed % 3 == 0;
	for (i = 0; i < g_case.num_legs; i++) {
		g_leg_lacks[i] = draw(4) == 0 ? 1u << types[draw(SPDK_COUNTOF(types))] : 0;
	}
	TELL("seed %u: %u operations, %u legs of a %s%s%s%s%s\n", seed, g_case.num_ops,
	     g_case.num_legs, g_case.raid5f ? "raid5f" : "raid1", g_case.faults ? ", faults" : "",
	     g_case.holds ? ", slow disks" : "", g_case.deletes ? ", a delete" : "",
	     g_case.loses ? ", the source lost" : "");
}

static void
run_case(uint32_t seed)
{
	struct raid_bdev *raid;
	bool goes = false;
	uint64_t lba;
	uint32_t op;
	uint8_t i;

	draw_case(seed);
	bench_open(g_case.num_legs);
	for (i = 0; i < g_num_legs; i++) {
		g_legs[i]->bdev.io_type_supported &= ~g_leg_lacks[i];
	}
	if (g_case.raid5f) {
		SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 16, true) == 0);
	} else {
		SPDK_CU_ASSERT_FATAL(create(g_num_legs, 1) == 0);
	}
	g_unit = spdk_max(1, g_raid->bdev.write_unit_size);
	g_num_blocks = g_raid->bdev.blockcnt;
	host_opens();
	for (lba = 0; lba < g_num_blocks; lba += g_unit) {
		check_io(SPDK_BDEV_IO_TYPE_WRITE, lba, 0x10);
	}
	/* what the raid gains reads as the disks do */
	for (; lba < MAX_BLOCKS; lba++) {
		g_may[lba] = FILL(0);
	}

	for (op = 0; op < g_case.num_ops && !goes; op++) {
		goes = do_one();
		wait_some();
	}

	TELL("  the disks are well again\n");
	g_ut_no_quiesce = false;
	ut_faults_off();
	for (i = 0; i < g_num_legs; i++) {
		g_legs[i]->hold = false;
		g_legs[i]->fail_next_writes = 0;
		g_legs[i]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
		leg_release(g_legs[i]);
	}
	come_to_rest();
	CU_ASSERT(!g_io[0].busy && !g_io[1].busy);
	if (g_case.loses && !goes) {
		lose_the_source();
	}

	raid = raid_bdev_find_by_name("r");
	if (raid != NULL && raid->state == SPDK_BDEV_RAID_STATE_ONLINE) {
		check_requests();
		check_raid_serves(raid);
	}
	host_closes();
	come_to_rest();
	if (g_shutdown_started) {
		g_shutdown_started = false;
		CU_ASSERT(g_unregistered && raid_bdev_find_by_name("r") == NULL);
	} else if (raid_bdev_find_by_name("r") != NULL) {
		SEND(rpc_bdev_raid_delete, "{'name':'r'}");
		come_to_rest();
	}
	for (i = 0; i < g_num_legs; i++) {
		SPDK_CU_ASSERT_FATAL(g_leg_state[i] != LEG_GOING);
		if (g_leg_state[i] == LEG_GONE) {
			leg_plug(i);
		}
		if (g_lost & 1u << i) {
			memset(g_legs[i]->data, 0, g_legs[i]->bdev.blockcnt * UT_BLOCKLEN);
			memset(g_legs[i]->durable, 0, g_legs[i]->bdev.blockcnt * UT_BLOCKLEN);
		}
	}
	if (!g_superblocks_cleared) {
		check_created_again();
	}

	check_requests();
	for (i = 0; i < g_num_legs; i++) {
		CU_ASSERT(leg_is_free(g_legs[i]));
	}
	SPDK_CU_ASSERT_FATAL(raid_bdev_find_by_name("r") == NULL);
	legs_teardown();
}

/* ── The cases ─────────────────────────────────────────────────────── */

/* Runs one in a process of its own, which says nothing unless it is told. Returns whether it
 * passed. */
static bool
fork_case(uint32_t seed)
{
	char path[64];
	/* those of the cases before it */
	unsigned int failures = CU_get_number_of_failures();
	CU_pFailureRecord failure;
	jmp_buf fatal;
	int status = 0;
	pid_t pid;

	snprintf(path, sizeof(path), "/tmp/raid_random.%d", getpid());
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		if (!g_told && freopen(path, "w", stdout) == NULL) {
			_exit(2);
		}
		setvbuf(stdout, NULL, _IONBF, 0);
		dup2(fileno(stdout), fileno(stderr));
		alarm(CASE_TIMEOUT);
		/* where a fatal assertion ends */
		CU_get_current_test()->pJumpBuf = &fatal;
		if (setjmp(fatal) == 0) {
			run_case(seed);
		}
		for (failure = CU_get_failure_list(); failure != NULL; failure = failure->pNext) {
			if (failures > 0) {
				failures--;
				continue;
			}
			printf("  line %u: %s\n", failure->uiLineNumber, failure->strCondition);
			status = 1;
		}
		_exit(status);
	}
	CU_ASSERT(pid > 0 && waitpid(pid, &status, 0) == pid);
	return pid > 0 && status == 0;
}

/* Prints why, from what the case left. */
static void
tell_failure(uint32_t seed)
{
	char line[256], path[64];
	uint32_t told = 0;
	FILE *f;

	printf("\n  RAID_RANDOM_SEED=%u failed:\n", seed);
	snprintf(path, sizeof(path), "/tmp/raid_random.%d", getpid());
	f = fopen(path, "r");
	while (f != NULL && told < 4 && fgets(line, sizeof(line), f) != NULL) {
		if (line[0] != '[' &&
		    (strstr(line, "ERROR") != NULL || strstr(line, "ssert") != NULL ||
		     strstr(line, "SUMMARY") != NULL || strncmp(line, "  ", 2) == 0)) {
			printf("    %.200s", line);
			told++;
		}
	}
	if (f != NULL) {
		fclose(f);
	}
}

/* Each worker takes one case out of num_workers. Its status is the number of those that failed. */
static int
work(uint32_t from, uint32_t count, uint32_t worker)
{
	char path[64];
	uint32_t i;
	int failed = 0;

	for (i = worker; i < count; i += NUM_WORKERS) {
		if (!fork_case(from + i)) {
			tell_failure(from + i);
			failed++;
		}
	}
	snprintf(path, sizeof(path), "/tmp/raid_random.%d", getpid());
	unlink(path);
	fflush(stdout);
	return spdk_min(failed, 100);
}

static void
run_cases(uint32_t from, uint32_t count)
{
	uint32_t i;
	int status;

	fflush(stdout);
	for (i = 0; i < NUM_WORKERS; i++) {
		if (fork() == 0) {
			_exit(work(from, count, i));
		}
	}
	for (i = 0; i < NUM_WORKERS; i++) {
		CU_ASSERT(wait(&status) > 0 && status == 0);
	}
}

static uint32_t
from_env(const char *name, uint32_t otherwise)
{
	const char *value = getenv(name);

	return value != NULL ? strtoul(value, NULL, 10) : otherwise;
}

static void
test_same_sequences(void)
{
	run_cases(from_env("RAID_RANDOM_FROM", 0), from_env("RAID_RANDOM_COUNT", NUM_CASES));
}

static void
test_another_sequence(void)
{
	uint32_t seed = spdk_get_ticks() & 0x7fffffff;

	g_told = getenv("RAID_RANDOM_SEED") != NULL;
	seed = from_env("RAID_RANDOM_SEED", (uint32_t)time(NULL) ^ seed);
	printf("RAID_RANDOM_SEED=%u ", seed);
	if (!fork_case(seed)) {
		CU_ASSERT(false);
		tell_failure(seed);
	}
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();

	suite = CU_add_suite("raid_random", NULL, NULL);
	if (getenv("RAID_RANDOM_SEED") == NULL) {
		CU_ADD_TEST(suite, test_same_sequences);
	}
	CU_ADD_TEST(suite, test_another_sequence);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
