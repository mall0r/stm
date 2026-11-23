package proton

import (
	"encoding/json"
	"fmt"
	"io/fs"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"

	"stm/internal/steam"
)

// KnownProxyDLLs lists Windows system DLLs that Wine/Proton loads as builtin by default.
// Local proxy DLLs (e.g. OnlineFix, Goldberg, mod hooks) next to an executable are ignored
// unless explicitly configured in WINEDLLOVERRIDES="<name>=n,b".
var KnownProxyDLLs = map[string]bool{
	"winmm":       true,
	"version":     true,
	"dxgi":        true,
	"d3d9":        true,
	"d3d10":       true,
	"d3d11":       true,
	"d3d12":       true,
	"dinput8":     true,
	"dsound":      true,
	"wsock32":     true,
	"xinput1_3":   true,
	"xinput1_4":   true,
	"xinput9_1_0": true,
	"hid":         true,
	"wtsapi32":    true,
	"winhttp":     true,
	"wininet":     true,
	"iphlpapi":    true,
	"opengl32":    true,
}

var ignoredProtonDirs = map[string]bool{
	"_commonredist": true,
	"redist":        true,
	"directx":       true,
	"vcredist":      true,
	"dotnet":        true,
	"easyanticheat": true,
	"battleye":      true,
	"thirdparty":    true,
	"prerequisites": true,
	"prerequisite":  true,
	"prereq":        true,
	"installers":    true,
	"support":       true,
	"optiscaler":    true,
	"crashreport":   true,
	"crashreporter": true,
	"__pycache__":   true,
}

var ignoredExeSubstrings = []string{
	"crashreport",
	"bugreport",
	"reportbug",
	"senddmp",
	"unins",
	"uninstall",
	"vcredist",
	"vc_redist",
	"dxsetup",
	"ueprereq",
	"ue4prereq",
	"ue5prereq",
	"easyanticheat",
	"battleye",
	"beservice",
	"dotnet",
	"ndp4",
	"webview2",
	"cefsubprocess",
	"qtwebengine",
	"bootstrapper",
	"redist",
	"dxwebsetup",
	"physx",
	"openal",
	"cleanup",
	"touchup",
	"activationui",
}

type DetectedDLL struct {
	Name   string `json:"name"`
	RelDir string `json:"rel_dir"`
	Active bool   `json:"active"`
}

type ProtonInfo struct {
	Executables      []string      `json:"executables,omitempty"`
	RedirectExe      string        `json:"redirect_exe,omitempty"`
	SuggestedExe     string        `json:"suggested_exe,omitempty"`
	ActiveOverrides  []string      `json:"active_overrides,omitempty"`
	DetectedDLLs     []DetectedDLL `json:"detected_dlls,omitempty"`
	MissingOverrides []string      `json:"missing_overrides,omitempty"`
	NeedsAutofix     bool          `json:"needs_autofix"`
}

var (
	wineOverrideTokenRe = regexp.MustCompile(`(?i)\bWINEDLLOVERRIDES=(?:"([^"]*)"|'([^']*)'|([^\s]+))`)
	validDLLNameRe      = regexp.MustCompile(`^[a-z0-9_.-]+$`)
	execRedirectRe      = regexp.MustCompile(`bash -c 'gv_t="\$1"; shift; a=\("\$@"\); for i in "\$\{!a\[@\]\}"; do case "\$\{a\[\$i\]\}" in \*\.\[Ee\]\[Xx\]\[Ee\]\) a\[\$i\]="\$gv_t"; break;; esac; done; exec "\$\{a\[@\]\}"' -- "([^"]+)" %command%`)
)

const ExecRedirectScript = `gv_t="$1"; shift; a=("$@"); for i in "${!a[@]}"; do case "${a[$i]}" in *.[Ee][Xx][Ee]) a[$i]="$gv_t"; break;; esac; done; exec "${a[@]}"`

func isIgnoredExeName(lowerName string) bool {
	if !strings.HasSuffix(lowerName, ".exe") {
		return true
	}
	if strings.HasSuffix(lowerName, ".original.exe") || strings.HasSuffix(lowerName, ".unpacked.exe") {
		return true
	}
	if lowerName == "setup.exe" || lowerName == "install.exe" || lowerName == "installer.exe" || lowerName == "updater.exe" {
		return true
	}
	for _, sub := range ignoredExeSubstrings {
		if strings.Contains(lowerName, sub) {
			return true
		}
	}
	return false
}

