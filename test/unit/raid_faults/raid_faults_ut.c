/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Everything of the raid module that can fail, failed: each allocation, submission, channel,
 * descriptor, lock and quiesce on a line the series wrote, and each I/O of a member, one after
 * the other, then with all that follow (../ut_faults.h).
 *
 * Whatever failed, the same is asked: the act answers once, and says what it did; no write the
 * host was acknowledged is lost, neither while the raid serves nor after a power cut and a new
 * create; the members that serve hold the same; nothing stays held, quiesced or under way; and
 * the same act, without a fault, succeeds. */

#include "ut_raid_service.h"

/* ── Create ────────────────────────────────────────────────────────── */

static int
create_outside_a_view(void)
{
	return create(2, 0);
}

static int
create_in_a_view(void)
{
	return create(2, 1);
}

/* The module's own, which the RPC does not go through */
static int
create_by_the_module(void)
{
	return raid_create(SPDK_BDEV_RAID_LEVEL_RAID1, 0, true);
}

static struct {
	int	(*act)(void);
	/* the legs were members of the raid, and the last one was ejected since */
	bool	stamped;
} g_create;

static void
run_create(void)
{
	uint8_t i;
	int rc;

	bench_open(2);
	if (g_create.stamped) {
		SPDK_CU_ASSERT_FATAL(create(2, 1) == 0);
		raid_open();
		CU_ASSERT(host_write(0, DATA, 0x11) == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(host_write(0, DATA, 0x22) == 0);
		raid_close();
	}

	ut_faults_on();
	rc = g_create.act();
	ut_faults_off();

	CU_ASSERT(rc == 0 || ut_fault_fired());
	CU_ASSERT((rc == 0) == (g_raid != NULL));
	if (rc != 0) {
		for (i = 0; i < 2; i++) {
			CU_ASSERT(leg_is_free(g_legs[i]));
			/* outside a view, a leg that took the superblock is refused as it is */
			if (g_create.act != create_in_a_view) {
				CU_ASSERT(rpc(rpc_bdev_raid_clear_superblock, "{'base_bdev':'%s'}",
					      g_legs[i]->name) == 0);
			}
		}
		CU_ASSERT(g_create.act() == 0);
	}
	raid_open();
	if (g_create.stamped) {
		CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]));
	} else if (rc == 0 || g_create.act != create_in_a_view) {
		CU_ASSERT(num_serving() == 2);
	} else {
		/* the leg that took the superblock of the first attempt is ahead of the other */
		CU_ASSERT(num_serving() > 0);
	}
	bench_close(2);
}

static void
test_create(void)
{
	int (*const acts[])(void) = {
		create_outside_a_view, create_in_a_view, create_by_the_module
	};
	size_t i;

	g_create.stamped = false;
	for (i = 0; i < SPDK_COUNTOF(acts); i++) {
		g_create.act = acts[i];
		CU_ASSERT(ut_each_fault(run_create) > 5);
	}
	g_create.act = create_in_a_view;
	g_create.stamped = true;
	CU_ASSERT(ut_each_fault(run_create) > 10);
}

/* ── Delete ────────────────────────────────────────────────────────── */

static struct {
	bool	clear_sb;
	/* a superblock write is under way on a leg that does not answer yet */
	bool	sb_write;
} g_delete;

