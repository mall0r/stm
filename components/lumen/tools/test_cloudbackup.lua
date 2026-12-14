-- Run: LUMEN_LUA_DIR=lua ./bin/lumen --test tools/test_cloudbackup.lua
-- Tests private chunked ZIP upload, provider readiness guard, async CLI runner,
-- incremental NDJSON progress polling, final result assembly, error handling,
-- cancellation, and cleanup in cloudbackup.lua.
package.path = "lua/?.lua;" .. package.path

local cb = require("cloudbackup")
local cs = require("cloudsettings")
local json = require("json")
local b64 = require("b64")
local lfs = require("lfs")

local function ok(cond, msg)
  if not cond then error("FAIL: " .. tostring(msg), 2) end
end
local function eq(got, want, msg)
  if got ~= want then
    error("FAIL: " .. tostring(msg) .. " (got=" .. tostring(got) .. " want=" .. tostring(want) .. ")", 2)
  end
end

local tmp = os.tmpname()
os.remove(tmp)
assert(lfs.mkdir(tmp))
local cfg_dir = tmp .. "/cfg"
assert(lfs.mkdir(cfg_dir))
local cfg_path = cfg_dir .. "/config.json"
local import_root = tmp .. "/imports"
local import_log = tmp .. "/state/cloud-import.log"
local fake_cli = tmp .. "/cloud_redirect_cli"

local function write_file(path, data)
  local f = assert(io.open(path, "wb"))
  f:write(data)
  f:close()
end

local function read_file(path)
  local f = io.open(path, "rb")
  if not f then return nil end
  local d = f:read("*a")
  f:close()
  return d
end

write_file(fake_cli, "#!/bin/sh\nexit 0\n")
os.execute("chmod 755 '" .. fake_cli .. "'")

-- 1) Reject invalid filenames, empty size, and unauthenticated cloud provider
do
  write_file(cfg_path, '{"provider":"gdrive"}')
  local deps = {
    cli_path = fake_cli,
    import_root = import_root,
    log_path = import_log,
    status_fn = function() return json.encode({ success = true, provider = "gdrive", authenticated = false }) end,
  }
  local r1 = json.decode(cb.begin_import(cfg_path, { name = "not-a-zip.txt", size = 10 }, deps))
  eq(r1.success, false, "non-zip filename rejected")
  eq(r1.code, "invalid_filename", "invalid_filename code")

  local r2 = json.decode(cb.begin_import(cfg_path, { name = "backup.zip", size = 0 }, deps))
  eq(r2.success, false, "empty file rejected")
  eq(r2.code, "invalid_size", "invalid_size code")

  local r3 = json.decode(cb.begin_import(cfg_path, { name = "backup.zip", size = 128 }, deps))
  eq(r3.success, false, "unauthenticated remote provider rejected")
  eq(r3.code, "not_authenticated", "not_authenticated code")
end

