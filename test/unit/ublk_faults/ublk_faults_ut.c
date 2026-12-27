/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The ublk target, over the kernel of its own suite (ublk_drv_fake.c): the memory lacks at each
 * step the series wrote; requests are served from their own pages; the buffers of a thread run
 * out. Whatever happens a request is answered once, with its data or an error. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/ublk/ublk.c/ublk_ut.c"
#undef main

#define KiB		1024ULL
#define SECTORS(bytes)	((bytes) / 512)

static const char *const g_fails[] = { "lib/ublk/ublk.c", "lib/ublk/ublk_rpc.c", NULL };

/* ── The ring of the disk's queue, as the kernel sees it ───────────── */

static struct {
	/* The pages at each tag of the ring's table, and how many were put there */
	bool		pages[FK_MAX_DEPTH];
	int		registered;
	/* The errno a registration is answered with */
	int		refuse;
	/* The completions wait until the server enters the ring: what it sees of them until then */
	struct fk_ring	*deferred;
	unsigned	visible;
	int		entered;
} g_ring;

static struct ublk_queue *
queue(void)
{
	struct spdk_ublk_dev *ublk = ublk_dev_find_by_id(1);

	SPDK_CU_ASSERT_FATAL(ublk != NULL);
	return &ublk->queues[0];
}

/* The kernel refuses a second registration at a tag, and a commit whose pages it still has waits
 * for ever. */
static void
check_cmd(const struct io_uring_sqe *sqe)
{
	const struct ublksrv_io_cmd *cmd = (const struct ublksrv_io_cmd *)&sqe->addr3;
	bool by_kernel = fk_dev(1) != NULL && (fk_dev(1)->info.flags & UBLK_F_AUTO_BUF_REG);

	switch (_IOC_NR(sqe->cmd_op)) {
	case UBLK_IO_REGISTER_IO_BUF:
		CU_ASSERT(cmd->addr == cmd->tag && !g_ring.pages[cmd->tag] && !by_kernel);
		g_ring.pages[cmd->tag] = g_ring.refuse == 0;
		g_ring.registered++;
		break;
	case UBLK_IO_UNREGISTER_IO_BUF:
		CU_ASSERT(cmd->addr == cmd->tag && g_ring.pages[cmd->tag]);
		g_ring.pages[cmd->tag] = false;
		break;
	case UBLK_IO_FETCH_REQ:
	case UBLK_IO_COMMIT_AND_FETCH_REQ:
		CU_ASSERT(!g_ring.pages[cmd->tag]);
		/* struct ublk_auto_buf_reg: the index, and "hand it over all the same" */
		CU_ASSERT(sqe->addr == (by_kernel ?
					cmd->tag | UBLK_AUTO_BUF_REG_FALLBACK << 16 : 0));
		break;
	}
}

static int
ut_submit(struct io_uring *r)
{
	struct fk_ring *ring = fk_ring_find(r);
	const struct io_uring_sqe *sqe;
	struct io_uring_cqe *cqe;
	unsigned i;
	int rc;

	for (i = ring->sq_head; i != r->sq.sqe_tail; i++) {
		sqe = &ring->sqes[(i & r->sq.ring_mask) << 1];
		if (sqe->opcode == IORING_OP_URING_CMD && (sqe->flags & IOSQE_FIXED_FILE)) {
			check_cmd(sqe);
		}
	}
	rc = io_uring_submit(r);
	for (i = ring->cq_head; g_ring.refuse != 0 && i != ring->cq_tail; i++) {
		cqe = &ring->cqes[i & r->cq.ring_mask];
		if (user_data_to_op(cqe->user_data) == UBLK_IO_REGISTER_IO_BUF) {
			cqe->res = g_ring.refuse;
		}
	}
	return rc;
}

static int
ut_enter(struct io_uring *r)
{
	g_ring.entered++;
	if (g_ring.deferred != NULL && g_ring.deferred->r == r) {
		g_ring.visible = g_ring.deferred->cq_tail;
	}
	return 0;
}

/* ── A bdev that needs a request's pages in hand ───────────────────── */

/* It moves them through their memory domain, in pieces that match neither side, and tries again
 * without memory, as the bdev layer does. */
