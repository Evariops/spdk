/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

#include "bdev/ut/ut_ramdisk.h"

/* A test may make the module's next allocation fail. */
static bool g_fail_malloc;

static void *
ut_failable_malloc(size_t size)
{
	return g_fail_malloc ? NULL : malloc(size);
}

static void *
ut_failable_calloc(size_t num, size_t size)
{
	return g_fail_malloc ? NULL : calloc(num, size);
}

#define malloc(size) ut_failable_malloc(size)
#define calloc(num, size) ut_failable_calloc(num, size)
#include "bdev/cbt/vbdev_cbt.c"
#undef malloc
#undef calloc
/* The proofs of epoch_close(consumed) are the raid module's own. */
#include "bdev/raid/bdev_raid_outcomes.c"

/* 64 KiB chunks of 4 KiB blocks: 16 blocks a chunk. */
#define CHUNK		16
#define NUM_CHUNKS	256
/* The device ends in the middle of a chunk. */
#define NUM_BLOCKS	(NUM_CHUNKS * CHUNK - 5)

static struct ut_disk *g_base, *g_target;
static struct ut_host g_host;
static struct cbt_rebuild_result g_result;
static int g_rebuilds_done;

static void
rebuild_done(void *ctx, const struct cbt_rebuild_result *result)
{
	g_result = *result;
	g_rebuilds_done++;
}

static int
rebuild_start(const char *epoch_id, uint64_t mb_sec, uint32_t qd)
{
	return bdev_cbt_partial_rebuild("cbt0", epoch_id, "target", NULL, mb_sec, qd,
					rebuild_done, NULL);
}

/* A cbt over a disk of old content, and a target as the member left it. */
static void
cbt_setup(void)
{
	ut_setup();
	g_base = ut_disk_create("base", NUM_BLOCKS);
	g_target = ut_disk_create("target", NUM_BLOCKS);
	ut_fill(g_base, 0, NUM_BLOCKS, 'o');
	ut_fill(g_target, 0, NUM_BLOCKS, 'o');
	SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	poll_threads();
	ut_host_open(&g_host, "cbt0", true);
	memset(&g_result, 0, sizeof(g_result));
	g_rebuilds_done = 0;
}

static void
cbt_deleted(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static void
cbt_forget_rebuilds(void)
{
	/* The registry's collector forgets finished rebuilds a minute later. */
	spdk_delay_us(2 * CBT_REBUILD_GC_DELAY_US);
	poll_threads();
	CU_ASSERT(TAILQ_EMPTY(&g_rebuild_registry));
}

static void
cbt_teardown(void)
{
	int rc = -EINPROGRESS;

	cbt_forget_rebuilds();
	ut_host_close(&g_host);
	bdev_cbt_delete_disk("cbt0", cbt_deleted, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	CU_ASSERT(TAILQ_EMPTY(&g_cbt_nodes));
	CU_ASSERT(TAILQ_EMPTY(&g_bdev_names));
	ut_disk_free(g_base);
	ut_disk_free(g_target);
	ut_teardown();
}

static struct vbdev_cbt *
cbt0(void)
{
	return cbt_find_by_name("cbt0");
}

static bool
live_dirty(uint64_t chunk)
{
	return cbt0()->bitmap[chunk / 64] >> (chunk % 64) & 1;
}

static uint64_t
live_count(void)
{
	return cbt_popcount_bitmap(cbt0());
}

/* The dirty ranges of an epoch, checked against the expected ones: pairs of
 * {first chunk, chunks}, ended by a zero length. */
static void
check_ranges(const char *epoch_id, const uint64_t (*want)[2])
{
	struct cbt_dirty_range *r = NULL;
	uint64_t dirty = 0, total = 0, want_dirty = 0, end;
	uint32_t n = 0, kb = 0, i;
	bool truncated = true;

	SPDK_CU_ASSERT_FATAL(bdev_cbt_epoch_get_dirty_ranges("cbt0", epoch_id, 0, &r, &n, &dirty,
			     &total, &kb, &truncated) == 0);
	for (i = 0; want[i][1] != 0; i++) {
		SPDK_CU_ASSERT_FATAL(i < n);
		end = spdk_min((want[i][0] + want[i][1]) * CHUNK, NUM_BLOCKS);
		CU_ASSERT_EQUAL(r[i].offset_blocks, want[i][0] * CHUNK);
		CU_ASSERT_EQUAL(r[i].length_blocks, end - want[i][0] * CHUNK);
		want_dirty += want[i][1];
	}
	CU_ASSERT_EQUAL(n, i);
	CU_ASSERT_EQUAL(dirty, want_dirty);
	CU_ASSERT_EQUAL(total, NUM_CHUNKS);
	CU_ASSERT_EQUAL(kb, 64);
	CU_ASSERT(!truncated);
	free(r);
}

#define RANGES(...)	((const uint64_t[][2]){ __VA_ARGS__, {0, 0} })
#define NO_RANGES	((const uint64_t[][2]){ {0, 0} })

/* A member is away, the host writes 'n' over a chunk range, the delta is frozen. */
static void
freeze_delta(uint64_t first_chunk, uint64_t num_chunks)
{
	uint64_t i;

	SPDK_CU_ASSERT_FATAL(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	for (i = first_chunk; i < first_chunk + num_chunks; i++) {
		CU_ASSERT(ut_host_write(&g_host, i * CHUNK, CHUNK, 'n') == 0);
	}
	SPDK_CU_ASSERT_FATAL(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
}

static void
forgotten(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static int
reset(void)
{
	int rc = -EINPROGRESS;

	bdev_cbt_reset("cbt0", forgotten, &rc);
	poll_threads();
	return rc;
}

static int
rotate_now(void)
{
	int rc = -EINPROGRESS;

	bdev_cbt_rotate("cbt0", forgotten, &rc);
	poll_threads();
	return rc;
}

static void
close_epoch(const char *epoch_id)
{
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", epoch_id, CBT_EPOCH_CLOSE_PRESERVE, NULL) == 0);
}

/* Lets a throttled rebuild go through that many one-second windows. */
static void
run_seconds(uint32_t seconds)
{
	uint32_t i;

	for (i = 0; i < seconds * 10; i++) {
		spdk_delay_us(100000);
		poll_threads();
	}
}

/* ── Tracking ──────────────────────────────────────────────────────── */

static void
test_marks(void)
{
	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);

	/* one block; the same again; two chunks for two blocks across their border;
	 * a run of whole bytes of the bitmap; the short last chunk */
	CU_ASSERT(ut_host_write(&g_host, 3 * CHUNK + 7, 1, 'a') == 0);
	CU_ASSERT(ut_host_write(&g_host, 3 * CHUNK + 7, 1, 'a') == 0);
	CU_ASSERT(ut_host_write(&g_host, 8 * CHUNK - 1, 2, 'a') == 0);
	CU_ASSERT(live_count() == 3);
	CU_ASSERT(ut_host_write(&g_host, 15 * CHUNK + 15, 10 * CHUNK, 'a') == 0);
	CU_ASSERT(ut_host_write(&g_host, NUM_BLOCKS - 1, 1, 'a') == 0);
	/* reads and flushes dirty nothing */
	CU_ASSERT(ut_host_read(&g_host, 100 * CHUNK, CHUNK) == 0);
	CU_ASSERT(ut_host_flush(&g_host, 0, NUM_BLOCKS) == 0);

	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	check_ranges("e1", RANGES({3, 1}, {7, 2}, {15, 11}, {NUM_CHUNKS - 1, 1}));
	close_epoch("e1");
	cbt_teardown();
}

/* A range of whole words of the bitmap, with a part of one at each end; then the bits around
 * are still clear, and a mark inside changes nothing. */
static void
test_marks_a_long_range(void)
{
	const uint64_t want[][2] = { {60, 10}, {0, 64}, {64, 64}, {61, 134}, {63, 130} };
	size_t i;

	cbt_setup();
	for (i = 0; i < SPDK_COUNTOF(want); i++) {
		CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
		g_host.outstanding = 1;
		CU_ASSERT(spdk_bdev_unmap_blocks(g_host.desc, g_host.ch, want[i][0] * CHUNK,
						 want[i][1] * CHUNK, ut_host_done, &g_host) == 0);
		poll_threads();
		CU_ASSERT(ut_host_write(&g_host, (want[i][0] + 3) * CHUNK, CHUNK, 'a') == 0);
		CU_ASSERT(live_count() == want[i][1]);
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
		check_ranges("e1", RANGES({want[i][0], want[i][1]}));
		close_epoch("e1");
		CU_ASSERT(reset() == 0);
	}
	cbt_teardown();
}

/* An unmap and a write-zeroes change the content as a write does, and a write that
 * fails may have reached the medium in part. */
static void
test_marks_every_change(void)
{
	cbt_setup();
	g_host.outstanding = 2;
	CU_ASSERT(spdk_bdev_unmap_blocks(g_host.desc, g_host.ch, 0, CHUNK, ut_host_done,
					 &g_host) == 0);
	CU_ASSERT(spdk_bdev_write_zeroes_blocks(g_host.desc, g_host.ch, 4 * CHUNK, CHUNK,
						ut_host_done, &g_host) == 0);
	poll_threads();
	g_base->fail[SPDK_BDEV_IO_TYPE_WRITE] = true;
	CU_ASSERT(ut_host_write(&g_host, 9 * CHUNK, CHUNK, 'a') == -EIO);
	CU_ASSERT(live_dirty(0) && live_dirty(4) && live_dirty(9));
	CU_ASSERT(live_count() == 3);
	cbt_teardown();
}

/* Against a naive bitmap, over every alignment of a write. */
static void
test_marks_match_reference(void)
{
	static bool ref[NUM_CHUNKS];
	unsigned int seed = 26;
	uint64_t lba, len, i;
	int round;

	cbt_setup();
	for (round = 0; round < 400; round++) {
		if (round % 8 == 0) {
			memset(ref, 0, sizeof(ref));
			CU_ASSERT(reset() == 0);
		}
		lba = rand_r(&seed) % NUM_BLOCKS;
		len = 1 + rand_r(&seed) % spdk_min(200, NUM_BLOCKS - lba);
		CU_ASSERT(ut_host_write(&g_host, lba, len, 'a') == 0);
		for (i = lba; i < lba + len; i++) {
			ref[i / CHUNK] = true;
		}
		for (i = 0; i < NUM_CHUNKS; i++) {
			SPDK_CU_ASSERT_FATAL(live_dirty(i) == ref[i]);
		}
	}
	cbt_teardown();
}

struct marker {
	pthread_t		thread;
	struct vbdev_cbt	*cbt;
	unsigned int		seed;
	uint8_t			want[NUM_CHUNKS / 8];
};

static void *
marker_run(void *arg)
{
	struct marker *m = arg;
	uint64_t first, num, i;
	int round;

	for (round = 0; round < 20000; round++) {
		first = rand_r(&m->seed) % NUM_CHUNKS;
		num = 1 + rand_r(&m->seed) % spdk_min(24, NUM_CHUNKS - first);
		cbt_mark_dirty(m->cbt->bitmap, m->cbt->chunk_shift, first * CHUNK, num * CHUNK);
		for (i = first; i < first + num; i++) {
			m->want[i / 8] |= 1u << (i % 8);
		}
	}
	return NULL;
}

/* I/O threads mark while the app thread freezes, again and again: a mark lands in a
 * frozen bitmap or stays in the live one, it is never lost. Real threads here, and
 * freezes merging back what the last one took. */
static void
test_concurrent_marks_and_freezes(void)
{
	struct marker m[4] = {};
	uint8_t want[NUM_CHUNKS / 8] = {};
	size_t i, b;
	int round;

	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	for (i = 0; i < SPDK_COUNTOF(m); i++) {
		m[i].cbt = cbt0();
		m[i].seed = i;
		SPDK_CU_ASSERT_FATAL(pthread_create(&m[i].thread, NULL, marker_run, &m[i]) == 0);
	}
	for (round = 0; round < 300; round++) {
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	}
	for (i = 0; i < SPDK_COUNTOF(m); i++) {
		pthread_join(m[i].thread, NULL);
		for (b = 0; b < sizeof(want); b++) {
			want[b] |= m[i].want[b];
		}
	}
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(memcmp(cbt_find_epoch(cbt0(), "e1")->bitmap_frozen, want, sizeof(want)) == 0);
	close_epoch("e1");
	CU_ASSERT(memcmp(cbt0()->bitmap, want, sizeof(want)) == 0);
	cbt_teardown();
}

static void
test_dirty_ranges_limit(void)
{
	struct cbt_dirty_range *r = NULL;
	struct vbdev_cbt_range *q = NULL;
	uint64_t dirty, total, i;
	uint32_t n, kb;
	bool truncated = false;

	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	for (i = 0; i < 6; i++) {
		CU_ASSERT(ut_host_write(&g_host, 2 * i * CHUNK, 1, 'a') == 0);
	}
	/* no frozen delta to walk yet */
	CU_ASSERT(bdev_cbt_epoch_get_dirty_ranges("cbt0", "e1", 0, &r, &n, &dirty, &total, &kb,
			&truncated) == -EINVAL);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);

	/* a list cut short says so, and still counts every dirty chunk */
	CU_ASSERT(bdev_cbt_epoch_get_dirty_ranges("cbt0", "e1", 5, &r, &n, &dirty, &total, &kb,
			&truncated) == 0);
	CU_ASSERT(n == 5 && truncated && dirty == 6);
	free(r);
	CU_ASSERT(bdev_cbt_epoch_get_dirty_ranges("cbt0", "e1", 6, &r, &n, &dirty, &total, &kb,
			&truncated) == 0);
	CU_ASSERT(n == 6 && !truncated);
	free(r);

	/* the raid module's query refuses a cut list whole: it would be a wrong delta */
	CU_ASSERT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 5, &q, &n) == -E2BIG);
	CU_ASSERT(q == NULL && n == 0);
	CU_ASSERT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 6, &q, &n) == 0);
	CU_ASSERT(n == 6 && q[5].offset_blocks == 10 * CHUNK && q[5].num_blocks == CHUNK);
	free(q);
	close_epoch("e1");
	cbt_teardown();
}

