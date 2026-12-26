/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Dynamic Apps-SMMU Stage-1 4 KiB IOVA allocator & page-table manager for
 * Iris VPU 4.0 data buffers in [0x25C00000, 0x60000000).
 */
#include "BaldurIrisMmu.h"

#include <string.h>

static uint64_t iris_mmu_leaf(uint64_t pa)
{
	/* Normal WBWA (AttrIndx=1, MAIR=0xFF), AP=RW, Inner-SH (3), AF=1, nG=1, XN=1. */
	return (pa & 0xFFFFFFFFF000ULL) | 3ULL | (1ULL << 2) | (1ULL << 6) |
	       (3ULL << 8) | (1ULL << 10) | (1ULL << 11) | (3ULL << 53);
}

static uint32_t l3_slot_for_iova(uint32_t iova)
{
	return (iova - BALDUR_IRIS_DYN_IOVA_BASE) / BALDUR_IRIS_MMU_L3_SPAN;
}

static uint64_t *ensure_l2_for_iova(struct baldur_iris_mmu *mmu, uint32_t iova)
{
	const uint32_t l1_idx = iova >> 30;
	if (l1_idx == 0U) {
		return mmu->l2_0_va;
	}
	if (l1_idx != 1U) {
		return NULL;
	}
	if (!mmu->l2_1.va) {
		uint64_t *va = NULL;
		uint64_t pa = 0ULL;
		void *hdl = NULL;
		if (!mmu->ops.alloc_pt_page ||
		    !mmu->ops.alloc_pt_page(mmu->ops.ctx, &va, &pa, &hdl) ||
		    !va || !pa || (pa & 0xFFFULL) != 0ULL) {
			return NULL;
		}
		memset(va, 0, BALDUR_IRIS_MMU_PAGE_SIZE);
		if (mmu->ops.clean_cache) {
			mmu->ops.clean_cache(mmu->ops.ctx, va, BALDUR_IRIS_MMU_PAGE_SIZE);
		}
		mmu->l2_1.va = va;
		mmu->l2_1.pa = pa;
		mmu->l2_1.handle = hdl;
		mmu->l2_1.live_entries = 0U;
		mmu->l1_va[1] = (pa & 0xFFFFFFFFF000ULL) | 3ULL;
		if (mmu->ops.clean_cache) {
			mmu->ops.clean_cache(mmu->ops.ctx, &mmu->l1_va[1], sizeof(uint64_t));
		}
	}
	return mmu->l2_1.va;
}

static struct baldur_iris_mmu_pt_page *ensure_l3_for_iova(struct baldur_iris_mmu *mmu,
                                                          uint32_t iova)
{
	const uint32_t slot = l3_slot_for_iova(iova);
	if (slot >= BALDUR_IRIS_MMU_MAX_L3) return NULL;
	struct baldur_iris_mmu_pt_page *l3 = &mmu->l3[slot];
	if (l3->va) return l3;

	uint64_t *l2 = ensure_l2_for_iova(mmu, iova);
	if (!l2) return NULL;

	uint64_t *va = NULL;
	uint64_t pa = 0ULL;
	void *hdl = NULL;
	if (!mmu->ops.alloc_pt_page ||
	    !mmu->ops.alloc_pt_page(mmu->ops.ctx, &va, &pa, &hdl) ||
	    !va || !pa || (pa & 0xFFFULL) != 0ULL) {
		return NULL;
	}
	memset(va, 0, BALDUR_IRIS_MMU_PAGE_SIZE);
	if (mmu->ops.clean_cache) {
		mmu->ops.clean_cache(mmu->ops.ctx, va, BALDUR_IRIS_MMU_PAGE_SIZE);
	}
	l3->va = va;
	l3->pa = pa;
	l3->handle = hdl;
	l3->live_entries = 0U;

	const uint32_t l2_idx = (iova >> 21) & 0x1FFU;
	l2[l2_idx] = (pa & 0xFFFFFFFFF000ULL) | 3ULL;
	if (mmu->ops.clean_cache) {
		mmu->ops.clean_cache(mmu->ops.ctx, &l2[l2_idx], sizeof(uint64_t));
	}
	if ((iova >> 30) == 1U) {
		mmu->l2_1.live_entries++;
	}
	return l3;
}

