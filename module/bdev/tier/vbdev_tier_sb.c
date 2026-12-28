/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops. All rights reserved.
 *
 *   bdev_tier on-disk superblock. One copy per band, in the reserved region
 *   [0, sb_blocks) of each base bdev. Each copy self-describes the whole
 *   composite, so any present band can drive assembly + wwn validation.
 *   See vbdev_tier.h for the A/B slot layout and the highest-seq-wins rule.
 */

#include "vbdev_tier.h"

#include "spdk/env.h"
#include "spdk/crc32.h"
#include "spdk/string.h"
#include "spdk/log.h"
#include "spdk/util.h"

/* ---- serialize / validate -------------------------------------------------- */

void
tier_sb_serialize(struct vbdev_tier *t, struct tier_band *self, uint64_t seq,
		  uint64_t created_epoch_sec, struct tier_superblock *sb)
{
	uint32_t md_down = __atomic_load_n(&t->md_down, __ATOMIC_ACQUIRE);
	struct tier_band *b;
	uint32_t i = 0;

	memset(sb, 0, sizeof(*sb));
	sb->magic = TIER_SB_MAGIC;
	sb->version = TIER_SB_VERSION;
	sb->seq = seq;		/* generation reserved at write_all entry (t->seq already bumped) */
	sb->created_epoch_sec = created_epoch_sec;
	memcpy(sb->generation_uuid, t->gen_uuid, sizeof(sb->generation_uuid));
	snprintf(sb->composite_name, sizeof(sb->composite_name), "%s", t->bdev.name);
	sb->md_num_blocks = t->md_num_blocks;
	sb->md_mirror_a = t->md_mirror_a;
	sb->md_mirror_b = t->md_mirror_b;
	sb->num_bands = t->num_bands;
	sb->this_band_id = self ? self->band_id : UINT32_MAX;
	sb->blocklen = t->blocklen;
	sb->cluster_blocks = t->cluster_blocks;

	TAILQ_FOREACH(b, &t->bands, link) {
		if (i >= TIER_MAX_BANDS) {
			break;
		}
		sb->bands[i].band_id = b->band_id;
		sb->bands[i].tier = b->tier;
		sb->bands[i].state = tier_band_state(b);
		if (b->band_id == t->md_mirror_a || b->band_id == t->md_mirror_b) {
			sb->bands[i].state = b->band_id == md_down ? TIER_BAND_DEGRADED :
					     TIER_BAND_ACTIVE;
		}
		sb->bands[i].lba_start = b->lba_start;
		sb->bands[i].num_blocks = b->num_blocks;
		snprintf(sb->bands[i].wwn, sizeof(sb->bands[i].wwn), "%s", b->wwn);
		snprintf(sb->bands[i].serial, sizeof(sb->bands[i].serial), "%s", b->serial);
		memcpy(sb->bands[i].part_uuid, b->part_uuid, sizeof(sb->bands[i].part_uuid));
		sb->bands[i].part_start_lba = b->part_start_lba;
		sb->bands[i].part_size_blocks = b->part_size_blocks;
		i++;
	}

	sb->crc = 0;
	sb->crc = spdk_crc32c_update(sb, sizeof(*sb), ~0u);
}

bool
tier_sb_valid(const struct tier_superblock *sb)
{
	struct tier_superblock tmp;
	uint32_t crc;

	/* The format is little-endian only. A byte-swapped magic means the SB was
	 * written by a big-endian host — refuse loudly instead of failing the CRC
	 * silently. */
	if (sb->magic == __builtin_bswap64(TIER_SB_MAGIC)) {
		SPDK_ERRLOG("tier sb: byte-swapped magic (big-endian writer?) — refusing\n");
		return false;
	}
	if (sb->magic != TIER_SB_MAGIC || sb->version != TIER_SB_VERSION) {
		return false;
	}
	tmp = *sb;
	tmp.crc = 0;
	crc = spdk_crc32c_update(&tmp, sizeof(tmp), ~0u);
	return crc == sb->crc;
}

