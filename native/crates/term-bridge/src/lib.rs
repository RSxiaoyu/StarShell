//! `ohos-rs` N-API bridge & XComponent surface lifecycle host for StarShell.

mod render_engine;
mod render_loop;
mod rootfs;

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};

use core::ffi::{c_char, c_int};
use napi_derive_ohos::napi;
use napi_ohos::bindgen_prelude::{FnArgs, Function, Object};
use napi_ohos::threadsafe_function::{ThreadsafeFunction, ThreadsafeFunctionCallMode};
use napi_ohos::{Env, Result};
use ohos_xcomponent_binding::{NativeXComponent, WindowRaw, XComponent, XComponentRaw};
use std::ffi::CString;
use term_render_vk::VkRenderer;
use term_text::TextEngine;
use term_transport::{SessionDriver, SoftPtyDriver};
use term_vt::{VtTerminal, cell_flags};

use render_loop::{
    AppState, TabSession, ensure_render_thread, finish_mutation, retire_sessions,
    wait_render_flight_idle, wake_render_thread,
};

pub(crate) const ATLAS_SIZE: u32 = 2048;
pub(crate) const BASE_FONT_PX: f32 = 34.0;
pub(crate) const SIDE_PAD_PX: f32 = 16.0;
pub(crate) const TOP_PAD_PX: f32 = 16.0;

const LOG_DOMAIN: u32 = 0x0000;
pub(crate) const LOG_INFO: c_int = 4;
pub(crate) const LOG_WARN: c_int = 5;
pub(crate) const LOG_ERROR: c_int = 6;

#[link(name = "hilog_ndk.z")]
unsafe extern "C" {
    fn OH_LOG_Print(
        log_type: c_int,
        level: c_int,
        domain: u32,
        tag: *const c_char,
        fmt: *const c_char,
        ...
    ) -> c_int;
}

/// Bridges Rust diagnostics into hilog so initialization and I/O failures are observable.
pub(crate) fn log_message(level: c_int, message: &str) {
    let Ok(c_message) = CString::new(message) else {
        return;
    };
    unsafe {
        OH_LOG_Print(
            0,
            level,
            LOG_DOMAIN,
            c"StarShell".as_ptr(),
            c"%{public}s".as_ptr(),
            c_message.as_ptr(),
        );
    }
}

#[macro_export]
macro_rules! shell_log {
    ($level:expr, $($arg:tt)*) => {
        $crate::log_message($level, &format!($($arg)*))
    };
}

fn bridge_error(message: impl Into<String>) -> napi_ohos::Error {
    let message = message.into();
    log_message(LOG_ERROR, &message);
    napi_ohos::Error::from_reason(message)
}

/// Event kinds pushed to ArkTS through `set_event_sink`.
pub(crate) const EVENT_SESSION_CHANGED: u32 = 1;
pub(crate) const EVENT_RENDER_ERROR: u32 = 2;
/// OSC 52 / Kitty clipboard **write** from the guest; ArkTS copies the detail to the
/// system clipboard. There is deliberately no read event: guest programs must never
/// be able to read the user clipboard through the terminal.
pub(crate) const EVENT_CLIPBOARD_WRITE: u32 = 3;

/// Routes OSC 52 / Kitty clipboard writes from the guest to ArkTS. The sink is
/// installed on every terminal; clipboard **reads** stay unsupported by design.
fn install_clipboard_sink(vt: &mut VtTerminal) {
    let sink: Arc<term_vt::ClipboardTextSink> = Arc::new(|text: &str| {
        notify_event(EVENT_CLIPBOARD_WRITE, text);
        true
    });
    vt.set_clipboard_text_sink(sink);
}

/// Poison-recovering state cell. A panic inside one holder must not brick the whole app:
/// unlike a plain `Mutex`, a poisoned lock is recovered instead of failing every subsequent call.
pub(crate) struct StateCell {
    inner: Mutex<Option<AppState>>,
}

impl StateCell {
    const fn new() -> Self {
        Self {
            inner: Mutex::new(None),
        }
    }

    pub fn lock(&self) -> std::result::Result<MutexGuard<'_, Option<AppState>>, ()> {
        Ok(self
            .inner
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner()))
    }
}

pub(crate) static STATE: StateCell = StateCell::new();

type SessionEventSink = ThreadsafeFunction<
    (u32, String),
    (),
    FnArgs<(u32, String)>,
    napi_ohos::Status,
    false,
    false,
    0,
>;
static EVENT_SINK: Mutex<Option<SessionEventSink>> = Mutex::new(None);

