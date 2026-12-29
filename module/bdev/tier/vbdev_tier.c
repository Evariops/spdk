/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops. All rights reserved.
 *
 *   bdev_tier — composite vbdev. See vbdev_tier.h.
 *
 *   Design notes:
 *     - One vbdev per node. Bands appended fast->slow; band == one base bdev.
 *     - The low LBA range [0, md_num_blocks) is MIRRORED (RAID1) across two
 *       bands (md_mirror_a / md_mirror_b) so blobstore metadata survives a
 *       single disk loss. The rest is a pure CONCAT.
 *     - Failure is isolated per band: an I/O addressed to a DEGRADED band's
 *       range completes -EIO; the vbdev never reports a global failure.
 *     - The band table IS persisted on disk: one superblock copy per band,
 *       highest seq wins (vbdev_tier_sb.c). The SB is authoritative for
 *       geometry; the CSI control-plane replays create + assemble_band from
 *       the highest-seq SB on agent startup.
 */

#include "vbdev_tier.h"

#include "spdk/rpc.h"
#include "spdk/barrier.h"
#include "spdk/env.h"
#include "spdk/string.h"
#include "spdk/log.h"
#include "spdk/util.h"
#include "spdk/likely.h"
#include "spdk/crc32.h"
#include "spdk/uuid.h"
#include "spdk/dma.h"

static int vbdev_tier_init(void);
static void vbdev_tier_finish(void);
static int vbdev_tier_get_ctx_size(void);
static int vbdev_tier_config_json(struct spdk_json_write_ctx *w);

static struct spdk_bdev_module tier_if = {
	.name		= "tier",
	.module_init	= vbdev_tier_init,
	.module_fini	= vbdev_tier_finish,
	.config_json	= vbdev_tier_config_json,
	.get_ctx_size	= vbdev_tier_get_ctx_size,
};
SPDK_BDEV_MODULE_REGISTER(tier, &tier_if)

/* All composites on this node. */
static TAILQ_HEAD(, vbdev_tier) g_tier_nodes = TAILQ_HEAD_INITIALIZER(g_tier_nodes);

/* Per-IO context. An operation is cut into legs, one per mirror of the metadata it covers
 * and one per band of the data, submitted in order from a cursor so that one short of
 * bdev_ios stops there and goes on later. The original completes with the LAST leg, never
 * while one is in flight: the leg callback holds cb_arg == orig_io. */
struct tier_bdev_io {
	struct spdk_io_channel	*ch;
	int			remaining;	/* legs in flight, plus one while the cursor moves */
	uint64_t		pos;		/* next composite block without a leg */
	uint8_t			md_leg;		/* next mirror for the metadata at pos: 0, 1 */
	uint8_t			md_good;	/* the mirrors that took the metadata part: tier_md_bit() */
	bool			md_retry_done;	/* at most one mirror-failover retry per md read */
	uint32_t		md_read_band;	/* the mirror an md read went to */
	bool			failed;		/* a part with no other copy failed */
	bool			reset_sent;	/* a reset: to one disk at least */
	struct spdk_bdev_io_wait_entry	io_wait;
};

static void vbdev_tier_submit_request(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io);
static int vbdev_tier_destruct(void *ctx);
static void tier_sb_persist_cb(void *cb_arg, int rc);

/* --------------------------------------------------------------------------
 * Band table lookups
 * -------------------------------------------------------------------------- */

struct vbdev_tier *
vbdev_tier_get_by_name(const char *name)
{
	struct vbdev_tier *t;

	TAILQ_FOREACH(t, &g_tier_nodes, link) {
		if (t->bdev.name != NULL && strcmp(t->bdev.name, name) == 0) {
			return t;
		}
	}
	return NULL;
}

struct tier_band *
vbdev_tier_band_by_id(struct vbdev_tier *t, uint32_t band_id)
{
	struct tier_band *b;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (b->band_id == band_id) {
			return b;
		}
	}
	return NULL;
}

struct tier_band *
vbdev_tier_band_of_lba(struct vbdev_tier *t, uint64_t lba, uint64_t *band_offset)
{
	struct tier_band *b;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (tier_band_state(b) == TIER_BAND_RETIRED) {
			continue;
		}
		if (lba >= b->lba_start && lba < b->lba_start + b->num_blocks) {
			if (band_offset) {
				*band_offset = lba - b->lba_start;
			}
			return b;
		}
	}
	return NULL;
}

/* --------------------------------------------------------------------------
 * Fill-accounting provider (registered by the lvol layer; see vbdev_tier.h)
 * -------------------------------------------------------------------------- */

void
vbdev_tier_set_usage_provider(struct vbdev_tier *t, vbdev_tier_usage_fn fn, void *ctx)
{
	t->usage_fn = fn;
	t->usage_ctx = ctx;
}

void
vbdev_tier_clear_usage_provider(struct vbdev_tier *t)
{
	t->usage_fn = NULL;
	t->usage_ctx = NULL;
}

/* --------------------------------------------------------------------------
 * I/O completion
 * -------------------------------------------------------------------------- */

/* Map a base bdev back to its band (leg completions only carry the base bdev_io). On any
 * reactor, while the composite's thread may be closing the desc of another band. */
static struct tier_band *
tier_band_by_base_bdev(struct vbdev_tier *t, struct spdk_bdev *base)
{
	struct tier_band *b;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (__atomic_load_n(&b->base_bdev, __ATOMIC_RELAXED) == base) {
			return b;
		}
	}
	return NULL;
}

/* The md-mirror leg that is NOT `b` (NULL if unmirrored / not found). */
static struct tier_band *
tier_md_other_leg(struct vbdev_tier *t, struct tier_band *b)
{
	uint32_t other = (b != NULL && b->band_id == t->md_mirror_a) ? t->md_mirror_b
			 : t->md_mirror_a;

	if (other == UINT32_MAX) {
		return NULL;
	}
	return vbdev_tier_band_by_id(t, other);
}

static void tier_band_drain_release(struct tier_band *band);

/* Account a leg completion against this reactor's in-flight counter, and perform
 * the channel put a band drain deferred to the LAST completion. Must run AFTER
 * spdk_bdev_free_io(leg_io): the io returns to the base channel's cache, which
 * must still exist. Runs on the submitting reactor, so inflight[] needs no atomics. */
static void
tier_leg_channel_release(struct vbdev_tier *t, struct tier_io_channel *tch,
			 struct spdk_bdev *leg_bdev)
{
	struct tier_band *b = tier_band_by_base_bdev(t, leg_bdev);

	if (b == NULL || b->band_id >= TIER_MAX_BANDS) {
		return;
	}
	assert(tch->inflight[b->band_id] > 0);
	if (tch->inflight[b->band_id] == 0 || --tch->inflight[b->band_id] > 0) {
		return;
	}
	if (tch->drain_deferred[b->band_id]) {
		tch->drain_deferred[b->band_id] = false;
		if (tch->base_ch[b->band_id] != NULL) {
			spdk_put_io_channel(tch->base_ch[b->band_id]);
			tch->base_ch[b->band_id] = NULL;
		}
		tier_band_drain_release(b);
	}
}

/* The DEGRADED persist mutates composite-global SB state owned by t->thread,
 * while a leg completion runs on the submitting reactor — so the persist is
 * funneled through spdk_thread_send_msg. The message re-resolves the composite
 * through g_tier_nodes, never through captured pointers, so a composite torn
 * down while the message was in flight is simply skipped. */
static bool
tier_node_is_live(const struct vbdev_tier *t)
{
	struct vbdev_tier *n;

	TAILQ_FOREACH(n, &g_tier_nodes, link) {
		if (n == t) {
			return true;
		}
	}
	return false;
}

static void
tier_degrade_persist_msg(void *arg)
{
	struct vbdev_tier *t = arg;

	if (tier_node_is_live(t) && t->sb_ready) {
		tier_sb_write_all(t, tier_sb_persist_cb, NULL);
	}
}

/* Take the metadata mirror `leg` for the one that is down; false if the other one is, or
 * this one already. Before its state changes: an operation that finds the state DEGRADED
 * must find md_down set. */
