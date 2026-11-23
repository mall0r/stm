package updater

import (
	"fmt"
	"io"
	"net/http"
	"os"
	"path"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"time"

	"stm/internal/config"
	"stm/internal/ui"
)

// ReleaseRepo defines the GitHub repository used for self-updates when running
// outside a local monorepo checkout.
var ReleaseRepo = "mall0r/stm"

// CompareVersions compares two semantic version strings (e.g. "v1.1.0", "1.0.0").
// Returns 1 if v1 > v2, -1 if v1 < v2, and 0 if v1 == v2.
func CompareVersions(v1, v2 string) int {
	clean := func(v string) []int {
		v = strings.TrimSpace(v)
		v = strings.TrimPrefix(v, "v")
		v = strings.TrimPrefix(v, "V")
		// Strip any build metadata or prerelease tags for comparison
		if idx := strings.IndexAny(v, "-+"); idx != -1 {
			v = v[:idx]
		}
		parts := strings.Split(v, ".")
		var nums []int
		for _, p := range parts {
			n, _ := strconv.Atoi(p)
			nums = append(nums, n)
		}
		for len(nums) < 3 {
			nums = append(nums, 0)
		}
		return nums
	}

	p1 := clean(v1)
	p2 := clean(v2)

	for i := 0; i < len(p1) && i < len(p2); i++ {
		if p1[i] > p2[i] {
			return 1
		}
		if p1[i] < p2[i] {
			return -1
		}
	}
	return 0
}

// FetchLatestGitHubReleaseTag checks the latest release tag on GitHub without hitting API rate limits.
func FetchLatestGitHubReleaseTag(client *http.Client) (string, error) {
	if client == nil {
		client = &http.Client{
			Timeout: 3 * time.Second,
			CheckRedirect: func(req *http.Request, via []*http.Request) error {
				return http.ErrUseLastResponse
			},
		}
	}

	resp, err := client.Get(fmt.Sprintf("https://github.com/%s/releases/latest", ReleaseRepo))
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()

	if resp.StatusCode == http.StatusFound || resp.StatusCode == http.StatusMovedPermanently {
		loc := resp.Header.Get("Location")
		if loc != "" {
			tag := path.Base(loc)
			if strings.HasPrefix(tag, "v") || len(tag) > 0 {
				return tag, nil
			}
		}
	}
	return "", fmt.Errorf("could not resolve release tag (status %d)", resp.StatusCode)
}

var fetchLatestReleaseTag = FetchLatestGitHubReleaseTag

// CheckForUpdate determines whether a newer version of stm is available.
func CheckForUpdate(currentVersion string, manifest *config.Manifest) (bool, string) {
	// 1. Check curated manifest first (fastest, offline-safe, already downloaded)
	if manifest != nil && manifest.LatestSTMVersion != "" {
		if CompareVersions(manifest.LatestSTMVersion, currentVersion) > 0 {
			return true, manifest.LatestSTMVersion
		}
		return false, ""
	}

	// 2. Query GitHub releases as fallback
	if tag, err := fetchLatestReleaseTag(nil); err == nil && tag != "" {
		if CompareVersions(tag, currentVersion) > 0 {
			return true, tag
		}
	}

	return false, ""
}

