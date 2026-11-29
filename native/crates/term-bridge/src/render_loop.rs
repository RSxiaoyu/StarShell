//! Dedicated Vulkan render loop, `eventfd` + `poll` multiplexer, and `FrameBuild` staging.

use std::collections::{HashMap, HashSet};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

use term_render_vk::{CellInstance, KittyDrawQuad, VkError, VkRenderer};
use term_text::{ShapedGlyph, TextEngine};
use term_transport::{SessionDriver, SoftPtyDriver};
use term_vt::{VtTerminal, cell_flags};

use crate::{
    BASE_FONT_PX, EVENT_RENDER_ERROR, EVENT_SESSION_CHANGED, LOG_ERROR, LOG_INFO, LOG_WARN,
    SIDE_PAD_PX, STATE, TOP_PAD_PX, log_message, notify_event, shell_log,
};

static WAKE_FD: AtomicI32 = AtomicI32::new(-1);
static RENDER_THREAD_RUNNING: AtomicBool = AtomicBool::new(false);
static RENDER_THREAD_SPAWN: Mutex<()> = Mutex::new(());
static RENDER_FLIGHT: (Mutex<bool>, Condvar) = (Mutex::new(false), Condvar::new());

const MAX_PUMP_BYTES_PER_TAB: usize = 256 * 1024;

struct RenderFlightGuard;

impl RenderFlightGuard {
    fn enter() -> Self {
        if let Ok(mut in_flight) = RENDER_FLIGHT.0.lock() {
            *in_flight = true;
        }
        Self
    }
}

impl Drop for RenderFlightGuard {
    fn drop(&mut self) {
        if let Ok(mut in_flight) = RENDER_FLIGHT.0.lock() {
            *in_flight = false;
            RENDER_FLIGHT.1.notify_all();
        }
    }
}

/// Waits for the render thread to leave its in-flight section. Returns `false` on timeout
/// so callers on the UI thread never block forever when the compositor is stuck.
pub fn wait_render_flight_idle_timeout(timeout: Duration) -> bool {
    let mut in_flight = RENDER_FLIGHT
        .0
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    let deadline = Instant::now() + timeout;
    while *in_flight {
        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        let (guard, result) = RENDER_FLIGHT
            .1
            .wait_timeout(in_flight, deadline - now)
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        in_flight = guard;
        if result.timed_out() && *in_flight {
            return false;
        }
    }
    true
}

pub fn wake_render_thread() {
    let fd = WAKE_FD.load(Ordering::Acquire);
    if fd >= 0 {
        let val = 1u64;
        unsafe {
            libc::write(fd, (&val as *const u64).cast(), 8);
        }
    }
}

/// Starts the render thread if it is not running. Unlike `Once`, a thread that stopped
/// (fatal error or panic storm) can be started again instead of disabling rendering forever.
pub fn ensure_render_thread() {
    if RENDER_THREAD_RUNNING.load(Ordering::Acquire) {
        return;
    }
    let _spawn_guard = RENDER_THREAD_SPAWN
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    if RENDER_THREAD_RUNNING.swap(true, Ordering::AcqRel) {
        return;
    }
    if WAKE_FD.load(Ordering::Acquire) < 0 {
        let efd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if efd < 0 {
            RENDER_THREAD_RUNNING.store(false, Ordering::Release);
            log_message(
                LOG_ERROR,
                "eventfd creation failed; render thread unavailable",
            );
            return;
        }
        WAKE_FD.store(efd, Ordering::Release);
    }
    let spawned = std::thread::Builder::new()
        .name("starshell-render".to_string())
        .spawn(render_thread_main);
    if spawned.is_err() {
        RENDER_THREAD_RUNNING.store(false, Ordering::Release);
        log_message(LOG_ERROR, "render thread spawn failed");
    }
}

/// Atlas region pixels (tightly packed rows) plus the `(x, y, w, h)` rect.
pub type AtlasPayload = (Vec<u8>, (u32, u32, u32, u32));

