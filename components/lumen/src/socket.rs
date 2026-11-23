//! Pure-Rust LuaSocket core compatible module (`socket`).
//!
//! Provides: socket.tcp(), socket.gettime(), socket.sleep(sec), socket.select(recvt, sendt, timeout).

use mlua::prelude::*;
use std::io::{self, Read, Write};
use std::net::{SocketAddr, TcpListener, TcpStream, ToSocketAddrs};
use std::os::fd::{AsRawFd, RawFd};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

enum TcpState {
    Master { reuseaddr: bool },
    Client(TcpStream),
    Server(TcpListener),
    Closed,
}

pub struct TcpSocket {
    state: TcpState,
    timeout: Option<Duration>,
    buf: Vec<u8>,
}

impl TcpSocket {
    fn new_master() -> Self {
        Self {
            state: TcpState::Master { reuseaddr: false },
            timeout: None,
            buf: Vec::new(),
        }
    }

    fn from_stream(stream: TcpStream) -> Self {
        Self {
            state: TcpState::Client(stream),
            timeout: None,
            buf: Vec::new(),
        }
    }

    fn raw_fd(&self) -> Option<RawFd> {
        match &self.state {
            TcpState::Client(s) => Some(s.as_raw_fd()),
            TcpState::Server(l) => Some(l.as_raw_fd()),
            _ => None,
        }
    }

    fn has_buffered(&self) -> bool {
        !self.buf.is_empty()
    }

    fn apply_timeout(&self) {
        match &self.state {
            TcpState::Client(s) => match self.timeout {
                Some(d) if d.is_zero() => {
                    let _ = s.set_nonblocking(true);
                }
                Some(d) => {
                    let _ = s.set_nonblocking(false);
                    let _ = s.set_read_timeout(Some(d));
                    let _ = s.set_write_timeout(Some(d));
                }
                None => {
                    let _ = s.set_nonblocking(false);
                    let _ = s.set_read_timeout(None);
                    let _ = s.set_write_timeout(None);
                }
            },
            TcpState::Server(l) => match self.timeout {
                Some(d) if d.is_zero() => {
                    let _ = l.set_nonblocking(true);
                }
                _ => {
                    let _ = l.set_nonblocking(false);
                }
            },
            _ => {}
        }
    }

    fn read_more(&mut self, max_hint: usize, deadline: Option<Instant>) -> io::Result<usize> {
        let stream = match &mut self.state {
            TcpState::Client(s) => s,
            _ => return Err(io::Error::new(io::ErrorKind::NotConnected, "closed")),
        };

        if let Some(dl) = deadline {
            let now = Instant::now();
            if now >= dl {
                return Err(io::Error::new(io::ErrorKind::TimedOut, "timeout"));
            }
            let _ = stream.set_read_timeout(Some(dl - now));
        }

        let chunk_sz = max_hint.clamp(1, 16384);
        let mut tmp = vec![0u8; chunk_sz];
        match stream.read(&mut tmp) {
            Ok(0) => Ok(0),
            Ok(n) => {
                self.buf.extend_from_slice(&tmp[..n]);
                Ok(n)
            }
            Err(e) => Err(e),
        }
    }
}

fn classify_io_err(e: &io::Error) -> String {
    match e.kind() {
        io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut => "timeout".to_string(),
        io::ErrorKind::UnexpectedEof
        | io::ErrorKind::ConnectionReset
        | io::ErrorKind::BrokenPipe
        | io::ErrorKind::NotConnected => "closed".to_string(),
        io::ErrorKind::ConnectionRefused => "connection refused".to_string(),
        _ => e.to_string(),
    }
}

fn resolve_addr(host: &str, port: u16) -> io::Result<SocketAddr> {
    let h = if host == "*" || host.is_empty() {
        "0.0.0.0"
    } else {
        host
    };
    let mut addrs = (h, port).to_socket_addrs()?;
    addrs
        .next()
        .ok_or_else(|| io::Error::new(io::ErrorKind::AddrNotAvailable, "unable to resolve host"))
}

