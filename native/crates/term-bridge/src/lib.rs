//! `ohos-rs` N-API bridge & XComponent surface lifecycle host for StarShell.

use std::path::PathBuf;
use std::sync::atomic::{AtomicI32, AtomicU32, Ordering};
use std::sync::{Mutex, Once};
use std::time::{Duration, Instant};

use core::ffi::{c_char, c_int};
use std::ffi::CString;
use napi_derive_ohos::napi;
use napi_ohos::bindgen_prelude::{FnArgs, Function, Object};
use napi_ohos::threadsafe_function::{ThreadsafeFunction, ThreadsafeFunctionCallMode};
use napi_ohos::{Env, Result};
use ohos_xcomponent_binding::{NativeXComponent, WindowRaw, XComponent, XComponentRaw};
use term_render_vk::{CellInstance, KittyDrawQuad, VkError, VkRenderer};
use term_text::TextEngine;
use term_transport::{SessionDriver, SoftPtyDriver};
use term_vt::{VtTerminal, cell_flags};

const ATLAS_SIZE: u32 = 2048;
const BASE_FONT_PX: f32 = 34.0;
const SIDE_PAD_PX: f32 = 16.0;
const TOP_PAD_PX: f32 = 16.0;

const LOG_DOMAIN: u32 = 0x0000;
const LOG_INFO: c_int = 4;
const LOG_WARN: c_int = 5;
const LOG_ERROR: c_int = 6;

#[link(name = "hilog_ndk.z")]
unsafe extern "C" {
    fn OH_LOG_Print(
        log_type: c_int,
        level: c_int,
        domain: u32,
        tag: *const c_char,
        fmt: *const c_char,
        ...,
    ) -> c_int;
}

/// Bridges Rust diagnostics into hilog so initialization and I/O failures are observable.
fn log_message(level: c_int, message: &str) {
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

macro_rules! shell_log {
    ($level:expr, $($arg:tt)*) => {
        log_message($level, &format!($($arg)*))
    };
}

fn bridge_error(message: impl Into<String>) -> napi_ohos::Error {
    let message = message.into();
    log_message(LOG_ERROR, &message);
    napi_ohos::Error::from_reason(message)
}

/// Default app-private rootfs location (same path the procmgr children use).
const DEFAULT_SYSROOT: &str = "/data/storage/el2/base/haps/entry/files/sysroot";

/// Event kinds pushed to ArkTS through `set_event_sink`.
const EVENT_SESSION_CHANGED: u32 = 1;
const EVENT_RENDER_ERROR: u32 = 2;

static STATE: Mutex<Option<AppState>> = Mutex::new(None);
static WAKE_FD: AtomicI32 = AtomicI32::new(-1);
static RENDER_THREAD_ONCE: Once = Once::new();

/// ArkTS event sink. State changes (session exit, renderer failure) are pushed
/// through a threadsafe function so the UI never has to poll.
type SessionEventSink =
    ThreadsafeFunction<(u32, String), (), FnArgs<(u32, String)>, napi_ohos::Status, false, false, 0>;
static EVENT_SINK: Mutex<Option<SessionEventSink>> = Mutex::new(None);

fn notify_event(kind: u32, detail: &str) {
    match EVENT_SINK.lock() {
        Ok(sink) => match sink.as_ref() {
            Some(tsfn) => {
                let status =
                    tsfn.call((kind, detail.to_string()), ThreadsafeFunctionCallMode::NonBlocking);
                if !matches!(status, napi_ohos::Status::Ok) {
                    shell_log!(LOG_WARN, "event sink call failed (kind={kind}): {status:?}");
                }
            }
            None => shell_log!(LOG_INFO, "event sink not registered yet: {detail}"),
        },
        Err(_) => shell_log!(LOG_WARN, "event sink lock poisoned"),
    }
}

/// Rootfs location (env override kept for tests/dev).
fn sysroot_path() -> PathBuf {
    std::env::var_os("STARSHELL_SYSROOT")
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(DEFAULT_SYSROOT))
}

/// Returns the staged Ubuntu bash once the rootfs runtime is ready on this device.
fn rootfs_shell() -> Option<PathBuf> {
    let sysroot = sysroot_path();
    let bash = sysroot.join("usr/bin/bash");
    let shim = sysroot.join("lib/libfs_shim_glibc.so");
    (bash.is_file() && shim.is_file()).then_some(bash)
}

/// Spawns the default session: the real rootfs bash when the runtime is staged,
/// otherwise the bundled mksh recovery shell. The applet path is recovery-only, so
/// daily use is byte-identical with the M2 acceptance environment.
fn spawn_shell(cols: u16, rows: u16) -> (Option<SoftPtyDriver>, Option<String>) {
    let caps = unsafe { starshell_probe_caps() };
    if caps.can_jit_rwx
        && let Some(bash) = rootfs_shell()
        && let Some(path) = bash.to_str()
    {
        match SoftPtyDriver::spawn_elf(path, &["bash", "-i"], cols, rows) {
            Ok(driver) => {
                shell_log!(LOG_INFO, "session: rootfs bash ({path})");
                return (Some(driver), None);
            }
            Err(err) => shell_log!(LOG_WARN, "rootfs bash spawn failed: {err}"),
        }
    }
    shell_log!(LOG_WARN, "session: recovery mksh (rootfs bash unavailable)");
    match SoftPtyDriver::spawn("libmksh.so", "starshell_mksh_main", &["mksh", "-i"], cols, rows) {
        Ok(driver) => (Some(driver), None),
        Err(err) => {
            let message = format!("initial shell spawn failed: {err}");
            shell_log!(LOG_ERROR, "{message}");
            (None, Some(message))
        }
    }
}

