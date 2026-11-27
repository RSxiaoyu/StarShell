# Native selection (B3)

Selection is owned by libghostty-vt; the app never keeps its own range:

- `term-vt` wraps `ghostty_terminal_grid_ref()` + `select_word` / `select_line` / `select_all` and
  installs the result through `GHOSTTY_TERMINAL_OPT_SELECTION`.
- The render state flags selected cells (`ROW_CELLS_DATA_SELECTED`), which `term-vt` maps to
  `cell_flags::SELECTED`; the bridge paints those cells with the selection background
  (`#264F78`) before the glyphs are drawn.
- `selection_text()` walks the viewport cells and joins the selected codepoints with newlines
  (trailing blanks trimmed), so no formatter FFI is needed.
- Blank cells have no word/line content, so a failed word/line derivation falls back to a
  single-cell selection; dragging then extends from the press cell.

## Touch model

| Gesture | Behaviour |
| --- | --- |
| Long press (380 ms) | word selection + floating toolbar (复制 / 全选 / 取消) |
| Drag while selected | extends the selection to the finger cell |
| Drag while not selected | scrollback scrolling (unchanged) |
| Tap while selected | clears the selection |
| Tap otherwise | focuses the IME (unchanged) |

## Not implemented yet

- double-tap word / triple-tap line shortcuts (long press already gives a word),
- selection autoscroll while dragging beyond the viewport edges,
- selection across scrollback rows (copy reads the viewport only),
- rectangular selection (ghostty supports `rectangle: true`).