-- 2) Multi-chunk upload, private permissions, streaming NDJSON progress -> complete + cleanup
do
  write_file(cfg_path, '{"provider":"local"}')
  local captured_session
  local deps = {
    cli_path = fake_cli,
    import_root = import_root,
    log_path = import_log,
    status_fn = function() return json.encode({ success = true, provider = "local", authenticated = false }) end,
    spawn = function(s, cloud_root)
      captured_session = s
      eq(cloud_root, cfg_dir, "cloud_root resolves to config directory")
      write_file(s.progress_path,
        '{"type":"status","phase":"scanning","message":"Scanning..."}\n' ..
        '{"type":"start","layout":"cloudredirect_root","apps_total":1,"files_total":3}\n' ..
        '{"type":"progress","phase":"validating","account_id":"77","app_id":"42","file":"a.sav","done":1,"total":3,"apps_done":0,"apps_total":1,"files_validated":1,"files_imported":0,"files_skipped_identical":0,"files_preserved_newer":0,"files_conflict":0,"files_invalid":0,"bytes_imported":0}\n')
      return true
    end,
  }

  local payload = "PK\3\4chunk-one-data-and-chunk-two-data"
  local part1 = payload:sub(1, 16)
  local part2 = payload:sub(17)

  local b = json.decode(cb.begin_import(cfg_path, { name = "saves.zip", size = #payload }, deps))
  eq(b.success, true, "begin_import succeeds for local provider")
  eq(b.provider, "local", "provider echoed")
  ok(type(b.session) == "string" and #b.session >= 16, "random hex session allocated")

  -- Out-of-order chunk rejected
  local bad_chunk = json.decode(cb.upload_chunk({
    session = b.session, chunk = 1, data = b64.encode(part2), final = true,
  }))
  eq(bad_chunk.success, false, "out-of-order chunk rejected")
  eq(bad_chunk.code, "out_of_order", "out_of_order error code")

  -- Upload chunk 0 and chunk 1
  local c0 = json.decode(cb.upload_chunk({
    session = b.session, chunk = 0, data = b64.encode(part1), final = false,
  }))
  eq(c0.success, true, "chunk 0 stored")
  eq(c0.received, #part1, "chunk 0 received count")

  local c1 = json.decode(cb.upload_chunk({
    session = b.session, chunk = 1, data = b64.encode(part2), final = true,
  }))
  eq(c1.success, true, "chunk 1 stored")
  eq(c1.complete, true, "upload marked complete")

  -- Start async import
  local st = json.decode(cb.start_import(cfg_path, { session = b.session }, deps))
  eq(st.success, true, "start_import succeeds")
  eq(st.status, "running", "start_import returns running")
  ok(captured_session ~= nil, "spawn received session")
  eq(read_file(captured_session.zip_path), payload, "reassembled ZIP bytes match exactly")
  eq(lfs.attributes(captured_session.dir, "permissions"), "rwx------", "session dir is 0700")
  eq(lfs.attributes(captured_session.zip_path, "permissions"), "rw-------", "staged zip is 0600")

  -- First poll: still running with validating progress
  local p1 = json.decode(cb.poll_import({ session = b.session }))
  eq(p1.success, true, "poll 1 succeeds")
  eq(p1.status, "running", "poll 1 still running")
  eq(p1.progress.phase, "validating", "poll 1 reports validating phase")
  eq(p1.progress.done, 1, "poll 1 reports done=1")
  eq(p1.progress.total, 3, "poll 1 reports total=3")

  -- Append final complete event and exit code 0
  local f = assert(io.open(captured_session.progress_path, "ab"))
  f:write('{"type":"complete","success":true,"provider":"local","layout":"cloudredirect_root","apps_total":1,"apps_imported":1,"apps_unchanged":0,"apps_failed":0,"files_total":3,"files_validated":3,"files_imported":1,"files_skipped_identical":1,"files_preserved_newer":0,"files_conflict":1,"files_invalid":0,"files_failed":0,"bytes_imported":123,"conflicts":[{"account_id":"77","app_id":"42","file":"c.sav","reason":"equal_timestamp","backup_sha":"aaaa","existing_sha":"bbbb","backup_ts":100,"existing_ts":100,"backup_size":10,"existing_size":12}],"errors":[],"apps":[]}\n')
  f:close()
  write_file(captured_session.exit_path, "0\n")

  local p2 = json.decode(cb.poll_import({ session = b.session }))
  eq(p2.success, true, "poll 2 succeeds")
  eq(p2.status, "done", "poll 2 finished")
  eq(p2.result.files_imported, 1, "final result carries files_imported")
  eq(p2.result.files_skipped_identical, 1, "final result carries files_skipped_identical")
  eq(p2.result.files_conflict, 1, "final result carries files_conflict")
  eq(#p2.result.conflicts, 1, "conflicts array preserved")
  eq(p2.result.conflicts[1].reason, "equal_timestamp", "conflict reason preserved")
  eq(lfs.attributes(captured_session.dir, "mode"), nil, "staging dir cleaned up after completion")
end

-- 3) Older CLI without import-backup reports cli_upgrade_required cleanly
do
  local captured
  local deps = {
    cli_path = fake_cli,
    import_root = import_root,
    log_path = import_log,
    status_fn = function() return json.encode({ success = true, provider = "local", authenticated = false }) end,
    spawn = function(s)
      captured = s
      write_file(s.stderr_path,
        "Unknown command: import-backup\n" ..
        "Authorization: Bearer super-secret-token-value\n" ..
        '{"refresh_token":"rt-secret-123","access_token":"at-secret-456","client_secret":"cs-789"}\n')
      write_file(s.exit_path, "1\n")
      return true
    end,
  }
  local b = json.decode(cb.begin_import(cfg_path, { name = "old.zip", size = 4 }, deps))
  json.decode(cb.upload_chunk({ session = b.session, chunk = 0, data = b64.encode("1234"), final = true }))
  json.decode(cb.start_import(cfg_path, { session = b.session }, deps))
  local p = json.decode(cb.poll_import({ session = b.session }))
  eq(p.status, "error", "unsupported CLI produces error status")
  eq(p.result.errors[1].code, "cli_upgrade_required", "diagnoses cli_upgrade_required")
  eq(lfs.attributes(captured.dir, "mode"), nil, "staging dir cleaned up on error")
  eq(lfs.attributes(import_log, "permissions"), "rw-------", "diagnostic log file is 0600")
  local log_text = read_file(import_log) or ""
  ok(log_text:find("cli_upgrade_required", 1, true) ~= nil, "diagnostic log records error code")
  ok(log_text:find("Unknown command: import-backup", 1, true) ~= nil, "diagnostic log records CLI stderr")
  ok(log_text:find("super-secret-token-value", 1, true) == nil, "diagnostic log redacts Bearer tokens")
  ok(log_text:find("rt-secret-123", 1, true) == nil, "diagnostic log redacts refresh_token")
  ok(log_text:find("at-secret-456", 1, true) == nil, "diagnostic log redacts access_token")
  ok(log_text:find("cs-789", 1, true) == nil, "diagnostic log redacts client_secret")
  ok(log_text:find("[REDACTED]", 1, true) ~= nil, "diagnostic log inserts [REDACTED] marker")
end

-- 4) Cancel terminates PID and cleans up staging directory
do
  local killed_pid
  local captured
  local deps = {
    cli_path = fake_cli,
    import_root = import_root,
    log_path = import_log,
    status_fn = function() return json.encode({ success = true, provider = "local", authenticated = false }) end,
    spawn = function(s)
      captured = s
      write_file(s.pid_path, "424242\n")
      return true
    end,
  }
  local b = json.decode(cb.begin_import(cfg_path, { name = "cancel.zip", size = 4 }, deps))
  json.decode(cb.upload_chunk({ session = b.session, chunk = 0, data = b64.encode("1234"), final = true }))
  json.decode(cb.start_import(cfg_path, { session = b.session }, deps))
  local c = json.decode(cb.cancel_import({ session = b.session }, {
    kill = function(pid) killed_pid = pid end,
  }))
  eq(c.success, true, "cancel succeeds")
  eq(killed_pid, 424242, "cancel signals child PID")
  eq(lfs.attributes(captured.dir, "mode"), nil, "cancel removes staging directory")
end

-- 5) Real default_spawn_cli (run.sh + detached child + pid + exit.code + incremental poll)
do
  local stream_cli = tmp .. "/stream_cli.sh"
  write_file(stream_cli, table.concat({
    "#!/bin/sh",
    "printf '%s\\n' '{\"type\":\"status\",\"phase\":\"scanning\",\"message\":\"Scanning...\"}'",
    "printf '%s\\n' '{\"type\":\"start\",\"layout\":\"direct_root\",\"apps_total\":1,\"files_total\":1}'",
    "printf '%s\\n' '{\"type\":\"progress\",\"phase\":\"importing\",\"account_id\":\"88\",\"app_id\":\"99\",\"file\":\"s.sav\",\"done\":1,\"total\":1,\"apps_done\":1,\"apps_total\":1,\"files_validated\":1,\"files_imported\":1,\"files_skipped_identical\":0,\"files_preserved_newer\":0,\"files_conflict\":0,\"files_invalid\":0,\"bytes_imported\":42}'",
    "printf '%s\\n' '{\"type\":\"complete\",\"success\":true,\"provider\":\"local\",\"layout\":\"direct_root\",\"apps_total\":1,\"apps_imported\":1,\"apps_unchanged\":0,\"apps_failed\":0,\"files_total\":1,\"files_validated\":1,\"files_imported\":1,\"files_skipped_identical\":0,\"files_preserved_newer\":0,\"files_conflict\":0,\"files_invalid\":0,\"files_failed\":0,\"bytes_imported\":42,\"conflicts\":[],\"errors\":[],\"apps\":[]}'",
    "exit 0",
    "",
  }, "\n"))
  os.execute("chmod 755 '" .. stream_cli .. "'")

  local deps = {
    cli_path = stream_cli,
    import_root = import_root,
    log_path = import_log,
    status_fn = function() return json.encode({ success = true, provider = "local", authenticated = false }) end,
  }
  local b = json.decode(cb.begin_import(cfg_path, { name = "real-spawn.zip", size = 4 }, deps))
  eq(b.success, true, "real spawn begin succeeds")
  local c = json.decode(cb.upload_chunk({ session = b.session, chunk = 0, data = b64.encode("PK\3\4"), final = true }))
  eq(c.success, true, "real spawn chunk succeeds")
  local st = json.decode(cb.start_import(cfg_path, { session = b.session }, deps))
  eq(st.success, true, "real spawn start succeeds")

  local final_poll
  for _ = 1, 50 do
    local p = json.decode(cb.poll_import({ session = b.session }))
    eq(p.success, true, "real spawn poll succeeds")
    if p.status ~= "running" then
      final_poll = p
      break
    end
    os.execute("sleep 0.05")
  end
  ok(final_poll ~= nil, "real detached runner completed within timeout")
  eq(final_poll.status, "done", "real detached runner finished with done")
  eq(final_poll.result.files_imported, 1, "real detached runner preserved files_imported")
  eq(final_poll.result.layout, "direct_root", "real detached runner preserved layout")
end

-- 6) cloudsettings.register exposes all five LumenCloudImport* RPCs
do
  local reg = cs.register({}, cfg_path)
  for _, name in ipairs({
    "LumenCloudImportBegin", "LumenCloudImportChunk", "LumenCloudImportStart",
    "LumenCloudImportPoll", "LumenCloudImportCancel",
  }) do
    ok(type(reg[name]) == "function", "cloudsettings registers " .. name)
  end
end

cb._reset_for_tests()
os.execute("rm -rf '" .. tmp .. "'")
print("test_cloudbackup: ALL PASS")
