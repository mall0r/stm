-- logger shim: replaces Millennium's native logger module. The backend's
-- plugin_logger does `m_logger:info(...)` (colon = method call, passes self),
-- so return an object with info/warn/error methods. Writes to
-- $XDG_STATE_HOME/Lumen/lumen.log (~/.local/state/Lumen/lumen.log).
local ok_fs, fs = pcall(require, "fs")

local logger = {}
logger.__index = logger

local function resolve_log_path(xdg_state_home, home)
  local base
  if type(xdg_state_home) == "string" and xdg_state_home:sub(1, 1) == "/" then
    base = xdg_state_home:gsub("/+$", "")
    if base == "" then base = "/" end
  elseif type(home) == "string" and home ~= "" then
    local clean_home = home:gsub("/+$", "")
    if clean_home == "" then clean_home = "/" end
    base = (clean_home == "/" and "" or clean_home) .. "/.local/state"
  else
    base = "/tmp"
  end
  local dir = (base == "/" and "" or base) .. "/Lumen"
  return dir, dir .. "/lumen.log"
end

local LOG_DIR, LOG_PATH = resolve_log_path(os.getenv("XDG_STATE_HOME"), os.getenv("HOME"))

local function ensure_log_dir()
  if ok_fs and fs and fs.create_directories then
    fs.create_directories(LOG_DIR)
  end
end

local function write(level, msg)
  local f = io.open(LOG_PATH, "a")
  if not f then
    ensure_log_dir()
    f = io.open(LOG_PATH, "a")
  end
  if f then
    f:write(os.date("!%Y-%m-%dT%H:%M:%SZ ") .. level .. " " .. tostring(msg) .. "\n")
    f:close()
  end
end

function logger:info(msg)  write("INFO", msg) end
function logger:warn(msg)  write("WARN", msg) end
function logger:error(msg) write("ERROR", msg) end
function logger:get_log_path() return LOG_PATH end

logger._resolve_log_path = resolve_log_path

-- require("logger") returns the object itself (so m_logger:info works).
return setmetatable({}, logger)
