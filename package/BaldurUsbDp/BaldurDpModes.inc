// SPDX-License-Identifier: BSD-2-Clause-Patent
// EDID 1.x, CTA-861 and DisplayID. No AUX transactions or link policy here.
// Keep full timings. Two 60 Hz modes can have different clocks and blanking.
// Cross-checked against DRM drm_edid.c, drm_displayid.c and edid-decode.

namespace dpEdid {
static unsigned le16(const uint8_t *p)
{
	return unsigned(p[0]) | (unsigned(p[1]) << 8);
}

static bool checksum(const uint8_t *p, unsigned length)
{
	unsigned sum = 0;
	for (unsigned i = 0; i < length; ++i) sum += p[i];
	return !(sum & 255U);
}

struct Modes {
	BaldurDpTiming *out;
	unsigned limit, count;

	// All inputs have at most 16 bits plus one, except the clock.
	void add(unsigned khz, unsigned w, unsigned h, unsigned hb, unsigned hf,
	         unsigned hs, unsigned vb, unsigned vf, unsigned vs, unsigned polarity)
	{
		if (count >= limit || !khz || w < 64U || h < 64U || !hs || !vs ||
		    !hf || !vf || hb <= hf + hs || vb <= vf + vs ||
		    w + hb > 65535U || h + vb > 65535U) return;
		const uint64_t total = uint64_t(w + hb) * (h + vb);
		const uint64_t hz = (uint64_t(khz) * 1000U + total / 2U) / total;
		if (!hz || hz > 0xffffU) return;
		for (unsigned i = 0; i < count; ++i) {
			const auto &m = out[i];
			if (m.pclk_khz == khz && m.width == w && m.height == h &&
			    m.h_front_porch == hf && m.h_sync_width == hs && m.h_back_porch == hb - hf - hs &&
			    m.v_front_porch == vf && m.v_sync_width == vs && m.v_back_porch == vb - vf - vs &&
			    m.hsync_pos == (polarity & 1U) && m.vsync_pos == ((polarity >> 1) & 1U)) return;
		}
		out[count++] = {w, h, uint32_t(hz), khz,
		                uint16_t(hf), uint16_t(hs), uint16_t(hb - hf - hs),
		                uint16_t(vf), uint16_t(vs), uint16_t(vb - vf - vs),
		                uint8_t(polarity & 1U), uint8_t((polarity >> 1) & 1U)};
	}

	void dtd(const uint8_t *d)
	{
		// 18-byte DTD. Require progressive, non-stereo, digital separate sync.
		if (!le16(d) || (d[17] & 0xf8U) != 0x18U || d[15] || d[16]) return;
		add(le16(d) * 10U, d[2] | ((d[4] & 0xf0U) << 4), d[5] | ((d[7] & 0xf0U) << 4),
		    d[3] | ((d[4] & 15U) << 8), d[8] | ((d[11] & 0xc0U) << 2),
		    d[9] | ((d[11] & 0x30U) << 4), d[6] | ((d[7] & 15U) << 8),
		    (d[10] >> 4) | ((d[11] & 12U) << 2), (d[10] & 15U) | ((d[11] & 3U) << 4),
		    d[17] >> 1);
	}

	void detailed(const uint8_t *d, bool type7)
	{
		// Type I and VII use N-1 fields. Bit 4 denotes interlace, bits 6:5
		// stereo. Bit 7 can indicate 4:2:0 support in newer Type VII blocks.
		if (d[3] & 0x70U) return;
		const unsigned units = 1U + (le16(d) | (unsigned(d[2]) << 16));
		const unsigned hp = le16(d + 8), vp = le16(d + 16);
		add(units * (type7 ? 1U : 10U), le16(d + 4) + 1U, le16(d + 12) + 1U,
		    le16(d + 6) + 1U, (hp & 0x7fffU) + 1U, le16(d + 10) + 1U,
		    le16(d + 14) + 1U, (vp & 0x7fffU) + 1U, le16(d + 18) + 1U,
		    (hp >> 15) | ((vp >> 15) << 1));
	}

