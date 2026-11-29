/*
 * SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 *
 * 中文：微信读书传输加解密、ZipCrypto/TAR 解包与 E-Ink 2.1.2 签名实现。
 * English: WeRead transport decryption, ZipCrypto/TAR unpacking, and E-Ink 2.1.2 signing.
 */
// 网络和缓存按体积优化，保留双板原应用分区。/ Optimize network/cache code for size within the original app slots.
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__) && !(defined(KIIKO_BOARD_METALIO47) && KIIKO_BOARD_METALIO47)
#pragma GCC optimize ("Os")
#endif
#include "book_weread_crypto.h"

#if defined(ESP_PLATFORM) || defined(WEREAD_USE_PLATFORM_CRYPTO)
#include "aes/esp_aes.h"
#include "psa/crypto.h"
#define WR_PLATFORM_CRYPTO 1
#endif

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zlib.h"
#if defined(ESP_PLATFORM)
#include "esp_log.h"
#endif

#if defined(ESP_PLATFORM) || defined(WEREAD_TEST_MEMORY)
#include "esp_heap_caps.h"
#define WR_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define WR_CALLOC(n, s) heap_caps_calloc((n), (s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define WR_ALLOC(n) malloc(n)
#define WR_CALLOC(n, s) calloc((n), (s))
#endif

#define WR_ARCHIVE_ENTRY_MAX (8u * 1024u * 1024u)
#define WR_ZIP_ENTRIES_MAX 2048u

static voidpf wr_zalloc(voidpf opaque,uInt items,uInt size) {
    (void)opaque;if(size&&items>SIZE_MAX/size)return NULL;
    return WR_CALLOC(items,size);
}
static void wr_zfree(voidpf opaque,voidpf pointer){(void)opaque;free(pointer);}

static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t be64(const uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | (uint64_t)be32(p + 4);
}

/* ---- AES-128-CBC 解密 / AES-128-CBC Decryption ---------------------------- */

#if !defined(WR_PLATFORM_CRYPTO)
static const uint8_t kAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static const uint8_t kAesInvSbox[256] = {
    0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
    0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
    0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
    0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
    0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
    0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
    0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
    0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
    0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
    0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
    0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
    0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
    0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
    0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
    0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
    0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

static uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t res = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1u) res ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80u) ? 0x1bu : 0u));
        b >>= 1;
    }
    return res;
}

static void aes128_expand_key(const uint8_t key[16], uint8_t rk[11][16]) {
    static const uint8_t rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};
    uint8_t words[44][4];
    for (int i = 0; i < 4; ++i) memcpy(words[i], key + i * 4, 4);
    for (int i = 4; i < 44; ++i) {
        uint8_t temp[4];
        memcpy(temp, words[i - 1], 4);
        if (i % 4 == 0) {
            uint8_t t0 = temp[0];
            temp[0] = kAesSbox[temp[1]] ^ rcon[i / 4 - 1];
            temp[1] = kAesSbox[temp[2]];
            temp[2] = kAesSbox[temp[3]];
            temp[3] = kAesSbox[t0];
        }
        for (int j = 0; j < 4; ++j) words[i][j] = words[i - 4][j] ^ temp[j];
    }
    for (int r = 0; r < 11; ++r)
        for (int c = 0; c < 4; ++c)
            memcpy(rk[r] + c * 4, words[r * 4 + c], 4);
}

static void aes128_decrypt_block(const uint8_t in[16], uint8_t out[16], const uint8_t rk[11][16]) {
    uint8_t s[4][4];
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            s[r][c] = in[c * 4 + r] ^ rk[10][c * 4 + r];

    for (int rnd = 9; rnd >= 0; --rnd) {
        uint8_t t;
        t = s[1][3]; s[1][3] = s[1][2]; s[1][2] = s[1][1]; s[1][1] = s[1][0]; s[1][0] = t;
        t = s[2][0]; s[2][0] = s[2][2]; s[2][2] = t;
        t = s[2][1]; s[2][1] = s[2][3]; s[2][3] = t;
        t = s[3][0]; s[3][0] = s[3][1]; s[3][1] = s[3][2]; s[3][2] = s[3][3]; s[3][3] = t;

        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c)
                s[r][c] = kAesInvSbox[s[r][c]] ^ rk[rnd][c * 4 + r];

        if (rnd > 0) {
            for (int c = 0; c < 4; ++c) {
                uint8_t s0 = s[0][c], s1 = s[1][c], s2 = s[2][c], s3 = s[3][c];
                s[0][c] = gf_mul(0x0e, s0) ^ gf_mul(0x0b, s1) ^ gf_mul(0x0d, s2) ^ gf_mul(0x09, s3);
                s[1][c] = gf_mul(0x09, s0) ^ gf_mul(0x0e, s1) ^ gf_mul(0x0b, s2) ^ gf_mul(0x0d, s3);
                s[2][c] = gf_mul(0x0d, s0) ^ gf_mul(0x09, s1) ^ gf_mul(0x0e, s2) ^ gf_mul(0x0b, s3);
                s[3][c] = gf_mul(0x0b, s0) ^ gf_mul(0x0d, s1) ^ gf_mul(0x09, s2) ^ gf_mul(0x0e, s3);
            }
        }
    }
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
            out[c * 4 + r] = s[r][c];
}

#endif

static bool aes128_cbc_decrypt_pkcs7(const uint8_t key[16], const uint8_t iv[16],
                                     const uint8_t *ct, size_t ct_len,
                                     uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!ct || ct_len == 0 || (ct_len % 16u) != 0 || !out || !out_len) return false;
    uint8_t *plain = WR_ALLOC(ct_len);
    if (!plain) return false;
#if defined(WR_PLATFORM_CRYPTO)
    esp_aes_context aes;
    uint8_t chained_iv[16];memcpy(chained_iv,iv,sizeof(chained_iv));
    esp_aes_init(&aes);
    int err=esp_aes_setkey(&aes,key,128);
    if(!err)err=esp_aes_crypt_cbc(&aes,ESP_AES_DECRYPT,ct_len,chained_iv,ct,plain);
    esp_aes_free(&aes);
    if(err){free(plain);return false;}
#else
    uint8_t rk[11][16];
    aes128_expand_key(key, rk);
    uint8_t prev[16];memcpy(prev,iv,16);
    for (size_t off = 0; off < ct_len; off += 16u) {
        uint8_t dec[16];aes128_decrypt_block(ct + off, dec, rk);
        for (size_t i = 0; i < 16u; ++i) plain[off + i] = dec[i] ^ prev[i];
        memcpy(prev, ct + off, 16);
    }
#endif
    uint8_t pad = plain[ct_len - 1];
    bool valid = pad >= 1 && pad <= 16 && pad <= ct_len;
    for (size_t i = 0; valid && i < pad; ++i) {
        if (plain[ct_len - 1 - i] != pad) valid = false;
    }
    size_t len = valid ? ct_len - pad : 0;
    if (valid && len <= out_cap) {
        if (len) memcpy(out, plain, len);
        *out_len = len;
    } else {
        valid = false;
    }
    free(plain);
    return valid;
}

/* ---- Base64 & Hex 解码 / Base64 & Hex Decoding ---------------------------- */

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

bool book_weread_base64_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!in || !out || !out_len) return false;
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; ++p) {
        if (isspace(*p) || *p == '=') continue;
        int v = b64_val(*p);
        if (v < 0) return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= out_cap) return false;
            out[n++] = (uint8_t)((acc >> bits) & 0xffu);
        }
    }
    *out_len = n;
    return true;
}

