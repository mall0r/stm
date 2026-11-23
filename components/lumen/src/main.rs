//! Lumen entrypoint (pure Rust): boot Lua 5.4, expose native Rust modules
//! (`socket`, `cjson`, `lfs`, `lumen_http`, `lumen_privfs`), and run the injector loop.

mod cainfo;
mod cjson;
mod http;
mod lfs;
mod privfs;
mod socket;

use mlua::prelude::*;
use std::env;
use std::ffi::CString;
use std::fs;
use std::io::Error;
use std::os::fd::RawFd;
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

/// Keep exactly one injector attached per desktop session via kernel flock().
/// Returns Ok(Some(fd)) when acquired, Ok(None) when another instance is already running,
/// or Err(()) on fatal lock error.
fn acquire_singleton() -> Result<Option<RawFd>, ()> {
    let override_path = env::var("LUMEN_SINGLETON_LOCK").ok().filter(|s| !s.is_empty());
    let uid = unsafe { libc::getuid() };

    let mut path = if let Some(ref ov) = override_path {
        if !ov.starts_with('/') {
            eprintln!("lumen: singleton lock override must be absolute");
            return Err(());
        }
        ov.clone()
    } else {
        format!("/run/user/{uid}/lumen.lock")
    };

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
            let home = match env::var("HOME").ok().filter(|s| !s.is_empty()) {
                Some(h) => h,
                None => {
                    eprintln!("lumen: cannot locate singleton lock directory");
                    return Err(());
                }
            };
            path = format!("{home}/.local/share/Lumen/lumen.lock");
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
            let _ = libc::write(
                fd,
                pid_line.as_ptr() as *const libc::c_void,
                pid_line.len(),
            );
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