static bool
tier_md_take_down(struct vbdev_tier *t, const struct tier_band *leg)
{
	uint32_t none = UINT32_MAX;

	return __atomic_compare_exchange_n(&t->md_down, &none, leg->band_id, false,
					   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* A write, unmap, write-zeroes or flush that did not land on one mirror of the metadata,
 * while the other may hold it: degrade the mirror, or reads could prefer it. One mirror
 * at a time, whichever of the reactors failing on them comes first: with both degraded
 * nothing would serve the metadata, nor be left to resync from. The last one stays, and
 * the operations it fails are failed to the host. */
static void
tier_degrade_md_leg(struct vbdev_tier *t, struct tier_band *leg)
{
	if (tier_md_other_leg(t, leg) == NULL || !tier_md_take_down(t, leg)) {
		return;
	}
	tier_band_degrade(leg);
	SPDK_ERRLOG("tier '%s': md write failed on band %u — degrading leg\n",
		    t->bdev.name, leg->band_id);
	/* The operation that failed here records it before it is acknowledged; one that
	 * fails altogether leaves it to this. */
	spdk_thread_send_msg(t->thread, tier_degrade_persist_msg, t);
}

/* True iff `band` is an md-mirror leg and the base-physical offset `base_phys`
 * lands inside the mirrored md region [sb_blocks, sb_blocks+md). Classify a
 * completing leg from its own offset, NOT from the whole orig_io range, which
 * mis-classifies a whole-device op. */
static inline bool
tier_leg_is_md(const struct vbdev_tier *t, const struct tier_band *band, uint64_t base_phys)
{
	return band != NULL &&
	       (band->band_id == t->md_mirror_a || band->band_id == t->md_mirror_b) &&
	       base_phys >= t->sb_blocks && base_phys < t->sb_blocks + t->md_num_blocks;
}

static void
tier_md_ack(void *arg)
{
	spdk_bdev_io_complete(arg, SPDK_BDEV_IO_STATUS_SUCCESS);
}

static void
tier_md_nack(void *arg)
{
	spdk_bdev_io_complete(arg, SPDK_BDEV_IO_STATUS_FAILED);
}

static void
tier_md_down_recorded(void *cb_arg, int rc)
{
	struct spdk_bdev_io *orig_io = cb_arg;

	spdk_thread_send_msg(spdk_bdev_io_get_thread(orig_io), rc == 0 ? tier_md_ack : tier_md_nack,
			     orig_io);
}

/* On the composite's thread. The original I/O keeps the composite alive. */
static void
tier_md_record_down(void *arg)
{
	struct spdk_bdev_io *orig_io = arg;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	int rc = 0;

	if (!__atomic_load_n(&t->md_down_durable, __ATOMIC_ACQUIRE)) {
		rc = tier_sb_write_all(t, tier_md_down_recorded, orig_io);
		if (rc == 0) {
			return;
		}
	}
	tier_md_down_recorded(orig_io, rc);
}

#define TIER_MD_BOTH 3

/* The bit of a metadata mirror in tier_bdev_io.md_good. */
static uint8_t
tier_md_bit(const struct vbdev_tier *t, uint32_t band_id)
{
	return band_id == t->md_mirror_a ? 1 : 2;
}

/* Drop one reference of remaining; the last completes the original. */
static void
tier_io_put(struct spdk_bdev_io *orig_io)
{
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	uint32_t down;
	uint8_t good = io_ctx->md_good;
	bool ok;

	if (--io_ctx->remaining > 0) {
		return;
	}
	/* The metadata part succeeds when a mirror that serves took it, raid1 semantics. The
	 * one that is down may have been taken down by another operation after it took this
	 * one: nothing reads it any more. Every other part must have succeeded. */
	down = __atomic_load_n(&t->md_down, __ATOMIC_ACQUIRE);
	if (down != UINT32_MAX) {
		good &= ~tier_md_bit(t, down);
	}
	ok = !io_ctx->failed;
	if (orig_io->type != SPDK_BDEV_IO_TYPE_READ &&
	    orig_io->u.bdev.offset_blocks < t->md_num_blocks && good == 0) {
		ok = false;
	}
	/* The metadata is on one mirror only. Acknowledge it once a durable superblock says
	 * which, writing one if none does yet: there may have been no other disk to write it
	 * to so far. If it cannot be written, the operation is failed. */
	if (ok && good != 0 && io_ctx->md_good != TIER_MD_BOTH && down != UINT32_MAX &&
	    !__atomic_load_n(&t->md_down_durable, __ATOMIC_ACQUIRE)) {
		spdk_thread_send_msg(t->thread, tier_md_record_down, orig_io);
		return;
	}
	spdk_bdev_io_complete(orig_io, ok ? SPDK_BDEV_IO_STATUS_SUCCESS : SPDK_BDEV_IO_STATUS_FAILED);
}

/* A write, a discard or zeroes ended on the disk, and is not acknowledged yet. */
static inline void
tier_band_written(struct tier_band *band, bool md)
{
	/* Read after the write ended: a flush that began before that does not cover it. */
	spdk_smp_rmb();
	if (__atomic_load_n(&band->flushed[md], __ATOMIC_RELAXED) & TIER_FLUSHED) {
		__atomic_fetch_and(&band->flushed[md], ~TIER_FLUSHED, __ATOMIC_ACQ_REL);
	}
}

static inline bool
tier_flush_is_whole(struct vbdev_tier *t, struct tier_band *band, bool md, uint64_t num_blocks)
{
	return num_blocks == (md ? t->md_num_blocks : band->num_blocks);
}

/* False when every write that ended is behind a flush that did too: the disk has nothing to do.
 * What a flush still under way covers is not there yet, and it may fail. */
static bool
tier_flush_begin(struct tier_band *band, bool md, bool whole)
{
	uint32_t old = __atomic_load_n(&band->flushed[md], __ATOMIC_ACQUIRE);

	do {
		if (old == TIER_FLUSHED || !whole) {
			return old != TIER_FLUSHED;
		}
	} while (!__atomic_compare_exchange_n(&band->flushed[md], &old,
					      (old | TIER_FLUSHED) + TIER_FLUSHING, false,
					      __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
	return true;
}

static void
tier_flush_end(struct tier_band *band, bool md, bool whole, bool success)
{
	if (!whole) {
		return;
	}
	if (!success) {
		__atomic_fetch_and(&band->flushed[md], ~TIER_FLUSHED, __ATOMIC_ACQ_REL);
	}
	__atomic_fetch_sub(&band->flushed[md], TIER_FLUSHING, __ATOMIC_ACQ_REL);
}

static void tier_read(void *arg);

static void
_tier_leg_complete(struct spdk_bdev_io *leg_io, bool success, void *cb_arg)
{
	struct spdk_bdev_io *orig_io = cb_arg;
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	struct spdk_bdev *leg_bdev = leg_io->bdev;	/* for accounting after free_io */
	struct tier_band *band = tier_band_by_base_bdev(t, leg_bdev);
	/* Classify THIS leg from its own base offset, not orig_io's range. */
	bool leg_md = tier_leg_is_md(t, band, leg_io->u.bdev.offset_blocks);

	if (orig_io->type == SPDK_BDEV_IO_TYPE_FLUSH) {
		tier_flush_end(band, leg_md, tier_flush_is_whole(t, band, leg_md,
				leg_io->u.bdev.num_blocks), success);
	} else if (orig_io->type != SPDK_BDEV_IO_TYPE_READ) {
		tier_band_written(band, leg_md);
	}
	if (orig_io->type == SPDK_BDEV_IO_TYPE_READ) {
		io_ctx->failed = !success;
	} else if (!leg_md) {
		io_ctx->failed |= !success;
	} else if (success) {
		io_ctx->md_good |= tier_md_bit(t, band->band_id);
	} else {
		tier_degrade_md_leg(t, band);
	}
	spdk_bdev_free_io(leg_io);
	tier_leg_channel_release(t, spdk_io_channel_get_ctx(io_ctx->ch), leg_bdev);

	if (!success && leg_md && orig_io->type == SPDK_BDEV_IO_TYPE_READ && !io_ctx->md_retry_done) {
		/* The other mirror holds the metadata too: fail over instead of failing the
		 * read. */
		io_ctx->md_retry_done = true;
		tier_read(orig_io);
		return;
	}
	tier_io_put(orig_io);
}

static void
tier_init_ext_io_opts(struct spdk_bdev_io *bdev_io, struct spdk_bdev_ext_io_opts *opts)
{
	memset(opts, 0, sizeof(*opts));
	opts->size = sizeof(*opts);
	opts->memory_domain = bdev_io->u.bdev.memory_domain;
	opts->memory_domain_ctx = bdev_io->u.bdev.memory_domain_ctx;
	opts->metadata = bdev_io->u.bdev.md_buf;
	opts->dif_check_flags_exclude_mask = ~bdev_io->u.bdev.dif_check_flags;
}

/* --------------------------------------------------------------------------
 * I/O submission — translate composite LBA -> band(s)
 * -------------------------------------------------------------------------- */

/* Submit num_blocks of the original I/O (any supported type) to a band at the given
 * base-physical offset. A read or a write is one leg of its whole range. */
static int
tier_submit_leg(struct tier_io_channel *tch, struct spdk_bdev_io *bdev_io,
		struct tier_band *band, uint64_t base_phys, uint64_t num_blocks)
{
	struct spdk_io_channel *base_ch = tch->base_ch[band->band_id];
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)bdev_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(bdev_io->bdev, struct vbdev_tier, bdev);
	struct spdk_bdev_ext_io_opts io_opts;
	bool md, whole;
	int rc;

	if (spdk_unlikely(tier_band_state(band) != TIER_BAND_ACTIVE || band->desc == NULL ||
			  base_ch == NULL)) {
		return -EIO;	/* per-band isolation: caller fails THIS io, not the chunk */
	}

	switch (bdev_io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		tier_init_ext_io_opts(bdev_io, &io_opts);
		rc = spdk_bdev_readv_blocks_ext(band->desc, base_ch, bdev_io->u.bdev.iovs,
						bdev_io->u.bdev.iovcnt, base_phys, num_blocks,
						_tier_leg_complete, bdev_io, &io_opts);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		tier_init_ext_io_opts(bdev_io, &io_opts);
		rc = spdk_bdev_writev_blocks_ext(band->desc, base_ch, bdev_io->u.bdev.iovs,
						 bdev_io->u.bdev.iovcnt, base_phys, num_blocks,
						 _tier_leg_complete, bdev_io, &io_opts);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		rc = spdk_bdev_write_zeroes_blocks(band->desc, base_ch, base_phys, num_blocks,
						   _tier_leg_complete, bdev_io);
		break;
	case SPDK_BDEV_IO_TYPE_UNMAP:
		rc = spdk_bdev_unmap_blocks(band->desc, base_ch, base_phys, num_blocks,
					    _tier_leg_complete, bdev_io);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		md = tier_leg_is_md(t, band, base_phys);
		whole = tier_flush_is_whole(t, band, md, num_blocks);
		if (!tier_flush_begin(band, md, whole)) {
			io_ctx->md_good |= md ? tier_md_bit(t, band->band_id) : 0;
			return 0;
		}
		rc = spdk_bdev_flush_blocks(band->desc, base_ch, base_phys, num_blocks,
					    _tier_leg_complete, bdev_io);
		if (rc != 0) {
			tier_flush_end(band, md, whole, false);
		}
		break;
	default:
		return -EINVAL;
	}
	if (rc == 0) {
		io_ctx->remaining++;
		/* Gate this reactor's channel put on the leg's completion. */
		tch->inflight[band->band_id]++;
	}
	return rc;
}

/* A leg found no bdev_io: run fn(orig_io) when there is one. Nothing failed, and above all
 * no mirror is to be degraded for it. */
static int
tier_wait_for_bdev_io(struct tier_io_channel *tch, struct spdk_bdev_io *orig_io,
		      struct tier_band *band, spdk_bdev_io_wait_cb fn)
{
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;

	io_ctx->io_wait.bdev = spdk_bdev_desc_get_bdev(band->desc);
	io_ctx->io_wait.cb_fn = fn;
	io_ctx->io_wait.cb_arg = orig_io;
	io_ctx->io_wait.dep_unblock = false;	/* driver_ctx is not zeroed */
	return spdk_bdev_queue_io_wait(io_ctx->io_wait.bdev, tch->base_ch[band->band_id],
				       &io_ctx->io_wait);
}

/* The band that serves a read, and where: for the metadata an ACTIVE mirror, the other one
 * on a retry; the owner of the address for the data. NULL if none does. */
static struct tier_band *
tier_read_band(struct vbdev_tier *t, struct spdk_bdev_io *orig_io, uint64_t *base_phys)
{
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	uint64_t offset = orig_io->u.bdev.offset_blocks;
	uint64_t num = orig_io->u.bdev.num_blocks;
	uint32_t ids[2] = { t->md_mirror_a, t->md_mirror_b };
	struct tier_band *band;
	uint64_t band_off;
	int i;

	if (vbdev_tier_is_md_range(t, offset, num)) {
		*base_phys = t->sb_blocks + offset;
		for (i = 0; i < 2; i++) {
			band = vbdev_tier_band_by_id(t, ids[i]);
			if (band == NULL || tier_band_state(band) != TIER_BAND_ACTIVE ||
			    (io_ctx->md_retry_done && ids[i] == io_ctx->md_read_band)) {
				continue;
			}
			io_ctx->md_read_band = ids[i];
			return band;
		}
		return NULL;
	}

	band = vbdev_tier_band_of_lba(t, offset, &band_off);
	if (band == NULL) {
		return NULL;
	}
	if (offset + num > band->lba_start + band->num_blocks) {
		SPDK_ERRLOG("tier: I/O straddles band boundary (off=%" PRIu64 " num=%" PRIu64 ")\n",
			    offset, num);
		return NULL;
	}
	*base_phys = band->phys_offset + band_off;
	return band;
}

/* Submit a read, or submit it again after a wait or to the other mirror. Its reference is
 * the caller's until the leg is submitted. */
static void
tier_read(void *arg)
{
	struct spdk_bdev_io *orig_io = arg;
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	struct tier_io_channel *tch = spdk_io_channel_get_ctx(io_ctx->ch);
	struct tier_band *band;
	uint64_t base_phys = 0;
	int rc = -EIO;

	band = tier_read_band(t, orig_io, &base_phys);
	if (band != NULL) {
		rc = tier_submit_leg(tch, orig_io, band, base_phys, orig_io->u.bdev.num_blocks);
		if (rc == -ENOMEM) {
			rc = tier_wait_for_bdev_io(tch, orig_io, band, tier_read);
			if (rc == 0) {
				return;
			}
		}
	}
	io_ctx->failed = rc != 0;
	tier_io_put(orig_io);
}

/* A RETIRED band keeps its composite LBA range as an unreclaimable HOLE
 * (vbdev_tier_band_of_lba skips RETIRED). For a FLUSH/UNMAP/WRITE_ZEROES a hole is
 * a durable NO-OP, so the fan-out skips it instead of failing the whole op.
 * Returns the end LBA of the retired band covering `lba` so the caller can advance
 * past the hole, or 0 if `lba` is not inside one (a genuine gap is still an error). */
static uint64_t
tier_retired_hole_end(struct vbdev_tier *t, uint64_t lba)
{
	struct tier_band *b;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (tier_band_state(b) == TIER_BAND_RETIRED &&
		    lba >= b->lba_start && lba < b->lba_start + b->num_blocks) {
			return b->lba_start + b->num_blocks;
		}
	}
	return 0;
}

/* Move the cursor of an operation to its next leg. The metadata goes to both mirrors, then
 * each data band the range crosses gets its own leg: this is what makes a whole-device
 * flush work, and a single-mirror unmap would desync the metadata. Returns false when no
 * leg is left; the parts that cannot be submitted are accounted for here. */
static bool
tier_next_leg(struct vbdev_tier *t, struct spdk_bdev_io *orig_io, struct tier_band **out_band,
	      uint64_t *out_phys, uint64_t *out_num)
{
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	uint64_t end = orig_io->u.bdev.offset_blocks + orig_io->u.bdev.num_blocks;
	uint64_t band_off, hole_end;
	struct tier_band *band;

	while (io_ctx->pos < t->md_num_blocks && io_ctx->pos < end) {
		if (io_ctx->md_leg == 2) {
			io_ctx->pos = spdk_min(end, t->md_num_blocks);
			break;
		}
		band = vbdev_tier_band_by_id(t, io_ctx->md_leg == 0 ? t->md_mirror_a : t->md_mirror_b);
		if (band != NULL && tier_band_state(band) == TIER_BAND_ACTIVE) {
			*out_band = band;
			*out_phys = t->sb_blocks + io_ctx->pos;
			*out_num = spdk_min(end, t->md_num_blocks) - io_ctx->pos;
			return true;
		}
		io_ctx->md_leg++;	/* absent or degraded: the other mirror carries it */
	}

	while (io_ctx->pos < end) {
		band = vbdev_tier_band_of_lba(t, io_ctx->pos, &band_off);
		if (band == NULL) {
			/* A retired band's range is a hole, nothing to do there. A gap that
			 * belongs to no band is an error. */
			hole_end = tier_retired_hole_end(t, io_ctx->pos);
			if (hole_end <= io_ctx->pos || orig_io->type == SPDK_BDEV_IO_TYPE_WRITE) {
				io_ctx->failed = true;
				return false;
			}
			io_ctx->pos = spdk_min(hole_end, end);
			continue;
		}
		*out_num = spdk_min(end - io_ctx->pos, band->num_blocks - band_off);
		if (tier_band_state(band) != TIER_BAND_ACTIVE) {
			/* A FLUSH over a DEGRADED *data* band is a no-op, not a failure: the
			 * range is already unreachable (reads and writes return -EIO), and
			 * failing it would fail the flush of every volume of the composite,
			 * which defeats the per-band isolation design. It says nothing of
			 * what the disk had cached: a band reported DEGRADED must not come
			 * back ACTIVE with its old content. */
			if (orig_io->type != SPDK_BDEV_IO_TYPE_FLUSH) {
				io_ctx->failed = true;
			}
			io_ctx->pos += *out_num;
			continue;
		}
		*out_band = band;
		*out_phys = band->phys_offset + band_off;
		return true;
	}
	return false;
}

/* Submit the legs of a write, unmap, write-zeroes or flush from its cursor on. Holds the
 * original's first reference until the last is submitted. */
static void
tier_fan_out(void *arg)
{
	struct spdk_bdev_io *orig_io = arg;
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	struct tier_io_channel *tch = spdk_io_channel_get_ctx(io_ctx->ch);
	struct tier_band *band;
	uint64_t base_phys, num;
	bool md;
	int rc;

	while (tier_next_leg(t, orig_io, &band, &base_phys, &num)) {
		md = io_ctx->pos < t->md_num_blocks;
		rc = tier_submit_leg(tch, orig_io, band, base_phys, num);
		if (rc == -ENOMEM) {
			rc = tier_wait_for_bdev_io(tch, orig_io, band, tier_fan_out);
			if (rc == 0) {
				return;
			}
		}
		if (md) {
			if (rc != 0) {
				tier_degrade_md_leg(t, band);
			}
			io_ctx->md_leg++;
		} else {
			io_ctx->failed |= rc != 0;
			io_ctx->pos += num;
		}
	}
	tier_io_put(orig_io);
}

/* A write is not cut: its range is the metadata's or one band's (blobstore cluster I/O is
 * band-aligned). */
static bool
tier_write_fits(struct vbdev_tier *t, const struct spdk_bdev_io *orig_io)
{
	uint64_t offset = orig_io->u.bdev.offset_blocks;
	uint64_t num = orig_io->u.bdev.num_blocks;
	struct tier_band *band;

	if (vbdev_tier_is_md_range(t, offset, num)) {
		return true;
	}
	band = vbdev_tier_band_of_lba(t, offset, NULL);
	if (band != NULL && offset + num > band->lba_start + band->num_blocks) {
		SPDK_ERRLOG("tier: I/O straddles band boundary (off=%" PRIu64 " num=%" PRIu64 ")\n",
			    offset, num);
		return false;
	}
	return band != NULL;
}

/* A reset goes to every ACTIVE band's disk and completes with the last of them. It has no LBA
 * range: neither _tier_leg_complete, which would take one of its legs for a metadata leg, nor
 * tier_io_put is for it. */
static void
tier_reset_put(struct spdk_bdev_io *orig_io)
{
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;

	if (--io_ctx->remaining == 0) {
		spdk_bdev_io_complete(orig_io, io_ctx->failed || !io_ctx->reset_sent ?
				      SPDK_BDEV_IO_STATUS_FAILED : SPDK_BDEV_IO_STATUS_SUCCESS);
	}
}

static void
_tier_reset_leg_complete(struct spdk_bdev_io *leg_io, bool success, void *cb_arg)
{
	struct spdk_bdev_io *orig_io = cb_arg;
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	struct spdk_bdev *leg_bdev = leg_io->bdev;

	io_ctx->failed |= !success;
	spdk_bdev_free_io(leg_io);
	tier_leg_channel_release(t, spdk_io_channel_get_ctx(io_ctx->ch), leg_bdev);
	tier_reset_put(orig_io);
}

/* Reset the disks from the cursor on, a band slot here. A band another reactor degrades
 * meanwhile gets no reset, and owes none. */
static void
tier_reset(void *arg)
{
	struct spdk_bdev_io *orig_io = arg;
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)orig_io->driver_ctx;
	struct vbdev_tier *t = SPDK_CONTAINEROF(orig_io->bdev, struct vbdev_tier, bdev);
	struct tier_io_channel *tch = spdk_io_channel_get_ctx(io_ctx->ch);
	struct tier_band *band;
	int rc;

	for (; io_ctx->pos < TIER_MAX_BANDS; io_ctx->pos++) {
		if (tch->base_ch[io_ctx->pos] == NULL) {
			continue;
		}
		band = vbdev_tier_band_by_id(t, io_ctx->pos);
		if (band == NULL || tier_band_state(band) != TIER_BAND_ACTIVE) {
			continue;
		}
		rc = spdk_bdev_reset(band->desc, tch->base_ch[io_ctx->pos],
				     _tier_reset_leg_complete, orig_io);
		if (rc == -ENOMEM) {
			rc = tier_wait_for_bdev_io(tch, orig_io, band, tier_reset);
			if (rc == 0) {
				return;
			}
		}
		if (rc != 0) {
			io_ctx->failed = true;
			continue;
		}
		io_ctx->remaining++;
		io_ctx->reset_sent = true;
		/* Gate this reactor's channel put on the leg's completion. */
		tch->inflight[io_ctx->pos]++;
	}
	tier_reset_put(orig_io);
}

static void
tier_read_get_buf_cb(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io, bool success)
{
	if (!success) {
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	tier_read(bdev_io);
}

static void
vbdev_tier_submit_request(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io)
{
	struct vbdev_tier *t = SPDK_CONTAINEROF(bdev_io->bdev, struct vbdev_tier, bdev);
	struct tier_bdev_io *io_ctx = (struct tier_bdev_io *)bdev_io->driver_ctx;

	io_ctx->ch = ch;
	io_ctx->remaining = 1;
	io_ctx->pos = bdev_io->u.bdev.offset_blocks;
	io_ctx->md_leg = 0;
	io_ctx->md_good = 0;
	io_ctx->md_retry_done = false;
	io_ctx->failed = false;

	switch (bdev_io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		spdk_bdev_io_get_buf(bdev_io, tier_read_get_buf_cb,
				     bdev_io->u.bdev.num_blocks * bdev_io->bdev->blocklen);
		return;
	case SPDK_BDEV_IO_TYPE_WRITE:
		if (!tier_write_fits(t, bdev_io)) {
			spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
			return;
		}
	/* fall through */
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_FLUSH:
		tier_fan_out(bdev_io);
		return;
	case SPDK_BDEV_IO_TYPE_RESET:
		io_ctx->pos = 0;
		io_ctx->reset_sent = false;
		tier_reset(bdev_io);
		return;
	default:
		SPDK_ERRLOG("tier: unsupported I/O type %d\n", bdev_io->type);
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static bool
vbdev_tier_io_type_supported(void *ctx, enum spdk_bdev_io_type io_type)
{
	struct vbdev_tier *t = (struct vbdev_tier *)ctx;
	struct tier_band *b;

	switch (io_type) {
	case SPDK_BDEV_IO_TYPE_READ:
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_RESET:
		return true;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_FLUSH:
		/* Every leg is submitted to a base band, so the composite can only
		 * honor these if EVERY active band's base bdev does — advertising a
		 * type a band cannot execute makes the leg complete FAILED (a base
		 * lacking UNMAP would fail every discard the consumer was told worked). */
		TAILQ_FOREACH(b, &t->bands, link) {
			if (tier_band_state(b) == TIER_BAND_RETIRED || b->desc == NULL) {
				continue;
			}
			if (!spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(b->desc),
							 io_type)) {
				return false;
			}
		}
		return true;
	default:
		return false;
	}
}

/* --------------------------------------------------------------------------
 * Channels
 * -------------------------------------------------------------------------- */

static int
tier_ch_create_cb(void *io_device, void *ctx_buf)
{
	struct tier_io_channel *tch = ctx_buf;
	struct vbdev_tier *t = io_device;
	struct tier_band *b;

	memset(tch, 0, sizeof(*tch));
	TAILQ_FOREACH(b, &t->bands, link) {
		/* A band that serves, or is about to. Any other may be on its way out: past this
		 * reactor, its drain would not see the channel, and would close the desc under
		 * it. */
		if ((tier_band_state(b) == TIER_BAND_ACTIVE ||
		     b->band_id == __atomic_load_n(&t->md_joining, __ATOMIC_ACQUIRE)) &&
		    b->desc != NULL && b->band_id < TIER_MAX_BANDS) {
			tch->base_ch[b->band_id] = spdk_bdev_get_io_channel(b->desc);
			if (tch->base_ch[b->band_id] == NULL) {
				/* An ACTIVE band with a NULL base channel would return -EIO for
				 * every I/O on this reactor (an unexplained per-core failure).
				 * Fail channel creation instead, releasing the channels already
				 * opened for this tch. */
				uint32_t j;

				SPDK_ERRLOG("tier '%s': cannot open base channel for band %u\n",
					    t->bdev.name, b->band_id);
				for (j = 0; j < TIER_MAX_BANDS; j++) {
					if (tch->base_ch[j] != NULL) {
						spdk_put_io_channel(tch->base_ch[j]);
						tch->base_ch[j] = NULL;
					}
				}
				return -ENOMEM;
			}
		}
	}
	return 0;
}

static void
tier_ch_destroy_cb(void *io_device, void *ctx_buf)
{
	struct tier_io_channel *tch = ctx_buf;
	int i;

	for (i = 0; i < TIER_MAX_BANDS; i++) {
		if (tch->base_ch[i] != NULL) {
			spdk_put_io_channel(tch->base_ch[i]);
			tch->base_ch[i] = NULL;
		}
	}
}

static struct spdk_io_channel *
vbdev_tier_get_io_channel(void *ctx)
{
	struct vbdev_tier *t = (struct vbdev_tier *)ctx;

	return spdk_get_io_channel(t);
}

/* --------------------------------------------------------------------------
 * dump / config json
 * -------------------------------------------------------------------------- */

static int
vbdev_tier_dump_info_json(void *ctx, struct spdk_json_write_ctx *w)
{
	struct vbdev_tier *t = (struct vbdev_tier *)ctx;
	struct tier_band *b;

	spdk_json_write_named_object_begin(w, "tier");
	spdk_json_write_named_string(w, "name", spdk_bdev_get_name(&t->bdev));
	spdk_json_write_named_uint64(w, "md_num_blocks", t->md_num_blocks);
	spdk_json_write_named_uint32(w, "md_mirror_a", t->md_mirror_a);
	spdk_json_write_named_uint32(w, "md_mirror_b", t->md_mirror_b);
	spdk_json_write_named_array_begin(w, "bands");
	TAILQ_FOREACH(b, &t->bands, link) {
		char uuid_hex[2 * TIER_PART_UUID_LEN + 1];

		/* Same identity/geometry surface as bdev_tier_get_bands. used_blocks is
		 * deliberately NOT here: fill accounting has ONE surface (get_bands),
		 * where usage_valid qualifies it — a second, unqualified copy in a
		 * diagnostic dump would be the "0 means empty or unknown" trap again. */
		spdk_json_write_object_begin(w);
		spdk_json_write_named_uint32(w, "band_id", b->band_id);
		spdk_json_write_named_string(w, "base_bdev_name", b->base_bdev_name);
		spdk_json_write_named_uint32(w, "tier", b->tier);
		spdk_json_write_named_uint32(w, "state", tier_band_state(b));
		spdk_json_write_named_uint64(w, "lba_start", b->lba_start);
		spdk_json_write_named_uint64(w, "num_blocks", b->num_blocks);
		spdk_json_write_named_uint64(w, "capacity_blocks", b->num_blocks);
		spdk_json_write_named_string(w, "wwn", b->wwn);
		spdk_json_write_named_string(w, "serial", b->serial);
		spdk_json_write_named_string(w, "part_uuid",
					     tier_part_uuid_hex(b->part_uuid, uuid_hex));
		spdk_json_write_named_uint64(w, "part_start_lba", b->part_start_lba);
		spdk_json_write_named_uint64(w, "part_size_blocks", b->part_size_blocks);
		spdk_json_write_object_end(w);
	}
	spdk_json_write_array_end(w);
	spdk_json_write_object_end(w);
	return 0;
}

static void
vbdev_tier_write_config_json(struct spdk_bdev *bdev, struct spdk_json_write_ctx *w)
{
	/* The CSI control-plane replays create/add_band from CRD; no per-bdev config emitted. */
}

/* The memory domains every band of the composite declares. A read or write reaches the one band
 * it lands on with its domain and context unchanged (tier_init_ext_io_opts), and the composite
 * never touches its data, so a band that serves a domain serves it through the composite: an lvol
 * over the composite then declares it too, and a ublk disk over that lvol serves its requests
 * with no copy. Without this the lvol declared no domain and every ublk request was copied. A
 * band declaring none leaves the composite with none: its requests are copied in host memory
 * first, as before. The md region is mirrored to two bands, but only the blobstore's own
 * metadata, in host memory, lands there. No band joins after register (add_band refuses it), so
 * what the bdev layer read when the composite registered stays true. */
static int
tier_common_memory_domains(struct vbdev_tier *t, struct spdk_memory_domain **out, int array_size)
{
	struct spdk_memory_domain *common[TIER_MAX_MEMORY_DOMAINS];
	struct spdk_memory_domain *own[TIER_MAX_MEMORY_DOMAINS];
	struct tier_band *b;
	int ncommon = -1, nown, i;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (tier_band_state(b) == TIER_BAND_RETIRED || b->desc == NULL) {
			continue;	/* a hole, or a disk gone: no request reaches it */
		}
		nown = spdk_bdev_get_memory_domains(spdk_bdev_desc_get_bdev(b->desc), own,
						    SPDK_COUNTOF(own));
		if (nown <= 0 || nown > (int)SPDK_COUNTOF(own)) {
			return 0;
		}
		if (ncommon < 0) {
			memcpy(common, own, (size_t)nown * sizeof(own[0]));
			ncommon = nown;
		} else {
			ncommon = tier_memory_domains_intersect(common, ncommon, own, nown);
		}
	}
	if (ncommon <= 0) {
		return 0;
	}
	for (i = 0; out != NULL && i < spdk_min(ncommon, array_size); i++) {
		out[i] = common[i];
	}
	return ncommon;
}

static int
vbdev_tier_get_memory_domains(void *ctx, struct spdk_memory_domain **domains, int array_size)
{
	return tier_common_memory_domains(ctx, domains, array_size);
}

static int
vbdev_tier_get_memory_domain_types(void *ctx, enum spdk_dma_device_type *types, uint32_t array_size)
{
	struct spdk_memory_domain *domains[TIER_MAX_MEMORY_DOMAINS];
	int count, i;

	count = tier_common_memory_domains(ctx, domains, SPDK_COUNTOF(domains));
	for (i = 0; types != NULL && i < spdk_min(count, (int)array_size); i++) {
		types[i] = spdk_memory_domain_get_dma_device_type(domains[i]);
	}
	return count;
}

static const struct spdk_bdev_fn_table vbdev_tier_fn_table = {
	.destruct		= vbdev_tier_destruct,
	.submit_request		= vbdev_tier_submit_request,
	.io_type_supported	= vbdev_tier_io_type_supported,
	.get_io_channel		= vbdev_tier_get_io_channel,
	.dump_info_json		= vbdev_tier_dump_info_json,
	.write_config_json	= vbdev_tier_write_config_json,
	.get_memory_domains	= vbdev_tier_get_memory_domains,
	.get_memory_domain_types = vbdev_tier_get_memory_domain_types,
};

/* --------------------------------------------------------------------------
 * destruct
 * -------------------------------------------------------------------------- */

static void
_tier_device_unregister_cb(void *io_device)
{
	struct vbdev_tier *t = io_device;
	void (*cb)(void *cb_arg, int rc) = t->delete_cb;
	void *cb_arg = t->delete_cb_arg;
	struct tier_band *b;

	while ((b = TAILQ_FIRST(&t->bands))) {
		TAILQ_REMOVE(&t->bands, b, link);
		if (b->desc != NULL) {
			spdk_bdev_module_release_bdev(spdk_bdev_desc_get_bdev(b->desc));
			spdk_bdev_close(b->desc);
		}
		free(b);
	}
	free(t->bdev.name);
	free(t);
	if (cb != NULL) {
		cb(cb_arg, 0);
	}
}

static int
vbdev_tier_destruct(void *ctx)
{
	struct vbdev_tier *t = (struct vbdev_tier *)ctx;

	TAILQ_REMOVE(&g_tier_nodes, t, link);
	spdk_io_device_unregister(t, _tier_device_unregister_cb);
	return 0;
}

/* --------------------------------------------------------------------------
 * Band drain + close: remove the band's per-reactor base channels, THEN close its
 * desc. Closing without the drain violates the SPDK ownership contract (channels
 * outlive the desc) and, on hot-remove, leaves the base bdev's unregister pending
 * forever.
 * -------------------------------------------------------------------------- */

/* Final step of a band drain — runs on the app thread once every reactor has put
 * its base channel (drain_refs == 0). The desc close itself is still gated on
 * desc_pins: a relocate/resync engine submitting on this desc defers it to the
 * engine's terminal (tier_band_desc_unpin). */
static void
tier_band_try_close(struct tier_band *band)
{
	assert(spdk_get_thread() == band->t->thread);
	if (band->desc_pins > 0) {
		band->close_deferred = true;
		return;
	}
	if (band->desc != NULL) {
		spdk_bdev_module_release_bdev(spdk_bdev_desc_get_bdev(band->desc));
		__atomic_store_n(&band->base_bdev, NULL, __ATOMIC_RELAXED);
		spdk_bdev_close(band->desc);
		band->desc = NULL;
	}
	band->draining = false;
	if (band->drain_cb) {
		void (*cb)(void *, int) = band->drain_cb;
		void *cb_arg = band->drain_cb_arg;

		band->drain_cb = NULL;
		band->drain_cb_arg = NULL;
		cb(cb_arg, 0);
	}
}

static void
tier_band_try_close_msg(void *arg)
{
	tier_band_try_close(arg);
}

/* Release one drain reference (a reactor that finished its deferred put, or the
 * drain fan-out itself). The LAST release performs the close — on the app thread,
 * because spdk_bdev_close must run on the opening thread. */
static void
tier_band_drain_release(struct tier_band *band)
{
	if (__atomic_sub_fetch(&band->drain_refs, 1, __ATOMIC_ACQ_REL) != 0) {
		return;
	}
	if (spdk_get_thread() == band->t->thread) {
		tier_band_try_close(band);
	} else {
		spdk_thread_send_msg(band->t->thread, tier_band_try_close_msg, band);
	}
}

static void
tier_band_drain_ch_iter(struct spdk_io_channel_iter *i)
{
	struct tier_band *band = spdk_io_channel_iter_get_ctx(i);
	struct spdk_io_channel *_ch = spdk_io_channel_iter_get_channel(i);
	struct tier_io_channel *tch = spdk_io_channel_get_ctx(_ch);
	uint32_t id = band->band_id;

	if (id < TIER_MAX_BANDS && tch->base_ch[id] != NULL) {
		if (tch->inflight[id] > 0) {
			/* Legs in flight on this reactor — putting the channel now would
			 * destroy it with io_outstanding > 0. Defer the put to the last
			 * leg completion. */
			__atomic_fetch_add(&band->drain_refs, 1, __ATOMIC_RELAXED);
			tch->drain_deferred[id] = true;
		} else {
			spdk_put_io_channel(tch->base_ch[id]);
			tch->base_ch[id] = NULL;
		}
	}
	spdk_for_each_channel_continue(i, 0);
}

static void
tier_band_drain_done(struct spdk_io_channel_iter *i, int status)
{
	(void)status;
	/* Release the fan-out's own reference; if no reactor deferred, this is
	 * the last one and the close runs now (we are on the app thread). */
	tier_band_drain_release(spdk_io_channel_iter_get_ctx(i));
}

/* Needs no memory: a disk that is unplugged is let go of whatever the state of the process.
 * Fails only for a caller with a cb, on a band whose drain runs already. */
static int
tier_band_drain_and_close(struct vbdev_tier *t, struct tier_band *band,
			  void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	if (band->draining) {
		/* One drain at a time per band; initiations are app-thread-only. The
		 * in-flight drain finishes the job, but a second explicit-cb caller must
		 * not lose its completion, so reject it (retire retries idempotently). */
		return cb != NULL ? -EALREADY : 0;
	}
	if (!t->registered) {
		/* No io_device / channels yet: close directly (respecting pins). */
		band->draining = true;
		band->drain_cb = cb;
		band->drain_cb_arg = cb_arg;
		tier_band_try_close(band);
		return 0;
	}
	band->draining = true;
	band->drain_cb = cb;
	band->drain_cb_arg = cb_arg;
	__atomic_store_n(&band->drain_refs, 1, __ATOMIC_RELAXED);
	spdk_for_each_channel(t, tier_band_drain_ch_iter, band, tier_band_drain_done);
	return 0;
}

/* Bracket an engine's (relocate / md-resync) use of a band's desc. App thread
 * only. A drain that lands while pinned closes the desc at unpin. */
static void
tier_band_desc_pin(struct tier_band *band)
{
	band->desc_pins++;
}

static void
tier_band_desc_unpin(struct tier_band *band)
{
	assert(band->desc_pins > 0);
	if (--band->desc_pins == 0 && band->close_deferred) {
		band->close_deferred = false;
		tier_band_try_close(band);
	}
}

/* Base bdev hot-remove: degrade the band (per-band isolation — do NOT tear down
 * the composite), PERSIST the degradation, and honor the SPDK REMOVE contract
 * (drain channels + close desc). */
static void
tier_base_event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *event_ctx)
{
	struct tier_band *band = event_ctx;
	struct vbdev_tier *t = band->t;

	if (type == SPDK_BDEV_EVENT_WRITE_CACHE && t->registered) {
		spdk_bdev_notify_write_cache(&t->bdev);
	}
	if (type != SPDK_BDEV_EVENT_REMOVE) {
		return;
	}
	SPDK_WARNLOG("tier: base bdev '%s' removed, degrading band %u\n",
		     bdev->name, band->band_id);
	band->removed = true;
	/* Not for a new channel any more, were it about to be resynced. */
	if (t->md_joining == band->band_id) {
		__atomic_store_n(&t->md_joining, UINT32_MAX, __ATOMIC_RELEASE);
	}
	if (band->band_id == t->md_mirror_a || band->band_id == t->md_mirror_b) {
		tier_md_take_down(t, band);
	}
	/* A RETIRED band stays so: its retirement may still have to let go of the disk. */
	tier_band_degrade(band);
	/* Persist DEGRADED to the surviving bands (the fan-out excludes this one) —
	 * otherwise a reboot reassembles the band ACTIVE and md reads can prefer its
	 * STALE metadata copy, which is silent corruption. */
	if (t->sb_ready) {
		tier_sb_write_all(t, tier_sb_persist_cb, NULL);
	}
	/* Close the desc (after the channel drain) or the removed base bdev's
	 * unregister pends forever. An in-flight SB fan-out may hold a write on THIS
	 * band's desc, so defer the drain+close to vbdev_tier_sb_fanout_idle rather
	 * than break the channel-before-desc ownership contract. */
	if (t->sb_write_inflight || t->sb_write_queued) {
		band->close_pending = true;
	} else {
		tier_band_drain_and_close(t, band, NULL, NULL);
	}
}

/* --------------------------------------------------------------------------
 * Lifecycle: create / add_band / retire_band
 * -------------------------------------------------------------------------- */

struct vbdev_tier *
vbdev_tier_create(const char *name, uint64_t md_num_blocks, uint64_t cluster_blocks)
{
	struct vbdev_tier *t;

	t = calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	TAILQ_INIT(&t->bands);
	TAILQ_INIT(&t->sb_pending_cbs);
	t->next_band_id = 0;
	/* Composite-global SB state is owned by this (the app/RPC) thread. */
	t->thread = spdk_get_thread();
	/* The md region is the FIRST boundary the blobstore crosses; round it UP to the cluster
	 * grain so the md/data boundary is cluster-aligned. Band boundaries are aligned in add_band. */
	t->cluster_blocks = cluster_blocks;
	t->md_num_blocks = tier_align_up(t, md_num_blocks);
	t->md_mirror_a = UINT32_MAX;
	t->md_mirror_b = UINT32_MAX;
	t->md_down = UINT32_MAX;
	t->md_joining = UINT32_MAX;
	t->blocklen = 0;
	t->total_num_blocks = 0;
	/* Mint the composite INSTANCE uuid — stored in every SB copy. A re-created
	 * composite gets a fresh uuid, so disks left over from a previous life can
	 * never be cross-assembled with the new instance. */
	{
		struct spdk_uuid u;

		SPDK_STATIC_ASSERT(sizeof(u) == TIER_SB_GEN_UUID_LEN, "uuid size");
		spdk_uuid_generate(&u);
		memcpy(t->gen_uuid, &u, sizeof(t->gen_uuid));
	}

	t->bdev.name = strdup(name);
	if (t->bdev.name == NULL) {
		free(t);
		return NULL;
	}
	t->bdev.product_name = "tier";
	t->bdev.write_cache = 0;
	t->bdev.ctxt = t;
	t->bdev.fn_table = &vbdev_tier_fn_table;
	t->bdev.module = &tier_if;

	TAILQ_INSERT_TAIL(&g_tier_nodes, t, link);
	return t;
}

int
vbdev_tier_add_band(struct vbdev_tier *t, const char *base_bdev_name, enum tier_class tier,
		    const char *wwn, const char *serial, const uint8_t *part_uuid,
		    uint64_t part_start_lba, uint64_t part_size_blocks, uint32_t *out_band_id)
{
	struct tier_band *band, *existing;
	struct spdk_bdev *base_bdev;
	uint64_t usable_blocks, lba_start, num_blocks, phys_offset;
	uint32_t blocklen, sb_blocks;
	enum { TIER_PLACE_MD_A, TIER_PLACE_MD_B, TIER_PLACE_CONCAT } placement;
	int rc;

	assert(part_uuid != NULL);

	/* Geometry is frozen at register (blockcnt, per-reactor base channels): a band
	 * added afterwards would not be addressable yet would be persisted to the SB,
	 * so a reboot would reassemble a geometry the running composite never served.
	 * The CSI contract adds all bands before register; enforce it. */
	if (t->registered || t->registering) {
		SPDK_ERRLOG("tier '%s': add_band after register is not allowed\n", t->bdev.name);
		return -EBUSY;
	}
	/* An assembled composite refuses add_band entirely. The on-disk superblock may
	 * list bands whose disks are ABSENT at boot — assembly leaves them NO in-memory
	 * placeholder — so total_num_blocks is the high-water mark of the bands
	 * actually present, the auto-placement below could lay this band exactly over
	 * an absent band's persisted range, next_band_id could re-issue its slot, and
	 * the next register would persist a generation (highest seq wins) that expels
	 * the absent band: silent aliasing of live data. The md-promotion branches are
	 * a second instance of the same class (a blank ACTIVE mirror leg, no resync).
	 * Growth of an assembled composite goes through assemble_band at explicit
	 * geometry, or through reprovisioning. */
	if (t->assembled) {
		SPDK_ERRLOG("tier '%s': add_band on an assembled composite is not allowed "
			    "(the SB may list absent bands whose range/slot auto-placement "
			    "would reuse); grow with assemble_band at explicit geometry\n",
			    t->bdev.name);
		return -EPROTO;
	}
	/* Bound the slot BEFORE it is assigned: band_id indexes the fixed-size
	 * base_ch[TIER_MAX_BANDS] and is stored in a 64-slot superblock. An
	 * out-of-range id would read past base_ch[]. */
	if (t->next_band_id >= TIER_MAX_BANDS) {
		SPDK_ERRLOG("tier '%s': cannot add band, max %d reached\n", t->bdev.name,
			    TIER_MAX_BANDS);
		return -ENOSPC;
	}

	rc = tier_unit_identity_validate(part_uuid, part_start_lba, part_size_blocks);
	if (rc != 0) {
		SPDK_ERRLOG("tier: band '%s' identity tuple is incoherent (uuid %s geometry "
			    "start=%" PRIu64 " size=%" PRIu64 "): whole disk is all-zero uuid + "
			    "0/0, a partition is a non-zero uuid + its real geometry\n",
			    base_bdev_name,
			    spdk_mem_all_zero(part_uuid, TIER_PART_UUID_LEN) ? "absent" : "present",
			    part_start_lba, part_size_blocks);
		return rc;
	}

	/* One unit, one band (see tier_band_identity_conflict). -ENOTUNIQ, never
	 * -EEXIST: -EEXIST is reserved for assemble_band's idempotent same-slot
	 * replay, and a caller treating it as "already placed — success" must never
	 * absorb an identity-corruption refusal. */
	existing = tier_band_identity_conflict(t, wwn, part_uuid);
	if (existing != NULL) {
		char uuid_hex[2 * TIER_PART_UUID_LEN + 1];

		SPDK_ERRLOG("tier: band '%s' identity (wwn '%s' part_uuid '%s') already present "
			    "on band %u\n", base_bdev_name, wwn != NULL ? wwn : "",
			    tier_part_uuid_hex(part_uuid, uuid_hex), existing->band_id);
		return -ENOTUNIQ;
	}

	band = calloc(1, sizeof(*band));
	if (band == NULL) {
		return -ENOMEM;
	}
	band->t = t;

	rc = spdk_bdev_open_ext(base_bdev_name, true, tier_base_event_cb, band, &band->desc);
	if (rc != 0) {
		SPDK_ERRLOG("tier: cannot open base bdev '%s' rc=%d\n", base_bdev_name, rc);
		free(band);
		return rc;
	}
	base_bdev = spdk_bdev_desc_get_bdev(band->desc);
	band->base_bdev = base_bdev;

	/* All bands must share the block size (mixing 512/4096 corrupts geometry).
	 * Validated in a LOCAL and committed with the rest: assigning t->blocklen
	 * before the slot-divisibility check would let a refused first disk poison
	 * the composite (every later disk of a different blocklen refused as a
	 * mismatch — or worse, a second disk of the SAME bad blocklen skips this
	 * first-band check and fails the SB persist at register). */
	blocklen = t->blocklen;
	if (blocklen == 0) {
		blocklen = base_bdev->blocklen;
		/* The superblock is written as whole TIER_SB_SLOT_BYTES slots, so the slot
		 * must be an integral number of blocks. A blocklen that does not divide it
		 * makes the FIRST SB write fail -EINVAL at register, leaving a registered
		 * composite no reassembly can find. Reject the incompatible base here. */
		if (TIER_SB_SLOT_BYTES % blocklen != 0) {
			SPDK_ERRLOG("tier: band '%s' blocklen %u cannot host the superblock slot "
				    "(%d not a multiple)\n", base_bdev_name, blocklen,
				    TIER_SB_SLOT_BYTES);
			spdk_bdev_close(band->desc);
			free(band);
			return -EINVAL;
		}
	} else if (base_bdev->blocklen != blocklen) {
		SPDK_ERRLOG("tier: band '%s' blocklen %u != composite %u\n",
			    base_bdev_name, base_bdev->blocklen, blocklen);
		spdk_bdev_close(band->desc);
		free(band);
		return -EINVAL;
	}
	/* Reserve a superblock region at the start of EACH base bdev. */
	sb_blocks = t->sb_blocks != 0 ? t->sb_blocks
		    : (uint32_t)spdk_divide_round_up(TIER_SB_RESERVE_BYTES, blocklen);

	rc = spdk_bdev_module_claim_bdev(base_bdev, band->desc, &tier_if);
	if (rc != 0) {
		SPDK_ERRLOG("tier: cannot claim base bdev '%s' rc=%d\n", base_bdev_name, rc);
		spdk_bdev_close(band->desc);
		free(band);
		return rc;
	}

	band->band_id = t->next_band_id;	/* consumed (incremented) only at commit */
	band->tier = tier;
	tier_band_set_state(band, TIER_BAND_ACTIVE);
	snprintf(band->base_bdev_name, sizeof(band->base_bdev_name), "%s", base_bdev_name);
	if (wwn) {
		snprintf(band->wwn, sizeof(band->wwn), "%s", wwn);
	}
	if (serial) {
		snprintf(band->serial, sizeof(band->serial), "%s", serial);
	}
	memcpy(band->part_uuid, part_uuid, sizeof(band->part_uuid));
	band->part_start_lba = part_start_lba;
	band->part_size_blocks = part_size_blocks;

	/* Geometry. Each disk reserves [0, sb_blocks) for the superblock; usable =
	 * blockcnt - sb_blocks. The first two bands additionally host the mirrored md
	 * region [0, md_num_blocks) of the composite at base-physical
	 * [sb_blocks, sb_blocks+md_num_blocks); their DATA contribution follows.
	 * The placement decision is bound ONCE here and read back at commit — two
	 * re-derivations of "which md slot is free" is how compute and commit drift.
	 * Everything (geometry, blocklen, sb_blocks, the slot) lives in locals and is
	 * committed to `t` only after every check, so a refused band leaves the
	 * composite untouched. */
	placement = (t->md_mirror_a == UINT32_MAX) ? TIER_PLACE_MD_A :
		    (t->md_mirror_b == UINT32_MAX) ? TIER_PLACE_MD_B : TIER_PLACE_CONCAT;

	if (base_bdev->blockcnt <= sb_blocks) {
		SPDK_ERRLOG("tier: band '%s' too small for superblock reserve\n", base_bdev_name);
		spdk_bdev_module_release_bdev(base_bdev);
		spdk_bdev_close(band->desc);
		free(band);
		return -ENOSPC;
	}
	usable_blocks = base_bdev->blockcnt - sb_blocks;

	if (placement != TIER_PLACE_CONCAT) {
		/* Bands A and B host the md region/mirror (counted ONCE, at slot A) + a
		 * data tail. */
		if (usable_blocks <= t->md_num_blocks) {
			SPDK_ERRLOG("tier: band '%s' too small for md %s\n", base_bdev_name,
				    placement == TIER_PLACE_MD_A ? "region" : "mirror");
			spdk_bdev_module_release_bdev(base_bdev);
			spdk_bdev_close(band->desc);
			free(band);
			return -ENOSPC;
		}
		/* Slot A defines the data start right after md; slot B appends at the
		 * high-water mark. Round the data contribution DOWN to the cluster grain
		 * (the trailing remainder is an unusable hole) so the NEXT band starts
		 * cluster-aligned and no cluster straddles. */
		lba_start = placement == TIER_PLACE_MD_A ? t->md_num_blocks : t->total_num_blocks;
		num_blocks = tier_align_down(t, usable_blocks - t->md_num_blocks);
		phys_offset = (uint64_t)sb_blocks + t->md_num_blocks;
	} else {
		/* Plain concat band. */
		lba_start = t->total_num_blocks;		/* aligned */
		num_blocks = tier_align_down(t, usable_blocks);
		phys_offset = sb_blocks;
	}

	if (num_blocks == 0) {
		SPDK_ERRLOG("tier: band '%s' has no cluster-aligned capacity (cluster_blocks=%" PRIu64 ")\n",
			    base_bdev_name, t->cluster_blocks);
		spdk_bdev_module_release_bdev(base_bdev);
		spdk_bdev_close(band->desc);
		free(band);
		return -ENOSPC;
	}

	/* Same guard as assemble_band: no two bands may overlap in the composite
	 * address space. The auto-layout above cannot produce one on its own, but
	 * placement must never rest solely on total_num_blocks being the high-water
	 * mark of the bands actually present. -EADDRINUSE, distinct from both the
	 * identity refusal and assemble's idempotent-replay -EEXIST. */
	TAILQ_FOREACH(existing, &t->bands, link) {
		if (tier_ranges_overlap(lba_start, num_blocks,
					existing->lba_start, existing->num_blocks)) {
			SPDK_ERRLOG("tier: add band '%s' [%" PRIu64 ", +%" PRIu64
				    ") overlaps band %u\n", base_bdev_name, lba_start,
				    num_blocks, existing->band_id);
			spdk_bdev_module_release_bdev(base_bdev);
			spdk_bdev_close(band->desc);
			free(band);
			return -EADDRINUSE;
		}
	}

	/* Commit — nothing below can fail. */
	t->blocklen = blocklen;
	t->sb_blocks = sb_blocks;
	t->next_band_id++;
	if (placement == TIER_PLACE_MD_A) {
		t->md_mirror_a = band->band_id;
		t->total_num_blocks = t->md_num_blocks;		/* md region occupies [0, md), cluster-aligned;
								 * fresh provisioning only (assembled refuses above) */
	} else if (placement == TIER_PLACE_MD_B) {
		t->md_mirror_b = band->band_id;
	}
	band->lba_start = lba_start;
	band->num_blocks = num_blocks;
	band->phys_offset = phys_offset;
	t->total_num_blocks += num_blocks;

	TAILQ_INSERT_TAIL(&t->bands, band, link);
	t->num_bands++;

	if (out_band_id) {
		*out_band_id = band->band_id;
	}
	SPDK_NOTICELOG("tier '%s': added band %u ('%s', tier=%d) lba_start=%" PRIu64
		       " num_blocks=%" PRIu64 "\n", t->bdev.name, band->band_id,
		       base_bdev_name, tier, band->lba_start, band->num_blocks);
	return 0;
}

/* Place a band at an EXPLICIT stored geometry (from the on-disk superblock) instead of the
 * add_band auto-layout. The CSI agent uses this to reassemble a composite IDENTICALLY across
 * reboots (stable slot to lba_start, regardless of disk enumeration order) and to detect a
 * swapped disk, whose live wwn will not match the slot's stored wwn. */
int
vbdev_tier_assemble_band(struct vbdev_tier *t, const char *base_bdev_name, uint32_t band_id,
			 enum tier_class tier, const char *wwn, const char *serial,
			 const uint8_t *part_uuid, uint64_t part_start_lba,
			 uint64_t part_size_blocks, uint64_t lba_start, uint64_t num_blocks,
			 enum tier_band_state state, bool is_md)
{
	struct tier_band *band, *existing;
	struct spdk_bdev *base_bdev;
	uint64_t phys_offset;
	uint32_t blocklen, sb_blocks;
	int rc;

	assert(part_uuid != NULL);

	/* The band table is FROZEN at register (blockcnt and per-reactor base channels
	 * are fixed there). This RPC is SPDK_RPC_RUNTIME, so without the guard it could
	 * splice into t->bands while reactors walk it lock-free, leaving a torn `next`
	 * pointer. Assembly is always create -> assemble -> register; enforce it. */
	if (t->registered || t->registering) {
		SPDK_ERRLOG("tier '%s': assemble_band after register is not allowed\n", t->bdev.name);
		return -EBUSY;
	}
	/* The RPC decodes band_id/state as raw u32 — bound BOTH before they index
	 * base_ch[] or route I/O (an out-of-enum state would route like ACTIVE). */
	if (band_id >= TIER_MAX_BANDS) {
		SPDK_ERRLOG("tier: assemble band_id %u out of range (max %d)\n",
			    band_id, TIER_MAX_BANDS - 1);
		return -EINVAL;
	}
	if (state > TIER_BAND_RETIRED) {
		SPDK_ERRLOG("tier: assemble band %u invalid state %d\n", band_id, state);
		return -EINVAL;
	}
	if (num_blocks == 0) {
		return -EINVAL;
	}
	/* Reject ranges whose composite end wraps u64 — otherwise the overlap and
	 * capacity checks below (lba_start + num_blocks, phys_offset + num_blocks)
	 * wrap to a small value and an oversized band slips past every guard. */
	if (lba_start > UINT64_MAX - num_blocks) {
		SPDK_ERRLOG("tier: assemble band %u range [%" PRIu64 ", +%" PRIu64 ") overflows\n",
			    band_id, lba_start, num_blocks);
		return -EINVAL;
	}
	/* The data region starts after the mirrored md region; a band placed inside
	 * [0, md) would shadow the mirrored metadata range. */
	if (lba_start < t->md_num_blocks) {
		SPDK_ERRLOG("tier: assemble band %u lba_start %" PRIu64 " inside md region\n",
			    band_id, lba_start);
		return -EINVAL;
	}
	if (is_md && t->md_num_blocks == 0) {
		SPDK_ERRLOG("tier: assemble band %u is_md on a composite without md region\n", band_id);
		return -EINVAL;
	}
	if (is_md && t->md_mirror_a != UINT32_MAX && t->md_mirror_b != UINT32_MAX) {
		SPDK_ERRLOG("tier: assemble band %u — both md mirror slots already assigned\n", band_id);
		return -EINVAL;
	}
	/* -EEXIST is RESERVED for this same-slot check: it is the idempotent-replay
	 * signal of the assembly contract, and it must fire BEFORE the identity guard
	 * below — a true replay carries the same wwn/part_uuid and would otherwise be
	 * misreported as an identity conflict. */
	if (vbdev_tier_band_by_id(t, band_id) != NULL) {
		return -EEXIST;
	}
	rc = tier_unit_identity_validate(part_uuid, part_start_lba, part_size_blocks);
	if (rc != 0) {
		SPDK_ERRLOG("tier: assemble band %u identity tuple is incoherent (uuid %s "
			    "geometry start=%" PRIu64 " size=%" PRIu64 "): whole disk is "
			    "all-zero uuid + 0/0, a partition is a non-zero uuid + its real "
			    "geometry\n", band_id,
			    spdk_mem_all_zero(part_uuid, TIER_PART_UUID_LEN) ? "absent" : "present",
			    part_start_lba, part_size_blocks);
		return rc;
	}
	/* One unit, one band (see tier_band_identity_conflict) — the corruption guard
	 * answers -ENOTUNIQ, never the replay signal. */
	existing = tier_band_identity_conflict(t, wwn, part_uuid);
	if (existing != NULL) {
		char uuid_hex[2 * TIER_PART_UUID_LEN + 1];

		SPDK_ERRLOG("tier: assemble band %u identity (wwn '%s' part_uuid '%s') already "
			    "present on band %u\n", band_id, wwn != NULL ? wwn : "",
			    tier_part_uuid_hex(part_uuid, uuid_hex), existing->band_id);
		return -ENOTUNIQ;
	}
	/* No two bands may overlap in the composite address space; a retired slot keeps
	 * its range as an unreclaimable hole, so it counts too. */
	TAILQ_FOREACH(existing, &t->bands, link) {
		if (tier_ranges_overlap(lba_start, num_blocks,
					existing->lba_start, existing->num_blocks)) {
			SPDK_ERRLOG("tier: assemble band %u [%" PRIu64 ", +%" PRIu64
				    ") overlaps band %u\n", band_id, lba_start, num_blocks,
				    existing->band_id);
			return -EADDRINUSE;
		}
	}
	band = calloc(1, sizeof(*band));
	if (band == NULL) {
		return -ENOMEM;
	}
	band->t = t;
	rc = spdk_bdev_open_ext(base_bdev_name, true, tier_base_event_cb, band, &band->desc);
	if (rc != 0) {
		SPDK_ERRLOG("tier: assemble cannot open '%s' rc=%d\n", base_bdev_name, rc);
		free(band);
		return rc;
	}
	base_bdev = spdk_bdev_desc_get_bdev(band->desc);
	band->base_bdev = base_bdev;
	/* Validated in a LOCAL and committed only after every check (see
	 * vbdev_tier_add_band): a refused band must leave the composite untouched,
	 * blocklen and sb_blocks included. */
	blocklen = t->blocklen;
	if (blocklen == 0) {
		blocklen = base_bdev->blocklen;
		/* Reject a blocklen that cannot host the fixed superblock slot (see
		 * vbdev_tier_add_band) — else the first SB persist fails and the composite
		 * is unrecoverable. */
		if (TIER_SB_SLOT_BYTES % blocklen != 0) {
			SPDK_ERRLOG("tier: assemble band '%s' blocklen %u cannot host the superblock "
				    "slot (%d not a multiple)\n", base_bdev_name, blocklen,
				    TIER_SB_SLOT_BYTES);
			spdk_bdev_close(band->desc);
			free(band);
			return -EINVAL;
		}
	} else if (base_bdev->blocklen != blocklen) {
		SPDK_ERRLOG("tier: assemble band '%s' blocklen %u != composite %u\n",
			    base_bdev_name, base_bdev->blocklen, blocklen);
		spdk_bdev_close(band->desc);
		free(band);
		return -EINVAL;
	}
	sb_blocks = t->sb_blocks != 0 ? t->sb_blocks
		    : (uint32_t)spdk_divide_round_up(TIER_SB_RESERVE_BYTES, blocklen);
	/* The stored geometry must FIT the real disk (the register guard only checks
	 * alignment) — otherwise the band's tail returns -EIO at runtime. */
	phys_offset = is_md ? ((uint64_t)sb_blocks + t->md_num_blocks) : sb_blocks;
	if (phys_offset >= base_bdev->blockcnt ||
	    num_blocks > base_bdev->blockcnt - phys_offset) {
		SPDK_ERRLOG("tier: assemble band %u geometry (phys_off=%" PRIu64 " num=%" PRIu64
			    ") exceeds disk '%s' capacity %" PRIu64 "\n", band_id, phys_offset,
			    num_blocks, base_bdev_name, base_bdev->blockcnt);
		spdk_bdev_close(band->desc);
		free(band);
		return -ENOSPC;
	}
	rc = spdk_bdev_module_claim_bdev(base_bdev, band->desc, &tier_if);
	if (rc != 0) {
		SPDK_ERRLOG("tier: assemble cannot claim '%s' rc=%d\n", base_bdev_name, rc);
		spdk_bdev_close(band->desc);
		free(band);
		return rc;
	}
	/* Commit — nothing below can fail. */
	t->blocklen = blocklen;
	t->sb_blocks = sb_blocks;
	band->band_id = band_id;
	band->tier = tier;
	tier_band_set_state(band, state);
	snprintf(band->base_bdev_name, sizeof(band->base_bdev_name), "%s", base_bdev_name);
	if (wwn) {
		snprintf(band->wwn, sizeof(band->wwn), "%s", wwn);
	}
	if (serial) {
		snprintf(band->serial, sizeof(band->serial), "%s", serial);
	}
	memcpy(band->part_uuid, part_uuid, sizeof(band->part_uuid));
	band->part_start_lba = part_start_lba;
	band->part_size_blocks = part_size_blocks;
	band->lba_start = lba_start;
	band->num_blocks = num_blocks;
	/* md-hosting bands carry the mirrored md region at base-physical [sb_blocks, sb_blocks+md); their
	 * data tail starts after it. Plain bands start at sb_blocks. (Matches vbdev_tier_add_band.) */
	band->phys_offset = phys_offset;
	if (is_md) {
		if (state != TIER_BAND_ACTIVE) {
			t->md_down = band_id;
		}
		if (t->md_mirror_a == UINT32_MAX) {
			t->md_mirror_a = band_id;
		} else if (t->md_mirror_b == UINT32_MAX) {
			t->md_mirror_b = band_id;
		}
	}
	if (band_id >= t->next_band_id) {
		t->next_band_id = band_id + 1;
	}
	if (lba_start + num_blocks > t->total_num_blocks) {
		t->total_num_blocks = lba_start + num_blocks;
	}
	TAILQ_INSERT_TAIL(&t->bands, band, link);
	t->num_bands++;
	t->assembled = true;	/* from now on add_band may only append a plain concat band */
	SPDK_NOTICELOG("tier '%s': assembled band %u ('%s', tier=%d, state=%d) lba_start=%" PRIu64
		       " num_blocks=%" PRIu64 " is_md=%d\n", t->bdev.name, band_id, base_bdev_name,
		       tier, state, lba_start, num_blocks, is_md);
	return 0;
}

struct tier_retire_ctx {
	struct vbdev_tier	*t;
	struct tier_band	*band;
	void			(*cb)(void *cb_arg, int rc);
	void			*cb_arg;
	int			persist_rc;
};

static void
tier_retire_drained(void *cb_arg, int rc)
{
	struct tier_retire_ctx *ctx = cb_arg;

	(void)rc;
	SPDK_NOTICELOG("tier '%s': retired band %u (persist rc=%d)\n",
		       ctx->t->bdev.name, ctx->band->band_id, ctx->persist_rc);
	if (ctx->cb) {
		ctx->cb(ctx->cb_arg, ctx->persist_rc);
	}
	free(ctx);
}

static void
tier_retire_persisted(void *cb_arg, int rc)
{
	struct tier_retire_ctx *ctx = cb_arg;
	int drain_rc;

	ctx->persist_rc = rc;
	/* Drain the band's per-reactor channels BEFORE closing its desc. On a persist
	 * failure we still drain+close, but report the error so the caller retries the
	 * idempotent retire until the SB is durable. */
	drain_rc = tier_band_drain_and_close(ctx->t, ctx->band, tier_retire_drained, ctx);
	if (drain_rc != 0) {
		if (ctx->cb) {
			ctx->cb(ctx->cb_arg, rc != 0 ? rc : drain_rc);
		}
		free(ctx);
	}
}

int
vbdev_tier_retire_band(struct vbdev_tier *t, uint32_t band_id,
		       void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	struct tier_band *band = vbdev_tier_band_by_id(t, band_id);
	struct tier_retire_ctx *ctx;

	if (band == NULL) {
		return -ENODEV;
	}
	if (t->registering) {
		return -EBUSY;
	}
	/* An md-mirror band holds one of the two metadata copies; retiring it would
	 * destroy the blobstore-metadata redundancy with no rebuild path. */
	if (band_id == t->md_mirror_a || band_id == t->md_mirror_b) {
		SPDK_ERRLOG("tier '%s': refusing to retire md-mirror band %u\n",
			    t->bdev.name, band_id);
		return -EBUSY;
	}
	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		return -ENOMEM;
	}
	ctx->t = t;
	ctx->band = band;
	ctx->cb = cb;
	ctx->cb_arg = cb_arg;

	/* The caller guarantees the band was evacuated (clusters relocated) before
	 * retiring. The slot and its LBA range stay as an unreclaimable hole. Re-running
	 * the flow on an already-RETIRED band is the idempotent retry path: it
	 * re-persists (in case the first persist failed) and re-closes. */
	tier_band_set_state(band, TIER_BAND_RETIRED);
	/* Persist to the SURVIVING bands BEFORE closing the retired one's desc, so the
	 * seq bump durably records the retirement, then drain+close, then complete: the
	 * caller acks only a durable retirement. */
	if (t->sb_ready) {
		if (tier_sb_write_all(t, tier_retire_persisted, ctx) != 0) {
			free(ctx);
			return -ENOMEM;
		}
	} else {
		tier_retire_persisted(ctx, 0);
	}
	return 0;
}

