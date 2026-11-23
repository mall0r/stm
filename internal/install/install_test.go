package install

import (
	"archive/zip"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"stm/internal/config"
	"stm/internal/steam"
	"stm/internal/wrapper"
)

func TestDownloadAndVerify(t *testing.T) {
	payload := []byte("this is simulated binary data for testing")
	h := sha256.Sum256(payload)
	expectedSHA := hex.EncodeToString(h[:])

	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/fail" {
			http.Error(w, "not found", http.StatusNotFound)
			return
		}
		_, _ = w.Write(payload)
	}))
	defer server.Close()

	destDir := t.TempDir()

	// 1. Valid download
	destSuccess := filepath.Join(destDir, "success.bin")
	if err := DownloadAndVerify(server.URL+"/ok", destSuccess, expectedSHA); err != nil {
		t.Fatalf("DownloadAndVerify failed on valid request: %v", err)
	}
	readData, _ := os.ReadFile(destSuccess)
	if !bytes.Equal(readData, payload) {
		t.Errorf("downloaded content mismatch")
	}

	// 2. Corrupted checksum
	destBad := filepath.Join(destDir, "bad.bin")
	err := DownloadAndVerify(server.URL+"/ok", destBad, "0000000000000000000000000000000000000000000000000000000000000000")
	if err == nil {
		t.Error("expected checksum error, got nil")
	}
	if _, err := os.Stat(destBad); !os.IsNotExist(err) {
		t.Error("corrupted download was not cleaned up")
	}

	// 3. HTTP 404 error
	dest404 := filepath.Join(destDir, "404.bin")
	err = DownloadAndVerify(server.URL+"/fail", dest404, "")
	if err == nil {
		t.Error("expected HTTP error on 404, got nil")
	}
}

func TestExtractZip(t *testing.T) {
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)

	// Add a directory
	_, err := zw.Create("subdir/")
	if err != nil {
		t.Fatal(err)
	}

	// Add a regular file
	f1, err := zw.Create("subdir/data.txt")
	if err != nil {
		t.Fatal(err)
	}
	_, _ = f1.Write([]byte("hello world"))

	// Add an executable file
	f2, err := zw.Create("subdir/runner.sh")
	if err != nil {
		t.Fatal(err)
	}
	_, _ = f2.Write([]byte("#!/bin/sh\necho ok\n"))

	_ = zw.Close()

	zipFile := filepath.Join(t.TempDir(), "archive.zip")
	if err := os.WriteFile(zipFile, buf.Bytes(), 0644); err != nil {
		t.Fatal(err)
	}

	extractTarget := filepath.Join(t.TempDir(), "output")
	if err := ExtractZip(zipFile, extractTarget); err != nil {
		t.Fatalf("ExtractZip failed: %v", err)
	}

	// Check content
	content, err := os.ReadFile(filepath.Join(extractTarget, "subdir/data.txt"))
	if err != nil || string(content) != "hello world" {
		t.Errorf("extracted content mismatch: %v", err)
	}

	// Check script permissions
	scriptFi, err := os.Stat(filepath.Join(extractTarget, "subdir/runner.sh"))
	if err != nil || (scriptFi.Mode()&0111 == 0) {
		t.Errorf("expected runner.sh to be executable: %v", err)
	}
}

func TestExtractZipSlip(t *testing.T) {
	var buf bytes.Buffer
	zw := zip.NewWriter(&buf)

	f, err := zw.Create("../escaped.txt")
	if err != nil {
		t.Fatal(err)
	}
	_, _ = f.Write([]byte("malicious content"))
	_ = zw.Close()

	zipFile := filepath.Join(t.TempDir(), "slip.zip")
	_ = os.WriteFile(zipFile, buf.Bytes(), 0644)

	baseDir := t.TempDir()
	extractTarget := filepath.Join(baseDir, "target")

	_ = ExtractZip(zipFile, extractTarget)

	escapedFile := filepath.Join(baseDir, "escaped.txt")
	if _, err := os.Stat(escapedFile); !os.IsNotExist(err) {
		t.Error("Zip slip protection failed: file was written outside target directory!")
	}
}

