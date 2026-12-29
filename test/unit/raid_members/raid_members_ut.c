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

/* A thin leg is full: it stays a member, and the host is told. One that has no command for zeroes
 * is written them by the bdev layer. */
static void
check_full_leg(bool zeroes, bool by_the_bdev_layer)
{
	struct ut_disk_io *io;
	struct spdk_bdev_io *write;

	bench_open_raid(2);
	if (by_the_bdev_layer) {
		g_legs[1]->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_WRITE_ZEROES);
	}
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
	CU_ASSERT(write->type == (zeroes && !by_the_bdev_layer ? SPDK_BDEV_IO_TYPE_WRITE_ZEROES :
				  SPDK_BDEV_IO_TYPE_WRITE));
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
	check_full_leg(false, false);
	check_full_leg(true, false);
}

static void
test_a_full_leg_without_a_command_for_zeroes(void)
{
	check_full_leg(true, true);
}

/* Answers what the legs hold: those of refusing for a reservation of another host, and the others as
 * they do. */
static void
answer_held(uint32_t refusing)
{
	struct ut_disk_io *io, *tmp;
	struct spdk_bdev_io *bdev_io;
	uint8_t i;

	TAILQ_FOREACH_SAFE(io, &g_ut_held, link, tmp) {
		bdev_io = spdk_bdev_io_from_ctx(io);
		for (i = 0; bdev_io->bdev != &g_legs[i]->bdev; i++) {
		}
		if (refusing & (1u << i)) {
			TAILQ_REMOVE(&g_ut_held, io, link);
			g_legs[i]->held--;
			spdk_bdev_io_complete_nvme_status(bdev_io, 0, SPDK_NVME_SCT_GENERIC,
							  SPDK_NVME_SC_RESERVATION_CONFLICT);
		}
	}
	for (i = 0; i < 3; i++) {
		g_legs[i]->hold = false;
		leg_release(g_legs[i]);
	}
	settle();
}

static int g_sct, g_sc;

static void
fenced_done(struct spdk_bdev_io *bdev_io, bool success, void *ctx)
{
	uint32_t cdw0;

	spdk_bdev_io_get_nvme_status(bdev_io, &cdw0, &g_sct, &g_sc);
	ut_host_done(bdev_io, success, ctx);
}

/* Another writer took the reservation of every leg: none of them is at fault, and all stay. A raid
 * that put them out went, its namespace with it, and a host with no other path yet lost its
 * filesystem. It is told that the path is not the one. */
static void
test_a_raid_that_was_fenced_keeps_its_legs(void)
{
	const enum spdk_bdev_io_type types[] = {
		SPDK_BDEV_IO_TYPE_FLUSH, SPDK_BDEV_IO_TYPE_WRITE_ZEROES, SPDK_BDEV_IO_TYPE_UNMAP,
	};
	uint32_t i, leg;

	bench_open_raid(3);
	for (i = 0; i < SPDK_COUNTOF(types); i++) {
		for (leg = 0; leg < 3; leg++) {
			g_legs[leg]->hold = true;
		}
		g_sct = g_sc = -1;
		g_host.outstanding++;
		CU_ASSERT((types[i] == SPDK_BDEV_IO_TYPE_FLUSH ? spdk_bdev_flush_blocks :
			   types[i] == SPDK_BDEV_IO_TYPE_UNMAP ? spdk_bdev_unmap_blocks :
			   spdk_bdev_write_zeroes_blocks)(g_host.desc, g_host.ch, 0, DATA,
							  fenced_done, &g_host) == 0);
		settle();
		CU_ASSERT(g_host.outstanding == 1);
		answer_held(7);
		CU_ASSERT(g_host.outstanding == 0 && g_host.last_status != 0);
		CU_ASSERT(g_sct == SPDK_NVME_SCT_PATH &&
			  g_sc == SPDK_NVME_SC_ASYMMETRIC_ACCESS_INACCESSIBLE);
		CU_ASSERT(num_serving() == 3 && g_cbt.opened == 0);
	}
	/* it may write again: nothing was kept of the refusals */
	CU_ASSERT(host_write(0, DATA, 0x33) == 0);
	bench_close(9);
}

