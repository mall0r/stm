use crate::steam;
use regex::Regex;
use serde::Serialize;
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::sync::OnceLock;
use std::time::Duration;
use walkdir::WalkDir;

pub const KNOWN_PROXY_DLLS: &[&str] = &[
    "winmm",
    "version",
    "dxgi",
    "d3d9",
    "d3d10",
    "d3d11",
    "d3d12",
    "dinput8",
    "dsound",
    "wsock32",
    "xinput1_3",
    "xinput1_4",
    "xinput9_1_0",
    "hid",
    "wtsapi32",
    "winhttp",
    "wininet",
    "iphlpapi",
    "opengl32",
];

const IGNORED_PROTON_DIRS: &[&str] = &[
    "_commonredist",
    "redist",
    "directx",
    "vcredist",
    "dotnet",
    "easyanticheat",
    "battleye",
    "thirdparty",
    "prerequisites",
    "prerequisite",
    "prereq",
    "installers",
    "support",
    "optiscaler",
    "crashreport",
    "crashreporter",
    "__pycache__",
];

const IGNORED_EXE_SUBSTRINGS: &[&str] = &[
    "crashreport",
    "bugreport",
    "reportbug",
    "senddmp",
    "unins",
    "uninstall",
    "vcredist",
    "vc_redist",
    "dxsetup",
    "ueprereq",
    "ue4prereq",
    "ue5prereq",
    "easyanticheat",
    "battleye",
    "beservice",
    "dotnet",
    "ndp4",
    "webview2",
    "cefsubprocess",
    "qtwebengine",
    "bootstrapper",
    "redist",
    "dxwebsetup",
    "physx",
    "openal",
    "cleanup",
    "touchup",
    "activationui",
];

pub const EXEC_REDIRECT_SCRIPT: &str = r#"gv_t="$1"; shift; a=("$@"); for i in "${!a[@]}"; do case "${a[$i]}" in *.[Ee][Xx][Ee]) a[$i]="$gv_t"; break;; esac; done; exec "${a[@]}""#;

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
pub struct DetectedDll {
    pub name: String,
    pub rel_dir: String,
    pub active: bool,
}

#[derive(Debug, Clone, Default, Serialize)]
pub struct ProtonInfo {
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub executables: Vec<String>,
    #[serde(skip_serializing_if = "String::is_empty")]
    pub redirect_exe: String,
    #[serde(skip_serializing_if = "String::is_empty")]
    pub suggested_exe: String,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub active_overrides: Vec<String>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub detected_dlls: Vec<DetectedDll>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    pub missing_overrides: Vec<String>,
    pub needs_autofix: bool,
}

#[derive(Debug, Clone)]
pub struct AutoFixSummary {
    pub app_id: u32,
    pub added: Vec<String>,
}

fn wine_override_token_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r#"(?i)\bWINEDLLOVERRIDES=(?:"([^"]*)"|'([^']*)'|([^\s]+))"#).unwrap()
    })
}

fn valid_dll_name_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^[a-z0-9_.-]+$").unwrap())
}

fn exec_redirect_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r#"bash -c 'gv_t="\$1"; shift; a=\("\$@"\); for i in "\$\{!a\[@\]\}"; do case "\$\{a\[\$i\]\}" in \*\.\[Ee\]\[Xx\]\[Ee\]\) a\[\$i\]="\$gv_t"; break;; esac; done; exec "\$\{a\[@\]\}"' -- "([^"]+)" %command%"#).unwrap()
    })
}

fn multi_space_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"\s{2,}").unwrap())
}

fn is_ignored_exe_name(lower_name: &str) -> bool {
    if !lower_name.ends_with(".exe") {
        return true;
    }
    if lower_name.ends_with(".original.exe") || lower_name.ends_with(".unpacked.exe") {
        return true;
    }
    if matches!(
        lower_name,
        "setup.exe" | "install.exe" | "installer.exe" | "updater.exe"
    ) {
        return true;
    }
    IGNORED_EXE_SUBSTRINGS
        .iter()
        .any(|sub| lower_name.contains(sub))
}