struct zc_io {
	bool				write;
	struct spdk_bdev_ext_io_opts	opts;
	struct iovec			pages[2];
	struct iovec			local[3];
	uint8_t				*buf;
	uint64_t			offset;
	uint64_t			num;
	spdk_bdev_io_completion_cb	cb;
	void				*cb_arg;
};

/* The bdev has nothing written where it is read: it zeroes the pages. */
static bool g_unwritten;

static void zc_move(void *arg);

static void
zc_done(struct zc_io *zc, bool success)
{
	struct ut_io *bdev_io = calloc(1, sizeof(*bdev_io));

	SPDK_CU_ASSERT_FATAL(bdev_io != NULL);
	g_ut.unfreed++;
	zc->cb((struct spdk_bdev_io *)bdev_io, success, zc->cb_arg);
	free(zc->buf);
	free(zc);
}

static void
zc_on_disk(struct spdk_bdev_io *bdev_io, bool success, void *arg)
{
	struct zc_io *zc = arg;

	spdk_bdev_free_io(bdev_io);
	if (zc->write) {
		zc_done(zc, success);
	} else {
		zc_move(zc);
	}
}

static void
zc_moved(void *arg, int rc)
{
	struct zc_io *zc = arg;

	if (rc != 0 || !zc->write) {
		zc_done(zc, rc == 0);
		return;
	}
	CU_ASSERT(ut_bdev_submit(SPDK_BDEV_IO_TYPE_WRITE, zc->local, 3, zc->offset, zc->num,
				 zc_on_disk, zc) == 0);
}

static void
zc_move(void *arg)
{
	struct zc_io *zc = arg;
	struct spdk_memory_domain *domain = zc->opts.memory_domain;
	void *ctx = zc->opts.memory_domain_ctx;
	int rc;

	if (zc->write) {
		rc = spdk_memory_domain_pull_data(domain, ctx, zc->pages, 2, zc->local, 3,
						  zc_moved, zc);
	} else if (g_unwritten) {
		rc = spdk_memory_domain_memzero(domain, ctx, zc->pages, 2, zc_moved, zc);
	} else {
		rc = spdk_memory_domain_push_data(domain, ctx, zc->pages, 2, zc->local, 3,
						  zc_moved, zc);
	}
	if (rc == -ENOMEM) {
		CU_ASSERT(ut_fault_fired());
		spdk_thread_send_msg(spdk_get_thread(), zc_move, zc);
	} else {
		CU_ASSERT(rc == 0);
	}
}

static void
cut(struct iovec *iovs, int n, uint8_t *base, uint64_t len, uint64_t first)
{
	int i;

	for (i = 0; i < n; i++) {
		iovs[i].iov_base = base;
		iovs[i].iov_len = i == n - 1 ? len : first;
		base += iovs[i].iov_len;
		len -= iovs[i].iov_len;
	}
}

static int
ut_zc_rw(bool write, struct iovec *iov, int iovcnt, uint64_t offset, uint64_t num,
	 spdk_bdev_io_completion_cb cb, void *cb_arg, struct spdk_bdev_ext_io_opts *opts)
{
	struct zc_io *zc = calloc(1, sizeof(*zc));
	uint64_t len = num * UT_BLOCK;

	SPDK_CU_ASSERT_FATAL(zc != NULL && iovcnt == 1 && iov->iov_len == len);
	zc->buf = malloc(len);
	SPDK_CU_ASSERT_FATAL(zc->buf != NULL);
	zc->write = write;
	zc->opts = *opts;
	cut(zc->pages, 2, iov->iov_base, len, 20 * KiB);
	cut(zc->local, 3, zc->buf, len, 12 * KiB);
	zc->offset = offset;
	zc->num = num;
	zc->cb = cb;
	zc->cb_arg = cb_arg;
	if (write || g_unwritten) {
		zc_move(zc);
		return 0;
	}
	return ut_bdev_submit(SPDK_BDEV_IO_TYPE_READ, zc->local, 3, offset, num, zc_on_disk, zc);
}

/* ── Requests ──────────────────────────────────────────────────────── */

