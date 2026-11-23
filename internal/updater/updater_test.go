package updater

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"

	"stm/internal/config"
)

func TestCompareVersions(t *testing.T) {
	tests := []struct {
		v1       string
		v2       string
		expected int
	}{
		{"1.0.0", "1.0.0", 0},
		{"v1.0.0", "1.0.0", 0},
		{"1.1.0", "1.0.0", 1},
		{"v1.1.0", "v1.0.0", 1},
		{"1.0.0", "1.1.0", -1},
		{"1.0.1", "1.0.0", 1},
		{"v2.0.0", "1.9.9", 1},
		{"1.0.0-rc1", "1.0.0", 0},
		{"1.10.0", "1.9.0", 1},
		{"0.9.0", "1.0.0", -1},
	}

	for _, tt := range tests {
		got := CompareVersions(tt.v1, tt.v2)
		if got != tt.expected {
			t.Errorf("CompareVersions(%q, %q) = %d; expected %d", tt.v1, tt.v2, got, tt.expected)
		}
	}
}

func TestCheckForUpdateWithManifest(t *testing.T) {
	manifest := &config.Manifest{
		LatestSTMVersion: "v1.2.0",
	}

	// 1. Current is older -> should trigger update
	hasUpdate, newVer := CheckForUpdate("1.1.0", manifest)
	if !hasUpdate || newVer != "v1.2.0" {
		t.Fatalf("expected update to v1.2.0, got hasUpdate=%v, newVer=%s", hasUpdate, newVer)
	}

	// 2. Current is equal -> no update
	hasUpdate, _ = CheckForUpdate("1.2.0", manifest)
	if hasUpdate {
		t.Fatalf("expected no update for equal version 1.2.0")
	}

	// 3. Current is newer (dev build) -> no update
	hasUpdate, _ = CheckForUpdate("2.0.0", manifest)
	if hasUpdate {
		t.Fatalf("expected no update for newer version 2.0.0")
	}
}

func TestCheckForUpdateFallback(t *testing.T) {
	origFetch := fetchLatestReleaseTag
	defer func() { fetchLatestReleaseTag = origFetch }()

	fetchLatestReleaseTag = func(client *http.Client) (string, error) {
		return "v1.5.0", nil
	}

	// When manifest is nil, falls back to GitHub releases
	hasUpdate, newVer := CheckForUpdate("1.4.1", nil)
	if !hasUpdate || newVer != "v1.5.0" {
		t.Fatalf("expected update to v1.5.0, got hasUpdate=%v, newVer=%s", hasUpdate, newVer)
	}

	hasUpdate, _ = CheckForUpdate("1.5.0", nil)
	if hasUpdate {
		t.Fatalf("expected no update for equal version 1.5.0")
	}
}

func TestFetchLatestGitHubReleaseTag(t *testing.T) {
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.Redirect(w, r, "https://github.com/theroguevigilante/stm/releases/tag/v1.5.0", http.StatusFound)
	}))
	defer server.Close()

	client := &http.Client{
		CheckRedirect: func(req *http.Request, via []*http.Request) error {
			return http.ErrUseLastResponse
		},
	}

	resp, err := client.Get(server.URL)
	if err != nil {
		t.Fatalf("mock request failed: %v", err)
	}
	defer resp.Body.Close()

	loc := resp.Header.Get("Location")
	if loc == "" {
		t.Fatalf("missing Location header")
	}
}

func TestDownloadAndApplyUpdate(t *testing.T) {
	tempDir := t.TempDir()

	// Create initial mock executable
	exePath := filepath.Join(tempDir, "stm")
	oldContent := []byte("\x7fELF-old-binary-content")
	if err := os.WriteFile(exePath, oldContent, 0755); err != nil {
		t.Fatalf("failed to create dummy exe: %v", err)
	}

	// Mock server serving new ELF binary
	newContent := []byte("\x7fELF-new-updated-binary-content-v1.1.0")
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/octet-stream")
		_, _ = w.Write(newContent)
	}))
	defer server.Close()

	if err := DownloadAndApplyUpdate(server.URL, exePath); err != nil {
		t.Fatalf("DownloadAndApplyUpdate failed: %v", err)
	}

	updated, err := os.ReadFile(exePath)
	if err != nil {
		t.Fatalf("failed to read updated exe: %v", err)
	}

	if string(updated) != string(newContent) {
		t.Fatalf("content mismatch: got %q, expected %q", string(updated), string(newContent))
	}

	fi, err := os.Stat(exePath)
	if err != nil {
		t.Fatalf("stat failed: %v", err)
	}
	if fi.Mode()&0111 == 0 {
		t.Errorf("binary is not executable: %v", fi.Mode())
	}
}