fn wake_render_thread() {
    let fd = WAKE_FD.load(Ordering::Acquire);
    if fd >= 0 {
        let val = 1u64;
        unsafe {
            libc::write(fd, (&val as *const u64).cast(), 8);
        }
    }
}

fn ensure_render_thread() {
    RENDER_THREAD_ONCE.call_once(|| {
        let efd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if efd < 0 {
            log_message(LOG_ERROR, "eventfd creation failed; render thread unavailable");
            return;
        }
        WAKE_FD.store(efd, Ordering::Release);
        let _ = std::thread::Builder::new()
            .name("starshell-render".to_string())
            .spawn(render_thread_main);
    });
}

/// Atlas region pixels (tightly packed rows) plus the (x, y, w, h) rect.
type AtlasPayload = (Vec<u8>, (u32, u32, u32, u32));

/// GPU payload for one frame, built under the state lock and submitted without it.
struct FrameBuild {
    bg: Vec<CellInstance>,
    glyph: Vec<CellInstance>,
    atlas: Option<AtlasPayload>,
    images: Vec<OwnedQuad>,
    empty: bool,
}

impl FrameBuild {
    fn empty() -> Self {
        Self {
            bg: Vec::new(),
            glyph: Vec::new(),
            atlas: None,
            images: Vec::new(),
            empty: true,
        }
    }
}

/// Kitty image quad payload owned by the frame build (pixels may be absent when
/// the GPU already holds the image).
struct OwnedQuad {
    image_id: u32,
    generation: u64,
    rect: [f32; 4],
    source: (u32, u32, u32, u32),
    pixels: Option<(u32, u32, Vec<u8>)>,
}

/// Submits the frame outside the global state lock so acquire/present (which may
/// block on the compositor) never stalls terminal input or UI calls.
fn submit_frame(
    renderer: &mut VkRenderer,
    frame: &FrameBuild,
) -> std::result::Result<bool, VkError> {
    renderer.mark_dirty();
    if frame.empty {
        return renderer.render_if_dirty(&[], &[], None);
    }
    let atlas = frame
        .atlas
        .as_ref()
        .map(|(pixels, rect)| (pixels.as_slice(), *rect));
    let mut quads = Vec::with_capacity(frame.images.len());
    for owned in &frame.images {
        let (tex_w, tex_h, pixels) = if let Some((w, h, data)) = &owned.pixels {
            (*w, *h, Some((*w, *h, data.as_slice())))
        } else if let Some((w, h)) = renderer.has_kitty_image(owned.image_id, owned.generation) {
            (w, h, None)
        } else {
            continue;
        };
        if tex_w == 0 || tex_h == 0 {
            continue;
        }
        let (sx, sy, sw, sh) = owned.source;
        let sw = if sw == 0 { tex_w.saturating_sub(sx) } else { sw };
        let sh = if sh == 0 { tex_h.saturating_sub(sy) } else { sh };
        quads.push(KittyDrawQuad {
            image_id: owned.image_id,
            generation: owned.generation,
            rect: owned.rect,
            uv: [
                sx as f32 / tex_w as f32,
                sy as f32 / tex_h as f32,
                (sx + sw) as f32 / tex_w as f32,
                (sy + sh) as f32 / tex_h as f32,
            ],
            pixels,
        });
    }
    if quads.is_empty() {
        renderer.render_if_dirty(&frame.bg, &frame.glyph, atlas)
    } else {
        renderer.render_if_dirty_with_images(&frame.bg, &frame.glyph, atlas, &quads)
    }
}

