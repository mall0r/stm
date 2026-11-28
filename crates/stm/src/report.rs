use crate::{config, sandbox, steam, ui};
use chrono::Utc;
use regex::Regex;
use sha2::{Digest, Sha256};
use std::env;
use std::fs::{self, File};
use std::io::{self, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

pub fn generate_report(version: &str) -> String {
    let mut sb = String::new();
    sb.push_str("# stm Diagnostic & Troubleshooting Report\n");
    sb.push_str(&format!("Generated: {}\n", Utc::now().to_rfc3339()));
    sb.push_str(&format!("stm Version: v{version}\n\n"));

    sb.push_str("## 1. Environment & Operating System\n");
    sb.push_str(&format!(
        "- OS / Arch: {} / {}\n",
        env::consts::OS,
        env::consts::ARCH
    ));
    let pretty = get_os_pretty_name();
    if !pretty.is_empty() {
        sb.push_str(&format!("- Distribution: {pretty}\n"));
    }
    let kernel = get_kernel_version();
    if !kernel.is_empty() {
        sb.push_str(&format!("- Kernel: {kernel}\n"));
    }
    sb.push_str(&format!(
        "- Desktop / Session: {} (Type: {})\n",
        get_env_default("XDG_CURRENT_DESKTOP", "unknown"),
        get_env_default("XDG_SESSION_TYPE", "unknown")
    ));
    sb.push_str(&format!(
        "- Display / Wayland: {} / {}\n",
        get_env_default("DISPLAY", "none"),
        get_env_default("WAYLAND_DISPLAY", "none")
    ));
    if sandbox::is_isolated_env() {
        sb.push_str(&format!(
            "- Sandbox / Isolation: Active (sandboxed={}, overridden_home={}, HOME={})\n",
            sandbox::is_sandboxed(),
            sandbox::is_overridden_home(),
            get_env_default("HOME", "unknown")
        ));
    }
    sb.push_str(&format!(
        "- Active Release Channel: {}\n\n",
        config::get_active_channel()
    ));

    sb.push_str("## 2. Steam Installation & State\n");
    match steam::find_steam_dir() {
        Err(_) => sb.push_str("- Steam Directory: NOT FOUND\n"),
        Ok(sdir) => {
            sb.push_str(&format!("- Steam Directory: {}\n", sdir.display()));
            sb.push_str(&format!(
                "- Active Client Runtime: {}\n",
                steam::detect_active_steam_arch()
            ));
            let (is_open, port) = steam::check_cef_port();
            if is_open {
                sb.push_str(&format!("- CEF Debug Port: {port} (OPEN & Responding)\n"));
            } else {
                sb.push_str(&format!(
                    "- CEF Debug Port: {port} (Closed / Not Responding)\n"
                ));
            }
            let pids = get_steam_pids();
            if !pids.is_empty() {
                sb.push_str(&format!("- Running Steam PIDs: {}\n", pids.join(", ")));
            } else {
                sb.push_str("- Steam Process: Not currently running\n");
            }
        }
    }
    sb.push('\n');

    sb.push_str("## 3. Installed Components & Hooks\n");
    let home = env::var("HOME").unwrap_or_default();
    if !home.is_empty() {
        let hp = PathBuf::from(&home);
        inspect_file_entry(
            &mut sb,
            "SLSsteam Hook",
            &hp.join(".local/share/SLSsteam/SLSsteam.so"),
        );
        inspect_file_entry(
            &mut sb,
            "CloudRedirect Hook",
            &hp.join(".local/share/CloudRedirect/cloud_redirect.so"),
        );
        inspect_file_entry(
            &mut sb,
            "Lumen Sidecar",
            &hp.join(".local/share/Lumen/lumen"),
        );
        inspect_file_entry(
            &mut sb,
            "SLSsteam Shim Path",
            &hp.join(".local/share/SLSsteam/path/steam"),
        );
        inspect_file_entry(&mut sb, "Universal Launcher", &hp.join(".local/bin/steam"));

        let cfg_path = hp.join(".config/SLSsteam/config.yaml");
        if let Ok(meta) = fs::metadata(&cfg_path) {
            if !meta.is_dir() {
                sb.push_str(&format!(
                    "- SLSsteam Config: {} (present, {} bytes)\n",
                    cfg_path.display(),
                    meta.len()
                ));
            }
        } else {
            sb.push_str("- SLSsteam Config: Missing (~/.config/SLSsteam/config.yaml)\n");
        }

        let cr_cfg = hp.join(".config/CloudRedirect/config.json");
        if let Ok(meta) = fs::metadata(&cr_cfg) {
            if !meta.is_dir() {
                sb.push_str(&format!(
                    "- CloudRedirect Config: {} (present, {} bytes)\n",
                    cr_cfg.display(),
                    meta.len()
                ));
            }
        } else {
            sb.push_str("- CloudRedirect Config: Missing (~/.config/CloudRedirect/config.json)\n");
        }
    }
    sb.push('\n');

    sb.push_str("## 4. Sanitized Hook Log (Tail)\n");
    let log_tail = get_sanitized_log_tail(60);
    if !log_tail.is_empty() {
        sb.push_str("```\n");
        sb.push_str(&log_tail);
        sb.push_str("\n```\n");
    } else {
        let expected = steam::slsteam_log_candidates("")
            .into_iter()
            .next()
            .map(|p| p.display().to_string())
            .unwrap_or_else(|| "~/.local/state/SLSsteam/SLSsteam.log".to_string());
        sb.push_str(&format!("*(No {expected} found or log is empty)*\n"));
    }
    sb
}

pub fn sanitize_log_text(text: &str) -> String {
    let re_hex32 = Regex::new(r"\b[a-fA-F0-9]{32}\b").unwrap();
    let re_email = Regex::new(r"[a-zA-Z0-9._%+-]+@[a-zA-Z0-9.-]+\.[a-zA-Z]{2,}").unwrap();
    let re_steam_id = Regex::new(r"\[U:1:[0-9]+\]").unwrap();

    let clean = re_hex32.replace_all(text, "[REDACTED_32HEX]");
    let clean = re_email.replace_all(&clean, "[REDACTED_EMAIL]");
    let clean = re_steam_id.replace_all(&clean, "[U:1:REDACTED]");
    clean.into_owned()
}

pub fn get_sanitized_log_tail(max_lines: usize) -> String {
    let Some(data) = steam::read_slsteam_log("") else {
        return String::new();
    };
    let lines: Vec<&str> = data.split('\n').collect();
    let start = lines.len().saturating_sub(max_lines);
    let selected = lines[start..].join("\n");
    sanitize_log_text(&selected)
}

pub fn print_recent_logs(lines: usize) {
    ui::header(&format!("Recent SLSsteam Logs (Last {lines} Lines)"));
    let tail = get_sanitized_log_tail(lines);
    if tail.is_empty() {
        let expected = steam::slsteam_log_candidates("")
            .into_iter()
            .next()
            .map(|p| p.display().to_string())
            .unwrap_or_else(|| "~/.local/state/SLSsteam/SLSsteam.log".to_string());
        ui::info(&format!("No SLSsteam log file found at {expected}."));
    } else {
        println!("{tail}");
    }
    ui::footer();
}

pub fn save_report(report_content: &str, out_path: &str) -> Result<(), String> {
    let target = if out_path.is_empty() {
        "stm-report.txt"
    } else {
        out_path
    };
    fs::write(target, report_content).map_err(|e| e.to_string())
}

pub fn copy_to_clipboard(content: &str) -> Result<(), String> {
    let tools: &[(&str, &[&str])] = &[
        ("wl-copy", &[]),
        ("xclip", &["-selection", "clipboard"]),
        ("xsel", &["--clipboard", "--input"]),
    ];
    for (bin, args) in tools {
        if let Ok(mut child) = Command::new(bin)
            .args(*args)
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            if let Some(mut stdin) = child.stdin.take() {
                let _ = stdin.write_all(content.as_bytes());
            }
            if child.wait().map(|s| s.success()).unwrap_or(false) {
                return Ok(());
            }
        }
    }
    Err("no clipboard utility found (install wl-clipboard, xclip, or xsel)".into())
}

