/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2023 Intel Corporation
 */

#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "igt_core.h"
#include "igt_debugfs.h"
#include "igt_sysfs.h"
#include "lib/intel_chipset.h"
#include "xe_gt.h"
#include "xe_ioctl.h"
#include "xe_query.h"

#ifdef __linux__
#include <sys/sysmacros.h>
#else
#define minor(__v__) ((__v__) & 0xff)
#endif

/**
 * has_xe_gt_reset:
 * @fd: open xe drm file descriptor
 *
 * Check gt force reset sysfs entry is available or not
 *
 * Returns: reset sysfs entry available
 */
bool has_xe_gt_reset(int fd)
{
	int reset_fd;
	int gt;

	xe_for_each_gt(fd, gt) {
		reset_fd = igt_debugfs_gt_open(fd, gt, "force_reset", O_WRONLY);
		if (reset_fd == -1)
			return false;
		close(reset_fd);
	}

	return true;
}

static void xe_force_gt_reset(int fd, int gt, bool sync)
{
	const char *attr = sync ? "force_reset_sync" : "force_reset";
	int dir = igt_debugfs_gt_dir(fd, gt);
	int len;

	igt_assert_neq(dir, -1);
	len = igt_sysfs_write(dir, attr, "1", 1);
	close(dir);
	igt_assert_eq(len, 1);
}

/**
 * xe_force_gt_reset_async:
 * @fd: the Xe DRM file descriptor
 * @gt: the GT identifier
 *
 * This function forces a reset on the selected GT.
 * It does not wait for the reset completion.
 */
void xe_force_gt_reset_async(int fd, int gt)
{
	xe_force_gt_reset(fd, gt, false);
}

/**
 * xe_force_gt_reset_async:
 * @fd: the Xe DRM file descriptor
 * @gt: the GT identifier
 *
 * This function forces a reset on the selected GT.
 * It will wait until the reset completes.
 */
void xe_force_gt_reset_sync(int fd, int gt)
{
	xe_force_gt_reset(fd, gt, true);
}

/**
 * xe_force_gt_reset_all:
 *
 * Forces reset of all the GT's.
 */
void xe_force_gt_reset_all(int xe_fd)
{
	int gt;

	xe_for_each_gt(xe_fd, gt)
		xe_force_gt_reset_async(xe_fd, gt);
}

/**
 * xe_hang_ring:
 * @fd: open xe drm file descriptor
 * @ring: execbuf ring flag
 *
 * This helper function injects a hanging batch into @ring. It returns a
 * #igt_hang_t structure which must be passed to xe_post_hang_ring() for
 * hang post-processing (after the gpu hang interaction has been tested).
 *
 * Returns:
 * Structure with helper internal state for xe_post_hang_ring().
 */
igt_hang_t xe_hang_ring(int fd, uint64_t ahnd, uint32_t ctx, int ring,
				unsigned int flags)
{
	uint16_t class;
	uint32_t vm;
	unsigned int exec_queue;
	igt_spin_t *spin_t;

	vm = xe_vm_create(fd, 0, 0);

	switch (ring) {
	case I915_EXEC_DEFAULT:
		if (IS_PONTEVECCHIO(intel_get_drm_devid(fd)))
			class = DRM_XE_ENGINE_CLASS_COPY;
		else
			class = DRM_XE_ENGINE_CLASS_RENDER;
		break;
	case I915_EXEC_RENDER:
		if (IS_PONTEVECCHIO(intel_get_drm_devid(fd)))
			igt_skip("Render engine not supported on this platform.\n");
		else
			class = DRM_XE_ENGINE_CLASS_RENDER;
		break;
	case I915_EXEC_BLT:
		class = DRM_XE_ENGINE_CLASS_COPY;
		break;
	case I915_EXEC_BSD:
		class = DRM_XE_ENGINE_CLASS_VIDEO_DECODE;
		break;
	case I915_EXEC_VEBOX:
		class = DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE;
		break;
	default:
		igt_assert_f(false, "Unknown engine: %x", (uint32_t) flags);
	}

	exec_queue = xe_exec_queue_create_class(fd, vm, class);

	spin_t = igt_spin_new(fd, .ahnd = ahnd, .engine = exec_queue, .vm = vm,
				.flags = IGT_SPIN_NO_PREEMPTION);
	return (igt_hang_t){ spin_t, exec_queue, 0, flags };
}

