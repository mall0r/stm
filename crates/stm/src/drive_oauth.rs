use crate::updater::RELEASE_REPO;
use reqwest::blocking::{Client, Response};
use reqwest::{redirect::Policy, StatusCode, Url};
use serde::{Deserialize, Serialize};
use std::fs;
use std::io::{self, Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::Path;
use std::time::Duration;
use tempfile::NamedTempFile;

const ASSET_NAME: &str = "gdrive-desktop-oauth.json";
const MAX_BYTES: usize = 4096;
const TOO_LARGE: &str = "the GitHub release asset exceeds 4096 bytes";
const INVALID_JSON: &str =
    "the GitHub release asset must be a JSON object with exactly client_id and client_secret";

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct DesktopProfile {
    client_id: String,
    client_secret: String,
}

pub(crate) fn install(dir: &Path) -> Result<(), String> {
    install_with(dir, fetch)
}

fn install_with<R: Read>(
    dir: &Path,
    fetch: impl FnOnce() -> Result<R, String>,
) -> Result<(), String> {
    let mut bytes = Vec::new();
    fetch()?
        .take((MAX_BYTES + 1) as u64)
        .read_to_end(&mut bytes)
        .map_err(|_| "could not finish reading the GitHub release asset")?;
    if bytes.len() > MAX_BYTES {
        return Err(TOO_LARGE.into());
    }
    let profile = parse_profile(&bytes)?;
    // Keep the installed format identical for the Lua and native consumers,
    // regardless of escape sequences or whitespace in the HTTP response.
    let canonical = serde_json::to_vec(&profile).map_err(|_| INVALID_JSON)?;
    write_profile(dir, &canonical).map_err(|err| {
        format!(
            "could not write ~/.local/share/CloudRedirect/{ASSET_NAME}: {}",
            err.kind()
        )
    })
}

fn parse_profile(bytes: &[u8]) -> Result<DesktopProfile, &'static str> {
    // Serde also accepts positional arrays when deserializing structs.
    if !bytes.trim_ascii_start().starts_with(b"{") {
        return Err(INVALID_JSON);
    }
    let profile: DesktopProfile = serde_json::from_slice(bytes).map_err(|_| INVALID_JSON)?;
    if !profile
        .client_id
        .strip_suffix(".apps.googleusercontent.com")
        .is_some_and(valid_parameter_chars)
        || !valid_parameter_chars(&profile.client_secret)
    {
        return Err("the GitHub release asset has invalid Google Desktop OAuth fields");
    }
    Ok(profile)
}

fn valid_parameter_chars(value: &str) -> bool {
    !value.is_empty()
        && value
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_'))
}

fn fetch() -> Result<Response, String> {
    let release_path = format!("/{RELEASE_REPO}/releases/download/");
    let client = Client::builder()
        .https_only(true)
        .redirect(Policy::custom(move |attempt| {
            if attempt.previous().len() >= 5 || !allowed_redirect(attempt.url(), &release_path) {
                attempt.error("unexpected GitHub release asset redirect")
            } else {
                attempt.follow()
            }
        }))
        .build()
        .map_err(|_| "could not initialize HTTPS for the GitHub release download")?;
    let response = client
        .get(format!(
            "https://github.com/{RELEASE_REPO}/releases/latest/download/{ASSET_NAME}"
        ))
        .timeout(Duration::from_secs(4))
        .send()
        .map_err(|err| {
            if err.is_timeout() {
                "GitHub release download timed out"
            } else if err.is_redirect() {
                "GitHub release download used an unexpected redirect"
            } else {
                "could not connect to the GitHub release download"
            }
        })?;
    match response.status() {
        StatusCode::OK => {}
        StatusCode::NOT_FOUND => {
            return Err(format!(
                "{ASSET_NAME} is not available in the latest {RELEASE_REPO} release (HTTP 404)"
            ));
        }
        status => {
            return Err(format!(
                "GitHub release download returned HTTP {}",
                status.as_u16()
            ))
        }
    }
    if response
        .content_length()
        .is_some_and(|len| len > MAX_BYTES as u64)
    {
        return Err(TOO_LARGE.into());
    }
    Ok(response)
}

fn allowed_redirect(url: &Url, release_path: &str) -> bool {
    if url.scheme() != "https"
        || url.port().is_some()
        || !url.username().is_empty()
        || url.password().is_some()
    {
        return false;
    }
    match url.host_str() {
        Some("github.com") => url
            .path()
            .strip_prefix(release_path)
            .and_then(|path| path.rsplit_once('/'))
            .is_some_and(|(tag, file)| !tag.is_empty() && file == ASSET_NAME),
        Some("release-assets.githubusercontent.com" | "objects.githubusercontent.com") => true,
        _ => false,
    }
}

