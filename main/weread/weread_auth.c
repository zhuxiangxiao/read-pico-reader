/* SPDX-FileCopyrightText: 2026 kiikoread
 * SPDX-License-Identifier: Apache-2.0
 * WeRead E-Ink 2.1.2 authentication, WeChat SDK QR login state machine, and persistence.
 */
// 网络和缓存按体积优化，保留双板原应用分区。/ Optimize network/cache code for size within the original app slots.
#if defined(ESP_PLATFORM) && defined(__GNUC__) && !defined(__clang__) && !(defined(KIIKO_BOARD_METALIO47) && KIIKO_BOARD_METALIO47)
#pragma GCC optimize ("Os")
#endif
#include "weread_auth.h"
#include "weread_client.h"
#include "weread_store.h"
#include "book_weread_crypto.h"
#include "cJSON.h"
#include "esp_log.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(ESP_PLATFORM)
#include "esp_random.h"
#endif

static char s_storage_root[256] = WEREAD_STORAGE_ROOT_DEFAULT;
static WR_EXT_BSS char s_device_id[WEREAD_DEVICE_ID_MAX_LEN];
static WR_EXT_BSS char s_legacy_device_id[WEREAD_DEVICE_ID_MAX_LEN];
static WR_EXT_BSS char s_install_id[WEREAD_DEVICE_ID_MAX_LEN];
static char s_device_name[WEREAD_DEVICE_NAME_MAX_LEN] = WEREAD_EINK_DEVICE_NAME;

static WR_EXT_BSS weread_auth_session_t s_current_session;
static bool s_authenticated = false;
static bool s_renew_in_progress = false;
static bool s_expired = false;

static int s_qr_last_code = 0;
static bool s_qr_scanned = false;
static char s_qr_uid[WEREAD_UID_MAX_LEN] = "";

static bool credential(const char *text, size_t cap, bool required);

void weread_secure_zero(void *ptr, size_t len) {
    if (!ptr || len == 0) {
        return;
    }
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

static void fill_random_bytes(uint8_t *buf, size_t len) {
#if defined(ESP_PLATFORM)
    esp_fill_random(buf, len);
#else
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < len) {
            ssize_t r = read(fd, buf + got, len - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
    if (got < len) {
        static unsigned seed = 0x51a7b3c9u;
        seed ^= (unsigned)time(NULL) ^ (unsigned)getpid();
        while (got < len) {
            seed = seed * 1664525u + 1013904223u;
            buf[got++] = (uint8_t)(seed >> 24);
        }
    }
#endif
}

static unsigned random_range(unsigned lo, unsigned hi) {
    uint32_t v = 0;
    fill_random_bytes((uint8_t *)&v, sizeof(v));
    return lo + (unsigned)(v % (hi - lo + 1u));
}

static void generate_digits(char *out, size_t count, bool first_max_8) {
    uint8_t raw[32];
    fill_random_bytes(raw, count <= sizeof(raw) ? count : sizeof(raw));
    for (size_t i = 0; i < count; ++i) {
        unsigned mod = (i == 0 && first_max_8) ? 9u : 10u;
        out[i] = (char)('0' + (raw[i % sizeof(raw)] % mod));
    }
    out[count] = '\0';
}

static bool all_digits_len(const char *s, size_t len) {
    if (!s || strlen(s) != len) return false;
    for (size_t i = 0; i < len; ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

static bool valid_boox_device_id(const char *id) {
    return id && !strncmp(id, "eink334691225", 13) && all_digits_len(id + 4, 28) && id[13] <= '8';
}

static bool valid_boox_install_id(const char *id) {
    return id && !strncmp(id, "eink31", 6) && all_digits_len(id + 4, 28) && id[6] <= '8';
}

static void ensure_dir_recursive(const char *dir) {
    if (!dir || dir[0] == '\0') {
        return;
    }
    char tmp[256];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) {
        return;
    }
    memcpy(tmp, dir, len + 1);

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                // Ignore failure if intermediate directory exists
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        // Ignore failure if directory exists
    }
}

static void generate_device_id(char *out_id, size_t cap) {
    if (cap < 33) return;
    memcpy(out_id, "eink334691225", 13);
    generate_digits(out_id + 13, 19, true);
}

static void generate_install_id(char *out_id, size_t cap) {
    if (cap < 33) return;
    memcpy(out_id, "eink31", 6);
    generate_digits(out_id + 6, 26, true);
}

static bool valid_legacy_device_id(const char *id) {
    if (!id || strlen(id) != 40u || strncmp(id, "eink", 4)) return false;
    for (size_t i = 4u; i < 40u; ++i) {
        if (i == 12u || i == 17u || i == 22u || i == 27u) {
            if (id[i] != '-') return false;
        } else if (!isxdigit((unsigned char)id[i])) {
            return false;
        }
    }
    return true;
}

static bool read_id_leaf_exact(const char *path, char *dst, size_t cap, bool (*validate_fn)(const char *)) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char buf[128] = {0};
    bool ok = false;
    if (fgets(buf, sizeof(buf), f)) {
        char *nl = strpbrk(buf, "\r\n");
        if (nl) *nl = '\0';
        if (validate_fn(buf) && strlen(buf) < cap) {
            memcpy(dst, buf, strlen(buf) + 1);
            ok = true;
        }
    }
    fclose(f);
    return ok;
}

static bool read_id_leaf(const char *leaf, char *dst, size_t cap, bool (*validate_fn)(const char *)) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", s_storage_root, leaf);
    dst[0] = '\0';
    if (read_id_leaf_exact(path, dst, cap, validate_fn)) return true;
    char prev[528];
    if (snprintf(prev, sizeof(prev), "%s.previous", path) < (int)sizeof(prev) &&
        read_id_leaf_exact(prev, dst, cap, validate_fn)) {
        return true;
    }
    dst[0] = '\0';
    return false;
}

static bool write_id_leaf(const char *leaf, const char *val) {
    char path[512];
    if (snprintf(path, sizeof(path), "%s/%s", s_storage_root, leaf) >= (int)sizeof(path)) return false;
    esp_err_t err = wr_write_bytes(path, val, strlen(val));
#if !defined(ESP_PLATFORM)
    if (err == ESP_OK && chmod(path, 0600)) err = ESP_FAIL;
#endif
    return err == ESP_OK;
}

