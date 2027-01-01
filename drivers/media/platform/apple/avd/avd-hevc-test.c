// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the HEVC picture, tile and slice checks of the Apple video
 * decoder.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/dma-mapping.h>
#include <linux/unaligned.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-core.h>

#include "avd.h"
#include "avd-apple-t6040.h"
#include "avd-inst.h"
#include "avd-queue.h"

/* 64x64 luma samples in 16x16 CTBs: 4x4 CTBs. */
static void avd_hevc_test_sps(struct v4l2_ctrl_hevc_sps *sps)
{
	*sps = (struct v4l2_ctrl_hevc_sps) {
		.pic_width_in_luma_samples = 64,
		.pic_height_in_luma_samples = 64,
		.log2_min_luma_coding_block_size_minus3 = 0,
		.log2_diff_max_min_luma_coding_block_size = 1,
	};
}

struct avd_hevc_geometry_case {
	const char *desc;
	u16 width;
	u16 height;
	u8 min_cb_minus3;
	u8 diff;
	int ret;
};

static const struct avd_hevc_geometry_case avd_hevc_geometry_cases[] = {
	{ "16x16 CTBs", 64, 64, 0, 1, 0 },
	{ "32x32 CTBs", 1920, 1080, 0, 2, 0 },
	{ "64x64 CTBs", 4096, 2160, 0, 3, 0 },
	{ "64x64 CTBs from 16x16 coding blocks", 4096, 2160, 1, 2, 0 },
	{ "8x8 CTBs", 64, 64, 0, 0, -EINVAL },
	{ "128x128 CTBs", 64, 64, 0, 4, -EINVAL },
	{ "coding block size beyond any CTB", 64, 64, 255, 255, -EINVAL },
	{ "zero width", 0, 64, 0, 1, -EINVAL },
	{ "zero height", 64, 0, 0, 1, -EINVAL },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_geometry, avd_hevc_geometry_cases, desc);

static void avd_hevc_geometry_test(struct kunit *test)
{
	const struct avd_hevc_geometry_case *c = test->param_value;
	struct v4l2_ctrl_hevc_sps sps = {
		.pic_width_in_luma_samples = c->width,
		.pic_height_in_luma_samples = c->height,
		.log2_min_luma_coding_block_size_minus3 = c->min_cb_minus3,
		.log2_diff_max_min_luma_coding_block_size = c->diff,
	};

	KUNIT_EXPECT_EQ(test, avd_hevc_check_sps_geometry(&sps), c->ret);
}

/*
 * Pre-streaming format negotiation (e.g. Chromium V4L2VideoDecoder::SetExtCtrlsInit)
 * supplies coded dimensions, chroma_format_idc and bit depth with zeroed CTB size
 * fields. Format validation accepts those while full geometry validation still
 * requires 16x16..64x64 CTBs.
 */
static void avd_hevc_sps_fmt_init_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_sps sps = {
		.pic_width_in_luma_samples = 1280,
		.pic_height_in_luma_samples = 720,
		.chroma_format_idc = 1,
	};
	struct avd_dev *dev;
	struct avd_ctx *ctx;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dev = dev;
	ctx->coded_fmt.fmt.pix_mp.width = 1280;
	ctx->coded_fmt.fmt.pix_mp.height = 720;

	/* 8-bit and 10-bit 4:2:0 pre-streaming init controls */
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), 0);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_sps_geometry(&sps), -EINVAL);

	sps.bit_depth_luma_minus8 = 2;
	sps.bit_depth_chroma_minus8 = 2;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), 0);

	/* 10-bit 4:2:2 is admitted through the P210 capture path. */
	sps.chroma_format_idc = 2;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), 0);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_sps_geometry(&sps), -EINVAL);
	sps.chroma_format_idc = 1;

	/* Oversized or unsupported formats remain rejected pre-streaming */
	sps.pic_width_in_luma_samples = 1920;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), -EINVAL);
	sps.pic_width_in_luma_samples = 1280;
	sps.chroma_format_idc = 3;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), -EINVAL);
	sps.chroma_format_idc = 1;
	sps.bit_depth_luma_minus8 = 4;
	sps.bit_depth_chroma_minus8 = 4;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), -EINVAL);
	sps.bit_depth_luma_minus8 = 2;
	sps.bit_depth_chroma_minus8 = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), -EINVAL);

	/* No picture size yet is a value to store, not one to decode with. */
	sps.bit_depth_luma_minus8 = 0;
	sps.pic_width_in_luma_samples = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), -EINVAL);
	sps.pic_height_in_luma_samples = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_validate_sps_fmt(ctx, &sps), 0);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_sps_geometry(&sps), -EINVAL);
}

struct avd_hevc_tiles_case {
	const char *desc;
	bool uniform;
	u8 cols_minus1;
	u8 rows_minus1;
	u8 col_width_minus1[2];
	u8 row_height_minus1[2];
	int ret;
	/* tile id of every CTB in tile scan order, if accepted */
	u32 ids[16];
};

static const struct avd_hevc_tiles_case avd_hevc_tiles_cases[] = {
	{ "explicit 2x2 tiles", false, 1, 1, { 0 }, { 1 }, 0,
	  { 0, 0, 1, 1, 1, 1, 1, 1, 2, 2, 3, 3, 3, 3, 3, 3 } },
	{ "explicit 3x1 tiles", false, 2, 0, { 1, 0 }, { 0 }, 0,
	  { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2 } },
	{ "uniform 3x1 tiles", true, 2, 0, { 0 }, { 0 }, 0,
	  { 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 2 } },
	{ "uniform 4x4 tiles", true, 3, 3, { 0 }, { 0 }, 0,
	  { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 } },
	{ "explicit columns leave the last one empty", false, 1, 0, { 3 },
	  { 0 }, -EINVAL },
	{ "explicit columns wider than the picture", false, 1, 0, { 4 },
	  { 0 }, -EINVAL },
	{ "explicit columns far wider than the picture", false, 2, 0,
	  { 200, 200 }, { 0 }, -EINVAL },
	{ "explicit rows taller than the picture", false, 0, 1, { 0 },
	  { 4 }, -EINVAL },
	{ "explicit rows leave the last one empty", false, 0, 2, { 0 },
	  { 1, 1 }, -EINVAL },
	{ "uniform, more columns than CTBs", true, 4, 0, { 0 }, { 0 },
	  -EINVAL },
	{ "uniform, more rows than CTBs", true, 0, 4, { 0 }, { 0 },
	  -EINVAL },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_tiles, avd_hevc_tiles_cases, desc);

