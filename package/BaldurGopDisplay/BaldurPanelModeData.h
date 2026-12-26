/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Built-in panel discrete refresh-rate mode table, IOAV timing builder, and
 * 256-byte EDID 1.4 + DisplayID 2.0 (ContainerID + Type VII) builder for
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur).
 *
 * Pure freestanding C/C++ so both the arm64e kernel display driver and host
 * ASan/UBSan test suites execute the exact same mode and EDID invariants.
 */
#ifndef BALDUR_PANEL_MODE_DATA_H
#define BALDUR_PANEL_MODE_DATA_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_PANEL_COLOR_ID       100U
#define BALDUR_PANEL_TIMING_ID_BASE 1000U
#define BALDUR_PANEL_MODE_COUNT     5U
#define BALDUR_PANEL_MODE_ALL_MASK  ((1U << BALDUR_PANEL_MODE_COUNT) - 1U)
#define BALDUR_PANEL_ID_165HZ       1000U
#define BALDUR_PANEL_ID_144HZ       1001U
#define BALDUR_PANEL_ID_120HZ       1002U
#define BALDUR_PANEL_ID_90HZ        1003U
#define BALDUR_PANEL_ID_60HZ        1004U

/* Reduced-blanking logical geometry used for IOAV timing elements and EDID. */
#define BALDUR_PANEL_RB_HBLANK      160U
#define BALDUR_PANEL_RB_HFRONT      48U
#define BALDUR_PANEL_RB_HSYNC       32U
#define BALDUR_PANEL_RB_HBACK       80U
#define BALDUR_PANEL_RB_VBLANK      23U
#define BALDUR_PANEL_RB_VFRONT      3U
#define BALDUR_PANEL_RB_VSYNC       6U
#define BALDUR_PANEL_RB_VBACK       14U

struct baldur_panel_mode {
	uint32_t id;
	uint32_t hz;
};

static const struct baldur_panel_mode kBaldurPanelModes[BALDUR_PANEL_MODE_COUNT] = {
	{ BALDUR_PANEL_ID_165HZ, 165U },
	{ BALDUR_PANEL_ID_144HZ, 144U },
	{ BALDUR_PANEL_ID_120HZ, 120U },
	{ BALDUR_PANEL_ID_90HZ,   90U },
	{ BALDUR_PANEL_ID_60HZ,   60U },
};

static inline int
baldur_panel_mode_index_by_id(uint32_t id)
{
	for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT; ++i) {
		if (kBaldurPanelModes[i].id == id) {
			return (int)i;
		}
	}
	return -1;
}

static inline int
baldur_panel_mode_index_by_hz(uint32_t hz)
{
	for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT; ++i) {
		if (kBaldurPanelModes[i].hz == hz) {
			return (int)i;
		}
	}
	return -1;
}

static inline uint32_t
baldur_panel_mode_hz(uint32_t id)
{
	const int idx = baldur_panel_mode_index_by_id(id);
	return idx >= 0 ? kBaldurPanelModes[idx].hz : 0U;
}

static inline uint32_t
baldur_panel_mode_id(uint32_t hz)
{
	const int idx = baldur_panel_mode_index_by_hz(hz);
	return idx >= 0 ? kBaldurPanelModes[idx].id : 0U;
}

static inline bool
baldur_panel_mode_enabled(uint32_t mask, uint32_t id)
{
	const int idx = baldur_panel_mode_index_by_id(id);
	return idx >= 0 && ((mask & (1U << (unsigned)idx)) != 0U);
}

static inline uint32_t
baldur_panel_mode_score(uint32_t id, uint32_t preferred_id, uint32_t hz)
{
	return (id == preferred_id) ? 200000U : (100000U + hz);
}

static inline uint64_t
baldur_panel_period_ns(uint32_t hz)
{
	if (hz == 0U) {
		hz = 60U;
	}
	return (1000000000ULL + (uint64_t)hz / 2ULL) / (uint64_t)hz;
}

static inline uint64_t
baldur_panel_q32_interval(uint32_t hz)
{
	if (hz == 0U) {
		hz = 60U;
	}
	return (1ULL << 32) / (uint64_t)hz;
}

static inline bool
baldur_panel_fill_ioav_timing(uint32_t width, uint32_t height, uint32_t hz, uint32_t td[20])
{
	if (!td || width == 0U || height == 0U || hz < 30U || hz > 240U) {
		return false;
	}
	memset(td, 0, sizeof(uint32_t) * 20U);
	const uint32_t htotal = width + BALDUR_PANEL_RB_HBLANK;
	const uint32_t vtotal = height + BALDUR_PANEL_RB_VBLANK;
	const uint64_t pclk = (uint64_t)htotal * (uint64_t)vtotal * (uint64_t)hz;
	if (pclk == 0ULL || pclk > 0xFFFFFFFFULL) {
		return false;
	}
	td[1]  = htotal;
	td[2]  = width;
	td[3]  = BALDUR_PANEL_RB_HSYNC;
	td[4]  = BALDUR_PANEL_RB_HBACK;
	td[5]  = BALDUR_PANEL_RB_HFRONT;
	td[7]  = 1U;
	td[9]  = vtotal;
	td[10] = height;
	td[11] = BALDUR_PANEL_RB_VSYNC;
	td[12] = BALDUR_PANEL_RB_VBACK;
	td[13] = BALDUR_PANEL_RB_VFRONT;
	td[14] = hz << 16;
	td[17] = (uint32_t)pclk;
	return true;
}

