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

/* What the legs held as the node of the raid stopped, for its next life */
static uint8_t g_saved[UT_MAX_LEGS][(DATA_OFFSET + DATA) * UT_BLOCKLEN];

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
/* and the flushes on this one, the maps on that one */
static struct ut_disk *g_slow_flush, *g_slow_map, *g_slow_sb;
static bool g_refuse_map[UT_MAX_LEGS];
/* thin legs that have no room left for one or the other */
static bool g_full_map[UT_MAX_LEGS], g_full_data[UT_MAX_LEGS];
/* a block that these legs do not give any more, and how often they were asked */
static uint64_t g_bad_lba;
static uint8_t g_bad_legs;
static uint32_t g_bad_reads;
/* the reads of the data, by whoever */
static uint32_t g_data_reads;
/* the one that never has any for the map, from the first on */
static int g_thin_leg = -1;
/* called before each write that a leg gets */
static void (*g_on_leg_write)(const struct spdk_bdev_io *io);
static bool g_refuse_sb;
static uint32_t g_map_writes;

/* What the legs do for an UNMAP, as a volume has it (SPDK_BDEV_UNMAP_*); 0, as a disk has it */
static uint32_t g_unmap_does[UT_MAX_LEGS];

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
leg_unmap(struct ut_disk *leg, struct spdk_bdev_io *io, uint32_t does)
{
	uint64_t start = io->u.bdev.offset_blocks, end = start + io->u.bdev.num_blocks;

	leg->count[SPDK_BDEV_IO_TYPE_UNMAP]++;
	if (does < SPDK_BDEV_UNMAP_UNKNOWN) {
		start = spdk_divide_round_up(start, does) * does;
		end = end / does * does;
	}
	if (does != SPDK_BDEV_UNMAP_KEPT && start < end) {
		memset(leg->data + start * UT_BLOCKLEN, 0, (end - start) * UT_BLOCKLEN);
	}
	spdk_bdev_io_complete_nvme_status(io, does, SPDK_NVME_SCT_GENERIC, SPDK_NVME_SC_SUCCESS);
}

static void
leg_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct ut_disk *leg = io->bdev->ctxt;
	bool map = is_map(io), data = !map && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
				      io->u.bdev.offset_blocks >= DATA_OFFSET;
	uint8_t i;

	if (io->type != SPDK_BDEV_IO_TYPE_READ && ++g_cut.writes == g_cut.at) {
		cut_here();
	}
	if (g_on_leg_write != NULL && io->type == SPDK_BDEV_IO_TYPE_WRITE) {
		g_on_leg_write(io);
	}
	g_map_writes += map ? 1 : 0;
	g_data_reads += io->type == SPDK_BDEV_IO_TYPE_READ && io->u.bdev.offset_blocks >= DATA_OFFSET;
	for (i = 0; i < g_num_legs; i++) {
		if (g_legs[i] != leg) {
			continue;
		}
		if (io->type == SPDK_BDEV_IO_TYPE_UNMAP && g_unmap_does[i] != 0) {
			leg_unmap(leg, io, g_unmap_does[i]);
			return;
		}
		if (io->type == SPDK_BDEV_IO_TYPE_READ && g_bad_legs & (1 << i) &&
		    io->u.bdev.offset_blocks <= DATA_OFFSET + g_bad_lba &&
		    io->u.bdev.offset_blocks + io->u.bdev.num_blocks > DATA_OFFSET + g_bad_lba) {
			g_bad_reads++;
			spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
			return;
		}
		if ((map && g_full_map[i]) || (data && g_full_data[i])) {
			/* as vbdev_lvol has it */
			spdk_bdev_io_complete_nvme_status(io, 0, SPDK_NVME_SCT_GENERIC,
							  SPDK_NVME_SC_CAPACITY_EXCEEDED);
			return;
		}
		if (map && g_refuse_map[i]) {
			spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
			return;
		}
	}
	if (g_refuse_sb && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
	    io->u.bdev.offset_blocks < MAP(0)) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	leg->hold = (leg == g_slow_leg && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
		     io->u.bdev.offset_blocks >= DATA_OFFSET) ||
		    (leg == g_slow_flush && io->type == SPDK_BDEV_IO_TYPE_FLUSH) ||
		    (leg == g_slow_map && map) ||
		    (leg == g_slow_sb && io->type == SPDK_BDEV_IO_TYPE_WRITE &&
		     io->u.bdev.offset_blocks < MAP(0));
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
 * are enough, and those of a raid1 outside a view (epoch 0). */
static int
assemble(uint8_t num_legs, uint64_t epoch)
{
	bool raid5f = g_level == SPDK_BDEV_RAID_LEVEL_RAID5F;
	char legs[128] = "", view[128] = "'uuid':'" RAID_UUID "'";
	uint8_t i;
	int rc;

	if ((raid5f || epoch == 0) && memcmp(g_legs[0]->data, RAID_BDEV_SB_SIG, 8) == 0) {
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
	if (epoch != 0 && !raid5f) {
		snprintf(view + strlen(view), sizeof(view) - strlen(view), ",'view_epoch':%" PRIu64
			 ",'lineage':'" LINEAGE "'", epoch);
	}
	rc = rpc(rpc_bdev_raid_create, "{'name':'r','raid_level':'%s',%s'superblock':true,%s,"
		 "'incarnation':'ut','base_bdevs':[%s]}", raid5f ? "raid5f" : "raid1",
		 raid5f ? "'strip_size_kb':8," : "", view, legs);
	g_raid = raid_bdev_find_by_name("r");
	return rc;
}

static void
open_legs(uint8_t num_legs)
{
	uint8_t i;

	g_ut_chunk_blocks = REGION / 2;
	bench_open(num_legs);
	g_leg_fn_table = g_ut_faulty_disk_fn_table;
	g_leg_fn_table.submit_request = leg_submit;
	for (i = 0; i < num_legs; i++) {
		g_legs[i]->bdev.fn_table = &g_leg_fn_table;
	}
	memset(g_refuse_map, 0, sizeof(g_refuse_map));
	memset(g_full_data, 0, sizeof(g_full_data));
	for (i = 0; i < UT_MAX_LEGS; i++) {
		g_full_map[i] = i == g_thin_leg;
	}
	g_refuse_sb = false;
	g_bad_legs = 0;
	g_on_leg_write = NULL;
	g_slow_leg = NULL;
	g_slow_flush = NULL;
	g_slow_map = NULL;
	g_slow_sb = NULL;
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
save_legs(void)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		memcpy(g_saved[i], g_legs[i]->data, sizeof(g_saved[i]));
	}
}

static void
restore_legs(void)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		memcpy(g_legs[i]->data, g_saved[i], sizeof(g_saved[i]));
		memcpy(g_legs[i]->durable, g_saved[i], sizeof(g_saved[i]));
	}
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

/* The strips of a stripe hold something else each, that goes with c: the same in both would make a
 * parity of zeroes, which no write of it that got lost would be missed from. */
static uint8_t
fill_at(uint64_t lba, uint8_t c)
{
	return g_level != SPDK_BDEV_RAID_LEVEL_RAID5F || lba % STRIPE < STRIP ? c :
	       c ^ (((c >> 4) + 1) & 0xf);
}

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
		for (i = 0; i < n; i++) {
			memset(buf + i * UT_BLOCKLEN, fill_at(lba + i, c), UT_BLOCKLEN);
		}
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

/* A replica is moved: a disk that the raid never had takes the place of the leg. */
static void
replace_leg(uint8_t leg, uint8_t leftover)
{
	struct ut_disk *d = g_legs[leg];
	uint8_t i;

	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'%s'}", d->name) == 0);
	settle_for(100 * 1000);
	memset(d->data, 0, (DATA_OFFSET + DATA) * UT_BLOCKLEN);
	/* or that another raid had, whose maps were written more often */
	for (i = 0; leftover != 0 && i < 2; i++) {
		struct raid_wib_map *map = (void *)(d->data + MAP(i) * UT_BLOCKLEN);

		memcpy(map, g_raid->wib->map, g_raid->wib->map->length);
		map->regions[0] = 0;
		map->seq_number += 1000 + i;
		map->crc = 0;
		map->crc = spdk_crc32c_update(map, map->length, 0);
	}
	memcpy(d->durable, d->data, (DATA_OFFSET + DATA) * UT_BLOCKLEN);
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
	LOST_OF_A_LEG,
	LOST_DATA_OF_A_LEG,
	NUM_LOST,
};
static uint8_t g_loser;

