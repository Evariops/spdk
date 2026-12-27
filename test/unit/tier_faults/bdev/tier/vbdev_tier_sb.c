/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point. */
#include "../../../ut_faults.h"
#include_next "bdev/tier/vbdev_tier_sb.c"
#include "../../../ut_faults_end.h"
