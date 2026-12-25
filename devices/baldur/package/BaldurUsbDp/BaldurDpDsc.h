/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room VESA DSC 1.2a (8-bpc RGB 4:4:4, 8.0 bpp, 4-slice 3840x2160) PPS builder,
 * DisplayPort 1.4a PPS SDP + FEC helpers, and Kaanapali DPU 13.0 DSC_2/DSC_3 register map.
 *
 * Strictly opt-in via boot-arg `tb-dp-dsc=1` (default 0).
 * Never touches internal dual-DSI DSC_0 (0x184000) or DSC_1 (0x184080).
 */
#ifndef BALDUR_DP_DSC_H
#define BALDUR_DP_DSC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Kaanapali DPU 13.0 External DP DSC_2 / DSC_3 & PP_4 / PP_5 Offsets (relative to MDSS) ---- */
#define BALDUR_DPU_PP4_BASE              0x00154000U
#define BALDUR_DPU_PP5_BASE              0x00155000U
#define BALDUR_DPU_PP_DCE_DATA_OUT_SWAP  0x001CU
#define BALDUR_DPU_PP_DSC_ENABLE_VAL     0x00000780U

#define BALDUR_DPU_DSC0_COMMON           0x00184000U /* Internal DSI0 — NEVER WRITE FROM DP! */
#define BALDUR_DPU_DSC2_COMMON           0x00184100U /* External DP0 left pair */
#define BALDUR_DPU_DSC3_COMMON           0x00184200U /* External DP0 right pair */
#define BALDUR_DPU_DSC2_ENC              0x00184F00U
#define BALDUR_DPU_DSC3_ENC              0x00184F80U

#define BALDUR_DPU_DSC_COMMON_MODE       0x0000U
#define BALDUR_DPU_DSC_ENC_DF_CTRL       0x0000U
#define BALDUR_DPU_DSC_ENC_GENERAL_STAT  0x0004U
#define BALDUR_DPU_DSC_ENC_HACTIVE_N     0x0008U
#define BALDUR_DPU_DSC_ENC_MAIN_CONF     0x000CU
#define BALDUR_DPU_DSC_ENC_PICTURE_SIZE  0x0010U
#define BALDUR_DPU_DSC_ENC_SLICE_SIZE    0x0014U
#define BALDUR_DPU_DSC_ENC_MISC_SIZE     0x0018U
#define BALDUR_DPU_DSC_ENC_HRD_DELAYS    0x001CU
#define BALDUR_DPU_DSC_ENC_RC_SCALE      0x0020U
#define BALDUR_DPU_DSC_ENC_RC_SCALE_INC  0x0024U
#define BALDUR_DPU_DSC_ENC_RC_OFFSETS_1  0x0028U
#define BALDUR_DPU_DSC_ENC_RC_OFFSETS_2  0x002CU
#define BALDUR_DPU_DSC_ENC_RC_OFFSETS_3  0x0030U
#define BALDUR_DPU_DSC_ENC_RC_OFFSETS_4  0x0034U
#define BALDUR_DPU_DSC_ENC_FLATNESS_QP   0x0038U
#define BALDUR_DPU_DSC_ENC_RC_MODEL_SZ   0x003CU
#define BALDUR_DPU_DSC_ENC_RC_CONFIG     0x0040U
#define BALDUR_DPU_DSC_ENC_RC_BUF_TH0    0x0044U /* 4 regs: 0x44, 0x48, 0x4C, 0x50 */
#define BALDUR_DPU_DSC_ENC_RC_MIN_QP0    0x0054U /* 5 regs: 0x54..0x64 */
#define BALDUR_DPU_DSC_ENC_RC_MAX_QP0    0x0068U /* 5 regs: 0x68..0x78 */

#define BALDUR_DPU_CTL_DSC_ACTIVE        0x00E8U
#define BALDUR_DPU_CTL_DSC_FLUSH         0x0104U
#define BALDUR_DPU_DSC_PAIR_MASK         ((1U << 2) | (1U << 3)) /* 0x0C = DSC_2 | DSC_3 */
#define BALDUR_DPU_FLUSH_DSC             (1U << 22)
#define BALDUR_DPU_INTF_CFG2_DSC_WIDE    0x00001011U /* DCE_DATA_COMPRESS | DATA_HCTL_EN | DATABUS_WIDEN */

/* ---- DPTX0 Link / P0 DSC 1.2 + FEC Constants ---- */
#define BALDUR_DP_MAINLINK_FEC_EN        (1U << 18)
#define BALDUR_DP_COMPRESSION_MODE_CTRL  0x0180U
#define BALDUR_DP_PPS_SDP_HEADER0        0x0184U
#define BALDUR_DP_PPS_SDP_HEADER1        0x0188U
#define BALDUR_DP_PPS_SDP_BODY0          0x018CU /* 32 words: 0x18C..0x208 */
#define BALDUR_DP_P0_DSC_DTO_OFF         0x007CU
#define BALDUR_DP_P0_DSC_DTO_3TO1        0x00030101U /* den=3, num=1, en=1 (24 bpp -> 8 bpp) */