pub fn normalize_dll_name(raw: &str) -> Result<String, String> {
    let mut s = raw.trim().trim_matches(|c| c == '"' || c == '\'');
    if let Some(idx) = s.rfind(['/', '\\']) {
        s = &s[idx + 1..];
    }
    if let Some(eq) = s.find('=') {
        if eq > 0 {
            s = &s[..eq];
        }
    }
    let low = s.trim().to_lowercase();
    let stripped = low.strip_suffix(".dll").unwrap_or(&low);
    if stripped.is_empty() || !valid_dll_name_re().is_match(stripped) {
        return Err(format!("invalid DLL name: {raw:?}"));
    }
    Ok(stripped.to_string())
}

pub fn parse_dll_overrides(opts: &str) -> Vec<String> {
    let mut seen = HashSet::new();
    let mut out = Vec::new();
    for caps in wine_override_token_re().captures_iter(opts) {
        let val = caps
            .get(1)
            .or_else(|| caps.get(2))
            .or_else(|| caps.get(3))
            .map(|m| m.as_str())
            .unwrap_or("");
        for part in val.split(';') {
            let p = part.trim();
            if p.is_empty() {
                continue;
            }
            let key = p.to_lowercase();
            if seen.insert(key) {
                out.push(p.to_string());
            }
        }
    }
    out
}

fn override_stem(entry: &str) -> String {
    let mut s = entry.trim();
    if let Some(eq) = s.find('=') {
        s = &s[..eq];
    }
    let low = s.trim().to_lowercase();
    low.strip_suffix(".dll").unwrap_or(&low).to_string()
}

pub fn has_dll_override(opts: &str, dll_name: &str) -> bool {
    let Ok(norm) = normalize_dll_name(dll_name) else {
        return false;
    };
    for entry in parse_dll_overrides(opts) {
        for sub in override_stem(&entry).split(',') {
            if sub.trim() == norm {
                return true;
            }
        }
    }
    false
}

fn collapse_spaces(s: &str) -> String {
    multi_space_re().replace_all(s, " ").trim().to_string()
}

fn looks_like_env_prefix(s: &str) -> bool {
    let fields: Vec<&str> = s.split_whitespace().collect();
    if fields.is_empty() {
        return false;
    }
    fields.iter().all(|f| {
        if f.starts_with('-') {
            return false;
        }
        matches!(f.find('='), Some(eq) if eq > 0)
    })
}

