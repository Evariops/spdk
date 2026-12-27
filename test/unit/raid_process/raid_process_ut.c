/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The passes that go over a raid1 while it serves, and what may come in the middle of one: the
 * raid is deleted, a member leaves by hand or with its disk, a disk fails, the host writes,
 * another thread opens the raid, another pass starts. Each comes at every turn of the pass, one
 * run for each: a turn is one poll of one thread that had something to do, or the end of one I/O
 * of a slow disk, the finest step at which two things of the module can cross.
 *
 * Wherever it comes: every request is answered once, no pass outlives the raid, nothing of it
 * writes after the raid is said to be deleted, and what the host was acknowledged is there,
 * also after a power cut. */

#include "ut_raid_service.h"

/* ── A pass, a turn at a time ──────────────────────────────────────── */

struct pass {
	const char	*name;
	uint8_t		num_legs;
	void		(*prepare)(void);
	/* sends g_rpc */
	void		(*start)(void);
	/* leg1 has yet to be given its data */
	bool		rebuilds;
	/* the host is paused for it: whoever adds leg1 as it is vouches that it misses nothing */
	bool		paused;
	/* the disks end an I/O when there is nothing else to do: what comes finds I/Os in flight */
	bool		slow_disks;
};

struct event {
	const char	*name;
	void		(*happen)(void);
	/* once all has settled, down to the end of the raid, which is then created again */
	void		(*check)(void);
	/* it waits for an I/O of the host: not with slow disks */
	bool		waits;
	/* the host writes: not when it is paused */
	bool		writes;
};

static const struct pass *g_pass;

/* The request of the event */
static struct spdk_jsonrpc_request g_other;

static bool
pass_is_over(void)
{
	return g_rpc.answers == 1 && !raid_bdev_has_process(g_raid) && g_raid->sb_write == NULL &&
	       !g_raid->verify_active && g_raid->num_repairs == 0;
}

static bool
poll_one_thread(int n)
{
	bool busy;

	if (n < UT_NUM_THREADS) {
		return poll_thread_times(n, 1);
	}
	n -= UT_NUM_THREADS;
	if (g_raid_threads[n] == NULL) {
		return false;
	}
	busy = spdk_thread_poll(g_raid_threads[n], 0, spdk_get_ticks()) > 0;
	if (spdk_thread_is_exited(g_raid_threads[n])) {
		spdk_thread_destroy(g_raid_threads[n]);
		g_raid_threads[n] = NULL;
	}
	return busy;
}

static void
hold_disks(bool hold)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		g_legs[i]->hold = hold;
		if (!hold) {
			leg_release(g_legs[i]);
		}
	}
}

/* The oldest I/O of all ends, on the thread that sent it. */
static void
end_an_io(struct ut_disk_io *io)
{
	struct spdk_thread *thread = spdk_get_thread();

	spdk_set_thread(spdk_bdev_io_get_thread(spdk_bdev_io_from_ctx(io)));
	ut_disk_release(io->disk, 1);
	spdk_set_thread(thread);
}

/* Polls the threads in turn until one had something to do. */
static void
turn(void)
{
	static const int num_threads = UT_NUM_THREADS + UT_MAX_RAID_THREADS;
	static int next;
	int i;

	for (i = 0; !poll_one_thread(next++ % num_threads); i++) {
		SPDK_CU_ASSERT_FATAL(i < 1000 * num_threads);
		if (i % num_threads == num_threads - 1) {
			if (!TAILQ_EMPTY(&g_ut_held)) {
				end_an_io(TAILQ_FIRST(&g_ut_held));
				return;
			}
			/* a pass held to its bandwidth */
			spdk_delay_us(10 * 1000);
		}
	}
}

/* Runs the event at each turn of the pass, and once more after its end. */
static uint32_t
at_each_turn(const struct pass *pass, const struct event *event)
{
	unsigned int failures;
	uint32_t at, i;
	bool over = false;

	g_pass = pass;
	for (at = 0; !over; at++) {
		failures = CU_get_number_of_failures();
		bench_open_raid(pass->num_legs);
		pass->prepare();
		memset(&g_other, 0, offsetof(struct spdk_jsonrpc_request, text));
		hold_disks(pass->slow_disks);
		pass->start();
		for (i = 0; i < at && !pass_is_over(); i++) {
			turn();
		}
		over = pass_is_over();
		event->happen();
		hold_disks(false);
		settle_for(SPDK_SEC_TO_USEC);

		CU_ASSERT(g_rpc.answers == 1);
		event->check();
		restart(9);
		bench_end();
		if (CU_get_number_of_failures() != failures) {
			printf("\n  %s at the turn %u of %s%s\n", event->name, at, pass->name,
			       over ? ", over" : "");
		}
		SPDK_CU_ASSERT_FATAL(at < 1000);
	}
	return at;
}

