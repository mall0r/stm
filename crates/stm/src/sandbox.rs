use std::env;
use std::ffi::CStr;
use std::fs;
use std::path::{Path, PathBuf};

/// Decode Linux `/proc/<pid>/mountinfo` octal escapes (`\040`, `\011`, `\012`, `\134`, etc.).
pub fn decode_mountinfo_escapes(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out = String::with_capacity(s.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'\\' && i + 3 < bytes.len() {
            let d1 = bytes[i + 1];
            let d2 = bytes[i + 2];
            let d3 = bytes[i + 3];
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

pub fn normalize_path(p: &str) -> String {
    let trimmed = p.trim_end_matches('/');
    if trimmed.is_empty() && p.starts_with('/') {
        "/".to_string()
    } else {
        trimmed.to_string()
    }
}

/// Compute the underlying filesystem identity `<major:minor>|<backing_root>` for `target_path`
/// from `/proc/<pid>/mountinfo`.
///
/// Crucially, nested `pressure-vessel` (`srt-bwrap`) containers bind-mount `$HOME` from the
/// outer namespace, producing the exact same `<dev>|<backing_root>` key as the outer Twinverse
/// sandbox (or host), whereas the host and sibling Twinverse sandboxes have distinct backing
/// roots (e.g. `/@home/user` vs `/@home/user/.local/share/twinverse/home_1` vs `home_2`).
pub fn mount_key_from_mountinfo(mountinfo: &str, target_path: &str) -> Option<String> {
    let target = normalize_path(target_path);
    if target.is_empty() || !target.starts_with('/') {
        return None;
    }

    let mut best_len: isize = -1;
    let mut best_key: Option<String> = None;

    for line in mountinfo.lines() {
        let mut fields = line.split_whitespace();
        let _mount_id = fields.next()?;
        let _parent_id = fields.next()?;
        let dev = fields.next()?;
        let root_raw = fields.next()?;
        let mp_raw = fields.next()?;

        let root = decode_mountinfo_escapes(root_raw);
        let mp = normalize_path(&decode_mountinfo_escapes(mp_raw));

        let (mlen, rem): (isize, &str) = if mp == "/" {
            (1, target.trim_start_matches('/'))
        } else if target == mp {
            (mp.len() as isize, "")
        } else if target.len() > mp.len()
            && target.starts_with(&mp)
            && target.as_bytes()[mp.len()] == b'/'
        {
            (mp.len() as isize, &target[mp.len() + 1..])
        } else {
            continue;
        };

        if mlen >= best_len {
            best_len = mlen;
            let backing = if rem.is_empty() {
                normalize_path(&root)
            } else {
                let base = root.trim_end_matches('/');
                format!("{base}/{rem}")
            };
            best_key = Some(format!("{dev}|{backing}"));
        }
    }

    best_key
}

/// True when `target_path` is an explicit mount point in `/proc/<pid>/mountinfo`.
pub fn has_mount_at_path(mountinfo: &str, target_path: &str) -> bool {
    let target = normalize_path(target_path);
    if target.is_empty() || target == "/" {
        return false;
    }
    for line in mountinfo.lines() {
        let mut fields = line.split_whitespace();
        let Some(mp_raw) = fields.nth(4) else {
            continue;
        };
        if normalize_path(&decode_mountinfo_escapes(mp_raw)) == target {
            return true;
        }
    }
    false
}

/// True when `/proc/self/uid_map` represents an unprivileged user namespace (e.g. `bwrap`)
/// rather than the initial host user namespace (`0 0 4294967295`).
pub fn uid_map_is_unprivileged(uid_map: &str) -> bool {
    let mut saw_line = false;
    for line in uid_map.lines() {
        let mut parts = line.split_whitespace();
        let (Some(inside), Some(outside), Some(len)) = (parts.next(), parts.next(), parts.next())
        else {
            continue;
        };
        let (Ok(i), Ok(o), Ok(l)) = (
            inside.parse::<u64>(),
            outside.parse::<u64>(),
            len.parse::<u64>(),
        ) else {
            continue;
        };
        saw_line = true;
        if i == 0 && o == 0 && l >= 65536 {
            return false;
        }
    }
    saw_line
}

pub fn passwd_home_dir() -> Option<PathBuf> {
    unsafe {
        let pw = libc::getpwuid(libc::geteuid());
        if pw.is_null() || (*pw).pw_dir.is_null() {
            return None;
        }
        let s = CStr::from_ptr((*pw).pw_dir).to_string_lossy().into_owned();
        if s.is_empty() {
            None
        } else {
            Some(PathBuf::from(s))
        }
    }
}

pub fn canonical_path_string(path: &Path) -> String {
    let resolved = fs::canonicalize(path).unwrap_or_else(|_| path.to_path_buf());
    normalize_path(&resolved.to_string_lossy())
}

pub fn canonical_home() -> Option<String> {
    let home = env::var("HOME").ok()?;
    if home.is_empty() {
        return None;
    }
    Some(canonical_path_string(Path::new(&home)))
}

fn env_flag_true(key: &str) -> bool {
    env::var(key)
        .ok()
        .map(|v| matches!(v.to_ascii_lowercase().as_str(), "1" | "true" | "yes"))
        .unwrap_or(false)
}

/// True when running inside an isolated-HOME sandbox (Twinverse `bwrap` or any similar
/// bubblewrap sandbox where `$HOME` is bind-mounted in an unprivileged user namespace).
pub fn is_sandboxed() -> bool {
    if env_flag_true("STM_SANDBOX") {
        return true;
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
    let Some(home) = canonical_home() else {
        return false;
    };
    let Ok(mountinfo) = fs::read_to_string("/proc/self/mountinfo") else {
        return false;
    };
    has_mount_at_path(&mountinfo, &home)
}

/// True when `$HOME` points to a different directory than the user's passwd home
/// (e.g. `HOME=~/.local/share/twinverse/home_1 stm install` invoked from the host).
pub fn is_overridden_home() -> bool {
    let (Some(cur_home), Some(pw_home)) = (canonical_home(), passwd_home_dir()) else {
        return false;
    };
    cur_home != canonical_path_string(&pw_home)
}

/// True when operating on an isolated environment (either inside a sandbox or targeting
/// an overridden `$HOME`). In this mode `stm` must never talk to host `systemd --user`
/// or affect processes outside the target `$HOME` backing directory.
pub fn is_isolated_env() -> bool {
    is_sandboxed() || is_overridden_home()
}

pub fn self_home_mount_key() -> Option<String> {
    let home = canonical_home()?;
    let mi = fs::read_to_string("/proc/self/mountinfo").ok()?;
    mount_key_from_mountinfo(&mi, &home)
}

/// Check whether `pid` belongs to the same HOME mount backing directory as the current
/// process. Works in both directions:
/// - Inside Twinverse `bwrap`: matches processes in the same sandbox (including nested
///   `pressure-vessel`) and rejects host + sibling instances.
/// - On the host with `HOME=.../twinverse/home_N`: matches processes running inside
///   `home_N`'s sandbox (where the mount point is the user's real passwd home) and rejects
///   host + sibling instances.
pub fn pid_matches_current_home(pid: u32) -> bool {
    let Some(my_key) = self_home_mount_key() else {
        return true;
    };
    let Some(cur_home) = canonical_home() else {
        return true;
    };
    let Ok(mi) = fs::read_to_string(format!("/proc/{pid}/mountinfo")) else {
        return false;
    };
    if mount_key_from_mountinfo(&mi, &cur_home).as_deref() == Some(my_key.as_str()) {
        return true;
    }
    if let Some(pw_home) = passwd_home_dir() {
        let pw_canon = canonical_path_string(&pw_home);
        if pw_canon != cur_home
            && mount_key_from_mountinfo(&mi, &pw_canon).as_deref() == Some(my_key.as_str())
        {
            return true;
        }
    }
    false
}

/// Find PIDs matching optional exact `comm` and/or `cmdline_contains` substring, scoped
/// strictly to processes sharing our current HOME mount backing directory.
pub fn find_pids_in_home(comm: Option<&str>, cmdline_contains: Option<&str>) -> Vec<u32> {
    let mut out = Vec::new();
    let Ok(entries) = fs::read_dir("/proc") else {
        return out;
    };
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(name_str) = name.to_str() else {
            continue;
        };
        let Ok(pid) = name_str.parse::<u32>() else {
            continue;
        };
        if let Some(expected_comm) = comm {
            let Ok(actual) = fs::read_to_string(format!("/proc/{pid}/comm")) else {
                continue;
            };
            if actual.trim_end_matches(&['\n', '\r'][..]) != expected_comm {
                continue;
            }
        }
        if let Some(needle) = cmdline_contains {
            let Ok(bytes) = fs::read(format!("/proc/{pid}/cmdline")) else {
                continue;
            };
            if bytes.is_empty() {
                continue;
            }
            let text = String::from_utf8_lossy(&bytes).replace('\0', " ");
            if !text.contains(needle) {
                continue;
            }
        }
        if pid_matches_current_home(pid) {
            out.push(pid);
        }
    }
    out
}

/// Send `sig` to matching processes strictly inside the current HOME mount (never self).
pub fn kill_pids_in_home(
    comm: Option<&str>,
    cmdline_contains: Option<&str>,
    sig: libc::c_int,
) -> usize {
    let me = std::process::id();
    let mut killed = 0;
    for pid in find_pids_in_home(comm, cmdline_contains) {
        if pid == me {
            continue;
        }
        let rc = unsafe { libc::kill(pid as libc::pid_t, sig) };
        if rc == 0 {
            killed += 1;
        }
    }
    killed
}

/// Read `/proc/<pid>/cmdline` joined by spaces.
pub fn read_cmdline(pid: u32) -> Option<String> {
    let bytes = fs::read(format!("/proc/{pid}/cmdline")).ok()?;
    if bytes.is_empty() {
        return None;
    }
    Some(String::from_utf8_lossy(&bytes).replace('\0', " "))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mount_key_matches_host_and_pressure_vessel_and_isolates_sandboxes() {
        let host_mi = "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw\n\
                       35 29 259:3 /@home /home rw,relatime - btrfs /dev/nvme0n1p3 rw\n";
        let host_pv_mi = "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw\n\
                          101 29 259:3 /@home/alice /home/alice rw,relatime - btrfs /dev/nvme0n1p3 rw\n";
        let tw1_mi = "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw\n\
                      105 29 259:3 /@home/alice/.local/share/twinverse/home_1 /home/alice rw - btrfs /dev/nvme0n1p3 rw\n";
        let tw1_pv_mi = "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw\n\
                         210 29 259:3 /@home/alice/.local/share/twinverse/home_1 /home/alice rw - btrfs /dev/nvme0n1p3 rw\n";
        let tw2_mi = "29 1 259:2 / / rw,relatime - ext4 /dev/nvme0n1p2 rw\n\
                      106 29 259:3 /@home/alice/.local/share/twinverse/home_2 /home/alice rw - btrfs /dev/nvme0n1p3 rw\n";

        let host_k = mount_key_from_mountinfo(host_mi, "/home/alice");
        let host_pv_k = mount_key_from_mountinfo(host_pv_mi, "/home/alice");
        let tw1_k = mount_key_from_mountinfo(tw1_mi, "/home/alice");
        let tw1_pv_k = mount_key_from_mountinfo(tw1_pv_mi, "/home/alice");
        let tw2_k = mount_key_from_mountinfo(tw2_mi, "/home/alice");
        let host_target_tw1_k =
            mount_key_from_mountinfo(host_mi, "/home/alice/.local/share/twinverse/home_1");

        assert_eq!(host_k.as_deref(), Some("259:3|/@home/alice"));
        assert_eq!(host_k, host_pv_k);
        assert_eq!(tw1_k, tw1_pv_k);
        assert_eq!(tw1_k, host_target_tw1_k);
        assert_ne!(host_k, tw1_k);
        assert_ne!(tw1_k, tw2_k);
    }

    #[test]
    fn mountinfo_octal_escapes_are_decoded() {
        let mi =
            "90 1 0:51 /My\\040Games/twinverse/home_1 /home/alice\\040smith rw - tmpfs tmpfs rw\n";
        assert_eq!(
            mount_key_from_mountinfo(mi, "/home/alice smith").as_deref(),
            Some("0:51|/My Games/twinverse/home_1")
        );
        assert!(has_mount_at_path(mi, "/home/alice smith"));
    }

    #[test]
    fn uid_map_distinguishes_host_from_bwrap() {
        assert!(!uid_map_is_unprivileged(
            "         0          0 4294967295\n"
        ));
        assert!(uid_map_is_unprivileged(
            "      1000       1000          1\n"
        ));
        assert!(!uid_map_is_unprivileged(""));
    }
}
