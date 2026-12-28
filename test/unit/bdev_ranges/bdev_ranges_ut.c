/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The locks on a range of a bdev, as the series uses them, and the size of the I/O a bdev is
 * handed. A lock that a channel has no memory for is taken back on every channel: the I/O it held
 * runs, the lock that waited for it has its turn, and the same lock succeeds afterwards. */

#include "bdev/ut/ut_ramdisk.h"

#define RANGE_BLOCKS	32

enum form {
	/* Holds the I/O of everyone */
	QUIESCE,
	/* Lets through the I/O of its owner */
	LOCK,
	NUM_FORMS,
};

static struct ut_disk *g_disk;
static struct ut_host g_h[UT_NUM_THREADS];

static void
quiesced(void *ctx, int status)
{
	*(int *)ctx = status;
}

static void
locked(struct lba_range *range, void *ctx, int status)
{
	*(int *)ctx = status;
}

/* A lock looks again every 100 us at the I/O it waits for, channel after channel. */
static void
poll_some_time(void)
{
	int i;

	for (i = 0; i < 2 * UT_NUM_THREADS; i++) {
		poll_threads();
		spdk_delay_us(100);
	}
	poll_threads();
}

static void
range_take(enum form form, int *status)
{
	*status = -EINPROGRESS;
	if (form == QUIESCE) {
		CU_ASSERT(spdk_bdev_quiesce_range(&g_disk->bdev, &g_ut_disk_module, 0, RANGE_BLOCKS,
						  quiesced, status) == 0);
	} else {
		CU_ASSERT(spdk_bdev_lock_lba_range(g_h[0].desc, g_h[0].ch, 0, RANGE_BLOCKS, locked,
						   status) == 0);
	}
}

static int
range_release(enum form form, int *status)
{
	*status = -EINPROGRESS;
	if (form == QUIESCE) {
		CU_ASSERT(spdk_bdev_unquiesce_range(&g_disk->bdev, &g_ut_disk_module, 0, RANGE_BLOCKS,
						    quiesced, status) == 0);
	} else {
		CU_ASSERT(spdk_bdev_unlock_lba_range(g_h[0].desc, g_h[0].ch, 0, RANGE_BLOCKS, locked,
						     status) == 0);
	}
	poll_threads();
	return *status;
}

static void
write_start(int thread, uint64_t lba, uint8_t c)
{
	set_thread(thread);
	ut_host_write_start(&g_h[thread], lba, 1, c);
	set_thread(0);
}

static void
disk_setup(void)
{
	int i;

	ut_setup();
	g_disk = ut_disk_create("d", 128);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		ut_host_open(&g_h[i], "d", true);
	}
	set_thread(0);
}

static void
disk_teardown(void)
{
	int i;

	CU_ASSERT(TAILQ_EMPTY(&g_disk->bdev.internal.locked_ranges));
	CU_ASSERT(TAILQ_EMPTY(&g_disk->bdev.internal.pending_locked_ranges));
	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		ut_host_close(&g_h[i]);
	}
	set_thread(0);
	ut_disk_free(g_disk);
	ut_teardown();
}

static void
run_without_memory(enum form form, int refused_channel)
{
	int status, next, i;

	disk_setup();
	range_take(form, &status);
	g_ut_refused_range = refused_channel + 1;
	/* one that waits for the end of the first */
	next = -EINPROGRESS;
	CU_ASSERT(spdk_bdev_quiesce_range(&g_disk->bdev, &g_ut_disk_module, RANGE_BLOCKS / 2,
					  RANGE_BLOCKS, quiesced, &next) == 0);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		write_start(i, i, 'a');
	}
	poll_some_time();
	CU_ASSERT(g_ut_refused_range == 0);
	CU_ASSERT(status == -ENOMEM);
	CU_ASSERT(next == 0);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		CU_ASSERT(g_h[i].outstanding == 0 && g_h[i].last_status == 0);
	}
	CU_ASSERT(ut_holds(g_disk, 0, UT_NUM_THREADS, 'a'));
	CU_ASSERT(spdk_bdev_unquiesce_range(&g_disk->bdev, &g_ut_disk_module, RANGE_BLOCKS / 2,
					    RANGE_BLOCKS, NULL, NULL) == 0);
	poll_threads();
	CU_ASSERT(TAILQ_EMPTY(&g_disk->bdev.internal.locked_ranges));

	range_take(form, &status);
	poll_threads();
	CU_ASSERT(status == 0);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		write_start(i, i, 'b');
	}
	poll_threads();
	CU_ASSERT(ut_holds(g_disk, 0, UT_NUM_THREADS, 'a'));
	CU_ASSERT(range_release(form, &status) == 0);
	CU_ASSERT(ut_holds(g_disk, 0, UT_NUM_THREADS, 'b'));
	disk_teardown();
}

