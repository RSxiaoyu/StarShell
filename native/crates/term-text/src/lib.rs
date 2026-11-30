//! Pure-Rust text shaping, bundled `JetBrains Mono` primary font + `/system/fonts/` fallback,
//! row-level run shaping (ligatures), and dual `R8` + `RGBA8` atlas packing.

use std::collections::HashMap;
use std::path::Path;
use std::sync::Arc;

use cosmic_text::{
    Attrs, Buffer, Family, FontSystem, Metrics, Shaping, SwashCache, SwashContent, fontdb,
};
use thiserror::Error;

/// Default HarmonyOS system fonts directory (used ONLY as CJK / Emoji fallback).
pub const OHOS_SYSTEM_FONTS_DIR: &str = "/system/fonts";

/// Bundled primary monospace font (`JetBrainsMono-Regular.ttf` next to this crate).
pub const BUNDLED_MONO_FONT: &[u8] = include_bytes!("../assets/JetBrainsMono-Regular.ttf");

const RGBA8_ATLAS_SIZE: u32 = 1024;

/// Errors returned by text shaping and atlas allocation.
#[derive(Debug, Error)]
pub enum TextError {
    #[error("glyph atlas full for {width}x{height}")]
    AtlasFull { width: u32, height: u32 },
}

/// Normalized UV rectangle inside a texture atlas.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct AtlasUv {
    pub u0: f32,
    pub v0: f32,
    pub u1: f32,
    pub v1: f32,
}

/// Cached rasterized glyph placement inside either the `R8` or `RGBA8` atlas.
#[derive(Debug, Clone, Copy)]
pub struct CachedGlyph {
    pub uv: AtlasUv,
    pub left: i32,
    pub top: i32,
    pub width: u32,
    pub height: u32,
    pub is_color: bool,
}

/// Positioned glyph produced by run shaping relative to the start of the run.
#[derive(Debug, Clone, Copy)]
pub struct ShapedGlyph {
    pub x_px: f32,
    pub y_offset_px: f32,
    /// First byte offset of this glyph cluster in the shaped source text
    /// (`cosmic_text::LayoutGlyph::start`).
    pub cluster_start: usize,
    /// One-past-the-last byte offset of this glyph cluster
    /// (`cosmic_text::LayoutGlyph::end`).
    pub cluster_end: usize,
    pub glyph: CachedGlyph,
}

/// Exact integer-pixel cell metrics derived from the primary monospace font.
#[derive(Debug, Clone, Copy)]
pub struct CellMetrics {
    pub cell_w: f32,
    pub cell_h: f32,
    pub baseline_y: f32,
}

/// Simple shelf-based 2D rectangle packer for `R8` / `RGBA8` glyph atlases.
pub struct ShelfPacker {
    width: u32,
    height: u32,
    cursor_x: u32,
    cursor_y: u32,
    shelf_height: u32,
}

impl ShelfPacker {
    pub fn new(width: u32, height: u32) -> Self {
        Self {
            width,
            height,
            cursor_x: 0,
            cursor_y: 0,
            shelf_height: 0,
        }
    }

    /// Allocates a padded `w` x `h` region and returns `(x, y, uv)`.
    pub fn alloc(&mut self, w: u32, h: u32) -> Result<(u32, u32, AtlasUv), TextError> {
        let pw = w + 1;
        let ph = h + 1;
        if pw > self.width || ph > self.height {
            return Err(TextError::AtlasFull {
                width: w,
                height: h,
            });
        }

        if self.cursor_x + pw > self.width {
            self.cursor_x = 0;
            self.cursor_y += self.shelf_height;
            self.shelf_height = 0;
        }

        if self.cursor_y + ph > self.height {
            return Err(TextError::AtlasFull {
                width: w,
                height: h,
            });
        }

        let x = self.cursor_x;
        let y = self.cursor_y;
        self.cursor_x += pw;
        self.shelf_height = self.shelf_height.max(ph);

        let uv = AtlasUv {
            u0: x as f32 / self.width as f32,
            v0: y as f32 / self.height as f32,
            u1: (x + w) as f32 / self.width as f32,
            v1: (y + h) as f32 / self.height as f32,
        };
        Ok((x, y, uv))
    }