	void svd(unsigned code)
	{
		// CTA native flag is present only for VIC 1..64. Never turn
		// an extended VIC (193+) into an unrelated lower resolution.
		if (code >= 129U && code <= 192U) code &= 127U;
		if (!code) return;
		struct Video {
			uint8_t vic, alias;
			uint32_t khz;
			uint16_t w, h, hb, hf, hs, vb, vf, vs, polarity;
		};
		// CTA progressive timings. Alias VICs differ in aspect metadata.
		// Order: VIC, alias, kHz, width, height, H/V blank, front, sync,
		// and positive sync flags (H=1, V=2). No guessed fractional modes.
		static constexpr Video modes[] = {
			{  1,   0,   25175,  640,  480,  160,   16, 96,  45, 10,  2, 0},
			{  2,   3,   27000,  720,  480,  138,   16, 62,  45,  9,  6, 0},
			{  4,  69,   74250, 1280,  720,  370,  110, 40,  30,  5,  5, 3},
			{ 16,  76,  148500, 1920, 1080,  280,   88, 44,  45,  4,  5, 3},
			{ 17,  18,   27000,  720,  576,  144,   12, 64,  49,  5,  5, 0},
			{ 19,  68,   74250, 1280,  720,  700,  440, 40,  30,  5,  5, 3},
			{ 31,  75,  148500, 1920, 1080,  720,  528, 44,  45,  4,  5, 3},
			{ 32,  72,   74250, 1920, 1080,  830,  638, 44,  45,  4,  5, 3},
			{ 33,  73,   74250, 1920, 1080,  720,  528, 44,  45,  4,  5, 3},
			{ 34,  74,   74250, 1920, 1080,  280,   88, 44,  45,  4,  5, 3},
			{ 41,  70,  148500, 1280,  720,  700,  440, 40,  30,  5,  5, 3},
			{ 42,  43,   54000,  720,  576,  144,   12, 64,  49,  5,  5, 0},
			{ 47,  71,  148500, 1280,  720,  370,  110, 40,  30,  5,  5, 3},
			{ 48,  49,   54000,  720,  480,  138,   16, 62,  45,  9,  6, 0},
			{ 52,  53,  108000,  720,  576,  144,   12, 64,  49,  5,  5, 0},
			{ 56,  57,  108000,  720,  480,  138,   16, 62,  45,  9,  6, 0},
			{ 60,  65,   59400, 1280,  720, 2020, 1760, 40,  30,  5,  5, 3},
			{ 61,  66,   74250, 1280,  720, 2680, 2420, 40,  30,  5,  5, 3},
			{ 62,  67,   74250, 1280,  720, 2020, 1760, 40,  30,  5,  5, 3},
			{ 63,  78,  297000, 1920, 1080,  280,   88, 44,  45,  4,  5, 3},
			{ 64,  77,  297000, 1920, 1080,  720,  528, 44,  45,  4,  5, 3},
			{ 79,   0,   59400, 1680,  720, 1620, 1360, 40,  30,  5,  5, 3},
			{ 80,   0,   59400, 1680,  720, 1488, 1228, 40,  30,  5,  5, 3},
			{ 81,   0,   59400, 1680,  720,  960,  700, 40,  30,  5,  5, 3},
			{ 82,   0,   82500, 1680,  720,  520,  260, 40,  30,  5,  5, 3},
			{ 83,   0,   99000, 1680,  720,  520,  260, 40,  30,  5,  5, 3},
			{ 84,   0,  165000, 1680,  720,  320,   60, 40, 105,  5,  5, 3},
			{ 85,   0,  198000, 1680,  720,  320,   60, 40, 105,  5,  5, 3},
			{ 86,   0,   99000, 2560, 1080, 1190,  998, 44,  20,  4,  5, 3},
			{ 87,   0,   90000, 2560, 1080,  640,  448, 44,  45,  4,  5, 3},
			{ 88,   0,  118800, 2560, 1080,  960,  768, 44,  45,  4,  5, 3},
			{ 89,   0,  185625, 2560, 1080,  740,  548, 44,  45,  4,  5, 3},
			{ 90,   0,  198000, 2560, 1080,  440,  248, 44,  20,  4,  5, 3},
			{ 91,   0,  371250, 2560, 1080,  410,  218, 44, 170,  4,  5, 3},
			{ 92,   0,  495000, 2560, 1080,  740,  548, 44, 170,  4,  5, 3},
			{ 93, 103,  297000, 3840, 2160, 1660, 1276, 88,  90,  8, 10, 3},
			{ 94, 104,  297000, 3840, 2160, 1440, 1056, 88,  90,  8, 10, 3},
			{ 95, 105,  297000, 3840, 2160,  560,  176, 88,  90,  8, 10, 3},
			{ 96, 106,  594000, 3840, 2160, 1440, 1056, 88,  90,  8, 10, 3},
			{ 97, 107,  594000, 3840, 2160,  560,  176, 88,  90,  8, 10, 3},
			{ 98,   0,  297000, 4096, 2160, 1404, 1020, 88,  90,  8, 10, 3},
			{ 99,   0,  297000, 4096, 2160, 1184,  968, 88,  90,  8, 10, 3},
			{100,   0,  297000, 4096, 2160,  304,   88, 88,  90,  8, 10, 3},
			{101,   0,  594000, 4096, 2160, 1184,  968, 88,  90,  8, 10, 3},
			{102,   0,  594000, 4096, 2160,  304,   88, 88,  90,  8, 10, 3},
			{108, 109,   90000, 1280,  720, 1220,  960, 40,  30,  5,  5, 3},
			{110,   0,   99000, 1680,  720, 1070,  810, 40,  30,  5,  5, 3},
			{111, 112,  148500, 1920, 1080,  830,  638, 44,  45,  4,  5, 3},
			{113,   0,  198000, 2560, 1080, 1190,  998, 44,  20,  4,  5, 3},
			{114, 116,  594000, 3840, 2160, 1660, 1276, 88,  90,  8, 10, 3},
			{115,   0,  594000, 4096, 2160, 1404, 1020, 88,  90,  8, 10, 3},
			{117, 119, 1188000, 3840, 2160, 1440, 1056, 88,  90,  8, 10, 3},
			{118, 120, 1188000, 3840, 2160,  560,  176, 88,  90,  8, 10, 3},
		};
		for (const auto &v : modes) {
			if (v.vic != code && v.alias != code) continue;
			add(v.khz, v.w, v.h, v.hb, v.hf, v.hs, v.vb, v.vf, v.vs, v.polarity);
			break;
		}
	}

