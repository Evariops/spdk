/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* bdev_raid_verify_ranges on a raid5f, whose members hold distinct strips: what it certifies is
 * that the XOR of each stripe is zero. An array it calls clean has every stripe read on every
 * member; a chunk that is wrong, data or parity, is told at its stripe and nowhere else; and
 * whatever ends it, the raid, its locks and the host's I/O are as before. */

#include "ut_raid.h"

#define NUM_LEGS	3
#define STRIP_KB	64
/* In blocks of the raid. One strip of each stripe is the parity. */
#define STRIP		(STRIP_KB * 1024 / UT_BLOCKLEN)
#define STRIPE		((NUM_LEGS - 1) * STRIP)
#define NUM_STRIPES	8
/* One more than the answer names, and one more again */
#define MANY_STRIPES	(RAID_VERIFY_MAX_REPORTED + 2)

#define CLEAN(n)	"{'verified_blocks':" SPDK_STRINGIFY(n) ",'divergent_blocks':0,"	\
			"'complete':true,'next_lba':0,'divergent_ranges':[],"			\
			"'divergent_ranges_truncated':false,'mode':'syndrome'}"

static void
write_done(struct spdk_bdev_io *bdev_io, bool success, void *ctx)
{
	*(int *)ctx = success ? 0 : -EIO;
	spdk_bdev_free_io(bdev_io);
}

/* Every block of the raid its own content: a strip read at the wrong place would not add up. */
static void
host_fill_distinct(void)
{
	static uint8_t buf[STRIPE * UT_BLOCKLEN];
	uint32_t *word = (uint32_t *)buf;
	uint64_t lba;
	size_t i;
	int rc;

	for (lba = 0; lba < g_raid->bdev.blockcnt; lba += STRIPE) {
		for (i = 0; i < sizeof(buf) / sizeof(*word); i++) {
			word[i] = (uint32_t)(lba * UT_BLOCKLEN + i) * 2654435761u;
		}
		rc = -EINPROGRESS;
		CU_ASSERT(spdk_bdev_write_blocks(g_host.desc, g_host.ch, buf, lba, STRIPE,
						 write_done, &rc) == 0);
		settle();
		CU_ASSERT_FATAL(rc == 0);
	}
}

static void
raid5f_setup(uint64_t num_stripes, bool superblock)
{
	legs_setup(NUM_LEGS, num_stripes * STRIP + (superblock ?
			RAID_BDEV_MIN_DATA_OFFSET_SIZE / UT_BLOCKLEN : 0));
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, STRIP_KB, superblock) == 0);
	CU_ASSERT_FATAL(g_raid->bdev.blockcnt == num_stripes * STRIPE);
	host_open();
	host_fill_distinct();
}

static void
raid_teardown(void)
{
	if (g_host.desc != NULL) {
		ut_host_close(&g_host);
	}
	if (g_raid != NULL) {
		CU_ASSERT(!g_raid->verify_active);
		CU_ASSERT(raid_delete() == 0);
	}
	legs_teardown();
}

/* The byte of a member where a stripe has its strip, and then some. */
static uint8_t *
leg_byte(uint8_t leg, uint64_t stripe, uint64_t byte)
{
	uint64_t strip = g_raid->strip_size * (uint64_t)UT_BLOCKLEN;

	return g_legs[leg]->data + g_raid->base_bdev_info[leg].data_offset * UT_BLOCKLEN +
	       stripe * strip + byte;
}

static int
verify(void)
{
	return rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
}

/* What the registry keeps of the verify named 'v'. */
static bool
outcome_is(const char *state, bool verified, uint64_t blocks)
{
	struct raid_rebuild_outcome *outcome = raid_rebuild_outcome_find("v");
	const char *name = outcome != NULL ?
			   raid_rebuild_outcome_state_name(outcome->state) : "none";

	if (outcome != NULL && strcmp(name, state) == 0 && outcome->verified == verified &&
	    outcome->bytes == blocks * UT_BLOCKLEN) {
		return true;
	}
	printf("\n  outcome %s, verified %d, %" PRIu64 " blocks\n", name,
	       outcome != NULL && outcome->verified,
	       outcome != NULL ? outcome->bytes / UT_BLOCKLEN : 0);
	return false;
}

/* Nothing is left of a verify: the whole raid takes a write at once, and another verify. */
static void
check_raid_is_free(void)
{
	CU_ASSERT(!g_raid->verify_active && g_raid->verify_token[0] == '\0' &&
		  g_raid->verify_since == 0);
	host_fill_distinct();
	if (g_raid->num_base_bdevs_operational == NUM_LEGS) {
		CU_ASSERT(verify() == 0);
		CU_ASSERT(rpc_told(&g_rpc, "'divergent_blocks':0,'complete':true"));
	}
}

