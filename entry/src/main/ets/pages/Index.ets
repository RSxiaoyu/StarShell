import { common } from '@kit.AbilityKit';
import { AppStorageV2, PersistenceV2, window } from '@kit.ArkUI';
import { BusinessError, pasteboard } from '@kit.BasicServicesKit';
import { KeyCode } from '@kit.InputKit';
import termBridge from 'libterm_bridge.so';
import { ExtraKeysBar } from '../components/ExtraKeysBar';
import { SessionStripBuilder } from '../components/SessionStrip';
import { SettingsSheetContent } from '../components/SettingsSheet';
import { ImeClient, PreviewGeometry } from '../ime/ImeClient';
import { AppPreferences, RuntimeShellState, SessionListState, TabInfo } from '../state/AppShellState';
import { BackgroundKeepAlive } from '../platform/BackgroundKeepAlive';
import { resetLinuxEnvironment, runtimeAbi } from '../platform/RootfsManager';

const IME_SENTINEL: string = ' ';

@Entry
@ComponentV2
struct Index {
  @Local ctrlActive: boolean = false;
  @Local altActive: boolean = false;
  @Local fnActive: boolean = false;
  @Local selecting: boolean = false;
  @Local imeBuffer: string = IME_SENTINEL;
  @Local showSettings: boolean = false;
  @Local useSentinel: boolean = false;
  @Local previewText: string = '';
  @Local previewLeft: number = 0;
  @Local previewTop: number = 0;
  @Local previewFontSize: number = 14;
  @Local previewHeight: number = 16;

  @Local prefs: AppPreferences = PersistenceV2.connect(AppPreferences, 'starshell_prefs', () => new AppPreferences())!;
  @Local runtime: RuntimeShellState = AppStorageV2.connect(RuntimeShellState, 'starshell_runtime', () => new RuntimeShellState())!;
  @Local sessionState: SessionListState = new SessionListState();

  private xcomponentController: XComponentController = new XComponentController();
  private imeClient: ImeClient | undefined = undefined;
  private panAccumY: number = 0;
  private panFlingTimer: number = -1;
  private keyboardAnimTimer: number = -1;
  private keyboardAnimStartMs: number = 0;
  private keyboardAnimFromPx: number = 0;
  private keyboardAnimTargetPx: number = 0;
  private keyboardDisplayPx: number = 0;
  private startupCheckTimer: number = -1;
  private initOverlayTimer: number = -1;
  private cachedCellHeight: number = 45;
  private cachedDensity: number = 2.5;
  private boundWindow: window.Window | undefined = undefined;
  private windowEventCallback: ((event: window.WindowEventType) => void) | undefined = undefined;
  private lastPinchMs: number = 0;
  private pinchStartScale: number = 1.0;
  private lastTabsSignature: string = '';
  private reportedRendererFailure: boolean = false;
  private notifiedRootfsError: string = '';
  @Local showResetConfirm: boolean = false;
  @Local resetPreserveRoot: boolean = true;
  @Local resetBusy: boolean = false;
  @Local resetStatus: string = '';
  @Local initOverlay: boolean = false;

  private ensureImeClient(): ImeClient {
    if (this.imeClient === undefined) {
      this.imeClient = new ImeClient({
        getUIContext: () => this.getUIContext(),
        getSafeTop: () => this.runtime.safeTop,
        onInsertText: (text: string) => this.handleImeText(text),
        onWrite: (data: string) => this.termWrite(data),
        onFallbackToSentinel: () => {
          this.useSentinel = true;
        },
        isKeyboardVisible: () => this.runtime.keyboardVisible,
        onPreviewChange: (preview: PreviewGeometry) => {
          this.previewText = preview.text;
          this.previewLeft = preview.left;
          this.previewTop = preview.top;
          this.previewFontSize = preview.fontSize;
          this.previewHeight = preview.height;
        },
        onError: (action: string, error: BusinessError) => this.reportError(action, error)
      });
    }
    return this.imeClient;
  }

