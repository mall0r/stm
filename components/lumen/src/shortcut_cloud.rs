//! Client for CloudRedirect's private, read-only shortcut readiness and playtime socket.
use mlua::prelude::*;
use std::fs::{self, File, OpenOptions};
use std::io::{BufRead, BufReader};
use std::mem::{size_of, size_of_val, zeroed};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::fs::{FileTypeExt, MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::time::{Duration, Instant};

const PT01: u32 = 0x5054_3031;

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

enum Reply {
    Closed,
    Echo,
}

fn exchange(
    socket: OwnedFd,
    request: &[u32],
    reply: &mut [u32],
    deadline: Instant,
) -> Option<Reply> {
    let fd = socket.as_raw_fd();
    let mut input = libc::pollfd {
        fd,
        events: libc::POLLIN,
        revents: 0,
    };
    let timeout = deadline.checked_duration_since(Instant::now())?.as_millis() as libc::c_int;
    let len = size_of_val(request);
    let received = unsafe {
        if libc::send(fd, request.as_ptr().cast(), len, libc::MSG_NOSIGNAL) != len as isize
            || libc::poll(&mut input, 1, timeout) != 1
            || input.revents & libc::POLLIN == 0
        {
            return None;
        }
        libc::recv(
            fd,
            reply.as_mut_ptr().cast(),
            size_of_val(reply),
            libc::MSG_TRUNC,
        )
    };
    match received {
        0 if input.revents & libc::POLLHUP != 0 => Some(Reply::Closed),
        n if n == size_of_val(reply) as isize && reply.starts_with(request) => Some(Reply::Echo),
        _ => None,
    }
}

fn query(
    account: u32,
    app: u32,
    mut open: impl FnMut() -> Option<OwnedFd>,
) -> Option<(bool, u32, u32)> {
    let deadline = Instant::now() + Duration::from_millis(250);
    let request = [account, app, PT01].map(u32::to_be);
    let mut reply = [0; 6];
    if let Reply::Closed = exchange(open()?, &request, &mut reply, deadline)? {
        // Old listeners close on a larger request. Only EOF permits a fresh,
        // independently authenticated connection, within the original budget.
        let legacy = exchange(open()?, &request[..2], &mut [0; 2], deadline)?;
        return matches!(legacy, Reply::Echo).then_some((true, 0, 0));
    }
    let [_, _, _, ready, minutes, last_played] = reply.map(u32::from_be);
    (ready <= 1).then_some((ready == 1, minutes, last_played))
}

fn ready(config_dir: &Path, steam_root: &Path, account: u32, app: u32) -> Option<(bool, u32, u32)> {
    if account == 0 || app & 0x8000_0000 == 0 {
        return None;
    }
    let uid = unsafe { libc::geteuid() };
    query(account, app, || {
        let socket = connect(config_dir, uid)?;
        native_peer(peer_pid(&socket, uid)?, steam_root)?;
        Some(socket)
    })
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;
    tbl.set(
        "ready",
        lua.create_function(
            |_, (config_dir, steam_root, account, app): (String, String, u32, u32)| {
                Ok(
                    ready(Path::new(&config_dir), Path::new(&steam_root), account, app)
                        .unwrap_or_default(),
                )
            },
        )?,
    )?;
    Ok(tbl)
}

#[cfg(test)]
mod tests {
    use super::*;

    const ACCOUNT: u32 = 77;
    const APP: u32 = 0xf000_0001;
    const REQUEST: &[u8] = b"\0\0\0\x4d\xf0\0\0\x01PT01";

    fn pair() -> (OwnedFd, OwnedFd) {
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
        unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) }
    }

    // One reply per connection; an empty slice closes after reading the request.
    fn with_replies(replies: &[&[u8]]) -> Option<(bool, u32, u32)> {
        std::thread::scope(|scope| {
            let mut replies = replies.iter().enumerate();
            let result = query(ACCOUNT, APP, || {
                let (index, &reply) = replies.next().expect("unexpected reconnect");
                let (client, server) = pair();
                scope.spawn(move || {
                    let expected = if index == 0 { REQUEST } else { &REQUEST[..8] };
                    let fd = server.as_raw_fd();
                    let mut bytes = [0u8; 12];
                    let n = unsafe {
                        libc::recv(fd, bytes.as_mut_ptr().cast(), bytes.len(), libc::MSG_TRUNC)
                    };
                    assert_eq!(n, expected.len() as isize);
                    assert_eq!(&bytes[..expected.len()], expected);
                    if !reply.is_empty() {
                        let n = unsafe {
                            libc::send(fd, reply.as_ptr().cast(), reply.len(), libc::MSG_NOSIGNAL)
                        };
                        assert_eq!(n, reply.len() as isize);
                    }
                });
                Some(client)
            });
            assert!(replies.next().is_none(), "missing reconnect");
            result
        })
    }

    fn packet(ready: u32, minutes: u32, last_played: u32) -> Vec<u8> {
        [ACCOUNT, APP, PT01, ready, minutes, last_played]
            .map(u32::to_be_bytes)
            .concat()
    }

    #[test]
    fn pt01_playtime_is_independent_of_readiness() {
        for ready in [false, true] {
            for (minutes, last_played) in [(0, 0), (1234, 1_700_000_000), (u32::MAX, 0)] {
                let reply = packet(ready.into(), minutes, last_played);
                assert_eq!(with_replies(&[&reply]), Some((ready, minutes, last_played)));
            }
        }
    }

    #[test]
    fn malformed_pt01_never_downgrades() {
        let mut reply = packet(1, 123, 456);
        for len in [8, 12, 23] {
            assert_eq!(with_replies(&[&reply[..len]]), None);
        }
        for offset in [0, 4, 8, 12] {
            reply[offset] ^= 1;
            assert_eq!(with_replies(&[&reply]), None);
            reply[offset] ^= 1;
        }
        reply.push(0);
        assert_eq!(with_replies(&[&reply]), None);
        assert_eq!(with_replies(&[&packet(2, 123, 456)]), None);
    }

    #[test]
    fn empty_close_retries_once_and_requires_exact_legacy_echo() {
        assert_eq!(with_replies(&[&[], &REQUEST[..8]]), Some((true, 0, 0)));
        for bad in [&REQUEST[..0], &REQUEST[..7], &REQUEST[..9]] {
            assert_eq!(with_replies(&[&[], bad]), None);
        }
        for offset in [0, 4] {
            let mut bad = REQUEST[..8].to_vec();
            bad[offset] ^= 1;
            assert_eq!(with_replies(&[&[], &bad]), None);
        }
    }

    #[test]
    fn timeout_does_not_reconnect() {
        let (client, _silent_peer) = pair();
        let mut socket = Some(client);
        let result = query(ACCOUNT, APP, || {
            Some(socket.take().expect("unexpected retry"))
        });
        assert_eq!(result, None);
    }

    #[test]
    fn lua_failure_returns_all_three_defaults() {
        let lua = Lua::new();
        let ready: LuaFunction = register(&lua).unwrap().get("ready").unwrap();
        let status: (bool, u32, u32) = ready.call(("", "", 0, APP)).unwrap();
        assert_eq!(status, (false, 0, 0));
    }
}