fn inspect_file_entry(sb: &mut String, label: &str, path: &Path) {
    let Ok(meta) = fs::symlink_metadata(path) else {
        sb.push_str(&format!("- {label}: Not found ({})\n", path.display()));
        return;
    };
    if meta.file_type().is_symlink() {
        let target = fs::read_link(path)
            .map(|p| p.display().to_string())
            .unwrap_or_default();
        sb.push_str(&format!(
            "- {label}: SYMLINK -> {target} (Perm: {:04o})\n",
            meta.permissions().mode() & 0o7777
        ));
        return;
    }
    let hash = compute_file_sha256_prefix(path, 12);
    let elf_desc = steam::detect_elf_class(path)
        .map(|c| format!(" [ELF {c}-bit]"))
        .unwrap_or_default();
    sb.push_str(&format!(
        "- {label}: {} (Size: {} bytes, Perm: {:04o}, SHA: {hash}{elf_desc})\n",
        path.display(),
        meta.len(),
        meta.permissions().mode() & 0o7777
    ));
}

fn compute_file_sha256_prefix(path: &Path, length: usize) -> String {
    let Ok(mut f) = File::open(path) else {
        return "unknown".into();
    };
    let mut hasher = Sha256::new();
    if io::copy(&mut f, &mut hasher).is_err() {
        return "unknown".into();
    }
    let full = hex::encode(hasher.finalize());
    full.chars().take(length).collect()
}

fn get_os_pretty_name() -> String {
    let Ok(data) = fs::read_to_string("/etc/os-release") else {
        return String::new();
    };
    for line in data.lines() {
        if let Some(val) = line.strip_prefix("PRETTY_NAME=") {
            return val.trim_matches(|c| c == '"' || c == '\'').to_string();
        }
    }
    String::new()
}

fn get_kernel_version() -> String {
    Command::new("uname")
        .arg("-r")
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
        .unwrap_or_default()
}

fn get_env_default(key: &str, fallback: &str) -> String {
    env::var(key)
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| fallback.into())
}

fn get_steam_pids() -> Vec<String> {
    sandbox::find_pids_in_home(Some("steam"), None)
        .into_iter()
        .map(|p| p.to_string())
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn sanitize_log_redacts_secrets() {
        let input = "key=0123456789abcdef0123456789abcdef user=test@example.com id=[U:1:12345678]";
        let out = sanitize_log_text(input);
        assert!(out.contains("[REDACTED_32HEX]"));
        assert!(out.contains("[REDACTED_EMAIL]"));
        assert!(out.contains("[U:1:REDACTED]"));
        assert!(!out.contains("test@example.com"));
        assert!(!out.contains("12345678"));
    }
}
