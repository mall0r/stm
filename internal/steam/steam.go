package steam

import (
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"strconv"
	"strings"
	"time"
)

// FindSteamDir locates the active Steam data root
func FindSteamDir() (string, error) {
	home := os.Getenv("HOME")
	if home == "" {
		return "", fmt.Errorf("HOME environment variable is empty")
	}

	candidates := []string{
		filepath.Join(home, ".local/share/Steam"),
		filepath.Join(home, ".steam/steam"),
		filepath.Join(home, ".steam/root"),
		filepath.Join(home, ".var/app/com.valvesoftware.Steam/.local/share/Steam"),
	}

	for _, cand := range candidates {
		if fi, err := os.Stat(cand); err == nil && fi.IsDir() {
			realPath, err := filepath.EvalSymlinks(cand)
			if err == nil {
				return realPath, nil
			}
			return cand, nil
		}
	}

	return "", fmt.Errorf("could not locate Steam directory")
}

// FindRealSteamBinary finds the original distro/system Steam executable
func FindRealSteamBinary(skipSelf string) (string, error) {
	home := os.Getenv("HOME")
	candidates := []string{
		"/usr/lib/steam/steam",
		"/usr/games/steam",
		"/usr/bin/steam",
		filepath.Join(home, ".local/share/Steam/steam.sh"),
		filepath.Join(home, ".steam/steam/steam.sh"),
	}

	for _, cand := range candidates {
		if fi, err := os.Stat(cand); err == nil && !fi.IsDir() && (fi.Mode()&0111 != 0) {
			real, err := filepath.EvalSymlinks(cand)
			if err == nil && real != skipSelf {
				// Verify it is not an old slsteam-moon shim
				if !isLauncherShim(cand) {
					return real, nil
				}
			}
		}
	}

	return "", fmt.Errorf("no real steam binary found")
}

func isLauncherShim(path string) bool {
	f, err := os.Open(path)
	if err != nil {
		return false
	}
	defer f.Close()

	buf := make([]byte, 512)
	n, _ := f.Read(buf)
	return strings.Contains(string(buf[:n]), "slsteam-moon system launcher shim")
}

// DetectElfClass checks if a file is 32-bit or 64-bit ELF (inspects EI_CLASS byte)
func DetectElfClass(path string) (int, error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, err
	}
	defer f.Close()

	hdr := make([]byte, 5)
	if _, err := io.ReadFull(f, hdr); err != nil {
		return 0, err
	}
	if string(hdr[:4]) != "\x7fELF" {
		return 0, fmt.Errorf("not an ELF binary")
	}

	switch hdr[4] {
	case 1:
		return 32, nil
	case 2:
		return 64, nil
	default:
		return 0, fmt.Errorf("unknown ELF class: %d", hdr[4])
	}
}

// DetectSteamArch identifies if the given or active Steam root is 64-bit or 32-bit
func DetectSteamArch(steamDir string) string {
	if steamDir != "" {
		// Check for 64-bit steamclient or marker
		for _, cand := range []string{
			filepath.Join(steamDir, "steamrt64/steamclient.so"),
			filepath.Join(steamDir, "steamrt64/steam"),
		} {
			if class, err := DetectElfClass(cand); err == nil && class == 64 {
				return "x86_64"
			}
		}
		if _, err := os.Stat(filepath.Join(steamDir, ".steam-enable-steamrt64-client")); err == nil {
			return "x86_64"
		}
	}

	return DetectActiveSteamArch()
}

// DetectActiveSteamArch identifies if the active Steam binary is 64-bit or 32-bit ELF
func DetectActiveSteamArch() string {
	realSteam, err := FindRealSteamBinary("")
	if err == nil {
		class, err := DetectElfClass(realSteam)
		if err == nil {
			if class == 64 {
				return "x86_64"
			}
			return "i686"
		}
	}

	sdir, err := FindSteamDir()
	if err == nil {
		if _, err := os.Stat(filepath.Join(sdir, ".steam-enable-steamrt64-client")); err == nil {
			return "x86_64"
		}
		for _, cand := range []string{
			filepath.Join(sdir, "steamrt64/steamclient.so"),
			filepath.Join(sdir, "steamrt64/steam"),
		} {
			if class, err := DetectElfClass(cand); err == nil && class == 64 {
				return "x86_64"
			}
		}
	}

	if runtime.GOARCH == "amd64" {
		return "x86_64"
	}
	return "i686"
}

// IsSteamRunning checks if steam or steamwebhelper processes are active
var IsSteamRunning = func() bool {
	out, err := exec.Command("pgrep", "-x", "steam").Output()
	if err == nil && len(strings.TrimSpace(string(out))) > 0 {
		return true
	}
	out, err = exec.Command("pgrep", "-x", "steamwebhelper").Output()
	return err == nil && len(strings.TrimSpace(string(out))) > 0
}

// KillSteam terminates steam, steamwebhelper, and lumen
func KillSteam() {
	_ = exec.Command("pkill", "-9", "-x", "steam").Run()
	_ = exec.Command("pkill", "-9", "-x", "steamwebhelper").Run()
	_ = exec.Command("pkill", "-9", "-x", "lumen").Run()
	time.Sleep(1 * time.Second)
}

