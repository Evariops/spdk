/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Every allocation, submission and disk I/O of the tier module, superblock included, failed in
 * its turn. After each: the same acts succeed; or the power is cut and the composite is put
 * together again, from all its disks and without each of them; or its disks are pulled. What it
 * then gives back is what it acknowledged, or it refuses: never an older content. */

#include "spdk/stdinc.h"

/* What the module's last dump wrote: "name=value " for each value. */
static char g_json[2048];

static int __attribute__((format(printf, 2, 3)))
ut_json_record(const char *name, const char *fmt, ...)
{
	size_t len = strlen(g_json);
	va_list ap;

	len += snprintf(g_json + len, sizeof(g_json) - len, "%s=", name);
	va_start(ap, fmt);
	len += vsnprintf(g_json + len, sizeof(g_json) - len, fmt, ap);
	va_end(ap);
	snprintf(g_json + len, sizeof(g_json) - len, " ");
	return 0;
}

/* The composites, disks and hosts of the module's own suite */
int upstream_main(int argc, char **argv);
#define main upstream_main
#include "bdev/tier/ut/vbdev_tier_ut.c"
#undef main

#include "../ut_faults.h"
#include "../ut_faults_end.h"
#include "../ut_faulty_disk.h"

static const char *const g_scope[] = {
	"tier/vbdev_tier.c", "tier/vbdev_tier_sb.c", "ut_faulty_disk.h", NULL
};

/* ── What the host wrote ───────────────────────────────────────────── */

/* A block, written over and over with the next character: what is read is never older than what
 * was acknowledged, nor newer than what was written. */
struct spot {
	uint64_t	lba;
	uint32_t	band;
	uint8_t		written;
	uint8_t		acked;
	uint8_t		flushed;
};

/* The metadata: on bands 0 and 1 */
#define MIRRORS		UINT32_MAX

enum { MD_FIRST, MD_LAST, DATA_0, DATA_1, DATA_2, DATA_3, NUM_SPOTS };

static struct spot g_spots[NUM_SPOTS];

/* A second host, on the other thread: the metadata is written from there. */
static struct ut_host g_other;

static uint32_t g_plugged;
#define ALL_DISKS	0xfu

/* A retirement of band 2 was acknowledged. */
static bool g_retired;

static bool
is_active(uint32_t band)
{
	return band_state(band) == TIER_BAND_ACTIVE;
}

static int
put(int i)
{
	struct spot *s = &g_spots[i];
	int rc;

	s->written++;
	set_thread(s->band == MIRRORS ? 1 : 0);
	rc = ut_host_write(s->band == MIRRORS ? &g_other : &g_host, s->lba, 1, s->written);
	set_thread(0);
	/* answered, one way or the other */
	SPDK_CU_ASSERT_FATAL(g_other.outstanding == 0 && g_host.outstanding == 0);
	if (rc == 0) {
		s->acked = s->written;
	}
	return rc;
}

static int
flush(void)
{
	int i, rc;

	rc = ut_host_flush(&g_host, 0, spdk_bdev_get_num_blocks(&tc()->bdev));
	for (i = 0; rc == 0 && i < NUM_SPOTS; i++) {
		/* the flush of a band that is down is a no-op, by design */
		if (g_spots[i].band == MIRRORS || is_active(g_spots[i].band)) {
			g_spots[i].flushed = g_spots[i].acked;
		}
	}
	return rc;
}

static void
hosts_open(void)
{
	if (g_host.desc == NULL) {
		ut_host_open(&g_host, "tc", true);
	}
	set_thread(1);
	ut_host_open(&g_other, "tc", true);
	set_thread(0);
}

static void
other_close(void)
{
	set_thread(1);
	ut_host_close(&g_other);
	memset(&g_other, 0, sizeof(g_other));
	set_thread(0);
}

static void
stop(void)
{
	other_close();
	tier_stop(false);
}

static void
faulty_disks(void)
{
	int i;

	for (i = 0; i < NUM_DISKS; i++) {
		ut_disk_faulty(g_d[i]);
	}
	g_plugged = ALL_DISKS;
	g_retired = false;
}

/* Four bands, every spot written and flushed */
static void
faults_setup(void)
{
	static const struct spot spots[NUM_SPOTS] = {
		{ 0, MIRRORS }, { MD - 1, MIRRORS }, { BAND0, 0 }, { BAND1 + 5, 1 }, { BAND2, 2 },
		{ BAND3 + PLAIN_BAND - 1, 3 },
	};
	int i;

	tier_setup(NUM_DISKS);
	faulty_disks();
	hosts_open();
	for (i = 0; i < NUM_SPOTS; i++) {
		g_spots[i] = spots[i];
		g_spots[i].written = '0';
		SPDK_CU_ASSERT_FATAL(put(i) == 0);
	}
	SPDK_CU_ASSERT_FATAL(flush() == 0);
}

/* With only the bdev layer short of bdev_ios, nothing fails: the module waits for one. */
static bool
only_short_of_bdev_ios(void)
{
	return ut_fault_fired() && g_ut_faults.mode == UT_FAULT_ONCE &&
	       strncmp(g_ut_faults.last->what, "spdk_bdev_", 10) == 0 &&
	       strstr(g_ut_faults.last->what, "_blocks") != NULL;
}

/* ── What must hold after a fault ──────────────────────────────────── */

/* The same metadata on the two mirrors, when both serve. */
static void
check_mirrors(void)
{
	if (is_active(0) && is_active(1)) {
		CU_ASSERT(memcmp(g_d[0]->data + SB * UT_BLOCKLEN, g_d[1]->data + SB * UT_BLOCKLEN,
				 MD * UT_BLOCKLEN) == 0);
	}
}

