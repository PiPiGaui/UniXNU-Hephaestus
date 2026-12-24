/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* AuxProbe members. The diagnostic log entry leaves both overlay slots free.
 * Fill once before INTF0 starts. Never draw into an active scanout. */
	IOMemoryMap *dpFrames;

	void framesRelease()
	{
		if (!dpFrames) return;
		__asm__ volatile("dsb sy" ::: "memory");
		dpFrames->release();
		dpFrames = nullptr;
	}

	bool framesPrepare()
	{
		constexpr unsigned width = 1920, height = 1080, pitch = 7680;
		constexpr uint64_t first = BALDUR_DPU_OVERLAY_FIRST;
		constexpr unsigned slotBytes = BALDUR_DPU_OVERLAY_SLOT_BYTES;
		constexpr unsigned length = 2U * slotBytes;
		static_assert(pitch == width * sizeof(uint32_t) && pitch * height <= slotBytes,
		              "DP frame exceeds slot");
		static_assert(((first | slotBytes) & 0x3fffU) == 0 && (pitch & 63U) == 0,
		              "DP slot or stride misaligned");
		static_assert(first >= BALDUR_SPLASH_FB_PA + BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT &&
		              first + length <= BALDUR_SPLASH_FB_PA + BALDUR_SPLASH_FB_SIZE,
		              "DP slots overlap panel or exceed splash");

		unsigned overlay = 0;
		// The host lease spans the whole transaction in the shared test.
		// AUX-only mode never sets testPattern. Keep both overlay slots
		// exclusive to mode 1 regardless of the active USB connector.
		if (dpFrames || !st->testPattern || !current() ||
		    (st->shared && (hostRails != 0xfU || hbrRate != 0x14U || hbrLanes != 2U)) ||
		    !PE_parse_boot_argn("dpu-overlay", &overlay, sizeof(overlay)) || overlay != 1U) {
			baldur_boot_log("BALDUR-DP: frames refused gen=%u shared=%u rails=%x mode=%u\n",
			                generation, (unsigned)st->shared, hostRails, overlay);
			return false;
		}
		auto *mem = IOMemoryDescriptor::withPhysicalAddress(first, length, kIODirectionInOut);
		if (!mem) return false;
		dpFrames = mem->map(kIOMapAnywhere | kIOMapWriteCombineCache);
		mem->release();
		if (!dpFrames) return false;
		const uintptr_t va = dpFrames->getVirtualAddress();
		if (!va || (va & 0xfffU) || dpFrames->getLength() < length ||
		    dpFrames->getPhysicalAddress() != first) {
			framesRelease();
			return false;
		}

		/* 5x7 Y, 7 and 0, leftmost pixel in bit 4. Expand straight into
		 * the write-combined mapping with a single forward pass per slot. */
		static constexpr uint8_t glyphs[3][7] = {
			{17, 17, 10, 4, 4, 4, 4}, {31, 1, 2, 4, 8, 8, 8}, {14, 17, 17, 17, 17, 17, 14}
		};
		constexpr unsigned cell = 64, top = (height - 7 * cell) / 2;
		constexpr unsigned side = (width - 23 * cell) / 2;
		for (unsigned slot = 0; slot < 2; ++slot) {
			/* Little-endian BGRA8. A full-height stripe also identifies the
			 * active slot if red and blue happen to be swapped downstream. */
			const uint32_t bg = slot ? 0xff260d42U : 0xff061b3eU;
			const uint32_t fg = slot ? 0xffff912bU : 0xff24ebffU;
			for (unsigned y = 0; y < height; ++y) {
				if ((y & 31U) == 0U && !current()) {
					framesRelease();
					return false;
				}
				auto *out = reinterpret_cast<volatile uint32_t *>(va + slot * slotBytes + y * pitch);
				const auto span = [&](unsigned count, uint32_t color) {
					while (count--) *out++ = color;
				};
				span(cell, slot ? bg : fg);
				span(side - cell, bg);
				if (y >= top && y < top + 7 * cell) {
					const unsigned row = (y - top) / cell;
					for (unsigned i = 0; i < 4; ++i) {
						if (i) span(cell, bg);
						const unsigned bits = glyphs[i < 2 ? i : 2][row];
						for (unsigned mask = 16; mask; mask >>= 1)
							span(cell, (bits & mask) ? fg : bg);
					}
				} else span(23 * cell, bg);
				span(side - cell, bg);
				span(cell, slot ? fg : bg);
			}
		}
		__asm__ volatile("dsb sy" ::: "memory");
		if (current()) return true;
		framesRelease();
		return false;
	}
