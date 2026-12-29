/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The bench of the raid suites: the whole raid module, its RPC handlers included, over the bdev
 * layer and the JSON code of the tree. Only the disks, the transport of the RPCs, the accel
 * framework and the cbt module are fake.
 *
 * The production files are included with every call that can run out of memory a fault point
 * (../ut_faults.h). This module also takes channels, quiesces a bdev and locks ranges of it:
 * these are fault points here too, once as a refusal and once as an answer. */

#ifndef UT_RAID_H
#define UT_RAID_H

#include "bdev/ut/ut_ramdisk.h"
#include "spdk/jsonrpc.h"
#include "spdk/rpc.h"
#include "spdk/xor.h"

#include "bdev/cbt/vbdev_cbt_query.h"

/* its functions, for the bench: the calls that fail are those of the module, below */
#include "../ut_faults.h"
#include "../ut_faults_end.h"

/* ── The process threads ───────────────────────────────────────────── */

/* A rebuild runs on a thread that it creates, which the bench of the disks does not know. */
#define UT_MAX_RAID_THREADS	4

static struct spdk_thread *g_raid_threads[UT_MAX_RAID_THREADS];

static struct spdk_thread *
ut_raid_thread_created(struct spdk_thread *thread)
{
	int i;

	for (i = 0; thread != NULL && i < UT_MAX_RAID_THREADS; i++) {
		if (g_raid_threads[i] == NULL) {
			g_raid_threads[i] = thread;
			return thread;
		}
	}
	SPDK_CU_ASSERT_FATAL(thread == NULL);
	return NULL;
}

static bool
ut_raid_poll_process_threads(void)
{
	bool busy = false;
	int i;

	for (i = 0; i < UT_MAX_RAID_THREADS; i++) {
		if (g_raid_threads[i] == NULL) {
			continue;
		}
		busy |= spdk_thread_poll(g_raid_threads[i], 0, spdk_get_ticks()) > 0;
		if (spdk_thread_is_exited(g_raid_threads[i])) {
			spdk_thread_destroy(g_raid_threads[i]);
			g_raid_threads[i] = NULL;
			busy = true;
		}
	}
	return busy;
}

/* Runs all there is to run, on every thread, until only time or a disk can bring more. What
 * waits for a bdev_io tries again at each round: with every submission refused that is for
 * ever, so the memory comes back after so many rounds. */
#define UT_ROUNDS_WITHOUT_MEMORY	100

/* Calls meanwhile() between the rounds: what a test does there comes in the middle. */
static void
settle_with(void (*meanwhile)(void))
{
	uint32_t round = 0;
	bool busy;
	int i;

	do {
		busy = ut_raid_poll_process_threads();
		for (i = 0; i < UT_NUM_THREADS; i++) {
			busy |= poll_thread_times(i, 1);
		}
		if (meanwhile != NULL) {
			meanwhile();
		}
		if (++round == UT_ROUNDS_WITHOUT_MEMORY) {
			ut_faults_off();
		}
	} while (busy);
}

static void
settle(void)
{
	settle_with(NULL);
}

/* The same with time going by: a poller of the module may have to run. */
static void
settle_for(uint64_t us)
{
	uint64_t step = 10 * 1000;

	for (settle(); us > 0; us -= spdk_min(us, step)) {
		spdk_delay_us(spdk_min(us, step));
		settle();
	}
}

/* ── What is not of the raid module ────────────────────────────────── */

struct ut_xor {
	spdk_accel_completion_cb	cb_fn;
	void				*cb_arg;
};

static void
ut_xor_done(void *ctx)
{
	struct ut_xor *xor = ctx;

	xor->cb_fn(xor->cb_arg, 0);
	free(xor);
}

int
spdk_accel_submit_xor(struct spdk_io_channel *ch, void *dst, void **sources, uint32_t nsrcs,
		      uint64_t nbytes, spdk_accel_completion_cb cb_fn, void *cb_arg)
{
	struct ut_xor *xor = malloc(sizeof(*xor));

	SPDK_CU_ASSERT_FATAL(xor != NULL);
	xor->cb_fn = cb_fn;
	xor->cb_arg = cb_arg;
	SPDK_CU_ASSERT_FATAL(spdk_xor_gen(dst, sources, nsrcs, nbytes) == 0);
	return spdk_thread_send_msg(spdk_get_thread(), ut_xor_done, xor);
}

