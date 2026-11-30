//! Dedicated Vulkan render loop, `eventfd` + `poll` multiplexer, and `FrameBuild` staging.

use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

use term_render_vk::{CellInstance, KittyDrawQuad, VkError, VkRenderer};
use term_transport::SessionDriver;
use term_vt::{VtTerminal, cell_flags};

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
    pub driver: Option<Box<dyn SessionDriver>>,
    pub dead: bool,
}

pub struct AppState {
    pub tabs: Vec<TabSession>,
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
    /// Debounce for surface (keyboard/window) size changes: recompute metrics once
    /// the user stops dragging.  Font zoom does not use this gate: the grid must
    /// track the font immediately, only the PTY winsize notification is debounced.
    pub pending_resize_until: Option<Instant>,
    /// Deadline for the debounced PTY winsize update after a font-zoom burst.
    pub pty_resize_deadline: Option<Instant>,
    /// PTY winsize update is waiting for `pty_resize_deadline`.
    pub pty_resize_dirty: bool,
    pub force_render: bool,
    /// Soft keyboard height in surface px; the terminal grid never fills it.
    pub keyboard_inset_px: u32,
    /// Native ease-out animation towards a new keyboard height.
    pub keyboard_anim_start: Option<Instant>,
    pub keyboard_anim_from_px: f32,
    pub keyboard_anim_target_px: f32,
    pub surface_gen: u64,
    /// False between XComponent surface destruction and the next creation; the render
    /// thread must not submit while the OHNativeWindow is gone.
    pub surface_valid: bool,
    pub known_kitty_images: HashMap<u32, (u64, u32, u32)>,
    pub last_error: Option<String>,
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
    /// Starts the native keyboard animation. The platform only reports the
    /// final height, so the render loop eases the grid from the current inset
    /// to the target over 250 ms (fast-out/slow-in) without any JS sampling.
    pub fn start_keyboard_animation(&mut self, target_px: u32) {
        let target = target_px as f32;
        if (self.keyboard_inset_px as f32 - target).abs() < 0.5
            && self.keyboard_anim_start.is_none()
        {
            return;
        }
        self.keyboard_anim_from_px = self.keyboard_inset_px as f32;
        self.keyboard_anim_target_px = target;
        self.keyboard_anim_start = Some(Instant::now());
        self.pty_resize_dirty = true;
        self.pty_resize_deadline = Some(Instant::now() + Duration::from_millis(430));
        self.force_render = true;
    }

    /// Advances the keyboard animation by one render iteration. Returns true
    /// while the animation is still running.
    pub fn advance_keyboard_animation(&mut self, now: Instant) -> bool {
        let Some(start) = self.keyboard_anim_start else {
            return false;
        };
        let t = ((now.saturating_duration_since(start).as_millis() as f32) / 250.0).clamp(0.0, 1.0);
        // Match ArkUI Curve.FastOutSlowIn (cubic-bezier(0.4, 0, 0.2, 1)) so the
        // terminal grid and the key bar move as one piece.
        let eased = cubic_bezier(0.4, 0.0, 0.2, 1.0, t);
        let value =
            self.keyboard_anim_from_px + (self.keyboard_anim_target_px - self.keyboard_anim_from_px) * eased;
        self.apply_keyboard_inset(value.max(0.0).round() as u32);
        if t >= 1.0 {
            let target = self.keyboard_anim_target_px.max(0.0).round() as u32;
            self.apply_keyboard_inset(target);
            self.keyboard_anim_start = None;
            shell_log!(
                LOG_INFO,
                "keyboard animation done from={} to={} in {} ms",
                self.keyboard_anim_from_px.round() as u32,
                target,
                now.saturating_duration_since(start).as_millis()
            );
        }
        true
    }

    pub fn keyboard_animating(&self) -> bool {
        self.keyboard_anim_start.is_some()
    }

    /// Applies a soft-keyboard height change to the local grid only. The view
    /// follows the keyboard animation, while the PTY winsize notification is
    /// deferred to one SIGWINCH after the animation settles.
    fn apply_keyboard_inset(&mut self, inset_px: u32) {
        if self.keyboard_inset_px == inset_px {
            return;
        }
        self.keyboard_inset_px = inset_px;
        let usable_w = (self.width as f32 - SIDE_PAD_PX * 2.0).max(self.cell_w_px);
        let usable_h = (self.height as f32 - TOP_PAD_PX - 16.0 - inset_px as f32).max(self.cell_h_px);
        let cols = (usable_w / self.cell_w_px).floor().clamp(20.0, 240.0) as u16;
        let rows = (usable_h / self.cell_h_px).floor().clamp(8.0, 120.0) as u16;
        let cell_w = self.cell_w_px as u32;
        let cell_h = self.cell_h_px as u32;
        if let Some(tab) = self.tabs.get_mut(self.active_tab)
            && (cols != tab.vt.cols() || rows != tab.vt.rows())
            && let Err(err) = tab.vt.resize(cols, rows, cell_w, cell_h)
        {
            shell_log!(LOG_ERROR, "vt resize failed: {err}");
        }
        self.pty_resize_dirty = true;
        self.pty_resize_deadline = Some(Instant::now() + Duration::from_millis(180));
        self.force_render = true;
    }

