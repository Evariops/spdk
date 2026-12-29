/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The RPCs of the raid module as the control plane meets them: what each one refuses, with which
 * error, and that a refusal changes nothing; and what the ones that read state say of it. */

#include "ut_raid_service.h"

/* A string of 192 characters, one too many for a token: RAID_REBUILD_TOKEN_MAX */
#define T32		"tttttttttttttttttttttttttttttttt"
#define LONG_TOKEN	T32 T32 T32 T32 T32 T32

/* Two members in service, and a leg that no raid holds. */
static void
setup(void)
{
	bench_open(3);
	SPDK_CU_ASSERT_FATAL(create(2, 1) == 0);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);
}

static void
teardown(void)
{
	/* the raid is of the first two */
	g_num_legs = 2;
	check_raid();
	g_num_legs = 3;
	CU_ASSERT(leg_is_free(g_legs[2]));
	raid_close();
	legs_teardown();
}

/* ── Refusals ──────────────────────────────────────────────────────── */

struct refusal {
	spdk_rpc_method_handler	handler;
	const char		*params;
	int			rc;
	/* a piece of the message: it is this refusal, and no other with the same code */
	const char		*told;
};

static void
refused(const struct refusal *refusals, size_t num)
{
	uint64_t seq = g_raid->sb != NULL ? g_raid->sb->seq_number : 0;
	uint32_t version = g_raid->membership_version;
	size_t i;

	for (i = 0; i < num; i++) {
		if (rpc(refusals[i].handler, "%s", refusals[i].params) != refusals[i].rc ||
		    !rpc_told(&g_rpc, refusals[i].told)) {
			CU_FAIL("not the refusal that was wanted");
			printf("\n  %s: answered %d (%s)\n", refusals[i].params, g_rpc.rc,
			       g_rpc.text);
		}
	}
	/* nothing was written, and nobody came or left */
	CU_ASSERT(g_raid->sb == NULL || g_raid->sb->seq_number == seq);
	CU_ASSERT(g_raid->membership_version == version);
	CU_ASSERT(g_raid->process == NULL && !g_raid->verify_active && g_raid->num_repairs == 0);
	CU_ASSERT(TAILQ_FIRST(&g_raid_bdev_list) == g_raid &&
		  TAILQ_NEXT(g_raid, global_link) == NULL);
}

#define REFUSED(refusals)	refused(refusals, SPDK_COUNTOF(refusals))

#define INVALID		SPDK_JSONRPC_ERROR_INVALID_PARAMS
#define PARSE		SPDK_JSONRPC_ERROR_PARSE_ERROR
#define INTERNAL	SPDK_JSONRPC_ERROR_INTERNAL_ERROR

/* What was read of a request before what is wrong with it goes with it. */
static void
test_requests_that_do_not_decode(void)
{
	static const struct refusal refusals[] = {
		{ rpc_bdev_raid_create, "{'name':'x','lvl':1}", PARSE, "decode" },
		{ rpc_bdev_raid_claim, "{'name':'r','owner':'x'}", INVALID, "Invalid parameters" },
		{
			rpc_bdev_raid_journal_view_epoch, "{'name':'r','view_epoch':'x'}", INVALID,
			"Invalid parameters"
		},
		{
			rpc_bdev_raid_set_read_preference, "{'name':'r','bdev':'leg1'}", INVALID,
			"Invalid parameters"
		},
		{ rpc_bdev_raid_settle, "{'name':'r','force':true}", INVALID, "Invalid parameters" },
		{ rpc_bdev_raid_delete, "{'name':'r','force':true}", PARSE, "decode" },
		{
			rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','bdev':'leg2'}", INTERNAL,
			"decode"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'r','base_bdev':'leg1','ranges':[{'offset_blocks':0}]}", PARSE,
			"decode"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild_from_epoch,
			"{'name':'r','base_bdev':'leg1'}",
			PARSE, "decode"
		},
		{ rpc_bdev_raid_remove_base_bdev, "{'bdev':'leg1'}", PARSE, "decode" },
		{ rpc_bdev_raid_set_envelopes, "{'regime':'nominal','mb_sec':1}", PARSE, "decode" },
		{ rpc_bdev_raid_get_envelopes, "{'regime':'nominal'}", INVALID, "no parameters" },
		{
			rpc_bdev_raid_get_rebuild_outcomes, "{'token':'t','state':'x'}", PARSE,
			"decode"
		},
		{ rpc_bdev_raid_set_options, "{'window':1}", PARSE, "decode" },
		{
			rpc_bdev_raid_clear_superblock, "{'base_bdev':'leg2','force':true}",
			INVALID, "decode"
		},
		{ rpc_bdev_raid_restamp_copied_member, "{'base_bdev':'leg2'}", INVALID, "decode" },
		{ rpc_bdev_raid_rebuild_ranges, "{'name':'r'}", INVALID, "decode" },
		{
			rpc_bdev_raid_rebuild_ranges, "{'name':'r','ranges':[{'start_lba':0}]}",
			INVALID, "decode"
		},
		{
			rpc_bdev_raid_verify_ranges, "{'name':'r','ranges':[{'num_blocks':1}]}",
			PARSE, "decode"
		},
		{ rpc_vbdev_nexus_enable_heat, "{'name':'r','region':1}", INVALID, "decode" },
		{ rpc_vbdev_nexus_disable_heat, "{'name':'r','region':1}", INVALID, "decode" },
		{ rpc_vbdev_nexus_get_heat, "{'name':'r','region':1}", INVALID, "decode" },
	};

	setup();
	REFUSED(refusals);
	teardown();
}