/**
 * xe_post_hang_ring:
 * @fd: open xe drm file descriptor
 * @arg: hang state from xe_hang_ring()
 *
 * This function does the necessary post-processing after a gpu hang injected
 * with xe_hang_ring().
 */
void xe_post_hang_ring(int fd, igt_hang_t arg)
{
	xe_exec_queue_destroy(fd, arg.ctx);
	xe_vm_destroy(fd, arg.spin->vm);
}

/**
 * xe_gt_stats_get_count:
 * @fd: open xe drm file descriptor
 * @gt: gt_id
 * @stat: name of the stat of which counter is needed
 *
 * This function returns the counter for a given stat.
 */
int xe_gt_stats_get_count(int fd, int gt, const char *stat)
{
	FILE *f;
	struct stat st;
	char tlb_path[4096];
	char path[256];
	int count;

	igt_assert_eq(fstat(fd, &st), 0);

	sprintf(path, "/sys/kernel/debug/dri/%d/gt%d/stats",
		minor(st.st_rdev), gt);
	f = fopen(path, "r");

	if (!f) {
		igt_warn("Failed to open /sys/kernel/debug/dri/%d/gt%d/stats",
			 minor(st.st_rdev), gt);
		return -1;
	}

	while (fgets(tlb_path, sizeof(tlb_path), f)) {
		if (strstr(tlb_path, stat) != NULL) {
			sscanf(tlb_path, "%*[^:]: %d", &count);
			break;
		}
	}

	fclose(f);

	return count;
}

/**
 * xe_gt_is_in_c6:
 * @fd: pointer to xe drm fd
 * @gt: gt number
 *
 * Check if GT is in C6 state
 */
bool xe_gt_is_in_c6(int fd, int gt)
{
	char gt_c_state[16];
	int gt_fd;

	gt_fd = xe_sysfs_gt_open(fd, gt);
	igt_assert(gt_fd >= 0);
	igt_assert(igt_sysfs_scanf(gt_fd, "gtidle/idle_status", "%s", gt_c_state) == 1);
	close(gt_fd);

	if (!strcmp(gt_c_state, "gt-c6"))
		return true;

	igt_debug("GT%d C-state is %s\n", gt, gt_c_state);
	errno = 0;

	return false;
}

/**
 * xe_gt_wait_c6_stable:
 * @fd: pointer to xe drm fd
 * @gt: gt number
 * @stable_ms: time in ms the GT has to stay in C6 without interruption,
 *	       at least 50 since the idle residency counter has 1ms resolution
 * @timeout_ms: maximum time in ms to wait for such a stable window
 *
 * Wait until @gt reports "gt-c6" in every sample (polled every 10ms) during
 * a window of at least @stable_ms and, additionally, the idle residency
 * counter advanced by at least 95% of that window. This is stronger than
 * xe_gt_is_in_c6(), which can be satisfied by a single transient visit to C6
 * while the GT is still being woken up by deferred work (e.g. the teardown of
 * resources released by a previous test). Whenever the condition is violated
 * the window is restarted.
 *
 * Returns: true if a stable window was observed within @timeout_ms, false
 * otherwise.
 */