  aboutToAppear(): void {
    this.refreshTabs();
    this.registerEventSink();
    this.notifyRootfsError();
    const ime = this.ensureImeClient();
    if (!ime.attachSupported) {
      this.useSentinel = true;
    }
    this.bindWindowFocus();
    this.startupCheckTimer = setTimeout(() => {
      this.startupCheckTimer = -1;
      this.checkBridgeStatus();
    }, 1500);
    // First launch: the rootfs is extracted asynchronously.  Show the
    // initialization overlay instead of flashing a placeholder shell; the
    // terminal page stays empty until the real bash exists.
    this.initOverlayTimer = setTimeout(() => {
      this.initOverlayTimer = -1;
      if (!this.runtime.rootfsStaged && this.runtime.rootfsError.length === 0) {
        this.initOverlay = true;
        this.imeClient?.hideKeyboard();
      }
    }, 700);
  }

  aboutToDisappear(): void {
    this.stopPanFling();
    if (this.keyboardAnimTimer !== -1) {
      clearInterval(this.keyboardAnimTimer);
      this.keyboardAnimTimer = -1;
    }
    if (this.startupCheckTimer !== -1) {
      clearTimeout(this.startupCheckTimer);
      this.startupCheckTimer = -1;
    }
    if (this.initOverlayTimer !== -1) {
      clearTimeout(this.initOverlayTimer);
      this.initOverlayTimer = -1;
    }
    if (this.boundWindow !== undefined && this.windowEventCallback !== undefined) {
      try {
        this.boundWindow.off('windowEvent', this.windowEventCallback);
      } catch (_e) {
        // Window may already be destroyed.
      }
      this.boundWindow = undefined;
      this.windowEventCallback = undefined;
    }
    this.imeClient?.detach();
  }

  onPageShow(): void {
    this.refreshTabs();
    this.checkBridgeStatus();
    try {
      termBridge.setWindowActive(true);
    } catch (err) {
      // Focus tracking is best effort.
    }
  }

  onPageHide(): void {
    this.imeClient?.hideKeyboard();
  }

  onBackPress(): boolean {
    // With the keyboard up, Back hides it instead of leaving the app.
    if (this.runtime.keyboardVisible) {
      this.imeClient?.hideKeyboard();
      return true;
    }
    return false;
  }

  private registerEventSink(): void {
    try {
      termBridge.setEventSink((kind: number, detail: string) => {
        if (kind === 1) {
          if (detail === 'runtime ready') {
            this.runtime.rootfsStaged = true;
            this.initOverlay = false;
            if (this.sessionState.tabs.length === 0) {
              this.createSession();
            }
          } else if (detail === 'runtime stage failed') {
            this.initOverlay = false;
            this.runtime.rootfsError = this.rootfsFailureDetail();
          } else if (detail === 'initial session ready') {
            this.syncPersistedSettings();
          }
          this.handleSessionEvent();
        } else if (kind === 2 && !this.reportedRendererFailure) {
          this.reportedRendererFailure = true;
          this.toast('渲染错误：' + detail);
        } else if (kind === 3) {
          this.setSystemClipboard(detail);
        }
      });
    } catch (err) {
      // Event sink is a diagnostics channel.
    }
  }

