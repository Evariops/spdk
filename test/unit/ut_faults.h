/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Fails, one after the other, every call of the code under test that can run out of
 * memory, and holds the suite to it.
 *
 * Include it after the headers and the bench, before the production .c files. From there
 * on each call to an allocator, a bdev submission, a channel or a descriptor is a fault
 * point: a "site", known by its file and line, that registers itself at compile time.
 * ut_faults_end.h gives the calls back their meaning. A suite that includes an upstream
 * *_ut.c, which includes the production file itself, puts a file of the same name first in
 * its include path: ut_faults.h, #include_next of the real one, ut_faults_end.h.
 *
 *   ut_each_fault(run)   runs run() again and again. The first time its first fault point
 *                        fails, the second time its second one, until a run meets none.
 *                        Then the same with the memory short from that point on.
 *   run()                sets up, calls ut_faults_on(), acts, calls ut_faults_off(),
 *                        checks, and tears down. ut_fault_fired() says whether the act
 *                        met its fault.
 *   ut_faults_fork_only()  in a file of SPDK that the series patches, the sites are those on
 *                        the lines the series wrote: upstream's own are not ours to prove.
 *                        The list of those lines comes from fork-lines.sh, in the file that
 *                        UT_FAULTS_FORK_LINES names (images/spdk/unit-tests.sh sets it).
 *   ut_faults_missed()   prints the sites no run has failed, and counts them. A suite ends
 *                        on it: an allocation added to the module without a test that
 *                        fails it breaks the build. A site that cannot be reached is
 *                        named, with the reason (struct ut_fault_excuse).
 *
 * UT_FAULTS_VERBOSE=1 in the environment prints each fault as it is given.
 *
 * What a run must check, whatever failed: an error is reported, or the work is done, never
 * neither; nothing leaks (ASAN) and nothing stays held; the same act without a fault
 * succeeds afterwards. */

#ifndef UT_FAULTS_H
#define UT_FAULTS_H

#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/bdev_module.h"
#include "spdk/bit_array.h"
#include "spdk/env.h"
#include "spdk/string.h"
#include "spdk/thread.h"
#include "spdk_internal/cunit.h"

struct ut_fault_site {
	const char	*file;
	int		line;
	const char	*what;
	/* Times passed, and times failed, over the whole suite */
	uint32_t	passed;
	uint32_t	failed;
	/* 0: not looked up yet; 1: a site to fail; -1: not one */
	int		in_scope;
};

/* The linker gathers one pointer per site */
extern struct ut_fault_site *__start_ut_fault_sites[], *__stop_ut_fault_sites[];

#define UT_FAULT_FOREACH_SITE(i, s)						\
	for (i = __start_ut_fault_sites; i < __stop_ut_fault_sites && (s = *i, true); i++)

struct ut_fault_excuse {
	/* A part of the source line of the site */
	const char	*code;
	const char	*why;
};

enum ut_fault_mode {
	/* That one call fails */
	UT_FAULT_ONCE,
	/* It fails, and every one after it until ut_faults_off() */
	UT_FAULT_FROM_THEN_ON,
};

static struct {
	bool		on;
	bool		fired;
	enum ut_fault_mode mode;
	/* The fault point to fail, from 1; 0: none */
	uint64_t	at;
	uint64_t	met;
	/* Only the sites whose file ends with one of these; NULL: every site but the suite's */
	const char *const *files;
	/* The lines the series wrote; NULL: every line of these files */
	struct ut_fault_lines {
		char		*file;
		int		first;
		int		last;
	} *fork;
	size_t		num_fork;
	/* The site that failed last, for the message of a check that fails */
	const struct ut_fault_site *last;
	/* An -ENOMEM of a submission was given to this thread: the wait that follows it is ours
	 * to end, the bdev layer has bdev_ios left and would refuse it. */
	struct spdk_thread *waits;
} g_ut_faults;

static inline bool
ut_fault_ends_with(const char *s, const char *end)
{
	size_t n = strlen(s), m = strlen(end);

	return n >= m && strcmp(s + n - m, end) == 0;
}