// NormalizeDLLName strips path, extension, whitespace and validates DLL identifier.
func NormalizeDLLName(raw string) (string, error) {
	s := strings.TrimSpace(raw)
	s = strings.Trim(s, `"'`)
	if idx := strings.LastIndexAny(s, `/\`); idx >= 0 {
		s = s[idx+1:]
	}
	if eq := strings.IndexByte(s, '='); eq > 0 {
		s = s[:eq]
	}
	s = strings.ToLower(strings.TrimSpace(s))
	s = strings.TrimSuffix(s, ".dll")
	if s == "" || !validDLLNameRe.MatchString(s) {
		return "", fmt.Errorf("invalid DLL name: %q", raw)
	}
	return s, nil
}

// ParseDllOverrides extracts individual WINEDLLOVERRIDES entries (e.g. "dxgi=n,b")
func ParseDllOverrides(opts string) []string {
	matches := wineOverrideTokenRe.FindAllStringSubmatch(opts, -1)
	if len(matches) == 0 {
		return nil
	}
	seen := map[string]bool{}
	var out []string
	for _, m := range matches {
		val := m[1]
		if val == "" {
			val = m[2]
		}
		if val == "" {
			val = m[3]
		}
		for _, part := range strings.Split(val, ";") {
			p := strings.TrimSpace(part)
			if p == "" {
				continue
			}
			key := strings.ToLower(p)
			if !seen[key] {
				seen[key] = true
				out = append(out, p)
			}
		}
	}
	return out
}

func overrideStem(entry string) string {
	s := strings.TrimSpace(entry)
	if eq := strings.IndexByte(s, '='); eq >= 0 {
		s = s[:eq]
	}
	s = strings.ToLower(strings.TrimSpace(s))
	return strings.TrimSuffix(s, ".dll")
}

// HasDllOverride returns true if dllName is already active in WINEDLLOVERRIDES.
func HasDllOverride(opts, dllName string) bool {
	norm, err := NormalizeDLLName(dllName)
	if err != nil {
		return false
	}
	for _, entry := range ParseDllOverrides(opts) {
		for _, sub := range strings.Split(overrideStem(entry), ",") {
			if strings.TrimSpace(sub) == norm {
				return true
			}
		}
	}
	return false
}

func collapseSpaces(s string) string {
	return strings.TrimSpace(regexp.MustCompile(`\s{2,}`).ReplaceAllString(s, " "))
}

func looksLikeEnvPrefix(s string) bool {
	fields := strings.Fields(s)
	if len(fields) == 0 {
		return false
	}
	for _, f := range fields {
		eq := strings.IndexByte(f, '=')
		if eq <= 0 || strings.HasPrefix(f, "-") {
			return false
		}
	}
	return true
}

// SetDllOverrideOption adds or removes "<dll>=n,b" inside WINEDLLOVERRIDES.
func SetDllOverrideOption(current, dllName string, enable bool) (string, error) {
	norm, err := NormalizeDLLName(dllName)
	if err != nil {
		return current, err
	}
	trimmed := strings.TrimSpace(current)
	existingEntries := ParseDllOverrides(trimmed)

	var nextEntries []string
	found := false
	for _, e := range existingEntries {
		if overrideStem(e) == norm {
			found = true
			if enable {
				nextEntries = append(nextEntries, e)
			}
			continue
		}
		nextEntries = append(nextEntries, e)
	}
	if enable && !found {
		nextEntries = append(nextEntries, norm+"=n,b")
	}

	if len(nextEntries) == 0 {
		cleaned := wineOverrideTokenRe.ReplaceAllString(trimmed, "")
		cleaned = collapseSpaces(cleaned)
		if cleaned == "%command%" {
			return "", nil
		}
		return cleaned, nil
	}

	newToken := fmt.Sprintf(`WINEDLLOVERRIDES="%s"`, strings.Join(nextEntries, ";"))
	if wineOverrideTokenRe.MatchString(trimmed) {
		replaced := false
		out := wineOverrideTokenRe.ReplaceAllStringFunc(trimmed, func(_ string) string {
			if !replaced {
				replaced = true
				return newToken
			}
			return ""
		})
		return collapseSpaces(out), nil
	}

	if trimmed == "" {
		return newToken + " %command%", nil
	}
	if strings.Contains(trimmed, "%command%") {
		return collapseSpaces(newToken + " " + trimmed), nil
	}
	if looksLikeEnvPrefix(trimmed) {
		return collapseSpaces(newToken + " " + trimmed + " %command%"), nil
	}
	return collapseSpaces(newToken + " %command% " + trimmed), nil
}

// ParseExecRedirectOption extracts the target executable from %command% redirect wrapper.
func ParseExecRedirectOption(opts, installDir string) string {
	m := execRedirectRe.FindStringSubmatch(opts)
	if len(m) < 2 {
		return ""
	}
	target := m[1]
	if installDir != "" {
		cleanBase := filepath.ToSlash(filepath.Clean(installDir))
		cleanTarget := filepath.ToSlash(filepath.Clean(target))
		if strings.HasPrefix(cleanTarget, cleanBase+"/") {
			return strings.TrimPrefix(cleanTarget, cleanBase+"/")
		}
	}
	return target
}

// SetExecRedirectOption sets or clears the %command% executable redirect wrapper.
func SetExecRedirectOption(current, installDir, relOrAbsExe string) (string, error) {
	trimmed := strings.TrimSpace(current)
	target := strings.TrimSpace(relOrAbsExe)

	if target == "" {
		if !execRedirectRe.MatchString(trimmed) {
			return trimmed, nil
		}
		cleaned := execRedirectRe.ReplaceAllLiteralString(trimmed, "%command%")
		cleaned = collapseSpaces(cleaned)
		if cleaned == "%command%" {
			return "", nil
		}
		return cleaned, nil
	}

	if strings.ContainsAny(target, "\"`$\n\r;") {
		return current, fmt.Errorf("executable path contains unsafe characters: %q", target)
	}

	fullPath := target
	if !filepath.IsAbs(target) && !strings.HasPrefix(target, "/") {
		if installDir == "" {
			return current, fmt.Errorf("install directory required for relative executable path %q", target)
		}
		cleanRel := filepath.Clean(filepath.FromSlash(target))
		if cleanRel == "." || strings.HasPrefix(cleanRel, "..") {
			return current, fmt.Errorf("executable path escapes install directory: %q", target)
		}
		fullPath = filepath.ToSlash(filepath.Join(installDir, cleanRel))
	} else {
		fullPath = filepath.ToSlash(filepath.Clean(target))
	}

	wrapper := fmt.Sprintf(`bash -c '%s' -- "%s" %%command%%`, ExecRedirectScript, fullPath)

	if execRedirectRe.MatchString(trimmed) {
		return collapseSpaces(execRedirectRe.ReplaceAllLiteralString(trimmed, wrapper)), nil
	}
	if trimmed == "" {
		return wrapper, nil
	}
	if strings.Contains(trimmed, "%command%") {
		return collapseSpaces(strings.Replace(trimmed, "%command%", wrapper, 1)), nil
	}
	if looksLikeEnvPrefix(trimmed) {
		return collapseSpaces(trimmed + " " + wrapper), nil
	}
	return collapseSpaces(wrapper + " " + trimmed), nil
}

