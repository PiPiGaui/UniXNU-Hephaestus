/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Mainline-aligned HFI Gen2 Phase-0 Queue & Packet Codec (SYS_INIT + IMAGE_VERSION).
 * Wire layout matches Linux drivers/media/platform/qcom/iris/ and UniXNU QcomIris.
 * Pure freestanding C11, host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_HFI_GEN2_H
#define BALDUR_IRIS_HFI_GEN2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Mainline Iris HFI Gen2 queue geometry (matches QcomIrisHfi.h):
 *   - Queue table header: 456 B at offset 0
 *   - 3 queues x 1 MiB (1024 * 64 * 16 = 0x100000 B) starting right after table
 *   - Queue block size rounded to 4 KiB: 0x301000 B
 *   - SFR buffer: 4 KiB at offset 0x301000 -> total mapped RAM 0x302000 B (770 pages)
 *   - UC_REGION_SIZE reported to VPU: 1 MiB aligned = 0x400000 B (4 MiB) */
#define BALDUR_IRIS_IFACEQ_QUEUE_SIZE     (1024U * 64U * 16U) /* 0x100000 = 1 MiB */
#define BALDUR_IRIS_QTBL_BYTES            456U
#define BALDUR_IRIS_QUEUE_BYTES           0x301000U
#define BALDUR_IRIS_SFR_OFF               BALDUR_IRIS_QUEUE_BYTES
#define BALDUR_IRIS_SFR_BYTES             0x001000U
#define BALDUR_IRIS_UC_MAP_BYTES          (BALDUR_IRIS_QUEUE_BYTES + BALDUR_IRIS_SFR_BYTES) /* 0x302000 */
#define BALDUR_IRIS_UC_REGION_SIZE        0x400000U /* 1 MiB aligned for UC_REGION_SIZE reg */
#define BALDUR_IRIS_CORE_PKT_SIZE         4096U

/* HFI Gen2 IDs (Linux media/qcom/iris/iris_hfi_gen2_defines.h) */
#define BALDUR_HFI_CMD_BEGIN              0x01000000U
#define BALDUR_HFI_CMD_INIT               0x01000001U
#define BALDUR_HFI_CMD_END                0x01FFFFFFU

#define BALDUR_HFI_PROP_BEGIN             0x03000000U
#define BALDUR_HFI_PROP_IMAGE_VERSION     0x03000001U
#define BALDUR_HFI_PROP_INTRA_FRAME_PC    0x03000002U
#define BALDUR_HFI_PROP_UBWC_MAX_CH       0x03000003U
#define BALDUR_HFI_PROP_UBWC_MAL_LEN      0x03000004U
#define BALDUR_HFI_PROP_UBWC_HBB          0x03000005U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL1   0x03000006U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL2   0x03000007U
#define BALDUR_HFI_PROP_UBWC_BANK_SWZL3   0x03000008U
#define BALDUR_HFI_PROP_UBWC_BANK_SPREAD  0x03000009U
#define BALDUR_HFI_PROP_END               0x03FFFFFFU

#define BALDUR_HFI_SYS_ERR_BEGIN          0x05000000U
#define BALDUR_HFI_SYS_ERROR_WD_TIMEOUT   0x05000001U
#define BALDUR_HFI_SYS_ERR_END            0x05FFFFFFU

/* Host & Firmware packet flags (exact iris_hfi_common.h / iris_hfi_gen2_defines.h) */
#define BALDUR_HFI_HOST_FLAGS_NONE        0x00000000U
#define BALDUR_HFI_HOST_FLAGS_INTR_REQ    0x00000001U
#define BALDUR_HFI_HOST_FLAGS_RESP_REQ    0x00000002U
#define BALDUR_HFI_HOST_FLAGS_NON_DISCARD 0x00000004U
#define BALDUR_HFI_HOST_FLAGS_GET_PROP    0x00000008U

#define BALDUR_HFI_FW_FLAGS_SUCCESS       0x00000001U
#define BALDUR_HFI_FW_FLAGS_INFO          0x00000002U
#define BALDUR_HFI_FW_FLAGS_SESSION_ERR   0x00000004U
#define BALDUR_HFI_FW_FLAGS_SYSTEM_ERR    0x00000008U

#define BALDUR_HFI_PAYLOAD_NONE           0U
#define BALDUR_HFI_PAYLOAD_U32            1U
#define BALDUR_HFI_PORT_NONE              0U
#define BALDUR_HFI_VIDEO_ARCH_LX          1U

struct baldur_iris_hfi_state {
	volatile uint8_t *uc_va;
	uint32_t          uc_iova;
	uint32_t          header_id;
	uint32_t          packet_id;
	bool              init_done;
	bool              init_failed;
	bool              sys_error;
	uint32_t          last_error;
	uint32_t          msg_packets;
	uint32_t          dbg_packets;
	char              fw_version[128];
	char              sfr_msg[128];
};

bool     baldur_iris_hfi_init_region(struct baldur_iris_hfi_state *st,
                                     volatile uint8_t *uc_va, uint32_t uc_size,
                                     uint32_t uc_iova);
bool     baldur_iris_hfi_enqueue_sys_init(struct baldur_iris_hfi_state *st, uint32_t ubwc_hbb);
bool     baldur_iris_hfi_enqueue_get_version(struct baldur_iris_hfi_state *st);
uint32_t baldur_iris_hfi_drain_msgq(struct baldur_iris_hfi_state *st);
uint32_t baldur_iris_hfi_drain_dbgq(struct baldur_iris_hfi_state *st);
void     baldur_iris_hfi_read_sfr(struct baldur_iris_hfi_state *st);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_HFI_GEN2_H */
