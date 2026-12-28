/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What the series changed in bdev_nvme and no other suite runs: a failover path is added without
 * memory, the keys of a controller with two paths are changed, a transport is written to the
 * saved configuration, the holders of a controller are named. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/bdev/nvme/bdev_nvme.c/bdev_nvme_ut.c"
#undef main

static const char *const g_fails[] = { "module/bdev/nvme/bdev_nvme.c", NULL };

/* ── The JSON written, the authentications asked ───────────────────── */

static char g_json[1024];

static int
ut_json_named_string(struct spdk_json_write_ctx *w, const char *name, const char *val)
{
	size_t len = strlen(g_json);

	snprintf(g_json + len, sizeof(g_json) - len, "%s=%s ", name, val);
	return 0;
}

static struct {
	/* How many, and which one fails: from 1, 0 for none */
	int				sets;
	int				ctrlrs;
	int				qpairs;
	int				fails_set;
	int				fails_ctrlr;
	int				fails_qpair;
	/* The authentication of a controller ends when the test says */
	spdk_nvme_authenticate_cb	cb_fn;
	void				*cb_ctx;
	/* The answer to the caller */
	int				done;
	int				status;
} g_auth;

static int
ut_set_keys(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_ctrlr_key_opts *opts)
{
	CU_ASSERT(opts->dhchap_key == (struct spdk_key *)0x4E1);
	return ++g_auth.sets == g_auth.fails_set ? -EINVAL : 0;
}

static int
ut_ctrlr_authenticate(struct spdk_nvme_ctrlr *ctrlr, spdk_nvme_authenticate_cb cb_fn, void *cb_ctx)
{
	g_auth.ctrlrs++;
	CU_ASSERT(g_auth.cb_fn == NULL);
	g_auth.cb_fn = cb_fn;
	g_auth.cb_ctx = cb_ctx;
	return 0;
}

static int
ut_qpair_authenticate(struct spdk_nvme_qpair *qpair, spdk_nvme_authenticate_cb cb_fn, void *cb_ctx)
{
	if (++g_auth.qpairs == g_auth.fails_qpair) {
		return -EIO;
	}
	cb_fn(cb_ctx, 0);
	return 0;
}

static void
keys_set(void *ctx, int status)
{
	g_auth.done++;
	g_auth.status = status;
}

/* ── The controllers ───────────────────────────────────────────────── */

static const char *g_names[UT_ATTACHED_NAMES_MAX];

static void
pass(void)
{
	spdk_delay_us(1000);
	poll_threads();
}

static void
attached(void *ctx, size_t bdev_count, int rc)
{
	CU_ASSERT(bdev_count == 0);
	SPDK_CU_ASSERT_FATAL(*(int *)ctx == 1);
	*(int *)ctx = rc;
}

/* A controller without a namespace is attached at trid; 1: nobody answered. */
static int
attach(const struct spdk_nvme_transport_id *trid, bool multipath)
{
	struct spdk_nvme_ctrlr_opts drv_opts = { .hostnqn = UT_HOSTNQN };
	struct spdk_bdev_nvme_ctrlr_opts bdev_opts = {};
	struct spdk_nvme_transport_id t = *trid;
	int i, status = 1;

	spdk_bdev_nvme_get_default_ctrlr_opts(&bdev_opts);
	bdev_opts.multipath = multipath;
	SPDK_CU_ASSERT_FATAL(ut_attach_ctrlr(&t, 0, false, multipath) != NULL);
	SPDK_CU_ASSERT_FATAL(spdk_bdev_nvme_create(&t, "nvme0", g_names, UT_ATTACHED_NAMES_MAX,
			     attached, &status, &drv_opts, &bdev_opts) == 0);
	/* from here on: the path is checked and added, the controller that checked it leaves */
	ut_faults_on();
	for (i = 0; i < 20; i++) {
		pass();
	}
	ut_faults_off();
	return status;
}

static void
detach_all(void)
{
	CU_ASSERT(spdk_bdev_nvme_delete("nvme0", &g_any_path, NULL, NULL) == 0);
	ut_complete_async_delete();
	pass();
	CU_ASSERT(nvme_ctrlr_get_by_name("nvme0") == NULL);
	CU_ASSERT(TAILQ_EMPTY(&g_ut_attached_ctrlrs));
	CU_ASSERT(TAILQ_EMPTY(&g_ut_init_ctrlrs));
}

static int
num_attached(void)
{
	struct spdk_nvme_ctrlr *ctrlr;
	int n = 0;

	TAILQ_FOREACH(ctrlr, &g_ut_attached_ctrlrs, tailq) {
		n++;
	}
	return n;
}

static int
num_paths(void)
{
	struct nvme_ctrlr *nvme_ctrlr = nvme_ctrlr_get_by_name("nvme0");
	struct nvme_path_id *path;
	int n = 0;

	SPDK_CU_ASSERT_FATAL(nvme_ctrlr != NULL);
	TAILQ_FOREACH(path, &nvme_ctrlr->trids, link) {
		n++;
	}
	return n;
}

