-- sandbox: detect isolated-HOME sandboxes (Twinverse bwrap, etc.) and scope
-- /proc scans to processes sharing our HOME mount backing identity.
--
-- Twinverse runs each Steam instance in a bubblewrap mount+user namespace with
-- `--bind <data>/home_N $HOME` and `--proc /proc` (NO `--unshare-pid`), while
-- `$XDG_RUNTIME_DIR` (/run/user/<uid>) remains shared with the host. Because
-- `$HOME` keeps the same string path as the host, naive /proc scans (pgrep,
-- proc.lua, peerauth.lua) see the host's and sibling instances' processes, and
-- `$XDG_RUNTIME_DIR` files collide across instances.
--
-- Every process's `/proc/<pid>/mountinfo` is readable across user namespaces
-- and records `(major:minor, root)` for the mount covering `$HOME`. Crucially,
-- nested `pressure-vessel` (`srt-bwrap`) containers preserve the exact same
-- backing `(major:minor, backing_root)` for `$HOME`, while the host and sibling
-- sandboxes have distinct backing roots. Comparing that backing key scopes
-- every /proc lookup to the caller's environment without touching the host or
-- sibling instances.
local lfs = require("lfs")

local sandbox = {}

-- Decode Linux mountinfo octal escapes (e.g. \040 -> space, \134 -> backslash).
function sandbox.decode_mountinfo(s)
  if type(s) ~= "string" then return "" end
  return (s:gsub("\\([0-7][0-7][0-7])", function(oct)
    return string.char(tonumber(oct, 8))
  end))
end

function sandbox.normalize_path(p)
  if type(p) ~= "string" or p == "" then return "" end
  local stripped = p:gsub("/+$", "")
  if stripped == "" then return "/" end
  return stripped
end

function sandbox.canonical_home(home)
  home = home or os.getenv("HOME") or ""
  if home == "" then return "" end
  if type(lfs.realpath) == "function" then
    local real = lfs.realpath(home)
    if type(real) == "string" and real ~= "" then
      return sandbox.normalize_path(real)
    end
  end
  return sandbox.normalize_path(home)
end