func TestSnapshotAndRollback(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	slsDir := filepath.Join(tempHome, ".local/share/SLSsteam")
	lumenDir := filepath.Join(tempHome, ".local/share/Lumen")
	_ = os.MkdirAll(slsDir, 0755)
	_ = os.MkdirAll(lumenDir, 0755)

	_ = os.WriteFile(filepath.Join(slsDir, "SLSsteam.so"), []byte("original-sls"), 0755)
	_ = os.WriteFile(filepath.Join(lumenDir, "lumen"), []byte("original-lumen"), 0755)

	// Create snapshot
	snapID, err := CreateSnapshot()
	if err != nil {
		t.Fatalf("CreateSnapshot failed: %v", err)
	}
	if snapID == "" {
		t.Fatal("expected non-empty snapID")
	}

	// Mutate files
	_ = os.WriteFile(filepath.Join(slsDir, "SLSsteam.so"), []byte("corrupted-sls"), 0755)
	_ = os.Remove(filepath.Join(lumenDir, "lumen"))

	// Rollback
	if err := Rollback(); err != nil {
		t.Fatalf("Rollback failed: %v", err)
	}

	// Verify restored files
	restoredSLS, err := os.ReadFile(filepath.Join(slsDir, "SLSsteam.so"))
	if err != nil || string(restoredSLS) != "original-sls" {
		t.Errorf("SLSsteam was not restored correctly: %s", string(restoredSLS))
	}

	restoredLumen, err := os.ReadFile(filepath.Join(lumenDir, "lumen"))
	if err != nil || string(restoredLumen) != "original-lumen" {
		t.Errorf("Lumen was not restored correctly: %s", string(restoredLumen))
	}
}

func TestDetectActiveSteamArch(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(mockSteam, 0755)

	// When .steam-enable-steamrt64-client exists
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-enable-steamrt64-client"), []byte(""), 0644)
	arch := DetectActiveSteamArch()
	if arch != "x86_64" {
		t.Errorf("expected x86_64 when 64-bit marker present, got %s", arch)
	}
}

func TestFixEnvironment(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	mockSteam := filepath.Join(tempHome, ".local/share/Steam")
	_ = os.MkdirAll(mockSteam, 0755)
	_ = os.WriteFile(filepath.Join(mockSteam, "Steam.cfg"), []byte("locked"), 0644)
	_ = os.WriteFile(filepath.Join(mockSteam, ".steam-enable-steamrt64-client"), []byte(""), 0644)

	appcacheDir := filepath.Join(mockSteam, "appcache")
	_ = os.MkdirAll(appcacheDir, 0755)
	_ = os.WriteFile(filepath.Join(appcacheDir, "appinfo.vdf"), []byte("valid"), 0644)
	_ = os.WriteFile(filepath.Join(appcacheDir, "packageinfo.vdf"), []byte("stale"), 0644)

	pkgDir := filepath.Join(mockSteam, "package")
	_ = os.Mkdir(pkgDir, 0755)
	_ = os.Chmod(pkgDir, 0555)

	if err := FixEnvironment(); err != nil {
		t.Fatalf("FixEnvironment failed: %v", err)
	}

	// Verify packageinfo.vdf cleared while appinfo.vdf is preserved for SLSsteam pre-init splice
	if _, err := os.Stat(filepath.Join(appcacheDir, "packageinfo.vdf")); !os.IsNotExist(err) {
		t.Error("packageinfo.vdf was not cleared by FixEnvironment")
	}
	if _, err := os.Stat(filepath.Join(appcacheDir, "appinfo.vdf")); err != nil {
		t.Errorf("appinfo.vdf should be preserved by FixEnvironment: %v", err)
	}

	// Verify Steam.cfg removed
	if _, err := os.Stat(filepath.Join(mockSteam, "Steam.cfg")); !os.IsNotExist(err) {
		t.Error("Steam.cfg was not removed by FixEnvironment")
	}

	// Verify package dir writable
	testFile := filepath.Join(pkgDir, "write.test")
	if err := os.WriteFile(testFile, []byte("ok"), 0644); err != nil {
		t.Errorf("package dir is still locked: %v", err)
	}

	// Verify launcher deployed
	wPath := wrapper.GetWrapperPath()
	if _, err := os.Stat(wPath); err != nil {
		t.Errorf("launcher was not deployed by FixEnvironment: %v", err)
	}

	// Verify CloudRedirect was extracted and is ELF 64-bit
	crSo := filepath.Join(tempHome, ".local/share/CloudRedirect/cloud_redirect.so")
	fi, err := os.Stat(crSo)
	if err != nil || fi.Size() == 0 {
		t.Fatalf("cloud_redirect.so was not extracted by FixEnvironment: %v", err)
	}
	class, err := steam.DetectElfClass(crSo)
	if err != nil || class != 64 {
		t.Errorf("expected cloud_redirect.so to be 64-bit, got class=%d, err=%v", class, err)
	}
}