/* ── Growth ────────────────────────────────────────────────────────── */

#define GROWN_CHUNKS	(3 * NUM_CHUNKS)
#define GROWN_BLOCKS	(GROWN_CHUNKS * CHUNK - 3)

static uint64_t
cbt_blocks(void)
{
	return spdk_bdev_get_num_blocks(&cbt0()->cbt_bdev);
}

/* The base grows: the cbt follows it, keeps the marks and the window it had, and the next
 * member to leave is owed a delta again, in the new blocks too. */
static void
test_growth(void)
{
	struct vbdev_cbt_epoch_facts facts;
	struct vbdev_cbt_range *q = NULL;
	char id[CBT_EPOCH_ID_MAX];
	uint32_t n = 0;

	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 1 * CHUNK, 1, 'n') == 0);
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	CU_ASSERT(rotate_now() == 0);
	CU_ASSERT(ut_host_write(&g_host, 5 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(ut_host_write(&g_host, NUM_BLOCKS - 1, 1, 'n') == 0);

	ut_disk_grow(g_base, GROWN_BLOCKS);
	ut_disk_grow(g_target, GROWN_BLOCKS);
	SPDK_CU_ASSERT_FATAL(cbt_blocks() == GROWN_BLOCKS);
	CU_ASSERT(live_dirty(5) && live_dirty(NUM_CHUNKS - 1));
	CU_ASSERT(live_count() == 2);
	CU_ASSERT(ut_host_write(&g_host, 2 * NUM_CHUNKS * CHUNK, 2 * CHUNK, 'n') == 0);
	CU_ASSERT(ut_host_write(&g_host, GROWN_BLOCKS - 1, 1, 'n') == 0);

	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", "member") == 0);
	CU_ASSERT(vbdev_cbt_query_latest_epoch("cbt0", &facts) == 0);
	CU_ASSERT(!facts.truncated);
	snprintf(id, sizeof(id), "%s", TAILQ_FIRST(&cbt0()->epochs)->epoch_id);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", id) == 0);
	SPDK_CU_ASSERT_FATAL(vbdev_cbt_query_epoch_ranges("cbt0", id, 8, &q, &n) == 0);
	SPDK_CU_ASSERT_FATAL(n == 5);
	CU_ASSERT(q[0].offset_blocks == 1 * CHUNK && q[1].offset_blocks == 5 * CHUNK);
	CU_ASSERT(q[2].offset_blocks == (NUM_CHUNKS - 1) * CHUNK && q[2].num_blocks == CHUNK);
	CU_ASSERT(q[3].offset_blocks == 2 * NUM_CHUNKS * CHUNK && q[3].num_blocks == 2 * CHUNK);
	/* the chunk the device ends in is a short one */
	CU_ASSERT(q[4].offset_blocks + q[4].num_blocks == GROWN_BLOCKS);
	CU_ASSERT(q[4].num_blocks == CHUNK - 3);
	free(q);

	CU_ASSERT(rebuild_start(id, 0, 4) == 0);
	poll_threads();
	CU_ASSERT(g_result.completed && g_result.chunks_copied == 6);
	CU_ASSERT(ut_holds(g_target, 2 * NUM_CHUNKS * CHUNK, 2 * CHUNK, 'n'));
	close_epoch(id);
	cbt_teardown();
}

static void
event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
	((uint32_t *)ctx)[type]++;
}

