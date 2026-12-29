/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What the series does to a volume's clusters (moves, remaps, clusters lost until written,
 * clusters cleared before use, flushes), with every allocation, every request and every I/O of
 * it failed in its turn, then the power cut. Whatever failed, and whatever the device kept:
 *   - a volume reads what was acknowledged to it, or the read fails; never what another volume
 *     left, nor older content passed off as good;
 *   - a cluster has one owner, or is free, or is set aside until the next load;
 *   - what failed can be asked again, and succeeds. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/blob/blob.c/blob_ut.c"
#undef main

static const char *const g_scope[] = {
	"lib/blob/blobstore.c", "lib/blob/blob_bs_dev.c", "ut_faulty_bs_dev.h", NULL
};

/* 32 KiB clusters of 4 KiB blocks, which are its io units too */
#define UNITS		8
#define CLUSTERS	32
#define BLOCKS		(CLUSTERS * UNITS)
/* Those the store has: twice as many once it has grown */
static uint64_t g_store_blocks;

/* ── The volumes, and what they may hold ───────────────────────────── */

/* SNAPSHOT: of VOL, for the acts that need one; NEWER: the next one of VOL */
enum { VOL, OTHER, NEIGHBOUR, SNAPSHOT, NEWER, NUM_VOLS };

#define VOL_CLUSTERS	4
#define VOL_UNITS	(VOL_CLUSTERS * UNITS)

static struct {
	spdk_blob_id		id;
	struct spdk_blob	*blob;
	/* Its deletion was asked: it is there or not, and is whole while VOL is its clone */
	bool			going;
} g_vols[NUM_VOLS];

static struct spdk_io_channel *g_ch;
/* Clusters the neighbour was acknowledged a write of */
static uint32_t g_neighbour_has;

/* What a block of VOL may read as: now, and after a power cut. One character for each: '0' is
 * zeroes, '!' a read that fails, any other the pattern it was written with. 'S' is what other
 * volumes left on the device: nobody may read it. */
static const char *g_now[VOL_UNITS], *g_after_cut[VOL_UNITS];
/* What VOL was when NEWER was taken */
static const char *g_newer[VOL_UNITS];
/* VOL has clusters under three extent pages: one is in the snapshot alone, one in VOL alone. */
static bool g_far;
#define FAR	(SPDK_EXTENTS_PER_EP * UNITS)
/* More than those of the metadata */
#define MD_CLUSTERS	8

static void
may_be(uint32_t unit, uint32_t num, const char *now, const char *after_cut)
{
	for (; num > 0; num--, unit++) {
		g_now[unit] = now;
		g_after_cut[unit] = after_cut;
	}
}

static int
vol_io(struct spdk_blob *blob, enum spdk_blob_op_type op, uint64_t unit, uint64_t num, void *buf)
{
	struct iovec iov[2] = {
		{ .iov_base = buf, .iov_len = UT_LBA },
		{ .iov_base = (uint8_t *)buf + UT_LBA, .iov_len = (num - 1) * UT_LBA },
	};

	/* not the thread of the metadata */
	set_thread(1);
	g_bserrno = 1;
	switch (op) {
	case SPDK_BLOB_READV:
		spdk_blob_io_readv(blob, g_ch, iov, num > 1 ? 2 : 1, unit, num, blob_op_complete, NULL);
		break;
	case SPDK_BLOB_WRITEV:
		spdk_blob_io_writev(blob, g_ch, iov, num > 1 ? 2 : 1, unit, num, blob_op_complete, NULL);
		break;
	default:
		blob_request_submit_op(blob, g_ch, buf, unit, num, blob_op_complete, NULL, op);
		break;
	}
	poll_threads();
	set_thread(0);
	SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	return g_bserrno;
}

static uint8_t g_buf[64 * UNITS * UT_LBA];

static int
vol_write(struct spdk_blob *blob, uint64_t unit, uint64_t num, char c)
{
	memset(g_buf, c, num * UT_LBA);
	return vol_io(blob, SPDK_BLOB_WRITE, unit, num, g_buf);
}

static int
vol_flush(void)
{
	set_thread(1);
	g_bserrno = 1;
	spdk_blob_io_flush(g_vols[VOL].blob, g_ch, blob_op_complete, NULL);
	poll_threads();
	set_thread(0);
	SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	return g_bserrno;
}

/* One character for a block, '?' for one that is no pattern. */
static char
block_reads(const uint8_t *block)
{
	if (memcmp(block, block + 1, UT_LBA - 1) != 0) {
		return '?';
	}
	return block[0] == 0 ? '0' : block[0];
}

static const char *g_what;

static void
check_blob(struct spdk_blob *blob, const char *const *may, uint32_t num_units)
{
	uint32_t unit, i, n;
	char got;

	for (unit = 0; unit < num_units; unit += UNITS) {
		n = vol_io(blob, SPDK_BLOB_READV, unit, UNITS, g_buf) == 0 ? UNITS : 1;
		for (i = 0; i < UNITS; i++) {
			if (n == 1) {
				got = '!';
				if (vol_io(blob, SPDK_BLOB_READ, unit + i, 1, g_buf + i * UT_LBA) == 0) {
					got = block_reads(g_buf + i * UT_LBA);
				} else {
					CU_ASSERT(spdk_blob_is_cluster_lost(blob, unit / UNITS));
				}
			} else {
				got = block_reads(g_buf + i * UT_LBA);
			}
			CU_ASSERT(strchr(may[unit + i], got) != NULL);
			if (strchr(may[unit + i], got) == NULL) {
				printf("\n  %s: block %u reads '%c', may be \"%s\"", g_what, unit + i, got,
				       may[unit + i]);
			}
		}
	}
}

/* ── Who owns what ─────────────────────────────────────────────────── */

/* Each cluster in use is one volume's, or is set aside: until a clean unload gives it back
 * (quarantined_clusters), or until a load reads the extents (replay_at_load). Same for the pages
 * of the metadata. */

/* A snapshot failed, or its deletion was asked: the device may have half of one. */
static bool g_half_a_snapshot;
/* The load could not read it, and left it as it is. */
static bool g_unmended;

/* What a deletion that failed may leave of a snapshot: the volume comes from it no more. */
static bool
is_leftover(uint32_t vol)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	if (!g_vols[vol].going || g_vols[vol].blob == NULL) {
		return false;
	}
	while (blob != NULL && blob->id != g_vols[vol].id) {
		blob = blob_lookup(g_bs, blob->parent_id);
	}
	return blob == NULL;
}

static bool
has_a_mark(struct spdk_blob *blob)
{
	const void *value;
	size_t len;

	return blob != NULL &&
	       (blob_get_xattr_value(blob, SNAPSHOT_PENDING_REMOVAL, &value, &len, true) == 0 ||
		blob_get_xattr_value(blob, SNAPSHOT_IN_PROGRESS, &value, &len, true) == 0);
}

static void
check_owners(bool loaded)
{
	struct spdk_blob_store *bs = g_bs;
	uint8_t owners[2 * CLUSTERS] = {}, pages[2 * BLOCKS] = {};
	uint32_t i, num_owned = 0, num_quarantined = 0, num_lost_pages = 0;
	uint32_t first = bs->total_clusters - bs->total_data_clusters;
	uint64_t num_aside;
	struct spdk_blob *blob;

	RB_FOREACH(blob, spdk_blob_tree, &bs->open_blobs) {
		if (g_unmended && has_a_mark(blob_lookup(bs, blob->parent_id))) {
			/* It has clusters in common with its parent, and must not give one up. */
			CU_ASSERT(blob->data_ro);
			return;
		}
	}
	RB_FOREACH(blob, spdk_blob_tree, &bs->open_blobs) {
		if ((blob == g_vols[SNAPSHOT].blob && is_leftover(SNAPSHOT)) ||
		    (blob == g_vols[NEWER].blob && is_leftover(NEWER))) {
			continue;
		}
		/* up to the end of the array: what a shrink dropped is there until it is written */
		for (i = 0; i < blob->active.cluster_array_size; i++) {
			if (blob->active.clusters[i] != 0) {
				owners[bs_lba_to_cluster(bs, blob->active.clusters[i])]++;
			}
		}
		for (i = 0; i < blob->active.num_pages; i++) {
			pages[blob->active.pages[i]] = 1;
		}
		for (i = 0; i < blob->active.extent_pages_array_size; i++) {
			pages[blob->active.extent_pages[i]] = 1;
		}
	}
	/* one that nobody opens: a snapshot that failed, until the next load */
	for (i = 0; i < bs->md_len; i++) {
		pages[i] |= spdk_bit_array_get(bs->used_blobids, i);
	}
	for (i = first; i < bs->total_clusters; i++) {
		CU_ASSERT(owners[i] <= 1);
		CU_ASSERT(owners[i] == 0 || spdk_bit_pool_is_allocated(bs->used_clusters, i));
		if (owners[i] > 1 || (owners[i] != 0 && !spdk_bit_pool_is_allocated(bs->used_clusters, i))) {
			printf("\n  %s: cluster %u is of %u volumes, %s", g_what, i, owners[i],
			       spdk_bit_pool_is_allocated(bs->used_clusters, i) ? "in use" : "free");
		}
		num_owned += owners[i] != 0;
		num_quarantined += bs->quarantined_clusters != NULL &&
				   spdk_bit_array_get(bs->quarantined_clusters, i);
	}
	pages[0] = 1;	/* never given: 0 is for none */
	for (i = 0; i < bs->md_len; i++) {
		CU_ASSERT(spdk_bit_array_get(bs->used_md_pages, i) || !pages[i]);
		num_lost_pages += spdk_bit_array_get(bs->used_md_pages, i) && !pages[i];
	}
	if ((is_leftover(SNAPSHOT) || is_leftover(NEWER)) && (!loaded || g_unmended)) {
		/* It may still name clusters that are the volume's. */
		return;
	}
	num_aside = bs->total_data_clusters - spdk_bs_free_cluster_count(bs) - num_owned;
	/* The load that removes a snapshot leaves the clusters it alone names to the next one. */
	CU_ASSERT(!loaded || (!bs->replay_at_load && num_quarantined == 0) || g_half_a_snapshot);
	if (!bs->replay_at_load) {
		CU_ASSERT(num_aside == num_quarantined);
		CU_ASSERT(num_lost_pages == 0);
		if (num_aside != num_quarantined || num_lost_pages != 0) {
			printf("\n  %s: %" PRIu64 " clusters set aside, %u of them quarantined, %u metadata "
			       "pages of nobody", g_what, num_aside, num_quarantined, num_lost_pages);
		}
	}
}

