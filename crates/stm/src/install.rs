use crate::{assets, config, drive_oauth, sandbox, steam, ui, updater, wrapper};
use chrono::Local;
use config::{Component, Manifest};
use regex::Regex;
use serde::Serialize;
use sha2::{Digest, Sha256};
use std::collections::HashSet;
use std::env;
use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::os::unix::fs::{symlink, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Duration;
use tempfile::tempdir;
use walkdir::WalkDir;
use zip::ZipArchive;

pub fn download_and_verify(url: &str, dest: &Path, expected_sha: &str) -> Result<(), String> {
    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(60))
        .build()
        .map_err(|e| format!("http client error: {e}"))?;
    let mut resp = client
        .get(url)
        .send()
        .map_err(|e| format!("download failed from {url}: {e}"))?;
    if !resp.status().is_success() {
        return Err(format!("server returned status: {}", resp.status()));
    }

    let mut out = File::create(dest)
        .map_err(|e| format!("could not create file {}: {e}", dest.display()))?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 16384];
    loop {
        let n = resp
            .read(&mut buf)
            .map_err(|e| format!("error reading response: {e}"))?;
        if n == 0 {
            break;
        }
        out.write_all(&buf[..n])
            .map_err(|e| format!("error writing data: {e}"))?;
        hasher.update(&buf[..n]);
    }
    drop(out);

    if !expected_sha.is_empty() {
        let computed = hex::encode(hasher.finalize());
        if !computed.eq_ignore_ascii_case(expected_sha) {
            let _ = fs::remove_file(dest);
            return Err(format!(
                "checksum mismatch! Expected {expected_sha}, got {computed}"
            ));
        }
    }
    Ok(())
}

