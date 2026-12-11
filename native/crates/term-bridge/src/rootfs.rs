//! Rootfs tarball staging, ABI management, and ArkTS-injected sysroot path state.

use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};

use crate::{EVENT_SESSION_CHANGED, LOG_ERROR, LOG_INFO, LOG_WARN, log_message, notify_event, shell_log};

static INJECTED_SYSROOT: Mutex<Option<PathBuf>> = Mutex::new(None);
static ROOTFS_STAGE_STATE: AtomicU32 = AtomicU32::new(0);
static ROOTFS_STAGE_DETAIL: Mutex<String> = Mutex::new(String::new());

const ABI_MARKER: &str = ".starshell-abi";

/// Guest symlinks are stored as `<linkpath>.starshell_sym` sidecar files instead
/// of real links (the app sandbox denies symlink(2)); this is their single
/// representation, for archive symlinks and runtime ones alike. The format is
/// owned by the C runtime: `SG_SYM_SUFFIX` / `SG_SYM_MAGIC` in
/// scripts/glibc-ohos/starshell_gate.c and `SYM_SUFFIX` / `SYM_MAGIC` in
/// native/c-runtime/shim/fs_shim_internal.h.
const SYMLINK_SIDECAR_SUFFIX: &str = ".starshell_sym";
const SYMLINK_SIDECAR_MAGIC: &str = "STARSHELL_SYM:";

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
    // arm64 uses full-svc-rewrite directly against the rootfs glibc; x86_64
    // emulator allows file-backed exec directly.
    Some(bash)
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
    for bin in [
        "usr/local/bin/systemctl",
        "usr/local/bin/journalctl",
        "usr/sbin/policy-rc.d",
    ] {
        let p = root.join(bin);
        if p.exists() {
            set_guest_mode(&p, 0o755);
        }
    }
    patch_bashrc_fast_colors(root);
    true
}

/// Replace the stock `eval "$(dircolors -b)"` subprocess in `/root/.bashrc`
/// with an inline `LS_COLORS` fallback when `~/.dircolors` is absent, avoiding
/// a ~2.5s fork+exec on every no-JIT interactive bash startup.
fn patch_bashrc_fast_colors(root: &Path) {
    let bashrc = root.join("root/.bashrc");
    let Ok(raw) = std::fs::read_to_string(&bashrc) else {
        return;
    };
    const STOCK: &str = "test -r ~/.dircolors && eval \"$(dircolors -b ~/.dircolors)\" || eval \"$(dircolors -b)\"";
    if !raw.contains(STOCK) {
        return;
    }
    const FAST: &str = "if [ -r ~/.dircolors ]; then eval \"$(dircolors -b ~/.dircolors)\"; else LS_COLORS='rs=0:di=01;34:ln=01;36:mh=00:pi=40;33:so=01;35:do=01;35:bd=40;33;01:cd=40;33;01:or=40;31;01:mi=00:su=37;41:sg=30;43:ca=00:tw=30;42:ow=34;42:st=37;44:ex=01;32:*.tar=01;31:*.tgz=01;31:*.arc=01;31:*.arj=01;31:*.taz=01;31:*.lha=01;31:*.lz4=01;31:*.lzh=01;31:*.lzma=01;31:*.tlz=01;31:*.txz=01;31:*.tzo=01;31:*.t7z=01;31:*.zip=01;31:*.z=01;31:*.dz=01;31:*.gz=01;31:*.lrz=01;31:*.lz=01;31:*.lzo=01;31:*.xz=01;31:*.zst=01;31:*.tzst=01;31:*.bz2=01;31:*.bz=01;31:*.tbz=01;31:*.tbz2=01;31:*.tz=01;31:*.deb=01;31:*.rpm=01;31:*.jar=01;31:*.war=01;31:*.ear=01;31:*.sar=01;31:*.rar=01;31:*.alz=01;31:*.ace=01;31:*.zoo=01;31:*.cpio=01;31:*.7z=01;31:*.rz=01;31:*.cab=01;31:*.wim=01;31:*.swm=01;31:*.dwm=01;31:*.esd=01;31:*.avif=01;35:*.jpg=01;35:*.jpeg=01;35:*.mjpg=01;35:*.mjpeg=01;35:*.gif=01;35:*.bmp=01;35:*.pbm=01;35:*.pgm=01;35:*.ppm=01;35:*.tga=01;35:*.xbm=01;35:*.xpm=01;35:*.tif=01;35:*.tiff=01;35:*.png=01;35:*.svg=01;35:*.svgz=01;35:*.mng=01;35:*.pcx=01;35:*.mov=01;35:*.mpg=01;35:*.mpeg=01;35:*.m2v=01;35:*.mkv=01;35:*.webm=01;35:*.webp=01;35:*.ogm=01;35:*.mp4=01;35:*.m4v=01;35:*.mp4v=01;35:*.vob=01;35:*.qt=01;35:*.nuv=01;35:*.wmv=01;35:*.asf=01;35:*.rm=01;35:*.rmvb=01;35:*.flc=01;35:*.avi=01;35:*.fli=01;35:*.flv=01;35:*.gl=01;35:*.dl=01;35:*.xcf=01;35:*.xwd=01;35:*.yuv=01;35:*.cgm=01;35:*.emf=01;35:*.ogv=01;35:*.ogx=01;35:*.aac=00;36:*.au=00;36:*.flac=00;36:*.m4a=00;36:*.mid=00;36:*.midi=00;36:*.mka=00;36:*.mp3=00;36:*.mpc=00;36:*.ogg=00;36:*.ra=00;36:*.wav=00;36:*.oga=00;36:*.opus=00;36:*.spx=00;36:*.xspf=00;36:*~=00;90:*#=00;90:*.bak=00;90:*.old=00;90:*.orig=00;90:*.part=00;90:*.rej=00;90:*.swp=00;90:*.tmp=00;90:*.dpkg-dist=00;90:*.dpkg-old=00;90:*.ucf-dist=00;90:*.ucf-new=00;90:*.ucf-old=00;90:*.rpmnew=00;90:*.rpmorig=00;90:*.rpmsave=00;90:'; export LS_COLORS; fi";
    let _ = std::fs::write(&bashrc, raw.replace(STOCK, FAST));
}