  /** OSC 52 from a terminal program: write-only clipboard update, with no read-back. */
  private setSystemClipboard(text: string): void {
    try {
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, text);
      pasteboard.getSystemPasteboard().setData(data).then(() => {
        console.info('OSC 52 已写入剪贴板：' + text.length + ' 个字符');
      }).catch((err: BusinessError) => {
        console.error('OSC 52 写入剪贴板失败：code=' + err.code + ' message=' + err.message);
      });
    } catch (err) {
      const error = err as BusinessError;
      console.error('OSC 52 写入剪贴板失败：code=' + error.code + ' message=' + error.message);
    }
  }

  /** Detail of a failed background rootfs extraction (`rootfsStageStatus`), for the failure toast. */
  private rootfsFailureDetail(): string {
    try {
      const stage = termBridge.rootfsStageStatus();
      if (stage.detail.length > 0) {
        return stage.detail;
      }
    } catch (_e) {
      // Status query is best effort; fall through to the generic message.
    }
    return 'rootfs 解包失败';
  }

  private notifyRootfsError(): void {
    const error = this.runtime.rootfsError;
    if (error.length === 0 || error === this.notifiedRootfsError) {
      return;
    }
    this.notifiedRootfsError = error;
    this.toast('运行时准备失败：' + error);
  }

  private syncPersistedSettings(): void {
    if (Math.abs(this.prefs.fontScale - 1.0) > 0.005) {
      this.applyFontScale(this.prefs.fontScale);
    }
    if (this.prefs.cursorStyle !== 0) {
      this.setCursorStyle(this.prefs.cursorStyle);
    }
  }

  private toast(message: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: message, duration: 2200 });
    } catch (err) {
      // Best-effort diagnostics.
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
        this.sessionState.tabs = next;
      }
      BackgroundKeepAlive.setLiveSessions(next.filter((tab: TabInfo) => tab.alive).length);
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
      this.imeClient?.updateCursor();
    } catch (err) {
      this.reportError('写入终端', err as BusinessError);
    }
  }

  private handleImeText(text: string): void {
    if (!this.ctrlActive && !this.altActive) {
      this.termWrite(text);
      return;
    }
    for (const ch of text) {
      if (ch.length === 1 && ch.charCodeAt(0) < 128) {
        this.sendKey(ch);
      } else {
        this.termWrite(ch);
      }
    }
  }

  private sendSignal(sig: number): void {
    try {
      termBridge.sendSignal(sig);
    } catch (err) {
      this.reportError('发送信号', err as BusinessError);
    }
  }

  private stopPanFling(): void {
    if (this.panFlingTimer !== -1) {
      clearInterval(this.panFlingTimer);
      this.panFlingTimer = -1;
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
    this.prefs.fontScale = clamped;
    try {
      termBridge.setFontScale(clamped);
    } catch (err) {
      this.reportError('调整字号', err as BusinessError);
    }
  }

  private async bindWindowFocus(): Promise<void> {
    try {
      const host = this.getUIContext().getHostContext();
      if (host === undefined) {
        return;
      }
      const win: window.Window = await window.getLastWindow(host);
      const onWindowEvent = (event: window.WindowEventType) => {
        const active = event !== window.WindowEventType.WINDOW_INACTIVE
          && event !== window.WindowEventType.WINDOW_HIDDEN;
        try {
          termBridge.setWindowActive(active);
        } catch (err) {
          // Focus tracking is best effort.
        }
        if (!active) {
          this.imeClient?.hideKeyboard();
        }
      };
      this.boundWindow = win;
      this.windowEventCallback = onWindowEvent;
      win.on('windowEvent', onWindowEvent);
    } catch (err) {
      // Window focus binding is best effort.
    }
  }

  private refreshGestureMetrics(): void {
    try {
      this.cachedCellHeight = Math.max(20, termBridge.getCellHeight());
    } catch (_e) {
      this.cachedCellHeight = 45;
    }
    try {
      this.cachedDensity = Math.max(0.5, this.getUIContext().vp2px(1));
    } catch (_e) {
      this.cachedDensity = 2.5;
    }
  }

  private toggleKeyboard(): void {
    const ime = this.ensureImeClient();
    if (this.runtime.keyboardVisible) {
      ime.hideKeyboard();
    } else {
      ime.show(true);
    }
  }

  private focusTerminalIme(): void {
    const ime = this.ensureImeClient();
    if (ime.attachSupported && !this.useSentinel) {
      ime.show(true);
      return;
    }
    try {
      this.getUIContext().getFocusController().requestFocus('ime_sink');
    } catch (err) {
      this.reportError('聚焦输入法', err as BusinessError);
    }
  }

  @Monitor('showSettings')
  onSettingsChanged(): void {
    if (this.showSettings) {
      // Keep the input-method attachment alive while the sheet is open; the
      // keyboard is hidden anyway, and re-attaching on every open/close pair
      // churns the system input method service.
      this.imeClient?.hideKeyboard();
    }
  }

  @Monitor('runtime.keyboardHeightPx')
  onKeyboardHeightChanged(): void {
    this.startKeyboardAnimation(this.runtime.keyboardHeightPx);
  }

  /** Drives the terminal grid and key bar with the platform keyboard height.
   *  The window surface stays fixed; only the grid inset and the bar offset
   *  animate, so the view rises and falls together with the input method. */
  private startKeyboardAnimation(targetPx: number): void {
    if (this.keyboardAnimTimer !== -1) {
      clearInterval(this.keyboardAnimTimer);
      this.keyboardAnimTimer = -1;
    }
    const from = this.keyboardDisplayPx;
    if (Math.abs(from - targetPx) < 1) {
      this.keyboardDisplayPx = targetPx;
      this.runtime.keyboardHeightVp = this.toVp(targetPx);
      this.applyKeyboardInset(targetPx);
      return;
    }
    this.keyboardAnimFromPx = from;
    this.keyboardAnimTargetPx = targetPx;
    this.keyboardAnimStartMs = Date.now();
    this.keyboardAnimTimer = setInterval(() => {
      const elapsed = Date.now() - this.keyboardAnimStartMs;
      const t = Math.min(1, elapsed / 220);
      const eased = 1 - Math.pow(1 - t, 3);
      const value = this.keyboardAnimFromPx + (this.keyboardAnimTargetPx - this.keyboardAnimFromPx) * eased;
      this.keyboardDisplayPx = value;
      this.runtime.keyboardHeightVp = this.toVp(value);
      this.applyKeyboardInset(value);
      if (t >= 1) {
        if (this.keyboardAnimTimer !== -1) {
          clearInterval(this.keyboardAnimTimer);
          this.keyboardAnimTimer = -1;
        }
        this.keyboardDisplayPx = this.keyboardAnimTargetPx;
        this.runtime.keyboardHeightVp = this.toVp(this.keyboardDisplayPx);
        this.applyKeyboardInset(this.keyboardDisplayPx);
      }
    }, 16);
  }

  private toVp(px: number): number {
    try {
      return this.getUIContext().px2vp(px);
    } catch (err) {
      return px / 3.5;
    }
  }

  private applyKeyboardInset(px: number): void {
    try {
      termBridge.setKeyboardInset(Math.max(0, Math.round(px)));
    } catch (err) {
      // Inset updates are best effort.
    }
  }

  @Monitor('runtime.rootfsStaged')
  onRootfsStaged(): void {
    if (this.runtime.rootfsStaged) {
      this.initOverlay = false;
      if (this.sessionState.tabs.length === 0) {
        this.createSession();
      }
    }
    this.handleSessionEvent();
  }

  @Monitor('runtime.rootfsError')
  onRootfsError(): void {
    if (this.runtime.rootfsError.length > 0) {
      this.initOverlay = false;
    }
    this.notifyRootfsError();
  }

  private handleSessionEvent(): void {
    this.refreshTabs();
    const dead = this.sessionState.tabs.filter((tab: TabInfo) => !tab.alive);
    if (dead.length === 0 || !this.runtime.rootfsStaged) {
      return;
    }
    if (this.sessionState.tabs.length <= 1) {
      this.quitApp();
      return;
    }
    for (const tab of dead) {
      try {
        termBridge.closeTab(tab.id);
      } catch (err) {
        // Best effort cleanup.
      }
    }
    this.refreshTabs();
  }

  private quitApp(): void {
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      context.terminateSelf().catch(() => {});
    } catch (err) {
      // Ignore terminate failure.
    }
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
    this.prefs.cursorStyle = style;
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

  private gesturePx(event: GestureEvent): number[] {
    try {
      const finger = event.fingerList[0];
      if (finger !== undefined) {
        const scale = this.getUIContext().vp2px(1);
        return [finger.localX * scale, finger.localY * scale];
      }
    } catch (err) {
      // Fall through to zero position.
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
      this.imeClient?.hideKeyboard();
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

  private isModifierKeyCode(code: number): boolean {
    return code === KeyCode.KEYCODE_SHIFT_LEFT || code === KeyCode.KEYCODE_SHIFT_RIGHT
      || code === KeyCode.KEYCODE_CTRL_LEFT || code === KeyCode.KEYCODE_CTRL_RIGHT
      || code === KeyCode.KEYCODE_ALT_LEFT || code === KeyCode.KEYCODE_ALT_RIGHT
      || code === KeyCode.KEYCODE_META_LEFT || code === KeyCode.KEYCODE_META_RIGHT
      || code === KeyCode.KEYCODE_CAPS_LOCK || code === KeyCode.KEYCODE_NUM_LOCK;
  }

  private handlePhysicalKey(event: KeyEvent): boolean {
    const action = event.type === KeyType.Down ? 1 : 0;
    let mods = 0;
    if (event.getModifierKeyState !== undefined) {
      try {
        if (event.getModifierKeyState(['Shift'])) {
          mods |= 1;
        }
        if (event.getModifierKeyState(['Ctrl'])) {
          mods |= 2;
        }
        if (event.getModifierKeyState(['Alt'])) {
          mods |= 4;
        }
      } catch (err) {
        // Ignore modifier query error on unsupported input devices.
      }
    }
    if (this.ctrlActive) {
      mods |= 2;
    }
    if (this.altActive) {
      mods |= 4;
    }
    if (event.metaKey === 1) {
      mods |= 8;
    }
    if (event.isCapsLockOn) {
      mods |= 16;
    }
    if (event.isNumLockOn) {
      mods |= 32;
    }

    let utf8 = '';
    if (event.keyCode === KeyCode.KEYCODE_SPACE) {
      utf8 = ' ';
    } else if (event.unicode !== undefined && event.unicode >= 0x20) {
      utf8 = String.fromCodePoint(event.unicode);
    }

    if (action === 1 && !this.isModifierKeyCode(event.keyCode)) {
      if (this.ctrlActive) {
        this.ctrlActive = false;
      }
      if (this.altActive) {
        this.altActive = false;
      }
    }

    try {
      termBridge.handleKeyEvent(action, event.keyCode, mods, utf8);
      if (action === 1) {
        this.imeClient?.updateCursor();
      }
    } catch (err) {
      this.reportError('按键处理', err as BusinessError);
    }
    return true;
  }

  private onKeyTap(keyId: string): void {
    const mods = (this.ctrlActive ? 2 : 0) | (this.altActive ? 4 : 0);
    const dispatchKey = (code: number): void => {
      this.ctrlActive = false;
      this.altActive = false;
      try {
        termBridge.handleKeyEvent(1, code, mods, '');
        termBridge.handleKeyEvent(0, code, mods, '');
        this.imeClient?.updateCursor();
      } catch (err) {
        this.reportError('虚拟按键', err as BusinessError);
      }
    };
    switch (keyId) {
      case 'ctrl': this.ctrlActive = !this.ctrlActive; break;
      case 'alt': this.altActive = !this.altActive; break;
      case 'fn': this.fnActive = !this.fnActive; break;
      case 'esc': dispatchKey(KeyCode.KEYCODE_ESCAPE); break;
      case 'tab': dispatchKey(KeyCode.KEYCODE_TAB); break;
      case 'left': dispatchKey(KeyCode.KEYCODE_DPAD_LEFT); break;
      case 'up': dispatchKey(KeyCode.KEYCODE_DPAD_UP); break;
      case 'down': dispatchKey(KeyCode.KEYCODE_DPAD_DOWN); break;
      case 'right': dispatchKey(KeyCode.KEYCODE_DPAD_RIGHT); break;
      case 'slash': this.sendKey('/'); break;
      case 'dash': this.sendKey('-'); break;
      case 'pipe': this.sendKey('|'); break;
      case 'tilde': this.sendKey('~'); break;
      case 'home': dispatchKey(KeyCode.KEYCODE_MOVE_HOME); break;
      case 'end': dispatchKey(KeyCode.KEYCODE_MOVE_END); break;
      case 'pgup': dispatchKey(KeyCode.KEYCODE_PAGE_UP); break;
      case 'pgdn': dispatchKey(KeyCode.KEYCODE_PAGE_DOWN); break;
      case 'f1': dispatchKey(KeyCode.KEYCODE_F1); break;
      case 'f2': dispatchKey(KeyCode.KEYCODE_F2); break;
      case 'f3': dispatchKey(KeyCode.KEYCODE_F3); break;
      case 'f4': dispatchKey(KeyCode.KEYCODE_F4); break;
      case 'f5': dispatchKey(KeyCode.KEYCODE_F5); break;
      case 'f6': dispatchKey(KeyCode.KEYCODE_F6); break;
      case 'f7': dispatchKey(KeyCode.KEYCODE_F7); break;
      case 'f8': dispatchKey(KeyCode.KEYCODE_F8); break;
      case 'f9': dispatchKey(KeyCode.KEYCODE_F9); break;
      case 'f10': dispatchKey(KeyCode.KEYCODE_F10); break;
      case 'f11': dispatchKey(KeyCode.KEYCODE_F11); break;
      case 'f12': dispatchKey(KeyCode.KEYCODE_F12); break;
      case 'ins': dispatchKey(KeyCode.KEYCODE_INSERT); break;
      case 'del': dispatchKey(KeyCode.KEYCODE_FORWARD_DEL); break;
      case 'backspace': this.termWrite('\x7f'); break;
      case 'backslash': this.sendKey('\\'); break;
      case 'keyboard': this.toggleKeyboard(); break;
      case 'settings': this.showSettings = true; break;
      default: break;
    }
  }

  @Builder
  private SettingsSheetBuilder() {
    SettingsSheetContent(this.prefs, {
      onFontScaleChange: (scale: number) => this.applyFontScale(scale),
      onCursorStyleChange: (style: number) => this.setCursorStyle(style),
      onReset: () => this.resetTerminal(),
      onResetLinux: () => this.openResetConfirm()
    })
  }


  private openResetConfirm(): void {
    this.showSettings = false;
    this.imeClient?.hideKeyboard();
    this.resetPreserveRoot = true;
    this.showResetConfirm = true;
  }

  private async startLinuxReset(): Promise<void> {
    if (this.resetBusy) {
      return;
    }
    this.showResetConfirm = false;
    this.resetBusy = true;
    this.resetStatus = '正在准备…';
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    try {
      await resetLinuxEnvironment(context, runtimeAbi(), this.resetPreserveRoot, (status: string) => {
        this.resetStatus = status;
      });
      this.runtime.rootfsStaged = true;
      this.runtime.rootfsError = '';
      this.lastTabsSignature = '';
      this.refreshTabs();
      this.toast('Linux 环境已重置');
    } catch (err) {
      const error = err as Error;
      const message = error.message !== undefined && error.message.length > 0 ? error.message : '未知错误';
      this.toast('重置失败：' + message);
    } finally {
      this.resetBusy = false;
      this.resetStatus = '';
      this.refreshTabs();
      this.syncPersistedSettings();
      this.focusTerminalIme();
    }
  }

  @Builder
  private InitOverlay() {
    Column({ space: 16 }) {
      LoadingProgress()
        .width(48)
        .height(48)
        .color('#7DCFFF')
      Text('正在初始化 Linux 环境...')
        .fontSize(17)
        .fontColor('#E5E9F0')
      Text('首次启动需要解包 Ubuntu rootfs，约需数秒')
        .fontSize(12)
        .fontColor('#8A93A6')
        .textAlign(TextAlign.Center)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor('#000000E6')
    .padding(32)
  }

  @Builder
  private ResetConfirmOverlay() {
    Column() {
      Column({ space: 14 }) {
        Text('重置 Linux 环境？')
          .fontSize(18)
          .fontWeight(FontWeight.Bold)
          .fontColor('#E5E9F0')
          .width('100%')
        Text('将删除整套 Ubuntu rootfs 并用内置镜像重新解包，所有终端会话会先被关闭，随后自动打开新的 bash。')
          .fontSize(13)
          .fontColor('#A8B2C4')
          .width('100%')
        Row({ space: 10 }) {
          Checkbox({ name: 'preserve_root' })
            .select(this.resetPreserveRoot)
            .selectedColor('#7DCFFF')
            .onChange((checked: boolean) => {
              this.resetPreserveRoot = checked;
            })
          Column({ space: 2 }) {
            Text('保留 /root 个人目录').fontSize(14).fontColor('#D8DEE9')
            Text('.ssh / .pi / .dsh 与用户代码都会保留').fontSize(11).fontColor('#8A93A6')
          }
          .alignItems(HorizontalAlign.Start)
          .layoutWeight(1)
        }
        .width('100%')
        .alignItems(VerticalAlign.Center)
        Row({ space: 12 }) {
          Button('取消')
            .layoutWeight(1)
            .height(40)
            .fontSize(14)
            .fontColor('#D8DEE9')
            .backgroundColor('#1E2430')
            .onClick(() => {
              this.showResetConfirm = false;
            })
          Button('重置')
            .layoutWeight(1)
            .height(40)
            .fontSize(14)
            .fontColor('#FFFFFF')
            .backgroundColor('#C42B3A')
            .onClick(() => {
              this.startLinuxReset();
            })
        }
        .width('100%')
      }
      .width('86%')
      .padding(20)
      .borderRadius(16)
      .backgroundColor('#10131A')
      .alignItems(HorizontalAlign.Start)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor('#000000B8')
  }

  @Builder
  private ResetProgressOverlay() {
    Column({ space: 14 }) {
      LoadingProgress()
        .width(42)
        .height(42)
        .color('#7DCFFF')
      Text('正在重置 Linux 环境')
        .fontSize(16)
        .fontColor('#E5E9F0')
      Text(this.resetStatus)
        .fontSize(13)
        .fontColor('#A8B2C4')
        .textAlign(TextAlign.Center)
      Text('请保持应用在前台；完成后会自动打开新的 bash 会话')
        .fontSize(11)
        .fontColor('#8A93A6')
        .textAlign(TextAlign.Center)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
    .backgroundColor('#000000D8')
    .padding(32)
  }

  build() {
    Stack() {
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
          .focusable(true)
          .defaultFocus(true)
          .onKeyEvent((event: KeyEvent): boolean => this.handlePhysicalKey(event))
          .onAxisEvent((event: AxisEvent) => {
            if (event.action === AxisAction.UPDATE) {
              const vertical = event.getVerticalAxisValue();
              if (vertical !== 0) {
                this.scrollTerminal(vertical > 0 ? -3 : 3);
              }
            }
          })
          .gesture(
            GestureGroup(GestureMode.Exclusive,
              PinchGesture({ fingers: 2, distance: 1 })
                .onActionStart(() => {
                  this.pinchStartScale = this.prefs.fontScale;
                  this.lastPinchMs = 0;
                })
                .onActionUpdate((event: GestureEvent) => {
                  const now = Date.now();
                  if (now - this.lastPinchMs < 33) {
                    return;
                  }
                  this.lastPinchMs = now;
                  const damped = Math.pow(Math.max(0.2, event.scale), 0.85);
                  const target = this.pinchStartScale * damped;
                  if (Math.abs(target - this.prefs.fontScale) < 0.008) {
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
              PanGesture({ direction: PanDirection.All, distance: 4, fingers: 1 })
                .onActionStart(() => {
                  this.stopPanFling();
                  this.refreshGestureMetrics();
                  this.panAccumY = 0;
                })
                .onActionUpdate((event: GestureEvent) => {
                  if (this.selecting) {
                    this.extendSelection(event);
                    return;
                  }
                  const cellHeight = this.cachedCellHeight;
                  const offsetPx = event.offsetY * this.cachedDensity;
                  const delta = offsetPx - this.panAccumY;
                  const rows = Math.trunc(delta / cellHeight);
                  if (rows !== 0) {
                    this.panAccumY += rows * cellHeight;
                    this.scrollTerminal(-rows);
                  }
                })
                .onActionEnd((event: GestureEvent) => {
                  if (this.selecting) {
                    return;
                  }
                  let velocityPx = event.velocityY * this.cachedDensity;
                  if (Math.abs(velocityPx) < 180) {
                    return;
                  }
                  const cellHeight = this.cachedCellHeight;
                  let carryPx = 0;
                  this.stopPanFling();
                  this.panFlingTimer = setInterval(() => {
                    carryPx += velocityPx * 0.016;
                    velocityPx *= 0.88;
                    const rows = Math.trunc(carryPx / cellHeight);
                    if (rows !== 0) {
                      carryPx -= rows * cellHeight;
                      this.scrollTerminal(-rows);
                    }
                    if (Math.abs(velocityPx) < 40) {
                      this.stopPanFling();
                    }
                  }, 16);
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
          TextInput({ text: this.imeBuffer!! })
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
            .onSubmit((_enterKey: EnterKeyType, event: SubmitEvent) => {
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

      // The window keeps its size with the soft keyboard; the strip and key bar
      // ride above it while the grid insets by keyboardHeightPx.
      Column() {
        SessionStripBuilder(this.sessionState, {
          onSwitch: (tabId: number) => this.switchSession(tabId),
          onClose: (tabId: number) => this.closeSession(tabId),
          onCreate: () => this.createSession()
        })

        ExtraKeysBar({
          ctrlActive: this.ctrlActive,
          altActive: this.altActive,
          fnActive: this.fnActive,
          keyboardVisible: this.runtime.keyboardVisible,
          safeBottom: this.runtime.safeBottom,
          onKeyTap: (keyId: string) => this.onKeyTap(keyId),
          onPaste: () => this.pasteClipboard(),
          onPasteError: (msg: string, err?: BusinessError) => {
            if (err !== undefined) {
              this.reportError(msg, err);
            } else {
              this.toast(msg);
            }
          }
        })
      }
      .width('100%')
      .translate({ y: -Math.max(0, this.runtime.keyboardHeightVp - this.runtime.safeBottom - 6) })
    }
    .width('100%')
    .height('100%')
    .padding({ top: this.runtime.safeTop, left: this.runtime.safeLeft, right: this.runtime.safeRight })
    .backgroundColor('#000000')
      .bindSheet(this.showSettings!!, this.SettingsSheetBuilder(), {
        height: 360,
        backgroundColor: '#10131A',
        showClose: true
      })

      if (this.initOverlay) {
        this.InitOverlay()
      }
      if (this.showResetConfirm) {
        this.ResetConfirmOverlay()
      }
      if (this.resetBusy) {
        this.ResetProgressOverlay()
      }
    }
    .width('100%')
    .height('100%')
  }
}