/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The RPCs that move, freeze and describe a volume, over the whole stack: the lvol bdev, its
 * blobstore and the tier are the production files, on RAM disks. Every allocation, refusal of a
 * layer below and disk I/O of an RPC fails in its turn. Whatever failed: the RPC is answered once,
 * the volume's I/O runs, its blocks hold what was acknowledged, before and after a power cut, no
 * cluster is lost to the pool, and the same RPC succeeds afterwards. */

#include "bdev/ut/ut_ramdisk.h"

#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/rpc.h"

#include "bdev/tier/vbdev_tier.c"
#include "bdev/tier/vbdev_tier_sb.c"
#include "blob/blobstore.c"
#include "blob/request.c"
#include "blob/zeroes.c"
#include "blob/blob_bs_dev.c"
#include "lvol/lvol.c"

/* A test stops the module by itself, or lets the bdev layer do it. */
static bool g_stop_by_test, g_stopped;

static void
ut_fini_start_done(void)
{
	if (g_stop_by_test) {
		g_stopped = true;
		return;
	}
	spdk_bdev_module_fini_start_done();
}

#define spdk_bdev_module_fini_start_done ut_fini_start_done
#include "bdev/lvol/vbdev_lvol.c"
#undef spdk_bdev_module_fini_start_done

#include "../ut_faults.h"
#include "../ut_faults_end.h"
#include "../ut_faulty_disk.h"

#include "blob/bdev/blob_bdev.c"
#include "bdev/lvol/vbdev_lvol_rpc.c"
#include "bdev/lvol/vbdev_lvol_tier_rpc.c"
#include "bdev/lvol/vbdev_lvol_quiesce_rpc.c"
#include "bdev/lvol/vbdev_lvol_inflate_rpc.c"
#include "bdev/lvol/vbdev_lvol_ranges_rpc.c"

static const char *const g_scope[] = {
	"blob/bdev/blob_bdev.c", "lvol/vbdev_lvol_tier_rpc.c", "lvol/vbdev_lvol_quiesce_rpc.c",
	"lvol/vbdev_lvol_inflate_rpc.c", "ut_faulty_disk.h", NULL
};

DEFINE_STUB(spdk_memory_domain_memzero, int, (struct spdk_memory_domain *src_domain,
		void *src_domain_ctx, struct iovec *iov, uint32_t iovcnt, void (*cpl_cb)(void *, int),
		void *cpl_cb_arg), 0);
DEFINE_STUB_V(spdk_rpc_register_method, (const char *method, spdk_rpc_method_handler func,
		uint32_t state_mask));
DEFINE_STUB_V(spdk_jsonrpc_request_audit, (struct spdk_jsonrpc_request *request, const char *method,
		const char *detail));

/* ── The caller of the RPCs ────────────────────────────────────────── */

struct spdk_jsonrpc_request {
	int				answers;
	int				error;
	struct spdk_json_write_ctx	*w;
	char				*text;
	size_t				len;
};

static int
answer_append(void *ctx, const void *data, size_t size)
{
	struct spdk_jsonrpc_request *req = ctx;

	req->text = realloc(req->text, req->len + size + 1);
	SPDK_CU_ASSERT_FATAL(req->text != NULL);
	memcpy(req->text + req->len, data, size);
	req->len += size;
	req->text[req->len] = '\0';
	return 0;
}

struct spdk_json_write_ctx *
spdk_jsonrpc_begin_result(struct spdk_jsonrpc_request *req)
{
	CU_ASSERT(req->w == NULL && req->answers == 0);
	req->w = spdk_json_write_begin(answer_append, req, 0);
	SPDK_CU_ASSERT_FATAL(req->w != NULL);
	return req->w;
}

void
spdk_jsonrpc_end_result(struct spdk_jsonrpc_request *req, struct spdk_json_write_ctx *w)
{
	CU_ASSERT(w == req->w);
	CU_ASSERT(spdk_json_write_end(w) == 0);
	req->w = NULL;
	req->answers++;
}

void
spdk_jsonrpc_send_bool_response(struct spdk_jsonrpc_request *req, bool value)
{
	CU_ASSERT(value);
	req->answers++;
}

void
spdk_jsonrpc_send_error_response(struct spdk_jsonrpc_request *req, int error_code, const char *msg)
{
	CU_ASSERT(error_code < 0);
	req->error = error_code;
	req->answers++;
}

void
spdk_jsonrpc_send_error_response_fmt(struct spdk_jsonrpc_request *req, int error_code,
				     const char *fmt, ...)
{
	spdk_jsonrpc_send_error_response(req, error_code, fmt);
}

static void
rpc_start(struct spdk_jsonrpc_request *req, spdk_rpc_method_handler handler, const char *fmt, ...)
{
	struct spdk_json_val values[64];
	char json[1024];
	va_list args;
	void *end;

	memset(req, 0, sizeof(*req));
	va_start(args, fmt);
	vsnprintf(json, sizeof(json), fmt, args);
	va_end(args);
	SPDK_CU_ASSERT_FATAL(spdk_json_parse(json, strlen(json), values, SPDK_COUNTOF(values), &end,
					     SPDK_JSON_PARSE_FLAG_DECODE_IN_PLACE) > 0);
	handler(req, values);
}

/* The number that follows a name in the answer, from its nth object that has it. */
static uint64_t
answer_nth(const struct spdk_jsonrpc_request *req, const char *name, uint32_t n)
{
	char key[64];
	const char *p = req->text;

	snprintf(key, sizeof(key), "\"%s\":", name);
	while (p != NULL && (p = strstr(p, key)) != NULL) {
		p += strlen(key);
		if (n-- == 0) {
			return strtoull(p, NULL, 10);
		}
	}
	CU_FAIL("not in the answer");
	return UINT64_MAX;
}

static uint32_t
answer_count(const struct spdk_jsonrpc_request *req, const char *name)
{
	const char *p = req->text;
	char key[64];
	uint32_t n = 0;

	snprintf(key, sizeof(key), "\"%s\":", name);
	while (p != NULL && (p = strstr(p, key)) != NULL) {
		p += strlen(key);
		n++;
	}
	return n;
}

static int
rpc_end(struct spdk_jsonrpc_request *req)
{
	CU_ASSERT(req->answers == 1 && req->w == NULL);
	free(req->text);
	req->text = NULL;
	return req->error;
}

/* ── The stack: four disks, a tier, a store, two volumes ───────────── */

/* Blocks of 4 KiB. The first two disks mirror the metadata, and the clusters they have left belong
 * to a volume nothing touches. The volume under test is on the third, and moves to the fourth. */
#define NUM_DISKS	4
#define SB		(TIER_SB_RESERVE_BYTES / UT_BLOCKLEN)
#define MD		32
#define CLUSTER		16
#define FULL_CLUSTERS	2	/* of each of the first two disks */
#define OTHER_CLUSTERS	10	/* of each of the last two */
#define V_CLUSTERS	6
#define V_BLOCKS	(V_CLUSTERS * CLUSTER)

static struct ut_disk *g_d[NUM_DISKS];
static const uint8_t g_whole_disk[TIER_PART_UUID_LEN];
static uint64_t g_base_free;

/* What a host may read of a block of the volume: what was acknowledged, or the write that failed
 * since; nothing but an error once its disk is gone, until it is written again. */
static struct {
	uint8_t	now;
	uint8_t	maybe;
	bool	lost;
} g_v[V_BLOCKS];

/* One host per thread, one write each at a time */
static struct ut_write {
	struct ut_host	h;
	uint64_t	lba;
	uint64_t	num;
	uint8_t		c;
} g_w[UT_NUM_THREADS];

static void
rc_done(void *ctx, int rc)
{
	*(int *)ctx = rc;
}

static struct vbdev_tier *
tc(void)
{
	return vbdev_tier_get_by_name("tc");
}

static struct spdk_lvol *
volume(const char *name)
{
	struct spdk_bdev *bdev = spdk_bdev_get_by_name(name);

	SPDK_CU_ASSERT_FATAL(bdev != NULL);
	return vbdev_lvol_get_from_bdev(bdev);
}

static struct spdk_blob *
v_blob(void)
{
	return volume("lvs/v")->blob;
}

static struct spdk_blob_store *
store(void)
{
	return vbdev_lvol_store_first()->lvs->blobstore;
}

static struct tier_band *
band(uint32_t id)
{
	struct tier_band *b = vbdev_tier_band_by_id(tc(), id);

	SPDK_CU_ASSERT_FATAL(b != NULL);
	return b;
}

/* The disk that holds a cluster of the volume. */
static struct tier_band *
band_of(uint64_t cluster)
{
	uint64_t off;

	return vbdev_tier_band_of_lba(tc(), spdk_blob_get_cluster_lba(v_blob(), cluster), &off);
}

