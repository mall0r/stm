use crate::config::{self, Manifest};
use crate::ui;
use std::env;
use std::fs;
use std::io::{Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Duration;
use tempfile::Builder;

pub const RELEASE_REPO: &str = "mall0r/stm";

pub fn compare_versions(v1: &str, v2: &str) -> i32 {
    let clean = |v: &str| -> Vec<i64> {
        let mut s = v.trim();
        s = s.strip_prefix('v').or_else(|| s.strip_prefix('V')).unwrap_or(s);
        if let Some(idx) = s.find(['-', '+']) {
            s = &s[..idx];
        }
        let mut nums: Vec<i64> = s
            .split('.')
            .map(|p| p.parse::<i64>().unwrap_or(0))
            .collect();
        while nums.len() < 3 {
            nums.push(0);
        }
        nums
    };
    let p1 = clean(v1);
    let p2 = clean(v2);
    for (a, b) in p1.iter().zip(p2.iter()) {
        if a > b {
            return 1;
        }
        if a < b {
            return -1;
        }
    }
    0
}

pub fn fetch_latest_github_release_tag() -> Result<String, String> {
    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(3))
        .redirect(reqwest::redirect::Policy::none())
        .build()
        .map_err(|e| e.to_string())?;
    let resp = client
        .get(format!("https://github.com/{RELEASE_REPO}/releases/latest"))
        .send()
        .map_err(|e| e.to_string())?;
    let code = resp.status().as_u16();
    if code == 302 || code == 301 {
        if let Some(loc) = resp.headers().get("location").and_then(|v| v.to_str().ok()) {
            if let Some(tag) = loc.rsplit('/').next() {
                if !tag.is_empty() {
                    return Ok(tag.to_string());
                }
            }
        }
    }
    Err(format!("could not resolve release tag (status {code})"))
}

pub fn check_for_update(current_version: &str, manifest: Option<&Manifest>) -> (bool, String) {
    if let Some(m) = manifest {
        if !m.latest_stm_version.is_empty() {
            if compare_versions(&m.latest_stm_version, current_version) > 0 {
                return (true, m.latest_stm_version.clone());
            }
            return (false, String::new());
        }
    }
    if let Ok(tag) = fetch_latest_github_release_tag() {
        if !tag.is_empty() && compare_versions(&tag, current_version) > 0 {
            return (true, tag);
        }
    }
    (false, String::new())
}

pub fn download_and_apply_update(download_url: &str, exe_path: Option<&Path>) -> Result<(), String> {
    let target_path: PathBuf = match exe_path {
        Some(p) if !p.as_os_str().is_empty() => p.to_path_buf(),
        _ => {
            let cur = env::current_exe()
                .map_err(|e| format!("failed to locate current executable: {e}"))?;
            fs::canonicalize(&cur).unwrap_or(cur)
        }
    };
    let exe_dir = target_path
        .parent()
        .ok_or_else(|| "cannot determine executable directory".to_string())?;

    let mut tmp = Builder::new()
        .prefix(".stm-update-")
        .tempfile_in(exe_dir)
        .map_err(|e| format!("failed to create temporary binary in {}: {e}", exe_dir.display()))?;

    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(30))
        .build()
        .map_err(|e| e.to_string())?;
    let mut resp = client
        .get(download_url)
        .send()
        .map_err(|e| format!("failed to download {download_url}: {e}"))?;
    if !resp.status().is_success() {
        return Err(format!("download returned HTTP {}", resp.status().as_u16()));
    }

    let mut header = [0u8; 4];
    resp.read_exact(&mut header)
        .map_err(|_| "downloaded file is not a valid ELF binary".to_string())?;
    if &header != b"\x7fELF" {
        return Err("downloaded file is not a valid ELF binary".into());
    }
    tmp.write_all(&header).map_err(|e| e.to_string())?;
    std::io::copy(&mut resp, tmp.as_file_mut())
        .map_err(|e| format!("failed to stream binary: {e}"))?;
    let _ = fs::set_permissions(tmp.path(), fs::Permissions::from_mode(0o755));

    tmp.persist(&target_path)
        .map_err(|e| format!("failed to replace {}: {}", target_path.display(), e.error))?;
    Ok(())
}

pub fn auto_update_if_available(
    current_version: &str,
    manifest: Option<&Manifest>,
) -> Result<bool, String> {
    if env::var("STM_NO_SELF_UPDATE").ok().as_deref() == Some("1")
        || env::var("STM_ALREADY_UPDATED").ok().as_deref() == Some("1")
    {
        return Ok(false);
    }
    if config::find_local_repo_dir().is_some() {
        return Ok(false);
    }

    let (has_update, new_ver) = check_for_update(current_version, manifest);
    if !has_update {
        return Ok(false);
    }

    ui::info(&format!(
        "New stm release detected ({current_version} → {new_ver}). Auto-upgrading..."
    ));
    let target = if cfg!(target_arch = "x86") {
        "stm-linux-i686"
    } else {
        "stm-linux-amd64"
    };
    let url = format!("https://github.com/{RELEASE_REPO}/releases/latest/download/{target}");

    let exe_path = env::current_exe()
        .ok()
        .map(|p| fs::canonicalize(&p).unwrap_or(p));

    if let Err(err) = download_and_apply_update(&url, exe_path.as_deref()) {
        ui::warn(&format!(
            "Auto-update skipped: {err}. Continuing with current version."
        ));
        return Err(err);
    }

    ui::pass(&format!("Updated stm binary to {new_ver}!"));

    if let Some(ep) = exe_path {
        let args: Vec<String> = env::args().skip(1).collect();
        let _ = Command::new(&ep)
            .args(&args)
            .env("STM_ALREADY_UPDATED", "1")
            .exec();
    }
    Ok(true)
}

pub fn run_update_command(current_version: &str) -> Result<(), String> {
    ui::header("Steam Tool Manager Updater");
    if let Some(repo_dir) = config::find_local_repo_dir() {
        ui::pass(&format!(
            "Running from unified local repository ({}, v{current_version})",
            repo_dir.display()
        ));
        ui::info("Rebuild locally with 'make install-bin' or './install.sh' to update stm.");
        return Ok(());
    }

    let manifest = config::fetch_latest_manifest(None);
    let (has_update, new_ver) = check_for_update(current_version, manifest.as_ref());
    if !has_update {
        ui::pass(&format!("stm is already up to date (v{current_version})"));
        return Ok(());
    }

    ui::info(&format!(
        "New version available: {new_ver} (installed: v{current_version})"
    ));
    ui::step(1, 1, &format!("Downloading {new_ver}..."));

    let target = if cfg!(target_arch = "x86") {
        "stm-linux-i686"
    } else {
        "stm-linux-amd64"
    };
    let url = format!("https://github.com/{RELEASE_REPO}/releases/latest/download/{target}");
    let exe_path = env::current_exe()
        .ok()
        .map(|p| fs::canonicalize(&p).unwrap_or(p));

    if let Err(err) = download_and_apply_update(&url, exe_path.as_deref()) {
        ui::fail(&format!("Failed to update stm: {err}"));
        return Err(err);
    }

    ui::pass(&format!("Successfully upgraded stm to {new_ver}!"));
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn compare_versions_handles_prefixes_and_prereleases() {
        assert_eq!(compare_versions("v2.0.0", "1.9.9"), 1);
        assert_eq!(compare_versions("1.0.0", "1.0.0"), 0);
        assert_eq!(compare_versions("v1.2.3-beta", "1.2.3"), 0);
        assert_eq!(compare_versions("1.2", "1.2.1"), -1);
    }
}
