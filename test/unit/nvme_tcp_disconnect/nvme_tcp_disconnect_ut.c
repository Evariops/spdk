/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* An NVMe/TCP connection that is lost while the accel framework works on the data of a command.
 * The command cannot be aborted yet, its buffers are the accel framework's. Once that work ends,
 * however it does, the command is aborted, the connection ends, and its user is told: a command
 * that nobody ends keeps the connection, its controller and the address of its target for good. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/nvme/nvme_tcp.c/nvme_tcp_ut.c"
#undef main

#define DATA_LEN 4096

/* ── The socket: closed, it refuses what is written and what is flushed ── */

static TAILQ_HEAD(, spdk_sock_request) g_written = TAILQ_HEAD_INITIALIZER(g_written);

static void
ut_sock_writev_async(struct spdk_sock *sock, struct spdk_sock_request *req)
{
	if (sock == NULL) {
		req->cb_fn(req->cb_arg, -EBADF);
		return;
	}
	TAILQ_INSERT_TAIL(&g_written, req, internal.link);
}

static void
sock_end_writes(int err)
{
	struct spdk_sock_request *req;

	while ((req = TAILQ_FIRST(&g_written)) != NULL) {
		TAILQ_REMOVE(&g_written, req, internal.link);
		req->cb_fn(req->cb_arg, err);
	}
}

static int
ut_sock_flush(struct spdk_sock *sock)
{
	if (sock == NULL) {
		return -EBADF;
	}
	sock_end_writes(0);
	return 0;
}

static int
ut_sock_close(struct spdk_sock **sock)
{
	*sock = NULL;
	sock_end_writes(-ECANCELED);
	return 0;
}

/* ── The accel framework: one sequence at a time, which ends when told ── */

static spdk_nvme_accel_completion_cb g_accel_done;
static void *g_accel_done_arg;

static void
accel_finish_sequence(void *seq, spdk_nvme_accel_completion_cb cb_fn, void *cb_arg)
{
	SPDK_CU_ASSERT_FATAL(g_accel_done == NULL);
	g_accel_done = cb_fn;
	g_accel_done_arg = cb_arg;
}

static void
accel_reverse_sequence(void *seq)
{
}

static void
accel_ends(int status)
{
	spdk_nvme_accel_completion_cb cb_fn = g_accel_done;

	SPDK_CU_ASSERT_FATAL(cb_fn != NULL);
	g_accel_done = NULL;
	cb_fn(g_accel_done_arg, status);
}

/* ── The connection ────────────────────────────────────────────────── */

struct cmd {
	struct nvme_request	req;
	int			done;
	struct spdk_nvme_cpl	cpl;
};

static struct spdk_nvme_ctrlr g_ctrlr;
static struct spdk_nvme_tcp_stat g_stats;
static struct spdk_nvme_poll_group g_group;
static struct nvme_tcp_poll_group g_tgroup;
static struct nvme_tcp_qpair g_tqpair;
static int g_disconnected;
static uint8_t g_buf[DATA_LEN];

/* As nvme_transport_ctrlr_disconnect_qpair() */
static void
ut_disconnect_qpair(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_qpair *qpair)
{
	if (nvme_qpair_get_state(qpair) == NVME_QPAIR_DISCONNECTING ||
	    nvme_qpair_get_state(qpair) == NVME_QPAIR_DISCONNECTED) {
		return;
	}
	nvme_qpair_set_state(qpair, NVME_QPAIR_DISCONNECTING);
	STAILQ_REMOVE(&g_tgroup.group.connected_qpairs, qpair, spdk_nvme_qpair, poll_group_stailq);
	STAILQ_INSERT_TAIL(&g_tgroup.group.disconnected_qpairs, qpair, poll_group_stailq);
	nvme_tcp_ctrlr_disconnect_qpair(ctrlr, qpair);
}

/* As spdk_nvme_poll_group_remove(): a qpair may leave its group once it is disconnecting */
static void
leave_the_group(void)
{
	STAILQ_REMOVE(&g_tgroup.group.disconnected_qpairs, &g_tqpair.qpair, spdk_nvme_qpair,
		      poll_group_stailq);
	g_tqpair.qpair.poll_group = NULL;
}

static void
disconnected(struct spdk_nvme_qpair *qpair, void *ctx)
{
	g_disconnected++;
	STAILQ_REMOVE(&g_tgroup.group.disconnected_qpairs, qpair, spdk_nvme_qpair,
		      poll_group_stailq);
}

