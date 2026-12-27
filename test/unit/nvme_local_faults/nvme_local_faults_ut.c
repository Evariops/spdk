/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The two halves of the LOCAL transport, lib/nvme/nvme_local.c and lib/nvmf/local.c, joined: a
 * host of the tree's own NVMe driver writes to a disk through the tree's own NVMe-oF target, in
 * one process and with no copy. Only the disk is fake. Every allocation of both halves, and every
 * abort that the target sends to its bdev, fails in its turn. Whatever failed:
 *   - each command is completed, once, and a write that succeeded is on the disk;
 *   - what could not be set up says so and leaves nothing behind;
 *   - the host that connects again is served. */

#include "spdk/stdinc.h"
#include "../../../../module/bdev/ut/ut_ramdisk.h"

#include "nvme/nvme_local.c"
#include "nvmf/local.c"

#include "../ut_faults.h"
#include "../ut_faults_end.h"

/* A reservation restored from its file, which no test has */
DEFINE_STUB(spdk_json_parse, ssize_t, (void *json, size_t size, struct spdk_json_val *values,
				       size_t num_values, void **end, uint32_t flags), -EINVAL);
DEFINE_STUB(spdk_json_decode_object, int, (const struct spdk_json_val *values,
		const struct spdk_json_object_decoder *decoders, size_t num_decoders, void *out),
	    -EINVAL);
DEFINE_STUB(spdk_json_decode_array, int, (const struct spdk_json_val *values,
		spdk_json_decode_fn decode_func, void *out, size_t max_size, size_t *out_size,
		size_t stride), -EINVAL);
DEFINE_STUB(spdk_json_decode_bool, int, (const struct spdk_json_val *val, void *out), -EINVAL);
DEFINE_STUB(spdk_json_decode_uint32, int, (const struct spdk_json_val *val, void *out), -EINVAL);
DEFINE_STUB(spdk_json_decode_uint64, int, (const struct spdk_json_val *val, void *out), -EINVAL);
DEFINE_STUB(spdk_json_decode_string, int, (const struct spdk_json_val *val, void *out), -EINVAL);

DEFINE_STUB(spdk_memory_domain_get_system_domain, struct spdk_memory_domain *, (void),
	    (struct spdk_memory_domain *)0x5D);
DEFINE_STUB(spdk_bdev_get_max_active_zones, uint32_t, (const struct spdk_bdev *bdev), 0);
DEFINE_STUB(spdk_bdev_get_max_open_zones, uint32_t, (const struct spdk_bdev *bdev), 0);
DEFINE_STUB(spdk_bdev_get_max_zone_append_size, uint32_t, (const struct spdk_bdev *bdev), 0);
DEFINE_STUB(spdk_bdev_get_zone_size, uint64_t, (const struct spdk_bdev *bdev), 0);
DEFINE_STUB(spdk_pci_event_listen, int, (void), -1);
DEFINE_STUB_V(spdk_pci_device_detach, (struct spdk_pci_device *dev));
DEFINE_STUB(spdk_key_dup, struct spdk_key *, (struct spdk_key *k), NULL);
DEFINE_STUB(spdk_key_get_name, const char *, (struct spdk_key *k), NULL);
DEFINE_STUB(spdk_key_get_key, int, (struct spdk_key *key, void *buf, int len), -ENOTSUP);
DEFINE_STUB_V(spdk_keyring_put_key, (struct spdk_key *k));

/* The registry of the listeners and the rings of a connection live in the header they share. */
static const char *const g_scope[] = {
	"lib/nvme/nvme_local.c", "lib/nvmf/local.c", "spdk_internal/nvme_local.h", NULL
};

#define SUBNQN		"nqn.2026-10.io.evariops:s1"
#define BLOCKS		64

static const struct spdk_nvme_transport_id g_trid = {
	.trstring = NVME_LOCAL_TRSTRING, .trtype = SPDK_NVME_TRANSPORT_CUSTOM_FABRICS,
	.adrfam = SPDK_NVMF_ADRFAM_INTRA_HOST, .traddr = "node0", .trsvcid = "1", .subnqn = SUBNQN,
};

/* ── The disk ──────────────────────────────────────────────────────── */

static struct ut_disk *g_disk;
static struct spdk_bdev_fn_table g_disk_fn_table;

