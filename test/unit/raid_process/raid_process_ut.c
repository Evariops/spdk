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

/* The target stops: the bdev layer unregisters the raid, and nobody asks the module for
 * anything. */
static void
raid_unregistered(void *ctx, int rc)
{
	g_other.answers++;
	g_other.rc = rc;
}

static void
stop_target(void)
{
	spdk_put_io_channel(g_host.ch);
	spdk_bdev_close(g_host.desc);
	free(g_host.buf);
	g_shutdown_started = true;
	spdk_bdev_unregister(&g_raid->bdev, raid_unregistered, NULL);
}

static void
check_stopped(void)
{
	g_shutdown_started = false;
	CU_ASSERT(g_other.answers == 1 && g_other.rc == 0);
	CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
	g_raid = NULL;
}

static void
test_target_stops_during_a_pass(void)
{
	static const struct event event = { "the target stopped", stop_target, check_stopped };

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
	CU_ASSERT(g_other.rc == 0);
	/* its add ends there, unless the raid heard of the disk once it was a member */
	CU_ASSERT(!g_joining || g_pulled != NULL || g_rpc.rc == -ENODEV);
	CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
	CU_ASSERT(num_serving() == g_num_legs - 1);
	check_raid();
	raid_close();
}

/* The first of those that a rebuild copies from */
static void
remove_source(void)
{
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
	/* leg1 may have been given all of the data by then, and leaves too: both stay until the
	 * raid is gone, for no write to be on one of them alone */
	CU_ASSERT((member(g_legs[0]) == NULL && leg_is_free(g_legs[0])) || g_other.answers == 0);
	CU_ASSERT(raid_is_down() == !rebuilt);
	if (rebuilt) {
		CU_ASSERT(serves(g_legs[1]));
		check_raid();
	}
	raid_close();
	CU_ASSERT(g_other.answers == 1 && g_other.rc == 0);
	CU_ASSERT(member(g_legs[0]) == NULL && leg_is_free(g_legs[0]));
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
	const struct raid_base_bdev_info *base_info = member(leg);

	g_joining = base_info != NULL && !base_info->is_configured;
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

static void
write_zeroes_across_windows(void)
{
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 10, 8, 0) == 0);
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, DATA - 4, 4, 0) == 0);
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
	static const struct event zeroes = {
		"host write of zeroes", write_zeroes_across_windows, check_pass_done, true, true
	};

	at_each_turn_of_each_pass(&event);
	at_each_turn_of_each_pass(&zeroes);
}

/* Over the end of a window, twice, with the same I/O of the bdev layer: the buffers of the first
 * are its caller's own again. */
static void
unmap_after_a_write(void)
{
	struct ut_host *h = &g_host;
	struct iovec iov = { h->buf, 8 * UT_BLOCKLEN };
	uint64_t lba;

	h->outstanding++;
	CU_ASSERT(spdk_bdev_writev_blocks(h->desc, h->ch, &iov, 1, 10, 8, ut_host_done, h) == 0);
	while (h->outstanding > 0) {
		turn();
	}
	iov.iov_base = NULL;
	h->outstanding++;
	CU_ASSERT(spdk_bdev_unmap_blocks(h->desc, h->ch, 10, 8, ut_host_done, h) == 0);
	while (h->outstanding > 0) {
		turn();
	}
	CU_ASSERT(h->last_status == 0 && iov.iov_base == NULL);
	for (lba = 10; lba < 18; lba++) {
		g_want[lba] = FILL(0);
	}
}

static void
test_host_unmaps_during_a_pass(void)
{
	static const struct event event = {
		"host unmap", unmap_after_a_write, check_pass_done, true, true
	};

	/* its windows wait for each other: the offset stands at the end of the first */
	at_each_turn(&g_passes[2], &event);
}

/* ── The raid grows ────────────────────────────────────────────────── */

/* With its disks, and the host writes there at once. */
static void
grow(void)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		ut_disk_grow_start(g_legs[i], DATA_OFFSET + 2 * DATA);
	}
	while (g_raid->bdev.blockcnt == DATA) {
		turn();
	}
	ut_host_write_start(&g_host, 2 * DATA - 4, 4, 0x77);
}

