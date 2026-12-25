/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Dynamic Apps-SMMU Stage-1 4 KiB IOVA allocator & page-table manager for
 * Iris VPU 4.0 data buffers in [0x25C00000, 0x60000000).
 *
 * Strictly disjoint from the UC/SFR boot window [0x25800000, 0x25B02000).
 * Separates allocations by 4 KiB guard holes and invalidates TLB exclusively
 * via CB_TLBIASID + TLBSYNC (never CB_TLBIALL).
 * Pure freestanding C11; host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_MMU_H
#define BALDUR_IRIS_MMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_IRIS_DYN_IOVA_BASE  0x25C00000U /* 4 MiB above UC start (0x25800000) */
#define BALDUR_IRIS_DYN_IOVA_END   0x60000000U /* ~932 MiB dynamic non-secure IOVA */
#define BALDUR_IRIS_MMU_PAGE_SIZE  4096U
#define BALDUR_IRIS_MMU_L3_SPAN    (512U * 4096U) /* 2 MiB per L3 page */
#define BALDUR_IRIS_MMU_MAX_MAPS   64U
#define BALDUR_IRIS_MMU_MAX_L3     466U /* covers [0x25C00000, 0x60000000) */

struct baldur_iris_mmu_pt_page {
	uint64_t *va;
	uint64_t  pa;
	void     *handle;
	uint32_t  live_entries;
};

struct baldur_iris_mmu_map {
	bool     used;
	uint32_t iova;
	uint32_t size; /* 4 KiB aligned mapped size (excluding guard page) */
};

struct baldur_iris_mmu_ops {
	void *ctx;
	bool (*alloc_pt_page)(void *ctx, uint64_t **va_out, uint64_t *pa_out, void **handle_out);
	void (*free_pt_page)(void *ctx, void *handle);
	void (*clean_cache)(void *ctx, const void *va, size_t bytes);
	bool (*tlb_sync)(void *ctx);
};

struct baldur_iris_mmu {
	struct baldur_iris_mmu_ops     ops;
	uint64_t                      *l1_va;
	uint64_t                      *l2_0_va; /* covers [0x00000000, 0x40000000) */
	struct baldur_iris_mmu_pt_page l2_1;     /* allocated on demand for [0x40000000, 0x60000000) */
	struct baldur_iris_mmu_pt_page l3[BALDUR_IRIS_MMU_MAX_L3];
	struct baldur_iris_mmu_map     maps[BALDUR_IRIS_MMU_MAX_MAPS];
	uint32_t                       active_maps;
	uint32_t                       active_pages;
};

bool baldur_iris_mmu_init(struct baldur_iris_mmu *mmu,
                          const struct baldur_iris_mmu_ops *ops,
                          uint64_t *l1_va,
                          uint64_t *l2_0_va);

/* Map `page_count` 4 KiB physical frames into [0x25C00000, 0x60000000).
 * Returns 0 on failure or the 4 KiB-aligned IOVA on success. */
uint32_t baldur_iris_mmu_map_pages(struct baldur_iris_mmu *mmu,
                                   const uint64_t *phys_pages,
                                   uint32_t page_count);

/* Unmap a prior allocation, zero its L3 PTEs, flush via CB_TLBIASID+TLBSYNC,
 * and release empty L3 tables. */
bool baldur_iris_mmu_unmap(struct baldur_iris_mmu *mmu, uint32_t iova);

/* Unmap all dynamic allocations and free all dynamically allocated L3/L2_1 pages. */
void baldur_iris_mmu_teardown(struct baldur_iris_mmu *mmu);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_MMU_H */