#define BALDUR_DPCD_DSC_ENABLE           0x0160U
#define BALDUR_DPCD_FEC_CONFIG           0x0120U
#define BALDUR_DPCD_FEC_STATUS           0x0280U

/* Compute DisplayPort 1.4a 8-bit BCH parity byte (generator x^8 + x^2 + x + 1 = 0x07). */
static inline uint8_t
baldur_dp_sdp_parity(uint8_t byte)
{
	uint8_t p = 0U;
	for (unsigned i = 0U; i < 8U; ++i) {
		const uint8_t bit = (uint8_t)(((byte >> (7U - i)) ^ (p >> 7)) & 1U);
		p <<= 1;
		if (bit) p ^= 0x07U;
	}
	return p;
}

/* Clean-room VESA DSC 1.2a 128-byte PPS for 8-bpc RGB 4:4:4, 8.0 bpp, 4 horizontal slices.
 * Verified parameters for 3840x2160 (slice_w=960, slice_h=108, chunk=960 bytes). */
static inline bool
baldur_dp_dsc_build_pps_8bpc_8bpp(uint8_t pps[128],
                                  uint16_t width,
                                  uint16_t height,
                                  uint16_t slice_w,
                                  uint16_t slice_h)
{
	if (!pps || width == 0U || height == 0U || slice_w == 0U || slice_h == 0U ||
	    (width % slice_w) != 0U || (height % slice_h) != 0U || (slice_w % 3U) != 0U) {
		return false;
	}
	memset(pps, 0, 128U);

	/* Standard VESA DSC 1.2a Table E-5 RC thresholds & range parameters (8 bpc, 8 bpp) */
	static const uint8_t kBufThresh[14] = {
		14U, 28U, 42U, 56U, 70U, 84U, 98U, 105U, 112U, 119U, 121U, 123U, 125U, 126U
	};
	static const uint8_t kMinQp[15] = {
		0U, 0U, 1U, 1U, 3U, 3U, 3U, 3U, 3U, 3U, 5U, 5U, 5U, 7U, 13U
	};
	static const uint8_t kMaxQp[15] = {
		4U, 4U, 5U, 6U, 7U, 7U, 7U, 8U, 9U, 10U, 11U, 12U, 13U, 13U, 15U
	};
	static const int8_t kBpgOff[15] = {
		2, 0, 0, -2, -4, -6, -8, -8, -8, -10, -10, -12, -12, -12, -12
	};

	const uint16_t bpp_x16        = 128U;  /* 8.0 bpp in u6.4 */
	const uint16_t chunk_size     = slice_w; /* slice_w * 8 bits / 8 = slice_w bytes */
	const uint16_t initial_xmit   = 512U;
	const uint16_t initial_dec    = 526U;
	const uint16_t init_scale     = 32U;
	const uint16_t first_bpg      = 12U;
	const uint16_t rc_model_sz    = 8192U;
	const uint16_t initial_off    = 6144U;
	const uint16_t groups_per_line = (uint16_t)((slice_w + 2U) / 3U);
	const uint16_t nfl_bpg_off    = (uint16_t)(((uint32_t)first_bpg << 11) + slice_h - 1U) / slice_h;
	const uint32_t num_extra_mux  = 246U;
	const uint32_t slice_bits     = 8U * (uint32_t)chunk_size * (uint32_t)slice_h;
	const uint32_t hrd_bits       = rc_model_sz - initial_off + num_extra_mux;
	const uint32_t total_groups   = (uint32_t)groups_per_line * (uint32_t)slice_h;
	const uint16_t slice_bpg_off  = (uint16_t)(((hrd_bits << 11) + total_groups - 1U) / total_groups);
	const uint16_t final_off      = (uint16_t)(rc_model_sz - ((initial_xmit * bpp_x16 + 8U) >> 4) + num_extra_mux);
	const uint16_t rbs_min        = (uint16_t)(rc_model_sz - initial_off +
	                                           ((initial_xmit * bpp_x16 + 15U) >> 4) +
	                                           groups_per_line * first_bpg);
	(void)slice_bits; (void)rbs_min;
	const uint16_t scale_dec_int  = (uint16_t)(groups_per_line / (init_scale - 8U));
	const uint32_t final_scale    = ((uint32_t)rc_model_sz * 8U) / (rc_model_sz - final_off);
	const uint16_t scale_inc_int  = (final_scale > 9U)
	    ? (uint16_t)((((uint32_t)final_off << 11) / ((uint32_t)nfl_bpg_off + (uint32_t)slice_bpg_off)) /
	                 (8U * (final_scale - 9U)))
	    : 0U;

	pps[0]  = 0x12U; /* DSC v1.2 */
	pps[1]  = 0x00U; /* pps_identifier = 0 */
	pps[3]  = (uint8_t)((8U << 4) | 9U); /* bpc=8, linebuf_depth=9 */
	pps[4]  = (uint8_t)((1U << 5) | (1U << 4) | ((bpp_x16 >> 8) & 3U)); /* block_pred=1, convert_rgb=1 */
	pps[5]  = (uint8_t)(bpp_x16 & 0xFFU);
	pps[6]  = (uint8_t)(height >> 8);
	pps[7]  = (uint8_t)(height & 0xFFU);
	pps[8]  = (uint8_t)(width >> 8);
	pps[9]  = (uint8_t)(width & 0xFFU);
	pps[10] = (uint8_t)(slice_h >> 8);
	pps[11] = (uint8_t)(slice_h & 0xFFU);
	pps[12] = (uint8_t)(slice_w >> 8);
	pps[13] = (uint8_t)(slice_w & 0xFFU);
	pps[14] = (uint8_t)(chunk_size >> 8);
	pps[15] = (uint8_t)(chunk_size & 0xFFU);
	pps[16] = (uint8_t)((initial_xmit >> 8) & 3U);
	pps[17] = (uint8_t)(initial_xmit & 0xFFU);
	pps[18] = (uint8_t)(initial_dec >> 8);
	pps[19] = (uint8_t)(initial_dec & 0xFFU);
	pps[21] = (uint8_t)(init_scale & 0x3FU);
	pps[22] = (uint8_t)(scale_inc_int >> 8);
	pps[23] = (uint8_t)(scale_inc_int & 0xFFU);
	pps[24] = (uint8_t)((scale_dec_int >> 8) & 0x0FU);
	pps[25] = (uint8_t)(scale_dec_int & 0xFFU);
	pps[27] = (uint8_t)(first_bpg & 0x1FU);
	pps[28] = (uint8_t)(nfl_bpg_off >> 8);
	pps[29] = (uint8_t)(nfl_bpg_off & 0xFFU);
	pps[30] = (uint8_t)(slice_bpg_off >> 8);
	pps[31] = (uint8_t)(slice_bpg_off & 0xFFU);
	pps[32] = (uint8_t)(initial_off >> 8);
	pps[33] = (uint8_t)(initial_off & 0xFFU);
	pps[34] = (uint8_t)(final_off >> 8);
	pps[35] = (uint8_t)(final_off & 0xFFU);
	pps[36] = 3U;    /* flatness_min_qp */
	pps[37] = 12U;   /* flatness_max_qp */
	pps[38] = (uint8_t)(rc_model_sz >> 8);
	pps[39] = (uint8_t)(rc_model_sz & 0xFFU);
	pps[40] = 6U;    /* rc_edge_factor */
	pps[41] = 11U;   /* rc_quant_incr_limit0 */
	pps[42] = 11U;   /* rc_quant_incr_limit1 */
	pps[43] = 0x33U; /* rc_tgt_offset_hi=3, rc_tgt_offset_lo=3 */
	for (unsigned i = 0U; i < 14U; ++i) {
		pps[44U + i] = kBufThresh[i];
	}
	for (unsigned i = 0U; i < 15U; ++i) {
		const uint16_t entry = (uint16_t)((((uint16_t)kMinQp[i] & 0x1FU) << 11) |
		                                  (((uint16_t)kMaxQp[i] & 0x1FU) << 6) |
		                                  ((uint16_t)kBpgOff[i] & 0x3FU));
		pps[58U + 2U * i]      = (uint8_t)(entry >> 8);
		pps[58U + 2U * i + 1U] = (uint8_t)(entry & 0xFFU);
	}
	return true;
}

