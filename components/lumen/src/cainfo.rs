#![allow(dead_code)]
//! CA trust store discovery for the HTTP shim.
//!
//! Probes well-known Linux CA bundle files and hashed certificate directories
//! directly and intentionally ignores SSL_CERT_FILE / CURL_CA_BUNDLE / SSL_CERT_DIR
//! environment variables so Steam's environment cannot redirect TLS trust.

use std::path::Path;
use std::sync::OnceLock;

pub const CA_FILE_CANDIDATES: &[&str] = &[
    "/etc/ssl/certs/ca-certificates.crt",               // Debian/Ubuntu/Arch/SteamOS
    "/etc/pki/tls/certs/ca-bundle.crt",                 // Fedora/RHEL/CentOS
    "/etc/ssl/ca-bundle.pem",                           // openSUSE
    "/etc/pki/tls/cacert.pem",                          // older RHEL
    "/etc/ssl/cert.pem",                                // Alpine/BSD
    "/etc/ca-certificates/extracted/tls-ca-bundle.pem", // Arch/SteamOS
    "/usr/local/share/certs/ca-root-nss.crt",           // FreeBSD
];

pub const CA_DIR_CANDIDATES: &[&str] = &[
    "/etc/ssl/certs",
    "/etc/pki/tls/certs",
    "/etc/ca-certificates/extracted",
];

static CA_FILE: OnceLock<Option<&'static str>> = OnceLock::new();
static CA_DIR: OnceLock<Option<&'static str>> = OnceLock::new();

pub fn ca_file() -> Option<&'static str> {
    *CA_FILE.get_or_init(|| {
        CA_FILE_CANDIDATES
            .iter()
            .copied()
            .find(|p| Path::new(p).is_file())
    })
}

pub fn ca_dir() -> Option<&'static str> {
    *CA_DIR.get_or_init(|| {
        CA_DIR_CANDIDATES
            .iter()
            .copied()
            .find(|p| Path::new(p).is_dir())
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn candidates_cover_supported_distros() {
        for want in [
            "/etc/ssl/certs/ca-certificates.crt",
            "/etc/pki/tls/certs/ca-bundle.crt",
            "/etc/ssl/ca-bundle.pem",
            "/etc/ssl/cert.pem",
            "/etc/ca-certificates/extracted/tls-ca-bundle.pem",
        ] {
            assert!(CA_FILE_CANDIDATES.contains(&want), "missing {want}");
        }
        assert!(CA_DIR_CANDIDATES.contains(&"/etc/ssl/certs"));
    }

    #[test]
    fn resolves_real_store_ignoring_env() {
        let resolved = ca_file().expect("host should have a CA bundle");
        assert!(Path::new(resolved).is_file());
        std::env::set_var("SSL_CERT_FILE", "/tmp/nonexistent-fake-ca.pem");
        std::env::set_var("CURL_CA_BUNDLE", "/tmp/nonexistent-fake-ca.pem");
        assert_eq!(ca_file(), Some(resolved));
    }
}
