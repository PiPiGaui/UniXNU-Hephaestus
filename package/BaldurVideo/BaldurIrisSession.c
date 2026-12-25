/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris VPU 4.0 HFI Gen2 hardware decode session engine.
 */
#include "BaldurIrisSession.h"
#include "BaldurIrisTestBitstreams.h"

#include <string.h>

enum {
	INT_PERSIST  = 0,
	INT_BIN      = 1,
	INT_LINE     = 2,
	INT_COMV     = 3,
	INT_NON_COMV = 4,
};

struct session_ctx {
	uint32_t session_id;
	bool     opened;
	bool     started_in;
	bool     started_out;
	bool     stopped_in;
	bool     stopped_out;
	bool     closed;
	bool     psc_received;
	bool     drain_done;
	bool     session_err;
	uint32_t last_err;
	uint32_t psc_count;
	/* Subscribed input/PSC parameters (echoed onto PORT_RAW at output start). */
	uint32_t sub_res;
	uint32_t sub_crop[2];
	uint32_t sub_bit_depth;
	uint32_t sub_coded_frames;
	uint32_t sub_min_out;
	uint32_t sub_poc;
	uint32_t sub_profile;
	uint32_t sub_level;
	uint32_t sub_color_info;
	uint32_t fw_width;
	uint32_t fw_height;
	uint32_t fw_stride;
	uint32_t fw_scanlines;
	uint32_t bs_returned;
	uint32_t raw_done_count;
	bool     raw_got_frame;
	uint32_t raw_frame_idx;
	uint32_t raw_frame_offset;
	uint32_t raw_frame_size;
	uint32_t raw_frame_flags;
	uint32_t rx_count;
	uint32_t rx_types[6];
};

static uint32_t read_u32_le(const uint8_t *p)
{
	uint32_t v = 0U;
	memcpy(&v, p, sizeof(v));
	return v;
}

static void record_rx(struct session_ctx *s, uint32_t type)
{
	if (s->rx_count < 6U) {
		s->rx_types[s->rx_count] = type;
	} else {
		for (uint32_t i = 0U; i < 5U; ++i) {
			s->rx_types[i] = s->rx_types[i + 1U];
		}
		s->rx_types[5] = type;
	}
	s->rx_count++;
}

