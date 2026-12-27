/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The production file, with its submissions as fault points. */

#include "../../ut_lvol_layers.h"
#include "../../ut_lvol_layers_end.h"
#include "../../../../ut_faults.h"
/* the wait of a flush refused ends with another try */
#undef spdk_bdev_flush_blocks
#define spdk_bdev_flush_blocks(...)	\
	(UT_FAULT_ASKED_AGAIN("spdk_bdev_flush_blocks") ? ut_fault_submission() :	\
	 spdk_bdev_flush_blocks(__VA_ARGS__))
#include_next "blob/bdev/blob_bdev.c"
#include "../../../../ut_faults_end.h"
