/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The end of the code under test: from here on, the calls ut_faults.h fails are plain calls
 * again. */

#undef malloc
#undef calloc
#undef realloc
#undef reallocarray
#undef strdup
#undef strndup
#undef spdk_malloc
#undef spdk_zmalloc
#undef spdk_dma_malloc
#undef spdk_dma_zmalloc
#undef spdk_sprintf_alloc
#undef spdk_bit_array_create
#undef spdk_bit_array_resize
#undef spdk_bdev_get_io_channel
#undef spdk_bdev_open_ext
#undef UT_FAULT_SUBMIT
#undef spdk_bdev_read
#undef spdk_bdev_write
#undef spdk_bdev_read_blocks
#undef spdk_bdev_write_blocks
#undef spdk_bdev_read_blocks_with_md
#undef spdk_bdev_write_blocks_with_md
#undef spdk_bdev_readv_blocks
#undef spdk_bdev_writev_blocks
#undef spdk_bdev_readv_blocks_ext
#undef spdk_bdev_writev_blocks_ext
#undef spdk_bdev_write_zeroes_blocks
#undef spdk_bdev_unmap_blocks
#undef spdk_bdev_flush_blocks
#undef spdk_bdev_copy_blocks
#undef spdk_bdev_reset
#undef spdk_bdev_abort
#undef spdk_bdev_queue_io_wait
#undef SPDK_POLLER_REGISTER
#define SPDK_POLLER_REGISTER(fn, arg, period_us) \
	spdk_poller_register_named(fn, arg, period_us, #fn)
