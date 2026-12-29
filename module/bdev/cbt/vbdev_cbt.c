/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/*
 * SPDK CBT (Change Block Tracking) vbdev module.
 *
 * A passthrough bdev that records in an in-RAM bitmap which chunks were
 * written, so a backend returning from an outage re-copies only the delta
 * instead of the whole surface.
 *
 * The bitmap only shrinks on an explicit bdev_cbt_reset, refused while any
 * epoch is active: nothing inside the target can know that every distributed
 * backend is in sync, and a wrong clear silently destroys the delta.
 */

#include "spdk/stdinc.h"

#include "vbdev_cbt_internal.h"
#include "vbdev_cbt_query.h"	/* raid-facing epoch facts */
/* The rebuild outcome registry lives in the raid module; the same process hosts
 * both and the link uses --whole-archive, so the cross-module symbol resolves. */
#include "../raid/bdev_raid_outcomes.h"
#include "spdk/rpc.h"
#include "spdk/env.h"
#include "spdk/endian.h"
#include "spdk/string.h"
#include "spdk/thread.h"
#include "spdk/util.h"
#include "spdk/bdev_module.h"
#include "spdk/log.h"
#include "spdk/uuid.h"

/* ================================================================== */
/* Forward declarations                                               */
/* ================================================================== */

static int  vbdev_cbt_init(void);
static void vbdev_cbt_finish(void);
static int  vbdev_cbt_get_ctx_size(void);
static void vbdev_cbt_examine(struct spdk_bdev *bdev);
static int  vbdev_cbt_config_json(struct spdk_json_write_ctx *w);

/* ================================================================== */
/* Module registration                                                */
/* ================================================================== */

static struct spdk_bdev_module cbt_if = {
	.name           = "cbt",
	.module_init    = vbdev_cbt_init,
	.get_ctx_size   = vbdev_cbt_get_ctx_size,
	.examine_config = vbdev_cbt_examine,
	.module_fini    = vbdev_cbt_finish,
	.config_json    = vbdev_cbt_config_json,
};

SPDK_BDEV_MODULE_REGISTER(cbt, &cbt_if)

/* ================================================================== */
/* Internal structures                                                */
/* ================================================================== */

/* Deferred-create entry: remembered until the base bdev appears. */
struct cbt_bdev_name {
	char                        *vbdev_name;
	char                        *bdev_name;
	uint32_t                     chunk_size_kb;
	TAILQ_ENTRY(cbt_bdev_name)  link;
};
static TAILQ_HEAD(, cbt_bdev_name) g_bdev_names =
	TAILQ_HEAD_INITIALIZER(g_bdev_names);

static TAILQ_HEAD(, vbdev_cbt) g_cbt_nodes =
	TAILQ_HEAD_INITIALIZER(g_cbt_nodes);

/* The freezes of this process, whatever the epoch, and the moments a cbt forgot writes: the raid
 * module orders the freezes against the attachment of its members, and a cbt what it forgot
 * against their departure. A clock would not tell two of them apart. App thread only. */
static uint64_t g_freeze_seq;

/* Per-IO context (embedded in spdk_bdev_io->driver_ctx). */
struct cbt_bdev_io {
	struct spdk_io_channel         *ch;
	struct spdk_bdev_io_wait_entry  bdev_io_wait;
};

/* ================================================================== */
/* Helpers                                                            */
/* ================================================================== */

/* A bitmap has one bit per chunk, in 64-bit words: bit i is bit i % 64 of word i / 64. The live
 * one is shared with the I/O threads, which only ever add bits; the app thread takes them out
 * a word at a time with an atomic exchange, never with a copy then a clear, between which a
 * bit would be lost. Nearly every word of a large volume is zero, and an exchange costs a
 * locked operation: a zero word is only read. */

static uint64_t
cbt_bits(const struct vbdev_cbt *cbt, uint64_t num_blocks)
{
	return SPDK_CEIL_DIV(num_blocks, cbt->chunk_size_blocks);
}

/* Moves the bits of src to dst, which keeps its own. */
static void
cbt_bitmap_take(uint64_t *dst, uint64_t *src, uint64_t words)
{
	for (uint64_t i = 0; i < words; i++) {
		if (__atomic_load_n(&src[i], __ATOMIC_RELAXED) != 0) {
			dst[i] |= __atomic_exchange_n(&src[i], 0, __ATOMIC_ACQ_REL);
		}
	}
}

/* Copies the live bitmap, which the I/O threads mark meanwhile. */
static void
cbt_bitmap_copy(uint64_t *dst, const uint64_t *src, uint64_t words)
{
	for (uint64_t i = 0; i < words; i++) {
		dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
	}
}

/* Adds the bits of src to dst; returns how many src had. */
static uint64_t
cbt_bitmap_merge(uint64_t *dst, const uint64_t *src, uint64_t words)
{
	uint64_t count = 0;

	for (uint64_t i = 0; i < words; i++) {
		uint64_t word = __atomic_load_n(&src[i], __ATOMIC_RELAXED);

		if (word != 0) {
			__atomic_fetch_or(&dst[i], word, __ATOMIC_ACQ_REL);
			count += (uint64_t)__builtin_popcountll(word);
		}
	}
	return count;
}

static uint64_t
cbt_bitmap_count(const uint64_t *bitmap, uint64_t words)
{
	uint64_t count = 0;

	for (uint64_t i = 0; i < words; i++) {
		count += (uint64_t)__builtin_popcountll(__atomic_load_n(&bitmap[i], __ATOMIC_RELAXED));
	}
	return count;
}

/* The first bit from `from` on that is set, or that is clear; bits if there is none. */
static uint64_t
cbt_bitmap_next(const uint64_t *bitmap, uint64_t bits, uint64_t from, bool set)
{
	uint64_t flip = set ? 0 : UINT64_MAX;
	uint64_t i = from / 64;
	uint64_t word;

	if (from >= bits) {
		return bits;
	}
	word = (bitmap[i] ^ flip) & (UINT64_MAX << (from % 64));
	while (word == 0) {
		if (++i * 64 >= bits) {
			return bits;
		}
		word = bitmap[i] ^ flip;
	}
	return spdk_min(i * 64 + (uint64_t)__builtin_ctzll(word), bits);
}

/* Counted on demand, never on the I/O path: no counter is kept. */
uint64_t
cbt_popcount_bitmap(const struct vbdev_cbt *cbt)
{
	return cbt_bitmap_count(cbt->bitmap, cbt->bitmap_words);
}

struct vbdev_cbt *
cbt_find_by_name(const char *name)
{
	struct vbdev_cbt *node;

	TAILQ_FOREACH(node, &g_cbt_nodes, link) {
		if (strcmp(spdk_bdev_get_name(&node->cbt_bdev), name) == 0) {
			return node;
		}
	}
	return NULL;
}

static struct cbt_epoch *
cbt_find_epoch(struct vbdev_cbt *cbt, const char *epoch_id)
{
	struct cbt_epoch *ep;

	TAILQ_FOREACH(ep, &cbt->epochs, link) {
		if (strcmp(ep->epoch_id, epoch_id) == 0) {
			return ep;
		}
	}
	return NULL;
}

static bool
cbt_any_epoch_open(struct vbdev_cbt *cbt)
{
	struct cbt_epoch *ep;

	TAILQ_FOREACH(ep, &cbt->epochs, link) {
		if (ep->state == CBT_EPOCH_OPEN || ep->state == CBT_EPOCH_FROZEN ||
		    ep->state == CBT_EPOCH_REBUILDING) {
			return true;
		}
	}
	return false;
}

/* Epochs share the single live bitmap: snapshot-and-clear at freeze is only
 * safe when no OTHER epoch still needs the accumulated view. */
static bool
cbt_has_other_active_epoch(struct vbdev_cbt *cbt, struct cbt_epoch *self)
{
	struct cbt_epoch *ep;

	TAILQ_FOREACH(ep, &cbt->epochs, link) {
		if (ep == self) {
			continue;
		}
		if (ep->state == CBT_EPOCH_OPEN || ep->state == CBT_EPOCH_FROZEN ||
		    ep->state == CBT_EPOCH_REBUILDING) {
			return true;
		}
	}
	return false;
}

/* OR an unconsumed frozen delta back into the live bitmap before its buffer is
 * discarded (re-freeze, close, evict): bits exchanged out at freeze exist ONLY
 * in bitmap_frozen until a rebuild COMPLETES, and freeing that buffer without
 * this merge-back loses the chunks for good. Pessimistic by design — chunks the
 * aborted rebuild did copy are re-marked and re-copied, costing bandwidth, never
 * data. The caller
 * is the app thread and every call site is guarded against a RUNNING rebuild, so
 * bitmap_frozen has no reader. */
static void
cbt_epoch_restore_unconsumed_delta(struct vbdev_cbt *cbt, struct cbt_epoch *ep)
{
	uint64_t restored;

	if (!ep->frozen_live_consumed || ep->bitmap_frozen == NULL) {
		return;
	}
	/* The live bitmap only grows: it holds the frozen one's size. */
	restored = cbt_bitmap_merge(cbt->bitmap, ep->bitmap_frozen, ep->frozen_words);
	ep->frozen_live_consumed = false;
	SPDK_NOTICELOG("CBT: epoch '%s' unconsumed delta merged back into live bitmap "
		       "(%lu chunks)\n", ep->epoch_id, (unsigned long)restored);
}

/* Moves the previous window back into the live bitmap. */
static void
cbt_take_back_prev(struct vbdev_cbt *cbt)
{
	cbt_bitmap_merge(cbt->bitmap, cbt->bitmap_prev, cbt->bitmap_words);
	memset(cbt->bitmap_prev, 0, cbt->bitmap_words * sizeof(*cbt->bitmap_prev));
	cbt->live_since = cbt->complete_since;
}

static struct cbt_departure *
cbt_find_departure(struct vbdev_cbt *cbt, const char *member_id)
{
	struct cbt_departure *dep;

	TAILQ_FOREACH(dep, &cbt->departures, link) {
		if (strcasecmp(dep->member_id, member_id) == 0) {
			break;
		}
	}
	return dep;
}

/* A member without memory for its departure is one never seen: it is rebuilt in full. */
static void
cbt_record_departure(struct vbdev_cbt *cbt, const char *member_id, uint64_t seq)
{
	struct cbt_departure *dep = cbt_find_departure(cbt, member_id);

	if (dep == NULL) {
		dep = calloc(1, sizeof(*dep));
		if (dep == NULL) {
			return;
		}
		snprintf(dep->member_id, sizeof(dep->member_id), "%s", member_id);
		TAILQ_INSERT_TAIL(&cbt->departures, dep, link);
	}
	dep->seq = seq;
}

/* ================================================================== */
/* Bitmap operations (hot path — may run on any reactor thread)       */
/* Atomic OR so concurrent IO threads cannot lose bits; chunk_shift   */
/* replaces division (chunk size is rounded up to a power of two).    */
/* ================================================================== */

/* A write marks its chunks twice, and mostly chunks marked already: a bit that is there costs
 * a read of a line every reactor can share, not a locked write that takes it from them. */
static inline void
cbt_set_bits(uint64_t *word, uint64_t mask)
{
	if ((__atomic_load_n(word, __ATOMIC_RELAXED) & mask) != mask) {
		__atomic_fetch_or(word, mask, __ATOMIC_RELAXED);
	}
}

static inline void
cbt_mark_dirty(uint64_t *marks, uint32_t chunk_shift, uint64_t offset_blocks, uint64_t num_blocks)
{
	uint64_t first, last, i, first_mask, last_mask;

	/* A zero length would wrap last. */
	if (num_blocks == 0) {
		return;
	}

	first = offset_blocks >> chunk_shift;
	last = (offset_blocks + num_blocks - 1) >> chunk_shift;
	first_mask = UINT64_MAX << (first % 64);
	last_mask = UINT64_MAX >> (63 - last % 64);

	if (first / 64 == last / 64) {
		cbt_set_bits(&marks[first / 64], first_mask & last_mask);
		return;
	}
	cbt_set_bits(&marks[first / 64], first_mask);
	for (i = first / 64 + 1; i < last / 64; i++) {
		cbt_set_bits(&marks[i], UINT64_MAX);
	}
	cbt_set_bits(&marks[last / 64], last_mask);
}

/* On the thread of the I/O's channel. */
static inline void
cbt_mark_io(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io)
{
	struct cbt_io_channel *cbt_ch = spdk_io_channel_get_ctx(ch);
	struct vbdev_cbt *cbt = SPDK_CONTAINEROF(bdev_io->bdev, struct vbdev_cbt, cbt_bdev);

	cbt_mark_dirty(cbt_ch->marks, cbt->chunk_shift, bdev_io->u.bdev.offset_blocks,
		       bdev_io->u.bdev.num_blocks);
}

/* Rebuild registry lookup, defined below with the rebuild engine. */
struct cbt_rebuild_ctx;
static struct cbt_rebuild_ctx *cbt_rebuild_find_active_for_epoch(const struct vbdev_cbt *cbt,
		const char *epoch_id);

/* ================================================================== */
/* IO forwarding (passthrough + tracking)                             */
/* ================================================================== */

static void vbdev_cbt_submit_request(struct spdk_io_channel *ch,
				     struct spdk_bdev_io *bdev_io);

static void
cbt_init_ext_io_opts(struct spdk_bdev_io *bdev_io, struct spdk_bdev_ext_io_opts *opts)
{
	memset(opts, 0, sizeof(*opts));
	opts->size = sizeof(*opts);
	opts->memory_domain = bdev_io->u.bdev.memory_domain;
	opts->memory_domain_ctx = bdev_io->u.bdev.memory_domain_ctx;
	opts->metadata = bdev_io->u.bdev.md_buf;
	opts->dif_check_flags_exclude_mask = ~bdev_io->u.bdev.dif_check_flags;
}

static void
_cbt_complete_io(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct spdk_bdev_io *orig_io = cb_arg;

	/* Re-mark the dirty bit at completion, BEFORE acking the host: a freeze may
	 * exchange the submit-time bit out of the live bitmap while this write is
	 * still in flight, and this second mark puts the chunk back in the live
	 * bitmap so the next delta captures it. No drain or freeze of host I/O is
	 * needed. Re-mark on FAILURE too — a failed write may have partially reached
	 * media; the submit-time mark stays for crash conservatism. */
	switch (orig_io->type) {
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_COPY:
		cbt_mark_io(spdk_bdev_io_get_io_channel(orig_io), orig_io);
		break;
	default:
		break;
	}

	spdk_bdev_io_complete_base_io_status(orig_io, bdev_io);
	spdk_bdev_free_io(bdev_io);
}

