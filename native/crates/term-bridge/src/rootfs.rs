//! Rootfs tarball staging, ABI management, and ArkTS-injected sysroot path state.

use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::{EVENT_SESSION_CHANGED, LOG_ERROR, LOG_INFO, LOG_WARN, log_message, notify_event, shell_log};

static INJECTED_SYSROOT: Mutex<Option<PathBuf>> = Mutex::new(None);
static ROOTFS_STAGE_STATE: AtomicU32 = AtomicU32::new(0);
static ROOTFS_STAGE_DETAIL: Mutex<String> = Mutex::new(String::new());

const ABI_MARKER: &str = ".starshell-abi";

/// Logs the missing-sysroot diagnostic once instead of on every lookup.
static WARNED_NO_SYSROOT: AtomicBool = AtomicBool::new(false);

/// Records the sysroot path injected by ArkTS (`context.filesDir + "/sysroot"`)
/// and propagates `filesDir` down to `procmgr`.
pub fn set_injected_sysroot(sysroot: &str) {
    let path = PathBuf::from(sysroot);
    if let Some(files_dir) = path.parent().and_then(|p| p.to_str()) {
        term_transport::set_files_dir(files_dir);
    }
    if let Ok(mut guard) = INJECTED_SYSROOT.lock() {
        *guard = Some(path);
    }
}

/// Returns the staged sysroot path (`STARSHELL_SYSROOT` env override, else ArkTS-injected path).
pub fn sysroot_path() -> Option<PathBuf> {
    if let Some(env_path) = std::env::var_os("STARSHELL_SYSROOT") {
        return Some(PathBuf::from(env_path));
    }
    let injected = INJECTED_SYSROOT
        .lock()
        .ok()
        .and_then(|guard| guard.clone());
    if injected.is_none() && !WARNED_NO_SYSROOT.swap(true, Ordering::Relaxed) {
        log_message(LOG_ERROR, "sysroot path not injected by ArkTS yet");
    }
    injected
}

/// Returns the staged Ubuntu bash once the rootfs runtime is ready on this device.
pub fn rootfs_shell() -> Option<PathBuf> {
    let sysroot = sysroot_path()?;
    let bash = sysroot.join("usr/bin/bash");
    if !bash.is_file() {
        return None;
    }
    // arm64 needs the patched glibc + shim staged next to the sysroot. The x86_64
    // emulator allows file-backed exec, so it runs the rootfs glibc directly.
    let staged_abi = std::fs::read_to_string(sysroot.join(ABI_MARKER))
        .ok()
        .map(|value| value.trim().to_string());
    let needs_shim = staged_abi
        .as_deref()
        .map(|abi| abi.starts_with("arm64"))
        .unwrap_or(true);
    if !needs_shim {
        return Some(bash);
    }
    let shim_isolated = sysroot
        .parent()
        .map(|p| p.join("glibc-ohos/libfs_shim_glibc.so"))
        .is_some_and(|p| p.is_file());
    let shim_legacy = sysroot.join("lib/libfs_shim_glibc.so").is_file();
    (shim_isolated || shim_legacy).then_some(bash)
}

const DEFAULT_GUEST_IDENTITY: &str = "Linux";
const DEFAULT_RESOLV_CONF: &str = "nameserver 8.8.8.8\nnameserver 1.1.1.1\n";
const DEFAULT_HOSTS: &str = "127.0.0.1 localhost\n::1 localhost\n";

/// Human-readable guest runtime description for logs and the bridge banner.
///
/// The identity is read from the staged `etc/os-release`; the glibc build tag
/// comes from the `glibc-ohos/.glibc-build` sidecar installed next to the sysroot.
pub fn runtime_description(arch: &str) -> String {
    let sysroot = sysroot_path();
    let identity = sysroot
        .as_deref()
        .map(os_release_identity)
        .unwrap_or_else(|| DEFAULT_GUEST_IDENTITY.to_string());
    let glibc_tag = sysroot
        .as_deref()
        .and_then(|sysroot| sysroot.parent())
        .and_then(|files_dir| std::fs::read_to_string(files_dir.join("glibc-ohos/.glibc-build")).ok())
        .map(|tag| tag.trim().to_string())
        .filter(|tag| !tag.is_empty());
    match glibc_tag {
        Some(tag) => format!("{identity} {arch} / {tag}"),
        None => format!("{identity} {arch}"),
    }
}