static void
test_requests_for_another_raid(void)
{
	static const struct refusal refusals[] = {
		/* none of that name */
		{ rpc_bdev_raid_claim, "{'name':'x','incarnation':'i'}", -ENODEV, "No such raid" },
		{
			rpc_bdev_raid_journal_view_epoch,
			"{'name':'x','view_epoch':2,'expected_incarnation':'ut'}", -ENODEV,
			"No such raid"
		},
		{ rpc_bdev_raid_set_read_preference, "{'name':'x'}", -ENODEV, "No such raid" },
		{ rpc_bdev_raid_settle, "{'name':'x'}", -ENODEV, "No such raid" },
		{ rpc_bdev_raid_delete, "{'name':'x'}", -ENODEV, "not found" },
		{
			rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'x','base_bdev':'leg2'}",
			-ENODEV, "raid bdev x is not found"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'x','base_bdev':'leg1','ranges':[]}", -ENODEV,
			"raid bdev x is not found"
		},
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'x','ranges':[{'start_lba':0,'num_blocks':1}]}", -ENODEV,
			"not found"
		},
		{ rpc_bdev_raid_verify_ranges, "{'name':'x'}", -ENODEV, "x not found" },
		{ rpc_vbdev_nexus_enable_heat, "{'name':'x'}", -ENODEV, "not found" },
		{ rpc_vbdev_nexus_get_heat, "{'name':'x'}", -ENODEV, "not found" },
		/* one of that name, of another owner */
		{
			rpc_bdev_raid_claim, "{'name':'r','incarnation':'other'}", -EEXIST,
			"already claimed by 'ut'"
		},
		{
			rpc_bdev_raid_journal_view_epoch,
			"{'name':'r','view_epoch':2,'expected_incarnation':'other'}", -ESTALE,
			"another incarnation than 'other'"
		},
		{
			rpc_bdev_raid_delete, "{'name':'r','expected_incarnation':'other'}",
			-ESTALE, "stale incarnation"
		},
		{
			rpc_bdev_raid_add_base_bdev,
			"{'raid_bdev':'r','base_bdev':'leg2','expected_incarnation':'other'}",
			-ESTALE, "stale incarnation"
		},
		{
			rpc_bdev_raid_remove_base_bdev,
			"{'name':'leg1','expected_incarnation':'other'}",
			-ESTALE, "Failed to remove"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'r','base_bdev':'leg1','ranges':[],"
			"'expected_incarnation':'other'}",
			-ESTALE, "stale incarnation"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild_from_epoch,
			"{'name':'r','base_bdev':'leg1','cbt_bdev':'c','epoch_id':'e',"
			"'expected_incarnation':'other'}", -ESTALE, "stale incarnation"
		},
		{
			rpc_bdev_raid_verify_ranges, "{'name':'r','expected_incarnation':'other'}",
			-ESTALE, "stale incarnation"
		},
	};

	setup();
	REFUSED(refusals);
	teardown();
}

/* No raid without the one that owns it: only its superblock makes an unclaimed one. */
#define CREATE(incarnation, more)							\
	"{'name':'x','base_bdevs':['leg2'],'incarnation':'" incarnation "'," more "}"
#define VIEW		\
	"'raid_level':'raid1','superblock':true,'view_epoch':1,'lineage':'" LINEAGE "'"

