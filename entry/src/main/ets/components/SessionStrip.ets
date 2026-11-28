import { SessionListState, TabInfo } from '../state/AppShellState';

export interface SessionStripCallbacks {
  onSwitch: (tabId: number) => void;
  onClose: (tabId: number) => void;
  onCreate: () => void;
}

@Builder
export function SessionStripBuilder(state: SessionListState, cb: SessionStripCallbacks) {
  Row() {
    Scroll() {
      Row({ space: 4 }) {
        Repeat<TabInfo>(state.tabs)
          .each((obj: RepeatItem<TabInfo>) => {
            Row() {
              Row() {
                Text('#' + obj.item.id.toString())
                  .fontSize(12)
                  .fontColor(obj.item.active ? '#7DCFFF' : (obj.item.alive ? '#8B949E' : '#F7768E'))
                  .fontWeight(obj.item.active ? FontWeight.Bold : FontWeight.Normal)
              }
              .padding({ left: 8, right: 6, top: 3, bottom: 3 })
              .onClick(() => {
                cb.onSwitch(obj.item.id);
              })

              Text(obj.item.alive ? '×' : '!')
                .fontSize(13)
                .fontColor(obj.item.alive ? '#8B949E' : '#F7768E')
                .padding({ left: 6, right: 8, top: 3, bottom: 3 })
                .onClick(() => {
                  cb.onClose(obj.item.id);
                })
            }
            .borderRadius(6)
            .backgroundColor(obj.item.active ? '#16202C' : '#0D1017')
          })
          .key((tab: TabInfo) => tab.id.toString())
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
        cb.onCreate();
      })
  }
  .width('100%')
  .height(30)
  .padding({ left: 8, right: 8 })
  .backgroundColor('#05070A')
}
