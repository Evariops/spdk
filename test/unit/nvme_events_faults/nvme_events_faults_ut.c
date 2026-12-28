/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What an NVMe-oF target tells its host while it is connected: a namespace that comes, one that
 * grows, a path whose ANA state changes. The host handles the event with no wait (lib/nvme,
 * nvme_ctrlr.c and nvme_ns.c, 0072 and 0073), each command it needs going on at the end of the
 * one before. Every allocation of that chain fails in its turn, and the connection is reset in
 * the middle of it. Whatever happens:
 *   - the event ends, and the host's user is told: the target does not tell twice;
 *   - the next event is handled, and the host then sees what is.
 * The host, the target and the disks are those of nvme_local_faults. */

#include "spdk/stdinc.h"
#include "nvme/nvme_internal.h"

int bench_main(int argc, char **argv);
#define main bench_main
#include "../nvme_local_faults/nvme_local_faults_ut.c"
#undef main

#include "nvme/nvme_ctrlr.c"
#include "nvme/nvme_ns.c"

static const char *const g_events_scope[] = {
	"lib/nvme/nvme_ctrlr.c", "lib/nvme/nvme_ns.c", NULL
};

enum change { NS_GROWS, NS_COMES, ANA_CHANGES };

static struct {
	enum change	change;
	/* The host reads the list of the changed namespaces, or identifies the active ones. */
	bool		from_log;
	/* How often it happened */
	uint32_t	times;
	struct ut_disk	*more[2];
} g_ev;
static uint32_t g_told;

static void
log_read(void *buf, const struct spdk_nvme_cpl *cpl)
{
	free(buf);
}

/* As bdev_nvme, it reads the page that the driver was told not to read, or could not: until then
 * the target does not tell of another change. */
static void
told(void *arg, const struct spdk_nvme_cpl *cpl)
{
	void *buf = calloc(1, 4096);

	g_told++;
	SPDK_CU_ASSERT_FATAL(buf != NULL);
	CU_ASSERT(spdk_nvme_ctrlr_cmd_get_log_page(g_ctrlr, g_ev.change == ANA_CHANGES ?
			SPDK_NVME_LOG_ASYMMETRIC_NAMESPACE_ACCESS : SPDK_NVME_LOG_CHANGED_NS_LIST,
			SPDK_NVME_GLOBAL_NS_TAG, buf, 4096, 0, log_read, buf) == 0);
}

