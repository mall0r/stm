//! Client for CloudRedirect's private, read-only shortcut readiness socket.
use mlua::prelude::*;
use std::fs::{self, File, OpenOptions};
use std::io::{BufRead, BufReader};
use std::mem::{size_of, zeroed};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::fs::{FileTypeExt, MetadataExt, OpenOptionsExt};
use std::path::Path;

fn peer_pid(socket: &OwnedFd, uid: libc::uid_t) -> Option<libc::pid_t> {
    let mut cred: libc::ucred = unsafe { zeroed() };
    let mut len = size_of::<libc::ucred>() as libc::socklen_t;
    let rc = unsafe {
        libc::getsockopt(
            socket.as_raw_fd(),
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            (&mut cred as *mut libc::ucred).cast(),
            &mut len,
        )
    };
    (rc == 0 && len as usize == size_of::<libc::ucred>() && cred.uid == uid && cred.pid > 0)
        .then_some(cred.pid)
}

fn native_peer(pid: libc::pid_t, steam_root: &Path) -> Option<()> {
    let proc = Path::new("/proc").join(pid.to_string());
    let root = fs::canonicalize(steam_root).ok()?;
    let exe = fs::read_link(proc.join("exe")).ok()?;
    if !exe.starts_with(root) || exe.file_name()? != "steam" {
        return None;
    }

    // Twinverse instances can have identical HOME path strings and share /proc.
    let home = std::env::var_os("HOME")?;
    let rel_home = Path::new(&home).strip_prefix("/").ok()?;
    let ours = fs::metadata(&home).ok()?;
    let theirs = fs::metadata(proc.join("root").join(rel_home)).ok()?;
    if (ours.dev(), ours.ino()) != (theirs.dev(), theirs.ino()) {
        return None;
    }

    BufReader::new(File::open(proc.join("maps")).ok()?)
        .lines()
        .map_while(Result::ok)
        .any(|line| line.ends_with("/cloud_redirect.so"))
        .then_some(())
}

fn connect(config_dir: &Path, uid: libc::uid_t) -> Option<OwnedFd> {
    if !config_dir.is_absolute() {
        return None;
    }
    let dir = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(config_dir.join("shortcut-ready"))
        .ok()?;
    let meta = dir.metadata().ok()?;
    if meta.uid() != uid || meta.mode() & 0o7777 != 0o700 {
        return None;
    }
    // Pin the verified directory through connect, and avoid sun_path limits on
    // long HOME/XDG paths. SO_PEERCRED below verifies the actual connected peer.
    let path = format!("/proc/self/fd/{}/query.sock", dir.as_raw_fd());
    let meta = fs::symlink_metadata(&path).ok()?;
    if !meta.file_type().is_socket() || meta.uid() != uid || meta.mode() & 0o7777 != 0o600 {
        return None;
    }
    let fd = unsafe {
        libc::socket(
            libc::AF_UNIX,
            libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
            0,
        )
    };
    if fd < 0 {
        return None;
    }
    let socket = unsafe { OwnedFd::from_raw_fd(fd) };
    let mut addr: libc::sockaddr_un = unsafe { zeroed() };
    addr.sun_family = libc::AF_UNIX as libc::sa_family_t;
    for (dst, src) in addr.sun_path.iter_mut().zip(path.bytes()) {
        *dst = src as libc::c_char;
    }
    let rc = unsafe {
        libc::connect(
            fd,
            (&addr as *const libc::sockaddr_un).cast(),
            size_of::<libc::sockaddr_un>() as libc::socklen_t,
        )
    };
    (rc == 0).then_some(socket)
}

fn query(socket: OwnedFd, account: u32, app: u32) -> bool {
    let mut request = [0u8; 8];
    request[..4].copy_from_slice(&account.to_be_bytes());
    request[4..].copy_from_slice(&app.to_be_bytes());
    let fd = socket.as_raw_fd();
    let mut input = libc::pollfd {
        fd,
        events: libc::POLLIN,
        revents: 0,
    };
    let mut reply = [0u8; 8];
    unsafe {
        libc::send(
            fd,
            request.as_ptr().cast(),
            request.len(),
            libc::MSG_NOSIGNAL,
        ) == request.len() as isize
            && libc::poll(&mut input, 1, 250) == 1
            && input.revents & libc::POLLIN != 0
            && libc::recv(fd, reply.as_mut_ptr().cast(), reply.len(), libc::MSG_TRUNC)
                == reply.len() as isize
            && reply == request
    }
}

fn ready(config_dir: &Path, steam_root: &Path, account: u32, app: u32) -> Option<bool> {
    if account == 0 || app & 0x8000_0000 == 0 {
        return None;
    }
    let uid = unsafe { libc::geteuid() };
    let socket = connect(config_dir, uid)?;
    native_peer(peer_pid(&socket, uid)?, steam_root)?;
    Some(query(socket, account, app))
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;
    tbl.set(
        "ready",
        lua.create_function(
            |_, (config_dir, steam_root, account, app): (String, String, u32, u32)| {
                Ok(
                    ready(Path::new(&config_dir), Path::new(&steam_root), account, app)
                        == Some(true),
                )
            },
        )?,
    )?;
    Ok(tbl)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn requires_exact_reply_packet() {
        const ACCOUNT: u32 = 77;
        const APP: u32 = 0xf000_0001;
        let bytes = [ACCOUNT.to_be_bytes(), APP.to_be_bytes()].concat();
        let other_account = [78u32.to_be_bytes(), APP.to_be_bytes()].concat();
        let other_app = [ACCOUNT.to_be_bytes(), (APP + 1).to_be_bytes()].concat();
        let oversized = [bytes.as_slice(), &[0]].concat();
        for (reply, want) in [
            (bytes.as_slice(), true),
            (&bytes[..7], false),
            (&oversized, false),
            (&other_account, false),
            (&other_app, false),
        ] {
            let mut fds = [-1; 2];
            assert_eq!(
                unsafe {
                    libc::socketpair(
                        libc::AF_UNIX,
                        libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC,
                        0,
                        fds.as_mut_ptr(),
                    )
                },
                0
            );
            let client = unsafe { OwnedFd::from_raw_fd(fds[0]) };
            let server = unsafe { OwnedFd::from_raw_fd(fds[1]) };
            assert_eq!(
                unsafe {
                    libc::send(
                        server.as_raw_fd(),
                        reply.as_ptr().cast(),
                        reply.len(),
                        libc::MSG_NOSIGNAL,
                    )
                },
                reply.len() as isize
            );
            assert_eq!(query(client, ACCOUNT, APP), want);
        }
    }
}