/* Pick the best (valid, highest-seq) of the two slots in a reserve buffer. */
const struct tier_superblock *
tier_sb_select(const void *reserve_buf, size_t reserve_len)
{
	const struct tier_superblock *a, *b;
	bool a_ok, b_ok;

	if (reserve_buf == NULL || reserve_len < TIER_SB_RESERVE_BYTES) {
		return NULL;
	}
	a = (const struct tier_superblock *)reserve_buf;
	b = (const struct tier_superblock *)((const uint8_t *)reserve_buf + TIER_SB_SLOT_BYTES);
	a_ok = tier_sb_valid(a);
	b_ok = tier_sb_valid(b);
	if (a_ok && b_ok) {
		return (b->seq > a->seq) ? b : a;
	}
	if (a_ok) {
		return a;
	}
	if (b_ok) {
		return b;
	}
	return NULL;
}

/* ---- async write to all bands ----------------------------------------------
 * Serialized: one fan-out in flight per composite; requests arriving meanwhile
 * queue their callback on t->sb_pending_cbs and coalesce into ONE follow-up
 * fan-out of the latest in-memory state. The generation is RESERVED (t->seq++)
 * at fan-out start, so a partially-failed fan-out can never share a seq with a
 * later, different table. Only ACTIVE bands are written, and each copy is
 * FLUSHed: a "committed" seq sitting in a volatile write cache is not a commit.
 *
 * Two durable copies commit a generation (one, on a composite of one ACTIVE band):
 * the highest seq wins at reassembly wherever it lies, and a copy survives the loss
 * of any one disk, which is all the mirrored metadata survives too. To ask for every
 * copy would let one sick disk refuse every retirement and every resync. */

struct tier_sb_write_ctx {
	struct vbdev_tier	*t;
	int			remaining;
	int			status;		/* why a copy is missing, 0 if none is */
	uint32_t		targets;	/* ACTIVE bands */
	uint32_t		durable;	/* copies written and flushed */
	uint32_t		md_down;	/* the mirror they all call degraded */
	TAILQ_HEAD(, tier_sb_pending_cb) cbs;	/* callbacks served by THIS fan-out */
};

struct tier_sb_band_write {
	struct tier_sb_write_ctx *parent;
	struct spdk_bdev_desc	*desc;
	struct spdk_io_channel	*ch;
	void			*buf;
	uint64_t		slot_off_blocks;	/* this generation's slot */
	uint32_t		slot_blocks;
	uint32_t		band_id;
	struct spdk_bdev_io_wait_entry io_wait;
};

static void tier_sb_write_start(struct vbdev_tier *t);

static void
tier_sb_fanout_complete(struct tier_sb_write_ctx *ctx)
{
	struct vbdev_tier *t = ctx->t;
	struct tier_sb_pending_cb *p;
	int status = 0;

	if (ctx->durable == 0 || ctx->durable < spdk_min(2u, ctx->targets)) {
		status = ctx->status != 0 ? ctx->status : -EIO;
		SPDK_ERRLOG("tier '%s': superblock persist left %u durable copies over %u "
			    "ACTIVE bands: not durable\n", t->bdev.name, ctx->durable,
			    ctx->targets);
	} else if (ctx->md_down != UINT32_MAX &&
		   ctx->md_down == __atomic_load_n(&t->md_down, __ATOMIC_ACQUIRE)) {
		/* A mirror brought back since has a generation of its own coming, and none
		 * can be degraded again before it. */
		__atomic_store_n(&t->md_down_durable, true, __ATOMIC_RELEASE);
	}

	/* Run the callbacks queued behind this fan-out. A callback may request a
	 * teardown (bdev_tier_delete) — that is DEFERRED, never run synchronously
	 * here, so `t` is guaranteed to survive this loop. */
	while ((p = TAILQ_FIRST(&ctx->cbs)) != NULL) {
		TAILQ_REMOVE(&ctx->cbs, p, link);
		p->cb(p->cb_arg, status);
		free(p);
	}
	free(ctx);
	t->sb_write_inflight = false;

	/* Honor teardown deferred behind this fan-out (a pending delete, or a
	 * hot-removed band's drain+close). If a deferred delete consumed the
	 * composite, `t` is gone/unregistering — do not touch it. */
	if (vbdev_tier_sb_fanout_idle(t)) {
		return;
	}
	if (t->sb_write_queued) {
		t->sb_write_queued = false;
		tier_sb_write_start(t);
	}
}