static void
ss_paused(bool paused)
{
	int status = 1;

	CU_ASSERT((paused ? spdk_nvmf_subsystem_pause(g_ss, 0, ss_status, &status) :
		   spdk_nvmf_subsystem_resume(g_ss, ss_status, &status)) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
}

/* The target's side of it */
static void
change(void)
{
	struct ut_disk *disk;
	int status = 1;

	g_ev.times++;
	if (g_ev.change == NS_GROWS) {
		CU_ASSERT(spdk_bdev_notify_blockcnt_change(&g_disk->bdev,
				(1 + g_ev.times) * BLOCKS) == 0);
		return;
	}
	ss_paused(true);
	if (g_ev.change == NS_COMES) {
		disk = ut_disk_create(g_ev.times == 1 ? "disk2" : "disk3", BLOCKS);
		g_ev.more[g_ev.times - 1] = disk;
		CU_ASSERT(spdk_nvmf_subsystem_add_ns_ext(g_ss, disk->name, NULL, 0, NULL) ==
			  1 + g_ev.times);
	} else {
		spdk_nvmf_subsystem_set_ana_state(g_ss, &g_trid, g_ev.times % 2 == 1 ?
						  SPDK_NVME_ANA_INACCESSIBLE_STATE :
						  SPDK_NVME_ANA_OPTIMIZED_STATE,
						  0, tgt_status, &status);
		poll_threads();
		CU_ASSERT(status == 0);
	}
	ss_paused(false);
}

/* The host sees what the last change made. */
static bool
host_sees(void)
{
	struct spdk_nvme_ns *ns = spdk_nvme_ctrlr_get_ns(g_ctrlr, 1);

	switch (g_ev.change) {
	case NS_GROWS:
		return spdk_nvme_ns_get_num_sectors(ns) == (1 + g_ev.times) * BLOCKS;
	case NS_COMES:
		ns = spdk_nvme_ctrlr_get_ns(g_ctrlr, 1 + g_ev.times);
		return spdk_nvme_ctrlr_is_active_ns(g_ctrlr, 1 + g_ev.times) &&
		       spdk_nvme_ns_get_num_sectors(ns) == BLOCKS;
	default:
		return spdk_nvme_ns_get_ana_state(ns) == (g_ev.times % 2 == 1 ?
				SPDK_NVME_ANA_INACCESSIBLE_STATE : SPDK_NVME_ANA_OPTIMIZED_STATE);
	}
}

static void
events_setup(void)
{
	setup();
	g_ss->opts.ana_reporting = true;
	SPDK_CU_ASSERT_FATAL(transport_add() == 0 && listen_on() == 0);
	memset(g_ev.more, 0, sizeof(g_ev.more));
	g_ev.times = 0;
	g_told = 0;
}

static void
host_listens(void)
{
	g_ctrlr->opts.disable_read_changed_ns_list_log_page = !g_ev.from_log;
	spdk_nvme_ctrlr_register_aer_callback(g_ctrlr, told, NULL);
}

static void
events_teardown(void)
{
	size_t i;

	host_leave();
	teardown_target();
	for (i = 0; i < SPDK_COUNTOF(g_ev.more); i++) {
		if (g_ev.more[i] != NULL) {
			ut_disk_free(g_ev.more[i]);
		}
	}
	teardown_bench();
}

static void
run_event(void)
{
	events_setup();
	SPDK_CU_ASSERT_FATAL(host_connect() == 0);
	host_listens();

	ut_faults_on();
	change();
	CU_ASSERT(TURN_UNTIL(g_told == 1 && g_ctrlr->async_event_in_progress == NULL));
	ut_faults_off();
	CU_ASSERT(host_sees() || ut_fault_fired());

	change();
	CU_ASSERT(TURN_UNTIL(g_told == 2));
	CU_ASSERT(host_sees());
	events_teardown();
}

static void
each_change(void (*run)(void))
{
	static const struct {
		const char	*what;
		enum change	change;
		bool		from_log;
	} cases[] = {
		{ "a namespace grows, from the log", NS_GROWS, true },
		{ "a namespace grows, no log", NS_GROWS, false },
		{ "a namespace comes, from the log", NS_COMES, true },
		{ "a namespace comes, no log", NS_COMES, false },
		{ "the ANA state changes", ANA_CHANGES, true },
	};
	unsigned int failures;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		failures = CU_get_number_of_failures();
		g_ev.change = cases[i].change;
		g_ev.from_log = cases[i].from_log;
		CU_ASSERT(ut_each_fault(run) > 0 || run != run_event);
		if (CU_get_number_of_failures() != failures) {
			printf("\n  %s\n", cases[i].what);
		}
	}
}

static void
test_event(void)
{
	each_change(run_event);
}

/* The host resets its connection while the event is on its way: the event ends without a word,
 * and the host sees what is because the reset looks at everything again. */
static void
run_reset_during_event(void)
{
	events_setup();
	SPDK_CU_ASSERT_FATAL(host_connect() == 0);
	host_listens();

	change();
	CU_ASSERT(TURN_UNTIL(g_ctrlr->async_event_in_progress != NULL));
	CU_ASSERT(g_told == 0);
	host_reset_start();
	CU_ASSERT(g_ctrlr->async_event_in_progress == NULL);
	CU_ASSERT(host_reset_end() == 0);
	CU_ASSERT(g_told == 0);
	CU_ASSERT(host_sees());

	change();
	CU_ASSERT(TURN_UNTIL(g_told == 1));
	CU_ASSERT(host_sees());
	events_teardown();
}

static void
test_reset_during_event(void)
{
	each_change(run_reset_during_event);
}

/* The ANA log page is read as the host connects, too: without it the connection is refused. */
static void
run_connect_ana(void)
{
	int rc;

	events_setup();
	ut_faults_on();
	rc = host_connect();
	ut_faults_off();
	CU_ASSERT((rc == 0) != ut_fault_fired());
	if (rc != 0) {
		CU_ASSERT(host_connect() == 0);
	}
	CU_ASSERT(host_sees());
	events_teardown();
}

static void
test_connect_reads_ana(void)
{
	g_ev.change = ANA_CHANGES;
	CU_ASSERT(ut_each_fault(run_connect_ana) > 0);
}

static void
test_no_event_site_missed(void)
{
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_events_scope;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("nvme_events_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_event);
	CU_ADD_TEST(suite, test_reset_during_event);
	CU_ADD_TEST(suite, test_connect_reads_ana);
	CU_ADD_TEST(suite, test_no_event_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