static void
tier_run_teardown(struct vbdev_tier *t)
{
	if (t->registered) {
		/* registered: unregister triggers destruct (frees bands + node) */
		spdk_bdev_unregister(&t->bdev, NULL, NULL);
	} else {
		/* never registered: free directly */
		TAILQ_REMOVE(&g_tier_nodes, t, link);
		_tier_device_unregister_cb(t);
	}
}

int
vbdev_tier_delete(struct vbdev_tier *t, void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	if (t->deleting) {
		return -EALREADY;
	}
	t->deleting = true;
	t->delete_cb = cb;
	t->delete_cb_arg = cb_arg;
	/* An in-flight async op — SB fan-out, relocate copy, md resync, register-time
	 * seq rehydrate — holds this composite's base-band descriptors and pointers into
	 * `t`, so unregistering now would free them under the op. Defer the teardown; a
	 * queued follow-up fan-out counts too, since it will hold descriptors. */
	if (t->sb_write_inflight || t->sb_write_queued || t->async_inflight > 0) {
		t->delete_pending = true;
		return 0;
	}
	tier_run_teardown(t);
	return 0;
}

/* Run a teardown deferred behind async work, but only once EVERYTHING that pins
 * `t` has drained (no SB fan-out in flight or queued, no relocate/resync/
 * rehydrate). Returns true if it ran the teardown — the caller must not touch `t`. */
