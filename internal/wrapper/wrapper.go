package wrapper

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

const LauncherScript = `#!/bin/sh
# ==============================================================================
#  Steam Universal Wrapper (Managed by stm)
#  Auto-detects 64-bit vs 32-bit client at runtime.
#  Safe for terminal, window managers (i3, Sway, Hyprland), dmenu, rofi & desktop.
# ==============================================================================

SELF="$(readlink -f "$0" 2>/dev/null || echo "$0")"

# 0a. Check for CLI command confusion (e.g. user ran 'steam purge' instead of 'stm purge')
case "${1:-}" in
    purge|doctor|fix|install|update|rollback|snapshot|status|cheevo|launch-hook)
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

# 3b. Decky Loader coexistence: preserve CEF port 8080 across child namespaces
export SLSM_KEEP_CEF_8080=1
for dpath in "$HOME/homebrew/services/PluginLoader" "$HOME/.local/share/decky-loader"; do
    if [ -e "$dpath" ]; then
        for ddir in "$HOME/.local/share/SLSsteam" "$HOME/.local/share/Lumen"; do
            [ -d "$ddir" ] && touch "$ddir/.decky_present" 2>/dev/null || true
        done
        break
    fi
done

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
                env -u LD_AUDIT -u LD_PRELOAD -u LD_LIBRARY_PATH \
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

# 4. Launch Lumen sidecar detached if installed and not running
LUMEN_DIR="$HOME/.local/share/Lumen"
if [ -x "$LUMEN_DIR/lumen" ] && ! pgrep -u "$(id -u)" -xf "$LUMEN_DIR/lumen" >/dev/null 2>&1; then
    env -u LD_AUDIT -u LD_PRELOAD -u LD_LIBRARY_PATH \
        LUMEN_BACKEND_DIR="$LUMEN_DIR/luatools/backend" \
        LUMEN_LUA_DIR="$LUMEN_DIR/lua" \
        setsid "$LUMEN_DIR/lumen" >/dev/null 2>&1 < /dev/null &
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

# 6. Inject CloudRedirect if present
for cand in "$HOME/.local/share/CloudRedirect/x86_64/cloud_redirect.so" \
            "$HOME/.local/share/CloudRedirect/i686/cloud_redirect.so" \
            "$HOME/.local/share/CloudRedirect/cloud_redirect.so"; do
    if [ -f "$cand" ]; then
        export LD_PRELOAD="$cand${LD_PRELOAD:+:$LD_PRELOAD}"
        break
    fi
done

# 7. Inject SLSsteam if present
for cand in "$HOME/.local/share/SLSsteam/x86_64/SLSsteam.so" \
            "$HOME/.local/share/SLSsteam/i686/SLSsteam.so" \
            "$HOME/.local/share/SLSsteam/SLSsteam.so"; do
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

# 8b. Background launch hook & notifications (Managed by stm)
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
`

const DesktopEntry = `[Desktop Entry]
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
`

func GetLocalBinDir() string {
	home := os.Getenv("HOME")
	return filepath.Join(home, ".local/bin")
}

func GetWrapperPath() string {
	return filepath.Join(GetLocalBinDir(), "steam")
}

// EnsureShellPathProfiles ensures ~/.local/bin is present in shell startup profiles (~/.bashrc, ~/.profile, ~/.zshrc)
func EnsureShellPathProfiles() error {
	home := os.Getenv("HOME")
	if home == "" {
		return nil
	}

	exportLine := `export PATH="$HOME/.local/bin:$PATH"`
	profiles := []string{
		filepath.Join(home, ".bashrc"),
		filepath.Join(home, ".profile"),
	}

	for _, cand := range []string{
		filepath.Join(home, ".bash_profile"),
		filepath.Join(home, ".xprofile"),
	} {
		if _, err := os.Stat(cand); err == nil {
			profiles = append(profiles, cand)
		}
	}

	zshrc := filepath.Join(home, ".zshrc")
	if _, err := os.Stat(zshrc); err == nil || exec.Command("command", "-v", "zsh").Run() == nil {
		profiles = append(profiles, zshrc)
	}

	for _, prof := range profiles {
		data, err := os.ReadFile(prof)
		if err != nil && !os.IsNotExist(err) {
			continue
		}
		content := string(data)
		if strings.Contains(content, ".local/bin") {
			continue
		}

		entry := fmt.Sprintf("\n# Added by Steam Tool Manager (stm)\n%s\n", exportLine)
		f, err := os.OpenFile(prof, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0644)
		if err == nil {
			_, _ = f.WriteString(entry)
			_ = f.Close()
		}
	}
	return nil
}

// IsSystemdRunning checks if systemd is active as init (PID 1).
func IsSystemdRunning() bool {
	_, err := os.Stat("/run/systemd/system")
	return err == nil
}

// DeploySteamOSLauncherDropin creates systemd user override for SteamOS steam-launcher.service
func DeploySteamOSLauncherDropin() error {
	// Only deploy on SteamOS environments where /usr/lib/steamos/steam-launcher exists
	if _, err := os.Stat("/usr/lib/steamos/steam-launcher"); err != nil {
		return nil
	}

	home := os.Getenv("HOME")
	if home == "" {
		return nil
	}

	dropinDir := filepath.Join(home, ".config/systemd/user/steam-launcher.service.d")
	if err := os.MkdirAll(dropinDir, 0755); err != nil {
		return err
	}

	binDir := GetLocalBinDir()
	content := fmt.Sprintf("# Managed by Steam Tool Manager (stm)\n[Service]\nExecStart=\nExecStart=/usr/bin/env PATH=%s:/usr/local/bin:/usr/bin /usr/lib/steamos/steam-launcher\n", binDir)
	dropinFile := filepath.Join(dropinDir, "60-stm.conf")
	if err := os.WriteFile(dropinFile, []byte(content), 0644); err != nil {
		return err
	}

	if IsSystemdRunning() {
		_ = exec.Command("systemctl", "--user", "daemon-reload").Run()
	}
	return nil
}