/* A leg that refuses alone what the others took has missed it, whatever its reason. */
static void
test_a_leg_that_refuses_alone_leaves(void)
{
	bench_open_raid(3);
	g_legs[0]->hold = g_legs[1]->hold = g_legs[2]->hold = true;
	start_write(4, 2, 0x22);
	CU_ASSERT(g_host.outstanding == 1);
	answer_held(1u << 1);
	write_acknowledged(4, 2, 0x22);
	/* the quiesce looks now and then whether the writes are over */
	settle_for(10 * 1000);
	CU_ASSERT(member(g_legs[1]) == NULL && num_serving() == 2);
	CU_ASSERT(g_cbt.opened == 1);
	bench_close(9);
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

/* It leaves for good, or was never let in: the others are given the trims of the host again. */
static void
test_leg_that_took_no_trim_is_out(void)
{
	struct raid_bdev_superblock *sb;
	uint64_t trims;
	int refused;

	for (refused = 0; refused < 2; refused++) {
		bench_open_raid(2);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		g_legs[1]->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_UNMAP);
		if (refused) {
			/* of another volume */
			sb = (struct raid_bdev_superblock *)g_legs[1]->data;
			sb->lineage.u.raw[0] ^= 1;
			raid_bdev_sb_update_crc(sb);
			CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
				      "{'raid_bdev':'r','base_bdev':'leg1'}") != 0);
		} else {
			rejoin(g_legs[1]);
			CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		}
		CU_ASSERT(num_serving() == 1);
		trims = g_legs[0]->count[SPDK_BDEV_IO_TYPE_UNMAP];
		CU_ASSERT(host_io(SPDK_BDEV_IO_TYPE_UNMAP, 0, DATA, 0) == 0);
		CU_ASSERT(g_legs[0]->count[SPDK_BDEV_IO_TYPE_UNMAP] == trims + 1);
		CU_ASSERT(rpc(rpc_bdev_raid_clear_superblock, "{'base_bdev':'leg1'}") == 0);
		bench_end();
	}
}

/* A leg without a FLUSH has nothing to write back. */
static void
leg_without_a_flush(struct ut_disk *leg)
{
	leg->no_flush = true;
	leg->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_FLUSH);
	leg->bdev.write_cache = 0;
}

static int
flush_first_blocks(void)
{
	int rc = ut_host_flush(&g_host, 0, 8);

	settle_for(100 * 1000);
	return rc;
}

/* leg1 comes back without the command: it stays, and what the host flushes reaches the others. */
static void
test_leg_that_takes_no_flush(void)
{
	static const enum spdk_bdev_raid_level levels[] = {
		SPDK_BDEV_RAID_LEVEL_RAID1, SPDK_BDEV_RAID_LEVEL_RAID5F,
	};
	uint64_t flushes;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(levels); i++) {
		bench_open(3);
		SPDK_CU_ASSERT_FATAL(raid_create(levels[i], i == 0 ? 0 : 8, true) == 0);
		raid_open();
		host_fill(0x11);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		leg_without_a_flush(g_legs[1]);

		if (levels[i] == SPDK_BDEV_RAID_LEVEL_RAID1) {
			CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r',"
				      "'base_bdev':'leg1','write_only':true}") == 0);
			CU_ASSERT(flush_first_blocks() == 0);
			CU_ASSERT(member(g_legs[1]) != NULL && !member(g_legs[1])->is_failed);
		}
		rejoin(g_legs[1]);
		CU_ASSERT(num_serving() == 3);

		flushes = g_legs[0]->count[SPDK_BDEV_IO_TYPE_FLUSH];
		CU_ASSERT(flush_first_blocks() == 0);
		CU_ASSERT(num_serving() == 3);
		CU_ASSERT(g_legs[0]->count[SPDK_BDEV_IO_TYPE_FLUSH] == flushes + 1);
		raid_close();
		legs_teardown();
	}
}

/* An initiator is answered the flush of a bdev that says it has none, and it goes nowhere: the raid
 * has one as soon as a member does. */
