// SPDX-License-Identifier: BSD-2-Clause-Patent
// DP0 timings, checked against exact EDID rows. TU from sheng 7ef6081
// (ShengDpCore.h) and msm_dp_ctrl_calc_tu, including 18-bit RGB for UHD120.
// Keep the P0 diagnostics separate from the full-width desktop profiles.
#pragma once
#include "BaldurUsbDp.h"

namespace baldurVideo {
constexpr unsigned LargeFirst = 0xcb800000U, LargeSlot = 0x02000000U;
static_assert(LargeFirst + 2U * LargeSlot == 0xcf800000U, "end at upper BootShim destination");
struct Mode {
	BaldurDpTiming t;
	unsigned planeWidth, imageWidth, bpp;
	unsigned m, n, mvid, nvid, boundary, tuMinusOne, boundary2;
	constexpr bool patternOnly() const { return !bpp; }
	enum Link { DualHbr2, QuadHbr2, QuadHbr3Rgb6, QuadHbr3 } link;
	bool dsc = false;
	constexpr bool wide() const { return link != DualHbr2; }
	constexpr unsigned lanes() const { return wide() ? 4U : 2U; }
	constexpr unsigned depth() const { return (link == QuadHbr3Rgb6 && !dsc) ? 6U : 8U; }
	constexpr unsigned rate() const { return link == QuadHbr3Rgb6 || link == QuadHbr3 ? 0x1eU : 0x14U; }
	constexpr bool largeDesktop() const { return bpp == 4U && (wide() || planeWidth >= 2560U || uint64_t(planeWidth)*t.height > 0x280000U); }
	constexpr bool splitDesktop() const { return largeDesktop() && wide(); }
	constexpr unsigned first() const { return largeDesktop() ? LargeFirst : 0xfdf00000U; }
	constexpr unsigned slotBytes() const { return largeDesktop() ? LargeSlot : 0x00a00000U; }
	constexpr unsigned pitch() const { return planeWidth * bpp; }
	constexpr unsigned x() const { return t.h_sync_width + t.h_back_porch; }
	constexpr unsigned y() const { return t.v_sync_width + t.v_back_porch; }
	constexpr unsigned ht() const { return x() + t.width + t.h_front_porch; }
	constexpr unsigned vt() const { return y() + t.height + t.v_front_porch; }
	constexpr unsigned polarity() const { return (t.hsync_pos ? 0U : 1U) | (t.vsync_pos ? 0U : 2U); }
	// Round a non-representable EDID clock by at most 1 ppm. The
	// advertised pixel clock, blanking and refresh never change.
	static constexpr bool withinPpm(uint64_t a, uint64_t b) {
		return (a > b ? a - b : b - a) <= b / 1000000U;
	}
	constexpr bool clocksValid() const {
		return m && n && m < n && n <= 65535U && mvid && nvid &&
		       uint64_t(t.pclk_khz) * 3U * depth() <= uint64_t(rate()) * 27000U * lanes() * 8U &&
		       withinPpm(1350000ULL * m * (wide() ? 2U : 1U), uint64_t(t.pclk_khz) * n) &&
		       withinPpm(27000ULL * rate() * mvid, uint64_t(t.pclk_khz) * nvid);
	}
	constexpr bool valid(unsigned bytes) const {
		return pitch() * t.height <= bytes && !(pitch() & 63U) &&
		       planeWidth <= t.width && imageWidth <= planeWidth &&
		       !((t.width | imageWidth | planeWidth) & 3U) &&
		       (bpp == 3U || bpp == 4U) && (!wide() || (splitDesktop() && !(ht() & 1U) && !(t.h_sync_width & 1U))) && clocksValid();
	}
	bool matches(const BaldurDpTiming &s) const {
		return s.width == t.width && s.height == t.height && s.refresh_hz == t.refresh_hz &&
		       s.pclk_khz == t.pclk_khz && s.h_front_porch == t.h_front_porch &&
		       s.h_sync_width == t.h_sync_width && s.h_back_porch == t.h_back_porch &&
		       s.v_front_porch == t.v_front_porch && s.v_sync_width == t.v_sync_width &&
		       s.v_back_porch == t.v_back_porch && s.hsync_pos == t.hsync_pos && s.vsync_pos == t.vsync_pos;
	}
};

enum : unsigned { FHD, Fast, QHD, UHD120, UHD60, UHD30, UHD120Cta, HD,
                  QHDDesktop, UHD60Desktop, UHD120Desktop, QHD120Desktop,
                  FHD100, FHD50, HD50, UHD50Desktop, UHD30Desktop, UHD60RB, FHD24, FHD25, FHD30, UHD24Desktop, UHD25Desktop, Count };
constexpr unsigned DesktopModes[] = { FHD, Fast, HD, QHDDesktop, UHD60Desktop, UHD120Desktop,
                                      QHD120Desktop, FHD100, FHD50, HD50,
                                      UHD50Desktop, UHD30Desktop, UHD60RB, FHD24, FHD25, FHD30, UHD24Desktop, UHD25Desktop };
// Presets retain tested packetization and stable IDs. Other usable EDID
// timings are planned per connection, up to the same limit as the parser.
constexpr unsigned DesktopCount = BALDUR_DP_MAX_MODES;
constexpr Mode modes[Count] = {
	{{1920, 1080,  60, 148500, 88, 44, 148, 4, 5, 36, 1, 1}, 1920, 1724, 4,
	 11, 100, 55*327, 200*327, 0x26000e, 31, 0x41001b, Mode::DualHbr2},
	{{1920, 1080, 120, 297000, 88, 44, 148, 4, 5, 36, 1, 1}, 1920, 1724, 4,
	 11, 50, 55*327, 100*327, 0x0f0021, 39, 0, Mode::DualHbr2},
	// RGB888 has no alpha. LM4 supplies the outer 128 black pixels per side.
	{{2560, 1440,  60, 241500, 48, 32, 80, 3, 5, 33, 1, 0}, 2304, 2300, 3,
	 161, 900, 161*182, 360*182, 0x200024, 52, 0x450047, Mode::DualHbr2},
	// Pin C. Half-rate PIXEL0 with full-rate MSA. 4K120 DisplayID and
	// CTA are separate commands so a failed test never silently falls back.
	{{3840, 2160, 120, 1097750, 48, 32, 80, 3, 5, 119, 1, 0}, 0, 0, 0,
	 4391, 10800, 4391*10, 3240*10, 0x120025, 47, 0x230049, Mode::QuadHbr3Rgb6},
	{{3840, 2160, 60, 594000, 176, 88, 296, 8, 10, 72, 1, 1}, 0, 0, 0,
	 11, 50, 11*3275, 10*3275, 0x0b0021, 39, 0, Mode::QuadHbr2},
	// Control: same PIXEL0, HBR2 x2 and TU as FHD120. Never offer DMA2.
	{{3840, 2160, 30, 297000, 176, 88, 296, 8, 10, 72, 1, 1}, 0, 0, 0,
	 11, 50, 55*327, 100*327, 0x0f0021, 39, 0, Mode::DualHbr2},
	{{3840, 2160, 120, 1188000, 176, 88, 296, 8, 10, 72, 1, 1}, 0, 0, 0,
	 11, 25, 22*2184, 15*2184, 0x0a0021, 39, 0, Mode::QuadHbr3Rgb6},
	// Independent SDR framebuffer, CTA-4.
	{{1280, 720, 60, 74250, 110, 40, 220, 5, 5, 20, 1, 1}, 1280, 1280, 4,
	 11, 200, 55*163, 400*163, 0x58000d, 62, 0, Mode::DualHbr2},
	// Full-size BGRA. Never reuse the letterboxed RGB888 test plane.
	{{2560, 1440, 60, 241500, 48, 32, 80, 3, 5, 33, 1, 0}, 2560, 2560, 4,
	 161, 900, 161*182, 360*182, 0x200024, 52, 0x450047, Mode::DualHbr2},
	{{3840, 2160, 60, 594000, 176, 88, 296, 8, 10, 72, 1, 1}, 3840, 3840, 4,
	 11, 50, 11*3275, 10*3275, 0x0b0021, 39, 0, Mode::QuadHbr2},
	{{3840, 2160, 120, 1097750, 48, 32, 80, 3, 5, 119, 1, 0}, 3840, 3840, 4,
	 4391, 10800, 4391*10, 3240*10, 0x120025, 47, 0x230049, Mode::QuadHbr3Rgb6},
	// HBR2 x4, two 1280-wide fetches. TU computed with sheng_dp_calc_tu.
	{{2560, 1440, 120, 497750, 48, 32, 80,   3, 5, 77, 1, 0}, 2560, 2560, 4,
	 1991, 10800, 1991*30, 2160*30, 0x19001a, 36, 0x8b0033, Mode::QuadHbr2},
	// CTA VIC 64, 31 and 19. Keep the original one-pixel bus.
	{{1920, 1080, 100, 297000, 528, 44, 148, 4, 5, 36, 1, 1}, 1920, 1920, 4,
	 11, 50, 55*327, 100*327, 0x0f0021, 39, 0, Mode::DualHbr2},
	{{1920, 1080,  50, 148500, 528, 44, 148, 4, 5, 36, 1, 1}, 1920, 1920, 4,
	 11, 100, 55*327, 200*327, 0x26000e, 31, 0x41001b, Mode::DualHbr2},
	{{1280, 720, 50, 74250, 440, 40, 220, 5, 5, 20, 1, 1}, 1280, 1280, 4,
	 11, 200, 55*163, 400*163, 0x58000d, 62, 0, Mode::DualHbr2},
	// CTA VIC 96, 95. The old P0-only 4K30 x2 diagnostic stays separate.
	{{3840, 2160, 50, 594000, 1056, 88, 296, 8, 10, 72, 1, 1}, 3840, 3840, 4,
	 11, 50, 11*3275, 10*3275, 0x0b0021, 39, 0, Mode::QuadHbr2},
	{{3840, 2160, 30, 297000, 176, 88, 296, 8, 10, 72, 1, 1}, 3840, 3840, 4,
	 11, 100, 11*3276, 20*3276, 0x1f000e, 31, 0x41001b, Mode::QuadHbr2},
	// Reduced blanking for monitors without CTA VIC 97.
	{{3840, 2160, 60, 533250, 48, 32, 80, 3, 5, 54, 1, 0}, 3840, 3840, 4,
	 79, 400, 79*819, 80*819, 0x12001b, 35, 0x120035, Mode::QuadHbr2},
	// Film timings. The front porch is part of the EDID comparison.
	{{1920, 1080, 24, 74250, 638, 44, 148, 4, 5, 36, 1, 1}, 1920, 1920, 4,
	 11, 200, 55*163, 400*163, 0x460009, 39, 0x310011, Mode::DualHbr2},
	{{1920, 1080, 25, 74250, 528, 44, 148, 4, 5, 36, 1, 1}, 1920, 1920, 4,
	 11, 200, 55*163, 400*163, 0x460009, 39, 0x310011, Mode::DualHbr2},
	{{1920, 1080, 30, 74250, 88, 44, 148, 4, 5, 36, 1, 1}, 1920, 1920, 4,
	 11, 200, 55*163, 400*163, 0x460009, 39, 0x310011, Mode::DualHbr2},
	{{3840, 2160, 24, 297000, 1276, 88, 296, 8, 10, 72, 1, 1}, 3840, 3840, 4,
	 11, 100, 11*3276, 20*3276, 0x1f000e, 31, 0x41001b, Mode::QuadHbr2},
	{{3840, 2160, 25, 297000, 1056, 88, 296, 8, 10, 72, 1, 1}, 3840, 3840, 4,
	 11, 100, 11*3276, 20*3276, 0x1f000e, 31, 0x41001b, Mode::QuadHbr2},
};
constexpr bool validDesktops() {
	for (unsigned id : DesktopModes) {
		const auto &v = modes[id];
		const uint64_t total = uint64_t(v.ht()) * v.vt();
		if (!v.valid(v.slotBytes()) || (uint64_t(v.t.pclk_khz)*1000U+total/2)/total != v.t.refresh_hz ||
		    v.planeWidth != v.t.width || v.bpp != 4U || v.planeWidth > (v.splitDesktop() ? 5120U : 2560U))
			return false;
	}
	return true;
}
static_assert(validDesktops(), "desktop timing, PHY and slot capacity");
static_assert(modes[UHD120].clocksValid() && modes[UHD60].clocksValid() &&
              modes[UHD30].clocksValid() && modes[UHD120Cta].clocksValid(), "UHD PHY and MSA clocks");
} // namespace baldurVideo

// The scanout controller takes a copy. A reconnect can retire the old
// EDID and rebuild its transport plans while the previous route unwinds.
extern "C" bool baldur_dpu_dp_begin(uint32_t generation, unsigned mode, const baldurVideo::Mode *plan);