fn bind_with_reuseaddr(addr: SocketAddr, reuseaddr: bool) -> io::Result<TcpListener> {
    if !reuseaddr {
        return TcpListener::bind(addr);
    }
    // TcpListener::bind on Unix sets SO_REUSEADDR by default in Rust std.
    TcpListener::bind(addr)
}

impl LuaUserData for TcpSocket {
    fn add_methods<M: LuaUserDataMethods<Self>>(methods: &mut M) {
        methods.add_method_mut("settimeout", |_, this, t: Option<f64>| {
            this.timeout = match t {
                None => None,
                Some(v) if v < 0.0 => None,
                Some(v) if v == 0.0 => Some(Duration::ZERO),
                Some(v) => Some(Duration::from_secs_f64(v)),
            };
            this.apply_timeout();
            Ok(1i32)
        });

        methods.add_method_mut("setoption", |lua, this, (opt, val): (String, LuaValue)| {
            match opt.as_str() {
                "reuseaddr" => {
                    let b = match val {
                        LuaValue::Boolean(b) => b,
                        _ => false,
                    };
                    if let TcpState::Master { reuseaddr } = &mut this.state {
                        *reuseaddr = b;
                    }
                    Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)]))
                }
                "tcp-nodelay" => {
                    let b = match val {
                        LuaValue::Boolean(b) => b,
                        _ => false,
                    };
                    if let TcpState::Client(s) = &this.state {
                        let _ = s.set_nodelay(b);
                    }
                    Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)]))
                }
                "keepalive" => Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)])),
                other => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(format!("unsupported option '{other}'"))?),
                ])),
            }
        });

        methods.add_method_mut("bind", |lua, this, (host, port): (String, u16)| {
            let reuse = matches!(this.state, TcpState::Master { reuseaddr: true });
            let addr = match resolve_addr(&host, port) {
                Ok(a) => a,
                Err(e) => {
                    return Ok(LuaMultiValue::from_vec(vec![
                        LuaValue::Nil,
                        LuaValue::String(lua.create_string(e.to_string())?),
                    ]));
                }
            };
            match bind_with_reuseaddr(addr, reuse) {
                Ok(listener) => {
                    this.state = TcpState::Server(listener);
                    this.apply_timeout();
                    Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)]))
                }
                Err(e) => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(e.to_string())?),
                ])),
            }
        });

        methods.add_method("listen", |lua, this, _backlog: Option<i32>| match &this.state {
            TcpState::Server(_) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)])),
            _ => Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string("not bound")?),
            ])),
        });

        methods.add_method("accept", |lua, this, ()| {
            let listener = match &this.state {
                TcpState::Server(l) => l,
                _ => {
                    return Ok(LuaMultiValue::from_vec(vec![
                        LuaValue::Nil,
                        LuaValue::String(lua.create_string("closed")?),
                    ]));
                }
            };

            // If a positive timeout is configured on the listener, poll first so accept respects it.
            if let Some(d) = this.timeout {
                if !d.is_zero() {
                    let mut pfd = libc::pollfd {
                        fd: listener.as_raw_fd(),
                        events: libc::POLLIN,
                        revents: 0,
                    };
                    let ms = d.as_millis().min(i32::MAX as u128) as libc::c_int;
                    let rc = unsafe { libc::poll(&mut pfd, 1, ms) };
                    if rc == 0 {
                        return Ok(LuaMultiValue::from_vec(vec![
                            LuaValue::Nil,
                            LuaValue::String(lua.create_string("timeout")?),
                        ]));
                    }
                }
            }

            match listener.accept() {
                Ok((stream, _)) => {
                    let _ = stream.set_nonblocking(false);
                    let ud = lua.create_userdata(TcpSocket::from_stream(stream))?;
                    Ok(LuaMultiValue::from_vec(vec![LuaValue::UserData(ud)]))
                }
                Err(e) => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(classify_io_err(&e))?),
                ])),
            }
        });

        methods.add_method_mut("connect", |lua, this, (host, port): (String, u16)| {
            let addr = match resolve_addr(&host, port) {
                Ok(a) => a,
                Err(e) => {
                    return Ok(LuaMultiValue::from_vec(vec![
                        LuaValue::Nil,
                        LuaValue::String(lua.create_string(e.to_string())?),
                    ]));
                }
            };
            let res = match this.timeout {
                Some(d) if !d.is_zero() => TcpStream::connect_timeout(&addr, d),
                _ => TcpStream::connect(addr),
            };
            match res {
                Ok(stream) => {
                    this.state = TcpState::Client(stream);
                    this.buf.clear();
                    this.apply_timeout();
                    Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(1)]))
                }
                Err(e) => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(classify_io_err(&e))?),
                ])),
            }
        });

        methods.add_method_mut(
            "send",
            |lua, this, (data, i_opt, j_opt): (LuaString, Option<isize>, Option<isize>)| {
                let bytes = data.as_bytes();
                let len = bytes.len() as isize;
                let mut start = i_opt.unwrap_or(1);
                let mut end = j_opt.unwrap_or(len);
                if start < 0 {
                    start = len + start + 1;
                }
                if end < 0 {
                    end = len + end + 1;
                }
                if start < 1 {
                    start = 1;
                }
                if end > len {
                    end = len;
                }
                if start > end || len == 0 {
                    return Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(
                        (start - 1) as i64,
                    )]));
                }

                let slice = &bytes[(start - 1) as usize..end as usize];
                let stream = match &mut this.state {
                    TcpState::Client(s) => s,
                    _ => {
                        return Ok(LuaMultiValue::from_vec(vec![
                            LuaValue::Nil,
                            LuaValue::String(lua.create_string("closed")?),
                            LuaValue::Integer((start - 1) as i64),
                        ]));
                    }
                };

                let mut sent = 0usize;
                while sent < slice.len() {
                    match stream.write(&slice[sent..]) {
                        Ok(0) => {
                            return Ok(LuaMultiValue::from_vec(vec![
                                LuaValue::Nil,
                                LuaValue::String(lua.create_string("closed")?),
                                LuaValue::Integer((start - 1) as i64 + sent as i64),
                            ]));
                        }
                        Ok(n) => sent += n,
                        Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                        Err(e) => {
                            return Ok(LuaMultiValue::from_vec(vec![
                                LuaValue::Nil,
                                LuaValue::String(lua.create_string(classify_io_err(&e))?),
                                LuaValue::Integer((start - 1) as i64 + sent as i64),
                            ]));
                        }
                    }
                }
                Ok(LuaMultiValue::from_vec(vec![LuaValue::Integer(
                    (start - 1) as i64 + sent as i64,
                )]))
            },
        );

        methods.add_method_mut(
            "receive",
            |lua, this, (pattern, prefix): (Option<LuaValue>, Option<LuaString>)| {
                let mut out: Vec<u8> = prefix
                    .map(|p| p.as_bytes().to_vec())
                    .unwrap_or_default();

                let deadline = match this.timeout {
                    Some(d) if !d.is_zero() => Some(Instant::now() + d),
                    _ => None,
                };

                match pattern {
                    None | Some(LuaValue::Nil) => {
                        // Default: "*l"
                        return receive_line(lua, this, out, deadline);
                    }
                    Some(LuaValue::String(s)) => {
                        let pat = s.to_string_lossy();
                        if pat == "*l" || pat == "l" {
                            return receive_line(lua, this, out, deadline);
                        } else if pat == "*a" || pat == "a" {
                            loop {
                                if !this.buf.is_empty() {
                                    out.append(&mut this.buf);
                                }
                                match this.read_more(8192, deadline) {
                                    Ok(0) => {
                                        return Ok(LuaMultiValue::from_vec(vec![
                                            LuaValue::String(lua.create_string(&out)?),
                                        ]));
                                    }
                                    Ok(_) => continue,
                                    Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                                    Err(e) => {
                                        return Ok(LuaMultiValue::from_vec(vec![
                                            LuaValue::Nil,
                                            LuaValue::String(
                                                lua.create_string(classify_io_err(&e))?,
                                            ),
                                            LuaValue::String(lua.create_string(&out)?),
                                        ]));
                                    }
                                }
                            }
                        } else {
                            return Err(LuaError::RuntimeError(format!(
                                "invalid receive pattern '{pat}'"
                            )));
                        }
                    }
                    Some(LuaValue::Integer(n)) => {
                        let want = n.max(0) as usize;
                        return receive_exact(lua, this, want, out, deadline);
                    }
                    Some(LuaValue::Number(n)) => {
                        let want = n.max(0.0) as usize;
                        return receive_exact(lua, this, want, out, deadline);
                    }
                    Some(_) => {
                        return Err(LuaError::RuntimeError("invalid receive pattern".into()));
                    }
                }
            },
        );

        methods.add_method("getsockname", |lua, this, ()| {
            let addr = match &this.state {
                TcpState::Client(s) => s.local_addr().ok(),
                TcpState::Server(l) => l.local_addr().ok(),
                _ => None,
            };
            match addr {
                Some(a) => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::String(lua.create_string(a.ip().to_string())?),
                    LuaValue::Integer(a.port() as i64),
                ])),
                None => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string("closed")?),
                ])),
            }
        });

        methods.add_method("getpeername", |lua, this, ()| {
            let addr = match &this.state {
                TcpState::Client(s) => s.peer_addr().ok(),
                _ => None,
            };
            match addr {
                Some(a) => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::String(lua.create_string(a.ip().to_string())?),
                    LuaValue::Integer(a.port() as i64),
                ])),
                None => Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string("closed")?),
                ])),
            }
        });

        methods.add_method("getfd", |_, this, ()| {
            Ok(this.raw_fd().unwrap_or(-1) as i64)
        });

        methods.add_method_mut("close", |_, this, ()| {
            this.state = TcpState::Closed;
            this.buf.clear();
            Ok(1i32)
        });
    }
}