/* It aborts what it holds. */
static void
disk_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct ut_disk_io *uio;

	if (io->type != SPDK_BDEV_IO_TYPE_ABORT) {
		ut_disk_submit(ch, io);
		return;
	}
	g_disk->count[io->type]++;
	TAILQ_FOREACH(uio, &g_ut_held, link) {
		if (spdk_bdev_io_from_ctx(uio) == io->u.abort.bio_to_abort) {
			TAILQ_REMOVE(&g_ut_held, uio, link);
			g_disk->held--;
			spdk_bdev_io_complete(spdk_bdev_io_from_ctx(uio),
					      SPDK_BDEV_IO_STATUS_ABORTED);
			spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
			return;
		}
	}
	spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
}

static bool
disk_io_type_supported(void *ctx, enum spdk_bdev_io_type type)
{
	return type == SPDK_BDEV_IO_TYPE_ABORT || ut_disk_io_type_supported(ctx, type);
}

static void
disk_plug(void)
{
	g_disk = ut_disk_create("disk", BLOCKS);
	g_disk_fn_table = g_ut_disk_fn_table;
	g_disk_fn_table.submit_request = disk_submit;
	g_disk_fn_table.io_type_supported = disk_io_type_supported;
	g_disk->bdev.fn_table = &g_disk_fn_table;
	g_disk->bdev.io_type_supported |= 1u << SPDK_BDEV_IO_TYPE_ABORT;
}

/* It works again, and ends what it held, on the thread of the queue that sent it. */
static void
disk_resume(void)
{
	struct ut_disk_io *uio = TAILQ_FIRST(&g_ut_held);
	int i;

	g_disk->hold = false;
	for (i = 0; uio != NULL && i < UT_NUM_THREADS; i++) {
		if (spdk_bdev_io_get_thread(spdk_bdev_io_from_ctx(uio)) == g_ut_threads[i].thread) {
			set_thread(i);
			ut_disk_release(g_disk, 0);
			break;
		}
	}
	set_thread(0);
}

/* ── The target ────────────────────────────────────────────────────── */

static struct spdk_nvmf_tgt *g_tgt;
static struct spdk_nvmf_subsystem *g_ss;
static struct spdk_nvmf_transport *g_transport;
static struct spdk_io_channel *g_group_ch[UT_NUM_THREADS];
static size_t g_bdev_ios;

static void
tgt_status(void *ctx, int status)
{
	*(int *)ctx = status;
}

static void
ss_status(struct spdk_nvmf_subsystem *ss, void *ctx, int status)
{
	*(int *)ctx = status;
}

static void
transport_created(void *ctx, struct spdk_nvmf_transport *transport)
{
	*(int *)ctx = transport != NULL ? 0 : -ENOMEM;
	g_transport = transport;
}

static void
transport_destroyed(void *ctx)
{
	*(int *)ctx = 0;
}

