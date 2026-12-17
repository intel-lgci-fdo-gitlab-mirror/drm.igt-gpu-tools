// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * TEST: xe_bo_alloc
 * Category: Core
 * Mega feature: General
 * Sub-category: Memory
 * Functionality: BO allocation
 * Description: Tests for buffer object allocation in Xe driver
 */

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include "igt.h"

#include "lib/igt_syncobj.h"
#include "lib/intel_reg.h"
#include "lib/intel_pat.h"

#include "xe/xe_ioctl.h"
#include "xe/xe_query.h"

#include "xe_drm.h"
#define BO_BIND_BASE_ADDR	0x1a0000ull
#define SZ_4K_SHIFT	12
#define MAX_ALLOCATIONS 50000
#define N_BOS_PER_BIND	10
#define GB(x) (1024ULL * 1024ULL * 1024ULL * (x))
#define THREAD_VA_STRIDE GB(1)
#define MIN_BUFS_PER_PROC 2

#define USER_FENCE_VALUE 0xdeadbeefdeadbeefull
#define BO_STORE_VALUE(tag, child, idx) \
	(((uint32_t)(tag) << 24) | (((uint32_t)(child) & 0xff) << 16) | \
	 ((uint32_t)(idx) & 0xffff))

#define TIMEOUT_NS (30ULL * 1000000000ULL)
#define MAX_SRAM_TEST_SIZE GB(32)
#define MAX_PROCS 20

#define EXEC_BATCH_ADDR        0x300000ULL
#define EXEC_UFENCE_ADDR       0x400000ULL
#define STRESS_BIND_ADDR       0x40000000ULL

/**
 * SUBTEST: all-sizes-once
 * Description: Test all BO allocations sizes in test table
 * Test category: functionality test
 *
 * SUBTEST: rand-sizes-10
 * Description: Test 10 random BO allocation sizes in test table
 * Test category: functionality test
 *
 * SUBTEST: rand-sizes-100
 * Description: Test 100 random BO allocation sizes in test table
 * Test category: functionality test
 *
 * SUBTEST: rand-sizes-100-unaligned
 * Description: Test 100 random BO allocation sizes, with bind address not aligned to BO size
 * Test category: functionality test
 *
 * SUBTEST: rand-sizes-leak-100
 * Description: Allocate and retain 100 randomly sized BOs, then validate their contents
 * Test category: functionality test
 *
 * SUBTEST: rand-sizes-evict
 * Description: Allocate and retain random-sized BOs until VRAM is overcommitted, then validate them
 * Test category: functionality test
 *
 * SUBTEST: array-binds-rand-sizes-10
 * Description: Bind 10 batches of 10 random-sized BOs, each batch as a single array VM_BIND
 * Test category: functionality test
 *
 * SUBTEST: array-binds-rand-sizes-10-unaligned
 * Description: Bind 10 batches of 10 random-sized BOs, each batch as a single array VM_BIND,
 * with bind addresses unaligned to BO size
 * Test category: functionality test
 *
 * SUBTEST: array-binds-rand-sizes-evict
 * Description: Allocate and retain batches of 10 random-sized BOs, each bound
 * as a single array of binds, until VRAM is overcommitted, then validate them.
 * Test category: functionality test
 *
 * SUBTEST: threads-rand-sizes-50
 * Description: Create and bind 50 random-sized BOs from the size table on each
 * engine, one thread per engine.
 * Test category: stress test
 *
 * SUBTEST: threads-rand-sizes-50-unaligned
 * Description: Create and bind 50 random-sized BOs from the size table on each
 * engine, one thread per engine, with bind addresses unaligned to BO size.
 * Test category: stress test
 *
 * SUBTEST: threads-leak-binding-rand-sizes-50
 * Description: Create and bind 50 random-sized BOs from the size table on
 * each engine, one thread per engine, leaving the binding in place.
 * Test category: stress test
 *
 * SUBTEST: threads-leak-binding-rand-sizes-50-unaligned
 * Description: Create and bind 50 random-sized BOs from the size table on
 * each engine, one thread per engine, leaving the binding in place, with
 * bind address unaligned to BO size.
 * Test category: stress test
 *
 * SUBTEST: vm-oversubscribe-concurrent-bind
 * Description: Oversubscribe VRAM by concurrently binding arrays of deferred-backed
 * BOs from multiple processes, then validate successful binds with an exec
 * Test category: stress test
 */

#define N_ALLOC_SIZES	256
static uint64_t *alloc_sizes;

struct gem_bo {
	uint32_t handle;
	uint64_t size;
	uint32_t *ptr;
	uint64_t addr;
};

struct xe_oversubscribe_ctx {
	uint32_t vm_id;
	uint32_t exec_queue_id;
};

struct mem_bind_sync {
	struct gem_bo *bufs;
	int n_bufs;
	uint64_t *binds_ufence;
};

struct process_data {
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	int ready;
	int skipped;
	int late_skipped;
	int fault_count;
	int child_completed;
	int bind_oom_vram;
	int bind_oom_sram;
	uint64_t vram_bind_bytes;
	bool go;
	bool abort;
};

enum rendezvous_result {
	RENDEZVOUS_READY,
	RENDEZVOUS_LATE,
	RENDEZVOUS_ABORTED,
};

/*
 * Data-driven subtest matrix.
 *
 * Selects the test body run per GT for a test matrix entry.
 */
enum test_type {
	TYPE_ALL_SIZES,
	TYPE_RANDOM_SIZE,
	TYPE_ARRAY_BIND,
	TYPE_THREAD,
	TYPE_OVERSUBSCRIBE,
};

struct test_case {
	const char *name;
	int count; /* -1 means "until vram_per_process is hit" */
	uint32_t flags;
	enum test_type type;
	bool requires_evict_ram;
};

struct bo_group {
	struct bo_alloc *bos;
	int n_bos;
};

struct oversubscribe_params {
	int n_proc;
	int n_vram_bufs;
	int n_sram_bufs;
	uint64_t vram_size;
	uint64_t sram_size;
	uint64_t total_vram_demand;
};

#define LEAK_BINDING		(0x1 << 0)
#define LEAK_BO			(0x1 << 1)
#define EVICT			(0x1 << 2)
#define UNALIGNED		(0x1 << 3)
#define ARRAY_BIND		(0x1 << 4)

/*
 * Represents a single BO under test: its reserved VA range, the BO handle,
 * the CPU mapping obtained after binding, and its size. The prepare / bind
 * / execute steps below all operate on arrays of this struct so that the
 * same code path drives both a single BO (the original subtests) and an
 * "array of binds" of several BOs at once (the new array-binds subtests).
 */
struct bo_alloc {
	void *va_reserve;	/* raw mmap() reservation, kept only so it can
				 * be released again; never touched directly.
				 */
	size_t va_reserve_size;
	void *va;		/* fixed CPU mapping address used by mmap */
	uint64_t gpu_va;	/* GPU virtual address used by VM_BIND */
	void *map;		/* CPU mapping of the BO, valid after bind */
	uint64_t bo_size;
	uint32_t bo;
};

struct batch_data {
	uint32_t batch[16];
	uint64_t pad;
	uint32_t data;
};

struct thread_data {
	uint64_t va_base;
	pthread_t thread;
	pthread_mutex_t *mutex;
	pthread_cond_t *cond;
	struct drm_xe_engine_class_instance *hwe;
	int fd;
	int count;
	uint32_t vm;
	uint32_t flags;
	unsigned int seed;
	bool *go;
};

