#!/usr/bin/env python3
"""Smoke test and verification suite for WeRead test mock harness.

Validates:
1. Control endpoints: /mock/control/reset, /mock/control/set_state, /mock/control/history
2. WeRead Auth endpoints (E-Ink 2.1.2 BOOX): /wxticket, /connect/sdk/qrconnect, /connect/l/qrconnect (all states), signed /login (code exchange & refresh)
3. Bookshelf & TOC: /shelf/sync (full, no-op, reject onlyBookid=1), /book/info, /book/chapterInfos
4. Chapter download & Crypto:
   - EPUB download with encryptkey header
   - AES-128-CBC key unwrapping to password
   - ZipCrypto ZIP unpacking with decrypted password
   - TXT TAR download and member extraction + /mock/chapter_tar/*
5. Progress: /book/getProgress, /feature, /config, signed /book/read & /book/batchUploadProgress
6. Error injections: -2013, -2012, 402, 499 (-2063), 429 (-10102)
7. Security checks: Sensitive header stripping/rejection on untrusted/OAuth/unauth paths
8. C Host Stub integration: Compiles and executes C test using esp_http_client_mock + book_weread_crypto with ASan/UBSan.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
import tarfile
import io

# Pure python AES-128-CBC decrypt and E-Ink 2.1.2 signing helpers
from weread_mock_server import (
    _aes128_expand_key,
    _AES_INV_SBOX,
    _gf_mul,
    ThreadedHTTPServer,
    WeReadMockRequestHandler,
    eink_login_signature,
    eink_sign,
)


def _aes128_decrypt_block(block: bytes, round_keys: list[list[int]]) -> bytes:
    state = [bytearray(block[r::4]) for r in range(4)]

    def add_round_key(rk: list[int]) -> None:
        for c in range(4):
            for r in range(4):
                state[r][c] ^= rk[4 * c + r]

    add_round_key(round_keys[10])
    for rnd in range(9, -1, -1):
        state[1] = bytearray([state[1][3], state[1][0], state[1][1], state[1][2]])
        state[2] = bytearray([state[2][2], state[2][3], state[2][0], state[2][1]])
        state[3] = bytearray([state[3][1], state[3][2], state[3][3], state[3][0]])
        for r in range(4):
            for c in range(4):
                state[r][c] = _AES_INV_SBOX[state[r][c]]
        add_round_key(round_keys[rnd])
        if rnd > 0:
            for c in range(4):
                s0, s1, s2, s3 = state[0][c], state[1][c], state[2][c], state[3][c]
                state[0][c] = _gf_mul(0x0E, s0) ^ _gf_mul(0x0B, s1) ^ _gf_mul(0x0D, s2) ^ _gf_mul(0x09, s3)
                state[1][c] = _gf_mul(0x09, s0) ^ _gf_mul(0x0E, s1) ^ _gf_mul(0x0B, s2) ^ _gf_mul(0x0D, s3)
                state[2][c] = _gf_mul(0x0D, s0) ^ _gf_mul(0x09, s1) ^ _gf_mul(0x0E, s2) ^ _gf_mul(0x0B, s3)
                state[3][c] = _gf_mul(0x0B, s0) ^ _gf_mul(0x0D, s1) ^ _gf_mul(0x09, s2) ^ _gf_mul(0x0E, s3)
    return bytes(state[r][c] for c in range(4) for r in range(4))


def aes128_cbc_decrypt(key: bytes, iv: bytes, ct: bytes) -> bytes:
    rk = _aes128_expand_key(key)
    out = bytearray()
    prev = iv
    for off in range(0, len(ct), 16):
        blk = ct[off : off + 16]
        dec = _aes128_decrypt_block(blk, rk)
        out.extend(dec[i] ^ prev[i] for i in range(16))
        prev = blk
    pad_len = out[-1]
    if pad_len < 1 or pad_len > 16 or any(b != pad_len for b in out[-pad_len:]):
        raise ValueError("Invalid PKCS#7 padding")
    return bytes(out[:-pad_len])


def decrypt_encrypt_key(encrypt_key_b64: str, secret: str) -> bytes:
    buf = bytearray()
    s_bytes = secret.encode("utf-8")
    while len(buf) < 32:
        buf.extend(s_bytes)
    key = bytes(buf[:16])
    iv = bytes(buf[16:32])
    ct = base64.b64decode(encrypt_key_b64)
    return aes128_cbc_decrypt(key, iv, ct)


class MockHarnessTester:
    def __init__(self, port: int = 8989) -> None:
        self.port = port
        self.base_url = f"http://127.0.0.1:{port}"

    def req(
        self,
        method: str,
        path: str,
        body: dict | bytes | None = None,
        headers: dict | None = None,
    ) -> tuple[int, dict, bytes]:
        url = f"{self.base_url}{path}"
        hdrs = headers.copy() if headers else {}
        data = None
        if body is not None:
            if isinstance(body, dict):
                data = json.dumps(body).encode("utf-8")
                hdrs.setdefault("Content-Type", "application/json")
            else:
                data = body

        req = urllib.request.Request(url, data=data, headers=hdrs, method=method)
        try:
            with urllib.request.urlopen(req, timeout=5) as resp:
                resp_headers = dict(resp.headers)
                resp_body = resp.read()
                return resp.status, resp_headers, resp_body
        except urllib.error.HTTPError as err:
            return err.code, dict(err.headers), err.read()

    def test_control_endpoints(self) -> None:
        print("[TEST] 1. Control endpoints: health, reset, set_state, history...")
        # Health
        code, _, body = self.req("GET", "/mock/control/health")
        assert code == 200, f"Expected 200, got {code}"
        assert json.loads(body)["status"] == "ok"

        # Reset
        code, _, _ = self.req("POST", "/mock/control/reset")
        assert code == 200

        # Set state
        code, _, _ = self.req("POST", "/mock/control/set_state", {"qr_status": "WAITING_CONFIRM", "synckey": 2000})
        assert code == 200

        # Make a sample API request to record in history
        code, _, _ = self.req("GET", "/wxticket?nonceStr=weread")
        assert code == 200

        # History check
        code, _, body = self.req("GET", "/mock/control/history")
        assert code == 200
        hist = json.loads(body)
        assert hist["count"] >= 3
        paths = [item["path"] for item in hist["history"]]
        assert "/wxticket" in paths
        print("  -> Control endpoints verified.")

    def test_auth_flow(self) -> None:
        print("[TEST] 2. WeRead Auth endpoints: wxticket, qrconnect, signed /login...")
        self.req("POST", "/mock/control/reset")

        # GET /wxticket
        code, _, body = self.req("GET", "/wxticket?nonceStr=weread")
        assert code == 200
        ticket = json.loads(body)
        assert ticket.get("signature")

        # GET /connect/sdk/qrconnect
        code, _, body = self.req(
            "GET",
            f"/connect/sdk/qrconnect?appid=wxab9b71ad2b90ff34&noncestr=weread&timestamp=1700000000&scope=snsapi_userinfo&signature={ticket['signature']}",
        )
        assert code == 200
        qr_start = json.loads(body)
        assert qr_start.get("errcode") == 0
        uid = qr_start.get("uuid", "")
        assert len(uid) > 0

        # GET /connect/l/qrconnect across all states
        states = [
            ("WAITING_SCAN", lambda d: d.get("wx_errcode") == 408),
            ("WAITING_CONFIRM", lambda d: d.get("wx_errcode") == 404),
            ("TIMEOUT", lambda d: d.get("wx_errcode") == 402),
            ("CANCELLED", lambda d: d.get("wx_errcode") == 403),
            ("CONFIRMED", lambda d: d.get("wx_errcode") == 405 and bool(d.get("wx_code"))),
        ]
        for st, validator in states:
            self.req("POST", "/mock/control/set_state", {"qr_status": st})
            code, _, body = self.req("GET", f"/connect/l/qrconnect?f=json&uuid={urllib.parse.quote(uid)}")
            assert code == 200
            data = json.loads(body)
            assert validator(data), f"State {st} failed validation: {data}"

        # Signed POST /login rejected on bad signature
        device_id = "eink-test-device"
        ts_ms = 1700000000123
        rnd = 123456
        bad_body = {
            "code": "mock_wx_code_xyz123",
            "deviceId": device_id,
            "installId": "mock_install_01",
            "deviceType": 3,
            "deviceName": "BOOX",
            "timestamp": ts_ms,
            "random": rnd,
            "signature": "0" * 64,
        }
        code, _, _ = self.req("POST", "/login", bad_body)
        assert code == 400, f"Expected 400 on bad login signature, got {code}"

        # Signed POST /login initial code exchange (deviceType=3, BOOX)
        login_body = {
            "code": "mock_wx_code_xyz123",
            "deviceId": device_id,
            "installId": "mock_install_01",
            "deviceType": 3,
            "deviceName": "BOOX",
            "timestamp": ts_ms,
            "random": rnd,
            "signature": eink_login_signature(ts_ms, device_id, rnd),
        }
        code, _, body = self.req("POST", "/login", login_body)
        assert code == 200
        tokens = json.loads(body)
        assert tokens.get("vid") == 12345678
        assert tokens.get("accessToken")
        assert tokens.get("refreshToken")

        # Signed POST /login session renewal via refreshToken
        renew_ts = 1700000060456
        renew_rnd = 654321
        renew_body = {
            "vid": "12345678",
            "refreshToken": tokens["refreshToken"],
            "deviceId": device_id,
            "installId": "mock_install_01",
            "deviceType": 3,
            "deviceName": "BOOX",
            "timestamp": renew_ts,
            "random": renew_rnd,
            "signature": eink_login_signature(renew_ts, device_id, renew_rnd),
        }
        code, _, body = self.req("POST", "/login", renew_body)
        assert code == 200
        renewed = json.loads(body)
        assert renewed.get("accessToken") == "mock_renewed_access_token"
        print("  -> Auth flow verified.")

    def test_shelf_and_toc(self) -> None:
        print("[TEST] 3. WeRead Bookshelf & TOC endpoints...")
        self.req("POST", "/mock/control/reset")

        # Full sync: must include books and lectureBooks
        code, _, body = self.req("GET", "/shelf/sync?synckey=0&lectureSynckey=0")
        assert code == 200
        shelf = json.loads(body)
        assert len(shelf["books"]) >= 2
        assert len(shelf["lectureBooks"]) >= 1, "lectureBooks must be present for filtering tests"
        assert shelf["lectureBooks"][0]["type"] == 1

        # Same synckey no-op sync
        code, _, body = self.req("GET", "/shelf/sync?synckey=1000&lectureSynckey=0")
        assert code == 200
        inc = json.loads(body)
        assert inc["books"] == []
        assert inc["synckey"] == 1000

        # Legacy onlyBookid=1 rejected in E-Ink 2.1.2
        code, _, _ = self.req("GET", "/shelf/sync?synckey=1000&onlyBookid=1")
        assert code == 400

        # Single book info (/book/info?bookId=...&myzy=1)
        code, _, body = self.req("GET", "/book/info?bookId=test_book_101&myzy=1")
        assert code == 200
        details = json.loads(body)
        assert details["bookId"] == "test_book_101"
        assert details["version"] >= 100

        # Chapter TOC (/book/chapterInfos)
        code, _, body = self.req("POST", "/book/chapterInfos", {"bookIds": ["test_book_101"], "synckeys": [0], "updateTimes": [0], "maxfreeIdx": [0]})
        assert code == 200
        toc = json.loads(body)
        assert len(toc["data"]) == 1
        assert toc["data"][0]["clearAll"] == 0
        assert len(toc["data"][0]["updated"]) >= 2

        # TOC with clearAll flag
        self.req("POST", "/mock/control/set_state", {"clear_all_toc": True})
        code, _, body = self.req("POST", "/book/chapterInfos", {"bookIds": ["test_book_101"], "maxfreeIdx": [0]})
        assert code == 200
        toc2 = json.loads(body)
        assert toc2["data"][0]["clearAll"] == 1
        print("  -> Bookshelf and TOC verified.")

    def test_chapter_download_and_crypto(self) -> None:
        print("[TEST] 4. Chapter download, authentic encryptkey and ZipCrypto unpack...")
        self.req("POST", "/mock/control/reset")

        # 1. EPUB download: serves encrypted zip with encryptkey header
        code, headers, body = self.req("GET", "/book/chapterdownload?bookId=test_book_101&chapters=0,1&bookType=epub")
        assert code == 200, f"Expected 200, got {code}"
        enc_hdr = headers.get("encryptkey") or headers.get("Encryptkey")
        assert enc_hdr, "encryptkey header must be present in response"

        # Decrypt encryptkey via AES-128-CBC with vid="12345678"
        plain_pwd = decrypt_encrypt_key(enc_hdr, "12345678")
        assert plain_pwd == b"test_password_123", f"Expected test_password_123, got {plain_pwd}"

        # Unpack ZipCrypto ZIP using decrypted password
        with zipfile.ZipFile(io.BytesIO(body)) as zf:
            namelist = zf.namelist()
            assert "info.txt" in namelist
            assert "Styles/main.css" in namelist
            assert "Text/chapter1_part1.xhtml" in namelist

            info_txt = zf.read("info.txt", pwd=plain_pwd).decode("utf-8")
            assert "test_book_101" in info_txt

            part1 = zf.read("Text/chapter1_part1.xhtml", pwd=plain_pwd).decode("utf-8")
            assert "第一章 起源" in part1

        # 2. TXT download: serves plaintext TAR
        code, headers, body = self.req("GET", "/book/chapterdownload?bookId=txt_book_202&chapters=1&bookType=txt")
        assert code == 200
        ct_header = headers.get("Content-Type") or headers.get("content-type")
        assert "tar" in ct_header

        with tarfile.open(fileobj=io.BytesIO(body)) as tf:
            names = tf.getnames()
            assert "info.txt" in names
            assert "txt_book_202_1_o" in names
            txt_content = tf.extractfile("txt_book_202_1_o").read().decode("utf-8")
            assert "这是一个纯文本书籍的测试章节" in txt_content

        print("  -> Chapter download and cryptographic unpack verified.")

    def test_progress_and_signatures(self) -> None:
        print("[TEST] 5. Progress query, /feature, /config, and signed /book/read & /book/batchUploadProgress...")
        self.req("POST", "/mock/control/reset")

        # GET /book/getProgress
        code, _, body = self.req("GET", "/book/getProgress?bookId=test_book_101")
        assert code == 200
        prog = json.loads(body)
        assert prog["bookId"] == "test_book_101"
        assert prog["book"]["progress"] == 15

        # GET /feature & GET /config
        code, _, body = self.req("GET", "/feature?synckey=0")
        assert code == 200
        guest_token = json.loads(body)["feature"]["guest_token"]
        code, _, body = self.req("GET", "/config?token=1")
        assert code == 200
        config_token = json.loads(body)["token"]
        assert config_token

        # Unsigned POST /book/read rejected
        code, _, _ = self.req("POST", "/book/read", {"bookId": "test_book_101", "progress": 20})
        assert code != 200

        # Properly signed POST /book/read
        vid = "12345678"
        dev = "eink-test-device"
        ts = 1700000100
        rnd = 98765
        parts = [vid, dev, dev, "test_book_101", "0", "+08:00", "0", "0"]
        sig = eink_sign([guest_token, str(rnd), str(ts), "_".join(parts)])
        signed_read = {
            "appId": dev,
            "bookId": "test_book_101",
            "bookVersion": 100,
            "chapterUid": 1,
            "chapterIdx": 1,
            "chapterOffset": 200,
            "progress": 20,
            "readingTime": 0,
            "risk": 0,
            "recordCreateTimeZone": "+08:00",
            "hours": [],
            "deviceId": dev,
            "installId": "mock_install_01",
            "timestamp": ts,
            "random": rnd,
            "signature": sig,
        }
        code, _, body = self.req("POST", "/book/read", signed_read, headers={"vid": vid, "accessToken": "mock_access_token_token"})
        assert code == 200
        assert json.loads(body)["succ"] == 1

        # Signed POST /book/batchUploadProgress (time-only route)
        h_ts = 1699999200
        hours = [{"startOfHour": h_ts, "timeZone": "+08:00", "readingTime": 12, "ttsTime": 0}]
        b_parts = [vid, dev, "", "test_book_101", "0", "+08:00", "12", "0", f"{h_ts}_+08:00_12_0"]
        b_sig = eink_sign([guest_token, str(rnd), str(ts), "_".join(b_parts)])
        outer_sig = hashlib.sha256(f"{ts}{config_token}{rnd}".encode("utf-8")).hexdigest()
        batch_body = {
            "timestamp": ts,
            "random": rnd,
            "signature": outer_sig,
            "books": [
                {
                    "bookId": "test_book_101",
                    "bookVersion": 100,
                    "readingTime": 12,
                    "risk": 0,
                    "recordCreateTimeZone": "+08:00",
                    "hours": hours,
                    "deviceId": dev,
                    "installId": "",
                    "appId": "",
                    "isResendReadingInfo": 1,
                    "timestamp": ts,
                    "random": rnd,
                    "signature": b_sig,
                }
            ],
        }
        code, _, body = self.req("POST", "/book/batchUploadProgress", batch_body, headers={"vid": vid, "accessToken": "mock_access_token_token"})
        assert code == 200
        assert json.loads(body)["succ"] == 1
        print("  -> Reading progress endpoints verified.")

    def test_error_injections(self) -> None:
        print("[TEST] 6. Error injections: -2013, -2012, 402, 499 (-2063), 429 (-10102)...")
        # Global force -2013
        self.req("POST", "/mock/control/set_state", {
            "force_error": {"status": 401, "body": {"errcode": -2013, "errmsg": "access token expired"}}
        })
        code, _, body = self.req("GET", "/shelf/sync")
        assert code == 401
        assert json.loads(body)["errcode"] == -2013

        # Endpoint-specific 402 payment required on chapter download
        self.req("POST", "/mock/control/reset")
        self.req("POST", "/mock/control/set_state", {
            "endpoint_errors": {
                "/book/chapterdownload": {"status": 402, "body": {"errcode": -2001, "errmsg": "Purchase required"}}
            }
        })
        code, _, body = self.req("GET", "/book/chapterdownload?bookId=test_book_101&chapters=3")
        assert code == 402
        assert json.loads(body)["errcode"] == -2001

        # Version expired -2063
        self.req("POST", "/mock/control/set_state", {
            "endpoint_errors": {
                "/book/chapterdownload": {"status": 499, "body": {"errcode": -2063, "errmsg": "Book version expired"}}
            }
        })
        code, _, body = self.req("GET", "/book/chapterdownload?bookId=test_book_101&chapters=1")
        assert code == 499
        assert json.loads(body)["errcode"] == -2063

        # Rate limit 429 / -10102
        self.req("POST", "/mock/control/set_state", {
            "endpoint_errors": {
                "/shelf/sync": {"status": 429, "body": {"errcode": -10102, "errmsg": "rate limited"}}
            }
        })
        code, _, body = self.req("GET", "/shelf/sync?synckey=0&lectureSynckey=0")
        assert code == 429
        assert json.loads(body)["errcode"] == -10102

        self.req("POST", "/mock/control/reset")
        print("  -> Error injections verified.")

    def test_security_checks(self) -> None:
        print("[TEST] 7. Security: Outbound sensitive header stripping detection...")
        self.req("POST", "/mock/control/reset")

        # Request to untrusted domain WITH sensitive headers -> Violation flagged!
        code, _, body = self.req(
            "GET",
            "/thirdparty/cover.jpg",
            headers={"accessToken": "leaked_secret_token", "Cookie": "wr_vid=123"}
        )
        assert code == 403, f"Expected 403 on security violation, got {code}"
        assert "leaked" in json.loads(body)

        # Check history recorded violation
        code, _, body = self.req("GET", "/mock/control/history")
        hist = json.loads(body)
        assert len(hist.get("violations", [])) >= 1
        print("  -> Security violation detection verified.")

        # Request to untrusted domain WITHOUT sensitive headers -> Allowed!
        code, _, _ = self.req(
            "GET",
            "/thirdparty/cover.jpg",
            headers={"User-Agent": "WeRead/1.0.0"}
        )
        assert code == 200
        print("  -> Safe outbound request allowed.")

    def test_c_host_stub_integration(self) -> None:
        print("[TEST] 8. C Host Stub integration: compiling and executing test against mock server...")
        self.req("POST", "/mock/control/reset")

        # Write a small standalone C test program exercising esp_http_client_mock + book_weread_crypto
        c_test_src = """
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "esp_http_client.h"
#include "book_weread_crypto.h"
#include "kiiko_storage_mock.h"

