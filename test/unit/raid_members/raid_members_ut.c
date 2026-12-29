/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What a member of a raid goes through in service, two things at a time: it fails while another
 * does, its removal fails, its rebuild fails and then its removal, its disk goes under an RPC,
 * grows, or comes back by itself. Each test holds the I/Os of a disk to bring the second thing
 * in at the point where it matters. */

#include "ut_raid_service.h"

/* A write of the host whose answer comes later: until then, the raid may hold it or not. */
static void
start_write(uint64_t lba, uint64_t n, uint8_t c)
{
	uint64_t i;

	ut_host_write_start(&g_host, lba, n, c);
	for (i = lba; i < lba + n; i++) {
		g_want[i] |= FILL(c);
	}
	settle();
}

static void
start_zeroes(uint64_t lba, uint64_t n)
{
	uint64_t i;

	g_host.outstanding++;
	g_host.last_status = -EINPROGRESS;
	CU_ASSERT(spdk_bdev_write_zeroes_blocks(g_host.desc, g_host.ch, lba, n, ut_host_done,
						&g_host) == 0);
	for (i = lba; i < lba + n; i++) {
		g_want[i] |= FILL(0);
	}
	settle();
}

static void
write_acknowledged(uint64_t lba, uint64_t n, uint8_t c)
{
	uint64_t i;

	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	for (i = lba; i < lba + n; i++) {
		g_want[i] = FILL(c);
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
	settle();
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

/* ── Two members fail ──────────────────────────────────────────────── */

/* leg0 misses a write. leg1 fails while the superblock that says so is written: leg2 is alone to
 * tell of leg0, and the write waits until it does. */
static void
test_a_second_member_fails_while_the_first_is_recorded(void)
{
	const struct raid_bdev_superblock *sb;
	int i;

	bench_open_raid(3);
	g_legs[0]->fail_next_writes = 1;
	g_legs[1]->hold = true;
	start_write(4, 2, 0x22);
	/* leg1 holds the write, which it takes, and the flush that goes before a superblock */
	CU_ASSERT(g_legs[1]->held == 2);
	ut_disk_release(g_legs[1], 1);
	settle();
	CU_ASSERT(g_host.outstanding == 1 && g_raid->held_writes != NULL);
	CU_ASSERT(g_legs[1]->held == 1);

	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	leg_release(g_legs[1]);
	settle();
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	write_acknowledged(4, 2, 0x22);

	/* The power goes at the answer: leg2 alone says so of both */
	for (i = 0; i < 3; i++) {
		ut_disk_power_cut(g_legs[i]);
	}
	sb = (const struct raid_bdev_superblock *)g_legs[2]->data;
	CU_ASSERT(sb->base_bdevs[2].content_generation > sb->base_bdevs[0].content_generation);
	CU_ASSERT(sb->base_bdevs[2].content_generation > sb->base_bdevs[1].content_generation);

	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle_for(100 * 1000);
	CU_ASSERT(serves(g_legs[2]) && num_serving() == 1);
	bench_close(9);
}

/* ── Two members come back ─────────────────────────────────────────── */

/* leg1 and leg2 are added together, or one some polls after the other. A raid rebuilds one member
 * at a time: the other one gets in after it, or is told no and let go of, whichever of the two
 * sees it. Neither is a member without the data. */
static void
test_two_members_come_back_at_once(void)
{
	static struct spdk_jsonrpc_request other;
	uint32_t gap, refused = 0;

	for (gap = 0; gap < 40; gap++) {
		bench_open_raid(3);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
		CU_ASSERT(host_write(4, 8, 0x22) == 0);

		rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev,
			  "{'raid_bdev':'r','base_bdev':'leg1'}");
		poll_thread_times(0, gap);
		rpc_start(&other, rpc_bdev_raid_add_base_bdev,
			  "{'raid_bdev':'r','base_bdev':'leg2'}");
		settle_for(100 * 1000);
		CU_ASSERT(g_rpc.answers == 1 && other.answers == 1);
		CU_ASSERT(g_rpc.rc == 0 || other.rc == 0);
		CU_ASSERT(g_rpc.rc == 0 ? serves(g_legs[1]) : leg_is_free(g_legs[1]));
		CU_ASSERT(other.rc == 0 ? serves(g_legs[2]) : leg_is_free(g_legs[2]));
		refused += g_rpc.rc != 0 || other.rc != 0;
		/* the one that was refused is told to come again */
		rejoin(g_legs[1]);
		rejoin(g_legs[2]);
		CU_ASSERT(host_write(20, 4, 0x33) == 0);
		bench_close(9);
	}
	CU_ASSERT(refused > 0);
}

/* ── A member fails and stays ──────────────────────────────────────── */

/* A member that failed and could not be removed may miss writes from then on: no epoch of the cbt
 * covers them. That goes with its slot, not on to the next member of it. */
static void
test_removal_that_failed_is_forgotten_with_the_slot(void)
{
	bench_open_raid(2);
	/* no superblock can say that leg1 is out */
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_legs[1]->fail_next_writes = 1;
	CU_ASSERT(host_write(4, 2, 0x22) != 0);
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	SPDK_CU_ASSERT_FATAL(member(g_legs[1]) != NULL);
	CU_ASSERT(member(g_legs[1])->is_failed && member(g_legs[1])->remove_error == -EIO);
	CU_ASSERT(g_cbt.opened == 1);

	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(g_cbt.opened == 1);
	rejoin(g_legs[1]);
	CU_ASSERT(host_write(4, 2, 0x33) == 0);

	/* one that left with all the writes is another matter, even if the cbt cannot follow it */
	g_cbt.open_rc = -EIO;
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(g_cbt.opened == 2 && member(g_legs[1]) == NULL);
	bench_close(9);
}

/* The rebuild of leg1 fails, and there is no memory to put it out once that is over. */
static struct raid_base_bdev_info *g_target;

static void
refuse_the_removal(void)
{
	if (g_target == NULL && g_raid->process != NULL) {
		g_target = g_raid->process->target;
		g_target->state_since = 1;
	}
	g_ut_no_quiesce = g_target != NULL && g_raid->process == NULL &&
			  g_target->remove_error == 0;
}

/* It stays, and says so, until it is removed by hand. What this does not test: a channel opened
 * until then reads from it, as from a member that has all the data. That is upstream's:
 * raid_bdev_process_finish_quiesced() makes a member of any target. */
static void
test_target_that_stays_after_its_rebuild_failed(void)
{
	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(host_write(4, 2, 0x22) == 0);
	g_target = NULL;
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}");
	settle_with(refuse_the_removal);
	g_ut_no_quiesce = false;
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	SPDK_CU_ASSERT_FATAL(g_target != NULL && member(g_legs[1]) == g_target);
	CU_ASSERT(g_target->remove_error == -ENOMEM && g_target->state_since > 1);
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && as_wanted(g_host.buf, "the raid"));

	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(leg_is_free(g_legs[1]));
	bench_close(9);
}