/* A raid gains a volatile write cache with a member: the hosts of the tracking bdev hear of it. */
static void
test_write_cache_gained(void)
{
	uint32_t events[SPDK_BDEV_EVENT_WRITE_CACHE + 1] = {};
	struct spdk_bdev_desc *desc = NULL;

	cbt_setup();
	SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext("cbt0", false, event_cb, events, &desc) == 0);
	CU_ASSERT(!spdk_bdev_has_write_cache(spdk_bdev_desc_get_bdev(desc)));
	spdk_bdev_notify_write_cache(&g_base->bdev);
	poll_threads();
	CU_ASSERT(spdk_bdev_has_write_cache(spdk_bdev_desc_get_bdev(desc)));
	CU_ASSERT(events[SPDK_BDEV_EVENT_WRITE_CACHE] == 1);
	spdk_bdev_close(desc);
	cbt_teardown();
}

/* The I/O goes on while the channels move to the larger bitmap one after the other: whichever
 * one a write marks, at its submission and at its completion, it is in the delta. */
static void
test_growth_during_writes(void)
{
	struct ut_host other;

	cbt_setup();
	set_thread(1);
	ut_host_open(&other, "cbt0", true);
	set_thread(0);

	/* one write sent before, answered after */
	g_base->hold = true;
	ut_host_write_start(&g_host, 3 * CHUNK, 1, 'n');
	ut_disk_grow_start(g_base, GROWN_BLOCKS);
	poll_thread_times(0, 1);		/* the event */
	SPDK_CU_ASSERT_FATAL(cbt0()->growth.bitmap != NULL);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	CU_ASSERT(cbt_find_epoch(cbt0(), "e1")->truncated);
	poll_thread_times(0, 1);		/* the channel of thread 0 moves */
	g_base->hold = false;
	ut_host_write_start(&g_host, 5 * CHUNK, 1, 'n');
	set_thread(1);
	ut_host_write_start(&other, 7 * CHUNK, 1, 'n');
	set_thread(0);
	CU_ASSERT(cbt_blocks() == NUM_BLOCKS);
	CU_ASSERT(rotate_now() == -EBUSY);
	poll_threads();
	CU_ASSERT(cbt_blocks() == GROWN_BLOCKS);
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(live_dirty(3) && live_dirty(5) && live_dirty(7));
	CU_ASSERT(live_count() == 3);

	set_thread(1);
	ut_host_close(&other);
	set_thread(0);
	cbt_teardown();
}

/* A channel created behind the pass that moves the others marks the larger bitmap at once:
 * the other one is about to be freed. */
static void
test_growth_new_channel(void)
{
	struct ut_host late;

	cbt_setup();
	ut_disk_grow_start(g_base, GROWN_BLOCKS);
	poll_thread_times(0, 1);
	poll_thread_times(0, 1);		/* the only channel has moved */
	SPDK_CU_ASSERT_FATAL(cbt0()->growth.bitmap != NULL);
	set_thread(1);
	ut_host_open(&late, "cbt0", true);
	set_thread(0);
	poll_threads();
	CU_ASSERT(cbt0()->growth.bitmap == NULL);
	set_thread(1);
	ut_host_write_start(&late, 9 * CHUNK, 1, 'n');
	poll_threads();
	CU_ASSERT(live_dirty(9));
	ut_host_close(&late);
	set_thread(0);
	cbt_teardown();
}

/* A second growth during the first one is not lost. */
static void
test_growth_twice(void)
{
	cbt_setup();
	ut_disk_grow_start(g_base, 2 * NUM_BLOCKS);
	poll_thread_times(0, 1);
	SPDK_CU_ASSERT_FATAL(cbt0()->growth.bitmap != NULL);
	ut_disk_grow(g_base, GROWN_BLOCKS);
	CU_ASSERT(cbt_blocks() == GROWN_BLOCKS);
	CU_ASSERT(cbt0()->growth.bitmap == NULL);
	cbt_teardown();
}

/* Without memory for a larger bitmap the cbt keeps its size, and says of its epochs what they
 * are: short of the new blocks. The next resize catches up. */
static void
test_growth_no_memory(void)
{
	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 4 * CHUNK, 1, 'n') == 0);
	g_fail_malloc = true;
	ut_disk_grow(g_base, 2 * NUM_BLOCKS);
	g_fail_malloc = false;
	CU_ASSERT(cbt_blocks() == NUM_BLOCKS);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	CU_ASSERT(cbt_find_epoch(cbt0(), "e1")->truncated);

	ut_disk_grow(g_base, GROWN_BLOCKS);
	CU_ASSERT(cbt_blocks() == GROWN_BLOCKS);
	CU_ASSERT(live_dirty(4) && live_count() == 1);
	cbt_teardown();
}

/* The cbt goes while a channel is still to move. */
static void
test_growth_then_delete(void)
{
	struct spdk_io_channel *ch;
	int rc = -EINPROGRESS;

	cbt_setup();
	set_thread(1);
	ch = spdk_get_io_channel(cbt0());
	SPDK_CU_ASSERT_FATAL(ch != NULL);
	set_thread(0);
	ut_host_close(&g_host);
	ut_disk_grow_start(g_base, GROWN_BLOCKS);
	poll_thread_times(0, 1);
	SPDK_CU_ASSERT_FATAL(cbt0()->growth.bitmap != NULL);
	bdev_cbt_delete_disk("cbt0", cbt_deleted, &rc);
	poll_thread_times(0, 20);
	CU_ASSERT(cbt0() == NULL);
	poll_threads();
	set_thread(1);
	spdk_put_io_channel(ch);
	set_thread(0);
	poll_threads();
	CU_ASSERT(rc == 0);
	ut_disk_free(g_base);
	ut_disk_free(g_target);
	ut_teardown();
}

/* The base grew under a live epoch: no bitmap covers the growth zone, so the epoch gives the
 * raid module's rebuild no seed, frozen before the growth or after. */
static void
test_truncated_epoch_gives_no_seed(void)
{
	struct vbdev_cbt_range *q = NULL;
	uint32_t n = 0;

	cbt_setup();
	freeze_delta(2, 3);
	CU_ASSERT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 8, &q, &n) == 0);
	CU_ASSERT(n == 1);
	free(q);

	vbdev_cbt_base_bdev_event_cb(SPDK_BDEV_EVENT_RESIZE, cbt0()->base_bdev, NULL);
	CU_ASSERT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 8, &q, &n) == -ENODATA);
	CU_ASSERT(q == NULL && n == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 8, &q, &n) == -ENODATA);
	close_epoch("e1");
	cbt_teardown();
}

/* An epoch covers one member of the bdev its cbt sits on, once frozen since that member was
 * attached: what it holds is then everything the member missed. */
static void
test_epoch_covers_member(void)
{
	const char *uuid = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	uint64_t attached;

	cbt_setup();
	/* left while the round of another is live */
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", uuid, 1, NULL) == 0);
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", uuid) == -EEXIST);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("nope", "e1", "base", uuid, 0) == -ENODEV);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "nope", "base", uuid, 0) == -ENOENT);
	/* never frozen */
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", uuid,
						vbdev_cbt_freeze_seq()) == -EINVAL);

	/* attached, then frozen */
	attached = vbdev_cbt_freeze_seq();
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", uuid, attached) == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base",
						"6B1F30F2-4C1D-4E0E-9A55-0C5A1E1C2D3F",
						attached) == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", "another", attached) == -EXDEV);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "target", uuid, attached) == -EXDEV);

	/* the rebuild failed; the member is attached again, and the freeze is older than that,
	 * whatever another epoch does */
	attached = vbdev_cbt_freeze_seq();
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", uuid, attached) == -EINVAL);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e2", "another", 1, NULL) == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e2") == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", uuid, attached) == -EINVAL);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "e1", "base", uuid, attached) == 0);

	close_epoch("e2");
	close_epoch("e1");
	cbt_teardown();
}

/* ── Epochs ────────────────────────────────────────────────────────── */