static void load_or_generate_id(const char *leaf, char *dst, size_t cap,
                                bool (*validate_fn)(const char *),
                                void (*gen_fn)(char *, size_t)) {
    if (!read_id_leaf(leaf, dst, cap, validate_fn)) {
        gen_fn(dst, cap);
        (void)write_id_leaf(leaf, dst);
    }
}

static void load_or_generate_device_id(void) {
    char dev_path[512], prev_path[528];
    bool have_paths = snprintf(dev_path, sizeof(dev_path), "%s/device_id", s_storage_root) < (int)sizeof(dev_path) &&
                      snprintf(prev_path, sizeof(prev_path), "%s.previous", dev_path) < (int)sizeof(prev_path);
    bool legacy_ok = read_id_leaf("device_id.legacy", s_legacy_device_id, sizeof(s_legacy_device_id), valid_legacy_device_id);
    bool boox_ok = read_id_leaf("device_id", s_device_id, sizeof(s_device_id), valid_boox_device_id);
    if (!legacy_ok && have_paths) {
        bool found_legacy = read_id_leaf_exact(dev_path, s_legacy_device_id, sizeof(s_legacy_device_id), valid_legacy_device_id);
        if (!found_legacy && !boox_ok) {
            // Recover interrupted legacy migration only when no valid BOOX device_id exists on disk.
            found_legacy = read_id_leaf_exact(prev_path, s_legacy_device_id, sizeof(s_legacy_device_id), valid_legacy_device_id);
        }
        if (found_legacy && !write_id_leaf("device_id.legacy", s_legacy_device_id)) {
            if (!boox_ok) {
                generate_device_id(s_device_id, sizeof(s_device_id));
            }
            return;
        }
    }
    if (!boox_ok) {
        generate_device_id(s_device_id, sizeof(s_device_id));
        (void)write_id_leaf("device_id", s_device_id);
    }
}

static void load_or_generate_install_id(void) {
    load_or_generate_id("install_id", s_install_id, sizeof(s_install_id), valid_boox_install_id, generate_install_id);
}

esp_err_t weread_auth_init(const char *storage_root) { WR_GUARD;
    if (storage_root && storage_root[0] != '\0') {
        snprintf(s_storage_root, sizeof(s_storage_root), "%s", storage_root);
    } else {
        const char *env_root = getenv("WEREAD_STORAGE_ROOT");
        if (env_root && env_root[0] != '\0') {
            snprintf(s_storage_root, sizeof(s_storage_root), "%s", env_root);
        } else {
            snprintf(s_storage_root, sizeof(s_storage_root), "%s", WEREAD_STORAGE_ROOT_DEFAULT);
        }
    }

    s_device_id[0] = '\0';
    s_legacy_device_id[0] = '\0';
    s_install_id[0] = '\0';
    s_qr_last_code = 0;
    s_qr_scanned = false;
    s_qr_uid[0] = '\0';
    ensure_dir_recursive(s_storage_root);
    load_or_generate_device_id();
    load_or_generate_install_id();

    weread_secure_zero(&s_current_session, sizeof(s_current_session));
    s_authenticated = false;
    s_expired = false;

    weread_auth_session_t loaded;
    memset(&loaded, 0, sizeof(loaded));
    if (weread_auth_load_session(&loaded) == ESP_OK) {
        memcpy(&s_current_session, &loaded, sizeof(s_current_session));
        s_authenticated = true;
        s_expired = false;
    }
    weread_secure_zero(&loaded, sizeof(loaded));

    return ESP_OK;
}

const char *weread_auth_get_storage_root(void) {
    return s_storage_root;
}

const char *weread_auth_get_device_id(void) {
    if (s_device_id[0] == '\0') {
        load_or_generate_device_id();
    }
    return s_device_id;
}

const char *weread_auth_get_legacy_device_id(void) {
    return s_legacy_device_id;
}

void weread_auth_clear_legacy_device_id(void) { WR_GUARD;
    s_legacy_device_id[0] = '\0';
    char path[512], prev[528], stale[64];
    if (snprintf(path, sizeof(path), "%s/device_id.legacy", s_storage_root) < (int)sizeof(path)) {
        (void)unlink(path);
        if (snprintf(prev, sizeof(prev), "%s.previous", path) < (int)sizeof(prev)) (void)unlink(prev);
    }
    if (snprintf(prev, sizeof(prev), "%s/device_id.previous", s_storage_root) < (int)sizeof(prev) &&
        read_id_leaf_exact(prev, stale, sizeof(stale), valid_legacy_device_id)) {
        (void)unlink(prev);
    }
}

const char *weread_auth_get_install_id(void) {
    if (s_install_id[0] == '\0') {
        load_or_generate_install_id();
    }
    return s_install_id;
}

const char *weread_auth_get_device_name(void) {
    return s_device_name;
}

static bool json_int_checked(const cJSON *item, int *out) {
    if (!cJSON_IsNumber(item)) return false;
    double v = item->valuedouble;
    if (!isfinite(v) || v < (double)INT_MIN || v > (double)INT_MAX) return false;
    *out = (int)v;
    return true;
}

static int json_error_code(const cJSON *root) {
    if (!root) return 0;
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    if (!code) code = cJSON_GetObjectItemCaseSensitive(root, "errCode");
    if (!code) code = cJSON_GetObjectItemCaseSensitive(root, "ret");
    int parsed = 0;
    if (!cJSON_IsNumber(code)) return 0;
    return json_int_checked(code, &parsed) ? parsed : -1;
}

static bool is_revocation_errcode(int code) {
    return code == WEREAD_AUTH_ERRCODE_TOKEN_INVALID ||
           code == WEREAD_AUTH_ERRCODE_EXPIRED ||
           code == WEREAD_AUTH_ERRCODE_LOGIN_EXPIRED;
}

static bool is_rate_limit_err(int status, int code) {
    return status == 429 ||
           code == WEREAD_ERR_CODE_RATE_LIMIT_1 ||
           code == WEREAD_ERR_CODE_RATE_LIMIT_2;
}