/* leg1 fails a write that was sent before its removal, which waits for it. Its disk goes too. */
static void
test_member_fails_while_it_is_removed(void)
{
	static struct spdk_jsonrpc_request again;

	bench_open_raid(2);
	g_legs[1]->hold = true;
	start_write(4, 2, 0x22);
	rpc_start(&g_rpc, rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}");
	settle();
	CU_ASSERT(g_rpc.answers == 0 && g_legs[1]->held == 1);
	/* on its way out: whoever asks again waits, and does not conclude */
	rpc_start(&again, rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}");
	CU_ASSERT(again.answers == 1 && again.rc == -EALREADY);
	pull(g_legs[1]);
	CU_ASSERT(!g_gone && g_rpc.answers == 0);

	g_legs[1]->fail_next_writes = 1;
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	/* the quiesce looks now and then whether the writes are over */
	settle_for(10 * 1000);
	CU_ASSERT(g_legs[1]->fail_next_writes == 0);
	write_acknowledged(4, 2, 0x22);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
	/* one departure, one epoch */
	CU_ASSERT(g_cbt.opened == 1);
	plug_again(g_legs[1]);
	g_legs[1]->bdev.write_cache = 1;
	bench_close(9);
}

/* A thin leg is full: it stays a member, and the host is told. */
static void
check_full_leg(bool zeroes)
{
	struct ut_disk_io *io;
	struct spdk_bdev_io *write;

	bench_open_raid(2);
	g_legs[1]->hold = true;
	if (zeroes) {
		start_zeroes(4, 2);
	} else {
		start_write(4, 2, 0x22);
	}
	io = TAILQ_FIRST(&g_ut_held);
	SPDK_CU_ASSERT_FATAL(io != NULL && g_legs[1]->held == 1);
	TAILQ_REMOVE(&g_ut_held, io, link);
	g_legs[1]->held--;
	g_legs[1]->hold = false;
	write = spdk_bdev_io_from_ctx(io);
	spdk_bdev_io_complete_nvme_status(write, 0, SPDK_NVME_SCT_GENERIC,
					  SPDK_NVME_SC_CAPACITY_EXCEEDED);
	settle();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status != 0);
	CU_ASSERT(num_serving() == 2 && !member(g_legs[1])->is_failed);

	/* the legs differ there until the host writes again, which it does once there is room */
	CU_ASSERT(host_write(4, 2, 0x33) == 0);
	bench_close(9);
}

