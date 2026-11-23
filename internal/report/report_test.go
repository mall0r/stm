package report

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestGenerateReport(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Create dummy SLSsteam log
	logContent := "2026-11-23 12:00:00 [Info] Connecting with token a1b2c3d4e5f6a1b2c3d4e5f6a1b2c3d4 for user test@example.com [U:1:12345678]\n"
	_ = os.WriteFile(filepath.Join(tempHome, ".SLSsteam.log"), []byte(logContent), 0644)

	rep := GenerateReport("2.0.0")
	if !strings.Contains(rep, "stm Version: v2.0.0") {
		t.Errorf("expected report to contain version 2.0.0")
	}
	if !strings.Contains(rep, "## 1. Environment & Operating System") {
		t.Errorf("expected report to have section 1")
	}

	// Verify log sanitization
	if strings.Contains(rep, "a1b2c3d4e5f6a1b2c3d4e5f6a1b2c3d4") {
		t.Errorf("expected 32-hex token to be sanitized, but found raw token in report")
	}
	if strings.Contains(rep, "test@example.com") {
		t.Errorf("expected email to be sanitized, but found raw email in report")
	}
	if strings.Contains(rep, "[U:1:12345678]") {
		t.Errorf("expected steamID to be sanitized, but found raw steamID in report")
	}
	if !strings.Contains(rep, "[REDACTED_32HEX]") {
		t.Errorf("expected [REDACTED_32HEX] placeholder in sanitized report")
	}

	// Test SaveReport
	outFile := filepath.Join(tempHome, "test-report.txt")
	if err := SaveReport(rep, outFile); err != nil {
		t.Fatalf("SaveReport failed: %v", err)
	}
	readBack, err := os.ReadFile(outFile)
	if err != nil || len(readBack) == 0 {
		t.Fatalf("failed to read back saved report: %v", err)
	}
}

func TestPrintRecentLogsRuns(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)
	_ = os.WriteFile(filepath.Join(tempHome, ".SLSsteam.log"), []byte("Sample log line\n"), 0644)
	PrintRecentLogs(10)
}