/// Sole owner of Vulkan submission/presentation: UI threads only mutate state and wake this loop.
fn render_thread_main() {
    loop {
        let (mut fds, timeout_ms) = {
            let Ok(guard) = STATE.lock() else {
                log_message(LOG_ERROR, "terminal state lock poisoned; render thread stopped");
                break;
            };
            let Some(state) = guard.as_ref() else {
                drop(guard);
                std::thread::sleep(Duration::from_millis(50));
                continue;
            };
            let mut fds = Vec::with_capacity(state.tabs.len() + 1);
            fds.push(libc::pollfd {
                fd: WAKE_FD.load(Ordering::Acquire),
                events: libc::POLLIN,
                revents: 0,
            });
            for tab in &state.tabs {
                if tab.dead {
                    continue;
                }
                if let Some(fd) = tab.driver.as_ref().and_then(|driver| driver.raw_fd()) {
                    fds.push(libc::pollfd {
                        fd,
                        events: libc::POLLIN,
                        revents: 0,
                    });
                }
            }
            let timeout = if state.cursor_blink && state.window_active {
                let elapsed = state.last_blink.elapsed().as_millis() as i32;
                (530 - elapsed).max(1)
            } else {
                -1
            };
            (fds, timeout)
        };

        let rc = unsafe { libc::poll(fds.as_mut_ptr(), fds.len() as libc::nfds_t, timeout_ms) };
        if rc < 0 {
            let err = std::io::Error::last_os_error();
            if err.kind() == std::io::ErrorKind::Interrupted {
                continue;
            }
            shell_log!(LOG_ERROR, "render poll failed: {err}");
            std::thread::sleep(Duration::from_millis(20));
            continue;
        }
        if rc > 0 && (fds[0].revents & libc::POLLIN) != 0 {
            let mut buf = 0u64;
            unsafe { libc::read(fds[0].fd, (&mut buf as *mut u64).cast(), 8) };
        }

        let (frame, renderer) = {
            let Ok(mut guard) = STATE.lock() else {
                log_message(LOG_ERROR, "terminal state lock poisoned; render thread stopped");
                break;
            };
            let Some(state) = guard.as_mut() else {
                drop(guard);
                continue;
            };
            state.pump_all_tabs();
            let mut force = std::mem::take(&mut state.force_render);
            if state.cursor_blink
                && state.window_active
                && state.last_blink.elapsed().as_millis() >= 530
            {
                state.cursor_visible = !state.cursor_visible;
                state.last_blink = Instant::now();
                force = true;
            }
            let renderer = state.renderer.take();
            let frame = if renderer.is_some() {
                state.build_frame(force)
            } else {
                None
            };
            (frame, renderer)
        };

        if let (Some(mut renderer), Some(frame)) = (renderer, frame) {
            let result = submit_frame(&mut renderer, &frame);
            let Ok(mut guard) = STATE.lock() else {
                log_message(LOG_ERROR, "terminal state lock poisoned; render thread stopped");
                break;
            };
            if let Some(state) = guard.as_mut() {
                state.renderer = Some(renderer);
                match result {
                    Ok(rendered) => state.apply_frame_result(rendered),
                    Err(err) => {
                        let message = format!("renderer submit failed: {err}");
                        shell_log!(LOG_ERROR, "{message}");
                        notify_event(EVENT_RENDER_ERROR, &message);
                        state.last_error = Some(message);
                    }
                }
                state.reap_dead_tabs();
            }
        } else {
            let Ok(mut guard) = STATE.lock() else {
                break;
            };
            if let Some(state) = guard.as_mut() {
                state.reap_dead_tabs();
            }
        }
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
}

struct TabSession {
    id: u32,
    vt: VtTerminal,
    driver: Option<SoftPtyDriver>,
    dead: bool,
}

struct AppState {
    tabs: Vec<TabSession>,
    active_tab: usize,
    next_tab_id: u32,
    text: TextEngine,
    renderer: Option<VkRenderer>,
    width: u32,
    height: u32,
    font_scale: f32,
    cell_w_px: f32,
    cell_h_px: f32,
    baseline_y_px: f32,
    cursor_visible: bool,
    cursor_blink: bool,
    /// Whether the app window is focused; when false the cursor stops blinking
    /// and the render thread blocks without a timer.
    window_active: bool,
    cursor_style: u8,
    last_blink: Instant,
    force_render: bool,
    last_error: Option<String>,
}

impl AppState {
    fn recompute_grid(&mut self) {
        let font_px = (BASE_FONT_PX * self.font_scale).clamp(18.0, 68.0);
        let metrics = self.text.measure_cell_metrics(font_px);
        self.cell_w_px = metrics.cell_w;
        self.cell_h_px = metrics.cell_h;
        self.baseline_y_px = metrics.baseline_y;

        let usable_w = (self.width as f32 - SIDE_PAD_PX * 2.0).max(self.cell_w_px);
        let usable_h = (self.height as f32 - TOP_PAD_PX - 16.0).max(self.cell_h_px);
        let cols = (usable_w / self.cell_w_px).floor().clamp(20.0, 240.0) as u16;
        let rows = (usable_h / self.cell_h_px).floor().clamp(8.0, 120.0) as u16;

        let tab = &mut self.tabs[self.active_tab];
        if cols != tab.vt.cols() || rows != tab.vt.rows() {
            if let Err(err) = tab.vt.resize(
                cols,
                rows,
                self.cell_w_px as u32,
                self.cell_h_px as u32,
            ) {
                shell_log!(LOG_ERROR, "vt resize failed: {err}");
            }
            if let Some(driver) = tab.driver.as_mut()
                && let Err(err) = driver.resize(cols, rows) {
                    shell_log!(LOG_ERROR, "pty resize failed: {err}");
                }
        }
    }

    fn pump_all_tabs(&mut self) {
        for idx in 0..self.tabs.len() {
            if self.tabs[idx].dead {
                continue;
            }
            let tab = &mut self.tabs[idx];
            let mut exited = false;
            if let Some(driver) = tab.driver.as_mut() {
                let vt = &mut tab.vt;
                let mut buf = [0u8; 4096];
                let mut prev_cr = false;
                loop {
                    match driver.read_output(&mut buf) {
                        Ok(0) => break,
                        Ok(n) => {
                            let mut normalized = Vec::with_capacity(n + 32);
                            for &b in &buf[..n] {
                                if b == b'\n' && !prev_cr {
                                    normalized.push(b'\r');
                                }
                                normalized.push(b);
                                prev_cr = b == b'\r';
                            }
                            vt.write_bytes(&normalized);
                        }
                        Err(err) => {
                            shell_log!(LOG_WARN, "session {} read failed: {err}", tab.id);
                            exited = true;
                            break;
                        }
                    }
                }
            }
            if exited {
                self.tabs[idx].dead = true;
                let tab_id = self.tabs[idx].id;
                shell_log!(LOG_WARN, "session {tab_id} exited");
                notify_event(EVENT_SESSION_CHANGED, &format!("session {tab_id} exited"));
            }
        }
    }

    fn reap_dead_tabs(&mut self) {
        for tab in &mut self.tabs {
            if tab.dead && let Some(driver) = tab.driver.as_mut() {
                driver.try_reap();
            }
        }
    }
    /// Builds this frame's GPU payload; the render thread submits it after
    /// dropping the state lock so a stalled compositor cannot block the UI.
    fn build_frame(&mut self, force: bool) -> Option<FrameBuild> {
        let tab = &mut self.tabs[self.active_tab];
        if !force && !tab.vt.has_dirty_rows() {
            return Some(FrameBuild::empty());
        }

        let cols = tab.vt.cols() as usize;
        let rows = tab.vt.rows() as usize;
        let w_f = self.width.max(1) as f32;
        let h_f = self.height.max(1) as f32;
        let font_px = (BASE_FONT_PX * self.font_scale).clamp(18.0, 68.0);

        let mut bg_instances = Vec::with_capacity(cols * rows + 1);
        let mut glyph_instances = Vec::with_capacity(cols * rows);
        for _pass in 0..2 {
            bg_instances.clear();
            glyph_instances.clear();
            self.text.atlas_reset_happened = false;
            for r in 0..rows {
                for c in 0..cols {
                    let cell = tab.vt.cells()[r * cols + c];
                    let cell_x_px = SIDE_PAD_PX + (c as f32) * self.cell_w_px;
                    let cell_y_px = TOP_PAD_PX + (r as f32) * self.cell_h_px;
                    let ndc_x = -1.0 + (cell_x_px / w_f) * 2.0;
                    let ndc_y = -1.0 + (cell_y_px / h_f) * 2.0;
                    let ndc_w = (self.cell_w_px / w_f) * 2.0;
                    let ndc_h = (self.cell_h_px / h_f) * 2.0;

                    let is_inverse = (cell.flags & cell_flags::INVERSE) != 0;
                    let (fg_u32, bg_u32, has_bg) = if is_inverse {
                        (cell.bg.to_u32(), cell.fg.to_u32(), true)
                    } else {
                        (
                            cell.fg.to_u32(),
                            cell.bg.to_u32(),
                            cell.bg.r != 0 || cell.bg.g != 0 || cell.bg.b != 0,
                        )
                    };

                    let selected = (cell.flags & cell_flags::SELECTED) != 0;
                    let (fg_u32, bg_u32, has_bg) = if selected {
                        // Selection highlight replaces the cell background (RGBA pack).
                        (fg_u32, 0xFF784F26u32, true)
                    } else {
                        (fg_u32, bg_u32, has_bg)
                    };

                    if has_bg {
                        bg_instances.push(CellInstance {
                            rect: [ndc_x, ndc_y, ndc_w, ndc_h],
                            uv: [0.0; 4],
                            fg: fg_u32,
                            bg: bg_u32,
                            flags: cell.flags & !cell_flags::CURSOR,
                            _pad: 0,
                        });
                    }

                    if (cell.flags & (cell_flags::UNDERLINE | cell_flags::CURLY_UNDERLINE)) != 0 {
                        let line_h = (2.0_f32 / h_f) * 2.0;
                        bg_instances.push(CellInstance {
                            rect: [ndc_x, ndc_y + ndc_h - line_h, ndc_w, line_h],
                            uv: [0.0; 4],
                            fg: fg_u32,
                            bg: fg_u32,
                            flags: 0,
                            _pad: 0,
                        });
                    }
                    if (cell.flags & cell_flags::STRIKETHROUGH) != 0 {
                        let line_h = (2.0_f32 / h_f) * 2.0;
                        bg_instances.push(CellInstance {
                            rect: [ndc_x, ndc_y + (ndc_h - line_h) * 0.5, ndc_w, line_h],
                            uv: [0.0; 4],
                            fg: fg_u32,
                            bg: fg_u32,
                            flags: 0,
                            _pad: 0,
                        });
                    }

                    if (cell.flags & cell_flags::CURSOR) != 0 && self.cursor_visible {
                        let style = if self.cursor_style != 0 {
                            self.cursor_style
                        } else if (cell.flags & cell_flags::CURSOR_BAR) != 0 {
                            1
                        } else {
                            0
                        };
                        let (cx, cy, cw, ch) = match style {
                            1 => (ndc_x, ndc_y, (3.0_f32 / w_f) * 2.0, ndc_h),
                            2 => (
                                ndc_x,
                                ndc_y + ndc_h - (3.0_f32 / h_f) * 2.0,
                                ndc_w,
                                (3.0_f32 / h_f) * 2.0,
                            ),
                            _ => (ndc_x, ndc_y, ndc_w, ndc_h),
                        };
                        bg_instances.push(CellInstance {
                            rect: [cx, cy, cw, ch],
                            uv: [0.0; 4],
                            fg: 0xFFF0E9E5, // #E5E9F0
                            bg: 0xFFF0E9E5,
                            flags: cell_flags::CURSOR,
                            _pad: 0,
                        });
                    }

                    if (cell.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                        continue;
                    }
                    let is_bold = (cell.flags & cell_flags::BOLD) != 0;
                    let is_italic = (cell.flags & cell_flags::ITALIC) != 0;
                    if let Some(g) =
                        self.text
                            .get_or_rasterize(cell.codepoint, font_px, is_bold, is_italic)
                    {
                        let gx_px = cell_x_px + g.left as f32;
                        let gy_px = cell_y_px + self.baseline_y_px - g.top as f32;
                        let g_ndc_x = -1.0 + (gx_px / w_f) * 2.0;
                        let g_ndc_y = -1.0 + (gy_px / h_f) * 2.0;
                        let g_ndc_w = (g.width as f32 / w_f) * 2.0;
                        let g_ndc_h = (g.height as f32 / h_f) * 2.0;
                        glyph_instances.push(CellInstance {
                            rect: [g_ndc_x, g_ndc_y, g_ndc_w, g_ndc_h],
                            uv: [g.uv.u0, g.uv.v0, g.uv.u1, g.uv.v1],
                            fg: fg_u32,
                            bg: bg_u32,
                            flags: cell.flags,
                            _pad: 0,
                        });
                    }
                }
            }
            if !self.text.atlas_reset_happened {
                break;
            }
        }

        let placements = tab.vt.image_placements();
        let mut images: Vec<OwnedQuad> = Vec::with_capacity(placements.len());
        for p in &placements {
            if images
                .iter()
                .any(|q| q.image_id == p.image_id && q.generation == p.generation)
            {
                continue;
            }
            let pixels = tab
                .vt
                .kitty_image_rgba(p.image_id)
                .map(|px| (px.width, px.height, px.rgba));
            let x_px =
                SIDE_PAD_PX + (p.viewport_col as f32) * self.cell_w_px + p.cell_offset_x as f32;
            let y_px =
                TOP_PAD_PX + (p.viewport_row as f32) * self.cell_h_px + p.cell_offset_y as f32;
            images.push(OwnedQuad {
                image_id: p.image_id,
                generation: p.generation,
                rect: [
                    -1.0 + (x_px / w_f) * 2.0,
                    -1.0 + (y_px / h_f) * 2.0,
                    (p.pixel_width as f32 / w_f) * 2.0,
                    (p.pixel_height as f32 / h_f) * 2.0,
                ],
                source: (p.source_x, p.source_y, p.source_width, p.source_height),
                pixels,
            });
        }

        {
            static LOGGED: std::sync::atomic::AtomicBool =
                std::sync::atomic::AtomicBool::new(false);
            if !LOGGED.swap(true, std::sync::atomic::Ordering::Relaxed) {
                shell_log!(
                    LOG_INFO,
                    "frame instances bg={} glyph={} dirty_rows={} atlas_dirty={}",
                    bg_instances.len(),
                    glyph_instances.len(),
                    tab.vt.has_dirty_rows(),
                    self.text.dirty_atlas().is_some()
                );
            }
        }

        // Pack the dirty atlas region into an owned buffer so the upload can run
        // after the state lock is released.
        let atlas = self.text.dirty_atlas().map(|(pixels, (rx, ry, rw, rh))| {
            let size = self.text.atlas_size();
            let (rx, ry) = (rx.min(size.saturating_sub(1)), ry.min(size.saturating_sub(1)));
            let rw = rw.min(size - rx).max(1);
            let rh = rh.min(size - ry).max(1);
            let mut region = Vec::with_capacity((rw * rh) as usize);
            for row in 0..rh {
                let start = ((ry + row) * size + rx) as usize;
                let end = start + rw as usize;
                region.extend_from_slice(&pixels[start..end.min(pixels.len())]);
            }
            (region, (rx, ry, rw, rh))
        });

        Some(FrameBuild {
            bg: bg_instances,
            glyph: glyph_instances,
            atlas,
            images,
            empty: false,
        })
    }

    /// Book-keeping after the render thread submitted (or skipped) a frame.
    fn apply_frame_result(&mut self, rendered: bool) {
        if rendered {
            self.text.mark_atlas_uploaded();
            self.tabs[self.active_tab].vt.clear_dirty_rows();
        }
    }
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
        let driver = tab
            .driver
            .as_mut()
            .ok_or_else(|| bridge_error("active session has no shell process"))?;
        driver
            .write_input(data.as_bytes())
            .map_err(|err| bridge_error(format!("write_input failed: {err}")))?;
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
    let mouse_report = {
        let vt = &state.tabs[idx].vt;
        vt.is_alternate_screen() && vt.is_mouse_tracking()
    };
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
    state.tabs[idx].vt.scroll_viewport(delta_rows as isize);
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

/// Extracts full visible terminal viewport text for native HarmonyOS text selection overlay.
#[napi]
pub fn get_viewport_text() -> String {
    let Ok(guard) = STATE.lock() else {
        return String::new();
    };
    let Some(state) = guard.as_ref() else {
        return String::new();
    };
    state.tabs[state.active_tab].vt.viewport_text()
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

/// Spawns a new isolated mksh session and switches to it. Returns the new session ID.
#[napi]
pub fn create_tab() -> Result<u32> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let idx = state.active_tab;
    let (cols, rows) = {
        let vt = &state.tabs[idx].vt;
        (vt.cols(), vt.rows())
    };
    let id = state.next_tab_id;
    let mut vt = VtTerminal::new(cols, rows)
        .map_err(|err| bridge_error(format!("vt init failed: {err}")))?;
    vt.write_bytes(format!("\x1b[38;2;125;207;255mStarShell Tab #{id}\x1b[0m\r\n").as_bytes());
    let (driver, spawn_error) = spawn_shell(cols, rows);
    let driver = driver.ok_or_else(|| {
        bridge_error(spawn_error.unwrap_or_else(|| "failed to spawn session".to_string()))
    })?;
    shell_log!(LOG_INFO, "session spawned id={id} cols={cols} rows={rows}");
    state.next_tab_id += 1;
    state.tabs.push(TabSession {
        id,
        vt,
        driver: Some(driver),
        dead: false,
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
    let active_id = state.tabs[state.active_tab].id;
    let removed = state.tabs.remove(idx);
    shell_log!(LOG_INFO, "closing session {} remaining={}", removed.id, state.tabs.len());
    drop(removed);
    state.active_tab = state.tabs.iter().position(|tab| tab.id == active_id).unwrap_or(0);
    state.recompute_grid();
    let _ = finish_mutation(state, true);
    let next_active = state.tabs[state.active_tab].id;
    drop(guard);
    wake_render_thread();
    Ok(next_active)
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
    state.font_scale = (scale as f32).clamp(0.6, 2.0);
    state.text.reset_atlas();
    state.recompute_grid();
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

static ROOTFS_STAGE_STATE: AtomicU32 = AtomicU32::new(0);
static ROOTFS_STAGE_DETAIL: Mutex<String> = Mutex::new(String::new());

const ABI_MARKER: &str = ".starshell-abi";

/// Prepares the staged runtime directory for a specific ABI.
///
/// The staging area is shared between the arm64 device and the x86_64 emulator, so
/// switching ABI wipes it (the marker records what was staged). On x86_64 the rootfs
/// supplies its own glibc/ld.so; the only fixup needed here is materializing the
/// `/lib64/ld-linux-x86-64.so.2` interpreter path that the ELF loader resolves with
/// raw syscalls (symlinks in the rootfs are virtualized by the shim instead).
#[napi]
pub fn prepare_runtime_abi(dest: String, abi: String) -> bool {
    let root = std::path::Path::new(&dest);
    let marker = root.join(ABI_MARKER);
    let current = std::fs::read_to_string(&marker)
        .ok()
        .map(|text| text.trim().to_string());
    if current.as_deref() != Some(abi.as_str()) {
        // A pre-marker staging area (e.g. the M2 phone runtime) is adopted when
        // its contents already match the requested ABI instead of being wiped.
        let staged_abi = detect_staged_abi(root);
        let adopt = staged_abi.as_deref() == Some(abi.as_str());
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
        materialize_x86_64_interp(&dest);
    }
    true
}

/// Detects what ABI a pre-existing staging area was populated with.
fn detect_staged_abi(root: &std::path::Path) -> Option<String> {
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

/// The ELF loader resolves `PT_INTERP` with raw syscalls, so the rootfs' virtual
/// `/lib64 -> usr/lib64` symlink is invisible to it. Materialize the interpreter as
/// a real file under `<sysroot>/lib64` (the guest itself keeps using the shim).
fn materialize_x86_64_interp(dest: &str) -> bool {
    let root = std::path::Path::new(dest);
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
            shell_log!(LOG_INFO, "materialized x86_64 interpreter from {}", candidate.display());
            return true;
        }
    }
    shell_log!(LOG_WARN, "x86_64 interpreter not found under {dest}/usr/lib64");
    false
}

/// Starts a real shell once the runtime finishes staging if the first-launch
/// session had to fall back before `/usr/bin/bash` existed.
fn respawn_after_stage() {
    let Ok(mut guard) = STATE.lock() else {
        return;
    };
    let Some(state) = guard.as_mut() else {
        return;
    };
    if state.tabs.iter().any(|tab| !tab.dead) {
        return;
    }
    let idx = state.active_tab;
    let (cols, rows) = {
        let vt = &state.tabs[idx].vt;
        (vt.cols(), vt.rows())
    };
    let (driver, spawn_error) = spawn_shell(cols, rows);
    let Some(driver) = driver else {
        shell_log!(
            LOG_ERROR,
            "post-stage session spawn failed: {}",
            spawn_error.unwrap_or_default()
        );
        return;
    };
    let id = state.next_tab_id;
    state.next_tab_id += 1;
    let mut vt = match VtTerminal::new(cols, rows) {
        Ok(vt) => vt,
        Err(err) => {
            shell_log!(LOG_ERROR, "post-stage vt init failed: {err}");
            return;
        }
    };
    vt.write_bytes(format!("\x1b[38;2;125;207;255mStarShell Tab #{id}\x1b[0m\r\n").as_bytes());
    state.tabs.push(TabSession {
        id,
        vt,
        driver: Some(driver),
        dead: false,
    });
    state.active_tab = state.tabs.len() - 1;
    let _ = finish_mutation(state, true);
    shell_log!(LOG_INFO, "post-stage session spawned id={id}");
    drop(guard);
    wake_render_thread();
}

/// Result of the background rootfs extraction.
#[napi(object)]
pub struct RootfsStage {
    /// 0 = idle, 1 = running, 2 = done, 3 = failed.
    pub state: u32,
    pub detail: String,
}

/// Stages a rootfs tarball in the background by extracting it over the sysroot.
/// Symlinks cannot be created in the app sandbox, so they are recorded in
/// `<rootfs>/.starshell/symlinks.tsv` and, when the target is a regular file, materialized as a copy
/// so the dynamic loader can already resolve soname chains during the M1 spike.
#[napi]
pub fn start_rootfs_stage(archive: String, dest: String) -> bool {
    if ROOTFS_STAGE_STATE
        .compare_exchange(0, 1, Ordering::AcqRel, Ordering::Acquire)
        .is_err()
    {
        return false;
    }
    *ROOTFS_STAGE_DETAIL.lock().unwrap_or_else(|err| err.into_inner()) = String::new();
    std::thread::Builder::new()
        .name("starshell-rootfs".to_string())
        .spawn(move || {
            let result = extract_rootfs(std::path::Path::new(&archive), std::path::Path::new(&dest));
            if result.is_ok() {
                materialize_x86_64_interp(&dest);
                respawn_after_stage();
            }
            let mut detail = ROOTFS_STAGE_DETAIL.lock().unwrap_or_else(|err| err.into_inner());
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
                }
            }
        })
        .is_ok()
}

/// Returns the current background staging state.
#[napi]
pub fn rootfs_stage_status() -> RootfsStage {
    let state = ROOTFS_STAGE_STATE.load(Ordering::Acquire);
    let detail = ROOTFS_STAGE_DETAIL
        .lock()
        .map(|detail| detail.clone())
        .unwrap_or_default();
    RootfsStage { state, detail }
}

fn rootfs_normalize(path: &std::path::Path) -> std::path::PathBuf {
    use std::path::Component;
    let mut out = std::path::PathBuf::new();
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

fn rootfs_skip_entry(relative: &std::path::Path) -> bool {
    let text = relative.to_string_lossy();
    text == "etc/resolv.conf"
        || text == "etc/hosts"
        || text.starts_with("etc/ssl/")
        || text == "etc/ld.so.cache"
        || text.starts_with("dev/")
}

#[cfg(unix)]
fn extract_rootfs(
    archive_path: &std::path::Path,
    dest: &std::path::Path,
) -> std::io::Result<String> {
    use std::os::unix::fs::PermissionsExt;
    use std::path::{Component, PathBuf};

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
        if rootfs_skip_entry(&relative) {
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
        let source = dest.join(rootfs_normalize(target));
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
                dest.join(rootfs_normalize(&relative.parent().unwrap_or(std::path::Path::new("")).join(&raw)))
            };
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

    let manifest_dir = dest.join(".starshell");
    std::fs::create_dir_all(&manifest_dir)?;
    let mut manifest = String::new();
    for (relative, target) in &links {
        manifest.push_str(&relative.to_string_lossy());
        manifest.push('\t');
        manifest.push_str(target);
        manifest.push('\n');
    }
    std::fs::write(manifest_dir.join("symlinks.tsv"), manifest)?;
    let summary = format!(
        "files={files} dirs={dirs} links={} materialized={materialized} hardlinks={}",
        links.len(),
        hardlinks.len()
    );
    std::fs::write(dest.join(".starshell-rootfs"), &summary)?;
    log_message(LOG_INFO, &format!("rootfs staged: {summary}"));
    Ok(summary)
}

#[cfg(not(unix))]
fn extract_rootfs(_archive: &std::path::Path, _dest: &std::path::Path) -> std::io::Result<String> {
    Err(std::io::Error::new(std::io::ErrorKind::Unsupported, "unix only"))
}

/// Cursor geometry in surface pixels relative to the XComponent origin.
#[napi(object)]
pub struct CursorRect {
    pub left: f64,
    pub top: f64,
    pub width: f64,
    pub height: f64,
}

/// Tracks window focus so the cursor stops blinking (and the render thread stops
/// waking on a timer) while the app is in the background.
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
    state.tabs[state.active_tab].vt.cursor_keys_application()
}

/// Returns the active terminal cursor rectangle (surface px) for IME cursor
/// anchoring (`updateCursor`). Falls back to the top-left cell.
#[napi]
pub fn get_cursor_rect() -> CursorRect {
    let Ok(guard) = STATE.lock() else {
        return CursorRect { left: 0.0, top: 0.0, width: 0.0, height: 0.0 };
    };
    let Some(state) = guard.as_ref() else {
        return CursorRect { left: 0.0, top: 0.0, width: 0.0, height: 0.0 };
    };
    let tab = &state.tabs[state.active_tab];
    let cols = tab.vt.cols() as usize;
    let cursor = tab
        .vt
        .cells()
        .iter()
        .position(|cell| (cell.flags & cell_flags::CURSOR) != 0)
        .map(|index| (index % cols.max(1), index / cols.max(1)))
        .unwrap_or((0, 0));
    CursorRect {
        left: f64::from(SIDE_PAD_PX) + cursor.0 as f64 * f64::from(state.cell_w_px),
        top: f64::from(TOP_PAD_PX) + cursor.1 as f64 * f64::from(state.cell_h_px),
        width: f64::from(state.cell_w_px),
        height: f64::from(state.cell_h_px),
    }
}

/// Maps surface pixels to a viewport cell of the active terminal.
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

/// Starts a text selection at surface pixel coordinates. `kind`: 0 cell, 1 word, 2 line.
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
    let ok = state.tabs[state.active_tab].vt.select_at(col, row, kind);
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

/// Extends the active selection to surface pixel coordinates (drag).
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
    let ok = state.tabs[state.active_tab].vt.extend_selection_to(col, row);
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

/// Selects all viewport content.
#[napi]
pub fn selection_all() -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let ok = state.tabs[state.active_tab].vt.select_all();
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

/// Clears the active selection.
#[napi]
pub fn selection_clear() -> bool {
    let Ok(mut guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_mut() else {
        return false;
    };
    let ok = state.tabs[state.active_tab].vt.clear_selection();
    finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    ok
}

/// Whether the active terminal currently has a selection.
#[napi]
pub fn selection_active() -> bool {
    let Ok(guard) = STATE.lock() else {
        return false;
    };
    let Some(state) = guard.as_ref() else {
        return false;
    };
    state.tabs[state.active_tab].vt.selection_active()
}

/// Plain text of the current selection.
#[napi]
pub fn selection_text() -> String {
    let Ok(guard) = STATE.lock() else {
        return String::new();
    };
    let Some(state) = guard.as_ref() else {
        return String::new();
    };
    state.tabs[state.active_tab].vt.selection_text()
}

/// Snapshot of one terminal session for the ArkTS session strip.
#[napi(object)]
pub struct TabInfo {
    pub id: u32,
    pub active: bool,
    pub alive: bool,
}

/// Registers the ArkTS event sink used to push session/renderer changes.
/// Replaces any previously registered sink; pass the same callback shape as
/// `(kind: number, detail: string) => void`.
#[napi]
pub fn set_event_sink(callback: Function<'_, (u32, String), ()>) -> Result<bool> {
    let sink = callback
        .build_threadsafe_function::<(u32, String)>()
        .build_callback::<FnArgs<(u32, String)>, _>(|ctx| {
            Ok(FnArgs { data: (ctx.value.0, ctx.value.1) })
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

/// Returns a snapshot of all sessions so ArkTS never keeps a divergent tab list.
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
        active_tab: state.tabs.get(state.active_tab).map(|tab| tab.id).unwrap_or(0),
        last_error: state.last_error.clone().unwrap_or_default(),
    }
}

/// Applies a state mutation: drains pending PTY output and requests one frame.
///
/// Rendering and presentation belong exclusively to the `starshell-render` thread;
/// callers only mark dirty and wake it. No N-API call ever blocks on a Vulkan
/// fence/acquire/present (or on the compositor) from the ArkTS UI thread.
fn finish_mutation(state: &mut AppState, force: bool) -> bool {
    state.pump_all_tabs();
    state.force_render |= force;
    state.renderer.is_some()
}

fn initial_state(width: u32, height: u32, renderer: Option<VkRenderer>) -> Result<AppState> {
    let mut text = TextEngine::new(None, ATLAS_SIZE);
    let metrics = text.measure_cell_metrics(BASE_FONT_PX);
    let cols = (((width as f32 - SIDE_PAD_PX * 2.0) / metrics.cell_w).floor().clamp(20.0, 240.0)) as u16;
    let rows = (((height as f32 - TOP_PAD_PX - 16.0) / metrics.cell_h).floor().clamp(8.0, 120.0)) as u16;

    let caps = unsafe { starshell_probe_caps() };
    let route = if caps.can_jit_rwx {
        "elfloader(prctl-rwx)"
    } else {
        "unsupported(no prctl-rwx)"
    };
    let guest_arch = if cfg!(target_arch = "x86_64") { "amd64" } else { "arm64" };
    let has_rootfs = rootfs_shell().is_some();
    let shell_label = if caps.can_jit_rwx && has_rootfs {
        "ubuntu bash"
    } else {
        "recovery mksh"
    };
    shell_log!(
        LOG_INFO,
        "guest runtime: {} (only supported rootfs: Ubuntu 24.04 / glibc 2.39)",
        if has_rootfs {
            format!("Ubuntu 24.04 {guest_arch} / glibc 2.39")
        } else {
            "none".to_string()
        }
    );
    if !caps.can_jit_rwx {
        shell_log!(
            LOG_WARN,
            "prctl-rwx unavailable: guest ELF execution is unsupported on this device, using the recovery shell"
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

    let mut vt = VtTerminal::new(cols, rows).map_err(|err| bridge_error(format!("vt init failed: {err}")))?;
    let banner = format!(
        "\x1b[1;38;2;125;207;255mStarShell\x1b[0m \x1b[38;2;158;206;106m{shell_label}\x1b[0m | caps: fork={} exec={} jit={} (err={}) -> {}\r\n",
        caps.can_fork, caps.can_exec, caps.can_jit_rwx, caps.jit_errno, route
    );
    vt.write_bytes(banner.as_bytes());
    {
        let cells = vt.cells();
        let sample: Vec<u32> = cells.iter().take(24).map(|cell| cell.codepoint).collect();
        shell_log!(
            LOG_INFO,
            "banner cells[0..24]={:?} cols={} rows={}",
            sample,
            vt.cols(),
            vt.rows()
        );
    }

    let (driver, last_error) = spawn_shell(cols, rows);
    if driver.is_some() {
        shell_log!(LOG_INFO, "initial session spawned cols={cols} rows={rows} shell={shell_label}");
    }

    Ok(AppState {
        tabs: vec![TabSession {
            id: 1,
            vt,
            driver,
            dead: false,
        }],
        active_tab: 0,
        next_tab_id: 2,
        text,
        renderer,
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
        force_render: true,
        last_error,
    })
}

fn on_surface_created(xcomponent: XComponentRaw, win: WindowRaw) -> Result<()> {
    let xc = NativeXComponent::new(xcomponent);
    let (width, height) = xc
        .size(win)
        .map(|size| (size.width as u32, size.height as u32))
        .unwrap_or((1080, 2400));
    shell_log!(LOG_INFO, "surface created {width}x{height}");

    let (renderer, renderer_error) = match unsafe { VkRenderer::new(win.0, width, height, ATLAS_SIZE) } {
        Ok(renderer) => {
            shell_log!(LOG_INFO, "vulkan renderer ready: {}", renderer.device_description());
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
    match guard.as_mut() {
        Some(state) => {
            state.renderer = renderer;
            state.width = width;
            state.height = height;
            state.cursor_visible = true;
            state.text.reset_atlas();
            state.recompute_grid();
            state.force_render = true;
            if let Some(message) = renderer_error {
                state.last_error = Some(message);
            }
            let _ = finish_mutation(state, true);
            let active_id = state.tabs.get(state.active_tab).map(|tab| tab.id).unwrap_or(0);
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
        let mut resize_error = None;
        if let Some(renderer) = state.renderer.as_mut()
            && let Err(err) = renderer.resize(width, height)
        {
            resize_error = Some(format!("swapchain resize failed: {err}"));
        }
        if let Some(message) = resize_error {
            shell_log!(LOG_ERROR, "{message}");
            notify_event(EVENT_RENDER_ERROR, &message);
            state.last_error = Some(message);
            state.renderer = None;
        }
        state.recompute_grid();
        let _ = finish_mutation(state, true);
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
        state.renderer = None;
        state.force_render = false;
        shell_log!(
            LOG_INFO,
            "surface destroyed, keeping {} sessions",
            state.tabs.len()
        );
    }
    wake_render_thread();
    Ok(())
}

/// True once ArkUI has loaded the library as the XComponent native library and the
/// surface callbacks are registered.
static XCOMPONENT_READY: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// Registers XComponent surface callbacks when loaded as an XComponent native library.
///
/// The same `.so` is also loaded through the ArkTS `import` path, where the
/// `__NATIVE_XCOMPONENT_OBJ__` property does not exist yet. That first load is
/// expected to fail and is only a warning; the XComponent load binds for real.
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
                shell_log!(LOG_WARN, "xcomponent object unavailable on N-API import path: {err}");
            }
        }
    }
    Ok(())
}