static void avd_hevc_tiles_test(struct kunit *test)
{
	const struct avd_hevc_tiles_case *c = test->param_value;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {
		.flags = V4L2_HEVC_PPS_FLAG_TILES_ENABLED |
			 (c->uniform ? V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING : 0),
		.num_tile_columns_minus1 = c->cols_minus1,
		.num_tile_rows_minus1 = c->rows_minus1,
	};
	u32 ids[16];

	avd_hevc_test_sps(&sps);
	memcpy(pps.column_width_minus1, c->col_width_minus1,
	       sizeof(c->col_width_minus1));
	memcpy(pps.row_height_minus1, c->row_height_minus1,
	       sizeof(c->row_height_minus1));

	KUNIT_EXPECT_EQ(test, avd_hevc_check_tiles(&sps, &pps), c->ret);

	/* The table builder must refuse the same layouts, before any write. */
	memset(ids, 0xff, sizeof(ids));
	KUNIT_ASSERT_EQ(test,
			avd_hevc_kunit_compute_tiles(&sps, &pps, ids,
						     ARRAY_SIZE(ids)),
			c->ret);
	if (!c->ret)
		KUNIT_EXPECT_MEMEQ(test, ids, c->ids, sizeof(ids));
}

/*
 * More tile columns or rows than the PPS control has size entries for are
 * refused by the check itself, even for a picture wide or tall enough.
 */
static void avd_hevc_tiles_array_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {
		.flags = V4L2_HEVC_PPS_FLAG_TILES_ENABLED |
			 V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING,
	};

	avd_hevc_test_sps(&sps);
	sps.pic_width_in_luma_samples = 8192;
	sps.pic_height_in_luma_samples = 4320;

	pps.num_tile_columns_minus1 = ARRAY_SIZE(pps.column_width_minus1) - 1;
	pps.num_tile_rows_minus1 = ARRAY_SIZE(pps.row_height_minus1) - 1;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_tiles(&sps, &pps), 0);

	pps.num_tile_columns_minus1 = ARRAY_SIZE(pps.column_width_minus1);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_tiles(&sps, &pps), -EINVAL);

	pps.num_tile_columns_minus1 = ARRAY_SIZE(pps.column_width_minus1) - 1;
	pps.num_tile_rows_minus1 = ARRAY_SIZE(pps.row_height_minus1);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_tiles(&sps, &pps), -EINVAL);
}

static void avd_hevc_no_tiles_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {};
	u32 ids[16];

	avd_hevc_test_sps(&sps);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_tiles(&sps, &pps), 0);
	KUNIT_EXPECT_EQ(test,
			avd_hevc_kunit_compute_tiles(&sps, &pps, ids,
						     ARRAY_SIZE(ids)),
			0);
}

struct avd_hevc_tile_scratch_case {
	const char *desc;
	u16 width;
	u16 cols;
	u16 tile_height;
	u8 bit_depth;
	/* highest sw_left offset seen to fault, 0 if none was */
	u32 fault;
	struct avd_hevc_tile_scratch size;
};

/*
 * Tile columns only, 32x32 CTBs. The faults are the DART faults of a T8152 that
 * decoded these 10-bit pictures with sw_left at its 8-bit size. The mapping of
 * that size ends at 0xc000, 0x10000 and 0x20000.
 */
static const struct avd_hevc_tile_scratch_case avd_hevc_tile_scratch_cases[] = {
	{ "8-bit 1280x720", 1280, 2, 736, 8, 0,
	  { 6768, 1656, 3008, 39744 } },
	{ "8-bit 1920x1080", 1920, 3, 1088, 8, 0,
	  { 9936, 2448, 4576, 58752 } },
	{ "8-bit 3840x2160", 3840, 5, 2176, 8, 0,
	  { 19728, 4896, 9152, 117504 } },
	{ "10-bit 1280x720", 1280, 2, 736, 10, 0xc000,
	  { 8460, 1656, 3728, 49680 } },
	{ "10-bit 1920x1080", 1920, 3, 1088, 10, 0x11a00,
	  { 12420, 2448, 5656, 73440 } },
	{ "10-bit 3840x2160", 3840, 5, 2176, 10, 0x22880,
	  { 24660, 4896, 11312, 146880 } },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_tile_scratch, avd_hevc_tile_scratch_cases,
		       desc);

static void avd_hevc_tile_scratch_test(struct kunit *test)
{
	const struct avd_hevc_tile_scratch_case *c = test->param_value;
	struct avd_hevc_tile_scratch size;

	avd_hevc_tile_scratch_sizes(c->width, c->cols, c->tile_height,
				    c->bit_depth, &size);

	KUNIT_EXPECT_GT(test, size.sw_left, (size_t)c->fault);
	KUNIT_EXPECT_EQ(test, size.lf_left, c->size.lf_left);
	KUNIT_EXPECT_EQ(test, size.lf_left_info, c->size.lf_left_info);
	KUNIT_EXPECT_EQ(test, size.az_above, c->size.az_above);
	KUNIT_EXPECT_EQ(test, size.sw_left, c->size.sw_left);
}

struct avd_hevc_slices_case {
	const char *desc;
	bool tiles;
	u8 type;
	u32 flags;
	u32 addr;
	u8 col_idx;
	u8 l0_last;
	u8 l0_ref;
	u32 bytes;
	u32 data_offset;
	u32 num_entry_points;
	u32 entry_point;
	u32 available_entry_points;
	u32 payload;
	int ret;
};

#define AVD_TMVP V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_TEMPORAL_MVP_ENABLED

