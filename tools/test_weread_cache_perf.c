/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：WeRead 8.3 分桶目录、CACHED.BIN、402 付费墙、fg_io 退让、进度异步落盘与 CSS 分层回归测试。
 * English: Host regression suite for 8.3 bucket paths, CACHED.BIN bitmap, 402 paywall skip, fg_io yield, idle save and shared/private CSS reuse.
 */
#include "weread_runtime.h"
#include "weread_auth.h"
#include "weread_chapter.h"
#include "weread_client.h"
#include "weread_progress.h"
#include "weread_shelf.h"
#include "weread_store.h"
#include "weread_toc.h"
#include "weread_position.h"
#include "book_source_weread.h"
#include "html_text.h"
#include "cJSON.h"
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

static uint64_t s_free_bytes = 512ULL * 1024ULL * 1024ULL;
int perf_statvfs(const char *path, struct statvfs *buf) {
    (void)path;
    memset(buf, 0, sizeof(*buf));
    buf->f_bsize = 4096;
    buf->f_frsize = 4096;
    buf->f_bavail = s_free_bytes / 4096;
    return 0;
}

static uint64_t wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static char s_root[512];
static char s_zip_dir[512];
static char s_enc_key[128];

typedef enum {
    SCENARIO_FLAT_MIGRATE = 1,
    SCENARIO_PAYWALL,
    SCENARIO_BITMAP,
    SCENARIO_RESUME_SCAN,
    SCENARIO_FG_YIELD,
    SCENARIO_IDLE_SAVE,
    SCENARIO_CSS_LAYER,
    SCENARIO_MIXED_40,
    SCENARIO_LEGACY_PREV_AND_SAMPLE,
} scenario_t;

static scenario_t s_scenario;
static atomic_uint s_downloads;
static atomic_uint s_uid11_downloads;
static atomic_uint s_slow_dl_ms;
static atomic_bool s_dl_entered;
static bool s_bitmap_appended;
static bool s_bitmap_reordered;
static bool s_tar_injected;
static uint32_t s_cur_version = 100;
static uint32_t s_cloud_prog_uid = 0;
static uint32_t s_cloud_prog_idx = 1;
static const char *s_mock_info_format = NULL;

static void drain_worker(void) {
    uint64_t deadline = wall_ms() + 8000;
    while (weread_runtime_busy()) {
        assert(wall_ms() < deadline);
        usleep(2000);
    }
    weread_result_t res = {0};
    while (weread_runtime_poll(&res)) weread_runtime_result_free(&res);
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static esp_err_t write_minimal_cached_chapter(const char *book_id, const char *root_rel, const char *text) {
    char dir[600], p[650];
    if (wr_cache_path(book_id, root_rel, dir, sizeof(dir)) != ESP_OK) return ESP_FAIL;
    if (wr_mkdirs(dir) != ESP_OK) return ESP_FAIL;
    char body[512];
    int bl = snprintf(body, sizeof(body), "<p>%s</p>\n", text);
    assert(bl > 0 && bl < (int)sizeof(body));
    snprintf(p, sizeof(p), "%s/body.html", dir);
    assert(wr_write_bytes(p, body, (size_t)bl) == ESP_OK);
    struct {
        weread_position_header_t h;
        weread_position_point_t pts[2];
    } map = {
        .h = { WEREAD_POSITION_MAGIC, 2, (uint32_t)bl, (uint32_t)strlen(text) },
        .pts = { { 0, 0 }, { (uint32_t)bl, (uint32_t)strlen(text) } },
    };
    snprintf(p, sizeof(p), "%s/position.map", dir);
    return wr_write_bytes(p, &map, sizeof(map));
}

static esp_err_t write_manifest_json(const char *path, uint32_t uid, uint32_t version, const char *root_leaf) {
    char dir[600];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    assert(slash);
    *slash = 0;
    assert(wr_mkdirs(dir) == ESP_OK);
    cJSON *m = cJSON_CreateObject();
    if (!m || !wr_set_owner(m) || !cJSON_AddStringToObject(m, "root", root_leaf) ||
        !cJSON_AddNumberToObject(m, "bookVersion", version) ||
        !cJSON_AddNumberToObject(m, "chapterUid", uid)) {
        cJSON_Delete(m);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = wr_write_json(path, m);
    cJSON_Delete(m);
    return err;
}

static esp_err_t write_tar_stream(FILE *out, const char *book_id, uint32_t uid, uint32_t ver, const char *body_txt) {
    char info[256], txt[256];
    int il = snprintf(info, sizeof(info),
        "{\"bookId\":\"%s\",\"bookVersion\":%u,\"chapters\":[{\"chapterUid\":%u,\"files\":[\"text.txt\"]}]}",
        book_id, (unsigned)ver, (unsigned)uid);
    int tl = snprintf(txt, sizeof(txt), "%s\n", body_txt);
    const char *names[2] = { "info.txt", "text.txt" };
    const char *bufs[2] = { info, txt };
    size_t lens[2] = { (size_t)il, (size_t)tl };
    for (int i = 0; i < 2; ++i) {
        uint8_t hdr[512] = {0};
        snprintf((char *)hdr, 100, "%s", names[i]);
        snprintf((char *)hdr + 100, 8, "%07o", 0644);
        snprintf((char *)hdr + 108, 8, "%07o", 0);
        snprintf((char *)hdr + 116, 8, "%07o", 0);
        snprintf((char *)hdr + 124, 12, "%011lo", (unsigned long)lens[i]);
        snprintf((char *)hdr + 136, 12, "%011lo", 0UL);
        memset(hdr + 148, ' ', 8);
        hdr[156] = '0';
        memcpy(hdr + 257, "ustar", 6);
        memcpy(hdr + 263, "00", 2);
        unsigned sum = 0;
        for (int j = 0; j < 512; ++j) sum += hdr[j];
        snprintf((char *)hdr + 148, 7, "%06o", sum);
        hdr[155] = ' ';
        assert(fwrite(hdr, 1, 512, out) == 512);
        assert(fwrite(bufs[i], 1, lens[i], out) == lens[i]);
        size_t pad = (512 - (lens[i] % 512)) % 512;
        if (pad) {
            uint8_t z[512] = {0};
            assert(fwrite(z, 1, pad, out) == pad);
        }
    }
    uint8_t eof[1024] = {0};
    assert(fwrite(eof, 1, sizeof(eof), out) == sizeof(eof));
    return ESP_OK;
}

static esp_err_t stream_fixture_file(const char *path, FILE *out, size_t limit,
                                     weread_cancel_fn cancel, void *cc, weread_download_info_t *info) {
    FILE *f = fopen(path, "rb");
    assert(f);
    info->status = 200;
    snprintf(info->encrypt_key, sizeof(info->encrypt_key), "%s", s_enc_key);
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f))) {
        if (cancel && cancel(cc)) { fclose(f); return ESP_ERR_INVALID_STATE; }
        assert(n <= limit - info->bytes);
        assert(fwrite(buf, 1, n, out) == n);
        info->bytes += n;
    }
    fclose(f);
    return ESP_OK;
}