/* The cbt bdev over the raid: what it is asked, and what it is to answer. */
static struct {
	/* the member of the last epoch opened of the module's own accord, and how many */
	char			opened_for[SPDK_UUID_STRING_LEN];
	uint32_t		opened;
	int			open_rc;
	/* the last epoch of any bdev, when there is one */
	struct vbdev_cbt_epoch_facts latest;
	bool			has_latest;
	uint64_t		freeze_seq;
	/* the epoch asked for by name */
	int			covers_rc;
	int			ranges_rc;
	struct vbdev_cbt_range	ranges[8];
	uint32_t		num_ranges;
	/* the blocks marked before the last epoch opened of the module's own accord, and since */
	struct vbdev_cbt_range	owed[8], marked[8];
	uint32_t		num_owed, num_marked;
} g_cbt;

int
vbdev_cbt_query_latest_epoch(const char *bdev_name, struct vbdev_cbt_epoch_facts *out)
{
	if (!g_cbt.has_latest) {
		return -ENOENT;
	}
	*out = g_cbt.latest;
	return 0;
}

int
vbdev_cbt_auto_epoch_open(const char *base_bdev_name, const char *member_id)
{
	g_cbt.opened++;
	memcpy(g_cbt.owed, g_cbt.marked, sizeof(g_cbt.owed));
	g_cbt.num_owed = g_cbt.num_marked;
	g_cbt.num_marked = 0;
	snprintf(g_cbt.opened_for, sizeof(g_cbt.opened_for), "%s", member_id);
	return g_cbt.open_rc;
}

int
vbdev_cbt_mark_dirty(const char *base_bdev_name, uint64_t offset_blocks, uint64_t num_blocks)
{
	SPDK_CU_ASSERT_FATAL(g_cbt.num_marked < SPDK_COUNTOF(g_cbt.marked));
	g_cbt.marked[g_cbt.num_marked].offset_blocks = offset_blocks;
	g_cbt.marked[g_cbt.num_marked++].num_blocks = num_blocks;
	return 0;
}

uint64_t
vbdev_cbt_freeze_seq(void)
{
	return g_cbt.freeze_seq;
}

int
vbdev_cbt_epoch_covers_member(const char *bdev_name, const char *epoch_id,
			      const char *base_bdev_name, const char *member_id,
			      uint64_t attached_seq)
{
	return g_cbt.covers_rc;
}

int
vbdev_cbt_query_epoch_ranges(const char *bdev_name, const char *epoch_id, uint32_t max,
			     struct vbdev_cbt_range **out, uint32_t *count)
{
	if (g_cbt.ranges_rc != 0) {
		return g_cbt.ranges_rc;
	}
	*out = calloc(SPDK_COUNTOF(g_cbt.ranges), sizeof(**out));
	SPDK_CU_ASSERT_FATAL(*out != NULL);
	memcpy(*out, g_cbt.ranges, sizeof(g_cbt.ranges));
	*count = g_cbt.num_ranges;
	return 0;
}

/* ── The RPCs ──────────────────────────────────────────────────────── */

/* A request, and its answer. */
struct spdk_jsonrpc_request {
	/* One answer each, or the client waits for ever, or reads another's. */
	uint32_t	answers;
	int		rc;		/* 0: a result; else the error's code */
	char		text[64 * 1024];/* the result as JSON, or the error's message */
	size_t		len;
};

DEFINE_STUB_V(spdk_rpc_register_method, (const char *method, spdk_rpc_method_handler func,
		uint32_t state_mask));
DEFINE_STUB_V(spdk_jsonrpc_request_audit, (struct spdk_jsonrpc_request *request,
		const char *method, const char *detail));

static int
ut_rpc_text(void *ctx, const void *data, size_t size)
{
	struct spdk_jsonrpc_request *r = ctx;

	SPDK_CU_ASSERT_FATAL(r->len + size < sizeof(r->text));
	memcpy(r->text + r->len, data, size);
	r->len += size;
	r->text[r->len] = '\0';
	return 0;
}

