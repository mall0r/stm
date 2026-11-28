use crate::sandbox;
use regex::Regex;
use std::collections::HashSet;
use std::env;
use std::fs::{self, File};
use std::io::Read;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::thread;
use std::time::Duration;

pub fn find_steam_dir() -> Result<PathBuf, String> {
    let home = env::var("HOME").unwrap_or_default();
    if home.is_empty() {
        return Err("HOME environment variable is empty".into());
    }
    let home_path = PathBuf::from(&home);
    let candidates = [
        home_path.join(".local/share/Steam"),
        home_path.join(".steam/steam"),
        home_path.join(".steam/root"),
        home_path.join(".var/app/com.valvesoftware.Steam/.local/share/Steam"),
    ];
    for cand in candidates {
        if cand.is_dir() {
            return Ok(fs::canonicalize(&cand).unwrap_or(cand));
        }
    }
    Err("could not locate Steam directory".into())
}

pub fn find_real_steam_binary(skip_self: &str) -> Result<PathBuf, String> {
    let home = env::var("HOME").unwrap_or_default();
    let home_path = PathBuf::from(&home);
    let candidates = [
        PathBuf::from("/usr/lib/steam/steam"),
        PathBuf::from("/usr/games/steam"),
        PathBuf::from("/usr/bin/steam"),
        home_path.join(".local/share/Steam/steam.sh"),
        home_path.join(".steam/steam/steam.sh"),
    ];
    for cand in candidates {
        if let Ok(meta) = fs::metadata(&cand) {
            if !meta.is_dir() && (meta.permissions().mode() & 0o111 != 0) {
                if let Ok(real) = fs::canonicalize(&cand) {
                    if real.to_string_lossy() != skip_self && !is_launcher_shim(&cand) {
                        return Ok(real);
                    }
                }
            }
        }
    }
    Err("no real steam binary found".into())
}

fn is_launcher_shim(path: &Path) -> bool {
    let Ok(mut f) = File::open(path) else {
        return false;
    };
    let mut buf = [0u8; 512];
    let n = f.read(&mut buf).unwrap_or(0);
    String::from_utf8_lossy(&buf[..n]).contains("slsteam-moon system launcher shim")
}

pub fn detect_elf_class(path: &Path) -> Result<u8, String> {
    let mut f = File::open(path).map_err(|e| e.to_string())?;
    let mut hdr = [0u8; 5];
    f.read_exact(&mut hdr).map_err(|e| e.to_string())?;
    if &hdr[..4] != b"\x7fELF" {
        return Err("not an ELF binary".into());
    }
    match hdr[4] {
        1 => Ok(32),
        2 => Ok(64),
        other => Err(format!("unknown ELF class: {other}")),
    }
}

pub fn detect_steam_arch(steam_dir: Option<&Path>) -> String {
    if let Some(sdir) = steam_dir {
        if !sdir.as_os_str().is_empty() {
            for rel in ["steamrt64/steamclient.so", "steamrt64/steam"] {
                if let Ok(64) = detect_elf_class(&sdir.join(rel)) {
                    return "x86_64".into();
                }
            }
            if sdir.join(".steam-enable-steamrt64-client").exists() {
                return "x86_64".into();
            }
        }
    }
    detect_active_steam_arch()
}

pub fn detect_active_steam_arch() -> String {
    if let Ok(real_steam) = find_real_steam_binary("") {
        if let Ok(class) = detect_elf_class(&real_steam) {
            return if class == 64 { "x86_64" } else { "i686" }.into();
        }
    }
    if let Ok(sdir) = find_steam_dir() {
        if sdir.join(".steam-enable-steamrt64-client").exists() {
            return "x86_64".into();
        }
        for rel in ["steamrt64/steamclient.so", "steamrt64/steam"] {
            if let Ok(64) = detect_elf_class(&sdir.join(rel)) {
                return "x86_64".into();
            }
        }
    }
    if cfg!(target_arch = "x86_64") {
        "x86_64".into()
    } else {
        "i686".into()
    }
}

pub fn is_steam_running() -> bool {
    !sandbox::find_pids_in_home(Some("steam"), None).is_empty()
        || !sandbox::find_pids_in_home(Some("steamwebhelper"), None).is_empty()
}

pub fn is_steam_web_helper_running() -> bool {
    !sandbox::find_pids_in_home(None, Some("steamwebhelper")).is_empty()
}

pub fn kill_steam() {
    sandbox::kill_pids_in_home(Some("steam"), None, libc::SIGKILL);
    sandbox::kill_pids_in_home(Some("steamwebhelper"), None, libc::SIGKILL);
    sandbox::kill_pids_in_home(Some("lumen"), None, libc::SIGKILL);
    thread::sleep(Duration::from_secs(1));
}

