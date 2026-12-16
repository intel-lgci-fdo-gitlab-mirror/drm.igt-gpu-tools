/*
 * Copyright © 2015 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * Author:
 *    Antti Koskipaa <antti.koskipaa@linux.intel.com>
 *
 */

/**
 * TEST: kms pm backlight
 * Category: Display
 * Description: Basic backlight sysfs test
 * Driver requirement: i915, xe
 * Mega feature: Display Power Management
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h> /* for POSIX basename */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "igt.h"
#include "igt_device.h"
#include "igt_device_scan.h"
#include "igt_sysfs.h"

/**
 * SUBTEST: bad-brightness
 * Description: Test the bad brightness.
 *
 * SUBTEST: basic-brightness
 * Description: Test the basic brightness.
 *
 * SUBTEST: fade
 * Description: Test basic fade.
 *
 * SUBTEST: fade-with-dpms
 * Description: Test the fade with DPMS.
 *
 * SUBTEST: fade-with-suspend
 * Description: Test the fade with suspend.
 *
 * SUBTEST: brightness-with-dpms
 * Description: test brightness with dpms on and off cycle.
 */

enum {
	TEST_NONE = 0,
	TEST_DPMS,
	TEST_DPMS_CYCLE,
	TEST_SUSPEND,
};

#define TOLERANCE 5 /* percent */
#define BACKLIGHT_PATH "/sys/class/backlight"

#define FADESTEPS 10
#define FADESPEED 100 /* milliseconds between steps */

#define NUM_EDP_OUTPUTS 2

IGT_TEST_DESCRIPTION("Basic backlight sysfs test");

static void cleanup_fbs(igt_backlight_context_t *context)
{
	igt_output_t *output = context->output;
	igt_display_t *display = output->display;

	igt_remove_fb(display->drm_fd, &context->red);
	igt_remove_fb(display->drm_fd, &context->green);
}

static void create_color_fbs(igt_backlight_context_t *context)
{
	drmModeModeInfo *mode;
	igt_output_t *output = context->output;
	igt_display_t *display = output->display;

	mode = igt_output_get_mode(output);
	igt_create_color_pattern_fb(display->drm_fd, mode->hdisplay,
				    mode->vdisplay,
				    DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR,
				    1.f, 0.f, 0.f, &context->red);
	igt_create_color_pattern_fb(display->drm_fd, mode->hdisplay,
				    mode->vdisplay,
				    DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR,
				    0.f, 1.f, 0.f, &context->green);
}

static void commit_new_color(igt_backlight_context_t *context)
{
	igt_output_t *output = context->output;
	igt_display_t *display = output->display;
	igt_plane_t *primary;

	primary = igt_output_get_plane_type(output, DRM_PLANE_TYPE_PRIMARY);
	igt_plane_set_fb(primary, context->color_flag ? &context->green : &context->red);
	igt_display_commit2(display, display->is_atomic ? COMMIT_ATOMIC : COMMIT_LEGACY);
	context->color_flag ^= 1;
}

static void test_and_verify(igt_backlight_context_t *context, int val)
{
	const int tolerance = val * TOLERANCE / 100;
	int result;

	igt_assert_eq(igt_backlight_write(val, "brightness", context), 0);
	igt_assert_eq(igt_backlight_read(&result, "brightness", context), 0);
	/* Check that the exact value sticks */
	igt_assert_eq(result, val);

	igt_assert_eq(igt_backlight_read(&result, "actual_brightness", context), 0);
	/* Some rounding may happen depending on hw */
	igt_assert_f(result >= max(0, val - tolerance) &&
		     result <= min(context->max, val + tolerance),
		     "actual_brightness [%d] did not match expected brightness [%d +- %d]\n",
		     result, val, tolerance);
}

static void test_brightness(igt_backlight_context_t *context)
{
	test_and_verify(context, 0);
	test_and_verify(context, context->max);
	test_and_verify(context, context->max / 2);
}

static void test_bad_brightness(igt_backlight_context_t *context)
{
	int val;
	/* First write some sane value */
	igt_backlight_write(context->max / 2, "brightness", context);
	/* Writing invalid values should fail and not change the value */
	igt_assert_lt(igt_backlight_write(-1, "brightness", context), 0);
	igt_backlight_read(&val, "brightness", context);
	igt_assert_eq(val, context->max / 2);
	igt_assert_lt(igt_backlight_write(context->max + 1, "brightness", context), 0);
	igt_backlight_read(&val, "brightness", context);
	igt_assert_eq(val, context->max / 2);
	igt_assert_lt(igt_backlight_write(INT_MAX, "brightness", context), 0);
	igt_backlight_read(&val, "brightness", context);
	igt_assert_eq(val, context->max / 2);
}