static void
run_delete(void)
{
	static struct spdk_jsonrpc_request journal;

	bench_open_raid(2);
	ut_host_close(&g_host);
	if (g_delete.sb_write) {
		g_legs[1]->hold = true;
		rpc_start(&journal, rpc_bdev_raid_journal_view_epoch,
			  "{'name':'r','view_epoch':2,'expected_incarnation':'ut'}");
		settle();
		CU_ASSERT(journal.answers == 0 && g_legs[1]->held == 1);
	}

	ut_faults_on();
	rpc_start(&g_rpc, rpc_bdev_raid_delete, "{'name':'r','clear_sb':%s}",
		  g_delete.clear_sb ? "true" : "false");
	settle();
	if (g_delete.sb_write) {
		CU_ASSERT(g_rpc.answers == 0 || ut_fault_fired());
		g_legs[1]->hold = false;
		leg_release(g_legs[1]);
		settle();
		CU_ASSERT(journal.answers == 1);
	}
	ut_faults_off();
	settle();

	CU_ASSERT(g_rpc.answers == 1);
	CU_ASSERT(g_rpc.rc == 0 || ut_fault_fired());
	g_raid = raid_bdev_find_by_name("r");
	if (g_raid != NULL) {
		/* Upstream's: the delete marks the members for the destruct to let go of, and a
		 * removal under way that fails unmarks its own. That one is to be removed. */
		CU_ASSERT(g_delete.sb_write && ut_fault_fired());
		CU_ASSERT(g_raid->state == SPDK_BDEV_RAID_STATE_OFFLINE);
		CU_ASSERT(leg_is_free(g_legs[0]) && !leg_is_free(g_legs[1]));
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
	}
	restart(3);
	bench_end();
}

static void
test_delete(void)
{
	int i;

	for (i = 0; i < 4; i++) {
		g_delete.clear_sb = i & 1;
		g_delete.sb_write = i & 2;
		ut_each_fault(run_delete);
	}
}

/* ── What a raid in service does ───────────────────────────────────── */

/* A write that a member refuses is the others' to take, and that member's to leave for. */
static int
act_write(void)
{
	return host_io(SPDK_BDEV_IO_TYPE_WRITE, 4, 8, 0x22);
}

static int
act_write_zeroes(void)
{
	return host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 4, 8, 0);
}

static int
act_unmap(void)
{
	return host_io(SPDK_BDEV_IO_TYPE_UNMAP, 4, 8, 0);
}

static void
check_write(int rc)
{
	struct raid_base_bdev_info *base_info;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		base_info = member(g_legs[i]);
		if (base_info != NULL && !serves(g_legs[i])) {
			CU_ASSERT(base_info->is_failed && base_info->remove_error != 0);
		}
	}
	if (num_serving() > 0) {
		CU_ASSERT(g_scenario->act() == 0);
	}
}

static void
test_host_writes(void)
{
	static const struct scenario scenarios[] = {
		{ 2, NULL, act_write, check_write },
		{ 3, NULL, act_write, check_write },
		{ 2, NULL, act_write_zeroes, check_write },
		{ 2, NULL, act_unmap, check_write },
	};

	RUN(scenarios);
}

/* ── A member leaves, and comes back ───────────────────────────────── */

static int
act_remove(void)
{
	return rpc(rpc_bdev_raid_remove_base_bdev,
		   "{'name':'leg1','expected_incarnation':'ut'}");
}

static void
check_remove(int rc)
{
	if (rc != 0) {
		/* still a member, and as good as before */
		CU_ASSERT(serves(g_legs[1]));
		CU_ASSERT(act_remove() == 0);
	}
	CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
	CU_ASSERT(num_serving() == g_num_legs - 1 || disk_failed());
	CU_ASSERT(num_serving() > 0);
}

static void
prepare_leave(void)
{
	CU_ASSERT(act_remove() == 0);
}

/* What it misses lies in the first window and in the last. */
static void
prepare_leave_and_write(void)
{
	prepare_leave();
	CU_ASSERT(host_write(4, 8, 0x22) == 0);
	CU_ASSERT(host_write(DATA - 6, 4, 0x33) == 0);
	/* a full rebuild sends this window as zeroes */
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, WINDOW, WINDOW, 0) == 0);
}

/* The last attempt to rebuild a member, NULL when the registry had no memory for it. */
static struct raid_rebuild_outcome *
last_outcome(void)
{
	struct raid_rebuild_outcome *outcome, *last = NULL;

	TAILQ_FOREACH(outcome, &g_raid_rebuild_outcomes, link) {
		last = outcome;
	}
	return last;
}

