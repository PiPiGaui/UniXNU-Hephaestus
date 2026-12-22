/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Minimal TLMM eGPIO + QUPv3 GCC DFS clock helper header for BaldurWireless.
 */
#ifndef WUJI_GOODIX_PROTO_H
#define WUJI_GOODIX_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WUJI_TLMM_EGPIO_PRESENT    (1U << 11)
#define WUJI_TLMM_EGPIO_ENABLE     (1U << 12)
#define WUJI_GCC_DFS_SLOTS         8U

uint32_t wuji_tlmm_build_gpio_cfg(uint32_t old_cfg, bool output, uint32_t pull, uint32_t drv_str);
uint32_t wuji_tlmm_build_func_cfg(uint32_t old_cfg, uint32_t func, uint32_t pull, uint32_t drv_str);
uint32_t wuji_gcc_rcg2_dfs_calc_hz(uint32_t perf_cfg, uint32_t perf_m, uint32_t perf_n);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_GOODIX_PROTO_H */
