/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* As blobstore.c. A memory domain that cannot zero is a fault point too. */
#include "spdk/dma.h"
#include "../../ut_faults.h"

#define spdk_memory_domain_memzero(...) \
	(UT_FAULT("spdk_memory_domain_memzero") ? -ENOMEM : spdk_memory_domain_memzero(__VA_ARGS__))

#include_next "blob/blob_bs_dev.c"

#undef spdk_memory_domain_memzero
#include "../../ut_faults_end.h"