/// Reads the guest identity from `etc/os-release`: PRETTY_NAME, else NAME +
/// VERSION, else a generic "Linux" fallback.
fn os_release_identity(sysroot: &Path) -> String {
    let Ok(text) = std::fs::read_to_string(sysroot.join("etc/os-release")) else {
        return DEFAULT_GUEST_IDENTITY.to_string();
    };
    let mut name = None;
    let mut version = None;
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let Some((key, raw_value)) = line.split_once('=') else {
            continue;
        };
        let value = raw_value
            .trim()
            .trim_matches(|c| c == '"' || c == '\'')
            .trim();
        if value.is_empty() {
            continue;
        }
        match key.trim() {
            "PRETTY_NAME" => return value.to_string(),
            "NAME" => name = Some(value.to_string()),
            "VERSION" => version = Some(value.to_string()),
            _ => {}
        }
    }
    match (name, version) {
        (Some(name), Some(version)) => format!("{name} {version}"),
        (Some(name), None) => name,
        (None, _) => DEFAULT_GUEST_IDENTITY.to_string(),
    }
}

/// Creates the guest POSIX base layout under `dest` and seeds generic DNS/hosts
/// defaults when they are missing or empty. Idempotent, so it runs both on every
/// start (cheap mkdir/chmod) and once after rootfs extraction.
pub fn ensure_guest_layout(dest: &str) -> bool {
    let root = Path::new(dest);
    if let Err(err) = std::fs::create_dir_all(root) {
        log_message(LOG_ERROR, &format!("create {}: {err}", root.display()));
        return false;
    }
    let dirs = [
        (root.join("root"), 0o700),
        (root.join("tmp"), 0o1777),
        (root.join("var/tmp"), 0o1777),
        (root.join("usr/local/bin"), 0o755),
        (root.join("usr/sbin"), 0o755),
        (root.join("etc/ssl/certs"), 0o755),
    ];
    set_guest_mode(root, 0o755);
    for (dir, mode) in &dirs {
        if let Err(err) = std::fs::create_dir_all(dir) {
            log_message(LOG_ERROR, &format!("create {}: {err}", dir.display()));
            return false;
        }
        set_guest_mode(dir, *mode);
    }
    ensure_guest_file(&root.join("etc/resolv.conf"), DEFAULT_RESOLV_CONF);
    ensure_guest_file(&root.join("etc/hosts"), DEFAULT_HOSTS);
    true
}

/// Writes `contents` only when the file is absent or empty, so guest edits win.
fn ensure_guest_file(path: &Path, contents: &str) {
    let existing = std::fs::metadata(path).map(|meta| meta.len()).unwrap_or(0);
    if existing > 0 {
        return;
    }
    if let Err(err) = std::fs::write(path, contents) {
        log_message(LOG_WARN, &format!("seed {}: {err}", path.display()));
    }
}

#[cfg(unix)]
fn set_guest_mode(path: &Path, mode: u32) {
    use std::os::unix::fs::PermissionsExt;
    if let Err(err) = std::fs::set_permissions(path, std::fs::Permissions::from_mode(mode)) {
        log_message(
            LOG_WARN,
            &format!("chmod {} {mode:o}: {err}", path.display()),
        );
    }
}

#[cfg(not(unix))]
fn set_guest_mode(_path: &Path, _mode: u32) {}

/// Prepares the staged runtime directory for a specific ABI.
pub fn prepare_runtime_abi(dest: &str, abi: &str) -> bool {
    set_injected_sysroot(dest);
    let root = Path::new(dest);
    let marker = root.join(ABI_MARKER);
    let current = std::fs::read_to_string(&marker)
        .ok()
        .map(|text| text.trim().to_string());
    if current.as_deref() != Some(abi) {
        let staged_abi = detect_staged_abi(root);
        let adopt = staged_abi.as_deref() == Some(abi);
        if !adopt
            && root.exists()
            && let Err(err) = std::fs::remove_dir_all(root)
        {
            log_message(LOG_ERROR, &format!("reset runtime {dest} for {abi}: {err}"));
            return false;
        }
        if let Err(err) = std::fs::create_dir_all(root) {
            log_message(LOG_ERROR, &format!("create runtime {dest}: {err}"));
            return false;
        }
        let _ = std::fs::write(&marker, format!("{abi}\n"));
        if adopt {
            shell_log!(LOG_INFO, "runtime adopted for {abi} (kept {dest})");
        } else {
            shell_log!(LOG_INFO, "runtime staged for {abi} (reset {dest})");
        }
    }

    if abi.starts_with("x86_64") {
        materialize_x86_64_interp(dest);
    }
    ensure_guest_layout(dest)
}

