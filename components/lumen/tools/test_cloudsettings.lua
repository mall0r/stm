-- Run: lua5.4 tools/test_cloudsettings.lua
-- Backend for the Cloud Saves tab. Reads/writes the CloudRedirect file contract
-- (~/.config/CloudRedirect/config.json + tokens_<provider>.json) directly in
-- Lua. Also tests the OAuth2 authorization-code + PKCE flow ported from
-- CloudRedirect's OAuthService.cs. All RPCs return JSON strings (the
-- callServerMethod convention). Socket, HTTP and CLI calls are mocked.
package.path = "lua/?.lua;" .. package.path
local cs = require("cloudsettings")
local json = require("json")
local sha256 = require("sha256")
local b64 = require("b64")
local lfs = require("lfs")

local function ok(c, m) if not c then error("FAIL: " .. (m or "")) end end
local function eq(g, w, m)
  if g ~= w then error("FAIL: " .. (m or "") .. " (got=" .. tostring(g) ..
    " want=" .. tostring(w) .. ")") end
end
local function write_fixture(path, contents)
  local f = assert(io.open(path, "wb")); f:write(contents); f:close()
end
local function read_fixture(path)
  local f = io.open(path, "rb")
  if not f then return nil end
  local raw = f:read("*a"); f:close()
  return raw
end
local function tmpfile(contents)
  local p = os.tmpname()
  write_fixture(p, contents or "")
  return p
end

local managed_id_suffix = ".apps.googleusercontent.com"
local official = { client_id = "FIXTURE-DESKTOP-ID" .. managed_id_suffix, client_secret = "FIXTURE-DESKTOP-SECRET" }
local official_raw = json.encode(official)
local oauth_path = tmpfile(official_raw)
local default_oauth_path = cs.default_oauth_path
cs.default_oauth_path = function() return oauth_path end

-- ── PKCE S256 challenge = base64url(sha256(verifier)), no padding ───────────
do
  local verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk"
  local want = (b64.encode(sha256.digest(verifier))
                 :gsub("+", "-"):gsub("/", "_"):gsub("=", ""))
  eq(cs.pkce_challenge(verifier), want, "pkce challenge")
  ok(not cs.pkce_challenge(verifier):find("="), "no padding in challenge")
  ok(not cs.pkce_challenge(verifier):find("[+/]"), "url-safe alphabet only")
end

-- ── auth URL carries the required OAuth params, url-encoded ─────────────────
do
  local u = cs.build_auth_url("gdrive", "http://localhost:1234/callback", "STATE1", "CHAL1")
  ok(u:find("https://accounts.google.com/o/oauth2/v2/auth", 1, true), "gdrive auth endpoint")
  ok(u:find("response_type=code", 1, true), "response_type")
  ok(u:find("client_id=" .. official.client_id .. "&", 1, true), "managed Google client id")
  ok(u:find("code_challenge=CHAL1", 1, true), "challenge")
  ok(u:find("code_challenge_method=S256", 1, true), "S256")
  ok(u:find("state=STATE1", 1, true), "state")
  ok(u:find("access_type=offline", 1, true), "gdrive offline")
  ok(u:find("prompt=consent", 1, true), "consent")
  -- redirect uri percent-encoded (":" and "/" escaped)
  ok(u:find("redirect_uri=http%%3A%%2F%%2Flocalhost%%3A1234%%2Fcallback", 1, false),
    "redirect uri encoded")

  local o = cs.build_auth_url("onedrive", "http://localhost:53682/", "S2", "C2")
  ok(o:find("login.microsoftonline.com", 1, true), "onedrive endpoint")
  ok(o:find("client_id=b15665d9", 1, true), "onedrive client id")
  ok(not o:find("access_type", 1, true), "onedrive has no access_type")
end

-- ── token exchange request body (form-encoded) ──────────────────────────────
do
  local body = cs.token_request_body("gdrive", "AUTHCODE", "http://localhost:9/callback", "VER")
  ok(body:find("grant_type=authorization_code", 1, true), "grant type")
  ok(body:find("code=AUTHCODE", 1, true), "code")
  ok(body:find("code_verifier=VER", 1, true), "verifier")
  ok(body:find("client_secret=" .. official.client_secret .. "&", 1, true), "uses the managed secret")
  ok(not body:find("scope=", 1, true), "gdrive body omits scope")

  local ob = cs.token_request_body("onedrive", "C", "http://localhost:53682/", "V")
  ok(ob:find("scope=", 1, true), "onedrive body includes scope")
end

-- ── parse the OAuth callback HTTP request line ──────────────────────────────
do
  local code, state = cs.parse_callback("GET /callback?code=abc123&state=xyz HTTP/1.1")
  eq(code, "abc123", "parsed code")
  eq(state, "xyz", "parsed state")
  -- order-independent + percent-decoding
  local c2, s2 = cs.parse_callback("GET /?state=s%20p&code=a%2Bb HTTP/1.1")
  eq(c2, "a+b", "url-decoded code")
  eq(s2, "s p", "url-decoded state")
  -- error param, no code
  local c3, s3, err = cs.parse_callback("GET /callback?error=access_denied&state=x HTTP/1.1")
  eq(c3, nil, "no code on error")
  eq(err, "access_denied", "parsed error")
end

-- ── read_config: missing file yields defaults (provider=local) ──────────────
do
  local cfg = cs.read_config("/nonexistent/nope.json")
  eq(cfg.provider, "local", "default provider local")
end

-- ── status: no token file => not authenticated ─────────────────────────────
do
  local p = tmpfile('{"provider":"gdrive"}')
  local st = json.decode(cs.status(p))
  eq(st.success, true, "status success")
  eq(st.provider, "gdrive", "status provider")
  eq(st.authenticated, false, "not authenticated without token")
  os.remove(p)