static inline bool
ut_fault_look_up(const struct ut_fault_site *site)
{
	const char *const *f;
	size_t i;

	/* The calls of the suite are not those of the code under test. */
	if (strcmp(site->file, __BASE_FILE__) == 0) {
		return false;
	}
	for (f = g_ut_faults.files; f != NULL && *f != NULL; f++) {
		if (ut_fault_ends_with(site->file, *f)) {
			break;
		}
	}
	if (f != NULL && *f == NULL) {
		return false;
	}
	/* the bench belongs to this repository */
	if (g_ut_faults.fork == NULL || ut_fault_ends_with(site->file, "ut_faulty_disk.h") ||
	    ut_fault_ends_with(site->file, "ut_faulty_bs_dev.h")) {
		return true;
	}
	for (i = 0; i < g_ut_faults.num_fork; i++) {
		if (site->line >= g_ut_faults.fork[i].first && site->line <= g_ut_faults.fork[i].last &&
		    ut_fault_ends_with(site->file, g_ut_faults.fork[i].file)) {
			return true;
		}
	}
	return false;
}

static inline bool
ut_fault_in_scope(struct ut_fault_site *site)
{
	if (site->in_scope == 0) {
		site->in_scope = ut_fault_look_up(site) ? 1 : -1;
	}
	return site->in_scope > 0;
}

/* Before the first test. Not to know the lines is to prove nothing: the suite stops. */
static inline void
ut_faults_fork_only(void)
{
	const char *name = getenv("UT_FAULTS_FORK_LINES");
	FILE *f = name != NULL ? fopen(name, "r") : NULL;
	struct ut_fault_lines l;
	char file[512];

	if (f == NULL) {
		fprintf(stderr, "UT_FAULTS_FORK_LINES must name the output of fork-lines.sh\n");
		exit(2);
	}
	while (fscanf(f, "%511s %d %d", file, &l.first, &l.last) == 3) {
		l.file = spdk_sprintf_alloc("/%s", file);
		g_ut_faults.fork = realloc(g_ut_faults.fork, (g_ut_faults.num_fork + 1) * sizeof(l));
		assert(l.file != NULL && g_ut_faults.fork != NULL);
		g_ut_faults.fork[g_ut_faults.num_fork++] = l;
	}
	fclose(f);
	if (g_ut_faults.num_fork == 0) {
		fprintf(stderr, "%s names no line of the series\n", name);
		exit(2);
	}
}

static inline bool
ut_fault_point(struct ut_fault_site *site)
{
	if (!g_ut_faults.on || !ut_fault_in_scope(site)) {
		return false;
	}
	site->passed++;
	g_ut_faults.met++;
	if (g_ut_faults.at == 0 || g_ut_faults.met < g_ut_faults.at ||
	    (g_ut_faults.mode == UT_FAULT_ONCE && g_ut_faults.met > g_ut_faults.at)) {
		return false;
	}
	site->failed++;
	g_ut_faults.fired = true;
	g_ut_faults.last = site;
	if (getenv("UT_FAULTS_VERBOSE") != NULL) {
		fprintf(stderr, "fault %" PRIu64 " (of %" PRIu64 "): %s, %s:%d\n", g_ut_faults.met,
			g_ut_faults.at, site->what, site->file, site->line);
	}
	return true;
}

#define UT_FAULT(name) __extension__({						\
	static struct ut_fault_site _ut_site = { __FILE__, __LINE__, name, 0, 0, 0 };	\
	static struct ut_fault_site *_ut_site_ptr				\
	__attribute__((section("ut_fault_sites"), used)) = &_ut_site;		\
	ut_fault_point(&_ut_site); })

static inline void
ut_faults_on(void)
{
	g_ut_faults.on = true;
	g_ut_faults.fired = false;
	g_ut_faults.met = 0;
}

static inline void
ut_faults_off(void)
{
	g_ut_faults.on = false;
	g_ut_faults.waits = NULL;
}

/* The act met the fault of this run. */
static inline bool
ut_fault_fired(void)
{
	return g_ut_faults.fired;
}

/* Returns the number of faults the act went through. */
static inline uint64_t
ut_each_fault(void (*run)(void))
{
	enum ut_fault_mode mode;
	unsigned int failures;
	uint64_t n = 0;

	for (mode = UT_FAULT_ONCE; mode <= UT_FAULT_FROM_THEN_ON; mode++) {
		g_ut_faults.mode = mode;
		for (g_ut_faults.at = 1; ; g_ut_faults.at++, n++) {
			SPDK_CU_ASSERT_FATAL(g_ut_faults.at < 100000);
			failures = CU_get_number_of_failures();
			g_ut_faults.last = NULL;
			run();
			SPDK_CU_ASSERT_FATAL(!g_ut_faults.on);
			if (CU_get_number_of_failures() != failures) {
				printf("\n  with fault %" PRIu64 " %s: %s, %s:%d\n", g_ut_faults.at,
				       mode == UT_FAULT_ONCE ? "alone" : "and all after it",
				       g_ut_faults.last != NULL ? g_ut_faults.last->what : "(none)",
				       g_ut_faults.last != NULL ? g_ut_faults.last->file : "-",
				       g_ut_faults.last != NULL ? g_ut_faults.last->line : 0);
			}
			if (!g_ut_faults.fired) {
				break;
			}
		}
	}
	g_ut_faults.at = 0;
	return n;
}