static void
check_volumes(const char *what, const char *const *may, bool loaded)
{
	static const char *const holds[NUM_VOLS] = { NULL, "b", "c", "a", NULL };
	const char *whole[BLOCKS];
	uint32_t i, vol, num_clusters;

	g_what = what;
	check_blob(g_vols[VOL].blob, may,
		   spdk_min(VOL_CLUSTERS, g_vols[VOL].blob->active.num_clusters) * UNITS);
	for (vol = OTHER; vol < NUM_VOLS; vol++) {
		if (g_vols[vol].blob == NULL || is_leftover(vol)) {
			continue;
		}
		if (vol == NEWER) {
			check_blob(g_vols[vol].blob, g_newer, VOL_UNITS);
			continue;
		}
		for (i = 0; i < SPDK_COUNTOF(whole); i++) {
			whole[i] = holds[vol];
		}
		num_clusters = vol == NEIGHBOUR ? g_neighbour_has : vol == SNAPSHOT ? 3 : 1;
		check_blob(g_vols[vol].blob, whole, num_clusters * UNITS);
	}
	for (i = 0; g_far && i < 2; i++) {
		CU_ASSERT(vol_io(g_vols[VOL].blob, SPDK_BLOB_READV, (i + 1) * FAR, UNITS, g_buf) == 0);
		CU_ASSERT(block_reads(g_buf) == "fg"[i] && block_reads(g_buf + 7 * UT_LBA) == "fg"[i]);
	}
	check_owners(loaded);
}

/* ── The store ─────────────────────────────────────────────────────── */

static void
channel_get(void)
{
	set_thread(1);
	g_ch = spdk_bs_alloc_io_channel(g_bs);
	set_thread(0);
	SPDK_CU_ASSERT_FATAL(g_ch != NULL);
}

static void
channel_put(void)
{
	set_thread(1);
	spdk_bs_free_io_channel(g_ch);
	set_thread(0);
	g_ch = NULL;
	poll_threads();
}

static void
vols_open(void)
{
	uint32_t i;

	for (i = 0; i < NUM_VOLS; i++) {
		if (g_vols[i].id == 0) {
			continue;
		}
		g_blob = NULL;
		spdk_bs_open_blob(g_bs, g_vols[i].id, blob_op_with_handle_complete, NULL);
		poll_threads();
		/* one that was deleted is not there */
		CU_ASSERT(g_bserrno == 0 ||
			  ((i == OTHER || g_vols[i].going) && g_bserrno == -ENOENT));
		g_vols[i].blob = g_bserrno == 0 ? g_blob : NULL;
		SPDK_CU_ASSERT_FATAL(g_vols[i].blob != NULL || i == OTHER || g_vols[i].going);
	}
	g_blob = NULL;
	channel_get();
}

