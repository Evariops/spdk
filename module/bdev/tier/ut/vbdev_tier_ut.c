/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

#include "bdev/ut/ut_ramdisk.h"

#include "bdev/tier/vbdev_tier.c"
#include "bdev/tier/vbdev_tier_sb.c"

/* Blocks of 4 KiB. A disk: 256 KiB of superblock, the metadata region on the two bands
 * that mirror it, then its share of the data region. */
#define SB		64
#define MD		32
#define CLUSTER		16
#define DISK_BLOCKS	(SB + MD + 10 * CLUSTER)
/* What a metadata band, and a plain one, add to the data region. */
#define MD_BAND		(10 * CLUSTER)
#define PLAIN_BAND	(12 * CLUSTER)
/* Where each band of a composite of four starts. */
#define BAND0		MD
#define BAND1		(BAND0 + MD_BAND)
#define BAND2		(BAND1 + MD_BAND)
#define BAND3		(BAND2 + PLAIN_BAND)
#define NUM_DISKS	4

static struct ut_disk *g_d[NUM_DISKS];
static struct ut_host g_host;
static const uint8_t g_whole_disk[TIER_PART_UUID_LEN];

static void
done_cb(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static struct vbdev_tier *
tc(void)
{
	return vbdev_tier_get_by_name("tc");
}

static enum tier_band_state
band_state(uint32_t id)
{
	struct tier_band *b = vbdev_tier_band_by_id(tc(), id);

	SPDK_CU_ASSERT_FATAL(b != NULL);
	return tier_band_state(b);
}

/* The superblock that wins on a disk, as it lies there. */
static const struct tier_superblock *
disk_sb(int i)
{
	return tier_sb_select(g_d[i]->data, TIER_SB_RESERVE_BYTES);
}

/* The one that wins over the disks of a mask, as the control plane picks it. */
static const struct tier_superblock *
best_sb(uint32_t disks)
{
	const struct tier_superblock *sb, *best = NULL;
	int i;

	for (i = 0; i < NUM_DISKS; i++) {
		sb = (disks & (1u << i)) ? disk_sb(i) : NULL;
		if (sb != NULL && (best == NULL || sb->seq > best->seq)) {
			best = sb;
		}
	}
	return best;
}

static const struct tier_sb_band *
sb_band(const struct tier_superblock *sb, uint32_t id)
{
	uint32_t i;

	for (i = 0; sb != NULL && i < sb->num_bands; i++) {
		if (sb->bands[i].band_id == id) {
			return &sb->bands[i];
		}
	}
	return NULL;
}

static int
tier_register(void)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_register(tc(), done_cb, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static int
tier_delete(void)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_delete(tc(), done_cb, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static int
add_band(int disk)
{
	char wwn[8];

	snprintf(wwn, sizeof(wwn), "w%d", disk);
	return vbdev_tier_add_band(tc(), g_d[disk]->name, TIER_PREMIUM, wwn, NULL, g_whole_disk,
				   0, 0, NULL);
}

static void
tier_disks(void)
{
	char name[8];
	int i;

	ut_setup();
	for (i = 0; i < NUM_DISKS; i++) {
		snprintf(name, sizeof(name), "d%d", i);
		g_d[i] = ut_disk_create(name, DISK_BLOCKS);
	}
}

/* A new composite over the first disks. */
static void
tier_setup(int num_bands)
{
	int i;

	tier_disks();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	for (i = 0; i < num_bands; i++) {
		SPDK_CU_ASSERT_FATAL(add_band(i) == 0);
	}
	SPDK_CU_ASSERT_FATAL(tier_register() == 0);
	ut_host_open(&g_host, "tc", true);
}

static void
tier_teardown(void)
{
	int i;

	if (g_host.desc != NULL) {
		ut_host_close(&g_host);
		memset(&g_host, 0, sizeof(g_host));
	}
	if (tc() != NULL) {
		CU_ASSERT(tier_delete() == 0);
	}
	poll_threads();
	CU_ASSERT(TAILQ_EMPTY(&g_tier_nodes));
	for (i = 0; i < NUM_DISKS; i++) {
		ut_disk_free(g_d[i]);
		g_d[i] = NULL;
	}
	ut_teardown();
}

/* The target goes. With power_cut, so does what the disks had not flushed. */
static void
tier_stop(bool power_cut)
{
	int i;

	ut_host_close(&g_host);
	memset(&g_host, 0, sizeof(g_host));
	CU_ASSERT(tier_delete() == 0);
	for (i = 0; power_cut && i < NUM_DISKS; i++) {
		ut_disk_power_cut(g_d[i]);
	}
}

static uint64_t
own_seq(uint32_t disks, uint32_t band)
{
	const struct tier_superblock *sb = (disks & (1u << band)) ? disk_sb(band) : NULL;

	return sb != NULL ? sb->seq : 0;
}

/* Rebuilds the composite from the superblocks of the disks of a mask, by the assembly
 * rules of docs/RPC-CONTRACT.md: the highest generation gives the bands, and of two
 * metadata legs of different generations the older is assembled degraded. Those of
 * `active` are declared ACTIVE whatever the superblocks say. */
static int
tier_assemble_as(uint32_t disks, uint32_t active)
{
	const struct tier_superblock *top = best_sb(disks);
	const struct tier_sb_band *e;
	enum tier_band_state state;
	uint32_t i;
	int disk, rc;
	bool is_md;

	SPDK_CU_ASSERT_FATAL(top != NULL);
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", top->md_num_blocks, top->cluster_blocks) != NULL);
	for (i = 0; i < top->num_bands; i++) {
		e = &top->bands[i];
		disk = e->wwn[1] - '0';
		if (!(disks & (1u << disk))) {
			continue;
		}
		is_md = e->band_id == top->md_mirror_a || e->band_id == top->md_mirror_b;
		state = e->state;
		if (is_md && own_seq(disks, disk) < own_seq(disks, 1 - disk)) {
			state = TIER_BAND_DEGRADED;
		}
		if (active & (1u << disk)) {
			state = TIER_BAND_ACTIVE;
		}
		rc = vbdev_tier_assemble_band(tc(), g_d[disk]->name, e->band_id, e->tier, e->wwn,
					      e->serial, e->part_uuid, e->part_start_lba,
					      e->part_size_blocks, e->lba_start, e->num_blocks,
					      state, is_md);
		if (rc != 0) {
			return rc;
		}
	}
	return tier_register();
}

static int
tier_assemble(uint32_t disks)
{
	return tier_assemble_as(disks, 0);
}

static int
resync_md(uint32_t band)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_resync_md(tc(), band, done_cb, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static int
retire(uint32_t band)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_retire_band(tc(), band, done_cb, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static int
host_mgmt(int (*op)(struct spdk_bdev_desc *, struct spdk_io_channel *, uint64_t, uint64_t,
		    spdk_bdev_io_completion_cb, void *), uint64_t lba, uint64_t num)
{
	g_host.outstanding++;
	g_host.last_status = -EINPROGRESS;
	SPDK_CU_ASSERT_FATAL(op(g_host.desc, g_host.ch, lba, num, ut_host_done, &g_host) == 0);
	poll_threads();
	return g_host.last_status;
}

/* Host reads of a range give c. */
static bool
host_reads(uint64_t lba, uint64_t num, uint8_t c)
{
	uint64_t i;

	if (ut_host_read(&g_host, lba, num) != 0) {
		return false;
	}
	for (i = 0; i < num * UT_BLOCKLEN; i++) {
		if (g_host.buf[i] != c) {
			return false;
		}
	}
	return true;
}

/* ── Being short of bdev_ios ───────────────────────────────────────── */

/* Takes every bdev_io of the thread, on a disk of its own that answers nothing, and gives
 * them back one at a time. */
struct hog {
	struct ut_disk			*disk;
	struct ut_host			host;
	struct spdk_bdev_io_wait_entry	wait;
	bool				waiting;
};

static bool
hog_take(struct hog *h)
{
	if (spdk_bdev_read_blocks(h->host.desc, h->host.ch, h->host.buf, 0, 1, ut_host_done,
				  &h->host) != 0) {
		return false;
	}
	h->host.outstanding++;
	return true;
}

static void
hog_start(struct hog *h)
{
	memset(h, 0, sizeof(*h));
	h->disk = ut_disk_create("hog", 8);
	h->disk->hold = true;
	ut_host_open(&h->host, "hog", false);
	ut_nomem(true);
	while (hog_take(h)) {}
}

static void
hog_take_next(void *arg)
{
	struct hog *h = arg;

	h->waiting = false;
	CU_ASSERT(hog_take(h));
}

/* Gives a bdev_io back to whoever waits, and takes it again right after its first use. */
static void
hog_step(struct hog *h)
{
	if (!h->waiting) {
		h->waiting = true;
		h->wait = (struct spdk_bdev_io_wait_entry) {
			.bdev = &h->disk->bdev, .cb_fn = hog_take_next, .cb_arg = h
		};
		CU_ASSERT(spdk_bdev_queue_io_wait(h->wait.bdev, h->host.ch, &h->wait) == 0);
	}
	ut_disk_release(h->disk, 1);
	poll_threads();
}

static void
hog_stop(struct hog *h)
{
	ut_nomem(false);
	h->disk->hold = false;
	ut_disk_release(h->disk, 0);
	poll_threads();
	ut_disk_release(h->disk, 0);
	poll_threads();
	CU_ASSERT(!h->waiting);
	ut_host_close(&h->host);
	ut_disk_free(h->disk);
}

/* ── Layout and routing ────────────────────────────────────────────── */

static void
test_layout(void)
{
	const struct tier_superblock *sb;
	int i;

	tier_setup(4);
	CU_ASSERT(spdk_bdev_get_num_blocks(&tc()->bdev) == BAND3 + PLAIN_BAND);

	/* metadata: on both mirrors, nowhere else */
	CU_ASSERT(ut_host_write(&g_host, 3, 5, 'm') == 0);
	CU_ASSERT(ut_holds(g_d[0], SB + 3, 5, 'm') && ut_holds(g_d[1], SB + 3, 5, 'm'));
	CU_ASSERT(g_d[2]->written_blocks == g_d[3]->written_blocks);
	/* data: on the band that owns the address */
	CU_ASSERT(ut_host_write(&g_host, BAND0, 1, 'a') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND1 - 1, 1, 'b') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND1, 1, 'c') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'd') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND3 + PLAIN_BAND - 1, 1, 'e') == 0);
	CU_ASSERT(ut_holds(g_d[0], SB + MD, 1, 'a'));
	CU_ASSERT(ut_holds(g_d[0], DISK_BLOCKS - 1, 1, 'b'));
	CU_ASSERT(ut_holds(g_d[1], SB + MD, 1, 'c'));
	CU_ASSERT(ut_holds(g_d[2], SB, 1, 'd'));
	CU_ASSERT(ut_holds(g_d[3], DISK_BLOCKS - 1, 1, 'e'));
	CU_ASSERT(host_reads(3, 5, 'm') && host_reads(BAND1 - 1, 1, 'b') && host_reads(BAND2, 1, 'd'));
	/* a cluster never straddles two bands: an I/O that does is a bug above */
	CU_ASSERT(ut_host_write(&g_host, BAND1 - 1, 2, 'x') == -EIO);

	/* and every disk describes the whole */
	for (i = 0; i < 4; i++) {
		sb = disk_sb(i);
		SPDK_CU_ASSERT_FATAL(sb != NULL);
		CU_ASSERT(sb->num_bands == 4 && sb->this_band_id == (uint32_t)i);
		CU_ASSERT(sb->md_mirror_a == 0 && sb->md_mirror_b == 1);
		CU_ASSERT(sb_band(sb, 2)->lba_start == BAND2);
		CU_ASSERT(sb_band(sb, 2)->num_blocks == PLAIN_BAND);
	}
	tier_teardown();
}

/* An unmap, a write-zeroes and a flush over any range reach every band it covers, and
 * both mirrors of the metadata. */
static void
test_mgmt_ranges(void)
{
	uint64_t end = BAND3 + PLAIN_BAND;
	uint64_t flushes[4];
	int i;

	tier_setup(4);
	for (i = 0; i < 4; i++) {
		ut_fill(g_d[i], SB, DISK_BLOCKS - SB, 'x');
		flushes[i] = g_d[i]->count[SPDK_BDEV_IO_TYPE_FLUSH];
	}
	/* the end of the metadata, the band after it, the start of the next */
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, MD - 2, 2 + MD_BAND + 1) == 0);
	CU_ASSERT(ut_holds(g_d[0], SB + MD - 2, DISK_BLOCKS - SB - MD + 2, 0));
	CU_ASSERT(ut_holds(g_d[0], SB, MD - 2, 'x'));
	CU_ASSERT(ut_holds(g_d[1], SB + MD - 2, 3, 0));
	CU_ASSERT(ut_holds(g_d[1], SB, MD - 2, 'x'));
	CU_ASSERT(ut_holds(g_d[1], SB + MD + 1, MD_BAND - 1, 'x'));
	CU_ASSERT(ut_holds(g_d[2], SB, PLAIN_BAND, 'x'));

	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, 0, end) == 0);
	for (i = 0; i < 4; i++) {
		CU_ASSERT(g_d[i]->count[SPDK_BDEV_IO_TYPE_FLUSH] > flushes[i]);
	}
	CU_ASSERT(host_mgmt(spdk_bdev_write_zeroes_blocks, 0, end) == 0);
	for (i = 0; i < 4; i++) {
		CU_ASSERT(ut_holds(g_d[i], SB, DISK_BLOCKS - SB, 0));
	}

	/* a retired band is a hole to skip, a failed one fails what changes its range and
	 * lets a flush through: its range is unreachable already */
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, 0, end) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, BAND2, PLAIN_BAND) == 0);
	ut_disk_unplug(g_d[3]);
	CU_ASSERT(band_state(3) == TIER_BAND_DEGRADED);
	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, 0, end) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, 0, end) == -EIO);
	ut_disk_plug(g_d[3]);
	tier_teardown();
}

