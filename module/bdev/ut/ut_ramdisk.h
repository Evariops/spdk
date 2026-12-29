/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Unit-test bench of the out-of-tree bdev modules (cbt, tier). A suite includes this
 * file, then the module's production .c files, and drives them through their public
 * API and through real bdev I/O.
 *
 * Nothing between the test and the module is a model: the bdev layer is the tree's
 * lib/bdev/bdev.c, the threads, pollers and channels are lib/thread's. Only the disks
 * are fake: RAM behind a bdev module of their own, with the faults a test asks for.
 *
 * Time only passes when a test makes it (spdk_delay_us), and nothing runs but in
 * poll_threads(), so an interleaving is written down, not raced for. */

#ifndef UT_RAMDISK_H
#define UT_RAMDISK_H

#include "spdk_internal/cunit.h"
#include "common/lib/ut_multithread.c"
#include "unit/lib/json_mock.c"

#include "spdk/config.h"
/* As the upstream bdev suites: no VTune headers in a unit test. */
#undef SPDK_CONFIG_VTUNE

#include "bdev/bdev.c"

#include "common/lib/bdev/common_stubs.h"

DEFINE_STUB(spdk_memory_domain_pull_data, int, (struct spdk_memory_domain *src_domain,
		void *src_domain_ctx, struct iovec *src_iov, uint32_t src_iov_cnt, struct iovec *dst_iov,
		uint32_t dst_iov_cnt, spdk_memory_domain_data_cpl_cb cpl_cb, void *cpl_cb_arg), -ENOTSUP);
DEFINE_STUB(spdk_memory_domain_push_data, int, (struct spdk_memory_domain *dst_domain,
		void *dst_domain_ctx, struct iovec *dst_iov, uint32_t dst_iovcnt, struct iovec *src_iov,
		uint32_t src_iovcnt, spdk_memory_domain_data_cpl_cb cpl_cb, void *cpl_cb_arg), -ENOTSUP);

#define UT_BLOCKLEN		4096
#define UT_NUM_THREADS		2
/* Per-thread bdev_io cache. With the pool beyond it closed (ut_nomem), a thread has
 * exactly this many bdev_ios, and the next submission is -ENOMEM. */
#define UT_IO_CACHE		8

struct ut_disk {
	struct spdk_bdev	bdev;
	char			name[32];
	uint8_t			*data;
	/* What has reached the medium: data as of the last FLUSH. ut_disk_power_cut()
	 * goes back to it. */
	uint8_t			*durable;

	/* Faults. A type listed here completes FAILED. */
	bool			fail[SPDK_BDEV_NUM_IO_TYPES];
	/* Fail that many WRITEs, then work again. */
	uint32_t		fail_next_writes;
	bool			no_flush;
	/* I/Os wait for ut_disk_release() instead of completing. */
	bool			hold;
	/* Of an NVMe disk: does a command it is passed, and says if it could. */
	bool			(*nvme)(struct ut_disk *d, const struct spdk_nvme_cmd *cmd, void *buf,
					size_t nbytes);

	uint64_t		count[SPDK_BDEV_NUM_IO_TYPES];
	uint64_t		written_blocks;
	uint32_t		held;
	uint32_t		channels;
};

struct ut_disk_io {
	struct ut_disk			*disk;
	TAILQ_ENTRY(ut_disk_io)		link;
};

static TAILQ_HEAD(, ut_disk_io) g_ut_held = TAILQ_HEAD_INITIALIZER(g_ut_held);
static int g_ut_accel_device;

struct spdk_io_channel *
spdk_accel_get_io_channel(void)
{
	return spdk_get_io_channel(&g_ut_accel_device);
}

static int
ut_empty_ch_create(void *io_device, void *ctx)
{
	return 0;
}

static void
ut_empty_ch_destroy(void *io_device, void *ctx)
{
}

static int
ut_disk_ch_create(void *io_device, void *ctx)
{
	((struct ut_disk *)io_device)->channels++;
	return 0;
}

static void
ut_disk_ch_destroy(void *io_device, void *ctx)
{
	((struct ut_disk *)io_device)->channels--;
}

static struct spdk_io_channel *
ut_disk_get_io_channel(void *ctx)
{
	return spdk_get_io_channel(ctx);
}

static int
ut_disk_destruct(void *ctx)
{
	return 0;
}