/* Reads every spot. After a power cut, only what was flushed is due. */
static void
check_reads(uint32_t disks, bool cut)
{
	const struct spot *s;
	uint8_t c;

	for (s = g_spots; s < &g_spots[NUM_SPOTS]; s++) {
		if (ut_host_read(&g_host, s->lba, 1) != 0) {
			/* only without the disk that has it */
			CU_ASSERT(s->band == MIRRORS ? (disks & 0x3) != 0x3 : !is_active(s->band));
			continue;
		}
		c = g_host.buf[0];
		CU_ASSERT(memcmp(g_host.buf, g_host.buf + 1, UT_BLOCKLEN - 1) == 0);
		CU_ASSERT(c >= (cut ? s->flushed : s->acked) && c <= s->written);
	}
}

/* The same acts again, without a fault. */
static void
check_works(void)
{
	bool mirror = is_active(0) || is_active(1);
	uint32_t band;
	int i;

	for (band = 0; band < 2 && mirror; band++) {
		if (!is_active(band) && (g_plugged & (1u << band))) {
			CU_ASSERT(resync_md(band) == 0);
			CU_ASSERT(is_active(band));
		}
	}
	for (i = 0; i < NUM_SPOTS; i++) {
		CU_ASSERT((put(i) == 0) == (g_spots[i].band == MIRRORS ? mirror :
					    is_active(g_spots[i].band)));
	}
	CU_ASSERT((flush() == 0) == mirror);
	check_mirrors();
	check_reads(g_plugged, false);
}

/* The process dies, with the power or not, and the control plane puts the composite together
 * again: from every disk, and, without_each, without each of them. */
static void
check_restarts(bool without_each)
{
	static uint8_t *saved[NUM_DISKS][2];
	const size_t size = DISK_BLOCKS * UT_BLOCKLEN;
	const struct tier_sb_band *e;
	uint32_t disks;
	int absent, cut, i, rc;

	stop();
	for (i = 0; i < NUM_DISKS; i++) {
		saved[i][0] = g_d[i]->data;
		saved[i][1] = g_d[i]->durable;
		g_d[i]->data = malloc(size);
		g_d[i]->durable = malloc(size);
		SPDK_CU_ASSERT_FATAL(g_d[i]->data != NULL && g_d[i]->durable != NULL);
	}
	for (absent = NUM_DISKS; absent >= (without_each ? 0 : NUM_DISKS); absent--) {
		disks = ALL_DISKS & ~(1u << absent);
		for (cut = 0; cut < 2; cut++) {
			for (i = 0; i < NUM_DISKS; i++) {
				memcpy(g_d[i]->data, saved[i][cut], size);
				memcpy(g_d[i]->durable, saved[i][1], size);
			}
			e = sb_band(best_sb(disks), 2);
			/* the second time, every disk is declared good */
			rc = tier_assemble_as(disks, cut ? disks : 0);
			if (rc == 0) {
				ut_host_open(&g_host, "tc", true);
				check_reads(disks, cut);
				CU_ASSERT(!g_retired || band_state(2) == TIER_BAND_RETIRED);
				tier_stop(false);
			} else {
				/* but a retired band is not */
				CU_ASSERT(rc == -EPROTO && cut && (disks & 0x4) &&
					  e->state == TIER_BAND_RETIRED);
				CU_ASSERT(tier_delete() == 0);
			}
		}
	}
	for (i = 0; i < NUM_DISKS; i++) {
		free(g_d[i]->data);
		free(g_d[i]->durable);
		g_d[i]->data = saved[i][0];
		g_d[i]->durable = saved[i][1];
	}
	/* and goes on from there */
	SPDK_CU_ASSERT_FATAL(tier_assemble(ALL_DISKS) == 0);
	hosts_open();
	check_works();
}

/* Pulls a disk: whatever failed before or meanwhile, nobody keeps it from going. */
static void
pull(int disk)
{
	int rc = -EINPROGRESS;

	spdk_bdev_unregister(&g_d[disk]->bdev, done_cb, &rc);
	poll_threads();
	g_plugged &= ~(1u << disk);
	SPDK_CU_ASSERT_FATAL(rc == 0);
	CU_ASSERT(g_d[disk]->channels == 0);
	CU_ASSERT(band_state(disk) != TIER_BAND_ACTIVE);
}

static void
plug_all(void)
{
	int i;

	for (i = 0; i < NUM_DISKS; i++) {
		if (!(g_plugged & (1u << i))) {
			spdk_io_device_unregister(g_d[i], NULL);
			poll_threads();
			ut_disk_plug(g_d[i]);
			ut_disk_faulty(g_d[i]);
			g_plugged |= 1u << i;
		}
	}
}

static enum { WORKS, RESTARTS, PULLED, NUM_AFTERMATHS } g_aftermath;

static void
aftermath(void)
{
	bool good = is_active(0);
	int i;

	check_mirrors();
	check_reads(g_plugged, false);
	switch (g_aftermath) {
	case WORKS:
		check_works();
		break;
	case RESTARTS:
		plug_all();
		check_restarts(true);
		break;
	default:
		for (i = 1; i < NUM_DISKS; i++) {
			if (g_plugged & (1u << i)) {
				pull(i);
			}
		}
		check_reads(g_plugged, false);
		CU_ASSERT((put(DATA_0) == 0) == good);
		CU_ASSERT((put(MD_FIRST) == 0) == good);
		break;
	}
	other_close();
	plug_all();
	tier_teardown();
}