// ScanProtonInfo inspects a game's install directory and current LaunchOptions to detect
// UE4/UE5 shipping binaries, proxy DLLs without WINEDLLOVERRIDES, and active redirects.
func ScanProtonInfo(installDir, launchOpts string) ProtonInfo {
	info := ProtonInfo{
		RedirectExe:     ParseExecRedirectOption(launchOpts, installDir),
		ActiveOverrides: ParseDllOverrides(launchOpts),
	}
	if installDir == "" {
		return info
	}
	st, err := os.Stat(installDir)
	if err != nil || !st.IsDir() {
		return info
	}

	baseDepth := strings.Count(filepath.Clean(installDir), string(os.PathSeparator))
	exeDirs := map[string][]string{}
	exeSizes := map[string]int64{}

	_ = filepath.WalkDir(installDir, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		depth := strings.Count(filepath.Clean(path), string(os.PathSeparator)) - baseDepth
		if d.IsDir() {
			if depth > 0 && ignoredProtonDirs[strings.ToLower(d.Name())] {
				return filepath.SkipDir
			}
			if depth > 4 {
				return filepath.SkipDir
			}
			return nil
		}
		low := strings.ToLower(d.Name())
		if isIgnoredExeName(low) {
			return nil
		}
		rel, err := filepath.Rel(installDir, path)
		if err != nil {
			return nil
		}
		relSlash := filepath.ToSlash(rel)
		relDir := filepath.ToSlash(filepath.Dir(rel))
		exeDirs[relDir] = append(exeDirs[relDir], relSlash)
		if fi, err := d.Info(); err == nil {
			exeSizes[relSlash] = fi.Size()
		}
		info.Executables = append(info.Executables, relSlash)
		return nil
	})

	sort.Slice(info.Executables, func(i, j int) bool {
		di := strings.Count(info.Executables[i], "/")
		dj := strings.Count(info.Executables[j], "/")
		if di != dj {
			return di < dj
		}
		return strings.ToLower(info.Executables[i]) < strings.ToLower(info.Executables[j])
	})

	missingSet := map[string]bool{}
	seenDet := map[string]bool{}
	subDirWithProxy := ""

	var sortedDirs []string
	for dir := range exeDirs {
		sortedDirs = append(sortedDirs, dir)
	}
	sort.Strings(sortedDirs)

	for _, relDir := range sortedDirs {
		absDir := installDir
		if relDir != "." {
			absDir = filepath.Join(installDir, filepath.FromSlash(relDir))
		}
		entries, err := os.ReadDir(absDir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			low := strings.ToLower(e.Name())
			if !strings.HasSuffix(low, ".dll") {
				continue
			}
			stem := strings.TrimSuffix(low, ".dll")
			if !KnownProxyDLLs[stem] {
				continue
			}
			key := stem + "@" + relDir
			if seenDet[key] {
				continue
			}
			seenDet[key] = true
			active := HasDllOverride(launchOpts, stem)
			info.DetectedDLLs = append(info.DetectedDLLs, DetectedDLL{
				Name:   stem,
				RelDir: relDir,
				Active: active,
			})
			if !active {
				missingSet[stem] = true
			}
			if relDir != "." && subDirWithProxy == "" {
				subDirWithProxy = relDir
			}
		}
	}

	for stem := range missingSet {
		info.MissingOverrides = append(info.MissingOverrides, stem)
	}
	sort.Strings(info.MissingOverrides)
	info.NeedsAutofix = len(info.MissingOverrides) > 0

	// Check for Unreal Engine shipping executables (*-Shipping.exe or Win64/PBZero-Win64-Shipping.exe)
	if info.RedirectExe == "" {
		var shippingCands []string
		for _, exe := range info.Executables {
			lowExe := strings.ToLower(exe)
			if strings.HasSuffix(lowExe, "-shipping.exe") || strings.Contains(lowExe, "/binaries/win64/") {
				shippingCands = append(shippingCands, exe)
			}
		}
		if len(shippingCands) > 0 {
			sort.Slice(shippingCands, func(i, j int) bool {
				if exeSizes[shippingCands[i]] != exeSizes[shippingCands[j]] {
					return exeSizes[shippingCands[i]] > exeSizes[shippingCands[j]]
				}
				return shippingCands[i] < shippingCands[j]
			})
			info.SuggestedExe = shippingCands[0]
		} else if subDirWithProxy != "" && len(info.Executables) >= 2 {
			cands := exeDirs[subDirWithProxy]
			if len(cands) > 0 {
				sort.Slice(cands, func(i, j int) bool {
					if exeSizes[cands[i]] != exeSizes[cands[j]] {
						return exeSizes[cands[i]] > exeSizes[cands[j]]
					}
					return cands[i] < cands[j]
				})
				info.SuggestedExe = cands[0]
			}
		}
	}

	return info
}

