-- Run: lua5.4 tools/test_cloudremote.lua
-- OneDrive remote save enumeration and OAuth refresh for the Cloud Saves tab.
-- Pure helpers and fake HTTP cover the flows without calling any live API.
package.path = "lua/?.lua;" .. package.path
local cr = require("cloudremote")
local json = require("json")

local function ok(c, m) if not c then error("FAIL: " .. (m or "")) end end
local function eq(g, w, m)
  if g ~= w then error("FAIL: " .. (m or "") .. " (got=" .. tostring(g) ..
    " want=" .. tostring(w) .. ")") end
end
local function has(arr, v)
  for _, x in ipairs(arr) do if tostring(x) == tostring(v) then return true end end
  return false
end

-- ── pure: refresh body ──────────────────────────────────────────────────────
do
  local o = cr.build_refresh_body("onedrive", "RT2")
  ok(o:find("grant_type=refresh_token", 1, true), "onedrive refresh grant")
  ok(o:find("refresh_token=RT2", 1, true), "onedrive refresh uses the stored token")
  ok(o:find("client_id=", 1, true) and o:find("client_secret=", 1, true), "onedrive refresh includes its client pair")
  ok(o:find("scope=Files.ReadWrite%20offline_access", 1, true), "onedrive refresh includes scope")
end

-- ── Google Drive has no Lua refresh or listing path ─────────────────────────
do
  local function unexpected_http() error("Google Drive listing must use the CLI, not Lua HTTP") end
  local deps = { http = { post = unexpected_http, get = unexpected_http } }
  eq(cr.build_refresh_body("gdrive", "FIXTURE-RT"), nil, "no Drive refresh body")
  local apps, app_err = cr.list_apps("gdrive", "FIXTURE-RT", 1, {}, deps)
  eq(apps, nil, "no detailed Drive listing")
  eq(app_err, "unsupported provider", "Drive rejected before a detailed listing can refresh")
  local appids, id_err = cr.list_appids("gdrive", "FIXTURE-RT", 1, deps)
  eq(appids, nil, "no Drive app IDs")
  eq(id_err, "unsupported provider", "Drive rejected before an ID listing can refresh")
end

-- ── pure: parse access token ────────────────────────────────────────────────
do
  eq(cr.parse_access_token('{"access_token":"AT","expires_in":3599}'), "AT", "parse access token")
  eq(cr.parse_access_token("garbage"), nil, "bad token body -> nil")
end

-- ── pure: logical save statistics from canonical state + legacy manifest ────
do
  ok(type(cr.parse_state_stats) == "function", "state stats parser is available")
  local state = cr.parse_state_stats(json.encode({ files = {
    ["save-a.dat"] = { size = 5423 },
    ["save-b.dat"] = { size = 100, ps = 0 },
    ["forgotten.dat"] = { size = 900, ps = 1 },
    ["deleted.dat"] = { size = 800, ps = 2 },
    ["invalid.dat"] = { size = 700, ps = "invalid" },
  } }))
  eq(state.files, 2, "state counts persisted files")
  eq(state.size, 5523, "state sums persisted sizes")
  eq(cr.parse_state_stats("garbage"), nil, "invalid state rejected")

  ok(type(cr.parse_manifest_stats) == "function", "manifest stats parser is available")
  local manifest = cr.parse_manifest_stats(json.encode({
    ["slot1.sav"] = { size = 1200 },
    ["slot2.sav"] = { size = 34 },
  }))
  eq(manifest.files, 2, "manifest counts logical files")
  eq(manifest.size, 1234, "manifest sums logical sizes")
  eq(cr.parse_manifest_stats("garbage"), nil, "invalid manifest rejected")
end


-- ── pure: parse OneDrive children (folder facet) ────────────────────────────
do
  local body = json.encode({ value = {
    { name = "620", folder = { childCount = 2 } },
    { name = "file.sav", file = { mimeType = "x" } },
    { name = "700", folder = { childCount = 0 } },
  }, ["@odata.nextLink"] = "https://graph/next" })
  local folders, nextlink = cr.parse_onedrive_folders(body)
  ok(has(folders, "620") and has(folders, "700"), "onedrive folder names extracted")
  ok(not has(folders, "file.sav"), "files excluded")
  eq(nextlink, "https://graph/next", "next link surfaced")
end

-- ── structured remote apps: fetch stats only for remote-only games ──────────
do
  ok(type(cr.list_apps) == "function", "structured remote app listing is available")
end


do
  local calls = {}
  local fake = {
    post = function()
      return { status = 200, body = '{"access_token":"OD","expires_in":3599}' }
    end,
    get = function(url, opts)
      calls[#calls + 1] = url
      ok(opts and opts.headers and opts.headers["Authorization"] == "Bearer OD",
        "onedrive structured flow uses bearer token")
      if url:find("manifest.cloudredirect:/content", 1, true) then
        return { status = 200, body = json.encode({
          ["slot1.sav"] = { size = 1200 },
          ["slot2.sav"] = { size = 34 },
        }) }
      elseif url:find("367520:/children", 1, true) then
        return { status = 200, body = json.encode({ value = {
          { name = "manifest.cloudredirect", file = { mimeType = "application/json" } },
        } }) }
      elseif url:find("720044628:/children", 1, true) then
        return { status = 200, body = json.encode({ value = {
          { name = "489830", folder = {} },
          { name = "367520", folder = {} },
        } }) }
      end
      return { status = 404, body = "{}" }
    end,
  }
  local apps, err = cr.list_apps("onedrive", "RTod", 720044628, { 489830 }, { http = fake })
  ok(apps, "onedrive structured apps returned (" .. tostring(err) .. ")")
  local by = {}
  for _, app in ipairs(apps) do by[app.appid] = app end
  eq(by[489830].files, 0, "local onedrive app skips remote stats")
  eq(by[367520].files, 2, "remote-only onedrive app counts manifest files")
  eq(by[367520].size, 1234, "remote-only onedrive app sums manifest bytes")
  for _, url in ipairs(calls) do
    ok(not url:find("489830:/children", 1, true), "local onedrive app metadata was not requested")
  end
end


-- ── onedrive end-to-end flow ────────────────────────────────────────────────
do
  local fake = {
    post = function(url, body, opts)
      ok(url:find("login.microsoftonline.com", 1, true), "onedrive refresh endpoint")
      return { status = 200, body = '{"access_token":"OD","expires_in":3599}' }
    end,
    get = function(url, opts)
      ok(url:find("graph.microsoft.com", 1, true), "graph host")
      ok(url:find("CloudRedirect/720044628", 1, true), "children of the account folder")
      return { status = 200, body = json.encode({ value = {
        { name = "489830", folder = {} }, { name = "367520", folder = {} },
        { name = "0", folder = {} }, { name = "489830", folder = {} },
      } }) }
    end,
  }
  local appids = assert(cr.list_appids("onedrive", "RTod", 720044628, { http = fake }))
  eq(#appids, 2, "duplicate app IDs and the account-scope folder are excluded")
  eq(appids[1], 367520, "onedrive returns sorted numeric app IDs")
  eq(appids[2], 489830, "onedrive returns the second remote app ID")
end

-- ── auth failure surfaces an error, not a crash ─────────────────────────────
do
  local fake = { post = function() return { status = 400, body = '{"error":"invalid_grant"}' } end,
                 get = function() error("should not reach API without a token") end }
  local appids, err = cr.list_appids("onedrive", "BAD", 1, { http = fake })
  eq(appids, nil, "no appids on auth failure")
  eq(err, "token refresh HTTP 400", "OneDrive auth failure returns an error")
end

print("test_cloudremote: ALL PASS")
