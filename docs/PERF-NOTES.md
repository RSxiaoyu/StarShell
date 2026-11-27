# Performance notes (B4)

## Done

### Idle redraw stops when the window loses focus

- The page binds `window.getLastWindow()` + `on('windowEvent')`; SHOWN/ACTIVE mean
  foreground, INACTIVE/HIDDEN mean background.
- `termBridge.setWindowActive(active)` makes the render thread block on `poll(-1)`
  (no 530 ms blink timer) and leaves the cursor visible while backgrounded.
- Verified on Pura X: HOME -> event 4 -> `window active=false`; return -> events 1/2 ->
  `window active=true`.
- `onPageShow` also forces active=true because the first SHOWN event can fire before the
  listener is bound.

### Cold-start rootfs copy is asynchronous

- `EntryAbility.ensureRootfsAsync` used a 28 MB `getRawFileContentSync` + `writeSync` on the
  UI thread before the first frame. It now awaits `getRawFileContent` + `fileIo.write` and
  only then starts the background extraction (`startRootfsStage`).

### Atlas dirty-rect upload

- `term-text` tracks the pixel bounding box written since the last upload; `dirty_atlas()`
  returns the full buffer plus that rect.
- The renderer uploads only the rect (4-byte aligned row stride) and preserves the rest of
  the R8 image: the first upload transitions from UNDEFINED, later ones from
  SHADER_READ_ONLY_OPTIMAL (`atlas_initialized`). Atlas resets mark the whole texture dirty.
- Verified on Pura X: banner/prompt render correctly across partial uploads.

### Swapchain format-change rebuild

- `resize()` now detects a format change and rebuilds the render pass + pipelines before
  creating framebuffers (previously only framebuffers were recreated with the old render pass).

### Vulkan submit outside the state lock

- The render thread now builds a frame payload (`FrameBuild`: bg/glyph instances, the packed
  dirty atlas region, owned Kitty quads) under `STATE`, takes the renderer out of the state,
  drops the lock, and only then runs `acquire_next_image` / submit / present. A stalled
  compositor can no longer block IME input or N-API calls on the UI thread.
- After submission the renderer is put back and the atlas/rows are marked uploaded under a
  short lock; render errors surface through the existing event sink.
- Verified on Pura X: banner/prompt render, IME typing updates the grid, long-press selection
  still paints the highlight.

## Remaining

- full lock split: glyph rasterization (`TextEngine`) still happens under the state lock
  while building the frame payload; moving it to the render thread is the next step,
- first-frame before staging: render the banner before rootfs extraction completes.