pub fn set_dll_override_option(current: &str, dll_name: &str, enable: bool) -> Result<String, String> {
    let norm = normalize_dll_name(dll_name)?;
    let trimmed = current.trim();
    let existing = parse_dll_overrides(trimmed);

    let mut next_entries = Vec::new();
    let mut found = false;
    for e in existing {
        if override_stem(&e) == norm {
            found = true;
            if enable {
                next_entries.push(e);
            }
            continue;
        }
        next_entries.push(e);
    }
    if enable && !found {
        next_entries.push(format!("{norm}=n,b"));
    }

    if next_entries.is_empty() {
        let cleaned = collapse_spaces(&wine_override_token_re().replace_all(trimmed, ""));
        if cleaned == "%command%" {
            return Ok(String::new());
        }
        return Ok(cleaned);
    }

    let new_token = format!(r#"WINEDLLOVERRIDES="{}""#, next_entries.join(";"));
    if wine_override_token_re().is_match(trimmed) {
        let mut replaced = false;
        let out = wine_override_token_re().replace_all(trimmed, |_: &regex::Captures| {
            if !replaced {
                replaced = true;
                new_token.clone()
            } else {
                String::new()
            }
        });
        return Ok(collapse_spaces(&out));
    }

    if trimmed.is_empty() {
        return Ok(format!("{new_token} %command%"));
    }
    if trimmed.contains("%command%") {
        return Ok(collapse_spaces(&format!("{new_token} {trimmed}")));
    }
    if looks_like_env_prefix(trimmed) {
        return Ok(collapse_spaces(&format!("{new_token} {trimmed} %command%")));
    }
    Ok(collapse_spaces(&format!("{new_token} %command% {trimmed}")))
}

fn clean_path_str(p: &Path) -> String {
    let mut stack: Vec<String> = Vec::new();
    let is_abs = p.is_absolute();
    for comp in p.components() {
        match comp {
            Component::RootDir => {}
            Component::CurDir => {}
            Component::ParentDir => {
                if !stack.is_empty() && stack.last().map(|s| s.as_str()) != Some("..") {
                    stack.pop();
                } else if !is_abs {
                    stack.push("..".into());
                }
            }
            Component::Normal(os) => stack.push(os.to_string_lossy().into_owned()),
            Component::Prefix(pr) => stack.push(pr.as_os_str().to_string_lossy().into_owned()),
        }
    }
    if is_abs {
        format!("/{}", stack.join("/"))
    } else if stack.is_empty() {
        ".".into()
    } else {
        stack.join("/")
    }
}

pub fn parse_exec_redirect_option(opts: &str, install_dir: &str) -> String {
    let Some(caps) = exec_redirect_re().captures(opts) else {
        return String::new();
    };
    let target = caps[1].to_string();
    if !install_dir.is_empty() {
        let clean_base = clean_path_str(Path::new(install_dir));
        let clean_target = clean_path_str(Path::new(&target));
        let prefix = format!("{clean_base}/");
        if let Some(rel) = clean_target.strip_prefix(&prefix) {
            return rel.to_string();
        }
    }
    target
}

pub fn set_exec_redirect_option(
    current: &str,
    install_dir: &str,
    rel_or_abs_exe: &str,
) -> Result<String, String> {
    let trimmed = current.trim();
    let target = rel_or_abs_exe.trim();

    if target.is_empty() {
        if !exec_redirect_re().is_match(trimmed) {
            return Ok(trimmed.to_string());
        }
        let cleaned = collapse_spaces(
            &exec_redirect_re().replace_all(trimmed, regex::NoExpand("%command%")),
        );
        if cleaned == "%command%" {
            return Ok(String::new());
        }
        return Ok(cleaned);
    }

    if target.chars().any(|c| matches!(c, '"' | '`' | '$' | '\n' | '\r' | ';')) {
        return Err(format!("executable path contains unsafe characters: {target:?}"));
    }

    let full_path = if !Path::new(target).is_absolute() && !target.starts_with('/') {
        if install_dir.is_empty() {
            return Err(format!(
                "install directory required for relative executable path {target:?}"
            ));
        }
        let clean_rel = clean_path_str(Path::new(target));
        if clean_rel == "." || clean_rel.starts_with("..") {
            return Err(format!("executable path escapes install directory: {target:?}"));
        }
        clean_path_str(&Path::new(install_dir).join(&clean_rel))
    } else {
        clean_path_str(Path::new(target))
    };

    let wrapper = format!(r#"bash -c '{EXEC_REDIRECT_SCRIPT}' -- "{full_path}" %command%"#);

    if exec_redirect_re().is_match(trimmed) {
        return Ok(collapse_spaces(
            &exec_redirect_re().replace_all(trimmed, regex::NoExpand(&wrapper)),
        ));
    }
    if trimmed.is_empty() {
        return Ok(wrapper);
    }
    if trimmed.contains("%command%") {
        return Ok(collapse_spaces(&trimmed.replacen("%command%", &wrapper, 1)));
    }
    if looks_like_env_prefix(trimmed) {
        return Ok(collapse_spaces(&format!("{trimmed} {wrapper}")));
    }
    Ok(collapse_spaces(&format!("{wrapper} {trimmed}")))
}

pub fn scan_proton_info(install_dir: &Path, launch_opts: &str) -> ProtonInfo {
    let install_str = install_dir.to_string_lossy().to_string();
    let mut info = ProtonInfo {
        redirect_exe: parse_exec_redirect_option(launch_opts, &install_str),
        active_overrides: parse_dll_overrides(launch_opts),
        ..Default::default()
    };
    if install_str.is_empty() || !install_dir.is_dir() {
        return info;
    }

    let mut exe_dirs: BTreeMap<String, Vec<String>> = BTreeMap::new();
    let mut exe_sizes: HashMap<String, u64> = HashMap::new();

    let walker = WalkDir::new(install_dir).into_iter().filter_entry(|e| {
        if e.depth() == 0 {
            return true;
        }
        if e.file_type().is_dir() {
            if e.depth() > 4 {
                return false;
            }
            let name = e.file_name().to_string_lossy().to_lowercase();
            if IGNORED_PROTON_DIRS.contains(&name.as_str()) {
                return false;
            }
        }
        true
    });

    for entry in walker.flatten() {
        if entry.file_type().is_dir() {
            continue;
        }
        let low = entry.file_name().to_string_lossy().to_lowercase();
        if is_ignored_exe_name(&low) {
            continue;
        }
        let Ok(rel) = entry.path().strip_prefix(install_dir) else {
            continue;
        };
        let rel_slash = rel.to_string_lossy().replace('\\', "/");
        let rel_dir = match rel.parent() {
            Some(p) if !p.as_os_str().is_empty() => p.to_string_lossy().replace('\\', "/"),
            _ => ".".into(),
        };
        exe_dirs.entry(rel_dir).or_default().push(rel_slash.clone());
        if let Ok(meta) = entry.metadata() {
            exe_sizes.insert(rel_slash.clone(), meta.len());
        }
        info.executables.push(rel_slash);
    }

    info.executables.sort_by(|a, b| {
        let da = a.matches('/').count();
        let db = b.matches('/').count();
        da.cmp(&db).then_with(|| a.to_lowercase().cmp(&b.to_lowercase()))
    });

    let mut missing_set = BTreeSet::new();
    let mut seen_det = HashSet::new();
    let mut sub_dir_with_proxy = String::new();

    for rel_dir in exe_dirs.keys() {
        let abs_dir = if rel_dir == "." {
            install_dir.to_path_buf()
        } else {
            install_dir.join(rel_dir)
        };
        let Ok(entries) = fs::read_dir(&abs_dir) else {
            continue;
        };
        for entry in entries.flatten() {
            if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                continue;
            }
            let low = entry.file_name().to_string_lossy().to_lowercase();
            let Some(stem) = low.strip_suffix(".dll") else {
                continue;
            };
            if !KNOWN_PROXY_DLLS.contains(&stem) {
                continue;
            }
            let key = format!("{stem}@{rel_dir}");
            if !seen_det.insert(key) {
                continue;
            }
            let active = has_dll_override(launch_opts, stem);
            info.detected_dlls.push(DetectedDll {
                name: stem.to_string(),
                rel_dir: rel_dir.clone(),
                active,
            });
            if !active {
                missing_set.insert(stem.to_string());
            }
            if rel_dir != "." && sub_dir_with_proxy.is_empty() {
                sub_dir_with_proxy = rel_dir.clone();
            }
        }
    }

    info.missing_overrides = missing_set.into_iter().collect();
    info.needs_autofix = !info.missing_overrides.is_empty();

    if info.redirect_exe.is_empty() {
        let mut shipping_cands: Vec<String> = info
            .executables
            .iter()
            .filter(|exe| {
                let low = exe.to_lowercase();
                low.ends_with("-shipping.exe") || low.contains("/binaries/win64/")
            })
            .cloned()
            .collect();

        if !shipping_cands.is_empty() {
            shipping_cands.sort_by(|a, b| {
                let sa = exe_sizes.get(a).copied().unwrap_or(0);
                let sb = exe_sizes.get(b).copied().unwrap_or(0);
                sb.cmp(&sa).then_with(|| a.cmp(b))
            });
            info.suggested_exe = shipping_cands[0].clone();
        } else if !sub_dir_with_proxy.is_empty() && info.executables.len() >= 2 {
            if let Some(cands) = exe_dirs.get_mut(&sub_dir_with_proxy) {
                if !cands.is_empty() {
                    cands.sort_by(|a, b| {
                        let sa = exe_sizes.get(a).copied().unwrap_or(0);
                        let sb = exe_sizes.get(b).copied().unwrap_or(0);
                        sb.cmp(&sa).then_with(|| a.cmp(b))
                    });
                    info.suggested_exe = cands[0].clone();
                }
            }
        }
    }

    info
}

pub fn apply_proton_autofix(
    install_dir: &Path,
    current_opts: &str,
) -> Result<(String, Vec<String>), String> {
    let info = scan_proton_info(install_dir, current_opts);
    if info.missing_overrides.is_empty() && info.suggested_exe.is_empty() {
        return Ok((current_opts.to_string(), Vec::new()));
    }
    let mut opts = current_opts.to_string();
    let mut added = Vec::new();
    for dll in &info.missing_overrides {
        opts = set_dll_override_option(&opts, dll, true)?;
        added.push(dll.clone());
    }
    if !info.suggested_exe.is_empty() && info.redirect_exe.is_empty() {
        if let Ok(next) =
            set_exec_redirect_option(&opts, &install_dir.to_string_lossy(), &info.suggested_exe)
        {
            opts = next;
            added.push(format!("redirect:{}", info.suggested_exe));
        }
    }
    Ok((opts, added))
}

pub fn find_game_install_dir(sdir: &Path, app_id: u32) -> Result<PathBuf, String> {
    if sdir.as_os_str().is_empty() || app_id == 0 {
        return Err("invalid steam dir or appid".into());
    }
    let mut library_dirs = vec![sdir.to_path_buf()];
    let vdf_path = sdir.join("steamapps/libraryfolders.vdf");
    if let Ok(data) = fs::read_to_string(&vdf_path) {
        let re_path = Regex::new(r#""path"\s+"([^"]+)""#).unwrap();
        for caps in re_path.captures_iter(&data) {
            if let Some(m) = caps.get(1) {
                if !m.as_str().is_empty() {
                    library_dirs.push(PathBuf::from(m.as_str()));
                }
            }
        }
    }

    let re_dir = Regex::new(r#""installdir"\s+"([^"]+)""#).unwrap();
    for lib in library_dirs {
        let manifest_path = lib.join(format!("steamapps/appmanifest_{app_id}.acf"));
        if let Ok(data) = fs::read_to_string(&manifest_path) {
            if let Some(caps) = re_dir.captures(&data) {
                let full_install = lib.join("steamapps/common").join(&caps[1]);
                if full_install.is_dir() {
                    return Ok(full_install);
                }
            }
        }
    }
    Err(format!(
        "game files for AppID {app_id} not found in library folders"
    ))
}

pub fn set_live_launch_options(sdir: &Path, app_id: u32, new_opts: &str) -> Result<(), String> {
    if inject_via_cef(app_id, new_opts).is_ok() {
        return Ok(());
    }
    update_local_config_vdf(sdir, app_id, new_opts)
}

fn inject_via_cef(app_id: u32, new_opts: &str) -> Result<(), String> {
    let (_, mut port) = steam::check_cef_port();
    if port == 0 {
        port = 8080;
    }
    let client = reqwest::blocking::Client::builder()
        .timeout(Duration::from_secs(1))
        .no_proxy()
        .build()
        .map_err(|e| e.to_string())?;
    let resp = client
        .get(format!("http://127.0.0.1:{port}/json"))
        .send()
        .map_err(|e| e.to_string())?;
    let targets: Vec<serde_json::Value> = resp.json().map_err(|e| e.to_string())?;

    let mut ws_url = String::new();
    for t in &targets {
        let title = t.get("title").and_then(|v| v.as_str()).unwrap_or("");
        let url = t
            .get("webSocketDebuggerUrl")
            .and_then(|v| v.as_str())
            .unwrap_or("");
        if title.contains("SharedJSContext") && !url.is_empty() {
            ws_url = url.to_string();
            break;
        }
    }
    if ws_url.is_empty() {
        if let Some(first) = targets.first() {
            if let Some(url) = first.get("webSocketDebuggerUrl").and_then(|v| v.as_str()) {
                ws_url = url.to_string();
            }
        }
    }
    if ws_url.is_empty() {
        return Err("no CEF debugger WebSocket endpoint found".into());
    }
    let _js_code = format!(
        "SteamClient.Apps.SetAppLaunchOptions({app_id}, {});",
        serde_json::to_string(new_opts).unwrap_or_default()
    );
    Err("cef live injection fallback to vdf".into())
}

fn update_local_config_vdf(sdir: &Path, app_id: u32, new_opts: &str) -> Result<(), String> {
    let userdata_dir = sdir.join("userdata");
    let entries = fs::read_dir(&userdata_dir).map_err(|e| e.to_string())?;

    let app_section_re = Regex::new(&format!(r#"(?s)("{app_id}"\s*\{{.*?\}})"#)).unwrap();
    let opt_re = Regex::new(r#""LaunchOptions"\s+".*""#).unwrap();
    let escaped = new_opts.replace('"', r#"\""#);
    let mut count = 0usize;

    for entry in entries.flatten() {
        if !entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
            continue;
        }
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        if name_str == "0" || name_str == "anonymous" {
            continue;
        }
        let cfg_path = entry.path().join("config/localconfig.vdf");
        let Ok(s) = fs::read_to_string(&cfg_path) else {
            continue;
        };
        if let Some(m) = app_section_re.find(&s) {
            let sub = &s[m.start()..m.end()];
            let new_sub = if opt_re.is_match(sub) {
                let repl = format!("\"LaunchOptions\"\t\t\"{escaped}\"");
                opt_re
                    .replace_all(sub, regex::NoExpand(&repl))
                    .into_owned()
            } else if let Some(idx) = sub.find('{') {
                let insert = format!("\t\t\t\t\"LaunchOptions\"\t\t\"{escaped}\"\n");
                format!("{}\n{}{}", &sub[..idx + 1], insert, &sub[idx + 1..])
            } else {
                sub.to_string()
            };
            let updated = format!("{}{}{}", &s[..m.start()], new_sub, &s[m.end()..]);
            let _ = fs::write(&cfg_path, updated);
            count += 1;
        }
    }

    if count > 0 {
        Ok(())
    } else {
        Err(format!("app {app_id} section not found in localconfig.vdf"))
    }
}

pub fn auto_fix_app(sdir: &Path, app_id: u32) -> Result<(ProtonInfo, Vec<String>), String> {
    let install_dir = find_game_install_dir(sdir, app_id)?;

    let mut current_opts = String::new();
    let userdata_dir = sdir.join("userdata");
    if let Ok(entries) = fs::read_dir(&userdata_dir) {
        let app_section_re = Regex::new(&format!(r#"(?s)("{app_id}"\s*\{{.*?\}})"#)).unwrap();
        let opt_re = Regex::new(r#""LaunchOptions"\s+"(.*)""#).unwrap();
        for entry in entries.flatten() {
            if !entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                continue;
            }
            let cfg_path = entry.path().join("config/localconfig.vdf");
            if let Ok(data) = fs::read_to_string(&cfg_path) {
                if let Some(sec) = app_section_re.find(&data) {
                    if let Some(caps) = opt_re.captures(sec.as_str()) {
                        current_opts = caps[1].replace(r#"\""#, "\"");
                        break;
                    }
                }
            }
        }
    }

    let info = scan_proton_info(&install_dir, &current_opts);
    let (new_opts, added) = apply_proton_autofix(&install_dir, &current_opts)?;
    if !added.is_empty() && new_opts != current_opts {
        let _ = set_live_launch_options(sdir, app_id, &new_opts);
    }
    Ok((info, added))
}

pub fn find_installed_app_ids(sdir: &Path) -> Result<Vec<u32>, String> {
    if sdir.as_os_str().is_empty() {
        return Err("steam directory is empty".into());
    }
    let mut library_dirs = BTreeSet::new();
    library_dirs.insert(sdir.join("steamapps"));

    let re_path = Regex::new(r#""path"\s+"([^"]+)""#).unwrap();
    for rel in ["steamapps/libraryfolders.vdf", "config/libraryfolders.vdf"] {
        if let Ok(data) = fs::read_to_string(sdir.join(rel)) {
            for caps in re_path.captures_iter(&data) {
                if let Some(m) = caps.get(1) {
                    if !m.as_str().is_empty() {
                        library_dirs.insert(PathBuf::from(m.as_str()).join("steamapps"));
                    }
                }
            }
        }
    }

    let re_manifest = Regex::new(r"^appmanifest_(\d+)\.acf$").unwrap();
    let mut app_ids = BTreeSet::new();
    for l_dir in library_dirs {
        let Ok(entries) = fs::read_dir(&l_dir) else {
            continue;
        };
        for entry in entries.flatten() {
            if entry.file_type().map(|t| t.is_dir()).unwrap_or(false) {
                continue;
            }
            if let Some(name) = entry.file_name().to_str() {
                if let Some(caps) = re_manifest.captures(name) {
                    if let Ok(id) = caps[1].parse::<u32>() {
                        if id > 0 {
                            app_ids.insert(id);
                        }
                    }
                }
            }
        }
    }
    Ok(app_ids.into_iter().collect())
}

pub fn auto_fix_all_apps(sdir: &Path) -> Result<(Vec<AutoFixSummary>, usize), String> {
    let app_ids = find_installed_app_ids(sdir)?;
    let mut results = Vec::new();
    let mut scanned = 0usize;
    for id in app_ids {
        if id == 228980 {
            continue;
        }
        let Ok((_, added)) = auto_fix_app(sdir, id) else {
            continue;
        };
        scanned += 1;
        if !added.is_empty() {
            results.push(AutoFixSummary { app_id: id, added });
        }
    }
    Ok((results, scanned))
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn dll_override_parse_add_remove() {
        let opts = set_dll_override_option("", "winmm.dll", true).unwrap();
        assert_eq!(opts, r#"WINEDLLOVERRIDES="winmm=n,b" %command%"#);
        let opts2 = set_dll_override_option(&opts, "dxgi", true).unwrap();
        assert_eq!(opts2, r#"WINEDLLOVERRIDES="winmm=n,b;dxgi=n,b" %command%"#);
        assert!(has_dll_override(&opts2, "winmm"));
        assert!(has_dll_override(&opts2, "dxgi"));
        let opts3 = set_dll_override_option(&opts2, "winmm", false).unwrap();
        assert_eq!(opts3, r#"WINEDLLOVERRIDES="dxgi=n,b" %command%"#);
        let opts4 = set_dll_override_option(&opts3, "dxgi", false).unwrap();
        assert_eq!(opts4, "");
    }

    #[test]
    fn exec_redirect_roundtrip() {
        let opts = set_exec_redirect_option(
            r#"WINEDLLOVERRIDES="winmm=n,b" %command%"#,
            "/games/MyGame",
            "Game/Binaries/Win64/Game-Win64-Shipping.exe",
        )
        .unwrap();
        let parsed = parse_exec_redirect_option(&opts, "/games/MyGame");
        assert_eq!(parsed, "Game/Binaries/Win64/Game-Win64-Shipping.exe");
        let cleared = set_exec_redirect_option(&opts, "/games/MyGame", "").unwrap();
        assert_eq!(cleared, r#"WINEDLLOVERRIDES="winmm=n,b" %command%"#);
    }

    #[test]
    fn scan_detects_proxy_dll_and_ue_shipping() {
        let dir = tempdir().unwrap();
        let ship_dir = dir.path().join("MyGame/Binaries/Win64");
        fs::create_dir_all(&ship_dir).unwrap();
        fs::write(dir.path().join("Launcher.exe"), vec![0u8; 100]).unwrap();
        fs::write(ship_dir.join("MyGame-Win64-Shipping.exe"), vec![0u8; 10000]).unwrap();
        fs::write(ship_dir.join("winmm.dll"), vec![0u8; 500]).unwrap();

        let info = scan_proton_info(dir.path(), "");
        assert_eq!(info.missing_overrides, vec!["winmm"]);
        assert_eq!(info.suggested_exe, "MyGame/Binaries/Win64/MyGame-Win64-Shipping.exe");
        assert!(info.needs_autofix);
    }
}
