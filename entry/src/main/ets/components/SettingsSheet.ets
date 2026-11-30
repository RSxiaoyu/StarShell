import { AppPreferences } from '../state/AppShellState';

export interface SettingsSheetCallbacks {
  onFontScaleChange: (scale: number) => void;
  onCursorStyleChange: (style: number) => void;
  onReset: () => void;
  onResetLinux: () => void;
}

@Builder
export function SettingsSheetContent(
  prefs: AppPreferences,
  cb: SettingsSheetCallbacks
) {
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
          Text(Math.round(prefs.fontScale * 100).toString() + '%').fontSize(14).fontColor('#7DCFFF')
        }
        .width('100%')

        Slider({ value: prefs.fontScale * 100, min: 60, max: 200, step: 5 })
          .selectedColor('#7DCFFF')
          .onChange((value: number) => {
            cb.onFontScaleChange(value / 100);
          })
      }

      Column({ space: 8 }) {
        Text('光标样式').fontSize(14).fontColor('#D8DEE9').width('100%')
        Row({ space: 8 }) {
          Repeat<string>(['块状', '竖线', '下划线'])
            .each((obj: RepeatItem<string>) => {
              Button(obj.item)
                .layoutWeight(1)
                .height(36)
                .fontSize(12)
                .fontColor(prefs.cursorStyle === obj.index ? '#000000' : '#D8DEE9')
                .backgroundColor(prefs.cursorStyle === obj.index ? '#7DCFFF' : '#1E2430')
                .onClick(() => {
                  cb.onCursorStyleChange(obj.index);
                })
            })
            .key((name: string) => name)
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
          cb.onReset();
        })

      Column({ space: 8 }) {
        Text('Linux 环境').fontSize(14).fontColor('#D8DEE9').width('100%')
        Text('删除整套 Ubuntu rootfs 并用内置镜像重新解包；正在运行的会话会先关闭。')
          .fontSize(12)
          .fontColor('#8A93A6')
          .width('100%')
        Button('重置 Linux 环境')
          .width('100%')
          .height(40)
          .fontSize(13)
          .fontColor('#F7768E')
          .backgroundColor('#2B1A22')
          .onClick(() => {
            cb.onResetLinux();
          })
      }
    }
    .padding(20)
    .width('100%')
  }
  .width('100%')
  .height(300)
  .scrollBar(BarState.Off)
}