static void
setup(void)
{
	struct spdk_nvmf_target_opts opts = {
		.size = sizeof(opts), .name = "ut", .max_subsystems = 2
	};
	struct spdk_nvmf_subsystem_opts ss_opts;
	int i, status = 1;

	ut_setup();
	disk_plug();
	g_bdev_ios = spdk_mempool_count(g_bdev_mgr.bdev_io_pool);
	g_tgt = spdk_nvmf_tgt_create(&opts);
	SPDK_CU_ASSERT_FATAL(g_tgt != NULL);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		g_group_ch[i] = spdk_get_io_channel(g_tgt);
		SPDK_CU_ASSERT_FATAL(g_group_ch[i] != NULL);
	}
	set_thread(0);
	spdk_nvmf_subsystem_opts_init(SPDK_NVMF_SUBTYPE_NVME, &ss_opts, sizeof(ss_opts));
	g_ss = spdk_nvmf_subsystem_create_ext(g_tgt, SUBNQN, SPDK_NVMF_SUBTYPE_NVME, &ss_opts);
	SPDK_CU_ASSERT_FATAL(g_ss != NULL);
	spdk_nvmf_subsystem_set_allow_any_host(g_ss, true);
	CU_ASSERT(spdk_nvmf_subsystem_add_ns_ext(g_ss, "disk", NULL, 0, NULL) == 1);
	CU_ASSERT(spdk_nvmf_subsystem_start(g_ss, ss_status, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
}

/* The LOCAL transport comes, as by nvmf_create_transport, nvmf_subsystem_add_listener. */
static int
transport_add(void)
{
	struct spdk_nvmf_transport_opts opts = {};
	int rc, status = 1;

	CU_ASSERT(spdk_nvmf_transport_opts_init(NVME_LOCAL_TRSTRING, &opts, sizeof(opts)));
	rc = spdk_nvmf_transport_create_async(NVME_LOCAL_TRSTRING, &opts, transport_created,
					      &status);
	poll_threads();
	if (rc != 0 || status != 0) {
		return rc != 0 ? rc : status;
	}
	status = 1;
	spdk_nvmf_tgt_add_transport(g_tgt, g_transport, tgt_status, &status);
	poll_threads();
	if (status != 0) {
		SPDK_CU_ASSERT_FATAL(status < 0);
		rc = 1;
		spdk_nvmf_transport_destroy(g_transport, transport_destroyed, &rc);
		poll_threads();
		CU_ASSERT(rc == 0);
		return status;
	}
	return 0;
}

static int
listen_on(void)
{
	struct spdk_nvmf_listen_opts opts;
	int rc, status = 1;

	spdk_nvmf_listen_opts_init(&opts, sizeof(opts));
	rc = spdk_nvmf_tgt_listen_ext(g_tgt, &g_trid, &opts);
	if (rc != 0) {
		return rc;
	}
	CU_ASSERT(spdk_nvmf_subsystem_pause(g_ss, 0, ss_status, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
	status = 1;
	spdk_nvmf_subsystem_add_listener(g_ss, &g_trid, tgt_status, &status);
	poll_threads();
	CU_ASSERT(status == 0);
	status = 1;
	CU_ASSERT(spdk_nvmf_subsystem_resume(g_ss, ss_status, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
	return 0;
}

static void
teardown_target(void)
{
	int i, status = 1;

	disk_resume();
	poll_threads();
	CU_ASSERT(spdk_nvmf_subsystem_stop(g_ss, ss_status, &status) == 0);
	poll_threads();
	CU_ASSERT(status == 0);
	CU_ASSERT(spdk_nvmf_subsystem_destroy(g_ss, NULL, NULL) == 0);
	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		spdk_put_io_channel(g_group_ch[i]);
	}
	set_thread(0);
	poll_threads();
	status = 1;
	spdk_nvmf_tgt_destroy(g_tgt, tgt_status, &status);
	poll_threads();
	CU_ASSERT(status == 0);
	/* nobody keeps a bdev_io */
	CU_ASSERT(spdk_mempool_count(g_bdev_mgr.bdev_io_pool) == g_bdev_ios);
}

static void
teardown_bench(void)
{
	ut_disk_free(g_disk);
	/* the association timer of a controller that is gone is reaped when it would expire */
	spdk_delay_us(120 * SPDK_SEC_TO_USEC);
	poll_threads();
	ut_teardown();
}

static void
teardown(void)
{
	teardown_target();
	teardown_bench();
}

/* ── The host, as bdev_nvme is one ─────────────────────────────────── */

static struct spdk_nvme_ctrlr *g_ctrlr;
static struct spdk_nvme_poll_group *g_group;
static struct spdk_nvme_qpair *g_qpair;
static bool g_qpair_up;

static void
attached(void *ctx, const struct spdk_nvme_transport_id *trid, struct spdk_nvme_ctrlr *ctrlr,
	 const struct spdk_nvme_ctrlr_opts *opts)
{
	g_ctrlr = ctrlr;
}

static void
qpair_down(struct spdk_nvme_qpair *qpair, void *ctx)
{
	CU_ASSERT(qpair == g_qpair);
	g_qpair_up = false;
}

/* One turn of the process: the host's pollers, and the target's. */
static void
turn(void)
{
	int i;

	set_thread(0);
	if (g_group != NULL) {
		spdk_nvme_poll_group_process_completions(g_group, 0, qpair_down);
	}
	if (g_ctrlr != NULL) {
		spdk_nvme_ctrlr_process_admin_completions(g_ctrlr);
	}
	/* not poll_threads(): a target that waits for its qpairs to end never rests */
	for (i = 0; i < 2 * UT_NUM_THREADS; i++) {
		poll_thread_times(i % UT_NUM_THREADS, 20);
	}
	set_thread(0);
	spdk_delay_us(1000);
}

#define TURNS		200

/* Turns until cond; false if it never comes. */
#define TURN_UNTIL(cond) __extension__({						\
	bool _is = false;								\
	int _n;										\
	for (_n = 0; _n < TURNS && !(_is = (cond)); _n++) {				\
		turn();									\
	}										\
	_is; })

static int
host_connect(void)
{
	struct spdk_nvme_ctrlr_opts opts;
	struct spdk_nvme_probe_ctx *probe;

	CU_ASSERT(g_ctrlr == NULL);
	spdk_nvme_ctrlr_get_default_ctrlr_opts(&opts, sizeof(opts));
	opts.keep_alive_timeout_ms = 0;
	probe = spdk_nvme_connect_async(&g_trid, &opts, attached);
	if (probe == NULL) {
		return -EIO;
	}
	CU_ASSERT(TURN_UNTIL(spdk_nvme_probe_poll_async(probe) == 0));
	return g_ctrlr != NULL ? 0 : -EIO;
}

/* An I/O queue, in a poll group */
static int
host_connect_qpair(void)
{
	struct spdk_nvme_io_qpair_opts opts;

	if (g_group == NULL) {
		g_group = spdk_nvme_poll_group_create(NULL, NULL);
		SPDK_CU_ASSERT_FATAL(g_group != NULL);
	}
	spdk_nvme_ctrlr_get_default_io_qpair_opts(g_ctrlr, &opts, sizeof(opts));
	opts.async_mode = true;
	opts.create_only = true;
	opts.io_queue_size = 8;
	g_qpair = spdk_nvme_ctrlr_alloc_io_qpair(g_ctrlr, &opts, sizeof(opts));
	if (g_qpair == NULL) {
		return -ENOMEM;
	}
	if (spdk_nvme_poll_group_add(g_group, g_qpair) != 0) {
		return -ENOMEM;
	}
	g_qpair_up = true;
	if (spdk_nvme_ctrlr_connect_io_qpair(g_ctrlr, g_qpair) != 0) {
		g_qpair_up = false;
		return -EIO;
	}
	TURN_UNTIL(!g_qpair_up || spdk_nvme_qpair_is_connected(g_qpair));
	return g_qpair_up ? 0 : -EIO;
}

static void
host_free_qpair(void)
{
	if (g_qpair != NULL) {
		CU_ASSERT(spdk_nvme_ctrlr_free_io_qpair(g_qpair) == 0);
		g_qpair = NULL;
		g_qpair_up = false;
	}
}

static void
host_leave(void)
{
	struct spdk_nvme_detach_ctx *detach = NULL;

	if (g_qpair != NULL && g_qpair_up) {
		spdk_nvme_ctrlr_disconnect_io_qpair(g_qpair);
		CU_ASSERT(TURN_UNTIL(!g_qpair_up));
	}
	host_free_qpair();
	if (g_group != NULL) {
		CU_ASSERT(spdk_nvme_poll_group_destroy(g_group) == 0);
		g_group = NULL;
	}
	if (g_ctrlr != NULL) {
		CU_ASSERT(spdk_nvme_detach_async(g_ctrlr, &detach) == 0);
		g_ctrlr = NULL;
		CU_ASSERT(TURN_UNTIL(detach == NULL || spdk_nvme_detach_poll_async(detach) == 0));
	}
	/* the target ends its side */
	turn();
}

/* ── Its I/O ───────────────────────────────────────────────────────── */

struct io {
	uint8_t			*buf;
	uint32_t		lba;
	char			c;
	int			done;
	struct spdk_nvme_cpl	cpl;
	struct iovec		iov[2];
	int			iovpos;
};

static void
io_done(void *ctx, const struct spdk_nvme_cpl *cpl)
{
	struct io *io = ctx;

	io->done++;
	io->cpl = *cpl;
	if (io->c != 0 && spdk_nvme_cpl_is_success(cpl)) {
		CU_ASSERT(ut_holds(g_disk, io->lba, 1, io->c));
	}
}

static void
io_reset_sgl(void *ctx, uint32_t offset)
{
	SPDK_CU_ASSERT_FATAL(offset == 0);
	((struct io *)ctx)->iovpos = 0;
}

static int
io_next_sge(void *ctx, void **addr, uint32_t *len)
{
	struct io *io = ctx;

	*addr = io->iov[io->iovpos].iov_base;
	*len = io->iov[io->iovpos].iov_len;
	io->iovpos++;
	return 0;
}

/* A write of one block; odd ones come in two pieces. */
static int
io_write(struct io *io, uint32_t lba, char c)
{
	struct spdk_nvme_ns *ns = spdk_nvme_ctrlr_get_ns(g_ctrlr, 1);

	free(io->buf);
	memset(io, 0, sizeof(*io));
	io->lba = lba;
	io->c = c;
	io->buf = malloc(UT_BLOCKLEN);
	SPDK_CU_ASSERT_FATAL(io->buf != NULL && ns != NULL);
	memset(io->buf, c, UT_BLOCKLEN);
	if (lba % 2 == 0) {
		return spdk_nvme_ns_cmd_write(ns, g_qpair, io->buf, lba, 1, io_done, io, 0);
	}
	io->iov[0] = (struct iovec) { io->buf, 512 };
	io->iov[1] = (struct iovec) { io->buf + 512, UT_BLOCKLEN - 512 };
	return spdk_nvme_ns_cmd_writev(ns, g_qpair, lba, 1, io_done, io, 0, io_reset_sgl,
				       io_next_sge);
}

#define NUM_IOS		4
static struct io g_ios[NUM_IOS];
static char g_c;

/* The host connects if it is not, writes, and reads its writes: nothing fails anymore. */
static void
check_works(void)
{
	struct spdk_nvme_ns *ns;
	struct io read = {};
	uint32_t i;

	if (g_ctrlr == NULL) {
		SPDK_CU_ASSERT_FATAL(host_connect() == 0);
	}
	if (!g_qpair_up) {
		host_free_qpair();
		SPDK_CU_ASSERT_FATAL(host_connect_qpair() == 0);
	}
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(io_write(&g_ios[i], i, ++g_c % 26 + 'a') == 0);
	}
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(TURN_UNTIL(g_ios[i].done == 1));
		CU_ASSERT(spdk_nvme_cpl_is_success(&g_ios[i].cpl));
	}
	ns = spdk_nvme_ctrlr_get_ns(g_ctrlr, 1);
	read.buf = calloc(NUM_IOS, UT_BLOCKLEN);
	SPDK_CU_ASSERT_FATAL(read.buf != NULL);
	CU_ASSERT(spdk_nvme_ns_cmd_read(ns, g_qpair, read.buf, 0, NUM_IOS, io_done, &read, 0) == 0);
	CU_ASSERT(TURN_UNTIL(read.done == 1));
	CU_ASSERT(spdk_nvme_cpl_is_success(&read.cpl));
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(memcmp(read.buf + i * UT_BLOCKLEN, g_ios[i].buf, UT_BLOCKLEN) == 0);
		free(g_ios[i].buf);
		g_ios[i].buf = NULL;
	}
	free(read.buf);
}

