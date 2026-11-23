package launchhook

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"stm/internal/cheevo"
	"stm/internal/config"
	"stm/internal/steam"
)

func TestSendNotificationLumenQueue(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	// Mock notify-send to avoid system popups during tests
	origLookPath := lookPath
	lookPath = func(file string) (string, error) {
		return "", fmt.Errorf("mock missing")
	}
	defer func() { lookPath = origLookPath }()

	SendNotification("Test Title", "Test Body Message", 5)

	lumenDir := filepath.Join(tempHome, ".local/share/Lumen/notifications")
	entries, err := os.ReadDir(lumenDir)
	if err != nil {
		t.Fatalf("failed to read notifications dir: %v", err)
	}

	found := false
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), ".json") && !strings.HasPrefix(e.Name(), ".tmp") {
			data, err := os.ReadFile(filepath.Join(lumenDir, e.Name()))
			if err != nil {
				t.Fatalf("failed to read notification json: %v", err)
			}
			var evt NotificationEvent
			if err := json.Unmarshal(data, &evt); err == nil {
				if evt.Title == "Test Title" && evt.Body == "Test Body Message" {
					found = true
					break
				}
			}
		}
	}

	if !found {
		t.Errorf("expected notification event in Lumen queue, found none")
	}
}

func TestCheckAndNotifyVersion(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	origLookPath := lookPath
	lookPath = func(file string) (string, error) {
		return "", fmt.Errorf("mock missing")
	}
	defer func() { lookPath = origLookPath }()

	// Test 1: Update available
	mUpdate := &config.Manifest{
		LatestSTMVersion: "v2.0.0",
	}
	CheckAndNotifyVersion("1.4.1", mUpdate)

	lumenDir := filepath.Join(tempHome, ".local/share/Lumen/notifications")
	entries, _ := os.ReadDir(lumenDir)
	foundUpdate := false
	for _, e := range entries {
		data, _ := os.ReadFile(filepath.Join(lumenDir, e.Name()))
		if strings.Contains(string(data), "Update available!") {
			foundUpdate = true
			break
		}
	}
	if !foundUpdate {
		t.Errorf("expected 'Update available' notification, got none")
	}

	// Remove debounce file to test up-to-date notification
	debounceFile := filepath.Join(config.GetSTMDir(), ".last_launch_notify")
	_ = os.Remove(debounceFile)
	_ = os.RemoveAll(lumenDir)

	// Test 2: Already up to date
	mCurrent := &config.Manifest{
		LatestSTMVersion: "v1.4.4",
	}
	CheckAndNotifyVersion("1.4.4", mCurrent)

	entries2, _ := os.ReadDir(lumenDir)
	foundLatest := false
	for _, e := range entries2 {
		data, _ := os.ReadFile(filepath.Join(lumenDir, e.Name()))
		if strings.Contains(string(data), "latest and greatest") {
			foundLatest = true
			break
		}
	}
	if !foundLatest {
		t.Errorf("expected 'latest and greatest' notification, got none")
	}
}

func TestAcquireLock(t *testing.T) {
	tempHome := t.TempDir()
	t.Setenv("HOME", tempHome)

	unlock1, acquired1 := AcquireLock()
	if !acquired1 {
		t.Fatalf("expected to acquire lock on first call")
	}

	// Second attempt while lock is held by current process
	_, acquired2 := AcquireLock()
	if acquired2 {
		t.Errorf("expected second lock attempt to fail while process is alive")
	}

	// Release lock
	unlock1()

	// Third attempt should succeed after unlock
	unlock3, acquired3 := AcquireLock()
	if !acquired3 {
		t.Fatalf("expected to re-acquire lock after unlock")
	}
	unlock3()
}

