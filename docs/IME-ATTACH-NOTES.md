# IME attach spike notes (2026-11-27)

## Result

- **Pura X (arm64) + 小艺输入法: works.** `attachWithUIContext` + TextEditorProxy events are
  fully usable; the terminal receives text without the 1x1 sentinel TextInput.
- **HarmonyOS x86_64 emulator: broken IME.** The emulator's 小艺输入法 process exits
  (code 0, no fault log) as soon as a custom (non-ArkUI) client requests the keyboard,
  even after accepting the IME privacy page. The app therefore keeps the sentinel path
  on x86_64 (`deviceInfo.abiList` gate) and uses attach on real devices.

## Verified event mapping (phone)

| IME event | Payload observed | Mapping |
| --- | --- | --- |
| `insertText` | `"萨福克"`, `"s"`, `" "` | write UTF-8 to PTY as-is |
| `deleteLeft` | `1` | `0x7f` per character |
| `deleteRight` | (not exercised yet) | `ESC [ 3 ~` per character |
| `moveCursor` | `4` = CURSOR_RIGHT (spacebar slide) | `ESC [ C`; up/down/left mapped analogously |
| `sendFunctionKey` | `1` (EnterKeyType.NONE) | **always submit `\r`** — 小艺 sends NONE for the ordinary Enter key |
| `selectByRange` / `selectByMovement` / `handleExtendAction` | — | logged only; selection integration is B3/B2 |

## Configuration used

- `TextConfig.inputAttribute = { textInputType: NONE, enterKeyType: NONE }`
- `cursorInfo` from native `getCursorRect()` (surface px) + `safeTop` in px, refreshed with
  `updateCursor` after every PTY write
- attach on demand while the window is focused, `AttachOptions.showKeyboard` controls the
  keyboard; failed attach falls back to the sentinel `TextInput`
- events must be subscribed **after** attach (subscribing before raises 12800009 and crashes)

## Open items for B2

1. Composing text / candidate preview: render `setPreviewText` overlay at the cursor
   (not yet subscribed); validate candidate-window anchoring during pinyin composition.
2. DECCKM + key encoding: replace the hardcoded CSI arrows with libghostty-vt
   `GHOSTTY_MODE_CURSOR_KEYS` / `key_encoder` so IME moveCursor and key-bar arrows follow
   application cursor mode.
3. Attach lifecycle: detach on background / re-attach on foreground, keep event subscriptions.
4. (dropped by product decision) multi-IME matrix — 小艺 is the only target IME.
## Settings sheet / lifecycle (2026-11-27)

- Opening the settings `bindSheet` steals window focus; the IME client is detached while the
  page keeps running. The page therefore hides the keyboard and detaches **before** the sheet
  opens, and resets its attach flag when the sheet closes so the next terminal tap performs a
  fresh `attachWithUIContext`. `showIme` retries once (detach + re-attach) before falling back
  to the sentinel TextInput.
- Event subscriptions are cleared with `controller.off(...)` before re-subscribing, so a
  detach/re-attach cycle cannot double-deliver input.
- Session exit semantics: the native side marks the tab dead and emits the session event; the
  page closes that tab immediately and terminates the ability when it was the last session.
## B2 results (2026-11-27, Pura X)

### DECCKM / application cursor keys

`term-vt` now reads `GHOSTTY_TERMINAL_DATA_MODE` with `GHOSTTY_MODE_CURSOR_KEYS` (DEC mode 1)
through `ghostty_terminal_get`; the bridge exposes `getCursorKeysMode()` and both the extra-keys
arrows and IME `moveCursor` use SS3 (`ESC O A..D`) when the running application enables it.
Verified on the phone with `tput smkx` + `cat -v`:

- normal mode: right arrow -> `^[[C`
- application mode (`tput smkx`): right arrow -> `^[OC`

### Composing preview

- `setPreviewText` / `finishTextPreview` are subscribed **before** attach (kit requirement) and
  would render a composing overlay at the cursor cell plus anchor the candidate window after
  the preview text.
- 小艺输入法 does **not** emit preview callbacks for this client: pinyin composition stays in
  the IME's own candidate bar and only the committed text arrives via `insertText`. The overlay
  path is therefore dormant with the only target IME; it is kept for IMEs that do emit preview
  text (and would need re-validation if one is added).
- Known limitation: while the IME shows its candidate bar, that bar is a floating IME window
  above the keyboard and can overlap the extra-keys row (the app window resize accounts for the
  keyboard, not for the candidate strip). Terminal content itself is unaffected.