/* What a run left on the legs */
static void
restore(enum lost lost)
{
	size_t size = (DATA_OFFSET + DATA) * UT_BLOCKLEN, meta = DATA_OFFSET * UT_BLOCKLEN;
	bool loses;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		loses = i == g_loser;
		memcpy(g_legs[i]->data, lost == LOST_ALL || (loses && lost != LOST_NOTHING) ?
		       g_cut.durable[i] : g_cut.data[i], size);
		if (loses && lost == LOST_DATA_OF_A_LEG) {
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

/* The writes of a raid whose replicas are moved, one after the other */
static void
run_replaced(void)
{
	uint8_t i;

	SPDK_CU_ASSERT_FATAL(assemble(g_num_legs, 1) == 0);
	raid_open();
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	for (i = 0; i < g_num_legs; i++) {
		replace_leg(i, 0);
		CU_ASSERT(do_write(0, STRIPE, 0x22) == 0);
		flushed();
		if (i == g_num_legs - 1) {
			cut_from_here();
		}
		start(SPDK_BDEV_IO_TYPE_WRITE, 0, STRIPE, 0x33);
		rejoin(g_legs[i]);
		CU_ASSERT(do_write(4, STRIPE, 0x44 + 0x11 * i) == 0);
	}
	CU_ASSERT(do_write(8, STRIPE, 0x66) == 0);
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
power_cut(enum spdk_bdev_raid_level level, uint8_t num_legs, uint8_t loser)
{
	uint8_t i;

	g_level = level;
	g_loser = loser;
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
test_power_cut_as_members_join(void)
{
	uint8_t i;

	g_level = SPDK_BDEV_RAID_LEVEL_RAID1;
	g_loser = 1;
	for (i = 0; i < UT_MAX_LEGS; i++) {
		g_cut.data[i] = malloc((DATA_OFFSET + DATA) * UT_BLOCKLEN);
		g_cut.durable[i] = malloc((DATA_OFFSET + DATA) * UT_BLOCKLEN);
		SPDK_CU_ASSERT_FATAL(g_cut.data[i] && g_cut.durable[i]);
	}
	CU_ASSERT(cut_everywhere(2, run_replaced, false) > 3);
	for (i = 0; i < UT_MAX_LEGS; i++) {
		free(g_cut.data[i]);
		free(g_cut.durable[i]);
	}
}

static void
test_power_cut_raid1(void)
{
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID1, 2, 1);
	/* the one that the others are made like */
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID1, 3, 0);
	/* the only one of the two that has the map */
	g_thin_leg = 0;
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID1, 2, 1);
	g_thin_leg = -1;
}

static void
test_power_cut_raid5f(void)
{
	power_cut(SPDK_BDEV_RAID_LEVEL_RAID5F, 3, 2);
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

static int
settle_map(void)
{
	return rpc(rpc_bdev_raid_settle, "{'name':'r'}");
}

/* Evariops 0309: the writer of a volume moves to another node. What it wrote lately is not on the
 * maps as the next raid is assembled over the members, with no wait for the periods to end, and
 * without the caches of the members. */
static void
settled_for_the_next(enum spdk_bdev_raid_level level, uint8_t num_legs)
{
	uint64_t looked_at;
	uint8_t i;

	open_raid(level, num_legs);
	time_goes_by(3);
	CU_ASSERT(do_write(0, DATA, 0x11) == 0);
	CU_ASSERT(all_mapped(0) && all_mapped(DATA - 1));
	looked_at = spdk_get_ticks();
	CU_ASSERT(settle_map() == 0);
	CU_ASSERT(spdk_get_ticks() - looked_at < PERIOD_US * spdk_get_ticks_hz() / SPDK_SEC_TO_USEC);
	for (i = 0; i < num_legs; i++) {
		CU_ASSERT(!mapped(g_legs[i], 0) && !mapped(g_legs[i], DATA - 1));
		CU_ASSERT(memcmp(g_legs[i]->durable + DATA_OFFSET * UT_BLOCKLEN, leg_data(g_legs[i]),
				 DATA * UT_BLOCKLEN) == 0);
	}
	/* there is nothing left to do, and it is right all the same */
	g_map_writes = 0;
	CU_ASSERT(settle_map() == 0 && g_map_writes == 0);

	/* the one before is still there: it stops after that */
	save_legs();
	raid_close();
	restore_legs();
	SPDK_CU_ASSERT_FATAL(assemble(num_legs, 2) == 0);
	raid_open();
	CU_ASSERT(g_raid->wib->num_suspects == 0);
	raid_close();
	close_legs();
}

static void
test_settled_for_the_next(void)
{
	settled_for_the_next(SPDK_BDEV_RAID_LEVEL_RAID1, 3);
	settled_for_the_next(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
}

/* A write under way keeps its region there, and one that comes after has it put back first. */
static void
test_settle_beside_writes(void)
{
	uint32_t i;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	for (i = 0; i < 2; i++) {
		time_goes_by(3);
		g_slow_leg = g_legs[1];
		start(SPDK_BDEV_IO_TYPE_WRITE, 0, 1, 0x11);
		settle();
		CU_ASSERT(g_legs[1]->held == 1 && all_mapped(0));
		if (i == 1) {
			/* of the period before */
			time_goes_by(1);
		}
		CU_ASSERT(settle_map() == -EBUSY);
		CU_ASSERT(all_mapped(0) && g_host.outstanding == 1);
		g_slow_leg = NULL;
		leg_release(g_legs[1]);
		settle();
		CU_ASSERT(g_host.outstanding == 0);
		CU_ASSERT(settle_map() == 0 && !mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));

		g_slow_leg = g_legs[1];
		start(SPDK_BDEV_IO_TYPE_WRITE, 0, 1, 0x22);
		settle();
		CU_ASSERT(g_legs[1]->held == 1 && differ(0) && all_mapped(0));
		g_slow_leg = NULL;
		leg_release(g_legs[1]);
		settle();
	}
	raid_close();
	close_legs();
}

/* Where the members may differ since a crash is told to the next raid. */
static void
test_settle_keeps_the_suspects(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	g_slow_leg = g_legs[1];
	start(SPDK_BDEV_IO_TYPE_WRITE, 0, 1, 0x11);
	settle();
	CU_ASSERT(differ(0));
	save_legs();
	g_slow_leg = NULL;
	leg_release(g_legs[1]);
	settle();
	raid_close();
	restore_legs();
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	CU_ASSERT(suspect(0) && differ(0));
	CU_ASSERT(do_write(REGION, 1, 0x22) == 0 && all_mapped(REGION));
	CU_ASSERT(settle_map() == 0);
	CU_ASSERT(suspect(0) && all_mapped(0));
	CU_ASSERT(!mapped(g_legs[0], REGION) && !mapped(g_legs[1], REGION));
	/* and once they are made alike, it is not */
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(!suspect(0) && !differ(0));
	CU_ASSERT(settle_map() == 0 && !mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
	raid_close();
	close_legs();
}

/* It is answered once whatever comes in between: a period that ends, another who asks, members that
 * do not take the map, or the end of the raid. */
static void
test_settle_is_answered(void)
{
	struct spdk_jsonrpc_request second;
	uint32_t i;

	for (i = 0; i < 2; i++) {
		open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
		time_goes_by(3);
		CU_ASSERT(do_write(0, 1, 0x11) == 0);
		time_goes_by(1);
		g_slow_flush = g_legs[0];
		time_goes_by(1);
		CU_ASSERT(g_legs[0]->held == 1);
		rpc_start(&g_rpc, rpc_bdev_raid_settle, "{'name':'r'}");
		settle();
		CU_ASSERT(g_rpc.answers == 0);
		rpc_start(&second, rpc_bdev_raid_settle, "{'name':'r'}");
		CU_ASSERT(second.answers == 1 && second.rc == -EBUSY);
		if (i == 1) {
			ut_host_close(&g_host);
			rpc_start(&second, rpc_bdev_raid_delete, "{'name':'r'}");
			settle();
			CU_ASSERT(g_rpc.answers == 0 && second.answers == 0);
		}
		g_slow_flush = NULL;
		leg_release(g_legs[0]);
		settle_for(100 * 1000);
		CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == (i == 0 ? 0 : -ENODEV));
		if (i == 0) {
			CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
			raid_close();
		} else {
			CU_ASSERT(second.answers == 1 && second.rc == 0);
			CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
			g_raid = NULL;
		}
		close_legs();
	}

	/* a raid that lost its members to another writer */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	g_refuse_map[0] = g_refuse_map[1] = true;
	CU_ASSERT(settle_map() != 0);
	CU_ASSERT(mapped(g_legs[0], 0));
	g_refuse_map[0] = g_refuse_map[1] = false;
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

static void
told(struct spdk_bdev_io *io, bool success, void *arg)
{
	uint32_t cdw0;
	int sct, sc;

	spdk_bdev_io_get_nvme_status(io, &cdw0, &sct, &sc);
	*(uint32_t *)arg = sct << 8 | sc;
	spdk_bdev_free_io(io);
}

/* Returns the status that the host is given. */
static uint32_t
write_told(uint64_t lba)
{
	static uint8_t buf[UT_BLOCKLEN];
	uint32_t sc = UINT32_MAX;

	memset(buf, 0x55, sizeof(buf));
	SPDK_CU_ASSERT_FATAL(spdk_bdev_write_blocks(g_host.desc, g_host.ch, buf, lba, 1, told, &sc) == 0);
	settle_for(100 * 1000);
	return sc;
}

/* The first leg does not answer any more, for a minute, and has a map to write as it fails a write of
 * the host. That one is told that it is done once the superblock of the other leg says who missed it,
 * and does not wait for the map. */
static void
test_miss_told_beside_a_map(void)
{
	static uint8_t buf[UT_BLOCKLEN];
	uint32_t sc = UINT32_MAX, seconds;

	memset(buf, 0x55, sizeof(buf));
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	g_slow_map = g_legs[0];
	start(SPDK_BDEV_IO_TYPE_WRITE, REGION, 1, 0x22);
	settle();
	CU_ASSERT(g_legs[0]->held == 1 && g_host.outstanding == 1);

	g_legs[0]->fail_next_writes = 1;
	SPDK_CU_ASSERT_FATAL(spdk_bdev_write_blocks(g_host.desc, g_host.ch, buf, 0, 1, told, &sc) == 0);
	for (seconds = 0; seconds < 60; seconds++) {
		settle();
		if (sc != UINT32_MAX) {
			break;
		}
		spdk_delay_us(SPDK_SEC_TO_USEC);
	}
	CU_ASSERT(sc == 0 && seconds == 0 && g_legs[0]->held == 1);

	/* the power goes: the leg without the write is not taken for the equal of the other */
	save_legs();
	g_slow_map = NULL;
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	CU_ASSERT(sc == 0 && g_host.outstanding == 0 && num_serving() == 1);
	raid_close();
	restore_legs();
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	CU_ASSERT(serves(g_legs[1]) && !serves(g_legs[0]));
	CU_ASSERT(ut_host_read(&g_host, 0, 1) == 0 && g_host.buf[0] == 0x55);
	raid_close();
	close_legs();
}

static bool
is_counted_in(const struct ut_disk *leg, uint8_t slot)
{
	const struct raid_bdev_superblock *sb = (const struct raid_bdev_superblock *)leg->data;

	CU_ASSERT(memcmp(sb->signature, RAID_BDEV_SB_SIG, sizeof(sb->signature)) == 0);
	return sb->base_bdevs[slot].state == RAID_SB_BASE_BDEV_CONFIGURED;
}

/* A member joins as a map is on its way: it is filled meanwhile. It gets its own after that, ahead
 * of the superblock that counts it in, be it the one of a write that another member missed. */
static void
test_join_as_a_map_is_written(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 3);
	time_goes_by(3);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	settle_for(100 * 1000);
	memset(g_legs[2]->data, 0, DATA_OFFSET * UT_BLOCKLEN);
	memset(g_legs[2]->durable, 0, DATA_OFFSET * UT_BLOCKLEN);
	/* the map that a period ends with */
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	time_goes_by(1);
	CU_ASSERT(do_write(REGION, 1, 0x22) == 0);
	g_slow_map = g_legs[0];
	time_goes_by(1);
	CU_ASSERT(g_legs[0]->held == 1 && g_host.outstanding == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg2'}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->process == NULL && num_differ() == 0);
	g_legs[1]->fail_next_writes = 1;
	start(SPDK_BDEV_IO_TYPE_WRITE, REGION, 1, 0x33);
	settle_for(100 * 1000);
	CU_ASSERT(!mapped(g_legs[2], REGION));
	CU_ASSERT(!is_counted_in(g_legs[2], 2));
	g_slow_map = NULL;
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]) && serves(g_legs[2]));
	CU_ASSERT(mapped(g_legs[0], REGION) && mapped(g_legs[2], REGION));
	CU_ASSERT(is_counted_in(g_legs[2], 2));
	raid_close();
	close_legs();
}

