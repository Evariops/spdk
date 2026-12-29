/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* A raid1 in service, for the fault suites of the raid module: a host that remembers what it was
 * acknowledged, and what is asked of the raid after anything that failed (check_raid,
 * restart, bench_end). A scenario is an act of the module, under faults, and what goes with its
 * answer. */

#ifndef UT_RAID_SERVICE_H
#define UT_RAID_SERVICE_H

#include "ut_raid.h"

/* In blocks: a rebuild takes three windows, the last one short. */
#define WINDOW		16
#define DATA		(2 * WINDOW + 8)
#define DATA_OFFSET	(RAID_BDEV_MIN_DATA_OFFSET_SIZE / UT_BLOCKLEN)

#define LINEAGE		"11111111-1111-1111-1111-111111111111"
#define RAID_UUID	"22222222-2222-2222-2222-222222222222"

/* ── What the host wrote ───────────────────────────────────────────── */

/* What each block may hold, a bit for each byte that may fill it (0x00, 0x11 to 0xff): that of
 * the last write, and those that the writes that failed since may have left there. */
static uint16_t g_want[DATA];

#define FILL(c)		(1u << ((c) >> 4))

/* A write counts once it is flushed: a power cut may come at any time after. */
static int
host_io(enum spdk_bdev_io_type type, uint64_t lba, uint64_t n, uint8_t c)
{
	struct ut_host *h = &g_host;
	uint64_t i;
	int rc;

	if (type == SPDK_BDEV_IO_TYPE_WRITE) {
		ut_host_write_start(h, lba, n, c);
	} else {
		c = 0;
		h->outstanding++;
		h->last_status = -EINPROGRESS;
		if (type == SPDK_BDEV_IO_TYPE_UNMAP) {
			rc = spdk_bdev_unmap_blocks(h->desc, h->ch, lba, n, ut_host_done, h);
		} else {
			rc = spdk_bdev_write_zeroes_blocks(h->desc, h->ch, lba, n, ut_host_done, h);
		}
		SPDK_CU_ASSERT_FATAL(rc == 0);
	}
	settle_for(100 * 1000);
	SPDK_CU_ASSERT_FATAL(h->last_status != -EINPROGRESS);
	rc = h->last_status;
	if (rc == 0) {
		h->outstanding++;
		h->last_status = -EINPROGRESS;
		SPDK_CU_ASSERT_FATAL(spdk_bdev_flush_blocks(h->desc, h->ch, lba, n, ut_host_done,
				     h) == 0);
		settle_for(100 * 1000);
		SPDK_CU_ASSERT_FATAL(h->last_status != -EINPROGRESS);
		rc = h->last_status;
	}
	for (i = lba; i < lba + n; i++) {
		g_want[i] = (rc == 0 ? 0 : g_want[i]) | FILL(c);
	}
	return rc;
}

static int
host_write(uint64_t lba, uint64_t n, uint8_t c)
{
	return host_io(SPDK_BDEV_IO_TYPE_WRITE, lba, n, c);
}

/* These blocks hold what the host may read there. Nothing is told of those that are nowhere. */
static bool
as_wanted(const uint8_t *data, const char *where)
{
	uint64_t lba;

	for (lba = 0; lba < DATA; lba++, data += UT_BLOCKLEN) {
		if (memcmp(data, data + 1, UT_BLOCKLEN - 1) != 0 ||
		    !(g_want[lba] & FILL(data[0]))) {
			if (where != NULL) {
				printf("\n  block %" PRIu64 " of %s: %02x, wanted %04x\n", lba,
				       where, data[0], g_want[lba]);
			}
			return false;
		}
	}
	return true;
}

/* ── The raid ──────────────────────────────────────────────────────── */

static const uint8_t *
leg_data(const struct ut_disk *leg)
{
	return leg->data + DATA_OFFSET * UT_BLOCKLEN;
}

/* A leg that no raid holds. */
static bool
leg_is_free(const struct ut_disk *leg)
{
	return leg->channels == 0 && leg->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE;
}

static struct raid_base_bdev_info *
member(const struct ut_disk *leg)
{
	return raid_bdev_find_base_info_by_bdev((struct spdk_bdev *)&leg->bdev);
}

