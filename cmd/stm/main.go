package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"

	"stm/internal/cheevo"
	"stm/internal/completion"
	"stm/internal/config"
	"stm/internal/credits"
	"stm/internal/doctor"
	"stm/internal/install"
	"stm/internal/launchhook"
	"stm/internal/proton"
	"stm/internal/purge"
	"stm/internal/report"
	"stm/internal/steam"
	"stm/internal/ui"
	"stm/internal/updater"
	"stm/internal/wrapper"
)

const (
	Version = "2.0.0"
)

func printHelp() {
	ui.PrintBanner(Version)
	fmt.Printf(" %sUSAGE%s\n", ui.Bold, ui.Reset)
	fmt.Printf("   %sstm%s %s<command>%s %s[flags]%s\n\n", ui.Cyan, ui.Reset, ui.Mauve, ui.Reset, ui.Subtext, ui.Reset)

	fmt.Printf(" %sCOMMANDS%s\n", ui.Bold, ui.Reset)
	commands := [][2]string{
		{"doctor", "Run diagnostic checks on Steam, CEF debug port & ELF architecture"},
		{"install", "Auto-detect architecture & deploy SLSsteam, CloudRedirect, Lumen"},
		{"channel", "View or switch release channel (stable vs edge/bleeding)"},
		{"cheevo", "Generate achievement schemas & stats (powered by SLS-AH by niwia)"},
		{"proton", "Proton auto-fix: WINEDLLOVERRIDES & UE4/5 shipping redirects"},
		{"report", "Generate diagnostic support bundle for troubleshooting"},
		{"logs", "View sanitized recent SLSsteam hooks log tail"},
		{"update", "Check for and install stm binary updates"},
		{"fix", "Auto-repair permissions, clear lockouts & restore CEF debug flags"},
		{"status", "Display active architecture, snapshot status & launcher state"},
		{"launch", "Launch Steam via managed universal wrapper (starts Lumen sidecar)"},
		{"snapshot", "Create an instant backup snapshot of current hooks and configs"},
		{"rollback", "Restore previous working snapshot in 1 second"},
		{"purge", "Completely remove all hooks, shims & restore vanilla stock Steam"},
		{"completion", "Generate shell completion script (bash, zsh, fish)"},
		{"credits", "Display upstream authors, research projects & community testers"},
		{"version", "Display stm CLI version and curated manifest metadata"},
		{"help", "Show this help screen"},
	}

	for _, c := range commands {
		fmt.Printf("   %s%-12s%s %s%s%s\n", ui.Cyan, c[0], ui.Reset, ui.Subtext, c[1], ui.Reset)
	}

	fmt.Printf("\n %sEXAMPLES%s\n", ui.Bold, ui.Reset)
	fmt.Printf("   %s$ stm doctor%s         %s# Inspect current environment health%s\n", ui.Muted, ui.Reset, ui.Subtext, ui.Reset)
	fmt.Printf("   %s$ stm install%s        %s# Auto-detect architecture & setup everything%s\n", ui.Muted, ui.Reset, ui.Subtext, ui.Reset)
	fmt.Printf("   %s$ stm launch%s         %s# Start Steam with Lumen & hooks active%s\n", ui.Muted, ui.Reset, ui.Subtext, ui.Reset)
	fmt.Printf("   %s$ stm rollback%s       %s# Revert to previous snapshot if anything goes wrong%s\n\n", ui.Muted, ui.Reset, ui.Subtext, ui.Reset)
}

func printVersion() {
	ui.PrintBanner(Version)
	ch := config.GetActiveChannel()
	m := config.FetchLatestManifest(ch)
	if m != nil {
		chLabel := ch
		if chLabel == "edge" || chLabel == "bleeding" {
			chLabel = fmt.Sprintf("%sedge (bleeding-edge)%s", ui.Mauve, ui.Reset)
		} else {
			chLabel = fmt.Sprintf("%sstable%s", ui.Green, ui.Reset)
		}
		fmt.Printf("   %sCurated Manifest:%s %s (schema v%s, channel: %s, updated %s)\n\n", ui.Bold, ui.Reset, m.Name, m.SchemaVersion, chLabel, m.UpdatedAt)
	}
}

