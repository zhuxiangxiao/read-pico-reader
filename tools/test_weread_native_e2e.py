#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 kiikoread
# SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
"""生产 C 实现的 HTTP 端到端验收。/ HTTP E2E for the production C implementation."""
import os
import json
import runpy
from pathlib import Path
import subprocess
import tempfile
import threading
import time

from weread_mock_server import GLOBAL_STATE, ThreadedHTTPServer, WeReadMockRequestHandler, encrypt_encrypt_key


class NativeHandler(WeReadMockRequestHandler):
    slow_qr=False
    chapter_two={}
    chapter_one={}
    def _record_and_check_security(self,body):
        self.request_body=body
        return super()._record_and_check_security(body)
    def do_GET(self):
        if self.path.startswith('/mock/cover-'):
            if not self._record_and_check_security(b''):return
            path=self.path.split('?')[0]
            if path=='/mock/cover-bytes':
                data=b'\xff\xd8\xffcover'
                self.send_response(200);self.send_header('Content-Length',str(len(data)))
            else:
                data=b'redirect'
                location='https://untrusted.storage.test/mock/cover-bytes'
                if path=='/mock/cover-loop':location='https://res.weread.qq.com/mock/cover-loop'
                if path=='/mock/cover-insecure':location='http://untrusted.storage.test/mock/cover-bytes'
                if path=='/mock/cover-long':location='https://untrusted.storage.test/'+('x'*2100)
                self.send_response(302);self.send_header('Location',location);self.send_header('Content-Length',str(len(data)))
            self.end_headers();self.wfile.write(data);return
        return super().do_GET()
    def _handle_chapter_download(self,query):
        uid=query.get("chapters",[""])[0].split(",")[-1]
        version=int(query.get("bookVersion",["0"])[0])
        if query.get("bookId",[""])[0]=="test_book_101" and (uid=="2" or (uid=="1" and version!=100)):
            if version!=GLOBAL_STATE.book_version:
                self._send_json(200,{"errcode":-2063});return
            chapter=(self.chapter_two if uid=="2" else self.chapter_one)[version]
            self.send_response(200)
            self.send_header("Content-Length",str(len(chapter)))
            self.send_header("encryptkey",encrypt_encrypt_key("test_password_123",str(GLOBAL_STATE.current_vid)))
            self.end_headers();self.wfile.write(chapter);return
        return super()._handle_chapter_download(query)
    def _send_json(self,status,data,extra_headers=None):
        # A successful E-Ink report changes the simulated authoritative position.
        # Failed/empty acknowledgements deliberately retain the old cloud position.
        is_report = self.path.startswith('/book/read') or self.path.startswith('/book/batchUploadProgress')
        if is_report and status==200 and data.get('succ') in (1,True):
            payload=json.loads(self.request_body)
            entry=payload['books'][0] if isinstance(payload.get('books'), list) else payload
            assert not any(k in entry for k in ('sync','dirty','positionPending','pendingPages','lastReportMs','updateTime'))
            if 'chapterUid' in entry:
                bid=entry['bookId']
                with GLOBAL_STATE.lock:
                    old=GLOBAL_STATE.progress_data.get(bid,{})
                    GLOBAL_STATE.progress_data[bid]={**old,**{k:entry[k] for k in ('chapterUid','chapterIdx','chapterOffset','progress','bookVersion') if k in entry}}
        # Normal QR ticket outlasts the old 3s window; QR long polls must receive confirmation beyond 15s.
        if self.slow_qr and self.path.startswith("/wxticket"):time.sleep(3.3)
        if self.slow_qr and self.path.startswith("/connect/l/qrconnect"):time.sleep(16.2)
        delay=GLOBAL_STATE.endpoint_errors.get(self.path.split('?')[0],{}).get("delay",0)
        if is_report and delay:time.sleep(delay)
        try:return super()._send_json(status,data,extra_headers)
        except (BrokenPipeError,ConnectionResetError):return