static void
tier_sb_band_io_done(struct tier_sb_band_write *bw, int rc)
{
	struct tier_sb_write_ctx *ctx = bw->parent;

	if (rc == 0) {
		ctx->durable++;
	} else {
		SPDK_ERRLOG("tier '%s': superblock copy on band %u failed: %s\n",
			    ctx->t->bdev.name, bw->band_id, spdk_strerror(-rc));
		ctx->status = rc;
	}

	spdk_put_io_channel(bw->ch);
	spdk_dma_free(bw->buf);
	free(bw);
	if (--ctx->remaining == 0) {
		tier_sb_fanout_complete(ctx);
	}
}

static void
tier_sb_flush_band_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	spdk_bdev_free_io(bdev_io);
	tier_sb_band_io_done(cb_arg, success ? 0 : -EIO);
}

/* Submit again when there is a bdev_io: the layer being short of them says nothing of the
 * disk. */
static int
tier_sb_wait_for_bdev_io(struct tier_sb_band_write *bw, spdk_bdev_io_wait_cb fn)
{
	bw->io_wait.bdev = spdk_bdev_desc_get_bdev(bw->desc);
	bw->io_wait.cb_fn = fn;
	bw->io_wait.cb_arg = bw;
	return spdk_bdev_queue_io_wait(bw->io_wait.bdev, bw->ch, &bw->io_wait);
}

static void
tier_sb_flush_band(void *arg)
{
	struct tier_sb_band_write *bw = arg;
	int rc;

	rc = spdk_bdev_flush_blocks(bw->desc, bw->ch, bw->slot_off_blocks, bw->slot_blocks,
				    tier_sb_flush_band_done, bw);
	if (rc == -ENOMEM) {
		rc = tier_sb_wait_for_bdev_io(bw, tier_sb_flush_band);
	}
	if (rc != 0) {
		tier_sb_band_io_done(bw, rc);
	}
}

static void
tier_sb_write_band_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_sb_band_write *bw = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		tier_sb_band_io_done(bw, -EIO);
		return;
	}
	/* Flush before calling this copy durable. A base bdev without FLUSH support
	 * has no volatile cache to drain, so treat the completed write as durable
	 * instead of failing the whole persist. */
	if (!spdk_bdev_io_type_supported(spdk_bdev_desc_get_bdev(bw->desc),
					 SPDK_BDEV_IO_TYPE_FLUSH)) {
		tier_sb_band_io_done(bw, 0);
		return;
	}
	tier_sb_flush_band(bw);
}

static void
tier_sb_write_band(void *arg)
{
	struct tier_sb_band_write *bw = arg;
	int rc;

	rc = spdk_bdev_write_blocks(bw->desc, bw->ch, bw->buf, bw->slot_off_blocks, bw->slot_blocks,
				    tier_sb_write_band_done, bw);
	if (rc == -ENOMEM) {
		rc = tier_sb_wait_for_bdev_io(bw, tier_sb_write_band);
	}
	if (rc != 0) {
		tier_sb_band_io_done(bw, rc);
	}
}