static esp_err_t mock_request(const char *url, const char *method, const char *headers, const char *body,
                                char **out, size_t *len, int *status, void *ctx) {
    (void)method; (void)headers; (void)body; (void)ctx;
    *status = 200;
    char json[4096] = {0};
    if (strstr(url, "/shelf/sync")) {
        snprintf(json, sizeof(json),
            "{\"synckey\":1,\"books\":["
            "{\"bookId\":\"perf_flat\",\"title\":\"Flat\",\"format\":\"txt\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_pay\",\"title\":\"Paywall\",\"format\":\"txt\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_bit\",\"title\":\"Bitmap\",\"format\":\"txt\",\"bookVersion\":%u},"
            "{\"bookId\":\"perf_scan\",\"title\":\"Scan\",\"format\":\"txt\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_yield\",\"title\":\"Yield\",\"format\":\"epub\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_css\",\"title\":\"Css\",\"format\":\"epub\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_mix\",\"title\":\"Mixed40\",\"format\":\"txt\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_prev\",\"title\":\"PrevSample\",\"format\":\"txt\",\"bookVersion\":100},"
            "{\"bookId\":\"perf_fmt\",\"title\":\"MissingFmt\",\"format\":null,\"bookVersion\":100}"
            "]}", (unsigned)s_cur_version);
    } else if (strstr(url, "/book/chapterInfos")) {
        if (s_scenario == SCENARIO_MIXED_40 || s_scenario == SCENARIO_LEGACY_PREV_AND_SAMPLE) {
            static char big_json[8192];
            const char *bid = s_scenario == SCENARIO_MIXED_40 ? "perf_mix" : "perf_prev";
            unsigned ch_cnt = s_scenario == SCENARIO_MIXED_40 ? 40u : 10u;
            int pos = snprintf(big_json, sizeof(big_json),
                "{\"data\":[{\"bookId\":\"%s\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,\"updated\":[", bid);
            for (unsigned i = 0; i < ch_cnt; ++i) {
                pos += snprintf(big_json + pos, sizeof(big_json) - (size_t)pos,
                    "%s{\"chapterUid\":%u,\"chapterIdx\":%u,\"title\":\"M%u\"}",
                    i ? "," : "", 101u + i, i + 1u, 101u + i);
            }
            snprintf(big_json + pos, sizeof(big_json) - (size_t)pos, "]}]}");
            *out = strdup(big_json);
            assert(*out);
            *len = strlen(*out);
            return ESP_OK;
        } else if (s_scenario == SCENARIO_FLAT_MIGRATE) {
            snprintf(json, sizeof(json),
                "{\"data\":[{\"bookId\":\"perf_flat\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,"
                "\"updated\":[{\"chapterUid\":10,\"chapterIdx\":1,\"title\":\"Ch10\"%s}]}]}",
                s_tar_injected ? ",\"tar\":\"https://res.weread.qq.com/res/ch10.tar\"" : "");
        } else if (s_scenario == SCENARIO_PAYWALL) {
            snprintf(json, sizeof(json),
                "{\"data\":[{\"bookId\":\"perf_pay\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,\"updated\":["
                "{\"chapterUid\":10,\"chapterIdx\":1,\"title\":\"Free10\"},"
                "{\"chapterUid\":11,\"chapterIdx\":2,\"title\":\"Paid11\"},"
                "{\"chapterUid\":12,\"chapterIdx\":3,\"title\":\"Paid12\"},"
                "{\"chapterUid\":13,\"chapterIdx\":4,\"title\":\"Free13\"}"
                "]}]}");
        } else if (s_scenario == SCENARIO_BITMAP) {
            if (s_bitmap_reordered) {
                snprintf(json, sizeof(json),
                    "{\"data\":[{\"bookId\":\"perf_bit\",\"bookVersion\":%u,\"synckey\":3,\"clearAll\":1,\"updated\":["
                    "{\"chapterUid\":20,\"chapterIdx\":1,\"title\":\"C0\"},"
                    "{\"chapterUid\":22,\"chapterIdx\":2,\"title\":\"C2\"},"
                    "{\"chapterUid\":21,\"chapterIdx\":3,\"title\":\"C1\"},"
                    "{\"chapterUid\":23,\"chapterIdx\":4,\"title\":\"C3\"},"
                    "{\"chapterUid\":24,\"chapterIdx\":5,\"title\":\"C4\"},"
                    "{\"chapterUid\":25,\"chapterIdx\":6,\"title\":\"C5\"}"
                    "]}]}", (unsigned)s_cur_version);
            } else if (s_bitmap_appended) {
                snprintf(json, sizeof(json),
                    "{\"data\":[{\"bookId\":\"perf_bit\",\"bookVersion\":%u,\"synckey\":2,\"clearAll\":1,\"updated\":["
                    "{\"chapterUid\":20,\"chapterIdx\":1,\"title\":\"C0\"},"
                    "{\"chapterUid\":21,\"chapterIdx\":2,\"title\":\"C1\"},"
                    "{\"chapterUid\":22,\"chapterIdx\":3,\"title\":\"C2\"},"
                    "{\"chapterUid\":23,\"chapterIdx\":4,\"title\":\"C3\"},"
                    "{\"chapterUid\":24,\"chapterIdx\":5,\"title\":\"C4\"},"
                    "{\"chapterUid\":25,\"chapterIdx\":6,\"title\":\"C5\"}"
                    "]}]}", (unsigned)s_cur_version);
            } else {
                snprintf(json, sizeof(json),
                    "{\"data\":[{\"bookId\":\"perf_bit\",\"bookVersion\":%u,\"synckey\":1,\"clearAll\":1,\"updated\":["
                    "{\"chapterUid\":20,\"chapterIdx\":1,\"title\":\"C0\"},"
                    "{\"chapterUid\":21,\"chapterIdx\":2,\"title\":\"C1\"},"
                    "{\"chapterUid\":22,\"chapterIdx\":3,\"title\":\"C2\"},"
                    "{\"chapterUid\":23,\"chapterIdx\":4,\"title\":\"C3\"}"
                    "]}]}", (unsigned)s_cur_version);
            }
        } else if (s_scenario == SCENARIO_RESUME_SCAN) {
            snprintf(json, sizeof(json),
                "{\"data\":[{\"bookId\":\"perf_scan\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,\"updated\":["
                "{\"chapterUid\":30,\"chapterIdx\":1,\"title\":\"Flat30\"},"
                "{\"chapterUid\":32,\"chapterIdx\":2,\"title\":\"Bucket32\"}"
                "]}]}");
        } else if (s_scenario == SCENARIO_FG_YIELD || s_scenario == SCENARIO_IDLE_SAVE) {
            snprintf(json, sizeof(json),
                "{\"data\":[{\"bookId\":\"perf_yield\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,\"updated\":["
                "{\"chapterUid\":40,\"chapterIdx\":1,\"title\":\"Y40\"},"
                "{\"chapterUid\":41,\"chapterIdx\":2,\"title\":\"Y41\"},"
                "{\"chapterUid\":42,\"chapterIdx\":3,\"title\":\"Y42\"}"
                "]}]}");
        } else {
            snprintf(json, sizeof(json),
                "{\"data\":[{\"bookId\":\"perf_css\",\"bookVersion\":100,\"synckey\":1,\"clearAll\":1,\"updated\":["
                "{\"chapterUid\":10,\"chapterIdx\":1,\"title\":\"CSS0\"},"
                "{\"chapterUid\":11,\"chapterIdx\":2,\"title\":\"CSS1\"},"
                "{\"chapterUid\":12,\"chapterIdx\":3,\"title\":\"CSS2\"}"
                "]}]}");
        }
    } else if (strstr(url, "/book/info")) {
        if (s_mock_info_format) {
            snprintf(json, sizeof(json), "{\"bookVersion\":%u,\"format\":\"%s\"}", (unsigned)s_cur_version, s_mock_info_format);
        } else {
            snprintf(json, sizeof(json), "{\"bookVersion\":%u}", (unsigned)s_cur_version);
        }
    } else if (strstr(url, "/book/getProgress")) {
        uint32_t puid = s_cloud_prog_uid ? s_cloud_prog_uid :
                        s_scenario == SCENARIO_BITMAP ? 20 :
                        s_scenario == SCENARIO_RESUME_SCAN ? 30 :
                        (s_scenario == SCENARIO_MIXED_40 || s_scenario == SCENARIO_LEGACY_PREV_AND_SAMPLE) ? 101 :
                        (s_scenario == SCENARIO_FG_YIELD || s_scenario == SCENARIO_IDLE_SAVE) ? 40 : 10;
        uint32_t pidx = s_cloud_prog_uid ? s_cloud_prog_idx : 1u;
        snprintf(json, sizeof(json),
            "{\"book\":{\"chapterUid\":%u,\"chapterIdx\":%u,\"chapterOffset\":0,\"progress\":0,\"bookVersion\":%u}}",
            (unsigned)puid, (unsigned)pidx, (unsigned)s_cur_version);
    } else if (strstr(url, "/feature")) {
        snprintf(json, sizeof(json), "{\"feature\":{\"guest_token\":\"mock_gt\"}}");
    } else if (strstr(url, "/config")) {
        snprintf(json, sizeof(json), "{\"token\":\"mock_ct\"}");
    } else if (strstr(url, "/book/read") || strstr(url, "/book/batchUploadProgress")) {
        snprintf(json, sizeof(json), "{\"succ\":1}");
    } else {
        snprintf(json, sizeof(json), "{}");
    }
    *out = strdup(json);
    assert(*out);
    *len = strlen(json);
    return ESP_OK;
}