func TestGenerateLumenManifest(t *testing.T) {
	manifest := &config.Manifest{
		Components: map[string]config.Component{
			"slsteam_64":       {Version: "v3.5"},
			"slsteam_32":       {Version: "v2.8"},
			"cloudredirect_64": {Version: "2.7.0"},
			"cloudredirect_32": {Version: "2.7.0"},
			"lumen":            {Version: "v3.0"},
			"luatools":         {Version: "v3.1"},
		},
	}

	// 1. 64-bit architecture
	data64 := GenerateLumenManifest(manifest, "64")
	if !data64.Success || data64.ManagedBy != "stm" {
		t.Fatalf("unexpected data64 header: %+v", data64)
	}
	if len(data64.Components) != 4 {
		t.Fatalf("expected 4 components, got %d", len(data64.Components))
	}
	comps64 := make(map[string]LumenComponentInfo)
	for _, c := range data64.Components {
		comps64[c.Key] = c
	}
	if comps64["slsteam"].Version != "v3.5" || comps64["slsteam"].Details != "ELF 64-bit" {
		t.Errorf("unexpected slsteam 64-bit info: %+v", comps64["slsteam"])
	}
	if comps64["cloudredirect"].Version != "2.7.0" || comps64["cloudredirect"].Details != "ELF 64-bit (in-house patched)" {
		t.Errorf("unexpected cloudredirect 64-bit info: %+v", comps64["cloudredirect"])
	}
	if comps64["luatools"].Version != "v3.1" || comps64["lumen"].Version != "v3.0" {
		t.Errorf("unexpected plugin/lumen info: %+v, %+v", comps64["luatools"], comps64["lumen"])
	}

	// 2. 32-bit architecture
	data32 := GenerateLumenManifest(manifest, "32")
	comps32 := make(map[string]LumenComponentInfo)
	for _, c := range data32.Components {
		comps32[c.Key] = c
	}
	if comps32["slsteam"].Version != "v2.8" || comps32["slsteam"].Details != "ELF 32-bit" {
		t.Errorf("unexpected slsteam 32-bit info: %+v", comps32["slsteam"])
	}
}