/* Every strip of every member is read once, wherever the data of the members starts, and only
 * then is the array certified. */
static void
test_clean_array(void)
{
	uint64_t reads;
	uint8_t leg, superblock;

	for (superblock = 0; superblock < 2; superblock++) {
		raid5f_setup(NUM_STRIPES, superblock);
		for (leg = 0; leg < NUM_LEGS; leg++) {
			g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] = 0;
		}
		CU_ASSERT(verify() == 0);
		CU_ASSERT(rpc_said(&g_rpc, CLEAN(256)));
		CU_ASSERT(outcome_is("succeeded", true, NUM_STRIPES * STRIPE));
		for (leg = 0; leg < NUM_LEGS; leg++) {
			reads = g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ];
			CU_ASSERT(reads == NUM_STRIPES);
		}
		check_raid_is_free();
		raid_teardown();
	}
}

/* One wrong byte, wherever it is: the parity rotates, so that over the stripes each member
 * holds both. */
static void
test_divergence_at_its_stripe(void)
{
	static const uint64_t stripes[] = { 0, 1, 2, NUM_STRIPES - 1 };
	const uint64_t bytes[] = { 0, STRIP * UT_BLOCKLEN - 1 };
	char want[512];
	uint8_t leg, *byte;
	size_t s, b;

	raid5f_setup(NUM_STRIPES, true);
	for (leg = 0; leg < NUM_LEGS; leg++) {
		for (s = 0; s < SPDK_COUNTOF(stripes); s++) {
			for (b = 0; b < SPDK_COUNTOF(bytes); b++) {
				byte = leg_byte(leg, stripes[s], bytes[b]);
				*byte ^= 1;
				CU_ASSERT(verify() == 0);
				snprintf(want, sizeof(want), "{'verified_blocks':256,"
					 "'divergent_blocks':%d,'complete':true,'next_lba':0,"
					 "'divergent_ranges':[{'start_lba':%" PRIu64 ","
					 "'num_blocks':%d}],"
					 "'divergent_ranges_truncated':false,'mode':'syndrome'}",
					 STRIPE, stripes[s] * STRIPE, STRIPE);
				CU_ASSERT(rpc_said(&g_rpc, want));
				CU_ASSERT(outcome_is("divergent", false, NUM_STRIPES * STRIPE));
				*byte ^= 1;
			}
		}
	}
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_said(&g_rpc, CLEAN(256)));

	/* the ranges named, and no other */
	*leg_byte(1, 3, 0) ^= 1;
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v','ranges':["
		      "{'start_lba':0,'num_blocks':%d},{'start_lba':%d,'num_blocks':%d}]}",
		      3 * STRIPE, 4 * STRIPE, STRIPE) == 0);
	CU_ASSERT(rpc_said(&g_rpc, CLEAN(128)));
	CU_ASSERT(outcome_is("succeeded", true, 4 * STRIPE));
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v','ranges':["
		      "{'start_lba':%d,'num_blocks':%d}]}", 3 * STRIPE, STRIPE) == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_ranges':[{'start_lba':96,'num_blocks':32}]"));

	/* what the host writes again adds up again */
	check_raid_is_free();
	raid_teardown();
}

/* A strip larger than the verify reads at once: all its parts count, and one that is wrong is
 * enough. The raid is zeroes, which add up. */
static void
test_strip_in_several_reads(void)
{
	const uint32_t strip = 2 * RAID_BDEV_LOCKED_CHUNK_SIZE / UT_BLOCKLEN;
	struct ut_disk *leg;

	legs_setup(NUM_LEGS, 2 * strip);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, strip * UT_BLOCKLEN / 1024,
					 false) == 0);
	leg = g_legs[2];
	leg->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_said(&g_rpc, CLEAN(2048)));
	CU_ASSERT(leg->count[SPDK_BDEV_IO_TYPE_READ] == 4);

	/* the end of the second part, in the second stripe */
	*leg_byte(1, 1, strip * UT_BLOCKLEN - 1) = 1;
	leg->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'verified_blocks':2048,'divergent_blocks':1024,"));
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_ranges':[{'start_lba':1024,'num_blocks':1024}]"));
	CU_ASSERT(leg->count[SPDK_BDEV_IO_TYPE_READ] == 4);

	/* both parts: the stripe is named once, and the rest of it not read */
	*leg_byte(1, 1, 0) = 1;
	leg->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'verified_blocks':2048,'divergent_blocks':1024,"));
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_ranges':[{'start_lba':1024,'num_blocks':1024}]"));
	CU_ASSERT(leg->count[SPDK_BDEV_IO_TYPE_READ] == 3);

	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* The answer names so many stripes and says that there are more; the count of blocks is of all. */