struct spdk_json_write_ctx *
spdk_jsonrpc_begin_result(struct spdk_jsonrpc_request *r)
{
	return spdk_json_write_begin(ut_rpc_text, r, 0);
}

void
spdk_jsonrpc_end_result(struct spdk_jsonrpc_request *r, struct spdk_json_write_ctx *w)
{
	/* 0: a whole document, and every value of it was accepted */
	CU_ASSERT(spdk_json_write_end(w) == 0);
	r->answers++;
	r->rc = 0;
}

void
spdk_jsonrpc_send_bool_response(struct spdk_jsonrpc_request *r, bool value)
{
	struct spdk_json_write_ctx *w = spdk_jsonrpc_begin_result(r);

	spdk_json_write_bool(w, value);
	spdk_jsonrpc_end_result(r, w);
}

void
spdk_jsonrpc_send_error_response(struct spdk_jsonrpc_request *r, int error_code, const char *msg)
{
	CU_ASSERT(error_code != 0);
	r->answers++;
	r->rc = error_code;
	r->len = snprintf(r->text, sizeof(r->text), "%s", msg);
}

void
spdk_jsonrpc_send_error_response_fmt(struct spdk_jsonrpc_request *r, int error_code,
				     const char *fmt, ...)
{
	va_list args;

	CU_ASSERT(error_code != 0);
	r->answers++;
	r->rc = error_code;
	va_start(args, fmt);
	r->len = vsnprintf(r->text, sizeof(r->text), fmt, args);
	va_end(args);
}

/* Sends a request whose parameters are JSON with ' for ". The caller lets it run. */
static void __attribute__((format(printf, 3, 4)))
rpc_start(struct spdk_jsonrpc_request *r, spdk_rpc_method_handler handler, const char *fmt, ...)
{
	static char json[32 * 1024];
	static struct spdk_json_val values[4096];
	va_list args;
	char *c;
	int n;

	memset(r, 0, offsetof(struct spdk_jsonrpc_request, text) + 1);
	r->len = 0;
	va_start(args, fmt);
	n = vsnprintf(json, sizeof(json), fmt, args);
	va_end(args);
	SPDK_CU_ASSERT_FATAL(n < (int)sizeof(json));
	for (c = json; *c != '\0'; c++) {
		*c = *c == '\'' ? '"' : *c;
	}
	if (n > 0) {
		SPDK_CU_ASSERT_FATAL(spdk_json_parse(json, n, values, SPDK_COUNTOF(values), NULL,
						     SPDK_JSON_PARSE_FLAG_DECODE_IN_PLACE) > 0);
	}
	handler(r, n > 0 ? values : NULL);
}

static struct spdk_jsonrpc_request g_rpc;

/* Sends g_rpc, runs what it starts, and returns what it was answered. */
#define rpc(handler, ...) __extension__({			\
	rpc_start(&g_rpc, handler, __VA_ARGS__);		\
	settle();						\
	CU_ASSERT(g_rpc.answers == 1);				\
	g_rpc.rc; })

/* The answer of a request is this JSON, with ' for ". */
static inline bool
rpc_said(const struct spdk_jsonrpc_request *r, const char *want)
{
	size_t i;

	for (i = 0; r->text[i] != '\0' && want[i] != '\0'; i++) {
		if (r->text[i] != (want[i] == '\'' ? '"' : want[i])) {
			break;
		}
	}
	if (r->text[i] == '\0' && want[i] == '\0') {
		return true;
	}
	printf("\n  answered %s\n  and not  %s\n", r->text, want);
	return false;
}

/* The answer holds this piece, with ' for " in a result, as it is in an error. */
static inline bool
rpc_told(const struct spdk_jsonrpc_request *r, const char *piece)
{
	char want[256], *c;

	snprintf(want, sizeof(want), "%s", piece);
	for (c = want; r->rc == 0 && *c != '\0'; c++) {
		*c = *c == '\'' ? '"' : *c;
	}
	if (strstr(r->text, want) != NULL) {
		return true;
	}
	printf("\n  answered %s\n  without  %s\n", r->text, want);
	return false;
}