static void
poll_some_time(void)
{
	int i;

	for (i = 0; i < 4; i++) {
		spdk_delay_us(20 * 1000);
		poll_threads();
	}
}

static void
hosts_open(void)
{
	int i;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		ut_host_open(&g_w[i].h, "lvs/v", true);
	}
	set_thread(0);
}

static void
hosts_close(void)
{
	int i;

	for (i = 0; i < UT_NUM_THREADS; i++) {
		set_thread(i);
		ut_host_close(&g_w[i].h);
	}
	set_thread(0);
}

static void
write_start(int host, uint64_t lba, uint64_t num, uint8_t c)
{
	struct ut_write *w = &g_w[host];

	w->lba = lba;
	w->num = num;
	w->c = c;
	set_thread(host);
	ut_host_write_start(&w->h, lba, num, c);
	set_thread(0);
}

static bool
write_pending(int host)
{
	return g_w[host].h.outstanding != 0;
}

/* The write is over: from now on its blocks hold it, or may hold it if it failed. */
static int
write_end(int host)
{
	struct ut_write *w = &g_w[host];
	uint64_t i;

	CU_ASSERT(!write_pending(host));
	for (i = w->lba; i < w->lba + w->num; i++) {
		g_v[i].maybe = w->c;
		if (w->h.last_status == 0) {
			g_v[i].now = w->c;
			g_v[i].lost = false;
		}
	}
	return w->h.last_status;
}

static int
v_write(uint64_t lba, uint64_t num, uint8_t c)
{
	write_start(0, lba, num, c);
	poll_threads();
	return write_end(0);
}

static bool
block_is(const uint8_t *p, uint8_t c)
{
	return p[0] == c && memcmp(p, p + 1, UT_BLOCKLEN - 1) == 0;
}

/* Every block of the volume, and the volume beside it, on its two disks. */
static void
check_data(void)
{
	uint64_t b, step, i;
	bool gone;
	int rc;

	for (b = 0; b < V_BLOCKS; b += step) {
		gone = spdk_blob_get_cluster_lba(v_blob(), b / CLUSTER) != 0 &&
		       tier_band_state(band_of(b / CLUSTER)) != TIER_BAND_ACTIVE;
		for (step = 1; (b + step) % CLUSTER != 0 && g_v[b + step].lost == g_v[b].lost; step++) {
		}
		rc = ut_host_read(&g_w[0].h, b, step);
		if (gone || g_v[b].lost) {
			CU_ASSERT(rc == -EIO);
			continue;
		}
		CU_ASSERT(rc == 0);
		for (i = 0; rc == 0 && i < step; i++) {
			if (block_is(g_w[0].h.buf + i * UT_BLOCKLEN, g_v[b + i].maybe)) {
				g_v[b + i].now = g_v[b + i].maybe;
			}
			CU_ASSERT(block_is(g_w[0].h.buf + i * UT_BLOCKLEN, g_v[b + i].now));
			g_v[b + i].maybe = g_v[b + i].now;
		}
	}
	for (i = 0; i < 2; i++) {
		CU_ASSERT(ut_holds(g_d[i], SB + MD, FULL_CLUSTERS * CLUSTER, 'f'));
	}
}

static int
tier_register(void)
{
	int rc = -EINPROGRESS, ret;

	ret = vbdev_tier_register(tc(), rc_done, &rc);
	poll_threads();
	return ret != 0 ? ret : rc;
}

static void
lvs_made(void *ctx, struct spdk_lvol_store *lvs, int rc)
{
	*(int *)ctx = rc;
}

static void
lvol_made(void *ctx, struct spdk_lvol *lvol, int rc)
{
	*(int *)ctx = rc;
}

static void
make_store(const char *base, uint32_t cluster_blocks, uint32_t md_pages_per_cluster_percent)
{
	int rc = -EINPROGRESS;

	SPDK_CU_ASSERT_FATAL(vbdev_lvs_create(base, "lvs", cluster_blocks * UT_BLOCKLEN,
					      LVS_CLEAR_WITH_NONE, md_pages_per_cluster_percent,
					      lvs_made, &rc) == 0);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(rc == 0);
}

static void
make_volume(const char *name, uint64_t num_clusters, bool thin)
{
	int rc = -EINPROGRESS;

	SPDK_CU_ASSERT_FATAL(vbdev_lvol_create(vbdev_lvol_store_first()->lvs, name,
					       num_clusters * spdk_bs_get_cluster_size(store()), thin,
					       LVOL_CLEAR_WITH_NONE, lvol_made, &rc) == 0);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(rc == 0);
}

static void
make_tier(uint64_t md, uint64_t grain)
{
	char name[8], wwn[8];
	int i;

	ut_setup();
	/* the target that stopped at the end of the last test */
	g_shutdown_started = false;
	for (i = 0; i < NUM_DISKS; i++) {
		snprintf(name, sizeof(name), "d%d", i);
		g_d[i] = ut_disk_create(name, i < 2 ? SB + MD + FULL_CLUSTERS * CLUSTER :
					SB + OTHER_CLUSTERS * CLUSTER);
		ut_disk_faulty(g_d[i]);
	}
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", md, grain) != NULL);
	for (i = 0; i < NUM_DISKS; i++) {
		snprintf(wwn, sizeof(wwn), "w%d", i);
		SPDK_CU_ASSERT_FATAL(vbdev_tier_add_band(tc(), g_d[i]->name, TIER_PREMIUM, wwn, NULL,
				     g_whole_disk, 0, 0, NULL) == 0);
	}
	SPDK_CU_ASSERT_FATAL(tier_register() == 0);
}

static void
stack_setup(void)
{
	struct ut_host h;
	uint64_t c;

	make_tier(MD, CLUSTER);
	make_store("tc", CLUSTER, 100);
	make_volume("f", 2 * FULL_CLUSTERS, false);
	ut_host_open(&h, "lvs/f", true);
	for (c = 0; c < 2 * FULL_CLUSTERS; c++) {
		SPDK_CU_ASSERT_FATAL(ut_host_write(&h, c * CLUSTER, CLUSTER, 'f') == 0);
	}
	ut_host_close(&h);
	make_volume("v", V_CLUSTERS, true);
	g_base_free = spdk_bs_free_cluster_count(store());
	CU_ASSERT(g_base_free == 2 * OTHER_CLUSTERS);

	/* the last two clusters stay unallocated */
	memset(g_v, 0, sizeof(g_v));
	g_ut_refusals = 0;
	hosts_open();
	for (c = 0; c < V_CLUSTERS - 2; c++) {
		SPDK_CU_ASSERT_FATAL(v_write(c * CLUSTER, CLUSTER, 'a' + c) == 0);
		CU_ASSERT(band_of(c) == band(2));
	}
}

static const struct tier_superblock *
newest_sb(uint32_t disks)
{
	const struct tier_superblock *sb, *best = NULL;
	int i;

	for (i = 0; i < NUM_DISKS; i++) {
		sb = (disks & (1u << i)) ? tier_sb_select(g_d[i]->data, TIER_SB_RESERVE_BYTES) : NULL;
		if (sb != NULL && (best == NULL || sb->seq > best->seq)) {
			best = sb;
		}
	}
	SPDK_CU_ASSERT_FATAL(best != NULL);
	return best;
}

/* The power goes, with all that no flush made durable, then the target starts again from the disks
 * of a mask, as the control plane does it. */
static void
power_cycle(uint32_t disks)
{
	const struct tier_superblock *sb;
	const struct tier_sb_band *e;
	uint8_t *durable[NUM_DISKS];
	int i, rc = -EINPROGRESS;
	size_t len;

	for (i = 0; i < NUM_DISKS; i++) {
		len = g_d[i]->bdev.blockcnt * UT_BLOCKLEN;
		durable[i] = malloc(len);
		SPDK_CU_ASSERT_FATAL(durable[i] != NULL);
		memcpy(durable[i], g_d[i]->durable, len);
	}
	hosts_close();
	/* an orderly stop, of which nothing remains */
	SPDK_CU_ASSERT_FATAL(vbdev_tier_delete(tc(), rc_done, &rc) == 0);
	poll_some_time();
	SPDK_CU_ASSERT_FATAL(rc == 0 && vbdev_lvol_store_first() == NULL);
	for (i = 0; i < NUM_DISKS; i++) {
		len = g_d[i]->bdev.blockcnt * UT_BLOCKLEN;
		memcpy(g_d[i]->data, durable[i], len);
		memcpy(g_d[i]->durable, durable[i], len);
		free(durable[i]);
	}

	sb = newest_sb(disks);
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", sb->md_num_blocks, sb->cluster_blocks) != NULL);
	for (i = 0; i < NUM_DISKS; i++) {
		e = &sb->bands[i];
		if (!(disks & (1u << i))) {
			continue;
		}
		SPDK_CU_ASSERT_FATAL(vbdev_tier_assemble_band(tc(), g_d[i]->name, e->band_id, e->tier,
				     e->wwn, e->serial, e->part_uuid, e->part_start_lba,
				     e->part_size_blocks, e->lba_start, e->num_blocks, e->state,
				     i < 2) == 0);
	}
	SPDK_CU_ASSERT_FATAL(tier_register() == 0);
	poll_some_time();
	SPDK_CU_ASSERT_FATAL(vbdev_lvol_store_first() != NULL);
	g_ut_refusals = 0;
	hosts_open();
}

