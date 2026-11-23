package steam

import (
	"encoding/binary"
	"os"
	"path/filepath"
	"testing"
)

func createMinimalELF(t *testing.T, class int) string {
	t.Helper()
	tmp := filepath.Join(t.TempDir(), "test.elf")

	var header []byte
	if class == 32 {
		header = make([]byte, 52)
		// e_ident
		copy(header[0:4], []byte{0x7f, 'E', 'L', 'F'})
		header[4] = 1 // ELFCLASS32
		header[5] = 1 // ELFDATA2LSB
		header[6] = 1 // EV_CURRENT
		header[7] = 0 // ELFOSABI_NONE
		binary.LittleEndian.PutUint16(header[16:18], 2)  // ET_EXEC
		binary.LittleEndian.PutUint16(header[18:20], 3)  // EM_386
		binary.LittleEndian.PutUint32(header[20:24], 1)  // EV_CURRENT
		binary.LittleEndian.PutUint16(header[40:42], 52) // e_ehsize
	} else {
		header = make([]byte, 64)
		// e_ident
		copy(header[0:4], []byte{0x7f, 'E', 'L', 'F'})
		header[4] = 2 // ELFCLASS64
		header[5] = 1 // ELFDATA2LSB
		header[6] = 1 // EV_CURRENT
		header[7] = 0 // ELFOSABI_NONE
		binary.LittleEndian.PutUint16(header[16:18], 2)  // ET_EXEC
		binary.LittleEndian.PutUint16(header[18:20], 62) // EM_X86_64
		binary.LittleEndian.PutUint32(header[20:24], 1)  // EV_CURRENT
		binary.LittleEndian.PutUint16(header[52:54], 64) // e_ehsize
	}

	if err := os.WriteFile(tmp, header, 0755); err != nil {
		t.Fatalf("failed to write mock ELF: %v", err)
	}
	return tmp
}

func TestDetectElfClass(t *testing.T) {
	elf32 := createMinimalELF(t, 32)
	class32, err := DetectElfClass(elf32)
	if err != nil {
		t.Fatalf("failed to detect 32-bit ELF: %v", err)
	}
	if class32 != 32 {
		t.Errorf("expected ELF class 32, got %d", class32)
	}

	elf64 := createMinimalELF(t, 64)
	class64, err := DetectElfClass(elf64)
	if err != nil {
		t.Fatalf("failed to detect 64-bit ELF: %v", err)
	}
	if class64 != 64 {
		t.Errorf("expected ELF class 64, got %d", class64)
	}

	// Non-ELF file should error
	nonElf := filepath.Join(t.TempDir(), "not_an_elf.txt")
	_ = os.WriteFile(nonElf, []byte("hello world"), 0644)
	_, err = DetectElfClass(nonElf)
	if err == nil {
		t.Error("expected error for non-ELF file, got nil")
	}
}

func TestFindSteamDir(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// When no steam directory exists
	_, err := FindSteamDir()
	if err == nil {
		t.Error("expected error when no Steam dir exists, got nil")
	}

	// Create mock .local/share/Steam
	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	if err := os.MkdirAll(mockSteam, 0755); err != nil {
		t.Fatal(err)
	}

	found, err := FindSteamDir()
	if err != nil {
		t.Fatalf("failed to find Steam dir: %v", err)
	}
	if found != mockSteam {
		t.Errorf("expected %s, got %s", mockSteam, found)
	}
}

func TestEnsureCEFDebugFiles(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(mockSteam, 0755)

	EnsureCEFDebugFiles(mockSteam)

	marker := filepath.Join(mockSteam, ".cef-enable-remote-debugging")
	if _, err := os.Stat(marker); os.IsNotExist(err) {
		t.Errorf("expected marker file %s to exist", marker)
	}
}

func TestUnlockPackageDir(t *testing.T) {
	tempDir := t.TempDir()
	pkgDir := filepath.Join(tempDir, "package")
	_ = os.MkdirAll(pkgDir, 0555)

	// Ensure directory is currently read-only
	testFile := filepath.Join(pkgDir, "test.txt")
	if err := os.WriteFile(testFile, []byte("fail"), 0644); err == nil {
		t.Log("Note: running as root or FS ignored 0555, continuing test")
		_ = os.Remove(testFile)
	}

	if err := UnlockPackageDir(tempDir); err != nil {
		t.Fatalf("UnlockPackageDir failed: %v", err)
	}

	// Must be writable now
	if err := os.WriteFile(testFile, []byte("success"), 0644); err != nil {
		t.Errorf("package dir is still not writable: %v", err)
	}
}

func TestClearLocks(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	stateDir := filepath.Join(tempHome, ".local/state/slsteam-moon")
	_ = os.MkdirAll(stateDir, 0755)

	safeMode := filepath.Join(stateDir, "safe_mode")
	safeModeUser := filepath.Join(stateDir, "safe_mode.user")
	safeModeCustom := filepath.Join(stateDir, "safe_mode.custom")
	failCount := filepath.Join(stateDir, "boot_fail_count")

	_ = os.WriteFile(safeMode, []byte("1"), 0644)
	_ = os.WriteFile(safeModeUser, []byte("1"), 0644)
	_ = os.WriteFile(safeModeCustom, []byte("1"), 0644)
	_ = os.WriteFile(failCount, []byte("5\n"), 0644)

	ClearLocks(tempHome)

	if _, err := os.Stat(safeMode); !os.IsNotExist(err) {
		t.Error("safe_mode was not removed")
	}
	if _, err := os.Stat(safeModeUser); !os.IsNotExist(err) {
		t.Error("safe_mode.user was not removed")
	}
	if _, err := os.Stat(safeModeCustom); !os.IsNotExist(err) {
		t.Error("safe_mode.custom was not removed")
	}

	data, err := os.ReadFile(failCount)
	if err != nil {
		t.Fatalf("failed to read boot_fail_count: %v", err)
	}
	if string(data) != "0\n" {
		t.Errorf("expected boot_fail_count '0\\n', got '%s'", string(data))
	}
}

