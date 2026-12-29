/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The write-intent map (bdev_raid_wib.c), and the resync that goes by it.
 *
 * What it promises is held wherever the power goes: before each write that any member gets, with
 * the caches of the members written back or lost (test_power_cut). Where the members then differ,
 * the raid that is assembled knows it; it gives one content, which the host wrote; and after the
 * resync they do not differ any more. */

#include "ut_raid_service.h"

#define REGION		(RAID_WIB_REGION_SIZE / UT_BLOCKLEN)
#define MAP(slot)	((RAID_WIB_OFFSET + (slot) * RAID_WIB_MAX_SIZE) / UT_BLOCKLEN)
#define PERIOD_US	RAID_WIB_PERIOD_US
#define STRIP		2
#define STRIPE		(2 * STRIP)

/* ── The disks ─────────────────────────────────────────────────────── */

/* What a power cut before that write (or flush, or unmap) of any member leaves of each */
static struct {
	uint32_t	writes;
	uint32_t	at;
	uint32_t	asked;
	bool		taken;
	uint8_t		*data[UT_MAX_LEGS];
	uint8_t		*durable[UT_MAX_LEGS];
	uint16_t	want[DATA];
} g_cut;

/* The writes of the data wait on this leg, those of the map and the superblock do not. */
static struct ut_disk *g_slow_leg;
static bool g_refuse_map[UT_MAX_LEGS];
static bool g_refuse_sb;
static uint32_t g_map_writes;

static struct spdk_bdev_fn_table g_leg_fn_table;

static void
cut_here(void)
{
	size_t size = (DATA_OFFSET + DATA) * UT_BLOCKLEN;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		memcpy(g_cut.data[i], g_legs[i]->data, size);
		memcpy(g_cut.durable[i], g_legs[i]->durable, size);
	}
	memcpy(g_cut.want, g_want, sizeof(g_want));
	g_cut.taken = true;
}

static bool
is_map(const struct spdk_bdev_io *io)
{
	return io->type == SPDK_BDEV_IO_TYPE_WRITE && io->u.bdev.offset_blocks >= MAP(0) &&
	       io->u.bdev.offset_blocks < MAP(2);
}

static void
leg_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct ut_disk *leg = io->bdev->ctxt;
	uint8_t i;

	if (io->type != SPDK_BDEV_IO_TYPE_READ && ++g_cut.writes == g_cut.at) {
		cut_here();
	}
	if (is_map(io)) {
		g_map_writes++;
		for (i = 0; i < g_num_legs; i++) {
			if (g_legs[i] == leg && g_refuse_map[i]) {
				spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
				return;
			}
		}
	}
	if (g_refuse_sb && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
	    io->u.bdev.offset_blocks < MAP(0)) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	leg->hold = leg == g_slow_leg && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
		    io->u.bdev.offset_blocks >= DATA_OFFSET;
	ut_faulty_disk_submit(ch, io);
	leg->hold = false;
}

/* The newest map of a leg has the region of this block, as a power cut would leave it. */
static bool
mapped(const struct ut_disk *leg, uint64_t lba)
{
	const struct raid_wib_map *map[2];
	uint32_t i;

	for (i = 0; i < 2; i++) {
		map[i] = (const void *)(leg->durable + MAP(i) * UT_BLOCKLEN);
	}
	i = map[1]->seq_number > map[0]->seq_number;

	return memcmp(map[i]->signature, RAID_WIB_SIG, 8) == 0 &&
	       map[i]->regions[0] & (1ull << (lba / REGION));
}

static bool
all_mapped(uint64_t lba)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		if (!mapped(g_legs[i], lba)) {
			return false;
		}
	}
	return true;
}

/* ── The raid ──────────────────────────────────────────────────────── */

static enum spdk_bdev_raid_level g_level;

/* A raid1 is created again over its legs, in another view of its volume; the superblocks of a raid5f
 * are enough. */
