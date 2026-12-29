/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

#ifndef SPDK_VBDEV_CBT_H
#define SPDK_VBDEV_CBT_H

#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/bdev_module.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Compile-time defaults ─────────────────────────────────────────── */

#define CBT_CHUNK_SIZE_DEFAULT_KB       64
#define CBT_CHUNK_SIZE_MIN_KB           4
#define CBT_CHUNK_SIZE_MAX_KB           65536    /* 64 MB */
#define CBT_MAX_EPOCHS                  4
#define CBT_MAX_RANGES_LIMIT            65536
#define CBT_EPOCH_ID_MAX                64
#define CBT_BACKEND_ID_MAX              128
#define CBT_NONCE_MAX                   32       /* control-plane epoch nonce */
/* Two rotations of the history window are at least this far apart, whoever asks:
 * a write a member missed just before it left must still be in one of the two
 * bitmaps when the epoch for that member opens, a few milliseconds later. */
#define CBT_ROTATE_MIN_INTERVAL_US      10000000
#define CBT_REBUILD_TOKEN_MAX           192      /* consumed-close proof token */
#define CBT_REBUILD_DEFAULT_QD          16
#define CBT_REBUILD_MAX_QD              128
#define CBT_REBUILD_GC_DELAY_US         60000000 /* 60s before GC of completed entries */
#define CBT_REBUILD_ID_MAX              64

/* ── Rebuild state (async model) ───────────────────────────────────── */

enum cbt_rebuild_state {
	CBT_REBUILD_RUNNING   = 0,
	CBT_REBUILD_COMPLETED = 1,
	CBT_REBUILD_FAILED    = 2,
	CBT_REBUILD_CANCELLED = 3,
	/* A rebuild aborted by a source/target/cbt hot-remove mid-flight. Distinct
	 * from FAILED (an I/O error) and COMPLETED: the delta was NOT fully copied,
	 * so the control-plane must RESUME it, not treat the member as synced. */
	CBT_REBUILD_ABORTED   = 4,
};

/* ── Epoch lifecycle ───────────────────────────────────────────────── */

enum cbt_epoch_state {
	CBT_EPOCH_OPEN        = 0,  /* backend stale, bitmap accumulates     */
	CBT_EPOCH_FROZEN      = 1,  /* bitmap_frozen captured for read       */
	CBT_EPOCH_REBUILDING  = 2,  /* partial rebuild in progress           */
	CBT_EPOCH_COMPLETED   = 3,  /* rebuild done, safe to discard         */
	CBT_EPOCH_INVALID     = 4,  /* bitmap lost, fallback full rebuild    */
};

struct cbt_epoch {
	char                    epoch_id[CBT_EPOCH_ID_MAX];
	char                    stale_backend_id[CBT_BACKEND_ID_MAX];
	uint64_t                generation;
	enum cbt_epoch_state    state;

	/* When this round was opened: an older proof is about an earlier one. */
	uint64_t                opened_ticks;

	/* Opaque control-plane nonce, echoed in get_bdevs: it tells apart two rounds
	 * that reuse the same epoch id. Empty when the opener supplied none. */
	char                    nonce[CBT_NONCE_MAX];

	/* Set when the base bdev is RESIZED while this epoch is live, or was and the cbt's
	 * bitmap has not followed yet: the delta does not cover the device, and only a full
	 * rebuild is safe. Rebuilds of it are refused, and one running at that moment
	 * fails (-ERANGE). Never cleared — it survives generation takeovers and dies with
	 * the epoch. */
	bool                    truncated;

	/* Per-epoch frozen bitmap (allocated on freeze, freed on close), and the size of the
	 * cbt when it was frozen, which may have grown since: words, chunks and blocks. */
	uint64_t               *bitmap_frozen;
	uint64_t                frozen_words;
	uint64_t                frozen_bits;
	uint64_t                frozen_blocks;

	/* True while bitmap_frozen holds bits exchanged OUT of the live bitmap by a
	 * snapshot-and-clear freeze and not yet proven copied by a COMPLETED rebuild.
	 * Discarding such a buffer (re-freeze, close, evict) must first OR it back
	 * into the live bitmap: those chunks exist nowhere else. */
	bool                    frozen_live_consumed;

	/* When this epoch was last frozen, in the order of the process's freezes. */
	uint64_t                freeze_seq;
	/* bitmap_frozen holds what a member that left since then is owed (complete_since of the
	 * cbt). */
	uint64_t                covers_since;