static void
stack_teardown(void)
{
	int i, rc = -EINPROGRESS;

	hosts_close();
	CU_ASSERT(TAILQ_EMPTY(&g_lvol_quiesces));
	CU_ASSERT(vbdev_tier_delete(tc(), rc_done, &rc) == 0);
	poll_some_time();
	CU_ASSERT(rc == 0 && vbdev_lvol_store_first() == NULL);
	for (i = 0; i < NUM_DISKS; i++) {
		ut_disk_free(g_d[i]);
	}
	ut_teardown();
}

/* ── The RPCs, with each of their faults ───────────────────────────── */

struct act {
	const char	*name;
	/* The disk of clusters 0 to 2 is gone, and cluster 3 is elsewhere */
	bool		degraded;
	/* The volume's I/O waits once the RPC has succeeded */
	bool		holds;
	void		(*start)(struct spdk_jsonrpc_request *req);
	/* The RPC succeeded */
	void		(*done)(const struct spdk_jsonrpc_request *req);
	/* The same again, live or after a power cut, with nothing in its way */
	void		(*again)(void);
};

static const struct act *g_act;
static struct spdk_jsonrpc_request g_req;

/* Relocates or remaps clusters of a list onto a disk, and returns the error of the answer. */
static void
move_start(struct spdk_jsonrpc_request *req, spdk_rpc_method_handler handler, uint32_t cluster,
	   uint32_t to)
{
	rpc_start(req, handler, "{\"name\":\"lvs/v\",\"tier_name\":\"tc\",\"cluster_num\":%u,"
		  "\"dst_lba_start\":%" PRIu64 ",\"dst_lba_count\":%" PRIu64 "}",
		  cluster, band(to)->lba_start, band(to)->num_blocks);
}

static int
move(spdk_rpc_method_handler handler, uint32_t cluster, uint32_t to)
{
	int rc;

	move_start(&g_req, handler, cluster, to);
	poll_some_time();
	rc = rpc_end(&g_req);
	CU_ASSERT(rc != 0 || band_of(cluster) == band(to));
	return rc;
}

/* Three clusters, in this order */
static const uint32_t g_batch[] = { 0, 2, 1 };

static void
batch_start(struct spdk_jsonrpc_request *req, spdk_rpc_method_handler handler)
{
	uint64_t lba = band(3)->lba_start, num = band(3)->num_blocks;
	char items[512];
	int len = 0;
	uint32_t i;

	for (i = 0; i < SPDK_COUNTOF(g_batch); i++) {
		len += snprintf(items + len, sizeof(items) - len, "%s{\"cluster_num\":%u,"
				"\"dst_lba_start\":%" PRIu64 ",\"dst_lba_count\":%" PRIu64 "}",
				i == 0 ? "" : ",", g_batch[i], lba, num);
	}
	rpc_start(req, handler, "{\"name\":\"lvs/v\",\"tier_name\":\"tc\",\"clusters\":[%s]}", items);
}

/* The clusters the answer says were moved are on the other disk. */
static void
batch_done(const struct spdk_jsonrpc_request *req, const char *moved_name)
{
	uint64_t moved = answer_nth(req, moved_name, 0);
	uint32_t i;

	CU_ASSERT(moved == SPDK_COUNTOF(g_batch) || (ut_fault_fired() && moved > 0));
	CU_ASSERT((answer_nth(req, "error", 0) == 0) == (moved == SPDK_COUNTOF(g_batch)));
	CU_ASSERT(answer_nth(req, "requested", 0) == SPDK_COUNTOF(g_batch));
	for (i = 0; i < SPDK_COUNTOF(g_batch) && i < moved; i++) {
		CU_ASSERT(band_of(g_batch[i]) == band(3));
	}
}

static void
relocate_start(struct spdk_jsonrpc_request *req)
{
	move_start(req, rpc_bdev_lvol_relocate_cluster, 3, 3);
}

static void
relocate_done(const struct spdk_jsonrpc_request *req)
{
	CU_ASSERT(band_of(3) == band(3));
	CU_ASSERT(answer_nth(req, "to_lba", 0) == spdk_blob_get_cluster_lba(v_blob(), 3));
	CU_ASSERT(answer_nth(req, "from_lba", 0) >= band(2)->lba_start &&
		  answer_nth(req, "from_lba", 0) < band(3)->lba_start);
}

static void
relocate_again(void)
{
	uint32_t c;

	for (c = 0; c < 4; c++) {
		CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, c, 3) == 0);
	}
	CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, 2, 2) == 0);
}

static void
relocate_batch_start(struct spdk_jsonrpc_request *req)
{
	batch_start(req, rpc_bdev_lvol_relocate_clusters);
}

static void
relocate_batch_done(const struct spdk_jsonrpc_request *req)
{
	batch_done(req, "relocated");
}

static void
remap_start_one(struct spdk_jsonrpc_request *req)
{
	move_start(req, rpc_bdev_lvol_remap_cluster, 1, 3);
}

static void
remap_done_one(const struct spdk_jsonrpc_request *req)
{
	CU_ASSERT(band_of(1) == band(3));
	CU_ASSERT(answer_nth(req, "to_lba", 0) == spdk_blob_get_cluster_lba(v_blob(), 1));
}

static void
remap_batch_start(struct spdk_jsonrpc_request *req)
{
	batch_start(req, rpc_bdev_lvol_remap_clusters);
}

static void
remap_batch_done(const struct spdk_jsonrpc_request *req)
{
	batch_done(req, "remapped");
}

/* What is left on the dead disk leaves it, once; a cluster written again is as any other. */
static void
remap_again(void)
{
	uint32_t c, written = 0;
	bool dead;

	for (c = 0; c < 3; c++) {
		dead = band_of(c) == band(2);
		CU_ASSERT(move(rpc_bdev_lvol_remap_cluster, c, 3) == (dead ? 0 : -EINVAL));
		if (g_v[c * CLUSTER].lost && written++ == 0) {
			CU_ASSERT(v_write(c * CLUSTER, CLUSTER, 'r') == 0);
		}
	}
}

static void
quiesce_start(struct spdk_jsonrpc_request *req)
{
	rpc_start(req, rpc_bdev_lvol_quiesce, "{\"name\":\"lvs/v\",\"ttl_ms\":100}");
}

static void
quiesce_done(const struct spdk_jsonrpc_request *req)
{
}

static void
quiesce_again(void)
{
	quiesce_start(&g_req);
	poll_threads();
	CU_ASSERT(rpc_end(&g_req) == 0);
	write_start(0, 5, 1, 'q');
	poll_threads();
	CU_ASSERT(write_pending(0));
	rpc_start(&g_req, rpc_bdev_lvol_unquiesce, "{\"name\":\"lvs/v\"}");
	poll_threads();
	CU_ASSERT(rpc_end(&g_req) == 0);
	CU_ASSERT(write_end(0) == 0);
}

/* Its last two clusters */
static void
inflate_start(struct spdk_jsonrpc_request *req)
{
	rpc_start(req, rpc_bdev_lvol_inflate_step, "{\"name\":\"lvs/v\",\"max_clusters\":1000}");
}

static void
inflate_done(const struct spdk_jsonrpc_request *req)
{
	CU_ASSERT(strstr(req->text, "\"complete\":true") != NULL);
	CU_ASSERT(answer_nth(req, "copied_clusters", 0) <= 2);
	CU_ASSERT(!spdk_blob_is_thin_provisioned(v_blob()));
	CU_ASSERT(spdk_blob_get_num_allocated_clusters(v_blob()) == V_CLUSTERS);
}

