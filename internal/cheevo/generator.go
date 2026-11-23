package cheevo

import (
	"fmt"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
)

// Attribution & Credit:
// Generation workflows and directory handling based on the implementation in
// SLS-AH (SLSsteam Achievement Helper) by niwia: https://github.com/niwia/SLSah (LGPL-3.0)

type GenerationResult struct {
	AppID             int    `json:"app_id"`
	GameName          string `json:"game_name"`
	AchievementCount  int    `json:"achievement_count"`
	SchemaWritten     bool   `json:"schema_written"`
	StatsWrittenCount int    `json:"stats_written_count"`
	Skipped           bool   `json:"skipped"`
}

// FindInstalledAppIDs finds all installed Steam AppIDs by parsing libraryfolders.vdf
// and discovering appmanifest_*.acf files across all configured libraries.
func FindInstalledAppIDs(steamDir string) ([]int, error) {
	if steamDir == "" {
		return nil, fmt.Errorf("steam directory is empty")
	}

	libraryDirs := map[string]bool{
		filepath.Join(steamDir, "steamapps"): true,
	}

	// Read libraryfolders.vdf
	for _, cand := range []string{
		filepath.Join(steamDir, "steamapps/libraryfolders.vdf"),
		filepath.Join(steamDir, "config/libraryfolders.vdf"),
	} {
		data, err := os.ReadFile(cand)
		if err == nil {
			// Extract "path" "\S+"
			rePath := regexp.MustCompile(`"path"\s+"([^"]+)"`)
			for _, match := range rePath.FindAllStringSubmatch(string(data), -1) {
				if len(match) > 1 && match[1] != "" {
					libraryDirs[filepath.Join(match[1], "steamapps")] = true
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
					if isSteamRuntimeOrTool(filepath.Join(lDir, e.Name()), id) {
						continue
					}
					appIDSet[id] = true
				}
			}
		}
	}

	var result []int
	for id := range appIDSet {
		result = append(result, id)
	}
	sort.Ints(result)
	return result, nil
}

// isSteamRuntimeOrTool filters out non-game Steam compatibility tools and runtimes
// (Proton, Steam Linux Runtime, Steamworks Common Redistributables, Dedicated Servers)
// so 'stm doctor' and 'stm cheevo' only evaluate real games.
func isSteamRuntimeOrTool(manifestPath string, appID int) bool {
	if appID == 228980 { // Steamworks Common Redistributables
		return true
	}
	data, err := os.ReadFile(manifestPath)
	if err != nil || len(data) == 0 {
		return false
	}
	reName := regexp.MustCompile(`(?i)"name"\s+"([^"]+)"`)
	m := reName.FindSubmatch(data)
	if len(m) < 2 {
		return false
	}
	name := strings.ToLower(strings.TrimSpace(string(m[1])))
	for _, prefix := range []string{
		"proton ",
		"proton-",
		"steam linux runtime",
		"steamworks common redistributables",
	} {
		if strings.HasPrefix(name, prefix) {
			return true
		}
	}
	if strings.HasSuffix(name, "dedicated server") {
		return true
	}
	return false
}

// FindSteamAccountIDs locates active Steam 32-bit AccountIDs from userdata/ and loginusers.vdf.
func FindSteamAccountIDs(steamDir string) ([]uint32, error) {
	accountSet := make(map[uint32]bool)

	// 1. Check userdata/
	userdataDir := filepath.Join(steamDir, "userdata")
	if entries, err := os.ReadDir(userdataDir); err == nil {
		for _, e := range entries {
			if e.IsDir() {
				if id, err := strconv.ParseUint(e.Name(), 10, 32); err == nil && id > 0 {
					accountSet[uint32(id)] = true
				}
			}
		}
	}

	// 2. Check config/loginusers.vdf
	loginusersPath := filepath.Join(steamDir, "config/loginusers.vdf")
	if data, err := os.ReadFile(loginusersPath); err == nil {
		reSteamID64 := regexp.MustCompile(`"(\d{17})"`)
		for _, match := range reSteamID64.FindAllStringSubmatch(string(data), -1) {
			if len(match) > 1 {
				if id64, err := strconv.ParseUint(match[1], 10, 64); err == nil {
					accID := uint32(id64 & 0xFFFFFFFF)
					if accID > 0 {
						accountSet[accID] = true
					}
				}
			}
		}
	}

	var result []uint32
	for accID := range accountSet {
		result = append(result, accID)
	}
	sort.Slice(result, func(i, j int) bool { return result[i] < result[j] })

	// Fallback to 0 if no local account directory exists yet
	if len(result) == 0 {
		result = append(result, 0)
	}

	return result, nil
}