    pub fn reset(&mut self) {
        self.cursor_x = 0;
        self.cursor_y = 0;
        self.shelf_height = 0;
    }
}

/// Dirty atlas payload: the full buffer plus the `(x, y, w, h)` bounding box
/// written since the last upload.
pub type AtlasDirty<'a> = (&'a [u8], (u32, u32, u32, u32));

type StyleKey = (u32, bool, bool);
type RunCacheBucket = HashMap<Box<str>, Arc<[ShapedGlyph]>>;
type RunCache = HashMap<StyleKey, RunCacheBucket>;
type GlyphCache = HashMap<cosmic_text::CacheKey, Option<CachedGlyph>>;

/// Pure-Rust shaping and rasterization engine (`cosmic-text` = `rustybuzz` + `swash`).
pub struct TextEngine {
    pub font_system: FontSystem,
    pub swash_cache: SwashCache,
    pub r8_packer: ShelfPacker,
    pub r8_pixels: Vec<u8>,
    pub r8_dirty: bool,
    pub r8_dirty_rect: Option<(u32, u32, u32, u32)>,
    pub rgba8_packer: ShelfPacker,
    pub rgba8_pixels: Vec<u8>,
    pub rgba8_dirty: bool,
    pub rgba8_dirty_rect: Option<(u32, u32, u32, u32)>,
    pub atlas_reset_happened: bool,
    atlas_size: u32,
    rgba8_atlas_size: u32,
    glyph_cache: GlyphCache,
    run_cache: RunCache,
    run_cache_count: usize,
}

impl TextEngine {
    /// Initializes `fontdb` explicitly without `fontconfig`:
    /// loads `JetBrains Mono` as the highest-priority monospace primary font,
    /// then `/system/fonts/` strictly for CJK / Emoji fallback.
    pub fn new(bundled_mono_font: Option<&[u8]>, atlas_size: u32) -> Self {
        let mut db = fontdb::Database::new();
        db.load_font_data(bundled_mono_font.unwrap_or(BUNDLED_MONO_FONT).to_vec());
        db.set_monospace_family("JetBrains Mono");

        let sys_fonts = Path::new(OHOS_SYSTEM_FONTS_DIR);
        if sys_fonts.exists() {
            db.load_fonts_dir(sys_fonts);
        }

        let font_system = FontSystem::new_with_locale_and_db("en-US".to_string(), db);
        let rgba8_size = RGBA8_ATLAS_SIZE;
        Self {
            font_system,
            swash_cache: SwashCache::new(),
            r8_packer: ShelfPacker::new(atlas_size, atlas_size),
            r8_pixels: vec![0u8; (atlas_size * atlas_size) as usize],
            r8_dirty: false,
            r8_dirty_rect: None,
            rgba8_packer: ShelfPacker::new(rgba8_size, rgba8_size),
            rgba8_pixels: vec![0u8; (rgba8_size * rgba8_size * 4) as usize],
            rgba8_dirty: false,
            rgba8_dirty_rect: None,
            atlas_reset_happened: false,
            atlas_size,
            rgba8_atlas_size: rgba8_size,
            glyph_cache: HashMap::new(),
            run_cache: HashMap::new(),
            run_cache_count: 0,
        }
    }

    /// Clears both glyph atlases and caches so new glyphs/sizes can be packed cleanly.
    pub fn reset_atlas(&mut self) {
        self.r8_packer.reset();
        self.r8_pixels.fill(0);
        self.r8_dirty = true;
        self.r8_dirty_rect = Some((0, 0, self.atlas_size, self.atlas_size));

        self.rgba8_packer.reset();
        self.rgba8_pixels.fill(0);
        self.rgba8_dirty = true;
        self.rgba8_dirty_rect = Some((0, 0, self.rgba8_atlas_size, self.rgba8_atlas_size));

        self.glyph_cache.clear();
        self.run_cache.clear();
        self.run_cache_count = 0;
        self.atlas_reset_happened = true;
    }

