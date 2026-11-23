package assets

import (
	"bytes"
	"compress/gzip"
	_ "embed"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

//go:embed cloud_redirect_64.so.gz
var CloudRedirect64SoGz []byte

//go:embed cloud_redirect_cli_64.gz
var CloudRedirect64CliGz []byte

//go:embed cloud_redirect_32.so.gz
var CloudRedirect32SoGz []byte

//go:embed cloud_redirect_cli_32.gz
var CloudRedirect32CliGz []byte

func decompress(gzData []byte) ([]byte, error) {
	if len(gzData) == 0 {
		return nil, fmt.Errorf("empty compressed asset")
	}
	r, err := gzip.NewReader(bytes.NewReader(gzData))
	if err != nil {
		return nil, err
	}
	defer r.Close()

	return io.ReadAll(r)
}

// GetEmbeddedCloudRedirect returns the raw ELF bytes for cloud_redirect.so for the given arch.
func GetEmbeddedCloudRedirect(arch string) ([]byte, error) {
	normalized := strings.ToLower(arch)
	if normalized == "x86_64" || normalized == "64" || normalized == "amd64" {
		return decompress(CloudRedirect64SoGz)
	}
	return decompress(CloudRedirect32SoGz)
}

// GetEmbeddedCloudRedirectCLI returns the raw ELF bytes for cloud_redirect_cli for the given arch.
func GetEmbeddedCloudRedirectCLI(arch string) ([]byte, error) {
	normalized := strings.ToLower(arch)
	if normalized == "x86_64" || normalized == "64" || normalized == "amd64" {
		return decompress(CloudRedirect64CliGz)
	}
	return decompress(CloudRedirect32CliGz)
}

// ExtractCloudRedirect writes out the matching cloud_redirect.so and cloud_redirect_cli
// into destDir, with 0755 permissions. It also creates matching arch subdirectories
// for maximum forward/dual-arch compatibility.
func ExtractCloudRedirect(arch string, destDir string) error {
	if err := os.MkdirAll(destDir, 0755); err != nil {
		return fmt.Errorf("failed to create destination dir: %w", err)
	}

	soBytes, err := GetEmbeddedCloudRedirect(arch)
	if err != nil {
		return fmt.Errorf("failed to decompress cloud_redirect.so: %w", err)
	}

	cliBytes, err := GetEmbeddedCloudRedirectCLI(arch)
	if err != nil {
		return fmt.Errorf("failed to decompress cloud_redirect_cli: %w", err)
	}

	soPath := filepath.Join(destDir, "cloud_redirect.so")
	if err := os.WriteFile(soPath, soBytes, 0755); err != nil {
		return fmt.Errorf("failed to write cloud_redirect.so: %w", err)
	}

	cliPath := filepath.Join(destDir, "cloud_redirect_cli")
	if err := os.WriteFile(cliPath, cliBytes, 0755); err != nil {
		return fmt.Errorf("failed to write cloud_redirect_cli: %w", err)
	}

	// Also deploy to arch subfolder (x86_64 or i686)
	subDirName := "x86_64"
	if strings.ToLower(arch) == "i686" || arch == "32" || strings.ToLower(arch) == "386" {
		subDirName = "i686"
	}
	subDir := filepath.Join(destDir, subDirName)
	_ = os.MkdirAll(subDir, 0755)
	_ = os.WriteFile(filepath.Join(subDir, "cloud_redirect.so"), soBytes, 0755)
	_ = os.WriteFile(filepath.Join(subDir, "cloud_redirect_cli"), cliBytes, 0755)

	return nil
}