static const struct avd_hevc_slices_case avd_hevc_slices_cases[] = {
	{ "I slice at the first CTB", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .bytes = 100, .data_offset = 10, .payload = 100 },
	{ "I slice at the last CTB", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .addr = 15, .bytes = 100, .data_offset = 10, .payload = 100 },
	{ "slice address past the picture", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .addr = 16, .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "slice address far past the picture", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .addr = U32_MAX, .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "slice data ends one byte after the payload",
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .payload = 99, .ret = -EINVAL },
	{ "slice header longer than the slice", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .bytes = 10, .data_offset = 11, .payload = 100, .ret = -EINVAL },
	{ "slice with one byte of data", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .bytes = 11, .data_offset = 10, .payload = 11 },
	{ "slice header as long as the slice", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .bytes = 10, .data_offset = 10, .payload = 100, .ret = -EINVAL },
	{ "payload beyond the 31-bit range", .type = V4L2_HEVC_SLICE_TYPE_I,
	  .bytes = 100, .payload = U32_MAX, .ret = -EINVAL },
	{ "P slice, collocated picture in the list",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .flags = AVD_TMVP, .col_idx = 1,
	  .l0_last = 1, .l0_ref = 1, .bytes = 100, .payload = 100 },
	{ "P slice, collocated index past the active list",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .flags = AVD_TMVP, .col_idx = 2,
	  .l0_last = 1, .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "P slice without TMVP, unused collocated index",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .col_idx = 2, .l0_last = 1,
	  .bytes = 100, .payload = 100 },
	{ "P slice, collocated index past the list array",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .col_idx = 16, .l0_last = 15,
	  .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "P slice, active L0 reference index past active DPB",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .l0_ref = 2, .bytes = 100,
	  .payload = 100, .ret = -EINVAL },
	{ "P slice, active L0 reference index 0xfe rejected",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .l0_ref = 0xfe, .bytes = 100,
	  .payload = 100, .ret = -EINVAL },
	{ "P slice, missing reference sentinel 0xff accepted",
	  .type = V4L2_HEVC_SLICE_TYPE_P, .l0_ref = 0xff, .bytes = 100,
	  .payload = 100 },
	{ "B slice, valid L0 and L1 references",
	  .type = V4L2_HEVC_SLICE_TYPE_B, .l0_last = 1, .l0_ref = 1,
	  .bytes = 100, .payload = 100 },
	{ "B slice, missing L0/L1 reference sentinel 0xff accepted",
	  .type = V4L2_HEVC_SLICE_TYPE_B, .l0_ref = 0xff, .bytes = 100,
	  .payload = 100 },
	{ "B slice, active reference index 0xfe rejected",
	  .type = V4L2_HEVC_SLICE_TYPE_B, .l0_ref = 0xfe, .bytes = 100,
	  .payload = 100, .ret = -EINVAL },
	{ "invalid slice type 3",
	  .type = 3, .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "invalid slice type 255",
	  .type = 255, .bytes = 100, .payload = 100, .ret = -EINVAL },
	{ "two tiles, entry point inside the slice", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 1, .entry_point = 40,
	  .available_entry_points = 1, .payload = 100 },
	{ "two tiles, the first one empty", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 1, .entry_point = 0,
	  .available_entry_points = 1, .payload = 100, .ret = -EINVAL },
	{ "two tiles, the last one empty", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 1, .entry_point = 90,
	  .available_entry_points = 1, .payload = 100, .ret = -EINVAL },
	{ "two tiles, entry point past the payload", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 1, .entry_point = 91,
	  .available_entry_points = 1, .payload = 100, .ret = -EINVAL },
	{ "two tiles, entry point far past the payload", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 1, .entry_point = U32_MAX,
	  .available_entry_points = 1, .payload = 100, .ret = -EINVAL },
	{ "two tiles, more entry points than given", .tiles = true,
	  .type = V4L2_HEVC_SLICE_TYPE_I, .bytes = 100, .data_offset = 10,
	  .num_entry_points = 2, .entry_point = 40,
	  .available_entry_points = 1, .payload = 100, .ret = -EINVAL },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_slices, avd_hevc_slices_cases, desc);

static void avd_hevc_slices_test(struct kunit *test)
{
	const struct avd_hevc_slices_case *c = test->param_value;
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {};
	u32 ep[2] = { c->entry_point, c->entry_point };

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kzalloc(test, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);
	if (c->tiles) {
		pps.flags = V4L2_HEVC_PPS_FLAG_TILES_ENABLED |
			    V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING;
		pps.num_tile_columns_minus1 = 1;
	}
	decode->num_active_dpb_entries = 2;
	sl->slice_type = c->type;
	sl->flags = c->flags;
	sl->slice_segment_addr = c->addr;
	sl->collocated_ref_idx = c->col_idx;
	sl->num_ref_idx_l0_active_minus1 = c->l0_last;
	sl->num_ref_idx_l1_active_minus1 = c->l0_last;
	memset(sl->ref_idx_l0, c->l0_ref, sizeof(sl->ref_idx_l0));
	memset(sl->ref_idx_l1, c->l0_ref, sizeof(sl->ref_idx_l1));
	sl->bit_size = c->bytes * 8;
	sl->data_byte_offset = c->data_offset;
	sl->num_entry_point_offsets = c->num_entry_points;

	KUNIT_EXPECT_EQ(test,
			avd_hevc_check_slices(&sps, &pps, decode, sl, 1, ep,
					      c->available_entry_points,
					      c->payload),
			c->ret);
}

struct avd_hevc_weights_case {
	const char *desc;
	u8 type;
	u64 pps_flags;
	u8 luma;
	s8 delta_chroma;
	int ret;
};

static const struct avd_hevc_weights_case avd_hevc_weights_cases[] = {
	{ "P slice, largest denominators", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 7, 0, 0 },
	{ "P slice, chroma denominator below luma", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 7, -7, 0 },
	{ "P slice, luma denominator past 7", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 8, -8, -EINVAL },
	{ "P slice, luma shift past 31", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 255, 1, -EINVAL },
	{ "P slice, chroma denominator past 7", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 7, 1, -EINVAL },
	{ "B slice, negative chroma denominator", V4L2_HEVC_SLICE_TYPE_B,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED, 0, -1, -EINVAL },
	{ "P slice without weighted prediction", V4L2_HEVC_SLICE_TYPE_P,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED, 255, 0, 0 },
	{ "I slice", V4L2_HEVC_SLICE_TYPE_I,
	  V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED, 255, 0, 0 },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_weights, avd_hevc_weights_cases, desc);

/* The V4L2 core does not check the weight denominators of a slice. */
static void avd_hevc_weights_test(struct kunit *test)
{
	const struct avd_hevc_weights_case *c = test->param_value;
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_pps pps = { .flags = c->pps_flags };
	struct v4l2_ctrl_hevc_sps sps;
	u32 ep = 0;

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kzalloc(test, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);
	decode->num_active_dpb_entries = 1;
	sl->slice_type = c->type;
	sl->bit_size = 100 * 8;
	sl->pred_weight_table.luma_log2_weight_denom = c->luma;
	sl->pred_weight_table.delta_chroma_log2_weight_denom = c->delta_chroma;

	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), c->ret);
}

/* A slice only fits after the ones before it. */
static void avd_hevc_two_slices_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {};
	u32 ep = 0;

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[0].bit_size = 60 * 8;
	sl[0].data_byte_offset = 5;
	sl[1] = sl[0];
	sl[1].slice_segment_addr = 8;

	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    &ep, 1, 120), 0);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    &ep, 1, 119), -EINVAL);
}

/*
 * The entry point offsets split a slice's data into its tiles; the last tile
 * takes what the others leave. Offsets that add up to more than the slice
 * holds leave it less than nothing, even when each one fits the payload.
 */