end

-- ── a broken installation fails sign-in without touching live tokens ────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp, token_path = dir .. "/config.json", dir .. "/tokens_gdrive.json"
  local config = '{"provider":"gdrive"}'
  local live = json.encode({ refresh_token = "RT", oauth_client_id = official.client_id })
  write_fixture(cfgp, config)
  write_fixture(token_path, live)
  local function test_failed_login()
    local res = json.decode(cs.authorize(cfgp, "gdrive", {
      socket = { tcp = function() error("must not open a socket for invalid credentials") end },
      http = { post = function() error("must not exchange invalid credentials") end },
    }))
    eq(res.status, "error", "unavailable managed credentials fail login")
    eq(res.auth_url, nil, "no fallback OAuth URL")
    ok(res.error:find("stm install", 1, true), "login suggests updating or repairing the install")
    eq(json.decode(cs.status(cfgp)).authenticated, false, "a stored token cannot bypass invalid credentials")
    local applied = json.decode(cs.apply_and_restart(cfgp, { provider = "gdrive" }, {
      restart = function() error("must not restart for invalid credentials") end,
    }))
    eq(applied.success, false, "invalid managed credentials also prevent Apply")
    eq(applied.error, res.error, "Apply reports the same repair action")
    eq(read_fixture(cfgp), config, "invalid managed credentials leave config alone")
    eq(read_fixture(token_path), live, "invalid managed credentials do not remove or rewrite tokens")
  end
  os.remove(oauth_path)
  test_failed_login()
  write_fixture(oauth_path, json.encode({ client_id = official.client_id }))
  test_failed_login()
  write_fixture(oauth_path, official_raw)
  eq(json.decode(cs.status(cfgp)).authenticated, true, "repair restores the existing matching connection")
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── set_provider writes provider, preserves other keys ──────────────────────
do
  local p = tmpfile('{"provider":"local","upload_inflight_mb":24,"notifications_enabled":true}')
  local res = json.decode(cs.set_provider(p, "onedrive"))
  eq(res.success, true, "set_provider success")
  local cfg = cs.read_config(p)
  eq(cfg.provider, "onedrive", "provider written")
  eq(cfg.upload_inflight_mb, 24, "unrelated int key preserved")
  eq(cfg.notifications_enabled, true, "unrelated bool key preserved")
  os.remove(p)
end

-- ── set_provider rejects an unknown provider ────────────────────────────────
do
  local p = tmpfile('{"provider":"local"}')
  local res = json.decode(cs.set_provider(p, "dropbox"))
  eq(res.success, false, "unknown provider rejected")
  eq(cs.read_config(p).provider, "local", "config unchanged")
  os.remove(p)
end

-- ── set_provider creates a default config when the file is absent ───────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  local res = json.decode(cs.set_provider(cfgp, "gdrive"))
  eq(res.success, true, "creates config when missing")
  eq(cs.read_config(cfgp).provider, "gdrive", "provider persisted to new file")
  eq(lfs.attributes(cfgp, "permissions"), "rw-------", "new config.json is 0600")
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── set_toggle only accepts the two stats keys ──────────────────────────────
do
  local p = tmpfile('{"provider":"gdrive"}')
  eq(json.decode(cs.set_toggle(p, "sync_achievements", true)).success, true, "achievements ok")
  eq(json.decode(cs.set_toggle(p, "sync_playtime", true)).success, true, "playtime ok")
  eq(cs.read_config(p).sync_achievements, true, "achievements persisted")
  eq(cs.read_config(p).sync_playtime, true, "playtime persisted")
  -- schema_fetch and arbitrary keys are rejected (never written)
  eq(json.decode(cs.set_toggle(p, "schema_fetch", false)).success, false, "schema_fetch rejected")
  eq(json.decode(cs.set_toggle(p, "stats_sync_enabled", false)).success, false, "master rejected")
  eq(cs.read_config(p).schema_fetch, nil, "schema_fetch not written")
  os.remove(p)
end

