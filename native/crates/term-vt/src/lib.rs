//! Safe wrapper around `libghostty-vt` 1.0 C ABI and terminal grid state.

use std::sync::Arc;

use thiserror::Error;

/// Errors returned by the VT state machine.
#[derive(Debug, Error)]
pub enum VtError {
    #[error("invalid terminal dimensions: {cols}x{rows}")]
    InvalidSize { cols: u16, rows: u16 },
    #[error("libghostty-vt call failed (code {0})")]
    NativeInit(i32),
}

/// Maximum clipboard text size accepted from a program, in bytes (256 KiB).
pub const CLIPBOARD_TEXT_MAX_BYTES: usize = 256 * 1024;

/// Receives text a program asked to place on the clipboard (OSC 52).
///
/// Returning false denies the write. The sink runs synchronously on the VT
/// write path, so it must not re-enter the terminal.
pub type ClipboardTextSink = dyn Fn(&str) -> bool + Send + Sync;

/// Packed RGBA8 color.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Rgba8 {
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
}

impl Rgba8 {
    pub const fn new(r: u8, g: u8, b: u8, a: u8) -> Self {
        Self { r, g, b, a }
    }

    pub const fn to_u32(self) -> u32 {
        (self.r as u32)
            | ((self.g as u32) << 8)
            | ((self.b as u32) << 16)
            | ((self.a as u32) << 24)
    }
}

/// Bitflags for cell text decorations and cursor state.
pub mod cell_flags {
    pub const BOLD: u32 = 1 << 0;
    pub const ITALIC: u32 = 1 << 1;
    pub const UNDERLINE: u32 = 1 << 2;
    pub const CURLY_UNDERLINE: u32 = 1 << 3;
    pub const STRIKETHROUGH: u32 = 1 << 4;
    pub const CURSOR: u32 = 1 << 5;
    pub const WIDE_CONTINUATION: u32 = 1 << 6;
    pub const WIDE_LEAD: u32 = 1 << 7;
    pub const CURSOR_BAR: u32 = 1 << 8;
    pub const SELECTED: u32 = 1 << 10;
    pub const INVERSE: u32 = 1 << 9;
}

/// Modifier bitflags matching `GHOSTTY_MODS_*` in `ghostty/vt/key/event.h`.
pub mod key_mods {
    pub const SHIFT: u16 = 1 << 0;
    pub const CTRL: u16 = 1 << 1;
    pub const ALT: u16 = 1 << 2;
    pub const SUPER: u16 = 1 << 3;
    pub const CAPS_LOCK: u16 = 1 << 4;
    pub const NUM_LOCK: u16 = 1 << 5;
}

/// Render-ready terminal cell snapshot.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct VtCell {
    pub codepoint: u32,
    pub fg: Rgba8,
    pub bg: Rgba8,
    pub flags: u32,
}

impl Default for VtCell {
    fn default() -> Self {
        Self {
            codepoint: b' ' as u32,
            fg: Rgba8::new(0xE5, 0xE9, 0xF0, 0xFF),
            bg: Rgba8::new(0x00, 0x00, 0x00, 0xFF),
            flags: 0,
        }
    }
}

/// Render-ready Kitty graphics placement in viewport coordinates.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct KittyImagePlacement {
    pub image_id: u32,
    pub generation: u64,
    pub layer: i32,
    pub z: i32,
    pub viewport_col: i32,
    pub viewport_row: i32,
    pub cell_offset_x: u32,
    pub cell_offset_y: u32,
    pub pixel_width: u32,
    pub pixel_height: u32,
    pub source_x: u32,
    pub source_y: u32,
    pub source_width: u32,
    pub source_height: u32,
}

/// Decoded RGBA8 pixel buffer for a Kitty graphics image.
#[derive(Debug, Clone)]
pub struct KittyImagePixels {
    pub image_id: u32,
    pub width: u32,
    pub height: u32,
    pub rgba: Vec<u8>,
}

/// C ABI bindings for `libghostty-vt` 1.0 (enabled when `ghostty-ffi` feature is active).
#[cfg(feature = "ghostty-ffi")]
pub mod ffi {
    use core::ffi::c_void;

    pub type GhosttyResult = i32;
    pub type GhosttyTerminal = *mut c_void;
    pub type GhosttyRenderState = *mut c_void;
    pub type GhosttyRenderStateRowIterator = *mut c_void;
    pub type GhosttyRenderStateRowCells = *mut c_void;
    pub type GhosttyRenderStateImageIterator = *mut c_void;
    pub type GhosttyKittyGraphics = *mut c_void;
    pub type GhosttyKittyGraphicsImage = *mut c_void;
    pub type GhosttyKeyEncoder = *mut c_void;
    pub type GhosttyKeyEvent = *mut c_void;
    pub type GhosttyCell = u64;
    pub type GhosttyRow = u64;

    pub const GHOSTTY_SUCCESS: GhosttyResult = 0;
    pub const GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN: i32 = 6;
    pub const GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING: i32 = 11;
    pub const GHOSTTY_TERMINAL_DATA_MODE: i32 = 37;
    pub const GHOSTTY_TERMINAL_OPT_SELECTION: i32 = 22;
    pub const GHOSTTY_TERMINAL_OPT_USERDATA: i32 = 1;
    pub const GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE: i32 = 27;
    pub const GHOSTTY_CLIPBOARD_LOCATION_STANDARD: i32 = 0;
    pub const GHOSTTY_CLIPBOARD_LOCATION_SELECTION: i32 = 1;
    pub const GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS: i32 = 0;
    pub const GHOSTTY_CLIPBOARD_WRITE_RESULT_DENIED: i32 = 1;
    pub const GHOSTTY_POINT_TAG_VIEWPORT: i32 = 1;
    pub const GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_SELECTED: i32 = 7;
    /// DEC private mode 1 (DECCKM), packed by ghostty_mode_new(1, false).
    pub const GHOSTTY_MODE_CURSOR_KEYS: u16 = 1;
    pub const GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS: i32 = 30;
    pub const GHOSTTY_TERMINAL_SCREEN_ALTERNATE: i32 = 1;
    pub const GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA: i32 = 2;