static void
cbt_resubmit_io(void *arg)
{
	struct spdk_bdev_io *bdev_io = arg;
	struct cbt_bdev_io  *io_ctx = (struct cbt_bdev_io *)bdev_io->driver_ctx;

	vbdev_cbt_submit_request(io_ctx->ch, bdev_io);
}

static void
cbt_queue_io(struct spdk_bdev_io *bdev_io)
{
	struct cbt_bdev_io   *io_ctx = (struct cbt_bdev_io *)bdev_io->driver_ctx;
	struct cbt_io_channel *cbt_ch = spdk_io_channel_get_ctx(io_ctx->ch);
	int rc;

	io_ctx->bdev_io_wait.bdev   = bdev_io->bdev;
	io_ctx->bdev_io_wait.cb_fn  = cbt_resubmit_io;
	io_ctx->bdev_io_wait.cb_arg = bdev_io;
	io_ctx->bdev_io_wait.dep_unblock = false;	/* driver_ctx is not zeroed */

	rc = spdk_bdev_queue_io_wait(bdev_io->bdev, cbt_ch->base_ch,
				     &io_ctx->bdev_io_wait);
	if (rc != 0) {
		SPDK_ERRLOG("CBT: queue io failed rc=%d\n", rc);
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static void
cbt_read_get_buf_cb(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io,
		    bool success)
{
	struct vbdev_cbt     *cbt_node = SPDK_CONTAINEROF(bdev_io->bdev,
							  struct vbdev_cbt, cbt_bdev);
	struct cbt_io_channel *cbt_ch  = spdk_io_channel_get_ctx(ch);
	struct cbt_bdev_io    *io_ctx  = (struct cbt_bdev_io *)bdev_io->driver_ctx;
	struct spdk_bdev_ext_io_opts io_opts;
	int rc;

	if (!success) {
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}

	cbt_init_ext_io_opts(bdev_io, &io_opts);
	rc = spdk_bdev_readv_blocks_ext(cbt_node->base_desc, cbt_ch->base_ch,
				    bdev_io->u.bdev.iovs, bdev_io->u.bdev.iovcnt,
				    bdev_io->u.bdev.offset_blocks,
				    bdev_io->u.bdev.num_blocks,
				    _cbt_complete_io, bdev_io, &io_opts);
	if (rc == -ENOMEM) {
		io_ctx->ch = ch;
		cbt_queue_io(bdev_io);
	} else if (rc != 0) {
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static void
vbdev_cbt_submit_request(struct spdk_io_channel *ch, struct spdk_bdev_io *bdev_io)
{
	struct vbdev_cbt      *cbt_node = SPDK_CONTAINEROF(bdev_io->bdev,
							   struct vbdev_cbt, cbt_bdev);
	struct cbt_io_channel *cbt_ch   = spdk_io_channel_get_ctx(ch);
	struct cbt_bdev_io    *io_ctx   = (struct cbt_bdev_io *)bdev_io->driver_ctx;
	int rc = 0;

	switch (bdev_io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		spdk_bdev_io_get_buf(bdev_io, cbt_read_get_buf_cb,
				     bdev_io->u.bdev.num_blocks * bdev_io->bdev->blocklen);
		break;

	case SPDK_BDEV_IO_TYPE_WRITE:
		cbt_mark_io(ch, bdev_io);
		{
			struct spdk_bdev_ext_io_opts io_opts;
			cbt_init_ext_io_opts(bdev_io, &io_opts);
			rc = spdk_bdev_writev_blocks_ext(cbt_node->base_desc, cbt_ch->base_ch,
						     bdev_io->u.bdev.iovs,
						     bdev_io->u.bdev.iovcnt,
						     bdev_io->u.bdev.offset_blocks,
						     bdev_io->u.bdev.num_blocks,
						     _cbt_complete_io, bdev_io, &io_opts);
		}
		break;

	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		cbt_mark_io(ch, bdev_io);
		rc = spdk_bdev_write_zeroes_blocks(cbt_node->base_desc, cbt_ch->base_ch,
						   bdev_io->u.bdev.offset_blocks,
						   bdev_io->u.bdev.num_blocks,
						   _cbt_complete_io, bdev_io);
		break;

	case SPDK_BDEV_IO_TYPE_UNMAP:
		cbt_mark_io(ch, bdev_io);
		rc = spdk_bdev_unmap_blocks(cbt_node->base_desc, cbt_ch->base_ch,
					    bdev_io->u.bdev.offset_blocks,
					    bdev_io->u.bdev.num_blocks,
					    _cbt_complete_io, bdev_io);
		break;

	case SPDK_BDEV_IO_TYPE_FLUSH:
		rc = spdk_bdev_flush_blocks(cbt_node->base_desc, cbt_ch->base_ch,
					    bdev_io->u.bdev.offset_blocks,
					    bdev_io->u.bdev.num_blocks,
					    _cbt_complete_io, bdev_io);
		break;

	case SPDK_BDEV_IO_TYPE_RESET:
		rc = spdk_bdev_reset(cbt_node->base_desc, cbt_ch->base_ch,
				     _cbt_complete_io, bdev_io);
		break;

	case SPDK_BDEV_IO_TYPE_ABORT:
		rc = spdk_bdev_abort(cbt_node->base_desc, cbt_ch->base_ch,
				     bdev_io->u.abort.bio_to_abort,
				     _cbt_complete_io, bdev_io);
		break;

	case SPDK_BDEV_IO_TYPE_COPY:
		/* Copy implies destination is modified. */
		cbt_mark_io(ch, bdev_io);
		rc = spdk_bdev_copy_blocks(cbt_node->base_desc, cbt_ch->base_ch,
					   bdev_io->u.bdev.offset_blocks,
					   bdev_io->u.bdev.copy.src_offset_blocks,
					   bdev_io->u.bdev.num_blocks,
					   _cbt_complete_io, bdev_io);
		break;

	default:
		/* Anything not handled above is not advertised as supported
		 * (see vbdev_cbt_io_type_supported), so reaching here is a bug. */
		spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}

	if (rc != 0) {
		if (rc == -ENOMEM) {
			io_ctx->ch = ch;
			cbt_queue_io(bdev_io);
		} else {
			spdk_bdev_io_complete(bdev_io, SPDK_BDEV_IO_STATUS_FAILED);
		}
	}
}

/* ================================================================== */
/* bdev function table                                                */
/* ================================================================== */

static bool
vbdev_cbt_io_type_supported(void *ctx, enum spdk_bdev_io_type io_type)
{
	struct vbdev_cbt *cbt_node = ctx;

	/* Only advertise IO types we explicitly handle in submit_request. */
	switch (io_type) {
	case SPDK_BDEV_IO_TYPE_READ:
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_FLUSH:
	case SPDK_BDEV_IO_TYPE_RESET:
	case SPDK_BDEV_IO_TYPE_ABORT:
	case SPDK_BDEV_IO_TYPE_COPY:
		return spdk_bdev_io_type_supported(cbt_node->base_bdev, io_type);
	default:
		return false;
	}
}

static struct spdk_io_channel *
vbdev_cbt_get_io_channel(void *ctx)
{
	struct vbdev_cbt *cbt_node = ctx;

	return spdk_get_io_channel(cbt_node);
}

/* Stable state names for get_bdevs consumers. */
static const char *
cbt_epoch_state_name(enum cbt_epoch_state state)
{
	switch (state) {
	case CBT_EPOCH_OPEN:        return "open";
	case CBT_EPOCH_FROZEN:      return "frozen";
	case CBT_EPOCH_REBUILDING:  return "rebuilding";
	case CBT_EPOCH_COMPLETED:   return "completed";
	case CBT_EPOCH_INVALID:     return "invalid";
	default:                    return "unknown";
	}
}

/* The cbt bdev stacked on the bdev named base_bdev_name, if any. */
static struct vbdev_cbt *
cbt_find_by_base_name(const char *base_bdev_name)
{
	struct vbdev_cbt *node;

	TAILQ_FOREACH(node, &g_cbt_nodes, link) {
		if (node->base_bdev != NULL &&
		    strcmp(spdk_bdev_get_name(node->base_bdev), base_bdev_name) == 0) {
			return node;
		}
	}
	return NULL;
}

/* Epoch-at-ejection — see vbdev_cbt_query.h. Refuses (-EEXIST) while the cbt
 * carries a live epoch. An open one bounds a round the controller started, and
 * taking it over would steal its nonce. A frozen or rebuilding one may have taken
 * out of the live bitmap, at its freeze, writes the member missed just before it
 * left. The controller may still open one for that member: its freeze takes them in. */
int
vbdev_cbt_auto_epoch_open(const char *base_bdev_name, const char *member_id)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;
	char epoch_id[CBT_EPOCH_ID_MAX];
	char nonce[CBT_NONCE_MAX];
	const char *cbt_name;
	uint64_t max_gen = 0;
	uint64_t ticks = spdk_get_ticks();
	int rc;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_base_name(base_bdev_name);
	if (cbt == NULL) {
		return -ENODEV;
	}
	cbt_record_departure(cbt, member_id, g_freeze_seq);
	if (cbt_any_epoch_open(cbt)) {
		return -EEXIST;
	}

	TAILQ_FOREACH(ep, &cbt->epochs, link) {
		if (ep->generation > max_gen) {
			max_gen = ep->generation;
		}
	}

	cbt_name = spdk_bdev_get_name(&cbt->cbt_bdev);
	snprintf(epoch_id, sizeof(epoch_id), "auto-%016" PRIx64, ticks);
	snprintf(nonce, sizeof(nonce), "auto%08x", (uint32_t)ticks);

	SPDK_NOTICELOG("CBT: auto epoch '%s' (nonce %s) on '%s' — member '%s' left '%s'\n",
		       epoch_id, nonce, cbt_name, member_id, base_bdev_name);

	rc = bdev_cbt_epoch_open(cbt_name, epoch_id, member_id, max_gen + 1, nonce);
	if (rc != 0) {
		/* Nothing holds back a rotation under way: no epoch covers that member. */
		cbt_record_departure(cbt, member_id, 0);
	}
	return rc;
}

int
vbdev_cbt_mark_dirty(const char *base_bdev_name, uint64_t offset_blocks, uint64_t num_blocks)
{
	struct vbdev_cbt *cbt;
	uint64_t *marks, total_blocks;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_base_name(base_bdev_name);
	if (cbt == NULL) {
		return -ENODEV;
	}

	/* While the cbt grows, the bitmap to come, as for a new channel */
	marks = cbt->growth.bitmap != NULL ? cbt->growth.bitmap : cbt->bitmap;
	total_blocks = cbt->growth.bitmap != NULL ? cbt->growth.total_blocks : cbt->total_blocks;
	if (offset_blocks < total_blocks) {
		cbt_mark_dirty(marks, cbt->chunk_shift, offset_blocks,
			       spdk_min(num_blocks, total_blocks - offset_blocks));
	}
	return 0;
}

/* Cross-module query — the raid module publishes these facts per member in ITS
 * get_bdevs output (see vbdev_cbt_query.h). Epochs are appended at open and
 * leave the list at close, so the last entry is the most recently opened one. */
int
vbdev_cbt_query_latest_epoch(const char *bdev_name, struct vbdev_cbt_epoch_facts *out)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep, *latest = NULL;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(bdev_name);
	if (cbt == NULL) {
		return -ENODEV;
	}

	TAILQ_FOREACH(ep, &cbt->epochs, link) {
		latest = ep;
	}
	if (latest == NULL) {
		return -ENOENT;
	}

	snprintf(out->nonce, sizeof(out->nonce), "%s", latest->nonce);
	out->state = cbt_epoch_state_name(latest->state);
	out->truncated = latest->truncated;

	return 0;
}

uint64_t
vbdev_cbt_freeze_seq(void)
{
	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	return g_freeze_seq;
}

/* Cross-module query — whether an epoch's delta is the one a member of the raid is owed (see
 * vbdev_cbt_query.h). */
int
vbdev_cbt_epoch_covers_member(const char *bdev_name, const char *epoch_id,
			      const char *base_bdev_name, const char *member_id,
			      uint64_t attached_seq)
{
	struct vbdev_cbt *cbt;
	struct cbt_departure *dep;
	struct cbt_epoch *ep;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(bdev_name);
	if (cbt == NULL) {
		return -ENODEV;
	}
	ep = cbt_find_epoch(cbt, epoch_id);
	if (ep == NULL) {
		return -ENOENT;
	}
	if (cbt->base_bdev == NULL ||
	    strcmp(spdk_bdev_get_name(cbt->base_bdev), base_bdev_name) != 0 ||
	    strcasecmp(ep->stale_backend_id, member_id) != 0) {
		return -EXDEV;
	}
	/* The writes between the freeze and the attachment are in the live bitmap only: neither
	 * in the frozen delta, nor sent to the member. */
	if (ep->freeze_seq <= attached_seq) {
		return -EINVAL;
	}
	/* The member was not seen to leave (it left another process, or before this cbt), or
	 * writes that it missed, or may have lost with its power, were forgotten since. */
	dep = cbt_find_departure(cbt, member_id);
	if (dep == NULL || ep->covers_since > dep->seq) {
		return -ENODATA;
	}

	return 0;
}

/* Cross-module query — the delta of an epoch for the raid module's seeded
 * rebuild (see vbdev_cbt_query.h): the ranges bdev_cbt_epoch_get_dirty_ranges
 * walks, in the query's own type, refused whole when they do not all fit. */
int
vbdev_cbt_query_epoch_ranges(const char *bdev_name, const char *epoch_id, uint32_t max,
			     struct vbdev_cbt_range **out, uint32_t *count)
{
	struct cbt_dirty_range *ranges = NULL;
	struct vbdev_cbt_range *copy = NULL;
	uint64_t dirty_chunks, total_chunks;
	uint32_t num_ranges = 0, chunk_size_kb, i;
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;
	bool truncated = false;
	int rc;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	*out = NULL;
	*count = 0;

	/* The base grew under this epoch: its ranges read as a delta, and are not one. */
	cbt = cbt_find_by_name(bdev_name);
	ep = cbt != NULL ? cbt_find_epoch(cbt, epoch_id) : NULL;
	if (ep != NULL && ep->truncated) {
		return -ENODATA;
	}

	rc = bdev_cbt_epoch_get_dirty_ranges(bdev_name, epoch_id, max, &ranges, &num_ranges,
					     &dirty_chunks, &total_chunks, &chunk_size_kb, &truncated);
	if (rc != 0) {
		return rc;
	}
	if (truncated) {
		free(ranges);
		return -E2BIG;
	}

	if (num_ranges > 0) {
		copy = calloc(num_ranges, sizeof(*copy));
		if (copy == NULL) {
			free(ranges);
			return -ENOMEM;
		}
		for (i = 0; i < num_ranges; i++) {
			copy[i].offset_blocks = ranges[i].offset_blocks;
			copy[i].num_blocks = ranges[i].length_blocks;
		}
	}
	free(ranges);

	*out = copy;
	*count = num_ranges;
	return 0;
}

static int
vbdev_cbt_dump_info_json(void *ctx, struct spdk_json_write_ctx *w)
{
	struct vbdev_cbt *cbt_node = ctx;
	struct cbt_epoch *ep;

	spdk_json_write_name(w, "cbt");
	spdk_json_write_object_begin(w);
	spdk_json_write_named_string(w, "name",
				     spdk_bdev_get_name(&cbt_node->cbt_bdev));
	spdk_json_write_named_string(w, "base_bdev_name",
				     spdk_bdev_get_name(cbt_node->base_bdev));
	spdk_json_write_named_uint32(w, "chunk_size_kb", cbt_node->chunk_size_kb);
	/* Not the dirty chunks: counting them reads the whole bitmap, at each poll of every
	 * bdev. bdev_cbt_epoch_list has them. */
	spdk_json_write_named_uint64(w, "total_chunks", cbt_node->bitmap_size_bits);

	/* The control-plane observes epochs through get_bdevs, never through a
	 * dedicated poll. */
	spdk_json_write_named_array_begin(w, "epochs");
	TAILQ_FOREACH(ep, &cbt_node->epochs, link) {
		spdk_json_write_object_begin(w);
		spdk_json_write_named_string(w, "epoch_id", ep->epoch_id);
		spdk_json_write_named_string(w, "nonce", ep->nonce);
		spdk_json_write_named_string(w, "state", cbt_epoch_state_name(ep->state));
		spdk_json_write_named_uint64(w, "generation", ep->generation);
		spdk_json_write_named_bool(w, "truncated", ep->truncated);
		spdk_json_write_object_end(w);
	}
	spdk_json_write_array_end(w);

	spdk_json_write_object_end(w);

	return 0;
}

static void
vbdev_cbt_write_config_json(struct spdk_bdev *bdev, struct spdk_json_write_ctx *w)
{
	/* No per-bdev config needed. */
}

static int
vbdev_cbt_get_memory_domains(void *ctx, struct spdk_memory_domain **domains,
			     int array_size)
{
	struct vbdev_cbt *cbt_node = ctx;

	return spdk_bdev_get_memory_domains(cbt_node->base_bdev, domains, array_size);
}

static void
_cbt_device_unregister_cb(void *io_device)
{
	struct vbdev_cbt *cbt_node = io_device;

	free(cbt_node->bitmap);
	free(cbt_node->bitmap_prev);
	free(cbt_node->growth.bitmap);
	free(cbt_node->growth.bitmap_prev);
	free(cbt_node->cbt_bdev.name);

	struct cbt_epoch *ep;
	while ((ep = TAILQ_FIRST(&cbt_node->epochs)) != NULL) {
		TAILQ_REMOVE(&cbt_node->epochs, ep, link);
		free(ep->bitmap_frozen);
		free(ep);
	}

	struct cbt_departure *dep;
	while ((dep = TAILQ_FIRST(&cbt_node->departures)) != NULL) {
		TAILQ_REMOVE(&cbt_node->departures, dep, link);
		free(dep);
	}

	free(cbt_node);
}

static void
_cbt_base_bdev_close(void *ctx)
{
	spdk_bdev_close((struct spdk_bdev_desc *)ctx);
}

static int
vbdev_cbt_destruct(void *ctx)
{
	struct vbdev_cbt *cbt_node = ctx;

	TAILQ_REMOVE(&g_cbt_nodes, cbt_node, link);
	cbt_node->destructed = true;

	spdk_bdev_module_release_bdev(cbt_node->base_bdev);

	if (cbt_node->thread && cbt_node->thread != spdk_get_thread()) {
		spdk_thread_send_msg(cbt_node->thread, _cbt_base_bdev_close,
				     cbt_node->base_desc);
	} else {
		spdk_bdev_close(cbt_node->base_desc);
	}

	spdk_io_device_unregister(cbt_node, _cbt_device_unregister_cb);
	return 0;
}

static const struct spdk_bdev_fn_table vbdev_cbt_fn_table = {
	.destruct           = vbdev_cbt_destruct,
	.submit_request     = vbdev_cbt_submit_request,
	.io_type_supported  = vbdev_cbt_io_type_supported,
	.get_io_channel     = vbdev_cbt_get_io_channel,
	.dump_info_json     = vbdev_cbt_dump_info_json,
	.write_config_json  = vbdev_cbt_write_config_json,
	.get_memory_domains = vbdev_cbt_get_memory_domains,
};

/* ================================================================== */
/* Channel create / destroy                                           */
/* ================================================================== */

static int
cbt_bdev_ch_create_cb(void *io_device, void *ctx_buf)
{
	struct cbt_io_channel *cbt_ch = ctx_buf;
	struct vbdev_cbt      *cbt_node = io_device;

	cbt_ch->base_ch = spdk_bdev_get_io_channel(cbt_node->base_desc);
	if (!cbt_ch->base_ch) {
		SPDK_ERRLOG("CBT: failed to get base IO channel\n");
		return -ENOMEM;
	}
	/* While the cbt grows, the bitmap to come: the pass that moves the channels to it may
	 * be past this thread. The order of the two reads is the reverse of cbt_grow_done's. */
	cbt_ch->marks = __atomic_load_n(&cbt_node->growth.bitmap, __ATOMIC_ACQUIRE);
	if (cbt_ch->marks == NULL) {
		cbt_ch->marks = __atomic_load_n(&cbt_node->bitmap, __ATOMIC_ACQUIRE);
	}
	return 0;
}

static void
cbt_bdev_ch_destroy_cb(void *io_device, void *ctx_buf)
{
	struct cbt_io_channel *cbt_ch = ctx_buf;

	spdk_put_io_channel(cbt_ch->base_ch);
}

/* ================================================================== */
/* Growth                                                             */
/* ================================================================== */

static void cbt_grow(struct vbdev_cbt *cbt);

static void
cbt_grow_channel(struct spdk_io_channel_iter *i)
{
	struct vbdev_cbt *cbt = spdk_io_channel_iter_get_io_device(i);
	struct cbt_io_channel *cbt_ch = spdk_io_channel_get_ctx(spdk_io_channel_iter_get_channel(i));

	cbt_ch->marks = cbt->growth.bitmap;
	spdk_for_each_channel_continue(i, 0);
}

static void
cbt_grow_done(struct spdk_io_channel_iter *i, int status)
{
	struct vbdev_cbt *cbt = spdk_io_channel_iter_get_io_device(i);
	uint64_t *old = cbt->bitmap;

	if (cbt->destructed) {
		return;	/* the device's unregister, which waited for this, frees it all */
	}

	/* No channel marks the old bitmap any more. */
	cbt_bitmap_merge(cbt->growth.bitmap, old, cbt->bitmap_words);
	memcpy(cbt->growth.bitmap_prev, cbt->bitmap_prev, cbt->bitmap_words * sizeof(*old));
	free(cbt->bitmap_prev);
	cbt->bitmap_prev = cbt->growth.bitmap_prev;
	cbt->growth.bitmap_prev = NULL;
	__atomic_store_n(&cbt->bitmap, cbt->growth.bitmap, __ATOMIC_RELEASE);
	__atomic_store_n(&cbt->growth.bitmap, NULL, __ATOMIC_RELEASE);
	free(old);
	cbt->total_blocks = cbt->growth.total_blocks;
	cbt->bitmap_size_bits = cbt_bits(cbt, cbt->total_blocks);
	cbt->bitmap_words = SPDK_CEIL_DIV(cbt->bitmap_size_bits, 64);

	SPDK_NOTICELOG("CBT: '%s' grew to %" PRIu64 " blocks (%" PRIu64 " chunks)\n",
		       spdk_bdev_get_name(&cbt->cbt_bdev), cbt->total_blocks, cbt->bitmap_size_bits);
	/* Every write of the new blocks is marked from the first one on. */
	status = spdk_bdev_notify_blockcnt_change(&cbt->cbt_bdev, cbt->total_blocks);
	if (status != 0) {
		SPDK_ERRLOG("CBT: cannot announce the size of '%s': %s\n",
			    spdk_bdev_get_name(&cbt->cbt_bdev), spdk_strerror(-status));
	}
	cbt_grow(cbt);	/* the base may have grown again */
}

/* Follows the growth of the base: larger bitmaps first, which every channel marks before the
 * new blocks are announced. The I/O goes on meanwhile. The epochs of before stay truncated. */
static void
cbt_grow(struct vbdev_cbt *cbt)
{
	uint64_t total_blocks = spdk_bdev_get_num_blocks(cbt->base_bdev);
	uint64_t words = SPDK_CEIL_DIV(cbt_bits(cbt, total_blocks), 64);
	uint64_t *bitmap, *bitmap_prev;

	if (total_blocks <= cbt->total_blocks || cbt->growth.bitmap != NULL) {
		return;
	}
	bitmap = calloc(words, sizeof(*bitmap));
	bitmap_prev = calloc(words, sizeof(*bitmap_prev));
	if (bitmap == NULL || bitmap_prev == NULL) {
		SPDK_ERRLOG("CBT: no memory for the bitmaps of '%s' at %" PRIu64 " blocks: it keeps "
			    "its size until the base bdev is resized again\n",
			    spdk_bdev_get_name(&cbt->cbt_bdev), total_blocks);
		free(bitmap);
		free(bitmap_prev);
		return;
	}
	cbt->growth.total_blocks = total_blocks;
	cbt->growth.bitmap_prev = bitmap_prev;
	__atomic_store_n(&cbt->growth.bitmap, bitmap, __ATOMIC_RELEASE);
	spdk_for_each_channel(cbt, cbt_grow_channel, NULL, cbt_grow_done);
}

/* ================================================================== */
/* Base bdev events                                                   */
/* ================================================================== */

static void
vbdev_cbt_base_bdev_event_cb(enum spdk_bdev_event_type type,
			     struct spdk_bdev *bdev, void *event_ctx)
{
	if (type == SPDK_BDEV_EVENT_WRITE_CACHE) {
		struct vbdev_cbt *cnode;

		/* 0229: a raid gains one with a member */
		TAILQ_FOREACH(cnode, &g_cbt_nodes, link) {
			if (bdev == cnode->base_bdev) {
				spdk_bdev_notify_write_cache(&cnode->cbt_bdev);
			}
		}
		return;
	}

	if (type == SPDK_BDEV_EVENT_RESIZE) {
		/* A live epoch is about a member that left when the bdev was smaller: what it
		 * is owed is more than a delta. Only a full rebuild is safe. */
		struct vbdev_cbt *rnode;
		struct cbt_epoch *rep;

		TAILQ_FOREACH(rnode, &g_cbt_nodes, link) {
			if (bdev != rnode->base_bdev) {
				continue;
			}
			TAILQ_FOREACH(rep, &rnode->epochs, link) {
				if (!rep->truncated) {
					rep->truncated = true;
					SPDK_WARNLOG("CBT: base bdev '%s' resized — epoch "
						     "'%s' marked truncated (delta no longer "
						     "covers the device)\n",
						     spdk_bdev_get_name(bdev), rep->epoch_id);
				}
			}
			cbt_grow(rnode);
		}
		return;
	}

	if (type == SPDK_BDEV_EVENT_REMOVE) {
		struct vbdev_cbt *node, *tmp;
		struct cbt_bdev_name *name, *ntmp;

		TAILQ_FOREACH_SAFE(node, &g_cbt_nodes, link, tmp) {
			if (bdev == node->base_bdev) {
				/* Drop the deferred-create entry too: a reappearing base
				 * bdev would otherwise silently recreate the cbt vbdev with
				 * a VIRGIN bitmap masquerading as continuous tracking
				 * history. Recreation must be an explicit bdev_cbt_create. */
				TAILQ_FOREACH_SAFE(name, &g_bdev_names, link, ntmp) {
					if (strcmp(name->vbdev_name,
						   spdk_bdev_get_name(&node->cbt_bdev)) == 0) {
						TAILQ_REMOVE(&g_bdev_names, name, link);
						free(name->bdev_name);
						free(name->vbdev_name);
						free(name);
					}
				}
				spdk_bdev_unregister(&node->cbt_bdev, NULL, NULL);
			}
		}
	}
}

/* ================================================================== */
/* Registration (internal — called from examine or RPC)               */
/* ================================================================== */

static int
vbdev_cbt_register(const char *bdev_name)
{
	struct cbt_bdev_name *name;
	struct vbdev_cbt     *cbt_node;
	struct spdk_bdev     *bdev;
	int rc = 0;

	TAILQ_FOREACH(name, &g_bdev_names, link) {
		if (strcmp(name->bdev_name, bdev_name) != 0) {
			continue;
		}

		cbt_node = calloc(1, sizeof(*cbt_node));
		if (!cbt_node) {
			return -ENOMEM;
		}

		TAILQ_INIT(&cbt_node->epochs);
		TAILQ_INIT(&cbt_node->departures);

		cbt_node->cbt_bdev.name = strdup(name->vbdev_name);
		if (!cbt_node->cbt_bdev.name) {
			free(cbt_node);
			return -ENOMEM;
		}
		cbt_node->cbt_bdev.product_name = "cbt";

		rc = spdk_bdev_open_ext(bdev_name, true,
					vbdev_cbt_base_bdev_event_cb,
					NULL, &cbt_node->base_desc);
		if (rc) {
			if (rc != -ENODEV) {
				SPDK_ERRLOG("CBT: cannot open bdev %s\n", bdev_name);
			}
			free(cbt_node->cbt_bdev.name);
			free(cbt_node);
			return rc;
		}

		bdev = spdk_bdev_desc_get_bdev(cbt_node->base_desc);
		cbt_node->base_bdev = bdev;

		/* ── Compute bitmap dimensions ── */
		cbt_node->chunk_size_kb     = name->chunk_size_kb;
		cbt_node->chunk_size_blocks = ((uint64_t)name->chunk_size_kb * 1024) /
					      bdev->blocklen;
		if (cbt_node->chunk_size_blocks == 0) {
			cbt_node->chunk_size_blocks = 1;
		}

		/* Ensure chunk_size_blocks is a power of 2 for fast-path shift. */
		if ((cbt_node->chunk_size_blocks & (cbt_node->chunk_size_blocks - 1)) != 0) {
			uint64_t v = cbt_node->chunk_size_blocks;
			v--;
			v |= v >> 1; v |= v >> 2; v |= v >> 4;
			v |= v >> 8; v |= v >> 16; v |= v >> 32;
			cbt_node->chunk_size_blocks = v + 1;
		}
		cbt_node->chunk_shift = (uint32_t)__builtin_ctzll(cbt_node->chunk_size_blocks);

		cbt_node->total_blocks = bdev->blockcnt;
		cbt_node->bitmap_size_bits = cbt_bits(cbt_node, cbt_node->total_blocks);
		cbt_node->bitmap_words = SPDK_CEIL_DIV(cbt_node->bitmap_size_bits, 64);

		cbt_node->bitmap = calloc(cbt_node->bitmap_words, sizeof(uint64_t));
		cbt_node->bitmap_prev = calloc(cbt_node->bitmap_words, sizeof(uint64_t));
		if (!cbt_node->bitmap || !cbt_node->bitmap_prev) {
			SPDK_ERRLOG("CBT: bitmap allocation failed (2 x %lu bytes)\n",
				    (unsigned long)(cbt_node->bitmap_words * sizeof(uint64_t)));
			spdk_bdev_close(cbt_node->base_desc);
			free(cbt_node->bitmap);
			free(cbt_node->bitmap_prev);
			free(cbt_node->cbt_bdev.name);
			free(cbt_node);
			return -ENOMEM;
		}
		cbt_node->rotated_at = spdk_get_ticks();
		cbt_node->live_since = cbt_node->complete_since = ++g_freeze_seq;

		/* ── Copy geometry from base bdev ── */
		cbt_node->cbt_bdev.write_cache        = bdev->write_cache;
		cbt_node->cbt_bdev.required_alignment  = bdev->required_alignment;
		cbt_node->cbt_bdev.optimal_io_boundary = bdev->optimal_io_boundary;
		cbt_node->cbt_bdev.blocklen            = bdev->blocklen;
		cbt_node->cbt_bdev.blockcnt            = bdev->blockcnt;
		cbt_node->cbt_bdev.md_interleave       = bdev->md_interleave;
		cbt_node->cbt_bdev.md_len              = bdev->md_len;
		cbt_node->cbt_bdev.dif_type            = bdev->dif_type;
		cbt_node->cbt_bdev.dif_is_head_of_md   = bdev->dif_is_head_of_md;
		cbt_node->cbt_bdev.dif_check_flags     = bdev->dif_check_flags;
		cbt_node->cbt_bdev.dif_pi_format       = bdev->dif_pi_format;
		cbt_node->cbt_bdev.numa                = bdev->numa;

		/* ── Generate stable UUID from base bdev UUID ── */
		{
			static const char cbt_ns_uuid_str[] = "a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d";
			struct spdk_uuid ns_uuid;
			spdk_uuid_parse(&ns_uuid, cbt_ns_uuid_str);
			spdk_uuid_generate_sha1(&cbt_node->cbt_bdev.uuid, &ns_uuid,
						(const char *)&bdev->uuid,
						sizeof(struct spdk_uuid));
		}

		cbt_node->cbt_bdev.ctxt      = cbt_node;
		cbt_node->cbt_bdev.fn_table  = &vbdev_cbt_fn_table;
		cbt_node->cbt_bdev.module    = &cbt_if;

		TAILQ_INSERT_TAIL(&g_cbt_nodes, cbt_node, link);

		spdk_io_device_register(cbt_node,
					cbt_bdev_ch_create_cb,
					cbt_bdev_ch_destroy_cb,
					sizeof(struct cbt_io_channel),
					name->vbdev_name);

		cbt_node->thread = spdk_get_thread();

		rc = spdk_bdev_module_claim_bdev(bdev, cbt_node->base_desc,
						 cbt_node->cbt_bdev.module);
		if (rc) {
			SPDK_ERRLOG("CBT: cannot claim bdev %s\n", bdev_name);
			spdk_bdev_close(cbt_node->base_desc);
			TAILQ_REMOVE(&g_cbt_nodes, cbt_node, link);
			spdk_io_device_unregister(cbt_node, NULL);
			free(cbt_node->bitmap);
			free(cbt_node->bitmap_prev);
			free(cbt_node->cbt_bdev.name);
			free(cbt_node);
			return rc;
		}

		rc = spdk_bdev_register(&cbt_node->cbt_bdev);
		if (rc) {
			SPDK_ERRLOG("CBT: cannot register bdev %s\n", name->vbdev_name);
			spdk_bdev_module_release_bdev(bdev);
			spdk_bdev_close(cbt_node->base_desc);
			TAILQ_REMOVE(&g_cbt_nodes, cbt_node, link);
			spdk_io_device_unregister(cbt_node, NULL);
			free(cbt_node->bitmap);
			free(cbt_node->bitmap_prev);
			free(cbt_node->cbt_bdev.name);
			free(cbt_node);
			return rc;
		}

		SPDK_NOTICELOG("CBT: created vbdev '%s' over '%s' "
			       "(chunk=%u KB, bitmap=%lu bytes, %lu chunks)\n",
			       name->vbdev_name, bdev_name,
			       cbt_node->chunk_size_kb,
			       (unsigned long)(cbt_node->bitmap_words * sizeof(uint64_t)),
			       (unsigned long)cbt_node->bitmap_size_bits);
	}

	return rc;
}

/* ================================================================== */
/* Public API: create / delete                                        */
/* ================================================================== */

static int
cbt_insert_name(const char *bdev_name, const char *vbdev_name, uint32_t chunk_size_kb)
{
	struct cbt_bdev_name *name;

	TAILQ_FOREACH(name, &g_bdev_names, link) {
		if (strcmp(vbdev_name, name->vbdev_name) == 0) {
			SPDK_ERRLOG("CBT: vbdev %s already exists\n", vbdev_name);
			return -EEXIST;
		}
	}

	name = calloc(1, sizeof(*name));
	if (!name) {
		return -ENOMEM;
	}

	name->bdev_name = strdup(bdev_name);
	name->vbdev_name = strdup(vbdev_name);
	if (!name->bdev_name || !name->vbdev_name) {
		free(name->bdev_name);
		free(name->vbdev_name);
		free(name);
		return -ENOMEM;
	}
	name->chunk_size_kb = chunk_size_kb ? chunk_size_kb : CBT_CHUNK_SIZE_DEFAULT_KB;

	TAILQ_INSERT_TAIL(&g_bdev_names, name, link);
	return 0;
}

int
bdev_cbt_create_disk(const char *base_bdev_name, const char *cbt_name,
		     uint32_t chunk_size_kb)
{
	struct cbt_bdev_name *entry;
	int rc;

	rc = cbt_insert_name(base_bdev_name, cbt_name, chunk_size_kb);
	if (rc) {
		return rc;
	}

	rc = vbdev_cbt_register(base_bdev_name);
	if (rc == -ENODEV) {
		SPDK_NOTICELOG("CBT: vbdev creation deferred for base bdev '%s'\n",
			       base_bdev_name);
		rc = 0;
	} else if (rc != 0) {
		/* Registration failed — rollback the name entry. */
		TAILQ_FOREACH(entry, &g_bdev_names, link) {
			if (strcmp(entry->vbdev_name, cbt_name) == 0) {
				TAILQ_REMOVE(&g_bdev_names, entry, link);
				free(entry->bdev_name);
				free(entry->vbdev_name);
				free(entry);
				break;
			}
		}
	}
	return rc;
}

void
bdev_cbt_delete_disk(const char *cbt_name,
		     spdk_bdev_unregister_cb cb_fn, void *cb_arg)
{
	struct cbt_bdev_name *name;
	int rc;

	assert(cb_fn != NULL);

	rc = spdk_bdev_unregister_by_name(cbt_name, &cbt_if, cb_fn, cb_arg);
	if (rc == 0) {
		TAILQ_FOREACH(name, &g_bdev_names, link) {
			if (strcmp(name->vbdev_name, cbt_name) == 0) {
				TAILQ_REMOVE(&g_bdev_names, name, link);
				free(name->bdev_name);
				free(name->vbdev_name);
				free(name);
				break;
			}
		}
	} else if (rc == -ENODEV) {
		/* Deferred create never completed: dropping the pending name entry
		 * is the whole deletion, and it succeeds. */
		TAILQ_FOREACH(name, &g_bdev_names, link) {
			if (strcmp(name->vbdev_name, cbt_name) == 0) {
				TAILQ_REMOVE(&g_bdev_names, name, link);
				free(name->bdev_name);
				free(name->vbdev_name);
				free(name);
				cb_fn(cb_arg, 0);
				return;
			}
		}
		cb_fn(cb_arg, rc);
	} else {
		cb_fn(cb_arg, rc);
	}
}

/* ================================================================== */
/* Public API: epoch operations                                       */
/* ================================================================== */

/* An epoch marks one backend outage. Protocol: open (the backend is stale, the
 * live bitmap accumulates) → freeze (the accumulated bits move into the epoch's
 * frozen bitmap) → get_dirty_ranges and rebuild (copy that frozen delta) →
 * close, PRESERVE or CONSUMED. Delta preservation rule: a frozen delta that was
 * exchanged out of the live bitmap and never proven copied by a COMPLETED
 * rebuild is OR-ed back into the live bitmap before its buffer is discarded —
 * those chunks exist nowhere else. CONSUMED is the only exception and demands a
 * verified rebuild token. At most CBT_MAX_EPOCHS epochs coexist; opening past
 * that evicts only a COMPLETED or INVALID one. */

int
bdev_cbt_epoch_open(const char *cbt_name, const char *epoch_id,
		    const char *stale_backend_id, uint64_t generation,
		    const char *nonce)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	if (strlen(epoch_id) >= CBT_EPOCH_ID_MAX) {
		return -ENAMETOOLONG;
	}
	if (strlen(stale_backend_id) >= CBT_BACKEND_ID_MAX) {
		return -ENAMETOOLONG;
	}
	/* The nonce is opaque and optional. */
	if (nonce != NULL && strlen(nonce) >= CBT_NONCE_MAX) {
		return -ENAMETOOLONG;
	}

	/* The member may have missed writes from just before a rotation. */
	cbt_take_back_prev(cbt);

	ep = cbt_find_epoch(cbt, epoch_id);
	if (ep) {
		if (generation > ep->generation) {
			/* A higher-generation takeover must NOT rip the epoch away from a
			 * rebuild that is scanning or writing its frozen bitmap. Gate on an
			 * ACTUALLY-RUNNING rebuild, not on ep->state: a completed rebuild
			 * deliberately leaves the epoch in REBUILDING, so keying on the state
			 * would refuse every later takeover forever. */
			if (cbt_rebuild_find_active_for_epoch(cbt, epoch_id) != NULL) {
				SPDK_ERRLOG("CBT: epoch_open gen=%lu refused: epoch '%s' has an "
					    "active rebuild\n", (unsigned long)generation, epoch_id);
				return -EBUSY;
			}
			/* The takeover carries the new round's nonce; truncated deliberately
			 * survives, since the bitmap still does not cover the growth zone
			 * left by a resize. */
			ep->generation = generation;
			snprintf(ep->stale_backend_id, sizeof(ep->stale_backend_id),
				 "%s", stale_backend_id);
			snprintf(ep->nonce, sizeof(ep->nonce), "%s", nonce ? nonce : "");
			ep->opened_ticks = spdk_get_ticks();
			ep->state = CBT_EPOCH_OPEN;
			return 0;
		}
		return -EEXIST;
	}

	if (cbt->epoch_count >= CBT_MAX_EPOCHS) {
		/* Evict the oldest epoch only if it is safe to do so.
		 * Never evict an epoch that is actively being used for rebuild.
		 */
		struct cbt_epoch *oldest = TAILQ_FIRST(&cbt->epochs);
		if (!oldest || oldest->state == CBT_EPOCH_FROZEN ||
		    oldest->state == CBT_EPOCH_REBUILDING ||
		    oldest->state == CBT_EPOCH_OPEN) {
			/* A FROZEN or REBUILDING oldest is legitimately in flight. An oldest
			 * stuck OPEN was opened and never frozen or consumed — usually an
			 * orchestrator keying stale_backend_id differently from the observer,
			 * which leaks the epoch and wedges every later open. */
			if (oldest && oldest->state == CBT_EPOCH_OPEN) {
				SPDK_ERRLOG("CBT: max epochs reached, OLDEST epoch '%s' stuck OPEN "
					    "(stale_backend='%s', never frozen/consumed) — likely an "
					    "unmatched maintenance epoch (§4.5 key mismatch); new epochs "
					    "now WEDGED. Verify stale_backend_id keying vs observer join.\n",
					    oldest->epoch_id, oldest->stale_backend_id);
			} else {
				SPDK_ERRLOG("CBT: max epochs reached, cannot evict "
					    "active epoch '%s' (state=%d)\n",
					    oldest ? oldest->epoch_id : "?",
					    oldest ? (int)oldest->state : -1);
			}
			return -ENOSPC;
		}
		/* Never free an epoch a rebuild context still points at: that is a
		 * use-after-free read of its bitmap and a use-after-free write at
		 * finalize. */
		if (cbt_rebuild_find_active_for_epoch(cbt, oldest->epoch_id) != NULL) {
			SPDK_ERRLOG("CBT: max epochs reached, epoch '%s' has an active "
				    "rebuild — refusing eviction\n", oldest->epoch_id);
			return -ENOSPC;
		}
		/* Safe to evict: COMPLETED or INVALID. */
		SPDK_WARNLOG("CBT: max epochs reached, evicting '%s'\n",
			     oldest->epoch_id);
		/* An INVALID epoch may still hold an unconsumed exchanged delta. */
		cbt_epoch_restore_unconsumed_delta(cbt, oldest);
		TAILQ_REMOVE(&cbt->epochs, oldest, link);
		cbt->epoch_count--;
		free(oldest->bitmap_frozen);
		free(oldest);
	}

	ep = calloc(1, sizeof(*ep));
	if (!ep) {
		return -ENOMEM;
	}

	snprintf(ep->epoch_id, sizeof(ep->epoch_id), "%s", epoch_id);
	snprintf(ep->stale_backend_id, sizeof(ep->stale_backend_id),
		 "%s", stale_backend_id);
	snprintf(ep->nonce, sizeof(ep->nonce), "%s", nonce ? nonce : "");
	ep->generation = generation;
	ep->opened_ticks = spdk_get_ticks();
	ep->state = CBT_EPOCH_OPEN;
	/* The base bdev grew, and the bitmap has not followed yet. */
	ep->truncated = spdk_bdev_get_num_blocks(cbt->base_bdev) > cbt->total_blocks;

	TAILQ_INSERT_TAIL(&cbt->epochs, ep, link);
	cbt->epoch_count++;

	SPDK_NOTICELOG("CBT: epoch_open '%s' nonce='%s' for stale backend '%s' gen=%lu\n",
		       epoch_id, ep->nonce, stale_backend_id, (unsigned long)generation);
	return 0;
}

int
bdev_cbt_epoch_freeze(const char *cbt_name, const char *epoch_id)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep, *other;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	ep = cbt_find_epoch(cbt, epoch_id);
	if (!ep) {
		return -ENOENT;
	}
	if (ep->state != CBT_EPOCH_OPEN && ep->state != CBT_EPOCH_FROZEN &&
	    ep->state != CBT_EPOCH_REBUILDING) {
		return -EINVAL;
	}
	/* A RUNNING rebuild scans ep->bitmap_frozen asynchronously: freeing or
	 * reallocating it here is a use-after-free read. */
	if (cbt_rebuild_find_active_for_epoch(cbt, epoch_id) != NULL) {
		SPDK_ERRLOG("CBT: epoch_freeze '%s' refused: rebuild in progress\n", epoch_id);
		return -EBUSY;
	}

	/* Allocate the new snapshot BEFORE touching the old one: an ENOMEM must
	 * leave the epoch exactly as it was, previous delta included. */
	uint64_t *new_frozen = calloc(cbt->bitmap_words, sizeof(*new_frozen));
	if (!new_frozen) {
		return -ENOMEM;
	}

	/* Re-freeze after a failed or aborted rebuild: merge the previous delta back
	 * first, so the exchange below re-captures the old unconsumed delta together
	 * with the writes since the last freeze — exactly the retry set. */
	if (ep->bitmap_frozen != NULL) {
		cbt_epoch_restore_unconsumed_delta(cbt, ep);
		free(ep->bitmap_frozen);
	}
	ep->bitmap_frozen = new_frozen;
	ep->frozen_words = cbt->bitmap_words;
	ep->frozen_bits = cbt->bitmap_size_bits;
	ep->frozen_blocks = cbt->total_blocks;

	/* IO threads set bits with atomic OR; this snapshot runs on the app thread
	 * and a word read is atomic, so none is ever torn. A write still in flight
	 * may lose its submit-time bit to the exchange below — harmless, the
	 * completion path re-marks it before acking the host. No host-I/O drain is
	 * required around freeze. */
	__atomic_thread_fence(__ATOMIC_ACQUIRE);

	/* The delta of an epoch consumed since this one opened. */
	cbt_take_back_prev(cbt);
	if (!cbt_has_other_active_epoch(cbt, ep)) {
		/* Snapshot-AND-CLEAR: each freeze captures the DELTA since the previous
		 * freeze, so iterative partial rebuilds converge once the copy rate
		 * exceeds the dirty rate. */
		cbt_bitmap_take(ep->bitmap_frozen, cbt->bitmap, cbt->bitmap_words);
		/* These bits now exist ONLY here until a rebuild COMPLETES. */
		ep->frozen_live_consumed = true;
	} else {
		/* Another epoch still consumes the accumulated live view — snapshot only.
		 * Convergence is degraded (residual includes prior deltas) but correct. */
		cbt_bitmap_copy(ep->bitmap_frozen, cbt->bitmap, cbt->bitmap_words);
		ep->frozen_live_consumed = false;	/* live bitmap untouched */
		SPDK_NOTICELOG("CBT: epoch_freeze '%s' without clear (other active epochs)\n",
			       epoch_id);
	}
	/* What the freeze of another epoch took out of the live bitmap, this member lacks too. */
	TAILQ_FOREACH(other, &cbt->epochs, link) {
		if (other != ep && other->frozen_live_consumed) {
			cbt_bitmap_merge(ep->bitmap_frozen, other->bitmap_frozen, other->frozen_words);
		}
	}
	ep->state = CBT_EPOCH_FROZEN;
	ep->freeze_seq = ++g_freeze_seq;
	ep->covers_since = cbt->complete_since;

	SPDK_NOTICELOG("CBT: epoch_freeze '%s' (dirty=%lu/%lu, live_after=%lu)\n",
		       epoch_id,
		       (unsigned long)cbt_bitmap_count(ep->bitmap_frozen, ep->frozen_words),
		       (unsigned long)cbt->bitmap_size_bits,
		       (unsigned long)cbt_popcount_bitmap(cbt));
	return 0;
}