/// GPU payload for one frame, built under the state lock and submitted without it.
pub struct FrameBuild {
    pub tab_id: u32,
    pub extent: (u32, u32),
    pub bg: Vec<CellInstance>,
    pub glyph: Vec<CellInstance>,
    pub color_glyph: Vec<CellInstance>,
    pub atlas: Option<AtlasPayload>,
    pub rgba8_atlas: Option<AtlasPayload>,
    pub images: Vec<OwnedQuad>,
    pub empty: bool,
}

impl FrameBuild {
    pub fn empty(extent: (u32, u32), tab_id: u32) -> Self {
        Self {
            tab_id,
            extent,
            bg: Vec::new(),
            glyph: Vec::new(),
            color_glyph: Vec::new(),
            atlas: None,
            rgba8_atlas: None,
            images: Vec::new(),
            empty: true,
        }
    }
}

/// Kitty image quad payload owned by the frame build.
pub struct OwnedQuad {
    pub image_id: u32,
    pub generation: u64,
    pub rect: [f32; 4],
    pub source: (u32, u32, u32, u32),
    pub pixels: Option<(u32, u32, Vec<u8>)>,
}

pub struct TabSession {
    pub id: u32,
    pub vt: VtTerminal,
    pub driver: Option<SoftPtyDriver>,
    pub dead: bool,
    /// True when this is the bundled recovery shell rather than the rootfs bash.
    pub is_recovery: bool,
    /// Set on the first user keystroke: only a pristine recovery session may be upgraded.
    pub user_input_seen: bool,
}

pub struct AppState {
    pub tabs: Vec<TabSession>,
    pub active_tab: usize,
    pub next_tab_id: u32,
    pub text: TextEngine,
    pub renderer: Option<VkRenderer>,
    pub width: u32,
    pub height: u32,
    pub font_scale: f32,
    pub cell_w_px: f32,
    pub cell_h_px: f32,
    pub baseline_y_px: f32,
    pub cursor_visible: bool,
    pub cursor_blink: bool,
    pub window_active: bool,
    pub cursor_style: u8,
    pub last_blink: Instant,
    pub pending_resize_until: Option<Instant>,
    pub force_render: bool,
    pub surface_gen: u64,
    /// False between XComponent surface destruction and the next creation; the render
    /// thread must not submit while the OHNativeWindow is gone.
    pub surface_valid: bool,
    pub known_kitty_images: HashMap<u32, (u64, u32, u32)>,
    pub last_error: Option<String>,
}

impl AppState {
    /// Updates cell metrics after a font-size change. The VT/PTY reflow is deferred
    /// (`pending_resize_until`) so a pinch gesture cannot flood the guest with TIOCSWINSZ.
    pub fn recompute_grid_metrics(&mut self) {
        let font_px = (BASE_FONT_PX * self.font_scale).clamp(18.0, 68.0);
        let metrics = self.text.measure_cell_metrics(font_px);
        self.cell_w_px = metrics.cell_w;
        self.cell_h_px = metrics.cell_h;
        self.baseline_y_px = metrics.baseline_y;
    }

