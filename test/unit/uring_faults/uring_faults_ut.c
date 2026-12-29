/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* What bdev_uring says of its device, a disk or a partition, with and without memory: zoned,
 * cached, in the ublk-zc domain, able to write zeroes and to discard. And its flush, its zeroes, its
 * discards, and an I/O the bdev layer tries again. */

int upstream_main(int argc, char **argv);
#define main upstream_main
#include "../../../unit/lib/bdev/bdev_uring.c/bdev_uring_ut.c"
#undef main

static const char *const g_fails[] = { "module/bdev/uring/bdev_uring.c", NULL };

/* ── The device, and its files in /sys ─────────────────────────────── */

#define DISK		"/sys/block/null/queue"
#define PARTITION	"/sys/class/block/null/../queue"
#define DISK_CACHE	"/sys/dev/block/259:3/queue/write_cache"
#define PARTITION_CACHE	"/sys/dev/block/259:3/../queue/write_cache"

static struct {
	/* The queue's directory; NULL: not a block device */
	const char	*queue;
	const char	*zoned;
	/* The file of the cache, and what it holds */
	const char	*cache_file;
	char		*cache;
	/* What the queue says of zeroes and discards; a file takes PUNCH_HOLE */
	char		*zeroes;
	char		*discards;
	bool		punches;
	uint32_t	punched;
} g_dev;

static int
dev_stat(struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_mode = g_dev.queue != NULL ? S_IFBLK : S_IFCHR;
	st->st_rdev = makedev(259, 3);
	return 0;
}

static int
dev_ioctl(unsigned long request, void *arg)
{
	/* 8 zones of 1 MiB, in sectors */
	*(uint32_t *)arg = request == BLKGETNRZONES ? 8 : 2048;
	return 0;
}

static FILE *
dev_fopen(const char *path)
{
	const char *partition = g_dev.queue != NULL && strcmp(g_dev.queue, DISK) != 0 ? "../" : "";
	char *value = NULL;
	char zeroes[96], discards[96];

	snprintf(zeroes, sizeof(zeroes), "/sys/dev/block/259:3/%squeue/write_zeroes_max_bytes", partition);
	snprintf(discards, sizeof(discards), "/sys/dev/block/259:3/%squeue/discard_max_bytes", partition);
	if (g_dev.cache_file != NULL && strcmp(path, g_dev.cache_file) == 0) {
		value = g_dev.cache;
	} else if (strcmp(path, zeroes) == 0) {
		value = g_dev.zeroes;
	} else if (strcmp(path, discards) == 0) {
		value = g_dev.discards;
	}
	return value == NULL ? NULL : fmemopen(value, strlen(value), "r");
}

/* The bdev punches only past the end of its file, which loses nothing. */
static int
dev_fallocate(int mode, uint64_t offset, uint64_t len)
{
	CU_ASSERT(mode == (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE));
	CU_ASSERT(offset >= g_ut.size && len > 0);
	g_dev.punched++;
	errno = EOPNOTSUPP;
	return g_dev.punches ? 0 : -1;
}

static bool
dev_has(const char *file, const char *fmt, va_list args)
{
	char path[256], mine[256];

	vsnprintf(path, sizeof(path), fmt, args);
	snprintf(mine, sizeof(mine), "%s/%s", g_dev.queue, file);
	return strcmp(path, mine) == 0;
}

static int
dev_sysfs(char **value, const char *fmt, ...)
{
	va_list args;
	bool has;

	va_start(args, fmt);
	has = dev_has("zoned", fmt, args);
	va_end(args);
	if (!has) {
		return -ENOENT;
	}
	*value = strdup(g_dev.zoned);
	return 0;
}

static int
dev_sysfs_uint32(uint32_t *value, const char *fmt, ...)
{
	va_list args;
	bool has;

	va_start(args, fmt);
	has = dev_has(strstr(fmt, "max_open") != NULL ? "max_open_zones" : "max_active_zones", fmt,
		      args);
	va_end(args);
	*value = 14;
	return has ? 0 : -ENOENT;
}