pub fn extract_zip(zip_path: &Path, dest_dir: &Path) -> Result<(), String> {
    let file = File::open(zip_path).map_err(|e| e.to_string())?;
    let mut archive = ZipArchive::new(file).map_err(|e| e.to_string())?;
    fs::create_dir_all(dest_dir).map_err(|e| e.to_string())?;
    let canon_dest = fs::canonicalize(dest_dir).unwrap_or_else(|_| dest_dir.to_path_buf());

    for i in 0..archive.len() {
        let mut entry = archive.by_index(i).map_err(|e| e.to_string())?;
        let Some(rel_path) = entry.enclosed_name().map(|p| p.to_path_buf()) else {
            continue;
        };
        let fpath = canon_dest.join(&rel_path);
        if !fpath.starts_with(&canon_dest) {
            continue;
        }
        if entry.is_dir() {
            let _ = fs::create_dir_all(&fpath);
            continue;
        }
        if let Some(parent) = fpath.parent() {
            fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
        let mut out_file = File::create(&fpath).map_err(|e| e.to_string())?;
        io::copy(&mut entry, &mut out_file).map_err(|e| e.to_string())?;
        drop(out_file);

        let fpath_str = fpath.to_string_lossy();
        if let Some(mode) = entry.unix_mode() {
            let _ = fs::set_permissions(&fpath, fs::Permissions::from_mode(mode));
        }
        if fpath_str.ends_with("lumen")
            || fpath_str.ends_with("steam")
            || fpath_str.ends_with(".sh")
        {
            let _ = fs::set_permissions(&fpath, fs::Permissions::from_mode(0o755));
        }
    }
    Ok(())
}

fn extract_single_zip_entry(
    zip_path: &Path,
    entry_base: &str,
    dst_path: &Path,
    mode: u32,
) -> Result<(), String> {
    let file = File::open(zip_path).map_err(|e| e.to_string())?;
    let mut archive = ZipArchive::new(file).map_err(|e| e.to_string())?;
    for i in 0..archive.len() {
        let mut entry = archive.by_index(i).map_err(|e| e.to_string())?;
        if entry.is_dir() {
            continue;
        }
        let name = entry.name().to_string();
        let base = Path::new(&name)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("");
        if base != entry_base {
            continue;
        }
        if let Some(parent) = dst_path.parent() {
            fs::create_dir_all(parent).map_err(|e| e.to_string())?;
        }
        let mut out = File::create(dst_path).map_err(|e| e.to_string())?;
        io::copy(&mut entry, &mut out).map_err(|e| e.to_string())?;
        drop(out);
        fs::set_permissions(dst_path, fs::Permissions::from_mode(mode))
            .map_err(|e| e.to_string())?;
        return Ok(());
    }
    Err(format!(
        "entry {entry_base:?} not found in {}",
        zip_path.display()
    ))
}

fn copy_file(src: &Path, dst: &Path, mode: u32) -> Result<(), String> {
    if let Some(parent) = dst.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    fs::copy(src, dst).map_err(|e| format!("copy {} -> {}: {e}", src.display(), dst.display()))?;
    fs::set_permissions(dst, fs::Permissions::from_mode(mode)).map_err(|e| e.to_string())
}

fn copy_dir_filtered<FSkip, FExec>(
    src_dir: &Path,
    dst_dir: &Path,
    skip: FSkip,
    exec_match: FExec,
) -> Result<(), String>
where
    FSkip: Fn(&str, bool) -> bool,
    FExec: Fn(&str) -> bool,
{
    fs::create_dir_all(dst_dir).map_err(|e| e.to_string())?;
    let mut it = WalkDir::new(src_dir).into_iter();
    while let Some(entry_res) = it.next() {
        let entry = entry_res.map_err(|e| e.to_string())?;
        let rel = entry
            .path()
            .strip_prefix(src_dir)
            .map_err(|e| e.to_string())?;
        let rel_slash = rel.to_string_lossy().replace('\\', "/");
        if rel_slash.is_empty() || rel_slash == "." {
            continue;
        }
        let is_dir = entry.file_type().is_dir();
        if skip(&rel_slash, is_dir) {
            if is_dir {
                it.skip_current_dir();
            }
            continue;
        }
        let dst = dst_dir.join(rel);
        if is_dir {
            fs::create_dir_all(&dst).map_err(|e| e.to_string())?;
        } else if entry.file_type().is_file() {
            let orig_exec = entry
                .metadata()
                .map(|m| m.permissions().mode() & 0o111 != 0)
                .unwrap_or(false);
            let mode = if orig_exec || exec_match(&rel_slash) {
                0o755
            } else {
                0o644
            };
            copy_file(entry.path(), &dst, mode)?;
        }
    }
    Ok(())
}

fn resolve_local_component_dir(repo_dir: &Path, comp: &Component, default_rel: &str) -> PathBuf {
    let rel = comp.local_path.trim();
    let target = if rel.is_empty() { default_rel } else { rel };
    let p = Path::new(target);
    if p.is_absolute() {
        p.to_path_buf()
    } else {
        repo_dir.join(p)
    }
}

fn num_cpus_string() -> String {
    std::thread::available_parallelism()
        .map(|n| n.get().to_string())
        .unwrap_or_else(|_| "4".into())
}

fn install_local_slsteam(
    repo_dir: &Path,
    comp: &Component,
    target_arch: &str,
    sls_dir: &Path,
) -> Result<(), String> {
    let comp_dir = resolve_local_component_dir(repo_dir, comp, "components/slsteam-moon");
    if !comp_dir.is_dir() {
        return Err(format!(
            "local slsteam-moon directory not found at {}",
            comp_dir.display()
        ));
    }

    let pr_src = comp_dir.join("bin/pattern-refresh");
    let sls_so_src: PathBuf;

    if target_arch == "i686" {
        let mut found = None;
        for cand in [
            comp_dir.join("bin32/SLSsteam.so"),
            comp_dir.join("bin/SLSsteam-32.so"),
            comp_dir.join("bin/SLSsteam.so"),
        ] {
            if let Ok(32) = steam::detect_elf_class(&cand) {
                found = Some(cand);
                break;
            }
        }
        sls_so_src = found.ok_or_else(|| {
            format!(
                "no 32-bit SLSsteam.so found in {} (local components/slsteam-moon builds 64-bit x86_64; run 'stm install x86_64')",
                comp_dir.display()
            )
        })?;
    } else {
        sls_so_src = comp_dir.join("bin/SLSsteam.so");
        let mut needs_build = false;
        match fs::metadata(&sls_so_src) {
            Ok(m) if m.len() > 0 => {
                if !matches!(steam::detect_elf_class(&sls_so_src), Ok(64)) {
                    needs_build = true;
                }
            }
            _ => needs_build = true,
        }
        if fs::metadata(&pr_src).map(|m| m.len()).unwrap_or(0) == 0 {
            needs_build = true;
        }
        if needs_build {
            ui::info(&format!(
                "Building local slsteam-moon in {}...",
                comp_dir.display()
            ));
            let jobs = num_cpus_string();
            let mut cmd = Command::new("make");
            cmd.arg("-C").arg(&comp_dir);
            if comp_dir.join("build.mk").exists() {
                cmd.args(["-f", "build.mk"]);
            }
            cmd.arg(format!("-j{jobs}"));
            let out = cmd
                .output()
                .map_err(|e| format!("failed to run make for slsteam-moon: {e}"))?;
            if !out.status.success() {
                let msg = format!(
                    "{}{}",
                    String::from_utf8_lossy(&out.stdout),
                    String::from_utf8_lossy(&out.stderr)
                );
                return Err(format!(
                    "failed to build local slsteam-moon: {}\n{}",
                    out.status,
                    msg.trim()
                ));
            }
        }
        if fs::metadata(&sls_so_src).map(|m| m.len()).unwrap_or(0) == 0 {
            return Err(format!(
                "local SLSsteam.so missing after build at {}",
                sls_so_src.display()
            ));
        }
    }

    fs::create_dir_all(sls_dir).map_err(|e| e.to_string())?;
    copy_file(&sls_so_src, &sls_dir.join("SLSsteam.so"), 0o755)
        .map_err(|e| format!("failed to deploy SLSsteam.so: {e}"))?;

    if pr_src.is_file() {
        copy_file(&pr_src, &sls_dir.join("pattern-refresh"), 0o755)
            .map_err(|e| format!("failed to deploy pattern-refresh: {e}"))?;
        let _ = copy_file(&pr_src, &sls_dir.join("bin/pattern-refresh"), 0o755);
    }

    let lib_inject_src = comp_dir.join("bin/library-inject.so");
    if lib_inject_src.is_file() {
        let _ = copy_file(&lib_inject_src, &sls_dir.join("library-inject.so"), 0o755);
    }

    let cov_src = comp_dir.join("ensure-desktop-coverage.sh");
    if cov_src.is_file() {
        let _ = copy_file(
            &cov_src,
            &sls_dir.join("ensure-desktop-coverage.sh"),
            0o755,
        );
    }

    let bypass_src = comp_dir.join("tools/steamstub-bypass");
    if bypass_src.is_dir() {
        copy_dir_filtered(
            &bypass_src,
            &sls_dir.join("tools/steamstub-bypass"),
            |_, _| false,
            |rel| rel.ends_with(".sh"),
        )
        .map_err(|e| format!("failed to deploy steamstub-bypass helpers: {e}"))?;
    }

    let steamless_src = comp_dir.join("tools/steamless-bin");
    if steamless_src.is_dir() {
        copy_dir_filtered(
            &steamless_src,
            &sls_dir.join("tools/steamless-bin"),
            |_, _| false,
            |_| false,
        )
        .map_err(|e| format!("failed to deploy steamless-bin helpers: {e}"))?;
    }

    if let Ok(home) = env::var("HOME") {
        if !home.is_empty() {
            let patterns_dir = PathBuf::from(home).join(".config/SLSsteam/patterns");
            if let Ok(entries) = fs::read_dir(&patterns_dir) {
                for entry in entries.flatten() {
                    if entry.file_type().map(|t| !t.is_dir()).unwrap_or(false) {
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }
    }

    Ok(())
}

fn install_local_cloud_redirect(
    repo_dir: Option<&Path>,
    comp: &Component,
    target_arch: &str,
    cr_dir: &Path,
) -> Result<(), String> {
    fs::create_dir_all(cr_dir).map_err(|e| e.to_string())?;
    let extract_res = assets::extract_cloud_redirect(target_arch, cr_dir);
    let target_elf_class: u8 = if target_arch == "i686" { 32 } else { 64 };

    if let Some(rd) = repo_dir {
        let comp_dir = resolve_local_component_dir(rd, comp, "components/cloudredirect-moon");
        let candidates = if target_arch == "i686" {
            vec![
                comp_dir.join("build-32/cloud_redirect.so"),
                comp_dir.join("i686/cloud_redirect.so"),
                comp_dir.join("cloud_redirect.so"),
            ]
        } else {
            vec![
                comp_dir.join("build-64/cloud_redirect.so"),
                comp_dir.join("x86_64/cloud_redirect.so"),
                comp_dir.join("cloud_redirect.so"),
            ]
        };

        let arch_dir = cr_dir.join(if target_arch == "i686" { "i686" } else { "x86_64" });
        let try_copy = || -> bool {
            for cand in &candidates {
                if steam::detect_elf_class(cand).ok() == Some(target_elf_class) {
                    if copy_file(cand, &cr_dir.join("cloud_redirect.so"), 0o755).is_ok() {
                        let _ = fs::create_dir_all(&arch_dir);
                        let _ = copy_file(cand, &arch_dir.join("cloud_redirect.so"), 0o755);
                        if let Some(parent) = cand.parent() {
                            let cli_cand = parent.join("cloud_redirect_cli");
                            if steam::detect_elf_class(&cli_cand).ok() == Some(target_elf_class) {
                                let _ = copy_file(
                                    &cli_cand,
                                    &cr_dir.join("cloud_redirect_cli"),
                                    0o755,
                                );
                                let _ = copy_file(
                                    &cli_cand,
                                    &arch_dir.join("cloud_redirect_cli"),
                                    0o755,
                                );
                            }
                        }
                        return true;
                    }
                }
            }
            false
        };

        if try_copy() {
            return Ok(());
        }

        if target_arch != "i686" && comp_dir.join("CMakeLists.txt").exists() {
            let build_dir = comp_dir.join("build-64");
            ui::info(&format!(
                "Building local CloudRedirect ({target_arch}) in {}...",
                build_dir.display()
            ));
            let cfg_ok = Command::new("cmake")
                .args([
                    "-S",
                    &comp_dir.to_string_lossy(),
                    "-B",
                    &build_dir.to_string_lossy(),
                    "-DCMAKE_BUILD_TYPE=Release",
                    "-DSTM_TEST_ISOLATED_CLOUD=OFF",
                ])
                .status()
                .map(|s| s.success())
                .unwrap_or(false);
            if cfg_ok {
                let jobs = num_cpus_string();
                let build_ok = Command::new("cmake")
                    .args([
                        "--build",
                        &build_dir.to_string_lossy(),
                        "--target",
                        "cloud_redirect",
                        "cloud_redirect_cli",
                        "-j",
                        &jobs,
                    ])
                    .status()
                    .map(|s| s.success())
                    .unwrap_or(false);
                if build_ok && try_copy() {
                    return Ok(());
                }
            }
        }
    }

    extract_res.map_err(|e| {
        format!("failed to deploy local/embedded CloudRedirect ({target_arch}): {e}")
    })
}

fn install_local_lumen(repo_dir: &Path, comp: &Component, lumen_dir: &Path) -> Result<(), String> {
    let comp_dir = resolve_local_component_dir(repo_dir, comp, "components/lumen");
    if !comp_dir.is_dir() {
        return Err(format!(
            "local lumen directory not found at {}",
            comp_dir.display()
        ));
    }
    fs::create_dir_all(lumen_dir).map_err(|e| e.to_string())?;

    let bin_src = comp_dir.join("bin/lumen");
    let cargo_bin_src = repo_dir.join("target/release/lumen");
    let dist_zip = comp_dir.join("dist/lumen-linux.zip");
    let lumen_dst = lumen_dir.join("lumen");

    let mut deployed_bin = false;
    if bin_src.is_file() && fs::metadata(&bin_src).map(|m| m.len()).unwrap_or(0) > 0 {
        copy_file(&bin_src, &lumen_dst, 0o755)
            .map_err(|e| format!("failed to copy local lumen binary: {e}"))?;
        deployed_bin = true;
    } else if cargo_bin_src.is_file()
        && fs::metadata(&cargo_bin_src).map(|m| m.len()).unwrap_or(0) > 0
    {
        copy_file(&cargo_bin_src, &lumen_dst, 0o755)
            .map_err(|e| format!("failed to copy workspace lumen binary: {e}"))?;
        deployed_bin = true;
    } else if dist_zip.is_file() && fs::metadata(&dist_zip).map(|m| m.len()).unwrap_or(0) > 0 {
        if extract_single_zip_entry(&dist_zip, "lumen", &lumen_dst, 0o755).is_ok() {
            deployed_bin = true;
        }
    }

    if !deployed_bin {
        ui::info(&format!(
            "Building local lumen in {}...",
            comp_dir.display()
        ));
        let out = if repo_dir.join("Cargo.toml").exists() {
            Command::new("cargo")
                .args(["build", "--release", "-p", "lumen"])
                .current_dir(repo_dir)
                .output()
        } else if repo_dir.join("Makefile").exists() {
            Command::new("make")
                .arg("-C")
                .arg(repo_dir)
                .arg("build-lumen")
                .output()
        } else {
            Command::new("cargo")
                .args(["build", "--release"])
                .current_dir(&comp_dir)
                .output()
        }
        .map_err(|e| format!("failed to run lumen build: {e}"))?;

        if !out.status.success() {
            let msg = format!(
                "{}{}",
                String::from_utf8_lossy(&out.stdout),
                String::from_utf8_lossy(&out.stderr)
            );
            return Err(format!(
                "failed to build local lumen: {}\n{}",
                out.status,
                msg.trim()
            ));
        }
        if cargo_bin_src.is_file() {
            let _ = copy_file(&cargo_bin_src, &bin_src, 0o755);
            copy_file(&cargo_bin_src, &lumen_dst, 0o755)
                .map_err(|e| format!("local lumen binary copy failed: {e}"))?;
        } else {
            copy_file(&bin_src, &lumen_dst, 0o755).map_err(|e| {
                format!(
                    "local lumen binary missing after build at {}: {e}",
                    bin_src.display()
                )
            })?;
        }
    }

    let lua_src = comp_dir.join("lua");
    if lua_src.is_dir() {
        copy_dir_filtered(
            &lua_src,
            &lumen_dir.join("lua"),
            |rel, _| {
                let base = Path::new(rel)
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("");
                base == ".git" || base == ".DS_Store"
            },
            |rel| rel.ends_with(".sh"),
        )
        .map_err(|e| format!("failed to deploy local lumen lua scripts: {e}"))?;
    } else if dist_zip.is_file() {
        extract_zip(&dist_zip, lumen_dir)
            .map_err(|e| format!("failed to extract local lumen-linux.zip: {e}"))?;
    }

    Ok(())
}

fn install_local_lua_tools(
    repo_dir: &Path,
    comp: &Component,
    plugin_dir: &Path,
) -> Result<(), String> {
    let comp_dir = resolve_local_component_dir(repo_dir, comp, "components/luatools-moon");
    if !comp_dir.is_dir() {
        return Err(format!(
            "local luatools-moon directory not found at {}",
            comp_dir.display()
        ));
    }

    let src_dir = if comp_dir.join("plugin").is_dir() {
        comp_dir.join("plugin")
    } else if comp_dir.join("plugin.json").exists() {
        comp_dir.clone()
    } else {
        return Err(format!(
            "local LuaTools plugin source not found under {}",
            comp_dir.display()
        ));
    };

    fs::create_dir_all(plugin_dir).map_err(|e| e.to_string())?;

    copy_dir_filtered(
        &src_dir,
        plugin_dir,
        |rel, _| {
            let base = Path::new(rel)
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("");
            if base == ".git" || base == ".DS_Store" {
                return true;
            }
            if matches!(
                rel,
                "backend/data"
                    | "backend/temp_dl"
                    | "backend/lua_runtime.log"
                    | "backend/loadedappids.txt"
                    | "backend/appidlogs.txt"
            ) {
                return true;
            }
            rel.starts_with("backend/data/") || rel.starts_with("backend/temp_dl/")
        },
        |rel| {
            rel == "backend/bin/7zz"
                || (rel.starts_with("backend/scripts/") && rel.ends_with(".sh"))
        },
    )
    .map_err(|e| format!("failed to deploy local LuaTools plugin: {e}"))
}

pub fn create_snapshot() -> Result<String, String> {
    let snap_dir = config::get_snapshot_dir();
    let snap_id = format!("snapshot_{}", Local::now().format("%Y%m%d_%H%M%S"));
    let target = snap_dir.join(&snap_id);

    let home = PathBuf::from(env::var("HOME").unwrap_or_default());
    let sls_dir = home.join(".local/share/SLSsteam");
    let lumen_dir = home.join(".local/share/Lumen");
    let cr_dir = home.join(".local/share/CloudRedirect");
    let cfg_dir = home.join(".config/SLSsteam");

    let _ = fs::create_dir_all(&target);
    for (src, name) in [
        (&sls_dir, "SLSsteam"),
        (&lumen_dir, "Lumen"),
        (&cr_dir, "CloudRedirect"),
        (&cfg_dir, "config"),
    ] {
        if src.is_dir() {
            let _ = Command::new("cp")
                .arg("-r")
                .arg(src)
                .arg(target.join(name))
                .status();
        }
    }

    let latest_link = snap_dir.join("latest");
    let _ = fs::remove_file(&latest_link);
    let _ = symlink(&target, &latest_link);

    let mut state = config::load_state();
    state.last_backup = snap_id.clone();
    let _ = config::save_state(&state);

    Ok(snap_id)
}

pub fn rollback() -> Result<(), String> {
    let latest = config::get_snapshot_dir().join("latest");
    if !latest.is_dir() {
        return Err("no previous snapshot found".into());
    }

    steam::kill_steam();

    let home = PathBuf::from(env::var("HOME").unwrap_or_default());
    let sls_dir = home.join(".local/share/SLSsteam");
    let lumen_dir = home.join(".local/share/Lumen");
    let cr_dir = home.join(".local/share/CloudRedirect");
    let cfg_dir = home.join(".config/SLSsteam");

    for (name, dst) in [
        ("SLSsteam", &sls_dir),
        ("Lumen", &lumen_dir),
        ("CloudRedirect", &cr_dir),
        ("config", &cfg_dir),
    ] {
        let _ = fs::remove_dir_all(dst);
        let _ = Command::new("cp")
            .arg("-r")
            .arg(latest.join(name))
            .arg(dst)
            .status();
    }

    let _ = configure_slssteam_config(&cfg_dir.join("config.yaml"));

    let m = config::load_manifest(None).ok();
    let arch_str = if steam::detect_active_steam_arch() == "i686" {
        "32"
    } else {
        "64"
    };
    patch_lumen_about(&lumen_dir, m.as_ref(), arch_str);
    patch_lua_tools(&lumen_dir.join("luatools"));

    wrapper::deploy_user_launcher()
}

pub fn install(target_arch_arg: &str, current_version: Option<&str>) -> Result<(), String> {
    let manifest = config::fetch_latest_manifest(None).unwrap_or_default();
    let repo_dir = config::find_local_repo_dir();

    if let Some(ver) = current_version {
        if !ver.is_empty() {
            let _ = updater::auto_update_if_available(ver, Some(&manifest));
        }
    }

    let state = config::load_state();
    let target_arch = if target_arch_arg.is_empty() || target_arch_arg == "auto" {
        steam::detect_active_steam_arch()
    } else {
        target_arch_arg.to_string()
    };

    if target_arch == "x86_64" {
        if state.active_arch == "i686" {
            ui::warn("Previous 32-bit (i686) installation detected.");
            ui::info(
                "Migrating to native 64-bit (x86_64) Steam client (.steam-enable-steamrt64-client)...",
            );
            ui::info("To explicitly remain on 32-bit mode instead, run: stm install i686");
        }
    } else if target_arch == "i686" && cfg!(target_arch = "x86_64") {
        ui::warn("Installing legacy 32-bit (i686) hooks on a 64-bit machine.");
        ui::info("Configuring Steam runtime to 32-bit (.steam-disable-steamrt64-client) to prevent ELF class mismatch.");
        ui::info("To return to native 64-bit at any time, run: stm install x86_64");
    }

    let sdir = steam::find_steam_dir().ok();
    steam::kill_steam();

    let channel_label = if manifest.channel.is_empty() {
        "stable"
    } else {
        manifest.channel.as_str()
    };
    let source_label = if repo_dir.is_some() { "local" } else { "remote" };
    ui::header(&format!(
        "Steam Auto-Configuration [{target_arch} | {channel_label} | {source_label}]"
    ));
    ui::step(1, 5, "Creating safety snapshot of current configs...");
    let _ = create_snapshot();

    if let Some(ref sd) = sdir {
        let _ = steam::unlock_package_dir(sd);
        let _ = steam::clean_blocking_steam_cfg(sd);
        let _ = fs::remove_file(sd.join("Steam.cfg"));
        let _ = fs::remove_file(sd.join("steam.cfg"));
        steam::clear_locks();
        steam::clear_app_cache(Some(sd));
        steam::ensure_cef_debug_files(Some(sd));
        if target_arch == "x86_64" {
            steam::enable_steam_64(Some(sd));
        } else {
            steam::disable_steam_64(Some(sd));
        }
    }

    let tmp_dir = tempdir().map_err(|e| e.to_string())?;
    let home = PathBuf::from(env::var("HOME").unwrap_or_default());

    let sls_dir = home.join(".local/share/SLSsteam");
    let sls_key = if target_arch == "i686" {
        "slsteam_32"
    } else {
        "slsteam_64"
    };
    let sls_comp = manifest
        .components
        .get(sls_key)
        .cloned()
        .unwrap_or_default();

    if let Some(ref rd) = repo_dir {
        ui::step(
            2,
            5,
            &format!(
                "Deploying local SLSsteam ({target_arch}) from {}...",
                rd.join("components/slsteam-moon").display()
            ),
        );
        install_local_slsteam(rd, &sls_comp, &target_arch, &sls_dir)?;
    } else if !sls_comp.primary_url.is_empty() {
        ui::step(
            2,
            5,
            &format!("Downloading & configuring SLSsteam ({target_arch})..."),
        );
        let zip_path = tmp_dir.path().join("sls.zip");
        let mut dl_res = download_and_verify(&sls_comp.primary_url, &zip_path, &sls_comp.sha256);
        if dl_res.is_err() && !sls_comp.fallback_url.is_empty() {
            dl_res = download_and_verify(&sls_comp.fallback_url, &zip_path, &sls_comp.sha256);
        }
        dl_res.map_err(|e| format!("failed to download SLSsteam: {e}"))?;

        let extract_dir = tmp_dir.path().join("sls_extracted");
        extract_zip(&zip_path, &extract_dir)
            .map_err(|e| format!("failed to extract SLSsteam archive: {e}"))?;
        let _ = fs::create_dir_all(&sls_dir);

        for entry in WalkDir::new(&extract_dir).into_iter().flatten() {
            if !entry.file_type().is_file() {
                continue;
            }
            let rel = entry
                .path()
                .strip_prefix(&extract_dir)
                .unwrap_or(entry.path());
            let rel_slash = rel.to_string_lossy().replace('\\', "/");
            let name = entry.file_name().to_string_lossy();
            if name == "SLSsteam.so" {
                let _ = copy_file(entry.path(), &sls_dir.join("SLSsteam.so"), 0o755);
            } else if rel_slash.starts_with("bin/") || rel_slash.contains("/bin/") {
                let _ = copy_file(entry.path(), &sls_dir.join(name.as_ref()), 0o755);
                let _ = copy_file(entry.path(), &sls_dir.join("bin").join(name.as_ref()), 0o755);
            } else if let Some(idx) = rel_slash.find("tools/") {
                let mode = if name.ends_with(".sh") { 0o755 } else { 0o644 };
                let _ = copy_file(entry.path(), &sls_dir.join(&rel_slash[idx..]), mode);
            } else if name == "ensure-desktop-coverage.sh" {
                let _ = copy_file(entry.path(), &sls_dir.join(name.as_ref()), 0o755);
            }
        }
    } else {
        return Err("local stm repository (components/) not found; set STM_REPO_DIR or run inside the stm repository".into());
    }

    ui::step(
        3,
        5,
        &format!("Configuring CloudRedirect saves sync ({target_arch})..."),
    );
    let cr_key = if target_arch == "i686" {
        "cloudredirect_32"
    } else {
        "cloudredirect_64"
    };
    let cr_comp = manifest
        .components
        .get(cr_key)
        .cloned()
        .unwrap_or_default();
    let cr_dir = home.join(".local/share/CloudRedirect");
    let _ = fs::create_dir_all(&cr_dir);

    if repo_dir.is_some() || cr_comp.so_url.is_empty() {
        install_local_cloud_redirect(repo_dir.as_deref(), &cr_comp, &target_arch, &cr_dir)?;
    } else {
        let cr_so_path = cr_dir.join("cloud_redirect.so");
        let cr_cli_path = cr_dir.join("cloud_redirect_cli");
        let mut downloaded_so = false;
        let target_elf_class: u8 = if target_arch == "i686" { 32 } else { 64 };
        if download_and_verify(&cr_comp.so_url, &cr_so_path, "").is_ok() {
            let _ = fs::set_permissions(&cr_so_path, fs::Permissions::from_mode(0o755));
            if steam::detect_elf_class(&cr_so_path).ok() == Some(target_elf_class) {
                downloaded_so = true;
            }
        }
        if !cr_comp.cli_url.is_empty() {
            let _ = download_and_verify(&cr_comp.cli_url, &cr_cli_path, "");
            let _ = fs::set_permissions(&cr_cli_path, fs::Permissions::from_mode(0o755));
        }
        if !downloaded_so {
            assets::extract_cloud_redirect(&target_arch, &cr_dir)
                .map_err(|e| format!("failed to extract embedded CloudRedirect: {e}"))?;
        }
    }

    let _ = configure_all_slssteam_configs();

    let sls_so = home.join(".local/share/SLSsteam/SLSsteam.so");
    if let Ok(arch) = steam::detect_elf_class(&sls_so) {
        if arch == 64 {
            steam::enable_steam_64(sdir.as_deref());
        } else if arch == 32 {
            steam::disable_steam_64(sdir.as_deref());
        }
    }

    ui::step(4, 5, "Installing Lumen runtime daemon & LuaTools plugin...");
    let lumen_dir = home.join(".local/share/Lumen");
    let _ = fs::create_dir_all(&lumen_dir);
    let lumen_comp = manifest
        .components
        .get("lumen")
        .cloned()
        .unwrap_or_default();

    if let Some(ref rd) = repo_dir {
        install_local_lumen(rd, &lumen_comp, &lumen_dir)?;
    } else if !lumen_comp.primary_url.is_empty() {
        let lumen_zip = tmp_dir.path().join("lumen.zip");
        download_and_verify(&lumen_comp.primary_url, &lumen_zip, "")
            .map_err(|e| format!("failed to download Lumen: {e}"))?;
        extract_zip(&lumen_zip, &lumen_dir)
            .map_err(|e| format!("failed to extract Lumen: {e}"))?;
    } else {
        return Err("local Lumen component not found; set STM_REPO_DIR or run inside the stm repository".into());
    }

    let plugin_comp = manifest
        .components
        .get("luatools")
        .cloned()
        .unwrap_or_default();
    let plugin_dir = lumen_dir.join("luatools");
    let _ = fs::create_dir_all(&plugin_dir);
    if let Some(ref rd) = repo_dir {
        install_local_lua_tools(rd, &plugin_comp, &plugin_dir)?;
    } else if !plugin_comp.primary_url.is_empty() {
        let plugin_zip = tmp_dir.path().join("plugin.zip");
        download_and_verify(&plugin_comp.primary_url, &plugin_zip, "")
            .map_err(|e| format!("failed to download LuaTools: {e}"))?;
        extract_zip(&plugin_zip, &plugin_dir)
            .map_err(|e| format!("failed to extract LuaTools: {e}"))?;
    } else {
        return Err("local LuaTools component not found; set STM_REPO_DIR or run inside the stm repository".into());
    }

    let arch_num = if target_arch == "i686" { "32" } else { "64" };
    patch_lumen_about(&lumen_dir, Some(&manifest), arch_num);
    patch_lua_tools(&plugin_dir);

    let lumen_bin = lumen_dir.join("lumen");
    sandbox::kill_pids_in_home(
        Some("lumen"),
        Some(&lumen_bin.to_string_lossy()),
        libc::SIGTERM,
    );

    ui::step(5, 5, "Deploying universal launcher (~/.local/bin/steam)...");
    match drive_oauth::install(&cr_dir) {
        Ok(()) => ui::pass("Installed the managed Google Drive OAuth profile."),
        Err(err) => ui::warn(&format!(
            "Google Drive OAuth profile not updated: {err}. Any existing profile was kept. Run 'stm install' when the asset is available."
        )),
    }
    let _ = ensure_cloud_redirect_config();
    wrapper::deploy_user_launcher()?;
    if sandbox::is_isolated_env() {
        if let Ok(cur_exe) = env::current_exe() {
            let dst_stm = home.join(".local/bin/stm");
            let same_file = fs::canonicalize(&cur_exe).ok() == fs::canonicalize(&dst_stm).ok();
            if !same_file {
                let _ = copy_file(&cur_exe, &dst_stm, 0o755);
            }
        }
    }
    ui::footer();

    let mut state = config::load_state();
    state.active_arch = target_arch;
    state.installed_at = Local::now().format("%Y-%m-%d %H:%M:%S").to_string();
    if !manifest.channel.is_empty() {
        state.channel = manifest.channel;
    }
    let _ = config::save_state(&state);

    Ok(())
}

pub fn fix_environment() -> Result<(), String> {
    let sdir = steam::find_steam_dir()?;

    let _ = steam::unlock_package_dir(&sdir);
    let _ = steam::clean_blocking_steam_cfg(&sdir);
    let _ = fs::remove_file(sdir.join("Steam.cfg"));
    let _ = fs::remove_file(sdir.join("steam.cfg"));
    steam::clear_locks();
    steam::clear_app_cache(Some(&sdir));
    steam::ensure_cef_debug_files(Some(&sdir));
    let _ = wrapper::deploy_steamos_launcher_dropin();
    wrapper::deploy_decky_coexistence();

    let home = PathBuf::from(env::var("HOME").unwrap_or_default());
    let lumen_bin = home.join(".local/share/Lumen/lumen");
    if lumen_bin.exists() {
        let _ = fs::set_permissions(&lumen_bin, fs::Permissions::from_mode(0o755));
    }

    let cr_dir = home.join(".local/share/CloudRedirect");
    let cr_so = cr_dir.join("cloud_redirect.so");
    let target_arch = steam::detect_steam_arch(Some(&sdir));
    let target_elf_class: u8 = if target_arch == "i686" { 32 } else { 64 };

    let needs_cr_extraction = match fs::metadata(&cr_so) {
        Ok(m) if m.len() > 0 => steam::detect_elf_class(&cr_so).ok() != Some(target_elf_class),
        _ => true,
    };

    if needs_cr_extraction {
        if let Some(repo_dir) = config::find_local_repo_dir() {
            let cr_key = if target_arch == "i686" {
                "cloudredirect_32"
            } else {
                "cloudredirect_64"
            };
            let m_local = config::load_manifest(None).unwrap_or_default();
            let comp = m_local.components.get(cr_key).cloned().unwrap_or_default();
            if install_local_cloud_redirect(Some(&repo_dir), &comp, &target_arch, &cr_dir).is_err()
            {
                let _ = assets::extract_cloud_redirect(&target_arch, &cr_dir);
            }
        } else {
            let _ = assets::extract_cloud_redirect(&target_arch, &cr_dir);
        }
        sandbox::kill_pids_in_home(
            Some("lumen"),
            Some(&lumen_bin.to_string_lossy()),
            libc::SIGTERM,
        );
    } else {
        let _ = fs::set_permissions(&cr_so, fs::Permissions::from_mode(0o755));
    }

    let _ = configure_all_slssteam_configs();

    let sls_so = home.join(".local/share/SLSsteam/SLSsteam.so");
    if let Ok(arch) = steam::detect_elf_class(&sls_so) {
        if arch == 64 {
            steam::enable_steam_64(Some(&sdir));
        } else if arch == 32 {
            steam::disable_steam_64(Some(&sdir));
        }
    }

    let u32_dir = sdir.join("ubuntu12_32");
    if u32_dir.is_dir() {
        let target_crypto = u32_dir.join("libcrypto.so.3");
        if !target_crypto.exists() {
            for syslib in ["/usr/lib32/libcrypto.so.3", "/usr/lib/libcrypto.so.3"] {
                if Path::new(syslib).exists() {
                    let _ = copy_file(Path::new(syslib), &target_crypto, 0o755);
                    break;
                }
            }
        }
    }

    let m = config::load_manifest(None).ok();
    let arch_str = if steam::detect_active_steam_arch() == "i686" {
        "32"
    } else {
        "64"
    };
    let lumen_dir = home.join(".local/share/Lumen");
    patch_lumen_about(&lumen_dir, m.as_ref(), arch_str);
    patch_lua_tools(&lumen_dir.join("luatools"));

    sandbox::kill_pids_in_home(
        Some("lumen"),
        Some(&lumen_bin.to_string_lossy()),
        libc::SIGTERM,
    );

    wrapper::deploy_user_launcher()
}

#[derive(Debug, Clone, Serialize)]
pub struct LumenComponentInfo {
    pub key: String,
    pub name: String,
    pub version: String,
    #[serde(skip_serializing_if = "String::is_empty")]
    pub details: String,
    pub status: String,
}

#[derive(Debug, Clone, Serialize)]
pub struct LumenManifestData {
    pub success: bool,
    pub managed_by: String,
    pub components: Vec<LumenComponentInfo>,
}

pub fn generate_lumen_manifest(m: Option<&Manifest>, arch_in: &str) -> LumenManifestData {
    let loaded;
    let manifest = match m {
        Some(man) => man,
        None => {
            loaded = config::load_manifest(None).unwrap_or_default();
            &loaded
        }
    };
    let arch = if arch_in == "32" || arch_in == "64" {
        arch_in
    } else {
        "64"
    };

    let get_ver = |k: &str| {
        manifest
            .components
            .get(k)
            .map(|c| c.version.clone())
            .unwrap_or_default()
    };

    LumenManifestData {
        success: true,
        managed_by: "stm".into(),
        components: vec![
            LumenComponentInfo {
                key: "slsteam".into(),
                name: "SLSsteam Hook".into(),
                version: get_ver(&format!("slsteam_{arch}")),
                details: format!("ELF {arch}-bit"),
                status: "active".into(),
            },
            LumenComponentInfo {
                key: "luatools".into(),
                name: "LuaTools Plugin".into(),
                version: get_ver("luatools"),
                details: "Loaded via SLSsteam".into(),
                status: "active".into(),
            },
            LumenComponentInfo {
                key: "lumen".into(),
                name: "Lumen Runtime".into(),
                version: get_ver("lumen"),
                details: "CDP Port 8080".into(),
                status: "active".into(),
            },
            LumenComponentInfo {
                key: "cloudredirect".into(),
                name: "CloudRedirect Hook".into(),
                version: get_ver(&format!("cloudredirect_{arch}")),
                details: if arch == "64" {
                    "ELF 64-bit (in-house patched)".into()
                } else {
                    "ELF 32-bit native".into()
                },
                status: "active".into(),
            },
        ],
    }
}

pub fn patch_lumen_about(lumen_dir: &Path, manifest: Option<&Manifest>, target_arch_in: &str) {
    let loaded;
    let m = match manifest {
        Some(man) => man,
        None => {
            loaded = config::load_manifest(None).unwrap_or_default();
            &loaded
        }
    };
    let target_arch = if target_arch_in.is_empty() {
        if steam::detect_active_steam_arch() == "i686" {
            "32"
        } else {
            "64"
        }
    } else {
        target_arch_in
    };

    let lumen_data = generate_lumen_manifest(Some(m), target_arch);
    if let Ok(mb) = serde_json::to_vec_pretty(&lumen_data) {
        let _ = fs::write(lumen_dir.join("manifest.json"), mb);
    }

    let get_ver = |k: &str| {
        m.components
            .get(k)
            .map(|c| c.version.clone())
            .unwrap_or_default()
    };
    let legacy = serde_json::json!({
        "slsteam_moon": get_ver(&format!("slsteam_{target_arch}")),
        "plugin": get_ver("luatools"),
        "lumen": get_ver("lumen"),
        "cloudredirect": get_ver(&format!("cloudredirect_{target_arch}")),
    });
    if let Ok(vb) = serde_json::to_vec_pretty(&legacy) {
        let _ = fs::write(lumen_dir.join("versions.json"), vb);
    }

    let about_lua = lumen_dir.join("lua/about.lua");
    if let Ok(mut s) = fs::read_to_string(&about_lua) {
        let target_cmd = r#"local run = "curl -fsSL " .. shq(install_url) .. " | bash""#;
        let repl_cmd = r#"local run = "stm install && stm fix""#;
        if s.contains(target_cmd) {
            s = s.replacen(target_cmd, repl_cmd, 1);
        }
        let target_flags = "  if type(flags) == \"table\" and #flags > 0 then\n    run = run .. \" -s -- \" .. table.concat(flags, \" \")\n  end";
        if s.contains(target_flags) {
            s = s.replacen(target_flags, "", 1);
        }
        s = s.replace(
            r#""curl -fsSL " .. about.INSTALL_URL .. " | bash""#,
            r#""stm install && stm fix""#,
        );

        let target_func = "registry.GetAboutVersions = function()";
        let repl_func = r#"registry.GetAboutVersions = function()
    local f = io.open(os.getenv("HOME") .. "/.local/share/Lumen/manifest.json", "r")
    if f then
      local mdata = f:read("*a")
      f:close()
      if mdata and #mdata > 0 then return mdata end
    end"#;
        if s.contains(target_func) && !s.contains("/.local/share/Lumen/manifest.json") {
            s = s.replacen(target_func, repl_func, 1);
        }

        let target_status = "registry.GetAboutUpdateStatus = function()";
        let repl_status = r#"registry.GetAboutUpdateStatus = function()
    return json.encode({ success = true, pending = false, available = false })
  end
  local _unused_GetAboutUpdateStatus = function()"#;
        if s.contains(target_status) && !s.contains("_unused_GetAboutUpdateStatus") {
            s = s.replacen(target_status, repl_status, 1);
        }
        let _ = fs::write(&about_lua, s);
    }

    let auto_fix_js = lumen_dir.join("lua/menu/10-auto-fix-status.js");
    if let Ok(mut s) = fs::read_to_string(&auto_fix_js) {
        s = s.replacen(
            "return _moonPillUpdates ? autoFixCopy().updatesAvailable : MOON_PILL_IDLE_LABEL;",
            "return MOON_PILL_IDLE_LABEL;",
            1,
        );
        s = s.replacen(
            "_moonPillUpdates = !!(result && result.available === true);",
            "_moonPillUpdates = false;",
            1,
        );
        let _ = fs::write(&auto_fix_js, s);
    }

    let sls_check_lua = lumen_dir.join("lua/slscheck.lua");
    if let Ok(mut s) = fs::read_to_string(&sls_check_lua) {
        s = s.replacen(
            r#"local run = "curl -fsSL " .. shq(url) .. " | bash""#,
            r#"local run = "stm install && stm fix""#,
            1,
        );
        s = s.replace(
            r#""curl -fsSL " .. slscheck.AUTOFIX_URL .. " | bash""#,
            r#""stm install && stm fix""#,
        );
        let _ = fs::write(&sls_check_lua, s);
    }

    let about_js = lumen_dir.join("lua/menu/08-about-tab.js");
    if about_js.parent().map(|p| p.exists()).unwrap_or(false) {
        let _ = fs::write(&about_js, CLEAN_ABOUT_JS);
    }

    let i18n_js = lumen_dir.join("lua/menu/02-i18n.js");
    if let Ok(mut s) = fs::read_to_string(&i18n_js) {
        s = s.replace(
            "curl -fsSL https://raw.githubusercontent.com/swwayps/luatools-moon/main/install.sh | bash",
            "stm install && stm fix",
        );
        s = s.replace(
            "curl -fsSL https://raw.githubusercontent.com/swwayps/slsteam-moon/slsteam-moon/autofix.sh | bash",
            "stm install && stm fix",
        );
        s = s.replace(
            r#"updateDesc: "Pull the latest slsteam-moon, Lumen and LuaTools, then restart Steam to apply.""#,
            r#"updateDesc: "Safely update via stm (curated versions, snapshots & architecture validation), then restart Steam.""#,
        );
        let _ = fs::write(&i18n_js, s);
    }

    patch_lumen_sls_config(lumen_dir);
}

pub fn patch_lumen_sls_config(lumen_dir: &Path) {
    let sls_config_lua = lumen_dir.join("lua/slsconfig.lua");
    let Ok(mut s) = fs::read_to_string(&sls_config_lua) else {
        return;
    };

    let re_play = Regex::new(r#"(?s)\{\s*key\s*=\s*"PlayNotOwnedGames"[^}]*\}"#).unwrap();
    if let Some(m) = re_play.find(&s) {
        let loc = m.as_str().to_string();
        let re_default = Regex::new(r"default\s*=\s*(false|true)").unwrap();
        let re_hidden = Regex::new(r"\r?\n?[ \t]*hidden\s*=\s*true\s*,?").unwrap();
        let re_level = Regex::new(r#"level\s*=\s*"[^"]*""#).unwrap();

        let updated = re_default.replace_all(&loc, "default = true").into_owned();
        let updated = re_hidden.replace_all(&updated, "").into_owned();
        let updated = re_level
            .replace_all(&updated, r#"level = "normal""#)
            .into_owned();

        if updated != loc {
            s = s.replacen(&loc, &updated, 1);
            let _ = fs::write(&sls_config_lua, s);
        }
    } else if s.contains("SCHEMA") {
        let re_schema = Regex::new(r"(SCHEMA\s*=\s*\{)").unwrap();
        if re_schema.is_match(&s) {
            let replaced = re_schema
                .replace(
                    &s,
                    "$1\n  { key = \"PlayNotOwnedGames\",      type = \"bool\",   default = true,  level = \"normal\",\n    label = \"Play not-owned games\" },",
                )
                .into_owned();
            let _ = fs::write(&sls_config_lua, replaced);
        }
    }
}

pub fn configure_slssteam_config(cfg_file: &Path) -> Result<(), String> {
    if let Some(parent) = cfg_file.parent() {
        fs::create_dir_all(parent).map_err(|e| e.to_string())?;
    }
    let data = match fs::read_to_string(cfg_file) {
        Ok(d) if !d.is_empty() => d,
        _ => {
            let initial = "# SLSsteam Configuration (managed by stm)\n\
DisableCloud: no\n\
PlayNotOwnedGames: yes\n\
Notifications: yes\n\
NotifyInit: yes\n\
Achievements: yes\n\
AutoUpdateApps: yes\n\
DisableFamilyShareLock: yes\n\
UseWhitelist: no\n";
            return fs::write(cfg_file, initial).map_err(|e| e.to_string());
        }
    };

    let mut content = data.replace("\r\n", "\n");

    let rules: &[(&str, &str, &str)] = &[
        (
            r"(?mi)^([ \t]*DisableCloud[ \t]*:[ \t]*).*$",
            "${1}no",
            "\n\n# Enable CloudRedirect save sync (managed by stm)\nDisableCloud: no\n",
        ),
        (
            r"(?mi)^([ \t]*PlayNotOwnedGames[ \t]*:[ \t]*).*$",
            "${1}yes",
            "\n\n# Enable play button and bypass ownership checks (managed by stm)\nPlayNotOwnedGames: yes\n",
        ),
        (
            r"(?mi)^([ \t]*DisableFamilyShareLock[ \t]*:[ \t]*).*$",
            "${1}yes",
            "\nDisableFamilyShareLock: yes\n",
        ),
        (
            r"(?mi)^([ \t]*UseWhitelist[ \t]*:[ \t]*).*$",
            "${1}no",
            "\nUseWhitelist: no\n",
        ),
        (
            r"(?mi)^([ \t]*Achievements[ \t]*:[ \t]*).*$",
            "${1}yes",
            "\nAchievements: yes\n",
        ),
    ];

    for (pat, repl, append) in rules {
        let re = Regex::new(pat).unwrap();
        if re.is_match(&content) {
            content = re.replace_all(&content, *repl).into_owned();
        } else {
            content = format!("{}{}", content.trim_end_matches('\n'), append);
        }
    }

    fs::write(cfg_file, content).map_err(|e| e.to_string())
}

pub fn ensure_cloud_redirect_config() -> Result<(), String> {
    let home = env::var("HOME").unwrap_or_default();
    if home.is_empty() {
        return Ok(());
    }
    let cr_config_dir = PathBuf::from(&home).join(".config/CloudRedirect");
    fs::create_dir_all(&cr_config_dir).map_err(|e| e.to_string())?;
    let cr_config_file = cr_config_dir.join("config.json");

    let mut cfg_map: serde_json::Map<String, serde_json::Value> = fs::read(&cr_config_file)
        .ok()
        .and_then(|d| serde_json::from_slice(&d).ok())
        .unwrap_or_default();

    cfg_map.insert("stats_sync_enabled".into(), serde_json::Value::Bool(true));
    cfg_map.insert("sync_achievements".into(), serde_json::Value::Bool(true));
    cfg_map.insert("sync_playtime".into(), serde_json::Value::Bool(true));

    let out = serde_json::to_vec_pretty(&cfg_map).map_err(|e| e.to_string())?;
    fs::write(&cr_config_file, out).map_err(|e| e.to_string())
}

pub fn get_slssteam_config_paths() -> Vec<PathBuf> {
    let mut paths = Vec::new();
    let mut seen = HashSet::new();
    let mut add = |p: PathBuf| {
        if seen.insert(p.clone()) {
            paths.push(p);
        }
    };

    let home = env::var("HOME").unwrap_or_default();
    if !home.is_empty() {
        add(PathBuf::from(&home).join(".config/SLSsteam/config.yaml"));
    }
    if let Ok(xdg) = env::var("XDG_CONFIG_HOME") {
        if !xdg.is_empty() {
            add(PathBuf::from(xdg).join("SLSsteam/config.yaml"));
        }
    }
    if !home.is_empty() {
        let cfg_root = PathBuf::from(&home).join(".config");
        if let Ok(entries) = fs::read_dir(&cfg_root) {
            for entry in entries.flatten() {
                if let Some(name) = entry.file_name().to_str() {
                    if name.starts_with("SLSsteam") && entry.path().is_dir() {
                        let cand = entry.path().join("config.yaml");
                        if cand.exists() {
                            add(cand);
                        }
                    }
                }
            }
        }
        let local_share_cfg = PathBuf::from(&home).join(".local/share/SLSsteam/config.yaml");
        if local_share_cfg.exists() {
            add(local_share_cfg);
        }
    }
    paths
}

pub fn configure_all_slssteam_configs() -> Result<(), String> {
    let _ = ensure_cloud_redirect_config();
    let mut first_err = None;
    for p in get_slssteam_config_paths() {
        if p.exists() || p.to_string_lossy().ends_with(".config/SLSsteam/config.yaml") {
            if let Err(e) = configure_slssteam_config(&p) {
                if first_err.is_none() {
                    first_err = Some(e);
                }
            }
        }
    }
    match first_err {
        Some(e) => Err(e),
        None => Ok(()),
    }
}

pub fn patch_lua_tools_store_header(luatools_dir: &Path) {
    let js_path = luatools_dir.join("public/luatools.js");
    let Ok(s) = fs::read_to_string(&js_path) else {
        return;
    };
    if s.contains("function findStoreHeader()") {
        return;
    }
    let target = "    // Store Header Button Logic (always visible)\n    const headerContainer = document.querySelector(\"._1wn1lBlAzl3HMRqS1llwie\");";
    let replacement = r#"  function findStoreHeader() {
    const known = document.querySelector("._1wn1lBlAzl3HMRqS1llwie");
    if (known) return known;
    const search = document.querySelector('form[role="search"]');
    const wishlist = document.querySelector('a[href*="/wishlist"]');
    if (!search || !wishlist) return null;
    const chain = new Set();
    for (let el = search; el; el = el.parentElement) chain.add(el);
    for (let el = wishlist; el; el = el.parentElement) {
      if (chain.has(el)) return el;
    }
    return null;
  }

    // Store Header Button Logic (always visible)
    const headerContainer = findStoreHeader();"#;
    if s.contains(target) {
        let _ = fs::write(&js_path, s.replacen(target, replacement, 1));
    }
}

pub fn patch_lua_tools_alert(luatools_dir: &Path) {
    let js_path = luatools_dir.join("public/luatools.js");
    let Ok(s) = fs::read_to_string(&js_path) else {
        return;
    };
    if s.contains("white-space:pre-wrap;") {
        return;
    }
    let target = "color:${alertModalColors.textSecondary};text-align:center;`;";
    let replacement =
        "color:${alertModalColors.textSecondary};text-align:center;white-space:pre-wrap;`;";
    if s.contains(target) {
        let _ = fs::write(&js_path, s.replacen(target, replacement, 1));
    }
}

pub fn patch_lua_tools_auto_update(luatools_dir: &Path) {
    let lua_path = luatools_dir.join("backend/auto_update.lua");
    let Ok(s) = fs::read_to_string(&lua_path) else {
        return;
    };
    if s.contains("Managed by stm (Steam Tool Manager)") {
        return;
    }
    let target = "function auto_update.check_for_updates_now()";
    let replacement = r#"function auto_update.check_for_updates_now()
    local ver = utils.get_plugin_version() or "2.9"
    return {
        success = true,
        message = "LuaTools v" .. tostring(ver) .. " is up-to-date.\n\nManaged by stm (Steam Tool Manager).\nUse 'stm install' or 'stm update' in your terminal to update or repair your setup."
    }
end

function auto_update._unused_check_for_updates_now()"#;
    if s.contains(target) {
        let _ = fs::write(&lua_path, s.replacen(target, replacement, 1));
    }
}

pub fn patch_lua_tools(luatools_dir: &Path) {
    patch_lua_tools_store_header(luatools_dir);
    patch_lua_tools_alert(luatools_dir);
    patch_lua_tools_auto_update(luatools_dir);
}

pub const CLEAN_ABOUT_JS: &str = r#"// LM-FRAGMENT About tab (renderAbout): dynamic stm manifest status
// LM-FRAGMENT source fragment of lumen_menu, assembled in order into ONE IIFE
// LM-FRAGMENT by boot.lua (read_menu_js). Not a standalone module. See 01-core.js.

  function renderAbout(body) {
    body.textContent = "";

    var intro = document.createElement("div");
    intro.className = "lumen-about-intro";
    intro.textContent = "Installed component versions and active environment:";
    body.appendChild(intro);

    // ── versions list ────────────────────────────────────────────────────────
    var list = document.createElement("div");
    body.appendChild(list);

    call("GetAboutVersions", {}).then(function (res) {
      var data = typeof res === "string" ? JSON.parse(res) : res;
      var comps = (data && data.components) ? data.components : [];

      comps.forEach(function (c) {
        var row = document.createElement("div");
        row.className = "lumen-about-ver";

        var left = document.createElement("div");
        left.style.cssText = "flex:1;min-width:0;";
        var nm = document.createElement("div");
        nm.className = "nm";
        nm.textContent = c.name;
        left.appendChild(nm);

        var vv = document.createElement("div");
        vv.className = "vv";
        var verStr = "Version: " + (c.version || c.installed || "Active");
        if (c.details) {
          verStr += " (" + c.details + ")";
        }
        vv.textContent = verStr;
        left.appendChild(vv);
        row.appendChild(left);

        var right = document.createElement("span");
        right.className = "lumen-about-right";
        var pill = document.createElement("span");
        pill.className = "lumen-about-state cur";
        pill.textContent = c.status || "active";
        right.appendChild(pill);
        row.appendChild(right);

        list.appendChild(row);
      });
    }).catch(function () {
      var errRow = document.createElement("div");
      errRow.className = "lumen-about-ver";
      errRow.textContent = "Run 'stm install' to verify component status.";
      list.appendChild(errRow);
    });

    // ── stm management card ──────────────────────────────────────────────────
    var card = document.createElement("div");
    card.className = "lumen-about-act";
    card.style.cssText = "margin-top:16px;padding:14px;border-radius:6px;background:rgba(255,255,255,0.04);border:1px solid rgba(255,255,255,0.08);";

    var txt = document.createElement("div");
    txt.className = "txt";
    var at = document.createElement("div");
    at.className = "at";
    at.style.cssText = "font-weight:600;font-size:14px;margin-bottom:6px;color:#89b4fa;";
    at.textContent = "Managed by stm (Steam Tool Manager)";
    var ad = document.createElement("div");
    ad.className = "ad";
    ad.style.cssText = "font-size:12px;opacity:0.85;line-height:1.5;";
    ad.textContent = "Tools are managed by stm. Use 'stm install' in your terminal to update or repair your setup.";
    txt.appendChild(at);
    txt.appendChild(ad);
    card.appendChild(txt);
    body.appendChild(card);

    // ── credits footer ───────────────────────────────────────────────────────
    var credit = document.createElement("div");
    credit.className = "lumen-about-credit";
    credit.style.cssText = "margin-top:14px;font-size:11px;opacity:0.6;";
    credit.textContent = "Special thanks to upstream maintainers: Swwapys & Rafie-kun.";
    body.appendChild(credit);
  }
"#;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn configure_slssteam_config_sets_required_flags() {
        let dir = tempdir().unwrap();
        let cfg = dir.path().join("config.yaml");
        fs::write(
            &cfg,
            "DisableCloud: yes\nPlayNotOwnedGames: no\nUseWhitelist: yes\n",
        )
        .unwrap();
        configure_slssteam_config(&cfg).unwrap();
        let out = fs::read_to_string(&cfg).unwrap();
        assert!(out.contains("DisableCloud: no"));
        assert!(out.contains("PlayNotOwnedGames: yes"));
        assert!(out.contains("UseWhitelist: no"));
        assert!(out.contains("DisableFamilyShareLock: yes"));
        assert!(out.contains("Achievements: yes"));
    }

    #[test]
    fn patch_lumen_sls_config_enables_play_not_owned() {
        let dir = tempdir().unwrap();
        let lua_dir = dir.path().join("lua");
        fs::create_dir_all(&lua_dir).unwrap();
        fs::write(
            lua_dir.join("slsconfig.lua"),
            "SCHEMA = {\n  { key = \"PlayNotOwnedGames\", type = \"bool\", default = false, hidden = true, level = \"advanced\" },\n}\n",
        )
        .unwrap();
        patch_lumen_sls_config(dir.path());
        let out = fs::read_to_string(lua_dir.join("slsconfig.lua")).unwrap();
        assert!(out.contains("default = true"));
        assert!(!out.contains("hidden = true"));
        assert!(out.contains(r#"level = "normal""#));
    }
}