static void avd_hevc_entry_points_sum_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {
		.flags = V4L2_HEVC_PPS_FLAG_TILES_ENABLED |
			 V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING,
		.num_tile_columns_minus1 = 3,
		.num_tile_rows_minus1 = 1,
	};
	u32 ep[6] = { 20, 20, 20, 20, 20, 20 };

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[0].bit_size = 100 * 8;
	sl[0].data_byte_offset = 10;
	sl[0].num_entry_point_offsets = 3;
	sl[1] = sl[0];
	sl[1].slice_segment_addr = 8;

	/* 10 header bytes, three tiles of 20 bytes and a last one of 30. */
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    ep, 3, 100), 0);
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    ep, 6, 200), 0);

	/* One byte more than the 90 data bytes of the slice. */
	ep[0] = 30;
	ep[1] = 30;
	ep[2] = 31;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    ep, 3, 100), -EINVAL);
	/*
	 * The same in the first of two slices: every offset and their sum
	 * stay inside the payload, but not inside the slice.
	 */
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    ep, 6, 200), -EINVAL);

	/* And in the second slice. */
	ep[0] = 20;
	ep[1] = 20;
	ep[2] = 20;
	ep[5] = 51;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    ep, 6, 200), -EINVAL);
}

struct avd_hevc_tile_slices_case {
	const char *desc;
	u32 num_slices;
	u32 ep_per_slice;
	u32 available_ep;
	int ret;
};

static const struct avd_hevc_tile_slices_case avd_hevc_tile_slices_cases[] = {
	{ "2x1 tiles, 1 slice, 1 entry point", 1, 1, 1, 0 },
	{ "2x1 tiles, 1 slice, 2 entry points", 1, 2, 2, -EINVAL },
	{ "0 slices", 0, 0, 0, -EINVAL },
	{ "2x1 tiles, 2 slices sharing a tile", 2, 0, 0, 0 },
	{ "2x1 tiles, 2 slices, 1 entry point each", 2, 1, 2, -EINVAL },
};

KUNIT_ARRAY_PARAM_DESC(avd_hevc_tile_slices, avd_hevc_tile_slices_cases, desc);

static void avd_hevc_tile_slices_test(struct kunit *test)
{
	const struct avd_hevc_tile_slices_case *c = test->param_value;
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {
		.flags = V4L2_HEVC_PPS_FLAG_TILES_ENABLED |
			 V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING,
		.num_tile_columns_minus1 = 1,
	};
	u32 ep[2] = { 20, 20 };
	u32 i;

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);
	for (i = 0; i < 2; i++) {
		sl[i].slice_type = V4L2_HEVC_SLICE_TYPE_I;
		sl[i].slice_segment_addr = i * 4;
		sl[i].bit_size = 100 * 8;
		sl[i].data_byte_offset = 10;
		sl[i].num_entry_point_offsets = c->ep_per_slice;
	}

	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl,
						    c->num_slices, ep,
						    c->available_ep, 200),
			c->ret);
}

static void *avd_hevc_test_cookie(struct vb2_buffer *vb, void *buf_priv)
{
	return buf_priv;
}

static const struct vb2_mem_ops avd_hevc_test_mem_ops = {
	.cookie = avd_hevc_test_cookie,
};

static void avd_hevc_test_expect_request_completed(struct kunit *test,
						   struct avd_ctx *ctx,
						   struct media_request *req,
						   int expected_ret)
{
	struct media_request_object *obj, *tmp;
	unsigned int completed = 0;

	KUNIT_EXPECT_EQ(test, avd_hevc_fmt_ops.run(ctx), expected_ret);
	KUNIT_EXPECT_EQ(test, req->state, MEDIA_REQUEST_STATE_COMPLETE);

	req->state = MEDIA_REQUEST_STATE_CLEANING;
	list_for_each_entry_safe(obj, tmp, &req->objects, list) {
		if (obj->completed)
			completed++;
		media_request_object_unbind(obj);
		media_request_object_put(obj);
	}
	KUNIT_EXPECT_EQ(test, completed, 1U);
}

/*
 * Legacy AVD codecs own v4l2_ctrl_request_complete() for every run, including
 * error exits from preamble setup (such as an undersized FIFO or a missing
 * required control). Leaving the request uncompleted stalls userspace poll().
 */
static void avd_hevc_preamble_error_completes_request_test(struct kunit *test)
{
	static const struct v4l2_ctrl_config slice_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
		.flags = V4L2_CTRL_FLAG_DYNAMIC_ARRAY,
		.type = V4L2_CTRL_TYPE_HEVC_SLICE_PARAMS,
		.dims = { 16 },
	};
	static const struct v4l2_ctrl_config ep_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_ENTRY_POINT_OFFSETS,
		.dims = { 16 },
		.max = 0xffffffff,
		.step = 1,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct v4l2_m2m_ctx *m2m;
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst;
	struct media_request *req;
	dma_addr_t src_dma = 0x220000000ULL;
	dma_addr_t dst_dma = 0x230000000ULL;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	m2m = kunit_kzalloc(test, sizeof(*m2m), GFP_KERNEL);
	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, m2m);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, req);

	ctx->dev = avd;
	ctx->fh.m2m_ctx = m2m;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->decoded_fmt.fmt.pix_mp.width = 1920;
	ctx->decoded_fmt.fmt.pix_mp.height = 1088;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 1920;
	/* Force avd_run_preamble() to latch setup_err = -EINVAL. */
	ctx->fifo_size = 0;
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	INIT_LIST_HEAD(&m2m->out_q_ctx.rdy_queue);
	INIT_LIST_HEAD(&m2m->cap_q_ctx.rdy_queue);
	spin_lock_init(&m2m->out_q_ctx.rdy_spinlock);
	spin_lock_init(&m2m->cap_q_ctx.rdy_spinlock);
	m2m->out_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	m2m->out_q_ctx.q.mem_ops = &avd_hevc_test_mem_ops;
	m2m->cap_q_ctx.q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	m2m->cap_q_ctx.q.mem_ops = &avd_hevc_test_mem_ops;

	req->mdev = &avd->mdev;
	req->state = MEDIA_REQUEST_STATE_QUEUED;
	kref_init(&req->kref);
	/* Hold an extra ref so media_request_object_complete() does not kfree(req). */
	kref_get(&req->kref);
	spin_lock_init(&req->lock);
	INIT_LIST_HEAD(&req->objects);
	init_waitqueue_head(&req->poll_wait);

	src->vb.vb2_buf.vb2_queue = &m2m->out_q_ctx.q;
	src->vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb.vb2_buf.num_planes = 1;
	src->vb.vb2_buf.planes[0].mem_priv = &src_dma;
	src->vb.vb2_buf.planes[0].length = 64;
	src->vb.vb2_buf.planes[0].bytesused = 64;
	src->vb.vb2_buf.req_obj.req = req;

	dst->base.vb.vb2_buf.vb2_queue = &m2m->cap_q_ctx.q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].mem_priv = &dst_dma;
	dst->base.vb.vb2_buf.planes[0].length = 1920 * 1088 * 2;

	v4l2_m2m_buf_queue(m2m, &src->vb);
	v4l2_m2m_buf_queue(m2m, &dst->base.vb);

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 2);
	KUNIT_ASSERT_NOT_NULL(test, v4l2_ctrl_new_custom(&ctx->ctrl_hdl,
							 &slice_cfg, NULL));
	KUNIT_ASSERT_NOT_NULL(test, v4l2_ctrl_new_custom(&ctx->ctrl_hdl,
							 &ep_cfg, NULL));
	KUNIT_ASSERT_EQ(test, ctx->ctrl_hdl.error, 0);

	/* Case 1: avd_run_preamble() sets setup_err = -EINVAL (undersized FIFO). */
	avd_hevc_test_expect_request_completed(test, ctx, req, -EINVAL);

	/*
	 * Case 2: FIFO fits and slice/entry-point controls exist, but picture
	 * controls are absent (the preamble refuses them with -ENOMEM).
	 */
	req->state = MEDIA_REQUEST_STATE_QUEUED;
	req->num_incomplete_objects = 0;
	kref_init(&req->kref);
	kref_get(&req->kref);
	ctx->fifo_size = 0x1000000;
	avd_hevc_test_expect_request_completed(test, ctx, req, -ENOMEM);
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);

	/* Case 3: FIFO fits, but required slice/entry-point controls are absent. */
	req->state = MEDIA_REQUEST_STATE_QUEUED;
	req->num_incomplete_objects = 0;
	kref_init(&req->kref);
	kref_get(&req->kref);
	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 0);
	KUNIT_ASSERT_EQ(test, ctx->ctrl_hdl.error, 0);

	avd_hevc_test_expect_request_completed(test, ctx, req, -EINVAL);
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
}

