//! Pure-Rust LuaFileSystem (lfs) compatible module.
//!
//! Provides: currentdir, chdir, mkdir, rmdir, dir, attributes, symlinkattributes.

use mlua::prelude::*;
use std::fs::{self, Metadata};
use std::os::unix::fs::{FileTypeExt, MetadataExt};
use std::path::Path;

fn mode_name(meta: &Metadata) -> &'static str {
    let ft = meta.file_type();
    if ft.is_file() {
        "file"
    } else if ft.is_dir() {
        "directory"
    } else if ft.is_symlink() {
        "link"
    } else if ft.is_fifo() {
        "named pipe"
    } else if ft.is_socket() {
        "socket"
    } else if ft.is_char_device() {
        "char device"
    } else if ft.is_block_device() {
        "block device"
    } else {
        "other"
    }
}

fn permissions_string(mode: u32) -> String {
    let bits = [
        (0o400, 'r'),
        (0o200, 'w'),
        (0o100, 'x'),
        (0o040, 'r'),
        (0o020, 'w'),
        (0o010, 'x'),
        (0o004, 'r'),
        (0o002, 'w'),
        (0o001, 'x'),
    ];
    bits.iter()
        .map(|&(mask, ch)| if (mode & mask) != 0 { ch } else { '-' })
        .collect()
}

fn attr_value(lua: &Lua, path: &str, follow: bool, meta: &Metadata, field: &str) -> LuaResult<LuaValue> {
    match field {
        "mode" => Ok(LuaValue::String(lua.create_string(mode_name(meta))?)),
        "target" if !follow => {
            if meta.file_type().is_symlink() {
                match fs::read_link(path) {
                    Ok(t) => Ok(LuaValue::String(lua.create_string(t.to_string_lossy().as_ref())?)),
                    Err(_) => Ok(LuaValue::Nil),
                }
            } else {
                Ok(LuaValue::Nil)
            }
        }
        "permissions" => Ok(LuaValue::String(
            lua.create_string(&permissions_string(meta.mode()))?,
        )),
        "size" => Ok(LuaValue::Integer(meta.len() as i64)),
        "modification" => Ok(LuaValue::Integer(meta.mtime())),
        "access" => Ok(LuaValue::Integer(meta.atime())),
        "change" => Ok(LuaValue::Integer(meta.ctime())),
        "uid" => Ok(LuaValue::Integer(meta.uid() as i64)),
        "gid" => Ok(LuaValue::Integer(meta.gid() as i64)),
        "ino" => Ok(LuaValue::Integer(meta.ino() as i64)),
        "dev" => Ok(LuaValue::Integer(meta.dev() as i64)),
        "rdev" => Ok(LuaValue::Integer(meta.rdev() as i64)),
        "nlink" => Ok(LuaValue::Integer(meta.nlink() as i64)),
        "blksize" => Ok(LuaValue::Integer(meta.blksize() as i64)),
        "blocks" => Ok(LuaValue::Integer(meta.blocks() as i64)),
        other => Err(LuaError::RuntimeError(format!(
            "invalid attribute name '{other}'"
        ))),
    }
}

fn fill_attrs(lua: &Lua, path: &str, follow: bool, meta: &Metadata, target: Option<LuaTable>) -> LuaResult<LuaTable> {
    let tbl = match target {
        Some(t) => t,
        None => lua.create_table()?,
    };
    for field in [
        "mode",
        "permissions",
        "size",
        "modification",
        "access",
        "change",
        "uid",
        "gid",
        "ino",
        "dev",
        "rdev",
        "nlink",
        "blksize",
        "blocks",
    ] {
        tbl.set(field, attr_value(lua, path, follow, meta, field)?)?;
    }
    if !follow && meta.file_type().is_symlink() {
        tbl.set("target", attr_value(lua, path, follow, meta, "target")?)?;
    }
    Ok(tbl)
}