/* From where the one before stopped, until nothing is left */
static void
inflate_again(void)
{
	uint64_t next = 0;
	uint32_t calls = 0;
	bool complete;

	do {
		rpc_start(&g_req, rpc_bdev_lvol_inflate_step, "{\"name\":\"lvs/v\",\"max_clusters\":1,"
			  "\"start_cluster\":%" PRIu64 "}", next);
		poll_some_time();
		SPDK_CU_ASSERT_FATAL(g_req.answers == 1 && g_req.error == 0);
		complete = strstr(g_req.text, "\"complete\":true") != NULL;
		next = answer_nth(&g_req, "next_cluster", 0);
		CU_ASSERT(rpc_end(&g_req) == 0);
	} while (!complete && ++calls < 10);
	CU_ASSERT(complete && !spdk_blob_is_thin_provisioned(v_blob()));
	CU_ASSERT(spdk_blob_get_num_allocated_clusters(v_blob()) == V_CLUSTERS);
}

static const struct act g_acts[] = {
	{ "relocate", false, false, relocate_start, relocate_done, relocate_again },
	{ "relocate batch", false, false, relocate_batch_start, relocate_batch_done, relocate_again },
	{ "remap", true, false, remap_start_one, remap_done_one, remap_again },
	{ "remap batch", true, false, remap_batch_start, remap_batch_done, remap_again },
	/* its caller died: nobody lifts it */
	{ "quiesce", false, true, quiesce_start, quiesce_done, quiesce_again },
	{ "inflate", false, false, inflate_start, inflate_done, inflate_again },
};

/* Failures of an I/O of a disk so far */
static uint32_t
disk_faults(void)
{
	struct ut_fault_site **i, *site;
	uint32_t n = 0;

	UT_FAULT_FOREACH_SITE(i, site) {
		n += strcmp(site->what, "I/O of a disk") == 0 ? site->failed : 0;
	}
	return n;
}

/* The clusters of the store are free, the volume's, or out of use on the disk that died, until the
 * next load. */
static void
check_clusters(uint32_t out_of_use)
{
	CU_ASSERT(spdk_bs_free_cluster_count(store()) +
		  spdk_blob_get_num_allocated_clusters(v_blob()) + out_of_use == g_base_free);
}

static uint32_t
clusters_off_disk(uint32_t id)
{
	uint32_t c, n = 0;

	for (c = 0; c < 3; c++) {
		n += band_of(c) != band(id);
	}
	return n;
}

/* Clusters 0 to 2 are lost with their disk. */
static void
lose_disk(void)
{
	uint32_t i;

	CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, 3, 3) == 0);
	CU_ASSERT(ut_host_flush(&g_w[0].h, 0, V_BLOCKS) == 0);
	ut_disk_unplug(g_d[2]);
	CU_ASSERT(tier_band_state(band(2)) == TIER_BAND_DEGRADED);
	for (i = 0; i < 3 * CLUSTER; i++) {
		g_v[i].lost = true;
	}
}

static void
run_act(void)
{
	uint32_t failed;

	stack_setup();
	if (g_act->degraded) {
		lose_disk();
	}
	failed = disk_faults();
	ut_faults_on();
	/* one write to the cluster that moves, in flight when the volume is quiesced, and one after
	 * it: to a new cluster, unless the first free one is on the dead disk */
	g_act->start(&g_req);
	write_start(1, 3 * CLUSTER, 2, 'x');
	poll_threads();
	write_start(0, (g_act->degraded ? 3 : V_CLUSTERS - 2) * CLUSTER + 3, 1, 'y');
	/* a quiesce looks again for the I/O in flight after a while */
	poll_some_time();
	if (g_act->holds && g_req.answers == 1 && g_req.error == 0) {
		CU_ASSERT(write_pending(0));
	}
	ut_faults_off();
	poll_some_time();
	failed = disk_faults() - failed;

	/* the volume's I/O is held by nothing */
	write_end(0);
	write_end(1);
	CU_ASSERT(g_req.answers == 1);
	CU_ASSERT(g_req.error == 0 || ut_fault_fired());
	if (g_req.error == 0) {
		g_act->done(&g_req);
	}
	rpc_end(&g_req);
	check_data();
	if (failed == 0) {
		check_clusters(g_act->degraded ? clusters_off_disk(2) : 0);
		g_act->again();
		check_data();
	}

	CU_ASSERT(ut_host_flush(&g_w[0].h, 0, V_BLOCKS) == 0);
	power_cycle(g_act->degraded ? 0xb : 0xf);
	check_data();
	check_clusters(0);
	g_act->again();
	check_data();
	if (g_act->degraded) {
		ut_disk_plug(g_d[2]);
	}
	stack_teardown();
}

static void
test_acts(void)
{
	const char *only = getenv("UT_ACT");
	uint32_t i;

	for (i = 0; i < SPDK_COUNTOF(g_acts); i++) {
		if (only != NULL && strcmp(only, g_acts[i].name) != 0) {
			continue;
		}
		g_act = &g_acts[i];
		printf("%s: %" PRIu64 " faults\n", g_act->name, ut_each_fault(run_act));
	}
}

/* A flush answered well keeps every write before it over a power cut. */
static void
run_flush(void)
{
	uint32_t i;
	int rc;

	stack_setup();
	CU_ASSERT(ut_host_flush(&g_w[0].h, 0, V_BLOCKS) == 0);
	CU_ASSERT(v_write(CLUSTER + 1, 4, 'z') == 0);
	ut_faults_on();
	rc = ut_host_flush(&g_w[0].h, 0, V_BLOCKS);
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	for (i = CLUSTER + 1; rc != 0 && i < CLUSTER + 5; i++) {
		g_v[i].now = 'b';
	}
	power_cycle(0xf);
	check_data();
	CU_ASSERT(ut_host_flush(&g_w[0].h, 0, V_BLOCKS) == 0);
	stack_teardown();
}

static void
test_flush(void)
{
	printf("flush: %" PRIu64 " faults\n", ut_each_fault(run_flush));
}

/* ── What the RPCs refuse ──────────────────────────────────────────── */