-- ── sign_out deletes the token file and resets provider to local ────────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  local f = io.open(cfgp, "wb"); f:write('{"provider":"gdrive"}'); f:close()
  local tp = dir .. "/tokens_gdrive.json"
  local tf = io.open(tp, "wb"); tf:write('{"refresh_token":"RT"}'); tf:close()
  local res = json.decode(cs.sign_out(cfgp, "gdrive"))
  eq(res.success, true, "sign_out success")
  eq(cs.read_config(cfgp).provider, "local", "provider reset to local")
  ok(io.open(tp, "rb") == nil, "token file deleted")
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── authorize/auth_poll state machine with fake socket + http ───────────────
-- Fake a listener whose accept() first times out (waiting), then returns a
-- client delivering the OAuth redirect. Fake http returns a token JSON.
for _, overrides in ipairs({ {}, { gdrive_client_id = "FAKE-ID", gdrive_client_secret = "FAKE-SECRET" } }) do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  write_fixture(cfgp, json.encode(overrides))
  local selected_id = overrides.gdrive_client_id or official.client_id
  local selected_secret = overrides.gdrive_client_secret or official.client_secret

  local sent_response = false
  local captured_state
  local function make_client(reqline)
    return {
      receive = function(_, pat) return reqline end,
      send = function(_, data) sent_response = true; return #data end,
      close = function() end,
      settimeout = function() end,
    }
  end

  local accept_calls = 0
  local fake_listener = {
    settimeout = function() end,
    getsockname = function() return "127.0.0.1", 45999 end,
    bind = function() return 1 end,
    listen = function() return 1 end,
    close = function() end,
    accept = function()
      accept_calls = accept_calls + 1
      if accept_calls == 1 then return nil, "timeout" end
      -- second poll: deliver the redirect with the state we generated
      return make_client("GET /callback?code=THECODE&state=" .. captured_state .. " HTTP/1.1\r\n")
    end,
  }
  local fake_socket = { tcp = function() return fake_listener end }

  local opened
  local fake_http = {
    post = function(url, body, opts)
      ok(url:find("oauth2.googleapis.com/token", 1, true), "posts to token endpoint")
      ok(body:find("code=THECODE", 1, true), "posts the received code")
      ok(body:find("client_id=" .. selected_id .. "&", 1, true), "exchange uses the authorization client")
      ok(body:find("client_secret=" .. selected_secret .. "&", 1, true), "exchange uses the selected secret")
      return { status = 200, body = json.encode({ access_token = "AT", refresh_token = "RT",
        expires_in = 3600, oauth_client_id = "UNTRUSTED-ID", client_secret = "UNTRUSTED-SECRET" }) }
    end,
  }

  local seq = 0
  local deps = {
    socket = fake_socket,
    http = fake_http,
    now = function() return 1000 end,
    open_url = function(u) opened = u end,
    gen_random = function(n) seq = seq + 1; return "RAND" .. seq .. "_" .. n end,
  }

  local a = json.decode(cs.authorize(cfgp, "gdrive", deps))
  eq(a.status, "waiting", "authorize returns waiting")
  ok(a.auth_url and a.auth_url:find("accounts.google.com", 1, true), "authorize returns the auth url")
  ok(a.auth_url:find("client_id=" .. selected_id .. "&", 1, true), "URL uses the selected client")
  ok(not a.auth_url:find("client_secret", 1, true), "authorization URL never carries the secret")
  -- authorize no longer opens the browser itself (the frontend drives a
  -- focus-carrying open via Steam); the URL is returned for it to use.
  eq(opened, nil, "authorize does not open the browser itself")
  -- recover the state we generated for the callback the fake will echo back
  captured_state = a.auth_url:match("state=([^&]+)")
  ok(captured_state ~= nil, "state captured from auth url")

  local p1 = json.decode(cs.auth_poll(deps))
  eq(p1.status, "waiting", "first poll still waiting (accept timeout)")

  local p2 = json.decode(cs.auth_poll(deps))
  eq(p2.status, "done", "second poll completes")
  eq(p2.authenticated, true, "authenticated after exchange")
  ok(sent_response, "browser got the closing response")

  -- OAuth completion is staged: the live hook/config stays untouched until the
  -- user chooses Save and restart.
  ok(io.open(dir .. "/tokens_gdrive.json", "rb") == nil,
    "OAuth does not replace the live token before apply")
  eq(cs.read_config(cfgp).provider, "local", "provider stays local before apply")
  eq(p2.pending, true, "completed OAuth reports a pending credential")
  local staged_path = dir .. "/tokens_gdrive.json.lumen-pending"
  local staged_raw = assert(read_fixture(staged_path))
  eq(json.decode(staged_raw).oauth_client_id, selected_id, "staged token records the selected client")
  ok(not staged_raw:find("secret", 1, true) and not staged_raw:find(selected_secret, 1, true),
    "staged token does not persist any client secret")
  eq(json.decode(cs.status(cfgp)).providers.gdrive.pending, true, "valid staged token is available")

  local restarted = false
  local applied = json.decode(cs.apply_and_restart(cfgp, {
    provider = "gdrive",
    sync_activity = true,
  }, {
    restart = function()
      local live = cs.read_config(cfgp)
      eq(live.provider, "gdrive", "config is committed before restart")
      restarted = true
      return true
    end,
  }))
  eq(applied.success, true, "apply and restart succeeds")
  eq(restarted, true, "restart is requested once")
  eq(lfs.attributes(cfgp, "permissions"), "rw-------", "replaced config.json is 0600")

  local tf = io.open(dir .. "/tokens_gdrive.json", "rb")
  ok(tf ~= nil, "staged token is promoted on apply")
  local tok = json.decode(tf:read("*a")); tf:close()
  eq(tok.refresh_token, "RT", "refresh token stored")
  eq(tok.access_token, "AT", "access token stored")
  eq(tok.expires_at, 1000 + 3600, "expires_at = now + expires_in")
  eq(tok.oauth_client_id, selected_id, "promoted token keeps its binding")
  eq(tok.client_secret, nil, "promoted token does not contain the secret")
  eq(read_fixture(staged_path), nil, "successful apply clears the staged file")
  eq(json.decode(cs.status(cfgp)).authenticated, true, "matching Google token shows as connected")
  local applied_cfg = cs.read_config(cfgp)
  eq(applied_cfg.provider, "gdrive", "provider set on apply")
  eq(applied_cfg.gdrive_client_id, overrides.gdrive_client_id, "apply does not copy the managed ID into config")
  eq(applied_cfg.gdrive_client_secret, overrides.gdrive_client_secret, "apply does not copy the managed secret into config")
  eq(applied_cfg.sync_achievements, true, "unified activity enables achievements")
  eq(applied_cfg.sync_playtime, true, "unified activity enables playtime")
  eq(applied_cfg.stats_sync_enabled, true, "unified activity enables the upstream master gate")
  eq(applied_cfg.token_paths.gdrive, dir .. "/tokens_gdrive.json",
    "apply registers the exact provider token path")

  -- A failed restart rolls every committed file back, including sign-out.
  local config_snapshot = assert(read_fixture(cfgp))
  local rolled = json.decode(cs.apply_and_restart(cfgp, {
    provider = "local",
    sync_activity = false,
    sign_out_provider = "gdrive",
  }, { restart = function() return false, "restart failed" end }))
  eq(rolled.success, false, "restart failure is reported")
  eq(lfs.attributes(cfgp, "permissions"), "rw-------", "restored config.json is 0600")
  ok(read_fixture(cfgp) == config_snapshot, "rollback restores the original config bytes")
  eq(cs.read_config(cfgp).provider, "gdrive", "provider rolls back after restart failure")
  eq(cs.read_config(cfgp).sync_achievements, true, "activity rolls back after restart failure")
  ok(io.open(dir .. "/tokens_gdrive.json", "rb") ~= nil,
    "signed-out token is restored after restart failure")

  os.execute("rm -rf '" .. dir .. "'")
