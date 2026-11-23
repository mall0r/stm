use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::Duration;

pub const DEFAULT_MANIFEST_BYTES: &[u8] = include_bytes!("../config/manifest.json");
pub const DEFAULT_EDGE_MANIFEST_BYTES: &[u8] = include_bytes!("../config/manifest-edge.json");

pub const DEFAULT_REPO_DIR: Option<&str> = option_env!("STM_DEFAULT_REPO_DIR");
pub const DEFAULT_REMOTE_MANIFEST_URL: &str = "";
pub const DEFAULT_REMOTE_EDGE_MANIFEST_URL: &str = "";

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct Component {
    #[serde(default)]
    pub version: String,
    #[serde(default)]
    pub arch: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub upstream: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub local_path: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub primary_url: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub fallback_url: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub so_url: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub cli_url: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub sha256: String,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct Manifest {
    #[serde(default)]
    pub schema_version: String,
    #[serde(default)]
    pub name: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub channel: String,
    #[serde(default)]
    pub updated_at: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub latest_stm_version: String,
    #[serde(default)]
    pub components: HashMap<String, Component>,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize)]
pub struct State {
    #[serde(default)]
    pub active_arch: String,
    #[serde(default)]
    pub installed_at: String,
    #[serde(default)]
    pub last_backup: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub channel: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub steam_api_key: String,
}

fn has_local_components(dir: &Path) -> bool {
    if dir.as_os_str().is_empty() {
        return false;
    }
    dir.join("components").is_dir()
}

fn walk_up_for_components(start: &Path) -> Option<PathBuf> {
    if start.as_os_str().is_empty() {
        return None;
    }
    let mut dir = fs::canonicalize(start).unwrap_or_else(|_| start.to_path_buf());
    loop {
        if has_local_components(&dir) {
            return Some(dir);
        }
        match dir.parent() {
            Some(parent) if parent != dir => dir = parent.to_path_buf(),
            _ => return None,
        }
    }
}

/// Locates the unified stm repository root containing `components/`.
/// Search order:
/// 1. `STM_REPO_DIR` environment variable
/// 2. Current working directory (and parents)
/// 3. Running executable directory (and parents)
/// 4. Build-time `STM_DEFAULT_REPO_DIR`
/// 5. Compile-time workspace root (`CARGO_MANIFEST_DIR/../..`)
pub fn find_local_repo_dir() -> Option<PathBuf> {
    if let Ok(env_dir) = env::var("STM_REPO_DIR") {
        let trimmed = env_dir.trim();
        if !trimmed.is_empty() {
            let p = PathBuf::from(trimmed);
            if has_local_components(&p) {
                return Some(fs::canonicalize(&p).unwrap_or(p));
            }
        }
    }

    if let Ok(wd) = env::current_dir() {
        if let Some(found) = walk_up_for_components(&wd) {
            return Some(found);
        }
    }

    if let Ok(exe) = env::current_exe() {
        let resolved = fs::canonicalize(&exe).unwrap_or(exe);
        if let Some(parent) = resolved.parent() {
            if let Some(found) = walk_up_for_components(parent) {
                return Some(found);
            }
        }
    }

    if let Some(default_dir) = DEFAULT_REPO_DIR {
        let trimmed = default_dir.trim();
        if !trimmed.is_empty() {
            let p = PathBuf::from(trimmed);
            if has_local_components(&p) {
                return Some(p);
            }
        }
    }

    let manifest_dir = Path::new(env!("CARGO_MANIFEST_DIR"));
    if let Some(root) = manifest_dir.parent().and_then(|p| p.parent()) {
        if has_local_components(root) {
            return Some(root.to_path_buf());
        }
    }

    None
}

pub fn get_stm_dir() -> PathBuf {
    let home = env::var("HOME").unwrap_or_default();
    PathBuf::from(home).join(".local/share/stm")
}

pub fn get_snapshot_dir() -> PathBuf {
    get_stm_dir().join("snapshots")
}

pub fn get_state_file_path() -> PathBuf {
    get_stm_dir().join("state.json")
}

pub fn load_state() -> State {
    let path = get_state_file_path();
    let Ok(data) = fs::read(&path) else {
        return State {
            active_arch: "unmanaged".into(),
            ..Default::default()
        };
    };
    serde_json::from_slice(&data).unwrap_or_else(|_| State {
        active_arch: "unmanaged".into(),
        ..Default::default()
    })
}

pub fn save_state(s: &State) -> Result<(), String> {
    let dir = get_stm_dir();
    let _ = fs::create_dir_all(&dir);
    let data = serde_json::to_vec_pretty(s).map_err(|e| e.to_string())?;
    fs::write(get_state_file_path(), data).map_err(|e| e.to_string())
}

pub fn get_active_channel() -> String {
    if let Ok(c) = env::var("STM_CHANNEL") {
        if !c.is_empty() {
            return c.to_lowercase();
        }
    }
    let state = load_state();
    if !state.channel.is_empty() {
        return state.channel.to_lowercase();
    }
    "stable".into()
}

