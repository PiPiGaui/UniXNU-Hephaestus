// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared single-pixel DP0 timing and DMA2 layout. Only use an EDID match.
// TU rows for RGB8 HBR2 x2 checked against UniXNU-sheng 7ef6081
// package/ShengDpCore.h (sheng_dp_calc_tu). The pixel clock here is full
// rate, unlike SM8550's wide bus. The Y700 keeps the R45 1350 MHz parent.
#pragma once
#include "BaldurUsbDp.h"

namespace baldurVideo {
struct Mode {
	BaldurDpTiming t;
	unsigned planeWidth, imageWidth, bpp;
	unsigned m, n, mvid, nvid, boundary, tuMinusOne, boundary2;
	constexpr unsigned pitch() const { return planeWidth * bpp; }
	constexpr unsigned x() const { return t.h_sync_width + t.h_back_porch; }
	constexpr unsigned y() const { return t.v_sync_width + t.v_back_porch; }
	constexpr unsigned ht() const { return x() + t.width + t.h_front_porch; }
	constexpr unsigned vt() const { return y() + t.height + t.v_front_porch; }
	constexpr unsigned polarity() const { return (t.hsync_pos ? 0U : 1U) | (t.vsync_pos ? 0U : 2U); }
	constexpr bool valid(unsigned bytes) const {
		return pitch() * t.height <= bytes && !(pitch() & 63U) &&
		       planeWidth <= t.width && imageWidth <= planeWidth &&
		       !((t.width | imageWidth | planeWidth) & 3U) &&
		       (bpp == 3U || bpp == 4U) && t.pclk_khz * 24U <= 8640000U &&
		       1350000ULL * m == uint64_t(t.pclk_khz) * n &&
		       540000ULL * mvid == uint64_t(t.pclk_khz) * nvid;
	}
	bool matches(const BaldurDpTiming &s) const {
		return s.width == t.width && s.height == t.height && s.refresh_hz == t.refresh_hz &&
		       s.pclk_khz == t.pclk_khz && s.h_front_porch == t.h_front_porch &&
		       s.h_sync_width == t.h_sync_width && s.h_back_porch == t.h_back_porch &&
		       s.v_front_porch == t.v_front_porch && s.v_sync_width == t.v_sync_width &&
		       s.v_back_porch == t.v_back_porch && s.hsync_pos == t.hsync_pos && s.vsync_pos == t.vsync_pos;
	}
};

enum : unsigned { FHD, Fast, QHD, Count };
constexpr Mode modes[Count] = {
	{{1920, 1080,  60, 148500, 88, 44, 148, 4, 5, 36, 1, 1}, 1920, 1724, 4,
	 11, 100, 55*327, 200*327, 0x26000e, 31, 0x41001b},
	{{1920, 1080, 120, 297000, 88, 44, 148, 4, 5, 36, 1, 1}, 1920, 1724, 4,
	 11, 50, 55*327, 100*327, 0x0f0021, 39, 0},
	// RGB888 has no alpha. LM4 supplies the outer 128 black pixels per side.
	{{2560, 1440,  60, 241500, 48, 32, 80, 3, 5, 33, 1, 0}, 2304, 2300, 3,
	 161, 900, 161*182, 360*182, 0x200024, 52, 0x450047},
};
} // namespace baldurVideo
