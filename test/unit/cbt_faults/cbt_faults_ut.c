/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Every allocation, submission and disk I/O of the cbt module, failed in its turn. What
 * must hold whatever failed: an error is told, or the work is done; a chunk whose write
 * may have reached the base is dirty, live or frozen; the same call succeeds afterwards. */

#include "bdev/ut/ut_ramdisk.h"

#include "../ut_faults.h"
#include "../ut_faulty_disk.h"

#include "bdev/cbt/vbdev_cbt.c"
#include "bdev/raid/bdev_raid_outcomes.c"

static const char *const g_scope[] = { "cbt/vbdev_cbt.c", "ut_faulty_disk.h", NULL };

/* 64 KiB chunks of 4 KiB blocks */
#define CHUNK		16
#define NUM_CHUNKS	64
#define NUM_BLOCKS	(NUM_CHUNKS * CHUNK - 5)

static struct ut_disk *g_base, *g_target;
static struct ut_host g_host;

static void
base_setup(void)
{
	ut_setup();
	g_base = ut_disk_create("base", NUM_BLOCKS);
	g_target = ut_disk_create("target", NUM_BLOCKS);
	ut_disk_faulty(g_base);
	ut_disk_faulty(g_target);
	ut_fill(g_base, 0, NUM_BLOCKS, 'o');
	ut_fill(g_target, 0, NUM_BLOCKS, 'o');
}

static void
cbt_setup(void)
{
	base_setup();
	SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	poll_threads();
	ut_host_open(&g_host, "cbt0", true);
}

static void
cbt_deleted(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static void
base_teardown(void)
{
	CU_ASSERT(TAILQ_EMPTY(&g_cbt_nodes));
	CU_ASSERT(TAILQ_EMPTY(&g_bdev_names));
	ut_disk_free(g_base);
	ut_disk_free(g_target);
	ut_teardown();
}

static void
cbt_teardown(void)
{
	int rc = -EINPROGRESS;

	/* the registry forgets finished rebuilds a minute later */
	spdk_delay_us(2 * CBT_REBUILD_GC_DELAY_US);
	poll_threads();
	ut_host_close(&g_host);
	bdev_cbt_delete_disk("cbt0", cbt_deleted, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	base_teardown();
}

static struct vbdev_cbt *
cbt0(void)
{
	return cbt_find_by_name("cbt0");
}

static bool
is_set(const uint64_t *bitmap, uint64_t chunk)
{
	return (bitmap[chunk / 64] & (1ULL << (chunk % 64))) != 0;
}

/* The chunk is in the live bitmap, the previous window, or the delta an epoch holds. */
static bool
is_tracked(uint64_t chunk)
{
	struct cbt_epoch *ep;

	if (is_set(cbt0()->bitmap, chunk) || is_set(cbt0()->bitmap_prev, chunk)) {
		return true;
	}
	TAILQ_FOREACH(ep, &cbt0()->epochs, link) {
		if (ep->bitmap_frozen != NULL && is_set(ep->bitmap_frozen, chunk)) {
			return true;
		}
	}
	return false;
}

/* What the target lacks is tracked, whatever failed. */
static void
check_nothing_lost(void)
{
	uint64_t chunk, len;

	for (chunk = 0; chunk < NUM_CHUNKS; chunk++) {
		len = spdk_min(CHUNK, NUM_BLOCKS - chunk * CHUNK);
		if (memcmp(g_base->data + chunk * CHUNK * UT_BLOCKLEN,
			   g_target->data + chunk * CHUNK * UT_BLOCKLEN, len * UT_BLOCKLEN) != 0) {
			CU_ASSERT(is_tracked(chunk));
		}
	}
}

/* ── Creation ──────────────────────────────────────────────────────── */

static void
run_create(void)
{
	int rc;

	base_setup();
	ut_faults_on();
	rc = bdev_cbt_create_disk("base", "cbt0", 64);
	poll_threads();
	ut_faults_off();
	CU_ASSERT((rc != 0) == ut_fault_fired());
	CU_ASSERT((rc == 0) == (cbt0() != NULL));
	if (rc != 0) {
		CU_ASSERT(rc == -ENOMEM);
		CU_ASSERT(TAILQ_EMPTY(&g_bdev_names));
		/* nor is the base claimed */
		SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	}
	ut_host_open(&g_host, "cbt0", true);
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'n') == 0);
	CU_ASSERT(is_tracked(0));
	cbt_teardown();
}

static void
test_create(void)
{
	CU_ASSERT(ut_each_fault(run_create) > 0);
}

