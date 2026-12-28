/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point. The suite sees
 * what goes to a queue's ring, and stands for the bdev that a request's own pages go to. */
#include "../../ut_faults.h"

static int ut_submit(struct io_uring *r);
static int ut_enter(struct io_uring *r);
static int ut_zc_rw(bool write, struct iovec *iov, int iovcnt, uint64_t offset, uint64_t num,
		    spdk_bdev_io_completion_cb cb, void *cb_arg,
		    struct spdk_bdev_ext_io_opts *opts);

#define io_uring_submit(r)	ut_submit(r)
#define io_uring_get_events(r)	ut_enter(r)
#undef spdk_bdev_readv_blocks_ext
#define spdk_bdev_readv_blocks_ext(desc, ch, ...) \
	UT_FAULT_SUBMIT("spdk_bdev_readv_blocks_ext", ut_zc_rw(false, __VA_ARGS__))
#undef spdk_bdev_writev_blocks_ext
#define spdk_bdev_writev_blocks_ext(desc, ch, ...) \
	UT_FAULT_SUBMIT("spdk_bdev_writev_blocks_ext", ut_zc_rw(true, __VA_ARGS__))
#include_next "ublk/ublk.c"
#undef io_uring_submit
#undef io_uring_get_events

#include "../../ut_faults_end.h"