static inline void
baldur_panel_did_axis(uint8_t *out, uint32_t active, uint32_t blank,
                      uint32_t front, uint32_t sync, bool positive)
{
	const uint32_t values[4] = {
		active - 1U,
		blank - 1U,
		(front - 1U) | (positive ? 0x8000U : 0U),
		sync - 1U,
	};
	for (unsigned i = 0U; i < 4U; ++i) {
		out[2U * i]      = (uint8_t)(values[i] & 0xFFU);
		out[2U * i + 1U] = (uint8_t)((values[i] >> 8) & 0xFFU);
	}
}

/* Build a 256-byte EDID 1.4 + DisplayID 2.0 extension block:
 *   - Block 0 Base DTD: width x height @ 60 Hz (fits cleanly in 16-bit 10 kHz clock,
 *     never truncated to 0xFFFF).
 *   - Block 1 DisplayID 2.0:
 *       * Tag 0x29 Container ID (16-byte UUID for built-in digitizer matching)
 *       * Tag 0x22 Type VII Detailed Timings for all enabled modes > 60 Hz
 *         (up to 4 entries: 165/144/120/90 Hz -> 19 + 3 + 80 = 102 payload bytes;
 *         DisplayID checksum at x[107], EDID extension checksum at x[127]). */
static inline bool
baldur_panel_build_edid(uint8_t edid[256], uint32_t width, uint32_t height,
                        uint32_t width_mm, uint32_t height_mm,
                        const uint8_t container_uuid[16],
                        uint32_t mode_mask, uint32_t preferred_hz)
{
	if (!edid || !container_uuid || width == 0U || height == 0U ||
	    width > 4095U || height > 4095U) {
		return false;
	}
	memset(edid, 0, 256U);
	static const uint8_t kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	memcpy(edid, kHdr, sizeof(kHdr));
	edid[8]  = 0x55U; edid[9]  = 0xD8U; /* Manufacturer "UNX" */
	edid[10] = 0x01U;                   /* Product 1 */
	edid[17] = 2026U - 1990U;
	edid[18] = 1U; edid[19] = 4U;       /* EDID 1.4 */
	edid[20] = 0xA0U;                   /* Digital, 8 bpc */
	edid[21] = (uint8_t)((width_mm + 5U) / 10U > 255U ? 255U : (width_mm + 5U) / 10U);
	edid[22] = (uint8_t)((height_mm + 5U) / 10U > 255U ? 255U : (height_mm + 5U) / 10U);
	edid[23] = 120U;                    /* Gamma 2.2 */
	edid[24] = 0x06U;                   /* RGB 4:4:4 + sRGB + preferred timing */
	static const uint8_t kSrgb[10] = {
		0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54
	};
	memcpy(edid + 25, kSrgb, sizeof(kSrgb));
	for (unsigned i = 38U; i < 54U; ++i) {
		edid[i] = 0x01U;
	}

	const uint32_t hBlank = BALDUR_PANEL_RB_HBLANK;
	const uint32_t vBlank = BALDUR_PANEL_RB_VBLANK;
	const uint32_t hFront = BALDUR_PANEL_RB_HFRONT;
	const uint32_t hSync  = BALDUR_PANEL_RB_HSYNC;
	const uint32_t vFront = BALDUR_PANEL_RB_VFRONT;
	const uint32_t vSync  = BALDUR_PANEL_RB_VSYNC;
	const uint64_t pixels = (uint64_t)(width + hBlank) * (uint64_t)(height + vBlank);

	/* Base DTD always uses 60 Hz so the 16-bit 10 kHz pixel clock never saturates. */
	uint64_t baseClock10k = (pixels * 60ULL + 5000ULL) / 10000ULL;
	if (baseClock10k == 0ULL || baseClock10k > 0xFFFFULL) {
		return false;
	}
	uint8_t *d = edid + 54;
	d[0]  = (uint8_t)(baseClock10k & 0xFFU);
	d[1]  = (uint8_t)((baseClock10k >> 8) & 0xFFU);
	d[2]  = (uint8_t)(width & 0xFFU);
	d[3]  = (uint8_t)(hBlank & 0xFFU);
	d[4]  = (uint8_t)((((width >> 8) & 0xFU) << 4) | ((hBlank >> 8) & 0xFU));
	d[5]  = (uint8_t)(height & 0xFFU);
	d[6]  = (uint8_t)(vBlank & 0xFFU);
	d[7]  = (uint8_t)((((height >> 8) & 0xFU) << 4) | ((vBlank >> 8) & 0xFU));
	d[8]  = (uint8_t)(hFront & 0xFFU);
	d[9]  = (uint8_t)(hSync & 0xFFU);
	d[10] = (uint8_t)(((vFront & 0xFU) << 4) | (vSync & 0xFU));
	d[11] = 0U;
	d[12] = (uint8_t)(width_mm & 0xFFU);
	d[13] = (uint8_t)(height_mm & 0xFFU);
	d[14] = (uint8_t)((((width_mm >> 8) & 0xFU) << 4) | ((height_mm >> 8) & 0xFU));
	d[17] = 0x1AU; /* Digital separate sync, H+ V- (matches IOAV td[7]=1) */

	static const uint8_t kName[18] = {
		0, 0, 0, 0xFC, 0, 'U', 'n', 'i', 'X', 'N', 'U', '\n', ' ', ' ', ' ', ' ', ' ', ' '
	};
	memcpy(edid + 72, kName, sizeof(kName));
	/* Range limits descriptor (30-165 Hz, 30-255 kHz, 1200 MHz). */
	uint8_t *rl = edid + 90;
	rl[3] = 0xFD;
	rl[5] = 30U; rl[6] = 165U; rl[7] = 30U; rl[8] = 255U; rl[9] = 120U;
	rl[11] = 0x0A;
	for (unsigned i = 12U; i < 18U; ++i) {
		rl[i] = 0x20U;
	}
	edid[108 + 3] = 0x10U; /* Dummy descriptor */
	edid[126] = 1U;        /* 1 extension block */

	/* Block 1: DisplayID 2.0 extension */
	uint8_t *x = edid + 128;
	x[0] = 0x70U; /* DisplayID extension tag */
	x[1] = 0x20U; /* DisplayID 2.0 */
	x[2] = 19U;   /* Initial payload: Container ID block (3 + 16) */
	x[3] = 0x00U;
	x[4] = 0x00U;
	x[5] = 0x29U; x[6] = 0x00U; x[7] = 16U;
	memcpy(x + 8, container_uuid, 16U);

	/* Pack up to 4 Type VII timings (> 60 Hz: 165, 144, 120, 90 Hz) in one 0x22 block. */
	uint32_t hiHz[4] = {};
	unsigned hiCount = 0U;
	for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT && hiCount < 4U; ++i) {
		if ((mode_mask & (1U << i)) != 0U && kBaldurPanelModes[i].hz > 60U) {
			hiHz[hiCount++] = kBaldurPanelModes[i].hz;
		}
	}
	if (hiCount > 0U) {
		uint8_t *block = x + 5U + x[2];
		block[0] = 0x22U; /* Type VII Detailed Timing Data Block */
		block[1] = 0x00U;
		block[2] = (uint8_t)(hiCount * 20U);
		for (unsigned k = 0U; k < hiCount; ++k) {
			uint8_t *t = block + 3U + k * 20U;
			const uint64_t khz = (pixels * (uint64_t)hiHz[k] + 500ULL) / 1000ULL;
			if (khz == 0ULL || khz > 0x1000000ULL) {
				return false;
			}
			const uint32_t khzMinusOne = (uint32_t)(khz - 1ULL);
			t[0] = (uint8_t)(khzMinusOne & 0xFFU);
			t[1] = (uint8_t)((khzMinusOne >> 8) & 0xFFU);
			t[2] = (uint8_t)((khzMinusOne >> 16) & 0xFFU);
			t[3] = (hiHz[k] == preferred_hz) ? 0x88U : 0x08U;
			baldur_panel_did_axis(t + 4,  width,  hBlank, hFront, hSync, (d[17] & 2U) != 0U);
			baldur_panel_did_axis(t + 12, height, vBlank, vFront, vSync, (d[17] & 4U) != 0U);
		}
		x[2] = (uint8_t)(x[2] + 3U + hiCount * 20U);
	}
	/* Verify section checksum never collides with EDID extension checksum at x[127]. */
	const unsigned didEnd = 5U + (unsigned)x[2];
	if (didEnd >= 127U) {
		return false;
	}
	uint8_t didCheck = 0U;
	for (unsigned i = 1U; i < didEnd; ++i) {
		didCheck = (uint8_t)(didCheck - x[i]);
	}
	x[didEnd] = didCheck;

	for (unsigned block = 0U; block < 2U; ++block) {
		unsigned sum = 0U;
		for (unsigned i = 0U; i < 127U; ++i) {
			sum += edid[block * 128U + i];
		}
		edid[block * 128U + 127U] = (uint8_t)((0x100U - (sum & 0xFFU)) & 0xFFU);
	}
	return true;
}

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_PANEL_MODE_DATA_H */