static void
test_bounded_list(void)
{
	uint64_t stripe;
	const char *c;
	int named = 0;

	raid5f_setup(MANY_STRIPES, false);
	for (stripe = 0; stripe < MANY_STRIPES; stripe++) {
		if (stripe != 1) {
			*leg_byte(stripe % NUM_LEGS, stripe, 5) ^= 0x80;
		}
	}
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'verified_blocks':4160,'divergent_blocks':4128,"));
	CU_ASSERT(rpc_told(&g_rpc, "'divergent_ranges':[{'start_lba':0,'num_blocks':32},"
			   "{'start_lba':64,'num_blocks':32},"));
	CU_ASSERT(rpc_told(&g_rpc, "{'start_lba':4096,'num_blocks':32}],"
			   "'divergent_ranges_truncated':true,"));
	for (c = g_rpc.text; (c = strstr(c, "start_lba")) != NULL; c++) {
		named++;
	}
	CU_ASSERT(named == RAID_VERIFY_MAX_REPORTED);
	check_raid_is_free();
	raid_teardown();
}

/* What is asked wrong, or of a raid that cannot tell, is refused, and nothing starts. */
static void
test_refusals(void)
{
#define INVALID	SPDK_JSONRPC_ERROR_INVALID_PARAMS
	static const struct {
		const char	*params;
		int		rc;
	} asked[] = {
		{ "{'name':'other'}", -ENODEV },
		{ "{'name':'r','expected_incarnation':'another'}", -ESTALE },
		{ "{'name':'r','ranges':[{'start_lba':0}]}", SPDK_JSONRPC_ERROR_PARSE_ERROR },
		{ "{'ranges':[]}", SPDK_JSONRPC_ERROR_PARSE_ERROR },
		{ "{'name':'r','start_lba':256}", -EINVAL },
		{
			"{'name':'r','start_lba':32,'ranges':[{'start_lba':0,'num_blocks':32}]}",
			-EINVAL
		},
		{ "{'name':'r','ranges':[{'start_lba':0,'num_blocks':0}]}", INVALID },
		{ "{'name':'r','ranges':[{'start_lba':224,'num_blocks':64}]}", INVALID },
		{ "{'name':'r','ranges':[{'start_lba':256,'num_blocks':32}]}", INVALID },
		/* not whole stripes: the start, the length, the start a scan would resume from */
		{ "{'name':'r','ranges':[{'start_lba':16,'num_blocks':32}]}", INVALID },
		{ "{'name':'r','ranges':[{'start_lba':32,'num_blocks':48}]}", INVALID },
		{
			"{'name':'r','ranges':[{'start_lba':0,'num_blocks':32},"
			"{'start_lba':8,'num_blocks':32}]}", INVALID
		},
		{ "{'name':'r','start_lba':8}", INVALID },
	};
	char token[RAID_REBUILD_TOKEN_MAX + 1];
	size_t i;

	raid5f_setup(NUM_STRIPES, false);
	for (i = 0; i < SPDK_COUNTOF(asked); i++) {
		if (rpc(rpc_bdev_raid_verify_ranges, "%s", asked[i].params) != asked[i].rc) {
			printf("\n  %s: %d, %s\n", asked[i].params, g_rpc.rc, g_rpc.text);
			CU_FAIL("another answer");
		}
	}
	memset(token, 't', sizeof(token) - 1);
	token[sizeof(token) - 1] = '\0';
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'%s'}", token) ==
		  -ENAMETOOLONG);
	CU_ASSERT(TAILQ_EMPTY(&g_raid_rebuild_outcomes));
	token[RAID_REBUILD_TOKEN_MAX - 1] = '\0';
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'%s'}", token) == 0);
	check_raid_is_free();

	/* with a member gone there is nothing left to add up against */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(verify() == -EAGAIN);
	CU_ASSERT(raid_rebuild_outcome_find("v")->state == RAID_REBUILD_OUTCOME_SUCCEEDED);
	check_raid_is_free();
	raid_teardown();

	/* members that hold neither copies nor parity */
	legs_setup(NUM_LEGS, NUM_STRIPES * STRIP);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_CONCAT, STRIP_KB, false) == 0);
	CU_ASSERT(verify() == -EINVAL);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* Starts a verify, which stops at the read of its first strip on a member. */