static void
test_requests_that_make_no_sense(void)
{
	static const struct refusal refusals[] = {
		{
			rpc_bdev_raid_create, CREATE("", "'raid_level':'raid1'"), -EINVAL,
			"Failed to create RAID bdev x"
		},
		{
			rpc_bdev_raid_create, CREATE(T32 T32, "'raid_level':'raid1'"), -EINVAL,
			"Failed to create RAID bdev x"
		},
		{ rpc_bdev_raid_create, CREATE("", VIEW), -EINVAL, "Failed to create RAID bdev x" },
		{
			rpc_bdev_raid_create, CREATE(T32 T32, VIEW), -EINVAL,
			"Failed to create RAID bdev x"
		},
		/* a strip that is less than a block: found once its member is in */
		{
			rpc_bdev_raid_create,
			CREATE("ut", "'raid_level':'concat','strip_size_kb':1"), -EINVAL,
			"Failed to create RAID bdev x"
		},
		{
			rpc_bdev_raid_claim, "{'name':'r','incarnation':''}", -EINVAL,
			"1 to 63 characters"
		},
		{
			rpc_bdev_raid_claim, "{'name':'r','incarnation':'" T32 T32 "'}", -EINVAL,
			"1 to 63 characters"
		},
		{
			rpc_bdev_raid_set_read_preference, "{'name':'r','base_bdev':'leg2'}",
			-ENODEV, "no read preference for leg2"
		},
		{
			rpc_bdev_raid_add_base_bdev,
			"{'raid_bdev':'r','base_bdev':'leg2',"
			"'skip_rebuild':true,'write_only':true}",
			-EINVAL, "mutually exclusive"
		},
		/* no slot is empty */
		{
			rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg2'}",
			-EINVAL, "Failed to add base bdev leg2"
		},
		{ rpc_bdev_raid_remove_base_bdev, "{'name':'leg2'}", -ENODEV, "Failed to remove" },
		{ rpc_bdev_raid_remove_base_bdev, "{'name':'leg9'}", -ENODEV, "Failed to remove" },
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'r','base_bdev':'leg2','ranges':[]}",
			-ENODEV, "leg2 is not a member"
		},
		/* it holds all the data: a rebuild would do no more than doubt it */
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'r','base_bdev':'leg1','ranges':[]}",
			-EINVAL, "leg1 is not write_only-attached"
		},
		{
			rpc_bdev_raid_set_envelopes, "{'regime':'night'}", -EINVAL,
			"unknown regime 'night'"
		},
		{
			rpc_bdev_raid_set_options, "{'process_window_size_kb':0}", -EINVAL,
			"Invalid argument"
		},
		{
			rpc_bdev_raid_set_options, "{'write_intent_delay_sec':4}", -EINVAL,
			"Invalid argument"
		},
		/* a member of a raid is not to be stamped by hand */
		{
			rpc_bdev_raid_clear_superblock, "{'base_bdev':'leg1'}", INTERNAL,
			"Operation not permitted"
		},
		{
			rpc_bdev_raid_restamp_copied_member,
			"{'base_bdev':'leg1','member_uuid':'" LINEAGE "',"
			"'source_uuid':'" LINEAGE "','lineage':'" LINEAGE "'}",
			-EPERM, "Operation not permitted"
		},
		/* a leg that was never one has nothing to restamp */
		{
			rpc_bdev_raid_restamp_copied_member,
			"{'base_bdev':'leg2','member_uuid':'" LINEAGE "',"
			"'source_uuid':'" LINEAGE "','lineage':'" LINEAGE "'}",
			-EINVAL, "Invalid argument"
		},
		{ rpc_bdev_raid_rebuild_ranges, "{'name':'r','ranges':[]}", INVALID, "no ranges" },
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':0,'num_blocks':1},"
			"{'start_lba':8,'num_blocks':0}]}", INVALID, "zero-length range"
		},
		/* past the end: found by the bdev layer, once under way */
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':40,'num_blocks':1}]}", -EINVAL,
			"rebuild_ranges failed"
		},
	};

	setup();
	REFUSED(refusals);
	teardown();
}

/* A member waits for the ranges it missed: only sound ones start its rebuild. */
static void
test_seeds_that_make_no_sense(void)
{
#define SEEDED(ranges)	"{'name':'r','base_bdev':'leg1','ranges':[" ranges "]}"
#define RANGE(off, n)	"{'offset_blocks':" #off ",'length_blocks':" #n "}"
#define FROM_EPOCH	"{'name':'r','base_bdev':'leg1','cbt_bdev':'c','epoch_id':'e'}"
	static const struct refusal refusals[] = {
		{
			rpc_bdev_raid_start_seeded_rebuild, SEEDED(RANGE(4, 0)), INVALID,
			"range 0 [4, +0)"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild, SEEDED(RANGE(40, 1)), INVALID,
			"range 0 [40, +1)"
		},
		/* the ranges are sorted first */
		{
			rpc_bdev_raid_start_seeded_rebuild, SEEDED(RANGE(39, 2) "," RANGE(0, 1)),
			INVALID, "range 1 [39, +2)"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild,
			SEEDED(RANGE(8, 4) "," RANGE(20, 1) "," RANGE(4, 5)), INVALID,
			"ranges 0 and 1 overlap"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild, SEEDED(RANGE(8, 4) "," RANGE(8, 4)),
			INVALID, "ranges 0 and 1 overlap"
		},
		/* not the sum of the two, which is 0 */
		{
			rpc_bdev_raid_start_seeded_rebuild, SEEDED(RANGE(8, 18446744073709551608)),
			INVALID, "exceeds the raid size (40 blocks)"
		},
		{
			rpc_bdev_raid_start_seeded_rebuild,
			"{'name':'r','base_bdev':'leg1','ranges':[],"
			"'rebuild_token':'" LONG_TOKEN "'}",
			-ENAMETOOLONG, "rebuild_token exceeds 191 characters"
		},
	};
	/* what the cbt says of the epoch, then of its ranges */
	static const struct {
		int	covers_rc;
		int	ranges_rc;
		struct refusal refusal;
	} epochs[] = {
		{
			-EINVAL, 0, {
				rpc_bdev_raid_start_seeded_rebuild_from_epoch, FROM_EPOCH, -EINVAL,
				"not frozen since the member was attached"
			}
		},
		{
			-EXDEV, 0, {
				rpc_bdev_raid_start_seeded_rebuild_from_epoch, FROM_EPOCH, -EXDEV,
				"opened for another member, or over another raid"
			}
		},
		{
			-ENOENT, 0, {
				rpc_bdev_raid_start_seeded_rebuild_from_epoch, FROM_EPOCH, -ENOENT,
				"No such file or directory"
			}
		},
		{
			0, -E2BIG, {
				rpc_bdev_raid_start_seeded_rebuild_from_epoch, FROM_EPOCH, -E2BIG,
				"gives no seed"
			}
		},
	};
	size_t i;

	setup();
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(host_write(8, 4, 0x22) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);
	REFUSED(refusals);
	for (i = 0; i < SPDK_COUNTOF(epochs); i++) {
		g_cbt.covers_rc = epochs[i].covers_rc;
		g_cbt.ranges_rc = epochs[i].ranges_rc;
		refused(&epochs[i].refusal, 1);
	}
	CU_ASSERT(member(g_legs[1])->write_only_pending && !serves(g_legs[1]));

	/* touching ranges, out of order, are what a rebuild takes */
	CU_ASSERT(rpc(rpc_bdev_raid_start_seeded_rebuild,
		      SEEDED(RANGE(10, 2) "," RANGE(8, 2))) == 0);
	CU_ASSERT(rpc_said(&g_rpc, "{'rebuild_id':'r:leg1'}"));
	settle_for(100 * 1000);
	CU_ASSERT(serves(g_legs[1]));
	teardown();
}