pub fn discover_steam_web_helper_port() -> u16 {
    let Ok(re) = Regex::new(r"--remote-debugging-port=(\d+)") else {
        return 0;
    };
    for pid in sandbox::find_pids_in_home(None, Some("steamwebhelper")) {
        if let Some(cmd) = sandbox::read_cmdline(pid) {
            if let Some(caps) = re.captures(&cmd) {
                if let Ok(p) = caps[1].parse::<u16>() {
                    return p;
                }
            }
        }
    }
    0
}

pub fn check_cef_port() -> (bool, u16) {
    let home = env::var("HOME").unwrap_or_default();
    let mut seen = HashSet::new();
    let mut ports = Vec::new();
    let mut add_port = |p: u16| {
        if p > 0 && seen.insert(p) {
            ports.push(p);
        }
    };

    for rel in [
        ".local/share/Lumen/cef_port",
        ".local/share/SLSsteam/cef_port",
    ] {
        if let Ok(data) = fs::read_to_string(PathBuf::from(&home).join(rel)) {
            if let Some(first) = data.split_whitespace().next() {
                if let Ok(p) = first.parse::<u16>() {
                    add_port(p);
                }
            }
        }
    }

    let discovered = discover_steam_web_helper_port();
    if discovered > 0 {
        add_port(discovered);
    }

    // Outside an isolated sandbox, probe default CEF port 8080 as a fallback.
    // Inside an isolated sandbox, avoid falsely matching host Steam's 8080 when
    // this instance either already published a dynamic port or has no local
    // steamwebhelper running.
    drop(add_port);
    if !sandbox::is_isolated_env() || (ports.is_empty() && is_steam_web_helper_running()) {
        if seen.insert(8080) {
            ports.push(8080);
        }
    }

    if let Ok(client) = reqwest::blocking::Client::builder()
        .timeout(Duration::from_millis(1200))
        .no_proxy()
        .build()
    {
        for &p in &ports {
            if let Ok(resp) = client
                .get(format!("http://127.0.0.1:{p}/json/version"))
                .send()
            {
                if let Ok(body) = resp.text() {
                    if body.contains("Browser") || body.contains("webhelper") {
                        return (true, p);
                    }
                }
            }
        }
    }

    (false, ports.first().copied().unwrap_or(8080))
}

pub fn clean_blocking_steam_cfg(steam_dir: &Path) -> Result<bool, String> {
    if steam_dir.as_os_str().is_empty() {
        return Ok(false);
    }
    let mut cleaned_any = false;
    for name in ["steam.cfg", "Steam.cfg"] {
        let cfg_path = steam_dir.join(name);
        let Ok(data) = fs::read_to_string(&cfg_path) else {
            continue;
        };
        let mut retained = Vec::new();
        let mut modified = false;
        for line in data.split('\n') {
            let trimmed = line.trim();
            if trimmed.starts_with("BootStrapperInhibitAll")
                || trimmed.starts_with("BootStrapperForceSelfUpdate")
            {
                modified = true;
                continue;
            }
            if !trimmed.is_empty() {
                retained.push(line);
            }
        }
        if modified {
            cleaned_any = true;
            if retained.is_empty() {
                let _ = fs::remove_file(&cfg_path);
            } else {
                let mut out = retained.join("\n");
                out.push('\n');
                let _ = fs::write(&cfg_path, out);
            }
        }
    }
    Ok(cleaned_any)
}

pub fn has_blocking_steam_cfg(steam_dir: &Path) -> bool {
    if steam_dir.as_os_str().is_empty() {
        return false;
    }
    for name in ["steam.cfg", "Steam.cfg"] {
        if let Ok(s) = fs::read_to_string(steam_dir.join(name)) {
            if s.contains("BootStrapperInhibitAll") || s.contains("BootStrapperForceSelfUpdate") {
                return true;
            }
        }
    }
    false
}

fn steam_roots(steam_dir: Option<&Path>) -> Vec<PathBuf> {
    let home = env::var("HOME").unwrap_or_default();
    let home_path = PathBuf::from(&home);
    let mut roots = Vec::new();
    if let Some(s) = steam_dir {
        if !s.as_os_str().is_empty() {
            roots.push(s.to_path_buf());
        }
    }
    if !home.is_empty() {
        roots.push(home_path.join(".local/share/Steam"));
        roots.push(home_path.join(".steam/steam"));
        roots.push(home_path.join(".steam/root"));
        roots.push(home_path.join(".steam/debian-installation"));
    }
    roots
}

pub fn ensure_cef_debug_files(steam_dir: Option<&Path>) {
    for r in steam_roots(steam_dir) {
        if r.is_dir() {
            let marker = r.join(".cef-enable-remote-debugging");
            if !marker.exists() {
                let _ = fs::write(marker, b"");
            }
        }
    }
}

