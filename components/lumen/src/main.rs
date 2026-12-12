//! Lumen entrypoint (pure Rust): boot Lua 5.4, expose native Rust modules
//! (`socket`, `cjson`, `lfs`, `lumen_http`, `lumen_privfs`), and run the injector loop.

mod cainfo;
mod cjson;
mod http;
mod lfs;
mod privfs;
mod shortcut_cloud;
mod socket;

use mlua::prelude::*;
use std::env;
use std::ffi::CString;
use std::fs;
use std::io::Error;
use std::os::fd::RawFd;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::process::ExitCode;

enum Mode {
    Run,
    Test(String),
    Eval(String),
}

fn print_usage(program: &str, to_stderr: bool) {
    let msg = format!("Usage: {program} [--help | --test <path> | --eval <javascript>]\n");
    if to_stderr {
        eprint!("{msg}");
    } else {
        print!("{msg}");
    }
}

fn decode_mountinfo_escapes(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out = String::with_capacity(s.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'\\' && i + 3 < bytes.len() {
            let (d1, d2, d3) = (bytes[i + 1], bytes[i + 2], bytes[i + 3]);
            if (b'0'..=b'7').contains(&d1)
                && (b'0'..=b'7').contains(&d2)
                && (b'0'..=b'7').contains(&d3)
            {
                let val = ((d1 - b'0') << 6) | ((d2 - b'0') << 3) | (d3 - b'0');
                out.push(val as char);
                i += 4;
                continue;
            }
        }
        out.push(bytes[i] as char);
        i += 1;
    }
    out
}

fn uid_map_is_unprivileged(uid_map: &str) -> bool {
    let mut saw_line = false;
    for line in uid_map.lines() {
        let mut parts = line.split_whitespace();
        let (Some(i), Some(o), Some(l)) = (parts.next(), parts.next(), parts.next()) else {
            continue;
        };
        let (Ok(i), Ok(o), Ok(l)) = (i.parse::<u64>(), o.parse::<u64>(), l.parse::<u64>()) else {
            continue;
        };
        saw_line = true;
        if i == 0 && o == 0 && l >= 65536 {
            return false;
        }
    }
    saw_line
}

fn is_sandboxed_process() -> bool {
    if let Ok(v) = env::var("STM_SANDBOX") {
        if matches!(v.to_ascii_lowercase().as_str(), "1" | "true" | "yes") {
            return true;
        }
    }
    for key in [
        "TWINVERSE_KWIN_INSTANCE",
        "TWINVERSE_UINPUT_SOCKET_DIR",
        "TWINVERSE_VIRTUAL_UINPUT",
    ] {
        if env::var(key).ok().is_some_and(|v| !v.is_empty()) {
            return true;
        }
    }
    if env::var("BASH_ENV")
        .ok()
        .is_some_and(|v| v.contains("/twinverse"))
    {
        return true;
    }
    let Ok(uid_map) = fs::read_to_string("/proc/self/uid_map") else {
        return false;
    };
    if !uid_map_is_unprivileged(&uid_map) {
        return false;
    }
    let Ok(home) = env::var("HOME") else {
        return false;
    };
    if home.is_empty() {
        return false;
    }
    let canon_home = fs::canonicalize(&home)
        .map(|p| p.to_string_lossy().into_owned())
        .unwrap_or(home);
    let target = canon_home.trim_end_matches('/');
    if target.is_empty() {
        return false;
    }
    let Ok(mountinfo) = fs::read_to_string("/proc/self/mountinfo") else {
        return false;
    };
    mountinfo.lines().any(|line| {
        line.split_whitespace()
            .nth(4)
            .map(|mp| decode_mountinfo_escapes(mp).trim_end_matches('/') == target)
            .unwrap_or(false)
    })
}

/// Resolve the path for Lumen's singleton lock file.
///
/// Priority:
/// 1. Explicit `LUMEN_SINGLETON_LOCK` (must be absolute).
/// 2. Explicit `LUMEN_RUNTIME_DIR` (when absolute) -> `<dir>/lumen.lock`.
/// 3. Sandboxed session (Twinverse / bwrap) -> `<HOME>/.cache/lumen-private/lumen.lock`
///    so host and multiple sandboxed instances never collide on shared `/run/user/<uid>/lumen.lock`.
/// 4. Normal host session -> `/run/user/<uid>/lumen.lock`.
fn resolve_singleton_lock_path(
    override_lock: Option<&str>,
    lumen_runtime_dir: Option<&str>,
    home: Option<&str>,
    uid: u32,
    sandboxed: bool,
) -> Result<(String, bool), &'static str> {
    if let Some(ov) = override_lock.filter(|s| !s.is_empty()) {
        if !ov.starts_with('/') {
            return Err("singleton lock override must be absolute");
        }
        return Ok((ov.to_string(), true));
    }
    if let Some(rt) = lumen_runtime_dir.filter(|s| s.starts_with('/')) {
        let base = rt.trim_end_matches('/');
        if !base.is_empty() {
            return Ok((format!("{base}/lumen.lock"), true));
        }
    }
    if sandboxed {
        if let Some(h) = home.filter(|s| s.starts_with('/')) {
            let base = h.trim_end_matches('/');
            if !base.is_empty() {
                return Ok((format!("{base}/.cache/lumen-private/lumen.lock"), true));
            }
        }
    }
    Ok((format!("/run/user/{uid}/lumen.lock"), false))
}