/* Every member has it. */
static void
check_grown(void)
{
	uint8_t i;

	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	for (i = 0; i < g_num_legs; i++) {
		CU_ASSERT(ut_holds(g_legs[i], DATA_OFFSET + 2 * DATA - 4, 4, 0x77));
	}
	check_pass_done();
}

static void
test_raid_grows_during_a_pass(void)
{
	static const struct event event = { "raid grown", grow, check_grown, false, true };

	at_each_turn_of_each_pass(&event);
}

static void
grow_and_remove_source(void)
{
	grow();
	remove_source();
}

/* leg1 goes on alone if it was given what the raid gained too. */
static void
check_grown_without_source(void)
{
	CU_ASSERT(g_host.outstanding == 0);
	CU_ASSERT(raid_is_down() || g_host.last_status != 0 ||
		  ut_holds(g_legs[1], DATA_OFFSET + 2 * DATA - 4, 4, 0x77));
	raid_close();
	CU_ASSERT(g_other.answers == 1 && g_other.rc == 0);
}

static void
test_raid_grows_and_loses_the_source(void)
{
	static const struct event event = {
		"raid grown, leg0 removed", grow_and_remove_source, check_grown_without_source
	};

	at_each_turn(&g_passes[0], &event);
	at_each_turn(&g_passes[3], &event);
	at_each_turn(&g_passes[7], &event);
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

static struct spdk_io_channel *(*g_get_module_channel)(struct raid_bdev *raid_bdev);

/* In the middle of raid_bdev_create_cb(): the other threads go on until the rebuild is over. */
static struct spdk_io_channel *
get_module_channel_late(struct raid_bdev *raid_bdev)
{
	int n, i;

	raid_bdev->module->get_io_channel = g_get_module_channel;
	for (i = 0; i < 1000 && raid_bdev->channel_process != NULL; i++) {
		for (n = 0; n < UT_NUM_THREADS + UT_MAX_RAID_THREADS; n++) {
			if (n != 1) {
				poll_one_thread(n);
			}
		}
		spdk_delay_us(10 * 1000);
	}
	set_thread(1);
	return g_get_module_channel(raid_bdev);
}

static void
open_as_the_pass_ends(void)
{
	g_get_module_channel = g_raid->module->get_io_channel;
	g_raid->module->get_io_channel = get_module_channel_late;
	open_on_another_thread();
	CU_ASSERT(g_raid->module->get_io_channel == g_get_module_channel);
}

static void
test_another_thread_as_a_pass_ends(void)
{
	static const struct event event = {
		"end while the raid is opened", open_as_the_pass_ends, check_other_thread, true
	};

	at_each_turn(&g_passes[0], &event);
	at_each_turn(&g_passes[3], &event);
}

/* Whether the raid gives leg1 the I/O of that thread */
static bool
has_leg1(int thread)
{
	struct raid_bdev_io_channel *raid_ch;
	struct spdk_io_channel *ch;
	bool has;

	set_thread(thread);
	ch = spdk_get_io_channel(g_raid);
	raid_ch = spdk_io_channel_get_ctx(ch);
	has = raid_ch->base_channel[1] != NULL;
	spdk_put_io_channel(ch);
	set_thread(0);
	return has;
}

/* leg0 is removed as its copy ends, and the thread of the rebuild hears of it late: leg1 is a member
 * for every channel, or for none. */
static void
test_source_removed_as_a_pass_ends(void)
{
	struct raid_bdev_process *process;
	uint32_t at, i;
	bool over = false;
	int n;

	for (at = 0; !over; at++) {
		bench_open_raid(2);
		prepare_out();
		open_on_another_thread();
		start_rebuild();
		for (i = 0; i < at && !pass_is_over(); i++) {
			turn();
		}
		over = pass_is_over();
		g_pass = &g_passes[0];
		g_pulled = NULL;
		memset(&g_other, 0, offsetof(struct spdk_jsonrpc_request, text));
		process = g_raid->process;
		remove_source();
		while (poll_one_thread(0)) {
		}
		for (n = 0; n < UT_MAX_RAID_THREADS; n++) {
			poll_one_thread(UT_NUM_THREADS + n);
		}
		while (process != NULL && process->state != RAID_PROCESS_STATE_STOPPED) {
			turn();
		}
		if (process == NULL) {
			/* the raid is about to tell the last channels */
			settle();
		}
		CU_ASSERT(has_leg1(0) == has_leg1(1));
		set_thread(1);
		ut_host_close(&g_other_host);
		set_thread(0);
		settle_for(SPDK_SEC_TO_USEC);
		check_source_gone();
		restart(9);
		bench_end();
		SPDK_CU_ASSERT_FATAL(at < 1000);
	}
}

/* leg0 leaves for good once leg1 was given all that it had, and is about to be a member: leg1 goes on
 * alone, and the raid is created again of it and of a new disk. */
static void
test_source_lost_once_it_is_copied(void)
{
	static const struct event events[] = {
		{ "leg0 removed", remove_source }, { "leg0 pulled", pull_source }
	};
	static const size_t passes[] = { 0, 3, 7 };
	const struct raid_bdev_process *process;
	const struct pass *pass;
	uint32_t at, i, num_copied;
	unsigned int failures;
	size_t n, e;
	bool over, copied;

	for (n = 0; n < SPDK_COUNTOF(passes) * SPDK_COUNTOF(events); n++) {
		pass = &g_passes[passes[n / SPDK_COUNTOF(events)]];
		e = n % SPDK_COUNTOF(events);
		over = false;
		num_copied = 0;
		for (at = 0; !over; at++) {
			failures = CU_get_number_of_failures();
			g_pulled = NULL;
			bench_open_raid(2);
			pass->prepare();
			memset(&g_other, 0, offsetof(struct spdk_jsonrpc_request, text));
			hold_disks(pass->slow_disks);
			pass->start();
			for (i = 0; i < at && !pass_is_over(); i++) {
				turn();
			}
			over = pass_is_over();
			process = g_raid->process;
			copied = process != NULL ? process->target_flushed :
				 serves(g_legs[1]) && member(g_legs[1])->is_configured;
			num_copied += copied;
			events[e].happen();
			hold_disks(false);
			settle_for(SPDK_SEC_TO_USEC);
			if (copied) {
				CU_ASSERT(g_other.answers == 1);
				CU_ASSERT(!raid_is_down() && serves(g_legs[1]));
				CU_ASSERT(member(g_legs[0]) == NULL);
			}
			raid_close();
			if (g_pulled != NULL) {
				plug_again();
			}
			if (copied) {
				memset(g_legs[0]->data, 0, g_legs[0]->bdev.blockcnt * UT_BLOCKLEN);
				memset(g_legs[0]->durable, 0, g_legs[0]->bdev.blockcnt * UT_BLOCKLEN);
			}
			restart(9);
			CU_ASSERT(!copied || serves(g_legs[1]));
			bench_end();
			if (CU_get_number_of_failures() != failures) {
				printf("\n  %s at the turn %u of %s%s\n", events[e].name, at,
				       pass->name, copied ? ", copied" : "");
			}
			SPDK_CU_ASSERT_FATAL(at < 1000);
		}
		/* the end of a pass has several turns */
		CU_ASSERT(num_copied > 3);
	}
}

/* ── The power goes in the middle of a copy ────────────────────────── */

/* A leg as the power leaves it: its superblock is the last one that it was asked to keep, its data
 * all that it was given. */
static uint8_t g_leg_left[(DATA_OFFSET + DATA) * UT_BLOCKLEN];

static void
power_goes(void)
{
	const size_t sb_size = DATA_OFFSET * UT_BLOCKLEN;

	memcpy(g_leg_left, g_legs[1]->durable, sb_size);
	memcpy(g_leg_left + sb_size, g_legs[1]->data + sb_size, sizeof(g_leg_left) - sb_size);
}

static void
leg_put(struct ut_disk *leg, const uint8_t *data)
{
	uint8_t *copies[] = { leg->data, leg->durable };
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(copies); i++) {
		if (data != NULL) {
			memcpy(copies[i], data, sizeof(g_leg_left));
		} else {
			memset(copies[i], 0, sizeof(g_leg_left));
		}
	}
}

