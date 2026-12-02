//! Dedicated Vulkan render loop, `eventfd` + `poll` multiplexer, and `FrameBuild` staging.

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

use term_render_vk::{CellInstance, KittyDrawQuad, VkError, VkRenderer};
use term_transport::SessionDriver;
use term_vt::VtTerminal;

use crate::render_engine::{BuildOutcome, FramePlan, RenderEngine, cursor_key, layout_key};

use crate::{
    BASE_FONT_PX, EVENT_RENDER_ERROR, EVENT_SESSION_CHANGED, LOG_ERROR, LOG_INFO, LOG_WARN,
    SIDE_PAD_PX, STATE, TOP_PAD_PX, log_message, notify_event, shell_log,
};

static WAKE_FD: AtomicI32 = AtomicI32::new(-1);
static RENDER_THREAD_RUNNING: AtomicBool = AtomicBool::new(false);
static RENDER_THREAD_SPAWN: Mutex<()> = Mutex::new(());
static RENDER_FLIGHT: (Mutex<bool>, Condvar) = (Mutex::new(false), Condvar::new());
static NO_SESSIONS_LOGGED: AtomicBool = AtomicBool::new(false);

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

/// Blocks until the render thread leaves its in-flight section.
///
/// The in-flight section only contains bounded Vulkan calls (all device waits are
/// bounded) and is abandoned through the flight guard even on panic, so waiting
/// without a timeout is safe. It is also mandatory before destroying the surface:
/// returning while a frame could still be in flight would leave the `VkSurfaceKHR`
/// bound to a destroyed `OHNativeWindow` dangling.
pub fn wait_render_flight_idle() {
    let mut in_flight = RENDER_FLIGHT
        .0
        .lock()
        .unwrap_or_else(|poisoned| poisoned.into_inner());
    while *in_flight {
        in_flight = RENDER_FLIGHT
            .1
            .wait(in_flight)
            .unwrap_or_else(|poisoned| poisoned.into_inner());
    }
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
    pub driver: Option<Box<dyn SessionDriver>>,
    pub dead: bool,
    pub prev_cr: bool,
}

pub struct AppState {
    pub tabs: Vec<TabSession>,
    /// Session drivers whose tab was closed by the UI thread. The render thread
    /// may still be blocked in `poll()` on their fds, so only it may drop them,
    /// and only after `poll()` returned.
    pub retired_drivers: Vec<Box<dyn SessionDriver>>,
    pub active_tab: usize,
    pub next_tab_id: u32,
    pub renderer: Option<VkRenderer>,
    /// Font metrics were requested while the TextEngine was not available; the
    /// render thread owns the engine and applies the new grid on its next turn.
    pub metrics_dirty: bool,
    /// Ask the render-thread TextEngine to drop its glyph atlases (font size changed).
    pub reset_atlas_requested: bool,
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
    /// Debounce for window size changes: recompute metrics once
    /// the user stops dragging.  Font zoom does not use this gate: the grid must
    /// track the font immediately, only the PTY winsize notification is debounced.
    pub pending_resize_until: Option<Instant>,
    /// Deadline for the debounced PTY winsize update after a font-zoom burst.
    pub pty_resize_deadline: Option<Instant>,
    /// PTY winsize update is waiting for `pty_resize_deadline`.
    pub pty_resize_dirty: bool,
    pub force_render: bool,
    pub surface_gen: u64,
    /// False between XComponent surface destruction and the next creation; the render
    /// thread must not submit while the OHNativeWindow is gone.
    pub surface_valid: bool,
    pub known_kitty_images: HashMap<u32, (u64, u32, u32)>,
    pub last_error: Option<String>,
    pub pump_buf: Vec<u8>,
    pub pump_norm: Vec<u8>,
}

impl AppState {
    /// Requests a grid recompute; the render thread owns the TextEngine and applies
    /// the metrics on its next iteration.
    pub fn recompute_grid(&mut self) {
        self.metrics_dirty = true;
        self.force_render = true;
    }

