package purge

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"

	"stm/internal/config"
	"stm/internal/steam"
	"stm/internal/ui"
	"stm/internal/wrapper"
)

// Purge completely removes all SLSsteam, Lumen, CloudRedirect, and stm modifications,
// restoring Steam to a completely vanilla, stock state.
func DoPurge() error {
	ui.Header("Stock Steam Restoration (Purge)")

	// 1. Terminate Steam & sidecars
	ui.Info("Terminating running Steam and Lumen instances...")
	steam.KillSteam()

	home := os.Getenv("HOME")

	// 2. Remove User Launcher Wrapper & Handheld Aliases & Desktop Entry
	wPath := wrapper.GetWrapperPath()
	binDir := wrapper.GetLocalBinDir()
	for _, f := range []string{wPath, filepath.Join(binDir, "steam-jupiter"), filepath.Join(binDir, "bazzite-steam")} {
		if _, err := os.Lstat(f); err == nil {
			ui.Info(fmt.Sprintf("Removing launcher/alias: %s", f))
			_ = os.Remove(f)
		}
	}

	// Remove environment drop-in, SteamOS launcher drop-in, and desktop files
	envConf := filepath.Join(home, ".config/environment.d/60-stm.conf")
	if _, err := os.Stat(envConf); err == nil {
		ui.Info(fmt.Sprintf("Removing environment drop-in: %s", envConf))
		_ = os.Remove(envConf)
	}

	steamosDropin := filepath.Join(home, ".config/systemd/user/steam-launcher.service.d/60-stm.conf")
	if _, err := os.Stat(steamosDropin); err == nil {
		ui.Info(fmt.Sprintf("Removing SteamOS launcher drop-in: %s", steamosDropin))
		_ = os.Remove(steamosDropin)
		_ = os.Remove(filepath.Dir(steamosDropin))
	}

	for _, df := range []string{
		filepath.Join(home, ".local/share/applications/steam.desktop"),
		filepath.Join(home, ".config/autostart/steam.desktop"),
		filepath.Join(home, "Desktop/steam.desktop"),
	} {
		if data, err := os.ReadFile(df); err == nil {
			if strings.Contains(string(data), "stm managed") || strings.Contains(string(data), ".local/bin/steam") || strings.Contains(string(data), "SLSsteam") {
				ui.Info(fmt.Sprintf("Removing desktop entry: %s", df))
				_ = os.Remove(df)
				_ = exec.Command("update-desktop-database", filepath.Dir(df)).Run()
			}
		}
	}

	// Disable and remove any SLSsteam systemd guardian units (if systemd is active)
	if wrapper.IsSystemdRunning() {
		_ = exec.Command("systemctl", "--user", "disable", "--now", "slsteam-desktop-guardian.timer", "slsteam-desktop-guardian.path", "slsteam-desktop-guardian.service").Run()
	}
	userUnitDir := filepath.Join(home, ".config/systemd/user")
	for _, u := range []string{"slsteam-desktop-guardian.service", "slsteam-desktop-guardian.path", "slsteam-desktop-guardian.timer"} {
		_ = os.Remove(filepath.Join(userUnitDir, u))
	}
	if wrapper.IsSystemdRunning() {
		_ = exec.Command("systemctl", "--user", "daemon-reload").Run()
	}

	// 3. Remove runtime and component directories
	dirsToRemove := []string{
		filepath.Join(home, ".local/share/SLSsteam"),
		filepath.Join(home, ".local/share/Lumen"),
		filepath.Join(home, ".local/share/CloudRedirect"),
		filepath.Join(home, ".local/state/slsteam-moon"),
		filepath.Join(home, ".config/SLSsteam"),
		filepath.Join(home, ".config/CloudRedirect"),
	}

	for _, d := range dirsToRemove {
		if _, err := os.Stat(d); err == nil {
			ui.Info(fmt.Sprintf("Deleting %s", d))
			_ = os.RemoveAll(d)
		}
	}

	// 4. Restore Steam root directory files
	sdir, err := steam.FindSteamDir()
	if err == nil && sdir != "" {
		ui.Info("Restoring permissions on Steam package folder...")
		_ = steam.UnlockPackageDir(sdir)

		for _, cfg := range []string{"Steam.cfg", "steam.cfg"} {
			cfgPath := filepath.Join(sdir, cfg)
			if _, err := os.Stat(cfgPath); err == nil {
				ui.Info(fmt.Sprintf("Removing update-blocker %s", cfgPath))
				_ = os.Remove(cfgPath)
			}
		}

		for _, r := range []string{filepath.Join(home, ".steam/steam"), filepath.Join(home, ".local/share/Steam")} {
			_ = os.Remove(filepath.Join(r, "Steam.cfg"))
			_ = os.Remove(filepath.Join(r, "steam.cfg"))
			_ = os.Remove(filepath.Join(r, ".cef-enable-remote-debugging"))
			_ = os.Remove(filepath.Join(r, ".steam-enable-steamrt64-client"))
		}
	}

	// 5. Check if /usr/bin/steam was an old slsteam-moon system shim
	if realSteam, err := steam.FindRealSteamBinary(""); err == nil {
		ui.Info(fmt.Sprintf("Distro Steam binary found: %s", realSteam))
	}

	// 6. Reset state
	state, _ := config.LoadState()
	state.ActiveArch = "unmanaged"
	_ = config.SaveState(state)

	ui.Footer()

	fmt.Printf(" %s✔%s  %s%sStock Steam successfully restored!%s\n", ui.Green, ui.Reset, ui.Bold, ui.Green, ui.Reset)
	fmt.Printf("    %sAll shims, sidecars, and environment modifications have been removed.%s\n\n", ui.Subtext, ui.Reset)
	return nil
}
