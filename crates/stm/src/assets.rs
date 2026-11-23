use flate2::read::GzDecoder;
use std::fs;
use std::io::Read;
use std::os::unix::fs::PermissionsExt;
use std::path::Path;

pub const CLOUD_REDIRECT_64_SO_GZ: &[u8] = include_bytes!("../assets/cloud_redirect_64.so.gz");
pub const CLOUD_REDIRECT_64_CLI_GZ: &[u8] = include_bytes!("../assets/cloud_redirect_cli_64.gz");
pub const CLOUD_REDIRECT_32_SO_GZ: &[u8] = include_bytes!("../assets/cloud_redirect_32.so.gz");
pub const CLOUD_REDIRECT_32_CLI_GZ: &[u8] = include_bytes!("../assets/cloud_redirect_cli_32.gz");

fn decompress(gz_data: &[u8]) -> Result<Vec<u8>, String> {
    if gz_data.is_empty() {
        return Err("empty compressed asset".into());
    }
    let mut decoder = GzDecoder::new(gz_data);
    let mut out = Vec::new();
    decoder
        .read_to_end(&mut out)
        .map_err(|e| format!("gzip decompress failed: {e}"))?;
    Ok(out)
}

pub fn get_embedded_cloud_redirect(arch: &str) -> Result<Vec<u8>, String> {
    let normalized = arch.to_lowercase();
    if normalized == "x86_64" || normalized == "64" || normalized == "amd64" {
        decompress(CLOUD_REDIRECT_64_SO_GZ)
    } else {
        decompress(CLOUD_REDIRECT_32_SO_GZ)
    }
}

pub fn get_embedded_cloud_redirect_cli(arch: &str) -> Result<Vec<u8>, String> {
    let normalized = arch.to_lowercase();
    if normalized == "x86_64" || normalized == "64" || normalized == "amd64" {
        decompress(CLOUD_REDIRECT_64_CLI_GZ)
    } else {
        decompress(CLOUD_REDIRECT_32_CLI_GZ)
    }
}

fn write_exec(path: &Path, bytes: &[u8]) -> Result<(), String> {
    fs::write(path, bytes).map_err(|e| format!("failed to write {}: {e}", path.display()))?;
    fs::set_permissions(path, fs::Permissions::from_mode(0o755))
        .map_err(|e| format!("failed to chmod {}: {e}", path.display()))?;
    Ok(())
}

pub fn extract_cloud_redirect(arch: &str, dest_dir: &Path) -> Result<(), String> {
    fs::create_dir_all(dest_dir)
        .map_err(|e| format!("failed to create destination dir: {e}"))?;

    let so_bytes = get_embedded_cloud_redirect(arch)
        .map_err(|e| format!("failed to decompress cloud_redirect.so: {e}"))?;
    let cli_bytes = get_embedded_cloud_redirect_cli(arch)
        .map_err(|e| format!("failed to decompress cloud_redirect_cli: {e}"))?;

    write_exec(&dest_dir.join("cloud_redirect.so"), &so_bytes)?;
    write_exec(&dest_dir.join("cloud_redirect_cli"), &cli_bytes)?;

    let low = arch.to_lowercase();
    let sub_name = if low == "i686" || arch == "32" || low == "386" {
        "i686"
    } else {
        "x86_64"
    };
    let sub_dir = dest_dir.join(sub_name);
    let _ = fs::create_dir_all(&sub_dir);
    let _ = write_exec(&sub_dir.join("cloud_redirect.so"), &so_bytes);
    let _ = write_exec(&sub_dir.join("cloud_redirect_cli"), &cli_bytes);

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::steam;
    use tempfile::tempdir;

    #[test]
    fn embedded_cloud_redirect_assets_are_valid_elf() {
        let dir = tempdir().unwrap();
        extract_cloud_redirect("x86_64", dir.path()).unwrap();
        assert_eq!(steam::detect_elf_class(&dir.path().join("cloud_redirect.so")).unwrap(), 64);
        assert_eq!(steam::detect_elf_class(&dir.path().join("x86_64/cloud_redirect_cli")).unwrap(), 64);

        let dir32 = tempdir().unwrap();
        extract_cloud_redirect("i686", dir32.path()).unwrap();
        assert_eq!(steam::detect_elf_class(&dir32.path().join("cloud_redirect.so")).unwrap(), 32);
        assert_eq!(steam::detect_elf_class(&dir32.path().join("i686/cloud_redirect_cli")).unwrap(), 32);
    }
}
