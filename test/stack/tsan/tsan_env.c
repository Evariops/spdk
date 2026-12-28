/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026 Evariops.
 *
 * What ThreadSanitizer cannot see in an spdk_tgt built with --enable-tsan: the rings, the pools
 * and the memory of DPDK, which is built without it and orders its accesses by what the CPU does.
 * Linked over spdk_tgt (-Wl,--wrap, see build.sh), this tells it what they promise: who takes an
 * object out sees all that was done to it before it was put in. Object by object, for a ring
 * to excuse nothing else.
 */

#include "spdk/stdinc.h"
#include "spdk/env.h"

void __tsan_acquire(void *addr);
void __tsan_release(void *addr);
void __tsan_ignore_thread_begin(void);
void __tsan_ignore_thread_end(void);

#define REAL(name) __real_##name
#define WRAP(name) __wrap_##name

static void
release_all(void **objs, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		__tsan_release(objs[i]);
	}
}

static void
acquire_all(void **objs, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		__tsan_acquire(objs[i]);
	}
}

/* ── Rings ── */

size_t REAL(spdk_ring_enqueue)(struct spdk_ring *ring, void **objs, size_t count, size_t *space);
size_t REAL(spdk_ring_dequeue)(struct spdk_ring *ring, void **objs, size_t count);

size_t
WRAP(spdk_ring_enqueue)(struct spdk_ring *ring, void **objs, size_t count, size_t *space)
{
	size_t n;

	release_all(objs, count);
	__tsan_ignore_thread_begin();
	n = REAL(spdk_ring_enqueue)(ring, objs, count, space);
	__tsan_ignore_thread_end();
	return n;
}

size_t
WRAP(spdk_ring_dequeue)(struct spdk_ring *ring, void **objs, size_t count)
{
	size_t n;

	__tsan_ignore_thread_begin();
	n = REAL(spdk_ring_dequeue)(ring, objs, count);
	__tsan_ignore_thread_end();
	acquire_all(objs, n);
	return n;
}

/* ── Pools ── */

void *REAL(spdk_mempool_get)(struct spdk_mempool *mp);
int REAL(spdk_mempool_get_bulk)(struct spdk_mempool *mp, void **objs, size_t count);
void REAL(spdk_mempool_put)(struct spdk_mempool *mp, void *obj);
void REAL(spdk_mempool_put_bulk)(struct spdk_mempool *mp, void **objs, size_t count);

void *
WRAP(spdk_mempool_get)(struct spdk_mempool *mp)
{
	void *obj;

	__tsan_ignore_thread_begin();
	obj = REAL(spdk_mempool_get)(mp);
	__tsan_ignore_thread_end();
	if (obj != NULL) {
		__tsan_acquire(obj);
	}
	return obj;
}

int
WRAP(spdk_mempool_get_bulk)(struct spdk_mempool *mp, void **objs, size_t count)
{
	int rc;

	__tsan_ignore_thread_begin();
	rc = REAL(spdk_mempool_get_bulk)(mp, objs, count);
	__tsan_ignore_thread_end();
	if (rc == 0) {
		acquire_all(objs, count);
	}
	return rc;
}

void
WRAP(spdk_mempool_put)(struct spdk_mempool *mp, void *obj)
{
	__tsan_release(obj);
	__tsan_ignore_thread_begin();
	REAL(spdk_mempool_put)(mp, obj);
	__tsan_ignore_thread_end();
}

void
WRAP(spdk_mempool_put_bulk)(struct spdk_mempool *mp, void **objs, size_t count)
{
	release_all(objs, count);
	__tsan_ignore_thread_begin();
	REAL(spdk_mempool_put_bulk)(mp, objs, count);
	__tsan_ignore_thread_end();
}

/* ── Memory: what is freed by a thread may be given to another, that of a ring or a pool too ── */

static char g_heap;

#define WRAP_ALLOC(name, params, args) \
	void *REAL(name) params; \
	void * \
	WRAP(name) params \
	{ \
		void *buf; \
		__tsan_release(&g_heap); /* a realloc frees */ \
		__tsan_ignore_thread_begin(); \
		buf = REAL(name) args; \
		__tsan_ignore_thread_end(); \
		__tsan_acquire(&g_heap); \
		return buf; \
	}