/* A failed disk takes its own range down and no other. */
static void
test_failure_isolation(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'a') == 0);
	ut_disk_unplug(g_d[2]);
	CU_ASSERT(band_state(2) == TIER_BAND_DEGRADED);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'b') == -EIO);
	CU_ASSERT(ut_host_read(&g_host, BAND2, 1) == -EIO);
	CU_ASSERT(ut_host_write(&g_host, BAND0, 1, 'b') == 0);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'b') == 0);
	CU_ASSERT(sb_band(best_sb(0x3), 2)->state == TIER_BAND_DEGRADED);
	ut_disk_plug(g_d[2]);
	tier_teardown();
}

/* ── Mirrored metadata ─────────────────────────────────────────────── */

/* A read error on a mirror is served by the other. */
static void
test_md_read_failover(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, 4, 'm') == 0);
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(host_reads(0, 4, 'm'));
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(ut_host_read(&g_host, 0, 4) == -EIO);
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	CU_ASSERT(host_reads(0, 4, 'm'));
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	tier_teardown();
}

/* A write that fails on one mirror degrades it, durably, and the other serves; a resync
 * brings it back. */
static void
test_md_leg_failure_and_resync(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, 4, '1') == 0);
	CU_ASSERT(resync_md(2) == -EINVAL);

	g_d[0]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 4, '2') == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED);
	CU_ASSERT(sb_band(best_sb(0x7), 0)->state == TIER_BAND_DEGRADED);
	CU_ASSERT(host_reads(0, 4, '2'));
	CU_ASSERT(ut_host_write(&g_host, 8, 1, '3') == 0);
	CU_ASSERT(!ut_holds(g_d[0], SB + 8, 1, '3'));

	CU_ASSERT(resync_md(0) == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_ACTIVE);
	CU_ASSERT(sb_band(best_sb(0x7), 0)->state == TIER_BAND_ACTIVE);
	CU_ASSERT(memcmp(g_d[0]->data + SB * UT_BLOCKLEN, g_d[1]->data + SB * UT_BLOCKLEN,
			 MD * UT_BLOCKLEN) == 0);
	CU_ASSERT(ut_host_write(&g_host, 9, 1, '4') == 0);
	CU_ASSERT(ut_holds(g_d[0], SB + 9, 1, '4') && ut_holds(g_d[1], SB + 9, 1, '4'));
	tier_teardown();
}

/* Host writes during a resync wait for it, then reach both mirrors. */
static void
test_md_resync_under_writes(void)
{
	int rc = -EINPROGRESS;

	tier_setup(3);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 4, '1') == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);

	g_d[1]->hold = true;
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
	poll_threads();
	CU_ASSERT(g_d[1]->held == 1);
	ut_host_write_start(&g_host, 0, 1, '2');
	poll_threads();
	CU_ASSERT(g_host.outstanding == 1);
	/* metadata only: the data region is not held */
	g_d[1]->hold = false;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(rc == 0);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(ut_holds(g_d[0], SB, 1, '2') && ut_holds(g_d[1], SB, 1, '2'));
	CU_ASSERT(ut_holds(g_d[1], SB + 1, 3, '1'));
	tier_teardown();
}

