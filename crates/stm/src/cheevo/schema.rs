// Attribution & Credit:
// Schema mapping logic based on the schema reconstruction algorithms
// created by niwia in SLS-AH (SLSsteam Achievement Helper):
// https://github.com/niwia/SLSah (LGPL-3.0)

use crate::cheevo::vdf::VdfValue;
use serde::Deserialize;
use std::collections::BTreeMap;
use std::path::Path;
use std::time::Duration;

pub const DEFAULT_STEAM_API_BASE_URL: &str = "https://api.steampowered.com";

#[derive(Debug, Clone, Default, Deserialize)]
pub struct SteamAchievement {
    #[serde(default)]
    pub name: String,
    #[serde(default, rename = "displayName")]
    pub display_name: String,
    #[serde(default)]
    pub description: String,
    #[serde(default)]
    pub hidden: i32,
    #[serde(default)]
    pub icon: String,
    #[serde(default, rename = "icongray")]
    pub icon_gray: String,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct AvailableGameStats {
    #[serde(default)]
    pub achievements: Vec<SteamAchievement>,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct GameSchemaInner {
    #[serde(default, rename = "gameName")]
    pub game_name: String,
    #[serde(default, rename = "gameVersion")]
    pub game_version: String,
    #[serde(default, rename = "availableGameStats")]
    pub available_game_stats: AvailableGameStats,
}

#[derive(Debug, Clone, Default, Deserialize)]
pub struct GameStatsSchemaResponse {
    #[serde(default)]
    pub game: GameSchemaInner,
}

pub fn fetch_game_schema(
    base_url: Option<&str>,
    api_key: &str,
    app_id: u32,
    language: &str,
) -> Result<GameStatsSchemaResponse, String> {
    if api_key.is_empty() {
        return Err("steam web API key is required to query achievement schemas".into());
    }
    let lang = if language.is_empty() {
        "english"
    } else {
        language
    };
    let base = base_url.unwrap_or(DEFAULT_STEAM_API_BASE_URL);
    let url = format!(
        "{base}/ISteamUserStats/GetSchemaForGame/v2/?key={api_key}&appid={app_id}&l={lang}"
    );

    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(10))
        .build()
        .map_err(|e| format!("failed to init HTTP client: {e}"))?;

    let resp = client
        .get(&url)
        .send()
        .map_err(|e| format!("failed to connect to Steam API: {e}"))?;

    let status = resp.status().as_u16();
    if status == 401 || status == 403 {
        return Err(format!(
            "unauthorized (HTTP {status}): your Steam Web API key is invalid"
        ));
    }
    if status == 404 {
        return Err(format!("app ID {app_id} not found on Steam"));
    }
    if status != 200 {
        return Err(format!("steam API returned HTTP {status}"));
    }

    let data: GameStatsSchemaResponse = resp
        .json()
        .map_err(|e| format!("failed to parse Steam API response: {e}"))?;

    if data.game.game_name.is_empty() && data.game.available_game_stats.achievements.is_empty() {
        return Err(format!(
            "app ID {app_id} has no game stats or achievements available"
        ));
    }

    Ok(data)
}

fn icon_base(raw: &str) -> String {
    if raw.is_empty() {
        return String::new();
    }
    match Path::new(raw).file_name().and_then(|s| s.to_str()) {
        Some(b) if b != "." && b != "/" => b.to_string(),
        _ => String::new(),
    }
}

pub fn build_schema_map(
    app_id: u32,
    game_name: &str,
    version: &str,
    achievements: &[SteamAchievement],
    language: &str,
) -> BTreeMap<String, VdfValue> {
    let lang = if language.is_empty() {
        "english"
    } else {
        language
    };
    let app_id_str = app_id.to_string();

    let mut stats_map: BTreeMap<String, VdfValue> = BTreeMap::new();

    for (i, ach) in achievements.iter().enumerate() {
        let block_id = ((i / 32) + 1).to_string();
        let bit_id = (i % 32) as i32;
        let bit_id_str = bit_id.to_string();

        let block = stats_map.entry(block_id.clone()).or_insert_with(|| {
            let mut b = BTreeMap::new();
            b.insert("type".into(), VdfValue::String("4".into()));
            b.insert("id".into(), VdfValue::String(block_id.clone()));
            b.insert("bits".into(), VdfValue::Table(BTreeMap::new()));
            VdfValue::Table(b)
        });

        let VdfValue::Table(block_map) = block else {
            unreachable!()
        };
        let Some(VdfValue::Table(bits_map)) = block_map.get_mut("bits") else {
            unreachable!()
        };

        let token_prefix = format!("NEW_ACHIEVEMENT_{block_id}_{bit_id}");

        let mut name_map = BTreeMap::new();
        name_map.insert(lang.into(), VdfValue::String(ach.display_name.clone()));
        name_map.insert("token".into(), VdfValue::String(format!("{token_prefix}_NAME")));

        let mut desc_map = BTreeMap::new();
        desc_map.insert(lang.into(), VdfValue::String(ach.description.clone()));
        desc_map.insert("token".into(), VdfValue::String(format!("{token_prefix}_DESC")));

        let mut display_map = BTreeMap::new();
        display_map.insert("name".into(), VdfValue::Table(name_map));
        display_map.insert("desc".into(), VdfValue::Table(desc_map));
        display_map.insert("hidden".into(), VdfValue::String(ach.hidden.to_string()));
        display_map.insert("icon".into(), VdfValue::String(icon_base(&ach.icon)));
        display_map.insert(
            "icon_gray".into(),
            VdfValue::String(icon_base(&ach.icon_gray)),
        );

        let mut bit_entry = BTreeMap::new();
        bit_entry.insert("name".into(), VdfValue::String(ach.name.clone()));
        bit_entry.insert("bit".into(), VdfValue::Int32(bit_id));
        bit_entry.insert("display".into(), VdfValue::Table(display_map));

        bits_map.insert(bit_id_str, VdfValue::Table(bit_entry));
    }

    let mut app_map = BTreeMap::new();
    app_map.insert("gamename".into(), VdfValue::String(game_name.into()));
    app_map.insert("version".into(), VdfValue::String(version.into()));
    app_map.insert("stats".into(), VdfValue::Table(stats_map));

    let mut root = BTreeMap::new();
    root.insert(app_id_str, VdfValue::Table(app_map));
    root
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::cheevo::vdf::encode_binary_vdf;

    #[test]
    fn build_schema_map_chunks_blocks_of_32() {
        let mut achs = Vec::new();
        for i in 0..35 {
            achs.push(SteamAchievement {
                name: format!("ACH_{i}"),
                display_name: format!("Achievement {i}"),
                description: format!("Desc {i}"),
                hidden: if i % 2 == 0 { 0 } else { 1 },
                icon: format!("https://cdn.example/icon_{i}.jpg"),
                icon_gray: format!("https://cdn.example/icon_gray_{i}.jpg"),
            });
        }
        let map = build_schema_map(400, "Portal", "1", &achs, "english");
        let VdfValue::Table(app) = &map["400"] else {
            panic!("expected app table");
        };
        let VdfValue::Table(stats) = &app["stats"] else {
            panic!("expected stats table");
        };
        assert!(stats.contains_key("1"));
        assert!(stats.contains_key("2"));
        let bytes = encode_binary_vdf(&map);
        assert!(!bytes.is_empty());
    }
}
