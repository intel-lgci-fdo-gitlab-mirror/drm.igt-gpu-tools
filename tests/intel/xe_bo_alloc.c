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
 */

#define N_ALLOC_SIZES	256
static uint64_t *alloc_sizes;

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
			igt_debug("VM Bind failed at BO[%d]: ret=%d errno=%d (%s)\n",
				  i, ret, errno, strerror(-ret));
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
			igt_info("Out of memory while bind %d", ret);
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
					 int n_bos, uint32_t flags,  uint64_t va_base)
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
			igt_info("Rebind of %d BOs failed: %d (%s), skipping\n",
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