/* A base that comes back later brings its cbt. Without memory it does not, and nothing says
 * so but its absence: another creation of that name must not be taken for a second one. */
static void
run_create_deferred(void)
{
	int rc = -EINPROGRESS;

	base_setup();
	ut_disk_unplug(g_base);
	SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	CU_ASSERT(cbt0() == NULL);
	ut_faults_on();
	ut_disk_plug(g_base);
	ut_faults_off();
	ut_disk_faulty(g_base);
	CU_ASSERT((cbt0() == NULL) == ut_fault_fired());
	if (cbt0() == NULL) {
		/* the pending name is still there, and is deleted as such */
		bdev_cbt_delete_disk("cbt0", cbt_deleted, &rc);
		CU_ASSERT(rc == 0);
		SPDK_CU_ASSERT_FATAL(bdev_cbt_create_disk("base", "cbt0", 64) == 0);
	}
	ut_host_open(&g_host, "cbt0", true);
	cbt_teardown();
}

static void
test_create_deferred(void)
{
	CU_ASSERT(ut_each_fault(run_create_deferred) > 0);
}

/* ── Host I/O ──────────────────────────────────────────────────────── */

static void
run_channel(void)
{
	struct spdk_bdev_desc *desc = NULL;
	struct spdk_io_channel *ch;

	cbt_setup();
	SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext("cbt0", true, ut_host_event_cb, NULL, &desc) == 0);
	set_thread(1);
	ut_faults_on();
	ch = spdk_bdev_get_io_channel(desc);
	ut_faults_off();
	CU_ASSERT((ch == NULL) == ut_fault_fired());
	if (ch == NULL) {
		ch = spdk_bdev_get_io_channel(desc);
		SPDK_CU_ASSERT_FATAL(ch != NULL);
	}
	spdk_put_io_channel(ch);
	poll_threads();
	set_thread(0);
	spdk_bdev_close(desc);
	poll_threads();
	cbt_teardown();
}

/* Where a copy reads */
#define COPY_SRC	(20 * CHUNK)

static int
host_io(enum spdk_bdev_io_type type, uint64_t lba, uint64_t n)
{
	int rc;

	g_host.outstanding++;
	g_host.last_status = -EINPROGRESS;
	switch (type) {
	case SPDK_BDEV_IO_TYPE_READ:
		rc = spdk_bdev_read_blocks(g_host.desc, g_host.ch, g_host.buf, lba, n, ut_host_done,
					   &g_host);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		memset(g_host.buf, 'n', n * UT_BLOCKLEN);
		rc = spdk_bdev_write_blocks(g_host.desc, g_host.ch, g_host.buf, lba, n, ut_host_done,
					    &g_host);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		rc = spdk_bdev_write_zeroes_blocks(g_host.desc, g_host.ch, lba, n, ut_host_done,
						   &g_host);
		break;
	case SPDK_BDEV_IO_TYPE_UNMAP:
		rc = spdk_bdev_unmap_blocks(g_host.desc, g_host.ch, lba, n, ut_host_done, &g_host);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		rc = spdk_bdev_flush_blocks(g_host.desc, g_host.ch, lba, n, ut_host_done, &g_host);
		break;
	case SPDK_BDEV_IO_TYPE_COPY:
		rc = spdk_bdev_copy_blocks(g_host.desc, g_host.ch, lba, COPY_SRC, n, ut_host_done,
					   &g_host);
		break;
	default:
		rc = spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host);
		break;
	}
	SPDK_CU_ASSERT_FATAL(rc == 0);
	poll_threads();
	/* answered, one way or the other */
	SPDK_CU_ASSERT_FATAL(g_host.outstanding == 0);
	return g_host.last_status;
}

static enum spdk_bdev_io_type g_io_type;