    pub const GHOSTTY_RENDER_STATE_DATA_DIRTY: i32 = 3;
    pub const GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR: i32 = 4;
    pub const GHOSTTY_RENDER_STATE_DATA_CURSOR: i32 = 18;
    pub const GHOSTTY_RENDER_STATE_DATA_IMAGE_ITERATOR: i32 = 22;
    pub const GHOSTTY_RENDER_STATE_DATA_IMAGE_PLACEMENTS_GENERATION: i32 = 23;
    pub const GHOSTTY_IMAGE_PROTOCOL_KITTY: i32 = 0;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_PROTOCOL: i32 = 1;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_ID: i32 = 2;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_GENERATION: i32 = 3;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_LAYER: i32 = 4;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_Z: i32 = 5;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_COL: i32 = 6;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_ROW: i32 = 7;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_X: i32 = 10;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_Y: i32 = 11;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_WIDTH: i32 = 12;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_HEIGHT: i32 = 13;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_X: i32 = 14;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_Y: i32 = 15;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_WIDTH: i32 = 16;
    pub const GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_HEIGHT: i32 = 17;
    pub const GHOSTTY_KITTY_IMAGE_FORMAT_RGB: i32 = 0;
    pub const GHOSTTY_KITTY_IMAGE_FORMAT_RGBA: i32 = 1;
    pub const GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA: i32 = 3;
    pub const GHOSTTY_KITTY_IMAGE_FORMAT_GRAY: i32 = 4;
    pub const GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_WIDTH: i32 = 3;
    pub const GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_HEIGHT: i32 = 4;
    pub const GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_FORMAT: i32 = 5;
    pub const GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_PIXELS: i32 = 7;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyString {
        pub ptr: *const u8,
        pub len: usize,
    }
    pub const GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY: i32 = 1;
    pub const GHOSTTY_RENDER_STATE_ROW_DATA_RAW: i32 = 2;
    pub const GHOSTTY_RENDER_STATE_ROW_DATA_CELLS: i32 = 3;
    pub const GHOSTTY_ROW_DATA_SEMANTIC_PROMPT: i32 = 6;
    pub const GHOSTTY_ROW_SEMANTIC_NONE: i32 = 0;
    pub const GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW: i32 = 1;
    pub const GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE: i32 = 2;
    pub const GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR: i32 = 5;
    pub const GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR: i32 = 6;
    pub const GHOSTTY_CELL_DATA_CODEPOINT: i32 = 1;
    pub const GHOSTTY_CELL_DATA_WIDE: i32 = 3;
    pub const GHOSTTY_CELL_WIDE_WIDE: i32 = 1;
    pub const GHOSTTY_CELL_WIDE_SPACER_TAIL: i32 = 2;
    pub const GHOSTTY_STYLE_FLAG_BOLD: u16 = 1 << 0;
    pub const GHOSTTY_STYLE_FLAG_ITALIC: u16 = 1 << 1;
    pub const GHOSTTY_STYLE_FLAG_INVERSE: u16 = 1 << 4;
    pub const GHOSTTY_STYLE_FLAG_STRIKETHROUGH: u16 = 1 << 6;
    pub const GHOSTTY_STYLE_UNDERLINE_SHIFT: u16 = 8;
    pub const GHOSTTY_STYLE_UNDERLINE_MASK: u16 = 0x7 << 8;
    pub const GHOSTTY_SGR_UNDERLINE_CURLY: u16 = 3;

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyStyle {
        pub fg_color: [u8; 4],
        pub bg_color: [u8; 4],
        pub underline_color: [u8; 4],
        pub flags: u16,
        pub reserved: u16,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyColorRgb {
        pub r: u8,
        pub g: u8,
        pub b: u8,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyRenderStateCursor {
        pub size: usize,
        pub viewport_has_value: bool,
        pub viewport_x: u16,
        pub viewport_y: u16,
        pub wide_tail: bool,
        pub visible: bool,
        pub blinking: bool,
        pub password_input: bool,
        pub visual_style: i32,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub union GhosttyTerminalScrollViewportValue {
        pub delta: isize,
        pub row: usize,
        pub delta_prompt: isize,
        pub _padding: [u64; 2],
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyTerminalModeConfig {
        pub mode: u16,
        pub value: bool,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyPointCoordinate {
        pub x: u16,
        pub y: u32,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub union GhosttyPointValue {
        pub coordinate: GhosttyPointCoordinate,
        pub _padding: [u64; 2],
    }

    impl Default for GhosttyPointValue {
        fn default() -> Self {
            GhosttyPointValue { _padding: [0; 2] }
        }
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyPoint {
        pub tag: i32,
        pub value: GhosttyPointValue,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttyGridRef {
        pub node: *mut c_void,
        pub x: u16,
        pub y: u16,
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct GhosttySelection {
        pub start: GhosttyGridRef,
        pub end: GhosttyGridRef,
        pub rectangle: bool,
    }

    /// One MIME representation of a clipboard write (GhosttyClipboardContent).
    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GhosttyClipboardContent {
        pub mime: GhosttyString,
        pub data: GhosttyString,
    }

    /// Reply to a clipboard write (GhosttyClipboardWriteReply, sized struct).
    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GhosttyClipboardWriteReply {
        pub size: usize,
        pub result: i32,
        pub remember: bool,
    }

    /// A program's clipboard write request (GhosttyClipboardWrite).
    ///
    /// Borrowed for the duration of the clipboard-write callback only.
    #[repr(C)]
    pub struct GhosttyClipboardWrite {
        pub location: i32,
        pub contents: *const GhosttyClipboardContent,
        pub contents_len: usize,
        pub name: GhosttyString,
        pub granted: bool,
        pub can_remember: bool,
        pub ctx: *const c_void,
        pub reply: Option<
            unsafe extern "C" fn(
                write: *const GhosttyClipboardWrite,
                reply: *const GhosttyClipboardWriteReply,
            ),
        >,
    }

    /// C callback type for GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE.
    pub type GhosttyTerminalClipboardWriteFn = unsafe extern "C" fn(
        terminal: GhosttyTerminal,
        userdata: *mut c_void,
        write: *const GhosttyClipboardWrite,
    );

    // The C header freezes these layouts: 64 bytes for the write request on
    // 64-bit targets and a 16-byte sized reply struct.
    #[cfg(target_pointer_width = "64")]
    const _: () = {
        assert!(core::mem::size_of::<GhosttyClipboardContent>() == 32);
        assert!(core::mem::size_of::<GhosttyClipboardWriteReply>() == 16);
        assert!(core::mem::offset_of!(GhosttyClipboardWriteReply, result) == 8);
        assert!(core::mem::offset_of!(GhosttyClipboardWriteReply, remember) == 12);
        assert!(core::mem::size_of::<GhosttyClipboardWrite>() == 64);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, location) == 0);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, contents) == 8);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, contents_len) == 16);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, name) == 24);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, granted) == 40);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, can_remember) == 41);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, ctx) == 48);
        assert!(core::mem::offset_of!(GhosttyClipboardWrite, reply) == 56);
    };

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GhosttyTerminalSelectWordOptions {
        pub size: usize,
        pub grid_ref: GhosttyGridRef,
        pub boundary_codepoints: *const u32,
        pub boundary_codepoints_len: usize,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GhosttyTerminalSelectLineOptions {
        pub size: usize,
        pub grid_ref: GhosttyGridRef,
        pub whitespace: *const u32,
        pub whitespace_len: usize,
        pub semantic_prompt_boundary: bool,
    }

    #[repr(C)]
    #[derive(Clone, Copy)]
    pub struct GhosttyTerminalScrollViewport {
        pub tag: i32,
        pub value: GhosttyTerminalScrollViewportValue,
    }

    unsafe extern "C" {
        pub fn ghostty_terminal_new(
            allocator: *const c_void,
            terminal: *mut GhosttyTerminal,
            cols: u16,
            rows: u16,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_free(terminal: GhosttyTerminal);
        pub fn ghostty_terminal_resize(
            terminal: GhosttyTerminal,
            cols: u16,
            rows: u16,
            cell_width_px: u32,
            cell_height_px: u32,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_vt_write(terminal: GhosttyTerminal, data: *const u8, len: usize);
        pub fn ghostty_terminal_scroll_viewport(
            terminal: GhosttyTerminal,
            behavior: GhosttyTerminalScrollViewport,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_get(
            terminal: GhosttyTerminal,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_set(
            terminal: GhosttyTerminal,
            option: i32,
            value: *mut c_void,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_grid_ref(
            terminal: GhosttyTerminal,
            point: GhosttyPoint,
            out: *mut GhosttyGridRef,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_select_word(
            terminal: GhosttyTerminal,
            options: *const GhosttyTerminalSelectWordOptions,
            out: *mut GhosttySelection,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_select_line(
            terminal: GhosttyTerminal,
            options: *const GhosttyTerminalSelectLineOptions,
            out: *mut GhosttySelection,
        ) -> GhosttyResult;
        pub fn ghostty_terminal_select_all(
            terminal: GhosttyTerminal,
            out: *mut GhosttySelection,
        ) -> GhosttyResult;

        pub fn ghostty_render_state_new(
            allocator: *const c_void,
            state: *mut GhosttyRenderState,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_free(state: GhosttyRenderState);
        pub fn ghostty_render_state_update(
            state: GhosttyRenderState,
            terminal: GhosttyTerminal,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_clean(state: GhosttyRenderState) -> GhosttyResult;
        pub fn ghostty_render_state_get(
            state: GhosttyRenderState,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;

        pub fn ghostty_render_state_row_iterator_new(
            allocator: *const c_void,
            out_iterator: *mut GhosttyRenderStateRowIterator,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_row_iterator_free(iterator: GhosttyRenderStateRowIterator);
        pub fn ghostty_render_state_row_iterator_next(
            iterator: GhosttyRenderStateRowIterator,
        ) -> bool;
        pub fn ghostty_render_state_row_get(
            iterator: GhosttyRenderStateRowIterator,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;

        pub fn ghostty_render_state_row_cells_new(
            allocator: *const c_void,
            out_cells: *mut GhosttyRenderStateRowCells,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_row_cells_free(cells: GhosttyRenderStateRowCells);
        pub fn ghostty_render_state_row_cells_next(cells: GhosttyRenderStateRowCells) -> bool;
        pub fn ghostty_render_state_row_cells_get(
            cells: GhosttyRenderStateRowCells,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_row_cells_get_multi(
            cells: GhosttyRenderStateRowCells,
            count: usize,
            keys: *const i32,
            values: *mut *mut c_void,
            out_written: *mut usize,
        ) -> GhosttyResult;
        pub fn ghostty_cell_get(cell: GhosttyCell, data: i32, out: *mut c_void) -> GhosttyResult;
        pub fn ghostty_cell_get_multi(
            cell: GhosttyCell,
            count: usize,
            keys: *const i32,
            values: *mut *mut c_void,
            out_written: *mut usize,
        ) -> GhosttyResult;
        pub fn ghostty_row_get(row: GhosttyRow, data: i32, out: *mut c_void) -> GhosttyResult;

        pub fn ghostty_render_state_image_iterator_new(
            allocator: *const c_void,
            out_iterator: *mut GhosttyRenderStateImageIterator,
        ) -> GhosttyResult;
        pub fn ghostty_render_state_image_iterator_free(iterator: GhosttyRenderStateImageIterator);
        pub fn ghostty_render_state_image_iterator_next(
            iterator: GhosttyRenderStateImageIterator,
        ) -> bool;
        pub fn ghostty_render_state_image_get(
            iterator: GhosttyRenderStateImageIterator,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;

        pub fn ghostty_kitty_graphics_image(
            graphics: GhosttyKittyGraphics,
            image_id: u32,
        ) -> GhosttyKittyGraphicsImage;
        pub fn ghostty_kitty_graphics_image_get(
            image: GhosttyKittyGraphicsImage,
            data: i32,
            out: *mut c_void,
        ) -> GhosttyResult;

        pub fn ghostty_key_encoder_new(
            allocator: *const c_void,
            encoder: *mut GhosttyKeyEncoder,
        ) -> GhosttyResult;
        pub fn ghostty_key_encoder_free(encoder: GhosttyKeyEncoder);
        pub fn ghostty_key_encoder_set_from_terminal(
            encoder: GhosttyKeyEncoder,
            terminal: GhosttyTerminal,
        ) -> GhosttyResult;
        pub fn ghostty_key_encoder_encode(
            encoder: GhosttyKeyEncoder,
            event: GhosttyKeyEvent,
            buf: *mut u8,
            buf_len: usize,
            out_written: *mut usize,
        ) -> GhosttyResult;

        pub fn ghostty_key_event_new(
            allocator: *const c_void,
            event: *mut GhosttyKeyEvent,
        ) -> GhosttyResult;
        pub fn ghostty_key_event_free(event: GhosttyKeyEvent);
        pub fn ghostty_key_event_set_action(
            event: GhosttyKeyEvent,
            action: i32,
        ) -> GhosttyResult;
        pub fn ghostty_key_event_set_key(event: GhosttyKeyEvent, key: i32) -> GhosttyResult;
        pub fn ghostty_key_event_set_mods(event: GhosttyKeyEvent, mods: u16) -> GhosttyResult;
        pub fn ghostty_key_event_set_utf8(
            event: GhosttyKeyEvent,
            utf8: GhosttyString,
        ) -> GhosttyResult;
        pub fn ghostty_key_event_set_unshifted_codepoint(
            event: GhosttyKeyEvent,
            codepoint: u32,
        ) -> GhosttyResult;
    }
}

/// Terminal state machine facade backed by `libghostty-vt` 1.0.
pub struct VtTerminal {
    cols: u16,
    rows: u16,
    #[cfg(not(feature = "ghostty-ffi"))]
    cursor_col: u16,
    #[cfg(not(feature = "ghostty-ffi"))]
    cursor_row: u16,
    cells: Vec<VtCell>,
    /// Monotonic per-row revision, bumped whenever visible row content changes.
    /// Render caches compare this instead of re-shaping the whole screen.
    row_revisions: Vec<u64>,
    dirty: bool,
    needs_sync: bool,
    #[cfg(feature = "ghostty-ffi")]
    raw: ffi::GhosttyTerminal,
    #[cfg(feature = "ghostty-ffi")]
    render_state: ffi::GhosttyRenderState,
    #[cfg(feature = "ghostty-ffi")]
    row_iter: ffi::GhosttyRenderStateRowIterator,
    #[cfg(feature = "ghostty-ffi")]
    row_cells: ffi::GhosttyRenderStateRowCells,
    #[cfg(feature = "ghostty-ffi")]
    image_iter: ffi::GhosttyRenderStateImageIterator,
    #[cfg(feature = "ghostty-ffi")]
    key_encoder: ffi::GhosttyKeyEncoder,
    #[cfg(feature = "ghostty-ffi")]
    key_event: ffi::GhosttyKeyEvent,
    #[cfg(feature = "ghostty-ffi")]
    last_image_gen: u64,
    #[cfg(feature = "ghostty-ffi")]
    last_cursor: Option<(u16, u16)>,
    selection_active: bool,
    /// Viewport cell where the current drag selection started.
    selection_anchor: Option<(u16, u16)>,
    /// Owns the userdata pointer installed on the raw terminal; boxed so its
    /// address stays fixed while the terminal moves.
    #[cfg(feature = "ghostty-ffi")]
    clipboard_ctx: Box<ClipboardCtx>,
}

// SAFETY: `VtTerminal` owns its opaque `libghostty-vt` handles exclusively and is guarded by `Mutex`.
#[cfg(feature = "ghostty-ffi")]
unsafe impl Send for VtTerminal {}

/// Per-terminal state behind GHOSTTY_TERMINAL_OPT_USERDATA.
///
/// Heap-allocated so its address is stable across `VtTerminal` moves; the
/// native terminal keeps this pointer for every callback it invokes.
#[cfg(feature = "ghostty-ffi")]
struct ClipboardCtx {
    sink: Option<Arc<ClipboardTextSink>>,
}

/// Clipboard-write callback for GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE (OSC 52).
///
/// Runs synchronously inside `ghostty_terminal_vt_write`: it must not panic and
/// must answer every request, because returning without a reply denies it.
#[cfg(feature = "ghostty-ffi")]
unsafe extern "C" fn clipboard_write_callback(
    _terminal: ffi::GhosttyTerminal,
    userdata: *mut core::ffi::c_void,
    write: *const ffi::GhosttyClipboardWrite,
) {
    // SAFETY: `write` is borrowed for the duration of this callback.
    let result = unsafe { clipboard_write_result(userdata, write) };
    let Some(request) = (unsafe { write.as_ref() }) else {
        return;
    };
    let Some(reply_fn) = request.reply else {
        return;
    };
    let reply = ffi::GhosttyClipboardWriteReply {
        size: core::mem::size_of::<ffi::GhosttyClipboardWriteReply>(),
        result,
        remember: false,
    };
    // SAFETY: the request is live here and the reply is borrowed for the call.
    unsafe { reply_fn(request, &reply) };
}

/// Registers the clipboard-write callback and its userdata on the raw terminal.
///
/// Clipboard reads are deliberately left unbound: the library then refuses
/// OSC 52 reads instead of exposing the device clipboard to the remote shell.
#[cfg(feature = "ghostty-ffi")]
unsafe fn install_clipboard_write(terminal: ffi::GhosttyTerminal, ctx: &ClipboardCtx) {
    let callback: ffi::GhosttyTerminalClipboardWriteFn = clipboard_write_callback;
    let userdata = (core::ptr::from_ref(ctx) as *mut ClipboardCtx).cast::<core::ffi::c_void>();
    unsafe {
        let _ = ffi::ghostty_terminal_set(terminal, ffi::GHOSTTY_TERMINAL_OPT_USERDATA, userdata);
        let _ = ffi::ghostty_terminal_set(
            terminal,
            ffi::GHOSTTY_TERMINAL_OPT_CLIPBOARD_WRITE,
            callback as *const () as *mut core::ffi::c_void,
        );
    }
}

/// Decides the reply for one clipboard write request.
///
/// Accepts only the standard and selection destinations. Among the
/// representations, the first text/* entry that is valid UTF-8 and at most
/// CLIPBOARD_TEXT_MAX_BYTES long is offered to the sink; everything else,
/// including a missing sink, is denied.
#[cfg(feature = "ghostty-ffi")]
unsafe fn clipboard_write_result(
    userdata: *mut core::ffi::c_void,
    write: *const ffi::GhosttyClipboardWrite,
) -> i32 {
    let denied = ffi::GHOSTTY_CLIPBOARD_WRITE_RESULT_DENIED;
    // SAFETY: `write` is borrowed for the duration of the callback.
    let Some(request) = (unsafe { write.as_ref() }) else {
        return denied;
    };
    if !matches!(
        request.location,
        ffi::GHOSTTY_CLIPBOARD_LOCATION_STANDARD | ffi::GHOSTTY_CLIPBOARD_LOCATION_SELECTION
    ) || userdata.is_null()
        || request.contents.is_null()
        || request.contents_len == 0
    {
        return denied;
    }
    // SAFETY: userdata is the ClipboardCtx installed in VtTerminal::new, which
    // outlives the raw terminal; contents holds contents_len entries for the
    // duration of the callback.
    let ctx = unsafe { &*(userdata as *const ClipboardCtx) };
    let Some(sink) = ctx.sink.as_deref() else {
        return denied;
    };
    let contents = unsafe { core::slice::from_raw_parts(request.contents, request.contents_len) };
    for content in contents {
        // SAFETY: both strings are owned by the request and borrowed with it.
        let Some(mime) = (unsafe { ghostty_string(content.mime) }) else {
            continue;
        };
        if !mime.starts_with(b"text/") {
            continue;
        }
        let Some(data) = (unsafe { ghostty_string(content.data) }) else {
            continue;
        };
        if data.len() > CLIPBOARD_TEXT_MAX_BYTES {
            continue;
        }
        let Ok(text) = core::str::from_utf8(data) else {
            continue;
        };
        return if sink(text) {
            ffi::GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS
        } else {
            denied
        };
    }
    denied
}

/// Borrowed bytes behind a C string, valid only while its request is.
#[cfg(feature = "ghostty-ffi")]
unsafe fn ghostty_string<'a>(string: ffi::GhosttyString) -> Option<&'a [u8]> {
    if string.len == 0 {
        return Some(&[]);
    }
    if string.ptr.is_null() {
        return None;
    }
    Some(unsafe { core::slice::from_raw_parts(string.ptr, string.len) })
}

impl VtTerminal {
    /// Creates a new terminal grid with `cols` x `rows` dimensions.
    pub fn new(cols: u16, rows: u16) -> Result<Self, VtError> {
        if cols == 0 || rows == 0 {
            return Err(VtError::InvalidSize { cols, rows });
        }

        #[cfg(feature = "ghostty-ffi")]
        let (raw, render_state, row_iter, row_cells, image_iter, key_encoder, key_event) = {
            let mut term: ffi::GhosttyTerminal = core::ptr::null_mut();
            let rc = unsafe { ffi::ghostty_terminal_new(core::ptr::null(), &mut term, cols, rows) };
            if rc != ffi::GHOSTTY_SUCCESS || term.is_null() {
                return Err(VtError::NativeInit(rc));
            }
            let mut rs: ffi::GhosttyRenderState = core::ptr::null_mut();
            let rc2 = unsafe { ffi::ghostty_render_state_new(core::ptr::null(), &mut rs) };
            if rc2 != ffi::GHOSTTY_SUCCESS || rs.is_null() {
                unsafe { ffi::ghostty_terminal_free(term) };
                return Err(VtError::NativeInit(rc2));
            }
            let mut ri: ffi::GhosttyRenderStateRowIterator = core::ptr::null_mut();
            let rc3 =
                unsafe { ffi::ghostty_render_state_row_iterator_new(core::ptr::null(), &mut ri) };
            if rc3 != ffi::GHOSTTY_SUCCESS || ri.is_null() {
                unsafe {
                    ffi::ghostty_render_state_free(rs);
                    ffi::ghostty_terminal_free(term);
                }
                return Err(VtError::NativeInit(rc3));
            }
            let mut rcells: ffi::GhosttyRenderStateRowCells = core::ptr::null_mut();
            let rc4 =
                unsafe { ffi::ghostty_render_state_row_cells_new(core::ptr::null(), &mut rcells) };
            if rc4 != ffi::GHOSTTY_SUCCESS || rcells.is_null() {
                unsafe {
                    ffi::ghostty_render_state_row_iterator_free(ri);
                    ffi::ghostty_render_state_free(rs);
                    ffi::ghostty_terminal_free(term);
                }
                return Err(VtError::NativeInit(rc4));
            }
            let mut ii: ffi::GhosttyRenderStateImageIterator = core::ptr::null_mut();
            let rc5 =
                unsafe { ffi::ghostty_render_state_image_iterator_new(core::ptr::null(), &mut ii) };
            if rc5 != ffi::GHOSTTY_SUCCESS || ii.is_null() {
                unsafe {
                    ffi::ghostty_render_state_row_cells_free(rcells);
                    ffi::ghostty_render_state_row_iterator_free(ri);
                    ffi::ghostty_render_state_free(rs);
                    ffi::ghostty_terminal_free(term);
                }
                return Err(VtError::NativeInit(rc5));
            }
            let mut ke: ffi::GhosttyKeyEncoder = core::ptr::null_mut();
            let rc6 = unsafe { ffi::ghostty_key_encoder_new(core::ptr::null(), &mut ke) };
            if rc6 != ffi::GHOSTTY_SUCCESS || ke.is_null() {
                unsafe {
                    ffi::ghostty_render_state_image_iterator_free(ii);
                    ffi::ghostty_render_state_row_cells_free(rcells);
                    ffi::ghostty_render_state_row_iterator_free(ri);
                    ffi::ghostty_render_state_free(rs);
                    ffi::ghostty_terminal_free(term);
                }
                return Err(VtError::NativeInit(rc6));
            }
            let mut kev: ffi::GhosttyKeyEvent = core::ptr::null_mut();
            let rc7 = unsafe { ffi::ghostty_key_event_new(core::ptr::null(), &mut kev) };
            if rc7 != ffi::GHOSTTY_SUCCESS || kev.is_null() {
                unsafe {
                    ffi::ghostty_key_encoder_free(ke);
                    ffi::ghostty_render_state_image_iterator_free(ii);
                    ffi::ghostty_render_state_row_cells_free(rcells);
                    ffi::ghostty_render_state_row_iterator_free(ri);
                    ffi::ghostty_render_state_free(rs);
                    ffi::ghostty_terminal_free(term);
                }
                return Err(VtError::NativeInit(rc7));
            }
            (term, rs, ri, rcells, ii, ke, kev)
        };

        let len = (cols as usize) * (rows as usize);
        let vt = Self {
            cols,
            rows,
            #[cfg(not(feature = "ghostty-ffi"))]
            cursor_col: 0,
            #[cfg(not(feature = "ghostty-ffi"))]
            cursor_row: 0,
            cells: vec![VtCell::default(); len],
            row_revisions: vec![0; rows as usize],
            dirty: true,
            needs_sync: false,
            #[cfg(feature = "ghostty-ffi")]
            raw,
            #[cfg(feature = "ghostty-ffi")]
            render_state,
            #[cfg(feature = "ghostty-ffi")]
            row_iter,
            #[cfg(feature = "ghostty-ffi")]
            row_cells,
            #[cfg(feature = "ghostty-ffi")]
            image_iter,
            #[cfg(feature = "ghostty-ffi")]
            key_encoder,
            #[cfg(feature = "ghostty-ffi")]
            key_event,
            #[cfg(feature = "ghostty-ffi")]
            last_image_gen: 0,
            #[cfg(feature = "ghostty-ffi")]
            last_cursor: None,
            selection_active: false,
            selection_anchor: None,
            #[cfg(feature = "ghostty-ffi")]
            clipboard_ctx: Box::new(ClipboardCtx { sink: None }),
        };
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            install_clipboard_write(vt.raw, &vt.clipboard_ctx);
        }
        Ok(vt)
    }

    /// Feeds raw VT/ANSI byte stream into the terminal parser.
    /// Defers `sync_render_state()` until frame synthesis (`build_frame`) so bursty
    /// reads coalesce into a single render-state update per frame.
    pub fn write_bytes(&mut self, bytes: &[u8]) {
        if bytes.is_empty() {
            return;
        }
        #[cfg(feature = "ghostty-ffi")]
        {
            unsafe {
                ffi::ghostty_terminal_vt_write(self.raw, bytes.as_ptr(), bytes.len());
            }
            self.needs_sync = true;
        }

        #[cfg(not(feature = "ghostty-ffi"))]
        {
            let text = String::from_utf8_lossy(bytes);
            for ch in text.chars() {
                match ch {
                    '\n' => {
                        self.cursor_col = 0;
                        if self.cursor_row + 1 < self.rows {
                            self.cursor_row += 1;
                        }
                    }
                    '\r' => {
                        self.cursor_col = 0;
                    }
                    c if !c.is_control() => {
                        let idx = (self.cursor_row as usize) * (self.cols as usize)
                            + (self.cursor_col as usize);
                        if let Some(cell) = self.cells.get_mut(idx) {
                            cell.codepoint = c as u32;
                            self.dirty = true;
                        }
                        if self.cursor_col + 1 < self.cols {
                            self.cursor_col += 1;
                        }
                    }
                    _ => {}
                }
            }
        }
    }

    /// Installs the sink for program-requested clipboard text (OSC 52 writes).
    ///
    /// The sink runs synchronously on the VT write path and returns whether the
    /// write succeeded; returning false denies it. Clipboard reads are never
    /// supported, so remote programs can only write.
    #[cfg(feature = "ghostty-ffi")]
    pub fn set_clipboard_text_sink(&mut self, sink: Arc<ClipboardTextSink>) {
        self.clipboard_ctx.sink = Some(sink);
    }

    /// Clipboard writes are unsupported without the native VT backend.
    #[cfg(not(feature = "ghostty-ffi"))]
    pub fn set_clipboard_text_sink(&mut self, _sink: Arc<ClipboardTextSink>) {}

    /// Scrolls the terminal scrollback viewport by `delta_rows` (negative = up, positive = down).
    pub fn scroll_viewport(&mut self, delta_rows: isize) {
        if delta_rows != 0 {
            #[cfg(feature = "ghostty-ffi")]
            unsafe {
                let behavior = ffi::GhosttyTerminalScrollViewport {
                    tag: ffi::GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA,
                    value: ffi::GhosttyTerminalScrollViewportValue { delta: delta_rows },
                };
                if ffi::ghostty_terminal_scroll_viewport(self.raw, behavior)
                    == ffi::GHOSTTY_SUCCESS
                {
                    self.sync_render_state();
                }
            }
        }
    }

    /// Returns `true` when the alternate screen buffer is active (e.g., `nvim`, `htop`, `tmux`).
    pub fn is_alternate_screen(&self) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let mut screen: i32 = 0;
            if ffi::ghostty_terminal_get(
                self.raw,
                ffi::GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN,
                (&mut screen as *mut i32).cast::<core::ffi::c_void>(),
            ) == ffi::GHOSTTY_SUCCESS
            {
                return screen == ffi::GHOSTTY_TERMINAL_SCREEN_ALTERNATE;
            }
        }
        false
    }

    /// Returns `true` when the running application enabled mouse tracking.
    pub fn is_mouse_tracking(&self) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let mut mode: i32 = 0;
            if ffi::ghostty_terminal_get(
                self.raw,
                ffi::GHOSTTY_TERMINAL_DATA_MOUSE_TRACKING,
                (&mut mode as *mut i32).cast::<core::ffi::c_void>(),
            ) == ffi::GHOSTTY_SUCCESS
            {
                return mode != 0;
            }
        }
        false
    }

    /// Returns true when the running application enabled DECCKM
    /// (application cursor keys, CSI ? 1 h).
    /// Last cursor cell observed from the render state, if known.
    pub fn cursor_cell(&self) -> Option<(u16, u16)> {
        #[cfg(feature = "ghostty-ffi")]
        {
            self.last_cursor
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            None
        }
    }

    pub fn cursor_keys_application(&self) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let mut config = ffi::GhosttyTerminalModeConfig {
                mode: ffi::GHOSTTY_MODE_CURSOR_KEYS,
                value: false,
            };
            if ffi::ghostty_terminal_get(
                self.raw,
                ffi::GHOSTTY_TERMINAL_DATA_MODE,
                (&mut config as *mut ffi::GhosttyTerminalModeConfig)
                    .cast::<core::ffi::c_void>(),
            ) == ffi::GHOSTTY_SUCCESS
            {
                return config.value;
            }
        }
        false
    }

    /// Resolves a viewport cell to a grid reference snapshot used for selection.
    #[cfg(feature = "ghostty-ffi")]
    fn grid_ref_at(&self, col: u16, row: u16) -> Option<ffi::GhosttyGridRef> {
        unsafe {
            let point = ffi::GhosttyPoint {
                tag: ffi::GHOSTTY_POINT_TAG_VIEWPORT,
                value: ffi::GhosttyPointValue {
                    coordinate: ffi::GhosttyPointCoordinate {
                        x: col,
                        y: u32::from(row),
                    },
                },
            };
            let mut grid_ref = ffi::GhosttyGridRef::default();
            let rc = ffi::ghostty_terminal_grid_ref(self.raw, point, &mut grid_ref);
            if rc == ffi::GHOSTTY_SUCCESS && !grid_ref.node.is_null() {
                Some(grid_ref)
            } else {
                None
            }
        }
    }

    #[cfg(feature = "ghostty-ffi")]
    fn install_selection(&mut self, mut selection: ffi::GhosttySelection, anchor: (u16, u16)) -> bool {
        unsafe {
            let rc = ffi::ghostty_terminal_set(
                self.raw,
                ffi::GHOSTTY_TERMINAL_OPT_SELECTION,
                (&mut selection as *mut ffi::GhosttySelection).cast::<core::ffi::c_void>(),
            );
            if rc != ffi::GHOSTTY_SUCCESS {
                return false;
            }
        }
        self.sync_render_state();
        self.selection_active = true;
        self.selection_anchor = Some(anchor);
        true
    }

    /// Selects the cell / word / line at a viewport position.
    /// `kind`: 0 = cell, 1 = word, 2 = line.
    pub fn select_at(&mut self, col: u16, row: u16, kind: u8) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let Some(grid_ref) = self.grid_ref_at(col, row) else {
                return false;
            };
            let mut selection = ffi::GhosttySelection::default();
            let rc = match kind {
                1 => {
                    let options = ffi::GhosttyTerminalSelectWordOptions {
                        size: core::mem::size_of::<ffi::GhosttyTerminalSelectWordOptions>(),
                        grid_ref,
                        boundary_codepoints: core::ptr::null(),
                        boundary_codepoints_len: 0,
                    };
                    ffi::ghostty_terminal_select_word(self.raw, &options, &mut selection)
                }
                2 => {
                    let options = ffi::GhosttyTerminalSelectLineOptions {
                        size: core::mem::size_of::<ffi::GhosttyTerminalSelectLineOptions>(),
                        grid_ref,
                        whitespace: core::ptr::null(),
                        whitespace_len: 0,
                        semantic_prompt_boundary: false,
                    };
                    ffi::ghostty_terminal_select_line(self.raw, &options, &mut selection)
                }
                _ => {
                    selection.start = grid_ref;
                    selection.end = grid_ref;
                    ffi::GHOSTTY_SUCCESS
                }
            };
            if rc != ffi::GHOSTTY_SUCCESS {
                // Blank cells have no word/line content: fall back to a cell
                // selection so long-press still starts a draggable selection.
                selection = ffi::GhosttySelection::default();
                selection.start = grid_ref;
                selection.end = grid_ref;
            }
            self.install_selection(selection, (col, row))
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            let _ = (col, row, kind);
            false
        }
    }

    /// Extends the current selection to a viewport cell (drag).
    pub fn extend_selection_to(&mut self, col: u16, row: u16) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        {
            let Some(anchor) = self.selection_anchor else {
                return false;
            };
            let (Some(start), Some(end)) = (self.grid_ref_at(anchor.0, anchor.1), self.grid_ref_at(col, row)) else {
                return false;
            };
            let selection = ffi::GhosttySelection {
                start,
                end,
                rectangle: false,
            };
            let stored_anchor = anchor;
            self.install_selection(selection, stored_anchor)
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            let _ = (col, row);
            false
        }
    }

    /// Selects the whole viewport content.
    pub fn select_all(&mut self) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let mut selection = ffi::GhosttySelection::default();
            if ffi::ghostty_terminal_select_all(self.raw, &mut selection) != ffi::GHOSTTY_SUCCESS {
                return false;
            }
            self.install_selection(selection, (0, 0))
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        false
    }

    /// Clears the terminal selection.
    pub fn clear_selection(&mut self) -> bool {
        #[cfg(feature = "ghostty-ffi")]
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let _ = ffi::ghostty_terminal_set(
                self.raw,
                ffi::GHOSTTY_TERMINAL_OPT_SELECTION,
                core::ptr::null_mut(),
            );
        }
        #[cfg(feature = "ghostty-ffi")]
        self.sync_render_state();
        self.selection_active = false;
        self.selection_anchor = None;
        true
    }

    pub fn selection_active(&self) -> bool {
        self.selection_active
    }

    /// Plain text of the selected cells (viewport rows, trailing blanks trimmed).
    pub fn selection_text(&self) -> String {
        let cols = self.cols as usize;
        let rows = self.rows as usize;
        let mut lines: Vec<String> = Vec::new();
        for r in 0..rows {
            let mut line = String::new();
            let mut any = false;
            for c in 0..cols {
                let cell = self.cells[r * cols + c];
                if (cell.flags & cell_flags::SELECTED) == 0 {
                    continue;
                }
                any = true;
                if (cell.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                    continue;
                }
                line.push(char::from_u32(cell.codepoint).unwrap_or(' '));
            }
            if any {
                while line.ends_with(' ') {
                    line.pop();
                }
                lines.push(line);
            }
        }
        while lines.last().is_some_and(|line| line.is_empty()) {
            lines.pop();
        }
        lines.join("\n")
    }

    #[cfg(not(feature = "ghostty-ffi"))]
    pub fn sync_render_state(&mut self) {
        self.needs_sync = false;
    }

    #[cfg(feature = "ghostty-ffi")]
    pub fn sync_render_state(&mut self) {
        use core::ffi::c_void;
        self.needs_sync = false;
        unsafe {
            let update_rc = ffi::ghostty_render_state_update(self.render_state, self.raw);
            if update_rc != ffi::GHOSTTY_SUCCESS {
                static LOGGED: std::sync::atomic::AtomicBool =
                    std::sync::atomic::AtomicBool::new(false);
                if !LOGGED.swap(true, std::sync::atomic::Ordering::Relaxed) {
                    // Observability for emulator/dev targets: a failing update leaves the
                    // whole grid at default cells (blank screen).
                    std::eprintln!("starshell-vt: render_state_update failed rc={update_rc}");
                }
                return;
            }
            let mut dirty_kind: i32 = 0;
            let _ = ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_DIRTY,
                (&mut dirty_kind as *mut i32).cast::<c_void>(),
            );
            let mut img_gen = 0u64;
            if ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_IMAGE_PLACEMENTS_GENERATION,
                (&mut img_gen as *mut u64).cast::<c_void>(),
            ) == ffi::GHOSTTY_SUCCESS
                && img_gen != self.last_image_gen
            {
                self.last_image_gen = img_gen;
                self.dirty = true;
            }
            let mut cursor = ffi::GhosttyRenderStateCursor {
                size: core::mem::size_of::<ffi::GhosttyRenderStateCursor>(),
                ..Default::default()
            };
            let has_cursor = ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_CURSOR,
                (&mut cursor as *mut ffi::GhosttyRenderStateCursor).cast::<c_void>(),
            ) == ffi::GHOSTTY_SUCCESS
                && cursor.visible
                && cursor.viewport_has_value;
            let cur_pos = if has_cursor {
                Some((cursor.viewport_x, cursor.viewport_y))
            } else {
                None
            };
            if dirty_kind == 0 {
                if cur_pos != self.last_cursor {
                    if let Some((ox, oy)) = self.last_cursor
                        && (oy as usize) < self.rows as usize
                        && (ox as usize) < self.cols as usize
                    {
                        let oidx = (oy as usize) * (self.cols as usize) + (ox as usize);
                        self.cells[oidx].flags &= !(cell_flags::CURSOR | cell_flags::CURSOR_BAR);
                    }
                    if let Some((nx, ny)) = cur_pos
                        && (ny as usize) < self.rows as usize
                        && (nx as usize) < self.cols as usize
                    {
                        let nidx = (ny as usize) * (self.cols as usize) + (nx as usize);
                        self.cells[nidx].flags |= cell_flags::CURSOR;
                    }
                    self.last_cursor = cur_pos;
                    self.dirty = true;
                }
                return;
            }
            let prev_cursor = self.last_cursor;
            self.last_cursor = cur_pos;
            if prev_cursor != cur_pos
                && let Some((ox, oy)) = prev_cursor
                && (oy as usize) < self.rows as usize
                && (ox as usize) < self.cols as usize
            {
                let oidx = (oy as usize) * (self.cols as usize) + (ox as usize);
                self.cells[oidx].flags &= !(cell_flags::CURSOR | cell_flags::CURSOR_BAR);
            }

            let mut iter = self.row_iter;
            if ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                (&mut iter as *mut ffi::GhosttyRenderStateRowIterator).cast::<c_void>(),
            ) != ffi::GHOSTTY_SUCCESS
            {
                return;
            }

            let mut row_idx = 0usize;
            while ffi::ghostty_render_state_row_iterator_next(self.row_iter)
                && row_idx < self.rows as usize
            {
                let mut row_dirty = true;
                let _ = ffi::ghostty_render_state_row_get(
                    self.row_iter,
                    ffi::GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY,
                    (&mut row_dirty as *mut bool).cast::<c_void>(),
                );
                if !row_dirty {
                    row_idx += 1;
                    continue;
                }
                let mut rcells = self.row_cells;
                if ffi::ghostty_render_state_row_get(
                    self.row_iter,
                    ffi::GHOSTTY_RENDER_STATE_ROW_DATA_CELLS,
                    (&mut rcells as *mut ffi::GhosttyRenderStateRowCells).cast::<c_void>(),
                ) != ffi::GHOSTTY_SUCCESS
                {
                    row_idx += 1;
                    continue;
                }

                let mut col_idx = 0usize;
                while ffi::ghostty_render_state_row_cells_next(self.row_cells)
                    && col_idx < self.cols as usize
                {
                    // One FFI call per cell for the row-level fields, one for the cell fields.
                    // The previous per-field loop cost 7 crossings per cell.
                    let mut raw_cell: ffi::GhosttyCell = 0;
                    let mut fg_rgb = ffi::GhosttyColorRgb {
                        r: 0xE5,
                        g: 0xE9,
                        b: 0xF0,
                    };
                    let mut bg_rgb = ffi::GhosttyColorRgb {
                        r: 0x00,
                        g: 0x00,
                        b: 0x00,
                    };
                    let mut style = ffi::GhosttyStyle::default();
                    let mut selected = false;
                    let row_keys = [
                        ffi::GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW,
                        ffi::GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR,
                        ffi::GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR,
                        ffi::GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE,
                        ffi::GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_SELECTED,
                    ];
                    let mut row_values: [*mut c_void; 5] = [
                        (&mut raw_cell as *mut ffi::GhosttyCell).cast(),
                        (&mut fg_rgb as *mut ffi::GhosttyColorRgb).cast(),
                        (&mut bg_rgb as *mut ffi::GhosttyColorRgb).cast(),
                        (&mut style as *mut ffi::GhosttyStyle).cast(),
                        (&mut selected as *mut bool).cast(),
                    ];
                    let mut row_written = 0usize;
                    let row_rc = ffi::ghostty_render_state_row_cells_get_multi(
                        self.row_cells,
                        row_keys.len(),
                        row_keys.as_ptr(),
                        row_values.as_mut_ptr(),
                        &mut row_written,
                    );
                    if row_rc != ffi::GHOSTTY_SUCCESS || row_written != row_keys.len() {
                        // Conservative fallback: a batched read failure must not blank the grid.
                        for (index, key) in row_keys.iter().enumerate() {
                            let _ = ffi::ghostty_render_state_row_cells_get(
                                self.row_cells,
                                *key,
                                row_values[index],
                            );
                        }
                    }

                    let mut cp: u32 = 0;
                    let mut wide: i32 = 0;
                    let cell_keys = [ffi::GHOSTTY_CELL_DATA_CODEPOINT, ffi::GHOSTTY_CELL_DATA_WIDE];
                    let mut cell_values: [*mut c_void; 2] = [
                        (&mut cp as *mut u32).cast(),
                        (&mut wide as *mut i32).cast(),
                    ];
                    let mut cell_written = 0usize;
                    let cell_rc = ffi::ghostty_cell_get_multi(
                        raw_cell,
                        cell_keys.len(),
                        cell_keys.as_ptr(),
                        cell_values.as_mut_ptr(),
                        &mut cell_written,
                    );
                    if cell_rc != ffi::GHOSTTY_SUCCESS || cell_written != cell_keys.len() {
                        let _ = ffi::ghostty_cell_get(raw_cell, cell_keys[0], cell_values[0]);
                        let _ = ffi::ghostty_cell_get(raw_cell, cell_keys[1], cell_values[1]);
                    }

                    let mut flags = 0u32;
                    if (style.flags & ffi::GHOSTTY_STYLE_FLAG_BOLD) != 0 {
                        flags |= cell_flags::BOLD;
                    }
                    if (style.flags & ffi::GHOSTTY_STYLE_FLAG_ITALIC) != 0 {
                        flags |= cell_flags::ITALIC;
                    }
                    if (style.flags & ffi::GHOSTTY_STYLE_FLAG_INVERSE) != 0 {
                        flags |= cell_flags::INVERSE;
                    }
                    if (style.flags & ffi::GHOSTTY_STYLE_FLAG_STRIKETHROUGH) != 0 {
                        flags |= cell_flags::STRIKETHROUGH;
                    }
                    let ul = (style.flags & ffi::GHOSTTY_STYLE_UNDERLINE_MASK)
                        >> ffi::GHOSTTY_STYLE_UNDERLINE_SHIFT;
                    if ul == ffi::GHOSTTY_SGR_UNDERLINE_CURLY {
                        flags |= cell_flags::CURLY_UNDERLINE;
                    } else if ul != 0 {
                        flags |= cell_flags::UNDERLINE;
                    }
                    if wide == ffi::GHOSTTY_CELL_WIDE_WIDE {
                        flags |= cell_flags::WIDE_LEAD;
                    } else if wide == ffi::GHOSTTY_CELL_WIDE_SPACER_TAIL {
                        flags |= cell_flags::WIDE_CONTINUATION;
                    }
                    if selected {
                        flags |= cell_flags::SELECTED;
                    }
                    if has_cursor
                        && row_idx == cursor.viewport_y as usize
                        && col_idx == cursor.viewport_x as usize
                    {
                        flags |= cell_flags::CURSOR;
                    }

                    let idx = row_idx * (self.cols as usize) + col_idx;
                    self.cells[idx] = VtCell {
                        codepoint: if cp == 0 { b' ' as u32 } else { cp },
                        fg: Rgba8::new(fg_rgb.r, fg_rgb.g, fg_rgb.b, 0xFF),
                        bg: Rgba8::new(bg_rgb.r, bg_rgb.g, bg_rgb.b, 0xFF),
                        flags,
                    };
                    col_idx += 1;
                }
                self.row_revisions[row_idx] =
                    self.row_revisions[row_idx].wrapping_add(1);
                row_idx += 1;
            }
            if let Some((nx, ny)) = cur_pos
                && (ny as usize) < self.rows as usize
                && (nx as usize) < self.cols as usize
            {
                let nidx = (ny as usize) * (self.cols as usize) + (nx as usize);
                self.cells[nidx].flags |= cell_flags::CURSOR;
            }
            let _ = ffi::ghostty_render_state_clean(self.render_state);
            self.dirty = true;
        }
    }

    /// Resizes the terminal grid and marks all rows dirty.
    pub fn resize(
        &mut self,
        cols: u16,
        rows: u16,
        cell_w_px: u32,
        cell_h_px: u32,
    ) -> Result<(), VtError> {
        if cols == 0 || rows == 0 {
            return Err(VtError::InvalidSize { cols, rows });
        }

        #[cfg(feature = "ghostty-ffi")]
        {
            let rc = unsafe {
                ffi::ghostty_terminal_resize(self.raw, cols, rows, cell_w_px, cell_h_px)
            };
            if rc != ffi::GHOSTTY_SUCCESS {
                return Err(VtError::NativeInit(rc));
            }
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        let _ = (cell_w_px, cell_h_px);

        self.cols = cols;
        self.rows = rows;
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            self.cursor_col = self.cursor_col.min(cols - 1);
            self.cursor_row = self.cursor_row.min(rows - 1);
        }
        self.cells
            .resize((cols as usize) * (rows as usize), VtCell::default());
        self.row_revisions.clear();
        self.row_revisions.resize(rows as usize, 0);
        #[cfg(feature = "ghostty-ffi")]
        self.sync_render_state();
        self.dirty = true;
        Ok(())
    }

    pub fn cols(&self) -> u16 {
        self.cols
    }

    pub fn rows(&self) -> u16 {
        self.rows
    }

    pub fn cells(&self) -> &[VtCell] {
        &self.cells
    }

    /// Per-row content revision used by the renderer's row-level instance cache.
    pub fn row_revisions(&self) -> &[u64] {
        &self.row_revisions
    }

    pub fn has_dirty_rows(&self) -> bool {
        self.dirty || self.needs_sync
    }

    pub fn needs_sync(&self) -> bool {
        self.needs_sync
    }

    pub fn clear_dirty_rows(&mut self) {
        self.dirty = false;
    }

    /// Returns visible Kitty graphics placements sorted by layer and z-index.
    /// Zero-allocation fast path when no images are active.
    pub fn image_placements(&self) -> Vec<KittyImagePlacement> {
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            Vec::new()
        }
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            use core::ffi::c_void;
            let mut img_gen = 0u64;
            if ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_IMAGE_PLACEMENTS_GENERATION,
                (&mut img_gen as *mut u64).cast::<c_void>(),
            ) != ffi::GHOSTTY_SUCCESS
                || img_gen == 0
            {
                return Vec::new();
            }

            let mut iter = self.image_iter;
            if ffi::ghostty_render_state_get(
                self.render_state,
                ffi::GHOSTTY_RENDER_STATE_DATA_IMAGE_ITERATOR,
                (&mut iter as *mut ffi::GhosttyRenderStateImageIterator).cast::<c_void>(),
            ) != ffi::GHOSTTY_SUCCESS
            {
                return Vec::new();
            }

            let mut out = Vec::new();
            while ffi::ghostty_render_state_image_iterator_next(self.image_iter) {
                let mut protocol = -1i32;
                if ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_PROTOCOL,
                    (&mut protocol as *mut i32).cast::<c_void>(),
                ) != ffi::GHOSTTY_SUCCESS
                    || protocol != ffi::GHOSTTY_IMAGE_PROTOCOL_KITTY
                {
                    continue;
                }
                let mut image_id = 0u32;
                let mut generation = 0u64;
                let mut layer = 0i32;
                let mut z = 0i32;
                let mut viewport_col = 0i32;
                let mut viewport_row = 0i32;
                let mut cell_offset_x = 0u32;
                let mut cell_offset_y = 0u32;
                let mut pixel_width = 0u32;
                let mut pixel_height = 0u32;
                let mut source_x = 0u32;
                let mut source_y = 0u32;
                let mut source_width = 0u32;
                let mut source_height = 0u32;

                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_ID,
                    (&mut image_id as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_IMAGE_GENERATION,
                    (&mut generation as *mut u64).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_LAYER,
                    (&mut layer as *mut i32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_Z,
                    (&mut z as *mut i32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_COL,
                    (&mut viewport_col as *mut i32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_VIEWPORT_ROW,
                    (&mut viewport_row as *mut i32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_X,
                    (&mut cell_offset_x as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_CELL_OFFSET_Y,
                    (&mut cell_offset_y as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_WIDTH,
                    (&mut pixel_width as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_PIXEL_HEIGHT,
                    (&mut pixel_height as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_X,
                    (&mut source_x as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_Y,
                    (&mut source_y as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_WIDTH,
                    (&mut source_width as *mut u32).cast::<c_void>(),
                );
                let _ = ffi::ghostty_render_state_image_get(
                    self.image_iter,
                    ffi::GHOSTTY_RENDER_STATE_IMAGE_DATA_SOURCE_HEIGHT,
                    (&mut source_height as *mut u32).cast::<c_void>(),
                );
                if pixel_width == 0 || pixel_height == 0 {
                    continue;
                }
                out.push(KittyImagePlacement {
                    image_id,
                    generation,
                    layer,
                    z,
                    viewport_col,
                    viewport_row,
                    cell_offset_x,
                    cell_offset_y,
                    pixel_width,
                    pixel_height,
                    source_x,
                    source_y,
                    source_width,
                    source_height,
                });
            }
            out.sort_by_key(|p| (p.layer, p.z));
            out
        }
    }

    /// Reads decoded pixel data (Wuffs PNG / zlib already decoded by `libghostty-vt`) as RGBA8.
    pub fn kitty_image_rgba(&self, image_id: u32) -> Option<KittyImagePixels> {
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            let _ = image_id;
            None
        }
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            use core::ffi::c_void;
            let mut gfx: ffi::GhosttyKittyGraphics = core::ptr::null_mut();
            if ffi::ghostty_terminal_get(
                self.raw,
                ffi::GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS,
                (&mut gfx as *mut ffi::GhosttyKittyGraphics).cast::<c_void>(),
            ) != ffi::GHOSTTY_SUCCESS
                || gfx.is_null()
            {
                return None;
            }
            let img = ffi::ghostty_kitty_graphics_image(gfx, image_id);
            if img.is_null() {
                return None;
            }
            let mut width = 0u32;
            let mut height = 0u32;
            let mut format = -1i32;
            let mut pixels = ffi::GhosttyString::default();
            if ffi::ghostty_kitty_graphics_image_get(
                img,
                ffi::GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_WIDTH,
                (&mut width as *mut u32).cast::<c_void>(),
            ) != ffi::GHOSTTY_SUCCESS
                || ffi::ghostty_kitty_graphics_image_get(
                    img,
                    ffi::GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_HEIGHT,
                    (&mut height as *mut u32).cast::<c_void>(),
                ) != ffi::GHOSTTY_SUCCESS
                || ffi::ghostty_kitty_graphics_image_get(
                    img,
                    ffi::GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_FORMAT,
                    (&mut format as *mut i32).cast::<c_void>(),
                ) != ffi::GHOSTTY_SUCCESS
                || ffi::ghostty_kitty_graphics_image_get(
                    img,
                    ffi::GHOSTTY_KITTY_GRAPHICS_IMAGE_DATA_PIXELS,
                    (&mut pixels as *mut ffi::GhosttyString).cast::<c_void>(),
                ) != ffi::GHOSTTY_SUCCESS
                || pixels.ptr.is_null()
                || pixels.len == 0
                || width == 0
                || height == 0
            {
                return None;
            }
            let raw = core::slice::from_raw_parts(pixels.ptr, pixels.len);
            let px_count = (width as usize).saturating_mul(height as usize);
            let rgba = match format {
                ffi::GHOSTTY_KITTY_IMAGE_FORMAT_RGBA => raw.to_vec(),
                ffi::GHOSTTY_KITTY_IMAGE_FORMAT_RGB => {
                    let mut buf = Vec::with_capacity(px_count * 4);
                    for chunk in raw.as_chunks::<3>().0 {
                        buf.extend_from_slice(&[chunk[0], chunk[1], chunk[2], 0xFF]);
                    }
                    buf
                }
                ffi::GHOSTTY_KITTY_IMAGE_FORMAT_GRAY_ALPHA => {
                    let mut buf = Vec::with_capacity(px_count * 4);
                    for chunk in raw.as_chunks::<2>().0 {
                        buf.extend_from_slice(&[chunk[0], chunk[0], chunk[0], chunk[1]]);
                    }
                    buf
                }
                ffi::GHOSTTY_KITTY_IMAGE_FORMAT_GRAY => {
                    let mut buf = Vec::with_capacity(px_count * 4);
                    for &g in raw {
                        buf.extend_from_slice(&[g, g, g, 0xFF]);
                    }
                    buf
                }
                _ => return None,
            };
            Some(KittyImagePixels {
                image_id,
                width,
                height,
                rgba,
            })
        }
    }

    /// Extracts all viewport rows joined by newlines (for native selection overlay).
    pub fn viewport_text(&self) -> String {
        let mut lines = Vec::with_capacity(self.rows as usize);
        for r in 0..self.rows {
            lines.push(self.row_text(r));
        }
        while lines.last().is_some_and(|l| l.is_empty()) {
            lines.pop();
        }
        lines.join("\n")
    }

    /// Extracts trimmed text for a single viewport row.
    pub fn row_text(&self, row: u16) -> String {
        if row >= self.rows {
            return String::new();
        }
        let cols = self.cols as usize;
        let base = (row as usize) * cols;
        let mut s = String::new();
        for c in 0..cols {
            let cell = self.cells[base + c];
            if (cell.flags & cell_flags::WIDE_CONTINUATION) != 0 {
                continue;
            }
            if cell.codepoint >= 0x20
                && let Some(ch) = char::from_u32(cell.codepoint)
            {
                s.push(ch);
            } else {
                s.push(' ');
            }
        }
        s.trim_end().to_string()
    }

    /// Encodes a physical key event via `libghostty-vt`'s `ghostty_key_encoder`
    /// (automatically respecting DECCKM and Kitty Keyboard Protocol flags).
    pub fn encode_key(&mut self, action: u8, key_code: i32, mods: u16, utf8: &str) -> Vec<u8> {
        #[cfg(feature = "ghostty-ffi")]
        unsafe {
            let (gkey, unshifted) = map_ohos_keycode(key_code);
            let _ = ffi::ghostty_key_encoder_set_from_terminal(self.key_encoder, self.raw);
            let _ = ffi::ghostty_key_event_set_action(self.key_event, i32::from(action));
            let _ = ffi::ghostty_key_event_set_key(self.key_event, gkey);
            let _ = ffi::ghostty_key_event_set_mods(self.key_event, mods);
            let _ = ffi::ghostty_key_event_set_unshifted_codepoint(self.key_event, unshifted);
            let valid_utf8 = !utf8.is_empty()
                && utf8.chars().next().is_some_and(|c| c >= ' ' && c != '\x7f');
            let gs = if valid_utf8 {
                ffi::GhosttyString {
                    ptr: utf8.as_ptr(),
                    len: utf8.len(),
                }
            } else {
                ffi::GhosttyString::default()
            };
            let _ = ffi::ghostty_key_event_set_utf8(self.key_event, gs);

            let mut buf = [0u8; 128];
            let mut written: usize = 0;
            let rc = ffi::ghostty_key_encoder_encode(
                self.key_encoder,
                self.key_event,
                buf.as_mut_ptr(),
                buf.len(),
                &mut written,
            );
            if rc == ffi::GHOSTTY_SUCCESS && written > 0 {
                return buf[..written.min(buf.len())].to_vec();
            }
            Vec::new()
        }
        #[cfg(not(feature = "ghostty-ffi"))]
        {
            let _ = (key_code, mods);
            if action == 0 {
                return Vec::new();
            }
            utf8.as_bytes().to_vec()
        }
    }
}

#[cfg(feature = "ghostty-ffi")]
fn map_ohos_keycode(key_code: i32) -> (i32, u32) {
    match key_code {
        2000..=2009 => (6 + (key_code - 2000), b'0' as u32 + (key_code - 2000) as u32),
        2017..=2042 => (20 + (key_code - 2017), b'a' as u32 + (key_code - 2017) as u32),
        2012 => (78, 0), // DPAD_UP -> ARROW_UP
        2013 => (75, 0), // DPAD_DOWN -> ARROW_DOWN
        2014 => (76, 0), // DPAD_LEFT -> ARROW_LEFT
        2015 => (77, 0), // DPAD_RIGHT -> ARROW_RIGHT
        2043 => (5, b',' as u32),
        2044 => (47, b'.' as u32),
        2045 => (51, 0), // ALT_LEFT
        2046 => (52, 0), // ALT_RIGHT
        2047 => (61, 0), // SHIFT_LEFT
        2048 => (62, 0), // SHIFT_RIGHT
        2049 => (64, 0), // TAB
        2050 => (63, b' ' as u32),
        2054 => (58, 0), // ENTER
        2055 => (53, 0), // DEL -> BACKSPACE
        2056 => (1, b'`' as u32),
        2057 => (46, b'-' as u32),
        2058 => (16, b'=' as u32),
        2059 => (3, b'[' as u32),
        2060 => (4, b']' as u32),
        2061 => (2, b'\\' as u32),
        2062 => (49, b';' as u32),
        2063 => (48, b'\'' as u32),
        2064 => (50, b'/' as u32),
        2068 => (74, 0), // PAGE_UP
        2069 => (73, 0), // PAGE_DOWN
        2070 => (120, 0), // ESCAPE
        2071 => (68, 0), // FORWARD_DEL -> DELETE
        2072 => (56, 0), // CTRL_LEFT
        2073 => (57, 0), // CTRL_RIGHT
        2074 => (54, 0), // CAPS_LOCK
        2076 => (59, 0), // META_LEFT
        2077 => (60, 0), // META_RIGHT
        2081 => (71, 0), // MOVE_HOME -> HOME
        2082 => (69, 0), // MOVE_END -> END
        2083 => (72, 0), // INSERT
        2090..=2101 => (121 + (key_code - 2090), 0), // F1..F12
        2102 => (79, 0), // NUM_LOCK
        _ => (0, 0),
    }
}

#[cfg(feature = "ghostty-ffi")]
impl Drop for VtTerminal {
    fn drop(&mut self) {
        // The raw terminal is freed while clipboard_ctx (the userdata pointer it
        // holds) is still alive: fields drop only after this body returns.
        unsafe {
            ffi::ghostty_key_event_free(self.key_event);
            ffi::ghostty_key_encoder_free(self.key_encoder);
            ffi::ghostty_render_state_image_iterator_free(self.image_iter);
            ffi::ghostty_render_state_row_cells_free(self.row_cells);
            ffi::ghostty_render_state_row_iterator_free(self.row_iter);
            ffi::ghostty_render_state_free(self.render_state);
            ffi::ghostty_terminal_free(self.raw);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vt_write_and_dirty_tracking() {
        let mut vt = VtTerminal::new(80, 24).expect("valid terminal");
        assert!(vt.has_dirty_rows());
        vt.clear_dirty_rows();
        assert!(!vt.has_dirty_rows());

        vt.write_bytes(b"StarShell");
        assert!(vt.has_dirty_rows());
        assert_eq!(vt.cells()[0].codepoint, 'S' as u32);
        assert_eq!(vt.cells()[8].codepoint, 'l' as u32);
    }
}