static uint8_t
pattern(uint64_t byte)
{
	return (uint8_t)(byte * 7 + byte / 512 + 1);
}

static struct fk_req *
io_send(uint8_t op, uint64_t at, uint64_t bytes)
{
	struct fk_req *req = fk_submit(1, 0, op, SECTORS(at), SECTORS(bytes));
	uint64_t i;

	for (i = 0; i < bytes; i++) {
		/* what a read must overwrite: a request's own pages were another's */
		req->data[i] = op == UBLK_IO_OP_WRITE ? pattern(at + i) : 0xEE;
	}
	return req;
}

static bool
holds(const uint8_t *data, uint64_t at, uint64_t bytes)
{
	uint64_t i;

	for (i = 0; i < bytes && data[i] == pattern(at + i); i++) {
	}
	return i == bytes;
}

/* Answered, and the data is where it was to go. */
static bool
io_ok(const struct fk_req *req)
{
	uint64_t at = req->sector * 512, bytes = req->nr_sectors * 512ULL;

	return req->done && req->res == (int)bytes &&
	       holds(req->op == UBLK_IO_OP_WRITE ? g_ut.disk + at : req->data, at, bytes);
}

/* The disk serves. */
static void
check_serves(void)
{
	struct fk_req *w = io_send(UBLK_IO_OP_WRITE, 3 * MiB, 256 * KiB), *r;

	ut_run(10);
	r = io_send(UBLK_IO_OP_READ, 3 * MiB, 256 * KiB);
	ut_run(10);
	CU_ASSERT(io_ok(w) && io_ok(r));
}

/* A target over a driver with these features */
static void
start_target(uint64_t features, const char *params)
{
	memset(&g_ring, 0, sizeof(g_ring));
	g_unwritten = false;
	ut_start("{}");
	CU_ASSERT(ut_rpc(rpc_ublk_destroy_target, NULL, 100) == 0);
	g_fk.features = features;
	SPDK_CU_ASSERT_FATAL(ut_rpc(rpc_ublk_create_target, params, 1) == 0);
	ut_run(2);
}

#define FEATURES (UBLK_F_SUPPORT_ZERO_COPY | UBLK_F_URING_CMD_COMP_IN_TASK | \
		  UBLK_F_NEED_GET_DATA | UBLK_F_USER_RECOVERY | UBLK_F_USER_RECOVERY_REISSUE | \
		  UBLK_F_CMD_IOCTL_ENCODE | UBLK_F_USER_COPY | UBLK_F_UPDATE_SIZE | UBLK_F_QUIESCE)

/* ── Requests served from their own pages ──────────────────────────── */

