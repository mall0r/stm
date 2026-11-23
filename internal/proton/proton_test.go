package proton

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestNormalizeDLLName(t *testing.T) {
	cases := []struct {
		input    string
		expected string
		wantErr  bool
	}{
		{"version.dll", "version", false},
		{"VERSION.DLL", "version", false},
		{"dxgi", "dxgi", false},
		{"path/to/winmm.dll", "winmm", false},
		{"winmm=n,b", "winmm", false},
		{"", "", true},
		{"invalid name*!", "", true},
	}

	for _, c := range cases {
		out, err := NormalizeDLLName(c.input)
		if (err != nil) != c.wantErr {
			t.Errorf("NormalizeDLLName(%q) err = %v, wantErr = %v", c.input, err, c.wantErr)
		}
		if out != c.expected {
			t.Errorf("NormalizeDLLName(%q) = %q, expected %q", c.input, out, c.expected)
		}
	}
}

func TestDllOverrides(t *testing.T) {
	opts := `WINEDLLOVERRIDES="version=n,b;dxgi=n,b" %command%`
	overrides := ParseDllOverrides(opts)
	if len(overrides) != 2 || overrides[0] != "version=n,b" || overrides[1] != "dxgi=n,b" {
		t.Fatalf("ParseDllOverrides failed, got: %v", overrides)
	}

	if !HasDllOverride(opts, "version") || !HasDllOverride(opts, "dxgi") {
		t.Errorf("HasDllOverride failed for existing DLLs")
	}
	if HasDllOverride(opts, "winmm") {
		t.Errorf("HasDllOverride returned true for missing DLL")
	}

	// Add winmm
	newOpts, err := SetDllOverrideOption(opts, "winmm", true)
	if err != nil {
		t.Fatalf("SetDllOverrideOption failed: %v", err)
	}
	if !HasDllOverride(newOpts, "winmm") {
		t.Errorf("SetDllOverrideOption failed to add winmm: %s", newOpts)
	}

	// Remove version
	newOpts, err = SetDllOverrideOption(newOpts, "version", false)
	if err != nil {
		t.Fatalf("SetDllOverrideOption remove failed: %v", err)
	}
	if HasDllOverride(newOpts, "version") {
		t.Errorf("SetDllOverrideOption failed to remove version: %s", newOpts)
	}
}

func TestExecRedirect(t *testing.T) {
	installDir := "/tmp/mock_game"
	shippingExe := "PBZero/Binaries/Win64/PBZero-Win64-Shipping.exe"

	opts, err := SetExecRedirectOption("%command%", installDir, shippingExe)
	if err != nil {
		t.Fatalf("SetExecRedirectOption failed: %v", err)
	}

	if !strings.Contains(opts, shippingExe) {
		t.Fatalf("expected redirect to contain %s, got: %s", shippingExe, opts)
	}

	parsed := ParseExecRedirectOption(opts, installDir)
	if parsed != shippingExe {
		t.Fatalf("ParseExecRedirectOption = %q, want %q", parsed, shippingExe)
	}

	// Clear redirect
	cleared, err := SetExecRedirectOption(opts, installDir, "")
	if err != nil {
		t.Fatalf("failed to clear redirect: %v", err)
	}
	if strings.Contains(cleared, ExecRedirectScript) {
		t.Fatalf("cleared opts still has redirect: %s", cleared)
	}
}

