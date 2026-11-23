package doctor

import (
	"os"
	"path/filepath"
	"testing"

	"stm/internal/steam"
	"stm/internal/wrapper"
)

func TestRunDoctor(t *testing.T) {
	origIsSteamRunning := steam.IsSteamRunning
	steam.IsSteamRunning = func() bool { return false }
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// 1. Empty environment: doctor should detect issues
	issues := RunDoctor()
	if issues == 0 {
		t.Error("expected doctor to find issues in empty environment, got 0")
	}

	// 2. Setup mock healthy environment
	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(filepath.Join(mockSteam, "package"), 0755)
	_ = os.WriteFile(filepath.Join(mockSteam, ".cef-enable-remote-debugging"), []byte(""), 0644)
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-enable-steamrt64-client"), []byte(""), 0644)

	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	_ = os.MkdirAll(slsDir, 0755)
	// Write dummy 64-bit ELF for SLSsteam
	dummyELF := make([]byte, 64)
	copy(dummyELF[0:4], []byte{0x7f, 'E', 'L', 'F'})
	dummyELF[4] = 2 // ELFCLASS64
	dummyELF[5] = 1 // ELFDATA2LSB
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

	// Doctor should now report 0 issues
	issues = RunDoctor()
	if issues != 0 {
		t.Errorf("expected 0 issues in configured environment, got %d", issues)
	}
}

func TestDoctorArchitectureMismatch(t *testing.T) {
	origIsSteamRunning := steam.IsSteamRunning
	steam.IsSteamRunning = func() bool { return false }
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(filepath.Join(mockSteam, "package"), 0755)
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-enable-steamrt64-client"), []byte(""), 0644)
	_ = os.WriteFile(filepath.Join(mockSteam, ".cef-enable-remote-debugging"), []byte(""), 0644)

	// Deploy 32-bit CloudRedirect on 64-bit Steam
	crDir := filepath.Join(tempHome, ".local/share/CloudRedirect")
	_ = os.MkdirAll(crDir, 0755)
	// Write minimal 32-bit ELF header
	elf32 := make([]byte, 52)
	copy(elf32[0:4], []byte{0x7f, 'E', 'L', 'F'})
	elf32[4] = 1 // ELFCLASS32
	elf32[5] = 1 // ELFDATA2LSB
	elf32[6] = 1 // EV_CURRENT
	_ = os.WriteFile(filepath.Join(crDir, "cloud_redirect.so"), elf32, 0755)

	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(filepath.Join(lumenDir, "luatools"), 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "lumen"), []byte("#!/bin/sh\n"), 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "luatools/plugin.json"), []byte("{}"), 0644)

	slsCfgDir := filepath.Join(tempHome, ".config/SLSsteam")
	_ = os.MkdirAll(slsCfgDir, 0755)
	_ = os.WriteFile(filepath.Join(slsCfgDir, "config.yaml"), []byte("PlayNotOwnedGames: yes\nDisableCloud: no\n"), 0644)

	_ = wrapper.DeployUserLauncher()
	t.Setenv("PATH", wrapper.GetLocalBinDir()+":"+os.Getenv("PATH"))

	// Doctor should detect architecture mismatch issue for CloudRedirect
	issues := RunDoctor()
	if issues == 0 {
		t.Error("expected doctor to flag architecture mismatch, but got 0 issues")
	}
}

func TestDoctorArchitectureDisabled64With64Hooks(t *testing.T) {
	origIsSteamRunning := steam.IsSteamRunning
	steam.IsSteamRunning = func() bool { return false }
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(filepath.Join(mockSteam, "package"), 0755)
	_ = os.WriteFile(filepath.Join(mockSteam, ".cef-enable-remote-debugging"), []byte(""), 0644)
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-disable-steamrt64-client"), []byte(""), 0644)

	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	_ = os.MkdirAll(slsDir, 0755)
	dummyELF := make([]byte, 64)
	copy(dummyELF[0:4], []byte{0x7f, 'E', 'L', 'F'})
	dummyELF[4] = 2 // ELFCLASS64
	dummyELF[5] = 1
	dummyELF[6] = 1
	_ = os.WriteFile(filepath.Join(slsDir, "SLSsteam.so"), dummyELF, 0755)

	issues := RunDoctor()
	if issues == 0 {
		t.Error("expected doctor to detect disabled 64-bit Steam with 64-bit hooks, got 0 issues")
	}
}

func TestDoctorCEFFalsePositivePrevention(t *testing.T) {
	origIsSteamRunning := steam.IsSteamRunning
	origIsSteamWebHelper := steam.IsSteamWebHelperRunning
	steam.IsSteamRunning = func() bool { return true }
	steam.IsSteamWebHelperRunning = func() bool { return true }
	defer func() {
		steam.IsSteamRunning = origIsSteamRunning
		steam.IsSteamWebHelperRunning = origIsSteamWebHelper
	}()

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
	dummyELF[4] = 2 // ELFCLASS64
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

	// Even though port 8080 is not listening, because .cef-enable-remote-debugging is present,
	// doctor must NOT flag it as an issue (false positive prevention).
	issues := RunDoctor()
	if issues != 0 {
		t.Errorf("expected 0 issues when CEF marker is present but port not yet responding, got %d", issues)
	}

	// Now test when steamwebhelper is initializing / not running
	steam.IsSteamWebHelperRunning = func() bool { return false }
	issues = RunDoctor()
	if issues != 0 {
		t.Errorf("expected 0 issues when steamwebhelper is initializing, got %d", issues)
	}
}

func TestDoctorDeckyCoexistenceCheck(t *testing.T) {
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
	dummyELF[4] = 2 // ELFCLASS64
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

	// Simulate Decky Loader installed
	_ = os.MkdirAll(filepath.Join(tempHome, "homebrew/services/PluginLoader"), 0755)

	// Marker missing -> 1 issue
	issues := RunDoctor()
	if issues != 1 {
		t.Errorf("expected 1 issue when Decky is present but marker is missing, got %d", issues)
	}

	// Add marker -> 0 issues
	_ = os.WriteFile(filepath.Join(slsDir, ".decky_present"), []byte(""), 0644)
	issues = RunDoctor()
	if issues != 0 {
		t.Errorf("expected 0 issues when Decky marker is present, got %d", issues)
	}
}

func TestDoctorLibraryInjectHookCheck(t *testing.T) {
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
	dummyELF[4] = 2 // ELFCLASS64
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

	// Create 64-bit library-inject.so embedding /usr/lib32
	badELF := append(dummyELF, []byte("some text with /usr/lib32 embedded")...)
	_ = os.WriteFile(filepath.Join(slsDir, "library-inject.so"), badELF, 0755)

	issues := RunDoctor()
	if issues != 1 {
		t.Errorf("expected 1 issue for library-inject.so referencing /usr/lib32, got %d", issues)
	}
}
