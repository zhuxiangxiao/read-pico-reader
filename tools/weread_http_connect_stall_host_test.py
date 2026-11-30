#!/usr/bin/env python3
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""Verify WeRead connect-stall retry budgets (15s and 65s long-poll) and pool lifetime guards."""
import os
from pathlib import Path
import subprocess
import tempfile
from home_cover_cache_host_test import function

ROOT = Path(__file__).resolve().parents[1]
CLIENT_PATH = ROOT / 'main/weread/weread_client.c'
STABLE_CN_FN = function('http_stable_common_name', CLIENT_PATH)
POLL_INC = ROOT / 'main/weread/weread_http_poll.inc'

C_TEST = r'''
#define _DEFAULT_SOURCE
#define WEREAD_TEST_ASYNC_HTTP 1
#define WEREAD_TEST_CONNECT_STALL 1
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_client.h"

typedef bool (*weread_cancel_fn)(void *);
static uint64_t g_now_ms = 1000;
static bool g_cancelled = false;
static unsigned g_open_calls = 0;
static unsigned g_close_calls = 0;
static unsigned g_connect_on_attempt = 0;
static int g_header_eagain_polls = 0;
static void (*g_event_cb)(esp_http_client_event_t *) = NULL; /* compat unused */
static int (*g_poll_event)(esp_http_client_event_t *) = NULL;
static void *g_poll_event_ctx = NULL;
static bool g_header_restart_trigger = false;

static int (*s_timeout_budget)(void *) = NULL;
static void *s_timeout_ctx = NULL;

static uint64_t client_now_ms(void) { return g_now_ms; }
static bool weread_client_cancelled(void) { return g_cancelled; }
static void weread_client_yield_for_display(weread_cancel_fn cancel, void *ctx) { (void)cancel; (void)ctx; }
static void *wr_alloc(size_t n) { return calloc(1, n ? n : 1); }
static int request_default_timeout_ms(const char *url) {
    return strstr(url, "/connect/l/qrconnect") ? 65000 : 15000;
}
unsigned weread_test_http_idle_ms(const char *url) { (void)url; return 0; }
esp_err_t weread_test_http_dns(const char *host, char *out, size_t cap, weread_cancel_fn c, void *ctx, uint64_t dl) {
    (void)host; (void)c; (void)ctx; (void)dl;
    snprintf(out, cap, "203.0.113.10");
    return ESP_OK;
}

/* Mock esp_http_client and select */
static struct esp_http_client { int dummy; } g_client;
int esp_http_client_get_socket(esp_http_client_handle_t client) { (void)client; return -1; }
esp_err_t esp_http_client_close(esp_http_client_handle_t client) { (void)client; ++g_close_calls; return ESP_OK; }
esp_err_t esp_http_client_open(esp_http_client_handle_t client, int write_len) {
    (void)client; (void)write_len;
    ++g_open_calls;
    if (g_header_restart_trigger) {
        errno = 0;
        return ESP_ERR_HTTP_EAGAIN;
    }
    if (g_close_calls + 1 >= g_connect_on_attempt) {
        if (g_poll_event) {
            esp_http_client_event_t ev = { .event_id = HTTP_EVENT_ON_CONNECTED, .user_data = g_poll_event_ctx };
            g_poll_event(&ev);
        }
        return ESP_OK;
    }
    errno = 0;
    return ESP_ERR_HTTP_EAGAIN;
}
int esp_http_client_write(esp_http_client_handle_t c, const char *d, int n) { (void)c; (void)d; return n; }
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c) {
    (void)c;
    if (g_header_eagain_polls > 0) {
        --g_header_eagain_polls;
        g_now_ms += 2000; /* Advance time past 15s total while waiting on long-poll headers */
        errno = EAGAIN;
        return -ESP_ERR_HTTP_EAGAIN;
    }
    return 0;
}
int esp_http_client_read(esp_http_client_handle_t c, char *d, int n) { (void)c; (void)d; (void)n; return 0; }

/* Advance virtual clock in nanosleep inside http_poll_pause() */
static int test_nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)req; (void)rem;
    g_now_ms += 500;
    return 0;
}
#define nanosleep test_nanosleep

''' + STABLE_CN_FN + '\n#include "' + str(POLL_INC) + '"\n' + r'''

int main(void) {
    (void)g_event_cb;
    (void)http_poll_write;
    (void)http_poll_read;
    (void)http_poll_host;
    (void)http_poll_error;

    /* 1. http_stable_common_name returns static strings for poolable hosts, and non-numeric host != ip. */
    const char *cn1 = http_stable_common_name("i.weread.qq.com");
    const char *cn2 = http_stable_common_name("I.WEREAD.QQ.COM");
    const char *cn3 = http_stable_common_name("res.weread.qq.com");
    assert(cn1 == cn2 && strcmp(cn1, "i.weread.qq.com") == 0);
    assert(strcmp(cn3, "res.weread.qq.com") == 0);

    /* 2. 65s long-poll connect stall retries at 3.5s WITHOUT shrinking deadline to 11.5s/8s,
     * and once connected, >15s header silence still succeeds within 65s! */
    g_now_ms = 10000;
    g_open_calls = g_close_calls = 0;
    g_connect_on_attempt = 3; /* Fail first 2 TCP attempts (~7s elapsed), succeed on 3rd */
    g_header_eagain_polls = 10; /* 10 * 2s = 20s wait on headers (>15s!) */
    g_header_restart_trigger = false;
    http_poll_t *p = NULL;
    assert(http_poll_prepare("https://long.open.weixin.qq.com/connect/l/qrconnect?uuid=u1", true, NULL, NULL, &p) == ESP_OK);
    assert(p && p->idle_ms == 65000);
    uint64_t expected_deadline = g_now_ms + 65000;
    assert(p->deadline == expected_deadline);
    esp_http_client_config_t cfg = {0};
    http_poll_config(p, &cfg);
    g_poll_event = cfg.event_handler;
    g_poll_event_ctx = cfg.user_data;
    assert(http_poll_open(&g_client, 0, p) == ESP_OK);
    assert(g_close_calls == 2); /* Two 3.5s connect-stall retries fired for 65s long-poll */
    assert(p->deadline >= g_now_ms + 60000); /* Never truncated to 8s/11.5s */
    assert(http_poll_headers(&g_client, p) == 0); /* 20s server silence > 15s did not time out */
    free(p);

    /* 3. Standard 15s request also retries at 3.5s and respects original connect_deadline without extending it. */
    g_now_ms = 20000;
    g_open_calls = g_close_calls = 0;
    g_connect_on_attempt = 2;
    g_header_eagain_polls = 0;
    assert(http_poll_prepare("https://open.weixin.qq.com/connect/sdk/qrconnect?appid=1", true, NULL, NULL, &p) == ESP_OK);
    assert(p && p->idle_ms == 15000);
    cfg = (esp_http_client_config_t){0};
    http_poll_config(p, &cfg);
    assert(strcmp(cfg.common_name, "open.weixin.qq.com") == 0);
    g_poll_event = cfg.event_handler;
    g_poll_event_ctx = cfg.user_data;
    assert(http_poll_open(&g_client, 0, p) == ESP_OK);
    assert(g_close_calls == 1);
    free(p);

    /* 4. Pooled reused handle hitting header-restart aborts immediately with ESP_FAIL instead of closing/reconnecting in-place. */
    g_now_ms = 30000;
    g_open_calls = g_close_calls = 0;
    g_header_restart_trigger = true;
    assert(http_poll_prepare("https://i.weread.qq.com/shelf/sync", true, NULL, NULL, &p) == ESP_OK);
    cfg = (esp_http_client_config_t){0};
    http_poll_config(p, &cfg);
    assert(cfg.common_name == cn1); /* Points to static literal, not p->host! */
    p->connected = true;
    p->reused = true;
    assert(http_poll_open(&g_client, 0, p) == ESP_FAIL);
    assert(g_close_calls == 0); /* Did not reconnect pooled handle in-place */
    http_poll_reset(p);
    assert(!p->reused && !p->connected);
    free(p);

    puts("PASS: WeRead connect-stall 15s/65s deadlines and pool common_name/reused lifetime guards");
    return 0;
}
'''


def main() -> None:
    with tempfile.TemporaryDirectory(prefix='weread-stall-test-') as tmp:
        tmp_path = Path(tmp)
        c_file = tmp_path / 'test.c'
        bin_file = tmp_path / 'test'
        c_file.write_text(C_TEST, encoding='utf-8')
        cc = os.environ.get('CC', 'cc')
        subprocess.run(
            [
                cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-deprecated-declarations',
                '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                '-Imain/weread', '-Itools/weread_stubs',
                str(c_file), '-o', str(bin_file),
            ],
            cwd=ROOT,
            check=True,
        )
        subprocess.run([str(bin_file)], check=True, timeout=10)


if __name__ == '__main__':
    main()