int
bdev_cbt_epoch_close(const char *cbt_name, const char *epoch_id,
		     enum cbt_epoch_close_mode mode,
		     const char *rebuild_token)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;
	const char *why;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	ep = cbt_find_epoch(cbt, epoch_id);
	if (!ep) {
		return -ENOENT;
	}

	/* Only FROZEN, REBUILDING, or COMPLETED epochs can be closed. */
	if (ep->state == CBT_EPOCH_OPEN) {
		return -EINVAL;
	}
	/* A RUNNING rebuild writes the epoch's frozen bitmap and state at completion:
	 * freeing the epoch under it is a use-after-free write. Cancel it first. */
	if (cbt_rebuild_find_active_for_epoch(cbt, epoch_id) != NULL) {
		SPDK_ERRLOG("CBT: epoch_close '%s' refused: rebuild in progress\n", epoch_id);
		return -EBUSY;
	}

	/* CONSUMED deliberately discards the frozen delta, so the caller must prove
	 * the copy happened: the token must name a local rebuild outcome, succeeded
	 * and verified, about the member this epoch was opened for (its UUID), on the
	 * raid under this cbt, and started since then. Without that proof, -EPERM —
	 * never a silent downgrade to PRESERVE. */
	if (mode == CBT_EPOCH_CLOSE_CONSUMED) {
		if (rebuild_token == NULL || rebuild_token[0] == '\0') {
			SPDK_ERRLOG("CBT: epoch_close '%s' mode=consumed refused: no "
				    "rebuild token (-EPERM)\n", epoch_id);
			return -EPERM;
		}
		if (cbt->base_bdev == NULL ||
		    !raid_rebuild_outcome_proves(rebuild_token, spdk_bdev_get_uuid(cbt->base_bdev),
						 ep->stale_backend_id, ep->opened_ticks, &why)) {
			SPDK_ERRLOG("CBT: epoch_close '%s' mode=consumed refused: token "
				    "'%s' does not prove member '%s' in sync since the epoch "
				    "opened: %s (-EPERM)\n", epoch_id, rebuild_token,
				    ep->stale_backend_id,
				    cbt->base_bdev == NULL ? "the base bdev is gone" : why);
			return -EPERM;
		}
		/* The delta is copied to that member. Another that left meanwhile may lack it, or
		 * lose it with its power: it goes with the previous window, at the next rotation. */
		if (ep->frozen_live_consumed) {
			cbt_bitmap_merge(cbt->bitmap_prev, ep->bitmap_frozen, ep->frozen_words);
			cbt->live_since = spdk_max(cbt->live_since, ep->freeze_seq);
		}
		SPDK_NOTICELOG("CBT: epoch_close '%s' CONSUMED under token '%s' — "
			       "frozen delta discarded by certification\n",
			       epoch_id, rebuild_token);
	} else {
		/* Closing must not lose dirty history: a delta exchanged out of the live
		 * bitmap and never proven copied is merged back before it is freed. */
		cbt_epoch_restore_unconsumed_delta(cbt, ep);
	}

	ep->state = CBT_EPOCH_COMPLETED;
	TAILQ_REMOVE(&cbt->epochs, ep, link);
	cbt->epoch_count--;
	free(ep->bitmap_frozen);
	free(ep);

	SPDK_NOTICELOG("CBT: epoch_close '%s' (%s)\n", epoch_id,
		       mode == CBT_EPOCH_CLOSE_CONSUMED ? "consumed" : "preserve");
	return 0;
}