    /// Applies font metrics measured by the render-thread TextEngine and reflows the
    /// active VT/PTY. Called under `STATE` from the render thread only.
    pub fn apply_grid_metrics(&mut self, cell_w_px: f32, cell_h_px: f32, baseline_y_px: f32) {
        self.cell_w_px = cell_w_px;
        self.cell_h_px = cell_h_px;
        self.baseline_y_px = baseline_y_px;
        let usable_w = (self.width as f32 - SIDE_PAD_PX * 2.0).max(self.cell_w_px);
        let usable_h = (self.height as f32 - TOP_PAD_PX - 16.0).max(self.cell_h_px);
        let cols = (usable_w / self.cell_w_px).floor().clamp(20.0, 240.0) as u16;
        let rows = (usable_h / self.cell_h_px).floor().clamp(8.0, 120.0) as u16;
        let defer_pty = self.pty_resize_dirty;
        let Some(tab) = self.tabs.get_mut(self.active_tab) else {
            // Reset flow: no session to reflow, keep the frame loop alive.
            self.force_render = true;
            return;
        };
        if cols != tab.vt.cols() || rows != tab.vt.rows() {
            if let Err(err) =
                tab.vt
                    .resize(cols, rows, self.cell_w_px as u32, self.cell_h_px as u32)
            {
                shell_log!(LOG_ERROR, "vt resize failed: {err}");
            }
            if let Some(driver) = tab.driver.as_mut() {
                if defer_pty {
                    // Keep the guest SIGWINCH to one notification after the zoom
                    // burst; the local VT already reflowed above.
                    self.pty_resize_dirty = true;
                } else if let Err(err) = driver.resize(cols, rows) {
                    shell_log!(LOG_ERROR, "pty resize failed: {err}");
                }
            }
        }
        self.force_render = true;
    }

    /// Sends the debounced PTY winsize notification after a font-zoom burst.
    pub fn flush_pending_pty_resize(&mut self) {
        if !self.pty_resize_dirty {
            return;
        }
        self.pty_resize_dirty = false;
        let Some(tab) = self.tabs.get_mut(self.active_tab) else {
            return;
        };
        let (cols, rows) = (tab.vt.cols(), tab.vt.rows());
        if let Some(driver) = tab.driver.as_mut()
            && let Err(err) = driver.resize(cols, rows)
        {
            shell_log!(LOG_ERROR, "pty resize failed: {err}");
        }
    }

