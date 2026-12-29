/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* A member leaves the raid, and something else comes meanwhile, at each step of its removal: the
 * raid is deleted, another member leaves, one is added, the superblock cannot be written. Each
 * request is answered once, nothing is held for ever, and the raid that is created again from all
 * the legs has every write that the host was acknowledged. */

#include "ut_raid_service.h"

static struct spdk_jsonrpc_request g_other;

/* One turn for each thread */
static bool
step(void)
{
	bool busy = ut_raid_poll_process_threads();
	int i;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		busy |= poll_thread_times(i, 1);
	}
	return busy;
}

static void
steps(uint32_t n)
{
	for (; n > 0; n--) {
		step();
	}
}

/* The bdev of a leg goes, as at a hot-remove; done once all let go of it. */
static bool g_gone;

static void
gone(void *ctx, int rc)
{
	CU_ASSERT(rc == 0);
	g_gone = true;
}

static void
pull(struct ut_disk *leg)
{
	g_gone = false;
	spdk_bdev_unregister(&leg->bdev, gone, NULL);
}

static void
plug_again(struct ut_disk *leg)
{
	SPDK_CU_ASSERT_FATAL(g_gone);
	spdk_io_device_unregister(leg, NULL);
	settle();
	ut_disk_plug(leg);
	leg_plugged(leg);
}

static void
remove_leg0(void)
{
	rpc_start(&g_rpc, rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}");
}

/* ── The raid is deleted meanwhile ─────────────────────────────────── */

struct deletion {
	const char	*name;
	uint8_t		num_legs;
	/* leg0 is the last one with the data */
	bool		last;
	/* its disk goes, and nobody asked for its removal */
	bool		pulled;
	/* the superblock that says that it left is not taken by the last leg */
	bool		fails;
	bool		clear_sb;
};

static const struct deletion g_deletions[] = {
	{ "leg0 of two", 2 },
	{ "leg0 of three", 3 },
	{ "leg0, the last one", 2, true },
	{ "leg0 of two, pulled", 2, false, true },
	{ "leg0, the last one, pulled", 2, true, true },
	{ "leg0 of two, not recorded", 2, false, false, true },
	{ "leg0 of three, not recorded", 3, false, false, true },
	{ "leg0 of three, pulled, not recorded", 3, false, true, true },
	{ "leg0 of three, superblock cleared", 3, false, false, false, true },
	{ "leg0, the last one, superblock cleared", 2, true, false, false, true },
};

/* Returns whether the removal was still under way. */
static bool
delete_at(const struct deletion *deletion, uint32_t at)
{
	struct ut_disk *last = g_legs[deletion->num_legs - 1];
	bool over;

	ut_host_close(&g_host);
	settle();
	g_gone = false;
	if (deletion->pulled) {
		pull(g_legs[0]);
	} else {
		remove_leg0();
	}
	steps(at);
	over = deletion->pulled ? g_gone : g_rpc.answers == 1;

	g_raid = raid_bdev_find_by_name("r");
	if (g_raid != NULL) {
		last->fail_next_writes = deletion->fails ? 1 : 0;
		rpc_start(&g_other, rpc_bdev_raid_delete, "{'name':'r','clear_sb':%s}",
			  deletion->clear_sb ? "true" : "false");
		settle_for(2 * SPDK_SEC_TO_USEC);
		last->fail_next_writes = 0;
		CU_ASSERT(g_other.answers == 1);
	}
	settle_for(2 * SPDK_SEC_TO_USEC);
	CU_ASSERT(deletion->pulled ? g_gone : g_rpc.answers == 1);
	g_raid = raid_bdev_find_by_name("r");
	CU_ASSERT(g_raid == NULL);
	return !over;
}

static void
delete_at_each_step(bool fails)
{
	unsigned int failures;
	const struct deletion *deletion;
	uint32_t at;
	bool under_way;
	size_t i;
	uint8_t leg;

	for (i = 0; i < SPDK_COUNTOF(g_deletions); i++) {
		deletion = &g_deletions[i];
		under_way = deletion->fails == fails;
		for (at = 0; under_way; at++) {
			failures = CU_get_number_of_failures();
			bench_open_raid(deletion->num_legs);
			if (deletion->last) {
				CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev,
					      "{'name':'leg1'}") == 0);
			}
			under_way = delete_at(deletion, at);
			if (CU_get_number_of_failures() != failures) {
				printf("\n  %s: deleted after %u steps\n", deletion->name, at);
			}
			/* what is held for ever would end the suite with the teardown */
			SPDK_CU_ASSERT_FATAL(g_raid == NULL);
			if (deletion->pulled) {
				plug_again(g_legs[0]);
			}
			for (leg = 0; leg < deletion->num_legs; leg++) {
				CU_ASSERT(leg_is_free(g_legs[leg]));
			}
			legs_teardown();
		}
		/* less would be a removal that did not go through its steps */
		CU_ASSERT(deletion->fails != fails || at > 5);
	}
}

