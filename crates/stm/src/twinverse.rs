use crate::{sandbox, ui};
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

#[derive(Debug, Clone)]
pub struct TwinverseInstance {
    pub index: u32,
    pub home_path: PathBuf,
}

/// Locate Twinverse's data directory containing `home_1`, `home_2`, ...
/// Honors an explicit `--dir` override, `$XDG_DATA_HOME/twinverse`,
/// `$HOME/.local/share/twinverse`, and Flatpak's Twinverse data directory.
pub fn resolve_twinverse_data_dir(explicit: Option<&Path>) -> PathBuf {
    if let Some(dir) = explicit {
        return dir.to_path_buf();
    }
    if let Ok(xdg) = env::var("XDG_DATA_HOME") {
        if !xdg.is_empty() && xdg.starts_with('/') {
            let cand = PathBuf::from(xdg).join("twinverse");
            if cand.is_dir() {
                return cand;
            }
        }
    }
    let home = sandbox::passwd_home_dir()
        .or_else(|| env::var("HOME").ok().map(PathBuf::from))
        .unwrap_or_default();
    let native = home.join(".local/share/twinverse");
    if native.is_dir() {
        return native;
    }
    // Check Flatpak data dir if Twinverse is installed via Flatpak.
    let flatpak_root = home.join(".var/app");
    if let Ok(entries) = fs::read_dir(&flatpak_root) {
        for entry in entries.flatten() {
            let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
            if name.contains("twinverse") {
                let cand = entry.path().join("data/twinverse");
                if cand.is_dir() {
                    return cand;
                }
            }
        }
    }
    native
}

/// Discover all existing `home_<N>` directories inside `data_dir`, sorted by index.
pub fn discover_instances(data_dir: &Path) -> Vec<TwinverseInstance> {
    let mut instances = Vec::new();
    let Ok(entries) = fs::read_dir(data_dir) else {
        return instances;
    };
    for entry in entries.flatten() {
        if !entry.file_type().map(|ft| ft.is_dir()).unwrap_or(false) {
            continue;
        }
        let name = entry.file_name();
        let Some(name_str) = name.to_str() else {
            continue;
        };
        if let Some(rest) = name_str.strip_prefix("home_") {
            if let Ok(idx) = rest.parse::<u32>() {
                if idx > 0 {
                    instances.push(TwinverseInstance {
                        index: idx,
                        home_path: entry.path(),
                    });
                }
            }
        }
    }
    instances.sort_by_key(|inst| inst.index);
    instances
}

/// Resolve target instances from user selector (`None` / `"all"` -> all discovered,
/// or a numeric index like `"1"` -> `home_1`, creating the directory when `create_missing`).
pub fn select_instances(
    data_dir: &Path,
    selector: Option<&str>,
    create_missing: bool,
) -> Result<Vec<TwinverseInstance>, String> {
    match selector {
        None | Some("all") => {
            let found = discover_instances(data_dir);
            if found.is_empty() {
                return Err(format!(
                    "No Twinverse instance homes (home_1, home_2, ...) found in {}. \
                     Specify an instance number (e.g. 'stm twinverse install 1') or pass --dir <path>.",
                    data_dir.display()
                ));
            }
            Ok(found)
        }
        Some(raw) => {
            let idx: u32 = raw.parse().map_err(|_| {
                format!("Invalid Twinverse instance '{raw}' (expected a positive number or 'all')")
            })?;
            if idx == 0 {
                return Err("Twinverse instance numbers start at 1 (home_1)".into());
            }
            let home_path = data_dir.join(format!("home_{idx}"));
            if !home_path.is_dir() {
                if create_missing {
                    fs::create_dir_all(&home_path).map_err(|e| {
                        format!(
                            "Failed to create Twinverse instance home {}: {e}",
                            home_path.display()
                        )
                    })?;
                } else {
                    return Err(format!(
                        "Twinverse instance home does not exist: {}",
                        home_path.display()
                    ));
                }
            }
            Ok(vec![TwinverseInstance {
                index: idx,
                home_path,
            }])
        }
    }
}

