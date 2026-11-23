package config

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
)

func TestLoadManifest(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	m, err := LoadManifest()
	if err != nil {
		t.Fatalf("failed to load manifest: %v", err)
	}

	if m.SchemaVersion != "2.0" {
		t.Errorf("expected SchemaVersion '2.0', got '%s'", m.SchemaVersion)
	}

	requiredComps := []string{
		"slsteam_64",
		"slsteam_32",
		"cloudredirect_64",
		"cloudredirect_32",
		"lumen",
		"luatools",
	}

	for _, comp := range requiredComps {
		c, ok := m.Components[comp]
		if !ok {
			t.Errorf("missing component '%s' in manifest", comp)
			continue
		}
		if c.LocalPath == "" {
			t.Errorf("component '%s' should declare local_path in unified repo manifest", comp)
		}
		if c.PrimaryURL != "" || c.FallbackURL != "" || c.SoURL != "" || c.CliURL != "" {
			t.Errorf("component '%s' should not reference external download URLs: %+v", comp, c)
		}
	}

	// Test user override via ~/.config/stm/manifest.json
	overrideDir := filepath.Join(tempHome, ".config/stm")
	_ = os.MkdirAll(overrideDir, 0755)
	customJSON := `{"schema_version":"3.0","name":"custom-manifest","updated_at":"2026-11-22","components":{}}`
	_ = os.WriteFile(filepath.Join(overrideDir, "manifest.json"), []byte(customJSON), 0644)

	customM, err := LoadManifest()
	if err != nil {
		t.Fatalf("failed to load custom manifest: %v", err)
	}
	if customM.Name != "custom-manifest" || customM.SchemaVersion != "3.0" {
		t.Errorf("custom manifest override failed: got %+v", customM)
	}
}

func TestFindLocalRepoDir(t *testing.T) {
	// Explicit env override
	tmpRepo := t.TempDir()
	if err := os.MkdirAll(filepath.Join(tmpRepo, "components"), 0755); err != nil {
		t.Fatalf("failed to create mock components dir: %v", err)
	}
	t.Setenv("STM_REPO_DIR", tmpRepo)
	if got := FindLocalRepoDir(); got != tmpRepo {
		t.Fatalf("expected STM_REPO_DIR %q, got %q", tmpRepo, got)
	}

	// Default discovery from workspace
	t.Setenv("STM_REPO_DIR", "")
	if got := FindLocalRepoDir(); got == "" {
		t.Fatal("expected FindLocalRepoDir to locate current unified repository")
	}
}

func TestFetchLatestManifest(t *testing.T) {
	t.Setenv("HOME", t.TempDir())

	// 1. Success case: server returns valid remote manifest when STM_MANIFEST_URL is explicitly set
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/fail" {
			http.Error(w, "not found", http.StatusNotFound)
			return
		}
		jsonManifest := `{
			"schema_version": "2.0",
			"name": "remote-manifest",
			"updated_at": "2026-11-22",
			"components": {
				"test": { "version": "1.0", "arch": "64" }
			}
		}`
		_, _ = w.Write([]byte(jsonManifest))
	}))
	defer server.Close()

	t.Setenv("STM_MANIFEST_URL", server.URL+"/manifest.json")
	m := FetchLatestManifest()
	if m == nil || m.Name != "remote-manifest" {
		t.Errorf("expected remote-manifest, got %+v", m)
	}

	// 2. Failure case: server returns 404 -> falls back to local/embedded manifest
	t.Setenv("STM_MANIFEST_URL", server.URL+"/fail")
	mFallback := FetchLatestManifest()
	if mFallback == nil || mFallback.Name != "stm-curated-manifest" {
		t.Errorf("expected fallback to stm-curated-manifest, got %+v", mFallback)
	}

	// 3. Default case: no STM_MANIFEST_URL -> offline-safe local/embedded manifest
	t.Setenv("STM_MANIFEST_URL", "")
	if GetRemoteManifestURL("stable") != "" || GetRemoteManifestURL("edge") != "" {
		t.Errorf("expected empty default remote manifest URLs in unified local repo")
	}
	mDefault := FetchLatestManifest()
	if mDefault == nil || mDefault.Name != "stm-curated-manifest" {
		t.Errorf("expected stm-curated-manifest by default, got %+v", mDefault)
	}
}