static void
test_raid_deleted_as_a_member_leaves(void)
{
	delete_at_each_step(false);
}

static void
test_raid_deleted_as_a_removal_fails(void)
{
	delete_at_each_step(true);
}

/* The raid is down, and its host closed it. It is deleted with its superblock cleared: the last
 * disk that it holds goes under that write. */
static void
test_last_disk_goes_under_the_clear(void)
{
	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
	remove_leg0();
	settle();
	CU_ASSERT(raid_is_down());
	ut_host_close(&g_host);
	settle();
	CU_ASSERT(g_rpc.answers == 1 && raid_bdev_find_by_name("r") == g_raid);

	g_legs[1]->hold = true;
	rpc_start(&g_other, rpc_bdev_raid_delete, "{'name':'r','clear_sb':true}");
	settle();
	CU_ASSERT(g_legs[1]->held == 1);
	pull(g_legs[1]);
	settle();
	CU_ASSERT(!g_gone && g_other.answers == 0);
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_gone && g_other.answers == 1 && g_other.rc == 0);
	CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
	plug_again(g_legs[1]);
	legs_teardown();
}

/* ── A member is added meanwhile ───────────────────────────────────── */

/* The slot of leg0 is empty before its removal is over: it is not to be taken yet. */
static void
test_leg_comes_back_as_it_leaves(void)
{
	static const char *const adds[] = {
		"{'raid_bdev':'r','base_bdev':'leg0'}",
		"{'raid_bdev':'r','base_bdev':'leg0','write_only':true}",
		"{'raid_bdev':'r','base_bdev':'leg0','skip_rebuild':true}",
	};
	uint32_t at, num_busy = 0;
	bool over;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(adds); i++) {
		over = false;
		for (at = 0; !over; at++) {
			bench_open_raid(3);
			remove_leg0();
			steps(at);
			over = g_rpc.answers == 1;
			rpc_start(&g_other, rpc_bdev_raid_add_base_bdev, "%s", adds[i]);
			settle_for(SPDK_SEC_TO_USEC);
			CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
			CU_ASSERT(g_other.answers == 1);
			CU_ASSERT(!over || g_other.rc == 0);
			CU_ASSERT(g_other.rc != 0 || member(g_legs[0]) != NULL);
			num_busy += g_other.rc == -EBUSY ? 1 : 0;
			bench_end();
		}
		CU_ASSERT(at > 5);
	}
	/* once at least, it was the slot */
	CU_ASSERT(num_busy > 0);
}

/* leg1 is attached as leg0, the last one with the data, leaves, and its disk goes: the channels are
 * still given it, one by one, or it is taken back from them. */
static void
attached_leg_goes(const char *add, uint32_t at, uint32_t then)
{
	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	remove_leg0();
	steps(at);
	rpc_start(&g_other, rpc_bdev_raid_add_base_bdev, "%s", add);
	steps(then);
	pull(g_legs[1]);
	settle_for(2 * SPDK_SEC_TO_USEC);
	CU_ASSERT(g_other.answers == 1);

	ut_host_close(&g_host);
	settle_for(2 * SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1 && g_gone);
	CU_ASSERT(raid_bdev_find_by_name("r") == NULL);
	plug_again(g_legs[1]);
	CU_ASSERT(leg_is_free(g_legs[0]) && leg_is_free(g_legs[1]));
	legs_teardown();
}

static void
test_disk_goes_as_it_is_attached(void)
{
	static const char *const adds[] = {
		"{'raid_bdev':'r','base_bdev':'leg1','write_only':true}",
		"{'raid_bdev':'r','base_bdev':'leg1','skip_rebuild':true}",
	};
	unsigned int failures;
	uint32_t at, then;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(adds); i++) {
		for (at = 0; at < 15; at++) {
			for (then = 0; then < 15; then++) {
				failures = CU_get_number_of_failures();
				attached_leg_goes(adds[i], at, then);
				if (CU_get_number_of_failures() != failures) {
					printf("\n  %s after %u steps, gone after %u\n", adds[i],
					       at, then);
				}
			}
		}
	}
}

/* ── Another member leaves meanwhile ───────────────────────────────── */