static esp_err_t mock_download(const char *url, const char *headers, FILE *out, size_t limit,
                               weread_cancel_fn cancel, void *cc, weread_download_info_t *info, void *ctx) {
    (void)headers; (void)ctx;
    atomic_fetch_add(&s_downloads, 1);
    const char *q = strstr(url, "chapters=");
    if (!q) { info->status = 404; return ESP_OK; }
    q += 9;
    if (!strncmp(q, "0,", 2)) q += 2;
    uint32_t uid = (uint32_t)strtoul(q, NULL, 10);

    if (s_scenario == SCENARIO_PAYWALL && (uid == 11 || uid == 12)) {
        if (uid == 11) atomic_fetch_add(&s_uid11_downloads, 1);
        info->status = 402;
        return ESP_OK;
    }
    if (s_scenario == SCENARIO_FG_YIELD || s_scenario == SCENARIO_IDLE_SAVE) {
        if (uid >= 41) atomic_store(&s_dl_entered, true);
        unsigned delay = atomic_load(&s_slow_dl_ms);
        for (unsigned elapsed = 0; elapsed < delay; elapsed += 10) {
            if (cancel && cancel(cc)) return ESP_ERR_INVALID_STATE;
            usleep(10000);
        }
        char zp[600];
        snprintf(zp, sizeof(zp), "%s/perf_multi.zip", s_zip_dir);
        return stream_fixture_file(zp, out, limit, cancel, cc, info);
    }
    if (s_scenario == SCENARIO_CSS_LAYER) {
        char zp[600];
        const char *fn = uid == 10 ? "perf_ch_common.zip" : uid == 11 ? "perf_ch_next.zip" : "perf_ch_third.zip";
        snprintf(zp, sizeof(zp), "%s/%s", s_zip_dir, fn);
        return stream_fixture_file(zp, out, limit, cancel, cc, info);
    }
    info->status = 200;
    const char *bid = s_scenario == SCENARIO_FLAT_MIGRATE ? "perf_flat" :
                      s_scenario == SCENARIO_PAYWALL ? "perf_pay" :
                      s_scenario == SCENARIO_BITMAP ? "perf_bit" :
                      s_scenario == SCENARIO_MIXED_40 ? "perf_mix" : "perf_scan";
    char body_txt[64];
    snprintf(body_txt, sizeof(body_txt), "Chapter %u text.", (unsigned)uid);
    assert(write_tar_stream(out, bid, uid, s_cur_version, body_txt) == ESP_OK);
    long pos = ftell(out);
    assert(pos > 0 && (size_t)pos <= limit);
    info->bytes = (size_t)pos;
    return ESP_OK;
}

static void open_and_begin(const char *uri, uint64_t now) {
    assert(!strncmp(uri, "weread://", 9));
    drain_worker();
    assert(weread_runtime_start(WR_JOB_OPEN, uri + 9, NULL));
    drain_worker();
    if (!weread_reader_open_ready(uri)) assert(weread_reader_prepare_open(uri) == ESP_OK);
    assert(book_weread_open(uri) == ESP_OK);
    size_t ch = 0; uint32_t off = 0;
    assert(weread_reader_resume_chapter(uri, &ch, &off) == ESP_OK);
    weread_reader_begin(uri, now);
}

static void setup_auth(void) {
    assert(weread_auth_init(s_root) == ESP_OK);
    weread_auth_session_t s = {0};
    strcpy(s.vid, "123");
    strcpy(s.access_token, "tok");
    strcpy(s.refresh_token, "ref");
    strcpy(s.device_id, "dev-perf");
    assert(weread_auth_save_session(&s) == ESP_OK && weread_auth_load_session(&s) == ESP_OK);
    weread_client_set_transport(mock_request, NULL);
    weread_client_set_download_transport(mock_download, NULL);
    assert(weread_shelf_sync(true) == ESP_OK);
}

