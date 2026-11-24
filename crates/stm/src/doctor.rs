use crate::{cheevo, sandbox, steam, ui, wrapper};
use regex::Regex;
use std::env;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};

pub fn run_doctor() -> usize {
    ui::header("System Diagnostics & Health Check");
    let mut issues = 0usize;
    let home = env::var("HOME").unwrap_or_default();
    let home_path = PathBuf::from(&home);

    if sandbox::is_isolated_env() {
        let mode = if sandbox::is_sandboxed() {
            "Sandboxed (Twinverse / bwrap)"
        } else {
            "Isolated HOME override"
        };
        ui::pass(&format!(
            "{}Sandbox Isolation:{} {} (HOME: {}{}{})",
            ui::BOLD,
            ui::RESET,
            mode,
            ui::SKY,
            home_path.display(),
            ui::RESET
        ));
    }

    let sdir = match steam::find_steam_dir() {
        Ok(dir) => {
            ui::pass(&format!(
                "{}Steam Root Directory:{} {}{}{}",
                ui::BOLD,
                ui::RESET,
                ui::SKY,
                dir.display(),
                ui::RESET
            ));
            Some(dir)
        }
        Err(_) => {
            ui::fail("Steam root directory could not be located!");
            issues += 1;
            None
        }
    };

    let mut cef_found = false;
    if let Some(ref sd) = sdir {
        let test_file = sd.join("package/.stm_test_write");
        if fs::write(&test_file, b"").is_ok() {
            let _ = fs::remove_file(&test_file);
            ui::pass(&format!(
                "{}Package Directory:{} Writable (updates permitted)",
                ui::BOLD,
                ui::RESET
            ));
        } else {
            ui::warn(&format!(
                "{}Package Directory:{} Read-only (locked by Steam.cfg/rollback)",
                ui::BOLD,
                ui::RESET
            ));
            println!(
                "        {}→ Run 'stm fix' to unlock package folder.{}",
                ui::SUBTEXT,
                ui::RESET
            );
            issues += 1;
        }

        if steam::has_blocking_steam_cfg(sd) {
            ui::warn(&format!(
                "{}Steam Client Updates:{} Inhibited by steam.cfg (may cause SteamOS updater error 40)",
                ui::BOLD,
                ui::RESET
            ));
            println!(
                "        {}→ Run 'stm fix' to remove update inhibitors.{}",
                ui::SUBTEXT,
                ui::RESET
            );
            issues += 1;
        } else {
            ui::pass(&format!(
                "{}Steam.cfg:{} Clean (no update inhibitors)",
                ui::BOLD,
                ui::RESET
            ));
        }

        for cand in [
            sd.clone(),
            home_path.join(".steam/steam"),
            home_path.join(".steam/debian-installation"),
        ] {
            if cand.join(".cef-enable-remote-debugging").exists() {
                cef_found = true;
                break;
            }
        }
        if cef_found {
            ui::pass(&format!(
                "{}CEF Remote Debugging:{} Marker present (.cef-enable-remote-debugging)",
                ui::BOLD,
                ui::RESET
            ));
        } else {
            ui::warn(&format!(
                "{}CEF Remote Debugging:{} Marker MISSING",
                ui::BOLD,
                ui::RESET
            ));
            println!(
                "        {}→ Lumen cannot inject until this marker exists. Run 'stm fix'.{}",
                ui::SUBTEXT,
                ui::RESET
            );
            issues += 1;
        }
    }

    if steam::is_steam_running() {
        if !steam::is_steam_web_helper_running() {
            ui::info(&format!(
                "{}CEF Remote Debugger:{} steamwebhelper initializing / not running (port probe skipped)",
                ui::BOLD,
                ui::RESET
            ));
        } else {
            let (is_open, port) = steam::check_cef_port();
            if is_open {
                ui::pass(&format!(
                    "{}CEF Debug Port ({port}):{} OPEN & Responding (CDP Active)",
                    ui::BOLD,
                    ui::RESET
                ));
            } else if cef_found {
                ui::warn(&format!(
                    "{}CEF Debug Port ({port}):{} Not responding yet (restart Steam via 'stm launch' to bind)",
                    ui::BOLD,
                    ui::RESET
                ));
                println!(
                    "        {}→ Steam was launched before CEF debugging was active or is still starting. Restart Steam.{}",
                    ui::SUBTEXT,
                    ui::RESET
                );
            } else {
                ui::warn(&format!(
                    "{}CEF Debug Port ({port}):{} CLOSED or blocked",
                    ui::BOLD,
                    ui::RESET
                ));
                issues += 1;
            }
        }
    } else {
        ui::info(&format!(
            "{}Steam Process:{} Not running (CEF port probe skipped)",
            ui::BOLD,
            ui::RESET
        ));
    }

    let target_arch = steam::detect_steam_arch(sdir.as_deref());

    let audit = home_path.join(".local/share/SLSsteam/SLSsteam.so");
    if audit.is_file() {
        match steam::detect_elf_class(&audit) {
            Ok(arch) => {
                if (target_arch == "x86_64" && arch == 32) || (target_arch == "i686" && arch == 64)
                {
                    ui::warn(&format!(
                        "{}SLSsteam Hook:{} Architecture mismatch (ELF {arch}-bit on {target_arch} Steam)",
                        ui::BOLD,
                        ui::RESET
                    ));
                    println!(
                        "        {}→ Run 'stm fix' to install the matching {target_arch} architecture.{}",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                    issues += 1;
                } else {
                    ui::pass(&format!(
                        "{}SLSsteam Hook:{} Installed (ELF {arch}-bit)",
                        ui::BOLD,
                        ui::RESET
                    ));
                }
            }
            Err(_) => {
                ui::warn(&format!(
                    "{}SLSsteam Hook:{} Installed but ELF class unknown",
                    ui::BOLD,
                    ui::RESET
                ));
            }
        }
    } else {
        ui::warn(&format!(
            "{}SLSsteam Hook:{} Not installed",
            ui::BOLD,
            ui::RESET
        ));
    }

    let (failed, reason) = steam::check_slsteam_log_failure(&home);
    if failed {
        ui::warn(&format!(
            "{}SLSsteam Runtime Log:{} Hook aborted on last launch ({reason})",
            ui::BOLD,
            ui::RESET
        ));
        println!(
            "        {}→ Run 'stm install' to rebuild/redeploy matching hooks and refresh patterns.{}",
            ui::SUBTEXT,
            ui::RESET
        );
        issues += 1;
    }

    for pr in [
        home_path.join(".local/share/SLSsteam/pattern-refresh"),
        home_path.join(".local/share/SLSsteam/bin/pattern-refresh"),
    ] {
        if let Ok(meta) = fs::metadata(&pr) {
            if meta.permissions().mode() & 0o111 != 0 {
                ui::pass(&format!(
                    "{}Binary Pattern Refresh:{} Present (auto-resolves updated Steam signatures)",
                    ui::BOLD,
                    ui::RESET
                ));
                break;
            }
        }
    }

    if home_path
        .join(".local/state/slsteam-moon/safe_mode")
        .exists()
    {
        ui::warn(&format!(
            "{}SLSsteam Safe Mode:{} Active (hooks disabled due to boot latch!)",
            ui::BOLD,
            ui::RESET
        ));
        println!(
            "        {}→ Run 'stm fix' to clear safe mode latch.{}",
            ui::SUBTEXT,
            ui::RESET
        );
        issues += 1;
    }

    let cr_so = home_path.join(".local/share/CloudRedirect/cloud_redirect.so");
    if cr_so.is_file() {
        match steam::detect_elf_class(&cr_so) {
            Ok(arch) => {
                if (target_arch == "x86_64" && arch == 32) || (target_arch == "i686" && arch == 64)
                {
                    ui::warn(&format!(
                        "{}CloudRedirect Hook:{} Architecture mismatch (ELF {arch}-bit on {target_arch} Steam - Cloud Saves hidden!)",
                        ui::BOLD,
                        ui::RESET
                    ));
                    println!(
                        "        {}→ Run 'stm fix' to install the matching {target_arch} CloudRedirect hook.{}",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                    issues += 1;
                } else {
                    ui::pass(&format!(
                        "{}CloudRedirect Hook:{} Installed (ELF {arch}-bit cloud sync)",
                        ui::BOLD,
                        ui::RESET
                    ));
                }
            }
            Err(_) => {
                ui::pass(&format!(
                    "{}CloudRedirect Hook:{} Installed",
                    ui::BOLD,
                    ui::RESET
                ));
            }
        }
    } else {
        ui::info(&format!(
            "{}CloudRedirect Hook:{} Not installed",
            ui::BOLD,
            ui::RESET
        ));
    }

    let lumen_bin = home_path.join(".local/share/Lumen/lumen");
    if fs::metadata(&lumen_bin)
        .map(|m| m.permissions().mode() & 0o111 != 0)
        .unwrap_or(false)
    {
        ui::pass(&format!(
            "{}Lumen Runtime:{} Present & Executable",
            ui::BOLD,
            ui::RESET
        ));
    } else {
        ui::warn(&format!(
            "{}Lumen Runtime:{} Missing or not executable",
            ui::BOLD,
            ui::RESET
        ));
        issues += 1;
    }

    if home_path
        .join(".local/share/Lumen/luatools/plugin.json")
        .exists()
    {
        ui::pass(&format!(
            "{}LuaTools Plugin:{} Present",
            ui::BOLD,
            ui::RESET
        ));
    } else {
        ui::warn(&format!(
            "{}LuaTools Plugin:{} Missing (~/.local/share/Lumen/luatools)",
            ui::BOLD,
            ui::RESET
        ));
        issues += 1;
    }

    let wrapper_bin = wrapper::get_wrapper_path();
    if fs::metadata(&wrapper_bin)
        .map(|m| m.permissions().mode() & 0o111 != 0)
        .unwrap_or(false)
    {
        ui::pass(&format!(
            "{}Universal Launcher:{} Installed at {}{}{}",
            ui::BOLD,
            ui::RESET,
            ui::SKY,
            wrapper_bin.display(),
            ui::RESET
        ));
    } else {
        ui::warn(&format!(
            "{}Universal Launcher:{} Not deployed in ~/.local/bin/steam",
            ui::BOLD,
            ui::RESET
        ));
        issues += 1;
    }

    if wrapper::is_local_bin_in_path() {
        ui::pass(&format!(
            "{}PATH Precedence:{} {} is present in $PATH",
            ui::BOLD,
            ui::RESET,
            wrapper::get_local_bin_dir().display()
        ));
    } else {
        ui::warn(&format!(
            "{}PATH Precedence:{} {} is NOT in your $PATH!",
            ui::BOLD,
            ui::RESET,
            wrapper::get_local_bin_dir().display()
        ));
        println!(
            "        {}→ Add 'export PATH=\"$HOME/.local/bin:$PATH\"' to your ~/.bashrc or ~/.zshrc{}",
            ui::SUBTEXT,
            ui::RESET
        );
    }

    let mut cfg_paths = vec![home_path.join(".config/SLSsteam/config.yaml")];
    if let Ok(xdg) = env::var("XDG_CONFIG_HOME") {
        if !xdg.is_empty() {
            cfg_paths.push(PathBuf::from(xdg).join("SLSsteam/config.yaml"));
        }
    }
    let re_play = Regex::new(r"(?mi)^[ \t]*PlayNotOwnedGames[ \t]*:[ \t]*(yes|true|1)").unwrap();
    let re_wl = Regex::new(r"(?mi)^[ \t]*UseWhitelist[ \t]*:[ \t]*(yes|true|1)").unwrap();

    let mut found_cfg = false;
    let mut play_enabled = false;
    let mut whitelist_enabled = false;
    for cp in cfg_paths {
        if let Ok(data) = fs::read_to_string(&cp) {
            found_cfg = true;
            if re_play.is_match(&data) {
                play_enabled = true;
            }
            if re_wl.is_match(&data) {
                whitelist_enabled = true;
            }
        }
    }

    if !found_cfg {
        ui::warn(&format!(
            "{}SLSsteam Config:{} Missing (~/.config/SLSsteam/config.yaml)",
            ui::BOLD,
            ui::RESET
        ));
        issues += 1;
    } else if play_enabled {
        ui::pass(&format!(
            "{}Gaming Mode (GamepadUI):{} PlayNotOwnedGames enabled (Play button active)",
            ui::BOLD,
            ui::RESET
        ));
    } else {
        ui::warn(&format!(
            "{}Gaming Mode (GamepadUI):{} PlayNotOwnedGames NOT enabled! (Purchase appears instead of Play)",
            ui::BOLD,
            ui::RESET
        ));
        println!(
            "        {}→ Run 'stm fix' to enable PlayNotOwnedGames in SLSsteam config.{}",
            ui::SUBTEXT,
            ui::RESET
        );
        issues += 1;
    }

    if whitelist_enabled {
        ui::warn(&format!(
            "{}SLSsteam Whitelist:{} Enabled (unwhitelisted games will show 'Purchase')",
            ui::BOLD,
            ui::RESET
        ));
        println!(
            "        {}→ Run 'stm fix' to disable whitelist and unlock all games.{}",
            ui::SUBTEXT,
            ui::RESET
        );
        issues += 1;
    }

    if let Ok(s) = fs::read_to_string(home_path.join(".local/share/Lumen/lua/slsconfig.lua")) {
        let re_play_false =
            Regex::new(r#"(?s)\{\s*key\s*=\s*"PlayNotOwnedGames"[^}]*default\s*=\s*false"#)
                .unwrap();
        if re_play_false.is_match(&s) {
            ui::warn(&format!(
                "{}Lumen SLSConfig:{} PlayNotOwnedGames defaults to false (may revert Play button)",
                ui::BOLD,
                ui::RESET
            ));
            println!(
                "        {}→ Run 'stm fix' to patch Lumen slsconfig schema.{}",
                ui::SUBTEXT,
                ui::RESET
            );
            issues += 1;
        }
    }

    if home_path.join(".config/environment.d/60-stm.conf").exists() {
        ui::pass(&format!(
            "{}Session Environment:{} ~/.config/environment.d/60-stm.conf present (Gamescope/systemd support)",
            ui::BOLD,
            ui::RESET
        ));
    } else {
        ui::warn(&format!(
            "{}Session Environment:{} 60-stm.conf missing (Gaming Mode sessions may bypass ~/.local/bin)",
            ui::BOLD,
            ui::RESET
        ));
        println!(
            "        {}→ Run 'stm fix' to deploy session environment dropin.{}",
            ui::SUBTEXT,
            ui::RESET
        );
        issues += 1;
    }

    if Path::new("/usr/lib/steamos/steam-launcher").exists() {
        if home_path
            .join(".config/systemd/user/steam-launcher.service.d/60-stm.conf")
            .exists()
        {
            ui::pass(&format!(
                "{}SteamOS Launcher Override:{} Active (prevents Gaming Mode bypass)",
                ui::BOLD,
                ui::RESET
            ));
        } else {
            ui::warn(&format!(
                "{}SteamOS Launcher Override:{} Missing (~/.config/systemd/user/steam-launcher.service.d/60-stm.conf)",
                ui::BOLD,
                ui::RESET
            ));
            println!(
                "        {}→ Run 'stm fix' to ensure SteamOS Gaming Mode uses stm.{}",
                ui::SUBTEXT,
                ui::RESET
            );
            issues += 1;
        }
    }

    if !sandbox::is_isolated_env() {
        let decky_present = [
            home_path.join("homebrew/services/PluginLoader"),
            home_path.join(".local/share/decky-loader"),
        ]
        .iter()
        .any(|p| p.exists());
        if decky_present {
            let marker_found = [
                home_path.join(".local/share/SLSsteam/.decky_present"),
                home_path.join(".local/share/Lumen/.decky_present"),
            ]
            .iter()
            .any(|p| p.exists());
            if marker_found {
                ui::pass(&format!(
                    "{}Decky Coexistence:{} Configured (.decky_present active)",
                    ui::BOLD,
                    ui::RESET
                ));
            } else {
                ui::warn(&format!(
                    "{}Decky Coexistence:{} Marker missing (run 'stm fix' to configure)",
                    ui::BOLD,
                    ui::RESET
                ));
                issues += 1;
            }
        }
    }

    let lib_inject = home_path.join(".local/share/SLSsteam/library-inject.so");
    if lib_inject.is_file() && steam::detect_elf_class(&lib_inject).ok() == Some(64) {
        if let Ok(data) = fs::read(&lib_inject) {
            if data
                .windows(b"/usr/lib32".len())
                .any(|w| w == b"/usr/lib32")
            {
                ui::warn(&format!(
                    "{}Library Inject Hook:{} 64-bit binary references /usr/lib32 (may crash child desktop processes)",
                    ui::BOLD,
                    ui::RESET
                ));
                issues += 1;
            }
        }
    }

    if let Ok(arch) = steam::detect_elf_class(&audit) {
        if let Some(ref sd) = sdir {
            if arch == 64 {
                if sd.join(".steam-disable-steamrt64-client").exists() {
                    ui::warn(&format!(
                        "{}Architecture Alignment:{} 64-bit hooks installed but Steam 64-bit is disabled (.steam-disable-steamrt64-client)!",
                        ui::BOLD,
                        ui::RESET
                    ));
                    println!(
                        "        {}→ Run 'stm fix' to align Steam runtime with 64-bit hooks.{}",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                    issues += 1;
                } else {
                    ui::pass(&format!(
                        "{}Architecture Alignment:{} 64-bit hooks aligned with 64-bit Steam client runtime",
                        ui::BOLD,
                        ui::RESET
                    ));
                }
            } else if arch == 32 {
                if sd.join(".steam-enable-steamrt64-client").exists() {
                    ui::warn(&format!(
                        "{}Architecture Alignment:{} 32-bit hooks installed but Steam 64-bit is enabled (.steam-enable-steamrt64-client)!",
                        ui::BOLD,
                        ui::RESET
                    ));
                    println!(
                        "        {}→ Run 'stm fix' to align Steam runtime with 32-bit hooks.{}",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                    issues += 1;
                } else {
                    ui::pass(&format!(
                        "{}Architecture Alignment:{} 32-bit hooks aligned with 32-bit Steam client runtime",
                        ui::BOLD,
                        ui::RESET
                    ));
                }
            }
        }
    }

    if let Some(ref sd) = sdir {
        if let Ok(app_ids) = cheevo::find_installed_app_ids(sd) {
            if !app_ids.is_empty() {
                let stats_dir = sd.join("appcache/stats");
                let missing = app_ids
                    .iter()
                    .filter(|id| {
                        !stats_dir
                            .join(format!("UserGameStatsSchema_{id}.bin"))
                            .exists()
                    })
                    .count();
                if missing > 0 {
                    ui::info(&format!(
                        "{}Achievement Schemas:{} {missing} of {} installed game(s) missing local schema (run 'stm cheevo' to generate)",
                        ui::BOLD,
                        ui::RESET,
                        app_ids.len()
                    ));
                } else {
                    ui::pass(&format!(
                        "{}Achievement Schemas:{} Up-to-date across installed library ({} games)",
                        ui::BOLD,
                        ui::RESET,
                        app_ids.len()
                    ));
                }
            }
        }
    }

    ui::footer();

    if issues == 0 {
        println!(
            " {}✔{}  {}{}All diagnostic checks passed! Your Steam installation is healthy.{}\n",
            ui::GREEN,
            ui::RESET,
            ui::BOLD,
            ui::GREEN,
            ui::RESET
        );
    } else {
        println!(
            " {}!{}  {}Doctor detected {issues} potential issue(s). Run 'stm fix' to auto-repair.{}\n",
            ui::YELLOW,
            ui::RESET,
            ui::YELLOW,
            ui::RESET
        );
    }
    issues
}