static bool
serves(const struct ut_disk *leg)
{
	const struct raid_base_bdev_info *base_info = member(leg);

	return base_info != NULL && base_info->raid_bdev == g_raid &&
	       raid_bdev_base_bdev_is_readable(base_info) && !base_info->is_failed;
}

static uint8_t
num_serving(void)
{
	uint8_t i, n = 0;

	for (i = 0; i < g_num_legs; i++) {
		n += serves(g_legs[i]) ? 1 : 0;
	}
	return n;
}

/* The raid "r" of the first num_legs legs, by RPC: in a view of its volume, or outside. */
static int
create(uint8_t num_legs, uint64_t epoch)
{
	char legs[128] = "", view[128] = "";
	uint8_t i;
	int rc;

	for (i = 0; i < num_legs; i++) {
		snprintf(legs + strlen(legs), sizeof(legs) - strlen(legs), "%s'%s'",
			 i > 0 ? "," : "", g_legs[i]->name);
	}
	if (epoch != 0) {
		snprintf(view, sizeof(view), ",'view_epoch':%" PRIu64 ",'lineage':'" LINEAGE "'",
			 epoch);
	}
	rc = rpc(rpc_bdev_raid_create, "{'name':'r','raid_level':'raid1','superblock':true,"
		 "'uuid':'" RAID_UUID "','incarnation':'ut','base_bdevs':[%s]%s}", legs, view);
	settle_for(100 * 1000);
	g_raid = raid_bdev_find_by_name("r");
	return rc;
}

/* A disk failed an I/O: the member it is may be out, though the act went well. */
static inline bool
disk_failed(void)
{
	return ut_fault_fired() && (g_ut_faults.mode == UT_FAULT_FROM_THEN_ON ||
				    strcmp(g_ut_faults.last->what, "I/O of a disk") == 0);
}

/* Its last member left: it goes once the host closes it. */
static bool
raid_is_down(void)
{
	return g_raid->state == SPDK_BDEV_RAID_STATE_OFFLINE;
}

/* The raid is as one that nothing happens to, and serves. */
static void
check_raid(void)
{
	const struct raid_bdev_superblock *sb;
	const uint8_t *first = NULL;
	uint64_t lba;
	uint8_t i;

	settle_for(100 * 1000);
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && raid_bdev_find_by_name("r") == g_raid);
	CU_ASSERT(g_raid->process == NULL && g_raid->sb_write == NULL);
	CU_ASSERT(!g_raid->verify_active && g_raid->num_repairs == 0);
	CU_ASSERT(g_raid->held_writes == NULL);
	/* what the control plane reads after anything */
	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'all'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_get_rebuild_outcomes, "%s", "") == 0);

	if (num_serving() == 0) {
		/* They all failed, which takes more than one fault. The raid went with the last
		 * one, or it says so of each write, until it is created again. */
		CU_ASSERT(g_ut_faults.mode == UT_FAULT_FROM_THEN_ON && ut_fault_fired());
		CU_ASSERT(raid_is_down() || host_write(0, 1, 0xee) != 0);
		return;
	}
	SPDK_CU_ASSERT_FATAL(!raid_is_down());

	/* a write is taken, at once, by all that serve, and the superblock knows of the others */
	for (lba = 0; lba < DATA; lba += DATA / 2) {
		CU_ASSERT(host_write(lba, 1, 0xee) == 0);
	}
	CU_ASSERT(g_raid->num_unrecorded_misses == 0);
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && as_wanted(g_host.buf, "the raid"));
	for (i = 0; i < g_num_legs; i++) {
		if (!serves(g_legs[i])) {
			continue;
		}
		CU_ASSERT(as_wanted(leg_data(g_legs[i]), g_legs[i]->name));
		if (first != NULL) {
			CU_ASSERT(memcmp(first, leg_data(g_legs[i]), DATA * UT_BLOCKLEN) == 0);
		}
		first = leg_data(g_legs[i]);
		sb = (const struct raid_bdev_superblock *)g_legs[i]->data;
		CU_ASSERT(memcmp(sb->signature, RAID_BDEV_SB_SIG, sizeof(sb->signature)) == 0);
		CU_ASSERT(raid_bdev_sb_check_crc((struct raid_bdev_superblock *)sb));
	}
}

/* The legs have metadata, apart from the data */
static bool g_separate_md;

