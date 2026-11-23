package doctor

import (
	"os"
	"path/filepath"
	"testing"

	"stm/internal/steam"
	"stm/internal/wrapper"
)

func TestDoctorDetectsSLSsteamPatternFailure(t *testing.T) {
	origIsSteamRunning := steam.IsSteamRunning
	steam.IsSteamRunning = func() bool { return false }
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(filepath.Join(mockSteam, "package"), 0755)
	_ = os.WriteFile(filepath.Join(mockSteam, ".cef-enable-remote-debugging"), []byte(""), 0644)
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-enable-steamrt64-client"), []byte(""), 0644)

	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	_ = os.MkdirAll(slsDir, 0755)
	dummyELF := make([]byte, 64)
	copy(dummyELF[0:4], []byte{0x7f, 'E', 'L', 'F'})
	dummyELF[4] = 2
	dummyELF[5] = 1
	dummyELF[6] = 1
	_ = os.WriteFile(filepath.Join(slsDir, "SLSsteam.so"), dummyELF, 0755)

	crDir := filepath.Join(tempHome, ".local/share/CloudRedirect")
	_ = os.MkdirAll(crDir, 0755)
	_ = os.WriteFile(filepath.Join(crDir, "cloud_redirect.so"), dummyELF, 0755)

	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(filepath.Join(lumenDir, "luatools"), 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "lumen"), []byte("#!/bin/sh\n"), 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "luatools/plugin.json"), []byte("{}"), 0644)

	slsCfgDir := filepath.Join(tempHome, ".config/SLSsteam")
	_ = os.MkdirAll(slsCfgDir, 0755)
	_ = os.WriteFile(filepath.Join(slsCfgDir, "config.yaml"), []byte("PlayNotOwnedGames: yes\nDisableCloud: no\n"), 0644)

	_ = wrapper.DeployUserLauncher()
	t.Setenv("PATH", wrapper.GetLocalBinDir()+":"+os.Getenv("PATH"))

	// Write aborted SLSsteam log
	_ = os.WriteFile(filepath.Join(tempHome, ".SLSsteam.log"), []byte(
		"[Info] buildid: SLSsteam.so d7ff58093d206ebba2fc220dfe0fdacf8c2e1a81\n"+
			"[Warn] Failed to find all patterns! Aborting...\n",
	), 0644)

	issues := RunDoctor()
	if issues != 1 {
		t.Fatalf("expected 1 issue when ~/.SLSsteam.log reports pattern failure, got %d", issues)
	}
}