/* ── The runs ──────────────────────────────────────────────────────── */

static void
run_transport(void)
{
	int rc;

	setup();
	ut_faults_on();
	rc = transport_add();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc != 0) {
		ut_faults_off();
		CU_ASSERT(transport_add() == 0);
		ut_faults_on();
		g_ut_faults.fired = true;
	} else {
		rc = listen_on();
		CU_ASSERT(rc == 0 || ut_fault_fired());
	}
	ut_faults_off();
	if (rc != 0) {
		CU_ASSERT(host_connect() != 0);
		CU_ASSERT(listen_on() == 0);
	}
	check_works();
	host_leave();
	teardown();
}

static void
run_connect(void)
{
	int rc;

	setup();
	CU_ASSERT(transport_add() == 0 && listen_on() == 0);
	ut_faults_on();
	rc = host_connect();
	if (rc == 0) {
		rc = host_connect_qpair();
	}
	if (rc == 0) {
		io_write(&g_ios[0], 0, 'z');
		TURN_UNTIL(g_ios[0].done);
		CU_ASSERT(g_ios[0].done == 1);
	}
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	check_works();
	host_leave();
	teardown();
}

static void
hold_writes(void)
{
	uint32_t i;

	g_disk->hold = true;
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(io_write(&g_ios[i], i, ++g_c % 26 + 'a') == 0);
	}
	turn();
	CU_ASSERT(g_disk->held == NUM_IOS);
}

