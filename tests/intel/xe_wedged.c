// SPDX-License-Identifier: MIT
/*
 * Copyright © 2024 Intel Corporation
 */

/**
 * TEST: cause fake gt reset failure which put Xe device in wedged state
 * Category: Core
 * Mega feature: General Core features
 * Sub-category: driver
 * Functionality: wedged
 * Test category: functionality test
 */

#include <limits.h>
#include <dirent.h>
#include <libudev.h>
#include <poll.h>

#include "igt.h"
#include "igt_device.h"
#include "igt_kmod.h"
#include "igt_sriov_device.h"
#include "igt_syncobj.h"
#include "igt_sysfs.h"

#include "xe_drm.h"
#include "xe/xe_gt.h"
#include "xe/xe_ioctl.h"
#include "xe/xe_query.h"
#include "xe/xe_spin.h"

static char pci_slot[NAME_MAX];

static void cold_reset_restore(int sig)
{
	char path[PATH_MAX];
	int dir;

	snprintf(path, sizeof(path), "/sys/kernel/debug/dri/%s", pci_slot);
	dir = open(path, O_RDONLY);
	if (dir >= 0) {
		igt_sysfs_write(dir, "wedge_cold_reset/probability", "0", 1);
		igt_sysfs_write(dir, "wedge_cold_reset/times", "1", 1);
		igt_debugfs_write(dir, "wedge_cold_reset/verbose", "2");
		close(dir);
	}

	igt_kmod_rebind("xe", pci_slot);
}

static void ignore_wedged_in_dmesg(void)
{
	/*
	 * The wedged flow intentionally triggers a recoverable GT fault/CAT dump
	 * while the reset attempt fails. Ignore the specific transient fault lines
	 * emitted by that path: the GT header, the per-fault details, and the
	 * corresponding CAT response.
	 */
	igt_emit_ignore_dmesg_regex("CRITICAL: Xe has declared device [0-9A-Fa-f:.]* as wedged"
				    "|GT[0-9A-Fa-f]*: reset failed .-ECANCELED"
				    "|GT[0-9A-Fa-f]*: Failed to submit"
				    "|Modules linked in:"
				    "|__pfx___drm_"
				    /* SIGID-based logging (newer kernels) */
				    "|-ECANCELED.* GT: reset failed"
				    "|-EIO. WEDGED: Device declared wedged"
				    "|IOCTLs and executions are now blocked"
				    "|Tile[0-9]+: GT[0-9A-Fa-f]*:$"
				    "|ASID: [0-9]+"
				    "|Faulted Address: 0x[0-9A-Fa-f]+"
				    "|FaultType: [0-9]+"
				    "|AccessType: [0-9]+"
				    "|FaultLevel: [0-9]+"
				    "|EngineClass: [0-9]+ [a-z]+"
				    "|EngineInstance: [0-9]+"
				    "|Tile[0-9]+: GT[0-9A-Fa-f]*: Fault response: Unsuccessful -EINVAL"
				    "|Tile[0-9]+: GT[0-9A-Fa-f]*: Engine memory CAT error"
				    "|Tile[0-9]+: GT[0-9A-Fa-f]*: GuC: Uncorrectable"
				    "|GT[0-9A-Fa-f]*: Invalid gsc header in proxy reply"
				    "|SIGID=[0-9]+ .*GT: reset failed"
				    "|SIGID=102"
				    "|cold-reset wedge injected"
				    "|SIGID=203");
}

static void force_wedged(int fd)
{
	igt_debugfs_write(fd, "fail_gt_reset/probability", "100");
	igt_debugfs_write(fd, "fail_gt_reset/times", "2");

	xe_force_gt_reset_async(fd, 0);
	sleep(1);
}

/*
 * The card index may change across rebind and the bound device is wedged, so
 * predict it: DRM reuses the lowest minor that is not held by another device.
 */
static void predict_card_name_after_rebind(char *card, size_t len)
{
	char path[PATH_MAX], real[PATH_MAX];
	unsigned int idx;

	for (idx = 0; idx < 64; idx++) {
		snprintf(path, sizeof(path), "/sys/class/drm/card%u", idx);

		/* Free slot, or our own card which gets released by the unbind */
		if (!realpath(path, real) || strstr(real, pci_slot))
			break;
	}

	snprintf(card, len, "card%u", idx);
}

