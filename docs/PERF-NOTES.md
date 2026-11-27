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

## Remaining

- lock split (renderer/TextEngine owned by the render thread, UI snapshot handoff),
- atlas partial (dirty-rect) upload instead of the whole R8 atlas,
- swapchain format-change path: rebuild the render pass + pipelines when the surface format
  changes (currently only framebuffers are recreated),
- first-frame before staging: render the banner before rootfs extraction completes.
