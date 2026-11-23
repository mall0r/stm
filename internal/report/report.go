package report

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"time"

	"stm/internal/config"
	"stm/internal/steam"
	"stm/internal/ui"
)

// GenerateReport produces a comprehensive, sanitized markdown troubleshooting report
func GenerateReport(version string) string {
	var sb strings.Builder

	sb.WriteString("# stm Diagnostic & Troubleshooting Report\n")
	sb.WriteString(fmt.Sprintf("Generated: %s\n", time.Now().UTC().Format(time.RFC3339)))
	sb.WriteString(fmt.Sprintf("stm Version: v%s\n\n", version))

	// 1. Operating System & Environment
	sb.WriteString("## 1. Environment & Operating System\n")
	sb.WriteString(fmt.Sprintf("- OS / Arch: %s / %s\n", runtime.GOOS, runtime.GOARCH))
	if pretty := getOSPrettyName(); pretty != "" {
		sb.WriteString(fmt.Sprintf("- Distribution: %s\n", pretty))
	}
	if kernel := getKernelVersion(); kernel != "" {
		sb.WriteString(fmt.Sprintf("- Kernel: %s\n", kernel))
	}
	sb.WriteString(fmt.Sprintf("- Desktop / Session: %s (Type: %s)\n",
		getEnvDefault("XDG_CURRENT_DESKTOP", "unknown"),
		getEnvDefault("XDG_SESSION_TYPE", "unknown")))
	sb.WriteString(fmt.Sprintf("- Display / Wayland: %s / %s\n",
		getEnvDefault("DISPLAY", "none"),
		getEnvDefault("WAYLAND_DISPLAY", "none")))

	// Active Channel
	activeChannel := config.GetActiveChannel()
	sb.WriteString(fmt.Sprintf("- Active Release Channel: %s\n\n", activeChannel))

	// 2. Steam Environment & Process
	sb.WriteString("## 2. Steam Installation & State\n")
	sdir, err := steam.FindSteamDir()
	if err != nil || sdir == "" {
		sb.WriteString("- Steam Directory: NOT FOUND\n")
	} else {
		sb.WriteString(fmt.Sprintf("- Steam Directory: %s\n", sdir))
		sb.WriteString(fmt.Sprintf("- Active Client Runtime: %s\n", steam.DetectActiveSteamArch()))

		isOpen, port := steam.CheckCEFPort()
		if isOpen {
			sb.WriteString(fmt.Sprintf("- CEF Debug Port: %d (OPEN & Responding)\n", port))
		} else {
			sb.WriteString(fmt.Sprintf("- CEF Debug Port: %d (Closed / Not Responding)\n", port))
		}

		pids := getSteamPIDs()
		if len(pids) > 0 {
			sb.WriteString(fmt.Sprintf("- Running Steam PIDs: %s\n", strings.Join(pids, ", ")))
		} else {
			sb.WriteString("- Steam Process: Not currently running\n")
		}
	}
	sb.WriteString("\n")

	// 3. Components & Hooks Inspection
	sb.WriteString("## 3. Installed Components & Hooks\n")
	home := os.Getenv("HOME")
	if home != "" {
		slsSo := filepath.Join(home, ".local/share/SLSsteam/SLSsteam.so")
		inspectFileEntry(&sb, "SLSsteam Hook", slsSo)

		crSo := filepath.Join(home, ".local/share/CloudRedirect/cloud_redirect.so")
		inspectFileEntry(&sb, "CloudRedirect Hook", crSo)

		lumenBin := filepath.Join(home, ".local/share/Lumen/lumen")
		inspectFileEntry(&sb, "Lumen Sidecar", lumenBin)

		slsShim := filepath.Join(home, ".local/share/SLSsteam/path/steam")
		inspectFileEntry(&sb, "SLSsteam Shim Path", slsShim)

		userLauncher := filepath.Join(home, ".local/bin/steam")
		inspectFileEntry(&sb, "Universal Launcher", userLauncher)

		// Config flags
		cfgPath := filepath.Join(home, ".config/SLSsteam/config.yaml")
		if fi, err := os.Stat(cfgPath); err == nil && !fi.IsDir() {
			sb.WriteString(fmt.Sprintf("- SLSsteam Config: %s (present, %d bytes)\n", cfgPath, fi.Size()))
		} else {
			sb.WriteString("- SLSsteam Config: Missing (~/.config/SLSsteam/config.yaml)\n")
		}

		crCfg := filepath.Join(home, ".config/CloudRedirect/config.json")
		if fi, err := os.Stat(crCfg); err == nil && !fi.IsDir() {
			sb.WriteString(fmt.Sprintf("- CloudRedirect Config: %s (present, %d bytes)\n", crCfg, fi.Size()))
		} else {
			sb.WriteString("- CloudRedirect Config: Missing (~/.config/CloudRedirect/config.json)\n")
		}
	}
	sb.WriteString("\n")

	// 4. Sanitized Recent SLSsteam Log
	sb.WriteString("## 4. Sanitized Hook Log (Tail)\n")
	logTail := GetSanitizedLogTail(60)
	if logTail != "" {
		sb.WriteString("```\n")
		sb.WriteString(logTail)
		sb.WriteString("\n```\n")
	} else {
		sb.WriteString("*(No ~/.SLSsteam.log found or log is empty)*\n")
	}

	return sb.String()
}