static bool
tier_run_deferred_delete(struct vbdev_tier *t)
{
	if (t->delete_pending && t->async_inflight == 0 &&
	    !t->sb_write_inflight && !t->sb_write_queued) {
		t->delete_pending = false;
		tier_run_teardown(t);
		return true;
	}
	return false;
}

/* Bracket a composite async op (relocate / resync / register seq-rehydrate) whose
 * context holds pointers into `t`. Call _begin before launching the async chain and
 * _end at its terminal completion. _end may run a delete deferred behind the op —
 * after it returns, the caller must not touch `t`. */
static void
tier_async_op_begin(struct vbdev_tier *t)
{
	t->async_inflight++;
}

static void
tier_async_op_end(struct vbdev_tier *t)
{
	if (t->async_inflight > 0) {
		t->async_inflight--;
	}
	tier_run_deferred_delete(t);
}

/* Run any teardown deferred behind an SB fan-out, now that it has drained. Called
 * from tier_sb_fanout_complete. Returns true if a deferred delete consumed the
 * composite (caller must not touch `t`). */
bool
vbdev_tier_sb_fanout_idle(struct vbdev_tier *t)
{
	struct tier_band *b, *tmp;

	/* A queued follow-up fan-out still OWNS callbacks coalesced behind this one, and
	 * some of them release an async_inflight ref at their terminal. Dropping the
	 * follow-up would strand those callbacks, leak the ref, and the deferred delete
	 * would NEVER run. Return false and let the caller run the follow-up; tear down
	 * here only when no follow-up remains. */
	if (t->delete_pending) {
		if (t->sb_write_queued) {
			return false;	/* caller runs the queued follow-up (serves the cbs) */
		}
		tier_run_deferred_delete(t);	/* runs iff async_inflight == 0 */
		return true;
	}
	/* A base hot-remove that landed during the fan-out deferred the degraded band's
	 * channel-drain+close. The fan-out has drained, so the desc no longer has an
	 * in-flight SB write — close it now. The band is DEGRADED, hence excluded from
	 * any follow-up fan-out. */
	TAILQ_FOREACH_SAFE(b, &t->bands, link, tmp) {
		if (!b->close_pending) {
			continue;
		}
		b->close_pending = false;
		tier_band_drain_and_close(t, b, NULL, NULL);
	}
	return false;
}

