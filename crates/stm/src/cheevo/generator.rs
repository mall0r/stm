// Attribution & Credit:
// Generation workflows and directory handling based on the implementation in
// SLS-AH (SLSsteam Achievement Helper) by niwia: https://github.com/niwia/SLSah (LGPL-3.0)

use crate::cheevo::schema::{build_schema_map, fetch_game_schema};
use crate::cheevo::vdf::{encode_binary_vdf, INITIAL_USER_STATS_STUB};
use regex::Regex;
use serde::Serialize;
use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Serialize)]
pub struct GenerationResult {
    pub app_id: u32,
    pub game_name: String,
    pub achievement_count: usize,
    pub schema_written: bool,
    pub stats_written_count: usize,
    pub skipped: bool,
}

pub fn find_installed_app_ids(steam_dir: &Path) -> Result<Vec<u32>, String> {
    if steam_dir.as_os_str().is_empty() {
        return Err("steam directory is empty".into());
    }

    let mut library_dirs: BTreeSet<PathBuf> = BTreeSet::new();
    library_dirs.insert(steam_dir.join("steamapps"));

    let re_path = Regex::new(r#""path"\s+"([^"]+)""#).unwrap();
    for rel in ["steamapps/libraryfolders.vdf", "config/libraryfolders.vdf"] {
        if let Ok(data) = fs::read_to_string(steam_dir.join(rel)) {
            for caps in re_path.captures_iter(&data) {
                if let Some(m) = caps.get(1) {
                    if !m.as_str().is_empty() {
                        library_dirs.insert(PathBuf::from(m.as_str()).join("steamapps"));
                    }
                }
            }
        }
    }

    let re_manifest = Regex::new(r"^appmanifest_(\d+)\.acf$").unwrap();
    let mut app_ids = BTreeSet::new();

    for l_dir in library_dirs {
        let Ok(entries) = fs::read_dir(&l_dir) else {
            continue;
        };
        for entry in entries.flatten() {
            if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                continue;
            }
            let name = entry.file_name();
            let Some(name_str) = name.to_str() else {
                continue;
            };
            if let Some(caps) = re_manifest.captures(name_str) {
                if let Ok(id) = caps[1].parse::<u32>() {
                    if id > 0 && !is_steam_runtime_or_tool(&entry.path(), id) {
                        app_ids.insert(id);
                    }
                }
            }
        }
    }

    Ok(app_ids.into_iter().collect())
}