static void test_83_paths_and_legacy_migration(void) {
    s_scenario = SCENARIO_FLAT_MIGRATE;
    s_tar_injected = false;
    assert(weread_toc_sync("perf_flat") == ESP_OK);

    char bucket[512], legacy[512];
    assert(weread_chapter_manifest_path("perf_flat", 0x123u, bucket, sizeof(bucket)) == ESP_OK);
    assert(strstr(bucket, "/cache/perf_flat/M/12/123.JSN") != NULL);
    assert(weread_chapter_legacy_manifest_path("perf_flat", 0x123u, legacy, sizeof(legacy)) == ESP_OK);
    assert(strstr(legacy, "/cache/perf_flat/chapter-291.json") != NULL);

    assert(write_minimal_cached_chapter("perf_flat", "chapters/v100-c10-g1", "Legacy flat body") == ESP_OK);
    assert(weread_chapter_legacy_manifest_path("perf_flat", 10, legacy, sizeof(legacy)) == ESP_OK);
    assert(write_manifest_json(legacy, 10, 100, "chapters/v100-c10-g1") == ESP_OK);
    char legacy_prev[528];
    snprintf(legacy_prev, sizeof(legacy_prev), "%s.previous", legacy);
    assert(wr_write_bytes(legacy_prev, "{}", 2) == ESP_OK);

    assert(weread_chapter_cached("perf_flat", 10));
    weread_chapter_set_legacy_flat_absent("perf_flat", true);
    assert(!weread_chapter_cached("perf_flat", 10));
    weread_chapter_set_legacy_flat_absent(NULL, false);
    assert(weread_chapter_cached("perf_flat", 10));

    // Invalidate position.map so re-download migrates to M/00/A.JSN and unlinks flat legacy + .previous
    char legacy_dir[512], map_p[600];
    assert(weread_chapter_directory("perf_flat", 10, legacy_dir, sizeof(legacy_dir)) == ESP_OK);
    snprintf(map_p, sizeof(map_p), "%s/position.map", legacy_dir);
    assert(!unlink(map_p));
    assert(weread_chapter_download("perf_flat", 10) == ESP_OK);
    assert(weread_chapter_manifest_path("perf_flat", 10, bucket, sizeof(bucket)) == ESP_OK);
    assert(file_exists(bucket));
    assert(!file_exists(legacy));
    assert(!file_exists(legacy_prev));
    assert(weread_chapter_cached("perf_flat", 10));

    // Also verify weread_toc_chapter_tar() positive/negative cache & invalidation
    char tar[512];
    assert(!weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));
    assert(!weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));
    char tars_json[512];
    assert(wr_cache_path("perf_flat", "chapter_tars.json", tars_json, sizeof(tars_json)) == ESP_OK);
    // Negative cache stays active across file creation until weread_toc_clear_tar_cache()
    cJSON *tj = cJSON_CreateObject(), *urls = cJSON_CreateObject();
    assert(tj && urls && wr_set_owner(tj));
    cJSON_AddStringToObject(urls, "10", "https://res.weread.qq.com/res/ch10.tar");
    cJSON_AddItemToObject(tj, "urls", urls);
    assert(wr_write_json(tars_json, tj) == ESP_OK);
    cJSON_Delete(tj);
    // Negative cache still active until invalidated
    assert(!weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));
    weread_toc_clear_tar_cache();
    assert(weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));
    assert(!strcmp(tar, "https://res.weread.qq.com/res/ch10.tar"));
    // Unlink file to verify positive cache serves in RAM until cleared
    assert(!unlink(tars_json));
    tar[0] = 0;
    assert(weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));
    assert(!strcmp(tar, "https://res.weread.qq.com/res/ch10.tar"));
    weread_toc_clear_tar_cache();
    assert(!weread_toc_chapter_tar("perf_flat", 10, tar, sizeof(tar)));

    puts("PASS: [1/7] 8.3 paths, legacy fallback + auto-unlink migration, and toc tar cache");
}

static void test_paywall_zero_disk_and_blocked_bits(void) {
    s_scenario = SCENARIO_PAYWALL;
    atomic_store(&s_uid11_downloads, 0);
    assert(weread_toc_sync("perf_pay") == ESP_OK);

    // Direct 402 leaves zero M/ or C/ files or directories
    assert(weread_chapter_download("perf_pay", 11) == WEREAD_ERR_PURCHASE);
    char m11[512], c11[512];
    assert(weread_chapter_manifest_path("perf_pay", 11, m11, sizeof(m11)) == ESP_OK);
    assert(wr_cache_path("perf_pay", "C/00/B.1", c11, sizeof(c11)) == ESP_OK);
    assert(!file_exists(m11) && !file_exists(c11));
    assert(atomic_load(&s_uid11_downloads) == 1);

    // Runtime prefetch hits 402 on ch1 (uid=11), sets stalled, avoids repeat retries, and jump-back to free chapter works
    assert(weread_chapter_download("perf_pay", 10) == ESP_OK);
    assert(weread_chapter_download("perf_pay", 13) == ESP_OK);
    weread_runtime_init();
    uint64_t sim = 1000;
    open_and_begin("weread://perf_pay", sim);
    weread_reader_tick("weread://perf_pay", 0, 0, 1, "c0", sim, true);
    for (int i = 0; i < 6; ++i) {
        sim += 1000;
        weread_reader_tick("weread://perf_pay", 0, 0, 1, "c0", sim, true);
        drain_worker();
    }
    assert(atomic_load(&s_uid11_downloads) == 2);
    assert(weread_reader_cache_forward_stalled());

    // Idle ticks while paywalled must not spin further 402 retries on uid=11
    for (int i = 0; i < 4; ++i) {
        sim += 5000;
        weread_reader_tick("weread://perf_pay", 0, 0, 1, "c0", sim, true);
        drain_worker();
    }
    assert(atomic_load(&s_uid11_downloads) == 2);

    // Re-enabling cache forward clears blocked_bits & paywall latch for one explicit retry
    weread_reader_cache_forward_set(true);
    assert(!weread_reader_cache_forward_stalled());
    sim += 1200;
    weread_reader_tick("weread://perf_pay", 0, 0, 1, "c0", sim, true);
    drain_worker();
    assert(atomic_load(&s_uid11_downloads) == 3);
    assert(weread_reader_cache_forward_stalled());

    // Jumping back to chapter 2->3 free chapter still succeeds cleanly
    assert(weread_chapter_cached("perf_pay", 13));
    weread_reader_end(sim + 100);
    book_weread_close();
    weread_runtime_stop();
    puts("PASS: [2/7] HTTP 402 zero-disk write, blocked_bits paywall latch & forward retry");
}