end


-- ── stored Google tokens: distinguish legacy from invalid or foreign bindings ──
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp, token_path = dir .. "/config.json", dir .. "/tokens_gdrive.json"
  local custom = '{"provider":"gdrive","gdrive_client_id":"FAKE-ID","gdrive_client_secret":"FAKE-SECRET"}'
  local function check(expected, connected)
    if connected == nil then connected = expected end
    local cfg_before, token_before = read_fixture(cfgp), read_fixture(token_path)
    local status = json.decode(cs.status(cfgp))
    eq(status.authenticated, connected, "live Google token connection status")
    eq(status.providers.gdrive.authenticated, connected, "provider status agrees with active status")
    local restarted = false
    local applied = json.decode(cs.apply_and_restart(cfgp, { provider = "gdrive" }, {
      restart = function() restarted = true; return true end,
    }))
    eq(applied.success, expected, "apply checks the stored token against the selected client")
    eq(restarted, expected, "only an available token permits restart")
    eq(read_fixture(token_path), token_before, "apply never rewrites a non-staged token")
    if not expected then eq(read_fixture(cfgp), cfg_before, "rejection does not write config") end

    local listed = json.decode(cs.remote_appids(cfgp, 1, {
      cli_path = cfgp, -- The stub won't execute it; the CLI adapter needs an existing file.
      exec = function()
        ok(expected, "unavailable token must not be sent to the CLI")
        return '{"success":true,"stale":false,"app_ids":[]}', true
      end,
    }))
    eq(listed.success, expected, "only available Google tokens reach the presence listing")
    local detailed = json.decode(cs.remote_apps(cfgp, 1, {}, {
      http = { post = function() error("the Lua listing must not refresh a Google token") end },
    }))
    eq(detailed.success, false, "the legacy detailed listing cannot refresh any Google token")
  end

  local legacy = '{"refresh_token":"RT","access_token":"AT","expires_at":9999999999,' ..
    '"note":"\\\"oauth_client_id\\\":null","nested":{"oauth_client_id":null}}'
  local function bind(id)
    write_fixture(token_path, json.encode({ refresh_token = "RT", oauth_client_id = id }))
  end

  write_fixture(cfgp, '{"provider":"gdrive"}')
  write_fixture(token_path, legacy)
  check(true, false) -- Available for the hook to refresh, but not shown as connected.
  bind(official.client_id) -- Simulate the hook recording the binding after verification.
  check(true)
  write_fixture(cfgp, json.encode({ provider = "gdrive", gdrive_client_id = official.client_id,
                                    gdrive_client_secret = "SAME-ID-OTHER-SECRET" }))
  check(true) -- Switching the source or secret does not invalidate an already bound token.
  write_fixture(cfgp, '{"provider":"gdrive"}')
  check(true)

  write_fixture(cfgp, custom)
  write_fixture(token_path, legacy)
  check(true, false)
  bind("FAKE-ID")
  check(true)
  for _, binding in ipairs({ json.encode(official.client_id), '""', '"bad id"', '"id\\u0000suffix"',
                             'false', '42', '[]', '{}', 'null' }) do
    write_fixture(token_path, '{"refresh_token":"RT","oauth_client_id":' .. binding .. '}')
    check(false)
  end

  write_fixture(token_path, '{"refresh_token":"RT","oauth_client_id":"FAKE-ID"}')
  write_fixture(dir .. "/tokens_onedrive.json", '{"refresh_token":"OTHER-RT","oauth_client_id":false}')
  for _, fields in ipairs({ '"gdrive_client_id":null,"gdrive_client_secret":null',
                           '"gdrive_client_id":"FAKE-ID"',
                           '"gdrive_client_id":"FAKE-ID","gdrive_client_secret":"bad\\fsecret"' }) do
    write_fixture(cfgp, '{"provider":"gdrive",' .. fields .. '}')
    check(false)
    eq(json.decode(cs.status(cfgp)).providers.onedrive.authenticated, true,
      "Google's binding rules do not affect OneDrive status")
  end
  eq(json.decode(cs.apply_and_restart(cfgp, { provider = "onedrive" }, {
    restart = function() return true end,
  })).success, true, "malformed Google config does not block applying OneDrive")
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── Google client configuration can change while authorization is in flight ──
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp, token_path = dir .. "/config.json", dir .. "/tokens_gdrive.json"
  local staged_path = token_path .. ".lumen-pending"
  local live = '{"refresh_token":"OLD-RT","oauth_client_id":null}\n'
  write_fixture(token_path, live)
  local function set_client(id, secret)
    write_fixture(cfgp, json.encode({ provider = "gdrive", gdrive_client_id = id, gdrive_client_secret = secret }))
  end
  local function set_managed(id, secret)
    set_client()
    write_fixture(oauth_path, json.encode({ client_id = id .. managed_id_suffix, client_secret = secret }))
  end
  local sockets, posts, browser_reply, on_post = 0, 0, nil, nil
  local listener = {
    bind = function() return 1 end, listen = function() end, settimeout = function() end,
    getsockname = function() return "127.0.0.1", 45999 end, close = function() end,
    accept = function()
      return {
        receive = function() return "GET /callback?code=CODE&state=S32 HTTP/1.1" end,
        send = function(_, reply) browser_reply = reply end,
        settimeout = function() end, close = function() end,
      }
    end,
  }
  local deps = {
    socket = { tcp = function() sockets = sockets + 1; return listener end },
    http = { post = function()
      posts = posts + 1
      if on_post then on_post() end
      return { status = 200, body = '{"refresh_token":"NEW-RT"}' }
    end },
    gen_random = function(n) return "S" .. n end,
    now = function() return 1000 end,
  }
  local function assert_rejected_apply(error_fragment)
    local cfg_before, staged_before = read_fixture(cfgp), read_fixture(staged_path)
    local restarted = false
    local applied = json.decode(cs.apply_and_restart(cfgp, { provider = "gdrive" }, {
      restart = function() restarted = true; return true end,
    }))
    eq(applied.success, false, "stale or tampered staged token cannot be promoted")
    if error_fragment then
      ok(applied.error:find(error_fragment, 1, true), "Apply explains why a staged token was not promoted")
    end
    eq(restarted, false, "a rejected Apply does not request a restart")
    eq(read_fixture(cfgp), cfg_before, "failed Apply leaves config intact")
    eq(read_fixture(token_path), live, "failed Apply leaves the live token intact")
    eq(read_fixture(staged_path), staged_before, "failed Apply leaves the staged token intact")
    eq(json.decode(cs.status(cfgp)).providers.gdrive.pending, false, "invalid staged token is not available")
  end

  set_client("FAKE-ID", nil)
  eq(json.decode(cs.authorize(cfgp, "gdrive", deps)).status, "error", "incomplete pair fails authorization")
  eq(sockets, 0, "invalid Google config does not start a listener")

  local function check_change(phase, change, error_fragment)
    posts, browser_reply, on_post = 0, nil, nil
    eq(json.decode(cs.authorize(cfgp, "gdrive", deps)).status, "waiting", "starts fake Google authorization")
    if phase == "callback" then change() end
    if phase == "exchange" then on_post = change end
    local result = json.decode(cs.auth_poll(deps))
    eq(posts, phase == "callback" and 0 or 1, "only an unchanged client can start a token exchange")
    if phase == "apply" then
      eq(result.status, "done", "unchanged client can stage a token")
      change()
      assert_rejected_apply(error_fragment)
    else
      eq(result.status, "error", "client change prevents callback success")
      ok(result.error:find(error_fragment, 1, true), "callback explains why authorization failed")
      ok(not result.authenticated, "callback error does not report a signed-in account")
      ok(browser_reply and not browser_reply:find("Signed in", 1, true), "browser does not falsely confirm sign-in")
      eq(read_fixture(staged_path), nil, "failed callback never stages the response")
      eq(read_fixture(token_path), live, "failed callback leaves the live token intact")
      eq(json.decode(cs.auth_poll(deps)).status, "idle", "rejected callback closes the flow")
    end
    cs.discard_pending()
  end

  for _, set_pair in ipairs({ set_client, set_managed }) do
    for _, phase in ipairs({ "callback", "exchange", "apply" }) do
      set_pair("FAKE-ID", "FAKE-SECRET")
      check_change(phase, function() set_pair("OTHER-ID", "OTHER-SECRET") end, "client changed")
      set_pair("FAKE-ID", "FAKE-SECRET")
      check_change(phase, function() set_pair("FAKE-ID", "ROTATED-SECRET") end, "client changed")
    end
  end
  set_managed("FAKE-ID", "FAKE-SECRET")
  check_change("callback", function() os.remove(oauth_path) end, "stm install")
  set_managed("FAKE-ID", "FAKE-SECRET")
  check_change("exchange", function() write_fixture(oauth_path, "{}") end, "stm install")
  set_managed("FAKE-ID", "FAKE-SECRET")
  check_change("apply", function() os.remove(oauth_path) end, "stm install")
  write_fixture(oauth_path, official_raw)

  set_client("FAKE-ID", "FAKE-SECRET")
  eq(json.decode(cs.authorize(cfgp, "gdrive", deps)).status, "waiting", "can authorize again")
  eq(json.decode(cs.auth_poll(deps)).status, "done", "can stage with the current client")
  local staged = assert(read_fixture(staged_path))
  for _, raw in ipairs({ '{"refresh_token":"NEW-RT"}',
                         '{"refresh_token":"NEW-RT","oauth_client_id":"OTHER-ID"}' }) do
    write_fixture(staged_path, raw)
    assert_rejected_apply()
  end
  write_fixture(staged_path, staged)
  local failed_restart = json.decode(cs.apply_and_restart(cfgp, { provider = "gdrive" }, {
    restart = function() return false, "fixture restart failure" end,
  }))
  eq(failed_restart.success, false, "failed restart rolls back a valid staged promotion")
  eq(read_fixture(token_path), live, "rollback preserves the previous token including its explicit null binding")
  eq(json.decode(cs.status(cfgp)).authenticated, false, "rollback does not turn an invalid binding into a legacy token")
  cs.discard_pending()
  os.execute("rm -rf '" .. dir .. "'")