static void
test_a_full_leg_is_told_to_the_host(void)
{
	check_full_leg(false);
	check_full_leg(true);
}

/* The legs of a raid1 are told of zeroes, not sent them. They are data: a leg that fails them, or
 * that waits for its rebuild, is as with a write. */
static void
test_zeroes_reach_the_legs(void)
{
	uint64_t writes;
	uint8_t i;

	bench_open_raid(3);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg2','write_only':true}") == 0);
	writes = g_legs[0]->count[SPDK_BDEV_IO_TYPE_WRITE];
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 0, DATA, 0) == 0);
	CU_ASSERT(g_legs[0]->count[SPDK_BDEV_IO_TYPE_WRITE] == writes);
	for (i = 0; i < 3; i++) {
		CU_ASSERT(g_legs[i]->count[SPDK_BDEV_IO_TYPE_WRITE_ZEROES] == 1);
		CU_ASSERT(ut_holds(g_legs[i], DATA_OFFSET, DATA, 0));
	}

	CU_ASSERT(host_write(0, DATA, 0x22) == 0);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_WRITE_ZEROES] = true;
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 4, 8, 0) == 0);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_WRITE_ZEROES] = false;
	CU_ASSERT(member(g_legs[1]) == NULL && num_serving() == 1);

	/* taken by the one that waits for its data alone, they are not acknowledged */
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_WRITE_ZEROES] = true;
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 4, 8, 0) != 0);
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_WRITE_ZEROES] = false;
	ut_host_close(&g_host);
	settle();
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* leg1 takes no trim since it came back, and fails one that it is sent. The host asked before. */
static void
test_leg_that_takes_no_trim(void)
{
	uint64_t trims;

	bench_open_raid(2);
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_UNMAP, 0, 4, 0) == 0);
	trims = g_legs[0]->count[SPDK_BDEV_IO_TYPE_UNMAP];
	CU_ASSERT(trims == 1 && g_legs[1]->count[SPDK_BDEV_IO_TYPE_UNMAP] == 1);

	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	g_legs[1]->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_UNMAP);
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_UNMAP] = true;
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}") == 0);
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(num_serving() == 2);
	ut_host_write(&g_host, 0, DATA, 0x22);
	g_host.outstanding++;
	CU_ASSERT(spdk_bdev_unmap_blocks(g_host.desc, g_host.ch, 0, DATA, ut_host_done, &g_host) == 0);
	settle();
	CU_ASSERT(g_host.last_status == 0);
	CU_ASSERT(num_serving() == 2 && g_legs[0]->count[SPDK_BDEV_IO_TYPE_UNMAP] == trims);
	CU_ASSERT(ut_holds(g_legs[0], DATA_OFFSET, DATA, 0x22));
	CU_ASSERT(ut_holds(g_legs[1], DATA_OFFSET, DATA, 0x22));

	/* one that takes them comes in its place */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	g_legs[1]->bdev.io_type_supported |= 1u << SPDK_BDEV_IO_TYPE_UNMAP;
	g_legs[1]->fail[SPDK_BDEV_IO_TYPE_UNMAP] = false;
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}") == 0);
	settle_for(SPDK_SEC_TO_USEC);
	CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_UNMAP, 0, DATA, 0) == 0);
	CU_ASSERT(g_legs[0]->count[SPDK_BDEV_IO_TYPE_UNMAP] == trims + 1);
	bench_close(9);
}