/* Fire-and-forget superblock persistence completion (logs failures). */
static void
tier_sb_persist_cb(void *cb_arg, int rc)
{
	if (rc != 0) {
		SPDK_ERRLOG("tier: superblock persist failed rc=%d\n", rc);
	}
}

/* A registration: read the superblock of every disk, take them into account, write the
 * first one of this life, then show the bdev.
 *
 * The CSI replays create/assemble/register with t->seq = 0, so the sequence restarts above
 * the highest one found: seq 1 would be out-voted FOREVER by a pre-restart superblock, and
 * the composite reassembled to the STALE geometry, silently undoing every retire and
 * relocate persisted since. */
struct tier_register_ctx {
	struct vbdev_tier	*t;
	void			(*cb)(void *cb_arg, int rc);
	void			*cb_arg;
	int			remaining;
	int			rc;
	bool			seq_unknown;	/* a disk could not be read */
	/* The superblock found on the disk of each band, by band slot. */
	struct tier_superblock	*sb[TIER_MAX_BANDS];
};

struct tier_register_read {
	struct tier_register_ctx *ctx;
	struct tier_band	*band;
};

/* The one terminal. */
static void
tier_register_finish(struct tier_register_ctx *ctx, int rc)
{
	struct vbdev_tier *t = ctx->t;
	int i;

	t->registering = false;
	for (i = 0; i < TIER_MAX_BANDS; i++) {
		free(ctx->sb[i]);
	}
	ctx->cb(ctx->cb_arg, rc);
	free(ctx);
	tier_async_op_end(t);	/* may free t */
}