static void
store_load(void)
{
	g_bs = NULL;
	spdk_bs_load(ut_medium_dev(g_store_blocks), NULL, bs_op_with_handle_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	SPDK_CU_ASSERT_FATAL(g_bs != NULL);
}

static void
vols_create(void)
{
	static const uint32_t num_clusters[] = { VOL_CLUSTERS, 1, CLUSTERS };
	struct spdk_blob_opts opts;
	uint32_t i;

	memset(g_vols, 0, sizeof(g_vols));
	g_far = false;
	g_half_a_snapshot = false;
	g_unmended = false;
	for (i = 0; i < SPDK_COUNTOF(num_clusters); i++) {
		ut_spdk_blob_opts_init(&opts);
		opts.thin_provision = true;
		opts.num_clusters = num_clusters[i];
		g_vols[i].blob = ut_blob_create_and_open(g_bs, &opts);
		g_vols[i].id = spdk_blob_get_id(g_vols[i].blob);
	}
	channel_get();
	/* Three clusters of the four, one of each of the others. */
	CU_ASSERT(vol_write(g_vols[VOL].blob, 0, 3 * UNITS, 'a') == 0);
	CU_ASSERT(vol_write(g_vols[OTHER].blob, 0, UNITS, 'b') == 0);
	CU_ASSERT(vol_write(g_vols[NEIGHBOUR].blob, 0, UNITS, 'c') == 0);
	g_neighbour_has = 1;
	may_be(0, 3 * UNITS, "a", "a");
	may_be(3 * UNITS, UNITS, "0", "0");
}

static void
store_setup(void)
{
	struct spdk_bs_opts opts;
	uint32_t i;

	SPDK_STATIC_ASSERT(UT_MEDIUM_BLOCKS >= 2 * BLOCKS, "the store grows");
	ut_medium_reset();
	g_store_blocks = BLOCKS;
	spdk_bs_opts_init(&opts, sizeof(opts));
	opts.cluster_sz = UNITS * UT_LBA;
	spdk_bs_init(ut_medium_dev(BLOCKS), &opts, bs_op_with_handle_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno == 0 && g_bs != NULL);
	for (i = g_bs->total_clusters - g_bs->total_data_clusters; i < g_bs->total_clusters; i++) {
		ut_medium_fill(i * UNITS, UNITS, 'S');
	}
	vols_create();
	ut_medium_settle();
}

static void
vols_close(void)
{
	uint32_t i;

	channel_put();
	for (i = 0; i < NUM_VOLS; i++) {
		if (g_vols[i].blob != NULL) {
			spdk_blob_close(g_vols[i].blob, blob_op_complete, NULL);
			poll_threads();
			CU_ASSERT(g_bserrno == 0);
			g_vols[i].blob = NULL;
		}
	}
}

/* Asynchronous work on the metadata thread, to its end. What waits for memory finds some. */
static int
wait_done(void)
{
	poll_threads();
	if (g_bserrno == 1) {
		ut_faults_off();
		spdk_delay_us(SPDK_SEC_TO_USEC);
		poll_threads();
	}
	SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	return g_bserrno;
}

static int
store_unload(void)
{
	g_bserrno = 1;
	spdk_bs_unload(g_bs, bs_op_complete, NULL);
	return wait_done();
}

/* A clean stop, and a start. Upstream does not flush the lists of what is in use before it writes
 * that they are good: the power stays on until the device has them. */
static void
store_restart(void)
{
	vols_close();
	CU_ASSERT(store_unload() == 0);
	ut_medium_settle();
	store_load();
	vols_open();
}

/* The process that lost its device: what it does from there on is to nobody. */
static void
store_drop(void)
{
	vols_close();
	CU_ASSERT(store_unload() == 0);
	g_bs = NULL;
}

static uint64_t
upper_half(void)
{
	return bs_cluster_to_lba(g_bs, g_bs->total_clusters / 2);
}

static uint64_t
claim(void)
{
	uint64_t lba = 0;

	SPDK_CU_ASSERT_FATAL(spdk_blob_claim_cluster_in_range(g_vols[VOL].blob, upper_half(),
			     upper_half(), &lba) == 0);
	return lba;
}

/* The neighbour writes every cluster left, and the device destages that before what it held:
 * a cluster given back too early is another volume's when the power comes back. */
static void
neighbour_takes_all(void)
{
	int rc;

	g_medium.through = true;
	do {
		rc = vol_write(g_vols[NEIGHBOUR].blob, g_neighbour_has * UNITS, UNITS, 'c');
		g_neighbour_has += rc == 0;
	} while (rc == 0);
	CU_ASSERT(rc == -ENOSPC);
	CU_ASSERT(spdk_bs_free_cluster_count(g_bs) == 0);
	g_medium.through = false;
}

/* ── The acts ──────────────────────────────────────────────────────── */

struct act {
	const char	*name;
	void		(*prepare)(void);
	/* Returns the error of the act, 0 for none. Asked again after an error, it does it. */
	int		(*act)(void);
	void		(*expect)(int rc);
};

/* A cluster moved, its data copied to its new place, and durable there, beforehand. */
static int
act_move(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;
	uint64_t old_lba = spdk_blob_get_cluster_lba(blob, 1), new_lba = claim();
	int rc;

	/* what the device holds, whatever cluster it is */
	ut_medium_move(new_lba, old_lba, UNITS);
	g_bserrno = 1;
	rc = spdk_blob_relocate_commit(blob, 1, old_lba, new_lba, blob_op_complete, NULL);
	if (rc != 0) {
		CU_ASSERT(rc == -ENOMEM);
		spdk_blob_release_cluster_lba(blob, new_lba);
	} else {
		rc = wait_done();
	}
	CU_ASSERT(spdk_blob_get_cluster_lba(blob, 1) == (rc == 0 ? new_lba : old_lba));
	return rc;
}

static uint32_t g_remap_clusters[2] = { 0, 2 };

/* Two clusters given a new place without their data, in one remap. */
static int
act_remap(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;
	struct spdk_blob_remap moves[2];
	uint32_t i, num_lost = 0;
	int rc;

	for (i = 0; i < VOL_CLUSTERS; i++) {
		num_lost += i != g_remap_clusters[0] && i != g_remap_clusters[1] &&
			    spdk_blob_is_cluster_lost(blob, i);
	}
	for (i = 0; i < 2; i++) {
		moves[i].cluster_num = g_remap_clusters[i];
		moves[i].old_lba = spdk_blob_get_cluster_lba(blob, g_remap_clusters[i]);
		moves[i].new_lba = claim();
	}
	g_bserrno = 1;
	g_num_remapped = 0;
	rc = spdk_blob_remap_lost_clusters(blob, moves, 2, ut_remap_complete, NULL);
	if (rc != 0) {
		CU_ASSERT(rc == -ENOMEM);
		spdk_blob_release_cluster_lba(blob, moves[0].new_lba);
		spdk_blob_release_cluster_lba(blob, moves[1].new_lba);
	} else {
		rc = wait_done();
	}
	CU_ASSERT((rc == 0) == (g_num_remapped == 2));
	for (i = 0; i < 2; i++) {
		CU_ASSERT(spdk_blob_get_cluster_lba(blob, g_remap_clusters[i]) ==
			  (i < g_num_remapped ? moves[i].new_lba : moves[i].old_lba));
		CU_ASSERT(spdk_blob_is_cluster_lost(blob, g_remap_clusters[i]) == (i < g_num_remapped));
	}
	num_lost += g_num_remapped;
	CU_ASSERT(spdk_blob_get_num_lost_clusters(blob) == num_lost);
	/* Listed in vain, a place is not this volume's for good: only the one whose extent may be
	 * on the device is listed still. */
	CU_ASSERT(blob->num_lost_clusters <= num_lost + (g_bs->replay_at_load ? 1 : 0));
	return rc;
}

static void
expect_remap(int rc)
{
	uint32_t i;

	for (i = 0; i < 2; i++) {
		if (i < g_num_remapped) {
			may_be(g_remap_clusters[i] * UNITS, UNITS, "!", "!");
		} else {
			/* The device may have moved it, and said it failed. */
			may_be(g_remap_clusters[i] * UNITS, UNITS, "a", g_bs->replay_at_load ? "a!" : "a");
		}
	}
}

static void
prepare_lost(void)
{
	CU_ASSERT(act_remap() == 0);
	expect_remap(0);
	CU_ASSERT(vol_flush() == 0);
}

/* The write that makes a lost cluster whole: once acknowledged, no restart loses it again. */
static void
prepare_lost_half(void)
{
	prepare_lost();
	CU_ASSERT(vol_write(g_vols[VOL].blob, 2 * UNITS, UNITS / 2, 'n') == 0);
	may_be(2 * UNITS, UNITS / 2, "n", "!");
}

static int
act_write_lost_rest(void)
{
	return vol_write(g_vols[VOL].blob, 2 * UNITS + UNITS / 2, UNITS / 2, 'n');
}

static void
expect_write_lost_rest(int rc)
{
	if (rc == 0) {
		may_be(2 * UNITS, UNITS, "n", "n");
	} else {
		may_be(2 * UNITS, UNITS / 2, "n", "!n");
		may_be(2 * UNITS + UNITS / 2, UNITS / 2, "!n", "!n");
	}
}

static int
act_write_lost_part(void)
{
	return vol_write(g_vols[VOL].blob, 2 * UNITS + 3, 2, 'n');
}

static void
expect_write_lost_part(int rc)
{
	if (rc == 0) {
		may_be(2 * UNITS + 3, 2, "n", "!");
	}
}

static int
act_writev_lost_whole(void)
{
	memset(g_buf, 'n', UNITS * UT_LBA);
	return vol_io(g_vols[VOL].blob, SPDK_BLOB_WRITEV, 0, UNITS, g_buf);
}

static void
expect_writev_lost_whole(int rc)
{
	may_be(0, UNITS, rc == 0 ? "n" : "!n", rc == 0 ? "n" : "!n");
}

static int
act_zero_lost_whole(void)
{
	return vol_io(g_vols[VOL].blob, SPDK_BLOB_WRITE_ZEROES, 0, UNITS, NULL);
}

static void
expect_zero_lost_whole(int rc)
{
	may_be(0, UNITS, rc == 0 ? "0" : "!0", rc == 0 ? "0" : "!0");
}

/* The first write of a cluster, of a part of it, then of the whole. */
static int
act_write_new_part(void)
{
	return vol_write(g_vols[VOL].blob, 3 * UNITS + 2, 2, 'n');
}

static void
expect_write_new_part(int rc)
{
	may_be(3 * UNITS + 2, 2, rc == 0 ? "n" : "0n", "0n");
}

static int
act_write_new_whole(void)
{
	return vol_write(g_vols[VOL].blob, 3 * UNITS, UNITS, 'n');
}

static void
expect_write_new_whole(int rc)
{
	may_be(3 * UNITS, UNITS, rc == 0 ? "n" : "0n", "0n");
}

/* The volume is a clone of its snapshot: a write of a part copies the rest. */
static void
prepare_snapshot(void)
{
	spdk_bs_create_snapshot(g_bs, g_vols[VOL].id, NULL, blob_op_with_id_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno == 0);
	g_vols[SNAPSHOT].id = g_blobid;
	spdk_bs_open_blob(g_bs, g_blobid, blob_op_with_handle_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno == 0);
	g_vols[SNAPSHOT].blob = g_blob;
	CU_ASSERT(spdk_blob_get_num_allocated_clusters(g_vols[VOL].blob) == 0);
}

/* The volume has clusters far away, under a second extent page. */
static void
prepare_far(uint32_t num_clusters)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	g_bserrno = 1;
	spdk_blob_resize(blob, 2 * SPDK_EXTENTS_PER_EP + 1, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	g_bserrno = 1;
	spdk_blob_sync_md(blob, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	CU_ASSERT(vol_write(blob, FAR, num_clusters * UNITS, 'f') == 0);
}

/* Clusters of the snapshot alone, of the volume alone, and one that both have. */
static void
prepare_far_clone(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	prepare_far(1);
	prepare_snapshot();
	CU_ASSERT(vol_write(blob, 2 * FAR, UNITS, 'g') == 0);
	CU_ASSERT(vol_write(blob, UNITS + 2, 2, 'n') == 0);
	CU_ASSERT(vol_write(blob, 3 * UNITS, UNITS, 'n') == 0);
	CU_ASSERT(vol_flush() == 0);
	may_be(UNITS + 2, 2, "n", "n");
	may_be(3 * UNITS, UNITS, "n", "n");
	g_far = true;
}

static int
act_snapshot(void)
{
	bool on = g_ut_faults.on;
	int rc;

	if (g_vols[NEWER].id != 0) {
		return 0;
	}
	g_bserrno = 1;
	spdk_bs_create_snapshot(g_bs, g_vols[VOL].id, NULL, blob_op_with_id_complete, NULL);
	rc = wait_done();
	CU_ASSERT(g_vols[VOL].blob->frozen_refcnt == 0);
	if (rc != 0) {
		g_half_a_snapshot = true;
		return rc;
	}
	g_ut_faults.on = false;
	if (g_blobid == g_vols[OTHER].id) {
		/* that one was deleted, and has given its name */
		g_vols[OTHER].id = 0;
	}
	g_vols[NEWER].id = g_blobid;
	memcpy(g_newer, g_now, sizeof(g_newer));
	spdk_bs_open_blob(g_bs, g_blobid, blob_op_with_handle_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno == 0);
	g_vols[NEWER].blob = g_blob;
	g_ut_faults.on = on;
	return 0;
}

/* A volume that begins as the snapshot is. */
static int
act_clone(void)
{
	bool on = g_ut_faults.on;
	int rc;

	g_bserrno = 1;
	g_blobid = SPDK_BLOBID_INVALID;
	spdk_bs_create_clone(g_bs, g_vols[SNAPSHOT].id, NULL, blob_op_with_id_complete, NULL);
	rc = wait_done();
	if (rc != 0) {
		return rc;
	}
	g_ut_faults.on = false;
	spdk_bs_open_blob(g_bs, g_blobid, blob_op_with_handle_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno == 0);
	CU_ASSERT(vol_io(g_blob, SPDK_BLOB_READ, 0, 1, g_buf) == 0 && block_reads(g_buf) == 'a');
	spdk_blob_close(g_blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	g_ut_faults.on = on;
	return 0;
}

static void
prepare_two_snapshots(void)
{
	prepare_far_clone();
	CU_ASSERT(act_snapshot() == 0);
	CU_ASSERT(vol_write(g_vols[VOL].blob, 3, 2, 'm') == 0);
	CU_ASSERT(vol_flush() == 0);
	may_be(3, 2, "m", "m");
}

/* No cluster is left, and the volume has more of them than the metadata of the store. */
static void
prepare_full(void)
{
	prepare_far(MD_CLUSTERS);
	CU_ASSERT(vol_write(g_vols[VOL].blob, 2 * FAR, UNITS, 'g') == 0);
	CU_ASSERT(vol_flush() == 0);
	CU_ASSERT(g_bs->total_clusters - g_bs->total_data_clusters < MD_CLUSTERS);
	g_far = true;
	neighbour_takes_all();
}

static void
prepare_full_clone(void)
{
	prepare_far_clone();
	neighbour_takes_all();
}

/* The snapshot goes, what it has goes to the volume. */
static int
delete_snapshot(uint32_t vol)
{
	bool on = g_ut_faults.on;
	int rc;

	if (g_vols[vol].id == 0) {
		return 0;
	}
	g_ut_faults.on = false;
	spdk_blob_close(g_vols[vol].blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	g_vols[vol].blob = NULL;
	g_vols[vol].going = true;
	g_half_a_snapshot = true;
	g_ut_faults.on = on;

	g_bserrno = 1;
	spdk_bs_delete_blob(g_bs, g_vols[vol].id, blob_op_complete, NULL);
	rc = wait_done();
	CU_ASSERT(g_vols[VOL].blob->frozen_refcnt == 0);

	g_ut_faults.on = false;
	spdk_bs_open_blob(g_bs, g_vols[vol].id, blob_op_with_handle_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == -ENOENT || (g_bserrno == 0 && rc != 0));
	g_vols[vol].blob = g_bserrno == 0 ? g_blob : NULL;
	g_ut_faults.on = on;
	if (g_vols[vol].blob != NULL) {
		return rc;
	}
	/* another volume may have its name */
	g_vols[vol].id = 0;
	return 0;
}

static int
act_delete_snapshot(void)
{
	return delete_snapshot(SNAPSHOT);
}

static int
act_delete_newer(void)
{
	return delete_snapshot(NEWER);
}

static int
act_copy_on_write(void)
{
	return vol_write(g_vols[VOL].blob, UNITS + 2, 2, 'n');
}

static void
expect_copy_on_write(int rc)
{
	may_be(UNITS + 2, 2, rc == 0 ? "n" : "an", "an");
}

static void
prepare_flush(void)
{
	CU_ASSERT(vol_write(g_vols[VOL].blob, 0, 3 * UNITS, 'n') == 0);
	may_be(0, 3 * UNITS, "n", "an");
}

static void
expect_flush(int rc)
{
	if (rc == 0) {
		may_be(0, 3 * UNITS, "n", "n");
	}
}

/* Its metadata, in more than one page. */
static int
act_sync(void)
{
	static uint8_t value[3000];
	struct spdk_blob *blob = g_vols[VOL].blob;

	CU_ASSERT(spdk_blob_set_xattr(blob, "one", value, sizeof(value)) == 0);
	CU_ASSERT(spdk_blob_set_xattr(blob, "two", value, sizeof(value)) == 0);
	g_bserrno = 1;
	spdk_blob_sync_md(blob, blob_op_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	return g_bserrno;
}

/* A shrink that drops a lost cluster. */
static int
act_shrink(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	g_bserrno = 1;
	spdk_blob_resize(blob, 2, blob_op_complete, NULL);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	if (g_bserrno == 0) {
		g_bserrno = 1;
		spdk_blob_sync_md(blob, blob_op_complete, NULL);
		poll_threads();
		SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
	}
	return g_bserrno;
}

static void
expect_shrink(int rc)
{
	if (rc == 0) {
		CU_ASSERT(g_vols[VOL].blob->num_lost_clusters == 1);
	}
}

/* The other volume deleted: gone for good before its cluster is anybody else's. */
static int
act_delete(void)
{
	bool on = g_ut_faults.on;
	int rc;

	if (g_vols[OTHER].blob != NULL) {
		g_ut_faults.on = false;
		spdk_blob_close(g_vols[OTHER].blob, blob_op_complete, NULL);
		poll_threads();
		CU_ASSERT(g_bserrno == 0);
		g_vols[OTHER].blob = NULL;
		g_ut_faults.on = on;
	}
	g_bserrno = 1;
	spdk_bs_delete_blob(g_bs, g_vols[OTHER].id, blob_op_complete, NULL);
	rc = wait_done();
	if (rc == 0) {
		return 0;
	}
	/* What is left of it: the whole volume, or nothing. */
	g_ut_faults.on = false;
	spdk_bs_open_blob(g_bs, g_vols[OTHER].id, blob_op_with_handle_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0 || g_bserrno == -ENOENT);
	g_vols[OTHER].blob = g_bserrno == 0 ? g_blob : NULL;
	g_ut_faults.on = on;
	return g_bserrno == 0 ? rc : 0;
}

/* The I/O held, and let go. */
static int
act_freeze(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;
	int rc;

	g_bserrno = 1;
	rc = spdk_blob_freeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	if (rc == 0) {
		SPDK_CU_ASSERT_FATAL(g_bserrno <= 0);
		rc = g_bserrno;
	}
	CU_ASSERT(blob->frozen_refcnt == (rc == 0));
	if (rc != 0) {
		return rc;
	}
	g_bserrno = 1;
	rc = spdk_blob_unfreeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	if (rc != 0) {
		/* it is the caller's to ask again */
		CU_ASSERT(rc == -ENOMEM && blob->frozen_refcnt == 1);
		ut_faults_off();
		CU_ASSERT(spdk_blob_unfreeze_io(blob, blob_op_complete, NULL) == 0);
		poll_threads();
	}
	CU_ASSERT(g_bserrno == 0);
	CU_ASSERT(blob->frozen_refcnt == 0);
	return rc;
}

/* A discard: the cluster is no longer this volume's, nor anybody's before it is durable. */
static int
act_trim(void)
{
	return vol_io(g_vols[VOL].blob, SPDK_BLOB_UNMAP, UNITS, UNITS, NULL);
}

static void
expect_trim(int rc)
{
	may_be(UNITS, UNITS, rc == 0 ? "0" : "a0", "a0");
}

static int
act_trim_lost(void)
{
	return vol_io(g_vols[VOL].blob, SPDK_BLOB_UNMAP, 0, UNITS, NULL);
}

/* It gives nothing up: the cluster stays, and stays lost. */
static void
expect_trim_lost(int rc)
{
	CU_ASSERT(spdk_blob_get_cluster_lba(g_vols[VOL].blob, 0) != 0);
}

/* Off its parent: the parent goes with the I/O held. */
static int
act_decouple(void)
{
	struct spdk_io_channel *ch;
	int rc;

	if (g_vols[VOL].blob->parent_id == SPDK_BLOBID_INVALID) {
		return 0;	/* done by the attempt that failed */
	}
	ch = spdk_bs_alloc_io_channel(g_bs);
	g_bserrno = 1;
	spdk_bs_blob_decouple_parent(g_bs, ch, g_vols[VOL].id, blob_op_complete, NULL);
	rc = wait_done();
	spdk_bs_free_io_channel(ch);
	poll_threads();
	CU_ASSERT(g_vols[VOL].blob->frozen_refcnt == 0);
	return rc;
}

static const struct act g_acts[] = {
	{ "move", NULL, act_move, NULL },
	{ "remap", NULL, act_remap, expect_remap },
	{ "lost, the last blocks", prepare_lost_half, act_write_lost_rest, expect_write_lost_rest },
	{ "lost, some blocks", prepare_lost, act_write_lost_part, expect_write_lost_part },
	{ "lost, whole by writev", prepare_lost, act_writev_lost_whole, expect_writev_lost_whole },
	{ "lost, whole by zeroes", prepare_lost, act_zero_lost_whole, expect_zero_lost_whole },
	{ "new cluster, a part", NULL, act_write_new_part, expect_write_new_part },
	{ "new cluster, whole", NULL, act_write_new_whole, expect_write_new_whole },
	{ "copy on write", prepare_snapshot, act_copy_on_write, expect_copy_on_write },
	{ "flush", prepare_flush, vol_flush, expect_flush },
	{ "sync of the metadata", NULL, act_sync, NULL },
	{ "shrink", prepare_lost, act_shrink, expect_shrink },
	{ "delete", NULL, act_delete, NULL },
	{ "freeze", NULL, act_freeze, NULL },
	{ "decouple", prepare_snapshot, act_decouple, NULL },
	{ "snapshot", NULL, act_snapshot, NULL },
	{ "snapshot of a clone", prepare_far_clone, act_snapshot, NULL },
	{ "snapshot, no cluster left", prepare_full, act_snapshot, NULL },
	{ "clone", prepare_snapshot, act_clone, NULL },
	{ "delete a snapshot", prepare_far_clone, act_delete_snapshot, NULL },
	{ "delete the newer snapshot", prepare_two_snapshots, act_delete_newer, NULL },
	{ "delete the older snapshot", prepare_two_snapshots, act_delete_snapshot, NULL },
	{ "delete a snapshot, no cluster left", prepare_full_clone, act_delete_snapshot, NULL },
	{ "trim", NULL, act_trim, expect_trim },
	{ "lost, trimmed", prepare_lost, act_trim_lost, expect_trim_lost },
};

static const struct act *g_act;

/* ── What comes after it ───────────────────────────────────────────── */

enum after {
	/* The power cut */
	AFTER_CUT,
	/* Another volume writes all that is free, then the power cut */
	AFTER_NEIGHBOUR,
	/* The act again, which succeeds; the volume written, flushed, then the power cut */
	AFTER_AGAIN,
	/* As if nothing had failed: the volume written, flushed, then the power cut */
	AFTER_WRITE,
	/* A snapshot, taken or refused, then the power cut */
	AFTER_SNAPSHOT,
	/* A clean stop */
	AFTER_UNLOAD,
	AFTER_NUM,
};

static enum after g_after;
/* Of the I/Os that fail, so many were done all the same: none, the first, all. */
static uint32_t g_num_landing;

/* The device refused a move, then to put the extent back: which one it has, nobody knows. A write
 * could be lost at the next load, so the volume takes none until then. */
static bool
refuses_writes(void)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	if (!blob->data_ro) {
		return false;
	}
	CU_ASSERT(g_bs->replay_at_load);
	CU_ASSERT(vol_write(blob, 0, 1, 'w') == -EPERM);
	return true;
}

static const char *const g_after_names[] = {
	"cut", "neighbour", "again", "write", "snapshot", "unload"
};

static void
expect(int rc)
{
	if (g_act->expect != NULL) {
		g_act->expect(rc);
	}
}

/* The power goes, and comes back: the volumes are what they may be, in each way the device can
 * have kept its last writes. */
static void
power_comes_back(void)
{
	uint32_t cut;

	if (g_bs != NULL) {
		store_drop();
	}
	for (cut = 0; cut < ut_medium_cuts(); cut++) {
		ut_medium_power_on(cut);
		store_load();
		vols_open();
		check_volumes("after a power cut", g_after_cut, true);
		store_drop();
	}
	ut_medium_forget();
	ut_medium_settle();
}

static void
power_cuts(void)
{
	ut_medium_power_off();
	power_comes_back();
}

/* A remap leaves a disk that is gone: until it has moved a cluster, no write to it is acknowledged,
 * so this store, whose device is well, sees none. */
static bool
takes_writes(uint32_t cluster)
{
	struct spdk_blob *blob = g_vols[VOL].blob;

	if (g_act->act == act_remap && !spdk_blob_is_cluster_lost(blob, cluster) &&
	    (cluster == g_remap_clusters[0] || cluster == g_remap_clusters[1])) {
		return false;
	}
	if ((g_act->act == act_snapshot || g_act->act == act_delete_snapshot ||
	     g_act->act == act_delete_newer) && spdk_bs_free_cluster_count(g_bs) >= VOL_CLUSTERS) {
		/* one is left to its parent */
		return cluster != 2;
	}
	/* a new cluster would have the metadata written again */
	return spdk_blob_get_cluster_lba(blob, cluster) != 0;
}

static void
run_act(void)
{
	unsigned int failures = CU_get_number_of_failures();
	uint32_t i;
	int rc;

	store_setup();
	if (g_act->prepare != NULL) {
		g_act->prepare();
	}
	g_medium.num_landing = g_num_landing;
	ut_faults_on();
	rc = g_act->act();
	ut_faults_off();
	/* a close may wait for a request */
	spdk_delay_us(SPDK_SEC_TO_USEC);
	poll_threads();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	expect(rc);
	check_volumes("after the act", g_now, false);

	switch (g_after) {
	case AFTER_NEIGHBOUR:
		neighbour_takes_all();
		check_volumes("beside a neighbour", g_now, false);
		break;
	case AFTER_AGAIN:
		if (refuses_writes()) {
			break;
		}
		CU_ASSERT(g_act->act() == 0);
		expect(0);
		check_volumes("done again", g_now, false);
	/* fallthrough */
	case AFTER_WRITE:
		if (refuses_writes()) {
			break;
		}
		for (i = 0; i < spdk_min(VOL_CLUSTERS, g_vols[VOL].blob->active.num_clusters); i++) {
			if (takes_writes(i)) {
				CU_ASSERT(vol_write(g_vols[VOL].blob, i * UNITS, UNITS, 'w') == 0);
				may_be(i * UNITS, UNITS, "w", "w");
			}
		}
		CU_ASSERT(vol_flush() == 0);
		check_volumes("written", g_now, false);
		CU_ASSERT(spdk_blob_get_num_lost_clusters(g_vols[VOL].blob) == 0);
		break;
	case AFTER_SNAPSHOT:
		(void)act_snapshot();
		check_volumes("with a snapshot", g_now, false);
		break;
	case AFTER_UNLOAD:
		store_restart();
		check_volumes("loaded", g_after_cut, true);
		break;
	default:
		break;
	}
	power_cuts();
	if (CU_get_number_of_failures() != failures) {
		printf("\n  %s, then %s, %" PRIu32 " landing: the act returned %d", g_act->name,
		       g_after_names[g_after], g_num_landing, rc);
	}
}

static void
test_acts(void)
{
	static const uint32_t landing[] = { 0, 1, UINT32_MAX };
	uint64_t n;
	uint32_t i;
	size_t j;

	for (i = 0; i < SPDK_COUNTOF(g_acts); i++) {
		g_act = &g_acts[i];
		if (getenv("UT_ACT") != NULL && strcmp(getenv("UT_ACT"), g_act->name) != 0) {
			continue;
		}
		n = 0;
		for (g_after = 0; g_after < AFTER_NUM; g_after++) {
			for (j = 0; j < SPDK_COUNTOF(landing); j++) {
				if (landing[j] != 1 && (g_after == AFTER_AGAIN || g_after == AFTER_SNAPSHOT ||
							g_after == AFTER_UNLOAD)) {
					continue;
				}
				g_num_landing = landing[j];
				n += ut_each_fault(run_act);
			}
		}
		CU_ASSERT(n > 0);
		printf("\n  %s: %" PRIu64 " faults", g_act->name, n);
	}
}

/* The power went, or goes, in the middle of the act: whatever it says, the snapshots are there or
 * not. */
static void
act_cut_short(void)
{
	spdk_blob_id ids[] = { g_vols[SNAPSHOT].id, g_vols[NEWER].id };
	uint32_t i;

	(void)g_act->act();
	for (i = SNAPSHOT; i <= NEWER; i++) {
		if (g_vols[i].id == 0) {
			g_vols[i].id = ids[i - SNAPSHOT];
		}
	}
}

/* The power goes at each write in its turn: those of the act, those that undo it after a fault, and
 * those of the volume, which writes and discards once the device is well again. */
static void
run_act_cut_short(void)
{
	uint32_t at;

	for (at = 1; ; at++) {
		store_setup();
		if (g_act->prepare != NULL) {
			g_act->prepare();
		}
		g_medium.num_landing = 1;
		g_medium.cut_at = at;
		ut_faults_on();
		act_cut_short();
		ut_faults_off();
		spdk_delay_us(SPDK_SEC_TO_USEC);
		poll_threads();
		if (!g_vols[VOL].blob->data_ro) {
			(void)vol_write(g_vols[VOL].blob, 0, 1, 'w');
			(void)vol_io(g_vols[VOL].blob, SPDK_BLOB_UNMAP, 3 * UNITS, UNITS, NULL);
			may_be(0, 1, "w", "aw");
			may_be(3 * UNITS, UNITS, "n0", "n0");
		}
		if (g_medium.cut_at != 0) {
			/* it was over */
			g_medium.cut_at = 0;
			power_cuts();
			break;
		}
		/* what the act said of them was not durable */
		g_vols[SNAPSHOT].going = g_vols[NEWER].going = true;
		g_half_a_snapshot = true;
		power_comes_back();
	}
}

/* The power goes at this write of the act, then the load that mends that has a fault too: it does
 * what it can, and the next one the rest. */
static uint32_t g_cut_at;

static void
run_load_after_cut(void)
{
	store_setup();
	g_act->prepare();
	g_medium.cut_at = g_cut_at;
	act_cut_short();
	if (g_medium.cut_at != 0 || g_cut_at == 0) {
		/* the act has fewer */
		g_medium.cut_at = 0;
		g_cut_at = 0;
		ut_medium_power_off();
	}
	g_vols[SNAPSHOT].going = g_vols[NEWER].going = true;
	g_half_a_snapshot = true;
	store_drop();
	ut_medium_power_on(1);
	ut_medium_forget();
	ut_medium_settle();

	g_medium.spare_requests = true;	/* as run_load() */
	ut_faults_on();
	g_bs = NULL;
	spdk_bs_load(ut_medium_dev(g_store_blocks), NULL, bs_op_with_handle_complete, NULL);
	poll_threads();
	ut_faults_off();
	g_medium.spare_requests = false;
	spdk_delay_us(SPDK_SEC_TO_USEC);
	poll_threads();
	g_unmended = g_bserrno == 0 && ut_fault_fired();
	if (g_bserrno != 0) {
		CU_ASSERT(g_medium_num_devs == 0);
		store_load();
	}
	vols_open();
	check_volumes("mended", g_after_cut, true);
	if (!g_vols[VOL].blob->data_ro) {
		/* what the volume gives up is the neighbour's at once */
		CU_ASSERT(vol_write(g_vols[VOL].blob, 0, 1, 'w') == 0);
		CU_ASSERT(vol_io(g_vols[VOL].blob, SPDK_BLOB_UNMAP, 3 * UNITS, UNITS, NULL) == 0);
		CU_ASSERT(vol_flush() == 0);
		may_be(0, 1, "w", "w");
		may_be(3 * UNITS, UNITS, "n0", "n0");
		neighbour_takes_all();
	}
	store_restart();
	g_unmended = false;
	CU_ASSERT(!g_vols[VOL].blob->data_ro);
	check_volumes("mended, then loaded", g_after_cut, true);
	power_cuts();
}

static void
test_load_after_cut(void)
{
	uint32_t i, at;

	for (i = 0; i < SPDK_COUNTOF(g_acts); i++) {
		g_act = &g_acts[i];
		if ((g_act->prepare != prepare_far_clone && g_act->prepare != prepare_two_snapshots) ||
		    (getenv("UT_ACT") != NULL && strcmp(getenv("UT_ACT"), g_act->name) != 0)) {
			continue;
		}
		for (at = 1; ; at++) {
			g_cut_at = at;
			CU_ASSERT(ut_each_fault(run_load_after_cut) > 0);
			if (g_cut_at == 0) {
				break;
			}
		}
	}
}

/* A load has all the volumes, or fails and leaves the device to the next one. */
static void
run_clean_load(void)
{
	store_setup();
	vols_close();
	CU_ASSERT(store_unload() == 0);
	ut_medium_settle();

	g_medium.spare_requests = true;	/* as run_load() */
	ut_faults_on();
	g_bs = NULL;
	spdk_bs_load(ut_medium_dev(g_store_blocks), NULL, bs_op_with_handle_complete, NULL);
	poll_threads();
	ut_faults_off();
	g_medium.spare_requests = false;
	if (g_bserrno != 0) {
		CU_ASSERT(g_medium_num_devs == 0);
		store_load();
	}
	vols_open();
	check_volumes("loaded", g_now, true);
	store_restart();
	check_volumes("loaded again", g_now, true);
	store_drop();
	ut_medium_settle();
}

static void
test_clean_load(void)
{
	CU_ASSERT(ut_each_fault(run_clean_load) > 0);
}

/* No page is left for the metadata of one more volume. */
static void
test_clone_without_metadata_page(void)
{
	uint32_t i;

	store_setup();
	prepare_snapshot();
	for (i = 0; ; i++) {
		SPDK_CU_ASSERT_FATAL(i < BLOCKS);
		if (act_clone() != 0) {
			break;
		}
	}
	CU_ASSERT(i > 0 && spdk_bit_array_find_first_clear(g_bs->used_md_pages, 0) == UINT32_MAX);
	check_volumes("no page left", g_now, false);
	store_drop();
	ut_medium_settle();
}

/* On SPDK's own lines, but they are how a volume gets the name of its parent. */
static void
fail_xattrs(bool on)
{
	struct ut_fault_site **i, *s;
	char code[512];

	UT_FAULT_FOREACH_SITE(i, s) {
		ut_fault_source(s, code, sizeof(code));
		if (strstr(s->file, "lib/blob/blobstore.c") != NULL && strstr(code, "xattr") != NULL) {
			/* 0: looked up again */
			s->in_scope = on ? 1 : 0;
		}
	}
}

/* Whatever happens to a snapshot, the volume has its data: what each has moves to the other. */
static void
test_snapshots_cut_short(void)
{
	uint32_t i;

	fail_xattrs(true);
	for (i = 0; i < SPDK_COUNTOF(g_acts); i++) {
		g_act = &g_acts[i];
		if ((g_act->prepare != prepare_far_clone && g_act->prepare != prepare_two_snapshots) ||
		    (getenv("UT_ACT") != NULL && strcmp(getenv("UT_ACT"), g_act->name) != 0)) {
			continue;
		}
		CU_ASSERT(ut_each_fault(run_act_cut_short) > 0);
	}
	fail_xattrs(false);
}

/* ── The store goes, and comes back ────────────────────────────────── */

/* Clusters set aside by a remap, one a discard just gave up. */
static void
store_setup_with_clusters_aside(void)
{
	store_setup();
	prepare_lost();
	CU_ASSERT(act_trim() == 0);
	expect_trim(0);
	CU_ASSERT(vol_flush() == 0);
	may_be(UNITS, UNITS, "0", "0");
}

static void
run_unload(void)
{
	int rc;

	store_setup_with_clusters_aside();
	vols_close();
	ut_faults_on();
	rc = store_unload();
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc != 0 && rc != -EIO) {
		/* It is still there. A device that fails is taken for one that is gone. */
		rc = store_unload();
		CU_ASSERT(rc == 0);
	}
	if (rc == 0) {
		ut_medium_settle();	/* as store_restart() */
	}
	g_bs = NULL;
	power_cuts();
}

static void
run_load(void)
{

	store_setup_with_clusters_aside();
	ut_medium_power_off();
	store_drop();
	ut_medium_power_on(1);
	ut_medium_forget();

	/* The store is not there yet for anybody else to take them. */
	g_medium.spare_requests = true;
	ut_faults_on();
	g_bs = NULL;
	spdk_bs_load(ut_medium_dev(BLOCKS), NULL, bs_op_with_handle_complete, NULL);
	poll_threads();
	ut_faults_off();
	CU_ASSERT(g_bserrno == 0 || ut_fault_fired());
	CU_ASSERT((g_bs != NULL) == (g_bserrno == 0));
	if (g_bs == NULL) {
		CU_ASSERT(g_medium_num_devs == 0);
		store_load();
	}
	vols_open();
	check_volumes("loaded", g_after_cut, true);
	power_cuts();
}

/* A remap that never moved its cluster left it on the list of the lost ones: it goes as the
 * volume opens. */
static void
run_open_with_stale_list(void)
{
	struct spdk_blob *blob;
	uint32_t i;
	int rc = 1;

	store_setup();
	blob = g_vols[VOL].blob;
	CU_ASSERT(blob_lost_add(blob, 0, bs_lba_to_cluster(g_bs, upper_half())) == 0);
	blob->state = SPDK_BLOB_STATE_DIRTY;
	g_bserrno = 1;
	spdk_blob_sync_md(blob, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	vols_close();

	for (i = 0; i < 2 && rc != 0; i++) {
		if (i == 0) {
			ut_faults_on();
		}
		g_blob = NULL;
		spdk_bs_open_blob(g_bs, g_vols[VOL].id, blob_op_with_handle_complete, NULL);
		poll_threads();
		ut_faults_off();
		rc = g_bserrno;
		CU_ASSERT(rc == 0 || (i == 0 && ut_fault_fired()));
	}
	SPDK_CU_ASSERT_FATAL(g_blob != NULL);
	CU_ASSERT(spdk_blob_get_num_lost_clusters(g_blob) == 0);
	CU_ASSERT(g_blob->num_lost_clusters == 0);
	spdk_blob_close(g_blob, blob_op_complete, NULL);
	poll_threads();
	vols_open();
	/* The cluster it named is a new one of the volume's: written, it is not lost. */
	CU_ASSERT(act_move() == 0);
	check_volumes("opened", g_now, false);
	power_cuts();
}

static void
test_unload_load_open(void)
{
	const uint64_t window_bytes = g_bs_recover_md_window_bytes;
	uint32_t i;

	CU_ASSERT(ut_each_fault(run_unload) > 0);
	/* one window, then several */
	for (i = 0; i < 2; i++) {
		CU_ASSERT(ut_each_fault(run_load) > 0);
		g_bs_recover_md_window_bytes = 5 * UT_LBA;
	}
	g_bs_recover_md_window_bytes = window_bytes;
	CU_ASSERT(ut_each_fault(run_open_with_stale_list) > 0);
}

/* ── What no fault is needed for ───────────────────────────────────── */

/* Clusters the store did not have when it set the first one aside: they come back like it, with
 * a clean unload. */
static void
test_quarantine_after_grow(void)
{
	uint64_t num_free;

	store_setup();
	prepare_lost();
	num_free = spdk_bs_free_cluster_count(g_bs);
	g_store_blocks = 2 * BLOCKS;
	g_bs->dev->blockcnt = g_store_blocks;
	g_bserrno = 1;
	spdk_bs_grow_live(g_bs, bs_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	CU_ASSERT(spdk_bs_free_cluster_count(g_bs) == num_free + CLUSTERS);
	num_free = spdk_bs_free_cluster_count(g_bs);

	/* The volume's clusters are now among the new ones, and leave them. */
	g_remap_clusters[0] = 1;
	CU_ASSERT(act_remap() == 0);
	CU_ASSERT(act_remap() == 0);
	g_remap_clusters[0] = 0;
	may_be(0, 3 * UNITS, "!", "!");
	CU_ASSERT(spdk_bs_free_cluster_count(g_bs) == num_free - 4);
	CU_ASSERT(!g_bs->replay_at_load);
	check_volumes("grown", g_now, false);

	store_restart();
	/* two set aside before it grew, four since */
	CU_ASSERT(spdk_bs_free_cluster_count(g_bs) == num_free + 2);
	check_volumes("loaded", g_after_cut, true);
	power_cuts();
}

/* A move, and an allocation on the same extent page, written one after the other: the device may
 * do last the older of two writes in flight, and forget the move. */
static void
test_move_waits_for_its_extent_page(void)
{
	/* of the second extent page */
	const uint64_t moved = SPDK_EXTENTS_PER_EP + 8, allocated = moved + 1;
	struct spdk_blob *blob;
	uint64_t old_lba, new_lba;
	uint32_t extent_page;

	if (!g_use_extent_table) {
		return;
	}
	store_setup();
	blob = g_vols[VOL].blob;
	g_bserrno = 1;
	spdk_blob_resize(blob, allocated + 1, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	CU_ASSERT(vol_write(blob, moved * UNITS, UNITS, 'm') == 0);
	extent_page = *bs_cluster_to_extent_page(blob, moved);
	old_lba = spdk_blob_get_cluster_lba(blob, moved);
	new_lba = claim();
	ut_medium_move(new_lba, old_lba, UNITS);

	g_medium.hold_lba = bs_md_page_to_lba(g_bs, extent_page);
	set_thread(1);
	memset(g_buf, 'n', UNITS * UT_LBA);
	spdk_blob_io_write(blob, g_ch, g_buf, allocated * UNITS, UNITS, blob_op_complete, NULL);
	poll_threads();
	set_thread(0);
	g_bserrno = 1;
	CU_ASSERT(spdk_blob_relocate_commit(blob, moved, old_lba, new_lba, blob_op_complete, NULL) == 0);
	poll_threads();
	CU_ASSERT(ut_medium_release() == 1);
	CU_ASSERT(wait_done() == 0);

	store_restart();
	blob = g_vols[VOL].blob;
	CU_ASSERT(spdk_blob_get_cluster_lba(blob, moved) == new_lba);
	CU_ASSERT(vol_io(blob, SPDK_BLOB_READ, moved * UNITS, UNITS, g_buf) == 0);
	CU_ASSERT(block_reads(g_buf) == 'm');
	CU_ASSERT(vol_io(blob, SPDK_BLOB_READ, allocated * UNITS, UNITS, g_buf) == 0);
	CU_ASSERT(block_reads(g_buf) == 'n');
	check_volumes("loaded", g_now, true);
	power_cuts();
}

/* Every window of whole clusters, past the end of the store too. */
static void
test_allocated_clusters_in_range(void)
{
	uint32_t from, to, i;
	uint64_t expected;

	store_setup();
	for (from = 0; from <= CLUSTERS; from++) {
		for (to = from; to <= CLUSTERS + 2; to++) {
			expected = 0;
			for (i = from; i < spdk_min(to, CLUSTERS); i++) {
				expected += spdk_bit_pool_is_allocated(g_bs->used_clusters, i);
			}
			CU_ASSERT(spdk_bs_count_allocated_clusters_in_lba_range(g_bs, from * UNITS,
					(to - from) * UNITS) == expected);
		}
	}
	CU_ASSERT(spdk_bs_count_allocated_clusters_in_lba_range(g_bs, 0, BLOCKS) ==
		  g_bs->total_clusters - spdk_bs_free_cluster_count(g_bs));
	store_drop();
	ut_medium_settle();
}

/* ── A map changed while I/O that went through it is in flight ─────── */

static int g_op_rc, g_write_rc, g_next_rc;

static void
rc_done(void *cb_arg, int bserrno)
{
	*(int *)cb_arg = bserrno;
}

static void
op_with_id_done(void *cb_arg, spdk_blob_id id, int bserrno)
{
	g_op_rc = bserrno;
}

static void
write_start(uint32_t vol, uint64_t unit, uint64_t num, char c, int *rc)
{
	static uint8_t bufs[26][2 * UT_LBA];

	SPDK_CU_ASSERT_FATAL(num <= 2);
	memset(bufs[c - 'a'], c, num * UT_LBA);
	*rc = 1;
	set_thread(1);
	spdk_blob_io_write(g_vols[vol].blob, g_ch, bufs[c - 'a'], unit, num, rc_done, rc);
	poll_threads();
	set_thread(0);
}

static void
snapshot_start(void)
{
	spdk_bs_create_snapshot(g_bs, g_vols[VOL].id, NULL, op_with_id_done, NULL);
}

static void
prepare_clone(void)
{
	prepare_snapshot();
	spdk_blob_close(g_vols[SNAPSHOT].blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	g_vols[SNAPSHOT].blob = NULL;
}

static void
snapshot_delete_start(void)
{
	spdk_bs_delete_blob(g_bs, g_vols[SNAPSHOT].id, rc_done, &g_op_rc);
	g_vols[SNAPSHOT].id = 0;
}

static void
shrunk(void *cb_arg, int bserrno)
{
	CU_ASSERT(bserrno == 0);
	spdk_blob_sync_md(g_vols[VOL].blob, rc_done, &g_op_rc);
}

static void
shrink_start(void)
{
	spdk_blob_resize(g_vols[VOL].blob, 2, shrunk, NULL);
}

static struct spdk_io_channel *g_md_ch;
static struct spdk_blob_inflate_step g_step;
static uint64_t g_steps_copied;

static void
decouple_start(void)
{
	spdk_bs_blob_decouple_parent(g_bs, g_md_ch, g_vols[VOL].id, rc_done, &g_op_rc);
}

static void
inflate_start(void)
{
	spdk_bs_inflate_blob(g_bs, g_md_ch, g_vols[VOL].id, rc_done, &g_op_rc);
}

static void
inflate_step(void *cb_arg, int bserrno)
{
	g_steps_copied += g_step.copied;
	if (bserrno != 0 || g_step.complete) {
		g_op_rc = bserrno;
		return;
	}
	spdk_bs_inflate_blob_step(g_bs, g_md_ch, g_vols[VOL].id, &g_step, inflate_step, NULL);
}

static void
inflate_steps_start(void)
{
	memset(&g_step, 0, sizeof(g_step));
	g_step.max_clusters = 1;
	g_steps_copied = 0;
	inflate_step(NULL, 0);
}

/* What is in flight when the operation comes, held by the device: a write in place, the first part of
 * one over two clusters, the clearing of a new cluster, the metadata that gives it to the volume, a
 * discard. */
enum held { HELD_WRITE, HELD_SPLIT, HELD_CLEARING, HELD_EXTENT, HELD_DISCARD, HELD_NUM };

static void
run_map_change(void (*prepare)(void), void (*start)(void), enum held held)
{
	const uint64_t unit = held == HELD_DISCARD ? UNITS : held == HELD_SPLIT ? 3 * UNITS - 1 :
			      (held == HELD_WRITE ? 2 : 3) * UNITS;
	const bool shrinks = start == shrink_start;
	struct spdk_blob *blob;
	uint32_t *extent_page;

	store_setup();
	if (prepare != NULL) {
		prepare();
	}
	g_md_ch = spdk_bs_alloc_io_channel(g_bs);
	blob = g_vols[VOL].blob;
	extent_page = g_use_extent_table ? bs_cluster_to_extent_page(blob, 0) : NULL;
	switch (held) {
	case HELD_WRITE:
	case HELD_SPLIT:
		/* in the clone, once it has the clusters */
		CU_ASSERT(vol_write(blob, 2 * UNITS + 1, 1, 'm') == 0);
		may_be(2 * UNITS + 1, 1, "m", "am");
		g_medium.hold_lba = spdk_blob_get_cluster_lba(blob, 2) + unit % UNITS;
		break;
	case HELD_CLEARING:
		g_medium.hold_lba = bs_cluster_to_lba(g_bs,
						      spdk_bit_pool_find_first_free_from(g_bs->used_clusters, 0));
		break;
	case HELD_DISCARD:
		g_medium.hold_lba = spdk_blob_get_cluster_lba(blob, 1);
		break;
	default:
		g_medium.hold_lba = bs_md_page_to_lba(g_bs, extent_page == NULL ? bs_blobid_to_page(blob->id) :
						      *extent_page != 0 ? *extent_page :
						      spdk_bit_array_find_first_clear(g_bs->used_md_pages, 1));
		break;
	}
	if (held == HELD_DISCARD) {
		g_write_rc = 1;
		set_thread(1);
		spdk_blob_io_unmap(blob, g_ch, UNITS, UNITS, rc_done, &g_write_rc);
		poll_threads();
		set_thread(0);
		may_be(UNITS, UNITS, "0", "a0");
	} else {
		write_start(VOL, unit, held == HELD_SPLIT ? 2 : 1, 'n', &g_write_rc);
		may_be(unit, held == HELD_SPLIT ? 2 : 1, "n", "0an");
	}
	CU_ASSERT(g_write_rc == 1 && !TAILQ_EMPTY(&g_medium.held));

	g_op_rc = 1;
	start();
	poll_threads();
	CU_ASSERT(g_op_rc == 1);
	/* The volume waits, nobody else does. */
	write_start(VOL, unit + 4 - unit % UNITS, 1, 'o', &g_next_rc);
	may_be(unit + 4 - unit % UNITS, 1, "o", "0ao");
	CU_ASSERT(vol_write(g_vols[NEIGHBOUR].blob, 1, 1, 'c') == 0);
	spdk_bs_create_snapshot(g_bs, g_vols[NEIGHBOUR].id, NULL, blob_op_with_id_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	if (shrinks) {
		neighbour_takes_all();
	}

	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	CU_ASSERT(g_op_rc == 0);
	CU_ASSERT(g_write_rc == 0);
	CU_ASSERT(g_next_rc == (shrinks ? -EINVAL : 0));
	if (shrinks) {
		/* Its clusters are the neighbour's now. */
		CU_ASSERT(vol_write(g_vols[NEIGHBOUR].blob, g_neighbour_has * UNITS, UNITS, 'c') == 0);
		g_neighbour_has++;
	}
	spdk_bs_free_io_channel(g_md_ch);
	check_volumes("changed", g_now, false);
	store_restart();
	check_volumes("loaded", g_now, true);
	power_cuts();
}

static void
test_map_change_waits_for_io_in_flight(void)
{
	enum held held;

	for (held = 0; held < HELD_NUM; held++) {
		run_map_change(NULL, snapshot_start, held);
		run_map_change(NULL, inflate_start, held);
		run_map_change(NULL, inflate_steps_start, held);
		if (held != HELD_DISCARD) {
			/* a clone keeps the clusters discarded */
			run_map_change(prepare_clone, snapshot_delete_start, held);
			run_map_change(prepare_snapshot, decouple_start, held);
		}
	}
	run_map_change(NULL, shrink_start, HELD_WRITE);
}

/* The memory runs out while a volume is held, for the calls of upstream too. It is let go all the same. */
static void
test_volume_held_without_memory(void)
{
	struct ut_fault_lines *fork = g_ut_faults.fork;
	struct spdk_blob *blob;

	store_setup();
	blob = g_vols[VOL].blob;
	g_medium.hold_lba = spdk_blob_get_cluster_lba(blob, 0);
	write_start(VOL, 0, 1, 'n', &g_write_rc);
	may_be(0, 1, "n", "an");
	g_op_rc = 1;
	spdk_blob_resize(blob, 3, rc_done, &g_op_rc);
	poll_threads();
	CU_ASSERT(g_write_rc == 1 && g_op_rc == 1 && blob->frozen_refcnt == 1);

	g_ut_faults.fork = NULL;
	g_ut_faults.mode = UT_FAULT_FROM_THEN_ON;
	g_ut_faults.at = 1;
	ut_faults_on();
	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	ut_faults_off();
	g_ut_faults.at = 0;
	g_ut_faults.fork = fork;
	CU_ASSERT(g_write_rc == 0 && g_op_rc == 0);
	CU_ASSERT(blob->frozen_refcnt == 0);
	CU_ASSERT(vol_write(blob, 1, 1, 'o') == 0);
	may_be(1, 1, "o", "ao");
	check_volumes("shrunk", g_now, false);
	power_cuts();
}

/* A volume held twice, by a resize and by the parent it gets back: the I/O waits for both to end, and is
 * sent once. */
static void
test_volume_held_twice(void)
{
	struct spdk_blob *blob;

	store_setup();
	blob = g_vols[VOL].blob;
	blob_freeze_io(blob, blob_op_complete, NULL);
	blob_freeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	write_start(VOL, 0, 1, 'n', &g_write_rc);
	write_start(VOL, 0, 1, 'o', &g_next_rc);
	blob_unfreeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_write_rc == 1 && g_next_rc == 1);
	/* held again before a channel has let anything go */
	blob_unfreeze_io(blob, blob_op_complete, NULL);
	blob_freeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_write_rc == 1 && g_next_rc == 1);
	blob_unfreeze_io(blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_write_rc == 0 && g_next_rc == 0);
	may_be(0, 1, "o", "ano");
	check_volumes("let go", g_now, false);
	power_cuts();
}

/* First writes to more clusters than a channel allocates at once. A cluster that cannot be cleared fails
 * the writes to it, and no other: its turn is that of the next. */
static void
test_first_writes_side_by_side(void)
{
	static uint8_t buf[UT_LBA];
	struct spdk_blob *blob;
	int rcs[BS_MAX_CLUSTER_ALLOCS + 2], again[SPDK_COUNTOF(rcs)];
	uint32_t i, unit;

	store_setup();
	blob = g_vols[NEIGHBOUR].blob;
	g_medium.fail_lba = bs_cluster_to_lba(g_bs,
					      spdk_bit_pool_find_first_free_from(g_bs->used_clusters, 0));
	g_medium.hold_zeroes = true;
	memset(buf, 'c', sizeof(buf));
	set_thread(1);
	for (i = 0; i < SPDK_COUNTOF(rcs); i++) {
		rcs[i] = again[i] = 1;
		unit = (g_neighbour_has + i) * UNITS;
		spdk_blob_io_write(blob, g_ch, buf, unit, 1, rc_done, &rcs[i]);
		spdk_blob_io_write(blob, g_ch, buf, unit + 1, 1, rc_done, &again[i]);
	}
	poll_threads();
	set_thread(0);
	for (i = 0; i < SPDK_COUNTOF(rcs); i++) {
		CU_ASSERT(rcs[i] == (i == 0 ? -EIO : 1) && again[i] == rcs[i]);
	}
	CU_ASSERT(ut_medium_release() == BS_MAX_CLUSTER_ALLOCS);
	poll_threads();
	for (i = 1; i < SPDK_COUNTOF(rcs); i++) {
		CU_ASSERT(rcs[i] == 0 && again[i] == 0);
	}

	CU_ASSERT(vol_write(blob, g_neighbour_has * UNITS, UNITS, 'c') == 0);
	for (i = 1; i < SPDK_COUNTOF(rcs); i++) {
		CU_ASSERT(vol_write(blob, (g_neighbour_has + i) * UNITS + 2, UNITS - 2, 'c') == 0);
	}
	g_neighbour_has += SPDK_COUNTOF(rcs);
	check_volumes("written", g_now, false);
	CU_ASSERT(vol_flush() == 0);
	power_cuts();
}

/* The I/O of every thread reads the maps, 8 bytes per cluster: writing the metadata copies neither, nor
 * does it put another in its place, for a shrink is written with the I/O going on. */
static void
resize_and_sync(uint64_t num_clusters)
{
	g_bserrno = 1;
	spdk_blob_resize(g_vols[VOL].blob, num_clusters, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
	g_bserrno = 1;
	spdk_blob_sync_md(g_vols[VOL].blob, blob_op_complete, NULL);
	CU_ASSERT(wait_done() == 0);
}

static void
test_maps_stay_where_they_are(void)
{
	/* the first of a second extent page */
	const uint64_t last = SPDK_EXTENTS_PER_EP;
	struct spdk_blob *blob;
	uint64_t *clusters;
	uint32_t *extent_pages;

	store_setup();
	prepare_snapshot();
	blob = g_vols[VOL].blob;
	resize_and_sync(last + 1);
	clusters = blob->active.clusters;
	extent_pages = blob->active.extent_pages;
	CU_ASSERT(vol_write(blob, 3 * UNITS, 1, 'n') == 0);
	may_be(3 * UNITS, 1, "n", "n");
	CU_ASSERT(vol_write(blob, last * UNITS, 1, 'n') == 0);
	spdk_blob_sync_md(blob, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	CU_ASSERT(blob->active.clusters == clusters && blob->active.extent_pages == extent_pages);
	resize_and_sync(VOL_CLUSTERS);
	CU_ASSERT(blob->active.clusters == clusters && blob->active.extent_pages == extent_pages);
	check_volumes("shrunk", g_now, false);

	/* Of what a shrink dropped, nothing comes back. */
	resize_and_sync(last + 1);
	CU_ASSERT(spdk_blob_get_cluster_lba(blob, last) == 0);
	CU_ASSERT(vol_io(blob, SPDK_BLOB_READ, last * UNITS, 1, g_buf) == 0);
	CU_ASSERT(block_reads(g_buf) == '0');
	CU_ASSERT(vol_flush() == 0);
	check_volumes("synced", g_now, false);
	power_cuts();
}

/* An inflation copies through the channel of a thread that has a first write of its own under way. */
static void
run_copy_beside_first_write(void (*start)(void))
{
	static uint8_t buf[UT_LBA];

	store_setup();
	prepare_snapshot();
	g_md_ch = spdk_bs_alloc_io_channel(g_bs);
	g_medium.hold_lba = bs_cluster_to_lba(g_bs,
					      spdk_bit_pool_find_first_free_from(g_bs->used_clusters, 0));
	memset(buf, 'n', sizeof(buf));
	g_write_rc = g_op_rc = 1;
	spdk_blob_io_write(g_vols[VOL].blob, g_md_ch, buf, 3 * UNITS, 1, rc_done, &g_write_rc);
	may_be(3 * UNITS, 1, "n", "0n");
	start();
	poll_threads();
	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	CU_ASSERT(g_write_rc == 0 && g_op_rc == 0);
	spdk_bs_free_io_channel(g_md_ch);
	check_volumes("copied", g_now, false);
	power_cuts();
}

static void
test_copy_beside_first_write(void)
{
	run_copy_beside_first_write(decouple_start);
	run_copy_beside_first_write(inflate_start);
	run_copy_beside_first_write(inflate_steps_start);
}

/* A step waits for its turn when the channel already allocates all it can. It says how many clusters it
 * copied, not how many times it tried. */
static void
test_inflate_step_counts_once(void)
{
	static uint8_t buf[UT_LBA];
	uint32_t i;

	store_setup();
	prepare_snapshot();
	g_md_ch = spdk_bs_alloc_io_channel(g_bs);
	g_medium.hold_zeroes = true;
	memset(buf, 'c', sizeof(buf));
	for (i = 0; i < BS_MAX_CLUSTER_ALLOCS; i++) {
		spdk_blob_io_write(g_vols[NEIGHBOUR].blob, g_md_ch, buf, (g_neighbour_has + i) * UNITS, 1,
				   rc_done, &g_write_rc);
	}
	g_op_rc = 1;
	inflate_steps_start();
	poll_threads();
	CU_ASSERT(g_op_rc == 1);
	CU_ASSERT(ut_medium_release() == BS_MAX_CLUSTER_ALLOCS);
	poll_threads();
	CU_ASSERT(g_write_rc == 0 && g_op_rc == 0);
	CU_ASSERT(g_steps_copied == VOL_CLUSTERS);
	spdk_bs_free_io_channel(g_md_ch);
	check_volumes("inflated", g_now, false);
	power_cuts();
}

static void
moved(void *cb_arg, int bserrno)
{
	CU_ASSERT(bserrno == 0);
	g_next_rc = 0;
}

/* The volume grown is written to the device, and at the same time a first write, a discard or a move
 * writes the same extent page. The device may do last the older of two writes in flight: a cluster
 * written and flushed would be gone, one given up would have two owners, and a page without the new
 * clusters does not load. */
enum beside_growth { FIRST_WRITE, DISCARD, MOVE };

static void
run_growth_beside(enum beside_growth what)
{
	struct spdk_blob *blob;
	uint64_t lba, old_lba;

	store_setup();
	blob = g_vols[VOL].blob;
	old_lba = spdk_blob_get_cluster_lba(blob, 0);
	lba = claim();
	ut_medium_move(lba, old_lba, UNITS);
	g_medium.hold_lba = bs_md_page_to_lba(g_bs, *bs_cluster_to_extent_page(blob, 0));
	g_op_rc = g_next_rc = 1;
	if (what == MOVE) {
		CU_ASSERT(spdk_blob_relocate_commit(blob, 0, old_lba, lba, moved, NULL) == 0);
		poll_threads();
	} else {
		spdk_blob_release_cluster_lba(blob, lba);
	}
	g_bserrno = 1;
	spdk_blob_resize(blob, 2 * VOL_CLUSTERS, blob_op_complete, NULL);
	poll_threads();
	CU_ASSERT(g_bserrno == 0);
	spdk_blob_sync_md(blob, rc_done, &g_op_rc);
	poll_threads();
	if (what == FIRST_WRITE) {
		write_start(VOL, 3 * UNITS, 1, 'n', &g_next_rc);
		may_be(3 * UNITS, 1, "n", "n");
	} else if (what == DISCARD) {
		set_thread(1);
		spdk_blob_io_unmap(blob, g_ch, UNITS, UNITS, rc_done, &g_next_rc);
		poll_threads();
		set_thread(0);
		may_be(UNITS, UNITS, "0", "0");
	}
	CU_ASSERT(g_op_rc == 1 && g_next_rc == 1);
	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	CU_ASSERT(g_op_rc == 0 && g_next_rc == 0);
	check_volumes("grown", g_now, false);
	store_restart();
	CU_ASSERT(spdk_blob_get_num_clusters(g_vols[VOL].blob) == 2 * VOL_CLUSTERS);
	check_volumes("loaded", g_now, true);
	power_cuts();
}

static void
test_growth_waits_for_its_extent_page(void)
{
	if (g_use_extent_table) {
		run_growth_beside(FIRST_WRITE);
		run_growth_beside(DISCARD);
		run_growth_beside(MOVE);
	}
}

/* Two writes to a cluster the volume does not have, from two threads: neither is acknowledged before
 * the extent is written, or a flush would cover the write and not the extent. */
static void
run_write_waits_for_extent(void (*prepare)(void))
{
	static uint8_t buf[UT_LBA];
	struct spdk_io_channel *ch;
	uint32_t extent_page;

	store_setup();
	if (prepare != NULL) {
		prepare();
	}
	ch = spdk_bs_alloc_io_channel(g_bs);
	extent_page = *bs_cluster_to_extent_page(g_vols[VOL].blob, 3);
	g_medium.hold_lba = bs_md_page_to_lba(g_bs, extent_page != 0 ? extent_page :
					      spdk_bit_array_find_first_clear(g_bs->used_md_pages, 1));
	write_start(VOL, 3 * UNITS, 1, 'n', &g_write_rc);
	memset(buf, 'o', sizeof(buf));
	g_next_rc = 1;
	spdk_blob_io_write(g_vols[VOL].blob, ch, buf, 3 * UNITS + 4, 1, rc_done, &g_next_rc);
	poll_threads();
	CU_ASSERT(g_write_rc == 1 && g_next_rc == 1);
	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	CU_ASSERT(g_write_rc == 0 && g_next_rc == 0);
	CU_ASSERT(vol_flush() == 0);
	may_be(3 * UNITS, 1, "n", "n");
	may_be(3 * UNITS + 4, 1, "o", "o");
	spdk_bs_free_io_channel(ch);
	check_volumes("written", g_now, false);
	power_cuts();
}

static void
test_write_waits_for_its_extent(void)
{
	if (g_use_extent_table) {
		run_write_waits_for_extent(NULL);
		run_write_waits_for_extent(prepare_snapshot);
	}
}

/* A cluster discarded with a write to it still in flight: another volume gets it once that write has
 * ended, and finds there what it writes itself. */
static void
test_discarded_cluster_waits_for_io_in_flight(void)
{
	struct spdk_blob *blob;
	uint64_t lba;

	store_setup();
	blob = g_vols[VOL].blob;
	lba = spdk_blob_get_cluster_lba(blob, 1);
	g_medium.hold_lba = lba;
	write_start(VOL, UNITS, 1, 'n', &g_write_rc);
	CU_ASSERT(g_write_rc == 1 && !TAILQ_EMPTY(&g_medium.held));
	g_medium.hold_lba = 0;
	CU_ASSERT(vol_io(blob, SPDK_BLOB_UNMAP, UNITS, UNITS, NULL) == 0);
	may_be(UNITS, UNITS, "0", "an0");
	spdk_delay_us(BS_FREED_CLUSTERS_FLUSH_PERIOD_US);
	poll_threads();

	/* The neighbour takes all the others, then wants that one. */
	for (; g_bs->num_free_clusters > 0; g_neighbour_has++) {
		CU_ASSERT(vol_write(g_vols[NEIGHBOUR].blob, g_neighbour_has * UNITS, UNITS, 'c') == 0);
	}
	write_start(NEIGHBOUR, g_neighbour_has * UNITS, 1, 'c', &g_next_rc);
	CU_ASSERT(g_next_rc == 1);
	CU_ASSERT(ut_medium_release() == 1);
	poll_threads();
	CU_ASSERT(g_write_rc == 0 && g_next_rc == 0);
	CU_ASSERT(spdk_blob_get_cluster_lba(g_vols[NEIGHBOUR].blob, g_neighbour_has) == lba);
	CU_ASSERT(vol_write(g_vols[NEIGHBOUR].blob, g_neighbour_has * UNITS + 1, UNITS - 1, 'c') == 0);
	g_neighbour_has++;
	check_volumes("after the write", g_now, false);
	CU_ASSERT(vol_flush() == 0);
	power_cuts();
}

/* A cluster that comes without an extent page, to a volume that has none for it: refused, whatever led
 * there. Page 0 is the root of the first volume of the store. */
static void
test_no_extent_page_at_0(void)
{
	static struct spdk_blob_md_page page;
	struct spdk_blob *blob;
	uint32_t cluster;

	if (!g_use_extent_table) {
		return;
	}
	store_setup();
	prepare_snapshot();
	CU_ASSERT(bs_blobid_to_page(g_vols[VOL].id) == 0);
	blob = g_vols[VOL].blob;
	cluster = bs_lba_to_cluster(g_bs, claim());
	g_bserrno = 1;
	CU_ASSERT(blob_insert_cluster_on_md_thread(blob, 3, cluster, 0, &page, blob_op_complete, NULL) == 0);
	poll_threads();
	CU_ASSERT(g_bserrno == -EIO);
	CU_ASSERT(spdk_blob_get_cluster_lba(blob, 3) == 0);
	check_volumes("refused", g_now, false);
	power_cuts();
}

/* ── A clone read past the end of its parent, in a memory domain ───── */

#define PARENT_UNITS	(VOL_CLUSTERS * UNITS)

static int g_dev_rc;

static void
dev_read_done(struct spdk_io_channel *channel, void *cb_arg, int bserrno)
{
	g_dev_rc = bserrno;
}

static void
run_read_past_parent(void)
{
	struct spdk_blob_ext_io_opts opts = {
		.size = sizeof(opts), .memory_domain = (struct spdk_memory_domain *)0xd0,
	};
	/* The last three blocks of the parent and four after it, in three parts of which the second
	 * has both. The I/Os of a volume stop at the end of a cluster, as the parent does: only its
	 * device is asked for that. */
	static uint8_t buf[7 * UT_LBA];
	struct iovec iov[3] = {
		{ buf, 2 * UT_LBA }, { buf + 2 * UT_LBA, 3 * UT_LBA }, { buf + 5 * UT_LBA, 2 * UT_LBA },
	};
	struct spdk_bs_dev_cb_args cb_args = { .cb_fn = dev_read_done };
	struct spdk_bs_dev *parent;
	uint32_t i, attempt;

	store_setup();
	CU_ASSERT(vol_write(g_vols[VOL].blob, PARENT_UNITS - UNITS, UNITS, 'p') == 0);
	prepare_snapshot();
	parent = g_vols[VOL].blob->back_bs_dev;
	CU_ASSERT(parent->blockcnt == PARENT_UNITS);
	set_thread(1);
	cb_args.channel = g_ch;
	for (attempt = 0; attempt < 2; attempt++) {
		memset(buf, 'S', sizeof(buf));
		g_dev_rc = 1;
		if (attempt == 0) {
			ut_faults_on();
		}
		parent->readv_ext(parent, g_ch, iov, 3, PARENT_UNITS - 3, 7, &cb_args, &opts);
		poll_threads();
		ut_faults_off();
		CU_ASSERT(g_dev_rc == 0 || (attempt == 0 && ut_fault_fired() && g_dev_rc < 0));
		if (g_dev_rc != 0) {
			continue;
		}
		for (i = 0; i < 7; i++) {
			CU_ASSERT(block_reads(buf + i * UT_LBA) == (i < 3 ? 'p' : '0'));
		}
	}
	set_thread(0);
	store_drop();
	ut_medium_settle();
}

static void
test_read_past_parent(void)
{
	CU_ASSERT(ut_each_fault(run_read_past_parent) > 0);
}

/* ── Every fault point of the series was failed ────────────────────── */

static void
test_no_site_missed(void)
{
	printf("\n");
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	static int (*const configs[])(void) = {
		ut_setup_config_nocopy_noextent, ut_setup_config_nocopy_extent
	};
	static const char *const names[] = { "blob_faults_noextent", "blob_faults_extent" };
	CU_pSuite suite = NULL;
	unsigned int failures;
	size_t i;

	g_ut_faults.files = g_scope;
	ut_faults_fork_only();
	CU_initialize_registry();
	for (i = 0; i < SPDK_COUNTOF(configs); i++) {
		suite = CU_add_suite(names[i], configs[i], NULL);
		CU_ADD_TEST(suite, test_acts);
		CU_ADD_TEST(suite, test_snapshots_cut_short);
		CU_ADD_TEST(suite, test_load_after_cut);
		CU_ADD_TEST(suite, test_clean_load);
		CU_ADD_TEST(suite, test_clone_without_metadata_page);
		CU_ADD_TEST(suite, test_unload_load_open);
		CU_ADD_TEST(suite, test_quarantine_after_grow);
		CU_ADD_TEST(suite, test_move_waits_for_its_extent_page);
		CU_ADD_TEST(suite, test_allocated_clusters_in_range);
		CU_ADD_TEST(suite, test_map_change_waits_for_io_in_flight);
		CU_ADD_TEST(suite, test_volume_held_without_memory);
		CU_ADD_TEST(suite, test_volume_held_twice);
		CU_ADD_TEST(suite, test_first_writes_side_by_side);
		CU_ADD_TEST(suite, test_maps_stay_where_they_are);
		CU_ADD_TEST(suite, test_copy_beside_first_write);
		CU_ADD_TEST(suite, test_inflate_step_counts_once);
		CU_ADD_TEST(suite, test_growth_waits_for_its_extent_page);
		CU_ADD_TEST(suite, test_write_waits_for_its_extent);
		CU_ADD_TEST(suite, test_discarded_cluster_waits_for_io_in_flight);
		CU_ADD_TEST(suite, test_no_extent_page_at_0);
		CU_ADD_TEST(suite, test_read_past_parent);
	}
	CU_ADD_TEST(suite, test_no_site_missed);

	if (getenv("UT_FAULTS_VERBOSE") == NULL) {
		/* each failure has its line, by the thousand */
		spdk_log_set_print_level(SPDK_LOG_DISABLED);
	}
	allocate_threads(2);
	set_thread(0);
	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	free_threads();

	return failures;
}
