-- cloudbackup: private chunked ZIP upload and async CLI orchestration for
-- Cloud Saves backup import.
--
-- Uploads the user-selected .zip into an owner-only staging directory on disk
-- (never /tmp and never RAM-backed tmpfs), validates provider readiness, spawns
-- `cloud_redirect_cli import-backup` in the background, and streams NDJSON
-- progress + final result back to the UI via polling so Lumen's single-threaded
-- event loop stays responsive.
local b64 = require("b64")
local json = require("json")
local lfs = require("lfs")
local nonce = require("nonce")
local privatefs = require("privatefs")

local cloudbackup = {}

cloudbackup.CHUNK_SIZE = 192 * 1024
cloudbackup.MAX_CHUNK_BYTES = 256 * 1024
cloudbackup.MAX_ZIP_BYTES = 2 * 1024 * 1024 * 1024 -- 2 GiB
local STALE_SESSION_AGE = 2 * 60 * 60 -- 2 hours
local MAX_STREAM_DETAILS = 200
local MAX_LOG_BYTES = 256 * 1024
local KEEP_LOG_BYTES = 192 * 1024
local MAX_STDERR_LOG_BYTES = 12 * 1024

local sessions = {}

local function dirname(path)
  return tostring(path or ""):match("^(.*)/[^/]*$") or "."
end

local function shell_quote(value)
  return "'" .. tostring(value):gsub("'", "'\\''") .. "'"
end

local function err_json(message, code)
  local payload = { success = false, error = tostring(message or "import failed") }
  if code then payload.code = code end
  return json.encode(payload)
end

local function as_int(value)
  if type(value) ~= "number" or value ~= value or value == math.huge or value == -math.huge then
    return nil
  end
  if math.floor(value) ~= value then return nil end
  return math.tointeger(value)
end

local function safe_zip_name(name)
  if type(name) ~= "string" then return nil end
  name = name:gsub("\\", "/")
  local base = name:match("([^/]+)$") or ""
  if base == "" or base == "." or base == ".." or base:find("[%z\r\n]") then return nil end
  if not base:lower():match("%.zip$") then return nil end
  return base
end

local function valid_session_id(id)
  return type(id) == "string" and #id >= 8 and #id <= 64 and id:match("^[a-f0-9]+$") ~= nil
end

local function ensure_parent_dirs(path)
  if not path or path == "" or path == "/" then return true end
  if lfs.attributes(path, "mode") == "directory" then return true end
  local parent = path:match("^(.+)/[^/]+$")
  if parent and parent ~= "" and not ensure_parent_dirs(parent) then return false end
  return lfs.mkdir(path) == true or lfs.attributes(path, "mode") == "directory"
end

local function remove_tree(path)
  if type(path) ~= "string" or path == "" then return end
  local mode = lfs.symlinkattributes(path, "mode")
  if mode == "directory" then
    pcall(function()
      for entry in lfs.dir(path) do
        if entry ~= "." and entry ~= ".." then
          remove_tree(path .. "/" .. entry)
        end
      end
    end)
    lfs.rmdir(path)
  elseif mode ~= nil then
    os.remove(path)
  end
end

function cloudbackup.default_import_root()
  local home = os.getenv("HOME") or ""
  if home:sub(1, 1) ~= "/" then return nil end
  return home .. "/.local/share/Lumen/cloud-imports"
end

function cloudbackup.default_log_path()
  local xdg = os.getenv("XDG_STATE_HOME")
  local base
  if type(xdg) == "string" and xdg:sub(1, 1) == "/" then
    base = xdg:gsub("/+$", "")
    if base == "" then base = "/" end
  else
    local home = os.getenv("HOME") or ""
    if home:sub(1, 1) ~= "/" then return nil end
    base = home:gsub("/+$", "") .. "/.local/state"
  end
  return (base == "/" and "" or base) .. "/Lumen/cloud-import.log"
end

