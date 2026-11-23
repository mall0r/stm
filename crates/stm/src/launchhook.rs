use crate::{cheevo, config, install, proton, steam, updater};
use chrono::Utc;
use regex::Regex;
use serde::Serialize;
use std::collections::HashMap;
use std::env;
use std::fs::{self, File};
use std::io::{BufRead, BufReader, Seek, SeekFrom};
use std::os::unix::fs::FileTypeExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

#[derive(Debug, Serialize)]
pub struct NotificationEvent {
    pub version: u32,
    pub created_ms: u64,
    pub title: String,
    pub body: String,
    pub timeout_ms: u64,
}

pub fn send_notification(title: &str, body: &str, timeout_seconds: u64) {
    let timeout = if timeout_seconds == 0 {
        6
    } else {
        timeout_seconds
    };

    let mut cmd = Command::new("notify-send");
    cmd.args([
        "-a",
        "Steam Tool Manager",
        "-i",
        "steam",
        "-t",
        &(timeout * 1000).to_string(),
        title,
        body,
    ]);
    if env::var("DBUS_SESSION_BUS_ADDRESS").is_err() {
        let uid = unsafe { libc::geteuid() };
        let bus_path = format!("/run/user/{uid}/bus");
        if let Ok(meta) = fs::metadata(&bus_path) {
            if meta.file_type().is_socket() {
                cmd.env("DBUS_SESSION_BUS_ADDRESS", format!("unix:path={bus_path}"));
            }
        }
    }
    let _ = cmd.status();

    let home = env::var("HOME").unwrap_or_default();
    if !home.is_empty() {
        let lumen_notif_dir = PathBuf::from(&home).join(".local/share/Lumen/notifications");
        if fs::create_dir_all(&lumen_notif_dir).is_ok() {
            let now_ms = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_millis() as u64;
            let now_nanos = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or_default()
                .as_nanos();
            let evt = NotificationEvent {
                version: 1,
                created_ms: now_ms,
                title: title.to_string(),
                body: body.to_string(),
                timeout_ms: timeout * 1000,
            };
            if let Ok(data) = serde_json::to_vec(&evt) {
                let tmp_path = lumen_notif_dir.join(format!(".tmp_{now_nanos}.json"));
                let final_path = lumen_notif_dir.join(format!("{now_nanos}.json"));
                if fs::write(&tmp_path, data).is_ok() {
                    let _ = fs::rename(&tmp_path, &final_path);
                }
            }
        }
    }
}

pub fn check_and_notify_version(
    current_version: &str,
    custom_manifest: Option<&config::Manifest>,
) {
    let debounce_file = config::get_stm_dir().join(".last_launch_notify");
    if let Ok(meta) = fs::metadata(&debounce_file) {
        if let Ok(modified) = meta.modified() {
            if modified.elapsed().unwrap_or(Duration::from_secs(999)) < Duration::from_secs(20) {
                return;
            }
        }
    }
    if let Some(parent) = debounce_file.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let _ = fs::write(&debounce_file, Utc::now().to_rfc3339());

    let loaded;
    let manifest = match custom_manifest {
        Some(m) => Some(m),
        None => {
            let ch = config::get_active_channel();
            loaded = config::fetch_latest_manifest(Some(&ch));
            loaded.as_ref()
        }
    };

    let (has_update, latest_tag) = updater::check_for_update(current_version, manifest);
    if has_update && !latest_tag.is_empty() {
        send_notification(
            "Steam Tool Manager",
            &format!("Update available! v{latest_tag} is out.\nRun 'stm update' in terminal to apply."),
            8,
        );
    } else {
        send_notification(
            "Steam Tool Manager",
            &format!("v{current_version} (Active)\nYou are on the latest and greatest stm!"),
            5,
        );
    }

    let api_key = config::get_steam_api_key();
    if api_key.is_empty() {
        thread::sleep(Duration::from_secs(1));
        send_notification(
            "Steam Tool Manager",
            "Automatic achievements active!\nRun 'stm cheevo set-key <KEY>' to enable schema sync.",
            6,
        );
    }
}

pub fn sync_cheevo_installed(sdir: &Path, api_key: &str) {
    if sdir.as_os_str().is_empty() || api_key.is_empty() {
        return;
    }
    let _ = cheevo::generate_for_all_installed(None, sdir, api_key, "english", false);
}