/* Pack 128-byte VESA PPS into DPTX0 SDP header (2 words) + body (32 words). */
static inline void
baldur_dp_dsc_pack_sdp(const uint8_t pps[128], uint32_t hdr[2], uint32_t body[32])
{
	const uint8_t hb[4] = { 0x00U, 0x10U, 0x7FU, 0x00U }; /* DP 1.4a PPS SDP header */
	const uint8_t pb[4] = {
		baldur_dp_sdp_parity(hb[0]), baldur_dp_sdp_parity(hb[1]),
		baldur_dp_sdp_parity(hb[2]), baldur_dp_sdp_parity(hb[3])
	};
	hdr[0] = (uint32_t)hb[0] | ((uint32_t)pb[0] << 8) | ((uint32_t)hb[1] << 16) | ((uint32_t)pb[1] << 24);
	hdr[1] = (uint32_t)hb[2] | ((uint32_t)pb[2] << 8) | ((uint32_t)hb[3] << 16) | ((uint32_t)pb[3] << 24);
	for (unsigned i = 0U; i < 32U; ++i) {
		const size_t o = (size_t)i * 4U;
		body[i] = (uint32_t)pps[o] | ((uint32_t)pps[o + 1U] << 8) |
		          ((uint32_t)pps[o + 2U] << 16) | ((uint32_t)pps[o + 3U] << 24);
	}
}

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_DP_DSC_H */
