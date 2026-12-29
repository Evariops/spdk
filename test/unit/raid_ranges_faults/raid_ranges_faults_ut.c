/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What goes over ranges of a raid in service, with everything of it that can fail, failed (see
 * ../raid_faults/raid_faults_ut.c): bdev_raid_verify_ranges, bdev_raid_rebuild_ranges, the
 * correction of a member that failed a read, and the heat of the regions.
 *
 * A pass that says it is done has done it all, one that says that legs agree has compared them,
 * one that failed left the raid as it was, and either one may be asked for again. */

#include "ut_raid_service.h"

/* ── Verify ────────────────────────────────────────────────────────── */

/* The ranges are the windows of the service, in two chunks. */
#define RANGES	"'ranges':[{'start_lba':0,'num_blocks':16},{'start_lba':16,'num_blocks':24}]"

static int
act_verify(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'," RANGES "}");
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1);
	return g_rpc.rc;
}

/* With no range, the whole raid */
static int
act_verify_all(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1);
	return g_rpc.rc;
}

/* The registry, when it had memory for the pass, says what the answer said. */
static void
check_outcome(int rc, enum raid_rebuild_outcome_state state)
{
	struct raid_rebuild_outcome *outcome = raid_rebuild_outcome_find("v");

	if (outcome != NULL) {
		CU_ASSERT(outcome->state == (rc == 0 ? state : RAID_REBUILD_OUTCOME_FAILED));
		CU_ASSERT(rc == 0 || !outcome->verified);
	}
}

static void
check_verify(int rc)
{
	check_outcome(rc, RAID_REBUILD_OUTCOME_SUCCEEDED);
	CU_ASSERT(!g_raid->verify_active);
	if (rc != 0) {
		CU_ASSERT(g_scenario->act() == 0);
	}
	CU_ASSERT(rpc_told(&g_rpc, "'verified_blocks':40,'divergent_blocks':0,'complete':true"));
}

/* 1 MB/s: a chunk of 64 KiB waits for its turn. */
static void
prepare_slow_verify(void)
{
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'verify_nominal_mb_sec':1}") == 0);
}

static void
prepare_divergent(void)
{
	ut_fill(g_legs[1], DATA_OFFSET + 20, 1, 0x77);
}

static void
check_verify_divergent(int rc)
{
	check_outcome(rc, RAID_REBUILD_OUTCOME_DIVERGENT);
	if (rc != 0) {
		CU_ASSERT(act_verify() == 0);
	}
	CU_ASSERT(rpc_told(&g_rpc, "'verified_blocks':40,'divergent_blocks':24,'complete':true"));
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_ranges':[{'start_lba':16,'num_blocks':24}]"));
	CU_ASSERT(host_write(20, 1, 0x22) == 0);
}

static void
test_verify(void)
{
	static const struct scenario scenarios[] = {
		{ 2, NULL, act_verify, check_verify },
		{ 3, NULL, act_verify_all, check_verify },
		{ 2, prepare_slow_verify, act_verify, check_verify },
		{ 2, prepare_divergent, act_verify, check_verify_divergent },
	};

	RUN(scenarios);
}

/* ── The resync of what a crash left ───────────────────────────────── */

/* The raid stopped with writes under way in its first region and in this one. */
static void
suspect(uint64_t region)
{
	raid_wib_set(g_raid->wib->suspect, 0);
	raid_wib_set(g_raid->wib->suspect, region);
	g_raid->wib->num_suspects = 2;
}

static void
prepare_suspects(void)
{
	suspect(2);
	/* a write that one member got: either content will do, when it is the same everywhere */
	ut_fill(g_legs[1], DATA_OFFSET + 6, 2, 0x77);
	ut_fill(g_legs[1], DATA_OFFSET + 20, 1, 0x77);
	g_want[6] |= FILL(0x77);
	g_want[7] |= FILL(0x77);
	g_want[20] |= FILL(0x77);
}

/* Done once the members are known to hold the same there */
static int
act_resync(void)
{
	raid_bdev_resync(g_raid);
	settle_for(100 * 1000);
	return g_raid->wib->num_suspects == 0 ? 0 : -EIO;
}

/* A member that failed is rebuilt first: there is nothing to compare meanwhile. */
static void
check_resynced(int rc)
{
	CU_ASSERT(!g_raid->verify_active);
	if (raid_is_down() || num_serving() == 0) {
		return;
	}
	if (rc != 0) {
		rejoin(g_legs[0]);
		rejoin(g_legs[1]);
		CU_ASSERT(act_resync() == 0);
	}
}

static void
test_resync(void)
{
	static const struct scenario scenarios[] = {
		{ 2, prepare_suspects, act_resync, check_resynced },
	};

	RUN(scenarios);
}

