fn main() {
    println!("cargo:rerun-if-env-changed=STM_DEFAULT_REPO_DIR");
    if let Ok(dir) = std::env::var("STM_DEFAULT_REPO_DIR") {
        println!("cargo:rustc-env=STM_DEFAULT_REPO_DIR={dir}");
    }
}