local function sanitize_log_text(text)
  if type(text) ~= "string" or text == "" then return "" end
  local out = text
  out = out:gsub("([Bb]earer%s+)[A-Za-z0-9%._~%+/=-]+", "%1[REDACTED]")
  for _, key in ipairs({ "access_token", "refresh_token", "client_secret", "secret_access_key", "authorization" }) do
    out = out:gsub('("' .. key .. '"%s*:%s*")[^"]*(")', '%1[REDACTED]%2')
    out = out:gsub("(" .. key .. "%s*=%s*)[^&%s\r\n]+", "%1[REDACTED]")
  end
  return out
end

local function read_tail_text(path, max_bytes)
  local f = io.open(path, "rb")
  if not f then return "" end
  local sz = f:seek("end") or 0
  if sz > max_bytes then
    f:seek("set", sz - max_bytes)
  else
    f:seek("set", 0)
  end
  local data = f:read("*a") or ""
  f:close()
  if sz > max_bytes then
    local nl = data:find("\n", 1, true)
    if nl then data = "...(truncated)...\n" .. data:sub(nl + 1) end
  end
  return data
end

local function persist_import_log(s, final_status, exit_code, result)
  local log_path = s.log_path
  if type(log_path) ~= "string" or log_path:sub(1, 1) ~= "/" then return end

  local lines = {}
  local ts = os.date("!%Y-%m-%dT%H:%M:%SZ")
  local r = type(result) == "table" and result or {}
  lines[#lines + 1] = string.format(
    "=== %s session=%s status=%s provider=%s file=%s size=%s exit=%s ===",
    ts, tostring(s.id), tostring(final_status), tostring(s.provider),
    tostring(s.name), tostring(s.size), tostring(exit_code or "nil"))
  lines[#lines + 1] = string.format(
    "summary: layout=%s apps=%s/%s(failed=%s) imported=%s skipped=%s preserved=%s conflicts=%s invalid=%s failed_files=%s bytes=%s",
    tostring(r.layout or s.progress.layout or ""),
    tostring(r.apps_imported or 0), tostring(r.apps_total or s.progress.apps_total or 0),
    tostring(r.apps_failed or 0), tostring(r.files_imported or 0),
    tostring(r.files_skipped_identical or 0), tostring(r.files_preserved_newer or 0),
    tostring(r.files_conflict or 0), tostring(r.files_invalid or 0),
    tostring(r.files_failed or 0), tostring(r.bytes_imported or 0))

  if type(r.errors) == "table" and #r.errors > 0 then
    lines[#lines + 1] = "errors:"
    for i = 1, math.min(#r.errors, 50) do
      local e = r.errors[i]
      if type(e) == "table" then
        lines[#lines + 1] = string.format(
          "  - [%s] app=%s file=%s: %s",
          tostring(e.code or "error"), tostring(e.app_id or ""),
          tostring(e.file or ""), sanitize_log_text(tostring(e.message or "")))
      end
    end
  end

  if type(r.conflicts) == "table" and #r.conflicts > 0 then
    lines[#lines + 1] = "conflicts:"
    for i = 1, math.min(#r.conflicts, 50) do
      local c = r.conflicts[i]
      if type(c) == "table" then
        lines[#lines + 1] = string.format(
          "  - [%s] app=%s file=%s",
          tostring(c.reason or "conflict"), tostring(c.app_id or ""), tostring(c.file or ""))
      end
    end
  end

  local stderr_tail = sanitize_log_text(read_tail_text(s.stderr_path, MAX_STDERR_LOG_BYTES)):gsub("%s+$", "")
  if stderr_tail ~= "" then
    lines[#lines + 1] = "cli_stderr:"
    lines[#lines + 1] = stderr_tail
  end
  lines[#lines + 1] = ""

  local entry = table.concat(lines, "\n") .. "\n"
  pcall(function()
    local parent = dirname(log_path)
    if parent ~= "" and parent ~= "." then ensure_parent_dirs(parent) end
    local existing = ""
    if lfs.symlinkattributes(log_path, "mode") == "file" then
      local f = io.open(log_path, "rb")
      if f then
        existing = f:read("*a") or ""
        f:close()
      end
    elseif lfs.symlinkattributes(log_path, "mode") ~= nil then
      return
    end
    local combined = existing .. entry
    if #combined > MAX_LOG_BYTES then
      combined = combined:sub(#combined - KEEP_LOG_BYTES + 1)
      local nl = combined:find("\n", 1, true)
      if nl then combined = combined:sub(nl + 1) end
    end
    local tmp_path = log_path .. ".tmp." .. (nonce.hex(8) or tostring(os.time()))
    if privatefs.write_private(tmp_path, combined, tonumber("600", 8)) then
      if not os.rename(tmp_path, log_path) then
        os.remove(tmp_path)
      end
    end
  end)

  if not s.custom_log_path then
    pcall(function()
      local logger = require("logger")
      local msg = string.format(
        "cloud backup import %s: provider=%s file=%s imported=%s skipped=%s preserved=%s conflicts=%s errors=%s (details: %s)",
        tostring(final_status), tostring(s.provider), tostring(s.name),
        tostring(r.files_imported or 0), tostring(r.files_skipped_identical or 0),
        tostring(r.files_preserved_newer or 0), tostring(r.files_conflict or 0),
        tostring(type(r.errors) == "table" and #r.errors or 0), log_path)
      if final_status == "done" then
        logger:info(msg)
      else
        logger:warn(msg)
      end
    end)
  end
end

local function ensure_import_root(root)
  if type(root) ~= "string" or root:sub(1, 1) ~= "/" then return false end
  local parent = dirname(root)
  if parent ~= "" and parent ~= "." and not ensure_parent_dirs(parent) then
    return false
  end
  return privatefs.mkdir_private(root)
end

local function sweep_stale_sessions(root, now)
  if not root or lfs.symlinkattributes(root, "mode") ~= "directory" then return end
  pcall(function()
    for entry in lfs.dir(root) do
      if entry ~= "." and entry ~= ".." and not sessions[entry] then
        local full = root .. "/" .. entry
        local mtime = lfs.symlinkattributes(full, "modification") or 0
        if now - mtime > STALE_SESSION_AGE then
          remove_tree(full)
        end
      end
    end
  end)
end

local function resolve_provider_readiness(config_path, deps)
  deps = deps or {}
  local status_fn = deps.status_fn
  if type(status_fn) ~= "function" then
    status_fn = require("cloudsettings").status
  end
  local ok_call, raw = pcall(status_fn, config_path)
  if not ok_call or type(raw) ~= "string" then
    return nil, "cannot read cloud settings", "config_unavailable"
  end
  local ok_dec, st = pcall(json.decode, raw)
  if not ok_dec or type(st) ~= "table" or st.success ~= true then
    return nil, "cannot read cloud settings", "config_unavailable"
  end
  local provider = st.provider or "local"
  if provider ~= "local" and st.authenticated ~= true then
    return nil, "storage provider is not connected", "not_authenticated"
  end
  return provider
end

local function resolve_cli_path(deps)
  deps = deps or {}
  local cli = deps.cli_path or require("cloudsettings").default_cli_path()
  if type(cli) ~= "string" or cli == "" or lfs.attributes(cli, "mode") ~= "file" then
    return nil, "CloudRedirect CLI not installed", "cli_missing"
  end
  return cli
end

local function initial_progress()
  return {
    phase = "uploading",
    message = "",
    layout = "",
    account_id = "",
    app_id = "",
    file = "",
    done = 0,
    total = 0,
    apps_done = 0,
    apps_total = 0,
    files_validated = 0,
    files_imported = 0,
    files_skipped_identical = 0,
    files_preserved_newer = 0,
    files_conflict = 0,
    files_invalid = 0,
    bytes_imported = 0,
  }
end

function cloudbackup.begin_import(config_path, req, deps)
  req = type(req) == "table" and req or {}
  deps = deps or {}
  local now = (deps.now or os.time)()

  local name = safe_zip_name(req.name)
  if not name then
    return err_json("invalid backup filename (expected a .zip file)", "invalid_filename")
  end
  local size = as_int(req.size)
  if not size or size <= 0 then
    return err_json("backup ZIP file is empty or invalid", "invalid_size")
  end
  if size > cloudbackup.MAX_ZIP_BYTES then
    return err_json("backup ZIP file exceeds maximum supported size (2 GB)", "file_too_large")
  end

  local provider, perr, pcode = resolve_provider_readiness(config_path, deps)
  if not provider then
    return err_json(perr, pcode)
  end

  local cli, cerr, ccode = resolve_cli_path(deps)
  if not cli then
    return err_json(cerr, ccode)
  end

  local root = deps.import_root or cloudbackup.default_import_root()
  if not ensure_import_root(root) then
    return err_json("could not create private import directory", "staging_failed")
  end
  sweep_stale_sessions(root, now)

  local session_id, session_dir
  for _ = 1, 10 do
    local candidate = nonce.hex(16)
    if candidate and not sessions[candidate] then
      local dir = root .. "/" .. candidate
      if lfs.symlinkattributes(dir, "mode") == nil and privatefs.mkdir_private(dir) then
        session_id = candidate
        session_dir = dir
        break
      end
    end
  end
  if not session_id then
    return err_json("could not allocate import session", "staging_failed")
  end

  sessions[session_id] = {
    id = session_id,
    dir = session_dir,
    zip_path = session_dir .. "/backup.zip",
    progress_path = session_dir .. "/progress.ndjson",
    stderr_path = session_dir .. "/stderr.log",
    exit_path = session_dir .. "/exit.code",
    exit_tmp_path = session_dir .. "/exit.tmp",
    pid_path = session_dir .. "/pid",
    script_path = session_dir .. "/run.sh",
    name = name,
    size = size,
    received = 0,
    next_chunk = 0,
    upload_complete = false,
    status = "uploading",
    provider = provider,
    config_path = config_path,
    cli_path = cli,
    log_path = deps.log_path or cloudbackup.default_log_path(),
    custom_log_path = deps.log_path ~= nil,
    read_offset = 0,
    partial_line = "",
    progress = initial_progress(),
    conflicts = {},
    errors = {},
    complete = nil,
    created_at = now,
  }

  return json.encode({
    success = true,
    session = session_id,
    provider = provider,
    chunk_size = cloudbackup.CHUNK_SIZE,
  })
end

function cloudbackup.upload_chunk(req)
  req = type(req) == "table" and req or {}
  if not valid_session_id(req.session) then
    return err_json("unknown or expired import session", "invalid_session")
  end
  local s = sessions[req.session]
  if not s or s.status ~= "uploading" or s.upload_complete then
    return err_json("unknown or closed import session", "invalid_session")
  end

  local chunk = as_int(req.chunk)
  if chunk ~= s.next_chunk then
    return err_json("out-of-order upload chunk", "out_of_order")
  end
  if type(req.data) ~= "string" then
    return err_json("invalid upload chunk payload", "invalid_chunk")
  end

  local bytes = b64.decode(req.data)
  if not bytes or #bytes > cloudbackup.MAX_CHUNK_BYTES then
    return err_json("invalid upload chunk", "invalid_chunk")
  end

  local next_size = s.received + #bytes
  if next_size > s.size then
    return err_json("upload exceeds declared size", "size_mismatch")
  end
  if req.final == true and next_size ~= s.size then
    return err_json("upload size mismatch", "size_mismatch")
  end
  if req.final ~= true and next_size == s.size then
    return err_json("final chunk flag missing", "size_mismatch")
  end

  if s.received == 0 then
    if not privatefs.write_private(s.zip_path, bytes, tonumber("600", 8)) then
      return err_json("could not store backup chunk", "write_failed")
    end
  else
    if lfs.symlinkattributes(s.zip_path, "mode") ~= "file" then
      return err_json("backup staging file is missing or unsafe", "write_failed")
    end
    local f, ferr = io.open(s.zip_path, "ab")
    if not f then
      return err_json(ferr or "could not append backup chunk", "write_failed")
    end
    local wrote, werr = f:write(bytes)
    f:close()
    if not wrote then
      return err_json(werr or "could not append backup chunk", "write_failed")
    end
  end

  s.received = next_size
  s.next_chunk = s.next_chunk + 1
  s.upload_complete = (req.final == true)

  return json.encode({
    success = true,
    received = s.received,
    total = s.size,
    complete = s.upload_complete,
  })
end

local function default_spawn_cli(s, cloud_root)
  local lines = {
    "#!/bin/sh",
    shell_quote(s.cli_path) .. " import-backup " ..
      shell_quote(s.provider) .. " " ..
      shell_quote(s.zip_path) .. " " ..
      shell_quote(cloud_root) ..
      " > " .. shell_quote(s.progress_path) ..
      " 2> " .. shell_quote(s.stderr_path) .. " &",
    "pid=$!",
    "printf '%s\\n' \"$pid\" > " .. shell_quote(s.pid_path),
    "wait \"$pid\"",
    "rc=$?",
    "printf '%d\\n' \"$rc\" > " .. shell_quote(s.exit_tmp_path) ..
      " && mv " .. shell_quote(s.exit_tmp_path) .. " " .. shell_quote(s.exit_path),
    "",
  }
  if not privatefs.write_script(s.script_path, table.concat(lines, "\n")) then
    return false, "could not create import runner script"
  end
  local ok = os.execute(shell_quote(s.script_path) .. " </dev/null >/dev/null 2>&1 &")
  if ok == false or ok == nil then
    return false, "could not start CloudRedirect import process"
  end
  return true
end

function cloudbackup.start_import(config_path, req, deps)
  req = type(req) == "table" and req or {}
  deps = deps or {}
  if not valid_session_id(req.session) then
    return err_json("unknown or expired import session", "invalid_session")
  end
  local s = sessions[req.session]
  if not s then
    return err_json("unknown or expired import session", "invalid_session")
  end
  if s.status ~= "uploading" or not s.upload_complete or s.received ~= s.size then
    return err_json("backup upload is not complete", "upload_incomplete")
  end

  local cfg_path = config_path or s.config_path
  local provider, perr, pcode = resolve_provider_readiness(cfg_path, deps)
  if not provider then
    return err_json(perr, pcode)
  end
  local cli, cerr, ccode = resolve_cli_path(deps)
  if not cli then
    return err_json(cerr, ccode)
  end

  s.provider = provider
  s.cli_path = cli
  local cloud_root = deps.cloud_root or dirname(cfg_path)

  local spawn = deps.spawn or default_spawn_cli
  local ok_spawn, spawn_err = spawn(s, cloud_root)
  if not ok_spawn then
    return err_json(spawn_err or "could not start import", "spawn_failed")
  end

  s.status = "running"
  s.progress.phase = "scanning"
  return json.encode({
    success = true,
    status = "running",
    session = s.id,
    provider = s.provider,
  })
end

local function apply_event(s, ev)
  if type(ev) ~= "table" then return end
  local kind = ev.type
  local p = s.progress
  if kind == "status" then
    if type(ev.phase) == "string" then p.phase = ev.phase end
    if type(ev.message) == "string" then p.message = ev.message end
  elseif kind == "start" then
    p.phase = "validating"
    if type(ev.layout) == "string" then p.layout = ev.layout end
    if tonumber(ev.apps_total) then p.apps_total = math.tointeger(tonumber(ev.apps_total)) or p.apps_total end
    if tonumber(ev.files_total) then p.total = math.tointeger(tonumber(ev.files_total)) or p.total end
  elseif kind == "progress" then
    if type(ev.phase) == "string" then p.phase = ev.phase end
    if type(ev.account_id) == "string" then p.account_id = ev.account_id end
    if type(ev.app_id) == "string" then p.app_id = ev.app_id end
    if type(ev.file) == "string" then p.file = ev.file end
    for _, key in ipairs({
      "done", "total", "apps_done", "apps_total",
      "files_validated", "files_imported", "files_skipped_identical",
      "files_preserved_newer", "files_conflict", "files_invalid", "bytes_imported",
    }) do
      if tonumber(ev[key]) then
        p[key] = math.tointeger(tonumber(ev[key])) or p[key]
      end
    end
  elseif kind == "conflict" then
    if #s.conflicts < MAX_STREAM_DETAILS then
      s.conflicts[#s.conflicts + 1] = {
        account_id = ev.account_id,
        app_id = ev.app_id,
        file = ev.file,
        reason = ev.reason,
        backup_sha = ev.backup_sha,
        existing_sha = ev.existing_sha,
        backup_ts = ev.backup_ts,
        existing_ts = ev.existing_ts,
        backup_size = ev.backup_size,
        existing_size = ev.existing_size,
      }
    end
  elseif kind == "error" then
    if #s.errors < MAX_STREAM_DETAILS then
      s.errors[#s.errors + 1] = {
        code = ev.code or "import_error",
        account_id = ev.account_id,
        app_id = ev.app_id,
        file = ev.file,
        message = ev.message or "Import error",
      }
    end
  elseif kind == "complete" then
    s.complete = ev
    p.phase = "complete"
    if tonumber(ev.apps_total) then p.apps_total = math.tointeger(tonumber(ev.apps_total)) or p.apps_total end
    if tonumber(ev.files_total) then p.total = math.tointeger(tonumber(ev.files_total)) or p.total end
    if tonumber(ev.files_validated) then p.files_validated = math.tointeger(tonumber(ev.files_validated)) or p.files_validated end
    if tonumber(ev.files_imported) then p.files_imported = math.tointeger(tonumber(ev.files_imported)) or p.files_imported end
    if tonumber(ev.files_skipped_identical) then p.files_skipped_identical = math.tointeger(tonumber(ev.files_skipped_identical)) or p.files_skipped_identical end
    if tonumber(ev.files_preserved_newer) then p.files_preserved_newer = math.tointeger(tonumber(ev.files_preserved_newer)) or p.files_preserved_newer end
    if tonumber(ev.files_conflict) then p.files_conflict = math.tointeger(tonumber(ev.files_conflict)) or p.files_conflict end
    if tonumber(ev.files_invalid) then p.files_invalid = math.tointeger(tonumber(ev.files_invalid)) or p.files_invalid end
    if tonumber(ev.bytes_imported) then p.bytes_imported = math.tointeger(tonumber(ev.bytes_imported)) or p.bytes_imported end
  end
end

local function drain_progress_file(s)
  local f = io.open(s.progress_path, "rb")
  if not f then return end
  if s.read_offset > 0 then f:seek("set", s.read_offset) end
  local chunk = f:read("*a") or ""
  f:close()
  if #chunk == 0 then return end
  s.read_offset = s.read_offset + #chunk
  local combined = s.partial_line .. chunk
  local pos = 1
  while true do
    local nl = combined:find("\n", pos, true)
    if not nl then break end
    local line = combined:sub(pos, nl - 1):gsub("\r$", "")
    if line ~= "" then
      local ok, ev = pcall(json.decode, line)
      if ok and type(ev) == "table" then
        apply_event(s, ev)
      end
    end
    pos = nl + 1
  end
  s.partial_line = combined:sub(pos)
end

local function read_small_text(path, limit)
  local f = io.open(path, "rb")
  if not f then return nil end
  local data = f:read(limit or 8192) or ""
  f:close()
  return data
end

local function build_fallback_result(s, exit_code)
  local stderr_text = (read_small_text(s.stderr_path, 4096) or ""):gsub("%s+$", "")
  local errors = {}
  for _, e in ipairs(s.errors) do errors[#errors + 1] = e end
  if #errors == 0 then
    local code = "import_failed"
    local message = "CloudRedirect backup import failed"
    if stderr_text:find("Unknown command: import-backup", 1, true) then
      code = "cli_upgrade_required"
      message = "CloudRedirect CLI upgrade required for ZIP backup import"
    elseif stderr_text ~= "" then
      message = stderr_text:match("([^\n]+)$") or stderr_text
    elseif exit_code then
      message = "CloudRedirect backup import exited with status " .. tostring(exit_code)
    end
    errors[1] = { code = code, message = message }
  end
  return {
    type = "complete",
    success = false,
    provider = s.provider,
    layout = s.progress.layout or "",
    apps_total = s.progress.apps_total or 0,
    apps_imported = 0,
    apps_unchanged = 0,
    apps_failed = 0,
    files_total = s.progress.total or 0,
    files_validated = s.progress.files_validated or 0,
    files_imported = s.progress.files_imported or 0,
    files_skipped_identical = s.progress.files_skipped_identical or 0,
    files_preserved_newer = s.progress.files_preserved_newer or 0,
    files_conflict = s.progress.files_conflict or 0,
    files_invalid = s.progress.files_invalid or 0,
    files_failed = 0,
    bytes_imported = s.progress.bytes_imported or 0,
    conflicts = json.array(s.conflicts),
    errors = json.array(errors),
    apps = json.array({}),
  }
end

local function finalize_session(s, exit_code)
  drain_progress_file(s)
  if s.partial_line ~= "" then
    local line = s.partial_line:gsub("\r$", "")
    local ok, ev = pcall(json.decode, line)
    if ok and type(ev) == "table" then apply_event(s, ev) end
    s.partial_line = ""
  end

  local result = s.complete or build_fallback_result(s, exit_code)
  result.conflicts = json.array(type(result.conflicts) == "table" and result.conflicts or {})
  result.errors = json.array(type(result.errors) == "table" and result.errors or {})
  result.apps = json.array(type(result.apps) == "table" and result.apps or {})

  local final_status = result.success == true and "done" or "error"
  local progress = s.progress
  persist_import_log(s, final_status, exit_code, result)
  remove_tree(s.dir)
  sessions[s.id] = nil

  return json.encode({
    success = true,
    status = final_status,
    progress = progress,
    result = result,
  })
end

function cloudbackup.poll_import(req)
  req = type(req) == "table" and req or {}
  if not valid_session_id(req.session) then
    return err_json("unknown or expired import session", "invalid_session")
  end
  local s = sessions[req.session]
  if not s then
    return err_json("unknown or expired import session", "invalid_session")
  end
  if s.status ~= "running" then
    return err_json("import has not started", "not_running")
  end

  drain_progress_file(s)
  local exit_raw = read_small_text(s.exit_path, 64)
  if exit_raw then
    local exit_code = tonumber(exit_raw:match("(%-?%d+)"))
    return finalize_session(s, exit_code)
  end

  return json.encode({
    success = true,
    status = "running",
    progress = s.progress,
  })
end

function cloudbackup.cancel_import(req, deps)
  req = type(req) == "table" and req or {}
  deps = deps or {}
  if not valid_session_id(req.session) then
    return json.encode({ success = true })
  end
  local s = sessions[req.session]
  if not s then
    return json.encode({ success = true })
  end

  local pid_raw = read_small_text(s.pid_path, 32)
  local pid = pid_raw and pid_raw:match("^(%d+)")
  if pid then
    if type(deps.kill) == "function" then
      pcall(deps.kill, tonumber(pid))
    else
      os.execute("kill -TERM " .. pid .. " 2>/dev/null")
    end
  end

  persist_import_log(s, "canceled", nil, s.complete)
  remove_tree(s.dir)
  sessions[s.id] = nil
  return json.encode({ success = true })
end

-- Test helper: inspect or reset active session count.
function cloudbackup._reset_for_tests()
  for id, s in pairs(sessions) do
    remove_tree(s.dir)
    sessions[id] = nil
  end
end

return cloudbackup