static void test_fade(igt_backlight_context_t *context)
{
	int i;
	int step = max(1, context->max / FADESTEPS);
	static const struct timespec ts = { .tv_sec = 0, .tv_nsec = FADESPEED*1000000 };

	create_color_fbs(context);

	/* Fade out, then in */
	for (i = context->max; i > 0; i -= step) {
		commit_new_color(context);
		test_and_verify(context, i);
		nanosleep(&ts, NULL);
	}
	for (i = 0; i <= context->max; i += step) {
		commit_new_color(context);
		test_and_verify(context, i);
		nanosleep(&ts, NULL);
	}
}

static void check_dpms_cycle(igt_backlight_context_t *context)
{
	int max, val_1, val_2;

	igt_backlight_read(&max, "max_brightness", context);
	igt_assert(max);

	igt_backlight_write(max / 2, "brightness", context);
	igt_backlight_read(&val_1, "actual_brightness", context);

	igt_pm_dpms_toggle(context->output);

	igt_backlight_read(&val_2, "actual_brightness", context);
	igt_assert_eq(val_1, val_2);
}

static void
check_suspend(igt_output_t *output)
{
	igt_system_suspend_autoresume(SUSPEND_STATE_MEM, SUSPEND_TEST_NONE);
}

static void test_cleanup(igt_display_t *display, igt_backlight_context_t *context)
{
	igt_output_t *output = context->output;
	igt_plane_t *primary;

	primary = igt_output_get_plane_type(output, DRM_PLANE_TYPE_PRIMARY);
	igt_plane_set_fb(primary, NULL);
	igt_output_set_crtc(output, NULL);
	igt_display_commit2(display, display->is_atomic ? COMMIT_ATOMIC : COMMIT_LEGACY);
	igt_pm_restore_sata_link_power_management();
}

static void test_setup(igt_display_t display, igt_backlight_context_t *context)
{
	igt_output_t *output = context->output;
	igt_plane_t *primary;
	drmModeModeInfo *mode;
	struct igt_fb fb;
	igt_crtc_t *crtc;

	igt_display_reset(&display);

	for_each_crtc(&display, crtc) {
		igt_output_set_crtc(output,
				    crtc);
		if (!intel_pipe_output_combo_valid(&display)) {
			igt_output_set_crtc(output, NULL);
			continue;
		}
		mode = igt_output_get_mode(output);

		igt_create_pattern_fb(display.drm_fd,
				      mode->hdisplay, mode->vdisplay,
				      DRM_FORMAT_XRGB8888,
				      DRM_FORMAT_MOD_LINEAR, &fb);
		primary = igt_output_get_plane_type(output, DRM_PLANE_TYPE_PRIMARY);
		igt_plane_set_fb(primary, &fb);

		igt_display_commit2(&display, display.is_atomic ? COMMIT_ATOMIC : COMMIT_LEGACY);
		igt_pm_enable_sata_link_power_management();

		break;
	}
}

/* Basename of the backlight's parent device (e.g. "card0-eDP-1"), or "" */
static void backlight_device_name(const char *name, char *out, size_t size)
{
	char dev_path[PATH_MAX];
	char link_target[PATH_MAX];
	ssize_t len;

	out[0] = '\0';
	if (snprintf(dev_path, sizeof(dev_path), "%s/%s/device",
		     BACKLIGHT_PATH, name) >= sizeof(dev_path))
		return;

	len = readlink(dev_path, link_target, sizeof(link_target) - 1);
	if (len <= 0)
		return;

	link_target[len] = '\0';
	snprintf(out, size, "%s", basename(link_target));
}

static bool is_drm_connector_name(const char *dev)
{
	size_t digits;

	if (strncmp(dev, "card", 4) != 0)
		return false;

	digits = strspn(dev + 4, "0123456789");
	return digits && dev[4 + digits] == '-' && dev[5 + digits];
}

static bool backlight_init_context(igt_backlight_context_t *context,
				   const char *name, igt_output_t *output)
{
	snprintf(context->backlight_dir_path, sizeof(context->backlight_dir_path),
		 "%s", BACKLIGHT_PATH);
	snprintf(context->path, sizeof(context->path), "%s", name);

	if (igt_backlight_read(&context->old, "brightness", context) != 0)
		return false;

	/* A backlight we picked with a broken max_brightness is a bug, not a skip */
	igt_assert_f(igt_backlight_read(&context->max, "max_brightness", context) == 0 &&
		     context->max > 0, "%s: invalid max_brightness\n", name);

	context->output = output;
	return true;
}

