#!/usr/bin/env python3
"""Offline S3 transport test: python3 -I -B linux_shortcut_s3_test.py cloud_redirect.so [c++ ...]"""
import hashlib
from http.server import BaseHTTPRequestHandler
import json
import os
from pathlib import Path
import secrets
from socketserver import TCPServer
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
    def log_message(self, *args):
        pass

    def reply(self, status, body=b""):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def request_s3(self):
        path = unquote(self.path)
        objects = self.server.objects
        self.server.calls.append((self.command, path))
        auth = self.headers.get("Authorization", "")
        if not auth.startswith(f"AWS4-HMAC-SHA256 Credential={self.server.access}/"):
            return self.reply(403)
        if self.command == "PUT":
            objects[path] = self.rfile.read(int(self.headers["Content-Length"]))
            return self.reply(200)
        if path == "/bucket?versioning=":
            return self.reply(200, b"<VersioningConfiguration/>")
        if path == f"/bucket?list-type=2&prefix={APP}/blobs/":
            items = "".join(f"<Contents><Key>{key.removeprefix('/bucket/')}</Key>"
                            f"<Size>{len(data)}</Size></Contents>"
                            for key, data in objects.items() if key.startswith(f"/bucket/{APP}/blobs/"))
            return self.reply(200, f"<ListBucketResult>{items}<IsTruncated>false</IsTruncated></ListBucketResult>".encode())
        if path not in objects:
            return self.reply(404)
        if (path == STATE and self.command == "GET" and self.server.delayed_at is None
                and all(mirror in objects for mirror in MIRRORS)):
            self.server.delayed_at = len(self.server.calls) - 1
            time.sleep(1.25)
            try:
                return self.reply(200, objects[path])
            except (BrokenPipeError, ConnectionResetError):
                return  # curl closed the connection at its deadline.
        self.reply(200, objects[path])

    do_HEAD = do_GET = do_PUT = request_s3


def exercise(work, library, compiler):
    # Do not inherit proxy, session bus, loader or profile settings.
    env = {"PATH": os.defpath, "HOME": work, "TMPDIR": work, "XDG_RUNTIME_DIR": work,
           "XDG_CONFIG_HOME": work / "config", "XDG_DATA_HOME": work / "data",
           "XDG_STATE_HOME": work / "state", "XDG_CACHE_HOME": work / "cache", "NO_PROXY": "*"}
    src = TEST.parent / "src"
    fixture = work / "fixture"
    subprocess.run([*compiler, "-std=c++20", "-D_GLIBCXX_USE_CXX11_ABI=0", "-D_FILE_OFFSET_BITS=64",
                    "-I", src / "common", "-I", src / "providers", "-I", src / "platform/linux",
                    TEST / "linux_shortcut_s3_fixture.cpp", library, f"-Wl,-rpath,{library.parent}",
                    "-o", fixture], cwd=work, env=env, check=True, timeout=30)

    (work / "storage").mkdir()
    with TCPServer(("127.0.0.1", 0), S3) as server:
        server.objects = {}
        server.calls = []
        server.delayed_at = None
        server.access = secrets.token_hex(10)
        # A filename without '_' selects the file-only path in LinuxTokenStore.
        config = work / "s3.json"
        config.touch(mode=0o600)
        config.write_text(json.dumps({"access_key_id": server.access, "secret_access_key": secrets.token_hex(20),
                                      "bucket": "bucket", "endpoint": f"http://127.0.0.1:{server.server_address[1]}"}))
        thread = threading.Thread(target=server.serve_forever, args=(0.05,))
        thread.start()
        try:
            subprocess.run([fixture, work], cwd=work, env=env, check=True, timeout=10)
        finally:
            server.shutdown()
            thread.join()

    # After mirror repair: one timed-out GET, one successful GET outside the
    # scope, then the blob. No retry, fallback HEAD, or local cache hit.
    assert server.delayed_at is not None
    assert server.calls[server.delayed_at:] == [("GET", STATE), ("GET", STATE), ("GET", BLOB)], server.calls
    meta = f"/bucket/{APP}/"
    assert set(server.objects) == {BLOB, STATE, *MIRRORS}, server.objects.keys()
    assert server.objects[BLOB] == DATA
    assert server.objects[meta + "cn.cloudredirect"] == b"1"
    assert server.objects[meta + "root_token.cloudredirect"] == b"%LinuxHome%\n"
    assert server.objects[meta + "file_tokens.cloudredirect"] == b"slot 1.sav\t%LinuxHome%\n"
    state = json.loads(server.objects[STATE])
    assert state["shortcut_alias"] == ALIAS and state["cn"] == 1, state
    assert state["files"][NAME]["sha"] == SHA and state["files"][NAME]["size"] == len(DATA), state


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="cr-s3-", dir="/tmp") as tmp:
        exercise(Path(tmp), Path(sys.argv[1]).resolve(strict=True), sys.argv[2:] or ["c++"])
    print(f"linux_shortcut_s3_test: PASS ({APP}, SHA-1 {SHA}, no retries)")