static void
each_fault(void (*run)(void))
{
	for (g_aftermath = 0; g_aftermath < NUM_AFTERMATHS; g_aftermath++) {
		CU_ASSERT(ut_each_fault(run) > 0);
	}
}

/* The same, for what writes no superblock */
static void
each_fault_but_restarts(void (*run)(void))
{
	g_aftermath = WORKS;
	CU_ASSERT(ut_each_fault(run) > 0);
	g_aftermath = PULLED;
	CU_ASSERT(ut_each_fault(run) > 0);
}

/* ── Creation and assembly ─────────────────────────────────────────── */

/* The act again, without the fault it met. */
#define AGAIN(rc, act) do {						\
	if ((rc) != 0) {						\
		CU_ASSERT((rc) != -EINPROGRESS && ut_fault_fired());	\
		ut_faults_off();					\
		SPDK_CU_ASSERT_FATAL((act) == 0);			\
	}								\
} while (0)

/* A band that is refused leaves its disk alone, and the composite as it was. */
static void
check_refused(int disk, int num_bands)
{
	CU_ASSERT(g_d[disk]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
	CU_ASSERT(TAILQ_EMPTY(&g_d[disk]->bdev.internal.open_descs));
	CU_ASSERT(tc()->num_bands == (uint32_t)num_bands);
	CU_ASSERT(tc()->next_band_id == (uint32_t)num_bands);
}

static void
run_create(void)
{
	int i, rc;

	tier_disks();
	faulty_disks();
	ut_faults_on();
	if (vbdev_tier_create("tc", MD, CLUSTER) == NULL) {
		CU_ASSERT(ut_fault_fired() && TAILQ_EMPTY(&g_tier_nodes));
		ut_faults_off();
		SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	}
	for (i = 0; i < NUM_DISKS; i++) {
		rc = add_band(i);
		if (rc != 0) {
			check_refused(i, i);
		}
		AGAIN(rc, add_band(i));
	}
	rc = tier_register();
	if (rc != 0) {
		CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
	}
	AGAIN(rc, tier_register());
	ut_faults_off();
	CU_ASSERT(spdk_bdev_get_num_blocks(&tc()->bdev) == BAND3 + PLAIN_BAND);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(ut_host_write(&g_host, BAND3, 1, 'a') == 0 && host_reads(BAND3, 1, 'a'));
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'm') == 0);
	CU_ASSERT(ut_holds(g_d[0], SB, 1, 'm') && ut_holds(g_d[1], SB, 1, 'm'));
	tier_teardown();
}

static void
test_create(void)
{
	CU_ASSERT(ut_each_fault(run_create) > 0);
}

/* The control plane puts two disks out of four together. Whatever fails, the superblocks keep
 * the bands of the other two, and the registration is tried again without a new assembly. */
static void
run_assemble(void)
{
	const struct tier_superblock *sb;
	struct tier_sb_band e[2];
	int i, rc;

	faults_setup();
	memcpy(e, best_sb(ALL_DISKS)->bands, sizeof(e));
	stop();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	ut_faults_on();
#define ASSEMBLE(i)							\
	vbdev_tier_assemble_band(tc(), g_d[i]->name, i, e[i].tier, e[i].wwn, NULL, g_whole_disk, \
				 0, 0, e[i].lba_start, e[i].num_blocks, TIER_BAND_ACTIVE, true)
	for (i = 0; i < 2; i++) {
		rc = ASSEMBLE(i);
		if (rc != 0) {
			check_refused(i, i);
		}
		AGAIN(rc, ASSEMBLE(i));
	}
	rc = tier_register();
	if (rc != 0) {
		CU_ASSERT(spdk_bdev_get_by_name("tc") == NULL);
		for (i = 0; i < NUM_DISKS; i++) {
			sb = disk_sb(i);
			CU_ASSERT(sb != NULL && sb->num_bands == NUM_DISKS);
		}
	}
	AGAIN(rc, tier_register());
	ut_faults_off();
	CU_ASSERT(tc()->num_bands == NUM_DISKS);
	/* of two mirrors whose superblocks differ the module keeps the newest */
	CU_ASSERT((is_active(0) || is_active(1)) && !is_active(2) && !is_active(3));
	CU_ASSERT(spdk_bdev_get_num_blocks(&tc()->bdev) == BAND3 + PLAIN_BAND);
	hosts_open();
	check_reads(ALL_DISKS, false);
	CU_ASSERT(put(MD_FIRST) == 0);
	check_mirrors();
	/* The two others come back with what they had. Of the two that served, one may have been
	 * alone to: without that one, nothing would say what the other missed. */
	check_restarts(false);
	other_close();
	tier_teardown();
}

static void
test_assemble(void)
{
	CU_ASSERT(ut_each_fault(run_assemble) > 0);
}

/* ── Host I/O ──────────────────────────────────────────────────────── */

static void
run_channel(void)
{
	uint32_t channels[NUM_DISKS];
	struct spdk_io_channel *ch;
	int i;

	faults_setup();
	other_close();
	for (i = 0; i < NUM_DISKS; i++) {
		channels[i] = g_d[i]->channels;
	}
	set_thread(1);
	ut_faults_on();
	ch = spdk_bdev_get_io_channel(g_host.desc);
	ut_faults_off();
	CU_ASSERT((ch == NULL) == ut_fault_fired());
	set_thread(0);
	poll_threads();
	/* all of them, or none */
	for (i = 0; i < NUM_DISKS; i++) {
		CU_ASSERT(g_d[i]->channels == channels[i] + (ch != NULL));
	}
	if (ch != NULL) {
		set_thread(1);
		spdk_put_io_channel(ch);
		set_thread(0);
		poll_threads();
	}
	hosts_open();
	aftermath();
}