func showStatus() {
	ui.Header("Steam Tool Manager Status")
	ch := config.GetActiveChannel()
	if ch == "edge" || ch == "bleeding" {
		ui.Row("Release Channel", fmt.Sprintf("%sedge%s (bleeding-edge updates)", ui.Mauve, ui.Reset))
	} else {
		ui.Row("Release Channel", fmt.Sprintf("%sstable%s", ui.Green, ui.Reset))
	}

	if repoDir := config.FindLocalRepoDir(); repoDir != "" {
		ui.Row("Local Repository", fmt.Sprintf("%s%s%s (unified local components)", ui.Sky, repoDir, ui.Reset))
	}

	state, err := config.LoadState()
	if err != nil || state.ActiveArch == "" || state.ActiveArch == "unmanaged" {
		ui.Row("Status", "Not Installed (Stock Steam or Unmanaged)")
	} else {
		ui.Row("Architecture", fmt.Sprintf("%s%s%s (installed %s)", ui.Green, state.ActiveArch, ui.Reset, state.InstalledAt))
	}

	snapDir := config.GetSnapshotDir()
	latestSnap := filepath.Join(snapDir, "latest")
	if fi, err := os.Stat(latestSnap); err == nil && fi.IsDir() {
		real, _ := filepath.EvalSymlinks(latestSnap)
		ui.Row("Latest Snapshot", filepath.Base(real))
	} else {
		ui.Row("Latest Snapshot", "None")
	}

	wPath := wrapper.GetWrapperPath()
	if _, err := os.Stat(wPath); err == nil {
		ui.Row("Universal Wrapper", fmt.Sprintf("%sActive%s (%s)", ui.Green, ui.Reset, wPath))
	} else {
		ui.Row("Universal Wrapper", fmt.Sprintf("%sNot Deployed%s", ui.Yellow, ui.Reset))
	}

	if wrapper.IsLocalBinInPath() {
		ui.Row("PATH Precedence", fmt.Sprintf("%sOK%s (~/.local/bin is in $PATH)", ui.Green, ui.Reset))
	} else {
		ui.Row("PATH Precedence", fmt.Sprintf("%sWARNING%s (~/.local/bin missing from $PATH)", ui.Yellow, ui.Reset))
	}

	ui.Footer()
	fmt.Printf("  %sRun 'stm doctor' for detailed diagnostic health checks.%s\n\n", ui.Subtext, ui.Reset)
}

