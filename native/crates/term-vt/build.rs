use std::path::PathBuf;

fn main() {
    if std::env::var_os("CARGO_FEATURE_GHOSTTY_FFI").is_some() {
        let manifest_dir = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
        let lib_dir = manifest_dir
            .join("..")
            .join("..")
            .join("vendor")
            .join("ghostty")
            .join("zig-out")
            .join("lib");
        println!("cargo:rustc-link-search=native={}", lib_dir.display());
        println!("cargo:rustc-link-lib=static=ghostty-vt");
    }
}
