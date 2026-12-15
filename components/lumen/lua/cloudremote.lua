-- cloudremote: enumerate OneDrive cloud saves for the Cloud Saves tab.
--
-- Refreshes the OneDrive token and lists app-id folders in the same layout the
-- hook uses: CloudRedirect / <steamAccountId> / <appId>. Read-only; no writes or
-- save-blob downloads. Google Drive listing goes through the CloudRedirect CLI.
local json = require("json")

local cloudremote = {}

-- The hook and flatpak use the same registered OneDrive client.
local PROV = {
  onedrive = {
    client_id = "b15665d9-eda6-4092-8539-0eec376afd59",
    client_secret = "qtyfaBBYA403=unZUP40~_#",
    token_url = "https://login.microsoftonline.com/common/oauth2/v2.0/token",
    scope = "Files.ReadWrite offline_access",
  },
}


-- ── pure helpers ────────────────────────────────────────────────────────────

local function urlencode(s)
  return (tostring(s):gsub("[^%w%-_%.~]", function(c)
    return string.format("%%%02X", c:byte())
  end))
end

function cloudremote.build_refresh_body(provider, refresh_token)
  local p = PROV[provider]
  if not p then return nil end
  local parts = {
    "client_id=" .. urlencode(p.client_id),
    "client_secret=" .. urlencode(p.client_secret),
    "refresh_token=" .. urlencode(refresh_token),
    "grant_type=refresh_token",
    "scope=" .. urlencode(p.scope),
  }
  return table.concat(parts, "&")
end

function cloudremote.parse_access_token(body)
  local ok, t = pcall(json.decode, body or "")
  if not ok or type(t) ~= "table" then return nil end
  local at = t.access_token
  if type(at) == "string" and at ~= "" then return at end
  return nil
end

local function logical_stats(files, honor_persist_state)
  if type(files) ~= "table" then return nil end
  local count, size = 0, 0
  for _, entry in pairs(files) do
    if type(entry) == "table" then
      local persisted = not honor_persist_state or entry.ps == nil or tonumber(entry.ps) == 0
      if persisted then
        count = count + 1
        local bytes = tonumber(entry.size)
        if bytes and bytes >= 0 then size = size + bytes end
      end
    end
  end
  return { files = count, size = size }
end

function cloudremote.parse_state_stats(body)
  local ok, state = pcall(json.decode, body or "")
  if not ok or type(state) ~= "table" then return nil end
  return logical_stats(state.files, true)
end

function cloudremote.parse_shortcut_state_meta(account_id, appid, body)
  local ok, state = pcall(json.decode, body or "")
  if not ok or type(state) ~= "table" then return nil end
  local expected_alias = ".stm-shortcut-cloud/" .. tostring(account_id) .. "/" .. tostring(appid)
  if state.shortcut_alias ~= expected_alias then return nil end
  local stats = logical_stats(state.files, true) or { files = 0, size = 0 }
  local key = type(state.shortcut_key) == "string" and state.shortcut_key or ""
  local name = type(state.shortcut_name) == "string" and state.shortcut_name or ""
  return {
    app_id = appid,
    valid = true,
    legacy = (key == ""),
    shortcut_name = name,
    shortcut_key = key,
    cn = tonumber(state.cn) or 0,
    files = stats.files,
    size = stats.size,
  }
end

function cloudremote.parse_manifest_stats(body)
  local ok, manifest = pcall(json.decode, body or "")
  if not ok or type(manifest) ~= "table" then return nil end
  return logical_stats(manifest, false)
end


