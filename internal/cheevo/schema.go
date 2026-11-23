package cheevo

import (
	"encoding/json"
	"fmt"
	"net/http"
	"path/filepath"
	"strconv"
	"time"
)

// Attribution & Credit:
// Schema mapping logic based on the schema reconstruction algorithms
// created by niwia in SLS-AH (SLSsteam Achievement Helper):
// https://github.com/niwia/SLSah (LGPL-3.0)

var SteamAPIBaseURL = "https://api.steampowered.com"

type SteamAchievement struct {
	Name        string `json:"name"`
	DisplayName string `json:"displayName"`
	Description string `json:"description"`
	Hidden      int    `json:"hidden"`
	Icon        string `json:"icon"`
	IconGray    string `json:"icongray"`
}

type GameStatsSchemaResponse struct {
	Game struct {
		GameName           string `json:"gameName"`
		GameVersion        string `json:"gameVersion"`
		AvailableGameStats struct {
			Achievements []SteamAchievement `json:"achievements"`
		} `json:"availableGameStats"`
	} `json:"game"`
}

// FetchGameSchema retrieves the achievement schema for an AppID from the Steam Web API.
func FetchGameSchema(client *http.Client, apiKey string, appID int, language string) (*GameStatsSchemaResponse, error) {
	if apiKey == "" {
		return nil, fmt.Errorf("steam web API key is required to query achievement schemas")
	}
	if language == "" {
		language = "english"
	}
	if client == nil {
		client = &http.Client{Timeout: 10 * time.Second}
	}

	url := fmt.Sprintf("%s/ISteamUserStats/GetSchemaForGame/v2/?key=%s&appid=%d&l=%s",
		SteamAPIBaseURL, apiKey, appID, language)

	resp, err := client.Get(url)
	if err != nil {
		return nil, fmt.Errorf("failed to connect to Steam API: %w", err)
	}
	defer resp.Body.Close()

	if resp.StatusCode == http.StatusUnauthorized || resp.StatusCode == http.StatusForbidden {
		return nil, fmt.Errorf("unauthorized (HTTP %d): your Steam Web API key is invalid", resp.StatusCode)
	}
	if resp.StatusCode == http.StatusNotFound {
		return nil, fmt.Errorf("app ID %d not found on Steam", appID)
	}
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("steam API returned HTTP %d", resp.StatusCode)
	}

	var data GameStatsSchemaResponse
	if err := json.NewDecoder(resp.Body).Decode(&data); err != nil {
		return nil, fmt.Errorf("failed to parse Steam API response: %w", err)
	}

	if data.Game.GameName == "" && len(data.Game.AvailableGameStats.Achievements) == 0 {
		return nil, fmt.Errorf("app ID %d has no game stats or achievements available", appID)
	}

	return &data, nil
}

// BuildSchemaMap maps the Steam Web API achievement data into the Valve Binary VDF schema structure.
func BuildSchemaMap(appID int, gameName string, version string, achievements []SteamAchievement, language string) map[string]interface{} {
	if language == "" {
		language = "english"
	}
	appIDStr := strconv.Itoa(appID)

	statsMap := make(map[string]interface{})

	for i, ach := range achievements {
		blockID := strconv.Itoa((i / 32) + 1)
		bitID := i % 32
		bitIDStr := strconv.Itoa(bitID)

		var block map[string]interface{}
		if existing, ok := statsMap[blockID].(map[string]interface{}); ok {
			block = existing
		} else {
			block = map[string]interface{}{
				"type": "4",
				"id":   blockID,
				"bits": make(map[string]interface{}),
			}
			statsMap[blockID] = block
		}

		bitsMap := block["bits"].(map[string]interface{})

		iconFile := filepath.Base(ach.Icon)
		if iconFile == "." || iconFile == "/" {
			iconFile = ""
		}
		iconGrayFile := filepath.Base(ach.IconGray)
		if iconGrayFile == "." || iconGrayFile == "/" {
			iconGrayFile = ""
		}

		tokenPrefix := fmt.Sprintf("NEW_ACHIEVEMENT_%s_%d", blockID, bitID)

		bitsMap[bitIDStr] = map[string]interface{}{
			"name": ach.Name,
			"bit":  bitID,
			"display": map[string]interface{}{
				"name": map[string]interface{}{
					language: ach.DisplayName,
					"token":  tokenPrefix + "_NAME",
				},
				"desc": map[string]interface{}{
					language: ach.Description,
					"token":  tokenPrefix + "_DESC",
				},
				"hidden":    strconv.Itoa(ach.Hidden),
				"icon":      iconFile,
				"icon_gray": iconGrayFile,
			},
		}
	}

	return map[string]interface{}{
		appIDStr: map[string]interface{}{
			"gamename": gameName,
			"version":  version,
			"stats":    statsMap,
		},
	}
}
