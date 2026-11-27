//! `ohos-rs` N-API bridge & XComponent surface lifecycle host for StarShell.

use std::sync::atomic::{AtomicI32, AtomicU32, AtomicU64, Ordering};
use std::sync::{Mutex, Once};
use std::time::{Duration, Instant};

use core::ffi::{CStr, c_char, c_int};
use std::ffi::CString;
use napi_derive_ohos::napi;
use napi_ohos::{Env, Result, bindgen_prelude::Object};
use ohos_xcomponent_binding::{NativeXComponent, WindowRaw, XComponent, XComponentRaw};
use term_render_vk::{CellInstance, KittyDrawQuad, VkRenderer, probe_vulkan_1_1};
use term_text::TextEngine;
use term_transport::{SessionDriver, SoftPtyDriver};
use term_vt::{KittyImagePixels, VtTerminal, cell_flags};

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

static STATE: Mutex<Option<AppState>> = Mutex::new(None);
/// Incremented after every successfully presented frame; ArkTS polls it to request an ArkUI
/// frame so the compositor picks up the freshly presented XComponent buffer.
static PRESENT_SEQ: AtomicU64 = AtomicU64::new(0);
static WAKE_FD: AtomicI32 = AtomicI32::new(-1);
static RENDER_THREAD_ONCE: Once = Once::new();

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
            let timeout = if state.cursor_blink {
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
        if state.cursor_blink && state.last_blink.elapsed().as_millis() >= 530 {
            state.cursor_visible = !state.cursor_visible;
            state.last_blink = Instant::now();
            force = true;
        }
        if state.renderer.is_some() {
            let _ = state.render_frame(force);
        }
        state.reap_dead_tabs();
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
    fn starshell_probe_fork_dlopen(
        so_path: *const c_char,
        symbol_name: *const c_char,
        out_buf: *mut c_char,
        out_cap: usize,
    ) -> c_int;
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
    cursor_style: u8,
    last_blink: Instant,
    selection: Option<((u16, u16), (u16, u16))>,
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
                if idx == self.active_tab {
                    shell_log!(LOG_WARN, "active session {} exited", self.tabs[idx].id);
                }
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
    fn render_frame(&mut self, force: bool) -> bool {
        let sel_norm = self.normalized_selection();
        let tab = &mut self.tabs[self.active_tab];
        let Some(renderer) = self.renderer.as_mut() else {
            return false;
        };
        if !force && !tab.vt.has_dirty_rows() {
            return match renderer.render_if_dirty(&[], &[], None) {
                Ok(rendered) => rendered,
                Err(err) => {
                    shell_log!(LOG_ERROR, "renderer present failed: {err}");
                    self.last_error = Some(format!("renderer present failed: {err}"));
                    false
                }
            };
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

                    let in_sel = sel_norm.is_some_and(|((sc, sr), (ec, er))| {
                        let pos = (r as u16, c as u16);
                        pos >= (sr, sc) && pos <= (er, ec)
                    });
                    if in_sel {
                        bg_instances.push(CellInstance {
                            rect: [ndc_x, ndc_y, ndc_w, ndc_h],
                            uv: [0.0; 4],
                            fg: fg_u32,
                            bg: 0xFF7C4C33,
                            flags: 0,
                            _pad: 0,
                        });
                    } else if has_bg {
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
        let mut fetched_pixels: Vec<(u64, KittyImagePixels)> = Vec::new();
        if !placements.is_empty() {
            for p in &placements {
                if renderer.has_kitty_image(p.image_id, p.generation).is_none()
                    && !fetched_pixels
                        .iter()
                        .any(|(g, px)| px.image_id == p.image_id && *g == p.generation)
                    && let Some(px) = tab.vt.kitty_image_rgba(p.image_id)
                {
                    fetched_pixels.push((p.generation, px));
                }
            }
        }

        renderer.mark_dirty();
        let atlas = self.text.dirty_atlas();
        let ok = if placements.is_empty() {
            match renderer.render_if_dirty(&bg_instances, &glyph_instances, atlas) {
                Ok(rendered) => rendered,
                Err(err) => {
                    shell_log!(LOG_ERROR, "renderer submit failed: {err}");
                    self.last_error = Some(format!("renderer submit failed: {err}"));
                    false
                }
            }
        } else {
            let mut quads = Vec::with_capacity(placements.len());
            for p in &placements {
                let cached = renderer.has_kitty_image(p.image_id, p.generation);
                let fetched = fetched_pixels
                    .iter()
                    .find(|(g, px)| px.image_id == p.image_id && *g == p.generation);
                let (tex_w, tex_h, pixels) = if let Some((w, h)) = cached {
                    (w, h, None)
                } else if let Some((_, px)) = fetched {
                    (px.width, px.height, Some((px.width, px.height, px.rgba.as_slice())))
                } else {
                    continue;
                };
                if tex_w == 0 || tex_h == 0 {
                    continue;
                }
                let x_px = SIDE_PAD_PX
                    + (p.viewport_col as f32) * self.cell_w_px
                    + p.cell_offset_x as f32;
                let y_px = TOP_PAD_PX
                    + (p.viewport_row as f32) * self.cell_h_px
                    + p.cell_offset_y as f32;
                let ndc_x = -1.0 + (x_px / w_f) * 2.0;
                let ndc_y = -1.0 + (y_px / h_f) * 2.0;
                let ndc_w = (p.pixel_width as f32 / w_f) * 2.0;
                let ndc_h = (p.pixel_height as f32 / h_f) * 2.0;
                let sw = if p.source_width == 0 {
                    tex_w.saturating_sub(p.source_x)
                } else {
                    p.source_width
                };
                let sh = if p.source_height == 0 {
                    tex_h.saturating_sub(p.source_y)
                } else {
                    p.source_height
                };
                let u0 = p.source_x as f32 / tex_w as f32;
                let v0 = p.source_y as f32 / tex_h as f32;
                let u1 = (p.source_x + sw) as f32 / tex_w as f32;
                let v1 = (p.source_y + sh) as f32 / tex_h as f32;
                quads.push(KittyDrawQuad {
                    image_id: p.image_id,
                    generation: p.generation,
                    rect: [ndc_x, ndc_y, ndc_w, ndc_h],
                    uv: [u0, v0, u1, v1],
                    pixels,
                });
            }
            match renderer.render_if_dirty_with_images(&bg_instances, &glyph_instances, atlas, &quads) {
                Ok(rendered) => rendered,
                Err(err) => {
                    shell_log!(LOG_ERROR, "renderer submit failed: {err}");
                    self.last_error = Some(format!("renderer submit failed: {err}"));
                    false
                }
            }
        };
        if ok {
            self.text.mark_atlas_uploaded();
            self.tabs[self.active_tab].vt.clear_dirty_rows();
            PRESENT_SEQ.fetch_add(1, Ordering::Release);
            true
        } else {
            false
        }
    }
}

/// Result returned by the Milestone 1 `ohos-rs` N-API boundary smoke test.
#[napi(object)]
pub struct SmokeTestReport {
    pub ok: bool,
    pub echo: String,
    pub vt_cols: u32,
    pub vt_rows: u32,
    pub vt_dirty: bool,
    pub font_faces: u32,
    pub vulkan_api_major: u32,
    pub vulkan_api_minor: u32,
    pub ohos_surface_supported: bool,
}

/// Milestone 1 `ohos-rs` N-API boundary smoke test.
#[napi]
pub fn smoke_test(payload: String) -> SmokeTestReport {
    let mut vt = VtTerminal::new(80, 24).expect("80x24 VT init");
    vt.write_bytes(payload.as_bytes());
    let text = TextEngine::new(None, ATLAS_SIZE);

    let (vk_major, vk_minor, ohos_surface) = match probe_vulkan_1_1() {
        Ok((ver, has_surf)) => ((ver >> 22) & 0x7F, (ver >> 12) & 0x3FF, has_surf),
        Err(_) => (0, 0, false),
    };

    SmokeTestReport {
        ok: true,
        echo: format!("StarShell-Native:{payload}"),
        vt_cols: vt.cols() as u32,
        vt_rows: vt.rows() as u32,
        vt_dirty: vt.has_dirty_rows(),
        font_faces: text.loaded_face_count() as u32,
        vulkan_api_major: vk_major,
        vulkan_api_minor: vk_minor,
        ohos_surface_supported: ohos_surface,
    }
}

/// Milestone 2 minimal verification: `fork() + dlopen()` on a bundled `.so`.
#[napi]
pub fn probe_fork_dlopen() -> String {
    let mut buf = [0u8; 512];
    let rc = unsafe {
        starshell_probe_fork_dlopen(
            c"libstarshell_hello.so".as_ptr(),
            c"starshell_applet_main".as_ptr(),
            buf.as_mut_ptr().cast::<c_char>(),
            buf.len(),
        )
    };
    let output = unsafe { CStr::from_ptr(buf.as_ptr().cast::<c_char>()) }
        .to_string_lossy()
        .into_owned();
    format!("rc={rc} | {output}")
}

/// Milestone 3 capability probe (`fork` / `exec` / `prctl('jit')`).
#[napi]
pub fn probe_caps() -> String {
    let caps = unsafe { starshell_probe_caps() };
    format!(
        "fork={} exec={}({}) jit={}({})",
        caps.can_fork, caps.can_exec, caps.exec_errno, caps.can_jit_rwx, caps.jit_errno
    )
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

impl AppState {
    fn normalized_selection(&self) -> Option<((u16, u16), (u16, u16))> {
        let (a, b) = self.selection?;
        if (a.1, a.0) <= (b.1, b.0) {
            Some((a, b))
        } else {
            Some((b, a))
        }
    }

    fn norm_to_cell(&self, nx: f64, ny: f64) -> (u16, u16) {
        let vt = &self.tabs[self.active_tab].vt;
        let px_x = (nx as f32).clamp(0.0, 1.0) * (self.width as f32);
        let px_y = (ny as f32).clamp(0.0, 1.0) * (self.height as f32);
        let col = ((px_x - SIDE_PAD_PX) / self.cell_w_px.max(1.0))
            .floor()
            .clamp(0.0, vt.cols().saturating_sub(1) as f32) as u16;
        let row = ((px_y - TOP_PAD_PX) / self.cell_h_px.max(1.0))
            .floor()
            .clamp(0.0, vt.rows().saturating_sub(1) as f32) as u16;
        (col, row)
    }
}

/// Sets selection range from normalized surface coordinates `[0, 1]`.
#[napi]
pub fn set_selection(nx0: f64, ny0: f64, nx1: f64, ny1: f64) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let start = state.norm_to_cell(nx0, ny0);
    let end = state.norm_to_cell(nx1, ny1);
    state.selection = Some((start, end));
    let rendered = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(rendered)
}

/// Clears the active text selection.
#[napi]
pub fn clear_selection() -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    let cleared = state.selection.take().is_some();
    let _ = finish_mutation(state, true);
    drop(guard);
    wake_render_thread();
    Ok(cleared)
}

/// Extracts selected text from the viewport cells.
#[napi]
pub fn get_selected_text() -> String {
    let Ok(guard) = STATE.lock() else {
        return String::new();
    };
    let Some(state) = guard.as_ref() else {
        return String::new();
    };
    let Some(((sc, sr), (ec, er))) = state.normalized_selection() else {
        return String::new();
    };
    let vt = &state.tabs[state.active_tab].vt;
    let cols = vt.cols();
    let rows = vt.rows();
    let cells = vt.cells();
    let mut lines = Vec::new();
    for r in sr..=er.min(rows.saturating_sub(1)) {
        let c_start = if r == sr { sc } else { 0 };
        let c_end = if r == er { ec } else { cols.saturating_sub(1) };
        let mut line = String::new();
        for c in c_start..=c_end.min(cols.saturating_sub(1)) {
            let cell = cells[(r as usize) * (cols as usize) + (c as usize)];
            if (cell.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                continue;
            }
            let cp = cell.codepoint;
            if cp >= 0x20 && let Some(ch) = char::from_u32(cp) {
                line.push(ch);
            } else {
                line.push(' ');
            }
        }
        lines.push(line.trim_end().to_string());
    }
    lines.join("\n").trim_end().to_string()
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

/// Enables or disables 530ms cursor blink (when disabled, static screens trigger 0 GPU wakeups).
#[napi]
pub fn set_cursor_blink(enabled: bool) -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let state = guard
        .as_mut()
        .ok_or_else(|| bridge_error("terminal surface is not ready"))?;
    state.cursor_blink = enabled;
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

/// Extracts the command output block around normalized Y `[0, 1]`.
#[napi]
pub fn get_command_block_at(ny: f64) -> String {
    let Ok(guard) = STATE.lock() else {
        return String::new();
    };
    let Some(state) = guard.as_ref() else {
        return String::new();
    };
    let (_, row) = state.norm_to_cell(0.0, ny);
    state.tabs[state.active_tab].vt.get_command_block_at(row)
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
    state.selection = None;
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
    let driver = SoftPtyDriver::spawn("libmksh.so", "starshell_mksh_main", &["mksh", "-i"], cols, rows)
        .map_err(|err| bridge_error(format!("failed to spawn session: {err}")))?;
    shell_log!(LOG_INFO, "session spawned id={id} cols={cols} rows={rows}");
    state.next_tab_id += 1;
    state.tabs.push(TabSession {
        id,
        vt,
        driver: Some(driver),
        dead: false,
    });
    state.active_tab = state.tabs.len() - 1;
    state.selection = None;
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
    state.selection = None;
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
    state.selection = None;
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

/// Kept for compatibility: requests one render pass without blocking the caller.
#[napi]
pub fn tick_render() -> Result<bool> {
    let mut guard = STATE
        .lock()
        .map_err(|_| bridge_error("terminal state lock poisoned"))?;
    let Some(state) = guard.as_mut() else {
        return Ok(false);
    };
    state.force_render = true;
    drop(guard);
    wake_render_thread();
    Ok(true)
}

/// Materialize sidecar symlinks whose target is a regular file: the dynamic loader
/// opens libraries with raw syscalls and never sees `.starshell_sym` sidecars.
fn materialize_sidecar_links(dest: &str) {
    let root = std::path::Path::new(dest);
    for _pass in 0..4 {
        let mut sidecars = Vec::new();
        collect_sidecars(root, &mut sidecars);
        let mut changed = 0usize;
        for sidecar in sidecars {
            let Some(real) = sidecar.file_name().and_then(|n| n.to_str()).map(|n| n.trim_end_matches(".starshell_sym")) else { continue };
            let real_path = sidecar.with_file_name(real);
            let link_text = std::fs::read_to_string(&sidecar).unwrap_or_default();
            let Some(target) = link_text.strip_prefix("STARSHELL_SYM:") else { continue };
            let target = target.trim();
            if target.is_empty() { continue; }
            let resolved = if target.starts_with('/') {
                root.join(target.trim_start_matches('/'))
            } else {
                sidecar.parent().unwrap_or(root).join(target)
            };
            let Some(resolved) = normalize_lexical(&resolved) else { continue };
            if !resolved.is_file() { continue; }
            let _ = std::fs::remove_file(&real_path);
            let ok = std::fs::hard_link(&resolved, &real_path).is_ok()
                || std::fs::copy(&resolved, &real_path).is_ok();
            if ok {
                let _ = std::fs::remove_file(&sidecar);
                changed += 1;
            }
        }
        if changed == 0 { break; }
    }
}

fn collect_sidecars(dir: &std::path::Path, out: &mut Vec<std::path::PathBuf>) {
    let Ok(entries) = std::fs::read_dir(dir) else { return };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            collect_sidecars(&path, out);
        } else if path.file_name().and_then(|n| n.to_str()).map(|n| n.ends_with(".starshell_sym")).unwrap_or(false) {
            out.push(path);
        }
    }
}

fn normalize_lexical(path: &std::path::Path) -> Option<std::path::PathBuf> {
    let mut out = std::path::PathBuf::new();
    for comp in path.components() {
        match comp {
            std::path::Component::ParentDir => { out.pop(); }
            std::path::Component::CurDir => {}
            other => out.push(other.as_os_str()),
        }
    }
    Some(out)
}

fn build_ca_bundle(dest: &str) {
    let ca_root = std::path::Path::new(dest).join("usr/share/ca-certificates");
    if !ca_root.is_dir() {
        return;
    }
    let out = std::path::Path::new(dest).join("etc/ssl/certs/ca-certificates.crt");
    let mut certs = Vec::new();
    collect_certs(&ca_root, &mut certs);
    certs.sort();
    let mut bundle = String::new();
    for path in certs {
        let Ok(text) = std::fs::read_to_string(&path) else {
            continue;
        };
        if !text.contains("BEGIN CERTIFICATE") {
            continue;
        }
        bundle.push_str(&text);
        if !bundle.ends_with('\n') {
            bundle.push('\n');
        }
    }
    if bundle.is_empty() {
        return;
    }
    if let Some(parent) = out.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    if let Err(err) = std::fs::write(&out, bundle) {
        log_message(LOG_INFO, &format!("ca bundle write failed: {err}"));
    }
}

fn collect_certs(dir: &std::path::Path, out: &mut Vec<std::path::PathBuf>) {
    let Ok(entries) = std::fs::read_dir(dir) else { return };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            collect_certs(&path, out);
        } else if path.extension().map(|ext| ext == "crt").unwrap_or(false) {
            out.push(path);
        }
    }
}