#define WRAP_FREE(name) \
	int REAL(name)(void *buf); \
	int \
	WRAP(name)(void *buf) \
	{ \
		int rc; /* of spdk_memzone_free(), the others return none */ \
		__tsan_release(&g_heap); \
		__tsan_ignore_thread_begin(); \
		rc = REAL(name)(buf); \
		__tsan_ignore_thread_end(); \
		return rc; \
	}

WRAP_ALLOC(spdk_malloc, (size_t size, size_t align, uint64_t *unused, int numa, uint32_t flags),
	   (size, align, unused, numa, flags))
WRAP_ALLOC(spdk_zmalloc, (size_t size, size_t align, uint64_t *unused, int numa, uint32_t flags),
	   (size, align, unused, numa, flags))
WRAP_ALLOC(spdk_realloc, (void *old, size_t size, size_t align), (old, size, align))
WRAP_ALLOC(spdk_dma_malloc, (size_t size, size_t align, uint64_t *unused), (size, align, unused))
WRAP_ALLOC(spdk_dma_zmalloc, (size_t size, size_t align, uint64_t *unused), (size, align, unused))
WRAP_ALLOC(spdk_dma_malloc_socket, (size_t size, size_t align, uint64_t *unused, int numa),
	   (size, align, unused, numa))
WRAP_ALLOC(spdk_dma_zmalloc_socket, (size_t size, size_t align, uint64_t *unused, int numa),
	   (size, align, unused, numa))
WRAP_ALLOC(spdk_dma_realloc, (void *old, size_t size, size_t align, uint64_t *unused),
	   (old, size, align, unused))
WRAP_ALLOC(spdk_ring_create, (enum spdk_ring_type type, size_t count, int numa), (type, count, numa))
WRAP_ALLOC(spdk_mempool_create, (const char *name, size_t count, size_t size, size_t cache, int numa),
	   (name, count, size, cache, numa))
WRAP_ALLOC(spdk_mempool_create_ctor, (const char *name, size_t count, size_t size, size_t cache,
				      int numa, spdk_mempool_obj_cb_t *init, void *arg),
	   (name, count, size, cache, numa, init, arg))
WRAP_ALLOC(spdk_memzone_reserve, (const char *name, size_t len, int numa, unsigned flags),
	   (name, len, numa, flags))
WRAP_ALLOC(spdk_memzone_reserve_aligned, (const char *name, size_t len, int numa, unsigned flags,
					  unsigned align), (name, len, numa, flags, align))
WRAP_FREE(spdk_free)
WRAP_FREE(spdk_dma_free)
WRAP_FREE(spdk_ring_free)
WRAP_FREE(spdk_mempool_free)
WRAP_FREE(spdk_memzone_free)

/* ── The start and the end of a reactor ── */

struct launch {
	thread_start_fn fn;
	void *arg;
};

static char g_ended;

int REAL(spdk_env_thread_launch_pinned)(uint32_t core, thread_start_fn fn, void *arg);
void REAL(spdk_env_thread_wait_all)(void);

static int
launched(void *ctx)
{
	struct launch l;
	int rc;

	__tsan_acquire(ctx);
	l = *(struct launch *)ctx;
	free(ctx);
	rc = l.fn(l.arg);
	__tsan_release(&g_ended);
	return rc;
}

int
WRAP(spdk_env_thread_launch_pinned)(uint32_t core, thread_start_fn fn, void *arg)
{
	struct launch *l = malloc(sizeof(*l));

	if (l == NULL) {
		return -ENOMEM;
	}
	l->fn = fn;
	l->arg = arg;
	__tsan_release(l);
	return REAL(spdk_env_thread_launch_pinned)(core, launched, l);
}

void
WRAP(spdk_env_thread_wait_all)(void)
{
	REAL(spdk_env_thread_wait_all)();
	__tsan_acquire(&g_ended);
}