fn detect_staged_abi(root: &Path) -> Option<String> {
    if root.join("lib/aarch64-linux-gnu/libc.so.6").is_file() {
        return Some("arm64-v8a".to_string());
    }
    if root.join("usr/lib/x86_64-linux-gnu/libc.so.6").is_file()
        || root.join("lib/x86_64-linux-gnu/libc.so.6").is_file()
    {
        return Some("x86_64".to_string());
    }
    None
}

fn materialize_x86_64_interp(dest: &str) -> bool {
    let root = Path::new(dest);
    let dst_dir = root.join("lib64");
    let dst = dst_dir.join("ld-linux-x86-64.so.2");
    if dst.is_file() {
        return true;
    }
    let candidates = [
        root.join("usr/lib64/ld-linux-x86-64.so.2"),
        root.join("usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"),
        root.join("lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"),
    ];
    for candidate in candidates {
        if !candidate.is_file() {
            continue;
        }
        if dst_dir.exists() && !dst_dir.is_dir() {
            let _ = std::fs::remove_file(&dst_dir);
        }
        let _ = std::fs::create_dir_all(&dst_dir);
        let ok = std::fs::hard_link(&candidate, &dst).is_ok()
            || std::fs::copy(&candidate, &dst).is_ok();
        if ok {
            shell_log!(
                LOG_INFO,
                "materialized x86_64 interpreter from {}",
                candidate.display()
            );
            return true;
        }
    }
    shell_log!(LOG_WARN, "x86_64 interpreter not found under {dest}/usr/lib64");
    false
}