    pub fn atlas_size(&self) -> u32 {
        self.atlas_size
    }

    pub fn rgba8_atlas_size(&self) -> u32 {
        self.rgba8_atlas_size
    }

    pub fn loaded_face_count(&self) -> usize {
        self.font_system.db().faces().count()
    }

    /// Measures exact integer-pixel cell advance width and line height from `JetBrains Mono`.
    pub fn measure_cell_metrics(&mut self, font_px: f32) -> CellMetrics {
        let line_h = (font_px * 1.32).ceil();
        let metrics = Metrics::new(font_px, line_h);
        let mut buffer = Buffer::new(&mut self.font_system, metrics);
        buffer.set_text(
            "M",
            &Attrs::new().family(Family::Name("JetBrains Mono")),
            Shaping::Advanced,
            None,
        );
        buffer.shape_until_scroll(&mut self.font_system, false);

        if let Some(run) = buffer.layout_runs().next()
            && let Some(glyph) = run.glyphs.first()
        {
            return CellMetrics {
                cell_w: glyph.w.round().max(1.0),
                cell_h: line_h.max(1.0),
                baseline_y: run.line_y,
            };
        }

        CellMetrics {
            cell_w: (font_px * 0.6).round().max(1.0),
            cell_h: line_h.max(1.0),
            baseline_y: (font_px * 1.02).round(),
        }
    }

    fn union_dirty_rect(
        cur: Option<(u32, u32, u32, u32)>,
        ax: u32,
        ay: u32,
        w: u32,
        h: u32,
    ) -> (u32, u32, u32, u32) {
        match cur {
            Some((x0, y0, x1, y1)) => (x0.min(ax), y0.min(ay), x1.max(ax + w), y1.max(ay + h)),
            None => (ax, ay, ax + w, ay + h),
        }
    }

    fn rasterize_phys_glyph(&mut self, cache_key: cosmic_text::CacheKey) -> Option<CachedGlyph> {
        if let Some(&cached) = self.glyph_cache.get(&cache_key) {
            return cached;
        }
        let rasterized = self.rasterize_glyph_uncached(cache_key);
        self.glyph_cache.insert(cache_key, rasterized);
        rasterized
    }

    /// Rasterizes `cache_key` into the matching atlas without consulting the glyph cache.
    fn rasterize_glyph_uncached(
        &mut self,
        cache_key: cosmic_text::CacheKey,
    ) -> Option<CachedGlyph> {
        let (w, h, left, top, content, data) = {
            let img = self
                .swash_cache
                .get_image(&mut self.font_system, cache_key)
                .as_ref()?;
            (
                img.placement.width,
                img.placement.height,
                img.placement.left,
                img.placement.top,
                img.content,
                img.data.clone(),
            )
        };
        if w == 0 || h == 0 {
            return None;
        }

        if matches!(content, SwashContent::Color) {
            let alloc_res = match self.rgba8_packer.alloc(w, h) {
                Ok(v) => Ok(v),
                Err(TextError::AtlasFull { .. }) => {
                    self.reset_atlas();
                    self.rgba8_packer.alloc(w, h)
                }
            };
            let (ax, ay, uv) = alloc_res.ok()?;
            for row in 0..h {
                let dst_start = (((ay + row) * self.rgba8_atlas_size + ax) * 4) as usize;
                let src_start = (row * w * 4) as usize;
                let row_bytes = (w * 4) as usize;
                if src_start + row_bytes <= data.len()
                    && dst_start + row_bytes <= self.rgba8_pixels.len()
                {
                    self.rgba8_pixels[dst_start..dst_start + row_bytes]
                        .copy_from_slice(&data[src_start..src_start + row_bytes]);
                }
            }
            self.rgba8_dirty = true;
            self.rgba8_dirty_rect =
                Some(Self::union_dirty_rect(self.rgba8_dirty_rect, ax, ay, w, h));
            return Some(CachedGlyph {
                uv,
                left,
                top,
                width: w,
                height: h,
                is_color: true,
            });
        }

        let alloc_res = match self.r8_packer.alloc(w, h) {
            Ok(v) => Ok(v),
            Err(TextError::AtlasFull { .. }) => {
                self.reset_atlas();
                self.r8_packer.alloc(w, h)
            }
        };
        let (ax, ay, uv) = alloc_res.ok()?;
        for row in 0..h {
            let dst_start = ((ay + row) * self.atlas_size + ax) as usize;
            let src_start = (row * w) as usize;
            for col in 0..w as usize {
                let alpha = match content {
                    SwashContent::Mask => data[src_start + col],
                    SwashContent::Color | SwashContent::SubpixelMask => {
                        data[(src_start + col) * 4 + 3]
                    }
                };
                self.r8_pixels[dst_start + col] = alpha;
            }
        }
        self.r8_dirty = true;
        self.r8_dirty_rect = Some(Self::union_dirty_rect(self.r8_dirty_rect, ax, ay, w, h));
        Some(CachedGlyph {
            uv,
            left,
            top,
            width: w,
            height: h,
            is_color: false,
        })
    }