static void avd_hevc_inter_refs_and_mixed_slices_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	struct v4l2_ctrl_hevc_sps sps;
	struct v4l2_ctrl_hevc_pps pps = {};
	u32 ep = 0;

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	avd_hevc_test_sps(&sps);

	/* Inter slices with non-0xff refs require active DPB entries. */
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_P;
	sl[0].bit_size = 100 * 8;
	decode->num_active_dpb_entries = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);

	/* Empty DPB is accepted when every active reference is 0xff. */
	sl[0].ref_idx_l0[0] = 0xff;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), 0);

	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_B;
	sl[0].ref_idx_l1[0] = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);
	sl[0].ref_idx_l1[0] = 0xff;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), 0);

	/* Mixed valid and 0xff entries pass; out-of-range non-0xff fails. */
	decode->num_active_dpb_entries = 2;
	sl[0].num_ref_idx_l0_active_minus1 = 2;
	sl[0].num_ref_idx_l1_active_minus1 = 0;
	sl[0].ref_idx_l0[0] = 0xff;
	sl[0].ref_idx_l0[1] = 1;
	sl[0].ref_idx_l0[2] = 0;
	sl[0].ref_idx_l1[0] = 0xff;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), 0);
	sl[0].ref_idx_l0[0] = 0xfe;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);
	sl[0].ref_idx_l0[0] = 0;
	sl[0].ref_idx_l1[0] = 0xfe;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);

	/* Excessive DPB entry count is rejected. */
	decode->num_active_dpb_entries = V4L2_HEVC_DPB_ENTRIES_NUM_MAX + 1;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);

	/* Active L1 index is checked independently of L0. */
	decode->num_active_dpb_entries = 2;
	sl[0].num_ref_idx_l0_active_minus1 = 1;
	sl[0].num_ref_idx_l1_active_minus1 = 1;
	sl[0].ref_idx_l0[0] = 0;
	sl[0].ref_idx_l0[1] = 1;
	sl[0].ref_idx_l1[0] = 1;
	sl[0].ref_idx_l1[1] = 2;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);

	/* Out-of-range inactive entries past active_minus1 are ignored. */
	sl[0].ref_idx_l1[1] = 0;
	sl[0].ref_idx_l0[2] = 0xfe;
	sl[0].ref_idx_l1[2] = 0xfe;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), 0);

	/* Active reference counts past the reference list arrays are rejected. */
	sl[0].num_ref_idx_l0_active_minus1 = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);
	sl[0].num_ref_idx_l0_active_minus1 = 0;
	sl[0].num_ref_idx_l1_active_minus1 = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 1,
						    &ep, 1, 100), -EINVAL);

	/* Mixed I + P frame is non-intra and validates later inter slices. */
	memset(sl, 0, 2 * sizeof(*sl));
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[0].bit_size = 50 * 8;
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[1].slice_segment_addr = 8;
	sl[1].bit_size = 50 * 8;
	KUNIT_EXPECT_TRUE(test, avd_hevc_frame_is_intra(sl, 2));

	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_P;
	sl[1].num_ref_idx_l0_active_minus1 = 0;
	sl[1].ref_idx_l0[0] = 0;
	KUNIT_EXPECT_FALSE(test, avd_hevc_frame_is_intra(sl, 2));

	decode->num_active_dpb_entries = 0;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    &ep, 1, 100), -EINVAL);
	decode->num_active_dpb_entries = 1;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    &ep, 1, 100), 0);
	sl[1].ref_idx_l0[0] = 1;
	KUNIT_EXPECT_EQ(test, avd_hevc_check_slices(&sps, &pps, decode, sl, 2,
						    &ep, 1, 100), -EINVAL);
}