static int
assemble(uint8_t num_legs, uint64_t epoch)
{
	bool raid5f = g_level == SPDK_BDEV_RAID_LEVEL_RAID5F;
	char legs[128] = "", view[128];
	uint8_t i;
	int rc;

	if (raid5f && memcmp(g_legs[0]->data, RAID_BDEV_SB_SIG, 8) == 0) {
		for (i = 0; i < num_legs; i++) {
			CU_ASSERT(spdk_bdev_examine(g_legs[i]->name) == 0);
		}
		settle_for(100 * 1000);
		g_raid = raid_bdev_find_by_name("r");
		return g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_ONLINE ? 0 : -ENODEV;
	}
	for (i = 0; i < num_legs; i++) {
		snprintf(legs + strlen(legs), sizeof(legs) - strlen(legs), "%s'%s'",
			 i > 0 ? "," : "", g_legs[i]->name);
	}
	snprintf(view, sizeof(view), "'view_epoch':%" PRIu64 ",'lineage':'" LINEAGE "'", epoch);
	rc = rpc(rpc_bdev_raid_create, "{'name':'r','raid_level':'%s',%s,'superblock':true,"
		 "'uuid':'" RAID_UUID "','incarnation':'ut','base_bdevs':[%s]}",
		 raid5f ? "raid5f" : "raid1", raid5f ? "'strip_size_kb':8" : view, legs);
	g_raid = raid_bdev_find_by_name("r");
	return rc;
}

static void
open_legs(uint8_t num_legs)
{
	uint8_t i;

	bench_open(num_legs);
	g_leg_fn_table = g_ut_faulty_disk_fn_table;
	g_leg_fn_table.submit_request = leg_submit;
	for (i = 0; i < num_legs; i++) {
		g_legs[i]->bdev.fn_table = &g_leg_fn_table;
	}
	memset(g_refuse_map, 0, sizeof(g_refuse_map));
	g_refuse_sb = false;
	g_slow_leg = NULL;
	g_cut.at = 0;
}

static void
open_raid(enum spdk_bdev_raid_level level, uint8_t num_legs)
{
	g_level = level;
	open_legs(num_legs);
	SPDK_CU_ASSERT_FATAL(assemble(num_legs, 1) == 0);
	raid_open();
}

static void
close_legs(void)
{
	g_cut.at = 0;
	legs_teardown();
}

static void
time_goes_by(uint32_t periods)
{
	for (; periods > 0; periods--) {
		spdk_delay_us(PERIOD_US);
		settle();
	}
}

/* Where the legs do not hold the same, or the parity is not that of the data */
static bool
differ(uint64_t lba)
{
	const uint8_t *data[UT_MAX_LEGS];
	uint64_t i;
	uint8_t leg, x;

	if (g_level == SPDK_BDEV_RAID_LEVEL_RAID5F) {
		lba = lba / STRIPE * STRIP + lba % STRIP;
	}
	for (leg = 0; leg < g_num_legs; leg++) {
		data[leg] = leg_data(g_legs[leg]) + lba * UT_BLOCKLEN;
	}
	for (i = 0; i < UT_BLOCKLEN; i++) {
		if (g_level != SPDK_BDEV_RAID_LEVEL_RAID5F) {
			for (leg = 1; leg < g_num_legs; leg++) {
				if (data[leg][i] != data[0][i]) {
					return true;
				}
			}
			continue;
		}
		for (x = 0, leg = 0; leg < g_num_legs; leg++) {
			x ^= data[leg][i];
		}
		if (x != 0) {
			return true;
		}
	}
	return false;
}

static bool
suspect(uint64_t lba)
{
	uint64_t end;

	return raid_bdev_wib_next_suspect(g_raid, lba, &end) == lba;
}

static uint32_t
num_differ(void)
{
	uint32_t lba, n = 0;

	for (lba = 0; lba < DATA; lba++) {
		n += differ(lba) ? 1 : 0;
	}
	return n;
}

/* ── The host ──────────────────────────────────────────────────────── */

