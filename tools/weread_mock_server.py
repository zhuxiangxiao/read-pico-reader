#!/usr/bin/env python3
"""Standalone loopback mock HTTP server for WeRead (微信读书) E2E test harness.

Implements:
- Control API: /mock/control/reset, /mock/control/set_state, /mock/control/history, /mock/control/health
- WeRead Auth API (E-Ink 2.1.2 BOOX): /wxticket, /connect/sdk/qrconnect, /connect/l/qrconnect, /login
- WeRead Shelf & TOC: /shelf/sync, /book/info, /book/chapterInfos
- WeRead Content & Progress: /book/chapterdownload, /book/getProgress, /feature, /config, /book/read, /book/batchUploadProgress
- Security checks: Outbound sensitive header stripping detection on untrusted/OAuth/unauth paths & no Cookie header.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import io
import json
import os
import signal
import struct
import sys
import tarfile
import threading
import time
import urllib.parse
import zlib
from http.server import BaseHTTPRequestHandler, HTTPServer
from socketserver import ThreadingMixIn

# AES-128 primitives in pure standard library
_AES_SBOX = (
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
)
_RCON = (0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36)

_AES_INV_SBOX = (
    0x52, 0x09, 0x6A, 0xD5, 0x30, 0x36, 0xA5, 0x38, 0xBF, 0x40, 0xA3, 0x9E, 0x81, 0xF3, 0xD7, 0xFB,
    0x7C, 0xE3, 0x39, 0x82, 0x9B, 0x2F, 0xFF, 0x87, 0x34, 0x8E, 0x43, 0x44, 0xC4, 0xDE, 0xE9, 0xCB,
    0x54, 0x7B, 0x94, 0x32, 0xA6, 0xC2, 0x23, 0x3D, 0xEE, 0x4C, 0x95, 0x0B, 0x42, 0xFA, 0xC3, 0x4E,
    0x08, 0x2E, 0xA1, 0x66, 0x28, 0xD9, 0x24, 0xB2, 0x76, 0x5B, 0xA2, 0x49, 0x6D, 0x8B, 0xD1, 0x25,
    0x72, 0xF8, 0xF6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xD4, 0xA4, 0x5C, 0xCC, 0x5D, 0x65, 0xB6, 0x92,
    0x6C, 0x70, 0x48, 0x50, 0xFD, 0xED, 0xB9, 0xDA, 0x5E, 0x15, 0x46, 0x57, 0xA7, 0x8D, 0x9D, 0x84,
    0x90, 0xD8, 0xAB, 0x00, 0x8C, 0xBC, 0xD3, 0x0A, 0xF7, 0xE4, 0x58, 0x05, 0xB8, 0xB3, 0x45, 0x06,
    0xD0, 0x2C, 0x1E, 0x8F, 0xCA, 0x3F, 0x0F, 0x02, 0xC1, 0xAF, 0xBD, 0x03, 0x01, 0x13, 0x8A, 0x6B,
    0x3A, 0x91, 0x11, 0x41, 0x4F, 0x67, 0xDC, 0xEA, 0x97, 0xF2, 0xCF, 0xCE, 0xF0, 0xB4, 0xE6, 0x73,
    0x96, 0xAC, 0x74, 0x22, 0xE7, 0xAD, 0x35, 0x85, 0xE2, 0xF9, 0x37, 0xE8, 0x1C, 0x75, 0xDF, 0x6E,
    0x47, 0xF1, 0x1A, 0x71, 0x1D, 0x29, 0xC5, 0x89, 0x6F, 0xB7, 0x62, 0x0E, 0xAA, 0x18, 0xBE, 0x1B,
    0xFC, 0x56, 0x3E, 0x4B, 0xC6, 0xD2, 0x79, 0x20, 0x9A, 0xDB, 0xC0, 0xFE, 0x78, 0xCD, 0x5A, 0xF4,
    0x1F, 0xDD, 0xA8, 0x33, 0x88, 0x07, 0xC7, 0x31, 0xB1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xEC, 0x5F,
    0x60, 0x51, 0x7F, 0xA9, 0x19, 0xB5, 0x4A, 0x0D, 0x2D, 0xE5, 0x7A, 0x9F, 0x93, 0xC9, 0x9C, 0xEF,
    0xA0, 0xE0, 0x3B, 0x4D, 0xAE, 0x2A, 0xF5, 0xB0, 0xC8, 0xEB, 0xBB, 0x3C, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2B, 0x04, 0x7E, 0xBA, 0x77, 0xD6, 0x26, 0xE1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0C, 0x7D,
)


def _xtime(val: int) -> int:
    return ((val << 1) ^ 0x1B) & 0xFF if (val & 0x80) else (val << 1)


def _gf_mul(a: int, b: int) -> int:
    res = 0
    for _ in range(8):
        if b & 1:
            res ^= a
        a = _xtime(a)
        b >>= 1
    return res


def _aes128_expand_key(key: bytes) -> list[list[int]]:
    words = [list(key[i : i + 4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        temp = list(words[i - 1])
        if i % 4 == 0:
            temp = [_AES_SBOX[temp[1]], _AES_SBOX[temp[2]], _AES_SBOX[temp[3]], _AES_SBOX[temp[0]]]
            temp[0] ^= _RCON[(i // 4) - 1]
        words.append([words[i - 4][j] ^ temp[j] for j in range(4)])
    return [sum(words[4 * r : 4 * (r + 1)], []) for r in range(11)]


def _aes128_encrypt_block(block: bytes, round_keys: list[list[int]]) -> bytes:
    state = [bytearray(block[r::4]) for r in range(4)]

    def add_round_key(rk: list[int]) -> None:
        for c in range(4):
            for r in range(4):
                state[r][c] ^= rk[4 * c + r]

    add_round_key(round_keys[0])
    for rnd in range(1, 10):
        for r in range(4):
            for c in range(4):
                state[r][c] = _AES_SBOX[state[r][c]]
        state[1] = bytearray([state[1][1], state[1][2], state[1][3], state[1][0]])
        state[2] = bytearray([state[2][2], state[2][3], state[2][0], state[2][1]])
        state[3] = bytearray([state[3][3], state[3][0], state[3][1], state[3][2]])
        for c in range(4):
            s0, s1, s2, s3 = state[0][c], state[1][c], state[2][c], state[3][c]
            state[0][c] = _xtime(s0) ^ (_xtime(s1) ^ s1) ^ s2 ^ s3
            state[1][c] = s0 ^ _xtime(s1) ^ (_xtime(s2) ^ s2) ^ s3
            state[2][c] = s0 ^ s1 ^ _xtime(s2) ^ (_xtime(s3) ^ s3)
            state[3][c] = (_xtime(s0) ^ s0) ^ s1 ^ s2 ^ _xtime(s3)
        add_round_key(round_keys[rnd])

    for r in range(4):
        for c in range(4):
            state[r][c] = _AES_SBOX[state[r][c]]
    state[1] = bytearray([state[1][1], state[1][2], state[1][3], state[1][0]])
    state[2] = bytearray([state[2][2], state[2][3], state[2][0], state[2][1]])
    state[3] = bytearray([state[3][3], state[3][0], state[3][1], state[3][2]])
    add_round_key(round_keys[10])
    return bytes(state[r][c] for c in range(4) for r in range(4))


def _aes128_cbc_encrypt(key: bytes, iv: bytes, plain: bytes) -> bytes:
    pad_len = 16 - (len(plain) % 16)
    padded = plain + bytes([pad_len] * pad_len)
    rk = _aes128_expand_key(key)
    out = bytearray()
    prev = iv
    for off in range(0, len(padded), 16):
        blk = bytes(padded[off + i] ^ prev[i] for i in range(16))
        enc = _aes128_encrypt_block(blk, rk)
        out.extend(enc)
        prev = enc
    return bytes(out)


def encrypt_encrypt_key(password: bytes | str, secret: str) -> str:
    """Generate Base64 encryptkey header using AES-128-CBC with repeated secret bytes."""
    secret_bytes = secret.encode("utf-8")
    buf = bytearray()
    while len(buf) < 32:
        buf.extend(secret_bytes)
    key = bytes(buf[:16])
    iv = bytes(buf[16:32])
    raw_pwd = password.encode("utf-8") if isinstance(password, str) else password
    cipher = _aes128_cbc_encrypt(key, iv, raw_pwd)
    return base64.b64encode(cipher).decode("ascii")


_EINK_REMAP = bytes([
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
])


def _eink_rotate(val: bytes) -> bytes:
    chk = 0
    for b in val:
        chk ^= b
    off = (chk % 11) % len(val)
    return val if off == 0 else val[-off:] + val[:-off]


def eink_sign(parts: list[str]) -> str:
    encoded = [b"5a6f1"]
    for p in parts:
        encoded.append(bytes(_EINK_REMAP[b] for b in str(p).encode("utf-8")))
    encoded.sort()
    d1 = hashlib.sha256(_eink_rotate(b"".join(encoded))).hexdigest().encode("ascii")
    return hashlib.sha256(_eink_rotate(d1)).hexdigest()


def eink_login_signature(timestamp_ms: int | str, device_id: str, random_val: int | str) -> str:
    return hashlib.sha256(f"{timestamp_ms}{device_id}{random_val}".encode("utf-8")).hexdigest()


def verify_eink_book_sig(vid: str, body: dict, guest_token: str) -> bool:
    hours = body.get("hours")
    if not isinstance(hours, list):
        return False
    parts = [
        str(vid),
        str(body.get("deviceId", "")),
        str(body.get("appId", "")),
        str(body.get("bookId", "")),
        str(body.get("risk", 0)),
        str(body.get("recordCreateTimeZone", "")),
        str(body.get("readingTime", 0)),
        "0",
    ]
    for h in hours:
        if not isinstance(h, dict):
            return False
        parts.append(f"{h.get('startOfHour')}_{h.get('timeZone')}_{h.get('readingTime')}_{h.get('ttsTime', 0)}")
    expected = eink_sign([guest_token, str(body.get("random")), str(body.get("timestamp")), "_".join(parts)])
    return body.get("signature") == expected


def _zipcrypto_encrypt(data: bytes, pwd: bytes, crc: int) -> bytes:
    """Traditional PKWARE ZipCrypto encryption matching generate_fixtures.py."""
    table = []
    for n in range(256):
        c = n
        for _ in range(8):
            c = (0xEDB88320 ^ (c >> 1)) if (c & 1) else (c >> 1)
        table.append(c)

    k0, k1, k2 = 0x12345678, 0x23456789, 0x34567890

    def update(b: int) -> None:
        nonlocal k0, k1, k2
        k0 = ((k0 >> 8) ^ table[(k0 ^ b) & 0xFF]) & 0xFFFFFFFF
        k1 = ((k1 + (k0 & 0xFF)) * 134775813 + 1) & 0xFFFFFFFF
        k2 = ((k2 >> 8) ^ table[(k2 ^ (k1 >> 24)) & 0xFF]) & 0xFFFFFFFF

    def key_byte() -> int:
        t = (k2 | 2) & 0xFFFF
        return ((t * (t ^ 1)) >> 8) & 0xFF

    for ch in pwd:
        update(ch)

    hdr = bytes([0] * 10 + [(crc >> 16) & 0xFF, (crc >> 24) & 0xFF])
    out = bytearray()
    for b in hdr + data:
        kb = key_byte()
        update(b)
        out.append(b ^ kb)
    return bytes(out)


def _make_zipcrypto_zip(entries: dict[str, bytes], pwd: bytes) -> bytes:
    """Create a valid ZIP buffer with ZipCrypto encryption."""
    local_parts = bytearray()
    central_parts = bytearray()
    offset = 0

    for name, plain in entries.items():
        name_b = name.encode("utf-8")
        crc = zlib.crc32(plain) & 0xFFFFFFFF
        enc = _zipcrypto_encrypt(plain, pwd, crc)
        flag_bits = 0x0001

        lh = struct.pack(
            "<IHHHHHIIIHH",
            0x04034B50,
            20,
            flag_bits,
            0,
            0,
            0,
            crc,
            len(enc),
            len(plain),
            len(name_b),
            0,
        ) + name_b

        cd = struct.pack(
            "<IHHHHHHIIIHHHHHII",
            0x02014B50,
            20,
            20,
            flag_bits,
            0,
            0,
            0,
            crc,
            len(enc),
            len(plain),
            len(name_b),
            0, 0, 0, 0, 0,
            offset,
        ) + name_b

        offset += len(lh) + len(enc)
        local_parts.extend(lh)
        local_parts.extend(enc)
        central_parts.extend(cd)

    eocd = struct.pack(
        "<IHHHHIIH",
        0x06054B50,
        0, 0,
        len(entries), len(entries),
        len(central_parts),
        offset,
        0,
    )
    return bytes(local_parts) + bytes(central_parts) + eocd


_MINIMAL_JPEG = (
    b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x01\x00H\x00H\x00\x00"
    b"\xFF\xDB\x00C\x00\x08\x06\x06\x07\x06\x05\x08\x07\x07\x07\x09\x09\x08\x0A\x0C\x14\x0D\x0C\x0B\x0B\x0C\x19\x12\x13\x0F"
    b"\x14\x1D\x1A\x1F\x1E\x1D\x1A\x1C\x1C $.' \",#\x1C\x1C(7),01444\x1F'9=82<.342"
    b"\xFF\xC0\x00\x0B\x08\x00\x01\x00\x01\x01\x01\x11\x00"
    b"\xFF\xC4\x00\x14\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    b"\xFF\xC4\x00\x14\x10\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
    b"\xFF\xDA\x00\x08\x01\x01\x00\x00?\x00\x3F\xFF\xD9"
)


class ThreadedHTTPServer(ThreadingMixIn, HTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64


class MockServerState:
    """Thread-safe mutable state container for WeRead mock server."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.reset()

    def reset(self) -> None:
        with self.lock:
            self.history: list[dict] = []
            self.qr_status = "CONFIRMED"  # WAITING_SCAN, WAITING_CONFIRM, CONFIRMED, TIMEOUT/LOGIN_TIMEOUT, CANCELLED/LOGIN_CANCELLED
            self.current_vid = 12345678
            self.current_skey = "mock_skey_123456"
            self.access_token = "mock_access_token_token"
            self.refresh_token = "mock_refresh_token_xyz"
            self.guest_token = "mock_guest_token_abc"
            self.config_token = "mock_config_token_xyz"
            self.wx_ticket_sig = "mock_wx_ticket_sig"
            self.chapter_tars: dict[str, str] = {}
            self.token_valid = True
            self.force_error: dict | None = None
            self.endpoint_errors: dict[str, dict] = {}
            self.latency: float = 0.0
            self.disconnect: bool = False
            self.clear_all_toc: bool = False
            self.book_version: int = 100
            self.synckey: int = 1000
            # WR-UX non-breaking extensions (default to legacy-safe behavior)
            self.dynamic_uid: bool = False
            self.uid_counter: int = 0
            self.qr_sequence: list[str] = []
            self.qr_status_by_uid: dict[str, str] = {}
            self.renew_error: dict | None = None
            self.endpoint_delays: dict[str, float] = {}
            self.endpoint_sequences: dict[str, list[dict]] = {}
            self.update_progress_on_read: bool = True
            self.chapter_errors: dict[str, dict] = {}
            self.enforce_book_version: bool = False
            self.book_versions: dict[str, int] = {}
            self.cover_errors: dict[str, int] = {}
            self.progress_data: dict[str, dict] = {
                "test_book_101": {
                    "chapterUid": 1,
                    "chapterIdx": 1,
                    "chapterOffset": 0,
                    "pageOffset": 0,
                    "bookVersion": 100,
                    "progress": 15,
                    "readingTime": 600,
                    "updateTime": 1700000000,
                    "summary": "第一章 起源",
                }
            }
            self.books: list[dict] = [
                {
                    "bookId": "test_book_101",
                    "title": "测试小说：荒原起源",
                    "author": "测试作者",
                    "cover": "https://weread.qq.com/covers/s_test_book_101.jpg",
                    "format": "epub",
                    "totalWords": 120000,
                    "updateTime": 1700000000,
                    "readUpdateTime": 1700000500,
                    "bookVersion": 100,
                    "paid": 0,
                    "finished": 0,
                },
                {
                    "bookId": "txt_book_202",
                    "title": "测试纯文本：序章录",
                    "author": "纯文本作家",
                    "cover": "https://weread.qq.com/covers/s_txt_book_202.jpg",
                    "format": "txt",
                    "totalWords": 50000,
                    "updateTime": 1700001000,
                    "readUpdateTime": 1700001200,
                    "bookVersion": 1,
                    "paid": 0,
                    "finished": 0,
                },
            ]
            self.lecture_books: list[dict] = [
                {
                    "bookId": "lecture_999",
                    "title": "音频讲座：不应出现在书架",
                    "author": "主讲人",
                    "format": "audio",
                    "type": 1,
                    "totalWords": 0,
                    "updateTime": 1700000000,
                }
            ]
            self.chapters: dict[str, list[dict]] = {
                "test_book_101": [
                    {
                        "chapterUid": 1,
                        "chapterIdx": 1,
                        "title": "第一章 起源",
                        "level": 1,
                        "wordCount": 3200,
                        "paid": 0,
                        "updateTime": 1700000000,
                    },
                    {
                        "chapterUid": 2,
                        "chapterIdx": 2,
                        "title": "第二章 征途",
                        "level": 1,
                        "wordCount": 4100,
                        "paid": 0,
                        "updateTime": 1700000000,
                    },
                ],
                "txt_book_202": [
                    {
                        "chapterUid": 1,
                        "chapterIdx": 1,
                        "title": "第一章 序章",
                        "level": 1,
                        "wordCount": 1800,
                        "paid": 0,
                        "updateTime": 1700000000,
                    }
                ],
            }
            self.security_violations: list[dict] = []

    def set_state(self, updates: dict) -> None:
        with self.lock:
            for k, v in updates.items():
                if hasattr(self, k):
                    setattr(self, k, v)
                elif k == "endpoint_errors" and isinstance(v, dict):
                    self.endpoint_errors.update(v)

    def record_request(self, item: dict) -> None:
        with self.lock:
            self.history.append(item)

    def record_security_violation(self, violation: dict) -> None:
        with self.lock:
            self.security_violations.append(violation)

    def get_history(self) -> list[dict]:
        with self.lock:
            return list(self.history)