    /// Shapes a contiguous same-style text run (activating programming ligatures like `->`, `!==`, `>=`)
    /// and returns positioned glyphs relative to the start of the run.
    pub fn shape_run(
        &mut self,
        text: &str,
        font_px: f32,
        _bold: bool,
        _italic: bool,
    ) -> Arc<[ShapedGlyph]> {
        if text.is_empty() {
            return Arc::from([]);
        }
        let size_key = font_px.round() as u32;
        // Only the Regular face is bundled. Requesting Weight::BOLD / Style::Italic makes
        // fontdb fall back to a proportional system face on devices with /system/fonts
        // (observed: banner glyph advances 18.7/14.8/... instead of mono 20.4), which
        // breaks the cell grid. Map emphasis to the Regular face until real faces ship.
        let style_key = (size_key, false, false);
        if let Some(cached) = self.run_cache.get(&style_key).and_then(|m| m.get(text)) {
            return Arc::clone(cached);
        }

        let line_h = (font_px * 1.32).ceil();
        let metrics = Metrics::new(font_px, line_h);
        let mut buffer = Buffer::new(&mut self.font_system, metrics);
        let attrs = Attrs::new().family(Family::Name("JetBrains Mono"));
        buffer.set_text(text, &attrs, Shaping::Advanced, None);
        buffer.shape_until_scroll(&mut self.font_system, false);

        let mut out = Vec::new();
        let mut cache_keys = Vec::new();
        if let Some(run) = buffer.layout_runs().next() {
            for glyph in run.glyphs {
                let phys = glyph.physical((0.0, 0.0), 1.0);
                cache_keys.push((
                    glyph.x + glyph.x_offset,
                    glyph.y_offset,
                    phys.cache_key,
                    glyph.start,
                    glyph.end,
                ));
            }
        }
        for (x_px, y_offset_px, ck, cluster_start, cluster_end) in cache_keys {
            if let Some(g) = self.rasterize_phys_glyph(ck) {
                out.push(ShapedGlyph {
                    x_px,
                    y_offset_px,
                    cluster_start,
                    cluster_end,
                    glyph: g,
                });
            }
        }

        if self.run_cache_count > 4096 {
            self.run_cache.clear();
            self.run_cache_count = 0;
        }
        let arc: Arc<[ShapedGlyph]> = Arc::from(out);
        let bucket = self.run_cache.entry(style_key).or_default();
        if bucket.insert(text.into(), Arc::clone(&arc)).is_none() {
            self.run_cache_count += 1;
        }
        arc
    }