/* The bdev layer short of bdev_ios fails nothing: no mirror is degraded for it, no write
 * is refused, and an operation over many bands goes on where it stopped. */
static void
test_no_bdev_io(void)
{
	struct ut_host other;
	int i, taken;

	tier_setup(4);
	ut_host_open(&other, "tc", true);
	/* leave less than one operation needs, down to nothing */
	for (taken = UT_IO_CACHE - 2; taken >= UT_IO_CACHE - 5; taken--) {
		for (i = 0; i < 4; i++) {
			ut_fill(g_d[i], SB, DISK_BLOCKS - SB, 'x');
		}
		ut_nomem(true);
		/* reads of a data band: two bdev_ios each, the composite's and the band's */
		g_d[3]->hold = true;
		for (i = 0; i < taken / 2; i++) {
			other.outstanding++;
			SPDK_CU_ASSERT_FATAL(spdk_bdev_read_blocks(other.desc, other.ch, other.buf,
					     BAND3, 1, ut_host_done, &other) == 0);
		}
		if (taken % 2) {
			/* and an odd one out */
			other.outstanding++;
			SPDK_CU_ASSERT_FATAL(spdk_bdev_flush_blocks(other.desc, other.ch, BAND3, 1,
					     ut_host_done, &other) == 0);
		}
		ut_host_write_start(&g_host, 0, 1, 'w');
		poll_threads();
		g_d[3]->hold = false;
		ut_disk_release(g_d[3], 0);
		poll_threads();
		CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
		CU_ASSERT(ut_holds(g_d[0], SB, 1, 'w') && ut_holds(g_d[1], SB, 1, 'w'));

		g_d[3]->hold = true;
		for (i = 0; i < taken / 2; i++) {
			other.outstanding++;
			SPDK_CU_ASSERT_FATAL(spdk_bdev_read_blocks(other.desc, other.ch, other.buf,
					     BAND3, 1, ut_host_done, &other) == 0);
		}
		g_host.outstanding++;
		g_host.last_status = -EINPROGRESS;
		SPDK_CU_ASSERT_FATAL(spdk_bdev_write_zeroes_blocks(g_host.desc, g_host.ch, 0,
				     BAND3 + PLAIN_BAND, ut_host_done, &g_host) == 0);
		poll_threads();
		g_d[3]->hold = false;
		ut_disk_release(g_d[3], 0);
		poll_threads();
		CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
		for (i = 0; i < 4; i++) {
			CU_ASSERT(ut_holds(g_d[i], SB, DISK_BLOCKS - SB, 0));
		}
		CU_ASSERT(band_state(0) == TIER_BAND_ACTIVE && band_state(1) == TIER_BAND_ACTIVE);
		ut_nomem(false);
	}
	CU_ASSERT(other.outstanding == 0 && other.last_status == 0);
	ut_host_close(&other);
	tier_teardown();
}

/* A write that fails on both mirrors fails, and leaves one of them serving: with both
 * degraded, nothing would be left to resync from. */
static void
test_md_last_leg_stays(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, 4, '1') == 0);
	g_d[0]->fail_next_writes = 1;
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '2') == -EIO);
	CU_ASSERT((band_state(0) == TIER_BAND_ACTIVE) != (band_state(1) == TIER_BAND_ACTIVE));
	CU_ASSERT(host_reads(1, 3, '1'));
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '3') == 0);
	CU_ASSERT(resync_md(band_state(0) == TIER_BAND_ACTIVE ? 1 : 0) == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_ACTIVE && band_state(1) == TIER_BAND_ACTIVE);
	/* and the one left keeps serving through further errors */
	g_d[0]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '4') == 0);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '5') == -EIO);
	CU_ASSERT(band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(host_reads(1, 3, '1'));
	tier_teardown();
}

/* A mirror that fails its part of an operation over the metadata and the data costs the
 * mirror, not the operation: a whole-device flush is one. */
static void
test_md_leg_failure_in_wide_flush(void)
{
	tier_setup(3);
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_UNMAP] = true;
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, 0, BAND0 + CLUSTER) == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	/* a data band's part has no mirror */
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, 0, BAND2) == -EIO);
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_UNMAP] = false;
	tier_teardown();
}

/* The flushes that one of the composite makes on each disk, a digit for each. */
static uint32_t
flush_reaches(void)
{
	uint64_t before[4];
	uint32_t reached = 0;
	int i;

	for (i = 0; i < 4; i++) {
		before[i] = g_d[i]->count[SPDK_BDEV_IO_TYPE_FLUSH];
	}
	ut_host_flush(&g_host, 0, spdk_bdev_get_num_blocks(&tc()->bdev));
	for (i = 0; i < 4; i++) {
		reached = reached * 10 + g_d[i]->count[SPDK_BDEV_IO_TYPE_FLUSH] - before[i];
	}
	return reached;
}

/* A flush goes to the disks written since the last one that succeeded, and only to them. */
static void
test_flush_where_written(void)
{
	uint64_t end = BAND3 + PLAIN_BAND;
	struct ut_host other;

	tier_setup(4);
	ut_host_open(&other, "tc", true);
	/* the disks of the metadata have two ranges to flush */
	CU_ASSERT(flush_reaches() == 2211 && g_host.last_status == 0);
	CU_ASSERT(flush_reaches() == 0 && g_host.last_status == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'a') == 0);
	CU_ASSERT(flush_reaches() == 10);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, BAND3, 1) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_write_zeroes_blocks, BAND1, 1) == 0);
	CU_ASSERT(flush_reaches() == 101);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'm') == 0);
	CU_ASSERT(flush_reaches() == 1100);
	CU_ASSERT(flush_reaches() == 0);

	/* it failed, or was that of a part of the disk: the writes are still to be flushed */
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'b') == 0);
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	CU_ASSERT(flush_reaches() == 10 && g_host.last_status == -EIO);
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, BAND2, 1) == 0);
	CU_ASSERT(flush_reaches() == 10 && g_host.last_status == 0);

	/* one under way: another waits for the disk too, and it does not cover what ends meanwhile */
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'c') == 0);
	g_d[2]->hold = true;
	other.outstanding++;
	CU_ASSERT(spdk_bdev_flush_blocks(other.desc, other.ch, 0, end, ut_host_done, &other) == 0);
	CU_ASSERT(flush_reaches() == 10 && g_host.last_status == -EINPROGRESS);
	g_d[2]->hold = false;
	ut_disk_release(g_d[2], 1);
	poll_threads();
	CU_ASSERT(other.outstanding == 0 && other.last_status == 0 && g_host.outstanding == 1);
	CU_ASSERT(ut_host_write(&other, BAND2 + 1, 1, 'd') == 0);
	ut_disk_release(g_d[2], 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(flush_reaches() == 10);
	CU_ASSERT(flush_reaches() == 0);

	ut_host_close(&other);
	tier_stop(true);
	CU_ASSERT(ut_holds(g_d[2], SB, 1, 'c') && ut_holds(g_d[2], SB + 1, 1, 'd'));
	tier_teardown();
}

/* A mirror taken down after it took a write, by another write that failed on it, does not
 * serve that write: it is not acknowledged when the mirror that serves refused it. */
static void
test_md_write_only_the_down_leg_took(void)
{
	struct ut_host other;

	tier_setup(3);
	ut_host_open(&other, "tc", true);
	CU_ASSERT(ut_host_write(&g_host, 0, 2, '1') == 0);

	g_d[0]->hold = true;
	g_d[1]->hold = true;
	ut_host_write_start(&g_host, 0, 1, 'x');
	ut_host_write_start(&other, 1, 1, '2');
	poll_threads();
	CU_ASSERT(g_d[0]->held == 2 && g_d[1]->held == 2);
	g_d[0]->fail_next_writes = 1;
	ut_disk_release(g_d[0], 1);
	poll_threads();
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED);
	ut_disk_release(g_d[0], 0);
	ut_disk_release(g_d[1], 1);
	poll_threads();
	g_d[1]->fail_next_writes = 1;
	ut_disk_release(g_d[1], 1);
	g_d[0]->hold = false;
	g_d[1]->hold = false;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(host_reads(0, 1, 'x'));
	CU_ASSERT(other.outstanding == 0 && other.last_status == -EIO);
	CU_ASSERT(host_reads(1, 1, '1'));
	ut_host_close(&other);
	tier_teardown();
}

/* A second resync is refused while one runs. */
static void
test_md_resync_one_at_a_time(void)
{
	int rc = -EINPROGRESS, second = -EINPROGRESS;

	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '2') == 0);
	g_d[1]->hold = true;
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
	poll_threads();
	CU_ASSERT(g_d[1]->held == 1);
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &second) == -EBUSY);
	g_d[1]->hold = false;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(rc == 0 && second == -EINPROGRESS);
	CU_ASSERT(band_state(1) == TIER_BAND_ACTIVE);
	/* over, it leaves the way free */
	CU_ASSERT(resync_md(1) == 0);
	tier_teardown();
}

