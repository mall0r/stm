use crate::sandbox;
use std::env;
use std::fs;
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::Command;

pub const LAUNCHER_SCRIPT: &str = r#"#!/bin/sh
# ==============================================================================
#  Steam Universal Wrapper (Managed by stm)
#  Auto-detects 64-bit vs 32-bit client at runtime.
#  Safe for terminal, window managers (i3, Sway, Hyprland), dmenu, rofi,
#  desktop, and Twinverse/bwrap multi-instance sandboxes.
# ==============================================================================

SELF="$(readlink -f "$0" 2>/dev/null || echo "$0")"

# 0a. Check for CLI command confusion (e.g. user ran 'steam purge' instead of 'stm purge')
case "${1:-}" in
    purge|doctor|fix|install|update|rollback|snapshot|status|cheevo|launch-hook|twinverse)
        CMD="$1"
        shift
        if command -v stm >/dev/null 2>&1; then
            exec stm "$CMD" "$@"
        elif [ -x "$HOME/.local/bin/stm" ]; then
            exec "$HOME/.local/bin/stm" "$CMD" "$@"
        fi
        ;;
esac

# 0b. Anti-recursion guard: Prevent infinite loops if system Steam scripts (like /usr/bin/steam
# or steam-jupiter) call back into 'steam' or 'steam-jupiter' from PATH.
if [ "${_STM_WRAPPER_ACTIVE:-0}" = "1" ]; then
    for direct in /usr/lib/steam/steam "$HOME/.local/share/Steam/steam.sh" "$HOME/.steam/steam/steam.sh"; do
        if [ -x "$direct" ] && [ "$(readlink -f "$direct" 2>/dev/null || echo "$direct")" != "$SELF" ]; then
            exec "$direct" "$@"
        fi
    done
    echo "stm: recursive loop detected, exiting." >&2
    exit 127
fi
export _STM_WRAPPER_ACTIVE=1

# 0c. Sandbox detection & mountinfo-scoped process helpers (Twinverse / bwrap)
_stm_canonical_home() {
    readlink -f "$HOME" 2>/dev/null || printf '%s' "$HOME"
}

_stm_home_mount_key() {
    _stm_pid="$1"
    _stm_target="$2"
    [ -r "/proc/$_stm_pid/mountinfo" ] || return 1
    awk -v target="$_stm_target" '
        function unesc(s) {
            gsub(/\\040/, " ", s)
            gsub(/\\011/, "\t", s)
            gsub(/\\134/, "\\", s)
            return s
        }
        BEGIN {
            sub(/\/+$/, "", target)
            if (target == "") target = "/"
            best_len = -1
            best_key = ""
        }
        {
            dev = $3
            root = unesc($4)
            mp = unesc($5)
            sub(/\/+$/, "", mp)
            if (mp == "") mp = "/"
            mlen = -1
            rem = ""
            if (mp == "/") {
                mlen = 1
                rem = substr(target, 2)
            } else if (target == mp) {
                mlen = length(mp)
                rem = ""
            } else if (substr(target, 1, length(mp) + 1) == mp "/") {
                mlen = length(mp)
                rem = substr(target, length(mp) + 2)
            }
            if (mlen >= 0 && mlen >= best_len) {
                best_len = mlen
                sub(/\/+$/, "", root)
                backing = (rem == "" ? (root == "" ? "/" : root) : root "/" rem)
                best_key = dev "|" backing
            }
        }
        END { if (best_key != "") print best_key }
    ' "/proc/$_stm_pid/mountinfo" 2>/dev/null
}