static void
tier_sb_write_start(struct vbdev_tier *t)
{
	struct tier_sb_write_ctx *ctx;
	struct tier_band *b;
	size_t bufsz = TIER_SB_SLOT_BYTES;	/* one slot per generation */
	uint32_t slot_blocks = TIER_SB_SLOT_BYTES / t->blocklen;
	uint64_t target_seq, slot_off_blocks, now_sec;

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		struct tier_sb_pending_cb *p;

		t->sb_write_inflight = false;
		while ((p = TAILQ_FIRST(&t->sb_pending_cbs)) != NULL) {
			TAILQ_REMOVE(&t->sb_pending_cbs, p, link);
			p->cb(p->cb_arg, -ENOMEM);
			free(p);
		}
		/* This IS a fan-out termination: a deferred delete, or a hot-removed
		 * band's close_pending, is waiting on vbdev_tier_sb_fanout_idle, and
		 * returning without it would strand the composite (and its claimed
		 * base descs) forever. Do not touch `t` if the teardown consumed it. */
		vbdev_tier_sb_fanout_idle(t);
		return;
	}
	t->sb_write_inflight = true;
	ctx->t = t;
	ctx->status = 0;
	TAILQ_INIT(&ctx->cbs);
	/* Take ownership of the queued callbacks (no TAILQ_CONCAT on glibc/SPDK). */
	{
		struct tier_sb_pending_cb *p;

		while ((p = TAILQ_FIRST(&t->sb_pending_cbs)) != NULL) {
			TAILQ_REMOVE(&t->sb_pending_cbs, p, link);
			TAILQ_INSERT_TAIL(&ctx->cbs, p, link);
		}
	}
	ctx->remaining = 1;	/* hold a ref while we launch, released at the end */

	/* Reserve the generation up front (see the block comment above). */
	t->seq++;
	target_seq = t->seq;
	/* Generation N lands in slot N%2 — a torn write only hurts one slot. */
	slot_off_blocks = (uint64_t)tier_sb_slot_for_seq(target_seq) * slot_blocks;
	now_sec = (uint64_t)time(NULL);
	/* Before the table is serialized: a mirror degraded meanwhile may miss some copies. */
	ctx->md_down = __atomic_load_n(&t->md_down, __ATOMIC_ACQUIRE);

	TAILQ_FOREACH(b, &t->bands, link) {
		struct tier_sb_band_write *bw;

		/* ACTIVE bands only. */
		if (tier_band_state(b) != TIER_BAND_ACTIVE || b->desc == NULL) {
			continue;
		}
		ctx->targets++;
		bw = calloc(1, sizeof(*bw));
		if (bw == NULL) {
			ctx->status = -ENOMEM;
			continue;
		}
		bw->parent = ctx;
		bw->desc = b->desc;
		bw->band_id = b->band_id;
		bw->slot_off_blocks = slot_off_blocks;
		bw->slot_blocks = slot_blocks;
		bw->buf = spdk_dma_zmalloc(bufsz, t->blocklen, NULL);
		if (bw->buf == NULL) {
			ctx->status = -ENOMEM;
			free(bw);
			continue;
		}
		tier_sb_serialize(t, b, target_seq, now_sec, (struct tier_superblock *)bw->buf);
		bw->ch = spdk_bdev_get_io_channel(b->desc);
		if (bw->ch == NULL) {
			ctx->status = -ENOMEM;
			spdk_dma_free(bw->buf);
			free(bw);
			continue;
		}
		ctx->remaining++;
		tier_sb_write_band(bw);
	}

	/* Zero copies written must NOT complete rc == 0: callers read rc == 0 as "the
	 * state is on disk". With every band skipped (all DEGRADED/RETIRED/desc-less),
	 * a retire acked as durable would silently resurrect after a reboot from the
	 * old highest-seq superblocks. */
	if (ctx->targets == 0) {
		ctx->status = -ENODEV;
	}

	/* Release the holding ref; if no band write was launched, complete now. */
	if (--ctx->remaining == 0) {
		tier_sb_fanout_complete(ctx);
	}
}

int
tier_sb_write_all(struct vbdev_tier *t, void (*cb)(void *cb_arg, int rc), void *cb_arg)
{
	if (t->sb_blocks == 0 || t->blocklen == 0 ||
	    TIER_SB_SLOT_BYTES % t->blocklen != 0 ||
	    sizeof(struct tier_superblock) > TIER_SB_SLOT_BYTES) {
		return -EINVAL;
	}
	if (cb != NULL) {
		struct tier_sb_pending_cb *p = calloc(1, sizeof(*p));

		if (p == NULL) {
			return -ENOMEM;
		}
		p->cb = cb;
		p->cb_arg = cb_arg;
		TAILQ_INSERT_TAIL(&t->sb_pending_cbs, p, link);
	}
	if (t->sb_write_inflight) {
		/* Coalesce — one follow-up fan-out will persist the latest state. */
		t->sb_write_queued = true;
		return 0;
	}
	tier_sb_write_start(t);
	return 0;
}