/* A resync short of bdev_ios at each of its steps goes on when there are some. */
static void
test_md_resync_no_bdev_io(void)
{
	int i, rc = -EINPROGRESS;
	struct hog hog;

	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '2') == 0);
	hog_start(&hog);
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
	poll_threads();
	for (i = 0; i < 40 && rc == -EINPROGRESS; i++) {
		hog_step(&hog);
	}
	CU_ASSERT(i > 3);
	hog_stop(&hog);
	CU_ASSERT(rc == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(ut_holds(g_d[1], SB, 1, '2') && ut_holds(g_d[1], SB + 1, MD - 1, '1'));
	tier_teardown();
}

/* A reset reaches every disk even when it runs short of bdev_ios on its way. */
static void
test_reset(void)
{
	struct hog hog;
	int i;

	tier_setup(4);
	g_host.outstanding++;
	CU_ASSERT(spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host) == 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	for (i = 0; i < 4; i++) {
		CU_ASSERT(g_d[i]->count[SPDK_BDEV_IO_TYPE_RESET] == 1);
	}

	/* one for the composite's reset, and one for the disks, in turn */
	hog_start(&hog);
	ut_disk_release(hog.disk, 2);
	g_host.outstanding++;
	g_host.last_status = -EINPROGRESS;
	CU_ASSERT(spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host) == 0);
	poll_threads();
	hog_stop(&hog);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	for (i = 0; i < 4; i++) {
		CU_ASSERT(g_d[i]->count[SPDK_BDEV_IO_TYPE_RESET] == 2);
	}

	/* a disk that does not reset fails it; one that is gone is not asked */
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_RESET] = true;
	g_host.outstanding++;
	CU_ASSERT(spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host) == 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == -EIO);
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_RESET] = false;
	ut_disk_unplug(g_d[2]);
	g_host.outstanding++;
	CU_ASSERT(spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host) == 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	ut_disk_plug(g_d[2]);
	tier_teardown();
}

/* Every mirror that serves holds c. */
static bool
md_legs_hold(uint64_t lba, uint64_t num, uint8_t c)
{
	return (band_state(0) != TIER_BAND_ACTIVE || ut_holds(g_d[0], SB + lba, num, c)) &&
	       (band_state(1) != TIER_BAND_ACTIVE || ut_holds(g_d[1], SB + lba, num, c));
}

/* A metadata write that only one mirror took is acknowledged once the superblock says so:
 * before that, a restart takes the stale mirror for a good one. */
static void
test_md_ack_waits_for_the_degrade(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '1') == 0);

	g_d[1]->hold = true;
	ut_host_write_start(&g_host, 0, 1, '2');
	poll_threads();
	CU_ASSERT(g_d[1]->held == 1);
	g_d[0]->hold = true;
	g_d[2]->hold = true;
	g_d[1]->fail_next_writes = 1;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	CU_ASSERT(g_d[0]->held == 1 && g_d[2]->held == 1);
	CU_ASSERT(g_host.outstanding == 1);
	/* written, not flushed yet */
	ut_disk_release(g_d[0], 0);
	ut_disk_release(g_d[2], 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 1);
	g_d[0]->hold = false;
	g_d[1]->hold = false;
	g_d[2]->hold = false;
	ut_disk_release(g_d[0], 0);
	ut_disk_release(g_d[2], 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(sb_band(best_sb(0x7), 1)->state == TIER_BAND_DEGRADED);
	CU_ASSERT(resync_md(1) == 0);

	/* the superblock cannot be written: the write fails, and so do those that follow,
	 * until it can */
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '3') == -EIO);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '4') == -EIO);
	/* the data does not depend on it */
	CU_ASSERT(ut_host_write(&g_host, BAND0, 1, 'a') == 0);
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '5') == 0);
	CU_ASSERT(sb_band(best_sb(0x7), 1)->state == TIER_BAND_DEGRADED);

	/* a mirror unplugged is a mirror degraded */
	CU_ASSERT(resync_md(1) == 0);
	g_d[0]->hold = true;
	g_d[2]->hold = true;
	spdk_bdev_unregister(&g_d[1]->bdev, NULL, NULL);
	poll_threads();
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	ut_host_write_start(&g_host, 0, 1, '6');
	g_d[0]->hold = false;
	poll_threads();
	CU_ASSERT(g_host.outstanding == 1);
	ut_disk_release(g_d[0], 0);
	g_d[2]->hold = false;
	ut_disk_release(g_d[2], 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	spdk_io_device_unregister(g_d[1], NULL);
	poll_threads();
	ut_disk_plug(g_d[1]);
	tier_teardown();
}

/* A resync whose superblock is not durable has still copied the metadata, and its record
 * may have reached a disk: a restart may serve from the mirror, which therefore keeps
 * getting every write. */
static void
test_md_resync_not_durable(void)
{
	int rc = -EINPROGRESS;

	tier_setup(3);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);

	g_d[1]->hold = true;
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
	poll_threads();
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(g_d[1]->held == 1);	/* the flush of the copy */
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_d[1]->hold = false;
	ut_disk_release(g_d[1], 0);
	poll_threads();
	CU_ASSERT(rc == -EIO);
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '2') == 0);
	CU_ASSERT(md_legs_hold(0, MD, '2'));

	/* the process dies, the disks do not */
	tier_stop(false);
	CU_ASSERT(tier_assemble(0x7) == 0);
	CU_ASSERT(md_legs_hold(0, MD, '2'));
	/* the retry has only the record left to write */
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(resync_md(1) == 0);
	CU_ASSERT(resync_md(1) == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(sb_band(best_sb(0x7), 1)->state == TIER_BAND_ACTIVE);
	tier_teardown();
}

/* The mirror unplugged at the end of its own resync does not come out of it serving. */
static void
test_md_resync_of_an_unplugged_leg(void)
{
	int rc = -EINPROGRESS, i, step;

	for (step = 0; step < 3; step++) {
		tier_setup(3);
		g_d[1]->fail_next_writes = 1;
		CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
		g_d[1]->hold = true;
		rc = -EINPROGRESS;
		CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
		poll_threads();
		/* 0: in the copy; 1: in its flush; 2: in the superblock */
		for (i = 0; i < step; i++) {
			ut_disk_release(g_d[1], 0);
			poll_threads();
		}
		CU_ASSERT(g_d[1]->held == 1);
		spdk_bdev_unregister(&g_d[1]->bdev, NULL, NULL);
		poll_threads();
		g_d[1]->hold = false;
		ut_disk_release(g_d[1], 0);
		poll_threads();
		CU_ASSERT(rc == -ENODEV);
		CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
		CU_ASSERT(ut_host_write(&g_host, 0, MD, '2') == 0);
		CU_ASSERT(host_reads(0, MD, '2'));
		CU_ASSERT(sb_band(best_sb(0x7), 1)->state == TIER_BAND_DEGRADED);
		spdk_io_device_unregister(g_d[1], NULL);
		poll_threads();
		ut_disk_plug(g_d[1]);
		tier_teardown();
	}
}

/* The last good mirror unplugged takes the metadata down, and is still the one that holds
 * it: the superblock does not call it stale. */
static void
test_md_last_leg_unplugged(void)
{
	tier_setup(3);
	g_d[0]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED);
	ut_disk_unplug(g_d[1]);
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '2') == -EIO);
	CU_ASSERT(resync_md(0) == -EIO);
	CU_ASSERT(sb_band(best_sb(0x4), 0)->state == TIER_BAND_DEGRADED);
	CU_ASSERT(sb_band(best_sb(0x4), 1)->state == TIER_BAND_ACTIVE);

	tier_stop(false);
	ut_disk_plug(g_d[1]);
	CU_ASSERT(tier_assemble(0x7) == 0);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED && band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(host_reads(0, MD, '1'));
	CU_ASSERT(resync_md(0) == 0);
	tier_teardown();
}

/* ── Bands coming and going ────────────────────────────────────────── */