static bool range_overlaps_any(const struct baldur_iris_mmu *mmu,
                               uint32_t start,
                               uint32_t total_with_guard)
{
	const uint32_t end = start + total_with_guard;
	if (end < start || start < BALDUR_IRIS_DYN_IOVA_BASE || end > BALDUR_IRIS_DYN_IOVA_END) {
		return true;
	}
	for (uint32_t i = 0U; i < BALDUR_IRIS_MMU_MAX_MAPS; ++i) {
		if (!mmu->maps[i].used) continue;
		const uint32_t a = mmu->maps[i].iova;
		const uint32_t b = a + mmu->maps[i].size + BALDUR_IRIS_MMU_PAGE_SIZE;
		if (start < b && a < end) return true;
	}
	return false;
}

static uint32_t find_free_iova(const struct baldur_iris_mmu *mmu, uint32_t size)
{
	/* Reserve 1 guard page after every mapping so overrun hits an unmapped PTE. */
	const uint32_t need = size + BALDUR_IRIS_MMU_PAGE_SIZE;
	if (need < size || need > BALDUR_IRIS_DYN_IOVA_END - BALDUR_IRIS_DYN_IOVA_BASE) {
		return 0U;
	}
	/* Candidate starts: base + after every active mapping (first-fit). */
	uint32_t best = 0U;
	if (!range_overlaps_any(mmu, BALDUR_IRIS_DYN_IOVA_BASE, need)) {
		best = BALDUR_IRIS_DYN_IOVA_BASE;
	}
	for (uint32_t i = 0U; i < BALDUR_IRIS_MMU_MAX_MAPS; ++i) {
		if (!mmu->maps[i].used) continue;
		const uint32_t cand = mmu->maps[i].iova + mmu->maps[i].size + BALDUR_IRIS_MMU_PAGE_SIZE;
		if (cand < BALDUR_IRIS_DYN_IOVA_BASE || cand > BALDUR_IRIS_DYN_IOVA_END - need) continue;
		if ((best == 0U || cand < best) && !range_overlaps_any(mmu, cand, need)) {
			best = cand;
		}
	}
	return best;
}

bool baldur_iris_mmu_init(struct baldur_iris_mmu *mmu,
                          const struct baldur_iris_mmu_ops *ops,
                          uint64_t *l1_va,
                          uint64_t *l2_0_va)
{
	if (!mmu || !ops || !ops->alloc_pt_page || !ops->free_pt_page || !l1_va || !l2_0_va) {
		return false;
	}
	memset(mmu, 0, sizeof(*mmu));
	mmu->ops = *ops;
	mmu->l1_va = l1_va;
	mmu->l2_0_va = l2_0_va;
	return true;
}

