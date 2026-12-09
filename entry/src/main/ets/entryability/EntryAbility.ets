import { AbilityConstant, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { fileIo } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { AppStorageV2, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { initRuntimeAsync, runtimeAbi } from '../platform/RootfsManager';
import { RuntimeShellState } from '../state/AppShellState';
import { BackgroundKeepAlive } from '../platform/BackgroundKeepAlive';
import * as termBridge from 'libterm_bridge.so';

const DOMAIN = 0x0000;

export default class EntryAbility extends UIAbility {
  private mainWin: window.Window | undefined = undefined;
  private avoidAreaCallback: (() => void) | undefined = undefined;
  private keyboardHeightCallback: ((height: number) => void) | undefined = undefined;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    try {
      this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    } catch (err) {
      hilog.error(DOMAIN, 'StarShell', 'Failed to set colorMode. Cause: %{public}s', JSON.stringify(err));
    }
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onCreate');
    BackgroundKeepAlive.init(this.context);
    const abi = runtimeAbi();
    hilog.info(DOMAIN, 'StarShell', 'runtime ABI: %{public}s', abi);
    const selftestMode = want?.parameters?.['selftest'] as string | undefined;
    initRuntimeAsync(this.context, abi).then(() => {
      try {
        if (selftestMode === 'qemu' || selftestMode === 'jit' ||
            fileIo.accessSync(`${this.context.filesDir}/.run-selftest`)) {
          if (selftestMode === 'qemu') {
            const f = fileIo.openSync(`${this.context.filesDir}/.selftest-qemu`,
              fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
            fileIo.closeSync(f);
          } else {
            try {
              fileIo.unlinkSync(`${this.context.filesDir}/.selftest-qemu`);
            } catch (_) {
            }
          }
          termBridge.runStaticSelftest(this.context.filesDir, `${this.context.filesDir}/sysroot`);
        }
      } catch (e) {
        hilog.warn(DOMAIN, 'StarShell', 'runStaticSelftest failed: %{public}s', JSON.stringify(e));
      }
    }).catch((err: Error) => {
      hilog.error(DOMAIN, 'StarShell', 'init runtime failed: %{public}s', JSON.stringify(err));
    });
  }

  private runtimeState(): RuntimeShellState {
    return AppStorageV2.connect(RuntimeShellState, 'starshell_runtime', () => new RuntimeShellState())!;
  }

  /** Full-screen window: hand status/navigation bar insets to the page so the terminal grid
   *  and key bar never render underneath the system bars. */
  private applySafeArea(win: window.Window): void {
    try {
      const uiContext = win.getUIContext();
      const system = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navigation = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const cutout = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_CUTOUT);
      const top = Math.ceil(uiContext.px2vp(Math.max(system.topRect.height, cutout.topRect.height)));
      const bottom = Math.ceil(uiContext.px2vp(
        Math.max(navigation.bottomRect.height, system.bottomRect.height, cutout.bottomRect.height)));
      const left = Math.ceil(uiContext.px2vp(Math.max(system.leftRect.width, cutout.leftRect.width)));
      const right = Math.ceil(uiContext.px2vp(Math.max(system.rightRect.width, cutout.rightRect.width)));
      const rt = this.runtimeState();
      rt.safeTop = top;
      rt.safeBottom = bottom;
      rt.safeLeft = left;
      rt.safeRight = right;
      hilog.info(DOMAIN, 'StarShell', 'safe area top=%{public}d bottom=%{public}d left=%{public}d right=%{public}d',
        top, bottom, left, right);
    } catch (err) {
      hilog.warn(DOMAIN, 'StarShell', 'applySafeArea failed: %{public}s', JSON.stringify(err));
    }
  }

  onDestroy(): void {
    BackgroundKeepAlive.release();
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onDestroy');
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onWindowStageCreate');

    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, 'StarShell', 'Failed to load the content. Cause: %{public}s', JSON.stringify(err));
        return;
      }
      windowStage.getMainWindow().then((win) => {
        this.mainWin = win;
        // Single source of truth: the window and XComponent resize with the
        // keyboard, so the grid always matches the visible terminal size.
        win.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
        win.setWindowLayoutFullScreen(true);
        win.setWindowSystemBarProperties({
          statusBarColor: '#000000',
          statusBarContentColor: '#E5E9F0',
          navigationBarColor: '#000000',
          navigationBarContentColor: '#E5E9F0'
        });
        this.applySafeArea(win);
        this.avoidAreaCallback = () => {
          this.applySafeArea(win);
        };
        this.keyboardHeightCallback = (height: number) => {
          const rt = this.runtimeState();
          rt.keyboardVisible = height > 0;
        };
        win.on('avoidAreaChange', this.avoidAreaCallback);
        win.on('keyboardHeightChange', this.keyboardHeightCallback);
      }).catch((err: Error) => {
        hilog.warn(DOMAIN, 'StarShell', 'getMainWindow failed: %{public}s', JSON.stringify(err));
      });
      hilog.info(DOMAIN, 'StarShell', 'Succeeded in loading the content.');
    });
  }

  onWindowStageDestroy(): void {
    if (this.mainWin !== undefined) {
      try {
        if (this.avoidAreaCallback !== undefined) {
          this.mainWin.off('avoidAreaChange', this.avoidAreaCallback);
        }
        if (this.keyboardHeightCallback !== undefined) {
          this.mainWin.off('keyboardHeightChange', this.keyboardHeightCallback);
        }
      } catch (_e) {
        // Window may already be destroyed.
      }
      this.mainWin = undefined;
      this.avoidAreaCallback = undefined;
      this.keyboardHeightCallback = undefined;
    }
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onWindowStageDestroy');
  }

  onForeground(): void {
    BackgroundKeepAlive.setBackground(false);
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onForeground');
  }

  onBackground(): void {
    BackgroundKeepAlive.setBackground(true);
    hilog.info(DOMAIN, 'StarShell', '%{public}s', 'Ability onBackground');
  }
}