/* ── The tests ─────────────────────────────────────────────────────── */

static struct spdk_bdev *
create(void)
{
	struct bdev_uring_opts opts = { .name = "disk", .filename = "/dev/null" };
	struct spdk_bdev *bdev;

	g_ut.bdev = NULL;
	bdev = create_uring_bdev(&opts);
	CU_ASSERT(bdev == g_ut.bdev);
	return bdev;
}

static void
bench_up(void)
{
	memset(&g_ut, 0, sizeof(g_ut));
	g_ut.size = 1024 * UT_BLOCK;
	allocate_threads(1);
	set_thread(0);
	SPDK_CU_ASSERT_FATAL(bdev_uring_init() == 0);
}

static void
bench_down(void)
{
	bdev_uring_fini();
	poll_threads();
	free_threads();
}

/* A zoned device is never served as an ordinary one, which takes writes anywhere: without the
 * memory to know, there is no bdev. */
static void
run_create(void)
{
	bool zoned = strcmp(g_dev.zoned, "none") != 0;
	struct spdk_bdev *bdev;

	bench_up();
	ut_faults_on();
	bdev = create();
	ut_faults_off();
	CU_ASSERT(bdev != NULL || ut_fault_fired());
	if (bdev == NULL) {
		bdev = create();
	}
	SPDK_CU_ASSERT_FATAL(bdev != NULL);
	CU_ASSERT(bdev->zoned == zoned);
	CU_ASSERT(bdev->zone_size == (zoned ? 256 : 0));
	CU_ASSERT(bdev->max_open_zones == (zoned ? 14 : 0));
	CU_ASSERT(bdev->max_active_zones == (zoned ? 14 : 0));
	CU_ASSERT(bdev->fn_table->destruct(bdev->ctxt) == 0);
	bench_down();
}

static void
test_create(void)
{
	static const struct {
		const char	*queue;
		const char	*zoned;
	} cases[] = {
		{ DISK, "none" },
		{ DISK, "host-managed" },
		{ PARTITION, "none" },
		{ PARTITION, "host-managed" },
	};
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		g_dev.queue = cases[i].queue;
		g_dev.zoned = cases[i].zoned;
		CU_ASSERT(ut_each_fault(run_create) > 0);
	}
	memset(&g_dev, 0, sizeof(g_dev));
}

static char g_json[512];

static int
json_write(void *ctx, const void *data, size_t size)
{
	size_t len = strlen(g_json);

	SPDK_CU_ASSERT_FATAL(len + size < sizeof(g_json));
	memcpy(g_json + len, data, size);
	g_json[len + size] = '\0';
	return 0;
}

static const char *
described(struct spdk_bdev *bdev)
{
	struct spdk_json_write_ctx *w;

	memset(g_json, 0, sizeof(g_json));
	w = spdk_json_write_begin(json_write, NULL, 0);
	spdk_json_write_object_begin(w);
	CU_ASSERT(bdev->fn_table->dump_info_json(bdev->ctxt, w) == 0);
	spdk_json_write_object_end(w);
	spdk_json_write_end(w);
	return g_json;
}

/* A cache is announced unless the device says that it has none: what nobody flushes is lost with
 * the power. */
static void
test_write_cache(void)
{
	static const struct {
		const char	*queue;
		const char	*file;
		char		*cache;
		int		announced;
	} cases[] = {
		{ DISK, DISK_CACHE, "write through\n", 0 },
		{ DISK, DISK_CACHE, "write back\n", 1 },
		{ PARTITION, PARTITION_CACHE, "write through\n", 0 },
		{ PARTITION, PARTITION_CACHE, "write back\n", 1 },
		/* it does not say */
		{ DISK, NULL, NULL, 1 },
		/* a file */
		{ NULL, DISK_CACHE, "write through\n", 1 },
	};
	struct spdk_bdev *bdev;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		g_dev.queue = cases[i].queue;
		g_dev.zoned = "none";
		g_dev.cache_file = cases[i].file;
		g_dev.cache = cases[i].cache;
		bench_up();
		bdev = create();
		SPDK_CU_ASSERT_FATAL(bdev != NULL);
		CU_ASSERT(bdev->write_cache == cases[i].announced);
		CU_ASSERT(strstr(described(bdev), cases[i].announced ?
				 "\"volatile_write_cache\":true" :
				 "\"volatile_write_cache\":false") != NULL);
		CU_ASSERT(bdev->fn_table->destruct(bdev->ctxt) == 0);
		bench_down();
	}
	memset(&g_dev, 0, sizeof(g_dev));
}