_stm_is_sandboxed() {
    case "${STM_SANDBOX:-}" in
        1|true|TRUE|yes|YES) return 0 ;;
    esac
    if [ -n "${TWINVERSE_KWIN_INSTANCE:-}" ] \
        || [ -n "${TWINVERSE_UINPUT_SOCKET_DIR:-}" ] \
        || [ -n "${TWINVERSE_VIRTUAL_UINPUT:-}" ]; then
        return 0
    fi
    case "${BASH_ENV:-}" in
        */twinverse*) return 0 ;;
    esac
    if [ -r /proc/self/uid_map ] && [ -r /proc/self/mountinfo ]; then
        if awk '
            { saw=1; if ($1 == 0 && $2 == 0 && $3 >= 65536) full=1 }
            END { exit (saw && !full) ? 0 : 1 }
        ' /proc/self/uid_map 2>/dev/null; then
            _stm_ch="$(_stm_canonical_home)"
            if awk -v target="$_stm_ch" '
                function unesc(s) { gsub(/\\040/, " ", s); gsub(/\\011/, "\t", s); gsub(/\\134/, "\\", s); return s }
                BEGIN { sub(/\/+$/, "", target) }
                { mp = unesc($5); sub(/\/+$/, "", mp); if (mp == target) found = 1 }
                END { exit found ? 0 : 1 }
            ' /proc/self/mountinfo 2>/dev/null; then
                return 0
            fi
        fi
    fi
    return 1
}

_STM_SANDBOXED=0
if _stm_is_sandboxed; then
    _STM_SANDBOXED=1
    export STM_SANDBOX=1
    export SLSSTEAM_RUNTIME_DIR="${SLSSTEAM_RUNTIME_DIR:-$HOME/.cache/SLSsteam}"
    export LUMEN_RUNTIME_DIR="${LUMEN_RUNTIME_DIR:-$HOME/.cache/lumen-private}"
fi
_STM_CANON_HOME="$(_stm_canonical_home)"
_STM_SELF_MOUNT_KEY="$(_stm_home_mount_key self "$_STM_CANON_HOME" 2>/dev/null || true)"

_stm_lumen_running() {
    _stm_bin="$1"
    for _stm_p in /proc/[0-9]*; do
        _stm_pid="${_stm_p#/proc/}"
        [ -r "/proc/$_stm_pid/comm" ] || continue
        read -r _stm_comm <"/proc/$_stm_pid/comm" 2>/dev/null || continue
        [ "$_stm_comm" = "lumen" ] || continue
        _stm_cmd="$(tr '\0' ' ' <"/proc/$_stm_pid/cmdline" 2>/dev/null || true)"
        case "$_stm_cmd" in
            *"$_stm_bin"*) ;;
            *) continue ;;
        esac
        if [ -n "$_STM_SELF_MOUNT_KEY" ]; then
            _stm_pk="$(_stm_home_mount_key "$_stm_pid" "$_STM_CANON_HOME" 2>/dev/null || true)"
            [ "$_stm_pk" = "$_STM_SELF_MOUNT_KEY" ] || continue
        fi
        return 0
    done
    return 1
}

REAL_STEAM=""

# 1. Resolve genuine underlying Steam
for cand in /usr/lib/steam/steam \
            "$HOME/.local/share/Steam/steam.sh" "$HOME/.steam/steam/steam.sh" \
            /usr/games/steam /usr/bin/steam /usr/bin/steam-jupiter /usr/bin/bazzite-steam; do
    if [ -x "$cand" ] && [ "$(readlink -f "$cand" 2>/dev/null || echo "$cand")" != "$SELF" ]; then
        # Ensure candidate is not inside ~/.local/bin
        case "$(readlink -f "$cand" 2>/dev/null || echo "$cand")" in
            "$HOME/.local/bin/"*) continue ;;
        esac
        if ! head -n 3 "$cand" 2>/dev/null | grep -q "slsteam-moon system launcher shim"; then
            REAL_STEAM="$cand"
            break
        fi
    fi
done

if [ -z "$REAL_STEAM" ]; then
    for cand in "$HOME/.local/share/Steam/steam.sh" "$HOME/.steam/steam/steam.sh"; do
        if [ -x "$cand" ]; then
            REAL_STEAM="$cand"
            break
        fi
    done
fi