// CheckCEFPort tests if Steam's CEF remote debugging endpoint is responding
// It checks any dynamic port registered in ~/.local/share/Lumen/cef_port or
// passed in steamwebhelper commandline args, falling back to port 8080.
func CheckCEFPort() (bool, int) {
	home := os.Getenv("HOME")
	seen := make(map[int]bool)
	var ports []int

	addPort := func(p int) {
		if p > 0 && !seen[p] {
			seen[p] = true
			ports = append(ports, p)
		}
	}

	// 1. Check ~/.local/share/Lumen/cef_port and SLSsteam/cef_port
	for _, cand := range []string{
		filepath.Join(home, ".local/share/Lumen/cef_port"),
		filepath.Join(home, ".local/share/SLSsteam/cef_port"),
	} {
		if data, err := os.ReadFile(cand); err == nil {
			fields := strings.Fields(string(data))
			if len(fields) > 0 {
				if p, err := strconv.Atoi(fields[0]); err == nil {
					addPort(p)
				}
			}
		}
	}

	// 2. Discover port from running steamwebhelper commandline arguments
	if p := DiscoverSteamWebHelperPort(); p > 0 {
		addPort(p)
	}

	// 3. Fallback standard CEF port
	addPort(8080)

	client := http.Client{Timeout: 1200 * time.Millisecond}
	for _, p := range ports {
		resp, err := client.Get(fmt.Sprintf("http://127.0.0.1:%d/json/version", p))
		if err == nil {
			body, _ := io.ReadAll(resp.Body)
			resp.Body.Close()
			if strings.Contains(string(body), "Browser") || strings.Contains(string(body), "webhelper") {
				return true, p
			}
		}
	}
	if len(ports) > 0 {
		return false, ports[0]
	}
	return false, 8080
}

// DiscoverSteamWebHelperPort inspects running steamwebhelper arguments for --remote-debugging-port
var DiscoverSteamWebHelperPort = func() int {
	if out, err := exec.Command("pgrep", "-a", "steamwebhelper").Output(); err == nil {
		re := regexp.MustCompile(`--remote-debugging-port=(\d+)`)
		if matches := re.FindStringSubmatch(string(out)); len(matches) > 1 {
			if p, err := strconv.Atoi(matches[1]); err == nil {
				return p
			}
		}
	}
	return 0
}

// IsSteamWebHelperRunning checks if steamwebhelper is active
var IsSteamWebHelperRunning = func() bool {
	out, err := exec.Command("pgrep", "-f", "steamwebhelper").Output()
	return err == nil && len(strings.TrimSpace(string(out))) > 0
}

// CleanBlockingSteamCfg removes legacy update-inhibiting directives
// (BootStrapperInhibitAll=enable / BootStrapperForceSelfUpdate=disable)
// from steam.cfg / Steam.cfg which cause SteamOS Gaming Mode updater check error 40.
func CleanBlockingSteamCfg(steamDir string) (bool, error) {
	if steamDir == "" {
		return false, nil
	}
	cleanedAny := false
	for _, name := range []string{"steam.cfg", "Steam.cfg"} {
		cfgPath := filepath.Join(steamDir, name)
		data, err := os.ReadFile(cfgPath)
		if err != nil {
			continue
		}
		lines := strings.Split(string(data), "\n")
		var retained []string
		modified := false
		for _, line := range lines {
			trimmed := strings.TrimSpace(line)
			if strings.HasPrefix(trimmed, "BootStrapperInhibitAll") || strings.HasPrefix(trimmed, "BootStrapperForceSelfUpdate") {
				modified = true
				continue
			}
			if trimmed != "" {
				retained = append(retained, line)
			}
		}
		if modified {
			cleanedAny = true
			if len(retained) == 0 {
				_ = os.Remove(cfgPath)
			} else {
				_ = os.WriteFile(cfgPath, []byte(strings.Join(retained, "\n")+"\n"), 0644)
			}
		}
	}
	return cleanedAny, nil
}

// HasBlockingSteamCfg checks if steam.cfg contains update-inhibiting directives
func HasBlockingSteamCfg(steamDir string) bool {
	if steamDir == "" {
		return false
	}
	for _, name := range []string{"steam.cfg", "Steam.cfg"} {
		data, err := os.ReadFile(filepath.Join(steamDir, name))
		if err == nil {
			s := string(data)
			if strings.Contains(s, "BootStrapperInhibitAll") || strings.Contains(s, "BootStrapperForceSelfUpdate") {
				return true
			}
		}
	}
	return false
}

// EnsureCEFDebugFiles touches .cef-enable-remote-debugging in all Steam roots
func EnsureCEFDebugFiles(steamDir string) {
	home := os.Getenv("HOME")
	roots := []string{
		steamDir,
		filepath.Join(home, ".local/share/Steam"),
		filepath.Join(home, ".steam/steam"),
		filepath.Join(home, ".steam/root"),
		filepath.Join(home, ".steam/debian-installation"),
	}

	for _, r := range roots {
		if fi, err := os.Stat(r); err == nil && fi.IsDir() {
			marker := filepath.Join(r, ".cef-enable-remote-debugging")
			if _, err := os.Stat(marker); os.IsNotExist(err) {
				_ = os.WriteFile(marker, []byte(""), 0644)
			}
		}
	}
}