pub fn unlock_package_dir(steam_dir: &Path) -> Result<(), String> {
    let pkg_dir = steam_dir.join("package");
    fs::set_permissions(pkg_dir, fs::Permissions::from_mode(0o755)).map_err(|e| e.to_string())
}

pub fn enable_steam_64(steam_dir: Option<&Path>) {
    for r in steam_roots(steam_dir) {
        if r.is_dir() {
            let marker = r.join(".steam-enable-steamrt64-client");
            if !marker.exists() {
                let _ = fs::write(marker, b"");
            }
            let _ = fs::remove_file(r.join(".steam-disable-steamrt64-client"));
        }
    }
}

pub fn disable_steam_64(steam_dir: Option<&Path>) {
    for r in steam_roots(steam_dir) {
        if r.is_dir() {
            let marker = r.join(".steam-disable-steamrt64-client");
            if !marker.exists() {
                let _ = fs::write(marker, b"");
            }
            let _ = fs::remove_file(r.join(".steam-enable-steamrt64-client"));
        }
    }
}

pub fn clear_locks() {
    let home = env::var("HOME").unwrap_or_default();
    let state_dir = PathBuf::from(home).join(".local/state/slsteam-moon");
    if let Ok(rd) = fs::read_dir(&state_dir) {
        for entry in rd.flatten() {
            if let Some(name) = entry.file_name().to_str() {
                if name.starts_with("safe_mode") {
                    let _ = fs::remove_file(entry.path());
                }
            }
        }
    }
    let _ = fs::remove_file(state_dir.join("safe_mode"));
    let _ = fs::remove_file(state_dir.join("safe_mode.user"));
    let _ = fs::write(state_dir.join("boot_fail_count"), b"0\n");
}

pub fn clear_app_cache(steam_dir: Option<&Path>) {
    for r in steam_roots(steam_dir) {
        if !r.as_os_str().is_empty() {
            let _ = fs::remove_file(r.join("appcache/packageinfo.vdf"));
        }
    }
}

/// Resolve the canonical XDG state path for SLSsteam's log file:
/// `${XDG_STATE_HOME:-$HOME/.local/state}/SLSsteam/SLSsteam.log`.
/// Per the XDG Base Directory Specification, `xdg_state_home` is honoured
/// only when it is an absolute path (starts with `/`).
pub fn resolve_slsteam_log_path(
    xdg_state_home: Option<&str>,
    home: Option<&str>,
) -> Option<PathBuf> {
    if let Some(xdg) = xdg_state_home {
        if xdg.starts_with('/') {
            return Some(PathBuf::from(xdg).join("SLSsteam").join("SLSsteam.log"));
        }
    }
    if let Some(h) = home {
        if !h.is_empty() {
            return Some(
                PathBuf::from(h)
                    .join(".local/state/SLSsteam")
                    .join("SLSsteam.log"),
            );
        }
    }
    None
}

/// Candidate paths for reading SLSsteam's log: the canonical XDG state path
/// first, followed by the legacy `~/.SLSsteam.log` fallback for pre-upgrade
/// sessions that have not restarted Steam yet.
pub fn slsteam_log_candidates(home_override: &str) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let (xdg_opt, home_opt) = if home_override.is_empty() {
        (env::var("XDG_STATE_HOME").ok(), env::var("HOME").ok())
    } else {
        (None, Some(home_override.to_string()))
    };
    if let Some(primary) = resolve_slsteam_log_path(xdg_opt.as_deref(), home_opt.as_deref()) {
        out.push(primary);
    }
    if let Some(h) = home_opt {
        if !h.is_empty() {
            let legacy = PathBuf::from(h).join(".SLSsteam.log");
            if !out.contains(&legacy) {
                out.push(legacy);
            }
        }
    }
    out
}

pub fn read_slsteam_log(home_override: &str) -> Option<String> {
    for path in slsteam_log_candidates(home_override) {
        if let Ok(content) = fs::read_to_string(&path) {
            return Some(content);
        }
    }
    None
}