static void
test_retire(void)
{
	const struct tier_superblock *sb;
	int rc = -EINPROGRESS;

	tier_setup(4);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'a') == 0);
	/* the metadata would lose a mirror */
	CU_ASSERT(retire(0) == -EBUSY);
	CU_ASSERT(retire(9) == -ENODEV);
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND2, 1, 'b') == -EIO);
	/* the disk is free, and unplugging it changes nothing */
	CU_ASSERT(g_d[2]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
	CU_ASSERT(retire(2) == 0);
	/* and the slot stays, a hole */
	CU_ASSERT(band_state(2) == TIER_BAND_RETIRED);
	sb = best_sb(0xb);
	CU_ASSERT(sb->num_bands == 4 && sb_band(sb, 2)->state == TIER_BAND_RETIRED);
	CU_ASSERT(host_reads(BAND3, 1, 0));

	/* unplugged before its retirement has let go of it */
	g_d[0]->hold = true;
	CU_ASSERT(vbdev_tier_retire_band(tc(), 3, done_cb, &rc) == 0);
	poll_threads();
	ut_disk_unplug(g_d[3]);
	CU_ASSERT(band_state(3) == TIER_BAND_RETIRED);
	g_d[0]->hold = false;
	ut_disk_release(g_d[0], 0);
	poll_threads();
	CU_ASSERT(rc == 0);
	CU_ASSERT(sb_band(best_sb(0x7), 3)->state == TIER_BAND_RETIRED);
	ut_disk_plug(g_d[3]);

	tier_stop(true);
	CU_ASSERT(tier_assemble(0xf) == 0);
	CU_ASSERT(band_state(2) == TIER_BAND_RETIRED && band_state(3) == TIER_BAND_RETIRED);
	CU_ASSERT(spdk_bdev_get_num_blocks(&tc()->bdev) == BAND3 + PLAIN_BAND);
	tier_teardown();
}

/* What a restart must give back: the same bytes at the same addresses, and a generation
 * that keeps growing. */
static void
test_reassembly(void)
{
	uint64_t seq;
	int i;

	tier_setup(4);
	CU_ASSERT(ut_host_write(&g_host, 1, 1, 'm') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND1 + 3, 1, 'a') == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND3 + 7, 1, 'b') == 0);
	CU_ASSERT(ut_host_flush(&g_host, 0, spdk_bdev_get_num_blocks(&tc()->bdev)) == 0);
	for (i = 0; i < 3; i++) {
		seq = best_sb(0xf)->seq;
		tier_stop(true);
		CU_ASSERT(tier_assemble(0xf) == 0);
		CU_ASSERT(best_sb(0xf)->seq > seq);
		ut_host_open(&g_host, "tc", true);
		CU_ASSERT(host_reads(1, 1, 'm') && host_reads(BAND1 + 3, 1, 'a') &&
			  host_reads(BAND3 + 7, 1, 'b'));
	}
	tier_teardown();
}

/* The deletion is answered when the disks are free, and once. */
static void
test_delete_answers_at_the_end(void)
{
	int rc = -EINPROGRESS, i;

	tier_setup(3);
	/* the host still has it open */
	CU_ASSERT(vbdev_tier_delete(tc(), done_cb, &rc) == 0);
	poll_threads();
	CU_ASSERT(rc == -EINPROGRESS);
	CU_ASSERT(vbdev_tier_delete(tc(), NULL, NULL) == -EALREADY);
	ut_host_close(&g_host);
	memset(&g_host, 0, sizeof(g_host));
	CU_ASSERT(rc == 0 && tc() == NULL);
	for (i = 0; i < 3; i++) {
		CU_ASSERT(g_d[i]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
	}

	/* behind a superblock being written */
	CU_ASSERT(tier_assemble(0x7) == 0);
	g_d[0]->hold = true;
	i = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &i) == 0);
	poll_threads();
	rc = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_delete(tc(), done_cb, &rc) == 0);
	CU_ASSERT(vbdev_tier_delete(tc(), done_cb, &rc) == -EALREADY);
	poll_threads();
	CU_ASSERT(rc == -EINPROGRESS && tc() != NULL);
	g_d[0]->hold = false;
	ut_disk_release(g_d[0], 0);
	poll_threads();
	CU_ASSERT(i == 0 && rc == 0 && tc() == NULL);

	/* and one never registered */
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(add_band(0) == 0);
	CU_ASSERT(tier_delete() == 0);
	CU_ASSERT(tc() == NULL && g_d[0]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
	tier_teardown();
}

/* A channel opened while a disk is let go of does not hold on to it. */
static void
test_channel_during_a_drain(void)
{
	struct ut_host other;
	int rc = -EINPROGRESS;

	tier_setup(4);
	/* a mirror degraded by an error is still plugged: a new channel has no use for it
	 * before a resync, which gives it one */
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '1') == 0);
	set_thread(1);
	ut_host_open(&other, "tc", true);
	CU_ASSERT(ut_host_write(&other, 0, 1, '2') == 0);
	set_thread(0);
	CU_ASSERT(resync_md(1) == 0);
	set_thread(1);
	CU_ASSERT(ut_host_write(&other, 0, 1, '3') == 0);
	CU_ASSERT(ut_holds(g_d[0], SB, 1, '3') && ut_holds(g_d[1], SB, 1, '3'));
	ut_host_close(&other);
	set_thread(0);

	/* a channel opened on a reactor the drain has passed, while it waits for the last
	 * I/O of another */
	CU_ASSERT(g_d[3]->channels == 1);
	g_d[3]->hold = true;
	ut_host_write_start(&g_host, BAND3, 1, 'a');
	spdk_bdev_unregister(&g_d[3]->bdev, NULL, NULL);
	poll_threads();
	CU_ASSERT(band_state(3) == TIER_BAND_DEGRADED && g_d[3]->held == 1);
	set_thread(1);
	other.ch = spdk_bdev_get_io_channel(g_host.desc);
	SPDK_CU_ASSERT_FATAL(other.ch != NULL);
	set_thread(0);
	g_d[3]->hold = false;
	ut_disk_release(g_d[3], 0);
	poll_threads();
	CU_ASSERT(g_d[3]->channels == 0);
	CU_ASSERT(vbdev_tier_band_by_id(tc(), 3)->desc == NULL);
	set_thread(1);
	spdk_put_io_channel(other.ch);
	set_thread(0);
	poll_threads();
	spdk_io_device_unregister(g_d[3], NULL);
	poll_threads();
	ut_disk_plug(g_d[3]);

	/* a channel opened during a resync serves the mirror it brings back */
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '4') == 0);
	g_d[1]->hold = true;
	CU_ASSERT(vbdev_tier_resync_md(tc(), 1, done_cb, &rc) == 0);
	poll_threads();
	ut_disk_release(g_d[1], 0);
	poll_threads();
	g_d[1]->hold = false;
	ut_disk_release(g_d[1], 0);
	/* the flush has completed: the channels are being opened, reactor by reactor */
	poll_thread(0);
	set_thread(1);
	ut_host_open(&other, "tc", true);
	set_thread(0);
	poll_threads();
	CU_ASSERT(rc == 0);
	set_thread(1);
	CU_ASSERT(ut_host_write(&other, 0, 1, '5') == 0);
	CU_ASSERT(ut_holds(g_d[1], SB, 1, '5') && band_state(1) == TIER_BAND_ACTIVE);
	ut_host_close(&other);
	set_thread(0);
	tier_teardown();
}

/* Two durable copies commit a generation: a sick disk refuses nothing, and a full bdev_io
 * pool is waited for. */
static void
test_superblock_copies(void)
{
	struct ut_host other;
	uint64_t seq;
	int i;

	tier_setup(4);
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(sb_band(best_sb(0x3), 2)->state == TIER_BAND_RETIRED);
	/* one copy would not survive its disk */
	seq = best_sb(0xf)->seq;
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_WRITE] = true;
	CU_ASSERT(retire(2) == -EIO);
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_WRITE] = true;
	CU_ASSERT(retire(2) == -EIO);
	/* a generation is never used twice */
	g_d[0]->fail[SPDK_BDEV_IO_TYPE_WRITE] = false;
	g_d[1]->fail[SPDK_BDEV_IO_TYPE_WRITE] = false;
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(best_sb(0xf)->seq == seq + 3);

	/* on the app thread, less than the three copies need */
	ut_host_open(&other, "tc", true);
	g_d[3]->hold = true;
	ut_nomem(true);
	for (i = 0; i < UT_IO_CACHE / 2 - 1; i++) {
		other.outstanding++;
		SPDK_CU_ASSERT_FATAL(spdk_bdev_read_blocks(other.desc, other.ch, other.buf, BAND3, 1,
				     ut_host_done, &other) == 0);
	}
	seq = best_sb(0xf)->seq;
	i = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_retire_band(tc(), 2, done_cb, &i) == 0);
	poll_threads();
	g_d[3]->hold = false;
	ut_disk_release(g_d[3], 0);
	poll_threads();
	CU_ASSERT(i == 0);
	CU_ASSERT(disk_sb(0)->seq == seq + 1 && disk_sb(1)->seq == seq + 1 && disk_sb(3)->seq == seq + 1);
	ut_nomem(false);
	ut_host_close(&other);
	tier_teardown();
}