func TestScanProtonInfoAndAutofix(t *testing.T) {
	tmpDir := t.TempDir()

	// Simulate Phantom Blade Zero directory structure
	// Root launcher stub
	_ = os.WriteFile(filepath.Join(tmpDir, "PBZero.exe"), []byte("stub"), 0755)

	// Shipping binary in subfolder
	binDir := filepath.Join(tmpDir, "PBZero/Binaries/Win64")
	_ = os.MkdirAll(binDir, 0755)
	shippingPath := filepath.Join(binDir, "PBZero-Win64-Shipping.exe")
	_ = os.WriteFile(shippingPath, []byte("shipping_real_engine_code"), 0755)

	// OnlineFix/Goldberg proxy DLL
	_ = os.WriteFile(filepath.Join(binDir, "version.dll"), []byte("proxy_dll"), 0644)

	info := ScanProtonInfo(tmpDir, "%command%")

	if len(info.MissingOverrides) == 0 || info.MissingOverrides[0] != "version" {
		t.Errorf("expected missing override 'version', got: %v", info.MissingOverrides)
	}

	if info.SuggestedExe != "PBZero/Binaries/Win64/PBZero-Win64-Shipping.exe" {
		t.Errorf("expected suggested exe 'PBZero/Binaries/Win64/PBZero-Win64-Shipping.exe', got %q", info.SuggestedExe)
	}

	// Apply autofix
	fixedOpts, added, err := ApplyProtonAutofix(tmpDir, "%command%")
	if err != nil {
		t.Fatalf("ApplyProtonAutofix failed: %v", err)
	}

	if !strings.Contains(fixedOpts, "WINEDLLOVERRIDES=\"version=n,b\"") {
		t.Errorf("fixed opts missing WINEDLLOVERRIDES: %s", fixedOpts)
	}

	if !strings.Contains(fixedOpts, "PBZero-Win64-Shipping.exe") {
		t.Errorf("fixed opts missing redirected executable: %s", fixedOpts)
	}

	if len(added) < 2 {
		t.Errorf("expected at least 2 added actions (override + redirect), got %v", added)
	}
}

func TestAutoFixApp(t *testing.T) {
	tempSteam := t.TempDir()

	// Mock game install dir
	gameDir := filepath.Join(tempSteam, "steamapps/common/TestGame")
	_ = os.MkdirAll(gameDir, 0755)
	_ = os.WriteFile(filepath.Join(gameDir, "TestGame.exe"), []byte("exe"), 0755)
	_ = os.WriteFile(filepath.Join(gameDir, "version.dll"), []byte("proxy"), 0644)

	// Mock appmanifest
	manifestPath := filepath.Join(tempSteam, "steamapps/appmanifest_888.acf")
	_ = os.WriteFile(manifestPath, []byte(`"AppState" { "appid" "888" "installdir" "TestGame" }`), 0644)

	// Mock userdata localconfig
	userCfgDir := filepath.Join(tempSteam, "userdata/12345/config")
	_ = os.MkdirAll(userCfgDir, 0755)
	userCfg := filepath.Join(userCfgDir, "localconfig.vdf")
	_ = os.WriteFile(userCfg, []byte(`"UserLocalConfigStore" { "Software" { "Valve" { "Steam" { "apps" { "888" { "LaunchOptions" "" } } } } } }`), 0644)

	info, added, err := AutoFixApp(tempSteam, 888)
	if err != nil {
		t.Fatalf("AutoFixApp failed: %v", err)
	}
	if info == nil {
		t.Fatalf("expected non-nil ProtonInfo")
	}
	if len(added) == 0 {
		t.Errorf("expected added overrides, got 0")
	}

	data, err := os.ReadFile(userCfg)
	if err != nil {
		t.Fatalf("failed to read userCfg: %v", err)
	}
	if !strings.Contains(string(data), "WINEDLLOVERRIDES") {
		t.Errorf("expected localconfig.vdf to contain WINEDLLOVERRIDES, got: %s", string(data))
	}

	// Test AutoFixAllApps
	summaries, scanned, err := AutoFixAllApps(tempSteam)
	if err != nil {
		t.Fatalf("AutoFixAllApps failed: %v", err)
	}
	if scanned != 1 {
		t.Errorf("expected 1 scanned app, got %d", scanned)
	}
	// App 888 is already configured so added should be 0
	if len(summaries) != 0 {
		t.Errorf("expected 0 new fixes since already fixed, got %d", len(summaries))
	}
}