/* A block of the host, and what it may hold until its answer */
static void
write_block(uint64_t lba, uint8_t c)
{
	uint32_t i;

	ut_host_write_start(&g_host, lba, 1, c);
	g_want[lba] |= FILL(c);
	for (i = 0; i < 200 && g_host.outstanding > 0; i++) {
		step();
		/* a range that is locked looks for the I/Os in it from time to time */
		spdk_delay_us(100);
	}
	CU_ASSERT_FATAL(g_host.outstanding == 0);
	if (g_host.last_status == 0) {
		g_want[lba] = FILL(c);
	}
}

/* leg0 leaves, and leg1 so many steps after. What the host is acknowledged as they do is on each
 * leg that serves again, or it is not. */
static void
two_leave(uint8_t num_legs, bool pulled, uint32_t at)
{
	uint64_t lba;
	uint8_t i;

	bench_open_raid(num_legs);
	remove_leg0();
	steps(at);
	if (pulled) {
		pull(g_legs[1]);
	} else {
		rpc_start(&g_other, rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}");
	}
	for (lba = 0; lba < DATA && raid_bdev_find_by_name("r") != NULL && !raid_is_down(); lba++) {
		write_block(lba, 0x22 + (lba % 12) * 0x11);
	}
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(num_legs > 2 || raid_is_down());

	/* no power cut: the host flushed nothing */
	raid_close();
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1);
	CU_ASSERT(pulled ? g_gone : g_other.answers == 1);
	if (pulled) {
		plug_again(g_legs[1]);
		g_legs[1]->bdev.write_cache = 1;
	}
	for (i = 0; i < num_legs; i++) {
		CU_ASSERT(leg_is_free(g_legs[i]));
	}
	CU_ASSERT(create(num_legs, 9) == 0);
	raid_open();
	CU_ASSERT(num_serving() > 0);
	for (i = 0; i < num_legs; i++) {
		CU_ASSERT(!serves(g_legs[i]) || as_wanted(leg_data(g_legs[i]), g_legs[i]->name));
	}
	bench_end();
}

static void
test_two_members_leave(void)
{
	unsigned int failures;
	uint8_t num_legs;
	uint32_t at;
	int pulled;

	for (num_legs = 2; num_legs <= 3; num_legs++) {
		for (pulled = 0; pulled < 2; pulled++) {
			for (at = 0; at < 20; at++) {
				failures = CU_get_number_of_failures();
				two_leave(num_legs, pulled, at);
				if (CU_get_number_of_failures() != failures) {
					printf("\n  leg1 of %u %s after %u steps\n", num_legs,
					       pulled ? "pulled" : "removed", at);
				}
			}
		}
	}
}

/* ── The superblock is not written ─────────────────────────────────── */

/* leg1 does not take the superblock that says that leg0 left: leg0 stays, and leg1 is out. leg2
 * leaves next, and leg0 goes on alone: it is the one to serve again. */
static void
test_member_that_stayed_is_as_good_as_its_peers(void)
{
	bench_open_raid(3);
	g_legs[1]->fail_next_writes = 1;
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") != 0);
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(serves(g_legs[0]) && !serves(g_legs[1]) && serves(g_legs[2]));
	CU_ASSERT(host_write(0, DATA, 0x33) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(num_serving() == 1 && serves(g_legs[0]));
	CU_ASSERT(host_write(0, DATA, 0x44) == 0);
	bench_close(9);
}

/* leg1 has the superblock that says that leg0 left, and fails to flush it: leg0 stays. leg1 leaves
 * next. */
static void
test_member_that_stayed_after_a_flush_that_failed(void)
{
	uint64_t writes;
	int i;

	bench_open_raid(2);
	writes = g_legs[1]->count[SPDK_BDEV_IO_TYPE_WRITE];
	g_legs[1]->hold = true;
	remove_leg0();
	for (i = 0; i < 10 && g_rpc.answers == 0; i++) {
		settle();
		if (g_legs[1]->count[SPDK_BDEV_IO_TYPE_WRITE] > writes) {
			g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
		}
		leg_release(g_legs[1]);
	}
	g_legs[1]->hold = false;
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc != 0 && serves(g_legs[0]));
	CU_ASSERT(host_write(0, DATA, 0x33) == 0);
	if (serves(g_legs[1])) {
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	}
	CU_ASSERT(num_serving() == 1);
	CU_ASSERT(host_write(0, DATA, 0x44) == 0);
	raid_close();
	restart(9);
	CU_ASSERT(num_serving() == 1 && serves(g_legs[0]));
	bench_end();
}

/* The disk of leg0 goes, and leg1 does not take the superblock that says so. Nobody asks for the
 * removal again: the bdev layer told of the disk once, and waits. */
