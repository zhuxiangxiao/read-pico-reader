/* SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: Apache-2.0
 * WeRead authentication, QR login state machine, and persistence.
 */
#pragma once

#include "weread_types.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the WeRead authentication subsystem and session storage.
 *
 * If storage_root is NULL or empty, inspects WEREAD_STORAGE_ROOT environment
 * variable, falling back to WEREAD_STORAGE_ROOT_DEFAULT ("/sdcard/.kiikoread/weread").
 * Ensures directories exist, loads any existing session from auth.json, and
 * generates/restores the device ID.
 *
 * @param storage_root Base storage directory path, or NULL for default.
 * @return ESP_OK on success, or an error code.
 */
esp_err_t weread_auth_init(const char *storage_root);

/**
 * @brief Retrieve the active storage root directory path.
 *
 * @return const char* Pointer to storage root string.
 */
const char *weread_auth_get_storage_root(void);

/**
 * @brief Retrieve the persistent device ID (e.g. "eink334691225...").
 *
 * @return const char* Device ID string.
 */
const char *weread_auth_get_device_id(void);
const char *weread_auth_get_legacy_device_id(void);
void weread_auth_clear_legacy_device_id(void);

/**
 * @brief Retrieve the persistent install ID (e.g. "eink31...").
 *
 * @return const char* Install ID string.
 */
const char *weread_auth_get_install_id(void);

/**
 * @brief Retrieve the device model/brand name ("BOOX").
 *
 * @return const char* Device name string.
 */
const char *weread_auth_get_device_name(void);

/**
 * @brief Start a new WeChat SDK QR code login session.
 *
 * Calls GET /wxticket?nonceStr=weread and GET open.weixin.qq.com/connect/sdk/qrconnect,
 * returning UUID and https://open.weixin.qq.com/connect/confirm?uuid=<uuid>.
 *
 * @param out_uid Buffer to receive temporary session UUID.
 * @param uid_cap Capacity of out_uid buffer.
 * @param out_qr_url Buffer to receive full QR code URL for rendering.
 * @param qr_url_cap Capacity of out_qr_url buffer.
 * @return ESP_OK on success, or an error code.
 */
esp_err_t weread_auth_start_qr_login(char *out_uid, size_t uid_cap, char *out_qr_url, size_t qr_url_cap);

/**
 * @brief Poll WeChat QR scan confirmation status.
 *
 * Calls GET long.open.weixin.qq.com/connect/l/qrconnect?f=json&uuid=<uid>[&last=...].
 * Decodes status into out_state. When CONFIRMED, populates out_code with wx_code.
 *
 * @param uid The session UUID obtained from start_qr_login.
 * @param out_state Pointer to receive decoded QR state.
 * @param out_code Buffer to receive authorization code upon confirmation.
 * @param code_cap Capacity of out_code buffer.
 * @return ESP_OK on communication success, or an error code.
 */
esp_err_t weread_auth_poll_qr_login(const char *uid, weread_qr_state_t *out_state, char *out_code, size_t code_cap);

/**
 * @brief Exchange WeChat QR confirmation code for persistent E-Ink 2.1.2 tokens.
 *
 * Calls signed POST /login with deviceType=3 and installId.
 * Updates internal session state and atomically saves to auth.json.
 *
 * @param code Authorization code.
 * @param out_session Optional pointer to receive established session struct.
 * @return ESP_OK on success, or an error code.
 */
esp_err_t weread_auth_exchange_code(const char *code, weread_auth_session_t *out_session);

/**
 * @brief Automatically renew an expired session using the refresh token.
 *
 * Calls signed POST /login with deviceType=3 and refreshToken.
 * Updates internal session state and saves updated session to auth.json.
 *
 * @param session Pointer to session to renew (if NULL, renews current active session).
 * @return ESP_OK on successful renewal, or error code.
 */
esp_err_t weread_auth_renew_session(weread_auth_session_t *session);

/**
 * @brief Atomically save session credentials to disk (auth.json via auth.json.tmp).
 *
 * @param session Pointer to session to save.
 * @return ESP_OK on success, or error code.
 */
esp_err_t weread_auth_save_session(const weread_auth_session_t *session);

/**
 * @brief Load session credentials from disk (auth.json).
 *
 * @param out_session Pointer to struct to receive loaded session data.
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if file missing, or error code.
 */
esp_err_t weread_auth_load_session(weread_auth_session_t *out_session);

/**
 * @brief Log out and completely wipe all session credentials.
 *
 * Securely zeroes in-memory credentials using explicit zeroing and unlinks auth.json.
 *
 * @return ESP_OK on success, or error code.
 */
esp_err_t weread_auth_clear_session(void);
/// 拔卡只擦除RAM，不访问已失效的卡。/ Media loss wipes RAM without touching invalid storage.
void weread_auth_forget_session(void);

/**
 * @brief Transition the active session into expired read-only mode on passive -2013 revocation.
 *
 * Scrubs access_token, refresh_token, skey, pending auth, and login cookies,
 * retains read-only owner metadata (vid, device_id, device_name, user_name, avatar_url, updated_at),
 * persists auth.json with "expired": true, and removes auth.json.previous.
 *
 * @return ESP_OK on success, or error code.
 */
esp_err_t weread_auth_mark_expired(void);

/**
 * @brief Check whether an authenticated session is currently loaded and active in memory.
 *
 * @return true if authenticated, false otherwise.
 */
bool weread_auth_is_authenticated(void);

/**
 * @brief Check whether the session is in passive -2013 expired read-only mode.
 *
 * @return true if expired read-only owner metadata is loaded, false otherwise.
 */
bool weread_auth_is_expired(void);

/**
 * @brief Retrieve the active or expired read-only owner vid, or NULL when logged out.
 *
 * @return const char* Owner vid string, or NULL if no owner exists.
 */
const char *weread_auth_owner_vid(void);

/**
 * @brief Get a read-only pointer to the active session or expired read-only owner session.
 *
 * Returns a session with empty tokens when expired read-only mode is active, or NULL if
 * no owner exists. Network callers must check weread_auth_is_authenticated().
 *
 * @return const weread_auth_session_t* Pointer to session, or NULL if no owner exists.
 */
const weread_auth_session_t *weread_auth_get_current_session(void);

/**
 * @brief Securely zero memory buffer to eliminate sensitive credential residue.
 *
 * @param ptr Pointer to memory.
 * @param len Length in bytes.
 */
void weread_secure_zero(void *ptr, size_t len);

#ifdef __cplusplus
}
#endif
