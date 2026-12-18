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
    local minutes, last_played
    local registry = cloudsettings.register({}, root .. "/cr/config.json", {
      query = function(config_dir, steam_root, account, appid)
        reads = reads + 1
        assert(config_dir == root .. "/cr" and steam_root == root .. "/.steam/steam")
        if account ~= uid or (appid ~= id and appid ~= id + 1) then return false end
        return answer, minutes, last_played
      end,
    })
    local rpc = registry.LumenCloudShortcutStatus
    local ready = json.decode(rpc(player))
    assert(ready.ready == true and ready.account == 77 and ready.appid == id)
    assert(ready.minutes == nil and ready.last_played == nil and ready.steam_disabled == false)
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
    local forged = json.encode({ login = "Player", appid = id, account = 78, enabled = false,
      ready = true, minutes = 999, last_played = 123 })
    for _, bad in ipairs({ false, {}, "true", 1 }) do
      answer = bad
      local unavailable = json.decode(rpc(forged))
      assert(unavailable.ready == false and unavailable.account == nil and unavailable.appid == nil)
      assert(unavailable.minutes == nil and unavailable.last_played == nil and unavailable.steam_disabled == nil)
    end
    answer = true
    local unconfigured = json.encode({ login = "Player", appid = id + 1, enabled = false })
    local missing = json.decode(rpc(unconfigured))
    assert(missing.ready == false and missing.account == nil and missing.appid == nil)
    last_played = 1700000000
    for _, bad in ipairs({ 0, -1, 0x100000000, 1.5, "12", true, {} }) do
      minutes = bad
      local no_time = json.decode(rpc(forged))
      assert(no_time.ready and no_time.minutes == nil and no_time.last_played == nil,
        "only positive native uint32 minutes may expose playtime")
    end
    minutes = 1234
    local timed = json.decode(rpc(forged))
    assert(timed.ready and timed.steam_disabled == false and timed.account == uid and timed.appid == id)
    assert(timed.minutes == minutes and timed.last_played == last_played)
    local function playtime_only(payload, appid)
      local result = json.decode(rpc(payload))
      assert(result.ready == false and result.steam_disabled == nil)
      assert(result.account == uid and result.appid == appid)
      assert(result.minutes == minutes and result.last_played == last_played)
      assert(not json.decode(pref(payload)).success, "playtime never grants preference access")
    end
    answer = false
    playtime_only(forged, id)
    assert(cloudgames.steam_preference(sidecar, uid, id) == true)
    answer, minutes, last_played = true, 0xffffffff, 0
    playtime_only(unconfigured, id + 1)
    assert(cloudgames.read(sidecar).shortcuts["77"][tostring(id + 1)] == nil)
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

  -- Cross-language parity with CloudRedirect ShortcutIdentity::NormalizeKey / DeriveCloudId
  assert(cloudgames.normalize_shortcut_key("Hollow Knight") == "hollow knight")
  assert(cloudgames.normalize_shortcut_key("The Witcher 3: Wild Hunt") == "the witcher 3 wild hunt")
  assert(cloudgames.normalize_shortcut_key("The Witcher 3 - Wild Hunt") == "the witcher 3 wild hunt")
  assert(cloudgames.normalize_shortcut_key("Baldur's Gate 3") == "baldurs gate 3")
  assert(cloudgames.normalize_shortcut_key("Baldur\xE2\x80\x99s Gate 3") == "baldurs gate 3")
  assert(cloudgames.normalize_shortcut_key("Hades\xE2\x84\xA2") == "hades")
  assert(cloudgames.normalize_shortcut_key("DOOM\xC2\xAE Eternal\xC2\xA9") == "doom eternal")
  assert(cloudgames.normalize_shortcut_key("POK\xC3\x89MON") == "pok\xC3\xA9mon")
  assert(cloudgames.normalize_shortcut_key("A\xC3\x87\xC3\x83O") == "a\xC3\xA7\xC3\xA3o")
  assert(cloudgames.normalize_shortcut_key("   ---:::'''???   ") == "")
  assert(cloudgames.derive_shortcut_cloud_id_from_name("Hollow Knight") == 4193870645, "hk vector parity")
  assert(cloudgames.derive_shortcut_cloud_id_from_name("The Witcher 3: Wild Hunt") == 2799236251, "witcher colon vector parity")
  assert(cloudgames.derive_shortcut_cloud_id_from_name("The Witcher 3 - Wild Hunt") == 2799236251, "witcher dash vector parity")
  assert(cloudgames.derive_shortcut_cloud_id_from_name("Baldur's Gate 3") == 2693681562, "bg3 vector parity")
  assert(cloudgames.derive_shortcut_cloud_id_from_name("POK\xC3\x89MON") == 2604673371, "pokemon vector parity")

  -- Portable identity, legacy preservation, explicit 1-click link, and duplicate guard
  local id2 = 0xf0000002
  local id3 = 0xf0000003
  local legacy_id = 0x877b7f5b -- 2273303451
  local multi_shortcuts = "\0shortcuts\0" ..
    "\0" .. "0\0\2appid\0" .. string.pack("<I4", id) .. "\1AppName\0Example shortcut\0\8" ..
    "\0" .. "1\0\2appid\0" .. string.pack("<I4", id2) .. "\1AppName\0Hollow Knight\0\8" ..
    "\0" .. "2\0\2appid\0" .. string.pack("<I4", id3) .. "\1AppName\0Hollow Knight (Alt)\0\8" ..
    "\0" .. "3\0\2appid\0" .. string.pack("<I4", legacy_id) .. "\1AppName\0Old Game\0\8\8\8"
  put("userdata/77/config/shortcuts.vdf", multi_shortcuts)

  -- Seed a pre-existing legacy configured shortcut (no cloud_id in app-sync.json)
  local existing_cfg = assert(cloudgames.read(sidecar))
  existing_cfg.shortcuts["77"][tostring(legacy_id)] = {
    path = root .. "/legacy-saves", enabled = true, revision = 5
  }
  put("cr/app-sync.json", json.encode(existing_cfg))

  local listed = {}
  for _, g in ipairs(cloudgames.list(assert(cloudgames.read(sidecar)), root, sls_opts)) do
    if g.shortcut then listed[g.appid] = g end
  end
  assert(listed[legacy_id].cloud_id == legacy_id and listed[legacy_id].legacy_id == true and
    listed[legacy_id].cloud_id_pinned == true, "legacy configured shortcut stays on local appid")
  assert(listed[id2].cloud_id == 4193870645 and listed[id2].cloud_key == "hollow knight" and
    listed[id2].cloud_id_pinned == false, "unconfigured shortcut derives portable cloud_id from AppName")

  -- Toggling a legacy shortcut keeps it on its legacy local appid
  local leg_off = assert(cloudgames.set(sidecar, root, { appid = legacy_id, account = uid, shortcut = true, enabled = false }))
  assert(leg_off.cloud_id == legacy_id and leg_off.legacy_id == true, "legacy shortcut stays legacy on toggle")

  -- First-time save of id2 pins portable cloud_id automatically
  local hk_saved = assert(cloudgames.set(sidecar, root, {
    appid = id2, account = uid, shortcut = true, enabled = true, path = root .. "/hk-saves"
  }))
  assert(hk_saved.cloud_id == 4193870645 and hk_saved.cloud_key == "hollow knight" and hk_saved.cloud_id_pinned == true)

  -- Enabling id3 with the same cloud_name ("Hollow Knight") must fail with duplicate_cloud_id
  local dup_ok, dup_err = cloudgames.set(sidecar, root, {
    appid = id3, account = uid, shortcut = true, enabled = true,
    path = root .. "/hk-alt-saves", cloud_name = "Hollow Knight"
  })
  assert(not dup_ok and dup_err == "duplicate_cloud_id", "reject duplicate active cloud_id on same account")

  -- Reject invalid cloud_id (Steam store appid or 0xFFFFFFFF sentinel)
  local bad_cid, bad_cid_err = cloudgames.set(sidecar, root, {
    appid = id3, account = uid, shortcut = true, enabled = true,
    path = root .. "/hk-alt-saves", cloud_id = 730
  })
  assert(not bad_cid and bad_cid_err == "invalid_cloud_id", "reject Steam appid as shortcut cloud_id")
  local bad_sent, bad_sent_err = cloudgames.set(sidecar, root, {
    appid = id3, account = uid, shortcut = true, enabled = true,
    path = root .. "/hk-alt-saves", cloud_id = 0xffffffff
  })
  assert(not bad_sent and bad_sent_err == "invalid_cloud_id", "reject 0xffffffff sentinel as cloud_id")

  -- Explicit 1-click link of id3 to legacy_id (disabled on legacy_id above) succeeds and bumps revision
  local linked = assert(cloudgames.set(sidecar, root, {
    appid = id3, account = uid, shortcut = true, enabled = true,
    path = root .. "/hk-alt-saves", cloud_id = legacy_id
  }))
  assert(linked.cloud_id == legacy_id and linked.legacy_id == true and linked.cloud_id_pinned == true)
  local rev_before_rename = assert(cloudgames.read(sidecar)).shortcuts["77"][tostring(id3)].revision
  local relinked = assert(cloudgames.set(sidecar, root, {
    appid = id3, account = uid, shortcut = true, enabled = true,
    path = root .. "/hk-alt-saves", cloud_name = "Hollow Knight Modded"
  }))
  assert(relinked.cloud_key == "hollow knight modded" and relinked.cloud_id ~= legacy_id)
  assert(assert(cloudgames.read(sidecar)).shortcuts["77"][tostring(id3)].revision == rev_before_rename + 1,
    "changing cloud slot bumps revision")

  -- LumenCloudShortcutMeta with folder provider reads portable and legacy states
  mkdir("sync-folder")
  mkdir("sync-folder/77")
  mkdir("sync-folder/77/4193870645")
  mkdir("sync-folder/77/" .. tostring(legacy_id))
  put("cr/config.json", json.encode({ provider = "folder", sync_folder_path = root .. "/sync-folder" }))
  put("sync-folder/77/4193870645/state.cloudredirect", json.encode({
    shortcut_alias = ".stm-shortcut-cloud/77/4193870645",
    shortcut_relative_paths = true,
    shortcut_key = "hollow knight",
    shortcut_name = "Hollow Knight",
    v = 2, cn = 4,
    files = { ["save.dat"] = { sha = string.rep("a", 40), ts = 1700000000, size = 128 } },
  }))
  put("sync-folder/77/" .. tostring(legacy_id) .. "/state.cloudredirect", json.encode({
    shortcut_alias = ".stm-shortcut-cloud/77/" .. tostring(legacy_id),
    shortcut_relative_paths = true,
    v = 2, cn = 2,
    files = { ["old.sav"] = { sha = string.rep("b", 40), ts = 1700000000, size = 64 } },
  }))
  local meta_res = json.decode(rp.LumenCloudShortcutMeta(json.encode({
    account = 77, appids = { 4193870645, legacy_id, 730 }
  })))
  assert(meta_res.success and #meta_res.shortcuts == 2)
  assert(meta_res.shortcuts[1].app_id == 4193870645 and meta_res.shortcuts[1].shortcut_name == "Hollow Knight" and
    meta_res.shortcuts[1].shortcut_key == "hollow knight" and meta_res.shortcuts[1].legacy == false and
    meta_res.shortcuts[1].files == 1 and meta_res.shortcuts[1].size == 128)
  assert(meta_res.shortcuts[2].app_id == legacy_id and meta_res.shortcuts[2].legacy == true and
    meta_res.shortcuts[2].shortcut_name == "" and meta_res.shortcuts[2].files == 1 and meta_res.shortcuts[2].size == 64)

  put("cr/app-sync.json", "{broken")
  assert(not cloudgames.set(sidecar, root, { appid = 440, enabled = false }))
  assert(not json.decode(rp.LumenCloudApps()).success)
  local f = assert(io.open(sidecar, "rb")); assert(f:read("*a") == "{broken"); f:close()
end

local ok, err = xpcall(run, debug.traceback)
os.execute("rm -rf -- '" .. root:gsub("'", "'\\''") .. "'")
assert(ok, err)
print("test_cloudgames: ALL PASS")