static void on_session_packet(void *raw_ctx,
                              uint32_t session_id,
                              uint32_t type,
                              uint32_t flags,
                              uint32_t port,
                              uint32_t payload_info,
                              const uint8_t *payload,
                              uint32_t payload_bytes)
{
	(void)payload_info;
	struct session_ctx *s = (struct session_ctx *)raw_ctx;
	if (!s) return;
	if (type == BALDUR_HFI_CMD_OPEN) {
		if ((flags & BALDUR_HFI_FW_FLAGS_SUCCESS) != 0U) {
			s->opened = true;
		} else {
			s->session_err = true;
			s->last_err = type;
		}
		return;
	}
	if (session_id != s->session_id) return;
	record_rx(s, type);

	if ((flags & BALDUR_HFI_FW_FLAGS_SESSION_ERR) != 0U ||
	    (type > BALDUR_HFI_SESS_ERR_BEGIN && type < BALDUR_HFI_SESS_ERR_END)) {
		/* VPU 4.0 quirk: ignore stale error flags stamped on input bitstream releases. */
		if (type == BALDUR_HFI_CMD_BUFFER && port == BALDUR_HFI_PORT_BITSTREAM) {
			s->bs_returned++;
			return;
		}
		s->session_err = true;
		s->last_err = type;
		return;
	}

	/* Ignore informational echoes on property packets so subscribed PSC values stay intact. */
	if (type > BALDUR_HFI_PROP_BEGIN && type < BALDUR_HFI_PROP_END &&
	    (flags & BALDUR_HFI_FW_FLAGS_INFO) != 0U) {
		return;
	}

	switch (type) {
	case BALDUR_HFI_CMD_START:
		if (port == BALDUR_HFI_PORT_BITSTREAM) s->started_in = true;
		else if (port == BALDUR_HFI_PORT_RAW) s->started_out = true;
		break;
	case BALDUR_HFI_CMD_STOP:
		if (port == BALDUR_HFI_PORT_BITSTREAM) s->stopped_in = true;
		else if (port == BALDUR_HFI_PORT_RAW) s->stopped_out = true;
		break;
	case BALDUR_HFI_CMD_CLOSE:
		s->closed = true;
		break;
	case BALDUR_HFI_CMD_DRAIN:
		break;
	case BALDUR_HFI_CMD_SETTINGS_CHANGE:
		if (port == BALDUR_HFI_PORT_BITSTREAM) {
			s->psc_received = true;
			s->psc_count++;
		}
		break;
	case BALDUR_HFI_PROP_BITSTREAM_RES:
		if (payload && payload_bytes >= 4U) {
			const uint32_t packed = read_u32_le(payload);
			const uint32_t w = (packed >> 16) & 0xFFFFU;
			const uint32_t h = packed & 0xFFFFU;
			if (w >= 64U && h >= 64U) {
				s->sub_res = packed;
				s->fw_width = w;
				s->fw_height = h;
			}
		}
		break;
	case BALDUR_HFI_PROP_CROP_OFFSETS:
		if (payload && payload_bytes >= 8U) {
			s->sub_crop[0] = read_u32_le(payload);
			s->sub_crop[1] = read_u32_le(payload + 4U);
		}
		break;
	case BALDUR_HFI_PROP_BIT_DEPTH:
		if (payload && payload_bytes >= 4U) s->sub_bit_depth = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_CODED_FRAMES:
		if (payload && payload_bytes >= 4U) s->sub_coded_frames = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_PIC_ORDER_CNT:
		if (payload && payload_bytes >= 4U) s->sub_poc = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_PROFILE:
		if (payload && payload_bytes >= 4U) s->sub_profile = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_LEVEL:
		if (payload && payload_bytes >= 4U) s->sub_level = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_SIGNAL_COLOR:
		if (payload && payload_bytes >= 4U) s->sub_color_info = read_u32_le(payload);
		break;
	case BALDUR_HFI_PROP_LINEAR_STRIDE:
		if (payload && payload_bytes >= 4U) {
			const uint32_t packed = read_u32_le(payload);
			s->fw_stride = (packed >> 16) & 0xFFFFU;
			s->fw_scanlines = packed & 0xFFFFU;
		}
		break;
	case BALDUR_HFI_PROP_BUF_FW_MIN_OUT:
		if (payload && payload_bytes >= 4U) {
			const uint32_t cnt = read_u32_le(payload);
			if (cnt >= 1U && cnt <= BALDUR_IRIS_MAX_OUT_BUFS) {
				s->sub_min_out = cnt;
			}
		}
		break;
	case BALDUR_HFI_INFO_DRAIN_LAST:
		s->drain_done = true;
		break;
	case BALDUR_HFI_INFO_PSC_LAST:
		s->psc_received = true;
		break;
	case BALDUR_HFI_CMD_BUFFER:
		if (payload && payload_bytes >= sizeof(struct baldur_iris_hfi_buffer)) {
			struct baldur_iris_hfi_buffer b;
			memcpy(&b, payload, sizeof(b));
			if (b.type == BALDUR_HFI_BUF_BITSTREAM) {
				s->bs_returned++;
			} else if (b.type == BALDUR_HFI_BUF_RAW) {
				s->raw_done_count++;
				if (b.data_size > 0U && !s->raw_got_frame) {
					s->raw_got_frame    = true;
					s->raw_frame_idx    = b.index;
					s->raw_frame_offset = b.data_offset;
					s->raw_frame_size   = b.data_size;
					s->raw_frame_flags  = b.flags;
				}
				if ((b.flags & BALDUR_HFI_BUF_FW_FLAG_LAST) != 0U) {
					s->drain_done = true;
				}
			}
		}
		break;
	default:
		break;
	}
}

static bool kick_and_wait(struct baldur_iris_hfi_state *hfi,
                          const struct baldur_iris_session_ops *ops,
                          const bool *flag,
                          const struct session_ctx *s,
                          uint32_t max_iters,
                          bool abort_on_sess_err)
{
	if (ops->raise_irq) ops->raise_irq(ops->ctx);
	for (uint32_t i = 0U; i < max_iters; ++i) {
		(void)baldur_iris_hfi_drain_msgq(hfi);
		(void)baldur_iris_hfi_drain_dbgq(hfi);
		if (hfi->sys_error || (abort_on_sess_err && s->session_err)) return false;
		if (flag && *flag) return true;
		if (ops->wait_msg) (void)ops->wait_msg(ops->ctx, 5U);
	}
	return flag ? *flag : true;
}

