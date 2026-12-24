/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_AUDIO_WCN_POWER_SHIM_H
#define BALDUR_AUDIO_WCN_POWER_SHIM_H

#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline int  wuji_wcn_vote_audio_pa_rails(uint32_t *mask_out) { return baldur_rpmh_vote_audio_rails(mask_out); }
static inline int  wuji_apps_smmu_lock(void)                        { return baldur_apps_smmu_lock(); }
static inline void wuji_apps_smmu_unlock(void)                      { baldur_apps_smmu_unlock(); }

#ifdef __cplusplus
}
#endif

#endif