/* A write is on its way once it is started, and counts once it is flushed. */
static void
start(enum spdk_bdev_io_type type, uint64_t lba, uint64_t n, uint8_t c)
{
	static uint8_t bufs[8][DATA * UT_BLOCKLEN];
	static uint32_t next;
	uint8_t *buf = bufs[next++ % SPDK_COUNTOF(bufs)];
	struct ut_host *h = &g_host;
	uint64_t i;
	int rc;

	for (i = lba; i < lba + n; i++) {
		g_want[i] |= FILL(c);
	}
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	if (type == SPDK_BDEV_IO_TYPE_UNMAP) {
		rc = spdk_bdev_unmap_blocks(h->desc, h->ch, lba, n, ut_host_done, h);
	} else if (type == SPDK_BDEV_IO_TYPE_WRITE_ZEROES) {
		rc = spdk_bdev_write_zeroes_blocks(h->desc, h->ch, lba, n, ut_host_done, h);
	} else {
		memset(buf, c, n * UT_BLOCKLEN);
		rc = spdk_bdev_write_blocks(h->desc, h->ch, buf, lba, n, ut_host_done, h);
	}
	SPDK_CU_ASSERT_FATAL(rc == 0);
}

static int
do_write(uint64_t lba, uint64_t n, uint8_t c)
{
	start(SPDK_BDEV_IO_TYPE_WRITE, lba, n, c);
	/* a member may leave meanwhile: the raid is quiesced for that, which takes time */
	settle_for(100 * 1000);
	CU_ASSERT(g_host.outstanding == 0);
	return g_host.last_status;
}

/* What the blocks hold now, for good */
static void
flushed(void)
{
	uint64_t lba;

	CU_ASSERT(ut_host_flush(&g_host, 0, DATA) == 0);
	settle();
	CU_ASSERT(g_host.last_status == 0 && ut_host_read(&g_host, 0, DATA) == 0);
	for (lba = 0; lba < DATA; lba++) {
		g_want[lba] = FILL(g_host.buf[lba * UT_BLOCKLEN]);
	}
}

/* ── A power cut, anywhere ─────────────────────────────────────────── */

/* Writes in every state of the map: to a region that it lacks, that it has, that it is about to
 * lose and that it has lost; two at once; over two regions; and the end of the raid. The blocks are
 * whole stripes of a raid5f. */
static void
script(void)
{
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	CU_ASSERT(do_write(4, STRIPE, 0x22) == 0);
	start(SPDK_BDEV_IO_TYPE_WRITE, 8, STRIPE, 0x33);
	start(SPDK_BDEV_IO_TYPE_WRITE, 24, STRIPE, 0x44);
	settle();
	flushed();
	time_goes_by(1);
	CU_ASSERT(do_write(8, STRIPE, 0x55) == 0);
	time_goes_by(3);
	CU_ASSERT(num_differ() == 0 && !all_mapped(0) && !all_mapped(8));
	CU_ASSERT(do_write(8, STRIPE, 0x66) == 0);
	CU_ASSERT(do_write(12, 2 * STRIPE, 0x77) == 0);
	if (g_level == SPDK_BDEV_RAID_LEVEL_RAID1) {
		start(SPDK_BDEV_IO_TYPE_UNMAP, 32, 8, 0);
		settle();
	}
	time_goes_by(3);
	/* nothing else has the caches flushed, as this one leaves the map */
	CU_ASSERT(do_write(20, STRIPE, 0x88) == 0);
	time_goes_by(3);
	CU_ASSERT(!all_mapped(20));
	CU_ASSERT(do_write(0, DATA, 0x99) == 0);
	if (g_level == SPDK_BDEV_RAID_LEVEL_RAID1) {
		time_goes_by(3);
		start(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 8, 8, 0);
		settle();
	}
}

/* What the caches of the legs come to. A cache is written back in any order: the map may be there
 * without the data that it goes with. */
enum lost {
	LOST_NOTHING,
	LOST_ALL,
	LOST_OF_LAST_LEG,
	LOST_DATA_OF_LAST_LEG,
	NUM_LOST,
};