pub(crate) fn notify_event(kind: u32, detail: &str) {
    match EVENT_SINK.lock() {
        Ok(sink) => match sink.as_ref() {
            Some(tsfn) => {
                let status = tsfn.call(
                    (kind, detail.to_string()),
                    ThreadsafeFunctionCallMode::NonBlocking,
                );
                if !matches!(status, napi_ohos::Status::Ok) {
                    shell_log!(LOG_WARN, "event sink call failed (kind={kind}): {status:?}");
                }
            }
            None => shell_log!(LOG_INFO, "event sink not registered yet: {detail}"),
        },
        Err(_) => shell_log!(LOG_WARN, "event sink lock poisoned"),
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
struct StarshellCaps {
    can_fork: bool,
    can_exec: bool,
    exec_errno: c_int,
    can_jit_rwx: bool,
    jit_errno: c_int,
}

unsafe extern "C" {
    fn starshell_probe_caps() -> StarshellCaps;
    fn starshell_qemu_global_mode() -> c_int;
}

/// True when guest programs must run under the global QEMU TCI fallback.
fn qemu_global_mode() -> bool {
    unsafe { starshell_qemu_global_mode() != 0 }
}

/// Execution route reported in logs/banner.
fn runtime_route_label(caps: &StarshellCaps) -> &'static str {
    if cfg!(target_arch = "x86_64") {
        "native(emulator)"
    } else if qemu_global_mode() {
        if caps.can_jit_rwx {
            "qemu-tci(forced)"
        } else {
            "qemu-tci(no prctl-rwx)"
        }
    } else {
        "elfloader(prctl-rwx)"
    }
}

/// Spawns the real rootfs bash: native loader with jit/prctl-rwx, or the
/// global TCI emulator without it.  Returns `(None, None)` while the rootfs is
/// still staging, so the UI can keep the initialization overlay up instead of
/// showing a placeholder shell.
fn spawn_shell(cols: u16, rows: u16) -> (Option<Box<dyn SessionDriver>>, Option<String>) {
    let Some(bash) = rootfs::rootfs_shell() else {
        return (None, None);
    };
    let Some(path) = bash.to_str() else {
        return (
            None,
            Some("rootfs bash path is not valid UTF-8".to_string()),
        );
    };
    match SoftPtyDriver::spawn_elf(path, &["bash", "-i"], cols, rows) {
        Ok(driver) => {
            shell_log!(LOG_INFO, "session: rootfs bash ({path})");
            (Some(Box::new(driver)), None)
        }
        Err(err) => {
            let message = format!("rootfs bash spawn failed: {err}");
            shell_log!(LOG_ERROR, "{message}");
            (None, Some(message))
        }
    }
}
/// Reaps former session drivers on a detached thread: closing a session may
/// waitpid for the child, so it must never block the UI or render thread.
pub(crate) fn reap_drivers_detached(mut drivers: Vec<Box<dyn SessionDriver>>) {
    if drivers.is_empty() {
        return;
    }
    let _ = std::thread::Builder::new()
        .name("starshell-reap-all".to_string())
        .spawn(move || drivers.clear());
}

/// Writes UTF-8 input bytes (IME, virtual keys, commands) into the active SoftPTY.
#[napi]
pub fn write_input(data: String) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    {
        let tab = state
            .tabs
            .get_mut(idx)
            .ok_or_else(|| bridge_error("active session disappeared"))?;
        if tab.dead {
            return Err(bridge_error("active session has exited"));
        }
        // Ctrl+C stays a normal byte: the guest line discipline decides whether it
        // becomes SIGINT (ISIG) or reaches a raw-mode program such as vim.
        let driver = tab
            .driver
            .as_mut()
            .ok_or_else(|| bridge_error("active session has no shell process"))?;
        driver
            .write_input(data.as_bytes())
            .map_err(|err| bridge_error(format!("write_input failed: {err}")))?;
        // Best-effort flush; the render thread resumes via POLLOUT when needed.
        let _ = driver.flush_pending();
    }
    state.cursor_visible = true;
    state.last_blink = Instant::now();
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Encodes and writes a physical/virtual key event via `libghostty-vt`'s `ghostty_key_encoder`
/// (with Kitty Keyboard Protocol negotiation).
#[napi]
pub fn handle_key_event(action: u8, key_code: i32, mods: u16, utf8: String) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    let encoded = {
        let tab = state
            .tabs
            .get_mut(idx)
            .ok_or_else(|| bridge_error("active session disappeared"))?;
        if tab.dead {
            return Err(bridge_error("active session has exited"));
        }
        tab.vt.encode_key(action, key_code, mods, &utf8)
    };
    if encoded.is_empty() {
        return Ok(false);
    }
    {
        let tab = state
            .tabs
            .get_mut(idx)
            .ok_or_else(|| bridge_error("active session disappeared"))?;
        let driver = tab
            .driver
            .as_mut()
            .ok_or_else(|| bridge_error("active session has no shell process"))?;
        driver
            .write_input(&encoded)
            .map_err(|err| bridge_error(format!("handle_key_event write failed: {err}")))?;
        let _ = driver.flush_pending();
    }
    state.cursor_visible = true;
    state.last_blink = Instant::now();
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Sends a POSIX signal (e.g. `2` for `SIGINT` / Ctrl+C) to the active session process group.
#[napi]
pub fn send_signal(sig: i32) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    {
        let driver = state
            .tabs
            .get_mut(idx)
            .and_then(|tab| tab.driver.as_mut())
            .ok_or_else(|| bridge_error("active session has no shell process"))?;
        driver
            .send_signal(sig)
            .map_err(|err| bridge_error(format!("send_signal({sig}) failed: {err}")))?;
    }
    state.cursor_visible = true;
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Scrolls scrollback history by `delta_rows` (negative = up, positive = down),
/// or emits SGR mouse wheel sequences when alternate screen + mouse tracking are active.
#[napi]
pub fn scroll_viewport(delta_rows: i32, cell_x: i32, cell_y: i32) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    if delta_rows == 0 {
        return Ok(false);
    }
    let idx = state.active_tab;
    // A reset can leave the bridge with zero sessions: treat it as a no-op instead
    // of indexing the empty tab list.
    let Some(tab) = state.tabs.get(idx) else {
        return Ok(false);
    };
    let mouse_report = tab.vt.is_alternate_screen() && tab.vt.is_mouse_tracking();
    if mouse_report {
        let btn = if delta_rows < 0 { 64 } else { 65 };
        let cx = cell_x.max(1);
        let cy = cell_y.max(1);
        let steps = delta_rows.unsigned_abs().min(5);
        {
            let driver = state
                .tabs
                .get_mut(idx)
                .and_then(|tab| tab.driver.as_mut())
                .ok_or_else(|| bridge_error("active session has no shell process"))?;
            for _ in 0..steps {
                let seq = format!("\x1b[<{btn};{cx};{cy}M");
                driver
                    .write_input(seq.as_bytes())
                    .map_err(|err| bridge_error(format!("mouse report failed: {err}")))?;
            }
        }
        let rendered = finish_mutation(state, true);
        drop(guard);
        wake_render_thread();
        return Ok(rendered);
    }
    if let Some(tab) = state.tabs.get_mut(idx) {
        tab.vt.scroll_viewport(delta_rows as isize);
    }
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Returns the current cell height in pixels for gesture row conversion.
#[napi]
pub fn get_cell_height() -> f64 {
    let Ok(guard) = STATE.lock() else {
        return 45.0;
    };
    guard.as_ref().map(|s| s.cell_h_px as f64).unwrap_or(45.0)
}

/// Sets cursor style (`0 = block`, `1 = beam`, `2 = underline`).
#[napi]
pub fn set_cursor_style(style: i32) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    state.cursor_style = style.clamp(0, 2) as u8;
    state.cursor_visible = true;
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Resets terminal screen and sends a fresh prompt newline.
#[napi]
pub fn reset_terminal() -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    {
        let tab = state
            .tabs
            .get_mut(idx)
            .ok_or_else(|| bridge_error("active session disappeared"))?;
        tab.vt.write_bytes(b"\x1b[2J\x1b[H");
        if let Some(driver) = tab.driver.as_mut() {
            driver
                .write_input(b"\x0c")
                .map_err(|err| bridge_error(format!("reset input failed: {err}")))?;
        }
    }
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Spawns a new isolated session and switches to it. Returns the new session ID.
#[napi]
pub fn create_tab() -> Result<u32> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    // The reset flow closes every session, so a new tab may be the first one.
    let (cols, rows) = match state.tabs.get(idx) {
        Some(tab) => (tab.vt.cols(), tab.vt.rows()),
        None => {
            let cols = ((state.width as f32 - SIDE_PAD_PX * 2.0) / state.cell_w_px.max(1.0))
                .floor()
                .clamp(20.0, 240.0) as u16;
            let rows = ((state.height as f32 - TOP_PAD_PX - 16.0) / state.cell_h_px.max(1.0))
                .floor()
                .clamp(8.0, 120.0) as u16;
            (cols, rows)
        }
    };
    let id = state.next_tab_id;
    let mut vt = VtTerminal::new(cols, rows)
        .map_err(|err| bridge_error(format!("vt init failed: {err}")))?;
    install_clipboard_sink(&mut vt);
    vt.write_bytes(format!("\x1b[38;2;125;207;255mStarShell Tab #{id}\x1b[0m\r\n").as_bytes());
    let (driver, spawn_error) = spawn_shell(cols, rows);
    let driver = driver.ok_or_else(|| {
        bridge_error(spawn_error.unwrap_or_else(|| "Linux runtime is not ready yet".to_string()))
    })?;
    shell_log!(LOG_INFO, "session spawned id={id} cols={cols} rows={rows}");
    state.next_tab_id += 1;
    state.tabs.push(TabSession {
        id,
        vt,
        driver: Some(driver),
        dead: false,
        prev_cr: false,
    });
    state.active_tab = state.tabs.len() - 1;
    let _ = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(id)
}