/* ── The superblocks ───────────────────────────────────────────────── */

/* A create that leaves a leg out records where it stood, by its own superblock, not by those of
 * the members: a later create compares it with them. */
static void
test_leg_left_out_keeps_its_own_standing(void)
{
	const struct raid_bdev_superblock *sb;
	uint64_t generation;

	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_journal_view_epoch,
		      "{'name':'r','view_epoch':3,'expected_incarnation':'ut'}") == 0);
	generation = member(g_legs[1])->content_generation;
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(host_write(4, 2, 0x22) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_journal_view_epoch,
		      "{'name':'r','view_epoch':5,'expected_incarnation':'ut'}") == 0);
	check_raid();
	raid_close();

	restart(9);
	CU_ASSERT(serves(g_legs[0]) && num_serving() == 1);
	sb = (const struct raid_bdev_superblock *)g_legs[0]->data;
	CU_ASSERT(sb->base_bdevs_size == 2);
	CU_ASSERT(sb->base_bdevs[0].view_epoch == 9);
	CU_ASSERT(sb->base_bdevs[1].state == RAID_SB_BASE_BDEV_MISSING);
	CU_ASSERT(sb->base_bdevs[1].view_epoch == 3);
	CU_ASSERT(sb->base_bdevs[1].content_generation == generation);
	CU_ASSERT(g_raid->base_bdev_info[1].view_epoch == 3);
	bench_end();
}

/* The raid grows with the smallest of its legs, and is as large when it is created again. */
static void
test_members_grow(void)
{
	const struct raid_bdev_superblock *sb;
	uint8_t i;

	bench_open_raid(2);
	ut_disk_grow(g_legs[0], DATA_OFFSET + 2 * DATA);
	settle();
	CU_ASSERT(g_raid->bdev.blockcnt == DATA);
	ut_disk_grow(g_legs[1], DATA_OFFSET + 2 * DATA);
	settle();
	CU_ASSERT(g_raid->bdev.blockcnt == 2 * DATA);
	for (i = 0; i < 2; i++) {
		sb = (const struct raid_bdev_superblock *)g_legs[i]->data;
		CU_ASSERT(sb->raid_size == 2 * DATA);
		CU_ASSERT(sb->base_bdevs[0].data_size == 2 * DATA);
		CU_ASSERT(sb->base_bdevs[1].data_size == 2 * DATA);
	}
	CU_ASSERT(ut_host_write(&g_host, 2 * DATA - 4, 4, 0x44) == 0);
	check_raid();
	raid_close();
	restart(9);
	CU_ASSERT(num_serving() == 2);
	CU_ASSERT(ut_host_read(&g_host, 2 * DATA - 4, 4) == 0 && g_host.buf[0] == 0x44);
	bench_end();
}

/* leg1, that waits for its rebuild, is removed as it is written the superblock of a raid that
 * grew: it leaves once it answered. */
static void
test_joiner_leaves_under_a_superblock(void)
{
	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
	g_legs[1]->hold = true;
	ut_disk_grow(g_legs[0], DATA_OFFSET + 2 * DATA);
	ut_disk_grow(g_legs[1], DATA_OFFSET + 2 * DATA);
	settle();
	CU_ASSERT(g_raid->bdev.blockcnt == 2 * DATA && g_legs[1]->held == 1);
	rpc_start(&g_rpc, rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}");
	settle();
	CU_ASSERT(g_rpc.answers == 0 && member(g_legs[1]) != NULL);
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0 && leg_is_free(g_legs[1]));
	bench_end();
}