static bool
ut_disk_io_type_supported(void *ctx, enum spdk_bdev_io_type type)
{
	struct ut_disk *d = ctx;

	switch (type) {
	case SPDK_BDEV_IO_TYPE_READ:
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_RESET:
		return true;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		return !d->no_flush;
	case SPDK_BDEV_IO_TYPE_NVME_IO:
		return d->nvme != NULL;
	default:
		return false;
	}
}

static void
ut_disk_execute(struct ut_disk *d, struct spdk_bdev_io *io)
{
	uint64_t len;
	uint8_t *p;
	int i;

	if (d->fail[io->type]) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	if (io->type == SPDK_BDEV_IO_TYPE_NVME_IO) {
		spdk_bdev_io_complete(io, d->nvme(d, &io->u.nvme_passthru.cmd, io->u.nvme_passthru.buf,
						  io->u.nvme_passthru.nbytes) ?
				      SPDK_BDEV_IO_STATUS_SUCCESS : SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	if (io->type == SPDK_BDEV_IO_TYPE_RESET) {
		/* it has no range */
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	}
	p = d->data + io->u.bdev.offset_blocks * UT_BLOCKLEN;
	len = io->u.bdev.num_blocks * UT_BLOCKLEN;

	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		for (i = 0; i < io->u.bdev.iovcnt; i++) {
			memcpy(io->u.bdev.iovs[i].iov_base, p, io->u.bdev.iovs[i].iov_len);
			p += io->u.bdev.iovs[i].iov_len;
		}
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		if (d->fail_next_writes > 0) {
			d->fail_next_writes--;
			spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
			return;
		}
		for (i = 0; i < io->u.bdev.iovcnt; i++) {
			memcpy(p, io->u.bdev.iovs[i].iov_base, io->u.bdev.iovs[i].iov_len);
			p += io->u.bdev.iovs[i].iov_len;
		}
		d->written_blocks += io->u.bdev.num_blocks;
		break;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
		memset(p, 0, len);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		memcpy(d->durable, d->data, d->bdev.blockcnt * UT_BLOCKLEN);
		break;
	default:
		break;
	}
	spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
}

static void
ut_disk_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct ut_disk *d = io->bdev->ctxt;
	struct ut_disk_io *uio = (struct ut_disk_io *)io->driver_ctx;

	d->count[io->type]++;
	if (d->hold) {
		uio->disk = d;
		d->held++;
		TAILQ_INSERT_TAIL(&g_ut_held, uio, link);
		return;
	}
	ut_disk_execute(d, io);
}

static const struct spdk_bdev_fn_table g_ut_disk_fn_table = {
	.destruct		= ut_disk_destruct,
	.submit_request		= ut_disk_submit,
	.io_type_supported	= ut_disk_io_type_supported,
	.get_io_channel		= ut_disk_get_io_channel,
};

static int
ut_disk_module_init(void)
{
	return 0;
}

static int
ut_disk_get_ctx_size(void)
{
	return sizeof(struct ut_disk_io);
}

static struct spdk_bdev_module g_ut_disk_module = {
	.name		= "ut_disk",
	.module_init	= ut_disk_module_init,
	.get_ctx_size	= ut_disk_get_ctx_size,
};
SPDK_BDEV_MODULE_REGISTER(ut_disk, &g_ut_disk_module)

/* ── Disks ─────────────────────────────────────────────────────────── */

static void
ut_disk_plug(struct ut_disk *d)
{
	uint64_t num_blocks = d->bdev.blockcnt;

	memset(&d->bdev, 0, sizeof(d->bdev));
	d->bdev.name = d->name;
	d->bdev.product_name = "ut disk";
	d->bdev.ctxt = d;
	d->bdev.fn_table = &g_ut_disk_fn_table;
	d->bdev.module = &g_ut_disk_module;
	d->bdev.blocklen = UT_BLOCKLEN;
	d->bdev.blockcnt = num_blocks;
	/* a disk that comes back is the same disk */
	memcpy(&d->bdev.uuid, d->name, spdk_min(sizeof(d->bdev.uuid), strlen(d->name)));
	spdk_io_device_register(d, ut_disk_ch_create, ut_disk_ch_destroy, 0, d->name);
	SPDK_CU_ASSERT_FATAL(spdk_bdev_register(&d->bdev) == 0);
	poll_threads();
}

