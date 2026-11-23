package wrapper

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestDeployUserLauncher(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	if err := DeployUserLauncher(); err != nil {
		t.Fatalf("DeployUserLauncher failed: %v", err)
	}

	wPath := GetWrapperPath()
	fi, err := os.Stat(wPath)
	if err != nil {
		t.Fatalf("wrapper not found at %s: %v", wPath, err)
	}

	// Verify permissions
	if fi.Mode()&0111 == 0 {
		t.Errorf("wrapper binary %s is not executable, mode: %v", wPath, fi.Mode())
	}

	// Verify script content contains zero-mode auto-detection logic
	content, err := os.ReadFile(wPath)
	if err != nil {
		t.Fatalf("could not read wrapper: %v", err)
	}
	sContent := string(content)
	if !strings.Contains(sContent, "Steam Universal Wrapper") {
		t.Error("wrapper script content mismatch: missing title")
	}
	if !strings.Contains(sContent, "cloud_redirect.so") {
		t.Error("wrapper script missing cloud_redirect.so wiring")
	}
	if !strings.Contains(sContent, "SLSsteam.so") {
		t.Error("wrapper script missing SLSsteam.so wiring")
	}
	if !strings.Contains(sContent, "--vanilla") {
		t.Error("wrapper script missing --vanilla bypass flag")
	}

	// Verify desktop file
	desktopPath := filepath.Join(tempHome, ".local/share/applications/steam.desktop")
	dContent, err := os.ReadFile(desktopPath)
	if err != nil {
		t.Fatalf("desktop file not created at %s: %v", desktopPath, err)
	}
	if !strings.Contains(string(dContent), wPath) {
		t.Errorf("desktop file does not reference wrapper path %s", wPath)
	}
	if !strings.Contains(string(dContent), "[Desktop Action Library]") {
		t.Errorf("desktop file does not contain Desktop Action Library")
	}

	// Verify SLSsteam shim interop file (must be regular file with 0755 to pass slsm_wrapper_trusted in /usr/bin/steam)
	slsShimPath := filepath.Join(tempHome, ".local/share/SLSsteam/path/steam")
	fi, err = os.Lstat(slsShimPath)
	if err != nil {
		t.Fatalf("expected SLSsteam shim file at %s: %v", slsShimPath, err)
	}
	if fi.Mode()&os.ModeSymlink != 0 {
		t.Errorf("expected SLSsteam shim to be a regular file, but found symlink")
	}
	if fi.Mode().Perm() != 0755 {
		t.Errorf("expected SLSsteam shim mode 0755, got %v", fi.Mode().Perm())
	}

	// Verify handheld / gaming mode symlinks
	binDir := filepath.Join(tempHome, ".local/bin")
	for _, alias := range []string{"steam-jupiter", "bazzite-steam"} {
		aliasPath := filepath.Join(binDir, alias)
		target, err := os.Readlink(aliasPath)
		if err != nil {
			t.Fatalf("expected symlink at %s: %v", aliasPath, err)
		}
		if target != "steam" {
			t.Errorf("expected %s to point to 'steam', got %s", aliasPath, target)
		}
	}

	// Verify environment.d dropin
	dropinFile := filepath.Join(tempHome, ".config/environment.d/60-stm.conf")
	dropinData, err := os.ReadFile(dropinFile)
	if err != nil {
		t.Fatalf("expected 60-stm.conf at %s: %v", dropinFile, err)
	}
	if !strings.Contains(string(dropinData), "PATH=${HOME}/.local/bin:${PATH}") {
		t.Errorf("expected 60-stm.conf to set PATH, got: %s", string(dropinData))
	}
}

func TestDeployEnvironmentDropin(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	if err := DeployEnvironmentDropin(); err != nil {
		t.Fatalf("DeployEnvironmentDropin failed: %v", err)
	}

	dropinFile := filepath.Join(tempHome, ".config/environment.d/60-stm.conf")
	dropinData, err := os.ReadFile(dropinFile)
	if err != nil {
		t.Fatalf("expected 60-stm.conf at %s: %v", dropinFile, err)
	}
	if !strings.Contains(string(dropinData), "PATH=${HOME}/.local/bin:${PATH}") {
		t.Errorf("expected 60-stm.conf to set PATH, got: %s", string(dropinData))
	}
}

func TestEnsureShellPathProfiles(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	bashrc := filepath.Join(tempHome, ".bashrc")
	_ = os.WriteFile(bashrc, []byte("# existing bashrc\n"), 0644)

	if err := EnsureShellPathProfiles(); err != nil {
		t.Fatalf("EnsureShellPathProfiles failed: %v", err)
	}

	data, err := os.ReadFile(bashrc)
	if err != nil {
		t.Fatalf("failed to read .bashrc: %v", err)
	}
	if !strings.Contains(string(data), `export PATH="$HOME/.local/bin:$PATH"`) {
		t.Errorf("expected PATH export in .bashrc, got: %s", string(data))
	}

	// Idempotency: second run shouldn't duplicate
	_ = EnsureShellPathProfiles()
	data2, _ := os.ReadFile(bashrc)
	if string(data) != string(data2) {
		t.Errorf("EnsureShellPathProfiles is not idempotent")
	}
}