static void
verify_stopped_at(struct spdk_jsonrpc_request *r, uint8_t leg)
{
	g_legs[leg]->hold = true;
	rpc_start(r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle();
	CU_ASSERT_FATAL(g_legs[leg]->held == 1 && r->answers == 0);
	CU_ASSERT(g_raid->verify_active && strcmp(g_raid->verify_token, "v") == 0);
}

static void
verify_goes_on(uint8_t leg)
{
	g_legs[leg]->hold = false;
	leg_release(g_legs[leg]);
	settle();
}

/* One verify at a time, and none while a member is rebuilt. */
static void
test_one_at_a_time(void)
{
	static struct spdk_jsonrpc_request first;
	uint64_t reads;
	int rc = -EINPROGRESS;

	raid5f_setup(NUM_STRIPES, true);
	reads = g_legs[2]->count[SPDK_BDEV_IO_TYPE_READ];
	verify_stopped_at(&first, 1);
	/* the strips of a stripe are read together: that of leg2 did not wait for leg1 */
	CU_ASSERT(g_legs[2]->count[SPDK_BDEV_IO_TYPE_READ] == reads + 1);
	CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'w'}") == -EBUSY);
	CU_ASSERT(rpc_told(&g_rpc, "a verify ('v') is already running on raid bdev r"));
	verify_goes_on(1);
	CU_ASSERT(first.answers == 1 && first.rc == 0);
	CU_ASSERT(rpc_said(&first, CLEAN(256)));
	check_raid_is_free();

	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	g_legs[2]->hold = true;
	CU_ASSERT(raid_bdev_add_base_bdev(g_raid, "leg2", false, false, status_cb, &rc) == 0);
	settle();
	while (g_raid->process == NULL && g_legs[2]->held > 0) {
		leg_release(g_legs[2]);
		settle();
	}
	CU_ASSERT_FATAL(g_raid->process != NULL);
	CU_ASSERT(verify() == -EBUSY);
	g_legs[2]->hold = false;
	leg_release(g_legs[2]);
	settle();
	CU_ASSERT(rc == 0 && g_raid->process == NULL);
	/* and the member rebuilt adds up */
	CU_ASSERT(verify() == 0);
	CU_ASSERT(rpc_said(&g_rpc, CLEAN(256)));
	raid_teardown();
}

/* A member that does not read leaves nothing to conclude, and the stripe is let go of. */
static void
test_read_error(void)
{
	static struct spdk_jsonrpc_request r;
	uint8_t leg;

	raid5f_setup(NUM_STRIPES, true);
	for (leg = 0; leg < NUM_LEGS; leg++) {
		verify_stopped_at(&r, leg);
		g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
		verify_goes_on(leg);
		CU_ASSERT(r.answers == 1 && r.rc == -EAGAIN);
		CU_ASSERT(outcome_is("failed", false, 0));
		g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
		CU_ASSERT(g_raid->num_base_bdevs_operational == NUM_LEGS);
		check_raid_is_free();
	}
	raid_teardown();
}

/* A member leaves under the verify, whichever the verify is at: it says that the legs are not
 * those it began with, and lets the removal go on. */
static void
test_member_removed(void)
{
	static struct spdk_jsonrpc_request r;
	uint8_t leg;

	for (leg = 0; leg < NUM_LEGS; leg++) {
		raid5f_setup(NUM_STRIPES, true);
		verify_stopped_at(&r, 1);
		rpc_start(&g_rpc, rpc_bdev_raid_remove_base_bdev, "{'name':'leg%u'}", leg);
		settle();
		verify_goes_on(1);
		CU_ASSERT(r.answers == 1 && r.rc == -EAGAIN);
		CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
		CU_ASSERT(raid_rebuild_outcome_find("v")->state == RAID_REBUILD_OUTCOME_FAILED);
		CU_ASSERT(g_raid->num_base_bdevs_operational == NUM_LEGS - 1);
		check_raid_is_free();
		raid_teardown();
	}
}

/* The raid is deleted under the verify, which holds a descriptor of it. */
static void
test_raid_deleted(void)
{
	static struct spdk_jsonrpc_request r;
	int rc = -EINPROGRESS;

	raid5f_setup(NUM_STRIPES, true);
	ut_host_close(&g_host);
	g_host.desc = NULL;
	verify_stopped_at(&r, 1);
	raid_bdev_delete(g_raid, false, status_cb, &rc);
	settle();
	CU_ASSERT(rc == -EINPROGRESS);
	verify_goes_on(1);
	CU_ASSERT(r.answers == 1 && r.rc == -ENODEV);
	CU_ASSERT(outcome_is("failed", false, 0));
	CU_ASSERT(rc == 0);
	g_raid = raid_bdev_find_by_name("r");
	CU_ASSERT(g_raid == NULL);
	raid_teardown();
}