// GetSanitizedLogTail reads the tail of ~/.SLSsteam.log and sanitizes tokens and keys
func GetSanitizedLogTail(maxLines int) string {
	home := os.Getenv("HOME")
	if home == "" {
		return ""
	}
	logPath := filepath.Join(home, ".SLSsteam.log")
	data, err := os.ReadFile(logPath)
	if err != nil {
		return ""
	}

	lines := strings.Split(string(data), "\n")
	start := len(lines) - maxLines
	if start < 0 {
		start = 0
	}
	selected := lines[start:]

	// Regex sanitizers
	reHex32 := regexp.MustCompile(`\b[a-fA-F0-9]{32}\b`)
	reEmail := regexp.MustCompile(`[a-zA-Z0-9._%+-]+@[a-zA-Z0-9.-]+\.[a-zA-Z]{2,}`)
	reSteamID := regexp.MustCompile(`\[U:1:[0-9]+\]`)

	var sanitized []string
	for _, l := range selected {
		clean := l
		clean = reHex32.ReplaceAllString(clean, "[REDACTED_32HEX]")
		clean = reEmail.ReplaceAllString(clean, "[REDACTED_EMAIL]")
		clean = reSteamID.ReplaceAllString(clean, "[U:1:REDACTED]")
		sanitized = append(sanitized, clean)
	}

	return strings.Join(sanitized, "\n")
}

// PrintRecentLogs prints the sanitized tail of ~/.SLSsteam.log to the terminal
func PrintRecentLogs(lines int) {
	ui.Header(fmt.Sprintf("Recent SLSsteam Logs (Last %d Lines)", lines))
	tail := GetSanitizedLogTail(lines)
	if tail == "" {
		ui.Info("No ~/.SLSsteam.log file found.")
	} else {
		fmt.Println(tail)
	}
	ui.Footer()
}

// SaveReport writes the diagnostic report to a destination file
func SaveReport(reportContent string, outPath string) error {
	if outPath == "" {
		outPath = "stm-report.txt"
	}
	return os.WriteFile(outPath, []byte(reportContent), 0644)
}

// CopyToClipboard attempts to copy the report content to the system clipboard
func CopyToClipboard(content string) error {
	// Try wl-copy first (Wayland)
	if _, err := exec.LookPath("wl-copy"); err == nil {
		cmd := exec.Command("wl-copy")
		cmd.Stdin = strings.NewReader(content)
		if err := cmd.Run(); err == nil {
			return nil
		}
	}

	// Try xclip (X11)
	if _, err := exec.LookPath("xclip"); err == nil {
		cmd := exec.Command("xclip", "-selection", "clipboard")
		cmd.Stdin = strings.NewReader(content)
		if err := cmd.Run(); err == nil {
			return nil
		}
	}

	// Try xsel (X11)
	if _, err := exec.LookPath("xsel"); err == nil {
		cmd := exec.Command("xsel", "--clipboard", "--input")
		cmd.Stdin = strings.NewReader(content)
		if err := cmd.Run(); err == nil {
			return nil
		}
	}

	return fmt.Errorf("no clipboard utility found (install wl-clipboard, xclip, or xsel)")
}

func inspectFileEntry(sb *strings.Builder, label, path string) {
	fi, err := os.Lstat(path)
	if err != nil {
		sb.WriteString(fmt.Sprintf("- %s: Not found (%s)\n", label, path))
		return
	}

	if fi.Mode()&os.ModeSymlink != 0 {
		target, _ := os.Readlink(path)
		sb.WriteString(fmt.Sprintf("- %s: SYMLINK -> %s (Perm: %v)\n", label, target, fi.Mode().Perm()))
		return
	}

	// Regular file: get size, SHA256 prefix, and ELF class if binary
	hash := computeFileSHA256Prefix(path, 12)
	elfDesc := ""
	if elfClass, err := steam.DetectElfClass(path); err == nil {
		elfDesc = fmt.Sprintf(" [ELF %d-bit]", elfClass)
	}

	sb.WriteString(fmt.Sprintf("- %s: %s (Size: %d bytes, Perm: %04o, SHA: %s%s)\n",
		label, path, fi.Size(), fi.Mode().Perm(), hash, elfDesc))
}

func computeFileSHA256Prefix(path string, length int) string {
	f, err := os.Open(path)
	if err != nil {
		return "unknown"
	}
	defer f.Close()

	h := sha256.New()
	if _, err := io.Copy(h, f); err != nil {
		return "unknown"
	}
	full := hex.EncodeToString(h.Sum(nil))
	if len(full) > length {
		return full[:length]
	}
	return full
}

func getOSPrettyName() string {
	data, err := os.ReadFile("/etc/os-release")
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(line, "PRETTY_NAME=") {
			val := strings.TrimPrefix(line, "PRETTY_NAME=")
			return strings.Trim(val, `"'`)
		}
	}
	return ""
}

func getKernelVersion() string {
	out, err := exec.Command("uname", "-r").Output()
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(out))
}

func getEnvDefault(key, fallback string) string {
	val := os.Getenv(key)
	if val == "" {
		return fallback
	}
	return val
}

func getSteamPIDs() []string {
	out, err := exec.Command("pgrep", "-u", strconv.Itoa(os.Getuid()), "-f", "steamrt64/steam|ubuntu12_32/steam").Output()
	if err != nil {
		return nil
	}
	var res []string
	for _, p := range strings.Fields(string(out)) {
		if p != "" {
			res = append(res, p)
		}
	}
	return res
}