/// Keep exactly one injector attached per session/sandbox via kernel flock().
/// Returns Ok(Some(fd)) when acquired, Ok(None) when another instance is already running,
/// or Err(()) on fatal lock error.
fn acquire_singleton() -> Result<Option<RawFd>, ()> {
    let override_path = env::var("LUMEN_SINGLETON_LOCK")
        .ok()
        .filter(|s| !s.is_empty());
    let runtime_dir = env::var("LUMEN_RUNTIME_DIR").ok().filter(|s| !s.is_empty());
    let home = env::var("HOME").ok().filter(|s| !s.is_empty());
    let uid = unsafe { libc::getuid() };
    let sandboxed = is_sandboxed_process();

    let (mut path, custom_or_isolated) = match resolve_singleton_lock_path(
        override_path.as_deref(),
        runtime_dir.as_deref(),
        home.as_deref(),
        uid,
        sandboxed,
    ) {
        Ok(v) => v,
        Err(msg) => {
            eprintln!("lumen: {msg}");
            return Err(());
        }
    };

    if custom_or_isolated && override_path.is_none() {
        if let Some(parent) = Path::new(&path).parent() {
            let _ = fs::create_dir_all(parent);
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
        }
    }

    let open_lock = |p: &str| -> Result<RawFd, Error> {
        let cp = CString::new(p).map_err(|_| Error::from_raw_os_error(libc::EINVAL))?;
        let fd = unsafe {
            libc::open(
                cp.as_ptr(),
                libc::O_RDWR | libc::O_CREAT | libc::O_CLOEXEC | libc::O_NOFOLLOW,
                0o600 as libc::c_uint,
            )
        };
        if fd < 0 {
            Err(Error::last_os_error())
        } else {
            Ok(fd)
        }
    };

    let fd = match open_lock(&path) {
        Ok(fd) => fd,
        Err(e) if override_path.is_none() && e.raw_os_error() == Some(libc::ENOENT) => {
            let home_dir = match home {
                Some(h) => h,
                None => {
                    eprintln!("lumen: cannot locate singleton lock directory");
                    return Err(());
                }
            };
            let fallback_dir = format!("{home_dir}/.local/share/Lumen");
            let _ = fs::create_dir_all(&fallback_dir);
            path = format!("{fallback_dir}/lumen.lock");
            match open_lock(&path) {
                Ok(fd) => fd,
                Err(e2) => {
                    eprintln!("lumen: cannot open singleton lock: {e2}");
                    return Err(());
                }
            }
        }
        Err(e) => {
            eprintln!("lumen: cannot open singleton lock: {e}");
            return Err(());
        }
    };

    unsafe {
        let mut st: libc::stat = std::mem::zeroed();
        if libc::fstat(fd, &mut st) != 0
            || (st.st_mode & libc::S_IFMT) != libc::S_IFREG
            || st.st_uid != uid
        {
            eprintln!("lumen: refusing unsafe singleton lock");
            libc::close(fd);
            return Err(());
        }
        if libc::fchmod(fd, 0o600) != 0 {
            eprintln!(
                "lumen: cannot secure singleton lock: {}",
                Error::last_os_error()
            );
            libc::close(fd);
            return Err(());
        }
        if libc::flock(fd, libc::LOCK_EX | libc::LOCK_NB) != 0 {
            let err = Error::last_os_error();
            let raw = err.raw_os_error();
            libc::close(fd);
            if raw == Some(libc::EWOULDBLOCK) || raw == Some(libc::EAGAIN) {
                eprintln!("lumen: already running");
                return Ok(None);
            }
            eprintln!("lumen: cannot lock singleton file: {err}");
            return Err(());
        }
        if libc::ftruncate(fd, 0) == 0 {
            let pid_line = format!("{}\n", libc::getpid());
            let _ = libc::write(fd, pid_line.as_ptr() as *const libc::c_void, pid_line.len());
        }
    }

    Ok(Some(fd))
}

fn preload_module(lua: &Lua, name: &str, tbl: LuaTable) -> LuaResult<()> {
    let package: LuaTable = lua.globals().get("package")?;
    let loaded: LuaTable = package.get("loaded")?;
    loaded.set(name, tbl)?;
    Ok(())
}