bool xe_gt_wait_c6_stable(int fd, int gt, unsigned int stable_ms,
			  unsigned int timeout_ms)
{
	struct timespec t_begin, t_pre, t_post, t_win = {};
	unsigned long res_win = 0, res;
	char state[16];
	bool in_window = false, ret = false;
	int gt_fd;

	igt_assert(stable_ms >= 50);

	gt_fd = xe_sysfs_gt_open(fd, gt);
	igt_assert(gt_fd >= 0);

	clock_gettime(CLOCK_MONOTONIC, &t_begin);
	do {
		unsigned long elapsed;

		igt_assert(igt_sysfs_scanf(gt_fd, "gtidle/idle_status", "%15s",
					   state) == 1);
		/*
		 * Bracket the residency read with timestamps: the window
		 * is measured from the end of the first read to the start
		 * of the last one, so being preempted around the reads can
		 * only make the check more lenient, never fail it.
		 */
		clock_gettime(CLOCK_MONOTONIC, &t_pre);
		igt_assert(igt_sysfs_scanf(gt_fd, "gtidle/idle_residency_ms",
					   "%lu", &res) == 1);
		clock_gettime(CLOCK_MONOTONIC, &t_post);

		if (strcmp(state, "gt-c6")) {
			in_window = false;
		} else if (!in_window) {
			t_win = t_post;
			res_win = res;
			in_window = true;
		} else {
			elapsed = igt_time_elapsed(&t_win, &t_pre) * MSEC_PER_SEC;
			if (elapsed >= stable_ms) {
				/* +1: the counter is truncated to whole ms */
				if ((res - res_win + 1) * 100 >= elapsed * 95) {
					ret = true;
					break;
				}
				/* C6 counter did not follow, start over */
				t_win = t_post;
				res_win = res;
			}
		}

		usleep(10 * 1000);
		clock_gettime(CLOCK_MONOTONIC, &t_post);
	} while (igt_time_elapsed(&t_begin, &t_post) * MSEC_PER_SEC < timeout_ms);

	close(gt_fd);
	if (ret)
		igt_debug("GT%d C6 stable after %.0fms\n", gt,
			  igt_time_elapsed(&t_begin, &t_post) * MSEC_PER_SEC);
	else
		igt_info("GT%d C6 NOT stable after %.0fms (timeout %ums)\n", gt,
			 igt_time_elapsed(&t_begin, &t_post) * MSEC_PER_SEC,
			 timeout_ms);
	errno = 0;

	return ret;
}

/**
 * xe_gt_dump_debug_info:
 * @fd: open xe drm file descriptor
 * @gt: gt number
 *
 * Dumps the hw_engines and powergate_info debugfs entries for @gt via
 * igt_info, so they are printed unconditionally on both FAIL and SKIP paths.
 * Always returns false, so it can be OR'd with the result of an igt_wait()
 * condition to dump state only when the wait fails.
 *
 * Return: always false
 */
bool xe_gt_dump_debug_info(int fd, int gt)
{
	char *info;
	int dir;

	dir = igt_debugfs_gt_dir(fd, gt);
	if (dir < 0)
		return false;

	info = igt_sysfs_get(dir, "hw_engines");
	if (info) {
		igt_info("GT%d hw_engines:\n%s\n", gt, info);
		free(info);
	}

	info = igt_sysfs_get(dir, "powergate_info");
	if (info) {
		igt_info("powergate_info:\n%s\n", info);
		free(info);
	}

	close(dir);

	return false;
}

/**
 * xe_gt_fill_engines_by_class:
 * @fd: pointer to xe drm fd
 * @gt: gt number
 * @class: engine class to use to filter engines
 * @eci: output argument to copy engines to
 *
 * Fill out @drm_xe_engine_class_instance with all the engines in @gt that have
 * a certain @class.
 *
 * Return: number of engines that match the gt and clas
 */
int xe_gt_fill_engines_by_class(int fd, int gt, int class,
				struct drm_xe_engine_class_instance eci[static XE_MAX_ENGINE_INSTANCE])
{
	struct drm_xe_engine_class_instance *hwe;
	int n = 0;

	xe_for_each_engine(fd, hwe)
		if (hwe->engine_class == class && hwe->gt_id == gt)
			eci[n++] = *hwe;

	return n;
}

/**
 * xe_gt_count_engines_by_class:
 * @fd: pointer to xe drm fd
 * @gt: gt number
 * @class: engine class to use to filter engines
 *
 * Count number of engines in @gt that have a certain @class.
 *
 * Return: number of engines that match the gt and clas
 */