/// Starts background rootfs extraction and notifies ArkTS via `EVENT_SESSION_CHANGED`.
pub fn start_rootfs_stage(archive: String, dest: String) -> bool {
    set_injected_sysroot(&dest);
    // Allow retry after a failure (state 3) instead of latching the runtime unusable.
    let previous = ROOTFS_STAGE_STATE.load(Ordering::Acquire);
    if previous == 1
        || ROOTFS_STAGE_STATE
            .compare_exchange(previous, 1, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
    {
        return false;
    }
    *ROOTFS_STAGE_DETAIL
        .lock()
        .unwrap_or_else(|err| err.into_inner()) = String::new();
    std::thread::Builder::new()
        .name("starshell-rootfs".to_string())
        .spawn(move || {
            let result = extract_rootfs(Path::new(&archive), Path::new(&dest));
            if result.is_ok() {
                materialize_x86_64_interp(&dest);
                crate::respawn_after_stage();
            }
            let mut detail = ROOTFS_STAGE_DETAIL
                .lock()
                .unwrap_or_else(|err| err.into_inner());
            match result {
                Ok(summary) => {
                    *detail = summary;
                    ROOTFS_STAGE_STATE.store(2, Ordering::Release);
                    drop(detail);
                    notify_event(EVENT_SESSION_CHANGED, "runtime ready");
                }
                Err(err) => {
                    *detail = format!("{err}");
                    ROOTFS_STAGE_STATE.store(3, Ordering::Release);
                    drop(detail);
                    notify_event(EVENT_SESSION_CHANGED, "runtime stage failed");
                }
            }
        })
        .is_ok()
}

pub fn rootfs_stage_status() -> (u32, String) {
    let state = ROOTFS_STAGE_STATE.load(Ordering::Acquire);
    let detail = ROOTFS_STAGE_DETAIL
        .lock()
        .map(|detail| detail.clone())
        .unwrap_or_default();
    (state, detail)
}

fn rootfs_normalize(path: &Path) -> PathBuf {
    use std::path::Component;
    let mut out = PathBuf::new();
    for component in path.components() {
        match component {
            Component::ParentDir => {
                out.pop();
            }
            Component::CurDir => {}
            other => out.push(other.as_os_str()),
        }
    }
    out
}

fn rootfs_skip_entry(relative: &Path, _dest: &Path) -> bool {
    let text = relative.to_string_lossy();
    text == "etc/resolv.conf"
        || text == "etc/hosts"
        || text.starts_with("etc/ssl/")
        || text == "etc/ld.so.cache"
        || text.starts_with("dev/")
}

#[cfg(unix)]
fn extract_rootfs(archive_path: &Path, dest: &Path) -> std::io::Result<String> {
    use std::os::unix::fs::PermissionsExt;
    use std::path::Component;

    std::fs::create_dir_all(dest)?;
    let file = std::fs::File::open(archive_path)?;
    let decoder = flate2::read::GzDecoder::new(file);
    let mut archive = tar::Archive::new(decoder);
    let mut files = 0u64;
    let mut links: Vec<(PathBuf, String)> = Vec::new();
    let mut hardlinks: Vec<(PathBuf, PathBuf)> = Vec::new();
    let mut dirs = 0u64;

    for entry in archive.entries()? {
        let mut entry = entry?;
        let relative = entry.path()?.into_owned();
        if relative
            .components()
            .any(|c| matches!(c, Component::RootDir | Component::ParentDir | Component::Prefix(_)))
        {
            continue;
        }
        if rootfs_skip_entry(&relative, dest) {
            continue;
        }
        let kind = entry.header().entry_type();
        let out = dest.join(&relative);
        if kind.is_dir() {
            std::fs::create_dir_all(&out)?;
            dirs += 1;
        } else if kind.is_symlink() {
            if let Ok(Some(target)) = entry.link_name() {
                links.push((relative, target.to_string_lossy().into_owned()));
            }
        } else if kind.is_hard_link() {
            if let Ok(Some(target)) = entry.link_name() {
                let target = rootfs_normalize(&target);
                hardlinks.push((relative, target));
            }
        } else if kind.is_file() {
            if let Some(parent) = out.parent() {
                std::fs::create_dir_all(parent)?;
            }
            let mode = entry.header().mode().unwrap_or(0o644) & 0o777;
            let mut sink = std::fs::OpenOptions::new()
                .create(true)
                .truncate(true)
                .write(true)
                .open(&out)?;
            std::io::copy(&mut entry, &mut sink)?;
            let _ = std::fs::set_permissions(&out, std::fs::Permissions::from_mode(mode));
            files += 1;
        }
    }

    for (relative, target) in &hardlinks {
        let out = dest.join(relative);
        // Hardlink targets come from the archive: clamp absolute/parent paths to `dest`.
        let target_text = target.to_string_lossy();
        let clamped = rootfs_normalize(Path::new(target_text.trim_start_matches('/')));
        let source = dest.join(&clamped);
        if !source.starts_with(dest) {
            continue;
        }
        if source.exists() && !out.exists() {
            if let Some(parent) = out.parent() {
                std::fs::create_dir_all(parent)?;
            }
            let _ = std::fs::copy(&source, &out);
        }
    }

    let mut materialized = 0u64;
    for _ in 0..4 {
        let mut progressed = false;
        for (relative, target) in &links {
            let out = dest.join(relative);
            if std::fs::symlink_metadata(&out).is_ok() {
                continue;
            }
            let raw = PathBuf::from(target);
            let resolved = if raw.is_absolute() {
                dest.join(rootfs_normalize(raw.strip_prefix("/").unwrap_or(&raw)))
            } else {
                dest.join(rootfs_normalize(
                    &relative.parent().unwrap_or(Path::new("")).join(&raw),
                ))
            };
            if !resolved.starts_with(dest) {
                continue;
            }
            if let Ok(metadata) = std::fs::metadata(&resolved)
                && metadata.is_file()
            {
                if let Some(parent) = out.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                if std::fs::copy(&resolved, &out).is_ok() {
                    materialized += 1;
                    progressed = true;
                }
            }
        }
        if !progressed {
            break;
        }
    }

    // No sidecar manifest is written: runtime symlinks are owned by the guest glibc gate.
    let summary = format!(
        "files={files} dirs={dirs} links={} materialized={materialized} hardlinks={}",
        links.len(),
        hardlinks.len()
    );
    std::fs::write(dest.join(".starshell-rootfs"), &summary)?;
    log_message(LOG_INFO, &format!("rootfs staged: {summary}"));
    let dest_text = dest.to_string_lossy();
    if !ensure_guest_layout(&dest_text) {
        shell_log!(LOG_WARN, "guest layout incomplete under {}", dest.display());
    }
    Ok(summary)
}

#[cfg(not(unix))]
fn extract_rootfs(_archive: &Path, _dest: &Path) -> std::io::Result<String> {
    Err(std::io::Error::new(
        std::io::ErrorKind::Unsupported,
        "unix only",
    ))
}