/* A rebuild that is over: the member serves, or it is out, and the registry says which. */
static void
check_rebuilt(void)
{
	struct raid_rebuild_outcome *outcome = last_outcome();

	CU_ASSERT(!raid_bdev_has_process(g_raid));
	if (outcome != NULL) {
		if (outcome->state == RAID_REBUILD_OUTCOME_SUCCEEDED) {
			/* the superblock that says so is a write like another for its disk */
			CU_ASSERT(serves(g_legs[1]) || disk_failed());
		} else {
			CU_ASSERT(outcome->state == RAID_REBUILD_OUTCOME_FAILED);
			CU_ASSERT(!serves(g_legs[1]));
		}
	}
	rejoin(g_legs[1]);
}

static int
add(const char *how)
{
	int rc = rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1',"
		     "'expected_incarnation':'ut'%s}", how);

	settle_for(100 * 1000);
	return rc;
}

static int
act_add(void)
{
	return add("");
}

/* The target loses a block once it was copied: the verify of the rebuild tells, and copies it
 * again. */
static bool g_lost;

static void
lose_a_block(void)
{
	if (!g_lost && g_raid->process != NULL && g_raid->process->verify != NULL) {
		ut_fill(g_legs[1], DATA_OFFSET + 5, 1, 0x77);
		g_lost = true;
	}
}

static int
act_add_that_loses_a_block(void)
{
	g_lost = false;
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}");
	settle_with(lose_a_block);
	CU_ASSERT(g_lost || ut_fault_fired());
	CU_ASSERT(g_rpc.answers == 1);
	return g_rpc.rc;
}

static int
act_add_without_rebuild(void)
{
	return add(",'skip_rebuild':true");
}

/* Two threads have a channel of the raid: the second may refuse the member that the first took. */
static struct ut_host g_other_host;

static void
prepare_leave_with_two_hosts(void)
{
	prepare_leave();
	set_thread(1);
	ut_host_open(&g_other_host, "r", true);
	set_thread(0);
}

static int
act_add_write_only(void)
{
	return add(",'write_only':true");
}

static void
check_add(int rc)
{
	CU_ASSERT(rc == 0 || !serves(g_legs[1]));
	check_rebuilt();
}

static void
check_add_without_rebuild(int rc)
{
	CU_ASSERT(rc == 0 ? serves(g_legs[1]) || disk_failed() : !serves(g_legs[1]));
	rejoin(g_legs[1]);
}

static void
check_add_with_two_hosts(int rc)
{
	set_thread(1);
	CU_ASSERT(ut_host_read(&g_other_host, 0, DATA) != 0 ? num_serving() == 0 :
		  as_wanted(g_other_host.buf, "the raid, on the other thread"));
	ut_host_close(&g_other_host);
	set_thread(0);
	check_add_without_rebuild(rc);
}

static void
prepare_two_leave(void)
{
	prepare_leave();
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
}

/* From when leg1 is a member, there is no memory to take it out again. */
static void
refuse_the_removal(void)
{
	g_ut_no_quiesce = member(g_legs[1]) != NULL && member(g_legs[1])->is_configured;
}

static int
add_for_good(const char *how)
{
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev,
		  "{'raid_bdev':'r','base_bdev':'leg1','%s':true}", how);
	settle_with(refuse_the_removal);
	settle_for(100 * 1000);
	g_ut_no_quiesce = false;
	CU_ASSERT(g_rpc.answers == 1);
	return g_rpc.rc;
}

static int
act_add_without_rebuild_for_good(void)
{
	return add_for_good("skip_rebuild");
}

static int
act_add_write_only_for_good(void)
{
	return add_for_good("write_only");
}

static int
act_seeded_rebuild(void)
{
	int rc = rpc(rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg1',"
		     "'ranges':[{'offset_blocks':%d,'length_blocks':4},"
		     "{'offset_blocks':0,'length_blocks':%d}],'rebuild_token':'t'}", DATA - 6,
		     2 * WINDOW);

	settle_for(100 * 1000);
	return rc;
}

