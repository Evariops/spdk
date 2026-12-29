/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* A device under a blobstore, in RAM, whose every I/O is a fault point of ut_faults.h, and
 * which loses its power.
 *
 * It has a volatile write cache, and is as unhelpful as a device may be. A flush makes durable
 * what had completed when it was sent, no more. At a power cut (ut_medium_cut) it has kept what
 * a flush covered and, of the writes since, those the test chooses: ut_medium_cuts() of them,
 * from none to all. A write that fails may have landed
 * (g_medium.num_landing). An unmap leaves the
 * content where it is: what a cluster held before is there for its next owner to read.
 */

#ifndef UT_FAULTY_BS_DEV_H
#define UT_FAULTY_BS_DEV_H

#include "spdk/blob.h"
#include "../ut_faults.h"
/* The bench itself finds memory. */
#include "../ut_faults_end.h"

#define UT_LBA			4096
#define UT_MEDIUM_BLOCKS	512

enum ut_medium_op {
	UT_MEDIUM_READ,
	UT_MEDIUM_WRITE,
	UT_MEDIUM_ZERO,
	UT_MEDIUM_UNMAP,
	UT_MEDIUM_FLUSH,
	UT_MEDIUM_COPY,
	UT_MEDIUM_NUM_OPS,
};

struct ut_medium_write {
	uint64_t			lba;
	uint64_t			num_blocks;
	/* The order of the writes: the newest to one block is the one it keeps */
	uint64_t			seq;
	bool				completed;
	/* ut_medium_hash() of each block, after the data */
	uint64_t			*hash;
	TAILQ_ENTRY(ut_medium_write)	link;
	uint8_t				data[];
};

TAILQ_HEAD(ut_medium_writes, ut_medium_write);

struct ut_medium_io {
	struct spdk_bs_dev_cb_args	*cb_args;
	struct spdk_thread		*thread;
	struct ut_medium_write		*write;
	uint64_t			flush_seq;
	enum ut_medium_op		op;
	bool				done;
	int				rc;
	TAILQ_ENTRY(ut_medium_io)	link;
};

TAILQ_HEAD(ut_medium_ios, ut_medium_io);

/* What a power cut leaves for sure, and the write each block of it comes from */
struct ut_medium_durable {
	uint8_t			data[UT_MEDIUM_BLOCKS * UT_LBA];
	/* ut_medium_hash() of each block */
	uint64_t		hash[UT_MEDIUM_BLOCKS];
	uint64_t		seq[UT_MEDIUM_BLOCKS];
	/* The writes no flush covered, oldest first */
	struct ut_medium_writes	cached;
	uint32_t		num_cached;
};

static struct ut_medium_durable g_medium_now, g_medium_at_power_off;
/* What a read finds */
static uint8_t g_medium_data[UT_MEDIUM_BLOCKS * UT_LBA];
static uint64_t g_medium_hash[UT_MEDIUM_BLOCKS];

static struct {
	uint64_t		seq;

	/* So many of the I/Os that fail were done all the same */
	uint32_t		num_landing;
	/* Writes go to the medium past those the cache holds, which stay there */
	bool			through;
	/* A channel always has a request left */
	bool			spare_requests;
	/* The writes and the discards to this LBA wait for ut_medium_release(), which does the newest
	 * first: a device orders nothing between two writes in flight */
	uint64_t		hold_lba;
	/* The writes of zeroes wait too */
	bool			hold_zeroes;
	struct ut_medium_ios	held;
	/* The next I/O to this LBA fails */
	uint64_t		fail_lba;
	/* The power goes with this write, the first being 1: what comes before it is as it was after
	 * the last one */
	uint32_t		cut_at;

	uint64_t		count[UT_MEDIUM_NUM_OPS];
} g_medium;

static inline void
ut_medium_uncache(struct ut_medium_durable *d, struct ut_medium_write *w)
{
	TAILQ_REMOVE(&d->cached, w, link);
	d->num_cached--;
	free(w);
}

/* 0 for zeroes */
static inline uint64_t
ut_medium_hash(const uint8_t *block)
{
	const uint64_t *word = (const uint64_t *)block;
	uint64_t h = 0;
	size_t i;

	for (i = 0; i < UT_LBA / sizeof(*word); i++) {
		h ^= word[i];
		h = (h << 29 | h >> 35) * 0x9e3779b97f4a7c15ULL;
	}
	return h;
}