/* ── The module ────────────────────────────────────────────────────── */

#include "../ut_faults.h"
#include "../ut_faulty_disk.h"

/* An answer of the bdev layer that says that it had no memory. */
struct ut_refusal {
	spdk_bdev_quiesce_cb		quiesced;
	spdk_bdev_lba_range_cb		locked;
	void				*cb_arg;
};

static void
ut_refuse(void *ctx)
{
	struct ut_refusal *refusal = ctx;

	if (refusal->quiesced != NULL) {
		refusal->quiesced(refusal->cb_arg, -ENOMEM);
	} else {
		refusal->locked(NULL, refusal->cb_arg, -ENOMEM);
	}
	(free)(refusal);
}

static int
ut_refuse_later(spdk_bdev_quiesce_cb quiesced, spdk_bdev_lba_range_cb locked, void *cb_arg)
{
	struct ut_refusal *refusal = (malloc)(sizeof(*refusal));

	SPDK_CU_ASSERT_FATAL(refusal != NULL);
	refusal->quiesced = quiesced;
	refusal->locked = locked;
	refusal->cb_arg = cb_arg;
	return spdk_thread_send_msg(spdk_get_thread(), ut_refuse, refusal);
}

/* No memory for a quiesce of the raid, wherever it is asked for, and how often it was */
static bool g_ut_no_quiesce;
static uint32_t g_ut_quiesces_refused;

#define spdk_bdev_quiesce(bdev, module, cb_fn, cb_arg)					\
	((g_ut_no_quiesce && ++g_ut_quiesces_refused > 0) ||				\
	 UT_FAULT("spdk_bdev_quiesce") ? -ENOMEM :					\
	 UT_FAULT("answer of spdk_bdev_quiesce") ? ut_refuse_later(cb_fn, NULL, cb_arg) :	\
	 spdk_bdev_quiesce(bdev, module, cb_fn, cb_arg))
#define spdk_bdev_quiesce_range(bdev, module, offset, length, cb_fn, cb_arg)		\
	(UT_FAULT("spdk_bdev_quiesce_range") ? -ENOMEM :				\
	 UT_FAULT("answer of spdk_bdev_quiesce_range") ? ut_refuse_later(cb_fn, NULL, cb_arg) :	\
	 spdk_bdev_quiesce_range(bdev, module, offset, length, cb_fn, cb_arg))
#define spdk_bdev_lock_lba_range(desc, ch, offset, length, cb_fn, cb_arg)		\
	(UT_FAULT("spdk_bdev_lock_lba_range") ? -ENOMEM :				\
	 UT_FAULT("answer of spdk_bdev_lock_lba_range") ?				\
	 ut_refuse_later(NULL, cb_fn, cb_arg) :						\
	 spdk_bdev_lock_lba_range(desc, ch, offset, length, cb_fn, cb_arg))
#define spdk_get_io_channel(io_device) \
	(UT_FAULT("spdk_get_io_channel") ? NULL : spdk_get_io_channel(io_device))
#define spdk_thread_create(...) \
	ut_raid_thread_created(UT_FAULT("spdk_thread_create") ? NULL : \
			       spdk_thread_create(__VA_ARGS__))

/* The I/Os of a member go through inline functions of the module: a site for each line that calls
 * them, or the lines the series wrote would hide behind those of upstream.
 * The writes of the levels are upstream's. The one that comes at this rank is refused, 1 for the
 * next, 0 for none. */
static uint32_t g_ut_level_write_refused;

#include "bdev/raid/bdev_raid.h"

/* What a leg keeps for the superblock: 1 MiB in the module, which each flush of a disk of the bench
 * would copy, some thousands of times. */
#undef RAID_BDEV_MIN_DATA_OFFSET_SIZE
#define RAID_BDEV_MIN_DATA_OFFSET_SIZE	(64 * 1024)
/* of the write-intent map: more than one for the few blocks of a bench */
#undef RAID_WIB_REGION_SIZE
#define RAID_WIB_REGION_SIZE	(8 * UT_BLOCKLEN)
/* what a verify, a resync or a repair locks at once, for a suite that wants it below a region, as it
 * is in the module; 0 for that of the module: more than the whole raid of a bench */