// DeployDeckyCoexistence creates .decky_present markers if Decky Loader is installed
func DeployDeckyCoexistence() {
	home := os.Getenv("HOME")
	if home == "" {
		return
	}
	deckyInstalled := false
	for _, p := range []string{
		filepath.Join(home, "homebrew/services/PluginLoader"),
		filepath.Join(home, ".local/share/decky-loader"),
	} {
		if _, err := os.Stat(p); err == nil {
			deckyInstalled = true
			break
		}
	}
	if deckyInstalled {
		for _, d := range []string{
			filepath.Join(home, ".local/share/SLSsteam"),
			filepath.Join(home, ".local/share/Lumen"),
		} {
			if _, err := os.Stat(d); err == nil {
				_ = os.WriteFile(filepath.Join(d, ".decky_present"), []byte(""), 0644)
			}
		}
	}
}

func DeployEnvironmentDropin() error {
	home := os.Getenv("HOME")
	envDir := filepath.Join(home, ".config/environment.d")
	if err := os.MkdirAll(envDir, 0755); err != nil {
		return err
	}

	dropin := filepath.Join(envDir, "60-stm.conf")
	content := "# Managed by stm (Steam Tool Manager)\n# Ensures ~/.local/bin precedes system PATH in systemd user sessions and gamescope/gaming mode.\nPATH=${HOME}/.local/bin:${PATH}\n"
	if err := os.WriteFile(dropin, []byte(content), 0644); err != nil {
		return err
	}

	_ = EnsureShellPathProfiles()
	_ = DeploySteamOSLauncherDropin()
	DeployDeckyCoexistence()
	if IsSystemdRunning() {
		_ = exec.Command("systemctl", "--user", "import-environment", "PATH").Run()
	}
	return nil
}

func DeployUserLauncher() error {
	binDir := GetLocalBinDir()
	if err := os.MkdirAll(binDir, 0755); err != nil {
		return err
	}

	target := GetWrapperPath()
	if err := os.WriteFile(target, []byte(LauncherScript), 0755); err != nil {
		return err
	}

	// Deploy handheld / gaming mode aliases
	for _, alias := range []string{"steam-jupiter", "bazzite-steam"} {
		aliasPath := filepath.Join(binDir, alias)
		_ = os.Remove(aliasPath)
		_ = os.Symlink("steam", aliasPath)
	}

	// Deploy SLSsteam system launcher shim interop file ($HOME/.local/share/SLSsteam/path/steam)
	// Must be a regular file with 0755 (not a symlink) to pass slsm_wrapper_trusted in /usr/bin/steam
	home := os.Getenv("HOME")
	if home != "" {
		slsPathDir := filepath.Join(home, ".local/share/SLSsteam/path")
		_ = os.MkdirAll(slsPathDir, 0755)
		slsPathSteam := filepath.Join(slsPathDir, "steam")
		_ = os.Remove(slsPathSteam)
		_ = os.WriteFile(slsPathSteam, []byte(LauncherScript), 0755)
	}

	if err := DeployDesktopEntry(target); err != nil {
		return err
	}

	return DeployEnvironmentDropin()
}

func DeployDesktopEntry(wrapperPath string) error {
	home := os.Getenv("HOME")
	desktopDir := filepath.Join(home, ".local/share/applications")
	if err := os.MkdirAll(desktopDir, 0755); err != nil {
		return err
	}

	content := strings.ReplaceAll(DesktopEntry, "%s", wrapperPath)

	for _, name := range []string{"steam.desktop", "steam-native.desktop", "com.valvesoftware.Steam.desktop"} {
		targetFile := filepath.Join(desktopDir, name)
		_ = os.WriteFile(targetFile, []byte(content), 0644)
	}

	// Update ~/Desktop/steam.desktop if Desktop folder exists
	desktopFolder := filepath.Join(home, "Desktop")
	if fi, err := os.Stat(desktopFolder); err == nil && fi.IsDir() {
		deskShortcut := filepath.Join(desktopFolder, "steam.desktop")
		if _, err := os.Stat(deskShortcut); err == nil {
			_ = os.WriteFile(deskShortcut, []byte(content), 0755)
		}
	}

	// Update ~/.config/autostart/steam.desktop if it exists
	autostartFile := filepath.Join(home, ".config/autostart/steam.desktop")
	if _, err := os.Stat(autostartFile); err == nil {
		autostartContent := fmt.Sprintf("[Desktop Entry]\nName=Steam\nExec=%s -silent %%U\nIcon=steam\nTerminal=false\nType=Application\nCategories=Network;FileTransfer;Game;\n", wrapperPath)
		_ = os.WriteFile(autostartFile, []byte(autostartContent), 0644)
	}

	_ = exec.Command("update-desktop-database", desktopDir).Run()
	return nil
}

func IsLocalBinInPath() bool {
	binDir := GetLocalBinDir()
	paths := filepath.SplitList(os.Getenv("PATH"))
	for _, p := range paths {
		if filepath.Clean(p) == filepath.Clean(binDir) {
			return true
		}
	}
	return false
}
