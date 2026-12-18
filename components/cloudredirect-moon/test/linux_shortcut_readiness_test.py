#!/usr/bin/env python3
"""Offline native/Lumen readiness exercise: pass the built Lumen binary as argv[1]."""
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile

CR = Path(__file__).resolve().parents[1]
LUMEN_LUA = CR.parent / "lumen/lua"
APP = 0xF0000001

# Build the real listener without injecting Steam or initializing a provider.
FIXTURE = r'''
#include "http_server.h"
#include "init_stop.h"
#include "cloud_storage.h"
#include "batch_tracker.h"
#include "log.h"
#include "native_shortcut_cloud.h"
#include <atomic>
#include <iostream>
#include <thread>

static std::atomic<uint32_t> current{77};
static std::atomic<bool> loggedOn{false}, enabled{false};
namespace CloudIntercept {
uint32_t GetAccountId() { return current; }
bool IsNamespaceApp(uint32_t) { return true; }
bool ShortcutDownloadMatches(uint32_t, uint32_t, const std::string&, const std::string&) { return false; }
ShortcutFile BatchTracker_ShortcutFile(uint32_t, uint32_t, const std::string&, bool) { return {}; }
bool BatchTracker_Put(const ShortcutFile&, const std::string&, std::vector<uint8_t>) { return false; }
}
namespace StatsEligibility {
bool HasNativeLicense(uint32_t) { return false; }
}
namespace NativeShortcutCloud {
ShortcutAccess::Grant Authorize(uint32_t, uint32_t) noexcept { return {}; }
bool StillAuthorized(const ShortcutAccess::Grant&) noexcept { return false; }
bool CanShowProperties(uint32_t, uint32_t app) noexcept { return enabled && app == 0xf0000001; }
}
namespace Log { void Write(const char*, ...) {} }
namespace CloudStorage {
std::vector<uint8_t> RetrieveBlob(uint32_t, uint32_t, const std::string&, bool* found,
                                 const std::string&) {
    *found = true;
    return {42};
}
}
extern "C" int drive(const char* storage) {
    if (!HttpServer::Start(storage, current)) return 1;
    LinuxInitStop::StopSignal stop;
    std::thread init([&] {
        LinuxInitStop::PollShortcutLogin(stop, [] {
            if (!loggedOn) return false;
            enabled = true;
            return true;
        });
    });
    std::cout << HttpServer::GetPort() << std::endl;
    std::string cmd;
    while (std::getline(std::cin, cmd) && cmd != "stop") {
        if (cmd == "login") {
            loggedOn = true;
            init.join();
        }
        if (cmd == "switch") current = 78;
        if (cmd == "disable") enabled = false;
        std::cout << "ok" << std::endl;
    }
    stop.Request();
    if (init.joinable()) init.join();
    HttpServer::Stop();
    return 0;
}
'''

LUA = r'''
local json = require("json")
local ready = require("cloudsettings").register({}, os.getenv("TEST_CONFIG"), {
  query = require("lumen_shortcut_cloud").ready,
}).LumenCloudShortcutStatus
local result = json.decode(ready(json.encode({ login = os.getenv("TEST_LOGIN"), appid = 0xf0000001 })))
local account = tonumber(os.getenv("TEST_ACCOUNT"))
assert(result.ready == (account ~= nil))
if account then assert(result.account == account and result.appid == 0xf0000001) end
'''


def run(*args, **kwargs):
    subprocess.run(args, check=True, timeout=30, **kwargs)


def build(work, steam):
    linux = CR / "src/platform/linux"
    common = CR / "src/common"
    flags = ["-I", linux, "-I", common, "-I", CR / "src/providers"]
    fixture = work / "fixture.cpp"
    fixture.write_text(FIXTURE)

    objects = []
    for stem in ("miniz", "miniz_tdef", "miniz_tinfl", "miniz_zip"):
        obj = work / (stem + ".o")
        run("cc", "-fPIC", "-DMINIZ_NO_STDIO", "-c", common / (stem + ".c"), "-o", obj)
        objects.append(obj)
    run("c++", "-std=c++20", "-shared", "-fPIC", "-pthread", "-DMINIZ_NO_STDIO", *flags,
        "-Wl,-z,defs", fixture, linux / "http_server.cpp", linux / "file_util.cpp", common / "json.cpp",
        *objects, "-o", work / "cloud_redirect.so")
    main = work / "main.cpp"
    main.write_text('extern "C" int drive(const char*); int main(int n, char** a) { return n == 2 ? drive(a[1]) : 1; }')
    run("c++", main, work / "cloud_redirect.so", "-o", steam)


