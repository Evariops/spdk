/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The life of a composite through its RPCs, each request with every allocation, submission and
 * disk I/O of the module failed in its turn. One request, one answer: none, and the control plane
 * waits for ever; two, and the second is read from freed memory. A request that was refused
 * succeeds when it is made again. What each parameter may be is for test/stack, on a target. */

#include "spdk/stdinc.h"
#include "spdk/jsonrpc.h"
#include "spdk/rpc.h"

/* The shim of tier_faults hands over what a dump writes: it is not read here. */
static int __attribute__((format(printf, 2, 3)))
ut_json_record(const char *name, const char *fmt, ...)
{
	return 0;
}

/* The composites, disks and hosts of the module's own suite */
int upstream_main(int argc, char **argv);
#define main upstream_main
#include "bdev/tier/ut/vbdev_tier_ut.c"
#undef main

/* ── A request and its answer ──────────────────────────────────────── */

struct spdk_jsonrpc_request {
	uint32_t	answers;
	int		rc;	/* 0: a result; else the error's code */
	char		text[8192];
	size_t		len;
};

DEFINE_STUB_V(spdk_rpc_register_method, (const char *method, spdk_rpc_method_handler func,
		uint32_t state_mask));
DEFINE_STUB(spdk_rpc_get_method_state_mask, int, (const char *method, uint32_t *state_mask), 0);
DEFINE_STUB_V(spdk_jsonrpc_request_audit, (struct spdk_jsonrpc_request *request,
		const char *method, const char *detail));

static int
answer_write(void *ctx, const void *data, size_t size)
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
	return spdk_json_write_begin(answer_write, r, 0);
}

void
spdk_jsonrpc_end_result(struct spdk_jsonrpc_request *r, struct spdk_json_write_ctx *w)
{
	CU_ASSERT(spdk_json_write_end(w) == 0);
	r->answers++;
	r->rc = 0;
}

void
spdk_jsonrpc_send_bool_response(struct spdk_jsonrpc_request *r, bool value)
{
	CU_ASSERT(value);
	r->answers++;
	r->rc = 0;
}

void
spdk_jsonrpc_send_error_response(struct spdk_jsonrpc_request *r, int error_code, const char *msg)
{
	CU_ASSERT(error_code != 0);
	r->answers++;
	r->rc = error_code;
}

void
spdk_jsonrpc_send_error_response_fmt(struct spdk_jsonrpc_request *r, int error_code,
				     const char *fmt, ...)
{
	spdk_jsonrpc_send_error_response(r, error_code, fmt);
}

#include "bdev/tier/vbdev_tier_rpc.c"

#include "../ut_faults.h"
#include "../ut_faults_end.h"
#include "../ut_faulty_disk.h"

static struct spdk_jsonrpc_request g_rpc;

static void
ask_only(spdk_rpc_method_handler handler, const char *params)
{
	static struct spdk_json_val values[128];
	static char json[1024];
	size_t len = strlen(params);

	/* decoded in place: the handler reads its strings there */
	SPDK_CU_ASSERT_FATAL(len < sizeof(json));
	memcpy(json, params, len + 1);
	SPDK_CU_ASSERT_FATAL(spdk_json_parse(json, len, values, SPDK_COUNTOF(values), NULL,
					     SPDK_JSON_PARSE_FLAG_DECODE_IN_PLACE) > 0);
	memset(&g_rpc, 0, sizeof(g_rpc));
	handler(&g_rpc, values);
}

static int
ask(spdk_rpc_method_handler handler, const char *params)
{
	ask_only(handler, params);
	poll_threads();
	CU_ASSERT(g_rpc.answers == 1);
	return g_rpc.rc;
}

/* ── The life of a composite ───────────────────────────────────────── */

#define BAND(i)	"{\"name\":\"tc\",\"base_bdev_name\":\"d" #i "\",\"tier\":1,\"wwn\":\"w" #i "\"}"

/* The metadata of band 1 misses a write. */
static void
lose_a_mirror(void)
{
	ut_host_open(&g_host, "tc", true);
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, '1') == 0);
	CU_ASSERT(band_state(1) == TIER_BAND_DEGRADED);
	ut_host_close(&g_host);
	memset(&g_host, 0, sizeof(g_host));
}

static bool
is_created(void)
{
	return tc() != NULL;
}

static bool
has_a_band(void)
{
	return vbdev_tier_band_by_id(tc(), 0) != NULL;
}

static bool
is_registered(void)
{
	return spdk_bdev_get_by_name("tc") != NULL;
}

/* The answer is what lies on the disk. A registration is done with two copies out of three: this
 * disk may be the one without. */
static bool
is_read(void)
{
	if (disk_sb(0) == NULL) {
		return strcmp(g_rpc.text, "{\"valid\":false}") == 0;
	}
	return strstr(g_rpc.text, "\"valid\":true,\"composite_name\":\"tc\"") != NULL &&
	       strstr(g_rpc.text, "\"this_band_id\":0,") != NULL;
}

static bool
is_mirrored(void)
{
	return band_state(1) == TIER_BAND_ACTIVE && ut_holds(g_d[1], SB, 1, '1');
}