int
bdev_cbt_epoch_invalidate(const char *cbt_name, const char *epoch_id)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	ep = cbt_find_epoch(cbt, epoch_id);
	if (!ep) {
		return -ENOENT;
	}

	/* Invalidating a REBUILDING epoch would make it evictable by the max-epochs
	 * path, freeing the epoch and its frozen bitmap under the RUNNING rebuild.
	 * Cancel the rebuild first. */
	if (cbt_rebuild_find_active_for_epoch(cbt, epoch_id) != NULL) {
		SPDK_ERRLOG("CBT: epoch_invalidate '%s' refused: rebuild in progress "
			    "(cancel it first)\n", epoch_id);
		return -EBUSY;
	}

	ep->state = CBT_EPOCH_INVALID;
	SPDK_WARNLOG("CBT: epoch_invalidate '%s' → full rebuild required\n", epoch_id);
	return 0;
}

int
bdev_cbt_epoch_get_dirty_ranges(const char *cbt_name, const char *epoch_id,
				uint32_t max_ranges,
				struct cbt_dirty_range **out_ranges,
				uint32_t *out_count,
				uint64_t *out_dirty_chunks,
				uint64_t *out_total_chunks,
				uint32_t *out_chunk_size_kb,
				bool *out_truncated)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;
	uint64_t          start, end;
	uint32_t          count = 0;
	uint64_t          dirty = 0;
	bool              truncated = false;
	struct cbt_dirty_range *ranges;
	uint32_t          cap;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	ep = cbt_find_epoch(cbt, epoch_id);
	if (!ep) {
		return -ENOENT;
	}
	if (ep->state != CBT_EPOCH_FROZEN && ep->state != CBT_EPOCH_REBUILDING) {
		return -EINVAL;
	}
	if (!ep->bitmap_frozen) {
		return -EINVAL;
	}

	cap  = max_ranges ? max_ranges : 4096;
	if (cap > CBT_MAX_RANGES_LIMIT) {
		cap = CBT_MAX_RANGES_LIMIT;
	}
	ranges = calloc(cap, sizeof(*ranges));
	if (!ranges) {
		return -ENOMEM;
	}

	/* A range is a run of dirty chunks. */
	for (start = cbt_bitmap_next(ep->bitmap_frozen, ep->frozen_bits, 0, true);
	     start < ep->frozen_bits;
	     start = cbt_bitmap_next(ep->bitmap_frozen, ep->frozen_bits, end, true)) {
		end = cbt_bitmap_next(ep->bitmap_frozen, ep->frozen_bits, start, false);
		dirty += end - start;
		if (count == cap) {
			truncated = true;	/* and still count the rest */
			continue;
		}
		ranges[count].offset_blocks = start * cbt->chunk_size_blocks;
		/* The last chunk may be a short one. */
		ranges[count].length_blocks = spdk_min(end * cbt->chunk_size_blocks,
						       ep->frozen_blocks) - ranges[count].offset_blocks;
		count++;
	}

	*out_ranges       = ranges;
	*out_count        = count;
	*out_dirty_chunks = dirty;
	*out_total_chunks = ep->frozen_bits;
	*out_chunk_size_kb = cbt->chunk_size_kb;
	*out_truncated    = truncated;

	return 0;
}