/* Write zeroes and unmap are announced if the device or the file does them. A drive that discards is
 * asked to, whether or not it writes zeroes: a SATA drive does not. */
static void
test_zeroing_announced(void)
{
	static const struct {
		const char	*queue;
		const char	*zoned;
		char		*zeroes;
		char		*discards;
		bool		punches;
		/* the kernel's answer to a discard of no block; 0: it is not asked */
		int		probe;
		bool		write_zeroes;
		const char	*unmap;
	} cases[] = {
		{ DISK, "none", "2097152\n", "2199023255040\n", false, -EINVAL, true, "discard" },
		{ PARTITION, "none", "2097152\n", "2199023255040\n", false, -EINVAL, true, "discard" },
		/* a SATA drive: the kernel would write the zeroes */
		{ DISK, "none", "0\n", "2147450880\n", false, -EINVAL, false, "discard" },
		/* a kernel older than 6.12 */
		{ DISK, "none", "2097152\n", "2199023255040\n", false, -EOPNOTSUPP, true, "write_zeroes" },
		{ DISK, "none", "0\n", "2147450880\n", false, -ENOTTY, false, "none" },
		/* nothing is given back: a host would trim for nothing */
		{ DISK, "none", "2097152\n", "0\n", false, 0, true, "none" },
		{ DISK, "none", "2097152\n", NULL, false, 0, true, "none" },
		/* it does not say */
		{ DISK, "none", NULL, NULL, false, 0, false, "none" },
		{ DISK, "host-managed", "2097152\n", "2199023255040\n", false, 0, false, "none" },
		/* a file, whose filesystem punches holes or not */
		{ NULL, "none", NULL, NULL, true, 0, true, "punch_hole" },
		{ NULL, "none", NULL, NULL, false, 0, false, "none" },
	};
	char unmap[32];
	struct spdk_bdev *bdev;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		g_dev.queue = cases[i].queue;
		g_dev.zoned = cases[i].zoned;
		g_dev.zeroes = cases[i].zeroes;
		g_dev.discards = cases[i].discards;
		g_dev.punches = cases[i].punches;
		g_dev.punched = 0;
		g_ut_probe = cases[i].probe;
		g_ut_probed = 0;
		bench_up();
		bdev = create();
		SPDK_CU_ASSERT_FATAL(bdev != NULL);
		CU_ASSERT(bdev->fn_table->io_type_supported(bdev->ctxt, SPDK_BDEV_IO_TYPE_WRITE_ZEROES) ==
			  cases[i].write_zeroes);
		CU_ASSERT(bdev->fn_table->io_type_supported(bdev->ctxt, SPDK_BDEV_IO_TYPE_UNMAP) ==
			  (strcmp(cases[i].unmap, "none") != 0));
		snprintf(unmap, sizeof(unmap), "\"unmap\":\"%s\"", cases[i].unmap);
		CU_ASSERT(strstr(described(bdev), unmap) != NULL);
		CU_ASSERT(g_ut_probed == (cases[i].probe != 0));
		CU_ASSERT(cases[i].queue == NULL || g_dev.zeroes == NULL || g_dev.punched == 0);
		CU_ASSERT(bdev->fn_table->destruct(bdev->ctxt) == 0);
		bench_down();
	}
	memset(&g_dev, 0, sizeof(g_dev));
}

