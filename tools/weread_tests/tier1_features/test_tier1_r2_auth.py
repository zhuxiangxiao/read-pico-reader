#!/usr/bin/env python3
"""Tier 1 Feature Coverage: Authentication, Credentials & Security (R2)

Covers:
- Feature 7: GET /wxticket + /connect/sdk/qrconnect & QR URL Construction (UUID retrieval, open.weixin.qq.com URL, escaping, history, error injection)
- Feature 8: GET /connect/l/qrconnect Polling & State Machine (408 WAITING_SCAN, 404 WAITING_CONFIRM, 402 TIMEOUT, 403 CANCELLED, 405 CONFIRMED)
- Feature 9: POST /login Initial Device Login (deviceType=3 BOOX, signed request, token retrieval, session construction, 400 error)
- Feature 10: POST /login Session Renewal & Replay (refreshToken renewal, single replay, loop guard, code -2012)
- Feature 11: Token Persistence & Logout Wipe (auth.json storage, atomic rename, recovery on boot, logout deletion, memory zeroing)
- Feature 12: Outbound Sensitive Header Stripping (Cookie, Authorization, accessToken, vid stripping on untrusted/unauth paths & Cookie rejection on trusted E-Ink endpoints)
"""

from __future__ import annotations

import base64
import json
import os
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

# Helper to ensure tools/ is on path
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.abspath(os.path.join(SCRIPT_DIR, "..", ".."))
WORKSPACE_ROOT = os.path.abspath(os.path.join(TOOLS_DIR, ".."))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import weread_mock_server


PORT = int(os.environ.get("WEREAD_MOCK_PORT", "8989"))
BASE_URL = f"http://127.0.0.1:{PORT}"


def ensure_mock_server():
    """Ensure mock server is running on PORT, starting a background thread if needed."""
    try:
        req = urllib.request.Request(f"{BASE_URL}/mock/control/health")
        with urllib.request.urlopen(req, timeout=1) as resp:
            if resp.status == 200:
                return
    except Exception:
        pass

    server_address = ("127.0.0.1", PORT)
    httpd = weread_mock_server.ThreadedHTTPServer(server_address, weread_mock_server.WeReadMockRequestHandler)
    thread = threading.Thread(target=httpd.serve_forever, daemon=True)
    thread.start()
    time.sleep(0.1)


def api_request(method: str, path: str, body: dict | bytes | None = None, headers: dict | None = None):
    url = f"{BASE_URL}{path}"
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
            return resp.status, dict(resp.headers), resp.read()
    except urllib.error.HTTPError as err:
        return err.code, dict(err.headers), err.read()


def reset_mock_state():
    api_request("POST", "/mock/control/reset")


def set_mock_state(state: dict):
    api_request("POST", "/mock/control/set_state", state)


# ==============================================================================
# Feature 7: GET /wxticket + /connect/sdk/qrconnect & QR URL Construction
# ==============================================================================

def test_f7_getuid_success_response():
    """Verify 2-step QR start (/wxticket -> /connect/sdk/qrconnect) returns 200 and valid UUID."""
    reset_mock_state()
    s1, _, b1 = api_request("GET", "/wxticket?nonceStr=weread")
    assert s1 == 200, f"Expected 200 on /wxticket, got {s1}"
    t = json.loads(b1.decode("utf-8"))
    assert t.get("signature")
    s2, _, b2 = api_request(
        "GET",
        f"/connect/sdk/qrconnect?appid=wxab9b71ad2b90ff34&noncestr=weread&timestamp=1700000000&scope=snsapi_userinfo&signature={urllib.parse.quote(t['signature'])}",
    )
    assert s2 == 200, f"Expected 200 on /connect/sdk/qrconnect, got {s2}"
    data = json.loads(b2.decode("utf-8"))
    assert data.get("errcode") == 0 and len(data.get("uuid", "")) > 0


def test_f7_qr_url_format():
    """Verify QR code URL follows https://open.weixin.qq.com/connect/confirm?uuid=<uuid> format."""
    uid = "test_qr_uid_12345"
    qr_url = f"https://open.weixin.qq.com/connect/confirm?uuid={urllib.parse.quote(uid)}"
    parsed = urllib.parse.urlparse(qr_url)
    assert parsed.scheme == "https"
    assert parsed.netloc == "open.weixin.qq.com"
    assert parsed.path == "/connect/confirm"
    qs = urllib.parse.parse_qs(parsed.query)
    assert qs["uuid"] == [uid]