static const struct {
	enum spdk_bdev_io_type	type;
	uint64_t		lba;
	uint64_t		num;
} g_ios[] = {
	/* the metadata, the data of a band, and across all of them */
	{ SPDK_BDEV_IO_TYPE_READ, 2, 5 },
	{ SPDK_BDEV_IO_TYPE_READ, BAND2 + 3, 5 },
	{ SPDK_BDEV_IO_TYPE_WRITE, 2, 5 },
	{ SPDK_BDEV_IO_TYPE_WRITE, BAND2 + 3, 5 },
	{ SPDK_BDEV_IO_TYPE_WRITE_ZEROES, 2, BAND2 + 7 },
	{ SPDK_BDEV_IO_TYPE_UNMAP, 2, BAND2 + 7 },
	{ SPDK_BDEV_IO_TYPE_FLUSH, 2, BAND2 + 7 },
	{ SPDK_BDEV_IO_TYPE_RESET, 0, 0 },
};
static size_t g_io;

static int
host_io(void)
{
	uint64_t lba = g_ios[g_io].lba, num = g_ios[g_io].num;
	int rc;

	switch (g_ios[g_io].type) {
	case SPDK_BDEV_IO_TYPE_READ:
		rc = ut_host_read(&g_host, lba, num);
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		rc = ut_host_write(&g_host, lba, num, 'n');
		break;
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		rc = host_mgmt(spdk_bdev_write_zeroes_blocks, lba, num);
		break;
	case SPDK_BDEV_IO_TYPE_UNMAP:
		rc = host_mgmt(spdk_bdev_unmap_blocks, lba, num);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		rc = host_mgmt(spdk_bdev_flush_blocks, lba, num);
		break;
	default:
		g_host.outstanding++;
		g_host.last_status = -EINPROGRESS;
		rc = spdk_bdev_reset(g_host.desc, g_host.ch, ut_host_done, &g_host);
		SPDK_CU_ASSERT_FATAL(rc == 0);
		poll_threads();
		rc = g_host.last_status;
		break;
	}
	SPDK_CU_ASSERT_FATAL(g_host.outstanding == 0);
	return rc;
}

/* Part of g_ios[g_io] on a disk, in the metadata region or in the data of the disk */
static void
check_done_on(int disk, uint64_t phys, uint64_t num)
{
	uint64_t i;

	switch (g_ios[g_io].type) {
	case SPDK_BDEV_IO_TYPE_READ:
		for (i = 0; i < num * UT_BLOCKLEN; i++) {
			SPDK_CU_ASSERT_FATAL(g_host.buf[i] == 'o');
		}
		break;
	case SPDK_BDEV_IO_TYPE_WRITE:
		CU_ASSERT(ut_holds(g_d[disk], phys, num, 'n'));
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		CU_ASSERT(memcmp(g_d[disk]->durable + phys * UT_BLOCKLEN,
				 g_d[disk]->data + phys * UT_BLOCKLEN, num * UT_BLOCKLEN) == 0);
		break;
	default:
		CU_ASSERT(ut_holds(g_d[disk], phys, num, 0));
		break;
	}
}

/* It answered success: the work is done on every disk that serves. */
static void
check_done(void)
{
	static const struct {
		uint64_t start, len, phys;
	} parts[] = {
		{ 0, MD, SB }, { 0, MD, SB },
		{ BAND0, MD_BAND, SB + MD }, { BAND1, MD_BAND, SB + MD },
		{ BAND2, PLAIN_BAND, SB }, { BAND3, PLAIN_BAND, SB },
	};
	static const int disks[] = { 0, 1, 0, 1, 2, 3 };
	uint64_t start, end;
	size_t i;

	for (i = 0; i < SPDK_COUNTOF(parts); i++) {
		start = spdk_max(g_ios[g_io].lba, parts[i].start);
		end = spdk_min(g_ios[g_io].lba + g_ios[g_io].num, parts[i].start + parts[i].len);
		if (start < end && is_active(disks[i])) {
			check_done_on(disks[i], parts[i].phys + start - parts[i].start,
				      end - start);
		}
	}
	for (i = 0; g_ios[g_io].type == SPDK_BDEV_IO_TYPE_RESET && i < NUM_DISKS; i++) {
		CU_ASSERT(g_d[i]->count[SPDK_BDEV_IO_TYPE_RESET] > 0);
	}
}

static void
run_host_io(void)
{
	int i, rc;

	tier_setup(NUM_DISKS);
	faulty_disks();
	for (i = 0; i < NUM_DISKS; i++) {
		ut_fill(g_d[i], SB, DISK_BLOCKS - SB, 'o');
	}
	ut_faults_on();
	rc = host_io();
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (only_short_of_bdev_ios()) {
		CU_ASSERT(rc == 0 && is_active(0) && is_active(1));
	}
	if (rc == 0) {
		check_done();
	}
	/* a reset leaves nothing to look at: one disk that failed it is told */
	CU_ASSERT(g_ios[g_io].type != SPDK_BDEV_IO_TYPE_RESET || !ut_fault_fired() ||
		  strcmp(g_ut_faults.last->what, "I/O of a disk") != 0 || rc != 0);
	check_mirrors();
	/* one mirror at most is given up, and no data band is */
	CU_ASSERT(is_active(0) || is_active(1));
	CU_ASSERT(is_active(2) && is_active(3));
	/* a mirror given up takes its own data down with it, until a resync */
	for (i = 0; i < 2; i++) {
		CU_ASSERT(is_active(i) || resync_md(i) == 0);
	}
	check_mirrors();
	CU_ASSERT(host_io() == 0);
	check_done();
	check_mirrors();
	tier_teardown();
}

