// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, host-testable FairPlay device identity & diagnostics formatting for
// BALDUR (TB323FU / SM8850P) macOS 27.3.
//
// Derives deterministic serial-number (10 chars, zero-padded to 32 B),
// mlb-serial-number (17 chars, zero-padded to 32 B), and /chosen
// unique-device-id (16 B) from SHA-256(label || /chosen unique-chip-id).
// Supplies K114cAP (Mac17,11) 20-byte product-id strictly to FairPlayIOKit
// so MobileGestalt / Photos do not enable unsupported XDR HDR paths.
#ifndef BALDUR_FAIRPLAY_IDENTITY_H
#define BALDUR_FAIRPLAY_IDENTITY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    BALDUR_FP_SERIAL_BYTES = 32,
    BALDUR_FP_SERIAL_CHARS = 10,
    BALDUR_FP_MLB_BYTES = 32,
    BALDUR_FP_MLB_CHARS = 17,
    BALDUR_FP_DEVICE_ID_BYTES = 16,
    BALDUR_FP_PRODUCT_ID_BYTES = 20,
    BALDUR_FAIRPLAY_DIAG_TEXT = 768,
};

enum baldur_fp_answer {
    BALDUR_FP_NONE = 0,
    BALDUR_FP_SERIAL = 1,
    BALDUR_FP_DEVICE_ID = 2,
    BALDUR_FP_PRODUCT_ID = 3,
    BALDUR_FP_MLB = 4,
};

static const char baldur_fp_bundle[] = "com.apple.driver.FairPlayIOKit";
static const char baldur_fp_serial_label[] = "UniXNU FairPlay serial-number";
static const char baldur_fp_mlb_label[] = "UniXNU FairPlay mlb-serial-number";
static const char baldur_fp_device_id_label[] = "UniXNU FairPlay unique-device-id";

/* K114cAP (Mac17,11) 20-byte model product-id constant (FairPlayIOKit only). */
static const uint8_t baldur_fp_product_id[BALDUR_FP_PRODUCT_ID_BYTES] = {
    0xd7, 0xd8, 0xc5, 0x29, 0xda, 0x92, 0xe0, 0x37, 0xb5, 0xc4,
    0xef, 0x4d, 0x7b, 0x51, 0x76, 0x5b, 0x65, 0x7f, 0x1d, 0xe5,
};

/* Base-34 Apple-style serial alphabet (0-9, A-Z without I and O). */
static const char baldur_fp_serial_alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";

static inline int baldur_fp_key_wanted(const char *key)
{
    return key != NULL && (!strcmp(key, "serial-number") ||
                           !strcmp(key, "mlb-serial-number") ||
                           !strcmp(key, "unique-device-id") ||
                           !strcmp(key, "product-id"));
}

static inline int baldur_fp_public_serial(const char *key, int entry_is_root, int platform_serial_enabled)
{
    return platform_serial_enabled != 0 && entry_is_root != 0 && key != NULL &&
           !strcmp(key, "serial-number");
}

static inline int baldur_fp_public_mlb(const char *key, int entry_is_root, int platform_serial_enabled)
{
    return platform_serial_enabled != 0 && entry_is_root != 0 && key != NULL &&
           !strcmp(key, "mlb-serial-number");
}

static inline enum baldur_fp_answer baldur_fp_answer_for(const char *key,
                                                         int entry_is_root,
                                                         const char *bundle,
                                                         size_t capacity)
{
    if (!key || !bundle) {
        return BALDUR_FP_NONE;
    }
    const size_t want = sizeof(baldur_fp_bundle) - 1;
    size_t length = 0;
    while (length < capacity && bundle[length] != '\0') {
        ++length;
    }
    if (length != want || length == capacity || memcmp(bundle, baldur_fp_bundle, want) != 0) {
        return BALDUR_FP_NONE;
    }
    if (!strcmp(key, "serial-number")) {
        return entry_is_root ? BALDUR_FP_SERIAL : BALDUR_FP_NONE;
    }
    if (!strcmp(key, "mlb-serial-number")) {
        return entry_is_root ? BALDUR_FP_MLB : BALDUR_FP_NONE;
    }
    if (!strcmp(key, "unique-device-id")) {
        return BALDUR_FP_DEVICE_ID;
    }
    if (!strcmp(key, "product-id")) {
        return BALDUR_FP_PRODUCT_ID;
    }
    return BALDUR_FP_NONE;
}

static inline void baldur_fp_serial_from_digest(const uint8_t digest[32],
                                                uint8_t out[BALDUR_FP_SERIAL_BYTES])
{
    memset(out, 0, BALDUR_FP_SERIAL_BYTES);
    const unsigned alpha_len = (unsigned)(sizeof(baldur_fp_serial_alphabet) - 1);
    for (unsigned i = 0; i < BALDUR_FP_SERIAL_CHARS; ++i) {
        out[i] = (uint8_t)baldur_fp_serial_alphabet[digest[i] % alpha_len];
    }
}

static inline void baldur_fp_mlb_from_digest(const uint8_t digest[32],
                                             uint8_t out[BALDUR_FP_MLB_BYTES])
{
    memset(out, 0, BALDUR_FP_MLB_BYTES);
    const unsigned alpha_len = (unsigned)(sizeof(baldur_fp_serial_alphabet) - 1);
    for (unsigned i = 0; i < BALDUR_FP_MLB_CHARS; ++i) {
        out[i] = (uint8_t)baldur_fp_serial_alphabet[digest[i] % alpha_len];
    }
}