static void
test_refusals(void)
{
	/* A window of the disk of clusters 0 to 3, one of a full disk */
#define V_TO(lba)	"\"dst_lba_start\":" lba ",\"dst_lba_count\":32"
#define ONE(name, tier, num, lba) \
	"{\"name\":\"" name "\",\"tier_name\":\"" tier "\",\"cluster_num\":" num "," V_TO(lba) "}"
#define MANY(name, tier, num, lba) \
	"{\"name\":\"" name "\",\"tier_name\":\"" tier "\",\"clusters\":[{\"cluster_num\":" num "," \
	V_TO(lba) "}]}"
#define FULL_DISK	"32"
#define HAS_ROOM	"256"
	static const struct {
		spdk_rpc_method_handler	handler;
		const char		*params;
		int			error;
	} t[] = {
		{ rpc_bdev_lvol_relocate_cluster, ONE("none", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_cluster, ONE("d0", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_cluster, ONE("lvs/v", "none", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_cluster, ONE("lvs/v", "other", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_relocate_cluster, ONE("lvs/v", "tc", "5", HAS_ROOM), -ENOENT },
		{ rpc_bdev_lvol_relocate_cluster, ONE("lvs/v", "tc", "99", HAS_ROOM), -ENOENT },
		{ rpc_bdev_lvol_relocate_cluster, ONE("lvs/v", "tc", "0", FULL_DISK), -ENOSPC },
		{ rpc_bdev_lvol_relocate_cluster, "{\"name\":\"lvs/v\"}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ rpc_bdev_lvol_relocate_clusters, MANY("none", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_clusters, MANY("d0", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_clusters, MANY("lvs/v", "none", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_relocate_clusters, MANY("lvs/v", "other", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_relocate_clusters, MANY("lvs/v", "tc", "5", HAS_ROOM), -ENOENT },
		{ rpc_bdev_lvol_relocate_clusters, MANY("lvs/v", "tc", "0", FULL_DISK), -ENOSPC },
		{
			rpc_bdev_lvol_relocate_clusters,
			"{\"name\":\"lvs/v\",\"tier_name\":\"tc\",\"clusters\":[]}",
			SPDK_JSONRPC_ERROR_INVALID_PARAMS
		},
		{ rpc_bdev_lvol_remap_cluster, ONE("none", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_cluster, ONE("d0", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_cluster, ONE("lvs/v", "none", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_cluster, ONE("lvs/v", "other", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_remap_cluster, ONE("lvs/v", "tc", "5", HAS_ROOM), -ENOENT },
		/* its disk is well */
		{ rpc_bdev_lvol_remap_cluster, ONE("lvs/v", "tc", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_remap_clusters, MANY("none", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_clusters, MANY("d0", "tc", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_clusters, MANY("lvs/v", "none", "0", HAS_ROOM), -ENODEV },
		{ rpc_bdev_lvol_remap_clusters, MANY("lvs/v", "other", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_remap_clusters, MANY("lvs/v", "tc", "0", HAS_ROOM), -EINVAL },
		{ rpc_bdev_lvol_get_cluster_placement, "{\"name\":\"none\"}", -ENODEV },
		{ rpc_bdev_lvol_get_cluster_placement, "{\"name\":\"d0\"}", -ENODEV },
		{ rpc_bdev_lvol_get_cluster_placement, "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ rpc_bdev_lvol_get_allocated_ranges, "{\"name\":\"none\"}", -ENODEV },
		{ rpc_bdev_lvol_get_allocated_ranges, "{\"name\":\"d0\"}", -ENODEV },
		{ rpc_bdev_lvol_get_allocated_ranges, "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ rpc_bdev_lvol_quiesce, "{\"name\":\"none\"}", -ENODEV },
		{ rpc_bdev_lvol_quiesce, "{\"name\":\"d0\"}", -ENODEV },
		{ rpc_bdev_lvol_quiesce, "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ rpc_bdev_lvol_unquiesce, "{\"name\":\"none\"}", -ENOENT },
		{ rpc_bdev_lvol_unquiesce, "{\"name\":\"lvs/v\"}", -ENOENT },
		{ rpc_bdev_lvol_unquiesce, "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{ rpc_bdev_lvol_inflate_step, "{\"name\":\"none\"}", -ENODEV },
		{ rpc_bdev_lvol_inflate_step, "{\"name\":\"d0\"}", -ENODEV },
		{ rpc_bdev_lvol_inflate_step, "{}", SPDK_JSONRPC_ERROR_INVALID_PARAMS },
		{
			rpc_bdev_lvol_inflate_step, "{\"name\":\"lvs/v\",\"max_clusters\":0}",
			SPDK_JSONRPC_ERROR_INVALID_PARAMS
		},
		/* it has no parent */
		{ rpc_bdev_lvol_inflate_step, "{\"name\":\"lvs/v\",\"decouple\":true}", -EINVAL },
	};
	int rc = -EINPROGRESS;
	uint32_t i;

	stack_setup();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("other", MD, CLUSTER) != NULL);
	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		rpc_start(&g_req, t[i].handler, "%s", t[i].params);
		poll_some_time();
		rc = rpc_end(&g_req);
		CU_ASSERT(rc == t[i].error);
		if (rc != t[i].error) {
			printf("  %s: %d\n", t[i].params, rc);
		}
		/* the volume still runs, and no cluster was kept */
		CU_ASSERT(v_write(i % (4 * CLUSTER), 1, 'A' + i % 26) == 0);
		check_clusters(0);
	}
	CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, 0, 3) == 0);
	check_data();
	rc = -EINPROGRESS;
	CU_ASSERT(vbdev_tier_delete(vbdev_tier_get_by_name("other"), rc_done, &rc) == 0);
	poll_threads();
	CU_ASSERT(rc == 0);
	stack_teardown();
}

/* ── A batch in slices ─────────────────────────────────────────────── */

/* The volume's I/O is held for one slice of a batch: a copy that ends with the slice is its last.
 * One that ends a microsecond before is followed by another. */
static void
test_slice(void)
{
	static const struct {
		uint32_t	copy_us;
		bool		io_first;
	} t[] = { { RPC_BATCH_SLICE_MS * 1000, true }, { RPC_BATCH_SLICE_MS * 1000 - 1, false } };
	uint32_t i;
	int n;

	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		stack_setup();
		CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, 3, 3) == 0);
		g_d[2]->hold = true;
		relocate_batch_start(&g_req);
		poll_threads();
		CU_ASSERT(g_d[2]->held == 1);
		write_start(0, 3 * CLUSTER, 1, 'h');
		poll_threads();
		CU_ASSERT(write_pending(0));

		spdk_delay_us(t[i].copy_us);
		g_d[2]->hold = false;
		ut_disk_release(g_d[2], 0);
		for (n = 0; n < 1000 && write_pending(0); n++) {
			poll_thread_times(0, 1);
			poll_thread_times(1, 1);
		}
		CU_ASSERT(write_end(0) == 0);
		CU_ASSERT(band_of(g_batch[0]) == band(3));
		CU_ASSERT(band_of(g_batch[1]) == band(t[i].io_first ? 2 : 3));
		poll_some_time();
		CU_ASSERT(g_req.error == 0);
		relocate_batch_done(&g_req);
		rpc_end(&g_req);
		check_data();
		stack_teardown();
	}
}

/* ── The map of a volume ───────────────────────────────────────────── */

static struct ut_disk *
map_setup(uint64_t disk_blocks, uint32_t cluster_blocks, uint64_t num_clusters, bool thin)
{
	struct ut_disk *d;

	ut_setup();
	g_shutdown_started = false;
	d = ut_disk_create("d", disk_blocks);
	/* a disk with nothing to flush */
	d->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_FLUSH);
	make_store("d", cluster_blocks, 2);
	make_volume("v", num_clusters, thin);
	return d;
}

static void
map_teardown(struct ut_disk *d)
{
	int rc = -EINPROGRESS;

	vbdev_lvs_unload(vbdev_lvol_store_first()->lvs, rc_done, &rc);
	poll_some_time();
	CU_ASSERT(rc == 0);
	ut_disk_free(d);
	ut_teardown();
}

static void
map_read(spdk_rpc_method_handler handler, const char *from_name, uint64_t from,
	 const char *max_name,
	 uint32_t max)
{
	free(g_req.text);
	rpc_start(&g_req, handler, "{\"name\":\"lvs/v\",\"%s\":%" PRIu64 ",\"%s\":%u}", from_name, from,
		  max_name, max);
	CU_ASSERT(g_req.answers == 1 && g_req.error == 0);
}

static void
read_ranges(uint64_t offset, uint32_t max)
{
	map_read(rpc_bdev_lvol_get_allocated_ranges, "offset_bytes", offset, "max_ranges", max);
}

static void
read_placement(uint64_t start, uint32_t max)
{
	map_read(rpc_bdev_lvol_get_cluster_placement, "start_cluster", start, "max_clusters", max);
}

static bool
range_is(uint32_t n, uint64_t offset, uint64_t length)
{
	return answer_nth(&g_req, "offset_bytes", n) == offset &&
	       answer_nth(&g_req, "length_bytes", n) == length;
}

static void
test_map(void)
{
	const uint64_t size = CLUSTER * UT_BLOCKLEN;
	uint32_t c;

	stack_setup();
	CU_ASSERT(v_write(5 * CLUSTER + 1, 1, 'n') == 0);

	read_ranges(0, 0);
	CU_ASSERT(answer_nth(&g_req, "lvol_size_bytes", 0) == V_CLUSTERS * size);
	CU_ASSERT(answer_nth(&g_req, "cluster_size_bytes", 0) == size);
	CU_ASSERT(answer_nth(&g_req, "io_unit_size_bytes", 0) == UT_BLOCKLEN);
	CU_ASSERT(answer_count(&g_req, "offset_bytes") == 2);
	CU_ASSERT(range_is(0, 0, 4 * size) && range_is(1, 5 * size, size));
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == 0);
	/* from the middle of a cluster, and one range at a time */
	read_ranges(size + UT_BLOCKLEN, 1);
	CU_ASSERT(answer_count(&g_req, "offset_bytes") == 1);
	CU_ASSERT(range_is(0, size + UT_BLOCKLEN, 3 * size - UT_BLOCKLEN));
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == 4 * size);
	read_ranges(4 * size, 1);
	CU_ASSERT(range_is(0, 5 * size, size));
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == 0);
	/* from past the end */
	read_ranges(UINT64_MAX, 1);
	CU_ASSERT(answer_count(&g_req, "offset_bytes") == 0);
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == 0);

	read_placement(0, 0);
	CU_ASSERT(answer_nth(&g_req, "num_clusters", 0) == V_CLUSTERS);
	CU_ASSERT(answer_nth(&g_req, "num_lost_clusters", 0) == 0);
	CU_ASSERT(answer_count(&g_req, "index") == 5);
	for (c = 0; c < 5; c++) {
		CU_ASSERT(answer_nth(&g_req, "index", c) == (c < 4 ? c : 5));
		CU_ASSERT(answer_nth(&g_req, "lba", c) ==
			  spdk_blob_get_cluster_lba(v_blob(), c < 4 ? c : 5));
	}
	CU_ASSERT(answer_nth(&g_req, "next_cursor", 0) == 0);
	read_placement(2, 2);
	CU_ASSERT(answer_count(&g_req, "index") == 2 && answer_nth(&g_req, "index", 1) == 3);
	CU_ASSERT(answer_nth(&g_req, "next_cursor", 0) == 4);
	rpc_end(&g_req);

	/* a cluster that left a dead disk says that it holds nothing yet */
	lose_disk();
	CU_ASSERT(move(rpc_bdev_lvol_remap_cluster, 1, 3) == 0);
	read_placement(0, 0);
	CU_ASSERT(answer_nth(&g_req, "num_lost_clusters", 0) == 1);
	CU_ASSERT(answer_count(&g_req, "lost") == 1);
	CU_ASSERT(v_write(CLUSTER, CLUSTER, 'w') == 0);
	read_placement(0, 0);
	CU_ASSERT(answer_count(&g_req, "lost") == 0);
	check_data();
	rpc_end(&g_req);
	ut_disk_plug(g_d[2]);
	stack_teardown();
}

/* No call reads more than so many entries of the map, whatever it finds there. */
static void
test_map_of_a_sparse_volume(void)
{
	const uint64_t size = CLUSTER * UT_BLOCKLEN, last = RPC_PLACEMENT_SCAN_BUDGET - 1;
	struct ut_disk *d = map_setup(4096, CLUSTER, last + 100, true);
	struct ut_host h;

	SPDK_STATIC_ASSERT(RPC_PLACEMENT_SCAN_BUDGET == RPC_RANGES_SCAN_BUDGET, "one test for both");
	ut_host_open(&h, "lvs/v", true);
	CU_ASSERT(ut_host_write(&h, last * CLUSTER, 1, 'x') == 0);
	CU_ASSERT(ut_host_write(&h, (last + 1) * CLUSTER, 1, 'y') == 0);
	ut_host_close(&h);

	read_placement(0, 0);
	CU_ASSERT(answer_count(&g_req, "index") == 1 && answer_nth(&g_req, "index", 0) == last);
	CU_ASSERT(answer_nth(&g_req, "next_cursor", 0) == last + 1);
	read_placement(last + 1, 0);
	CU_ASSERT(answer_count(&g_req, "index") == 1 && answer_nth(&g_req, "index", 0) == last + 1);
	CU_ASSERT(answer_nth(&g_req, "next_cursor", 0) == 0);

	read_ranges(0, 0);
	CU_ASSERT(answer_count(&g_req, "offset_bytes") == 1 && range_is(0, last * size, size));
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == (last + 1) * size);
	read_ranges((last + 1) * size, 0);
	CU_ASSERT(answer_count(&g_req, "offset_bytes") == 1 && range_is(0, (last + 1) * size, size));
	CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) == 0);
	rpc_end(&g_req);
	map_teardown(d);
}

/* Nor does an answer grow with what is asked. */
static void
test_map_of_a_full_volume(void)
{
	static const struct {
		uint32_t	asked;
		uint32_t	given;
	} t[] = {
		{ 0, 4096 }, { 1, 1 }, { 4097, 4097 }, { 16384, 16384 }, { 16385, 16384 },
		{ UINT32_MAX, 16384 }
	};
	const uint32_t num_clusters = 2 * 16384 + 10;
	struct ut_disk *d = map_setup(num_clusters + 2000, 1, num_clusters, false);
	uint64_t *clusters = v_blob()->active.clusters;
	uint64_t *map = calloc(num_clusters, sizeof(*map));
	uint32_t i, c;

	SPDK_CU_ASSERT_FATAL(map != NULL);
	memcpy(map, clusters, num_clusters * sizeof(*map));
	/* a disk that does not flush has no volume that does */
	CU_ASSERT(!spdk_bdev_io_type_supported(spdk_bdev_get_by_name("lvs/v"),
					       SPDK_BDEV_IO_TYPE_FLUSH));
	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		read_placement(3, t[i].asked);
		CU_ASSERT(answer_count(&g_req, "index") == t[i].given);
		CU_ASSERT(answer_nth(&g_req, "next_cursor", 0) == 3 + t[i].given);
	}
	/* a hole after every cluster */
	for (c = 1; c < num_clusters; c += 2) {
		clusters[c] = 0;
	}
	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		read_ranges(0, t[i].asked);
		CU_ASSERT(answer_count(&g_req, "offset_bytes") == t[i].given);
		CU_ASSERT(answer_nth(&g_req, "next_offset_bytes", 0) ==
			  (2 * (uint64_t)t[i].given - 1) * UT_BLOCKLEN);
	}
	memcpy(clusters, map, num_clusters * sizeof(*map));
	free(map);
	rpc_end(&g_req);
	map_teardown(d);
}