pub fn watch_game_launches(sdir: &Path, api_key: &str, stop_flag: Option<Arc<AtomicBool>>) {
    if sdir.as_os_str().is_empty() {
        return;
    }
    let is_stopped = || {
        stop_flag
            .as_ref()
            .map(|f| f.load(Ordering::Relaxed))
            .unwrap_or(false)
    };

    let log_path = sdir.join("logs/content_log.txt");
    let re_app_launch = Regex::new(r"AppID\s+(\d+)\s+state changed\s*:.*Running").unwrap();

    for _ in 0..30 {
        if is_stopped() {
            return;
        }
        if log_path.exists() {
            break;
        }
        thread::sleep(Duration::from_secs(1));
    }

    let Ok(mut file) = File::open(&log_path) else {
        return;
    };
    let _ = file.seek(SeekFrom::End(0));
    let mut reader = BufReader::new(file);
    let mut processed_recently: HashMap<u32, Instant> = HashMap::new();
    let mut line = String::new();

    loop {
        if is_stopped() {
            return;
        }
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) => {
                thread::sleep(Duration::from_millis(100));
                let now = Instant::now();
                processed_recently.retain(|_, t| now.duration_since(*t) <= Duration::from_secs(60));
                if !steam::is_steam_running() {
                    return;
                }
            }
            Ok(_) => {
                if let Some(caps) = re_app_launch.captures(&line) {
                    let _ = install::configure_all_slssteam_configs();
                    if let Ok(app_id) = caps[1].parse::<u32>() {
                        if app_id > 0 {
                            let should_run = processed_recently
                                .get(&app_id)
                                .map(|last| last.elapsed() > Duration::from_secs(10))
                                .unwrap_or(true);
                            if should_run {
                                processed_recently.insert(app_id, Instant::now());
                                if let Ok((_, added)) = proton::auto_fix_app(sdir, app_id) {
                                    if !added.is_empty() {
                                        send_notification(
                                            "Steam Tool Manager",
                                            &format!(
                                                "Proton auto-fix applied for App {app_id}: {}",
                                                added.join(", ")
                                            ),
                                            5,
                                        );
                                    }
                                }
                                if !api_key.is_empty() {
                                    if let Ok(res) = cheevo::generate_for_app(
                                        None, sdir, api_key, app_id, "english", false,
                                    ) {
                                        if res.schema_written && res.achievement_count > 0 {
                                            send_notification(
                                                "Steam Tool Manager",
                                                &format!(
                                                    "Achievements synced for {} ({} achievements)",
                                                    res.game_name, res.achievement_count
                                                ),
                                                5,
                                            );
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            Err(_) => {
                thread::sleep(Duration::from_millis(100));
            }
        }
    }
}

struct LockGuard(PathBuf);

impl Drop for LockGuard {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.0);
    }
}

fn acquire_lock() -> Option<LockGuard> {
    let lock_dir = config::get_stm_dir();
    let _ = fs::create_dir_all(&lock_dir);
    let pid_file = lock_dir.join("launchhook.pid");

    if let Ok(data) = fs::read_to_string(&pid_file) {
        if let Ok(pid) = data.trim().parse::<libc::pid_t>() {
            if pid > 0 {
                let alive = unsafe { libc::kill(pid, 0) } == 0;
                if alive {
                    return None;
                }
            }
        }
    }

    let _ = fs::write(&pid_file, std::process::id().to_string());
    Some(LockGuard(pid_file))
}

pub fn run_launch_hook(current_version: &str) {
    let Some(_guard) = acquire_lock() else {
        return;
    };

    let _ = install::configure_all_slssteam_configs();
    if let Ok(home) = env::var("HOME") {
        if !home.is_empty() {
            install::patch_lumen_sls_config(&PathBuf::from(home).join(".local/share/Lumen"));
        }
    }

    check_and_notify_version(current_version, None);

    let Ok(sdir) = steam::find_steam_dir() else {
        return;
    };

    let api_key = config::get_steam_api_key();
    if !api_key.is_empty() {
        let sdir_clone = sdir.clone();
        let key_clone = api_key.clone();
        thread::spawn(move || sync_cheevo_installed(&sdir_clone, &key_clone));
    }

    watch_game_launches(&sdir, &api_key, None);
}