func TestLauncherScriptGuards(t *testing.T) {
	if !strings.Contains(LauncherScript, "_STM_WRAPPER_ACTIVE") {
		t.Error("LauncherScript missing _STM_WRAPPER_ACTIVE anti-recursion guard")
	}
	if !strings.Contains(LauncherScript, "purge|doctor|fix|install|update|rollback|snapshot|status|cheevo|launch-hook") {
		t.Error("LauncherScript missing CLI command forwarder guard")
	}
	if !strings.Contains(LauncherScript, "stm launch-hook") {
		t.Error("LauncherScript missing background launch-hook invocation")
	}
	if !strings.Contains(LauncherScript, ".steam-enable-steamrt64-client") {
		t.Error("LauncherScript missing 64-bit Steam client alignment")
	}
	if !strings.Contains(LauncherScript, "STEAM_FORCE_CLIENT") {
		t.Error("LauncherScript missing STEAM_FORCE_CLIENT alignment")
	}
	if !strings.Contains(LauncherScript, "SLSM_KEEP_CEF_8080=1") {
		t.Error("LauncherScript missing SLSM_KEEP_CEF_8080 Decky coexistence flag")
	}
	if !strings.Contains(LauncherScript, ".decky_present") {
		t.Error("LauncherScript missing .decky_present check")
	}
	if !strings.Contains(LauncherScript, "PlayNotOwnedGames") {
		t.Error("LauncherScript missing PlayNotOwnedGames runtime enforcement")
	}
	if !strings.Contains(LauncherScript, "pattern-refresh") {
		t.Error("LauncherScript missing pattern-refresh invocation")
	}
	if !strings.Contains(LauncherScript, "safe_mode") {
		t.Error("LauncherScript missing safe_mode cleanup")
	}
	if !strings.Contains(LauncherScript, "UseWhitelist") {
		t.Error("LauncherScript missing UseWhitelist enforcement")
	}
	if strings.Contains(LauncherScript, `rm -f "$sroot/appcache/appinfo.vdf"`) {
		t.Error("LauncherScript must not delete appcache/appinfo.vdf")
	}
	if !strings.Contains(LauncherScript, `rm -f "$sroot/appcache/packageinfo.vdf"`) {
		t.Error("LauncherScript missing packageinfo.vdf purge on client update")
	}
}

func TestDeployDeckyCoexistence(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(slsDir, 0755)
	_ = os.MkdirAll(lumenDir, 0755)

	// When Decky is not installed
	DeployDeckyCoexistence()
	if _, err := os.Stat(filepath.Join(slsDir, ".decky_present")); err == nil {
		t.Error("expected .decky_present not to exist when Decky is not installed")
	}

	// Mock Decky Loader installation
	_ = os.MkdirAll(filepath.Join(tempHome, "homebrew/services/PluginLoader"), 0755)
	DeployDeckyCoexistence()

	if _, err := os.Stat(filepath.Join(slsDir, ".decky_present")); err != nil {
		t.Errorf("expected .decky_present in SLSsteam directory: %v", err)
	}
	if _, err := os.Stat(filepath.Join(lumenDir, ".decky_present")); err != nil {
		t.Errorf("expected .decky_present in Lumen directory: %v", err)
	}
}

func TestDeploySteamOSLauncherDropinNoOpOnNonSteamOS(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// On non-SteamOS machines without /usr/lib/steamos/steam-launcher, DeploySteamOSLauncherDropin is a no-op
	if _, err := os.Stat("/usr/lib/steamos/steam-launcher"); err != nil {
		if err := DeploySteamOSLauncherDropin(); err != nil {
			t.Fatalf("unexpected error on non-SteamOS: %v", err)
		}
		dropinFile := filepath.Join(tempHome, ".config/systemd/user/steam-launcher.service.d/60-stm.conf")
		if _, err := os.Stat(dropinFile); err == nil {
			t.Error("expected dropin NOT to be created when /usr/lib/steamos/steam-launcher does not exist")
		}
	}
}

func TestIsLocalBinInPath(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	binDir := filepath.Join(tempHome, ".local/bin")

	t.Setenv("PATH", "/usr/bin:/bin")
	if IsLocalBinInPath() {
		t.Error("expected IsLocalBinInPath to be false when not in PATH")
	}

	t.Setenv("PATH", binDir+":/usr/bin:/bin")
	if !IsLocalBinInPath() {
		t.Error("expected IsLocalBinInPath to be true when in PATH")
	}
}

func TestIsSystemdRunning(t *testing.T) {
	// Call IsSystemdRunning to verify it executes cleanly without panic
	_ = IsSystemdRunning()
}