func main() {
	if len(os.Args) < 2 {
		printHelp()
		os.Exit(0)
	}

	cmd := os.Args[1]
	args := os.Args[2:]

	switch cmd {
	case "doctor", "doc", "check":
		issues := doctor.RunDoctor()
		if issues > 0 {
			os.Exit(1)
		}

	case "fix", "repair":
		ui.Header("System Repair & Self-Healing")
		ui.Info("Unlocking package folders, clearing locks and ensuring CEF flags...")
		if err := install.FixEnvironment(); err != nil {
			ui.Fail(fmt.Sprintf("Error during repair: %v", err))
			os.Exit(1)
		}
		ui.Footer()
		ui.Pass("Environment repaired successfully! Run 'stm doctor' to verify.")
		fmt.Println()

	case "channel", "ch":
		if len(args) == 0 {
			ch := config.GetActiveChannel()
			ui.Header("Release Channel")
			if ch == "edge" || ch == "bleeding" {
				ui.Row("Active Channel", fmt.Sprintf("%sedge%s (bleeding-edge)", ui.Mauve, ui.Reset))
				fmt.Printf("\n  %sTo switch to stable: stm channel stable%s\n\n", ui.Subtext, ui.Reset)
			} else {
				ui.Row("Active Channel", fmt.Sprintf("%sstable%s", ui.Green, ui.Reset))
				fmt.Printf("\n  %sTo switch to bleeding-edge: stm channel edge%s\n\n", ui.Subtext, ui.Reset)
			}
			ui.Footer()
		} else {
			targetCh := strings.ToLower(args[0])
			if targetCh == "edge" || targetCh == "bleeding" {
				if err := config.SetActiveChannel("edge"); err != nil {
					ui.Fail(fmt.Sprintf("Failed to set channel: %v", err))
					os.Exit(1)
				}
				ui.Pass(fmt.Sprintf("Switched to %sedge%s (bleeding-edge) channel!", ui.Mauve, ui.Reset))
				fmt.Printf("     %sRun 'stm install' or 'stm update' to apply the latest edge components.%s\n\n", ui.Subtext, ui.Reset)
			} else if targetCh == "stable" {
				if err := config.SetActiveChannel("stable"); err != nil {
					ui.Fail(fmt.Sprintf("Failed to set channel: %v", err))
					os.Exit(1)
				}
				ui.Pass(fmt.Sprintf("Switched to %sstable%s channel!", ui.Green, ui.Reset))
				fmt.Printf("     %sRun 'stm install' to align with stable curated components.%s\n\n", ui.Subtext, ui.Reset)
			} else {
				ui.Fail(fmt.Sprintf("Unknown channel '%s'. Choose 'stable' or 'edge'.", args[0]))
				os.Exit(1)
			}
		}

	case "install":
		forceArch := ""
		for _, a := range args {
			switch a {
			case "--64", "64", "x86_64":
				forceArch = "x86_64"
			case "--32", "32", "i686":
				forceArch = "i686"
			case "--edge", "-e", "edge", "--bleeding", "bleeding":
				_ = config.SetActiveChannel("edge")
			case "--stable", "stable":
				_ = config.SetActiveChannel("stable")
			}
		}
		if err := install.Install(forceArch, Version); err != nil {
			ui.Fail(fmt.Sprintf("Install failed: %v", err))
			os.Exit(1)
		}
		ui.Pass("Steam environment configured and ready!")
		fmt.Printf("     %sYou can now launch Steam via 'stm launch' or from your application menu.%s\n\n", ui.Subtext, ui.Reset)
		credits.PrintCredits()

	case "update", "upgrade":
		for _, a := range args {
			if a == "--edge" || a == "-e" || a == "edge" || a == "--bleeding" || a == "bleeding" {
				_ = config.SetActiveChannel("edge")
			} else if a == "--stable" || a == "stable" {
				_ = config.SetActiveChannel("stable")
			}
		}
		if err := updater.RunUpdateCommand(Version); err != nil {
			os.Exit(1)
		}
		_ = install.FixEnvironment()

	case "status":
		showStatus()

	case "snapshot", "backup":
		ui.Header("Creating Safety Snapshot")
		id, err := install.CreateSnapshot()
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to create snapshot: %v", err))
			os.Exit(1)
		}
		ui.Footer()
		ui.Pass(fmt.Sprintf("Snapshot created: %s%s%s", ui.Bold, id, ui.Reset))
		fmt.Println()

	case "rollback", "restore":
		ui.Header("Snapshot Rollback")
		ui.Info("Restoring previous hooks, sidecars, and configs...")
		if err := install.Rollback(); err != nil {
			ui.Fail(fmt.Sprintf("Rollback failed: %v", err))
			os.Exit(1)
		}
		ui.Footer()
		ui.Pass("Successfully restored previous working snapshot!")
		fmt.Println()

	case "launch":
		wPath := wrapper.GetWrapperPath()
		if _, err := os.Stat(wPath); os.IsNotExist(err) {
			_ = wrapper.DeployUserLauncher()
		}
		launchCmd := exec.Command(wPath, args...)
		launchCmd.Stdin = os.Stdin
		launchCmd.Stdout = os.Stdout
		launchCmd.Stderr = os.Stderr
		if err := launchCmd.Run(); err != nil {
			os.Exit(1)
		}

	case "cheevo", "achievements", "achievement":
		runCheevoCommand(args)

	case "proton", "wine":
		runProtonCommand(args)

	case "report", "troubleshoot", "support":
		runReportCommand(args)

	case "logs", "log":
		runLogsCommand(args)

	case "completion", "autocomplete":
		runCompletionCommand(args)

	case "credits", "credit", "authors", "thanks":
		credits.PrintCredits()

	case "launch-hook", "on-launch":
		launchhook.RunLaunchHook(Version)

	case "purge", "uninstall":
		if err := purge.DoPurge(); err != nil {
			ui.Fail(fmt.Sprintf("Purge failed: %v", err))
			os.Exit(1)
		}

	case "version", "-v", "--version":
		printVersion()

	case "help", "-h", "--help":
		printHelp()

	default:
		ui.Fail(fmt.Sprintf("Unknown command: %s", cmd))
		printHelp()
		os.Exit(1)
	}
}