/* A raid5f: no leg serves without all its data, and only whole stripes are written. */
static void
test_requests_a_raid5f_refuses(void)
{
	static const struct refusal refusals[] = {
		{
			rpc_bdev_raid_add_base_bdev,
			"{'raid_bdev':'r','base_bdev':'leg3','write_only':true}", -EINVAL,
			"requires a raid1"
		},
		{
			rpc_bdev_raid_set_read_preference, "{'name':'r','base_bdev':'leg1'}",
			-ENOTSUP, "no read preference"
		},
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':0,'num_blocks':8},"
			"{'start_lba':4,'num_blocks':8}]}", INVALID,
			"range 1 [4, +8) not aligned to the full stripe (8 blocks)"
		},
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':8,'num_blocks':4}]}", INVALID,
			"range 0 [8, +4) not aligned"
		},
	};
	/* with a member out, there is nothing to compare, and nothing to rebuild from */
	static const struct refusal degraded[] = {
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':0,'num_blocks':8}]}", -ENODEV,
			"a repair takes 3, 2 are there"
		},
		{ rpc_bdev_raid_verify_ranges, "{'name':'r'}", -EAGAIN, "all 3 members" },
	};

	legs_setup(4, DATA_OFFSET + DATA / 2);
	g_num_legs = 3;
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_RAID5F, 16, true) == 0);
	g_num_legs = 4;
	host_open();
	host_fill(0x11);
	REFUSED(refusals);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg0'}") == 0);
	REFUSED(degraded);
	CU_ASSERT(ut_host_read(&g_host, 0, DATA) == 0 && g_host.buf[0] == 0x11 &&
		  memcmp(g_host.buf, g_host.buf + 1, DATA * UT_BLOCKLEN - 1) == 0);
	ut_host_close(&g_host);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* A concat has nothing to compare, to choose from, or to rebuild from. */
static void
test_requests_a_concat_refuses(void)
{
	static const struct refusal refusals[] = {
		{
			rpc_bdev_raid_verify_ranges, "{'name':'r'}", -EINVAL,
			"requires an ONLINE raid1 or raid5f"
		},
		{
			rpc_bdev_raid_rebuild_ranges,
			"{'name':'r','ranges':[{'start_lba':0,'num_blocks':8}]}", -ENOTSUP,
			"without redundancy"
		},
		{
			rpc_bdev_raid_set_read_preference, "{'name':'r','base_bdev':'leg1'}",
			-ENOTSUP, "no read preference"
		},
	};

	legs_setup(2, DATA_OFFSET + DATA / 2);
	SPDK_CU_ASSERT_FATAL(raid_create(SPDK_BDEV_RAID_LEVEL_CONCAT, 16, true) == 0);
	REFUSED(refusals);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* ── What they answer ──────────────────────────────────────────────── */

static void
test_envelopes(void)
{
#define ENVELOPES(regime, rebuild, rebuild_m, verify, verify_m, relocate, relocate_m, max)	\
	"{'regime':'" regime "','rebuild_nominal_mb_sec':" #rebuild				\
	",'rebuild_maintenance_mb_sec':" #rebuild_m ",'verify_nominal_mb_sec':" #verify		\
	",'verify_maintenance_mb_sec':" #verify_m ",'relocate_nominal_mb_sec':" #relocate	\
	",'relocate_maintenance_mb_sec':" #relocate_m ",'max_concurrent_rebuilds':" #max "}"
	static const struct {
		const char *set;
		const char *then;
		/* what a rebuild, a verify and a relocation are held to */
		uint32_t active[3];
	} steps[] = {
		{ "", ENVELOPES("nominal", 0, 0, 0, 0, 0, 0, 0), { 0, 0, 0 } },
		{
			ENVELOPES("nominal", 1, 2, 3, 4, 5, 6, 7),
			ENVELOPES("nominal", 1, 2, 3, 4, 5, 6, 7), { 1, 3, 5 }
		},
		/* what is not named stays as it is */
		{
			"{'regime':'maintenance'}", ENVELOPES("maintenance", 1, 2, 3, 4, 5, 6, 7),
			{ 2, 4, 6 }
		},
		{
			"{'verify_maintenance_mb_sec':0}", ENVELOPES("maintenance", 1, 2, 3, 0, 5,
								     6, 7),
			{ 2, 0, 6 }
		},
		{ "{'regime':'nominal'}", ENVELOPES("nominal", 1, 2, 3, 0, 5, 6, 7), { 1, 3, 5 } },
	};
	size_t i;
	int c;

	setup();
	for (i = 0; i < SPDK_COUNTOF(steps); i++) {
		CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "%s", steps[i].set) == 0);
		CU_ASSERT(rpc_said(&g_rpc, steps[i].then));
		CU_ASSERT(rpc(rpc_bdev_raid_get_envelopes, "%s", "") == 0);
		CU_ASSERT(rpc_said(&g_rpc, steps[i].then));
		for (c = RAID_ENVELOPE_REBUILD; c < RAID_ENVELOPE_CLASS_MAX; c++) {
			CU_ASSERT(raid_envelope_active_mb_sec(c) == steps[i].active[c]);
		}
	}
	teardown();
}