static void
host_reset_start(void)
{
	CU_ASSERT(spdk_nvme_ctrlr_disconnect(g_ctrlr) == 0);
	CU_ASSERT(TURN_UNTIL(spdk_nvme_ctrlr_process_admin_completions(g_ctrlr) == -ENXIO));
	spdk_nvme_ctrlr_reconnect_async(g_ctrlr);
}

static int
host_reset_end(void)
{
	int rc = -EAGAIN;

	TURN_UNTIL((rc = spdk_nvme_ctrlr_reconnect_poll_async(g_ctrlr)) != -EAGAIN);
	return rc;
}

/* The disk keeps the host's writes, and the host resets its controller, which is what it does
 * then: the target has them aborted, the host gets them back, to send again, and connects. */
static void
run_reset(void)
{
	uint32_t i;
	int rc;

	setup();
	CU_ASSERT(transport_add() == 0 && listen_on() == 0);
	check_works();
	hold_writes();

	ut_faults_on();
	spdk_nvme_ctrlr_disconnect_io_qpair(g_qpair);
	if (!TURN_UNTIL(!g_qpair_up)) {
		/* the aborts wait for the memory, and are asked for again */
		CU_ASSERT(g_ut_faults.mode == UT_FAULT_FROM_THEN_ON && ut_fault_fired());
		ut_faults_off();
		CU_ASSERT(TURN_UNTIL(!g_qpair_up));
	}
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(g_ios[i].done == 1);
		CU_ASSERT(spdk_nvme_cpl_is_aborted_sq_deletion(&g_ios[i].cpl));
	}
	CU_ASSERT(g_disk->held == 0);
	g_disk->hold = false;
	host_reset_start();
	rc = host_reset_end();
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc != 0) {
		/* the next try, after a delay */
		host_reset_start();
		CU_ASSERT(host_reset_end() == 0);
	}
	check_works();
	host_leave();
	teardown();
}