// DownloadAndApplyUpdate downloads the appropriate binary release and atomically replaces the executable.
func DownloadAndApplyUpdate(downloadURL string, exePath string) error {
	if exePath == "" {
		var err error
		exePath, err = os.Executable()
		if err != nil {
			return fmt.Errorf("failed to locate current executable: %w", err)
		}
		exePath, err = filepath.EvalSymlinks(exePath)
		if err != nil {
			return fmt.Errorf("failed to resolve executable symlinks: %w", err)
		}
	}

	exeDir := filepath.Dir(exePath)
	tmpFile, err := os.CreateTemp(exeDir, ".stm-update-*")
	if err != nil {
		return fmt.Errorf("failed to create temporary binary in %s: %w", exeDir, err)
	}
	tmpPath := tmpFile.Name()
	defer os.Remove(tmpPath)

	client := &http.Client{Timeout: 30 * time.Second}
	resp, err := client.Get(downloadURL)
	if err != nil {
		tmpFile.Close()
		return fmt.Errorf("failed to download %s: %w", downloadURL, err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		tmpFile.Close()
		return fmt.Errorf("download returned HTTP %d", resp.StatusCode)
	}

	header := make([]byte, 4)
	n, err := io.ReadFull(resp.Body, header)
	if err != nil || n < 4 || string(header) != "\x7fELF" {
		tmpFile.Close()
		return fmt.Errorf("downloaded file is not a valid ELF binary")
	}

	if _, err := tmpFile.Write(header); err != nil {
		tmpFile.Close()
		return err
	}
	if _, err := io.Copy(tmpFile, resp.Body); err != nil {
		tmpFile.Close()
		return fmt.Errorf("failed to stream binary: %w", err)
	}

	_ = tmpFile.Chmod(0755)
	tmpFile.Close()

	if err := os.Rename(tmpPath, exePath); err != nil {
		return fmt.Errorf("failed to replace %s: %w", exePath, err)
	}

	return nil
}

// AutoUpdateIfAvailable checks for updates and re-execs the new binary if an update occurs.
// When running from the local unified repository, remote self-updates are skipped so local builds are never overwritten.
func AutoUpdateIfAvailable(currentVersion string, manifest *config.Manifest) (bool, error) {
	if os.Getenv("STM_NO_SELF_UPDATE") == "1" || os.Getenv("STM_ALREADY_UPDATED") == "1" {
		return false, nil
	}
	if config.FindLocalRepoDir() != "" {
		return false, nil
	}

	hasUpdate, newVer := CheckForUpdate(currentVersion, manifest)
	if !hasUpdate {
		return false, nil
	}

	ui.Info(fmt.Sprintf("New stm release detected (%s → %s). Auto-upgrading...", currentVersion, newVer))

	target := "stm-linux-amd64"
	if runtime.GOARCH == "386" {
		target = "stm-linux-i686"
	}
	url := fmt.Sprintf("https://github.com/%s/releases/latest/download/%s", ReleaseRepo, target)

	exePath, err := os.Executable()
	if err == nil {
		exePath, _ = filepath.EvalSymlinks(exePath)
	}

	if err := DownloadAndApplyUpdate(url, exePath); err != nil {
		ui.Warn(fmt.Sprintf("Auto-update skipped: %v. Continuing with current version.", err))
		return false, err
	}

	ui.Pass(fmt.Sprintf("Updated stm binary to %s!", newVer))

	// Re-execute the new binary with identical arguments
	env := append(os.Environ(), "STM_ALREADY_UPDATED=1")
	_ = syscall.Exec(exePath, os.Args, env)

	return true, nil
}

// RunUpdateCommand manually checks for and applies stm updates.
func RunUpdateCommand(currentVersion string) error {
	ui.Header("Steam Tool Manager Updater")
	if repoDir := config.FindLocalRepoDir(); repoDir != "" {
		ui.Pass(fmt.Sprintf("Running from unified local repository (%s, v%s)", repoDir, currentVersion))
		ui.Info("Rebuild locally with 'make install-bin' or './install.sh' to update stm.")
		return nil
	}

	manifest := config.FetchLatestManifest()

	hasUpdate, newVer := CheckForUpdate(currentVersion, manifest)
	if !hasUpdate {
		ui.Pass(fmt.Sprintf("stm is already up to date (v%s)", currentVersion))
		return nil
	}

	ui.Info(fmt.Sprintf("New version available: %s (installed: v%s)", newVer, currentVersion))
	ui.Step(1, 1, fmt.Sprintf("Downloading %s...", newVer))

	target := "stm-linux-amd64"
	if runtime.GOARCH == "386" {
		target = "stm-linux-i686"
	}
	url := fmt.Sprintf("https://github.com/%s/releases/latest/download/%s", ReleaseRepo, target)

	exePath, err := os.Executable()
	if err == nil {
		exePath, _ = filepath.EvalSymlinks(exePath)
	}

	if err := DownloadAndApplyUpdate(url, exePath); err != nil {
		ui.Fail(fmt.Sprintf("Failed to update stm: %v", err))
		return err
	}

	ui.Pass(fmt.Sprintf("Successfully upgraded stm to %s!", newVer))
	return nil
}
