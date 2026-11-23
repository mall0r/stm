//! lumen_privfs: create files and directories that only their owner can touch.
//!
//! Lua API:
//!   lumen_privfs.write(path, data [, mode]) -> true | nil, errmsg
//!   lumen_privfs.mkdir(path [, mode])       -> true | nil, errmsg
//!   lumen_privfs.is_private_dir(path)       -> true | false, reason

use mlua::prelude::*;
use std::ffi::CString;
use std::io::Error;

fn push_errno(lua: &Lua, what: &str, err: Error) -> LuaResult<LuaMultiValue> {
    let msg = lua.create_string(format!("{what}: {err}"))?;
    Ok(LuaMultiValue::from_vec(vec![
        LuaValue::Nil,
        LuaValue::String(msg),
    ]))
}

fn c_path(path: &str) -> Result<CString, Error> {
    CString::new(path).map_err(|_| Error::from_raw_os_error(libc::EINVAL))
}

fn fs_write(
    lua: &Lua,
    (path, data, mode): (String, LuaString, Option<i64>),
) -> LuaResult<LuaMultiValue> {
    let mode = mode.unwrap_or(0o600) as libc::mode_t;
    let cpath = match c_path(&path) {
        Ok(c) => c,
        Err(e) => return push_errno(lua, "open", e),
    };
    let bytes = data.as_bytes();

    unsafe {
        let fd = libc::open(
            cpath.as_ptr(),
            libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
            mode as libc::c_uint,
        );
        if fd < 0 {
            return push_errno(lua, "open", Error::last_os_error());
        }

        if libc::fchmod(fd, mode) != 0 {
            let err = Error::last_os_error();
            libc::close(fd);
            libc::unlink(cpath.as_ptr());
            return push_errno(lua, "fchmod", err);
        }

        let mut written = 0usize;
        while written < bytes.len() {
            let n = libc::write(
                fd,
                bytes.as_ptr().add(written) as *const libc::c_void,
                bytes.len() - written,
            );
            if n < 0 {
                let err = Error::last_os_error();
                if err.raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                libc::close(fd);
                libc::unlink(cpath.as_ptr());
                return push_errno(lua, "write", err);
            }
            written += n as usize;
        }

        if libc::close(fd) != 0 {
            let err = Error::last_os_error();
            libc::unlink(cpath.as_ptr());
            return push_errno(lua, "close", err);
        }
    }

    Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)]))
}

fn fs_mkdir(lua: &Lua, (path, mode): (String, Option<i64>)) -> LuaResult<LuaMultiValue> {
    let mode = mode.unwrap_or(0o700) as libc::mode_t;
    let cpath = match c_path(&path) {
        Ok(c) => c,
        Err(e) => return push_errno(lua, "mkdir", e),
    };

    unsafe {
        if libc::mkdir(cpath.as_ptr(), mode) != 0 {
            return push_errno(lua, "mkdir", Error::last_os_error());
        }
        if libc::chmod(cpath.as_ptr(), mode) != 0 {
            let err = Error::last_os_error();
            libc::rmdir(cpath.as_ptr());
            return push_errno(lua, "chmod", err);
        }
    }

    Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)]))
}

fn fs_is_private_dir(lua: &Lua, path: String) -> LuaResult<LuaMultiValue> {
    let cpath = match c_path(&path) {
        Ok(c) => c,
        Err(_) => {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("missing")?),
            ]));
        }
    };

    unsafe {
        let mut st: libc::stat = std::mem::zeroed();
        if libc::lstat(cpath.as_ptr(), &mut st) != 0 {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("missing")?),
            ]));
        }
        if (st.st_mode & libc::S_IFMT) == libc::S_IFLNK {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("symlink")?),
            ]));
        }
        if (st.st_mode & libc::S_IFMT) != libc::S_IFDIR {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("not a directory")?),
            ]));
        }
        if st.st_uid != libc::geteuid() {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("wrong owner")?),
            ]));
        }
        if (st.st_mode & (libc::S_IRWXG | libc::S_IRWXO)) != 0 {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(false),
                LuaValue::String(lua.create_string("accessible to others")?),
            ]));
        }
    }

    Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)]))
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;
    tbl.set("write", lua.create_function(fs_write)?)?;
    tbl.set("mkdir", lua.create_function(fs_mkdir)?)?;
    tbl.set("is_private_dir", lua.create_function(fs_is_private_dir)?)?;
    Ok(tbl)
}