static void wait_for_wedged_uevent(struct udev_monitor *mon, const char *card)
{
	struct udev_device *dev;
	const char *prop_val;
	const char *dev_path;
	struct pollfd poll_fd = {
		.fd = udev_monitor_get_fd(mon),
		.events = POLLIN
	};
	bool event_received = false;
	int timeout_secs = 30;

	igt_until_timeout(timeout_secs) {
		if (poll(&poll_fd, 1, 1000) <= 0)
			continue;

		dev = udev_monitor_receive_device(mon);
		if (!dev)
			continue;

		prop_val = udev_device_get_property_value(dev, "WEDGED");
		dev_path = udev_device_get_property_value(dev, "DEVPATH");

		if (prop_val && !strcmp(prop_val, "cold-reset")) {
			event_received = true;
			igt_assert_f(dev_path &&
				     !strcmp(strrchr(dev_path, '/') + 1, card),
				     "Expected '%s' in DEVPATH '%s'",
				     card, dev_path);
			udev_device_unref(dev);
			break;
		}

		udev_device_unref(dev);
	}

	igt_cleanup_uevents(mon);

	igt_assert_f(event_received,
		     "Timeout waiting for cold-reset-wedged event after %d seconds",
		     timeout_secs);
}

static void test_spinner_after_recovery(int fd)
{
	uint64_t ahnd;
	igt_spin_t *spin;

	ahnd = intel_allocator_open(fd, 0, INTEL_ALLOCATOR_RELOC);
	spin = igt_spin_new(fd, .ahnd = ahnd);

	igt_spin_free(fd, spin);
	put_ahnd(ahnd);
}

static int simple_ioctl(int fd)
{
	int ret;

	struct drm_xe_vm_create create = {
		.extensions = 0,
		.flags = 0,
	};

	ret = igt_ioctl(fd, DRM_IOCTL_XE_VM_CREATE, &create);

	if (ret == 0)
		xe_vm_destroy(fd, create.vm_id);

	return ret;
}

static void
simple_exec(int fd, struct drm_xe_engine_class_instance *eci)
{
	uint32_t vm;
	uint64_t addr = 0x1a0000;
	struct drm_xe_sync sync[2] = {
		{ .type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, },
		{ .type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, },
	};
	struct drm_xe_exec exec = {
		.num_batch_buffer = 1,
		.num_syncs = 2,
		.syncs = to_user_pointer(sync),
	};
	uint64_t batch_offset, batch_addr, sdi_offset, sdi_addr;
	uint32_t exec_queue;
	uint32_t syncobjs;
	size_t bo_size;
	uint32_t bo = 0;
	struct {
		uint32_t batch[16];
		uint64_t pad;
		uint32_t data;
	} *data;
	int b;

	vm = xe_vm_create(fd, 0, 0);

	bo_size = sizeof(*data) * 2;
	bo_size = xe_bb_size(fd, bo_size);
	bo = xe_bo_create(fd, vm, bo_size,
			  vram_if_possible(fd, eci->gt_id),
			  DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM);
	data = xe_bo_map(fd, bo, bo_size);

	exec_queue = xe_exec_queue_create(fd, vm, eci, 0);

	syncobjs = syncobj_create(fd, 0);
	sync[0].handle = syncobj_create(fd, 0);

	xe_vm_bind_async(fd, vm, 0, bo, 0, addr,
			 bo_size, sync, 1);

	batch_offset = (char *)&data[0].batch - (char *)data;
	batch_addr = addr + batch_offset;
	sdi_offset = (char *)&data[0].data - (char *)data;
	sdi_addr = addr + sdi_offset;

	b = 0;
	data[0].batch[b++] = MI_STORE_DWORD_IMM_GEN4;
	data[0].batch[b++] = sdi_addr;
	data[0].batch[b++] = sdi_addr >> 32;
	data[0].batch[b++] = 0xc0ffee;
	data[0].batch[b++] = MI_BATCH_BUFFER_END;
	igt_assert(b <= ARRAY_SIZE(data[0].batch));

	sync[0].flags &= ~DRM_XE_SYNC_FLAG_SIGNAL;
	sync[1].flags |= DRM_XE_SYNC_FLAG_SIGNAL;
	sync[1].handle = syncobjs;

	exec.exec_queue_id = exec_queue;
	exec.address = batch_addr;

	syncobj_reset(fd, &syncobjs, 1);

	xe_exec(fd, &exec);

	igt_assert(syncobj_wait(fd, &syncobjs, 1, INT64_MAX, 0, NULL));
	igt_assert_eq(data[0].data, 0xc0ffee);
	igt_assert(syncobj_wait(fd, &sync[0].handle, 1, INT64_MAX, 0, NULL));
	sync[0].flags |= DRM_XE_SYNC_FLAG_SIGNAL;
	xe_vm_unbind_async(fd, vm, 0, 0, addr, bo_size, sync, 1);
	igt_assert(syncobj_wait(fd, &sync[0].handle, 1, INT64_MAX, 0, NULL));
	igt_assert_eq(data[0].data, 0xc0ffee);

	syncobj_destroy(fd, sync[0].handle);
	syncobj_destroy(fd, syncobjs);
	xe_exec_queue_destroy(fd, exec_queue);
	munmap(data, bo_size);
	gem_close(fd, bo);
	xe_vm_destroy(fd, vm);
}