func runCheevoCommand(args []string) {
	if len(args) > 0 && (args[0] == "set-key" || args[0] == "key") {
		if len(args) < 2 || strings.TrimSpace(args[1]) == "" {
			ui.Fail("Usage: stm cheevo set-key <API_KEY>")
			os.Exit(1)
		}
		key := strings.TrimSpace(args[1])
		if err := config.SetSteamAPIKey(key); err != nil {
			ui.Fail(fmt.Sprintf("Failed to save Steam API key: %v", err))
			os.Exit(1)
		}
		ui.Pass("Steam Web API key saved successfully!")
		fmt.Printf("     %sKey persisted in ~/.local/share/stm/state.json%s\n\n", ui.Subtext, ui.Reset)
		return
	}

	apiKey := config.GetSteamAPIKey()
	appID := 0
	lang := "english"
	force := false

	for i := 0; i < len(args); i++ {
		a := args[i]
		if strings.HasPrefix(a, "--key=") {
			apiKey = strings.TrimPrefix(a, "--key=")
		} else if strings.HasPrefix(a, "--api-key=") {
			apiKey = strings.TrimPrefix(a, "--api-key=")
		} else if (a == "--key" || a == "--api-key") && i+1 < len(args) {
			apiKey = args[i+1]
			i++
		} else if strings.HasPrefix(a, "--lang=") {
			lang = strings.TrimPrefix(a, "--lang=")
		} else if a == "--lang" && i+1 < len(args) {
			lang = args[i+1]
			i++
		} else if a == "--force" || a == "-f" {
			force = true
		} else if id, err := strconv.Atoi(a); err == nil && id > 0 {
			appID = id
		}
	}

	if apiKey == "" {
		ui.Header("Steam Achievement Schema Generator")
		ui.Warn("A free Steam Web API key is required to query achievement definitions.")
		fmt.Printf("        %s→ Get your free key at:%s %shttps://steamcommunity.com/dev/apikey%s\n", ui.Subtext, ui.Reset, ui.Sky, ui.Reset)
		fmt.Printf("        %s→ Save it using:%s %sstm cheevo set-key <YOUR_API_KEY>%s\n", ui.Subtext, ui.Reset, ui.Bold, ui.Reset)
		fmt.Printf("        %s→ Or run with:%s   %sstm cheevo --api-key=<KEY>%s\n\n", ui.Subtext, ui.Reset, ui.Bold, ui.Reset)
		os.Exit(1)
	}

	sdir, err := steam.FindSteamDir()
	if err != nil || sdir == "" {
		ui.Fail("Could not locate Steam installation directory!")
		os.Exit(1)
	}

	if appID > 0 {
		ui.Header(fmt.Sprintf("Generating Achievement Schema (AppID %d)", appID))
		ui.Info("Using SLS-AH schema generation algorithms (credit: niwia/SLSah)")
		res, err := cheevo.GenerateForApp(nil, sdir, apiKey, appID, lang, force)
		if err != nil {
			ui.Fail(fmt.Sprintf("Achievement generation failed: %v", err))
			os.Exit(1)
		}
		ui.Footer()
		if res.Skipped {
			ui.Pass(fmt.Sprintf("AppID %d schema is already up-to-date (use --force to overwrite)", appID))
		} else {
			ui.Pass(fmt.Sprintf("Generated %d achievement(s) for %s (%d)", res.AchievementCount, res.GameName, appID))
			fmt.Printf("     %sSchema written to appcache/stats/UserGameStatsSchema_%d.bin%s\n", ui.Subtext, appID, ui.Reset)
			if res.StatsWrittenCount > 0 {
				fmt.Printf("     %sCreated %d user stat tracking file(s)%s\n", ui.Subtext, res.StatsWrittenCount, ui.Reset)
			}
		}
		fmt.Println()
	} else {
		ui.Header("Batch Generating Achievement Schemas")
		ui.Info("Using SLS-AH schema generation algorithms (credit: niwia/SLSah)")
		ui.Info("Scanning libraryfolders.vdf for installed games...")
		results, err := cheevo.GenerateForAllInstalled(nil, sdir, apiKey, lang, force)
		if err != nil {
			ui.Fail(fmt.Sprintf("Batch generation failed: %v", err))
			os.Exit(1)
		}
		ui.Footer()
		generatedCount := 0
		skippedCount := 0
		for _, res := range results {
			if res.Skipped {
				skippedCount++
				fmt.Printf("  ●  AppID %d: already up-to-date\n", res.AppID)
			} else {
				generatedCount++
				fmt.Printf("  ✔  %s (%d): %d achievements generated\n", res.GameName, res.AppID, res.AchievementCount)
			}
		}
		fmt.Println()
		ui.Pass(fmt.Sprintf("Processed %d game(s): %d generated, %d up-to-date", len(results), generatedCount, skippedCount))
		fmt.Printf("     %sRestart Steam ('stm launch') to reload achievement caches.%s\n\n", ui.Subtext, ui.Reset)
	}
}

