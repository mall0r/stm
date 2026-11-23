package assets

import (
	"os"
	"path/filepath"
	"testing"
)

func TestExtractCloudRedirect64(t *testing.T) {
	tmpDir, err := os.MkdirTemp("", "cr_test_64_*")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(tmpDir)

	if err := ExtractCloudRedirect("x86_64", tmpDir); err != nil {
		t.Fatalf("ExtractCloudRedirect failed: %v", err)
	}

	soPath := filepath.Join(tmpDir, "cloud_redirect.so")
	cliPath := filepath.Join(tmpDir, "cloud_redirect_cli")

	for _, p := range []string{soPath, cliPath} {
		fi, err := os.Stat(p)
		if err != nil {
			t.Fatalf("file not found: %s", p)
		}
		if fi.Size() == 0 {
			t.Fatalf("file is empty: %s", p)
		}
		if fi.Mode()&0111 == 0 {
			t.Fatalf("file is not executable: %s", p)
		}
	}

	// Verify ELF class 64-bit (EI_CLASS byte at index 4 == 2)
	header := make([]byte, 5)
	f, err := os.Open(soPath)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if _, err := f.Read(header); err != nil {
		t.Fatal(err)
	}
	if string(header[:4]) != "\x7fELF" {
		t.Fatalf("invalid ELF magic: %v", header[:4])
	}
	if header[4] != 2 {
		t.Fatalf("expected ELF64 (EI_CLASS=2), got %d", header[4])
	}
}

func TestExtractCloudRedirect32(t *testing.T) {
	tmpDir, err := os.MkdirTemp("", "cr_test_32_*")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(tmpDir)

	if err := ExtractCloudRedirect("i686", tmpDir); err != nil {
		t.Fatalf("ExtractCloudRedirect failed: %v", err)
	}

	soPath := filepath.Join(tmpDir, "cloud_redirect.so")
	header := make([]byte, 5)
	f, err := os.Open(soPath)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if _, err := f.Read(header); err != nil {
		t.Fatal(err)
	}
	if string(header[:4]) != "\x7fELF" {
		t.Fatalf("invalid ELF magic: %v", header[:4])
	}
	if header[4] != 1 {
		t.Fatalf("expected ELF32 (EI_CLASS=1), got %d", header[4])
	}
}