[ -n "$REAL_STEAM" ] || { echo "stm: Could not find genuine Steam executable!" >&2; exit 127; }

# 2. Check for vanilla bypass (--vanilla, -v, or STEAM_VANILLA=1)
if [ "${STEAM_VANILLA:-0}" = "1" ]; then
    exec "$REAL_STEAM" "$@"
fi
for arg in "$@"; do
    if [ "$arg" = "--vanilla" ] || [ "$arg" = "-v" ]; then
        FILTERED=""
        for a in "$@"; do
            if [ "$a" != "--vanilla" ] && [ "$a" != "-v" ]; then
                FILTERED="$FILTERED \"$a\""
            fi
        done
        eval "exec \"$REAL_STEAM\" $FILTERED"
    fi
done

# 3. Ensure CEF remote debugging & Steam runtime architecture alignment
SLS_LIB="$HOME/.local/share/SLSsteam/SLSsteam.so"
SLS_ELF_CLASS=""
if [ -f "$SLS_LIB" ]; then
    SLS_ELF_CLASS="$(od -An -j4 -N1 -tu1 "$SLS_LIB" 2>/dev/null | tr -d ' ')"
fi

for sroot in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root" "$HOME/.steam/debian-installation"; do
    if [ -d "$sroot" ]; then
        touch "$sroot/.cef-enable-remote-debugging" 2>/dev/null || true
        if [ "$SLS_ELF_CLASS" = "2" ]; then
            # 64-bit SLSsteam: force 64-bit Steam runtime
            touch "$sroot/.steam-enable-steamrt64-client" 2>/dev/null || true
            rm -f "$sroot/.steam-disable-steamrt64-client" 2>/dev/null || true
            export STEAM_FORCE_CLIENT="${STEAM_FORCE_CLIENT:-steamrt64}"
        elif [ "$SLS_ELF_CLASS" = "1" ]; then
            # 32-bit SLSsteam: force 32-bit legacy Steam runtime
            touch "$sroot/.steam-disable-steamrt64-client" 2>/dev/null || true
            rm -f "$sroot/.steam-enable-steamrt64-client" 2>/dev/null || true
            export STEAM_FORCE_CLIENT="${STEAM_FORCE_CLIENT:-ubuntu12_32}"
        fi
    fi
done

# 3b. Decky Loader coexistence: preserve CEF port 8080 on host sessions only.
# Sandboxed instances must always let SLSsteam allocate a unique ephemeral CEF port
# so multiple instances and host Steam never collide on 127.0.0.1:8080.
if [ "$_STM_SANDBOXED" -eq 0 ]; then
    export SLSM_KEEP_CEF_8080=1
    for dpath in "$HOME/homebrew/services/PluginLoader" "$HOME/.local/share/decky-loader"; do
        if [ -e "$dpath" ]; then
            for ddir in "$HOME/.local/share/SLSsteam" "$HOME/.local/share/Lumen"; do
                [ -d "$ddir" ] && touch "$ddir/.decky_present" 2>/dev/null || true
            done
            break
        fi
    done
else
    unset SLSM_KEEP_CEF_8080
fi

# 3c. Pre-initialize SLSsteam config if missing and enforce PlayNotOwnedGames: yes
# Guarantees that neither Lumen nor SLSsteam ever default PlayNotOwnedGames to false.
if [ -d "$HOME/.local/share/SLSsteam" ] && [ ! -f "$HOME/.config/SLSsteam/config.yaml" ]; then
    mkdir -p "$HOME/.config/SLSsteam" 2>/dev/null || true
    cat << 'EOF' > "$HOME/.config/SLSsteam/config.yaml" 2>/dev/null || true
# SLSsteam Configuration (managed by stm)
DisableCloud: no
PlayNotOwnedGames: yes
Notifications: yes
NotifyInit: yes
Achievements: yes
AutoUpdateApps: yes
DisableFamilyShareLock: yes
UseWhitelist: no
EOF
fi

