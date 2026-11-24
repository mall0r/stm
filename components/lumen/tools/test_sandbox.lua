-- Tests for lua/sandbox.lua and sandbox-scoped proc/peerauth/privatefs/deskcover.
local sandbox = require("sandbox")
local proc = require("proc")
local peerauth = require("peerauth")
local privatefs = require("privatefs")
local deskcover = require("deskcover")
local lfs = require("lfs")

local failures = 0
local function check(cond, msg)
  if cond then
    io.write("ok   " .. msg .. "\n")
  else
    io.write("FAIL " .. msg .. "\n")
    failures = failures + 1
  end
end

-- 1. mountinfo decoding & backing-root identity across host, Twinverse, and nested pressure-vessel
local host_mi = table.concat({
  "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw",
  "35 29 259:3 /@home /home rw,relatime - btrfs /dev/nvme0n1p3 rw,subvol=/@home",
}, "\n")

local host_pv_mi = table.concat({
  "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw",
  "101 29 259:3 /@home/alice /home/alice rw,relatime - btrfs /dev/nvme0n1p3 rw",
}, "\n")

local twinverse_1_mi = table.concat({
  "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw",
  "105 29 259:3 /@home/alice/.local/share/twinverse/home_1 /home/alice rw,relatime - btrfs /dev/nvme0n1p3 rw",
}, "\n")

local twinverse_1_pv_mi = table.concat({
  "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw",
  "210 29 259:3 /@home/alice/.local/share/twinverse/home_1 /home/alice rw,relatime - btrfs /dev/nvme0n1p3 rw",
}, "\n")

local twinverse_2_mi = table.concat({
  "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw",
  "106 29 259:3 /@home/alice/.local/share/twinverse/home_2 /home/alice rw,relatime - btrfs /dev/nvme0n1p3 rw",
}, "\n")

local host_key = sandbox.mount_key_from_text(host_mi, "/home/alice")
local host_pv_key = sandbox.mount_key_from_text(host_pv_mi, "/home/alice")
local tw1_key = sandbox.mount_key_from_text(twinverse_1_mi, "/home/alice")
local tw1_pv_key = sandbox.mount_key_from_text(twinverse_1_pv_mi, "/home/alice")
local tw2_key = sandbox.mount_key_from_text(twinverse_2_mi, "/home/alice")

check(host_key == "259:3|/@home/alice", "host mount key resolves subvol + home suffix: " .. tostring(host_key))
check(host_key == host_pv_key, "host and host pressure-vessel share exact HOME mount key")
check(tw1_key == "259:3|/@home/alice/.local/share/twinverse/home_1", "twinverse instance 1 key resolved")
check(tw1_key == tw1_pv_key, "twinverse instance 1 and nested pressure-vessel share exact HOME mount key")
check(host_key ~= tw1_key, "host key differs from twinverse instance 1")
check(tw1_key ~= tw2_key, "twinverse instance 1 key differs from instance 2")

-- Escaped spaces in mountinfo paths
local spaced_mi = "90 1 0:51 /My\\040Games/twinverse/home_1 /home/alice\\040smith rw - tmpfs tmpfs rw\n"
check(sandbox.mount_key_from_text(spaced_mi, "/home/alice smith") == "0:51|/My Games/twinverse/home_1",
  "mountinfo octal escapes decoded properly")

-- 2. uid_map & sandbox detection
check(not sandbox.uid_map_is_unprivileged("         0          0 4294967295\n"),
  "initial userns uid_map is not unprivileged")
check(sandbox.uid_map_is_unprivileged("      1000       1000          1\n"),
  "bwrap single-uid uid_map is unprivileged")

check(not sandbox.is_sandboxed({ env = { HOME = "/home/alice" }, uid_map = "0 0 4294967295\n", mountinfo = host_mi, home = "/home/alice" }),
  "host session is not sandboxed")
check(sandbox.is_sandboxed({ env = { STM_SANDBOX = "1", HOME = "/home/alice" } }),
  "STM_SANDBOX=1 detected")
check(sandbox.is_sandboxed({ env = { TWINVERSE_KWIN_INSTANCE = "1", HOME = "/home/alice" } }),
  "TWINVERSE_KWIN_INSTANCE detected")
check(sandbox.is_sandboxed({ env = { TWINVERSE_UINPUT_SOCKET_DIR = "/tmp/u", HOME = "/home/alice" } }),
  "TWINVERSE_UINPUT_SOCKET_DIR detected")
check(sandbox.is_sandboxed({ env = { BASH_ENV = "/tmp/twinverse-webhelper/gate.sh", HOME = "/home/alice" } }),
  "Twinverse BASH_ENV detected")
check(sandbox.is_sandboxed({
  env = { HOME = "/home/alice" },
  uid_map = "1000 1000 1\n",
  mountinfo = twinverse_1_mi,
  home = "/home/alice",
}), "generic bwrap unprivileged userns + HOME bind mount detected")