/* The target takes its subsystem down under the host's writes: the disk ends them, the host has
 * their outcome, and connects again once the subsystem is back. */
static void
test_target_leaves(void)
{
	uint32_t i;
	int status = 1;

	setup();
	CU_ASSERT(transport_add() == 0 && listen_on() == 0);
	check_works();
	hold_writes();
	CU_ASSERT(spdk_nvmf_subsystem_stop(g_ss, ss_status, &status) == 0);
	turn();
	CU_ASSERT(g_ios[0].done == 0);
	disk_resume();
	CU_ASSERT(TURN_UNTIL(!g_qpair_up && status <= 0));
	CU_ASSERT(status == 0);
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(g_ios[i].done == 1);
		CU_ASSERT(spdk_nvme_cpl_is_success(&g_ios[i].cpl));
	}
	/* its connection waits for the subsystem, which refuses it once it starts: not lost */
	host_reset_start();
	CU_ASSERT(host_reset_end() == -EAGAIN);
	status = 1;
	CU_ASSERT(spdk_nvmf_subsystem_start(g_ss, ss_status, &status) == 0);
	CU_ASSERT(TURN_UNTIL(status == 0));
	CU_ASSERT(host_reset_end() == -1);
	host_reset_start();
	CU_ASSERT(host_reset_end() == 0);
	check_works();
	host_leave();
	teardown();
}

/* The host aborts one of the writes that the disk keeps, found by the argument it gave with it:
 * that one comes back, as aborted, and the others stay. */
static void
test_host_aborts_a_write(void)
{
	struct io abort = {};
	uint32_t i;

	setup();
	CU_ASSERT(transport_add() == 0 && listen_on() == 0);
	check_works();
	hold_writes();
	CU_ASSERT(spdk_nvme_ctrlr_cmd_abort_ext(g_ctrlr, g_qpair, &g_ios[2], io_done, &abort) == 0);
	CU_ASSERT(TURN_UNTIL(abort.done == 1));
	CU_ASSERT(spdk_nvme_cpl_is_success(&abort.cpl) && (abort.cpl.cdw0 & 1) == 0);
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(g_ios[i].done == (i == 2));
	}
	CU_ASSERT(spdk_nvme_cpl_is_aborted_by_request(&g_ios[2].cpl));
	CU_ASSERT(g_disk->held == NUM_IOS - 1);

	/* nothing has that argument */
	CU_ASSERT(spdk_nvme_ctrlr_cmd_abort_ext(g_ctrlr, g_qpair, &abort, io_done,
						&abort) == -ENOENT);
	disk_resume();
	for (i = 0; i < NUM_IOS; i++) {
		CU_ASSERT(TURN_UNTIL(g_ios[i].done == 1));
		CU_ASSERT(i == 2 || spdk_nvme_cpl_is_success(&g_ios[i].cpl));
	}
	check_works();
	host_leave();
	teardown();
}