/* The raid is deleted while both are under way, or that map alone: it waits for them. */
static void
test_delete_beside_a_map(void)
{
	uint8_t i;

	for (i = 0; i < 2; i++) {
		open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 3);
		time_goes_by(3);
		CU_ASSERT(do_write(0, 1, 0x11) == 0);
		time_goes_by(1);
		CU_ASSERT(do_write(REGION, 1, 0x22) == 0);
		g_slow_map = g_legs[0];
		time_goes_by(1);
		CU_ASSERT(g_legs[0]->held == 1 && g_host.outstanding == 0);
		g_slow_sb = i == 0 ? g_legs[1] : NULL;
		g_legs[0]->fail_next_writes = 1;
		start(SPDK_BDEV_IO_TYPE_WRITE, REGION, 1, 0x33);
		settle_for(100 * 1000);
		CU_ASSERT(g_host.outstanding == (i == 0 ? 1 : 0) && g_legs[1]->held == (i == 0 ? 1 : 0));
		rpc_start(&g_rpc, rpc_bdev_raid_delete, "{'name':'r'}");
		settle_for(100 * 1000);
		CU_ASSERT(g_rpc.answers == 0);
		g_slow_sb = g_slow_map = NULL;
		leg_release(g_legs[1]);
		settle_for(100 * 1000);
		CU_ASSERT(g_host.outstanding == 0 && g_rpc.answers == 0);
		leg_release(g_legs[0]);
		settle_for(100 * 1000);
		ut_host_close(&g_host);
		settle_for(100 * 1000);
		CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0 && raid_bdev_find_by_name("r") == NULL);
		g_raid = NULL;
		close_legs();
	}
}

/* A thin member that is full is no failed one. The map is on the others; without it on two of them
 * a write is refused as one that has no room for its data, and what the map has is still written. */
static void
test_no_room_for_the_map(void)
{
	const uint32_t full = SPDK_NVME_SCT_GENERIC << 8 | SPDK_NVME_SC_CAPACITY_EXCEEDED;
	uint32_t writes;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	g_full_map[1] = true;
	CU_ASSERT(write_told(0) == 0);
	CU_ASSERT(num_serving() == 2 && num_differ() == 0);
	CU_ASSERT(mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));

	g_full_map[0] = true;
	CU_ASSERT(write_told(REGION) == full);
	CU_ASSERT(ut_holds(g_legs[0], DATA_OFFSET + REGION, 1, 0));
	CU_ASSERT(ut_holds(g_legs[1], DATA_OFFSET + REGION, 1, 0));
	CU_ASSERT(write_told(1) == 0);
	/* the members are alike, and are not asked all the time */
	writes = g_map_writes;
	time_goes_by(6);
	CU_ASSERT(num_serving() == 2 && num_differ() == 0 && g_raid->content_doubts == 0);
	CU_ASSERT(g_map_writes - writes <= 2 * 6);

	/* room on one is enough, for what it did not have either */
	CU_ASSERT(write_told(2 * REGION) == full);
	g_full_map[1] = false;
	CU_ASSERT(write_told(2 * REGION) == 0);
	CU_ASSERT(mapped(g_legs[1], 2 * REGION) && !mapped(g_legs[0], 2 * REGION));
	/* and then for the data, as before there was a map */
	g_full_data[0] = g_full_data[1] = true;
	CU_ASSERT(write_told(2 * REGION) == full && num_serving() == 2);
	raid_close();
	close_legs();
}