/* A write in flight across a freeze lost its submit-time mark to the frozen bitmap,
 * whose rebuild may read the chunk before the write lands. */
static void
test_freeze_during_write(void)
{
	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	g_base->hold = true;
	ut_host_write_start(&g_host, 5 * CHUNK, CHUNK, 'n');
	poll_threads();
	CU_ASSERT(live_dirty(5));
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(!live_dirty(5));
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(g_host.last_status == 0);
	CU_ASSERT(live_dirty(5));
	close_epoch("e1");
	cbt_teardown();
}

/* Bits a freeze took out of the live bitmap are nowhere else until a rebuild has
 * copied them: every way to drop the frozen bitmap first gives them back. */
static void
test_unconsumed_delta_survives(void)
{
	cbt_setup();

	/* a second freeze captures what the first one had, and what came since */
	freeze_delta(2, 3);
	CU_ASSERT(live_count() == 0);
	CU_ASSERT(ut_host_write(&g_host, 40 * CHUNK, CHUNK, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	check_ranges("e1", RANGES({2, 3}, {40, 1}));

	/* a freeze that cannot allocate changes nothing */
	g_fail_malloc = true;
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == -ENOMEM);
	g_fail_malloc = false;
	check_ranges("e1", RANGES({2, 3}, {40, 1}));

	/* a newer round takes the epoch over, then freezes */
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, "n1") == -EEXIST);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 2, "n2") == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	check_ranges("e1", RANGES({2, 3}, {40, 1}));

	/* closing gives it back too */
	close_epoch("e1");
	CU_ASSERT(live_count() == 4);
	cbt_teardown();
}

/* While another epoch reads the live bitmap whole, a freeze only copies it. */
static void
test_overlapping_epochs(void)
{
	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "a", "m1", 1, NULL) == 0);
	CU_ASSERT(ut_host_write(&g_host, 1 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "b", "m2", 1, NULL) == 0);
	CU_ASSERT(ut_host_write(&g_host, 9 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "a") == 0);
	CU_ASSERT(live_count() == 2);
	CU_ASSERT(ut_host_write(&g_host, 20 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "b") == 0);
	check_ranges("a", RANGES({1, 1}, {9, 1}));
	check_ranges("b", RANGES({1, 1}, {9, 1}, {20, 1}));
	close_epoch("a");
	check_ranges("b", RANGES({1, 1}, {9, 1}, {20, 1}));
	close_epoch("b");
	cbt_teardown();
}

static void
test_epoch_refusals(void)
{
	char id[CBT_BACKEND_ID_MAX + 1];
	uint64_t copied;

	cbt_setup();
	memset(id, 'x', sizeof(id));
	id[CBT_EPOCH_ID_MAX] = '\0';
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", id, "member", 1, NULL) == -ENAMETOOLONG);
	id[CBT_EPOCH_ID_MAX] = 'x';
	id[CBT_BACKEND_ID_MAX] = '\0';
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", id, 1, NULL) == -ENAMETOOLONG);
	id[CBT_NONCE_MAX] = '\0';
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, id) == -ENAMETOOLONG);

	CU_ASSERT(bdev_cbt_epoch_open("nope", "e1", "member", 1, NULL) == -ENODEV);
	CU_ASSERT(bdev_cbt_epoch_freeze("nope", "e1") == -ENODEV);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == -ENOENT);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == -ENOENT);
	CU_ASSERT(bdev_cbt_epoch_invalidate("cbt0", "e1") == -ENOENT);
	CU_ASSERT(rebuild_start("e1", 0, 0) == -ENOENT);
	CU_ASSERT(bdev_cbt_cancel_rebuild("rebuild-0", &copied) == -ENOENT);

	/* an open epoch has no delta: neither copied nor closed */
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
	CU_ASSERT(rebuild_start("e1", 0, 0) == -EINVAL);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == -EINVAL);
	/* and a reset or a rotation would take the bits it accumulates */
	CU_ASSERT(reset() == -EBUSY);
	CU_ASSERT(rotate_now() == -EBUSY);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(reset() == -EBUSY);

	/* an invalidated one is only good to close */
	CU_ASSERT(bdev_cbt_epoch_invalidate("cbt0", "e1") == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == -EINVAL);
	CU_ASSERT(rebuild_start("e1", 0, 0) == -EINVAL);
	close_epoch("e1");
	CU_ASSERT(reset() == 0);
	cbt_teardown();
}

static void
test_epoch_eviction(void)
{
	cbt_setup();
	freeze_delta(3, 2);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e2", "m2", 1, NULL) == 0);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e3", "m3", 1, NULL) == 0);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e4", "m4", 1, NULL) == 0);
	/* the oldest one is in use */
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e5", "m5", 1, NULL) == -ENOSPC);
	/* an invalidated one makes room, and gives its delta back */
	CU_ASSERT(bdev_cbt_epoch_invalidate("cbt0", "e1") == 0);
	CU_ASSERT(live_count() == 0);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e5", "m5", 1, NULL) == 0);
	CU_ASSERT(live_count() == 2);
	CU_ASSERT(cbt_find_epoch(cbt0(), "e1") == NULL);
	/* the epochs still open go with the bdev */
	cbt_teardown();
}

/* What the raid module records of an attempt on a member of the raid, verified or not. */
static void
raid_attempt(const char *token, const struct spdk_uuid *raid_uuid, const char *member_id, bool verified)
{
	struct raid_rebuild_outcome *outcome;
	struct spdk_uuid uuid;

	SPDK_CU_ASSERT_FATAL(spdk_uuid_parse(&uuid, member_id) == 0);
	SPDK_CU_ASSERT_FATAL(raid_rebuild_outcome_open(token, "base", raid_uuid, "leg", &outcome) == 0);
	raid_rebuild_outcome_add_member(outcome, &uuid);
	raid_rebuild_outcome_finish(outcome, RAID_REBUILD_OUTCOME_SUCCEEDED, verified);
}

/* Closing an epoch as consumed throws its delta away: only the proof that the member it was
 * opened for is in sync again, on the raid under the cbt and since the epoch opened, allows
 * it. The proof of anything else leaves the delta where it is. */
static void
test_close_consumed(void)
{
	const char *member = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	const char *other_member = "7c2041f3-5d2e-4f1f-8b66-1d6b2f2d3e4a";
	const struct spdk_uuid *raid_uuid;
	struct spdk_uuid other_raid;

	cbt_setup();
	raid_uuid = &g_base->bdev.uuid;
	spdk_uuid_generate(&other_raid);

	/* an earlier outage of the same member */
	raid_attempt("round-1", raid_uuid, member, true);
	spdk_delay_us(1000);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", member, 1, NULL) == 0);
	ut_host_write(&g_host, 3 * CHUNK, 2 * CHUNK, 'n');
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	spdk_delay_us(1000);

	raid_attempt("other-member", raid_uuid, other_member, true);
	raid_attempt("other-raid", &other_raid, member, true);
	raid_attempt("unverified", raid_uuid, member, false);
	raid_attempt("proof", raid_uuid, member, true);

	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, NULL) == -EPERM);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "") == -EPERM);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "unknown") == -EPERM);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "unverified") == -EPERM);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "round-1") == -EPERM);
	SPDK_CU_ASSERT_FATAL(cbt_find_epoch(cbt0(), "e1") != NULL);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "other-member") == -EPERM);
	SPDK_CU_ASSERT_FATAL(cbt_find_epoch(cbt0(), "e1") != NULL);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "other-raid") == -EPERM);
	SPDK_CU_ASSERT_FATAL(cbt_find_epoch(cbt0(), "e1") != NULL);
	check_ranges("e1", RANGES({3, 2}));

	/* the epoch taken over for a new round needs a proof of that round */
	spdk_delay_us(1000);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", member, 2, NULL) == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "proof") == -EPERM);
	raid_attempt("proof", raid_uuid, member, true);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "proof") == 0);
	CU_ASSERT(cbt_find_epoch(cbt0(), "e1") == NULL);
	CU_ASSERT(live_count() == 0);
	cbt_teardown();
}

/* A member is attached again, and an epoch opened now for it is frozen, whatever epoch it had.
 * Whether that delta may seed its rebuild; the epoch stays, as "late". */
static int
late_epoch_covers(const char *member)
{
	uint64_t attached = vbdev_cbt_freeze_seq();

	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "late", member, 1, NULL) == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "late") == 0);
	return vbdev_cbt_epoch_covers_member("cbt0", "late", "base", member, attached);
}