/* Metadata and data written and flushed: what was acknowledged comes back. */
static void
run_writes(void)
{
	faults_setup();
	ut_faults_on();
	put(MD_FIRST);
	put(DATA_1);
	flush();
	put(MD_LAST);
	put(DATA_3);
	ut_faults_off();
	aftermath();
}

static void
test_host_io(void)
{
	each_fault_but_restarts(run_channel);
	for (g_io = 0; g_io < SPDK_COUNTOF(g_ios); g_io++) {
		CU_ASSERT(ut_each_fault(run_host_io) > 0);
	}
	each_fault(run_writes);
}

/* ── A disk pulled, a band retired ─────────────────────────────────── */

static int g_victim;

static void
run_pull(void)
{
	faults_setup();
	ut_faults_on();
	put(MD_LAST);
	pull(g_victim);
	/* not acknowledged before a superblock says that the pulled mirror misses it */
	put(MD_FIRST);
	put(DATA_0);
	ut_faults_off();
	aftermath();
}

static void
test_pull(void)
{
	g_victim = 1;
	each_fault(run_pull);
	g_victim = 3;
	each_fault(run_pull);
}

static void
run_retire(void)
{
	int rc;

	faults_setup();
	ut_faults_on();
	rc = retire(2);
	put(MD_FIRST);
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	/* refused, or retired: not durably if it is told so */
	CU_ASSERT(rc != 0 || band_state(2) == TIER_BAND_RETIRED);
	CU_ASSERT(ut_host_read(&g_host, BAND2, 1) == (is_active(2) ? 0 : -EIO));
	g_retired = rc == 0;
	if (rc != 0 && g_aftermath == WORKS) {
		CU_ASSERT(retire(2) == 0);
	}
	if (rc == 0 || g_aftermath == WORKS) {
		CU_ASSERT(g_d[2]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
		CU_ASSERT(g_d[2]->channels == 0);
	}
	aftermath();
}

static void
test_retirement(void)
{
	each_fault(run_retire);
}

/* Behind a superblock that is being written wait the next one, and a deletion or a pulled disk:
 * all of them are answered, whatever fails. */
static enum { NOTHING, A_DELETION, A_PULLED_DISK } g_waiting;

static void
run_behind_a_superblock(void)
{
	int first = -EINPROGRESS, second = -EINPROGRESS, last = -EINPROGRESS, i;

	faults_setup();
	g_d[0]->hold = true;
	CU_ASSERT(vbdev_tier_retire_band(tc(), 2, done_cb, &first) == 0);
	poll_threads();
	CU_ASSERT(g_d[0]->held == 1);
	CU_ASSERT(vbdev_tier_retire_band(tc(), 3, done_cb, &second) == 0);
	if (g_waiting == A_DELETION) {
		other_close();
		ut_host_close(&g_host);
		memset(&g_host, 0, sizeof(g_host));
		CU_ASSERT(vbdev_tier_delete(tc(), done_cb, &last) == 0);
	} else if (g_waiting == A_PULLED_DISK) {
		spdk_bdev_unregister(&g_d[1]->bdev, done_cb, &last);
		g_plugged &= ~0x2u;
	}
	poll_threads();
	CU_ASSERT(first == -EINPROGRESS && second == -EINPROGRESS && last == -EINPROGRESS);
	ut_faults_on();
	g_d[0]->hold = false;
	ut_disk_release(g_d[0], 0);
	poll_threads();
	ut_faults_off();
	CU_ASSERT(first == 0 || ut_fault_fired());
	CU_ASSERT(second == 0 || ut_fault_fired());
	CU_ASSERT(first != -EINPROGRESS && second != -EINPROGRESS);
	SPDK_CU_ASSERT_FATAL(g_waiting == NOTHING || last == 0);
	if (g_waiting == A_DELETION) {
		CU_ASSERT(tc() == NULL);
		for (i = 0; i < NUM_DISKS; i++) {
			CU_ASSERT(g_d[i]->bdev.internal.claim_type == SPDK_BDEV_CLAIM_NONE);
		}
		tier_teardown();
		return;
	}
	CU_ASSERT(band_state(2) == TIER_BAND_RETIRED && band_state(3) == TIER_BAND_RETIRED);
	check_reads(g_plugged, false);
	other_close();
	plug_all();
	tier_teardown();
}

static void
test_behind_a_superblock(void)
{
	for (g_waiting = NOTHING; g_waiting <= A_PULLED_DISK; g_waiting++) {
		CU_ASSERT(ut_each_fault(run_behind_a_superblock) > 0);
	}
}

/* ── The copies: a mirror brought back, a cluster moved ────────────── */

static void
run_resync(void)
{
	struct spot *s = &g_spots[MD_LAST];
	int rc = -EINPROGRESS, ret;

	faults_setup();
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(put(MD_FIRST) == 0);
	CU_ASSERT(!is_active(1));
	/* a channel opened meanwhile does not have the mirror: the resync gives it to it */
	other_close();
	hosts_open();
	ut_faults_on();
	ret = vbdev_tier_resync_md(tc(), 1, done_cb, &rc);
	poll_thread(0);
	/* a write meanwhile waits for it, then goes to every mirror that serves */
	set_thread(1);
	ut_host_write_start(&g_other, s->lba, 1, ++s->written);
	set_thread(0);
	poll_threads();
	/* the quiesce looks every 100 us whether the writes it found are over */
	spdk_delay_us(100);
	poll_threads();
	ut_faults_off();
	SPDK_CU_ASSERT_FATAL(g_other.outstanding == 0);
	if (g_other.last_status == 0) {
		s->acked = s->written;
	}
	CU_ASSERT(g_other.last_status == 0 || ut_fault_fired());
	if (ret != 0) {
		CU_ASSERT(ret == -ENOMEM && rc == -EINPROGRESS && ut_fault_fired());
		CU_ASSERT(!is_active(1));
	} else {
		CU_ASSERT(rc == 0 || (rc != -EINPROGRESS && ut_fault_fired()));
		/* the write that came after may have degraded either */
		CU_ASSERT(rc != 0 || is_active(1) || ut_fault_fired());
	}
	aftermath();
}

static void
test_resync(void)
{
	each_fault(run_resync);
}

static bool g_verify;

static void
run_relocate(void)
{
	const uint64_t src = SB + MD + CLUSTER, dst = SB + CLUSTER;
	int rc;

	faults_setup();
	ut_fill(g_d[0], src, CLUSTER, 's');
	ut_faults_on();
	rc = relocate(BAND0 + CLUSTER, BAND3 + CLUSTER, CLUSTER, g_verify);
	ut_faults_off();
	CU_ASSERT(rc == 0 || ut_fault_fired());
	if (rc != 0) {
		/* -EINVAL: the bdev layer refused to call back when it has a bdev_io again */
		CU_ASSERT(rc == -ENOMEM || rc == -EIO || rc == -EINVAL);
		CU_ASSERT(ut_holds(g_d[0], src, CLUSTER, 's'));
		if (g_aftermath == WORKS) {
			rc = relocate(BAND0 + CLUSTER, BAND3 + CLUSTER, CLUSTER, g_verify);
			CU_ASSERT(rc == 0);
		}
	}
	if (rc == 0) {
		/* its caller frees the source next: the copy is durable already */
		CU_ASSERT(memcmp(g_d[3]->durable + dst * UT_BLOCKLEN,
				 g_d[0]->data + src * UT_BLOCKLEN, CLUSTER * UT_BLOCKLEN) == 0);
	}
	aftermath();
}

/* The read-back finds what the disk did not write as it was told. */
static void
test_relocate(void)
{
	int rc = -EINPROGRESS, i;

	g_verify = false;
	each_fault_but_restarts(run_relocate);
	g_verify = true;
	each_fault_but_restarts(run_relocate);

	faults_setup();
	ut_fill(g_d[0], SB + MD, CLUSTER, 's');
	g_d[3]->hold = true;
	CU_ASSERT(vbdev_tier_relocate_copy(tc(), BAND0, BAND3, CLUSTER, true, done_cb, &rc) == 0);
	for (i = 0; i < 2; i++) {
		poll_threads();
		/* the write, the flush */
		CU_ASSERT(ut_disk_release(g_d[3], 0) == 1);
	}
	ut_fill(g_d[3], SB + CLUSTER - 1, 1, 'x');
	g_d[3]->hold = false;
	poll_threads();
	ut_disk_release(g_d[3], 0);
	poll_threads();
	CU_ASSERT(rc == -EIO);
	CU_ASSERT(relocate(BAND0, BAND3, CLUSTER, true) == 0);
	other_close();
	tier_teardown();
}

/* ── Behaviour no other suite sees ─────────────────────────────────── */

/* Every retired band is a hole of its own. An address that is no band's is not: nothing is
 * done there, and it is told. */
static void
test_holes_and_gaps(void)
{
	uint64_t end = BAND3 + PLAIN_BAND;

	tier_setup(NUM_DISKS);
	CU_ASSERT(ut_host_read(&g_host, BAND1 - 1, 2) == -EIO);
	CU_ASSERT(retire(2) == 0);
	CU_ASSERT(retire(3) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, 0, end) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_write_zeroes_blocks, BAND3 + 1, 1) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, 0, end) == 0);
	CU_ASSERT(ut_host_write(&g_host, BAND3, 1, 'a') == -EIO);
	tier_teardown();

	/* on blank disks, an assembly may leave one: here before a retired band */
	tier_disks();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d0", 0, TIER_PREMIUM, "w0", NULL, g_whole_disk, 0,
					   0, BAND0, MD_BAND, TIER_BAND_ACTIVE, true) == 0);
	CU_ASSERT(vbdev_tier_assemble_band(tc(), "d3", 3, TIER_PREMIUM, "w3", NULL, g_whole_disk, 0,
					   0, BAND3, PLAIN_BAND, TIER_BAND_RETIRED, false) == 0);
	CU_ASSERT(tier_register() == 0);
	ut_host_open(&g_host, "tc", true);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, BAND3, PLAIN_BAND) == 0);
	CU_ASSERT(host_mgmt(spdk_bdev_unmap_blocks, BAND1, 1) == -EIO);
	CU_ASSERT(host_mgmt(spdk_bdev_flush_blocks, BAND0, end - BAND0) == -EIO);
	CU_ASSERT(ut_host_read(&g_host, BAND1, 1) == -EIO);
	tier_teardown();
}