static void avd_hevc_missing_ref_slot_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	u8 total_refs = 0, slot;

	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	/* I-only or inter without 0xff in active lists: no missing ref. */
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[0].ref_idx_l0[0] = 0xff;
	KUNIT_EXPECT_FALSE(test, avd_hevc_has_missing_ref(sl, 1));

	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_P;
	sl[0].num_ref_idx_l0_active_minus1 = 0;
	sl[0].ref_idx_l0[0] = 0;
	sl[0].ref_idx_l0[1] = 0xff; /* inactive */
	KUNIT_EXPECT_FALSE(test, avd_hevc_has_missing_ref(sl, 1));

	/* Active 0xff in L0 or L1 (including later slice) sets missing ref. */
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_B;
	sl[1].num_ref_idx_l0_active_minus1 = 0;
	sl[1].num_ref_idx_l1_active_minus1 = 0;
	sl[1].ref_idx_l0[0] = 0;
	sl[1].ref_idx_l1[0] = 0xff;
	KUNIT_EXPECT_TRUE(test, avd_hevc_has_missing_ref(sl, 2));

	/* No missing ref keeps total_refs == active_dpb. */
	decode->num_active_dpb_entries = 3;
	slot = avd_hevc_missing_ref_slot(decode, false,
					 V4L2_HEVC_DPB_ENTRIES_NUM_MAX,
					 &total_refs);
	KUNIT_EXPECT_EQ(test, slot, 0);
	KUNIT_EXPECT_EQ(test, total_refs, 3);

	/* active_dpb = 0 with 0xff appends slot 0, total 1. */
	decode->num_active_dpb_entries = 0;
	slot = avd_hevc_missing_ref_slot(decode, true,
					 V4L2_HEVC_DPB_ENTRIES_NUM_MAX,
					 &total_refs);
	KUNIT_EXPECT_EQ(test, slot, 0);
	KUNIT_EXPECT_EQ(test, total_refs, 1);

	/* active_dpb = 3 with 0xff appends slot 3, total 4. */
	decode->num_active_dpb_entries = 3;
	slot = avd_hevc_missing_ref_slot(decode, true,
					 V4L2_HEVC_DPB_ENTRIES_NUM_MAX,
					 &total_refs);
	KUNIT_EXPECT_EQ(test, slot, 3);
	KUNIT_EXPECT_EQ(test, total_refs, 4);

	/* active_dpb = 16 with 0xff reuses slot 0, total 16. */
	decode->num_active_dpb_entries = V4L2_HEVC_DPB_ENTRIES_NUM_MAX;
	slot = avd_hevc_missing_ref_slot(decode, true,
					 V4L2_HEVC_DPB_ENTRIES_NUM_MAX,
					 &total_refs);
	KUNIT_EXPECT_EQ(test, slot, 0);
	KUNIT_EXPECT_EQ(test, total_refs, V4L2_HEVC_DPB_ENTRIES_NUM_MAX);

	/* T6040 max_refs = 8 reuses slot 0 at active_dpb = 8. */
	decode->num_active_dpb_entries = AVD_T6040_HEVC_MAX_REFS;
	slot = avd_hevc_missing_ref_slot(decode, true,
					 AVD_T6040_HEVC_MAX_REFS,
					 &total_refs);
	KUNIT_EXPECT_EQ(test, slot, 0);
	KUNIT_EXPECT_EQ(test, total_refs, AVD_T6040_HEVC_MAX_REFS);
}

static void avd_hevc_refs_backed_test(struct kunit *test)
{
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame *frame;
	struct avd_decoded_buffer *dst, *ref;
	struct v4l2_ctrl_hevc_decode_params *decode;
	struct v4l2_ctrl_hevc_slice_params *sl;
	u32 min_len;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	frame = kunit_kzalloc(test, sizeof(*frame), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	ref = kunit_kzalloc(test, sizeof(*ref), GFP_KERNEL);
	decode = kunit_kzalloc(test, sizeof(*decode), GFP_KERNEL);
	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, ref);
	KUNIT_ASSERT_NOT_NULL(test, decode);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	ctx->dev = avd;
	ctx->coded_fmt.fmt.pix_mp.width = 64;
	ctx->coded_fmt.fmt.pix_mp.height = 64;
	ctx->comp.start_offset = 64 * 64 * 3 / 2;
	fill_comp(&ctx->comp, AVD_IMG_FMT_420_8BIT, 64, 64);
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	frame->ctx = ctx;
	avd->building = frame;

	/* Align(comp end, 256) + mv_color_size(64, 64) = 256 */
	min_len = ALIGN(ctx->comp.start_offset + ctx->comp.size, AVD_ALIGN) + 256;

	dst->comp = ctx->comp;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].length = min_len;

	ref->comp = ctx->comp;
	ref->base.vb.vb2_buf.num_planes = 1;
	ref->base.vb.vb2_buf.planes[0].length = min_len;
	avd_ref_publish(ctx, ref, 1000);

	decode->num_active_dpb_entries = 1;
	decode->dpb[0].timestamp = 1000;
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_P;

	KUNIT_EXPECT_TRUE(test, avd_hevc_refs_backed(ctx, decode, sl, 1,
						     &dst->base.vb));
	avd_frame_put_refs(frame);

	/* Undersized reference CAPTURE buffer is rejected for inter frames. */
	ref->base.vb.vb2_buf.planes[0].length = min_len - 1;
	KUNIT_EXPECT_FALSE(test, avd_hevc_refs_backed(ctx, decode, sl, 1,
						      &dst->base.vb));
	avd_frame_put_refs(frame);

	/* Mixed [I, P] frame also checks active DPB backing buffers. */
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_P;
	KUNIT_EXPECT_FALSE(test, avd_hevc_refs_backed(ctx, decode, sl, 2,
						      &dst->base.vb));
	avd_frame_put_refs(frame);

	/* Pure I frame does not touch DPB backing buffers. */
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	KUNIT_EXPECT_TRUE(test, avd_hevc_refs_backed(ctx, decode, sl, 2,
						     &dst->base.vb));
	avd_frame_put_refs(frame);

	/* Undersized destination buffer is rejected even for I frames. */
	dst->base.vb.vb2_buf.planes[0].length = min_len - 1;
	KUNIT_EXPECT_FALSE(test, avd_hevc_refs_backed(ctx, decode, sl, 1,
						      &dst->base.vb));
	avd_frame_put_refs(frame);
}

