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
import { fileIo } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { KeyboardAvoidMode, window } from '@kit.ArkUI';

const DOMAIN = 0x0000;

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    try {
      this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to set colorMode. Cause: %{public}s', JSON.stringify(err));
    }
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onCreate');
    this.stagePatchedGlibc();
  }

  private stagePatchedGlibc(): void {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const libDir = `${sysroot}/lib`;
      const gnuDir = `${libDir}/aarch64-linux-gnu`;
      const localeDir = `${sysroot}/usr/lib/locale/C.utf8`;
      for (const dir of [`${filesDir}/home`, `${filesDir}/tmp`, sysroot, `${sysroot}/bin`, libDir, gnuDir, `${sysroot}/usr`, `${sysroot}/usr/lib`, `${sysroot}/usr/lib/locale`, localeDir, `${sysroot}/tmp`, `${sysroot}/etc`, `${sysroot}/etc/ssl`, `${sysroot}/etc/ssl/certs`]) {
        if (!fileIo.accessSync(dir)) {
          fileIo.mkdirSync(dir, true);
        }
      }
      const rm = this.context.resourceManager;
      const installRaw = (rawPath: string, dest: string, force: boolean = false) => {
        if (!force && fileIo.accessSync(dest)) {
          return;
        }
        const data = rm.getRawFileContentSync(rawPath);
        const fd = fileIo.openSync(dest, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        fileIo.writeSync(fd.fd, data.buffer);
        fileIo.closeSync(fd);
      };
      installRaw('ssl/cacert.pem', `${sysroot}/etc/ssl/certs/ca-certificates.crt`, true);
      installRaw('glibc/ld-linux-aarch64.so.1', `${libDir}/ld-linux-aarch64.so.1`, true);
      installRaw('glibc/libfs_shim_glibc.so', `${libDir}/libfs_shim_glibc.so`, true);
      installRaw('glibc/sh', `${sysroot}/bin/sh`, true);
      for (const lib of ['libc.so.6', 'libm.so.6', 'libresolv.so.2', 'libpthread.so.0', 'libdl.so.2', 'librt.so.1', 'libnss_dns.so.2', 'libnss_files.so.2']) {
        installRaw(`glibc/${lib}`, `${gnuDir}/${lib}`, lib === 'libc.so.6');
      }
      for (const lc of ['LC_ADDRESS', 'LC_COLLATE', 'LC_CTYPE', 'LC_IDENTIFICATION', 'LC_MEASUREMENT', 'LC_MONETARY', 'LC_NAME', 'LC_NUMERIC', 'LC_PAPER', 'LC_TELEPHONE', 'LC_TIME']) {
        installRaw(`locale/C.utf8/${lc}`, `${localeDir}/${lc}`);
      }
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to stage glibc: %{public}s', JSON.stringify(err));
    }
  }

  onDestroy(): void {
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onDestroy');
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    // Main window is created, set main page for this ability
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onWindowStageCreate');

    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, 'testTag', 'Failed to load the content. Cause: %{public}s', JSON.stringify(err));
        return;
      }
      windowStage.getMainWindow().then((win) => {
        win.getUIContext().setKeyboardAvoidMode(KeyboardAvoidMode.RESIZE);
        win.setWindowLayoutFullScreen(true);
        win.setWindowSystemBarProperties({
          statusBarColor: '#000000',
          statusBarContentColor: '#E5E9F0',
          navigationBarColor: '#000000',
          navigationBarContentColor: '#E5E9F0'
        });
      });
      hilog.info(DOMAIN, 'testTag', 'Succeeded in loading the content.');
    });
  }

  onWindowStageDestroy(): void {
    // Main window is destroyed, release UI related resources
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onWindowStageDestroy');
  }

  onForeground(): void {
    // Ability has brought to foreground
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onForeground');
  }

  onBackground(): void {
    // Ability has back to background
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onBackground');
  }
}