static void
member_leaves(const char *member)
{
	char id[CBT_EPOCH_ID_MAX];

	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", member) == 0);
	CU_ASSERT(ut_host_write(&g_host, 7 * CHUNK, 1, 'n') == 0);
	snprintf(id, sizeof(id), "%s", TAILQ_FIRST(&cbt0()->epochs)->epoch_id);
	CU_ASSERT(bdev_cbt_epoch_invalidate("cbt0", id) == 0);
	close_epoch(id);
}

static void
rotate(void)
{
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	CU_ASSERT(rotate_now() == 0);
}

/* A delta seeds the rebuild of a member only if every write since it left is in it: an epoch
 * opened later, or by a cbt made after it left, may lack some. */
static void
test_epoch_covers_the_absence(void)
{
	const char *m1 = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	const char *m2 = "7c2041f3-5d2e-4f1f-8b66-1d6b2f2d3e4a";
	uint64_t attached;

	cbt_setup();
	/* it left before this cbt was made */
	CU_ASSERT(late_epoch_covers(m1) == -ENODATA);
	close_epoch("late");

	/* its epoch is gone, not the marks, until a rotation */
	member_leaves(m1);
	CU_ASSERT(late_epoch_covers(m1) == 0);
	check_ranges("late", RANGES({7, 1}));
	close_epoch("late");
	CU_ASSERT(late_epoch_covers(m1) == 0);
	check_ranges("late", RANGES({7, 1}));
	close_epoch("late");
	rotate();
	CU_ASSERT(late_epoch_covers(m1) == -ENODATA);
	close_epoch("late");

	/* back, then out again; and a reset */
	member_leaves(m1);
	CU_ASSERT(late_epoch_covers(m1) == 0);
	close_epoch("late");
	CU_ASSERT(reset() == 0);
	CU_ASSERT(late_epoch_covers(m1) == -ENODATA);
	close_epoch("late");

	/* its delta copied to a bdev that is no member: what is left is not what it misses */
	member_leaves(m1);
	CU_ASSERT(late_epoch_covers(m1) == 0);
	CU_ASSERT(rebuild_start("late", 0, 4) == 0);
	poll_threads();
	CU_ASSERT(g_result.completed);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "late", "base", m1, 0) == -ENODATA);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "late") == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "late", "base", m1, 0) == -ENODATA);
	close_epoch("late");

	/* no memory for the epoch of a member that leaves */
	g_fail_malloc = true;
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", m2) == -ENOMEM);
	g_fail_malloc = false;
	CU_ASSERT(late_epoch_covers(m2) == -ENODATA);
	close_epoch("late");

	/* a second member leaves during the round of the first, whose freeze took what both
	 * miss, and whose proof is not one for the second */
	rotate();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", m1, 1, NULL) == 0);
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", m2) == -EEXIST);
	CU_ASSERT(ut_host_write(&g_host, 9 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(ut_host_write(&g_host, 11 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(late_epoch_covers(m2) == 0);
	check_ranges("late", RANGES({9, 1}, {11, 1}));
	raid_attempt("proof", &g_base->bdev.uuid, m1, true);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "proof") == 0);
	attached = vbdev_cbt_freeze_seq();
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "late") == 0);
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", "late", "base", m2, attached) == 0);
	check_ranges("late", RANGES({9, 1}, {11, 1}));
	close_epoch("late");
	cbt_teardown();
}

/* A chunk is written while one member of three is away, and the second loses its power with it in its
 * cache: nothing that the cbt forgets of it later may go for the delta of that one. */
static void
test_writes_lost_with_the_power(void)
{
	const char *m1 = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	const char *m2 = "7c2041f3-5d2e-4f1f-8b66-1d6b2f2d3e4a";
	char id[CBT_EPOCH_ID_MAX];
	int i;

	for (i = 0; i < 4; i++) {
		cbt_setup();
		CU_ASSERT(vbdev_cbt_auto_epoch_open("base", m1) == 0);
		snprintf(id, sizeof(id), "%s", TAILQ_FIRST(&cbt0()->epochs)->epoch_id);
		CU_ASSERT(ut_host_write(&g_host, 9 * CHUNK, 1, 'n') == 0);
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", id) == 0);
		if (i == 3) {
			/* the delta goes to a bdev that is no member, and m2 loses its power after that */
			CU_ASSERT(rebuild_start(id, 0, 4) == 0);
			poll_threads();
			CU_ASSERT(g_result.completed);
		}
		CU_ASSERT(vbdev_cbt_auto_epoch_open("base", m2) == -EEXIST);
		if (i < 3) {
			/* the round of the first ends well */
			spdk_delay_us(1000);
			raid_attempt("proof", &g_base->bdev.uuid, m1, true);
			CU_ASSERT(bdev_cbt_epoch_close("cbt0", id, CBT_EPOCH_CLOSE_CONSUMED, "proof") == 0);
		} else {
			close_epoch(id);
		}

		if (i == 1) {
			rotate();
		} else if (i == 2) {
			CU_ASSERT(reset() == 0);
		}
		if (i == 0) {
			CU_ASSERT(late_epoch_covers(m2) == 0);
			check_ranges("late", RANGES({9, 1}));
		} else {
			CU_ASSERT(late_epoch_covers(m2) == -ENODATA);
		}
		close_epoch("late");

		/* and a member that leaves after a flush of them all is owed no more than its absence */
		rotate();
		member_leaves(m2);
		CU_ASSERT(late_epoch_covers(m2) == 0);
		close_epoch("late");
		cbt_teardown();
	}
}

/* The raid tells of what it wrote on its members by itself. */
static void
test_marks_of_the_raid(void)
{
	const char *m1 = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";

	cbt_setup();
	CU_ASSERT(vbdev_cbt_mark_dirty("target", 0, 1) == -ENODEV);
	CU_ASSERT(vbdev_cbt_mark_dirty("base", 3 * CHUNK + 1, CHUNK) == 0);
	/* the last chunk, and what is past it: the cbt has yet to grow there */
	CU_ASSERT(vbdev_cbt_mark_dirty("base", NUM_BLOCKS - 1, 100 * CHUNK) == 0);
	CU_ASSERT(vbdev_cbt_mark_dirty("base", NUM_BLOCKS, 100 * CHUNK) == 0);
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", m1) == 0);
	CU_ASSERT(late_epoch_covers(m1) == 0);
	check_ranges("late", RANGES({3, 2}, {NUM_CHUNKS - 1, 1}));
	close_epoch("late");

	/* as the cbt grows */
	ut_disk_grow_start(g_base, GROWN_BLOCKS);
	poll_thread_times(0, 1);
	SPDK_CU_ASSERT_FATAL(cbt0()->growth.bitmap != NULL);
	CU_ASSERT(vbdev_cbt_mark_dirty("base", GROWN_BLOCKS - 1, 1) == 0);
	poll_threads();
	CU_ASSERT(cbt0()->growth.bitmap == NULL && live_dirty((GROWN_BLOCKS - 1) / CHUNK));
	cbt_teardown();
}

/* What the base would lose with its power is marked: a member that comes back without it
 * gets it from the next epoch. */
static void
check_power_cut_is_covered(void)
{
	uint64_t i;

	for (i = 0; i < NUM_CHUNKS - 1; i++) {
		if (memcmp(g_base->data + i * CHUNK * UT_BLOCKLEN, g_base->durable + i * CHUNK * UT_BLOCKLEN,
			   CHUNK * UT_BLOCKLEN) != 0) {
			CU_ASSERT(live_dirty(i) || (cbt0()->bitmap_prev[i / 64] >> (i % 64) & 1));
		}
	}
}

