/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation, submission, channel and
 * descriptor a fault point; so are the claims, the registration and the quiesce, which the bdev
 * layer refuses without memory. */
#include "../../../ut_faults.h"

#define spdk_bdev_module_claim_bdev(...) \
	(UT_FAULT("spdk_bdev_module_claim_bdev") ? -EPERM : \
	 spdk_bdev_module_claim_bdev(__VA_ARGS__))
#define spdk_bdev_register(...) \
	(UT_FAULT("spdk_bdev_register") ? -ENOMEM : spdk_bdev_register(__VA_ARGS__))
#define spdk_bdev_quiesce_range(...) \
	(UT_FAULT("spdk_bdev_quiesce_range") ? -ENOMEM : spdk_bdev_quiesce_range(__VA_ARGS__))
/* What a dump writes, for the suite to read: the bench has no JSON writer. */
#define spdk_json_write_named_string(w, name, val)	ut_json_record(name, "%s", val)
#define spdk_json_write_named_uint32(w, name, val)	ut_json_record(name, "%u", (uint32_t)(val))
#define spdk_json_write_named_uint64(w, name, val) \
	ut_json_record(name, "%" PRIu64, (uint64_t)(val))

#include_next "bdev/tier/vbdev_tier.c"

#undef spdk_bdev_module_claim_bdev
#undef spdk_bdev_register
#undef spdk_bdev_quiesce_range
#undef spdk_json_write_named_string
#undef spdk_json_write_named_uint32
#undef spdk_json_write_named_uint64
#include "../../../ut_faults_end.h"