/* What a run left on the legs */
static void
restore(enum lost lost)
{
	size_t size = (DATA_OFFSET + DATA) * UT_BLOCKLEN, meta = DATA_OFFSET * UT_BLOCKLEN;
	bool last;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		last = i == g_num_legs - 1;
		memcpy(g_legs[i]->data, lost == LOST_ALL || (last && lost != LOST_NOTHING) ?
		       g_cut.durable[i] : g_cut.data[i], size);
		if (last && lost == LOST_DATA_OF_LAST_LEG) {
			memcpy(g_legs[i]->data, g_cut.data[i], meta);
		}
		memcpy(g_legs[i]->durable, g_legs[i]->data, size);
	}
	memcpy(g_want, g_cut.want, sizeof(g_want));
}

/* Each block from two members, where the raid has a choice */
static void
read_twice(const uint8_t *seen)
{
	static uint8_t twin[UT_BLOCKLEN];
	struct ut_host *h = &g_host;
	uint64_t lba;

	for (lba = 0; lba < DATA; lba++, seen += UT_BLOCKLEN) {
		h->outstanding++;
		SPDK_CU_ASSERT_FATAL(spdk_bdev_read_blocks(h->desc, h->ch, twin, lba, 1, ut_host_done,
				     h) == 0);
		CU_ASSERT(ut_host_read(h, lba, 1) == 0);
		CU_ASSERT(memcmp(h->buf, seen, UT_BLOCKLEN) == 0);
		CU_ASSERT(memcmp(twin, seen, UT_BLOCKLEN) == 0);
	}
}

/* The raid is assembled from what is on the legs. Returns how many blocks differed. */
static uint32_t
recover(uint64_t epoch)
{
	static uint8_t seen[DATA * UT_BLOCKLEN];
	uint32_t lba, i, n;

	SPDK_CU_ASSERT_FATAL(assemble(g_num_legs, epoch) == 0);
	raid_open();
	CU_ASSERT(num_serving() > 0 && g_raid->content_doubts == 0);
	/* one that did not get the first superblock is none of its members yet, and is rebuilt */
	for (i = 0; i < g_num_legs; i++) {
		rejoin(g_legs[i]);
	}

	n = num_differ();
	for (lba = 0; lba < DATA; lba++) {
		/* a page of zeroes on every leg, too: the raid was never written there */
		CU_ASSERT(!differ(lba) || suspect(lba));
	}

	/* one content, that the host wrote, whoever it is read from */
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && as_wanted(g_host.buf, "the raid"));
	memcpy(seen, g_host.buf, sizeof(seen));
	read_twice(seen);

	/* and the same after the resync */
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(!g_raid->verify_active && g_raid->wib->num_suspects == 0);
	CU_ASSERT(num_differ() == 0);
	read_twice(seen);
	return n;
}

/* The writes of the run count from here on. */
static void
cut_from_here(void)
{
	g_cut.writes = 0;
	g_cut.at = g_cut.asked;
}

static void
run_script(void)
{
	/* a raid5f that some of its members never heard of is not there to be assembled */
	if (g_level != SPDK_BDEV_RAID_LEVEL_RAID5F) {
		cut_from_here();
	}
	SPDK_CU_ASSERT_FATAL(assemble(g_num_legs, 1) == 0);
	if (g_level == SPDK_BDEV_RAID_LEVEL_RAID5F) {
		cut_from_here();
	}
	raid_open();
	script();
	raid_close();
}

/* The next life of legs that a power cut left as different as that */
static struct {
	uint8_t		*data[UT_MAX_LEGS];
	uint16_t	want[DATA];
	uint32_t	differ;
} g_worst;

static void
run_recovery(void)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		memcpy(g_legs[i]->data, g_worst.data[i], (DATA_OFFSET + DATA) * UT_BLOCKLEN);
		memcpy(g_legs[i]->durable, g_legs[i]->data, (DATA_OFFSET + DATA) * UT_BLOCKLEN);
	}
	memcpy(g_want, g_worst.want, sizeof(g_want));
	cut_from_here();
	CU_ASSERT(recover(5) == g_worst.differ);
	raid_close();
}