/* The device is copied several times for each fault: only the blocks that differ. */
static inline void
ut_medium_copy(uint8_t *dst, uint64_t *dst_hash, const uint8_t *src, const uint64_t *src_hash)
{
	uint32_t i;

	for (i = 0; i < UT_MEDIUM_BLOCKS; i++) {
		if (dst_hash[i] != src_hash[i]) {
			dst_hash[i] = src_hash[i];
			memcpy(dst + i * UT_LBA, src + i * UT_LBA, UT_LBA);
		}
	}
}

static inline void
ut_medium_zero(uint8_t *data, uint64_t *hash)
{
	uint32_t i;

	for (i = 0; i < UT_MEDIUM_BLOCKS; i++) {
		if (hash[i] != 0) {
			hash[i] = 0;
			memset(data + i * UT_LBA, 0, UT_LBA);
		}
	}
}

/* A test that writes to g_medium_data itself says so, before ut_medium_settle(). */
static inline void
ut_medium_touch(uint64_t lba)
{
	g_medium_hash[lba] = ut_medium_hash(g_medium_data + lba * UT_LBA);
}

/* A block keeps the newest write that reached it, in whatever order they do. */
static inline void
ut_medium_destage(struct ut_medium_durable *d, const struct ut_medium_write *w)
{
	uint64_t i;

	for (i = 0; i < w->num_blocks; i++) {
		if (d->seq[w->lba + i] < w->seq) {
			d->seq[w->lba + i] = w->seq;
			d->hash[w->lba + i] = w->hash[i];
			memcpy(d->data + (w->lba + i) * UT_LBA, w->data + i * UT_LBA, UT_LBA);
		}
	}
}

static inline void
ut_medium_done(void *arg)
{
	struct ut_medium_io *io = arg;
	struct spdk_bs_dev_cb_args *cb_args = io->cb_args;
	struct ut_medium_write *w, *tmp;
	int rc = io->rc;

	if (io->write != NULL) {
		io->write->completed = true;
	}
	if (io->op == UT_MEDIUM_FLUSH && io->done) {
		TAILQ_FOREACH_SAFE(w, &g_medium_now.cached, link, tmp) {
			if (w->seq <= io->flush_seq) {
				ut_medium_destage(&g_medium_now, w);
				ut_medium_uncache(&g_medium_now, w);
			}
		}
	}
	free(io);
	cb_args->cb_fn(cb_args->channel, cb_args->cb_arg, rc);
}

/* No iovec: zeroes. */
static inline struct ut_medium_write *
ut_medium_write_alloc(uint64_t lba, uint64_t num_blocks, const struct iovec *iov, int iovcnt)
{
	struct ut_medium_write *w = calloc(1, sizeof(*w) +
					   num_blocks * (UT_LBA + sizeof(*w->hash)));
	size_t off = 0;
	uint64_t n;
	int i;

	SPDK_CU_ASSERT_FATAL(w != NULL && lba + num_blocks <= UT_MEDIUM_BLOCKS);
	w->lba = lba;
	w->num_blocks = num_blocks;
	for (i = 0; i < iovcnt; i++) {
		memcpy(w->data + off, iov[i].iov_base, iov[i].iov_len);
		off += iov[i].iov_len;
	}
	SPDK_CU_ASSERT_FATAL(iovcnt == 0 || off == num_blocks * UT_LBA);
	w->hash = (uint64_t *)(w->data + num_blocks * UT_LBA);
	for (n = 0; iovcnt > 0 && n < num_blocks; n++) {
		w->hash[n] = ut_medium_hash(w->data + n * UT_LBA);
	}
	return w;
}

/* The device does it. Returns the write it holds in its cache, if it does. */
static inline struct ut_medium_write *
ut_medium_land(struct ut_medium_write *w)
{
	w->seq = ++g_medium.seq;
	memcpy(g_medium_data + w->lba * UT_LBA, w->data, w->num_blocks * UT_LBA);
	memcpy(&g_medium_hash[w->lba], w->hash, w->num_blocks * sizeof(*w->hash));
	if (g_medium.through) {
		ut_medium_destage(&g_medium_now, w);
		free(w);
		return NULL;
	}
	TAILQ_INSERT_TAIL(&g_medium_now.cached, w, link);
	g_medium_now.num_cached++;
	return w;
}

