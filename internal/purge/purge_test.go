package purge

import (
	"os"
	"path/filepath"
	"testing"

	"stm/internal/config"
	"stm/internal/wrapper"
)

func TestDoPurge(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Set up mock Steam environment
	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(mockSteam, 0755)
	mockPkg := filepath.Join(mockSteam, "package")
	_ = os.Mkdir(mockPkg, 0755)
	_ = os.Chmod(mockPkg, 0555)

	steamCfg := filepath.Join(mockSteam, "Steam.cfg")
	_ = os.WriteFile(steamCfg, []byte("BootStrapperInhibitAll=enable\n"), 0644)

	// Mock SteamOS launcher drop-in
	steamosDropinDir := filepath.Join(tempHome, ".config/systemd/user/steam-launcher.service.d")
	_ = os.MkdirAll(steamosDropinDir, 0755)
	steamosDropin := filepath.Join(steamosDropinDir, "60-stm.conf")
	_ = os.WriteFile(steamosDropin, []byte("# dropin\n"), 0644)

	// Deploy wrapper
	if err := wrapper.DeployUserLauncher(); err != nil {
		t.Fatalf("DeployUserLauncher failed: %v", err)
	}
	wPath := wrapper.GetWrapperPath()
	if _, err := os.Stat(wPath); err != nil {
		t.Fatalf("wrapper not found before purge: %v", err)
	}

	// Create dummy SLSsteam and Lumen dirs
	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(slsDir, 0755)
	_ = os.MkdirAll(lumenDir, 0755)

	// Save active state
	_ = config.SaveState(&config.State{ActiveArch: "x86_64"})

	// Perform purge
	if err := DoPurge(); err != nil {
		t.Fatalf("DoPurge failed: %v", err)
	}

	// Verify wrapper removed
	if _, err := os.Stat(wPath); !os.IsNotExist(err) {
		t.Error("wrapper was not removed during purge")
	}

	binDir := wrapper.GetLocalBinDir()
	for _, alias := range []string{"steam-jupiter", "bazzite-steam"} {
		aliasPath := filepath.Join(binDir, alias)
		if _, err := os.Lstat(aliasPath); !os.IsNotExist(err) {
			t.Errorf("handheld alias %s was not removed during purge", alias)
		}
	}

	envConf := filepath.Join(tempHome, ".config/environment.d/60-stm.conf")
	if _, err := os.Stat(envConf); err == nil {
		t.Error("environment drop-in was not removed during purge")
	}

	if _, err := os.Stat(steamosDropin); err == nil {
		t.Error("SteamOS launcher drop-in was not removed during purge")
	}

	// Verify Steam.cfg removed
	if _, err := os.Stat(steamCfg); !os.IsNotExist(err) {
		t.Error("Steam.cfg was not removed during purge")
	}

	// Verify package folder is writable
	testFile := filepath.Join(mockPkg, "write_test")
	if err := os.WriteFile(testFile, []byte("ok"), 0644); err != nil {
		t.Errorf("package directory remained locked after purge: %v", err)
	}

	// Verify tool dirs removed
	if _, err := os.Stat(slsDir); !os.IsNotExist(err) {
		t.Error("SLSsteam directory was not removed")
	}
	if _, err := os.Stat(lumenDir); !os.IsNotExist(err) {
		t.Error("Lumen directory was not removed")
	}

	// Verify state reset
	st, _ := config.LoadState()
	if st.ActiveArch != "unmanaged" {
		t.Errorf("expected state to reset to 'unmanaged', got '%s'", st.ActiveArch)
	}
}