static int hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_encrypt_payload(const char *s, uint8_t *out, size_t cap, size_t *out_len) {
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t slen = strlen(s);
    while (slen && isspace((unsigned char)s[slen - 1])) --slen;
    if (!slen) return false;

    bool is_hex = (slen % 2u) == 0;
    for (size_t i = 0; is_hex && i < slen; ++i) {
        if (hex_val((unsigned char)s[i]) < 0) is_hex = false;
    }
    if (is_hex) {
        size_t n = slen / 2u;
        if (n > cap) return false;
        for (size_t i = 0; i < n; ++i) {
            out[i] = (uint8_t)((hex_val((unsigned char)s[i * 2]) << 4) |
                               hex_val((unsigned char)s[i * 2 + 1]));
        }
        *out_len = n;
        return true;
    }
    return book_weread_base64_decode(s, out, cap, out_len);
}

bool book_weread_decrypt_encrypt_key(const char *encrypt_key, const char *secret,
                                     uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!encrypt_key || !*encrypt_key || !secret || !*secret || !out || !out_len) return false;
    size_t slen = strlen(secret);
    uint8_t key_iv[32];
    for (size_t i = 0; i < sizeof(key_iv); ++i) key_iv[i] = (uint8_t)secret[i % slen];

    size_t ek_len = strlen(encrypt_key);
    size_t ct_cap = ek_len + 16u;
    uint8_t *ct = WR_ALLOC(ct_cap);
    if (!ct) return false;
    size_t ct_len = 0;
    bool ok = decode_encrypt_payload(encrypt_key, ct, ct_cap, &ct_len) &&
              aes128_cbc_decrypt_pkcs7(key_iv, key_iv + 16, ct, ct_len, out, out_cap, out_len);
    free(ct);
    return ok;
}

bool book_weread_decrypt_encrypt_key_candidates(const char *encrypt_key,
                                                const char *const *secrets, size_t secret_count,
                                                uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!encrypt_key || !*encrypt_key || !secrets) return false;
    for (size_t i = 0; i < secret_count; ++i) {
        if (secrets[i] && secrets[i][0] &&
            book_weread_decrypt_encrypt_key(encrypt_key, secrets[i], out, out_cap, out_len)) {
            return true;
        }
    }
    return false;
}

/* ---- GilbertVernam & QDataStream 信封 / GilbertVernam & Envelope ---------- */

void book_weread_gilbert_vernam(uint8_t *data, size_t len,
                                const uint8_t *key, size_t key_len, size_t start) {
    if (!data || !len || !key || !key_len) return;
    if (key_len == 1) {
        uint8_t k0 = key[0];
        for (size_t i = 0; i < len; ++i) data[i] ^= k0;
        return;
    }
    size_t r = start % key_len;
    size_t idx = r + (start / key_len) % key_len;
    if (idx >= key_len) idx -= key_len;
    for (size_t i = 0; i < len; ++i) {
        data[i] ^= key[idx];
        if (++r == key_len) {
            r = 0;
            idx += 2;
            while (idx >= key_len) idx -= key_len;
        } else if (++idx == key_len) {
            idx = 0;
        }
    }
}

bool book_weread_unwrap_envelope(const uint8_t *blob, size_t len,
                                 const char *secret,
                                 const uint8_t *fallback_key, size_t fallback_len,
                                 uint8_t **out, size_t *out_len) {
    if (!blob || len < 4 || !out || !out_len) return false;
    *out = NULL;
    *out_len = 0;
    int32_t magic = (int32_t)be32(blob);
    if (magic == 0) {
        uint8_t *copy = WR_ALLOC(len);
        if (!copy) return false;
        memcpy(copy, blob, len);
        *out = copy;
        *out_len = len;
        return true;
    }
    if (len < 16) return false;
    int32_t count = (int32_t)be32(blob + 4);
    if (count < 1 || count > 1000) return false;
    size_t offset = 8u + (size_t)count * 4u;
    if (offset + 4u > len) return false;
    int32_t key_len = (int32_t)be32(blob + offset);
    offset += 4u;

    uint8_t key_buf[256];
    const uint8_t *key = fallback_key;
    size_t klen = fallback_len;
    if (key_len >= 1 && key_len <= 1023) {
        if (offset + (size_t)key_len + 8u > len) return false;
        if (secret && *secret) {
            char *enc = WR_ALLOC((size_t)key_len + 1u);
            if (!enc) return false;
            memcpy(enc, blob + offset, (size_t)key_len);
            enc[key_len] = 0;
            bool dec_ok = book_weread_decrypt_encrypt_key(enc, secret, key_buf, sizeof(key_buf), &klen);
            free(enc);
            if (!dec_ok) return false;
            key = key_buf;
        } else {
            if ((size_t)key_len > sizeof(key_buf)) return false;
            memcpy(key_buf, blob + offset, (size_t)key_len);
            key = key_buf;
            klen = (size_t)key_len;
        }
        offset += (size_t)key_len;
    }
    if (offset + 8u > len) return false;
    uint64_t body_len = be64(blob + offset);
    offset += 8u;
    if (body_len == 0 || body_len > WR_ARCHIVE_ENTRY_MAX || offset + (size_t)body_len > len)
        return false;
    uint8_t *plain = WR_ALLOC((size_t)body_len);
    if (!plain) return false;
    memcpy(plain, blob + offset, (size_t)body_len);
    book_weread_gilbert_vernam(plain, (size_t)body_len, key, klen, offset);
    *out = plain;
    *out_len = (size_t)body_len;
    return true;
}

/* ---- 路径规范化 / Archive Path Normalization ------------------------------ */

static bool normalize_archive_path(const char *raw, size_t raw_len, char *out, size_t cap) {
    if (!raw || !raw_len || !out || cap < 2) return false;
    char tmp[512];
    if (raw_len >= sizeof(tmp)) return false;
    for (size_t i = 0; i < raw_len; ++i) {
        char c = raw[i];
        if (c == '\0') return false;
        tmp[i] = (c == '\\') ? '/' : c;
    }
    tmp[raw_len] = 0;

    size_t len = 0;
    unsigned depth = 0;
    const char *p = tmp;
    while (*p == '/') ++p;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);
        if (seg_len == 0 || (seg_len == 1 && p[0] == '.')) {
            // Skip empty or "." segments.
        } else if (seg_len == 2 && p[0] == '.' && p[1] == '.') {
            return false;
        } else {
            if (++depth > 32) return false;
            if (len > 0) {
                if (len + 1u >= cap) return false;
                out[len++] = '/';
            }
            if (len + seg_len >= cap) return false;
            memcpy(out + len, p, seg_len);
            len += seg_len;
        }
        if (!slash) break;
        p = slash + 1;
    }
    out[len] = 0;
    return len > 0;
}

/* ---- PKWARE ZipCrypto + ZIP 解包 / ZipCrypto + ZIP Unpacker --------------- */

static inline uint32_t pk_crc32_byte(uint32_t crc, uint8_t b) {
    // IEEE 802.3 CRC-32 single-step without pre/post complement for ZipCrypto key schedule.
    static const z_crc_t *tbl = NULL;
    if (!tbl) tbl = get_crc_table();
    return (crc >> 8) ^ (uint32_t)tbl[(crc ^ b) & 0xffu];
}