/* The peer of a full member fails: it leaves, and there is nobody to differ from. */
static void
test_no_room_and_a_failure(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	g_full_map[0] = true;
	g_refuse_map[1] = true;
	CU_ASSERT(write_told(0) == 0);
	CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]));

	/* the one that joins has the map that this one lacks */
	g_refuse_map[1] = false;
	rejoin(g_legs[1]);
	CU_ASSERT(write_told(1) == 0 && mapped(g_legs[1], 0) && num_differ() == 0);
	raid_close();
	close_legs();

	/* any two of three have it at least once */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	time_goes_by(3);
	g_full_map[0] = true;
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	CU_ASSERT(num_serving() == 3 && mapped(g_legs[1], 0) && mapped(g_legs[2], 0));
	g_full_map[2] = true;
	CU_ASSERT(do_write(REGION, STRIPE, 0x11) != 0);
	CU_ASSERT(num_serving() == 3 && num_differ() == 0);
	raid_close();
	close_legs();
}

static bool g_torn[UT_MAX_LEGS];

/* The legs as the power leaves them in the middle of a write of the map, which goes to each */
static void
tear_map(const struct spdk_bdev_io *io)
{
	uint8_t i;

	if (!is_map(io)) {
		return;
	}
	if (!g_torn[0] && !g_torn[1]) {
		save_legs();
	}
	for (i = 0; i < g_num_legs; i++) {
		if (io->bdev == &g_legs[i]->bdev) {
			memset(g_saved[i] + io->u.bdev.offset_blocks * UT_BLOCKLEN +
			       offsetof(struct raid_wib_map, regions), 0xff, 8);
			g_torn[i] = true;
		}
	}
	if (g_torn[0] && g_torn[1]) {
		g_on_leg_write = NULL;
	}
}

/* The slot that has the last map they all took is not written over before the next is on them. */
static void
test_refused_map_keeps_the_last(void)
{
	uint8_t i;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	CU_ASSERT(write_told(0) == 0 && all_mapped(0));
	g_full_map[0] = g_full_map[1] = true;
	CU_ASSERT(write_told(REGION) != 0);
	g_full_map[0] = g_full_map[1] = false;
	/* the power goes in the middle of it */
	g_on_leg_write = tear_map;
	CU_ASSERT(write_told(REGION) == 0);
	CU_ASSERT(g_on_leg_write == NULL);
	raid_close();
	restore_legs();
	for (i = 0; i < 2; i++) {
		CU_ASSERT(g_torn[i]);
	}
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	CU_ASSERT(suspect(0) && g_raid->content_doubts == 0);
	raid_open();
	raid_close();
	close_legs();
}

/* The regions written stay the same: no map is written for that. The node of the raid stops with a
 * write on its way to members that all joined meanwhile. */
static void
check_joiners(enum spdk_bdev_raid_level level, uint8_t num_legs, uint8_t num_joiners, uint8_t leftover)
{
	uint8_t i;

	open_raid(level, num_legs);
	time_goes_by(3);
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	for (i = 0; i < num_joiners; i++) {
		replace_leg(i, leftover);
		CU_ASSERT(do_write(0, STRIPE, 0x22) == 0);
		rejoin(g_legs[i]);
		CU_ASSERT(do_write(0, STRIPE, 0x22) == 0);
	}
	g_map_writes = 0;
	for (i = 0; i < 4; i++) {
		time_goes_by(1);
		CU_ASSERT(do_write(0, STRIPE, 0x33) == 0);
	}
	CU_ASSERT(g_map_writes == 0 && all_mapped(0));
	flushed();
	g_slow_leg = g_legs[num_joiners - 1];
	start(SPDK_BDEV_IO_TYPE_WRITE, 0, STRIPE, 0x44);
	settle();
	CU_ASSERT(differ(0));
	save_legs();
	g_slow_leg = NULL;
	leg_release(g_legs[num_joiners - 1]);
	settle();
	raid_close();
	restore_legs();

	/* a member that was there all along goes with that node */
	SPDK_CU_ASSERT_FATAL(assemble(num_joiners, 2) == 0);
	CU_ASSERT(suspect(0) && g_raid->content_doubts == 0);
	raid_open();
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(ut_host_read(&g_host, 0, STRIPE) == 0);
	for (i = 0; i < num_joiners; i++) {
		CU_ASSERT(level == SPDK_BDEV_RAID_LEVEL_RAID5F ||
			  memcmp(leg_data(g_legs[i]), g_host.buf, STRIPE * UT_BLOCKLEN) == 0);
	}
	CU_ASSERT(num_joiners < num_legs || (!differ(0) && g_raid->wib->num_suspects == 0));
	raid_close();
	close_legs();
}

static void
test_members_that_joined(void)
{
	check_joiners(SPDK_BDEV_RAID_LEVEL_RAID1, 2, 2, 0);
	check_joiners(SPDK_BDEV_RAID_LEVEL_RAID1, 2, 2, 1);
	check_joiners(SPDK_BDEV_RAID_LEVEL_RAID1, 3, 3, 0);
	check_joiners(SPDK_BDEV_RAID_LEVEL_RAID5F, 3, 3, 0);
}

/* One write lands as the superblock that counts the member in is about to be written: to a region
 * that the map given to it lacks. */
static void
write_ahead_of_sb(const struct spdk_bdev_io *io)
{
	const struct raid_bdev_superblock *sb = io->u.bdev.iovs[0].iov_base;
	uint8_t i;

	if (io->u.bdev.offset_blocks != 0 || io->bdev != &g_legs[1]->bdev) {
		return;
	}
	for (i = 0; i < sb->base_bdevs_size; i++) {
		if (sb->base_bdevs[i].slot == 1 && sb->base_bdevs[i].state != RAID_SB_BASE_BDEV_CONFIGURED) {
			return;
		}
	}
	g_on_leg_write = NULL;
	CU_ASSERT(mapped(g_legs[1], 0) && !mapped(g_legs[1], REGION));
	start(SPDK_BDEV_IO_TYPE_WRITE, REGION, 1, 0x55);
}

