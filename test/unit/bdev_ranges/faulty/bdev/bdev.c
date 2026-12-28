/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The production file, where the nth range that a lock puts on a channel finds no memory. Not with
 * ut_faults.h: that allocation is upstream's, what the series changed is what follows. */

#include "spdk/stdinc.h"

static int g_ut_refused_range;

/* A range on a channel, and nothing else, has this size. */
#define calloc(n, size)	(ut_range_refused(size) ? NULL : calloc(n, size))
static bool ut_range_refused(size_t size);
#include_next "bdev/bdev.c"
#undef calloc

static bool
ut_range_refused(size_t size)
{
	return size == sizeof(struct lba_range) && g_ut_refused_range > 0 && --g_ut_refused_range == 0;
}