static int
act_seeded_rebuild_from_epoch(void)
{
	int rc;

	g_cbt.ranges[0] = (struct vbdev_cbt_range) { 0, 2 * WINDOW };
	g_cbt.ranges[1] = (struct vbdev_cbt_range) { DATA - 6, 4 };
	g_cbt.num_ranges = 2;
	rc = rpc(rpc_bdev_raid_start_seeded_rebuild_from_epoch, "{'name':'r','base_bdev':'leg1',"
		 "'cbt_bdev':'c','epoch_id':'e','rebuild_token':'t'}");
	settle_for(100 * 1000);
	return rc;
}

/* A member that takes the writes and serves no read, until its seeded rebuild. */
static void
check_add_write_only(int rc)
{
	struct raid_base_bdev_info *base_info = member(g_legs[1]);

	CU_ASSERT(!serves(g_legs[1]));
	if (rc == 0 && base_info != NULL) {
		CU_ASSERT(base_info->write_only_pending);
		/* asked for again, it is already so */
		CU_ASSERT(act_add_write_only() == 0);
		CU_ASSERT(act_seeded_rebuild() == 0);
		CU_ASSERT(serves(g_legs[1]));
	}
	rejoin(g_legs[1]);
}

/* leg1 is still in its slot after an add that failed, and gets no write: nobody takes it for a
 * member that has the data, or that only waits for its seeds. */
static void
check_add_for_good(int rc)
{
	const struct raid_bdev_superblock *sb;

	if (rc != 0 && member(g_legs[1]) != NULL) {
		CU_ASSERT(!serves(g_legs[1]));
		CU_ASSERT(host_write(4, 8, 0x55) == 0);
		CU_ASSERT(act_seeded_rebuild() != 0);
		set_thread(1);
		ut_host_open(&g_other_host, "r", true);
		CU_ASSERT(ut_host_read(&g_other_host, 0, DATA) == 0 &&
			  as_wanted(g_other_host.buf, "the raid, on another thread"));
		ut_host_close(&g_other_host);
		set_thread(0);
		/* the superblock that says that leg2 is back says nothing of leg1 */
		rejoin(g_legs[2]);
		sb = (const struct raid_bdev_superblock *)g_legs[0]->durable;
		CU_ASSERT(sb->base_bdevs[raid_bdev_base_bdev_slot(member(g_legs[1]))].state !=
			  RAID_SB_BASE_BDEV_CONFIGURED);
	}
	rejoin(g_legs[1]);
	rejoin(g_legs[2]);
}

static void
prepare_write_only(void)
{
	prepare_leave_and_write();
	CU_ASSERT(act_add_write_only() == 0);
	CU_ASSERT(host_write(6, 2, 0x44) == 0);
}

static void
check_seeded_rebuild(int rc)
{
	if (rc != 0) {
		/* nothing has begun: the member still waits for it */
		CU_ASSERT(member(g_legs[1]) != NULL && !serves(g_legs[1]));
		CU_ASSERT(g_scenario->act() == 0);
		CU_ASSERT(serves(g_legs[1]));
	}
	check_rebuilt();
}

static void
test_membership(void)
{
	static const struct scenario scenarios[] = {
		{ 2, NULL, act_remove, check_remove },
		{ 3, NULL, act_remove, check_remove },
		{ 2, prepare_leave_and_write, act_add, check_add },
		{ 2, prepare_leave_and_write, act_add, check_add, true },
		{ 2, prepare_leave_and_write, act_add_that_loses_a_block, check_add },
		{ 2, prepare_leave, act_add_without_rebuild, check_add_without_rebuild },
		{
			2, prepare_leave_with_two_hosts, act_add_without_rebuild,
			check_add_with_two_hosts
		},
		{ 2, prepare_leave_and_write, act_add_write_only, check_add_write_only },
		{ 3, prepare_two_leave, act_add_without_rebuild_for_good, check_add_for_good },
		{ 3, prepare_two_leave, act_add_write_only_for_good, check_add_for_good },
		{ 2, prepare_write_only, act_seeded_rebuild, check_seeded_rebuild },
		{ 2, prepare_write_only, act_seeded_rebuild_from_epoch, check_seeded_rebuild },
	};

	RUN(scenarios);
}