/* ── A member that lost blocks ─────────────────────────────────────── */

/* leg1, which the host reads, answers no read, and what it would answer is wrong. */
static void
prepare_unreadable(void)
{
	CU_ASSERT(rpc(rpc_bdev_raid_set_read_preference, "{'name':'r','base_bdev':'leg1'}") == 0);
	ut_fill(g_legs[1], DATA_OFFSET + 6, 2, 0x77);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
}

static bool
leg1_is_right(void)
{
	return as_wanted(leg_data(g_legs[1]), "leg1");
}

/* The act went over what leg1 lost, or a member it needed left. A raid with none left to serve is
 * created again from what its disks can read: here all that was wanted. */
static void
check_repaired(int rc)
{
	if (rc != 0 && num_serving() == 2) {
		CU_ASSERT(g_scenario->act() == 0);
	}
	CU_ASSERT(!serves(g_legs[1]) || leg1_is_right());
	CU_ASSERT(num_serving() == 2 || disk_failed());
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	if (num_serving() == 0) {
		ut_fill(g_legs[1], DATA_OFFSET, DATA, 0x11);
	}
}

static int
act_repair(void)
{
	int rc = rpc(rpc_bdev_raid_rebuild_ranges, "{'name':'r'," RANGES "}");

	CU_ASSERT(rc != 0 || rpc_said(&g_rpc, "{'ranges_repaired':2}"));
	return rc;
}

/* The host reads from the other member, and nobody waits for the correction. */
static int
act_read(void)
{
	int rc = ut_host_read(&g_host, 4, 8);

	settle();
	CU_ASSERT(rc != 0 || (g_host.buf[0] == 0x11 &&
			      memcmp(g_host.buf, g_host.buf + 1, 8 * UT_BLOCKLEN - 1) == 0));
	return rc;
}

static void
check_corrected(int rc)
{
	CU_ASSERT(g_raid->num_repairs == 0);
	CU_ASSERT(rc == 0 || disk_failed());
	CU_ASSERT(ut_fault_fired() || leg1_is_right());
	/* the correction may have been given up: the next read asks for one again */
	check_repaired(-EIO);
}

static void
test_repair(void)
{
	static const struct scenario scenarios[] = {
		{ 2, prepare_unreadable, act_repair, check_repaired },
		{ 2, prepare_unreadable, act_read, check_corrected },
	};

	RUN(scenarios);
}

/* ── Heat ──────────────────────────────────────────────────────────── */

static int
act_enable_heat(void)
{
	return rpc(rpc_vbdev_nexus_enable_heat, "{'name':'r','region_mib':1}");
}

static int
act_disable_heat(void)
{
	return rpc(rpc_vbdev_nexus_disable_heat, "{'name':'r'}");
}

static void
prepare_heat(void)
{
	CU_ASSERT(act_enable_heat() == 0);
}