/* The target stops under the verify: spdk_bdev_finish has the raid unregistered, which waits for
 * its ranges to be unlocked. It is not to wait for the end of the pass. */
static void
test_shutdown(void)
{
	static struct spdk_jsonrpc_request r;
	bool bdev_done = false, iobuf_done = false;
	uint8_t leg;

	raid5f_setup(NUM_STRIPES, true);
	ut_host_close(&g_host);
	g_host.desc = NULL;
	verify_stopped_at(&r, 1);
	spdk_bdev_finish(ut_flag_done, &bdev_done);
	settle();
	CU_ASSERT(!bdev_done);
	verify_goes_on(1);
	CU_ASSERT(r.answers == 1 && r.rc == -ENODEV);
	CU_ASSERT(outcome_is("failed", false, 0));
	CU_ASSERT(bdev_done && TAILQ_EMPTY(&g_raid_bdev_list));

	/* the rest of legs_teardown() */
	outcomes_expire();
	for (leg = 0; leg < NUM_LEGS; leg++) {
		CU_ASSERT(g_legs[leg]->channels == 0);
		spdk_io_device_unregister(g_legs[leg], NULL);
		free(g_legs[leg]->data);
		free(g_legs[leg]->durable);
	}
	spdk_io_device_unregister(&g_ut_accel_device, NULL);
	spdk_iobuf_finish(ut_flag_done, &iobuf_done);
	settle();
	for (leg = 0; leg < NUM_LEGS; leg++) {
		free(g_legs[leg]);
	}
	CU_ASSERT(iobuf_done);
	free_threads();
	free_cores();
}

/* A host writes a stripe while the verify is adding it up: the write waits, or half of it would
 * be told as a divergence, and lands. One to another stripe does not wait. */
static void
test_host_write_during_the_verify(void)
{
	static struct spdk_jsonrpc_request r;

	raid5f_setup(NUM_STRIPES, true);
	/* the first member is read, the write would change what the others give */
	verify_stopped_at(&r, 1);
	g_legs[1]->hold = false;
	ut_host_write_start(&g_host, 0, STRIPE, 'h');
	settle();
	CU_ASSERT(g_host.outstanding == 1);
	CU_ASSERT(!ut_holds(g_legs[0], g_raid->base_bdev_info[0].data_offset, STRIP, 'h'));
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_host.outstanding == 0 && g_host.last_status == 0);
	CU_ASSERT(r.answers == 1 && r.rc == 0);
	CU_ASSERT(rpc_said(&r, CLEAN(256)));

	verify_stopped_at(&r, 1);
	g_legs[1]->hold = false;
	CU_ASSERT(ut_host_write(&g_host, STRIPE, STRIPE, 'i') == 0);
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(rpc_said(&r, CLEAN(256)));

	CU_ASSERT(ut_host_read(&g_host, 0, 2 * STRIPE) == 0);
	CU_ASSERT(g_host.buf[0] == 'h' && g_host.buf[STRIPE * UT_BLOCKLEN - 1] == 'h' &&
		  g_host.buf[STRIPE * UT_BLOCKLEN] == 'i');
	check_raid_is_free();
	raid_teardown();
}

/* The envelope is in bytes read, those of the parity too, and holds from the first stripe to the
 * last. The verify waits for it with nothing locked. */
