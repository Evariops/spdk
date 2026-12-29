/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* A disk of bdev_aio created with "fallocate" clears a range in the reactor's thread, which serves
 * nobody meanwhile. How much of a large one it does between two rounds of its pollers. */

#include "bdev/ut/ut_ramdisk.h"

#include "spdk/fd.h"

static int ut_fallocate(int fd, int mode, off_t offset, off_t len);
#define fallocate ut_fallocate
#include "bdev/aio/bdev_aio.c"
#undef fallocate

#define DISK_BYTES	(100 * 1024 * 1024 + UT_BLOCKLEN)
#define ROUND_BYTES	(8 * 1024 * 1024)

/* Cleared since the last round, and in all */
static int64_t g_round;
static int64_t g_cleared;

static int
ut_fallocate(int fd, int mode, off_t offset, off_t len)
{
	CU_ASSERT(offset == g_cleared);
	g_round += len;
	g_cleared += len;
	return 0;
}

static void
test_a_whole_disk(void)
{
	char path[] = "/tmp/aio_ranges.XXXXXX";
	struct ut_host h;
	int fd, unmap, rc = -EINPROGRESS;

	fd = mkstemp(path);
	SPDK_CU_ASSERT_FATAL(fd >= 0 && ftruncate(fd, DISK_BYTES) == 0);
	close(fd);
	ut_setup();
	SPDK_CU_ASSERT_FATAL(create_aio_bdev("disk", path, UT_BLOCKLEN, false, true, NULL, false) == 0);
	poll_threads();
	ut_host_open(&h, "disk", true);
	CU_ASSERT(spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(h.desc), SPDK_BDEV_IO_TYPE_UNMAP));

	for (unmap = 0; unmap < 2; unmap++) {
		g_round = g_cleared = 0;
		h.outstanding++;
		h.last_status = -EINPROGRESS;
		if (unmap) {
			CU_ASSERT(spdk_bdev_unmap_blocks(h.desc, h.ch, 0, DISK_BYTES / UT_BLOCKLEN,
							 ut_host_done, &h) == 0);
		} else {
			CU_ASSERT(spdk_bdev_write_zeroes_blocks(h.desc, h.ch, 0, DISK_BYTES / UT_BLOCKLEN,
								ut_host_done, &h) == 0);
		}
		CU_ASSERT(g_round > 0 && g_round <= ROUND_BYTES);
		while (h.last_status == -EINPROGRESS) {
			g_round = 0;
			poll_thread_times(0, 1);
			CU_ASSERT(g_round <= ROUND_BYTES);
		}
		CU_ASSERT(h.last_status == 0);
		CU_ASSERT(g_cleared == DISK_BYTES);
	}

	ut_host_close(&h);
	bdev_aio_delete("disk", ut_bdev_init_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	unlink(path);
	ut_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	CU_initialize_registry();
	suite = CU_add_suite("aio_ranges", NULL, NULL);
	CU_ADD_TEST(suite, test_a_whole_disk);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