/* The raid is then deleted with its heat. */
static void
check_heat_enabled(int rc)
{
	if (rc != 0) {
		CU_ASSERT(g_raid->tier_heat == NULL);
		CU_ASSERT(act_enable_heat() == 0);
	}
	CU_ASSERT(host_write(0, 1, 0x22) == 0);
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'regions':[{'region':0,'reads':0,'writes':1,"));
}

static void
check_heat_disabled(int rc)
{
	if (rc != 0) {
		/* it still counts, and nothing was lost */
		CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r'}") == 0);
		CU_ASSERT(act_disable_heat() == 0);
	}
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r'}") == -ENODEV);
}

static void
test_heat(void)
{
	static const struct scenario scenarios[] = {
		{ 2, NULL, act_enable_heat, check_heat_enabled },
		{ 2, prepare_heat, act_disable_heat, check_heat_disabled },
	};

	RUN(scenarios);
}

/* ── raid5f ────────────────────────────────────────────────────────── */

/* Five stripes of two strips of data and one of parity, 40 blocks in all: the ranges above are of
 * whole stripes. */
#define R5_LEGS		3
#define R5_STRIP	4
#define R5_LEG_BLOCKS	(DATA_OFFSET + DATA / (R5_LEGS - 1))

static const struct r5_scenario {
	void	(*prepare)(void);
	int	(*act)(void);
	/* what a pass that is done says; NULL: the host's read, whose correction says nothing */
	const char *said;
	/* 0x77 is left where the member lost its blocks */
	bool	left;
} *g_r5;

static bool
r5_leg1_is_right(void)
{
	return !ut_holds(g_legs[1], DATA_OFFSET + 6, 2, 0x77) &&
	       !ut_holds(g_legs[1], DATA_OFFSET + 2, 2, 0x77);
}

static void
run_raid5f(void)
{
	const char *clean = "'verified_blocks':40,'divergent_blocks':0,'complete':true";
	int rc;

	legs_setup(R5_LEGS, R5_LEG_BLOCKS);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F,
					 R5_STRIP * UT_BLOCKLEN / 1024, true) == 0);
	SPDK_CU_ASSERT_FATAL(g_raid->bdev.blockcnt == DATA);
	host_open();
	host_fill(0x11);
	if (g_r5->prepare != NULL) {
		g_r5->prepare();
	}

	ut_faults_on();
	rc = g_r5->act();
	ut_faults_off();
	settle();

	CU_ASSERT(rc == 0 || ut_fault_fired());
	CU_ASSERT(g_raid->num_repairs == 0 && !g_raid->verify_active);
	CU_ASSERT(g_raid->num_base_bdevs_operational == R5_LEGS);
	if (g_r5->said == NULL) {
		/* the correction may have been given up: the next read asks for one again */
		CU_ASSERT(r5_leg1_is_right() || ut_fault_fired());
		CU_ASSERT(g_r5->act() == 0);
	} else {
		if (rc != 0) {
			CU_ASSERT(g_r5->act() == 0);
		}
		CU_ASSERT(rpc_told(&g_rpc, g_r5->said));
	}
	CU_ASSERT(r5_leg1_is_right() == !g_r5->left);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = false;

	/* the data is the host's, the parity goes with it, and no stripe is held */
	if (g_r5->left) {
		host_fill(0x11);
	}
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0);
	CU_ASSERT(g_host.buf[0] == 0x11 &&
		  memcmp(g_host.buf, g_host.buf + 1, DATA * UT_BLOCKLEN - 1) == 0);
	CU_ASSERT(act_verify() == 0 && rpc_told(&g_rpc, clean));
	host_fill(0x22);
	CU_ASSERT(act_verify() == 0 && rpc_told(&g_rpc, clean));

	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* In the second stripe, a strip of data */
static void
prepare_r5_divergent(void)
{
	ut_fill(g_legs[1], DATA_OFFSET + 6, 2, 0x77);
}

static void
prepare_r5_unreadable(void)
{
	prepare_r5_divergent();
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
}

/* In the first stripe, half of a strip of data */
static void
prepare_r5_unread(void)
{
	ut_fill(g_legs[1], DATA_OFFSET + 2, 2, 0x77);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
}

/* The host gets it from the other members, and nobody waits for the correction. */
static int
act_r5_read(void)
{
	int rc = ut_host_read(&g_host, R5_STRIP + 2, 2);

	settle();
	CU_ASSERT(rc != 0 || (g_host.buf[0] == 0x11 &&
			      memcmp(g_host.buf, g_host.buf + 1, 2 * UT_BLOCKLEN - 1) == 0));
	return rc;
}

static void
prepare_r5_suspects(void)
{
	suspect(1);
	prepare_r5_divergent();
	prepare_r5_unread();
}

static void
test_raid5f(void)
{
	static const struct r5_scenario scenarios[] = {
		{ NULL, act_verify, "'verified_blocks':40,'divergent_blocks':0,'complete':true" },
		{
			prepare_r5_divergent, act_verify,
			"'divergent_ranges':[{'start_lba':8,'num_blocks':8}]", true
		},
		{ prepare_r5_unreadable, act_repair, "'ranges_repaired':2" },
		{ prepare_r5_unread, act_r5_read, NULL },
		{ prepare_r5_suspects, act_resync, NULL },
	};
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(scenarios); i++) {
		g_r5 = &scenarios[i];
		CU_ASSERT(ut_each_fault(run_raid5f) > 10);
	}
}

/* ── The end ───────────────────────────────────────────────────────── */

static void
test_every_site_failed(void)
{
	static const struct ut_fault_excuse excuses[] = {
		{ NULL, NULL },
	};

	CU_ASSERT(ut_faults_missed(excuses) == 0);
}

int
main(int argc, char **argv)
{
	static const char *const files[] = {
		"/bdev_raid_heat.c", "/bdev_raid_verify_ranges.c", "/bdev_raid_repair.c",
		"/bdev_raid_outcomes.c", "/ut_faulty_disk.h", NULL
	};
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	g_ut_faults.files = files;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("raid_ranges_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_verify);
	CU_ADD_TEST(suite, test_resync);
	CU_ADD_TEST(suite, test_repair);
	CU_ADD_TEST(suite, test_heat);
	CU_ADD_TEST(suite, test_raid5f);
	/* the last: it counts what the others failed */
	CU_ADD_TEST(suite, test_every_site_failed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
