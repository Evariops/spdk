/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The I/Os of a disk of the bench (module/bdev/ut/ut_ramdisk.h) as fault points of
 * ut_faults.h: the runs of ut_each_fault() then fail each of them in its turn, between two
 * allocations, in the order the module sends them. Such a disk also copies and aborts, which
 * the plain one does not.
 *
 * Include it after ut_ramdisk.h and ut_faults.h, and call ut_disk_faulty() on a disk each
 * time it is plugged. */

#ifndef UT_FAULTY_DISK_H
#define UT_FAULTY_DISK_H

static void
ut_faulty_disk_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct ut_disk *d = io->bdev->ctxt;

	if (UT_FAULT("I/O of a disk")) {
		d->count[io->type]++;
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_COPY:
		memmove(d->data + io->u.bdev.offset_blocks * UT_BLOCKLEN,
			d->data + io->u.bdev.copy.src_offset_blocks * UT_BLOCKLEN,
			io->u.bdev.num_blocks * UT_BLOCKLEN);
	/* fallthrough */
	case SPDK_BDEV_IO_TYPE_ABORT:
	case SPDK_BDEV_IO_TYPE_RESET:
		/* they find nothing in flight: a disk that holds its I/Os does not use them */
		d->count[io->type]++;
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	default:
		ut_disk_submit(ch, io);
	}
}

static bool
ut_faulty_disk_io_type_supported(void *ctx, enum spdk_bdev_io_type type)
{
	return type == SPDK_BDEV_IO_TYPE_COPY || type == SPDK_BDEV_IO_TYPE_ABORT ||
	       ut_disk_io_type_supported(ctx, type);
}

static struct spdk_bdev_fn_table g_ut_faulty_disk_fn_table;

static inline void
ut_disk_faulty(struct ut_disk *d)
{
	g_ut_faulty_disk_fn_table = g_ut_disk_fn_table;
	g_ut_faulty_disk_fn_table.submit_request = ut_faulty_disk_submit;
	g_ut_faulty_disk_fn_table.io_type_supported = ut_faulty_disk_io_type_supported;
	d->bdev.fn_table = &g_ut_faulty_disk_fn_table;
	/* the bdev layer asked the plain disk when it was plugged */
	d->bdev.io_type_supported |= 1u << SPDK_BDEV_IO_TYPE_COPY | 1u << SPDK_BDEV_IO_TYPE_ABORT;
}

#endif /* UT_FAULTY_DISK_H */