    pub fn recompute_grid(&mut self) {
        self.recompute_grid_metrics();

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
                && let Err(err) = driver.resize(cols, rows)
            {
                shell_log!(LOG_ERROR, "pty resize failed: {err}");
            }
        }
    }

    pub fn pump_all_tabs(&mut self) -> bool {
        let mut has_more = false;
        let mut normalized = Vec::with_capacity(4096 + 32);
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
                let mut total_read = 0usize;
                loop {
                    if total_read >= MAX_PUMP_BYTES_PER_TAB {
                        has_more = true;
                        break;
                    }
                    match driver.read_output(&mut buf) {
                        Ok(0) => break,
                        Ok(n) => {
                            total_read += n;
                            normalized.clear();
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
                // The guest may have drained the socket while we were reading: retry queued input.
                let _ = driver.flush_pending();
            }
            if exited {
                self.tabs[idx].dead = true;
                let tab_id = self.tabs[idx].id;
                shell_log!(LOG_WARN, "session {tab_id} exited");
                notify_event(EVENT_SESSION_CHANGED, &format!("session {tab_id} exited"));
            }
        }
        has_more
    }

    pub fn reap_dead_tabs(&mut self) {
        for tab in &mut self.tabs {
            if tab.dead
                && let Some(driver) = tab.driver.as_mut()
            {
                driver.try_reap();
            }
        }
    }

    /// Builds this frame's GPU payload; the render thread submits it after dropping `STATE`.
    pub fn build_frame(&mut self, force: bool) -> Option<FrameBuild> {
        let extent = (self.width.max(1), self.height.max(1));
        let tab_id = self.tabs[self.active_tab].id;
        let tab = &mut self.tabs[self.active_tab];
        if tab.vt.needs_sync() {
            tab.vt.sync_render_state();
        }
        if !force && !tab.vt.has_dirty_rows() {
            return Some(FrameBuild::empty(extent, tab_id));
        }

        let cols = tab.vt.cols() as usize;
        let rows = tab.vt.rows() as usize;
        let w_f = self.width.max(1) as f32;
        let h_f = self.height.max(1) as f32;
        let font_px = (BASE_FONT_PX * self.font_scale).clamp(18.0, 68.0);


        let mut bg_instances = Vec::with_capacity(cols * rows + 1);
        let mut glyph_instances = Vec::with_capacity(cols * rows);
        let mut color_glyph_instances = Vec::with_capacity(64);
        let mut run_cols: Vec<usize> = Vec::new();
        for _pass in 0..2 {
            bg_instances.clear();
            glyph_instances.clear();
            color_glyph_instances.clear();
            self.text.atlas_reset_happened = false;
            for r in 0..rows {
                let mut c = 0usize;
                while c < cols {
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
                            fg: 0xFFF0E9E5,
                            bg: 0xFFF0E9E5,
                            flags: cell_flags::CURSOR,
                            _pad: 0,
                        });
                    }
                    c += 1;
                }

                // Second pass over row: shape contiguous same-style runs for ligatures & color Emoji.
                let mut run_col = 0usize;
                while run_col < cols {
                    let cell = tab.vt.cells()[r * cols + run_col];
                    if (cell.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                        run_col += 1;
                        continue;
                    }
                    let ch = char::from_u32(cell.codepoint).unwrap_or(' ');
                    if ch == ' ' || ch.is_control() {
                        run_col += 1;
                        continue;
                    }
                    let is_bold = (cell.flags & cell_flags::BOLD) != 0;
                    let is_italic = (cell.flags & cell_flags::ITALIC) != 0;
                    let fg_u32 = if (cell.flags & cell_flags::INVERSE) != 0 {
                        cell.bg.to_u32()
                    } else {
                        cell.fg.to_u32()
                    };
                    let bg_u32 = cell.bg.to_u32();

                    // Group contiguous ASCII/ligature-eligible characters with identical fg & style;
                    // wide/non-ASCII glyphs are shaped individually so cell alignment stays exact.
                    let start_col = run_col;
                    let mut run_text = String::new();
                    if ch.is_ascii() {
                        while run_col < cols {
                            let rc = tab.vt.cells()[r * cols + run_col];
                            if (rc.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                                break;
                            }
                            let rch = char::from_u32(rc.codepoint).unwrap_or(' ');
                            if !rch.is_ascii() || rch == ' ' || rch.is_control() {
                                break;
                            }
                            let r_bold = (rc.flags & cell_flags::BOLD) != 0;
                            let r_italic = (rc.flags & cell_flags::ITALIC) != 0;
                            let r_fg = if (rc.flags & cell_flags::INVERSE) != 0 {
                                rc.bg.to_u32()
                            } else {
                                rc.fg.to_u32()
                            };
                            if r_bold != is_bold || r_italic != is_italic || r_fg != fg_u32 {
                                break;
                            }
                            run_text.push(rch);
                            run_col += 1;
                        }
                    } else {
                        run_text.push(ch);
                        run_col += 1;
                    }

                    let shaped = self.text.shape_run(&run_text, font_px, is_bold, is_italic);
                    // One cell per ASCII character; a lone non-ASCII glyph is shaped on its own.
                    let run_cells = if ch.is_ascii() { run_text.len() } else { 1 };
                    snap_run_columns(&shaped, start_col, run_cells, self.cell_w_px, &mut run_cols);
                    let row_y_px = TOP_PAD_PX + (r as f32) * self.cell_h_px;
                    for (sg, &col) in shaped.iter().zip(run_cols.iter()) {
                        // Glyph x comes from its integer column, never from the fractional
                        // shaped offset: shaping advances by the font advance (20.4px) while
                        // cells are integral (20px), so accumulating offsets drifts off grid.
                        let gx_px =
                            SIDE_PAD_PX + (col as f32) * self.cell_w_px + sg.glyph.left as f32;
                        let gy_px =
                            row_y_px + self.baseline_y_px - sg.glyph.top as f32 - sg.y_offset_px;
                        let inst = CellInstance {
                            rect: [
                                -1.0 + (gx_px / w_f) * 2.0,
                                -1.0 + (gy_px / h_f) * 2.0,
                                (sg.glyph.width as f32 / w_f) * 2.0,
                                (sg.glyph.height as f32 / h_f) * 2.0,
                            ],
                            uv: [
                                sg.glyph.uv.u0,
                                sg.glyph.uv.v0,
                                sg.glyph.uv.u1,
                                sg.glyph.uv.v1,
                            ],
                            fg: fg_u32,
                            bg: bg_u32,
                            flags: cell.flags,
                            _pad: 0,
                        };
                        if sg.glyph.is_color {
                            color_glyph_instances.push(inst);
                        } else {
                            glyph_instances.push(inst);
                        }
                    }
                }
            }
            if !self.text.atlas_reset_happened {
                break;
            }
        }

        let placements = tab.vt.image_placements();
        if placements.is_empty() {
            self.known_kitty_images.clear();
        } else {
            let active_ids: HashSet<u32> = placements.iter().map(|p| p.image_id).collect();
            self.known_kitty_images.retain(|id, _| active_ids.contains(id));
        }
        let mut images: Vec<OwnedQuad> = Vec::with_capacity(placements.len());
        for p in &placements {
            if images
                .iter()
                .any(|q| q.image_id == p.image_id && q.generation == p.generation)
            {
                continue;
            }
            let already_uploaded = self
                .known_kitty_images
                .get(&p.image_id)
                .is_some_and(|&(img_gen, _, _)| img_gen == p.generation);
            let pixels = if already_uploaded {
                None
            } else {
                tab.vt.kitty_image_rgba(p.image_id).map(|px| {
                    self.known_kitty_images
                        .insert(p.image_id, (p.generation, px.width, px.height));
                    (px.width, px.height, px.rgba)
                })
            };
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

        let pack_atlas = |dirty: Option<term_text::AtlasDirty<'_>>, size: u32, bpp: u32| {
            dirty.map(|(pixels, (rx, ry, rw, rh))| {
                let (rx, ry) = (rx.min(size.saturating_sub(1)), ry.min(size.saturating_sub(1)));
                let rw = rw.min(size - rx).max(1);
                let rh = rh.min(size - ry).max(1);
                let row_bytes = (rw * bpp) as usize;
                let mut region = Vec::with_capacity(row_bytes * rh as usize);
                for row in 0..rh {
                    let start = (((ry + row) * size + rx) * bpp) as usize;
                    let end = start + row_bytes;
                    region.extend_from_slice(&pixels[start..end.min(pixels.len())]);
                }
                (region, (rx, ry, rw, rh))
            })
        };
        let atlas = pack_atlas(self.text.dirty_atlas(), self.text.atlas_size(), 1);
        let rgba8_atlas = pack_atlas(
            self.text.dirty_rgba8_atlas(),
            self.text.rgba8_atlas_size(),
            4,
        );

        Some(FrameBuild {
            tab_id,
            extent,
            bg: bg_instances,
            glyph: glyph_instances,
            color_glyph: color_glyph_instances,
            atlas,
            rgba8_atlas,
            images,
            empty: false,
        })
    }

    pub fn apply_frame_result(&mut self, rendered: bool, tab_id: u32) {
        if rendered {
            self.text.mark_atlas_uploaded();
            self.text.mark_rgba8_atlas_uploaded();
            // Clear by id, not by current active tab: the user may switch tabs mid-submit.
            if let Some(tab) = self.tabs.iter_mut().find(|tab| tab.id == tab_id) {
                tab.vt.clear_dirty_rows();
            }
        }
    }
}