/* ================================================================== */
/* Partial rebuild — async copy of dirty chunks                       */
/* ================================================================== */

struct cbt_rebuild_ctx;

struct cbt_rebuild_io_slot {
	struct cbt_rebuild_ctx         *ctx;
	/* Queued on the bdev layer after an -ENOMEM; the slot stays in use, and its
	 * I/O counted as outstanding, until it is submitted. */
	struct spdk_bdev_io_wait_entry  io_wait;
	void     *buf;
	uint64_t  chunk_offset_blocks;
	uint64_t  chunk_length_blocks;
	uint64_t  read_start_tsc;
	uint64_t  write_start_tsc;
	bool      in_use;
};

struct cbt_rebuild_ctx {
	struct vbdev_cbt         *cbt;
	struct cbt_epoch         *epoch;
	struct spdk_bdev_desc    *src_desc;
	struct spdk_bdev_desc    *dst_desc;
	/* Lifetime pin: cbt, epoch and bitmap below are BARE pointers into the cbt
	 * vbdev, dereferenced on every chunk, and a base hot-remove frees that vbdev.
	 * This extra descriptor defers the cbt destruct until the rebuild's cleanup
	 * closes it. NULL when src_desc already covers the cbt bdev. */
	struct spdk_bdev_desc    *cbt_pin_desc;
	struct spdk_io_channel   *src_ch;
	struct spdk_io_channel   *dst_ch;

	/* The epoch's frozen bitmap */
	const uint64_t           *bitmap;

	/* Bitmap scan position */
	uint64_t                  current_bit;
	uint64_t                  total_dirty_chunks; /* precomputed for progress */

	/* Progress */
	uint64_t                  chunks_copied;
	uint64_t                  bytes_copied;
	uint64_t                  start_tsc;
	int                       outstanding_ios;
	int                       max_outstanding;

	/* Bandwidth throttle */
	uint64_t                  max_bytes_per_sec;
	uint64_t                  bytes_this_window;
	uint64_t                  window_start_tsc;
	struct spdk_poller       *throttle_poller;
	/* The budget of the current window is spent and work is left: the poller
	 * resumes it. Not an end, whatever is in flight. */
	bool                      throttled;

	/* DMA buffer slots */
	struct cbt_rebuild_io_slot *slots;
	int                       num_slots;

	/* Completion */
	cbt_rebuild_done_cb       cb_fn;
	void                     *cb_arg;
	bool                      aborted;
	bool                      cancelled;  /* graceful cancel (drain, don't abort) */
	bool                      submitting; /* submit_next is on the stack */
	bool                      finishing;  /* the terminal path has begun, once */
	int                       error;