    pub fn apply_grid_metrics(&mut self, cell_w_px: f32, cell_h_px: f32, baseline_y_px: f32) {
        self.cell_w_px = cell_w_px;
        self.cell_h_px = cell_h_px;
        self.baseline_y_px = baseline_y_px;
        let usable_w = (self.width as f32 - SIDE_PAD_PX * 2.0).max(self.cell_w_px);
        let usable_h = (self.height as f32 - TOP_PAD_PX - 16.0 - self.keyboard_inset_px as f32)
            .max(self.cell_h_px);
        let cols = (usable_w / self.cell_w_px).floor().clamp(20.0, 240.0) as u16;
        let rows = (usable_h / self.cell_h_px).floor().clamp(8.0, 120.0) as u16;
        let defer_pty = self.pty_resize_dirty;
        let Some(tab) = self.tabs.get_mut(self.active_tab) else {
            // Reset flow: no session to reflow, keep the frame loop alive.
            self.force_render = true;
            return;
        };
        if cols != tab.vt.cols() || rows != tab.vt.rows() {
            if let Err(err) = tab.vt.resize(cols, rows, self.cell_w_px as u32, self.cell_h_px as u32) {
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
fn capture_frame_plan(
    state: &mut AppState,
    engine: &mut RenderEngine,
    force: bool,
) -> FramePlan {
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
            cells: vec![term_vt::VtCell::default()],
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
    let cursor_pos = tab
        .vt
        .cells()
        .iter()
        .position(|cell| (cell.flags & cell_flags::CURSOR) != 0)
        .map(|index| (index % cols, index / cols));
    let cursor_cell = cursor_pos.map(|(col, row)| tab.vt.cells()[row * cols + col]);
    let ckey = cursor_key(cursor_pos, cursor_cell, cursor_visible, cursor_style);
    let cursor_changed = engine.cursor_key() != Some(ckey);
    engine.set_cursor_key(ckey);

    let placements = tab.vt.image_placements();
    let images_present = !placements.is_empty();
    let images_changed = images_present != engine.images_present();
    engine.set_images_present(images_present);
    let want_frame = force || full || !dirty_rows.is_empty() || cursor_changed || images_changed || images_present;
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
            cells: Vec::new(),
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
        cells: {
            let mut cells = tab.vt.cells().to_vec();
            let want = rows * cols;
            if cells.len() != want {
                shell_log!(
                    LOG_WARN,
                    "capture_frame_plan: cells={} want={} (resized)",
                    cells.len(),
                    want
                );
                cells.resize(want, term_vt::VtCell::default());
            }
            cells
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

/// Evaluates a cubic-bezier timing function (CSS/ArkUI convention).
fn cubic_bezier(p1x: f32, p1y: f32, p2x: f32, p2y: f32, x: f32) -> f32 {
    fn axis(u: f32, p1: f32, p2: f32) -> f32 {
        let v = 1.0 - u;
        3.0 * v * v * u * p1 + 3.0 * v * u * u * p2 + u * u * u
    }
    let mut low = 0.0_f32;
    let mut high = 1.0_f32;
    let mut u = x;
    for _ in 0..8 {
        let current = axis(u, p1x, p2x);
        if (current - x).abs() < 1e-4 {
            break;
        }
        if current < x {
            low = u;
        } else {
            high = u;
        }
        u = (low + high) * 0.5;
    }
    axis(u, p1y, p2y)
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
                fds.push(libc::pollfd { fd, events, revents: 0 });
            }
        }
        let mut timeout = if state.cursor_blink && state.window_active {
            let elapsed = state.last_blink.elapsed().as_millis() as i32;
            (530 - elapsed).max(1)
        } else {
            -1
        };
        if state.keyboard_animating() {
            timeout = if timeout < 0 { 16 } else { timeout.min(16) };
        }
        for deadline in [state.pending_resize_until, state.pty_resize_deadline]
            .into_iter()
            .flatten()
        {
            let rem = deadline.saturating_duration_since(Instant::now()).as_millis().max(1) as i32;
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
    // Phase 1 (short STATE lock): pump I/O, timers, metrics request, renderer.
    let allow_resize;
    let (mut renderer, captured_gen, more_pty, force, need_metrics, reset_atlas, grid, resize_pending) = {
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
        state.advance_keyboard_animation(now);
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
        // While the window (keyboard) resize is still animating, keep the last
        // presented frame on screen instead of submitting frames for in-between
        // surface sizes.  The settle iteration below resizes the swapchain once
        // and draws the final frame.
        let renderer = if state.surface_valid && !resize_pending {
            state.renderer.take()
        } else {
            None
        };
        (renderer, captured_gen, more_pty, force, need_metrics, reset_atlas, grid, resize_pending)
    };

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
    if renderer.is_some() {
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
    if let (Some(renderer), Some(frame)) = (renderer.as_mut(), frame.as_ref()) {
        result = Some(submit_frame(renderer, frame, allow_resize));
    }

    let mut renderer = renderer;
    let mut retry = false;
    let mut invalidate_engine = false;
    if let Ok(mut guard) = STATE.lock()
        && let Some(state) = guard.as_mut()
    {
        let same_surface = state.surface_gen == captured_gen;
        if let Some(renderer) = renderer.take()
            && same_surface
        {
            state.renderer = Some(renderer);
        }
        if same_surface
            && let (Some(frame), Some(result)) = (frame.as_ref(), result)
        {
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
    drop(_flight_guard);
    if invalidate_engine {
        engine.invalidate_all();
    }
    if retry || more_pty {
        wake_render_thread();
    }
    true
}