/// Guest directories must never be group/world writable: the guest writes as
/// the app uid, and maintainer scripts that run Perl in taint mode
/// (`#!/usr/bin/perl -T`, e.g. adduser/addgroup) refuse to start when any
/// PATH entry is writable by group or others -- exactly as on a real Ubuntu.
/// The archive extractor lets the process umask decide the mode of implicitly
/// created parent directories, so re-assert the POSIX shape on every start.
#[cfg(unix)]
fn repair_guest_dir_modes(root: &Path) {
    use std::os::unix::fs::PermissionsExt;

    fn walk(root: &Path, dir: &Path, depth: u32) {
        if depth > 16 {
            return;
        }
        let Ok(entries) = std::fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            if !entry.file_type().map(|kind| kind.is_dir()).unwrap_or(false) {
                continue;
            }
            let path = entry.path();
            let relative = path
                .strip_prefix(root)
                .unwrap_or(&path)
                .to_string_lossy()
                .into_owned();
            let mode = std::fs::symlink_metadata(&path)
                .map(|meta| meta.permissions().mode() & 0o7777)
                .unwrap_or(0);
            let shared = relative == "tmp" || relative == "var/tmp" || relative == "dev/shm";
            if shared {
                if mode & 0o1000 == 0 || mode & 0o002 == 0 {
                    set_guest_mode(&path, 0o1777);
                }
            } else if mode & 0o022 != 0 {
                set_guest_mode(&path, mode & !0o022);
            }
            walk(root, &path, depth + 1);
        }
    }

    walk(root, root, 0);
}

