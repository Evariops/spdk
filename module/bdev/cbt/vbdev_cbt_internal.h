/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

#ifndef SPDK_VBDEV_CBT_INTERNAL_H
#define SPDK_VBDEV_CBT_INTERNAL_H

#include "vbdev_cbt.h"
#include "spdk/thread.h"

/* ── Internal structures exposed only to vbdev_cbt_rpc.c ───────────── */

struct cbt_io_channel {
	struct spdk_io_channel *base_ch;
	/* The bitmap its writes mark: the live one, or the one a growth replaces it with. */
	uint64_t               *marks;
};

struct cbt_departure {
	char                         member_id[SPDK_UUID_STRING_LEN];
	/* The last freeze before it left; 0 when what it misses is not known. */
	uint64_t                     seq;
	TAILQ_ENTRY(cbt_departure)   link;
};

struct vbdev_cbt {
	struct spdk_bdev            *base_bdev;
	struct spdk_bdev_desc       *base_desc;
	struct spdk_bdev             cbt_bdev;

	/* ── Cumulative bitmap (always-on) ── */
	uint64_t                    *bitmap;
	uint64_t                     bitmap_size_bits;
	uint64_t                     bitmap_words;
	uint64_t                     chunk_size_blocks;
	uint32_t                     chunk_size_kb;
	uint32_t                     chunk_shift;    /* log2(chunk_size_blocks) for fast path */
	uint64_t                     total_blocks;

	/* No backend-health field on purpose: the bitmap is cleared only by
	 * bdev_cbt_reset, refused while any epoch is active. Nothing inside the
	 * target can know that every distributed backend is in sync. */

	/* ── History window (bdev_cbt_rotate) ── */
	/* The writes of the previous window, rotated out of the live bitmap while no
	 * epoch was active. An epoch opened when a member leaves takes them back:
	 * the writes the member missed just before it left are in one of the two. */
	uint64_t                    *bitmap_prev;
	/* Ticks of the last rotation; rotations are at least
	 * CBT_ROTATE_MIN_INTERVAL_US apart. */
	uint64_t                     rotated_at;

	/* ── How far back the marks go, in the order of the process's freezes ── */
	/* All that a member that left since then lacks, or may have lost with its power, is in
	 * the live bitmap, the previous window or the frozen delta of an epoch. */
	uint64_t                     complete_since;
	/* Another value once marks were taken out of the live bitmap or back into it */
	uint64_t                     live_since;
	/* The members the raid saw leave. */
	TAILQ_HEAD(, cbt_departure)  departures;

	/* ── Growth (cbt_grow) ── */
	/* The bitmaps of the size the base has now, until every channel marks them. */
	struct {
		uint64_t            *bitmap;
		uint64_t            *bitmap_prev;
		uint64_t             total_blocks;
	} growth;
	bool                         destructed;

	/* ── Epoch management ── */
	TAILQ_HEAD(, cbt_epoch)      epochs;
	uint64_t                     epoch_count;

	TAILQ_ENTRY(vbdev_cbt)       link;
	struct spdk_thread          *thread;
};

/* Find a CBT vbdev by its registered name. */
struct vbdev_cbt *cbt_find_by_name(const char *name);

/* The dirty chunks of the live bitmap, which is read whole. */
uint64_t cbt_popcount_bitmap(const struct vbdev_cbt *cbt);

#endif /* SPDK_VBDEV_CBT_INTERNAL_H */