/* ── Who owns the raid ─────────────────────────────────────────────── */

/* As it comes back from a reassembly */
static void
prepare_unclaimed(void)
{
	free(g_raid->incarnation);
	g_raid->incarnation = NULL;
}

static int
act_claim(void)
{
	return rpc(rpc_bdev_raid_claim, "{'name':'r','incarnation':'ut'}");
}

static void
check_claim(int rc)
{
	if (rc != 0) {
		CU_ASSERT(g_raid->incarnation == NULL);
		CU_ASSERT(act_claim() == 0);
	}
	CU_ASSERT(raid_bdev_check_incarnation(g_raid, "ut") == 0);
	CU_ASSERT(act_claim() == -EEXIST);
}

static int
act_journal(void)
{
	return rpc(rpc_bdev_raid_journal_view_epoch,
		   "{'name':'r','view_epoch':5,'expected_incarnation':'ut'}");
}

/* Acknowledged, the epoch is on the media of every member that serves. */
static void
check_journal(int rc)
{
	const struct raid_bdev_superblock *sb;
	uint8_t i;

	if (rc != 0) {
		CU_ASSERT(act_journal() == 0);
	}
	for (i = 0; i < g_num_legs; i++) {
		if (serves(g_legs[i])) {
			sb = (const struct raid_bdev_superblock *)g_legs[i]->durable;
			CU_ASSERT(sb->view_epoch == 5);
		}
	}
}

static void
test_ownership(void)
{
	static const struct scenario scenarios[] = {
		{ 2, prepare_unclaimed, act_claim, check_claim },
		{ 2, NULL, act_journal, check_journal },
	};

	RUN(scenarios);
}

/* ── The superblock of a leg that no raid holds ────────────────────── */

static int
clear(void)
{
	return rpc(rpc_bdev_raid_clear_superblock, "{'base_bdev':'leg1'}");
}

static void
run_clear(void)
{
	int rc;

	bench_open_raid(2);
	raid_close();

	ut_faults_on();
	rc = clear();
	ut_faults_off();

	CU_ASSERT(rc == 0 || ut_fault_fired());
	CU_ASSERT(leg_is_free(g_legs[1]));
	if (rc != 0) {
		CU_ASSERT(clear() == 0);
	}
	restart(2);
	/* it comes back as a leg of no raid, which has nothing to vouch for its content */
	CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]));
	bench_end();
}

static int
restamp(void)
{
	char member_uuid[SPDK_UUID_STRING_LEN], source_uuid[SPDK_UUID_STRING_LEN];

	spdk_uuid_fmt_lower(member_uuid, sizeof(member_uuid), &g_legs[1]->bdev.uuid);
	spdk_uuid_fmt_lower(source_uuid, sizeof(source_uuid), &g_legs[0]->bdev.uuid);
	return rpc(rpc_bdev_raid_restamp_copied_member, "{'base_bdev':'leg1','member_uuid':'%s',"
		   "'source_uuid':'%s','lineage':'" LINEAGE "'}", member_uuid, source_uuid);
}

/* A leg that was out is copied whole from its peer, and takes its standing. */
static void
run_restamp(void)
{
	int rc;

	bench_open_raid(2);
	prepare_leave_and_write();
	raid_close();
	memcpy(g_legs[1]->data, g_legs[0]->data, (DATA_OFFSET + DATA) * UT_BLOCKLEN);

	ut_faults_on();
	rc = restamp();
	ut_faults_off();

	CU_ASSERT(rc == 0 || ut_fault_fired());
	CU_ASSERT(leg_is_free(g_legs[1]));
	if (rc != 0) {
		CU_ASSERT(restamp() == 0);
	}
	restart(2);
	CU_ASSERT(num_serving() == 2);
	bench_end();
}