static void
simple_hang(int fd, struct drm_xe_sync *sync)
{
	struct drm_xe_engine_class_instance *eci = &xe_engine(fd, 0)->instance;
	uint32_t vm;
	uint64_t addr = 0x1a0000;
	struct drm_xe_exec exec_hang = {
		.num_batch_buffer = 1,
	};
	uint64_t spin_offset;
	uint32_t hang_exec_queue;
	size_t bo_size;
	uint32_t bo = 0;
	struct {
		struct xe_spin spin;
		uint32_t batch[16];
		uint64_t pad;
		uint32_t data;
	} *data;
	struct xe_spin_opts spin_opts = { .preempt = false };
	int err;

	if (sync) {
		exec_hang.syncs = to_user_pointer(sync);
		exec_hang.num_syncs = 1;
	}

	vm = xe_vm_create(fd, 0, 0);
	bo_size = xe_bb_size(fd, sizeof(*data));
	bo = xe_bo_create(fd, vm, bo_size,
			  vram_if_possible(fd, eci->gt_id),
			  DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM);
	data = xe_bo_map(fd, bo, bo_size);
	hang_exec_queue = xe_exec_queue_create(fd, vm, eci, 0);

	spin_offset = (char *)&data[0].spin - (char *)data;
	spin_opts.addr = addr + spin_offset;
	xe_spin_init(&data[0].spin, &spin_opts);
	exec_hang.exec_queue_id = hang_exec_queue;
	exec_hang.address = spin_opts.addr;

	do {
		err =  igt_ioctl(fd, DRM_IOCTL_XE_EXEC, &exec_hang);
	} while (err && errno == ENOMEM);
}

/**
 * SUBTEST: basic-wedged
 * Description: Force Xe device wedged after injecting a failure in GT reset
 */
/**
 * SUBTEST: wedged-at-any-timeout
 * Description: Force Xe device wedged after a simple guc timeout
 */
/**
 * SUBTEST: wedged-mode-toggle
 * Description: Test wedged.mode=1 after testing wedged.mode=2
 */
/**
 * SUBTEST: basic-wedged-read
 * Description: Read wedged_mode debugfs
 */
/**
 * SUBTEST: cold-reset-wedged
 * Description: Inject a cold reset wedge and validate cold-reset uevent
 */