	TAILQ_ENTRY(cbt_epoch)  link;
};

/* ── Dirty-range element returned by get_dirty_ranges ──────────────── */

struct cbt_dirty_range {
	uint64_t    offset_blocks;
	uint64_t    length_blocks;
};

/* ── Public API ────────────────────────────────────────────────────── */

/**
 * Create the CBT vbdev wrapper around an existing bdev.
 *
 * \param base_bdev_name  Name of the bdev to wrap (e.g. "nexus_vol123").
 * \param cbt_name        Name for the new CBT vbdev (e.g. "cbt_nexus_vol123").
 * \param chunk_size_kb   Tracking granularity in KiB (default 64).
 * \return 0 on success, negative errno on failure.
 */
int bdev_cbt_create_disk(const char *base_bdev_name, const char *cbt_name,
			 uint32_t chunk_size_kb);

/**
 * Delete the CBT vbdev, releasing the base bdev.
 *
 * \param cb_fn  Required callback. Must not be NULL.
 */
void bdev_cbt_delete_disk(const char *cbt_name,
			  spdk_bdev_unregister_cb cb_fn, void *cb_arg);

/* ── Epoch operations ──────────────────────────────────────────────── */

/* How an epoch's frozen delta is disposed of at close. */
enum cbt_epoch_close_mode {
	/* Safe default: an unconsumed exchanged delta is OR-ed back into the live
	 * bitmap before the epoch is freed — no dirty history is lost. */
	CBT_EPOCH_CLOSE_PRESERVE = 0,
	/* The caller CERTIFIES the delta was copied by a verified-successful rebuild,
	 * and the delta is deliberately discarded. Requires a non-empty
	 * rebuild_token, -EPERM otherwise. */
	CBT_EPOCH_CLOSE_CONSUMED = 1,
};

/**
 * Open a tracking epoch.
 *
 * \param nonce  Opaque control-plane nonce (may be NULL or empty); echoed in
 *               get_bdevs, tells apart rounds that reuse an epoch id.
 */
int bdev_cbt_epoch_open(const char *cbt_name, const char *epoch_id,
			const char *stale_backend_id, uint64_t generation,
			const char *nonce);

int bdev_cbt_epoch_freeze(const char *cbt_name, const char *epoch_id);

/**
 * Close an epoch.
 *
 * \param mode           PRESERVE restores any unconsumed delta to the live
 *                       bitmap; CONSUMED discards it under caller certification.
 * \param rebuild_token  Required non-empty for CONSUMED (-EPERM otherwise): a
 *                       rebuild-outcome token, which must name an outcome in
 *                       state succeeded and verified.
 */
int bdev_cbt_epoch_close(const char *cbt_name, const char *epoch_id,
			 enum cbt_epoch_close_mode mode,
			 const char *rebuild_token);

int bdev_cbt_epoch_invalidate(const char *cbt_name, const char *epoch_id);

/* ── Partial rebuild (async — deferred RPC response) ───────────────── */

struct cbt_rebuild_result {
	bool        completed;       /* true=all chunks copied, false=partial/error */
	uint64_t    chunks_copied;
	uint64_t    bytes_copied;
	uint64_t    duration_ms;
	double      residual_dirty_ratio;
	int         error;           /* 0 on success, negative errno on failure */
};

/**
 * Callback invoked when partial rebuild completes (success or failure).
 */
typedef void (*cbt_rebuild_done_cb)(void *cb_arg, const struct cbt_rebuild_result *result);

/**
 * Start an async partial rebuild: copy dirty chunks from the CBT bdev
 * to the target bdev. The epoch must be in FROZEN state.
 *
 * \param cbt_name          CBT bdev name
 * \param epoch_id          Epoch in FROZEN state
 * \param target_bdev_name  Destination bdev (must exist in this process)
 * \param max_bw_mb_sec     Bandwidth limit (MB/s), 0 = unlimited
 * \param queue_depth       Max concurrent I/Os (1..128)
 * \param cb_fn             Completion callback
 * \param cb_arg            Opaque argument for callback
 * \return 0 if rebuild started, negative errno on immediate failure
 */
int bdev_cbt_partial_rebuild(const char *cbt_name, const char *epoch_id,
			     const char *target_bdev_name,
			     const char *source_bdev_name,
			     uint64_t max_bw_mb_sec, uint32_t queue_depth,
			     cbt_rebuild_done_cb cb_fn, void *cb_arg);

