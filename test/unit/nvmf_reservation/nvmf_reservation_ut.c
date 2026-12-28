/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* A PREEMPT-AND-ABORT that did not get as far as its abort context (ns->preempt_abort), and one
 * that this poll group never saw. The commands go through the whole of the target's path, their
 * queue and the update of the poll groups: each is answered once, the next one has its turn, and
 * nobody's I/O waits for an abort that is not. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/nvmf/subsystem.c/subsystem_ut.c"
#undef main

#define KEY_A 0xa1
#define KEY_B 0xb1

static const char *const g_files[] = { "lib/nvmf/subsystem.c", NULL };

static struct spdk_nvmf_tgt g_tgt;
static struct spdk_io_channel *g_ch;
static struct spdk_nvmf_poll_group *g_pg;

/* Two hosts, each with its connection and its reservation command */
struct host {
	struct spdk_nvmf_qpair	qpair;
	struct spdk_nvmf_request *req;
};
static struct host g_a, g_b;

static void
host_connect(struct host *h, struct spdk_nvmf_ctrlr *ctrlr)
{
	h->qpair.group = g_pg;
	h->qpair.ctrlr = ctrlr;
	TAILQ_INIT(&h->qpair.outstanding);
	TAILQ_INSERT_TAIL(&g_pg->qpairs, &h->qpair, link);
}

static void
host_init(struct host *h, struct spdk_nvmf_ctrlr *ctrlr)
{
	memset(h, 0, sizeof(*h));
	h->req = ut_reservation_build_req(16);
	h->req->qpair = &h->qpair;
	h->req->cmd->nvme_cmd.nsid = 1;
	host_connect(h, ctrlr);
}

static void
setup(void)
{
	ut_reservation_init();
	g_subsystem.thread = spdk_get_thread();
	g_subsystem.tgt = &g_tgt;
	spdk_io_device_register(&g_tgt, nvmf_tgt_reservation_create_poll_group,
				nvmf_tgt_reservation_destroy_poll_group,
				sizeof(struct spdk_nvmf_poll_group), NULL);
	g_ch = spdk_get_io_channel(&g_tgt);
	SPDK_CU_ASSERT_FATAL(g_ch != NULL);
	g_pg = spdk_io_channel_get_ctx(g_ch);
	host_init(&g_a, &g_ctrlr1_A);
	host_init(&g_b, &g_ctrlr_B);
}

static void
teardown(void)
{
	CU_ASSERT(reservations_get_count(&g_ns) == 0);
	spdk_put_io_channel(g_ch);
	spdk_io_device_unregister(&g_tgt, NULL);
	poll_threads();
	ut_reservation_free_req(g_a.req);
	ut_reservation_free_req(g_b.req);
	ut_reservation_deinit();
	g_subsystem.tgt = NULL;
	g_subsystem.thread = NULL;
}

static void
host_send(struct host *h)
{
	h->req->rsp->nvme_cpl.status.sc = SPDK_NVME_SC_INVALID_FIELD;
	nvmf_ns_reservation_request(h->req);
}

static void
send_register(struct host *h, uint64_t key)
{
	ut_reservation_build_register_request(h->req, SPDK_NVME_RESERVE_REGISTER_KEY, 0, 0, 0, key);
	host_send(h);
}

static void
send_acquire(struct host *h, uint8_t action, uint64_t key, uint64_t preempted)
{
	ut_reservation_build_acquire_request(h->req, action, 0, SPDK_NVME_RESERVE_WRITE_EXCLUSIVE,
					     key, preempted);
	host_send(h);
}

/* Its command came out of the queue with this answer */
static void
check_answer(struct host *h, uint8_t sc)
{
	poll_threads();
	CU_ASSERT(!h->req->reservation_queued);
	CU_ASSERT(h->req->rsp->nvme_cpl.status.sct == SPDK_NVME_SCT_GENERIC);
	CU_ASSERT(h->req->rsp->nvme_cpl.status.sc == sc);
}

/* The first PREEMPT-AND-ABORT of the namespace is refused before it has a context. Another
 * host's command waits behind it. */