def main():
    root = Path(__file__).resolve().parents[1]
    build = Path(os.environ.get("WEREAD_NATIVE_BUILD", root / "build/weread-tests"))
    build.mkdir(parents=True, exist_ok=True)
    binary = build / "native-e2e"
    sources = [
        "tools/test_weread_native_e2e.c", "tools/weread_stubs/esp_http_client_mock.c",
        "tools/weread_stubs/cJSON.c", "main/book/book_source_weread.c",
        "main/book/book_weread_crypto.c", "main/book/html_text.c",
        *[f"main/weread/weread_{name}.c" for name in ("auth", "client", "store", "shelf", "toc", "chapter", "progress", "position", "runtime")],
    ]
    memory_flags=[]
    if os.environ.get("WEREAD_NATIVE_MEMORY")=="1":
        sources.append("tools/weread_stubs/heap_caps_memory_mock.c")
        memory_flags=["-DWEREAD_TEST_MEMORY","-Dmalloc=weread_test_malloc","-Dcalloc=weread_test_calloc",
                      "-Drealloc=weread_test_realloc","-Dfree=weread_test_free"]
    subprocess.run([
        os.environ.get("CC", "/usr/bin/cc"), "-std=c11", "-pthread", "-D_DEFAULT_SOURCE", "-DWEREAD_USE_ESP_HTTP_CLIENT",
        "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations", "-g",
        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-Itools/weread_stubs", "-Imain", "-Imain/book", "-Imain/weread",
        *memory_flags,*sources, "-lz", "-lm", "-o", str(binary),
    ], cwd=root, check=True)
    fixture=runpy.run_path(str(root/"tools/fixtures/weread/generate_fixtures.py"))
    NativeHandler.chapter_two={version:fixture["_make_zipcrypto_zip"]({
        "info.txt":json.dumps({"bookId":"test_book_101","bookVersion":version,"chapters":[{"chapterUid":2,"files":["Text/second.xhtml"]}]}).encode(),
        "Text/second.xhtml":"<html><body><p>第二章😀预读成功</p></body></html>".encode(),
    },b"test_password_123") for version in (0,100,101)}
    NativeHandler.chapter_one={version:fixture["_make_zipcrypto_zip"]({
        "info.txt":json.dumps({"bookId":"test_book_101","bookVersion":version,"chapters":[{"chapterUid":1,"files":["Text/first.xhtml"]}]}).encode(),
        "Text/first.xhtml":"<html><body><p>跨章缓存测试</p></body></html>".encode(),
    },b"test_password_123") for version in (0,101)}
    GLOBAL_STATE.reset()
    server = ThreadedHTTPServer(("127.0.0.1", 0), NativeHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        for slow_qr in (False,True):
            GLOBAL_STATE.reset();NativeHandler.slow_qr=slow_qr
            with tempfile.TemporaryDirectory(prefix="weread-native-e2e-") as cache:
                port = str(server.server_address[1])
                env = dict(os.environ, WEREAD_MOCK_PORT=port, WEREAD_API_BASE=f"http://127.0.0.1:{port}",
                           WEREAD_WX_OPEN_BASE=f"http://127.0.0.1:{port}", WEREAD_WX_LONG_BASE=f"http://127.0.0.1:{port}",
                           ASAN_OPTIONS="abort_on_error=1:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
                subprocess.run([str(binary), cache], cwd=root, env=env, check=True, timeout=90)
            history = GLOBAL_STATE.get_history()
            paths = [r["path"] for r in history]
            for expected in ("/wxticket", "/connect/sdk/qrconnect", "/connect/l/qrconnect", "/login", "/shelf/sync", "/book/info", "/book/getProgress", "/feature", "/book/read"):
                assert expected in paths, f"Missing E-Ink 2.1.2 endpoint {expected} in {set(paths)}"
            assert any(p.startswith("/book/chapterdownload") for p in paths)
            for forbidden in ("/web/getuid", "/web/getlogininfo", "/weblogin", "/shelf/syncbook", "/web/book/getProgress", "/web/book/read"):
                assert forbidden not in paths, f"Legacy endpoint {forbidden} leaked!"
            redirected=[r for r in history if r['path']=='/mock/cover-bytes']
            assert redirected and not any(k in redirected[0]['headers'] for k in ['cookie','authorization','accesstoken','vid'])
            assert not GLOBAL_STATE.security_violations
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=3)


if __name__ == "__main__":
    main()