int igt_main()
{
	struct drm_xe_engine_class_instance *hwe;
	int fd;

	igt_fixture() {
		fd = drm_open_driver(DRIVER_XE);
		igt_device_get_pci_slot_name(fd, pci_slot);
	}

	igt_subtest("basic-wedged") {
		igt_require(igt_debugfs_exists(fd, "fail_gt_reset/probability",
					       O_RDWR));
		igt_debugfs_write(fd, "fail_gt_reset/verbose", "1");

		igt_assert_eq(simple_ioctl(fd), 0);
		ignore_wedged_in_dmesg();

		force_wedged(fd);
		igt_assert_neq(simple_ioctl(fd), 0);

		drm_close_driver(fd);
		igt_kmod_rebind("xe", pci_slot);
		fd = drm_open_driver(DRIVER_XE);

		igt_assert_eq(simple_ioctl(fd), 0);
		xe_for_each_engine(fd, hwe)
			simple_exec(fd, hwe);
	}

	igt_subtest_f("wedged-at-any-timeout") {
		struct drm_xe_sync hang_sync = {
			.type = DRM_XE_SYNC_TYPE_SYNCOBJ,
			.flags = DRM_XE_SYNC_FLAG_SIGNAL,
		};
		int err;

		igt_require(igt_debugfs_exists(fd, "wedged_mode", O_RDWR));
		igt_require(!intel_is_vf_device(fd));

		igt_debugfs_write(fd, "wedged_mode", "2");
		igt_skip_on_f(igt_sriov_is_pf(fd) && errno == EPERM,
			      "On PF, upon-any-hang-no-reset (2) wedged mode is restricted to debug builds only\n");

		ignore_wedged_in_dmesg();

		hang_sync.handle = syncobj_create(fd, 0);

		simple_hang(fd, &hang_sync);

		/*
		 * Wait for the hang to be detected.  If the hang has already
		 * taken place, this will return ECANCELED and we can just move
		 * on immediately.
		 */
		err = syncobj_wait_err(fd, &hang_sync.handle, 1, INT64_MAX, 0);
		if (err)
			igt_assert_eq(err, -ECANCELED);

		/* Other ioctls should also be returning ECANCELED now */
		igt_assert_neq(simple_ioctl(fd), 0);
		igt_assert_eq(errno, ECANCELED);

		/*
		 * Rebind the device and ensure proper operation is restored
		 * for all engines.
		 */
		drm_close_driver(fd);
		igt_kmod_rebind("xe", pci_slot);
		fd = drm_open_driver(DRIVER_XE);

		igt_assert_eq(simple_ioctl(fd), 0);
		xe_for_each_engine(fd, hwe)
			simple_exec(fd, hwe);
	}

	igt_subtest_f("wedged-mode-toggle") {
		igt_require(igt_debugfs_exists(fd, "wedged_mode", O_RDWR));
		igt_require(!intel_is_vf_device(fd));

		igt_debugfs_write(fd, "wedged_mode", "2");
		igt_skip_on_f(igt_sriov_is_pf(fd) && errno == EPERM,
			      "On PF, upon-any-hang-no-reset (2) wedged mode is restricted to debug builds only\n");

		igt_assert_eq(simple_ioctl(fd), 0);
		igt_debugfs_write(fd, "wedged_mode", "1");
		ignore_wedged_in_dmesg();
		simple_hang(fd, NULL);
		igt_assert_eq(simple_ioctl(fd), 0);
	}

	igt_subtest_f("basic-wedged-read") {
		char str[150] = {0};

		igt_require(igt_debugfs_exists(fd, "wedged_mode", O_RDONLY));

		igt_debugfs_read(fd, "wedged_mode", str);
		igt_assert_f(str[0] != '\0', "Failed to read wedged_mode from debugfs!\n");
	}

	igt_subtest_f("cold-reset-wedged") {
		struct udev_monitor *mon;
		char card[NAME_MAX];

		errno = 0;
		igt_skip_on_f(!IS_CRESCENTISLAND(intel_get_drm_devid(fd)),
			      "cold-reset-wedged is only supported on Crescent Island (CRI)\n");
		igt_require(igt_debugfs_exists(fd, "wedge_cold_reset/probability",
					       O_RDWR));
		igt_install_exit_handler(cold_reset_restore);

		igt_debugfs_write(fd, "wedge_cold_reset/verbose", "1");
		igt_debugfs_write(fd, "wedge_cold_reset/probability", "100");
		igt_debugfs_write(fd, "wedge_cold_reset/times", "1");

		ignore_wedged_in_dmesg();
		mon = igt_watch_uevents();

		predict_card_name_after_rebind(card, sizeof(card));

		drm_close_driver(fd);
		igt_kmod_rebind("xe", pci_slot);
		wait_for_wedged_uevent(mon, card);
		/*
		 * Bind again to restore device operation. The first wedge decrements
		 * times to zero, disabling further fault injection even though
		 * probability remains at 100.
		 */
		igt_kmod_bind("xe", pci_slot);

		fd = drm_open_driver(DRIVER_XE);
		test_spinner_after_recovery(fd);
	}

	igt_fixture() {
		if (igt_debugfs_exists(fd, "fail_gt_reset/probability", O_RDWR)) {
			igt_debugfs_write(fd, "fail_gt_reset/probability", "0");
			igt_debugfs_write(fd, "fail_gt_reset/times", "1");
		}

		if (igt_debugfs_exists(fd, "wedge_cold_reset/probability", O_RDWR)) {
			igt_debugfs_write(fd, "wedge_cold_reset/probability", "0");
			igt_debugfs_write(fd, "wedge_cold_reset/times", "1");
		}

		/* Tests might have failed, force a rebind before exiting */
		drm_close_driver(fd);
		igt_kmod_rebind("xe", pci_slot);
	}
}