static void
test_write_as_a_member_joins(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	replace_leg(1, 0);
	CU_ASSERT(do_write(0, 1, 0x22) == 0);
	g_on_leg_write = write_ahead_of_sb;
	rejoin(g_legs[1]);
	CU_ASSERT(g_on_leg_write == NULL && g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(all_mapped(REGION) && num_differ() == 0);
	raid_close();
	close_legs();
}

/* One that does not take the map is not counted in. */
static void
test_joiner_refuses_the_map(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	time_goes_by(3);
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	replace_leg(1, 0);
	g_refuse_map[1] = true;
	(void)rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}");
	settle_for(100 * 1000);
	CU_ASSERT(!serves(g_legs[1]) && serves(g_legs[0]));
	CU_ASSERT(do_write(0, 1, 0x22) == 0);
	g_refuse_map[1] = false;
	rejoin(g_legs[1]);
	CU_ASSERT(all_mapped(0) && num_differ() == 0);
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
	time_goes_by(3);
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	time_goes_by(3);
	CU_ASSERT(do_write(REGION, STRIPE, 0x11) == 0);
	CU_ASSERT(mapped(g_legs[0], REGION) && !mapped(g_legs[0], 0));
	CU_ASSERT(mapped(g_legs[1], REGION) && !mapped(g_legs[1], 0));
	save_legs();
	raid_close();
	restore_legs();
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

/* The power goes with every region on the maps, and the legs differ in these two blocks. */
static void
stop_with_all_suspect(uint64_t lba1, uint64_t lba2)
{
	time_goes_by(3);
	CU_ASSERT(do_write(0, DATA, 0x11) == 0);
	flushed();
	save_legs();
	raid_close();
	restore_legs();
	ut_fill(g_legs[1], DATA_OFFSET + lba1, 1, 0x77);
	ut_fill(g_legs[1], DATA_OFFSET + lba2, 1, 0x77);
}

/* A block that no leg gives keeps its region, and only that one. It is tried again, less and less
 * often, or as another member is there. */
static void
check_bad_block(enum spdk_bdev_raid_level level, uint8_t num_legs, uint8_t bad_legs, uint64_t lba)
{
	uint64_t doubts = level == SPDK_BDEV_RAID_LEVEL_RAID5F ? 1 : 0;
	uint32_t i, reads, passes = 0;

	open_raid(level, num_legs);
	stop_with_all_suspect(2, 3 * REGION);
	g_bad_lba = lba;
	g_bad_legs = bad_legs;
	SPDK_CU_ASSERT_FATAL(assemble(num_legs, 2) == 0);
	raid_open();
	CU_ASSERT(raid_bdev_wib_suspect_blocks(g_raid) >= DATA);
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(suspect(REGION) && raid_bdev_wib_suspect_blocks(g_raid) == REGION);
	CU_ASSERT(num_differ() == 0);
	CU_ASSERT(!g_raid->verify_active && g_raid->content_doubts == doubts);
	CU_ASSERT(mapped(g_legs[0], REGION));

	/* six hours */
	for (i = 0; i < 6 * 720; i++) {
		reads = g_bad_reads;
		time_goes_by(1);
		passes += g_bad_reads != reads ? 1 : 0;
		/* a minute, then two... */
		CU_ASSERT(i != 11 || passes == 0);
		CU_ASSERT(i != 13 || passes == 1);
	}
	CU_ASSERT(passes >= 8 && passes <= 14);
	CU_ASSERT(suspect(REGION) && g_raid->content_doubts == doubts);
	/* the control plane may look for itself meanwhile */
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','ranges':[{'start_lba':0,"
		      "'num_blocks':8}]}") == 0);

	g_bad_legs = 0;
	time_goes_by(720);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && num_differ() == 0);
	raid_close();
	close_legs();
}

static void
test_block_that_no_leg_gives(void)
{
	check_bad_block(SPDK_BDEV_RAID_LEVEL_RAID1, 2, 0x3, REGION + 1);
	/* the first stripe of region 1 has its data and its parity on the three */
	check_bad_block(SPDK_BDEV_RAID_LEVEL_RAID5F, 3, 0x3, REGION / 2);
}

/* What differs cannot be written back on a thin leg that is full: the others are done. */
static void
test_resync_without_room(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_with_all_suspect(REGION, REGION + 1);
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	g_full_data[1] = true;
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(num_serving() == 2 && raid_bdev_wib_suspect_blocks(g_raid) == REGION);
	CU_ASSERT(suspect(REGION) && differ(REGION));
	g_full_data[1] = false;
	time_goes_by(13);
	settle_for(100 * 1000);
	CU_ASSERT(num_serving() == 2 && g_raid->wib->num_suspects == 0 && num_differ() == 0);
	raid_close();
	close_legs();
}

/* Two legs of three: they are made alike without the third, which is compared once it is there. */
static void
test_resync_without_a_leg(void)
{
	uint32_t reads;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 3);
	stop_with_all_suspect(2, 3 * REGION);
	SPDK_CU_ASSERT_FATAL(assemble(3, 2) == 0);
	raid_open();
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == -EBUSY);
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(memcmp(leg_data(g_legs[0]), leg_data(g_legs[1]), DATA * UT_BLOCKLEN) == 0);
	CU_ASSERT(raid_bdev_wib_suspect_blocks(g_raid) == DATA && mapped(g_legs[0], 0));
	/* once */
	reads = g_data_reads;
	time_goes_by(100);
	CU_ASSERT(g_data_reads == reads);
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0"));

	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg2'}") == 0);
	settle_for(100 * 1000);
	time_goes_by(3);
	settle_for(100 * 1000);
	CU_ASSERT(num_serving() == 3 && num_differ() == 0 && g_raid->wib->num_suspects == 0);
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
	raid_close();
	close_legs();
}

static const char *g_seeds;
static int g_seeded_rc;

/* What the host read once is what it reads, when the leg that comes back is the one read first. */
static void
seeded(const char *ranges)
{
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg0',"
		      "'write_only':true}") == 0);
	settle_for(100 * 1000);
	ut_faults_on();
	g_seeded_rc = rpc(rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg0',"
			  "'ranges':[%s]}", ranges);
	ut_faults_off();
	settle_for(100 * 1000);
}

static void
run_seeded(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_with_all_suspect(REGION, 3 * REGION + 1);
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	/* it leaves before the resync */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
	CU_ASSERT(ut_host_read(&g_host, REGION, 1) == 0 && g_host.buf[0] == 0x77);
	CU_ASSERT(do_write(2, 1, 0x22) == 0 && do_write(DATA - 1, 1, 0x33) == 0);

	/* all that was written since, and all of it is suspect too */
	seeded(g_seeds);
	if (g_seeded_rc != 0) {
		CU_ASSERT(ut_fault_fired());
	}
	if (!serves(g_legs[0])) {
		rejoin(g_legs[0]);
	}
	CU_ASSERT(ut_host_read(&g_host, REGION, 1) == 0 && g_host.buf[0] == 0x77);
	CU_ASSERT(ut_host_read(&g_host, 3 * REGION + 1, 1) == 0 && g_host.buf[0] == 0x77);
	CU_ASSERT(num_differ() == 0);
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && num_differ() == 0);
	CU_ASSERT(ut_host_read(&g_host, REGION, 1) == 0 && g_host.buf[0] == 0x77);
	raid_close();
	close_legs();
}

static void
test_seeded_with_suspects(void)
{
	static const char *const seeds[] = {
		"{'offset_blocks':2,'length_blocks':1},{'offset_blocks':39,'length_blocks':1}",
		"{'offset_blocks':0,'length_blocks':4},{'offset_blocks':4,'length_blocks':10},"
		"{'offset_blocks':30,'length_blocks':10}",
	};
	uint32_t i;

	for (i = 0; i < SPDK_COUNTOF(seeds); i++) {
		g_seeds = seeds[i];
		CU_ASSERT(ut_each_fault(run_seeded) >= 1);
	}
}

static bool
has_range(uint32_t i, uint64_t offset, uint64_t num)
{
	const struct raid_bdev_seed_range *range = &g_raid->process->seed_ranges[i];

	return range->offset_blocks == offset && range->num_blocks == num;
}

/* What the rebuild copies: in order, and nothing twice */
static void
test_seeds(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg0',"
		      "'write_only':true}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(do_write(0, DATA, 0x11) == 0);
	/* blocks 8 to 15, and from 32 on */
	raid_wib_set(g_raid->wib->suspect, 1);
	raid_wib_set(g_raid->wib->suspect, 4);
	g_raid->wib->num_suspects = 2;
	g_slow_leg = g_legs[0];
	rpc_start(&g_rpc, rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg0','ranges':["
		  "{'offset_blocks':1,'length_blocks':2},{'offset_blocks':6,'length_blocks':4},"
		  "{'offset_blocks':12,'length_blocks':1},{'offset_blocks':25,'length_blocks':3},"
		  "{'offset_blocks':30,'length_blocks':2}]}");
	settle();
	SPDK_CU_ASSERT_FATAL(g_raid->process != NULL);
	CU_ASSERT(g_raid->process->num_seed_ranges == 4 && has_range(0, 1, 2) && has_range(1, 6, 10) &&
		  has_range(2, 25, 3) && has_range(3, 30, 10));
	g_slow_leg = NULL;
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	CU_ASSERT(num_serving() == 2 && num_differ() == 0);
	raid_close();
	close_legs();
}

#define NUM_RAIDS	11