/* Once a resync is over, a new channel has no more use for the mirror it brought back than for
 * any other: degraded again, that one is not opened. */
static void
test_channel_after_a_resync(void)
{
	uint32_t channels;

	faults_setup();
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(put(MD_FIRST) == 0);
	CU_ASSERT(resync_md(1) == 0);
	other_close();
	g_d[1]->fail_next_writes = 1;
	CU_ASSERT(ut_host_write(&g_host, 0, 1, 'x') == 0);
	CU_ASSERT(!is_active(1));
	channels = g_d[1]->channels;
	hosts_open();
	CU_ASSERT(g_d[1]->channels == channels);
	other_close();
	tier_teardown();
}

/* A superblock with a good checksum and an impossible band is not followed. */
static void
test_malformed_superblock(void)
{
	static const struct tier_sb_band bad[] = {
		{ .band_id = TIER_MAX_BANDS, .lba_start = BAND2, .num_blocks = PLAIN_BAND },
		{ .band_id = 2, .state = TIER_BAND_RETIRED + 1, .lba_start = BAND2,
		  .num_blocks = 16 },
		{ .band_id = 2, .lba_start = BAND2, .num_blocks = 0 },
		{ .band_id = 2, .lba_start = UINT64_MAX - 1, .num_blocks = PLAIN_BAND },
		/* and one that is as good as another */
		{ .band_id = TIER_MAX_BANDS - 1, .lba_start = BAND2, .num_blocks = PLAIN_BAND },
	};
	struct tier_superblock *sb;
	size_t i;
	int d;

	tier_setup(3);
	tier_stop(false);
	for (i = 0; i < SPDK_COUNTOF(bad); i++) {
		for (d = 0; d < 2; d++) {
			sb = (struct tier_superblock *)disk_sb(d);
			sb->bands[2] = bad[i];
			sb->crc = 0;
			sb->crc = spdk_crc32c_update(sb, sizeof(*sb), ~0u);
		}
		/* the third disk, whose copy is as it was, stays out */
		SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
		for (d = 0; d < 2; d++) {
			CU_ASSERT(vbdev_tier_assemble_band(tc(), g_d[d]->name, d, TIER_PREMIUM,
							   NULL, NULL, g_whole_disk, 0, 0,
							   d == 0 ? BAND0 : BAND1, MD_BAND,
							   TIER_BAND_ACTIVE, true) == 0);
		}
		CU_ASSERT(tier_register() == (i == SPDK_COUNTOF(bad) - 1 ? 0 : -EPROTO));
		CU_ASSERT(tier_delete() == 0);
	}
	tier_teardown();
}

