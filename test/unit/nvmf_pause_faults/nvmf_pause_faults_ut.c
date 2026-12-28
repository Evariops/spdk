/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The standing pause of a subsystem (nvmf_subsystem_pause and nvmf_subsystem_resume), with every
 * allocation on its way failed in its turn: those of its RPCs, and those of the state changes of
 * subsystem.c and of the poll groups of nvmf.c, which it runs through. Whatever failed:
 *   - each request is answered, once: with an error, or with what was done;
 *   - a pause that says it stands holds the host's writes, one that was refused holds none;
 *   - no pause outlasts its deadline: the host writes again without anybody's help;
 *   - what failed can be asked again, and succeeds. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/nvmf/nvmf_pause_rpc.c/nvmf_pause_rpc_ut.c"
#undef main

/* What fails, and what must have */
static const char *const g_fails[] = {
	"lib/nvmf/nvmf_pause_rpc.c", "lib/nvmf/subsystem.c", "lib/nvmf/nvmf.c", NULL
};
static const char *const g_scope[] = { "lib/nvmf/nvmf_pause_rpc.c", NULL };

#define TTL_MS		20000
#define TTL		",\"ttl_ms\":20000"
#define PAUSE		"nvmf_subsystem_pause", "{\"nqn\":\"" UT_NQN "\"" TTL "}"
#define RESUME		"nvmf_subsystem_resume", "{\"nqn\":\"" UT_NQN "\",\"token\":\"%s\"}"
#define FORCE		"nvmf_subsystem_resume", "{\"nqn\":\"" UT_NQN "\",\"force\":true}"

static void
time_passes(uint32_t ms)
{
	for (; ms > 0; ms -= 1000) {
		spdk_delay_us(1000 * 1000);
		poll_threads();
	}
}

/* The host writes through each poll group, and it is as it should be: held, or done. */
static void
check_writes(bool held)
{
	static struct ut_cmd w[UT_THREADS];
	int i;

	for (i = 0; i < UT_THREADS; i++) {
		ut_write(&w[i], i, 1);
		CU_ASSERT(w[i].at_bdev == !held);
	}
	if (held) {
		/* The deadline, without anybody's help: twice, if the first resume failed. */
		time_passes(2 * TTL_MS);
	}
	for (i = 0; i < UT_THREADS; i++) {
		ut_write_done(&w[i]);
	}
	CU_ASSERT(g_ss->state == SPDK_NVMF_SUBSYSTEM_ACTIVE);
	CU_ASSERT(TAILQ_EMPTY(&g_paused));
}

/* The token of an answer, or NULL */
static const char *
token_of(const struct spdk_jsonrpc_request *request)
{
	static char token[64];
	const char *tok = strstr(request->msg, "\"token\":\"");

	if (request->error != 0 || tok == NULL) {
		return NULL;
	}
	snprintf(token, sizeof(token), "%s", tok + strlen("\"token\":\""));
	*strchrnul(token, '"') = '\0';
	return token;
}

/* All works, once nothing fails: a pause holds, and its own resume ends it. */
static void
check_works(void)
{
	char token[64];

	check_writes(false);
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	ut_check_resume(token, true, true);
	check_writes(false);
}

/* The host writes while the pause is asked for: it drains. */
static void
run_pause(void)
{
	struct spdk_jsonrpc_request pause;
	struct ut_cmd inflight;

	ut_setup();
	ut_write(&inflight, 1, 1);
	ut_faults_on();
	ut_rpc_start(&pause, PAUSE);
	CU_ASSERT(!pause.replied || pause.error != 0);
	ut_write_done(&inflight);
	ut_faults_off();

	CU_ASSERT(pause.replied);
	CU_ASSERT(pause.error == 0 || ut_fault_fired());
	check_writes(pause.error == 0);
	check_works();
	ut_teardown();
}

/* Asked for again while it stands: the same barrier, whose deadline is put off, or an error. */
static void
run_pause_again(void)
{
	struct spdk_jsonrpc_request again;
	struct ut_cmd w;
	char token[64];

	ut_setup();
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	time_passes(TTL_MS / 2);
	ut_faults_on();
	ut_rpc_start(&again, PAUSE);
	ut_faults_off();

	CU_ASSERT(again.replied);
	CU_ASSERT(again.error == 0 || ut_fault_fired());
	if (again.error == 0) {
		CU_ASSERT_STRING_EQUAL(token_of(&again), token);
		ut_write(&w, 1, 1);
		time_passes(TTL_MS - 1000);
		/* as long as it said */
		ut_check_held(&w);
		time_passes(1000);
		ut_write_done(&w);
	} else {
		check_writes(true);
	}
	check_works();
	ut_teardown();
}

