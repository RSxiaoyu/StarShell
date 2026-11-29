//! Render-thread-owned shaping engine and row-instance cache.
//!
//! TextEngine (cosmic-text shaping + glyph atlases) must never be touched while the
//! UI thread holds STATE. The render thread owns this engine, snapshots the active VT
//! grid under the state lock, and shapes only rows whose revision changed.

use term_render_vk::{CellInstance, RowInstanceCache};
use term_text::{TextEngine, snap_shaped_columns};
use term_vt::{VtCell, cell_flags};

use crate::render_loop::{AtlasPayload, FrameBuild, OwnedQuad};
use crate::{SIDE_PAD_PX, TOP_PAD_PX};

/// One captured frame: GPU inputs that do not require the TextEngine plus the
/// row set that must be (re)shaped outside the state lock.
pub struct FramePlan {
    pub tab_id: u32,
    pub extent: (u32, u32),
    pub width: u32,
    pub height: u32,
    pub cell_w_px: f32,
    pub cell_h_px: f32,
    pub baseline_y_px: f32,
    pub font_px: f32,
    pub cols: usize,
    pub rows: usize,
    pub cells: Vec<VtCell>,
    pub revisions: Vec<u64>,
    pub dirty_rows: Vec<usize>,
    pub cursor_pos: Option<(usize, usize)>,
    pub cursor_cell: Option<VtCell>,
    pub cursor_visible: bool,
    pub cursor_style: u8,
    pub images: Vec<OwnedQuad>,
    pub want_frame: bool,
}

pub enum BuildOutcome {
    Frame(FrameBuild),
    AtlasReset,
}

pub struct RenderEngine {
    text: TextEngine,
    rows: RowInstanceCache,
    layout_key: Option<u64>,
    force_full: bool,
    cursor_key: Option<u64>,
    images_present: bool,
}

impl RenderEngine {
    pub fn new() -> Self {
        Self {
            text: TextEngine::new(None, crate::ATLAS_SIZE),
            rows: RowInstanceCache::new(0, 0),
            layout_key: None,
            force_full: true,
            cursor_key: None,
            images_present: false,
        }
    }

    /// Called after a renderer/surface failure or atlas reset: rebuild every row.
    pub fn invalidate_all(&mut self) {
        self.force_full = true;
        self.layout_key = None;
        self.cursor_key = None;
        self.rows.invalidate_all();
    }

    pub fn reset_atlas(&mut self) {
        self.text.reset_atlas();
        self.invalidate_all();
    }

    /// Returns true when the grid/layout changed and all rows are invalid.
    pub fn ensure_layout(&mut self, layout_key: u64, rows: usize) -> bool {
        if self.layout_key == Some(layout_key) && self.rows.rows() == rows {
            return false;
        }
        self.layout_key = Some(layout_key);
        self.force_full = true;
        self.rows.ensure_layout(rows, layout_key);
        true
    }

    pub fn take_force_full(&mut self) -> bool {
        std::mem::take(&mut self.force_full)
    }

    pub fn row_is_cached(&self, row: usize, revision: u64) -> bool {
        self.rows.row_is_cached(row, revision)
    }

    pub fn cursor_key(&self) -> Option<u64> {
        self.cursor_key
    }

    pub fn set_cursor_key(&mut self, key: u64) {
        self.cursor_key = Some(key);
    }

    pub fn images_present(&self) -> bool {
        self.images_present
    }

    pub fn set_images_present(&mut self, present: bool) {
        self.images_present = present;
    }

    pub fn measure_cell_metrics(&mut self, font_px: f32) -> term_text::CellMetrics {
        self.text.measure_cell_metrics(font_px)
    }

    pub fn mark_atlas_uploaded(&mut self) {
        self.text.mark_atlas_uploaded();
        self.text.mark_rgba8_atlas_uploaded();
    }

