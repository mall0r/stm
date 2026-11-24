use std::env;
use std::fs;
use std::path::Path;
use std::process::{self, Command, Stdio};

use stm::{
    cheevo, completion, config, credits, doctor, install, launchhook, proton, purge, report, steam,
    twinverse, ui, updater, wrapper,
};

pub const VERSION: &str = "2.0.0";

fn print_help() {
    ui::print_banner(VERSION);
    println!(" {}USAGE{}", ui::BOLD, ui::RESET);
    println!(
        "   {}stm{} {}<command>{} {}[flags]{}\n",
        ui::CYAN,
        ui::RESET,
        ui::MAUVE,
        ui::RESET,
        ui::SUBTEXT,
        ui::RESET
    );

    println!(" {}COMMANDS{}", ui::BOLD, ui::RESET);
    let commands: &[(&str, &str)] = &[
        (
            "doctor",
            "Run diagnostic checks on Steam, CEF debug port & ELF architecture",
        ),
        (
            "install",
            "Auto-detect architecture & deploy SLSsteam, CloudRedirect, Lumen",
        ),
        (
            "twinverse",
            "Manage isolated SLSsteam/Lumen/CloudRedirect in Twinverse sandboxes",
        ),
        (
            "channel",
            "View or switch release channel (stable vs edge/bleeding)",
        ),
        (
            "cheevo",
            "Generate achievement schemas & stats (powered by SLS-AH by niwia)",
        ),
        (
            "proton",
            "Proton auto-fix: WINEDLLOVERRIDES & UE4/5 shipping redirects",
        ),
        (
            "report",
            "Generate diagnostic support bundle for troubleshooting",
        ),
        ("logs", "View sanitized recent SLSsteam hooks log tail"),
        ("update", "Check for and install stm binary updates"),
        (
            "fix",
            "Auto-repair permissions, clear lockouts & restore CEF debug flags",
        ),
        (
            "status",
            "Display active architecture, snapshot status & launcher state",
        ),
        (
            "launch",
            "Launch Steam via managed universal wrapper (starts Lumen sidecar)",
        ),
        (
            "snapshot",
            "Create an instant backup snapshot of current hooks and configs",
        ),
        ("rollback", "Restore previous working snapshot in 1 second"),
        (
            "purge",
            "Completely remove all hooks, shims & restore vanilla stock Steam",
        ),
        (
            "completion",
            "Generate shell completion script (bash, zsh, fish)",
        ),
        (
            "credits",
            "Display upstream authors, research projects & community testers",
        ),
        (
            "version",
            "Display stm CLI version and curated manifest metadata",
        ),
        ("help", "Show this help screen"),
    ];

    for (name, desc) in commands {
        println!(
            "   {}{:<12}{} {}{}{}",
            ui::CYAN,
            name,
            ui::RESET,
            ui::SUBTEXT,
            desc,
            ui::RESET
        );
    }

    println!("\n {}EXAMPLES{}", ui::BOLD, ui::RESET);
    println!(
        "   {}$ stm doctor{}             {}# Inspect current environment health{}",
        ui::MUTED,
        ui::RESET,
        ui::SUBTEXT,
        ui::RESET
    );
    println!(
        "   {}$ stm install{}            {}# Auto-detect architecture & setup everything{}",
        ui::MUTED,
        ui::RESET,
        ui::SUBTEXT,
        ui::RESET
    );
    println!(
        "   {}$ stm twinverse install{}  {}# Deploy isolated hooks into all Twinverse instances{}",
        ui::MUTED,
        ui::RESET,
        ui::SUBTEXT,
        ui::RESET
    );
    println!(
        "   {}$ stm launch{}             {}# Start Steam with Lumen & hooks active{}",
        ui::MUTED,
        ui::RESET,
        ui::SUBTEXT,
        ui::RESET
    );
    println!("   {}$ stm rollback{}           {}# Revert to previous snapshot if anything goes wrong{}\n", ui::MUTED, ui::RESET, ui::SUBTEXT, ui::RESET);
}