static inline void
ut_fault_source(const struct ut_fault_site *site, char *buf, size_t len)
{
	FILE *f = fopen(site->file, "r");
	int i;

	buf[0] = '\0';
	if (f == NULL) {
		return;
	}
	for (i = 0; i < site->line; i++) {
		if (fgets(buf, len, f) == NULL) {
			buf[0] = '\0';
			break;
		}
	}
	fclose(f);
	buf[strcspn(buf, "\n")] = '\0';
}

/* The sites in scope that no run has failed, less the excused ones. An excuse that no
 * site needs counts too: it hides the next one. */
static inline int
ut_faults_missed(const struct ut_fault_excuse *excuses)
{
	const struct ut_fault_excuse *e;
	struct ut_fault_site **i, *s;
	char code[512];
	int total = 0, missed = 0, excused = 0, used;

	UT_FAULT_FOREACH_SITE(i, s) {
		if (!ut_fault_in_scope(s)) {
			continue;
		}
		total++;
		if (s->failed > 0) {
			continue;
		}
		ut_fault_source(s, code, sizeof(code));
		for (e = excuses; e != NULL && e->code != NULL; e++) {
			if (strstr(code, e->code) != NULL) {
				break;
			}
		}
		if (e != NULL && e->code != NULL) {
			excused++;
			continue;
		}
		missed++;
		printf("  never failed (%s): %s:%d:%s\n", s->passed > 0 ? "passed" : "never reached",
		       s->file, s->line, code);
	}
	for (e = excuses; e != NULL && e->code != NULL; e++) {
		used = 0;
		UT_FAULT_FOREACH_SITE(i, s) {
			if (ut_fault_in_scope(s) && s->failed == 0) {
				ut_fault_source(s, code, sizeof(code));
				used += strstr(code, e->code) != NULL;
			}
		}
		if (used == 0) {
			missed++;
			printf("  an excuse nothing needs: \"%s\"\n", e->code);
		}
	}
	printf("  fault points: %d, failed each in turn: %d, excused: %d, missed: %d\n", total,
	       total - missed - excused, excused, missed);
	return missed;
}

/* ── Waiting for a bdev_io ─────────────────────────────────────────── */

static inline int
ut_fault_submission(void)
{
	g_ut_faults.waits = spdk_get_thread();
	return -ENOMEM;
}

/* The wait of a submission refused here ends at the next poll of the thread. Any other is
 * the bdev layer's own. */
static inline int
ut_fault_queue_io_wait(struct spdk_bdev *bdev, struct spdk_io_channel *ch,
		       struct spdk_bdev_io_wait_entry *entry)
{
	if (g_ut_faults.waits != NULL && g_ut_faults.waits == spdk_get_thread()) {
		g_ut_faults.waits = NULL;
		return spdk_thread_send_msg(spdk_get_thread(), entry->cb_fn, entry->cb_arg);
	}
	return spdk_bdev_queue_io_wait(bdev, ch, entry);
}

#endif /* UT_FAULTS_H */

/* Below, outside the guard: a second production file is included the same way. */

/* ── The calls that fail ───────────────────────────────────────────── */

#define malloc(...)		(UT_FAULT("malloc") ? NULL : malloc(__VA_ARGS__))
#define calloc(...)		(UT_FAULT("calloc") ? NULL : calloc(__VA_ARGS__))
#define realloc(...)		(UT_FAULT("realloc") ? NULL : realloc(__VA_ARGS__))
#define reallocarray(...)	(UT_FAULT("reallocarray") ? NULL : reallocarray(__VA_ARGS__))
#undef strdup
#define strdup(s)		(UT_FAULT("strdup") ? NULL : (strdup)(s))
#undef strndup
#define strndup(s, n)		(UT_FAULT("strndup") ? NULL : (strndup)(s, n))
#define spdk_malloc(...)	(UT_FAULT("spdk_malloc") ? NULL : spdk_malloc(__VA_ARGS__))
#define spdk_zmalloc(...)	(UT_FAULT("spdk_zmalloc") ? NULL : spdk_zmalloc(__VA_ARGS__))
#define spdk_dma_malloc(...)	(UT_FAULT("spdk_dma_malloc") ? NULL : spdk_dma_malloc(__VA_ARGS__))
#define spdk_dma_zmalloc(...)	(UT_FAULT("spdk_dma_zmalloc") ? NULL : spdk_dma_zmalloc(__VA_ARGS__))
#define spdk_sprintf_alloc(...)	(UT_FAULT("spdk_sprintf_alloc") ? NULL : spdk_sprintf_alloc(__VA_ARGS__))
#define spdk_bit_array_create(...) \
	(UT_FAULT("spdk_bit_array_create") ? NULL : spdk_bit_array_create(__VA_ARGS__))