/* A partition's identity goes to every superblock and to the dump, and survives its absence. */
static void
test_partition_identity(void)
{
	static const uint8_t part[TIER_PART_UUID_LEN] = { 0xab, 0xcd, [15] = 0x01 };
	const struct tier_sb_band *e;
	uint32_t id;

	tier_disks();
	SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
	CU_ASSERT(add_band(0) == 0);
	CU_ASSERT(vbdev_tier_add_band(tc(), "d1", TIER_ECONOMY, "w1", "s1", part, 2048, 4096,
				      &id) == 0 && id == 1);
	CU_ASSERT(tier_register() == 0);
	g_json[0] = '\0';
	CU_ASSERT(spdk_bdev_dump_info_json(&tc()->bdev, NULL) == 0);
	CU_ASSERT_STRING_EQUAL(g_json,
			       "name=tc md_num_blocks=32 md_mirror_a=0 md_mirror_b=1 "
			       "band_id=0 base_bdev_name=d0 tier=1 state=0 lba_start=32 num_blocks=160 "
			       "capacity_blocks=160 wwn=w0 serial= part_uuid= part_start_lba=0 "
			       "part_size_blocks=0 "
			       "band_id=1 base_bdev_name=d1 tier=3 state=0 lba_start=192 num_blocks=160 "
			       "capacity_blocks=160 wwn=w1 serial=s1 "
			       "part_uuid=abcd0000000000000000000000000001 part_start_lba=2048 "
			       "part_size_blocks=4096 ");
	CU_ASSERT(tier_delete() == 0);

	/* without its disk, from the superblock of the other */
	CU_ASSERT(tier_assemble(0x1) == 0);
	e = sb_band(best_sb(0x1), 1);
	SPDK_CU_ASSERT_FATAL(e != NULL);
	CU_ASSERT(memcmp(e->part_uuid, part, sizeof(part)) == 0);
	CU_ASSERT(e->part_start_lba == 2048 && e->part_size_blocks == 4096);
	CU_ASSERT(e->tier == TIER_ECONOMY && strcmp(e->serial, "s1") == 0);
	tier_teardown();
}

/* A disk that cannot serve is refused, added or assembled: it stays free, and the composite is
 * as it was. */