fn attributes_impl(
    lua: &Lua,
    follow: bool,
    path: String,
    selector: Option<LuaValue>,
) -> LuaResult<LuaMultiValue> {
    let res = if follow {
        fs::metadata(&path)
    } else {
        fs::symlink_metadata(&path)
    };
    let meta = match res {
        Ok(m) => m,
        Err(e) => {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(format!("cannot obtain information from file '{path}': {e}"))?),
            ]));
        }
    };
    match selector {
        None | Some(LuaValue::Nil) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Table(
            fill_attrs(lua, &path, follow, &meta, None)?,
        )])),
        Some(LuaValue::String(s)) => {
            let field = s.to_str()?;
            Ok(LuaMultiValue::from_vec(vec![attr_value(lua, &path, follow, &meta, &field)?]))
        }
        Some(LuaValue::Table(t)) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Table(
            fill_attrs(lua, &path, follow, &meta, Some(t))?,
        )])),
        Some(_) => Err(LuaError::RuntimeError(
            "bad argument #2 to 'attributes' (string or table expected)".into(),
        )),
    }
}

struct DirIter {
    entries: Vec<String>,
    index: usize,
}

impl LuaUserData for DirIter {
    fn add_methods<M: LuaUserDataMethods<Self>>(methods: &mut M) {
        methods.add_method_mut("next", |_, this, ()| {
            if this.index < this.entries.len() {
                let s = this.entries[this.index].clone();
                this.index += 1;
                Ok(Some(s))
            } else {
                Ok(None)
            }
        });
        methods.add_method_mut("close", |_, this, ()| {
            this.index = this.entries.len();
            Ok(())
        });
    }
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;

    tbl.set(
        "currentdir",
        lua.create_function(|lua, ()| match std::env::current_dir() {
            Ok(p) => Ok(LuaMultiValue::from_vec(vec![LuaValue::String(
                lua.create_string(p.to_string_lossy().as_ref())?,
            )])),
            Err(e) => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e.to_string())?),
            ])),
        })?,
    )?;

    tbl.set(
        "chdir",
        lua.create_function(|lua, path: String| match std::env::set_current_dir(&path) {
            Ok(()) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)])),
            Err(e) => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(format!(
                    "Unable to change working directory to '{path}': {e}"
                ))?),
            ])),
        })?,
    )?;

    tbl.set(
        "mkdir",
        lua.create_function(|lua, path: String| match fs::create_dir(&path) {
            Ok(()) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)])),
            Err(e) => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e.to_string())?),
            ])),
        })?,
    )?;

    tbl.set(
        "rmdir",
        lua.create_function(|lua, path: String| match fs::remove_dir(&path) {
            Ok(()) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(true)])),
            Err(e) => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e.to_string())?),
            ])),
        })?,
    )?;

    tbl.set(
        "attributes",
        lua.create_function(|lua, (path, sel): (String, Option<LuaValue>)| {
            attributes_impl(lua, true, path, sel)
        })?,
    )?;

    tbl.set(
        "symlinkattributes",
        lua.create_function(|lua, (path, sel): (String, Option<LuaValue>)| {
            attributes_impl(lua, false, path, sel)
        })?,
    )?;

    tbl.set(
        "realpath",
        lua.create_function(|lua, path: String| match fs::canonicalize(&path) {
            Ok(p) => Ok(LuaMultiValue::from_vec(vec![LuaValue::String(
                lua.create_string(p.to_string_lossy().as_ref())?,
            )])),
            Err(e) => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e.to_string())?),
            ])),
        })?,
    )?;

    // lfs.dir(path) raises on missing/unreadable directories, matching LuaFileSystem.
    tbl.set(
        "dir",
        lua.create_function(|lua, path: String| {
            let rd = fs::read_dir(Path::new(&path)).map_err(|e| {
                LuaError::RuntimeError(format!("cannot open {path}: {e}"))
            })?;
            let mut entries = vec![".".to_string(), "..".to_string()];
            for item in rd {
                if let Ok(entry) = item {
                    entries.push(entry.file_name().to_string_lossy().into_owned());
                }
            }
            let ud = lua.create_userdata(DirIter { entries, index: 0 })?;
            let next_fn = lua.create_function(|_, ud: LuaAnyUserData| {
                let mut iter = ud.borrow_mut::<DirIter>()?;
                if iter.index < iter.entries.len() {
                    let s = iter.entries[iter.index].clone();
                    iter.index += 1;
                    Ok(Some(s))
                } else {
                    Ok(None)
                }
            })?;
            Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Function(next_fn),
                LuaValue::UserData(ud),
            ]))
        })?,
    )?;

    Ok(tbl)
}
