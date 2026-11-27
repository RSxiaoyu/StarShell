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
4. Multi-IME matrix on the phone: 小艺 / 百度 / 搜狗 (Chinese commit, cursor slide, delete).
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
