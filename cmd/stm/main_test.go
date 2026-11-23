package main

import (
	"bytes"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"stm/internal/config"
)

func captureOutput(f func()) string {
	r, w, _ := os.Pipe()
	oldStdout := os.Stdout
	os.Stdout = w

	f()

	_ = w.Close()
	os.Stdout = oldStdout

	var buf bytes.Buffer
	_, _ = io.Copy(&buf, r)
	return buf.String()
}

func TestPrintHelp(t *testing.T) {
	out := captureOutput(printHelp)
	expectedTokens := []string{
		"Steam Tool",
		"Manager",
		"doctor",
		"fix",
		"install",
		"channel",
		"status",
		"snapshot",
		"rollback",
		"launch",
		"purge",
		"cheevo",
	}

	for _, token := range expectedTokens {
		if !strings.Contains(out, token) {
			t.Errorf("printHelp output missing token: %s", token)
		}
	}
}

func TestPrintVersion(t *testing.T) {
	out := captureOutput(printVersion)
	if !strings.Contains(out, Version) {
		t.Errorf("printVersion output missing version %s", Version)
	}
	if !strings.Contains(out, "Curated Manifest") {
		t.Error("printVersion output missing manifest metadata")
	}
}

func TestShowStatus(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	out := captureOutput(showStatus)
	if !strings.Contains(out, "Steam Tool Manager Status") {
		t.Error("showStatus missing title")
	}
	if !strings.Contains(out, "Status") {
		t.Error("showStatus missing Status line")
	}
}

func TestCheevoSetKey(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)
	t.Setenv("STEAM_API_KEY", "")

	// 1. Initially empty
	if key := config.GetSteamAPIKey(); key != "" {
		t.Errorf("expected empty API key, got %q", key)
	}

	// 2. Set key via runCheevoCommand
	out := captureOutput(func() {
		runCheevoCommand([]string{"set-key", "0123456789abcdef0123456789abcdef"})
	})
	if !strings.Contains(out, "saved successfully") {
		t.Errorf("expected success message, got: %s", out)
	}

	// 3. Verify retrieved
	if key := config.GetSteamAPIKey(); key != "0123456789abcdef0123456789abcdef" {
		t.Errorf("expected key to be saved, got %q", key)
	}
}

func TestReportAndCompletionCommands(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Test runReportCommand
	reportFile := filepath.Join(tempHome, "test-rep.txt")
	out := captureOutput(func() {
		runReportCommand([]string{"--output", reportFile})
	})
	if !strings.Contains(out, "Report saved successfully") {
		t.Errorf("expected report saved message, got: %s", out)
	}
	if _, err := os.Stat(reportFile); err != nil {
		t.Errorf("expected report file at %s: %v", reportFile, err)
	}

	// Test runCompletionCommand
	bashComp := captureOutput(func() {
		runCompletionCommand([]string{"bash"})
	})
	if !strings.Contains(bashComp, "_stm_completions()") {
		t.Errorf("expected bash completion function, got: %s", bashComp)
	}

	zshComp := captureOutput(func() {
		runCompletionCommand([]string{"zsh"})
	})
	if !strings.Contains(zshComp, "#compdef stm") {
		t.Errorf("expected zsh completion header, got: %s", zshComp)
	}

	fishComp := captureOutput(func() {
		runCompletionCommand([]string{"fish"})
	})
	if !strings.Contains(fishComp, "complete -c stm") {
		t.Errorf("expected fish completion command, got: %s", fishComp)
	}
}

