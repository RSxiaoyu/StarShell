use std::path::PathBuf;

fn main() {
    napi_build_ohos::setup();

    let manifest_dir = PathBuf::from(std::env::var("CARGO_MANIFEST_DIR").unwrap());
    // build_native.ps1 points this at the per-ABI procmgr build directory.
    let procmgr_build = match std::env::var_os("STARSHELL_PROCMGR_LIB_DIR") {
        Some(dir) => PathBuf::from(dir),
        None => manifest_dir
            .join("..")
            .join("..")
            .join("c-runtime")
            .join("procmgr")
            .join("build"),
    };
    println!("cargo:rustc-link-search=native={}", procmgr_build.display());
    println!("cargo:rustc-link-lib=static=procmgr");
    println!("cargo:rerun-if-env-changed=STARSHELL_PROCMGR_LIB_DIR");
    println!("cargo:rerun-if-env-changed=STARSHELL_ENABLE_PROBES");
    println!("cargo:rustc-check-cfg=cfg(starshell_probes)");
    let probes_enabled = std::env::var("STARSHELL_ENABLE_PROBES")
        .map(|v| v != "0")
        .unwrap_or(true);
    if probes_enabled {
        println!("cargo:rustc-cfg=starshell_probes");
    }
    println!(
        "cargo:rerun-if-changed={}",
        procmgr_build.join("libprocmgr.a").display()
    );
}