static void test_cached_bitmap_and_resumable_scan(void) {
    // Part A: CACHED.BIN persistence, instant reopen, serial append, TOC reorder
    s_scenario = SCENARIO_BITMAP;
    s_bitmap_appended = false;
    s_bitmap_reordered = false;
    s_cur_version = 100;
    assert(weread_toc_sync("perf_bit") == ESP_OK);
    for (uint32_t u = 20; u <= 23; ++u) assert(weread_chapter_download("perf_bit", u) == ESP_OK);

    weread_runtime_init();
    uint64_t sim = 1000;
    open_and_begin("weread://perf_bit", sim);
    for (int i = 0; i < 6; ++i) {
        sim += 1000;
        weread_reader_tick("weread://perf_bit", 0, 0, 1, "b", sim, true);
        drain_worker();
    }
    unsigned cached = 0, total = 0;
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 4 && total == 4);
    weread_reader_end(sim + 100);
    book_weread_close();

    char bin_path[512];
    assert(wr_cache_path("perf_bit", "S/CACHED.BIN", bin_path, sizeof(bin_path)) == ESP_OK);
    assert(file_exists(bin_path));

    // Reopen must load 4/4 immediately on weread_reader_begin BEFORE any tick/scan
    open_and_begin("weread://perf_bit", sim + 200);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 4 && total == 4);
    weread_reader_end(sim + 300);
    book_weread_close();

    // Serial append (+2 chapters) inherits the 4 cached prefix bits
    s_bitmap_appended = true;
    assert(weread_toc_sync("perf_bit") == ESP_OK);
    open_and_begin("weread://perf_bit", sim + 400);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 4 && total == 6);
    // Cloud jump to uncached chapter 24 (index 4) downloads & validates chapter AND marks bitmap bit cached before ready
    assert(!weread_reader_cached("weread://perf_bit", 4));
    s_cloud_prog_uid = 24;
    s_cloud_prog_idx = 5;
    assert(weread_runtime_start(WR_JOB_CLOUD_SYNC, "perf_bit", "20"));
    drain_worker();
    s_cloud_prog_uid = 0;
    s_cloud_prog_idx = 1;
    assert(weread_reader_cached("weread://perf_bit", 4));
    book_weread_clear_prepared();
    weread_reader_end(sim + 500);
    book_weread_close();

    // Prefix bitmap (4/6) must load only once per cache generation and reconcile suffix chapter 24 without re-setting cleared bit 1
    open_and_begin("weread://perf_bit", sim + 520);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 4 && total == 6);
    char ch21_man[512];
    assert(weread_chapter_manifest_path("perf_bit", 21, ch21_man, sizeof(ch21_man)) == ESP_OK);
    assert(!unlink(ch21_man));
    assert(!weread_reader_cached("weread://perf_bit", 1));
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 3 && total == 6);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_bit", "scan"));
    drain_worker();
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 4 && total == 6);
    weread_reader_end(sim + 550);
    book_weread_close();

    // Reordered TOC rejects old prefix hash
    s_bitmap_reordered = true;
    assert(weread_toc_sync("perf_bit") == ESP_OK);
    open_and_begin("weread://perf_bit", sim + 600);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 0 && total == 6);
    weread_reader_end(sim + 700);
    book_weread_close();

    // Verify missing book format from shelf/sync is populated cleanly from /book/info on open
    assert(weread_shelf_sync(true) == ESP_OK);
    weread_book_t fmt_bk = {0};
    assert(weread_shelf_find("perf_fmt", &fmt_bk) && fmt_bk.format[0] == 0);
    s_mock_info_format = "txt";
    weread_progress_t fmt_cloud = {0};
    assert(weread_progress_fetch_version("perf_fmt", &fmt_cloud, NULL, NULL) == ESP_OK);
    s_mock_info_format = NULL;
    assert(weread_shelf_find("perf_fmt", &fmt_bk) && !strcmp(fmt_bk.format, "txt"));

    // Verify WR_JOB_CACHE_BOOK unlinks stale S/CACHED.BIN when downloading remaining chapters
    assert(file_exists(bin_path));
    assert(weread_runtime_start(WR_JOB_CACHE_BOOK, "perf_bit", "shelf_cache"));
    drain_worker();
    assert(!file_exists(bin_path));
    open_and_begin("weread://perf_bit", sim + 800);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_bit", "scan"));
    drain_worker();
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 6 && total == 6);
    assert(file_exists(bin_path));
    weread_reader_end(sim + 900);
    book_weread_close();

    // Part B: Resumable scan Phase 1 (flat migrate) + scan_fg_active interrupt without error penalty
    s_scenario = SCENARIO_RESUME_SCAN;
    assert(weread_toc_sync("perf_scan") == ESP_OK);
    assert(write_minimal_cached_chapter("perf_scan", "chapters/v100-c30-g1", "Flat30") == ESP_OK);
    char leg30[512], bkt30[512];
    assert(weread_chapter_legacy_manifest_path("perf_scan", 30, leg30, sizeof(leg30)) == ESP_OK);
    assert(write_manifest_json(leg30, 30, 100, "chapters/v100-c30-g1") == ESP_OK);
    assert(write_minimal_cached_chapter("perf_scan", "C/02/20.1", "Bucket32") == ESP_OK);
    assert(weread_chapter_manifest_path("perf_scan", 32, bkt30, sizeof(bkt30)) == ESP_OK);
    assert(write_manifest_json(bkt30, 32, 100, "C/02/20.1") == ESP_OK);

    open_and_begin("weread://perf_scan", 1000);
    // Interrupt first scan via recent foreground input: scan aborts cleanly and does not increment failures
    weread_reader_input(true);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_scan", "scan"));
    drain_worker();
    assert(!weread_reader_cache_forward_stalled());
    // Wait out 600ms foreground scan hold, but hold s_fg_io_busy=true -> scan still yields cleanly!
    usleep(650000);
    weread_reader_set_fg_io(true);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_scan", "scan"));
    drain_worker();
    weread_reader_set_fg_io(false);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 0 && total == 2);
    // Clear s_fg_io_busy -> read-only scan completes to 2/2 without mutating leg30
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_scan", "scan"));
    drain_worker();
    weread_reader_tick("weread://perf_scan", 0, 0, 1, "s", 2000, true);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 2 && total == 2);
    assert(file_exists(leg30));
    assert(weread_chapter_manifest_path("perf_scan", 30, bkt30, sizeof(bkt30)) == ESP_OK);
    assert(!file_exists(bkt30));
    assert(wr_cache_path("perf_scan", "S/CACHED.BIN", bin_path, sizeof(bin_path)) == ESP_OK);
    assert(file_exists(bin_path));
    weread_reader_end(2100);
    book_weread_close();

    // Session 2 reopen loading S/CACHED.BIN MUST still allow reading legacy chapter-30.json!
    open_and_begin("weread://perf_scan", 2200);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 2 && total == 2);
    assert(weread_chapter_cached("perf_scan", 30));
    assert(weread_chapter_cached("perf_scan", 32));
    weread_reader_end(2300);
    book_weread_close();
    weread_runtime_stop();
    puts("PASS: [3-4/7] S/CACHED.BIN persistence, append inheritance, reorder reject & read-only resumable scan");
}