/* The same data whoever registers the pages, and when they cannot be. */
static void
test_zero_copy(void)
{
	static const struct {
		const char	*what;
		uint64_t	features;
		/* The server's registration, or the kernel's, fails. */
		int		refuse;
		bool		not_by_kernel;
		/* Of the 5 requests large enough */
		int		zc_ios;
		int		registered;
	} cases[] = {
		{ "registered by the server", 0, 0, false, 5, 5 },
		{ "refused to the server", 0, -ENOMEM, false, 0, 5 },
		{ "registered by the kernel", UBLK_F_AUTO_BUF_REG, 0, false, 5, 0 },
		{ "not registered by the kernel", UBLK_F_AUTO_BUF_REG, 0, true, 0, 0 },
	};
	static const struct {
		uint8_t		op;
		uint64_t	at;
		uint64_t	bytes;
		bool		unwritten;
	} ios[] = {
		{ UBLK_IO_OP_WRITE, 0, 64 * KiB, false },
		{ UBLK_IO_OP_READ, 0, 64 * KiB, false },
		{ UBLK_IO_OP_WRITE, MiB, 256 * KiB, false },
		{ UBLK_IO_OP_READ, MiB, 256 * KiB, false },
		/* below the size asked for: copied */
		{ UBLK_IO_OP_READ, MiB, 60 * KiB, false },
		{ UBLK_IO_OP_WRITE, 2 * MiB, 4 * KiB, false },
		{ UBLK_IO_OP_READ, 4 * MiB, 256 * KiB, true },
	};
	struct fk_req *req;
	unsigned int failures;
	size_t c, i;

	for (c = 0; c < SPDK_COUNTOF(cases); c++) {
		failures = CU_get_number_of_failures();
		start_target(FEATURES | cases[c].features,
			     "{\"zero_copy\": true, \"zero_copy_min_bytes\": 65536, "
			     "\"auto_buf_reg\": true}");
		g_ut.zero_copy = true;
		ut_start_disk();
		g_ring.refuse = cases[c].refuse;
		for (i = 0; i < SPDK_COUNTOF(ios); i++) {
			g_unwritten = ios[i].unwritten;
			req = io_send(ios[i].op, ios[i].at, ios[i].bytes);
			if (cases[c].not_by_kernel) {
				/* said with each request, at the only tag in use */
				CU_ASSERT(ut_dev()->tags[0][0].req == req);
				ut_dev()->iod[0][0].op_flags |= UBLK_IO_F_NEED_REG_BUF;
			}
			ut_run(10);
			CU_ASSERT(req->done && req->res == (int)ios[i].bytes);
			CU_ASSERT(ios[i].unwritten ? spdk_mem_all_zero(req->data, ios[i].bytes) :
				  io_ok(req));
		}
		CU_ASSERT(queue()->zc_ios == (uint64_t)cases[c].zc_ios);
		CU_ASSERT(queue()->copied_ios == SPDK_COUNTOF(ios) - cases[c].zc_ios);
		CU_ASSERT(queue()->zc_fallbacks == (uint64_t)(5 - cases[c].zc_ios));
		CU_ASSERT(g_ring.registered == cases[c].registered);
		ut_stop_disk();
		ut_stop();
		if (CU_get_number_of_failures() != failures) {
			printf("\n  %s\n", cases[c].what);
		}
	}
}

/* A copy of the pages that fails, or stops short, is an error, never another's data. */
static void
test_page_copy_fails(void)
{
	static const struct {
		uint8_t		op;
		/* The first of its two parts: short of a sector, or refused */
		bool		refused;
	} cases[] = {
		{ UBLK_IO_OP_WRITE, false },
		{ UBLK_IO_OP_WRITE, true },
		{ UBLK_IO_OP_READ, false },
		{ UBLK_IO_OP_READ, true },
	};
	struct fk_copy *copy;
	struct fk_req *req;
	size_t i;

	start_target(FEATURES, "{\"zero_copy\": true}");
	g_ut.zero_copy = true;
	ut_start_disk();
	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		g_fk.hold_copies = true;
		req = io_send(cases[i].op, 0, 64 * KiB);
		ut_run(5);
		CU_ASSERT(fk_copies_pending() == 2 && !req->done);
		copy = TAILQ_FIRST(&g_fk.copies);
		if (cases[i].refused) {
			copy->pos += (uint64_t)FK_MAX_QUEUES << UBLK_QID_OFF;
		} else {
			copy->iovs[0].iov_len -= 512;
		}
		g_fk.hold_copies = false;
		ut_run(5);
		CU_ASSERT(req->done && req->res == -EIO);
		CU_ASSERT(g_ut.count[SPDK_BDEV_IO_TYPE_WRITE] == 0);
	}
	check_serves();
	ut_stop_disk();
	ut_stop();
}

/* ── A thread without buffers ──────────────────────────────────────── */

static void *g_taken[2][1024];
static int g_num_taken[2];
static const uint32_t g_buf_len[2] = { 4096, UBLK_IO_IOV_BYTES };

/* Another module of the thread holds every buffer, but for these. */
static void
take_buffers(int leave_large)
{
	struct ublk_poll_group *pg = queue()->poll_group;
	void *buf;
	int k;

	spdk_set_thread(pg->ublk_thread);
	for (k = 0; k < 2; k++) {
		for (g_num_taken[k] = 0; ; g_num_taken[k]++) {
			buf = spdk_iobuf_get(&pg->iobuf_ch, g_buf_len[k], NULL, NULL);
			if (buf == NULL) {
				break;
			}
			SPDK_CU_ASSERT_FATAL(g_num_taken[k] < (int)SPDK_COUNTOF(g_taken[k]));
			g_taken[k][g_num_taken[k]] = buf;
		}
	}
	for (; leave_large > 0; leave_large--) {
		spdk_iobuf_put(&pg->iobuf_ch, g_taken[1][--g_num_taken[1]], g_buf_len[1]);
	}
	spdk_set_thread(g_threads[0]);
}