-- parse_onedrive_folder_entries(body) -> {{name}...}, next_link(or nil)
function cloudremote.parse_onedrive_folder_entries(body)
  local ok, j = pcall(json.decode, body or "")
  if not ok or type(j) ~= "table" then return {}, nil end
  local entries = {}
  for _, it in ipairs(j.value or {}) do
    if it.folder ~= nil and it.name then entries[#entries + 1] = { name = it.name } end
  end
  return entries, j["@odata.nextLink"]
end

-- parse_onedrive_folders(body) -> {names...}, next_link(or nil)
function cloudremote.parse_onedrive_folders(body)
  local entries, next_link = cloudremote.parse_onedrive_folder_entries(body)
  local names = {}
  for _, entry in ipairs(entries) do names[#names + 1] = entry.name end
  return names, next_link
end

-- ── IO layer ────────────────────────────────────────────────────────────────

local function resolve_http(deps)
  deps = deps or {}
  return deps.http or require("http")
end

-- Refresh the access token for a provider. Returns access_token or nil, err.
local function get_access_token(http, provider, refresh_token)
  local p = PROV[provider]
  if not p then return nil, "unknown provider" end
  if type(refresh_token) ~= "string" or refresh_token == "" then
    return nil, "no refresh token"
  end
  local body = cloudremote.build_refresh_body(provider, refresh_token)
  local r, herr = http.post(p.token_url, body, {
    headers = { ["Content-Type"] = "application/x-www-form-urlencoded" },
    timeout = 30,
  })
  if not r then return nil, "token request failed: " .. tostring(herr) end
  if r.status and r.status >= 400 then
    return nil, "token refresh HTTP " .. tostring(r.status)
  end
  local at = cloudremote.parse_access_token(r.body)
  if not at then return nil, "no access token in response" end
  return at
end

-- Graph's ":/content" can redirect to a pre-authenticated URL.
--
-- The transport refuses to follow a redirect on a request carrying a credential
-- header, because libcurl re-sends those headers to the redirect target and does
-- not strip them on a same-host scheme downgrade. That is the right default and
-- it is exactly wrong for this shape of endpoint, so follow it here by hand: the
-- second request goes to the redirect target WITHOUT the Authorization header,
-- which is what these targets expect anyway.
local function authed_content_get(http, token, url)
  local r = http.get(url, {
    headers = { ["Authorization"] = "Bearer " .. token },
    timeout = 30,
  })
  if not r then return nil end
  local status = tonumber(r.status) or 0
  if status < 300 or status >= 400 then return r end
  local target = r.redirect_url
  if type(target) ~= "string" or target == "" then return r end
  -- No credential header, so the transport is free to follow any further hops.
  return http.get(target, { timeout = 30 })
end


local function onedrive_list_app_folders(http, token, account_id)
  local folders = {}
  local url = "https://graph.microsoft.com/v1.0/me/drive/root:/CloudRedirect/" ..
    tostring(account_id) .. ":/children?$select=name,folder&$top=1000"
  repeat
    local r = http.get(url, { headers = { ["Authorization"] = "Bearer " .. token }, timeout = 30 })
    if not r then break end
    if r.status == 404 then return {} end -- account folder absent => nothing remote
    if r.status ~= 200 then break end
    local entries, nextlink = cloudremote.parse_onedrive_folder_entries(r.body)
    for _, entry in ipairs(entries) do folders[#folders + 1] = entry end
    url = nextlink
  until not url
  return folders
end

local METADATA_PRIORITY = {
  "state.cloudredirect",
  "manifest.cloudredirect",
  "manifest.dat",
}

local function parse_metadata_stats(name, body)
  if name == "state.cloudredirect" then
    return cloudremote.parse_state_stats(body)
  end
  return cloudremote.parse_manifest_stats(body)
end


local function onedrive_get(http, token, url)
  return http.get(url, { headers = { ["Authorization"] = "Bearer " .. token }, timeout = 30 })
end

local function onedrive_read_stats(http, token, account_id, appid)
  local base = "https://graph.microsoft.com/v1.0/me/drive/root:/CloudRedirect/" ..
    tostring(account_id) .. "/" .. tostring(appid)
  local metadata = {}
  local url = base .. ":/children?$select=name,file&$top=100"
  repeat
    local r = onedrive_get(http, token, url)
    if not r or r.status ~= 200 then break end
    local ok, j = pcall(json.decode, r.body or "")
    if not ok or type(j) ~= "table" then break end
    for _, file in ipairs(j.value or {}) do
      if file.file ~= nil and file.name then metadata[file.name] = true end
    end
    url = j["@odata.nextLink"]
  until not url

  for _, name in ipairs(METADATA_PRIORITY) do
    if metadata[name] then
      local r = authed_content_get(http, token, base .. "/" .. name .. ":/content")
      if r and r.status == 200 then
        local stats = parse_metadata_stats(name, r.body)
        if stats then return stats end
      end
    end
  end
  return { files = 0, size = 0 }
end

local function numeric_appids(folders)
  local appids, seen = {}, {}
  for _, folder in ipairs(folders) do
    local id = math.tointeger(tonumber(folder.name))
    -- Skip the account-scope folder (appId 0), where the hook stores account-
    -- wide data (stats.json) rather than a real game's saves.
    if id and id ~= 0 and not seen[id] then
      seen[id] = true
      appids[#appids + 1] = id
    end
  end
  table.sort(appids)
  return appids
end

local function local_appid_set(local_appids)
  local set = {}
  for _, id in ipairs(local_appids or {}) do
    local n = math.tointeger(tonumber(id))
    if n then set[n] = true end
  end
  return set
end

-- list_apps(provider, refresh_token, account_id, local_appids[, deps]) ->
-- {{appid,files,size}...} or nil, err. Remote metadata is fetched only for
-- AppIDs that are not present in local_appids.
function cloudremote.list_apps(provider, refresh_token, account_id, local_appids, deps)
  if provider ~= "onedrive" then return nil, "unsupported provider" end
  local http = resolve_http(deps)
  local token, terr = get_access_token(http, provider, refresh_token)
  if not token then return nil, terr end

  local folders = onedrive_list_app_folders(http, token, account_id)
  local local_set = local_appid_set(local_appids)
  local apps = {}
  for _, appid in ipairs(numeric_appids(folders)) do
    local stats = { files = 0, size = 0 }
    if not local_set[appid] then
      stats = onedrive_read_stats(http, token, account_id, appid)
    end
    apps[#apps + 1] = { appid = appid, files = stats.files, size = stats.size }
  end
  return apps
end

-- list_appids(provider, refresh_token, account_id[, deps]) -> {appid(number)...}
-- or nil, err. `deps.http` is injectable for tests.
function cloudremote.list_appids(provider, refresh_token, account_id, deps)
  if provider ~= "onedrive" then return nil, "unsupported provider" end
  local http = resolve_http(deps)
  local token, terr = get_access_token(http, provider, refresh_token)
  if not token then return nil, terr end

  return numeric_appids(onedrive_list_app_folders(http, token, account_id))
end

-- inspect_shortcuts(provider, refresh_token, account_id, appids[, deps]) ->
-- {{app_id, valid, legacy, shortcut_name, shortcut_key, cn, files, size}...} or nil, err.
function cloudremote.inspect_shortcuts(provider, refresh_token, account_id, appids, deps)
  if provider ~= "onedrive" then return nil, "unsupported provider" end
  local http = resolve_http(deps)
  local token, terr = get_access_token(http, provider, refresh_token)
  if not token then return nil, terr end

  local out = {}
  for _, appid in ipairs(appids or {}) do
    local url = "https://graph.microsoft.com/v1.0/me/drive/root:/CloudRedirect/" ..
      tostring(account_id) .. "/" .. tostring(appid) .. "/state.cloudredirect:/content"
    local r = authed_content_get(http, token, url)
    local meta = (r and r.status == 200) and
      cloudremote.parse_shortcut_state_meta(account_id, appid, r.body) or nil
    if meta then
      out[#out + 1] = meta
    else
      out[#out + 1] = {
        app_id = appid, valid = false, legacy = true,
        shortcut_name = "", shortcut_key = "", cn = 0, files = 0, size = 0,
      }
    end
  end
  return out
end

return cloudremote