static void avd_hevc_normalize_slices_overflow_test(struct kunit *test)
{
	struct v4l2_ctrl_hevc_slice_params *sl;

	sl = kunit_kcalloc(test, 2, sizeof(*sl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sl);

	/* Valid absolute-offset layout (FFmpeg style) rewrites to NAL-relative. */
	sl[0].data_byte_offset = 10;
	sl[0].bit_size = 40 * 8;
	sl[1].data_byte_offset = 60;
	sl[1].bit_size = 40 * 8;
	KUNIT_EXPECT_EQ(test, avd_hevc_normalize_slices(sl, 2, 100), 0);
	KUNIT_EXPECT_EQ(test, sl[0].data_byte_offset, 10U);
	KUNIT_EXPECT_EQ(test, sl[0].bit_size, 50U * 8);
	KUNIT_EXPECT_EQ(test, sl[1].data_byte_offset, 10U);
	KUNIT_EXPECT_EQ(test, sl[1].bit_size, 50U * 8);

	/* Slice whose rewritten bit_size would overflow u32 is rejected. */
	memset(sl, 0, 2 * sizeof(*sl));
	sl[0].data_byte_offset = 0x10000000U;
	sl[0].bit_size = 0x10000001U * 8U;
	KUNIT_EXPECT_EQ(test,
			avd_hevc_normalize_slices(sl, 1, 0x20000001U),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, sl[0].data_byte_offset, 0x10000000U);
	KUNIT_EXPECT_EQ(test, sl[0].bit_size, 0x10000001U * 8U);
}

static int avd_hevc_t6040_noop_resume(struct avd_dev *avd)
{
	return 0;
}

static void avd_hevc_t6040_noop_shutdown(struct avd_dev *avd)
{
}

/*
 * T6040 native frame prepare must classify mixed [I, P] multi-slice frames as
 * non-intra, emit the DPB reference table (plus a destination-backed fallback
 * slot for 0xff missing references), and classify pure [I, I] frames as intra.
 */
static void avd_hevc_t6040_frame_prepare_mixed_slices_test(struct kunit *test)
{
	static const struct avd_backend_ops backend = {
		.name = "test-hevc-t6040",
		.resume = avd_hevc_t6040_noop_resume,
		.shutdown = avd_hevc_t6040_noop_shutdown,
	};
	static const struct avd_queue_pm_ops qops = {};
	static const struct avd_variant variant = {};
	static const struct avd_decoded_fmt_desc decoded_fmts[] = {
		{
			.fourcc = V4L2_PIX_FMT_NV12,
			.image_fmt = AVD_IMG_FMT_420_8BIT,
		},
	};
	static const struct avd_coded_fmt_desc coded_fmt_desc = {
		.fourcc = V4L2_PIX_FMT_HEVC_SLICE,
		.ops = &avd_hevc_fmt_ops,
		.frame_ops = &avd_hevc_frame_ops,
		.decoded_fmts = decoded_fmts,
		.num_decoded_fmts = ARRAY_SIZE(decoded_fmts),
	};
	static const struct v4l2_ctrl_config sps_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_SPS,
	};
	static const struct v4l2_ctrl_config pps_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_PPS,
	};
	static const struct v4l2_ctrl_config dec_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_DECODE_PARAMS,
	};
	static const struct v4l2_ctrl_config scl_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_SCALING_MATRIX,
	};
	static const struct v4l2_ctrl_config slice_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
		.flags = V4L2_CTRL_FLAG_DYNAMIC_ARRAY,
		.type = V4L2_CTRL_TYPE_HEVC_SLICE_PARAMS,
		.dims = { 16 },
	};
	static const struct v4l2_ctrl_config ep_cfg = {
		.id = V4L2_CID_STATELESS_HEVC_ENTRY_POINT_OFFSETS,
		.dims = { 16 },
		.max = 0xffffffff,
		.step = 1,
	};
	struct avd_dev *avd;
	struct avd_ctx *ctx;
	struct avd_frame *frame;
	struct avd_buf fp_buf = {};
	struct v4l2_m2m_buffer *src;
	struct avd_decoded_buffer *dst, *ref;
	struct vb2_queue *out_q, *cap_q;
	struct v4l2_ctrl *c_sps, *c_pps, *c_dec, *c_scl, *c_sl, *c_ep;
	struct v4l2_ctrl_hevc_sps *sps;
	struct v4l2_ctrl_hevc_decode_params *dec;
	struct v4l2_ctrl_hevc_slice_params *sl;
	dma_addr_t src_dma = 0x220000000ULL;
	dma_addr_t dst_dma = 0x230000000ULL;
	dma_addr_t ref_dma = 0x240000000ULL;
	u8 *fp_cpu;
	u32 min_len, hdr0, ref0, ref1, sl1_ref0, sl1_ref1;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	frame = kunit_kzalloc(test, sizeof(*frame), GFP_KERNEL);
	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	dst = kunit_kzalloc(test, sizeof(*dst), GFP_KERNEL);
	ref = kunit_kzalloc(test, sizeof(*ref), GFP_KERNEL);
	out_q = kunit_kzalloc(test, sizeof(*out_q), GFP_KERNEL);
	cap_q = kunit_kzalloc(test, sizeof(*cap_q), GFP_KERNEL);
	fp_cpu = kunit_kzalloc(test, AVD_T6040_HEVC_END, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, dst);
	KUNIT_ASSERT_NOT_NULL(test, ref);
	KUNIT_ASSERT_NOT_NULL(test, out_q);
	KUNIT_ASSERT_NOT_NULL(test, cap_q);
	KUNIT_ASSERT_NOT_NULL(test, fp_cpu);

	avd->dev = kunit_device_register(test, "avd-hevc-t6040");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(avd->dev,
						     DMA_BIT_MASK(64)),
			0);
	avd->variant = &variant;
	avd_pm_init(avd, &backend, &qops);
	avd->pm.dart_active = true;

	ctx->dev = avd;
	ctx->coded_fmt_desc = &coded_fmt_desc;
	ctx->image_fmt = AVD_IMG_FMT_420_8BIT;
	ctx->coded_fmt.fmt.pix_mp.width = 64;
	ctx->coded_fmt.fmt.pix_mp.height = 64;
	ctx->decoded_fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	ctx->decoded_fmt.fmt.pix_mp.width = 64;
	ctx->decoded_fmt.fmt.pix_mp.height = 64;
	ctx->decoded_fmt.fmt.pix_mp.plane_fmt[0].bytesperline = 64;
	ctx->comp.start_offset = 64 * 64 * 3 / 2;
	fill_comp(&ctx->comp, AVD_IMG_FMT_420_8BIT, 64, 64);
	/* Keep KUnit's coherent DMA allocation under MAX_PAGE_ORDER. */
	ctx->fifo_size = SZ_4K;
	spin_lock_init(&ctx->ref_lock);
	INIT_LIST_HEAD(&ctx->refs);
	init_waitqueue_head(&ctx->ref_wait);

	KUNIT_ASSERT_EQ(test, avd_hevc_fmt_ops.start(ctx), 0);
	ctx->fifo_size = avd_fifo_size(64, 64);

	out_q->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	out_q->mem_ops = &avd_hevc_test_mem_ops;
	cap_q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	cap_q->mem_ops = &avd_hevc_test_mem_ops;

	min_len = ALIGN(ctx->comp.start_offset + ctx->comp.size, AVD_ALIGN) + 256;

	src->vb.vb2_buf.vb2_queue = out_q;
	src->vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->vb.vb2_buf.num_planes = 1;
	src->vb.vb2_buf.planes[0].mem_priv = &src_dma;
	src->vb.vb2_buf.planes[0].length = 100;
	src->vb.vb2_buf.planes[0].bytesused = 100;
	src->vb.vb2_buf.timestamp = 2000;

	dst->comp = ctx->comp;
	dst->base.vb.vb2_buf.vb2_queue = cap_q;
	dst->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->base.vb.vb2_buf.num_planes = 1;
	dst->base.vb.vb2_buf.planes[0].mem_priv = &dst_dma;
	dst->base.vb.vb2_buf.planes[0].length = min_len;

	ref->comp = ctx->comp;
	ref->base.vb.vb2_buf.vb2_queue = cap_q;
	ref->base.vb.vb2_buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	ref->base.vb.vb2_buf.num_planes = 1;
	ref->base.vb.vb2_buf.planes[0].mem_priv = &ref_dma;
	ref->base.vb.vb2_buf.planes[0].length = min_len;
	avd_ref_publish(ctx, ref, 1000);

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, 6);
	c_sps = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &sps_cfg, NULL);
	c_pps = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &pps_cfg, NULL);
	c_dec = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &dec_cfg, NULL);
	c_scl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &scl_cfg, NULL);
	c_sl = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &slice_cfg, NULL);
	c_ep = v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &ep_cfg, NULL);
	KUNIT_ASSERT_EQ(test, ctx->ctrl_hdl.error, 0);
	KUNIT_ASSERT_NOT_NULL(test, c_sps);
	KUNIT_ASSERT_NOT_NULL(test, c_pps);
	KUNIT_ASSERT_NOT_NULL(test, c_dec);
	KUNIT_ASSERT_NOT_NULL(test, c_scl);
	KUNIT_ASSERT_NOT_NULL(test, c_sl);
	KUNIT_ASSERT_NOT_NULL(test, c_ep);

	sps = c_sps->p_cur.p;
	avd_hevc_test_sps(sps);
	sps->chroma_format_idc = 1;

	dec = c_dec->p_cur.p;
	dec->num_active_dpb_entries = 1;
	dec->dpb[0].timestamp = 1000;

	/* Mixed [I, P] frame with valid ref 0 and missing ref 0xff. */
	c_sl->elems = 2;
	sl = c_sl->p_cur.p;
	memset(sl, 0, 2 * sizeof(*sl));
	sl[0].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	sl[0].bit_size = 50 * 8;
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_P;
	sl[1].slice_segment_addr = 8;
	sl[1].bit_size = 50 * 8;
	sl[1].num_ref_idx_l0_active_minus1 = 1;
	sl[1].ref_idx_l0[0] = 0;
	sl[1].ref_idx_l0[1] = 0xff;

	fp_buf.cpu = fp_cpu;
	fp_buf.size = AVD_T6040_HEVC_END;
	frame->ctx = ctx;
	frame->src = &src->vb;
	frame->dst = &dst->base.vb;
	frame->fp = &fp_buf;
	avd->building = frame;

	KUNIT_ASSERT_EQ(test, avd_hevc_frame_ops.prepare(ctx, frame), 0);
	KUNIT_EXPECT_FALSE(test, dst->hevc.is_intra);
	hdr0 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_HDR_OFF);
	KUNIT_EXPECT_EQ(test, hdr0 & AVD_OP_HDR_FLAG_INTRA(1), 0U);
	ref0 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_BUFS_OFF + 0xb8);
	ref1 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_BUFS_OFF + 0xb8 + 4);
	KUNIT_EXPECT_EQ(test, ref0 & (AVD_REF_NUM(15) | AVD_REF_FLAG_CONST),
			AVD_REF_NUM(1) | AVD_REF_FLAG_CONST);
	KUNIT_EXPECT_EQ(test, ref1 & (AVD_REF_NUM(15) | AVD_REF_FLAG_CONST),
			AVD_REF_NUM(1) | AVD_REF_FLAG_CONST);
	sl1_ref0 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_SLICES_OFF +
				      AVD_T6040_HEVC_SLICE_STRIDE + 0x08);
	sl1_ref1 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_SLICES_OFF +
				      AVD_T6040_HEVC_SLICE_STRIDE + 0x0c);
	KUNIT_EXPECT_EQ(test, sl1_ref0 & AVD_OP_REF_DBP_IDX(15),
			AVD_OP_REF_DBP_IDX(0));
	KUNIT_EXPECT_EQ(test, sl1_ref1 & AVD_OP_REF_DBP_IDX(15),
			AVD_OP_REF_DBP_IDX(1));

	avd_hevc_frame_ops.retire(ctx, frame, VB2_BUF_STATE_DONE);
	avd_frame_put_refs(frame);

	/* Pure [I, I] frame sets intra flag and skips reference table. */
	sl[1].slice_type = V4L2_HEVC_SLICE_TYPE_I;
	KUNIT_ASSERT_EQ(test, avd_hevc_frame_ops.prepare(ctx, frame), 0);
	KUNIT_EXPECT_TRUE(test, dst->hevc.is_intra);
	hdr0 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_HDR_OFF);
	KUNIT_EXPECT_NE(test, hdr0 & AVD_OP_HDR_FLAG_INTRA(1), 0U);
	ref0 = get_unaligned_le32(fp_cpu + AVD_T6040_HEVC_BUFS_OFF + 0xb8);
	KUNIT_EXPECT_EQ(test, ref0, 0U);

	avd_hevc_frame_ops.retire(ctx, frame, VB2_BUF_STATE_DONE);
	avd_frame_put_refs(frame);
	avd->building = NULL;
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
	avd_hevc_fmt_ops.stop(ctx);
}

