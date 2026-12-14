// SPDX-License-Identifier: MIT
/*
 * Copyright © 2026 Intel Corporation
 */

/**
 * TEST: kms color pipeline
 * Category: Display
 * Description: Test to validate DRM colorops at plane level
 * Driver requirement: i915, xe
 * Mega feature: Color Management
 */

#include "kms_color_helper.h"
#include "kms_colorop_helper.h"

#define MAX_COLOROPS	5

/**
 * SUBTEST: plane-%s
 * Description: Test plane color pipeline with colorops: %arg[1].
 *
 * arg[1]:
 *
 * @lut1d:			1D LUT
 * @lut1d-pre-ctm3x4:		1D LUT PRE CTM 3x4
 * @lut1d-post-ctm3x4:		1D LUT POST CTM 3x4
 * @ctm3x4:			3X4 CTM
 * @lut1d-ctm3x4:		1D LUT --> 3X4 CTM
 * @ctm3x4-lut1d:		3X4 CTM --> 1D LUT
 * @lut1d-lut1d:		1D LUT --> 1D LUT
 * @lut1d-ctm3x4-lut1d:		1D LUT --> 3X4 CTM --> 1D LUT
 * @lut3d-green-only:		3D LUT
 */

IGT_TEST_DESCRIPTION("Test DRM colorops at plane level");

static void test_cleanup(data_t *data, struct igt_fb *primary_fb)
{
	igt_plane_t *plane;

	if (data->pipe_crc) {
		igt_pipe_crc_free(data->pipe_crc);
		data->pipe_crc = NULL;
	}

	/* Backstop for planes cleanup_plane_test() could not commit off */
	for_each_plane_on_crtc(data->primary->crtc, plane) {
		if (igt_plane_has_prop(plane, IGT_PLANE_COLOR_PIPELINE))
			igt_plane_set_color_pipeline(plane, NULL);
		igt_plane_set_fb(plane, NULL);
	}
	igt_output_set_crtc(data->output, NULL);
	/* No assert here: this is the dynamic container, not a subtest */
	igt_warn_on(igt_display_try_commit_atomic(&data->display,
						  DRM_MODE_ATOMIC_ALLOW_MODESET,
						  NULL));
	igt_remove_fb(data->drm_fd, primary_fb);
}