static void
test_refused_before_its_context(void)
{
	static const struct {
		const char	*why;
		bool		registered;
		bool		no_memory;
		uint8_t		sc;
	} cases[] = {
		{ "not a registrant", false, false, SPDK_NVME_SC_RESERVATION_CONFLICT },
		{ "another key than its own", true, false, SPDK_NVME_SC_RESERVATION_CONFLICT },
		{ "no memory for the context", true, true, SPDK_NVME_SC_INTERNAL_DEVICE_ERROR },
	};
	struct spdk_nvmf_registrant *holder;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		setup();
		send_register(&g_a, KEY_A);
		check_answer(&g_a, SPDK_NVME_SC_SUCCESS);
		send_acquire(&g_a, SPDK_NVME_RESERVE_ACQUIRE, KEY_A, 0);
		check_answer(&g_a, SPDK_NVME_SC_SUCCESS);
		if (cases[i].registered) {
			send_register(&g_b, KEY_B);
			check_answer(&g_b, SPDK_NVME_SC_SUCCESS);
		}
		holder = g_ns.holder;

		g_ut_faults.at = cases[i].no_memory ? 1 : 0;
		ut_faults_on();
		send_acquire(&g_b, SPDK_NVME_RESERVE_PREEMPT_ABORT,
			     cases[i].no_memory ? KEY_B : 0xbad, KEY_A);
		ut_faults_off();
		CU_ASSERT(ut_fault_fired() == cases[i].no_memory);
		send_acquire(&g_a, SPDK_NVME_RESERVE_ACQUIRE, KEY_A, 0);
		check_answer(&g_b, cases[i].sc);
		check_answer(&g_a, SPDK_NVME_SC_SUCCESS);
		CU_ASSERT(holder != NULL && g_ns.holder == holder);
		CU_ASSERT(g_ns.crkey == KEY_A);

		/* Asked as it must be, it preempts */
		send_register(&g_b, KEY_B);
		poll_threads();
		send_acquire(&g_b, SPDK_NVME_RESERVE_PREEMPT_ABORT, KEY_B, KEY_A);
		check_answer(&g_b, SPDK_NVME_SC_SUCCESS);
		CU_ASSERT(g_ns.crkey == KEY_B);
		CU_ASSERT(nvmf_ns_reservation_get_registrant(&g_ns, &g_ctrlr1_A.hostid) == NULL);
		teardown();
	}
}

/* B preempted A, and nobody's I/O waits any more. A came back since, on a poll group that did
 * not exist then: the next command, whatever it is, does not make A's I/O wait for that abort. */
static void
test_poll_group_born_after_the_abort(void)
{
	struct spdk_nvmf_subsystem_pg_ns_info *pg_ns;
	struct spdk_nvmf_request io = {};
	union nvmf_h2c_msg cmd = {};

	setup();
	send_register(&g_a, KEY_A);
	send_register(&g_b, KEY_B);
	poll_threads();
	send_acquire(&g_b, SPDK_NVME_RESERVE_PREEMPT_ABORT, KEY_B, KEY_A);
	check_answer(&g_b, SPDK_NVME_SC_SUCCESS);
	CU_ASSERT(g_ns.preempt_abort != NULL && g_ns.preempt_abort->hostids_gen == 1);

	spdk_put_io_channel(g_ch);
	poll_threads();
	g_ch = spdk_get_io_channel(&g_tgt);
	SPDK_CU_ASSERT_FATAL(g_ch != NULL);
	g_pg = spdk_io_channel_get_ctx(g_ch);
	host_connect(&g_a, &g_ctrlr1_A);
	host_connect(&g_b, &g_ctrlr_B);
	cmd.nvme_cmd.opc = SPDK_NVME_OPC_READ;
	cmd.nvme_cmd.nsid = 1;
	io.cmd = &cmd;
	io.qpair = &g_a.qpair;
	TAILQ_INSERT_TAIL(&g_a.qpair.outstanding, &io, link);

	send_register(&g_a, KEY_A);
	check_answer(&g_a, SPDK_NVME_SC_SUCCESS);
	pg_ns = &g_pg->sgroups[g_subsystem.id].ns_info[0];
	CU_ASSERT(pg_ns->preempt_abort.io_waiting == 0);
	CU_ASSERT(!io.reservation_waiting);
	/* it has the reservation's state all the same */
	CU_ASSERT(spdk_uuid_compare(&pg_ns->reg_hostid[0], &g_ctrlr_B.hostid) == 0);
	CU_ASSERT(spdk_uuid_compare(&pg_ns->reg_hostid[1], &g_ctrlr1_A.hostid) == 0);
	teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_files;

	CU_initialize_registry();
	suite = CU_add_suite("nvmf_reservation", NULL, NULL);
	CU_ADD_TEST(suite, test_refused_before_its_context);
	CU_ADD_TEST(suite, test_poll_group_born_after_the_abort);

	allocate_threads(1);
	set_thread(0);
	failures = spdk_ut_run_tests(argc, argv, NULL);
	free_threads();
	CU_cleanup_registry();
	return failures;
}