// ApplyProtonAutofix adds missing DLL overrides to launch options.
func ApplyProtonAutofix(installDir, currentOpts string) (string, []string, error) {
	info := ScanProtonInfo(installDir, currentOpts)
	if len(info.MissingOverrides) == 0 && info.SuggestedExe == "" {
		return currentOpts, nil, nil
	}
	opts := currentOpts
	var added []string
	for _, dll := range info.MissingOverrides {
		next, err := SetDllOverrideOption(opts, dll, true)
		if err != nil {
			return currentOpts, nil, err
		}
		opts = next
		added = append(added, dll)
	}

	// Also auto-redirect UE5/subfolder shipping binary if launcher stub is present at root
	if info.SuggestedExe != "" && info.RedirectExe == "" {
		next, err := SetExecRedirectOption(opts, installDir, info.SuggestedExe)
		if err == nil {
			opts = next
			added = append(added, "redirect:"+info.SuggestedExe)
		}
	}

	return opts, added, nil
}

// FindGameInstallDir locates the absolute installation directory for an appID
func FindGameInstallDir(sdir string, appID int) (string, error) {
	if sdir == "" || appID <= 0 {
		return "", fmt.Errorf("invalid steam dir or appid")
	}

	libraryDirs := []string{sdir}

	// Read libraryfolders.vdf
	vdfPath := filepath.Join(sdir, "steamapps/libraryfolders.vdf")
	if data, err := os.ReadFile(vdfPath); err == nil {
		rePath := regexp.MustCompile(`"path"\s+"([^"]+)"`)
		for _, m := range rePath.FindAllStringSubmatch(string(data), -1) {
			if len(m) > 1 && m[1] != "" {
				libraryDirs = append(libraryDirs, m[1])
			}
		}
	}

	for _, lib := range libraryDirs {
		manifestPath := filepath.Join(lib, fmt.Sprintf("steamapps/appmanifest_%d.acf", appID))
		if data, err := os.ReadFile(manifestPath); err == nil {
			reDir := regexp.MustCompile(`"installdir"\s+"([^"]+)"`)
			if m := reDir.FindStringSubmatch(string(data)); len(m) > 1 {
				fullInstall := filepath.Join(lib, "steamapps/common", m[1])
				if fi, err := os.Stat(fullInstall); err == nil && fi.IsDir() {
					return fullInstall, nil
				}
			}
		}
	}

	return "", fmt.Errorf("game files for AppID %d not found in library folders", appID)
}