/* ── Trims ─────────────────────────────────────────────────────────── */

static uint32_t g_trimmed;

static void
trim_done(struct spdk_bdev_io *io, bool success, void *ctx)
{
	int sct, sc;

	spdk_bdev_io_get_nvme_status(io, &g_trimmed, &sct, &sc);
	ut_host_done(io, success, ctx);
}

/* The blocks of the volume read as c, but the three clusters in the middle, which read as trimmed */
static bool
volume_reads(struct ut_host *h, uint8_t c, uint8_t trimmed)
{
	uint64_t b;

	if (ut_host_read(h, 0, 5 * 4) != 0) {
		return false;
	}
	for (b = 0; b < 5 * 4; b++) {
		if (!block_is(h->buf + b * UT_BLOCKLEN, b / 4 >= 1 && b / 4 <= 3 ? trimmed : c)) {
			return false;
		}
	}
	return true;
}

static uint32_t
volume_trim(struct ut_host *h, uint64_t lba, uint64_t n)
{
	h->outstanding++;
	h->last_status = -EINPROGRESS;
	CU_ASSERT(spdk_bdev_unmap_blocks(h->desc, h->ch, lba, n, trim_done, h) == 0);
	poll_some_time();
	CU_ASSERT(h->last_status == 0);
	return g_trimmed;
}

/* What a volume reads as after a trim does not hang on what its disk makes of one: zeroes where whole
 * clusters were trimmed, or as before with a snapshot, and as before in what is left of a cluster. */
static void
test_trim(void)
{
	struct ut_host h = {};
	struct ut_disk *d;
	bool disk_trims;
	uint64_t free_clusters;
	int rc;

	for (disk_trims = false;; disk_trims = true) {
		d = map_setup(4000, 4, 5, true);
		if (!disk_trims) {
			d->bdev.io_type_supported &= ~(1u << SPDK_BDEV_IO_TYPE_UNMAP);
		}
		ut_host_open(&h, "lvs/v", true);
		CU_ASSERT(ut_host_write(&h, 0, 5 * 4, 'a') == 0);
		free_clusters = spdk_bs_free_cluster_count(store());
		CU_ASSERT(volume_trim(&h, 1, 6) == SPDK_BDEV_UNMAP_KEPT);
		CU_ASSERT(volume_reads(&h, 'a', 'a'));
		CU_ASSERT(volume_trim(&h, 3, 14) == 4);
		CU_ASSERT(volume_reads(&h, 'a', 0));
		CU_ASSERT(spdk_bs_free_cluster_count(store()) == free_clusters + 3);

		/* something holds the clusters of the volume */
		CU_ASSERT(ut_host_write(&h, 0, 5 * 4, 'b') == 0);
		CU_ASSERT(spdk_blob_relocate_begin(v_blob()) == 0);
		CU_ASSERT(volume_trim(&h, 3, 14) == 4);
		CU_ASSERT(volume_reads(&h, 'b', 0));
		CU_ASSERT(spdk_bs_free_cluster_count(store()) == free_clusters);
		spdk_blob_relocate_end(v_blob());

		CU_ASSERT(ut_host_write(&h, 0, 5 * 4, 'c') == 0);
		rc = -EINPROGRESS;
		vbdev_lvol_create_snapshot(volume("lvs/v"), "s", lvol_made, &rc);
		poll_some_time();
		CU_ASSERT(rc == 0);
		CU_ASSERT(volume_trim(&h, 3, 14) == SPDK_BDEV_UNMAP_KEPT);
		CU_ASSERT(volume_reads(&h, 'c', 'c'));
		CU_ASSERT(ut_host_write(&h, 0, 5 * 4, 'd') == 0);
		CU_ASSERT(volume_trim(&h, 3, 14) == SPDK_BDEV_UNMAP_KEPT);
		CU_ASSERT(volume_reads(&h, 'd', 'd'));

		ut_host_close(&h);
		map_teardown(d);
		if (disk_trims) {
			break;
		}
	}
}

/* ── What the tier asks the store ──────────────────────────────────── */

/* As bdev_tier_get_bands does it, UINT64_MAX when there is nobody to ask. */
static uint64_t
band_usage(uint32_t id)
{
	uint64_t used = 0;

	if (tc() == NULL || tc()->usage_fn == NULL) {
		return UINT64_MAX;
	}
	CU_ASSERT(tc()->usage_fn(tc()->usage_ctx, band(id)->lba_start, band(id)->num_blocks,
				 &used) == 0);
	return used;
}

