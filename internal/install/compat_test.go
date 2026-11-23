package install

import (
	"os"
	"path/filepath"
	"testing"

	"stm/internal/config"
	"stm/internal/steam"
)

func makeDummyELF(class byte) []byte {
	b := make([]byte, 64)
	copy(b[0:4], []byte{0x7f, 'E', 'L', 'F'})
	b[4] = class
	b[5] = 1
	b[6] = 1
	return b
}

func TestInstallLocalSLSsteamPreservesToolsLayout(t *testing.T) {
	tmpHome := t.TempDir()
	t.Setenv("HOME", tmpHome)

	repoDir := t.TempDir()
	compDir := filepath.Join(repoDir, "components/slsteam-moon")
	_ = os.MkdirAll(filepath.Join(compDir, "bin"), 0755)
	_ = os.MkdirAll(filepath.Join(compDir, "tools/steamstub-bypass"), 0755)
	_ = os.MkdirAll(filepath.Join(compDir, "tools/steamless-bin/Plugins"), 0755)

	_ = os.WriteFile(filepath.Join(compDir, "bin/SLSsteam.so"), makeDummyELF(2), 0755)
	_ = os.WriteFile(filepath.Join(compDir, "bin/pattern-refresh"), makeDummyELF(2), 0755)
	_ = os.WriteFile(filepath.Join(compDir, "ensure-desktop-coverage.sh"), []byte("#!/bin/sh\n"), 0755)
	_ = os.WriteFile(filepath.Join(compDir, "tools/steamstub-bypass/run-steamless.sh"), []byte("#!/bin/sh\n"), 0644)
	_ = os.WriteFile(filepath.Join(compDir, "tools/steamless-bin/Steamless.CLI.exe"), []byte("MZ"), 0644)
	_ = os.WriteFile(filepath.Join(compDir, "tools/steamless-bin/Plugins/test.dll"), []byte("MZ"), 0644)

	// Seed a stale pattern file to ensure it gets cleaned
	patternsDir := filepath.Join(tmpHome, ".config/SLSsteam/patterns")
	_ = os.MkdirAll(patternsDir, 0755)
	stalePattern := filepath.Join(patternsDir, "stale.json")
	_ = os.WriteFile(stalePattern, []byte("{}"), 0644)

	slsDir := filepath.Join(tmpHome, ".local/share/SLSsteam")
	comp := config.Component{LocalPath: "components/slsteam-moon"}

	if err := installLocalSLSsteam(repoDir, comp, "x86_64", slsDir); err != nil {
		t.Fatalf("installLocalSLSsteam failed: %v", err)
	}

	if class, err := steam.DetectElfClass(filepath.Join(slsDir, "SLSsteam.so")); err != nil || class != 64 {
		t.Fatalf("expected 64-bit SLSsteam.so, got class=%d err=%v", class, err)
	}

	for _, mustExist := range []string{
		filepath.Join(slsDir, "pattern-refresh"),
		filepath.Join(slsDir, "bin/pattern-refresh"),
		filepath.Join(slsDir, "ensure-desktop-coverage.sh"),
		filepath.Join(slsDir, "tools/steamstub-bypass/run-steamless.sh"),
		filepath.Join(slsDir, "tools/steamless-bin/Steamless.CLI.exe"),
		filepath.Join(slsDir, "tools/steamless-bin/Plugins/test.dll"),
	} {
		if _, err := os.Stat(mustExist); err != nil {
			t.Fatalf("expected deployed file %s: %v", mustExist, err)
		}
	}

	fi, err := os.Stat(filepath.Join(slsDir, "tools/steamstub-bypass/run-steamless.sh"))
	if err != nil || fi.Mode()&0111 == 0 {
		t.Fatalf("expected run-steamless.sh to be executable, mode=%v err=%v", fi.Mode(), err)
	}

	if _, err := os.Stat(stalePattern); !os.IsNotExist(err) {
		t.Fatalf("expected stale pattern file %s to be removed", stalePattern)
	}
}

func TestInstallLocalCloudRedirectOffline(t *testing.T) {
	repoDir := t.TempDir()
	crDir := filepath.Join(t.TempDir(), "CloudRedirect")
	comp := config.Component{LocalPath: "components/cloudredirect-moon"}

	if err := installLocalCloudRedirect(repoDir, comp, "x86_64", crDir); err != nil {
		t.Fatalf("installLocalCloudRedirect failed: %v", err)
	}

	if class, err := steam.DetectElfClass(filepath.Join(crDir, "cloud_redirect.so")); err != nil || class != 64 {
		t.Fatalf("expected 64-bit cloud_redirect.so, got class=%d err=%v", class, err)
	}
	if class, err := steam.DetectElfClass(filepath.Join(crDir, "cloud_redirect_cli")); err != nil || class != 64 {
		t.Fatalf("expected 64-bit cloud_redirect_cli, got class=%d err=%v", class, err)
	}
}

