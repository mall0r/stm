package ui

import (
	"bytes"
	"io"
	"os"
	"strings"
	"testing"
)

func captureUI(f func()) string {
	r, w, _ := os.Pipe()
	old := os.Stdout
	os.Stdout = w

	f()

	_ = w.Close()
	os.Stdout = old

	var buf bytes.Buffer
	_, _ = io.Copy(&buf, r)
	return buf.String()
}

func TestUIElements(t *testing.T) {
	out := captureUI(func() {
		PrintBanner("1.0.0")
		Header("Test Header")
		Row("Key", "Value")
		Pass("All good")
		Warn("Warning message")
		Fail("Failure message")
		Info("Informational notice")
		Step(1, 5, "First step")
		Footer()
	})

	for _, token := range []string{"Steam Tool", "Manager", "Test Header", "Key", "Value", "All good", "Warning message", "Failure message", "Informational notice", "[1/5]"} {
		if !strings.Contains(out, token) {
			t.Errorf("UI output missing expected token: %s", token)
		}
	}
}