static inline void baldur_fp_device_id_from_digest(const uint8_t digest[32],
                                                   uint8_t out[BALDUR_FP_DEVICE_ID_BYTES])
{
    memcpy(out, digest, BALDUR_FP_DEVICE_ID_BYTES);
}

struct baldur_fairplay_diag {
    uint32_t aes_registered;
    uint32_t vmm_hide_hits;
    uint32_t fairplay_uses;
    uint32_t fairplay_89c_uses;
    uint32_t nonce_uses;
    uint32_t unsupported_uses;
    uint32_t last_unsupported_selector;
    uint32_t last_unsupported_bits;
    uint32_t key_queries;
    uint32_t refused_queries;
    uint32_t last_refused_query;
    uint32_t bad_requests;
    uint32_t dt_fallback_hits;
    uint32_t aks_lock_state;
    uint32_t aks_refkey_enabled;
};

static inline void baldur_fp_diag_puts(char *out, size_t limit, size_t *at, const char *s)
{
    while (*s && *at < limit) {
        out[(*at)++] = *s++;
    }
}

static inline void baldur_fp_diag_putu(char *out, size_t limit, size_t *at, uint32_t value)
{
    char digits[16];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + (value % 10u));
        value /= 10u;
    } while (value != 0u);
    while (count > 0 && *at < limit) {
        out[(*at)++] = digits[--count];
    }
}

static inline void baldur_fp_diag_putx(char *out, size_t limit, size_t *at, uint32_t value)
{
    static const char hex[] = "0123456789abcdef";
    char digits[16];
    unsigned count = 0;
    baldur_fp_diag_puts(out, limit, at, "0x");
    do {
        digits[count++] = hex[value & 0xfu];
        value >>= 4;
    } while (value != 0u);
    while (count > 0 && *at < limit) {
        out[(*at)++] = digits[--count];
    }
}

static inline size_t baldur_fairplay_diag_text(const struct baldur_fairplay_diag *diag,
                                               const char *vmm_hide,
                                               char *out,
                                               size_t capacity)
{
    static const struct baldur_fairplay_diag none = {0};
    const struct baldur_fairplay_diag *d = diag ? diag : &none;
    if (!out || capacity == 0) {
        return 0;
    }
    if (capacity == 1) {
        out[0] = '\0';
        return 0;
    }
    const size_t limit = capacity - 2;
    size_t at = 0;
    baldur_fp_diag_puts(out, limit, &at, "aes_registered=");
    baldur_fp_diag_putu(out, limit, &at, d->aes_registered);
    baldur_fp_diag_puts(out, limit, &at, " vmm_hide_hits=");
    baldur_fp_diag_putu(out, limit, &at, d->vmm_hide_hits);
    baldur_fp_diag_puts(out, limit, &at, " fairplay_0x899_uses=");
    baldur_fp_diag_putu(out, limit, &at, d->fairplay_uses);
    baldur_fp_diag_puts(out, limit, &at, " fairplay_0x89c_uses=");
    baldur_fp_diag_putu(out, limit, &at, d->fairplay_89c_uses);
    baldur_fp_diag_puts(out, limit, &at, " nonce_0x8a4_uses=");
    baldur_fp_diag_putu(out, limit, &at, d->nonce_uses);
    baldur_fp_diag_puts(out, limit, &at, " unsupported_uses=");
    baldur_fp_diag_putu(out, limit, &at, d->unsupported_uses);
    baldur_fp_diag_puts(out, limit, &at, " last_unsupported_selector=");
    baldur_fp_diag_putx(out, limit, &at, d->last_unsupported_selector);
    baldur_fp_diag_puts(out, limit, &at, " last_unsupported_bits=");
    baldur_fp_diag_putu(out, limit, &at, d->last_unsupported_bits);
    baldur_fp_diag_puts(out, limit, &at, " key_queries=");
    baldur_fp_diag_putu(out, limit, &at, d->key_queries);
    baldur_fp_diag_puts(out, limit, &at, " refused_queries=");
    baldur_fp_diag_putu(out, limit, &at, d->refused_queries);
    baldur_fp_diag_puts(out, limit, &at, " last_refused_query=");
    baldur_fp_diag_putx(out, limit, &at, d->last_refused_query);
    baldur_fp_diag_puts(out, limit, &at, " bad_requests=");
    baldur_fp_diag_putu(out, limit, &at, d->bad_requests);
    baldur_fp_diag_puts(out, limit, &at, " dt_fallback_hits=");
    baldur_fp_diag_putu(out, limit, &at, d->dt_fallback_hits);
    baldur_fp_diag_puts(out, limit, &at, " aks_sls=");
    baldur_fp_diag_putu(out, limit, &at, d->aks_lock_state);
    baldur_fp_diag_puts(out, limit, &at, " aks_refkey=");
    baldur_fp_diag_putu(out, limit, &at, d->aks_refkey_enabled);
    baldur_fp_diag_puts(out, limit, &at, " vmm_hide=");
    baldur_fp_diag_puts(out, limit, &at, (vmm_hide && vmm_hide[0]) ? vmm_hide : "none");
    out[at++] = '\n';
    out[at] = '\0';
    return at;
}

#endif /* BALDUR_FAIRPLAY_IDENTITY_H */