// GenerateForApp fetches the schema from Steam Web API and creates UserGameStatsSchema_<appID>.bin
// and initial UserGameStats_<accountID>_<appID>.bin in Steam's appcache/stats/ directory.
func GenerateForApp(client *http.Client, steamDir string, apiKey string, appID int, language string, force bool) (*GenerationResult, error) {
	if steamDir == "" {
		return nil, fmt.Errorf("steam directory is required")
	}
	if apiKey == "" {
		return nil, fmt.Errorf("steam Web API key is required (get one free at https://steamcommunity.com/dev/apikey)")
	}

	statsDir := filepath.Join(steamDir, "appcache/stats")
	if err := os.MkdirAll(statsDir, 0755); err != nil {
		return nil, fmt.Errorf("failed to create stats directory: %w", err)
	}

	schemaPath := filepath.Join(statsDir, fmt.Sprintf("UserGameStatsSchema_%d.bin", appID))
	accountIDs, _ := FindSteamAccountIDs(steamDir)

	if !force {
		if fi, err := os.Stat(schemaPath); err == nil && fi.Size() > 0 {
			// Check if all user stat stubs exist
			allExist := true
			for _, accID := range accountIDs {
				userPath := filepath.Join(statsDir, fmt.Sprintf("UserGameStats_%d_%d.bin", accID, appID))
				if _, err := os.Stat(userPath); err != nil {
					allExist = false
					break
				}
			}
			if allExist {
				return &GenerationResult{
					AppID:   appID,
					Skipped: true,
				}, nil
			}
		}
	}

	resp, err := FetchGameSchema(client, apiKey, appID, language)
	if err != nil {
		return nil, err
	}

	achievements := resp.Game.AvailableGameStats.Achievements
	schemaMap := BuildSchemaMap(appID, resp.Game.GameName, resp.Game.GameVersion, achievements, language)
	encoded, err := EncodeBinaryVDF(schemaMap)
	if err != nil {
		return nil, fmt.Errorf("failed to encode schema to binary VDF: %w", err)
	}

	if err := os.WriteFile(schemaPath, encoded, 0644); err != nil {
		return nil, fmt.Errorf("failed to write schema file %s: %w", schemaPath, err)
	}

	statsWritten := 0
	for _, accID := range accountIDs {
		userPath := filepath.Join(statsDir, fmt.Sprintf("UserGameStats_%d_%d.bin", accID, appID))
		if _, err := os.Stat(userPath); os.IsNotExist(err) || force {
			if err := os.WriteFile(userPath, InitialUserStatsStub, 0644); err == nil {
				statsWritten++
			}
		}
	}

	return &GenerationResult{
		AppID:             appID,
		GameName:          resp.Game.GameName,
		AchievementCount:  len(achievements),
		SchemaWritten:     true,
		StatsWrittenCount: statsWritten,
		Skipped:           false,
	}, nil
}

// GenerateForAllInstalled scans all installed Steam games and generates schemas for any missing ones.
func GenerateForAllInstalled(client *http.Client, steamDir string, apiKey string, language string, force bool) ([]GenerationResult, error) {
	appIDs, err := FindInstalledAppIDs(steamDir)
	if err != nil {
		return nil, err
	}
	if len(appIDs) == 0 {
		return nil, fmt.Errorf("no installed Steam games found in library folders")
	}

	var results []GenerationResult
	for _, appID := range appIDs {
		res, err := GenerateForApp(client, steamDir, apiKey, appID, language, force)
		if err != nil {
			// If a specific game has no achievements on Steam, record it as 0 achievements and continue
			if strings.Contains(err.Error(), "no game stats or achievements available") {
				continue
			}
			// Skip tools/soundtracks/apps that aren't games or return 404
			if strings.Contains(err.Error(), "not found on Steam") {
				continue
			}
			return results, fmt.Errorf("failed on AppID %d: %w", appID, err)
		}
		if res != nil {
			results = append(results, *res)
		}
	}

	return results, nil
}