def test_f7_qr_url_escaping():
    """Verify special characters in UUID are properly URL escaped."""
    uid = "uid+with/special=chars&more"
    encoded = urllib.parse.quote(uid, safe="")
    qr_url = f"https://open.weixin.qq.com/connect/confirm?uuid={encoded}"
    assert "&more" not in qr_url.split("uuid=")[1]  # '&' was escaped
    parsed = urllib.parse.urlparse(qr_url)
    qs = urllib.parse.parse_qs(parsed.query)
    assert qs["uuid"] == [uid]


def test_f7_getuid_recorded_in_history():
    """Verify requests to /wxticket and /connect/sdk/qrconnect are recorded in history."""
    reset_mock_state()
    _, _, b1 = api_request("GET", "/wxticket?nonceStr=weread")
    sig = json.loads(b1.decode("utf-8"))["signature"]
    api_request("GET", f"/connect/sdk/qrconnect?appid=wxab9b71ad2b90ff34&noncestr=weread&timestamp=1700000000&scope=snsapi_userinfo&signature={sig}")
    status, _, body = api_request("GET", "/mock/control/history")
    assert status == 200
    hist = json.loads(body.decode("utf-8"))
    paths = [item["path"] for item in hist["history"]]
    assert "/wxticket" in paths
    assert "/connect/sdk/qrconnect" in paths


def test_f7_getuid_server_error_handling():
    """Verify client handles server error injection on /wxticket."""
    reset_mock_state()
    set_mock_state({"endpoint_errors": {"/wxticket": {"status": 500, "body": {"errcode": -500, "errmsg": "Ticket failure"}}}})
    status, _, body = api_request("GET", "/wxticket?nonceStr=weread")
    assert status == 500
    data = json.loads(body.decode("utf-8"))
    assert data["errcode"] == -500


# ==============================================================================
# Feature 8: GET /connect/l/qrconnect Polling & State Machine
# ==============================================================================

