-- CloudRedirect per-game choices. This sidecar is independent of provider
-- settings (which are applied only on Steam restart).
local lfs = require("lfs")
local json = require("json")
local nonce = require("nonce")
local privatefs = require("privatefs")
local manifestpins = require("manifestpins")
local b64 = require("b64")
local sha256 = require("sha256")

local games = {}
local MAX_CONFIG = 1024 * 1024
local MIN_CLOUD_ID = 0x80000000
local MAX_CLOUD_ID = 0xfffffffe
local MAX_SHORTCUT_KEY = 256
local MAX_SHORTCUT_NAME = 256

local function uint(value, min, max)
  local n = math.tointeger(tonumber(value))
  if n and n >= min and n <= max then return n end
end

local function trim_ascii(s)
  if type(s) ~= "string" then return "" end
  return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

function games.valid_shortcut_key(key)
  if type(key) ~= "string" or key == "" or #key > MAX_SHORTCUT_KEY then return false end
  if key:byte(1) == 0x20 or key:byte(#key) == 0x20 then return false end
  local prev_space = false
  for i = 1, #key do
    local b = key:byte(i)
    if b < 0x20 or b == 0x7f then return false end
    if b == 0x20 then
      if prev_space then return false end
      prev_space = true
    else
      prev_space = false
    end
  end
  return true
end

function games.valid_shortcut_name(name)
  if type(name) ~= "string" or #name > MAX_SHORTCUT_NAME then return false end
  for i = 1, #name do
    local b = name:byte(i)
    if b < 0x20 or b == 0x7f then return false end
  end
  return true
end

-- Locale-independent UTF-8 normalization (bit-for-bit parity with CloudRedirect
-- ShortcutIdentity::NormalizeKey in shortcut_identity.h).
function games.normalize_shortcut_key(name)
  if type(name) ~= "string" then return "" end
  local out = {}
  local pending_space = false
  local function emit(b)
    if pending_space and #out > 0 then out[#out + 1] = " " end
    pending_space = false
    out[#out + 1] = string.char(b)
  end
  local i, len = 1, #name
  while i <= len do
    local b0 = name:byte(i)
    local handled = false
    if b0 == 0xe2 and i + 2 <= len then
      local b1, b2 = name:byte(i + 1, i + 2)
      if (b1 == 0x84 and b2 == 0xa2) or (b1 == 0x80 and (b2 == 0x98 or b2 == 0x99)) then
        i = i + 3
        handled = true
      elseif b1 == 0x80 and (b2 == 0x93 or b2 == 0x94 or b2 == 0x9c or b2 == 0x9d) then
        if #out > 0 then pending_space = true end
        i = i + 3
        handled = true
      end
    elseif b0 == 0xc2 and i + 1 <= len then
      local b1 = name:byte(i + 1)
      if b1 == 0xae or b1 == 0xa9 then
        i = i + 2
        handled = true
      elseif b1 == 0xa0 then
        if #out > 0 then pending_space = true end
        i = i + 2
        handled = true
      end
    elseif b0 == 0xc3 and i + 1 <= len then
      local b1 = name:byte(i + 1)
      if (b1 >= 0x80 and b1 <= 0x96) or (b1 >= 0x98 and b1 <= 0x9e) then
        emit(0xc3)
        out[#out + 1] = string.char(b1 + 0x20)
        i = i + 2
        handled = true
      end
    end
    if not handled then
      if b0 < 0x80 then
        if b0 >= 0x41 and b0 <= 0x5a then
          emit(b0 + 32)
        elseif (b0 >= 0x61 and b0 <= 0x7a) or (b0 >= 0x30 and b0 <= 0x39) then
          emit(b0)
        elseif b0 == 0x27 or b0 == 0x60 then
          -- strip apostrophe
        else
          if #out > 0 then pending_space = true end
        end
      else
        emit(b0)
      end
      i = i + 1
    end
  end
  return table.concat(out)
end

function games.derive_shortcut_cloud_id(key)
  if not games.valid_shortcut_key(key) then return nil end
  local digest = sha256.digest("stm-shortcut-v1:" .. key)
  local b1, b2, b3, b4 = digest:byte(1, 4)
  local raw = (b1 << 24) | (b2 << 16) | (b3 << 8) | b4
  return MIN_CLOUD_ID | (raw % 0x7fffffff)
end

function games.derive_shortcut_cloud_id_from_name(name)
  local key = games.normalize_shortcut_key(name)
  if key == "" then return nil, "" end
  return games.derive_shortcut_cloud_id(key), key
end

local function read(path, limit)
  local f, err, code = io.open(path, "rb")
  if not f then return nil, err, code end
  local text = f:read(limit + 1) or ""
  f:close()
  if #text > limit then return nil, "file too large" end
  return text
end

local function directory(path)
  local dirs = {}
  pcall(function()
    for item in lfs.dir(path) do
      if item ~= "." and item ~= ".." then dirs[#dirs + 1] = item end
    end
  end)
  return dirs
end

-- Mirrors CloudRedirect's LuaDiscovery::TextUnlocksAppId: true when a live
-- (non-commented) `addappid(<id>)` or `addappid(<id>, ...)` call unlocks its
-- own app id. DLC-only scripts (e.g. for an owned base game) return false.
local function lua_unlocks_appid(text, appid)
  if type(text) ~= "string" then return false end
  local target = tostring(appid)
  for line in (text .. "\n"):gmatch("([^\n]*)\n") do
    local code = line:gsub("%-%-.*$", "")
    local pos = 1
    while true do
      local s, e = code:find("addappid", pos, true)
      if not s then break end
      local prev = s > 1 and code:sub(s - 1, s - 1) or ""
      if prev == "" or not prev:match("[%w_]") then
        local rest = code:sub(e + 1)
        local digits, sep = rest:match("^%s*%(%s*(%d+)%s*([%),])")
        if digits == target and sep then return true end
      end
      pos = e + 1
    end
  end
  return false
end

local function parse_yaml_additional_apps(text, require_cloud_enabled)
  if type(text) ~= "string" or text == "" then return {} end
  local disable_cloud = nil
  local in_list = false
  local out = {}
  for raw in (text .. "\n"):gmatch("([^\n]*)\n") do
    local line = raw:gsub("#.*$", ""):gsub("\r$", "")
    local dc = line:match("^%s*DisableCloud%s*:%s*(%S+)")
    if dc then
      local low = dc:lower()
      if low == "false" then disable_cloud = false
      elseif low == "true" then disable_cloud = true end
      in_list = false
    elseif line:match("^%s*AdditionalApps%s*:") then
      in_list = true
      local inline = line:match("^%s*AdditionalApps%s*:%s*%[(.-)%]")
      if inline then
        for digits in inline:gmatch("(%d+)") do
          local id = uint(digits, 1, 0xffffff)
          if id then out[id] = true end
        end
        in_list = false
      end
    elseif in_list then
      local item = line:match('^%s*%-%s*["\']?(%d+)["\']?%s*$')
      if item then
        local id = uint(item, 1, 0xffffff)
        if id then out[id] = true end
      elseif line:match("^%s*[%w_]+%s*:") then
        in_list = false
      end
    end
  end
  if require_cloud_enabled and disable_cloud ~= false then return {} end
  return out
end

local function default_sls_config_dirs()
  local dirs = {}
  local xdg = os.getenv("XDG_CONFIG_HOME")
  local home = os.getenv("HOME")
  if type(xdg) == "string" and xdg:sub(1, 1) == "/" then
    dirs[#dirs + 1] = xdg:gsub("/+$", "") .. "/SLSsteam"
  elseif type(home) == "string" and home:sub(1, 1) == "/" then
    dirs[#dirs + 1] = home:gsub("/+$", "") .. "/.config/SLSsteam"
  end
  if type(home) == "string" and home:sub(1, 1) == "/" then
    dirs[#dirs + 1] = home:gsub("/+$", "") .. "/.var/app/com.valvesoftware.Steam/.config/SLSsteam"
  end
  return dirs
end

-- Collect Steam AppIDs managed by SLSsteam (non-owned added games):
--   1. <Steam>/config/stplug-in/<id>.lua that unlocks <id>
--   2. ~/.config/SLSsteam/luaappids.yaml (AdditionalApps)
--   3. ~/.config/SLSsteam/config.yaml (AdditionalApps when DisableCloud: false)
local function sls_added_apps(root, opts)
  local added = {}
  if root then
    local stplug = root .. "/config/stplug-in"
    for _, entry in ipairs(directory(stplug)) do
      local id = uint(entry:match("^(%d+)%.lua$"), 1, 0xffffff)
      if id then
        local text = read(stplug .. "/" .. entry, MAX_CONFIG)
        if lua_unlocks_appid(text, id) then
          added[id] = true
        end
      end
    end
  end
  local dirs = (opts and opts.sls_config_dirs) or default_sls_config_dirs()
  for _, dir in ipairs(dirs) do
    local lua_text = read(dir .. "/luaappids.yaml", MAX_CONFIG)
    for id in pairs(parse_yaml_additional_apps(lua_text, false)) do
      added[id] = true
    end
  end
  for _, dir in ipairs(dirs) do
    local cfg_text = read(dir .. "/config.yaml", MAX_CONFIG)
    if cfg_text then
      for id in pairs(parse_yaml_additional_apps(cfg_text, true)) do
        added[id] = true
      end
      break
    end
  end
  return added
end

function games.read(path)
  if not path then return nil, "missing CloudRedirect config directory" end
  local text, err, code = read(path, MAX_CONFIG)
  if not text then
    if code == 2 then return { steam = {}, shortcuts = {} } end
    return nil, err
  end
  local ok, cfg = pcall(json.decode, text)
  if not ok or type(cfg) ~= "table" or not text:match("^%s*{") or
      (cfg.steam ~= nil and type(cfg.steam) ~= "table") or
      (cfg.shortcuts ~= nil and type(cfg.shortcuts) ~= "table") then
    return nil, "invalid app-sync.json"
  end
  cfg.steam, cfg.shortcuts = cfg.steam or {}, cfg.shortcuts or {}
  return cfg
end

local function mkdirs(path)
  if lfs.attributes(path, "mode") == "directory" then return true end
  local parent = path:match("^(.*)/[^/]+$")
  return parent and mkdirs(parent ~= "" and parent or "/") and lfs.mkdir(path)
end

local function write(path, cfg)
  local body = json.encode(cfg)
  if #body > MAX_CONFIG then return false, "too many game settings" end
  local parent = path:match("^(.*)/[^/]+$") or "."
  if not mkdirs(parent) then return false, "cannot create config directory" end
  local suffix = nonce.hex(12)
  if not suffix then return false, "cannot create temporary config" end
  local tmp = path .. "." .. suffix .. ".tmp"
  if not privatefs.write_private(tmp, body) then return false, "cannot write game settings" end
  local ok, err = os.rename(tmp, path)
  if not ok then os.remove(tmp) end
  return ok, err
end

-- Steam stores shortcut IDs as int32 in binary KeyValues. Preserve the same
-- bit pattern as the unsigned ID used by Steam's UI and by CloudRedirect.
function games.parse_shortcuts(text)
  local pos, depth = 1, 0
  local function cstring()
    local e = text:find("\0", pos, true)
    if not e then error("unterminated binary KeyValues string") end
    local value = text:sub(pos, e - 1)
    pos = e + 1
    return value
  end
  local function object()
    depth = depth + 1
    if depth > 16 then error("binary KeyValues nesting limit") end
    local out = {}
    while true do
      local kind = text:byte(pos)
      pos = pos + 1
      if kind == 8 then break end
      if not kind then error("truncated binary KeyValues") end
      local key = cstring():lower()
      if kind == 0 then out[key] = object()
      elseif kind == 1 then out[key] = cstring()
      elseif kind == 2 then out[key], pos = string.unpack("<I4", text, pos)
      elseif kind == 3 or kind == 4 or kind == 6 then pos = pos + 4
      elseif kind == 7 or kind == 10 then pos = pos + 8
      else error("unsupported binary KeyValues type") end
    end
    depth = depth - 1
    return out
  end
  local ok, root = pcall(object)
  local out = {}
  if ok and type(root.shortcuts) == "table" then
    for _, shortcut in pairs(root.shortcuts) do
      if type(shortcut) == "table" and uint(shortcut.appid, 0x80000000, 0xffffffff) then
        out[shortcut.appid] = shortcut
      end
    end
  end
  return out
end

local function account_shortcuts(root, account)
  if not root then return {} end
  local text = read(root .. "/userdata/" .. account .. "/config/shortcuts.vdf", 8 * MAX_CONFIG)
  return text and games.parse_shortcuts(text) or {}
end

local function shortcut_state(cfg, account, id)
  local entries = cfg.shortcuts[tostring(account)]
  local item = type(entries) == "table" and entries[tostring(id)]
  return type(item) == "table" and item or {}
end


function games.shortcut_artwork(root, raw_account, raw_appid)
  local account = uint(raw_account, 1, 0xffffffff)
  local id = uint(raw_appid, 0x80000000, 0xffffffff)
  if not root or not account or not id or not account_shortcuts(root, account)[id] then return nil end
  local base = root .. "/userdata/" .. account .. "/config/grid/" .. id
  local formats = { { "png", "png" }, { "jpg", "jpeg" }, { "jpeg", "jpeg" },
    { "webp", "webp" }, { "ico", "x-icon" } }
  for _, suffix in ipairs({ "", "_hero", "_icon", "p" }) do
    for _, format in ipairs(formats) do
      local path = base .. suffix .. "." .. format[1]
      if lfs.symlinkattributes(path, "mode") == "file" then
        local bytes = read(path, MAX_CONFIG)
        if bytes and #bytes > 0 then return "data:image/" .. format[2] .. ";base64," .. b64.encode(bytes) end
      end
    end
  end
  return nil, account, id
end

local function shortcut_game(cfg, account, id, entry)
  local item = shortcut_state(cfg, account, id)
  local path = type(item.path) == "string" and item.path or ""
  local steam_name = entry and entry.appname
  local default_cloud_id, default_cloud_key = games.derive_shortcut_cloud_id_from_name(steam_name)
  local explicit_cloud_id = uint(item.cloud_id, MIN_CLOUD_ID, MAX_CLOUD_ID)
  local configured = (item.enabled == true) or (path ~= "")
  local cloud_id, cloud_key, cloud_name, cloud_id_pinned, legacy_id

  if explicit_cloud_id then
    cloud_id = explicit_cloud_id
    cloud_key = (type(item.cloud_key) == "string" and games.valid_shortcut_key(item.cloud_key) and
      games.derive_shortcut_cloud_id(item.cloud_key) == explicit_cloud_id) and item.cloud_key or ""
    cloud_name = (type(item.cloud_name) == "string" and item.cloud_name ~= "") and item.cloud_name or (steam_name or "")
    cloud_id_pinned = true
    legacy_id = (cloud_key == "")
  elseif configured then
    -- Existing shortcut configured before portable IDs stays on its legacy local AppID.
    cloud_id = id
    cloud_key = ""
    cloud_name = steam_name or ""
    cloud_id_pinned = true
    legacy_id = true
  else
    cloud_id = default_cloud_id or id
    cloud_key = default_cloud_id and default_cloud_key or ""
    cloud_name = steam_name or ""
    cloud_id_pinned = false
    legacy_id = (default_cloud_id == nil)
  end

  return {
    appid = id,
    account = account,
    name = steam_name,
    shortcut = true,
    enabled = item.enabled == true and path ~= "",
    path = path,
    cloud_id = cloud_id,
    cloud_key = cloud_key,
    cloud_name = cloud_name,
    default_cloud_id = default_cloud_id,
    default_cloud_key = (default_cloud_id and default_cloud_key ~= "") and default_cloud_key or nil,
    cloud_id_pinned = cloud_id_pinned,
    legacy_id = legacy_id,
  }
end

function games.list(cfg, root, opts)
  local installed, registered, out = {}, {}, {}
  local added = sls_added_apps(root, opts)
  for key in pairs(cfg.steam) do
    local id = uint(key, 1, 0xffffff)
    if id then installed[id], registered[id] = true, true end
  end
  for id in pairs(added) do
    installed[id], registered[id] = installed[id] or true, true
  end
  if root then
    local paths = { [root] = true }
    local folders = read(root .. "/steamapps/libraryfolders.vdf", MAX_CONFIG) or
      read(root .. "/config/libraryfolders.vdf", MAX_CONFIG) or ""
    for path in folders:gmatch('"path"%s*"([^"]+)"') do
      if path:sub(1, 1) == "/" then paths[path] = true end
    end
    for library in pairs(paths) do
      local dir = library .. "/steamapps"
      for _, entry in ipairs(directory(dir)) do
        local id = uint(entry:match("^appmanifest_(%d+)%.acf$"), 1, 0xffffff)
        if id then
          local text = read(dir .. "/" .. entry, MAX_CONFIG) or ""
          installed[id] = text:match('"name"%s*"([^"]+)"') or installed[id] or true
        end
      end
    end
  end
  for id, name in pairs(installed) do
    local is_added = added[id] == true
    local override = cfg.steam[tostring(id)]
    local enabled
    if type(override) == "boolean" then
      enabled = override
    else
      enabled = is_added
    end
    out[#out + 1] = { appid = id, name = type(name) == "string" and name or nil,
      shortcut = false, owned = not is_added, enabled = enabled,
      needs_game_type = not registered[id] or nil }
  end
  local owners = {}
  for _, entry in ipairs(root and directory(root .. "/userdata") or {}) do
    local account = uint(entry, 1, 0xffffffff)
    if account then owners[account] = true end
  end
  for key in pairs(cfg.shortcuts) do
    local account = uint(key, 1, 0xffffffff)
    if account then owners[account] = true end
  end
  for account in pairs(owners) do
    local shortcuts = account_shortcuts(root, account)
    local saved = cfg.shortcuts[tostring(account)]
    for key in pairs(type(saved) == "table" and saved or {}) do
      local id = uint(key, 0x80000000, 0xffffffff)
      if id and not shortcuts[id] then shortcuts[id] = {} end
    end
    for id, entry in pairs(shortcuts) do
      out[#out + 1] = shortcut_game(cfg, account, id, entry)
    end
  end
  return out
end

-- Cloud listings include backup folders that may belong to a game not
-- installed on this PC. Only new manifest-only candidates require a positive
-- type; don't hide existing settings, imported games or backups just because
-- Steam has no metadata for them. Known tools are excluded from every source.
function games.filter_listings(response, lookup_types)
  local keys = { "games", "apps", "appids" }
  local ids, seen, backups = {}, {}, {}
  local function id_of(row)
    local raw = type(row) == "table" and row.appid or row
    return uint(raw, 1, 0xffffffff)
  end
  for _, key in ipairs(keys) do
    if type(response[key]) == "table" then
      for _, row in ipairs(response[key]) do
        local id = id_of(row)
        if id and id <= 0xffffff and not manifestpins.is_tool(id) then
          if not seen[id] then ids[#ids + 1], seen[id] = id, true end
          if key == "apps" and type(row) == "table" and (row.files or 0) > 0 then
            backups[id] = true
          end
        end
      end
    end
  end
  local types = #ids > 0 and lookup_types(ids) or nil
  for _, key in ipairs(keys) do
    if type(response[key]) == "table" then
      local kept = {}
      for _, row in ipairs(response[key]) do
        local id = id_of(row)
        local kind = id and types and types[tostring(id)]
        if id and not manifestpins.is_tool(id) and kind ~= false and
            (key ~= "games" or not row.needs_game_type or kind == true or backups[id]) then
          if key == "games" then row.needs_game_type = nil end
          kept[#kept + 1] = row
        end
      end
      response[key] = json.array(kept)
    end
  end
  return response
end

local function absolute_path(path, config_path)
  if type(path) ~= "string" or #path > 4096 or path:sub(1, 1) ~= "/" or path:find("%c") then return end
  local parts = {}
  for part in path:gmatch("[^/]+") do
    if part == ".." then return end
    if part ~= "." then parts[#parts + 1] = part end
  end
  local clean = "/" .. table.concat(parts, "/")
  local config_dir = config_path:match("^(.*)/[^/]+$") or ""
  if #parts < 2 or clean == os.getenv("HOME") or
      clean == config_dir or clean:sub(1, #config_dir + 1) == config_dir .. "/" or
      config_dir:sub(1, #clean + 1) == clean .. "/" then return end
  local mode = lfs.symlinkattributes(clean, "mode")
  if mode and mode ~= "directory" then return end
  return clean
end

-- Steam may drop a shortcut's per-app Cloud preference when the process
-- exits. Mirror only an explicit Properties choice, not a transient Cloud flag.
function games.steam_preference(path, account, id, enabled)
  local cfg = games.read(path)
  if not cfg then return nil end
  local item = shortcut_state(cfg, account, id)
  if item.enabled ~= true or not item.path or item.path == "" then return nil end
  if type(enabled) == "boolean" and (item.steam_disabled == true) == enabled then
    item.steam_disabled = not enabled or nil
    item.revision = ((uint(item.revision, 0, 0xffffffff) or 0) + 1) % 0x100000000
    if not write(path, cfg) then return nil end
  end
  return item.steam_disabled ~= true
end

function games.set(path, root, req, opts)
  local shortcut = req.shortcut == true
  local id = uint(req.appid, shortcut and 0x80000000 or 1, shortcut and 0xffffffff or 0xffffff)
  if not id or type(req.enabled) ~= "boolean" then return nil, "invalid_game" end
  local cfg, err = games.read(path)
  if not cfg then return nil, err end
  local game
  if shortcut then
    local account = uint(req.account, 1, 0xffffffff)
    if not account then return nil, "invalid_game" end
    local entry = account_shortcuts(root, account)[id]
    local old = shortcut_state(cfg, account, id)
    if not entry and not old.path then return nil, "invalid_game" end
    local save_path = req.path
    if save_path == nil then save_path = old.path end
    if save_path ~= nil and save_path ~= "" then
      save_path = absolute_path(save_path, path)
      if not save_path then return nil, "invalid_path" end
    elseif req.enabled then
      return nil, "invalid_path"
    end
    local key = tostring(account)
    if type(cfg.shortcuts[key]) ~= "table" then cfg.shortcuts[key] = {} end

    local old_configured = (old.enabled == true) or (type(old.path) == "string" and old.path ~= "")
    local old_explicit_id = uint(old.cloud_id, MIN_CLOUD_ID, MAX_CLOUD_ID)
    local old_effective_id = old_explicit_id or id
    local old_key = type(old.cloud_key) == "string" and old.cloud_key or ""
    local old_name = type(old.cloud_name) == "string" and old.cloud_name or nil
    local steam_name = entry and entry.appname

    local next_cloud_id, next_cloud_key, next_cloud_name
    if req.cloud_id ~= nil then
      local cid = uint(req.cloud_id, MIN_CLOUD_ID, MAX_CLOUD_ID)
      if not cid then return nil, "invalid_cloud_id" end
      next_cloud_id = cid
      if req.cloud_key ~= nil and req.cloud_key ~= "" then
        if not games.valid_shortcut_key(req.cloud_key) or
            games.derive_shortcut_cloud_id(req.cloud_key) ~= cid then
          return nil, "invalid_cloud_id"
        end
        next_cloud_key = req.cloud_key
      else
        next_cloud_key = nil
      end
      if req.cloud_name ~= nil then
        local trimmed = trim_ascii(req.cloud_name)
        if not games.valid_shortcut_name(trimmed) then return nil, "invalid_cloud_name" end
        next_cloud_name = trimmed ~= "" and trimmed or nil
      else
        local fallback = trim_ascii(old_name or steam_name or "")
        next_cloud_name = (fallback ~= "" and games.valid_shortcut_name(fallback)) and fallback or nil
      end
    elseif req.cloud_name ~= nil then
      local trimmed = trim_ascii(req.cloud_name)
      if trimmed == "" then trimmed = trim_ascii(steam_name or "") end
      if trimmed == "" or not games.valid_shortcut_name(trimmed) then
        return nil, "invalid_cloud_name"
      end
      local derived_id, derived_key = games.derive_shortcut_cloud_id_from_name(trimmed)
      if not derived_id then return nil, "invalid_cloud_name" end
      next_cloud_id = derived_id
      next_cloud_key = derived_key
      next_cloud_name = trimmed
    elseif old_explicit_id then
      next_cloud_id = old_explicit_id
      next_cloud_key = (old_key ~= "" and games.valid_shortcut_key(old_key) and
        games.derive_shortcut_cloud_id(old_key) == old_explicit_id) and old_key or nil
      next_cloud_name = (old_name and old_name ~= "" and games.valid_shortcut_name(old_name)) and old_name or nil
    elseif old_configured then
      -- Preserve pre-existing legacy shortcut on its local AppID.
      next_cloud_id = nil
      next_cloud_key = nil
      next_cloud_name = nil
    else
      -- First-time configuration of a shortcut: derive portable cloud identity from Steam name.
      local trimmed = trim_ascii(steam_name or "")
      local derived_id, derived_key = games.derive_shortcut_cloud_id_from_name(trimmed)
      if derived_id then
        next_cloud_id = derived_id
        next_cloud_key = derived_key
        next_cloud_name = games.valid_shortcut_name(trimmed) and trimmed or nil
      end
    end

    local next_effective_id = next_cloud_id or id
    if req.enabled == true then
      for other_id_str, other_item in pairs(cfg.shortcuts[key]) do
        if other_id_str ~= tostring(id) and type(other_item) == "table" and other_item.enabled == true then
          local other_eff = uint(other_item.cloud_id, MIN_CLOUD_ID, MAX_CLOUD_ID) or
            uint(other_id_str, 0x80000000, 0xffffffff)
          if other_eff == next_effective_id then
            return nil, "duplicate_cloud_id"
          end
        end
      end
    end

    -- Off then on, path changes, or cloud slot changes must not revive prior grants.
    local revision = uint(old.revision, 0, 0xffffffff) or 0
    if old.enabled ~= req.enabled or old.path ~= (save_path or "") or
        old_effective_id ~= next_effective_id or old_key ~= (next_cloud_key or "") then
      revision = (revision + 1) % 0x100000000
    end
    cfg.shortcuts[key][tostring(id)] = {
      path = save_path or "",
      enabled = req.enabled,
      revision = revision,
      steam_disabled = old.steam_disabled == true or nil,
      cloud_id = next_cloud_id,
      cloud_key = next_cloud_key,
      cloud_name = next_cloud_name,
    }
    game = shortcut_game(cfg, account, id, entry)
  else
    local added = sls_added_apps(root, opts)
    local is_added = added[id] == true
    -- Owned games default off: store explicit true on opt-in, clear on off.
    -- Added (SLSsteam) games store explicit true/false so an explicit opt-in
    -- also survives if the user later owns a native license on Steam.
    if not is_added and not req.enabled then
      cfg.steam[tostring(id)] = nil
    else
      cfg.steam[tostring(id)] = req.enabled
    end
    game = { appid = id, shortcut = false, owned = not is_added, enabled = req.enabled }
  end
  local ok, why = write(path, cfg)
  if not ok then return nil, why end
  return game
end

return games