/* The operation a write zeroes or an unmap of 3 blocks has just sent. */
static bool
sent(int mode)
{
	const struct io_uring_sqe *sqe = &g_ut.own.sqes[(g_ut.own.r->sq.sqe_tail - 1) & (UT_RING - 1)];

	return sqe->opcode == IORING_OP_FALLOCATE && sqe->fd == uring_from_bdev(g_ut.bdev)->fd &&
	       (int)sqe->len == (mode | FALLOC_FL_KEEP_SIZE) && sqe->off == 16 * UT_BLOCK &&
	       sqe->addr == 3 * UT_BLOCK;
}

/* Zeroes are written and blocks given back with no data. A mode that is refused is replaced by the
 * other, which reads as zeroes too; with none, nothing is said to be zeroed. */
static void
test_zeroing(void)
{
	static const struct {
		enum spdk_bdev_io_type	type;
		int			mode;
		int			other;
	} cases[] = {
		{ SPDK_BDEV_IO_TYPE_WRITE_ZEROES, FALLOC_FL_ZERO_RANGE, FALLOC_FL_PUNCH_HOLE },
		{ SPDK_BDEV_IO_TYPE_UNMAP, FALLOC_FL_PUNCH_HOLE, FALLOC_FL_ZERO_RANGE },
	};
	const struct spdk_bdev_fn_table *fn;
	struct ut_io *io, *second;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		ut_start();
		fn = g_ut.bdev->fn_table;
		io = ut_submit(cases[i].type, 3, NULL);
		CU_ASSERT(sent(cases[i].mode));
		poll_threads();
		CU_ASSERT(io->completions == 0);
		ut_own_done(io, 0);
		ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);

		io = ut_submit(cases[i].type, 3, NULL);
		ut_own_done(io, -ENOSPC);
		ut_check(io, SPDK_BDEV_IO_STATUS_FAILED);

		/* The ring is full: the bdev layer tries again. */
		while (io_uring_get_sqe(g_ut.own.r) != NULL) {}
		io = ut_submit(cases[i].type, 3, NULL);
		ut_check(io, SPDK_BDEV_IO_STATUS_NOMEM);
		g_ut.own.sq_head = g_ut.own.r->sq.sqe_tail;

		/* Refused, of two in flight: each is tried again, the other way. */
		io = ut_submit(cases[i].type, 3, NULL);
		second = ut_submit(cases[i].type, 3, NULL);
		ut_own_done(io, -EOPNOTSUPP);
		ut_own_done(second, -EOPNOTSUPP);
		ut_check(second, SPDK_BDEV_IO_STATUS_NOMEM);
		CU_ASSERT(io->completions == 1 && io->status == SPDK_BDEV_IO_STATUS_NOMEM);
		io->completions = 0;
		fn->submit_request(g_ut.ch, &io->bdev_io);
		CU_ASSERT(sent(cases[i].other));
		ut_own_done(io, 0);
		ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);

		/* The other is refused too. */
		io = ut_submit(cases[i].type, 3, NULL);
		CU_ASSERT(sent(cases[i].other));
		ut_own_done(io, -EOPNOTSUPP);
		ut_check(io, SPDK_BDEV_IO_STATUS_FAILED);
		CU_ASSERT(g_ut.unregistered == 0);
		ut_stop();
	}
}

/* The last operation of the bdev's ring is a discard of these 3 blocks. */
static bool
discarded(void)
{
	const struct io_uring_sqe *sqe = &g_ut.own.sqes[(g_ut.own.r->sq.sqe_tail - 1) & (UT_RING - 1)];

	return sqe->opcode == IORING_OP_URING_CMD && sqe->cmd_op == BLOCK_URING_CMD_DISCARD &&
	       sqe->fd == uring_from_bdev(g_ut.bdev)->fd && sqe->addr == 16 * UT_BLOCK &&
	       sqe->addr3 == 3 * UT_BLOCK;
}

/* A drive is sent a discard for an unmap, and zeroes for a write zeroes. If it refuses a discard after
 * all, the unmap is a write zeroes if it has them; if not, there is no unmap any more, and those that
 * were sent succeed: nothing was promised of them. An error of the media is one of the unmap alone. */
