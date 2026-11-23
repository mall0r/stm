package config

import (
	_ "embed"
	"encoding/json"
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"time"
)

//go:embed manifest.json
var DefaultManifestBytes []byte

//go:embed manifest-edge.json
var DefaultEdgeManifestBytes []byte

// DefaultRepoDir can be injected at build time via:
//
//	-ldflags "-X stm/internal/config.DefaultRepoDir=/path/to/stm"
//
// so that stm always locates the unified local components/ directory even
// when executed from ~/.local/bin/stm outside the repository.
var DefaultRepoDir = ""

// Remote manifest fetching is disabled by default in the unified monorepo build.
// Set STM_MANIFEST_URL explicitly to fetch a remote manifest.
var DefaultRemoteManifestURL = ""
var DefaultRemoteEdgeManifestURL = ""

func hasLocalComponents(dir string) bool {
	if dir == "" {
		return false
	}
	fi, err := os.Stat(filepath.Join(dir, "components"))
	return err == nil && fi.IsDir()
}

func walkUpForComponents(start string) string {
	if start == "" {
		return ""
	}
	dir, err := filepath.Abs(start)
	if err != nil {
		return ""
	}
	for {
		if hasLocalComponents(dir) {
			return dir
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			return ""
		}
		dir = parent
	}
}

// FindLocalRepoDir locates the unified stm repository root containing components/.
// Search order:
//  1. STM_REPO_DIR environment variable
//  2. Current working directory (and parents)
//  3. Running executable directory (and parents)
//  4. Build-time DefaultRepoDir (-ldflags)
//  5. Compile-time source tree path (runtime.Caller fallback for local builds)
func FindLocalRepoDir() string {
	if envDir := strings.TrimSpace(os.Getenv("STM_REPO_DIR")); envDir != "" {
		if hasLocalComponents(envDir) {
			if abs, err := filepath.Abs(envDir); err == nil {
				return abs
			}
			return envDir
		}
	}

	if wd, err := os.Getwd(); err == nil {
		if found := walkUpForComponents(wd); found != "" {
			return found
		}
	}

	if exe, err := os.Executable(); err == nil {
		if resolved, err := filepath.EvalSymlinks(exe); err == nil {
			exe = resolved
		}
		if found := walkUpForComponents(filepath.Dir(exe)); found != "" {
			return found
		}
	}

	if DefaultRepoDir != "" && hasLocalComponents(DefaultRepoDir) {
		return DefaultRepoDir
	}

	if _, file, _, ok := runtime.Caller(0); ok {
		candidate := filepath.Clean(filepath.Join(filepath.Dir(file), "..", ".."))
		if hasLocalComponents(candidate) {
			return candidate
		}
	}

	return ""
}

func GetActiveChannel() string {
	if c := os.Getenv("STM_CHANNEL"); c != "" {
		return strings.ToLower(c)
	}
	state, err := LoadState()
	if err == nil && state.Channel != "" {
		return strings.ToLower(state.Channel)
	}
	return "stable"
}

func SetActiveChannel(ch string) error {
	ch = strings.ToLower(strings.TrimSpace(ch))
	if ch != "edge" && ch != "bleeding" && ch != "stable" {
		return fmt.Errorf("invalid channel '%s': choose 'stable' or 'edge'", ch)
	}
	if ch == "bleeding" {
		ch = "edge"
	}
	state, err := LoadState()
	if err != nil {
		state = &State{}
	}
	state.Channel = ch
	return SaveState(state)
}

func GetRemoteManifestURL(channel ...string) string {
	if u := os.Getenv("STM_MANIFEST_URL"); u != "" {
		return u
	}
	ch := ""
	if len(channel) > 0 && channel[0] != "" {
		ch = channel[0]
	} else {
		ch = GetActiveChannel()
	}
	if ch == "edge" || ch == "bleeding" {
		return DefaultRemoteEdgeManifestURL
	}
	return DefaultRemoteManifestURL
}

type Component struct {
	Version     string `json:"version"`
	Arch        string `json:"arch"`
	Upstream    string `json:"upstream,omitempty"`
	LocalPath   string `json:"local_path,omitempty"`
	PrimaryURL  string `json:"primary_url,omitempty"`
	FallbackURL string `json:"fallback_url,omitempty"`
	SoURL       string `json:"so_url,omitempty"`
	CliURL      string `json:"cli_url,omitempty"`
	SHA256      string `json:"sha256,omitempty"`
}

type Manifest struct {
	SchemaVersion    string               `json:"schema_version"`
	Name             string               `json:"name"`
	Channel          string               `json:"channel,omitempty"`
	UpdatedAt        string               `json:"updated_at"`
	LatestSTMVersion string               `json:"latest_stm_version,omitempty"`
	Components       map[string]Component `json:"components"`
}

type State struct {
	ActiveArch  string `json:"active_arch"`
	InstalledAt string `json:"installed_at"`
	LastBackup  string `json:"last_backup"`
	Channel     string `json:"channel,omitempty"`
	SteamAPIKey string `json:"steam_api_key,omitempty"`
}

