#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 kiikoread
# SPDX-License-Identifier: Apache-2.0
"""Verify prepare_esp_tls.py against real/synthetic SDKs and compile-test ESP_TLS_CONNECTING."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from prepare_esp_tls import NEW_CONNECTING, OLD_ASYNC_TRANSPORT, OLD_CONNECTING, prepare


SYNTHETIC_ESP_TLS = (
    '#include <errno.h>\n'
    'static int esp_tls_low_level_conn(void) {\n'
    '    case ESP_TLS_INIT:\n'
    '        break;\n'
    '    case ESP_TLS_CONNECTING:\n'
    + OLD_CONNECTING + '\n'
    '        /* By now, the connection has been established */\n'
    '        break;\n'
    '    case ESP_TLS_HANDSHAKE:\n'
    '        break;\n'
    '}\n'
)

SYNTHETIC_TRANSPORT = (
    'static int esp_tls_connect_async(esp_transport_handle_t t) {\n'
    '    if (ssl->conn_state == TRANS_SSL_CONNECTING) {\n'
    '        int progress = esp_tls_conn_new_async(host, strlen(host), port, &ssl->cfg, ssl->tls);\n'
    + OLD_ASYNC_TRANSPORT + '\n'
    '    }\n'
    '    return 0;\n'
    '}\n'
    'static inline int ssl_connect_async(esp_transport_handle_t t) {\n'
    '    return 0;\n'
    '}\n'
)


def make_sdk_tree(root: Path, esp_tls_src: str, transport_src: str) -> None:
    p1 = root / 'components/esp-tls/esp_tls.c'
    p2 = root / 'components/tcp_transport/transport_ssl.c'
    p1.parent.mkdir(parents=True, exist_ok=True)
    p2.parent.mkdir(parents=True, exist_ok=True)
    p1.write_text(esp_tls_src, encoding='utf-8')
    p2.write_text(transport_src, encoding='utf-8')


def run_c_behavior_harness(patched_esp_tls: Path, temp_dir: Path) -> None:
    text = patched_esp_tls.read_text(encoding='utf-8')
    start = text.index('    case ESP_TLS_CONNECTING:')
    end = text.index('        /* By now, the connection has been established */', start)
    connecting_branch = text[start:end]

    harness = f'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>

#define TAG "esp-tls"
#define ESP_LOGD(...) do {{}} while (0)
enum {{
    ESP_TLS_CONNECTING = 1,
    ESP_TLS_HANDSHAKE = 2,
    ESP_TLS_FAIL = 3,
}};
enum {{
    ESP_TLS_ERR_TYPE_SYSTEM = 1,
    ESP_TLS_ERR_TYPE_ESP = 2,
}};
enum {{
    ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST = 0x8004,
    ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED = 0x8005,
}};
typedef struct {{
    bool non_block;
    int timeout_ms;
}} esp_tls_cfg_t;
typedef struct {{
    int last_sys_err;
    int last_esp_err;
}} mock_err_t;
typedef struct {{
    int sockfd;
    fd_set rset;
    fd_set wset;
    int conn_state;
    mock_err_t *error_handle;
}} esp_tls_t;

#define ESP_INT_EVENT_TRACKER_CAPTURE(h, t, code) do {{ \\
    if ((t) == ESP_TLS_ERR_TYPE_SYSTEM) (h)->last_sys_err = (code); \\
    else if ((t) == ESP_TLS_ERR_TYPE_ESP) (h)->last_esp_err = (code); \\
}} while (0)

static void ms_to_timeval(int timeout_ms, struct timeval *tv) {{
    tv->tv_sec = timeout_ms / 1000;
    tv->tv_usec = (timeout_ms % 1000) * 1000;
}}

static int g_select_mode = 0;
static int g_select_calls = 0;
static int g_sockopt_ret = 0;
static int g_sockopt_err = 0;
static int g_sockopt_errno = 0;

static int fake_select(int nfds, fd_set *r, fd_set *w, fd_set *e, struct timeval *tv) {{
    (void)e;
    assert(nfds == 6);
    assert(tv && tv->tv_sec == 0 && tv->tv_usec == 50000);
    assert(r && FD_ISSET(5, r));
    assert(w && FD_ISSET(5, w));
    ++g_select_calls;
    if (g_select_mode == 0 && g_select_calls == 1) {{
        /* Simulate lwip_select() zeroing both sets on timeout. */
        FD_ZERO(r);
        FD_ZERO(w);
        return 0;
    }}
    if (g_select_mode == 1 && g_select_calls == 1) {{
        errno = EINTR;
        return -1;
    }}
    if (g_select_mode == 2) {{
        errno = EBADF;
        return -1;
    }}
    FD_ZERO(r);
    FD_SET(5, w);
    return 1;
}}

static int fake_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen) {{
    assert(fd == 5 && level == SOL_SOCKET && optname == SO_ERROR && *optlen == sizeof(int));
    if (g_sockopt_ret < 0) {{
        errno = g_sockopt_errno;
        return -1;
    }}
    *(int *)optval = g_sockopt_err;
    return 0;
}}

#define select fake_select
#define getsockopt fake_getsockopt

static int step_connecting(esp_tls_t *tls, const esp_tls_cfg_t *cfg) {{
    switch (tls->conn_state) {{
{connecting_branch}
        tls->conn_state = ESP_TLS_HANDSHAKE;
        return 1;
    default:
        return -1;
    }}
}}

int main(void) {{
    esp_tls_cfg_t cfg = {{ .non_block = true, .timeout_ms = 50 }};
    mock_err_t err = {{0}};
    esp_tls_t tls = {{ .sockfd = 5, .conn_state = ESP_TLS_CONNECTING, .error_handle = &err }};

    /* 1. First poll times out and lwIP zeroes rset/wset; second poll must rebuild sets and succeed. */
    g_select_mode = 0; g_select_calls = 0; g_sockopt_ret = 0; g_sockopt_err = 0;
    assert(step_connecting(&tls, &cfg) == 0);
    assert(!FD_ISSET(5, &tls.rset) && !FD_ISSET(5, &tls.wset));
    assert(step_connecting(&tls, &cfg) == 1);
    assert(tls.conn_state == ESP_TLS_HANDSHAKE && g_select_calls == 2);

    /* 2. select() returning EINTR returns 0 (retryable) and next call succeeds. */
    g_select_mode = 1; g_select_calls = 0;
    tls = (esp_tls_t){{ .sockfd = 5, .conn_state = ESP_TLS_CONNECTING, .error_handle = &err }};
    assert(step_connecting(&tls, &cfg) == 0);
    assert(step_connecting(&tls, &cfg) == 1);

    /* 3. Non-EINTR select() failure transitions to ESP_TLS_FAIL and captures errno. */
    g_select_mode = 2; g_select_calls = 0; memset(&err, 0, sizeof(err));
    tls = (esp_tls_t){{ .sockfd = 5, .conn_state = ESP_TLS_CONNECTING, .error_handle = &err }};
    assert(step_connecting(&tls, &cfg) == -1);
    assert(tls.conn_state == ESP_TLS_FAIL && err.last_sys_err == EBADF);
    assert(err.last_esp_err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST);

    /* 4. getsockopt(SO_ERROR) reporting ECONNREFUSED fails and records error. */
    g_select_mode = 3; g_select_calls = 0; g_sockopt_ret = 0; g_sockopt_err = ECONNREFUSED;
    memset(&err, 0, sizeof(err));
    tls = (esp_tls_t){{ .sockfd = 5, .conn_state = ESP_TLS_CONNECTING, .error_handle = &err }};
    assert(step_connecting(&tls, &cfg) == -1);
    assert(tls.conn_state == ESP_TLS_FAIL && err.last_sys_err == ECONNREFUSED);
    assert(err.last_esp_err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST);

    /* 5. getsockopt() failing transitions to ESP_TLS_FAIL and captures ENOTSOCK. */
    g_select_mode = 3; g_select_calls = 0; g_sockopt_ret = -1; g_sockopt_errno = ENOTSOCK;
    memset(&err, 0, sizeof(err));
    tls = (esp_tls_t){{ .sockfd = 5, .conn_state = ESP_TLS_CONNECTING, .error_handle = &err }};
    assert(step_connecting(&tls, &cfg) == -1);
    assert(tls.conn_state == ESP_TLS_FAIL && err.last_sys_err == ENOTSOCK);
    assert(err.last_esp_err == ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED);

    puts("PASS: esp_tls ESP_TLS_CONNECTING rebuilds fd sets and checks select/SO_ERROR errors");
    return 0;
}}
'''
    c_path = temp_dir / 'esp_tls_connecting_test.c'
    bin_path = temp_dir / 'esp_tls_connecting_test'
    c_path.write_text(harness, encoding='utf-8')
    cc = os.environ.get('CC', 'cc')
    subprocess.run(
        [cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined', str(c_path), '-o', str(bin_path)],
        check=True,
    )
    subprocess.run([str(bin_path)], check=True)


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        syn = tmp_path / 'synthetic'
        make_sdk_tree(syn, SYNTHETIC_ESP_TLS, SYNTHETIC_TRANSPORT)
        prepare(syn)
        p1 = (syn / 'components/esp-tls/esp_tls.c').read_text(encoding='utf-8')
        p2 = (syn / 'components/tcp_transport/transport_ssl.c').read_text(encoding='utf-8')
        assert NEW_CONNECTING in p1
        assert 'esp_transport_set_errors(t, esp_tls_error_handle);' in p2
        prepare(syn)
        assert (syn / 'components/esp-tls/esp_tls.c').read_text(encoding='utf-8') == p1
        assert (syn / 'components/tcp_transport/transport_ssl.c').read_text(encoding='utf-8') == p2
        run_c_behavior_harness(syn / 'components/esp-tls/esp_tls.c', tmp_path)

        bad = tmp_path / 'bad'
        make_sdk_tree(bad, SYNTHETIC_ESP_TLS.replace('select(tls->sockfd + 1', 'poll_wait('), SYNTHETIC_TRANSPORT)
        try:
            prepare(bad)
        except ValueError:
            pass
        else:
            raise AssertionError('Expected ValueError when SDK esp_tls layout is unrecognized')

        bad2 = tmp_path / 'bad2'
        make_sdk_tree(bad2, SYNTHETIC_ESP_TLS, SYNTHETIC_TRANSPORT.replace('esp_tls_conn_destroy', 'unknown_destroy'))
        try:
            prepare(bad2)
        except ValueError:
            assert (bad2 / 'components/esp-tls/esp_tls.c').read_text(encoding='utf-8') == SYNTHETIC_ESP_TLS
        else:
            raise AssertionError('Expected ValueError when SDK transport_ssl layout is unrecognized')

        for candidate in [os.environ.get('IDF_PATH'), '/Users/skyzhu/esp/esp-idf']:
            if not candidate:
                continue
            sdk_dir = Path(candidate).expanduser()
            real_tls = sdk_dir / 'components/esp-tls/esp_tls.c'
            real_trans = sdk_dir / 'components/tcp_transport/transport_ssl.c'
            try:
                has_real = real_tls.is_file() and real_trans.is_file()
            except OSError:
                continue
            if has_real:
                real_copy = tmp_path / 'real-sdk'
                make_sdk_tree(real_copy, real_tls.read_text(encoding='utf-8'), real_trans.read_text(encoding='utf-8'))
                prepare(real_copy)
                once_tls = (real_copy / 'components/esp-tls/esp_tls.c').read_text(encoding='utf-8')
                once_trans = (real_copy / 'components/tcp_transport/transport_ssl.c').read_text(encoding='utf-8')
                prepare(real_copy)
                assert (real_copy / 'components/esp-tls/esp_tls.c').read_text(encoding='utf-8') == once_tls
                assert (real_copy / 'components/tcp_transport/transport_ssl.c').read_text(encoding='utf-8') == once_trans
                run_c_behavior_harness(real_copy / 'components/esp-tls/esp_tls.c', tmp_path)
                print(f'PASS: verified prepare_esp_tls against real SDK copy at {sdk_dir}')
                break


if __name__ == '__main__':
    main()