static bool queue_internal_buf(struct baldur_iris_hfi_state *hfi,
                               uint32_t session_id,
                               uint32_t hfi_type,
                               uint32_t port,
                               const struct baldur_iris_buf_mem *mem,
                               bool release)
{
	if (!mem || !mem->iova || !mem->size) return true;
	struct baldur_iris_hfi_buffer b;
	memset(&b, 0, sizeof(b));
	b.type         = hfi_type;
	b.index        = 0U;
	b.base_address = (uint64_t)mem->iova;
	b.buffer_size  = mem->size;
	return baldur_iris_hfi_enqueue_buffer(hfi, session_id, port, &b, release);
}

bool baldur_iris_session_decode_frame(struct baldur_iris_hfi_state *hfi,
                                      const struct baldur_iris_session_ops *ops,
                                      uint32_t session_id,
                                      enum baldur_iris_codec codec,
                                      uint32_t init_width,
                                      uint32_t init_height,
                                      const uint8_t *annexb,
                                      uint32_t annexb_bytes,
                                      uint32_t expected_y_crc32,
                                      uint32_t expected_uv_crc32,
                                      struct baldur_iris_decode_result *out)
{
	if (!hfi || !ops || !ops->alloc_buf || !ops->free_buf || !annexb || annexb_bytes == 0U || !out) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	struct baldur_iris_dec_buf_plan plan;
	if (!baldur_iris_vpu4x_plan_decode(codec, init_width, init_height, 4U, &plan)) {
		out->fail_stage = 1U;
		return false;
	}
	if (annexb_bytes > plan.bitstream_bytes) {
		out->fail_stage = 2U;
		return false;
	}

	const uint32_t init_res = (init_width << 16) | (init_height & 0xFFFFU);
	const uint32_t default_color = (5U << 26); /* UNSPECIFIED video_format=5, reserved primaries/xfer/matrix=0 */

	struct session_ctx s;
	memset(&s, 0, sizeof(s));
	s.session_id       = session_id;
	s.sub_res          = init_res;
	s.sub_crop[0]      = 0U;
	s.sub_crop[1]      = 0U;
	s.sub_bit_depth    = 0x00080008U;
	s.sub_coded_frames = 1U;
	s.sub_min_out      = plan.min_output_count;
	s.sub_poc          = 0U;
	s.sub_profile      = 4U;  /* H.264 High default (triggers clean PSC for Baseline streams) */
	s.sub_level        = 15U; /* H.264 Level 5.1 default */
	s.sub_color_info   = default_color;
	s.fw_width         = init_width;
	s.fw_height        = init_height;
	s.fw_stride        = plan.raw.y_stride;
	s.fw_scanlines     = plan.raw.y_scanlines;

	struct baldur_iris_buf_mem int_bufs[BALDUR_IRIS_INT_BUF_CNT];
	struct baldur_iris_buf_mem old_int_bufs[BALDUR_IRIS_INT_BUF_CNT];
	struct baldur_iris_buf_mem bs_buf;
	struct baldur_iris_buf_mem dpb_bufs[BALDUR_IRIS_MAX_OUT_BUFS];
	struct baldur_iris_buf_mem out_bufs[BALDUR_IRIS_MAX_OUT_BUFS];
	memset(int_bufs, 0, sizeof(int_bufs));
	memset(old_int_bufs, 0, sizeof(old_int_bufs));
	memset(&bs_buf, 0, sizeof(bs_buf));
	memset(dpb_bufs, 0, sizeof(dpb_bufs));
	memset(out_bufs, 0, sizeof(out_bufs));
	uint32_t dpb_buf_cnt = 0U;
	uint32_t out_buf_cnt = 0U;

	baldur_iris_hfi_set_session_cb(hfi, on_session_packet, &s);

