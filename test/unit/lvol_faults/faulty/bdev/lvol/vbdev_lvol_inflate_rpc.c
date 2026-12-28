/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The production file, with its allocations and its calls to the layers below as fault points. */

#include "../../ut_lvol_layers.h"
#include "../../../../ut_faults.h"
#define spdk_bs_alloc_io_channel(bs)							\
	(UT_FAULT("spdk_bs_alloc_io_channel") ? NULL : spdk_bs_alloc_io_channel(bs))
#define spdk_bs_inflate_blob_step(bs, ch, id, step, cb_fn, cb_arg)			\
	(UT_FAULT("spdk_bs_inflate_blob_step") ? cb_fn(cb_arg, -ENOMEM) :		\
	 spdk_bs_inflate_blob_step(bs, ch, id, step, cb_fn, cb_arg))
#include_next "bdev/lvol/vbdev_lvol_inflate_rpc.c"
#undef spdk_bs_alloc_io_channel
#undef spdk_bs_inflate_blob_step
#include "../../../../ut_faults_end.h"
#include "../../ut_lvol_layers_end.h"
