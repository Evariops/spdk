/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What the kernel is given of a large unmap, or write zeroes, sent to a disk of bdev_uring through
 * the bdev layer. Linux zeroes one range of a disk at a time and holds the rest back meanwhile, so
 * the size and the number of the ranges it has are what the others wait for. The kernel is a
 * stand-in, over a file: an operation ends when the test says so. */

#include "bdev/ut/ut_ramdisk.h"

#include "spdk/fd.h"
#include "spdk/file.h"

#include "bdev/uring/bdev_uring.c"

#define DISK_BLOCKS	(100 * 1024 * 1024 / UT_BLOCKLEN + 1)
#define PIECE_BLOCKS	(8 * 1024 * 1024 / UT_BLOCKLEN)
#define NUM_PIECES	13
#define RING		SPDK_URING_QUEUE_DEPTH

DEFINE_STUB(spdk_memory_domain_get_first, struct spdk_memory_domain *, (const char *id), NULL);

/* A ring, laid out as liburing's inline functions read it */
static struct {
	struct io_uring		*r;
	unsigned		sq_head, sq_tail, cq_head, cq_tail, flags;
	struct io_uring_sqe	sqes[RING];
	struct io_uring_cqe	cqes[RING];
	/* The operations the kernel has: those of sqes from done on */
	unsigned		done;
	/* It punches no hole */
	bool			no_hole;
} g_ring;

static char g_path[] = "/tmp/uring_ranges.XXXXXX";
static struct ut_host g_h;

int
io_uring_queue_init(unsigned entries, struct io_uring *r, unsigned flags)
{
	memset(&g_ring, 0, sizeof(g_ring));
	memset(r, 0, sizeof(*r));
	g_ring.r = r;
	r->sq.ring_entries = r->cq.ring_entries = RING;
	r->sq.ring_mask = r->cq.ring_mask = RING - 1;
	r->sq.khead = &g_ring.sq_head;
	r->sq.ktail = &g_ring.sq_tail;
	r->sq.kflags = &g_ring.flags;
	r->sq.sqes = g_ring.sqes;
	r->cq.khead = &g_ring.cq_head;
	r->cq.ktail = &g_ring.cq_tail;
	r->cq.cqes = g_ring.cqes;
	return 0;
}

void
io_uring_queue_exit(struct io_uring *r)
{
}

int
io_uring_submit(struct io_uring *r)
{
	int n = r->sq.sqe_tail - g_ring.sq_head;

	g_ring.sq_head += n;
	return n;
}

int
io_uring_submit_and_wait(struct io_uring *r, unsigned wait_nr)
{
	SPDK_CU_ASSERT_FATAL(false);	/* a file is asked for no discard */
	return -EINVAL;
}

int
__io_uring_get_cqe(struct io_uring *r, struct io_uring_cqe **cqe_ptr, unsigned submit, unsigned wait_nr,
		   sigset_t *sigmask)
{
	*cqe_ptr = NULL;
	return -EAGAIN;
}

/* The operation after so many of those the kernel has; NULL: it has no more */
static struct io_uring_sqe *
kernel_has(unsigned after)
{
	return g_ring.done + after >= g_ring.sq_head ? NULL :
	       &g_ring.sqes[(g_ring.done + after) & (RING - 1)];
}

/* Runs the oldest, and returns what it was. */
static struct io_uring_sqe
kernel_run(void)
{
	struct io_uring_sqe sqe, *next = kernel_has(0);
	struct io_uring_cqe *cqe = &g_ring.cqes[g_ring.cq_tail & (RING - 1)];
	int rc;

	SPDK_CU_ASSERT_FATAL(next != NULL);
	sqe = *next;
	g_ring.done++;
	switch (sqe.opcode) {
	case IORING_OP_FALLOCATE:
		if (g_ring.no_hole && sqe.len == URING_PUNCH_HOLE) {
			rc = -EOPNOTSUPP;
			break;
		}
		/* not every filesystem has a ZERO_RANGE, and the kernel stood for has */
		rc = fallocate(sqe.fd, URING_PUNCH_HOLE, sqe.off, sqe.addr);
		break;
	case IORING_OP_WRITEV:
		rc = pwritev(sqe.fd, (void *)(uintptr_t)sqe.addr, sqe.len, sqe.off);
		break;
	case IORING_OP_READV:
		rc = preadv(sqe.fd, (void *)(uintptr_t)sqe.addr, sqe.len, sqe.off);
		break;
	default:
		rc = -EINVAL;
	}
	CU_ASSERT(rc >= 0 || rc == -EOPNOTSUPP);
	cqe->user_data = sqe.user_data;
	cqe->res = rc;
	g_ring.cq_tail++;
	poll_threads();
	return sqe;
}

static void
disk_up(void)
{
	struct bdev_uring_opts opts = { .name = "disk", .filename = g_path };
	int fd;

	strcpy(g_path + strlen(g_path) - 6, "XXXXXX");
	fd = mkstemp(g_path);
	SPDK_CU_ASSERT_FATAL(fd >= 0);
	SPDK_CU_ASSERT_FATAL(ftruncate(fd, (off_t)DISK_BLOCKS * UT_BLOCKLEN) == 0);
	close(fd);
	opts.block_size = UT_BLOCKLEN;
	ut_setup();
	SPDK_CU_ASSERT_FATAL(create_uring_bdev(&opts) != NULL);
	poll_threads();
	ut_host_open(&g_h, "disk", true);
}