	// CTA data blocks may also occur inside a DisplayID extension.
	void collection(const uint8_t *p, unsigned length, bool codes)
	{
		for (unsigned i = 0; i < length;) {
			const unsigned header = p[i++], n = header & 31U;
			if (n > length - i) return;
			const uint8_t *d = p + i;
			// Regular Video Data Block only. A Y420-only list does not
			// advertise those timings for this RGB output.
			if (codes && (header >> 5) == 2U) {
				for (unsigned j = 0; j < n; ++j) svd(d[j]);
			} else if (!codes && (header >> 5) == 7U && n >= 22U && d[0] == 0x22U &&
			           n == 22U + ((d[1] >> 4) & 7U)) {
				detailed(d + 2, true);
			}
			i += n;
		}
	}

	void extension(const uint8_t *p, bool codes)
	{
		if (!checksum(p, 128)) return;
		if (p[0] == 0x02) {
			const unsigned end = p[2];
			if (end < 4 || end > 127) return;
			if (!codes)
				for (unsigned i = end; i + 18U <= 127; i += 18) dtd(p + i);
			if (p[1] >= 3) collection(p + 4, end - 4, codes);
		} else if (p[0] == 0x70) {
			// DisplayID section checksum covers its header, payload and
			// checksum byte, excluding EDID tag 0x70 and byte 127.
			const unsigned end = 5U + p[2];
			if (end > 126U || !checksum(p + 1, end)) return;
			for (unsigned i = 5; i + 3U <= end;) {
				const unsigned tag = p[i], rev = p[i + 1], n = p[i + 2];
				i += 3;
				if (n > end - i) return;
				if (!codes && (tag == 0x03U || tag == 0x22U)) {
					const bool type7 = tag == 0x22U;
					const unsigned stride = type7 ? 20U + ((rev >> 4) & 7U) : 20U;
					if (!(n % stride))
						for (unsigned j = 0; j < n; j += stride) detailed(p + i + j, type7);
				} else if (tag == 0x81U) {
					collection(p + i, n, codes);
				}
				i += n;
			}
		}
	}
};
} // namespace dpEdid