func runProtonCommand(args []string) {
	if len(args) == 0 || args[0] == "help" || args[0] == "--help" || args[0] == "-h" {
		ui.Header("Proton & Wine Launch Subsystem")
		fmt.Printf("   %sstm proton scan <appid>%s                  Scan game for proxy DLLs & UE4/5 binaries\n", ui.Cyan, ui.Reset)
		fmt.Printf("   %sstm proton fix <appid>%s                   Auto-apply WINEDLLOVERRIDES & UE5 shipping redirect\n", ui.Cyan, ui.Reset)
		fmt.Printf("   %sstm proton fix-all%s                       Auto-scan & fix ALL installed games across all libraries\n", ui.Cyan, ui.Reset)
		fmt.Printf("   %sstm proton exe <appid> [rel-path|--reset]%s   Set or clear custom redirect executable\n", ui.Cyan, ui.Reset)
		fmt.Printf("   %sstm proton override <appid> <dll>%s          Add or remove a WINEDLLOVERRIDES entry\n\n", ui.Cyan, ui.Reset)
		ui.Footer()
		return
	}

	sub := strings.ToLower(args[0])
	subArgs := args[1:]

	sdir, err := steam.FindSteamDir()
	if err != nil || sdir == "" {
		ui.Fail("Could not locate Steam installation directory.")
		os.Exit(1)
	}

	switch sub {
	case "fix-all":
		ui.Header("Proton Auto-Fix: All Installed Games")
		ui.Info("Scanning library folders for installed games...")
		summaries, scanned, err := proton.AutoFixAllApps(sdir)
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to scan installed games: %v", err))
			os.Exit(1)
		}
		if len(summaries) == 0 {
			ui.Pass(fmt.Sprintf("Scanned %d installed game(s). All proxy DLLs and executables are already configured!", scanned))
		} else {
			for _, s := range summaries {
				ui.Pass(fmt.Sprintf("AppID %d: %s", s.AppID, strings.Join(s.Added, ", ")))
			}
			fmt.Println()
			ui.Pass(fmt.Sprintf("Successfully applied Proton fixes to %d of %d game(s)!", len(summaries), scanned))
		}
		ui.Footer()

	case "scan", "check", "inspect":
		if len(subArgs) == 0 {
			ui.Fail("Usage: stm proton scan <appid>")
			os.Exit(1)
		}
		appID, err := strconv.Atoi(subArgs[0])
		if err != nil || appID <= 0 {
			ui.Fail(fmt.Sprintf("Invalid AppID: %s", subArgs[0]))
			os.Exit(1)
		}
		installDir, err := proton.FindGameInstallDir(sdir, appID)
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to locate game install directory: %v", err))
			os.Exit(1)
		}
		ui.Header(fmt.Sprintf("Proton Diagnostics: AppID %d", appID))
		ui.Row("Install Dir", installDir)
		info := proton.ScanProtonInfo(installDir, "")
		if len(info.Executables) > 0 {
			ui.Row("Candidate .exes", strings.Join(info.Executables, ", "))
		}
		if info.SuggestedExe != "" {
			ui.Row("Suggested Executable", fmt.Sprintf("%s%s%s (UE4/5 shipping binary)", ui.Green, info.SuggestedExe, ui.Reset))
		}
		if len(info.DetectedDLLs) > 0 {
			var dllStems []string
			for _, d := range info.DetectedDLLs {
				dllStems = append(dllStems, fmt.Sprintf("%s (%s)", d.Name, d.RelDir))
			}
			ui.Row("Detected Proxy DLLs", strings.Join(dllStems, ", "))
		}
		if len(info.MissingOverrides) > 0 {
			ui.Row("Missing Overrides", fmt.Sprintf("%s%s%s", ui.Yellow, strings.Join(info.MissingOverrides, ", "), ui.Reset))
			ui.Warn("Proton loads these DLLs as built-in by default; WINEDLLOVERRIDES required!")
		} else {
			ui.Pass("All detected proxy DLLs configured properly.")
		}
		ui.Footer()

	case "fix", "autofix", "repair":
		if len(subArgs) > 0 && (subArgs[0] == "--all" || subArgs[0] == "all") {
			runProtonCommand([]string{"fix-all"})
			return
		}
		if len(subArgs) == 0 {
			ui.Fail("Usage: stm proton fix <appid> (or 'stm proton fix-all')")
			os.Exit(1)
		}
		appID, err := strconv.Atoi(subArgs[0])
		if err != nil || appID <= 0 {
			ui.Fail(fmt.Sprintf("Invalid AppID: %s", subArgs[0]))
			os.Exit(1)
		}
		ui.Header(fmt.Sprintf("Applying Proton Fixes: AppID %d", appID))
		info, added, err := proton.AutoFixApp(sdir, appID)
		if err != nil {
			ui.Fail(fmt.Sprintf("AutoFix failed: %v", err))
			os.Exit(1)
		}
		if len(added) > 0 {
			for _, act := range added {
				ui.Pass(fmt.Sprintf("Applied: %s", act))
			}
			fmt.Println()
			ui.Pass(fmt.Sprintf("Successfully configured launch options for AppID %d!", appID))
		} else {
			ui.Pass("Game already properly configured. No changes required.")
		}
		_ = info
		ui.Footer()

	case "exe", "redirect":
		if len(subArgs) < 1 {
			ui.Fail("Usage: stm proton exe <appid> [rel-exe-path | --reset]")
			os.Exit(1)
		}
		appID, err := strconv.Atoi(subArgs[0])
		if err != nil || appID <= 0 {
			ui.Fail(fmt.Sprintf("Invalid AppID: %s", subArgs[0]))
			os.Exit(1)
		}
		installDir, err := proton.FindGameInstallDir(sdir, appID)
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to locate game install directory: %v", err))
			os.Exit(1)
		}
		target := ""
		if len(subArgs) > 1 && subArgs[1] != "--reset" {
			target = subArgs[1]
		}
		opts, err := proton.SetExecRedirectOption("", installDir, target)
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to configure redirect: %v", err))
			os.Exit(1)
		}
		_ = proton.SetLiveLaunchOptions(sdir, appID, opts)
		if target == "" {
			ui.Pass(fmt.Sprintf("Cleared executable redirect for AppID %d.", appID))
		} else {
			ui.Pass(fmt.Sprintf("Set executable redirect for AppID %d -> %s", appID, target))
		}

	case "override", "dll":
		if len(subArgs) < 2 {
			ui.Fail("Usage: stm proton override <appid> <dll-name> [--enable|--disable]")
			os.Exit(1)
		}
		appID, err := strconv.Atoi(subArgs[0])
		if err != nil || appID <= 0 {
			ui.Fail(fmt.Sprintf("Invalid AppID: %s", subArgs[0]))
			os.Exit(1)
		}
		dll := subArgs[1]
		enable := true
		if len(subArgs) > 2 && (subArgs[2] == "--disable" || subArgs[2] == "off" || subArgs[2] == "disable") {
			enable = false
		}
		opts, err := proton.SetDllOverrideOption("", dll, enable)
		if err != nil {
			ui.Fail(fmt.Sprintf("Failed to set DLL override: %v", err))
			os.Exit(1)
		}
		_ = proton.SetLiveLaunchOptions(sdir, appID, opts)
		if enable {
			ui.Pass(fmt.Sprintf("Enabled WINEDLLOVERRIDES for %s on AppID %d", dll, appID))
		} else {
			ui.Pass(fmt.Sprintf("Disabled WINEDLLOVERRIDES for %s on AppID %d", dll, appID))
		}

	default:
		ui.Fail(fmt.Sprintf("Unknown proton action: %s", sub))
		os.Exit(1)
	}
}

