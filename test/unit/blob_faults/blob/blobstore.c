/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point; and with
 * every request it takes from a channel another: a channel has so many, an I/O that finds none
 * left is refused as for want of memory. */
#include "blob/request.h"
#include "../ut_faulty_bs_dev.h"
#include "../../ut_faults.h"

#define bs_sequence_start_bs(...) \
	(ut_faulty_request() ? NULL : bs_sequence_start_bs(__VA_ARGS__))
#define bs_sequence_start_blob(...) \
	(ut_faulty_request() ? NULL : bs_sequence_start_blob(__VA_ARGS__))
#define bs_batch_open(...)	(ut_faulty_request() ? NULL : bs_batch_open(__VA_ARGS__))

#include_next "blob/blobstore.c"

#undef bs_sequence_start_bs
#undef bs_sequence_start_blob
#undef bs_batch_open
#include "../../ut_faults_end.h"