/* A reset and a rotation forget what is on the medium, or nothing. */
static void
test_forgets_what_is_durable(void)
{
	const char *member = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	uint64_t chunk;
	bool resets;
	int rc, i;

	cbt_setup();
	CU_ASSERT(ut_host_flush(&g_host, 0, NUM_BLOCKS) == 0);
	for (chunk = 1; chunk < 4; chunk++) {
		CU_ASSERT(ut_host_write(&g_host, chunk * CHUNK, 1, 'n') == 0);
		rotate();
		check_power_cut_is_covered();
	}
	CU_ASSERT(ut_host_write(&g_host, 4 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(reset() == 0);
	check_power_cut_is_covered();
	CU_ASSERT(live_count() == 0);

	/* the flush fails: nothing is forgotten, however often it is asked */
	CU_ASSERT(ut_host_write(&g_host, 5 * CHUNK, 1, 'n') == 0);
	g_base->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	for (i = 0; i < 2; i++) {
		CU_ASSERT(rotate_now() == -EIO);
		CU_ASSERT(reset() == -EIO);
		check_power_cut_is_covered();
	}
	g_base->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	freeze_delta(6, 1);
	check_ranges("e1", RANGES({5, 2}));
	close_epoch("e1");

	for (i = 0; i < 2; i++) {
		resets = i == 0;
		spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
		/* a write that ends during the flush, and that it may have missed */
		g_base->hold = true;
		rc = -EINPROGRESS;
		(resets ? bdev_cbt_reset : bdev_cbt_rotate)("cbt0", forgotten, &rc);
		ut_host_write_start(&g_host, 8 * CHUNK, 1, 'm' + i);
		poll_threads();
		CU_ASSERT(rc == -EINPROGRESS);
		g_base->hold = false;
		ut_disk_release(g_base, 0);
		poll_threads();
		CU_ASSERT(rc == 0);
		check_power_cut_is_covered();

		/* a round that starts during the flush, then one that ends during it too */
		spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
		g_base->hold = true;
		rc = -EINPROGRESS;
		(resets ? bdev_cbt_reset : bdev_cbt_rotate)("cbt0", forgotten, &rc);
		poll_threads();
		CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", member, 1, NULL) == 0);
		ut_disk_release(g_base, 0);
		poll_threads();
		CU_ASSERT(rc == -EBUSY);
		check_power_cut_is_covered();
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
		check_ranges("e1", RANGES({8, 1}));
		close_epoch("e1");

		rc = -EINPROGRESS;
		(resets ? bdev_cbt_reset : bdev_cbt_rotate)("cbt0", forgotten, &rc);
		CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", member, 1, NULL) == 0);
		ut_host_write_start(&g_host, 9 * CHUNK, 1, 'm' + i);
		poll_threads();
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
		raid_attempt("proof", &g_base->bdev.uuid, member, true);
		CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_CONSUMED, "proof") == 0);
		g_base->hold = false;
		ut_disk_release(g_base, 0);
		poll_threads();
		CU_ASSERT(rc == -EBUSY);
		check_power_cut_is_covered();
		CU_ASSERT(reset() == 0);
	}

	/* the base goes during the flush */
	g_base->hold = true;
	rc = -EINPROGRESS;
	bdev_cbt_reset("cbt0", forgotten, &rc);
	poll_threads();
	ut_host_close(&g_host);
	spdk_bdev_unregister(&g_base->bdev, NULL, NULL);
	poll_threads();
	CU_ASSERT(cbt0() != NULL && rc == -EINPROGRESS);
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(rc == 0 && cbt0() == NULL);
	spdk_io_device_unregister(g_base, NULL);
	poll_threads();
	ut_disk_plug(g_base);

	/* a base with no cache to flush */
	g_base->no_flush = true;
	SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	ut_host_open(&g_host, "cbt0", true);
	CU_ASSERT(ut_host_write(&g_host, 1 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(reset() == 0);
	CU_ASSERT(live_count() == 0);
	cbt_teardown();
}

/* An epoch opened when a member leaves takes the previous window back: the member may
 * have missed a write from just before the rotation. */
static void
test_rotation_and_auto_epoch(void)
{
	struct vbdev_cbt_epoch_facts facts;
	char id[CBT_EPOCH_ID_MAX];

	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 1 * CHUNK, 1, 'n') == 0);
	CU_ASSERT(rotate_now() == -EAGAIN);
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	CU_ASSERT(rotate_now() == 0);
	CU_ASSERT(live_count() == 0);
	CU_ASSERT(ut_host_write(&g_host, 2 * CHUNK, 1, 'n') == 0);
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	CU_ASSERT(rotate_now() == 0);
	CU_ASSERT(ut_host_write(&g_host, 3 * CHUNK, 1, 'n') == 0);

	CU_ASSERT(vbdev_cbt_query_latest_epoch("cbt0", &facts) == -ENOENT);
	CU_ASSERT(vbdev_cbt_auto_epoch_open("target", "member") == -ENODEV);
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", "member") == 0);
	/* a live round is never taken over */
	CU_ASSERT(vbdev_cbt_auto_epoch_open("base", "member") == -EEXIST);
	CU_ASSERT(vbdev_cbt_query_latest_epoch("cbt0", &facts) == 0);
	CU_ASSERT(strcmp(facts.state, "open") == 0);
	CU_ASSERT(!facts.truncated);

	snprintf(id, sizeof(id), "%s", TAILQ_FIRST(&cbt0()->epochs)->epoch_id);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", id) == 0);
	/* one window back, not two */
	check_ranges(id, RANGES({2, 2}));
	close_epoch(id);
	cbt_teardown();
}

/* ── Rebuild ───────────────────────────────────────────────────────── */

static void
test_rebuild(void)
{
	cbt_setup();
	freeze_delta(8, 40);
	CU_ASSERT(ut_host_write(&g_host, (NUM_CHUNKS - 1) * CHUNK, CHUNK - 5, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);

	CU_ASSERT(rebuild_start("e1", 0, 4) == 0);
	poll_threads();
	CU_ASSERT(g_rebuilds_done == 1);
	CU_ASSERT(g_result.completed);
	CU_ASSERT(g_result.error == 0);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 40 * CHUNK, 'n'));
	CU_ASSERT(ut_holds(g_target, (NUM_CHUNKS - 1) * CHUNK, CHUNK - 5, 'n'));
	/* the delta, and nothing else */
	CU_ASSERT(g_target->written_blocks == 41 * CHUNK - 5);
	CU_ASSERT(g_result.bytes_copied == (41 * CHUNK - 5) * UT_BLOCKLEN);
	/* chunks, not I/Os: 40 of them went in three */
	CU_ASSERT(g_result.chunks_copied == 41);
	/* copied means durable: a power cut of the target takes nothing back */
	ut_disk_power_cut(g_target);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 40 * CHUNK, 'n'));

	/* and the delta is not given back: it has been copied */
	close_epoch("e1");
	CU_ASSERT(live_count() == 0);
	cbt_teardown();
}

/* Host writes go on while a rebuild runs; freeze and copy again until nothing is left,
 * and the target is the volume, block for block. */
static void
test_rebuild_converges(void)
{
	unsigned int seed = 7;
	uint64_t lba, len;
	int round, i, passes;

	cbt_setup();
	for (round = 0; round < 20; round++) {
		CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 1, NULL) == 0);
		for (passes = 0; passes < 4; passes++) {
			for (i = 0; i < (passes == 0 ? 30 : 4 - passes); i++) {
				lba = rand_r(&seed) % NUM_BLOCKS;
				len = 1 + rand_r(&seed) % spdk_min(100, NUM_BLOCKS - lba);
				CU_ASSERT(ut_host_write(&g_host, lba, len, rand_r(&seed)) == 0);
			}
			CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
			CU_ASSERT(rebuild_start("e1", 0, 1 + rand_r(&seed) % 6) == 0);
			if (passes < 2) {
				/* races the copy */
				ut_host_write_start(&g_host, rand_r(&seed) % NUM_BLOCKS, 1, 'r');
			}
			poll_threads();
			CU_ASSERT(g_result.completed);
		}
		CU_ASSERT(memcmp(g_base->data, g_target->data, NUM_BLOCKS * UT_BLOCKLEN) == 0);
		close_epoch("e1");
		CU_ASSERT(reset() == 0);
	}
	cbt_teardown();
}

static void
test_rebuild_io_error(void)
{
	enum spdk_bdev_io_type types[] = {
		SPDK_BDEV_IO_TYPE_READ, SPDK_BDEV_IO_TYPE_WRITE, SPDK_BDEV_IO_TYPE_FLUSH
	};
	size_t i;

	cbt_setup();
	freeze_delta(8, 40);
	for (i = 0; i < SPDK_COUNTOF(types); i++) {
		struct ut_disk *d = types[i] == SPDK_BDEV_IO_TYPE_READ ? g_base : g_target;

		d->fail[types[i]] = true;
		CU_ASSERT(rebuild_start("e1", 0, 4) == 0);
		poll_threads();
		CU_ASSERT(g_rebuilds_done == (int)i + 1);
		CU_ASSERT(!g_result.completed);
		CU_ASSERT(g_result.error == -EIO);
		d->fail[types[i]] = false;
		/* the delta is still all there to copy */
		CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
		check_ranges("e1", RANGES({8, 40}));
	}
	CU_ASSERT(rebuild_start("e1", 0, 4) == 0);
	poll_threads();
	CU_ASSERT(g_result.completed);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 40 * CHUNK, 'n'));
	close_epoch("e1");
	cbt_teardown();
}

