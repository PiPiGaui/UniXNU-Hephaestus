/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris VPU 4.0 HFI Gen2 H.264/HEVC/VP9/AV1 hardware
 * decode session state machine (Phase-1 single-frame & multi-frame decode).
 * Pure freestanding C11; host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_SESSION_H
#define BALDUR_IRIS_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "BaldurIrisBufVpu4x.h"
#include "BaldurIrisHfiGen2.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_IRIS_MAX_OUT_BUFS 24U
#define BALDUR_IRIS_INT_BUF_CNT  5U /* PERSIST, BIN, LINE, COMV, NON_COMV */

struct baldur_iris_buf_mem {
	uint8_t *va;
	uint32_t iova;
	uint32_t size;
	void    *handle;
};

struct baldur_iris_session_ops {
	void *ctx;
	bool (*alloc_buf)(void *ctx, uint32_t bytes, struct baldur_iris_buf_mem *out);
	void (*free_buf)(void *ctx, struct baldur_iris_buf_mem *buf);
	void (*sync_for_device)(void *ctx, const void *va, size_t bytes);
	void (*sync_for_cpu)(void *ctx, const void *va, size_t bytes);
	void (*raise_irq)(void *ctx);
	bool (*wait_msg)(void *ctx, uint32_t timeout_ms);
};

struct baldur_iris_decode_result {
	bool     ok;
	bool     crc_match;
	uint32_t width;
	uint32_t height;
	uint32_t y_stride;
	uint32_t y_scanlines;
	uint32_t raw_data_size;
	uint32_t y_crc32;
	uint32_t uv_crc32;
	uint8_t  y_samples[4];
	uint32_t fail_stage;
	uint32_t last_sess_err;
	uint32_t psc_events;
	uint32_t raw_done_events;
	uint32_t bs_returned;
	uint32_t drain_done;
	uint32_t rx_count;
	uint32_t rx_types[6];
};

/* Run a complete self-contained hardware decode session (OPEN -> subscribe ->
 * allocate internal + input + output buffers -> START -> enqueue bitstream +
 * DRAIN -> handle PSC if firmware sends one -> receive decoded NV12 frame ->
 * STOP -> release buffers -> CLOSE) and verify CRC32 if expected CRCs != 0. */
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
                                      struct baldur_iris_decode_result *out);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_SESSION_H */