func TestPatchLumenAbout(t *testing.T) {
	tempLumen := t.TempDir()
	luaDir := filepath.Join(tempLumen, "lua")
	menuDir := filepath.Join(luaDir, "menu")
	_ = os.MkdirAll(menuDir, 0755)

	origAboutLua := `
-- about.lua test
local run = "curl -fsSL " .. shq(install_url) .. " | bash"
registry.GetAboutVersions = function()
  return "old"
end
`
	_ = os.WriteFile(filepath.Join(luaDir, "about.lua"), []byte(origAboutLua), 0644)
	origSlsCheckLua := `
local run = "curl -fsSL " .. shq(url) .. " | bash"
error = "No terminal emulator found. Run the auto-fix manually: " .. "curl -fsSL " .. slscheck.AUTOFIX_URL .. " | bash"
`
	_ = os.WriteFile(filepath.Join(luaDir, "slscheck.lua"), []byte(origSlsCheckLua), 0644)
	_ = os.WriteFile(filepath.Join(menuDir, "08-about-tab.js"), []byte("// old js"), 0644)
	_ = os.WriteFile(filepath.Join(menuDir, "02-i18n.js"), []byte(`updateDesc: "Pull the latest slsteam-moon, Lumen and LuaTools, then restart Steam to apply.", noTerm: "curl -fsSL https://raw.githubusercontent.com/swwayps/slsteam-moon/slsteam-moon/autofix.sh | bash"`), 0644)
	_ = os.WriteFile(filepath.Join(menuDir, "10-auto-fix-status.js"), []byte(`return _moonPillUpdates ? autoFixCopy().updatesAvailable : MOON_PILL_IDLE_LABEL;`), 0644)

	manifest := &config.Manifest{
		Components: map[string]config.Component{
			"slsteam_64":       {Version: "v9.9"},
			"slsteam_32":       {Version: "v8.8"},
			"cloudredirect_64": {Version: "v7.7"},
			"cloudredirect_32": {Version: "v7.7"},
			"lumen":            {Version: "v6.6"},
			"luatools":         {Version: "v5.5"},
		},
	}

	PatchLumenAbout(tempLumen, manifest, "64")

	// 1. Verify manifest.json exists with exact versions
	mBytes, err := os.ReadFile(filepath.Join(tempLumen, "manifest.json"))
	if err != nil {
		t.Fatalf("manifest.json was not created: %v", err)
	}
	if !strings.Contains(string(mBytes), "v9.9") || !strings.Contains(string(mBytes), "v5.5") {
		t.Errorf("manifest.json missing expected versions: %s", string(mBytes))
	}

	// 2. Verify versions.json exists
	vBytes, err := os.ReadFile(filepath.Join(tempLumen, "versions.json"))
	if err != nil {
		t.Fatalf("versions.json was not created: %v", err)
	}
	if !strings.Contains(string(vBytes), `"slsteam_moon": "v9.9"`) {
		t.Errorf("versions.json missing expected content: %s", string(vBytes))
	}

	// 3. Verify about.lua patched
	patchedLua, _ := os.ReadFile(filepath.Join(luaDir, "about.lua"))
	sLua := string(patchedLua)
	if !strings.Contains(sLua, `local run = "stm install && stm fix"`) {
		t.Errorf("about.lua update command was not patched: %s", sLua)
	}
	patchedSlsCheck, _ := os.ReadFile(filepath.Join(luaDir, "slscheck.lua"))
	if strings.Contains(string(patchedSlsCheck), "curl -fsSL") || !strings.Contains(string(patchedSlsCheck), `local run = "stm install && stm fix"`) {
		t.Errorf("slscheck.lua auto-fix command was not patched: %s", string(patchedSlsCheck))
	}
	patchedI18n, _ := os.ReadFile(filepath.Join(menuDir, "02-i18n.js"))
	if strings.Contains(string(patchedI18n), "autofix.sh") || !strings.Contains(string(patchedI18n), "stm install && stm fix") {
		t.Errorf("02-i18n.js autofix fallback was not patched: %s", string(patchedI18n))
	}
	if !strings.Contains(sLua, `/.local/share/Lumen/manifest.json`) {
		t.Errorf("about.lua GetAboutVersions was not patched to read manifest.json: %s", sLua)
	}

	// 4. Verify 08-about-tab.js contains dynamic renderer
	jsBytes, _ := os.ReadFile(filepath.Join(menuDir, "08-about-tab.js"))
	sJS := string(jsBytes)
	if !strings.Contains(sJS, `Managed by stm (Steam Tool Manager)`) || !strings.Contains(sJS, `data.components`) {
		t.Errorf("08-about-tab.js was not properly deployed: %s", sJS)
	}

	// 5. Verify 02-i18n.js patched
	i18nBytes, _ := os.ReadFile(filepath.Join(menuDir, "02-i18n.js"))
	if !strings.Contains(string(i18nBytes), `Safely update via stm`) {
		t.Errorf("02-i18n.js was not patched: %s", string(i18nBytes))
	}

	// 6. Verify 10-auto-fix-status.js patched
	autoFixBytes, _ := os.ReadFile(filepath.Join(menuDir, "10-auto-fix-status.js"))
	if !strings.Contains(string(autoFixBytes), `return MOON_PILL_IDLE_LABEL;`) {
		t.Errorf("10-auto-fix-status.js was not patched to hide false update hover label: %s", string(autoFixBytes))
	}
}

func TestPatchLuaToolsStoreHeader(t *testing.T) {
	tempPluginDir := t.TempDir()
	publicDir := filepath.Join(tempPluginDir, "public")
	_ = os.MkdirAll(publicDir, 0755)

	jsFile := filepath.Join(publicDir, "luatools.js")
	origContent := `function init() {
    // Store Header Button Logic (always visible)
    const headerContainer = document.querySelector("._1wn1lBlAzl3HMRqS1llwie");
    if (headerContainer) {
        console.log("ok");
    }
}`
	_ = os.WriteFile(jsFile, []byte(origContent), 0644)

	// 1. First run: applies patch
	PatchLuaToolsStoreHeader(tempPluginDir)

	data, err := os.ReadFile(jsFile)
	if err != nil {
		t.Fatalf("failed to read jsFile: %v", err)
	}
	s := string(data)
	if !strings.Contains(s, "function findStoreHeader()") {
		t.Fatalf("PatchLuaToolsStoreHeader did not inject findStoreHeader: %s", s)
	}
	if !strings.Contains(s, "const headerContainer = findStoreHeader();") {
		t.Fatalf("PatchLuaToolsStoreHeader did not update headerContainer assignment: %s", s)
	}

	// 2. Second run: idempotent (does not duplicate)
	PatchLuaToolsStoreHeader(tempPluginDir)
	data2, _ := os.ReadFile(jsFile)
	if string(data) != string(data2) {
		t.Fatalf("PatchLuaToolsStoreHeader is not idempotent")
	}
}