fn run_lua_file(lua: &Lua, path: &str) -> Result<(), String> {
    let source = if path == "/dev/stdin" {
        use std::io::Read;
        let mut s = String::new();
        std::io::stdin()
            .read_to_string(&mut s)
            .map_err(|e| format!("cannot read {path}: {e}"))?;
        s
    } else {
        fs::read_to_string(path).map_err(|e| format!("cannot open {path}: {e}"))?
    };

    // Strip optional shebang on first line (matches luaL_dofile)
    let code = if source.starts_with("#!") {
        source.split_once('\n').map(|(_, rest)| rest).unwrap_or("")
    } else {
        source.as_str()
    };

    lua.load(code)
        .set_name(format!("@{path}"))
        .exec()
        .map_err(|e| e.to_string())
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().collect();
    let program = args.first().map(|s| s.as_str()).unwrap_or("lumen");

    let mode = match args.len() {
        1 => Mode::Run,
        2 if args[1] == "--help" => {
            print_usage(program, false);
            return ExitCode::SUCCESS;
        }
        3 if args[1] == "--test" => Mode::Test(args[2].clone()),
        3 if args[1] == "--eval" => Mode::Eval(args[2].clone()),
        _ => {
            print_usage(program, true);
            return ExitCode::from(2);
        }
    };

    let _lock_fd = if matches!(mode, Mode::Run) {
        match acquire_singleton() {
            Ok(Some(fd)) => Some(fd),
            Ok(None) => return ExitCode::SUCCESS,
            Err(()) => return ExitCode::FAILURE,
        }
    } else {
        None
    };

    let lua = unsafe { Lua::unsafe_new() };

    let setup = (|| -> LuaResult<()> {
        preload_module(&lua, "socket", socket::register(&lua)?)?;
        preload_module(&lua, "cjson", cjson::register(&lua)?)?;
        preload_module(&lua, "lfs", lfs::register(&lua)?)?;
        preload_module(&lua, "lumen_http", http::register(&lua)?)?;
        preload_module(&lua, "lumen_privfs", privfs::register(&lua)?)?;
        preload_module(
            &lua,
            "lumen_shortcut_cloud",
            shortcut_cloud::register(&lua)?,
        )?;

        let luadir = env::var("LUMEN_LUA_DIR").unwrap_or_else(|_| "lua".to_string());
        let package: LuaTable = lua.globals().get("package")?;
        let current_path: String = package.get("path")?;
        package.set("path", format!("{luadir}/?.lua;{current_path}"))?;
        Ok(())
    })();

    if let Err(e) = setup {
        eprintln!("lumen: failed to initialize runtime: {e}");
        return ExitCode::FAILURE;
    }

    let luadir = env::var("LUMEN_LUA_DIR").unwrap_or_else(|_| "lua".to_string());
    let res = match mode {
        Mode::Test(path) => run_lua_file(&lua, &path),
        Mode::Eval(expr) => {
            env::set_var("LUMEN_EVAL_EXPR", expr);
            run_lua_file(&lua, &format!("{luadir}/../tools/eval_shared.lua"))
        }
        Mode::Run => run_lua_file(&lua, &format!("{luadir}/boot.lua")),
    };

    if let Err(e) = res {
        eprintln!("lumen: {e}");
        return ExitCode::FAILURE;
    }

    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn singleton_lock_path_isolates_sandboxes_and_preserves_host() {
        let (p, custom) =
            resolve_singleton_lock_path(None, None, Some("/home/alice"), 1000, false).unwrap();
        assert_eq!(p, "/run/user/1000/lumen.lock");
        assert!(!custom);

        let (p, custom) =
            resolve_singleton_lock_path(None, None, Some("/home/alice"), 1000, true).unwrap();
        assert_eq!(p, "/home/alice/.cache/lumen-private/lumen.lock");
        assert!(custom);

        let (p, custom) = resolve_singleton_lock_path(
            None,
            Some("/home/alice/.cache/lumen-private"),
            Some("/home/alice"),
            1000,
            false,
        )
        .unwrap();
        assert_eq!(p, "/home/alice/.cache/lumen-private/lumen.lock");
        assert!(custom);

        let (p, custom) = resolve_singleton_lock_path(
            Some("/custom/lock"),
            Some("/home/alice/.cache/lumen-private"),
            Some("/home/alice"),
            1000,
            true,
        )
        .unwrap();
        assert_eq!(p, "/custom/lock");
        assert!(custom);

        assert!(resolve_singleton_lock_path(
            Some("relative.lock"),
            None,
            Some("/home/alice"),
            1000,
            true
        )
        .is_err());
    }
}