fn instance_is_running(home_path: &Path) -> bool {
    let canon_inst = sandbox::canonical_path_string(home_path);
    let Ok(self_mi) = fs::read_to_string("/proc/self/mountinfo") else {
        return false;
    };
    let Some(target_key) = sandbox::mount_key_from_mountinfo(&self_mi, &canon_inst) else {
        return false;
    };
    let pw_canon = sandbox::passwd_home_dir()
        .map(|p| sandbox::canonical_path_string(&p))
        .unwrap_or_default();

    let Ok(entries) = fs::read_dir("/proc") else {
        return false;
    };
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(name_str) = name.to_str() else {
            continue;
        };
        let Ok(pid) = name_str.parse::<u32>() else {
            continue;
        };
        let Ok(comm) = fs::read_to_string(format!("/proc/{pid}/comm")) else {
            continue;
        };
        let comm = comm.trim_end_matches(&['\n', '\r'][..]);
        if comm != "steam" && comm != "steamwebhelper" {
            continue;
        }
        let Ok(mi) = fs::read_to_string(format!("/proc/{pid}/mountinfo")) else {
            continue;
        };
        if !pw_canon.is_empty()
            && sandbox::mount_key_from_mountinfo(&mi, &pw_canon).as_deref()
                == Some(target_key.as_str())
        {
            return true;
        }
    }
    false
}

/// Run the current `stm` executable isolated inside `instance.home_path` so all XDG paths,
/// runtime dirs, locks, and process queries stay strictly scoped to that Twinverse home.
pub fn run_stm_in_instance(
    instance: &TwinverseInstance,
    stm_args: &[String],
) -> Result<(), String> {
    let exe = env::current_exe().map_err(|e| format!("could not locate stm binary: {e}"))?;
    let home = &instance.home_path;

    let status = Command::new(&exe)
        .args(stm_args)
        .env("HOME", home)
        .env("XDG_CONFIG_HOME", home.join(".config"))
        .env("XDG_DATA_HOME", home.join(".local/share"))
        .env("XDG_CACHE_HOME", home.join(".cache"))
        .env("XDG_STATE_HOME", home.join(".local/state"))
        .env("STM_SANDBOX", "1")
        .env("SLSSTEAM_RUNTIME_DIR", home.join(".cache/SLSsteam"))
        .env("LUMEN_RUNTIME_DIR", home.join(".cache/lumen-private"))
        .status()
        .map_err(|e| format!("failed to run stm for home_{}: {e}", instance.index))?;

    if !status.success() {
        return Err(format!(
            "stm {:?} failed for Twinverse instance {} (exit {:?})",
            stm_args,
            instance.index,
            status.code()
        ));
    }
    Ok(())
}

pub fn print_twinverse_help() {
    ui::header("Twinverse Multi-Instance Sandbox Integration");
    println!("   Deploy and manage isolated SLSsteam, CloudRedirect, Lumen & LuaTools");
    println!("   inside Twinverse bubblewrap sandboxes without affecting the host.\n");
    println!(" {}USAGE{}", ui::BOLD, ui::RESET);
    println!(
        "   {}stm twinverse{} <action> [instance|all] [flags]\n",
        ui::CYAN,
        ui::RESET
    );
    println!(" {}ACTIONS{}", ui::BOLD, ui::RESET);
    for (name, desc) in [
        (
            "status",
            "Inspect all Twinverse instance homes (home_1, home_2, ...)",
        ),
        (
            "install",
            "Deploy SLSsteam, CloudRedirect, Lumen & wrapper into instance(s)",
        ),
        (
            "fix",
            "Repair permissions, configs & CEF flags inside instance(s)",
        ),
        (
            "doctor",
            "Run diagnostic checks against Twinverse instance(s)",
        ),
        (
            "purge",
            "Remove hooks & restore vanilla Steam inside instance(s)",
        ),
    ] {
        println!(
            "   {}{:<10}{} {}{}{}",
            ui::CYAN,
            name,
            ui::RESET,
            ui::SUBTEXT,
            desc,
            ui::RESET
        );
    }
    println!("\n {}FLAGS{}", ui::BOLD, ui::RESET);
    println!("   {}--dir <path>{}     Override Twinverse data directory (default: ~/.local/share/twinverse)", ui::CYAN, ui::RESET);
    println!(
        "   {}--64 / --32{}      Force target architecture during install",
        ui::CYAN,
        ui::RESET
    );
    println!(
        "   {}--edge / --stable{} Select release channel during install\n",
        ui::CYAN,
        ui::RESET
    );
    println!(" {}EXAMPLES{}", ui::BOLD, ui::RESET);
    println!("   {}$ stm twinverse status{}", ui::MUTED, ui::RESET);
    println!("   {}$ stm twinverse install all{}", ui::MUTED, ui::RESET);
    println!("   {}$ stm twinverse install 1{}", ui::MUTED, ui::RESET);
    println!("   {}$ stm twinverse fix all{}\n", ui::MUTED, ui::RESET);
}