fn print_version() {
    ui::print_banner(VERSION);
    let ch = config::get_active_channel();
    if let Some(m) = config::fetch_latest_manifest(Some(&ch)) {
        let ch_label = if ch == "edge" || ch == "bleeding" {
            format!("{}edge (bleeding-edge){}", ui::MAUVE, ui::RESET)
        } else {
            format!("{}stable{}", ui::GREEN, ui::RESET)
        };
        println!(
            "   {}Curated Manifest:{} {} (schema v{}, channel: {}, updated {})\n",
            ui::BOLD,
            ui::RESET,
            m.name,
            m.schema_version,
            ch_label,
            m.updated_at
        );
    }
}

fn show_status() {
    ui::header("Steam Tool Manager Status");
    let ch = config::get_active_channel();
    if ch == "edge" || ch == "bleeding" {
        ui::row(
            "Release Channel",
            &format!("{}edge{} (bleeding-edge updates)", ui::MAUVE, ui::RESET),
        );
    } else {
        ui::row(
            "Release Channel",
            &format!("{}stable{}", ui::GREEN, ui::RESET),
        );
    }

    if let Some(repo_dir) = config::find_local_repo_dir() {
        ui::row(
            "Local Repository",
            &format!(
                "{}{}{} (unified local components)",
                ui::SKY,
                repo_dir.display(),
                ui::RESET
            ),
        );
    }

    let state = config::load_state();
    if state.active_arch.is_empty() || state.active_arch == "unmanaged" {
        ui::row("Status", "Not Installed (Stock Steam or Unmanaged)");
    } else {
        ui::row(
            "Architecture",
            &format!(
                "{}{}{} (installed {})",
                ui::GREEN,
                state.active_arch,
                ui::RESET,
                state.installed_at
            ),
        );
    }

    let latest_snap = config::get_snapshot_dir().join("latest");
    if latest_snap.is_dir() {
        let real = fs::canonicalize(&latest_snap).unwrap_or(latest_snap);
        let base = real
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("latest");
        ui::row("Latest Snapshot", base);
    } else {
        ui::row("Latest Snapshot", "None");
    }

    let w_path = wrapper::get_wrapper_path();
    if w_path.exists() {
        ui::row(
            "Universal Wrapper",
            &format!("{}Active{} ({})", ui::GREEN, ui::RESET, w_path.display()),
        );
    } else {
        ui::row(
            "Universal Wrapper",
            &format!("{}Not Deployed{}", ui::YELLOW, ui::RESET),
        );
    }

    if wrapper::is_local_bin_in_path() {
        ui::row(
            "PATH Precedence",
            &format!("{}OK{} (~/.local/bin is in $PATH)", ui::GREEN, ui::RESET),
        );
    } else {
        ui::row(
            "PATH Precedence",
            &format!(
                "{}WARNING{} (~/.local/bin missing from $PATH)",
                ui::YELLOW,
                ui::RESET
            ),
        );
    }

    ui::footer();
    println!(
        "  {}Run 'stm doctor' for detailed diagnostic health checks.{}\n",
        ui::SUBTEXT,
        ui::RESET
    );
}