GLOBAL_STATE = MockServerState()


class WeReadMockRequestHandler(BaseHTTPRequestHandler):
    server_version = "WeReadMock/1.0"

    def log_message(self, format: str, *args) -> None:
        # Suppress noisy standard HTTP logs in test runs unless verbose
        if os.environ.get("WEREAD_MOCK_VERBOSE") == "1":
            sys.stderr.write(f"[WeReadMock] {format % args}\n")

    def _read_body(self) -> bytes:
        content_length = int(self.headers.get("Content-Length", 0))
        if content_length > 0:
            return self.rfile.read(content_length)
        return b""

    def _record_and_check_security(self, body_bytes: bytes) -> bool:
        """Record request and check sensitive header stripping on untrusted endpoints."""
        parsed_url = urllib.parse.urlparse(self.path)
        path = parsed_url.path
        query = urllib.parse.parse_qs(parsed_url.query)

        headers_dict = {k.lower(): v for k, v in self.headers.items()}
        try:
            body_str = body_bytes.decode("utf-8")
        except UnicodeDecodeError:
            body_str = base64.b64encode(body_bytes).decode("ascii")

        req_record = {
            "method": self.command,
            "url": self.path,
            "path": path,
            "query": query,
            "headers": headers_dict,
            "body": body_str,
            "timestamp": time.time(),
        }
        GLOBAL_STATE.record_request(req_record)

        # Security check: sensitive headers on untrusted, WeChat OAuth, or unauthenticated endpoints
        is_untrusted = (
            path.startswith("/untrusted")
            or path.startswith("/thirdparty")
            or path == "/mock/cover-bytes"
            or "untrusted" in self.headers.get("Host", "")
        )
        is_oauth_or_unauth = (
            path.startswith("/connect/sdk/qrconnect")
            or path.startswith("/connect/l/qrconnect")
            or path.startswith("/wxticket")
            or path.startswith("/login")
        )
        if is_untrusted or is_oauth_or_unauth:
            sensitive = ["cookie", "authorization", "accesstoken", "vid"]
            leaked = [h for h in sensitive if h in headers_dict]
            if leaked:
                GLOBAL_STATE.record_security_violation(
                    {"path": path, "leaked_headers": leaked, "headers": headers_dict}
                )
                self._send_json(403, {"error": "SecurityViolation", "leaked": leaked})
                return False
        elif not path.startswith("/mock/"):
            # Authenticated E-Ink 2.1.2 endpoints must never carry Cookie headers
            if "cookie" in headers_dict:
                GLOBAL_STATE.record_security_violation(
                    {"path": path, "leaked_headers": ["cookie"], "headers": headers_dict}
                )
                self._send_json(403, {"error": "SecurityViolation", "leaked": ["cookie"]})
                return False
        return True

    def _send_json(self, status: int, data: dict, extra_headers: dict | None = None) -> None:
        body = json.dumps(data, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    @staticmethod
    def _effective_book_version_from(book: dict, book_versions: dict, default_ver: int) -> int:
        bid = book.get("bookId", "")
        if bid in book_versions:
            return int(book_versions[bid])
        if bid == "test_book_101" and default_ver != 100:
            return int(default_ver)
        return int(book.get("bookVersion", default_ver))

    def _effective_book_version(self, book: dict) -> int:
        with GLOBAL_STATE.lock:
            return self._effective_book_version_from(
                book, dict(GLOBAL_STATE.book_versions), int(GLOBAL_STATE.book_version)
            )

    def _books_with_versions(
        self, books: list[dict], book_versions: dict | None = None, default_ver: int | None = None
    ) -> list[dict]:
        if book_versions is None or default_ver is None:
            with GLOBAL_STATE.lock:
                book_versions = dict(GLOBAL_STATE.book_versions)
                default_ver = int(GLOBAL_STATE.book_version)
        out = []
        for b in books:
            bc = dict(b)
            bc["bookVersion"] = self._effective_book_version_from(bc, book_versions, default_ver)
            out.append(bc)
        return out

    def _handle_forced_errors(self, path: str) -> bool:
        """Check if global force_error or endpoint_errors should intercept this request."""
        # Control endpoints bypass latency/disconnect/force_error so test harnesses stay responsive
        if path.startswith("/mock/control"):
            return False

        with GLOBAL_STATE.lock:
            latency = GLOBAL_STATE.latency
            disconnect = GLOBAL_STATE.disconnect
            ep_delay = GLOBAL_STATE.endpoint_delays.get(path, 0)
            seq_list = GLOBAL_STATE.endpoint_sequences.get(path)
            seq_item = dict(seq_list.pop(0)) if seq_list else None
            ep_err = dict(GLOBAL_STATE.endpoint_errors[path]) if path in GLOBAL_STATE.endpoint_errors else None
            force_err = dict(GLOBAL_STATE.force_error) if GLOBAL_STATE.force_error else None

        if latency > 0:
            time.sleep(latency)

        if disconnect:
            # Abruptly close connection
            self.close_connection = True
            return True

        # Per-endpoint delay
        if ep_delay and ep_delay > 0:
            time.sleep(float(ep_delay))

        # Per-endpoint sequence (one-shot / transient retries)
        if seq_item is not None:
            if seq_item.get("delay", 0) > 0:
                time.sleep(float(seq_item["delay"]))
            if seq_item.get("disconnect"):
                self.close_connection = True
                return True
            if not seq_item.get("pass_through", False):
                status = seq_item.get("status", 500)
                body = seq_item.get("body", {"errcode": -1, "errmsg": "injected sequence error"})
                headers = seq_item.get("headers")
                self._send_json(status, body, headers)
                return True

        # Check endpoint-specific error
        if ep_err is not None:
            if ep_err.get("delay", 0) > 0:
                time.sleep(float(ep_err["delay"]))
            if not ep_err.get("pass_through", False):
                status = ep_err.get("status", 500)
                body = ep_err.get("body", {"errcode": -1, "errmsg": "injected error"})
                headers = ep_err.get("headers")
                self._send_json(status, body, headers)
                return True

        # Check global force_error
        if force_err is not None:
            status = force_err.get("status", 401)
            body = force_err.get("body", {"errcode": -2013, "errmsg": "session expired"})
            headers = force_err.get("headers")
            self._send_json(status, body, headers)
            return True

        return False

    # ---------------------------------------------------------
    # Route Handlers
    # ---------------------------------------------------------
    def do_GET(self) -> None:
        body = self._read_body()
        if not self._record_and_check_security(body):
            return

        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        query = urllib.parse.parse_qs(parsed.query)

        if self._handle_forced_errors(path):
            return

        # Control endpoints
        if path == "/mock/control/health":
            self._send_json(200, {"status": "ok", "running": True})
            return
        if path == "/mock/control/history":
            with GLOBAL_STATE.lock:
                history_snap = list(GLOBAL_STATE.history)
                violations_snap = list(GLOBAL_STATE.security_violations)
            self._send_json(200, {
                "status": "ok",
                "count": len(history_snap),
                "history": history_snap,
                "violations": violations_snap,
            })
            return

        # WeRead E-Ink 2.1.2 endpoints
        if path == "/wxticket":
            self._send_json(200, {
                "signature": GLOBAL_STATE.wx_ticket_sig,
                "timeStamp": int(time.time()),
            })
            return

        if path == "/connect/sdk/qrconnect":
            required = ("appid", "noncestr", "timestamp", "scope", "signature")
            if not all(query.get(k, [""])[0] for k in required):
                self._send_json(400, {"errcode": -1, "errmsg": "missing qrconnect params"})
                return
            self._send_json(200, {"errcode": 0, "uuid": "mock_uuid_1234567890abcdef"})
            return

        if path == "/connect/l/qrconnect":
            if not query.get("uuid", [""])[0]:
                self._send_json(400, {"wx_errcode": 400})
                return
            qr = GLOBAL_STATE.qr_status
            if qr == "WAITING_SCAN":
                self._send_json(200, {"wx_errcode": 408})
            elif qr == "WAITING_CONFIRM":
                self._send_json(200, {"wx_errcode": 404})
            elif qr in ("TIMEOUT", "LOGIN_TIMEOUT"):
                self._send_json(200, {"wx_errcode": 402})
            elif qr in ("CANCELLED", "LOGIN_CANCELLED"):
                self._send_json(200, {"wx_errcode": 403})
            else:  # CONFIRMED
                self._send_json(200, {"wx_errcode": 405, "wx_code": "mock_wx_code_xyz123"})
            return

        if path == "/shelf/sync":
            if query.get("onlyBookid", ["0"])[0] == "1":
                self._send_json(400, {"errcode": -400, "errmsg": "onlyBookid rejected in E-Ink 2.1.2"})
                return
            synckey_req = int(query.get("synckey", ["0"])[0])
            with GLOBAL_STATE.lock:
                books_snap = [dict(b) for b in GLOBAL_STATE.books]
                progress_snap = {bid: dict(p) for bid, p in GLOBAL_STATE.progress_data.items()}
                lecture_snap = [dict(b) for b in GLOBAL_STATE.lecture_books]
                synckey_snap = int(GLOBAL_STATE.synckey)
                book_versions_snap = dict(GLOBAL_STATE.book_versions)
                default_ver_snap = int(GLOBAL_STATE.book_version)

            if synckey_req > 0 and synckey_req == synckey_snap:
                self._send_json(200, {
                    "books": [],
                    "bookProgress": [],
                    "removed": [],
                    "synckey": synckey_snap,
                })
                return
            books_out = self._books_with_versions(books_snap, book_versions_snap, default_ver_snap)
            progress_list = [
                {"bookId": bid, "chapterUid": p.get("chapterUid", 1), "progress": p.get("progress", 0), "updateTime": p.get("updateTime", 1700000000)}
                for bid, p in progress_snap.items()
            ]
            self._send_json(200, {
                "books": books_out,
                "bookProgress": progress_list,
                "lectureBooks": lecture_snap,
                "removed": [],
                "synckey": synckey_snap,
            })
            return

        if path == "/book/info":
            book_id = query.get("bookId", [""])[0]
            with GLOBAL_STATE.lock:
                match = next((dict(b) for b in GLOBAL_STATE.books if b.get("bookId") == book_id), None)
                book_versions_snap = dict(GLOBAL_STATE.book_versions)
                default_ver_snap = int(GLOBAL_STATE.book_version)
                ch_count = len(GLOBAL_STATE.chapters.get(book_id, []))
            if not match:
                self._send_json(404, {"errcode": -100, "errmsg": "book not found"})
                return
            ver = self._effective_book_version_from(match, book_versions_snap, default_ver_snap)
            match["bookVersion"] = ver
            match["version"] = ver
            match.setdefault("lastChapterIdx", ch_count)
            self._send_json(200, match)
            return

        if path == "/feature":
            self._send_json(200, {"feature": {"guest_token": GLOBAL_STATE.guest_token}})
            return

        if path == "/config":
            self._send_json(200, {"token": GLOBAL_STATE.config_token})
            return

        if path.startswith("/mock/chapter_tar/"):
            key = path[len("/mock/chapter_tar/"):]
            payload = GLOBAL_STATE.chapter_tars.get(key)
            if payload is None:
                self._send_json(404, {"errcode": -404, "errmsg": "chapter_tar not found"})
                return
            raw_tar = base64.b64decode(payload) if isinstance(payload, str) else bytes(payload)
            self.send_response(200)
            self.send_header("Content-Type", "application/x-tar")
            self.send_header("Content-Length", str(len(raw_tar)))
            self.end_headers()
            self.wfile.write(raw_tar)
            return

        if path == "/book/chapterdownload":
            self._handle_chapter_download(query)
            return

        if path == "/book/getProgress":
            book_id = query.get("bookId", ["test_book_101"])[0]
            with GLOBAL_STATE.lock:
                raw_prog = GLOBAL_STATE.progress_data.get(book_id)
                prog = dict(raw_prog) if raw_prog is not None else None
            if not prog:
                prog = {"bookId": book_id, "chapterUid": 0, "progress": 0}
            self._send_json(200, {"bookId": book_id, "book": prog})
            return

        if path.startswith("/covers/"):
            with GLOBAL_STATE.lock:
                err_status = GLOBAL_STATE.cover_errors.get(path)
            if err_status:
                self._send_json(int(err_status), {"errcode": -err_status, "errmsg": "cover error"})
                return
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length", str(len(_MINIMAL_JPEG)))
            self.end_headers()
            self.wfile.write(_MINIMAL_JPEG)
            return

        if path.startswith("/untrusted") or path.startswith("/thirdparty"):
            self._send_json(200, {"status": "ok", "message": "Untrusted asset fetched safely"})
            return

        # 404 default
        self._send_json(404, {"errcode": -404, "errmsg": f"Endpoint not found: {path}"})

    def do_POST(self) -> None:
        body = self._read_body()
        if not self._record_and_check_security(body):
            return

        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        query = urllib.parse.parse_qs(parsed.query)

        if self._handle_forced_errors(path):
            return

        # Control endpoints
        if path == "/mock/control/reset":
            GLOBAL_STATE.reset()
            self._send_json(200, {"status": "ok", "message": "Mock server state reset successfully"})
            return

        if path == "/mock/control/clear_history":
            with GLOBAL_STATE.lock:
                GLOBAL_STATE.history = []
                GLOBAL_STATE.security_violations = []
            self._send_json(200, {"status": "ok", "message": "History cleared"})
            return

        if path == "/mock/control/set_state":
            try:
                updates = json.loads(body.decode("utf-8")) if body else {}
                GLOBAL_STATE.set_state(updates)
                self._send_json(200, {"status": "ok", "message": "State updated"})
            except Exception as exc:
                self._send_json(400, {"status": "error", "message": str(exc)})
            return

        # WeRead E-Ink 2.1.2 Auth endpoints
        if path == "/login":
            try:
                b_json = json.loads(body.decode("utf-8")) if body else {}
            except Exception:
                self._send_json(400, {"errcode": -400, "errmsg": "invalid json"})
                return
            dev_id = str(b_json.get("deviceId", ""))
            dev_name = str(b_json.get("deviceName", ""))
            dev_type = b_json.get("deviceType")
            ts = b_json.get("timestamp")
            rnd = b_json.get("random")
            sig = str(b_json.get("signature", ""))
            expected_sig = eink_login_signature(ts, dev_id, rnd) if (ts is not None and rnd is not None) else ""
            if dev_type != 3 or dev_name != "BOOX" or not dev_id or sig != expected_sig:
                self._send_json(400, {"errcode": -400, "errmsg": "invalid login signature or deviceType"})
                return

            with GLOBAL_STATE.lock:
                rerr_snap = dict(GLOBAL_STATE.renew_error) if GLOBAL_STATE.renew_error else None
                vid_snap = GLOBAL_STATE.current_vid
                access_snap = GLOBAL_STATE.access_token
                refresh_snap = GLOBAL_STATE.refresh_token

            if "refreshToken" in b_json:
                if not b_json.get("refreshToken"):
                    self._send_json(401, {"errcode": -2013, "errmsg": "missing refreshToken"})
                    return
                if rerr_snap:
                    self._send_json(
                        rerr_snap.get("status", 401),
                        rerr_snap.get("body", {"errcode": -2013, "errmsg": "refresh token expired"}),
                        rerr_snap.get("headers"),
                    )
                    return
                self._send_json(200, {
                    "vid": vid_snap,
                    "accessToken": "mock_renewed_access_token",
                    "refreshToken": "mock_renewed_refresh_token",
                })
                return

            if not b_json.get("code") or not b_json.get("installId"):
                self._send_json(400, {"errcode": -400, "errmsg": "missing code or installId"})
                return
            self._send_json(200, {
                "vid": vid_snap,
                "accessToken": access_snap,
                "refreshToken": refresh_snap,
                "name": "KiikoReader",
            })
            return

        if path == "/book/chapterInfos":
            try:
                b_json = json.loads(body.decode("utf-8")) if body else {}
                req_bids = b_json.get("bookIds", ["test_book_101"])
            except Exception:
                req_bids = ["test_book_101"]

            with GLOBAL_STATE.lock:
                chapters_snap = {bid: [dict(c) for c in chs] for bid, chs in GLOBAL_STATE.chapters.items()}
                synckey_snap = int(GLOBAL_STATE.synckey)
                clear_all_snap = bool(GLOBAL_STATE.clear_all_toc)

            out_data = []
            for bid in req_bids:
                ch_list = chapters_snap.get(bid, [])
                out_data.append({
                    "bookId": bid,
                    "synckey": synckey_snap,
                    "clearAll": 1 if clear_all_snap else 0,
                    "updated": ch_list,
                    "removed": [],
                })
            self._send_json(200, {"data": out_data})
            return

        def _valid_book_sig(vid_val: str, entry: dict) -> bool:
            if verify_eink_book_sig(vid_val, entry, GLOBAL_STATE.guest_token):
                return True
            if "/feature" in GLOBAL_STATE.endpoint_errors:
                return verify_eink_book_sig(vid_val, entry, "5ecdcfd7f")
            return False

        def _update_prog(entry: dict) -> None:
            bid = str(entry.get("bookId", ""))
            if not bid:
                return
            with GLOBAL_STATE.lock:
                if not GLOBAL_STATE.update_progress_on_read:
                    return
                old = dict(GLOBAL_STATE.progress_data.get(bid, {}))
                old.update({
                    "chapterUid": entry.get("chapterUid", 1),
                    "chapterIdx": entry.get("chapterIdx", 1),
                    "chapterOffset": entry.get("chapterOffset", 0),
                    "bookVersion": entry.get("bookVersion", 0),
                    "progress": entry.get("progress", 0),
                    "readingTime": entry.get("readingTime", 0),
                    "updateTime": entry.get("timestamp", int(time.time())),
                    "summary": entry.get("summary", ""),
                })
                GLOBAL_STATE.progress_data[bid] = old

        if path == "/book/read":
            vid_hdr = self.headers.get("vid", "")
            try:
                b_json = json.loads(body.decode("utf-8")) if body else {}
            except Exception:
                self._send_json(400, {"errcode": -400, "errmsg": "invalid json"})
                return
            if (not b_json.get("deviceId") or not b_json.get("installId") or
                    b_json.get("appId") != b_json.get("deviceId") or
                    not isinstance(b_json.get("hours"), list) or
                    not b_json.get("recordCreateTimeZone") or
                    not _valid_book_sig(vid_hdr, b_json)):
                self._send_json(400, {"errcode": -400, "errmsg": "invalid E-Ink read signature"})
                return
            _update_prog(b_json)
            with GLOBAL_STATE.lock:
                synckey_snap = int(GLOBAL_STATE.synckey)
            self._send_json(200, {"succ": 1, "synckey": synckey_snap + 5})
            return

        if path == "/book/batchUploadProgress":
            vid_hdr = self.headers.get("vid", "")
            try:
                b_json = json.loads(body.decode("utf-8")) if body else {}
            except Exception:
                self._send_json(400, {"errcode": -400, "errmsg": "invalid json"})
                return
            outer_ts = b_json.get("timestamp")
            outer_rnd = b_json.get("random")
            outer_sig = b_json.get("signature", "")
            exp_outer = hashlib.sha256(f"{outer_ts}{GLOBAL_STATE.config_token}{outer_rnd}".encode("utf-8")).hexdigest()
            books = b_json.get("books")
            if outer_sig != exp_outer or not isinstance(books, list) or not books:
                self._send_json(400, {"errcode": -400, "errmsg": "invalid outer batch signature"})
                return
            for entry in books:
                if not isinstance(entry, dict) or entry.get("isResendReadingInfo") != 1 or not _valid_book_sig(vid_hdr, entry):
                    self._send_json(400, {"errcode": -400, "errmsg": "invalid inner batch signature"})
                    return
                if "chapterUid" not in entry:
                    # Route 3 time-only: must omit chapter coordinates and clear appId/installId
                    if entry.get("appId") != "" or entry.get("installId") != "" or "chapterIdx" in entry or "chapterOffset" in entry:
                        self._send_json(400, {"errcode": -400, "errmsg": "time-only batch leaked position"})
                        return
                else:
                    _update_prog(entry)
            self._send_json(200, {"succ": 1})
            return

        self._send_json(404, {"errcode": -404, "errmsg": f"Endpoint not found: {path}"})

    def _handle_chapter_download(self, query: dict) -> None:
        """Serve authentic encrypted chapter payloads or injected errors."""
        book_id = query.get("bookId", ["test_book_101"])[0]
        book_type = query.get("bookType", ["epub"])[0].lower()
        chapters_param = query.get("chapters", ["1"])[0]
        uid_parts = [p for p in chapters_param.split(",") if p and p != "0"]
        primary_uid_str = uid_parts[-1] if uid_parts else "1"
        try:
            primary_uid = int(primary_uid_str)
        except ValueError:
            primary_uid = 1

        with GLOBAL_STATE.lock:
            chapter_errors_snap = dict(GLOBAL_STATE.chapter_errors)
            books_snap = [dict(b) for b in GLOBAL_STATE.books]
            book_versions_snap = dict(GLOBAL_STATE.book_versions)
            default_ver_snap = int(GLOBAL_STATE.book_version)
            enforce_ver_snap = bool(GLOBAL_STATE.enforce_book_version)
            vid_snap = GLOBAL_STATE.current_vid
            chapters_for_book = [dict(c) for c in GLOBAL_STATE.chapters.get(book_id, [])]

        # Check chapter-scoped error rules (e.g. 402 paywall per chapter)
        for check_uid in (uid_parts or [primary_uid_str]):
            for key in (f"{book_id}:{check_uid}", f"{book_id}:*", f"*:{check_uid}"):
                if key in chapter_errors_snap:
                    cerr = chapter_errors_snap[key]
                    self._send_json(
                        cerr.get("status", 402),
                        cerr.get("body", {"errcode": -2001, "errmsg": "Purchase required"}),
                        cerr.get("headers"),
                    )
                    return

        # Find book & expected version
        matched_book = next((b for b in books_snap if b.get("bookId") == book_id), None)
        expected_ver = (
            self._effective_book_version_from(matched_book, book_versions_snap, default_ver_snap)
            if matched_book
            else int(book_versions_snap.get(book_id, default_ver_snap))
        )
        req_ver_str = query.get("bookVersion", [None])[0]
        req_ver: int | None = None
        if req_ver_str is not None:
            try:
                req_ver = int(req_ver_str)
            except ValueError:
                self._send_json(400, {"errcode": -400, "errmsg": "Invalid bookVersion"})
                return
        if enforce_ver_snap and req_ver is not None:
            if req_ver != expected_ver:
                self._send_json(499, {"errcode": -2063, "errmsg": "Book version expired"})
                return

        fix_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "weread")

        # Legacy static fixture parity for test_book_101 ch1 v100 and txt_book_202 ch1 v1
        if book_type == "txt" and book_id == "txt_book_202" and primary_uid == 1 and (req_ver is None or req_ver == 1):
            tar_path = os.path.join(fix_dir, "sample_txt_chapter1.tar")
            if not os.path.exists(tar_path):
                self._send_json(500, {"errcode": -500, "errmsg": "Missing sample_txt_chapter1.tar fixture"})
                return
            with open(tar_path, "rb") as f:
                content = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "application/x-tar")
            self.send_header("Content-Length", str(len(content)))
            self.end_headers()
            self.wfile.write(content)
            return

        if book_type != "txt" and book_id == "test_book_101" and primary_uid == 1 and (req_ver is None or req_ver == 100):
            zip_path = os.path.join(fix_dir, "sample_epub_chapter0_and_1.zip")
            if not os.path.exists(zip_path):
                self._send_json(500, {"errcode": -500, "errmsg": "Missing sample_epub_chapter0_and_1.zip fixture"})
                return
            with open(zip_path, "rb") as f:
                content = f.read()
            secret = str(vid_snap)
            enc_key_hdr = encrypt_encrypt_key("test_password_123", secret)
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("encryptkey", enc_key_hdr)
            self.send_header("Content-Length", str(len(content)))
            self.end_headers()
            self.wfile.write(content)
            return

        # Dynamic multi-chapter / multi-book synthesis matching weread_chapter.c:assemble()
        ch_meta = next(
            (c for c in chapters_for_book if int(c.get("chapterUid", 0)) == primary_uid),
            None,
        )
        ch_idx = int(ch_meta.get("chapterIdx", primary_uid)) if ch_meta else primary_uid
        ch_title = ch_meta.get("title", f"第{primary_uid}章") if ch_meta else f"第{primary_uid}章"
        eff_ver = req_ver if req_ver is not None else expected_ver

        if book_type == "txt":
            suffix = f"_{primary_uid}_o"
            max_bid_bytes = max(1, 100 - len(suffix.encode("utf-8")))
            bid_safe = book_id.encode("utf-8")[:max_bid_bytes].decode("utf-8", errors="ignore")
            leaf_name = f"{bid_safe}{suffix}"
            info_json = {
                "bookId": book_id,
                "bookVersion": eff_ver,
                "chapters": [
                    {
                        "chapterUid": primary_uid,
                        "chapterIdx": ch_idx,
                        "title": ch_title,
                        "files": [leaf_name],
                    }
                ],
            }
            info_bytes = json.dumps(info_json, ensure_ascii=False, indent=2).encode("utf-8")
            text_bytes = (
                f"{ch_title}\n"
                f"这是书籍 {book_id} 第 {primary_uid} 章（版本 {eff_ver}）的动态文本正文。\n"
                f"第一段用于验证多章缓存与离线阅读。\n"
                f"第二段用于验证位置映射与跨章跳转。\n"
            ).encode("utf-8")
            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tf:
                ti_info = tarfile.TarInfo(name="info.txt")
                ti_info.size = len(info_bytes)
                tf.addfile(ti_info, io.BytesIO(info_bytes))
                ti_txt = tarfile.TarInfo(name=leaf_name)
                ti_txt.size = len(text_bytes)
                tf.addfile(ti_txt, io.BytesIO(text_bytes))
            content = buf.getvalue()
            self.send_response(200)
            self.send_header("Content-Type", "application/x-tar")
            self.send_header("Content-Length", str(len(content)))
            self.end_headers()
            self.wfile.write(content)
            return

        # Dynamic EPUB ZipCrypto archive
        part_name = f"Text/chapter_{primary_uid}.xhtml"
        info_json = {
            "bookId": book_id,
            "bookVersion": eff_ver,
            "chapters": [
                {
                    "chapterUid": primary_uid,
                    "chapterIdx": ch_idx,
                    "title": ch_title,
                    "files": [part_name],
                }
            ],
        }
        entries = {
            "info.txt": json.dumps(info_json, ensure_ascii=False, indent=2).encode("utf-8"),
            "Styles/main.css": b"body { font-size: 16px; line-height: 1.6; }\np { text-indent: 2em; }",
            part_name: (
                f"<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                f"<!DOCTYPE html>\n"
                f"<html xmlns=\"http://www.w3.org/1999/xhtml\">\n"
                f"<head><title>{ch_title}</title><link rel=\"stylesheet\" href=\"../Styles/main.css\"/></head>\n"
                f"<body>\n<h1>{ch_title}</h1>\n"
                f"<p>这是书籍 {book_id} 第 {primary_uid} 章（版本 {eff_ver}）的动态 EPUB 正文。</p>\n"
                f"<p>支持全书离线缓存、章节跳转与跨章撤回。</p>\n"
                f"</body>\n</html>"
            ).encode("utf-8"),
        }
        content = _make_zipcrypto_zip(entries, b"test_password_123")
        secret = str(vid_snap)
        enc_key_hdr = encrypt_encrypt_key("test_password_123", secret)
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("encryptkey", enc_key_hdr)
        self.send_header("Content-Length", str(len(content)))
        self.end_headers()
        self.wfile.write(content)