#[cfg(not(unix))]
fn repair_guest_dir_modes(_root: &Path) {}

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
    let staged = |relative: &str| root.join(relative).is_file();
    // A merged-/usr sysroot keeps libc only under usr/lib: its /lib entry is a
    // symlink sidecar, so the legacy /lib path is checked for old stagings.
    if staged("usr/lib/aarch64-linux-gnu/libc.so.6") || staged("lib/aarch64-linux-gnu/libc.so.6") {
        return Some("arm64-v8a".to_string());
    }
    if staged("usr/lib/x86_64-linux-gnu/libc.so.6") || staged("lib/x86_64-linux-gnu/libc.so.6") {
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

/// Writes the sidecar that is the single representation of one archive symlink
/// (file or directory). Returns `false` when the path is already owned by a real
/// entry, or when its parent is not a real directory: entries below a symlinked
/// directory are aliases, and the canonical path already carries its own sidecar.
#[cfg(unix)]
fn write_symlink_sidecar(link: &Path, target: &str) -> std::io::Result<bool> {
    if target.is_empty() || std::fs::symlink_metadata(link).is_ok() {
        return Ok(false);
    }
    let Some(parent) = link.parent() else {
        return Ok(false);
    };
    if !parent.is_dir() {
        shell_log!(
            LOG_WARN,
            "skip sidecar {}: parent is not a real directory",
            link.display()
        );
        return Ok(false);
    }
    let mut sidecar = link.as_os_str().to_owned();
    sidecar.push(SYMLINK_SIDECAR_SUFFIX);
    std::fs::write(Path::new(&sidecar), [SYMLINK_SIDECAR_MAGIC, target].concat())?;
    Ok(true)
}

#[cfg(unix)]
fn extract_rootfs(archive_path: &Path, dest: &Path) -> std::io::Result<String> {
    use std::os::unix::fs::PermissionsExt;
    use std::path::Component;

    std::fs::create_dir_all(dest)?;
    let file = std::fs::File::open(archive_path)?;
    let reader = std::io::BufReader::with_capacity(256 * 1024, file);
    let decoder = flate2::read::GzDecoder::new(reader);
    let mut archive = tar::Archive::new(decoder);
    let mut files = 0u64;
    let mut dirs = 0u64;
    let mut symlinks: Vec<(PathBuf, String)> = Vec::new();
    let mut hardlinks: Vec<(PathBuf, PathBuf)> = Vec::new();

    for entry in archive.entries()? {
        let mut entry = entry?;
        let relative = entry.path()?.into_owned();
        if relative
            .components()
            .any(|c| matches!(c, Component::RootDir | Component::ParentDir | Component::Prefix(_)))
        {
            continue;
        }
        let kind = entry.header().entry_type();
        // Skip rules protect host-seeded state, but never hide a symlink: every
        // archive symlink is represented by its sidecar, whatever its path.
        if !kind.is_symlink() && rootfs_skip_entry(&relative, dest) {
            continue;
        }
        let out = dest.join(&relative);
        if kind.is_dir() {
            std::fs::create_dir_all(&out)?;
            dirs += 1;
        } else if kind.is_symlink() {
            if let Ok(Some(target)) = entry.link_name() {
                symlinks.push((relative, target.to_string_lossy().into_owned()));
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

    // Real directories that a merged-/usr archive cannot own (mode 1777 tmp and
    // friends) are seeded first so sidecar parents are real directories.
    let dest_text = dest.to_string_lossy();
    if !ensure_guest_layout(&dest_text) {
        shell_log!(LOG_WARN, "guest layout incomplete under {}", dest.display());
    }
    // Repair directory modes once in the background staging thread after extraction.
    repair_guest_dir_modes(dest);

    // The sandbox denies symlink(2): every archive symlink becomes a
    // `<linkpath>.starshell_sym` sidecar instead of a real link, copy or directory.
    //
    // The x86_64 emulator target runs the stock Ubuntu glibc (no patched gate,
    // so ld.so's own library opens are not interposed): there, file symlinks
    // are materialized as hardlinks/copies so ld.so can find e.g. libtinfo.so.6,
    // while directory symlinks (merged-/usr /bin, /lib) stay sidecars resolved
    // by the libc-level fs shim.
    let materialize_file_links = std::fs::read_to_string(dest.join(ABI_MARKER))
        .map(|abi| abi.trim().starts_with("x86_64"))
        .unwrap_or(false);
    let mut sidecars = 0u64;
    let mut materialized = 0u64;
    for (relative, target) in &symlinks {
        let link = dest.join(relative);
        if materialize_file_links {
            let raw = target.trim_start_matches('/');
            let candidate = if target.starts_with('/') {
                rootfs_normalize(Path::new(raw))
            } else {
                let parent = relative.parent().unwrap_or_else(|| Path::new(""));
                rootfs_normalize(&parent.join(raw))
            };
            let source = dest.join(&candidate);
            if source.is_file() && !link.exists() {
                if let Some(parent) = link.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                let ok = std::fs::hard_link(&source, &link).is_ok()
                    || std::fs::copy(&source, &link).is_ok();
                if ok {
                    materialized += 1;
                    continue;
                }
            }
        }
        if write_symlink_sidecar(&link, target)? {
            sidecars += 1;
        }
    }

    let summary = format!(
        "files={files} dirs={dirs} symlinks={} sidecars={sidecars} materialized={materialized} hardlinks={}",
        symlinks.len(),
        hardlinks.len()
    );
    std::fs::write(dest.join(".starshell-rootfs"), &summary)?;
    log_message(LOG_INFO, &format!("rootfs staged: {summary}"));
    Ok(summary)
}

#[cfg(not(unix))]
fn extract_rootfs(_archive: &Path, _dest: &Path) -> std::io::Result<String> {
    Err(std::io::Error::new(
        std::io::ErrorKind::Unsupported,
        "unix only",
    ))
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;

    type TestArchive = tar::Builder<flate2::write::GzEncoder<std::fs::File>>;

    fn scratch_dir(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!(
            "starshell-rootfs-{name}-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).expect("create scratch dir");
        dir
    }

    fn append(
        builder: &mut TestArchive,
        path: &str,
        kind: tar::EntryType,
        mode: u32,
        data: &[u8],
        link: Option<&str>,
    ) {
        let mut header = tar::Header::new_gnu();
        header.set_entry_type(kind);
        header.set_mode(mode);
        header.set_size(data.len() as u64);
        header.set_mtime(0);
        if let Some(target) = link {
            header.set_link_name(target).expect("set link name");
        }
        builder
            .append_data(&mut header, path, data)
            .expect("append tar entry");
    }

    fn read_sidecar(dest: &Path, link: &str) -> String {
        let mut sidecar = dest.join(link).into_os_string();
        sidecar.push(SYMLINK_SIDECAR_SUFFIX);
        std::fs::read_to_string(PathBuf::from(sidecar)).expect("read sidecar")
    }

    /// The staged base archive: `/bin`, `/sbin` and `/lib` are merged-/usr
    /// directory symlinks, `/bin/sh` lives at its canonical path `usr/bin/sh`,
    /// plus a hardlink and a cert symlink under the skipped `etc/ssl` prefix.
    fn write_test_archive(dir: &Path) -> PathBuf {
        let archive = dir.join("ubuntu-base.tar.gz");
        let file = std::fs::File::create(&archive).expect("create archive");
        let encoder = flate2::write::GzEncoder::new(file, flate2::Compression::fast());
        let mut builder = tar::Builder::new(encoder);
        for directory in ["usr/", "usr/bin/", "etc/"] {
            append(
                &mut builder,
                directory,
                tar::EntryType::Directory,
                0o755,
                b"",
                None,
            );
        }
        append(
            &mut builder,
            "usr/bin/dash",
            tar::EntryType::Regular,
            0o755,
            b"#!/bin/sh\n",
            None,
        );
        append(
            &mut builder,
            "usr/bin/bash",
            tar::EntryType::Link,
            0o755,
            b"",
            Some("usr/bin/dash"),
        );
        append(
            &mut builder,
            "bin",
            tar::EntryType::Symlink,
            0o777,
            b"",
            Some("usr/bin"),
        );
        append(
            &mut builder,
            "sbin",
            tar::EntryType::Symlink,
            0o777,
            b"",
            Some("usr/sbin"),
        );
        append(
            &mut builder,
            "lib",
            tar::EntryType::Symlink,
            0o777,
            b"",
            Some("usr/lib"),
        );
        append(
            &mut builder,
            "usr/bin/sh",
            tar::EntryType::Symlink,
            0o777,
            b"",
            Some("dash"),
        );
        append(
            &mut builder,
            "etc/ssl/certs/roots.pem",
            tar::EntryType::Symlink,
            0o777,
            b"",
            Some("/usr/share/ca-certificates/roots.pem"),
        );
        builder
            .into_inner()
            .expect("finish tar")
            .finish()
            .expect("finish gzip");
        archive
    }

    #[test]
    fn archive_symlinks_become_sidecars() {
        let scratch = scratch_dir("sidecars");
        let archive = write_test_archive(&scratch);
        let dest = scratch.join("sysroot");

        let summary = extract_rootfs(&archive, &dest).expect("extract rootfs");
        assert_eq!(
            summary, "files=1 dirs=3 symlinks=5 sidecars=5 materialized=0 hardlinks=1",
            "summary"
        );

        // Merged-/usr directory symlinks: sidecars only, no directory placeholders.
        assert_eq!(read_sidecar(&dest, "bin"), "STARSHELL_SYM:usr/bin");
        assert_eq!(read_sidecar(&dest, "sbin"), "STARSHELL_SYM:usr/sbin");
        assert_eq!(read_sidecar(&dest, "lib"), "STARSHELL_SYM:usr/lib");
        // The sh symlink is stored at its merged path; /bin/sh resolves through
        // the /bin sidecar followed by this one.
        assert_eq!(read_sidecar(&dest, "usr/bin/sh"), "STARSHELL_SYM:dash");
        // Skip rules no longer hide symlinks under a skipped prefix.
        assert_eq!(
            read_sidecar(&dest, "etc/ssl/certs/roots.pem"),
            "STARSHELL_SYM:/usr/share/ca-certificates/roots.pem"
        );
        for link in ["bin", "sbin", "lib", "usr/bin/sh"] {
            assert!(
                std::fs::symlink_metadata(dest.join(link)).is_err(),
                "{link} must not be materialized"
            );
        }

        // Regular files, hardlinks and the real guest layout are untouched.
        assert_eq!(
            std::fs::read(dest.join("usr/bin/dash")).expect("dash"),
            b"#!/bin/sh\n"
        );
        assert_eq!(
            std::fs::read(dest.join("usr/bin/bash")).expect("bash hardlink"),
            b"#!/bin/sh\n"
        );
        for dir in [
            "root",
            "tmp",
            "var/tmp",
            "usr/local/bin",
            "usr/sbin",
            "etc/ssl/certs",
        ] {
            assert!(dest.join(dir).is_dir(), "{dir} must be a real directory");
        }
        assert!(dest.join(".starshell-rootfs").is_file());

        // Re-staging over a staged sysroot stays idempotent.
        let summary = extract_rootfs(&archive, &dest).expect("re-extract rootfs");
        assert_eq!(
            summary,
            "files=1 dirs=3 symlinks=5 sidecars=5 materialized=0 hardlinks=1"
        );
        assert_eq!(read_sidecar(&dest, "bin"), "STARSHELL_SYM:usr/bin");

        std::fs::remove_dir_all(&scratch).ok();
    }

    /// Opt-in end-to-end stage of the real bundled Ubuntu base archive:
    /// `STARSHELL_TEST_ROOTFS=<path/to/ubuntu-base.tar.gz> cargo test`.
    #[test]
    fn bundled_ubuntu_base_stages_links_as_sidecars() {
        let Some(asset) = std::env::var_os("STARSHELL_TEST_ROOTFS") else {
            return;
        };
        let scratch = scratch_dir("bundled");
        let dest = scratch.join("sysroot");
        let summary =
            extract_rootfs(Path::new(&asset), &dest).expect("extract bundled rootfs");
        let count = |name: &str| {
            summary
                .split_whitespace()
                .find_map(|field| field.strip_prefix(&format!("{name}=")))
                .and_then(|value| value.parse::<u64>().ok())
                .unwrap_or_else(|| panic!("{name} in summary: {summary}"))
        };
        assert_eq!(count("sidecars"), count("symlinks"), "summary: {summary}");

        for (link, target) in [
            ("bin", "usr/bin"),
            ("sbin", "usr/sbin"),
            ("lib", "usr/lib"),
            ("usr/bin/sh", "dash"),
        ] {
            assert_eq!(
                read_sidecar(&dest, link),
                format!("STARSHELL_SYM:{target}"),
                "{link}"
            );
            assert!(
                std::fs::symlink_metadata(dest.join(link)).is_err(),
                "{link} must not be materialized"
            );
        }
        assert!(dest.join("usr/bin/bash").is_file(), "usr/bin/bash");

        std::fs::remove_dir_all(&scratch).ok();
    }
}