/// Switches active terminal session by ID.
#[napi]
pub fn switch_tab(tab_id: u32) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let Some(idx) = state.tabs.iter().position(|tab| tab.id == tab_id) else {
        return Err(bridge_error(format!("session {tab_id} not found")));
    };
    state.active_tab = idx;
    state.recompute_grid();
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Closes a terminal session by ID (keeps at least 1 session alive). Returns the new active ID.
#[napi]
pub fn close_tab(tab_id: u32) -> Result<u32> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    if state.tabs.len() <= 1 {
        return Ok(0);
    }
    let Some(idx) = state.tabs.iter().position(|tab| tab.id == tab_id) else {
        return Err(bridge_error(format!("session {tab_id} not found")));
    };
    let active_id = state
        .tabs
        .get(state.active_tab)
        .map(|tab| tab.id)
        .unwrap_or(0);
    let mut removed = state.tabs.remove(idx);
    shell_log!(
        LOG_INFO,
        "closing session {} remaining={}",
        removed.id,
        state.tabs.len()
    );
    // Closing a session kills and reaps the guest process, which can block: keep it
    // out of the state lock and off the UI thread.
    let removed_driver = removed.driver.take();
    state.active_tab = state
        .tabs
        .iter()
        .position(|tab| tab.id == active_id)
        .unwrap_or(0);
    state.recompute_grid();
    let _ = finish_mutation(state, true);
    let next_active = state
        .tabs
        .get(state.active_tab)
        .map(|tab| tab.id)
        .unwrap_or(0);
    drop(guard);
    wake_render_thread();
    // The render thread may still be polling the closed session's fd: hand the
    // driver over instead of closing it on this thread.
    retire_sessions(removed_driver.into_iter().collect());
    Ok(next_active)
}