/* ── A disk goes under an RPC ──────────────────────────────────────── */

/* leg1 goes while the RPC reads it. No member: nobody but the RPC knows of its descriptor. */
static void
test_disk_goes_under_an_rpc(void)
{
	static const struct {
		spdk_rpc_method_handler	handler;
		const char		*params;
	} rpcs[] = {
		{ rpc_bdev_raid_clear_superblock, "{'base_bdev':'leg1'}" },
		{
			rpc_bdev_raid_restamp_copied_member,
			"{'base_bdev':'leg1','member_uuid':'" LINEAGE "',"
			"'source_uuid':'" LINEAGE "','lineage':'" LINEAGE "'}"
		},
		{
			rpc_bdev_raid_create,
			"{'name':'x','raid_level':'raid1','superblock':true,'incarnation':'x',"
			"'base_bdevs':['leg1'],'view_epoch':9,'lineage':'" LINEAGE "'}"
		},
	};
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(rpcs); i++) {
		bench_open_raid(2);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		g_legs[1]->hold = true;
		rpc_start(&g_rpc, rpcs[i].handler, "%s", rpcs[i].params);
		settle();
		CU_ASSERT(g_rpc.answers == 0 && g_legs[1]->held == 1);
		pull(g_legs[1]);
		/* it waits for what is under way */
		CU_ASSERT(!g_gone && g_rpc.answers == 0);
		g_legs[1]->hold = false;
		leg_release(g_legs[1]);
		settle();
		CU_ASSERT(g_rpc.answers == 1);
		CU_ASSERT(raid_bdev_find_by_name("x") == NULL);

		plug_again(g_legs[1]);
		check_raid();
		raid_close();
		legs_teardown();
	}
}

/* leg1 goes under a superblock that the raid writes to it: the first, the raid being created. */
static void
test_disk_goes_as_the_raid_is_created(void)
{
	uint32_t i;

	bench_open(2);
	g_legs[1]->hold = true;
	rpc_start(&g_rpc, rpc_bdev_raid_create,
		  "{'name':'r','raid_level':'raid1','superblock':true,'uuid':'" RAID_UUID "',"
		  "'incarnation':'ut','base_bdevs':['leg0','leg1'],"
		  "'view_epoch':1,'lineage':'" LINEAGE "'}");
	settle();
	for (i = 0; i < 9 && g_legs[1]->count[SPDK_BDEV_IO_TYPE_WRITE] == 0; i++) {
		leg_release(g_legs[1]);
		settle();
	}
	CU_ASSERT(g_rpc.answers == 0 && g_legs[1]->held == 1);
	pull(g_legs[1]);
	CU_ASSERT(!g_gone && g_rpc.answers == 0);
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle_for(100 * 1000);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);

	/* a member like another: it left the raid, which serves */
	plug_again(g_legs[1]);
	g_raid = raid_bdev_find_by_name("r");
	raid_open();
	CU_ASSERT(num_serving() == 1 && host_write(0, DATA, 0x11) == 0);
	bench_end();
}

/* ── The raid is down, and its host has it still ───────────────────── */

/* leg0, the last with the data, left. The host may still write to the raid: neither what is left
 * of it, a member that waited for its rebuild, nor the raid itself goes before the host. */
static void
test_raid_that_is_down_waits_for_its_host(void)
{
	static struct spdk_jsonrpc_request source, deletion;

	bench_open_raid(3);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
	rpc_start(&source, rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}");
	settle();
	CU_ASSERT(raid_is_down());

	pull(g_legs[1]);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg2'}") == -ENODEV);
	rpc_start(&deletion, rpc_bdev_raid_delete, "{'name':'r','expected_incarnation':'ut'}");
	settle();
	CU_ASSERT(ut_host_write(&g_host, 0, 4, 0x33) != 0);
	CU_ASSERT(source.answers == 0 && deletion.answers == 0 && !g_gone);

	ut_host_close(&g_host);
	settle();
	CU_ASSERT(source.answers == 1 && deletion.answers == 1 && deletion.rc == 0);
	CU_ASSERT(raid_bdev_find_by_name("r") == NULL && leg_is_free(g_legs[0]));
	plug_again(g_legs[1]);
	legs_teardown();
}