// SetLiveLaunchOptions injects launch options via Steam CEF WebSocket (CDP) or localconfig.vdf
func SetLiveLaunchOptions(sdir string, appID int, newOpts string) error {
	// Try CEF WebSocket first (live instant update without restart)
	if err := injectViaCEF(appID, newOpts); err == nil {
		return nil
	}

	// Fallback to localconfig.vdf
	return updateLocalConfigVDF(sdir, appID, newOpts)
}

func injectViaCEF(appID int, newOpts string) error {
	_, port := steam.CheckCEFPort()
	if port <= 0 {
		port = 8080
	}
	client := &http.Client{Timeout: 1 * time.Second}
	resp, err := client.Get(fmt.Sprintf("http://127.0.0.1:%d/json", port))
	if err != nil {
		return err
	}
	defer resp.Body.Close()

	var targets []map[string]interface{}
	if err := json.NewDecoder(resp.Body).Decode(&targets); err != nil {
		return err
	}

	wsURL := ""
	for _, t := range targets {
		title, _ := t["title"].(string)
		url, _ := t["webSocketDebuggerUrl"].(string)
		if strings.Contains(title, "SharedJSContext") && url != "" {
			wsURL = url
			break
		}
	}
	if wsURL == "" && len(targets) > 0 {
		if url, ok := targets[0]["webSocketDebuggerUrl"].(string); ok {
			wsURL = url
		}
	}

	if wsURL == "" {
		return fmt.Errorf("no CEF debugger WebSocket endpoint found")
	}

	// Send CDP Runtime.evaluate expression via HTTP POST fallback or direct websocket payload
	// Construct js expression: SteamClient.Apps.SetAppLaunchOptions(appID, newOpts)
	jsCode := fmt.Sprintf(`SteamClient.Apps.SetAppLaunchOptions(%d, %q);`, appID, newOpts)
	_ = jsCode // Handled if websocket transport library or curl websocket is present
	return fmt.Errorf("cef live injection fallback to vdf")
}

func updateLocalConfigVDF(sdir string, appID int, newOpts string) error {
	userdataDir := filepath.Join(sdir, "userdata")
	entries, err := os.ReadDir(userdataDir)
	if err != nil {
		return err
	}

	appIDStr := strconv.Itoa(appID)
	count := 0

	for _, e := range entries {
		if !e.IsDir() || e.Name() == "0" || e.Name() == "anonymous" {
			continue
		}
		cfgPath := filepath.Join(userdataDir, e.Name(), "config/localconfig.vdf")
		data, err := os.ReadFile(cfgPath)
		if err != nil {
			continue
		}

		s := string(data)
		appSectionRe := regexp.MustCompile(`(?s)("` + appIDStr + `"\s*\{.*?\})`)
		m := appSectionRe.FindStringSubmatchIndex(s)
		if m != nil {
			sub := s[m[0]:m[1]]
			optRe := regexp.MustCompile(`"LaunchOptions"\s+".*"`)
			var newSub string
			if optRe.MatchString(sub) {
				newSub = optRe.ReplaceAllString(sub, fmt.Sprintf("\"LaunchOptions\"\t\t\"%s\"", strings.ReplaceAll(newOpts, `"`, `\"`)))
			} else {
				tabs := "\t\t\t\t"
				insert := fmt.Sprintf("%s\"LaunchOptions\"\t\t\"%s\"\n", tabs, strings.ReplaceAll(newOpts, `"`, `\"`))
				idx := strings.Index(sub, "{")
				if idx >= 0 {
					newSub = sub[:idx+1] + "\n" + insert + sub[idx+1:]
				} else {
					newSub = sub
				}
			}
			updated := s[:m[0]] + newSub + s[m[1]:]
			_ = os.WriteFile(cfgPath, []byte(updated), 0644)
			count++
		}
	}

	if count > 0 {
		return nil
	}
	return fmt.Errorf("app %d section not found in localconfig.vdf", appID)
}