/// Kills every live session and leaves the bridge with no tabs.
///
/// Used by the "reset Linux environment" flow: all guests must be gone before the
/// sysroot directory is renamed, and a fresh bash session is requested afterwards.
#[napi]
pub fn close_all_sessions() -> u32 {
    let mut removed = Vec::new();
    {
        let Ok(mut guard) = STATE.lock() else {
            return 0;
        };
        let Some(state) = guard.as_mut() else {
            return 0;
        };
        for tab in state.tabs.drain(..) {
            if let Some(driver) = tab.driver {
                removed.push(driver);
            }
        }
        state.active_tab = 0;
        state.known_kitty_images.clear();
        state.force_render = true;
        let _ = finish_mutation(state, true);
    }
    wake_render_thread();
    let count = removed.len() as u32;
    shell_log!(LOG_INFO, "closed all sessions count={count}");
    // The render thread may still be polling the closed sessions' fds: hand the
    // drivers over instead of closing them on this thread.
    retire_sessions(removed);
    count
}

/// Updates font scale from pinch-to-zoom and reflows the terminal grid.
#[napi]
pub fn set_font_scale(scale: f64) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let previous_px = (BASE_FONT_PX * state.font_scale).round() as i32;
    state.font_scale = (scale as f32).clamp(0.6, 2.0);
    let next_px = (BASE_FONT_PX * state.font_scale).round() as i32;
    // Re-rasterize glyphs only when the pixel size really changed; otherwise keep
    // the atlas (cached sizes are evicted on atlas pressure instead of per event).
    if next_px != previous_px {
        state.reset_atlas_requested = true;
    }
    // The grid follows the font immediately: the render thread measures and
    // reflows the VT on its next frame.  Only the guest PTY winsize notification
    // is debounced, so a pinch does not flood the shell with SIGWINCH.
    state.metrics_dirty = true;
    state.pty_resize_dirty = true;
    state.pty_resize_deadline = Some(Instant::now() + Duration::from_millis(60));
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Prepares the staged runtime directory for a specific ABI.
#[napi]
pub fn prepare_runtime_abi(dest: String, abi: String) -> bool {
    rootfs::prepare_runtime_abi(&dest, &abi)
}