/* ── The passes ────────────────────────────────────────────────────── */

/* leg1 is out, and misses blocks of the first window and of the last. */
static void
prepare_out(void)
{
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(host_write(4, 8, 0x22) == 0);
	CU_ASSERT(host_write(DATA - 6, 4, 0x33) == 0);
}

/* 1 MB/s: each window of 64 KiB waits for the one before it. */
static void
prepare_out_and_slow(void)
{
	prepare_out();
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'rebuild_nominal_mb_sec':1}") == 0);
}

static void
start_rebuild(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}");
}

/* It missed nothing: it is put back as it is. */
static void
prepare_out_without_a_write(void)
{
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
}

static void
start_add_without_rebuild(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev,
		  "{'raid_bdev':'r','base_bdev':'leg1','skip_rebuild':true}");
}

static void
prepare_write_only(void)
{
	prepare_out();
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
}

static void
start_seeded_rebuild(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg1',"
		  "'ranges':[{'offset_blocks':4,'length_blocks':8},"
		  "{'offset_blocks':%d,'length_blocks':4}]}", DATA - 6);
}

static void
prepare_nothing(void)
{
}

#define RANGES	"'ranges':[{'start_lba':0,'num_blocks':16},{'start_lba':16,'num_blocks':24}]"

static void
start_verify(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_verify_ranges, "{'name':'r'," RANGES "}");
}

static void
start_repair(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_rebuild_ranges, "{'name':'r'," RANGES "}");
}

static const struct pass g_passes[] = {
	{ "a rebuild", 2, prepare_out, start_rebuild, true },
	{ "a rebuild of one of three", 3, prepare_out, start_rebuild, true },
	{ "a slow rebuild", 2, prepare_out_and_slow, start_rebuild, true },
	{ "a seeded rebuild", 2, prepare_write_only, start_seeded_rebuild, true },
	{
		"an add without a rebuild", 2, prepare_out_without_a_write,
		start_add_without_rebuild, true, true
	},
	{ "a verify", 2, prepare_nothing, start_verify },
	{ "a repair", 2, prepare_nothing, start_repair },
	{ "a rebuild of slow disks", 2, prepare_out, start_rebuild, true, false, true },
	{ "a verify of slow disks", 2, prepare_nothing, start_verify, false, false, true },
	{ "a repair of slow disks", 2, prepare_nothing, start_repair, false, false, true },
};

static void
at_each_turn_of_each_pass(const struct event *event)
{
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(g_passes); i++) {
		if ((event->writes && g_passes[i].paused) ||
		    (event->waits && g_passes[i].slow_disks)) {
			continue;
		}
		/* less would be a pass that did not go over the raid */
		CU_ASSERT(at_each_turn(&g_passes[i], event) > 10);
	}
}

/* Upstream's: from the start of its add until it is a member, which is once its superblock was
 * read, the raid neither lets go of a disk that goes, nor knows of itself going down with its
 * other member (raid_bdev_configure() asserts). What would do that comes after. */
static void
let_leg1_join(void)
{
	const struct raid_base_bdev_info *base_info = member(g_legs[1]);

	while (base_info != NULL && !base_info->is_configured) {
		turn();
	}
}

/* ── The raid is deleted ───────────────────────────────────────────── */

static uint64_t g_writes_at_answer;

static uint64_t
num_writes(void)
{
	uint64_t n = 0;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		n += g_legs[i]->count[SPDK_BDEV_IO_TYPE_WRITE] +
		     g_legs[i]->count[SPDK_BDEV_IO_TYPE_WRITE_ZEROES];
	}
	return n;
}

static void
note_answer(void)
{
	if (g_other.answers == 1 && g_writes_at_answer == 0) {
		g_writes_at_answer = num_writes();
	}
}

/* The host lets go of it first, without a turn for the raid. */
static void
delete_raid(void)
{
	if (g_pass->slow_disks) {
		/* upstream's too: a delete frees the member under the read of its superblock */
		let_leg1_join();
	}
	spdk_put_io_channel(g_host.ch);
	spdk_bdev_close(g_host.desc);
	free(g_host.buf);
	g_writes_at_answer = 0;
	rpc_start(&g_other, rpc_bdev_raid_delete, "{'name':'r','expected_incarnation':'ut'}");
	settle_with(note_answer);
	hold_disks(false);
	settle_with(note_answer);
	/* a pass held to its bandwidth is not waited for */
	CU_ASSERT(g_other.answers == 1);
}

static void
check_deleted(void)
{
	struct raid_rebuild_outcome *outcome;

	CU_ASSERT(g_other.answers == 1 && g_other.rc == 0);
	CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
	g_raid = NULL;
	CU_ASSERT(num_writes() == g_writes_at_answer);
	TAILQ_FOREACH(outcome, &g_raid_rebuild_outcomes, link) {
		CU_ASSERT(outcome->state != RAID_REBUILD_OUTCOME_RUNNING &&
			  outcome->state != RAID_REBUILD_OUTCOME_VERIFYING);
	}
}

