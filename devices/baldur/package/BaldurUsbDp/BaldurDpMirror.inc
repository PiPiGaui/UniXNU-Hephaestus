// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the DP worker touches hardware. The display workloop owns the source
// until it returns from offer(), and never waits on a DP lock, link or vblank.
// A scanout slot is reusable only once hardware has latched the other slot.
namespace dpMirror {
enum Phase : unsigned { Off, Free, Writing, Ready, Flipping, Gpu, Draining, Abandoned };
constexpr unsigned srcW = 3040, srcH = 1904;
constexpr unsigned maxImage = 2300;
static_assert(baldurVideo::modes[baldurVideo::QHD].imageWidth == maxImage, "mirror column table");

// Little-endian DRM_FORMAT_RGB888. Four pixels per three aligned WC writes.
// The alpha byte in the completed desktop may be undefined.
inline void pack(volatile uint32_t *out, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	out[0] = (a & 0xffffffU) | (b << 24);
	out[1] = ((b >> 8) & 0xffffU) | (c << 16);
	out[2] = ((c >> 16) & 255U) | (d << 8);
}

struct Mirror {
	unsigned phase, slot, copies, worstUs;
	uint64_t totalUs;
	uintptr_t base;
	uint16_t col[maxImage];
	unsigned mode;
	uint64_t readyUs;
	bool stopping, gpu;
	uint64_t gpuSeq;
	unsigned gpuCopies;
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
	       !__atomic_load_n(&m.stopping, __ATOMIC_ACQUIRE) && !__atomic_load_n(&m.gpu, __ATOMIC_ACQUIRE);
}
inline bool claim(unsigned was, unsigned to)
{
	return __atomic_compare_exchange_n(&m.phase, &was, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
inline bool stopping() { return __atomic_load_n(&m.stopping, __ATOMIC_ACQUIRE); }

// Register before rechecking Ready. A completion racing with assert_wait
// either wakes this worker or is visible to the acquire load. Keep a short
// timeout for HPD, idle sink polling and cancellation without a new frame.
void waitReady()
{
	if (assert_wait_timeout(reinterpret_cast<event_t>(&m.phase), THREAD_UNINT,
	                        1U, NSEC_PER_MSEC) != THREAD_WAITING) return;
	if (__atomic_load_n(&m.phase, __ATOMIC_ACQUIRE) == Ready || stopping())
		clear_wait(current_thread(), THREAD_AWAKENED);
	else
		thread_block(THREAD_CONTINUE_NULL);
}

void start(uintptr_t base, unsigned mode)
{
	m.mode = mode;
	const unsigned imageW = baldurVideo::modes[mode].imageWidth;
	m.base = base;
	m.slot = 1U; // DP starts on zero
	m.copies = m.worstUs = 0;
	m.totalUs = 0;
	__atomic_store_n(&m.gpuCopies, 0U, __ATOMIC_RELAXED);
	__atomic_store_n(&m.gpu, false, __ATOMIC_RELEASE);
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
		// A Metal command can outlive unplug. Its independent descriptor
		// stays pinned. Do not let another probe paint either slot until
		// completion, even when the controller has already been restored.
		if (p == Abandoned || (p == Gpu && claim(Gpu, Draining))) break;
		if (p != Gpu && p != Writing && claim(p, Off)) break;
		IOSleep(1);
	}
	m.base = 0;
	baldur_boot_log("BALDUR-DP: mirror copies=%u mean_us=%u max_us=%u gpu=%u phase=%u\n",
	                m.copies, m.copies ? (unsigned)(m.totalUs / m.copies) : 0, m.worstUs,
	                __atomic_load_n(&m.gpuCopies, __ATOMIC_RELAXED), __atomic_load_n(&m.phase, __ATOMIC_ACQUIRE));
}

// These two callbacks are serialized by the presenter's swap gate. The
// worker and the synchronous CPU fallback arbitrate via the same phase.
unsigned acquireGpu(uint64_t sequence, uint32_t *slot)
{
	if (!sequence || stopping() || !claim(Free, Gpu)) return 0;
	m.gpuSeq = sequence;
	*slot = m.slot;
	__atomic_store_n(&m.gpu, true, __ATOMIC_RELEASE);
	return m.mode == baldurVideo::QHD ? 2U : 1U;
}

void finishGpu(uint64_t sequence, int result)
{
	const unsigned p = __atomic_load_n(&m.phase, __ATOMIC_ACQUIRE);
	if ((p != Gpu && p != Draining) || m.gpuSeq != sequence) {
		if (result < 0) __atomic_store_n(&m.gpu, false, __ATOMIC_RELEASE);
		return;
	}
	if (result < 0) {
		// Client death supplies no GPU completion fence. Keep both
		// reserved slots out of circulation for the rest of this boot.
		__atomic_store_n(&m.stopping, true, __ATOMIC_RELEASE);
		__atomic_store_n(&m.phase, Abandoned, __ATOMIC_RELEASE);
		baldur_boot_log("BALDUR-DP: mirror GPU client lost before completion\n");
		return;
	}
	if (result) {
		__asm__ volatile("dsb sy" ::: "memory");
		m.readyUs = nowUs();
		__atomic_add_fetch(&m.gpuCopies, 1U, __ATOMIC_RELAXED);
	} else {
		__atomic_store_n(&m.gpu, false, __ATOMIC_RELEASE);
	}
	if (!claim(Gpu, result ? Ready : Free)) (void)claim(Draining, Off);
	else if (result) thread_wakeup(reinterpret_cast<event_t>(&m.phase));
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
	const auto &v = baldurVideo::modes[m.mode];
	const unsigned H = v.t.height, imageW = v.imageWidth, side = (v.planeWidth - imageW) / 2;
	for (unsigned y = 0; y < H; ++y) {
		if (!(y & 31U) && stopping()) {
			__atomic_store_n(&m.phase, Free, __ATOMIC_RELEASE);
			return;
		}
		const unsigned sy = ((2U*y+1U) * srcH) / (2U*H);
		const auto *p = reinterpret_cast<const uint32_t *>((uintptr_t)src + (uint64_t)sy*stride);
		if (v.bpp == 3U) {
			// Two black columns at each edge of the 2304-wide surface.
			pack(out, 0, 0, p[m.col[0]], p[m.col[1]]);
			out += 3;
			for (unsigned j = 2; j < imageW - 2; j += 4, out += 3)
				pack(out, p[m.col[j]], p[m.col[j+1]], p[m.col[j+2]], p[m.col[j+3]]);
			pack(out, p[m.col[imageW-2]], p[m.col[imageW-1]], 0, 0);
			out += 3;
		} else {
			for (unsigned j = 0; j < side; ++j) *out++ = 0xff000000U;
			for (unsigned j = 0; j < imageW; ++j) *out++ = p[m.col[j]];
			for (unsigned j = 0; j < side; ++j) *out++ = 0xff000000U;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	m.readyUs = nowUs();
	const unsigned us = (unsigned)(m.readyUs - t);
	if (us > m.worstUs) m.worstUs = us;
	m.totalUs += us;
	++m.copies;
	__atomic_store_n(&m.phase, Ready, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(&m.phase));
}
} // namespace dpMirror