static bool
is_retired(void)
{
	return band_state(2) == TIER_BAND_RETIRED &&
	       sb_band(best_sb(0x3), 2)->state == TIER_BAND_RETIRED;
}

static bool
is_deleted(void)
{
	return tc() == NULL && !is_registered();
}

static const struct {
	void			(*before)(void);
	spdk_rpc_method_handler	handler;
	const char		*params;
	/* what the answer "done" promises */
	bool			(*done)(void);
} g_life[] = {
	{
		NULL, rpc_bdev_tier_create,
		"{\"name\":\"tc\",\"md_num_blocks\":32,\"cluster_blocks\":16}", is_created
	},
	{ NULL, rpc_bdev_tier_add_band, BAND(0), has_a_band },
	{ NULL, rpc_bdev_tier_add_band, BAND(1), has_a_band },
	{ NULL, rpc_bdev_tier_add_band, BAND(2), has_a_band },
	{ NULL, rpc_bdev_tier_register, "{\"name\":\"tc\"}", is_registered },
	{ NULL, rpc_bdev_tier_read_sb, "{\"name\":\"d0\"}", is_read },
	{ lose_a_mirror, rpc_bdev_tier_resync_md, "{\"name\":\"tc\",\"band_id\":1}", is_mirrored },
	{ NULL, rpc_bdev_tier_retire_band, "{\"name\":\"tc\",\"band_id\":2}", is_retired },
	{ NULL, rpc_bdev_tier_delete, "{\"name\":\"tc\"}", is_deleted },
};

/* The request of g_life that meets the faults */
static size_t g_faulted;

static void
run_life(void)
{
	size_t i;
	int d, rc;

	tier_disks();
	for (d = 0; d < NUM_DISKS; d++) {
		ut_disk_faulty(g_d[d]);
	}
	for (i = 0; i < SPDK_COUNTOF(g_life); i++) {
		if (g_life[i].before != NULL) {
			g_life[i].before();
		}
		if (i == g_faulted) {
			ut_faults_on();
			rc = ask(g_life[i].handler, g_life[i].params);
			ut_faults_off();
			CU_ASSERT(rc == 0 || ut_fault_fired());
			if (rc == 0) {
				CU_ASSERT(g_life[i].done());
				continue;
			}
		}
		CU_ASSERT(ask(g_life[i].handler, g_life[i].params) == 0);
		CU_ASSERT(g_life[i].done());
	}
	/* nobody keeps a disk open */
	for (d = 0; d < NUM_DISKS; d++) {
		CU_ASSERT(TAILQ_EMPTY(&g_d[d]->bdev.internal.open_descs));
	}
	tier_teardown();
}

static void
test_one_request_one_answer(void)
{
	for (g_faulted = 0; g_faulted < SPDK_COUNTOF(g_life); g_faulted++) {
		/* the deletion needs nothing that could be refused */
		CU_ASSERT((ut_each_fault(run_life) > 0) ==
			  (g_life[g_faulted].handler != rpc_bdev_tier_delete));
	}
}

/* A disk without a superblock is told from one that could not be read; and one that is pulled
 * while it is read is let go of. */
static void
test_read_sb_of_other_disks(void)
{
	tier_disks();
	CU_ASSERT(ask(rpc_bdev_tier_read_sb, "{\"name\":\"d3\"}") == 0);
	CU_ASSERT_STRING_EQUAL(g_rpc.text, "{\"valid\":false}");
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_READ] = true;
	CU_ASSERT(ask(rpc_bdev_tier_read_sb, "{\"name\":\"d3\"}") == -EIO);
	g_d[3]->fail[SPDK_BDEV_IO_TYPE_READ] = false;

	g_d[3]->hold = true;
	ask_only(rpc_bdev_tier_read_sb, "{\"name\":\"d3\"}");
	poll_threads();
	spdk_bdev_unregister(&g_d[3]->bdev, NULL, NULL);
	poll_threads();
	CU_ASSERT(g_rpc.answers == 0 && g_d[3]->held == 1);
	g_d[3]->hold = false;
	ut_disk_release(g_d[3], 0);
	poll_threads();
	CU_ASSERT(g_rpc.answers == 1);
	CU_ASSERT(spdk_bdev_get_by_name("d3") == NULL && g_d[3]->channels == 0);
	spdk_io_device_unregister(g_d[3], NULL);
	poll_threads();
	ut_disk_plug(g_d[3]);
	tier_teardown();
}

static void
test_no_site_missed(void)
{
	static const char *const files[] = { "tier/vbdev_tier_rpc.c", NULL };
	struct ut_fault_site **i, *s;

	/* those of the other files are for tier_faults to count */
	g_ut_faults.files = files;
	UT_FAULT_FOREACH_SITE(i, s) {
		s->in_scope = 0;
	}
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	static const char *const files[] = {
		"tier/vbdev_tier.c", "tier/vbdev_tier_sb.c", "tier/vbdev_tier_rpc.c",
		"ut_faulty_disk.h", NULL
	};
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = files;
	CU_initialize_registry();
	suite = CU_add_suite("tier_rpc", NULL, NULL);
	CU_ADD_TEST(suite, test_one_request_one_answer);
	CU_ADD_TEST(suite, test_read_sb_of_other_disks);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();

	return failures;
}