    pub fn pump_all_tabs(&mut self) -> bool {
        let mut has_more = false;
        if self.pump_buf.len() < 65536 {
            self.pump_buf.resize(65536, 0);
        }
        let buf = &mut self.pump_buf;
        let normalized = &mut self.pump_norm;
        for idx in 0..self.tabs.len() {
            if self.tabs[idx].dead {
                continue;
            }
            let tab = &mut self.tabs[idx];
            let mut exited = false;
            if let Some(driver) = tab.driver.as_mut() {
                let vt = &mut tab.vt;
                let mut total_read = 0usize;
                loop {
                    if total_read >= MAX_PUMP_BYTES_PER_TAB {
                        has_more = true;
                        break;
                    }
                    match driver.read_output(buf) {
                        Ok(0) => break,
                        Ok(n) => {
                            total_read += n;
                            let chunk = &buf[..n];
                            // Fast path: when there is no bare '\n', feed VT zero-copy.
                            let mut pos = 0usize;
                            let mut need_norm = false;
                            while let Some(rel) = chunk[pos..].iter().position(|&b| b == b'\n') {
                                let nl = pos + rel;
                                let preceded_by_cr = if nl > 0 { chunk[nl - 1] == b'\r' } else { tab.prev_cr };
                                if !preceded_by_cr {
                                    need_norm = true;
                                    break;
                                }
                                pos = nl + 1;
                            }
                            if !need_norm {
                                vt.write_bytes(chunk);
                                tab.prev_cr = chunk[n - 1] == b'\r';
                            } else {
                                normalized.clear();
                                let mut cur = 0usize;
                                while let Some(rel) = chunk[cur..].iter().position(|&b| b == b'\n') {
                                    let nl = cur + rel;
                                    let preceded_by_cr = if nl > 0 { chunk[nl - 1] == b'\r' } else { tab.prev_cr };
                                    normalized.extend_from_slice(&chunk[cur..nl]);
                                    if !preceded_by_cr {
                                        normalized.push(b'\r');
                                    }
                                    normalized.push(b'\n');
                                    cur = nl + 1;
                                }
                                if cur < n {
                                    normalized.extend_from_slice(&chunk[cur..n]);
                                }
                                tab.prev_cr = chunk[n - 1] == b'\r';
                                vt.write_bytes(&normalized);
                            }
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

    pub fn apply_frame_result(&mut self, rendered: bool, tab_id: u32) {
        if rendered {
            // Clear by id, not by current active tab: the user may switch tabs mid-submit.
            if let Some(tab) = self.tabs.iter_mut().find(|tab| tab.id == tab_id) {
                tab.vt.clear_dirty_rows();
            }
        }
    }
}

/// Snapshots the active terminal under STATE without touching TextEngine.
fn capture_frame_plan(state: &mut AppState, engine: &mut RenderEngine, force: bool) -> FramePlan {
    if state.tabs.is_empty() {
        // The reset flow intentionally runs with zero sessions for a while.
        if !NO_SESSIONS_LOGGED.swap(true, Ordering::Relaxed) {
            shell_log!(LOG_INFO, "capture_frame_plan: no sessions yet");
        }
        return FramePlan {
            tab_id: 0,
            extent: (state.width.max(1), state.height.max(1)),
            width: state.width,
            height: state.height,
            cell_w_px: state.cell_w_px,
            cell_h_px: state.cell_h_px,
            baseline_y_px: state.baseline_y_px,
            font_px: BASE_FONT_PX,
            cols: 1,
            rows: 1,
            dirty_cells: vec![term_vt::VtCell::default()],
            revisions: vec![0],
            dirty_rows: Vec::new(),
            cursor_pos: None,
            cursor_cell: None,
            cursor_visible: false,
            cursor_style: 0,
            images: Vec::new(),
            want_frame: false,
        };
    }
    NO_SESSIONS_LOGGED.store(false, Ordering::Relaxed);
    let idx = state.active_tab.min(state.tabs.len().saturating_sub(1));
    let width = state.width;
    let height = state.height;
    let extent = (width.max(1), height.max(1));
    let cell_w_px = state.cell_w_px;
    let cell_h_px = state.cell_h_px;
    let baseline_y_px = state.baseline_y_px;
    let font_px = (BASE_FONT_PX * state.font_scale).clamp(18.0, 68.0);
    let cursor_visible = state.cursor_visible;
    let cursor_style = state.cursor_style;
    {
        let tab = &mut state.tabs[idx];
        if tab.vt.needs_sync() {
            tab.vt.sync_render_state();
        }
    }
    let tab = &state.tabs[idx];
    let cols = tab.vt.cols() as usize;
    let rows = tab.vt.rows() as usize;
    let tab_id = tab.id;
    let key = layout_key(crate::render_engine::LayoutKeyInput {
        width,
        height,
        cell_w_px,
        cell_h_px,
        baseline_y_px,
        font_px,
        cols: cols as u16,
        rows: rows as u16,
        tab_id,
    });
    let layout_changed = engine.ensure_layout(key, rows);
    let full = layout_changed || engine.take_force_full();
    let mut revisions = tab.vt.row_revisions().to_vec();
    if revisions.len() != rows {
        shell_log!(
            LOG_WARN,
            "capture_frame_plan: revisions={} rows={} (resized)",
            revisions.len(),
            rows
        );
        revisions.resize(rows, 0);
    }
    let dirty_rows: Vec<usize> = if full {
        (0..rows).collect()
    } else {
        revisions
            .iter()
            .enumerate()
            .filter_map(|(row, &rev)| (!engine.row_is_cached(row, rev)).then_some(row))
            .collect()
    };
    let cursor_pos = tab.vt.cursor_cell().map(|(c, r)| (c as usize, r as usize));
    let cursor_cell = cursor_pos.and_then(|(col, row)| {
        (row < rows && col < cols)
            .then(|| tab.vt.cells().get(row * cols + col).copied())
            .flatten()
    });
    let ckey = cursor_key(cursor_pos, cursor_cell, cursor_visible, cursor_style);
    let cursor_changed = engine.cursor_key() != Some(ckey);
    engine.set_cursor_key(ckey);

    let placements = tab.vt.image_placements();
    let images_present = !placements.is_empty();
    let images_changed = images_present != engine.images_present();
    engine.set_images_present(images_present);
    let want_frame = force
        || full
        || !dirty_rows.is_empty()
        || cursor_changed
        || images_changed
        || images_present;
    if !want_frame {
        return FramePlan {
            tab_id,
            extent,
            width,
            height,
            cell_w_px,
            cell_h_px,
            baseline_y_px,
            font_px,
            cols,
            rows,
            dirty_cells: Vec::new(),
            revisions,
            dirty_rows: Vec::new(),
            cursor_pos,
            cursor_cell,
            cursor_visible,
            cursor_style,
            images: Vec::new(),
            want_frame: false,
        };
    }

    let mut images: Vec<OwnedQuad> = Vec::with_capacity(placements.len());
    for p in &placements {
        if images
            .iter()
            .any(|q| q.image_id == p.image_id && q.generation == p.generation)
        {
            continue;
        }
        let already_uploaded = state
            .known_kitty_images
            .get(&p.image_id)
            .is_some_and(|&(img_gen, _, _)| img_gen == p.generation);
        let pixels = if already_uploaded {
            None
        } else {
            tab.vt.kitty_image_rgba(p.image_id).map(|px| {
                state
                    .known_kitty_images
                    .insert(p.image_id, (p.generation, px.width, px.height));
                (px.width, px.height, px.rgba)
            })
        };
        let x_px = SIDE_PAD_PX + (p.viewport_col as f32) * cell_w_px + p.cell_offset_x as f32;
        let y_px = TOP_PAD_PX + (p.viewport_row as f32) * cell_h_px + p.cell_offset_y as f32;
        images.push(OwnedQuad {
            image_id: p.image_id,
            generation: p.generation,
            rect: [
                -1.0 + (x_px / width.max(1) as f32) * 2.0,
                -1.0 + (y_px / height.max(1) as f32) * 2.0,
                (p.pixel_width as f32 / width.max(1) as f32) * 2.0,
                (p.pixel_height as f32 / height.max(1) as f32) * 2.0,
            ],
            source: (p.source_x, p.source_y, p.source_width, p.source_height),
            pixels,
        });
    }

    FramePlan {
        tab_id,
        extent,
        width,
        height,
        cell_w_px,
        cell_h_px,
        baseline_y_px,
        font_px,
        cols,
        rows,
        dirty_cells: {
            let all_cells = tab.vt.cells();
            let mut dirty_cells = Vec::with_capacity(dirty_rows.len() * cols);
            for &row in &dirty_rows {
                let start = row * cols;
                let end = start + cols;
                if let Some(slice) = all_cells.get(start..end) {
                    dirty_cells.extend_from_slice(slice);
                } else {
                    dirty_cells.resize(dirty_cells.len() + cols, term_vt::VtCell::default());
                }
            }
            dirty_cells
        },
        revisions,
        dirty_rows,
        cursor_pos,
        cursor_cell,
        cursor_visible,
        cursor_style,
        images,
        want_frame: true,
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
        let started = Instant::now();
        renderer.resize(frame.extent.0, frame.extent.1)?;
        let elapsed = started.elapsed().as_millis();
        if elapsed >= 8 {
            shell_log!(
                LOG_INFO,
                "swapchain resize {}x{} took {} ms",
                frame.extent.0,
                frame.extent.1,
                elapsed
            );
        }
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
        let sw = if sw == 0 {
            tex_w.saturating_sub(sx)
        } else {
            sw
        };
        let sh = if sh == 0 {
            tex_h.saturating_sub(sy)
        } else {
            sh
        };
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

/// Keeps a `VkRenderer` that was temporarily taken out of `AppState` owned by the
/// render thread while a frame is built and submitted.
///
/// Iteration panics are caught and the loop retries, so the renderer must survive
/// unwinding: dropping it would destroy every Vulkan object and leave the bridge
/// permanently without a renderer. The guard returns it to `AppState` instead (or
/// destroys it when the surface generation moved on).
struct RendererGuard {
    renderer: Option<VkRenderer>,
    captured_gen: u64,
}

impl RendererGuard {
    fn new(renderer: Option<VkRenderer>, captured_gen: u64) -> Self {
        Self {
            renderer,
            captured_gen,
        }
    }

    fn get_mut(&mut self) -> Option<&mut VkRenderer> {
        self.renderer.as_mut()
    }

    /// Returns the renderer after a successful iteration. `None` means it was
    /// moved back into `AppState`; `Some` means the surface changed and the caller
    /// must drop it outside the state lock (its destructor waits for the device).
    fn restore_into(&mut self, state: &mut AppState, same_surface: bool) -> Option<VkRenderer> {
        let renderer = self.renderer.take()?;
        if same_surface {
            state.renderer = Some(renderer);
            None
        } else {
            Some(renderer)
        }
    }
}

impl Drop for RendererGuard {
    fn drop(&mut self) {
        let Some(renderer) = self.renderer.take() else {
            return;
        };
        let mut renderer = Some(renderer);
        if let Ok(mut guard) = STATE.lock()
            && let Some(state) = guard.as_mut()
            && state.surface_gen == self.captured_gen
            && state.renderer.is_none()
        {
            state.renderer = renderer.take();
            state.force_render = true;
        }
        // The surface was destroyed or replaced while the frame was in flight:
        // drop the renderer here so its VkSurfaceKHR cannot outlive the window.
        drop(renderer);
    }
}

/// Hands drivers of closed sessions to the render thread, which only drops them
/// after leaving `poll()`. Closing an fd on another thread while the kernel still
/// watches it in `poll()` is a data race on the fd table.
///
/// When the render thread is not running nobody polls those fds, so they are
/// reaped immediately.
pub fn retire_sessions(drivers: Vec<Box<dyn SessionDriver>>) {
    if drivers.is_empty() {
        return;
    }
    let mut to_reap = drivers;
    let mut queued = false;
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        state.retired_drivers.append(&mut to_reap);
        queued = true;
    }
    if !queued {
        crate::reap_drivers_detached(to_reap);
        return;
    }
    wake_render_thread();
    if RENDER_THREAD_RUNNING.load(Ordering::Acquire) {
        return;
    }
    // A retirement racing with render-thread shutdown queues before the final
    // drain, or observes `false` here and reaps itself.
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        to_reap = std::mem::take(&mut state.retired_drivers);
    }
    crate::reap_drivers_detached(to_reap);
}

/// Takes the drivers retired by the UI thread; the render thread calls this only
/// after `poll()` returned, when the kernel no longer holds their fds.
fn drain_retired_drivers() -> Vec<Box<dyn SessionDriver>> {
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        return std::mem::take(&mut state.retired_drivers);
    }
    Vec::new()
}

/// Sole owner of Vulkan submission/presentation: UI threads only mutate state and wake this loop.
fn render_thread_main() {
    RENDER_THREAD_RUNNING.store(true, Ordering::Release);
    let mut consecutive_panics = 0u32;
    let mut engine = RenderEngine::new();
    loop {
        match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
            render_iteration(&mut engine)
        })) {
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
                engine.invalidate_all();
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
    // Close sessions retired while the thread was shutting down: with the flag
    // cleared, a later retirement reaps itself in `retire_sessions`.
    crate::reap_drivers_detached(drain_retired_drivers());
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

/// One poll + frame iteration. Returns false when the render thread must stop.
fn render_iteration(engine: &mut RenderEngine) -> bool {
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
        for deadline in [state.pending_resize_until, state.pty_resize_deadline]
            .into_iter()
            .flatten()
        {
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

    // Sessions retired by the UI thread are closed here, after this iteration left
    // `poll()`: the kernel can no longer be waiting on their fds. Reaping happens
    // on a detached thread because shutting a guest down may block in waitpid.
    crate::reap_drivers_detached(drain_retired_drivers());

    let _flight_guard = RenderFlightGuard::enter();
    // Phase 1 (short STATE lock): pump I/O, timers, metrics request, renderer.
    let allow_resize;
    let (renderer, captured_gen, more_pty, force, need_metrics, reset_atlas, grid, resize_pending) = {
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
        let now = Instant::now();
        let mut force = std::mem::take(&mut state.force_render);
        if let Some(deadline) = state.pty_resize_deadline
            && now >= deadline
        {
            state.pty_resize_deadline = None;
            state.flush_pending_pty_resize();
            force = true;
        }
        if let Some(deadline) = state.pending_resize_until
            && now >= deadline
        {
            state.pending_resize_until = None;
            state.metrics_dirty = true;
            force = true;
        }
        let need_metrics = state.metrics_dirty;
        if need_metrics {
            state.metrics_dirty = false;
            force = true;
        }
        let reset_atlas = std::mem::take(&mut state.reset_atlas_requested);
        if state.cursor_blink
            && state.window_active
            && state.last_blink.elapsed().as_millis() >= 530
        {
            state.cursor_visible = !state.cursor_visible;
            state.last_blink = Instant::now();
            force = true;
        }
        allow_resize = !state.metrics_dirty && state.pending_resize_until.is_none();
        let resize_pending = state.pending_resize_until.is_some();
        let captured_gen = state.surface_gen;
        let grid = (state.width, state.height, state.font_scale);
        // While a window resize is still settling, keep the last presented frame
        // on screen instead of resizing the swapchain for in-between surface sizes.
        // The settle iteration below resizes it once and draws the final frame.
        let renderer = if state.surface_valid && !resize_pending {
            state.renderer.take()
        } else {
            None
        };
        (
            renderer,
            captured_gen,
            more_pty,
            force,
            need_metrics,
            reset_atlas,
            grid,
            resize_pending,
        )
    };

    // Owns the temporarily extracted renderer: on a caught panic it goes back to
    // `AppState` instead of being destroyed with the unwinding frame.
    let mut renderer_guard = RendererGuard::new(renderer, captured_gen);

    if resize_pending {
        if let Ok(mut guard) = STATE.lock()
            && let Some(state) = guard.as_mut()
        {
            state.force_render = true;
            if reset_atlas {
                state.reset_atlas_requested = true;
            }
        }
        return true;
    }

    if reset_atlas {
        engine.reset_atlas();
    }
    if need_metrics {
        let font_px = (BASE_FONT_PX * grid.2).clamp(18.0, 68.0);
        let metrics = engine.measure_cell_metrics(font_px);
        if let Ok(mut guard) = STATE.lock()
            && let Some(state) = guard.as_mut()
        {
            state.apply_grid_metrics(metrics.cell_w, metrics.cell_h, metrics.baseline_y);
        }
    }

    let mut frame: Option<FrameBuild> = None;
    if renderer_guard.get_mut().is_some() {
        for attempt in 0..3 {
            let plan = {
                let Ok(mut guard) = STATE.lock() else {
                    log_message(LOG_ERROR, "terminal state lock is unavailable");
                    return false;
                };
                let Some(state) = guard.as_mut() else {
                    drop(guard);
                    return true;
                };
                capture_frame_plan(state, engine, force)
            };
            match engine.build(plan) {
                BuildOutcome::Frame(built) => {
                    frame = Some(built);
                    break;
                }
                BuildOutcome::AtlasReset => {
                    engine.invalidate_all();
                    if attempt == 2 {
                        break;
                    }
                }
            }
        }
    }

    let mut result: Option<std::result::Result<bool, VkError>> = None;
    if let Some(frame) = frame.as_ref() {
        // Re-check the surface immediately before submitting: it may have been
        // destroyed while the frame was built, and presenting to a destroyed
        // OHNativeWindow must be avoided. `on_surface_destroyed` flips the flag
        // before waiting for this flight to end, so this closes the race.
        let surface_current = STATE.lock().ok().and_then(|guard| {
            guard
                .as_ref()
                .map(|state| state.surface_valid && state.surface_gen == captured_gen)
        });
        if surface_current == Some(true)
            && let Some(renderer) = renderer_guard.get_mut()
        {
            result = Some(submit_frame(renderer, frame, allow_resize));
        }
    }

    let mut retry = false;
    let mut invalidate_engine = false;
    let mut discarded_renderer = None;
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        let same_surface = state.surface_gen == captured_gen;
        discarded_renderer = renderer_guard.restore_into(state, same_surface);
        if same_surface && let (Some(frame), Some(result)) = (frame.as_ref(), result) {
            match result {
                Ok(rendered) => {
                    state.apply_frame_result(rendered, frame.tab_id);
                    if rendered {
                        engine.mark_atlas_uploaded();
                    } else if !frame.empty {
                        state.force_render = true;
                        retry = true;
                    }
                }
                Err(err) => {
                    state.known_kitty_images.clear();
                    let message = format!("renderer submit failed: {err}");
                    shell_log!(LOG_ERROR, "{message}");
                    notify_event(EVENT_RENDER_ERROR, &message);
                    state.last_error = Some(message);
                    state.force_render = true;
                    retry = true;
                    invalidate_engine = true;
                }
            }
        }
        state.reap_dead_tabs();
    }
    // A renderer bound to a destroyed surface is destroyed outside the state lock:
    // its destructor waits for the device and must not block the UI thread.
    drop(discarded_renderer);
    drop(_flight_guard);
    if invalidate_engine {
        engine.invalidate_all();
    }
    if retry || more_pty {
        wake_render_thread();
    }
    true
}