static void
give_buffers(void)
{
	struct ublk_poll_group *pg = queue()->poll_group;
	int k;

	spdk_set_thread(pg->ublk_thread);
	for (k = 0; k < 2; k++) {
		while (g_num_taken[k] > 0) {
			spdk_iobuf_put(&pg->iobuf_ch, g_taken[k][--g_num_taken[k]], g_buf_len[k]);
		}
	}
	spdk_set_thread(g_threads[0]);
}

/* The thread moves on its reserve alone, one request at a time, and gets it back each time. */
static void
test_no_buffer_left(void)
{
	static const uint64_t sizes[] = { MiB, 4 * KiB, 132 * KiB, MiB };
	struct fk_req *w[SPDK_COUNTOF(sizes)], *r[SPDK_COUNTOF(sizes)];
	struct ublk_poll_group *pg;
	size_t i;

	start_target(FEATURES, "{}");
	ut_start_disk();
	pg = queue()->poll_group;
	take_buffers(0);
	for (i = 0; i < SPDK_COUNTOF(sizes); i++) {
		w[i] = io_send(UBLK_IO_OP_WRITE, i * MiB, sizes[i]);
	}
	ut_run(20);
	for (i = 0; i < SPDK_COUNTOF(sizes); i++) {
		CU_ASSERT(io_ok(w[i]));
		r[i] = io_send(UBLK_IO_OP_READ, i * MiB, sizes[i]);
	}
	ut_run(20);
	for (i = 0; i < SPDK_COUNTOF(sizes); i++) {
		CU_ASSERT(io_ok(r[i]));
	}
	CU_ASSERT(queue()->reserve_uses == 2 * SPDK_COUNTOF(sizes));
	CU_ASSERT(queue()->stalls == 0);
	CU_ASSERT(!pg->reserve_lent && pg->reserve_small != NULL);
	CU_ASSERT(pg->reserve_large_count == UBLK_IO_MAX_IOVS);

	give_buffers();
	check_serves();
	CU_ASSERT(queue()->reserve_uses == 2 * SPDK_COUNTOF(sizes));
	ut_stop_disk();
	ut_stop();
}

/* The buffers are those of a request in flight: the next one waits for them, not for the reserve,
 * and a second with nothing moving is reported, once. */
static void
test_buffers_come_back(void)
{
	struct fk_req *first, *second;

	start_target(FEATURES, "{}");
	ut_start_disk();
	take_buffers(UBLK_IO_MAX_IOVS);
	first = io_send(UBLK_IO_OP_WRITE, 0, MiB);
	ut_run(2);
	g_ut.hold = true;
	first = io_send(UBLK_IO_OP_READ, 0, MiB);
	second = io_send(UBLK_IO_OP_WRITE, MiB, MiB);
	ut_run(900);
	CU_ASSERT(!first->done && !second->done);
	CU_ASSERT(queue()->buf_waiting == 1 && queue()->stalls == 0);
	ut_run(200);
	CU_ASSERT(queue()->stalls == 1);
	ut_run(2000);
	CU_ASSERT(queue()->stalls == 1);
	CU_ASSERT(g_ut.count[SPDK_BDEV_IO_TYPE_WRITE] == 1);

	g_ut.hold = false;
	ut_run(10);
	CU_ASSERT(io_ok(first) && io_ok(second));
	CU_ASSERT(queue()->buf_waiting == 0 && queue()->reserve_uses == 0);
	give_buffers();
	ut_stop_disk();
	ut_stop();
}

/* ── The ring, the target ──────────────────────────────────────────── */