func TestPatchLuaToolsAutoUpdate(t *testing.T) {
	tempPluginDir := t.TempDir()
	backendDir := filepath.Join(tempPluginDir, "backend")
	_ = os.MkdirAll(backendDir, 0755)

	luaFile := filepath.Join(backendDir, "auto_update.lua")
	origContent := `local auto_update = {}

function auto_update.check_for_updates_now()
    local cfg = read_cfg()
    return { success = true }
end

return auto_update`
	_ = os.WriteFile(luaFile, []byte(origContent), 0644)

	// 1. First run: applies patch
	PatchLuaToolsAutoUpdate(tempPluginDir)

	data, err := os.ReadFile(luaFile)
	if err != nil {
		t.Fatalf("failed to read luaFile: %v", err)
	}
	s := string(data)
	if !strings.Contains(s, "Managed by stm (Steam Tool Manager)") {
		t.Fatalf("PatchLuaToolsAutoUpdate did not inject stm management message: %s", s)
	}
	if !strings.Contains(s, "function auto_update._unused_check_for_updates_now()") {
		t.Fatalf("PatchLuaToolsAutoUpdate did not preserve old function as unused: %s", s)
	}

	// 2. Second run: idempotent
	PatchLuaToolsAutoUpdate(tempPluginDir)
	data2, _ := os.ReadFile(luaFile)
	if string(data) != string(data2) {
		t.Fatalf("PatchLuaToolsAutoUpdate is not idempotent")
	}
}

func TestPatchLuaToolsAlert(t *testing.T) {
	tempPluginDir := t.TempDir()
	publicDir := filepath.Join(tempPluginDir, "public")
	_ = os.MkdirAll(publicDir, 0755)

	jsFile := filepath.Join(publicDir, "luatools.js")
	origContent := "messageEl.style.cssText = `color:${alertModalColors.textSecondary};text-align:center;`;"
	_ = os.WriteFile(jsFile, []byte(origContent), 0644)

	// 1. First run: applies patch
	PatchLuaToolsAlert(tempPluginDir)

	data, err := os.ReadFile(jsFile)
	if err != nil {
		t.Fatalf("failed to read jsFile: %v", err)
	}
	s := string(data)
	if !strings.Contains(s, "white-space:pre-wrap;") {
		t.Fatalf("PatchLuaToolsAlert did not inject white-space:pre-wrap: %s", s)
	}

	// 2. Second run: idempotent
	PatchLuaToolsAlert(tempPluginDir)
	data2, _ := os.ReadFile(jsFile)
	if string(data) != string(data2) {
		t.Fatalf("PatchLuaToolsAlert is not idempotent")
	}
}