static void test_fg_yield_cap_and_idle_save(void) {
    s_scenario = SCENARIO_FG_YIELD;
    atomic_store(&s_slow_dl_ms, 0);
    assert(weread_toc_sync("perf_yield") == ESP_OK);
    assert(weread_chapter_download("perf_yield", 40) == ESP_OK);

    weread_runtime_init();
    uint64_t sim = 1000;
    open_and_begin("weread://perf_yield", sim);
    // Run cover warm + initial scan cleanly first
    for (int i = 0; i < 4; ++i) {
        if (i > 0) {
            sim += 1000;
            weread_reader_tick("weread://perf_yield", 0, 0, 1, "y", sim, true);
            drain_worker();
        }
    }

    // Subcase A: hold fg_io(true) on multi-entry zip preload -> yields briefly, then completes within 800ms cap
    char m41[512], m42[512];
    assert(weread_chapter_manifest_path("perf_yield", 41, m41, sizeof(m41)) == ESP_OK);
    assert(weread_chapter_manifest_path("perf_yield", 42, m42, sizeof(m42)) == ESP_OK);
    (void)unlink(m41);
    (void)unlink(m42);

    weread_reader_set_fg_io(true);
    assert(weread_reader_fg_io_active());
    uint64_t t0 = wall_ms();
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_yield", "1"));
    usleep(80000);
    // Still yielding while fg_io=true and under 800ms budget
    assert(weread_runtime_busy());
    // Clear fg_io -> finishes immediately rather than waiting full 800ms
    weread_reader_set_fg_io(false);
    drain_worker();
    uint64_t release_ms = wall_ms() - t0;
    assert(release_ms < 450);
    assert(weread_chapter_cached("perf_yield", 41));

    // Subcase B: keep fg_io(true) continuously -> 800ms cap allows preload to complete without deadlock
    weread_reader_end(sim + 200);
    book_weread_close();
    (void)unlink(m41);
    char bin_y[512];
    if (wr_cache_path("perf_yield", "S/CACHED.BIN", bin_y, sizeof(bin_y)) == ESP_OK) (void)unlink(bin_y);
    open_and_begin("weread://perf_yield", sim + 300);
    weread_reader_set_fg_io(true);
    uint64_t cap_t0 = wall_ms();
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_yield", "1"));
    drain_worker();
    uint64_t cap_ms = wall_ms() - cap_t0;
    weread_reader_set_fg_io(false);
    assert(cap_ms >= 700 && cap_ms < 2000);
    assert(weread_chapter_cached("perf_yield", 41));

    // Subcase C: foreground IO active must NOT prevent adoption via weread_reader_prepare (wakes immediately!)
    weread_reader_set_fg_io(true);
    atomic_store(&s_dl_entered, false);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_yield", "forward")); // downloads uid 42 at idx 2
    uint64_t wait_dl = wall_ms() + 1000;
    while (!atomic_load(&s_dl_entered) && wall_ms() < wait_dl) usleep(5000);
    uint64_t adopt_t0 = wall_ms();
    assert(weread_reader_prepare("weread://perf_yield", 2) == ESP_OK);
    uint64_t adopt_ms = wall_ms() - adopt_t0;
    weread_reader_set_fg_io(false);
    assert(adopt_ms < 450);
    assert(weread_chapter_cached("perf_yield", 42));

    // Subcase D: Tick skips sync SD write while WR_JOB_PREFETCH is busy, then persists pending move & active_ms when idle
    (void)unlink(m41);
    html_text_t ch2 = {0};
    size_t actual = 2;
    uint32_t ver = 0;
    assert(book_weread_load(2, NULL, NULL, &ch2) == ESP_OK);
    assert(book_weread_commit_loaded(&actual, &ver) == ESP_OK && actual == 2 && ver == 100);
    atomic_store(&s_slow_dl_ms, 400);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_yield", "1"));
    usleep(30000);
    assert(weread_runtime_busy() && !weread_reader_fg_io_active());
    weread_reader_navigated_version("weread://perf_yield", 2, 6, 75, "Moved 42", 100);
    weread_reader_tick("weread://perf_yield", 2, 6, 75, "Moved 42", sim + 1500, true);
    assert(weread_runtime_busy()); // still busy downloading uid 41!
    // Main UI thread did NOT flush synchronously during active worker job
    assert(weread_reader_pending_save());
    // Advance active ticks across worker busy period so active_ms accumulates >= 60s
    uint64_t tsim = sim + 1500;
    for (int s = 0; s < 35; ++s) {
        tsim += 1800;
        weread_reader_tick("weread://perf_yield", 2, 6, 75, "Moved 42", tsim, true);
    }
    drain_worker();
    // Next tick once worker is idle persists both chapter_uid=42 and reading_time >= 60 cleanly
    tsim += 1000;
    weread_reader_tick("weread://perf_yield", 2, 6, 75, "Moved 42", tsim, true);
    html_text_free(&ch2);
    weread_progress_t saved = {0};
    assert(weread_progress_load("perf_yield", &saved) == ESP_OK && saved.chapter_uid == 42 && saved.dirty && saved.reading_time >= 60);

    atomic_store(&s_slow_dl_ms, 0);
    weread_reader_end(tsim + 100);
    book_weread_close();
    weread_runtime_stop();
    puts("PASS: [5-6/7] fg_io yield + 800ms cap + adopt wakeup + idle save during active prefetch");
}

static void test_shared_and_private_css_layer(void) {
    s_scenario = SCENARIO_CSS_LAYER;
    assert(weread_toc_sync("perf_css") == ESP_OK);
    assert(book_weread_open("weread://perf_css") == ESP_OK);
    html_text_t ch0 = {0}, ch1 = {0}, ch2 = {0};
    assert(weread_chapter_download("perf_css", 10) == ESP_OK);
    assert(book_weread_load(0, NULL, NULL, &ch0) == ESP_OK);
    bool seen_shared0 = false;
    for (size_t i = 0; i < ch0.count; ++i) {
        const char *line = ch0.utf8 + ch0.blocks[i].offset;
        if (!strncmp(line, "共享样式", strlen("共享样式"))) { assert(ch0.blocks[i].align == 1); seen_shared0 = true; }
    }
    assert(seen_shared0);
    html_text_free(&ch0);

    assert(weread_chapter_download("perf_css", 11) == ESP_OK);
    assert(book_weread_load(1, NULL, NULL, &ch1) == ESP_OK);
    bool seen_shared1 = false, seen_priv1 = false;
    for (size_t i = 0; i < ch1.count; ++i) {
        const char *line = ch1.utf8 + ch1.blocks[i].offset;
        if (!strncmp(line, "继承共享", strlen("继承共享"))) { assert(ch1.blocks[i].align == 1); seen_shared1 = true; }
        if (!strncmp(line, "私有右对齐", strlen("私有右对齐"))) { assert(ch1.blocks[i].align == 2); seen_priv1 = true; }
    }
    assert(seen_shared1 && seen_priv1);
    html_text_free(&ch1);

    assert(weread_chapter_download("perf_css", 12) == ESP_OK);
    assert(book_weread_load(2, NULL, NULL, &ch2) == ESP_OK);
    bool seen_shared2 = false, seen_unpriv2 = false;
    for (size_t i = 0; i < ch2.count; ++i) {
        const char *line = ch2.utf8 + ch2.blocks[i].offset;
        if (!strncmp(line, "三章共享", strlen("三章共享"))) { assert(ch2.blocks[i].align == 1); seen_shared2 = true; }
        if (!strncmp(line, "不应右对齐", strlen("不应右对齐"))) { assert(ch2.blocks[i].align != 2); seen_unpriv2 = true; }
    }
    assert(seen_shared2 && seen_unpriv2);
    html_text_free(&ch2);
    book_weread_close();
    puts("PASS: [7/7] shared res/ CSS reused across chapters while private chapter CSS swaps cleanly");
}