unsafe extern "C" {
    /// procmgr: regression self-check launcher (blocking).
    fn starshell_selftest_run(files_dir: *const c_char, sysroot: *const c_char) -> c_int;
    /// probes: Stage-1 Pura X diagnostic probes (read-only/isolated).
    #[cfg(starshell_probes)]
    fn starshell_stage1_probes_run(files_dir: *const c_char, bundle_code_dir: *const c_char) -> c_int;
}

/// Runs Stage-1 diagnostic probes (Arch A/B + Seccomp 0..465) once in background.
#[napi]
pub fn run_stage1_probes(files_dir: String, bundle_code_dir: String) -> bool {
    #[cfg(not(starshell_probes))]
    {
        let _ = (files_dir, bundle_code_dir);
        return false;
    }
    #[cfg(starshell_probes)]
    {
        static STARTED: AtomicBool = AtomicBool::new(false);
        if STARTED.swap(true, Ordering::SeqCst) {
            return false;
        }
        std::thread::spawn(move || {
            let Ok(c_files) = CString::new(files_dir) else {
                return;
            };
            let Ok(c_bundle) = CString::new(bundle_code_dir) else {
                return;
            };
            shell_log!(LOG_INFO, "stage1 probes starting");
            let rc = unsafe { starshell_stage1_probes_run(c_files.as_ptr(), c_bundle.as_ptr()) };
            shell_log!(LOG_INFO, "stage1 probes finished rc={rc}");
        });
        true
    }
}

/// Runs the staged guest self-check script (sysroot/usr/local/bin/starcheck.sh)
/// in a detached child and streams its output into hilog.  Returns false when a
/// run already started.
#[napi]
pub fn run_static_selftest(files_dir: String, sysroot: String) -> bool {
    static STARTED: AtomicBool = AtomicBool::new(false);
    if STARTED.swap(true, Ordering::SeqCst) {
        return false;
    }
    std::thread::spawn(move || {
        let Ok(c_files) = CString::new(files_dir) else {
            return;
        };
        let Ok(c_sysroot) = CString::new(sysroot) else {
            return;
        };
        shell_log!(LOG_INFO, "static selftest starting");
        let rc = unsafe { starshell_selftest_run(c_files.as_ptr(), c_sysroot.as_ptr()) };
        shell_log!(LOG_INFO, "static selftest finished rc={rc}");
    });
    true
}

/// Result of the background rootfs extraction.
#[napi(object)]
pub struct RootfsStage {
    /// 0 = idle, 1 = running, 2 = done, 3 = failed.
    pub state: u32,
    pub detail: String,
}

/// Stages a rootfs tarball in the background by extracting it over the sysroot.
#[napi]
pub fn start_rootfs_stage(archive: String, dest: String) -> bool {
    rootfs::start_rootfs_stage(archive, dest)
}

/// Returns the current background staging state.
#[napi]
pub fn rootfs_stage_status() -> RootfsStage {
    let (state, detail) = rootfs::rootfs_stage_status();
    RootfsStage { state, detail }
}

/// Cursor geometry in surface pixels relative to the XComponent origin.
#[napi(object)]
pub struct CursorRect {
    pub left: f64,
    pub top: f64,
    pub width: f64,
    pub height: f64,
}

/// Tracks window focus so the cursor stops blinking while the app is in the background.
#[napi]
pub fn set_window_active(active: bool) -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    state.window_active = active;
    if !active {
        state.cursor_visible = true;
        state.last_blink = Instant::now();
    }
    state.force_render = true;
    shell_log!(LOG_INFO, "window active={active}");
    drop(guard);
    wake_render_thread();
    true
}