	/* Stage 1: OPEN session + set codec + DEC_DEFAULT_HEADER=0. */
	if (!baldur_iris_hfi_enqueue_session_open(hfi, session_id, (uint32_t)codec) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_DEC_DEFAULT_HDR, BALDUR_HFI_PAYLOAD_U32, 0U) ||
	    !kick_and_wait(hfi, ops, &s.opened, &s, 100U, true)) {
		out->fail_stage = 10U;
		goto cleanup;
	}

	/* Stage 2: Configure all 9 input (BITSTREAM) session config params + controls
	 * using exact HFI Gen2 payload types (SIGNAL_COLOR uses PAYLOAD_32_PACKED). */
	const uint32_t stage_val = ((uint64_t)init_width * (uint64_t)init_height < 1280ULL * 720ULL) ? 1U : 2U;
	if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PAYLOAD_U32, s.sub_res) ||
	    !baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PAYLOAD_64_PACKED, s.sub_crop[0], s.sub_crop[1]) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BIT_DEPTH, BALDUR_HFI_PAYLOAD_U32, s.sub_bit_depth) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_CODED_FRAMES, BALDUR_HFI_PAYLOAD_U32, s.sub_coded_frames) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PAYLOAD_U32, s.sub_min_out) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_PIC_ORDER_CNT, BALDUR_HFI_PAYLOAD_U32, s.sub_poc) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PAYLOAD_U32_ENUM, s.sub_profile) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_LEVEL, BALDUR_HFI_PAYLOAD_U32_ENUM, s.sub_level) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_SIGNAL_COLOR, BALDUR_HFI_PAYLOAD_32_PACKED, s.sub_color_info) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BUF_HOST_MAX_CNT, BALDUR_HFI_PAYLOAD_U32, 64U) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_STAGE, BALDUR_HFI_PAYLOAD_U32, stage_val) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_PIPE, BALDUR_HFI_PAYLOAD_U32, BALDUR_IRIS_VPU4X_NUM_VPP_PIPE) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_DEC_RAP_START, BALDUR_HFI_PAYLOAD_U32, 1U)) {
		out->fail_stage = 11U;
		goto cleanup;
	}

	/* Stage 3: Allocate & enqueue PERSIST (PORT_NONE) and input internal buffers
	 * (BIN, COMV, NON_COMV, LINE on PORT_BITSTREAM) before START(BITSTREAM). */
	const uint32_t int_sizes[BALDUR_IRIS_INT_BUF_CNT] = {
		plan.persist_bytes, plan.bin_bytes, plan.line_bytes, plan.comv_bytes, plan.non_comv_bytes
	};
	const uint32_t int_types[BALDUR_IRIS_INT_BUF_CNT] = {
		BALDUR_HFI_BUF_PERSIST, BALDUR_HFI_BUF_BIN, BALDUR_HFI_BUF_LINE,
		BALDUR_HFI_BUF_COMV, BALDUR_HFI_BUF_NON_COMV
	};
	const uint32_t int_ports[BALDUR_IRIS_INT_BUF_CNT] = {
		BALDUR_HFI_PORT_NONE, BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_PORT_BITSTREAM,
		BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_PORT_BITSTREAM
	};
	for (uint32_t i = 0U; i < BALDUR_IRIS_INT_BUF_CNT; ++i) {
		if (!ops->alloc_buf(ops->ctx, int_sizes[i], &int_bufs[i])) {
			out->fail_stage = 13U;
			goto cleanup;
		}
		memset(int_bufs[i].va, 0, int_bufs[i].size);
		if (ops->sync_for_device) ops->sync_for_device(ops->ctx, int_bufs[i].va, int_bufs[i].size);
	}
	if (!queue_internal_buf(hfi, session_id, int_types[INT_PERSIST], int_ports[INT_PERSIST],
	                        &int_bufs[INT_PERSIST], false) ||
	    !queue_internal_buf(hfi, session_id, int_types[INT_BIN], int_ports[INT_BIN],
	                        &int_bufs[INT_BIN], false) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_COMV_BUF_COUNT, BALDUR_HFI_PAYLOAD_U32, plan.min_output_count) ||
	    !queue_internal_buf(hfi, session_id, int_types[INT_COMV], int_ports[INT_COMV],
	                        &int_bufs[INT_COMV], false) ||
	    !queue_internal_buf(hfi, session_id, int_types[INT_NON_COMV], int_ports[INT_NON_COMV],
	                        &int_bufs[INT_NON_COMV], false) ||
	    !queue_internal_buf(hfi, session_id, int_types[INT_LINE], int_ports[INT_LINE],
	                        &int_bufs[INT_LINE], false)) {
		out->fail_stage = 15U;
		goto cleanup;
	}

	/* Stage 4: Subscribe input PSC + properties, then START input (BITSTREAM) port ONLY. */
	static const uint32_t kPscProps[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES,
		BALDUR_HFI_PROP_CROP_OFFSETS,
		BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_CODED_FRAMES,
		BALDUR_HFI_PROP_BUF_FW_MIN_OUT,
		BALDUR_HFI_PROP_PIC_ORDER_CNT,
		BALDUR_HFI_PROP_PROFILE,
		BALDUR_HFI_PROP_LEVEL,
		BALDUR_HFI_PROP_SIGNAL_COLOR,
	};
	static const uint32_t kInSubProps[] = {
		BALDUR_HFI_PROP_NO_OUTPUT,
	};
	static const uint32_t kOutSubProps[] = {
		BALDUR_HFI_PROP_PICTURE_TYPE,
		BALDUR_HFI_PROP_CABAC_SESSION,
	};
	if (!baldur_iris_hfi_enqueue_subscribe_mode(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_MODE_PSC, kPscProps, (uint32_t)(sizeof(kPscProps) / sizeof(kPscProps[0]))) ||
	    !baldur_iris_hfi_enqueue_subscribe_mode(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_MODE_PROPERTY, kInSubProps, 1U) ||
	    !baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_CMD_START) ||
	    !kick_and_wait(hfi, ops, &s.started_in, &s, 100U, true)) {
		out->fail_stage = 16U;
		goto cleanup;
	}

	/* Stage 5: Queue Annex-B BITSTREAM buffer so VPU parses SPS/PPS and emits initial PSC. */
	if (!ops->alloc_buf(ops->ctx, plan.bitstream_bytes, &bs_buf)) {
		out->fail_stage = 17U;
		goto cleanup;
	}
	memset(bs_buf.va, 0, bs_buf.size);
	memcpy(bs_buf.va, annexb, annexb_bytes);
	if (ops->sync_for_device) ops->sync_for_device(ops->ctx, bs_buf.va, bs_buf.size);

	struct baldur_iris_hfi_buffer ib;
	memset(&ib, 0, sizeof(ib));
	ib.type         = BALDUR_HFI_BUF_BITSTREAM;
	ib.index        = 0U;
	ib.base_address = (uint64_t)bs_buf.iova;
	ib.buffer_size  = bs_buf.size;
	ib.data_size    = annexb_bytes;
	ib.timestamp    = 1000ULL;
	if (!baldur_iris_hfi_enqueue_buffer(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM, &ib, false)) {
		out->fail_stage = 18U;
		goto cleanup;
	}
	/* Wait up to 400 ms for initial PSC (firmware pauses input until output starts & resumes). */
	(void)kick_and_wait(hfi, ops, &s.psc_received, &s, 80U, true);
	if (hfi->sys_error || s.session_err) {
		out->fail_stage = 19U;
		goto cleanup;
	}

	/* Stage 6: Recompute output layout from firmware PSC params, configure RAW output port
	 * (OPB_ENABLE=1 + NV12 + LINEAR_STRIDE_SCANLINE), reconfigure input internal buffers on
	 * PSC (release old BIN/COMV/NON_COMV/LINE and queue fresh ones with updated COMV count,
	 * matching upstream iris_process_streamon_output), send STAGE/PIPE + RESUME, subscribe &
	 * START RAW port, then queue DPB + RAW + DRAIN. */
	uint32_t dpb_want = s.sub_min_out ? s.sub_min_out : 4U;
	if (dpb_want > BALDUR_IRIS_MAX_OUT_BUFS) dpb_want = BALDUR_IRIS_MAX_OUT_BUFS;
	uint32_t want_out = dpb_want;
	if (want_out < 4U) want_out = 4U;
	if (want_out > BALDUR_IRIS_MAX_OUT_BUFS) want_out = BALDUR_IRIS_MAX_OUT_BUFS;
	if (!baldur_iris_vpu4x_plan_decode(codec, s.fw_width, s.fw_height, want_out, &plan)) {
		out->fail_stage = 20U;
		goto cleanup;
	}
	s.fw_stride    = plan.raw.y_stride;
	s.fw_scanlines = plan.raw.y_scanlines;
	dpb_buf_cnt    = dpb_want;
	out_buf_cnt    = want_out;

	for (uint32_t i = 0U; i < dpb_buf_cnt; ++i) {
		if (!ops->alloc_buf(ops->ctx, plan.dpb_bytes, &dpb_bufs[i])) {
			out->fail_stage = 20U;
			goto cleanup;
		}
		memset(dpb_bufs[i].va, 0, dpb_bufs[i].size);
		if (ops->sync_for_device) ops->sync_for_device(ops->ctx, dpb_bufs[i].va, dpb_bufs[i].size);
	}
	for (uint32_t i = 0U; i < out_buf_cnt; ++i) {
		if (!ops->alloc_buf(ops->ctx, plan.raw.total_bytes, &out_bufs[i])) {
			out->fail_stage = 20U;
			goto cleanup;
		}
		memset(out_bufs[i].va, 0x5AU, out_bufs[i].size);
		if (ops->sync_for_device) ops->sync_for_device(ops->ctx, out_bufs[i].va, out_bufs[i].size);
	}

	const uint32_t packed_y_str  = (plan.raw.y_stride << 16) | (plan.raw.y_scanlines & 0xFFFFU);
	const uint32_t packed_uv_str = (plan.raw.uv_stride << 16) | (plan.raw.uv_scanlines & 0xFFFFU);
	const uint32_t out_stage = ((uint64_t)s.fw_width * (uint64_t)s.fw_height < 1280ULL * 720ULL) ? 1U : 2U;

	if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_OPB_ENABLE, BALDUR_HFI_PAYLOAD_U32, 1U) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_COLOR_FORMAT, BALDUR_HFI_PAYLOAD_U32_ENUM, BALDUR_HFI_COLOR_FMT_NV12) ||
	    !baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_LINEAR_STRIDE, BALDUR_HFI_PAYLOAD_64_PACKED, packed_y_str, packed_uv_str)) {
		out->fail_stage = 21U;
		goto cleanup;
	}
	if (s.psc_received) {
		/* Reconfigure input internal buffers on PSC (keep old buffers mapped until cleanup). */
		const uint32_t new_int_sizes[BALDUR_IRIS_INT_BUF_CNT] = {
			plan.persist_bytes, plan.bin_bytes, plan.line_bytes, plan.comv_bytes, plan.non_comv_bytes
		};
		static const uint32_t kReconfOrder[4] = {
			INT_BIN, INT_COMV, INT_NON_COMV, INT_LINE
		};
		for (uint32_t k = 0U; k < 4U; ++k) {
			const uint32_t idx = kReconfOrder[k];
			old_int_bufs[idx] = int_bufs[idx];
			memset(&int_bufs[idx], 0, sizeof(int_bufs[idx]));
			if (!queue_internal_buf(hfi, session_id, int_types[idx], int_ports[idx],
			                        &old_int_bufs[idx], true)) {
				out->fail_stage = 21U;
				goto cleanup;
			}
			if (!ops->alloc_buf(ops->ctx, new_int_sizes[idx], &int_bufs[idx])) {
				out->fail_stage = 21U;
				goto cleanup;
			}
			memset(int_bufs[idx].va, 0, int_bufs[idx].size);
			if (ops->sync_for_device) ops->sync_for_device(ops->ctx, int_bufs[idx].va, int_bufs[idx].size);
		}
		if (!queue_internal_buf(hfi, session_id, int_types[INT_BIN], int_ports[INT_BIN],
		                        &int_bufs[INT_BIN], false) ||
		    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
		        BALDUR_HFI_PROP_COMV_BUF_COUNT, BALDUR_HFI_PAYLOAD_U32, dpb_buf_cnt) ||
		    !queue_internal_buf(hfi, session_id, int_types[INT_COMV], int_ports[INT_COMV],
		                        &int_bufs[INT_COMV], false) ||
		    !queue_internal_buf(hfi, session_id, int_types[INT_NON_COMV], int_ports[INT_NON_COMV],
		                        &int_bufs[INT_NON_COMV], false) ||
		    !queue_internal_buf(hfi, session_id, int_types[INT_LINE], int_ports[INT_LINE],
		                        &int_bufs[INT_LINE], false)) {
			out->fail_stage = 21U;
			goto cleanup;
		}
	}
	if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_STAGE, BALDUR_HFI_PAYLOAD_U32, out_stage) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_PIPE, BALDUR_HFI_PAYLOAD_U32, BALDUR_IRIS_VPU4X_NUM_VPP_PIPE)) {
		out->fail_stage = 21U;
		goto cleanup;
	}
	if (s.psc_received) {
		if (!baldur_iris_hfi_enqueue_session_resume(hfi, session_id,
		        BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_SETTINGS_CHANGE)) {
			out->fail_stage = 21U;
			goto cleanup;
		}
	}
	/* Subscribe PORT_RAW PSC and echo exact firmware-reported src_subcr_params as PAYLOAD_U32 / 64_PACKED. */
	if (!baldur_iris_hfi_enqueue_subscribe_mode(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_MODE_PSC, kPscProps, (uint32_t)(sizeof(kPscProps) / sizeof(kPscProps[0]))) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PAYLOAD_U32, s.sub_res) ||
	    !baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PAYLOAD_64_PACKED, s.sub_crop[0], s.sub_crop[1]) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BIT_DEPTH, BALDUR_HFI_PAYLOAD_U32, s.sub_bit_depth) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_CODED_FRAMES, BALDUR_HFI_PAYLOAD_U32, s.sub_coded_frames) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PAYLOAD_U32, s.sub_min_out) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_PIC_ORDER_CNT, BALDUR_HFI_PAYLOAD_U32, s.sub_poc) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PAYLOAD_U32, s.sub_profile) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_LEVEL, BALDUR_HFI_PAYLOAD_U32, s.sub_level) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_SIGNAL_COLOR, BALDUR_HFI_PAYLOAD_U32, s.sub_color_info) ||
	    !baldur_iris_hfi_enqueue_subscribe_mode(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_MODE_PROPERTY, kOutSubProps, (uint32_t)(sizeof(kOutSubProps) / sizeof(kOutSubProps[0]))) ||
	    !baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_CMD_START) ||
	    !kick_and_wait(hfi, ops, &s.started_out, &s, 100U, true)) {
		out->fail_stage = 21U;
		goto cleanup;
	}

	for (uint32_t i = 0U; i < dpb_buf_cnt; ++i) {
		struct baldur_iris_hfi_buffer db;
		memset(&db, 0, sizeof(db));
		db.type         = BALDUR_HFI_BUF_DPB;
		db.index        = i;
		db.base_address = (uint64_t)dpb_bufs[i].iova;
		db.buffer_size  = dpb_bufs[i].size;
		if (!baldur_iris_hfi_enqueue_buffer(hfi, session_id, BALDUR_HFI_PORT_RAW, &db, false)) {
			out->fail_stage = 21U;
			goto cleanup;
		}
	}
	for (uint32_t i = 0U; i < out_buf_cnt; ++i) {
		struct baldur_iris_hfi_buffer ob;
		memset(&ob, 0, sizeof(ob));
		ob.type         = BALDUR_HFI_BUF_RAW;
		ob.index        = i;
		ob.base_address = (uint64_t)out_bufs[i].iova;
		ob.buffer_size  = out_bufs[i].size;
		if (!baldur_iris_hfi_enqueue_buffer(hfi, session_id, BALDUR_HFI_PORT_RAW, &ob, false)) {
			out->fail_stage = 21U;
			goto cleanup;
		}
	}

	if (!baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_CMD_DRAIN)) {
		out->fail_stage = 21U;
		goto cleanup;
	}
	if (ops->raise_irq) ops->raise_irq(ops->ctx);

	uint32_t handled_psc = s.psc_count;
	uint32_t post_drain_ticks = 0U;
	for (uint32_t iter = 0U; iter < 200U; ++iter) {
		(void)baldur_iris_hfi_drain_msgq(hfi);
		(void)baldur_iris_hfi_drain_dbgq(hfi);
		if (hfi->sys_error || s.session_err) break;
		if (s.psc_count > handled_psc) {
			(void)baldur_iris_hfi_enqueue_session_resume(hfi, session_id,
			    BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_SETTINGS_CHANGE);
			if (ops->raise_irq) ops->raise_irq(ops->ctx);
			handled_psc = s.psc_count;
		}
		if (s.raw_got_frame) break;
		if (s.drain_done && ++post_drain_ticks >= 10U) break;
		if (ops->wait_msg) (void)ops->wait_msg(ops->ctx, 5U);
	}

	if (!s.raw_got_frame || s.raw_frame_idx >= out_buf_cnt) {
		out->fail_stage = s.session_err ? 22U : 23U;
		goto cleanup;
	}

	/* Stage 7: Sync decoded NV12 frame to CPU and verify plane CRC32 + bar samples. */
	const struct baldur_iris_buf_mem *raw_m = &out_bufs[s.raw_frame_idx];
	if (ops->sync_for_cpu) ops->sync_for_cpu(ops->ctx, raw_m->va, raw_m->size);
	const uint32_t y_stride = s.fw_stride ? s.fw_stride : plan.raw.y_stride;
	const uint32_t y_scans  = s.fw_scanlines ? s.fw_scanlines : plan.raw.y_scanlines;
	const uint32_t y_off    = s.raw_frame_offset;
	const uint32_t uv_off   = y_off + y_stride * y_scans;
	if (uv_off + y_stride * (s.fw_height / 2U) > raw_m->size) {
		out->fail_stage = 24U;
		goto cleanup;
	}
	const uint32_t crop_l = (s.sub_crop[0] >> 16) & 0xFFFFU;
	const uint32_t crop_t = s.sub_crop[0] & 0xFFFFU;
	const uint32_t crop_r = (s.sub_crop[1] >> 16) & 0xFFFFU;
	const uint32_t crop_b = s.sub_crop[1] & 0xFFFFU;
	const uint32_t disp_w = (crop_l + crop_r < s.fw_width)  ? (s.fw_width  - crop_l - crop_r) : s.fw_width;
	const uint32_t disp_h = (crop_t + crop_b < s.fw_height) ? (s.fw_height - crop_t - crop_b) : s.fw_height;
	const uint8_t *y_ptr  = raw_m->va + y_off + (size_t)crop_t * y_stride + crop_l;
	const uint8_t *uv_ptr = raw_m->va + uv_off + (size_t)(crop_t / 2U) * y_stride + (crop_l & ~1U);

	out->width           = disp_w;
	out->height          = disp_h;
	out->y_stride        = y_stride;
	out->y_scanlines     = y_scans;
	out->raw_data_size   = s.raw_frame_size;
	out->y_crc32         = baldur_iris_crc32_plane(y_ptr, disp_w, y_stride, disp_h);
	out->uv_crc32        = baldur_iris_crc32_plane(uv_ptr, disp_w, y_stride, disp_h / 2U);
	if (disp_w >= 128U) {
		out->y_samples[0] = y_ptr[0];
		out->y_samples[1] = y_ptr[24];
		out->y_samples[2] = y_ptr[56];
		out->y_samples[3] = y_ptr[120];
	}
	out->crc_match = ((expected_y_crc32 == 0U || out->y_crc32 == expected_y_crc32) &&
	                  (expected_uv_crc32 == 0U || out->uv_crc32 == expected_uv_crc32));
	out->ok = true;