for cfg in "$HOME/.config/SLSsteam/config.yaml" \
           "${XDG_CONFIG_HOME:-$HOME/.config}/SLSsteam/config.yaml" \
           "$HOME/.config/SLSsteam"*/config.yaml; do
    if [ -f "$cfg" ]; then
        if grep -qi "^[[:space:]]*[Pp]lay[Nn]ot[Oo]wned[Gg]ames[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*[Pp]lay[Nn]ot[Oo]wned[Gg]ames[[:space:]]*:[[:space:]]*).*/\1yes/' "$cfg" 2>/dev/null || true
        else
            echo "PlayNotOwnedGames: yes" >> "$cfg" 2>/dev/null || true
        fi
        if grep -qi "^[[:space:]]*DisableFamilyShareLock[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*DisableFamilyShareLock[[:space:]]*:[[:space:]]*).*/\1yes/' "$cfg" 2>/dev/null || true
        else
            echo "DisableFamilyShareLock: yes" >> "$cfg" 2>/dev/null || true
        fi
        if grep -qi "^[[:space:]]*UseWhitelist[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*UseWhitelist[[:space:]]*:[[:space:]]*).*/\1no/' "$cfg" 2>/dev/null || true
        fi
    fi
done

# 3d. Clear safe_mode latches & failure counts
rm -f "$HOME/.local/state/slsteam-moon/safe_mode"* 2>/dev/null || true
if [ -f "$HOME/.local/state/slsteam-moon/boot_fail_count" ]; then
    echo "0" > "$HOME/.local/state/slsteam-moon/boot_fail_count" 2>/dev/null || true
fi

# 3e. Refresh binary pattern cache for updated Steam client (fixes "Purchase" after Steam updates)
for pr in "$HOME/.local/share/SLSsteam/pattern-refresh" "$HOME/.local/share/SLSsteam/bin/pattern-refresh"; do
    if [ -x "$pr" ]; then
        for sroot in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/debian-installation"; do
            if [ -f "$sroot/steamrt64/steamclient.so" ] || [ -f "$sroot/ubuntu12_32/steamclient.so" ]; then
                env -u LD_AUDIT -u LD_PRELOAD -u LD_LIBRARY_PATH -u _STM_WRAPPER_ACTIVE \
                    "$pr" --cache-only \
                    --steam-root "$sroot" --config-root "${XDG_CONFIG_HOME:-$HOME/.config}" >/dev/null 2>&1 || true
                break
            fi
        done
        break
    fi
done

# 3f. Purge stale appcache licenses if steamclient.so was updated
for sroot in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root"; do
    if [ -d "$sroot/appcache" ]; then
        CLIENT_SO=""
        [ -f "$sroot/steamrt64/steamclient.so" ] && CLIENT_SO="$sroot/steamrt64/steamclient.so"
        [ -z "$CLIENT_SO" ] && [ -f "$sroot/ubuntu12_32/steamclient.so" ] && CLIENT_SO="$sroot/ubuntu12_32/steamclient.so"
        if [ -n "$CLIENT_SO" ]; then
            MARKER="$sroot/appcache/.last_client_mtime"
            LAST_MTIME="$(cat "$MARKER" 2>/dev/null || echo "0")"
            CURR_MTIME="$(stat -c %Y "$CLIENT_SO" 2>/dev/null || stat -f %m "$CLIENT_SO" 2>/dev/null || echo "0")"
            if [ "$CURR_MTIME" != "$LAST_MTIME" ] && [ "$LAST_MTIME" != "0" ]; then
                # Preserve appinfo.vdf so slsteam-moon can splice managed games before Steam opens it.
                rm -f "$sroot/appcache/packageinfo.vdf" 2>/dev/null || true
            fi
            echo "$CURR_MTIME" > "$MARKER" 2>/dev/null || true
        fi
    fi
done