static void
test_pacing(void)
{
	static struct spdk_jsonrpc_request r;
	const uint64_t stripe_bytes = NUM_LEGS * STRIP * UT_BLOCKLEN;
	const uint64_t num_stripes = 16;
	uint64_t ms, read_bytes = 0;
	uint8_t leg;

	raid5f_setup(num_stripes, true);
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'verify_nominal_mb_sec':1}") == 0);
	for (leg = 0; leg < NUM_LEGS; leg++) {
		g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	}
	rpc_start(&r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle();
	for (ms = 0; r.answers == 0 && ms < 10000; ms += 10) {
		read_bytes = 0;
		for (leg = 0; leg < NUM_LEGS; leg++) {
			read_bytes += g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] * STRIP *
				      UT_BLOCKLEN;
		}
		/* 1 MiB per second, one stripe ahead at most and one behind */
		CU_ASSERT(read_bytes <= ms * 1024 * 1024 / 1000 + stripe_bytes);
		CU_ASSERT(read_bytes + 2 * stripe_bytes >= ms * 1024 * 1024 / 1000);
		if (ms == 500) {
			CU_ASSERT(g_raid->verify_active);
			CU_ASSERT(ut_host_write(&g_host, 0, 256, 'p') == 0);
		}
		settle_for(10000);
	}
	CU_ASSERT(r.answers == 1 && r.rc == 0);
	CU_ASSERT(rpc_said(&r, CLEAN(512)));

	/* without a limit it takes no time */
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'verify_nominal_mb_sec':0}") == 0);
	check_raid_is_free();

	/* the raid is deleted while the verify waits */
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'verify_nominal_mb_sec':1}") == 0);
	rpc_start(&r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle_for(50000);
	CU_ASSERT(r.answers == 0 && g_raid->verify_active);
	ut_host_close(&g_host);
	g_host.desc = NULL;
	rpc_start(&g_rpc, rpc_bdev_raid_delete, "{'name':'r'}");
	settle_for(1000 * 1000);
	CU_ASSERT(r.answers == 1 && r.rc == -ENODEV);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	g_raid = raid_bdev_find_by_name("r");
	raid_teardown();
}

/* A scan cut into calls certifies the raid with its last one, when those before covered the rest
 * and found it alike. */
static void
test_scan_in_steps(void)
{
	/* the stripe that diverges when its call reads it, NUM_STRIPES: none; the call left out */
	static const struct {
		uint64_t	diverges;
		int		skipped;
		bool		member_changed;
		bool		verified;
	} scans[] = {
		{ NUM_STRIPES, -1, false, true },
		{ 1, -1, false, false },
		{ NUM_STRIPES - 1, -1, false, false },
		{ NUM_STRIPES, 1, false, false },
		{ NUM_STRIPES, -1, true, false },
	};
	const uint64_t per_call = 3;
	uint64_t lba;
	int rc, call;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(scans); i++) {
		raid5f_setup(NUM_STRIPES, true);
		for (call = 0, lba = 0; call < 3; call++, lba += per_call * STRIPE) {
			if (call == scans[i].skipped) {
				continue;
			}
			if (scans[i].diverges < NUM_STRIPES &&
			    scans[i].diverges / per_call == (uint64_t)call) {
				*leg_byte(0, scans[i].diverges, 0) ^= 1;
			}
			if (call == 1 && scans[i].member_changed) {
				CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev,
					      "{'name':'leg2'}") == 0);
				rc = -EINPROGRESS;
				CU_ASSERT(raid_bdev_add_base_bdev(g_raid, "leg2", false, false,
								  status_cb, &rc) == 0);
				settle();
				CU_ASSERT(rc == 0);
				CU_ASSERT(g_raid->num_base_bdevs_operational == NUM_LEGS);
			}
			/* the budget counts blocks of the raid, and stops between two stripes */
			CU_ASSERT(rpc(rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v',"
				      "'start_lba':%" PRIu64 ",'max_blocks':%" PRIu64 "}", lba,
				      per_call * STRIPE - 1) == 0);
			if (call < 2) {
				CU_ASSERT(rpc_told(&g_rpc, "{'verified_blocks':96,"));
				CU_ASSERT(rpc_told(&g_rpc, call == 0 ?
						   "'complete':false,'next_lba':96" :
						   "'complete':false,'next_lba':192"));
				CU_ASSERT(!raid_rebuild_outcome_find("v")->verified);
			}
		}
		CU_ASSERT(rpc_told(&g_rpc, "{'verified_blocks':64,"));
		CU_ASSERT(rpc_told(&g_rpc, "'complete':true,'next_lba':0"));
		CU_ASSERT(raid_rebuild_outcome_find("v")->verified == scans[i].verified);
		raid_teardown();
	}
}

/* A raid1 of three members, whose third is being caught up: not one of the legs compared. While
 * the verify waits for its envelope, the member is rebuilt and joins them. The slots are the
 * same and so is their number of members, but not what is compared. */