static void
test_raid_with_a_leg_that_flushes_takes_flushes(void)
{
	uint8_t without;

	for (without = 0; without <= 2; without++) {
		bench_open(2);
		if (without > 0) {
			leg_without_a_flush(g_legs[0]);
		}
		if (without > 1) {
			leg_without_a_flush(g_legs[1]);
		}
		SPDK_CU_ASSERT_FATAL(create(2, 0) == 0);
		CU_ASSERT(spdk_bdev_io_type_supported(&g_raid->bdev, SPDK_BDEV_IO_TYPE_FLUSH) ==
			  (without < 2));
		if (without < 2) {
			raid_open();
			CU_ASSERT(host_write(0, DATA, 0x11) == 0);
			CU_ASSERT(memcmp(g_legs[1]->durable + DATA_OFFSET * UT_BLOCKLEN,
					 leg_data(g_legs[1]), DATA * UT_BLOCKLEN) == 0);
			CU_ASSERT(num_serving() == 2);
			ut_host_close(&g_host);
			settle();
		}
		CU_ASSERT(raid_delete() == 0);
		legs_teardown();
	}
}

/* ── A volatile write cache ────────────────────────────────────────── */

static void
event_cb(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
	((uint32_t *)ctx)[type]++;
}

/* The legs of a raid in service have no cache. One comes that has one, or one gains one in its
 * slot, as its target comes back: those who have the raid open are told to flush from then on. */
static void
test_a_leg_brings_a_write_cache(void)
{
	uint32_t events[SPDK_BDEV_EVENT_WRITE_CACHE + 1];
	struct spdk_bdev_desc *desc;
	bool joins;

	for (joins = false;; joins = true) {
		bench_open(2);
		g_legs[0]->bdev.write_cache = g_legs[1]->bdev.write_cache = 0;
		SPDK_CU_ASSERT_FATAL(create(2, 1) == 0);
		raid_open();
		CU_ASSERT(host_write(0, DATA, 0x11) == 0);
		memset(events, 0, sizeof(events));
		SPDK_CU_ASSERT_FATAL(spdk_bdev_open_ext("r", false, event_cb, events, &desc) == 0);
		CU_ASSERT(!spdk_bdev_has_write_cache(&g_raid->bdev));

		if (joins) {
			CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
			g_legs[1]->bdev.write_cache = 1;
			CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
				      "{'raid_bdev':'r','base_bdev':'leg1'}") == 0);
			settle_for(SPDK_SEC_TO_USEC);
			CU_ASSERT(num_serving() == 2);
		} else {
			spdk_bdev_notify_write_cache(&g_legs[1]->bdev);
			settle();
		}
		CU_ASSERT(spdk_bdev_has_write_cache(&g_raid->bdev));
		CU_ASSERT(events[SPDK_BDEV_EVENT_WRITE_CACHE] == 1);
		spdk_bdev_close(desc);
		bench_close(9);
		if (joins) {
			break;
		}
	}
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

/* Its raid is not there yet for want of leg1: it has the size of the smallest once it is. */
static void
test_members_grow_before_their_raid(void)
{
	bench_open(2);
	SPDK_CU_ASSERT_FATAL(create(2, 0) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
	raid_close();

	ut_disk_unplug(g_legs[1]);
	CU_ASSERT(spdk_bdev_examine("leg0") == 0);
	settle_for(100 * 1000);
	g_raid = raid_bdev_find_by_name("r");
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_CONFIGURING);
	ut_disk_grow(g_legs[0], DATA_OFFSET + 2 * DATA);
	settle();
	ut_disk_plug(g_legs[1]);
	leg_plugged(g_legs[1]);
	ut_disk_grow(g_legs[1], DATA_OFFSET + 2 * DATA);
	CU_ASSERT(spdk_bdev_examine("leg1") == 0);
	settle_for(100 * 1000);
	raid_open();
	CU_ASSERT(num_serving() == 2 && g_raid->bdev.blockcnt == 2 * DATA);
	CU_ASSERT(((struct raid_bdev_superblock *)g_legs[0]->durable)->raid_size == 2 * DATA);
	g_legs[1]->bdev.write_cache = 1;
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

/* leg1 comes back and refuses the superblock that says it is no member yet, or does not keep it: it
 * is given nothing, whoever asks is told, and what it was is there still. */
static void
test_joiner_that_does_not_take_its_superblock(void)
{
	static uint8_t before[DATA * UT_BLOCKLEN];
	int i;

	for (i = 0; i < 4; i++) {
		bench_open_raid(2);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		CU_ASSERT(host_write(4, 8, 0x22) == 0);
		memcpy(before, leg_data(g_legs[1]), sizeof(before));
		g_legs[1]->fail_next_writes = i & 1;
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = !(i & 1);
		CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1',"
			      "'write_only':%s}", i & 2 ? "true" : "false") == -EIO);
		CU_ASSERT(member(g_legs[1]) == NULL && leg_is_free(g_legs[1]));
		CU_ASSERT(host_write(6, 2, 0x33) == 0);
		CU_ASSERT(memcmp(before, leg_data(g_legs[1]), sizeof(before)) == 0);
		CU_ASSERT(TAILQ_EMPTY(&g_raid_rebuild_outcomes));
		g_legs[1]->fail_next_writes = 0;
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
		bench_end();
	}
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