fn write_profile(dir: &Path, bytes: &[u8]) -> io::Result<()> {
    fs::create_dir_all(dir)?;
    let mut tmp = NamedTempFile::new_in(dir)?;
    tmp.as_file()
        .set_permissions(fs::Permissions::from_mode(0o600))?;
    tmp.write_all(bytes)?;
    tmp.as_file().sync_all()?;
    tmp.persist(dir.join(ASSET_NAME)).map_err(|err| err.error)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::symlink;
    use tempfile::tempdir;

    const VALID: &[u8] = br#"{"client_id":"fake-desktop.apps.googleusercontent.com","client_secret":"fake_public_parameter"}"#;

    #[test]
    fn installs_private_profile_without_following_a_symlink() {
        let dir = tempdir().unwrap();
        let profile = dir.path().join(ASSET_NAME);
        let config = dir.path().join("config.json");
        fs::write(&config, b"fixture").unwrap();
        symlink(&config, &profile).unwrap();

        install_with(dir.path(), || Ok(VALID)).unwrap();

        assert_eq!(fs::read(&config).unwrap(), b"fixture");
        assert_eq!(fs::read(&profile).unwrap(), VALID);
        let meta = fs::symlink_metadata(&profile).unwrap();
        assert!(meta.is_file());
        assert_eq!(meta.permissions().mode() & 0o777, 0o600);
    }

    #[test]
    fn failed_fetch_and_invalid_profiles_keep_the_existing_file() {
        let dir = tempdir().unwrap();
        let profile = dir.path().join(ASSET_NAME);
        fs::write(&profile, VALID).unwrap();

        assert!(install_with::<&[u8]>(dir.path(), || Err("asset unavailable".into())).is_err());
        for invalid in [
            "not JSON",
            r#"["fake.apps.googleusercontent.com","fake"]"#,
            r#"{"installed":{"client_id":"fake.apps.googleusercontent.com","client_secret":"fake"}}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com","client_secret":"fake","refresh_token":"fixture"}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com","client_secret":"a","client_secret":"b"}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com"}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com","client_secret":true}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com","client_secret":""}"#,
            r#"{"client_id":"fake.apps.googleusercontent.com","client_secret":"has\ncontrol"}"#,
            r#"{"client_id":"not-a-google-id","client_secret":"fake"}"#,
        ] {
            assert!(install_with(dir.path(), || Ok(invalid.as_bytes())).is_err());
        }
        assert_eq!(fs::read(profile).unwrap(), VALID);
        assert_eq!(fs::read_dir(dir.path()).unwrap().count(), 1);
    }

    #[test]
    fn caps_even_a_stream_without_content_length() {
        let dir = tempdir().unwrap();
        let mut max_size = VALID.to_vec();
        max_size.resize(MAX_BYTES, b' ');
        install_with(dir.path(), || Ok(max_size.as_slice())).unwrap();

        let mut stream = io::Cursor::new(vec![b' '; MAX_BYTES * 2]);
        let error = install_with(dir.path(), || Ok(&mut stream)).unwrap_err();
        assert_eq!(error, TOO_LARGE);
        assert_eq!(stream.position(), (MAX_BYTES + 1) as u64);
        assert_eq!(fs::read(dir.path().join(ASSET_NAME)).unwrap(), VALID);
    }

    #[test]
    fn accepts_only_https_redirects_for_the_release_or_its_github_cdn() {
        let release_path = format!("/{RELEASE_REPO}/releases/download/");
        for (url, allowed) in [
            (
                "https://github.com/mall0r/stm/releases/download/v1/gdrive-desktop-oauth.json",
                true,
            ),
            ("https://release-assets.githubusercontent.com/example", true),
            ("https://objects.githubusercontent.com/example", true),
            (
                "https://github.com/example/other/releases/download/v1/gdrive-desktop-oauth.json",
                false,
            ),
            (
                "https://github.com/mall0r/stm/releases/download/v1/other.json",
                false,
            ),
            ("http://release-assets.githubusercontent.com/example", false),
            (
                "https://release-assets.githubusercontent.com.example.org/example",
                false,
            ),
        ] {
            assert_eq!(
                allowed_redirect(&Url::parse(url).unwrap(), &release_path),
                allowed
            );
        }
    }
}