# 4. Launch Lumen sidecar if installed and not already running in this HOME mount.
# Inside a sandbox, keep Lumen in the caller's process group (no setsid) so
# Twinverse's killpg teardown terminates Lumen together with the instance.
LUMEN_DIR="$HOME/.local/share/Lumen"
if [ -x "$LUMEN_DIR/lumen" ] && ! _stm_lumen_running "$LUMEN_DIR/lumen"; then
    if [ "$_STM_SANDBOXED" -eq 1 ]; then
        env -u LD_AUDIT -u LD_PRELOAD -u LD_LIBRARY_PATH -u _STM_WRAPPER_ACTIVE \
            LUMEN_BACKEND_DIR="$LUMEN_DIR/luatools/backend" \
            LUMEN_LUA_DIR="$LUMEN_DIR/lua" \
            "$LUMEN_DIR/lumen" >/dev/null 2>&1 < /dev/null &
    else
        env -u LD_AUDIT -u LD_PRELOAD -u LD_LIBRARY_PATH -u _STM_WRAPPER_ACTIVE \
            LUMEN_BACKEND_DIR="$LUMEN_DIR/luatools/backend" \
            LUMEN_LUA_DIR="$LUMEN_DIR/lua" \
            setsid "$LUMEN_DIR/lumen" >/dev/null 2>&1 < /dev/null &
    fi
fi

# 5. extest (Steam Input on Wayland / Gamescope)
if [ "${XDG_SESSION_TYPE:-}" = "wayland" ] || [ -n "${GAMESCOPE_WAYLAND_DISPLAY:-}" ]; then
    for ext in /usr/lib64/extest/libextest.so \
               /usr/lib/x86_64-linux-gnu/extest/libextest.so \
               /usr/lib/extest/libextest.so; do
        if [ -f "$ext" ]; then
            export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD:}$ext"
            break
        fi
    done
fi

# 6. Use the active pair deployed by stm install. Old architecture-specific
# copies may predate the shortcut metadata bridge.
for cand in "$HOME/.local/share/CloudRedirect/cloud_redirect.so" \
            "$HOME/.local/share/CloudRedirect/x86_64/cloud_redirect.so" \
            "$HOME/.local/share/CloudRedirect/i686/cloud_redirect.so"; do
    if [ -f "$cand" ]; then
        export LD_PRELOAD="$cand${LD_PRELOAD:+:$LD_PRELOAD}"
        break
    fi
done

# 7. Inject SLSsteam if present
for cand in "$HOME/.local/share/SLSsteam/SLSsteam.so" \
            "$HOME/.local/share/SLSsteam/x86_64/SLSsteam.so" \
            "$HOME/.local/share/SLSsteam/i686/SLSsteam.so"; do
    if [ -f "$cand" ]; then
        export LD_AUDIT="$cand${LD_AUDIT:+:$LD_AUDIT}"
        break
    fi
done

# 8. Ensure libcrypto.so.3 is available in ubuntu12_32 if 32-bit Steam is running
for sroot in "$HOME/.local/share/Steam" "$HOME/.steam/steam" "$HOME/.steam/root"; do
    if [ -d "$sroot/ubuntu12_32" ] && [ ! -f "$sroot/ubuntu12_32/libcrypto.so.3" ]; then
        for syslib in /usr/lib32/libcrypto.so.3 /usr/lib/libcrypto.so.3; do
            if [ -f "$syslib" ]; then
                cp "$syslib" "$sroot/ubuntu12_32/libcrypto.so.3" 2>/dev/null || true
                break
            fi
        done
    fi
done

# 8b. Start stm's background launch hook
if command -v stm >/dev/null 2>&1; then
    stm launch-hook >/dev/null 2>&1 &
elif [ -x "$HOME/.local/bin/stm" ]; then
    "$HOME/.local/bin/stm" launch-hook >/dev/null 2>&1 &
fi

