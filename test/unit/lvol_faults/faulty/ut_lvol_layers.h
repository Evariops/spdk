/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What the layers below answer to the RPCs of the lvol when they have no memory, as fault points of
 * ut_faults.h: a call is refused, or taken and failed later. */

#ifndef UT_LVOL_LAYERS_H
#define UT_LVOL_LAYERS_H

#include "spdk/blob.h"
#include "spdk/bdev_module.h"
#include "spdk/thread.h"
#include "vbdev_tier.h"

struct ut_late_failure {
	void	(*cb_fn)(void *cb_arg, int status);
	void	*cb_arg;
};

static inline void
ut_late_failure_msg(void *arg)
{
	struct ut_late_failure late = *(struct ut_late_failure *)arg;

	free(arg);
	late.cb_fn(late.cb_arg, -ENOMEM);
}

static inline int
ut_fail_later(void (*cb_fn)(void *cb_arg, int status), void *cb_arg)
{
	struct ut_late_failure *late = malloc(sizeof(*late));

	assert(late != NULL);
	late->cb_fn = cb_fn;
	late->cb_arg = cb_arg;
	return spdk_thread_send_msg(spdk_get_thread(), ut_late_failure_msg, late);
}

/* What is asked again until it is taken is refused so many times: memory that never comes back is a
 * thread that spins. */
#define UT_REFUSALS	3
static uint32_t g_ut_refusals;
#define UT_FAULT_ASKED_AGAIN(name)							\
	(g_ut_refusals < UT_REFUSALS && UT_FAULT(name) && ++g_ut_refusals)

#endif /* UT_LVOL_LAYERS_H */

#define UT_REFUSED_OR_FAILED(name, call, cb_fn, cb_arg)					\
	(UT_FAULT(name) ? -ENOMEM :							\
	 UT_FAULT(name ", later") ? ut_fail_later(cb_fn, cb_arg) : (call))

#define spdk_bdev_quiesce_range(bdev, module, offset, length, cb_fn, cb_arg)		\
	UT_REFUSED_OR_FAILED("spdk_bdev_quiesce_range",					\
			     spdk_bdev_quiesce_range(bdev, module, offset, length, cb_fn, cb_arg), \
			     cb_fn, cb_arg)
#define spdk_blob_freeze_io(blob, cb_fn, cb_arg)					\
	UT_REFUSED_OR_FAILED("spdk_blob_freeze_io", spdk_blob_freeze_io(blob, cb_fn, cb_arg),	\
			     cb_fn, cb_arg)
#define spdk_blob_unfreeze_io(blob, cb_fn, cb_arg)					\
	(UT_FAULT_ASKED_AGAIN("spdk_blob_unfreeze_io") ? -ENOMEM :			\
	 UT_FAULT_ASKED_AGAIN("spdk_blob_unfreeze_io, later") ? ut_fail_later(cb_fn, cb_arg) : \
	 spdk_blob_unfreeze_io(blob, cb_fn, cb_arg))
#define spdk_blob_relocate_commit(...)							\
	(UT_FAULT("spdk_blob_relocate_commit") ? -ENOMEM : spdk_blob_relocate_commit(__VA_ARGS__))
#define spdk_blob_remap_lost_clusters(...)						\
	(UT_FAULT("spdk_blob_remap_lost_clusters") ? -ENOMEM :				\
	 spdk_blob_remap_lost_clusters(__VA_ARGS__))
#define vbdev_tier_relocate_copy(t, src, dst, num, verify, cb_fn, cb_arg)		\
	UT_REFUSED_OR_FAILED("vbdev_tier_relocate_copy",				\
			     vbdev_tier_relocate_copy(t, src, dst, num, verify, cb_fn, cb_arg),	\
			     cb_fn, cb_arg)
#define spdk_bs_open_blob(bs, id, cb_fn, cb_arg)					\
	(UT_FAULT("spdk_bs_open_blob") ? cb_fn(cb_arg, NULL, -ENOMEM) :			\
	 spdk_bs_open_blob(bs, id, cb_fn, cb_arg))