// UnlockPackageDir ensures the Steam package folder is writable
func UnlockPackageDir(steamDir string) error {
	pkgDir := filepath.Join(steamDir, "package")
	return os.Chmod(pkgDir, 0755)
}

// EnableSteam64 creates .steam-enable-steamrt64-client and removes .steam-disable-steamrt64-client
func EnableSteam64(steamDir string) {
	home := os.Getenv("HOME")
	roots := []string{
		steamDir,
		filepath.Join(home, ".local/share/Steam"),
		filepath.Join(home, ".steam/steam"),
		filepath.Join(home, ".steam/root"),
		filepath.Join(home, ".steam/debian-installation"),
	}

	for _, r := range roots {
		if fi, err := os.Stat(r); err == nil && fi.IsDir() {
			marker := filepath.Join(r, ".steam-enable-steamrt64-client")
			if _, err := os.Stat(marker); os.IsNotExist(err) {
				_ = os.WriteFile(marker, []byte(""), 0644)
			}
			_ = os.Remove(filepath.Join(r, ".steam-disable-steamrt64-client"))
		}
	}
}

// DisableSteam64 creates .steam-disable-steamrt64-client and removes .steam-enable-steamrt64-client
func DisableSteam64(steamDir string) {
	home := os.Getenv("HOME")
	roots := []string{
		steamDir,
		filepath.Join(home, ".local/share/Steam"),
		filepath.Join(home, ".steam/steam"),
		filepath.Join(home, ".steam/root"),
		filepath.Join(home, ".steam/debian-installation"),
	}

	for _, r := range roots {
		if fi, err := os.Stat(r); err == nil && fi.IsDir() {
			marker := filepath.Join(r, ".steam-disable-steamrt64-client")
			if _, err := os.Stat(marker); os.IsNotExist(err) {
				_ = os.WriteFile(marker, []byte(""), 0644)
			}
			_ = os.Remove(filepath.Join(r, ".steam-enable-steamrt64-client"))
		}
	}
}

// ClearLocks removes safe_mode and error counter states
func ClearLocks(steamDir string) {
	home := os.Getenv("HOME")
	stateDir := filepath.Join(home, ".local/state/slsteam-moon")

	matches, err := filepath.Glob(filepath.Join(stateDir, "safe_mode*"))
	if err == nil {
		for _, m := range matches {
			_ = os.Remove(m)
		}
	}
	_ = os.Remove(filepath.Join(stateDir, "safe_mode"))
	_ = os.Remove(filepath.Join(stateDir, "safe_mode.user"))
	_ = os.WriteFile(filepath.Join(stateDir, "boot_fail_count"), []byte("0\n"), 0644)
}

// ClearAppCache removes cached package license information (packageinfo.vdf)
// forcing Steam to rebuild package ownership directly from SLSsteam on launch.
// appinfo.vdf is intentionally preserved: slsteam-moon splices managed games
// into appcache/appinfo.vdf at pre-init before Steam reads it, and deleting it
// makes added games invisible until Steam writes a new cache and is restarted.
func ClearAppCache(steamDir string) {
	home := os.Getenv("HOME")
	roots := []string{
		steamDir,
		filepath.Join(home, ".local/share/Steam"),
		filepath.Join(home, ".steam/steam"),
		filepath.Join(home, ".steam/root"),
		filepath.Join(home, ".steam/debian-installation"),
	}

	for _, r := range roots {
		if r != "" {
			_ = os.Remove(filepath.Join(r, "appcache/packageinfo.vdf"))
		}
	}
}

// CheckSLSsteamLogFailure inspects the latest boot session in ~/.SLSsteam.log
// and reports whether SLSsteam aborted due to missing patterns or Steam export/VFTable errors.
func CheckSLSsteamLogFailure(home string) (bool, string) {
	if home == "" {
		home = os.Getenv("HOME")
	}
	if home == "" {
		return false, ""
	}

	data, err := os.ReadFile(filepath.Join(home, ".SLSsteam.log"))
	if err != nil || len(data) == 0 {
		return false, ""
	}

	content := string(data)
	startIdx := -1
	for _, marker := range []string{"buildid: SLSsteam.so", "SLSsteam loading in steam"} {
		if idx := strings.LastIndex(content, marker); idx > startIdx {
			startIdx = idx
		}
	}

	tail := content
	if startIdx >= 0 {
		tail = content[startIdx:]
	}

	failures := []struct {
		needle string
		reason string
	}{
		{"Failed to find all patterns", "Failed to find all patterns! Aborting..."},
		{"Failed to find steam exports", "Failed to find steam exports"},
		{"Failed to parse VFTables", "Failed to parse VFTables"},
	}

	for _, f := range failures {
		if strings.Contains(tail, f.needle) {
			return true, f.reason
		}
	}

	return false, ""
}