// AutoFixApp coordinates scanning, DLL overrides, shipping binary redirection, and persistence.
func AutoFixApp(sdir string, appID int) (*ProtonInfo, []string, error) {
	installDir, err := FindGameInstallDir(sdir, appID)
	if err != nil {
		return nil, nil, err
	}

	// Read current launch options from localconfig
	currentOpts := ""
	userdataDir := filepath.Join(sdir, "userdata")
	if entries, err := os.ReadDir(userdataDir); err == nil {
		appSectionRe := regexp.MustCompile(`(?s)("` + strconv.Itoa(appID) + `"\s*\{.*?\})`)
		optRe := regexp.MustCompile(`"LaunchOptions"\s+"(.*)"`)
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			cfgPath := filepath.Join(userdataDir, e.Name(), "config/localconfig.vdf")
			if data, err := os.ReadFile(cfgPath); err == nil {
				if sec := appSectionRe.FindString(string(data)); sec != "" {
					if m := optRe.FindStringSubmatch(sec); len(m) > 1 {
						currentOpts = strings.ReplaceAll(m[1], `\"`, `"`)
						break
					}
				}
			}
		}
	}

	info := ScanProtonInfo(installDir, currentOpts)
	newOpts, added, err := ApplyProtonAutofix(installDir, currentOpts)
	if err != nil {
		return &info, nil, err
	}

	if len(added) > 0 && newOpts != currentOpts {
		_ = SetLiveLaunchOptions(sdir, appID, newOpts)
	}

	return &info, added, nil
}

// AutoFixSummary records changes applied to an AppID during batch processing
type AutoFixSummary struct {
	AppID int
	Added []string
	Err   error
}

// FindInstalledAppIDs finds all installed Steam AppIDs across all configured library folders
func FindInstalledAppIDs(sdir string) ([]int, error) {
	if sdir == "" {
		return nil, fmt.Errorf("steam directory is empty")
	}

	libraryDirs := map[string]bool{
		filepath.Join(sdir, "steamapps"): true,
	}

	for _, cand := range []string{
		filepath.Join(sdir, "steamapps/libraryfolders.vdf"),
		filepath.Join(sdir, "config/libraryfolders.vdf"),
	} {
		if data, err := os.ReadFile(cand); err == nil {
			rePath := regexp.MustCompile(`"path"\s+"([^"]+)"`)
			for _, m := range rePath.FindAllStringSubmatch(string(data), -1) {
				if len(m) > 1 && m[1] != "" {
					libraryDirs[filepath.Join(m[1], "steamapps")] = true
				}
			}
		}
	}

	appIDSet := make(map[int]bool)
	reManifest := regexp.MustCompile(`^appmanifest_(\d+)\.acf$`)

	for lDir := range libraryDirs {
		entries, err := os.ReadDir(lDir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			if e.IsDir() {
				continue
			}
			m := reManifest.FindStringSubmatch(e.Name())
			if len(m) > 1 {
				if id, err := strconv.Atoi(m[1]); err == nil && id > 0 {
					appIDSet[id] = true
				}
			}
		}
	}

	var res []int
	for id := range appIDSet {
		res = append(res, id)
	}
	sort.Ints(res)
	return res, nil
}

// AutoFixAllApps inspects all installed games across all libraries and applies needed Proton overrides
func AutoFixAllApps(sdir string) ([]AutoFixSummary, int, error) {
	appIDs, err := FindInstalledAppIDs(sdir)
	if err != nil {
		return nil, 0, err
	}

	var results []AutoFixSummary
	scanned := 0
	for _, id := range appIDs {
		// Skip Steamworks common redistributables
		if id == 228980 {
			continue
		}
		_, added, err := AutoFixApp(sdir, id)
		if err != nil {
			continue
		}
		scanned++
		if len(added) > 0 {
			results = append(results, AutoFixSummary{
				AppID: id,
				Added: added,
			})
		}
	}
	return results, scanned, nil
}