static void
bench_open(uint8_t num_legs)
{
	struct spdk_raid_bdev_opts opts;
	uint8_t i;

	legs_setup(num_legs, DATA_OFFSET + DATA);
	for (i = 0; i < num_legs; i++) {
		/* what a disk acknowledged is lost without a flush */
		g_legs[i]->bdev.write_cache = 1;
		g_legs[i]->bdev.md_len = g_separate_md ? 8 : 0;
	}
	raid_bdev_get_opts(&opts);
	opts.process_window_size_kb = WINDOW * UT_BLOCKLEN / 1024;
	CU_ASSERT(raid_bdev_set_opts(&opts) == 0);
	for (i = 0; i < DATA; i++) {
		g_want[i] = FILL(0);
	}
}

/* A leg that does not serve comes back, as it is told to after a fault: out of its slot if it is
 * still in one, and then rebuilt. */
static void
rejoin(struct ut_disk *leg)
{
	if (serves(leg)) {
		return;
	}
	if (member(leg) != NULL) {
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'%s'}", leg->name) == 0);
		CU_ASSERT(member(leg) == NULL);
	}
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'%s'}",
		      leg->name) == 0);
	settle_for(100 * 1000);
	CU_ASSERT(serves(leg));
}

static void
raid_open(void)
{
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_ONLINE);
	host_open();
}

static void
raid_close(void)
{
	bool down = raid_is_down();

	ut_host_close(&g_host);
	settle();
	CU_ASSERT(raid_bdev_find_by_name("r") == (down ? NULL : g_raid));
	CU_ASSERT(down || raid_delete() == 0);
	g_raid = raid_bdev_find_by_name("r");
	CU_ASSERT(g_raid == NULL);
}

/* The raid of num_legs legs in the view 1 of its volume, which the host filled. */
static void
bench_open_raid(uint8_t num_legs)
{
	bench_open(num_legs);
	SPDK_CU_ASSERT_FATAL(create(num_legs, 1) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
}

/* The raid is gone and so is the power: it is created again from all the legs. */
static void
restart(uint64_t epoch)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		CU_ASSERT(leg_is_free(g_legs[i]));
		ut_disk_power_cut(g_legs[i]);
	}
	CU_ASSERT(create(g_num_legs, epoch) == 0);
	raid_open();
	CU_ASSERT(num_serving() > 0);
}

/* What the host was acknowledged is there, whatever the superblocks went through, and each leg
 * can serve again. */
static void
bench_end(void)
{
	uint8_t i;

	check_raid();
	for (i = 0; i < g_num_legs; i++) {
		rejoin(g_legs[i]);
	}
	CU_ASSERT(num_serving() == g_num_legs);
	check_raid();
	raid_close();
	for (i = 0; i < g_num_legs; i++) {
		CU_ASSERT(leg_is_free(g_legs[i]));
	}
	legs_teardown();
}

static void
bench_close(uint64_t epoch)
{
	check_raid();
	raid_close();
	restart(epoch);
	bench_end();
}

/* ── Scenarios ─────────────────────────────────────────────────────── */

struct scenario {
	uint8_t		num_legs;
	/* before the faults */
	void		(*prepare)(void);
	/* under them; what it was answered */
	int		(*act)(void);
	/* what goes with that answer, and the same act again */
	void		(*check)(int rc);
	bool		separate_md;
};

static const struct scenario *g_scenario;

static void
run_scenario(void)
{
	int rc;

	g_separate_md = g_scenario->separate_md;
	bench_open_raid(g_scenario->num_legs);
	g_separate_md = false;
	if (g_scenario->prepare != NULL) {
		g_scenario->prepare();
	}

	ut_faults_on();
	rc = g_scenario->act();
	ut_faults_off();
	settle_for(100 * 1000);

	CU_ASSERT(rc == 0 || ut_fault_fired());
	g_scenario->check(rc);
	bench_close(9);
}

/* Each act meets a fault at least: one that meets none would prove nothing. */
static inline void
run_scenarios(const struct scenario *scenarios, size_t num)
{
	size_t i;

	for (i = 0; i < num; i++) {
		g_scenario = &scenarios[i];
		CU_ASSERT(ut_each_fault(run_scenario) > 0);
	}
}

#define RUN(scenarios)	run_scenarios(scenarios, SPDK_COUNTOF(scenarios))

#endif /* UT_RAID_SERVICE_H */