/* The power goes before each write of the run, in its turn. Returns in how many of the lives that
 * followed the members differed. */
static uint32_t
cut_everywhere(uint8_t num_legs, void (*run)(void), bool keep_worst)
{
	uint32_t at, n, num = 0;
	enum lost lost;
	uint8_t i;

	for (at = 1; ; at++) {
		open_legs(num_legs);
		g_cut.taken = false;
		g_cut.asked = at;
		run();
		close_legs();
		if (!g_cut.taken) {
			break;
		}
		for (lost = LOST_NOTHING; lost < NUM_LOST; lost++) {
			open_legs(num_legs);
			restore(lost);
			if (keep_worst && num_differ() > g_worst.differ) {
				for (i = 0; i < num_legs; i++) {
					memcpy(g_worst.data[i], g_legs[i]->data,
					       (DATA_OFFSET + DATA) * UT_BLOCKLEN);
				}
				memcpy(g_worst.want, g_want, sizeof(g_want));
				g_worst.differ = num_differ();
			}
			n = recover(9);
			num += n > 0 ? 1 : 0;
			raid_close();
			close_legs();
		}
	}
	CU_ASSERT(at > 15);
	return num;
}

static void
power_cut(enum spdk_bdev_raid_level level, uint8_t num_legs)
{
	uint8_t i;

	g_level = level;
	g_worst.differ = 0;
	for (i = 0; i < UT_MAX_LEGS; i++) {
		g_cut.data[i] = malloc((DATA_OFFSET + DATA) * UT_BLOCKLEN);
		g_cut.durable[i] = malloc((DATA_OFFSET + DATA) * UT_BLOCKLEN);
		g_worst.data[i] = malloc((DATA_OFFSET + DATA) * UT_BLOCKLEN);
		SPDK_CU_ASSERT_FATAL(g_cut.data[i] && g_cut.durable[i] && g_worst.data[i]);
	}

	CU_ASSERT(cut_everywhere(num_legs, run_script, true) > 10);
	CU_ASSERT(g_worst.differ > REGION);
	/* and once more, while the raid gets over that */
	CU_ASSERT(cut_everywhere(num_legs, run_recovery, false) > 3);

	for (i = 0; i < UT_MAX_LEGS; i++) {
		free(g_cut.data[i]);
		free(g_cut.durable[i]);
		free(g_worst.data[i]);
	}
}

static void
test_power_cut_raid1(void)
{
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
}

static void
test_power_cut_raid5f(void)
{
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
}

/* ── The life of a bit ─────────────────────────────────────────────── */

/* Only the first write to a region costs a write of the map, on each member. */
static void
test_writes_of_the_map(void)
{
	uint32_t i;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	g_map_writes = 0;
	for (i = 0; i < 3; i++) {
		CU_ASSERT(do_write(i, 1, 0x11) == 0);
	}
	CU_ASSERT(g_map_writes == 2);
	/* two regions, one of them new */
	CU_ASSERT(do_write(REGION - 1, 2, 0x22) == 0);
	CU_ASSERT(g_map_writes == 4 && all_mapped(0) && all_mapped(REGION));
	/* writes that come together share it, but for one that came too late */
	for (i = 2; i < 5; i++) {
		start(SPDK_BDEV_IO_TYPE_WRITE, i * REGION, 1, 0x33);
	}
	settle();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0 && g_map_writes <= 8);

	/* a region that is written once a period stays, the others go */
	for (i = 0; i < 6; i++) {
		time_goes_by(1);
		CU_ASSERT(do_write(1, 1, 0x44) == 0);
	}
	CU_ASSERT(all_mapped(0) && !mapped(g_legs[0], REGION) && !mapped(g_legs[1], 4 * REGION));
	g_map_writes = 0;
	for (i = 0; i < 6; i++) {
		CU_ASSERT(do_write(1, 1, 0x44) == 0);
		time_goes_by(1);
	}
	CU_ASSERT(g_map_writes == 0);
	/* and a raid at rest writes nothing */
	time_goes_by(3);
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
	g_map_writes = 0;
	time_goes_by(10);
	CU_ASSERT(g_map_writes == 0);

	raid_close();
	close_legs();
}

