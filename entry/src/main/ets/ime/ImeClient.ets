import { BusinessError, deviceInfo } from '@kit.BasicServicesKit';
import { UIContext } from '@kit.ArkUI';
import { inputMethod } from '@kit.IMEKit';
import termBridge from 'libterm_bridge.so';

export interface PreviewGeometry {
  text: string;
  left: number;
  top: number;
  fontSize: number;
  height: number;
}

export interface ImeClientCallbacks {
  getUIContext: () => UIContext;
  getSafeTop: () => number;
  onInsertText: (text: string) => void;
  onWrite: (data: string) => void;
  onFallbackToSentinel: () => void;
  isKeyboardVisible: () => boolean;
  onPreviewChange: (preview: PreviewGeometry) => void;
  onError: (action: string, error: BusinessError) => void;
}

const USE_IME_ATTACH: boolean = true;

export class ImeClient {
  private controller: inputMethod.InputMethodController = inputMethod.getController();
  private attached: boolean = false;
  private eventsBound: boolean = false;
  // OHOS rejects overlapping attach/detach calls on the shared controller;
  // serializing them keeps rapid keyboard toggles race-free.
  private queue: Promise<void> = Promise.resolve();
  private previewBound: boolean = false;
  private previewText: string = '';
  private callbacks: ImeClientCallbacks;
  readonly attachSupported: boolean;

  constructor(callbacks: ImeClientCallbacks) {
    this.callbacks = callbacks;
    this.attachSupported = this.detectAttachSupport();
  }

  private detectAttachSupport(): boolean {
    if (!USE_IME_ATTACH) {
      return false;
    }
    try {
      return !deviceInfo.abiList.includes('x86_64');
    } catch (err) {
      return true;
    }
  }

  cursorKeySeq(letter: string): string {
    let application = false;
    try {
      application = termBridge.getCursorKeysMode();
    } catch (err) {
      application = false;
    }
    return application ? ('\x1bO' + letter) : ('\x1b[' + letter);
  }

  private enqueue(task: () => Promise<void>): Promise<void> {
    const run = this.queue.then(task, task);
    this.queue = run.catch(() => {});
    return run;
  }

  show(showKeyboard: boolean): Promise<void> {
    return this.enqueue(() => this.attachAndShow(showKeyboard));
  }

  private async attachAndShow(showKeyboard: boolean): Promise<void> {
    let failure: BusinessError | undefined = undefined;
    for (let attempt = 0; attempt < 2; attempt++) {
      try {
        if (!this.previewBound) {
          this.bindPreviewEvents();
        }
        if (!this.attached) {
          const config: inputMethod.TextConfig = {
            inputAttribute: {
              textInputType: inputMethod.TextInputType.NONE,
              enterKeyType: inputMethod.EnterKeyType.NONE
            },
            cursorInfo: this.cursorInfo()
          };
          const options: inputMethod.AttachOptions = { showKeyboard: showKeyboard };
          await this.controller.attachWithUIContext(this.callbacks.getUIContext(), config, options);
          this.attached = true;
          this.bindImeEvents();
        } else if (showKeyboard && !this.callbacks.isKeyboardVisible()) {
          await this.controller.showTextInput();
        }
        this.updateCursor();
        return;
      } catch (err) {
        failure = err as BusinessError;
        this.attached = false;
        this.eventsBound = false;
        await this.detachInternal();
      }
    }
    this.callbacks.onFallbackToSentinel();
    if (failure !== undefined) {
      this.callbacks.onError('绑定输入法', failure);
    }
  }

  detach(): Promise<void> {
    return this.enqueue(() => this.detachInternal());
  }

  private async detachInternal(): Promise<void> {
    try {
      await this.controller.hideTextInput();
    } catch (err) {
      // Keyboard may already be hidden.
    }
    try {
      await this.controller.detach();
    } catch (err) {
      // Already detached or no client.
    }
    this.attached = false;
    this.eventsBound = false;
    this.previewBound = false;
  }

  hideKeyboard(): Promise<void> {
    return this.enqueue(() => this.hideKeyboardInternal());
  }

  private async hideKeyboardInternal(): Promise<void> {
    if (!this.attached) {
      return;
    }
    try {
      await this.controller.hideTextInput();
    } catch (err) {
      // Keyboard may already be hidden.
    }
  }

  updateCursor(): void {
    if (!this.attached) {
      return;
    }
    try {
      this.controller.updateCursor(this.cursorInfo());
    } catch (err) {
      // Cursor updates are best effort.
    }
  }

  private cursorInfo(): inputMethod.CursorInfo {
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
    if (this.previewText.length > 0) {
      left += this.previewText.length * width;
    }
    let offsetY = 0;
    try {
      offsetY = this.callbacks.getUIContext().vp2px(this.callbacks.getSafeTop());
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

  private emitPreview(text: string): void {
    this.previewText = text;
    let left = 0;
    let top = 0;
    let height = 16;
    let fontSize = 14;
    try {
      const rect = termBridge.getCursorRect();
      const scale = Math.max(1, this.callbacks.getUIContext().vp2px(1));
      left = rect.left / scale;
      top = rect.top / scale;
      height = Math.max(8, rect.height / scale);
      fontSize = Math.max(10, height * 0.82);
    } catch (err) {
      // Keep fallback geometry.
    }
    this.callbacks.onPreviewChange({ text, left, top, fontSize, height });
  }

  private bindPreviewEvents(): void {
    if (this.previewBound) {
      return;
    }
    this.previewBound = true;
    try {
      this.controller.off('setPreviewText');
      this.controller.off('finishTextPreview');
      this.controller.on('setPreviewText', (text: string, _range: inputMethod.Range) => {
        this.emitPreview(text);
        this.updateCursor();
      });
      this.controller.on('finishTextPreview', () => {
        this.emitPreview('');
        this.updateCursor();
      });
    } catch (err) {
      this.previewBound = false;
    }
  }

  private bindImeEvents(): void {
    if (this.eventsBound) {
      return;
    }
    this.eventsBound = true;
    try {
      const c = this.controller;
      c.off('insertText');
      c.off('deleteLeft');
      c.off('deleteRight');
      c.off('moveCursor');
      c.off('sendFunctionKey');
      c.off('selectByRange');
      c.off('selectByMovement');
      c.off('handleExtendAction');
      c.on('insertText', (text: string) => {
        this.callbacks.onInsertText(text);
      });
      c.on('deleteLeft', (length: number) => {
        if (length > 0) {
          this.callbacks.onWrite('\x7f'.repeat(length));
        }
      });
      c.on('deleteRight', (length: number) => {
        if (length > 0) {
          this.callbacks.onWrite('\x1b[3~'.repeat(length));
        }
      });
      c.on('moveCursor', (direction: inputMethod.Direction) => {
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
          this.callbacks.onWrite(seq);
        }
      });
      c.on('sendFunctionKey', (_functionKey: inputMethod.FunctionKey) => {
        this.callbacks.onWrite('\r');
      });
      c.on('selectByRange', (_range: inputMethod.Range) => {});
      c.on('selectByMovement', (_movement: inputMethod.Movement) => {});
      c.on('handleExtendAction', (_action: inputMethod.ExtendAction) => {});
    } catch (err) {
      this.eventsBound = false;
    }
  }
}