/* What the raid says of its member in the slot n, from there on */
static const char *
told_of_member(const char *name)
{
	char want[64];

	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'online'}") == 0);
	snprintf(want, sizeof(want), "\"name\":%s%s%s", name != NULL ? "\"" : "",
		 name != NULL ? name : "null", name != NULL ? "\"" : "");
	return strstr(g_rpc.text, want);
}

static bool
member_says(const char *name, const char *piece)
{
	const char *from = told_of_member(name), *to;
	char want[128], *c;

	snprintf(want, sizeof(want), "%s", piece);
	for (c = want; *c != '\0'; c++) {
		*c = *c == '\'' ? '"' : *c;
	}
	SPDK_CU_ASSERT_FATAL(from != NULL);
	to = strchr(from, '}');
	from = strstr(from, want);
	if (from != NULL && from < to) {
		return true;
	}
	printf("\n  %s does not say %s in %s\n", name, piece, g_rpc.text);
	return false;
}

/* The one state per member that the control plane acts on, from its removal to its return */
static void
test_the_states_of_a_member(void)
{
	setup();
	g_cbt.has_latest = true;
	snprintf(g_cbt.latest.nonce, sizeof(g_cbt.latest.nonce), "n1");
	g_cbt.latest.state = "open";
	g_cbt.latest.truncated = true;
	CU_ASSERT(member_says("leg1", "'state':'configured'"));
	CU_ASSERT(member_says("leg1", "'epoch_nonce':'n1','epoch_state':'open','truncated':true"));
	g_cbt.has_latest = false;
	CU_ASSERT(member_says("leg1", "'remove_error':0,'read_preferred':false"));
	CU_ASSERT(strstr(g_rpc.text, "epoch_nonce") == NULL);
	CU_ASSERT(rpc_told(&g_rpc, "'incarnation':'ut','lineage':'" LINEAGE "','view_epoch':1"));

	/* out */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(told_of_member("leg1") == NULL);
	CU_ASSERT(member_says(NULL, "'state':'absent'"));

	/* on its way in: its superblock is being read */
	g_legs[1]->hold = true;
	rpc_start(&g_rpc, rpc_bdev_raid_add_base_bdev,
		  "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}");
	settle();
	CU_ASSERT(g_rpc.answers == 0 && g_legs[1]->held > 0);
	{
		static struct spdk_jsonrpc_request bdevs;

		rpc_start(&bdevs, rpc_bdev_raid_get_bdevs, "{'category':'online'}");
		CU_ASSERT(rpc_told(&bdevs, "'state':'configuring'"));
	}
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle();
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);
	CU_ASSERT(member_says("leg1", "'state':'write_only'"));

	/* and back, with nothing to copy; since now, not since it came */
	member(g_legs[1])->state_since = 1;
	CU_ASSERT(rpc(rpc_bdev_raid_start_seeded_rebuild,
		      "{'name':'r','base_bdev':'leg1','ranges':[]}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(member_says("leg1", "'state':'configured'"));
	CU_ASSERT(member(g_legs[1])->state_since > 1);

	/* failed, and there is no superblock that says so: it stays, for the control plane */
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = true;
	g_legs[1]->fail_next_writes = 1;
	CU_ASSERT(host_write(0, 1, 0x22) != 0);
	CU_ASSERT(member_says("leg1", "'state':'failed'"));
	CU_ASSERT(member_says("leg1", "'remove_error':-5"));
	g_legs[0]->fail[SPDK_BDEV_IO_TYPE_FLUSH] = false;
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(member_says(NULL, "'state':'absent'"));
	teardown();
}

/* A read goes to the member that was named, at a queue depth of one. */
static void
test_read_preference(void)
{
	static const struct {
		const char	*params;
		uint8_t		reads_from;
	} steps[] = {
		{ "{'name':'r'}", 0 },
		{ "{'name':'r','base_bdev':'leg1'}", 1 },
		{ "{'name':'r','base_bdev':'leg0'}", 0 },
		{ "{'name':'r','base_bdev':'leg1'}", 1 },
		{ "{'name':'r'}", 0 },
	};
	uint64_t reads[2];
	size_t i;
	int n;

	setup();
	for (i = 0; i < SPDK_COUNTOF(steps); i++) {
		CU_ASSERT(rpc(rpc_bdev_raid_set_read_preference, "%s", steps[i].params) == 0);
		reads[0] = g_legs[0]->count[SPDK_BDEV_IO_TYPE_READ];
		reads[1] = g_legs[1]->count[SPDK_BDEV_IO_TYPE_READ];
		for (n = 0; n < 4; n++) {
			CU_ASSERT(ut_host_read(&g_host, n, 1) == 0 && g_host.buf[0] == 0x11);
		}
		reads[steps[i].reads_from] += 4;
		CU_ASSERT(g_legs[0]->count[SPDK_BDEV_IO_TYPE_READ] == reads[0]);
		CU_ASSERT(g_legs[1]->count[SPDK_BDEV_IO_TYPE_READ] == reads[1]);
	}
	teardown();
}

/* What the registry says of the attempt "t", or of all with no filter */
static bool
outcomes_say(const char *filter, const char *piece)
{
	static struct spdk_jsonrpc_request r;

	rpc_start(&r, rpc_bdev_raid_get_rebuild_outcomes, "%s", filter);
	return r.answers == 1 && r.rc == 0 && (piece[0] == '[' ? rpc_said(&r, piece) :
					       rpc_told(&r, piece));
}

/* An attempt from its start to its end. How else it can end: ../raid_process. */
static void
test_rebuild_outcomes(void)
{
	setup();
	CU_ASSERT(outcomes_say("", "[]"));
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(host_write(8, 4, 0x22) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'r','base_bdev':'leg1','write_only':true}") == 0);

	g_legs[1]->hold = true;
	CU_ASSERT(rpc(rpc_bdev_raid_start_seeded_rebuild, "{'name':'r','base_bdev':'leg1',"
		      "'ranges':[{'offset_blocks':8,'length_blocks':4}],"
		      "'rebuild_token':'t'}") == 0);
	settle();
	/* a request for each block, in a window of so few */
	CU_ASSERT(g_legs[1]->held == 4);
	CU_ASSERT(outcomes_say("{'token':'t'}",
			       "[{'token':'t','raid_bdev':'r','base_bdev':'leg1','state':'running',"
			       "'bytes':0,'verified':false,'windows_repaired':0,'finished_at':0}]"));
	CU_ASSERT(outcomes_say("{'token':'other'}", "[]"));

	/* the copy, its flush, then the read of the verify */
	while (g_legs[1]->held > 0 && g_raid->process->verify == NULL) {
		CU_ASSERT(outcomes_say("", "'state':'running'"));
		leg_release(g_legs[1]);
		settle();
	}
	CU_ASSERT(outcomes_say("", "'state':'verifying','bytes':16384,'verified':false"));
	g_legs[1]->hold = false;
	leg_release(g_legs[1]);
	settle_for(100 * 1000);
	CU_ASSERT(outcomes_say("", "'state':'succeeded','bytes':16384,'verified':true"));
	CU_ASSERT(serves(g_legs[1]));

	/* kept for a while after the end */
	outcomes_expire();
	CU_ASSERT(outcomes_say("", "[]"));
	teardown();
}

/* Two raids of one node, a member of each to be rebuilt: the node takes one rebuild at a time. */
static void
test_two_raids(void)
{
	static struct spdk_jsonrpc_request other;
	struct raid_bdev *s;

	bench_open(4);
	SPDK_CU_ASSERT_FATAL(create(2, 1) == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_create, "{'name':'s','raid_level':'raid1','superblock':true,"
		      "'incarnation':'ut','base_bdevs':['leg2','leg3']}") == 0);
	s = raid_bdev_find_by_name("s");
	SPDK_CU_ASSERT_FATAL(s != NULL);
	raid_open();
	CU_ASSERT(host_write(0, DATA, 0x11) == 0);

	/* a verify that holds the token "t" */
	g_legs[0]->hold = true;
	rpc_start(&g_rpc, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'t'}");
	settle();
	CU_ASSERT(g_rpc.answers == 0);
	rpc_start(&other, rpc_bdev_raid_get_bdevs, "{'category':'online'}");
	CU_ASSERT(rpc_told(&other, "'verify_token':'t','verify_since':"));
	rpc_start(&other, rpc_bdev_raid_verify_ranges, "{'name':'r','token':'u'}");
	CU_ASSERT(other.answers == 1 && other.rc == -EBUSY && rpc_told(&other, "'t'"));
	rpc_start(&other, rpc_bdev_raid_verify_ranges, "{'name':'s','token':'t'}");
	CU_ASSERT(other.answers == 1 && other.rc == -EBUSY);
	CU_ASSERT(rpc_told(&other, "token 't' names an attempt under way"));
	CU_ASSERT(!s->verify_active);
	g_legs[0]->hold = false;
	leg_release(g_legs[0]);
	settle();
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.rc == 0);

	/* one at a time */
	CU_ASSERT(rpc(rpc_bdev_raid_set_envelopes, "{'max_concurrent_rebuilds':1}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg3'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev,
		      "{'raid_bdev':'s','base_bdev':'leg3','write_only':true}") == 0);
	g_legs[0]->hold = true;
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'r','base_bdev':'leg1'}") == 0);
	SPDK_CU_ASSERT_FATAL(g_raid->process != NULL);
	rpc_start(&other, rpc_bdev_raid_start_seeded_rebuild,
		  "{'name':'s','base_bdev':'leg3','ranges':[]}");
	CU_ASSERT(other.answers == 1 && other.rc == -EAGAIN);
	CU_ASSERT(s->process == NULL && member(g_legs[3])->write_only_pending);

	/* The add of a member starts its rebuild whatever is under way: refused, it would leave a
	 * member that nothing rebuilds. */
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg3'}") == 0);
	CU_ASSERT(rpc(rpc_bdev_raid_add_base_bdev, "{'raid_bdev':'s','base_bdev':'leg3'}") == 0);
	settle_for(100 * 1000);
	CU_ASSERT(member(g_legs[3]) != NULL && member(g_legs[3])->is_configured &&
		  raid_bdev_base_bdev_is_readable(member(g_legs[3])));
	g_legs[0]->hold = false;
	leg_release(g_legs[0]);
	settle_for(100 * 1000);
	CU_ASSERT(serves(g_legs[1]));

	g_num_legs = 2;
	check_raid();
	g_num_legs = 4;
	CU_ASSERT(rpc(rpc_bdev_raid_delete, "{'name':'s'}") == 0);
	raid_close();
	legs_teardown();
}

