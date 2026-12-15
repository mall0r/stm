-- Run: LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudgames.lua
package.path = "lua/?.lua;" .. package.path
local lfs = require("lfs")
local cloudgames = require("cloudgames")
local cloudsettings = require("cloudsettings")
local json = require("json")

local root = os.tmpname()
os.remove(root)
assert(lfs.mkdir(root))
local function mkdir(path) assert(lfs.mkdir(root .. "/" .. path)) end
local function put(path, contents)
  local f = assert(io.open(root .. "/" .. path, "wb"))
  assert(f:write(contents)); assert(f:close())
end

local function run()
  for _, dir in ipairs({ "userdata", "userdata/77", "userdata/77/config", "steamapps",
      "config", "config/stplug-in", "sls",
      "userdata/77/config/grid", "second-drive", "second-drive/steamapps", "cr" }) do mkdir(dir) end
  local id = 0xf0000001
  local uid = 77
  local shortcut = "\0shortcuts\0\0" .. "0\0\2appid\0" .. string.pack("<I4", id) ..
    "\1AppName\0Example shortcut\0\1LaunchOptions\0custom --flag\0\0tags\0\8\8\8\8"
  put("userdata/77/config/shortcuts.vdf", shortcut)
  assert(cloudgames.parse_shortcuts(shortcut)[id].appname == "Example shortcut")
  assert(next(cloudgames.parse_shortcuts(shortcut:sub(1, 22))) == nil)
  put("steamapps/appmanifest_440.acf", '"AppState" { "name" "Team Fortress 2" }')
  put("steamapps/appmanifest_900.acf", '"AppState" { "name" "Added Lua Game" }')
  put("steamapps/appmanifest_1493710.acf", '"AppState" { "name" "Proton Experimental" }')
  put("steamapps/appmanifest_228980.acf", '"AppState" { "name" "Steamworks Common Redistributables" }')
  put("steamapps/appmanifest_701.acf", '"AppState" { "name" "Other Tool" }')
  put("steamapps/appmanifest_702.acf", '"AppState" { "name" "App without Library metadata" }')
  put("steamapps/libraryfolders.vdf", '"libraryfolders" { "1" { "path" "' .. root .. '/second-drive" } }')
  put("second-drive/steamapps/appmanifest_42.acf", '"AppState" { "name" "Other disk" }')
  -- 900 is unlocked via stplug-in (non-owned); 440 has a DLC-only script (owned base game);
  -- 901 is listed in luaappids.yaml (non-owned).
  put("config/stplug-in/900.lua", "addappid(900)\naddappid(9001, 1, 'key')\n")
  put("config/stplug-in/440.lua", "-- comment addappid(440)\naddappid(44001)\n")
  put("sls/luaappids.yaml", "AdditionalApps:\n  - 901\n")

  local sidecar = root .. "/cr/app-sync.json"
  local sls_opts = { sls_config_dirs = { root .. "/sls" } }

  local cfg = assert(cloudgames.read(sidecar))
  local by_id = {}
  local listings = cloudgames.filter_listings({ games = cloudgames.list(cfg, root, sls_opts),
    apps = { { appid = 701, files = 1 }, { appid = 703, files = 1 } },
    appids = { 228980, "701", { appid = 701 }, 703, id } }, function(ids)
      for _, candidate in ipairs(ids) do
        assert(candidate ~= 1493710 and candidate ~= 228980 and candidate ~= id,
          "known tools and shortcuts don't need Steam metadata")
      end
      return { ["440"] = true, ["42"] = true, ["900"] = true, ["901"] = true, ["701"] = false }
    end)
  for _, game in ipairs(listings.games) do by_id[game.appid] = game end
  assert(not by_id[1493710] and not by_id[228980] and not by_id[701] and not by_id[702])
  assert(#listings.apps == 1 and listings.apps[1].appid == 703, "preserve an existing unclassified save")
  assert(#listings.appids == 2 and listings.appids[1] == 703 and listings.appids[2] == id)
  local offline = cloudgames.filter_listings({ appids = { 1493710, 228980, 703, id } }, function() end)
  assert(#offline.appids == 2 and offline.appids[1] == 703 and offline.appids[2] == id)
  assert(by_id[440].owned and not by_id[440].enabled and by_id[440].name == "Team Fortress 2",
    "owned Steam game (even with DLC-only lua) defaults off")
  assert(by_id[42].owned and not by_id[42].enabled and by_id[42].name == "Other disk",
    "owned Steam game on second drive defaults off")
  assert(not by_id[900].owned and by_id[900].enabled and by_id[900].name == "Added Lua Game",
    "non-owned stplug-in game defaults on")
  assert(not by_id[901].owned and by_id[901].enabled,
    "non-owned luaappids.yaml game defaults on")
  assert(by_id[id].shortcut and not by_id[id].enabled and by_id[id].account == uid)
  assert(not by_id[id].launch_options, "no custom command is needed for sync")
  local art, account, appid = cloudgames.shortcut_artwork(root, uid, id)
  assert(not art and account == uid and appid == id, "can fall back to Steam's own icon")
  put("userdata/77/config/grid/4026531841.png", "cover")
  put("userdata/77/config/grid/4026531841_icon.png", "icon")
  assert(cloudgames.shortcut_artwork(root, uid, id) == "data:image/png;base64,Y292ZXI=")
  assert(cloudgames.shortcut_artwork(root, 78, id) == nil, "artwork remains account-scoped")

  local args = { appid = id, account = uid, shortcut = true, enabled = true }
  local saved, err = cloudgames.set(sidecar, root, args)
  assert(not saved and err == "invalid_path")
  args.path = root .. "/my saves"
  assert(cloudgames.set(sidecar, root, args, sls_opts).enabled)
  assert(cloudgames.set(sidecar, root, { appid = 440, enabled = true }, sls_opts).enabled,
    "owned Steam game can opt in to CloudRedirect")
  assert(not cloudgames.set(sidecar, root, { appid = 900, enabled = false }, sls_opts).enabled,
    "non-owned Steam game can opt out of CloudRedirect")
  cfg = assert(cloudgames.read(sidecar))
  assert(cfg.steam["440"] == true and cfg.steam["900"] == false and cfg.shortcuts["77"][tostring(id)].enabled)
  local updated_list = {}
  for _, g in ipairs(cloudgames.list(cfg, root, sls_opts)) do updated_list[g.appid] = g end
  assert(updated_list[440].owned and updated_list[440].enabled, "opted-in owned game shows enabled")
  assert(not updated_list[900].owned and not updated_list[900].enabled, "opted-out added game shows disabled")
  assert(not cloudgames.set(sidecar, root, { appid = 440, enabled = false }, sls_opts).enabled)
  assert(assert(cloudgames.read(sidecar)).steam["440"] == nil, "turning owned game back off clears override")
  local revision = cfg.shortcuts["77"][tostring(id)].revision
  args.enabled = false
  assert(not cloudgames.set(sidecar, root, args).enabled)
  args.enabled = true
  assert(cloudgames.set(sidecar, root, args).enabled)
  assert(cloudgames.read(sidecar).shortcuts["77"][tostring(id)].revision == revision + 2)

  for _, dir in ipairs({ "cr/shortcut-state", "cr/shortcut-state/77", "cr/shortcut-state/77/4026531841" }) do mkdir(dir) end
  local state_file = "cr/shortcut-state/77/4026531841/status.json"
  put(state_file, json.encode({ path = args.path, provider = "folder", state = "synced" }))

  for _, dir in ipairs({ ".steam", ".steam/steam", ".steam/steam/config" }) do mkdir(dir) end
  put(".steam/steam/config/loginusers.vdf", '"users" { "76561197960265805" { "AccountName" "player" } '..
    '"76561197960265806" { "AccountName" "other" } }')
  put("cr/config.json", '{"provider":"folder"}')
  local no_sidecar = cloudsettings.register({}, root .. "/cr/config.json").LumenCloudShortcutStatus
  local getenv = os.getenv
  os.getenv = function(key) if key == "HOME" then return root end; return getenv(key) end
  local status_ok, status_error = pcall(function()
    local player = '{"login":"Player","appid":4026531841}'
    local other = '{"login":"other","appid":4026531841}'
    local not_ready = json.decode(no_sidecar(player))
    assert(not_ready.ready == false and not_ready.state == nil, "helper status isn't readiness")
    local answer, reads = true, 0
    local registry = cloudsettings.register({}, root .. "/cr/config.json", {
      query = function(config_dir, steam_root, account, appid)
        reads = reads + 1
        assert(config_dir == root .. "/cr" and steam_root == root .. "/.steam/steam")
        return account == 77 and appid == id and answer
      end,
    })
    local rpc = registry.LumenCloudShortcutStatus
    local ready = json.decode(rpc(player))
    assert(ready.ready == true and ready.account == 77 and ready.appid == id)
    assert(json.decode(rpc(other)).ready == false)
    assert(json.decode(rpc('{"login":"missing","appid":4026531841}')).ready == false)
    assert(json.decode(rpc('{"login":"Player","appid":440}')).ready == false)
    assert(json.decode(rpc('{"login":"Player","appid":36e50}')).ready == false)
    assert(reads == 2, "invalid IDs and unknown logins don't query the socket")
    assert(json.decode(rpc('{"login":"Player","appid":4026531841,"account":78,"url":"https://remote.example"}')).ready)
    local pref = registry.LumenCloudShortcutPreference
    assert(not json.decode(pref('{"login":"other","appid":4026531841,"enabled":false}')).success)
    assert(json.decode(pref('{"login":"Player","appid":4026531841,"enabled":false}')).success)
    assert(json.decode(rpc(player)).steam_disabled == true)
    assert(cloudgames.set(sidecar, root, args).enabled and json.decode(rpc(player)).steam_disabled)
    assert(cloudgames.read(sidecar).shortcuts["77"][tostring(id)].revision == revision + 3)
    assert(json.decode(pref('{"login":"Player","appid":4026531841,"enabled":true}')).success)
    assert(json.decode(rpc(player)).steam_disabled == false)
    for _, bad in ipairs({ false, {}, "true", 1 }) do
      answer = bad
      assert(json.decode(rpc(player)).ready == false)
    end
    local throws = cloudsettings.register({}, root .. "/cr/config.json", {
      query = function() error("missing native binding") end,
    }).LumenCloudShortcutStatus
    assert(json.decode(throws(player)).ready == false)
  end)
  os.getenv = getenv
  assert(status_ok, status_error)

  args.path, args.enabled = nil, false
  local disabled = assert(cloudgames.set(sidecar, root, args))
  assert(not disabled.enabled and disabled.path == root .. "/my saves")
  args.account = 78
  assert(not cloudgames.set(sidecar, root, args))
  args.account, args.path = uid, root .. "/cr/storage"
  assert(not cloudgames.set(sidecar, root, args))

  local rp = {}
  cloudsettings.register(rp, root .. "/cr/config.json")
  local res = json.decode(rp.LumenCloudSetGame('{"appid":440,"enabled":true}'))
  assert(res.success and res.game.enabled)
  assert(assert(cloudgames.read(sidecar)).steam["440"] == true, "RPC opt-in persists explicit true for owned game")
  local res_off = json.decode(rp.LumenCloudSetGame('{"appid":440,"enabled":false}'))
  assert(res_off.success and not res_off.game.enabled)
  assert(assert(cloudgames.read(sidecar)).steam["440"] == nil, "RPC opt-out clears override for owned game")
  put("cr/app-sync.json", "{broken")
  assert(not cloudgames.set(sidecar, root, { appid = 440, enabled = false }))
  assert(not json.decode(rp.LumenCloudApps()).success)
  local f = assert(io.open(sidecar, "rb")); assert(f:read("*a") == "{broken"); f:close()
end

local ok, err = xpcall(run, debug.traceback)
os.execute("rm -rf -- '" .. root:gsub("'", "'\\''") .. "'")
assert(ok, err)
print("test_cloudgames: ALL PASS")