    /// Returns the full `R8` atlas plus the dirty bounding box `(x, y, w, h)` since last upload.
    ///
    /// The internal rectangle is stored as an exclusive `(x0, y0, x1, y1)` bound so
    /// accumulation is cheap; it is converted to `(x, y, w, h)` here to match the
    /// `AtlasDirty` contract and the GPU upload path.
    pub fn dirty_atlas(&self) -> Option<AtlasDirty<'_>> {
        if self.r8_dirty {
            let (x0, y0, x1, y1) =
                self.r8_dirty_rect
                    .unwrap_or((0, 0, self.atlas_size, self.atlas_size));
            let rect = (x0, y0, x1.saturating_sub(x0), y1.saturating_sub(y0));
            Some((&self.r8_pixels, rect))
        } else {
            None
        }
    }

    pub fn mark_atlas_uploaded(&mut self) {
        self.r8_dirty = false;
        self.r8_dirty_rect = None;
    }

    /// Returns the full `RGBA8` color emoji atlas plus the dirty bounding box `(x, y, w, h)`.
    ///
    /// Same exclusive-bound to origin/size conversion as [`Self::dirty_atlas`].
    pub fn dirty_rgba8_atlas(&self) -> Option<AtlasDirty<'_>> {
        if self.rgba8_dirty {
            let (x0, y0, x1, y1) = self.rgba8_dirty_rect.unwrap_or((
                0,
                0,
                self.rgba8_atlas_size,
                self.rgba8_atlas_size,
            ));
            let rect = (x0, y0, x1.saturating_sub(x0), y1.saturating_sub(y0));
            Some((&self.rgba8_pixels, rect))
        } else {
            None
        }
    }

    pub fn mark_rgba8_atlas_uploaded(&mut self) {
        self.rgba8_dirty = false;
        self.rgba8_dirty_rect = None;
    }
}

/// Maps shaped glyphs back to integer terminal columns using the native
/// `cosmic_text::LayoutGlyph` cluster start (byte offset in the shaped text).
///
/// A terminal cell is derived from the number of source characters before the
/// cluster, never from accumulated fractional font advances.  This keeps
/// ligatures anchored to their first source char and long ASCII runs exactly on
/// the monospace grid.  Multi-byte clusters share the column of their first
/// character (combining marks overlap their base, as in a real terminal).
pub fn snap_shaped_columns(
    text: &str,
    start_col: usize,
    run_cells: usize,
    shaped: &[ShapedGlyph],
    cols: &mut Vec<usize>,
) {
    cols.clear();
    cols.reserve(shaped.len());
    let last_col = start_col.saturating_add(run_cells.saturating_sub(1));
    for sg in shaped {
        let byte = sg.cluster_start.min(text.len());
        let mut cell = text[..byte].chars().count();
        if cell >= run_cells && run_cells > 0 {
            cell = run_cells - 1;
        }
        cols.push(start_col.saturating_add(cell).min(last_col));
    }
}
#[cfg(test)]
mod tests {
    use super::*;

    fn columns_for(engine: &mut TextEngine, text: &str, start_col: usize) -> Vec<usize> {
        let glyphs = engine.shape_run(text, 32.0, false, false);
        let mut cols = Vec::new();
        snap_shaped_columns(text, start_col, text.len(), &glyphs, &mut cols);
        assert_eq!(cols.len(), glyphs.len());
        cols
    }

    #[test]
    fn ligature_clusters_anchor_to_native_start() {
        let mut engine = TextEngine::new(None, 1024);

        // cosmic-text reports `===` as one cluster whose native start is the last
        // `=` (byte 2); the wide glyph has a negative left bearing that reaches back
        // over cells 0..2. Anchoring to cluster start 2 places it over those cells
        // instead of letting it hang left of the run.
        let equals = columns_for(&mut engine, "===", 7);
        assert_eq!(
            equals,
            [9],
            "=== cluster must anchor at the last source char"
        );

        // `->` is a 1-cell anchor inside a 2-cell ligature; `!==` anchors at its
        // last source char. No glyph may move left of the run start.
        let arrows = columns_for(&mut engine, "->!==", 3);
        assert_eq!(arrows, [4, 7]);
        assert!(arrows.iter().all(|&col| col >= 3));

        // The `a` stays at 5; the 3-cell `===` ligature anchors at 8 (its last
        // source char) and reaches back over 6..8 without covering `a` at 5.
        let prefixed = columns_for(&mut engine, "a===", 5);
        assert_eq!(prefixed, [5, 8]);
        assert!(prefixed.iter().all(|&col| col >= 5));
    }

