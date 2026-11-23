//! lumen_http: pure-Rust HTTP/HTTPS client binding with strict transport policy.
//!
//! Lua API:
//!   lumen_http.perform{...}  -> response | nil, error
//!   lumen_http.start{...}    -> request  | nil, error
//!   lumen_http.poll(request) -> false | true, response | true, nil, error
//!
//! Transport policy:
//!   * HTTPS-only by default (`allow_http = true` opts out; explicit `https_only = true` wins).
//!   * Redirects are capped at MAX_REDIRECTS (5) and restricted to allowed schemes.
//!   * Requests carrying a credential header do NOT follow redirects unless
//!     `follow_redirects_with_credentials = true`.
//!   * System CA trust store is resolved via `cainfo::ca_file()`, ignoring env vars.

use crate::cainfo;
use mlua::prelude::*;
use reqwest::blocking::Client;
use reqwest::header::{HeaderMap, HeaderName, HeaderValue, CONTENT_TYPE, LOCATION};
use reqwest::redirect::Policy;
use reqwest::{Certificate, Method};
use std::io::Read;
use std::sync::mpsc::{self, Receiver, TryRecvError};
use std::time::Duration;
use url::Url;

const MAX_REDIRECTS: usize = 5;

fn header_is_credential(line: &str) -> bool {
    const EXACT: &[&str] = &[
        "api-key",
        "apikey",
        "x-api-key",
        "x-auth-token",
        "x-access-token",
        "x-session-id",
        "x-csrf-token",
    ];
    const SUBSTR: &[&str] = &["auth", "token", "secret", "cookie", "password", "bearer"];

    let name = line
        .split(':')
        .next()
        .unwrap_or("")
        .trim()
        .to_ascii_lowercase();
    if EXACT.iter().any(|&e| name == e) {
        return true;
    }
    SUBSTR.iter().any(|&s| name.contains(s))
}

struct RequestOpts {
    url: String,
    method: String,
    body: Option<Vec<u8>>,
    headers: Vec<(String, String)>,
    timeout_secs: u64,
    follow_redirects: bool,
    https_only: bool,
    max_bytes: usize,
}

struct HttpResponse {
    status: u16,
    body: Vec<u8>,
    content_type: Option<String>,
    redirect_url: Option<String>,
    effective_url: String,
}

fn parse_request_opts(tbl: &LuaTable) -> Result<RequestOpts, String> {
    let url: String = match tbl.get::<LuaValue>("url") {
        Ok(LuaValue::String(s)) => s.to_string_lossy(),
        _ => return Err("url must be a string".into()),
    };

    let method: String = match tbl.get::<LuaValue>("method") {
        Ok(LuaValue::String(s)) => s.to_string_lossy(),
        _ => "GET".into(),
    };

    let body: Option<Vec<u8>> = match tbl.get::<LuaValue>("body") {
        Ok(LuaValue::String(s)) => Some(s.as_bytes().to_vec()),
        _ => None,
    };

    let timeout_raw: i64 = match tbl.get::<LuaValue>("timeout") {
        Ok(LuaValue::Integer(i)) => i,
        Ok(LuaValue::Number(n)) => n as i64,
        _ => 30,
    };
    let timeout_secs = if timeout_raw <= 0 {
        30
    } else {
        timeout_raw as u64
    };

    let mut follow_redirects = match tbl.get::<LuaValue>("follow_redirects") {
        Ok(LuaValue::Nil) => true,
        Ok(LuaValue::Boolean(b)) => b,
        Ok(_) => true,
        Err(_) => true,
    };

    let https_only_explicit = matches!(tbl.get::<LuaValue>("https_only"), Ok(LuaValue::Boolean(true)));
    let allow_http = matches!(tbl.get::<LuaValue>("allow_http"), Ok(LuaValue::Boolean(true)));
    let https_only = https_only_explicit || !allow_http;

    let redirect_with_credentials = matches!(
        tbl.get::<LuaValue>("follow_redirects_with_credentials"),
        Ok(LuaValue::Boolean(true))
    );

    let max_bytes = match tbl.get::<LuaValue>("max_bytes") {
        Ok(LuaValue::Integer(i)) if i > 0 => i as usize,
        Ok(LuaValue::Number(n)) if n > 0.0 => n as usize,
        _ => usize::MAX,
    };

    let mut headers = Vec::new();
    let mut has_credential_header = false;
    if let Ok(LuaValue::Table(ht)) = tbl.get::<LuaValue>("headers") {
        for pair in ht.pairs::<LuaValue, LuaValue>() {
            if let Ok((_, LuaValue::String(v))) = pair {
                let line = v.to_string_lossy();
                if header_is_credential(&line) {
                    has_credential_header = true;
                }
                if let Some((k, val)) = line.split_once(':') {
                    headers.push((k.trim().to_string(), val.trim().to_string()));
                }
            }
        }
    }

    if has_credential_header && !redirect_with_credentials {
        follow_redirects = false;
    }

    Ok(RequestOpts {
        url,
        method,
        body,
        headers,
        timeout_secs,
        follow_redirects,
        https_only,
        max_bytes,
    })
}