/* The bdev layer short of bdev_ios is a transient condition, on a busy target a common
 * one: the rebuild waits for one, reading or writing, and goes on. */
static void
test_rebuild_waits_for_bdev_io(void)
{
	struct ut_host other;
	int i;

	cbt_setup();
	freeze_delta(8, 160);
	ut_host_open(&other, "base", false);
	/* a neighbor takes every bdev_io there is */
	g_base->hold = true;
	ut_nomem(true);
	for (i = 0; i < UT_IO_CACHE; i++) {
		other.outstanding++;
		CU_ASSERT(spdk_bdev_read_blocks(other.desc, other.ch, other.buf, 0, 1, ut_host_done,
						&other) == 0);
	}
	CU_ASSERT(rebuild_start("e1", 0, 6) == 0);
	poll_threads();
	CU_ASSERT(g_rebuilds_done == 0);
	/* then gives them back; the rebuild itself, a read through two bdevs and a write
	 * a slot, keeps running out */
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(other.outstanding == 0);
	CU_ASSERT(g_rebuilds_done == 1);
	CU_ASSERT(g_result.completed);
	CU_ASSERT(g_result.error == 0);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 160 * CHUNK, 'n'));
	ut_nomem(false);
	ut_host_close(&other);
	close_epoch("e1");
	cbt_teardown();
}

/* Cancelled while it waits for a bdev_io, a rebuild ends when one comes, copying
 * nothing more. */
static void
test_rebuild_cancelled_without_bdev_io(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];
	struct ut_host other;
	uint64_t copied;
	int i;

	cbt_setup();
	freeze_delta(8, 160);
	ut_host_open(&other, "base", false);
	g_base->hold = true;
	ut_nomem(true);
	for (i = 0; i < UT_IO_CACHE; i++) {
		other.outstanding++;
		CU_ASSERT(spdk_bdev_read_blocks(other.desc, other.ch, other.buf, 0, 1, ut_host_done,
						&other) == 0);
	}
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 4, id) == 0);
	CU_ASSERT(bdev_cbt_cancel_rebuild(id, &copied) == 0);
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_CANCELLED);
	CU_ASSERT(g_target->written_blocks == 0);
	ut_nomem(false);
	ut_host_close(&other);
	close_epoch("e1");
	cbt_teardown();
}

/* An I/O refused at submission, not at completion: the target, or the source, does not
 * reach that far. */
static void
test_rebuild_submission_error(void)
{
	struct ut_disk *small;

	cbt_setup();
	small = ut_disk_create("small", NUM_BLOCKS / 2);
	freeze_delta(NUM_CHUNKS / 2 - 20, 60);
	CU_ASSERT(bdev_cbt_partial_rebuild("cbt0", "e1", "small", NULL, 0, 4, rebuild_done,
					   NULL) == 0);
	poll_threads();
	CU_ASSERT(g_rebuilds_done == 1 && !g_result.completed && g_result.error == -EINVAL);
	CU_ASSERT(bdev_cbt_partial_rebuild("cbt0", "e1", "target", "small", 0, 4, rebuild_done,
					   NULL) == 0);
	poll_threads();
	CU_ASSERT(g_rebuilds_done == 2 && !g_result.completed && g_result.error == -EINVAL);
	close_epoch("e1");
	CU_ASSERT(live_count() == 60);
	ut_disk_free(small);
	cbt_teardown();
}

/* The base bdev grew under an epoch: whatever was copied is not the
 * whole delta, and no rebuild of it may end completed. */
static void
test_rebuild_of_truncated_epoch(void)
{
	struct vbdev_cbt_epoch_facts facts;
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];

	/* grown under a running rebuild */
	cbt_setup();
	freeze_delta(8, 40);
	g_base->hold = true;
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id) == 0);
	poll_threads();
	ut_disk_grow(g_base, 2 * NUM_BLOCKS);
	CU_ASSERT(vbdev_cbt_query_latest_epoch("cbt0", &facts) == 0);
	CU_ASSERT(facts.truncated);
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_FAILED);
	CU_ASSERT(st.error == -ERANGE);

	/* before it: refused, also when frozen or taken over again */
	CU_ASSERT(rebuild_start("e1", 0, 4) == -ERANGE);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	CU_ASSERT(rebuild_start("e1", 0, 4) == -ERANGE);
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id) == -ERANGE);
	close_epoch("e1");
	CU_ASSERT(live_count() == 40);

	/* the cbt has followed: an epoch opened now covers the device */
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e2", "member", 1, NULL) == 0);
	CU_ASSERT(vbdev_cbt_query_latest_epoch("cbt0", &facts) == 0);
	CU_ASSERT(!facts.truncated);
	cbt_teardown();
}

/* Everything that would free or rewrite the frozen bitmap waits for the rebuild that
 * reads it. */
static void
test_rebuild_guards_epoch(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX], id2[CBT_REBUILD_ID_MAX];
	uint64_t copied = 1;

	cbt_setup();
	freeze_delta(8, 40);
	g_base->hold = true;
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id) == 0);
	poll_threads();
	CU_ASSERT(g_base->held == 2);
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id2) == -EBUSY);
	CU_ASSERT(id2[0] == '\0');
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == -EBUSY);
	CU_ASSERT(bdev_cbt_epoch_invalidate("cbt0", "e1") == -EBUSY);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == -EBUSY);
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "member", 9, NULL) == -EBUSY);
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_RUNNING && st.total_chunks == 40);

	CU_ASSERT(bdev_cbt_cancel_rebuild(id, &copied) == 0);
	CU_ASSERT(copied == 0);
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_CANCELLED);
	CU_ASSERT(bdev_cbt_cancel_rebuild(id, &copied) == -EINVAL);
	/* cancelled: nothing is proven copied */
	close_epoch("e1");
	CU_ASSERT(live_count() == 40);

	/* the outcome stays readable for a minute */
	cbt_forget_rebuilds();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == -ENOENT);
	cbt_teardown();
}

/* What the host wrote during the copy is left to the next one: the status says how much. */
static void
test_rebuild_status_says_what_is_left(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];

	cbt_setup();
	freeze_delta(8, 40);
	g_target->hold = true;
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id) == 0);
	poll_threads();
	CU_ASSERT(ut_host_write(&g_host, 100 * CHUNK, 3 * CHUNK, 'n') == 0);
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_RUNNING && st.residual_dirty_ratio == 0.0);
	g_target->hold = false;
	ut_disk_release(g_target, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_COMPLETED && st.chunks_copied == 40);
	CU_ASSERT(st.residual_dirty_ratio == 3.0 / NUM_CHUNKS);
	close_epoch("e1");
	cbt_teardown();
}

/* An epoch without a dirty chunk ends within the start call: its id still answers. */
static void
test_rebuild_of_nothing(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];

	cbt_setup();
	freeze_delta(0, 0);
	check_ranges("e1", NO_RANGES);
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 0, id) == 0);
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_COMPLETED);
	CU_ASSERT(st.chunks_copied == 0 && st.total_chunks == 0);
	CU_ASSERT(g_target->written_blocks == 0);
	close_epoch("e1");
	cbt_teardown();
}

/* A bandwidth limit slows a rebuild down. It does not cut it short: past the budget of
 * a one-second window with nothing in flight, the rest waits for the next window. */
static void
test_rebuild_bandwidth_limit(void)
{
	cbt_setup();
	freeze_delta(8, 160);

	/* 10 MiB at 2 MiB/s */
	CU_ASSERT(rebuild_start("e1", 2, 4) == 0);
	poll_threads();
	CU_ASSERT(g_rebuilds_done == 0);
	CU_ASSERT(g_target->written_blocks > 0);
	CU_ASSERT(g_target->written_blocks < 160 * CHUNK);
	run_seconds(2);
	CU_ASSERT(g_rebuilds_done == 0);
	run_seconds(10);

	CU_ASSERT(g_rebuilds_done == 1);
	CU_ASSERT(g_result.completed);
	CU_ASSERT(g_result.bytes_copied == 160 * CHUNK * UT_BLOCKLEN);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 160 * CHUNK, 'n'));
	CU_ASSERT(g_result.duration_ms >= 2000);
	close_epoch("e1");
	cbt_teardown();
}

/* The limit set on a rebuild that started without one holds, and still does not end
 * it early. */