typedef struct {
    uint32_t k[3];
} pk_keys_t;

static void pk_init(pk_keys_t *pk, const uint8_t *pwd, size_t pwd_len) {
    pk->k[0] = UINT32_C(0x12345678);
    pk->k[1] = UINT32_C(0x23456789);
    pk->k[2] = UINT32_C(0x34567890);
    for (size_t i = 0; i < pwd_len; ++i) {
        pk->k[0] = pk_crc32_byte(pk->k[0], pwd[i]);
        pk->k[1] = (pk->k[1] + (pk->k[0] & 0xffu)) * UINT32_C(134775813) + 1u;
        pk->k[2] = pk_crc32_byte(pk->k[2], (uint8_t)(pk->k[1] >> 24));
    }
}

static uint8_t pk_decrypt_byte(const pk_keys_t *pk) {
    uint16_t temp = (uint16_t)((pk->k[2] & 0xffffu) | 2u);
    return (uint8_t)(((uint32_t)temp * (uint32_t)(temp ^ 1u)) >> 8);
}

static void pk_update(pk_keys_t *pk, uint8_t plain) {
    pk->k[0] = pk_crc32_byte(pk->k[0], plain);
    pk->k[1] = (pk->k[1] + (pk->k[0] & 0xffu)) * UINT32_C(134775813) + 1u;
    pk->k[2] = pk_crc32_byte(pk->k[2], (uint8_t)(pk->k[1] >> 24));
}

static esp_err_t inflate_raw_buf(const uint8_t *comp, size_t comp_len,
                                 uint8_t *out, size_t out_len) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.zalloc=wr_zalloc;zs.zfree=wr_zfree;
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return ESP_ERR_NO_MEM;
    zs.next_in = (Bytef *)comp;
    zs.avail_in = (uInt)comp_len;
    zs.next_out = (Bytef *)out;
    zs.avail_out = (uInt)out_len;
    int rc = inflate(&zs, Z_FINISH);
    size_t total_out = zs.total_out;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END || total_out != out_len) return ESP_ERR_INVALID_RESPONSE;
    return ESP_OK;
}

esp_err_t book_weread_unpack_zip(const uint8_t *payload, size_t len,
                                 const uint8_t *password, size_t password_len,
                                 book_weread_archive_entry_fn on_entry, void *ctx) {
    if (!payload || len < 22 || !on_entry) return ESP_ERR_INVALID_ARG;

    // Locate EOCD signature 0x06054b50 from the tail (comment up to 65535 bytes).
    size_t min_eocd = len > 65557u ? len - 65557u : 0u;
    size_t eocd = SIZE_MAX;
    for (size_t pos = len - 22u;; --pos) {
        if (le32(payload + pos) == UINT32_C(0x06054b50)) {
            uint16_t comment_len = le16(payload + pos + 20);
            if (pos + 22u + comment_len == len) {
                eocd = pos;
                break;
            }
        }
        if (pos == min_eocd) break;
    }
    if (eocd == SIZE_MAX) return ESP_ERR_INVALID_RESPONSE;

    uint16_t disk_no = le16(payload + eocd + 4);
    uint16_t cd_disk = le16(payload + eocd + 6);
    uint16_t entries_disk = le16(payload + eocd + 8);
    uint16_t entry_count = le16(payload + eocd + 10);
    uint32_t cd_size = le32(payload + eocd + 12);
    uint32_t cd_offset = le32(payload + eocd + 16);
    if (disk_no != 0 || cd_disk != 0 || entries_disk != entry_count ||
        entry_count > WR_ZIP_ENTRIES_MAX ||
        cd_offset > eocd || cd_size > eocd - cd_offset) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    size_t cd_pos = cd_offset;
    size_t cd_end = cd_offset + cd_size;
    for (uint16_t idx = 0; idx < entry_count; ++idx) {
        if (cd_pos > cd_end || cd_end - cd_pos < 46u || le32(payload + cd_pos) != UINT32_C(0x02014b50))
            return ESP_ERR_INVALID_RESPONSE;
        uint16_t flags = le16(payload + cd_pos + 8);
        uint16_t method = le16(payload + cd_pos + 10);
        uint16_t mod_time = le16(payload + cd_pos + 12);
        uint32_t expected_crc = le32(payload + cd_pos + 16);
        uint32_t comp_size = le32(payload + cd_pos + 20);
        uint32_t uncomp_size = le32(payload + cd_pos + 24);
        uint16_t name_len = le16(payload + cd_pos + 28);
        uint16_t extra_len = le16(payload + cd_pos + 30);
        uint16_t cmt_len = le16(payload + cd_pos + 32);
        uint32_t ext_attr = le32(payload + cd_pos + 38);
        uint32_t local_off = le32(payload + cd_pos + 42);

        size_t cd_rec_len = 46u + (size_t)name_len + (size_t)extra_len + (size_t)cmt_len;
        if (cd_end - cd_pos < cd_rec_len)
            return ESP_ERR_INVALID_RESPONSE;
        const char *raw_name = (const char *)(payload + cd_pos + 46u);
        bool is_dir = (name_len > 0 && raw_name[name_len - 1] == '/') || ((ext_attr & 0x10u) != 0);
        cd_pos += cd_rec_len;
        if (is_dir) continue;

        char norm_name[512];
        if (!normalize_archive_path(raw_name, name_len, norm_name, sizeof(norm_name)))
            return ESP_ERR_INVALID_RESPONSE;

        if (uncomp_size > WR_ARCHIVE_ENTRY_MAX || comp_size > WR_ARCHIVE_ENTRY_MAX)
            return ESP_ERR_INVALID_SIZE;
        if (method != 0 && method != 8) return ESP_ERR_NOT_SUPPORTED;
        if (local_off > cd_offset || cd_offset - local_off < 30u ||
            le32(payload + local_off) != UINT32_C(0x04034b50))
            return ESP_ERR_INVALID_RESPONSE;

        uint16_t l_name_len = le16(payload + local_off + 26);
        uint16_t l_extra_len = le16(payload + local_off + 28);
        size_t l_hdr_len = 30u + (size_t)l_name_len + (size_t)l_extra_len;
        if (cd_offset - local_off < l_hdr_len)
            return ESP_ERR_INVALID_RESPONSE;
        size_t data_off = (size_t)local_off + l_hdr_len;
        if (comp_size > cd_offset - data_off)
            return ESP_ERR_INVALID_RESPONSE;

        const uint8_t *src = payload + data_off;
        size_t src_len = comp_size;
        uint8_t *dec_comp = NULL;
        bool hdr_mismatch = false;

        if (flags & 0x1u) {
            if (!password || !password_len || src_len < 12u) return ESP_ERR_INVALID_STATE;
            pk_keys_t pk;
            pk_init(&pk, password, password_len);
            uint8_t hdr[12];
            for (int i = 0; i < 12; ++i) {
                uint8_t plain_b = src[i] ^ pk_decrypt_byte(&pk);
                pk_update(&pk, plain_b);
                hdr[i] = plain_b;
            }
            uint8_t check = (flags & 0x8u) ? (uint8_t)(mod_time >> 8) : (uint8_t)(expected_crc >> 24);
            // Defer rejecting a mismatched check byte until deflate + full 32-bit CRC-32 decide validity.
            hdr_mismatch = (hdr[11] != check);

            src_len -= 12u;
            if (src_len > 0) {
                dec_comp = WR_ALLOC(src_len);
                if (!dec_comp) return ESP_ERR_NO_MEM;
                for (size_t i = 0; i < src_len; ++i) {
                    uint8_t plain_b = src[12u + i] ^ pk_decrypt_byte(&pk);
                    pk_update(&pk, plain_b);
                    dec_comp[i] = plain_b;
                }
                src = dec_comp;
            }
        }

        uint8_t *out = NULL;
        esp_err_t err = ESP_OK;
        if (uncomp_size == 0) {
            uint8_t empty = 0;
            if (expected_crc != 0) err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_CRC;
            else if (!on_entry(ctx, norm_name, &empty, 0)) err = ESP_ERR_INVALID_STATE;
            free(dec_comp);
            if (err != ESP_OK) return err;
            continue;
        }

        if (method == 0) {
            if (src_len != uncomp_size) {
                free(dec_comp);
                return hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_RESPONSE;
            }
            if (dec_comp) {
                out = dec_comp;
                dec_comp = NULL;
            } else {
                out = WR_ALLOC(uncomp_size);
                if (!out) return ESP_ERR_NO_MEM;
                memcpy(out, src, uncomp_size);
            }
        } else {
            out = WR_ALLOC(uncomp_size);
            if (!out) {
                free(dec_comp);
                return ESP_ERR_NO_MEM;
            }
            err = inflate_raw_buf(src, src_len, out, uncomp_size);
            free(dec_comp);
            dec_comp = NULL;
            if (err != ESP_OK) {
                free(out);
                return (hdr_mismatch && err != ESP_ERR_NO_MEM) ? ESP_ERR_INVALID_STATE : err;
            }
        }

        uint32_t actual_crc = (uint32_t)crc32(0L, out, (uInt)uncomp_size);
        if (actual_crc != expected_crc) {
            free(out);
            return hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_CRC;
        }
        bool keep_going = on_entry(ctx, norm_name, out, uncomp_size);
        free(out);
        if (!keep_going) return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/* ---- USTAR TAR 解包 / USTAR TAR Unpacker ---------------------------------- */

static bool parse_tar_octal(const uint8_t *p, size_t n, uint64_t *out) {
    uint64_t v = 0;
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == '\0')) ++i;
    if (i == n) { *out = 0; return true; }
    for (; i < n && p[i] != '\0' && p[i] != ' '; ++i) {
        if (p[i] < '0' || p[i] > '7') return false;
        v = (v << 3) | (uint64_t)(p[i] - '0');
    }
    *out = v;
    return true;
}