static bool find_backlight_for_output(int drm_fd, igt_output_t *output,
				      igt_backlight_context_t *context,
				      bool allow_generic)
{
	DIR *dir;
	struct dirent *entry;
	char expected[128];
	char match[NAME_MAX + 1] = "";
	char raw_match[NAME_MAX + 1] = "";
	char any_match[NAME_MAX + 1] = "";
	int raw_count = 0;
	int any_count = 0;

	snprintf(expected, sizeof(expected), "card%i-%s",
		 igt_device_get_card_index(drm_fd), igt_output_name(output));

	dir = opendir(BACKLIGHT_PATH);
	if (!dir)
		return false;

	while ((entry = readdir(dir)) != NULL) {
		char dev[NAME_MAX + 1];
		char attr[NAME_MAX + 6];
		char *type;

		if (entry->d_name[0] == '.')
			continue;

		backlight_device_name(entry->d_name, dev, sizeof(dev));
		if (strcmp(dev, expected) == 0) {
			snprintf(match, sizeof(match), "%s", entry->d_name);
			break;
		}

		/* A backlight of another connector or card is never ours */
		if (!allow_generic || is_drm_connector_name(dev))
			continue;

		snprintf(attr, sizeof(attr), "%s/type", entry->d_name);
		type = igt_sysfs_get(dirfd(dir), attr);
		if (type && strcmp(type, "raw") == 0) {
			if (raw_count == 0)
				snprintf(raw_match, sizeof(raw_match), "%s", entry->d_name);
			raw_count++;
		}
		free(type);

		if (any_count == 0)
			snprintf(any_match, sizeof(any_match), "%s", entry->d_name);
		any_count++;
	}

	closedir(dir);

	if (match[0])
		return backlight_init_context(context, match, output);

	if (raw_count == 1)
		return backlight_init_context(context, raw_match, output);

	if (raw_count == 0 && any_count == 1)
		return backlight_init_context(context, any_match, output);

	return false;
}

static igt_backlight_context_t contexts[NUM_EDP_OUTPUTS];
static int num_contexts;

/* Exit handler, so a killed or timed-out run does not leave the panel dark */
static void restore_brightness(int sig)
{
	for (int i = 0; i < num_contexts; i++)
		igt_backlight_write(contexts[i].old, "brightness", &contexts[i]);
}

int igt_main()
{
	int i = 0;
	igt_display_t display;
	igt_output_t *output;
	struct {
		const char *name;
		const char *desc;
		void (*test_t)(igt_backlight_context_t *context);
		int flags;
	} tests[] = {
		{ "basic-brightness", "test the basic brightness.", test_brightness, TEST_NONE },
		{ "bad-brightness", "test the bad brightness.", test_bad_brightness, TEST_NONE },
		{ "fade", "test basic fade.", test_fade, TEST_NONE },
		{ "fade-with-dpms", "test the fade with DPMS.", test_fade, TEST_DPMS },
		{ "brightness-with-dpms", "test brightness with dpms on and off cycle.",
		   check_dpms_cycle, TEST_DPMS_CYCLE},
		{ "fade-with-suspend", "test the fade with suspend.", test_fade, TEST_SUSPEND },
	};

	igt_fixture() {
		int internal_panels = 0;
		bool allow_generic;

		/*
		 * Backlight tests requires the output to be enabled,
		 * try to enable all.
		 */
		kmstest_set_vt_graphics_mode();
		igt_display_require(&display, drm_open_driver_master(DRIVER_ANY));

		/* Count every panel, not only those passing --connector */
		for_each_output(&display, output) {
			if (igt_output_is_connected(output) &&
			    output_is_internal_panel(output))
				internal_panels++;
		}

		allow_generic = !is_intel_device(display.drm_fd) && internal_panels == 1;

		for_each_connected_output(&display, output) {
			if (!output_is_internal_panel(output))
				continue;

			if (num_contexts >= ARRAY_SIZE(contexts))
				break;

			if (find_backlight_for_output(display.drm_fd, output,
						      &contexts[num_contexts],
						      allow_generic))
				num_contexts++;
		}
		igt_require_f(num_contexts > 0, "No valid output found.\n");
		igt_install_exit_handler(restore_brightness);
	}

	for (i = 0; i < ARRAY_SIZE(tests); i++) {
		igt_describe(tests[i].desc);
		igt_subtest_with_dynamic(tests[i].name) {
			for (int j = 0; j < num_contexts; j++) {
				test_setup(display, &contexts[j]);

				if (tests[i].flags == TEST_DPMS)
					igt_pm_dpms_toggle(contexts[j].output);

				if (tests[i].flags == TEST_SUSPEND)
					check_suspend(contexts[j].output);

				igt_dynamic_f("%s", igt_output_name(contexts[j].output)) {
					tests[i].test_t(&contexts[j]);
					test_cleanup(&display, &contexts[j]);
				}
			}
		}
	}

	igt_fixture() {
		for (i = 0; i < num_contexts; i++)
			cleanup_fbs(&contexts[i]);

		igt_display_fini(&display);
		igt_pm_restore_sata_link_power_management();
		drm_close_driver(display.drm_fd);
	}
}