fn ensure_etc_line(dest: &str, relative: &str, line: &str) {
    let path = std::path::Path::new(dest).join(relative);
    let current = std::fs::read_to_string(&path).unwrap_or_default();
    let name = line.split(':').next().unwrap_or("");
    if current.lines().any(|existing| existing.split(':').next() == Some(name)) {
        return;
    }
    let mut updated = current;
    if !updated.is_empty() && !updated.ends_with('\n') {
        updated.push('\n');
    }
    updated.push_str(line);
    updated.push('\n');
    if let Err(err) = std::fs::write(&path, updated) {
        log_message(LOG_INFO, &format!("ensure_etc_line {relative}: {err}"));
    }
}

/// Creates the writable runtime directories (apt/dpkg state, logs) inside the staged sysroot.
/// Called on every launch so package management works even after a fresh install.
#[napi]
pub fn prepare_runtime(dest: String) -> bool {
    let dirs = [
        "var", "var/lib", "var/lib/apt", "var/lib/apt/lists", "var/lib/apt/lists/partial",
        "var/cache", "var/cache/apt", "var/cache/apt/archives",
        "var/cache/apt/archives/partial", "var/lib/dpkg", "var/lib/dpkg/updates",
        "var/log", "var/log/apt", "var/tmp", "tmp",
        "usr/share/man/man1", "usr/share/man/man2", "usr/share/man/man3", "usr/share/man/man4",
        "usr/share/man/man5", "usr/share/man/man6", "usr/share/man/man7", "usr/share/man/man8",
        "usr/share/man/man9", "usr/share/doc", "usr/share/info", "etc/alternatives",
    ];
    let mut ok = true;
    for dir in dirs {
        let path = std::path::Path::new(&dest).join(dir);
        if let Err(err) = std::fs::create_dir_all(&path) {
            log_message(LOG_INFO, &format!("prepare_runtime {path:?}: {err}"));
            ok = false;
        }
    }
    // dpkg-preconfigure (debconf hook) feeds package lists to dpkg over stdin, which is not
    // reliable under the emulated tty; debconf is not needed for the CLI environment.
    let debconf_hook = std::path::Path::new(&dest).join("etc/apt/apt.conf.d/70debconf");
    if debconf_hook.exists() {
        let _ = std::fs::remove_file(&debconf_hook);
    }
    // apt defaults for a phone terminal: no recommends/suggests (avoids X11 chains).
    let apt_conf_dir = std::path::Path::new(&dest).join("etc/apt/apt.conf.d");
    if apt_conf_dir.is_dir() {
        let _ = std::fs::write(
            apt_conf_dir.join("99starshell"),
        "APT::Install-Recommends \"false\";\nAPT::Install-Suggests \"false\";\n",
        );
    }
    // Pre-seed groups/users that maintainer scripts would create via audit-backed tools
    // (groupadd/useradd abort in the sandbox because the audit netlink is unavailable).
    materialize_sidecar_links(&dest);
    build_ca_bundle(&dest);
    ensure_etc_line(&dest, "etc/group", "_ssh:x:100:");
    ensure_etc_line(&dest, "etc/group", "_apt:x:42:");
    ensure_etc_line(
        &dest,
        "etc/passwd",
        "_apt:x:42:42:apt sandbox:/nonexistent:/usr/sbin/nologin",
    );
    log_message(LOG_INFO, &format!("prepare_runtime {dest} ok={ok}"));
    ok
}