static void
run_host_io(void)
{
	int rc;

	cbt_setup();
	ut_fill(g_base, 2 * CHUNK, 3, 'r');
	ut_fill(g_target, 2 * CHUNK, 3, 'r');
	ut_fill(g_base, COPY_SRC, 3, 'c');
	ut_fill(g_target, COPY_SRC, 3, 'c');
	ut_faults_on();
	rc = host_io(g_io_type, 2 * CHUNK, 3);
	ut_faults_off();
	/* waiting for a bdev_io is no error */
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc == 0) {
		switch (g_io_type) {
		case SPDK_BDEV_IO_TYPE_READ:
			CU_ASSERT(g_host.buf[0] == 'r' && g_host.buf[3 * UT_BLOCKLEN - 1] == 'r');
			break;
		case SPDK_BDEV_IO_TYPE_WRITE:
			CU_ASSERT(ut_holds(g_base, 2 * CHUNK, 3, 'n'));
			break;
		case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		case SPDK_BDEV_IO_TYPE_UNMAP:
			CU_ASSERT(ut_holds(g_base, 2 * CHUNK, 3, 0));
			break;
		case SPDK_BDEV_IO_TYPE_COPY:
			CU_ASSERT(ut_holds(g_base, 2 * CHUNK, 3, 'c'));
			break;
		default:
			break;
		}
	}
	check_nothing_lost();
	CU_ASSERT(host_io(g_io_type, 2 * CHUNK, 3) == 0);
	check_nothing_lost();
	cbt_teardown();
}

/* An abort finds its I/O, held by the disk, or says that it did not. */
static void
run_abort(void)
{
	struct ut_host aborter;
	int rc;

	cbt_setup();
	ut_host_open(&aborter, "cbt0", true);
	g_base->hold = true;
	ut_host_write_start(&g_host, 0, 1, 'n');
	poll_threads();
	aborter.outstanding++;
	aborter.last_status = -EINPROGRESS;
	ut_faults_on();
	rc = spdk_bdev_abort(g_host.desc, g_host.ch, &g_host, ut_host_done, &aborter);
	SPDK_CU_ASSERT_FATAL(rc == 0);
	poll_threads();
	ut_faults_off();
	CU_ASSERT(aborter.outstanding == 0);
	CU_ASSERT(aborter.last_status == 0 || ut_fault_fired());
	g_base->hold = false;
	ut_disk_release(g_base, 0);
	poll_threads();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	check_nothing_lost();
	ut_host_close(&aborter);
	cbt_teardown();
}

static void
test_host_io(void)
{
	static const enum spdk_bdev_io_type types[] = {
		SPDK_BDEV_IO_TYPE_READ, SPDK_BDEV_IO_TYPE_WRITE, SPDK_BDEV_IO_TYPE_WRITE_ZEROES,
		SPDK_BDEV_IO_TYPE_UNMAP, SPDK_BDEV_IO_TYPE_FLUSH, SPDK_BDEV_IO_TYPE_RESET,
		SPDK_BDEV_IO_TYPE_COPY,
	};
	size_t i;

	CU_ASSERT(ut_each_fault(run_channel) > 0);
	CU_ASSERT(ut_each_fault(run_abort) > 0);
	for (i = 0; i < SPDK_COUNTOF(types); i++) {
		g_io_type = types[i];
		CU_ASSERT(ut_each_fault(run_host_io) > 0);
	}
}

/* ── Epochs ────────────────────────────────────────────────────────── */

/* The answer of a call without memory, and the same call again. */
#define WITH_FAULT(call) do {						\
	int _rc = (call);						\
	if (_rc != 0) {							\
		CU_ASSERT(_rc == -ENOMEM && ut_fault_fired());		\
		check_nothing_lost();					\
		ut_faults_off();					\
		SPDK_CU_ASSERT_FATAL((call) == 0);			\
	}								\
	check_nothing_lost();						\
} while (0)

static void
run_epoch(void)
{
	struct cbt_dirty_range *r = NULL;
	struct vbdev_cbt_range *seed = NULL;
	uint64_t dirty, total;
	uint32_t n = 0, kb;
	bool truncated;

	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'a') == 0);
	ut_faults_on();
	WITH_FAULT(bdev_cbt_epoch_open("cbt0", "e1", "target", 1, NULL));
	CU_ASSERT(cbt0()->epoch_count == 1);
	CU_ASSERT(ut_host_write(&g_host, 5 * CHUNK, 1, 'a') == 0 || ut_fault_fired());
	WITH_FAULT(bdev_cbt_epoch_freeze("cbt0", "e1"));
	/* a second freeze, whose memory fails with a delta already taken out of the live bitmap */
	CU_ASSERT(ut_host_write(&g_host, 9 * CHUNK, 1, 'a') == 0 || ut_fault_fired());
	WITH_FAULT(bdev_cbt_epoch_freeze("cbt0", "e1"));
	WITH_FAULT(bdev_cbt_epoch_get_dirty_ranges("cbt0", "e1", 0, &r, &n, &dirty, &total, &kb,
			&truncated));
	CU_ASSERT(n == 3 && dirty == 3 && !truncated);
	free(r);
	WITH_FAULT(vbdev_cbt_query_epoch_ranges("cbt0", "e1", 8, &seed, &n));
	CU_ASSERT(n == 3 && seed != NULL);
	free(seed);
	ut_faults_off();
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == 0);
	check_nothing_lost();
	cbt_teardown();
}