#define spdk_bit_array_resize(...) \
	(UT_FAULT("spdk_bit_array_resize") ? -ENOMEM : spdk_bit_array_resize(__VA_ARGS__))
#define spdk_bdev_get_io_channel(...) \
	(UT_FAULT("spdk_bdev_get_io_channel") ? NULL : spdk_bdev_get_io_channel(__VA_ARGS__))
#define spdk_bdev_open_ext(...) \
	(UT_FAULT("spdk_bdev_open_ext") ? -ENOMEM : spdk_bdev_open_ext(__VA_ARGS__))
#undef SPDK_POLLER_REGISTER
#define SPDK_POLLER_REGISTER(fn, arg, period_us) \
	(UT_FAULT("SPDK_POLLER_REGISTER") ? NULL : \
	 spdk_poller_register_named(fn, arg, period_us, #fn))

#undef UT_FAULT_SUBMIT
#define UT_FAULT_SUBMIT(name, call)	(UT_FAULT(name) ? ut_fault_submission() : (call))
#define spdk_bdev_read(...) \
	UT_FAULT_SUBMIT("spdk_bdev_read", spdk_bdev_read(__VA_ARGS__))
#define spdk_bdev_write(...) \
	UT_FAULT_SUBMIT("spdk_bdev_write", spdk_bdev_write(__VA_ARGS__))
#define spdk_bdev_read_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_read_blocks", spdk_bdev_read_blocks(__VA_ARGS__))
#define spdk_bdev_write_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_write_blocks", spdk_bdev_write_blocks(__VA_ARGS__))
#define spdk_bdev_read_blocks_with_md(...) \
	UT_FAULT_SUBMIT("spdk_bdev_read_blocks_with_md", spdk_bdev_read_blocks_with_md(__VA_ARGS__))
#define spdk_bdev_write_blocks_with_md(...) \
	UT_FAULT_SUBMIT("spdk_bdev_write_blocks_with_md", spdk_bdev_write_blocks_with_md(__VA_ARGS__))
#define spdk_bdev_readv_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_readv_blocks", spdk_bdev_readv_blocks(__VA_ARGS__))
#define spdk_bdev_writev_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_writev_blocks", spdk_bdev_writev_blocks(__VA_ARGS__))
#define spdk_bdev_readv_blocks_ext(...) \
	UT_FAULT_SUBMIT("spdk_bdev_readv_blocks_ext", spdk_bdev_readv_blocks_ext(__VA_ARGS__))
#define spdk_bdev_writev_blocks_ext(...) \
	UT_FAULT_SUBMIT("spdk_bdev_writev_blocks_ext", spdk_bdev_writev_blocks_ext(__VA_ARGS__))
#define spdk_bdev_write_zeroes_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_write_zeroes_blocks", spdk_bdev_write_zeroes_blocks(__VA_ARGS__))
#define spdk_bdev_unmap_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_unmap_blocks", spdk_bdev_unmap_blocks(__VA_ARGS__))
#define spdk_bdev_flush_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_flush_blocks", spdk_bdev_flush_blocks(__VA_ARGS__))
#define spdk_bdev_copy_blocks(...) \
	UT_FAULT_SUBMIT("spdk_bdev_copy_blocks", spdk_bdev_copy_blocks(__VA_ARGS__))
#define spdk_bdev_reset(...) \
	UT_FAULT_SUBMIT("spdk_bdev_reset", spdk_bdev_reset(__VA_ARGS__))
#define spdk_bdev_abort(...) \
	UT_FAULT_SUBMIT("spdk_bdev_abort", spdk_bdev_abort(__VA_ARGS__))
#define spdk_bdev_queue_io_wait(bdev, ch, entry) \
	(UT_FAULT("spdk_bdev_queue_io_wait") ? -EINVAL : ut_fault_queue_io_wait(bdev, ch, entry))
