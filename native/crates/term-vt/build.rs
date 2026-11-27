use std::path::PathBuf;

fn main() {
    if std::env::var_os("CARGO_FEATURE_GHOSTTY_FFI").is_some() {
        let manifest_dir = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
        let vendor = manifest_dir.join("..").join("..").join("vendor").join("ghostty");
        // aarch64 uses the long-standing zig-out build; the x86_64 dev target
        // uses a musl-built static lib (same recipe, different triple).
        let lib_dir = match std::env::var_os("STARSHELL_GHOSTTY_LIB_DIR") {
            Some(dir) => PathBuf::from(dir),
            None => {
                let arch = std::env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_default();
                if arch == "x86_64" {
                    vendor.join("zig-out-x86_64-musl").join("lib")
                } else {
                    vendor.join("zig-out").join("lib")
                }
            }
        };
        println!("cargo:rustc-link-search=native={}", lib_dir.display());
        println!("cargo:rustc-link-lib=static=ghostty-vt");
        println!("cargo:rerun-if-env-changed=STARSHELL_GHOSTTY_LIB_DIR");
        println!("cargo:rerun-if-changed={}", lib_dir.join("libghostty-vt.a").display());
    }
}