    #[test]
    fn long_ascii_run_never_skips_a_cell() {
        let mut engine = TextEngine::new(None, 1024);
        let run = "A".repeat(300);
        let cols = columns_for(&mut engine, &run, 7);
        assert_eq!(cols.len(), 300);
        for (idx, &col) in cols.iter().enumerate() {
            assert_eq!(col, 7 + idx, "glyph {idx} jumped to column {col}");
        }
    }

    #[test]
    fn shelf_packer_allocates_and_wraps() {
        let mut packer = ShelfPacker::new(64, 64);
        let (x0, y0, _) = packer.alloc(30, 16).expect("first alloc");
        let (x1, y1, _) = packer.alloc(30, 16).expect("second alloc");
        let (x2, y2, _) = packer.alloc(30, 16).expect("wrapped alloc");
        assert_eq!((x0, y0), (0, 0));
        assert_eq!((x1, y1), (31, 0));
        assert_eq!((x2, y2), (0, 17));
    }

    #[test]
    fn bundled_jetbrains_mono_measures_fixed_advance() {
        let mut engine = TextEngine::new(None, 1024);
        assert!(engine.loaded_face_count() >= 1);
        let m = engine.measure_cell_metrics(32.0);
        assert!(m.cell_w >= 16.0 && m.cell_h >= 32.0);
    }

    #[test]
    fn run_shaping_produces_ligature_glyphs() {
        let mut engine = TextEngine::new(None, 1024);
        let shaped = engine.shape_run("->!==", 32.0, false, false);
        assert!(!shaped.is_empty());
    }

    #[test]
    fn glyph_cache_reuses_atlas_slots_across_runs() {
        let mut engine = TextEngine::new(None, 1024);
        let first = engine.shape_run("Hi->", 32.0, false, false);
        let packed_after_first = (engine.r8_packer.cursor_x, engine.r8_packer.cursor_y);
        assert!(!engine.glyph_cache.is_empty());

        // Force re-shaping with the atlas intact: glyphs must come from the
        // glyph cache instead of being packed into fresh atlas slots.
        engine.run_cache.clear();
        engine.run_cache_count = 0;
        let second = engine.shape_run("Hi->", 32.0, false, false);

        assert_eq!(first.len(), second.len());
        assert_eq!(
            (engine.r8_packer.cursor_x, engine.r8_packer.cursor_y),
            packed_after_first
        );
        for (a, b) in first.iter().zip(second.iter()) {
            assert_eq!(a.glyph.uv, b.glyph.uv);
        }
    }

    #[test]
    fn dirty_atlas_reports_origin_and_size() {
        let mut engine = TextEngine::new(None, 256);
        assert!(engine.dirty_atlas().is_none());

        engine.shape_run("Ag", 32.0, false, false);
        let (_, (x, y, w, h)) = engine.dirty_atlas().expect("dirty atlas after shaping");
        assert!(w > 0 && h > 0, "empty dirty rect {x},{y},{w},{h}");
        // (x, y, w, h), never an exclusive x1/y1 bound: the GPU upload slices
        // exactly `w * h` pixels starting at (x, y).
        assert!(
            x + w <= 256 && y + h <= 256,
            "rect {x},{y},{w},{h} exceeds the atlas"
        );

        engine.mark_atlas_uploaded();
        assert!(engine.dirty_atlas().is_none());

        engine.reset_atlas();
        assert_eq!(
            engine.dirty_atlas().map(|(_, rect)| rect),
            Some((0, 0, 256, 256)),
            "a full-atlas reset covers the whole atlas"
        );
    }

    #[test]
    fn reset_atlas_clears_glyph_and_run_caches() {
        let mut engine = TextEngine::new(None, 1024);
        engine.shape_run("Hi", 32.0, false, false);
        assert!(!engine.glyph_cache.is_empty());
        assert!(!engine.run_cache.is_empty());

        engine.reset_atlas();

        assert!(engine.glyph_cache.is_empty());
        assert!(engine.run_cache.is_empty());
        assert!(engine.atlas_reset_happened);
        assert_eq!(
            (engine.r8_packer.cursor_x, engine.r8_packer.cursor_y),
            (0, 0)
        );
    }
}