/* As a target stops, every bdev is unregistered, the raid and the disks. leg0 goes while the raid,
 * unregistered already, waits for leg1 to take its superblock. */
static void
test_disk_goes_as_the_raid_closes(void)
{
	bench_open_raid(2);
	g_legs[1]->hold = true;
	ut_disk_grow(g_legs[0], DATA_OFFSET + 2 * DATA);
	ut_disk_grow(g_legs[1], DATA_OFFSET + 2 * DATA);
	settle();
	CU_ASSERT(g_legs[1]->held == 1);
	ut_host_close(&g_host);
	spdk_bdev_unregister(&g_raid->bdev, NULL, NULL);
	settle();
	pull(g_legs[0]);
	CU_ASSERT(!g_gone);

	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_gone && raid_is_down());
	plug_again(g_legs[0]);
	CU_ASSERT(rpc(rpc_bdev_raid_delete, "{'name':'r','expected_incarnation':'ut'}") == 0);
	legs_teardown();
}

/* ── A leg comes back by itself ────────────────────────────────────── */

/* Unplugged, and plugged again: the bdev layer shows it to the module, which reads it. */
static void
replug(struct ut_disk *leg)
{
	ut_disk_unplug(leg);
	ut_disk_plug(leg);
	leg_plugged(leg);
	leg->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	CU_ASSERT(spdk_bdev_examine(leg->name) == 0);
	settle_for(100 * 1000);
	CU_ASSERT(leg->count[SPDK_BDEV_IO_TYPE_READ] > 0);
}

/* Its superblock names the raid. It goes back by itself only into a raid that nobody owns, as after
 * a boot, and that no view of a volume covers: else, the control plane says when. */
static void
test_leg_comes_back_by_itself(void)
{
	uint64_t view_epoch;

	for (view_epoch = 0; view_epoch < 2; view_epoch++) {
		bench_open(2);
		SPDK_CU_ASSERT_FATAL(create(2, view_epoch) == 0);
		raid_open();
		CU_ASSERT(host_write(0, DATA, 0x11) == 0);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(host_write(4, 2, 0x22) == 0);
		replug(g_legs[1]);
		CU_ASSERT(leg_is_free(g_legs[1]) && member(g_legs[1]) == NULL);

		free(g_raid->incarnation);
		g_raid->incarnation = NULL;
		replug(g_legs[1]);
		CU_ASSERT(serves(g_legs[1]) == (view_epoch == 0));
		CU_ASSERT(rpc(rpc_bdev_raid_claim, "{'name':'r','incarnation':'ut'}") == 0);
		bench_close(9);
	}
}

/* ── What a rebuild copies, and what it makes sure of ──────────────── */

/* More ranges in a window than it has requests for */
static void
test_seeds_scattered_over_a_window(void)
{
	static struct spdk_jsonrpc_request outcome;
	struct spdk_raid_bdev_opts opts;
	char ranges[DATA * 40] = "", bytes[64];
	uint64_t lba, num = 0;

	SPDK_STATIC_ASSERT(DATA / 2 > RAID_BDEV_PROCESS_MAX_QD, "fewer than the requests");
	bench_open(2);
	raid_bdev_get_opts(&opts);
	opts.process_window_size_kb = DATA * UT_BLOCKLEN / 1024;
	CU_ASSERT(raid_bdev_set_opts(&opts) == 0);
	SPDK_CU_ASSERT_FATAL(create(2, 1) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	for (lba = 0; lba < DATA; lba += 2, num++) {
		CU_ASSERT(host_write(lba, 1, 0x22) == 0);
		snprintf(ranges + strlen(ranges), sizeof(ranges) - strlen(ranges),
			 "%s{'offset_blocks':%" PRIu64 ",'length_blocks':1}", lba == 0 ? "" : ",",
			 lba);
	}
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg1',"
		      "'ranges':[%s],'rebuild_token':'t'}", ranges) == 0);
	settle_for(100 * 1000);
	CU_ASSERT(serves(g_legs[1]));
	/* the ranges, all of them, and nothing else */
	rpc_start(&outcome, rpc_bdev_raid_get_rebuild_outcomes, "{'token':'t'}");
	snprintf(bytes, sizeof(bytes), "'state':'succeeded','bytes':%" PRIu64 ",'verified':true",
		 num * UT_BLOCKLEN);
	CU_ASSERT(rpc_told(&outcome, bytes));
	bench_close(9);
}