static void test_mixed_40_scan_and_legacy_progress(void) {
    s_scenario = SCENARIO_MIXED_40;
    assert(weread_toc_sync("perf_mix") == ESP_OK);
    for (unsigned i = 0; i < 40; ++i) {
        uint32_t uid = 101u + i;
        char dir_rel[64], body_txt[64], mpath[512];
        snprintf(dir_rel, sizeof(dir_rel), "chapters/v100-c%u-g1", (unsigned)uid);
        snprintf(body_txt, sizeof(body_txt), "Mixed-%u", (unsigned)uid);
        assert(write_minimal_cached_chapter("perf_mix", dir_rel, body_txt) == ESP_OK);
        if (i & 1u) {
            assert(weread_chapter_manifest_path("perf_mix", uid, mpath, sizeof(mpath)) == ESP_OK);
        } else {
            assert(weread_chapter_legacy_manifest_path("perf_mix", uid, mpath, sizeof(mpath)) == ESP_OK);
        }
        assert(write_manifest_json(mpath, uid, 100, dir_rel) == ESP_OK);
    }
    // Seed a legacy <bookId>/progress.json record belonging to current vid "123"
    char leg_prog[512], leg_arch[512], new_prog[512], arch_123[512];
    assert(wr_cache_path("perf_mix", "progress.json", leg_prog, sizeof(leg_prog)) == ESP_OK);
    assert(wr_cache_path("perf_mix", "progress.json.123", leg_arch, sizeof(leg_arch)) == ESP_OK);
    assert(wr_cache_path("perf_mix", "P/progress.json", new_prog, sizeof(new_prog)) == ESP_OK);
    assert(wr_cache_path("perf_mix", "P/progress.json.123", arch_123, sizeof(arch_123)) == ESP_OK);
    cJSON *lp = cJSON_CreateObject(), *sync = cJSON_CreateObject();
    assert(lp && sync && wr_set_owner(lp));
    cJSON_AddStringToObject(lp, "bookId", "perf_mix");
    cJSON_AddNumberToObject(lp, "chapterUid", 101);
    cJSON_AddNumberToObject(lp, "chapterIdx", 1);
    cJSON_AddNumberToObject(lp, "chapterOffset", 4);
    cJSON_AddNumberToObject(lp, "progress", 12);
    cJSON_AddNumberToObject(lp, "readingTime", 15);
    cJSON_AddNumberToObject(lp, "bookVersion", 100);
    cJSON_AddNumberToObject(lp, "updateTime", 1700000100);
    cJSON_AddNumberToObject(lp, "lastReportMs", 5000);
    cJSON_AddNumberToObject(lp, "pendingPages", 1);
    cJSON_AddBoolToObject(lp, "dirty", true);
    cJSON_AddBoolToObject(lp, "positionPending", true);
    cJSON_AddStringToObject(lp, "summary", "LegacyMix");
    cJSON_AddNumberToObject(sync, "revision", 2);
    cJSON_AddNumberToObject(sync, "uid", 101);
    cJSON_AddNumberToObject(sync, "index", 1);
    cJSON_AddNumberToObject(sync, "offset", 0);
    cJSON_AddNumberToObject(sync, "version", 100);
    cJSON_AddBoolToObject(sync, "known", true);
    cJSON_AddBoolToObject(sync, "conflict", false);
    cJSON_AddNumberToObject(sync, "retryAfter", 0);
    cJSON_AddNumberToObject(sync, "attempts", 0);
    cJSON_AddItemToObject(lp, "sync", sync);
    assert(wr_write_json(leg_prog, lp) == ESP_OK);
    // Also place an older legacy archive progress.json.123; active legacy progress.json must take priority over it!
    cJSON_SetNumberValue(cJSON_GetObjectItemCaseSensitive(lp, "chapterOffset"), 1);
    assert(wr_write_json(leg_arch, lp) == ESP_OK);
    cJSON_Delete(lp);

    weread_progress_t loaded = {0};
    assert(weread_progress_load("perf_mix", &loaded) == ESP_OK && loaded.chapter_uid == 101 && loaded.chapter_offset == 4);
    assert(!unlink(leg_arch));
    // Saving migrates to P/progress.json
    weread_progress_t delta = { .chapter_uid = 102, .chapter_index = 2, .chapter_offset = 8, .progress = 20, .reading_time = 3, .pending_pages = 1 };
    strcpy(delta.summary, "MovedMix");
    bool noted = false;
    assert(weread_progress_store_version("perf_mix", &delta, true, 100, 1700000200, &noted) == ESP_OK && noted);
    assert(file_exists(new_prog));

    // Also test foreign-owner archival from legacy <bookId>/progress.json when P/progress.json does not exist yet
    assert(!unlink(new_prog));
    char new_prev[528];
    if (snprintf(new_prev, sizeof(new_prev), "%s.previous", new_prog) < (int)sizeof(new_prev)) (void)unlink(new_prev);
    weread_auth_session_t s2 = {0};
    strcpy(s2.vid, "456"); strcpy(s2.access_token, "tok2"); strcpy(s2.refresh_token, "ref2"); strcpy(s2.device_id, "dev-perf2");
    assert(weread_auth_save_session(&s2) == ESP_OK && weread_auth_load_session(&s2) == ESP_OK);
    weread_progress_t foreign_cloud = { .chapter_uid = 101, .chapter_index = 1, .chapter_offset = 1, .progress = 5, .book_version = 100 };
    strcpy(foreign_cloud.summary, "Acc456");
    assert(weread_progress_select("perf_mix", &foreign_cloud, true) == ESP_OK);
    assert(file_exists(arch_123)); // Vid 123's legacy progress.json preserved into P/progress.json.123!

    // Restore vid "123" and run full O(N) read-only mixed scan
    strcpy(s2.vid, "123"); strcpy(s2.access_token, "tok"); strcpy(s2.refresh_token, "ref"); strcpy(s2.device_id, "dev-perf");
    assert(weread_auth_save_session(&s2) == ESP_OK && weread_auth_load_session(&s2) == ESP_OK);
    weread_runtime_init();
    open_and_begin("weread://perf_mix", 3000);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_mix", "scan"));
    drain_worker();
    unsigned cached = 0, total = 0;
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 40 && total == 40);
    assert(weread_reader_offline() == 39);
    // Legacy chapter-101.json untouched
    char leg101[512], mix_bin[512];
    assert(weread_chapter_legacy_manifest_path("perf_mix", 101, leg101, sizeof(leg101)) == ESP_OK);
    assert(file_exists(leg101));
    assert(wr_cache_path("perf_mix", "S/CACHED.BIN", mix_bin, sizeof(mix_bin)) == ESP_OK);
    assert(file_exists(mix_bin));
    weread_reader_end(3100);
    book_weread_close();

    // Reopen Session 2 from S/CACHED.BIN and verify all 40 chapters remain cached & readable
    open_and_begin("weread://perf_mix", 3200);
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 40 && total == 40);
    for (unsigned i = 0; i < 40; ++i) assert(weread_chapter_cached("perf_mix", 101u + i));
    weread_reader_end(3300);
    book_weread_close();
    weread_runtime_stop();
    puts("PASS: [8/8] 40-chapter mixed read-only O(N) scan + legacy progress.json migration & foreign-owner archive");
}

