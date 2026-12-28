/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The production file, with its allocations and its calls to the layers below as fault points. */

#include "../../ut_lvol_layers.h"
#include "../../../../ut_faults.h"
#include_next "bdev/lvol/vbdev_lvol_quiesce_rpc.c"
#include "../../../../ut_faults_end.h"
#include "../../ut_lvol_layers_end.h"
