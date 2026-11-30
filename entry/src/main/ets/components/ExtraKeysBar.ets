export interface KeyDef {
  id: string;
  label: string;
}

const KEY_HEIGHT: number = 28;
const KEY_GAP: number = 2;

const COLUMNS_TEMPLATE: string = '1fr 1fr 1fr 1fr 1fr 1fr 1fr 1fr 1fr';

// Grid layout: two aligned rows of nine cells each.  The arrow cluster keeps
// hardware positions (UP above DOWN, LEFT/RIGHT on the sides) because every
// cell in the grid has the same width.
const GRID_KEYS: KeyDef[] = [
  { id: 'esc', label: 'ESC' }, { id: 'alt', label: 'ALT' },
  { id: 'fn', label: 'FN' }, { id: 'dash', label: '-' },
  { id: 'tilde', label: '~' }, { id: 'pgup', label: 'PGUP' },
  { id: 'home', label: 'HOME' }, { id: 'up', label: '↑' },
  { id: 'end', label: 'END' },
  { id: 'tab', label: 'TAB' }, { id: 'ctrl', label: 'CTRL' },
  { id: 'slash', label: '/' }, { id: 'pipe', label: '|' },
  { id: 'backslash', label: '\\' }, { id: 'pgdn', label: 'PGDN' },
  { id: 'left', label: '←' }, { id: 'down', label: '↓' },
  { id: 'right', label: '→' }
];

const F_COLUMNS_TEMPLATE: string = '1fr 1fr 1fr 1fr 1fr 1fr';
const FN_KEYS: KeyDef[] = [
  { id: 'f1', label: 'F1' }, { id: 'f2', label: 'F2' },
  { id: 'f3', label: 'F3' }, { id: 'f4', label: 'F4' },
  { id: 'f5', label: 'F5' }, { id: 'f6', label: 'F6' },
  { id: 'f7', label: 'F7' }, { id: 'f8', label: 'F8' },
  { id: 'f9', label: 'F9' }, { id: 'f10', label: 'F10' },
  { id: 'f11', label: 'F11' }, { id: 'f12', label: 'F12' }
];

@ComponentV2
export struct ExtraKeysBar {
  @Param ctrlActive: boolean = false;
  @Param altActive: boolean = false;
  @Param fnActive: boolean = false;
  @Param keyboardVisible: boolean = false;
  @Param safeBottom: number = 0;
  @Event onKeyTap: (keyId: string) => void = () => {};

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

  @Builder
  private cell(item: KeyDef) {
    Text(item.label)
        .width('100%')
        .height(KEY_HEIGHT)
        .fontSize(11)
        .fontWeight(this.isKeyActive(item.id) ? FontWeight.Bold : FontWeight.Medium)
        .fontColor(this.isKeyActive(item.id) ? '#7DCFFF' : '#D8DEE9')
        .textAlign(TextAlign.Center)
        .backgroundColor(this.isKeyActive(item.id) ? '#16202C' : '#000000')
        .borderRadius(5)
        .focusable(false)
        .stateStyles({ pressed: { backgroundColor: '#2B3648' } })
        .onClick(() => {
          this.onKeyTap(item.id);
        })
  }

  build() {
    Column({ space: 2 }) {
      if (this.fnActive) {
        Grid() {
          ForEach(FN_KEYS, (item: KeyDef) => {
            GridItem() {
              Text(item.label)
                .width('100%')
                .height(KEY_HEIGHT)
                .fontSize(11)
                .fontColor('#D8DEE9')
                .textAlign(TextAlign.Center)
                .borderRadius(5)
                .focusable(false)
                .stateStyles({ pressed: { backgroundColor: '#2B3648' } })
                .onClick(() => {
                  this.onKeyTap(item.id);
                })
            }
            .height(KEY_HEIGHT)
          }, (item: KeyDef) => item.id)
        }
        .columnsTemplate(F_COLUMNS_TEMPLATE)
        .columnsGap(KEY_GAP)
        .rowsGap(KEY_GAP)
        .width('100%')
        .height(KEY_HEIGHT * 2 + KEY_GAP)
      }

      Grid() {
        ForEach(GRID_KEYS, (item: KeyDef) => {
          GridItem() {
            this.cell(item)
          }
          .height(KEY_HEIGHT)
        }, (item: KeyDef) => item.id)
      }
      .columnsTemplate(COLUMNS_TEMPLATE)
      .columnsGap(KEY_GAP)
      .rowsGap(KEY_GAP)
      .width('100%')
      .height(KEY_HEIGHT * 2 + KEY_GAP)
    }
    .width('100%')
    .padding({
      left: 6,
      right: 6,
      top: 2,
      // Native KeyboardAvoidMode.RESIZE puts the bar directly above the
      // keyboard, so the safe-area inset only matters while it is hidden.
      bottom: this.keyboardVisible ? 2 : 6 + this.safeBottom
    })
    .backgroundColor('#000000')
  }
}