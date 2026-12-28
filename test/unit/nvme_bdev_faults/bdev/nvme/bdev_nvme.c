/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point, and with the
 * authentication and the JSON of the suite: the stubs of the upstream one forget what they are
 * given. */
#include "../../../ut_faults.h"
#include "spdk/json.h"
#include "spdk/nvme.h"

static int ut_json_named_string(struct spdk_json_write_ctx *w, const char *name, const char *val);
static int ut_set_keys(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_ctrlr_key_opts *opts);
static int ut_ctrlr_authenticate(struct spdk_nvme_ctrlr *ctrlr, spdk_nvme_authenticate_cb cb_fn,
				 void *cb_ctx);
static int ut_qpair_authenticate(struct spdk_nvme_qpair *qpair, spdk_nvme_authenticate_cb cb_fn,
				 void *cb_ctx);

#define spdk_json_write_named_string ut_json_named_string
#define spdk_nvme_ctrlr_set_keys ut_set_keys
#define spdk_nvme_ctrlr_authenticate ut_ctrlr_authenticate
#define spdk_nvme_qpair_authenticate ut_qpair_authenticate
#include_next "bdev/nvme/bdev_nvme.c"
#undef spdk_json_write_named_string
#undef spdk_nvme_ctrlr_set_keys
#undef spdk_nvme_ctrlr_authenticate
#undef spdk_nvme_qpair_authenticate

#include "../../../ut_faults_end.h"