/* A member may take its time: the bit is there for as long as it does. */
static void
test_slow_member(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	g_slow_leg = g_legs[1];
	start(SPDK_BDEV_IO_TYPE_WRITE, 0, 1, 0x11);
	settle();
	CU_ASSERT(g_legs[1]->held == 1 && g_host.outstanding == 1);
	time_goes_by(10);
	CU_ASSERT(all_mapped(0) && differ(0));

	/* nor does it leave before what the member answered is in its cache no more */
	g_slow_leg = NULL;
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_host.outstanding == 0);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	time_goes_by(3);
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
	CU_ASSERT(ut_holds(g_legs[0], DATA_OFFSET, 1, 0x11));
	ut_disk_power_cut(g_legs[1]);
	CU_ASSERT(ut_holds(g_legs[1], DATA_OFFSET, 1, 0x11));

	raid_close();
	close_legs();
}

/* An orderly stop leaves nothing to compare. */
static void
test_clean_stop(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	CU_ASSERT(do_write(0, DATA, 0x11) == 0);
	CU_ASSERT(all_mapped(0));
	raid_close();
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
	/* and what was written is there without its cache */
	restart(2);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && ut_holds(g_legs[1], DATA_OFFSET, DATA, 0x11));
	raid_close();
	close_legs();
}

/* ── Members that fail ─────────────────────────────────────────────── */

/* One that does not take the map is failed, as for the superblock, and the write is done without
 * it. A write that no member can tell of is refused, until one can. */
static void
test_map_refused(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	g_refuse_map[1] = true;
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]) && mapped(g_legs[0], 0));

	g_refuse_map[0] = true;
	CU_ASSERT(do_write(0, 1, 0x22) == 0);
	CU_ASSERT(do_write(REGION, 1, 0x22) != 0);
	CU_ASSERT(ut_holds(g_legs[0], DATA_OFFSET + REGION, 1, 0));
	g_refuse_map[0] = false;
	CU_ASSERT(do_write(REGION, 1, 0x33) == 0 && mapped(g_legs[0], REGION));

	/* the one that left comes back, and is rebuilt */
	g_refuse_map[1] = false;
	rejoin(g_legs[1]);
	CU_ASSERT(serves(g_legs[1]));
	time_goes_by(3);
	CU_ASSERT(num_differ() == 0 && !mapped(g_legs[0], REGION) && !mapped(g_legs[1], REGION));
	raid_close();
	close_legs();
}

/* A member missed a write and no superblock can tell: the map does, for as long as that. */
static void
test_miss_unrecorded(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	g_refuse_sb = true;
	time_goes_by(3);
	CU_ASSERT(do_write(REGION, 1, 0x11) == 0);
	g_legs[1]->fail_next_writes = 1;
	CU_ASSERT(do_write(REGION, 1, 0x22) != 0);
	CU_ASSERT(differ(REGION));
	time_goes_by(5);
	CU_ASSERT(mapped(g_legs[0], REGION));
	raid_close();
	CU_ASSERT(mapped(g_legs[0], REGION));
	close_legs();
}

/* ── What a raid finds as it is assembled ──────────────────────────── */

static void
damage(struct ut_disk *leg, uint32_t slot)
{
	leg->data[MAP(slot) * UT_BLOCKLEN + offsetof(struct raid_wib_map, regions) + 100] ^= 1;
	leg->durable[MAP(slot) * UT_BLOCKLEN + offsetof(struct raid_wib_map, regions) + 100] ^= 1;
}