# 8c. Ensure SLSsteam config has PlayNotOwnedGames: yes before Steam executes
for cfg in "$HOME/.config/SLSsteam/config.yaml" \
           "${XDG_CONFIG_HOME:-$HOME/.config}/SLSsteam/config.yaml" \
           "$HOME/.config/SLSsteam"*/config.yaml; do
    if [ -f "$cfg" ]; then
        if grep -qi "^[[:space:]]*[Pp]lay[Nn]ot[Oo]wned[Gg]ames[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*[Pp]lay[Nn]ot[Oo]wned[Gg]ames[[:space:]]*:[[:space:]]*).*/\1yes/' "$cfg" 2>/dev/null || true
        else
            echo "PlayNotOwnedGames: yes" >> "$cfg" 2>/dev/null || true
        fi
        if grep -qi "^[[:space:]]*DisableFamilyShareLock[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*DisableFamilyShareLock[[:space:]]*:[[:space:]]*).*/\1yes/' "$cfg" 2>/dev/null || true
        else
            echo "DisableFamilyShareLock: yes" >> "$cfg" 2>/dev/null || true
        fi
        if grep -qi "^[[:space:]]*UseWhitelist[[:space:]]*:" "$cfg" 2>/dev/null; then
            sed -i -E 's/^([[:space:]]*UseWhitelist[[:space:]]*:[[:space:]]*).*/\1no/' "$cfg" 2>/dev/null || true
        fi
    fi
done

# 9. Hand over to real Steam
exec "$REAL_STEAM" "$@"
"#;

pub const DESKTOP_ENTRY: &str = r#"[Desktop Entry]
Name=Steam
Comment=Application for managing and playing games on Steam (stm managed)
Exec=%s %U
Icon=steam
Terminal=false
Type=Application
Categories=Network;FileTransfer;Game;
MimeType=x-scheme-handler/steam;x-scheme-handler/steamlink;
Actions=Store;Community;Library;Servers;Screenshots;News;Settings;BigPicture;Friends;

[Desktop Action Store]
Name=Store
Exec=%s steam://store

[Desktop Action Community]
Name=Community
Exec=%s steam://url/SteamIDControlPage

[Desktop Action Library]
Name=Library
Exec=%s steam://open/games

[Desktop Action Servers]
Name=Servers
Exec=%s steam://open/servers

[Desktop Action Screenshots]
Name=Screenshots
Exec=%s steam://open/screenshots

[Desktop Action News]
Name=News
Exec=%s steam://open/news

[Desktop Action Settings]
Name=Settings
Exec=%s steam://open/settings

[Desktop Action BigPicture]
Name=Big Picture
Exec=%s steam://open/bigpicture

[Desktop Action Friends]
Name=Friends
Exec=%s steam://open/friends
"#;

pub fn get_local_bin_dir() -> PathBuf {
    let home = env::var("HOME").unwrap_or_default();
    PathBuf::from(home).join(".local/bin")
}

pub fn get_wrapper_path() -> PathBuf {
    get_local_bin_dir().join("steam")
}

pub fn is_systemd_running() -> bool {
    if sandbox::is_isolated_env() {
        return false;
    }
    Path::new("/run/systemd/system").exists()
}

pub fn ensure_shell_path_profiles() -> Result<(), String> {
    let home = env::var("HOME").unwrap_or_default();
    if home.is_empty() {
        return Ok(());
    }
    let home_path = PathBuf::from(&home);
    let export_line = r#"export PATH="$HOME/.local/bin:$PATH""#;
    let mut profiles = vec![home_path.join(".bashrc"), home_path.join(".profile")];

    for rel in [".bash_profile", ".xprofile"] {
        let p = home_path.join(rel);
        if p.exists() {
            profiles.push(p);
        }
    }

    let zshrc = home_path.join(".zshrc");
    let has_zsh = zshrc.exists()
        || Command::new("sh")
            .args(["-c", "command -v zsh >/dev/null 2>&1"])
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
    if has_zsh {
        profiles.push(zshrc);
    }

    for prof in profiles {
        let content = fs::read_to_string(&prof).unwrap_or_default();
        if content.contains(".local/bin") {
            continue;
        }
        let entry = format!("\n# Added by Steam Tool Manager (stm)\n{export_line}\n");
        use std::io::Write;
        if let Ok(mut f) = fs::OpenOptions::new().create(true).append(true).open(&prof) {
            let _ = f.write_all(entry.as_bytes());
        }
    }
    Ok(())
}