/// Fills `cols` with the integer grid column of each shaped glyph of a run that starts at
/// `start_col` and spans `run_cells` cells.
///
/// Shaping advances by the font's raw advance (e.g. 20.4px) while cells are integral (20px).
/// Deriving a glyph's x from its absolute shaped offset therefore accumulates that difference
/// until a glyph rounds into the next cell mid-run and leaves a ghost space (`ba se-files`).
/// Quantizing only the advance between consecutive glyphs — one cell per glyph, N cells for an
/// N-character ligature — and deriving x from the integer column keeps any length of run on
/// the grid.
fn snap_run_columns(
    shaped: &[ShapedGlyph],
    start_col: usize,
    run_cells: usize,
    cell_w_px: f32,
    cols: &mut Vec<usize>,
) {
    cols.clear();
    cols.reserve(shaped.len());
    let last_col = start_col.saturating_add(run_cells.saturating_sub(1));
    let mut col = start_col;
    let mut prev_x = 0.0_f32;
    for (idx, sg) in shaped.iter().enumerate() {
        if idx > 0 {
            let cells = ((sg.x_px - prev_x) / cell_w_px).round();
            let cells = if cells.is_finite() && cells > 0.0 {
                cells as usize
            } else {
                0
            };
            col = col.saturating_add(cells).min(last_col);
        }
        prev_x = sg.x_px;
        cols.push(col);
    }
}