/* A target that comes back has all its raids to resync at once. */
static void
test_many_resyncs(void)
{
	struct ut_disk *disks[NUM_RAIDS][2];
	struct raid_bdev *raids[NUM_RAIDS];
	uint32_t i, j, active, max = 0, left = NUM_RAIDS;
	char name[8];

	g_level = SPDK_BDEV_RAID_LEVEL_RAID1;
	open_legs(0);
	for (i = 0; i < NUM_RAIDS; i++) {
		for (j = 0; j < 2; j++) {
			snprintf(name, sizeof(name), "d%u%c", i, 'a' + j);
			disks[i][j] = ut_disk_create(name, DATA_OFFSET + DATA);
			leg_plugged(disks[i][j]);
		}
		CU_ASSERT(rpc(rpc_bdev_raid_create, "{'name':'r%u','raid_level':'raid1','superblock':true,"
			      "'incarnation':'ut','base_bdevs':['d%ua','d%ub']}", i, i, i) == 0);
		settle_for(100 * 1000);
		snprintf(name, sizeof(name), "r%u", i);
		raids[i] = raid_bdev_find_by_name(name);
		SPDK_CU_ASSERT_FATAL(raids[i] != NULL);
		for (j = 0; j < 4; j++) {
			raid_wib_set(raids[i]->wib->suspect, j);
		}
		raids[i]->wib->num_suspects = 4;
	}
	spdk_delay_us(PERIOD_US);
	for (i = 0; i < 100000 && left > 0; i++) {
		spdk_thread_poll(g_ut_threads[0].thread, 1, 0);
		for (j = 0, active = 0, left = 0; j < NUM_RAIDS; j++) {
			active += raids[j]->verify_active ? 1 : 0;
			left += raids[j]->wib->num_suspects != 0 ? 1 : 0;
		}
		max = spdk_max(max, active);
	}
	/* without another period */
	CU_ASSERT(left == 0 && max > 1 && max <= 4);
	settle_for(100 * 1000);

	for (i = 0; i < NUM_RAIDS; i++) {
		CU_ASSERT(rpc(rpc_bdev_raid_delete, "{'name':'r%u'}", i) == 0);
		settle_for(100 * 1000);
		for (j = 0; j < 2; j++) {
			ut_disk_free(disks[i][j]);
		}
	}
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

/* A raid5f with a stripe that this member did not take: the host knows, and the member stays. */
static void
open_with_a_failed_write(uint8_t leg)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	time_goes_by(3);
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	CU_ASSERT(all_mapped(0) && !differ(0));
	g_legs[leg]->fail_next_writes = 1;
	CU_ASSERT(do_write(0, STRIPE, 0x62) == -EIO);
	CU_ASSERT(num_serving() == 3 && num_differ() > 0 && all_mapped(0));
}

/* What the raid makes up for any member of it is what it gives with them all. */
static void
as_good_without_any(void)
{
	static uint8_t seen[DATA * UT_BLOCKLEN];
	uint8_t leg;

	for (leg = 0; leg < 3; leg++) {
		CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0);
		memcpy(seen, g_host.buf, sizeof(seen));
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'%s'}", g_legs[leg]->name) == 0);
		CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0);
		CU_ASSERT(memcmp(seen, g_host.buf, sizeof(seen)) == 0);
		rejoin(g_legs[leg]);
	}
}

/* No member leaves for such a write. Its stripe is made whole again, and is on the maps until then. */
static void
test_failed_write_of_a_raid5f(void)
{
	uint8_t leg, i;

	for (leg = 0; leg < 3; leg++) {
		open_with_a_failed_write(leg);
		time_goes_by(3);
		settle_for(100 * 1000);
		CU_ASSERT(num_differ() == 0 && g_raid->content_doubts == 0);
		as_good_without_any();
		time_goes_by(3);
		CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0) && !mapped(g_legs[2], 0));
		raid_close();
		close_legs();

		/* the raid is stopped before that */
		open_with_a_failed_write(leg);
		raid_close();
		CU_ASSERT(all_mapped(0));
		SPDK_CU_ASSERT_FATAL(assemble(3, 2) == 0);
		raid_open();
		CU_ASSERT(suspect(0) && g_raid->content_doubts == 0);
		time_goes_by(1);
		settle_for(100 * 1000);
		CU_ASSERT(num_differ() == 0 && g_raid->wib->num_suspects == 0);
		as_good_without_any();
		raid_close();
		close_legs();
	}

	/* a write that no member was sent: they refused its map */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	time_goes_by(3);
	g_full_map[0] = g_full_map[1] = g_full_map[2] = true;
	CU_ASSERT(do_write(REGION, STRIPE, 0x11) != 0);
	g_full_map[0] = g_full_map[1] = g_full_map[2] = false;
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	for (i = 0; i < 3; i++) {
		time_goes_by(1);
		CU_ASSERT(g_raid->wib->num_suspects == 0);
	}
	raid_close();
	close_legs();

	/* a scan had seen it before the write failed */
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
	CU_ASSERT(do_write(0, STRIPE, 0x11) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','max_blocks':%d}", 2 * REGION) == 0);
	g_bad_lba = 0;
	g_bad_legs = 7;
	g_legs[2]->fail_next_writes = 1;
	CU_ASSERT(do_write(0, STRIPE, 0x62) == -EIO);
	time_goes_by(2);
	settle_for(100 * 1000);
	CU_ASSERT(suspect(0));
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','start_lba':%d}", 2 * REGION) == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0") && suspect(0));
	g_bad_legs = 0;
	raid_close();
	close_legs();
}

/* What it held of such stripes is lost as it leaves, however soon another one takes its place. */
static void
test_raid5f_replaces_a_member(void)
{
	uint8_t failed;

	for (failed = 0; failed < 2; failed++) {
		if (failed) {
			open_with_a_failed_write(1);
		} else {
			open_raid(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
			stop_dirty();
			SPDK_CU_ASSERT_FATAL(assemble(3, 2) == 0);
			raid_open();
		}
		CU_ASSERT(g_raid->content_doubts == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
		CU_ASSERT(g_raid->content_doubts == 1);
		rejoin(g_legs[2]);
		time_goes_by(3);
		settle_for(100 * 1000);
		CU_ASSERT(num_serving() == 3 && num_differ() == 0);
		CU_ASSERT(g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 1);
		CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
		CU_ASSERT(g_raid->content_doubts == 0);
		raid_close();
		close_legs();
	}

	/* and again, the next time that it happens to the same raid */
	open_with_a_failed_write(1);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	rejoin(g_legs[2]);
	time_goes_by(3);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 1);
	CU_ASSERT(do_write(0, STRIPE, 0x22) == 0);
	g_legs[0]->fail_next_writes = 1;
	CU_ASSERT(do_write(0, STRIPE, 0x33) == -EIO);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	CU_ASSERT(g_raid->content_doubts == 2);
	raid_close();
	close_legs();
}

/* Region 1 is made alike while the members flush what was written before: they may have it in their
 * caches only, and it stays on the maps until the next flush. */
static void
test_resync_as_the_members_flush(void)
{
	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	stop_dirty();
	ut_fill(g_legs[1], DATA_OFFSET + REGION, 1, 0x77);
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	CU_ASSERT(do_write(0, 1, 0x22) == 0 && all_mapped(0) && all_mapped(REGION));
	g_slow_leg = g_legs[1];
	time_goes_by(1);
	CU_ASSERT(g_raid->verify_active && g_legs[1]->held == 1);
	/* the flush for region 0 */
	g_slow_flush = g_legs[0];
	time_goes_by(1);
	CU_ASSERT(g_legs[0]->held == 1);
	g_slow_leg = NULL;
	leg_release(g_legs[1]);
	settle_for(100 * 1000);
	CU_ASSERT(num_differ() == 0 && g_raid->wib->num_suspects == 0);
	g_slow_flush = NULL;
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0) && all_mapped(REGION));
	time_goes_by(2);
	CU_ASSERT(!mapped(g_legs[0], REGION) && !mapped(g_legs[1], REGION));
	raid_close();
	close_legs();
}

/* A member that leaves is owed the regions that it may not have as the others do, or may lose with its
 * cache: the cbt over the raid saw no write of them. */