fn format_reqwest_error(e: &reqwest::Error) -> String {
    use std::error::Error;
    let mut parts = vec![e.to_string()];
    let mut cur = e.source();
    while let Some(src) = cur {
        parts.push(src.to_string());
        cur = src.source();
    }
    let joined = parts.join(": ");
    if joined.contains("failed to lookup address") || joined.contains("dns error") {
        format!("Could not resolve host: {joined}")
    } else if e.is_timeout() && !joined.to_lowercase().contains("timeout") {
        format!("timeout: {joined}")
    } else {
        joined
    }
}

fn check_scheme(parsed: &Url, https_only: bool) -> Result<(), String> {
    let scheme = parsed.scheme();
    if https_only {
        if scheme != "https" {
            return Err(format!("Protocol \"{scheme}\" not supported or disabled"));
        }
    } else if scheme != "http" && scheme != "https" {
        return Err(format!("Protocol \"{scheme}\" not supported or disabled"));
    }
    Ok(())
}

fn build_client(timeout_secs: u64) -> Result<Client, String> {
    let mut builder = Client::builder()
        .redirect(Policy::none())
        .timeout(Duration::from_secs(timeout_secs))
        .no_proxy();

    if let Some(ca_path) = cainfo::ca_file() {
        if let Ok(pem) = std::fs::read(ca_path) {
            if let Ok(certs) = Certificate::from_pem_bundle(&pem) {
                builder = builder.tls_built_in_root_certs(false);
                for cert in certs {
                    builder = builder.add_root_certificate(cert);
                }
            }
        }
    }

    builder.build().map_err(|e| format!("http client init failed: {e}"))
}

fn execute_request(opts: RequestOpts) -> Result<HttpResponse, String> {
    let mut current_url = Url::parse(&opts.url).map_err(|e| format!("invalid url: {e}"))?;
    check_scheme(&current_url, opts.https_only)?;

    let client = build_client(opts.timeout_secs)?;

    let mut header_map = HeaderMap::new();
    for (k, v) in &opts.headers {
        if let (Ok(hn), Ok(hv)) = (
            HeaderName::from_bytes(k.as_bytes()),
            HeaderValue::from_str(v),
        ) {
            header_map.append(hn, hv);
        }
    }

    let mut current_method = Method::from_bytes(opts.method.as_bytes())
        .map_err(|e| format!("invalid method: {e}"))?;
    let mut current_body = opts.body;
    let mut redirects = 0usize;

    loop {
        check_scheme(&current_url, opts.https_only)?;

        let mut req = client
            .request(current_method.clone(), current_url.clone())
            .headers(header_map.clone());

        if let Some(ref b) = current_body {
            if current_method != Method::HEAD && current_method != Method::GET {
                req = req.body(b.clone());
            }
        } else if current_method == Method::POST {
            req = req.body(Vec::new());
        }

        let resp = req.send().map_err(|e| format_reqwest_error(&e))?;
        let status = resp.status().as_u16();
        let content_type = resp
            .headers()
            .get(CONTENT_TYPE)
            .and_then(|v| v.to_str().ok())
            .map(|s| s.to_string());
        let location = resp
            .headers()
            .get(LOCATION)
            .and_then(|v| v.to_str().ok())
            .map(|s| s.to_string());

        let is_redirect = matches!(status, 301 | 302 | 303 | 307 | 308);
        if is_redirect {
            if let Some(ref loc) = location {
                let next_url = current_url
                    .join(loc)
                    .map_err(|e| format!("invalid redirect url: {e}"))?;
                if opts.follow_redirects {
                    if redirects >= MAX_REDIRECTS {
                        return Err(format!("Maximum ({MAX_REDIRECTS}) redirects followed"));
                    }
                    check_scheme(&next_url, opts.https_only)?;
                    redirects += 1;
                    if status == 303 || ((status == 301 || status == 302) && current_method == Method::POST) {
                        current_method = Method::GET;
                        current_body = None;
                    }
                    current_url = next_url;
                    continue;
                } else {
                    let body = read_bounded(resp, opts.max_bytes)?;
                    return Ok(HttpResponse {
                        status,
                        body,
                        content_type,
                        redirect_url: Some(next_url.to_string()),
                        effective_url: current_url.to_string(),
                    });
                }
            }
        }

        let body = if current_method == Method::HEAD {
            Vec::new()
        } else {
            read_bounded(resp, opts.max_bytes)?
        };

        return Ok(HttpResponse {
            status,
            body,
            content_type,
            redirect_url: location.and_then(|l| current_url.join(&l).ok().map(|u| u.to_string())),
            effective_url: current_url.to_string(),
        });
    }
}