pub fn set_active_channel(ch: &str) -> Result<(), String> {
    let mut normalized = ch.trim().to_lowercase();
    if normalized != "edge" && normalized != "bleeding" && normalized != "stable" {
        return Err(format!(
            "invalid channel '{normalized}': choose 'stable' or 'edge'"
        ));
    }
    if normalized == "bleeding" {
        normalized = "edge".into();
    }
    let mut state = load_state();
    state.channel = normalized;
    save_state(&state)
}

pub fn get_remote_manifest_url(channel: Option<&str>) -> String {
    if let Ok(u) = env::var("STM_MANIFEST_URL") {
        if !u.is_empty() {
            return u;
        }
    }
    let ch = match channel {
        Some(c) if !c.is_empty() => c.to_lowercase(),
        _ => get_active_channel(),
    };
    if ch == "edge" || ch == "bleeding" {
        DEFAULT_REMOTE_EDGE_MANIFEST_URL.into()
    } else {
        DEFAULT_REMOTE_MANIFEST_URL.into()
    }
}

pub fn get_steam_api_key() -> String {
    if let Ok(k) = env::var("STEAM_API_KEY") {
        let trimmed = k.trim();
        if !trimmed.is_empty() {
            return trimmed.to_string();
        }
    }
    let state = load_state();
    if !state.steam_api_key.trim().is_empty() {
        return state.steam_api_key.trim().to_string();
    }
    if let Ok(home) = env::var("HOME") {
        let env_path = PathBuf::from(home).join(".config/SLSsteam/.env");
        if let Ok(data) = fs::read_to_string(env_path) {
            for line in data.lines() {
                let trimmed = line.trim();
                if let Some(rest) = trimmed.strip_prefix("STEAM_API_KEY=") {
                    return rest.trim_matches(|c| c == '"' || c == '\'' || c == ' ').to_string();
                }
            }
        }
    }
    String::new()
}

pub fn set_steam_api_key(api_key: &str) -> Result<(), String> {
    let mut state = load_state();
    state.steam_api_key = api_key.trim().to_string();
    save_state(&state)
}

pub fn load_manifest(channel: Option<&str>) -> Result<Manifest, String> {
    let ch = match channel {
        Some(c) if !c.is_empty() => c.to_lowercase(),
        _ => get_active_channel(),
    };
    let is_edge = ch == "edge" || ch == "bleeding";

    if let Ok(home) = env::var("HOME") {
        let mut override_path = PathBuf::from(&home).join(".config/stm/manifest.json");
        if is_edge {
            let edge_path = PathBuf::from(&home).join(".config/stm/manifest-edge.json");
            if edge_path.exists() {
                override_path = edge_path;
            }
        }
        if let Ok(data) = fs::read(&override_path) {
            if let Ok(m) = serde_json::from_slice::<Manifest>(&data) {
                return Ok(m);
            }
        }
    }

    if let Some(repo_dir) = find_local_repo_dir() {
        let manifest_name = if is_edge {
            "manifest-edge.json"
        } else {
            "manifest.json"
        };
        for cand in [
            repo_dir.join("crates/stm/config").join(manifest_name),
            repo_dir.join(manifest_name),
        ] {
            if let Ok(data) = fs::read(&cand) {
                if let Ok(m) = serde_json::from_slice::<Manifest>(&data) {
                    if !m.components.is_empty() {
                        return Ok(m);
                    }
                }
            }
        }
    }

    let bytes = if is_edge {
        DEFAULT_EDGE_MANIFEST_BYTES
    } else {
        DEFAULT_MANIFEST_BYTES
    };
    serde_json::from_slice(bytes).map_err(|e| format!("failed to parse embedded manifest: {e}"))
}

pub fn fetch_latest_manifest(channel: Option<&str>) -> Option<Manifest> {
    let ch = match channel {
        Some(c) if !c.is_empty() => c.to_lowercase(),
        _ => get_active_channel(),
    };
    let embedded = load_manifest(Some(&ch)).ok();
    let url = get_remote_manifest_url(Some(&ch));
    if url.is_empty() {
        return embedded;
    }

    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(3))
        .build()
        .ok()?;
    if let Ok(resp) = client.get(&url).send() {
        if resp.status().is_success() {
            if let Ok(remote_m) = resp.json::<Manifest>() {
                if !remote_m.components.is_empty() {
                    return Some(remote_m);
                }
            }
        }
    }
    embedded
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn embedded_manifests_parse() {
        let stable: Manifest = serde_json::from_slice(DEFAULT_MANIFEST_BYTES).unwrap();
        assert!(!stable.components.is_empty());
        assert!(stable.components.contains_key("slsteam_64"));
        assert!(stable.components.contains_key("lumen"));
        assert!(stable.components.contains_key("luatools"));

        let edge: Manifest = serde_json::from_slice(DEFAULT_EDGE_MANIFEST_BYTES).unwrap();
        assert!(!edge.components.is_empty());
    }

    #[test]
    fn finds_local_repo_dir() {
        let dir = find_local_repo_dir().expect("should locate unified repo root");
        assert!(dir.join("components").is_dir());
    }
}
