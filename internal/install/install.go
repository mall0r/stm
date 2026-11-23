package install

import (
	"archive/zip"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"time"

	"stm/internal/assets"
	"stm/internal/config"
	"stm/internal/steam"
	"stm/internal/ui"
	"stm/internal/updater"
	"stm/internal/wrapper"
)

func DownloadAndVerify(url, dest, expectedSHA string) error {
	client := &http.Client{Timeout: 60 * time.Second}
	resp, err := client.Get(url)
	if err != nil {
		return fmt.Errorf("download failed from %s: %w", url, err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("server returned status: %s", resp.Status)
	}

	out, err := os.Create(dest)
	if err != nil {
		return fmt.Errorf("could not create file %s: %w", dest, err)
	}
	defer out.Close()

	hasher := sha256.New()
	writer := io.MultiWriter(out, hasher)

	if _, err := io.Copy(writer, resp.Body); err != nil {
		return fmt.Errorf("error writing data: %w", err)
	}

	if expectedSHA != "" {
		computed := hex.EncodeToString(hasher.Sum(nil))
		if !strings.EqualFold(computed, expectedSHA) {
			_ = os.Remove(dest)
			return fmt.Errorf("checksum mismatch! Expected %s, got %s", expectedSHA, computed)
		}
	}

	return nil
}

func ExtractZip(zipPath, destDir string) error {
	r, err := zip.OpenReader(zipPath)
	if err != nil {
		return err
	}
	defer r.Close()

	if err := os.MkdirAll(destDir, 0755); err != nil {
		return err
	}

	for _, f := range r.File {
		fpath := filepath.Join(destDir, f.Name)
		if !strings.HasPrefix(fpath, filepath.Clean(destDir)+string(os.PathSeparator)) {
			continue // prevent zip slip
		}

		if f.FileInfo().IsDir() {
			_ = os.MkdirAll(fpath, os.ModePerm)
			continue
		}

		if err := os.MkdirAll(filepath.Dir(fpath), os.ModePerm); err != nil {
			return err
		}

		outFile, err := os.OpenFile(fpath, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, f.Mode())
		if err != nil {
			return err
		}

		rc, err := f.Open()
		if err != nil {
			outFile.Close()
			return err
		}

		_, err = io.Copy(outFile, rc)
		outFile.Close()
		rc.Close()
		if err != nil {
			return err
		}

		if strings.HasSuffix(fpath, "lumen") || strings.HasSuffix(fpath, "steam") || strings.HasSuffix(fpath, ".sh") {
			_ = os.Chmod(fpath, 0755)
		}
	}

	return nil
}

func extractSingleZipEntry(zipPath, entryBase, dstPath string, mode os.FileMode) error {
	r, err := zip.OpenReader(zipPath)
	if err != nil {
		return err
	}
	defer r.Close()

	for _, f := range r.File {
		if f.FileInfo().IsDir() {
			continue
		}
		if filepath.Base(f.Name) != entryBase {
			continue
		}
		if err := os.MkdirAll(filepath.Dir(dstPath), 0755); err != nil {
			return err
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		out, err := os.OpenFile(dstPath, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
		if err != nil {
			rc.Close()
			return err
		}
		_, copyErr := io.Copy(out, rc)
		closeErr := out.Close()
		rc.Close()
		if copyErr != nil {
			return copyErr
		}
		return closeErr
	}

	return fmt.Errorf("entry %q not found in %s", entryBase, zipPath)
}

func copyFile(src, dst string, mode os.FileMode) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()

	if err := os.MkdirAll(filepath.Dir(dst), 0755); err != nil {
		return err
	}

	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, mode)
	if err != nil {
		return err
	}
	defer out.Close()

	if _, err = io.Copy(out, in); err != nil {
		return err
	}
	return os.Chmod(dst, mode)
}

func copyDir(srcDir, dstDir string, skip func(rel string, info os.FileInfo) bool, execMatch func(rel string) bool) error {
	return filepath.Walk(srcDir, func(path string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(srcDir, path)
		if err != nil {
			return err
		}
		rel = filepath.ToSlash(rel)
		if rel == "." {
			return os.MkdirAll(dstDir, 0755)
		}
		if skip != nil && skip(rel, info) {
			if info.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}

		dst := filepath.Join(dstDir, filepath.FromSlash(rel))
		if info.IsDir() {
			return os.MkdirAll(dst, 0755)
		}

		mode := os.FileMode(0644)
		if info.Mode()&0111 != 0 || (execMatch != nil && execMatch(rel)) {
			mode = 0755
		}
		return copyFile(path, dst, mode)
	})
}

func resolveLocalComponentDir(repoDir string, comp config.Component, defaultRel string) string {
	if repoDir == "" {
		return ""
	}
	rel := strings.TrimSpace(comp.LocalPath)
	if rel == "" {
		rel = defaultRel
	}
	if filepath.IsAbs(rel) {
		return rel
	}
	return filepath.Join(repoDir, filepath.FromSlash(rel))
}

func installLocalSLSsteam(repoDir string, comp config.Component, targetArch, slsDir string) error {
	compDir := resolveLocalComponentDir(repoDir, comp, "components/slsteam-moon")
	if fi, err := os.Stat(compDir); err != nil || !fi.IsDir() {
		return fmt.Errorf("local slsteam-moon directory not found at %s", compDir)
	}

	var slsSoSrc string
	prSrc := filepath.Join(compDir, "bin/pattern-refresh")

	if targetArch == "i686" {
		for _, cand := range []string{
			filepath.Join(compDir, "bin32/SLSsteam.so"),
			filepath.Join(compDir, "bin/SLSsteam-32.so"),
			filepath.Join(compDir, "bin/SLSsteam.so"),
		} {
			if arch, err := steam.DetectElfClass(cand); err == nil && arch == 32 {
				slsSoSrc = cand
				break
			}
		}
		if slsSoSrc == "" {
			return fmt.Errorf("no 32-bit SLSsteam.so found in %s (local components/slsteam-moon builds 64-bit x86_64; run 'stm install x86_64')", compDir)
		}
	} else {
		slsSoSrc = filepath.Join(compDir, "bin/SLSsteam.so")
		needsBuild := false
		if fi, err := os.Stat(slsSoSrc); err != nil || fi.Size() == 0 {
			needsBuild = true
		} else if arch, err := steam.DetectElfClass(slsSoSrc); err != nil || arch != 64 {
			needsBuild = true
		}
		if fi, err := os.Stat(prSrc); err != nil || fi.Size() == 0 {
			needsBuild = true
		}
		if needsBuild {
			ui.Info(fmt.Sprintf("Building local slsteam-moon in %s...", compDir))
			jobs := strconv.Itoa(runtime.NumCPU())
			args := []string{"-C", compDir}
			if _, err := os.Stat(filepath.Join(compDir, "build.mk")); err == nil {
				args = append(args, "-f", "build.mk")
			}
			args = append(args, "-j"+jobs)
			cmd := exec.Command("make", args...)
			if out, err := cmd.CombinedOutput(); err != nil {
				return fmt.Errorf("failed to build local slsteam-moon: %w\n%s", err, strings.TrimSpace(string(out)))
			}
		}
		if fi, err := os.Stat(slsSoSrc); err != nil || fi.Size() == 0 {
			return fmt.Errorf("local SLSsteam.so missing after build at %s", slsSoSrc)
		}
	}

	if err := os.MkdirAll(slsDir, 0755); err != nil {
		return err
	}

	if err := copyFile(slsSoSrc, filepath.Join(slsDir, "SLSsteam.so"), 0755); err != nil {
		return fmt.Errorf("failed to deploy SLSsteam.so: %w", err)
	}

	if fi, err := os.Stat(prSrc); err == nil && !fi.IsDir() {
		if err := copyFile(prSrc, filepath.Join(slsDir, "pattern-refresh"), 0755); err != nil {
			return fmt.Errorf("failed to deploy pattern-refresh: %w", err)
		}
		_ = copyFile(prSrc, filepath.Join(slsDir, "bin/pattern-refresh"), 0755)
	}

	if libInjectSrc := filepath.Join(compDir, "bin/library-inject.so"); func() bool {
		fi, err := os.Stat(libInjectSrc)
		return err == nil && !fi.IsDir()
	}() {
		_ = copyFile(libInjectSrc, filepath.Join(slsDir, "library-inject.so"), 0755)
	}

	if covSrc := filepath.Join(compDir, "ensure-desktop-coverage.sh"); func() bool {
		fi, err := os.Stat(covSrc)
		return err == nil && !fi.IsDir()
	}() {
		_ = copyFile(covSrc, filepath.Join(slsDir, "ensure-desktop-coverage.sh"), 0755)
	}

	// Preserve relative structure under tools/ so SteamStub finds:
	//   ~/.local/share/SLSsteam/tools/steamstub-bypass/run-steamless.sh
	//   ~/.local/share/SLSsteam/tools/steamless-bin/Steamless.CLI.exe
	bypassSrc := filepath.Join(compDir, "tools/steamstub-bypass")
	if fi, err := os.Stat(bypassSrc); err == nil && fi.IsDir() {
		if err := copyDir(bypassSrc, filepath.Join(slsDir, "tools/steamstub-bypass"), nil, func(rel string) bool {
			return strings.HasSuffix(rel, ".sh")
		}); err != nil {
			return fmt.Errorf("failed to deploy steamstub-bypass helpers: %w", err)
		}
	}

	steamlessSrc := filepath.Join(compDir, "tools/steamless-bin")
	if fi, err := os.Stat(steamlessSrc); err == nil && fi.IsDir() {
		if err := copyDir(steamlessSrc, filepath.Join(slsDir, "tools/steamless-bin"), nil, nil); err != nil {
			return fmt.Errorf("failed to deploy steamless-bin helpers: %w", err)
		}
	}

	// Clean stale pattern cache files so SLSsteam / pattern-refresh stays aligned with the freshly deployed hook
	if home := os.Getenv("HOME"); home != "" {
		patternsDir := filepath.Join(home, ".config/SLSsteam/patterns")
		if entries, err := os.ReadDir(patternsDir); err == nil {
			for _, e := range entries {
				if !e.IsDir() {
					_ = os.Remove(filepath.Join(patternsDir, e.Name()))
				}
			}
		}
	}

	return nil
}

func installLocalCloudRedirect(repoDir string, comp config.Component, targetArch, crDir string) error {
	if err := os.MkdirAll(crDir, 0755); err != nil {
		return err
	}

	// Always deploy offline embedded CloudRedirect binaries matching targetArch as baseline
	extractErr := assets.ExtractCloudRedirect(targetArch, crDir)

	targetElfClass := 64
	if targetArch == "i686" {
		targetElfClass = 32
	}

	compDir := resolveLocalComponentDir(repoDir, comp, "components/cloudredirect-moon")
	if compDir != "" {
		var candidates []string
		if targetArch == "i686" {
			candidates = []string{
				filepath.Join(compDir, "build-32/cloud_redirect.so"),
				filepath.Join(compDir, "i686/cloud_redirect.so"),
				filepath.Join(compDir, "cloud_redirect.so"),
			}
		} else {
			candidates = []string{
				filepath.Join(compDir, "build-64/cloud_redirect.so"),
				filepath.Join(compDir, "x86_64/cloud_redirect.so"),
				filepath.Join(compDir, "cloud_redirect.so"),
			}
		}

		tryCopy := func() bool {
			for _, cand := range candidates {
				if arch, err := steam.DetectElfClass(cand); err == nil && arch == targetElfClass {
					if err := copyFile(cand, filepath.Join(crDir, "cloud_redirect.so"), 0755); err == nil {
						cliCand := filepath.Join(filepath.Dir(cand), "cloud_redirect_cli")
						if cliArch, err := steam.DetectElfClass(cliCand); err == nil && cliArch == targetElfClass {
							_ = copyFile(cliCand, filepath.Join(crDir, "cloud_redirect_cli"), 0755)
						}
						return true
					}
				}
			}
			return false
		}
		if tryCopy() {
			return nil
		}

		// Auto-build 64-bit CloudRedirect from local sources if cmake is available
		if targetArch != "i686" {
			if _, err := os.Stat(filepath.Join(compDir, "CMakeLists.txt")); err == nil {
				buildDir := filepath.Join(compDir, "build-64")
				ui.Info(fmt.Sprintf("Building local CloudRedirect (%s) in %s...", targetArch, buildDir))
				cfgCmd := exec.Command("cmake", "-S", compDir, "-B", buildDir, "-DCMAKE_BUILD_TYPE=Release")
				if err := cfgCmd.Run(); err == nil {
					buildCmd := exec.Command("cmake", "--build", buildDir, "--target", "cloud_redirect", "cloud_redirect_cli", "-j", strconv.Itoa(runtime.NumCPU()))
					if err := buildCmd.Run(); err == nil && tryCopy() {
						return nil
					}
				}
			}
		}
	}

	if extractErr != nil {
		return fmt.Errorf("failed to deploy local/embedded CloudRedirect (%s): %w", targetArch, extractErr)
	}
	return nil
}

func installLocalLumen(repoDir string, comp config.Component, lumenDir string) error {
	compDir := resolveLocalComponentDir(repoDir, comp, "components/lumen")
	if fi, err := os.Stat(compDir); err != nil || !fi.IsDir() {
		return fmt.Errorf("local lumen directory not found at %s", compDir)
	}
	if err := os.MkdirAll(lumenDir, 0755); err != nil {
		return err
	}

	binSrc := filepath.Join(compDir, "bin/lumen")
	distZip := filepath.Join(compDir, "dist/lumen-linux.zip")
	lumenDst := filepath.Join(lumenDir, "lumen")

	deployedBin := false
	if fi, err := os.Stat(binSrc); err == nil && !fi.IsDir() && fi.Size() > 0 {
		if err := copyFile(binSrc, lumenDst, 0755); err != nil {
			return fmt.Errorf("failed to copy local lumen binary: %w", err)
		}
		deployedBin = true
	} else if fi, err := os.Stat(distZip); err == nil && !fi.IsDir() && fi.Size() > 0 {
		if err := extractSingleZipEntry(distZip, "lumen", lumenDst, 0755); err == nil {
			deployedBin = true
		}
	}

	if !deployedBin {
		ui.Info(fmt.Sprintf("Building local lumen in %s...", compDir))
		var cmd *exec.Cmd
		if repoDir != "" {
			if _, err := os.Stat(filepath.Join(repoDir, "Makefile")); err == nil {
				cmd = exec.Command("make", "-C", repoDir, "build-lumen")
			}
		}
		if cmd == nil {
			cmd = exec.Command("make", "-C", compDir)
		}
		if out, err := cmd.CombinedOutput(); err != nil {
			return fmt.Errorf("failed to build local lumen: %w\n%s", err, strings.TrimSpace(string(out)))
		}
		if err := copyFile(binSrc, lumenDst, 0755); err != nil {
			return fmt.Errorf("local lumen binary missing after build at %s: %w", binSrc, err)
		}
	}

	luaSrc := filepath.Join(compDir, "lua")
	if fi, err := os.Stat(luaSrc); err == nil && fi.IsDir() {
		if err := copyDir(luaSrc, filepath.Join(lumenDir, "lua"), func(rel string, info os.FileInfo) bool {
			base := filepath.Base(rel)
			return base == ".git" || base == ".DS_Store"
		}, func(rel string) bool {
			return strings.HasSuffix(rel, ".sh")
		}); err != nil {
			return fmt.Errorf("failed to deploy local lumen lua scripts: %w", err)
		}
	} else if fi, err := os.Stat(distZip); err == nil && !fi.IsDir() {
		if err := ExtractZip(distZip, lumenDir); err != nil {
			return fmt.Errorf("failed to extract local lumen-linux.zip: %w", err)
		}
	}

	return nil
}

func installLocalLuaTools(repoDir string, comp config.Component, pluginDir string) error {
	compDir := resolveLocalComponentDir(repoDir, comp, "components/luatools-moon")
	if fi, err := os.Stat(compDir); err != nil || !fi.IsDir() {
		return fmt.Errorf("local luatools-moon directory not found at %s", compDir)
	}

	srcDir := filepath.Join(compDir, "plugin")
	if fi, err := os.Stat(srcDir); err != nil || !fi.IsDir() {
		if _, err := os.Stat(filepath.Join(compDir, "plugin.json")); err == nil {
			srcDir = compDir
		} else {
			return fmt.Errorf("local LuaTools plugin source not found under %s", compDir)
		}
	}

	if err := os.MkdirAll(pluginDir, 0755); err != nil {
		return err
	}

	skipRuntime := func(rel string, info os.FileInfo) bool {
		base := filepath.Base(rel)
		if base == ".git" || base == ".DS_Store" {
			return true
		}
		switch rel {
		case "backend/data", "backend/temp_dl",
			"backend/lua_runtime.log", "backend/loadedappids.txt", "backend/appidlogs.txt":
			return true
		}
		return strings.HasPrefix(rel, "backend/data/") || strings.HasPrefix(rel, "backend/temp_dl/")
	}

	execMatch := func(rel string) bool {
		if rel == "backend/bin/7zz" {
			return true
		}
		return strings.HasPrefix(rel, "backend/scripts/") && strings.HasSuffix(rel, ".sh")
	}

	if err := copyDir(srcDir, pluginDir, skipRuntime, execMatch); err != nil {
		return fmt.Errorf("failed to deploy local LuaTools plugin: %w", err)
	}
	return nil
}

func CreateSnapshot() (string, error) {
	snapDir := config.GetSnapshotDir()
	snapID := fmt.Sprintf("snapshot_%s", time.Now().Format("20060102_150405"))
	target := filepath.Join(snapDir, snapID)

	home := os.Getenv("HOME")
	slsDir := filepath.Join(home, ".local/share/SLSsteam")
	lumenDir := filepath.Join(home, ".local/share/Lumen")
	crDir := filepath.Join(home, ".local/share/CloudRedirect")
	cfgDir := filepath.Join(home, ".config/SLSsteam")

	_ = os.MkdirAll(target, 0755)
	if fi, err := os.Stat(slsDir); err == nil && fi.IsDir() {
		_ = exec.Command("cp", "-r", slsDir, filepath.Join(target, "SLSsteam")).Run()
	}
	if fi, err := os.Stat(lumenDir); err == nil && fi.IsDir() {
		_ = exec.Command("cp", "-r", lumenDir, filepath.Join(target, "Lumen")).Run()
	}
	if fi, err := os.Stat(crDir); err == nil && fi.IsDir() {
		_ = exec.Command("cp", "-r", crDir, filepath.Join(target, "CloudRedirect")).Run()
	}
	if fi, err := os.Stat(cfgDir); err == nil && fi.IsDir() {
		_ = exec.Command("cp", "-r", cfgDir, filepath.Join(target, "config")).Run()
	}

	latestLink := filepath.Join(snapDir, "latest")
	_ = os.Remove(latestLink)
	_ = os.Symlink(target, latestLink)

	state, _ := config.LoadState()
	state.LastBackup = snapID
	_ = config.SaveState(state)

	return snapID, nil
}

func Rollback() error {
	latest := filepath.Join(config.GetSnapshotDir(), "latest")
	if fi, err := os.Stat(latest); err != nil || !fi.IsDir() {
		return fmt.Errorf("no previous snapshot found")
	}

	steam.KillSteam()

	home := os.Getenv("HOME")
	slsDir := filepath.Join(home, ".local/share/SLSsteam")
	lumenDir := filepath.Join(home, ".local/share/Lumen")
	crDir := filepath.Join(home, ".local/share/CloudRedirect")
	cfgDir := filepath.Join(home, ".config/SLSsteam")

	_ = os.RemoveAll(slsDir)
	_ = exec.Command("cp", "-r", filepath.Join(latest, "SLSsteam"), slsDir).Run()

	_ = os.RemoveAll(lumenDir)
	_ = exec.Command("cp", "-r", filepath.Join(latest, "Lumen"), lumenDir).Run()

	_ = os.RemoveAll(crDir)
	_ = exec.Command("cp", "-r", filepath.Join(latest, "CloudRedirect"), crDir).Run()

	_ = os.RemoveAll(cfgDir)
	_ = exec.Command("cp", "-r", filepath.Join(latest, "config"), cfgDir).Run()
	_ = ConfigureSLSsteamConfig(filepath.Join(cfgDir, "config.yaml"))

	// Ensure Lumen About page is patched
	m, _ := config.LoadManifest()
	archStr := "64"
	if steam.DetectActiveSteamArch() == "i686" {
		archStr = "32"
	}
	PatchLumenAbout(lumenDir, m, archStr)
	PatchLuaTools(filepath.Join(lumenDir, "luatools"))

	return wrapper.DeployUserLauncher()
}

// DetectActiveSteamArch identifies if the active Steam binary is 64-bit or 32-bit ELF
func DetectActiveSteamArch() string {
	return steam.DetectActiveSteamArch()
}

// Install automatically configures the unified environment matching the host Steam architecture
func Install(targetArch string, currentVersion ...string) error {
	manifest := config.FetchLatestManifest()
	repoDir := config.FindLocalRepoDir()

	// Automatically check for stm binary updates if currentVersion is passed
	if len(currentVersion) > 0 && currentVersion[0] != "" {
		_, _ = updater.AutoUpdateIfAvailable(currentVersion[0], manifest)
	}

	state, _ := config.LoadState()
	if targetArch == "" || targetArch == "auto" {
		targetArch = DetectActiveSteamArch()
	}

	if targetArch == "x86_64" {
		if state.ActiveArch == "i686" {
			ui.Warn("Previous 32-bit (i686) installation detected.")
			ui.Info("Migrating to native 64-bit (x86_64) Steam client (.steam-enable-steamrt64-client)...")
			ui.Info("To explicitly remain on 32-bit mode instead, run: stm install i686")
		}
	} else if targetArch == "i686" {
		if runtime.GOARCH == "amd64" {
			ui.Warn("Installing legacy 32-bit (i686) hooks on a 64-bit machine.")
			ui.Info("Configuring Steam runtime to 32-bit (.steam-disable-steamrt64-client) to prevent ELF class mismatch.")
			ui.Info("To return to native 64-bit at any time, run: stm install x86_64")
		}
	}

	sdir, _ := steam.FindSteamDir()
	steam.KillSteam()

	channelLabel := manifest.Channel
	if channelLabel == "" {
		channelLabel = "stable"
	}
	sourceLabel := "local"
	if repoDir == "" {
		sourceLabel = "remote"
	}
	ui.Header(fmt.Sprintf("Steam Auto-Configuration [%s | %s | %s]", targetArch, channelLabel, sourceLabel))
	ui.Step(1, 5, "Creating safety snapshot of current configs...")
	_, _ = CreateSnapshot()

	if sdir != "" {
		_ = steam.UnlockPackageDir(sdir)
		_, _ = steam.CleanBlockingSteamCfg(sdir)
		_ = os.Remove(filepath.Join(sdir, "Steam.cfg"))
		_ = os.Remove(filepath.Join(sdir, "steam.cfg"))
		steam.ClearLocks(sdir)
		steam.ClearAppCache(sdir)
		steam.EnsureCEFDebugFiles(sdir)
		if targetArch == "x86_64" {
			steam.EnableSteam64(sdir)
		} else {
			steam.DisableSteam64(sdir)
		}
	}

	tmpDir, err := os.MkdirTemp("", "stm_install_*")
	if err != nil {
		return err
	}
	defer os.RemoveAll(tmpDir)

	home := os.Getenv("HOME")

	// 1. Install SLSsteam (matching architecture)
	slsDir := filepath.Join(home, ".local/share/SLSsteam")
	var slsComp config.Component
	if targetArch == "i686" {
		slsComp = manifest.Components["slsteam_32"]
	} else {
		slsComp = manifest.Components["slsteam_64"]
	}

	if repoDir != "" {
		ui.Step(2, 5, fmt.Sprintf("Deploying local SLSsteam (%s) from %s...", targetArch, filepath.Join(repoDir, "components/slsteam-moon")))
		if err := installLocalSLSsteam(repoDir, slsComp, targetArch, slsDir); err != nil {
			return err
		}
	} else if slsComp.PrimaryURL != "" {
		ui.Step(2, 5, fmt.Sprintf("Downloading & configuring SLSsteam (%s)...", targetArch))
		zipPath := filepath.Join(tmpDir, "sls.zip")
		err := DownloadAndVerify(slsComp.PrimaryURL, zipPath, slsComp.SHA256)
		if err != nil && slsComp.FallbackURL != "" {
			err = DownloadAndVerify(slsComp.FallbackURL, zipPath, slsComp.SHA256)
		}
		if err != nil {
			return fmt.Errorf("failed to download SLSsteam: %w", err)
		}
		extractDir := filepath.Join(tmpDir, "sls_extracted")
		if err := ExtractZip(zipPath, extractDir); err != nil {
			return fmt.Errorf("failed to extract SLSsteam archive: %w", err)
		}
		_ = os.MkdirAll(slsDir, 0755)
		_ = filepath.Walk(extractDir, func(path string, info os.FileInfo, err error) error {
			if err != nil || info == nil || info.IsDir() {
				return nil
			}
			rel, _ := filepath.Rel(extractDir, path)
			relSlash := filepath.ToSlash(rel)
			name := info.Name()
			if name == "SLSsteam.so" {
				_ = copyFile(path, filepath.Join(slsDir, "SLSsteam.so"), 0755)
			} else if strings.HasPrefix(relSlash, "bin/") || strings.Contains(relSlash, "/bin/") {
				_ = copyFile(path, filepath.Join(slsDir, name), 0755)
				_ = copyFile(path, filepath.Join(slsDir, "bin", name), 0755)
			} else if idx := strings.Index(relSlash, "tools/"); idx >= 0 {
				mode := os.FileMode(0644)
				if strings.HasSuffix(name, ".sh") {
					mode = 0755
				}
				_ = copyFile(path, filepath.Join(slsDir, filepath.FromSlash(relSlash[idx:])), mode)
			} else if name == "ensure-desktop-coverage.sh" {
				_ = copyFile(path, filepath.Join(slsDir, name), 0755)
			}
			return nil
		})
	} else {
		return fmt.Errorf("local stm repository (components/) not found; set STM_REPO_DIR or run inside the stm repository")
	}

	// 2. Install CloudRedirect (matching architecture)
	ui.Step(3, 5, fmt.Sprintf("Configuring CloudRedirect saves sync (%s)...", targetArch))
	var crComp config.Component
	if targetArch == "i686" {
		crComp = manifest.Components["cloudredirect_32"]
	} else {
		crComp = manifest.Components["cloudredirect_64"]
	}

	crDir := filepath.Join(home, ".local/share/CloudRedirect")
	_ = os.MkdirAll(crDir, 0755)

	if repoDir != "" || crComp.SoURL == "" {
		if err := installLocalCloudRedirect(repoDir, crComp, targetArch, crDir); err != nil {
			return err
		}
	} else {
		crSoPath := filepath.Join(crDir, "cloud_redirect.so")
		crCliPath := filepath.Join(crDir, "cloud_redirect_cli")
		downloadedSo := false
		if err := DownloadAndVerify(crComp.SoURL, crSoPath, ""); err == nil {
			_ = os.Chmod(crSoPath, 0755)
			targetElfClass := 64
			if targetArch == "i686" {
				targetElfClass = 32
			}
			if arch, err := steam.DetectElfClass(crSoPath); err == nil && arch == targetElfClass {
				downloadedSo = true
			}
		}
		if crComp.CliURL != "" {
			_ = DownloadAndVerify(crComp.CliURL, crCliPath, "")
			_ = os.Chmod(crCliPath, 0755)
		}
		if !downloadedSo {
			if err := assets.ExtractCloudRedirect(targetArch, crDir); err != nil {
				return fmt.Errorf("failed to extract embedded CloudRedirect: %w", err)
			}
		}
	}

	// Ensure SLSsteam config has CloudRedirect enabled and PlayNotOwnedGames: yes for Gaming Mode
	_ = ConfigureAllSLSsteamConfigs()

	// Ensure Steam runtime matches installed SLSsteam ELF architecture
	slsSo := filepath.Join(home, ".local/share/SLSsteam/SLSsteam.so")
	if arch, err := steam.DetectElfClass(slsSo); err == nil {
		if arch == 64 {
			steam.EnableSteam64(sdir)
		} else if arch == 32 {
			steam.DisableSteam64(sdir)
		}
	}

	// 3. Install Lumen Runtime & 4. LuaTools Plugin Assets
	ui.Step(4, 5, "Installing Lumen runtime daemon & LuaTools plugin...")
	lumenDir := filepath.Join(home, ".local/share/Lumen")
	_ = os.MkdirAll(lumenDir, 0755)
	lumenComp := manifest.Components["lumen"]
	if repoDir != "" {
		if err := installLocalLumen(repoDir, lumenComp, lumenDir); err != nil {
			return err
		}
	} else if lumenComp.PrimaryURL != "" {
		lumenZip := filepath.Join(tmpDir, "lumen.zip")
		if err := DownloadAndVerify(lumenComp.PrimaryURL, lumenZip, ""); err != nil {
			return fmt.Errorf("failed to download Lumen: %w", err)
		}
		if err := ExtractZip(lumenZip, lumenDir); err != nil {
			return fmt.Errorf("failed to extract Lumen: %w", err)
		}
	} else {
		return fmt.Errorf("local Lumen component not found; set STM_REPO_DIR or run inside the stm repository")
	}

	pluginComp := manifest.Components["luatools"]
	pluginDir := filepath.Join(lumenDir, "luatools")
	_ = os.MkdirAll(pluginDir, 0755)
	if repoDir != "" {
		if err := installLocalLuaTools(repoDir, pluginComp, pluginDir); err != nil {
			return err
		}
	} else if pluginComp.PrimaryURL != "" {
		pluginZip := filepath.Join(tmpDir, "plugin.zip")
		if err := DownloadAndVerify(pluginComp.PrimaryURL, pluginZip, ""); err != nil {
			return fmt.Errorf("failed to download LuaTools: %w", err)
		}
		if err := ExtractZip(pluginZip, pluginDir); err != nil {
			return fmt.Errorf("failed to extract LuaTools: %w", err)
		}
	} else {
		return fmt.Errorf("local LuaTools component not found; set STM_REPO_DIR or run inside the stm repository")
	}

	// Patch Lumen About page & updater to route updates through stm
	archNum := "64"
	if targetArch == "i686" {
		archNum = "32"
	}
	PatchLumenAbout(lumenDir, manifest, archNum)
	PatchLuaTools(pluginDir)

	// Terminate running Lumen sidecar so it re-execs fresh with updated hooks & scripts
	_ = exec.Command("pkill", "-u", strconv.Itoa(os.Getuid()), "-xf", filepath.Join(lumenDir, "lumen")).Run()

	// 5. Deploy universal user-space launcher
	ui.Step(5, 5, "Deploying universal launcher (~/.local/bin/steam)...")
	_ = EnsureCloudRedirectConfig()
	if err := wrapper.DeployUserLauncher(); err != nil {
		return err
	}
	ui.Footer()

	state, _ = config.LoadState()
	state.ActiveArch = targetArch
	state.InstalledAt = time.Now().Format("2006-01-02 15:04:05")
	if manifest.Channel != "" {
		state.Channel = manifest.Channel
	}
	_ = config.SaveState(state)

	return nil
}

func FixEnvironment() error {
	sdir, err := steam.FindSteamDir()
	if err != nil {
		return err
	}

	_ = steam.UnlockPackageDir(sdir)
	_, _ = steam.CleanBlockingSteamCfg(sdir)
	_ = os.Remove(filepath.Join(sdir, "Steam.cfg"))
	_ = os.Remove(filepath.Join(sdir, "steam.cfg"))
	steam.ClearLocks(sdir)
	steam.ClearAppCache(sdir)
	steam.EnsureCEFDebugFiles(sdir)
	_ = wrapper.DeploySteamOSLauncherDropin()
	wrapper.DeployDeckyCoexistence()

	home := os.Getenv("HOME")
	lumenBin := filepath.Join(home, ".local/share/Lumen/lumen")
	if _, err := os.Stat(lumenBin); err == nil {
		_ = os.Chmod(lumenBin, 0755)
	}

	// Ensure CloudRedirect hook is present and matches Steam architecture
	crDir := filepath.Join(home, ".local/share/CloudRedirect")
	crSo := filepath.Join(crDir, "cloud_redirect.so")
	targetArch := steam.DetectSteamArch(sdir)
	targetElfClass := 64
	if targetArch == "i686" {
		targetElfClass = 32
	}

	needsCrExtraction := false
	if fi, err := os.Stat(crSo); err != nil || fi.Size() == 0 {
		needsCrExtraction = true
	} else if arch, err := steam.DetectElfClass(crSo); err != nil || arch != targetElfClass {
		needsCrExtraction = true
	}

	if needsCrExtraction {
		if repoDir := config.FindLocalRepoDir(); repoDir != "" {
			crKey := "cloudredirect_64"
			if targetArch == "i686" {
				crKey = "cloudredirect_32"
			}
			mLocal, _ := config.LoadManifest()
			if err := installLocalCloudRedirect(repoDir, mLocal.Components[crKey], targetArch, crDir); err != nil {
				_ = assets.ExtractCloudRedirect(targetArch, crDir)
			}
		} else {
			_ = assets.ExtractCloudRedirect(targetArch, crDir)
		}
		// Restart Lumen sidecar if it is running so it detects the new hook on boot
		_ = exec.Command("pkill", "-u", strconv.Itoa(os.Getuid()), "-xf", filepath.Join(home, ".local/share/Lumen/lumen")).Run()
	} else {
		_ = os.Chmod(crSo, 0755)
	}

	// Ensure SLSsteam config has CloudRedirect enabled and PlayNotOwnedGames: yes for Gaming Mode
	_ = ConfigureAllSLSsteamConfigs()

	// Ensure Steam runtime matches installed SLSsteam ELF architecture
	slsSo := filepath.Join(home, ".local/share/SLSsteam/SLSsteam.so")
	if arch, err := steam.DetectElfClass(slsSo); err == nil {
		if arch == 64 {
			steam.EnableSteam64(sdir)
		} else if arch == 32 {
			steam.DisableSteam64(sdir)
		}
	}

	// Ensure libcrypto.so.3 in ubuntu12_32 if 32-bit Steam
	u32Dir := filepath.Join(sdir, "ubuntu12_32")
	if fi, err := os.Stat(u32Dir); err == nil && fi.IsDir() {
		targetCrypto := filepath.Join(u32Dir, "libcrypto.so.3")
		if _, err := os.Stat(targetCrypto); os.IsNotExist(err) {
			for _, syslib := range []string{"/usr/lib32/libcrypto.so.3", "/usr/lib/libcrypto.so.3"} {
				if _, err := os.Stat(syslib); err == nil {
					_ = exec.Command("cp", syslib, targetCrypto).Run()
					_ = os.Chmod(targetCrypto, 0755)
					break
				}
			}
		}
	}

	// Ensure Lumen About page is patched
	m, _ := config.LoadManifest()
	archStr := "64"
	if steam.DetectActiveSteamArch() == "i686" {
		archStr = "32"
	}
	lumenDir := filepath.Join(home, ".local/share/Lumen")
	PatchLumenAbout(lumenDir, m, archStr)
	PatchLuaTools(filepath.Join(lumenDir, "luatools"))

	// Restart Lumen sidecar if running so it loads patched scripts immediately
	_ = exec.Command("pkill", "-u", strconv.Itoa(os.Getuid()), "-xf", filepath.Join(home, ".local/share/Lumen/lumen")).Run()

	return wrapper.DeployUserLauncher()
}

type LumenComponentInfo struct {
	Key     string `json:"key"`
	Name    string `json:"name"`
	Version string `json:"version"`
	Details string `json:"details,omitempty"`
	Status  string `json:"status"`
}

type LumenManifestData struct {
	Success    bool                 `json:"success"`
	ManagedBy  string               `json:"managed_by"`
	Components []LumenComponentInfo `json:"components"`
}

// GenerateLumenManifest builds dynamic component metadata directly from the active stm manifest
func GenerateLumenManifest(m *config.Manifest, arch string) LumenManifestData {
	if m == nil {
		m, _ = config.LoadManifest()
	}
	if arch != "32" && arch != "64" {
		arch = "64"
	}

	slsKey := "slsteam_" + arch
	crKey := "cloudredirect_" + arch

	slsComp := m.Components[slsKey]
	crComp := m.Components[crKey]
	lumenComp := m.Components["lumen"]
	pluginComp := m.Components["luatools"]

	return LumenManifestData{
		Success:   true,
		ManagedBy: "stm",
		Components: []LumenComponentInfo{
			{
				Key:     "slsteam",
				Name:    "SLSsteam Hook",
				Version: slsComp.Version,
				Details: fmt.Sprintf("ELF %s-bit", arch),
				Status:  "active",
			},
			{
				Key:     "luatools",
				Name:    "LuaTools Plugin",
				Version: pluginComp.Version,
				Details: "Loaded via SLSsteam",
				Status:  "active",
			},
			{
				Key:     "lumen",
				Name:    "Lumen Runtime",
				Version: lumenComp.Version,
				Details: "CDP Port 8080",
				Status:  "active",
			},
			{
				Key:     "cloudredirect",
				Name:    "CloudRedirect Hook",
				Version: crComp.Version,
				Details: func() string {
					if arch == "64" {
						return "ELF 64-bit (in-house patched)"
					}
					return "ELF 32-bit native"
				}(),
				Status: "active",
			},
		},
	}
}

// PatchLumenAbout writes dynamic manifest data to Lumen, patches about.lua to read
// manifest.json directly, and deploys a clean About tab displaying active versions.
func PatchLumenAbout(lumenDir string, manifest *config.Manifest, targetArch string) {
	if manifest == nil {
		manifest, _ = config.LoadManifest()
	}
	if targetArch == "" {
		if active := steam.DetectActiveSteamArch(); active == "i686" {
			targetArch = "32"
		} else {
			targetArch = "64"
		}
	}

	// 1. Write dynamic manifest.json with actual versions from manifest
	lumenData := GenerateLumenManifest(manifest, targetArch)
	if mb, err := json.MarshalIndent(lumenData, "", "  "); err == nil {
		_ = os.WriteFile(filepath.Join(lumenDir, "manifest.json"), mb, 0644)
	}

	// 2. Also write versions.json for legacy compatibility
	legacyVersions := map[string]string{
		"slsteam_moon":  manifest.Components["slsteam_"+targetArch].Version,
		"plugin":        manifest.Components["luatools"].Version,
		"lumen":         manifest.Components["lumen"].Version,
		"cloudredirect": manifest.Components["cloudredirect_"+targetArch].Version,
	}
	if vb, err := json.MarshalIndent(legacyVersions, "", "  "); err == nil {
		_ = os.WriteFile(filepath.Join(lumenDir, "versions.json"), vb, 0644)
	}

	// 3. Patch lua/about.lua to serve manifest.json directly and redirect update command to local stm
	aboutLua := filepath.Join(lumenDir, "lua/about.lua")
	if data, err := os.ReadFile(aboutLua); err == nil {
		s := string(data)
		targetCmd := `local run = "curl -fsSL " .. shq(install_url) .. " | bash"`
		replCmd := `local run = "stm install && stm fix"`
		if strings.Contains(s, targetCmd) {
			s = strings.Replace(s, targetCmd, replCmd, 1)
		}
		targetFlags := `  if type(flags) == "table" and #flags > 0 then
    run = run .. " -s -- " .. table.concat(flags, " ")
  end`
		if strings.Contains(s, targetFlags) {
			s = strings.Replace(s, targetFlags, "", 1)
		}
		s = strings.ReplaceAll(s, `"curl -fsSL " .. about.INSTALL_URL .. " | bash"`, `"stm install && stm fix"`)

		targetFunc := `registry.GetAboutVersions = function()`
		replFunc := `registry.GetAboutVersions = function()
    local f = io.open(os.getenv("HOME") .. "/.local/share/Lumen/manifest.json", "r")
    if f then
      local mdata = f:read("*a")
      f:close()
      if mdata and #mdata > 0 then return mdata end
    end`
		if strings.Contains(s, targetFunc) && !strings.Contains(s, `/.local/share/Lumen/manifest.json`) {
			s = strings.Replace(s, targetFunc, replFunc, 1)
		}

		targetStatusFunc := `registry.GetAboutUpdateStatus = function()`
		replStatusFunc := `registry.GetAboutUpdateStatus = function()
    return json.encode({ success = true, pending = false, available = false })
  end
  local _unused_GetAboutUpdateStatus = function()`
		if strings.Contains(s, targetStatusFunc) && !strings.Contains(s, `_unused_GetAboutUpdateStatus`) {
			s = strings.Replace(s, targetStatusFunc, replStatusFunc, 1)
		}
		_ = os.WriteFile(aboutLua, []byte(s), 0644)
	}

	// 3b. Patch lua/menu/10-auto-fix-status.js so the Lumen menu pill never falsely displays "Updates available" on hover
	autoFixJS := filepath.Join(lumenDir, "lua/menu/10-auto-fix-status.js")
	if data, err := os.ReadFile(autoFixJS); err == nil {
		s := string(data)
		targetPill := `return _moonPillUpdates ? autoFixCopy().updatesAvailable : MOON_PILL_IDLE_LABEL;`
		replPill := `return MOON_PILL_IDLE_LABEL;`
		if strings.Contains(s, targetPill) {
			s = strings.Replace(s, targetPill, replPill, 1)
		}
		targetUpdates := `_moonPillUpdates = !!(result && result.available === true);`
		replUpdates := `_moonPillUpdates = false;`
		if strings.Contains(s, targetUpdates) {
			s = strings.Replace(s, targetUpdates, replUpdates, 1)
		}
		_ = os.WriteFile(autoFixJS, []byte(s), 0644)
	}

	// 3c. Patch lua/slscheck.lua so Lumen's Auto-fix always uses local stm instead of downloading upstream autofix.sh
	slsCheckLua := filepath.Join(lumenDir, "lua/slscheck.lua")
	if data, err := os.ReadFile(slsCheckLua); err == nil {
		s := string(data)
		oldAutofixCmd := `local run = "curl -fsSL " .. shq(url) .. " | bash"`
		newAutofixCmd := `local run = "stm install && stm fix"`
		if strings.Contains(s, oldAutofixCmd) {
			s = strings.Replace(s, oldAutofixCmd, newAutofixCmd, 1)
		}
		s = strings.ReplaceAll(s, `"curl -fsSL " .. slscheck.AUTOFIX_URL .. " | bash"`, `"stm install && stm fix"`)
		_ = os.WriteFile(slsCheckLua, []byte(s), 0644)
	}

	// 4. Deploy clean dynamic 08-about-tab.js
	aboutJS := filepath.Join(lumenDir, "lua/menu/08-about-tab.js")
	if _, err := os.Stat(filepath.Dir(aboutJS)); err == nil {
		_ = os.WriteFile(aboutJS, []byte(CleanAboutJS), 0644)
	}

	// 5. Update i18n descriptions
	i18nJS := filepath.Join(lumenDir, "lua/menu/02-i18n.js")
	if data, err := os.ReadFile(i18nJS); err == nil {
		s := string(data)
		s = strings.ReplaceAll(s, "curl -fsSL https://raw.githubusercontent.com/swwayps/luatools-moon/main/install.sh | bash", "stm install && stm fix")
		s = strings.ReplaceAll(s, "curl -fsSL https://raw.githubusercontent.com/swwayps/slsteam-moon/slsteam-moon/autofix.sh | bash", "stm install && stm fix")
		s = strings.ReplaceAll(s, `updateDesc: "Pull the latest slsteam-moon, Lumen and LuaTools, then restart Steam to apply."`, `updateDesc: "Safely update via stm (curated versions, snapshots & architecture validation), then restart Steam."`)
		_ = os.WriteFile(i18nJS, []byte(s), 0644)
	}

	// 6. Ensure Lumen's slsconfig defaults PlayNotOwnedGames to true
	PatchLumenSLSConfig(lumenDir)
}

// PatchLumenSLSConfig patches Lumen's slsconfig.lua to default PlayNotOwnedGames to true
// and unhide it so GamepadUI and Gaming Mode settings are preserved.
func PatchLumenSLSConfig(lumenDir string) {
	slsConfigLua := filepath.Join(lumenDir, "lua/slsconfig.lua")
	data, err := os.ReadFile(slsConfigLua)
	if err != nil {
		return
	}
	s := string(data)

	// Robustly match PlayNotOwnedGames schema block in Lumen's SCHEMA table
	rePlay := regexp.MustCompile(`(?s)\{\s*key\s*=\s*"PlayNotOwnedGames"[^}]*\}`)
	if loc := rePlay.FindString(s); loc != "" {
		updated := loc
		// Force default = true
		reDefault := regexp.MustCompile(`default\s*=\s*(false|true)`)
		updated = reDefault.ReplaceAllString(updated, "default = true")
		// Remove hidden = true (with optional leading newline/whitespace and trailing comma)
		reHidden := regexp.MustCompile(`\r?\n?[ \t]*hidden\s*=\s*true\s*,?`)
		updated = reHidden.ReplaceAllString(updated, "")
		// Set level to "normal" so it is visible and editable
		reLevel := regexp.MustCompile(`level\s*=\s*"[^"]*"`)
		updated = reLevel.ReplaceAllString(updated, `level = "normal"`)

		if updated != loc {
			s = strings.Replace(s, loc, updated, 1)
			_ = os.WriteFile(slsConfigLua, []byte(s), 0644)
		}
	} else if strings.Contains(s, "SCHEMA") {
		// If PlayNotOwnedGames is missing from SCHEMA, inject it
		reSchema := regexp.MustCompile(`(SCHEMA\s*=\s*\{)`)
		if reSchema.MatchString(s) {
			s = reSchema.ReplaceAllString(s, "$1\n  { key = \"PlayNotOwnedGames\",      type = \"bool\",   default = true,  level = \"normal\",\n    label = \"Play not-owned games\" },")
			_ = os.WriteFile(slsConfigLua, []byte(s), 0644)
		}
	}
}

// ConfigureSLSsteamConfig ensures that SLSsteam's config.yaml has:
// 1. PlayNotOwnedGames: yes (unlocks "Play" button in GamepadUI / Gaming Mode)
// 2. DisableCloud: no (enables CloudRedirect sync)
// 3. DisableFamilyShareLock: yes (prevents family-sharing locks)
// 4. UseWhitelist: no (prevents restricting unlocks to whitelist)
func ConfigureSLSsteamConfig(cfgFile string) error {
	if err := os.MkdirAll(filepath.Dir(cfgFile), 0755); err != nil {
		return err
	}

	data, err := os.ReadFile(cfgFile)
	if os.IsNotExist(err) || len(data) == 0 {
		initial := `# SLSsteam Configuration (managed by stm)
DisableCloud: no
PlayNotOwnedGames: yes
Notifications: yes
NotifyInit: yes
Achievements: yes
AutoUpdateApps: yes
DisableFamilyShareLock: yes
UseWhitelist: no
`
		return os.WriteFile(cfgFile, []byte(initial), 0644)
	} else if err != nil {
		return err
	}

	content := strings.ReplaceAll(string(data), "\r\n", "\n")

	// Ensure DisableCloud: no
	reDisableCloud := regexp.MustCompile(`(?mi)^([ \t]*DisableCloud[ \t]*:[ \t]*).*$`)
	if reDisableCloud.MatchString(content) {
		content = reDisableCloud.ReplaceAllString(content, "${1}no")
	} else {
		content = strings.TrimRight(content, "\n") + "\n\n# Enable CloudRedirect save sync (managed by stm)\nDisableCloud: no\n"
	}

	// Ensure PlayNotOwnedGames: yes (fixes Purchase appearing instead of Play in Gaming Mode and Desktop)
	rePlayNotOwned := regexp.MustCompile(`(?mi)^([ \t]*PlayNotOwnedGames[ \t]*:[ \t]*).*$`)
	if rePlayNotOwned.MatchString(content) {
		content = rePlayNotOwned.ReplaceAllString(content, "${1}yes")
	} else {
		content = strings.TrimRight(content, "\n") + "\n\n# Enable play button and bypass ownership checks (managed by stm)\nPlayNotOwnedGames: yes\n"
	}

	// Ensure DisableFamilyShareLock: yes
	reFamily := regexp.MustCompile(`(?mi)^([ \t]*DisableFamilyShareLock[ \t]*:[ \t]*).*$`)
	if reFamily.MatchString(content) {
		content = reFamily.ReplaceAllString(content, "${1}yes")
	} else {
		content = strings.TrimRight(content, "\n") + "\nDisableFamilyShareLock: yes\n"
	}

	// Ensure UseWhitelist: no
	reWhitelist := regexp.MustCompile(`(?mi)^([ \t]*UseWhitelist[ \t]*:[ \t]*).*$`)
	if reWhitelist.MatchString(content) {
		content = reWhitelist.ReplaceAllString(content, "${1}no")
	} else {
		content = strings.TrimRight(content, "\n") + "\nUseWhitelist: no\n"
	}

	// Ensure Achievements: yes (enables achievement schema rewrite & local stats bridge)
	reAchievements := regexp.MustCompile(`(?mi)^([ \t]*Achievements[ \t]*:[ \t]*).*$`)
	if reAchievements.MatchString(content) {
		content = reAchievements.ReplaceAllString(content, "${1}yes")
	} else {
		content = strings.TrimRight(content, "\n") + "\nAchievements: yes\n"
	}

	return os.WriteFile(cfgFile, []byte(content), 0644)
}

// EnsureCloudRedirectConfig ensures ~/.config/CloudRedirect/config.json has stats and achievement sync enabled.
// This allows CloudRedirect to intercept Player.GetUserStats#1 and synthesize achievement responses
// for Steam's CEF UI so achievements display directly on the Steam library page shelf!
func EnsureCloudRedirectConfig() error {
	home := os.Getenv("HOME")
	if home == "" {
		return nil
	}
	crConfigDir := filepath.Join(home, ".config/CloudRedirect")
	if err := os.MkdirAll(crConfigDir, 0755); err != nil {
		return err
	}
	crConfigFile := filepath.Join(crConfigDir, "config.json")

	cfgMap := make(map[string]interface{})
	if data, err := os.ReadFile(crConfigFile); err == nil {
		_ = json.Unmarshal(data, &cfgMap)
	}

	cfgMap["stats_sync_enabled"] = true
	cfgMap["sync_achievements"] = true
	cfgMap["sync_playtime"] = true

	out, err := json.MarshalIndent(cfgMap, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(crConfigFile, out, 0644)
}

// GetSLSsteamConfigPaths returns all candidate SLSsteam config.yaml paths across profiles and XDG dirs.
func GetSLSsteamConfigPaths() []string {
	var paths []string
	seen := make(map[string]bool)

	addPath := func(p string) {
		p = filepath.Clean(p)
		if !seen[p] {
			seen[p] = true
			paths = append(paths, p)
		}
	}

	home := os.Getenv("HOME")
	if home != "" {
		addPath(filepath.Join(home, ".config/SLSsteam/config.yaml"))
	}

	if xdg := os.Getenv("XDG_CONFIG_HOME"); xdg != "" {
		addPath(filepath.Join(xdg, "SLSsteam/config.yaml"))
	}

	if home != "" {
		matches, err := filepath.Glob(filepath.Join(home, ".config/SLSsteam*/config.yaml"))
		if err == nil {
			for _, m := range matches {
				addPath(m)
			}
		}
		localShareCfg := filepath.Join(home, ".local/share/SLSsteam/config.yaml")
		if _, err := os.Stat(localShareCfg); err == nil {
			addPath(localShareCfg)
		}
	}

	return paths
}

// ConfigureAllSLSsteamConfigs ensures PlayNotOwnedGames: yes across all SLSsteam config locations,
// and ensures CloudRedirect achievement & stats synchronization is enabled.
func ConfigureAllSLSsteamConfigs() error {
	_ = EnsureCloudRedirectConfig()
	paths := GetSLSsteamConfigPaths()
	var firstErr error
	for _, p := range paths {
		if _, err := os.Stat(p); err == nil || strings.HasSuffix(p, ".config/SLSsteam/config.yaml") {
			if err := ConfigureSLSsteamConfig(p); err != nil && firstErr == nil {
				firstErr = err
			}
		}
	}
	return firstErr
}

// PatchLuaToolsStoreHeader ensures the LuaTools store header button uses resilient
// semantic DOM anchoring rather than a fragile, randomized Steam CSS hash.
func PatchLuaToolsStoreHeader(luatoolsDir string) {
	jsPath := filepath.Join(luatoolsDir, "public/luatools.js")
	data, err := os.ReadFile(jsPath)
	if err != nil {
		return
	}
	s := string(data)
	if strings.Contains(s, "function findStoreHeader()") {
		return // Already patched
	}

	target := `    // Store Header Button Logic (always visible)
    const headerContainer = document.querySelector("._1wn1lBlAzl3HMRqS1llwie");`

	replacement := `  function findStoreHeader() {
    const known = document.querySelector("._1wn1lBlAzl3HMRqS1llwie");
    if (known) return known;
    const search = document.querySelector('form[role="search"]');
    const wishlist = document.querySelector('a[href*="/wishlist"]');
    if (!search || !wishlist) return null;
    const chain = new Set();
    for (let el = search; el; el = el.parentElement) chain.add(el);
    for (let el = wishlist; el; el = el.parentElement) {
      if (chain.has(el)) return el;
    }
    return null;
  }

    // Store Header Button Logic (always visible)
    const headerContainer = findStoreHeader();`

	if strings.Contains(s, target) {
		s = strings.Replace(s, target, replacement, 1)
		_ = os.WriteFile(jsPath, []byte(s), 0644)
	}
}

// PatchLuaToolsAlert ensures LuaTools's modern modal alert preserves newlines and formatting
func PatchLuaToolsAlert(luatoolsDir string) {
	jsPath := filepath.Join(luatoolsDir, "public/luatools.js")
	data, err := os.ReadFile(jsPath)
	if err != nil {
		return
	}
	s := string(data)
	if strings.Contains(s, "white-space:pre-wrap;") {
		return // Already patched
	}

	target := "color:${alertModalColors.textSecondary};text-align:center;`;"
	replacement := "color:${alertModalColors.textSecondary};text-align:center;white-space:pre-wrap;`;"
	if strings.Contains(s, target) {
		s = strings.Replace(s, target, replacement, 1)
		_ = os.WriteFile(jsPath, []byte(s), 0644)
	}
}

// PatchLuaToolsAutoUpdate patches LuaTools's internal updater to inform the user
// that components are managed by stm, redirecting update instructions to 'stm install'.
func PatchLuaToolsAutoUpdate(luatoolsDir string) {
	luaPath := filepath.Join(luatoolsDir, "backend/auto_update.lua")
	data, err := os.ReadFile(luaPath)
	if err != nil {
		return
	}
	s := string(data)
	if strings.Contains(s, "Managed by stm (Steam Tool Manager)") {
		return // Already patched
	}

	target := "function auto_update.check_for_updates_now()"
	replacement := `function auto_update.check_for_updates_now()
    local ver = utils.get_plugin_version() or "2.9"
    return {
        success = true,
        message = "LuaTools v" .. tostring(ver) .. " is up-to-date.\n\nManaged by stm (Steam Tool Manager).\nUse 'stm install' or 'stm update' in your terminal to update or repair your setup."
    }
end

function auto_update._unused_check_for_updates_now()`

	if strings.Contains(s, target) {
		s = strings.Replace(s, target, replacement, 1)
		_ = os.WriteFile(luaPath, []byte(s), 0644)
	}
}

// PatchLuaTools applies all stm patches to the LuaTools plugin
func PatchLuaTools(luatoolsDir string) {
	PatchLuaToolsStoreHeader(luatoolsDir)
	PatchLuaToolsAlert(luatoolsDir)
	PatchLuaToolsAutoUpdate(luatoolsDir)
}

const CleanAboutJS = `// LM-FRAGMENT About tab (renderAbout): dynamic stm manifest status
// LM-FRAGMENT source fragment of lumen_menu, assembled in order into ONE IIFE
// LM-FRAGMENT by boot.lua (read_menu_js). Not a standalone module. See 01-core.js.

  function renderAbout(body) {
    body.textContent = "";

    var intro = document.createElement("div");
    intro.className = "lumen-about-intro";
    intro.textContent = "Installed component versions and active environment:";
    body.appendChild(intro);

    // ── versions list ────────────────────────────────────────────────────────
    var list = document.createElement("div");
    body.appendChild(list);

    call("GetAboutVersions", {}).then(function (res) {
      var data = typeof res === "string" ? JSON.parse(res) : res;
      var comps = (data && data.components) ? data.components : [];

      comps.forEach(function (c) {
        var row = document.createElement("div");
        row.className = "lumen-about-ver";

        var left = document.createElement("div");
        left.style.cssText = "flex:1;min-width:0;";
        var nm = document.createElement("div");
        nm.className = "nm";
        nm.textContent = c.name;
        left.appendChild(nm);

        var vv = document.createElement("div");
        vv.className = "vv";
        var verStr = "Version: " + (c.version || c.installed || "Active");
        if (c.details) {
          verStr += " (" + c.details + ")";
        }
        vv.textContent = verStr;
        left.appendChild(vv);
        row.appendChild(left);

        var right = document.createElement("span");
        right.className = "lumen-about-right";
        var pill = document.createElement("span");
        pill.className = "lumen-about-state cur";
        pill.textContent = c.status || "active";
        right.appendChild(pill);
        row.appendChild(right);

        list.appendChild(row);
      });
    }).catch(function () {
      var errRow = document.createElement("div");
      errRow.className = "lumen-about-ver";
      errRow.textContent = "Run 'stm install' to verify component status.";
      list.appendChild(errRow);
    });

    // ── stm management card ──────────────────────────────────────────────────
    var card = document.createElement("div");
    card.className = "lumen-about-act";
    card.style.cssText = "margin-top:16px;padding:14px;border-radius:6px;background:rgba(255,255,255,0.04);border:1px solid rgba(255,255,255,0.08);";

    var txt = document.createElement("div");
    txt.className = "txt";
    var at = document.createElement("div");
    at.className = "at";
    at.style.cssText = "font-weight:600;font-size:14px;margin-bottom:6px;color:#89b4fa;";
    at.textContent = "Managed by stm (Steam Tool Manager)";
    var ad = document.createElement("div");
    ad.className = "ad";
    ad.style.cssText = "font-size:12px;opacity:0.85;line-height:1.5;";
    ad.textContent = "Tools are managed by stm. Use 'stm install' in your terminal to update or repair your setup.";
    txt.appendChild(at);
    txt.appendChild(ad);
    card.appendChild(txt);
    body.appendChild(card);

    // ── credits footer ───────────────────────────────────────────────────────
    var credit = document.createElement("div");
    credit.className = "lumen-about-credit";
    credit.style.cssText = "margin-top:14px;font-size:11px;opacity:0.6;";
    credit.textContent = "Special thanks to upstream maintainers: Swwapys & Rafie-kun.";
    body.appendChild(credit);
  }
`