-- 3. proc.is_alive & proc.lib_mapped scope to HOME mount using synthetic /proc
local tmp = "/tmp/lumen-sandbox-test-" .. tostring(os.time()) .. "-" .. tostring(math.random(100000))
local function mkdir_p(p) os.execute("mkdir -p '" .. p .. "'") end
local function write_f(p, s) local f = assert(io.open(p, "w")); f:write(s); f:close() end

mkdir_p(tmp .. "/self")
mkdir_p(tmp .. "/101") -- host steam (different HOME mount)
mkdir_p(tmp .. "/202") -- instance 2 steam (different HOME mount)
mkdir_p(tmp .. "/303") -- instance 1 steam (SAME HOME mount)

local real_home = sandbox.canonical_home()
local mi_self = "10 1 0:51 /twinverse/home_1 " .. real_home .. " rw - tmpfs tmpfs rw\n"
local mi_host = "10 1 259:2 / / rw - ext4 /dev/sda1 rw\n"
local mi_inst2 = "10 1 0:51 /twinverse/home_2 " .. real_home .. " rw - tmpfs tmpfs rw\n"

write_f(tmp .. "/self/mountinfo", mi_self)
write_f(tmp .. "/101/comm", "steam\n")
write_f(tmp .. "/101/mountinfo", mi_host)
write_f(tmp .. "/101/maps", "7f000000 r-xp /home/u/.local/share/SLSsteam/SLSsteam.so\n")
write_f(tmp .. "/202/comm", "steam\n")
write_f(tmp .. "/202/mountinfo", mi_inst2)
write_f(tmp .. "/202/maps", "7f000000 r-xp /home/u/.local/share/SLSsteam/SLSsteam.so\n")

check(not proc.is_alive("steam", tmp), "proc.is_alive ignores host and sibling instance steam")
check(not proc.lib_mapped("steam", "SLSsteam.so", tmp), "proc.lib_mapped ignores host and sibling instance SLSsteam.so")

write_f(tmp .. "/303/comm", "steam\n")
write_f(tmp .. "/303/mountinfo", mi_self)
write_f(tmp .. "/303/maps", "7f000000 r-xp /home/u/.local/share/SLSsteam/SLSsteam.so\n")

check(proc.is_alive("steam", tmp), "proc.is_alive detects steam in same HOME mount")
check(proc.lib_mapped("steam", "SLSsteam.so", tmp), "proc.lib_mapped detects SLSsteam.so in same HOME mount")

-- 4. peerauth rejects Steam listener belonging to another sandbox
local fake_tcp = "  0: 0100007F:1F90 00000000:0000 0A 00000000:00000000 00:00000000 00000000 1000 0 99999 1\n"
local ok_wrong, reason_wrong = peerauth.verify(8080, {
  read_tcp = function() return fake_tcp end,
  read_tcp6 = function() return "" end,
  list_pids = function() return { 101 } end,
  fd_targets = function() return { "socket:[99999]" } end,
  exe_target = function() return "/home/alice/.local/share/Steam/ubuntu12_64/steamwebhelper" end,
  same_home = function() return false end,
})
check(not ok_wrong and reason_wrong == "wrong sandbox",
  "peerauth rejects Steam listener from another sandbox: " .. tostring(reason_wrong))

local ok_same, reason_same = peerauth.verify(8080, {
  read_tcp = function() return fake_tcp end,
  read_tcp6 = function() return "" end,
  list_pids = function() return { 303 } end,
  fd_targets = function() return { "socket:[99999]" } end,
  exe_target = function() return "/home/alice/.local/share/Steam/ubuntu12_64/steamwebhelper" end,
  same_home = function() return true end,
})
check(ok_same and reason_same == "steam",
  "peerauth accepts Steam listener in same sandbox")

-- 5. privatefs skips shared XDG_RUNTIME_DIR when sandboxed
local fake_xdg = tmp .. "/xdg"
local fake_home = tmp .. "/home"
mkdir_p(fake_xdg)
mkdir_p(fake_home)
local rdir = privatefs.runtime_dir({ xdg = fake_xdg, home = fake_home, sandboxed = true })
check(rdir == fake_home .. "/.cache/lumen-private",
  "privatefs uses HOME/.cache/lumen-private when sandboxed: " .. tostring(rdir))

-- 6. deskcover refuses to invoke host systemctl when sandboxed
local executed = false
local dc_ok = deskcover.run("--user", {
  sandboxed = true,
  execute = function() executed = true; return true end,
})
check(not dc_ok and not executed, "deskcover does not invoke host systemctl when sandboxed")

os.execute("rm -rf '" .. tmp .. "'")

if failures > 0 then
  io.write("test_sandbox: " .. tostring(failures) .. " FAILURE(S)\n")
  os.exit(1)
end
io.write("test_sandbox: ALL PASS\n")