static void
test_lock_without_memory(void)
{
	enum form form;
	int channel;

	for (form = 0; form < NUM_FORMS; form++) {
		for (channel = 0; channel < UT_NUM_THREADS; channel++) {
			run_without_memory(form, channel);
		}
	}
}

static void
owner_done(struct spdk_bdev_io *io, bool success, void *ctx)
{
	*(int *)ctx = success ? 1 : -EIO;
	spdk_bdev_free_io(io);
}

/* The repair of a mirror reads and writes in the range it locked; the host waits, on its channel
 * too. The lock is the owner's to release. */
static void
test_owner_goes_through(void)
{
	uint8_t *buf = calloc(1, UT_BLOCKLEN);
	int ctx, other;

	SPDK_CU_ASSERT_FATAL(buf != NULL);
	memset(buf, 'r', UT_BLOCKLEN);
	disk_setup();
	range_take(LOCK, &ctx);
	poll_threads();
	CU_ASSERT(ctx == 0);

	write_start(0, 1, 'h');
	write_start(1, 0, 'h');
	CU_ASSERT(spdk_bdev_write_blocks(g_h[0].desc, g_h[0].ch, buf, 0, 1, owner_done, &ctx) == 0);
	poll_threads();
	CU_ASSERT(ctx == 1);
	CU_ASSERT(ut_holds(g_disk, 0, 1, 'r') && ut_holds(g_disk, 1, 1, 0));

	CU_ASSERT(spdk_bdev_unlock_lba_range(g_h[0].desc, g_h[0].ch, 0, RANGE_BLOCKS, locked,
					     &other) == -EINVAL);
	CU_ASSERT(spdk_bdev_unlock_lba_range(g_h[0].desc, g_h[0].ch, 0, RANGE_BLOCKS - 1, locked,
					     &ctx) == -EINVAL);
	set_thread(1);
	CU_ASSERT(spdk_bdev_unlock_lba_range(g_h[1].desc, g_h[1].ch, 0, RANGE_BLOCKS, locked,
					     &ctx) == -EINVAL);
	set_thread(0);
	CU_ASSERT(spdk_bdev_lock_lba_range(g_h[0].desc, g_h[0].ch, 0, 1, locked, NULL) == -EINVAL);
	CU_ASSERT(ut_holds(g_disk, 0, 1, 'r') && ut_holds(g_disk, 1, 1, 0));

	CU_ASSERT(range_release(LOCK, &ctx) == 0);
	CU_ASSERT(ut_holds(g_disk, 0, 2, 'h'));
	disk_teardown();
	free(buf);
}

/* Only a quiesce that is not there yet is given up, and only by its module. */
static void
test_cancel_is_for_a_quiesce(void)
{
	struct spdk_bdev_module other = {};
	int status;

	disk_setup();
	g_disk->hold = true;
	write_start(1, 0, 'a');
	poll_threads();

	range_take(LOCK, &status);
	poll_threads();
	CU_ASSERT(spdk_bdev_quiesce_range_cancel(&g_disk->bdev, &g_ut_disk_module, 0,
			RANGE_BLOCKS) == -ENOENT);
	CU_ASSERT(status == -EINPROGRESS);
	g_disk->hold = false;
	set_thread(1);
	CU_ASSERT(ut_disk_release(g_disk, 0) == 1);
	set_thread(0);
	poll_some_time();
	CU_ASSERT(status == 0);
	CU_ASSERT(range_release(LOCK, &status) == 0);

	CU_ASSERT(spdk_bdev_quiesce_range_cancel(&g_disk->bdev, &other, 0, RANGE_BLOCKS) == -EINVAL);
	/* given up before any channel has seen it */
	range_take(QUIESCE, &status);
	CU_ASSERT(spdk_bdev_quiesce_range_cancel(&g_disk->bdev, &g_ut_disk_module, 0,
			RANGE_BLOCKS) == 0);
	write_start(1, 0, 'b');
	poll_threads();
	CU_ASSERT(status == -ECANCELED);
	CU_ASSERT(ut_holds(g_disk, 0, 1, 'b'));
	disk_teardown();
}

