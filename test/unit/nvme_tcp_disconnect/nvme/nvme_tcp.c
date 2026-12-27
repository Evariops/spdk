/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes on a socket and an accel framework that behave:
 * the stubs of the upstream suite forget what they are given. See nvme_tcp_disconnect_ut.c. */
static int ut_sock_close(struct spdk_sock **sock);
static int ut_sock_flush(struct spdk_sock *sock);
static void ut_sock_writev_async(struct spdk_sock *sock, struct spdk_sock_request *req);
static void ut_disconnect_qpair(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_qpair *qpair);

#define spdk_sock_close ut_sock_close
#define spdk_sock_flush ut_sock_flush
#define spdk_sock_writev_async ut_sock_writev_async
#define nvme_transport_ctrlr_disconnect_qpair ut_disconnect_qpair
#include_next "nvme/nvme_tcp.c"
#undef spdk_sock_close
#undef spdk_sock_flush
#undef spdk_sock_writev_async
#undef nvme_transport_ctrlr_disconnect_qpair