esp_err_t book_weread_unpack_tar(const uint8_t *payload, size_t len,
                                 book_weread_archive_entry_fn on_entry, void *ctx) {
    if (!payload || len < 512 || !on_entry) return ESP_ERR_INVALID_ARG;
    size_t pos = 0;
    bool saw_entry = false;
    while (pos + 512u <= len) {
        const uint8_t *hdr = payload + pos;
        bool all_zero = true;
        for (size_t i = 0; i < 512u; ++i) {
            if (hdr[i] != 0) { all_zero = false; break; }
        }
        if (all_zero) break;

        uint64_t expected_sum = 0;
        if (!parse_tar_octal(hdr + 148, 8, &expected_sum)) return ESP_ERR_INVALID_RESPONSE;
        uint32_t actual_sum = 0;
        for (size_t i = 0; i < 512u; ++i)
            actual_sum += (i >= 148 && i < 156) ? (uint32_t)' ' : (uint32_t)hdr[i];
        if (actual_sum != expected_sum) return ESP_ERR_INVALID_RESPONSE;

        uint64_t size = 0;
        if (!parse_tar_octal(hdr + 124, 12, &size) || size > WR_ARCHIVE_ENTRY_MAX)
            return ESP_ERR_INVALID_RESPONSE;

        pos += 512u;
        size_t padded = (size_t)((size + 511u) & ~UINT64_C(511));
        if (padded > len - pos) return ESP_ERR_INVALID_RESPONSE;

        char typeflag = (char)hdr[156];
        if (typeflag == '0' || typeflag == '\0') {
            char raw_path[260];
            size_t plen = strnlen((const char *)(hdr + 345), 155);
            size_t nlen = strnlen((const char *)hdr, 100);
            size_t total = 0;
            if (plen > 0) {
                memcpy(raw_path, hdr + 345, plen);
                raw_path[plen] = '/';
                total = plen + 1u;
            }
            memcpy(raw_path + total, hdr, nlen);
            total += nlen;
            raw_path[total] = 0;

            char norm_name[512];
            if (!normalize_archive_path(raw_path, total, norm_name, sizeof(norm_name)))
                return ESP_ERR_INVALID_RESPONSE;
            saw_entry = true;
            if (!on_entry(ctx, norm_name, payload + pos, (size_t)size))
                return ESP_ERR_INVALID_STATE;
        }
        pos += padded;
    }
    return saw_entry ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/* ---- 文件流归档 / File-stream Archives --------------------------------- */

static bool archive_read_seq(FILE *f, size_t *cur, size_t offset, void *data, size_t len) {
    if (offset > 64u * 1024u * 1024u) return false;
    if (!len) return true;
    if (*cur != offset) {
        if (fseek(f, (long)offset, SEEK_SET)) { *cur = SIZE_MAX; return false; }
    }
    if (fread(data, 1, len, f) != len) { *cur = SIZE_MAX; return false; }
    *cur = offset + len;
    return true;
}
static bool archive_size(FILE *f, size_t *size, size_t *cur) {
    if (!f || fseek(f, 0, SEEK_END)) return false;
    long n = ftell(f);
    if (n < 0 || n > 64 * 1024 * 1024) return false;
    *size = (size_t)n; *cur = (size_t)n; return true;
}

esp_err_t book_weread_unpack_zip_file(FILE *f, const uint8_t *password, size_t password_len,
                                     book_weread_archive_chunk_fn sink, void *ctx) {
    if (!f || !sink) return ESP_ERR_INVALID_ARG;
    size_t size, cur_pos = SIZE_MAX;
    if (!archive_size(f, &size, &cur_pos) || size < 22) return ESP_ERR_INVALID_SIZE;
    size_t tail_len = size < 65557u ? size : 65557u;
    uint8_t *tail = WR_ALLOC(tail_len);
    if (!tail) return ESP_ERR_NO_MEM;
    if (!archive_read_seq(f, &cur_pos, size - tail_len, tail, tail_len)) { free(tail); return ESP_FAIL; }
    size_t end = SIZE_MAX;
    for (size_t i = tail_len - 22u;; --i) {
        if (le32(tail + i) == UINT32_C(0x06054b50) && i + 22u + le16(tail + i + 20) == tail_len) {
            end = i; break;
        }
        if (!i) break;
    }
    if (end == SIZE_MAX) { free(tail); return ESP_ERR_INVALID_RESPONSE; }
    uint8_t eocd[22]; memcpy(eocd, tail + end, 22);
    size_t eocd_offset = size - tail_len + end;
    free(tail);
    uint16_t count = le16(eocd + 10);
    size_t cd = le32(eocd + 16), cd_size = le32(eocd + 12);
    if (le16(eocd + 4) || le16(eocd + 6) || le16(eocd + 8) != count ||
        count > WR_ZIP_ENTRIES_MAX || cd > eocd_offset || cd_size > eocd_offset - cd)
        return ESP_ERR_INVALID_RESPONSE;
    uint8_t *scratch = WR_ALLOC(8192);
    if (!scratch) return ESP_ERR_NO_MEM;
    uint8_t *cd_buf = (cd_size && cd_size <= 256u * 1024u) ? WR_ALLOC(cd_size) : NULL;
    if (cd_buf && !archive_read_seq(f, &cur_pos, cd, cd_buf, cd_size)) {
        free(cd_buf); free(scratch); return ESP_FAIL;
    }
    uint8_t *in = scratch, *out = scratch + 4096;
    size_t pos = cd, cd_end = cd + cd_size, expanded = 0;
    esp_err_t err = ESP_OK;
    z_stream zs = {0};
    bool zs_init = false;
#if defined(ESP_PLATFORM)
    uint8_t dec_in11 = 0, dec_check = 0;
    uint16_t fail_flags = 0, fail_method = 0;
    unsigned fail_entry = 0;
    bool fail_mm = false;
    char fail_name[96] = "";
#endif
    for (unsigned entry = 0; entry < count && err == ESP_OK; ++entry) {
        uint8_t header_buf[46];
        const uint8_t *header = header_buf;
#if defined(ESP_PLATFORM)
        fail_entry = entry; fail_flags = fail_method = 0; fail_mm = false;
        dec_in11 = dec_check = 0; fail_name[0] = 0;
#endif
        if (pos > cd_end || cd_end - pos < sizeof(header_buf)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        if (cd_buf) {
            header = cd_buf + (pos - cd);
        } else if (!archive_read_seq(f, &cur_pos, pos, header_buf, sizeof(header_buf))) {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        if (le32(header) != UINT32_C(0x02014b50)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        uint16_t flags = le16(header + 8), method = le16(header + 10), name_len = le16(header + 28);
        uint32_t crc = le32(header + 16), compressed = le32(header + 20), plain = le32(header + 24);
        size_t local_pos = le32(header + 42);
        size_t record = 46u + name_len + le16(header + 30) + le16(header + 32);
#if defined(ESP_PLATFORM)
        fail_flags = flags; fail_method = method;
#endif
        char raw[512], name[512];
        if (record > cd_end - pos || !name_len || name_len >= sizeof(raw)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        if (cd_buf) {
            memcpy(raw, header + 46, name_len);
        } else if (!archive_read_seq(f, &cur_pos, pos + 46, raw, name_len)) {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        raw[name_len] = 0; pos += record;
        if (raw[name_len - 1] == '/') continue;
        unsigned kind = (le32(header + 38) >> 16) & 0170000u;
        if ((kind && kind != 0100000u) || !normalize_archive_path(raw, name_len, name, sizeof(name))) {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
#if defined(ESP_PLATFORM)
        snprintf(fail_name, sizeof(fail_name), "%.64s", name);
#endif
        if ((flags & 0x2040u) || (method != 0 && method != 8)) { err = ESP_ERR_NOT_SUPPORTED; break; }
        if (compressed > WR_ARCHIVE_ENTRY_MAX || plain > WR_ARCHIVE_ENTRY_MAX ||
            plain > 64u * 1024u * 1024u - expanded) { err = ESP_ERR_INVALID_SIZE; break; }
        expanded += plain;
        if (local_pos > cd || cd - local_pos < 30u + name_len ||
            !archive_read_seq(f, &cur_pos, local_pos, in, 30u + name_len) ||
            le32(in) != UINT32_C(0x04034b50) || le16(in + 6) != flags || le16(in + 8) != method ||
            le16(in + 26) != name_len || memcmp(in + 30, raw, name_len)) {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        size_t data = local_pos + 30u + name_len + le16(in + 28);
        if (data > cd || compressed > cd - data) {
            err = ESP_ERR_INVALID_RESPONSE; break;
        }
        bool hdr_mismatch = false;
        pk_keys_t pk;
        if (flags & 1u) {
            if (!password || !password_len || compressed < 12 || !archive_read_seq(f, &cur_pos, data, in, 12)) {
                err = ESP_ERR_INVALID_STATE; break;
            }
            pk_init(&pk, password, password_len);
            for (size_t i = 0; i < 12; ++i) { uint8_t b = in[i] ^ pk_decrypt_byte(&pk); pk_update(&pk, b); in[i] = b; }
            uint8_t check = flags & 8u ? (uint8_t)(le16(header + 12) >> 8) : (uint8_t)(crc >> 24);
            // Defer rejecting a mismatched check byte until deflate + full 32-bit CRC-32 decide validity.
            hdr_mismatch = (in[11] != check);
#if defined(ESP_PLATFORM)
            dec_in11 = in[11]; dec_check = check; fail_mm = hdr_mismatch;
#endif
            data += 12; compressed -= 12;
        }
        if (method == 8) {
            if (!zs_init) {
                zs.zalloc = wr_zalloc; zs.zfree = wr_zfree;
                if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) { err = ESP_ERR_NO_MEM; break; }
                zs_init = true;
            } else if (inflateReset(&zs) != Z_OK) {
                err = ESP_FAIL; break;
            }
        }
        size_t remaining = compressed, done = 0;
        uint32_t actual_crc = (uint32_t)crc32(0, NULL, 0);
        bool ended = false;
        while (remaining && err == ESP_OK) {
            size_t n = remaining < 4096 ? remaining : 4096;
            if (!archive_read_seq(f, &cur_pos, data, in, n)) { err = ESP_FAIL; break; }
            data += n; remaining -= n;
            if (flags & 1u) for (size_t i = 0; i < n; ++i) {
                uint8_t b = in[i] ^ pk_decrypt_byte(&pk); pk_update(&pk, b); in[i] = b;
            }
            if (!method) {
                if (n > plain - done) { err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_RESPONSE; break; }
                actual_crc = (uint32_t)crc32(actual_crc, in, (uInt)n);
                if (!sink(ctx, name, in, n, done, plain)) { err = ESP_ERR_INVALID_STATE; break; }
                done += n;
            } else {
                zs.next_in = in; zs.avail_in = (uInt)n;
                do {
                    zs.next_out = out; zs.avail_out = 4096;
                    uLong before = zs.total_in;
                    int rc = inflate(&zs, Z_NO_FLUSH);
                    size_t produced = 4096 - zs.avail_out;
                    // 输出恰好填满块后，zlib可在无新输入时返回BUF_ERROR；应续读，不能当损坏。
                    // After an exact output block, no-input BUF_ERROR means read the next input chunk.
                    if((rc==Z_BUF_ERROR||rc==Z_OK)&&!produced&&zs.total_in==before&&!zs.avail_in)break;
                    if (produced > plain - done || (rc != Z_OK && rc != Z_STREAM_END) ||
                        (!produced && zs.total_in == before && rc != Z_STREAM_END)) {
                        err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_RESPONSE; break;
                    }
                    actual_crc = (uint32_t)crc32(actual_crc, out, (uInt)produced);
                    if (produced && !sink(ctx, name, out, produced, done, plain)) { err = ESP_ERR_INVALID_STATE; break; }
                    done += produced;
                    if (rc == Z_STREAM_END) { ended = true; break; }
                } while (zs.avail_in || !zs.avail_out);
                if (ended && (remaining || zs.avail_in)) err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_RESPONSE;
                if (ended) break;
            }
        }
        if (err == ESP_OK && (done != plain || (method == 8 && !ended))) err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_RESPONSE;
        if (err == ESP_OK && actual_crc != crc) err = hdr_mismatch ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_CRC;
        if (err == ESP_OK && !plain && !sink(ctx, name, out, 0, 0, 0)) err = ESP_ERR_INVALID_STATE;
    }
    if (zs_init) inflateEnd(&zs);
#if defined(ESP_PLATFORM)
    if (err != ESP_OK) {
        ESP_LOGW("weread", "zip fail err=%d entry=%u/%u flags=0x%x m=%u mm=%u b11=%02x/%02x name=%.64s",
            (int)err, fail_entry, (unsigned)count, (unsigned)fail_flags, (unsigned)fail_method,
            (unsigned)fail_mm, (unsigned)dec_in11, (unsigned)dec_check, fail_name);
    }
#endif
    free(cd_buf);
    free(scratch);
    return err;
}

esp_err_t book_weread_unpack_tar_file(FILE *f, book_weread_archive_chunk_fn sink, void *ctx) {
    if (!f || !sink) return ESP_ERR_INVALID_ARG;
    size_t size, cur_pos = SIZE_MAX;
    if (!archive_size(f, &size, &cur_pos) || size < 512) return ESP_ERR_INVALID_SIZE;
    uint8_t *buf = WR_ALLOC(4096);
    if (!buf) return ESP_ERR_NO_MEM;
    esp_err_t err = ESP_OK;
    size_t pos = 0, entries = 0;
    while (size - pos >= 512 && err == ESP_OK) {
        if (!archive_read_seq(f, &cur_pos, pos, buf, 512)) { err = ESP_FAIL; break; }
        bool empty = true;
        for (size_t i = 0; i < 512; ++i) if (buf[i]) { empty = false; break; }
        if (empty) break;
        uint64_t crc, plain;
        unsigned sum = 0;
        for (size_t i = 0; i < 512; ++i) sum += i >= 148 && i < 156 ? ' ' : buf[i];
        if (!parse_tar_octal(buf + 148, 8, &crc) || crc != sum ||
            !parse_tar_octal(buf + 124, 12, &plain) || plain > WR_ARCHIVE_ENTRY_MAX ||
            ++entries > WR_ZIP_ENTRIES_MAX) { err = ESP_ERR_INVALID_RESPONSE; break; }
        size_t padded = ((size_t)plain + 511u) & ~(size_t)511u;
        pos += 512;
        if (padded > size - pos) { err = ESP_ERR_INVALID_RESPONSE; break; }
        char raw[260], name[512];
        size_t prefix = strnlen((const char *)buf + 345, 155), leaf = strnlen((const char *)buf, 100);
        size_t n = 0;
        if (prefix) { memcpy(raw, buf + 345, prefix); raw[prefix] = '/'; n = prefix + 1; }
        memcpy(raw + n, buf, leaf); n += leaf; raw[n] = 0;
        char type = (char)buf[156];
        if (type != '0' && type != 0 && type != '5') { err = ESP_ERR_NOT_SUPPORTED; break; }
        if (!normalize_archive_path(raw, n, name, sizeof(name))) { err = ESP_ERR_INVALID_RESPONSE; break; }
        if (type != '5') {
            size_t done = 0;
            do {
                n = plain - done < 4096 ? (size_t)plain - done : 4096;
                if (!archive_read_seq(f, &cur_pos, pos + done, buf, n)) { err = ESP_FAIL; break; }
                if (!sink(ctx, name, buf, n, done, (size_t)plain)) { err = ESP_ERR_INVALID_STATE; break; }
                done += n;
            } while (done < plain);
        }
        pos += padded;
    }
    free(buf);
    return err != ESP_OK ? err : entries ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/* ---- SHA-256 与 E-Ink 2.1.2 签名 / SHA-256 & E-Ink 2.1.2 Signing -------- */

static void hex_lower(const uint8_t *in, size_t len, char *out) {
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[in[i] >> 4];
        out[i * 2 + 1] = kHex[in[i] & 0xf];
    }
    out[len * 2] = 0;
}

#if defined(WR_PLATFORM_CRYPTO)
static bool sha256_raw(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint8_t empty = 0;
    size_t written = 0;
    const uint8_t *src = data ? data : (len == 0 ? &empty : NULL);
    if (!src) return false;
    return psa_crypto_init() == PSA_SUCCESS &&
           psa_hash_compute(PSA_ALG_SHA_256, src, len, out, 32, &written) == PSA_SUCCESS &&
           written == 32;
}
#else
static uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void sha256_transform(uint32_t state[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = be32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + k[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static bool sha256_raw(const uint8_t *data, size_t len, uint8_t out[32]) {
    if (!data && len) return false;
    uint32_t state[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u,
    };
    uint8_t buf[64];
    size_t pos = 0;
    while (pos + 64u <= len) {
        sha256_transform(state, data + pos);
        pos += 64u;
    }
    size_t rem = len - pos;
    memset(buf, 0, sizeof(buf));
    if (rem) memcpy(buf, data + pos, rem);
    buf[rem] = 0x80;
    if (rem >= 56u) {
        sha256_transform(state, buf);
        memset(buf, 0, sizeof(buf));
    }
    uint64_t bit_len = (uint64_t)len * 8u;
    for (int i = 0; i < 8; ++i) buf[56 + i] = (uint8_t)(bit_len >> ((7 - i) * 8));
    sha256_transform(state, buf);
    for (int i = 0; i < 8; ++i) {
        out[i * 4 + 0] = (uint8_t)(state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(state[i]);
    }
    return true;
}
#endif

bool book_weread_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]) {
    if (!out_hex) return false;
    uint8_t digest[32];
    if (!sha256_raw(data, len, digest)) return false;
    hex_lower(digest, sizeof(digest), out_hex);
    return true;
}

bool book_weread_eink_login_signature(int64_t timestamp_ms, const char *device_id,
                                      unsigned random_val, char out_sig[65]) {
    if (!device_id || !*device_id || !out_sig || timestamp_ms <= 0) return false;
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%" PRId64 "%s%u", timestamp_ms, device_id, random_val);
    if (n <= 0 || (size_t)n >= sizeof(buf)) return false;
    return book_weread_sha256_hex((const uint8_t *)buf, (size_t)n, out_sig);
}

static const uint8_t k_eink_remap[256] = {
    52,202,85,64,29,182,147,198,49,48,41,53,50,167,184,17,
    194,181,22,250,139,177,36,164,16,144,4,233,8,248,59,138,
    156,140,68,249,188,92,105,226,161,218,210,211,117,137,247,30,
    45,80,86,215,114,83,191,34,251,32,15,1,46,69,135,110,
    102,72,242,224,205,254,103,169,67,244,148,81,206,165,74,238,
    19,38,142,204,170,51,20,93,14,57,187,207,145,43,129,77,
    234,153,236,26,44,133,197,217,54,116,75,24,225,241,61,157,
    65,159,180,23,13,214,76,190,220,175,151,40,119,240,98,255,
    113,193,200,39,143,108,104,168,155,230,89,28,27,18,9,152,
    78,63,6,55,0,186,31,10,25,47,201,213,208,87,73,111,
    253,37,228,97,12,66,203,150,100,95,219,173,96,35,141,154,
    109,195,196,94,62,185,146,106,189,91,7,127,118,149,237,79,
    171,132,122,128,231,120,199,229,235,115,131,107,252,56,70,125,
    71,101,179,82,99,58,5,209,239,163,166,222,158,60,2,174,
    178,123,160,246,243,42,192,172,134,3,90,84,11,245,130,212,
    126,227,223,176,216,221,33,232,124,136,162,121,88,112,183,21,
};

typedef struct {
    uint8_t *data;
    size_t len;
    bool owned;
} eink_slice_t;

static int cmp_eink_slice(const void *a, const void *b) {
    const eink_slice_t *sa = (const eink_slice_t *)a;
    const eink_slice_t *sb = (const eink_slice_t *)b;
    size_t min_len = sa->len < sb->len ? sa->len : sb->len;
    int c = min_len ? memcmp(sa->data, sb->data, min_len) : 0;
    if (c != 0) return c;
    return sa->len < sb->len ? -1 : (sa->len > sb->len ? 1 : 0);
}

static void eink_rotate(const uint8_t *in, size_t len, uint8_t *out) {
    uint8_t checksum = 0;
    for (size_t i = 0; i < len; ++i) checksum ^= in[i];
    size_t offset = len ? ((size_t)(checksum % 11u) % len) : 0u;
    if (offset == 0u) {
        memcpy(out, in, len);
    } else {
        memcpy(out, in + (len - offset), offset);
        memcpy(out + offset, in, len - offset);
    }
}

bool book_weread_eink_sign(const char *const *parts, size_t part_count, char out_sig[65]) {
    if (!out_sig || part_count > 16u || (part_count && !parts)) return false;
    eink_slice_t slices[17];
    memset(slices, 0, sizeof(slices));
    slices[0].data = (uint8_t *)"5a6f1";
    slices[0].len = 5u;

    size_t total_len = 5u;
    bool ok = true;
    for (size_t i = 0; i < part_count; ++i) {
        if (!parts[i]) { ok = false; break; }
        size_t len = strlen(parts[i]);
        if (len > SIZE_MAX - total_len) { ok = false; break; }
        uint8_t *mapped = len ? WR_ALLOC(len) : NULL;
        if (len && !mapped) { ok = false; break; }
        for (size_t j = 0; j < len; ++j) mapped[j] = k_eink_remap[(uint8_t)parts[i][j]];
        slices[i + 1u].data = mapped;
        slices[i + 1u].len = len;
        slices[i + 1u].owned = true;
        total_len += len;
    }

    uint8_t *concat = ok ? WR_ALLOC(total_len) : NULL;
    uint8_t *rot0 = ok && concat ? WR_ALLOC(total_len) : NULL;
    if (!concat || !rot0) ok = false;

    if (ok) {
        qsort(slices, part_count + 1u, sizeof(eink_slice_t), cmp_eink_slice);
        size_t pos = 0;
        for (size_t i = 0; i < part_count + 1u; ++i) {
            if (slices[i].len) memcpy(concat + pos, slices[i].data, slices[i].len);
            pos += slices[i].len;
        }
        eink_rotate(concat, total_len, rot0);
        char h1[65];
        uint8_t h1_rot[64];
        ok = book_weread_sha256_hex(rot0, total_len, h1);
        if (ok) {
            eink_rotate((const uint8_t *)h1, 64u, h1_rot);
            ok = book_weread_sha256_hex(h1_rot, 64u, out_sig);
        }
    }

    free(rot0);
    free(concat);
    for (size_t i = 0u; i < part_count + 1u; ++i) {
        if (slices[i].owned) free(slices[i].data);
    }
    return ok;
}

typedef struct {
    int64_t start_of_hour;
    uint32_t reading_time;
} eink_hour_bucket_t;

static size_t build_hour_buckets(uint32_t reading_time, int64_t end_ts, int64_t now_ts,
                                 eink_hour_bucket_t buckets[25], uint32_t *out_total) {
    *out_total = 0;
    if (!reading_time) return 0;
    uint32_t dur = reading_time > WEREAD_EINK_MAX_UPLOAD_READING_TIME ? WEREAD_EINK_MAX_UPLOAD_READING_TIME : reading_time;
    int64_t end_at = (end_ts >= 1 && end_ts <= now_ts) ? end_ts : now_ts;
    int64_t at = end_at > (int64_t)dur ? (end_at - (int64_t)dur) : 1;
    uint32_t left = dur;
    size_t count = 0;
    while (left > 0u && count < 25u) {
        int64_t hour = at - (at % 3600);
        int64_t rem_in_hour = hour + 3600 - at;
        uint32_t sec = (uint32_t)left < (uint32_t)rem_in_hour ? left : (uint32_t)rem_in_hour;
        buckets[count].start_of_hour = hour;
        buckets[count].reading_time = sec;
        *out_total += sec;
        ++count;
        at += (int64_t)sec;
        left -= sec;
    }
    return count;
}

static bool json_escape(const char *in, char *out, size_t cap) {
    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p; ++p) {
        const char *rep = NULL;
        char esc[7];
        if (*p == '"') rep = "\\\"";
        else if (*p == '\\') rep = "\\\\";
        else if (*p == '\n') rep = "\\n";
        else if (*p == '\r') rep = "\\r";
        else if (*p == '\t') rep = "\\t";
        else if (*p < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", *p);
            rep = esc;
        }
        if (rep) {
            size_t rlen = strlen(rep);
            if (pos + rlen >= cap) return false;
            memcpy(out + pos, rep, rlen);
            pos += rlen;
        } else {
            if (pos + 1u >= cap) return false;
            out[pos++] = (char)*p;
        }
    }
    out[pos] = 0;
    return true;
}

static bool valid_zone(const char *z) {
    if (!z || strlen(z) != 6u) return false;
    if (z[0] != '+' && z[0] != '-') return false;
    if (z[3] != ':') return false;
    return isdigit((unsigned char)z[1]) && isdigit((unsigned char)z[2]) &&
           isdigit((unsigned char)z[4]) && isdigit((unsigned char)z[5]);
}

static bool build_single_book_json(const book_weread_eink_report_t *req, bool is_batch,
                                   char *out, size_t out_cap) {
    if (!req || !out || out_cap < 512u ||
        !req->vid || !*req->vid || !req->device_id || !*req->device_id ||
        !req->book_id || !*req->book_id || req->now_timestamp < 1 || req->now_timestamp > 4102444800LL) {
        return false;
    }
    if (!req->time_only && (!req->install_id || !*req->install_id)) return false;
    if (req->time_only && !req->reading_time) return false;

    const char *zone = (req->time_zone && *req->time_zone) ? req->time_zone : "+08:00";
    if (!valid_zone(zone)) return false;
    const char *guest = (req->guest_token && *req->guest_token) ? req->guest_token : WEREAD_EINK_DEFAULT_GUEST_TOKEN;
    unsigned rnd = req->random_val % 1000u;

    eink_hour_bucket_t buckets[25];
    uint32_t total_rt = 0;
    size_t bucket_count = build_hour_buckets(req->reading_time, req->end_timestamp, req->now_timestamp, buckets, &total_rt);
    if (req->time_only && !bucket_count) return false;

    const char *app_id = req->time_only ? "" : req->device_id;
    const char *install_id = req->time_only ? "" : req->install_id;

    // 拼接签名字串与 hours JSON。/ Build joined signature fields and hours JSON.
    char *joined = WR_ALLOC(2048u);
    char *hours_json = WR_ALLOC(2560u);
    if (!joined || !hours_json) {
        free(joined);
        free(hours_json);
        return false;
    }

    int jn = snprintf(joined, 2048u, "%s_%s_%s_%s_0_%s_%u_0",
                      req->vid, req->device_id, app_id, req->book_id, zone, (unsigned)total_rt);
    bool ok = jn > 0 && (size_t)jn < 2048u;
    size_t jpos = ok ? (size_t)jn : 0;

    hours_json[0] = '[';
    size_t hpos = 1u;
    for (size_t i = 0; ok && i < bucket_count; ++i) {
        int jw = snprintf(joined + jpos, 2048u - jpos, "_%" PRId64 "_%s_%u_0",
                          buckets[i].start_of_hour, zone, (unsigned)buckets[i].reading_time);
        int hw = snprintf(hours_json + hpos, 2560u - hpos,
                          "%s{\"startOfHour\":%" PRId64 ",\"timeZone\":\"%s\",\"readingTime\":%u,\"ttsTime\":0}",
                          i == 0 ? "" : ",", buckets[i].start_of_hour, zone, (unsigned)buckets[i].reading_time);
        if (jw <= 0 || jpos + (size_t)jw >= 2048u || hw <= 0 || hpos + (size_t)hw >= 2560u) {
            ok = false;
            break;
        }
        jpos += (size_t)jw;
        hpos += (size_t)hw;
    }
    if (ok && hpos + 2u <= 2560u) {
        hours_json[hpos++] = ']';
        hours_json[hpos] = 0;
    } else {
        ok = false;
    }

    char sig[65] = {0};
    if (ok) {
        char rnd_str[16], ts_str[32];
        snprintf(rnd_str, sizeof(rnd_str), "%u", rnd);
        snprintf(ts_str, sizeof(ts_str), "%" PRId64, req->now_timestamp);
        const char *sign_parts[4] = { guest, rnd_str, ts_str, joined };
        ok = book_weread_eink_sign(sign_parts, 4u, sig);
    }

    char dev_esc[96], inst_esc[96], bid_esc[128], sm_esc[512];
    if (ok) {
        ok = json_escape(req->device_id, dev_esc, sizeof(dev_esc)) &&
             json_escape(install_id, inst_esc, sizeof(inst_esc)) &&
             json_escape(req->book_id, bid_esc, sizeof(bid_esc)) &&
             json_escape(req->time_only ? "" : (req->summary ? req->summary : ""), sm_esc, sizeof(sm_esc));
    }

    if (ok) {
        int n = -1;
        if (req->time_only) {
            n = snprintf(out, out_cap,
                "{\"bookId\":\"%s\",\"bookVersion\":%u,\"appId\":\"\",\"deviceId\":\"%s\","
                "\"installId\":\"\",\"summary\":\"\",\"progress\":0,\"currentProgress\":0,"
                "\"autoTime\":0,\"isLecture\":0,\"isResendReadingInfo\":1,\"lectureTime\":0,"
                "\"lectureTextTime\":0,\"novalTime\":0,\"ttsTime\":0,\"finish\":false,"
                "\"risk\":0,\"readingTime\":%u,\"recordCreateTimeZone\":\"%s\","
                "\"timestamp\":%" PRId64 ",\"random\":%u,\"hours\":%s,\"signature\":\"%s\"}",
                bid_esc, (unsigned)req->book_version, dev_esc,
                (unsigned)total_rt, zone, req->now_timestamp, rnd, hours_json, sig);
        } else if (is_batch) {
            n = snprintf(out, out_cap,
                "{\"bookId\":\"%s\",\"bookVersion\":%u,\"hours\":%s,\"deviceId\":\"%s\","
                "\"installId\":\"%s\",\"appId\":\"%s\",\"chapterUid\":%u,\"chapterIdx\":%u,"
                "\"chapterOffset\":%u,\"summary\":\"%s\",\"readingTime\":%u,\"ttsTime\":0,"
                "\"lectureTime\":0,\"lectureTextTime\":0,\"novalTime\":0,\"autoTime\":0,"
                "\"isLecture\":0,\"risk\":0,\"isResendReadingInfo\":1,"
                "\"timestamp\":%" PRId64 ",\"random\":%u,\"recordCreateTimeZone\":\"%s\",\"signature\":\"%s\"}",
                bid_esc, (unsigned)req->book_version, hours_json, dev_esc,
                inst_esc, dev_esc, (unsigned)req->chapter_uid, (unsigned)req->chapter_idx,
                (unsigned)req->chapter_offset, sm_esc, (unsigned)total_rt,
                req->now_timestamp, rnd, zone, sig);
        } else {
            n = snprintf(out, out_cap,
                "{\"bookId\":\"%s\",\"bookVersion\":%u,\"hours\":%s,\"deviceId\":\"%s\","
                "\"installId\":\"%s\",\"appId\":\"%s\",\"chapterUid\":%u,\"chapterIdx\":%u,"
                "\"chapterOffset\":%u,\"summary\":\"%s\",\"readingTime\":%u,\"ttsTime\":0,"
                "\"lectureTime\":0,\"lectureTextTime\":0,\"novalTime\":0,\"autoTime\":0,"
                "\"isLecture\":0,\"risk\":0,\"reviewId\":\"\",\"voiceType\":-1,"
                "\"chapterProgress\":0,\"wordCount\":0,\"isStoryFeed\":0,"
                "\"timestamp\":%" PRId64 ",\"random\":%u,\"recordCreateTimeZone\":\"%s\",\"signature\":\"%s\"}",
                bid_esc, (unsigned)req->book_version, hours_json, dev_esc,
                inst_esc, dev_esc, (unsigned)req->chapter_uid, (unsigned)req->chapter_idx,
                (unsigned)req->chapter_offset, sm_esc, (unsigned)total_rt,
                req->now_timestamp, rnd, zone, sig);
        }
        ok = n > 0 && (size_t)n < out_cap;
    }

    free(joined);
    free(hours_json);
    return ok;
}

bool book_weread_build_eink_read_body(const book_weread_eink_report_t *req,
                                      char *out, size_t out_cap) {
    return build_single_book_json(req, false, out, out_cap);
}

bool book_weread_build_eink_batch_body(const book_weread_eink_report_t *req,
                                       char *out, size_t out_cap) {
    if (!req || !out || out_cap < 512u || !req->config_token || !*req->config_token) return false;
    char *book_json = WR_ALLOC(out_cap);
    if (!book_json) return false;
    bool ok = build_single_book_json(req, true, book_json, out_cap);
    if (ok) {
        int64_t ts_ms = req->now_timestamp * 1000LL;
        unsigned outer_rnd = req->outer_random % 1000u;
        char outer_raw[256];
        char outer_sig[65];
        int rn = snprintf(outer_raw, sizeof(outer_raw), "%" PRId64 "%s%u", ts_ms, req->config_token, outer_rnd);
        ok = rn > 0 && (size_t)rn < sizeof(outer_raw) &&
             book_weread_sha256_hex((const uint8_t *)outer_raw, (size_t)rn, outer_sig);
        if (ok) {
            int n = snprintf(out, out_cap,
                             "{\"books\":[%s],\"timestamp\":%" PRId64 ",\"random\":%u,\"signature\":\"%s\"}",
                             book_json, ts_ms, outer_rnd, outer_sig);
            ok = n > 0 && (size_t)n < out_cap;
        }
    }
    free(book_json);
    return ok;
}
