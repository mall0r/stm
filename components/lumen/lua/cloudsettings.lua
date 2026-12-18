-- cloudsettings: backend for the Lumen settings-menu "Cloud Saves" tab.
--
-- Sets up CloudRedirect cloud saves without the flatpak. OAuth and config IO
-- stay in Lua; provider-generic bucket probes, remote listing and migration use
-- CloudRedirect's own small CLI beside the 32-bit hook so S3/R2/folder semantics
-- remain identical to upstream.
--
-- All the exposed RPCs return JSON strings (the callServerMethod convention the
-- polyfill resolves). Pure helpers (pkce/url/body/callback parsing) and the
-- config IO are split from the socket/http work so the module stays
-- host-testable (deps are injectable in authorize/auth_poll).
local json = require("json")
local nonce = require("nonce")
local privatefs = require("privatefs")
local sha256 = require("sha256")
local b64 = require("b64")
local lfs = require("lfs")
local utils = require("utils")
local cloudgames = require("cloudgames")
local cloudbackup = require("cloudbackup")

local cloudsettings = {}

-- OAuth endpoints and flow parameters, with rclone's registered client for OneDrive.
local PROVIDERS = {
  gdrive = {
    scope = "https://www.googleapis.com/auth/drive.file",
    auth_url = "https://accounts.google.com/o/oauth2/v2/auth",
    token_url = "https://oauth2.googleapis.com/token",
    fixed_port = nil,          -- dynamic loopback port
    redirect_path = "/callback",
    access_type = "offline",   -- gdrive-only
    body_scope = false,        -- gdrive omits scope in the token exchange
  },
  onedrive = {
    client_id = "b15665d9-eda6-4092-8539-0eec376afd59",
    client_secret = "qtyfaBBYA403=unZUP40~_#",
    scope = "Files.ReadWrite offline_access",
    auth_url = "https://login.microsoftonline.com/common/oauth2/v2.0/authorize",
    token_url = "https://login.microsoftonline.com/common/oauth2/v2.0/token",
    fixed_port = 53682,        -- rclone's Azure app only registers this port
    redirect_path = "/",
    access_type = nil,
    body_scope = true,         -- onedrive includes scope in the token exchange
  },
}

local CALLBACK_TIMEOUT = 5 * 60 -- 5 minutes, matching OAuthService.cs
local staged_tokens = {}

-- ── pure helpers ────────────────────────────────────────────────────────────

local function base64url(bytes)
  return (b64.encode(bytes):gsub("+", "-"):gsub("/", "_"):gsub("=", ""))
end