fn is_steam_runtime_or_tool(manifest_path: &Path, app_id: u32) -> bool {
    if app_id == 228980 {
        return true;
    }
    let Ok(data) = fs::read_to_string(manifest_path) else {
        return false;
    };
    if data.is_empty() {
        return false;
    }
    let re_name = Regex::new(r#"(?i)"name"\s+"([^"]+)""#).unwrap();
    let Some(caps) = re_name.captures(&data) else {
        return false;
    };
    let name = caps[1].trim().to_lowercase();
    for prefix in [
        "proton ",
        "proton-",
        "steam linux runtime",
        "steamworks common redistributables",
    ] {
        if name.starts_with(prefix) {
            return true;
        }
    }
    name.ends_with("dedicated server")
}

pub fn find_steam_account_ids(steam_dir: &Path) -> Vec<u32> {
    let mut account_set = BTreeSet::new();

    if let Ok(entries) = fs::read_dir(steam_dir.join("userdata")) {
        for entry in entries.flatten() {
            if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                if let Some(name) = entry.file_name().to_str() {
                    if let Ok(id) = name.parse::<u32>() {
                        if id > 0 {
                            account_set.insert(id);
                        }
                    }
                }
            }
        }
    }

    if let Ok(data) = fs::read_to_string(steam_dir.join("config/loginusers.vdf")) {
        let re_steam_id64 = Regex::new(r#""(\d{17})""#).unwrap();
        for caps in re_steam_id64.captures_iter(&data) {
            if let Ok(id64) = caps[1].parse::<u64>() {
                let acc_id = (id64 & 0xFFFF_FFFF) as u32;
                if acc_id > 0 {
                    account_set.insert(acc_id);
                }
            }
        }
    }

    let mut result: Vec<u32> = account_set.into_iter().collect();
    if result.is_empty() {
        result.push(0);
    }
    result
}

pub fn generate_for_app(
    base_url: Option<&str>,
    steam_dir: &Path,
    api_key: &str,
    app_id: u32,
    language: &str,
    force: bool,
) -> Result<GenerationResult, String> {
    if steam_dir.as_os_str().is_empty() {
        return Err("steam directory is required".into());
    }
    if api_key.is_empty() {
        return Err(
            "steam Web API key is required (get one free at https://steamcommunity.com/dev/apikey)"
                .into(),
        );
    }

    let stats_dir = steam_dir.join("appcache/stats");
    fs::create_dir_all(&stats_dir)
        .map_err(|e| format!("failed to create stats directory: {e}"))?;

    let schema_path = stats_dir.join(format!("UserGameStatsSchema_{app_id}.bin"));
    let account_ids = find_steam_account_ids(steam_dir);

    if !force {
        if let Ok(meta) = fs::metadata(&schema_path) {
            if meta.len() > 0 {
                let all_exist = account_ids.iter().all(|acc_id| {
                    stats_dir
                        .join(format!("UserGameStats_{acc_id}_{app_id}.bin"))
                        .exists()
                });
                if all_exist {
                    return Ok(GenerationResult {
                        app_id,
                        game_name: String::new(),
                        achievement_count: 0,
                        schema_written: false,
                        stats_written_count: 0,
                        skipped: true,
                    });
                }
            }
        }
    }

    let resp = fetch_game_schema(base_url, api_key, app_id, language)?;
    let achievements = &resp.game.available_game_stats.achievements;
    let schema_map = build_schema_map(
        app_id,
        &resp.game.game_name,
        &resp.game.game_version,
        achievements,
        language,
    );
    let encoded = encode_binary_vdf(&schema_map);
    fs::write(&schema_path, &encoded)
        .map_err(|e| format!("failed to write schema file {}: {e}", schema_path.display()))?;

    let mut stats_written = 0usize;
    for acc_id in account_ids {
        let user_path = stats_dir.join(format!("UserGameStats_{acc_id}_{app_id}.bin"));
        if !user_path.exists() || force {
            if fs::write(&user_path, INITIAL_USER_STATS_STUB).is_ok() {
                stats_written += 1;
            }
        }
    }

    Ok(GenerationResult {
        app_id,
        game_name: resp.game.game_name,
        achievement_count: achievements.len(),
        schema_written: true,
        stats_written_count: stats_written,
        skipped: false,
    })
}

pub fn generate_for_all_installed(
    base_url: Option<&str>,
    steam_dir: &Path,
    api_key: &str,
    language: &str,
    force: bool,
) -> Result<Vec<GenerationResult>, String> {
    let app_ids = find_installed_app_ids(steam_dir)?;
    if app_ids.is_empty() {
        return Err("no installed Steam games found in library folders".into());
    }

    let mut results = Vec::new();
    for app_id in app_ids {
        match generate_for_app(base_url, steam_dir, api_key, app_id, language, force) {
            Ok(res) => results.push(res),
            Err(err) => {
                if err.contains("no game stats or achievements available")
                    || err.contains("not found on Steam")
                {
                    continue;
                }
                return Err(format!("failed on AppID {app_id}: {err}"));
            }
        }
    }
    Ok(results)
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn filters_proton_and_runtimes_from_installed_apps() {
        let dir = tempdir().unwrap();
        let sa = dir.path().join("steamapps");
        fs::create_dir_all(&sa).unwrap();
        fs::write(sa.join("appmanifest_1091500.acf"), r#""name" "Cyberpunk 2077""#).unwrap();
        fs::write(sa.join("appmanifest_228980.acf"), r#""name" "Steamworks Common Redistributables""#).unwrap();
        fs::write(sa.join("appmanifest_1493710.acf"), r#""name" "Proton Experimental""#).unwrap();
        fs::write(sa.join("appmanifest_1628350.acf"), r#""name" "Steam Linux Runtime 3.0 (sniper)""#).unwrap();

        let ids = find_installed_app_ids(dir.path()).unwrap();
        assert_eq!(ids, vec![1091500]);
    }

    #[test]
    fn finds_account_ids_from_userdata_and_loginusers() {
        let dir = tempdir().unwrap();
        fs::create_dir_all(dir.path().join("userdata/123456")).unwrap();
        fs::create_dir_all(dir.path().join("config")).unwrap();
        // 76561197960265728 + 99999 = 76561197960365727
        fs::write(
            dir.path().join("config/loginusers.vdf"),
            "\"users\"\n{\n\t\"76561197960365727\"\n\t{\n\t}\n}\n",
        )
        .unwrap();

        let ids = find_steam_account_ids(dir.path());
        assert_eq!(ids, vec![99999, 123456]);
    }
}