static void
test_refused_disks(void)
{
	static const struct {
		uint32_t	blocklen;
		uint64_t	blocks;
		int		first;	/* the answer for the first band */
		int		second;	/* and for the second, over one of 4 KiB */
	} t[] = {
		/* does not divide a superblock slot; is not the block size of the others */
		{ 3072, DISK_BLOCKS, -EINVAL, -EINVAL },
		{ 512, DISK_BLOCKS * 8, 0, -EINVAL },
		/* no room for the superblock, the metadata, one cluster */
		{ UT_BLOCKLEN, SB, -ENOSPC, -ENOSPC },
		{ UT_BLOCKLEN, SB + MD, -ENOSPC, -ENOSPC },
		{ UT_BLOCKLEN, SB + MD + CLUSTER - 1, -ENOSPC, -ENOSPC },
		{ UT_BLOCKLEN, SB + MD + CLUSTER, 0, 0 },
	};
	uint32_t blocklen, sb_blocks, i;
	uint64_t total, lba;
	int bands, assembled, rc, expected;

	for (i = 0; i < SPDK_COUNTOF(t) * 4; i++) {
		bands = i & 1;
		assembled = (i >> 1) & 1;
		tier_disks();
		SPDK_CU_ASSERT_FATAL(vbdev_tier_create("tc", MD, CLUSTER) != NULL);
		if (bands == 1) {
			CU_ASSERT(add_band(0) == 0);
		}
		blocklen = tc()->blocklen;
		sb_blocks = tc()->sb_blocks;
		total = tc()->total_num_blocks;
		g_d[1]->bdev.blocklen = t[i / 4].blocklen;
		g_d[1]->bdev.blockcnt = t[i / 4].blocks;
		expected = bands == 0 ? t[i / 4].first : t[i / 4].second;
		if (assembled) {
			lba = bands == 0 ? BAND0 : BAND1;
			rc = vbdev_tier_assemble_band(tc(), "d1", bands, TIER_PREMIUM, "w1", NULL,
						      g_whole_disk, 0, 0, lba, CLUSTER,
						      TIER_BAND_ACTIVE, true);
		} else {
			rc = add_band(1);
		}
		CU_ASSERT(rc == expected);
		if (rc != 0) {
			check_refused(1, bands);
			CU_ASSERT(tc()->blocklen == blocklen && tc()->sb_blocks == sb_blocks);
			CU_ASSERT(tc()->total_num_blocks == total && !tc()->assembled);
			CU_ASSERT(add_band(2) == 0);
		}
		CU_ASSERT(tier_delete() == 0);
		g_d[1]->bdev.blocklen = UT_BLOCKLEN;
		g_d[1]->bdev.blockcnt = DISK_BLOCKS;
		tier_teardown();
	}
}

static struct spdk_memory_domain *g_domains[NUM_DISKS][2];

static int
disk_get_memory_domains(void *ctx, struct spdk_memory_domain **domains, int array_size)
{
	int disk = ((struct ut_disk *)ctx)->name[1] - '0', n;

	for (n = 0; n < 2 && g_domains[disk][n] != NULL; n++) {
		if (domains != NULL && n < array_size) {
			domains[n] = g_domains[disk][n];
		}
	}
	return n;
}

/* The composite declares the memory domains that all its bands do: a request reaches any of
 * them with its own. */
static void
test_memory_domains(void)
{
	struct spdk_memory_domain *a = (void *)0xa, *b = (void *)0xb, *out[2] = {};
	enum spdk_dma_device_type types[2] = { -1, -1 };
	struct spdk_bdev_fn_table fn = g_ut_disk_fn_table;
	int i;

	fn.get_memory_domains = disk_get_memory_domains;
	tier_setup(NUM_DISKS);
	for (i = 0; i < NUM_DISKS; i++) {
		g_d[i]->bdev.fn_table = &fn;
		g_domains[i][0] = a;
		g_domains[i][1] = b;
	}
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, out, 1) == 2);
	CU_ASSERT(out[0] == a && out[1] == NULL);
	g_domains[2][0] = b;
	g_domains[2][1] = NULL;
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, out, 2) == 1 && out[0] == b);
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, NULL, 0) == 1);
	CU_ASSERT(tc()->bdev.fn_table->get_memory_domain_types(tc(), types, 2) == 1);
	CU_ASSERT(types[0] == spdk_memory_domain_get_dma_device_type(b));
	CU_ASSERT(types[1] == (enum spdk_dma_device_type)-1);
	/* one that declares none, until it is retired */
	g_domains[3][0] = NULL;
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, out, 2) == 0);
	CU_ASSERT(retire(3) == 0);
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, out, 2) == 1);
	g_domains[2][0] = NULL;
	CU_ASSERT(spdk_bdev_get_memory_domains(&tc()->bdev, out, 2) == 0);
	tier_teardown();
}

/* ── Every fault point of the module was failed ────────────────────── */

static void
test_no_site_missed(void)
{
	CU_ASSERT(ut_faults_missed(NULL) == 0);
}

int
main(int argc, char **argv)
{
	struct spdk_iobuf_opts opts;
	CU_pSuite suite = NULL;
	unsigned int failures;

	/* a thousand set-ups: with pools that two threads fill, not the default 200 MiB */
	spdk_iobuf_get_opts(&opts, sizeof(opts));
	opts.small_pool_count = 512;
	opts.large_pool_count = 64;
	if (spdk_iobuf_set_opts(&opts) != 0) {
		return 1;
	}

	g_ut_faults.files = g_scope;
	CU_initialize_registry();
	suite = CU_add_suite("tier_faults", NULL, NULL);
	CU_ADD_TEST(suite, test_create);
	CU_ADD_TEST(suite, test_assemble);
	CU_ADD_TEST(suite, test_host_io);
	CU_ADD_TEST(suite, test_pull);
	CU_ADD_TEST(suite, test_retirement);
	CU_ADD_TEST(suite, test_behind_a_superblock);
	CU_ADD_TEST(suite, test_resync);
	CU_ADD_TEST(suite, test_relocate);
	CU_ADD_TEST(suite, test_holes_and_gaps);
	CU_ADD_TEST(suite, test_channel_after_a_resync);
	CU_ADD_TEST(suite, test_malformed_superblock);
	CU_ADD_TEST(suite, test_partition_identity);
	CU_ADD_TEST(suite, test_refused_disks);
	CU_ADD_TEST(suite, test_memory_domains);
	CU_ADD_TEST(suite, test_no_site_missed);

	failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();

	return failures;
}