/* The raid is as one of a volume that was in no view yet. */
static void
prepare_out_of_a_view(void)
{
	raid_close();
	leg_put(g_legs[0], NULL);
	leg_put(g_legs[1], NULL);
	SPDK_CU_ASSERT_FATAL(create(2, 0) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
	prepare_out();
}

static void
prepare_out_and_blank(void)
{
	prepare_out();
	leg_put(g_legs[1], NULL);
}

/* It was given what the host writes since, and nothing of what it missed. */
static void
prepare_write_only_and_write(void)
{
	prepare_write_only();
	CU_ASSERT(host_write(20, 2, 0x44) == 0);
}

struct copy {
	struct pass	pass;
	/* leg1 holds all there is, before and after */
	bool		whole;
};

static const struct copy g_copies[] = {
	{ { "a rebuild", 2, prepare_out, start_rebuild } },
	{ { "a rebuild of slow disks", 2, prepare_out, start_rebuild, .slow_disks = true } },
	{ { "a rebuild of a new disk", 2, prepare_out_and_blank, start_rebuild } },
	{ { "a rebuild out of a view", 2, prepare_out_of_a_view, start_rebuild } },
	{ { "a seeded rebuild", 2, prepare_write_only_and_write, start_seeded_rebuild } },
	{
		{
			"an add without a rebuild", 2, prepare_out_without_a_write,
			start_add_without_rebuild
		}, true
	},
};

/* What is left of the volume is leg1, and a new disk or none in place of leg0. The raid of the two
 * serves the whole volume, or what leg1 was before the copy, on the word of who asks for it. */
static void
check_what_is_left(const struct copy *copy, bool changed, uint8_t num_legs)
{
	bool is_whole = as_wanted(g_leg_left + DATA_OFFSET * UT_BLOCKLEN, NULL);
	int rc;

	leg_put(g_legs[0], NULL);
	leg_put(g_legs[1], g_leg_left);
	if (num_legs == 1) {
		/* alone */
		rc = rpc(rpc_bdev_raid_create, "{'name':'r','raid_level':'raid1','superblock':true,"
			 "'uuid':'" RAID_UUID "','incarnation':'ut','base_bdevs':['leg1'],"
			 "'declared_slots':2,'view_epoch':9,'lineage':'" LINEAGE "'}");
		settle_for(100 * 1000);
		g_raid = raid_bdev_find_by_name("r");
	} else {
		rc = create(2, 9);
	}
	CU_ASSERT(rc == 0 || rc == -ENODATA);
	CU_ASSERT(rc != 0 || is_whole || !changed);
	CU_ASSERT(rc == 0 || !copy->whole);
	CU_ASSERT((rc == 0) == (g_raid != NULL));
	if (rc == 0) {
		raid_open();
		CU_ASSERT(serves(g_legs[1]));
		raid_close();
	}
}

/* Both legs are there: the raid serves what leg0 has, and leg1 is given it again. */
static void
check_after_the_power_cut(void)
{
	leg_put(g_legs[1], g_leg_left);
	SPDK_CU_ASSERT_FATAL(create(2, 9) == 0);
	raid_open();
	CU_ASSERT(serves(g_legs[0]));
	bench_end();
}

static void
test_power_goes_during_a_copy(void)
{
	static uint8_t before[DATA * UT_BLOCKLEN], leg0[sizeof(g_leg_left)];
	const uint8_t *left = g_leg_left + DATA_OFFSET * UT_BLOCKLEN;
	const struct pass *pass;
	unsigned int failures;
	uint32_t at, i, num_mixed;
	bool over, changed;
	size_t n;

	for (n = 0; n < SPDK_COUNTOF(g_copies); n++) {
		pass = &g_copies[n].pass;
		over = false;
		num_mixed = 0;
		for (at = 0; !over; at++) {
			failures = CU_get_number_of_failures();
			bench_open_raid(2);
			memcpy(before, leg_data(g_legs[1]), sizeof(before));
			pass->prepare();
			if (pass->prepare == prepare_out_and_blank) {
				memset(before, 0, sizeof(before));
			}
			hold_disks(pass->slow_disks);
			pass->start();
			for (i = 0; i < at && !pass_is_over(); i++) {
				turn();
			}
			over = pass_is_over();
			power_goes();
			memcpy(leg0, g_legs[0]->durable, sizeof(leg0));
			hold_disks(false);
			settle_for(SPDK_SEC_TO_USEC);
			raid_close();

			changed = memcmp(left, before, sizeof(before)) != 0;
			num_mixed += changed && !as_wanted(left, NULL);
			check_what_is_left(&g_copies[n], changed, 1);
			check_what_is_left(&g_copies[n], changed, 2);
			leg_put(g_legs[0], leg0);
			/* out of a view, nothing tells a leg that was out from the others */
			if (changed || pass->prepare != prepare_out_of_a_view) {
				check_after_the_power_cut();
			} else {
				legs_teardown();
			}
			if (CU_get_number_of_failures() != failures) {
				printf("\n  the power went at the turn %u of %s\n", at, pass->name);
			}
			SPDK_CU_ASSERT_FATAL(at < 1000);
		}
		CU_ASSERT(g_copies[n].whole ? num_mixed == 0 : num_mixed > 3);
	}
}

/* It writes at once into the window that is ending, at any step of that end: the leg that is given
 * its data has the write too. The verify that follows looks at 64 windows, and corrects what it
 * finds there: the raid has more. */
static void
test_another_thread_as_a_window_ends(void)
{
	const uint64_t lba = 70;
	struct spdk_raid_bdev_opts opts;
	uint32_t at, i;
	bool over = false;

	for (at = 0; !over; at++) {
		bench_open_raid(2);
		for (i = 0; i < 2; i++) {
			ut_disk_grow(g_legs[i], DATA_OFFSET + 2 * DATA);
		}
		raid_bdev_get_opts(&opts);
		opts.process_window_size_kb = UT_BLOCKLEN / 1024;
		CU_ASSERT(raid_bdev_set_opts(&opts) == 0);
		prepare_out();
		start_rebuild();
		while (g_raid->process == NULL || g_raid->process->window_offset < lba) {
			turn();
		}
		for (i = 0; i < at; i++) {
			turn();
		}
		over = g_raid->process->window_offset > lba;
		set_thread(1);
		ut_host_open(&g_other_host, "r", true);
		ut_host_write_start(&g_other_host, lba, 1, 0x77);
		set_thread(0);
		settle_for(SPDK_SEC_TO_USEC);

		CU_ASSERT(ut_holds(g_legs[0], DATA_OFFSET + lba, 1, 0x77));
		CU_ASSERT(ut_holds(g_legs[1], DATA_OFFSET + lba, 1, 0x77));
		set_thread(1);
		ut_host_close(&g_other_host);
		set_thread(0);
		check_pass_done();
		restart(9);
		bench_end();
		SPDK_CU_ASSERT_FATAL(at < 1000);
	}
	/* less would be a window that did not go through its steps */
	CU_ASSERT(at > 5);
}

/* ── No memory ─────────────────────────────────────────────────────── */

/* For a time, for a quiesce of the whole raid: a pass that reaches its end then waits for it. */
static void
refuse_quiesces(void)
{
	int i;

	g_ut_no_quiesce = true;
	for (i = 0; i < 100 && !pass_is_over(); i++) {
		turn();
	}
	g_ut_no_quiesce = false;
}

static void
test_no_memory_as_a_pass_ends(void)
{
	static const struct event event = { "no quiesce", refuse_quiesces, check_pass_done };

	at_each_turn(&g_passes[0], &event);
	at_each_turn(&g_passes[3], &event);
}

/* It asks again from time to time: the thread that would, at each of its turns, serves the hosts
 * too. */
static void
test_pass_that_waits_for_memory(void)
{
	uint32_t i;
	int n;

	bench_open_raid(2);
	prepare_out();
	g_ut_quiesces_refused = 0;
	g_ut_no_quiesce = true;
	start_rebuild();
	for (i = 0; i < 5000; i++) {
		for (n = 0; n < UT_NUM_THREADS + UT_MAX_RAID_THREADS; n++) {
			poll_one_thread(n);
		}
		spdk_delay_us(1000);
	}
	CU_ASSERT(g_ut_quiesces_refused >= 3 && g_ut_quiesces_refused <= 6);
	g_ut_no_quiesce = false;
	settle_for(2 * SPDK_SEC_TO_USEC);
	CU_ASSERT(num_serving() == 2);
	bench_end();
}

/* Another thread opens a channel during a rebuild, and there is no memory for a part of it. Nothing
 * of it is left: the raid could not go. */
static void
run_open_channel(void)
{
	struct spdk_io_channel *ch;

	bench_open_raid(2);
	prepare_out_and_slow();
	start_rebuild();
	settle();
	CU_ASSERT(g_raid->process != NULL);

	set_thread(1);
	ut_faults_on();
	ch = spdk_bdev_get_io_channel(g_host.desc);
	ut_faults_off();
	CU_ASSERT((ch == NULL) == ut_fault_fired());
	if (ch != NULL) {
		spdk_put_io_channel(ch);
	}
	set_thread(0);
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	bench_end();
}

static void
test_no_memory_for_a_channel(void)
{
	CU_ASSERT(ut_each_fault(run_open_channel) >= 4);
}

/* ── A disk fails ──────────────────────────────────────────────────── */

static void
fail_write_of_target(void)
{
	g_legs[1]->fail_next_writes = 1;
}

/* Below the offset of a rebuild and above it. */
static void
fail_host_write_on_target(void)
{
	g_legs[1]->fail_next_writes = 1;
	write_across_windows();
}

/* leg1 failed a write, of the pass, of the host or of the superblock, and is out; or none came. */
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

/* One of the two is out of the window that the rebuild holds. The thread of the rebuild comes
 * late: it hears of the failure when it is about to read leg0. */
static void
fail_host_write_on_source(void)
{
	int i, n;

	g_legs[0]->fail_next_writes = 1;
	ut_host_write_start(&g_host, 0, 1, 0x44);
	ut_host_write_start(&g_host, DATA - 1, 1, 0x44);
	g_want[0] |= FILL(0x44);
	g_want[DATA - 1] |= FILL(0x44);
	for (i = 0; i < 100; i++) {
		for (n = 0; n < UT_NUM_THREADS; n++) {
			poll_one_thread(n);
		}
	}
}

/* leg0 was the last with the data: the raid goes, unless leg1 has them too. */
static void
check_source_failed(void)
{
	g_legs[0]->fail_next_writes = 0;
	CU_ASSERT(g_host.outstanding == 0);
	CU_ASSERT(raid_is_down() == (g_rpc.rc != 0 || !serves(g_legs[1])));
	raid_close();
}

static void
test_disk_fails_during_a_pass(void)
{
	static const struct event target = {
		"a write of leg1 fails", fail_write_of_target, check_target_failed
	};
	static const struct event write = {
		"a host write fails on leg1", fail_host_write_on_target, check_target_failed, true, true
	};
	static const struct event source = {
		"leg0 reads no more", fail_reads_of_source, check_source_unreadable
	};
	static const struct event source_write = {
		"a host write fails on leg0", fail_host_write_on_source, check_source_failed
	};

	at_each_turn_of_each_pass(&target);
	at_each_turn_of_each_pass(&write);
	at_each_turn_of_each_pass(&source);
	at_each_turn(&g_passes[0], &source_write);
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
	CU_ADD_TEST(suite, test_target_stops_during_a_pass);
	CU_ADD_TEST(suite, test_member_removed_during_a_pass);
	CU_ADD_TEST(suite, test_disk_pulled_during_a_pass);
	CU_ADD_TEST(suite, test_host_writes_during_a_pass);
	CU_ADD_TEST(suite, test_host_unmaps_during_a_pass);
	CU_ADD_TEST(suite, test_raid_grows_during_a_pass);
	CU_ADD_TEST(suite, test_raid_grows_and_loses_the_source);
	CU_ADD_TEST(suite, test_another_thread_during_a_pass);
	CU_ADD_TEST(suite, test_another_thread_as_a_window_ends);
	CU_ADD_TEST(suite, test_another_thread_as_a_pass_ends);
	CU_ADD_TEST(suite, test_source_removed_as_a_pass_ends);
	CU_ADD_TEST(suite, test_source_lost_once_it_is_copied);
	CU_ADD_TEST(suite, test_power_goes_during_a_copy);
	CU_ADD_TEST(suite, test_no_memory_as_a_pass_ends);
	CU_ADD_TEST(suite, test_pass_that_waits_for_memory);
	CU_ADD_TEST(suite, test_no_memory_for_a_channel);
	CU_ADD_TEST(suite, test_disk_fails_during_a_pass);
	CU_ADD_TEST(suite, test_another_pass_during_a_pass);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
