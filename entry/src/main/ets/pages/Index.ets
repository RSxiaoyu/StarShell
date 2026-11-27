import { common } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { BusinessError, deviceInfo, pasteboard } from '@kit.BasicServicesKit';
import { inputMethod } from '@kit.IMEKit';
import termBridge from 'libterm_bridge.so';

interface TabInfo {
  id: number;
  active: boolean;
  alive: boolean;
}

interface KeyDef {
  id: string;
  label: string;
}

const IME_SENTINEL: string = ' ';
// B1 spike: real IME client (attach + TextEditorProxy events) instead of the 1x1
// sentinel TextInput. It is implemented but not yet validated on a real device:
// the HarmonyOS emulator's 小艺输入法 exits when a custom client asks for the
// keyboard, so the sentinel path stays the default. Flip to true for B1 device
// validation (falls back automatically if attach fails).
const USE_IME_ATTACH: boolean = true;
const KEY_HEIGHT: number = 32;
const KEY_GAP: number = 1;
const KEY_BAR_COLUMNS: number = 12;

@Entry
@Component
struct Index {
  @State ctrlActive: boolean = false;
  @State altActive: boolean = false;
  @State fnActive: boolean = false;
  @State selecting: boolean = false;
  @State imeBuffer: string = IME_SENTINEL;
  @State @Watch('onSettingsChanged') showSettings: boolean = false;
  @State fontScale: number = 1.0;
  @State cursorStyle: number = 0;
  @State tabs: TabInfo[] = [];
  @State unitWidth: number = 40;
  @State useSentinel: boolean = false;
  // The x86_64 emulator's IME process exits for custom clients; keep the
  // sentinel path there and use the attach client on real devices.
  private useImeAttach: boolean = USE_IME_ATTACH;
  private xcomponentController: XComponentController = new XComponentController();
  private imeController: inputMethod.InputMethodController = inputMethod.getController();
  private imeAttached: boolean = false;
  private imeEventsBound: boolean = false;
  private previewEventsBound: boolean = false;
  @State previewText: string = '';
  @State previewLeft: number = 0;
  @State previewTop: number = 0;
  @State previewFontSize: number = 14;
  @State previewHeight: number = 16;
  private panAccumY: number = 0;
  private lastPinchMs: number = 0;
  private pinchStartScale: number = 1.0;
  private lastTabsSignature: string = '';
  @StorageLink('safeTop') safeTop: number = 0;
  @StorageLink('safeBottom') safeBottom: number = 0;
  @StorageLink('keyboardVisible') keyboardVisible: boolean = false;
  // Set once the rootfs staging finished this launch; used to distinguish a real
  // session exit from the first-launch window where bash does not exist yet.
  @StorageLink('rootfsStaged') @Watch('onRootfsStaged') rootfsStaged: boolean = false;
  private reportedRendererFailure: boolean = false;
  // Termux-style compact extra-keys row: one row by default, FN toggles the
  // secondary row (function keys / navigation / paste / settings).
  private mainKeys: KeyDef[] = [
    { id: 'esc', label: 'ESC' }, { id: 'ctrl', label: 'CTRL' },
    { id: 'alt', label: 'ALT' }, { id: 'tab', label: 'TAB' },
    { id: 'slash', label: '/' }, { id: 'dash', label: '-' },
    { id: 'pipe', label: '|' }, { id: 'left', label: '←' },
    { id: 'down', label: '↓' }, { id: 'up', label: '↑' },
    { id: 'right', label: '→' }, { id: 'fn', label: '⋯' }
  ];
  private fnKeys: KeyDef[] = [
    { id: 'f1', label: 'F1' }, { id: 'f2', label: 'F2' },
    { id: 'f3', label: 'F3' }, { id: 'f4', label: 'F4' },
    { id: 'f5', label: 'F5' }, { id: 'f6', label: 'F6' },
    { id: 'f7', label: 'F7' }, { id: 'f8', label: 'F8' },
    { id: 'home', label: 'HOME' }, { id: 'end', label: 'END' },
    { id: 'pgup', label: 'PGUP' }, { id: 'pgdn', label: 'PGDN' },
    { id: 'tilde', label: '~' }, { id: 'paste', label: '' },
    { id: 'settings', label: '⚙' }
  ];

  aboutToAppear(): void {
    this.refreshTabs();
    this.registerEventSink();
    this.useImeAttach = this.detectImeAttachSupport();
    if (!this.useImeAttach) {
      this.useSentinel = true;
    }
    this.bindWindowFocus();
    // One-shot diagnostic for a renderer that fails after page load; steady-state
    // errors arrive through the native event sink, never through a UI timer.
    setTimeout(() => {
      this.checkBridgeStatus();
    }, 1500);
  }