/* Every band/region boundary MUST be cluster-aligned, else a blobstore cluster can
 * straddle a boundary and its I/O fails -EIO. Refuse to register otherwise: turn a
 * latent corruption into an explicit provisioning error. */
static int
tier_check_alignment(struct vbdev_tier *t)
{
	struct tier_band *vb;

	if (t->cluster_blocks <= 1) {
		return 0;
	}
	if (t->md_num_blocks % t->cluster_blocks != 0) {
		SPDK_ERRLOG("tier '%s': md_num_blocks %" PRIu64 " not aligned to cluster %" PRIu64 "\n",
			    t->bdev.name, t->md_num_blocks, t->cluster_blocks);
		return -EINVAL;
	}
	TAILQ_FOREACH(vb, &t->bands, link) {
		if (tier_band_state(vb) == TIER_BAND_RETIRED) {
			continue;
		}
		if (vb->lba_start % t->cluster_blocks != 0 || vb->num_blocks % t->cluster_blocks != 0) {
			SPDK_ERRLOG("tier '%s': band %u geometry (lba_start=%" PRIu64 " num_blocks=%"
				    PRIu64 ") not cluster-aligned (%" PRIu64 ")\n", t->bdev.name,
				    vb->band_id, vb->lba_start, vb->num_blocks, t->cluster_blocks);
			return -EINVAL;
		}
	}
	return 0;
}

static bool
tier_band_is_md(const struct vbdev_tier *t, uint32_t band_id)
{
	return band_id == t->md_mirror_a || band_id == t->md_mirror_b;
}

/* The newest superblock of the generation the assembled bands belong to, NULL if no disk
 * has one. The generation is that of the metadata: a disk reused from another composite
 * may carry any superblock, and a higher sequence. */
static const struct tier_superblock *
tier_register_reference(struct tier_register_ctx *ctx)
{
	struct vbdev_tier *t = ctx->t;
	const struct tier_superblock *sb, *best = NULL;
	const uint8_t *gen = NULL;
	struct tier_band *b;
	bool active, md;
	int rank, best_rank = 0;
	uint32_t i;

	TAILQ_FOREACH(b, &t->bands, link) {
		sb = ctx->sb[b->band_id];
		if (sb == NULL) {
			continue;
		}
		active = tier_band_state(b) == TIER_BAND_ACTIVE;
		md = tier_band_is_md(t, b->band_id);
		rank = active ? (md ? 4 : 3) : (md ? 2 : 1);
		if (rank > best_rank || (rank == best_rank && sb->seq > best->seq)) {
			best_rank = rank;
			best = sb;
		}
	}
	if (best == NULL) {
		return NULL;
	}
	gen = best->generation_uuid;
	for (i = 0; i < TIER_MAX_BANDS; i++) {
		sb = ctx->sb[i];
		if (sb != NULL && memcmp(sb->generation_uuid, gen, TIER_SB_GEN_UUID_LEN) == 0 &&
		    sb->seq > best->seq) {
			best = sb;
		}
	}
	return best;
}

/* What the assembly says must be what the superblock says, for every band both know: a
 * disk in another slot, a band at another place or a metadata region of another size is
 * data read at the wrong address. */
static int
tier_register_check(struct tier_register_ctx *ctx, const struct tier_superblock *ref)
{
	struct vbdev_tier *t = ctx->t;
	const struct tier_superblock *own;
	const struct tier_sb_band *e;
	struct tier_band *b;
	uint32_t i;
	bool md;

	if (ref->num_bands > TIER_MAX_BANDS || ref->md_num_blocks != t->md_num_blocks ||
	    ref->blocklen != t->blocklen) {
		SPDK_ERRLOG("tier '%s': %" PRIu64 " metadata blocks of %u bytes, the superblock has %"
			    PRIu64 " of %u\n", t->bdev.name, t->md_num_blocks, t->blocklen,
			    ref->md_num_blocks, ref->blocklen);
		return -EPROTO;
	}
	TAILQ_FOREACH(b, &t->bands, link) {
		own = ctx->sb[b->band_id];
		if (own != NULL && own->this_band_id != b->band_id &&
		    memcmp(own->generation_uuid, ref->generation_uuid, TIER_SB_GEN_UUID_LEN) == 0) {
			SPDK_ERRLOG("tier '%s': disk '%s' is band %u, assembled as band %u\n",
				    t->bdev.name, b->base_bdev_name, own->this_band_id, b->band_id);
			return -EPROTO;
		}
	}
	for (i = 0; i < ref->num_bands; i++) {
		e = &ref->bands[i];
		md = e->band_id == ref->md_mirror_a || e->band_id == ref->md_mirror_b;
		b = vbdev_tier_band_by_id(t, e->band_id);
		if (b != NULL) {
			if (b->lba_start == e->lba_start && b->num_blocks == e->num_blocks &&
			    tier_band_is_md(t, b->band_id) == md &&
			    (e->state != TIER_BAND_RETIRED ||
			     tier_band_state(b) == TIER_BAND_RETIRED)) {
				continue;
			}
			SPDK_ERRLOG("tier '%s': band %u assembled at [%" PRIu64 ", +%" PRIu64
				    ") state %d md %d, the superblock has [%" PRIu64 ", +%" PRIu64
				    ") state %u md %d\n", t->bdev.name, b->band_id, b->lba_start,
				    b->num_blocks, tier_band_state(b), tier_band_is_md(t, b->band_id),
				    e->lba_start, e->num_blocks, e->state, md);
			return -EPROTO;
		}
		if (e->band_id >= TIER_MAX_BANDS || e->state > TIER_BAND_RETIRED ||
		    e->num_blocks == 0 || e->lba_start > UINT64_MAX - e->num_blocks) {
			SPDK_ERRLOG("tier '%s': the superblock's band %u is malformed\n",
				    t->bdev.name, e->band_id);
			return -EPROTO;
		}
		TAILQ_FOREACH(b, &t->bands, link) {
			if (tier_ranges_overlap(b->lba_start, b->num_blocks, e->lba_start,
						e->num_blocks)) {
				SPDK_ERRLOG("tier '%s': band %u is assembled over the range of absent "
					    "band %u\n", t->bdev.name, b->band_id, e->band_id);
				return -EPROTO;
			}
		}
	}
	/* The mirrors are the superblock's. A composite of one may grow the other. */
	if (ref->md_mirror_a != UINT32_MAX && ref->md_mirror_b != UINT32_MAX) {
		TAILQ_FOREACH(b, &t->bands, link) {
			if (tier_band_is_md(t, b->band_id) && b->band_id != ref->md_mirror_a &&
			    b->band_id != ref->md_mirror_b) {
				SPDK_ERRLOG("tier '%s': band %u assembled as a metadata mirror, which "
					    "are bands %u and %u\n", t->bdev.name, b->band_id,
					    ref->md_mirror_a, ref->md_mirror_b);
				return -EPROTO;
			}
		}
	}
	return 0;
}

/* The bands of the superblock whose disks are absent: in their slots, DEGRADED. Left out,
 * the first superblock written would forget them, and with it the range of a retired
 * disk, the mirror that is to come back, or the size of the composite. */
static int
tier_register_add_absent(struct vbdev_tier *t, const struct tier_superblock *ref)
{
	const struct tier_sb_band *e;
	struct tier_band *b;
	uint32_t i;
	bool md;

	for (i = 0; i < ref->num_bands; i++) {
		e = &ref->bands[i];
		if (vbdev_tier_band_by_id(t, e->band_id) != NULL) {
			continue;
		}
		b = calloc(1, sizeof(*b));
		if (b == NULL) {
			return -ENOMEM;	/* those added so far are found by the next attempt */
		}
		md = e->band_id == ref->md_mirror_a || e->band_id == ref->md_mirror_b;
		b->t = t;
		b->band_id = e->band_id;
		b->tier = e->tier;
		b->state = e->state == TIER_BAND_RETIRED ? TIER_BAND_RETIRED : TIER_BAND_DEGRADED;
		snprintf(b->wwn, sizeof(b->wwn), "%.*s", (int)sizeof(e->wwn), e->wwn);
		snprintf(b->serial, sizeof(b->serial), "%.*s", (int)sizeof(e->serial), e->serial);
		memcpy(b->part_uuid, e->part_uuid, sizeof(b->part_uuid));
		b->part_start_lba = e->part_start_lba;
		b->part_size_blocks = e->part_size_blocks;
		b->lba_start = e->lba_start;
		b->num_blocks = e->num_blocks;
		b->phys_offset = t->sb_blocks + (md ? t->md_num_blocks : 0);
		TAILQ_INSERT_TAIL(&t->bands, b, link);
		t->num_bands++;
		t->next_band_id = spdk_max(t->next_band_id, b->band_id + 1);
		t->total_num_blocks = spdk_max(t->total_num_blocks, b->lba_start + b->num_blocks);
		SPDK_WARNLOG("tier '%s': band %u (wwn '%s') has no disk, state=%d\n", t->bdev.name,
			     b->band_id, b->wwn, b->state);
	}
	return 0;
}

/* Which of the two mirrors is good. The caller's word is not enough to serve metadata from
 * a disk: a mirror is good if its superblock is of this generation, and no other says it
 * missed writes. */
static void
tier_register_check_mirrors(struct tier_register_ctx *ctx, const struct tier_superblock *ref)
{
	struct vbdev_tier *t = ctx->t;
	uint32_t ids[2] = { ref->md_mirror_a, ref->md_mirror_b };
	struct tier_band *leg[2], *b;
	bool recorded_down[2] = { false, false }, blank[2], down[2];
	uint64_t seq[2] = { 0, 0 };
	uint32_t i, k, md_down = UINT32_MAX;

	/* The mirror a composite of one grows: assembled, unknown to the superblock. */
	TAILQ_FOREACH(b, &t->bands, link) {
		if (tier_band_is_md(t, b->band_id) && b->band_id != ids[0] && b->band_id != ids[1]) {
			ids[ids[0] == UINT32_MAX ? 0 : 1] = b->band_id;
		}
	}
	if (t->md_num_blocks == 0 || ids[0] == UINT32_MAX || ids[1] == UINT32_MAX) {
		return;
	}
	t->md_mirror_a = ids[0];
	t->md_mirror_b = ids[1];
	for (i = 0; i < ref->num_bands; i++) {
		for (k = 0; k < 2; k++) {
			recorded_down[k] |= ref->bands[i].band_id == ids[k] &&
					    ref->bands[i].state != TIER_BAND_ACTIVE;
		}
	}
	if (recorded_down[0] && recorded_down[1]) {
		/* Only an older image records both. Which was the last is not in it. */
		recorded_down[0] = recorded_down[1] = false;
	}
	for (k = 0; k < 2; k++) {
		const struct tier_superblock *own = ctx->sb[ids[k]];

		leg[k] = vbdev_tier_band_by_id(t, ids[k]);
		blank[k] = leg[k]->desc != NULL &&
			   (own == NULL || memcmp(own->generation_uuid, ref->generation_uuid,
						  TIER_SB_GEN_UUID_LEN) != 0);
		if (own != NULL && !blank[k]) {
			seq[k] = own->seq;
		}
		down[k] = recorded_down[k] || blank[k] || tier_band_state(leg[k]) != TIER_BAND_ACTIVE;
	}
	if (!down[0] && !down[1] && seq[0] != seq[1]) {
		/* Both good by the record, but one missed a superblock: take the sure one. */
		down[seq[0] < seq[1] ? 0 : 1] = true;
	}
	for (k = 0; k < 2; k++) {
		if (down[k] && tier_band_state(leg[k]) == TIER_BAND_ACTIVE) {
			SPDK_WARNLOG("tier '%s': metadata mirror %u is %s, degraded until a "
				     "bdev_tier_resync_md\n", t->bdev.name, ids[k],
				     blank[k] ? "blank or of another composite" : "stale");
			tier_band_set_state(leg[k], TIER_BAND_DEGRADED);
		}
	}
	/* Of two that are down the superblock can only disown one: the one that is no good,
	 * not the one whose disk is absent and may be. */
	for (k = 0; k < 2 && md_down == UINT32_MAX; k++) {
		if (down[k] && !down[1 - k]) {
			md_down = ids[k];
		}
	}
	for (k = 0; k < 2 && md_down == UINT32_MAX; k++) {
		if (recorded_down[k] || blank[k]) {
			md_down = ids[k];
		}
	}
	for (k = 0; k < 2 && md_down == UINT32_MAX; k++) {
		if (down[k] && leg[k]->desc != NULL) {
			md_down = ids[k];
		}
	}
	__atomic_store_n(&t->md_down_durable, false, __ATOMIC_RELEASE);
	__atomic_store_n(&t->md_down, md_down, __ATOMIC_RELEASE);
}

static int
tier_register_adopt(struct tier_register_ctx *ctx)
{
	struct vbdev_tier *t = ctx->t;
	const struct tier_superblock *ref;
	int rc;

	if (!t->assembled) {
		return 0;	/* new, whatever its disks were part of */
	}
	ref = tier_register_reference(ctx);
	if (ref == NULL) {
		SPDK_WARNLOG("tier '%s': assembled over disks without a superblock\n", t->bdev.name);
		return 0;
	}
	rc = tier_register_check(ctx, ref);
	if (rc != 0) {
		return rc;
	}
	/* The composite is the same one: under another generation, a disk that comes back would
	 * be taken for a stranger. */
	memcpy(t->gen_uuid, ref->generation_uuid, sizeof(t->gen_uuid));
	rc = tier_register_add_absent(t, ref);
	if (rc != 0) {
		return rc;
	}
	tier_register_check_mirrors(ctx, ref);
	return 0;
}