-- mount_key_from_text(mountinfo_text, target_path) -> "<dev>|<backing_root>" | nil
-- Finds the last deepest mount point covering `target_path` and combines its
-- superblock `major:minor` with the resolved path inside that filesystem.
function sandbox.mount_key_from_text(mountinfo_text, target_path)
  if type(mountinfo_text) ~= "string" or mountinfo_text == "" then return nil end
  local target = sandbox.normalize_path(target_path)
  if target == "" or target:sub(1, 1) ~= "/" then return nil end

  local best_len = -1
  local best_key = nil
  for line in mountinfo_text:gmatch("[^\n]+") do
    local fields = {}
    local idx = 0
    for tok in line:gmatch("%S+") do
      idx = idx + 1
      fields[idx] = tok
      if idx >= 5 then break end
    end
    if idx >= 5 then
      local dev = fields[3]
      local root = sandbox.decode_mountinfo(fields[4])
      local mp = sandbox.normalize_path(sandbox.decode_mountinfo(fields[5]))
      local rem = nil
      local mlen = -1
      if mp == "/" then
        rem = target:sub(2)
        mlen = 1
      elseif target == mp then
        rem = ""
        mlen = #mp
      elseif target:sub(1, #mp + 1) == mp .. "/" then
        rem = target:sub(#mp + 2)
        mlen = #mp
      end
      if mlen >= 0 and mlen >= best_len then
        best_len = mlen
        local backing
        if rem == "" then
          backing = sandbox.normalize_path(root)
        else
          local base = root:gsub("/+$", "")
          backing = base .. "/" .. rem
        end
        best_key = dev .. "|" .. backing
      end
    end
  end
  return best_key
end

-- has_mount_at_path(mountinfo_text, target_path) -> boolean
-- True when `target_path` is itself an explicit mount point in mountinfo.
function sandbox.has_mount_at_path(mountinfo_text, target_path)
  if type(mountinfo_text) ~= "string" or mountinfo_text == "" then return false end
  local target = sandbox.normalize_path(target_path)
  if target == "" or target == "/" then return false end
  for line in mountinfo_text:gmatch("[^\n]+") do
    local idx = 0
    local mp_raw = nil
    for tok in line:gmatch("%S+") do
      idx = idx + 1
      if idx == 5 then mp_raw = tok; break end
    end
    if mp_raw and sandbox.normalize_path(sandbox.decode_mountinfo(mp_raw)) == target then
      return true
    end
  end
  return false
end

-- uid_map_is_unprivileged(text) -> boolean
-- Host initial user namespace maps `0 0 4294967295`. Unprivileged bwrap user
-- namespaces map a single uid (e.g. `1000 1000 1`).
function sandbox.uid_map_is_unprivileged(text)
  if type(text) ~= "string" then return false end
  local saw_line = false
  for line in text:gmatch("[^\n]+") do
    local inside, outside, length = line:match("^%s*(%d+)%s+(%d+)%s+(%d+)")
    if inside and outside and length then
      saw_line = true
      if tonumber(inside) == 0 and tonumber(outside) == 0 and tonumber(length) >= 65536 then
        return false
      end
    end
  end
  return saw_line
end

local function read_file(path)
  local f = io.open(path, "r")
  if not f then return nil end
  local data = f:read("*a")
  f:close()
  return data
end

local function env_flag_true(val)
  if type(val) ~= "string" then return false end
  local lower = val:lower()
  return lower == "1" or lower == "true" or lower == "yes"
end

-- is_sandboxed(opts) -> boolean
-- `opts` is injectable for tests: { env = {...}, uid_map = "...", mountinfo = "...", home = "..." }.
function sandbox.is_sandboxed(opts)
  opts = opts or {}
  local env_get
  if type(opts.env) == "table" then
    env_get = function(k) return opts.env[k] end
  else
    env_get = os.getenv
  end

  if env_flag_true(env_get("STM_SANDBOX")) then return true end
  for _, key in ipairs({
    "TWINVERSE_KWIN_INSTANCE",
    "TWINVERSE_UINPUT_SOCKET_DIR",
    "TWINVERSE_VIRTUAL_UINPUT",
  }) do
    local v = env_get(key)
    if type(v) == "string" and v ~= "" then return true end
  end
  local bash_env = env_get("BASH_ENV")
  if type(bash_env) == "string" and bash_env:find("/twinverse", 1, true) then
    return true
  end

  local uid_map = opts.uid_map
  if uid_map == nil and type(opts.env) ~= "table" then
    uid_map = read_file("/proc/self/uid_map")
  end
  if not sandbox.uid_map_is_unprivileged(uid_map) then
    return false
  end

  local home = opts.home or sandbox.canonical_home(env_get("HOME"))
  local mountinfo = opts.mountinfo
  if mountinfo == nil and type(opts.env) ~= "table" then
    mountinfo = read_file("/proc/self/mountinfo")
  end
  return sandbox.has_mount_at_path(mountinfo, home)
end

local g_cached_home = nil
local g_cached_self_key = nil
local g_cached_initialized = false

function sandbox.reset_cache()
  g_cached_home = nil
  g_cached_self_key = nil
  g_cached_initialized = false
end

-- self_home_key(root, home) -> "<dev>|<backing_root>" | nil
-- Cached for the default production call (`root == "/proc"`, `home == nil`).
function sandbox.self_home_key(root, home)
  local default_call = (root == nil or root == "/proc") and home == nil
  if default_call and g_cached_initialized then
    return g_cached_self_key, g_cached_home
  end
  local r = root or "/proc"
  local target_home = home and sandbox.normalize_path(home) or sandbox.canonical_home()
  local key = nil
  if target_home ~= "" then
    local mi = read_file(r .. "/self/mountinfo")
    if mi then
      key = sandbox.mount_key_from_text(mi, target_home)
    end
  end
  if default_call then
    g_cached_home = target_home
    g_cached_self_key = key
    g_cached_initialized = true
  end
  return key, target_home
end

-- pid_in_same_home(pid, root, self_key, home) -> boolean
-- When `self_key` is nil (e.g. unit-test fixture without /proc/self/mountinfo),
-- returns true so synthetic fixtures continue working unchanged.
function sandbox.pid_in_same_home(pid, root, self_key, home)
  local r = root or "/proc"
  local target_home = home
  if self_key == nil then
    self_key, target_home = sandbox.self_home_key(r, home)
  elseif target_home == nil then
    target_home = sandbox.canonical_home()
  end
  if not self_key or not target_home or target_home == "" then
    return true
  end
  local mi = read_file(r .. "/" .. tostring(pid) .. "/mountinfo")
  if not mi then return false end
  return sandbox.mount_key_from_text(mi, target_home) == self_key
end

return sandbox