/* ---- async read from one base bdev desc ------------------------------------ */

struct tier_sb_read_ctx {
	struct spdk_bdev_desc	*desc;
	struct spdk_io_channel	*ch;
	void			*buf;
	uint32_t		sb_blocks;
	uint32_t		blocklen;
	struct spdk_bdev_io_wait_entry	io_wait;
	void			(*cb)(void *cb_arg, const struct tier_superblock *sb, int rc);
	void			*cb_arg;
};

static void
tier_sb_read_finish(struct tier_sb_read_ctx *ctx, const struct tier_superblock *sb, int rc)
{
	ctx->cb(ctx->cb_arg, sb, rc);
	spdk_put_io_channel(ctx->ch);
	spdk_dma_free(ctx->buf);
	free(ctx);
}

static void
tier_sb_read_done(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct tier_sb_read_ctx *rc_ctx = cb_arg;
	const struct tier_superblock *sb = NULL;
	int rc = 0;

	spdk_bdev_free_io(bdev_io);

	if (!success) {
		rc = -EIO;
	} else {
		/* Both slots were read — take the valid one with the highest seq. */
		sb = tier_sb_select(rc_ctx->buf, (size_t)rc_ctx->sb_blocks * rc_ctx->blocklen);
		if (sb == NULL) {
			rc = -EILSEQ;	/* no / invalid superblock on this disk */
		}
	}

	tier_sb_read_finish(rc_ctx, sb, rc);
}

static int
tier_sb_read_submit(struct tier_sb_read_ctx *ctx, spdk_bdev_io_wait_cb again)
{
	int rc;

	rc = spdk_bdev_read_blocks(ctx->desc, ctx->ch, ctx->buf, 0, ctx->sb_blocks,
				   tier_sb_read_done, ctx);
	if (rc == -ENOMEM) {
		/* the layer being short of bdev_ios says nothing of the disk */
		ctx->io_wait.bdev = spdk_bdev_desc_get_bdev(ctx->desc);
		ctx->io_wait.cb_fn = again;
		ctx->io_wait.cb_arg = ctx;
		rc = spdk_bdev_queue_io_wait(ctx->io_wait.bdev, ctx->ch, &ctx->io_wait);
	}
	return rc;
}

static void
tier_sb_read_again(void *arg)
{
	int rc = tier_sb_read_submit(arg, tier_sb_read_again);

	if (rc != 0) {
		tier_sb_read_finish(arg, NULL, rc);
	}
}

int
tier_sb_read_desc(struct spdk_bdev_desc *desc, uint32_t blocklen,
		  void (*cb)(void *cb_arg, const struct tier_superblock *sb, int rc), void *cb_arg)
{
	struct tier_sb_read_ctx *ctx;
	uint32_t sb_blocks = spdk_divide_round_up(TIER_SB_RESERVE_BYTES, blocklen);
	size_t bufsz = (size_t)sb_blocks * blocklen;
	int rc;

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		return -ENOMEM;
	}
	ctx->desc = desc;
	ctx->sb_blocks = sb_blocks;
	ctx->blocklen = blocklen;
	ctx->cb = cb;
	ctx->cb_arg = cb_arg;
	ctx->buf = spdk_dma_zmalloc(bufsz, blocklen, NULL);
	if (ctx->buf == NULL) {
		free(ctx);
		return -ENOMEM;
	}
	ctx->ch = spdk_bdev_get_io_channel(desc);
	if (ctx->ch == NULL) {
		spdk_dma_free(ctx->buf);
		free(ctx);
		return -ENOMEM;
	}
	rc = tier_sb_read_submit(ctx, tier_sb_read_again);
	if (rc != 0) {
		spdk_put_io_channel(ctx->ch);
		spdk_dma_free(ctx->buf);
		free(ctx);
	}
	return rc;
}