fn read_bounded(resp: reqwest::blocking::Response, max_bytes: usize) -> Result<Vec<u8>, String> {
    if max_bytes == usize::MAX {
        let mut buf = Vec::new();
        let mut reader = resp;
        reader.read_to_end(&mut buf).map_err(|e| e.to_string())?;
        return Ok(buf);
    }
    let limit = (max_bytes as u64).saturating_add(1);
    let mut buf = Vec::new();
    let mut limited = resp.take(limit);
    limited.read_to_end(&mut buf).map_err(|e| e.to_string())?;
    if buf.len() > max_bytes {
        return Err("response exceeds max_bytes".into());
    }
    Ok(buf)
}

fn response_to_lua(lua: &Lua, r: HttpResponse) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;
    tbl.set("status", r.status as i64)?;
    tbl.set("body", lua.create_string(&r.body)?)?;
    if let Some(ct) = r.content_type {
        tbl.set("content_type", ct)?;
    }
    if let Some(ru) = r.redirect_url {
        tbl.set("redirect_url", ru)?;
    }
    tbl.set("effective_url", r.effective_url)?;
    Ok(tbl)
}

struct AsyncRequest {
    rx: Option<Receiver<Result<HttpResponse, String>>>,
    finished: bool,
}

impl LuaUserData for AsyncRequest {}

fn l_perform(lua: &Lua, tbl: LuaTable) -> LuaResult<LuaMultiValue> {
    let opts = match parse_request_opts(&tbl) {
        Ok(o) => o,
        Err(e) => {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e)?),
            ]));
        }
    };
    match execute_request(opts) {
        Ok(resp) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Table(
            response_to_lua(lua, resp)?,
        )])),
        Err(e) => Ok(LuaMultiValue::from_vec(vec![
            LuaValue::Nil,
            LuaValue::String(lua.create_string(e)?),
        ])),
    }
}

fn l_start(lua: &Lua, tbl: LuaTable) -> LuaResult<LuaMultiValue> {
    let opts = match parse_request_opts(&tbl) {
        Ok(o) => o,
        Err(e) => {
            return Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e)?),
            ]));
        }
    };
    let (tx, rx) = mpsc::channel();
    std::thread::spawn(move || {
        let res = execute_request(opts);
        let _ = tx.send(res);
    });
    let ud = lua.create_userdata(AsyncRequest {
        rx: Some(rx),
        finished: false,
    })?;
    Ok(LuaMultiValue::from_vec(vec![LuaValue::UserData(ud)]))
}

fn l_poll(lua: &Lua, ud: LuaAnyUserData) -> LuaResult<LuaMultiValue> {
    let mut req = ud.borrow_mut::<AsyncRequest>()?;
    if req.finished {
        return Ok(LuaMultiValue::from_vec(vec![
            LuaValue::Boolean(true),
            LuaValue::Nil,
            LuaValue::String(lua.create_string("request already completed")?),
        ]));
    }
    let Some(ref rx) = req.rx else {
        req.finished = true;
        return Ok(LuaMultiValue::from_vec(vec![
            LuaValue::Boolean(true),
            LuaValue::Nil,
            LuaValue::String(lua.create_string("request already completed")?),
        ]));
    };
    match rx.try_recv() {
        Err(TryRecvError::Empty) => Ok(LuaMultiValue::from_vec(vec![LuaValue::Boolean(false)])),
        Ok(Ok(resp)) => {
            req.finished = true;
            req.rx = None;
            Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(true),
                LuaValue::Table(response_to_lua(lua, resp)?),
            ]))
        }
        Ok(Err(e)) => {
            req.finished = true;
            req.rx = None;
            Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(true),
                LuaValue::Nil,
                LuaValue::String(lua.create_string(e)?),
            ]))
        }
        Err(TryRecvError::Disconnected) => {
            req.finished = true;
            req.rx = None;
            Ok(LuaMultiValue::from_vec(vec![
                LuaValue::Boolean(true),
                LuaValue::Nil,
                LuaValue::String(lua.create_string("request worker terminated")?),
            ]))
        }
    }
}

pub fn register(lua: &Lua) -> LuaResult<LuaTable> {
    let tbl = lua.create_table()?;
    tbl.set("perform", lua.create_function(l_perform)?)?;
    tbl.set("start", lua.create_function(l_start)?)?;
    tbl.set("poll", lua.create_function(l_poll)?)?;
    Ok(tbl)
}