/* While the store goes, bdev_tier_get_bands may come at any moment. */
static void
ask_until(const bool *over, const int *rc)
{
	int i;

	for (i = 0; i < 20000 && !(over != NULL ? *over : *rc != -EINPROGRESS); i++) {
		band_usage(2);
		poll_thread_times(0, 1);
		poll_thread_times(1, 1);
		spdk_delay_us(10);
	}
	CU_ASSERT(over != NULL ? *over : *rc == 0);
	CU_ASSERT(band_usage(2) == UINT64_MAX);
}

enum store_end { STORE_UNLOADED, STORE_DESTROYED, TARGET_STOPPED, TARGET_STOPPED_AT_ONCE };

static void
test_band_usage(void)
{
	enum store_end end;
	struct spdk_lvol_store *lvs;
	int i, rc;

	for (end = STORE_UNLOADED; end <= TARGET_STOPPED_AT_ONCE; end++) {
		stack_setup();
		CU_ASSERT(band_usage(0) == FULL_CLUSTERS * CLUSTER);
		CU_ASSERT(band_usage(1) == FULL_CLUSTERS * CLUSTER);
		CU_ASSERT(band_usage(2) == 4 * CLUSTER && band_usage(3) == 0);
		CU_ASSERT(move(rpc_bdev_lvol_relocate_cluster, 2, 3) == 0);
		CU_ASSERT(band_usage(2) == 3 * CLUSTER && band_usage(3) == CLUSTER);
		CU_ASSERT(ut_host_flush(&g_w[0].h, 0, V_BLOCKS) == 0);
		power_cycle(0xf);
		CU_ASSERT(band_usage(2) == 3 * CLUSTER && band_usage(3) == CLUSTER);

		hosts_close();
		lvs = vbdev_lvol_store_first()->lvs;
		rc = -EINPROGRESS;
		g_stopped = false;
		switch (end) {
		case STORE_UNLOADED:
			vbdev_lvs_unload(lvs, rc_done, &rc);
			ask_until(NULL, &rc);
			break;
		case STORE_DESTROYED:
			vbdev_lvs_destruct(lvs, rc_done, &rc);
			ask_until(NULL, &rc);
			break;
		case TARGET_STOPPED:
			/* the volumes go one after the other, and the store with the last */
			g_stop_by_test = true;
			vbdev_lvs_fini_start();
			CU_ASSERT(g_stopped && band_usage(2) != UINT64_MAX);
			spdk_bdev_unregister(spdk_bdev_get_by_name("lvs/f"), NULL, NULL);
			poll_threads();
			CU_ASSERT(band_usage(2) != UINT64_MAX);
			spdk_bdev_unregister(spdk_bdev_get_by_name("lvs/v"), rc_done, &rc);
			ask_until(NULL, &rc);
			break;
		case TARGET_STOPPED_AT_ONCE:
			/* there is no volume left */
			for (i = 0; i < 2; i++) {
				rc = -EINPROGRESS;
				vbdev_lvol_destroy(volume(i == 0 ? "lvs/f" : "lvs/v"), rc_done, &rc);
				poll_threads();
				CU_ASSERT(rc == 0);
			}
			CU_ASSERT(band_usage(0) == 0 && band_usage(2) == 0 && band_usage(3) == 0);
			g_stop_by_test = true;
			vbdev_lvs_fini_start();
			ask_until(&g_stopped, NULL);
			break;
		}
		g_stop_by_test = false;
		CU_ASSERT(vbdev_lvol_store_first() == NULL);
		rc = -EINPROGRESS;
		CU_ASSERT(vbdev_tier_delete(tc(), rc_done, &rc) == 0);
		poll_some_time();
		CU_ASSERT(rc == 0);
		for (i = 0; i < NUM_DISKS; i++) {
			ut_disk_free(g_d[i]);
		}
		ut_teardown();
	}
}

/* The usage of a band is counted in whole clusters: a tier whose bands do not end with one is not
 * told a number that is wrong. */
static void
test_band_usage_needs_whole_clusters(void)
{
	static const struct {
		uint32_t	tier_grain;
		uint32_t	cluster;
		bool		known;
	} t[] = {
		{ 0, 16, false }, { 1, 1, false }, { 8, 16, false }, { 16, 12, false }, { 16, 16, true },
		{ 32, 16, true }, { 16, 1, true }
	};
	uint32_t i;
	int d, rc;

	for (i = 0; i < SPDK_COUNTOF(t); i++) {
		make_tier(MD, t[i].tier_grain);
		make_store("tc", t[i].cluster, 100 / (CLUSTER / t[i].cluster));
		CU_ASSERT((tc()->usage_fn != NULL) == t[i].known);
		rc = -EINPROGRESS;
		CU_ASSERT(vbdev_tier_delete(tc(), rc_done, &rc) == 0);
		poll_some_time();
		CU_ASSERT(rc == 0);
		for (d = 0; d < NUM_DISKS; d++) {
			ut_disk_free(g_d[d]);
		}
		ut_teardown();
	}
}

/* ── A volume deleted while its host still has it open ─────────────── */

/* The volume goes with its last host: an RPC that holds it by then ends first, or is refused. */
static void
test_deleted_under_an_rpc(void)
{
	static const struct {
		const char	*name;
		void		(*start)(struct spdk_jsonrpc_request *req);
		/* whose I/O the RPC waits for: the volume's, or that of the metadata */
		int		disk;
	} t[] = {
		{ "relocate", relocate_start, 2 }, { "relocate batch", relocate_batch_start, 2 },
		{ "quiesce", quiesce_start, 2 }, { "inflate", inflate_start, 0 },
	};
	struct ut_disk *held;
	const char *only = getenv("UT_ACT");
	bool before;
	uint32_t i;
	int rc;

	for (i = 0; i < 2 * SPDK_COUNTOF(t); i++) {
		if (only != NULL && strcmp(only, t[i / 2].name) != 0) {
			continue;
		}
		before = i % 2;
		stack_setup();
		rc = -EINPROGRESS;
		held = g_d[t[i / 2].disk];
		held->hold = true;
		if (before) {
			t[i / 2].start(&g_req);
			poll_threads();
		}
		vbdev_lvol_destroy(volume("lvs/v"), rc_done, &rc);
		poll_threads();
		CU_ASSERT(rc == -EINPROGRESS);
		if (!before) {
			t[i / 2].start(&g_req);
			poll_threads();
		}
		hosts_close();
		held->hold = false;
		ut_disk_release(held, 0);
		poll_some_time();
		poll_some_time();
		rpc_end(&g_req);
		CU_ASSERT(rc == 0);
		CU_ASSERT(spdk_bdev_get_by_name("lvs/v") == NULL);
		CU_ASSERT(spdk_bs_free_cluster_count(store()) == g_base_free);
		make_volume("v", V_CLUSTERS, true);
		hosts_open();
		stack_teardown();
	}
}

/* ── A disk that refuses the deletion of a volume ──────────────────── */

/* A store is found again on a disk of 1 MiB at least, the default size of a cluster */
#define PLAIN_CLUSTERS	16

/* A store on one disk: v is a clone of its snapshot s, and w is beside them. */
static void
plain_setup(void)
{
	int rc = -EINPROGRESS;

	ut_setup();
	g_shutdown_started = false;
	g_d[0] = ut_disk_create("d0", (PLAIN_CLUSTERS + 4) * CLUSTER);
	ut_disk_faulty(g_d[0]);
	make_store("d0", CLUSTER, 100);
	g_base_free = spdk_bs_free_cluster_count(store());
	make_volume("v", 2, false);
	vbdev_lvol_create_snapshot(volume("lvs/v"), "s", lvol_made, &rc);
	poll_some_time();
	SPDK_CU_ASSERT_FATAL(rc == 0);
	make_volume("w", 1, false);
}

static void
plain_teardown(void)
{
	int rc = -EINPROGRESS;

	if (vbdev_lvol_store_first() != NULL) {
		vbdev_lvs_unload(vbdev_lvol_store_first()->lvs, rc_done, &rc);
		poll_some_time();
		CU_ASSERT(rc == 0);
	}
	CU_ASSERT(vbdev_lvol_store_first() == NULL);
	ut_disk_free(g_d[0]);
	ut_teardown();
}

/* The volumes the store lists, and those of them whose deletion failed */
static void
check_listed(uint32_t num, uint32_t num_failed)
{
	rpc_start(&g_req, rpc_bdev_lvol_get_lvols, "{\"lvs_name\":\"lvs\"}");
	CU_ASSERT(answer_count(&g_req, "alias") == num);
	CU_ASSERT(answer_count(&g_req, "delete_failed") == num_failed);
	CU_ASSERT(answer_count(&g_req, "is_snapshot") == num - num_failed);
	CU_ASSERT(rpc_end(&g_req) == 0);
}

