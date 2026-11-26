use std::path::PathBuf;

fn main() {
    napi_build_ohos::setup();

    let manifest_dir = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    let procmgr_build = manifest_dir
        .join("..")
        .join("..")
        .join("c-runtime")
        .join("procmgr")
        .join("build");
    println!("cargo:rustc-link-search=native={}", procmgr_build.display());
    println!("cargo:rustc-link-lib=static=procmgr");
    println!(
        "cargo:rerun-if-changed={}",
        procmgr_build.join("libprocmgr.a").display()
    );
}