pub fn finish_mutation(state: &mut AppState, force: bool) -> bool {
    state.force_render |= force;
    state.renderer.is_some()
}

fn submit_frame(
    renderer: &mut VkRenderer,
    frame: &FrameBuild,
    allow_resize: bool,
) -> std::result::Result<bool, VkError> {
    if frame.empty {
        return Ok(false);
    }
    if allow_resize && renderer.extent() != frame.extent {
        renderer.resize(frame.extent.0, frame.extent.1)?;
    }
    renderer.mark_dirty();
    let atlas = frame
        .atlas
        .as_ref()
        .map(|(pixels, rect)| (pixels.as_slice(), *rect));
    let rgba8_atlas = frame
        .rgba8_atlas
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
    renderer.render_if_dirty_full(
        &frame.bg,
        &frame.glyph,
        &frame.color_glyph,
        atlas,
        rgba8_atlas,
        &quads,
    )
}

/// Sole owner of Vulkan submission/presentation: UI threads only mutate state and wake this loop.
fn render_thread_main() {
    RENDER_THREAD_RUNNING.store(true, Ordering::Release);
    let mut consecutive_panics = 0u32;
    loop {
        match std::panic::catch_unwind(std::panic::AssertUnwindSafe(render_iteration)) {
            Ok(true) => consecutive_panics = 0,
            Ok(false) => break,
            Err(payload) => {
                consecutive_panics += 1;
                let detail = panic_detail(payload.as_ref());
                shell_log!(
                    LOG_ERROR,
                    "render iteration panicked ({consecutive_panics}/5): {detail}"
                );
                notify_event(
                    EVENT_RENDER_ERROR,
                    &format!("render frame failed and recovered: {detail}"),
                );
                recover_after_panic();
                if consecutive_panics >= 5 {
                    shell_log!(LOG_ERROR, "render thread stopping after repeated panics");
                    break;
                }
                std::thread::sleep(Duration::from_millis(100 * u64::from(consecutive_panics)));
            }
        }
    }
    RENDER_THREAD_RUNNING.store(false, Ordering::Release);
}