func runReportCommand(args []string) {
	outPath := "stm-report.txt"
	copyToClip := false

	for i := 0; i < len(args); i++ {
		switch args[i] {
		case "--copy", "-c":
			copyToClip = true
		case "--output", "-o":
			if i+1 < len(args) {
				outPath = args[i+1]
				i++
			}
		}
	}

	ui.Header("Generating Troubleshooting Support Bundle")
	ui.Info("Gathering system info, hook checksums, CEF port status, and sanitized logs...")

	rep := report.GenerateReport(Version)

	if err := report.SaveReport(rep, outPath); err != nil {
		ui.Fail(fmt.Sprintf("Failed to save report: %v", err))
		os.Exit(1)
	}

	absPath, _ := filepath.Abs(outPath)
	ui.Pass(fmt.Sprintf("Report saved successfully to: %s%s%s", ui.Bold, absPath, ui.Reset))

	if copyToClip {
		if err := report.CopyToClipboard(rep); err != nil {
			ui.Warn(fmt.Sprintf("Clipboard copy skipped: %v", err))
		} else {
			ui.Pass("Diagnostic report copied to clipboard! (Ready to paste on GitHub or Discord)")
		}
	} else {
		fmt.Printf("     %sTip: Run 'stm report --copy' to automatically copy to clipboard.%s\n", ui.Subtext, ui.Reset)
	}
	ui.Footer()
}