/* A band whose disk is absent keeps its slot, its range and its identity: in the table that
 * is written back to every other disk, and in the size of the composite. */
static void
test_absent_disks(void)
{
	struct tier_sb_band before[4];
	uint8_t gen[TIER_SB_GEN_UUID_LEN];
	const struct tier_superblock *sb;
	uint32_t absent, i;

	for (absent = 0; absent < 4; absent++) {
		tier_setup(4);
		CU_ASSERT(ut_host_write(&g_host, 1, 1, 'm') == 0);
		CU_ASSERT(ut_host_write(&g_host, BAND0, 1, 'a') == 0);
		CU_ASSERT(ut_host_write(&g_host, BAND1, 1, 'b') == 0);
		CU_ASSERT(ut_host_write(&g_host, BAND3, 1, 'd') == 0);
		CU_ASSERT(retire(2) == 0);
		sb = best_sb(0xf);
		memcpy(gen, sb->generation_uuid, sizeof(gen));
		memcpy(before, sb->bands, sizeof(before));
		tier_stop(false);

		CU_ASSERT(tier_assemble(0xf & ~(1u << absent)) == 0);
		CU_ASSERT(spdk_bdev_get_num_blocks(&tc()->bdev) == BAND3 + PLAIN_BAND);
		CU_ASSERT(tc()->num_bands == 4);
		CU_ASSERT(band_state(2) == TIER_BAND_RETIRED);
		if (absent != 2) {
			CU_ASSERT(band_state(absent) == TIER_BAND_DEGRADED);
		}
		ut_host_open(&g_host, "tc", true);
		CU_ASSERT(host_reads(1, 1, 'm'));
		CU_ASSERT(ut_host_write(&g_host, 1, 1, 'n') == 0);
		CU_ASSERT(ut_host_read(&g_host, BAND0, 1) == (absent == 0 ? -EIO : 0));
		CU_ASSERT(ut_host_read(&g_host, BAND1, 1) == (absent == 1 ? -EIO : 0));
		CU_ASSERT(ut_host_read(&g_host, BAND3, 1) == (absent == 3 ? -EIO : 0));
		CU_ASSERT(resync_md(absent) == -ENODEV);

		sb = best_sb(0xf & ~(1u << absent));
		CU_ASSERT(memcmp(gen, sb->generation_uuid, sizeof(gen)) == 0);
		CU_ASSERT(sb->num_bands == 4 && sb->md_mirror_a == 0 && sb->md_mirror_b == 1);
		for (i = 0; i < 4; i++) {
			if (i == absent && i != 2) {
				before[i].state = TIER_BAND_DEGRADED;
			}
			SPDK_CU_ASSERT_FATAL(sb_band(sb, i) != NULL);
			CU_ASSERT(memcmp(sb_band(sb, i), &before[i], sizeof(before[i])) == 0);
		}

		/* and it comes back where it was */
		tier_stop(false);
		CU_ASSERT(tier_assemble(0xf) == 0);
		ut_host_open(&g_host, "tc", true);
		CU_ASSERT(host_reads(1, 1, 'n'));
		if (absent < 2) {
			CU_ASSERT(band_state(absent) == TIER_BAND_DEGRADED);
			CU_ASSERT(resync_md(absent) == 0);
			CU_ASSERT(host_reads(absent == 0 ? BAND0 : BAND1, 1, absent == 0 ? 'a' : 'b'));
			CU_ASSERT(md_legs_hold(1, 1, 'n'));
		}
		tier_teardown();
	}

	/* of a new band, an absent one bars the slot and the range */
	tier_setup(3);
	tier_stop(false);
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	for (i = 0; i < 2; i++) {
		CU_ASSERT(vbdev_tier_assemble_band(tc(), g_d[i]->name, i, TIER_PREMIUM, NULL, NULL,
						   g_whole_disk, 0, 0, i == 0 ? BAND0 : BAND1,
						   MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	}
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d3", 3, TIER_PREMIUM, "w3", NULL, g_whole_disk,
					   0, 0, BAND2, PLAIN_BAND, TIER_BAND_ACTIVE, false) == 0);
	CU_ASSERT(tier_register() == -EPROTO);
	CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
	CU_ASSERT(sb_band(best_sb(0x7), 3) == NULL);
	tier_teardown();
}

/* Of a mirror, the superblocks decide whether it is good, whoever declares it so. */
static void
test_stale_mirror_declared_active(void)
{
	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
	g_d[0]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '2') == 0);
	tier_stop(false);
	CU_ASSERT(tier_assemble_as(0x7, 0x7) == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED && band_state(1) == TIER_BAND_ACTIVE);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(host_reads(0, MD, '2'));
	/* alone, it is no better */
	tier_stop(false);
	CU_ASSERT(tier_assemble_as(0x5, 0x5) == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_DEGRADED);
	CU_ASSERT(sb_band(best_sb(0x5), 0)->state == TIER_BAND_DEGRADED);
	CU_ASSERT(sb_band(best_sb(0x5), 1)->state == TIER_BAND_ACTIVE);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(ut_host_read(&g_host, 0, MD) == -EIO);
	/* the good one back, everything is */
	tier_stop(false);
	CU_ASSERT(tier_assemble(0x7) == 0);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(host_reads(0, MD, '2'));
	CU_ASSERT(resync_md(0) == 0);

	/* a blank disk in the slot of a mirror */
	tier_stop(false);
	ut_fill(g_d[1], 0, DISK_BLOCKS, 0);
	CU_ASSERT(tier_assemble_as(0x7, 0x7) == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(host_reads(0, MD, '2'));
	CU_ASSERT(resync_md(1) == 0);
	CU_ASSERT(md_legs_hold(0, MD, '2') && band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(disk_sb(1) != NULL);
	tier_teardown();
}

/* A composite of one band grows its mirror at reassembly; the new disk joins by a resync. */
static void
test_mirror_grown(void)
{
	tier_setup(1);
	CU_ASSERT(ut_host_write(&g_host, 0, MD, '1') == 0);
	tier_stop(false);
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	/* the new one first, and declared good */
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d1", 1, TIER_PREMIUM, "w1", NULL, g_whole_disk,
					   0, 0, BAND1, MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d0", 0, TIER_PREMIUM, "w0", NULL, g_whole_disk,
					   0, 0, BAND0, MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	CU_ASSERT(tier_register() == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_ACTIVE && band_state(1) == TIER_BAND_DEGRADED);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(host_reads(0, MD, '1'));
	CU_ASSERT(resync_md(1) == 0);
	CU_ASSERT(md_legs_hold(0, MD, '1') && band_state(1) == TIER_BAND_ACTIVE);
	CU_ASSERT(best_sb(0x3)->md_mirror_a == 0 && best_sb(0x3)->md_mirror_b == 1);
	tier_stop(false);
	CU_ASSERT(tier_assemble(0x3) == 0);
	CU_ASSERT(band_state(0) == TIER_BAND_ACTIVE && band_state(1) == TIER_BAND_ACTIVE);
	tier_teardown();
}

/* An assembly that contradicts the superblocks would shift data: it is refused, and
 * nothing is written. */
static void
test_assembly_contradicts_superblock(void)
{
	static const struct {
		uint32_t	id[3];
		uint64_t	md, start[3], num2;
		uint32_t	state2;
		bool		md1;
	} t[] = {
		/* as it is */
		{ { 0, 1, 2 }, MD, { BAND0, BAND1, BAND2 }, PLAIN_BAND, TIER_BAND_ACTIVE, true },
		/* two disks swapped */
		{ { 1, 0, 2 }, MD, { BAND1, BAND0, BAND2 }, PLAIN_BAND, TIER_BAND_ACTIVE, true },
		/* another start, another size */
		{ { 0, 1, 2 }, MD, { BAND0, BAND1, BAND3 }, PLAIN_BAND, TIER_BAND_ACTIVE, true },
		{ { 0, 1, 2 }, MD, { BAND0, BAND1, BAND2 }, CLUSTER, TIER_BAND_ACTIVE, true },
		/* a mirror that is none any more, a smaller metadata region */
		{ { 0, 1, 2 }, MD, { BAND0, BAND1, BAND2 }, PLAIN_BAND, TIER_BAND_ACTIVE, false },
		{ { 0, 1, 2 }, CLUSTER, { BAND0, BAND1, BAND2 }, PLAIN_BAND, TIER_BAND_ACTIVE, true },
	};
	uint64_t seq;
	uint32_t i, d;
	char wwn[8];

	tier_setup(3);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'm') == 0);
	tier_stop(false);
	for (i = SPDK_COUNTOF(t) - 1; i < SPDK_COUNTOF(t); i--) {
		seq = best_sb(0x7)->seq;
		SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", t[i].md, CLUSTER) != NULL);
		for (d = 0; d < 3; d++) {
			snprintf(wwn, sizeof(wwn), "w%u", d);
			CU_ASSERT(vbdev_tier_assemble_band(tc(), g_d[d]->name, t[i].id[d],
							   TIER_PREMIUM, wwn, NULL, g_whole_disk, 0, 0,
							   t[i].start[d], d == 2 ? t[i].num2 : MD_BAND,
							   d == 2 ? t[i].state2 : TIER_BAND_ACTIVE,
							   d == 0 || (d == 1 && t[i].md1)) == 0);
		}
		CU_ASSERT(tier_register() == (i == 0 ? 0 : -EPROTO));
		CU_ASSERT(best_sb(0x7)->seq == seq + (i == 0 ? 1 : 0));
		CU_ASSERT((spdk_bdev_get_by_name("tc") != NULL) == (i == 0));
		CU_ASSERT(tier_delete() == 0);
	}
	/* a retired band does not serve again */
	CU_ASSERT(tier_assemble(0x7) == 0);
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(tier_delete() == 0);
	CU_ASSERT(tier_assemble_as(0x7, 0x4) == -EPROTO);
	tier_teardown();
}