static void test_legacy_previous_and_sample_fallback(void) {
    s_scenario = SCENARIO_LEGACY_PREV_AND_SAMPLE;
    assert(weread_toc_sync("perf_prev") == ESP_OK);
    for (unsigned i = 0; i < 10; ++i) {
        uint32_t uid = 101u + i;
        char dir_rel[64], body_txt[64], mpath[512], ppath[544];
        snprintf(dir_rel, sizeof(dir_rel), i == 5 ? "chapters/v100-c%u" : "chapters/v100-c%u-g1", (unsigned)uid);
        snprintf(body_txt, sizeof(body_txt), "Prev-%u", (unsigned)uid);
        assert(write_minimal_cached_chapter("perf_prev", dir_rel, body_txt) == ESP_OK);
        assert(weread_chapter_legacy_manifest_path("perf_prev", uid, mpath, sizeof(mpath)) == ESP_OK);
        assert(write_manifest_json(mpath, uid, 100, dir_rel) == ESP_OK);
        if (i == 0 || i == 3) {
            // Interrupted FAT rename leaves only chapter-<uid>.json.previous
            snprintf(ppath, sizeof(ppath), "%s.previous", mpath);
            assert(!rename(mpath, ppath));
        }
        if (i == 2 || i == 3) {
            // Both damaged primary manifest chapter (i==2, uid 103) and backup-only chapter (i==3, uid 104) with missing position.map must NOT be marked cached even when first/mid/last pass!
            char bad_map[512];
            assert(wr_cache_path("perf_prev", i == 2 ? "chapters/v100-c103-g1/position.map" : "chapters/v100-c104-g1/position.map",
                                 bad_map, sizeof(bad_map)) == ESP_OK);
            assert(!unlink(bad_map));
        }
    }
    assert(weread_chapter_cached("perf_prev", 101));
    assert(weread_chapter_cached("perf_prev", 106));
    assert(!weread_chapter_cached("perf_prev", 103));
    assert(!weread_chapter_cached("perf_prev", 104));

    weread_runtime_init();
    open_and_begin("weread://perf_prev", 4000);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_prev", "scan"));
    drain_worker();
    unsigned cached = 0, total = 0;
    weread_reader_cached_progress(&cached, &total);
    // Chapters 0..1,4..9 (including older non-gN ch 5 / uid 106) are cached (8/10); damaged primary ch 2 (uid 103) and backup-only ch 3 (uid 104) are rejected!
    assert(cached == 8 && total == 10);
    assert(weread_chapter_cached("perf_prev", 101));
    assert(weread_reader_chapter_cached("weread://perf_prev", 0));
    assert(!weread_reader_chapter_cached("weread://perf_prev", 2));
    assert(weread_reader_chapter_cached("weread://perf_prev", 5));
    assert(!weread_reader_chapter_cached("weread://perf_prev", 3));
    weread_reader_end(4100);
    book_weread_close();

    // Rewrite S/CACHED.BIN as an old WRC1 (0x57524331) bitmap with LEGACY_ABSENT=1 & 0 cached bits; verify upgrade invalidates & rescans!
    typedef struct {
        uint32_t magic;
        uint32_t book_version;
        uint64_t vid_fnv64;
        uint32_t saved_total;
        uint32_t flags;
        uint64_t prefix_uids_fnv64;
        uint32_t crc32;
    } perf_bmp_hdr_t;
    char bin_path[512];
    assert(wr_cache_path("perf_prev", "S/CACHED.BIN", bin_path, sizeof(bin_path)) == ESP_OK);
    uint8_t raw_bin[64] = {0};
    FILE *bf = fopen(bin_path, "rb");
    assert(bf);
    size_t blen = fread(raw_bin, 1, sizeof(raw_bin), bf);
    assert(!fclose(bf) && blen == sizeof(perf_bmp_hdr_t) + 2u);
    perf_bmp_hdr_t hdr = {0};
    memcpy(&hdr, raw_bin, sizeof(hdr));
    hdr.magic = UINT32_C(0x57524331);
    hdr.flags = UINT32_C(1);
    hdr.crc32 = 0;
    memcpy(raw_bin, &hdr, sizeof(hdr));
    memset(raw_bin + sizeof(hdr), 0, 2u);
    hdr.crc32 = (uint32_t)crc32(0L, raw_bin, (uInt)blen);
    memcpy(raw_bin, &hdr, sizeof(hdr));
    assert(wr_write_bytes(bin_path, raw_bin, blen) == ESP_OK);

    open_and_begin("weread://perf_prev", 4200);
    assert(weread_runtime_start(WR_JOB_PREFETCH, "perf_prev", "scan"));
    drain_worker();
    weread_reader_cached_progress(&cached, &total);
    assert(cached == 8 && total == 10);
    assert(weread_chapter_cached("perf_prev", 101));
    assert(weread_reader_chapter_cached("weread://perf_prev", 0));
    assert(!weread_reader_chapter_cached("weread://perf_prev", 2));
    assert(weread_reader_chapter_cached("weread://perf_prev", 5));
    assert(!weread_reader_chapter_cached("weread://perf_prev", 3));
    bf = fopen(bin_path, "rb");
    assert(bf);
    blen = fread(raw_bin, 1, sizeof(raw_bin), bf);
    assert(!fclose(bf) && blen == sizeof(perf_bmp_hdr_t) + 2u);
    memcpy(&hdr, raw_bin, sizeof(hdr));
    assert(hdr.magic == UINT32_C(0x57524332));
    weread_reader_end(4300);
    book_weread_close();
    weread_runtime_stop();
    puts("PASS: [9/9] unsampled .previous-only damaged chapter rejected & stale WRC1 bitmap rebuilt as WRC2");
}

int main(int argc, char **argv) {
    assert(argc == 4);
    snprintf(s_root, sizeof(s_root), "%s", argv[1]);
    snprintf(s_zip_dir, sizeof(s_zip_dir), "%s", argv[2]);
    snprintf(s_enc_key, sizeof(s_enc_key), "%s", argv[3]);
    assert(!setenv("WEREAD_STORAGE_ROOT", s_root, 1));
    setup_auth();
    test_83_paths_and_legacy_migration();
    test_paywall_zero_disk_and_blocked_bits();
    test_cached_bitmap_and_resumable_scan();
    test_fg_yield_cap_and_idle_save();
    test_shared_and_private_css_layer();
    test_mixed_40_scan_and_legacy_progress();
    test_legacy_previous_and_sample_fallback();
    puts("All test_weread_cache_perf checks passed cleanly!");
    return 0;
}