cleanup:
	out->last_sess_err   = s.last_err;
	out->psc_events      = s.psc_count;
	out->raw_done_events = s.raw_done_count;
	out->bs_returned     = s.bs_returned;
	out->drain_done      = s.drain_done ? 1U : 0U;
	out->rx_count        = s.rx_count;
	memcpy(out->rx_types, s.rx_types, sizeof(out->rx_types));

	/* Stage 8: Clean session teardown (STOP -> release internal buffers -> CLOSE). */
	if (s.opened && !hfi->sys_error) {
		if (s.started_out) {
			(void)baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_RAW, BALDUR_HFI_CMD_STOP);
			(void)kick_and_wait(hfi, ops, &s.stopped_out, &s, 60U, false);
		}
		if (s.started_in) {
			(void)baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_STOP);
			(void)kick_and_wait(hfi, ops, &s.stopped_in, &s, 60U, false);
		}
		for (uint32_t i = 0U; i < dpb_buf_cnt; ++i) {
			if (dpb_bufs[i].iova) {
				struct baldur_iris_hfi_buffer db;
				memset(&db, 0, sizeof(db));
				db.type         = BALDUR_HFI_BUF_DPB;
				db.index        = i;
				db.base_address = (uint64_t)dpb_bufs[i].iova;
				db.buffer_size  = dpb_bufs[i].size;
				(void)baldur_iris_hfi_enqueue_buffer(hfi, session_id, BALDUR_HFI_PORT_RAW, &db, true);
			}
		}
		for (uint32_t i = 0U; i < BALDUR_IRIS_INT_BUF_CNT; ++i) {
			if (int_bufs[i].iova) {
				(void)queue_internal_buf(hfi, session_id, int_types[i], int_ports[i], &int_bufs[i], true);
			}
		}
		(void)baldur_iris_hfi_enqueue_session_cmd(hfi, session_id, BALDUR_HFI_PORT_NONE, BALDUR_HFI_CMD_CLOSE);
		(void)kick_and_wait(hfi, ops, &s.closed, &s, 100U, false);
	}
	baldur_iris_hfi_set_session_cb(hfi, NULL, NULL);

	if (bs_buf.handle || bs_buf.va) ops->free_buf(ops->ctx, &bs_buf);
	for (uint32_t i = 0U; i < dpb_buf_cnt; ++i) {
		if (dpb_bufs[i].handle || dpb_bufs[i].va) ops->free_buf(ops->ctx, &dpb_bufs[i]);
	}
	for (uint32_t i = 0U; i < out_buf_cnt; ++i) {
		if (out_bufs[i].handle || out_bufs[i].va) ops->free_buf(ops->ctx, &out_bufs[i]);
	}
	for (uint32_t i = 0U; i < BALDUR_IRIS_INT_BUF_CNT; ++i) {
		if (int_bufs[i].handle || int_bufs[i].va) ops->free_buf(ops->ctx, &int_bufs[i]);
		if (old_int_bufs[i].handle || old_int_bufs[i].va) ops->free_buf(ops->ctx, &old_int_bufs[i]);
	}
	return out->ok;
}