/* What each side says of the other, and of itself */
static void
test_identity(void)
{
	struct spdk_nvmf_discovery_log_page_entry entry;
	struct spdk_memory_domain *domain = NULL;
	struct spdk_nvme_transport_id trid;
	struct spdk_nvme_io_qpair_opts opts;
	struct spdk_nvmf_subsystem_listener *listener;
	struct spdk_nvmf_poll_group *group;
	struct spdk_nvmf_qpair *qpair;
	int i, qpairs = 0;

	setup();
	CU_ASSERT(transport_add() == 0 && listen_on() == 0);
	check_works();

	/* The host may give the memory of a domain, and an I/O as long as the target's limit. */
	CU_ASSERT(spdk_nvme_ctrlr_get_memory_domains(g_ctrlr, NULL, 0) == 1);
	CU_ASSERT(spdk_nvme_ctrlr_get_memory_domains(g_ctrlr, &domain, 1) == 1);
	CU_ASSERT(domain == spdk_memory_domain_get_system_domain());
	CU_ASSERT(g_ctrlr->max_xfer_size == NVMF_LOCAL_DEFAULT_MAX_IO_SIZE);
	CU_ASSERT(spdk_nvme_ctrlr_get_max_sges(g_ctrlr) == NVME_LOCAL_MAX_SGES);

	/* A wait on the reactor that serves it would never end: no such queue. */
	spdk_nvme_ctrlr_get_default_io_qpair_opts(g_ctrlr, &opts, sizeof(opts));
	CU_ASSERT(!opts.async_mode);
	CU_ASSERT(spdk_nvme_ctrlr_alloc_io_qpair(g_ctrlr, &opts, sizeof(opts)) == NULL);

	/* Every queue of the target says where its host came from. */
	for (i = 0; i < UT_NUM_THREADS; i++) {
		group = spdk_io_channel_get_ctx(g_group_ch[i]);
		TAILQ_FOREACH(qpair, &group->qpairs, link) {
			CU_ASSERT(spdk_nvmf_qpair_get_listen_trid(qpair, &trid) == 0);
			CU_ASSERT_STRING_EQUAL(trid.traddr, "node0");
			CU_ASSERT_STRING_EQUAL(trid.trsvcid, "1");
			qpairs++;
		}
	}
	CU_ASSERT(qpairs == 2);

	/* A host elsewhere that asks which subsystems there are learns that this one is not for
	 * it. */
	listener = spdk_nvmf_subsystem_get_first_listener(g_ss);
	SPDK_CU_ASSERT_FATAL(listener != NULL);
	trid = *spdk_nvmf_subsystem_listener_get_trid(listener);
	memset(&entry, 0, sizeof(entry));
	g_transport->ops->listener_discover(g_transport, &trid, &entry);
	CU_ASSERT(entry.trtype == SPDK_NVMF_TRTYPE_INTRA_HOST);
	CU_ASSERT(entry.adrfam == SPDK_NVMF_ADRFAM_INTRA_HOST);
	CU_ASSERT(memcmp(entry.traddr, "node0   ", 8) == 0);
	CU_ASSERT(memcmp(entry.trsvcid, "1   ", 4) == 0);
	CU_ASSERT(entry.traddr[sizeof(entry.traddr) - 1] == ' ');

	host_leave();
	teardown();
}

static void
test_transport(void)
{
	CU_ASSERT(ut_each_fault(run_transport) > 0);
}

static void
test_connect(void)
{
	CU_ASSERT(ut_each_fault(run_connect) > 0);
}

static void
test_reset(void)
{
	CU_ASSERT(ut_each_fault(run_reset) > 0);
}

static void
test_no_site_missed(void)
{
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	CU_pSuite suite = NULL;
	unsigned int failures;

	g_ut_faults.files = g_scope;

	CU_initialize_registry();
	suite = CU_add_suite("nvme_local_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_transport);
	CU_ADD_TEST(suite, test_connect);
	CU_ADD_TEST(suite, test_reset);
	CU_ADD_TEST(suite, test_target_leaves);
	CU_ADD_TEST(suite, test_host_aborts_a_write);
	CU_ADD_TEST(suite, test_identity);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