	/* ── Async model (Phase 2) ── */
	char                      rebuild_id[CBT_REBUILD_ID_MAX];
	enum cbt_rebuild_state    state;
	uint64_t                  completion_tsc;  /* TSC when finished (for GC) */
	struct cbt_rebuild_result final_result;    /* stored for get_status queries */
	TAILQ_ENTRY(cbt_rebuild_ctx) registry_link;

	/* ── Instrumentation counters ── */
	uint64_t                  submit_calls;
	uint64_t                  submit_no_slot;
	uint64_t                  submit_throttled;
	uint64_t                  total_read_tsc;
	uint64_t                  total_write_tsc;
	uint64_t                  max_read_tsc;
	uint64_t                  max_write_tsc;
	uint64_t                  qd_sum;
	uint64_t                  qd_samples;
	uint64_t                  ios_coalesced;
	uint64_t                  ios_copied;
};

/* ── Global rebuild registry ── */
static TAILQ_HEAD(cbt_rebuild_registry_head, cbt_rebuild_ctx) g_rebuild_registry =
	TAILQ_HEAD_INITIALIZER(g_rebuild_registry);
static uint64_t g_rebuild_id_counter = 0;
static struct spdk_poller *g_rebuild_gc_poller = NULL;

static struct cbt_rebuild_ctx *
cbt_rebuild_find_by_id(const char *rebuild_id)
{
	struct cbt_rebuild_ctx *ctx;
	TAILQ_FOREACH(ctx, &g_rebuild_registry, registry_link) {
		if (strcmp(ctx->rebuild_id, rebuild_id) == 0) {
			return ctx;
		}
	}
	return NULL;
}

/* Matches on the cbt node too: two cbt vbdevs may legitimately use the same
 * epoch_id, and an id-only match would make them block each other. */
static struct cbt_rebuild_ctx *
cbt_rebuild_find_active_for_epoch(const struct vbdev_cbt *cbt, const char *epoch_id)
{
	struct cbt_rebuild_ctx *ctx;
	TAILQ_FOREACH(ctx, &g_rebuild_registry, registry_link) {
		if (ctx->state == CBT_REBUILD_RUNNING && ctx->cbt == cbt &&
		    strcmp(ctx->epoch->epoch_id, epoch_id) == 0) {
			return ctx;
		}
	}
	return NULL;
}

static void
cbt_rebuild_registry_cleanup(struct cbt_rebuild_ctx *ctx)
{
	if (ctx->src_ch) {
		spdk_put_io_channel(ctx->src_ch);
	}
	if (ctx->dst_ch) {
		spdk_put_io_channel(ctx->dst_ch);
	}
	if (ctx->src_desc) {
		spdk_bdev_close(ctx->src_desc);
	}
	if (ctx->dst_desc) {
		spdk_bdev_close(ctx->dst_desc);
	}
	if (ctx->cbt_pin_desc) {
		/* Releasing the lifetime pin lets a cbt destruct deferred by a hot-remove
		 * proceed (see cbt_pin_desc). */
		spdk_bdev_close(ctx->cbt_pin_desc);
		ctx->cbt_pin_desc = NULL;
	}
	for (int i = 0; i < ctx->num_slots; i++) {
		if (ctx->slots[i].buf) {
			spdk_dma_free(ctx->slots[i].buf);
		}
	}
	free(ctx->slots);
	ctx->slots = NULL;
}

static int
cbt_rebuild_gc_poller_fn(void *arg)
{
	struct cbt_rebuild_ctx *ctx, *tmp;
	uint64_t now = spdk_get_ticks();
	uint64_t gc_tsc = (uint64_t)CBT_REBUILD_GC_DELAY_US *
			  spdk_get_ticks_hz() / 1000000;
	bool any_removed = false;

	TAILQ_FOREACH_SAFE(ctx, &g_rebuild_registry, registry_link, tmp) {
		if (ctx->state == CBT_REBUILD_RUNNING) {
			continue;
		}
		if (now - ctx->completion_tsc > gc_tsc) {
			TAILQ_REMOVE(&g_rebuild_registry, ctx, registry_link);
			free(ctx);
			any_removed = true;
		}
	}

	(void)any_removed;
	return SPDK_POLLER_IDLE;
}

static void cbt_rebuild_submit_next(struct cbt_rebuild_ctx *ctx);
static void cbt_rebuild_finish(struct cbt_rebuild_ctx *ctx);

static uint64_t
cbt_get_tsc_hz(void)
{
	return spdk_get_ticks_hz();
}

static struct cbt_rebuild_io_slot *
cbt_rebuild_get_free_slot(struct cbt_rebuild_ctx *ctx)
{
	for (int i = 0; i < ctx->num_slots; i++) {
		if (!ctx->slots[i].in_use) {
			return &ctx->slots[i];
		}
	}
	return NULL;
}

static void
cbt_rebuild_base_event_cb(enum spdk_bdev_event_type type,
			  struct spdk_bdev *bdev, void *event_ctx)
{
	struct cbt_rebuild_ctx *ctx = event_ctx;

	/* A REMOVE of the source, the target or the pinned cbt bdev aborts the
	 * rebuild: the flag stops it at the next chunk boundary, in-flight I/O drains,
	 * and the terminal path closes every descriptor including the lifetime pin.
	 * Set it explicitly — with no I/O in flight, waiting for one to fail stalls. */
	if (type == SPDK_BDEV_EVENT_REMOVE && ctx != NULL &&
	    ctx->state == CBT_REBUILD_RUNNING) {
		SPDK_WARNLOG("CBT rebuild: bdev '%s' removed — aborting\n",
			     spdk_bdev_get_name(bdev));
		ctx->aborted = true;
	}
}

/* Maximum number of chunks coalesced into one I/O: with the default 64 KB chunk
 * this caps a rebuild I/O at 1 MiB, which suits NVMe-oF TCP. */
#define CBT_REBUILD_MAX_COALESCE_CHUNKS  16

#define CBT_REBUILD_THROTTLE_PERIOD_US   100000

/* Find the next contiguous run of dirty bits starting from ctx->current_bit.
 * Returns the starting bit and the run length (in chunks), up to max_chunks.
 * Returns false if no more dirty bits. */
static bool
cbt_rebuild_find_next_dirty_run(struct cbt_rebuild_ctx *ctx,
				uint64_t *out_start_bit, uint64_t *out_run_len)
{
	uint64_t total = ctx->epoch->frozen_bits;
	uint64_t start, end;

	start = cbt_bitmap_next(ctx->bitmap, total, ctx->current_bit, true);
	if (start == total) {
		ctx->current_bit = total;
		return false;
	}
	end = cbt_bitmap_next(ctx->bitmap, spdk_min(total, start + CBT_REBUILD_MAX_COALESCE_CHUNKS),
			      start, false);
	ctx->current_bit = end;

	*out_start_bit = start;
	*out_run_len = end - start;
	return true;
}

/* The I/O of a slot is over: written, failed, or not worth submitting any more. */
static void
cbt_rebuild_slot_done(struct cbt_rebuild_io_slot *slot, int error)
{
	struct cbt_rebuild_ctx *ctx = slot->ctx;

	if (error != 0) {
		ctx->error = error;
		ctx->aborted = true;
	}
	slot->in_use = false;
	ctx->outstanding_ios--;
	cbt_rebuild_submit_next(ctx);
}

/* Run fn(slot) when the bdev layer has a bdev_io to give. */
static void
cbt_rebuild_slot_wait(struct cbt_rebuild_io_slot *slot, struct spdk_bdev_desc *desc,
		      struct spdk_io_channel *ch, spdk_bdev_io_wait_cb fn)
{
	int rc;

	slot->io_wait.bdev = spdk_bdev_desc_get_bdev(desc);
	slot->io_wait.cb_fn = fn;
	slot->io_wait.cb_arg = slot;
	rc = spdk_bdev_queue_io_wait(slot->io_wait.bdev, ch, &slot->io_wait);
	if (rc != 0) {
		cbt_rebuild_slot_done(slot, rc);
	}
}

static void
cbt_rebuild_write_cb(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct cbt_rebuild_io_slot *slot = cb_arg;
	struct cbt_rebuild_ctx *ctx = slot->ctx;

	spdk_bdev_free_io(bdev_io);

	if (success) {
		uint64_t write_tsc = spdk_get_ticks() - slot->write_start_tsc;
		ctx->total_write_tsc += write_tsc;
		if (write_tsc > ctx->max_write_tsc) {
			ctx->max_write_tsc = write_tsc;
		}

		ctx->ios_copied++;
		/* The last chunk of the device may be a short one. */
		ctx->chunks_copied += SPDK_CEIL_DIV(slot->chunk_length_blocks,
						    ctx->cbt->chunk_size_blocks);
		ctx->bytes_copied += slot->chunk_length_blocks *
				     ctx->cbt->cbt_bdev.blocklen;
	}
	cbt_rebuild_slot_done(slot, success ? 0 : -EIO);
}

static void
cbt_rebuild_slot_write(void *arg)
{
	struct cbt_rebuild_io_slot *slot = arg;
	struct cbt_rebuild_ctx *ctx = slot->ctx;
	int rc;

	if (ctx->aborted || ctx->cancelled) {
		cbt_rebuild_slot_done(slot, 0);
		return;
	}
	slot->write_start_tsc = spdk_get_ticks();
	/* In bytes: the target may have another block size. */
	rc = spdk_bdev_write(ctx->dst_desc, ctx->dst_ch, slot->buf,
			     slot->chunk_offset_blocks * ctx->cbt->cbt_bdev.blocklen,
			     slot->chunk_length_blocks * ctx->cbt->cbt_bdev.blocklen,
			     cbt_rebuild_write_cb, slot);
	if (rc == -ENOMEM) {
		cbt_rebuild_slot_wait(slot, ctx->dst_desc, ctx->dst_ch, cbt_rebuild_slot_write);
	} else if (rc != 0) {
		cbt_rebuild_slot_done(slot, rc);
	}
}

static void
cbt_rebuild_read_cb(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct cbt_rebuild_io_slot *slot = cb_arg;
	struct cbt_rebuild_ctx *ctx = slot->ctx;
	uint64_t read_tsc = spdk_get_ticks() - slot->read_start_tsc;

	spdk_bdev_free_io(bdev_io);

	if (!success) {
		cbt_rebuild_slot_done(slot, -EIO);
		return;
	}

	ctx->total_read_tsc += read_tsc;
	if (read_tsc > ctx->max_read_tsc) {
		ctx->max_read_tsc = read_tsc;
	}
	cbt_rebuild_slot_write(slot);
}

static void
cbt_rebuild_slot_read(void *arg)
{
	struct cbt_rebuild_io_slot *slot = arg;
	struct cbt_rebuild_ctx *ctx = slot->ctx;
	int rc;

	if (ctx->aborted || ctx->cancelled) {
		cbt_rebuild_slot_done(slot, 0);
		return;
	}
	slot->read_start_tsc = spdk_get_ticks();
	rc = spdk_bdev_read(ctx->src_desc, ctx->src_ch, slot->buf,
			    slot->chunk_offset_blocks * ctx->cbt->cbt_bdev.blocklen,
			    slot->chunk_length_blocks * ctx->cbt->cbt_bdev.blocklen,
			    cbt_rebuild_read_cb, slot);
	if (rc == -ENOMEM) {
		cbt_rebuild_slot_wait(slot, ctx->src_desc, ctx->src_ch, cbt_rebuild_slot_read);
	} else if (rc != 0) {
		cbt_rebuild_slot_done(slot, rc);
	}
}

static int
cbt_rebuild_throttle_poller_fn(void *arg)
{
	struct cbt_rebuild_ctx *ctx = arg;
	uint64_t now = spdk_get_ticks();
	bool new_window = now - ctx->window_start_tsc >= cbt_get_tsc_hz();

	/* The bandwidth budget is per one-second window. */
	if (new_window) {
		ctx->bytes_this_window = 0;
		ctx->window_start_tsc = now;
	}
	/* Nothing may be in flight to notice a cancel or a hot-remove: a throttled
	 * rebuild is stopped from here, without waiting for its next window. */
	if (ctx->throttled && (new_window || ctx->aborted || ctx->cancelled)) {
		/* May end the rebuild and free ctx: do not dereference it afterwards. */
		cbt_rebuild_submit_next(ctx);
		return SPDK_POLLER_BUSY;
	}
	return SPDK_POLLER_IDLE;
}

/* Fill the pipeline, or end the rebuild: called at the start, on every completion and,
 * while throttled, by the poller. The rebuild is over when nothing is in flight and
 * nothing is left to submit, or it was told to stop. */
static void
cbt_rebuild_submit_next(struct cbt_rebuild_ctx *ctx)
{
	struct cbt_rebuild_io_slot *slot;
	uint64_t start_bit, run_len, offset_blocks, length_blocks;

	/* A slot that fails at submission comes back here from the loop below: the
	 * loop goes on, and ends the rebuild itself. */
	if (ctx->submitting) {
		return;
	}
	ctx->submitting = true;
	ctx->submit_calls++;
	ctx->qd_sum += (uint64_t)ctx->outstanding_ios;
	ctx->qd_samples++;
	ctx->throttled = false;

	while (!ctx->aborted && !ctx->cancelled &&
	       ctx->outstanding_ios < ctx->max_outstanding) {
		if (ctx->max_bytes_per_sec > 0 &&
		    ctx->bytes_this_window >= ctx->max_bytes_per_sec) {
			ctx->throttled = true;
			ctx->submit_throttled++;
			/* The limit may have been set on a rebuild started without one. */
			if (ctx->throttle_poller == NULL) {
				ctx->throttle_poller = SPDK_POLLER_REGISTER(
						cbt_rebuild_throttle_poller_fn, ctx,
						CBT_REBUILD_THROTTLE_PERIOD_US);
				if (ctx->throttle_poller == NULL) {
					/* Nothing would ever run it again, a cancel included. */
					ctx->error = -ENOMEM;
					ctx->aborted = true;
					break;
				}
			}
			ctx->submitting = false;
			return;
		}

		slot = cbt_rebuild_get_free_slot(ctx);
		if (!slot) {
			ctx->submit_no_slot++;
			break;
		}

		if (!cbt_rebuild_find_next_dirty_run(ctx, &start_bit, &run_len)) {
			break;
		}
		offset_blocks = start_bit * ctx->cbt->chunk_size_blocks;
		length_blocks = run_len * ctx->cbt->chunk_size_blocks;
		/* Clamp to device size. */
		if (offset_blocks + length_blocks > ctx->epoch->frozen_blocks) {
			length_blocks = ctx->epoch->frozen_blocks - offset_blocks;
		}
		ctx->ios_coalesced += run_len - 1;

		slot->in_use = true;
		slot->chunk_offset_blocks = offset_blocks;
		slot->chunk_length_blocks = length_blocks;
		ctx->outstanding_ios++;
		ctx->bytes_this_window += length_blocks * ctx->cbt->cbt_bdev.blocklen;
		cbt_rebuild_slot_read(slot);
	}
	ctx->submitting = false;

	if (ctx->outstanding_ios == 0) {
		cbt_rebuild_finish(ctx);
	}
}

