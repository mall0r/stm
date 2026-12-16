#!/usr/bin/env python3
"""Offline S3 transport test: python3 -I -B linux_shortcut_s3_test.py cloud_redirect.so [c++ ...]"""
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from itertools import count
import json
import os
from pathlib import Path
import secrets

import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import unquote

TEST = Path(__file__).resolve().parent
APP = f"77/{0xf0000001}"
ALIAS = f".stm-shortcut-cloud/{APP}"
NAME = "slot 1.sav"
DATA = b"\x00S3\xff"
SHA = hashlib.sha1(DATA).hexdigest()
BLOB = f"/bucket/{APP}/blobs/{NAME}/{SHA}"
STATE = f"/bucket/{APP}/state.cloudredirect"
MIRRORS = tuple(f"/bucket/{APP}/{name}" for name in (
    "cn.cloudredirect", "root_token.cloudredirect", "file_tokens.cloudredirect"))


class S3(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        with self.server.lock:
            self.connection_id = next(self.server.connection_ids)

    def log_message(self, *args):
        pass

    def reply(self, status, body=b"", *, location=None):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        if location is not None:
            self.send_header("Location", location)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def request_transport(self, path):
        auth = self.headers.get("Authorization")
        url = f"http://{self.server.endpoint}/transport"
        if path == "/transport/auth":
            return self.reply(302, location=f"{url}/redirect") if auth == "Bearer fixture-only" else self.reply(403)
        if auth is not None:
            return self.reply(403)
        if path == "/transport/redirect":
            return self.reply(302, location=f"{url}/data")
        if path == "/transport/data":
            return self.reply(200, b"redirected")
        if path in ("/transport/a", "/transport/b"):
            try:
                self.server.parallel.wait(timeout=2)
            except threading.BrokenBarrierError:
                return self.reply(503)
            return self.reply(200, path.encode())
        return self.reply(404)

    def s3_response(self, path, payload):
        objects = self.server.objects
        auth = self.headers.get("Authorization", "")
        if not auth.startswith(f"AWS4-HMAC-SHA256 Credential={self.server.access}/"):
            return 403, b""
        if self.command == "PUT":
            objects[path] = payload
            return 200, b""
        if self.command == "DELETE":
            del objects[path]
            return 204, b""
        if path == "/bucket?versioning=":
            return 200, b"<VersioningConfiguration/>"
        if path == f"/bucket?list-type=2&prefix={APP}/blobs/":
            items = "".join(f"<Contents><Key>{key.removeprefix('/bucket/')}</Key>"
                            f"<Size>{len(data)}</Size></Contents>"
                            for key, data in objects.items() if key.startswith(f"/bucket/{APP}/blobs/"))
            return 200, f"<ListBucketResult>{items}<IsTruncated>false</IsTruncated></ListBucketResult>".encode()
        return (200, objects[path]) if path in objects else (404, b"")

    def handle_request(self):
        path = unquote(self.path)
        payload = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.command != "PUT" and payload:
            return self.reply(400)
        if path.startswith("/transport/"):
            return self.request_transport(path)
        with self.server.lock:
            self.server.calls.append((self.command, path, self.connection_id))
            status, body = self.s3_response(path, payload)
            delayed = (status == 200 and path == STATE and self.command == "GET" and self.server.delayed_at is None
                       and all(mirror in self.server.objects for mirror in MIRRORS))
            if delayed:
                self.server.delayed_at = len(self.server.calls) - 1
        if delayed:
            time.sleep(1.25)
        try:
            self.reply(status, body)
        except (BrokenPipeError, ConnectionResetError):
            if not delayed:
                raise  # Only the intentionally delayed response may hit a closed connection.

    do_HEAD = do_GET = do_PUT = do_DELETE = handle_request


def exercise(work, library, compiler):
    # Do not inherit proxy, session bus, loader or profile settings.
    env = {"PATH": os.defpath, "HOME": work, "TMPDIR": work, "XDG_RUNTIME_DIR": work,
           "XDG_CONFIG_HOME": work / "config", "XDG_DATA_HOME": work / "data",
           "XDG_STATE_HOME": work / "state", "XDG_CACHE_HOME": work / "cache", "NO_PROXY": "*"}
    src = TEST.parent / "src"
    fixture = work / "fixture"
    subprocess.run([*compiler, "-std=c++20", "-pthread", "-D_GLIBCXX_USE_CXX11_ABI=0", "-D_FILE_OFFSET_BITS=64",
                    "-I", src / "common", "-I", src / "providers", "-I", src / "platform/linux",
                    TEST / "linux_shortcut_s3_fixture.cpp", library, f"-Wl,-rpath,{library.parent}",
                    "-o", fixture], cwd=work, env=env, check=True, timeout=30)

    (work / "storage").mkdir()
    with ThreadingHTTPServer(("127.0.0.1", 0), S3) as server:
        server.endpoint = f"127.0.0.1:{server.server_address[1]}"
        server.lock = threading.Lock()
        server.connection_ids = count()
        server.parallel = threading.Barrier(2)
        server.objects = {}
        server.calls = []
        server.delayed_at = None
        server.access = secrets.token_hex(10)
        # A filename without '_' selects the file-only path in LinuxTokenStore.
        config = work / "s3.json"
        config.touch(mode=0o600)
        config.write_text(json.dumps({"access_key_id": server.access, "secret_access_key": secrets.token_hex(20),
                                      "bucket": "bucket", "endpoint": f"http://{server.endpoint}"}))
        thread = threading.Thread(target=server.serve_forever, args=(0.05,))
        thread.start()
        try:
            subprocess.run([fixture, work, server.endpoint], cwd=work, env=env, check=True, timeout=10)
        finally:
            server.shutdown()
            thread.join()

    # After mirror repair: one timed-out GET, one successful GET outside the
    # scope, then the blob. No retry, fallback HEAD, or local cache hit.
    assert server.delayed_at is not None
    tail = server.calls[server.delayed_at:]
    assert [(method, path) for method, path, _ in tail] == [("GET", STATE), ("GET", STATE), ("GET", BLOB)], server.calls
    assert tail[0][2] != tail[1][2], tail  # The timed-out socket cannot serve the next request.
    connections = [conn for _, _, conn in server.calls[:server.delayed_at]]
    unique_connections = len(set(connections))
    assert unique_connections < len(connections), f"no S3 TCP connection reused: {server.calls}"
    meta = f"/bucket/{APP}/"
    assert set(server.objects) == {BLOB, STATE, *MIRRORS}, server.objects.keys()
    assert [path for method, path, _ in server.calls if method == "DELETE"] == [f"/bucket/{APP}/blobs/old/{NAME}/{SHA}"]
    assert server.objects[BLOB] == DATA
    assert server.objects[meta + "cn.cloudredirect"] == b"1"
    assert server.objects[meta + "root_token.cloudredirect"] == b"%LinuxHome%\n"
    assert server.objects[meta + "file_tokens.cloudredirect"] == b"slot 1.sav\t%LinuxHome%\n"
    state = json.loads(server.objects[STATE])
    assert state["shortcut_alias"] == ALIAS and state["cn"] == 1, state
    assert state["files"][NAME]["sha"] == SHA and state["files"][NAME]["size"] == len(DATA), state
    print(f"S3 keep-alive: {len(connections)} requests over {unique_connections} TCP connections before timeout")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="cr-s3-", dir="/tmp") as tmp:
        exercise(Path(tmp), Path(sys.argv[1]).resolve(strict=True), sys.argv[2:] or ["c++"])
    print(f"linux_shortcut_s3_test: PASS ({APP}, SHA-1 {SHA}, no retries)")