static void
disk_down(void)
{
	int rc = -EINPROGRESS;

	ut_host_close(&g_h);
	delete_uring_bdev("disk", ut_bdev_init_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
	unlink(g_path);
	ut_teardown();
}

static void
clear_start(struct ut_host *h, enum spdk_bdev_io_type type, uint64_t lba, uint64_t num_blocks)
{
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	if (type == SPDK_BDEV_IO_TYPE_UNMAP) {
		SPDK_CU_ASSERT_FATAL(spdk_bdev_unmap_blocks(h->desc, h->ch, lba, num_blocks, ut_host_done,
				     h) == 0);
	} else {
		SPDK_CU_ASSERT_FATAL(spdk_bdev_write_zeroes_blocks(h->desc, h->ch, lba, num_blocks,
				     ut_host_done, h) == 0);
	}
	poll_threads();
}

/* The whole disk is cleared in pieces, two of which are in the kernel, whole and in order. A write
 * is sent to it meanwhile, not behind what is left to clear. */
static void
test_a_whole_disk(void)
{
	static const enum spdk_bdev_io_type types[] = {
		SPDK_BDEV_IO_TYPE_UNMAP, SPDK_BDEV_IO_TYPE_WRITE_ZEROES
	};
	static uint8_t zeroes[UT_BLOCKLEN];
	struct ut_host other = {};
	struct io_uring_sqe sqe;
	uint64_t lba, num_blocks;
	size_t t;

	for (t = 0; t < SPDK_COUNTOF(types); t++) {
		disk_up();
		ut_host_write_start(&g_h, DISK_BLOCKS - 1, 1, 'a');
		poll_threads();
		kernel_run();
		CU_ASSERT(g_h.last_status == 0);
		ut_host_open(&other, "disk", true);

		clear_start(&g_h, types[t], 0, DISK_BLOCKS);
		for (lba = 0; lba < DISK_BLOCKS; lba += num_blocks) {
			num_blocks = spdk_min(DISK_BLOCKS - lba, PIECE_BLOCKS);
			CU_ASSERT(g_h.last_status == -EINPROGRESS);
			/* the bdev layer sends 8, and the next 8 once they ended */
			CU_ASSERT((kernel_has(1) != NULL) == (lba + num_blocks < DISK_BLOCKS &&
							      lba / PIECE_BLOCKS % 8 != 7));
			SPDK_CU_ASSERT_FATAL(kernel_has(2) == NULL);
			if (lba == 0) {
				ut_host_write_start(&other, 0, 1, 'b');
				poll_threads();
				CU_ASSERT(kernel_has(2) != NULL && kernel_has(2)->opcode == IORING_OP_WRITEV);
				kernel_run();
				kernel_run();
				CU_ASSERT(kernel_run().opcode == IORING_OP_WRITEV);
				CU_ASSERT(other.last_status == 0);
				lba += num_blocks;
				continue;
			}
			sqe = kernel_run();
			CU_ASSERT(sqe.opcode == IORING_OP_FALLOCATE);
			CU_ASSERT(sqe.off == lba * UT_BLOCKLEN);
			CU_ASSERT(sqe.addr == num_blocks * UT_BLOCKLEN);
		}
		CU_ASSERT(g_h.last_status == 0);
		CU_ASSERT(kernel_has(0) == NULL);
		CU_ASSERT(g_ring.done == 1 + 1 + NUM_PIECES);

		ut_host_close(&other);
		g_h.outstanding++;
		CU_ASSERT(spdk_bdev_read_blocks(g_h.desc, g_h.ch, g_h.buf, DISK_BLOCKS - 1, 1, ut_host_done,
						&g_h) == 0);
		poll_threads();
		kernel_run();
		CU_ASSERT(memcmp(g_h.buf, zeroes, sizeof(zeroes)) == 0);
		disk_down();
	}
}

/* A drive that refuses to make the hole it announced is asked no more, and what is left of the disk
 * is not zeroed instead: the kernel would write all of it. An unmap that was sent before is, if it
 * is small. The bdev announces no unmap any more. */
static void
test_no_hole(void)
{
	struct ut_host small = {};

	disk_up();
	CU_ASSERT(spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(g_h.desc), SPDK_BDEV_IO_TYPE_UNMAP));
	ut_host_open(&small, "disk", true);
	g_ring.no_hole = true;
	clear_start(&g_h, SPDK_BDEV_IO_TYPE_UNMAP, 0, DISK_BLOCKS);
	clear_start(&small, SPDK_BDEV_IO_TYPE_UNMAP, 100, 4);
	CU_ASSERT(kernel_run().len == URING_PUNCH_HOLE);
	CU_ASSERT(kernel_run().len == URING_PUNCH_HOLE);
	CU_ASSERT(small.last_status == -EINPROGRESS);
	SPDK_CU_ASSERT_FATAL(kernel_has(0) != NULL && kernel_has(1) == NULL);
	CU_ASSERT(kernel_has(0)->len == URING_ZERO_RANGE);
	CU_ASSERT(kernel_has(0)->addr == 4 * UT_BLOCKLEN);
	kernel_run();
	CU_ASSERT(small.last_status == 0);
	spdk_delay_us(SPDK_SEC_TO_USEC);
	poll_threads();
	CU_ASSERT(g_h.last_status == -EIO);
	CU_ASSERT(kernel_has(0) == NULL);

	CU_ASSERT(!spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(g_h.desc), SPDK_BDEV_IO_TYPE_UNMAP));
	clear_start(&g_h, SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 0, PIECE_BLOCKS);
	CU_ASSERT(kernel_run().len == URING_ZERO_RANGE);
	CU_ASSERT(g_h.last_status == 0);
	ut_host_close(&small);
	disk_down();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	CU_initialize_registry();
	suite = CU_add_suite("uring_ranges", NULL, NULL);
	CU_ADD_TEST(suite, test_a_whole_disk);
	CU_ADD_TEST(suite, test_no_hole);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