static void cbt_rebuild_finalize(struct cbt_rebuild_ctx *ctx);

static void
cbt_rebuild_flush_cb(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	struct cbt_rebuild_ctx *ctx = cb_arg;

	spdk_bdev_free_io(bdev_io);
	if (!success) {
		SPDK_ERRLOG("CBT rebuild: target flush failed — member NOT durably synced\n");
		ctx->error = -EIO;
		ctx->aborted = true;
	}
	cbt_rebuild_finalize(ctx);
}

/* Once every chunk write has landed, FLUSH the target before declaring the
 * rebuild COMPLETED: otherwise the copied chunks may sit in a volatile write
 * cache and a power cut leaves a member the control-plane believes synced. */
static void
cbt_rebuild_finish(struct cbt_rebuild_ctx *ctx)
{
	assert(!ctx->finishing);
	ctx->finishing = true;
	/* The flush below is in flight for a while: the poller must not find a rebuild
	 * to resume meanwhile. */
	spdk_poller_unregister(&ctx->throttle_poller);

	/* No flush on an aborted run: it must reach finalize with error == 0 so it
	 * classifies ABORTED (resumable) rather than FAILED, and durability of a
	 * partial copy is moot since the resume re-copies the merged-back delta. */
	if (ctx->error == 0 && !ctx->cancelled && !ctx->aborted &&
	    ctx->chunks_copied > 0 &&
	    ctx->dst_desc != NULL && ctx->dst_ch != NULL) {
		struct spdk_bdev *dst = spdk_bdev_desc_get_bdev(ctx->dst_desc);

		if (spdk_bdev_io_type_supported(dst, SPDK_BDEV_IO_TYPE_FLUSH)) {
			int rc = spdk_bdev_flush_blocks(ctx->dst_desc, ctx->dst_ch, 0,
							spdk_bdev_get_num_blocks(dst),
							cbt_rebuild_flush_cb, ctx);
			if (rc == 0) {
				return;	/* finalize from the flush callback */
			}
			SPDK_ERRLOG("CBT rebuild: target flush submit failed rc=%d\n", rc);
			ctx->error = rc;
			ctx->aborted = true;
		}
		/* No FLUSH support ⇒ no volatile cache to drain — fall through. */
	}
	cbt_rebuild_finalize(ctx);
}

static void
cbt_rebuild_finalize(struct cbt_rebuild_ctx *ctx)
{
	struct cbt_rebuild_result result = {0};
	uint64_t elapsed_tsc = spdk_get_ticks() - ctx->start_tsc;
	uint64_t hz = cbt_get_tsc_hz();
	uint64_t avg_read_us, avg_write_us, max_read_us, max_write_us, avg_qd;
	uint64_t new_dirty;

	if (ctx->error == 0 && !ctx->cancelled && !ctx->aborted && ctx->epoch->truncated) {
		/* The base bdev grew meanwhile: every chunk of the delta is copied, and the
		 * delta is not everything the target lacks. */
		ctx->error = -ERANGE;
	}

	result.chunks_copied = ctx->chunks_copied;
	result.bytes_copied = ctx->bytes_copied;
	result.duration_ms = elapsed_tsc * 1000 / hz;
	result.error = ctx->error;
	/* An ABORTED rebuild is neither a success nor a plain I/O error: it must NOT
	 * report completed, or the control-plane treats a partially copied member as
	 * fully synced. */
	result.completed = (ctx->error == 0 && !ctx->cancelled && !ctx->aborted);

	/* ── Instrumentation report ── */
	avg_read_us = ctx->ios_copied ?
		(ctx->total_read_tsc * 1000000 / hz) / ctx->ios_copied : 0;
	avg_write_us = ctx->ios_copied ?
		(ctx->total_write_tsc * 1000000 / hz) / ctx->ios_copied : 0;
	max_read_us = ctx->max_read_tsc * 1000000 / hz;
	max_write_us = ctx->max_write_tsc * 1000000 / hz;
	avg_qd = ctx->qd_samples ? ctx->qd_sum / ctx->qd_samples : 0;

	SPDK_NOTICELOG("CBT rebuild stats: duration=%lums chunks=%lu bytes=%lu MiB\n",
		       (unsigned long)result.duration_ms,
		       (unsigned long)result.chunks_copied,
		       (unsigned long)(result.bytes_copied >> 20));
	SPDK_NOTICELOG("  read_latency:  avg=%luus max=%luus\n",
		       (unsigned long)avg_read_us, (unsigned long)max_read_us);
	SPDK_NOTICELOG("  write_latency: avg=%luus max=%luus\n",
		       (unsigned long)avg_write_us, (unsigned long)max_write_us);
	SPDK_NOTICELOG("  pipeline: avg_qd=%lu submit_calls=%lu no_slot=%lu throttled=%lu\n",
		       (unsigned long)avg_qd,
		       (unsigned long)ctx->submit_calls,
		       (unsigned long)ctx->submit_no_slot,
		       (unsigned long)ctx->submit_throttled);
	SPDK_NOTICELOG("  ios_coalesced=%lu throughput=%lu MiB/s\n",
		       (unsigned long)ctx->ios_coalesced,
		       result.duration_ms ?
		       (unsigned long)(result.bytes_copied / 1024 / 1024 * 1000 /
				       result.duration_ms) : 0);

	if (result.completed && ctx->epoch->frozen_bits > 0) {
		/* Every chunk of the exchanged delta is now proven copied. Clear the flag
		 * before the copy below repurposes the buffer as a residual snapshot of
		 * the live bitmap, so a later discard does not merge stale bits back. */
		if (ctx->epoch->frozen_live_consumed) {
			ctx->cbt->live_since = spdk_max(ctx->cbt->live_since, ctx->epoch->freeze_seq);
			/* The members were not flushed: one may lose with its power what is
			 * forgotten here, until a rotation or a reset flushes them. */
			ctx->cbt->complete_since = UINT64_MAX;
		}
		ctx->epoch->frozen_live_consumed = false;
		ctx->epoch->covers_since = UINT64_MAX;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		cbt_bitmap_copy(ctx->epoch->bitmap_frozen, ctx->cbt->bitmap,
				ctx->epoch->frozen_words);
		new_dirty = cbt_bitmap_count(ctx->epoch->bitmap_frozen, ctx->epoch->frozen_words);
		result.residual_dirty_ratio = (double)new_dirty / (double)ctx->epoch->frozen_bits;
	}

	/* A finished rebuild deliberately LEAVES the epoch in REBUILDING; only close
	 * takes it out. The generation-takeover guard relies on this. */
	if (ctx->epoch->state == CBT_EPOCH_FROZEN) {
		ctx->epoch->state = CBT_EPOCH_REBUILDING;
	}

	cbt_rebuild_registry_cleanup(ctx);

	/* Order matters: an I/O failure sets BOTH error and aborted, so error is
	 * tested first and maps to FAILED; a hot-remove abort sets only aborted and
	 * maps to ABORTED. Neither is COMPLETED. */
	if (ctx->cancelled) {
		ctx->state = CBT_REBUILD_CANCELLED;
	} else if (ctx->error != 0) {
		ctx->state = CBT_REBUILD_FAILED;
	} else if (ctx->aborted) {
		ctx->state = CBT_REBUILD_ABORTED;
	} else {
		ctx->state = CBT_REBUILD_COMPLETED;
	}
	ctx->final_result = result;
	ctx->completion_tsc = spdk_get_ticks();

	if (ctx->cb_fn) {
		ctx->cb_fn(ctx->cb_arg, &result);
	}

	/* Legacy path (no rebuild_id): free the context now. An async context stays
	 * in the registry to answer get_status until the GC poller reclaims it. */
	if (ctx->rebuild_id[0] == '\0') {
		TAILQ_REMOVE(&g_rebuild_registry, ctx, registry_link);
		free(ctx);
	}
}

/* Shared engine for the legacy (deferred-response) and async (rebuild_id) paths.
 * rebuild_id is stamped on the context BEFORE the first I/O: a zero-dirty bitmap
 * finishes synchronously, so a context tagged after return would already be gone
 * and get_rebuild_status would answer -ENOENT forever. */
static int
cbt_rebuild_start(const char *cbt_name, const char *epoch_id,
		  const char *target_bdev_name,
		  const char *source_bdev_name,
		  uint64_t max_bw_mb_sec, uint32_t queue_depth, const char *rebuild_id,
		  cbt_rebuild_done_cb cb_fn, void *cb_arg)
{
	struct vbdev_cbt *cbt;
	struct cbt_epoch *ep;
	struct cbt_rebuild_ctx *ctx;
	const char *src_name;
	uint64_t chunk_bytes;
	int rc;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	cbt = cbt_find_by_name(cbt_name);
	if (!cbt) {
		return -ENODEV;
	}

	ep = cbt_find_epoch(cbt, epoch_id);
	if (!ep) {
		return -ENOENT;
	}
	if (ep->state != CBT_EPOCH_FROZEN && ep->state != CBT_EPOCH_REBUILDING) {
		return -EINVAL;
	}
	if (!ep->bitmap_frozen) {
		return -EINVAL;
	}
	if (ep->truncated) {
		SPDK_ERRLOG("CBT: rebuild of epoch '%s' refused: the base bdev grew, its delta "
			    "does not cover the device — full rebuild required\n", epoch_id);
		return -ERANGE;
	}
	/* One rebuild per (cbt, epoch): two concurrent rebuilds would share
	 * ep->bitmap_frozen. */
	if (cbt_rebuild_find_active_for_epoch(cbt, epoch_id) != NULL) {
		return -EBUSY;
	}

	if (queue_depth == 0) {
		queue_depth = CBT_REBUILD_DEFAULT_QD;
	}
	if (queue_depth > CBT_REBUILD_MAX_QD) {
		queue_depth = CBT_REBUILD_MAX_QD;
	}

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		return -ENOMEM;
	}

	ctx->cbt = cbt;
	ctx->epoch = ep;
	ctx->max_outstanding = (int)queue_depth;
	ctx->num_slots = (int)queue_depth;
	ctx->max_bytes_per_sec = max_bw_mb_sec * 1024 * 1024;
	ctx->cb_fn = cb_fn;
	ctx->cb_arg = cb_arg;
	ctx->start_tsc = spdk_get_ticks();
	ctx->window_start_tsc = ctx->start_tsc;
	ctx->bitmap = ep->bitmap_frozen;
	if (rebuild_id != NULL) {
		/* Stamp the id now: a synchronous finish must already see it. */
		snprintf(ctx->rebuild_id, sizeof(ctx->rebuild_id), "%s", rebuild_id);
	}

	/* Without a source override, reads go through the CBT bdev itself. */
	src_name = source_bdev_name ? source_bdev_name :
		   spdk_bdev_get_name(&cbt->cbt_bdev);
	rc = spdk_bdev_open_ext(src_name, false,
				cbt_rebuild_base_event_cb, ctx, &ctx->src_desc);
	if (rc != 0) {
		free(ctx);
		return rc;
	}

	/* Pin the cbt vbdev for the whole rebuild (see cbt_pin_desc). When the read
	 * source IS the cbt bdev, src_desc already pins it — only a source override
	 * needs a dedicated descriptor. */
	if (strcmp(src_name, spdk_bdev_get_name(&cbt->cbt_bdev)) != 0) {
		rc = spdk_bdev_open_ext(spdk_bdev_get_name(&cbt->cbt_bdev), false,
					cbt_rebuild_base_event_cb, ctx, &ctx->cbt_pin_desc);
		if (rc != 0) {
			spdk_bdev_close(ctx->src_desc);
			free(ctx);
			return rc;
		}
	}

	rc = spdk_bdev_open_ext(target_bdev_name, true,
				cbt_rebuild_base_event_cb, ctx, &ctx->dst_desc);
	if (rc != 0) {
		if (ctx->cbt_pin_desc) spdk_bdev_close(ctx->cbt_pin_desc);
		spdk_bdev_close(ctx->src_desc);
		free(ctx);
		return rc;
	}

	ctx->src_ch = spdk_bdev_get_io_channel(ctx->src_desc);
	ctx->dst_ch = spdk_bdev_get_io_channel(ctx->dst_desc);
	if (!ctx->src_ch || !ctx->dst_ch) {
		if (ctx->src_ch) spdk_put_io_channel(ctx->src_ch);
		if (ctx->dst_ch) spdk_put_io_channel(ctx->dst_ch);
		if (ctx->cbt_pin_desc) spdk_bdev_close(ctx->cbt_pin_desc);
		spdk_bdev_close(ctx->src_desc);
		spdk_bdev_close(ctx->dst_desc);
		free(ctx);
		return -ENOMEM;
	}

	/* Each DMA slot must hold a fully coalesced I/O, so it is sized for
	 * CBT_REBUILD_MAX_COALESCE_CHUNKS chunks. */
	chunk_bytes = (uint64_t)cbt->chunk_size_blocks * cbt->cbt_bdev.blocklen *
		      CBT_REBUILD_MAX_COALESCE_CHUNKS;
	ctx->slots = calloc((size_t)ctx->num_slots, sizeof(*ctx->slots));
	if (!ctx->slots) {
		spdk_put_io_channel(ctx->src_ch);
		spdk_put_io_channel(ctx->dst_ch);
		if (ctx->cbt_pin_desc) spdk_bdev_close(ctx->cbt_pin_desc);
		spdk_bdev_close(ctx->src_desc);
		spdk_bdev_close(ctx->dst_desc);
		free(ctx);
		return -ENOMEM;
	}

	for (int i = 0; i < ctx->num_slots; i++) {
		ctx->slots[i].ctx = ctx;
		ctx->slots[i].buf = spdk_dma_malloc(chunk_bytes, 4096, NULL);
		if (!ctx->slots[i].buf) {
			for (int j = 0; j < i; j++) {
				spdk_dma_free(ctx->slots[j].buf);
			}
			free(ctx->slots);
			spdk_put_io_channel(ctx->src_ch);
			spdk_put_io_channel(ctx->dst_ch);
			if (ctx->cbt_pin_desc) spdk_bdev_close(ctx->cbt_pin_desc);
			spdk_bdev_close(ctx->src_desc);
			spdk_bdev_close(ctx->dst_desc);
			free(ctx);
			return -ENOMEM;
		}
	}

	/* Precompute total dirty chunks for progress reporting. */
	ctx->total_dirty_chunks = cbt_bitmap_count(ep->bitmap_frozen, ep->frozen_words);

	ctx->state = CBT_REBUILD_RUNNING;
	TAILQ_INSERT_TAIL(&g_rebuild_registry, ctx, registry_link);

	/* Start GC poller on first use. */
	if (!g_rebuild_gc_poller) {
		g_rebuild_gc_poller = SPDK_POLLER_REGISTER(
			cbt_rebuild_gc_poller_fn, NULL, 10000000); /* 10s */
	}

	SPDK_NOTICELOG("CBT: rebuild started for '%s' epoch '%s' → '%s' "
		       "(id=%s, qd=%d, bw_limit=%lu MB/s, coalesce=%d chunks/io)\n",
		       cbt_name, epoch_id, target_bdev_name,
		       rebuild_id != NULL ? rebuild_id : "-",
		       ctx->max_outstanding,
		       (unsigned long)max_bw_mb_sec,
		       CBT_REBUILD_MAX_COALESCE_CHUNKS);

	cbt_rebuild_submit_next(ctx);
	return 0;
}

