package steam

import (
	"os"
	"path/filepath"
	"testing"
)

func TestMatchSteamClient64PatternSet(t *testing.T) {
	v311AppMgr := []byte{0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x89, 0xF3, 0x48, 0x8D, 0xB5, 0xD8, 0xFC, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x38, 0x03, 0x00, 0x00}
	v311User := []byte{0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x49, 0x89, 0xFE, 0x41, 0x55, 0x41, 0x54, 0x49, 0x89, 0xD4, 0xBA, 0x04, 0x00, 0x00, 0x00, 0x53, 0x48, 0x89, 0xF3, 0x48, 0x81, 0xEC, 0x88, 0x01, 0x00, 0x00}
	v312AppMgr := []byte{0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x49, 0x89, 0xFC, 0x53, 0x48, 0x89, 0xF3, 0x48, 0x81, 0xEC, 0x38, 0x03, 0x00, 0x00}
	v312User := []byte{0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x49, 0x89, 0xFD, 0x41, 0x54, 0x53, 0x48, 0x89, 0xF3, 0x48, 0x81, 0xEC, 0x88, 0x01, 0x00, 0x00}

	tmpDir := t.TempDir()
	rt64 := filepath.Join(tmpDir, "steamrt64")
	_ = os.MkdirAll(rt64, 0755)
	clientPath := filepath.Join(rt64, "steamclient.so")

	// Missing file -> ""
	if got := MatchSteamClient64PatternSet(tmpDir); got != "" {
		t.Fatalf("expected empty string when missing, got %q", got)
	}

	// Stable (v3.11) signatures
	stableBlob := append(append([]byte("header"), v311AppMgr...), v311User...)
	_ = os.WriteFile(clientPath, stableBlob, 0644)
	if got := MatchSteamClient64PatternSet(tmpDir); got != "v3.11" {
		t.Fatalf("expected v3.11, got %q", got)
	}

	// Beta/newer (v3.12) signatures
	betaBlob := append(append([]byte("header"), v312AppMgr...), v312User...)
	_ = os.WriteFile(clientPath, betaBlob, 0644)
	if got := MatchSteamClient64PatternSet(tmpDir); got != "v3.12" {
		t.Fatalf("expected v3.12, got %q", got)
	}
}

func TestCheckSLSsteamLogFailure(t *testing.T) {
	tmpHome := t.TempDir()
	logPath := filepath.Join(tmpHome, ".SLSsteam.log")

	// Missing log -> ok
	if failed, _ := CheckSLSsteamLogFailure(tmpHome); failed {
		t.Fatal("expected no failure when log is missing")
	}

	// Latest boot aborted due to patterns -> failure
	_ = os.WriteFile(logPath, []byte("[Info] buildid: SLSsteam.so aaa\n[Warn] Failed to find all patterns! Aborting...\n"), 0644)
	if failed, reason := CheckSLSsteamLogFailure(tmpHome); !failed || reason == "" {
		t.Fatalf("expected failure for aborted pattern scan, got failed=%v reason=%q", failed, reason)
	}

	// Historical failure followed by clean boot -> ok
	_ = os.WriteFile(logPath, []byte(
		"[Info] buildid: SLSsteam.so old\n[Warn] Failed to find all patterns! Aborting...\n"+
			"[Info] buildid: SLSsteam.so new\n[Info] Pattern cache: loaded steamclient local catalog\n",
	), 0644)
	if failed, reason := CheckSLSsteamLogFailure(tmpHome); failed {
		t.Fatalf("expected clean latest boot to pass, got failure: %q", reason)
	}
}