uint32_t baldur_iris_mmu_map_pages(struct baldur_iris_mmu *mmu,
                                   const uint64_t *phys_pages,
                                   uint32_t page_count)
{
	if (!mmu || !phys_pages || page_count == 0U) return 0U;
	if (page_count > (BALDUR_IRIS_DYN_IOVA_END - BALDUR_IRIS_DYN_IOVA_BASE) / BALDUR_IRIS_MMU_PAGE_SIZE - 1U) {
		return 0U;
	}
	for (uint32_t p = 0U; p < page_count; ++p) {
		if (phys_pages[p] == 0ULL || (phys_pages[p] & 0xFFFULL) != 0ULL) return 0U;
	}

	uint32_t map_slot = BALDUR_IRIS_MMU_MAX_MAPS;
	for (uint32_t i = 0U; i < BALDUR_IRIS_MMU_MAX_MAPS; ++i) {
		if (!mmu->maps[i].used) {
			map_slot = i;
			break;
		}
	}
	if (map_slot >= BALDUR_IRIS_MMU_MAX_MAPS) return 0U;

	const uint32_t size = page_count * BALDUR_IRIS_MMU_PAGE_SIZE;
	const uint32_t base = find_free_iova(mmu, size);
	if (base == 0U) return 0U;

	uint32_t mapped = 0U;
	for (; mapped < page_count; ++mapped) {
		const uint32_t va = base + mapped * BALDUR_IRIS_MMU_PAGE_SIZE;
		struct baldur_iris_mmu_pt_page *l3 = ensure_l3_for_iova(mmu, va);
		if (!l3) break;
		const uint32_t idx = (va >> 12) & 0x1FFU;
		l3->va[idx] = iris_mmu_leaf(phys_pages[mapped]);
		l3->live_entries++;
	}

	if (mapped != page_count) {
		/* Partial allocation failure: roll back written entries, clean cleared L3 PTEs, and sync TLB. */
		for (uint32_t k = 0U; k < mapped; ++k) {
			const uint32_t va = base + k * BALDUR_IRIS_MMU_PAGE_SIZE;
			const uint32_t slot = l3_slot_for_iova(va);
			struct baldur_iris_mmu_pt_page *l3 = &mmu->l3[slot];
			if (l3->va) {
				l3->va[(va >> 12) & 0x1FFU] = 0ULL;
				if (l3->live_entries > 0U) l3->live_entries--;
			}
		}
		if (mapped > 0U && mmu->ops.clean_cache) {
			const uint32_t first_slot = l3_slot_for_iova(base);
			const uint32_t last_slot = l3_slot_for_iova(base + (mapped - 1U) * BALDUR_IRIS_MMU_PAGE_SIZE);
			for (uint32_t s = first_slot; s <= last_slot && s < BALDUR_IRIS_MMU_MAX_L3; ++s) {
				if (mmu->l3[s].va) {
					mmu->ops.clean_cache(mmu->ops.ctx, mmu->l3[s].va, BALDUR_IRIS_MMU_PAGE_SIZE);
				}
			}
		}
		if (mmu->ops.tlb_sync) (void)mmu->ops.tlb_sync(mmu->ops.ctx);
		return 0U;
	}

	/* Clean touched L3 pages and flush ASID TLB once for the whole mapping. */
	if (mmu->ops.clean_cache) {
		const uint32_t first_slot = l3_slot_for_iova(base);
		const uint32_t last_slot = l3_slot_for_iova(base + size - BALDUR_IRIS_MMU_PAGE_SIZE);
		for (uint32_t s = first_slot; s <= last_slot && s < BALDUR_IRIS_MMU_MAX_L3; ++s) {
			if (mmu->l3[s].va) {
				mmu->ops.clean_cache(mmu->ops.ctx, mmu->l3[s].va, BALDUR_IRIS_MMU_PAGE_SIZE);
			}
		}
	}
	if (mmu->ops.tlb_sync && !mmu->ops.tlb_sync(mmu->ops.ctx)) {
		/* Keep tables consistent if TLB sync failed. */
		mmu->maps[map_slot].used = true;
		mmu->maps[map_slot].iova = base;
		mmu->maps[map_slot].size = size;
		mmu->active_maps++;
		mmu->active_pages += page_count;
		(void)baldur_iris_mmu_unmap(mmu, base);
		return 0U;
	}

	mmu->maps[map_slot].used = true;
	mmu->maps[map_slot].iova = base;
	mmu->maps[map_slot].size = size;
	mmu->active_maps++;
	mmu->active_pages += page_count;
	return base;
}

