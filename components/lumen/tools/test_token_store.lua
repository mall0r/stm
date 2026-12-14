-- Run: LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_token_store.lua
--
-- The cloud OAuth refresh token was written with io.open(path, "wb") — mode
-- 0666 minus the umask, so typically 0644 — and narrowed to 0600 only afterwards
-- by shelling out to chmod. Between those two steps the refresh token was
-- readable by every other local user. And token_path_for honoured an ABSOLUTE
-- cfg.token_path from config.json, so whoever could write that file also chose
-- where the token landed.
package.path = "lua/?.lua;" .. package.path
local lfs = require("lfs")
local json = require("json")
local cloudsettings = require("cloudsettings")

local checks = 0
local function ok(c, m)
  checks = checks + 1
  if not c then error("FAIL: " .. (m or "")) end
end

local base = (os.getenv("TMPDIR") or "/tmp") .. "/lumen-tokenstore-"
             .. tostring(os.time()) .. "-" .. tostring(math.random(1e6))
lfs.mkdir(base)
local config_path = base .. "/config"

-- ── token_path_for containment ──────────────────────────────────────────────
do
  local p = cloudsettings.token_path_for(config_path, "gdrive", {})
  ok(p == base .. "/tokens_gdrive.json",
    "default token path sits beside the config: " .. tostring(p))
end

do
  -- A relative override stays inside the config directory.
  local p = cloudsettings.token_path_for(config_path, "gdrive",
    { provider = "gdrive", token_path = "mytokens.json" })
  ok(p == base .. "/mytokens.json", "a relative override is honoured")
end

do
  -- Per-provider paths take precedence, matching CloudRedirect's resolver.
  local p = cloudsettings.token_path_for(config_path, "gdrive", {
    token_path = "legacy.json",
    token_paths = { gdrive = "providers/google.json" },
  })
  ok(p == base .. "/providers/google.json",
    "token_paths[provider] wins over the legacy token_path")
end

do
  local p = cloudsettings.token_path_for(config_path, "gdrive", {
    token_paths = { gdrive = base .. "/providers/google.json" },
  })
  ok(p == base .. "/providers/google.json",
    "an absolute registered path inside the config directory is honoured")
  local escaped = cloudsettings.token_path_for(config_path, "gdrive", {
    token_paths = { gdrive = base .. "/../escape.json" },
  })
  ok(escaped == base .. "/tokens_gdrive.json",
    "an absolute registered path cannot traverse out of the config directory")
end

do
  ok(cloudsettings.token_path_for(config_path, "r2", {}) ==
      base .. "/r2_credentials.json", "R2 uses the upstream credential filename")
  ok(cloudsettings.token_path_for(config_path, "s3", {}) ==
      base .. "/s3_credentials.json", "S3 uses the upstream credential filename")
end

do
  -- An absolute override is refused: it let config.json choose any path on the
  -- filesystem for a file holding a long-lived credential.
  local p = cloudsettings.token_path_for(config_path, "gdrive",
    { provider = "gdrive", token_path = "/tmp/anywhere.json" })
  ok(p == base .. "/tokens_gdrive.json", "an absolute override is ignored")
end

do
  -- ...and neither can a relative one climb out with "..".
  for _, bad in ipairs({ "../escape.json", "a/../../escape.json",
                         "./../escape.json", "sub/../../escape.json" }) do
    local p = cloudsettings.token_path_for(config_path, "gdrive",
      { provider = "gdrive", token_path = bad })
    ok(p == base .. "/tokens_gdrive.json",
      "a traversing override is ignored: " .. bad)
  end
end

do
  -- A path with a separator but no traversal is allowed (a subdirectory is fine).
  local p = cloudsettings.token_path_for(config_path, "gdrive",
    { provider = "gdrive", token_path = "sub/tokens.json" })
  ok(p == base .. "/sub/tokens.json", "a subdirectory override is honoured")
end

do
  for _, bad in ipairs({ "tok\0ens.json", "tok\nens.json", "" }) do
    local p = cloudsettings.token_path_for(config_path, "gdrive",
      { provider = "gdrive", token_path = bad })
    ok(p == base .. "/tokens_gdrive.json",
      "a malformed override is ignored")
  end
end

