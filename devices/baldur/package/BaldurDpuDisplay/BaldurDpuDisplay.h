/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * DPU v13.0 Zero-Copy Scanout, Video-Mode VBlank IRQ Mux (INTF_1 DSI + INTF_0 DP0),
 * Seamless In-Place VFP Refresh Switching (30..165 Hz), and AW99706A Backlight API.
 */
#ifndef BALDUR_DPU_DISPLAY_H
#define BALDUR_DPU_DISPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Direct scanout state & SMMU slot mapper (GopFramebuffer contract) */
extern volatile uint32_t native_ufs_dpu_state;
extern volatile uint32_t native_external_display_active;

uint32_t native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count);

/* SM8850P DPU v13.0 direct scanout + VFP refresh control */
bool     baldur_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height,
                                 uint32_t stride, uint32_t mode);
bool     baldur_dpu_flip(uint32_t iova, uint32_t stride);
bool     baldur_dpu_flush_pending(uint32_t *raw_flush);
bool     baldur_dpu_faulted(void);
uint32_t baldur_dpu_vig0_addr(void);
uint32_t baldur_dpu_panel_iova(void);
uint32_t baldur_dpu_panel_stride(void);
uint32_t baldur_dpu_live_hz(void);
bool     baldur_dpu_set_refresh_hz(uint32_t target_hz);
void     baldur_dpu_display_init(void);
size_t   baldur_dpu_format_diag(char *buf, size_t cap);
/* Optional, bounded observation of the stock two-pipe panel. Only the
 * primary display gate calls the sampling function. No register writes. */
bool     baldur_dpu_request_vig(void);
bool     baldur_dpu_vig_window(uint64_t start, uint32_t epoch);
int      baldur_dpu_sample_vig(uint32_t epoch, uint32_t left, uint32_t right, uint32_t *addr);
/* Primary work loop only. Uses existing scanout and IRQ samples. */
size_t   baldur_dpu_format_panel(char *buf, size_t cap, uint64_t us,
                                 uint32_t left, uint32_t right, bool fresh);
/* Boot-time VIG/CTL snapshot, up to 220 bytes including NUL. No live MMIO. */
size_t   baldur_dpu_format_route(char *buf, size_t cap);
size_t   baldur_dpu_format_overlay(char *buf, size_t cap);

/* Linear premultiplied BGRA8, pre-rotated panel coordinates, no scaling.
 * iova is the start of a clean, inactive 10 MiB splash slot. These calls
 * sleep. Reuse the prior slot only when present/disable returns true. */
struct baldur_dpu_overlay {
	uint32_t iova, stride;
	uint32_t src_x, src_y, dst_x, dst_y, width, height;
};
bool     baldur_dpu_overlay_ready(void);
bool     baldur_dpu_overlay_present(const struct baldur_dpu_overlay *plane);
bool     baldur_dpu_overlay_disable(void);

/* Strong GopFramebuffer VBlank & standby hooks (supersede weak stubs in GopDisplaySupport.cpp) */
int      sheng_dpu_vblank_register(void (*cb)(void *), void *ctx);
void     sheng_dpu_vblank_arm(bool enable);
/* One independent internal frame waiter. NULL releases only this vote. */
bool     baldur_dpu_pacing_vote(void (*cb)(void));
uint64_t sheng_dpu_vblank_last_abs(void);
void     sheng_display_standby_notify(bool off);
bool     sheng_display_standby_wait_awake(void);

/* Shared MDSS GIC SPI 83 demux for External DisplayPort (INTF_0 VSync & Underrun) */
void     baldur_ext_vblank_register(void (*cb)(uint64_t abs_time, uint64_t cont_time, void *ctx), void *ctx);
void     baldur_ext_vblank_enable(bool on);
uint32_t baldur_ext_vblank_count(void);
uint32_t baldur_ext_underrun_count(void);

/* Awinic AW99706A I2C12 Backlight + AppleARMBacklight impersonation for macOS CoreBrightness */
void     baldur_backlight_start(void);
bool     baldur_backlight_power(bool on);
void     baldur_backlight_note_frame(void);
bool     baldur_backlight_set_level(uint16_t level_12bit);
size_t   baldur_backlight_format_diag(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_DPU_DISPLAY_H */
