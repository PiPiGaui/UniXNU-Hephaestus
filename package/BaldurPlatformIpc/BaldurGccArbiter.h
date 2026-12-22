/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Lock-free atomic CAS arbiters for shared GCC clock-branch vote registers:
 *   - GCC+0x52008 (VOTE_1): PCIe0 (bits 0..6), QUP1 common (18..21),
 *                           QUP1 SE4 I2C4 Audio (bit 26), QUP1 SE5 I2C5 FSA4480 (bit 27).
 *   - GCC+0x52010 (VOTE_2): QUP2 common (bits 0..3), QUP2 SE4 I2C12 AW99706 (bit 8).
 *   - GCC+0x52018 (VOTE_3): QUP3 common (8..11), QUP3 SE5 BT UART (bit 17),
 *                           QUP4 common + SE0 SPI19 Touch (22..26), PCIe0 PHY AUX (bit 31).
 */
#ifndef BALDUR_GCC_ARBITER_H
#define BALDUR_GCC_ARBITER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_GCC_VOTE_REG_52008          0x52008U
#define BALDUR_GCC_VOTE_REG_52010          0x52010U
#define BALDUR_GCC_VOTE_REG_52018          0x52018U
#define BALDUR_GCC_VOTE_REG_52020          0x52020U

/* GCC+0x52008 domain bitmasks */
#define BALDUR_GCC_52008_PCIE0_BITS        0x0000006FU
#define BALDUR_GCC_52008_PCIE0_PIPE_BIT    (1U << 4)
#define BALDUR_GCC_52008_PCIE0_ALL         0x0000007FU
#define BALDUR_GCC_52008_QUP1_CORE_2X_BIT  (1U << 18)
#define BALDUR_GCC_52008_QUP1_CORE_BIT     (1U << 19)
#define BALDUR_GCC_52008_QUP1_M_AXI_BIT    (1U << 20)
#define BALDUR_GCC_52008_QUP1_S_AHB_BIT    (1U << 21)
#define BALDUR_GCC_52008_QUP1_COMMON       0x003C0000U
#define BALDUR_GCC_52008_QUP1_SE4_BIT      (1U << 26) /* I2C4 AW882xx */
#define BALDUR_GCC_52008_QUP1_SE5_BIT      (1U << 27) /* I2C5 FSA4480 */
#define BALDUR_GCC_52008_AUDIO_ALL         (BALDUR_GCC_52008_QUP1_COMMON | BALDUR_GCC_52008_QUP1_SE4_BIT)
#define BALDUR_GCC_52008_USBC_MUX_ALL      (BALDUR_GCC_52008_QUP1_COMMON | BALDUR_GCC_52008_QUP1_SE5_BIT)

/* GCC+0x52010 domain bitmasks (verified against gcc-kaanapali.c) */
#define BALDUR_GCC_52010_QUP2_CORE_BIT     (1U << 0)  /* halt 0x232A0 */
#define BALDUR_GCC_52010_QUP2_S_AHB_BIT    (1U << 1)  /* halt 0x2329C */
#define BALDUR_GCC_52010_QUP2_M_AHB_BIT    (1U << 2)  /* halt 0x23298 */
#define BALDUR_GCC_52010_QUP2_CORE_2X_BIT  (1U << 3)  /* halt 0x232B4 */
#define BALDUR_GCC_52010_QUP2_COMMON       0x0000000FU
#define BALDUR_GCC_52010_QUP2_SE4_BIT      (1U << 8)  /* halt 0x1E4F4 (I2C12 AW99706) */
#define BALDUR_GCC_52010_BACKLIGHT_ALL     (BALDUR_GCC_52010_QUP2_COMMON | BALDUR_GCC_52010_QUP2_SE4_BIT)
#define BALDUR_GCC_52010_QUP1_SE7_BIT      (1U << 16)

/* GCC+0x52018 domain bitmasks */
#define BALDUR_GCC_52018_QUP3_COMMON       0x00000F00U /* bits 8..11 */
#define BALDUR_GCC_52018_QUP3_SIBLINGS     0x003DF000U
#define BALDUR_GCC_52018_QUP3_SE5_BIT      (1U << 17)  /* halt 0xA8630 (BT HSUART) */
#define BALDUR_GCC_52018_BT_ALL            (BALDUR_GCC_52018_QUP3_COMMON | BALDUR_GCC_52018_QUP3_SE5_BIT)
#define BALDUR_GCC_52018_QUP4_TOUCH_ALL    0x07C00000U /* bits 22..26 (SPI19 NT36536) */
#define BALDUR_GCC_52018_PCIE0_PHY_AUX_BIT (1U << 31)  /* halt 0x6B054 */

/* FOURCC owner tags */
#define BALDUR_GCC_OWNER_NONE              0x00000000U
#define BALDUR_GCC_OWNER_WIFI              0x57494649U /* "WIFI" */
#define BALDUR_GCC_OWNER_AUDI              0x41554449U /* "AUDI" */
#define BALDUR_GCC_OWNER_USBC              0x55534243U /* "USBC" */
#define BALDUR_GCC_OWNER_BLIT              0x424C4954U /* "BLIT" */
#define BALDUR_GCC_OWNER_BT                0x42545552U /* "BTUR" */
#define BALDUR_GCC_OWNER_TOUCH             0x54554348U /* "TUCH" */

extern volatile uint32_t baldur_gcc_52008_owner;
extern volatile uint32_t baldur_gcc_52010_owner;
extern volatile uint32_t baldur_gcc_52018_owner;

int baldur_gcc_52008_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                              uint32_t set_mask, uint32_t clear_mask,
                              uint32_t *before_out, uint32_t *after_out);
int baldur_gcc_52010_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                              uint32_t set_mask, uint32_t clear_mask,
                              uint32_t *before_out, uint32_t *after_out);
int baldur_gcc_52018_mmio_rmw(volatile uint32_t *reg_ptr, uint32_t owner_tag,
                              uint32_t set_mask, uint32_t clear_mask,
                              uint32_t *before_out, uint32_t *after_out);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_GCC_ARBITER_H */