func TestClearAppCache(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	appcacheDir := filepath.Join(mockSteam, "appcache")
	_ = os.MkdirAll(appcacheDir, 0755)

	appinfo := filepath.Join(appcacheDir, "appinfo.vdf")
	pkginfo := filepath.Join(appcacheDir, "packageinfo.vdf")
	_ = os.WriteFile(appinfo, []byte("data"), 0644)
	_ = os.WriteFile(pkginfo, []byte("data"), 0644)

	ClearAppCache(mockSteam)

	if _, err := os.Stat(appinfo); err != nil {
		t.Errorf("appinfo.vdf should be preserved by ClearAppCache: %v", err)
	}
	if _, err := os.Stat(pkginfo); !os.IsNotExist(err) {
		t.Error("packageinfo.vdf was not removed by ClearAppCache")
	}
}

func TestIsLauncherShim(t *testing.T) {
	tmpDir := t.TempDir()

	shimFile := filepath.Join(tmpDir, "shim")
	_ = os.WriteFile(shimFile, []byte("#!/bin/sh\n# slsteam-moon system launcher shim\nexec /usr/bin/steam\n"), 0755)
	if !isLauncherShim(shimFile) {
		t.Error("expected isLauncherShim to return true for shim")
	}

	normalFile := filepath.Join(tmpDir, "normal")
	_ = os.WriteFile(normalFile, []byte("#!/bin/sh\necho 'hello world'\n"), 0755)
	if isLauncherShim(normalFile) {
		t.Error("expected isLauncherShim to return false for standard file")
	}
}

func TestEnableAndDisableSteam64(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(mockSteam, 0755)

	// 1. Enable 64-bit
	EnableSteam64(mockSteam)
	enableMarker := filepath.Join(mockSteam, ".steam-enable-steamrt64-client")
	disableMarker := filepath.Join(mockSteam, ".steam-disable-steamrt64-client")
	if _, err := os.Stat(enableMarker); os.IsNotExist(err) {
		t.Error("EnableSteam64 failed to create .steam-enable-steamrt64-client")
	}
	if _, err := os.Stat(disableMarker); !os.IsNotExist(err) {
		t.Error("EnableSteam64 failed to remove .steam-disable-steamrt64-client")
	}

	// 2. Disable 64-bit (switch to 32-bit)
	DisableSteam64(mockSteam)
	if _, err := os.Stat(disableMarker); os.IsNotExist(err) {
		t.Error("DisableSteam64 failed to create .steam-disable-steamrt64-client")
	}
	if _, err := os.Stat(enableMarker); !os.IsNotExist(err) {
		t.Error("DisableSteam64 failed to remove .steam-enable-steamrt64-client")
	}
}

func TestCleanBlockingSteamCfg(t *testing.T) {
	tmpDir := t.TempDir()

	cfgPath := filepath.Join(tmpDir, "steam.cfg")
	initialContent := "BootStrapperInhibitAll=enable\nBootStrapperForceSelfUpdate=disable\nSomeOtherConfig=value\n"
	_ = os.WriteFile(cfgPath, []byte(initialContent), 0644)

	if !HasBlockingSteamCfg(tmpDir) {
		t.Error("expected HasBlockingSteamCfg to return true")
	}

	cleaned, err := CleanBlockingSteamCfg(tmpDir)
	if err != nil {
		t.Fatalf("CleanBlockingSteamCfg failed: %v", err)
	}
	if !cleaned {
		t.Error("expected CleanBlockingSteamCfg to report true for cleaned file")
	}

	if HasBlockingSteamCfg(tmpDir) {
		t.Error("expected HasBlockingSteamCfg to return false after cleaning")
	}

	data, _ := os.ReadFile(cfgPath)
	if string(data) != "SomeOtherConfig=value\n" {
		t.Errorf("unexpected content after cleaning: %q", string(data))
	}

	// Now clean when file only contains blocking directives -> file should be deleted
	_ = os.WriteFile(cfgPath, []byte("BootStrapperInhibitAll=enable\n"), 0644)
	cleaned, _ = CleanBlockingSteamCfg(tmpDir)
	if !cleaned {
		t.Error("expected cleaned to be true")
	}
	if _, err := os.Stat(cfgPath); !os.IsNotExist(err) {
		t.Error("expected steam.cfg to be deleted when only blocking directives were present")
	}
}

func TestCheckCEFPortDynamic(t *testing.T) {
	origDiscover := DiscoverSteamWebHelperPort
	DiscoverSteamWebHelperPort = func() int { return 0 }
	defer func() { DiscoverSteamWebHelperPort = origDiscover }()

	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(lumenDir, 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "cef_port"), []byte("9222\n"), 0644)

	// Since nothing is listening on 9222, CheckCEFPort should return (false, 9222)
	isOpen, port := CheckCEFPort()
	if isOpen {
		t.Error("expected CheckCEFPort to return false when nothing listening")
	}
	if port != 9222 {
		t.Errorf("expected attempted port 9222, got %d", port)
	}
}