/* leg1 does not keep a block that it is given, whatever it says. */
static void
spoil_the_target(void)
{
	if (g_raid->process != NULL && g_raid->process->verify != NULL) {
		ut_fill(g_legs[1], DATA_OFFSET + 5, 1, 0x77);
	}
}

/* Copied, found to differ, copied again and still different: the leg is not to be trusted. */
static void
test_target_that_does_not_keep_its_data(void)
{
	bench_open_raid(2);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}");
	settle_with(spoil_the_target);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
	CU_ASSERT(rpc(rpc_bdev_raid_get_rebuild_outcomes, "%s", "") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'state':'divergent'") && rpc_told(&g_rpc, "'verified':false"));
	bench_close(9);
}

/* ── Raid5f ────────────────────────────────────────────────────────── */

/* Two strips of 4 blocks, and their parity */
#define STRIPE	8

/* A leg that cannot be read is read around, and the raid says how often. */
static void
test_raid5f_reads_around_a_leg(void)
{
	legs_setup(3, DATA_OFFSET + DATA / 2);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 16, true) == 0);
	host_open();
	host_fill(0x11);
	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'all'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'reconstruct_reads_absent':0,'reconstruct_reads_error':0"));

	/* a strip of 4 blocks on it, in the first stripe */
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(ut_host_read(&g_host, 0, 4) == 0 && g_host.buf[0] == 0x11 &&
		  memcmp(g_host.buf, g_host.buf + 1, 4 * UT_BLOCKLEN - 1) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'all'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'reconstruct_reads_absent':0,'reconstruct_reads_error':1"));

	/* there is no way around two */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(ut_host_read(&g_host, 0, 4) == -EIO);
	CU_ASSERT(ut_host_read(&g_host, 4, 4) == -EIO);
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && g_host.buf[0] == 0x11 &&
		  memcmp(g_host.buf, g_host.buf + 1, DATA * UT_BLOCKLEN - 1) == 0);
	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* The writes of the host have all the requests of the module: a repair waits for one of them. */
static void
test_raid5f_repair_waits_for_the_host(void)
{
	static uint8_t lost[STRIPE / 2 * UT_BLOCKLEN];
	const uint64_t last = RAID5F_MAX_STRIPES * STRIPE;
	uint8_t *strip;
	uint64_t i;

	legs_setup(3, DATA_OFFSET + (last + STRIPE) / 2);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 16, true) == 0);
	host_open();
	host_fill(0x11);
	/* leg0 lost its strip of the last stripe */
	strip = g_legs[0]->data + (DATA_OFFSET + last / 2) * UT_BLOCKLEN;
	memcpy(lost, strip, sizeof(lost));
	memset(strip, 0x77, sizeof(lost));

	g_legs[1]->hold = true;
	for (i = 0; i < RAID5F_MAX_STRIPES; i++) {
		ut_host_write_start(&g_host, i * STRIPE, STRIPE, 0x22);
	}
	poll_threads();
	CU_ASSERT(g_legs[1]->held == RAID5F_MAX_STRIPES);
	/* these stay held, and the reads of the repair are not */
	g_legs[1]->hold = false;
	rpc_start(&g_rpc, rpc_bdev_raid_rebuild_ranges,
		  "{'name':'r','ranges':[{'start_lba':%" PRIu64 ",'num_blocks':%d}]}", last,
		  STRIPE);
	/* it asks again and again: there is no end to wait for */
	for (i = 0; i < 100; i++) {
		poll_thread_times(0, 1);
	}
	CU_ASSERT(g_rpc.answers == 0 && g_raid->num_repairs == 1);
	CU_ASSERT(memcmp(strip, lost, sizeof(lost)) != 0);

	leg_release(g_legs[1]);
	settle_for(100 * 1000);
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	CU_ASSERT(memcmp(strip, lost, sizeof(lost)) == 0);
	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* Each write of a rebuild in turn finds no memory, and is asked again. */