static uint64_t g_ut_chunk_blocks;
static inline uint64_t
ut_locked_chunk_blocks(const struct raid_bdev *raid_bdev)
{
	return g_ut_chunk_blocks != 0 ? g_ut_chunk_blocks : raid_bdev_locked_chunk_blocks(raid_bdev);
}
#define raid_bdev_locked_chunk_blocks	ut_locked_chunk_blocks

#define raid_bdev_readv_blocks_ext(...) \
	UT_FAULT_SUBMIT("raid_bdev_readv_blocks_ext", raid_bdev_readv_blocks_ext(__VA_ARGS__))
#define raid_bdev_writev_blocks_ext(...) \
	UT_FAULT_SUBMIT("raid_bdev_writev_blocks_ext", raid_bdev_writev_blocks_ext(__VA_ARGS__))
#define raid_bdev_flush_blocks(...) \
	UT_FAULT_SUBMIT("raid_bdev_flush_blocks", raid_bdev_flush_blocks(__VA_ARGS__))

#include "bdev/raid/bdev_raid_sb.c"
#define raid_bdev_load_base_bdev_superblock(...) \
	(UT_FAULT("raid_bdev_load_base_bdev_superblock") ? -ENOMEM : \
	 raid_bdev_load_base_bdev_superblock(__VA_ARGS__))
#include "bdev/raid/bdev_raid.c"
#include "bdev/raid/bdev_raid_outcomes.c"
#include "bdev/raid/bdev_raid_envelopes.c"
#include "bdev/raid/bdev_raid_heat.c"
#include "bdev/raid/bdev_raid_verify_ranges.c"
#include "bdev/raid/bdev_raid_wib.c"
#include "bdev/raid/bdev_raid_repair.c"
#include "bdev/raid/bdev_raid_rpc.c"
#undef raid_bdev_writev_blocks_ext
#define raid_bdev_writev_blocks_ext(...)						\
	(g_ut_level_write_refused > 0 && --g_ut_level_write_refused == 0 ?		\
	 ut_fault_submission() : raid_bdev_writev_blocks_ext(__VA_ARGS__))
#include "bdev/raid/raid1.c"
#include "bdev/raid/raid5f.c"
#include "bdev/raid/concat.c"

#undef spdk_bdev_quiesce
#undef spdk_bdev_quiesce_range
#undef spdk_bdev_lock_lba_range
#undef spdk_get_io_channel
#undef spdk_thread_create
#undef raid_bdev_load_base_bdev_superblock
#undef raid_bdev_readv_blocks_ext
#undef raid_bdev_flush_blocks
#include "../ut_faults_end.h"

/* ── A raid of the bench ───────────────────────────────────────────── */

#define UT_MAX_LEGS	4

static struct ut_disk *g_legs[UT_MAX_LEGS];
static uint8_t g_num_legs;
static struct raid_bdev *g_raid;
static struct ut_host g_host;