static int
delete_volume(const char *name)
{
	rpc_start(&g_req, rpc_bdev_lvol_delete, "{\"name\":\"lvs/%s\"}", name);
	poll_some_time();
	return rpc_end(&g_req);
}

/* The volume stays, without a bdev, until it can be deleted: asked again by the same name. Its
 * snapshot, asked for meanwhile, goes or stays likewise. */
static bool g_dirty;

static void
run_delete(void)
{
	int rc, rc_snapshot;

	plain_setup();
	if (g_dirty) {
		/* a write of its metadata failed: the close has it to do again */
		v_blob()->state = SPDK_BLOB_STATE_DIRTY;
	}
	ut_faults_on();
	rc = delete_volume("v");
	ut_faults_off();
	poll_some_time();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	CU_ASSERT(spdk_bdev_get_by_name("lvs/v") == NULL);
	check_listed(rc == 0 ? 2 : 3, rc != 0);
	rc_snapshot = delete_volume("s");
	CU_ASSERT(rc_snapshot == 0 || rc != 0);
	check_listed(1 + (rc != 0) + (rc_snapshot != 0), (rc != 0) + (rc_snapshot != 0));
	CU_ASSERT(delete_volume("v") == (rc != 0 ? 0 : -ENODEV));
	CU_ASSERT(delete_volume("s") == (rc_snapshot != 0 ? 0 : -ENODEV));
	check_listed(1, 0);
	make_volume("v", 1, false);
	plain_teardown();
}

/* The store goes, or is unloaded, with a volume that could not be deleted. */
static bool g_unloaded;

static void
run_delete_store(void)
{
	struct spdk_lvol_store *lvs;
	int rc = -EINPROGRESS;

	plain_setup();
	lvs = vbdev_lvol_store_first()->lvs;
	ut_faults_on();
	if (g_unloaded) {
		(void)delete_volume("w");
		vbdev_lvs_unload(lvs, rc_done, &rc);
	} else {
		vbdev_lvs_destruct(lvs, rc_done, &rc);
	}
	poll_some_time();
	ut_faults_off();
	poll_some_time();
	CU_ASSERT(rc == 0 || (rc != -EINPROGRESS && ut_fault_fired()));
	CU_ASSERT(spdk_bdev_get_by_name("lvs/v") == NULL && spdk_bdev_get_by_name("lvs/w") == NULL);
	plain_teardown();
}

static void
test_delete_refused(void)
{
	int i;

	for (i = 0; i < 2; i++) {
		g_dirty = i;
		printf("delete: %" PRIu64 " faults\n", ut_each_fault(run_delete));
	}
	g_unloaded = false;
	printf("delete the store: %" PRIu64 " faults\n", ut_each_fault(run_delete_store));
	g_unloaded = true;
	printf("delete, unload: %" PRIu64 " faults\n", ut_each_fault(run_delete_store));
}

/* ── A store that goes under a deletion ────────────────────────────── */

enum way_to_go { DESTROYED, UNLOADED, DISK_PULLED, STOPPED, NUM_WAYS };

/* After spdk_bdev_finish(): what the disk holds is all that the next target has. */
static void
target_starts_again(void)
{
	bool iobuf_done = false;
	int rc = -EINPROGRESS;

	g_shutdown_started = false;
	spdk_iobuf_finish(ut_flag_done, &iobuf_done);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(iobuf_done && spdk_iobuf_initialize() == 0);
	spdk_bdev_initialize(ut_bdev_init_done, &rc);
	poll_threads();
	SPDK_CU_ASSERT_FATAL(rc == 0);
}

/* A deletion, or two, is under way for this many steps when the store goes. The store waits for it:
 * the deletion succeeds, and what the disk holds is what it holds without a race. Returns whether
 * the deletion was over. */
static bool
store_goes(enum way_to_go way, bool alone, bool two, int steps)
{
	const struct spdk_bs_super_block *super;
	int rc = -EINPROGRESS, rc_v = -EINPROGRESS, rc_w = -EINPROGRESS, i;
	bool stopped = false, over;

	plain_setup();
	if (alone) {
		CU_ASSERT(delete_volume("s") == 0 && delete_volume("w") == 0);
	}
	vbdev_lvol_destroy(volume("lvs/v"), rc_done, &rc_v);
	if (two) {
		vbdev_lvol_destroy(volume("lvs/w"), rc_done, &rc_w);
	}
	for (i = 0; i < steps; i++) {
		poll_thread_times(0, 1);
		poll_thread_times(1, 1);
	}
	over = rc_v != -EINPROGRESS && (!two || rc_w != -EINPROGRESS);

	switch (way) {
	case DESTROYED:
		vbdev_lvs_destruct(vbdev_lvol_store_first()->lvs, rc_done, &rc);
		break;
	case UNLOADED:
		vbdev_lvs_unload(vbdev_lvol_store_first()->lvs, rc_done, &rc);
		break;
	case DISK_PULLED:
		spdk_bdev_unregister(&g_d[0]->bdev, rc_done, &rc);
		break;
	default:
		spdk_bdev_finish(ut_flag_done, &stopped);
		break;
	}
	poll_some_time();
	CU_ASSERT(rc_v == 0 && (!two || rc_w == 0));
	CU_ASSERT(vbdev_lvol_store_first() == NULL);
	super = (const struct spdk_bs_super_block *)g_d[0]->data;
	CU_ASSERT(way == DESTROYED || super->clean == 1);
	CU_ASSERT(rc == 0 || way == STOPPED);
	if (way == STOPPED) {
		SPDK_CU_ASSERT_FATAL(stopped);
		target_starts_again();
	}
	if (way == DESTROYED || way == UNLOADED) {
		ut_disk_unplug(g_d[0]);
	} else {
		spdk_io_device_unregister(g_d[0], NULL);
		poll_threads();
	}
	ut_disk_plug(g_d[0]);
	ut_disk_faulty(g_d[0]);
	poll_some_time();
	CU_ASSERT(spdk_bdev_get_by_name("lvs/v") == NULL);
	if (way == DESTROYED) {
		CU_ASSERT(vbdev_lvol_store_first() == NULL);
	} else {
		SPDK_CU_ASSERT_FATAL(vbdev_lvol_store_first() != NULL);
		CU_ASSERT((spdk_bdev_get_by_name("lvs/s") == NULL) == alone);
		CU_ASSERT((spdk_bdev_get_by_name("lvs/w") == NULL) == (alone || two));
		CU_ASSERT(spdk_bs_free_cluster_count(store()) ==
			  g_base_free - (alone ? 0 : 2) - (alone || two ? 0 : 1));
	}
	plain_teardown();
	return over;
}

static void
test_store_goes_under_a_deletion(void)
{
	static const char *const ways[] = { "destroyed", "unloaded", "unplugged", "stopped" };
	static const char *const what[] = { "a deletion", "that of its only volume", "two" };
	const char *only = getenv("UT_ACT");
	unsigned int failures;
	enum way_to_go way;
	int volumes, steps;
	bool over;

	for (way = 0; way < NUM_WAYS; way++) {
		for (volumes = 0; volumes < 3; volumes++) {
			if (only != NULL && atoi(only) != 10 * way + volumes) {
				continue;
			}
			for (steps = 0, over = false; !over; steps++) {
				failures = CU_get_number_of_failures();
				over = store_goes(way, volumes == 1, volumes == 2, steps);
				if (CU_get_number_of_failures() != failures) {
					printf("\n  the store is %s at the step %d of %s\n", ways[way],
					       steps, what[volumes]);
				}
			}
			CU_ASSERT(steps > 3);
		}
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
	CU_pSuite suite;
	unsigned int num_failures;

	g_ut_faults.files = g_scope;
	ut_faults_fork_only();

	CU_initialize_registry();
	suite = CU_add_suite("lvol_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_refusals);
	CU_ADD_TEST(suite, test_slice);
	CU_ADD_TEST(suite, test_map);
	CU_ADD_TEST(suite, test_map_of_a_sparse_volume);
	CU_ADD_TEST(suite, test_map_of_a_full_volume);
	CU_ADD_TEST(suite, test_trim);
	CU_ADD_TEST(suite, test_band_usage);
	CU_ADD_TEST(suite, test_band_usage_needs_whole_clusters);
	CU_ADD_TEST(suite, test_deleted_under_an_rpc);
	CU_ADD_TEST(suite, test_delete_refused);
	CU_ADD_TEST(suite, test_store_goes_under_a_deletion);
	CU_ADD_TEST(suite, test_acts);
	CU_ADD_TEST(suite, test_flush);
	CU_ADD_TEST(suite, test_no_site_missed);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