/* The kernel keeps its work on the ring until the server enters it, and says so in the flags. */
static void
test_kernel_work_waits_for_the_server(void)
{
	struct fk_req *req;
	struct io_uring *r;
	int entered;

	start_target(FEATURES, "{}");
	ut_start_disk();
	r = &queue()->ring;
	CU_ASSERT(r->flags & IORING_SETUP_TASKRUN_FLAG);
	/* not entered for nothing */
	entered = g_ring.entered;
	check_serves();
	CU_ASSERT(g_ring.entered == entered);

	g_ring.deferred = fk_ring_find(r);
	g_ring.visible = g_ring.deferred->cq_tail;
	r->cq.ktail = &g_ring.visible;
	g_ring.deferred->sq_flags = IORING_SQ_TASKRUN;
	req = io_send(UBLK_IO_OP_READ, 3 * MiB, 256 * KiB);
	ut_run(10);
	CU_ASSERT(io_ok(req));

	r->cq.ktail = &g_ring.deferred->cq_tail;
	g_ring.deferred->sq_flags = 0;
	g_ring.deferred = NULL;
	ut_run(5);
	ut_stop_disk();
	ut_stop();
}

/* What a client reads to know whether the node serves ublk disks */
static void
test_target_is_described(void)
{
	static const char *const said[] = {
		"\"active\":true", "\"user_copy\":true", "\"auto_buf_reg\":true",
		"\"features_found\":[\"support_zero_copy\"", "\"quiesce\"",
		"\"buffers\":\"ready\",\"holders\":1,\"reserve_lent\":false,"
		"\"channel_failures\":1,",
		/* none left: with the disk, or with who took them */
		"\"iobuf\":{\"small_free\":0,\"large_free\":0}",
	};
	size_t i;

	start_target(FEATURES | UBLK_F_AUTO_BUF_REG,
		     "{\"zero_copy\": true, \"auto_buf_reg\": true}");
	g_ut.no_channel = true;
	CU_ASSERT(ut_rpc(rpc_ublk_start_disk, UT_START_DISK "}", 10) == -ENOMEM);
	g_ut.no_channel = false;
	ut_start_disk();
	take_buffers(1);
	g_ut.hold = true;
	io_send(UBLK_IO_OP_READ, 0, 128 * KiB);
	ut_run(5);
	CU_ASSERT(ut_rpc(rpc_ublk_get_target, NULL, 1) == 0);
	for (i = 0; i < SPDK_COUNTOF(said); i++) {
		if (strstr(g_rpc.text, said[i]) == NULL) {
			printf("\n  not said: %s\n  %s\n", said[i], g_rpc.text);
			CU_ASSERT(false);
		}
	}
	give_buffers();
	g_ut.hold = false;
	ut_run(5);
	CU_ASSERT(ut_rpc(rpc_ublk_get_target, NULL, 1) == 0);
	CU_ASSERT(strstr(g_rpc.text, "\"holders\":0") != NULL);
	CU_ASSERT(strstr(g_rpc.text, "\"small_free\":0,") == NULL);
	CU_ASSERT(ut_rpc(rpc_ublk_get_target, "{\"ublk_id\": 1}", 1) ==
		  SPDK_JSONRPC_ERROR_INVALID_PARAMS);
	ut_stop_disk();
	ut_stop();
}

/* Without a deadline a quiesce waits, however long; while the driver has a command of the disk it
 * is refused. */
static void
test_quiesce_waits_or_is_refused(void)
{
	struct fk_req *slow;

	start_target(FEATURES, "{}");
	ut_start_disk();
	g_fk.hold_op = UBLK_CMD_UPDATE_SIZE;
	ut_resize(10 * MiB);
	ut_run(5);
	CU_ASSERT(ut_rpc(rpc_ublk_quiesce_disk, "{\"ublk_id\": 1}", 10) == -EBUSY);
	fk_release();
	ut_run(5);
	CU_ASSERT(ut_dev()->capacity == SECTORS(10 * MiB));

	g_ut.hold = true;
	slow = io_send(UBLK_IO_OP_READ, 0, 4 * KiB);
	ut_run(5);
	ut_rpc_send(&g_rpc, rpc_ublk_quiesce_disk, "{\"ublk_id\": 1, \"timeout_ms\": 0}");
	ut_run(40000);
	CU_ASSERT(g_rpc.answers == 0);
	g_ut.hold = false;
	ut_run(100);
	CU_ASSERT(g_rpc.answers == 1 && g_rpc.error == 0);
	CU_ASSERT(slow->done && slow->res == 4096);
	CU_ASSERT(ut_dev()->info.state == UBLK_S_DEV_QUIESCED);
	CU_ASSERT(ut_rpc(rpc_ublk_recover_disk, UT_RECOVER "}", 100) == 0);
	ut_stop_disk();
	ut_stop();
}