static void
rebuild_with_a_write_refused(enum spdk_bdev_raid_level level, uint8_t num_legs)
{
	static uint8_t whole[DATA * UT_BLOCKLEN];
	const uint64_t len = DATA / (level == SPDK_BDEV_RAID_LEVEL_RAID5F ? 2 : 1);
	uint8_t *data;
	uint32_t at;

	legs_setup(num_legs, DATA_OFFSET + len);
	SPDK_CU_ASSERT_FATAL(raid_create(level, level == SPDK_BDEV_RAID_LEVEL_RAID5F ? 16 : 0,
					 true) == 0);
	host_open();
	host_fill(0x11);
	data = g_legs[1]->data + DATA_OFFSET * UT_BLOCKLEN;
	memcpy(whole, data, len * UT_BLOCKLEN);
	for (at = 0; g_ut_level_write_refused == 0; at++) {
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		memset(data, 0x77, len * UT_BLOCKLEN);
		g_ut_level_write_refused = at + 1;
		CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
			      "{'raid_bdev':'r','base_bdev':'leg1'}") == 0);
		settle_for(SPDK_SEC_TO_USEC);
		CU_ASSERT(serves(g_legs[1]));
		CU_ASSERT(memcmp(data, whole, len * UT_BLOCKLEN) == 0);
	}
	CU_ASSERT(at > 1);
	g_ut_level_write_refused = 0;
	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

static void
test_rebuild_writes_again_after_a_shortage(void)
{
	rebuild_with_a_write_refused(SPDK_BDEV_RAID_LEVEL_RAID1, 2);
	rebuild_with_a_write_refused(SPDK_BDEV_RAID_LEVEL_RAID5F, 3);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("raid_members", NULL, NULL);
	CU_ADD_TEST(suite, test_a_second_member_fails_while_the_first_is_recorded);
	CU_ADD_TEST(suite, test_two_members_come_back_at_once);
	CU_ADD_TEST(suite, test_removal_that_failed_is_forgotten_with_the_slot);
	CU_ADD_TEST(suite, test_target_that_stays_after_its_rebuild_failed);
	CU_ADD_TEST(suite, test_member_fails_while_it_is_removed);
	CU_ADD_TEST(suite, test_a_full_leg_is_told_to_the_host);
	CU_ADD_TEST(suite, test_zeroes_reach_the_legs);
	CU_ADD_TEST(suite, test_leg_that_takes_no_trim);
	CU_ADD_TEST(suite, test_leg_left_out_keeps_its_own_standing);
	CU_ADD_TEST(suite, test_members_grow);
	CU_ADD_TEST(suite, test_joiner_leaves_under_a_superblock);
	CU_ADD_TEST(suite, test_disk_goes_under_an_rpc);
	CU_ADD_TEST(suite, test_disk_goes_as_the_raid_is_created);
	CU_ADD_TEST(suite, test_raid_that_is_down_waits_for_its_host);
	CU_ADD_TEST(suite, test_disk_goes_as_the_raid_closes);
	CU_ADD_TEST(suite, test_leg_comes_back_by_itself);
	CU_ADD_TEST(suite, test_seeds_scattered_over_a_window);
	CU_ADD_TEST(suite, test_target_that_does_not_keep_its_data);
	CU_ADD_TEST(suite, test_raid5f_reads_around_a_leg);
	CU_ADD_TEST(suite, test_raid5f_repair_waits_for_the_host);
	CU_ADD_TEST(suite, test_rebuild_writes_again_after_a_shortage);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