static inline struct ut_disk *
ut_disk_create(const char *name, uint64_t num_blocks)
{
	struct ut_disk *d = calloc(1, sizeof(*d));

	SPDK_CU_ASSERT_FATAL(d != NULL);
	snprintf(d->name, sizeof(d->name), "%s", name);
	d->data = calloc(num_blocks, UT_BLOCKLEN);
	d->durable = calloc(num_blocks, UT_BLOCKLEN);
	SPDK_CU_ASSERT_FATAL(d->data != NULL && d->durable != NULL);
	d->bdev.blockcnt = num_blocks;
	ut_disk_plug(d);
	return d;
}

/* The bdev goes, as at a hot-remove; the content stays, for ut_disk_plug(). */
static void
ut_disk_unplug(struct ut_disk *d)
{
	spdk_bdev_unregister(&d->bdev, NULL, NULL);
	poll_threads();
	spdk_io_device_unregister(d, NULL);
	poll_threads();
}

/* Grows the disk without polling the threads: whoever has it open is yet to hear of it. */
static inline void
ut_disk_grow_start(struct ut_disk *d, uint64_t num_blocks)
{
	uint64_t old = d->bdev.blockcnt;

	SPDK_CU_ASSERT_FATAL(num_blocks >= old);
	d->data = realloc(d->data, num_blocks * UT_BLOCKLEN);
	d->durable = realloc(d->durable, num_blocks * UT_BLOCKLEN);
	SPDK_CU_ASSERT_FATAL(d->data != NULL && d->durable != NULL);
	memset(d->data + old * UT_BLOCKLEN, 0, (num_blocks - old) * UT_BLOCKLEN);
	memset(d->durable + old * UT_BLOCKLEN, 0, (num_blocks - old) * UT_BLOCKLEN);
	CU_ASSERT(spdk_bdev_notify_blockcnt_change(&d->bdev, num_blocks) == 0);
}

static inline void
ut_disk_grow(struct ut_disk *d, uint64_t num_blocks)
{
	ut_disk_grow_start(d, num_blocks);
	poll_threads();
}

static inline void
ut_disk_free(struct ut_disk *d)
{
	CU_ASSERT(d->held == 0);
	ut_disk_unplug(d);
	CU_ASSERT(d->channels == 0);
	free(d->data);
	free(d->durable);
	free(d);
}

/* Loses what no FLUSH made durable. */
static inline void
ut_disk_power_cut(struct ut_disk *d)
{
	memcpy(d->data, d->durable, d->bdev.blockcnt * UT_BLOCKLEN);
}

/* Completes up to max held I/Os of a disk, in order (0: all those held now), without
 * polling the threads: the next step of the module is the caller's to run. */
static inline uint32_t
ut_disk_release(struct ut_disk *d, uint32_t max)
{
	struct ut_disk_io *uio, *tmp;
	uint32_t n = 0, held = d->held;

	TAILQ_FOREACH_SAFE(uio, &g_ut_held, link, tmp) {
		if (uio->disk != d || n == held || (max != 0 && n == max)) {
			continue;
		}
		TAILQ_REMOVE(&g_ut_held, uio, link);
		d->held--;
		n++;
		ut_disk_execute(d, spdk_bdev_io_from_ctx(uio));
	}
	return n;
}

static inline void
ut_fill(struct ut_disk *d, uint64_t lba, uint64_t num_blocks, uint8_t c)
{
	memset(d->data + lba * UT_BLOCKLEN, c, num_blocks * UT_BLOCKLEN);
}

static inline bool
ut_holds(const struct ut_disk *d, uint64_t lba, uint64_t num_blocks, uint8_t c)
{
	const uint8_t *p = d->data + lba * UT_BLOCKLEN;
	uint64_t i;

	for (i = 0; i < num_blocks * UT_BLOCKLEN; i++) {
		if (p[i] != c) {
			return false;
		}
	}
	return true;
}

/* Closes (or opens again) the bdev_io pool: with it closed only the per-thread cache
 * is left, and submissions past it answer -ENOMEM. */
static inline void
ut_nomem(bool on)
{
	if (on) {
		MOCK_SET(spdk_mempool_get, NULL);
	} else {
		MOCK_CLEAR(spdk_mempool_get);
	}
}

/* ── A host: one descriptor, one channel ───────────────────────────── */

struct ut_host {
	struct spdk_bdev_desc	*desc;
	struct spdk_io_channel	*ch;
	uint8_t			*buf;
	uint32_t		outstanding;
	int			last_status;	/* 0, or -EIO */
};

static void
ut_host_event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
}