/* A raid without a superblock is what the saved configuration makes of it. */
static void
test_saved_config(void)
{
	static struct spdk_jsonrpc_request saved;
	static const char method[] = "{\"method\":\"bdev_raid_create\",\"params\":";
	struct spdk_json_write_ctx *w;

	bench_open(2);
	CU_ASSERT(rpc(rpc_bdev_raid_create,
		      "{'name':'r','raid_level':'raid1','uuid':'" RAID_UUID "',"
		      "'incarnation':'ut','base_bdevs':['leg0','leg1']}") == 0);
	g_raid = raid_bdev_find_by_name("r");
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_ONLINE);
	w = spdk_jsonrpc_begin_result(&saved);
	g_raid->bdev.fn_table->write_config_json(&g_raid->bdev, w);
	spdk_jsonrpc_end_result(&saved, w);
	CU_ASSERT(raid_delete() == 0);

	SPDK_CU_ASSERT_FATAL(strncmp(saved.text, method, sizeof(method) - 1) == 0);
	saved.text[saved.len - 1] = '\0';
	CU_ASSERT(rpc(rpc_bdev_raid_create, "%s", saved.text + sizeof(method) - 1) == 0);
	g_raid = raid_bdev_find_by_name("r");
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_ONLINE);
	CU_ASSERT(g_raid->num_base_bdevs == 2 && member(g_legs[1]) != NULL);
	CU_ASSERT(rpc(rpc_bdev_raid_get_bdevs, "{'category':'online'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'uuid':'" RAID_UUID "'"));
	CU_ASSERT(rpc_told(&g_rpc, "'incarnation':'ut'"));
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