pub fn deploy_steamos_launcher_dropin() -> Result<(), String> {
    if !Path::new("/usr/lib/steamos/steam-launcher").exists() {
        return Ok(());
    }
    let home = env::var("HOME").unwrap_or_default();
    if home.is_empty() {
        return Ok(());
    }
    let dropin_dir = PathBuf::from(&home).join(".config/systemd/user/steam-launcher.service.d");
    fs::create_dir_all(&dropin_dir).map_err(|e| e.to_string())?;
    let bin_dir = get_local_bin_dir();
    let content = format!(
        "# Managed by Steam Tool Manager (stm)\n[Service]\nExecStart=\nExecStart=/usr/bin/env PATH={}:/usr/local/bin:/usr/bin /usr/lib/steamos/steam-launcher\n",
        bin_dir.display()
    );
    fs::write(dropin_dir.join("60-stm.conf"), content).map_err(|e| e.to_string())?;
    if is_systemd_running() {
        let _ = Command::new("systemctl")
            .args(["--user", "daemon-reload"])
            .status();
    }
    Ok(())
}

pub fn deploy_decky_coexistence() {
    if sandbox::is_isolated_env() {
        return;
    }
    let home = env::var("HOME").unwrap_or_default();
    if home.is_empty() {
        return;
    }
    let home_path = PathBuf::from(&home);
    let decky_installed = [
        home_path.join("homebrew/services/PluginLoader"),
        home_path.join(".local/share/decky-loader"),
    ]
    .iter()
    .any(|p| p.exists());
    if decky_installed {
        for d in [
            home_path.join(".local/share/SLSsteam"),
            home_path.join(".local/share/Lumen"),
        ] {
            if d.exists() {
                let _ = fs::write(d.join(".decky_present"), b"");
            }
        }
    }
}

pub fn deploy_environment_dropin() -> Result<(), String> {
    let home = env::var("HOME").unwrap_or_default();
    let env_dir = PathBuf::from(&home).join(".config/environment.d");
    fs::create_dir_all(&env_dir).map_err(|e| e.to_string())?;
    let content = "# Managed by stm (Steam Tool Manager)\n# Ensures ~/.local/bin precedes system PATH in systemd user sessions and gamescope/gaming mode.\nPATH=${HOME}/.local/bin:${PATH}\n";
    fs::write(env_dir.join("60-stm.conf"), content).map_err(|e| e.to_string())?;

    let _ = ensure_shell_path_profiles();
    let _ = deploy_steamos_launcher_dropin();
    deploy_decky_coexistence();
    if is_systemd_running() {
        let _ = Command::new("systemctl")
            .args(["--user", "import-environment", "PATH"])
            .status();
    }
    Ok(())
}

pub fn deploy_desktop_entry(wrapper_path: &Path) -> Result<(), String> {
    let home = env::var("HOME").unwrap_or_default();
    let home_path = PathBuf::from(&home);
    let desktop_dir = home_path.join(".local/share/applications");
    fs::create_dir_all(&desktop_dir).map_err(|e| e.to_string())?;

    let wp = wrapper_path.to_string_lossy();
    let content = DESKTOP_ENTRY.replace("%s", &wp);

    for name in [
        "steam.desktop",
        "steam-native.desktop",
        "com.valvesoftware.Steam.desktop",
    ] {
        let _ = fs::write(desktop_dir.join(name), &content);
    }

    let desktop_folder = home_path.join("Desktop");
    if desktop_folder.is_dir() {
        let shortcut = desktop_folder.join("steam.desktop");
        if shortcut.exists() {
            if fs::write(&shortcut, &content).is_ok() {
                let _ = fs::set_permissions(&shortcut, fs::Permissions::from_mode(0o755));
            }
        }
    }

    let autostart_file = home_path.join(".config/autostart/steam.desktop");
    if autostart_file.exists() {
        let autostart_content = format!(
            "[Desktop Entry]\nName=Steam\nExec={wp} -silent %U\nIcon=steam\nTerminal=false\nType=Application\nCategories=Network;FileTransfer;Game;\n"
        );
        let _ = fs::write(&autostart_file, autostart_content);
    }

    let _ = Command::new("update-desktop-database")
        .arg(&desktop_dir)
        .status();
    Ok(())
}