static inline void ut_medium_power_off(void);

static inline void
ut_medium_submit(enum ut_medium_op op, uint64_t lba, uint64_t num_blocks, struct iovec *iov,
		 int iovcnt, struct spdk_bs_dev_cb_args *cb_args)
{
	struct ut_medium_io *io = calloc(1, sizeof(*io));
	bool failed = UT_FAULT("I/O of the store's device");
	struct ut_medium_write *w;
	/* the iovecs may be longer than that */
	size_t len, off = lba * UT_LBA, end = off + num_blocks * UT_LBA;
	int i;

	SPDK_CU_ASSERT_FATAL(io != NULL);
	if ((op == UT_MEDIUM_WRITE || op == UT_MEDIUM_ZERO) && g_medium.cut_at != 0 &&
	    --g_medium.cut_at == 0) {
		ut_medium_power_off();
	}
	if (g_medium.fail_lba != 0 && lba == g_medium.fail_lba) {
		g_medium.fail_lba = 0;
		failed = true;
	}
	io->cb_args = cb_args;
	io->thread = spdk_get_thread();
	io->op = op;
	io->rc = failed ? -EIO : 0;
	io->done = !failed || g_medium.num_landing > 0;
	if (failed && g_medium.num_landing > 0) {
		g_medium.num_landing--;
	}
	g_medium.count[op]++;
	if (io->done) {
		switch (op) {
		case UT_MEDIUM_READ:
			SPDK_CU_ASSERT_FATAL(lba + num_blocks <= UT_MEDIUM_BLOCKS);
			for (i = 0; i < iovcnt && off < end; i++) {
				len = spdk_min(iov[i].iov_len, end - off);
				memcpy(iov[i].iov_base, g_medium_data + off, len);
				off += len;
			}
			break;
		case UT_MEDIUM_WRITE:
		case UT_MEDIUM_ZERO:
			io->write = ut_medium_write_alloc(lba, num_blocks, iov, iovcnt);
			if ((g_medium.hold_lba != 0 && lba == g_medium.hold_lba) ||
			    (g_medium.hold_zeroes && op == UT_MEDIUM_ZERO)) {
				TAILQ_INSERT_TAIL(&g_medium.held, io, link);
				return;
			}
			io->write = ut_medium_land(io->write);
			break;
		case UT_MEDIUM_UNMAP:
			if (g_medium.hold_lba != 0 && lba == g_medium.hold_lba) {
				TAILQ_INSERT_TAIL(&g_medium.held, io, link);
				return;
			}
			break;
		case UT_MEDIUM_FLUSH:
			/* It covers the writes up to the first one still in flight. */
			io->flush_seq = g_medium.seq;
			TAILQ_FOREACH(w, &g_medium_now.cached, link) {
				if (!w->completed) {
					io->flush_seq = w->seq - 1;
					break;
				}
			}
			break;
		default:
			break;
		}
	}
	spdk_thread_send_msg(spdk_get_thread(), ut_medium_done, io);
}

static inline uint32_t
ut_medium_release(void)
{
	struct ut_medium_io *io;
	uint32_t n = 0;

	g_medium.hold_lba = 0;
	g_medium.hold_zeroes = false;
	while ((io = TAILQ_LAST(&g_medium.held, ut_medium_ios)) != NULL) {
		TAILQ_REMOVE(&g_medium.held, io, link);
		if (io->write != NULL) {
			io->write = ut_medium_land(io->write);
		}
		spdk_thread_send_msg(io->thread, ut_medium_done, io);
		n++;
	}
	return n;
}

/* ── The bs_dev ────────────────────────────────────────────────────── */

static void
ut_medium_read(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, void *payload,
	       uint64_t lba, uint32_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	struct iovec iov = { .iov_base = payload, .iov_len = (size_t)lba_count * UT_LBA };

	ut_medium_submit(UT_MEDIUM_READ, lba, lba_count, &iov, 1, cb_args);
}

static void
ut_medium_write(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, void *payload,
		uint64_t lba, uint32_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	struct iovec iov = { .iov_base = payload, .iov_len = (size_t)lba_count * UT_LBA };

	ut_medium_submit(UT_MEDIUM_WRITE, lba, lba_count, &iov, 1, cb_args);
}