/// Whether the active terminal enabled DECCKM (application cursor keys).
#[napi]
pub fn get_cursor_keys_mode() -> bool {
    let Ok(guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_ref() else {
        return false;
    };
    state
        .tabs
        .get(state.active_tab)
        .is_some_and(|tab| tab.vt.cursor_keys_application())
}

/// Returns the active terminal cursor rectangle (surface px) for IME cursor anchoring.
#[napi]
pub fn get_cursor_rect() -> CursorRect {
    let Ok(guard) = STATE.lock() else {
        return CursorRect {
            left: 0.0,
            top: 0.0,
            width: 0.0,
            height: 0.0,
        };
    };
    let Some(state) = guard.as_ref() else {
        return CursorRect {
            left: 0.0,
            top: 0.0,
            width: 0.0,
            height: 0.0,
        };
    };
    let Some(tab) = state.tabs.get(state.active_tab) else {
        return CursorRect {
            left: 0.0,
            top: 0.0,
            width: 0.0,
            height: 0.0,
        };
    };
    let cols = tab.vt.cols() as usize;
    // Cached from the last render-state sync: avoids a full-grid scan per keystroke.
    let cursor = tab
        .vt
        .cursor_cell()
        .or_else(|| {
            tab.vt
                .cells()
                .iter()
                .position(|cell| (cell.flags & cell_flags::CURSOR) != 0)
                .map(|index| ((index % cols.max(1)) as u16, (index / cols.max(1)) as u16))
        })
        .unwrap_or((0, 0));
    CursorRect {
        left: f64::from(SIDE_PAD_PX) + cursor.0 as f64 * f64::from(state.cell_w_px),
        top: f64::from(TOP_PAD_PX) + cursor.1 as f64 * f64::from(state.cell_h_px),
        width: f64::from(state.cell_w_px),
        height: f64::from(state.cell_h_px),
    }
}

fn viewport_cell_at(state: &AppState, px: f64, py: f64) -> Option<(u16, u16)> {
    let tab = state.tabs.get(state.active_tab)?;
    let cols = tab.vt.cols();
    let rows = tab.vt.rows();
    let cell_w = state.cell_w_px.max(1.0);
    let cell_h = state.cell_h_px.max(1.0);
    let col = ((px as f32 - SIDE_PAD_PX) / cell_w).floor();
    let row = ((py as f32 - TOP_PAD_PX) / cell_h).floor();
    if !col.is_finite() || !row.is_finite() || col < 0.0 || row < 0.0 {
        return None;
    }
    Some((
        (col as u32).min(u32::from(cols.saturating_sub(1))) as u16,
        (row as u32).min(u32::from(rows.saturating_sub(1))) as u16,
    ))
}

#[napi]
pub fn selection_begin(px: f64, py: f64, kind: u8) -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let Some((col, row)) = viewport_cell_at(state, px, py) else {
        return false;
    };
    let Some(tab) = state.tabs.get_mut(state.active_tab) else {
        return false;
    };
    let ok = tab.vt.select_at(col, row, kind);
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

#[napi]
pub fn selection_extend(px: f64, py: f64) -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let Some((col, row)) = viewport_cell_at(state, px, py) else {
        return false;
    };
    let Some(tab) = state.tabs.get_mut(state.active_tab) else {
        return false;
    };
    let ok = tab.vt.extend_selection_to(col, row);
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

#[napi]
pub fn selection_all() -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let Some(tab) = state.tabs.get_mut(state.active_tab) else {
        return false;
    };
    let ok = tab.vt.select_all();
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

#[napi]
pub fn selection_clear() -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let Some(tab) = state.tabs.get_mut(state.active_tab) else {
        return false;
    };
    let ok = tab.vt.clear_selection();
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

#[napi]
pub fn selection_text() -> String {
    let Ok(guard) = STATE.lock() else {
        return String::new();
    };
    let Some(state) = guard.as_ref() else {
        return String::new();
    };
    state
        .tabs
        .get(state.active_tab)
        .map(|tab| tab.vt.selection_text())
        .unwrap_or_default()
}

/// Snapshot of one terminal session for the ArkTS session strip.
#[napi(object)]
pub struct TabInfo {
    pub id: u32,
    pub active: bool,
    pub alive: bool,
}

#[napi]
pub fn set_event_sink(callback: Function<'_, (u32, String), ()>) -> Result<bool> {
    let sink = callback
        .build_threadsafe_function::<(u32, String)>()
        .build_callback::<FnArgs<(u32, String)>, _>(|ctx| {
            Ok(FnArgs {
                data: (ctx.value.0, ctx.value.1),
            })
        })
        .map_err(|err| bridge_error(format!("event sink registration failed: {err}")))?;
    match EVENT_SINK.lock() {
        Ok(mut slot) => {
            *slot = Some(sink);
            shell_log!(LOG_INFO, "event sink registered");
            Ok(true)
        }
        Err(_) => Err(bridge_error("event sink lock poisoned")),
    }
}

#[napi]
pub fn list_tabs() -> Vec<TabInfo> {
    let Ok(guard) = STATE.lock() else {
        return Vec::new();
    };
    let Some(state) = guard.as_ref() else {
        return Vec::new();
    };
    state
        .tabs
        .iter()
        .enumerate()
        .map(|(index, tab)| TabInfo {
            id: tab.id,
            active: index == state.active_tab,
            alive: !tab.dead,
        })
        .collect()
}

/// Runtime health snapshot used by ArkTS to surface initialization failures.
#[napi(object)]
pub struct BridgeStatus {
    pub renderer_ready: bool,
    pub tab_count: u32,
    pub active_tab: u32,
    pub last_error: String,
}

#[napi]
pub fn bridge_status() -> BridgeStatus {
    let Ok(guard) = STATE.lock() else {
        return BridgeStatus {
            renderer_ready: false,
            tab_count: 0,
            active_tab: 0,
            last_error: "terminal state lock poisoned".to_string(),
        };
    };
    let Some(state) = guard.as_ref() else {
        return BridgeStatus {
            renderer_ready: false,
            tab_count: 0,
            active_tab: 0,
            last_error: String::new(),
        };
    };
    BridgeStatus {
        renderer_ready: state.renderer.is_some(),
        tab_count: state.tabs.len() as u32,
        active_tab: state
            .tabs
            .get(state.active_tab)
            .map(|tab| tab.id)
            .unwrap_or(0),
        last_error: state.last_error.clone().unwrap_or_default(),
    }
}

fn initial_state(width: u32, height: u32, renderer: Option<VkRenderer>) -> Result<AppState> {
    // The UI only needs the initial metrics; the render thread owns the real
    // TextEngine afterwards. Drop this temporary engine before any session exists.
    let metrics = {
        let mut text = TextEngine::new(None, ATLAS_SIZE);
        text.measure_cell_metrics(BASE_FONT_PX)
    };
    let cols = (((width as f32 - SIDE_PAD_PX * 2.0) / metrics.cell_w)
        .floor()
        .clamp(20.0, 240.0)) as u16;
    let rows = (((height as f32 - TOP_PAD_PX - 16.0) / metrics.cell_h)
        .floor()
        .clamp(8.0, 120.0)) as u16;

    let caps = unsafe { starshell_probe_caps() };
    let route = runtime_route_label(&caps);
    let guest_arch = if cfg!(target_arch = "x86_64") {
        "amd64"
    } else {
        "arm64"
    };
    let has_rootfs = rootfs::rootfs_shell().is_some();
    let shell_label = if has_rootfs {
        if qemu_global_mode() {
            "ubuntu bash (qemu tci)"
        } else {
            "ubuntu bash"
        }
    } else {
        "initializing"
    };
    let runtime_label = if has_rootfs {
        rootfs::runtime_description(guest_arch)
    } else {
        "none".to_string()
    };
    shell_log!(LOG_INFO, "guest runtime: {runtime_label}");
    if qemu_global_mode() {
        shell_log!(
            LOG_WARN,
            "prctl-rwx unavailable: running the whole guest under the qemu TCI fallback"
        );
    }
    shell_log!(
        LOG_INFO,
        "caps: fork={} exec={} (errno={}) jit={} (errno={}) route={} shell={}",
        caps.can_fork,
        caps.can_exec,
        caps.exec_errno,
        caps.can_jit_rwx,
        caps.jit_errno,
        route,
        shell_label
    );

    let mut tabs = Vec::new();
    let mut last_error = None;
    if has_rootfs {
        let mut vt = VtTerminal::new(cols, rows)
            .map_err(|err| bridge_error(format!("vt init failed: {err}")))?;
        install_clipboard_sink(&mut vt);
        let banner = format!(
            "\x1b[1;38;2;125;207;255mStarShell\x1b[0m \x1b[38;2;158;206;106m{shell_label}\x1b[0m | caps: fork={} exec={} jit={} (err={}) -> {}\r\n",
            caps.can_fork, caps.can_exec, caps.can_jit_rwx, caps.jit_errno, route
        );
        vt.write_bytes(banner.as_bytes());
        let (driver, spawn_error) = spawn_shell(cols, rows);
        if driver.is_some() {
            shell_log!(
                LOG_INFO,
                "initial session spawned cols={cols} rows={rows} shell={shell_label}"
            );
        } else {
            last_error = spawn_error;
        }
        tabs.push(TabSession {
            id: 1,
            vt,
            driver,
            dead: false,
            prev_cr: false,
        });
    }

    Ok(AppState {
        tabs,
        retired_drivers: Vec::new(),
        active_tab: 0,
        next_tab_id: if has_rootfs { 2 } else { 1 },
        renderer,
        metrics_dirty: false,
        reset_atlas_requested: false,
        width,
        height,
        font_scale: 1.0,
        cell_w_px: metrics.cell_w,
        cell_h_px: metrics.cell_h,
        baseline_y_px: metrics.baseline_y,
        cursor_visible: true,
        cursor_blink: true,
        window_active: true,
        cursor_style: 0,
        last_blink: Instant::now(),
        pending_resize_until: None,
        pty_resize_deadline: None,
        pty_resize_dirty: false,
        force_render: true,
        surface_gen: 0,
        surface_valid: true,
        known_kitty_images: HashMap::new(),
        last_error,
        pump_buf: vec![0u8; 65536],
        pump_norm: Vec::with_capacity(65536 + 256),
    })
}

fn on_surface_created(xcomponent: XComponentRaw, win: WindowRaw) -> Result<()> {
    let xc = NativeXComponent::new(xcomponent);
    let (width, height) = xc
        .size(win)
        .map(|size| (size.width as u32, size.height as u32))
        .unwrap_or((1080, 2400));
    shell_log!(LOG_INFO, "surface created {width}x{height}");

    let (renderer, renderer_error) =
        match unsafe { VkRenderer::new(win.0, width, height, ATLAS_SIZE) } {
            Ok(renderer) => {
                shell_log!(
                    LOG_INFO,
                    "vulkan renderer ready: {}",
                    renderer.device_description()
                );
                (Some(renderer), None)
            }
            Err(err) => {
                let message = format!("vulkan renderer init failed: {err}");
                shell_log!(LOG_ERROR, "{message}");
                notify_event(EVENT_RENDER_ERROR, &message);
                (None, Some(message))
            }
        };

    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let mut old_renderer = None;
    match guard.as_mut() {
        Some(state) => {
            state.surface_gen = state.surface_gen.wrapping_add(1);
            state.surface_valid = true;
            state.known_kitty_images.clear();
            old_renderer = std::mem::replace(&mut state.renderer, renderer);
            state.width = width;
            state.height = height;
            state.cursor_visible = true;
            state.reset_atlas_requested = true;
            state.recompute_grid();
            state.force_render = true;
            if let Some(message) = renderer_error {
                state.last_error = Some(message);
            }
            let _ = finish_mutation(state, true);
            let active_id = state
                .tabs
                .get(state.active_tab)
                .map(|tab| tab.id)
                .unwrap_or(0);
            shell_log!(
                LOG_INFO,
                "surface rebound: sessions={} active_id={active_id}",
                state.tabs.len()
            );
        }
        None => {
            let mut state = initial_state(width, height, renderer)?;
            let _ = finish_mutation(&mut state, true);
            *guard = Some(state);
            notify_event(EVENT_SESSION_CHANGED, "initial session ready");
        }
    }
    drop(guard);
    drop(old_renderer);
    ensure_render_thread();
    wake_render_thread();
    Ok(())
}

fn on_surface_changed(xcomponent: XComponentRaw, win: WindowRaw) -> Result<()> {
    let xc = NativeXComponent::new(xcomponent);
    let Ok(size) = xc.size(win) else {
        return Ok(());
    };
    let (width, height) = (size.width as u32, size.height as u32);
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    if let Some(state) = guard.as_mut() {
        if state.width == width && state.height == height {
            return Ok(());
        }
        state.width = width;
        state.height = height;
        state.pending_resize_until = Some(Instant::now() + std::time::Duration::from_millis(60));
        shell_log!(LOG_INFO, "surface resized {width}x{height}");
    }
    drop(guard);
    wake_render_thread();
    Ok(())
}

fn on_surface_destroyed(_xcomponent: XComponentRaw, _win: WindowRaw) -> Result<()> {
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        state.surface_gen = state.surface_gen.wrapping_add(1);
        state.surface_valid = false;
        state.known_kitty_images.clear();
        state.force_render = false;
        shell_log!(
            LOG_INFO,
            "surface destroyed, keeping {} sessions",
            state.tabs.len()
        );
    }
    // Never destroy a renderer while a submitted frame may still reference it:
    // wait for the render thread to leave its in-flight section (it observes
    // `surface_valid == false` and skips the submit/present), then take the
    // renderer out. Waiting is mandatory: returning early would leave the
    // VkSurfaceKHR bound to the destroyed OHNativeWindow dangling.
    wake_render_thread();
    wait_render_flight_idle();
    let mut destroyed = None;
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        destroyed = state.renderer.take();
    }
    drop(destroyed);
    wake_render_thread();
    Ok(())
}

static XCOMPONENT_READY: AtomicBool = AtomicBool::new(false);

#[napi(module_exports)]
pub fn init_xcomponent(exports: Object<'_>, env: Env) -> Result<()> {
    match XComponent::init(env, exports) {
        Ok(xcomponent) => {
            xcomponent.on_surface_created(on_surface_created);
            xcomponent.on_surface_changed(on_surface_changed);
            xcomponent.on_surface_destroyed(on_surface_destroyed);
            if let Err(err) = xcomponent.register_callback() {
                shell_log!(LOG_ERROR, "xcomponent callback registration failed: {err}");
            } else {
                XCOMPONENT_READY.store(true, Ordering::Release);
                shell_log!(LOG_INFO, "xcomponent callbacks registered");
            }
        }
        Err(err) => {
            if XCOMPONENT_READY.load(Ordering::Acquire) {
                shell_log!(LOG_ERROR, "xcomponent init failed: {err}");
            } else {
                shell_log!(
                    LOG_WARN,
                    "xcomponent object unavailable on N-API import path: {err}"
                );
            }
        }
    }
    Ok(())
}
