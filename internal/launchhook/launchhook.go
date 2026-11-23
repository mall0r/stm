package launchhook

import (
	"bufio"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"time"

	"stm/internal/cheevo"
	"stm/internal/config"
	"stm/internal/install"
	"stm/internal/proton"
	"stm/internal/steam"
	"stm/internal/updater"
)

type NotificationEvent struct {
	Version   int    `json:"version"`
	CreatedMS int64  `json:"created_ms"`
	Title     string `json:"title"`
	Body      string `json:"body"`
	TimeoutMS int    `json:"timeout_ms"`
}

var lookPath = exec.LookPath
var execCommand = exec.Command
var pollInterval = 100 * time.Millisecond

// SendNotification dispatches a user notification via both desktop notify-send
// and Lumen's SharedJSContext notification queue for SteamOS GamepadUI & Gaming Mode toasts.
func SendNotification(title, body string, timeoutSeconds int) {
	if timeoutSeconds <= 0 {
		timeoutSeconds = 6
	}

	// 1. Desktop notification via notify-send (if present in PATH and desktop session active)
	if notifySend, err := lookPath("notify-send"); err == nil && notifySend != "" {
		cmd := execCommand(notifySend,
			"-a", "Steam Tool Manager",
			"-i", "steam",
			"-t", strconv.Itoa(timeoutSeconds*1000),
			title, body)

		// Ensure desktop session D-Bus environment variables are passed to notify-send
		env := os.Environ()
		hasDbus := false
		for _, e := range env {
			if strings.HasPrefix(e, "DBUS_SESSION_BUS_ADDRESS=") {
				hasDbus = true
				break
			}
		}
		if !hasDbus {
			uid := os.Getuid()
			busPath := fmt.Sprintf("/run/user/%d/bus", uid)
			if fi, err := os.Stat(busPath); err == nil && (fi.Mode()&os.ModeSocket != 0) {
				env = append(env, fmt.Sprintf("DBUS_SESSION_BUS_ADDRESS=unix:path=%s", busPath))
			}
		}
		cmd.Env = env
		_ = cmd.Run()
	}

	// 2. Lumen notification queue for SteamOS GamepadUI / Gaming Mode toasts
	home := os.Getenv("HOME")
	if home != "" {
		lumenNotifDir := filepath.Join(home, ".local/share/Lumen/notifications")
		if err := os.MkdirAll(lumenNotifDir, 0755); err == nil {
			evt := NotificationEvent{
				Version:   1,
				CreatedMS: time.Now().UnixMilli(),
				Title:     title,
				Body:      body,
				TimeoutMS: timeoutSeconds * 1000,
			}
			data, err := json.Marshal(evt)
			if err == nil {
				nowNanos := time.Now().UnixNano()
				tmpPath := filepath.Join(lumenNotifDir, fmt.Sprintf(".tmp_%d.json", nowNanos))
				finalPath := filepath.Join(lumenNotifDir, fmt.Sprintf("%d.json", nowNanos))
				if err := os.WriteFile(tmpPath, data, 0644); err == nil {
					_ = os.Rename(tmpPath, finalPath)
				}
			}
		}
	}
}

// CheckAndNotifyVersion checks if stm is up-to-date and sends a toast/desktop notification.
func CheckAndNotifyVersion(currentVersion string, customManifest ...*config.Manifest) {
	// Debounce check to avoid duplicate notifications if Steam re-execs in a loop
	debounceFile := filepath.Join(config.GetSTMDir(), ".last_launch_notify")
	if fi, err := os.Stat(debounceFile); err == nil {
		if time.Since(fi.ModTime()) < 20*time.Second {
			return
		}
	}
	_ = os.MkdirAll(filepath.Dir(debounceFile), 0755)
	_ = os.WriteFile(debounceFile, []byte(time.Now().Format(time.RFC3339)), 0644)

	var manifest *config.Manifest
	if len(customManifest) > 0 && customManifest[0] != nil {
		manifest = customManifest[0]
	} else {
		ch := config.GetActiveChannel()
		manifest = config.FetchLatestManifest(ch)
	}

	hasUpdate, latestTag := updater.CheckForUpdate(currentVersion, manifest)

	if hasUpdate && latestTag != "" {
		SendNotification("Steam Tool Manager",
			fmt.Sprintf("Update available! v%s is out.\nRun 'stm update' in terminal to apply.", latestTag),
			8)
	} else {
		SendNotification("Steam Tool Manager",
			fmt.Sprintf("v%s (Active)\nYou are on the latest and greatest stm!", currentVersion),
			5)
	}

	// Remind about API key if not yet set
	apiKey := config.GetSteamAPIKey()
	if apiKey == "" {
		time.Sleep(1 * time.Second)
		SendNotification("Steam Tool Manager",
			"Automatic achievements active!\nRun 'stm cheevo set-key <KEY>' to enable schema sync.",
			6)
	}
}

// SyncCheevoInstalled generates achievement schemas in the background for all installed games.
func SyncCheevoInstalled(sdir string, apiKey string) {
	if sdir == "" || apiKey == "" {
		return
	}
	_, _ = cheevo.GenerateForAllInstalled(nil, sdir, apiKey, "english", false)
}