    /// Shapes/reuses rows and turns the plan into a GPU frame outside the state lock.
    pub fn build(&mut self, plan: FramePlan) -> BuildOutcome {
        if !plan.want_frame {
            return BuildOutcome::Frame(FrameBuild::empty(plan.extent, plan.tab_id));
        }
        self.text.atlas_reset_happened = false;

        for &row in &plan.dirty_rows {
            if row >= plan.rows {
                continue;
            }
            let (bg, glyph, color) = build_row_instances(&mut self.text, &plan, row);
            let revision = plan.revisions.get(row).copied().unwrap_or(0);
            self.rows.set_row(row, revision, bg, glyph, color);
        }

        if self.text.atlas_reset_happened {
            self.invalidate_all();
            return BuildOutcome::AtlasReset;
        }

        let mut bg_instances = Vec::with_capacity(plan.cols * plan.rows + 1);
        let mut glyph_instances = Vec::with_capacity(plan.cols * plan.rows);
        let mut color_glyph_instances = Vec::with_capacity(64);
        self.rows.append_to(
            &mut bg_instances,
            &mut glyph_instances,
            &mut color_glyph_instances,
        );

        if plan.cursor_visible
            && let (Some((cursor_col, cursor_row)), Some(cursor_cell)) =
                (plan.cursor_pos, plan.cursor_cell)
            && let Some(inst) = cursor_instance(&plan, cursor_col, cursor_row, cursor_cell)
        {
            bg_instances.push(inst);
        }

        let atlas = pack_atlas(self.text.dirty_atlas(), self.text.atlas_size(), 1);
        let rgba8_atlas = pack_atlas(
            self.text.dirty_rgba8_atlas(),
            self.text.rgba8_atlas_size(),
            4,
        );

        BuildOutcome::Frame(FrameBuild {
            tab_id: plan.tab_id,
            extent: plan.extent,
            bg: bg_instances,
            glyph: glyph_instances,
            color_glyph: color_glyph_instances,
            atlas,
            rgba8_atlas,
            images: plan.images,
            empty: false,
        })
    }
}

fn pack_atlas(
    dirty: Option<term_text::AtlasDirty<'_>>,
    size: u32,
    bpp: u32,
) -> Option<AtlasPayload> {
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
}