static void
test_raid_deleted_during_a_pass(void)
{
	static const struct event event = { "raid deleted", delete_raid, check_deleted };

	at_each_turn_of_each_pass(&event);
}

/* ── A member leaves ───────────────────────────────────────────────── */

/* leg1 when the event came: its add was read, and it was no member yet */
static bool g_joining;

/* The leg whose disk went, if that is how it left */
static struct ut_disk *g_pulled;

static void
remove_member(const char *name)
{
	const struct raid_base_bdev_info *base_info = member(g_legs[1]);

	g_joining = base_info != NULL && !base_info->is_configured;
	rpc_start(&g_other, rpc_bdev_raid_remove_base_bdev,
		  "{'name':'%s','expected_incarnation':'ut'}", name);
}

static void
remove_target(void)
{
	remove_member("leg1");
}

static void
check_target_gone(void)
{
	CU_ASSERT(g_other.answers == 1);
	if (g_joining) {
		/* not there to be removed: its add goes on to its end */
		CU_ASSERT(g_other.rc == -ENODEV);
		CU_ASSERT(g_rpc.rc == 0 && serves(g_legs[1]));
	} else {
		CU_ASSERT(g_other.rc == 0);
		CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
		CU_ASSERT(num_serving() == g_num_legs - 1);
	}
	check_raid();
	raid_close();
}

/* The first of those that a rebuild copies from */
static void
remove_source(void)
{
	if (g_num_legs == 2) {
		let_leg1_join();
	}
	remove_member("leg0");
}

/* Without the last member that held all the data there is no raid. The one that was given a part
 * of it does not pass for the raid afterwards: the content is checked once it is created again. */
static void
check_source_gone(void)
{
	bool rebuilt = g_num_legs == 3 || !g_pass->rebuilds || (g_rpc.rc == 0 && !raid_is_down());

	/* The raid that goes down waits for its host, and the answer to the request for the raid.
	 * A disk that goes is let go of at once. */
	CU_ASSERT(g_other.answers == (rebuilt || g_pulled != NULL ? 1 : 0));
	CU_ASSERT(member(g_legs[0]) == NULL && leg_is_free(g_legs[0]));
	CU_ASSERT(raid_is_down() == !rebuilt);
	if (rebuilt) {
		CU_ASSERT(serves(g_legs[1]));
		check_raid();
	}
	raid_close();
	CU_ASSERT(g_other.answers == 1 && g_other.rc == 0);
}

static void
test_member_removed_during_a_pass(void)
{
	static const struct event target = { "leg1 removed", remove_target, check_target_gone };
	static const struct event source = { "leg0 removed", remove_source, check_source_gone };

	at_each_turn_of_each_pass(&target);
	at_each_turn_of_each_pass(&source);
}

static void
pulled(void *ctx, int rc)
{
	CU_ASSERT(rc == 0);
	/* as a request, for the checks that these share */
	g_other.answers++;
}

/* With its disk */
static void
pull(struct ut_disk *leg)
{
	let_leg1_join();
	g_joining = false;
	g_pulled = leg;
	spdk_bdev_unregister(&leg->bdev, pulled, NULL);
}

static void
plug_again(void)
{
	/* the raid let go of it, or the bdev layer would still wait */
	CU_ASSERT(g_other.answers == 1);
	SPDK_CU_ASSERT_FATAL(g_pulled->channels == 0);
	spdk_io_device_unregister(g_pulled, NULL);
	settle();
	ut_disk_plug(g_pulled);
	leg_plugged(g_pulled);
	g_pulled->bdev.write_cache = 1;
	g_pulled = NULL;
}

static void
pull_target(void)
{
	pull(g_legs[1]);
}

static void
check_target_pulled(void)
{
	check_target_gone();
	plug_again();
}

static void
pull_source(void)
{
	pull(g_legs[0]);
}

static void
check_source_pulled(void)
{
	check_source_gone();
	plug_again();
}

static void
test_disk_pulled_during_a_pass(void)
{
	static const struct event target = { "leg1 pulled", pull_target, check_target_pulled };
	static const struct event source = { "leg0 pulled", pull_source, check_source_pulled };

	at_each_turn_of_each_pass(&target);
	at_each_turn_of_each_pass(&source);
}

/* ── The host writes ───────────────────────────────────────────────── */

/* Over the end of a window, into blocks that leg1 missed, and into others */
static void
write_across_windows(void)
{
	CU_ASSERT(host_write(10, 8, 0x44) == 0);
	CU_ASSERT(host_write(DATA - 4, 4, 0x55) == 0);
}