/* A copy is restamped for the volume it was made of, and for no other. */
static void
test_restamp_for_another_volume(void)
{
	static uint8_t before[RAID_BDEV_MIN_DATA_OFFSET_SIZE];

	setup();
	CU_ASSERT(rpc(rpc_bdev_raid_remove_base_bdev, "{'name':'leg1'}") == 0);
	memcpy(before, g_legs[1]->data, sizeof(before));
	CU_ASSERT(rpc(rpc_bdev_raid_restamp_copied_member, "{'base_bdev':'leg1','member_uuid':'"
		      RAID_UUID "','source_uuid':'" RAID_UUID "','lineage':'" RAID_UUID "'}") ==
		  -EEXIST);
	CU_ASSERT(memcmp(before, g_legs[1]->data, sizeof(before)) == 0);
	CU_ASSERT(leg_is_free(g_legs[1]));
	teardown();
}

/* ── Heat ──────────────────────────────────────────────────────────── */

/* Regions of 1 MiB, that is 256 blocks: the raid of the bench has one. */
static void
test_heat(void)
{
	void *heat;

	setup();
	CU_ASSERT(rpc(rpc_vbdev_nexus_disable_heat, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_said(&g_rpc, "true"));
	/* 0: the default of 64 MiB, more than the raid */
	CU_ASSERT(rpc(rpc_vbdev_nexus_enable_heat, "{'name':'r','region_mib':0}") == 0);
	CU_ASSERT(rpc_said(&g_rpc, "true"));
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r','max_regions':0}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "{'region_blocks':16384,'num_regions':1,"));
	CU_ASSERT(rpc_told(&g_rpc, "'regions':[],'next_cursor':0}"));

	/* asked for again, it goes on counting */
	CU_ASSERT(host_write(0, 1, 0x22) == 0);
	CU_ASSERT(rpc(rpc_vbdev_nexus_enable_heat, "{'name':'r','region_mib':1}") == 0);
	CU_ASSERT(ut_host_read(&g_host, 0, 1) == 0 && ut_host_read(&g_host, 39, 1) == 0);
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "{'region':0,'reads':2,'writes':1,"));

	/* the array goes once no thread can be in it, and the answer after it */
	rpc_start(&g_rpc, rpc_vbdev_nexus_disable_heat, "{'name':'r'}");
	CU_ASSERT(g_rpc.answers == 0 && g_raid->tier_heat == NULL);
	settle();
	CU_ASSERT(g_rpc.answers == 1 && rpc_said(&g_rpc, "true"));
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r'}") == -ENODEV);
	CU_ASSERT(rpc(rpc_vbdev_nexus_disable_heat, "{'name':'none'}") == 0);
	CU_ASSERT(rpc_said(&g_rpc, "true"));

	/* The regions themselves, over a raid of many: those that saw nothing are left out, and
	 * what does not fit in an answer is where the cursor says. */
	heat = raid_tier_heat_create(1000, 100);
	SPDK_CU_ASSERT_FATAL(heat != NULL);
	raid_tier_heat_record(heat, 0, true);
	raid_tier_heat_record(heat, 63, false);
	raid_tier_heat_record(heat, 64, false);
	raid_tier_heat_record(heat, 999, true);
	/* past the end, after a resize */
	raid_tier_heat_record(heat, 1024, true);
	raid_tier_heat_record(NULL, 0, true);
	g_raid->tier_heat = heat;
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r','max_regions':2}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "{'region_blocks':64,'num_regions':16,"));
	CU_ASSERT(rpc_told(&g_rpc, "[{'region':0,'reads':1,'writes':1,"));
	CU_ASSERT(rpc_told(&g_rpc, "{'region':1,'reads':1,'writes':0,"));
	CU_ASSERT(rpc_told(&g_rpc, "}],'next_cursor':15}"));
	CU_ASSERT(rpc(rpc_vbdev_nexus_get_heat, "{'name':'r','start_region':15}") == 0);
	CU_ASSERT(rpc_told(&g_rpc, "'regions':[{'region':15,'reads':0,'writes':1,"));
	CU_ASSERT(rpc_told(&g_rpc, "}],'next_cursor':0}"));
	/* the raid is deleted with it */
	teardown();
}