fn build_row_instances(
    text: &mut TextEngine,
    plan: &FramePlan,
    row: usize,
) -> (Vec<CellInstance>, Vec<CellInstance>, Vec<CellInstance>) {
    let cols = plan.cols;
    let base = row * cols;
    if plan.cells.len() < base.saturating_add(cols) {
        crate::shell_log!(
            crate::LOG_WARN,
            "build_row_instances: cells={} need={} row={}",
            plan.cells.len(),
            base.saturating_add(cols),
            row
        );
        return (Vec::new(), Vec::new(), Vec::new());
    }
    let w_f = plan.width.max(1) as f32;
    let h_f = plan.height.max(1) as f32;
    let mut bg = Vec::with_capacity(cols + 4);
    let mut glyph = Vec::with_capacity(cols);
    let mut color = Vec::with_capacity(8);
    let mut run_cols: Vec<usize> = Vec::new();
    let row_y_px = TOP_PAD_PX + (row as f32) * plan.cell_h_px;

    for c in 0..cols {
        let cell = plan.cells[base + c];
        let cell_x_px = SIDE_PAD_PX + (c as f32) * plan.cell_w_px;
        let ndc_x = -1.0 + (cell_x_px / w_f) * 2.0;
        let ndc_y = -1.0 + (row_y_px / h_f) * 2.0;
        let ndc_w = (plan.cell_w_px / w_f) * 2.0;
        let ndc_h = (plan.cell_h_px / h_f) * 2.0;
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
            bg.push(CellInstance {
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
            bg.push(CellInstance {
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
            bg.push(CellInstance {
                rect: [ndc_x, ndc_y + (ndc_h - line_h) * 0.5, ndc_w, line_h],
                uv: [0.0; 4],
                fg: fg_u32,
                bg: fg_u32,
                flags: 0,
                _pad: 0,
            });
        }
    }

    let mut run_col = 0usize;
    while run_col < cols {
        let cell = plan.cells[base + run_col];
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
        let start_col = run_col;
        let mut run_text = String::new();
        if ch.is_ascii() {
            while run_col < cols {
                let rc = plan.cells[base + run_col];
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
        let shaped = text.shape_run(&run_text, plan.font_px, is_bold, is_italic);
        let run_cells = if ch.is_ascii() { run_text.len() } else { 1 };
        snap_shaped_columns(&run_text, start_col, run_cells, &shaped, &mut run_cols);
        for (sg, &col) in shaped.iter().zip(run_cols.iter()) {
            let gx_px = SIDE_PAD_PX + (col as f32) * plan.cell_w_px + sg.glyph.left as f32;
            let gy_px = row_y_px + plan.baseline_y_px - sg.glyph.top as f32 - sg.y_offset_px;
            let inst = CellInstance {
                rect: [
                    -1.0 + (gx_px / w_f) * 2.0,
                    -1.0 + (gy_px / h_f) * 2.0,
                    (sg.glyph.width as f32 / w_f) * 2.0,
                    (sg.glyph.height as f32 / h_f) * 2.0,
                ],
                uv: [sg.glyph.uv.u0, sg.glyph.uv.v0, sg.glyph.uv.u1, sg.glyph.uv.v1],
                fg: fg_u32,
                bg: bg_u32,
                flags: cell.flags,
                _pad: 0,
            };
            if sg.glyph.is_color {
                color.push(inst);
            } else {
                glyph.push(inst);
            }
        }
    }
    (bg, glyph, color)
}

fn cursor_instance(
    plan: &FramePlan,
    cursor_col: usize,
    cursor_row: usize,
    cell: VtCell,
) -> Option<CellInstance> {
    let w_f = plan.width.max(1) as f32;
    let h_f = plan.height.max(1) as f32;
    let ndc_x = -1.0 + ((SIDE_PAD_PX + (cursor_col as f32) * plan.cell_w_px) / w_f) * 2.0;
    let ndc_y = -1.0 + ((TOP_PAD_PX + (cursor_row as f32) * plan.cell_h_px) / h_f) * 2.0;
    let ndc_w = (plan.cell_w_px / w_f) * 2.0;
    let ndc_h = (plan.cell_h_px / h_f) * 2.0;
    let style = if plan.cursor_style != 0 {
        plan.cursor_style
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
    Some(CellInstance {
        rect: [cx, cy, cw, ch],
        uv: [0.0; 4],
        fg: 0xFFF0E9E5,
        bg: 0xFFF0E9E5,
        flags: cell_flags::CURSOR,
        _pad: 0,
    })
}

pub struct LayoutKeyInput {
    pub width: u32,
    pub height: u32,
    pub cell_w_px: f32,
    pub cell_h_px: f32,
    pub baseline_y_px: f32,
    pub font_px: f32,
    pub cols: u16,
    pub rows: u16,
    pub tab_id: u32,
}

pub fn layout_key(input: LayoutKeyInput) -> u64 {
    let mut h = 1469598103934665603u64;
    let LayoutKeyInput {
        width,
        height,
        cell_w_px,
        cell_h_px,
        baseline_y_px,
        font_px,
        cols,
        rows,
        tab_id,
    } = input;
    for word in [
        width as u64,
        height as u64,
        cell_w_px.to_bits() as u64,
        cell_h_px.to_bits() as u64,
        baseline_y_px.to_bits() as u64,
        font_px.to_bits() as u64,
        ((cols as u64) << 32) | rows as u64,
        tab_id as u64,
    ] {
        h ^= word;
        h = h.wrapping_mul(1099511628211);
    }
    h
}

pub fn cursor_key(
    cursor_pos: Option<(usize, usize)>,
    cell: Option<VtCell>,
    visible: bool,
    style: u8,
) -> u64 {
    let mut h = 1469598103934665603u64;
    if let Some((col, row)) = cursor_pos {
        h ^= ((col as u64) << 32) | row as u64;
    } else {
        h ^= u64::MAX;
    }
    if let Some(cell) = cell {
        h ^= (cell.codepoint as u64)
            ^ ((cell.fg.to_u32() as u64) << 16)
            ^ ((cell.bg.to_u32() as u64) << 32)
            ^ ((cell.flags as u64) << 48);
    }
    h ^= u64::from(visible) | (u64::from(style) << 1);
    h.wrapping_mul(1099511628211)
}