pub fn show_status(data_dir: &Path) {
    ui::header("Twinverse Sandbox Status");
    ui::row("Twinverse Data Dir", &data_dir.display().to_string());

    let instances = discover_instances(data_dir);
    if instances.is_empty() {
        ui::row(
            "Instances",
            "None found (launch Twinverse once or run 'stm twinverse install 1')",
        );
        ui::footer();
        return;
    }

    for inst in &instances {
        let h = &inst.home_path;
        let has_steam = h.join(".local/share/Steam").is_dir();
        let has_sls = h.join(".local/share/SLSsteam/SLSsteam.so").is_file();
        let has_cr = h
            .join(".local/share/CloudRedirect/cloud_redirect.so")
            .is_file();
        let has_lumen = h.join(".local/share/Lumen/lumen").is_file();
        let has_wrapper = h.join(".local/bin/steam").is_file();
        let running = instance_is_running(h);

        let badge = |ok: bool, label: &str| {
            if ok {
                format!("{}✔{label}{}", ui::GREEN, ui::RESET)
            } else {
                format!("{}·{label}{}", ui::MUTED, ui::RESET)
            }
        };
        let state = if running {
            format!("{}RUNNING{}", ui::CYAN, ui::RESET)
        } else {
            format!("{}stopped{}", ui::SUBTEXT, ui::RESET)
        };

        let summary = format!(
            "[{}] {} {} {} {} {}  ({})",
            state,
            badge(has_steam, "Steam"),
            badge(has_sls, "SLSsteam"),
            badge(has_cr, "CloudRedirect"),
            badge(has_lumen, "Lumen"),
            badge(has_wrapper, "Wrapper"),
            h.display()
        );
        ui::row(
            &format!("Instance {} (home_{})", inst.index, inst.index),
            &summary,
        );
    }

    ui::footer();
}

pub fn run_command(args: &[String]) -> Result<(), String> {
    if args.is_empty() || matches!(args[0].as_str(), "help" | "--help" | "-h") {
        print_twinverse_help();
        return Ok(());
    }

    let action = args[0].as_str();
    let mut custom_dir: Option<PathBuf> = None;
    let mut selector: Option<String> = None;
    let mut passthrough_flags: Vec<String> = Vec::new();

    let mut i = 1;
    while i < args.len() {
        let a = &args[i];
        if a == "--dir" && i + 1 < args.len() {
            custom_dir = Some(PathBuf::from(&args[i + 1]));
            i += 2;
            continue;
        }
        if let Some(val) = a.strip_prefix("--dir=") {
            custom_dir = Some(PathBuf::from(val));
            i += 1;
            continue;
        }
        if a.starts_with('-') {
            passthrough_flags.push(a.clone());
        } else if selector.is_none() {
            selector = Some(a.clone());
        } else {
            passthrough_flags.push(a.clone());
        }
        i += 1;
    }

    let data_dir = resolve_twinverse_data_dir(custom_dir.as_deref());

    match action {
        "status" | "list" => {
            show_status(&data_dir);
            Ok(())
        }
        "install" | "fix" | "repair" | "doctor" | "purge" => {
            let create_missing = action == "install";
            let instances = select_instances(&data_dir, selector.as_deref(), create_missing)?;
            let mut stm_args = vec![action.to_string()];
            stm_args.extend(passthrough_flags);

            for inst in &instances {
                ui::info(&format!(
                    "=== Twinverse Instance {} ({}) ===",
                    inst.index,
                    inst.home_path.display()
                ));
                run_stm_in_instance(inst, &stm_args)?;
            }
            Ok(())
        }
        other => Err(format!(
            "Unknown twinverse action '{other}'. Use: status, install, fix, doctor, purge"
        )),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn discovers_and_sorts_twinverse_homes() {
        let dir = tempdir().unwrap();
        fs::create_dir(dir.path().join("home_2")).unwrap();
        fs::create_dir(dir.path().join("home_1")).unwrap();
        fs::create_dir(dir.path().join("home_10")).unwrap();
        fs::create_dir(dir.path().join("not_a_home")).unwrap();
        fs::create_dir(dir.path().join("home_0")).unwrap();

        let found = discover_instances(dir.path());
        let indices: Vec<u32> = found.iter().map(|i| i.index).collect();
        assert_eq!(indices, vec![1, 2, 10]);
    }

    #[test]
    fn select_instances_creates_missing_when_requested() {
        let dir = tempdir().unwrap();
        let selected = select_instances(dir.path(), Some("3"), true).unwrap();
        assert_eq!(selected.len(), 1);
        assert_eq!(selected[0].index, 3);
        assert!(dir.path().join("home_3").is_dir());
    }
}