fn main() {
    let raw_args: Vec<String> = env::args().collect();
    if raw_args.len() < 2 {
        print_help();
        process::exit(0);
    }

    let cmd = raw_args[1].as_str();
    let args = &raw_args[2..];

    match cmd {
        "doctor" | "doc" | "check" => {
            if doctor::run_doctor() > 0 {
                process::exit(1);
            }
        }
        "fix" | "repair" => {
            ui::header("System Repair & Self-Healing");
            ui::info("Unlocking package folders, clearing locks and ensuring CEF flags...");
            if let Err(err) = install::fix_environment() {
                ui::fail(&format!("Error during repair: {err}"));
                process::exit(1);
            }
            ui::footer();
            ui::pass("Environment repaired successfully! Run 'stm doctor' to verify.");
            println!();
        }
        "channel" | "ch" => {
            if args.is_empty() {
                let ch = config::get_active_channel();
                ui::header("Release Channel");
                if ch == "edge" || ch == "bleeding" {
                    ui::row(
                        "Active Channel",
                        &format!("{}edge{} (bleeding-edge)", ui::MAUVE, ui::RESET),
                    );
                    println!(
                        "\n  {}To switch to stable: stm channel stable{}\n",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                } else {
                    ui::row(
                        "Active Channel",
                        &format!("{}stable{}", ui::GREEN, ui::RESET),
                    );
                    println!(
                        "\n  {}To switch to bleeding-edge: stm channel edge{}\n",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                }
                ui::footer();
            } else {
                let target_ch = args[0].to_lowercase();
                if target_ch == "edge" || target_ch == "bleeding" {
                    if let Err(err) = config::set_active_channel("edge") {
                        ui::fail(&format!("Failed to set channel: {err}"));
                        process::exit(1);
                    }
                    ui::pass(&format!(
                        "Switched to {}edge{} (bleeding-edge) channel!",
                        ui::MAUVE,
                        ui::RESET
                    ));
                    println!("     {}Run 'stm install' or 'stm update' to apply the latest edge components.{}\n", ui::SUBTEXT, ui::RESET);
                } else if target_ch == "stable" {
                    if let Err(err) = config::set_active_channel("stable") {
                        ui::fail(&format!("Failed to set channel: {err}"));
                        process::exit(1);
                    }
                    ui::pass(&format!(
                        "Switched to {}stable{} channel!",
                        ui::GREEN,
                        ui::RESET
                    ));
                    println!(
                        "     {}Run 'stm install' to align with stable curated components.{}\n",
                        ui::SUBTEXT,
                        ui::RESET
                    );
                } else {
                    ui::fail(&format!(
                        "Unknown channel '{}'. Choose 'stable' or 'edge'.",
                        args[0]
                    ));
                    process::exit(1);
                }
            }
        }
        "install" => {
            let mut force_arch = "";
            for a in args {
                match a.as_str() {
                    "--64" | "64" | "x86_64" => force_arch = "x86_64",
                    "--32" | "32" | "i686" => force_arch = "i686",
                    "--edge" | "-e" | "edge" | "--bleeding" | "bleeding" => {
                        let _ = config::set_active_channel("edge");
                    }
                    "--stable" | "stable" => {
                        let _ = config::set_active_channel("stable");
                    }
                    _ => {}
                }
            }
            if let Err(err) = install::install(force_arch, Some(VERSION)) {
                ui::fail(&format!("Install failed: {err}"));
                process::exit(1);
            }
            ui::pass("Steam environment configured and ready!");
            println!("     {}You can now launch Steam via 'stm launch' or from your application menu.{}\n", ui::SUBTEXT, ui::RESET);
            credits::print_credits();
        }
        "twinverse" | "tv" => {
            if let Err(err) = twinverse::run_command(args) {
                ui::fail(&err);
                process::exit(1);
            }
        }
        "update" | "upgrade" => {
            for a in args {
                if matches!(
                    a.as_str(),
                    "--edge" | "-e" | "edge" | "--bleeding" | "bleeding"
                ) {
                    let _ = config::set_active_channel("edge");
                } else if matches!(a.as_str(), "--stable" | "stable") {
                    let _ = config::set_active_channel("stable");
                }
            }
            if updater::run_update_command(VERSION).is_err() {
                process::exit(1);
            }
            let _ = install::fix_environment();
        }
        "status" => show_status(),
        "snapshot" | "backup" => {
            ui::header("Creating Safety Snapshot");
            match install::create_snapshot() {
                Ok(id) => {
                    ui::footer();
                    ui::pass(&format!("Snapshot created: {}{id}{}", ui::BOLD, ui::RESET));
                    println!();
                }
                Err(err) => {
                    ui::fail(&format!("Failed to create snapshot: {err}"));
                    process::exit(1);
                }
            }
        }
        "rollback" | "restore" => {
            ui::header("Snapshot Rollback");
            ui::info("Restoring previous hooks, sidecars, and configs...");
            if let Err(err) = install::rollback() {
                ui::fail(&format!("Rollback failed: {err}"));
                process::exit(1);
            }
            ui::footer();
            ui::pass("Successfully restored previous working snapshot!");
            println!();
        }
        "launch" => {
            let w_path = wrapper::get_wrapper_path();
            if !w_path.exists() {
                let _ = wrapper::deploy_user_launcher();
            }
            let status = Command::new(&w_path)
                .env_remove("_STM_WRAPPER_ACTIVE")
                .args(args)
                .stdin(Stdio::inherit())
                .stdout(Stdio::inherit())
                .stderr(Stdio::inherit())
                .status();
            if !status.map(|s| s.success()).unwrap_or(false) {
                process::exit(1);
            }
        }
        "cheevo" | "achievements" | "achievement" => run_cheevo_command(args),
        "proton" | "wine" => run_proton_command(args),
        "report" | "troubleshoot" | "support" => run_report_command(args),
        "logs" | "log" => run_logs_command(args),
        "completion" | "autocomplete" => run_completion_command(args),
        "credits" | "credit" | "authors" | "thanks" => credits::print_credits(),
        "launch-hook" | "on-launch" => launchhook::run_launch_hook(),
        "purge" | "uninstall" => {
            if let Err(err) = purge::do_purge() {
                ui::fail(&format!("Purge failed: {err}"));
                process::exit(1);
            }
        }
        "version" | "-v" | "--version" => print_version(),
        "help" | "-h" | "--help" => print_help(),
        _ => {
            ui::fail(&format!("Unknown command: {cmd}"));
            print_help();
            process::exit(1);
        }
    }
}

fn run_cheevo_command(args: &[String]) {
    if !args.is_empty() && (args[0] == "set-key" || args[0] == "key") {
        if args.len() < 2 || args[1].trim().is_empty() {
            ui::fail("Usage: stm cheevo set-key <API_KEY>");
            process::exit(1);
        }
        if let Err(err) = config::set_steam_api_key(args[1].trim()) {
            ui::fail(&format!("Failed to save Steam API key: {err}"));
            process::exit(1);
        }
        ui::pass("Steam Web API key saved successfully!");
        println!(
            "     {}Key persisted in ~/.local/share/stm/state.json{}\n",
            ui::SUBTEXT,
            ui::RESET
        );
        return;
    }

    let mut api_key = config::get_steam_api_key();
    let mut app_id: u32 = 0;
    let mut lang = String::from("english");
    let mut force = false;

    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_str();
        if let Some(v) = a.strip_prefix("--key=") {
            api_key = v.to_string();
        } else if let Some(v) = a.strip_prefix("--api-key=") {
            api_key = v.to_string();
        } else if (a == "--key" || a == "--api-key") && i + 1 < args.len() {
            api_key = args[i + 1].clone();
            i += 1;
        } else if let Some(v) = a.strip_prefix("--lang=") {
            lang = v.to_string();
        } else if a == "--lang" && i + 1 < args.len() {
            lang = args[i + 1].clone();
            i += 1;
        } else if a == "--force" || a == "-f" {
            force = true;
        } else if let Ok(id) = a.parse::<u32>() {
            if id > 0 {
                app_id = id;
            }
        }
        i += 1;
    }

    if api_key.is_empty() {
        ui::header("Steam Achievement Schema Generator");
        ui::warn("A free Steam Web API key is required to query achievement definitions.");
        println!(
            "        {}→ Get your free key at:{} {}https://steamcommunity.com/dev/apikey{}",
            ui::SUBTEXT,
            ui::RESET,
            ui::SKY,
            ui::RESET
        );
        println!(
            "        {}→ Save it using:{} {}stm cheevo set-key <YOUR_API_KEY>{}",
            ui::SUBTEXT,
            ui::RESET,
            ui::BOLD,
            ui::RESET
        );
        println!(
            "        {}→ Or run with:{}   {}stm cheevo --api-key=<KEY>{}\n",
            ui::SUBTEXT,
            ui::RESET,
            ui::BOLD,
            ui::RESET
        );
        process::exit(1);
    }

    let Ok(sdir) = steam::find_steam_dir() else {
        ui::fail("Could not locate Steam installation directory!");
        process::exit(1);
    };

    if app_id > 0 {
        ui::header(&format!("Generating Achievement Schema (AppID {app_id})"));
        ui::info("Using SLS-AH schema generation algorithms (credit: niwia/SLSah)");
        match cheevo::generate_for_app(None, &sdir, &api_key, app_id, &lang, force) {
            Ok(res) => {
                ui::footer();
                if res.skipped {
                    ui::pass(&format!(
                        "AppID {app_id} schema is already up-to-date (use --force to overwrite)"
                    ));
                } else {
                    ui::pass(&format!(
                        "Generated {} achievement(s) for {} ({app_id})",
                        res.achievement_count, res.game_name
                    ));
                    println!("     {}Schema written to appcache/stats/UserGameStatsSchema_{app_id}.bin{}", ui::SUBTEXT, ui::RESET);
                    if res.stats_written_count > 0 {
                        println!(
                            "     {}Created {} user stat tracking file(s){}",
                            ui::SUBTEXT,
                            res.stats_written_count,
                            ui::RESET
                        );
                    }
                }
                println!();
            }
            Err(err) => {
                ui::fail(&format!("Achievement generation failed: {err}"));
                process::exit(1);
            }
        }
    } else {
        ui::header("Batch Generating Achievement Schemas");
        ui::info("Using SLS-AH schema generation algorithms (credit: niwia/SLSah)");
        ui::info("Scanning libraryfolders.vdf for installed games...");
        match cheevo::generate_for_all_installed(None, &sdir, &api_key, &lang, force) {
            Ok(results) => {
                ui::footer();
                let mut generated_count = 0usize;
                let mut skipped_count = 0usize;
                for res in &results {
                    if res.skipped {
                        skipped_count += 1;
                        println!("  ●  AppID {}: already up-to-date", res.app_id);
                    } else {
                        generated_count += 1;
                        println!(
                            "  ✔  {} ({}): {} achievements generated",
                            res.game_name, res.app_id, res.achievement_count
                        );
                    }
                }
                println!();
                ui::pass(&format!(
                    "Processed {} game(s): {generated_count} generated, {skipped_count} up-to-date",
                    results.len()
                ));
                println!(
                    "     {}Restart Steam ('stm launch') to reload achievement caches.{}\n",
                    ui::SUBTEXT,
                    ui::RESET
                );
            }
            Err(err) => {
                ui::fail(&format!("Batch generation failed: {err}"));
                process::exit(1);
            }
        }
    }
}

fn run_proton_command(args: &[String]) {
    if args.is_empty() || matches!(args[0].as_str(), "help" | "--help" | "-h") {
        ui::header("Proton & Wine Launch Subsystem");
        println!("   {}stm proton scan <appid>{}                  Scan game for proxy DLLs & UE4/5 binaries", ui::CYAN, ui::RESET);
        println!("   {}stm proton fix <appid>{}                   Auto-apply WINEDLLOVERRIDES & UE5 shipping redirect", ui::CYAN, ui::RESET);
        println!("   {}stm proton fix-all{}                       Auto-scan & fix ALL installed games across all libraries", ui::CYAN, ui::RESET);
        println!("   {}stm proton exe <appid> [rel-path|--reset]{}   Set or clear custom redirect executable", ui::CYAN, ui::RESET);
        println!("   {}stm proton override <appid> <dll>{}          Add or remove a WINEDLLOVERRIDES entry\n", ui::CYAN, ui::RESET);
        ui::footer();
        return;
    }

    let sub = args[0].to_lowercase();
    let sub_args = &args[1..];

    let Ok(sdir) = steam::find_steam_dir() else {
        ui::fail("Could not locate Steam installation directory.");
        process::exit(1);
    };

    match sub.as_str() {
        "fix-all" => {
            ui::header("Proton Auto-Fix: All Installed Games");
            ui::info("Scanning library folders for installed games...");
            match proton::auto_fix_all_apps(&sdir) {
                Ok((summaries, scanned)) => {
                    if summaries.is_empty() {
                        ui::pass(&format!("Scanned {scanned} installed game(s). All proxy DLLs and executables are already configured!"));
                    } else {
                        for s in &summaries {
                            ui::pass(&format!("AppID {}: {}", s.app_id, s.added.join(", ")));
                        }
                        println!();
                        ui::pass(&format!(
                            "Successfully applied Proton fixes to {} of {scanned} game(s)!",
                            summaries.len()
                        ));
                    }
                    ui::footer();
                }
                Err(err) => {
                    ui::fail(&format!("Failed to scan installed games: {err}"));
                    process::exit(1);
                }
            }
        }
        "scan" | "check" | "inspect" => {
            if sub_args.is_empty() {
                ui::fail("Usage: stm proton scan <appid>");
                process::exit(1);
            }
            let app_id: u32 = sub_args[0].parse().unwrap_or(0);
            if app_id == 0 {
                ui::fail(&format!("Invalid AppID: {}", sub_args[0]));
                process::exit(1);
            }
            let install_dir = match proton::find_game_install_dir(&sdir, app_id) {
                Ok(d) => d,
                Err(err) => {
                    ui::fail(&format!("Failed to locate game install directory: {err}"));
                    process::exit(1);
                }
            };
            ui::header(&format!("Proton Diagnostics: AppID {app_id}"));
            ui::row("Install Dir", &install_dir.to_string_lossy());
            let info = proton::scan_proton_info(&install_dir, "");
            if !info.executables.is_empty() {
                ui::row("Candidate .exes", &info.executables.join(", "));
            }
            if !info.suggested_exe.is_empty() {
                ui::row(
                    "Suggested Executable",
                    &format!(
                        "{}{}{} (UE4/5 shipping binary)",
                        ui::GREEN,
                        info.suggested_exe,
                        ui::RESET
                    ),
                );
            }
            if !info.detected_dlls.is_empty() {
                let stems: Vec<String> = info
                    .detected_dlls
                    .iter()
                    .map(|d| format!("{} ({})", d.name, d.rel_dir))
                    .collect();
                ui::row("Detected Proxy DLLs", &stems.join(", "));
            }
            if !info.missing_overrides.is_empty() {
                ui::row(
                    "Missing Overrides",
                    &format!(
                        "{}{}{}",
                        ui::YELLOW,
                        info.missing_overrides.join(", "),
                        ui::RESET
                    ),
                );
                ui::warn(
                    "Proton loads these DLLs as built-in by default; WINEDLLOVERRIDES required!",
                );
            } else {
                ui::pass("All detected proxy DLLs configured properly.");
            }
            ui::footer();
        }
        "fix" | "autofix" | "repair" => {
            if !sub_args.is_empty() && (sub_args[0] == "--all" || sub_args[0] == "all") {
                run_proton_command(&["fix-all".into()]);
                return;
            }
            if sub_args.is_empty() {
                ui::fail("Usage: stm proton fix <appid> (or 'stm proton fix-all')");
                process::exit(1);
            }
            let app_id: u32 = sub_args[0].parse().unwrap_or(0);
            if app_id == 0 {
                ui::fail(&format!("Invalid AppID: {}", sub_args[0]));
                process::exit(1);
            }
            ui::header(&format!("Applying Proton Fixes: AppID {app_id}"));
            match proton::auto_fix_app(&sdir, app_id) {
                Ok((_, added)) => {
                    if !added.is_empty() {
                        for act in &added {
                            ui::pass(&format!("Applied: {act}"));
                        }
                        println!();
                        ui::pass(&format!(
                            "Successfully configured launch options for AppID {app_id}!"
                        ));
                    } else {
                        ui::pass("Game already properly configured. No changes required.");
                    }
                    ui::footer();
                }
                Err(err) => {
                    ui::fail(&format!("AutoFix failed: {err}"));
                    process::exit(1);
                }
            }
        }
        "exe" | "redirect" => {
            if sub_args.is_empty() {
                ui::fail("Usage: stm proton exe <appid> [rel-exe-path | --reset]");
                process::exit(1);
            }
            let app_id: u32 = sub_args[0].parse().unwrap_or(0);
            if app_id == 0 {
                ui::fail(&format!("Invalid AppID: {}", sub_args[0]));
                process::exit(1);
            }
            let install_dir = match proton::find_game_install_dir(&sdir, app_id) {
                Ok(d) => d,
                Err(err) => {
                    ui::fail(&format!("Failed to locate game install directory: {err}"));
                    process::exit(1);
                }
            };
            let target = if sub_args.len() > 1 && sub_args[1] != "--reset" {
                sub_args[1].as_str()
            } else {
                ""
            };
            let opts = match proton::set_exec_redirect_option(
                "",
                &install_dir.to_string_lossy(),
                target,
            ) {
                Ok(o) => o,
                Err(err) => {
                    ui::fail(&format!("Failed to configure redirect: {err}"));
                    process::exit(1);
                }
            };
            let _ = proton::set_live_launch_options(&sdir, app_id, &opts);
            if target.is_empty() {
                ui::pass(&format!("Cleared executable redirect for AppID {app_id}."));
            } else {
                ui::pass(&format!(
                    "Set executable redirect for AppID {app_id} -> {target}"
                ));
            }
        }
        "override" | "dll" => {
            if sub_args.len() < 2 {
                ui::fail("Usage: stm proton override <appid> <dll-name> [--enable|--disable]");
                process::exit(1);
            }
            let app_id: u32 = sub_args[0].parse().unwrap_or(0);
            if app_id == 0 {
                ui::fail(&format!("Invalid AppID: {}", sub_args[0]));
                process::exit(1);
            }
            let dll = &sub_args[1];
            let enable = !(sub_args.len() > 2
                && matches!(sub_args[2].as_str(), "--disable" | "off" | "disable"));
            let opts = match proton::set_dll_override_option("", dll, enable) {
                Ok(o) => o,
                Err(err) => {
                    ui::fail(&format!("Failed to set DLL override: {err}"));
                    process::exit(1);
                }
            };
            let _ = proton::set_live_launch_options(&sdir, app_id, &opts);
            if enable {
                ui::pass(&format!(
                    "Enabled WINEDLLOVERRIDES for {dll} on AppID {app_id}"
                ));
            } else {
                ui::pass(&format!(
                    "Disabled WINEDLLOVERRIDES for {dll} on AppID {app_id}"
                ));
            }
        }
        _ => {
            ui::fail(&format!("Unknown proton action: {sub}"));
            process::exit(1);
        }
    }
}

fn run_report_command(args: &[String]) {
    let mut out_path = String::from("stm-report.txt");
    let mut copy_to_clip = false;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--copy" | "-c" => copy_to_clip = true,
            "--output" | "-o" => {
                if i + 1 < args.len() {
                    out_path = args[i + 1].clone();
                    i += 1;
                }
            }
            _ => {}
        }
        i += 1;
    }

    ui::header("Generating Troubleshooting Support Bundle");
    ui::info("Gathering system info, hook checksums, CEF port status, and sanitized logs...");

    let rep = report::generate_report(VERSION);
    if let Err(err) = report::save_report(&rep, &out_path) {
        ui::fail(&format!("Failed to save report: {err}"));
        process::exit(1);
    }

    let abs_path = fs::canonicalize(Path::new(&out_path))
        .unwrap_or_else(|_| env::current_dir().unwrap_or_default().join(&out_path));
    ui::pass(&format!(
        "Report saved successfully to: {}{}{}",
        ui::BOLD,
        abs_path.display(),
        ui::RESET
    ));

    if copy_to_clip {
        if let Err(err) = report::copy_to_clipboard(&rep) {
            ui::warn(&format!("Clipboard copy skipped: {err}"));
        } else {
            ui::pass(
                "Diagnostic report copied to clipboard! (Ready to paste on GitHub or Discord)",
            );
        }
    } else {
        println!(
            "     {}Tip: Run 'stm report --copy' to automatically copy to clipboard.{}",
            ui::SUBTEXT,
            ui::RESET
        );
    }
    ui::footer();
}

