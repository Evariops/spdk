/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The buffers of the bdev layer, shared by threads, when there is no memory: a request that waits
 * is served by whatever thread gives a buffer back. A channel that could not see to that is
 * refused, and the next one is not. */

#include "spdk_internal/cunit.h"

#include "common/lib/ut_multithread.c"
#include "unit/lib/json_mock.c"

#include "spdk/config.h"

#include "thread/iobuf.c"

static const char *const g_scope[] = { "thread/iobuf.c", NULL };

#define BUFSIZE		8192
#define NUM_BUFS	2
#define NUM_WAITING	3

struct waiting {
	struct spdk_iobuf_entry	entry;
	void			*buf;
};

static void
got_buf(struct spdk_iobuf_entry *entry, void *buf)
{
	SPDK_CONTAINEROF(entry, struct waiting, entry)->buf = buf;
}

static void
finished(void *ctx)
{
	*(bool *)ctx = true;
}

static void
channel_init(struct spdk_iobuf_channel *ch, int thread)
{
	int rc;

	set_thread(thread);
	rc = spdk_iobuf_channel_init(ch, "ut", 0, 0);
	if (rc != 0) {
		CU_ASSERT(rc == -ENOMEM && ut_fault_fired());
		ut_faults_off();
		SPDK_CU_ASSERT_FATAL(spdk_iobuf_channel_init(ch, "ut", 0, 0) == 0);
	}
}

static void
some_time(void)
{
	spdk_delay_us(IOBUF_RETRY_PERIOD_US);
	poll_threads();
}

static void
run_wait(void)
{
	struct spdk_iobuf_opts opts = {
		.small_pool_count = NUM_BUFS,
		.large_pool_count = NUM_BUFS,
		.small_bufsize = BUFSIZE / 2,
		.large_bufsize = BUFSIZE,
	};
	struct spdk_iobuf_channel ch[2];
	struct waiting w[NUM_WAITING] = {};
	void *held[NUM_BUFS];
	bool done = false;
	int i;

	allocate_cores(2);
	allocate_threads(2);
	set_thread(0);
	g_iobuf.opts = opts;
	CU_ASSERT(spdk_iobuf_initialize() == 0);
	CU_ASSERT(spdk_iobuf_register_module("ut") == 0);

	ut_faults_on();
	channel_init(&ch[0], 0);
	channel_init(&ch[1], 1);
	/* one thread has every buffer, the other waits */
	for (i = 0; i < NUM_BUFS; i++) {
		held[i] = spdk_iobuf_get(&ch[1], BUFSIZE, NULL, NULL);
		CU_ASSERT(held[i] != NULL);
	}
	set_thread(0);
	for (i = 0; i < NUM_WAITING; i++) {
		CU_ASSERT(spdk_iobuf_get(&ch[0], BUFSIZE, &w[i].entry, got_buf) == NULL);
	}
	ut_faults_off();
	some_time();
	CU_ASSERT(w[0].buf == NULL);

	/* in their order, a buffer each, then the one that is given back beside it */
	for (i = 0; i < NUM_BUFS; i++) {
		set_thread(1);
		spdk_iobuf_put(&ch[1], held[i], BUFSIZE);
		some_time();
		CU_ASSERT(w[i].buf == held[i]);
		CU_ASSERT(w[i + 1].buf == NULL);
	}
	set_thread(0);
	spdk_iobuf_put(&ch[0], w[0].buf, BUFSIZE);
	CU_ASSERT(w[NUM_BUFS].buf == held[0]);

	/* and once more, after nobody waited for a while */
	some_time();
	some_time();
	for (i = 1; i < NUM_WAITING; i++) {
		if (w[i].buf != NULL) {
			spdk_iobuf_put(&ch[0], w[i].buf, BUFSIZE);
		}
	}
	set_thread(1);
	for (i = 0; i < NUM_BUFS; i++) {
		held[i] = spdk_iobuf_get(&ch[1], BUFSIZE, NULL, NULL);
		CU_ASSERT(held[i] != NULL);
	}
	set_thread(0);
	w[0].buf = NULL;
	CU_ASSERT(spdk_iobuf_get(&ch[0], BUFSIZE, &w[0].entry, got_buf) == NULL);
	set_thread(1);
	spdk_iobuf_put(&ch[1], held[0], BUFSIZE);
	spdk_iobuf_put(&ch[1], held[1], BUFSIZE);
	some_time();
	CU_ASSERT(w[0].buf != NULL);
	set_thread(0);
	if (w[0].buf != NULL) {
		spdk_iobuf_put(&ch[0], w[0].buf, BUFSIZE);
	} else {
		spdk_iobuf_entry_abort(&ch[0], &w[0].entry, BUFSIZE);
	}

	spdk_iobuf_channel_fini(&ch[0]);
	set_thread(1);
	spdk_iobuf_channel_fini(&ch[1]);
	poll_threads();
	set_thread(0);
	spdk_iobuf_finish(finished, &done);
	poll_threads();
	CU_ASSERT(done);
	free_threads();
	free_cores();
}

static void
test_wait(void)
{
	CU_ASSERT(ut_each_fault(run_wait) > 0);
}

static void
test_no_site_missed(void)
{
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite;
	unsigned int num_failures;

	g_ut_faults.files = g_scope;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("bdev_iobuf_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_wait);
	CU_ADD_TEST(suite, test_no_site_missed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