static cJSON *auth_alias(const cJSON *root, const char *const *keys) {
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *user = cJSON_GetObjectItemCaseSensitive(root, "user");
    for (unsigned i = 0; keys[i]; ++i) {
        cJSON *v = user ? cJSON_GetObjectItemCaseSensitive(user, keys[i]) : NULL;
        if (!v && data) v = cJSON_GetObjectItemCaseSensitive(data, keys[i]);
        if (!v) v = cJSON_GetObjectItemCaseSensitive(root, keys[i]);
        if (v) return v;
    }
    return NULL;
}

esp_err_t weread_auth_start_qr_login(char *out_uid, size_t uid_cap, char *out_qr_url, size_t qr_url_cap) { WR_GUARD;
    if (!out_uid || uid_cap == 0 || !out_qr_url || qr_url_cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    out_uid[0] = '\0';
    out_qr_url[0] = '\0';
    s_qr_last_code = 0;
    s_qr_scanned = false;
    s_qr_uid[0] = '\0';

    // Step 1: GET /wxticket?nonceStr=weread
    char url[768];
    int un = snprintf(url, sizeof(url), "%s/wxticket?nonceStr=weread", weread_client_get_base_url());
    if (un < 0 || (size_t)un >= sizeof(url)) return ESP_ERR_INVALID_SIZE;

    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "GET", NULL, NULL, &resp, &resp_len, &status);
    if (err != ESP_OK || !resp || status != 200) {
        ESP_LOGW("weread", "qr wxticket failed err=%d status=%d", (int)err, status);
        free(resp);
        if (err == ESP_OK && status == 429) return ESP_ERR_TIMEOUT;
        return err != ESP_OK && err != ESP_FAIL ? err : ESP_FAIL;
    }

    cJSON *ticket = wr_parse_json(resp, resp_len + 1);
    free(resp);
    resp = NULL;
    if (!ticket) {
        esp_err_t je = wr_memory_failed() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW("weread", "qr wxticket json parse failed bytes=%u err=%d", (unsigned)resp_len, (int)je);
        return je;
    }

    const cJSON *tec_item = cJSON_GetObjectItemCaseSensitive(ticket, "errcode");
    if (!tec_item) tec_item = cJSON_GetObjectItemCaseSensitive(ticket, "errCode");
    if (!tec_item) tec_item = cJSON_GetObjectItemCaseSensitive(ticket, "ret");
    int tec = 0;
    if (cJSON_IsNumber(tec_item)) {
        if (!json_int_checked(tec_item, &tec)) {
            ESP_LOGW("weread", "qr wxticket errcode out of range");
            cJSON_Delete(ticket);
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (tec != 0) {
            ESP_LOGW("weread", "qr wxticket rejected errcode=%d", tec);
            cJSON_Delete(ticket);
            return is_rate_limit_err(status, tec) ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE;
        }
    }

    const char *sig = wr_string(ticket, "signature");
    const cJSON *ts_item = cJSON_GetObjectItemCaseSensitive(ticket, "timeStamp");
    char ts_str[32] = "";
    if (cJSON_IsString(ts_item) && ts_item->valuestring) {
        wr_copy(ts_str, sizeof(ts_str), ts_item->valuestring);
    } else if (cJSON_IsNumber(ts_item) && ts_item->valuedouble > 0) {
        snprintf(ts_str, sizeof(ts_str), "%.0f", ts_item->valuedouble);
    }
    if (!sig || !*sig || !ts_str[0]) {
        ESP_LOGW("weread", "qr wxticket missing fields sig=%d ts=%d",
                 (int)(sig && *sig), (int)(ts_str[0] != '\0'));
        cJSON_Delete(ticket);
        return ESP_ERR_INVALID_RESPONSE;
    }

    char enc_ts[64], enc_sig[256];
    bool enc_ok = weread_client_url_encode(ts_str, enc_ts, sizeof(enc_ts)) &&
                  weread_client_url_encode(sig, enc_sig, sizeof(enc_sig));
    cJSON_Delete(ticket);
    if (!enc_ok) return ESP_ERR_INVALID_SIZE;

    // Step 2: GET open.weixin.qq.com/connect/sdk/qrconnect
    un = snprintf(url, sizeof(url),
                  "%s/connect/sdk/qrconnect?appid=%s&noncestr=weread&timestamp=%s"
                  "&scope=snsapi_userinfo%%2Csnsapi_timeline%%2Csnsapi_friend&signature=%s",
                  weread_client_get_wx_open_base_url(), WEREAD_WX_APPID, enc_ts, enc_sig);
    if (un < 0 || (size_t)un >= sizeof(url)) return ESP_ERR_INVALID_SIZE;

    resp_len = 0;
    status = 0;
    err = weread_client_request(url, "GET", NULL, NULL, &resp, &resp_len, &status);
    if (err != ESP_OK || !resp || status != 200) {
        ESP_LOGW("weread", "qr qrconnect failed err=%d status=%d", (int)err, status);
        free(resp);
        if (err == ESP_OK && status == 429) return ESP_ERR_TIMEOUT;
        return err != ESP_OK && err != ESP_FAIL ? err : ESP_FAIL;
    }

    cJSON *qr = wr_parse_json(resp, resp_len + 1);
    free(resp);
    if (!qr) {
        esp_err_t je = wr_memory_failed() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW("weread", "qr qrconnect json parse failed bytes=%u err=%d", (unsigned)resp_len, (int)je);
        return je;
    }

    const cJSON *ec = cJSON_GetObjectItemCaseSensitive(qr, "errcode");
    const char *uuid = wr_string(qr, "uuid");
    int ec_val = 0;
    if ((ec && (!json_int_checked(ec, &ec_val) || ec_val != 0)) ||
        !uuid || !credential(uuid, WEREAD_UID_MAX_LEN, true)) {
        ESP_LOGW("weread", "qr qrconnect rejected errcode=%d has_uuid=%d",
                 (ec && json_int_checked(ec, &ec_val)) ? ec_val : -999999, (int)(uuid && *uuid));
        cJSON_Delete(qr);
        return ESP_ERR_INVALID_RESPONSE;
    }

    char enc_uuid[WEREAD_UID_MAX_LEN * 3];
    if (!wr_copy(out_uid, uid_cap, uuid) ||
        !weread_client_url_encode(uuid, enc_uuid, sizeof(enc_uuid))) {
        cJSON_Delete(qr);
        return ESP_ERR_INVALID_SIZE;
    }
    int qn = snprintf(out_qr_url, qr_url_cap, "%s?uuid=%s", WEREAD_WX_QR_CONFIRM_BASE, enc_uuid);
    if (qn < 0 || (size_t)qn >= qr_url_cap) {
        cJSON_Delete(qr);
        return ESP_ERR_INVALID_SIZE;
    }
    wr_copy(s_qr_uid, sizeof(s_qr_uid), uuid);
    cJSON_Delete(qr);
    return ESP_OK;
}

esp_err_t weread_auth_poll_qr_login(const char *uid, weread_qr_state_t *out_state, char *out_code, size_t code_cap) { WR_GUARD;
    if (!uid || !out_state || !credential(uid, WEREAD_UID_MAX_LEN, true)) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_state = WEREAD_QR_STATE_IDLE;
    if (out_code && code_cap > 0) {
        out_code[0] = '\0';
    }
    if (strcmp(uid, s_qr_uid) != 0) {
        wr_copy(s_qr_uid, sizeof(s_qr_uid), uid);
        s_qr_last_code = 0;
        s_qr_scanned = false;
    }

    char enc_uid[WEREAD_UID_MAX_LEN * 3];
    if (!weread_client_url_encode(uid, enc_uid, sizeof(enc_uid))) {
        return ESP_ERR_INVALID_SIZE;
    }

    char url[640];
    int un = s_qr_last_code
        ? snprintf(url, sizeof(url), "%s/connect/l/qrconnect?f=json&uuid=%s&last=%d",
                   weread_client_get_wx_long_base_url(), enc_uid, s_qr_last_code)
        : snprintf(url, sizeof(url), "%s/connect/l/qrconnect?f=json&uuid=%s",
                   weread_client_get_wx_long_base_url(), enc_uid);
    if (un < 0 || (size_t)un >= sizeof(url)) return ESP_ERR_INVALID_SIZE;

    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "GET", NULL, NULL, &resp, &resp_len, &status);
    if (err != ESP_OK) {
        ESP_LOGW("weread", "qr poll request failed err=%d", (int)err);
        *out_state = WEREAD_QR_STATE_ERROR;
        free(resp);
        return err;
    }
    if (!resp || status != 200) {
        ESP_LOGW("weread", "qr poll bad response status=%d bytes=%u", status, (unsigned)resp_len);
        *out_state = WEREAD_QR_STATE_ERROR;
        free(resp);
        return status == 429 ? ESP_ERR_TIMEOUT : ESP_FAIL;
    }

    cJSON *root = wr_parse_json(resp, resp_len + 1);
    free(resp);
    if (!root) {
        esp_err_t je = wr_memory_failed() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW("weread", "qr poll json parse failed bytes=%u err=%d", (unsigned)resp_len, (int)je);
        *out_state = WEREAD_QR_STATE_ERROR;
        return je;
    }

    const cJSON *wx_err = cJSON_GetObjectItemCaseSensitive(root, "wx_errcode");
    int code = 0;
    if (!json_int_checked(wx_err, &code)) {
        ESP_LOGW("weread", "qr poll missing or invalid wx_errcode");
        *out_state = WEREAD_QR_STATE_ERROR;
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (code == 405) {
        const char *wx_code = wr_string(root, "wx_code");
        if (!wx_code || !*wx_code || (out_code && code_cap && strlen(wx_code) >= code_cap)) {
            esp_err_t ce = wx_code && *wx_code ? ESP_ERR_INVALID_SIZE : ESP_ERR_INVALID_RESPONSE;
            ESP_LOGW("weread", "qr poll invalid wx_code err=%d len=%u cap=%u",
                     (int)ce, (unsigned)(wx_code ? strlen(wx_code) : 0u), (unsigned)code_cap);
            *out_state = WEREAD_QR_STATE_ERROR;
            cJSON_Delete(root);
            return ce;
        }
        *out_state = WEREAD_QR_STATE_CONFIRMED;
        if (out_code && code_cap > 0) {
            wr_copy(out_code, code_cap, wx_code);
        }
    } else if (code == 404) {
        s_qr_last_code = 404;
        s_qr_scanned = true;
        *out_state = WEREAD_QR_STATE_WAITING_CONFIRM;
    } else if (code == 408) {
        if (s_qr_last_code != 404) s_qr_last_code = 408;
        *out_state = s_qr_scanned ? WEREAD_QR_STATE_WAITING_CONFIRM : WEREAD_QR_STATE_WAITING_SCAN;
    } else if (code == 402) {
        *out_state = WEREAD_QR_STATE_TIMEOUT;
    } else if (code == 403) {
        *out_state = WEREAD_QR_STATE_CANCELLED;
    } else {
        ESP_LOGW("weread", "qr poll unexpected wx_errcode=%d", code);
        *out_state = WEREAD_QR_STATE_ERROR;
    }

    cJSON_Delete(root);
    return ESP_OK;
}

static int64_t auth_timestamp_ms(void) {
    time_t now = time(NULL);
    if (now < 1) now = 1700000000;
    return (int64_t)now * 1000LL;
}

static cJSON *build_eink_login_base(const char *dev_id, const char *dev_name) {
    int64_t ts_ms = auth_timestamp_ms();
    unsigned rnd = random_range(1u, 999u);
    char sig[65];
    if (!book_weread_eink_login_signature(ts_ms, dev_id, rnd, sig)) return NULL;

    cJSON *body = cJSON_CreateObject();
    if (!body) return NULL;
    if (!cJSON_AddStringToObject(body, "deviceId", dev_id) ||
        !cJSON_AddStringToObject(body, "deviceName", dev_name) ||
        !cJSON_AddNumberToObject(body, "deviceType", WEREAD_DEVICE_TYPE_INITIAL) ||
        !cJSON_AddNumberToObject(body, "timestamp", (double)ts_ms) ||
        !cJSON_AddNumberToObject(body, "random", (double)rnd) ||
        !cJSON_AddStringToObject(body, "trackId", "") ||
        !cJSON_AddStringToObject(body, "signature", sig)) {
        cJSON_Delete(body);
        return NULL;
    }
    return body;
}

esp_err_t weread_auth_exchange_code(const char *code, weread_auth_session_t *out_session) { WR_GUARD;
    if (!code || code[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    const char *dev_id = weread_auth_get_device_id();
    const char *inst_id = weread_auth_get_install_id();
    const char *dev_name = weread_auth_get_device_name();

    cJSON *body_json = build_eink_login_base(dev_id, dev_name);
    if (!body_json) return ESP_ERR_NO_MEM;
    if (!cJSON_AddStringToObject(body_json, "code", code) ||
        !cJSON_AddNumberToObject(body_json, "appFirstInstall", 1) ||
        !cJSON_AddStringToObject(body_json, "installId", inst_id) ||
        !cJSON_AddNumberToObject(body_json, "isAutoLogout", 0) ||
        !cJSON_AddNumberToObject(body_json, "isFromQrcode", 1)) {
        cJSON_Delete(body_json);
        return ESP_ERR_NO_MEM;
    }

    char *body_str = cJSON_PrintUnformatted(body_json);
    cJSON_Delete(body_json);
    if (!body_str) return ESP_ERR_NO_MEM;

    char url[512];
    snprintf(url, sizeof(url), "%s/login", weread_client_get_base_url());
    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "POST", "Content-Type: application/json\r\n",
                                          body_str, &resp, &resp_len, &status);
    weread_secure_zero(body_str, strlen(body_str));
    free(body_str);

    if (err != ESP_OK || !resp || status != 200) {
        ESP_LOGW("weread", "qr exchange /login failed err=%d status=%d", (int)err, status);
        free(resp);
        if (err == ESP_OK && status == 429) return ESP_ERR_TIMEOUT;
        return err != ESP_OK && err != ESP_FAIL ? err : ESP_FAIL;
    }

    cJSON *root = wr_parse_json(resp, resp_len + 1);
    free(resp);
    if (!root) {
        esp_err_t je = wr_memory_failed() ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
        ESP_LOGW("weread", "qr exchange json parse failed bytes=%u err=%d", (unsigned)resp_len, (int)je);
        return je;
    }

    if (json_error_code(root) != 0) {
        int ec = json_error_code(root);
        ESP_LOGW("weread", "qr exchange rejected errcode=%d status=%d", ec, status);
        cJSON_Delete(root);
        return is_rate_limit_err(status, ec) ? ESP_ERR_TIMEOUT : ESP_FAIL;
    }

    static const char *const vid_keys[] = {"vid", "userVid", "user_vid", NULL};
    static const char *const token_keys[] = {"accessToken", NULL};
    static const char *const refresh_keys[] = {"refreshToken", NULL};
    static const char *const name_keys[] = {"name", "wxNickName", "nickName", NULL};
    static const char *const avatar_keys[] = {"avatar", "wxHeadImg", "headImgUrl", NULL};

    cJSON *vid_item = auth_alias(root, vid_keys);
    cJSON *token_item = auth_alias(root, token_keys);
    cJSON *refresh_item = auth_alias(root, refresh_keys);
    cJSON *name_item = auth_alias(root, name_keys);
    cJSON *avatar_item = auth_alias(root, avatar_keys);

    weread_auth_session_t candidate = {0};
    if (vid_item) {
        if (cJSON_IsString(vid_item)) wr_copy(candidate.vid, sizeof(candidate.vid), vid_item->valuestring);
        else if (cJSON_IsNumber(vid_item) && vid_item->valuedouble > 0) {
            snprintf(candidate.vid, sizeof(candidate.vid), "%.0f", vid_item->valuedouble);
        }
    }

    if (!credential(candidate.vid, sizeof(candidate.vid), true) ||
        !token_item || !cJSON_IsString(token_item) ||
        !credential(token_item->valuestring, sizeof(candidate.access_token), true) ||
        !refresh_item || !cJSON_IsString(refresh_item) ||
        !credential(refresh_item->valuestring, sizeof(candidate.refresh_token), true)) {
        ESP_LOGW("weread", "qr exchange missing or invalid credentials");
        weread_secure_zero(&candidate, sizeof(candidate));
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    wr_copy(candidate.access_token, sizeof(candidate.access_token), token_item->valuestring);
    snprintf(candidate.skey, sizeof(candidate.skey), "%.*s", (int)sizeof(candidate.skey) - 1, candidate.access_token);
    wr_copy(candidate.refresh_token, sizeof(candidate.refresh_token), refresh_item->valuestring);
    if (name_item && cJSON_IsString(name_item)) {
        wr_copy(candidate.user_name, sizeof(candidate.user_name), name_item->valuestring);
    }
    if (avatar_item && cJSON_IsString(avatar_item)) {
        wr_copy(candidate.avatar_url, sizeof(candidate.avatar_url), avatar_item->valuestring);
    }
    wr_copy(candidate.device_id, sizeof(candidate.device_id), dev_id);
    wr_copy(candidate.install_id, sizeof(candidate.install_id), inst_id);
    wr_copy(candidate.device_name, sizeof(candidate.device_name), dev_name);
    wr_copy(candidate.protocol, sizeof(candidate.protocol), WEREAD_EINK_PROTOCOL_TAG);
    candidate.updated_at = (int64_t)time(NULL);

    esp_err_t saved = weread_auth_save_session(&candidate);
    if (saved != ESP_OK) {
        ESP_LOGW("weread", "qr exchange save_session failed err=%d", (int)saved);
        weread_secure_zero(&candidate, sizeof(candidate));
        cJSON_Delete(root);
        return saved;
    }
    memcpy(&s_current_session, &candidate, sizeof(candidate));
    s_authenticated = true;
    s_qr_last_code = 0;
    s_qr_scanned = false;
    s_expired = false;

    if (out_session) {
        memcpy(out_session, &candidate, sizeof(weread_auth_session_t));
    }

    weread_secure_zero(&candidate, sizeof(candidate));
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t weread_auth_renew_session(weread_auth_session_t *session) { WR_MEMORY_SCOPE;
    if (s_renew_in_progress) return ESP_ERR_INVALID_STATE;
    weread_auth_session_t snap;
    char dev_id[WEREAD_DEVICE_ID_MAX_LEN], inst_id[WEREAD_DEVICE_ID_MAX_LEN], dev_name[WEREAD_DEVICE_NAME_MAX_LEN];
    {
        WR_GUARD;
        weread_auth_session_t *target = session ? session : &s_current_session;
        if (target->refresh_token[0] == '\0') return ESP_ERR_INVALID_STATE;
        snap = *target;
        wr_copy(dev_id, sizeof(dev_id), target->device_id[0] ? target->device_id : weread_auth_get_device_id());
        wr_copy(inst_id, sizeof(inst_id), target->install_id[0] ? target->install_id : weread_auth_get_install_id());
        wr_copy(dev_name, sizeof(dev_name), target->device_name[0] ? target->device_name : weread_auth_get_device_name());
        s_renew_in_progress = true;
    }

    cJSON *body_json = build_eink_login_base(dev_id, dev_name);
    if (!body_json ||
        !cJSON_AddStringToObject(body_json, "refreshToken", snap.refresh_token) ||
        !cJSON_AddNumberToObject(body_json, "inBackground", 0) ||
        !cJSON_AddNumberToObject(body_json, "kickType", 1) ||
        !cJSON_AddStringToObject(body_json, "refCgi", "")) {
        cJSON_Delete(body_json);
        weread_secure_zero(&snap, sizeof(snap));
        s_renew_in_progress = false;
        return ESP_ERR_NO_MEM;
    }

    char *body_str = cJSON_PrintUnformatted(body_json);
    cJSON_Delete(body_json);
    if (!body_str) {
        weread_secure_zero(&snap, sizeof(snap));
        s_renew_in_progress = false;
        return ESP_ERR_NO_MEM;
    }

    char url[512];
    snprintf(url, sizeof(url), "%s/login", weread_client_get_base_url());
    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    esp_err_t err = weread_client_request(url, "POST", "Content-Type: application/json\r\n",
                                          body_str, &resp, &resp_len, &status);
    weread_secure_zero(body_str, strlen(body_str));
    free(body_str);
    s_renew_in_progress = false;

    if (err != ESP_OK || !resp) {
        weread_secure_zero(&snap, sizeof(snap));
        free(resp);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    if (status == 429) {
        weread_secure_zero(&snap, sizeof(snap));
        free(resp);
        return ESP_ERR_TIMEOUT;
    }
    if (status != 200 && status != 401) {
        weread_secure_zero(&snap, sizeof(snap));
        free(resp);
        return ESP_FAIL;
    }

    cJSON *root = wr_parse_json(resp, resp_len + 1);
    free(resp);
    if (!root) {
        weread_secure_zero(&snap, sizeof(snap));
        return ESP_FAIL;
    }

    int code = json_error_code(root);
    if (is_rate_limit_err(status, code)) {
        cJSON_Delete(root);
        weread_secure_zero(&snap, sizeof(snap));
        return ESP_ERR_TIMEOUT;
    }

    static const char *const vid_keys[] = {"vid", "userVid", "user_vid", NULL};
    static const char *const token_keys[] = {"accessToken", NULL};
    static const char *const refresh_keys[] = {"refreshToken", NULL};

    cJSON *tok_item = auth_alias(root, token_keys);
    if (!tok_item || !cJSON_IsString(tok_item) ||
        !credential(tok_item->valuestring, sizeof(snap.access_token), true)) {
        bool revoked = is_revocation_errcode(code);
        cJSON_Delete(root);
        weread_secure_zero(&snap, sizeof(snap));
        if (revoked) {
            WR_GUARD;
            if (session && session != &s_current_session) {
                weread_secure_zero(session->skey, sizeof(session->skey));
                weread_secure_zero(session->access_token, sizeof(session->access_token));
                weread_secure_zero(session->refresh_token, sizeof(session->refresh_token));
            }
            (void)weread_auth_mark_expired();
            return ESP_ERR_INVALID_STATE;
        }
        return ESP_FAIL;
    }

    cJSON *vid_item = auth_alias(root, vid_keys);
    if (vid_item) {
        char returned_vid[WEREAD_VID_MAX_LEN] = "";
        if (cJSON_IsString(vid_item)) wr_copy(returned_vid, sizeof(returned_vid), vid_item->valuestring);
        else if (cJSON_IsNumber(vid_item) && vid_item->valuedouble > 0) {
            snprintf(returned_vid, sizeof(returned_vid), "%.0f", vid_item->valuedouble);
        }
        if (returned_vid[0] && snap.vid[0] && strcmp(returned_vid, snap.vid) != 0) {
            cJSON_Delete(root);
            weread_secure_zero(&snap, sizeof(snap));
            return ESP_ERR_INVALID_RESPONSE;
        }
    }

    cJSON *rt_item = auth_alias(root, refresh_keys);
    if (rt_item && (!cJSON_IsString(rt_item) || !credential(rt_item->valuestring, sizeof(snap.refresh_token), true))) {
        cJSON_Delete(root);
        weread_secure_zero(&snap, sizeof(snap));
        return ESP_ERR_INVALID_RESPONSE;
    }

    wr_copy(snap.access_token, sizeof(snap.access_token), tok_item->valuestring);
    snprintf(snap.skey, sizeof(snap.skey), "%.*s", (int)sizeof(snap.skey) - 1, snap.access_token);
    if (rt_item) {
        wr_copy(snap.refresh_token, sizeof(snap.refresh_token), rt_item->valuestring);
    }
    wr_copy(snap.device_id, sizeof(snap.device_id), dev_id);
    wr_copy(snap.install_id, sizeof(snap.install_id), inst_id);
    wr_copy(snap.device_name, sizeof(snap.device_name), dev_name);
    wr_copy(snap.protocol, sizeof(snap.protocol), WEREAD_EINK_PROTOCOL_TAG);
    snap.updated_at = (int64_t)time(NULL);

    WR_GUARD;
    if (!session && (!s_authenticated || strcmp(s_current_session.vid, snap.vid) != 0 ||
                     strcmp(s_current_session.device_id, snap.device_id) != 0)) {
        weread_secure_zero(&snap, sizeof(snap));
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }
    weread_auth_session_t *target = session ? session : &s_current_session;
    esp_err_t saved = weread_auth_save_session(&snap);
    if (saved == ESP_OK) {
        memcpy(target, &snap, sizeof(snap));
        memcpy(&s_current_session, &snap, sizeof(snap));
        s_authenticated = true;
        s_expired = false;
    }
    weread_secure_zero(&snap, sizeof(snap));
    cJSON_Delete(root);
    return saved;
}

static bool credential(const char *text, size_t cap, bool required) {
    size_t n = strnlen(text, cap);
    if (n == cap || (required && !n)) return false;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)text[i] <= 32 || (unsigned char)text[i] >= 127 || text[i] == ';') return false;
    return true;
}

esp_err_t weread_auth_save_session(const weread_auth_session_t *session) { WR_GUARD;
    if (!session || !credential(session->vid, sizeof(session->vid), true) ||
        !credential(session->access_token, sizeof(session->access_token), true) ||
        !credential(session->refresh_token, sizeof(session->refresh_token), true) ||
        !credential(session->device_id, sizeof(session->device_id), false) ||
        !credential(session->install_id, sizeof(session->install_id), false) ||
        !memchr(session->device_name, 0, sizeof(session->device_name)) ||
        !memchr(session->user_name, 0, sizeof(session->user_name)) ||
        !memchr(session->avatar_url, 0, sizeof(session->avatar_url))) return ESP_ERR_INVALID_ARG;

    const char *dev_id = session->device_id[0] ? session->device_id : weread_auth_get_device_id();
    const char *inst_id = session->install_id[0] ? session->install_id : weread_auth_get_install_id();
    const char *dev_name = session->device_name[0] ? session->device_name : weread_auth_get_device_name();

    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    bool ok = cJSON_AddStringToObject(root, "protocol", WEREAD_EINK_PROTOCOL_TAG) &&
        cJSON_AddStringToObject(root, "vid", session->vid) &&
        cJSON_AddStringToObject(root, "accessToken", session->access_token) &&
        cJSON_AddStringToObject(root, "refreshToken", session->refresh_token) &&
        cJSON_AddStringToObject(root, "deviceId", dev_id) &&
        cJSON_AddStringToObject(root, "installId", inst_id) &&
        cJSON_AddStringToObject(root, "deviceName", dev_name) &&
        cJSON_AddStringToObject(root, "wxNickName", session->user_name) &&
        cJSON_AddStringToObject(root, "wxHeadImg", session->avatar_url) &&
        cJSON_AddNumberToObject(root, "updatedAt", (double)session->updated_at);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", s_storage_root, WEREAD_AUTH_FILE_NAME);
    esp_err_t err = ok ? wr_write_json(path, root) : ESP_ERR_NO_MEM;
#if !defined(ESP_PLATFORM)
    if (err == ESP_OK && chmod(path, 0600)) err = ESP_FAIL;
#endif
    cJSON_Delete(root);
    return err;
}

esp_err_t weread_auth_load_session(weread_auth_session_t *out_session) { WR_GUARD;
    if (!out_session) return ESP_ERR_INVALID_ARG;
    char path[512]; snprintf(path, sizeof(path), "%s/%s", s_storage_root, WEREAD_AUTH_FILE_NAME);
    cJSON *root = NULL;
    esp_err_t err = wr_read_json(path, &root);

    // 旧版 reMarkable 会话无 E-Ink 2.1.2 协议标记或 installId：只清理认证文件，保留全部本地书架/章节/进度缓存。
    // Legacy reMarkable auth lacks protocol="eink212" or installId: retire only auth files while keeping all cached data.
    if (err == ESP_OK) {
        const char *proto = wr_string(root, "protocol");
        const char *inst = wr_string(root, "installId");
        if (!proto || strcmp(proto, WEREAD_EINK_PROTOCOL_TAG) != 0 || !inst || !*inst) {
            cJSON_Delete(root);
            (void)weread_auth_clear_session();
            weread_secure_zero(out_session, sizeof(*out_session));
            ESP_LOGI("weread", "legacy auth migrated; re-login required");
            return ESP_ERR_NOT_FOUND;
        }
    }

    weread_auth_session_t candidate = {0};
    const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expired");
    if (err == ESP_OK && exp && !cJSON_IsBool(exp)) err = ESP_ERR_INVALID_RESPONSE;
    bool is_expired = (err == ESP_OK) && cJSON_IsTrue(exp);
    const char *vid = wr_string(root, "vid");
    if (is_expired) {
        if (!wr_copy(candidate.vid, sizeof(candidate.vid), vid) ||
            !credential(candidate.vid, sizeof(candidate.vid), true)) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
    } else if (err == ESP_OK) {
        const char *token = wr_string(root, "accessToken");
        if (!token) token = wr_string(root, "skey");
        const char *refresh = wr_string(root, "refreshToken");
        if (!wr_copy(candidate.vid, sizeof(candidate.vid), vid) ||
            !wr_copy(candidate.access_token, sizeof(candidate.access_token), token) ||
            !wr_copy(candidate.refresh_token, sizeof(candidate.refresh_token), refresh) ||
            !credential(candidate.vid, sizeof(candidate.vid), true) ||
            !credential(candidate.access_token, sizeof(candidate.access_token), true) ||
            !credential(candidate.refresh_token, sizeof(candidate.refresh_token), true)) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }

    const char *keys[] = {"deviceId", "installId", "deviceName", "wxNickName", "wxHeadImg", "protocol"};
    char *dest[] = {candidate.device_id, candidate.install_id, candidate.device_name, candidate.user_name, candidate.avatar_url, candidate.protocol};
    size_t caps[] = {sizeof(candidate.device_id), sizeof(candidate.install_id), sizeof(candidate.device_name), sizeof(candidate.user_name), sizeof(candidate.avatar_url), sizeof(candidate.protocol)};
    for (size_t i = 0; i < 6 && err == ESP_OK; ++i) {
        const char *v = wr_string(root, keys[i]);
        if (v && !wr_copy(dest[i], caps[i], v)) err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK && !credential(candidate.device_id, sizeof(candidate.device_id), false)) err = ESP_ERR_INVALID_RESPONSE;
    if (err == ESP_OK && !is_expired && !credential(candidate.install_id, sizeof(candidate.install_id), true)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err == ESP_OK && !candidate.device_id[0]) {
        wr_copy(candidate.device_id, sizeof(candidate.device_id), weread_auth_get_device_id());
    }
    if (err == ESP_OK && !candidate.device_name[0]) {
        wr_copy(candidate.device_name, sizeof(candidate.device_name), weread_auth_get_device_name());
    }
    uint64_t tval = 0; wr_uint(root, "updatedAt", &tval); candidate.updated_at = (int64_t)tval;
    if (err == ESP_OK && is_expired) {
        memcpy(&s_current_session, &candidate, sizeof(candidate));
        s_authenticated = false;
        s_expired = true;
        weread_secure_zero(out_session, sizeof(*out_session));
        err = ESP_ERR_INVALID_STATE;
    } else if (err == ESP_OK) {
        snprintf(candidate.skey, sizeof(candidate.skey), "%.*s", (int)sizeof(candidate.skey) - 1, candidate.access_token);
        memcpy(out_session, &candidate, sizeof(candidate));
        memcpy(&s_current_session, &candidate, sizeof(candidate));
        s_authenticated = true;
        s_expired = false;
    } else {
        weread_secure_zero(&s_current_session, sizeof(s_current_session));
        s_authenticated = false;
        s_expired = false;
        weread_secure_zero(out_session, sizeof(*out_session));
    }
    weread_secure_zero(&candidate, sizeof(candidate));
    cJSON_Delete(root);
    return err;
}

void weread_auth_forget_session(void) { WR_GUARD;
    weread_secure_zero(&s_current_session, sizeof(s_current_session));
    s_authenticated = false;
    s_expired = false;
    s_qr_last_code = 0;
    s_qr_scanned = false;
    s_qr_uid[0] = '\0';
}

esp_err_t weread_auth_clear_session(void) { WR_GUARD;
    char auth_path[512];
    char tmp_path[512];
    snprintf(auth_path, sizeof(auth_path), "%s/%s", s_storage_root, WEREAD_AUTH_FILE_NAME);
    snprintf(tmp_path, sizeof(tmp_path), "%s/%s", s_storage_root, WEREAD_AUTH_TMP_NAME);

    bool removed = true;
    if (unlink(auth_path) && errno != ENOENT) removed = false;
    if (unlink(tmp_path) && errno != ENOENT) removed = false;
    char previous[512]; snprintf(previous, sizeof(previous), "%s/%s.previous", s_storage_root, WEREAD_AUTH_FILE_NAME);
    if (unlink(previous) && errno != ENOENT) removed = false;

    weread_auth_forget_session();

    return removed ? ESP_OK : ESP_FAIL;
}

esp_err_t weread_auth_mark_expired(void) { WR_GUARD;
    weread_secure_zero(s_current_session.skey, sizeof(s_current_session.skey));
    weread_secure_zero(s_current_session.access_token, sizeof(s_current_session.access_token));
    weread_secure_zero(s_current_session.refresh_token, sizeof(s_current_session.refresh_token));
    s_qr_last_code = 0;
    s_qr_scanned = false;
    s_qr_uid[0] = '\0';
    s_authenticated = false;

    if (!credential(s_current_session.vid, sizeof(s_current_session.vid), true) ||
        !credential(s_current_session.device_id, sizeof(s_current_session.device_id), false) ||
        !memchr(s_current_session.device_name, 0, sizeof(s_current_session.device_name)) ||
        !memchr(s_current_session.user_name, 0, sizeof(s_current_session.user_name)) ||
        !memchr(s_current_session.avatar_url, 0, sizeof(s_current_session.avatar_url))) {
        weread_auth_forget_session();
        return ESP_ERR_INVALID_STATE;
    }

    s_expired = true;
    const char *inst_id = s_current_session.install_id[0] ? s_current_session.install_id : weread_auth_get_install_id();
    cJSON *root = cJSON_CreateObject();
    if (!root) return ESP_ERR_NO_MEM;
    bool ok = cJSON_AddBoolToObject(root, "expired", true) &&
        cJSON_AddStringToObject(root, "protocol", WEREAD_EINK_PROTOCOL_TAG) &&
        cJSON_AddStringToObject(root, "vid", s_current_session.vid) &&
        cJSON_AddStringToObject(root, "deviceId", s_current_session.device_id) &&
        cJSON_AddStringToObject(root, "installId", inst_id) &&
        cJSON_AddStringToObject(root, "deviceName", s_current_session.device_name) &&
        cJSON_AddStringToObject(root, "wxNickName", s_current_session.user_name) &&
        cJSON_AddStringToObject(root, "wxHeadImg", s_current_session.avatar_url) &&
        cJSON_AddNumberToObject(root, "updatedAt", (double)s_current_session.updated_at);
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", s_storage_root, WEREAD_AUTH_FILE_NAME);
    esp_err_t err = ok ? wr_write_json(path, root) : ESP_ERR_NO_MEM;
#if !defined(ESP_PLATFORM)
    if (err == ESP_OK && chmod(path, 0600)) err = ESP_FAIL;
#endif
    cJSON_Delete(root);
    if (err == ESP_OK) {
        char previous[512];
        snprintf(previous, sizeof(previous), "%s/%s.previous", s_storage_root, WEREAD_AUTH_FILE_NAME);
        if (unlink(previous) && errno != ENOENT) err = ESP_FAIL;
    }
    return err;
}

bool weread_auth_is_authenticated(void) {
    return s_authenticated && !s_expired &&
        (s_current_session.access_token[0] != '\0') &&
        (s_current_session.refresh_token[0] != '\0');
}

bool weread_auth_is_expired(void) {
    return !s_authenticated && s_expired && (s_current_session.vid[0] != '\0');
}

const char *weread_auth_owner_vid(void) {
    return ((s_authenticated || s_expired) && s_current_session.vid[0] != '\0') ? s_current_session.vid : NULL;
}

const weread_auth_session_t *weread_auth_get_current_session(void) {
    if ((!s_authenticated && !s_expired) || s_current_session.vid[0] == '\0') {
        return NULL;
    }
    if (s_authenticated &&
        (s_current_session.access_token[0] == '\0' || s_current_session.refresh_token[0] == '\0')) {
        return NULL;
    }
    return &s_current_session;
}