func TestWatchGameLaunches(t *testing.T) {
	tempSteam := t.TempDir()
	logsDir := filepath.Join(tempSteam, "logs")
	_ = os.MkdirAll(logsDir, 0755)
	logFile := filepath.Join(logsDir, "content_log.txt")

	// Write initial line
	_ = os.WriteFile(logFile, []byte("[2026-11-23 18:00:00] AppID 100 state changed : None\n"), 0644)

	// Mock steam running
	origIsSteamRunning := steam.IsSteamRunning
	steamRunning := true
	steam.IsSteamRunning = func() bool {
		return steamRunning
	}
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	// Mock Steam Web API for cheevo
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		fmt.Fprintln(w, `{
			"game": {
				"gameName": "Mock Game",
				"gameVersion": "1.0",
				"availableGameStats": {
					"achievements": [
						{"name": "ACH_1", "displayName": "First Achievement", "hidden": 0, "icon": "icon.jpg", "icongray": "icongray.jpg"}
					]
				}
			}
		}`)
	}))
	defer server.Close()

	origURL := cheevo.SteamAPIBaseURL
	cheevo.SteamAPIBaseURL = server.URL
	defer func() { cheevo.SteamAPIBaseURL = origURL }()

	schemaPath := filepath.Join(tempSteam, "appcache/stats/UserGameStatsSchema_730.bin")
	stopCh := make(chan struct{})

	go func() {
		// Wait 50ms then append launch line to content_log.txt
		time.Sleep(50 * time.Millisecond)
		f, err := os.OpenFile(logFile, os.O_APPEND|os.O_WRONLY, 0644)
		if err == nil {
			_, _ = f.WriteString("[2026-11-23 18:01:00] AppID 730 state changed : App Running ,\n")
			_ = f.Close()
		}

		// Wait until schema file is generated
		for i := 0; i < 20; i++ {
			if fi, err := os.Stat(schemaPath); err == nil && fi.Size() > 0 {
				break
			}
			time.Sleep(50 * time.Millisecond)
		}
		close(stopCh)
	}()

	WatchGameLaunches(tempSteam, "mock_api_key", stopCh)

	// Verify schema file was generated for AppID 730
	if fi, err := os.Stat(schemaPath); err != nil || fi.Size() == 0 {
		t.Errorf("expected UserGameStatsSchema_730.bin to be generated upon game launch")
	}
}

func TestWatchGameLaunchesProtonAutofixWithoutKey(t *testing.T) {
	tempSteam := t.TempDir()
	logsDir := filepath.Join(tempSteam, "logs")
	_ = os.MkdirAll(logsDir, 0755)
	logFile := filepath.Join(logsDir, "content_log.txt")
	_ = os.WriteFile(logFile, []byte("[2026-11-23 18:00:00] AppID 100 state changed : None\n"), 0644)

	// Mock steam running
	origIsSteamRunning := steam.IsSteamRunning
	steam.IsSteamRunning = func() bool {
		return true
	}
	defer func() { steam.IsSteamRunning = origIsSteamRunning }()

	// Create mock game install directory with proxy DLL
	gameDir := filepath.Join(tempSteam, "steamapps/common/TestGame")
	_ = os.MkdirAll(gameDir, 0755)
	_ = os.WriteFile(filepath.Join(gameDir, "TestGame.exe"), []byte("exe"), 0755)
	_ = os.WriteFile(filepath.Join(gameDir, "version.dll"), []byte("proxy"), 0644)

	// Write appmanifest_888.acf
	manifestPath := filepath.Join(tempSteam, "steamapps/appmanifest_888.acf")
	_ = os.WriteFile(manifestPath, []byte(`"AppState" { "appid" "888" "installdir" "TestGame" }`), 0644)

	// Write userdata localconfig.vdf
	userCfgDir := filepath.Join(tempSteam, "userdata/12345/config")
	_ = os.MkdirAll(userCfgDir, 0755)
	userCfg := filepath.Join(userCfgDir, "localconfig.vdf")
	_ = os.WriteFile(userCfg, []byte(`"UserLocalConfigStore" { "Software" { "Valve" { "Steam" { "apps" { "888" { "LaunchOptions" "" } } } } } }`), 0644)

	stopCh := make(chan struct{})

	go func() {
		time.Sleep(50 * time.Millisecond)
		f, err := os.OpenFile(logFile, os.O_APPEND|os.O_WRONLY, 0644)
		if err == nil {
			_, _ = f.WriteString("[2026-11-23 18:01:00] AppID 888 state changed : App Running ,\n")
			_ = f.Close()
		}

		// Wait for localconfig to be updated with WINEDLLOVERRIDES
		for i := 0; i < 20; i++ {
			if data, err := os.ReadFile(userCfg); err == nil && strings.Contains(string(data), "WINEDLLOVERRIDES") {
				break
			}
			time.Sleep(50 * time.Millisecond)
		}
		close(stopCh)
	}()

	// apiKey is EMPTY string: tests that watching and proton autofix run without API key!
	WatchGameLaunches(tempSteam, "", stopCh)

	data, err := os.ReadFile(userCfg)
	if err != nil || !strings.Contains(string(data), "WINEDLLOVERRIDES") {
		t.Errorf("expected localconfig.vdf to have WINEDLLOVERRIDES after game launch, got: %s", string(data))
	}
}
