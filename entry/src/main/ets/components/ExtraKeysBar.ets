import { BusinessError } from '@kit.BasicServicesKit';

export interface KeyDef {
  id: string;
  label: string;
}

const KEY_HEIGHT: number = 32;
const KEY_GAP: number = 1;
const KEY_BAR_COLUMNS: number = 12;

// Termux-style common layout with the arrows where a real keyboard has them:
// row 1 puts HOME / UP / END in a line, row 2 puts LEFT / DOWN / RIGHT so the
// DOWN key sits directly under UP. Both rows have a fixed width (no horizontal
// scrolling), so the arrow cluster never shifts out of alignment.
const MAIN_KEYS: KeyDef[] = [
  { id: 'esc', label: 'ESC' }, { id: 'slash', label: '/' },
  { id: 'dash', label: '-' }, { id: 'home', label: 'HOME' },
  { id: 'up', label: '↑' }, { id: 'end', label: 'END' },
  { id: 'pgup', label: 'PGUP' }, { id: 'pipe', label: '|' },
  { id: 'tilde', label: '~' }, { id: 'backslash', label: '\\' },
  { id: 'backspace', label: '⌫' }
];

const FN_KEYS: KeyDef[] = [
  { id: 'tab', label: 'TAB' }, { id: 'ctrl', label: 'CTRL' },
  { id: 'alt', label: 'ALT' }, { id: 'left', label: '←' },
  { id: 'down', label: '↓' }, { id: 'right', label: '→' },
  { id: 'pgdn', label: 'PGDN' }, { id: 'ins', label: 'INS' },
  { id: 'del', label: 'DEL' }, { id: 'keyboard', label: '⌨' },
  { id: 'paste', label: '' }, { id: 'settings', label: '⚙' }
];

@ComponentV2
export struct ExtraKeysBar {
  @Param ctrlActive: boolean = false;
  @Param altActive: boolean = false;
  @Param keyboardVisible: boolean = false;
  @Param safeBottom: number = 0;
  @Local private unitWidth: number = 40;
  @Event onKeyTap: (keyId: string) => void = () => {};
  @Event onPaste: () => Promise<void> = async () => {};
  @Event onPasteError: (message: string, err?: BusinessError) => void = () => {};

  private isKeyActive(keyId: string): boolean {
    if (keyId === 'ctrl') {
      return this.ctrlActive;
    }
    if (keyId === 'alt') {
      return this.altActive;
    }
    return false;
  }

  private cellWidth(): number {
    return Math.max(24, this.unitWidth - KEY_GAP * 2);
  }

  @Builder
  private PasteKey() {
    Column() {
      PasteButton({ icon: PasteIconStyle.LINES, buttonType: ButtonType.Normal })
        .width(this.cellWidth())
        .height(KEY_HEIGHT - 4)
        .iconSize(14)
        .iconColor('#D8DEE9')
        .backgroundColor('#05070A')
        .borderRadius(4)
        .onClick((_event: ClickEvent, result: PasteButtonOnClickResult, error?: BusinessError<void>) => {
          if (result === PasteButtonOnClickResult.SUCCESS) {
            this.onPaste().catch((err: BusinessError) => {
              this.onPasteError('粘贴', err);
            });
          } else {
            const code = error !== undefined ? String(error.code) : 'unknown';
            this.onPasteError('粘贴授权失败：' + code);
          }
        })
    }
    .width(this.unitWidth)
    .height(KEY_HEIGHT)
    .justifyContent(FlexAlign.Center)
  }

  build() {
    Column({ space: 2 }) {
      Row({ space: 2 }) {
        Repeat<KeyDef>(MAIN_KEYS)
          .each((obj: RepeatItem<KeyDef>) => {
        Text(obj.item.label)
        .width(this.cellWidth())
        .height(KEY_HEIGHT)
        .fontSize(12)
        .fontWeight(this.isKeyActive(obj.item.id) ? FontWeight.Bold : FontWeight.Medium)
        .fontColor(this.isKeyActive(obj.item.id) ? '#7DCFFF' : '#D8DEE9')
        .textAlign(TextAlign.Center)
        .backgroundColor(this.isKeyActive(obj.item.id) ? '#16202C' : '#000000')
        .borderRadius(4)
        .focusable(false)
        .stateStyles({ pressed: { .backgroundColor('#2B3648') } })
        .onClick(() => {
        this.onKeyTap(obj.item.id);
        })

          })
          .key((key: KeyDef) => key.id)
      }
      .width('100%')

      Row({ space: 2 }) {
        Repeat<KeyDef>(FN_KEYS)
          .each((obj: RepeatItem<KeyDef>) => {
          if (obj.item.id === 'paste') {
          this.PasteKey()
          } else {
          Text(obj.item.label)
          .width(this.cellWidth())
          .height(KEY_HEIGHT)
          .fontSize(12)
          .fontWeight(this.isKeyActive(obj.item.id) ? FontWeight.Bold : FontWeight.Medium)
          .fontColor(this.isKeyActive(obj.item.id) ? '#7DCFFF' : '#D8DEE9')
          .textAlign(TextAlign.Center)
          .backgroundColor(this.isKeyActive(obj.item.id) ? '#16202C' : '#000000')
          .borderRadius(4)
          .focusable(false)
          .stateStyles({ pressed: { .backgroundColor('#2B3648') } })
          .onClick(() => {
          this.onKeyTap(obj.item.id);
          })
          }

          })
          .key((key: KeyDef) => key.id)
      }
      .width('100%')
    }
    .width('100%')
    .padding({
      left: 6,
      right: 6,
      top: 2,
      // Constant bottom padding: the window keeps its size while the keyboard
      // is up, so the bar's reserved height must not depend on visibility.
      bottom: 6 + this.safeBottom
    })
    .backgroundColor('#000000')
    .onAreaChange((_oldValue: Area, newValue: Area) => {
      const width = newValue.width as number;
      const unit = (width - 12) / KEY_BAR_COLUMNS;
      if (unit > 0 && Math.abs(unit - this.unitWidth) > 0.5) {
        this.unitWidth = unit;
      }
    })
  }
}