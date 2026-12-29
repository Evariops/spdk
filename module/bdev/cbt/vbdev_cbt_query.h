/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2026 Evariops.
 *   All rights reserved.
 */

/* Minimal cross-module query surface: the raid module publishes per-member
 * epoch facts in its own get_bdevs output, which is what the control-plane
 * observes. No cbt internals are exposed here; the raid module is the only
 * intended consumer. Symbols resolve via --whole-archive at app link. */

#ifndef SPDK_VBDEV_CBT_QUERY_H
#define SPDK_VBDEV_CBT_QUERY_H

#include "spdk/stdinc.h"

struct vbdev_cbt_epoch_facts {
	/* Control-plane nonce; empty when the opener supplied none. */
	char		nonce[32];
	/* Static string: open|frozen|rebuilding|completed|invalid. */
	const char	*state;
	/* The bitmap does not cover the whole device (the base bdev grew): the
	 * delta is incomplete, only a full rebuild is safe. */
	bool		truncated;
};

/**
 * Fill \c out with the most recently opened live epoch of the cbt bdev named
 * \c bdev_name.
 *
 * \return 0 on success; -ENOENT if the cbt currently tracks no epoch;
 *         -ENODEV if \c bdev_name is not a cbt bdev. App thread only.
 */
int vbdev_cbt_query_latest_epoch(const char *bdev_name, struct vbdev_cbt_epoch_facts *out);

/**
 * Open a delta epoch bounding an unplanned member loss, on the cbt bdev stacked
 * on the bdev named \c base_bdev_name. The raid module calls this whenever a current
 * member leaves a raid1, with the raid's name and the member's UUID as
 * \c member_id: from then on the cbt records every write the member misses, so
 * its return is a delta instead of a full rebuild. The generated epoch id and
 * nonce are reported through get_bdevs, which is how the control-plane adopts
 * the round.
 *
 * \return 0 on success; -EEXIST if the cbt carries a live epoch (open, frozen or
 *         rebuilding): never take a round over, nor start one short of writes a
 *         freeze took out of the live bitmap; -ENODEV if no cbt bdev sits on
 *         \c base_bdev_name; other negative errno from the epoch machinery. App
 *         thread only.
 */
int vbdev_cbt_auto_epoch_open(const char *base_bdev_name, const char *member_id);

/**
 * Marks blocks that the raid named \c base_bdev_name wrote on its members by itself, under the cbt: a
 * member that leaves without them, or with them in its cache only, is owed them as it is the writes
 * of a host. The raid module calls this before vbdev_cbt_auto_epoch_open. What is past the size that
 * the cbt has is left out: the epochs are truncated by then.
 *
 * \return 0; -ENODEV if no cbt bdev sits on \c base_bdev_name. App thread only.
 */
int vbdev_cbt_mark_dirty(const char *base_bdev_name, uint64_t offset_blocks, uint64_t num_blocks);

/**
 * The place of now in the order of this process's freezes. The raid module reads it once a member it
 * attached receives every write, and gives it back to vbdev_cbt_epoch_covers_member. App thread
 * only.
 */
uint64_t vbdev_cbt_freeze_seq(void);

/**
 * Whether the frozen delta of an epoch of the cbt bdev named \c bdev_name is the one a member of
 * the bdev named \c base_bdev_name is owed. The raid module asks before it seeds the member's
 * rebuild with it: any other delta would leave stale blocks under a member it promotes.
 *
 * \param member_id the member's UUID, which names it in the epoch (stale_backend_id).
 * \param attached_seq vbdev_cbt_freeze_seq() when the member was attached.
 * \return 0; -ENODEV or -ENOENT when there is no such cbt bdev or epoch; -EXDEV when the cbt sits
 *         on another bdev, or the epoch is another member's; -EINVAL when the epoch was not
 *         frozen since the member was attached: freeze it (again), and its delta takes in what
 *         the member missed meanwhile; -ENODATA when the member was not seen to leave
 *         (vbdev_cbt_auto_epoch_open), or writes were forgotten since by a rotation, a reset or a
 *         copy to a bdev that is no member: only a full rebuild is safe. App thread only.
 */
int vbdev_cbt_epoch_covers_member(const char *bdev_name, const char *epoch_id,
				  const char *base_bdev_name, const char *member_id,
				  uint64_t attached_seq);

/* One dirty range of an epoch, in blocks of the cbt bdev: the raid's own, since
 * a cbt bdev passes its LBAs through. */
struct vbdev_cbt_range {
	uint64_t	offset_blocks;
	uint64_t	num_blocks;
};

/**
 * The dirty ranges of a frozen (or rebuilding) epoch of the cbt bdev named
 * \c bdev_name, sorted and non-overlapping, for the raid module to seed a
 * rebuild with in-process. A JSON-RPC request carries ~200 ranges at most
 * (1024 parsed values, a 32 KiB receive buffer), and folding a scattered delta
 * down to that many recopies every clean block in between.
 *
 * \param max the most ranges the caller takes. A delta with more is -E2BIG:
 *            truncated, it would not be a smaller delta but a wrong one.
 * \return 0 with \c *out allocated (the caller frees it; NULL when \c *count is
 *         0); -ENODEV, -ENOENT or -EINVAL as bdev_cbt_epoch_get_dirty_ranges;
 *         -ENODATA when the epoch is truncated: only a full rebuild is safe;
 *         -E2BIG; -ENOMEM. App thread only.
 */
int vbdev_cbt_query_epoch_ranges(const char *bdev_name, const char *epoch_id, uint32_t max,
				 struct vbdev_cbt_range **out, uint32_t *count);

#endif /* SPDK_VBDEV_CBT_QUERY_H */