/* The subsystem gets a namespace under the pause, and the poll groups are not told: they open it
 * at the resume, which is where a resume that has begun can fail. */
static void
namespace_joins(void)
{
	ut_bdev_event(1, SPDK_BDEV_EVENT_REMOVE);
	poll_threads();
	CU_ASSERT(spdk_nvmf_subsystem_add_ns_ext(g_ss, "bdev2", NULL, 0, NULL) == 2);
}

static bool g_force, g_joins;
static int g_half_way;

static void
run_resume(void)
{
	struct spdk_jsonrpc_request resume;
	struct ut_cmd first, w;
	char token[64];
	bool half_way, began;

	ut_setup();
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	if (g_joins) {
		namespace_joins();
	}
	ut_write(&first, 0, 1);
	ut_write(&w, 1, 1);
	ut_faults_on();
	if (g_force) {
		ut_rpc_start(&resume, FORCE);
	} else {
		ut_rpc_start(&resume, RESUME, token);
	}
	ut_faults_off();
	half_way = !resume.replied;
	if (half_way) {
		/* Evariops 0179: the first poll group let its write through, then the second
		 * failed. The first pauses again, once its write is done. */
		CU_ASSERT(first.at_bdev && !w.at_bdev);
		ut_write_done(&first);
		g_half_way++;
	}

	CU_ASSERT(resume.replied);
	CU_ASSERT(resume.error == 0 || ut_fault_fired());
	if (resume.error != 0) {
		/* It stands: the same resume may be asked again. If nobody does, the deadline is
		 * left. The barrier is intact if no poll group was asked to resume. */
		began = strstr(resume.msg, "resume failed") != NULL;
		CU_ASSERT(began || !half_way);
		ut_check_held(&w);
		if (g_force) {
			time_passes(TTL_MS);
		} else {
			ut_check_resume(token, true, !began);
		}
	}
	if (!half_way) {
		ut_write_done(&first);
	}
	ut_write_done(&w);
	check_works();
	ut_teardown();
}

/* Nobody resumes: the deadline does, at its second try if the first found no memory. Evariops 0179:
 * unless the pause's owner comes between, who learns of a write let through by the first try. */
static void
run_deadline(void)
{
	struct ut_cmd first, w;
	char token[64];

	ut_setup();
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	if (g_joins) {
		namespace_joins();
	}
	ut_write(&first, 0, 1);
	ut_write(&w, 1, 1);
	ut_faults_on();
	time_passes(TTL_MS);
	ut_faults_off();
	CU_ASSERT(w.at_bdev || ut_fault_fired());
	if (first.at_bdev && !w.at_bdev) {
		ut_write_done(&first);
		ut_check_resume(token, true, false);
	} else {
		time_passes(TTL_MS);
		ut_write_done(&first);
	}
	ut_write_done(&w);
	check_works();
	ut_teardown();
}

/* The drain waits for a write that its bdev keeps. Its deadline ends it, or the fence path. */
static void
run_stuck_drain(void)
{
	struct spdk_jsonrpc_request pause, resume = { .replied = true };
	struct ut_cmd stuck, w;

	ut_setup();
	ut_write(&stuck, 1, 1);
	ut_faults_on();
	ut_rpc_start(&pause, PAUSE);
	ut_write(&w, 1, 1);
	if (g_force) {
		ut_rpc_start(&resume, FORCE);
	} else {
		time_passes(TTL_MS);
	}
	ut_faults_off();
	if (g_force && resume.error != 0 && !pause.replied) {
		/* the resume was refused: the deadline is left */
		time_passes(TTL_MS);
		CU_ASSERT(pause.error == -ETIMEDOUT);
	}

	CU_ASSERT(pause.replied);
	CU_ASSERT(pause.error == (g_force ? -ECANCELED : -ETIMEDOUT) || ut_fault_fired());
	CU_ASSERT(resume.replied);
	CU_ASSERT(resume.error == 0 || ut_fault_fired());
	ut_write_done(&w);
	ut_write_done(&stuck);
	check_works();
	ut_teardown();
}

/* What the target does of its own to a subsystem under a pause: it takes the new size of a
 * namespace, by a pause and a resume of its own. That may fail; the barrier holds. */
static void
run_resize_under_pause(void)
{
	struct ut_cmd w;
	char token[64];

	ut_setup();
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	ut_faults_on();
	g_bdevs[0].blockcnt = 2048;
	ut_bdev_event(0, SPDK_BDEV_EVENT_RESIZE);
	poll_threads();
	ut_faults_off();
	ut_write(&w, 1, 1);
	ut_check_held(&w);
	ut_check_resume(token, true, true);
	ut_write_done(&w);
	check_works();
	ut_teardown();
}