end

-- The upstream master gate participates in the unified activity setting.
do
  local p = tmpfile('{"provider":"local","stats_sync_enabled":false,"sync_achievements":true,"sync_playtime":true}')
  local st = json.decode(cs.status(p))
  eq(st.sync_activity, false, "disabled upstream master gate reports activity off")
  os.remove(p)
end

-- ── auth_poll reports timeout past the deadline ─────────────────────────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  local fake_listener = {
    settimeout = function() end,
    getsockname = function() return "127.0.0.1", 46000 end,
    bind = function() return 1 end, listen = function() return 1 end,
    close = function() end,
    accept = function() return nil, "timeout" end,
  }
  local t = 1000
  local deps = {
    socket = { tcp = function() return fake_listener end },
    http = { post = function() error("should not exchange") end },
    now = function() return t end,
    open_url = function() end,
    gen_random = function(n) return "R" .. n end,
  }
  json.decode(cs.authorize(cfgp, "onedrive", deps))
  eq(json.decode(cs.auth_poll(deps)).status, "waiting", "waiting before deadline")
  t = 1000 + 10 * 60 -- 10 minutes later, well past the 5-min timeout
  eq(json.decode(cs.auth_poll(deps)).status, "timeout", "timeout past deadline")
  -- a poll with no pending auth is idle
  eq(json.decode(cs.auth_poll(deps)).status, "idle", "idle when nothing pending")
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── register() + the real RPC dispatch path (Millennium arg convention) ─────
-- The frontend sends a SINGLE {json: JSON.stringify(payload)} arg; the
-- dispatcher (rpc.lua) sorts keys alphabetically and passes their VALUES
-- positionally, so the registered wrapper receives the json STRING and must
-- decode it. This guards the "unknown provider" regression where the wrapper
-- wrongly treated the positional string as an args table.
do
  local rpc = require("rpc")
  local p = tmpfile('{"provider":"local"}')
  local registry = {}
  cs.register(registry, p)

  local ok1, res1 = rpc.dispatch(registry.LumenCloudSetProvider,
    { json = json.encode({ provider = "onedrive" }) })
  ok(ok1, "SetProvider dispatch did not error")
  eq(json.decode(res1).success, true, "SetProvider via dispatch succeeds")
  eq(cs.read_config(p).provider, "onedrive", "provider persisted via dispatch")

  local ok2, res2 = rpc.dispatch(registry.LumenCloudSetToggle,
    { json = json.encode({ key = "sync_playtime", value = true }) })
  ok(ok2, "SetToggle dispatch did not error")
  eq(json.decode(res2).success, true, "SetToggle via dispatch succeeds")
  eq(cs.read_config(p).sync_playtime, true, "toggle persisted via dispatch")

  local _, res3 = rpc.dispatch(registry.LumenCloudStatus, {})
  eq(json.decode(res3).provider, "onedrive", "Status via dispatch reads provider")

  local _, res4 = rpc.dispatch(registry.LumenCloudSignOut,
    { json = json.encode({ provider = "onedrive" }) })
  eq(json.decode(res4).success, true, "SignOut via dispatch succeeds")
  eq(cs.read_config(p).provider, "local", "SignOut reset provider via dispatch")
  os.remove(p)
