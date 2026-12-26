/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Internal bridge between BaldurIrisPhase0 (SM8850P Iris VPU 4.0 hardware,
 * clocks, PAS firmware, SMMU, GIC IRQ 206) and BaldurIrisMedia (stateful
 * multi-frame VideoToolbox hardware decode sessions).
 */
#ifndef BALDUR_IRIS_DEVICE_H
#define BALDUR_IRIS_DEVICE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "BaldurIrisHfiGen2.h"
#include "BaldurIrisSession.h"

#include <IOKit/IOLocks.h>

class IOMemoryDescriptor;

bool     baldur_iris_dev_ready(void);
IOLock  *baldur_iris_dev_lock(void);
struct baldur_iris_hfi_state *baldur_iris_dev_hfi(void);
bool     baldur_iris_dev_alloc_buf(uint32_t bytes, struct baldur_iris_buf_mem *out);
void     baldur_iris_dev_free_buf(struct baldur_iris_buf_mem *buf);
uint32_t baldur_iris_dev_map_desc(IOMemoryDescriptor *mem, uint32_t bytes, uint32_t *out_page_off);
bool     baldur_iris_dev_unmap_iova(uint32_t iova);
void     baldur_iris_dev_sync_kva(const void *va, size_t bytes, bool invalidate);
void     baldur_iris_dev_sync_desc(IOMemoryDescriptor *mem, uint32_t bytes);
void     baldur_iris_dev_kick(void);
bool     baldur_iris_dev_wait_irq(uint32_t timeout_ms);
void     baldur_iris_dev_drain_queues(void);
uint32_t baldur_iris_dev_next_session_id(void);
void     baldur_iris_dev_media_busy(int delta);
bool     baldur_iris_dev_has_active_media(void);

#endif /* BALDUR_IRIS_DEVICE_H */
