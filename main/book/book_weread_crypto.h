/*
 * SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 *
 * 中文：微信读书传输加解密、归档解包（ZipCrypto ZIP / USTAR TAR）与 E-Ink 2.1.2 签名。
 * English: WeRead transport decryption, archive unpacking (ZipCrypto ZIP / USTAR TAR),
 *          and E-Ink 2.1.2 protocol signing.
 */
#pragma once
#include <stdio.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifndef ESP_ERR_INVALID_STATE
#define ESP_ERR_INVALID_STATE 0x103
#endif
#ifndef ESP_ERR_INVALID_RESPONSE
#define ESP_ERR_INVALID_RESPONSE 0x108
#endif
#ifndef ESP_ERR_INVALID_CRC
#define ESP_ERR_INVALID_CRC 0x109
#endif

#ifdef __cplusplus
extern "C" {
#endif

/// Base64 解码（兼容标准与 URL 安全字符集，忽略空白）。
/// Decode base64 (standard or URL-safe alphabet, ignoring ASCII whitespace).
bool book_weread_base64_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len);

/// 使用单个密钥（vid 或 wr_skey）通过 AES-128-CBC 解密 HTTP `encryptkey`。
/// Decrypt HTTP `encryptkey` (hex or base64) with one secret via AES-128-CBC + PKCS#7 unpadding.
bool book_weread_decrypt_encrypt_key(const char *encrypt_key, const char *secret,
                                     uint8_t *out, size_t out_cap, size_t *out_len);

/// 依次尝试候选密钥解密 `encryptkey`，直到 PKCS#7 校验通过。
/// Try candidate secrets in order until PKCS#7 unpadding succeeds.
bool book_weread_decrypt_encrypt_key_candidates(const char *encrypt_key,
                                                const char *const *secrets, size_t secret_count,
                                                uint8_t *out, size_t out_cap, size_t *out_len);

/// 原地执行 GilbertVernam 流解密。/ Apply GilbertVernam XOR stream decryption in place.
void book_weread_gilbert_vernam(uint8_t *data, size_t len,
                                const uint8_t *key, size_t key_len, size_t start);

/// 若为 QDataStream 信封格式则解包；返回 true 表示匹配且 *out 由调用方 free。
/// Unwrap a QDataStream envelope if present; true means matched and caller owns *out.
bool book_weread_unwrap_envelope(const uint8_t *blob, size_t len,
                                 const char *secret,
                                 const uint8_t *fallback_key, size_t fallback_len,
                                 uint8_t **out, size_t *out_len);

/// 归档条目回调：name 为规范化相对路径，data 仅在回调期间有效；返回 false 中止解包。
/// Archive entry callback: normalized relative path and borrowed bytes; false aborts unpacking.
typedef bool (*book_weread_archive_entry_fn)(void *ctx, const char *name,
                                             const uint8_t *data, size_t size);

/// 解包 ZIP 归档（支持传统 PKWARE ZipCrypto 加密、Deflate/Stored 与 CRC32 校验）。
/// Unpack a ZIP archive (supports PKWARE ZipCrypto, Deflate/Stored, and CRC32 verification).
esp_err_t book_weread_unpack_zip(const uint8_t *payload, size_t len,
                                 const uint8_t *password, size_t password_len,
                                 book_weread_archive_entry_fn on_entry, void *ctx);

/// 解包 USTAR TAR 归档。/ Unpack a USTAR TAR archive.
esp_err_t book_weread_unpack_tar(const uint8_t *payload, size_t len,
                                 book_weread_archive_entry_fn on_entry, void *ctx);

/// 文件归档按 4 KiB 解密/解压；回调只能写暂存区，整体成功后才能发布。
/// Stream file archives in 4 KiB chunks; callbacks write staging only, published after complete success.
typedef bool (*book_weread_archive_chunk_fn)(void *ctx, const char *name,
    const uint8_t *bytes, size_t len, size_t offset, size_t total);
esp_err_t book_weread_unpack_zip_file(FILE *archive, const uint8_t *password, size_t password_len,
                                     book_weread_archive_chunk_fn sink, void *ctx);
esp_err_t book_weread_unpack_tar_file(FILE *archive, book_weread_archive_chunk_fn sink, void *ctx);

#define WEREAD_EINK_DEFAULT_GUEST_TOKEN "5ecdcfd7f"
#define WEREAD_EINK_MAX_UPLOAD_READING_TIME 86400u

typedef struct {
    const char *vid;
    const char *device_id;
    const char *install_id;
    const char *book_id;
    uint32_t book_version;
    uint32_t chapter_uid;
    uint32_t chapter_idx;
    uint32_t chapter_offset;
    const char *summary;
    uint32_t reading_time;
    int64_t end_timestamp;
    int64_t now_timestamp;
    unsigned random_val;
    unsigned outer_random;
    const char *guest_token;
    const char *config_token;
    const char *time_zone;
    bool time_only;
} book_weread_eink_report_t;

/// 计算 SHA-256 小写十六进制摘要。/ Compute lowercase hex SHA-256 digest.
bool book_weread_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

/// 生成 E-Ink 2.1.2 `/login` 请求签名: sha256("<timestamp_ms><deviceId><random>")。
/// Compute E-Ink 2.1.2 `/login` signature: sha256("<timestamp_ms><deviceId><random>").
bool book_weread_eink_login_signature(int64_t timestamp_ms, const char *device_id,
                                      unsigned random_val, char out_sig[65]);

/// 执行 E-Ink 2.1.2 报告签名变换（REMAP + "5a6f1" + 排序 + rotate + 双 SHA-256）。
/// Compute the E-Ink 2.1.2 report signature (REMAP + "5a6f1" + byte sort + rotate + double SHA-256).
bool book_weread_eink_sign(const char *const *parts, size_t part_count, char out_sig[65]);

/// 生成 E-Ink 2.1.2 `POST /book/read` 已签名 JSON 请求体。
/// Build the signed JSON payload for E-Ink 2.1.2 `POST /book/read`.
bool book_weread_build_eink_read_body(const book_weread_eink_report_t *req,
                                      char *out, size_t out_cap);

/// 生成 E-Ink 2.1.2 `POST /book/batchUploadProgress` 已签名 JSON 请求体（离线位置补报或纯时长）。
/// Build the signed JSON payload for E-Ink 2.1.2 `POST /book/batchUploadProgress`.
bool book_weread_build_eink_batch_body(const book_weread_eink_report_t *req,
                                       char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
