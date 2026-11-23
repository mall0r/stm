package doctor

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"

	"stm/internal/cheevo"
	"stm/internal/steam"
	"stm/internal/ui"
	"stm/internal/wrapper"
)

func RunDoctor() int {
	ui.Header("System Diagnostics & Health Check")
	issues := 0
	home := os.Getenv("HOME")

	sdir, err := steam.FindSteamDir()
	if err == nil {
		ui.Pass(fmt.Sprintf("%sSteam Root Directory:%s %s%s%s", ui.Bold, ui.Reset, ui.Sky, sdir, ui.Reset))
	} else {
		ui.Fail("Steam root directory could not be located!")
		issues++
	}

	cefFound := false
	if sdir != "" {
		pkgDir := filepath.Join(sdir, "package")
		testFile := filepath.Join(pkgDir, ".stm_test_write")
		if err := os.WriteFile(testFile, []byte(""), 0644); err == nil {
			_ = os.Remove(testFile)
			ui.Pass(fmt.Sprintf("%sPackage Directory:%s Writable (updates permitted)", ui.Bold, ui.Reset))
		} else {
			ui.Warn(fmt.Sprintf("%sPackage Directory:%s Read-only (locked by Steam.cfg/rollback)", ui.Bold, ui.Reset))
			fmt.Printf("        %s→ Run 'stm fix' to unlock package folder.%s\n", ui.Subtext, ui.Reset)
			issues++
		}

		if steam.HasBlockingSteamCfg(sdir) {
			ui.Warn(fmt.Sprintf("%sSteam Client Updates:%s Inhibited by steam.cfg (may cause SteamOS updater error 40)", ui.Bold, ui.Reset))
			fmt.Printf("        %s→ Run 'stm fix' to remove update inhibitors.%s\n", ui.Subtext, ui.Reset)
			issues++
		} else {
			ui.Pass(fmt.Sprintf("%sSteam.cfg:%s Clean (no update inhibitors)", ui.Bold, ui.Reset))
		}

		for _, cand := range []string{sdir, filepath.Join(home, ".steam/steam"), filepath.Join(home, ".steam/debian-installation")} {
			if _, err := os.Stat(filepath.Join(cand, ".cef-enable-remote-debugging")); err == nil {
				cefFound = true
				break
			}
		}
		if cefFound {
			ui.Pass(fmt.Sprintf("%sCEF Remote Debugging:%s Marker present (.cef-enable-remote-debugging)", ui.Bold, ui.Reset))
		} else {
			ui.Warn(fmt.Sprintf("%sCEF Remote Debugging:%s Marker MISSING", ui.Bold, ui.Reset))
			fmt.Printf("        %s→ Lumen cannot inject until this marker exists. Run 'stm fix'.%s\n", ui.Subtext, ui.Reset)
			issues++
		}
	}

	if steam.IsSteamRunning() {
		if !steam.IsSteamWebHelperRunning() {
			ui.Info(fmt.Sprintf("%sCEF Remote Debugger:%s steamwebhelper initializing / not running (port probe skipped)", ui.Bold, ui.Reset))
		} else {
			isOpen, port := steam.CheckCEFPort()
			if isOpen {
				ui.Pass(fmt.Sprintf("%sCEF Debug Port (%d):%s OPEN & Responding (CDP Active)", ui.Bold, port, ui.Reset))
			} else {
				if cefFound {
					ui.Warn(fmt.Sprintf("%sCEF Debug Port (%d):%s Not responding yet (restart Steam via 'stm launch' to bind)", ui.Bold, port, ui.Reset))
					fmt.Printf("        %s→ Steam was launched before CEF debugging was active or is still starting. Restart Steam.%s\n", ui.Subtext, ui.Reset)
				} else {
					ui.Warn(fmt.Sprintf("%sCEF Debug Port (%d):%s CLOSED or blocked", ui.Bold, port, ui.Reset))
					issues++
				}
			}
		}
	} else {
		ui.Info(fmt.Sprintf("%sSteam Process:%s Not running (CEF port probe skipped)", ui.Bold, ui.Reset))
	}

	targetArch := steam.DetectSteamArch(sdir)

	audit := filepath.Join(home, ".local/share/SLSsteam/SLSsteam.so")
	if fi, err := os.Stat(audit); err == nil && !fi.IsDir() {
		arch, err := steam.DetectElfClass(audit)
		if err == nil {
			if (targetArch == "x86_64" && arch == 32) || (targetArch == "i686" && arch == 64) {
				ui.Warn(fmt.Sprintf("%sSLSsteam Hook:%s Architecture mismatch (ELF %d-bit on %s Steam)", ui.Bold, ui.Reset, arch, targetArch))
				fmt.Printf("        %s→ Run 'stm fix' to install the matching %s architecture.%s\n", ui.Subtext, targetArch, ui.Reset)
				issues++
			} else {
				ui.Pass(fmt.Sprintf("%sSLSsteam Hook:%s Installed (ELF %d-bit)", ui.Bold, ui.Reset, arch))
			}
		} else {
			ui.Warn(fmt.Sprintf("%sSLSsteam Hook:%s Installed but ELF class unknown", ui.Bold, ui.Reset))
		}
	} else {
		ui.Warn(fmt.Sprintf("%sSLSsteam Hook:%s Not installed", ui.Bold, ui.Reset))
	}

	if failed, reason := steam.CheckSLSsteamLogFailure(home); failed {
		ui.Warn(fmt.Sprintf("%sSLSsteam Runtime Log:%s Hook aborted on last launch (%s)", ui.Bold, ui.Reset, reason))
		fmt.Printf("        %s→ Run 'stm install' to rebuild/redeploy matching hooks and refresh patterns.%s\n", ui.Subtext, ui.Reset)
		issues++
	}

	for _, pr := range []string{
		filepath.Join(home, ".local/share/SLSsteam/pattern-refresh"),
		filepath.Join(home, ".local/share/SLSsteam/bin/pattern-refresh"),
	} {
		if fi, err := os.Stat(pr); err == nil && (fi.Mode()&0111 != 0) {
			ui.Pass(fmt.Sprintf("%sBinary Pattern Refresh:%s Present (auto-resolves updated Steam signatures)", ui.Bold, ui.Reset))
			break
		}
	}

	stateDir := filepath.Join(home, ".local/state/slsteam-moon")
	if _, err := os.Stat(filepath.Join(stateDir, "safe_mode")); err == nil {
		ui.Warn(fmt.Sprintf("%sSLSsteam Safe Mode:%s Active (hooks disabled due to boot latch!)", ui.Bold, ui.Reset))
		fmt.Printf("        %s→ Run 'stm fix' to clear safe mode latch.%s\n", ui.Subtext, ui.Reset)
		issues++
	}

	crSo := filepath.Join(home, ".local/share/CloudRedirect/cloud_redirect.so")
	if fi, err := os.Stat(crSo); err == nil && !fi.IsDir() {
		arch, err := steam.DetectElfClass(crSo)
		if err == nil {
			if (targetArch == "x86_64" && arch == 32) || (targetArch == "i686" && arch == 64) {
				ui.Warn(fmt.Sprintf("%sCloudRedirect Hook:%s Architecture mismatch (ELF %d-bit on %s Steam - Cloud Saves hidden!)", ui.Bold, ui.Reset, arch, targetArch))
				fmt.Printf("        %s→ Run 'stm fix' to install the matching %s CloudRedirect hook.%s\n", ui.Subtext, targetArch, ui.Reset)
				issues++
			} else {
				ui.Pass(fmt.Sprintf("%sCloudRedirect Hook:%s Installed (ELF %d-bit cloud sync)", ui.Bold, ui.Reset, arch))
			}
		} else {
			ui.Pass(fmt.Sprintf("%sCloudRedirect Hook:%s Installed", ui.Bold, ui.Reset))
		}
	} else {
		ui.Info(fmt.Sprintf("%sCloudRedirect Hook:%s Not installed", ui.Bold, ui.Reset))
	}

	lumenBin := filepath.Join(home, ".local/share/Lumen/lumen")
	if fi, err := os.Stat(lumenBin); err == nil && (fi.Mode()&0111 != 0) {
		ui.Pass(fmt.Sprintf("%sLumen Runtime:%s Present & Executable", ui.Bold, ui.Reset))
	} else {
		ui.Warn(fmt.Sprintf("%sLumen Runtime:%s Missing or not executable", ui.Bold, ui.Reset))
		issues++
	}

	pluginJSON := filepath.Join(home, ".local/share/Lumen/luatools/plugin.json")
	if _, err := os.Stat(pluginJSON); err == nil {
		ui.Pass(fmt.Sprintf("%sLuaTools Plugin:%s Present", ui.Bold, ui.Reset))
	} else {
		ui.Warn(fmt.Sprintf("%sLuaTools Plugin:%s Missing (~/.local/share/Lumen/luatools)", ui.Bold, ui.Reset))
		issues++
	}

	wrapperBin := wrapper.GetWrapperPath()
	if fi, err := os.Stat(wrapperBin); err == nil && (fi.Mode()&0111 != 0) {
		ui.Pass(fmt.Sprintf("%sUniversal Launcher:%s Installed at %s%s%s", ui.Bold, ui.Reset, ui.Sky, wrapperBin, ui.Reset))
	} else {
		ui.Warn(fmt.Sprintf("%sUniversal Launcher:%s Not deployed in ~/.local/bin/steam", ui.Bold, ui.Reset))
		issues++
	}

	if wrapper.IsLocalBinInPath() {
		ui.Pass(fmt.Sprintf("%sPATH Precedence:%s %s is present in $PATH", ui.Bold, ui.Reset, wrapper.GetLocalBinDir()))
	} else {
		ui.Warn(fmt.Sprintf("%sPATH Precedence:%s %s is NOT in your $PATH!", ui.Bold, ui.Reset, wrapper.GetLocalBinDir()))
		fmt.Printf("        %s→ Add 'export PATH=\"$HOME/.local/bin:$PATH\"' to your ~/.bashrc or ~/.zshrc%s\n", ui.Subtext, ui.Reset)
	}

	cfgPaths := []string{filepath.Join(home, ".config/SLSsteam/config.yaml")}
	if xdg := os.Getenv("XDG_CONFIG_HOME"); xdg != "" {
		cfgPaths = append(cfgPaths, filepath.Join(xdg, "SLSsteam/config.yaml"))
	}
	foundCfg := false
	playEnabled := false
	whitelistEnabled := false
	for _, cp := range cfgPaths {
		if data, err := os.ReadFile(cp); err == nil {
			foundCfg = true
			rePlay := regexp.MustCompile(`(?mi)^[ \t]*PlayNotOwnedGames[ \t]*:[ \t]*(yes|true|1)`)
			if rePlay.MatchString(string(data)) {
				playEnabled = true
			}
			reWhitelist := regexp.MustCompile(`(?mi)^[ \t]*UseWhitelist[ \t]*:[ \t]*(yes|true|1)`)
			if reWhitelist.MatchString(string(data)) {
				whitelistEnabled = true
			}
		}
	}

	if !foundCfg {
		ui.Warn(fmt.Sprintf("%sSLSsteam Config:%s Missing (~/.config/SLSsteam/config.yaml)", ui.Bold, ui.Reset))
		issues++
	} else if playEnabled {
		ui.Pass(fmt.Sprintf("%sGaming Mode (GamepadUI):%s PlayNotOwnedGames enabled (Play button active)", ui.Bold, ui.Reset))
	} else {
		ui.Warn(fmt.Sprintf("%sGaming Mode (GamepadUI):%s PlayNotOwnedGames NOT enabled! (Purchase appears instead of Play)", ui.Bold, ui.Reset))
		fmt.Printf("        %s→ Run 'stm fix' to enable PlayNotOwnedGames in SLSsteam config.%s\n", ui.Subtext, ui.Reset)
		issues++
	}

	if whitelistEnabled {
		ui.Warn(fmt.Sprintf("%sSLSsteam Whitelist:%s Enabled (unwhitelisted games will show 'Purchase')", ui.Bold, ui.Reset))
		fmt.Printf("        %s→ Run 'stm fix' to disable whitelist and unlock all games.%s\n", ui.Subtext, ui.Reset)
		issues++
	}

	// Check Lumen slsconfig.lua if Lumen is installed
	lumenSLSLua := filepath.Join(home, ".local/share/Lumen/lua/slsconfig.lua")
	if data, err := os.ReadFile(lumenSLSLua); err == nil {
		s := string(data)
		rePlayDefaultFalse := regexp.MustCompile(`(?s)\{\s*key\s*=\s*"PlayNotOwnedGames"[^}]*default\s*=\s*false`)
		if rePlayDefaultFalse.MatchString(s) {
			ui.Warn(fmt.Sprintf("%sLumen SLSConfig:%s PlayNotOwnedGames defaults to false (may revert Play button)", ui.Bold, ui.Reset))
			fmt.Printf("        %s→ Run 'stm fix' to patch Lumen slsconfig schema.%s\n", ui.Subtext, ui.Reset)
			issues++
		}
	}

	envDropin := filepath.Join(home, ".config/environment.d/60-stm.conf")
	if _, err := os.Stat(envDropin); err == nil {
		ui.Pass(fmt.Sprintf("%sSession Environment:%s ~/.config/environment.d/60-stm.conf present (Gamescope/systemd support)", ui.Bold, ui.Reset))
	} else {
		ui.Warn(fmt.Sprintf("%sSession Environment:%s 60-stm.conf missing (Gaming Mode sessions may bypass ~/.local/bin)", ui.Bold, ui.Reset))
		fmt.Printf("        %s→ Run 'stm fix' to deploy session environment dropin.%s\n", ui.Subtext, ui.Reset)
		issues++
	}

	// SteamOS launcher service drop-in check
	if _, err := os.Stat("/usr/lib/steamos/steam-launcher"); err == nil {
		steamosDropin := filepath.Join(home, ".config/systemd/user/steam-launcher.service.d/60-stm.conf")
		if _, err := os.Stat(steamosDropin); err == nil {
			ui.Pass(fmt.Sprintf("%sSteamOS Launcher Override:%s Active (prevents Gaming Mode bypass)", ui.Bold, ui.Reset))
		} else {
			ui.Warn(fmt.Sprintf("%sSteamOS Launcher Override:%s Missing (~/.config/systemd/user/steam-launcher.service.d/60-stm.conf)", ui.Bold, ui.Reset))
			fmt.Printf("        %s→ Run 'stm fix' to ensure SteamOS Gaming Mode uses stm.%s\n", ui.Subtext, ui.Reset)
			issues++
		}
	}

	// Decky Loader coexistence check
	deckyPresent := false
	for _, p := range []string{
		filepath.Join(home, "homebrew/services/PluginLoader"),
		filepath.Join(home, ".local/share/decky-loader"),
	} {
		if _, err := os.Stat(p); err == nil {
			deckyPresent = true
			break
		}
	}
	if deckyPresent {
		markerFound := false
		for _, d := range []string{
			filepath.Join(home, ".local/share/SLSsteam/.decky_present"),
			filepath.Join(home, ".local/share/Lumen/.decky_present"),
		} {
			if _, err := os.Stat(d); err == nil {
				markerFound = true
				break
			}
		}
		if markerFound {
			ui.Pass(fmt.Sprintf("%sDecky Coexistence:%s Configured (.decky_present active)", ui.Bold, ui.Reset))
		} else {
			ui.Warn(fmt.Sprintf("%sDecky Coexistence:%s Marker missing (run 'stm fix' to configure)", ui.Bold, ui.Reset))
			issues++
		}
	}

	// Library inject 64-bit /usr/lib32 check
	libInject := filepath.Join(home, ".local/share/SLSsteam/library-inject.so")
	if fi, err := os.Stat(libInject); err == nil && !fi.IsDir() {
		if arch, err := steam.DetectElfClass(libInject); err == nil && arch == 64 {
			if data, err := os.ReadFile(libInject); err == nil && strings.Contains(string(data), "/usr/lib32") {
				ui.Warn(fmt.Sprintf("%sLibrary Inject Hook:%s 64-bit binary references /usr/lib32 (may crash child desktop processes)", ui.Bold, ui.Reset))
				issues++
			}
		}
	}

	slsSo := filepath.Join(home, ".local/share/SLSsteam/SLSsteam.so")
	if arch, err := steam.DetectElfClass(slsSo); err == nil {
		sdir, _ := steam.FindSteamDir()
		if sdir != "" {
			if arch == 64 {
				if _, err := os.Stat(filepath.Join(sdir, ".steam-disable-steamrt64-client")); err == nil {
					ui.Warn(fmt.Sprintf("%sArchitecture Alignment:%s 64-bit hooks installed but Steam 64-bit is disabled (.steam-disable-steamrt64-client)!", ui.Bold, ui.Reset))
					fmt.Printf("        %s→ Run 'stm fix' to align Steam runtime with 64-bit hooks.%s\n", ui.Subtext, ui.Reset)
					issues++
				} else {
					ui.Pass(fmt.Sprintf("%sArchitecture Alignment:%s 64-bit hooks aligned with 64-bit Steam client runtime", ui.Bold, ui.Reset))
				}
			} else if arch == 32 {
				if _, err := os.Stat(filepath.Join(sdir, ".steam-enable-steamrt64-client")); err == nil {
					ui.Warn(fmt.Sprintf("%sArchitecture Alignment:%s 32-bit hooks installed but Steam 64-bit is enabled (.steam-enable-steamrt64-client)!", ui.Bold, ui.Reset))
					fmt.Printf("        %s→ Run 'stm fix' to align Steam runtime with 32-bit hooks.%s\n", ui.Subtext, ui.Reset)
					issues++
				} else {
					ui.Pass(fmt.Sprintf("%sArchitecture Alignment:%s 32-bit hooks aligned with 32-bit Steam client runtime", ui.Bold, ui.Reset))
				}
			}
		}
	}

	// Achievement schema health check across installed games
	if sdir != "" {
		if appIDs, err := cheevo.FindInstalledAppIDs(sdir); err == nil && len(appIDs) > 0 {
			statsDir := filepath.Join(sdir, "appcache/stats")
			missingCount := 0
			for _, appID := range appIDs {
				schemaPath := filepath.Join(statsDir, fmt.Sprintf("UserGameStatsSchema_%d.bin", appID))
				if _, err := os.Stat(schemaPath); os.IsNotExist(err) {
					missingCount++
				}
			}
			if missingCount > 0 {
				ui.Info(fmt.Sprintf("%sAchievement Schemas:%s %d of %d installed game(s) missing local schema (run 'stm cheevo' to generate)", ui.Bold, ui.Reset, missingCount, len(appIDs)))
			} else {
				ui.Pass(fmt.Sprintf("%sAchievement Schemas:%s Up-to-date across installed library (%d games)", ui.Bold, ui.Reset, len(appIDs)))
			}
		}
	}

	ui.Footer()

	if issues == 0 {
		fmt.Printf(" %s✔%s  %s%sAll diagnostic checks passed! Your Steam installation is healthy.%s\n\n", ui.Green, ui.Reset, ui.Bold, ui.Green, ui.Reset)
	} else {
		fmt.Printf(" %s!%s  %sDoctor detected %d potential issue(s). Run 'stm fix' to auto-repair.%s\n\n", ui.Yellow, ui.Reset, ui.Yellow, issues, ui.Reset)
	}
	return issues
}