/* A raid that waits for a member has no size yet. */
static void
test_heat_of_a_raid_that_is_not_there_yet(void)
{
	bench_open(3);
	CU_ASSERT(rpc(rpc_bdev_raid_create, "{'name':'r','raid_level':'raid1','superblock':true,"
		      "'incarnation':'ut','base_bdevs':['leg0','leg9']}") == 0);
	g_raid = raid_bdev_find_by_name("r");
	SPDK_CU_ASSERT_FATAL(g_raid != NULL && g_raid->state == SPDK_BDEV_RAID_STATE_CONFIGURING);
	g_raid->bdev.blocklen = 0;
	CU_ASSERT(rpc(rpc_vbdev_nexus_enable_heat, "{'name':'r'}") == -EINVAL);
	CU_ASSERT(rpc_told(&g_rpc, "not ready"));
	CU_ASSERT(g_raid->tier_heat == NULL);

	/* and no channel to wait for */
	g_raid->tier_heat = raid_tier_heat_create(16, 1);
	CU_ASSERT(rpc(rpc_vbdev_nexus_disable_heat, "{'name':'r'}") == 0);
	CU_ASSERT(rpc_said(&g_rpc, "true"));
	CU_ASSERT(g_raid->tier_heat == NULL);
	CU_ASSERT(raid_tier_heat_create(16, 0) == NULL);
	CU_ASSERT(raid_delete() == 0);
	legs_teardown();
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("raid_rpc", NULL, NULL);
	CU_ADD_TEST(suite, test_requests_that_do_not_decode);
	CU_ADD_TEST(suite, test_requests_for_another_raid);
	CU_ADD_TEST(suite, test_requests_that_make_no_sense);
	CU_ADD_TEST(suite, test_seeds_that_make_no_sense);
	CU_ADD_TEST(suite, test_requests_a_raid5f_refuses);
	CU_ADD_TEST(suite, test_requests_a_concat_refuses);
	CU_ADD_TEST(suite, test_envelopes);
	CU_ADD_TEST(suite, test_the_states_of_a_member);
	CU_ADD_TEST(suite, test_read_preference);
	CU_ADD_TEST(suite, test_rebuild_outcomes);
	CU_ADD_TEST(suite, test_two_raids);
	CU_ADD_TEST(suite, test_saved_config);
	CU_ADD_TEST(suite, test_restamp_for_another_volume);
	CU_ADD_TEST(suite, test_heat);
	CU_ADD_TEST(suite, test_heat_of_a_raid_that_is_not_there_yet);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