static unsigned parseDpTimings(const uint8_t *edid, unsigned bytes, BaldurDpTiming *out, unsigned limit)
{
	static constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
	if (!edid || !out || !limit || bytes < 128 || edid[18] != 1U ||
	    !dpEdid::checksum(edid, 128)) return 0;
	for (unsigned i = 0; i < sizeof(header); ++i)
		if (edid[i] != header[i]) return 0;
	dpEdid::Modes modes = {out, limit, 0U};
	for (unsigned i = 54; i + 18U <= 126; i += 18) modes.dtd(edid + i);
	// The base preferred DTD stays first. Prioritize explicit detailed
	// timings (including high refresh) over long fallback lists of VICs.
	for (unsigned pass = 0; pass < 2 && modes.count < limit; ++pass) {
		for (unsigned block = 1; block < 4 && block <= edid[126] && block < bytes / 128U; ++block)
			modes.extension(edid + 128U * block, pass != 0U);
	}
	return modes.count;
}

// SST RGB transport planning for detailed timings beyond the calibrated
// profiles. See UniXNU-sheng, ShengDpCore.h sheng_dp_calc_tu and Linux
// msm/dp/dp_ctrl.c. Integer ratios only. No CVT or invented refresh rates.
namespace dpPlan {
static uint64_t ceilDiv(uint64_t a, uint64_t b) { return (a + b - 1U) / b; }

// Find the last continued-fraction convergent that fits both registers.
static bool fraction(unsigned p, unsigned q, unsigned &m, unsigned &n)
{
	uint64_t a = 0, b = 1, c = 1, d = 0;
	while (q) {
		const unsigned k = p / q;
		const uint64_t x = a + c*k, y = b + d*k;
		if (x > 65535U || y > 65535U) break;
		a = c; b = d; c = x; d = y;
		const unsigned r = p % q;
		p = q; q = r;
	}
	m = unsigned(c); n = unsigned(d);
	return m && n;
}

// Select an upper/lower pair whose average never falls below the input
// rate. Check the last partial group and reserve four pixels of FIFO time.
// Both error terms use integer cross-products, independent of FP state.
static bool transport(baldurVideo::Mode &v)
{
	const uint64_t p = v.t.pclk_khz, clock = 27000ULL * v.rate();
	const unsigned lanes = v.lanes(), bytes = v.t.width * 3U;
	const uint64_t num = p * 3U, den = clock * lanes;
	const unsigned blank = v.ht() - v.t.width;
	if (blank <= 4U || num >= den || bytes % lanes) return false;
	const uint64_t limit = (blank - 4U) * clock / p;
	uint64_t best = ~0ULL;
	for (unsigned size = 32U; size <= 64U; ++size) {
		const uint64_t want = num * size;
		const unsigned upper = unsigned(ceilDiv(want, den));
		if (upper <= 1U || upper >= size) continue;
		for (unsigned u = 1; u <= 15U; ++u) {
			// Largest count of lower-boundary TUs that still meets the
			// required average. A smaller count only increases the error.
			const uint64_t delta = upper*den - want;
			const unsigned lo = unsigned(u * delta / (den - delta));
			const unsigned l = lo > 15U ? 15U : lo;
			if (!l && u != 1U) continue;
			const unsigned group = u + l, valid = group * upper - l;
			const unsigned n = bytes * group / valid;
			if (n % lanes) continue;
			const unsigned per = n / lanes, tail = per % group;
			const unsigned sent = (per/group)*valid + tail*upper - (tail > u ? tail-u : 0U);
			const unsigned rem = bytes*group - n*valid;
			const uint64_t actual = uint64_t(sent*group*lanes + rem)*size;
			const uint64_t periods = uint64_t(per)*group*lanes*size + rem;
			if (!periods || actual*den < periods*want) continue;
			const uint64_t error = (actual*den - periods*want)*65536ULL / periods;
			if (error >= best) continue;
			const uint64_t average = valid*den - group*want;
			const uint64_t excess = ceilDiv(ceilDiv(bytes*group, valid)*average, group*den)
			                      + (l ? ceilDiv(u*lanes*delta, den) : 0U);
			const uint64_t delay = ceilDiv(ceilDiv(excess, 3U)*clock, p)
			                     + size - upper + unsigned(l != 0U) + ceilDiv(4U*clock, p);
			if (delay > 1023U || delay > limit || delay*p > v.t.width*clock) continue;
			best = error;
			v.boundary = (unsigned(delay) << 16) | upper;
			v.tuMinusOne = size - 1U;
			v.boundary2 = l ? 1U | ((upper-1U) << 1) | (u << 16) | (l << 20) : 0U;
		}
	}
	return best != ~0ULL;
}

static bool build(const BaldurDpTiming &t, baldurVideo::Mode &v, bool &wider)
{
	using namespace baldurVideo;
	if (t.width < 640U || t.width > 3840U || (t.width & 15U) || t.height < 480U ||
	    t.height > 2160U || t.refresh_hz < 24U || t.refresh_hz > 240U ||
	    t.pclk_khz < 25000U || t.pclk_khz >= 1080000U) return false;
	for (unsigned id : DesktopModes) if (modes[id].matches(t)) return false;
	v = {};
	v.t = t;
	v.planeWidth = v.imageWidth = t.width;
	v.bpp = 4;
	if (v.ht() > 8192U || v.vt() > 8192U || v.vt()-t.height < 18U) return false;

	// A link can fit the raw payload but have no valid transfer unit
	// (at least one stuffing symbol, lane grouping, FIFO delay). Try
	// higher RGB8 capacity only for that case, before touching the PHY.
	v.link = t.pclk_khz >= 720000U ? Mode::QuadHbr3 :
	         (t.width > 2560U || t.pclk_khz >= 360000U) ? Mode::QuadHbr2 : Mode::DualHbr2;
	wider = false;
	for (;;) {
		if (!fraction(t.pclk_khz, v.wide() ? 2700000U : 1350000U, v.m, v.n) ||
		    !fraction(t.pclk_khz, 27000U*v.rate(), v.mvid, v.nvid)) return false;
		const unsigned factor = 65535U / (v.mvid > v.nvid ? v.mvid : v.nvid);
		v.mvid *= factor;
		v.nvid *= factor;
		if (!v.valid(v.slotBytes())) return false;
		if (transport(v)) return true;
		if (v.link == Mode::QuadHbr3) return false;
		v.link = v.link == Mode::DualHbr2 ? Mode::QuadHbr2 : Mode::QuadHbr3;
		wider = true;
	}
}
} // namespace dpPlan