static void
test_discard(void)
{
	static const struct {
		char		*zeroes;
		int		refusal;
	} cases[] = {
		{ "2097152\n", -EOPNOTSUPP }, { "2097152\n", -EREMOTEIO },
		{ "0\n", -EOPNOTSUPP }, { "0\n", -EREMOTEIO }, { "0\n", -EINVAL },
	};
	const struct spdk_bdev_fn_table *fn;
	struct ut_io *io, *second;
	bool zeroes;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(cases); i++) {
		zeroes = cases[i].zeroes[0] != '0';
		g_dev.queue = DISK;
		g_dev.zoned = "none";
		g_dev.zeroes = cases[i].zeroes;
		g_dev.discards = "2147450880\n";
		g_ut_probe = -EINVAL;
		ut_start();
		fn = g_ut.bdev->fn_table;
		g_ut.bdev->io_type_supported = UINT32_MAX;

		if (zeroes) {
			io = ut_submit(SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 3, NULL);
			CU_ASSERT(sent(FALLOC_FL_ZERO_RANGE));
			ut_own_done(io, 0);
			ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		}
		io = ut_submit(SPDK_BDEV_IO_TYPE_UNMAP, 3, NULL);
		CU_ASSERT(discarded());
		ut_own_done(io, 0);
		ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		io = ut_submit(SPDK_BDEV_IO_TYPE_UNMAP, 3, NULL);
		ut_own_done(io, -EIO);
		ut_check(io, SPDK_BDEV_IO_STATUS_FAILED);
		io = ut_submit(SPDK_BDEV_IO_TYPE_UNMAP, 3, NULL);
		CU_ASSERT(discarded());
		second = ut_submit(SPDK_BDEV_IO_TYPE_UNMAP, 3, NULL);
		ut_own_done(io, cases[i].refusal);
		CU_ASSERT(io->completions == 1 && io->status == SPDK_BDEV_IO_STATUS_NOMEM);
		ut_own_done(second, cases[i].refusal);
		ut_check(second, SPDK_BDEV_IO_STATUS_NOMEM);

		CU_ASSERT(fn->io_type_supported(g_ut.bdev->ctxt, SPDK_BDEV_IO_TYPE_UNMAP) == zeroes);
		CU_ASSERT(((g_ut.bdev->io_type_supported >> SPDK_BDEV_IO_TYPE_UNMAP) & 1) == zeroes);
		CU_ASSERT(strstr(described(g_ut.bdev), zeroes ? "\"unmap\":\"write_zeroes\"" :
				 "\"unmap\":\"none\"") != NULL);
		io->completions = 0;
		fn->submit_request(g_ut.ch, &io->bdev_io);
		if (zeroes) {
			CU_ASSERT(sent(FALLOC_FL_PUNCH_HOLE));
			ut_own_done(io, 0);
		}
		ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		CU_ASSERT(g_ut.own.sq_head == g_ut.own.r->sq.sqe_tail);
		ut_stop();
	}
	memset(&g_dev, 0, sizeof(g_dev));
}