-- ── the token file is created private ───────────────────────────────────────
do
  local path = base .. "/tokens_gdrive.json"
  ok(cloudsettings.write_token_file(path, { refresh_token = "SECRET" }) == true,
    "writes the token file")
  ok(lfs.attributes(path, "permissions") == "rw-------",
    "token file is 0600 from creation, got "
      .. tostring(lfs.attributes(path, "permissions")))
  local f = assert(io.open(path, "rb"))
  local body = f:read("*a")
  f:close()
  ok(body:find("SECRET", 1, true) ~= nil, "the token round-trips")
end

do
  -- Re-authenticating replaces an existing token file rather than failing.
  local path = base .. "/tokens_gdrive.json"
  ok(cloudsettings.write_token_file(path, { refresh_token = "SECOND" }) == true,
    "an existing token file is replaced")
  ok(lfs.attributes(path, "permissions") == "rw-------",
    "the replacement is also 0600")
  local f = assert(io.open(path, "rb"))
  local body = f:read("*a")
  f:close()
  ok(body:find("SECOND", 1, true) ~= nil, "the new token is stored")
  ok(body:find("SECRET", 1, true) == nil, "the old token is gone")
end

do
  -- A symlink in place of the token file must not be followed: the write would
  -- otherwise land on its target.
  local victim = base .. "/victim"
  local vf = assert(io.open(victim, "wb")); vf:write("original"); vf:close()
  local link = base .. "/tokens_link.json"
  os.execute("ln -sfn " .. victim .. " " .. link)
  cloudsettings.write_token_file(link, { refresh_token = "PAYLOAD" })
  local f = assert(io.open(victim, "rb"))
  local body = f:read("*a")
  f:close()
  ok(body == "original", "a symlinked token path leaves its target untouched")
end

do
  ok(cloudsettings.write_token_file(base .. "/missing/deep/t.json",
    { refresh_token = "x" }) == false, "an unwritable path reports failure")
end