/* One comes after the other */
static void
examine_legs(void)
{
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		CU_ASSERT(leg_is_free(g_legs[i]));
		ut_disk_unplug(g_legs[i]);
	}
	for (i = 0; i < g_num_legs; i++) {
		ut_disk_plug(g_legs[i]);
		leg_plugged(g_legs[i]);
		g_legs[i]->bdev.write_cache = 1;
		CU_ASSERT(spdk_bdev_examine(g_legs[i]->name) == 0);
		settle();
	}
	settle_for(100 * 1000);
	g_raid = raid_bdev_find_by_name("r");
}

/* A raid that no view of a volume covers is found on its legs, as at a boot, and there is no memory
 * for a part of it: once it is gone, they are found again. */
static void
run_examine(void)
{
	bench_open(2);
	SPDK_CU_ASSERT_FATAL(create(2, 0) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
	raid_close();

	/* one at a time: short for good, a wait for a bdev_io is refused too, which the bdev layer
	 * does not do to one that found none */
	if (g_ut_faults.mode == UT_FAULT_ONCE) {
		ut_faults_on();
	}
	examine_legs();
	ut_faults_off();

	if (g_raid == NULL || g_raid->state != SPDK_BDEV_RAID_STATE_ONLINE) {
		CU_ASSERT(ut_fault_fired());
		CU_ASSERT(g_raid == NULL || raid_delete() == 0);
		examine_legs();
	}
	raid_open();
	CU_ASSERT(num_serving() > 0);
	bench_end();
}

static void
test_no_memory_for_a_raid_that_is_found(void)
{
	CU_ASSERT(ut_each_fault(run_examine) > 5);
}

/* leg2 alone took the superblock that says that it was rebuilt, and the raid went. The two others
 * make it again, and leg2 is read last: its superblock is no older than theirs, and says something
 * else. */
static void
test_leg_that_alone_took_the_last_superblock(void)
{
	struct raid_bdev_superblock *sb;
	uint8_t i;

	bench_open(3);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 8, true) == 0);
	raid_open();
	host_fill(0x11);
	raid_close();
	for (i = 0; i < 2; i++) {
		sb = (struct raid_bdev_superblock *)g_legs[i]->data;
		sb->base_bdevs[2].state = RAID_SB_BASE_BDEV_MISSING;
		raid_bdev_sb_update_crc(sb);
	}
	memset(g_legs[2]->data + DATA_OFFSET * UT_BLOCKLEN, 0x77, DATA * UT_BLOCKLEN);

	ut_disk_unplug(g_legs[2]);
	CU_ASSERT(spdk_bdev_examine("leg0") == 0);
	settle_for(100 * 1000);
	g_raid = raid_bdev_find_by_name("r");
	raid_open();
	CU_ASSERT(serves(g_legs[0]) && serves(g_legs[1]));
	sb = (struct raid_bdev_superblock *)g_legs[2]->data;
	sb->seq_number = g_raid->sb->seq_number;
	raid_bdev_sb_update_crc(sb);
	ut_disk_plug(g_legs[2]);
	leg_plugged(g_legs[2]);
	CU_ASSERT(spdk_bdev_examine("leg2") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(raid_bdev_find_by_name("r") == g_raid && num_serving() >= 2);
	/* rebuilt, or out: not taken as it is */
	if (serves(g_legs[2])) {
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
	}
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && g_host.buf[0] == 0x11 &&
		  memcmp(g_host.buf, g_host.buf + 1, DATA * UT_BLOCKLEN - 1) == 0);
	raid_close();
	legs_teardown();
}