/* The power goes with region 1 on the maps, and with a map before that. */
static void
stop_dirty(void)
{
	static uint8_t saved[UT_MAX_LEGS][(DATA_OFFSET + DATA) * UT_BLOCKLEN];
	uint8_t i;

	time_goes_by(3);
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	time_goes_by(3);
	CU_ASSERT(do_write(REGION, STRIPE, 0x11) == 0);
	CU_ASSERT(mapped(g_legs[0], REGION) && !mapped(g_legs[0], 0));
	CU_ASSERT(mapped(g_legs[1], REGION) && !mapped(g_legs[1], 0));
	for (i = 0; i < g_num_legs; i++) {
		memcpy(saved[i], g_legs[i]->data, sizeof(saved[i]));
	}
	raid_close();
	for (i = 0; i < g_num_legs; i++) {
		memcpy(g_legs[i]->data, saved[i], sizeof(saved[i]));
		memcpy(g_legs[i]->durable, saved[i], sizeof(saved[i]));
	}
}

static uint32_t
newest(const struct ut_disk *leg)
{
	const struct raid_wib_map *map = (const void *)(leg->data + MAP(0) * UT_BLOCKLEN);

	return ((const struct raid_wib_map *)(leg->data + MAP(1) * UT_BLOCKLEN))->seq_number >
	       map->seq_number ? 1 : 0;
}

static void
test_damaged_maps(void)
{
	uint8_t i;

	/* the newest of one: the other one tells */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_dirty();
	damage(g_legs[0], newest(g_legs[0]));
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	CU_ASSERT(suspect(REGION) && !suspect(0) && g_raid->content_doubts == 0);
	CU_ASSERT(raid_bdev_wib_suspect_blocks(g_raid) == REGION);
	raid_open();
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0);

	/* none is readable: nobody can tell, and the raid says that it has to be verified */
	stop_dirty();
	for (i = 0; i < 4; i++) {
		damage(g_legs[i / 2], i % 2);
	}
	SPDK_CU_ASSERT_FATAL(assemble(2, 3) == 0);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 1);
	raid_open();
	raid_close();
	close_legs();

	/* the first map there ever was, cut short: no write went by it */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	raid_close();
	for (i = 0; i < 2; i++) {
		memset(g_legs[i]->durable + MAP(0) * UT_BLOCKLEN, 0, 2 * RAID_WIB_MAX_SIZE);
		memcpy(g_legs[i]->durable + MAP(1) * UT_BLOCKLEN, RAID_WIB_SIG, 8);
	}
	restart(2);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 0);
	raid_close();
	close_legs();
}

/* A member that leaves before the resync is still to be compared, once it is there again. */
static void
test_member_comes_later(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_dirty();
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	CU_ASSERT(suspect(REGION));
	raid_open();
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	time_goes_by(4);
	CU_ASSERT(suspect(REGION) && mapped(g_legs[0], REGION));
	g_map_writes = 0;
	time_goes_by(4);
	CU_ASSERT(suspect(REGION) && mapped(g_legs[0], REGION) && g_map_writes == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'all'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'suspect_blocks':8"));

	rejoin(g_legs[1]);
	time_goes_by(3);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && num_differ() == 0);
	CU_ASSERT(!mapped(g_legs[0], REGION) && !mapped(g_legs[1], REGION));
	raid_close();
	close_legs();
}

/* A raid5f that lacks a member makes it up from a stripe that may have been cut short. */
static void
test_raid5f_lacks_a_member(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	stop_dirty();
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	CU_ASSERT(suspect(REGION) && g_raid->content_doubts == 1);
	raid_open();
	time_goes_by(2);
	CU_ASSERT(g_raid->content_doubts == 1);
	raid_close();
	close_legs();

	/* or loses it before the resync */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	stop_dirty();
	SPDK_CU_ASSERT_FATAL(assemble(3, 2) == 0);
	raid_open();
	CU_ASSERT(suspect(REGION) && g_raid->content_doubts == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	time_goes_by(2);
	CU_ASSERT(suspect(REGION) && g_raid->content_doubts == 1);
	raid_close();
	close_legs();
}

/* The control plane is not told of blocks that differ and are about to be made alike. */
static void
test_verify_waits_for_the_resync(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_dirty();
	ut_fill(g_legs[1], DATA_OFFSET + REGION, 1, 0x77);
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == -EBUSY);
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0"));
	raid_close();
	close_legs();
}