/* The pass ended as if nothing had come. */
static void
check_pass_done(void)
{
	CU_ASSERT(g_rpc.rc == 0);
	CU_ASSERT(num_serving() == g_num_legs);
	check_raid();
	raid_close();
}

static void
test_host_writes_during_a_pass(void)
{
	static const struct event event = {
		"host write", write_across_windows, check_pass_done, true, true
	};

	at_each_turn_of_each_pass(&event);
}

/* ── Another thread opens the raid ─────────────────────────────────── */

static struct ut_host g_other_host;

static void
open_on_another_thread(void)
{
	set_thread(1);
	ut_host_open(&g_other_host, "r", true);
	CU_ASSERT(ut_host_read(&g_other_host, 0, DATA) == 0 &&
		  as_wanted(g_other_host.buf, "the raid, on another thread"));
	set_thread(0);
}

/* A write there reaches every member that serves at the end. */
static void
check_other_thread(void)
{
	uint64_t lba;

	set_thread(1);
	CU_ASSERT(ut_host_write(&g_other_host, 0, DATA, 0x66) == 0);
	CU_ASSERT(ut_host_read(&g_other_host, 0, DATA) == 0);
	ut_host_close(&g_other_host);
	set_thread(0);
	for (lba = 0; lba < DATA; lba++) {
		g_want[lba] = FILL(0x66);
	}
	check_pass_done();
}

static void
test_another_thread_during_a_pass(void)
{
	static const struct event event = {
		"raid opened on another thread", open_on_another_thread, check_other_thread, true
	};

	at_each_turn_of_each_pass(&event);
}

/* ── A disk fails ──────────────────────────────────────────────────── */

static void
fail_write_of_target(void)
{
	g_legs[1]->fail_next_writes = 1;
}

/* leg1 failed a write, of the pass or of the superblock, and is out; or no write came. */
static void
check_target_failed(void)
{
	bool failed = g_legs[1]->fail_next_writes == 0;

	g_legs[1]->fail_next_writes = 0;
	CU_ASSERT(serves(g_legs[1]) == !failed);
	CU_ASSERT(num_serving() == g_num_legs - (failed ? 1 : 0));
	check_raid();
	raid_close();
}

static void
fail_reads_of_source(void)
{
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
}

/* A pass that had to read leg0 failed, or found the content on another member. */
static void
check_source_unreadable(void)
{
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	CU_ASSERT(serves(g_legs[0]));
	check_raid();
	raid_close();
}

static void
test_disk_fails_during_a_pass(void)
{
	static const struct event target = {
		"a write of leg1 fails", fail_write_of_target, check_target_failed
	};
	static const struct event source = {
		"leg0 reads no more", fail_reads_of_source, check_source_unreadable
	};

	at_each_turn_of_each_pass(&target);
	at_each_turn_of_each_pass(&source);
}

/* ── Another pass starts ───────────────────────────────────────────── */

static void
start_other_verify(void)
{
	rpc_start(&g_other, rpc_bdev_raid_verify_ranges, "{'name':'r'}");
}

static void
start_other_repair(void)
{
	rpc_start(&g_other, rpc_bdev_raid_rebuild_ranges, "{'name':'r'," RANGES "}");
}

/* It is refused, or it goes over the raid too: neither spoils the one under way. */
static void
check_verified(void)
{
	CU_ASSERT(g_other.answers == 1);
	/* alone, leg0 has nothing to be compared with; or leg1 came meanwhile */
	CU_ASSERT(g_other.rc == 0 || g_other.rc == -EBUSY || g_other.rc == -EAGAIN ||
		  (g_other.rc == -EINVAL && g_pass->rebuilds && g_num_legs == 2));
	check_pass_done();
}

static void
check_repaired(void)
{
	CU_ASSERT(g_other.answers == 1);
	CU_ASSERT(g_other.rc == 0 || g_other.rc == -EBUSY ||
		  (g_other.rc == -ENODEV && g_pass->rebuilds && g_num_legs == 2));
	check_pass_done();
}

static void
test_another_pass_during_a_pass(void)
{
	static const struct event verify = {
		"another verify", start_other_verify, check_verified
	};
	static const struct event repair = {
		"another repair", start_other_repair, check_repaired
	};

	at_each_turn_of_each_pass(&verify);
	at_each_turn_of_each_pass(&repair);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("raid_process", NULL, NULL);
	CU_ADD_TEST(suite, test_raid_deleted_during_a_pass);
	CU_ADD_TEST(suite, test_member_removed_during_a_pass);
	CU_ADD_TEST(suite, test_disk_pulled_during_a_pass);
	CU_ADD_TEST(suite, test_host_writes_during_a_pass);
	CU_ADD_TEST(suite, test_another_thread_during_a_pass);
	CU_ADD_TEST(suite, test_disk_fails_during_a_pass);
	CU_ADD_TEST(suite, test_another_pass_during_a_pass);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