/* A flush is an fdatasync of the file, and ends with it. */
static void
test_flush(void)
{
	static const struct {
		enum spdk_bdev_io_type	type;
		bool			supported;
	} types[] = {
		{ SPDK_BDEV_IO_TYPE_READ, true },
		{ SPDK_BDEV_IO_TYPE_WRITE, true },
		{ SPDK_BDEV_IO_TYPE_FLUSH, true },
		{ SPDK_BDEV_IO_TYPE_UNMAP, false },
		{ SPDK_BDEV_IO_TYPE_WRITE_ZEROES, false },
	};
	const struct io_uring_sqe *sqe;
	struct ut_io *io;
	size_t i;

	ut_start();
	for (i = 0; i < SPDK_COUNTOF(types); i++) {
		CU_ASSERT(g_ut.bdev->fn_table->io_type_supported(g_ut.bdev->ctxt, types[i].type) ==
			  types[i].supported);
	}

	io = ut_submit(SPDK_BDEV_IO_TYPE_FLUSH, 0, NULL);
	sqe = &g_ut.own.sqes[0];
	CU_ASSERT(sqe->opcode == IORING_OP_FSYNC && sqe->fsync_flags == IORING_FSYNC_DATASYNC);
	CU_ASSERT(sqe->fd == uring_from_bdev(g_ut.bdev)->fd);
	poll_threads();
	CU_ASSERT(io->completions == 0);
	ut_own_done(io, 0);
	ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);

	io = ut_submit(SPDK_BDEV_IO_TYPE_FLUSH, 0, NULL);
	ut_own_done(io, -EIO);
	ut_check(io, SPDK_BDEV_IO_STATUS_FAILED);
	CU_ASSERT(strstr(described(g_ut.bdev), "\"flushes\":2}") != NULL);

	/* The ring is full: the bdev layer tries again. */
	while (io_uring_get_sqe(g_ut.own.r) != NULL) {}
	io = ut_submit(SPDK_BDEV_IO_TYPE_FLUSH, 0, NULL);
	ut_check(io, SPDK_BDEV_IO_STATUS_NOMEM);
	CU_ASSERT(strstr(described(g_ut.bdev), "\"flushes\":2}") != NULL);
	ut_stop();
}

/* The domain of ublk's requests is declared when there is one. An I/O on it that is tried again
 * starts from nothing, not from what its first try moved. */
static void
test_ublk_domain(void)
{
	struct spdk_memory_domain *domain, *domains[2] = {};
	enum spdk_dma_device_type types[2] = {};
	const struct spdk_bdev_fn_table *fn;
	struct ut_io *io;

	ut_start();
	fn = g_ut.bdev->fn_table;
	CU_ASSERT(fn->get_memory_domains(g_ut.bdev->ctxt, domains, 2) == 0);
	CU_ASSERT(fn->get_memory_domain_types(g_ut.bdev->ctxt, types, 2) == 0);
	SPDK_CU_ASSERT_FATAL(spdk_memory_domain_create(&domain, SPDK_UBLK_ZC_DMA_DEVICE_TYPE, NULL,
			     SPDK_UBLK_ZC_DMA_DEVICE_ID) == 0);
	/* asked how many first */
	CU_ASSERT(fn->get_memory_domains(g_ut.bdev->ctxt, NULL, 0) == 1);
	CU_ASSERT(fn->get_memory_domains(g_ut.bdev->ctxt, domains, 2) == 1);
	CU_ASSERT(domains[0] == domain && domains[1] == NULL);
	CU_ASSERT(fn->get_memory_domain_types(g_ut.bdev->ctxt, NULL, 0) == 1);
	CU_ASSERT(fn->get_memory_domain_types(g_ut.bdev->ctxt, types, 2) == 1);
	CU_ASSERT(types[0] == SPDK_UBLK_ZC_DMA_DEVICE_TYPE);

	io = ut_submit(SPDK_BDEV_IO_TYPE_WRITE, 2, domain);
	ut_ublk_done(UT_BLOCK);
	ut_ublk_done(-EAGAIN);
	CU_ASSERT(io->completions == 1 && io->status == SPDK_BDEV_IO_STATUS_NOMEM);
	io->completions = 0;
	fn->submit_request(g_ut.ch, &io->bdev_io);
	ut_ublk_done(UT_BLOCK);
	ut_ublk_done(UT_BLOCK);
	ut_check(io, SPDK_BDEV_IO_STATUS_SUCCESS);

	spdk_memory_domain_destroy(domain);
	ut_stop();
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
	suite = CU_add_suite("uring_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_create);
	CU_ADD_TEST(suite, test_write_cache);
	CU_ADD_TEST(suite, test_zeroing_announced);
	CU_ADD_TEST(suite, test_zeroing);
	CU_ADD_TEST(suite, test_discard);
	CU_ADD_TEST(suite, test_flush);
	CU_ADD_TEST(suite, test_ublk_domain);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return failures;
}