// WatchGameLaunches monitors Steam's content_log.txt for game launch events,
// applying Proton fixes (proxy DLLs / executable redirection) and cheevo generation.
func WatchGameLaunches(sdir string, apiKey string, stopCh <-chan struct{}) {
	if sdir == "" {
		return
	}

	logPath := filepath.Join(sdir, "logs/content_log.txt")
	reAppLaunch := regexp.MustCompile(`AppID\s+(\d+)\s+state changed\s*:.*Running`)

	// Wait up to 30 seconds for content_log.txt to exist if Steam just started
	for i := 0; i < 30; i++ {
		select {
		case <-stopCh:
			return
		default:
		}
		if _, err := os.Stat(logPath); err == nil {
			break
		}
		time.Sleep(1 * time.Second)
	}

	file, err := os.Open(logPath)
	if err != nil {
		return
	}
	defer file.Close()

	// Start reading from the end of current log so we only catch new launches
	_, _ = file.Seek(0, io.SeekEnd)
	reader := bufio.NewReader(file)

	processedRecently := make(map[int]time.Time)

	for {
		select {
		case <-stopCh:
			return
		default:
		}

		line, err := reader.ReadString('\n')
		if err == nil {
			if m := reAppLaunch.FindStringSubmatch(line); len(m) > 1 {
				// Re-verify PlayNotOwnedGames: yes dynamically on game launch
				_ = install.ConfigureAllSLSsteamConfigs()

				if appID, err := strconv.Atoi(m[1]); err == nil && appID > 0 {
					// Debounce same app launching events within 10 seconds
					last, seen := processedRecently[appID]
					if !seen || time.Since(last) > 10*time.Second {
						processedRecently[appID] = time.Now()

						// 1. Auto-apply Proton fixes (proxy DLLs + UE5 executable redirection)
						if _, added, err := proton.AutoFixApp(sdir, appID); err == nil && len(added) > 0 {
							SendNotification("Steam Tool Manager",
								fmt.Sprintf("Proton auto-fix applied for App %d: %s", appID, strings.Join(added, ", ")),
								5)
						}

						// 2. Synchronize achievements if Steam Web API key is available
						if apiKey != "" {
							res, err := cheevo.GenerateForApp(nil, sdir, apiKey, appID, "english", false)
							if err == nil && res != nil && res.SchemaWritten && res.AchievementCount > 0 {
								SendNotification("Steam Tool Manager",
									fmt.Sprintf("Achievements synced for %s (%d achievements)", res.GameName, res.AchievementCount),
									5)
							}
						}
					}
				}
			}
		} else if err == io.EOF {
			// Sleep briefly before polling for new log lines
			time.Sleep(pollInterval)

			// Clean up old debounce entries
			now := time.Now()
			for id, t := range processedRecently {
				if now.Sub(t) > 1*time.Minute {
					delete(processedRecently, id)
				}
			}

			// Verify Steam is still running; exit if Steam terminated
			if !steam.IsSteamRunning() {
				return
			}
		} else {
			time.Sleep(pollInterval)
		}
	}
}

// AcquireLock ensures only one launch-hook instance runs per session.
func AcquireLock() (func(), bool) {
	lockDir := config.GetSTMDir()
	_ = os.MkdirAll(lockDir, 0755)
	pidFile := filepath.Join(lockDir, "launchhook.pid")

	if data, err := os.ReadFile(pidFile); err == nil {
		if pid, err := strconv.Atoi(strings.TrimSpace(string(data))); err == nil && pid > 0 {
			if process, err := os.FindProcess(pid); err == nil {
				if err := process.Signal(syscall.Signal(0)); err == nil {
					// Process is still alive!
					return nil, false
				}
			}
		}
	}

	_ = os.WriteFile(pidFile, []byte(strconv.Itoa(os.Getpid())), 0644)
	unlock := func() {
		_ = os.Remove(pidFile)
	}
	return unlock, true
}

// RunLaunchHook executes the notification and background game launch monitoring.
func RunLaunchHook(currentVersion string) {
	unlock, acquired := AcquireLock()
	if !acquired {
		return
	}
	defer unlock()

	// 0. Ensure SLSsteam config has PlayNotOwnedGames: yes across all profiles
	_ = install.ConfigureAllSLSsteamConfigs()
	if home := os.Getenv("HOME"); home != "" {
		install.PatchLumenSLSConfig(filepath.Join(home, ".local/share/Lumen"))
	}

	// 1. Notify user of version status
	CheckAndNotifyVersion(currentVersion)

	// 2. Discover Steam directory
	sdir, err := steam.FindSteamDir()
	if err != nil || sdir == "" {
		return
	}

	apiKey := config.GetSteamAPIKey()
	if apiKey != "" {
		// 3. Batch sync installed games in background
		go SyncCheevoInstalled(sdir, apiKey)
	}

	// 4. Watch for game launches while Steam is active (persistent monitoring loop)
	WatchGameLaunches(sdir, apiKey, nil)
}