-- ── managed Google OAuth file and personal overrides ────────────────────────
do
  local getenv = os.getenv
  os.getenv = function(key)
    if key == "HOME" then return base end
    if key == "XDG_DATA_HOME" then return base .. "/other-data" end
    return getenv(key)
  end
  local dir = base .. "/.local/share/CloudRedirect"
  assert(lfs.mkdir(base .. "/.local"))
  assert(lfs.mkdir(base .. "/.local/share"))
  assert(lfs.mkdir(dir))
  local path = dir .. "/gdrive-desktop-oauth.json"
  ok(cloudsettings.default_oauth_path() == path, "the managed file is next to the installed CLI")
  ok(cloudsettings.default_cli_path() == dir .. "/cloud_redirect_cli", "the CLI path is unchanged")
  local function write_managed(raw)
    local f = assert(io.open(path, "wb")); f:write(raw); f:close()
  end
  local function rejects_managed()
    local selected, err = cloudsettings.provider_credentials("gdrive", {})
    ok(selected == nil and type(err) == "string" and err:find("stm install", 1, true),
      "an unavailable or invalid managed pair has no fallback and suggests repair")
  end

  rejects_managed() -- Absent, even though the installation directory exists.
  local cfg = { gdrive_client_id = "OWN-ID", gdrive_client_secret = "OWN&SECRET" }
  local p = cloudsettings.provider_credentials("gdrive", cfg)
  ok(p and p.client_id == cfg.gdrive_client_id and p.client_secret == cfg.gdrive_client_secret,
    "a complete personal pair works without a managed file")
  assert(lfs.mkdir(path))
  rejects_managed() -- A directory is not an OAuth file.
  assert(lfs.rmdir(path))

  local id, secret = "Fixture-Desktop_ID1.apps.googleusercontent.com", "Fixture_Secret-2"
  local pair_format = '{"client_id":"%s","client_secret":"%s"}'
  local managed = pair_format:format(id, secret)
  local max_size = managed .. string.rep(" ", 4096 - #managed)
  write_managed(max_size)
  for _, empty in ipairs({ {}, { gdrive_client_id = "" }, { gdrive_client_secret = "" },
                           { gdrive_client_id = "", gdrive_client_secret = "" } }) do
    local selected = cloudsettings.provider_credentials("gdrive", empty)
    ok(selected and selected.client_id == id and selected.client_secret == secret,
      "absent or empty values select the managed pair, including at the 4096-byte limit")
  end
  p = cloudsettings.provider_credentials("gdrive", cfg)
  ok(p and p.client_id == cfg.gdrive_client_id and p.client_secret == cfg.gdrive_client_secret,
    "the managed file's stricter value syntax does not apply to personal pairs")

  write_managed(('\r\n{\n\t"client_secret" : "%s",\n "client_id" : "%s"\n}\n'):format(secret, id))
  local reversed = cloudsettings.provider_credentials("gdrive", {})
  ok(reversed and reversed.client_id == id and reversed.client_secret == secret,
    "the managed pair accepts either field order and JSON whitespace")

  local partial = managed:sub(1, -2)
  for _, raw in ipairs({
    "", "{}", "[]", "null", max_size .. " ", "x" .. managed, managed .. "{}", managed .. "\v", partial,
    json.encode({ client_id = id }), json.encode({ client_secret = secret }),
    partial .. ',"extra":null}', partial .. ',"client_id":"' .. id .. '"}', partial .. ",}",
    json.encode({ client_id = true, client_secret = secret }),
    managed:gsub("client_id", [[client\u005fid]], 1),
    pair_format:format([[Fixture\u002dID.apps.googleusercontent.com]], secret),
    pair_format:format(id, [[Fixture\u005fSecret]]),
    pair_format:format("Fixture-ID", secret),
    pair_format:format(".apps.googleusercontent.com", secret),
    pair_format:format("Fixture-ID-apps-googleusercontent-com", secret),
    pair_format:format(id .. ".invalid", secret),
    pair_format:format("Fixture+ID.apps.googleusercontent.com", secret),
    pair_format:format(id, "secret+1"), pair_format:format(id, "secret.1"),
    pair_format:format(id, "sécret"), pair_format:format(id, "bad\1secret"),
  }) do
    write_managed(raw)
    rejects_managed()
  end
  for _, bad in ipairs({ "", false, 42, {}, "id suffix", "id\tsuffix", "id\nsuffix",
                         "id\rsuffix", "id\vsuffix", "id\fsuffix", "id\0suffix" }) do
    write_managed(json.encode({ client_id = bad, client_secret = secret }))
    rejects_managed()
    write_managed(json.encode({ client_id = id, client_secret = bad }))
    rejects_managed()
  end
  write_managed(managed)
  ok(cloudsettings.provider_credentials("nope", {}) == nil,
    "an unknown provider has no credentials")
  local function rejects(cfg)
    local selected, err = cloudsettings.provider_credentials("gdrive", cfg)
    ok(selected == nil and type(err) == "string" and err:find("gdrive_client_id", 1, true),
      "reject a malformed personal pair without falling back to the managed file")
  end
  rejects({ gdrive_client_id = "OWN-ID" })
  rejects({ gdrive_client_secret = "OWN-SECRET" })
  rejects({ gdrive_client_id = false, gdrive_client_secret = false })
  for _, bad in ipairs({ "", false, 42, {}, "id suffix", "id\tsuffix", "id\nsuffix",
                         "id\rsuffix", "id\vsuffix", "id\fsuffix", "id\0suffix" }) do
    rejects({ gdrive_client_id = bad, gdrive_client_secret = "OWN-SECRET" })
    rejects({ gdrive_client_id = "OWN-ID", gdrive_client_secret = bad })
  end

  local incomplete = { gdrive_client_id = "OWN-ID" }
  ok(cloudsettings.build_auth_url("gdrive", "http://localhost", "state", "challenge", incomplete) == nil,
    "incomplete Google configuration cannot build an authorization URL")
  ok(cloudsettings.token_request_body("gdrive", "code", "http://localhost", "verifier", incomplete) == nil,
    "incomplete Google configuration cannot build an exchange body")

  local onedrive = cloudsettings.provider_credentials("onedrive", {})
  local overridden = cloudsettings.provider_credentials("onedrive", {
    gdrive_client_id = false, onedrive_client_id = "OTHER-ID",
  })
  ok(overridden.client_id == "OTHER-ID" and overridden.client_secret == onedrive.client_secret,
    "OneDrive retains independent overrides")
  os.getenv = getenv
end

os.execute("rm -rf " .. base)
print("test_token_store: ALL PASS (" .. checks .. " checks)")