static void
status_cb(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

/* To call each time a leg is plugged. */
static void
leg_plugged(struct ut_disk *leg)
{
	ut_disk_faulty(leg);
	leg->bdev.required_alignment = spdk_u32log2(UT_BLOCKLEN);
}

/* Ends the I/Os that a leg holds now, each on the thread that sent it: a rebuild has its own.
 * The caller lets go on what comes next. */
static inline uint32_t
leg_release(struct ut_disk *leg)
{
	struct spdk_thread *thread = spdk_get_thread();
	struct ut_disk_io *io;
	uint32_t i, held = leg->held;

	for (i = 0; i < held; i++) {
		TAILQ_FOREACH(io, &g_ut_held, link) {
			if (io->disk == leg) {
				break;
			}
		}
		SPDK_CU_ASSERT_FATAL(io != NULL);
		spdk_set_thread(spdk_bdev_io_get_thread(spdk_bdev_io_from_ctx(io)));
		ut_disk_release(leg, 1);
	}
	spdk_set_thread(thread);
	return held;
}

/* The bdev layer, and disks leg0, leg1... of that many blocks. */
static void
legs_setup(uint8_t num_legs, uint64_t num_blocks)
{
	struct spdk_bdev_opts opts = {};
	struct spdk_iobuf_opts iobuf_opts = {};
	char name[8];
	uint8_t i;

	memset(&g_cbt, 0, sizeof(g_cbt));
	memset(&g_raid_envelopes, 0, sizeof(g_raid_envelopes));
	/* no examine: it would read a disk before its fn_table is ours */
	spdk_bdev_get_opts(&opts, sizeof(opts));
	opts.bdev_auto_examine = false;
	/* small pools: a suite sets the bench up some thousands of times */
	opts.iobuf_small_cache_size = 4;
	opts.iobuf_large_cache_size = 2;
	CU_ASSERT(spdk_bdev_set_opts(&opts) == 0);
	spdk_iobuf_get_opts(&iobuf_opts, sizeof(iobuf_opts));
	iobuf_opts.small_pool_count = 64;
	iobuf_opts.large_pool_count = 16;
	CU_ASSERT(spdk_iobuf_set_opts(&iobuf_opts) == 0);
	ut_setup();
	SPDK_CU_ASSERT_FATAL(num_legs <= UT_MAX_LEGS);
	g_num_legs = num_legs;
	for (i = 0; i < num_legs; i++) {
		snprintf(name, sizeof(name), "leg%u", i);
		g_legs[i] = ut_disk_create(name, num_blocks);
		leg_plugged(g_legs[i]);
	}
}

/* The entries of the registry outlive their raids, for a while. */
static void
outcomes_expire(void)
{
	spdk_delay_us((RAID_REBUILD_OUTCOME_TTL_SEC + 1) * SPDK_SEC_TO_USEC);
	spdk_spin_lock(&g_raid_rebuild_outcomes_lock);
	raid_rebuild_outcomes_purge_expired();
	spdk_spin_unlock(&g_raid_rebuild_outcomes_lock);
	/* one that nothing finished would show an attempt under way for ever */
	CU_ASSERT(TAILQ_EMPTY(&g_raid_rebuild_outcomes));
}

static void
legs_teardown(void)
{
	uint8_t i;

	settle();
	CU_ASSERT(TAILQ_EMPTY(&g_raid_bdev_list));
	for (i = 0; i < g_num_legs; i++) {
		/* or its thread would never exit */
		SPDK_CU_ASSERT_FATAL(g_legs[i]->channels == 0);
		ut_disk_free(g_legs[i]);
	}
	for (i = 0; i < UT_MAX_RAID_THREADS; i++) {
		SPDK_CU_ASSERT_FATAL(g_raid_threads[i] == NULL);
	}
	outcomes_expire();
	ut_teardown();
}

/* The raid "r" of every leg, without a host. */
static inline int
raid_create(enum spdk_bdev_raid_level level, uint32_t strip_kb, bool superblock)
{
	char *names[UT_MAX_LEGS];
	struct spdk_uuid uuid = { .u.raw = "raid" };
	int rc = -EINPROGRESS;
	int create_rc;
	uint8_t i;

	for (i = 0; i < g_num_legs; i++) {
		names[i] = g_legs[i]->name;
	}
	create_rc = raid_bdev_create("r", strip_kb, g_num_legs, names, level, superblock, &uuid,
				     "ut", status_cb, &rc);
	settle();
	g_raid = raid_bdev_find_by_name("r");
	return create_rc != 0 ? create_rc : rc;
}

static void
host_open(void)
{
	ut_host_open(&g_host, "r", true);
}

/* The whole raid holds c. */
static inline void
host_fill(uint8_t c)
{
	uint64_t lba, n, unit = spdk_max(1, g_raid->bdev.write_unit_size);

	for (lba = 0; lba < g_raid->bdev.blockcnt; lba += n) {
		n = spdk_min(256 - 256 % unit, g_raid->bdev.blockcnt - lba);
		CU_ASSERT_FATAL(ut_host_write(&g_host, lba, n, c) == 0);
	}
}

static inline int
raid_delete(void)
{
	int rc = -EINPROGRESS;

	raid_bdev_delete(g_raid, false, status_cb, &rc);
	settle();
	g_raid = raid_bdev_find_by_name("r");
	return rc;
}

#endif /* UT_RAID_H */