end

-- ── non-OAuth providers: folder, R2 and generic S3 ─────────────────────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  local f = assert(io.open(cfgp, "wb")); f:write('{"provider":"local","keep":17}'); f:close()

  local probed
  local r2 = json.decode(cs.apply_and_restart(cfgp, {
    provider = "r2",
    sync_activity = true,
    credentials = {
      account_id = "acct",
      access_key_id = "access",
      secret_access_key = "secret",
      bucket = "bucket",
      key_prefix = "cloudredirect/",
    },
  }, {
    probe = function(provider) probed = provider; return true end,
    restart = function() return true end,
  }))
  eq(r2.success, true, "R2 draft applies")
  eq(probed, "r2", "R2 bucket is probed before restart")
  local r2path = dir .. "/r2_credentials.json"
  local rf = assert(io.open(r2path, "rb")); local r2cred = json.decode(rf:read("*a")); rf:close()
  eq(r2cred.account_id, "acct", "R2 account stored")
  eq(r2cred.secret_access_key, "secret", "R2 secret stored")
  local r2cfg = cs.read_config(cfgp)
  eq(r2cfg.provider, "r2", "R2 becomes active")
  eq(r2cfg.token_paths.r2, r2path, "R2 credential path registered")
  eq(r2cfg.keep, 17, "unrelated config survives R2 apply")
  local r2status = json.decode(cs.status(cfgp))
  eq(r2status.authenticated, true, "valid R2 credentials are recognized")
  eq(r2status.providers.r2.settings.account_id, "acct", "R2 non-secret fields are exposed")
  eq(r2status.providers.r2.settings.has_secret, true, "R2 reports a stored secret")
  eq(r2status.providers.r2.settings.secret_access_key, nil, "R2 secret is never exposed")

  local before = assert(io.open(cfgp, "rb")):read("*a")
  local s3fail = json.decode(cs.apply_and_restart(cfgp, {
    provider = "s3",
    sync_activity = false,
    credentials = {
      access_key_id = "s3-access",
      secret_access_key = "s3-secret",
      bucket = "saves",
      endpoint = "minio.example.test:9000",
      region = "us-east-1",
    },
  }, {
    probe = function(provider) eq(provider, "s3", "S3 probe provider"); return false, "unreachable" end,
    restart = function() error("must not restart after a failed probe") end,
  }))
  eq(s3fail.success, false, "failed S3 connection prevents apply")
  eq(assert(io.open(cfgp, "rb")):read("*a"), before, "failed S3 probe rolls config back")
  ok(io.open(dir .. "/s3_credentials.json", "rb") == nil,
    "failed S3 probe removes the new credential file")

  local s3ok = json.decode(cs.apply_and_restart(cfgp, {
    provider = "s3",
    sync_activity = false,
    credentials = {
      access_key_id = "s3-access", secret_access_key = "s3-secret",
      bucket = "saves", endpoint = "minio.example.test:9000", region = "us-east-1",
      key_prefix = "cloudredirect/", sign_payload = true,
      allow_insecure_http = true, allow_insecure_tls = true,
      ca_cert_path = "/etc/ssl/private-minio-ca.pem",
    },
  }, {
    probe = function(provider) eq(provider, "s3", "S3 success probe provider"); return true end,
    restart = function() return true end,
  }))
  eq(s3ok.success, true, "S3-compatible draft applies")
  local sf = assert(io.open(dir .. "/s3_credentials.json", "rb"))
  local s3cred = json.decode(sf:read("*a")); sf:close()
  eq(s3cred.endpoint, "minio.example.test:9000", "S3 endpoint is stored")
  eq(s3cred.sign_payload, true, "S3 payload signing option is stored")
  eq(s3cred.allow_insecure_http, true, "S3 HTTP transport option is stored")
  eq(s3cred.allow_insecure_tls, true, "S3 TLS transport option is stored")
  eq(s3cred.ca_cert_path, "/etc/ssl/private-minio-ca.pem", "S3 CA path is stored")
  local s3status = json.decode(cs.status(cfgp)).providers.s3.settings
  eq(s3status.has_secret, true, "S3 status reports its stored secret without exposing it")
  eq(s3status.secret_access_key, nil, "S3 status never exposes the secret")
  eq(s3status.sign_payload, true, "S3 status returns advanced signing state")

  local folder = dir .. "/network-saves"
  local folder_result = json.decode(cs.apply_and_restart(cfgp, {
    provider = "folder",
    sync_activity = false,
    sync_folder_path = folder,
  }, { restart = function() return true end }))
  eq(folder_result.success, true, "custom folder applies")
  local folder_cfg = cs.read_config(cfgp)
  eq(folder_cfg.provider, "folder", "custom folder becomes active")
  eq(folder_cfg.sync_folder_path, folder, "custom folder path is persisted")
  eq(json.decode(cs.status(cfgp)).authenticated, true, "custom folder is ready")

  -- Provider switches can copy the old provider before committing the restart.
  local migrated
  local switched = json.decode(cs.apply_and_restart(cfgp, {
    provider = "r2",
    sync_activity = false,
    credentials = {
      account_id = "acct2", access_key_id = "access2",
      secret_access_key = "secret2", bucket = "bucket2",
    },
    migrate = true,
  }, {
    probe = function() return true end,
    migrate = function(source, destination)
      migrated = source .. ":" .. destination
      return true, { migrated = 4, skipped = 2, failed = 0 }
    end,
    restart = function() return true end,
  }))
  eq(switched.success, true, "provider switch with migration applies")
  eq(migrated, "folder:r2", "migration runs from the applied provider to the draft provider")

  local stable = assert(io.open(cfgp, "rb")):read("*a")
  local migration_failed = json.decode(cs.apply_and_restart(cfgp, {
    provider = "s3",
    sync_activity = false,
    credentials = {
      access_key_id = "sa", secret_access_key = "ss", bucket = "sb",
      endpoint = "s3.example", region = "us-east-1",
    },
    migrate = true,
  }, {
    probe = function() return true end,
    migrate = function() return false, "one file failed" end,
    restart = function() error("must not restart after migration failure") end,
  }))
  eq(migration_failed.success, false, "migration failure prevents provider switch")
  eq(assert(io.open(cfgp, "rb")):read("*a"), stable,
    "migration failure restores the applied configuration")

  os.execute("rm -rf '" .. dir .. "'")