static int
tier_register_bdev(struct vbdev_tier *t)
{
	struct tier_band *ab;
	int rc;

	t->bdev.blocklen = t->blocklen;
	t->bdev.blockcnt = t->total_num_blocks;
	/* The strictest buffer alignment of the bands. A request in host memory is aligned once,
	 * here, rather than by the band; one served with no copy brings the kernel's own pages to
	 * the band, so the ublk disk over an lvol of this composite asks the kernel for them aligned
	 * as the band needs (an O_DIRECT file over a 4 KiB disk). The lvol takes it from here. */
	TAILQ_FOREACH(ab, &t->bands, link) {
		if (tier_band_state(ab) != TIER_BAND_RETIRED && ab->desc != NULL) {
			t->bdev.required_alignment = spdk_max(t->bdev.required_alignment,
							      spdk_bdev_desc_get_bdev(ab->desc)->required_alignment);
			/* A band with a volatile write cache gives the composite one: the lvol
			 * above announces it (fork 0085), and its flushes reach the band. */
			t->bdev.write_cache |= spdk_bdev_desc_get_bdev(ab->desc)->write_cache;
		}
	}

	spdk_io_device_register(t, tier_ch_create_cb, tier_ch_destroy_cb,
				sizeof(struct tier_io_channel), t->bdev.name);

	rc = spdk_bdev_register(&t->bdev);
	if (rc != 0) {
		SPDK_ERRLOG("tier: bdev_register('%s') failed rc=%d\n", t->bdev.name, rc);
		spdk_io_device_unregister(t, NULL);
		return rc;
	}
	t->registered = true;
	SPDK_NOTICELOG("tier '%s' registered: %u bands, %" PRIu64 " blocks of %u bytes (sb_blocks=%u)\n",
		       t->bdev.name, t->num_bands, t->bdev.blockcnt, t->bdev.blocklen, t->sb_blocks);
	return 0;
}

static void
tier_register_persisted(void *cb_arg, int rc)
{
	struct tier_register_ctx *ctx = cb_arg;

	if (rc == 0 && ctx->t->deleting) {
		rc = -ECANCELED;
	}
	if (rc == 0) {
		rc = tier_register_bdev(ctx->t);
	}
	tier_register_finish(ctx, rc);
}

static void
tier_register_reads_done(struct tier_register_ctx *ctx)
{
	struct vbdev_tier *t = ctx->t;
	int i, rc = ctx->rc;

	if (rc == 0 && t->deleting) {
		rc = -ECANCELED;
	}
	if (rc != 0) {
		tier_register_finish(ctx, rc);
		return;
	}
	for (i = 0; i < TIER_MAX_BANDS; i++) {
		if (ctx->sb[i] != NULL) {
			t->seq = spdk_max(t->seq, ctx->sb[i]->seq);
		}
	}
	if (ctx->seq_unknown) {
		/* Above whatever the disk that cannot be read may hold. */
		t->seq += 1ULL << 32;
	}
	rc = tier_register_adopt(ctx);
	if (rc == 0) {
		rc = tier_check_alignment(t);
	}
	if (rc == 0) {
		t->sb_ready = true;
		rc = tier_sb_write_all(t, tier_register_persisted, ctx);
	}
	if (rc != 0) {
		tier_register_finish(ctx, rc);
	}
}

static void
tier_register_read_cb(void *cb_arg, const struct tier_superblock *sb, int rc)
{
	struct tier_register_read *rd = cb_arg;
	struct tier_register_ctx *ctx = rd->ctx;
	struct tier_band *band = rd->band;

	free(rd);
	switch (tier_sb_read_answer(sb, rc)) {
	case TIER_SB_READ_FOUND:
		ctx->sb[band->band_id] = malloc(sizeof(*sb));
		if (ctx->sb[band->band_id] == NULL) {
			ctx->rc = -ENOMEM;
			break;
		}
		memcpy(ctx->sb[band->band_id], sb, sizeof(*sb));
		break;
	case TIER_SB_READ_NONE:
		break;
	case TIER_SB_READ_FAILED:
		if (tier_band_state(band) == TIER_BAND_ACTIVE) {
			SPDK_ERRLOG("tier '%s': cannot read the superblock of band %u ('%s'): %s. "
				    "Retry, or assemble it degraded\n", ctx->t->bdev.name,
				    band->band_id, band->base_bdev_name, spdk_strerror(-rc));
			ctx->rc = rc;
		} else {
			ctx->seq_unknown = true;
		}
		break;
	}
	tier_band_desc_unpin(band);
	if (--ctx->remaining == 0) {
		tier_register_reads_done(ctx);
	}
}

/* Register the composite bdev once its bands are configured (called by RPC). */
int
vbdev_tier_register(struct vbdev_tier *t, void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	struct tier_register_ctx *ctx;
	struct tier_register_read *rd;
	struct tier_band *b;
	int rc;

	/* A re-register would fail spdk_bdev_register with -EEXIST, and the error path
	 * would then spdk_io_device_unregister() the io_device of the LIVE bdev.
	 * Refuse up front. */
	if (t->registered) {
		return -EEXIST;
	}
	if (t->registering || t->deleting) {
		return -EBUSY;
	}
	if (t->num_bands == 0 || t->blocklen == 0) {
		return -EINVAL;
	}
	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		return -ENOMEM;
	}
	ctx->t = t;
	ctx->cb = cb;
	ctx->cb_arg = cb_arg;
	ctx->remaining = 1;	/* hold a ref while launching the per-band reads */
	t->registering = true;
	tier_async_op_begin(t);	/* defer any delete until this is over */
	TAILQ_FOREACH(b, &t->bands, link) {
		if (b->desc == NULL) {
			continue;	/* absent, or unplugged since its assembly */
		}
		rd = calloc(1, sizeof(*rd));
		if (rd == NULL) {
			ctx->rc = -ENOMEM;
			continue;
		}
		rd->ctx = ctx;
		rd->band = b;
		ctx->remaining++;
		tier_band_desc_pin(b);	/* against an unplug */
		rc = tier_sb_read_desc(b->desc, t->blocklen, tier_register_read_cb, rd);
		if (rc != 0) {
			ctx->rc = rc;
			ctx->remaining--;
			tier_band_desc_unpin(b);
			free(rd);
		}
	}
	if (--ctx->remaining == 0) {
		tier_register_reads_done(ctx);
	}
	return 0;
}

/* --------------------------------------------------------------------------
 * relocate / quiesce co-design — only the registering module may quiesce.
 * -------------------------------------------------------------------------- */

/* Direct base-bdev copy between bands, bypassing the composite and its quiesce. When
 * verify is on, the destination is read back and CRC32c-compared with the source, so a
 * silent media/write corruption is detected at relocate time rather than later. */
struct tier_copy_ctx {
	struct vbdev_tier	*t;		/* for the async-op lifecycle ref */
	struct tier_band	*src_band;
	struct tier_band	*dst_band;
	struct spdk_io_channel	*src_ch;
	struct spdk_io_channel	*dst_ch;
	void			*buf;		/* source data (also the write buffer) */
	void			*vbuf;		/* read-back verify buffer */
	uint64_t		src_phys;
	uint64_t		dst_phys;
	uint64_t		num_blocks;
	uint32_t		blocklen;
	uint32_t		src_crc;	/* CRC32c of buf, computed after the source read */
	bool			verify;		/* run the read-back + CRC check (per disk class) */
	struct spdk_bdev_io_wait_entry	io_wait;
	tier_relocate_cb	cb_fn;
	void			*cb_arg;
};

/* A step of a copy found no bdev_io: run it again when there is one. Being short of them says
 * nothing of the disks. On the copy's thread, which the channel is of. */
static int
tier_step_wait(struct spdk_bdev_io_wait_entry *entry, struct tier_band *band,
	       struct spdk_io_channel *ch, spdk_bdev_io_wait_cb step, void *ctx)
{
	entry->bdev = spdk_bdev_desc_get_bdev(band->desc);
	entry->cb_fn = step;
	entry->cb_arg = ctx;
	return spdk_bdev_queue_io_wait(entry->bdev, ch, entry);
}

static void tier_copy_read(void *arg);
static void tier_copy_write(void *arg);
static void tier_copy_flush(void *arg);
static void tier_copy_read_back(void *arg);

static void
tier_copy_finish(struct tier_copy_ctx *c, int rc)
{
	struct vbdev_tier *t = c->t;

	if (c->src_ch) {
		spdk_put_io_channel(c->src_ch);
	}
	if (c->dst_ch) {
		spdk_put_io_channel(c->dst_ch);
	}
	/* Release the desc pins AFTER the channels — a hot-remove close deferred
	 * behind this engine may run at the unpin. */
	tier_band_desc_unpin(c->src_band);
	tier_band_desc_unpin(c->dst_band);
	if (c->buf) {
		spdk_dma_free(c->buf);
	}
	if (c->vbuf) {
		spdk_dma_free(c->vbuf);
	}
	c->cb_fn(c->cb_arg, rc);
	free(c);
	/* Release the composite async ref LAST — this may run a bdev_tier_delete that
	 * was deferred behind this relocate, so `t` must not be touched after. */
	tier_async_op_end(t);
}

/* A band's desc is NULLed by tier_band_drain_and_close on hot-remove. The desc pins
 * keep it open under the engine, so this re-check is the early abort on a
 * hot-removed or degraded destination, not a NULL-deref guard. */
static inline bool
tier_copy_dst_alive(const struct tier_copy_ctx *c)
{
	return c->dst_band->desc != NULL && tier_band_state(c->dst_band) == TIER_BAND_ACTIVE;
}

/* The outcome of submitting a step to a band. */
static void
tier_copy_submitted(struct tier_copy_ctx *c, int rc, struct tier_band *band,
		    struct spdk_io_channel *ch, spdk_bdev_io_wait_cb step)
{
	if (rc == -ENOMEM) {
		rc = tier_step_wait(&c->io_wait, band, ch, step, c);
	}
	if (rc != 0) {
		tier_copy_finish(c, rc);
	}
}

/* Write-then-flush durability step. A base WITHOUT FLUSH support has no volatile
 * write cache to drain — the completed write IS durable, so short-circuit to the
 * callback instead of submitting a flush that spdk_bdev_flush_blocks fails
 * synchronously. The callback must accept bdev_io == NULL on that short-circuit. */
static int
tier_flush_or_durable(struct spdk_bdev_desc *desc, struct spdk_io_channel *ch,
		      uint64_t offset_blocks, uint64_t num_blocks,
		      spdk_bdev_io_completion_cb cb, void *cb_arg)
{
	if (!spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(desc),
					 SPDK_BDEV_IO_TYPE_FLUSH)) {
		cb(NULL, true, cb_arg);
		return 0;
	}
	return spdk_bdev_flush_blocks(desc, ch, offset_blocks, num_blocks, cb, cb_arg);
}

/* Destination read-back complete — CRC32c-compare with the source. */
static void
tier_copy_verify_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_copy_ctx *c = cb_arg;
	uint32_t dst_crc;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_copy_finish(c, -EIO);
		return;
	}
	dst_crc = spdk_crc32c_update(c->vbuf, c->num_blocks * (uint64_t)c->blocklen, ~0u);
	if (dst_crc != c->src_crc) {
		SPDK_ERRLOG("tier: relocate CRC mismatch (src=%08x dst=%08x) — write corruption\n",
			    c->src_crc, dst_crc);
		tier_copy_finish(c, -EIO);
		return;
	}
	tier_copy_finish(c, 0);
}

/* Destination flushed — durability is now satisfied on EVERY path. If verify is off
 * the relocate is done; otherwise read the destination back from MEDIA (the flush
 * guaranteed it landed, not just the write cache) and CRC-compare with the source. */
static void
tier_copy_flush_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_copy_ctx *c = cb_arg;

	if (bdev_io != NULL) {	/* NULL on the no-FLUSH-support short-circuit */
		spdk_bdev_free_io(bdev_io);
	}
	if (!success) {
		tier_copy_finish(c, -EIO);
		return;
	}
	/* The read-back and verify are optional per disk class — on media the
	 * control-plane trusts, skip the extra read; the durability flush already ran.
	 * The blob freeze already makes the move correct, so verify only detects a
	 * SILENT media/write corruption at relocate time. */
	if (!c->verify) {
		tier_copy_finish(c, 0);
		return;
	}
	c->vbuf = spdk_dma_malloc(c->num_blocks * (uint64_t)c->blocklen, c->blocklen, NULL);
	if (c->vbuf == NULL) {
		tier_copy_finish(c, -ENOMEM);
		return;
	}
	tier_copy_read_back(c);
}

static void
tier_copy_read_back(void *arg)
{
	struct tier_copy_ctx *c = arg;
	int rc;

	if (!tier_copy_dst_alive(c)) {
		tier_copy_finish(c, -EIO);	/* destination hot-removed mid-copy */
		return;
	}
	rc = spdk_bdev_read_blocks(c->dst_band->desc, c->dst_ch, c->vbuf, c->dst_phys,
				   c->num_blocks, tier_copy_verify_done, c);
	tier_copy_submitted(c, rc, c->dst_band, c->dst_ch, tier_copy_read_back);
}

static void
tier_copy_write_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_copy_ctx *c = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_copy_finish(c, -EIO);
		return;
	}
	tier_copy_flush(c);
}

static void
tier_copy_flush(void *arg)
{
	struct tier_copy_ctx *c = arg;
	int rc;

	if (!tier_copy_dst_alive(c)) {
		tier_copy_finish(c, -EIO);	/* destination hot-removed mid-copy */
		return;
	}
	/* FLUSH the destination on EVERY path, not only under `verify`: the caller swaps
	 * the L2P and frees the SOURCE cluster the moment this relocate ACKs, so data
	 * still sitting in the destination's volatile write cache is LOST on a power cut.
	 * Flush-before-commit is unconditional; the read-back and CRC stay opt-in. */
	rc = tier_flush_or_durable(c->dst_band->desc, c->dst_ch, c->dst_phys, c->num_blocks,
				   tier_copy_flush_done, c);
	if (rc != 0) {
		tier_copy_submitted(c, rc, c->dst_band, c->dst_ch, tier_copy_flush);
	}
}

static void
tier_copy_read_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_copy_ctx *c = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_copy_finish(c, -EIO);
		return;
	}
	/* Snapshot the source CRC now: the caller holds an lvol-bdev quiesce that
	 * DRAINED in-flight host writes before this copy started, so the source is
	 * stable. A blob freeze alone would not drain them. */
	if (c->verify) {
		c->src_crc = spdk_crc32c_update(c->buf, c->num_blocks * (uint64_t)c->blocklen, ~0u);
	}
	tier_copy_write(c);
}

static void
tier_copy_write(void *arg)
{
	struct tier_copy_ctx *c = arg;
	int rc;

	if (!tier_copy_dst_alive(c)) {
		tier_copy_finish(c, -EIO);	/* destination hot-removed mid-copy */
		return;
	}
	rc = spdk_bdev_write_blocks(c->dst_band->desc, c->dst_ch, c->buf, c->dst_phys,
				    c->num_blocks, tier_copy_write_done, c);
	tier_copy_submitted(c, rc, c->dst_band, c->dst_ch, tier_copy_write);
}

static void
tier_copy_read(void *arg)
{
	struct tier_copy_ctx *c = arg;
	int rc;

	rc = spdk_bdev_read_blocks(c->src_band->desc, c->src_ch, c->buf, c->src_phys,
				   c->num_blocks, tier_copy_read_done, c);
	tier_copy_submitted(c, rc, c->src_band, c->src_ch, tier_copy_read);
}

/* The caller must run this ENTIRE copy under an LVOL-BDEV quiesce (spdk_bdev_quiesce:
 * drains outstanding host I/O, then holds new I/O ABOVE the blob-to-LBA translation)
 * plus an inner blob-level freeze — NOT a composite-level quiesce, which holds host
 * writes BELOW the translation so a held write replays to the OLD lba after the L2P
 * swap and lands on a freed cluster. Both halves matter: a freeze alone gates only NEW
 * submissions, while a write already in flight could land after this copy read it. The
 * window stalls the blob for drain+read+flush+readback+commit. This copy path reads the
 * base bdevs DIRECTLY, so it is not itself held by the quiesce or the freeze. */
