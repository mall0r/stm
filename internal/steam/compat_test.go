package steam

import (
	"os"
	"path/filepath"
	"testing"
)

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