func TestConfigPaths(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	expectedSTM := filepath.Join(tempHome, ".local/share/stm")
	if GetSTMDir() != expectedSTM {
		t.Errorf("GetSTMDir mismatch: expected %s, got %s", expectedSTM, GetSTMDir())
	}

	expectedSnap := filepath.Join(expectedSTM, "snapshots")
	if GetSnapshotDir() != expectedSnap {
		t.Errorf("GetSnapshotDir mismatch: expected %s, got %s", expectedSnap, GetSnapshotDir())
	}

	expectedState := filepath.Join(expectedSTM, "state.json")
	if GetStateFilePath() != expectedState {
		t.Errorf("GetStateFilePath mismatch: expected %s, got %s", expectedState, GetStateFilePath())
	}
}

func TestStateSaveAndLoad(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Loading when missing should return default state
	state, err := LoadState()
	if err != nil {
		t.Fatalf("unexpected error loading missing state: %v", err)
	}
	if state.ActiveArch != "unmanaged" {
		t.Errorf("expected default ActiveArch 'unmanaged', got '%s'", state.ActiveArch)
	}

	// Save modified state
	toSave := &State{
		ActiveArch:  "x86_64",
		InstalledAt: "2026-11-21 21:00:00",
		LastBackup:  "snapshot_20261121_210000",
	}

	if err := SaveState(toSave); err != nil {
		t.Fatalf("failed to save state: %v", err)
	}

	// Ensure file was created
	if _, err := os.Stat(GetStateFilePath()); err != nil {
		t.Fatalf("state file was not created: %v", err)
	}

	// Load and verify
	loaded, err := LoadState()
	if err != nil {
		t.Fatalf("failed to load saved state: %v", err)
	}

	if loaded.ActiveArch != toSave.ActiveArch {
		t.Errorf("expected ActiveArch '%s', got '%s'", toSave.ActiveArch, loaded.ActiveArch)
	}
	if loaded.InstalledAt != toSave.InstalledAt {
		t.Errorf("expected InstalledAt '%s', got '%s'", toSave.InstalledAt, loaded.InstalledAt)
	}
	if loaded.LastBackup != toSave.LastBackup {
		t.Errorf("expected LastBackup '%s', got '%s'", toSave.LastBackup, loaded.LastBackup)
	}
}

func TestChannelSwitchingAndEdgeManifest(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Default should be stable
	if GetActiveChannel() != "stable" {
		t.Errorf("expected default channel 'stable', got '%s'", GetActiveChannel())
	}

	// Switch to edge
	if err := SetActiveChannel("edge"); err != nil {
		t.Fatalf("failed to set active channel to edge: %v", err)
	}
	if GetActiveChannel() != "edge" {
		t.Errorf("expected channel 'edge', got '%s'", GetActiveChannel())
	}

	// Load manifest in edge channel
	mEdge, err := LoadManifest("edge")
	if err != nil {
		t.Fatalf("failed to load edge manifest: %v", err)
	}
	if mEdge.Name != "stm-edge-manifest" {
		t.Errorf("expected edge manifest name 'stm-edge-manifest', got '%s'", mEdge.Name)
	}
	if mEdge.Components["slsteam_64"].LocalPath != "components/slsteam-moon" {
		t.Errorf("expected slsteam_64 local_path in edge manifest, got '%s'", mEdge.Components["slsteam_64"].LocalPath)
	}
	if mEdge.Components["lumen"].LocalPath != "components/lumen" {
		t.Errorf("expected lumen local_path in edge manifest, got '%s'", mEdge.Components["lumen"].LocalPath)
	}
	if mEdge.Components["luatools"].LocalPath != "components/luatools-moon" {
		t.Errorf("expected luatools local_path in edge manifest, got '%s'", mEdge.Components["luatools"].LocalPath)
	}

	// Switch back to stable
	if err := SetActiveChannel("stable"); err != nil {
		t.Fatalf("failed to set active channel to stable: %v", err)
	}
	if GetActiveChannel() != "stable" {
		t.Errorf("expected channel 'stable', got '%s'", GetActiveChannel())
	}

	mStable, err := LoadManifest("stable")
	if err != nil {
		t.Fatalf("failed to load stable manifest: %v", err)
	}
	if mStable.Name != "stm-curated-manifest" {
		t.Errorf("expected stable manifest name 'stm-curated-manifest', got '%s'", mStable.Name)
	}
}
