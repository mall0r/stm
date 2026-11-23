package cheevo

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
)

func TestBuildSchemaMapGrouping(t *testing.T) {
	// Generate 70 dummy achievements (should create 3 blocks: 32, 32, 6)
	var achs []SteamAchievement
	for i := 0; i < 70; i++ {
		achs = append(achs, SteamAchievement{
			Name:        fmt.Sprintf("ACH_%d", i),
			DisplayName: fmt.Sprintf("Achievement %d", i),
			Description: fmt.Sprintf("Description %d", i),
			Hidden:      0,
			Icon:        fmt.Sprintf("https://cdn.steam.com/icons/ach_%d.jpg", i),
			IconGray:    fmt.Sprintf("https://cdn.steam.com/icons/ach_gray_%d.jpg", i),
		})
	}

	schemaMap := BuildSchemaMap(440, "TF2", "1", achs, "english")
	root, ok := schemaMap["440"].(map[string]interface{})
	if !ok {
		t.Fatalf("expected root map for 440")
	}

	stats, ok := root["stats"].(map[string]interface{})
	if !ok {
		t.Fatalf("expected stats map")
	}

	// Blocks 1, 2, and 3 should exist
	if len(stats) != 3 {
		t.Fatalf("expected 3 blocks, got %d", len(stats))
	}

	block1 := stats["1"].(map[string]interface{})["bits"].(map[string]interface{})
	if len(block1) != 32 {
		t.Errorf("block 1 expected 32 bits, got %d", len(block1))
	}

	block3 := stats["3"].(map[string]interface{})["bits"].(map[string]interface{})
	if len(block3) != 6 {
		t.Errorf("block 3 expected 6 bits, got %d", len(block3))
	}

	// Verify icon basename stripping
	firstBit := block1["0"].(map[string]interface{})
	display := firstBit["display"].(map[string]interface{})
	if display["icon"] != "ach_0.jpg" {
		t.Errorf("expected icon basename 'ach_0.jpg', got %v", display["icon"])
	}
}

func TestFetchGameSchema(t *testing.T) {
	mockResponse := GameStatsSchemaResponse{}
	mockResponse.Game.GameName = "Portal"
	mockResponse.Game.GameVersion = "1"
	mockResponse.Game.AvailableGameStats.Achievements = []SteamAchievement{
		{
			Name:        "ACH_BEAT_GAME",
			DisplayName: "Heartbreaker",
			Description: "Complete the game",
			Hidden:      1,
			Icon:        "heart.jpg",
			IconGray:    "heart_gray.jpg",
		},
	}

	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		key := r.URL.Query().Get("key")
		if key != "valid_key" {
			http.Error(w, "Unauthorized", http.StatusUnauthorized)
			return
		}
		appID := r.URL.Query().Get("appid")
		if appID == "404" {
			http.Error(w, "Not found", http.StatusNotFound)
			return
		}
		_ = json.NewEncoder(w).Encode(mockResponse)
	}))
	defer server.Close()

	origBase := SteamAPIBaseURL
	SteamAPIBaseURL = server.URL
	defer func() { SteamAPIBaseURL = origBase }()

	// 1. Success case
	res, err := FetchGameSchema(server.Client(), "valid_key", 400, "english")
	if err != nil {
		t.Fatalf("FetchGameSchema failed: %v", err)
	}
	if res.Game.GameName != "Portal" || len(res.Game.AvailableGameStats.Achievements) != 1 {
		t.Errorf("unexpected schema result: %+v", res)
	}

	// 2. Unauthorized case
	_, err = FetchGameSchema(server.Client(), "invalid_key", 400, "english")
	if err == nil {
		t.Error("expected unauthorized error for invalid key")
	}

	// 3. Not found case
	_, err = FetchGameSchema(server.Client(), "valid_key", 404, "english")
	if err == nil {
		t.Error("expected not found error")
	}
}