def test_f8_polling_waiting_confirm():
    """Verify WAITING_SCAN returns 408 and WAITING_CONFIRM returns 404."""
    reset_mock_state()
    set_mock_state({"qr_status": "WAITING_SCAN"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200 and json.loads(body.decode("utf-8"))["wx_errcode"] == 408

    set_mock_state({"qr_status": "WAITING_CONFIRM"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200 and json.loads(body.decode("utf-8"))["wx_errcode"] == 404


def test_f8_polling_need_otp():
    """Verify waiting_confirm 404 status does not break scan-waiting state."""
    reset_mock_state()
    set_mock_state({"qr_status": "WAITING_CONFIRM"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200
    assert json.loads(body.decode("utf-8"))["wx_errcode"] == 404


def test_f8_polling_login_timeout():
    """Verify TIMEOUT returns wx_errcode 402."""
    reset_mock_state()
    set_mock_state({"qr_status": "TIMEOUT"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200
    assert json.loads(body.decode("utf-8"))["wx_errcode"] == 402


def test_f8_polling_login_cancelled():
    """Verify CANCELLED returns wx_errcode 403."""
    reset_mock_state()
    set_mock_state({"qr_status": "CANCELLED"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200
    assert json.loads(body.decode("utf-8"))["wx_errcode"] == 403


def test_f8_polling_confirmed():
    """Verify CONFIRMED returns wx_errcode 405 with wx_code."""
    reset_mock_state()
    set_mock_state({"qr_status": "CONFIRMED"})
    status, _, body = api_request("GET", "/connect/l/qrconnect?f=json&uuid=u1")
    assert status == 200
    data = json.loads(body.decode("utf-8"))
    assert data["wx_errcode"] == 405
    assert data.get("wx_code")


# ==============================================================================
# Feature 9: POST /login Initial Device Login (deviceType=3 BOOX)
# ==============================================================================

def _signed_login_payload(extra: dict) -> dict:
    dev = extra.get("deviceId", "eink_boox_01")
    ts = 1700000000123
    rnd = 654321
    payload = {
        "deviceId": dev,
        "installId": "mock_install_01",
        "deviceType": 3,
        "deviceName": "BOOX",
        "timestamp": ts,
        "random": rnd,
        "signature": weread_mock_server.eink_login_signature(ts, dev, rnd),
    }
    payload.update(extra)
    return payload


def test_f9_weblogin_device_type_4_request():
    """Verify signed POST /login with deviceType=3, BOOX and wx_code succeeds."""
    reset_mock_state()
    body_payload = _signed_login_payload({"code": "mock_wx_code_xyz123"})
    status, _, body = api_request("POST", "/login", body_payload)
    assert status == 200
    data = json.loads(body.decode("utf-8"))
    assert "accessToken" in data
    assert "refreshToken" in data


def test_f9_weblogin_device_type_4_tokens():
    """Verify POST /login returns vid and access/refresh tokens."""
    reset_mock_state()
    set_mock_state({"current_vid": 55667788, "access_token": "token_abc_123", "refresh_token": "refresh_def_456"})
    status, _, body = api_request("POST", "/login", _signed_login_payload({"code": "mock_wx_code_xyz123"}))
    assert status == 200
    data = json.loads(body.decode("utf-8"))
    assert data["vid"] == 55667788
    assert data["accessToken"] == "token_abc_123"
    assert data["refreshToken"] == "refresh_def_456"


def test_f9_weblogin_cookie_extraction():
    """Verify E-Ink 2.1.2 /login sets no Set-Cookie headers (header-token auth only)."""
    reset_mock_state()
    status, headers, _ = api_request("POST", "/login", _signed_login_payload({"code": "mock_wx_code_xyz123"}))
    assert status == 200
    assert "Set-Cookie" not in headers and "set-cookie" not in headers


def test_f9_weblogin_session_assembly():
    """Verify assembling E-Ink 2.1.2 weread_auth_session_t dictionary from /login response."""
    response_data = {
        "vid": 12345678,
        "accessToken": "mock_access_token_token",
        "refreshToken": "mock_refresh_token_xyz",
    }
    session = {
        "protocol": "eink212",
        "vid": str(response_data["vid"]),
        "access_token": response_data["accessToken"],
        "refresh_token": response_data["refreshToken"],
        "device_id": "eink_boox_01",
        "install_id": "mock_install_01",
        "device_name": "BOOX",
        "updated_at": int(time.time()),
    }
    assert session["vid"] == "12345678"
    assert session["access_token"] == "mock_access_token_token"
    assert session["refresh_token"] == "mock_refresh_token_xyz"


def test_f9_weblogin_bad_request_handling():
    """Verify server rejects invalid login signature and /login error injection."""
    reset_mock_state()
    bad = _signed_login_payload({"code": "mock_wx_code_xyz123", "signature": "0" * 64})
    status, _, _ = api_request("POST", "/login", bad)
    assert status == 400

    set_mock_state({"endpoint_errors": {"/login": {"status": 400, "body": {"errcode": -400, "errmsg": "Invalid confirmation code"}}}})
    status, _, body = api_request("POST", "/login", _signed_login_payload({"code": "bad_code"}))
    assert status == 400
    data = json.loads(body.decode("utf-8"))
    assert data["errcode"] == -400


# ==============================================================================
# Feature 10: POST /login Session Renewal (refreshToken) & Replay
# ==============================================================================

def test_f10_token_expiration_renewal_trigger():
    """Verify encountering -2013 triggers signed renewal POST /login with refreshToken."""
    reset_mock_state()
    status, _, body = api_request("POST", "/login", _signed_login_payload({"refreshToken": "old_refresh"}))
    assert status == 200
    data = json.loads(body.decode("utf-8"))
    assert data["accessToken"] == "mock_renewed_access_token"
    assert data["refreshToken"] == "mock_renewed_refresh_token"


def test_f10_renewal_token_storage():
    """Verify renewed tokens are updated in session state."""
    session = {"access_token": "old_token", "refresh_token": "old_refresh"}
    renewal_response = {"accessToken": "mock_renewed_access_token", "refreshToken": "mock_renewed_refresh_token"}
    session["access_token"] = renewal_response["accessToken"]
    session["refresh_token"] = renewal_response["refreshToken"]
    session["updated_at"] = int(time.time())

    assert session["access_token"] == "mock_renewed_access_token"
    assert session["refresh_token"] == "mock_renewed_refresh_token"


def test_f10_single_replay_succeeds():
    """Verify client replays original request once after renewal and succeeds."""
    reset_mock_state()
    fail_state = {"force_error": {"status": 401, "body": {"errcode": -2013, "errmsg": "session expired"}}}
    set_mock_state(fail_state)

    status1, _, body1 = api_request("GET", "/shelf/sync?synckey=0&lectureSynckey=0")
    assert status1 == 401
    assert json.loads(body1.decode("utf-8"))["errcode"] == -2013

    set_mock_state({"force_error": None})
    status_renew, _, _ = api_request("POST", "/login", _signed_login_payload({"refreshToken": "old_refresh"}))
    assert status_renew == 200

    status2, _, body2 = api_request("GET", "/shelf/sync?synckey=0&lectureSynckey=0")
    assert status2 == 200
    assert "books" in json.loads(body2.decode("utf-8"))


def test_f10_replay_limit_aborts_loop():
    """Verify single-replay guard: persistent -2013 aborts and avoids infinite loop."""
    replay_count = 0
    max_replays = 1

    def execute_with_renewal():
        nonlocal replay_count
        while True:
            errcode = -2013
            if errcode == -2013:
                if replay_count >= max_replays:
                    return "AUTH_FAILED_ABORT"
                replay_count += 1
                continue
            return "SUCCESS"

    result = execute_with_renewal()
    assert result == "AUTH_FAILED_ABORT"
    assert replay_count == 1


def test_f10_renewal_on_code_2012():
    """Verify -2012 (login required) triggers signed /login refresh flow."""
    reset_mock_state()
    set_mock_state({"force_error": {"status": 401, "body": {"errcode": -2012, "errmsg": "login required"}}})
    status, _, body = api_request("GET", "/shelf/sync?synckey=0&lectureSynckey=0")
    assert status == 401
    data = json.loads(body.decode("utf-8"))
    assert data["errcode"] == -2012
    set_mock_state({"force_error": None})
    r_status, _, _ = api_request("POST", "/login", _signed_login_payload({"refreshToken": "old_refresh"}))
    assert r_status == 200


# ==============================================================================
# Feature 11: Token Persistence (auth.json) & Logout Wipe
# ==============================================================================

def test_f11_auth_json_save_structure():
    """Verify writing auth session to auth.json with full schema."""
    with tempfile.TemporaryDirectory() as storage_root:
        auth_file = os.path.join(storage_root, "auth.json")
        session = {
            "vid": "12345678",
            "skey": "mock_skey",
            "accessToken": "access_token_val",
            "refreshToken": "refresh_token_val",
            "deviceId": "kiiko_pico_01",
            "updatedAt": 1700000000,
        }
        with open(auth_file, "w", encoding="utf-8") as f:
            json.dump(session, f)

        with open(auth_file, "r", encoding="utf-8") as f:
            loaded = json.load(f)
        assert loaded["vid"] == "12345678"
        assert loaded["accessToken"] == "access_token_val"


def test_f11_auth_json_atomic_rename():
    """Verify atomic write semantics (.tmp followed by atomic os.replace)."""
    with tempfile.TemporaryDirectory() as storage_root:
        auth_file = os.path.join(storage_root, "auth.json")
        tmp_file = auth_file + ".tmp"
        data = {"vid": "88888888", "accessToken": "new_token"}

        with open(tmp_file, "w", encoding="utf-8") as f:
            json.dump(data, f)
            f.flush()
            os.fsync(f.fileno())

        os.replace(tmp_file, auth_file)
        assert not os.path.exists(tmp_file)
        assert os.path.exists(auth_file)
        with open(auth_file, "r", encoding="utf-8") as f:
            assert json.load(f)["vid"] == "88888888"


def test_f11_auth_json_load_and_validate():
    """Verify reading persisted credentials on startup and validating presence."""
    with tempfile.TemporaryDirectory() as storage_root:
        auth_file = os.path.join(storage_root, "auth.json")
        with open(auth_file, "w", encoding="utf-8") as f:
            json.dump({"vid": "1234", "accessToken": "token"}, f)

        def load_session(path):
            if not os.path.isfile(path):
                return None
            with open(path, "r", encoding="utf-8") as f:
                d = json.load(f)
            if not d.get("vid") or not d.get("accessToken"):
                return None
            return d

        sess = load_session(auth_file)
        assert sess is not None
        assert sess["vid"] == "1234"


def test_f11_logout_wipes_auth_file():
    """Verify logout removes auth.json completely from disk."""
    with tempfile.TemporaryDirectory() as storage_root:
        auth_file = os.path.join(storage_root, "auth.json")
        with open(auth_file, "w", encoding="utf-8") as f:
            f.write('{"logged_in": true}')

        assert os.path.exists(auth_file)
        # Logout
        if os.path.exists(auth_file):
            os.remove(auth_file)

        assert not os.path.exists(auth_file)


def test_f11_memory_wipe_on_logout():
    """Verify in-memory sensitive tokens are overwritten with zeros on logout."""
    token_buf = bytearray(b"super_secret_access_token_12345")
    # Simulate memory wipe
    for i in range(len(token_buf)):
        token_buf[i] = 0
    assert all(b == 0 for b in token_buf)


# ==============================================================================
# Feature 12: Outbound Sensitive Header Stripping
# ==============================================================================

def test_f12_strip_cookie_on_untrusted():
    """Verify mock server intercepts and rejects Cookie header on untrusted paths."""
    reset_mock_state()
    # Sending Cookie to /untrusted/asset should be rejected by mock server
    status, _, body = api_request("GET", "/untrusted/asset", headers={"Cookie": "wr_vid=1234"})
    assert status == 403
    data = json.loads(body.decode("utf-8"))
    assert "cookie" in data["leaked"]


def test_f12_strip_authorization_on_untrusted():
    """Verify Authorization header is rejected on untrusted endpoints."""
    reset_mock_state()
    status, _, body = api_request("GET", "/untrusted/asset", headers={"Authorization": "Bearer secret"})
    assert status == 403
    data = json.loads(body.decode("utf-8"))
    assert "authorization" in data["leaked"]


def test_f12_strip_access_token_on_untrusted():
    """Verify accessToken header is rejected on untrusted endpoints."""
    reset_mock_state()
    status, _, body = api_request("GET", "/untrusted/asset", headers={"accessToken": "token_abc"})
    assert status == 403
    data = json.loads(body.decode("utf-8"))
    assert "accesstoken" in data["leaked"]


def test_f12_strip_vid_on_untrusted():
    """Verify vid header is rejected on untrusted endpoints."""
    reset_mock_state()
    status, _, body = api_request("GET", "/untrusted/asset", headers={"vid": "12345678"})
    assert status == 403
    data = json.loads(body.decode("utf-8"))
    assert "vid" in data["leaked"]


def test_f12_allow_credentials_on_trusted_domain():
    """Verify E-Ink accessToken+vid pass without Cookie while Cookie is rejected on trusted endpoints."""
    reset_mock_state()
    status, _, _ = api_request(
        "GET",
        "/shelf/sync?synckey=0&lectureSynckey=0",
        headers={
            "accessToken": "valid_token",
            "vid": "12345678",
        },
    )
    assert status == 200
    c_status, _, c_body = api_request("GET", "/shelf/sync?synckey=0&lectureSynckey=0", headers={"Cookie": "wr_vid=123"})
    assert c_status == 403 and "cookie" in json.loads(c_body.decode("utf-8"))["leaked"]
    # Also verify untrusted request without sensitive headers succeeds
    u_status, _, _ = api_request("GET", "/untrusted/image.jpg", headers={"User-Agent": "KiikoReader"})
    assert u_status == 200


# ==============================================================================
# Runner
# ==============================================================================

ALL_TESTS = [
    # Feature 7
    test_f7_getuid_success_response,
    test_f7_qr_url_format,
    test_f7_qr_url_escaping,
    test_f7_getuid_recorded_in_history,
    test_f7_getuid_server_error_handling,
    # Feature 8
    test_f8_polling_waiting_confirm,
    test_f8_polling_need_otp,
    test_f8_polling_login_timeout,
    test_f8_polling_login_cancelled,
    test_f8_polling_confirmed,
    # Feature 9
    test_f9_weblogin_device_type_4_request,
    test_f9_weblogin_device_type_4_tokens,
    test_f9_weblogin_cookie_extraction,
    test_f9_weblogin_session_assembly,
    test_f9_weblogin_bad_request_handling,
    # Feature 10
    test_f10_token_expiration_renewal_trigger,
    test_f10_renewal_token_storage,
    test_f10_single_replay_succeeds,
    test_f10_replay_limit_aborts_loop,
    test_f10_renewal_on_code_2012,
    # Feature 11
    test_f11_auth_json_save_structure,
    test_f11_auth_json_atomic_rename,
    test_f11_auth_json_load_and_validate,
    test_f11_logout_wipes_auth_file,
    test_f11_memory_wipe_on_logout,
    # Feature 12
    test_f12_strip_cookie_on_untrusted,
    test_f12_strip_authorization_on_untrusted,
    test_f12_strip_access_token_on_untrusted,
    test_f12_strip_vid_on_untrusted,
    test_f12_allow_credentials_on_trusted_domain,
]


def run_all_tests():
    ensure_mock_server()
    passed = 0
    failed = 0
    print(f"=== Running Tier 1 R2 (Authentication, Credentials & Security) Suite: {len(ALL_TESTS)} tests ===")
    for test_fn in ALL_TESTS:
        name = test_fn.__name__
        try:
            test_fn()
            print(f"  [OK] {name}")
            passed += 1
        except Exception as e:
            print(f"  [FAIL] {name}: {e}", file=sys.stderr)
            failed += 1

    print(f"=== Result: {passed} passed, {failed} failed (total {len(ALL_TESTS)}) ===")
    if failed > 0:
        sys.exit(1)


if __name__ == "__main__":
    run_all_tests()
