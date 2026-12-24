// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the DP worker touches hardware. The display workloop owns the source
// until it returns from offer(), and never waits on a DP lock, link or vblank.
// A scanout slot is reusable only once hardware has latched the other slot.
namespace dpMirror {
enum Phase : unsigned { Off, Free, Writing, Ready, Flipping };
constexpr unsigned W = 1920, H = 1080, imageW = 1724, side = (W - imageW) / 2;
constexpr unsigned srcW = 3040, srcH = 1904;
static_assert(imageW + side*2 == W && W*H*4 <= BALDUR_DPU_OVERLAY_SLOT_BYTES, "mirror slot");
struct Mirror {
	unsigned phase, slot, copies, worstUs;
	uint64_t totalUs;
	uintptr_t base;
	uint16_t col[imageW];
	bool stopping;
};
static Mirror m = {};

inline uint64_t nowUs()
{
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000U;
}

inline bool wants()
{
	return __atomic_load_n(&m.phase, __ATOMIC_ACQUIRE) == Free &&
	       !__atomic_load_n(&m.stopping, __ATOMIC_ACQUIRE);
}
inline bool claim(unsigned was, unsigned to)
{
	return __atomic_compare_exchange_n(&m.phase, &was, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
inline bool stopping() { return __atomic_load_n(&m.stopping, __ATOMIC_ACQUIRE); }

void start(uintptr_t base)
{
	m.base = base;
	m.slot = 1U; // DP starts on zero
	m.copies = m.worstUs = 0;
	m.totalUs = 0;
	for (unsigned i = 0; i < imageW; ++i)
		m.col[i] = (uint16_t)(((2U*i+1U) * srcW) / (2U * imageW));
	__atomic_store_n(&m.stopping, false, __ATOMIC_RELEASE);
	__atomic_store_n(&m.phase, Free, __ATOMIC_RELEASE);
}

void stop()
{
	__atomic_store_n(&m.stopping, true, __ATOMIC_RELEASE);
	// Retain the mapping until the synchronous copy has returned the slot.
	for (;;) {
		const unsigned p = __atomic_load_n(&m.phase, __ATOMIC_ACQUIRE);
		if (p == Off) return;
		if (p != Writing && claim(p, Off)) break;
		IOSleep(1);
	}
	m.base = 0;
	baldur_boot_log("BALDUR-DP: mirror copies=%u mean_us=%u max_us=%u\n",
	                m.copies, m.copies ? (unsigned)(m.totalUs / m.copies) : 0, m.worstUs);
}

// Copy the completed, unrotated BGRA surface into the inactive external
// slot. Fit to the nearest even width. No scaling of the internal desktop.
void offer(const void *src, uint64_t bytes, uint32_t stride, uint32_t w, uint32_t h)
{
	if (!src || w != srcW || h != srcH || stride < w*4U || (stride & 3U) ||
	    ((uintptr_t)src & 3U) || bytes < (uint64_t)(h-1U)*stride + w*4U ||
	    !claim(Free, Writing)) return;
	const uint64_t t = nowUs();
	volatile uint32_t *out = (volatile uint32_t *)(m.base + m.slot * BALDUR_DPU_OVERLAY_SLOT_BYTES);
	for (unsigned y = 0; y < H; ++y) {
		if (!(y & 31U) && stopping()) {
			__atomic_store_n(&m.phase, Free, __ATOMIC_RELEASE);
			return;
		}
		const unsigned sy = ((2U*y+1U) * srcH) / (2U*H);
		const auto *p = reinterpret_cast<const uint32_t *>((uintptr_t)src + (uint64_t)sy*stride);
		for (unsigned j = 0; j < side; ++j) *out++ = 0xff000000U;
		for (unsigned j = 0; j < imageW; ++j) *out++ = p[m.col[j]];
		for (unsigned j = 0; j < side; ++j) *out++ = 0xff000000U;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	const unsigned us = (unsigned)(nowUs() - t);
	if (us > m.worstUs) m.worstUs = us;
	m.totalUs += us;
	++m.copies;
	__atomic_store_n(&m.phase, Ready, __ATOMIC_RELEASE);
}
} // namespace dpMirror