end

-- ── remote apps: provider/auth gating + Drive CLI cache ──────────────────────
do
  ok(type(cs.remote_apps) == "function", "structured remote apps API is available")

  -- local provider => no remote enumeration, empty appids (quietly).
  local p = tmpfile('{"provider":"local"}')
  local r = json.decode(cs.remote_apps(p, 1, {}))
  eq(r.success, true, "local provider remote ok")
  eq(#r.appids, 0, "local provider has no remote appids")
  eq(#r.apps, 0, "local provider has no structured remote apps")
  os.remove(p)

  -- gdrive but no token file => not_authenticated.
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cfgp = dir .. "/config.json"
  local f = io.open(cfgp, "wb"); f:write('{"provider":"gdrive"}'); f:close()
  local na = json.decode(cs.remote_apps(cfgp, 1052518393, {}))
  eq(na.success, false, "gdrive without token fails")
  eq(na.reason, "not_authenticated", "reason is not_authenticated")

  write_fixture(dir .. "/tokens_gdrive.json", json.encode({
    refresh_token = "RT", oauth_client_id = official.client_id,
  }))
  -- A bound managed Drive token must not reach the OneDrive Lua backend.
  local cr = require("cloudremote")
  local old_list_apps, old_list_appids = cr.list_apps, cr.list_appids
  local function unexpected_listing() error("Drive listing must not use the OneDrive Lua backend") end
  cr.list_apps, cr.list_appids = unexpected_listing, unexpected_listing
  local detailed = json.decode(cs.remote_apps(cfgp, 1052518393, { 250900 }))
  eq(detailed.success, false, "Drive cannot use the detailed Lua listing")
  ok(detailed.error:find("CloudRedirect CLI", 1, true), "Drive listing requires the CLI")

  -- The UI-facing presence RPC uses the installed CLI rather than Lua HTTP.
  local cli = dir .. "/cloud_redirect_cli"
  assert(io.open(cli, "wb")):close()
  local utils = require("utils")
  local old_exec, old_cli_path = utils.exec, cs.default_cli_path
  cs.default_cli_path = function() return cli end
  local registry = cs.register({}, cfgp)
  local rpc = require("rpc")
  local function dispatch_listing(output, command_ok)
    utils.exec = function(command)
      eq(command, "'" .. cli .. "' list-remote-app-ids 'gdrive' '1052518393' '--cached' 2>/dev/null",
        "registered RPC uses the default CLI path, account and cache flag")
      return output, command_ok
    end
    local dispatched, raw = rpc.dispatch(registry.LumenCloudRemoteApps, {
      json = json.encode({ account = 1052518393, local_appids = { 250900 } }),
    })
    ok(dispatched, "presence-only remote RPC dispatch succeeds: " .. tostring(raw))
    return json.decode(raw), raw
  end

  local fresh = dispatch_listing(
    '{"success":true,"app_ids":["311690","0","invalid","-1","3.5","250900"],"stale":false}\n[INFO] Shutdown complete', true)
  eq(fresh.success, true, "fresh Drive listing succeeds")
  eq(fresh.stale, false, "fresh Drive listing preserves stale=false")
  eq(#fresh.appids, 2, "Drive listing excludes zero and invalid IDs")
  eq(fresh.appids[1], 250900, "Drive listing sorts and normalizes IDs")
  eq(fresh.appids[2], 311690, "Drive listing returns remote-only IDs")
  eq(fresh.apps, nil, "presence RPC omits expensive remote metadata")

  local stale = dispatch_listing('{"success":true,"app_ids":["311690"],"stale":true}', true)
  eq(stale.success, true, "cached Drive listing succeeds")
  eq(stale.stale, true, "cached Drive listing reports stale=true")
  eq(stale.appids[1], 311690, "cached app IDs are still returned")
  local empty, empty_raw = dispatch_listing('{"success":true,"app_ids":[],"stale":true}', true)
  eq(empty.stale, true, "an empty cached Drive listing is still stale")
  ok(empty_raw:find('"appids":[]', 1, true), "empty cached app IDs stay a JSON array")

  local failed = dispatch_listing('{"success":false,"error":"HTTP 429"}', false)
  eq(failed.success, false, "Drive failure without cached data is not an empty success")
  eq(failed.error, "HTTP 429", "Drive listing exposes the CLI error")
  eq(failed.appids, nil, "Drive failure does not report an app list")

  for _, output in ipairs({
    '{"success":true,"app_ids":[]}',
    '{"success":true,"app_ids":[],"stale":"false"}',
  }) do
    local legacy = dispatch_listing(output, true)
    eq(legacy.success, false, "Drive success without a boolean stale field is rejected")
    ok(legacy.error:find("upgrade required", 1, true), "legacy CLI response prompts an upgrade")
  end
  local invalid = dispatch_listing('{"success":true,"stale":false}', true)
  eq(invalid.success, false, "a missing Drive app list is not treated as empty")

  utils.exec, cs.default_cli_path = old_exec, old_cli_path
  cr.list_apps, cr.list_appids = old_list_apps, old_list_appids
  os.execute("rm -rf '" .. dir .. "'")
end

-- ── remote listing for R2/S3 and custom-folder providers ────────────────────
do
  local dir = os.tmpname(); os.remove(dir); assert(os.execute("mkdir -p '" .. dir .. "'"))
  local cli = dir .. "/cloud_redirect_cli"
  local cf = assert(io.open(cli, "wb")); cf:write("stub"); cf:close()
  local cfgp = dir .. "/config.json"
  local cred = dir .. "/r2_credentials.json"
  local cr = assert(io.open(cred, "wb"))
  cr:write('{"account_id":"a","access_key_id":"k","secret_access_key":"s","bucket":"b"}')
  cr:close()
  local cfg = assert(io.open(cfgp, "wb"))
  cfg:write(json.encode({ provider = "r2", token_paths = { r2 = cred } }))
  cfg:close()

  local command
  local r2 = json.decode(cs.remote_appids(cfgp, 77, {
    cli_path = cli,
    exec = function(cmd)
      command = cmd
      return '{"success":true,"app_ids":["250900","311690"]}\n[INFO] Shutdown complete', true
    end,
  }))
  eq(r2.success, true, "R2 remote listing succeeds through the official CLI")
  eq(r2.appids[1], 250900, "R2 app ids are normalized to numbers")
  ok(command:find("list%-remote%-app%-ids") ~= nil and command:find("r2", 1, true) ~= nil,
    "R2 listing invokes the provider-aware CLI command")
  ok(not command:find("--cached", 1, true), "R2 does not use cached listing mode")
  eq(r2.stale, nil, "R2 does not add a stale field")

  local failed = json.decode(cs.remote_appids(cfgp, 77, {
    cli_path = cli,
    exec = function() return '{"success":false,"error":"offline"}', false end,
  }))
  eq(failed.success, false, "R2 listing failure remains an error")
  eq(failed.error, "offline", "R2 listing exposes the provider error")

  local probe_ok = cs.probe_provider(cfgp, "r2", {
    cli_path = cli,
    exec = function()
      return '[INFO] starting\n{"success":true,"app_ids":[]}\n[INFO] Shutdown complete', true
    end,
  })
  eq(probe_ok, true, "provider probe ignores log lines after the JSON response")

  local folder = dir .. "/folder"
  assert(os.execute("mkdir -p '" .. folder .. "/77/42' '" .. folder .. "/77/99'"))
  local ff = assert(io.open(cfgp, "wb"))
  ff:write(json.encode({ provider = "folder", sync_folder_path = folder }))
  ff:close()
  local listed = json.decode(cs.remote_appids(cfgp, 77))
  eq(listed.success, true, "custom folder listing succeeds")
  eq(listed.appids[1], 42, "custom folder first app found")
  eq(listed.appids[2], 99, "custom folder second app found")

  os.execute("rm -rf '" .. dir .. "'")
end

cs.default_oauth_path = default_oauth_path
os.remove(oauth_path)
print("test_cloudsettings: ALL PASS")