/* A superblock that cannot be read may be the newest. */
static void
test_register_unreadable_superblock(void)
{
	uint64_t seq;

	tier_setup(3);
	seq = best_sb(0x7)->seq;
	tier_stop(false);
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(tier_assemble(0x7) == -EIO);
	CU_ASSERT(best_sb(0x7)->seq == seq);
	CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
	/* the retry does not need a new assembly */
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	CU_ASSERT(tier_register() == 0);
	CU_ASSERT(best_sb(0x7)->seq == seq + 1);
	CU_ASSERT(tier_delete() == 0);

	/* declared degraded, it does not hold the others back, and cannot outvote them */
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d0", 0, TIER_PREMIUM, "w0", NULL, g_whole_disk,
					   0, 0, BAND0, MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d1", 1, TIER_PREMIUM, "w1", NULL, g_whole_disk,
					   0, 0, BAND1, MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d2", 2, TIER_PREMIUM, "w2", NULL, g_whole_disk,
					   0, 0, BAND2, PLAIN_BAND, TIER_BAND_DEGRADED, false) == 0);
	CU_ASSERT(tier_register() == 0);
	CU_ASSERT(best_sb(0x3)->seq > seq + (1ULL << 31));
	g_d[2]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	tier_teardown();
}

/* The composite appears, and its registration is answered, once its superblock is durable:
 * the control plane builds on it next. */
static void
test_register_is_durable(void)
{
	int rc = -EINPROGRESS, i;

	tier_disks();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	for (i = 0; i < 3; i++) {
		CU_ASSERT(add_band(i) == 0);
		g_d[i]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	}
	CU_ASSERT(tier_register() == -EIO);
	CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
	for (i = 0; i < 3; i++) {
		g_d[i]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
		g_d[i]->hold = true;
	}
	/* the reads, the writes, the flushes */
	CU_ASSERT(vbdev_tier_register(tc(), done_cb, &rc) == 0);
	CU_ASSERT(vbdev_tier_register(tc(), done_cb, &rc) == -EBUSY);
	CU_ASSERT(add_band(3) == -EBUSY);
	CU_ASSERT(retire(2) == -EBUSY);
	poll_threads();
	for (i = 0; i < 9; i++) {
		CU_ASSERT(rc == -EINPROGRESS);
		CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
		CU_ASSERT(ut_disk_release(g_d[i % 3], 0) == 1);
		poll_threads();
	}
	CU_ASSERT(rc == 0);
	CU_ASSERT(spdk_bdev_get_by_name("tc") != NULL);
	for (i = 0; i < 3; i++) {
		g_d[i]->hold = false;
	}
	CU_ASSERT(tier_delete() == 0);

	/* unplugged while it is read, or while the superblock is written: nothing is written
	 * before every disk has been read */
	CU_ASSERT(best_sb(0x7)->num_bands == 3);
	for (i = 1; i >= 0; i--) {
		SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
		CU_ASSERT(vbdev_tier_assemble_band(tc(), "d0", 0, TIER_PREMIUM, "w0", NULL,
						   g_whole_disk, 0, 0, BAND0, MD_BAND,
						   TIER_BAND_ACTIVE, true) == 0);
		CU_ASSERT(vbdev_tier_assemble_band(tc(), "d1", 1, TIER_PREMIUM, "w1", NULL,
						   g_whole_disk, 0, 0, BAND1, MD_BAND,
						   TIER_BAND_ACTIVE, true) == 0);
		g_d[1]->hold = true;
		rc = -EINPROGRESS;
		CU_ASSERT(vbdev_tier_register(tc(), done_cb, &rc) == 0);
		poll_threads();
		if (i == 1) {
			ut_disk_release(g_d[1], 0);
			poll_threads();
		}
		CU_ASSERT(g_d[1]->held == 1);
		g_d[0]->written_blocks = 0;
		spdk_bdev_unregister(&g_d[1]->bdev, NULL, NULL);
		poll_threads();
		CU_ASSERT(g_d[0]->written_blocks == 0 || i == 1);
		g_d[1]->hold = false;
		ut_disk_release(g_d[1], 0);
		poll_threads();
		CU_ASSERT(rc == 0);
		CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
		CU_ASSERT(sb_band(best_sb(0x1), 1)->state == TIER_BAND_DEGRADED);
		CU_ASSERT(sb_band(best_sb(0x1), 2) != NULL);
		spdk_io_device_unregister(g_d[1], NULL);
		poll_threads();
		ut_disk_plug(g_d[1]);
		CU_ASSERT(tier_delete() == 0);
	}

	/* deleted meanwhile */
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(add_band(0) == 0);
	g_d[0]->hold = true;
	rc = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_register(tc(), done_cb, &rc) == 0);
	poll_threads();
	i = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_delete(tc(), done_cb, &i) == 0);
	g_d[0]->hold = false;
	ut_disk_release(g_d[0], 0);
	poll_threads();
	CU_ASSERT(rc == -ECANCELED && i == 0 && tc() == NULL);
	tier_teardown();
}

static void
test_admission(void)
{
	uint8_t part[TIER_PART_UUID_LEN] = { 1 };
	uint32_t id;

	tier_disks();
	CU_ASSERT(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(tier_register() == -EINVAL);
	CU_ASSERT(vbdev_tier_add_band(tc(), "nope", 1, "x", NULL, g_whole_disk, 0, 0, &id) == -ENODEV);
	/* a partition has an identity and a geometry, a whole disk neither */
	CU_ASSERT(vbdev_tier_add_band(tc(), "d0", 1, "w0", NULL, g_whole_disk, 1, 1, &id) == -EINVAL);
	CU_ASSERT(vbdev_tier_add_band(tc(), "d0", 1, "w0", NULL, part, 0, 0, &id) == -EINVAL);
	CU_ASSERT(vbdev_tier_add_band(tc(), "d0", 1, "w0", NULL, part, 8, 8, &id) == 0 && id == 0);
	/* one unit, one band */
	CU_ASSERT(vbdev_tier_add_band(tc(), "d1", 1, "w0", NULL, g_whole_disk, 0, 0, &id) == -ENOTUNIQ);
	CU_ASSERT(vbdev_tier_add_band(tc(), "d1", 1, "w1", NULL, part, 8, 8, &id) == -ENOTUNIQ);
	CU_ASSERT(vbdev_tier_add_band(tc(), "d1", 1, "w1", NULL, g_whole_disk, 0, 0, &id) == 0 && id == 1);

	/* explicit placement: in range, in the disk, over nobody */
#define ASSEMBLE(disk, id, wwn, start, num, state, md) \
	vbdev_tier_assemble_band(tc(), disk, id, 1, wwn, NULL, g_whole_disk, 0, 0, start, num, state, md)
	CU_ASSERT(ASSEMBLE("d2", TIER_MAX_BANDS, "w2", BAND2, CLUSTER, 0, false) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, CLUSTER, 3, false) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, 0, 0, false) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", UINT64_MAX - 1, CLUSTER, 0, false) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", MD - 1, CLUSTER, 0, false) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, CLUSTER, 0, true) == -EINVAL);
	CU_ASSERT(ASSEMBLE("d2", 1, "w2", BAND2, CLUSTER, 0, false) == -EEXIST);
	CU_ASSERT(ASSEMBLE("d2", 2, "w1", BAND2, CLUSTER, 0, false) == -ENOTUNIQ);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2 - CLUSTER, CLUSTER, 0, false) == -EADDRINUSE);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, DISK_BLOCKS, 0, false) == -ENOSPC);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, CLUSTER + 1, 0, false) == 0);
	/* from then on, only explicit placement */
	CU_ASSERT(add_band(3) == -EPROTO);
	/* a band that ends within a cluster would fail that cluster's I/O */
	CU_ASSERT(tier_register() == -EINVAL);
	CU_ASSERT(tier_delete() == 0);

	CU_ASSERT(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(add_band(0) == 0);
	CU_ASSERT(tier_register() == 0);
	CU_ASSERT(tier_register() == -EEXIST);
	CU_ASSERT(add_band(1) == -EBUSY);
	CU_ASSERT(ASSEMBLE("d2", 2, "w2", BAND2, CLUSTER, 0, false) == -EBUSY);
#undef ASSEMBLE
	tier_teardown();
}