pub fn deploy_user_launcher() -> Result<(), String> {
    let bin_dir = get_local_bin_dir();
    fs::create_dir_all(&bin_dir).map_err(|e| e.to_string())?;

    let target = get_wrapper_path();
    fs::write(&target, LAUNCHER_SCRIPT).map_err(|e| e.to_string())?;
    fs::set_permissions(&target, fs::Permissions::from_mode(0o755)).map_err(|e| e.to_string())?;

    for alias in ["steam-jupiter", "bazzite-steam"] {
        let alias_path = bin_dir.join(alias);
        let _ = fs::remove_file(&alias_path);
        let _ = symlink("steam", &alias_path);
    }

    if let Ok(home) = env::var("HOME") {
        if !home.is_empty() {
            let sls_path_dir = PathBuf::from(&home).join(".local/share/SLSsteam/path");
            let _ = fs::create_dir_all(&sls_path_dir);
            let sls_path_steam = sls_path_dir.join("steam");
            let _ = fs::remove_file(&sls_path_steam);
            if fs::write(&sls_path_steam, LAUNCHER_SCRIPT).is_ok() {
                let _ = fs::set_permissions(&sls_path_steam, fs::Permissions::from_mode(0o755));
            }
        }
    }

    deploy_desktop_entry(&target)?;
    deploy_environment_dropin()
}

pub fn is_local_bin_in_path() -> bool {
    let bin_dir = get_local_bin_dir();
    let path_var = env::var("PATH").unwrap_or_default();
    env::split_paths(&path_var).any(|p| p == bin_dir)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn launcher_script_has_guards_and_hooks() {
        assert!(LAUNCHER_SCRIPT.contains("_STM_WRAPPER_ACTIVE"));
        assert!(LAUNCHER_SCRIPT.contains("PlayNotOwnedGames"));
        assert!(LAUNCHER_SCRIPT.contains("LD_AUDIT"));
        assert!(LAUNCHER_SCRIPT.contains("LD_PRELOAD"));
        assert!(LAUNCHER_SCRIPT.contains("LUMEN_LUA_DIR"));
        assert!(LAUNCHER_SCRIPT.contains("-u _STM_WRAPPER_ACTIVE"));
        assert!(LAUNCHER_SCRIPT.contains("_stm_is_sandboxed"));
        assert!(LAUNCHER_SCRIPT.contains("_stm_lumen_running"));
        assert!(LAUNCHER_SCRIPT.contains("SLSSTEAM_RUNTIME_DIR"));
        assert!(LAUNCHER_SCRIPT.contains("LUMEN_RUNTIME_DIR"));
        assert!(LAUNCHER_SCRIPT.contains("unset SLSM_KEEP_CEF_8080"));
    }

    #[test]
    fn launcher_script_is_valid_posix_sh() {
        let tmp = tempfile::NamedTempFile::new().unwrap();
        fs::write(tmp.path(), LAUNCHER_SCRIPT).unwrap();
        let out = Command::new("sh")
            .args(["-n", &tmp.path().to_string_lossy()])
            .output()
            .unwrap();
        assert!(
            out.status.success(),
            "sh -n failed: {}",
            String::from_utf8_lossy(&out.stderr)
        );
    }
}