fn receive_exact(
    lua: &Lua,
    this: &mut TcpSocket,
    want: usize,
    mut out: Vec<u8>,
    deadline: Option<Instant>,
) -> LuaResult<LuaMultiValue> {
    if want == 0 {
        return Ok(LuaMultiValue::from_vec(vec![LuaValue::String(
            lua.create_string(&out)?,
        )]));
    }
    let mut remaining = want;
    loop {
        if !this.buf.is_empty() {
            let take = remaining.min(this.buf.len());
            out.extend_from_slice(&this.buf[..take]);
            this.buf.drain(..take);
            remaining -= take;
            if remaining == 0 {
                return Ok(LuaMultiValue::from_vec(vec![LuaValue::String(
                    lua.create_string(&out)?,
                )]));
            }
        }
        match this.read_more(remaining, deadline) {
            Ok(0) => {
                return Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string("closed")?),
                    LuaValue::String(lua.create_string(&out)?),
                ]));
            }
            Ok(_) => continue,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => {
                return Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(classify_io_err(&e))?),
                    LuaValue::String(lua.create_string(&out)?),
                ]));
            }
        }
    }
}

fn receive_line(
    lua: &Lua,
    this: &mut TcpSocket,
    mut out: Vec<u8>,
    deadline: Option<Instant>,
) -> LuaResult<LuaMultiValue> {
    loop {
        if let Some(pos) = this.buf.iter().position(|&b| b == b'\n') {
            let line = &this.buf[..pos];
            for &b in line {
                if b != b'\r' {
                    out.push(b);
                }
            }
            this.buf.drain(..=pos);
            return Ok(LuaMultiValue::from_vec(vec![LuaValue::String(
                lua.create_string(&out)?,
            )]));
        }
        if !this.buf.is_empty() {
            for &b in &this.buf {
                if b != b'\r' {
                    out.push(b);
                }
            }
            this.buf.clear();
        }
        match this.read_more(1024, deadline) {
            Ok(0) => {
                return Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string("closed")?),
                    LuaValue::String(lua.create_string(&out)?),
                ]));
            }
            Ok(_) => continue,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => {
                return Ok(LuaMultiValue::from_vec(vec![
                    LuaValue::Nil,
                    LuaValue::String(lua.create_string(classify_io_err(&e))?),
                    LuaValue::String(lua.create_string(&out)?),
                ]));
            }
        }
    }
}