bool baldur_iris_mmu_unmap(struct baldur_iris_mmu *mmu, uint32_t iova)
{
	if (!mmu || iova < BALDUR_IRIS_DYN_IOVA_BASE || (iova & 0xFFFU) != 0U) return false;
	uint32_t map_slot = BALDUR_IRIS_MMU_MAX_MAPS;
	for (uint32_t i = 0U; i < BALDUR_IRIS_MMU_MAX_MAPS; ++i) {
		if (mmu->maps[i].used && mmu->maps[i].iova == iova) {
			map_slot = i;
			break;
		}
	}
	if (map_slot >= BALDUR_IRIS_MMU_MAX_MAPS) return false;

	const uint32_t size = mmu->maps[map_slot].size;
	const uint32_t pages = size / BALDUR_IRIS_MMU_PAGE_SIZE;
	const uint32_t first_slot = l3_slot_for_iova(iova);
	const uint32_t last_slot = l3_slot_for_iova(iova + size - BALDUR_IRIS_MMU_PAGE_SIZE);

	for (uint32_t p = 0U; p < pages; ++p) {
		const uint32_t va = iova + p * BALDUR_IRIS_MMU_PAGE_SIZE;
		const uint32_t s = l3_slot_for_iova(va);
		struct baldur_iris_mmu_pt_page *l3 = &mmu->l3[s];
		if (l3->va) {
			const uint32_t idx = (va >> 12) & 0x1FFU;
			if (l3->va[idx] != 0ULL) {
				l3->va[idx] = 0ULL;
				if (l3->live_entries > 0U) l3->live_entries--;
			}
		}
	}

	/* Clean zeroed PTEs and sync TLB BEFORE freeing any now-empty L3 table. */
	if (mmu->ops.clean_cache) {
		for (uint32_t s = first_slot; s <= last_slot && s < BALDUR_IRIS_MMU_MAX_L3; ++s) {
			if (mmu->l3[s].va) {
				mmu->ops.clean_cache(mmu->ops.ctx, mmu->l3[s].va, BALDUR_IRIS_MMU_PAGE_SIZE);
			}
		}
	}
	if (mmu->ops.tlb_sync && !mmu->ops.tlb_sync(mmu->ops.ctx)) {
		/* Quarantine mapping & L3 tables if SMMU TLB invalidation failed. */
		return false;
	}

	/* Reclaim any L3 tables that now have zero live entries. */
	bool freed_any_l3 = false;
	for (uint32_t s = first_slot; s <= last_slot && s < BALDUR_IRIS_MMU_MAX_L3; ++s) {
		struct baldur_iris_mmu_pt_page *l3 = &mmu->l3[s];
		if (l3->va && l3->live_entries == 0U) {
			const uint32_t span_va = BALDUR_IRIS_DYN_IOVA_BASE + s * BALDUR_IRIS_MMU_L3_SPAN;
			uint64_t *l2 = ((span_va >> 30) == 0U) ? mmu->l2_0_va : mmu->l2_1.va;
			if (l2) {
				const uint32_t l2_idx = (span_va >> 21) & 0x1FFU;
				l2[l2_idx] = 0ULL;
				if (mmu->ops.clean_cache) {
					mmu->ops.clean_cache(mmu->ops.ctx, &l2[l2_idx], sizeof(uint64_t));
				}
			}
			if ((span_va >> 30) == 1U && mmu->l2_1.live_entries > 0U) {
				mmu->l2_1.live_entries--;
			}
			freed_any_l3 = true;
		}
	}
	bool l2_sync_ok = true;
	if (freed_any_l3 && mmu->ops.tlb_sync) {
		l2_sync_ok = mmu->ops.tlb_sync(mmu->ops.ctx);
	}
	if (l2_sync_ok) {
		for (uint32_t s = first_slot; s <= last_slot && s < BALDUR_IRIS_MMU_MAX_L3; ++s) {
			struct baldur_iris_mmu_pt_page *l3 = &mmu->l3[s];
			if (l3->va && l3->live_entries == 0U) {
				mmu->ops.free_pt_page(mmu->ops.ctx, l3->handle);
				memset(l3, 0, sizeof(*l3));
			}
		}
	} else {
		return false;
	}

	mmu->maps[map_slot].used = false;
	mmu->maps[map_slot].iova = 0U;
	mmu->maps[map_slot].size = 0U;
	if (mmu->active_maps > 0U) mmu->active_maps--;
	if (mmu->active_pages >= pages) mmu->active_pages -= pages;
	return true;
}

void baldur_iris_mmu_teardown(struct baldur_iris_mmu *mmu)
{
	if (!mmu) return;
	for (uint32_t i = 0U; i < BALDUR_IRIS_MMU_MAX_MAPS; ++i) {
		if (mmu->maps[i].used) {
			(void)baldur_iris_mmu_unmap(mmu, mmu->maps[i].iova);
		}
	}
	if (mmu->l2_1.va) {
		mmu->l1_va[1] = 0ULL;
		if (mmu->ops.clean_cache) {
			mmu->ops.clean_cache(mmu->ops.ctx, &mmu->l1_va[1], sizeof(uint64_t));
		}
		if (mmu->ops.tlb_sync) {
			(void)mmu->ops.tlb_sync(mmu->ops.ctx);
		}
		mmu->ops.free_pt_page(mmu->ops.ctx, mmu->l2_1.handle);
		memset(&mmu->l2_1, 0, sizeof(mmu->l2_1));
	}
}