/* A raid5f lost two of its three members, one after the other. Before Evariops 0207, the last wrote
 * that it is alone: a raid is not made of it, but of the two that had every write. */
static void
test_raid5f_of_too_few_members(void)
{
	struct raid_bdev_superblock *sb;
	uint8_t i, j, first;

	for (first = 0; first < 3; first += 2) {
		bench_open(3);
		SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 8, true) == 0);
		raid_open();
		host_fill(0x11);
		CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
		host_fill(0x22);
		raid_close();
		sb = (struct raid_bdev_superblock *)g_legs[0]->data;
		sb->base_bdevs[2].state = RAID_SB_BASE_BDEV_MISSING;
		sb->seq_number++;
		raid_bdev_sb_update_crc(sb);

		for (i = 0; i < 3; i++) {
			ut_disk_unplug(g_legs[i]);
		}
		for (i = 0; i < 3; i++) {
			j = (first + i) % 3;
			ut_disk_plug(g_legs[j]);
			leg_plugged(g_legs[j]);
			CU_ASSERT(spdk_bdev_examine(g_legs[j]->name) == 0);
			settle_for(100 * 1000);
			g_raid = raid_bdev_find_by_name("r");
			CU_ASSERT(j != 0 || i != 0 || (g_raid == NULL && leg_is_free(g_legs[0])));
		}
		raid_open();
		CU_ASSERT(serves(g_legs[0]) && serves(g_legs[2]));
		CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && g_host.buf[0] == 0x22 &&
			  memcmp(g_host.buf, g_host.buf + 1, DATA * UT_BLOCKLEN - 1) == 0);
		raid_close();
		legs_teardown();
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
	CU_ADD_TEST(suite, test_a_full_leg_without_a_command_for_zeroes);
	CU_ADD_TEST(suite, test_a_raid_that_was_fenced_keeps_its_legs);
	CU_ADD_TEST(suite, test_a_leg_that_refuses_alone_leaves);
	CU_ADD_TEST(suite, test_zeroes_reach_the_legs);
	CU_ADD_TEST(suite, test_leg_that_takes_no_trim);
	CU_ADD_TEST(suite, test_leg_that_took_no_trim_is_out);
	CU_ADD_TEST(suite, test_leg_that_takes_no_flush);
	CU_ADD_TEST(suite, test_raid_with_a_leg_that_flushes_takes_flushes);
	CU_ADD_TEST(suite, test_a_leg_brings_a_write_cache);
	CU_ADD_TEST(suite, test_leg_left_out_keeps_its_own_standing);
	CU_ADD_TEST(suite, test_members_grow);
	CU_ADD_TEST(suite, test_members_grow_before_their_raid);
	CU_ADD_TEST(suite, test_joiner_leaves_under_a_superblock);
	CU_ADD_TEST(suite, test_joiner_that_does_not_take_its_superblock);
	CU_ADD_TEST(suite, test_disk_goes_under_an_rpc);
	CU_ADD_TEST(suite, test_disk_goes_as_the_raid_is_created);
	CU_ADD_TEST(suite, test_raid_that_is_down_waits_for_its_host);
	CU_ADD_TEST(suite, test_disk_goes_as_the_raid_closes);
	CU_ADD_TEST(suite, test_leg_comes_back_by_itself);
	CU_ADD_TEST(suite, test_no_memory_for_a_raid_that_is_found);
	CU_ADD_TEST(suite, test_leg_that_alone_took_the_last_superblock);
	CU_ADD_TEST(suite, test_raid5f_of_too_few_members);
	CU_ADD_TEST(suite, test_seeds_scattered_over_a_window);
	CU_ADD_TEST(suite, test_target_that_does_not_keep_its_data);
	CU_ADD_TEST(suite, test_raid5f_reads_around_a_leg);
	CU_ADD_TEST(suite, test_raid5f_repair_waits_for_the_host);
	CU_ADD_TEST(suite, test_rebuild_writes_again_after_a_shortage);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