static struct kunit_case avd_hevc_test_cases[] = {
	KUNIT_CASE_PARAM(avd_hevc_geometry_test, avd_hevc_geometry_gen_params),
	KUNIT_CASE(avd_hevc_sps_fmt_init_test),
	KUNIT_CASE_PARAM(avd_hevc_tiles_test, avd_hevc_tiles_gen_params),
	KUNIT_CASE(avd_hevc_tiles_array_test),
	KUNIT_CASE(avd_hevc_no_tiles_test),
	KUNIT_CASE_PARAM(avd_hevc_tile_scratch_test,
			 avd_hevc_tile_scratch_gen_params),
	KUNIT_CASE_PARAM(avd_hevc_slices_test, avd_hevc_slices_gen_params),
	KUNIT_CASE_PARAM(avd_hevc_weights_test, avd_hevc_weights_gen_params),
	KUNIT_CASE(avd_hevc_two_slices_test),
	KUNIT_CASE(avd_hevc_entry_points_sum_test),
	KUNIT_CASE_PARAM(avd_hevc_tile_slices_test,
			 avd_hevc_tile_slices_gen_params),
	KUNIT_CASE(avd_hevc_inter_refs_and_mixed_slices_test),
	KUNIT_CASE(avd_hevc_missing_ref_slot_test),
	KUNIT_CASE(avd_hevc_refs_backed_test),
	KUNIT_CASE(avd_hevc_normalize_slices_overflow_test),
	KUNIT_CASE(avd_hevc_t6040_frame_prepare_mixed_slices_test),
	KUNIT_CASE(avd_hevc_preamble_error_completes_request_test),
	{}
};

static struct kunit_suite avd_hevc_test_suite = {
	.name = "apple-avd-hevc",
	.test_cases = avd_hevc_test_cases,
};

kunit_test_suite(avd_hevc_test_suite);
