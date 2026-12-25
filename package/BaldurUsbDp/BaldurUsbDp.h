/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Dual Type-C USB 3.2/2.0 (DWC3 + Dual-Port UCSI + GPIO 30 HS Mux + Dual FSA4480
 * + Runtime-Adopted 26C5035r AppleUSBXDCI/AppleUSBXHCI) & DisplayPort 1.4 Alt-Mode
 * (mdss_dp0 + QMP v8 4-lane HBR3 + DPU v13.0 CTL_1/INTF_0 + External Display).
 */
#ifndef BALDUR_USB_DP_H
#define BALDUR_USB_DP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DisplayPort 1.4 timing mode extracted from sink EDID */
#define BALDUR_DP_MAX_MODES 48U

struct BaldurDpTiming {
	uint32_t width;
	uint32_t height;
	uint32_t refresh_hz;
	uint32_t pclk_khz;
	uint16_t h_front_porch;
	uint16_t h_sync_width;
	uint16_t h_back_porch;
	uint16_t v_front_porch;
	uint16_t v_sync_width;
	uint16_t v_back_porch;
	uint8_t  hsync_pos;
	uint8_t  vsync_pos;
};

struct BaldurDpAltEvent {
	bool     connected;
	bool     hpd_high;
	bool     hpd_irq;
	bool     reverse;
	uint8_t  pin_assign; /* 3=C(4L), 4=D(2L+USB3), 5=E(4L), 6=F(2L+USB3) */
	uint8_t  mux_mode;   /* 0=none, 1=USB3, 2=DP4L, 3=USB3+DP2L */
};

typedef void (*BaldurDpHotplugCb)(bool connected, void *ctx);

/* Master bootstrap (called from Macos27Services) */
void baldur_usb_dp_start(void);

/* Dual Type-C HS Port Mux (TLMM GPIO 30: 0 = bottom port0 USB3+DP, 1 = side port1 USB2.0) */
void    baldur_usb_set_port_mux(uint8_t port);
uint8_t baldur_usb_get_port_mux(void);

/* Dual FSA4480 switch on I2C5 (port 0 -> 0x43 bottom, port 1 -> 0x42 side).
 * mode: 0=USB2 only, 1=DP+USB2 (keeps USB 2.0 switch enabled in ALL DP modes per TB323FU patch 0134). */
int baldur_fsa4480_set_mode(uint8_t port, uint8_t mode, bool reverse);

/* Kaanapali patch 0213: switch DWC3 QSCRATCH UTMI-as-PIPE before/after 4-lane DP-only mode */
void baldur_dwc3_set_utmi_pipe(bool utmi_as_pipe);

/* QMP v8 Combo PHY mode coordination between USB3 and DP Alt Mode */
int baldur_qmp_set_dp_mode(bool dp_active, bool four_lane, bool reverse);

/* PMIC GLINK AltMode event delivery from BaldurUsb -> BaldurDp */
void baldur_dp_notify_altmode(const struct BaldurDpAltEvent *ev);
bool baldur_dp_repeat_pattern(unsigned action);

/* DisplayPort 1.4 & DPU v13.0 INTF_0 external scanout API */
void     baldur_dp_start(bool shared_usb2);
/* Serialize a shared AUX transaction with the combo PHY owner. */
bool     baldur_usb_aux_acquire(uint32_t *rail_mask);
void     baldur_usb_aux_release(void);
void     baldur_usb_phy_lock(void);
void     baldur_usb_phy_unlock(void);
void     baldur_usb_phy_transition_begin(void);
void     baldur_usb_phy_transition_end(void);
void     baldur_dp_usb_host_ready(void);
bool     baldur_dp_is_ready(void);
unsigned baldur_dp_get_edid(uint8_t *out, unsigned max_bytes);
unsigned baldur_dp_get_modes(struct BaldurDpTiming *out, unsigned max_modes);
bool     baldur_dp_get_active_mode(struct BaldurDpTiming *out);
bool     baldur_dp_set_mode(const struct BaldurDpTiming *mode, bool enable_tpg);
/* The external workloop submits BGRA pixels. Only the DP worker
 * owns the physical slots, AUX transactions and hardware transitions. */
bool baldur_dp_set_external_flush(unsigned mode);
bool baldur_dp_set_external_pacing(unsigned mode);
#if defined(NATIVE_LEGACY_MACOS)
__attribute__((weak_import))
#endif
bool baldur_dp_external_pacing(void);
#if defined(NATIVE_LEGACY_MACOS)
__attribute__((weak_import))
#endif
int baldur_dp_flush_pinned(const uint32_t *pages, unsigned count, unsigned bytes);
/* True means the complete source range was maintained synchronously.
 * False leaves all cache maintenance to the caller, as on older builds. */
#if defined(NATIVE_LEGACY_MACOS)
__attribute__((weak_import))
#endif
bool baldur_dp_external_flush(const void *src, unsigned bytes, unsigned *helper_bytes, bool *canceled);
bool baldur_dp_external_present(const void *, uint64_t, uint32_t, uint32_t, uint32_t);
bool baldur_dp_external_present_zc(void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t);
uint64_t baldur_dp_external_submit_seq(void);
uint64_t baldur_dp_external_latched_seq(void);
bool baldur_dp_external_scale(const void *, uint64_t, uint32_t, uint32_t, uint32_t, const uint32_t *, const uint32_t *);
bool baldur_dp_external_blit(uint32_t, uint32_t, int (*)(volatile void *, uint64_t, uint64_t, uint32_t, uint32_t, void *), void *);
bool baldur_external_attach(void);
/* DP worker only, after releasing the slot lock. NULL ends the stream. */
void baldur_external_latched(const struct BaldurDpTiming *mode);
/* The external IOMFB can always use its timer without this wake source. */
bool baldur_gop_external_wake(void *source, bool install);
uint64_t baldur_gop_external_phase(uint32_t pclk_khz);
uint32_t baldur_gop_external_epoch(void);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_USB_DP_H */