static void
event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
	((uint32_t *)ctx)[type]++;
}

/* A band of a composite that serves gains a volatile write cache: those above hear of it. The
 * composite takes the caches of its bands as it is registered, and no band comes after that. */
static void
test_write_cache_gained(void)
{
	uint32_t events[SPDK_BDEV_EVENT_WRITE_CACHE + 1] = {};
	struct spdk_bdev_desc *desc = NULL;

	tier_setup(2);
	SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext("tc", false, event_cb, events, &desc) == 0);
	CU_ASSERT(!spdk_bdev_has_write_cache(spdk_bdev_desc_get_bdev(desc)));
	spdk_bdev_notify_write_cache(&g_d[1]->bdev);
	poll_threads();
	CU_ASSERT(spdk_bdev_has_write_cache(spdk_bdev_desc_get_bdev(desc)));
	CU_ASSERT(events[SPDK_BDEV_EVENT_WRITE_CACHE] == 1);
	spdk_bdev_close(desc);
	tier_teardown();

	/* the bands are there, the composite is not registered */
	tier_disks();
	CU_ASSERT(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(add_band(0) == 0 && add_band(1) == 0);
	spdk_bdev_notify_write_cache(&g_d[1]->bdev);
	poll_threads();
	CU_ASSERT(tier_register() == 0);
	CU_ASSERT(spdk_bdev_has_write_cache(&tc()->bdev));
	tier_teardown();
}

/* ── Relocation copy ───────────────────────────────────────────────── */

static int
relocate(uint64_t src, uint64_t dst, uint64_t num, bool verify)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_relocate_copy(tc(), src, dst, num, verify, done_cb, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static void
test_relocate_copy(void)
{
	int rc = -EINPROGRESS;

	tier_setup(4);
	CU_ASSERT(ut_host_write(&g_host, BAND0, CLUSTER, 'a') == 0);
	CU_ASSERT(relocate(BAND0, BAND2, CLUSTER, true) == 0);
	/* the caller frees the source next: the copy is durable already */
	ut_disk_power_cut(g_d[2]);
	CU_ASSERT(host_reads(BAND2, CLUSTER, 'a'));
	CU_ASSERT(relocate(BAND0, BAND1 - 1, 2, false) == -EINVAL);
	CU_ASSERT(relocate(BAND0, BAND3 + PLAIN_BAND, 1, false) == -EIO);
	g_d[3]->fail_next_writes = 1;
	CU_ASSERT(relocate(BAND0, BAND3, CLUSTER, false) == -EIO);
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	CU_ASSERT(relocate(BAND0, BAND3, CLUSTER, false) == -EIO);
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;

	/* the destination goes away under the copy, and the composite is deleted: both
	 * wait for it */
	g_d[3]->hold = true;
	CU_ASSERT(vbdev_tier_relocate_copy(tc(), BAND0, BAND3, CLUSTER, false, done_cb, &rc) == 0);
	poll_threads();
	CU_ASSERT(g_d[3]->held == 1);
	spdk_bdev_unregister(&g_d[3]->bdev, NULL, NULL);
	poll_threads();
	ut_host_close(&g_host);
	memset(&g_host, 0, sizeof(g_host));
	CU_ASSERT(vbdev_tier_delete(tc(), NULL, NULL) == 0);
	poll_threads();
	CU_ASSERT(tc() != NULL && rc == -EINPROGRESS);
	g_d[3]->hold = false;
	ut_disk_release(g_d[3], 0);
	poll_threads();
	CU_ASSERT(rc == -EIO);
	CU_ASSERT(tc() == NULL);
	spdk_io_device_unregister(g_d[3], NULL);
	poll_threads();
	ut_disk_plug(g_d[3]);
	tier_teardown();
}

/* A copy short of bdev_ios at each of its steps goes on when there are some. */
static void
test_relocate_no_bdev_io(void)
{
	int i, rc = -EINPROGRESS;
	struct hog hog;

	tier_setup(4);
	CU_ASSERT(ut_host_write(&g_host, BAND0, CLUSTER, 'a') == 0);
	hog_start(&hog);
	CU_ASSERT(vbdev_tier_relocate_copy(tc(), BAND0, BAND2, CLUSTER, true, done_cb, &rc) == 0);
	poll_threads();
	for (i = 0; i < 40 && rc == -EINPROGRESS; i++) {
		hog_step(&hog);
	}
	/* a read, a write, a flush, a read back */
	CU_ASSERT(i == 4);
	hog_stop(&hog);
	CU_ASSERT(rc == 0);
	ut_disk_power_cut(g_d[2]);
	CU_ASSERT(host_reads(BAND2, CLUSTER, 'a'));
	tier_teardown();
}

/* So does the registration, which reads every disk's superblock. */
static void
test_register_no_bdev_io(void)
{
	int i, rc = -EINPROGRESS;
	struct hog hog;

	tier_disks();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	for (i = 0; i < NUM_DISKS; i++) {
		SPDK_CU_ASSERT_FATAL(add_band(i) == 0);
	}
	hog_start(&hog);
	CU_ASSERT(vbdev_tier_register(tc(), done_cb, &rc) == 0);
	poll_threads();
	hog_stop(&hog);
	CU_ASSERT(rc == 0);
	tier_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("vbdev_tier", NULL, NULL);
	CU_ADD_TEST(suite, test_layout);
	CU_ADD_TEST(suite, test_mgmt_ranges);
	CU_ADD_TEST(suite, test_failure_isolation);
	CU_ADD_TEST(suite, test_md_read_failover);
	CU_ADD_TEST(suite, test_md_leg_failure_and_resync);
	CU_ADD_TEST(suite, test_md_resync_under_writes);
	CU_ADD_TEST(suite, test_no_bdev_io);
	CU_ADD_TEST(suite, test_md_last_leg_stays);
	CU_ADD_TEST(suite, test_md_leg_failure_in_wide_flush);
	CU_ADD_TEST(suite, test_flush_where_written);
	CU_ADD_TEST(suite, test_md_write_only_the_down_leg_took);
	CU_ADD_TEST(suite, test_md_resync_one_at_a_time);
	CU_ADD_TEST(suite, test_md_resync_no_bdev_io);
	CU_ADD_TEST(suite, test_reset);
	CU_ADD_TEST(suite, test_md_ack_waits_for_the_degrade);
	CU_ADD_TEST(suite, test_md_resync_not_durable);
	CU_ADD_TEST(suite, test_md_resync_of_an_unplugged_leg);
	CU_ADD_TEST(suite, test_md_last_leg_unplugged);
	CU_ADD_TEST(suite, test_retire);
	CU_ADD_TEST(suite, test_reassembly);
	CU_ADD_TEST(suite, test_delete_answers_at_the_end);
	CU_ADD_TEST(suite, test_channel_during_a_drain);
	CU_ADD_TEST(suite, test_superblock_copies);
	CU_ADD_TEST(suite, test_absent_disks);
	CU_ADD_TEST(suite, test_stale_mirror_declared_active);
	CU_ADD_TEST(suite, test_mirror_grown);
	CU_ADD_TEST(suite, test_assembly_contradicts_superblock);
	CU_ADD_TEST(suite, test_register_unreadable_superblock);
	CU_ADD_TEST(suite, test_register_is_durable);
	CU_ADD_TEST(suite, test_admission);
	CU_ADD_TEST(suite, test_write_cache_gained);
	CU_ADD_TEST(suite, test_relocate_copy);
	CU_ADD_TEST(suite, test_relocate_no_bdev_io);
	CU_ADD_TEST(suite, test_register_no_bdev_io);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