/* ── The tests ─────────────────────────────────────────────────────── */

/* The answer comes, once the controller that only checked the path is gone. */
static void
run_failover_path(void)
{
	struct spdk_nvme_transport_id trid1 = {}, trid2 = {};
	uint64_t at = g_ut_faults.at;
	int rc;

	set_thread(0);
	ut_init_trid(&trid1);
	ut_init_trid2(&trid2);
	g_ut_faults.at = 0;
	CU_ASSERT(attach(&trid1, false) == 0);
	CU_ASSERT(num_paths() == 1);

	g_ut_faults.at = at;
	g_ut_detach_polls = 3;
	rc = attach(&trid2, false);
	CU_ASSERT(rc == 0 || (rc < 0 && ut_fault_fired()));
	CU_ASSERT(g_ut_detach_polls == 0);
	CU_ASSERT(num_attached() == 1);
	CU_ASSERT(num_paths() == (rc == 0 ? 2 : 1));

	if (rc != 0) {
		g_ut_faults.at = 0;
		CU_ASSERT(attach(&trid2, false) == 0);
		CU_ASSERT(num_paths() == 2);
		CU_ASSERT(num_attached() == 1);
		g_ut_faults.fired = true;
		g_ut_faults.at = at;
	}
	detach_all();
}

static void
test_failover_path(void)
{
	CU_ASSERT(ut_each_fault(run_failover_path) > 0);
}

/* The keys change on each path in turn: the controller, then its queue on each thread. The first
 * failure is the answer, and ends it. Nothing keeps a controller afterwards. */
static void
test_set_keys(void)
{
	static const struct {
		const char	*what;
		int		fails_set;
		int		fails_ctrlr;
		int		fails_qpair;
		/* The second path is deleted while the first one authenticates */
		bool		path_leaves;
		int		status;
		int		ctrlrs;
		int		qpairs;
	} cases[] = {
		{ "both paths", 0, 0, 0, false, 0, 2, 4 },
		{ "the second path refuses the keys", 2, 0, 0, false, -EINVAL, 1, 2 },
		{ "the first path does not authenticate", 0, 1, 0, false, -EACCES, 1, 0 },
		{ "a queue of the first path does not", 0, 0, 2, false, -EIO, 1, 2 },
		{ "the second path leaves meanwhile", 0, 0, 0, true, 0, 1, 2 },
	};
	struct spdk_nvme_transport_id trid1 = {}, trid2 = {};
	struct spdk_bdev_nvme_path_id path = {};
	struct spdk_io_channel *ch[2][2] = {};
	struct nvme_bdev_ctrlr *nbdev_ctrlr;
	struct nvme_ctrlr *nvme_ctrlr;
	spdk_nvme_authenticate_cb cb_fn;
	unsigned int failures;
	size_t i;
	int c, t;

	ut_init_trid(&trid1);
	ut_init_trid2(&trid2);
	MOCK_SET(spdk_keyring_get_key, (struct spdk_key *)0x4E1);
	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		failures = CU_get_number_of_failures();
		set_thread(0);
		CU_ASSERT(attach(&trid1, true) == 0 && attach(&trid2, true) == 0);
		nbdev_ctrlr = nvme_bdev_ctrlr_get_by_name("nvme0");
		SPDK_CU_ASSERT_FATAL(nbdev_ctrlr != NULL);
		for (t = 0; t < 2; t++) {
			set_thread(t);
			c = 0;
			TAILQ_FOREACH(nvme_ctrlr, &nbdev_ctrlr->ctrlrs, tailq) {
				ch[t][c] = spdk_get_io_channel(nvme_ctrlr);
				SPDK_CU_ASSERT_FATAL(ch[t][c++] != NULL);
			}
		}
		set_thread(0);
		poll_threads();

		memset(&g_auth, 0, sizeof(g_auth));
		g_auth.fails_set = cases[i].fails_set;
		g_auth.fails_qpair = cases[i].fails_qpair;
		CU_ASSERT(bdev_nvme_set_keys("nvme0", "key", NULL, keys_set, NULL) == 0);
		nvme_ctrlr = TAILQ_FIRST(&nbdev_ctrlr->ctrlrs);
		CU_ASSERT(nvme_ctrlr->ref_by[NVME_CTRLR_REF_KEYS] == 1);
		if (cases[i].path_leaves) {
			for (t = 0; t < 2; t++) {
				set_thread(t);
				spdk_put_io_channel(ch[t][1]);
				ch[t][1] = NULL;
			}
			set_thread(0);
			path.trid = trid2;
			CU_ASSERT(spdk_bdev_nvme_delete("nvme0", &path, NULL, NULL) == 0);
			ut_complete_async_delete();
		}
		while ((cb_fn = g_auth.cb_fn) != NULL) {
			CU_ASSERT(g_auth.done == 0);
			g_auth.cb_fn = NULL;
			cb_fn(g_auth.cb_ctx, g_auth.ctrlrs == cases[i].fails_ctrlr ? -EACCES : 0);
			poll_threads();
		}
		CU_ASSERT(g_auth.done == 1 && g_auth.status == cases[i].status);
		CU_ASSERT(g_auth.ctrlrs == cases[i].ctrlrs);
		CU_ASSERT(g_auth.qpairs == cases[i].qpairs);
		TAILQ_FOREACH(nvme_ctrlr, &nbdev_ctrlr->ctrlrs, tailq) {
			CU_ASSERT(nvme_ctrlr->ref_by[NVME_CTRLR_REF_KEYS] == 0);
		}

		for (t = 0; t < 2; t++) {
			set_thread(t);
			for (c = 0; c < 2; c++) {
				if (ch[t][c] != NULL) {
					spdk_put_io_channel(ch[t][c]);
				}
			}
		}
		set_thread(0);
		detach_all();
		if (CU_get_number_of_failures() != failures) {
			printf("\n  %s\n", cases[i].what);
		}
	}
	MOCK_CLEAR(spdk_keyring_get_key);
}