static void
test_rebuild_limit_added_later(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];

	cbt_setup();
	freeze_delta(8, 160);
	g_base->hold = true;
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 1, id) == 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_update_rebuild_options(id, 1, 0) == 0);
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_RUNNING);
	run_seconds(20);
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_COMPLETED);
	CU_ASSERT(st.chunks_copied == 160 && st.total_chunks == 160);
	CU_ASSERT(ut_holds(g_target, 8 * CHUNK, 160 * CHUNK, 'n'));
	close_epoch("e1");
	cbt_teardown();
}

/* Cancelled, or its target gone, while it waits for its next window: nothing in flight
 * will end the rebuild, it ends itself. */
static void
test_rebuild_stopped_while_throttled(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];
	uint64_t copied = 0;
	bool gone;
	int i;

	cbt_setup();
	freeze_delta(8, 160);
	for (i = 0; i < 2; i++) {
		CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 1, 4, id) == 0);
		poll_threads();
		CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
		CU_ASSERT(st.state == CBT_REBUILD_RUNNING);
		gone = i == 1;
		if (gone) {
			spdk_bdev_unregister(&g_target->bdev, NULL, NULL);
			poll_threads();
		} else {
			CU_ASSERT(bdev_cbt_cancel_rebuild(id, &copied) == 0);
			CU_ASSERT(copied > 0);
		}
		/* within the poller's period, not at the end of the window */
		spdk_delay_us(100000);
		poll_threads();
		CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
		CU_ASSERT(st.state == (gone ? CBT_REBUILD_ABORTED : CBT_REBUILD_CANCELLED));
	}
	/* the delta is all there, chunks copied or not */
	close_epoch("e1");
	CU_ASSERT(live_count() == 160);
	spdk_io_device_unregister(g_target, NULL);
	poll_threads();
	ut_disk_plug(g_target);
	cbt_teardown();
}

/* A window that ends while the last flush is in flight starts nothing again: the
 * rebuild ends once. */
static void
test_rebuild_window_ends_during_flush(void)
{
	cbt_setup();
	freeze_delta(8, 16);
	/* the whole delta is one window's budget, and one I/O */
	CU_ASSERT(rebuild_start("e1", 1, 1) == 0);
	g_target->hold = true;
	poll_threads();
	CU_ASSERT(ut_disk_release(g_target, 0) == 1);
	poll_threads();
	run_seconds(3);
	/* the flush */
	CU_ASSERT(g_target->held == 1);
	CU_ASSERT(g_target->count[SPDK_BDEV_IO_TYPE_FLUSH] == 1);
	CU_ASSERT(g_rebuilds_done == 0);
	g_target->hold = false;
	ut_disk_release(g_target, 0);
	poll_threads();
	run_seconds(3);
	CU_ASSERT(g_rebuilds_done == 1);
	CU_ASSERT(g_result.completed);
	CU_ASSERT(g_target->count[SPDK_BDEV_IO_TYPE_FLUSH] == 1);
	close_epoch("e1");
	cbt_teardown();
}

/* The target goes away under a rebuild: neither copied nor an I/O error to give up on,
 * and the delta is kept. */
static void
test_rebuild_target_removed(void)
{
	struct cbt_rebuild_status st;
	char id[CBT_REBUILD_ID_MAX];

	cbt_setup();
	freeze_delta(8, 40);
	g_base->hold = true;
	CU_ASSERT(bdev_cbt_start_rebuild("cbt0", "e1", "target", NULL, 0, 2, id) == 0);
	poll_threads();
	spdk_bdev_unregister(&g_target->bdev, NULL, NULL);
	poll_threads();
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(bdev_cbt_get_rebuild_status(id, &st) == 0);
	CU_ASSERT(st.state == CBT_REBUILD_ABORTED || st.state == CBT_REBUILD_FAILED);
	close_epoch("e1");
	CU_ASSERT(live_count() == 40);
	spdk_io_device_unregister(g_target, NULL);
	poll_threads();
	ut_disk_plug(g_target);
	cbt_teardown();
}

/* ── Lifecycle ─────────────────────────────────────────────────────── */

static void
test_create_delete(void)
{
	struct spdk_uuid uuid;
	int rc;

	cbt_setup();
	CU_ASSERT(bdev_cbt_create_disk("base", "cbt0", 64) == -EEXIST);
	/* the base bdev is claimed */
	CU_ASSERT(bdev_cbt_create_disk("base", "cbt1", 64) != 0);
	CU_ASSERT(cbt_find_by_name("cbt1") == NULL);
	uuid = cbt0()->cbt_bdev.uuid;

	/* a base that is not there yet: the cbt comes with it */
	CU_ASSERT(bdev_cbt_create_disk("later", "cbt2", 0) == 0);
	CU_ASSERT(cbt_find_by_name("cbt2") == NULL);
	rc = 1;
	bdev_cbt_delete_disk("cbt2", cbt_deleted, &rc);
	CU_ASSERT(rc == 0);
	rc = 1;
	bdev_cbt_delete_disk("cbt2", cbt_deleted, &rc);
	CU_ASSERT(rc == -ENODEV);

	/* its base bdev goes and comes back: a cbt that came back by itself would pass an
	 * empty bitmap off as a continuous history */
	ut_host_close(&g_host);
	ut_disk_unplug(g_base);
	CU_ASSERT(cbt0() == NULL);
	ut_disk_plug(g_base);
	CU_ASSERT(cbt0() == NULL);
	CU_ASSERT(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	poll_threads();
	CU_ASSERT(spdk_uuid_compare(&uuid, &cbt0()->cbt_bdev.uuid) == 0);
	ut_host_open(&g_host, "cbt0", true);
	cbt_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("vbdev_cbt", NULL, NULL);
	CU_ADD_TEST(suite, test_marks);
	CU_ADD_TEST(suite, test_marks_a_long_range);
	CU_ADD_TEST(suite, test_marks_every_change);
	CU_ADD_TEST(suite, test_marks_match_reference);
	CU_ADD_TEST(suite, test_concurrent_marks_and_freezes);
	CU_ADD_TEST(suite, test_dirty_ranges_limit);
	CU_ADD_TEST(suite, test_growth);
	CU_ADD_TEST(suite, test_write_cache_gained);
	CU_ADD_TEST(suite, test_growth_during_writes);
	CU_ADD_TEST(suite, test_growth_new_channel);
	CU_ADD_TEST(suite, test_growth_twice);
	CU_ADD_TEST(suite, test_growth_no_memory);
	CU_ADD_TEST(suite, test_growth_then_delete);
	CU_ADD_TEST(suite, test_truncated_epoch_gives_no_seed);
	CU_ADD_TEST(suite, test_epoch_covers_member);
	CU_ADD_TEST(suite, test_freeze_during_write);
	CU_ADD_TEST(suite, test_unconsumed_delta_survives);
	CU_ADD_TEST(suite, test_overlapping_epochs);
	CU_ADD_TEST(suite, test_epoch_refusals);
	CU_ADD_TEST(suite, test_epoch_eviction);
	CU_ADD_TEST(suite, test_close_consumed);
	CU_ADD_TEST(suite, test_epoch_covers_the_absence);
	CU_ADD_TEST(suite, test_writes_lost_with_the_power);
	CU_ADD_TEST(suite, test_marks_of_the_raid);
	CU_ADD_TEST(suite, test_forgets_what_is_durable);
	CU_ADD_TEST(suite, test_rotation_and_auto_epoch);
	CU_ADD_TEST(suite, test_rebuild);
	CU_ADD_TEST(suite, test_rebuild_converges);
	CU_ADD_TEST(suite, test_rebuild_io_error);
	CU_ADD_TEST(suite, test_rebuild_waits_for_bdev_io);
	CU_ADD_TEST(suite, test_rebuild_cancelled_without_bdev_io);
	CU_ADD_TEST(suite, test_rebuild_submission_error);
	CU_ADD_TEST(suite, test_rebuild_of_truncated_epoch);
	CU_ADD_TEST(suite, test_rebuild_guards_epoch);
	CU_ADD_TEST(suite, test_rebuild_status_says_what_is_left);
	CU_ADD_TEST(suite, test_rebuild_of_nothing);
	CU_ADD_TEST(suite, test_rebuild_bandwidth_limit);
	CU_ADD_TEST(suite, test_rebuild_limit_added_later);
	CU_ADD_TEST(suite, test_rebuild_stopped_while_throttled);
	CU_ADD_TEST(suite, test_rebuild_window_ends_during_flush);
	CU_ADD_TEST(suite, test_rebuild_target_removed);
	CU_ADD_TEST(suite, test_create_delete);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