static void
test_delta_of_a_member_that_leaves(void)
{
	const struct vbdev_cbt_range *owed = g_cbt.owed;
	uint32_t periods;

	for (periods = 0; periods < 5; periods++) {
		open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
		stop_dirty();
		ut_fill(g_legs[1], DATA_OFFSET + REGION, 1, 0x77);
		SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
		raid_open();
		time_goes_by(periods);
		CU_ASSERT(suspect(REGION) == (periods == 0));
		g_cbt.num_owed = 0;
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		if (periods < 2) {
			CU_ASSERT(g_cbt.num_owed == 1 && owed[0].offset_blocks == REGION &&
				  owed[0].num_blocks == REGION);
		} else if (periods == 4) {
			CU_ASSERT(g_cbt.num_owed == 0);
		}
		raid_close();
		close_legs();
	}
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

/* The raid of three or two legs is outside a view. The first leg misses a write that the host is told
 * is done, and the power goes before a superblock says so. */
static void
stop_with_a_miss_unrecorded(uint8_t num_legs)
{
	g_level = SPDK_BDEV_RAID_LEVEL_RAID1;
	open_legs(num_legs);
	SPDK_CU_ASSERT_FATAL(assemble(num_legs, 0) == 0);
	raid_open();
	time_goes_by(3);
	CU_ASSERT(do_write(0, 2, 0x11) == 0);
	flushed();
	/* a write that hangs there: the raid cannot be drained, and the leg stays in the superblocks */
	g_slow_leg = g_legs[0];
	start(SPDK_BDEV_IO_TYPE_WRITE, 1, 1, 0x33);
	settle();
	g_slow_leg = NULL;
	g_legs[0]->fail_next_writes = 1;
	CU_ASSERT(write_told(0) == 0);
	CU_ASSERT(leg_data(g_legs[0])[0] == 0x11 && leg_data(g_legs[1])[0] == 0x55);
	save_legs();
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	raid_close();
	restore_legs();
}

static void
nothing_is_overwritten(uint8_t num_legs)
{
	raid_open();
	CU_ASSERT(num_serving() == num_legs && suspect(0) && g_raid->content_doubts == 1);
	time_goes_by(20);
	settle_for(100 * 1000);
	CU_ASSERT(leg_data(g_legs[0])[0] == 0x11 && leg_data(g_legs[1])[0] == 0x55);
	CU_ASSERT(suspect(0) && g_raid->content_doubts == 1);
}

/* The control plane is told which blocks differ, and has the first leg rebuilt from the others. */
static void
settle_by_control_plane(void)
{
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
	CU_ASSERT(strstr(g_rpc.text, "\"divergent_blocks\":0,") == NULL);
	CU_ASSERT(suspect(0) && g_raid->content_doubts == 1);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
	settle_for(100 * 1000);
	rejoin(g_legs[0]);
	CU_ASSERT(leg_data(g_legs[0])[0] == 0x55 && num_differ() == 0);
}

/* Outside a view a write is answered that a member missed, and nothing tells that member from the
 * others after a crash: the resync would write what it has over what the host was told is there. */
static void
test_outside_a_view(void)
{
	uint8_t i;

	/* assembled as it was, or in a view that its volume has since; and the power goes again */
	for (i = 0; i < 4; i++) {
		stop_with_a_miss_unrecorded(2);
		SPDK_CU_ASSERT_FATAL(assemble(2, i % 2 ? 5 : 0) == 0);
		nothing_is_overwritten(2);
		if (i >= 2) {
			CU_ASSERT(do_write(REGION, 1, 0x44) == 0);
			save_legs();
			raid_close();
			restore_legs();
			SPDK_CU_ASSERT_FATAL(assemble(2, 6) == 0);
			nothing_is_overwritten(2);
		}
		settle_by_control_plane();
		CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
		CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0"));
		CU_ASSERT(g_raid->content_doubts == 0 && g_raid->wib->num_suspects == 0);
		time_goes_by(3);
		CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[1], 0));
		raid_close();
		close_legs();
	}

	/* with one of three away, the two others are settled, and it joins them */
	stop_with_a_miss_unrecorded(3);
	SPDK_CU_ASSERT_FATAL(assemble(3, 0) == 0);
	nothing_is_overwritten(3);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	settle_for(100 * 1000);
	settle_by_control_plane();
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
	CU_ASSERT(g_raid->content_doubts == 0 && suspect(0));
	rejoin(g_legs[2]);
	time_goes_by(3);
	settle_for(100 * 1000);
	CU_ASSERT(num_serving() == 3 && num_differ() == 0 && leg_data(g_legs[2])[0] == 0x55);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 0);
	raid_close();
	close_legs();
}

/* It joins a view as it serves, always written at the same place: the map says so at the next period,
 * and what is on its way as the power goes is made alike. */
static void
test_joins_a_view(void)
{
	uint32_t i;

	g_level = SPDK_BDEV_RAID_LEVEL_RAID1;
	open_legs(2);
	SPDK_CU_ASSERT_FATAL(assemble(2, 0) == 0);
	raid_open();
	CU_ASSERT(do_write(0, 1, 0x11) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_journal_view_epoch, "{'name':'r','view_epoch':3,"
		      "'expected_incarnation':'ut','lineage':'" LINEAGE "'}") == 0);
	for (i = 0; i < 3; i++) {
		CU_ASSERT(do_write(0, 1, 0x11) == 0);
		time_goes_by(1);
	}
	CU_ASSERT(all_mapped(0));
	save_legs();
	raid_close();
	restore_legs();
	ut_fill(g_legs[1], DATA_OFFSET, 1, 0x77);
	SPDK_CU_ASSERT_FATAL(assemble(2, 4) == 0);
	raid_open();
	CU_ASSERT(num_serving() == 2 && suspect(0) && g_raid->content_doubts == 0);
	time_goes_by(1);
	settle_for(100 * 1000);
	CU_ASSERT(num_differ() == 0 && g_raid->wib->num_suspects == 0);
	raid_close();
	close_legs();
}

/* ── How long the map keeps a region ───────────────────────────────── */

static int
set_delay(uint32_t seconds)
{
	return rpc(rpc_bdev_raid_set_options, "{'write_intent_delay_sec':%u}", seconds);
}

/* For so long a host writes one block of a region after the other, each time a while after the last:
 * every write finds its region off the map, unless that keeps it. Returns the maps it took. */
static uint32_t
scattered_writes(uint32_t seconds, uint32_t map_ms)
{
	uint32_t i, writes = g_map_writes;

	for (i = 0; i < seconds; i += 5) {
		g_slow_map = g_legs[0];
		start(SPDK_BDEV_IO_TYPE_WRITE, (i / 5 % 4) * REGION, 1, 0x11);
		settle();
		if (g_legs[0]->held > 0) {
			spdk_delay_us(map_ms * 1000);
			g_slow_map = NULL;
			leg_release(g_legs[0]);
			settle();
		}
		g_slow_map = NULL;
		CU_ASSERT(g_host.outstanding == 0);
		time_goes_by(1);
	}
	return g_map_writes - writes;
}

/* Where the writes wait for the map much of the time, it keeps their regions longer; no longer than it
 * is told, nor once they wait no more. */
static void
test_period_goes_by_the_load(void)
{
	uint32_t i, maps;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	CU_ASSERT(set_delay(5) == 0);
	/* each write waits for a map, and has its region taken off by another one */
	maps = scattered_writes(400, 500);
	CU_ASSERT(maps >= 2 * 2 * 80 - 4);
	/* a wait that is short beside the time between two writes is no reason to keep it */
	CU_ASSERT(set_delay(40) == 0);
	CU_ASSERT(scattered_writes(400, 10) >= maps - 4);
	/* and here it is, from then on */
	scattered_writes(100, 500);
	CU_ASSERT(scattered_writes(400, 500) <= maps / 3);

	/* what is written no more is off it within twice that, and then as before */
	time_goes_by(2 * 40 / 5);
	CU_ASSERT(!mapped(g_legs[0], 0) && !mapped(g_legs[0], 3 * REGION));
	for (i = 0; i < 4; i++) {
		CU_ASSERT(do_write(0, 1, 0x22) == 0);
		time_goes_by(8);
		CU_ASSERT(!mapped(g_legs[0], 0));
	}
	CU_ASSERT(do_write(0, 1, 0x22) == 0);
	time_goes_by(3);
	CU_ASSERT(!mapped(g_legs[0], 0));

	/* the raid is told at once of a shorter one */
	scattered_writes(100, 500);
	CU_ASSERT(set_delay(5) == 0);
	scattered_writes(40, 500);
	CU_ASSERT(scattered_writes(400, 500) >= maps - 4);
	CU_ASSERT(set_delay(40) == 0);
	raid_close();
	close_legs();
}