static void
ut_medium_readv(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, struct iovec *iov, int iovcnt,
		uint64_t lba, uint32_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	ut_medium_submit(UT_MEDIUM_READ, lba, lba_count, iov, iovcnt, cb_args);
}

static void
ut_medium_writev(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, struct iovec *iov, int iovcnt,
		 uint64_t lba, uint32_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	ut_medium_submit(UT_MEDIUM_WRITE, lba, lba_count, iov, iovcnt, cb_args);
}

static void
ut_medium_readv_ext(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, struct iovec *iov,
		    int iovcnt, uint64_t lba, uint32_t lba_count,
		    struct spdk_bs_dev_cb_args *cb_args, struct spdk_blob_ext_io_opts *opts)
{
	ut_medium_submit(UT_MEDIUM_READ, lba, lba_count, iov, iovcnt, cb_args);
}

static void
ut_medium_writev_ext(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, struct iovec *iov,
		     int iovcnt, uint64_t lba, uint32_t lba_count,
		     struct spdk_bs_dev_cb_args *cb_args, struct spdk_blob_ext_io_opts *opts)
{
	ut_medium_submit(UT_MEDIUM_WRITE, lba, lba_count, iov, iovcnt, cb_args);
}

static void
ut_medium_flush(struct spdk_bs_dev *dev, struct spdk_io_channel *ch,
		struct spdk_bs_dev_cb_args *cb_args)
{
	ut_medium_submit(UT_MEDIUM_FLUSH, 0, 0, NULL, 0, cb_args);
}

static void
ut_medium_write_zeroes(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, uint64_t lba,
		       uint64_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	ut_medium_submit(UT_MEDIUM_ZERO, lba, lba_count, NULL, 0, cb_args);
}

static void
ut_medium_unmap(struct spdk_bs_dev *dev, struct spdk_io_channel *ch, uint64_t lba,
		uint64_t lba_count, struct spdk_bs_dev_cb_args *cb_args)
{
	ut_medium_submit(UT_MEDIUM_UNMAP, lba, lba_count, NULL, 0, cb_args);
}

static struct spdk_io_channel g_medium_channel;

static struct spdk_io_channel *
ut_medium_create_channel(struct spdk_bs_dev *dev)
{
	return &g_medium_channel;
}

static void
ut_medium_destroy_channel(struct spdk_bs_dev *dev, struct spdk_io_channel *ch)
{
}

/* Those the store has not given back */
static uint32_t g_medium_num_devs;

static void
ut_medium_destroy_dev(struct spdk_bs_dev *dev)
{
	g_medium_num_devs--;
	free(dev);
}

/* A handle on the device: a load has its own, which goes with the store. */
static inline struct spdk_bs_dev *
ut_medium_dev(uint64_t num_blocks)
{
	struct spdk_bs_dev *dev = calloc(1, sizeof(*dev));

	SPDK_CU_ASSERT_FATAL(dev != NULL && num_blocks <= UT_MEDIUM_BLOCKS);
	g_medium_num_devs++;
	dev->create_channel = ut_medium_create_channel;
	dev->destroy_channel = ut_medium_destroy_channel;
	dev->destroy = ut_medium_destroy_dev;
	dev->read = ut_medium_read;
	dev->write = ut_medium_write;
	dev->readv = ut_medium_readv;
	dev->writev = ut_medium_writev;
	dev->readv_ext = ut_medium_readv_ext;
	dev->writev_ext = ut_medium_writev_ext;
	dev->flush = ut_medium_flush;
	dev->write_zeroes = ut_medium_write_zeroes;
	dev->unmap = ut_medium_unmap;
	dev->blockcnt = num_blocks;
	dev->blocklen = UT_LBA;
	dev->phys_blocklen = UT_LBA;
	return dev;
}

/* A channel has so many requests. */
static inline bool
ut_faulty_request(void)
{
	return !g_medium.spare_requests && UT_FAULT("a request of the channel");
}

/* ── The bench ─────────────────────────────────────────────────────── */

