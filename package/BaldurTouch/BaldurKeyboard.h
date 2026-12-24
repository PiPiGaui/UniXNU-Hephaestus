// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef BALDUR_KEYBOARD_H
#define BALDUR_KEYBOARD_H

#include <stdint.h>

#define BALDUR_KB_TOP             2064u
#define BALDUR_KB_LANDSCAPE_TOP   1264u
#define BALDUR_KB_SHIFT              1u
#define BALDUR_KB_SYMBOLS            2u
#define BALDUR_KB_COMMAND            4u
#define BALDUR_KB_TOUCH_READY        8u
#define BALDUR_KB_MOUSE_READY       16u
#define BALDUR_KB_KEYS_READY        32u
#define BALDUR_KB_SHARED            64u
#define BALDUR_KB_SEND_FAILED      128u
#define BALDUR_KB_CONTACT          256u
#define BALDUR_KB_LANDSCAPE        512u
#define BALDUR_KB_FLIPPED         1024u  /* Add to LANDSCAPE for tb-land=3. */

#define BALDUR_KB_BLANK           0x100u
#define BALDUR_KB_CLOSE           0x101u
#define BALDUR_KB_TOGGLE_SYMBOLS  0x102u
#define BALDUR_KB_TOGGLE_SHIFT    0x103u
#define BALDUR_KB_TOGGLE_COMMAND  0x104u
#define BALDUR_KB_NEEDS_SHIFT     0x200u

#ifdef __cplusplus
extern "C" {
#endif

/* Physical BGRX, 1904 x 3040, byte stride in both orientations. Pass the
 * complete hit value as pressed, or 0. LANDSCAPE belongs only in flags. */
void baldur_keyboard_draw(volatile void *dst, uint32_t stride, uint32_t flags, uint32_t pressed);

/* Logical pixels (3040 x 1904 in landscape, otherwise 1904 x 3040).
 * Returns 0 outside, a control above, or a US keyboard usage
 * (page 7) with BALDUR_KB_NEEDS_SHIFT set for shifted printable characters. */
uint32_t baldur_keyboard_hit(uint32_t x, uint32_t y, uint32_t flags);

#ifdef __cplusplus
}
#endif
#endif
