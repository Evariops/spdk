/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point. */
/* The upstream suite gives it memory of its own, always at the same address: not needed here. */
#undef calloc
static void *ut_ss_calloc(size_t n, size_t size) __attribute__((unused));
#include "../../ut_faults.h"
#include_next "nvmf/subsystem.c"
#include "../../ut_faults_end.h"