/* As its user polls it, through its group or alone */
static void
qpair_poll(void)
{
	struct spdk_nvme_qpair *qpair = &g_tqpair.qpair;

	if (qpair->poll_group != NULL) {
		nvme_tcp_poll_group_process_completions(&g_tgroup.group, 0, disconnected);
	} else if (nvme_qpair_get_state(qpair) != NVME_QPAIR_DISCONNECTED &&
		   nvme_tcp_qpair_process_completions(qpair, 0) == -ENXIO) {
		g_disconnected++;
	}
}

static void
setup(void)
{
	struct spdk_sock_group_opts opts = { .size = sizeof(opts), .rx_cb = ut_sock_group_cb };

	memset(&g_ctrlr, 0, sizeof(g_ctrlr));
	memset(&g_group, 0, sizeof(g_group));
	memset(&g_tgroup, 0, sizeof(g_tgroup));
	memset(&g_tqpair, 0, sizeof(g_tqpair));
	g_disconnected = 0;
	g_ctrlr.ioccsz_bytes = DATA_LEN;

	g_group.accel_fn_table.finish_sequence = accel_finish_sequence;
	g_group.accel_fn_table.reverse_sequence = accel_reverse_sequence;
	g_tgroup.group.group = &g_group;
	g_tgroup.sock_group = spdk_sock_group_create(&opts);
	STAILQ_INIT(&g_tgroup.group.connected_qpairs);
	STAILQ_INIT(&g_tgroup.group.disconnected_qpairs);
	TAILQ_INIT(&g_tgroup.needs_poll);
	TAILQ_INIT(&g_tgroup.timeout_enabled);

	g_tqpair.qpair.trtype = SPDK_NVME_TRANSPORT_TCP;
	g_tqpair.qpair.ctrlr = &g_ctrlr;
	g_tqpair.qpair.id = 1;
	g_tqpair.qpair.async = true;
	g_tqpair.qpair.poll_group = &g_tgroup.group;
	STAILQ_INIT(&g_tqpair.qpair.queued_req);
	g_tqpair.num_entries = 4;
	g_tqpair.stats = &g_stats;
	g_tqpair.shared_stats = true;
	g_tqpair.sock = (struct spdk_sock *)0xDEADBEEF;
	SPDK_CU_ASSERT_FATAL(nvme_tcp_alloc_reqs(&g_tqpair) == 0);
	g_tqpair.state = NVME_TCP_QPAIR_STATE_RUNNING;
	nvme_qpair_set_state(&g_tqpair.qpair, NVME_QPAIR_ENABLED);
	STAILQ_INSERT_TAIL(&g_tgroup.group.connected_qpairs, &g_tqpair.qpair, poll_group_stailq);
}

static void
teardown(void)
{
	struct nvme_tcp_req *treq;
	uint32_t free_reqs = 0;

	TAILQ_FOREACH(treq, &g_tqpair.free_reqs, link) {
		free_reqs++;
	}
	CU_ASSERT(free_reqs == g_tqpair.num_entries);
	CU_ASSERT(TAILQ_EMPTY(&g_tqpair.outstanding_reqs));
	CU_ASSERT(TAILQ_EMPTY(&g_tqpair.send_queue));
	CU_ASSERT(STAILQ_EMPTY(&g_tgroup.group.connected_qpairs));
	CU_ASSERT(STAILQ_EMPTY(&g_tgroup.group.disconnected_qpairs));
	nvme_tcp_free_reqs(&g_tqpair);
	spdk_sock_group_close(&g_tgroup.sock_group);
}

static void
cmd_done(void *arg, const struct spdk_nvme_cpl *cpl)
{
	struct cmd *cmd = arg;

	cmd->done++;
	cmd->cpl = *cpl;
}

static void
submit(struct cmd *cmd, uint8_t opc, bool accel)
{
	memset(cmd, 0, sizeof(*cmd));
	cmd->req.qpair = &g_tqpair.qpair;
	cmd->req.cb_fn = cmd_done;
	cmd->req.cb_arg = cmd;
	cmd->req.cmd.opc = opc;
	cmd->req.payload = NVME_PAYLOAD_CONTIG(g_buf, NULL);
	cmd->req.payload_type = NVME_PAYLOAD_TYPE_CONTIG;
	cmd->req.payload.size = DATA_LEN;
	cmd->req.accel_sequence = accel ? (void *)0xACCE1 : NULL;
	g_tqpair.qpair.num_outstanding_reqs++;
	CU_ASSERT(nvme_tcp_qpair_submit_request(&g_tqpair.qpair, &cmd->req) == 0);
}