/* ── A raid that grows ─────────────────────────────────────────────── */

/* The map knows of the blocks that the raid did not have as it was assembled, up to what it has
 * room for; its last region has all the others. */
static void
test_grown(void)
{
	uint64_t end, far, last;
	uint8_t i;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	last = g_raid->wib->num_regions * REGION;
	far = last + 100 * REGION;
	for (i = 0; i < 2; i++) {
		ut_disk_grow(g_legs[i], DATA_OFFSET + far);
	}
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->bdev.blockcnt == far);
	CU_ASSERT(ut_host_write(&g_host, far - 1, 1, 0x11) == 0);
	settle();
	CU_ASSERT(g_host.last_status == 0 && ut_holds(g_legs[1], DATA_OFFSET + far - 1, 1, 0x11));

	raid_wib_set(g_raid->wib->suspect, g_raid->wib->num_regions - 1);
	g_raid->wib->num_suspects = 1;
	CU_ASSERT(raid_bdev_wib_next_suspect(g_raid, 0, &end) == last - REGION && end == far);
	CU_ASSERT(raid_bdev_wib_is_suspect(g_raid, far - 1, 1));
	CU_ASSERT(!raid_bdev_wib_is_suspect(g_raid, last - REGION - 1, 1));
	/* all of it, or it is not done */
	raid_bdev_wib_resynced(g_raid, last - REGION, REGION);
	CU_ASSERT(g_raid->wib->num_suspects == 1);
	raid_bdev_wib_resynced(g_raid, last, far - last);
	CU_ASSERT(g_raid->wib->num_suspects == 0);
	raid_close();
	close_legs();
}

/* ── Without memory ────────────────────────────────────────────────── */

static void
run_create(void)
{
	int rc;

	g_level = SPDK_BDEV_RAID_LEVEL_RAID1;
	open_legs(2);
	ut_faults_on();
	rc = assemble(2, 1);
	ut_faults_off();
	settle_for(100 * 1000);
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (g_raid == NULL) {
		CU_ASSERT(assemble(2, 2) == 0);
	}
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->wib != NULL);
	raid_open();
	CU_ASSERT(do_write(0, DATA, 0x11) == 0);
	CU_ASSERT(mapped(g_legs[0], 0) || mapped(g_legs[1], 0));
	raid_close();
	close_legs();
}

static void
test_create_without_memory(void)
{
	CU_ASSERT(ut_each_fault(run_create) >= 8);
}

static void
test_every_site_failed(void)
{
	static const struct ut_fault_excuse excuses[] = {
		{ NULL, NULL },
	};

	CU_ASSERT(ut_faults_missed(excuses) == 0);
}

int
main(int argc, char **argv)
{
	static const char *const files[] = { "/bdev_raid_wib.c", NULL };
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	g_ut_faults.files = files;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("raid_wib", NULL, NULL);
	CU_ADD_TEST(suite, test_writes_of_the_map);
	CU_ADD_TEST(suite, test_slow_member);
	CU_ADD_TEST(suite, test_clean_stop);
	CU_ADD_TEST(suite, test_map_refused);
	CU_ADD_TEST(suite, test_miss_unrecorded);
	CU_ADD_TEST(suite, test_damaged_maps);
	CU_ADD_TEST(suite, test_member_comes_later);
	CU_ADD_TEST(suite, test_raid5f_lacks_a_member);
	CU_ADD_TEST(suite, test_verify_waits_for_the_resync);
	CU_ADD_TEST(suite, test_grown);
	CU_ADD_TEST(suite, test_power_cut_raid1);
	CU_ADD_TEST(suite, test_power_cut_raid5f);
	CU_ADD_TEST(suite, test_create_without_memory);
	/* the last: it counts what the others failed */
	CU_ADD_TEST(suite, test_every_site_failed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