static inline void
ut_medium_reset(void)
{
	SPDK_CU_ASSERT_FATAL(g_medium_now.num_cached == 0);
	memset(&g_medium, 0, sizeof(g_medium));
	ut_medium_zero(g_medium_now.data, g_medium_now.hash);
	memset(g_medium_now.seq, 0, sizeof(g_medium_now.seq));
	ut_medium_zero(g_medium_data, g_medium_hash);
	TAILQ_INIT(&g_medium_now.cached);
	TAILQ_INIT(&g_medium.held);
}

/* All of it is durable. */
static inline void
ut_medium_settle(void)
{
	struct ut_medium_write *w;

	while ((w = TAILQ_FIRST(&g_medium_now.cached)) != NULL) {
		SPDK_CU_ASSERT_FATAL(w->completed);
		ut_medium_uncache(&g_medium_now, w);
	}
	ut_medium_copy(g_medium_now.data, g_medium_now.hash, g_medium_data, g_medium_hash);
}

/* Written behind the store's back, and durable. */
static inline void
ut_medium_fill(uint64_t lba, uint64_t num_blocks, uint8_t c)
{
	uint64_t i;

	memset(g_medium_data + lba * UT_LBA, c, num_blocks * UT_LBA);
	memset(g_medium_now.data + lba * UT_LBA, c, num_blocks * UT_LBA);
	ut_medium_touch(lba);
	for (i = 0; i < num_blocks; i++) {
		g_medium_hash[lba + i] = g_medium_now.hash[lba + i] = g_medium_hash[lba];
	}
}

static inline void
ut_medium_move(uint64_t dst, uint64_t src, uint64_t num_blocks)
{
	memcpy(g_medium_data + dst * UT_LBA, g_medium_data + src * UT_LBA, num_blocks * UT_LBA);
	memcpy(g_medium_now.data + dst * UT_LBA, g_medium_data + src * UT_LBA, num_blocks * UT_LBA);
	memcpy(&g_medium_hash[dst], &g_medium_hash[src], num_blocks * sizeof(g_medium_hash[0]));
	memcpy(&g_medium_now.hash[dst], &g_medium_hash[src], num_blocks * sizeof(g_medium_hash[0]));
}

/* The power goes. What the device had is put aside, to come back from it in each of the ways it may,
 * until ut_medium_forget(). What it is asked from there on is to nobody. */
static inline void
ut_medium_power_off(void)
{
	struct ut_medium_durable *off = &g_medium_at_power_off;

	SPDK_CU_ASSERT_FATAL(TAILQ_EMPTY(&g_medium.held));
	ut_medium_copy(off->data, off->hash, g_medium_now.data, g_medium_now.hash);
	memcpy(off->seq, g_medium_now.seq, sizeof(off->seq));
	TAILQ_INIT(&off->cached);
	TAILQ_CONCAT(&off->cached, &g_medium_now.cached, link);
	off->num_cached = g_medium_now.num_cached;
	g_medium_now.num_cached = 0;
}

/* None of the writes the cache held, all of them, each alone, all but each. */
static inline uint32_t
ut_medium_cuts(void)
{
	uint32_t n = g_medium_at_power_off.num_cached;

	return n == 0 ? 1 : n == 1 ? 2 : n == 2 ? 4 : 2 + 2 * n;
}

static inline void
ut_medium_power_on(uint32_t cut)
{
	const struct ut_medium_durable *off = &g_medium_at_power_off;
	struct ut_medium_write *w;
	uint32_t i = 0, n = off->num_cached;

	ut_medium_settle();
	ut_medium_copy(g_medium_now.data, g_medium_now.hash, off->data, off->hash);
	memcpy(g_medium_now.seq, off->seq, sizeof(off->seq));
	TAILQ_FOREACH(w, &off->cached, link) {
		if (cut == 1 || (cut >= 2 && (cut < 2 + n ? i == cut - 2 : i != cut - 2 - n))) {
			ut_medium_destage(&g_medium_now, w);
		}
		i++;
	}
	ut_medium_copy(g_medium_data, g_medium_hash, g_medium_now.data, g_medium_now.hash);
}

static inline void
ut_medium_forget(void)
{
	struct ut_medium_write *w;

	while ((w = TAILQ_FIRST(&g_medium_at_power_off.cached)) != NULL) {
		ut_medium_uncache(&g_medium_at_power_off, w);
	}
}

#endif /* UT_FAULTY_BS_DEV_H */