-- Percent-encode per RFC 3986 (like C#'s Uri.EscapeDataString): keep the
-- unreserved set, escape everything else.
local function urlencode(s)
  return (tostring(s):gsub("[^%w%-_%.~]", function(c)
    return string.format("%%%02X", c:byte())
  end))
end

-- Decode a query component (%XX escapes; '+' means space).
local function urldecode(s)
  s = tostring(s):gsub("+", " ")
  return (s:gsub("%%(%x%x)", function(h) return string.char(tonumber(h, 16)) end))
end

-- pkce_challenge(verifier) -> base64url(sha256(verifier)), no padding (S256).
function cloudsettings.pkce_challenge(verifier)
  return base64url(sha256.digest(verifier))
end

local function build_auth_url(p, redirect_uri, state, challenge)
  local parts = {
    "client_id=" .. urlencode(p.client_id),
    "redirect_uri=" .. urlencode(redirect_uri),
    "response_type=code",
    "scope=" .. urlencode(p.scope),
  }
  if p.access_type then parts[#parts + 1] = "access_type=" .. p.access_type end
  parts[#parts + 1] = "prompt=consent"
  parts[#parts + 1] = "state=" .. urlencode(state)
  parts[#parts + 1] = "code_challenge=" .. urlencode(challenge)
  parts[#parts + 1] = "code_challenge_method=S256"
  return p.auth_url .. "?" .. table.concat(parts, "&")
end

-- `cfg` can select this install's own OAuth client (see provider_credentials).
function cloudsettings.build_auth_url(provider, redirect_uri, state, challenge, cfg)
  local p, err = cloudsettings.provider_credentials(provider, cfg)
  if not p then return nil, err end
  return build_auth_url(p, redirect_uri, state, challenge)
end

local function token_request_body(p, code, redirect_uri, verifier)
  local parts = {
    "code=" .. urlencode(code),
    "client_id=" .. urlencode(p.client_id),
    "client_secret=" .. urlencode(p.client_secret),
    "redirect_uri=" .. urlencode(redirect_uri),
    "grant_type=authorization_code",
    "code_verifier=" .. urlencode(verifier),
  }
  if p.body_scope then parts[#parts + 1] = "scope=" .. urlencode(p.scope) end
  return table.concat(parts, "&")
end

function cloudsettings.token_request_body(provider, code, redirect_uri, verifier, cfg)
  local p, err = cloudsettings.provider_credentials(provider, cfg)
  if not p then return nil, err end
  return token_request_body(p, code, redirect_uri, verifier)
end

-- parse_callback(request_line) -> code, state, error. Reads the query string
-- from an HTTP request line ("GET /callback?code=..&state=.. HTTP/1.1").
function cloudsettings.parse_callback(request_line)
  local query = tostring(request_line):match("%s/[^%s%?]*%?([^%s]*)%s") or
                tostring(request_line):match("%s/[^%s%?]*%?([^%s]*)")
  if not query then return nil, nil, "no query" end
  local params = {}
  for k, v in query:gmatch("([^&=]+)=([^&]*)") do
    params[urldecode(k)] = urldecode(v)
  end
  if params.code and params.code ~= "" then
    return params.code, params.state
  end
  return nil, params.state, params.error or "no code"
end

-- ── config / token file IO ──────────────────────────────────────────────────

function cloudsettings.default_config_path()
  local xdg = os.getenv("XDG_CONFIG_HOME") or ""
  if xdg:sub(1, 1) == "/" and not lfs.attributes("/.flatpak-info") then
    return xdg .. "/CloudRedirect/config.json"
  end
  local home = os.getenv("HOME") or ""
  if home == "" then return nil end
  return home .. "/.config/CloudRedirect/config.json"
end

local function default_install_dir()
  local home = os.getenv("HOME") or ""
  if home:sub(1, 1) ~= "/" then return nil end
  return home .. "/.local/share/CloudRedirect"
end

function cloudsettings.default_oauth_path()
  local dir = default_install_dir()
  return dir and dir .. "/gdrive-desktop-oauth.json"
end

local function dirname(path)
  return path:match("^(.*)/[^/]*$") or "."
end

local json_drops_null = json.decode('{"value":null}').value == nil

local function decode_json_object(raw, ...)
  local value = json.decode(raw)
  if type(value) ~= "table" then return nil end
  if json_drops_null and select("#", ...) > 0 and
      (raw:find("null", 1, true) or raw:find("\\f", 1, true)) then
    -- The host JSON fallback drops null and doesn't decode \f. For OAuth string
    -- fields only, retain null as an invalid value and decode form feed as \u000c.
    local in_string, skip_to = false, 0
    local marked = raw:gsub('()(\\?.)', function(pos, part)
      if pos < skip_to then return "" end
      if part == '"' then in_string = not in_string end
      if in_string then
        if part == "\\f" then return "\\u000c" end
      elseif part == "n" and raw:sub(pos, pos + 3) == "null" then
        skip_to = pos + 4
        return "false"
      end
    end)
    local decoded = json.decode(marked)
    for i = 1, select("#", ...) do
      local key = select(i, ...)
      value[key] = decoded[key]
    end
  end
  return value
end

local function read_json_file(path, ...)
  local f = path and io.open(path, "rb")
  if not f then return nil end
  local raw = f:read("*a") or ""
  f:close()
  local ok, value = pcall(decode_json_object, raw, ...)
  return ok and value or nil
end

-- read_config(path) -> decoded table. A missing/unreadable/invalid file yields
-- the local-only default the hook treats as "no cloud".
function cloudsettings.read_config(path)
  local cfg = read_json_file(path, "gdrive_client_id", "gdrive_client_secret") or {}
  if cfg.provider == nil then cfg.provider = "local" end
  return cfg
end

local function replace_private_file(path, body)
  local temp = path .. "." .. (nonce.hex(8) or tostring(os.time())) .. ".tmp"
  if not privatefs.write_private(temp, body) then return false, "cannot write private temporary file" end
  local ok_rename, err = os.rename(temp, path)
  if not ok_rename then
    os.remove(temp)
    return false, err or "rename failed"
  end
  return true
end

-- config.json can contain OAuth secrets, so write it as privately as a token.
local function write_config(path, cfg)
  if not path then return false, "no path" end
  os.execute("mkdir -p '" .. dirname(path):gsub("'", "'\\''") .. "' 2>/dev/null")
  return replace_private_file(path, json.encode(cfg))
end

-- Read-modify-write one config key, preserving every other key the hook wrote.
local function set_config_key(path, key, value)
  local cfg = cloudsettings.read_config(path)
  cfg[key] = value
  return write_config(path, cfg)
end

local function read_file_snapshot(path)
  local f = io.open(path, "rb")
  if not f then return { path = path, exists = false } end
  local data = f:read("*a") or ""
  f:close()
  return { path = path, exists = true, data = data }
end

local function restore_file_snapshot(snap)
  if not snap or not snap.path then return end
  if not snap.exists then os.remove(snap.path); return end
  replace_private_file(snap.path, snap.data)
end

local function default_credential_name(provider)
  if provider == "r2" then return "r2_credentials.json" end
  if provider == "s3" then return "s3_credentials.json" end
  return "tokens_" .. tostring(provider) .. ".json"
end

-- Resolve the credential file exactly like CloudRedirect: a per-provider entry
-- wins, then the active provider's legacy token_path, then the provider's
-- convention filename. Relative paths are anchored beside config.json.
--
-- The override used to accept an ABSOLUTE path, so whoever could write
-- config.json chose where a long-lived refresh token was stored. It is now
-- confined to the config directory: absolute paths, traversal and control
-- characters all fall back to the default name.
function cloudsettings.token_path_for(config_path, provider, cfg)
  cfg = cfg or {}
  local dir = dirname(config_path)
  local tp
  if type(cfg.token_paths) == "table" then tp = cfg.token_paths[provider] end
  if (type(tp) ~= "string" or tp == "") and cfg.provider == provider then
    tp = cfg.token_path
  end
  local function has_parent_segment(path)
    for seg in path:gmatch("[^/]+") do
      if seg == ".." then return true end
    end
    return false
  end
  if type(tp) == "string" and tp ~= "" and tp:sub(1, 1) ~= "/"
      and not tp:find("[%z\n\r]") and not has_parent_segment(tp) then
    return dir .. "/" .. tp
  end
  if type(tp) == "string" and tp:sub(1, #dir + 1) == dir .. "/"
      and not tp:find("[%z\n\r]") and not has_parent_segment(tp) then
    return tp
  end
  return dir .. "/" .. default_credential_name(provider)
end
-- Local alias for the call sites below (kept for readability).
local token_path_for = cloudsettings.token_path_for

-- write_token_file(path, payload) -> boolean
-- Creates the token file with mode 0600 from the start. It used to be written
-- with io.open("wb") — 0666 minus the umask, so typically 0644 — and narrowed
-- afterwards by shelling out to chmod, leaving the refresh token readable by
-- every other local user in between. Written to a fresh private temp name and
-- renamed over the destination, so a symlink at the destination is never
-- followed and a re-authentication never leaves a half-written token behind.
function cloudsettings.write_token_file(path, payload)
  if type(path) ~= "string" or path == "" then return false end
  return replace_private_file(path, json.encode(payload or {}))
end

local INVALID_GDRIVE_CLIENT =
  "Google Drive OAuth requires both gdrive_client_id and gdrive_client_secret without ASCII whitespace or NUL"
local INVALID_MANAGED_GDRIVE_CLIENT =
  "Google Drive OAuth file gdrive-desktop-oauth.json is missing or invalid; update or repair with stm install"
local GDRIVE_CLIENT_CHANGED = "Google Drive OAuth client changed; authorize again"
local MAX_MANAGED_OAUTH_BYTES = 4096

local function valid_oauth_field(value)
  return type(value) == "string" and value ~= "" and not value:find("[%z \t\n\v\f\r]")
end

-- The installer writes two unescaped ASCII fields. Permit either member order
-- and JSON whitespace without accepting escapes, duplicate keys or trailing data.
local function decode_managed_oauth(raw)
  local ws = "[ \t\r\n]*"
  local colon, comma = ws .. ":" .. ws, ws .. "," .. ws
  local first, last = "^" .. ws .. "{" .. ws, ws .. "}" .. ws .. "$"
  local id_field = '"client_id"' .. colon .. '"([A-Za-z0-9_%-]+%.apps%.googleusercontent%.com)"'
  local secret_field = '"client_secret"' .. colon .. '"([A-Za-z0-9_%-]+)"'
  local id, secret = raw:match(first .. id_field .. comma .. secret_field .. last)
  if not id then
    secret, id = raw:match(first .. secret_field .. comma .. id_field .. last)
  end
  if id then return { client_id = id, client_secret = secret } end
end

local function read_managed_oauth()
  local path = cloudsettings.default_oauth_path()
  if not path or lfs.attributes(path, "mode") ~= "file" then return nil end
  local f = io.open(path, "rb")
  if not f then return nil end
  local raw = f:read(MAX_MANAGED_OAUTH_BYTES + 1)
  f:close()
  if raw and #raw <= MAX_MANAGED_OAUTH_BYTES then return decode_managed_oauth(raw) end
end

-- The personal Drive pair overrides the installed pair only when both fields
-- are present and valid. Read the installed pair afresh for callback and Apply.
function cloudsettings.provider_credentials(provider, cfg)
  local base = PROVIDERS[provider]
  if not base then return nil end
  cfg = cfg or {}
  local out = {}
  for k, v in pairs(base) do out[k] = v end
  local id = cfg[tostring(provider) .. "_client_id"]
  local secret = cfg[tostring(provider) .. "_client_secret"]
  if provider == "gdrive" then
    if (id == nil or id == "") and (secret == nil or secret == "") then
      local managed = read_managed_oauth()
      if not managed then return nil, INVALID_MANAGED_GDRIVE_CLIENT end
      id, secret = managed.client_id, managed.client_secret
    elseif not valid_oauth_field(id) or not valid_oauth_field(secret) then
      return nil, INVALID_GDRIVE_CLIENT
    end
    out.client_id, out.client_secret = id, secret
  else
    if type(id) == "string" and id ~= "" then out.client_id = id end
    if type(secret) == "string" and secret ~= "" then out.client_secret = secret end
  end
  return out
end

local function same_oauth_client(a, b)
  return a ~= nil and b ~= nil and a.client_id == b.client_id and a.client_secret == b.client_secret
end

local function read_oauth_token(path, provider)
  if provider == "gdrive" then return read_json_file(path, "oauth_client_id") end
  return read_json_file(path)
end

local function has_refresh_token(token)
  return token ~= nil and type(token.refresh_token) == "string" and token.refresh_token ~= ""
end

local function oauth_token_error(provider, token, client, require_binding)
  if not has_refresh_token(token) or (provider == "gdrive" and not client) then
    return "provider not authenticated"
  end
  -- An unbound live token can still reach the hook/CLI for verification on
  -- refresh. It never counts as connected, and staged tokens must be bound.
  if provider == "gdrive" and (require_binding or token.oauth_client_id ~= nil) and
      token.oauth_client_id ~= client.client_id then
    return "Google Drive token does not match the configured OAuth client; authorize again"
  end
end

local function nonempty(value)
  return type(value) == "string" and value:match("%S") ~= nil
end

local function static_credentials_valid(provider, value)
  if type(value) ~= "table" then return false end
  if provider == "r2" then
    return nonempty(value.account_id) and nonempty(value.access_key_id)
      and nonempty(value.secret_access_key) and nonempty(value.bucket)
  end
  if provider == "s3" then
    return nonempty(value.access_key_id) and nonempty(value.secret_access_key)
      and nonempty(value.bucket) and nonempty(value.endpoint)
      and nonempty(value.region)
  end
  return false
end

local function sanitized_credentials(provider, value)
  value = type(value) == "table" and value or {}
  local out = { has_secret = nonempty(value.secret_access_key) }
  local keys = provider == "r2"
    and { "account_id", "access_key_id", "bucket", "key_prefix", "endpoint" }
    or { "access_key_id", "bucket", "endpoint", "region", "key_prefix",
         "sign_payload", "allow_insecure_http", "allow_insecure_tls", "ca_cert_path" }
  for _, key in ipairs(keys) do out[key] = value[key] end
  if provider == "s3" then
    out.sign_payload = value.sign_payload == true
    out.allow_insecure_http = value.allow_insecure_http == true
    out.allow_insecure_tls = value.allow_insecure_tls == true
  end
  return out
end

local function provider_status(config_path, provider, cfg)
  if provider == "local" then return { authenticated = false } end
  if provider == "folder" then
    local path = cfg.sync_folder_path
    return {
      authenticated = nonempty(path) and lfs.attributes(path, "mode") == "directory",
      settings = { sync_folder_path = path or "" },
    }
  end
  local path = token_path_for(config_path, provider, cfg)
  if provider == "gdrive" or provider == "onedrive" then
    local staged = staged_tokens[provider]
    local has_pending = staged ~= nil
    local client
    if provider == "gdrive" then
      client = cloudsettings.provider_credentials(provider, cfg)
      if not client then return { authenticated = false, pending = false } end
      has_pending = staged ~= nil and same_oauth_client(staged.google_client, client) and
        not oauth_token_error(provider, read_oauth_token(staged.path, provider), client, true)
    end
    return {
      authenticated = not oauth_token_error(provider, read_oauth_token(path, provider), client, true),
      pending = has_pending,
    }
  end
  local value = read_json_file(path)
  return {
    authenticated = static_credentials_valid(provider, value),
    settings = sanitized_credentials(provider, value),
  }
end

-- ── RPC-facing operations (return JSON strings) ─────────────────────────────

-- status(config_path) -> {success, provider, authenticated, sync_achievements,
-- sync_playtime}. A legacy Google refresh token stays on disk, but only a
-- binding to the selected client ID counts as connected.
function cloudsettings.status(config_path)
  local cfg = cloudsettings.read_config(config_path)
  local provider = cfg.provider or "local"
  local providers = {}
  for _, name in ipairs({ "local", "folder", "gdrive", "onedrive", "r2", "s3" }) do
    providers[name] = provider_status(config_path, name, cfg)
  end
  local authed = providers[provider] and providers[provider].authenticated == true
  return json.encode({
    success = true,
    provider = provider,
    authenticated = authed,
    sync_achievements = cfg.sync_achievements == true,
    sync_playtime = cfg.sync_playtime == true,
    sync_activity = cfg.stats_sync_enabled ~= false and
      cfg.sync_achievements == true and cfg.sync_playtime == true,
    providers = providers,
  })
end

-- set_provider(config_path, provider) -> {success[,error]}. "local" is the
-- no-cloud state; tokens are kept (sign_out clears them explicitly).
function cloudsettings.set_provider(config_path, provider)
  if provider ~= "gdrive" and provider ~= "onedrive" and provider ~= "local" then
    return json.encode({ success = false, error = "unknown provider" })
  end
  local ok, err = set_config_key(config_path, "provider", provider)
  if not ok then return json.encode({ success = false, error = tostring(err) }) end
  return json.encode({ success = true })
end

-- set_toggle(config_path, key, value) -> {success[,error]}. Only the two user
-- stats switches are writable; schema_fetch and the master stats_sync_enabled
-- keep their hook defaults.
function cloudsettings.set_toggle(config_path, key, value)
  if key ~= "sync_achievements" and key ~= "sync_playtime" then
    return json.encode({ success = false, error = "unknown toggle" })
  end
  local ok, err = set_config_key(config_path, key, value == true)
  if not ok then return json.encode({ success = false, error = tostring(err) }) end
  return json.encode({ success = true })
end

-- sign_out(config_path, provider) -> {success[,error]}. Delete the token file
-- and drop back to local-only.
function cloudsettings.sign_out(config_path, provider)
  if provider == "gdrive" or provider == "onedrive" then
    os.remove(token_path_for(config_path, provider, cloudsettings.read_config(config_path)))
  end
  local ok, err = set_config_key(config_path, "provider", "local")
  if not ok then return json.encode({ success = false, error = tostring(err) }) end
  return json.encode({ success = true, authenticated = false })
end

-- Apply the complete Cloud Saves draft and immediately request a Steam
-- restart. Until this function runs, OAuth and UI edits are only staged. If the
-- restart helper refuses to launch, every changed file is restored.
function cloudsettings.apply_and_restart(config_path, request, deps)
  request = request or {}
  deps = deps or {}
  local provider = request.provider
  local supported = {
    ["local"] = true, folder = true, gdrive = true, onedrive = true,
    r2 = true, s3 = true,
  }
  if not supported[provider] then
    return json.encode({ success = false, error = "unknown provider" })
  end

  local cfg = cloudsettings.read_config(config_path)
  local source_provider = cfg.provider or "local"
  local snapshots = { read_file_snapshot(config_path) }
  local final_token
  local promoted_token
  if provider == "gdrive" or provider == "onedrive" then
    final_token = token_path_for(config_path, provider, cfg)
    local staged = staged_tokens[provider]
    local client
    if provider == "gdrive" then
      local err
      client, err = cloudsettings.provider_credentials(provider, cfg)
      if not client then return json.encode({ success = false, error = err }) end
      if staged and not same_oauth_client(staged.google_client, client) then
        return json.encode({ success = false, error = GDRIVE_CLIENT_CHANGED })
      end
    end
    local token = read_oauth_token(staged and staged.path or final_token, provider)
    local err
    if not staged or provider == "gdrive" then
      err = oauth_token_error(provider, token, client, staged ~= nil)
    elseif not token then
      err = "cannot promote token"
    end
    if err then return json.encode({ success = false, error = err }) end
    if staged then promoted_token = token end
  elseif provider == "r2" or provider == "s3" then
    final_token = token_path_for(config_path, provider, cfg)
  end
  if final_token then
    snapshots[#snapshots + 1] = read_file_snapshot(final_token)
  end

  local sign_out = request.sign_out_provider
  local sign_out_path
  if supported[sign_out] and sign_out ~= "local" and sign_out ~= "folder" then
    sign_out_path = token_path_for(config_path, sign_out, cfg)
    if sign_out_path ~= final_token then
      snapshots[#snapshots + 1] = read_file_snapshot(sign_out_path)
    end
  end

  local function rollback()
    for i = #snapshots, 1, -1 do
      restore_file_snapshot(snapshots[i])
    end
  end

  if promoted_token and not cloudsettings.write_token_file(final_token, promoted_token) then
    return json.encode({ success = false, error = "cannot promote token" })
  end


  if provider == "r2" or provider == "s3" then
    local supplied = type(request.credentials) == "table" and request.credentials or {}
    local previous = read_json_file(final_token) or {}
    local credentials = {}
    for key, value in pairs(supplied) do credentials[key] = value end
    if not nonempty(credentials.secret_access_key) then
      credentials.secret_access_key = previous.secret_access_key
    end
    if not static_credentials_valid(provider, credentials) then
      rollback()
      return json.encode({ success = false, error = "missing provider credentials" })
    end
    if not cloudsettings.write_token_file(final_token, credentials) then
      rollback()
      return json.encode({ success = false, error = "cannot write provider credentials" })
    end
  elseif provider == "folder" then
    local folder = request.sync_folder_path
    if not nonempty(folder) or folder:sub(1, 1) ~= "/" or folder:find("[%z\n\r]") then
      rollback()
      return json.encode({ success = false, error = "invalid sync folder" })
    end
    local quoted = "'" .. folder:gsub("'", "'\\''") .. "'"
    if os.execute("mkdir -p -- " .. quoted .. " 2>/dev/null") ~= true then
      rollback()
      return json.encode({ success = false, error = "cannot create sync folder" })
    end
    cfg.sync_folder_path = folder
  end

  if sign_out_path then os.remove(sign_out_path) end

  cfg.provider = provider
  cfg.stats_sync_enabled = request.sync_activity == true
  cfg.sync_achievements = request.sync_activity == true
  cfg.sync_playtime = request.sync_activity == true
  if final_token then
    if type(cfg.token_paths) ~= "table" then cfg.token_paths = {} end
    cfg.token_paths[provider] = final_token
  end
  if request.migrate == true and source_provider ~= provider and
      source_provider ~= "local" and provider ~= "local" and
      source_provider ~= "folder" then
    if type(cfg.token_paths) ~= "table" then cfg.token_paths = {} end
    cfg.token_paths[source_provider] = token_path_for(config_path, source_provider,
      cloudsettings.read_config(config_path))
  end
  local ok_write, write_err = write_config(config_path, cfg)
  if not ok_write then
    rollback()
    return json.encode({ success = false, error = tostring(write_err) })
  end


  if provider == "r2" or provider == "s3" then
    local probe = deps.probe
    local probe_ok, probe_err
    if type(probe) == "function" then
      local called, a, b = pcall(probe, provider, config_path)
      probe_ok, probe_err = called and a == true, called and b or a
    else
      probe_ok, probe_err = cloudsettings.probe_provider(config_path, provider)
    end
    if not probe_ok then
      rollback()
      return json.encode({ success = false, error = tostring(probe_err or "connection test failed") })
    end
  end


  if request.migrate == true and source_provider ~= provider and
      source_provider ~= "local" and provider ~= "local" then
    local migrate = deps.migrate
    local migrated, migration_result
    if type(migrate) == "function" then
      local called, a, b = pcall(migrate, source_provider, provider, config_path)
      migrated, migration_result = called and a == true, called and b or a
    else
      migrated, migration_result = cloudsettings.migrate_providers(
        config_path, source_provider, provider)
    end
    if not migrated then
      rollback()
      return json.encode({ success = false,
        error = tostring(migration_result or "migration failed") })
    end
  end

  local restart = deps.restart
  local ok_restart, restart_err = false, "restart unavailable"
  if type(restart) == "function" then
    local called, a, b = pcall(restart)
    if called then ok_restart, restart_err = a == true, b
    else restart_err = a end
  end
  if not ok_restart then
    rollback()
    return json.encode({ success = false, error = tostring(restart_err or "restart failed") })
  end

  cloudsettings.discard_pending()
  return json.encode({ success = true, restarting = true })
end

local function shell_quote(value)
  return "'" .. tostring(value):gsub("'", "'\\''") .. "'"
end

function cloudsettings.default_cli_path()
  local dir = default_install_dir()
  return dir and dir .. "/cloud_redirect_cli"
end

local function last_json_object(output)
  local result
  for line in tostring(output or ""):gmatch("[^\n]+") do
    local ok, value = pcall(json.decode, line)
    if ok and type(value) == "table" then result = value end
  end
  return result
end

function cloudsettings.probe_provider(config_path, provider, deps)
  deps = deps or {}
  local cli = deps.cli_path or cloudsettings.default_cli_path()
  if not cli or lfs.attributes(cli, "mode") ~= "file" then
    return false, "CloudRedirect CLI not installed"
  end
  local exec = deps.exec or utils.exec
  local out, command_ok = exec(shell_quote(cli) .. " list-remote-app-ids " ..
    shell_quote(provider) .. " 0 2>/dev/null")
  local result = last_json_object(out)
  if not command_ok or type(result) ~= "table" or result.success ~= true then
    return false, type(result) == "table" and result.error or "connection test failed"
  end
  return true
end

function cloudsettings.migrate_providers(config_path, source, destination, deps)
  deps = deps or {}
  -- `migrate` streams JSON lines rather than one response object. Run it once
  -- directly and inspect the authoritative final `complete` record.
  local cli = deps.cli_path or cloudsettings.default_cli_path()
  if not cli or lfs.attributes(cli, "mode") ~= "file" then
    return false, "CloudRedirect CLI not installed"
  end
  local exec = deps.exec or utils.exec
  local out = exec(shell_quote(cli) .. " migrate " .. shell_quote(source) .. " " ..
    shell_quote(destination) .. " 2>/dev/null")
  local complete, err
  for line in tostring(out or ""):gmatch("[^\n]+") do
    local ok, value = pcall(json.decode, line)
    if ok and type(value) == "table" and value.type == "complete" then complete = value end
    if ok and type(value) == "table" and value.type == "error" and not value.file then
      err = value.message or err
    end
  end
  if not complete or tonumber(complete.failed) ~= 0 then
    return false, err or (complete and "migration completed with errors" or "migration failed")
  end
  return true, complete
end

local function cli_json(command, args, deps)
  deps = deps or {}
  local cli = deps.cli_path or cloudsettings.default_cli_path()
  if not cli or lfs.attributes(cli, "mode") ~= "file" then
    return nil, "CloudRedirect CLI not installed"
  end
  local parts = { shell_quote(cli), command }
  for _, value in ipairs(args or {}) do parts[#parts + 1] = shell_quote(value) end
  local exec = deps.exec or utils.exec
  local out, command_ok = exec(table.concat(parts, " ") .. " 2>/dev/null")
  local result = last_json_object(out)
  if type(result) ~= "table" then
    return nil, command_ok and "invalid CLI response" or "CloudRedirect CLI failed"
  end
  if result.success ~= true then return nil, result.error or "provider operation failed" end
  return result
end

local function folder_appids(root, account)
  local path = tostring(root or "") .. "/" .. tostring(account)
  if lfs.attributes(path, "mode") ~= "directory" then return {} end
  local ids = {}
  local ok = pcall(function()
    for name in lfs.dir(path) do
      local id = math.tointeger(tonumber(name))
      if id and id > 0 and lfs.attributes(path .. "/" .. name, "mode") == "directory" then
        ids[#ids + 1] = id
      end
    end
  end)
  if not ok then return nil, "cannot list sync folder" end
  table.sort(ids)
  return ids
end

function cloudsettings.discard_pending()
  for provider, staged in pairs(staged_tokens) do
    os.remove(staged.path)
    staged_tokens[provider] = nil
  end
  return json.encode({ success = true })
end

-- ── OAuth flow (authorize / auth_poll) ──────────────────────────────────────
-- Frontend-driven, no background thread: authorize() binds a NON-blocking
-- loopback listener and opens the browser, returning immediately; the frontend
-- then polls auth_poll() (~1 Hz), each call doing a non-blocking accept(). All
-- socket work happens inside RPC calls the injector loop drives, so nothing
-- runs between polls. `deps` (socket/http/now/open_url/gen_random) are
-- injectable for host tests; nil uses the real ones.
local pending = nil

local function default_gen_random(n)
  local bytes
  local f = io.open("/dev/urandom", "rb")
  if f then bytes = f:read(n); f:close() end
  if not bytes or #bytes < n then
    -- Fallback: math.random (seeded once). Only hit if /dev/urandom is absent.
    math.randomseed(os.time() + os.clock() * 1e6)
    local t = {}
    for i = 1, n do t[i] = string.char(math.random(0, 255)) end
    bytes = table.concat(t)
  end
  return base64url(bytes):sub(1, n)
end

local function default_open_url(url)
  local u = url:gsub("'", "%%27")
  -- Route through Steam's own external-URL handler instead of a bare xdg-open.
  -- This sidecar is a background process with no focus-activation token, so a
  -- direct xdg-open opens the OAuth tab WITHOUT raising the browser (Wayland's
  -- focus-stealing prevention keeps Steam in front). Steam IS the focused GUI
  -- app, so handing it the URL via steam://openurl_external makes it launch the
  -- default browser with activation, so the tab comes to the foreground — same
  -- as clicking any external link inside Steam. Fall back to a direct open if
  -- the steam:// scheme handler isn't registered.
  os.execute("{ xdg-open 'steam://openurl_external/" .. u .. "' || xdg-open '"
    .. u .. "'; } >/dev/null 2>&1 &")
end

local function resolve_deps(deps)
  deps = deps or {}
  return {
    socket = deps.socket or require("socket"),
    http = deps.http or require("http"),
    now = deps.now or os.time,
    open_url = deps.open_url or default_open_url,
    gen_random = deps.gen_random or default_gen_random,
  }
end

-- authorize(config_path, provider, deps) -> {status="waiting"|... }.
function cloudsettings.authorize(config_path, provider, deps)
  if not PROVIDERS[provider] then
    return json.encode({ status = "error", error = "unknown provider" })
  end

  -- close any stale pending listener before starting fresh
  if pending and pending.listener then pcall(function() pending.listener:close() end) end
  pending = nil

  local p, err = cloudsettings.provider_credentials(provider, cloudsettings.read_config(config_path))
  if not p then return json.encode({ status = "error", error = err }) end
  local d = resolve_deps(deps)
  local ok_srv, srv = pcall(d.socket.tcp)
  if not ok_srv or not srv then
    return json.encode({ status = "error", error = "socket unavailable" })
  end
  local port = p.fixed_port or 0
  local bok, berr = srv:bind("127.0.0.1", port)
  if not bok then
    pcall(function() srv:close() end)
    return json.encode({ status = "error", error = "bind failed: " .. tostring(berr) })
  end
  srv:listen()
  if p.fixed_port == nil then
    local _, boundport = srv:getsockname()
    port = tonumber(boundport) or 0
  end
  srv:settimeout(0)

  local state = d.gen_random(32)
  local verifier = d.gen_random(64)
  local challenge = cloudsettings.pkce_challenge(verifier)
  local redirect_uri = "http://localhost:" .. tostring(port) .. p.redirect_path
  local auth_url = build_auth_url(p, redirect_uri, state, challenge)

  pending = {
    listener = srv, provider = provider, state = state, verifier = verifier,
    redirect_uri = redirect_uri, config_path = config_path,
    google_client = provider == "gdrive" and p or nil,
    deadline = d.now() + CALLBACK_TIMEOUT,
  }
  -- Return the URL for the frontend to open. Opening is NOT done here: a bare
  -- xdg-open from this background sidecar can't raise the browser under Wayland
  -- (no focus-activation token), so the frontend routes the open through Steam's
  -- own handler (SteamClient, via the __lumenOpenExternalUrl relay) which brings
  -- the browser to the foreground. LumenCloudOpenUrl is a backend xdg-open
  -- fallback for when that relay isn't available.
  return json.encode({ status = "waiting", auth_url = auth_url })
end

-- open_url(url): backend fallback opener (used by LumenCloudOpenUrl when the
-- frontend's Steam relay can't run). Best-effort; returns a JSON status.
function cloudsettings.open_url(url, deps)
  local d = resolve_deps(deps)
  if type(url) == "string" and url ~= "" then d.open_url(url) end
  return json.encode({ success = true })
end

local CLOSE_HTML =
  "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n" ..
  "<html><body style=\"font-family:sans-serif;text-align:center;padding:60px;" ..
  "background:#1e1e1e;color:#fff\"><h1>%s</h1>" ..
  "<p>You can close this window and return to Steam.</p></body></html>"

local function finish(status_tbl)
  if pending and pending.listener then pcall(function() pending.listener:close() end) end
  pending = nil
  return json.encode(status_tbl)
end

-- auth_poll(deps) -> {status="waiting"|"done"|"timeout"|"error"|"idle"}.
function cloudsettings.auth_poll(deps)
  if not pending then return json.encode({ status = "idle" }) end
  local d = resolve_deps(deps)

  local client, aerr = pending.listener:accept()
  if not client then
    if d.now() > pending.deadline then return finish({ status = "timeout" }) end
    return json.encode({ status = "waiting" }) -- aerr == "timeout": nothing yet
  end

  local provider = pending.provider
  client:settimeout(2)
  local reqline = client:receive("*l") or ""
  -- The callback is acknowledged before validation/exchange, so it must not
  -- claim that Google sign-in succeeded. Steam shows the actual poll result.
  local title = provider == "gdrive" and "Check sign-in in Steam" or "Signed in"
  pcall(function() client:send(CLOSE_HTML:format(title)) end)
  pcall(function() client:close() end)

  local code, state, cberr = cloudsettings.parse_callback(reqline)
  if pending.state and state ~= pending.state then
    return finish({ status = "error", error = "state mismatch" })
  end
  if not code then
    return finish({ status = "error", error = cberr or "no code" })
  end

  local config_path = pending.config_path
  local p, err = cloudsettings.provider_credentials(provider, cloudsettings.read_config(config_path))
  if not p then return finish({ status = "error", error = err }) end
  if pending.google_client then
    if not same_oauth_client(pending.google_client, p) then
      return finish({ status = "error", error = GDRIVE_CLIENT_CHANGED })
    end
    p = pending.google_client
  end
  local body = token_request_body(p, code, pending.redirect_uri, pending.verifier)
  local resp, herr = d.http.post(p.token_url, body, {
    headers = { ["Content-Type"] = "application/x-www-form-urlencoded" },
    timeout = 30,
  })
  if not resp or (resp.status and resp.status >= 400) then
    return finish({ status = "error",
      error = "token exchange failed: " .. tostring(herr or (resp and resp.status)) })
  end
  local ok_tok, tok = pcall(json.decode, resp.body or "")
  if not ok_tok or type(tok) ~= "table" or not tok.refresh_token or tok.refresh_token == "" or
      (provider == "gdrive" and type(tok.refresh_token) ~= "string") then
    return finish({ status = "error", error = "no refresh token in response" })
  end

  local cfg = cloudsettings.read_config(config_path)
  if pending.google_client then
    local current, current_err = cloudsettings.provider_credentials(provider, cfg)
    if not current then return finish({ status = "error", error = current_err }) end
    if not same_oauth_client(p, current) then
      return finish({ status = "error", error = GDRIVE_CLIENT_CHANGED })
    end
  end
  local expires_in = tonumber(tok.expires_in) or 3600
  local staged_file = token_path_for(config_path, provider, cfg) .. ".lumen-pending"
  if not cloudsettings.write_token_file(staged_file, {
        access_token = tok.access_token or "",
        refresh_token = tok.refresh_token,
        expires_at = d.now() + expires_in,
        oauth_client_id = provider == "gdrive" and p.client_id or nil,
      }) then
    return finish({ status = "error", error = "cannot write token" })
  end

  staged_tokens[provider] = { path = staged_file, google_client = pending.google_client }
  return finish({ status = "done", authenticated = true, pending = true })
end

-- ── local apps list (Cloud Saves games list, phase 1) ──────────────────────
-- The tab shows one card per game that has cloud-save data. Phase 1 sources the
-- LOCAL apps straight from the hook's storage dir; remote apps merge in later.
-- CloudRedirect's own per-app metadata files are not save data, so they're not
-- counted toward the file count / size.
local STORAGE_META = {
  ["cn.cloudredirect"] = true, ["cn.dat"] = true,
  ["root_token.cloudredirect"] = true, ["root_token.dat"] = true,
  ["file_tokens.cloudredirect"] = true, ["file_tokens.dat"] = true,
  ["manifest.cloudredirect"] = true, ["manifest.dat"] = true,
  ["state.cloudredirect"] = true,
  ["deleted.cloudredirect"] = true, ["deleted.dat"] = true,
}

local function is_storage_metadata(path)
  -- CloudRedirect bookkeeping lives at the app-directory root. Do not suppress
  -- a game's own nested file merely because it uses a generic metadata basename.
  if path:find("/", 1, true) then return false end
  return STORAGE_META[path] or path:match("^manifest%.%d+%.cloudredirect$") ~= nil
end

function cloudsettings.default_storage_root()
  local cp = cloudsettings.default_config_path()
  return cp and dirname(cp) .. "/storage"
end

-- The account folder names under storage/ are 32-bit Steam account ids. Steam's
-- config/loginusers.vdf keys users by the 64-bit SteamID; the low 32 bits are
-- the account id. parse_loginusers maps accountid -> PersonaName so the account
-- filter can show a friendly name instead of a raw number. Pure.
local STEAMID64_BASE = 76561197960265728

function cloudsettings.parse_loginusers(text)
  local names = {}
  for sid, block in (tostring(text or "")):gmatch('"(%d+)"%s*(%b{})') do
    local id64 = math.tointeger(tonumber(sid))
    if id64 and id64 > STEAMID64_BASE then
      local persona = block:match('"[Pp]ersona[Nn]ame"%s*"([^"]*)"')
      names[id64 - STEAMID64_BASE] = persona or ""
    end
  end
  return names
end

local function steam_root_guess()
  local h = os.getenv("HOME") or ""
  if h == "" then return nil end
  for _, c in ipairs({ h .. "/.steam/steam", h .. "/.steam/debian-installation",
                       h .. "/.local/share/Steam" }) do
    local f = io.open(c .. "/config/loginusers.vdf", "rb")
    if f then f:close(); return c end
  end
  return nil
end

local function login_account(root, key)
  if not root or not key then return nil end
  local f = io.open(root .. "/config/loginusers.vdf", "rb")
  if not f then return nil end
  local text = f:read(1024 * 1024) or ""; f:close()
  for sid, block in text:gmatch('"(%d+)"%s*(%b{})') do
    local id = math.tointeger(tonumber(sid))
    local name = block:match('"[Aa]ccount[Nn]ame"%s*"([^"]+)"')
    if id and name then
      local account = id - STEAMID64_BASE
      if type(key) == "number" and key == account then return name end
      if type(key) == "string" and name:lower() == key:lower() then return account end
    end
  end
end

local function load_account_names()
  local root = steam_root_guess()
  if not root then return {} end
  local f = io.open(root .. "/config/loginusers.vdf", "rb")
  if not f then return {} end
  local t = f:read("*a"); f:close()
  return cloudsettings.parse_loginusers(t or "")
end

-- lfs only. The shell fallback that used to sit here quoted the path correctly,
-- but a shell-out that can never be reached (lfs is linked into the binary) is
-- still one more place a future path has to stay quoted in.
local function list_dir(dir)
  local names = {}
  if type(dir) ~= "string" or dir == "" then return names end
  local ok_lfs, lfs = pcall(require, "lfs")
  if not ok_lfs then return names end
  pcall(function()
    for e in lfs.dir(dir) do
      if e ~= "." and e ~= ".." then names[#names + 1] = e end
    end
  end)
  return names
end

-- Count save files + total bytes under an app dir, excluding CloudRedirect's
-- metadata files. Walks the tree with lfs rather than spawning `find`: the path
-- comes from the hook's storage root, and quoting it correctly forever is a
-- weaker guarantee than not involving a shell.
local function scan_app_dir(dir, shortcut)
  local files, size = 0, 0
  local ok_lfs, lfs = pcall(require, "lfs")
  if not ok_lfs then return 0, 0 end

  -- symlinkattributes, not attributes: `find` without -L did not follow links,
  -- and following them here would let a symlink pointing at an ancestor recurse
  -- until Lua overflows its stack, turning a stats read into an RPC error. The
  -- depth cap is a second belt for a deep tree.
  local MAX_DEPTH = 32
  local function walk(current, relative, depth)
    if depth > MAX_DEPTH then return end
    for _, entry in ipairs(list_dir(current)) do
      local full = current .. "/" .. entry
      local rel = (relative == "") and entry or (relative .. "/" .. entry)
      local mode = lfs.symlinkattributes(full, "mode")
      if mode == "directory" then
        walk(full, rel, depth + 1)
      elseif mode == "file" then
        -- An old shortcut archive is not a save managed by the current sync.
        if not is_storage_metadata(rel) and not (shortcut and rel == "shortcut-saves.zip") then
          files = files + 1
          size = size + (lfs.symlinkattributes(full, "size") or 0)
        end
      end
    end
  end
  walk(dir, "", 0)
  return files, size
end

-- list_apps(storage_root) -> JSON {success, apps=[{appid, account, files, size,
-- location, local, remote}]}. A missing storage root yields an empty list (no
-- cloud saves cached yet), not an error. Names/cover art are resolved in the
-- frontend via the Steam store API (like the Game Updates tab).
-- list_apps -> JSON {success, accounts=[{id,name,files}], apps=[{appid, account,
-- files, size, location, local, remote}]}. Apps are PER ACCOUNT: a game with a
-- save folder under two Steam accounts yields two entries (the frontend shows an
-- account filter when 2+ accounts exist, so each view is unambiguous). Accounts
-- are sorted by total save files desc (the active account, with real saves,
-- floats to the top and becomes the default filter). Names via loginusers.vdf.
-- list_apps(storage_root[, account_names_override]) — account_names_override is
-- a {accountid=persona} map used instead of reading loginusers.vdf (tests).
function cloudsettings.list_apps(storage_root, account_names_override, games)
  storage_root = storage_root or cloudsettings.default_storage_root()
  games = games or {}
  local apps = {}
  local acct_files, acct_size = {}, {}
  if storage_root then
    for _, acct in ipairs(list_dir(storage_root)) do
      if acct:match("^%d+$") then
        local acctid = math.tointeger(tonumber(acct))
        local acctdir = storage_root .. "/" .. acct
        for _, app in ipairs(list_dir(acctdir)) do
          if app ~= "0" and app:match("^%d+$") then
            local id = math.tointeger(tonumber(app))
            local files, size = scan_app_dir(acctdir .. "/" .. app, id and id >= 0x80000000)
            apps[#apps + 1] = {
              appid = id, account = acctid,
              files = files, size = size,
              location = "local", ["local"] = true, remote = false,
            }
            acct_files[acctid] = (acct_files[acctid] or 0) + files
            acct_size[acctid] = (acct_size[acctid] or 0) + size
          end
        end
      end
    end
  end

  -- Union the accounts that have LOCAL saves with the accounts Steam knows
  -- about (loginusers.vdf). A Steam account with no local folder but cloud
  -- saves would otherwise be invisible (its id is needed to query the cloud);
  -- offering it as a candidate makes its remote-only saves reachable. This adds
  -- no network cost — remote enumeration stays on-demand per selected account.
  local names = account_names_override or load_account_names()
  local acct_set = {}
  for id in pairs(acct_files) do acct_set[id] = true end
  for id in pairs(names) do acct_set[id] = true end
  for _, game in ipairs(games) do
    if game.account then acct_set[game.account] = true end
  end
  local accounts = {}
  for id in pairs(acct_set) do
    accounts[#accounts + 1] = { id = id, name = names[id] or "",
                                files = acct_files[id] or 0, size = acct_size[id] or 0 }
  end
  -- Default filter = the account with the most save DATA (the active account
  -- has real saves; stale/other accounts are near-empty). Sort by size desc,
  -- then file count, then id for a stable order.
  table.sort(accounts, function(a, b)
    if a.size ~= b.size then return a.size > b.size end
    if a.files ~= b.files then return a.files > b.files end
    return a.id < b.id
  end)
  table.sort(apps, function(a, b)
    if a.appid ~= b.appid then return a.appid < b.appid end
    return a.account < b.account
  end)
  return json.encode({ success = true, accounts = json.array(accounts),
                       apps = json.array(apps), games = json.array(games) })
end

local function read_refresh_token(config_path, provider, cfg, client)
  local token = read_oauth_token(token_path_for(config_path, provider, cfg), provider)
  if not oauth_token_error(provider, token, client) then return token.refresh_token end
end

-- remote_apps(config_path, account, local_appids[, deps]) -> JSON. Enumerates
-- OneDrive app-id folders and returns logical statistics for remote-only games.
-- Drive's presence listing is delegated to the CLI in remote_appids().
function cloudsettings.remote_apps(config_path, account, local_appids, deps)
  local cfg = cloudsettings.read_config(config_path)
  local provider = cfg.provider or "local"
  if provider ~= "gdrive" and provider ~= "onedrive" then
    return json.encode({ success = true, appids = json.array({}), apps = json.array({}),
                         provider = provider, reason = "local" })
  end
  local client = provider == "gdrive" and cloudsettings.provider_credentials(provider, cfg) or nil
  local rt = read_refresh_token(config_path, provider, cfg, client)
  if not rt then
    return json.encode({ success = false, reason = "not_authenticated", provider = provider })
  end
  if provider == "gdrive" then
    return json.encode({ success = false, provider = provider,
                         error = "Google Drive remote listing requires the CloudRedirect CLI" })
  end
  local acct = math.tointeger(tonumber(account))
  if not acct then return json.encode({ success = false, error = "bad account" }) end
  local ok, cr = pcall(require, "cloudremote")
  if not ok then return json.encode({ success = false, error = "cloudremote unavailable" }) end
  if type(local_appids) ~= "table" then local_appids = {} end
  local apps, err = cr.list_apps(provider, rt, acct, local_appids, deps)
  if not apps then return json.encode({ success = false, error = tostring(err), provider = provider }) end
  local appids = {}
  for _, app in ipairs(apps) do appids[#appids + 1] = app.appid end
  return json.encode({ success = true, appids = json.array(appids),
                       apps = json.array(apps), provider = provider })
end

-- Presence-only listing for the Cloud Saves RPC.
function cloudsettings.remote_appids(config_path, account, deps)
  local cfg = cloudsettings.read_config(config_path)
  local provider = cfg.provider or "local"
  local acct = math.tointeger(tonumber(account))
  if not acct then return json.encode({ success = false, error = "bad account" }) end
  if provider == "folder" then
    local appids, err = folder_appids(cfg.sync_folder_path, acct)
    if not appids then return json.encode({ success = false, error = err, provider = provider }) end
    return json.encode({ success = true, appids = json.array(appids), provider = provider })
  end
  local use_cache = provider == "gdrive"
  if use_cache then
    local client = cloudsettings.provider_credentials(provider, cfg)
    if not read_refresh_token(config_path, provider, cfg, client) then
      return json.encode({ success = false, reason = "not_authenticated", provider = provider })
    end
  end
  if use_cache or provider == "r2" or provider == "s3" then
    local args = { provider, tostring(acct) }
    if use_cache then args[3] = "--cached" end
    local result, err = cli_json("list-remote-app-ids", args, deps)
    if not result then return json.encode({ success = false, error = err, provider = provider }) end
    -- Older CLIs can ignore --cached and report a misleading empty success.
    if use_cache and type(result.stale) ~= "boolean" then
      return json.encode({ success = false, provider = provider,
                           error = "CloudRedirect CLI upgrade required for cached Google Drive listings" })
    end
    if use_cache and type(result.app_ids) ~= "table" then
      return json.encode({ success = false, error = "invalid CLI response", provider = provider })
    end
    local appids = {}
    for _, raw in ipairs(type(result.app_ids) == "table" and result.app_ids or {}) do
      local id = math.tointeger(tonumber(raw))
      if id and id > 0 then appids[#appids + 1] = id end
    end
    table.sort(appids)
    local response = { success = true, appids = json.array(appids), provider = provider }
    if use_cache then response.stale = result.stale end
    return json.encode(response)
  end
  if provider ~= "onedrive" then
    return json.encode({ success = true, appids = json.array({}),
                         provider = provider, reason = "local" })
  end
  local rt = read_refresh_token(config_path, provider, cfg)
  if not rt then
    return json.encode({ success = false, reason = "not_authenticated", provider = provider })
  end
  local ok, cr = pcall(require, "cloudremote")
  if not ok then return json.encode({ success = false, error = "cloudremote unavailable" }) end
  local appids, err = cr.list_appids(provider, rt, acct, deps)
  if not appids then
    return json.encode({ success = false, error = tostring(err), provider = provider })
  end
  return json.encode({ success = true, appids = json.array(appids), provider = provider })
end

-- Inspect state.cloudredirect metadata (shortcut_name, shortcut_key, cn, files, size)
-- for specific high-bit shortcut IDs so another PC can identify and link legacy or
-- differently named cloud saves without downloading save blobs.
function cloudsettings.shortcut_meta(config_path, account, raw_appids, deps)
  local cfg = cloudsettings.read_config(config_path)
  local provider = cfg.provider or "local"
  local acct = math.tointeger(tonumber(account))
  if not acct or acct < 1 or acct > 0xffffffff then
    return json.encode({ success = false, error = "bad account" })
  end
  local ids, seen = {}, {}
  for _, raw in ipairs(type(raw_appids) == "table" and raw_appids or {}) do
    if #ids >= 64 then break end
    local id = math.tointeger(tonumber(raw))
    if id and id >= 0x80000000 and id <= 0xfffffffe and not seen[id] then
      seen[id] = true
      ids[#ids + 1] = id
    end
  end
  if #ids == 0 or provider == "local" then
    return json.encode({ success = true, shortcuts = json.array({}), provider = provider })
  end
  if provider == "folder" then
    local root = cfg.sync_folder_path
    if not nonempty(root) then
      return json.encode({ success = false, error = "missing sync folder", provider = provider })
    end
    local ok, cr = pcall(require, "cloudremote")
    if not ok then return json.encode({ success = false, error = "cloudremote unavailable" }) end
    local shortcuts = {}
    for _, id in ipairs(ids) do
      local path = root .. "/" .. tostring(acct) .. "/" .. tostring(id) .. "/state.cloudredirect"
      local f = io.open(path, "rb")
      local meta
      if f then
        local body = f:read(2 * 1024 * 1024) or ""
        f:close()
        meta = cr.parse_shortcut_state_meta(acct, id, body)
      end
      shortcuts[#shortcuts + 1] = meta or {
        app_id = id, valid = false, legacy = true,
        shortcut_name = "", shortcut_key = "", cn = 0, files = 0, size = 0,
      }
    end
    return json.encode({ success = true, shortcuts = json.array(shortcuts), provider = provider })
  end
  if provider == "onedrive" then
    local rt = read_refresh_token(config_path, provider, cfg)
    if not rt then
      return json.encode({ success = false, reason = "not_authenticated", provider = provider })
    end
    local ok, cr = pcall(require, "cloudremote")
    if not ok then return json.encode({ success = false, error = "cloudremote unavailable" }) end
    local shortcuts, err = cr.inspect_shortcuts(provider, rt, acct, ids, deps)
    if not shortcuts then
      return json.encode({ success = false, error = tostring(err), provider = provider })
    end
    return json.encode({ success = true, shortcuts = json.array(shortcuts), provider = provider })
  end
  if provider == "gdrive" then
    local client = cloudsettings.provider_credentials(provider, cfg)
    if not read_refresh_token(config_path, provider, cfg, client) then
      return json.encode({ success = false, reason = "not_authenticated", provider = provider })
    end
  end
  if provider == "gdrive" or provider == "r2" or provider == "s3" then
    local args = { provider, tostring(acct) }
    for _, id in ipairs(ids) do args[#args + 1] = tostring(id) end
    local result, err = cli_json("inspect-remote-shortcuts", args, deps)
    if not result then
      return json.encode({ success = false, error = err, provider = provider })
    end
    local shortcuts = type(result.shortcuts) == "table" and result.shortcuts or {}
    return json.encode({ success = true, shortcuts = json.array(shortcuts), provider = provider })
  end
  return json.encode({ success = true, shortcuts = json.array({}), provider = provider })
end

-- ── registration ────────────────────────────────────────────────────────────

-- The frontend calls these with a single {json: JSON.stringify(payload)} arg
-- (the callServerMethod convention every Lumen tab uses). The RPC dispatcher
-- (rpc.lua) sorts the JS keys alphabetically and passes their VALUES
-- POSITIONALLY, so the wrapper receives the json STRING as its first arg and
-- must decode it — NOT an args table.
local function decode_arg(json_str)
  local ok, req = pcall(json.decode, json_str)
  if ok and type(req) == "table" then return req end
  return {}
end

local function uint32(value)
  local n = type(value) == "number" and math.tointeger(value)
  if n and n >= 0 and n <= 0xffffffff then return n end
end

-- The boot-supplied query verifies CloudRedirect's private native endpoint and
-- its reply. Neither the frontend nor the legacy helper can choose the endpoint.
function cloudsettings.cloud_shortcut_status(request, config_path, deps)
  local status = { ready = false }
  local login, appid = request.login, uint32(request.appid)
  if type(login) ~= "string" or login == "" or #login > 128 or not appid or
      appid < 0x80000000 then return status end
  if not config_path or not deps or type(deps.query) ~= "function" then return status end
  local root = steam_root_guess()
  local account = login_account(root, login)
  if not account or account < 1 or account > 0xffffffff then return status end
  local dir = dirname(config_path)
  local ok, ready, minutes, last_played = pcall(deps.query, dir, root, account, appid)
  if not ok or type(ready) ~= "boolean" then return status end

  -- Playtime alone never authorizes a preference, even for a known shortcut.
  if ready then
    local enabled = cloudgames.steam_preference(dir .. "/app-sync.json", account, appid)
    if enabled ~= nil then
      status.ready, status.steam_disabled = true, not enabled
    end
  end
  minutes = uint32(minutes)
  if minutes and minutes > 0 then
    status.minutes, status.last_played = minutes, uint32(last_played) or 0
  end
  if status.ready or status.minutes then
    status.account, status.appid = account, appid
  end
  return status
end

-- register(registry[, config_path[, shortcut_deps]]): install the Cloud Saves
-- RPCs. A nil path uses the real ~/.config/CloudRedirect path.
function cloudsettings.register(registry, config_path, shortcut_deps)
  local cp = config_path or cloudsettings.default_config_path()
  registry.LumenCloudStatus = function() return cloudsettings.status(cp) end
  registry.LumenCloudSetProvider = function(j)
    return cloudsettings.set_provider(cp, decode_arg(j).provider)
  end
  registry.LumenCloudSetToggle = function(j)
    local r = decode_arg(j)
    return cloudsettings.set_toggle(cp, r.key, r.value)
  end
  registry.LumenCloudAuthorize = function(j)
    return cloudsettings.authorize(cp, decode_arg(j).provider)
  end
  registry.LumenCloudAuthPoll = function() return cloudsettings.auth_poll() end
  registry.LumenCloudSignOut = function(j)
    return cloudsettings.sign_out(cp, decode_arg(j).provider)
  end
  registry.LumenCloudApplyAndRestart = function(j)
    local request = decode_arg(j)
    return cloudsettings.apply_and_restart(cp, request, {
      restart = function()
        if type(registry.RestartSteam) ~= "function" then
          return false, "restart unavailable"
        end
        local ok, raw = pcall(registry.RestartSteam)
        if not ok then return false, raw end
        local parsed_ok, result = pcall(json.decode, raw)
        if not parsed_ok or type(result) ~= "table" or result.success ~= true then
          return false, type(result) == "table" and result.error or "restart failed"
        end
        return true
      end,
    })
  end
  registry.LumenCloudDiscardPending = function()
    return cloudsettings.discard_pending()
  end
  registry.LumenCloudOpenUrl = function(j)
    return cloudsettings.open_url(decode_arg(j).url)
  end
  local game_config_path = cp and dirname(cp) .. "/app-sync.json"
  registry.LumenCloudApps = function()
    local cfg, err = cloudgames.read(game_config_path)
    if not cfg then return json.encode({ success = false, error = err }) end
    local games = cloudgames.list(cfg, steam_root_guess())
    return cloudsettings.list_apps(dirname(cp) .. "/storage", nil, games)
  end
  registry.LumenCloudSetGame = function(j)
    local root = steam_root_guess()
    local game, err = cloudgames.set(game_config_path, root, decode_arg(j))
    if not game then return json.encode({ success = false, error = err }) end
    return json.encode({ success = true, game = game })
  end
  registry.LumenCloudShortcutArtwork = function(j)
    local r, root = decode_arg(j), steam_root_guess()
    local art, account, appid = cloudgames.shortcut_artwork(root, r.account, r.appid)
    -- When there's no custom art, the CDP relay can ask the current user's
    -- library for Steam's own extracted icon for this shortcut.
    return json.encode({ art = art, appid = appid, login = login_account(root, account) })
  end
  registry.LumenCloudShortcutStatus = function(j)
    return json.encode(cloudsettings.cloud_shortcut_status(decode_arg(j), cp, shortcut_deps))
  end
  registry.LumenCloudShortcutPreference = function(j)
    local r = decode_arg(j)
    local target = cloudsettings.cloud_shortcut_status(r, cp, shortcut_deps)
    if not target.ready or type(r.enabled) ~= "boolean" then return '{"success":false}' end
    local enabled = cloudgames.steam_preference(game_config_path, target.account, target.appid, r.enabled)
    return json.encode({ success = enabled == r.enabled })
  end
  registry.LumenCloudRemoteApps = function(j)
    local r = decode_arg(j)
    -- The settings list only needs presence, not per-app metadata requests.
    return cloudsettings.remote_appids(cp, r.account)
  end
  registry.LumenCloudShortcutMeta = function(j)
    local r = decode_arg(j)
    return cloudsettings.shortcut_meta(cp, r.account, r.appids)
  end
  registry.LumenCloudImportBegin = function(j)
    return cloudbackup.begin_import(cp, decode_arg(j))
  end
  registry.LumenCloudImportChunk = function(j)
    return cloudbackup.upload_chunk(decode_arg(j))
  end
  registry.LumenCloudImportStart = function(j)
    return cloudbackup.start_import(cp, decode_arg(j))
  end
  registry.LumenCloudImportPoll = function(j)
    return cloudbackup.poll_import(decode_arg(j))
  end
  registry.LumenCloudImportCancel = function(j)
    return cloudbackup.cancel_import(decode_arg(j))
  end
  return registry
end

return cloudsettings