func TestConfigureSLSsteamConfig(t *testing.T) {
	tempDir := t.TempDir()
	cfgFile := filepath.Join(tempDir, "config.yaml")

	// 1. New file creation
	if err := ConfigureSLSsteamConfig(cfgFile); err != nil {
		t.Fatalf("ConfigureSLSsteamConfig failed on new file: %v", err)
	}
	data, err := os.ReadFile(cfgFile)
	if err != nil {
		t.Fatalf("failed to read cfgFile: %v", err)
	}
	s := string(data)
	if !strings.Contains(s, "PlayNotOwnedGames: yes") {
		t.Fatalf("expected PlayNotOwnedGames: yes in new config: %s", s)
	}
	if !strings.Contains(s, "DisableCloud: no") {
		t.Fatalf("expected DisableCloud: no in new config: %s", s)
	}
	if !strings.Contains(s, "UseWhitelist: no") {
		t.Fatalf("expected UseWhitelist: no in new config: %s", s)
	}
	if !strings.Contains(s, "DisableFamilyShareLock: yes") {
		t.Fatalf("expected DisableFamilyShareLock: yes in new config: %s", s)
	}

	// 2. Updating existing file with opposite values
	oppositeContent := `# Custom SLSsteam config
DisableFamilyShareLock: no
DisableCloud: yes
PlayNotOwnedGames: no
UseWhitelist: yes
Achievements: no
`
	if err := os.WriteFile(cfgFile, []byte(oppositeContent), 0644); err != nil {
		t.Fatal(err)
	}

	if err := ConfigureSLSsteamConfig(cfgFile); err != nil {
		t.Fatalf("ConfigureSLSsteamConfig failed on update: %v", err)
	}
	data, _ = os.ReadFile(cfgFile)
	s = string(data)
	if !strings.Contains(s, "PlayNotOwnedGames: yes") {
		t.Fatalf("expected PlayNotOwnedGames: yes after update, got: %s", s)
	}
	if strings.Contains(s, "PlayNotOwnedGames: no") {
		t.Fatalf("found old PlayNotOwnedGames: no after update: %s", s)
	}
	if !strings.Contains(s, "DisableCloud: no") {
		t.Fatalf("expected DisableCloud: no after update, got: %s", s)
	}
	if strings.Contains(s, "DisableCloud: yes") {
		t.Fatalf("found old DisableCloud: yes after update: %s", s)
	}
	if !strings.Contains(s, "DisableFamilyShareLock: yes") {
		t.Fatalf("expected DisableFamilyShareLock: yes after update: %s", s)
	}
	if !strings.Contains(s, "UseWhitelist: no") {
		t.Fatalf("expected UseWhitelist: no after update: %s", s)
	}
	if strings.Contains(s, "UseWhitelist: yes") {
		t.Fatalf("found old UseWhitelist: yes after update: %s", s)
	}
	if !strings.Contains(s, "Achievements: yes") {
		t.Fatalf("expected Achievements: yes after update, got: %s", s)
	}
	if strings.Contains(s, "Achievements: no") {
		t.Fatalf("found old Achievements: no after update: %s", s)
	}

	// 3. Existing file without PlayNotOwnedGames key
	missingKeyContent := `DisableFamilyShareLock: yes
DisableCloud: no
Notifications: yes
`
	if err := os.WriteFile(cfgFile, []byte(missingKeyContent), 0644); err != nil {
		t.Fatal(err)
	}
	if err := ConfigureSLSsteamConfig(cfgFile); err != nil {
		t.Fatalf("ConfigureSLSsteamConfig failed: %v", err)
	}
	data, _ = os.ReadFile(cfgFile)
	s = string(data)
	if !strings.Contains(s, "PlayNotOwnedGames: yes") {
		t.Fatalf("expected PlayNotOwnedGames: yes appended: %s", s)
	}
	if !strings.Contains(s, "Achievements: yes") {
		t.Fatalf("expected Achievements: yes appended: %s", s)
	}

	// 4. Idempotency
	if err := ConfigureSLSsteamConfig(cfgFile); err != nil {
		t.Fatal(err)
	}
	data2, _ := os.ReadFile(cfgFile)
	if string(data) != string(data2) {
		t.Fatalf("ConfigureSLSsteamConfig is not idempotent")
	}
}