/// DEV-ONLY: remove the staged sysroot so the next launch re-extracts it from the rawfile.
#[napi]
pub fn reset_sysroot(dest: String) -> bool {
    let path = std::path::Path::new(&dest);
    if !path.exists() {
        return true;
    }
    match std::fs::remove_dir_all(path) {
        Ok(()) => {
            log_message(LOG_INFO, &format!("reset_sysroot {dest}"));
            true
        }
        Err(err) => {
            log_message(LOG_ERROR, &format!("reset_sysroot {dest}: {err}"));
            false
        }
    }
}

static ROOTFS_STAGE_STATE: AtomicU32 = AtomicU32::new(0);
static ROOTFS_STAGE_DETAIL: Mutex<String> = Mutex::new(String::new());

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
            let mut detail = ROOTFS_STAGE_DETAIL.lock().unwrap_or_else(|err| err.into_inner());
            match result {
                Ok(summary) => {
                    *detail = summary;
                    ROOTFS_STAGE_STATE.store(2, Ordering::Release);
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

/// Snapshot of one terminal session for the ArkTS session strip.
#[napi(object)]
pub struct TabInfo {
    pub id: u32,
    pub active: bool,
    pub alive: bool,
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

fn finish_mutation(state: &mut AppState, force: bool) -> bool {
    state.pump_all_tabs();
    let rendered = if state.renderer.is_some() {
        state.render_frame(force)
    } else {
        false
    };
    state.force_render = false;
    rendered
}

fn initial_state(width: u32, height: u32, renderer: Option<VkRenderer>) -> Result<AppState> {
    let mut text = TextEngine::new(None, ATLAS_SIZE);
    let metrics = text.measure_cell_metrics(BASE_FONT_PX);
    let cols = (((width as f32 - SIDE_PAD_PX * 2.0) / metrics.cell_w).floor().clamp(20.0, 240.0)) as u16;
    let rows = (((height as f32 - TOP_PAD_PX - 16.0) / metrics.cell_h).floor().clamp(8.0, 120.0)) as u16;

    let caps = unsafe { starshell_probe_caps() };
    let route = if caps.can_jit_rwx { "elfloader(prctl-rwx)" } else { "qemu-user(TCI)" };
    shell_log!(
        LOG_INFO,
        "caps: fork={} exec={} (errno={}) jit={} (errno={}) route={}",
        caps.can_fork,
        caps.can_exec,
        caps.exec_errno,
        caps.can_jit_rwx,
        caps.jit_errno,
        route
    );

    let mut vt = VtTerminal::new(cols, rows).map_err(|err| bridge_error(format!("vt init failed: {err}")))?;
    let banner = format!(
        "\x1b[1;38;2;125;207;255mStarShell\x1b[0m \x1b[38;2;158;206;106mmksh\x1b[0m | caps: fork={} exec={} jit={} (err={}) -> {}\r\n",
        caps.can_fork, caps.can_exec, caps.can_jit_rwx, caps.jit_errno, route
    );
    vt.write_bytes(banner.as_bytes());

    let mut last_error = None;
    let driver = match SoftPtyDriver::spawn("libmksh.so", "starshell_mksh_main", &["mksh", "-i"], cols, rows) {
        Ok(driver) => {
            shell_log!(LOG_INFO, "initial session spawned cols={cols} rows={rows}");
            Some(driver)
        }
        Err(err) => {
            let message = format!("initial shell spawn failed: {err}");
            shell_log!(LOG_ERROR, "{message}");
            last_error = Some(message);
            None
        }
    };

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
        cursor_style: 0,
        last_blink: Instant::now(),
        selection: None,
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
            shell_log!(LOG_INFO, "vulkan renderer ready");
            (Some(renderer), None)
        }
        Err(err) => {
            let message = format!("vulkan renderer init failed: {err}");
            shell_log!(LOG_ERROR, "{message}");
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
            state.selection = None;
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

/// Registers XComponent surface callbacks when loaded as an XComponent native library.
#[napi(module_exports)]
pub fn init_xcomponent(exports: Object<'_>, env: Env) -> Result<()> {
    match XComponent::init(env, exports) {
        Ok(xcomponent) => {
            xcomponent.on_surface_created(on_surface_created);
            xcomponent.on_surface_changed(on_surface_changed);
            xcomponent.on_surface_destroyed(on_surface_destroyed);
            if let Err(err) = xcomponent.register_callback() {
                shell_log!(LOG_ERROR, "xcomponent callback registration failed: {err}");
            }
        }
        Err(err) => {
            shell_log!(LOG_ERROR, "xcomponent init failed: {err}");
        }
    }
    Ok(())
}