/* The kernel cannot keep it for the next process: the application that stops takes it along, and
 * ends. */
static void
test_fini_without_quiesce(void)
{
	bool done = false;

	start_target(FEATURES & ~UBLK_F_QUIESCE, "{}");
	ut_start_disk();
	CU_ASSERT(spdk_ublk_fini(ut_flag, &done) == 0);
	ut_run(100);
	CU_ASSERT(done);
	CU_ASSERT(g_fk.count[UBLK_CMD_STOP_DEV] == 1 && fk_dev(1) == NULL);
	if (!done) {
		ut_stop_disk();
	}
	ut_stop();
}

/* ── Without memory ────────────────────────────────────────────────── */

static void
start_served(const char *target)
{
	start_target(FEATURES, target);
	g_ut.zero_copy = true;
}

/* Refused, a start asked nothing of the kernel, and holds neither the id nor the bdev. */
static void
run_start(void)
{
	int rc;

	start_served("{}");
	ut_faults_on();
	rc = ut_rpc(rpc_ublk_start_disk, UT_START_DISK "}", 20);
	ut_faults_off();
	CU_ASSERT(rc == 0 || (rc < 0 && ut_fault_fired()));
	if (rc != 0) {
		ut_run(5);
		CU_ASSERT(ublk_dev_find_by_id(1) == NULL);
		CU_ASSERT(g_ut.open == 0 && !g_ut.claimed);
		CU_ASSERT(g_fk.count[UBLK_CMD_ADD_DEV] == 0);
		ut_start_disk();
	}
	check_serves();
	ut_stop_disk();
	ut_stop();
}

/* Refused, a recovery leaves the device and what waits in it to the next. */
static void
run_recover(void)
{
	struct fk_req *waiting;
	int rc;

	start_served("{}");
	fk_quiesced_device(1, SECTORS(8 * MiB), 1, g_fk.features);
	waiting = io_send(UBLK_IO_OP_WRITE, 0, 256 * KiB);
	ut_faults_on();
	rc = ut_rpc(rpc_ublk_recover_disk, UT_RECOVER "}", 100);
	ut_faults_off();
	CU_ASSERT(rc == 0 || (rc < 0 && ut_fault_fired()));
	if (rc != 0) {
		ut_run(5);
		ut_check_left_alone(SECTORS(8 * MiB));
		CU_ASSERT(!waiting->done);
		CU_ASSERT(ut_rpc(rpc_ublk_recover_disk, UT_RECOVER "}", 100) == 0);
	}
	ut_run(5);
	CU_ASSERT(io_ok(waiting));
	check_serves();
	ut_stop_disk();
	ut_stop();
}

/* A request waits for the memory: it never fails for want of it. One from its own pages, one
 * copied. */
static void
requests(uint8_t op)
{
	static const uint64_t sizes[] = { 128 * KiB, 4 * KiB };
	struct fk_req *req[2];
	int i;

	start_served("{\"zero_copy\": true}");
	ut_start_disk();
	for (i = 0; op == UBLK_IO_OP_READ && i < 2; i++) {
		io_send(UBLK_IO_OP_WRITE, i * MiB, sizes[i]);
	}
	ut_run(5);
	ut_faults_on();
	for (i = 0; i < 2; i++) {
		req[i] = io_send(op, i * MiB, sizes[i]);
	}
	ut_run(5);
	ut_faults_off();
	ut_run(5);
	CU_ASSERT(io_ok(req[0]) && io_ok(req[1]));
	check_serves();
	ut_stop_disk();
	ut_stop();
}

static void
run_writes(void)
{
	requests(UBLK_IO_OP_WRITE);
}