int
vbdev_tier_relocate_copy(struct vbdev_tier *t, uint64_t src_lba, uint64_t dst_lba,
			 uint64_t num_blocks, bool verify, tier_relocate_cb cb_fn, void *cb_arg)
{
	struct tier_copy_ctx *c;
	struct tier_band *sb, *db;
	uint64_t src_off, dst_off;

	sb = vbdev_tier_band_of_lba(t, src_lba, &src_off);
	db = vbdev_tier_band_of_lba(t, dst_lba, &dst_off);
	if (sb == NULL || db == NULL || tier_band_state(sb) != TIER_BAND_ACTIVE ||
	    tier_band_state(db) != TIER_BAND_ACTIVE || sb->desc == NULL || db->desc == NULL) {
		return -EIO;
	}
	/* The copy must stay inside both bands: a straddling range would read or write a
	 * NEIGHBOUR band's blocks through the wrong phys mapping. */
	if (src_off + num_blocks > sb->num_blocks || dst_off + num_blocks > db->num_blocks) {
		SPDK_ERRLOG("tier: relocate copy range straddles a band boundary\n");
		return -EINVAL;
	}

	c = calloc(1, sizeof(*c));
	if (c == NULL) {
		return -ENOMEM;
	}
	c->t = t;
	tier_async_op_begin(t);	/* defer any bdev_tier_delete until this copy drains */
	c->src_band = sb;
	c->dst_band = db;
	/* Pin both descs — a hot-remove drain landing mid-copy defers the close to
	 * tier_copy_finish's unpin instead of closing under our I/O. */
	tier_band_desc_pin(sb);
	tier_band_desc_pin(db);
	c->num_blocks = num_blocks;
	c->blocklen = t->blocklen;
	c->src_phys = sb->phys_offset + src_off;
	c->dst_phys = db->phys_offset + dst_off;
	c->verify = verify;
	c->cb_fn = cb_fn;
	c->cb_arg = cb_arg;
	c->buf = spdk_dma_malloc(num_blocks * (uint64_t)t->blocklen, t->blocklen, NULL);
	c->src_ch = spdk_bdev_get_io_channel(sb->desc);
	c->dst_ch = spdk_bdev_get_io_channel(db->desc);
	if (c->buf == NULL || c->src_ch == NULL || c->dst_ch == NULL) {
		tier_copy_finish(c, -ENOMEM);
		return 0;
	}
	tier_copy_read(c);
	return 0;
}

/* --------------------------------------------------------------------------
 * md-mirror resync — rebuild a replacement md leg from the healthy one.
 *
 * The target band is typically a replacement disk assembled DEGRADED into an md
 * slot. The copy runs under a QUIESCE of the composite md range: unlike the
 * relocate path, the md region is IDENTITY-mapped (no L2P swap), so held writes
 * replay to the same LBA — and they replay AFTER the target is activated, reaching
 * both legs. The direct base-bdev copy below is not held by that quiesce.
 * Stall bound: one full md-region copy (size the md region accordingly).
 * -------------------------------------------------------------------------- */

struct tier_md_resync_ctx {
	struct vbdev_tier	*t;
	struct tier_band	*src;
	struct tier_band	*dst;
	struct spdk_io_channel	*src_ch;
	struct spdk_io_channel	*dst_ch;
	void			*buf;
	uint64_t		chunk_blocks;
	uint64_t		off;		/* md-region blocks copied so far */
	uint64_t		io_blocks;	/* size of the in-flight chunk */
	int			rc;
	bool			quiesced;
	struct spdk_bdev_io_wait_entry	io_wait;
	void			(*cb)(void *cb_arg, int rc);
	void			*cb_arg;
};

static void tier_md_resync_next(void *arg);
static void tier_md_resync_write(void *arg);

/* The healthy source leg must stay ACTIVE; the target is DEGRADED by design and is
 * activated at the end, so only its desc matters. The desc pins keep both open under
 * the engine, so this is the early abort when a leg is hot-removed mid-resync. */
static inline bool
tier_md_resync_legs_alive(const struct tier_md_resync_ctx *c)
{
	return c->src->desc != NULL && tier_band_state(c->src) == TIER_BAND_ACTIVE &&
	       c->dst->desc != NULL && !c->dst->removed;
}

static void
tier_md_resync_unquiesced(void *cb_arg, int status)
{
	struct tier_md_resync_ctx *c = cb_arg;
	struct vbdev_tier *t = c->t;

	(void)status;	/* best-effort; the resync outcome is c->rc */
	if (c->src_ch) {
		spdk_put_io_channel(c->src_ch);
	}
	if (c->dst_ch) {
		spdk_put_io_channel(c->dst_ch);
	}
	/* Release the desc pins AFTER the channels (a deferred close may run). */
	tier_band_desc_unpin(c->src);
	tier_band_desc_unpin(c->dst);
	if (c->buf) {
		spdk_dma_free(c->buf);
	}
	t->md_resyncing = false;
	c->cb(c->cb_arg, c->rc);
	free(c);
	/* Release the composite async ref LAST — it may run a deferred bdev_tier_delete,
	 * so do not touch `t` afterward. */
	tier_async_op_end(t);
}

static void
tier_md_resync_finish(struct tier_md_resync_ctx *c, int rc)
{
	c->rc = rc;
	if (c->quiesced) {
		if (spdk_bdev_unquiesce_range(&c->t->bdev, &tier_if, 0, c->t->md_num_blocks,
					      tier_md_resync_unquiesced, c) == 0) {
			return;
		}
		SPDK_ERRLOG("tier '%s': md resync unquiesce dispatch failed\n", c->t->bdev.name);
	}
	tier_md_resync_unquiesced(c, 0);
}

/* The outcome of submitting a step to a mirror. */
static void
tier_md_resync_submitted(struct tier_md_resync_ctx *c, int rc, struct tier_band *band,
			 struct spdk_io_channel *ch, spdk_bdev_io_wait_cb step)
{
	if (rc == -ENOMEM) {
		rc = tier_step_wait(&c->io_wait, band, ch, step, c);
	}
	if (rc != 0) {
		tier_md_resync_finish(c, rc);
	}
}

static void
tier_md_resync_persisted(void *cb_arg, int rc)
{
	struct tier_md_resync_ctx *c = cb_arg;

	/* Not durable is not undone: the record may be on a disk, where a restart finds it, and
	 * the leg must then have had every write. It is in sync and gets them all. The CSI
	 * retries for the record alone. */
	if (tier_band_state(c->dst) != TIER_BAND_ACTIVE) {
		rc = -ENODEV;	/* unplugged meanwhile */
	}
	tier_md_resync_finish(c, rc);
}

/* Open the resynced leg's base channel on every EXISTING tier io_channel: they were
 * created before this band was assembled, so base_ch[id] is NULL there and
 * activating without this would fail every md write leg to it. A per-reactor open
 * failure is PROPAGATED — never activate a leg only some reactors can reach. */
static void
tier_md_resync_ch_open_iter(struct spdk_io_channel_iter *i)
{
	struct tier_md_resync_ctx *c = spdk_io_channel_iter_get_ctx(i);
	struct spdk_io_channel *_ch = spdk_io_channel_iter_get_channel(i);
	struct tier_io_channel *tch = spdk_io_channel_get_ctx(_ch);
	uint32_t id = c->dst->band_id;
	int rc = 0;

	if (tch->base_ch[id] == NULL && c->dst->desc != NULL) {
		tch->base_ch[id] = spdk_bdev_get_io_channel(c->dst->desc);
		if (tch->base_ch[id] == NULL) {
			rc = -ENOMEM;
		}
	}
	spdk_for_each_channel_continue(i, rc);
}

static void
tier_md_resync_ch_open_done(struct spdk_io_channel_iter *i, int status)
{
	struct tier_md_resync_ctx *c = spdk_io_channel_iter_get_ctx(i);
	struct vbdev_tier *t = c->t;

	if (status == 0 && c->dst->removed) {
		status = -ENODEV;
	}
	if (status != 0) {
		__atomic_store_n(&t->md_joining, UINT32_MAX, __ATOMIC_RELEASE);
		tier_md_resync_finish(c, status);
		return;
	}
	/* Copy durable + channels reachable: activate the leg, persist, unquiesce. No metadata
	 * write is under way, so nothing can degrade a mirror here but an unplug, on this
	 * thread. */
	tier_band_set_state(c->dst, TIER_BAND_ACTIVE);
	__atomic_store_n(&t->md_joining, UINT32_MAX, __ATOMIC_RELEASE);
	__atomic_store_n(&t->md_down_durable, false, __ATOMIC_RELEASE);
	__atomic_store_n(&t->md_down, tier_band_state(c->src) == TIER_BAND_ACTIVE ? UINT32_MAX :
			 c->src->band_id, __ATOMIC_RELEASE);
	status = tier_sb_write_all(t, tier_md_resync_persisted, c);
	if (status != 0) {
		tier_md_resync_persisted(c, status);
	}
}

static void
tier_md_resync_flush_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_md_resync_ctx *c = cb_arg;

	if (bdev_io != NULL) {	/* NULL on the no-FLUSH-support short-circuit */
		spdk_bdev_free_io(bdev_io);
	}
	if (!success) {
		tier_md_resync_finish(c, -EIO);
		return;
	}
	if (c->dst->removed) {
		/* Its channels are drained, or about to be: opened again, they would keep the
		 * unplugged bdev from going. */
		tier_md_resync_finish(c, -ENODEV);
		return;
	}
	__atomic_store_n(&c->t->md_joining, c->dst->band_id, __ATOMIC_RELEASE);
	spdk_for_each_channel(c->t, tier_md_resync_ch_open_iter, c,
			      tier_md_resync_ch_open_done);
}

static void
tier_md_resync_write_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_md_resync_ctx *c = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_md_resync_finish(c, -EIO);
		return;
	}
	c->off += c->io_blocks;
	tier_md_resync_next(c);
}

static void
tier_md_resync_read_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_md_resync_ctx *c = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_md_resync_finish(c, -EIO);
		return;
	}
	tier_md_resync_write(c);
}

static void
tier_md_resync_write(void *arg)
{
	struct tier_md_resync_ctx *c = arg;
	int rc;

	if (!tier_md_resync_legs_alive(c)) {
		tier_md_resync_finish(c, -ENODEV);	/* leg hot-removed mid-resync */
		return;
	}
	rc = spdk_bdev_write_blocks(c->dst->desc, c->dst_ch, c->buf,
				    c->t->sb_blocks + c->off, c->io_blocks,
				    tier_md_resync_write_done, c);
	tier_md_resync_submitted(c, rc, c->dst, c->dst_ch, tier_md_resync_write);
}

/* Read the next chunk, or flush the copy when there is none left. */
static void
tier_md_resync_next(void *arg)
{
	struct tier_md_resync_ctx *c = arg;
	int rc;

	if (!tier_md_resync_legs_alive(c)) {
		tier_md_resync_finish(c, -ENODEV);	/* leg hot-removed mid-resync */
		return;
	}
	if (c->off >= c->t->md_num_blocks) {
		/* Bases without FLUSH support short-circuit to the callback. */
		rc = tier_flush_or_durable(c->dst->desc, c->dst_ch, c->t->sb_blocks,
					   c->t->md_num_blocks, tier_md_resync_flush_done, c);
		if (rc != 0) {
			tier_md_resync_submitted(c, rc, c->dst, c->dst_ch, tier_md_resync_next);
		}
		return;
	}
	c->io_blocks = spdk_min(c->chunk_blocks, c->t->md_num_blocks - c->off);
	rc = spdk_bdev_read_blocks(c->src->desc, c->src_ch, c->buf,
				   c->t->sb_blocks + c->off, c->io_blocks,
				   tier_md_resync_read_done, c);
	tier_md_resync_submitted(c, rc, c->src, c->src_ch, tier_md_resync_next);
}

static void
tier_md_resync_quiesced(void *cb_arg, int status)
{
	struct tier_md_resync_ctx *c = cb_arg;

	if (status != 0) {
		tier_md_resync_finish(c, status);
		return;
	}
	c->quiesced = true;
	tier_md_resync_next(c);
}

int
vbdev_tier_resync_md(struct vbdev_tier *t, uint32_t target_band_id,
		     void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	struct tier_md_resync_ctx *c;
	struct tier_band *dst = vbdev_tier_band_by_id(t, target_band_id);
	struct tier_band *src;
	uint64_t chunk_blocks;
	int rc;

	if (!t->registered || t->md_num_blocks == 0) {
		return -EINVAL;
	}
	if (dst == NULL || dst->desc == NULL) {
		return -ENODEV;
	}
	if (target_band_id != t->md_mirror_a && target_band_id != t->md_mirror_b) {
		return -EINVAL;	/* only md legs carry the mirrored region */
	}
	if (t->md_resyncing) {
		return -EBUSY;
	}
	if (tier_band_state(dst) == TIER_BAND_ACTIVE) {
		/* In sync already; its superblock may not say so yet. */
		return tier_sb_write_all(t, cb, cb_arg);
	}
	src = tier_md_other_leg(t, dst);
	if (src == NULL || tier_band_state(src) != TIER_BAND_ACTIVE || src->desc == NULL) {
		return -EIO;	/* no healthy leg to copy from */
	}

	c = calloc(1, sizeof(*c));
	if (c == NULL) {
		return -ENOMEM;
	}
	chunk_blocks = spdk_max(1, (1024u * 1024u) / t->blocklen);	/* 1 MiB chunks */
	c->t = t;
	t->md_resyncing = true;
	tier_async_op_begin(t);	/* defer any bdev_tier_delete until this resync drains */
	c->src = src;
	c->dst = dst;
	/* Pin both descs — a hot-remove drain landing mid-resync defers the close to
	 * the engine's terminal unpin instead of closing under our I/O. */
	tier_band_desc_pin(src);
	tier_band_desc_pin(dst);
	c->chunk_blocks = chunk_blocks;
	c->cb = cb;
	c->cb_arg = cb_arg;
	c->buf = spdk_dma_malloc(chunk_blocks * (uint64_t)t->blocklen, t->blocklen, NULL);
	c->src_ch = spdk_bdev_get_io_channel(src->desc);
	c->dst_ch = spdk_bdev_get_io_channel(dst->desc);
	if (c->buf == NULL || c->src_ch == NULL || c->dst_ch == NULL) {
		tier_md_resync_finish(c, -ENOMEM);
		return 0;
	}
	rc = spdk_bdev_quiesce_range(&t->bdev, &tier_if, 0, t->md_num_blocks,
				     tier_md_resync_quiesced, c);
	if (rc != 0) {
		tier_md_resync_finish(c, rc);
	}
	return 0;
}

/* --------------------------------------------------------------------------
 * module init / finish
 * -------------------------------------------------------------------------- */

/* Per-process boot id, minted once at module init. The CSI compares it across polls
 * to detect a target restart, which invalidates ALL volatile state (standing pauses,
 * in-flight relocations, cbt epochs). Exposed by evariops_get_capabilities. */
char g_tier_boot_id[SPDK_UUID_STRING_LEN];

static int
vbdev_tier_init(void)
{
	struct spdk_uuid u;

	spdk_uuid_generate(&u);
	spdk_uuid_fmt_lower(g_tier_boot_id, sizeof(g_tier_boot_id), &u);
	return 0;
}

static void
vbdev_tier_finish(void)
{
}

static int
vbdev_tier_get_ctx_size(void)
{
	return sizeof(struct tier_bdev_io);
}

static int
vbdev_tier_config_json(struct spdk_json_write_ctx *w)
{
	/* CSI replays create/add_band from CRD; nothing to emit. */
	return 0;
}

SPDK_LOG_REGISTER_COMPONENT(vbdev_tier)
