use crate::{config, sandbox, steam, ui, wrapper};
use std::env;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

pub fn do_purge() -> Result<(), String> {
    ui::header("Stock Steam Restoration (Purge)");

    ui::info("Terminating running Steam and Lumen instances...");
    steam::kill_steam();

    let home = env::var("HOME").unwrap_or_default();
    let home_path = PathBuf::from(&home);

    let w_path = wrapper::get_wrapper_path();
    let bin_dir = wrapper::get_local_bin_dir();
    let mut launcher_files = vec![
        w_path,
        bin_dir.join("steam-jupiter"),
        bin_dir.join("bazzite-steam"),
    ];
    if sandbox::is_isolated_env() {
        launcher_files.push(bin_dir.join("stm"));
    }
    for f in launcher_files {
        if fs::symlink_metadata(&f).is_ok() {
            ui::info(&format!("Removing launcher/alias: {}", f.display()));
            let _ = fs::remove_file(&f);
        }
    }

    let env_conf = home_path.join(".config/environment.d/60-stm.conf");
    if env_conf.exists() {
        ui::info(&format!(
            "Removing environment drop-in: {}",
            env_conf.display()
        ));
        let _ = fs::remove_file(&env_conf);
    }

    let steamos_dropin =
        home_path.join(".config/systemd/user/steam-launcher.service.d/60-stm.conf");
    if steamos_dropin.exists() {
        ui::info(&format!(
            "Removing SteamOS launcher drop-in: {}",
            steamos_dropin.display()
        ));
        let _ = fs::remove_file(&steamos_dropin);
        if let Some(parent) = steamos_dropin.parent() {
            let _ = fs::remove_dir(parent);
        }
    }

    for df in [
        home_path.join(".local/share/applications/steam.desktop"),
        home_path.join(".config/autostart/steam.desktop"),
        home_path.join("Desktop/steam.desktop"),
    ] {
        if let Ok(data) = fs::read_to_string(&df) {
            if data.contains("stm managed")
                || data.contains(".local/bin/steam")
                || data.contains("SLSsteam")
            {
                ui::info(&format!("Removing desktop entry: {}", df.display()));
                let _ = fs::remove_file(&df);
                if let Some(parent) = df.parent() {
                    let _ = Command::new("update-desktop-database").arg(parent).status();
                }
            }
        }
    }

    if wrapper::is_systemd_running() {
        let _ = Command::new("systemctl")
            .args([
                "--user",
                "disable",
                "--now",
                "slsteam-desktop-guardian.timer",
                "slsteam-desktop-guardian.path",
                "slsteam-desktop-guardian.service",
            ])
            .status();
    }
    let user_unit_dir = home_path.join(".config/systemd/user");
    for u in [
        "slsteam-desktop-guardian.service",
        "slsteam-desktop-guardian.path",
        "slsteam-desktop-guardian.timer",
    ] {
        let _ = fs::remove_file(user_unit_dir.join(u));
    }
    if wrapper::is_systemd_running() {
        let _ = Command::new("systemctl")
            .args(["--user", "daemon-reload"])
            .status();
    }

    for d in [
        home_path.join(".local/share/SLSsteam"),
        home_path.join(".local/share/Lumen"),
        home_path.join(".local/share/CloudRedirect"),
        home_path.join(".local/state/slsteam-moon"),
        home_path.join(".config/SLSsteam"),
        home_path.join(".config/CloudRedirect"),
        home_path.join(".cache/SLSsteam"),
        home_path.join(".cache/lumen-private"),
    ] {
        if d.exists() {
            ui::info(&format!("Deleting {}", d.display()));
            let _ = fs::remove_dir_all(&d);
        }
    }

    if let Ok(sdir) = steam::find_steam_dir() {
        ui::info("Restoring permissions on Steam package folder...");
        let _ = steam::unlock_package_dir(&sdir);

        for cfg in ["Steam.cfg", "steam.cfg"] {
            let cfg_path = sdir.join(cfg);
            if cfg_path.exists() {
                ui::info(&format!("Removing update-blocker {}", cfg_path.display()));
                let _ = fs::remove_file(&cfg_path);
            }
        }

        for r in [
            home_path.join(".steam/steam"),
            home_path.join(".local/share/Steam"),
        ] {
            let _ = fs::remove_file(r.join("Steam.cfg"));
            let _ = fs::remove_file(r.join("steam.cfg"));
            let _ = fs::remove_file(r.join(".cef-enable-remote-debugging"));
            let _ = fs::remove_file(r.join(".steam-enable-steamrt64-client"));
        }
    }

    if let Ok(real_steam) = steam::find_real_steam_binary("") {
        ui::info(&format!(
            "Distro Steam binary found: {}",
            real_steam.display()
        ));
    }

    let mut state = config::load_state();
    state.active_arch = "unmanaged".into();
    let _ = config::save_state(&state);

    ui::footer();

    println!(
        " {}✔{}  {}{}Stock Steam successfully restored!{}",
        ui::GREEN,
        ui::RESET,
        ui::BOLD,
        ui::GREEN,
        ui::RESET
    );
    println!(
        "    {}All shims, sidecars, and environment modifications have been removed.{}\n",
        ui::SUBTEXT,
        ui::RESET
    );
    Ok(())
}