func runLogsCommand(args []string) {
	lines := 50
	if len(args) > 0 {
		if val, err := strconv.Atoi(args[0]); err == nil && val > 0 {
			lines = val
		}
	}
	report.PrintRecentLogs(lines)
}

func runCompletionCommand(args []string) {
	if len(args) == 0 || args[0] == "help" || args[0] == "--help" || args[0] == "-h" {
		ui.Header("Shell Autocompletion Scripts")
		fmt.Printf("   %sUsage:%s stm completion <bash|zsh|fish>\n\n", ui.Bold, ui.Reset)
		fmt.Printf("   %sBash:%s\n", ui.Cyan, ui.Reset)
		fmt.Printf("     eval \"$(stm completion bash)\"   # Temporary for current session\n")
		fmt.Printf("     stm completion bash > ~/.local/share/bash-completion/completions/stm\n\n")
		fmt.Printf("   %sZsh:%s\n", ui.Cyan, ui.Reset)
		fmt.Printf("     stm completion zsh > ~/.zfunc/_stm\n\n")
		fmt.Printf("   %sFish:%s\n", ui.Cyan, ui.Reset)
		fmt.Printf("     stm completion fish > ~/.config/fish/completions/stm.fish\n\n")
		ui.Footer()
		return
	}

	shell := strings.ToLower(args[0])
	switch shell {
	case "bash":
		fmt.Print(completion.GenBashCompletion())
	case "zsh":
		fmt.Print(completion.GenZshCompletion())
	case "fish":
		fmt.Print(completion.GenFishCompletion())
	default:
		ui.Fail(fmt.Sprintf("Unsupported shell: %s. Supported: bash, zsh, fish", shell))
		os.Exit(1)
	}
}