fn socket_select(
    lua: &Lua,
    (recvt, sendt, timeout): (Option<LuaTable>, Option<LuaTable>, Option<f64>),
) -> LuaResult<LuaMultiValue> {
    let mut recv_items: Vec<(LuaValue, RawFd, bool)> = Vec::new();
    let mut send_items: Vec<(LuaValue, RawFd)> = Vec::new();

    if let Some(rt) = recvt {
        for pair in rt.sequence_values::<LuaValue>() {
            let v = pair?;
            if let LuaValue::UserData(ref ud) = v {
                if let Ok(sock) = ud.borrow::<TcpSocket>() {
                    if let Some(fd) = sock.raw_fd() {
                        recv_items.push((v.clone(), fd, sock.has_buffered()));
                    }
                }
            }
        }
    }
    if let Some(st) = sendt {
        for pair in st.sequence_values::<LuaValue>() {
            let v = pair?;
            if let LuaValue::UserData(ref ud) = v {
                if let Ok(sock) = ud.borrow::<TcpSocket>() {
                    if let Some(fd) = sock.raw_fd() {
                        send_items.push((v.clone(), fd));
                    }
                }
            }
        }
    }

    let any_buffered = recv_items.iter().any(|(_, _, buffered)| *buffered);
    let mut pfds: Vec<libc::pollfd> = Vec::with_capacity(recv_items.len() + send_items.len());
    for &(_, fd, _) in &recv_items {
        pfds.push(libc::pollfd {
            fd,
            events: libc::POLLIN,
            revents: 0,
        });
    }
    let send_offset = pfds.len();
    for &(_, fd) in &send_items {
        pfds.push(libc::pollfd {
            fd,
            events: libc::POLLOUT,
            revents: 0,
        });
    }

    let poll_ms: libc::c_int = if any_buffered {
        0
    } else {
        match timeout {
            None => -1,
            Some(t) if t < 0.0 => -1,
            Some(t) => ((t * 1000.0).ceil() as i64).clamp(0, i32::MAX as i64) as libc::c_int,
        }
    };

    if pfds.is_empty() {
        if let Some(t) = timeout {
            if t > 0.0 {
                std::thread::sleep(Duration::from_secs_f64(t));
            }
        }
    } else {
        unsafe {
            let _ = libc::poll(pfds.as_mut_ptr(), pfds.len() as libc::nfds_t, poll_ms);
        }
    }

    let ready_recv = lua.create_table()?;
    let ready_send = lua.create_table()?;
    let mut n_ready = 0usize;

    let mut r_idx = 1usize;
    for (i, (val, _, buffered)) in recv_items.into_iter().enumerate() {
        let rev = pfds[i].revents;
        if buffered || (rev & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            ready_recv.raw_set(r_idx, val.clone())?;
            ready_recv.raw_set(val.clone(), val)?;
            r_idx += 1;
            n_ready += 1;
        }
    }

    let mut s_idx = 1usize;
    for (i, (val, _)) in send_items.into_iter().enumerate() {
        let rev = pfds[send_offset + i].revents;
        if (rev & (libc::POLLOUT | libc::POLLERR)) != 0 {
            ready_send.raw_set(s_idx, val.clone())?;
            ready_send.raw_set(val.clone(), val)?;
            s_idx += 1;
            n_ready += 1;
        }
    }

    if n_ready == 0 {
        Ok(LuaMultiValue::from_vec(vec![
            LuaValue::Table(ready_recv),
            LuaValue::Table(ready_send),
            LuaValue::String(lua.create_string("timeout")?),
        ]))
    } else {
        Ok(LuaMultiValue::from_vec(vec![
            LuaValue::Table(ready_recv),
            LuaValue::Table(ready_send),
        ]))
    }
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;

    tbl.set(
        "tcp",
        lua.create_function(|lua, ()| lua.create_userdata(TcpSocket::new_master()))?,
    )?;

    tbl.set(
        "gettime",
        lua.create_function(|_, ()| {
            let secs = SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .map(|d| d.as_secs_f64())
                .unwrap_or(0.0);
            Ok(secs)
        })?,
    )?;

    tbl.set(
        "sleep",
        lua.create_function(|_, secs: f64| {
            if secs > 0.0 && secs.is_finite() {
                std::thread::sleep(Duration::from_secs_f64(secs));
            }
            Ok(())
        })?,
    )?;

    tbl.set("select", lua.create_function(socket_select)?)?;

    Ok(tbl)
}