pub fn check_slsteam_log_failure(home: &str) -> (bool, String) {
    let Some(content) = read_slsteam_log(home) else {
        return (false, String::new());
    };
    if content.is_empty() {
        return (false, String::new());
    }

    let mut start_idx: Option<usize> = None;
    for marker in ["buildid: SLSsteam.so", "SLSsteam loading in steam"] {
        if let Some(idx) = content.rfind(marker) {
            if start_idx.map_or(true, |cur| idx > cur) {
                start_idx = Some(idx);
            }
        }
    }
    let tail = match start_idx {
        Some(idx) => &content[idx..],
        None => &content,
    };

    let failures = [
        (
            "Failed to find all patterns",
            "Failed to find all patterns! Aborting...",
        ),
        (
            "Failed to find steam exports",
            "Failed to find steam exports",
        ),
        ("Failed to parse VFTables", "Failed to parse VFTables"),
    ];
    for (needle, reason) in failures {
        if tail.contains(needle) {
            return (true, reason.into());
        }
    }
    (false, String::new())
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn detect_elf_class_works() {
        let dir = tempdir().unwrap();
        let f32 = dir.path().join("bin32");
        let f64 = dir.path().join("bin64");
        let bad = dir.path().join("txt");
        fs::write(&f32, b"\x7fELF\x01\x01\x01\x00").unwrap();
        fs::write(&f64, b"\x7fELF\x02\x01\x01\x00").unwrap();
        fs::write(&bad, b"hello world").unwrap();
        assert_eq!(detect_elf_class(&f32).unwrap(), 32);
        assert_eq!(detect_elf_class(&f64).unwrap(), 64);
        assert!(detect_elf_class(&bad).is_err());
    }

    #[test]
    fn clean_blocking_steam_cfg_preserves_other_lines_and_removes_empty() {
        let dir = tempdir().unwrap();
        let cfg = dir.path().join("steam.cfg");
        fs::write(
            &cfg,
            "BootStrapperInhibitAll=enable\nBootStrapperForceSelfUpdate=disable\n",
        )
        .unwrap();
        assert!(has_blocking_steam_cfg(dir.path()));
        assert!(clean_blocking_steam_cfg(dir.path()).unwrap());
        assert!(!cfg.exists());

        fs::write(&cfg, "BootStrapperInhibitAll=enable\nCustomKey=1\n").unwrap();
        assert!(clean_blocking_steam_cfg(dir.path()).unwrap());
        assert_eq!(fs::read_to_string(&cfg).unwrap(), "CustomKey=1\n");
    }

    #[test]
    fn resolve_slsteam_log_path_follows_xdg_spec() {
        assert_eq!(
            resolve_slsteam_log_path(None, Some("/home/tester")),
            Some(PathBuf::from(
                "/home/tester/.local/state/SLSsteam/SLSsteam.log"
            ))
        );
        assert_eq!(
            resolve_slsteam_log_path(Some(""), Some("/home/tester")),
            Some(PathBuf::from(
                "/home/tester/.local/state/SLSsteam/SLSsteam.log"
            ))
        );
        assert_eq!(
            resolve_slsteam_log_path(Some("relative/state"), Some("/home/tester")),
            Some(PathBuf::from(
                "/home/tester/.local/state/SLSsteam/SLSsteam.log"
            ))
        );
        assert_eq!(
            resolve_slsteam_log_path(Some("/tmp/xdg-state"), Some("/home/tester")),
            Some(PathBuf::from("/tmp/xdg-state/SLSsteam/SLSsteam.log"))
        );
        assert_eq!(resolve_slsteam_log_path(None, None), None);
    }

    #[test]
    fn check_slsteam_log_failure_uses_latest_boot_only() {
        let dir = tempdir().unwrap();
        let state_dir = dir.path().join(".local/state/SLSsteam");
        fs::create_dir_all(&state_dir).unwrap();
        let log = state_dir.join("SLSsteam.log");
        fs::write(
            &log,
            "buildid: SLSsteam.so old\nFailed to find all patterns\nbuildid: SLSsteam.so new\nAll hooks OK\n",
        )
        .unwrap();
        assert_eq!(
            check_slsteam_log_failure(dir.path().to_str().unwrap()).0,
            false
        );

        fs::write(
            &log,
            "buildid: SLSsteam.so new\nFailed to find all patterns\n",
        )
        .unwrap();
        let (failed, reason) = check_slsteam_log_failure(dir.path().to_str().unwrap());
        assert!(failed);
        assert!(reason.contains("patterns"));
    }

    #[test]
    fn check_slsteam_log_failure_prefers_xdg_over_legacy_fallback() {
        let dir = tempdir().unwrap();
        let legacy = dir.path().join(".SLSsteam.log");
        fs::write(
            &legacy,
            "buildid: SLSsteam.so old\nFailed to find all patterns\n",
        )
        .unwrap();
        assert!(check_slsteam_log_failure(dir.path().to_str().unwrap()).0);

        let state_dir = dir.path().join(".local/state/SLSsteam");
        fs::create_dir_all(&state_dir).unwrap();
        fs::write(
            state_dir.join("SLSsteam.log"),
            "buildid: SLSsteam.so new\nAll hooks OK\n",
        )
        .unwrap();
        assert!(!check_slsteam_log_failure(dir.path().to_str().unwrap()).0);
    }
}