/* The I/O to what a bdev grew by waits for the end of its quiesce too, which does come. */
static void
test_bdev_grows_while_quiesced(void)
{
	uint64_t num_blocks;
	int status = -EINPROGRESS;

	disk_setup();
	num_blocks = g_disk->bdev.blockcnt;
	CU_ASSERT(spdk_bdev_quiesce(&g_disk->bdev, &g_ut_disk_module, quiesced, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
	ut_disk_grow(g_disk, 2 * num_blocks);
	write_start(1, num_blocks, 'a');
	poll_threads();
	CU_ASSERT(g_h[1].outstanding == 1);

	status = -EINPROGRESS;
	CU_ASSERT(spdk_bdev_unquiesce(&g_disk->bdev, &g_ut_disk_module, quiesced, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
	CU_ASSERT(g_h[1].outstanding == 0 && ut_holds(g_disk, num_blocks, 1, 'a'));
	disk_teardown();
}

/* The largest I/O a bdev that wants aligned buffers is handed, with buffers of 132 KiB. */
static void
test_max_rw_size(void)
{
	static const struct {
		uint32_t	blocklen;
		uint32_t	md_len;
		bool		interleaved;
		uint32_t	alignment;
		uint32_t	write_unit_size;
		uint32_t	module_max;
		uint32_t	expected;
	} t[] = {
		/* whole pages, of data */
		{ 512, 0, false, 512, 1, 0, 256 },
		{ 1024, 0, false, 512, 1, 0, 128 },
		{ 512, 8, false, 512, 1, 0, 256 },
		{ 512, 0, false, 512, 2, 0, 256 },
		{ 512, 0, false, 128 * 1024, 1, 0, 8 },
		/* the module's own limit, when it is the lower one */
		{ 512, 0, false, 512, 1, 100, 100 },
		{ 512, 0, false, 512, 1, 1000, 256 },
		/* no whole number of blocks in a page, or of pages in a block */
		{ 520, 8, true, 512, 1, 0, 258 },
		{ 8192, 0, false, 512, 1, 0, 16 },
		{ 512, 0, false, 512, 16, 0, 256 },
		{ 512, 0, false, 512, 5, 0, 260 },
		/* no aligned buffer wanted */
		{ 512, 0, false, 1, 1, 0, 0 },
	};
	struct spdk_iobuf_opts opts;
	struct ut_disk disk;
	struct spdk_bdev *bdev = &disk.bdev;
	size_t i;

	ut_setup();
	spdk_iobuf_get_opts(&opts, sizeof(opts));
	SPDK_CU_ASSERT_FATAL(opts.large_bufsize == 132 * 1024);
	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		memset(&disk, 0, sizeof(disk));
		bdev->name = "m";
		bdev->product_name = "ut disk";
		bdev->ctxt = &disk;
		bdev->fn_table = &g_ut_disk_fn_table;
		bdev->module = &g_ut_disk_module;
		bdev->blockcnt = 1024;
		bdev->blocklen = t[i].blocklen;
		bdev->md_len = t[i].md_len;
		bdev->md_interleave = t[i].interleaved;
		bdev->required_alignment = spdk_u32log2(t[i].alignment);
		bdev->write_unit_size = t[i].write_unit_size;
		bdev->max_rw_size = t[i].module_max;
		SPDK_CU_ASSERT_FATAL(spdk_bdev_register(bdev) == 0);
		poll_threads();
		CU_ASSERT(bdev->max_rw_size == t[i].expected);
		if (bdev->max_rw_size != t[i].expected) {
			printf("\n  case %zu: %u blocks", i, bdev->max_rw_size);
		}
		spdk_bdev_unregister(bdev, NULL, NULL);
		poll_threads();
	}
	ut_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("bdev_ranges", NULL, NULL);
	CU_ADD_TEST(suite, test_lock_without_memory);
	CU_ADD_TEST(suite, test_owner_goes_through);
	CU_ADD_TEST(suite, test_cancel_is_for_a_quiesce);
	CU_ADD_TEST(suite, test_bdev_grows_while_quiesced);
	CU_ADD_TEST(suite, test_max_rw_size);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