/* A member leaves, and an epoch is opened for it if the raid's could not be: its delta is all
 * the member misses, or is refused. */
static void
run_departure(void)
{
	const char *member = "6b1f30f2-4c1d-4e0e-9a55-0c5a1e1c2d3f";
	const char *id = "e1";
	int rc;

	cbt_setup();
	ut_faults_on();
	rc = vbdev_cbt_auto_epoch_open("base", member);
	ut_faults_off();
	CU_ASSERT(rc == 0 || (rc == -ENOMEM && ut_fault_fired()));
	CU_ASSERT(ut_host_write(&g_host, 5 * CHUNK, 1, 'a') == 0);
	if (rc != 0) {
		CU_ASSERT(bdev_cbt_epoch_open("cbt0", id, member, 1, NULL) == 0);
	} else {
		id = TAILQ_FIRST(&cbt0()->epochs)->epoch_id;
	}
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", id) == 0);
	check_nothing_lost();
	CU_ASSERT(vbdev_cbt_epoch_covers_member("cbt0", id, "base", member, 0) ==
		  (ut_fault_fired() ? -ENODATA : 0));
	cbt_teardown();
}

static void
forgotten(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

/* A rotation and a reset answer; one that fails forgets nothing. */
static void
run_forget(void)
{
	int rotated = -EINPROGRESS, reset = -EINPROGRESS;

	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 3 * CHUNK, 1, 'n') == 0);
	spdk_delay_us(CBT_ROTATE_MIN_INTERVAL_US);
	ut_faults_on();
	bdev_cbt_rotate("cbt0", forgotten, &rotated);
	poll_threads();
	check_nothing_lost();
	bdev_cbt_reset("cbt0", forgotten, &reset);
	poll_threads();
	ut_faults_off();
	CU_ASSERT(rotated == 0 || (rotated != -EINPROGRESS && ut_fault_fired()));
	CU_ASSERT(reset == 0 || (reset != -EINPROGRESS && ut_fault_fired()));
	if (reset != 0) {
		check_nothing_lost();
		bdev_cbt_reset("cbt0", forgotten, &reset);
		poll_threads();
		CU_ASSERT(reset == 0);
	}
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "target", 1, NULL) == 0);
	CU_ASSERT(cbt_popcount_bitmap(cbt0()) == 0);
	cbt_teardown();
}

static void
test_epoch(void)
{
	CU_ASSERT(ut_each_fault(run_forget) > 0);
	CU_ASSERT(ut_each_fault(run_epoch) > 0);
	CU_ASSERT(ut_each_fault(run_departure) > 0);
}

/* ── Growth ────────────────────────────────────────────────────────── */

/* The base grows. Without memory for larger bitmaps the cbt keeps its size, what it knows, and
 * tells an epoch that it does not cover the device; the next growth finds the memory. */
static void
run_growth(void)
{
	bool grown;

	cbt_setup();
	CU_ASSERT(ut_host_write(&g_host, 3 * CHUNK, 1, 'n') == 0);
	ut_faults_on();
	ut_disk_grow(g_base, 2 * NUM_BLOCKS);
	poll_threads();
	ut_faults_off();
	grown = cbt0()->total_blocks == 2 * NUM_BLOCKS;
	CU_ASSERT(grown || (cbt0()->total_blocks == NUM_BLOCKS && ut_fault_fired()));
	CU_ASSERT(cbt0()->growth.bitmap == NULL && cbt0()->growth.bitmap_prev == NULL);
	CU_ASSERT(spdk_bdev_get_num_blocks(&cbt0()->cbt_bdev) == cbt0()->total_blocks);
	check_nothing_lost();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "target", 1, NULL) == 0);
	CU_ASSERT(cbt_find_epoch(cbt0(), "e1")->truncated == !grown);

	ut_disk_grow(g_base, 3 * NUM_BLOCKS);
	poll_threads();
	CU_ASSERT(cbt0()->total_blocks == 3 * NUM_BLOCKS);
	CU_ASSERT(ut_host_write(&g_host, 3 * NUM_BLOCKS - 1, 1, 'n') == 0);
	CU_ASSERT(is_tracked((3 * NUM_BLOCKS - 1) / CHUNK));
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);
	check_nothing_lost();
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == 0);
	cbt_teardown();
}