static void
test_pause(void)
{
	CU_ASSERT(ut_each_fault(run_pause) > 0);
	CU_ASSERT(ut_each_fault(run_pause_again) > 0);
}

static void
test_resume(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		g_joins = i > 0;
		g_force = false;
		CU_ASSERT(ut_each_fault(run_resume) > 0);
		g_force = true;
		CU_ASSERT(ut_each_fault(run_resume) > 0);
		CU_ASSERT(ut_each_fault(run_deadline) > 0);
	}
	CU_ASSERT(g_half_way > 0);
}

static void
test_stuck_drain(void)
{
	g_force = false;
	CU_ASSERT(ut_each_fault(run_stuck_drain) > 0);
	g_force = true;
	CU_ASSERT(ut_each_fault(run_stuck_drain) > 0);
}

static void
test_resize_under_pause(void)
{
	CU_ASSERT(ut_each_fault(run_resize_under_pause) > 0);
}

/* A command to the controller waits for the end of the pause too, and the next ones do not. */
static void
test_admin_commands_go_on(void)
{
	struct ut_cmd held, next;
	char token[64];

	ut_setup();
	snprintf(token, sizeof(token), "%s", ut_pause(TTL));
	ut_submit(&held, &g_admin_qpair, SPDK_NVME_OPC_GET_FEATURES, 0);
	CU_ASSERT(!held.completed);
	ut_check_resume(token, true, true);
	CU_ASSERT(held.completed);
	ut_submit(&next, &g_admin_qpair, SPDK_NVME_OPC_GET_FEATURES, 0);
	CU_ASSERT(next.completed);
	ut_teardown();
}

/* What a caller gets for a request that names nothing, or nothing that can be paused */
static void
test_refusals(void)
{
	static const struct {
		const char *method, *params;
		int error;
	} bad[] = {
		{ "nvmf_subsystem_pause", "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ "nvmf_subsystem_pause", "{\"nqn\":\"nqn.none\"}", -ENOENT },
		{ "nvmf_subsystem_pause", "{\"nqn\":\"" UT_NQN "\",\"tgt_name\":\"none\"}",
		  -ENODEV },
		{ "nvmf_subsystem_resume", "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ "nvmf_subsystem_resume", "{\"nqn\":\"nqn.none\"}", -ENOENT },
		{ "nvmf_subsystem_resume", "{\"nqn\":\"" UT_NQN "\",\"tgt_name\":\"none\"}",
		  -ENODEV },
	};
	struct spdk_jsonrpc_request request;
	struct ut_cmd w;
	size_t i;

	ut_setup();
	for (i = 0; i < SPDK_COUNTOF(bad); i++) {
		ut_rpc_start(&request, bad[i].method, "%s", bad[i].params);
		CU_ASSERT(request.replied);
		CU_ASSERT(request.error == bad[i].error);
	}
	/* Longer than a host waits for an I/O: the answer says what it got. 0 is the default. */
	ut_rpc_start(&request, "nvmf_subsystem_pause", "{\"nqn\":\"" UT_NQN "\",\"ttl_ms\":60001}");
	CU_ASSERT(strstr(request.msg, "\"ttl_ms\":60000") != NULL);
	ut_write(&w, 1, 1);
	time_passes(59000);
	ut_check_held(&w);
	time_passes(1000);
	ut_write_done(&w);
	ut_rpc_start(&request, "nvmf_subsystem_pause", "{\"nqn\":\"" UT_NQN "\",\"ttl_ms\":0}");
	CU_ASSERT(strstr(request.msg, "\"ttl_ms\":30000") != NULL);
	time_passes(30000);
	check_writes(false);

	/* A subsystem without a namespace has nothing to drain: no barrier to speak of. */
	ut_bdev_event(0, SPDK_BDEV_EVENT_REMOVE);
	ut_bdev_event(1, SPDK_BDEV_EVENT_REMOVE);
	poll_threads();
	ut_rpc_start(&request, PAUSE);
	CU_ASSERT(request.replied && request.error == -EINVAL);
	ut_teardown();
}

static void
test_no_site_missed(void)
{
	struct ut_fault_site **i, *s;

	/* The state changes are upstream's: they failed for the pause to meet it. */
	g_ut_faults.files = g_scope;
	ut_faults_fork_only();
	UT_FAULT_FOREACH_SITE(i, s) {
		s->in_scope = 0;
	}
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_fails;

	CU_initialize_registry();
	suite = CU_add_suite("nvmf_pause_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_pause);
	CU_ADD_TEST(suite, test_resume);
	CU_ADD_TEST(suite, test_stuck_drain);
	CU_ADD_TEST(suite, test_resize_under_pause);
	CU_ADD_TEST(suite, test_admin_commands_go_on);
	CU_ADD_TEST(suite, test_refusals);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