func TestInstallLocalLumenAndLuaTools(t *testing.T) {
	repoDir := t.TempDir()

	// Mock local Lumen
	lumenSrc := filepath.Join(repoDir, "components/lumen")
	_ = os.MkdirAll(filepath.Join(lumenSrc, "bin"), 0755)
	_ = os.MkdirAll(filepath.Join(lumenSrc, "lua/menu"), 0755)
	_ = os.WriteFile(filepath.Join(lumenSrc, "bin/lumen"), makeDummyELF(2), 0755)
	_ = os.WriteFile(filepath.Join(lumenSrc, "lua/boot.lua"), []byte("-- boot\n"), 0644)
	_ = os.WriteFile(filepath.Join(lumenSrc, "lua/helper.sh"), []byte("#!/bin/sh\n"), 0644)

	lumenDir := filepath.Join(t.TempDir(), "Lumen")
	if err := installLocalLumen(repoDir, config.Component{LocalPath: "components/lumen"}, lumenDir); err != nil {
		t.Fatalf("installLocalLumen failed: %v", err)
	}

	if fi, err := os.Stat(filepath.Join(lumenDir, "lumen")); err != nil || fi.Mode()&0111 == 0 {
		t.Fatalf("expected executable lumen binary, err=%v", err)
	}
	if _, err := os.Stat(filepath.Join(lumenDir, "lua/boot.lua")); err != nil {
		t.Fatalf("expected lua/boot.lua: %v", err)
	}
	if fi, err := os.Stat(filepath.Join(lumenDir, "lua/helper.sh")); err != nil || fi.Mode()&0111 == 0 {
		t.Fatalf("expected lua/helper.sh to be executable, err=%v", err)
	}

	// Mock local LuaTools
	ltSrc := filepath.Join(repoDir, "components/luatools-moon/plugin")
	_ = os.MkdirAll(filepath.Join(ltSrc, "backend/scripts"), 0755)
	_ = os.MkdirAll(filepath.Join(ltSrc, "backend/bin"), 0755)
	_ = os.MkdirAll(filepath.Join(ltSrc, "backend/data"), 0755)
	_ = os.MkdirAll(filepath.Join(ltSrc, "public"), 0755)
	_ = os.WriteFile(filepath.Join(ltSrc, "plugin.json"), []byte(`{"version":"2.9"}`), 0644)
	_ = os.WriteFile(filepath.Join(ltSrc, "backend/scripts/downloader.sh"), []byte("#!/bin/sh\n"), 0644)
	_ = os.WriteFile(filepath.Join(ltSrc, "backend/bin/7zz"), []byte("7zz"), 0644)
	_ = os.WriteFile(filepath.Join(ltSrc, "backend/data/should_skip.json"), []byte("{}"), 0644)
	_ = os.WriteFile(filepath.Join(ltSrc, "backend/lua_runtime.log"), []byte("log"), 0644)
	_ = os.WriteFile(filepath.Join(ltSrc, "public/luatools.js"), []byte("// js\n"), 0644)

	pluginDir := filepath.Join(lumenDir, "luatools")
	// Pre-existing user data should be preserved
	_ = os.MkdirAll(filepath.Join(pluginDir, "backend/data"), 0755)
	_ = os.WriteFile(filepath.Join(pluginDir, "backend/data/user_prefs.json"), []byte(`{"keep":true}`), 0644)

	if err := installLocalLuaTools(repoDir, config.Component{LocalPath: "components/luatools-moon"}, pluginDir); err != nil {
		t.Fatalf("installLocalLuaTools failed: %v", err)
	}

	if _, err := os.Stat(filepath.Join(pluginDir, "plugin.json")); err != nil {
		t.Fatalf("expected plugin.json: %v", err)
	}
	if fi, err := os.Stat(filepath.Join(pluginDir, "backend/scripts/downloader.sh")); err != nil || fi.Mode()&0111 == 0 {
		t.Fatalf("expected downloader.sh executable, err=%v", err)
	}
	if fi, err := os.Stat(filepath.Join(pluginDir, "backend/bin/7zz")); err != nil || fi.Mode()&0111 == 0 {
		t.Fatalf("expected 7zz executable, err=%v", err)
	}
	if _, err := os.Stat(filepath.Join(pluginDir, "backend/data/should_skip.json")); !os.IsNotExist(err) {
		t.Fatalf("expected dev backend/data artifact to be skipped")
	}
	if _, err := os.Stat(filepath.Join(pluginDir, "backend/lua_runtime.log")); !os.IsNotExist(err) {
		t.Fatalf("expected backend/lua_runtime.log to be skipped")
	}
	if _, err := os.Stat(filepath.Join(pluginDir, "backend/data/user_prefs.json")); err != nil {
		t.Fatalf("expected existing user data to be preserved: %v", err)
	}
}