static void
test_growth(void)
{
	CU_ASSERT(ut_each_fault(run_growth) > 0);
}

/* ── Rebuild ───────────────────────────────────────────────────────── */

static struct cbt_rebuild_result g_result;
static int g_rebuilds_done;

static void
rebuild_done(void *ctx, const struct cbt_rebuild_result *result)
{
	g_result = *result;
	g_rebuilds_done++;
}

/* Waits for the end of the rebuild: it ends, whatever failed. */
static void
rebuild_wait(void)
{
	int i;

	for (i = 0; i < 100 && g_rebuilds_done == 0; i++) {
		spdk_delay_us(CBT_REBUILD_THROTTLE_PERIOD_US);
		poll_threads();
	}
	SPDK_CU_ASSERT_FATAL(g_rebuilds_done == 1);
}

static const char *g_rebuild_source;
static uint64_t g_rebuild_mb_sec;

static int
rebuild(void)
{
	int rc;

	g_rebuilds_done = 0;
	rc = bdev_cbt_partial_rebuild("cbt0", "e1", "target", g_rebuild_source, g_rebuild_mb_sec, 2,
				      rebuild_done, NULL);
	if (rc == 0) {
		rebuild_wait();
	} else {
		CU_ASSERT(g_rebuilds_done == 0);
	}
	poll_threads();
	return rc;
}

static void
run_rebuild(void)
{
	uint64_t chunk;
	int rc;

	cbt_setup();
	CU_ASSERT(bdev_cbt_epoch_open("cbt0", "e1", "target", 1, NULL) == 0);
	for (chunk = 0; chunk < 40; chunk += 2) {
		CU_ASSERT(ut_host_write(&g_host, chunk * CHUNK, CHUNK, 'n') == 0);
	}
	CU_ASSERT(ut_host_write(&g_host, (NUM_CHUNKS - 1) * CHUNK, CHUNK - 5, 'n') == 0);
	CU_ASSERT(bdev_cbt_epoch_freeze("cbt0", "e1") == 0);

	ut_faults_on();
	rc = rebuild();
	ut_faults_off();
	if (rc != 0) {
		CU_ASSERT(rc == -ENOMEM && ut_fault_fired());
	} else if (g_result.completed) {
		CU_ASSERT(g_result.error == 0);
		CU_ASSERT(memcmp(g_base->data, g_target->data, NUM_BLOCKS * UT_BLOCKLEN) == 0);
		/* and flushed: it survives the target's power cut */
		ut_disk_power_cut(g_target);
		CU_ASSERT(memcmp(g_base->data, g_target->data, NUM_BLOCKS * UT_BLOCKLEN) == 0);
	} else {
		CU_ASSERT(g_result.error != 0 && ut_fault_fired());
	}
	check_nothing_lost();

	/* nothing holds the epoch, the source nor the target */
	CU_ASSERT(cbt_rebuild_find_active_for_epoch(cbt0(), "e1") == NULL);
	CU_ASSERT(g_target->channels == 0);
	if (rc != 0 || !g_result.completed) {
		SPDK_CU_ASSERT_FATAL(rebuild() == 0);
		CU_ASSERT(g_result.completed);
	}
	CU_ASSERT(memcmp(g_base->data, g_target->data, NUM_BLOCKS * UT_BLOCKLEN) == 0);
	CU_ASSERT(bdev_cbt_epoch_close("cbt0", "e1", CBT_EPOCH_CLOSE_PRESERVE, NULL) == 0);
	cbt_teardown();
}

static void
test_rebuild(void)
{
	/* through the cbt; then from another source, with the cbt held by a descriptor of its
	 * own, and with a limit, which stops the rebuild with nothing in flight */
	g_rebuild_source = NULL;
	g_rebuild_mb_sec = 0;
	CU_ASSERT(ut_each_fault(run_rebuild) > 0);
	g_rebuild_source = "base";
	g_rebuild_mb_sec = 1;
	CU_ASSERT(ut_each_fault(run_rebuild) > 0);
}

/* ── Every fault point of the module was failed ────────────────────── */

static void
test_no_site_missed(void)
{
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_scope;
	CU_initialize_registry();
	suite = CU_add_suite("cbt_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_create);
	CU_ADD_TEST(suite, test_create_deferred);
	CU_ADD_TEST(suite, test_host_io);
	CU_ADD_TEST(suite, test_epoch);
	CU_ADD_TEST(suite, test_growth);
	CU_ADD_TEST(suite, test_rebuild);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();

	return failures;
}