fn panic_detail(payload: &(dyn std::any::Any + Send)) -> String {
    if let Some(message) = payload.downcast_ref::<&str>() {
        (*message).to_string()
    } else if let Some(message) = payload.downcast_ref::<String>() {
        message.clone()
    } else {
        "unknown panic".to_string()
    }
}

/// The state lock recovers from poisoning; a failed frame must not silently freeze the UI.
fn recover_after_panic() {
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        state.known_kitty_images.clear();
        state.force_render = true;
        state.last_error = Some("render thread recovered from a panic".to_string());
    }
}

/// One poll + frame iteration. Returns `false` when the render thread must stop.
fn render_iteration() -> bool {
        let (mut fds, timeout_ms) = {
            let Ok(guard) = STATE.lock() else {
                log_message(LOG_ERROR, "terminal state lock is unavailable");
                return false;
            };
            let Some(state) = guard.as_ref() else {
                drop(guard);
                std::thread::sleep(Duration::from_millis(50));
                return true;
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
                if let Some(driver) = tab.driver.as_ref()
                    && let Some(fd) = driver.raw_fd()
                {
                    let mut events = libc::POLLIN;
                    if driver.has_pending_input() {
                        events |= libc::POLLOUT;
                    }
                    fds.push(libc::pollfd {
                        fd,
                        events,
                        revents: 0,
                    });
                }
            }
            let mut timeout = if state.cursor_blink && state.window_active {
                let elapsed = state.last_blink.elapsed().as_millis() as i32;
                (530 - elapsed).max(1)
            } else {
                -1
            };
            if let Some(deadline) = state.pending_resize_until {
                let rem = deadline
                    .saturating_duration_since(Instant::now())
                    .as_millis()
                    .max(1) as i32;
                timeout = if timeout < 0 { rem } else { timeout.min(rem) };
            }
            (fds, timeout)
        };

        let rc = unsafe { libc::poll(fds.as_mut_ptr(), fds.len() as libc::nfds_t, timeout_ms) };
        if rc < 0 {
            let err = std::io::Error::last_os_error();
            if err.kind() == std::io::ErrorKind::Interrupted {
                return true;
            }
            shell_log!(LOG_ERROR, "render poll failed: {err}");
            std::thread::sleep(Duration::from_millis(20));
            return true;
        }
        if rc > 0 && (fds[0].revents & libc::POLLIN) != 0 {
            let mut buf = 0u64;
            unsafe { libc::read(fds[0].fd, (&mut buf as *mut u64).cast(), 8) };
        }

        let _flight_guard = RenderFlightGuard::enter();
        let (frame, renderer, allow_resize, captured_gen, more_pty) = {
            let Ok(mut guard) = STATE.lock() else {
                log_message(LOG_ERROR, "terminal state lock is unavailable");
                return false;
            };
            let Some(state) = guard.as_mut() else {
                drop(guard);
                return true;
            };
            let more_pty = state.pump_all_tabs();
            for tab in state.tabs.iter_mut() {
                if tab.dead {
                    continue;
                }
                if let Some(driver) = tab.driver.as_mut() {
                    let _ = driver.flush_pending();
                }
            }
            let mut force = std::mem::take(&mut state.force_render);
            if let Some(deadline) = state.pending_resize_until
                && Instant::now() >= deadline
            {
                state.pending_resize_until = None;
                state.recompute_grid();
                force = true;
            }
            if state.cursor_blink
                && state.window_active
                && state.last_blink.elapsed().as_millis() >= 530
            {
                state.cursor_visible = !state.cursor_visible;
                state.last_blink = Instant::now();
                force = true;
            }
            let allow_resize = state.pending_resize_until.is_none();
            let captured_gen = state.surface_gen;
            // Never submit against a destroyed surface: keep the renderer parked in the
            // state until a new surface is created (it is replaced there).
            let renderer = if state.surface_valid {
                state.renderer.take()
            } else {
                None
            };
            let frame = if renderer.is_some() {
                state.build_frame(force)
            } else {
                None
            };
            (frame, renderer, allow_resize, captured_gen, more_pty)
        };

        match (renderer, frame) {
            (Some(mut renderer), Some(frame)) => {
                let result = submit_frame(&mut renderer, &frame, allow_resize);
                let mut need_retry = false;
                let Ok(mut guard) = STATE.lock() else {
                    log_message(LOG_ERROR, "terminal state lock is unavailable");
                    return false;
                };
                if let Some(state) = guard.as_mut() {
                    if state.surface_gen == captured_gen {
                        state.renderer = Some(renderer);
                        match result {
                            Ok(rendered) => {
                                state.apply_frame_result(rendered, frame.tab_id);
                                if !rendered && !frame.empty {
                                    state.force_render = true;
                                    need_retry = true;
                                }
                            }
                            Err(err) => {
                                state.known_kitty_images.clear();
                                let message = format!("renderer submit failed: {err}");
                                shell_log!(LOG_ERROR, "{message}");
                                notify_event(EVENT_RENDER_ERROR, &message);
                                state.last_error = Some(message);
                            }
                        }
                    } else {
                        drop(renderer);
                    }
                    state.reap_dead_tabs();
                } else {
                    drop(renderer);
                }
                drop(guard);
                drop(_flight_guard);
                if need_retry || more_pty {
                    wake_render_thread();
                }
            }
            (renderer, _) => {
                if let Ok(mut guard) = STATE.lock()
                    && let Some(state) = guard.as_mut()
                {
                    if let Some(renderer) = renderer {
                        if state.surface_gen == captured_gen {
                            state.renderer = Some(renderer);
                        } else {
                            drop(renderer);
                        }
                    }
                    state.reap_dead_tabs();
                }
                drop(_flight_guard);
                if more_pty {
                    wake_render_thread();
                }
            }
        }
    true
}