static void
test_superblock_of_a_leg(void)
{
	CU_ASSERT(ut_each_fault(run_clear) > 5);
	CU_ASSERT(ut_each_fault(run_restamp) > 5);
}

/* ── The flush of a raid5f ─────────────────────────────────────────── */

static uint8_t g_r5_legs;

static int
flush_r5(void)
{
	struct ut_host *h = &g_host;

	h->outstanding++;
	h->last_status = -EINPROGRESS;
	SPDK_CU_ASSERT_FATAL(spdk_bdev_flush_blocks(h->desc, h->ch, 0, 4, ut_host_done, h) == 0);
	settle();
	CU_ASSERT(h->outstanding == 0);
	return h->last_status;
}

/* What the host wrote is on the medium of every member once the flush is answered. */
static void
run_flush_raid5f(void)
{
	int rc;
	uint8_t i;

	bench_open(3);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 8, true) == 0);
	raid_open();
	CU_ASSERT(spdk_bdev_io_type_supported(&g_raid->bdev, SPDK_BDEV_IO_TYPE_FLUSH));
	CU_ASSERT(!spdk_bdev_io_type_supported(&g_raid->bdev, SPDK_BDEV_IO_TYPE_UNMAP));
	if (g_r5_legs == 2) {
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	}
	host_fill(0x11);

	ut_faults_on();
	rc = flush_r5();
	ut_faults_off();

	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc != 0) {
		CU_ASSERT(flush_r5() == 0);
	}
	for (i = 0; i < g_r5_legs; i++) {
		CU_ASSERT(memcmp(g_legs[i]->durable + DATA_OFFSET * UT_BLOCKLEN, leg_data(g_legs[i]),
				 DATA * UT_BLOCKLEN) == 0);
	}

	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

static void
test_flush_raid5f(void)
{
	for (g_r5_legs = 2; g_r5_legs <= 3; g_r5_legs++) {
		CU_ASSERT(ut_each_fault(run_flush_raid5f) >= 2u * g_r5_legs);
	}
}

/* ── The module ────────────────────────────────────────────────────── */

/* It starts with all that a retry needs, or it does not start. */
static void
run_init(void)
{
	int rc;

	legs_setup(0, 0);
	raid_bdev_exit();
	ut_faults_on();
	rc = raid_bdev_init();
	ut_faults_off();
	CU_ASSERT(rc == (ut_fault_fired() ? -ENOMEM : 0));
	if (rc != 0) {
		CU_ASSERT(raid_bdev_init() == 0);
	}
	legs_teardown();
}

static void
test_module_init(void)
{
	CU_ASSERT(ut_each_fault(run_init) >= 1);
}

/* ── The end ───────────────────────────────────────────────────────── */

static void
test_every_site_failed(void)
{
	static const struct ut_fault_excuse excuses[] = {
		{
			"SPDK_POLLER_REGISTER(raid_bdev_process_continue_poll,",
			"upstream's, unchanged: the diff has it moved, for what was added around it"
		},
		{ NULL, NULL },
	};

	CU_ASSERT(ut_faults_missed(excuses) == 0);
}

int
main(int argc, char **argv)
{
	static const char *const files[] = {
		"/bdev_raid.c", "/bdev_raid.h", "/bdev_raid_sb.c", "/bdev_raid_outcomes.c",
		"/bdev_raid_rpc.c", "/raid1.c", "/raid5f.c", "/ut_faulty_disk.h", NULL
	};
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	g_ut_faults.files = files;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("raid_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_create);
	CU_ADD_TEST(suite, test_delete);
	CU_ADD_TEST(suite, test_host_writes);
	CU_ADD_TEST(suite, test_membership);
	CU_ADD_TEST(suite, test_ownership);
	CU_ADD_TEST(suite, test_superblock_of_a_leg);
	CU_ADD_TEST(suite, test_flush_raid5f);
	CU_ADD_TEST(suite, test_module_init);
	/* the last: it counts what the others failed */
	CU_ADD_TEST(suite, test_every_site_failed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