func TestFindInstalledAppIDs(t *testing.T) {
	tempDir := t.TempDir()

	// Create primary library
	primaryApps := filepath.Join(tempDir, "steamapps")
	_ = os.MkdirAll(primaryApps, 0755)
	_ = os.WriteFile(filepath.Join(primaryApps, "appmanifest_440.acf"), []byte(""), 0644)
	_ = os.WriteFile(filepath.Join(primaryApps, "appmanifest_730.acf"), []byte(""), 0644)
	// Runtimes / compatibility tools should be filtered out
	_ = os.WriteFile(filepath.Join(primaryApps, "appmanifest_228980.acf"), []byte(`"AppState" { "name" "Steamworks Common Redistributables" }`), 0644)
	_ = os.WriteFile(filepath.Join(primaryApps, "appmanifest_1493710.acf"), []byte(`"AppState" { "name" "Proton Experimental" }`), 0644)
	_ = os.WriteFile(filepath.Join(primaryApps, "appmanifest_1628350.acf"), []byte(`"AppState" { "name" "Steam Linux Runtime 3.0 (sniper)" }`), 0644)

	// Create secondary library
	secondaryLib := filepath.Join(tempDir, "secondary")
	secondaryApps := filepath.Join(secondaryLib, "steamapps")
	_ = os.MkdirAll(secondaryApps, 0755)
	_ = os.WriteFile(filepath.Join(secondaryApps, "appmanifest_1794680.acf"), []byte(""), 0644)

	// Create libraryfolders.vdf
	vdfContent := fmt.Sprintf(`"libraryfolders"
{
	"0"
	{
		"path" "%s"
	}
	"1"
	{
		"path" "%s"
	}
}`, tempDir, secondaryLib)
	_ = os.WriteFile(filepath.Join(primaryApps, "libraryfolders.vdf"), []byte(vdfContent), 0644)

	appIDs, err := FindInstalledAppIDs(tempDir)
	if err != nil {
		t.Fatalf("FindInstalledAppIDs failed: %v", err)
	}

	if len(appIDs) != 3 {
		t.Fatalf("expected 3 AppIDs, got %d: %v", len(appIDs), appIDs)
	}
	if appIDs[0] != 440 || appIDs[1] != 730 || appIDs[2] != 1794680 {
		t.Errorf("unexpected AppIDs: %v", appIDs)
	}
}

func TestFindSteamAccountIDs(t *testing.T) {
	tempDir := t.TempDir()

	// 1. Mock userdata
	_ = os.MkdirAll(filepath.Join(tempDir, "userdata/123456"), 0755)
	_ = os.MkdirAll(filepath.Join(tempDir, "userdata/789012"), 0755)
	_ = os.MkdirAll(filepath.Join(tempDir, "userdata/not_an_id"), 0755)

	// 2. Mock loginusers.vdf with SteamID64 (76561197960265728 has lower 32-bit account ID 0)
	// 76561198038944510 -> lower 32 bits = 78678782
	loginusers := `"users"
{
	"76561198038944510"
	{
		"AccountName" "testuser"
	}
}`
	_ = os.MkdirAll(filepath.Join(tempDir, "config"), 0755)
	_ = os.WriteFile(filepath.Join(tempDir, "config/loginusers.vdf"), []byte(loginusers), 0644)

	accountIDs, err := FindSteamAccountIDs(tempDir)
	if err != nil {
		t.Fatalf("FindSteamAccountIDs failed: %v", err)
	}

	if len(accountIDs) != 3 {
		t.Fatalf("expected 3 account IDs, got %d: %v", len(accountIDs), accountIDs)
	}
}

func TestGenerateForApp(t *testing.T) {
	tempDir := t.TempDir()

	// Mock userdata with 1 account
	_ = os.MkdirAll(filepath.Join(tempDir, "userdata/99999"), 0755)

	mockResponse := GameStatsSchemaResponse{}
	mockResponse.Game.GameName = "Portal"
	mockResponse.Game.GameVersion = "1"
	mockResponse.Game.AvailableGameStats.Achievements = []SteamAchievement{
		{
			Name:        "ACH_1",
			DisplayName: "First",
			Description: "Step 1",
			Hidden:      0,
		},
	}

	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_ = json.NewEncoder(w).Encode(mockResponse)
	}))
	defer server.Close()

	origBase := SteamAPIBaseURL
	SteamAPIBaseURL = server.URL
	defer func() { SteamAPIBaseURL = origBase }()

	// First run: files should be generated
	res, err := GenerateForApp(server.Client(), tempDir, "mock_key", 400, "english", false)
	if err != nil {
		t.Fatalf("GenerateForApp failed: %v", err)
	}
	if !res.SchemaWritten || res.StatsWrittenCount != 1 || res.Skipped {
		t.Errorf("unexpected generation result: %+v", res)
	}

	schemaPath := filepath.Join(tempDir, "appcache/stats/UserGameStatsSchema_400.bin")
	if _, err := os.Stat(schemaPath); err != nil {
		t.Errorf("schema file missing: %v", err)
	}

	userStatsPath := filepath.Join(tempDir, "appcache/stats/UserGameStats_99999_400.bin")
	if _, err := os.Stat(userStatsPath); err != nil {
		t.Errorf("user stats file missing: %v", err)
	}

	// Second run without force: should be skipped
	res2, err := GenerateForApp(server.Client(), tempDir, "mock_key", 400, "english", false)
	if err != nil {
		t.Fatalf("second GenerateForApp failed: %v", err)
	}
	if !res2.Skipped {
		t.Error("expected second run to be skipped")
	}
}