/* The whole data of a read came with its completion */
static void
data_comes(struct cmd *cmd)
{
	struct nvme_tcp_pdu *pdu = g_tqpair.recv_pdu;
	uint32_t reaped = 0;

	pdu->req = &g_tqpair.tcp_reqs[cmd->req.cmd.cid];
	pdu->data_len = DATA_LEN;
	pdu->hdr.c2h_data.common.flags = SPDK_NVME_TCP_C2H_DATA_FLAGS_LAST_PDU |
					 SPDK_NVME_TCP_C2H_DATA_FLAGS_SUCCESS;
	nvme_tcp_c2h_data_payload_handle(&g_tqpair, pdu, &reaped);
	CU_ASSERT(reaped == 0);
}

static void
test_lost_during_accel(void)
{
	static const struct {
		const char	*what;
		uint8_t		opc;
		int		accel_status;
		uint8_t		sc;
	} cases[] = {
		/* Its data is ready, and there is no connection to send it on */
		{ "write", SPDK_NVME_OPC_WRITE, 0, SPDK_NVME_SC_ABORTED_SQ_DELETION },
		{ "write that accel fails", SPDK_NVME_OPC_WRITE, -EIO,
		  SPDK_NVME_SC_INTERNAL_DEVICE_ERROR },
		/* The socket never said that the command was sent: the closed one will not */
		{ "read", SPDK_NVME_OPC_READ, 0, SPDK_NVME_SC_ABORTED_SQ_DELETION },
		{ "read that accel fails", SPDK_NVME_OPC_READ, -EIO,
		  SPDK_NVME_SC_INTERNAL_DEVICE_ERROR },
	};
	struct cmd cmd, other;
	unsigned int failures;
	bool in_group;
	size_t i;
	int n;

	for (i = 0; i < 2 * SPDK_COUNTOF(cases); i++) {
		in_group = i < SPDK_COUNTOF(cases);
		n = i % SPDK_COUNTOF(cases);
		failures = CU_get_number_of_failures();
		setup();
		submit(&cmd, cases[n].opc, true);
		if (cases[n].opc == SPDK_NVME_OPC_READ) {
			data_comes(&cmd);
		}
		CU_ASSERT(g_accel_done != NULL);
		submit(&other, SPDK_NVME_OPC_WRITE, false);
		qpair_poll();
		CU_ASSERT(cmd.done == 0 && other.done == 0);

		ut_disconnect_qpair(&g_ctrlr, &g_tqpair.qpair);
		if (!in_group) {
			leave_the_group();
		}
		/* aborted at once: nobody else has it */
		CU_ASSERT(other.done == 1);
		CU_ASSERT(other.cpl.status.sc == SPDK_NVME_SC_ABORTED_SQ_DELETION);
		qpair_poll();
		CU_ASSERT(cmd.done == 0);
		CU_ASSERT(g_disconnected == 0);
		CU_ASSERT(nvme_qpair_get_state(&g_tqpair.qpair) == NVME_QPAIR_DISCONNECTING);

		accel_ends(cases[n].accel_status);
		qpair_poll();
		qpair_poll();
		CU_ASSERT(cmd.done == 1);
		CU_ASSERT(cmd.cpl.status.sct == SPDK_NVME_SCT_GENERIC);
		CU_ASSERT(cmd.cpl.status.sc == cases[n].sc);
		CU_ASSERT(other.done == 1);
		CU_ASSERT(g_disconnected == 1);
		CU_ASSERT(nvme_qpair_get_state(&g_tqpair.qpair) == NVME_QPAIR_DISCONNECTED);
		teardown();
		if (CU_get_number_of_failures() != failures) {
			printf("\n  %s, %s\n", cases[n].what, in_group ? "in its group" : "alone");
		}
	}
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	CU_initialize_registry();
	suite = CU_add_suite("nvme_tcp_disconnect", NULL, NULL);
	CU_ADD_TEST(suite, test_lost_during_accel);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
