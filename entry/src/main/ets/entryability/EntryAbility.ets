/*
 * Copyright (c) 2026 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import { AbilityConstant, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { AppStorageV2, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { initRuntimeAsync, runtimeAbi } from '../platform/RootfsManager';
import { RuntimeShellState } from '../state/AppShellState';
import { BackgroundKeepAlive } from '../platform/BackgroundKeepAlive';

const DOMAIN = 0x0000;

export default class EntryAbility extends UIAbility {
  private mainWin: window.Window | undefined = undefined;
  private avoidAreaCallback: (() => void) | undefined = undefined;
  private keyboardHeightCallback: ((height: number) => void) | undefined = undefined;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    try {
      this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to set colorMode. Cause: %{public}s', JSON.stringify(err));
    }
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onCreate');
    BackgroundKeepAlive.init(this.context);
    const abi = runtimeAbi();
    hilog.info(DOMAIN, 'testTag', 'runtime ABI: %{public}s', abi);
    initRuntimeAsync(this.context, abi).catch((err: Error) => {
      hilog.error(DOMAIN, 'testTag', 'init runtime failed: %{public}s', JSON.stringify(err));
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
      // While the soft keyboard animates, the system hides the navigation bar
      // and briefly reports a zero bottom inset. The key-bar height must stay
      // constant or the XComponent surface (and its swapchain) resizes on every
      // toggle, so the inset only ever grows.
      rt.safeBottom = Math.max(rt.safeBottom, bottom);
      rt.safeLeft = left;
      rt.safeRight = right;
      hilog.info(DOMAIN, 'testTag', 'safe area top=%{public}d bottom=%{public}d left=%{public}d right=%{public}d',
        top, bottom, left, right);
    } catch (err) {
      hilog.warn(DOMAIN, 'testTag', 'applySafeArea failed: %{public}s', JSON.stringify(err));
    }
  }

  onDestroy(): void {
    BackgroundKeepAlive.release();
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onDestroy');
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onWindowStageCreate');

    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, 'testTag', 'Failed to load the content. Cause: %{public}s', JSON.stringify(err));
        return;
      }
      windowStage.getMainWindow().then((win) => {
        this.mainWin = win;
        // Keep the XComponent surface at a fixed size: the page insets the
        // terminal grid and lifts the key bar by the reported keyboard height,
        // so keyboard animations never recreate the swapchain.
        win.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.NONE);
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
          const visible = height > 0;
          const rt = this.runtimeState();
          if (rt.keyboardVisible !== visible) {
            rt.keyboardVisible = visible;
          }
          rt.keyboardHeightPx = height;
          try {
            rt.keyboardHeightVp = Math.ceil(win.getUIContext().px2vp(height));
          } catch (_err) {
            rt.keyboardHeightVp = 0;
          }
        };
        win.on('avoidAreaChange', this.avoidAreaCallback);
        win.on('keyboardHeightChange', this.keyboardHeightCallback);
      }).catch((err: Error) => {
        hilog.warn(DOMAIN, 'testTag', 'getMainWindow failed: %{public}s', JSON.stringify(err));
      });
      hilog.info(DOMAIN, 'testTag', 'Succeeded in loading the content.');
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
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onWindowStageDestroy');
  }

  onForeground(): void {
    BackgroundKeepAlive.setBackground(false);
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onForeground');
  }

  onBackground(): void {
    BackgroundKeepAlive.setBackground(true);
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onBackground');
  }
}