def run_server(port: int = 8989) -> None:
    ready_file = f"/tmp/weread_mock_{port}.ready"
    if os.path.exists(ready_file):
        os.remove(ready_file)

    server_address = ("127.0.0.1", port)
    httpd = ThreadedHTTPServer(server_address, WeReadMockRequestHandler)

    with open(ready_file, "w") as f:
        f.write(f"READY:{port}\n")

    print(f"[WeReadMockServer] Listening on http://127.0.0.1:{port}", flush=True)

    def sig_handler(sig, frame):
        print("\n[WeReadMockServer] Shutting down...", flush=True)
        if os.path.exists(ready_file):
            try:
                os.remove(ready_file)
            except OSError:
                pass
        threading.Thread(target=httpd.shutdown).start()

    signal.signal(signal.SIGINT, sig_handler)
    signal.signal(signal.SIGTERM, sig_handler)

    try:
        httpd.serve_forever()
    finally:
        httpd.server_close()
        if os.path.exists(ready_file):
            try:
                os.remove(ready_file)
            except OSError:
                pass
        print("[WeReadMockServer] Server closed.", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description="WeRead Mock Server")
    default_port = int(os.environ.get("WEREAD_MOCK_PORT", "8989"))
    parser.add_argument("--port", type=int, default=default_port, help="Port to listen on (default 8989)")
    args = parser.parse_args()
    run_server(args.port)


if __name__ == "__main__":
    main()