static void
run_reads(void)
{
	requests(UBLK_IO_OP_READ);
}

/* A quiesce with a deadline is answered by then, whatever its bdev does. */
static void
run_quiesce(void)
{
	struct fk_req *slow;
	int rc;

	start_served("{}");
	ut_start_disk();
	g_ut.hold = true;
	slow = io_send(UBLK_IO_OP_WRITE, 0, 4 * KiB);
	ut_run(5);
	ut_faults_on();
	rc = ut_rpc(rpc_ublk_quiesce_disk, "{\"ublk_id\": 1, \"timeout_ms\": 100}", 200);
	ut_faults_off();
	CU_ASSERT(rc == -EBUSY || (rc < 0 && ut_fault_fired()));
	CU_ASSERT(ut_dev()->info.state == UBLK_S_DEV_LIVE);
	CU_ASSERT(g_fk.count[UBLK_CMD_QUIESCE_DEV] == 0);
	g_ut.hold = false;
	ut_run(5);
	CU_ASSERT(io_ok(slow));
	check_serves();

	if (ublk_dev_find_by_id(1) != NULL) {
		CU_ASSERT(ut_rpc(rpc_ublk_quiesce_disk, "{\"ublk_id\": 1, \"timeout_ms\": 100}",
				 200) == 0);
	}
	CU_ASSERT(ut_dev()->info.state == UBLK_S_DEV_QUIESCED);
	CU_ASSERT(ut_rpc(rpc_ublk_recover_disk, UT_RECOVER "}", 100) == 0);
	ut_stop_disk();
	ut_stop();
}

/* The application stops: its disk goes to the next process, the memory lacking or not. */
static void
run_fini(void)
{
	struct fk_req *slow;
	bool done = false;

	start_served("{}");
	ut_start_disk();
	g_ut.hold = true;
	slow = io_send(UBLK_IO_OP_WRITE, 0, 4 * KiB);
	ut_run(5);
	ut_faults_on();
	CU_ASSERT(spdk_ublk_fini(ut_flag, &done) == 0);
	ut_run(UBLK_FINI_QUIESCE_TIMEOUT_MS + 100);
	ut_faults_off();
	CU_ASSERT(!done && !slow->done);
	g_ut.hold = false;
	ut_run(100);
	CU_ASSERT(done && io_ok(slow));
	ut_check_left_alone(SECTORS(8 * MiB));
	ut_stop();
}

/* The driver refuses the new size, and is asked until it takes it. */
static void
run_resize(void)
{
	start_served("{}");
	ut_start_disk();
	g_fk.fail[UBLK_CMD_UPDATE_SIZE] = -EINTR;
	ut_faults_on();
	ut_resize(10 * MiB);
	ut_run(50);
	ut_faults_off();
	g_fk.fail[UBLK_CMD_UPDATE_SIZE] = 0;
	ut_run(6000);
	CU_ASSERT(ut_dev()->capacity == SECTORS(10 * MiB));
	ut_stop_disk();
	ut_stop();
}

static void
test_no_memory(void)
{
	static void (*const runs[])(void) = {
		run_start, run_recover, run_writes, run_reads, run_quiesce,
		run_fini, run_resize,
	};
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(runs); i++) {
		ut_each_fault(runs[i]);
	}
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

	g_ut_faults.files = g_fails;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("ublk_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_zero_copy);
	CU_ADD_TEST(suite, test_page_copy_fails);
	CU_ADD_TEST(suite, test_no_buffer_left);
	CU_ADD_TEST(suite, test_buffers_come_back);
	CU_ADD_TEST(suite, test_kernel_work_waits_for_the_server);
	CU_ADD_TEST(suite, test_target_is_described);
	CU_ADD_TEST(suite, test_quiesce_waits_or_is_refused);
	CU_ADD_TEST(suite, test_fini_without_quiesce);
	CU_ADD_TEST(suite, test_no_memory);
	CU_ADD_TEST(suite, test_no_site_missed);

	allocate_cores(1);
	failures = spdk_ut_run_tests(argc, argv, NULL);
	free_cores();
	CU_cleanup_registry();
	return failures;
}