  onPageShow(): void {
    this.refreshTabs();
    this.checkBridgeStatus();
    // The first WINDOW_ACTIVE event can fire before the listener is bound.
    try {
      termBridge.setWindowActive(true);
    } catch (err) {
      // Focus tracking is best effort.
    }
  }

  onPageHide(): void {
    // Keep the client attached (event subscriptions live on the attachment) and
    // only hide the keyboard; a full detach/re-attach cycle is B2 scope.
    this.hideImeKeyboard();
  }

  /** Native pushes session/renderer changes through a threadsafe callback, so the
   *  shell keeps no polling timer of its own. */
  private registerEventSink(): void {
    try {
      termBridge.setEventSink((kind: number, detail: string) => {
        if (kind === 1) {
          this.handleSessionEvent();
        } else if (kind === 2 && !this.reportedRendererFailure) {
          this.reportedRendererFailure = true;
          this.toast('渲染错误：' + detail);
        }
      });
    } catch (err) {
      // Event sink is a diagnostics channel; never let it break terminal input.
    }
  }


  private toast(message: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: message, duration: 2200 });
    } catch (err) {
      // Toast is best-effort diagnostics; never let it break terminal input.
    }
  }

  private reportError(action: string, error: BusinessError): void {
    const message = error.message !== undefined && error.message.length > 0 ? error.message : 'unknown error';
    this.toast(action + '失败：' + message);
  }

  private refreshTabs(): void {
    try {
      const next = termBridge.listTabs();
      let signature = '';
      for (const tab of next) {
        signature += tab.id + ':' + (tab.active ? '1' : '0') + (tab.alive ? '1' : '0') + ',';
      }
      if (signature !== this.lastTabsSignature) {
        this.lastTabsSignature = signature;
        this.tabs = next;
      }
    } catch (err) {
      this.reportError('读取会话列表', err as BusinessError);
    }
  }

  private checkBridgeStatus(): void {
    if (this.reportedRendererFailure) {
      return;
    }
    try {
      const status = termBridge.bridgeStatus();
      if (!status.rendererReady && status.lastError.length > 0) {
        this.reportedRendererFailure = true;
        this.toast('渲染器初始化失败：' + status.lastError);
      }
    } catch (err) {
      this.reportedRendererFailure = true;
      this.reportError('读取渲染状态', err as BusinessError);
    }
  }

  private termWrite(data: string): void {
    try {
      termBridge.writeInput(data);
      this.updateImeCursor();
    } catch (err) {
      this.reportError('写入终端', err as BusinessError);
    }
  }

  private sendSignal(sig: number): void {
    try {
      termBridge.sendSignal(sig);
    } catch (err) {
      this.reportError('发送信号', err as BusinessError);
    }
  }

  private scrollTerminal(rows: number): void {
    try {
      termBridge.scrollViewport(rows, 1, 1);
    } catch (err) {
      this.reportError('滚动终端', err as BusinessError);
    }
  }

  private applyFontScale(scale: number): void {
    const clamped = Math.max(0.6, Math.min(2.0, scale));
    this.fontScale = clamped;
    try {
      termBridge.setFontScale(clamped);
    } catch (err) {
      this.reportError('调整字号', err as BusinessError);
    }
  }

  /** Window focus drives cursor blinking: the render thread stops waking on a
   *  timer while the app is inactive. */
  private async bindWindowFocus(): Promise<void> {
    try {
      const host = this.getUIContext().getHostContext();
      if (host === undefined) {
        return;
      }
      const win: window.Window = await window.getLastWindow(host);
      win.on('windowEvent', (event: window.WindowEventType) => {
        // SHOWN/ACTIVE mean foreground; only INACTIVE/HIDDEN mean background.
        const active = event !== window.WindowEventType.WINDOW_INACTIVE
          && event !== window.WindowEventType.WINDOW_HIDDEN;
        console.info('[window] focus event ' + event + ' active=' + active);
        try {
          termBridge.setWindowActive(active);
        } catch (err) {
          console.error('[window] setWindowActive failed: ' + JSON.stringify(err));
        }
        if (!active) {
          this.hideImeKeyboard();
        }
      });
    } catch (err) {
      console.error('[window] focus binding failed: ' + JSON.stringify(err));
    }
  }

  private detectImeAttachSupport(): boolean {
    if (!USE_IME_ATTACH) {
      return false;
    }
    try {
      return !deviceInfo.abiList.includes('x86_64');
    } catch (err) {
      return true;
    }
  }

  private focusTerminalIme(): void {
    if (this.useImeAttach && !this.useSentinel) {
      this.showIme(true);
      return;
    }
    try {
      this.getUIContext().getFocusController().requestFocus('ime_sink');
    } catch (err) {
      this.reportError('聚焦输入法', err as BusinessError);
    }
  }

  /** Attach to the system input method (real editor client) and show the keyboard. */
  private async showIme(showKeyboard: boolean): Promise<void> {
    let failure: BusinessError | undefined = undefined;
    for (let attempt = 0; attempt < 2; attempt++) {
      try {
        if (!this.previewEventsBound) {
          this.bindPreviewEvents();
        }
        if (!this.imeAttached) {
          const config: inputMethod.TextConfig = {
            inputAttribute: {
              textInputType: inputMethod.TextInputType.NONE,
              enterKeyType: inputMethod.EnterKeyType.NONE
            },
            cursorInfo: this.cursorInfoForIme()
          };
          const options: inputMethod.AttachOptions = { showKeyboard: showKeyboard };
          await this.imeController.attachWithUIContext(this.getUIContext(), config, options);
          this.imeAttached = true;
          this.bindImeEvents();
          console.info('[ime] attached showKeyboard=' + showKeyboard);
        } else if (showKeyboard) {
          await this.imeController.showTextInput();
        }
          this.updateImeCursor();
        return;
      } catch (err) {
        // A focus change (e.g. closing the settings sheet) can invalidate the
        // client while the flag still says attached; detach and retry once.
        console.warn('[ime] attach attempt ' + attempt + ' failed: ' + JSON.stringify(err));
        failure = err as BusinessError;
        this.imeAttached = false;
        this.imeEventsBound = false;
        await this.detachIme();
      }
    }
    this.useSentinel = true;
    if (failure !== undefined) {
      this.reportError('绑定输入法', failure);
    }
  }

  private async detachIme(): Promise<void> {
    try {
      await this.imeController.hideTextInput();
    } catch (err) {
      // Keyboard may already be hidden.
    }
    try {
      await this.imeController.detach();
    } catch (err) {
      // Already detached or no client.
    }
    this.imeAttached = false;
    this.imeEventsBound = false;
    this.previewEventsBound = false;
  }

  private async hideImeKeyboard(): Promise<void> {
    if (!this.imeAttached) {
      return;
    }
    try {
      await this.imeController.hideTextInput();
    } catch (err) {
      // Keyboard may already be hidden.
    }
  }

  /** Opening the settings sheet steals window focus from the IME client; detach
   *  before showing it and force a fresh attach when it closes. */
  private onSettingsChanged(): void {
    if (this.showSettings) {
      this.hideImeKeyboard();
      this.detachIme();
    } else {
      this.imeAttached = false;
      this.imeEventsBound = false;
    }
  }

  /** A session exited: Termux-like behaviour is to close that tab immediately and
   *  leave the app when the last session is gone. */
  private onRootfsStaged(): void {
    // Staging finished: clean up a tab that died before bash existed.
    this.handleSessionEvent();
  }

  private handleSessionEvent(): void {
    this.refreshTabs();
    const dead = this.tabs.filter((tab: TabInfo) => !tab.alive);
    if (dead.length === 0) {
      return;
    }
    if (!this.rootfsStaged) {
      // Cold start: the first spawn raced the rootfs extraction (no bash yet).
      // Keep the tab; the native side spawns a real shell once staging finishes.
      return;
    }
    if (this.tabs.length <= 1) {
      this.quitApp();
      return;
    }
    for (const tab of dead) {
      try {
        termBridge.closeTab(tab.id);
      } catch (err) {
        console.error('[session] close exited tab failed: ' + JSON.stringify(err));
      }
    }
    this.refreshTabs();
  }

  private quitApp(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      context.terminateSelf().catch((err: BusinessError) => {
        console.error('[session] terminateSelf failed: ' + JSON.stringify(err));
      });
    } catch (err) {
      console.error('[session] terminateSelf failed: ' + JSON.stringify(err));
    }
  }

  /** Cursor rect in absolute screen px (XComponent origin + safe area offset). */
  private cursorInfoForIme(): inputMethod.CursorInfo {
    let left = 0;
    let top = 0;
    let width = 1;
    let height = 1;
    try {
      const rect = termBridge.getCursorRect();
      left = rect.left;
      top = rect.top;
      width = rect.width;
      height = rect.height;
    } catch (err) {
      // Keep the fallback rect.
    }
    // During composition the IME caret sits after the preview text, so the
    // candidate window must be anchored there instead of on the terminal cell.
    if (this.previewText.length > 0) {
      left += this.previewText.length * width;
    }
    let offsetY = 0;
    try {
      offsetY = this.getUIContext().vp2px(this.safeTop);
    } catch (err) {
      offsetY = 0;
    }
    return {
      left: Math.max(0, Math.round(left)),
      top: Math.max(0, Math.round(top + offsetY)),
      width: Math.max(1, Math.round(width)),
      height: Math.max(1, Math.round(height))
    };
  }

  private updateImeCursor(): void {
    if (!this.imeAttached) {
      return;
    }
    try {
      this.imeController.updateCursor(this.cursorInfoForIme());
    } catch (err) {
      // Cursor updates are best effort.
    }
  }

  /** Preview text (pinyin composition) arrives through dedicated callbacks; it must
   *  be subscribed before attach and is rendered as an overlay, never in the VT grid. */
  private bindPreviewEvents(): void {
    if (this.previewEventsBound) {
      return;
    }
    this.previewEventsBound = true;
    try {
      const controller = this.imeController;
      controller.on('setPreviewText', (text: string, range: inputMethod.Range) => {
        console.info('[ime] preview ' + JSON.stringify(text) + ' ' + range.start + ':' + range.end);
        this.previewText = text;
        this.refreshPreviewGeometry();
        this.updateImeCursor();
      });
      controller.on('finishTextPreview', () => {
        console.info('[ime] preview finished');
        this.previewText = '';
        this.updateImeCursor();
      });
    } catch (err) {
      this.previewEventsBound = false;
      console.error('[ime] preview binding failed: ' + JSON.stringify(err));
    }
  }

  private refreshPreviewGeometry(): void {
    try {
      const rect = termBridge.getCursorRect();
      const scale = Math.max(1, this.getUIContext().vp2px(1));
      this.previewLeft = rect.left / scale;
      this.previewTop = rect.top / scale;
      this.previewHeight = Math.max(8, rect.height / scale);
      this.previewFontSize = Math.max(10, this.previewHeight * 0.82);
    } catch (err) {
      // Keep the previous geometry.
    }
  }

  /** DECCKM-aware cursor key sequence (CSI vs SS3). */
  private cursorKeySeq(letter: string): string {
    let application = false;
    try {
      application = termBridge.getCursorKeysMode();
    } catch (err) {
      application = false;
    }
    return application ? ('\x1bO' + letter) : ('\x1b[' + letter);
  }

  private bindImeEvents(): void {
    if (this.imeEventsBound) {
      return;
    }
    this.imeEventsBound = true;
    try {
      this.bindImeEventsInner();
    } catch (err) {
      // Event binding requires an attached client; the next attach retries.
      this.imeEventsBound = false;
      console.error('[ime] bind events failed: ' + JSON.stringify(err));
    }
  }

  private bindImeEventsInner(): void {
    const controller = this.imeController;
    // A detach/re-attach cycle must not leave duplicate listeners behind.
    controller.off('insertText');
    controller.off('deleteLeft');
    controller.off('deleteRight');
    controller.off('moveCursor');
    controller.off('sendFunctionKey');
    controller.off('selectByRange');
    controller.off('selectByMovement');
    controller.off('handleExtendAction');
    controller.on('insertText', (text: string) => {
      console.info('[ime] insertText ' + JSON.stringify(text));
      this.termWrite(text);
    });
    controller.on('deleteLeft', (length: number) => {
      console.info('[ime] deleteLeft ' + length);
      for (let i = 0; i < length; i++) {
        this.termWrite('\x7f');
      }
    });
    controller.on('deleteRight', (length: number) => {
      console.info('[ime] deleteRight ' + length);
      for (let i = 0; i < length; i++) {
        this.termWrite('\x1b[3~');
      }
    });
    controller.on('moveCursor', (direction: inputMethod.Direction) => {
      console.info('[ime] moveCursor ' + direction);
      let seq = '';
      if (direction === inputMethod.Direction.CURSOR_UP) {
        seq = this.cursorKeySeq('A');
      } else if (direction === inputMethod.Direction.CURSOR_DOWN) {
        seq = this.cursorKeySeq('B');
      } else if (direction === inputMethod.Direction.CURSOR_LEFT) {
        seq = this.cursorKeySeq('D');
      } else if (direction === inputMethod.Direction.CURSOR_RIGHT) {
        seq = this.cursorKeySeq('C');
      }
      if (seq.length > 0) {
        this.termWrite(seq);
      }
    });
    controller.on('sendFunctionKey', (functionKey: inputMethod.FunctionKey) => {
      // For a terminal every function-key delivery is the primary action key
      // (小艺 sends NONE for the ordinary Enter key), so always submit.
      console.info('[ime] sendFunctionKey ' + functionKey.enterKeyType);
      this.termWrite('\r');
    });
    controller.on('selectByRange', (range: inputMethod.Range) => {
      console.info('[ime] selectByRange ' + range.start + ':' + range.end);
    });
    controller.on('selectByMovement', (movement: inputMethod.Movement) => {
      console.info('[ime] selectByMovement ' + movement.direction);
    });
    controller.on('handleExtendAction', (action: inputMethod.ExtendAction) => {
      console.info('[ime] extendAction ' + action);
    });
  }

  private createSession(): void {
    try {
      termBridge.createTab();
      this.refreshTabs();
    } catch (err) {
      this.reportError('新建会话', err as BusinessError);
    }
  }

  private switchSession(tabId: number): void {
    try {
      termBridge.switchTab(tabId);
      this.refreshTabs();
      this.focusTerminalIme();
    } catch (err) {
      this.reportError('切换会话', err as BusinessError);
    }
  }

  private closeSession(tabId: number): void {
    try {
      const nextActive = termBridge.closeTab(tabId);
      if (nextActive === 0) {
        this.toast('至少需要保留一个会话');
      }
      this.refreshTabs();
    } catch (err) {
      this.reportError('关闭会话', err as BusinessError);
    }
  }

  private resetTerminal(): void {
    try {
      termBridge.resetTerminal();
    } catch (err) {
      this.reportError('重置终端', err as BusinessError);
    }
  }

  private setCursorStyle(style: number): void {
    this.cursorStyle = style;
    try {
      termBridge.setCursorStyle(style);
    } catch (err) {
      this.reportError('设置光标样式', err as BusinessError);
    }
  }

  private async pasteClipboard(): Promise<void> {
    try {
      const data = await pasteboard.getSystemPasteboard().getData();
      const text = data.getPrimaryText();
      if (text !== undefined && text.length > 0) {
        this.termWrite(text.replace(/\r?\n/g, '\r'));
      }
    } catch (err) {
      this.reportError('读取剪贴板', err as BusinessError);
    }
  }

  private sendKey(seq: string): void {
    if (this.ctrlActive && seq.length === 1) {
      const code = seq.toUpperCase().charCodeAt(0);
      if (code >= 64 && code <= 95) {
        this.ctrlActive = false;
        if (code === 67) {
          this.sendSignal(2);
          return;
        }
        this.termWrite(String.fromCharCode(code - 64));
        return;
      }
    }
    if (this.altActive) {
      this.altActive = false;
      this.termWrite('\x1b' + seq);
      return;
    }
    this.termWrite(seq);
  }

  private isKeyActive(keyId: string): boolean {
    if (keyId === 'ctrl') {
      return this.ctrlActive;
    }
    if (keyId === 'alt') {
      return this.altActive;
    }
    if (keyId === 'fn') {
      return this.fnActive;
    }
    return false;
  }

  /** Converts a gesture position to surface pixels (the native side maps them to cells). */
  private gesturePx(event: GestureEvent): number[] {
    try {
      const finger = event.fingerList[0];
      if (finger !== undefined) {
        const scale = this.getUIContext().vp2px(1);
        return [finger.localX * scale, finger.localY * scale];
      }
    } catch (err) {
      // Fall through to the zero position.
    }
    return [0, 0];
  }

  private beginSelection(event: GestureEvent, kind: number): void {
    const point = this.gesturePx(event);
    let ok = false;
    try {
      ok = termBridge.selectionBegin(point[0], point[1], kind);
    } catch (err) {
      this.reportError('选择文本', err as BusinessError);
    }
    this.selecting = ok;
    if (ok) {
      this.hideImeKeyboard();
    }
  }

  private extendSelection(event: GestureEvent): void {
    if (!this.selecting) {
      return;
    }
    const point = this.gesturePx(event);
    try {
      termBridge.selectionExtend(point[0], point[1]);
    } catch (err) {
      // Drag extension is best effort.
    }
  }

  private clearSelection(): void {
    if (!this.selecting) {
      return;
    }
    try {
      termBridge.selectionClear();
    } catch (err) {
      // Clearing is best effort.
    }
    this.selecting = false;
  }

  private copySelection(): void {
    if (!this.selecting) {
      return;
    }
    try {
      const text = termBridge.selectionText();
      if (text.length === 0) {
        this.toast('没有可复制的文本');
        this.clearSelection();
        return;
      }
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      pasteboard.getSystemPasteboard().setData(data).then(() => {
        this.toast('已复制 ' + text.length + ' 个字符');
      }).catch((err: BusinessError) => {
        this.reportError('复制', err);
      });
    } catch (err) {
      this.reportError('复制', err as BusinessError);
    }
    this.clearSelection();
  }

  private selectAllText(): void {
    try {
      this.selecting = termBridge.selectionAll();
    } catch (err) {
      this.reportError('全选', err as BusinessError);
    }
  }

  private onKeyTap(keyId: string): void {
    switch (keyId) {
      case 'ctrl': this.ctrlActive = !this.ctrlActive; break;
      case 'alt': this.altActive = !this.altActive; break;
      case 'fn': this.fnActive = !this.fnActive; break;
      case 'esc': this.sendKey('\x1b'); break;
      case 'tab': this.sendKey('\t'); break;
      case 'left': this.sendKey(this.cursorKeySeq('D')); break;
      case 'up': this.sendKey(this.cursorKeySeq('A')); break;
      case 'down': this.sendKey(this.cursorKeySeq('B')); break;
      case 'right': this.sendKey(this.cursorKeySeq('C')); break;
      case 'slash': this.sendKey('/'); break;
      case 'dash': this.sendKey('-'); break;
      case 'pipe': this.sendKey('|'); break;
      case 'tilde': this.sendKey('~'); break;
      case 'home': this.sendKey('\x1b[H'); break;
      case 'end': this.sendKey('\x1b[F'); break;
      case 'pgup': this.sendKey('\x1b[5~'); break;
      case 'pgdn': this.sendKey('\x1b[6~'); break;
      case 'f1': this.sendKey('\x1bOP'); break;
      case 'f2': this.sendKey('\x1bOQ'); break;
      case 'f3': this.sendKey('\x1bOR'); break;
      case 'f4': this.sendKey('\x1bOS'); break;
      case 'f5': this.sendKey('\x1b[15~'); break;
      case 'f6': this.sendKey('\x1b[17~'); break;
      case 'f7': this.sendKey('\x1b[18~'); break;
      case 'f8': this.sendKey('\x1b[19~'); break;
      case 'settings': this.showSettings = true; break;
      default: break;
    }
  }

  private cellWidth(): number {
    return Math.max(24, this.unitWidth - KEY_GAP * 2);
  }

  @Builder
  PasteKey() {
    Column() {
      PasteButton({ icon: PasteIconStyle.LINES, buttonType: ButtonType.Normal })
        .width(this.cellWidth())
        .height(KEY_HEIGHT - 4)
        .iconSize(14)
        .iconColor('#D8DEE9')
        .backgroundColor('#05070A')
        .borderRadius(4)
        .onClick((event: ClickEvent, result: PasteButtonOnClickResult, error?: BusinessError<void>) => {
          if (result === PasteButtonOnClickResult.SUCCESS) {
            this.pasteClipboard().catch((err: BusinessError) => {
              this.reportError('粘贴', err);
            });
          } else {
            const code = error !== undefined ? String(error.code) : 'unknown';
            this.toast('粘贴授权失败：' + code);
          }
        })
    }
    .width(this.unitWidth)
    .height(KEY_HEIGHT)
    .justifyContent(FlexAlign.Center)
  }

  @Builder
  SettingsSheet() {
    Scroll() {
      Column({ space: 16 }) {
        Text('StarShell 设置')
          .fontSize(18)
          .fontWeight(FontWeight.Bold)
          .fontColor('#E5E9F0')
          .width('100%')

        Column({ space: 8 }) {
          Row() {
            Text('字体缩放').fontSize(14).fontColor('#D8DEE9')
            Blank()
            Text(Math.round(this.fontScale * 100).toString() + '%').fontSize(14).fontColor('#7DCFFF')
          }
          .width('100%')

          Slider({ value: this.fontScale * 100, min: 60, max: 200, step: 5 })
            .selectedColor('#7DCFFF')
            .onChange((value: number) => {
              this.applyFontScale(value / 100);
            })
        }

        Column({ space: 8 }) {
          Text('光标样式').fontSize(14).fontColor('#D8DEE9').width('100%')
          Row({ space: 8 }) {
            ForEach(['块状', '竖线', '下划线'], (name: string, idx: number) => {
              Button(name)
                .layoutWeight(1)
                .height(36)
                .fontSize(12)
                .fontColor(this.cursorStyle === idx ? '#000000' : '#D8DEE9')
                .backgroundColor(this.cursorStyle === idx ? '#7DCFFF' : '#1E2430')
                .onClick(() => {
                  this.setCursorStyle(idx);
                })
            }, (name: string) => name)
          }
          .width('100%')
        }

        Button('重置终端')
          .width('100%')
          .height(40)
          .fontSize(13)
          .fontColor('#F7768E')
          .backgroundColor('#2B1A22')
          .onClick(() => {
            this.resetTerminal();
          })
      }
      .padding(20)
      .width('100%')
    }
    .width('100%')
    .height(300)
    .scrollBar(BarState.Off)
  }

  @Builder
  SessionStrip() {
    Row() {
      Scroll() {
        Row({ space: 4 }) {
          ForEach(this.tabs, (tab: TabInfo) => {
            Row() {
              Row() {
                Text('#' + tab.id.toString())
                  .fontSize(12)
                  .fontColor(tab.active ? '#7DCFFF' : (tab.alive ? '#8B949E' : '#F7768E'))
                  .fontWeight(tab.active ? FontWeight.Bold : FontWeight.Normal)
              }
              .padding({ left: 8, right: 6, top: 3, bottom: 3 })
              .onClick(() => {
                this.switchSession(tab.id);
              })

              Text(tab.alive ? '×' : '!')
                .fontSize(13)
                .fontColor(tab.alive ? '#8B949E' : '#F7768E')
                .padding({ left: 6, right: 8, top: 3, bottom: 3 })
                .onClick(() => {
                  this.closeSession(tab.id);
                })
            }
            .borderRadius(6)
            .backgroundColor(tab.active ? '#16202C' : '#0D1017')
          }, (tab: TabInfo) => tab.id.toString() + ':' + (tab.active ? '1' : '0') + (tab.alive ? '1' : '0'))
        }
        .constraintSize({ minWidth: '100%' })
      }
      .scrollable(ScrollDirection.Horizontal)
      .scrollBar(BarState.Off)
      .layoutWeight(1)

      Text('+')
        .width(32)
        .height(28)
        .fontSize(18)
        .fontColor('#7DCFFF')
        .textAlign(TextAlign.Center)
        .borderRadius(6)
        .backgroundColor('#0D1017')
        .onClick(() => {
          this.createSession();
        })
    }
    .width('100%')
    .height(30)
    .padding({ left: 8, right: 8 })
    .backgroundColor('#05070A')
  }

  build() {
    Column() {
      Stack({ alignContent: Alignment.TopStart }) {
        XComponent({
          id: 'starshell_surface',
          type: XComponentType.SURFACE,
          libraryname: 'term_bridge',
          controller: this.xcomponentController
        })
          .id('starshell_surface')
          .width('100%')
          .height('100%')
          .backgroundColor('#000000')
          .gesture(
            GestureGroup(GestureMode.Exclusive,
              PinchGesture({ fingers: 2, distance: 1 })
                .onActionStart(() => {
                  this.pinchStartScale = this.fontScale;
                  this.lastPinchMs = 0;
                })
                .onActionUpdate((event: GestureEvent) => {
                  const now = Date.now();
                  if (now - this.lastPinchMs < 33) {
                    return;
                  }
                  this.lastPinchMs = now;
                  // event.scale is cumulative from the gesture start, so derive the
                  // target from the scale captured onActionStart instead of
                  // multiplying the current font every frame (that ran away). A 0.85
                  // exponent only slightly damps the raw pinch (kept close to 1:1 so
                  // the gesture feels responsive) and the tiny dead zone filters
                  // jitter without making the gesture hard to trigger.
                  const damped = Math.pow(Math.max(0.2, event.scale), 0.85);
                  const target = this.pinchStartScale * damped;
                  if (Math.abs(target - this.fontScale) < 0.008) {
                    return;
                  }
                  this.applyFontScale(target);
                })
                .onActionEnd((event: GestureEvent) => {
                  const damped = Math.pow(Math.max(0.2, event.scale), 0.85);
                  this.applyFontScale(this.pinchStartScale * damped);
                }),
              LongPressGesture({ repeat: false, duration: 380 })
                .onAction((event: GestureEvent) => {
                  this.beginSelection(event, 1);
                }),
              // Single-finger pan only: a two-finger gesture is a pinch, and a
              // multi-finger pan would steal it before PinchGesture recognises.
              PanGesture({ direction: PanDirection.All, distance: 4, fingers: 1 })
                .onActionStart(() => {
                  this.panAccumY = 0;
                })
                .onActionUpdate((event: GestureEvent) => {
                  if (this.selecting) {
                    this.extendSelection(event);
                    return;
                  }
                  let cellHeight = 45;
                  try {
                    cellHeight = Math.max(20, termBridge.getCellHeight());
                  } catch (err) {
                    cellHeight = 45;
                  }
                  const delta = event.offsetY - this.panAccumY;
                  const rows = Math.trunc(delta / cellHeight);
                  if (rows !== 0) {
                    this.panAccumY += rows * cellHeight;
                    this.scrollTerminal(-rows);
                  }
                }),
              TapGesture({ count: 1 })
                .onAction(() => {
                  if (this.selecting) {
                    this.clearSelection();
                    return;
                  }
                  this.focusTerminalIme();
                })
            )
          )

        if (this.previewText.length > 0) {
          Text(this.previewText)
            .fontSize(this.previewFontSize)
            .fontColor('#7DCFFF')
            .fontFamily('monospace')
            .backgroundColor('#E6000000')
            .padding({ left: 2, right: 2, top: 0, bottom: 0 })
            .borderRadius(2)
            .height(this.previewHeight)
            .position({ x: this.previewLeft, y: this.previewTop })
            .hitTestBehavior(HitTestMode.None)
            .focusable(false)
        }

        if (this.useSentinel) {
        TextInput({ text: $$this.imeBuffer })
          .id('ime_sink')
          .width(1)
          .height(1)
          .position({ x: 0, y: 0 })
          .opacity(0.01)
          .fontColor('#00000000')
          .backgroundColor('#00000000')
          .caretColor('#00000000')
          .hitTestBehavior(HitTestMode.None)
          .enterKeyType(EnterKeyType.Send)
          .onChange((value: string) => {
            if (value === IME_SENTINEL) {
              return;
            }
            if (value.length === 0) {
              this.termWrite('\x7f');
            } else {
              const inserted = value.startsWith(IME_SENTINEL) ? value.substring(1) : value;
              for (const ch of inserted) {
                if (ch.length === 1 && ch.charCodeAt(0) < 128) {
                  this.sendKey(ch);
                } else {
                  this.termWrite(ch);
                }
              }
            }
            this.imeBuffer = IME_SENTINEL;
          })
          .onSubmit((enterKey: EnterKeyType, event: SubmitEvent) => {
            event.keepEditableState();
            this.termWrite('\r');
          })
        }

        if (this.selecting) {
          Column() {
            Row({ space: 8 }) {
              Button('复制')
                .height(30)
                .fontSize(12)
                .fontColor('#000000')
                .backgroundColor('#7DCFFF')
                .onClick(() => {
                  this.copySelection();
                })
              Button('全选')
                .height(30)
                .fontSize(12)
                .fontColor('#D8DEE9')
                .backgroundColor('#1E2430')
                .onClick(() => {
                  this.selectAllText();
                })
              Button('取消')
                .height(30)
                .fontSize(12)
                .fontColor('#D8DEE9')
                .backgroundColor('#1E2430')
                .onClick(() => {
                  this.clearSelection();
                })
            }
            .padding({ left: 10, right: 10, top: 6, bottom: 6 })
            .backgroundColor('#10131AF2')
            .borderRadius(8)
          }
          .width('100%')
          .height('100%')
          .justifyContent(FlexAlign.End)
          .alignItems(HorizontalAlign.Center)
          .padding({ bottom: 12 })
          .hitTestBehavior(HitTestMode.Transparent)
        }
      }
      .layoutWeight(1)
      .width('100%')

      this.SessionStrip()

      Column({ space: 2 }) {
        Row() {
          ForEach(this.mainKeys, (key: KeyDef) => {
            Text(key.label)
              .width(this.cellWidth())
              .height(KEY_HEIGHT)
              .margin({ left: KEY_GAP, right: KEY_GAP })
              .fontSize(12)
              .fontWeight(this.isKeyActive(key.id) ? FontWeight.Bold : FontWeight.Medium)
              .fontColor(this.isKeyActive(key.id) ? '#7DCFFF' : '#D8DEE9')
              .textAlign(TextAlign.Center)
              .backgroundColor(this.isKeyActive(key.id) ? '#16202C' : '#000000')
              .borderRadius(4)
              .focusable(false)
              .stateStyles({ pressed: { .backgroundColor('#2B3648') } })
              .onClick(() => {
                this.onKeyTap(key.id);
              })
          }, (key: KeyDef) => key.id)
        }
        .width('100%')

        if (this.fnActive) {
          Scroll() {
            Row({ space: 2 }) {
              ForEach(this.fnKeys, (key: KeyDef) => {
                if (key.id === 'paste') {
                  this.PasteKey()
                } else {
                  Text(key.label)
                    .width(this.cellWidth())
                    .height(KEY_HEIGHT)
                    .fontSize(12)
                    .fontWeight(this.isKeyActive(key.id) ? FontWeight.Bold : FontWeight.Medium)
                    .fontColor(this.isKeyActive(key.id) ? '#7DCFFF' : '#D8DEE9')
                    .textAlign(TextAlign.Center)
                    .backgroundColor(this.isKeyActive(key.id) ? '#16202C' : '#000000')
                    .borderRadius(4)
                    .focusable(false)
                    .stateStyles({ pressed: { .backgroundColor('#2B3648') } })
                    .onClick(() => {
                      this.onKeyTap(key.id);
                    })
                }
              }, (key: KeyDef) => key.id)
            }
          }
          .scrollable(ScrollDirection.Horizontal)
          .scrollBar(BarState.Off)
          .width('100%')
        }
      }
      .width('100%')
      .padding({
        left: 6,
        right: 6,
        top: 2,
        // The soft keyboard already shrinks the window (RESIZE); the navigation
        // inset must not be added on top of the keys in that state.
        bottom: this.keyboardVisible ? 2 : 6 + this.safeBottom
      })
      .backgroundColor('#000000')
      .onAreaChange((oldValue: Area, newValue: Area) => {
        const width = newValue.width as number;
        const unit = (width - 12) / KEY_BAR_COLUMNS;
        if (unit > 0 && Math.abs(unit - this.unitWidth) > 0.5) {
          this.unitWidth = unit;
        }
      })
    }
    .width('100%')
    .height('100%')
    .padding({ top: this.safeTop })
    .backgroundColor('#000000')
    .bindSheet($$this.showSettings, this.SettingsSheet(), {
      height: 360,
      backgroundColor: '#10131A',
      showClose: true
    })
  }
}