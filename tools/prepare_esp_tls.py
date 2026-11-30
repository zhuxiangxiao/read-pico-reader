#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2015-2026 Espressif Systems (Shanghai) CO LTD
# SPDX-FileCopyrightText: 2026 kiikoread
# SPDX-License-Identifier: Apache-2.0
"""中文：修复 IDF 6.1 异步 TLS 建连超时清空 fd_set 与错误转发问题。
English: Fix IDF 6.1 async TLS connect fd_set clearing on timeout and error forwarding.
"""
from pathlib import Path
import sys


OLD_CONNECTING = '''        if (cfg && cfg->non_block) {
            ESP_LOGD(TAG, "connecting...");
            struct timeval tv;
            ms_to_timeval(cfg->timeout_ms, &tv);

            /* In case of non-blocking I/O, we use the select() API to check whether
               connection has been established or not*/
            if (select(tls->sockfd + 1, &tls->rset, &tls->wset, NULL,
                       cfg->timeout_ms>0 ? &tv : NULL) == 0) {
                ESP_LOGD(TAG, "select() timed out");
                return 0;
            }
            if (FD_ISSET(tls->sockfd, &tls->rset) || FD_ISSET(tls->sockfd, &tls->wset)) {
                int error;
                socklen_t len = sizeof(error);
                /* pending error check */
                if (getsockopt(tls->sockfd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
                    ESP_LOGD(TAG, "Non blocking connect failed");
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_SYSTEM, errno);
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_ESP, ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED);
                    tls->conn_state = ESP_TLS_FAIL;
                    return -1;
                }
            }
        }'''

NEW_CONNECTING = '''        if (cfg && cfg->non_block) {
            ESP_LOGD(TAG, "connecting...");
            struct timeval tv;
            ms_to_timeval(cfg->timeout_ms, &tv);

            /* Rebuild fd sets on every poll because lwip_select() zeroes them on timeout. */
            FD_ZERO(&tls->rset);
            FD_SET(tls->sockfd, &tls->rset);
            tls->wset = tls->rset;

            /* In case of non-blocking I/O, we use the select() API to check whether
               connection has been established or not*/
            int sel = select(tls->sockfd + 1, &tls->rset, &tls->wset, NULL,
                             cfg->timeout_ms > 0 ? &tv : NULL);
            if (sel == 0) {
                ESP_LOGD(TAG, "select() timed out");
                return 0;
            }
            if (sel < 0) {
                if (errno == EINTR) {
                    return 0;
                }
                ESP_LOGD(TAG, "select() failed (%d)", errno);
                ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_SYSTEM, errno);
                ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_ESP, ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST);
                tls->conn_state = ESP_TLS_FAIL;
                return -1;
            }
            if (FD_ISSET(tls->sockfd, &tls->rset) || FD_ISSET(tls->sockfd, &tls->wset)) {
                int error = 0;
                socklen_t len = sizeof(error);
                /* pending error check */
                if (getsockopt(tls->sockfd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) {
                    ESP_LOGD(TAG, "Non blocking connect failed");
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_SYSTEM, errno);
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_ESP, ESP_ERR_ESP_TLS_SOCKET_SETOPT_FAILED);
                    tls->conn_state = ESP_TLS_FAIL;
                    return -1;
                }
                if (error != 0) {
                    ESP_LOGD(TAG, "Non blocking connect failed (%d)", error);
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_SYSTEM, error);
                    ESP_INT_EVENT_TRACKER_CAPTURE(tls->error_handle, ESP_TLS_ERR_TYPE_ESP, ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST);
                    tls->conn_state = ESP_TLS_FAIL;
                    return -1;
                }
            }
        }'''

OLD_ASYNC_TRANSPORT = '''        if (progress >= 0) {
            if (esp_tls_get_conn_sockfd(ssl->tls, &ssl->sockfd) != ESP_OK) {
                ESP_LOGE(TAG, "Error in obtaining socket fd for the session");
                esp_tls_conn_destroy(ssl->tls);
                ssl->tls = NULL;
                ssl->conn_state = TRANS_SSL_INIT;
                ssl->ssl_initialized = false;
                ssl->sockfd = INVALID_SOCKET;
                return -1;
            }
        }
        return progress;'''

NEW_ASYNC_TRANSPORT = '''        if (progress >= 0) {
            if (esp_tls_get_conn_sockfd(ssl->tls, &ssl->sockfd) != ESP_OK) {
                ESP_LOGE(TAG, "Error in obtaining socket fd for the session");
                esp_tls_conn_destroy(ssl->tls);
                ssl->tls = NULL;
                ssl->conn_state = TRANS_SSL_INIT;
                ssl->ssl_initialized = false;
                ssl->sockfd = INVALID_SOCKET;
                return -1;
            }
        } else {
            esp_tls_error_handle_t esp_tls_error_handle;
            if (esp_tls_get_error_handle(ssl->tls, &esp_tls_error_handle) == ESP_OK) {
                esp_transport_set_errors(t, esp_tls_error_handle);
            }
        }
        return progress;'''


def _plan_esp_tls_c(path: Path):
    source = path.read_text(encoding='utf-8')
    if '#include <errno.h>' not in source:
        raise ValueError(f'{path}: missing #include <errno.h>; review SDK headers before building')
    start = source.index('    case ESP_TLS_CONNECTING:')
    end = source.index('    case ESP_TLS_HANDSHAKE:', start)
    section = source[start:end]
    if NEW_CONNECTING in section:
        return None
    if 'FD_SET(tls->sockfd, &tls->rset);' in section and 'error != 0' in section:
        return None
    if OLD_CONNECTING not in section:
        raise ValueError(f'{path}: unexpected ESP_TLS_CONNECTING implementation; review SDK before building')
    updated = section.replace(OLD_CONNECTING, NEW_CONNECTING, 1)
    return source[:start] + updated + source[end:]


def _plan_transport_ssl_c(path: Path):
    source = path.read_text(encoding='utf-8')
    start = source.index('static int esp_tls_connect_async(')
    end = source.index('static inline int ssl_connect_async(', start)
    section = source[start:end]
    if NEW_ASYNC_TRANSPORT in section or 'esp_transport_set_errors(t, esp_tls_error_handle);' in section:
        return None
    if OLD_ASYNC_TRANSPORT not in section:
        raise ValueError(f'{path}: unexpected esp_tls_connect_async implementation; review SDK before building')
    updated = section.replace(OLD_ASYNC_TRANSPORT, NEW_ASYNC_TRANSPORT, 1)
    return source[:start] + updated + source[end:]


def prepare(sdk: Path) -> None:
    tls_path = sdk / 'components/esp-tls/esp_tls.c'
    trans_path = sdk / 'components/tcp_transport/transport_ssl.c'
    # Validate and stage both replacements before writing either file so a rejected SDK stays clean.
    tls_updated = _plan_esp_tls_c(tls_path)
    trans_updated = _plan_transport_ssl_c(trans_path)
    if tls_updated is not None:
        tls_path.write_text(tls_updated, encoding='utf-8')
    if trans_updated is not None:
        trans_path.write_text(trans_updated, encoding='utf-8')
    print('IDF async esp_tls verified: connecting rebuilds fd sets and forwards async errors')


if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve())