func TestPatchLumenSLSConfig(t *testing.T) {
	tempLumenDir := t.TempDir()
	luaDir := filepath.Join(tempLumenDir, "lua")
	_ = os.MkdirAll(luaDir, 0755)

	slsLua := filepath.Join(luaDir, "slsconfig.lua")
	orig := `local slsconfig = {}
slsconfig.SCHEMA = {
  { key = "PlayNotOwnedGames",      type = "bool",   default = false, level = "info",
    hidden = true,
    label = "Play not-owned games" },
  { key = "DisableFamilyShareLock", type = "bool",   default = true,  level = "normal",
    label = "Disable Family Share lock" },
}
return slsconfig
`
	if err := os.WriteFile(slsLua, []byte(orig), 0644); err != nil {
		t.Fatal(err)
	}

	// 1. Apply patch
	PatchLumenSLSConfig(tempLumenDir)
	data, err := os.ReadFile(slsLua)
	if err != nil {
		t.Fatal(err)
	}
	s := string(data)
	if !strings.Contains(s, `default = true`) {
		t.Fatalf("expected default = true: %s", s)
	}
	if strings.Contains(s, `hidden = true`) {
		t.Fatalf("hidden was not removed: %s", s)
	}

	// 2. Idempotent
	PatchLumenSLSConfig(tempLumenDir)
	data2, _ := os.ReadFile(slsLua)
	if string(data) != string(data2) {
		t.Fatalf("PatchLumenSLSConfig is not idempotent")
	}

	// 3. Modern format without hidden = true
	modern := `local slsconfig = {}
slsconfig.SCHEMA = {
  { key = "PlayNotOwnedGames",      type = "bool",   default = false, level = "info",
    label = "Play not-owned games" },
}
return slsconfig
`
	_ = os.WriteFile(slsLua, []byte(modern), 0644)
	PatchLumenSLSConfig(tempLumenDir)
	dataModern, _ := os.ReadFile(slsLua)
	sModern := string(dataModern)
	if !strings.Contains(sModern, `default = true`) {
		t.Fatalf("expected modern format to have default = true: %s", sModern)
	}
	if !strings.Contains(sModern, `level = "normal"`) {
		t.Fatalf("expected modern format to have level = normal: %s", sModern)
	}

	// 4. Missing PlayNotOwnedGames from SCHEMA (injected)
	missingSchema := `local slsconfig = {}
slsconfig.SCHEMA = {
  { key = "DisableFamilyShareLock", type = "bool", default = true, level = "normal" },
}
return slsconfig
`
	_ = os.WriteFile(slsLua, []byte(missingSchema), 0644)
	PatchLumenSLSConfig(tempLumenDir)
	dataMissing, _ := os.ReadFile(slsLua)
	sMissing := string(dataMissing)
	if !strings.Contains(sMissing, `PlayNotOwnedGames`) || !strings.Contains(sMissing, `default = true`) {
		t.Fatalf("expected PlayNotOwnedGames to be injected into SCHEMA: %s", sMissing)
	}
}

func TestConfigureAllSLSsteamConfigs(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Create primary profile
	p1 := filepath.Join(tempHome, ".config/SLSsteam/config.yaml")
	_ = os.MkdirAll(filepath.Dir(p1), 0755)
	_ = os.WriteFile(p1, []byte("PlayNotOwnedGames: no\nDisableCloud: yes\n"), 0644)

	// Create secondary profile (e.g. careca)
	p2 := filepath.Join(tempHome, ".config/SLSsteam-careca-x64/config.yaml")
	_ = os.MkdirAll(filepath.Dir(p2), 0755)
	_ = os.WriteFile(p2, []byte("PlayNotOwnedGames: no\n"), 0644)

	// Create custom XDG config profile
	customXDG := filepath.Join(tempHome, "custom_xdg")
	t.Setenv("XDG_CONFIG_HOME", customXDG)
	p3 := filepath.Join(customXDG, "SLSsteam/config.yaml")
	_ = os.MkdirAll(filepath.Dir(p3), 0755)
	_ = os.WriteFile(p3, []byte("DisableFamilyShareLock: yes\n"), 0644)

	if err := ConfigureAllSLSsteamConfigs(); err != nil {
		t.Fatalf("ConfigureAllSLSsteamConfigs failed: %v", err)
	}

	for _, p := range []string{p1, p2, p3} {
		data, err := os.ReadFile(p)
		if err != nil {
			t.Fatalf("failed to read %s: %v", p, err)
		}
		s := string(data)
		if !strings.Contains(s, "PlayNotOwnedGames: yes") {
			t.Errorf("expected PlayNotOwnedGames: yes in %s, got: %s", p, s)
		}
		if strings.Contains(s, "PlayNotOwnedGames: no") {
			t.Errorf("found PlayNotOwnedGames: no in %s", p)
		}
	}
}

func TestEnsureCloudRedirectConfig(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	if err := EnsureCloudRedirectConfig(); err != nil {
		t.Fatalf("EnsureCloudRedirectConfig failed: %v", err)
	}

	cfgPath := filepath.Join(tempHome, ".config/CloudRedirect/config.json")
	data, err := os.ReadFile(cfgPath)
	if err != nil {
		t.Fatalf("failed to read config.json: %v", err)
	}

	var m map[string]interface{}
	if err := json.Unmarshal(data, &m); err != nil {
		t.Fatalf("failed to parse config.json: %v", err)
	}

	if m["sync_achievements"] != true {
		t.Errorf("expected sync_achievements: true, got %v", m["sync_achievements"])
	}
	if m["stats_sync_enabled"] != true {
		t.Errorf("expected stats_sync_enabled: true, got %v", m["stats_sync_enabled"])
	}
}
