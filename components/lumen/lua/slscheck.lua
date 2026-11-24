-- slscheck: backend for the "slsteam-moon not loaded" warning modal.
--
-- Exposes two RPCs (registered into the CDP dispatch registry by register()),
-- each returning a JSON string per the callServerMethod convention:
--   GetSlsLoaded()  -> {success, loaded}   is SLSsteam.so mapped into Steam?
--   RunSlsAutofix() -> {success[, error, terminal]}   open a terminal + auto-fix
--
-- The menu (menu/13-sls-check.js) calls GetSlsLoaded the moment the moon button
-- anchors; if slsteam-moon didn't inject, it shows a modal offering the auto-fix
-- (RunSlsAutofix), which runs local `stm install && stm fix` from this unified
-- repository and relaunches Steam injected via `stm launch`.
--
-- Detection lives in proc.lib_mapped (a /proc/<pid>/maps scan of the running
-- `steam` client). The terminal-launch machinery is reused verbatim from
-- about.lua so a single implementation covers "Update All" and this auto-fix.
local json = require("json")
local proc = require("proc")
local about = require("about")
local privatefs = require("privatefs")

local slscheck = {}

-- The main Steam client process (comm, exact) and the library we look for in
-- its address space. slsteam-moon loads via LD_AUDIT at preinit, so by the time
-- the moon button anchors it is definitely mapped if the session is injected.
slscheck.STEAM_COMM = "steam"
slscheck.LIB_NEEDLE = "SLSsteam.so"

-- Local stm auto-fix command (uses this unified local repository, never
-- downloading from upstream external repositories).
slscheck.AUTOFIX_CMD = "stm install && stm fix"

-- Single-quote a token for safe POSIX-shell interpolation.
local function shq(s)
  return "'" .. tostring(s):gsub("'", "'\\''") .. "'"
end

-- is_loaded(opts) -> boolean. opts.mapped is injectable for tests; by default it
-- scans /proc for SLSsteam.so in the running `steam` process.
function slscheck.is_loaded(opts)
  opts = opts or {}
  local mapped = opts.mapped
    or function() return proc.lib_mapped(slscheck.STEAM_COMM, slscheck.LIB_NEEDLE) end
  return mapped() and true or false
end

-- get_loaded(opts) -> JSON string {success=true, loaded=<bool>}.
function slscheck.get_loaded(opts)
  return json.encode({ success = true, loaded = slscheck.is_loaded(opts) })
end