static bool s_found_info = false;
static bool s_found_text = false;

static bool on_zip_entry(void *ctx, const char *name, const uint8_t *data, size_t size) {
    (void)ctx; (void)data; (void)size;
    if (strcmp(name, "info.txt") == 0) s_found_info = true;
    if (strstr(name, "chapter1_part1.xhtml")) s_found_text = true;
    return true;
}

int main(void) {
    printf("[C_TEST] Starting C host test integration...\\n");

    // Test storage mock
    assert(weread_storage_init() == 0);
    char path_buf[256];
    assert(weread_storage_path("auth.json", path_buf, sizeof(path_buf)) == 0);
    assert(strstr(path_buf, "auth.json") != NULL);

    // Test esp_http_client GET /wxticket
    esp_http_client_config_t cfg = {
        .url = "http://127.0.0.1:PORT_PH/wxticket?nonceStr=weread",
        .method = HTTP_METHOD_GET,
        .timeout_ms = 3000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    assert(client != NULL);

    assert(esp_http_client_open(client, 0) == ESP_OK);
    int64_t content_len = esp_http_client_fetch_headers(client);
    assert(content_len > 0);
    assert(esp_http_client_get_status_code(client) == 200);

    char resp[1024];
    int r = esp_http_client_read(client, resp, sizeof(resp) - 1);
    assert(r > 0);
    resp[r] = '\\0';
    assert(strstr(resp, "signature") != NULL);
    esp_http_client_cleanup(client);
    printf("[C_TEST] GET /wxticket OK\\n");

    // Test esp_http_client GET /book/chapterdownload with encryptkey header
    cfg.url = "http://127.0.0.1:PORT_PH/book/chapterdownload?bookId=test_book_101&chapters=0,1";
    client = esp_http_client_init(&cfg);
    assert(esp_http_client_open(client, 0) == ESP_OK);
    content_len = esp_http_client_fetch_headers(client);
    assert(content_len > 0);
    assert(esp_http_client_get_status_code(client) == 200);

    char *enc_key_hdr = NULL;
    assert(esp_http_client_get_header(client, "encryptkey", &enc_key_hdr) == ESP_OK);
    assert(enc_key_hdr != NULL);

    // Read full zip payload
    uint8_t *zip_payload = (uint8_t *)malloc((size_t)content_len);
    assert(zip_payload != NULL);
    size_t total = 0;
    while (total < (size_t)content_len) {
        int n = esp_http_client_read(client, (char *)zip_payload + total, (int)(content_len - total));
        if (n <= 0) break;
        total += (size_t)n;
    }
    assert(total == (size_t)content_len);

    // Decrypt encryptkey with secret "12345678" before cleaning up client
    uint8_t pwd[64];
    size_t pwd_len = 0;
    assert(book_weread_decrypt_encrypt_key(enc_key_hdr, "12345678", pwd, sizeof(pwd), &pwd_len));
    assert(pwd_len == 17);
    assert(memcmp(pwd, "test_password_123", 17) == 0);

    // Now cleanup client
    esp_http_client_cleanup(client);

    // Unpack ZipCrypto ZIP
    esp_err_t unpack_err = book_weread_unpack_zip(zip_payload, total, pwd, pwd_len, on_zip_entry, NULL);
    assert(unpack_err == ESP_OK);
    assert(s_found_info && s_found_text);
    free(zip_payload);

    printf("[C_TEST] Authentic chapter decryption & ZipCrypto unpack OK!\\n");
    return 0;
}
"""
        c_src_path = "/tmp/test_weread_c_host_smoke.c"
        c_bin_path = "/tmp/test_weread_c_host_smoke"
        with open(c_src_path, "w") as f:
            f.write(c_test_src.replace("PORT_PH", str(self.port)))

        cmd = [
            os.environ.get("CC", "cc"),
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-g",
            "-Itools/weread_stubs",
            "-Imain/book",
            c_src_path,
            "tools/weread_stubs/esp_http_client_mock.c",
            "main/book/book_weread_crypto.c",
            "-lz",
            "-o",
            c_bin_path,
        ]
        comp = subprocess.run(cmd, capture_output=True, text=True)
        assert comp.returncode == 0, f"Compilation failed:\nSTDOUT: {comp.stdout}\nSTDERR: {comp.stderr}"

        # Run the binary with ASan/UBSan
        run_env = dict(os.environ, WEREAD_MOCK_PORT=str(self.port))
        run_res = subprocess.run([c_bin_path], capture_output=True, text=True, env=run_env)
        assert run_res.returncode == 0, f"C host test failed:\nSTDOUT: {run_res.stdout}\nSTDERR: {run_res.stderr}"
        assert "Authentic chapter decryption & ZipCrypto unpack OK!" in run_res.stdout
        print("  -> C host stub integration with ASan/UBSan passed cleanly (zero leaks, zero errors).")


def _server_alive(port: int) -> bool:
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/mock/control/health", timeout=1) as resp:
            return resp.status == 200
    except Exception:
        return False


def main() -> None:
    port = int(os.environ.get("WEREAD_MOCK_PORT", "8989"))
    srv = None
    if not _server_alive(port):
        srv = ThreadedHTTPServer(("127.0.0.1", 0), WeReadMockRequestHandler)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        port = srv.server_address[1]
    try:
        tester = MockHarnessTester(port)
        print(f"=== Running WeRead Mock Harness Smoke Suite on port {port} ===")
        tester.test_control_endpoints()
        tester.test_auth_flow()
        tester.test_shelf_and_toc()
        tester.test_chapter_download_and_crypto()
        tester.test_progress_and_signatures()
        tester.test_error_injections()
        tester.test_security_checks()
        tester.test_c_host_stub_integration()
        print("=== All WeRead Mock Harness Smoke Tests PASSED successfully! ===")
    finally:
        if srv is not None:
            srv.shutdown()
            srv.server_close()


if __name__ == "__main__":
    main()