static void test_setup(data_t *data, igt_crtc_t *crtc, struct igt_fb *primary_fb)
{
	igt_require_pipe_crc(data->drm_fd);
	igt_require(crtc);
	igt_require(crtc->n_planes > 0);

	data->primary = igt_crtc_get_plane_type(crtc, DRM_PLANE_TYPE_PRIMARY);
	data->mode = igt_output_get_mode(data->output);
	igt_require(data->mode);

	igt_output_set_crtc(data->output, crtc);

	data->pipe_crc = igt_crtc_crc_new(crtc,
					  IGT_PIPE_CRC_SOURCE_AUTO);

	/* Keep a backing primary FB active for drivers that require primary on. */
	igt_assert(igt_create_color_fb(data->drm_fd,
				       data->mode->hdisplay,
				       data->mode->vdisplay,
				       DRM_FORMAT_XRGB8888,
				       DRM_FORMAT_MOD_LINEAR,
				       0.0, 0.0, 0.0, primary_fb));
	igt_plane_set_fb(data->primary, primary_fb);

	/* Disable Pipe color props. */
	disable_ctm(crtc);
	disable_degamma(crtc);
	disable_gamma(crtc);

	igt_display_commit_atomic(&data->display, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
}

static bool plane_can_run_test(igt_plane_t *plane, uint32_t format)
{
	return igt_plane_has_prop(plane, IGT_PLANE_COLOR_PIPELINE) &&
	       igt_plane_has_format_mod(plane, format, DRM_FORMAT_MOD_LINEAR);
}

/* Lets a CRTC with no usable plane skip before any modeset or CRC capture */
static bool crtc_has_test_plane(igt_crtc_t *crtc, uint32_t format)
{
	igt_plane_t *plane;

	for_each_plane_on_crtc(crtc, plane) {
		if (plane_can_run_test(plane, format))
			return true;
	}

	return false;
}

static bool ctm_colorop_only(kms_colorop_t *colorops[])
{
	int i;

	if (!colorops[0])
		return false;

	for (i = 0; colorops[i]; i++) {
		if (colorops[i]->type != KMS_COLOROP_CTM_3X4)
			return false;
	}

	return true;
}

/* Per-plane state the cleanup outside igt_dynamic_f() needs to undo. */
struct plane_test_state {
	struct igt_fb fb;
	igt_colorop_t *color_pipeline;	/* set once colorops are staged */
	bool committed;
	bool primary_zpos_set, plane_zpos_set;
	uint64_t primary_zpos, plane_zpos;
};

struct zpos_info {
	bool is_mutable;
	uint64_t val, min, max;
};

/* A plane without a zpos property reads as an immutable 0. */
static struct zpos_info get_zpos(igt_plane_t *plane)
{
	struct zpos_info zi = {};
	drmModePropertyPtr prop;

	if (!kmstest_get_property(plane->crtc->display->drm_fd,
				  plane->drm_plane->plane_id,
				  DRM_MODE_OBJECT_PLANE, "zpos", NULL, NULL,
				  &prop))
		return zi;

	/* The staged value is what the next commit sends */
	zi.val = igt_plane_get_prop(plane, IGT_PLANE_ZPOS);
	zi.min = zi.val;
	zi.max = zi.val;
	zi.is_mutable = !(prop->flags & DRM_MODE_PROP_IMMUTABLE);
	if (zi.is_mutable && prop->count_values >= 2) {
		zi.min = prop->values[0];
		zi.max = prop->values[1];
	}
	drmModeFreeProperty(prop);

	return zi;
}

/*
 * Keep the opaque primary_fb from covering a non-primary plane under test:
 * move mutable zpos values so the plane is on top, or skip when it can't be.
 * DRM breaks zpos ties by plane id (see kms_plane).
 */
static void stack_plane_above_primary(igt_plane_t *primary, igt_plane_t *plane,
				      struct plane_test_state *st)
{
	struct zpos_info p = get_zpos(primary), o = get_zpos(plane);
	uint32_t p_id = primary->drm_plane->plane_id;
	uint32_t o_id = plane->drm_plane->plane_id;
	uint64_t new_pz, new_z;

	if (p.val < o.val || (p.val == o.val && p_id < o_id))
		return;

	new_pz = p.min;
	new_z = o.max;
	igt_skip_on_f(new_pz > new_z || (new_pz == new_z && p_id > o_id),
		      "Primary plane can't be stacked below plane %d\n",
		      plane->index);

	if (new_pz != p.val) {
		st->primary_zpos = p.val;
		st->primary_zpos_set = true;
		igt_plane_set_prop_value(primary, IGT_PLANE_ZPOS, new_pz);
	}
	if (new_z != o.val) {
		st->plane_zpos = o.val;
		st->plane_zpos_set = true;
		igt_plane_set_prop_value(plane, IGT_PLANE_ZPOS, new_z);
	}
}

/* Returns 0 on success, or the failed commit's error. */
static int
capture_ref_crc(data_t *data, igt_output_t *output,
		const color_t *fb_color, igt_crc_t *crc /* out */,
		struct igt_fb *primary_fb)
{
	struct igt_fb fb;
	drmModeModeInfo *mode;
	igt_plane_t *primary = data->primary;
	char *crc_str;
	int ret, restore_ret;

	/*
	 * Since CRC is collected at Pipe level,
	 * collecting crc for primary plane
	 * is enough for reference.
	 */
	mode = igt_output_get_mode(output);
	igt_assert(igt_create_fb(data->drm_fd,
				 mode->hdisplay, mode->vdisplay,
				 DRM_FORMAT_XRGB8888,
				 DRM_FORMAT_MOD_LINEAR,
				 &fb));

	paint_rectangles(data, mode, fb_color, &fb);
	igt_plane_set_fb(primary, &fb);
	ret = igt_display_try_commit_atomic(&data->display, 0, NULL);
	if (!ret) {
		igt_wait_for_vblank(primary->crtc);
		igt_pipe_crc_collect_crc(data->pipe_crc, crc);
	}

	igt_plane_set_fb(primary, primary_fb);
	restore_ret = igt_display_try_commit_atomic(&data->display, 0, NULL);

	igt_remove_fb(data->drm_fd, &fb);

	/* Commit failures are asserted inside igt_dynamic_f() by the caller */
	if (ret || restore_ret)
		return ret ? ret : restore_ret;

	crc_str = igt_crc_to_string(crc);
	igt_debug("CRC for reference fb: %s\n", crc_str);
	free(crc_str);

	return 0;
}

static void _test_plane_colorops(data_t *data,
				 igt_plane_t *plane,
				 const color_t *fb_colors,
				 igt_crc_t *crc_ref,
				 int ref_ret,
				 kms_colorop_t *colorops[],
				 uint32_t input_format,
				 struct plane_test_state *st)
{
	igt_display_t *display = &data->display;
	drmModeModeInfo *mode = data->mode;
	igt_colorop_t *color_pipeline;
	igt_crc_t crc_pipe;
	bool is_yuv = igt_format_is_yuv(input_format);

	igt_assert_eq(ref_ret, 0);

	color_pipeline = get_color_pipeline(display, plane, colorops);
	igt_skip_on(!color_pipeline);

	if (plane != data->primary)
		stack_plane_above_primary(data->primary, plane, st);

	if (is_yuv) {
		enum igt_color_encoding encoding;
		enum igt_color_range range;

		igt_assert(colorops[0]);
		igt_assert_eq(colorops[0]->type, KMS_COLOROP_FIXED_MATRIX);
		encoding = colorops[0]->fixed_matrix_info.encoding;
		range = colorops[0]->fixed_matrix_info.range;

		igt_assert(igt_create_fb_with_bo_size(data->drm_fd,
						      mode->hdisplay,
						      mode->vdisplay,
						      input_format,
						      DRM_FORMAT_MOD_LINEAR,
						      encoding, range,
						      &st->fb, 0, 0));
	} else {
		igt_assert(igt_create_fb(data->drm_fd,
					 mode->hdisplay,
					 mode->vdisplay,
					 input_format,
					 DRM_FORMAT_MOD_LINEAR,
					 &st->fb));
	}

	st->color_pipeline = color_pipeline;
	set_color_pipeline(display, plane, colorops, color_pipeline);

	if (ctm_colorop_only(colorops) || is_yuv)
		paint_rectangles(data, mode, fb_colors, &st->fb);
	else
		paint_gradient_rectangles(data, mode, fb_colors, &st->fb);

	igt_plane_set_fb(plane, &st->fb);
	igt_assert_eq(igt_display_try_commit_atomic(&data->display, 0, NULL), 0);
	st->committed = true;

	igt_wait_for_vblank(plane->crtc);
	igt_pipe_crc_collect_crc(data->pipe_crc, &crc_pipe);

	/*
	 * YUV conversion can produce CRC mismatches due to rounding errors.
	 * Driver state validates this flow; kms_chamelium_color_pipeline covers
	 * frame-capture comparison with tolerance for small differences between
	 * the software color model and the hardware fixed-point matrix.
	 */
	if (!is_yuv)
		igt_assert_crc_equal(crc_ref, &crc_pipe);
}

/* Runs outside igt_dynamic_f() so it also runs after a failed subtest. */
static void cleanup_plane_test(data_t *data, igt_plane_t *plane,
			       kms_colorop_t *colorops[],
			       struct igt_fb *primary_fb,
			       struct plane_test_state *st)
{
	if (!st->color_pipeline && !st->primary_zpos_set &&
	    !st->plane_zpos_set && !st->fb.fb_id)
		return;

	if (st->color_pipeline) {
		igt_plane_set_color_pipeline(plane, NULL);
		reset_colorops(colorops);
		if (!st->committed) {
			igt_colorop_t *colorop;

			/* The kernel never got this pipeline: don't resend its colorops */
			for_each_colorop_in_pipeline(st->color_pipeline, colorop)
				colorop->changed = 0;
			plane->assigned_color_pipeline = NULL;
		}
	}

	if (st->primary_zpos_set)
		igt_plane_set_prop_value(data->primary, IGT_PLANE_ZPOS,
					 st->primary_zpos);
	if (st->plane_zpos_set)
		igt_plane_set_prop_value(plane, IGT_PLANE_ZPOS, st->plane_zpos);

	igt_plane_set_fb(plane, NULL);
	igt_plane_set_fb(data->primary, primary_fb);
	/* No assert here: this is the dynamic container, not a subtest */
	igt_warn_on(igt_display_try_commit_atomic(&data->display, 0, NULL));
	igt_remove_fb(data->drm_fd, &st->fb);
}

static void test_colorops_on_planes(data_t *data, igt_crtc_t *crtc,
				    const color_t *fb_colors, igt_crc_t *ref_crc,
				    int ref_ret, kms_colorop_t *colorops[],
				    uint32_t input_format, struct igt_fb *primary_fb)
{
	int n_planes = crtc->n_planes;
	int first_plane = -1, last_plane = -1;
	bool in_simulation = igt_run_in_simulation();
	igt_output_t *output = data->output;
	struct plane_test_state st;
	igt_plane_t *plane;

	for (int plane_id = 0; plane_id < n_planes; plane_id++) {
		plane = igt_output_get_plane(output, plane_id);

		if (!plane_can_run_test(plane, input_format))
			continue;

		if (first_plane < 0)
			first_plane = plane_id;

		last_plane = plane_id;
	}

	for (int plane_id = 0; plane_id < n_planes; plane_id++) {
		plane = igt_output_get_plane(output, plane_id);

		if (!plane_can_run_test(plane, input_format))
			continue;

		if (in_simulation &&
		    plane_id != first_plane && plane_id != last_plane)
			continue;

		st = (struct plane_test_state){};
		igt_dynamic_f("pipe-%s-plane-%u", igt_crtc_name(crtc), plane_id)
			_test_plane_colorops(data, plane, fb_colors, ref_crc,
					     ref_ret, colorops, input_format,
					     &st);
		cleanup_plane_test(data, plane, colorops, primary_fb, &st);
	}
}

static void test_plane_colorops(data_t *data, igt_crtc_t *crtc,
				const color_t *fb_colors,
				const color_t *exp_colors,
				kms_colorop_t *colorops[],
				struct igt_fb *primary_fb)
{
	igt_crc_t ref_crc;
	int ref_ret;

	ref_ret = capture_ref_crc(data, data->output, exp_colors, &ref_crc,
				  primary_fb);
	test_colorops_on_planes(data, crtc, fb_colors, &ref_crc, ref_ret,
				colorops, DRM_FORMAT_XRGB8888, primary_fb);
}

static void
run_tests_for_plane(data_t *data)
{
	igt_crtc_t *crtc;
	igt_output_t *output = NULL;
	static const color_t colors_rgb[] = {
	        { 1.0, 0.0, 0.0 },
	        { 0.0, 1.0, 0.0 },
	        { 0.0, 0.0, 1.0 },
	};
	static const color_t colors_red_to_blue[] = {
		{ 0.0, 0.0, 1.0 },
		{ 0.0, 1.0, 0.0 },
		{ 0.0, 0.0, 1.0 },
	};
	static const color_t colors_red_and_green[] = {
		{ 1.0, 1.0, 0.0 },
		{ 1.0, 1.0, 0.0 },
		{ 1.0, 1.0, 0.0 }
	};
	static const color_t colors_only_green[] = {
		{ 0.0, 1.0, 0.0 },
		{ 0.0, 1.0, 0.0 },
		{ 0.0, 1.0, 0.0 }
	};
	const igt_matrix_3x4_t ctm_red_to_blue = { {
		0.0, 0.0, 0.0, 0.0,
		0.0, 1.0, 0.0, 0.0,
		1.0, 0.0, 1.0, 0.0,
	} };
	const igt_matrix_3x4_t ctm_linear = { {
		1.0, 0.0, 0.0, 0.0,
		0.0, 1.0, 0.0, 0.0,
		0.0, 0.0, 1.0, 0.0,
	} };
	kms_colorop_t lut1d_linear = {
		.type = KMS_COLOROP_CUSTOM_LUT1D,
		.name = "Pre/Post CSC GAMMA (linear LUT)",
		.lut1d = &igt_1dlut_linear,
		.transform = &igt_color_linear,
	};
	kms_colorop_t lut1d_max = {
		.type = KMS_COLOROP_CUSTOM_LUT1D,
		.lut1d = &igt_1dlut_max,
		.name = "Pre/Post CSC GAMMA (max LUT)",
		.transform = &igt_color_max,
	};
	kms_colorop_t lut3d = {
		.type = KMS_COLOROP_LUT3D,
		.lut3d = &igt_3dlut_17_green_only,
		.lut3d_info = {
			.size = 17,
			.interpolation = DRM_COLOROP_LUT3D_INTERPOLATION_TETRAHEDRAL,
		},
		.name = "3dlut passing only green channel (RGB order)",
		.transform = NULL,
	};
	kms_colorop_t ctm_3x4 = {
		.type = KMS_COLOROP_CTM_3X4,
		.name = "CTM 3X4 (red to blue)",
		.matrix_3x4 = &ctm_red_to_blue,
	};
	kms_colorop_t ctm_3x4_linear = {
		.type = KMS_COLOROP_CTM_3X4,
		.name = "CTM 3X4 (linear)",
		.matrix_3x4 = &ctm_linear,
	};

	struct {
		const char *name;
		const color_t *fb_colors;
		const color_t *exp_colors;
		kms_colorop_t *colorops[MAX_COLOROPS];
	} plane_colorops_tests[] = {
		{ .name = "lut1d",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_rgb,
		  .colorops = { &lut1d_max, NULL },
		},
		{ .name = "lut1d-pre-ctm3x4",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_rgb,
		  .colorops = { &lut1d_max, &ctm_3x4_linear, NULL },
		},
		{ .name = "lut1d-post-ctm3x4",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_rgb,
		  .colorops = { &ctm_3x4_linear, &lut1d_max, NULL },
		},
		{ .name = "ctm3x4",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_red_to_blue,
		  .colorops = { &ctm_3x4, NULL },
		},
		{ .name = "lut1d-ctm3x4",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_red_to_blue,
		  .colorops = { &lut1d_max, &ctm_3x4, NULL },
		},
		{ .name = "ctm3x4-lut1d",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_red_to_blue,
		  .colorops = { &ctm_3x4, &lut1d_max, NULL },
		},
		{ .name = "lut1d-lut1d",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_rgb,
		  .colorops = { &lut1d_linear, &lut1d_max, NULL },
		},
		{ .name = "lut1d-ctm3x4-lut1d",
		  .fb_colors = colors_rgb,
		  .exp_colors = colors_red_to_blue,
		  .colorops = { &lut1d_linear, &ctm_3x4, &lut1d_max, NULL },
		},
		{ .name = "lut3d-green-only",
		  .fb_colors = colors_red_and_green,
		  .exp_colors = colors_only_green,
		  .colorops = { &lut3d, NULL },
		},
	};

	for (int i = 0; i < ARRAY_SIZE(plane_colorops_tests); i++) {
		igt_describe_f("Test plane color pipeline with colorops: %s", plane_colorops_tests[i].name);
		igt_subtest_with_dynamic_f("plane-%s", plane_colorops_tests[i].name) {
			for_each_crtc_with_single_output(&data->display, crtc,
							 output) {
				struct igt_fb primary_fb = {};

				data->output = output;

				if (!crtc_has_test_plane(crtc, DRM_FORMAT_XRGB8888) ||
				    !crtc_output_combo_valid(data, crtc))
					continue;

				test_setup(data, crtc, &primary_fb);

				test_plane_colorops(data, crtc,
						    plane_colorops_tests[i].fb_colors,
						    plane_colorops_tests[i].exp_colors,
						    plane_colorops_tests[i].colorops,
						    &primary_fb);
				test_cleanup(data, &primary_fb);
			}
		}
	}
}

/**
 * SUBTEST: plane-fixed-matrix-%s
 * Description: Test FIXED_MATRIX colorop for color space conversion: %arg[1].
 *
 * arg[1]:
 *
 * @yuv-rgb-bt601:		YUV BT.601 full range to RGB BT.601
 * @yuv-rgb-bt709:		YUV BT.709 full range to RGB BT.709
 * @yuv-rgb-bt2020:		YUV BT.2020 full range to RGB BT.2020
 * @yuv-rgb-bt601-lim:		YUV BT.601 limited range to RGB BT.601
 * @yuv-rgb-bt709-lim:		YUV BT.709 limited range to RGB BT.709
 * @yuv-rgb-bt2020-lim:	YUV BT.2020 limited range to RGB BT.2020
 * @yuv-rgb-bt601-lut1d:	YUV BT.601 full range to RGB BT.601, then 1D LUT
 * @yuv-rgb-bt709-lut1d:	YUV BT.709 full range to RGB BT.709, then 1D LUT
 * @yuv-rgb-bt2020-lut1d:	YUV BT.2020 full range to RGB BT.2020, then 1D LUT
 * @yuv-rgb-bt601-lim-lut1d:	YUV BT.601 limited range to RGB BT.601, then 1D LUT
 * @yuv-rgb-bt709-lim-lut1d:	YUV BT.709 limited range to RGB BT.709, then 1D LUT
 * @yuv-rgb-bt2020-lim-lut1d:	YUV BT.2020 limited range to RGB BT.2020, then 1D LUT
 */

static void
run_tests_for_fixed_matrix(data_t *data)
{
	igt_crtc_t *crtc;
	igt_output_t *output = NULL;

	static const color_t colors_rgb[] = {
		{ 1.0, 0.0, 0.0 },
		{ 0.0, 1.0, 0.0 },
		{ 0.0, 0.0, 1.0 },
	};

	kms_colorop_t lut1d_linear = {
		.type = KMS_COLOROP_CUSTOM_LUT1D,
		.name = "1D LUT (linear)",
		.lut1d = &igt_1dlut_linear,
		.transform = &igt_color_linear,
	};

	kms_colorop_t fixed_matrix_yuv601_rgb601 = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV601 to RGB601",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR601_FULL_RGB,
			.encoding = IGT_COLOR_YCBCR_BT601,
			.range = IGT_COLOR_YCBCR_FULL_RANGE,
		},
	};
	kms_colorop_t fixed_matrix_yuv709_rgb709 = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV709 to RGB709",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR709_FULL_RGB,
			.encoding = IGT_COLOR_YCBCR_BT709,
			.range = IGT_COLOR_YCBCR_FULL_RANGE,
		},
	};
	kms_colorop_t fixed_matrix_yuv2020_rgb2020 = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV2020 to RGB2020",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR2020_NC_FULL_RGB,
			.encoding = IGT_COLOR_YCBCR_BT2020,
			.range = IGT_COLOR_YCBCR_FULL_RANGE,
		},
	};
	kms_colorop_t fixed_matrix_yuv601_rgb601_lim = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV601 limited to RGB601",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR601_LIMITED_RGB,
			.encoding = IGT_COLOR_YCBCR_BT601,
			.range = IGT_COLOR_YCBCR_LIMITED_RANGE,
		},
	};
	kms_colorop_t fixed_matrix_yuv709_rgb709_lim = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV709 limited to RGB709",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR709_LIMITED_RGB,
			.encoding = IGT_COLOR_YCBCR_BT709,
			.range = IGT_COLOR_YCBCR_LIMITED_RANGE,
		},
	};
	kms_colorop_t fixed_matrix_yuv2020_rgb2020_lim = {
		.type = KMS_COLOROP_FIXED_MATRIX,
		.name = "FIXED_MATRIX YUV2020 limited to RGB2020",
		.fixed_matrix_info = {
			.fixed_matrix_type = KMS_COLOROP_FIXED_MATRIX_YCBCR2020_NC_LIMITED_RGB,
			.encoding = IGT_COLOR_YCBCR_BT2020,
			.range = IGT_COLOR_YCBCR_LIMITED_RANGE,
		},
	};

	struct {
		const char *name;
		const color_t *fb_colors;
		kms_colorop_t *colorops[MAX_COLOROPS];
	} fixed_matrix_tests[] = {
		{ .name = "yuv-rgb-bt601",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv601_rgb601, NULL },
		},
		{ .name = "yuv-rgb-bt709",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv709_rgb709, NULL },
		},
		{ .name = "yuv-rgb-bt2020",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv2020_rgb2020, NULL },
		},
		{ .name = "yuv-rgb-bt601-lim",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv601_rgb601_lim, NULL },
		},
		{ .name = "yuv-rgb-bt709-lim",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv709_rgb709_lim, NULL },
		},
		{ .name = "yuv-rgb-bt2020-lim",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv2020_rgb2020_lim, NULL },
		},
		{ .name = "yuv-rgb-bt601-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv601_rgb601, &lut1d_linear, NULL },
		},
		{ .name = "yuv-rgb-bt709-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv709_rgb709, &lut1d_linear, NULL },
		},
		{ .name = "yuv-rgb-bt2020-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv2020_rgb2020, &lut1d_linear, NULL },
		},
		{ .name = "yuv-rgb-bt601-lim-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv601_rgb601_lim, &lut1d_linear, NULL },
		},
		{ .name = "yuv-rgb-bt709-lim-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv709_rgb709_lim, &lut1d_linear, NULL },
		},
		{ .name = "yuv-rgb-bt2020-lim-lut1d",
		  .fb_colors = colors_rgb,
		  .colorops = { &fixed_matrix_yuv2020_rgb2020_lim, &lut1d_linear, NULL },
		},
	};

	for (int i = 0; i < ARRAY_SIZE(fixed_matrix_tests); i++) {
		igt_describe_f("Test FIXED_MATRIX pipeline: plane-fixed-matrix-%s",
			       fixed_matrix_tests[i].name);
		igt_subtest_with_dynamic_f("plane-fixed-matrix-%s",
					   fixed_matrix_tests[i].name) {
			for_each_crtc_with_single_output(&data->display, crtc,
							 output) {
				struct igt_fb primary_fb = {};

				data->output = output;

				if (!crtc_has_test_plane(crtc, DRM_FORMAT_YUYV) ||
				    !crtc_output_combo_valid(data, crtc))
					continue;

				test_setup(data, crtc, &primary_fb);

				/* No reference CRC: YUV results are not CRC-compared. */
				test_colorops_on_planes(data, crtc,
							fixed_matrix_tests[i].fb_colors,
							NULL, 0,
							fixed_matrix_tests[i].colorops,
							DRM_FORMAT_YUYV,
							&primary_fb);
				test_cleanup(data, &primary_fb);
			}
		}
	}
}

int igt_main()
{
	int has_plane_color_pipeline = 0;
	data_t data = {};

	igt_fixture() {
		data.drm_fd = drm_open_driver_master(DRIVER_ANY);

		/*
		 * Plane color pipeline support requires atomic modesetting.
		 * The atomic capability is enabled here as a prerequisite;
		 * igt_display_require() will reinitialize the display state.
		 */

		if (drmSetClientCap(data.drm_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0)
			data.display.is_atomic = 1;

		if (drmSetClientCap(data.drm_fd, DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 1) == 0)
			has_plane_color_pipeline = 1;

		kmstest_set_vt_graphics_mode();

		igt_display_require(&data.display, data.drm_fd);
		data.display.has_plane_color_pipeline = has_plane_color_pipeline;
		igt_require(data.display.is_atomic);
		igt_require(has_plane_color_pipeline);
	}

	igt_subtest_group()
		run_tests_for_plane(&data);

	igt_subtest_group()
		run_tests_for_fixed_matrix(&data);

	igt_fixture() {
		igt_display_fini(&data.display);
		drm_close_driver(data.drm_fd);
	}
}