-- The bash script the terminal runs: stops Steam cleanly (scoped to the current
-- HOME mount so host / sibling sandboxes are never killed), runs local stm
-- install + fix (using our local repository components), and relaunches Steam
-- through stm launch. Pauses on failure so the error stays visible.
function slscheck.autofix_script(cmd)
  local run = (type(cmd) == "string" and cmd ~= "") and cmd or slscheck.AUTOFIX_CMD
  return table.concat({
    "#!/usr/bin/env bash",
    "set -u",
    'echo "stm local auto-fix (slsteam-moon / CloudRedirect / Lumen / LuaTools)"',
    "echo",
    'STM_BIN="$(command -v stm 2>/dev/null || true)"',
    'if [ -z "$STM_BIN" ] && [ -x "$HOME/.local/bin/stm" ]; then',
    '  STM_BIN="$HOME/.local/bin/stm"',
    "fi",
    'if [ -z "$STM_BIN" ]; then',
    '  echo "stm binary not found in PATH or $HOME/.local/bin/stm."',
    '  read -rp "Press Enter to close this window… " _',
    "  exit 1",
    "fi",
    'export PATH="$(dirname "$STM_BIN"):$PATH"',
    '_home_mount_key() {',
    '  local pid="$1" target="$2"',
    '  [ -r "/proc/$pid/mountinfo" ] || return 1',
    '  awk -v target="$target" \'',
    '    function unesc(s) { gsub(/\\\\040/, " ", s); gsub(/\\\\011/, "\\t", s); gsub(/\\\\134/, "\\\\", s); return s }',
    '    BEGIN { sub(/\\/+$/, "", target); if (target == "") target = "/"; best_len = -1; best_key = "" }',
    '    {',
    '      dev = $3; root = unesc($4); mp = unesc($5); sub(/\\/+$/, "", mp); if (mp == "") mp = "/"',
    '      mlen = -1; rem = ""',
    '      if (mp == "/") { mlen = 1; rem = substr(target, 2) }',
    '      else if (target == mp) { mlen = length(mp); rem = "" }',
    '      else if (substr(target, 1, length(mp) + 1) == mp "/") { mlen = length(mp); rem = substr(target, length(mp) + 2) }',
    '      if (mlen >= 0 && mlen >= best_len) {',
    '        best_len = mlen',
    '        sub(/\\/+$/, "", root)',
    '        backing = (rem == "" ? (root == "" ? "/" : root) : root "/" rem)',
    '        best_key = dev "|" backing',
    '      }',
    '    }',
    '    END { if (best_key != "") print best_key }',
    '  \' "/proc/$pid/mountinfo" 2>/dev/null',
    '}',
    '_scoped_steam_pids() {',
    '  local canon_home self_key pid comm k',
    '  canon_home="$(readlink -f "$HOME" 2>/dev/null || printf "%s" "$HOME")"',
    '  self_key="$(_home_mount_key self "$canon_home")"',
    '  for pid in /proc/[0-9]*; do',
    '    pid="${pid#/proc/}"',
    '    read -r comm <"/proc/$pid/comm" 2>/dev/null || continue',
    '    [ "$comm" = "steam" ] || continue',
    '    if [ -n "$self_key" ]; then',
    '      k="$(_home_mount_key "$pid" "$canon_home")"',
    '      [ "$k" = "$self_key" ] || continue',
    '    fi',
    '    printf "%s\\n" "$pid"',
    '  done',
    '}',
    'STEAM_PIDS="$(_scoped_steam_pids)"',
    'if [ -n "$STEAM_PIDS" ]; then',
    '  echo "Stopping Steam before repairing local hooks..."',
    '  kill -TERM $STEAM_PIDS 2>/dev/null || true',
    '  for _ in 1 2 3 4 5; do',
    '    [ -n "$(_scoped_steam_pids)" ] || break',
    '    sleep 1',
    '  done',
    'fi',
    run,
    "status=$?",
    'if [ "$status" -eq 0 ]; then',
    "  echo",
    '  if [ -n "${DISPLAY:-}" ] || [ -n "${WAYLAND_DISPLAY:-}" ]; then',
    '    echo "Restarting Steam via stm launch..."',
    '    setsid nohup env -u _STM_WRAPPER_ACTIVE "$STM_BIN" launch >/dev/null 2>&1 < /dev/null &',
    '  else',
    '    echo "Repair complete. Start Steam with: stm launch"',
    '  fi',
    "else",
    "  echo",
    '  echo "Auto-fix failed (exit $status)."',
    '  read -rp "Press Enter to close this window… " _',
    "fi",
    "",
  }, "\n")
end

-- run_autofix(opts) -> table {success[, error, terminal]}. opts (injectable for
-- tests): which (PATH probe), write_file, spawn, tmp_path. Reuses about.lua's
-- terminal detection + detached-launch helpers.
function slscheck.run_autofix(opts)
  opts = opts or {}
  local which = opts.which or function(bin)
    local f = io.popen("command -v " .. shq(bin) .. " 2>/dev/null", "r")
    if not f then return false end
    local out = f:read("*a") or ""
    f:close()
    return out:gsub("%s+", "") ~= ""
  end
  -- See about.update_all: this script is executed by a terminal, so it is
  -- created privately (O_EXCL|O_NOFOLLOW, 0700) under a random name instead of a
  -- guessable /tmp path any local process could pre-create.
  local write_file = opts.write_file or privatefs.write_script
  local spawn = opts.spawn or function(cmd) return os.execute(cmd) end

  local term = about.detect_terminal(which)
  if not term then
    return {
      success = false,
      error = "No terminal emulator found. Run the auto-fix manually: "
        .. slscheck.AUTOFIX_CMD,
    }
  end

  local script = opts.tmp_path or privatefs.temp_script_path("lumen-slsfix")
  if not script then
    return { success = false, error = "Could not create a private working directory." }
  end
  if not write_file(script, slscheck.autofix_script(slscheck.AUTOFIX_CMD)) then
    return { success = false, error = "Could not write the auto-fix script." }
  end

  spawn(about.build_command(about.launch_argv(term, script)))
  return { success = true, terminal = term.bin }
end

-- register(registry): install GetSlsLoaded / RunSlsAutofix. Args from the
-- dispatcher are ignored (both are parameterless).
function slscheck.register(registry)
  registry.GetSlsLoaded = function() return slscheck.get_loaded() end
  registry.RunSlsAutofix = function() return json.encode(slscheck.run_autofix()) end
  return registry
end

return slscheck