/* Without the map, but for the one that the members have as the raid is assembled. */
static void
test_no_map(void)
{
	uint32_t writes;

	open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	CU_ASSERT(set_delay(0) == 0);
	CU_ASSERT(set_delay(1) == -EINVAL && set_delay(3601) == -EINVAL);
	/* this one has it for good */
	stop_dirty();
	ut_fill(g_legs[1], DATA_OFFSET + REGION, 1, 0x77);
	SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
	raid_open();
	CU_ASSERT(suspect(REGION));
	CU_ASSERT(do_write(0, 1, 0x22) == 0);
	time_goes_by(4);
	settle_for(100 * 1000);
	CU_ASSERT(g_raid->wib->num_suspects == 0 && num_differ() == 0);
	CU_ASSERT(!mapped(g_legs[0], REGION) && !mapped(g_legs[1], REGION));
	writes = g_map_writes;
	CU_ASSERT(do_write(0, DATA, 0x33) == 0);
	time_goes_by(3);
	CU_ASSERT(g_map_writes == writes);
	/* a member that joins has none of another raid */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	memset(g_legs[1]->data, 0xff, DATA_OFFSET * UT_BLOCKLEN);
	memset(g_legs[1]->durable, 0xff, DATA_OFFSET * UT_BLOCKLEN);
	rejoin(g_legs[1]);
	CU_ASSERT(!mapped(g_legs[1], 0) && num_differ() == 0);
	save_legs();
	raid_close();
	restore_legs();
	CU_ASSERT(set_delay(40) == 0);
	SPDK_CU_ASSERT_FATAL(assemble(2, 3) == 0);
	raid_open();
	CU_ASSERT(num_serving() == 2 && g_raid->wib->num_suspects == 0 && g_raid->content_doubts == 0);
	CU_ASSERT(do_write(0, 1, 0x44) == 0 && all_mapped(0));
	raid_close();
	close_legs();
}

/* ── Trims ─────────────────────────────────────────────────────────── */

static uint64_t
trims_of(uint8_t leg)
{
	return g_legs[leg]->count[SPDK_BDEV_IO_TYPE_UNMAP];
}

static void
do_trim(uint64_t lba, uint64_t n)
{
	start(SPDK_BDEV_IO_TYPE_UNMAP, lba, n, 0);
	settle_for(1000);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
}

/* The legs are volumes. What they do for a trim is the same, or not: one of them has a snapshot, that
 * the other one lacks. A host may read either: they are made alike, and get no trim for an hour. */
static void
test_trims(void)
{
	static const struct {
		uint32_t	does[2];
		bool		differ;
	} t[] = {
		{ { 4, 4 }, false },
		{ { SPDK_BDEV_UNMAP_KEPT, SPDK_BDEV_UNMAP_KEPT }, false },
		{ { SPDK_BDEV_UNMAP_KEPT, 4 }, true },
		{ { 4, SPDK_BDEV_UNMAP_KEPT }, true },
		{ { 4, 2 }, true },
		{ { 0, 4 }, true },
		{ { SPDK_BDEV_UNMAP_UNKNOWN, SPDK_BDEV_UNMAP_UNKNOWN }, true },
	};
	uint32_t i, alone;

	for (i = 0; i < 2 * SPDK_COUNTOF(t); i++) {
		/* and without the map, a verify is to be asked for */
		alone = i / SPDK_COUNTOF(t);
		open_raid(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
		if (alone) {
			CU_ASSERT(set_delay(0) == 0);
			raid_close();
			SPDK_CU_ASSERT_FATAL(assemble(2, 2) == 0);
			raid_open();
		}
		CU_ASSERT(do_write(0, DATA, 0x22) == 0);
		time_goes_by(20);
		memcpy(g_unmap_does, t[i % SPDK_COUNTOF(t)].does, sizeof(t[0].does));
		do_trim(REGION + 2, 9);
		CU_ASSERT(trims_of(0) == 1 && trims_of(1) == 1);
		CU_ASSERT(g_raid->content_doubts == (alone && t[i % SPDK_COUNTOF(t)].differ));
		do_trim(REGION + 2, 9);
		CU_ASSERT(trims_of(0) == (t[i % SPDK_COUNTOF(t)].differ ? 1 : 2));
		CU_ASSERT(trims_of(1) == trims_of(0));
		time_goes_by(20);
		settle_for(100 * 1000);
		if (!alone) {
			CU_ASSERT(num_differ() == 0 && g_raid->wib->num_suspects == 0);
			CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r'}") == 0);
			CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0"));
		}
		if (t[i % SPDK_COUNTOF(t)].differ) {
			g_unmap_does[0] = g_unmap_does[1] = 4;
			spdk_delay_us(2400ull * SPDK_SEC_TO_USEC);
			do_trim(REGION + 2, 9);
			CU_ASSERT(trims_of(0) == 1);
			spdk_delay_us(1200ull * SPDK_SEC_TO_USEC);
			do_trim(REGION + 2, 9);
			CU_ASSERT(trims_of(0) == 2 && trims_of(1) == 2);
		}
		memset(g_unmap_does, 0, sizeof(g_unmap_does));
		CU_ASSERT(set_delay(40) == 0);
		raid_close();
		close_legs();
	}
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
	CU_ADD_TEST(suite, test_settled_for_the_next);
	CU_ADD_TEST(suite, test_settle_beside_writes);
	CU_ADD_TEST(suite, test_settle_keeps_the_suspects);
	CU_ADD_TEST(suite, test_settle_is_answered);
	CU_ADD_TEST(suite, test_period_goes_by_the_load);
	CU_ADD_TEST(suite, test_no_map);
	CU_ADD_TEST(suite, test_map_refused);
	CU_ADD_TEST(suite, test_miss_told_beside_a_map);
	CU_ADD_TEST(suite, test_join_as_a_map_is_written);
	CU_ADD_TEST(suite, test_delete_beside_a_map);
	CU_ADD_TEST(suite, test_no_room_for_the_map);
	CU_ADD_TEST(suite, test_no_room_and_a_failure);
	CU_ADD_TEST(suite, test_refused_map_keeps_the_last);
	CU_ADD_TEST(suite, test_members_that_joined);
	CU_ADD_TEST(suite, test_write_as_a_member_joins);
	CU_ADD_TEST(suite, test_joiner_refuses_the_map);
	CU_ADD_TEST(suite, test_miss_unrecorded);
	CU_ADD_TEST(suite, test_damaged_maps);
	CU_ADD_TEST(suite, test_member_comes_later);
	CU_ADD_TEST(suite, test_block_that_no_leg_gives);
	CU_ADD_TEST(suite, test_resync_without_room);
	CU_ADD_TEST(suite, test_resync_without_a_leg);
	CU_ADD_TEST(suite, test_seeded_with_suspects);
	CU_ADD_TEST(suite, test_seeds);
	CU_ADD_TEST(suite, test_many_resyncs);
	CU_ADD_TEST(suite, test_raid5f_lacks_a_member);
	CU_ADD_TEST(suite, test_failed_write_of_a_raid5f);
	CU_ADD_TEST(suite, test_raid5f_replaces_a_member);
	CU_ADD_TEST(suite, test_resync_as_the_members_flush);
	CU_ADD_TEST(suite, test_delta_of_a_member_that_leaves);
	CU_ADD_TEST(suite, test_verify_waits_for_the_resync);
	CU_ADD_TEST(suite, test_outside_a_view);
	CU_ADD_TEST(suite, test_joins_a_view);
	CU_ADD_TEST(suite, test_trims);
	CU_ADD_TEST(suite, test_grown);
	CU_ADD_TEST(suite, test_power_cut_raid1);
	CU_ADD_TEST(suite, test_power_cut_raid5f);
	CU_ADD_TEST(suite, test_power_cut_as_members_join);
	CU_ADD_TEST(suite, test_create_without_memory);
	/* the last: it counts what the others failed */
	CU_ADD_TEST(suite, test_every_site_failed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