fn run_logs_command(args: &[String]) {
    let mut lines = 50usize;
    if let Some(first) = args.first() {
        if let Ok(val) = first.parse::<usize>() {
            if val > 0 {
                lines = val;
            }
        }
    }
    report::print_recent_logs(lines);
}

fn run_completion_command(args: &[String]) {
    if args.is_empty() || matches!(args[0].as_str(), "help" | "--help" | "-h") {
        ui::header("Shell Autocompletion Scripts");
        println!(
            "   {}Usage:{} stm completion <bash|zsh|fish>\n",
            ui::BOLD,
            ui::RESET
        );
        println!("   {}Bash:{}", ui::CYAN, ui::RESET);
        println!("     eval \"$(stm completion bash)\"   # Temporary for current session");
        println!("     stm completion bash > ~/.local/share/bash-completion/completions/stm\n");
        println!("   {}Zsh:{}", ui::CYAN, ui::RESET);
        println!("     stm completion zsh > ~/.zfunc/_stm\n");
        println!("   {}Fish:{}", ui::CYAN, ui::RESET);
        println!("     stm completion fish > ~/.config/fish/completions/stm.fish\n");
        ui::footer();
        return;
    }

    match args[0].to_lowercase().as_str() {
        "bash" => print!("{}", completion::gen_bash_completion()),
        "zsh" => print!("{}", completion::gen_zsh_completion()),
        "fish" => print!("{}", completion::gen_fish_completion()),
        other => {
            ui::fail(&format!(
                "Unsupported shell: {other}. Supported: bash, zsh, fish"
            ));
            process::exit(1);
        }
    }
}