/*
 * Reserve a chunk of process address space to use as the VM bind address
 * for a BO, and hand back a pointer inside it aligned either to bo_size
 * ("aligned" case) or to 64K ("unaligned" case, i.e. deliberately not
 * aligned to bo_size).
 *
 * This replaces the previous use of aligned_alloc(bo_size, bo_size):
 * aligned_alloc() requires size to be a multiple of alignment, which
 * doesn't hold for most entries in alloc_sizes[] (multiples of 64K, not
 * generally powers of two), so the old "aligned" path was silently
 * returning a mis-aligned pointer for the majority of sizes tested.
 * Reserving with PROT_NONE also avoids committing real memory that just
 * gets thrown away once xe_bo_map_fixed() replaces it with the BO mapping.
 */
static void bo_alloc_reserve_va(struct bo_alloc *b, uint32_t flags, uint64_t va_base)
{
	uint64_t align = (flags & UNALIGNED) ? SZ_64K : b->bo_size;
	size_t reserve_size = b->bo_size + align;
	uintptr_t addr;
	uintptr_t aligned_addr;
	void *reserve;

	/*
	 * Keep each BO reservation in the caller-selected VA window so threads
	 * and per-process tests do not clash on random mmap addresses. The
	 * unaligned case still uses a 64 KiB alignment while the fixed address is
	 * only a hint to keep the ranges stable and non-overlapping.
	 */
	addr = ALIGN(va_base, align);
	reserve = mmap((void *)addr, reserve_size, PROT_NONE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (reserve == MAP_FAILED) {
		reserve = mmap(NULL, reserve_size, PROT_NONE,
			       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		igt_assert(reserve != MAP_FAILED);
		addr = (uintptr_t)reserve;
	}

	b->va_reserve = reserve;
	b->va_reserve_size = reserve_size;

	addr = (uintptr_t)reserve;

	/*
	 * Round up to the next multiple of 'align'.
	 * Works for arbitrary alignments, not just powers of two.
	 */
	aligned_addr = ((addr + align - 1) / align) * align;

	b->va = (void *)aligned_addr;
	b->gpu_va = to_user_pointer(b->va);

	igt_debug("reserve=0x%llx align=0x%llx bo_size=0x%llx\n", (unsigned long long)addr,
		  (unsigned long long)align, (unsigned long long)b->bo_size);

	igt_assert_eq_u64(b->gpu_va % align, 0);
}

static void init_pdata(struct process_data *pdata)
{
	pthread_mutexattr_t mattr;
	pthread_condattr_t cattr;

	pthread_mutexattr_init(&mattr);
	igt_assert_eq(pthread_mutexattr_setpshared(&mattr, PTHREAD_PROCESS_SHARED), 0);
	igt_assert_eq(pthread_mutexattr_setrobust(&mattr, PTHREAD_MUTEX_ROBUST), 0);
	igt_assert_eq(pthread_mutex_init(&pdata->mutex, &mattr), 0);
	pthread_mutexattr_destroy(&mattr);

	pthread_condattr_init(&cattr);
	igt_assert_eq(pthread_condattr_setpshared(&cattr, PTHREAD_PROCESS_SHARED), 0);
	igt_assert_eq(pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC), 0);
	igt_assert_eq(pthread_cond_init(&pdata->cond, &cattr), 0);
	pthread_condattr_destroy(&cattr);
	pdata->ready = 0;
	pdata->skipped = 0;
	pdata->late_skipped = 0;
	pdata->child_completed = 0;
	pdata->fault_count = 0;
	pdata->bind_oom_vram = 0;
	pdata->bind_oom_sram = 0;
	pdata->vram_bind_bytes = 0;
	pdata->go = false;
	pdata->abort = false;
}

/*
 * EOWNERDEAD means the previous owner died holding the robust mutex;
 * mark it consistent so this process can continue.
 */
static void pdata_lock(struct process_data *pdata)
{
	int ret = pthread_mutex_lock(&pdata->mutex);

	if (ret == EOWNERDEAD)
		igt_assert_eq(pthread_mutex_consistent(&pdata->mutex), 0);
	else
		igt_assert_eq(ret, 0);
}

static enum rendezvous_result process_ready_and_wait(struct process_data *pdata)
{
	struct timespec timeout;
	enum rendezvous_result result;
	int ret;

	pdata_lock(pdata);
	if (pdata->abort) {
		pthread_mutex_unlock(&pdata->mutex);
		return RENDEZVOUS_ABORTED;
	}
	/* Admission closes when the parent releases the ready group. */
	if (pdata->go) {
		pdata->late_skipped++;
		pthread_mutex_unlock(&pdata->mutex);
		return RENDEZVOUS_LATE;
	}
	pdata->ready++;
	pthread_cond_broadcast(&pdata->cond);
	clock_gettime(CLOCK_MONOTONIC, &timeout);
	timeout.tv_sec += 2 * TIMEOUT_NS / NSEC_PER_SEC;
	/* Give the parent time to time out and release the rendezvous first. */
	while (!pdata->go && !pdata->abort) {
		ret = pthread_cond_timedwait(&pdata->cond, &pdata->mutex, &timeout);
		if (ret == EOWNERDEAD) {
			igt_assert_eq(pthread_mutex_consistent(&pdata->mutex), 0);
			continue;
		}
		if (ret == ETIMEDOUT) {
			pdata->abort = true;
			pthread_cond_broadcast(&pdata->cond);
			break;
		}
		igt_assert_eq(ret, 0);
	}
	result = pdata->abort ? RENDEZVOUS_ABORTED : RENDEZVOUS_READY;
	pthread_mutex_unlock(&pdata->mutex);
	return result;
}

static void process_setup_failed(struct process_data *pdata, bool fault)
{
	pdata_lock(pdata);
	/* This will be incremented for all real error / OOM */
	pdata->skipped++;
	if (fault)
		pdata->fault_count++; /* Will be incremented for fault case */
	pthread_cond_broadcast(&pdata->cond);
	pthread_mutex_unlock(&pdata->mutex);
}

static void release_ready_processes(struct process_data *pdata, int n_proc)
{
	struct timespec timeout;
	int ret;

	pdata_lock(pdata);

	clock_gettime(CLOCK_MONOTONIC, &timeout);
	timeout.tv_sec += TIMEOUT_NS / NSEC_PER_SEC;
	/*
	 * Wait until all children have either reached VM Bind rendezvous
	 * Or, failed setup and exited the test path.
	 */
	while (!pdata->abort && (pdata->ready + pdata->skipped < n_proc)) {
		ret = pthread_cond_timedwait(&pdata->cond, &pdata->mutex, &timeout);
		if (ret == EOWNERDEAD) {
			igt_assert_eq(pthread_mutex_consistent(&pdata->mutex), 0);
			continue; /* re-check loop condition */
		} else if (ret == ETIMEDOUT) {
			igt_warn("Rendezvous timeout: Continuing with %d of %d children: (skipped=%d)\n",
				 pdata->ready, n_proc, pdata->skipped);
			break;
		}
		igt_assert_eq(ret, 0);
	}

	/* Release every successful child into VM_Bind at same time */
	pdata->go = true;
	pthread_cond_broadcast(&pdata->cond);
	pthread_mutex_unlock(&pdata->mutex);
}

static void create_exec_queue(int fd, struct xe_oversubscribe_ctx *ctx,
			      struct drm_xe_engine_class_instance *eci)
{
	ctx->exec_queue_id = xe_exec_queue_create(fd, ctx->vm_id, eci, 0);
}

static uint64_t *
vm_bind_bo_batch(int fd, struct xe_oversubscribe_ctx *ctx, struct gem_bo *bos, int n_bufs,
		 int *out_err)
{
	uint64_t *ufence;
	struct drm_xe_sync bind_sync;
	struct drm_xe_vm_bind_op *binds;
	int i;

	binds = calloc(n_bufs, sizeof(*binds));
	igt_assert(binds);

	ufence = calloc(1, sizeof(*ufence));
	igt_assert(ufence);
	bind_sync = (struct drm_xe_sync) {
		.type = DRM_XE_SYNC_TYPE_USER_FENCE,
		.flags = DRM_XE_SYNC_FLAG_SIGNAL,
		.addr = to_user_pointer(ufence),
		.timeline_value = 1,
	};

	for (i = 0; i < n_bufs; i++) {
		binds[i] = (struct drm_xe_vm_bind_op) {
			.obj = bos[i].handle,
			.range = bos[i].size,
			.addr = bos[i].addr,
			.op = DRM_XE_VM_BIND_OP_MAP,
		};
	}
	*out_err = __xe_vm_bind_array(fd, ctx->vm_id, 0, binds, n_bufs, &bind_sync, 1);
	free(binds);
	return ufence;
}

/*
 * Returns true if the binds succeeded or there was nothing to bind,
 * false on ENOMEM/ENOBUFS/ENOSPC, expected for VRAM/SRAM under
 * oversubscription.
 */
static bool bind_bos(int fd, struct xe_oversubscribe_ctx *ctx,
		     struct mem_bind_sync *bind, const char *mem_type, int child)
{
	int err = 0;

	if (!bind->n_bufs)
		return true;

	bind->binds_ufence = vm_bind_bo_batch(fd, ctx, bind->bufs, bind->n_bufs, &err);

	if (err == -ENOMEM || err == -ENOBUFS || err == -ENOSPC) {
		igt_info("Child %d: %s bind failed with expected OOM (%s), skipping exec\n",
			 child, mem_type, strerror(-err));
		return false;
	}
	/* Assert for any other error value */
	igt_assert_f(!err, "Child %d: unexpected %s bind error: %d (%s)\n", child, mem_type, err,
		     strerror(-err));

	xe_wait_ufence(fd, bind->binds_ufence, 1, 0, TIMEOUT_NS);
	return true;
}

static void cleanup_bo_resources(int fd, struct gem_bo *bo)
{
	if (bo->ptr) {
		igt_assert_eq(munmap(bo->ptr, bo->size), 0);
		bo->ptr = NULL;
	}
	if (bo->handle)
		gem_close(fd, bo->handle);
}

static int emit_bo_stores(uint32_t *batch, int pos, struct gem_bo *bufs, int n_bufs,
			  uint8_t tag, int child, int base)
{
	for (int i = 0; i < n_bufs; i++) {
		batch[pos++] = MI_STORE_DWORD_IMM_GEN4;
		batch[pos++] = lower_32_bits(bufs[i].addr);
		batch[pos++] = upper_32_bits(bufs[i].addr);
		batch[pos++] = BO_STORE_VALUE(tag, child, base + i);
	}
	return pos;
}

static void verify_bo_stores(int fd, struct gem_bo *bufs, int n_bufs, uint8_t tag, int child,
			     int base)
{
	for (int i = 0; i < n_bufs; i++) {
		uint32_t expected = BO_STORE_VALUE(tag, child, base + i);
		uint32_t *map = xe_bo_map(fd, bufs[i].handle, 4096);
		uint32_t got;

		got = map[0];
		munmap(map, 4096);
		igt_assert_f(got == expected,
			     "child %d BO %d (addr 0x%" PRIx64 "): got 0x%08x, expected 0x%08x\n",
			     child, base + i, bufs[i].addr, got, expected);
	}
}

/*
 * Non-asserting BO creation: returns 0 or -errno so the caller can treat
 * ENOMEM/ENOSPC under memory pressure as an expected setup skip.
 */
static int create_bo(int fd, uint32_t vm, struct gem_bo *bo, uint64_t size,
		     uint64_t addr, uint32_t placement, uint32_t create_flags,
		     bool map_now)
{
	bo->size = ALIGN(size, 4096);
	bo->handle = 0;
	bo->ptr = NULL;
	if (__xe_bo_create_caching(fd, vm, bo->size, placement, create_flags,
				   DRM_XE_GEM_CPU_CACHING_WC, &bo->handle))
		return -errno;
	bo->addr = addr;
	if (map_now)
		bo->ptr = xe_bo_map(fd, bo->handle, bo->size);
	return 0;
}

static int create_test_bos(int fd, struct xe_oversubscribe_ctx *ctx,
			   struct mem_bind_sync *bind, uint32_t placement,
			   uint64_t *addr)
{
	const char *mem_type = (placement & vram_memory(fd, 0)) ? "VRAM" : "SRAM";
	uint32_t create_flags = (placement & vram_memory(fd, 0)) ?
				DRM_XE_GEM_CREATE_FLAG_DEFER_BACKING |
				DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM : 0;
	int ret;

	for (int i = 0; i < bind->n_bufs; i++) {
		struct gem_bo *bo = &bind->bufs[i];

		ret = create_bo(fd, ctx->vm_id, bo, GB(1), *addr, placement,
				create_flags, false);
		if (ret) {
			bind->n_bufs = i;
			if (ret == -ENOMEM || ret == -ENOSPC) {
				/* Continue on OOM, expected when oversubscribing the VM */
				igt_info("%s allocation failed at buffer %d (OOM)\n", mem_type, i);
				break;
			}
			/* We are returning as this is a fail scenario */
			igt_warn("%s allocation failed at buffer %d: %s\n",
				 mem_type, i, strerror(-ret));
			return ret;
		}
		bo->ptr = NULL;
		bo->addr = *addr;
		*addr += bo->size;
		igt_debug("%s buffer %d created at 0x%016" PRIx64 "\n", mem_type, i, bo->addr);
	}
	return 0;
}

static void cleanup_sram_vram_objs(int fd, struct mem_bind_sync *vram_bind,
				   struct mem_bind_sync *sram_bind)
{
	for (int i = 0; i < vram_bind->n_bufs; i++)
		cleanup_bo_resources(fd, &vram_bind->bufs[i]);
	for (int i = 0; i < sram_bind->n_bufs; i++)
		cleanup_bo_resources(fd, &sram_bind->bufs[i]);
	free(vram_bind->bufs);
	free(sram_bind->bufs);
	if (vram_bind->binds_ufence)
		free(vram_bind->binds_ufence);
	if (sram_bind->binds_ufence)
		free(sram_bind->binds_ufence);
}

static bool calc_oversubscribe_params(int fd, struct oversubscribe_params *p)
{
	uint64_t target_vram, target_sram;
	uint64_t total_vram_bufs, total_sram_bufs, max_by_mem;

	p->vram_size = xe_visible_available_vram_size(fd, 0);
	p->sram_size = (uint64_t)igt_get_avail_ram_mb() << 20;
	/*
	 * Dynamically cap VRAM oversubscription so the overflow into system
	 * RAM stays within 25% of available RAM. Combined with the system
	 * RAM allocation target of up to 50%, this budgets at most 75% of
	 * available RAM, leaving at least 25% headroom. On small-VRAM
	 * platforms the 2x target fits within the cap and behavior is
	 * unchanged; on large-VRAM platforms (e.g. PVC) this reduces OOM risk.
	 */

	target_vram = min(p->vram_size * 2, p->vram_size + p->sram_size / 4);
	target_sram = min_t(uint64_t, p->sram_size * 50 / 100,
			    MAX_SRAM_TEST_SIZE);
	total_vram_bufs = target_vram / GB(1);
	total_sram_bufs = target_sram / GB(1);
	max_by_mem = min(total_vram_bufs / MIN_BUFS_PER_PROC,
			 total_sram_bufs / MIN_BUFS_PER_PROC);

	p->n_proc = min_t(int, max_by_mem, MAX_PROCS);
	/* Ensure we have minimum of 2 process */
	if (p->n_proc < 2) {
		igt_info("At least 2 processes are required for oversubscription.\n");
		return false;
	}
	p->n_vram_bufs = max_t(int, MIN_BUFS_PER_PROC, total_vram_bufs / p->n_proc);
	p->n_sram_bufs = max_t(int, MIN_BUFS_PER_PROC, total_sram_bufs / p->n_proc);
	p->total_vram_demand = (uint64_t)p->n_proc * p->n_vram_bufs * GB(1);
	return true;
}

/*
 * Create and bind the small BOs needed for the exec phase (batch, user
 * fence). Done before the rendezvous, so a transient ENOMEM here is
 * reported as a setup skip instead of killing the child after the
 * large binds, when memory pressure is highest.
 */
static int setup_exec_bos(int fd, uint32_t vm, int n_stores, struct gem_bo *batch_bo,
			  struct gem_bo *ufence_bo)
{
	struct gem_bo *bos[] = { batch_bo, ufence_bo };
	int ret;

	ret = create_bo(fd, vm, batch_bo, n_stores * 4 * sizeof(uint32_t) + 4096,
			EXEC_BATCH_ADDR, system_memory(fd), 0, true);
	if (ret)
		return ret;
	ret = create_bo(fd, vm, ufence_bo, 4096, EXEC_UFENCE_ADDR,
			system_memory(fd), 0, true);
	if (ret)
		return ret;

	memset(ufence_bo->ptr, 0, ufence_bo->size);

	for (int i = 0; i < ARRAY_SIZE(bos); i++) {
		ret = __xe_vm_bind_lr_sync(fd, vm, bos[i]->handle, 0, bos[i]->addr,
					   bos[i]->size, 0);
		if (ret)
			return ret;
	}
	return 0;
}

static void test_vm_oversubscribe_concurrent_bind(int fd)
{
	struct oversubscribe_params p;
	struct process_data *pdata;
	struct drm_xe_engine_class_instance eci;
	struct drm_xe_engine *engine;
	int fault_count, child_completed, bind_oom_vram, bind_oom_sram, skipped, late_skipped;
	uint64_t vram_bind_bytes;
	uint8_t run_tag;
	bool abort_stat;

	igt_require_f(xe_has_vram(fd), "Test needs VRAM (discrete GPU)\n");
	engine = xe_find_engine_by_class(fd, DRM_XE_ENGINE_CLASS_COPY);
	igt_require_f(engine, "No Copy engine available\n");
	eci = engine->instance;
	igt_require_f(calc_oversubscribe_params(fd, &p),
		      "Not enough VRAM/RAM for oversubscription test\n");
	igt_debug("VRAM size: %" PRIu64 "MB, System RAM available: %" PRIu64 "MB\n",
		  p.vram_size >> 20, p.sram_size >> 20);

	igt_debug("n_proc = %d\n", p.n_proc);
	igt_debug("VRAM: %" PRIu64 "GB\n", p.vram_size >> 30);
	igt_debug("VRAM demand: %" PRIu64 "MB (%.2fx oversubscription)\n",
		  p.total_vram_demand >> 20, (double)p.total_vram_demand / p.vram_size);
	igt_debug("Processes=%d VRAM_bufs=%d SRAM_bufs=%d\n", p.n_proc,
		  p.n_vram_bufs, p.n_sram_bufs);

	/* Nonzero top bit keeps markers distinct from zero-filled BOs. */
	run_tag = 0x80 | ((getpid() ^ time(NULL)) & 0x7f);
	igt_debug("BO marker run tag: 0x%02x\n", run_tag);

	pdata = mmap(NULL, sizeof(*pdata), PROT_READ | PROT_WRITE,
		     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	igt_assert(pdata != MAP_FAILED);
	init_pdata(pdata);

	igt_fork(child, p.n_proc) {
		struct xe_oversubscribe_ctx ctx = {0};
		int ret, fd_c;
		int pos = 0;
		uint64_t addr = STRESS_BIND_ADDR;
		struct gem_bo batch_bo = {0};
		struct gem_bo *vram_bufs, *sram_bufs;
		struct mem_bind_sync vram_bind = {0};
		struct mem_bind_sync sram_bind = {0};
		struct drm_xe_sync batch_syncs[1];
		struct drm_xe_exec exec;
		struct gem_bo ufence_bo = {0};

		vram_bufs = calloc(p.n_vram_bufs, sizeof(*vram_bufs));
		sram_bufs = calloc(p.n_sram_bufs, sizeof(*sram_bufs));
		igt_assert(vram_bufs && sram_bufs);

		fd_c = drm_open_driver(DRIVER_XE);

		ctx.vm_id = xe_vm_create(fd_c, DRM_XE_VM_CREATE_FLAG_LR_MODE, 0);
		create_exec_queue(fd_c, &ctx, &eci);
		vram_bind.bufs = vram_bufs;
		vram_bind.n_bufs = p.n_vram_bufs;
		sram_bind.bufs = sram_bufs;
		sram_bind.n_bufs = p.n_sram_bufs;

		ret = create_test_bos(fd_c, &ctx, &vram_bind, vram_memory(fd_c, 0), &addr);
		if (ret) {
			igt_info("Child %d failed to create VRAM BOs\n", child);
			process_setup_failed(pdata, true);
			goto cleanup;
		}

		ret = create_test_bos(fd_c, &ctx, &sram_bind, system_memory(fd_c), &addr);
		if (ret) {
			igt_info("Child %d failed to create SRAM BOs\n", child);
			process_setup_failed(pdata, true);
			goto cleanup;
		}

		if (vram_bind.n_bufs < MIN_BUFS_PER_PROC ||
		    sram_bind.n_bufs < MIN_BUFS_PER_PROC) {
			/*
			 * Skipping test as we have not met condition of
			 * MIN_BUFS_PER_PROC. We will keep track in the
			 * pdata->skipped count.
			 */
			igt_info("Child %d skipping no BOs allocated; VRAM/SRAM unavailable\n",
				 child);
			process_setup_failed(pdata, false);
			goto cleanup;
		}
		ret = setup_exec_bos(fd_c, ctx.vm_id, vram_bind.n_bufs + sram_bind.n_bufs,
				     &batch_bo, &ufence_bo);
		if (ret) {
			bool oom = ret == -ENOMEM || ret == -ENOSPC;

			if (oom)
				igt_info("Exec BO setup hit OOM (%s), skipping\n",
					 strerror(-ret));
			else
				igt_warn("Exec BO setup failed: %s\n", strerror(-ret));
			process_setup_failed(pdata, !oom);
			goto cleanup;
		}

		/*
		 * All allocations are complete. Report Ready and wait until every
		 * child has either reached this point or reported a setup failure,
		 * or the parent times out and releases the ready group.
		 */

		switch (process_ready_and_wait(pdata)) {
		case RENDEZVOUS_LATE:
			igt_info("Child %d missed rendezvous release, skipping bind + exec\n",
				 child);
			goto cleanup;
		case RENDEZVOUS_ABORTED:
			igt_info("Child %d, rendezvous aborted/timed out, skipping bind + exec\n",
				 child);
			process_setup_failed(pdata, true);
			goto cleanup;
		case RENDEZVOUS_READY:
			break;
		}

		pdata_lock(pdata);
		pdata->vram_bind_bytes += (uint64_t)vram_bind.n_bufs * GB(1);
		pthread_mutex_unlock(&pdata->mutex);

		/*
		 * SRAM mem is allocated at the bind time and competes with RAM, so
		 * OOM is expected for either bind.
		 */
		if (!bind_bos(fd_c, &ctx, &vram_bind, "VRAM", child)) {
			pdata_lock(pdata);
			pdata->bind_oom_vram++;
			pthread_mutex_unlock(&pdata->mutex);
			goto cleanup;
		}
		if (!bind_bos(fd_c, &ctx, &sram_bind, "SRAM", child)) {
			pdata_lock(pdata);
			pdata->bind_oom_sram++;
			pthread_mutex_unlock(&pdata->mutex);
			goto cleanup;
		}

		igt_assert((vram_bind.n_bufs + sram_bind.n_bufs) * 4 + 1 <=
			   batch_bo.size / sizeof(uint32_t));
		pos = emit_bo_stores(batch_bo.ptr, 0, vram_bind.bufs, vram_bind.n_bufs, run_tag,
				     child, 0);
		pos = emit_bo_stores(batch_bo.ptr, pos, sram_bind.bufs, sram_bind.n_bufs, run_tag,
				     child, vram_bind.n_bufs);
		batch_bo.ptr[pos++] = MI_BATCH_BUFFER_END;

		batch_syncs[0] = (struct drm_xe_sync){
			.type = DRM_XE_SYNC_TYPE_USER_FENCE,
			.flags = DRM_XE_SYNC_FLAG_SIGNAL,
			.addr = ufence_bo.addr,
			.timeline_value = USER_FENCE_VALUE,
		};

		exec = (struct drm_xe_exec) {
			.exec_queue_id = ctx.exec_queue_id,
			.num_syncs = 1,
			.syncs = (uintptr_t)batch_syncs,
			.address = batch_bo.addr,
			.num_batch_buffer = 1,
		};

		ret = igt_ioctl(fd_c, DRM_IOCTL_XE_EXEC, &exec);
		igt_assert_f(ret == 0, "xe_exec failed unexpectedly: %s (%d)\n",
			     strerror(errno), errno);
		xe_wait_ufence(fd_c, (uint64_t *)ufence_bo.ptr, USER_FENCE_VALUE, ctx.exec_queue_id,
			       TIMEOUT_NS);
		verify_bo_stores(fd_c, vram_bind.bufs, vram_bind.n_bufs, run_tag, child, 0);
		verify_bo_stores(fd_c, sram_bind.bufs, sram_bind.n_bufs, run_tag, child,
				 vram_bind.n_bufs);
		pdata_lock(pdata);
		pdata->child_completed++;
		pthread_mutex_unlock(&pdata->mutex);
cleanup:
		cleanup_bo_resources(fd_c, &ufence_bo);
		cleanup_bo_resources(fd_c, &batch_bo);
		cleanup_sram_vram_objs(fd_c, &vram_bind, &sram_bind);
		xe_exec_queue_destroy(fd_c, ctx.exec_queue_id);
		xe_vm_destroy(fd_c, ctx.vm_id);
		drm_close_driver(fd_c);
	}

	release_ready_processes(pdata, p.n_proc);
	/* Wait for specified sec to kill the hanging child process */
	igt_waitchildren_timeout(5 * TIMEOUT_NS / NSEC_PER_SEC, "Oversubscription child failed");
	fault_count = pdata->fault_count;
	child_completed = pdata->child_completed;
	bind_oom_sram = pdata->bind_oom_sram;
	bind_oom_vram = pdata->bind_oom_vram;
	abort_stat = pdata->abort;
	skipped = pdata->skipped;
	late_skipped = pdata->late_skipped;
	vram_bind_bytes = pdata->vram_bind_bytes;

	pthread_cond_destroy(&pdata->cond);
	pthread_mutex_destroy(&pdata->mutex);
	igt_assert_eq(munmap(pdata, sizeof(*pdata)), 0);

	igt_info("Oversubscribe summary : %d processes\n", p.n_proc);
	igt_info("=> Faulted Process(unexpected error): %d\n", fault_count);
	igt_info("=> Skipped during setup (OOM cases) %d\n", skipped - fault_count);
	igt_info("=> Skipped during Rendezvous (late arrivals) %d\n", late_skipped);
	igt_info("=> Bind failed, VRAM OOM (ENOMEM/ENOSPC) %d\n", bind_oom_vram);
	igt_info("=> Bind failed, SRAM OOM (ENOMEM/ENOSPC) %d\n", bind_oom_sram);
	igt_info("=> VRAM bind demand: %" PRIu64 "MB of %" PRIu64 "MB available\n",
		 vram_bind_bytes >> 20, p.vram_size >> 20);
	igt_info("Successfully completed oversubscription process (exec + verify) %d\n",
		 child_completed);

	igt_assert_f(!abort_stat, "Child rendezvous wait timed out\n");
	igt_assert_f(fault_count == 0, "%d children hit fault\n", fault_count);
	igt_require_f(vram_bind_bytes > p.vram_size,
		      "VRAM bind demand %" PRIu64 "MB did not exceed available %" PRIu64 "MB\n",
		      vram_bind_bytes >> 20, p.vram_size >> 20);

	igt_assert_f(child_completed >= 2,
		     "Only %d/%d processes completed exec+verify (min 2 process needed)\n",
		     child_completed, p.n_proc);
}

static void alloc_sizes_init(void)
{
	int i;

	alloc_sizes = malloc(sizeof(*alloc_sizes) * N_ALLOC_SIZES);

	/* For now just do increments of 64k */
	for (i = 0; i < N_ALLOC_SIZES; ++i)
		alloc_sizes[i] = 0x10000ull * (i + 1);
}

static void alloc_sizes_fini(void)
{
	free(alloc_sizes);
}

static uint32_t wkey = 0xc0ffeeull;
#define WRITE_VALUE(page)	(((wkey) << 8) | (page))

static void check_exec_data(void *ptr, int n_pages)
{
	int i;

	for (i = 0; i < n_pages; ++i) {
		struct batch_data *data = ptr + i * SZ_4K;

		igt_assert_eq(data->data, WRITE_VALUE(i));
	}
}

static void bo_alloc_release_va(struct bo_alloc *b)
{
	if (!b->va_reserve || !b->va_reserve_size)
		return;
	munmap(b->va_reserve, b->va_reserve_size);
	b->va_reserve = NULL;
	b->va_reserve_size = 0;
}

/*
 * PREPARE step: allocate the VA range and create the BO. Doesn't touch the
 * GPU. vm is passed through unbound to xe_bo_create() exactly as before:
 * non-evict BOs are created VM-private, evict BOs are created external so
 * they can be freely rebound after being evicted.
 */
static void create_bo_arr(int fd, uint32_t vm, struct bo_alloc *bos, int n_bos, uint16_t gt_id,
			  uint32_t flags, uint64_t start_va)
{
	uint64_t alignment = xe_get_default_alignment(fd);
	uint32_t create_flags;
	int i;

	igt_assert(n_bos > 0);
	create_flags = DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM;

	for (i = 0; i < n_bos; i++) {
		igt_assert_f(bos[i].bo_size,
			     "BO[%d] has zero size\n", i);

		bos[i].bo_size = ALIGN(bos[i].bo_size, alignment);
		bo_alloc_reserve_va(&bos[i], flags, start_va + (i * alignment));
		bos[i].map = NULL;

		bos[i].bo = xe_bo_create(fd, vm,
					 bos[i].bo_size,
					 vram_if_possible(fd, gt_id),
					 create_flags);

		igt_assert_f(bos[i].bo,
			     "Failed to create BO[%d]: gt=%u size=%#llx gpu_va=%#llx\n",
			     i, gt_id, (unsigned long long)bos[i].bo_size,
			     (unsigned long long)bos[i].gpu_va);
	}
}

/* Bind BOs one VM_BIND each; signal only after the last */
static int test_bind_individual(int fd, uint32_t vm, struct bo_alloc *bos, int n_bos)
{
	struct drm_xe_sync sync = {
		.type = DRM_XE_SYNC_TYPE_SYNCOBJ,
		.flags = DRM_XE_SYNC_FLAG_SIGNAL,
		.handle = syncobj_create(fd, 0),
	};
	int i, ret, j;

	for (i = 0; i < n_bos; i++) {
		struct drm_xe_sync *bind_sync = NULL;
		uint32_t num_syncs = 0;

		igt_debug("bind[%d/%d] size=%llu MiB va=0x%llx bo=%u\n", i, n_bos,
			  (unsigned long long)(bos[i].bo_size >> 20),
			  (unsigned long long)bos[i].gpu_va,
			  bos[i].bo);

		/*
		 * Signal only after the last async bind.
		 * VM bind operations on the same VM are ordered.
		 */
		if (i == n_bos - 1) {
			bind_sync = &sync;
			num_syncs = 1;
		}

		ret = __xe_vm_bind(fd, vm, 0, bos[i].bo, 0, bos[i].gpu_va, bos[i].bo_size,
				   DRM_XE_VM_BIND_OP_MAP, 0, bind_sync, num_syncs, 0,
				   (uint8_t)-1, 0);
		if (ret == -ENOMEM || ret == -ENOSPC) {
			igt_debug("VM Bind failed at BO[%d]: ret=%d (%s)\n",
				  i, ret, strerror(-ret));
			for (j = 0; j < i; j++)
				xe_vm_unbind_sync(fd, vm, 0, bos[j].gpu_va, bos[j].bo_size);
			syncobj_destroy(fd, sync.handle);
			return ret;
		}
		igt_assert_eq(ret, 0);
	}

	igt_assert_f(syncobj_wait(fd, &sync.handle, 1, INT64_MAX, 0, NULL),
		     "Timed out waiting for async VM binds\n");

	syncobj_destroy(fd, sync.handle);

	return 0;
}

/*
 * Binds all BOs with a single array of binds VM BIND ioctl
 * (n_bos must be greater than 1). Returns -ENOMEM/-ENOSPC
 * to the caller under memory pressure; any other error
 * fails the test.
 */
static int test_bind_array(int fd, uint32_t vm,
			   struct bo_alloc *bos, int n_bos)
{
	struct drm_xe_vm_bind_op *bind_ops;
	struct drm_xe_sync sync = {
		.type = DRM_XE_SYNC_TYPE_SYNCOBJ,
		.flags = DRM_XE_SYNC_FLAG_SIGNAL,
		.handle = syncobj_create(fd, 0),
	};
	int i, ret;

	igt_assert(n_bos > 1);

	bind_ops = calloc(n_bos, sizeof(*bind_ops));
	igt_assert(bind_ops);

	for (i = 0; i < n_bos; i++) {
		igt_assert_f(bos[i].bo,
			     "BO[%d] was not created before bind\n", i);

		igt_assert_f(bos[i].bo_size,
			     "BO[%d] has zero size\n", i);

		bind_ops[i] = (struct drm_xe_vm_bind_op) {
			.obj = bos[i].bo,
			.obj_offset = 0,
			.range = bos[i].bo_size,
			.addr = bos[i].gpu_va,
			.op = DRM_XE_VM_BIND_OP_MAP,
			.flags = 0,
			.pat_index = intel_get_pat_idx_wb(fd),
		};

		igt_debug("Bind op[%d]: bo=%u size=%#llx addr=%#llx\n", i, bos[i].bo,
			  (unsigned long long)bos[i].bo_size,
			  (unsigned long long)bos[i].gpu_va);
	}

	ret = __xe_vm_bind_array(fd, vm, 0, bind_ops, n_bos, &sync, 1);
	if (ret) {
		if (ret == -ENOMEM || ret == -ENOSPC) {
			igt_info("Out of memory while bind %d %s\n", ret, strerror(-ret));
			goto out;
		}

		igt_assert_f(false, "Array VM_BIND failed: ret=%d (%s)\n",
			     ret, strerror(-ret));
	}

	igt_assert_f(syncobj_wait(fd, &sync.handle, 1, INT64_MAX, 0, NULL),
		     "Timed out waiting for array VM_BIND\n");

out:
	syncobj_destroy(fd, sync.handle);
	free(bind_ops);

	return ret;
}

static int test_bind(int fd, uint32_t vm, struct bo_alloc *bos, int n_bos, uint32_t flags)
{
	if ((flags & ARRAY_BIND) && n_bos > 1)
		return test_bind_array(fd, vm, bos, n_bos);

	return test_bind_individual(fd, vm, bos, n_bos);
}

/*
 * UNBIND step: unbind each BO synchronously.
 * This path intentionally avoids array-unbind ioctls for stability.
 * BO in the batch.
 */
static void test_unbind(int fd, uint32_t vm, struct bo_alloc *bos, int n_bos)
{
	int i;

	igt_assert(n_bos > 0);

	for (i = 0; i < n_bos; ++i)
		xe_vm_unbind_sync(fd, vm, 0, bos[i].gpu_va, bos[i].bo_size);
}

/*
 * Map every BO after binding.
 *
 * gpu_va is also used as the fixed CPU virtual address, following the
 * original test design.
 */
static void test_map_bos(int fd, struct bo_alloc *bos, int n_bos)
{
	int i;

	for (i = 0; i < n_bos; i++) {
		bos[i].map = xe_bo_map_fixed(fd,
					     bos[i].bo,
					     bos[i].bo_size,
					     bos[i].gpu_va);

		igt_assert_f(bos[i].map != MAP_FAILED,
			     "Failed to map BO[%d]: bo=%u size=%#llx address=%#llx\n",
			     i, bos[i].bo,
			     (unsigned long long)bos[i].bo_size,
			     (unsigned long long)bos[i].gpu_va);
	}
}

/*
 * Build and submit one batch for every 4 KiB page of one BO.
 */
static void execute_bo(int fd, uint32_t exec_queue,
		       struct bo_alloc *bo)
{
	struct drm_xe_sync sync = {
		.type = DRM_XE_SYNC_TYPE_SYNCOBJ,
		.flags = DRM_XE_SYNC_FLAG_SIGNAL,
		.handle = syncobj_create(fd, 0),
	};
	struct drm_xe_exec exec = {
		.num_batch_buffer = 1,
		.exec_queue_id = exec_queue,
		.num_syncs = 0,
		.syncs = to_user_pointer(&sync),
	};
	const uint64_t batch_offset =
		offsetof(struct batch_data, batch);
	const uint64_t data_offset =
		offsetof(struct batch_data, data);
	int n_pages = bo->bo_size >> SZ_4K_SHIFT;
	int i;

	for (i = 0; i < n_pages; i++) {
		struct batch_data *data;
		uint64_t page_addr;
		uint64_t batch_addr;
		uint64_t data_addr;
		int b = 0;

		data = (void *)((char *)bo->map + i * SZ_4K);

		page_addr = bo->gpu_va + (i * SZ_4K);
		batch_addr = page_addr + batch_offset;
		data_addr = page_addr + data_offset;

		memset(data, 0, sizeof(*data));

		data->batch[b++] = MI_STORE_DWORD_IMM_GEN4;
		data->batch[b++] = lower_32_bits(data_addr);
		data->batch[b++] = upper_32_bits(data_addr);
		data->batch[b++] = WRITE_VALUE(i);
		data->batch[b++] = MI_BATCH_BUFFER_END;

		igt_assert(b <= ARRAY_SIZE(data->batch));

		exec.address = batch_addr;

		/*
		 * Signal only after the final page submission.
		 */
		exec.num_syncs = i == n_pages - 1 ? 1 : 0;

		xe_exec(fd, &exec);
	}

	igt_assert_f(syncobj_wait(fd, &sync.handle, 1,
				  INT64_MAX, 0, NULL),
		     "Timed out waiting for BO execution\n");

	check_exec_data(bo->map, n_pages);

	syncobj_destroy(fd, sync.handle);
}

static void execute_multi_bos(int fd, uint32_t exec_queue,
			      struct bo_alloc *bos, int n_bos)
{
	int i;

	test_map_bos(fd, bos, n_bos);

	for (i = 0; i < n_bos; i++)
		execute_bo(fd, exec_queue, &bos[i]);
}

static void bo_release(int fd, struct bo_alloc *b)
{
	if (b->map)
		munmap(b->map, b->bo_size);
	if (b->bo)
		gem_close(fd, b->bo);
	bo_alloc_release_va(b);
}

/*
 * Runs prepare + bind + execute for n_bos BOs at once (n_bos == 1
 * reproduces the original single-BO behaviour). If LEAK_BINDING is not
 * set, unbinds afterwards. If LEAK_BO is set, the BOs are left mapped and
 * bound and returned to the caller (as an array the caller owns and must
 * eventually pass to check_leak_multi_group()/free()); otherwise they're torn down
 * immediately and NULL is returned.
 */
static struct bo_alloc *test_alloc_sizes(int fd, uint32_t vm, uint32_t exec_q,
					 uint16_t gt_id, uint64_t *sizes,
					 int n_bos, uint32_t flags, uint64_t va_base)
{
	struct bo_alloc *bos;
	int i, ret;

	bos = calloc(n_bos, sizeof(*bos));
	igt_assert(bos);

	for (i = 0; i < n_bos; ++i)
		bos[i].bo_size = sizes[i];

	create_bo_arr(fd, vm, bos, n_bos, gt_id, flags, va_base);
	ret = test_bind(fd, vm, bos, n_bos, flags);
	if (ret == -ENOMEM || ret == -ENOSPC)
		goto cleanup;

	igt_assert_eq(ret, 0);
	execute_multi_bos(fd, exec_q, bos, n_bos);

	if (!(flags & LEAK_BINDING))
		test_unbind(fd, vm, bos, n_bos);

cleanup:

	if (ret || !(flags & LEAK_BO)) {
		for (i = 0; i < n_bos; ++i)
			bo_release(fd, &bos[i]);
		free(bos);
		return NULL;
	}

	return bos;
}

/* Thin single-BO wrapper: keeps the existing call sites unchanged. */
static struct bo_alloc *test_alloc_size(int fd, uint32_t vm, uint32_t q,
					uint16_t gt_id, uint64_t bo_size,
					uint32_t flags, uint64_t va_base)
{
	struct bo_alloc *bos = test_alloc_sizes(fd, vm, q, gt_id, &bo_size,
						1, flags, va_base);

	/* Caller only ever gets/frees a single struct, so unwrap it. */
	if (bos) {
		struct bo_alloc *b = malloc(sizeof(*b));

		igt_assert(b);
		*b = bos[0];
		free(bos);
		return b;
	}

	return NULL;
}

static void validate_bo_leak(int fd, uint32_t vm, struct bo_alloc *bos,
			     int n_bos, uint32_t flags)
{
	int i, ret;

	for (i = 0; i < n_bos; ++i)
		check_exec_data(bos[i].map, bos[i].bo_size >> SZ_4K_SHIFT);

	/* Rebind to force migration back to VRAM and re-read through the CPU
	 * mapping to confirm contents survived the eviction.
	 */
	if (flags & EVICT) {
		ret = test_bind(fd, vm, bos, n_bos, flags);
		if (ret == -ENOMEM || ret == -ENOSPC) {
			igt_info("OOM Rebind of %d BOs skipped: %d (%s), skipping\n",
				 n_bos, ret, strerror(-ret));
		} else {
			igt_assert_eq(ret, 0);

			for (i = 0; i < n_bos; ++i)
				check_exec_data(bos[i].map, bos[i].bo_size >> SZ_4K_SHIFT);

			test_unbind(fd, vm, bos, n_bos);
		}
	}

	for (i = 0; i < n_bos; ++i)
		bo_release(fd, &bos[i]);
}

static void check_leak_multi_group(int fd, uint32_t vm, struct bo_group **groups,
				   int count, uint32_t flags)
{
	int i;

	for (i = 0; i < count; ++i) {
		if (!groups[i])
			continue;

		validate_bo_leak(fd, vm, groups[i]->bos, groups[i]->n_bos, flags);
		free(groups[i]->bos);
		free(groups[i]);
	}
}

static void alloc_rand_size_bos(int fd, struct drm_xe_engine_class_instance *hwe,
				int count, int n_per_bind, uint64_t vram_target,
				uint32_t flags)
{
	struct bo_group **leaks = NULL;
	uint32_t vm, q;
	uint64_t vram_used = 0;
	int i, max_batches = (count == -1) ? MAX_ALLOCATIONS : count;

	igt_assert(n_per_bind > 0 && n_per_bind <= N_BOS_PER_BIND);
	igt_assert(count > 0 || ((flags & EVICT) && (flags & LEAK_BO)));
	leaks = malloc(sizeof(*leaks) * max_batches);
	igt_assert(leaks);

	vm = xe_vm_create(fd, 0, 0);
	q = xe_exec_queue_create(fd, vm, hwe, 0);

	for (i = 0; i < count || vram_used < vram_target; ++i) {
		uint64_t sizes[N_BOS_PER_BIND];
		struct bo_alloc *bos;
		int j;

		igt_assert(i < max_batches);

		for (j = 0; j < n_per_bind; ++j)
			sizes[j] = alloc_sizes[rand() % N_ALLOC_SIZES];

		bos = test_alloc_sizes(fd, vm, q, hwe->gt_id, sizes, n_per_bind, flags,
				       BO_BIND_BASE_ADDR);
		if (bos) {
			leaks[i] = malloc(sizeof(*leaks[i]));
			igt_assert(leaks[i]);

			leaks[i]->bos = bos;
			leaks[i]->n_bos = n_per_bind;
			for (j = 0; j < n_per_bind; ++j)
				vram_used += bos[j].bo_size;
		} else {
			leaks[i] = NULL;
		}
	}

	check_leak_multi_group(fd, vm, leaks, i, flags);

	xe_exec_queue_destroy(fd, q);
	xe_vm_destroy(fd, vm);
	free(leaks);
}

static void all_sizes_once(int fd, struct drm_xe_engine_class_instance *hwe)
{
	uint32_t vm, q;
	int i;

	vm = xe_vm_create(fd, 0, 0);
	q = xe_exec_queue_create(fd, vm, hwe, 0);

	for (i = 0; i < N_ALLOC_SIZES; ++i)
		test_alloc_size(fd, vm, q, hwe->gt_id, alloc_sizes[i], 0, BO_BIND_BASE_ADDR);

	xe_exec_queue_destroy(fd, q);
	xe_vm_destroy(fd, vm);
}

static void *bo_alloc_thread_fn(void *data)
{
	struct thread_data *t = data;
	uint32_t q;
	uint64_t va = t->va_base;
	int i;

	pthread_mutex_lock(t->mutex);
	while (!*t->go)
		pthread_cond_wait(t->cond, t->mutex);
	pthread_mutex_unlock(t->mutex);

	q = xe_exec_queue_create(t->fd, t->vm, t->hwe, 0);

	for (i = 0; i < t->count; ++i) {
		uint64_t size = alloc_sizes[rand_r(&t->seed) % N_ALLOC_SIZES];

		test_alloc_size(t->fd, t->vm, q, t->hwe->gt_id,
				size, t->flags, va);
		va += size;
	}

	xe_exec_queue_destroy(t->fd, q);

	return NULL;
}

static void run_threaded_bo_alloc_test(int fd, int count, uint32_t flags)
{
	struct drm_xe_engine_class_instance *hwe;
	struct drm_xe_engine_class_instance **engines;
	struct thread_data *threads_data;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	bool begin_work = false;
	int n_found = 0, n_threads = 0, i, ret;

	igt_assert(!(flags & LEAK_BO));
	xe_for_each_engine(fd, hwe)
		n_found++;

	igt_assert(n_found > 0);

	engines = calloc(n_found, sizeof(*engines));
	igt_assert(engines);

	i = 0;
	xe_for_each_engine(fd, hwe)
		engines[i++] = hwe;

	threads_data = calloc(n_found, sizeof(*threads_data));
	igt_assert(threads_data);

	ret = pthread_mutex_init(&mutex, NULL);
	igt_assert_eq(ret, 0);
	ret = pthread_cond_init(&cond, NULL);
	igt_assert_eq(ret, 0);

	for (i = 0; i < n_found; ++i) {
		threads_data[i].mutex = &mutex;
		threads_data[i].cond = &cond;
		threads_data[i].hwe = engines[i];
		threads_data[i].fd = fd;
		threads_data[i].count = count;
		threads_data[i].vm = xe_vm_create(fd, 0, 0);
		threads_data[i].flags = flags;
		threads_data[i].go = &begin_work;
		threads_data[i].seed = i + 1;
		threads_data[i].va_base = BO_BIND_BASE_ADDR + (uint64_t)i * THREAD_VA_STRIDE;
		ret = pthread_create(&threads_data[i].thread, NULL, bo_alloc_thread_fn,
				     &threads_data[i]);
		igt_assert_eq(ret, 0);
		n_threads++;
	}
	ret = pthread_mutex_lock(&mutex);
	igt_assert_eq(ret, 0);
	begin_work = true;
	ret = pthread_cond_broadcast(&cond);
	igt_assert_eq(ret, 0);
	ret = pthread_mutex_unlock(&mutex);
	igt_assert_eq(ret, 0);

	for (i = 0; i < n_threads; ++i) {
		ret = pthread_join(threads_data[i].thread, NULL);
		igt_assert_eq(ret, 0);
	}

	for (i = 0; i < n_found; ++i) {
		if (threads_data[i].vm)
			xe_vm_destroy(fd, threads_data[i].vm);
	}

	ret = pthread_cond_destroy(&cond);
	igt_assert_eq(ret, 0);
	ret = pthread_mutex_destroy(&mutex);
	igt_assert_eq(ret, 0);
	free(threads_data);
	free(engines);
}

static void run_gt_dynamic_subtests(int fd, const struct test_case *t)
{
	struct drm_xe_engine_class_instance *hwe;
	uint16_t seen_gt[64];
	int n_seen = 0, j;
	bool dup;
	uint64_t vram_target;

	if (t->requires_evict_ram) {
		igt_require(xe_has_vram(fd));
		igt_require(igt_get_avail_ram_mb() >=
			    (xe_visible_vram_size(fd, 0) >> 20) / 2);
	}

	/*
	 * These tests only care about which GT (and  therefore which VRAM region,
	 * via gt_id -> vram_if_possible()) the BO ends up on, not which specific
	 * engine issues the exec. So run once per distinct gt_id instead of once
	 * per engine: on single-GT parts that's one dynamic child same as before,
	 * and on multi-tile parts it exercises every tile's VRAM instead of silently
	 * only ever hitting whichever GT the first engine happened to belong to
	 */
	xe_for_each_engine(fd, hwe) {
		dup = false;

		for (j = 0; j < n_seen; ++j) {
			if (seen_gt[j] == hwe->gt_id) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;

		igt_assert(n_seen < ARRAY_SIZE(seen_gt));
		seen_gt[n_seen++] = hwe->gt_id;

		/* 1.5x visible VRAM of this GT so EVICT exceeds capacity by half */
		vram_target = (t->flags & EVICT) ?
				xe_visible_vram_size(fd, hwe->gt_id) * 3 / 2 : 0;

		igt_dynamic_f("gt%u", hwe->gt_id) {
			switch (t->type) {
			case TYPE_ALL_SIZES:
				all_sizes_once(fd, hwe);
				break;
			case TYPE_RANDOM_SIZE:
				alloc_rand_size_bos(fd, hwe, t->count, 1, vram_target, t->flags);
				break;
			case TYPE_ARRAY_BIND:
				alloc_rand_size_bos(fd, hwe, t->count, N_BOS_PER_BIND,
						    vram_target, t->flags);
				break;
			default:
				igt_assert_f(0, "Unhandled test type %d\n", t->type);
			}
		}
	}
}

/*
 * Data-driven subtest matrix.
 *
 * TYPE_ALL_SIZES / TYPE_RANDOM_SIZE / TYPE_ARRAY_BIND entries become a
 * subtest with one dynamic child per GT
 *
 * TYPE_THREAD entries are plain subtests: run_threaded_bo_alloc_test()
 * already spawn one thread per engine, so it covers every engine
 * by itself.
 */

static const struct test_case test_matrix[] = {
	{ "all-sizes-once", 0, 0, TYPE_ALL_SIZES, false },
	{ "rand-sizes-10", 10, 0, TYPE_RANDOM_SIZE, false },
	{ "rand-sizes-100", 100, 0, TYPE_RANDOM_SIZE, false },
	{ "rand-sizes-100-unaligned", 100, UNALIGNED, TYPE_RANDOM_SIZE, false },
	{ "rand-sizes-leak-100", 100, LEAK_BO, TYPE_RANDOM_SIZE, false },
	{ "rand-sizes-evict", -1, LEAK_BO | EVICT, TYPE_RANDOM_SIZE, true },
	{ "array-binds-rand-sizes-10", 10, ARRAY_BIND | LEAK_BO, TYPE_ARRAY_BIND, false },
	{ "array-binds-rand-sizes-10-unaligned", 10, ARRAY_BIND | LEAK_BO | UNALIGNED,
	   TYPE_ARRAY_BIND, false },
	{ "array-binds-rand-sizes-evict", -1, ARRAY_BIND | LEAK_BO | EVICT, TYPE_ARRAY_BIND, true },
	{ "threads-rand-sizes-50", 50, 0, TYPE_THREAD, false },
	{ "threads-rand-sizes-50-unaligned", 50, UNALIGNED, TYPE_THREAD, false },
	{ "threads-leak-binding-rand-sizes-50", 50, LEAK_BINDING, TYPE_THREAD, false },
	{ "threads-leak-binding-rand-sizes-50-unaligned", 50, LEAK_BINDING | UNALIGNED,
	   TYPE_THREAD, false },
	{ "vm-oversubscribe-concurrent-bind", 0, 0, TYPE_OVERSUBSCRIBE, false },
};

int igt_main()
{
	int fd, i;

	igt_fixture() {
		fd = drm_open_driver(DRIVER_XE);
		alloc_sizes_init();
	}

	for (i = 0; i < ARRAY_SIZE(test_matrix); ++i) {
		const struct test_case *t = &test_matrix[i];

		switch (t->type) {
		case TYPE_THREAD:
			igt_subtest_f("%s", t->name)
				run_threaded_bo_alloc_test(fd, t->count, t->flags);
			break;
		case TYPE_OVERSUBSCRIBE:
			igt_subtest_f("%s", t->name)
				test_vm_oversubscribe_concurrent_bind(fd);
			break;
		case TYPE_ALL_SIZES:
		case TYPE_RANDOM_SIZE:
		case TYPE_ARRAY_BIND:
			igt_subtest_with_dynamic_f("%s", t->name)
				run_gt_dynamic_subtests(fd, t);
			break;
		default:
			igt_assert_f(0, "Unhandled test type %d\n", t->type);
		}
	}

	igt_fixture() {
		alloc_sizes_fini();
		drm_close_driver(fd);
	}
}
