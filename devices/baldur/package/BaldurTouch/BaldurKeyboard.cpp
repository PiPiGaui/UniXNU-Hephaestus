// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB323FU keyboard overlay. No input history or framebuffer reads.
#include "BaldurKeyboard.h"
#include <stddef.h>
extern "C" void baldur_wifi_keyboard_status(char *label, size_t size) __attribute__((weak_import));

namespace {
constexpr unsigned kWidth = 1904, kHeight = 3040;
constexpr unsigned kPitch = 180, kRows = 5, kCols = 10;
constexpr unsigned kFirstY = BALDUR_KB_TOP + 38;
constexpr unsigned kUnit = 46; // Quarter key. Ten normal keys span 1840 pixels.
constexpr unsigned kWidePitch = 116, kWideUnit = 70;
constexpr unsigned kWideFirstY = BALDUR_KB_LANDSCAPE_TOP + 46;
constexpr unsigned kShift = BALDUR_KB_NEEDS_SHIFT;
static_assert(kFirstY + kRows * kPitch <= kHeight, "keyboard exceeds display");
static_assert(kWideFirstY + kRows * kWidePitch <= kWidth && 40 * kWideUnit <= kHeight,
              "landscape keyboard exceeds display");
const uint8_t kArc[] = {18, 15, 13, 12, 10, 9, 8, 7, 6, 5, 4, 4, 3, 3, 2, 2, 1, 1, 1};

// Each cell contains a usage from HID page 7 or one of the overlay controls.
// The last two rows have wider end keys. Both pages share the bottom row.
const uint16_t kLetters[][kCols] = {
    {0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27}, // 1234567890
    {0x14, 0x1a, 0x08, 0x15, 0x17, 0x1c, 0x18, 0x0c, 0x12, 0x13}, // qwertyuiop
    {0x04, 0x16, 0x07, 0x09, 0x0a, 0x0b, 0x0d, 0x0e, 0x0f},       // asdfghjkl
    {BALDUR_KB_TOGGLE_SHIFT, 0x1d, 0x1b, 0x06, 0x19, 0x05, 0x11, 0x10, 0x2a}
};
const uint16_t kSymbols[][kCols] = {
    {0x21e, 0x21f, 0x220, 0x221, 0x222, 0x223, 0x224, 0x225, 0x226, 0x227}, // !@#$%^&*()
    {0x35, 0x235, 0x2d, 0x22d, 0x2e, 0x22e, 0x2f, 0x30, 0x22f, 0x230},      // grave ~ - _ = + [ ] { }
    {0x31, 0x231, 0x33, 0x233, 0x34, 0x234, 0x236, 0x237, 0x238},           // \ | ; : ' " < > ?
    {BALDUR_KB_TOGGLE_SHIFT, 0x36, 0x37, 0x38, 0x50, 0x52, 0x51, 0x4f, 0x2a}
};
const uint16_t kBottom[kCols] = {
    BALDUR_KB_TOGGLE_SYMBOLS, BALDUR_KB_TOGGLE_COMMAND, 0x29, 0x2b, 0x2c, 0x28, BALDUR_KB_CLOSE
};
const uint8_t kBottomUnits[kCols] = {5, 5, 4, 4, 10, 7, 5};

struct Key {
    uint16_t x, width, code;
};

unsigned layout(unsigned row, unsigned flags, Key *keys)
{
    const bool symbols = (flags & BALDUR_KB_SYMBOLS) != 0;
    const bool wide = (flags & BALDUR_KB_LANDSCAPE) != 0;
    const unsigned unit = wide ? kWideUnit : kUnit;
    const uint16_t *codes = row == 4 ? kBottom : (symbols ? kSymbols[row] : kLetters[row]);
    unsigned x = ((wide ? kHeight : kWidth) - (row == 2 ? 36u : 40u) * unit) / 2;
    unsigned n = 0;
    for (; n < kCols && codes[n]; ++n) {
        unsigned code = codes[n];
        if (!symbols && (flags & BALDUR_KB_SHIFT) && code >= 4 && code <= 0x27)
            code |= kShift;
        unsigned units = row == 4 ? kBottomUnits[n] : (row == 3 && (n == 0 || n == 8) ? 6u : 4u);
        keys[n] = {uint16_t(x), uint16_t(units * unit), uint16_t(code)};
        x += units * unit;
    }
    return n;
}

// Small, self-contained 5x7 face. Each row is a five-bit mask, MSB at left.
// The first four entries are cursor arrows. Printable ASCII starts at space.
constexpr unsigned kGlyphBase = 28;
const uint8_t kGlyphs[][7] = {
    {0,4,2,31,2,4,0}, {0,4,8,31,8,4,0}, {4,4,4,4,21,14,4}, {4,14,21,4,4,4,4},
    {0,0,0,0,0,0,0}, {4,4,4,4,4,0,4}, {10,10,10,0,0,0,0}, {10,10,31,10,31,10,10},
    {4,15,20,14,5,30,4}, {24,25,2,4,8,19,3}, {12,18,20,8,21,18,13}, {4,4,4,0,0,0,0},
    {2,4,8,8,8,4,2}, {8,4,2,2,2,4,8}, {0,21,14,31,14,21,0}, {0,4,4,31,4,4,0},
    {0,0,0,0,0,4,8}, {0,0,0,31,0,0,0}, {0,0,0,0,0,6,6}, {0,1,2,4,8,16,0},
    // 0..9 and punctuation
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31}, {30,1,1,14,1,1,30},
    {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30}, {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8},
    {14,17,17,14,17,17,14}, {14,17,17,15,1,1,14}, {0,6,6,0,6,6,0}, {0,6,6,0,6,4,8},
    {2,4,8,16,8,4,2}, {0,0,31,0,31,0,0}, {8,4,2,1,2,4,8}, {14,17,1,2,4,0,4},
    // @..Z
    {14,17,23,21,23,16,14}, {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {15,16,16,16,16,16,15},
    {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16}, {15,16,16,23,17,17,15},
    {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14}, {7,2,2,2,2,18,12}, {17,18,20,24,20,18,17},
    {16,16,16,16,16,16,31}, {17,27,21,21,17,17,17}, {17,25,25,21,19,19,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17}, {15,16,16,14,1,1,30},
    {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14}, {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10},
    {17,17,10,4,10,17,17}, {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
    // [..grave
    {14,8,8,8,8,8,14}, {0,16,8,4,2,1,0}, {14,2,2,2,2,2,14}, {4,10,17,0,0,0,0},
    {0,0,0,0,0,0,31}, {8,4,0,0,0,0,0},
    // a..z
    {0,0,14,1,15,17,15}, {16,16,30,17,17,17,30}, {0,0,15,16,16,16,15}, {1,1,15,17,17,17,15},
    {0,0,14,17,31,16,14}, {6,8,8,30,8,8,8}, {0,15,17,17,15,1,14}, {16,16,30,17,17,17,17},
    {4,0,12,4,4,4,14}, {2,0,6,2,2,18,12}, {16,16,18,20,24,20,18}, {12,4,4,4,4,4,14},
    {0,0,26,21,21,21,21}, {0,0,30,17,17,17,17}, {0,0,14,17,17,17,14}, {0,30,17,17,30,16,16},
    {0,15,17,17,15,1,1}, {0,0,22,25,16,16,16}, {0,0,15,16,14,1,30}, {8,8,30,8,8,8,6},
    {0,0,17,17,17,17,15}, {0,0,17,17,17,10,4}, {0,0,17,17,21,21,10}, {0,0,17,10,4,10,17},
    {0,17,17,17,15,1,14}, {0,0,31,2,4,8,31},
    // { | } ~
    {3,4,4,8,4,4,3}, {4,4,4,4,4,4,4}, {24,4,4,2,4,4,24}, {0,0,8,21,2,0,0}
};
static_assert(sizeof(kGlyphs) / sizeof(kGlyphs[0]) == 127 - kGlyphBase, "missing glyph");

const char *legend(unsigned code, unsigned flags, char *one)
{
    switch (code) {
        case BALDUR_KB_TOGGLE_SYMBOLS: return flags & BALDUR_KB_SYMBOLS ? "ABC" : "#+=";
        case BALDUR_KB_TOGGLE_SHIFT:   return "Shift";
        case BALDUR_KB_TOGGLE_COMMAND: return "Cmd";
        case BALDUR_KB_CLOSE:          return "Hide";
        case 0x28: return "Return";
        case 0x29: return "Esc";
        case 0x2a: return "Delete";
        case 0x2b: return "Tab";
        case 0x2c: return "Space";
    }
    // Printable positions on a US ANSI keyboard. Usage 0x32 is not used.
    const unsigned u = code & 0xffu;
    const bool shift = (code & kShift) != 0;
    if (u >= 0x04 && u <= 0x1d)
        one[0] = (char)((shift ? 'A' : 'a') + u - 4);
    else if (u >= 0x1e && u <= 0x27)
        one[0] = (shift ? "!@#$%^&*()" : "1234567890")[u - 0x1e];
    else if (u >= 0x2d && u <= 0x38)
        one[0] = (shift ? "_+{}| :\"~<>?" : "-=[]\\ ;'`,./")[u - 0x2d];
    else if (u >= 0x4f && u <= 0x52)
        one[0] = (char)(kGlyphBase + u - 0x4f);
    else
        one[0] = ' ';
    one[1] = 0;
    return one;
}

constexpr uint32_t kBase = 0xff22242au, kText = 0xfffafafcu;
constexpr uint32_t kAccent = 0xff0a76e3u, kLight = 0xffdcecffu;
constexpr uint32_t kKey = 0xff51545cu, kControl = 0xff363940u;

uint32_t keyColor(unsigned code, unsigned flags, unsigned pressed)
{
    if (code == pressed) return kLight;
    if (code == 0x28 ||
        (code == BALDUR_KB_TOGGLE_COMMAND && (flags & BALDUR_KB_COMMAND)) ||
        (code == BALDUR_KB_TOGGLE_SHIFT && (flags & BALDUR_KB_SHIFT)) ||
        (code == BALDUR_KB_TOGGLE_SYMBOLS && (flags & BALDUR_KB_SYMBOLS)))
        return kAccent;
    return (code >= BALDUR_KB_BLANK && code < kShift) ||
           (code >= 0x29 && code <= 0x2b) ? kControl : kKey;
}

inline void fill(volatile uint32_t *p, unsigned n, uint32_t color)
{
    // Aligned pairs on the write-combined scanout. Strides need only be
    // pixel-aligned, including when the first pixel of a run is odd.
    if (((uintptr_t)p & 7) && n) {
        *p++ = color;
        --n;
    }
    const uint64_t pair = (uint64_t)color << 32 | color;
    volatile uint64_t *q = (volatile uint64_t *)p;
#if defined(__aarch64__) || defined(__arm64__)
    // Stream solid runs with integer register pairs. Keep every STP aligned
    // to 16 bytes, including on a padded or odd-pixel framebuffer stride.
    if (n >= 16 && ((uintptr_t)q & 8)) {
        *q++ = pair;
        n -= 2;
    }
    while (n >= 16) {
        __asm__ volatile(
            "stp %x0, %x0, [%x1]\n\t"
            "stp %x0, %x0, [%x1, #16]\n\t"
            "stp %x0, %x0, [%x1, #32]\n\t"
            "stp %x0, %x0, [%x1, #48]"
            : : "r"(pair), "r"(q) : "memory");
        q += 8;
        n -= 16;
    }
#endif
    while (n >= 8) {
        q[0] = pair;
        q[1] = pair;
        q[2] = pair;
        q[3] = pair;
        q += 4;
        n -= 8;
    }
    while (n >= 2) {
        *q++ = pair;
        n -= 2;
    }
    if (n) *(volatile uint32_t *)q = color;
}

struct Label {
    const char *text;
    unsigned x, width, scale;
    uint32_t ink;
};

Label makeLabel(unsigned cx, const char *s, uint32_t ink, unsigned scale = 0)
{
    unsigned length = 0;
    while (s[length]) ++length;
    if (!scale) scale = length == 1 ? 9u : 6u;
    const unsigned width = length ? (length * 6 - 1) * scale : 0;
    return {s, cx - width / 2, width, scale, ink};
}

void drawLabel(volatile uint32_t *base, unsigned pitch, unsigned cy, const Label &label)
{
    unsigned x = label.x;
    const unsigned scale = label.scale;
    const unsigned y = cy - (7 * scale) / 2;
    for (const char *s = label.text; *s; ++s, x += 6 * scale) {
        const uint8_t *glyph = kGlyphs[(unsigned char)*s - kGlyphBase];
        for (unsigned gy = 0; gy < 7; ++gy) {
            unsigned col = 0;
            while (col < 5) {
                if (!(glyph[gy] & (16u >> col))) { ++col; continue; }
                unsigned first = col++;
                while (col < 5 && (glyph[gy] & (16u >> col))) ++col;
                volatile uint32_t *p = base + (y + gy * scale) * pitch + x + first * scale;
                for (unsigned dy = 0; dy < scale; ++dy)
                    fill(p + dy * pitch, (col - first) * scale, label.ink);
            }
        }
    }
}

// A logical column is one contiguous run in a physical scanline. Stream
// background and ink together so large-stride writes never touch the panel.
// y0..y1 is a physical run. The label center stays in logical coordinates.
template <bool Flipped>
void drawColumn(volatile uint32_t *line, unsigned x, unsigned y0, unsigned y1,
                uint32_t bg, unsigned cy, const Label &label)
{
    const unsigned dx = x - label.x;
    if (dx < label.width) {
        const unsigned col = dx / label.scale;
        const unsigned mask = 16u >> (col % 6);
        const unsigned char ch = (unsigned char)label.text[col / 6];
        const uint8_t *glyph = kGlyphs[ch - kGlyphBase];
        const unsigned firstY = cy - 7 * label.scale / 2;
        const unsigned top = Flipped ? kWidth - firstY - 7 * label.scale : firstY;
        for (unsigned gy = 0; gy < 7;) {
            if (!(glyph[Flipped ? 6 - gy : gy] & mask)) { ++gy; continue; }
            const unsigned first = gy++;
            while (gy < 7 && (glyph[Flipped ? 6 - gy : gy] & mask)) ++gy;
            const unsigned y = top + first * label.scale;
            fill(line + y0, y - y0, bg);
            y0 = top + gy * label.scale;
            fill(line + y, y0 - y, label.ink);
        }
    }
    fill(line + y0, y1 - y0, bg);
}

constexpr unsigned kStatusCount = 5;
// Keep one active key per logical row. Its label (including the storage for
// a single character) remains valid while we stream all of that key's columns.
struct WideRow {
    Key keys[kCols];
    unsigned count, remaining;
    uint32_t color;
    char single[2];
    Label label;

    const Key &current(bool flipped) const
    {
        return keys[flipped ? count - remaining : remaining - 1];
    }

    void selectKey(unsigned flags, unsigned pressed, bool flipped)
    {
        const Key &key = current(flipped);
        color = keyColor(key.code, flags, pressed);
        const char *text = legend(key.code, flags, single);
        label = makeLabel(key.x + key.width / 2, text,
                          color == kLight ? kBase : kText, text[1] ? 6u : 8u);
    }
};

template <bool Flipped>
void drawWideStatus(volatile uint32_t *line, unsigned x, const Label *status)
{
    constexpr unsigned top = BALDUR_KB_LANDSCAPE_TOP;
    constexpr unsigned first = Flipped ? kWidth - kWideFirstY : top + 2;
    constexpr unsigned last = Flipped ? kWidth - top - 2 : kWideFirstY;
    if (!Flipped) fill(line + top, 2, 0xff63646au);
    unsigned s = 0;
    while (s < kStatusCount && x - status[s].x >= status[s].width) ++s;
    if (s < kStatusCount)
        drawColumn<Flipped>(line, x, first, last, kBase, top + 24, status[s]);
    else
        fill(line + first, last - first, kBase);
    if (Flipped) fill(line + last, 2, 0xff63646au);
}

template <bool Flipped>
void drawLandscape(volatile uint32_t *base, unsigned pitch, unsigned flags,
                   unsigned pressed, const Label *status)
{
    WideRow rows[kRows];
    for (unsigned r = 0; r < kRows; ++r) {
        rows[r].count = rows[r].remaining = layout(r, flags, rows[r].keys);
        if (rows[r].remaining) rows[r].selectKey(flags, pressed, Flipped);
    }

    // (x,y) -> (y,3039-x) or (1903-y,x). Walk the panel forward in
    // either orientation, reversing logical rows and key order together.
    constexpr unsigned margin = kWidth - kWideFirstY - kRows * kWidePitch;
    constexpr unsigned pad = 6;
    for (unsigned py = 0; py < kHeight; ++py) {
        volatile uint32_t *line = base + py * pitch;
        const unsigned x = Flipped ? py : kHeight - 1 - py;
        if (Flipped) fill(line, margin, kBase);
        else drawWideStatus<false>(line, x, status);

        unsigned y = Flipped ? margin : kWideFirstY;
        for (unsigned i = 0; i < kRows; ++i, y += kWidePitch) {
            const unsigned r = Flipped ? kRows - i - 1 : i;
            WideRow &row = rows[r];
            unsigned &n = row.remaining;
            if (n) {
                const Key &active = row.current(Flipped);
                if (Flipped ? x >= unsigned(active.x + active.width) : x < active.x) {
                    --n;
                    if (n) row.selectKey(flags, pressed, Flipped);
                }
            }
            if (!n) {
                fill(line + y, kWidePitch, kBase);
                continue;
            }
            const Key &key = row.current(Flipped);
            const unsigned dx = x - key.x;
            if (dx < pad || dx >= key.width - pad) {
                fill(line + y, kWidePitch, kBase);
                continue;
            }
            const unsigned edge = dx < key.width / 2u ? dx - pad : key.width - 1u - dx - pad;
            const unsigned inset = pad + (edge < sizeof(kArc) ? kArc[edge] : 0);
            const unsigned bottom = y + kWidePitch - inset;
            const uint32_t color = row.color;
            const uint32_t light = color == kLight ? color : color + 0x00161616u;
            constexpr uint32_t shadow = 0xff14151au;
            constexpr unsigned leading = Flipped ? 4u : 2u, trailing = Flipped ? 2u : 4u;
            fill(line + y, inset, kBase);
            fill(line + y + inset, leading, Flipped ? shadow : light);
            drawColumn<Flipped>(line, x, y + inset + leading, bottom - trailing, color,
                                kWideFirstY + r * kWidePitch + kWidePitch / 2 - 2, row.label);
            fill(line + bottom - trailing, trailing, Flipped ? light : shadow);
            fill(line + bottom, inset, kBase);
        }
        if (Flipped) drawWideStatus<true>(line, x, status);
        else fill(line + y, margin, kBase);
    }
}
} // namespace

extern "C" uint32_t baldur_keyboard_hit(uint32_t x, uint32_t y, uint32_t flags)
{
    const bool wide = (flags & BALDUR_KB_LANDSCAPE) != 0;
    if (x >= (wide ? kHeight : kWidth) || y >= (wide ? kWidth : kHeight) ||
        y < (wide ? BALDUR_KB_LANDSCAPE_TOP : BALDUR_KB_TOP)) return 0;
    const unsigned first = wide ? kWideFirstY : kFirstY;
    const unsigned height = wide ? kWidePitch : kPitch;
    if (y < first || y >= first + kRows * height) return BALDUR_KB_BLANK;
    const unsigned row = (y - first) / height;
    Key keys[kCols];
    const unsigned count = layout(row, flags, keys);
    // Split the gutters at the midpoint so adjacent hit areas abut.
    for (unsigned i = 0; i < count; ++i)
        if (x >= keys[i].x && x - keys[i].x < keys[i].width) return keys[i].code;
    return BALDUR_KB_BLANK;
}

extern "C" void baldur_keyboard_draw(volatile void *dst, uint32_t stride,
                                     uint32_t flags, uint32_t pressed)
{
    if (!dst || stride < 4 * kWidth || (stride & 3) || ((uintptr_t)dst & 3)) return;
    volatile uint32_t *base = (volatile uint32_t *)dst;
    const unsigned pitch = stride / 4;
    const bool wide = (flags & BALDUR_KB_LANDSCAPE) != 0;
    const uint32_t good = 0xff99ebcau, wait = 0xffffc670u;
    const unsigned scale = wide ? 4u : 3u;
    char network[32] = "Wi-Fi";
    if (baldur_wifi_keyboard_status) baldur_wifi_keyboard_status(network, sizeof(network));
    const Label status[kStatusCount] = {
        makeLabel(wide ? 160 : 64, "R6", kText, 4),
        makeLabel(wide ? 520 : 285,
                  flags & BALDUR_KB_CONTACT ? "Touch OK" : flags & BALDUR_KB_TOUCH_READY ? "Touch ready" : "Touch waiting",
                  flags & BALDUR_KB_CONTACT ? good : wait, scale),
        makeLabel(wide ? 1050 : 595,
                  flags & BALDUR_KB_MOUSE_READY ? "Mouse ready" : "Mouse waiting",
                  flags & BALDUR_KB_MOUSE_READY ? good : wait, scale),
        makeLabel(wide ? 1590 : 935,
                  flags & BALDUR_KB_SEND_FAILED ? "Key send failed" : !(flags & BALDUR_KB_KEYS_READY) ?
                  "Keys waiting" : flags & BALDUR_KB_SHARED ? "Keys shared" : "Keys ready",
                  (flags & (BALDUR_KB_KEYS_READY | BALDUR_KB_SEND_FAILED)) == BALDUR_KB_KEYS_READY ? good : wait, scale),
        makeLabel(wide ? 2400 : 1500, network, kText, scale)
    };
    if (wide) {
        if (flags & BALDUR_KB_FLIPPED) drawLandscape<true>(base, pitch, flags, pressed, status);
        else drawLandscape<false>(base, pitch, flags, pressed, status);
        return;
    }
    for (unsigned y = BALDUR_KB_TOP; y < kFirstY; ++y)
        fill(base + y * pitch, kWidth, y < BALDUR_KB_TOP + 2 ? 0xff63646au : kBase);
    for (unsigned i = 0; i < kStatusCount; ++i)
        drawLabel(base, pitch, BALDUR_KB_TOP + 20, status[i]);

    // One forward pass over the background and key faces per row. The only
    // pixels written twice are the legends. No full-screen clear or scratch.
    Key keys[kCols];
    uint32_t colors[kCols];
    for (unsigned r = 0; r < kRows; ++r) {
        const unsigned count = layout(r, flags, keys);
        const unsigned y = kFirstY + r * kPitch;
        for (unsigned i = 0; i < count; ++i)
            colors[i] = keyColor(keys[i].code, flags, pressed);
        for (unsigned dy = 0; dy < kPitch; ++dy) {
            volatile uint32_t *line = base + (y + dy) * pitch;
            if (dy < 8 || dy >= kPitch - 8) {
                fill(line, kWidth, kBase);
                continue;
            }
            const unsigned edge = dy < kPitch / 2 ? dy - 8 : kPitch - 9 - dy;
            const unsigned inset = 8 + (edge < sizeof(kArc) ? kArc[edge] : 0);
            unsigned x = 0;
            for (unsigned i = 0; i < count; ++i) {
                const unsigned left = keys[i].x + inset;
                const unsigned right = keys[i].x + keys[i].width - inset;
                fill(line + x, left - x, kBase);
                uint32_t color = colors[i];
                if (dy >= kPitch - 12) color = 0xff14151au;
                else if (dy < 10 && color != kLight) color += 0x00161616u;
                fill(line + left, right - left, color);
                x = right;
            }
            fill(line + x, kWidth - x, kBase);
        }
        for (unsigned i = 0; i < count; ++i) {
            char single[2];
            drawLabel(base, pitch, y + kPitch / 2 - 2,
                      makeLabel(keys[i].x + keys[i].width / 2, legend(keys[i].code, flags, single),
                                colors[i] == kLight ? kBase : kText));
        }
    }
    for (unsigned y = kFirstY + kRows * kPitch; y < kHeight; ++y)
        fill(base + y * pitch, kWidth, kBase);
}