int
bdev_cbt_partial_rebuild(const char *cbt_name, const char *epoch_id,
			 const char *target_bdev_name,
			 const char *source_bdev_name,
			 uint64_t max_bw_mb_sec, uint32_t queue_depth,
			 cbt_rebuild_done_cb cb_fn, void *cb_arg)
{
	return cbt_rebuild_start(cbt_name, epoch_id, target_bdev_name, source_bdev_name,
				 max_bw_mb_sec, queue_depth, NULL, cb_fn, cb_arg);
}

/* ================================================================== */
/* Async rebuild API (Phase 2)                                        */
/* ================================================================== */

int
bdev_cbt_start_rebuild(const char *cbt_name, const char *epoch_id,
		       const char *target_bdev_name,
		       const char *source_bdev_name,
		       uint64_t max_bw_mb_sec, uint32_t queue_depth,
		       char *out_rebuild_id)
{
	uint64_t id;
	int rc;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	/* Generate the id FIRST: the engine stamps it on the context before any I/O,
	 * so even a synchronous finish (zero dirty chunks) leaves a queryable entry. */
	id = ++g_rebuild_id_counter;
	snprintf(out_rebuild_id, CBT_REBUILD_ID_MAX, "rebuild-%lu", (unsigned long)id);

	rc = cbt_rebuild_start(cbt_name, epoch_id, target_bdev_name,
			       source_bdev_name, max_bw_mb_sec,
			       queue_depth, out_rebuild_id, NULL, NULL);
	if (rc != 0) {
		/* No rebuild was created: clear the pre-stamped id so a caller that
		 * ignores rc cannot query or persist a phantom one. */
		out_rebuild_id[0] = '\0';
		return rc;
	}
	return 0;
}

int
bdev_cbt_get_rebuild_status(const char *rebuild_id,
			    struct cbt_rebuild_status *out_status)
{
	struct cbt_rebuild_ctx *ctx;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	ctx = cbt_rebuild_find_by_id(rebuild_id);
	if (!ctx) {
		return -ENOENT;
	}

	out_status->state = ctx->state;
	out_status->chunks_copied = ctx->chunks_copied;
	out_status->total_chunks = ctx->total_dirty_chunks;
	out_status->bytes_copied = ctx->bytes_copied;

	if (ctx->state == CBT_REBUILD_RUNNING) {
		uint64_t elapsed_tsc = spdk_get_ticks() - ctx->start_tsc;
		out_status->duration_ms = elapsed_tsc * 1000 / cbt_get_tsc_hz();
	} else {
		/* Freeze duration at completion time. */
		out_status->duration_ms = ctx->final_result.duration_ms;
	}

	if (ctx->state != CBT_REBUILD_RUNNING) {
		out_status->residual_dirty_ratio = ctx->final_result.residual_dirty_ratio;
	} else {
		out_status->residual_dirty_ratio = 0.0;
	}
	out_status->error = ctx->error;

	return 0;
}

int
bdev_cbt_update_rebuild_options(const char *rebuild_id,
				uint64_t max_bw_mb_sec,
				uint32_t queue_depth)
{
	struct cbt_rebuild_ctx *ctx;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	ctx = cbt_rebuild_find_by_id(rebuild_id);
	if (!ctx) {
		return -ENOENT;
	}
	if (ctx->state != CBT_REBUILD_RUNNING) {
		return -EINVAL;
	}

	/* Limit in MB/s; 0 means "omitted", so no change — unlimited is expressed by
	 * a very large value. Takes effect at the next window reset. */
	if (max_bw_mb_sec > 0) {
		ctx->max_bytes_per_sec = max_bw_mb_sec * 1024 * 1024;
	}

	/* 0 means "omitted", so no change. Takes effect immediately in submit_next. */
	if (queue_depth > 0 && queue_depth <= CBT_REBUILD_MAX_QD) {
		ctx->max_outstanding = (int)queue_depth;
	}

	SPDK_NOTICELOG("CBT: rebuild '%s' options updated: bw=%lu MB/s qd=%d\n",
		       rebuild_id, (unsigned long)max_bw_mb_sec,
		       ctx->max_outstanding);
	return 0;
}

int
bdev_cbt_cancel_rebuild(const char *rebuild_id, uint64_t *out_chunks_copied)
{
	struct cbt_rebuild_ctx *ctx;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	ctx = cbt_rebuild_find_by_id(rebuild_id);
	if (!ctx) {
		return -ENOENT;
	}
	if (ctx->state != CBT_REBUILD_RUNNING) {
		return -EINVAL;
	}

	/* submit_next stops issuing new I/Os; the in-flight ones complete normally
	 * and the last completion runs the terminal path, or the throttle poller when
	 * nothing is in flight. */
	ctx->cancelled = true;
	*out_chunks_copied = ctx->chunks_copied;

	SPDK_NOTICELOG("CBT: rebuild '%s' cancelled (chunks_copied=%lu)\n",
		       rebuild_id, (unsigned long)ctx->chunks_copied);
	return 0;
}

/* ================================================================== */
/* Public API: history                                                */
/* ================================================================== */

/* A reset or a rotation: the marks it is to forget may be those of writes that a member still has
 * in a volatile cache, and loses with its power. The base is flushed first, and what the member
 * lost would be in no epoch otherwise. */
struct cbt_forget_ctx {
	struct vbdev_cbt	*cbt;
	/* Keeps the cbt until the flush has ended. */
	struct spdk_bdev_desc	*pin;
	struct spdk_io_channel	*base_ch;
	bool			rotate;
	uint64_t		live_since;
	cbt_forget_cb		cb_fn;
	void			*cb_arg;
};

static void
cbt_forget_done(struct cbt_forget_ctx *ctx, int rc)
{
	struct vbdev_cbt *cbt = ctx->cbt;

	/* An epoch opened meanwhile took the marks back, and may have ended since. */
	if (rc == 0 && (cbt_any_epoch_open(cbt) || cbt->live_since != ctx->live_since)) {
		rc = -EBUSY;
	}
	if (rc == 0) {
		memset(cbt->bitmap_prev, 0, cbt->bitmap_words * sizeof(*cbt->bitmap_prev));
		/* Now, not when the marks that go were made: the flush was not of the members that
		 * left before it, and they may have lost those writes with their power. */
		cbt->complete_since = ++g_freeze_seq;
		if (ctx->rotate) {
			cbt_bitmap_take(cbt->bitmap_prev, cbt->bitmap, cbt->bitmap_words);
			cbt->live_since = ++g_freeze_seq;
			cbt->rotated_at = spdk_get_ticks();
		}
	}
	if (ctx->base_ch != NULL) {
		spdk_put_io_channel(ctx->base_ch);
	}
	if (ctx->pin != NULL) {
		spdk_bdev_close(ctx->pin);
	}
	ctx->cb_fn(ctx->cb_arg, rc);
	free(ctx);
}

static void
cbt_forget_flushed(struct spdk_bdev_io *bdev_io, bool success, void *cb_arg)
{
	spdk_bdev_free_io(bdev_io);
	cbt_forget_done(cb_arg, success ? 0 : -EIO);
}

static void
cbt_forget_event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *event_ctx)
{
	/* A cbt that goes waits for the end of the flush. */
}

static void
cbt_forget(struct vbdev_cbt *cbt, bool rotate, cbt_forget_cb cb_fn, void *cb_arg)
{
	struct cbt_forget_ctx *ctx;
	int rc;

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL) {
		cb_fn(cb_arg, -ENOMEM);
		return;
	}
	ctx->cbt = cbt;
	ctx->rotate = rotate;
	ctx->cb_fn = cb_fn;
	ctx->cb_arg = cb_arg;
	if (!rotate) {
		/* The marks up to here go, not those made during the flush. */
		cbt_bitmap_take(cbt->bitmap_prev, cbt->bitmap, cbt->bitmap_words);
		cbt->live_since = ++g_freeze_seq;
	}
	ctx->live_since = cbt->live_since;

	/* No FLUSH support: no volatile cache to drain. */
	if (!spdk_bdev_io_type_supported(cbt->base_bdev, SPDK_BDEV_IO_TYPE_FLUSH)) {
		cbt_forget_done(ctx, 0);
		return;
	}
	rc = spdk_bdev_open_ext(spdk_bdev_get_name(&cbt->cbt_bdev), false, cbt_forget_event_cb, NULL,
				&ctx->pin);
	if (rc == 0) {
		ctx->base_ch = spdk_bdev_get_io_channel(cbt->base_desc);
		rc = ctx->base_ch == NULL ? -ENOMEM :
		     spdk_bdev_flush_blocks(cbt->base_desc, ctx->base_ch, 0,
					    spdk_bdev_get_num_blocks(cbt->base_bdev),
					    cbt_forget_flushed, ctx);
	}
	if (rc != 0) {
		cbt_forget_done(ctx, rc);
	}
}

void
bdev_cbt_reset(const char *cbt_name, cbt_forget_cb cb_fn, void *cb_arg)
{
	struct vbdev_cbt *cbt = cbt_find_by_name(cbt_name);

	if (!cbt) {
		cb_fn(cb_arg, -ENODEV);
		return;
	}

	/* Refuse while any epoch is active: the reset would destroy the delta a
	 * partial rebuild needs. */
	if (cbt_any_epoch_open(cbt)) {
		SPDK_ERRLOG("CBT: cannot reset '%s' — active epochs exist\n", cbt_name);
		cb_fn(cb_arg, -EBUSY);
		return;
	}

	/* The caller vouches every backend in sync through now: the history window
	 * goes with the rest. */
	cbt_forget(cbt, false, cb_fn, cb_arg);
}

void
bdev_cbt_rotate(const char *cbt_name, cbt_forget_cb cb_fn, void *cb_arg)
{
	struct vbdev_cbt *cbt = cbt_find_by_name(cbt_name);
	int rc = 0;

	assert(spdk_get_thread() == spdk_thread_get_app_thread());

	if (!cbt) {
		rc = -ENODEV;
	} else if (cbt_any_epoch_open(cbt)) {
		/* A live epoch reads the live bitmap whole: moving bits out of it would take
		 * them out of that epoch's delta. */
		rc = -EBUSY;
	} else if (spdk_get_ticks() - cbt->rotated_at <
		   CBT_ROTATE_MIN_INTERVAL_US * spdk_get_ticks_hz() / SPDK_SEC_TO_USEC) {
		rc = -EAGAIN;
	}
	if (rc != 0) {
		cb_fn(cb_arg, rc);
		return;
	}
	cbt_forget(cbt, true, cb_fn, cb_arg);
}

/* ================================================================== */
/* Module lifecycle                                                   */
/* ================================================================== */

static int
vbdev_cbt_init(void)
{
	return 0;
}

static void
vbdev_cbt_finish(void)
{
	struct cbt_rebuild_ctx *ctx;
	struct cbt_bdev_name *name;

	while ((name = TAILQ_FIRST(&g_bdev_names))) {
		TAILQ_REMOVE(&g_bdev_names, name, link);
		free(name->bdev_name);
		free(name->vbdev_name);
		free(name);
	}

	/* Every cbt bdev is gone, hence every rebuild is over: only outcomes kept for
	 * get_rebuild_status are left. The app thread does not exit under a poller. */
	spdk_poller_unregister(&g_rebuild_gc_poller);
	while ((ctx = TAILQ_FIRST(&g_rebuild_registry))) {
		TAILQ_REMOVE(&g_rebuild_registry, ctx, registry_link);
		free(ctx);
	}
}

static int
vbdev_cbt_get_ctx_size(void)
{
	return sizeof(struct cbt_bdev_io);
}

static int
vbdev_cbt_config_json(struct spdk_json_write_ctx *w)
{
	struct vbdev_cbt *node;

	TAILQ_FOREACH(node, &g_cbt_nodes, link) {
		spdk_json_write_object_begin(w);
		spdk_json_write_named_string(w, "method", "bdev_cbt_create");
		spdk_json_write_named_object_begin(w, "params");
		spdk_json_write_named_string(w, "base_bdev_name",
					     spdk_bdev_get_name(node->base_bdev));
		spdk_json_write_named_string(w, "name",
					     spdk_bdev_get_name(&node->cbt_bdev));
		spdk_json_write_named_uint32(w, "chunk_size_kb", node->chunk_size_kb);
		spdk_json_write_object_end(w);
		spdk_json_write_object_end(w);
	}
	return 0;
}

static void
vbdev_cbt_examine(struct spdk_bdev *bdev)
{
	vbdev_cbt_register(bdev->name);
	spdk_bdev_module_examine_done(&cbt_if);
}

SPDK_LOG_REGISTER_COMPONENT(vbdev_cbt)