static void
test_member_caught_up_during_the_verify(void)
{
	static struct spdk_jsonrpc_request r;
	uint32_t version;
	int rc = -EINPROGRESS;

	legs_setup(3, 4096);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID1, 0, false) == 0);
	host_open();
	host_fill('g');
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}") == 0);
	CU_ASSERT(raid_bdev_add_base_bdev(g_raid, "leg2", false, true, status_cb, &rc) == 0);
	settle();
	CU_ASSERT_FATAL(rc == 0 && g_raid->base_bdev_info[2].read_excluded);

	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'verify_nominal_mb_sec':8}") == 0);
	rpc_start(&r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle_for(100 * 1000);
	CU_ASSERT(r.answers == 0 && r.len == 0);
	CU_ASSERT(raid_rebuild_outcome_find("v")->bytes == RAID_BDEV_LOCKED_CHUNK_SIZE);

	version = g_raid->membership_version;
	CU_ASSERT(rpc(rpc_bdev_raid_start_seeded_rebuild,
		      "{'name':'r','base_bdev':'leg2','ranges':[]}") == 0);
	CU_ASSERT(!g_raid->base_bdev_info[2].read_excluded && !raid_bdev_has_process(g_raid));
	CU_ASSERT(g_raid->membership_version == version);
	settle_for(2 * 1000 * 1000);
	CU_ASSERT(r.answers == 1 && r.rc == -EAGAIN);
	CU_ASSERT(raid_rebuild_outcome_find("v")->state == RAID_REBUILD_OUTCOME_FAILED);
	raid_teardown();
}

/* The copies of a raid1 are read at once, each of them once, and each that differs is told. A copy that
 * does not read ends the verify. */
static void
test_copies_read_at_once(void)
{
	static struct spdk_jsonrpc_request r;
	uint8_t leg, held;

	legs_setup(3, 4096);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID1, 0, false) == 0);
	host_open();
	host_fill('g');
	for (held = 0; held < 3; held++) {
		for (leg = 0; leg < 3; leg++) {
			g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] = 0;
		}
		g_legs[held]->hold = true;
		rpc_start(&r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
		settle();
		CU_ASSERT(r.answers == 0);
		for (leg = 0; leg < 3; leg++) {
			CU_ASSERT(g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] == 1);
		}
		g_legs[held]->hold = false;
		leg_release(g_legs[held]);
		settle();
		CU_ASSERT(r.answers == 1 && r.rc == 0);
		CU_ASSERT(rpc_told(&r, "'divergent_blocks':0,'complete':true"));
		for (leg = 0; leg < 3; leg++) {
			CU_ASSERT(g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] ==
				  4096 * UT_BLOCKLEN / RAID_BDEV_LOCKED_CHUNK_SIZE);
		}
	}

	*leg_byte(2, 0, 4095 * UT_BLOCKLEN) ^= 1;
	CU_ASSERT(verify() == 0);
	CU_ASSERT(!rpc_told(&g_rpc, "'divergent_blocks':0,"));
	*leg_byte(2, 0, 4095 * UT_BLOCKLEN) ^= 1;

	for (leg = 0; leg < 3; leg++) {
		g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
		CU_ASSERT(verify() == -EIO);
		g_legs[leg]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
		CU_ASSERT(verify() == 0 && rpc_told(&g_rpc, "'divergent_blocks':0,'complete':true"));
	}
	raid_teardown();
}

/* What a target of ours does with NVMF_OPC_CHECKSUMS (0301) */
static bool
tell_checksums(struct ut_disk *d, const struct spdk_nvme_cmd *cmd, void *buf, size_t nbytes)
{
	uint64_t lba = from_le64(&cmd->cdw10), num_blocks = (uint64_t)from_le32(&cmd->cdw12) + 1;

	CU_ASSERT(cmd->opc == NVMF_OPC_CHECKSUMS && cmd->cdw13 == 4096 / UT_BLOCKLEN);
	CU_ASSERT_FATAL(lba + num_blocks <= d->bdev.blockcnt);
	CU_ASSERT_FATAL(nbytes == num_blocks * UT_BLOCKLEN / 4096 * sizeof(uint64_t));
	nvmf_checksum_blocks(buf, d->data + lba * UT_BLOCKLEN, num_blocks * UT_BLOCKLEN, 4096);
	return true;
}

/* One that says it knows the command, and does not do it */
static bool
fail_checksums(struct ut_disk *d, const struct spdk_nvme_cmd *cmd, void *buf, size_t nbytes)
{
	return false;
}

static void
leg_is_nvme(uint8_t leg, bool (*nvme)(struct ut_disk *, const struct spdk_nvme_cmd *, void *, size_t))
{
	g_legs[leg]->nvme = nvme;
	/* the bdev layer asked as it was plugged */
	g_legs[leg]->bdev.io_type_supported |= 1u << SPDK_BDEV_IO_TYPE_NVME_IO;
}

/* The copies are compared by their checksums, and those of a target that does not tell them are read.
 * Whichever do, one wrong byte is told on any leg, up to the last blocks, which do not fill a chunk. */
