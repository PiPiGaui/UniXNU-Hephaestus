/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris VPU 4.0 (num_vpp_pipe=2) decode buffer geometry
 * calculator. Every returned buffer size is 4 KiB page-aligned and meets or
 * exceeds VPU 4.0 firmware internal alignment & DMA_ALIGNMENT requirements.
 */
#include "BaldurIrisBufVpu4x.h"

#include <string.h>

static uint32_t align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1U) & ~(a - 1U);
}

static uint32_t ceil_div(uint32_t n, uint32_t d)
{
	return (n + d - 1U) / d;
}

bool baldur_iris_vpu4x_nv12_layout(uint32_t width,
                                   uint32_t height,
                                   struct baldur_iris_nv12_layout *out)
{
	if (!out || width < 64U || height < 64U || width > 8192U || height > 8192U) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const uint32_t y_stride    = align_up(width, BALDUR_IRIS_NV12_STRIDE_ALIGN);
	const uint32_t y_scanlines = align_up(height, BALDUR_IRIS_NV12_SCAN_ALIGN);
	const uint32_t y_bytes     = y_stride * y_scanlines;
	const uint32_t uv_stride   = y_stride;
	const uint32_t uv_scan     = align_up(ceil_div(height, 2U), 16U);
	const uint32_t uv_bytes    = uv_stride * uv_scan;
	const uint32_t total       = align_up(y_bytes + uv_bytes, 4096U);

	out->width        = width;
	out->height       = height;
	out->y_stride     = y_stride;
	out->y_scanlines  = y_scanlines;
	out->y_bytes      = y_bytes;
	out->uv_stride    = uv_stride;
	out->uv_scanlines = uv_scan;
	out->uv_bytes     = uv_bytes;
	out->total_bytes  = total;
	return true;
}