def exercise(work, lumen):
    home = work / "home"
    steam_root = home / ".steam/steam"
    cfg = home / ".config/CloudRedirect"
    (cfg / "storage").mkdir(parents=True)
    (cfg / "app-sync.json").write_text(
        '{"shortcuts":{"77":{"4026531841":{"enabled":true,"path":"/lab/saves"}},'
        '"78":{"4026531841":{"enabled":true,"path":"/lab/saves"}}}}'
    )
    (steam_root / "config").mkdir(parents=True)
    (steam_root / "config/loginusers.vdf").write_text(
        '"users" { "76561197960265805" { "AccountName" "player" } '
        '"76561197960265806" { "AccountName" "other" } }'
    )
    exe = steam_root / "steam"  # Synthetic fixture, not a Steam binary.
    build(work, exe)
    lua_test = work / "test.lua"
    lua_test.write_text(LUA)
    endpoint = cfg / "shortcut-ready/query.sock"
    env = os.environ | {"HOME": str(home), "LUMEN_LUA_DIR": str(LUMEN_LUA), "TEST_CONFIG": str(cfg / "config.json")}

    def probe(login="player", account=None):
        run(lumen, "--test", lua_test, env=env | {"TEST_LOGIN": login, "TEST_ACCOUNT": str(account or "")})

    def packet(payload):
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
            conn.settimeout(1)
            conn.connect(str(endpoint))
            conn.sendall(payload)
            return conn.recv(16)

    def receive_ready(proc, timeout=5):
        import select
        assert select.select([proc.stdout], [], [], timeout)[0], "fixture did not answer"
        return proc.stdout.readline().strip()

    probe()  # Missing endpoint.
    proc = subprocess.Popen([exe, cfg / "storage"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            env=env, text=True)
    try:
        port = int(receive_ready(proc))
        assert endpoint.parent.stat().st_mode & 0o777 == 0o700
        assert endpoint.stat().st_mode & 0o777 == 0o600
        probe()  # Listener is up, but the live Steam session is not ready yet.
        proc.stdin.write("login\n")
        proc.stdin.flush()
        assert receive_ready(proc, timeout=2) == "ok", "activation waited for the five-second stats tick"
        probe(account=77)
        probe(login="other")
        endpoint.parent.chmod(0o755)
        probe()  # Unsafe directory modes fail closed even for the real listener.
        endpoint.parent.chmod(0o700)
        valid = struct.pack("!II", 77, APP)
        assert packet(valid) == valid
        for malformed in (valid[:-1], valid + b"x", struct.pack("!II", 77, 440), struct.pack("!II", 77, APP + 1)):
            assert packet(malformed) == b""
        # A sidecar cannot use the blob listener, even with a valid blob path.
        with socket.create_connection(("127.0.0.1", port), timeout=1) as blob:
            try:
                blob.sendall(b"GET /download/77/440/blob HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                assert blob.recv(64) == b""
            except ConnectionResetError:
                pass
        for command in ("switch", "disable"):
            proc.stdin.write(command + "\n")
            proc.stdin.flush()
            assert receive_ready(proc) == "ok"
            probe()
            probe(login="other", account=78 if command == "switch" else None)
        proc.stdin.write("stop\n")
        proc.stdin.flush()
        assert proc.wait(timeout=5) == 0
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait()
    assert not endpoint.exists()

    # Even a same-UID impostor with matching path/permissions gets no request data.
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as fake:
        fake.bind(str(endpoint))
        endpoint.chmod(0o600)
        fake.listen()
        fake.settimeout(1)
        probe()
        conn, _ = fake.accept()
        with conn:
            conn.settimeout(1)
            assert conn.recv(16) == b""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="cr-ready-") as tmp:
        exercise(Path(tmp), Path(sys.argv[1]).resolve(strict=True))
    print("linux_shortcut_readiness_test: PASS")