int xe_gt_count_engines_by_class(int fd, int gt, int class)
{
	struct drm_xe_engine_class_instance *hwe;
	int n = 0;

	xe_for_each_engine(fd, hwe)
		if (hwe->engine_class == class && hwe->gt_id == gt)
			n++;

	return n;
}

/**
 * xe_gt_set_freq:
 * @fd: pointer to xe drm fd
 * @gt_id: GT id
 * @freq_name: which GT freq(min, max) to change
 * @freq: value of freq to set
 *
 * Set GT min/max frequency. Function will assert if the sysfs node is
 * not found.
 *
 * Return: success or failure
 */
int xe_gt_set_freq(int fd, int gt_id, const char *freq_name, uint32_t freq)
{
	int ret = -EAGAIN;
	char freq_attr[NAME_MAX];
	int gt_fd;

	snprintf(freq_attr, sizeof(freq_attr), "freq0/%s_freq", freq_name);
	gt_fd = xe_sysfs_gt_open(fd, gt_id);
	igt_assert_lte(0, gt_fd);

	while (ret == -EAGAIN)
		ret = igt_sysfs_printf(gt_fd, freq_attr, "%u", freq);

	close(gt_fd);

	return ret;
}

/**
 * xe_gt_set_ignore_eff_freq:
 * @fd: Xe drm fd
 * @gt_id: GT id
 * @val: Value to set ignore_eff_freq
 *
 * Set ignore_eff_freq sysfs node.
 *
 * Return: success or failure
 */
int xe_gt_set_ignore_eff_freq(int fd, int gt_id, uint32_t val)
{
	int ret;
	int gt_fd;

	gt_fd = xe_sysfs_gt_open(fd, gt_id);
	igt_assert_lte(0, gt_fd);

	ret = igt_sysfs_printf(gt_fd, "freq0/ignore_eff_freq", "%u", val);
	close(gt_fd);

	return ret;
}

/**
 * xe_gt_get_ignore_eff_freq:
 * @fd: Xe drm fd
 * @gt_id: GT id
 *
 * Get ignore_eff_freq. Function will assert if the sysfs node is
 * not found.
 *
 * Return: ignore_eff_freq value
 */
uint32_t xe_gt_get_ignore_eff_freq(int fd, int gt_id)
{
	int ret;
	int gt_fd;
	uint32_t ignore_eff_freq;

	igt_debug("Opening attr: freq0/ignore_eff_freq\n");
	gt_fd = xe_sysfs_gt_open(fd, gt_id);
	igt_assert_lte(0, gt_fd);

	ret = igt_sysfs_scanf(gt_fd, "freq0/ignore_eff_freq", "%u", &ignore_eff_freq);
	igt_assert_eq(ret, 1);

	igt_debug("gt%d: ignore_eff_freq %u\n", gt_id, ignore_eff_freq);

	close(gt_fd);

	return ignore_eff_freq;
}

/**
 * xe_gt_get_freq:
 * @fd: pointer to xe drm fd
 * @gt_id: GT id
 * @freq_name: which GT freq(min, max, act, cur) to read
 *
 * Read the min/max/act/cur/rp0/rpn/rpe GT frequencies. Function will
 * assert if the sysfs node is not found.
 *
 * Return: GT frequency value
 */
uint32_t xe_gt_get_freq(int fd, int gt_id, const char *freq_name)
{
	uint32_t freq;
	int err = -EAGAIN;
	char freq_attr[NAME_MAX];
	int gt_fd;

	snprintf(freq_attr, sizeof(freq_attr), "freq0/%s_freq", freq_name);
	gt_fd = xe_sysfs_gt_open(fd, gt_id);
	igt_assert_lte(0, gt_fd);

	while (err == -EAGAIN)
		err = igt_sysfs_scanf(gt_fd, freq_attr, "%u", &freq);

	igt_assert_eq(err, 1);

	igt_debug("gt%d: %s freq %u\n", gt_id, freq_name, freq);
	close(gt_fd);

	return freq;
}