// GetSteamAPIKey resolves the Steam Web API key from environment, state.json,
// or existing SLS-AH .config/SLSsteam/.env configuration.
func GetSteamAPIKey() string {
	if k := os.Getenv("STEAM_API_KEY"); k != "" {
		return strings.TrimSpace(k)
	}
	state, err := LoadState()
	if err == nil && state.SteamAPIKey != "" {
		return strings.TrimSpace(state.SteamAPIKey)
	}
	home := os.Getenv("HOME")
	if data, err := os.ReadFile(filepath.Join(home, ".config/SLSsteam/.env")); err == nil {
		for _, line := range strings.Split(string(data), "\n") {
			line = strings.TrimSpace(line)
			if strings.HasPrefix(line, "STEAM_API_KEY=") {
				return strings.Trim(strings.TrimPrefix(line, "STEAM_API_KEY="), "\"' ")
			}
		}
	}
	return ""
}

// SetSteamAPIKey persists the Steam Web API key to state.json.
func SetSteamAPIKey(apiKey string) error {
	apiKey = strings.TrimSpace(apiKey)
	state, err := LoadState()
	if err != nil {
		state = &State{}
	}
	state.SteamAPIKey = apiKey
	return SaveState(state)
}

func LoadManifest(channel ...string) (*Manifest, error) {
	ch := ""
	if len(channel) > 0 && channel[0] != "" {
		ch = channel[0]
	} else {
		ch = GetActiveChannel()
	}

	home := os.Getenv("HOME")
	overridePath := filepath.Join(home, ".config/stm/manifest.json")
	if ch == "edge" || ch == "bleeding" {
		edgePath := filepath.Join(home, ".config/stm/manifest-edge.json")
		if _, err := os.Stat(edgePath); err == nil {
			overridePath = edgePath
		}
	}
	if data, err := os.ReadFile(overridePath); err == nil {
		var m Manifest
		if err := json.Unmarshal(data, &m); err == nil {
			return &m, nil
		}
	}

	// Prefer the unified local repository manifest when available so edits
	// to manifest.json in the workspace take effect without rebuilding stm.
	if repoDir := FindLocalRepoDir(); repoDir != "" {
		manifestName := "manifest.json"
		if ch == "edge" || ch == "bleeding" {
			manifestName = "manifest-edge.json"
		}
		for _, cand := range []string{
			filepath.Join(repoDir, "internal", "config", manifestName),
			filepath.Join(repoDir, manifestName),
		} {
			if data, err := os.ReadFile(cand); err == nil {
				var m Manifest
				if err := json.Unmarshal(data, &m); err == nil && len(m.Components) > 0 {
					return &m, nil
				}
			}
		}
	}

	bytesToLoad := DefaultManifestBytes
	if ch == "edge" || ch == "bleeding" {
		bytesToLoad = DefaultEdgeManifestBytes
	}

	var m Manifest
	err := json.Unmarshal(bytesToLoad, &m)
	if err != nil {
		return nil, err
	}
	return &m, nil
}

// FetchLatestManifest loads the local/embedded manifest by default.
// Only fetches over HTTP if STM_MANIFEST_URL (or DefaultRemoteManifestURL) is explicitly configured.
func FetchLatestManifest(channel ...string) *Manifest {
	ch := ""
	if len(channel) > 0 && channel[0] != "" {
		ch = channel[0]
	} else {
		ch = GetActiveChannel()
	}

	embedded, _ := LoadManifest(ch)
	url := GetRemoteManifestURL(ch)
	if url == "" {
		return embedded
	}

	client := &http.Client{Timeout: 3 * time.Second}
	resp, err := client.Get(url)
	if err != nil || resp.StatusCode != http.StatusOK {
		return embedded
	}
	defer resp.Body.Close()

	var remoteM Manifest
	if err := json.NewDecoder(resp.Body).Decode(&remoteM); err == nil && len(remoteM.Components) > 0 {
		return &remoteM
	}

	return embedded
}

func GetSTMDir() string {
	home := os.Getenv("HOME")
	return filepath.Join(home, ".local/share/stm")
}

func GetSnapshotDir() string {
	return filepath.Join(GetSTMDir(), "snapshots")
}

func GetStateFilePath() string {
	return filepath.Join(GetSTMDir(), "state.json")
}

func LoadState() (*State, error) {
	path := GetStateFilePath()
	data, err := os.ReadFile(path)
	if err != nil {
		return &State{ActiveArch: "unmanaged"}, nil
	}
	var s State
	if err := json.Unmarshal(data, &s); err != nil {
		return &State{ActiveArch: "unmanaged"}, nil
	}
	return &s, nil
}

func SaveState(s *State) error {
	dir := GetSTMDir()
	_ = os.MkdirAll(dir, 0755)
	data, err := json.MarshalIndent(s, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(GetStateFilePath(), data, 0644)
}