/* The saved configuration attaches what it names: LOCAL is a name, "CUSTOM" is not. */
static void
test_transport_is_saved_by_its_name(void)
{
	static const struct {
		struct spdk_nvme_transport_id	trid;
		const char			*json;
	} cases[] = {
		{ { .trtype = SPDK_NVME_TRANSPORT_CUSTOM_FABRICS, .trstring = "LOCAL",
		    .adrfam = SPDK_NVMF_ADRFAM_INTRA_HOST, .traddr = "node0", .trsvcid = "1",
		    .subnqn = "nqn.s1" },
		  "trtype=LOCAL traddr=node0 trsvcid=1 subnqn=nqn.s1 " },
		{ { .trtype = SPDK_NVME_TRANSPORT_CUSTOM, .trstring = "OURS", .traddr = "x" },
		  "trtype=OURS traddr=x " },
		/* the name that the driver gives it, whatever was asked */
		{ { .trtype = SPDK_NVME_TRANSPORT_TCP, .trstring = "tcp", .traddr = "1.2.3.4" },
		  "trtype=TCP traddr=1.2.3.4 " },
	};
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		g_json[0] = '\0';
		MOCK_SET(spdk_nvme_transport_id_trtype_str, i == 2 ? "TCP" : "CUSTOM");
		nvme_bdev_dump_trid_json(&cases[i].trid, NULL);
		CU_ASSERT_STRING_EQUAL(g_json, cases[i].json);
	}
	MOCK_CLEAR(spdk_nvme_transport_id_trtype_str);
}

/* The log line that says who still holds a controller */
static void
test_holders_are_named(void)
{
	struct nvme_ctrlr nvme_ctrlr = {};
	char buf[NVME_CTRLR_REF_HOLDERS_STR_LEN], small[12];
	int i;

	CU_ASSERT_STRING_EQUAL(nvme_ctrlr_ref_holders_str(&nvme_ctrlr, buf, sizeof(buf)), "none");
	nvme_ctrlr.ref_by[NVME_CTRLR_REF_BASE] = 1;
	nvme_ctrlr.ref_by[NVME_CTRLR_REF_QPAIR] = 12;
	nvme_ctrlr.ref_by[NVME_CTRLR_REF_KEYS] = 1;
	CU_ASSERT_STRING_EQUAL(nvme_ctrlr_ref_holders_str(&nvme_ctrlr, buf, sizeof(buf)),
			       "base:1 qpair:12 keys:1");
	/* cut short, not overrun */
	nvme_ctrlr_ref_holders_str(&nvme_ctrlr, small, sizeof(small));
	CU_ASSERT(strncmp(small, "base:1", 6) == 0 && strlen(small) < sizeof(small));

	/* all of them, as large as they come, fit in the line */
	for (i = 0; i < NVME_CTRLR_REF_HOLDER_COUNT; i++) {
		nvme_ctrlr.ref_by[i] = INT_MAX;
	}
	nvme_ctrlr_ref_holders_str(&nvme_ctrlr, buf, sizeof(buf));
	CU_ASSERT(strstr(buf, "keys:2147483647") != NULL);
}

static void
test_no_site_missed(void)
{
	struct ut_fault_site **i, *s;

	/* Upstream's allocations failed too, on the way of a failover path; the rest is not
	 * ours. */
	ut_faults_fork_only();
	UT_FAULT_FOREACH_SITE(i, s) {
		s->in_scope = 0;
	}
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_fails;

	CU_initialize_registry();
	suite = CU_add_suite("nvme_bdev_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_failover_path);
	CU_ADD_TEST(suite, test_set_keys);
	CU_ADD_TEST(suite, test_transport_is_saved_by_its_name);
	CU_ADD_TEST(suite, test_holders_are_named);
	CU_ADD_TEST(suite, test_no_site_missed);

	allocate_threads(3);
	set_thread(0);
	bdev_nvme_init();
	init_accel();
	failures = spdk_ut_run_tests(argc, argv, NULL);
	set_thread(0);
	bdev_nvme_fini();
	fini_accel();
	free_threads();
	CU_cleanup_registry();
	return failures;
}
