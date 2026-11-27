//! Pure-Rust text shaping, bundled `JetBrains Mono` primary font + `/system/fonts/` fallback, and `R8` atlas packing.

use std::collections::HashMap;
use std::path::Path;

use cosmic_text::{
    Attrs, Buffer, Family, FontSystem, Metrics, Shaping, Style, SwashCache, SwashContent, Weight,
    fontdb,
};
use thiserror::Error;

/// Default HarmonyOS system fonts directory (used ONLY as CJK / Emoji fallback).
pub const OHOS_SYSTEM_FONTS_DIR: &str = "/system/fonts";

/// Bundled primary monospace font (`JetBrainsMono-Regular.ttf` in `rawfile/fonts/`).
pub const BUNDLED_MONO_FONT: &[u8] =
    include_bytes!("../../../../entry/src/main/resources/rawfile/fonts/JetBrainsMono-Regular.ttf");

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

/// Cached rasterized glyph placement inside the `R8` atlas.
#[derive(Debug, Clone, Copy)]
pub struct CachedGlyph {
    pub uv: AtlasUv,
    pub left: i32,
    pub top: i32,
    pub width: u32,
    pub height: u32,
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
            return Err(TextError::AtlasFull { width: w, height: h });
        }

        if self.cursor_x + pw > self.width {
            self.cursor_x = 0;
            self.cursor_y += self.shelf_height;
            self.shelf_height = 0;
        }

        if self.cursor_y + ph > self.height {
            return Err(TextError::AtlasFull { width: w, height: h });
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

/// Dirty atlas payload: the full R8 buffer plus the (x, y, w, h) bounding box
/// written since the last upload.
pub type AtlasDirty<'a> = (&'a [u8], (u32, u32, u32, u32));

/// Pure-Rust shaping and rasterization engine (`cosmic-text` = `rustybuzz` + `swash`).
pub struct TextEngine {
    pub font_system: FontSystem,
    pub swash_cache: SwashCache,
    pub r8_packer: ShelfPacker,
    pub r8_pixels: Vec<u8>,
    pub r8_dirty: bool,
    /// Bounding box of pixels written since the last upload: (x, y, w, h).
    pub r8_dirty_rect: Option<(u32, u32, u32, u32)>,
    pub atlas_reset_happened: bool,
    atlas_size: u32,
    cache: HashMap<(u32, u32, bool, bool), Option<CachedGlyph>>,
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
        Self {
            font_system,
            swash_cache: SwashCache::new(),
            r8_packer: ShelfPacker::new(atlas_size, atlas_size),
            r8_pixels: vec![0u8; (atlas_size * atlas_size) as usize],
            r8_dirty: false,
            r8_dirty_rect: None,
            atlas_reset_happened: false,
            atlas_size,
            cache: HashMap::new(),
        }
    }

    /// Clears the glyph atlas and cache so new glyphs/sizes can be packed cleanly.
    pub fn reset_atlas(&mut self) {
        self.r8_packer.reset();
        self.r8_pixels.fill(0);
        self.cache.clear();
        self.r8_dirty = true;
        self.r8_dirty_rect = Some((0, 0, self.atlas_size, self.atlas_size));
        self.atlas_reset_happened = true;
    }

    /// Side length of the square R8 atlas.
    pub fn atlas_size(&self) -> u32 {
        self.atlas_size
    }

    /// Returns the number of loaded font faces in `fontdb`.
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

    /// Rasterizes `codepoint` at `font_px` into the `R8` atlas on demand.
    pub fn get_or_rasterize(
        &mut self,
        codepoint: u32,
        font_px: f32,
        bold: bool,
        italic: bool,
    ) -> Option<CachedGlyph> {
        let ch = char::from_u32(codepoint)?;
        if ch == ' ' || ch.is_control() {
            return None;
        }
        let size_key = font_px.round() as u32;
        if let Some(&cached) = self.cache.get(&(codepoint, size_key, bold, italic)) {
            return cached;
        }

        let line_h = (font_px * 1.32).ceil();
        let metrics = Metrics::new(font_px, line_h);
        let mut buffer = Buffer::new(&mut self.font_system, metrics);
        let mut s = [0u8; 4];
        let text = ch.encode_utf8(&mut s);
        let attrs = Attrs::new()
            .family(Family::Name("JetBrains Mono"))
            .weight(if bold { Weight::BOLD } else { Weight::NORMAL })
            .style(if italic { Style::Italic } else { Style::Normal });
        buffer.set_text(text, &attrs, Shaping::Advanced, None);
        buffer.shape_until_scroll(&mut self.font_system, false);

        let mut result = None;
        if let Some(run) = buffer.layout_runs().next()
            && let Some(glyph) = run.glyphs.first()
        {
            let phys = glyph.physical((0.0, 0.0), 1.0);
            if let Some(img) = self.swash_cache.get_image(&mut self.font_system, phys.cache_key)
                && img.placement.width > 0
                && img.placement.height > 0
            {
                let w = img.placement.width;
                let h = img.placement.height;
                let alloc_res = match self.r8_packer.alloc(w, h) {
                    Ok(v) => Ok(v),
                    Err(TextError::AtlasFull { .. }) => {
                        self.r8_packer.reset();
                        self.r8_pixels.fill(0);
                        self.cache.clear();
                        self.r8_dirty = true;
                        self.r8_dirty_rect = Some((0, 0, self.atlas_size, self.atlas_size));
                        self.atlas_reset_happened = true;
                        self.r8_packer.alloc(w, h)
                    }
                };
                if let Ok((ax, ay, uv)) = alloc_res {
                    for row in 0..h {
                        let dst_start = ((ay + row) * self.atlas_size + ax) as usize;
                        let src_start = (row * w) as usize;
                        for col in 0..w as usize {
                            let alpha = match img.content {
                                SwashContent::Mask => img.data[src_start + col],
                                SwashContent::Color | SwashContent::SubpixelMask => {
                                    img.data[(src_start + col) * 4 + 3]
                                }
                            };
                            self.r8_pixels[dst_start + col] = alpha;
                        }
                    }
                    self.r8_dirty = true;
                    self.r8_dirty_rect = Some(match self.r8_dirty_rect {
                        Some((x0, y0, x1, y1)) => (
                            x0.min(ax),
                            y0.min(ay),
                            x1.max(ax + w),
                            y1.max(ay + h),
                        ),
                        None => (ax, ay, ax + w, ay + h),
                    });
                    result = Some(CachedGlyph {
                        uv,
                        left: img.placement.left,
                        top: img.placement.top,
                        width: w,
                        height: h,
                    });
                }
            }
        }

        self.cache.insert((codepoint, size_key, bold, italic), result);
        result
    }

    /// Returns the full atlas plus the dirty bounding box (x, y, w, h) since the
    /// last upload, so only the changed region has to reach the GPU.
    pub fn dirty_atlas(&self) -> Option<AtlasDirty<'_>> {
        if self.r8_dirty {
            let rect = self
                .r8_dirty_rect
                .unwrap_or((0, 0, self.atlas_size, self.atlas_size));
            Some((&self.r8_pixels, rect))
        } else {
            None
        }
    }

    /// Marks the dirty `R8` atlas region as successfully uploaded to the GPU.
    pub fn mark_atlas_uploaded(&mut self) {
        self.r8_dirty = false;
        self.r8_dirty_rect = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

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
}