bool baldur_iris_vpu4x_plan_decode(enum baldur_iris_codec codec,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t min_output_count,
                                   struct baldur_iris_dec_buf_plan *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!baldur_iris_vpu4x_nv12_layout(width, height, &out->raw)) {
		return false;
	}

	const uint32_t pipes = BALDUR_IRIS_VPU4X_NUM_VPP_PIPE;
	const uint32_t aw = align_up(width, 64U);
	const uint32_t ah = align_up(height, 64U);
	const uint32_t mb_w = ceil_div(width, 16U);
	const uint32_t mb_h = ceil_div(height, 16U);
	const uint32_t out_cnt = (min_output_count >= 4U && min_output_count <= 32U)
	                         ? min_output_count : 8U;

	/* Bitstream input staging buffer (at least 512 KiB, scales for 4K/8K). */
	uint32_t bs = (aw * ah * 3U) / 2U;
	if (bs < 512U * 1024U) bs = 512U * 1024U;
	out->bitstream_bytes = align_up(bs, 4096U);
	out->min_output_count = out_cnt;

	/* BIN buffer: CABAC/syntax bin scratch scales with YUV area, floor at 1920x1088
	 * (~12.0 MiB safe upper bound >= 1280x736 threshold so VPU 4.0 never hits guard page). */
	uint32_t bin_area = aw * ah;
	if (bin_area < 1920U * 1088U) bin_area = 1920U * 1088U;
	const uint32_t yuv_ref = (bin_area * 3U) >> 1;

	/* Split-mode (OPB_ENABLE=1) internal UBWC NV12 DPB plane sizing (4 KiB aligned). */
	{
		const uint32_t y_data  = align_up(out->raw.y_stride * out->raw.y_scanlines, 4096U);
		const uint32_t y_meta  = align_up(align_up(ceil_div(width, 32U), 64U) *
		                                  align_up(ceil_div(height, 8U), 16U), 4096U);
		const uint32_t uv_data = align_up(out->raw.uv_stride *
		                                  align_up(ceil_div(height, 2U), 32U), 4096U);
		const uint32_t uv_meta = align_up(align_up(ceil_div(ceil_div(width, 2U), 16U), 64U) *
		                                  align_up(ceil_div(ceil_div(height, 2U), 8U), 16U), 4096U);
		uint32_t dpb = align_up(y_data + y_meta + uv_data + uv_meta, 4096U);
		if (dpb < 64U * 1024U) dpb = 64U * 1024U;
		out->dpb_bytes = dpb;
	}

	switch (codec) {
	case BALDUR_IRIS_CODEC_H264: {
		/* PERSIST: 512*288 (slist) + 3328*66 (display_buf) + 32*4096 (SEI) = 498,176 B -> 512 KiB. */
		out->persist_bytes = align_up(512U * 288U + 3328U * 66U + 32U * 4096U, 4096U);
		if (out->persist_bytes < 512U * 1024U) out->persist_bytes = 512U * 1024U;
		/* BIN: HDR + RES cabac bin buffers across 2 VPP pipes (~4x YUV, >= 12 MiB). */
		uint32_t bin_sz = align_up((yuv_ref * 4U) / pipes, BALDUR_IRIS_DMA_ALIGN) * pipes;
		out->bin_bytes = align_up(bin_sz, 4096U);
		/* COMV: co-located MV + zero-flag planes per DPB slot (VPU 3x/4x uses out_cnt). */
		uint32_t col_zero = align_up(align_up(mb_w << 2, 16U) * ((mb_h + 1U) >> 1), 64U) << 1;
		col_zero = align_up(col_zero, 512U);
		uint32_t col_mv = align_up(align_up(mb_w << 7, 16U) * ((mb_h + 1U) >> 1), 64U) << 1;
		col_mv = align_up(col_mv, 512U);
		uint32_t comv_slot = col_mv + col_zero + 512U;
		out->comv_bytes = align_up(comv_slot * (out_cnt + 4U) + 4096U, 4096U);
		/* NON_COMV: exact Kaanapali H.264 BSE + VPP cmd buffers + 32 x 2048B HW_PIC
		 * (>= 311,296 B for 128x128; capped at 1 MiB for VPP cmd per VPU spec). */
		{
			const uint32_t h32 = align_up(height, 32U);
			uint32_t slices = ceil_div(h32, 16U) * 48U;
			if (slices > 1800U) slices = 1800U;
			const uint32_t size_bse = slices * 128U;
			uint32_t size_vpp = slices * 512U;
			if (size_vpp > (1U << 20)) size_vpp = (1U << 20);
			const uint32_t hw_pic = 32U * 2048U;
			const uint32_t nc = align_up(size_bse, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(size_vpp, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(hw_pic, BALDUR_IRIS_DMA_ALIGN);
			out->non_comv_bytes = align_up(nc, 4096U);
		}
		/* LINE: exact H.264 FE/SE/PE/VSP/recon/QP line buffers + OPB VPSS line buffer. */
		{
			const uint32_t w16 = align_up(width, 16U);
			const uint32_t h16 = align_up(height, 16U);
			const uint32_t fe_top_data = 640U * w16 * 3U;
			const uint32_t fe_top_ctrl = 64U * mb_w;
			const uint32_t fe_lft_ctrl = 64U * mb_h;
			const uint32_t se_top_ctrl = 16U * mb_w;
			const uint32_t se_lft_ctrl = 16U * mb_h;
			const uint32_t pe_top_data = 384U * mb_w;
			const uint32_t vsp_top     = mb_w << 7;
			const uint32_t recon_dma   = h16 * 32U;
			const uint32_t qp_sz       = ceil_div(width, 64U) * ceil_div(height, 64U) * 128U;
			uint32_t line_sz = align_up(fe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(fe_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(fe_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                   align_up(se_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(se_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                   align_up(pe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(vsp_top,     BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(recon_dma,   BALDUR_IRIS_DMA_ALIGN) * 2U +
			                   align_up(qp_sz,       BALDUR_IRIS_DMA_ALIGN);
			line_sz = align_up(line_sz, BALDUR_IRIS_DMA_ALIGN);
			/* OPB VPSS line buffer (split mode enabled). */
			const uint32_t h8 = align_up(height, 8U);
			uint32_t opb_top = align_up((align_up(width, 32U) / 32U) * 256U, BALDUR_IRIS_DMA_ALIGN) + 31U * 256U;
			if (opb_top < 32U * h8) opb_top = 32U * h8;
			const uint32_t opb_llb = align_up((h8 / 2U) * 64U, 32U);
			const uint32_t vpss_lb = opb_top * 2U + opb_llb * 2U;
			out->line_bytes = align_up(line_sz + vpss_lb + 4096U, 4096U);
		}
		break;
	}
	case BALDUR_IRIS_CODEC_HEVC:
	case BALDUR_IRIS_CODEC_VP9:
	case BALDUR_IRIS_CODEC_AV1: {
		out->persist_bytes = (codec == BALDUR_IRIS_CODEC_AV1) ? (1024U * 1024U) : (512U * 1024U);
		uint32_t bin_sz = align_up((yuv_ref * 5U) / pipes, BALDUR_IRIS_DMA_ALIGN) * pipes;
		out->bin_bytes = align_up(bin_sz, 4096U);
		out->comv_bytes = align_up(mb_w * mb_h * 256U * out_cnt + (64U * 1024U), 4096U);
		out->non_comv_bytes = align_up(mb_h * 4096U + (512U * 1024U), 4096U);
		out->line_bytes = align_up(aw * 160U + ah * 96U * pipes + (512U * 1024U), 4096U);
		break;
	}
	default:
		return false;
	}
	return true;
}