static void
test_disk_that_goes_is_let_go_of(void)
{
	uint64_t writes;

	bench_open_raid(3);
	g_legs[1]->fail_next_writes = 1;
	pull(g_legs[0]);
	settle_for(3 * SPDK_SEC_TO_USEC);
	CU_ASSERT(g_gone && member(g_legs[0]) == NULL && !serves(g_legs[1]) && serves(g_legs[2]));
	plug_again(g_legs[0]);
	g_legs[0]->bdev.write_cache = 1;
	check_raid();
	raid_close();
	restart(9);
	bench_end();

	/* a try each second, while leg1, the only one that would stay, fails them all */
	bench_open_raid(2);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_WRITE] = true;
	pull(g_legs[0]);
	settle();
	writes = g_legs[1]->count[SPDK_BDEV_IO_TYPE_WRITE];
	settle_for(5 * SPDK_SEC_TO_USEC);
	writes = g_legs[1]->count[SPDK_BDEV_IO_TYPE_WRITE] - writes;
	CU_ASSERT(!g_gone && writes >= 4 && writes <= 6);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_WRITE] = false;
	settle_for(2 * SPDK_SEC_TO_USEC);
	CU_ASSERT(g_gone && member(g_legs[0]) == NULL);
	plug_again(g_legs[0]);
	g_legs[0]->bdev.write_cache = 1;
	bench_end();
}

/* ── A leg in another slot ─────────────────────────────────────────── */

static struct raid_bdev_superblock *
leg_sb(struct ut_disk *leg)
{
	return (struct raid_bdev_superblock *)leg->data;
}

/* leg0 and leg2 leave. leg2 takes the slot of leg0, and waits there for its data; leg0 is rebuilt
 * in that of leg2, and is soon alone with the last writes. A superblock of before Evariops 0204 has
 * two entries for it: the first, of the slot that it left, said that it was behind. */
static void
test_leg_comes_back_in_another_slot(void)
{
	struct raid_bdev_superblock *sb;
	uint8_t i, num_entries;
	int before;

	for (before = 0; before < 2; before++) {
		bench_open_raid(3);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
		CU_ASSERT(host_write(0, DATA, 0x22) == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
			      "{'raid_bdev':'r','base_bdev':'leg2','write_only':true}") == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
			      "{'raid_bdev':'r','base_bdev':'leg0'}") == 0);
		settle_for(SPDK_SEC_TO_USEC);
		CU_ASSERT(serves(g_legs[0]) && serves(g_legs[1]) && !serves(g_legs[2]));
		CU_ASSERT(member(g_legs[0]) == &g_raid->base_bdev_info[2]);
		CU_ASSERT(host_write(0, DATA, 0x33) == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(num_serving() == 1 && serves(g_legs[0]));
		CU_ASSERT(host_write(0, DATA, 0x44) == 0);
		raid_close();

		sb = leg_sb(g_legs[0]);
		if (before) {
			spdk_uuid_copy(&sb->base_bdevs[0].uuid, &g_legs[0]->bdev.uuid);
			sb->base_bdevs[0].state = RAID_SB_BASE_BDEV_MISSING;
			raid_bdev_sb_update_crc(sb);
			memcpy(g_legs[0]->durable, sb, sb->length);
		} else {
			for (i = 0, num_entries = 0; i < sb->base_bdevs_size; i++) {
				num_entries += spdk_uuid_compare(&sb->base_bdevs[i].uuid,
								 &g_legs[0]->bdev.uuid) == 0;
			}
			CU_ASSERT(num_entries == 1);
		}
		restart(9);
		CU_ASSERT(num_serving() == 1 && serves(g_legs[0]));
		bench_end();
	}
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("raid_removal", NULL, NULL);
	CU_ADD_TEST(suite, test_raid_deleted_as_a_member_leaves);
	CU_ADD_TEST(suite, test_raid_deleted_as_a_removal_fails);
	CU_ADD_TEST(suite, test_last_disk_goes_under_the_clear);
	CU_ADD_TEST(suite, test_leg_comes_back_as_it_leaves);
	CU_ADD_TEST(suite, test_disk_goes_as_it_is_attached);
	CU_ADD_TEST(suite, test_two_members_leave);
	CU_ADD_TEST(suite, test_member_that_stayed_is_as_good_as_its_peers);
	CU_ADD_TEST(suite, test_member_that_stayed_after_a_flush_that_failed);
	CU_ADD_TEST(suite, test_disk_that_goes_is_let_go_of);
	CU_ADD_TEST(suite, test_leg_comes_back_in_another_slot);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