static inline void
ut_host_open(struct ut_host *h, const char *bdev_name, bool write)
{
	memset(h, 0, sizeof(*h));
	SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext(bdev_name, write, ut_host_event_cb, h,
			     &h->desc) == 0);
	h->ch = spdk_bdev_get_io_channel(h->desc);
	SPDK_CU_ASSERT_FATAL(h->ch != NULL);
	h->buf = calloc(256, UT_BLOCKLEN);
	SPDK_CU_ASSERT_FATAL(h->buf != NULL);
}

static inline void
ut_host_close(struct ut_host *h)
{
	CU_ASSERT(h->outstanding == 0);
	spdk_put_io_channel(h->ch);
	poll_threads();
	spdk_bdev_close(h->desc);
	poll_threads();
	free(h->buf);
}

static void
ut_host_done(struct spdk_bdev_io *io, bool success, void *ctx)
{
	struct ut_host *h = ctx;

	h->outstanding--;
	h->last_status = success ? 0 : -EIO;
	spdk_bdev_free_io(io);
}

/* Sends a write and returns without waiting for it. */
static inline void
ut_host_write_start(struct ut_host *h, uint64_t lba, uint64_t num_blocks, uint8_t c)
{
	memset(h->buf, c, num_blocks * UT_BLOCKLEN);
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	SPDK_CU_ASSERT_FATAL(spdk_bdev_write_blocks(h->desc, h->ch, h->buf, lba, num_blocks,
			     ut_host_done, h) == 0);
}

static inline int
ut_host_write(struct ut_host *h, uint64_t lba, uint64_t num_blocks, uint8_t c)
{
	ut_host_write_start(h, lba, num_blocks, c);
	poll_threads();
	return h->last_status;
}

/* Reads into h->buf. */
static inline int
ut_host_read(struct ut_host *h, uint64_t lba, uint64_t num_blocks)
{
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	SPDK_CU_ASSERT_FATAL(spdk_bdev_read_blocks(h->desc, h->ch, h->buf, lba, num_blocks,
			     ut_host_done, h) == 0);
	poll_threads();
	return h->last_status;
}

static inline int
ut_host_flush(struct ut_host *h, uint64_t lba, uint64_t num_blocks)
{
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	SPDK_CU_ASSERT_FATAL(spdk_bdev_flush_blocks(h->desc, h->ch, lba, num_blocks,
			     ut_host_done, h) == 0);
	poll_threads();
	return h->last_status;
}

/* ── Setup / teardown ──────────────────────────────────────────────── */

static void
ut_bdev_init_done(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static void
ut_flag_done(void *ctx)
{
	*(bool *)ctx = true;
}

static void
ut_setup(void)
{
	struct spdk_bdev_opts opts = {};
	int rc = -EINPROGRESS;

	allocate_cores(UT_NUM_THREADS);
	allocate_threads(UT_NUM_THREADS);
	set_thread(0);

	spdk_bdev_get_opts(&opts, sizeof(opts));
	opts.bdev_io_pool_size = 4096;
	opts.bdev_io_cache_size = UT_IO_CACHE;
	CU_ASSERT(spdk_bdev_set_opts(&opts) == 0);

	CU_ASSERT(spdk_iobuf_initialize() == 0);
	spdk_io_device_register(&g_ut_accel_device, ut_empty_ch_create, ut_empty_ch_destroy, 0, NULL);
	spdk_bdev_initialize(ut_bdev_init_done, &rc);
	poll_threads();
	CU_ASSERT(rc == 0);
}

static void
ut_teardown(void)
{
	bool bdev_done = false, iobuf_done = false;

	ut_nomem(false);
	set_thread(0);
	poll_threads();
	CU_ASSERT(TAILQ_EMPTY(&g_ut_held));
	spdk_bdev_finish(ut_flag_done, &bdev_done);
	poll_threads();
	spdk_io_device_unregister(&g_ut_accel_device, NULL);
	spdk_iobuf_finish(ut_flag_done, &iobuf_done);
	poll_threads();
	CU_ASSERT(bdev_done && iobuf_done);
	/* free_threads() waits for the threads to exit, and a poller the module forgot
	 * keeps one from exiting: say so instead of spinning. An unregistered one is
	 * reaped when its period next elapses. */
	spdk_delay_us(60 * SPDK_SEC_TO_USEC);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(!spdk_thread_has_pollers(g_ut_threads[0].thread));
	free_threads();
	free_cores();
}

#endif /* UT_RAMDISK_H */