/* ── Async rebuild API (Phase 2) ───────────────────────────────────── */

struct cbt_rebuild_status {
	enum cbt_rebuild_state  state;
	uint64_t                chunks_copied;
	uint64_t                total_chunks;
	uint64_t                bytes_copied;
	uint64_t                duration_ms;
	double                  residual_dirty_ratio;
	int                     error;
};

/**
 * Start an async rebuild (returns immediately with a rebuild_id).
 * The epoch transitions from FROZEN to REBUILDING.
 * Only one rebuild per epoch at a time.
 *
 * \param source_bdev_name  If non-NULL, read from this bdev instead of the CBT bdev
 * \param out_rebuild_id    Buffer of at least CBT_REBUILD_ID_MAX bytes for the ID
 * \return 0 on success, negative errno on failure
 */
int bdev_cbt_start_rebuild(const char *cbt_name, const char *epoch_id,
			   const char *target_bdev_name,
			   const char *source_bdev_name,
			   uint64_t max_bw_mb_sec, uint32_t queue_depth,
			   char *out_rebuild_id);

/**
 * Query the status of a rebuild by its ID.
 * \return 0 on success (status filled), -ENOENT if rebuild_id unknown
 */
int bdev_cbt_get_rebuild_status(const char *rebuild_id,
				struct cbt_rebuild_status *out_status);

/**
 * Update bandwidth and/or queue_depth of a running rebuild.
 * Takes effect at the next throttle window (≤1s).
 * \return 0 on success, -ENOENT if unknown, -EINVAL if not running
 */
int bdev_cbt_update_rebuild_options(const char *rebuild_id,
				    uint64_t max_bw_mb_sec,
				    uint32_t queue_depth);

/**
 * Cancel a running rebuild. In-flight I/Os are drained (not aborted mid-IO).
 * The epoch remains in REBUILDING state.
 * \param out_chunks_copied  Filled with chunks copied before cancellation
 * \return 0 on success, -ENOENT if unknown, -EINVAL if not running
 */
int bdev_cbt_cancel_rebuild(const char *rebuild_id, uint64_t *out_chunks_copied);

/**
 * Return dirty ranges from the frozen bitmap of the given epoch.
 * Caller must free *out_ranges with free().
 * If the range list was truncated, *out_truncated is set to true.
 */
int bdev_cbt_epoch_get_dirty_ranges(const char *cbt_name, const char *epoch_id,
				    uint32_t max_ranges,
				    struct cbt_dirty_range **out_ranges,
				    uint32_t *out_count,
				    uint64_t *out_dirty_chunks,
				    uint64_t *out_total_chunks,
				    uint32_t *out_chunk_size_kb,
				    bool *out_truncated);

/* The end of a reset or a rotation, before the call returns when it is refused. */
typedef void (*cbt_forget_cb)(void *cb_arg, int rc);

/**
 * Start a new history window: the live bitmap moves to the previous-window bitmap
 * (dropping the window before it) and starts again empty. Without it, the live
 * bitmap holds every write since the last reset, and the epoch opened when a
 * member leaves (vbdev_cbt_auto_epoch_open) would copy all of them, on a volume
 * that went days without an epoch the whole device. That epoch takes the previous
 * window back, so it covers one to two windows before the departure and
 * everything after. The base bdev is flushed before a window is dropped: a member
 * that loses its power loses nothing that no epoch would give it back.
 *
 * \param cb_fn gets 0; -EBUSY while an epoch is open, frozen or rebuilding (it reads the
 *        live bitmap whole), or when one opened during the flush; -EAGAIN less than
 *        CBT_ROTATE_MIN_INTERVAL_US after the previous rotation; -ENODEV if \c cbt_name is
 *        not a cbt bdev; the error of the flush. Nothing is forgotten unless it gets 0.
 */
void bdev_cbt_rotate(const char *cbt_name, cbt_forget_cb cb_fn, void *cb_arg);

/**
 * Forget every write so far, once the base bdev is flushed: the caller vouches that every
 * backend is in sync.
 *
 * \param cb_fn as bdev_cbt_rotate; there is no -EAGAIN.
 */
void bdev_cbt_reset(const char *cbt_name, cbt_forget_cb cb_fn, void *cb_arg);

#ifdef __cplusplus
}
#endif

#endif /* SPDK_VBDEV_CBT_H */