static void
test_copies_compared_by_checksums(void)
{
	const uint64_t size = 4096 + 3, chunks = 4096 * UT_BLOCKLEN / RAID_BDEV_LOCKED_CHUNK_SIZE + 1;
	const uint64_t wrong[] = { 0, 4095 * UT_BLOCKLEN, size * UT_BLOCKLEN - 1 };
	uint8_t leg, telling, i;
	bool tells;

	/* telling: the legs that know the command, a bit for each */
	for (telling = 0; telling < 8; telling++) {
		legs_setup(3, size + RAID_BDEV_MIN_DATA_OFFSET_SIZE / UT_BLOCKLEN);
		SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID1, 0, true) == 0);
		CU_ASSERT_FATAL(g_raid->bdev.blockcnt == size);
		host_open();
		host_fill('g');
		for (leg = 0; leg < 3; leg++) {
			leg_is_nvme(leg, (telling & 1u << leg) != 0 ? tell_checksums : fail_checksums);
			g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] = 0;
		}
		CU_ASSERT(verify() == 0 && rpc_told(&g_rpc, "'divergent_blocks':0,'complete':true"));
		for (leg = 0; leg < 3; leg++) {
			tells = (telling & 1u << leg) != 0;
			CU_ASSERT(g_legs[leg]->count[SPDK_BDEV_IO_TYPE_READ] == (tells ? 0 : chunks));
			/* one that did not once is not asked again */
			CU_ASSERT(g_legs[leg]->count[SPDK_BDEV_IO_TYPE_NVME_IO] == (tells ? chunks : 1));
		}
		for (leg = 0; leg < 3; leg++) {
			for (i = 0; i < SPDK_COUNTOF(wrong); i++) {
				*leg_byte(leg, 0, wrong[i]) ^= 1;
				CU_ASSERT(verify() == 0 && !rpc_told(&g_rpc, "'divergent_blocks':0,"));
				*leg_byte(leg, 0, wrong[i]) ^= 1;
			}
		}
		/* the disk of a leg fails: neither its checksums nor its blocks */
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_NVME_IO] = true;
		CU_ASSERT(verify() == -EIO);
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_READ] = false;
		g_legs[1]->fail[SPDK_BDEV_IO_TYPE_NVME_IO] = false;
		CU_ASSERT(verify() == 0 && rpc_told(&g_rpc, "'divergent_blocks':0,'complete':true"));
		raid_teardown();
	}
}

/* A leg leaves while it is asked for its checksums, and they do not come: it is not read. */
static void
test_leg_leaves_as_it_tells(void)
{
	static struct spdk_jsonrpc_request r;

	legs_setup(3, 4096);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID1, 0, false) == 0);
	host_open();
	host_fill('g');
	leg_is_nvme(2, fail_checksums);
	g_legs[2]->hold = true;
	rpc_start(&r, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'v'}");
	settle();
	CU_ASSERT(r.answers == 0 && g_legs[2]->held == 1);
	g_raid->base_bdev_info[2].is_failed = true;
	g_legs[2]->count[SPDK_BDEV_IO_TYPE_READ] = 0;
	g_legs[2]->hold = false;
	leg_release(g_legs[2]);
	settle();
	CU_ASSERT(r.answers == 1 && r.rc == -EAGAIN);
	CU_ASSERT(g_legs[2]->count[SPDK_BDEV_IO_TYPE_READ] == 0);
	g_raid->base_bdev_info[2].is_failed = false;
	raid_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	CU_initialize_registry();
	suite = CU_add_suite("raid_verify", NULL, NULL);
	CU_ADD_TEST(suite, test_clean_array);
	CU_ADD_TEST(suite, test_divergence_at_its_stripe);
	CU_ADD_TEST(suite, test_strip_in_several_reads);
	CU_ADD_TEST(suite, test_bounded_list);
	CU_ADD_TEST(suite, test_refusals);
	CU_ADD_TEST(suite, test_one_at_a_time);
	CU_ADD_TEST(suite, test_read_error);
	CU_ADD_TEST(suite, test_member_removed);
	CU_ADD_TEST(suite, test_raid_deleted);
	CU_ADD_TEST(suite, test_shutdown);
	CU_ADD_TEST(suite, test_host_write_during_the_verify);
	CU_ADD_TEST(suite, test_pacing);
	CU_ADD_TEST(suite, test_scan_in_steps);
	CU_ADD_TEST(suite, test_member_caught_up_during_the_verify);
	CU_ADD_TEST(suite, test_copies_read_at_once);
	CU_ADD_TEST(suite, test_copies_compared_by_checksums);
	CU_ADD_TEST(suite, test_leg_leaves_as_it_tells);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();

	return failures;
}