#[cfg(test)]
mod tests {
    use super::*;
    use term_text::{AtlasUv, CachedGlyph};

    /// Synthetic shaped run; `cluster_cells[i]` is the cell span of glyph `i`.
    fn shaped_run(advance_px: f32, cluster_cells: &[u32]) -> Vec<ShapedGlyph> {
        let mut x_px = 0.0;
        let mut glyphs = Vec::with_capacity(cluster_cells.len());
        for &cells in cluster_cells {
            glyphs.push(ShapedGlyph {
                x_px,
                y_offset_px: 0.0,
                glyph: CachedGlyph {
                    uv: AtlasUv {
                        u0: 0.0,
                        v0: 0.0,
                        u1: 0.0,
                        v1: 0.0,
                    },
                    left: 1,
                    top: 2,
                    width: 8,
                    height: 8,
                    is_color: false,
                },
            });
            x_px += advance_px * cells as f32;
        }
        glyphs
    }

    #[test]
    fn long_run_never_skips_a_cell() {
        // Real metrics at font scale 1: cell 20px, font advance 20.4px. Rounding absolute
        // offsets put glyph 25 (25 * 20.4px) on column 26 instead of 25, opening a ghost space.
        let glyphs = shaped_run(20.4, &[1; 300]);
        let mut cols = Vec::new();
        snap_run_columns(&glyphs, 7, 300, 20.0, &mut cols);
        assert_eq!(cols.len(), 300);
        for (idx, &col) in cols.iter().enumerate() {
            assert_eq!(col, 7 + idx, "glyph {idx} jumped to column {col}");
        }
    }

    #[test]
    fn ligature_occupies_its_character_cells() {
        // "a", "->" (one ligature glyph over two cells) and "b" over four cells.
        let glyphs = shaped_run(20.4, &[1, 2, 1]);
        let mut cols = Vec::new();
        snap_run_columns(&glyphs, 3, 4, 20.0, &mut cols);
        assert_eq!(cols, [3, 4, 6]);
    }

    #[test]
    fn run_never_leaves_its_cells() {
        // Degenerate shaping cannot push a glyph past the run's last cell.
        let glyphs = shaped_run(41.0, &[1; 4]);
        let mut cols = Vec::new();
        snap_run_columns(&glyphs, 5, 4, 20.0, &mut cols);
        assert_eq!(cols, [5, 7, 8, 8]);
    }
}
