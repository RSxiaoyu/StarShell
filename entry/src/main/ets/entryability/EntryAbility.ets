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
import { deviceInfo } from '@kit.BasicServicesKit';
import { fileIo } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import termBridge from 'libterm_bridge.so';

const DOMAIN = 0x0000;
const GLIBC_BUILD_TAG = 'ohos-2.39-r5';
const ABI_ARM64 = 'arm64-v8a';
const ABI_X86_64 = 'x86_64';

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    try {
      this.context.getApplicationContext().setColorMode(ConfigurationConstant.ColorMode.COLOR_MODE_NOT_SET);
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to set colorMode. Cause: %{public}s', JSON.stringify(err));
    }
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onCreate');
    const abi = this.runtimeAbi();
    hilog.info(DOMAIN, 'testTag', 'runtime ABI: %{public}s', abi);
    try {
      if (!termBridge.prepareRuntimeAbi(`${this.context.filesDir}/sysroot`, abi)) {
        hilog.error(DOMAIN, 'testTag', 'prepareRuntimeAbi failed for %{public}s', abi);
      }
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'prepareRuntimeAbi threw: %{public}s', JSON.stringify(err));
    }
    this.stageRuntime(abi);
    this.ensureRootfsAsync(abi);
  }

  /** The staging area is shared by the arm64 device and the x86_64 emulator. */
  private runtimeAbi(): string {
    try {
      if (deviceInfo.abiList.includes('x86_64')) {
        return ABI_X86_64;
      }
    } catch (err) {
      // deviceInfo unavailable: assume the phone target.
    }
    return ABI_ARM64;
  }

  private isX86(abi: string): boolean {
    return abi === ABI_X86_64;
  }

  private stageRuntime(abi: string): void {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const libDir = `${sysroot}/lib`;
      const gnuDir = this.isX86(abi) ? `${libDir}/x86_64-linux-gnu` : `${libDir}/aarch64-linux-gnu`;
      const localeDir = `${sysroot}/usr/lib/locale/C.utf8`;
      for (const dir of [`${filesDir}/home`, `${filesDir}/tmp`, sysroot, `${sysroot}/bin`, libDir, gnuDir, `${sysroot}/usr`, `${sysroot}/usr/lib`, `${sysroot}/usr/lib/locale`, localeDir, `${sysroot}/tmp`, `${sysroot}/etc`, `${sysroot}/etc/ssl`, `${sysroot}/etc/ssl/certs`, `${sysroot}/etc/apt`, `${sysroot}/etc/apt/preferences.d`]) {
        if (!fileIo.accessSync(dir)) {
          fileIo.mkdirSync(dir, true);
        }
      }
      const rm = this.context.resourceManager;
      const buildTagPath = `${sysroot}/.glibc-build`;
      let refreshGlibc = true;
      try {
        refreshGlibc = !fileIo.accessSync(buildTagPath);
      } catch (err) {
        refreshGlibc = true;
      }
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
      if (this.isX86(abi)) {
        // The x86_64 rootfs ships its own glibc/ld.so; only the syscall/path shim
        // has to be injected into the staging area.
        installRaw('glibc-x86_64/libfs_shim_glibc.so', `${libDir}/libfs_shim_glibc.so`, true);
        hilog.info(DOMAIN, 'testTag', 'x86_64 runtime shim staged');
      } else {
        installRaw('glibc/ld-linux-aarch64.so.1', `${libDir}/ld-linux-aarch64.so.1`, true);
        installRaw('glibc/libfs_shim_glibc.so', `${libDir}/libfs_shim_glibc.so`, true);
        installRaw('glibc/sh', `${sysroot}/bin/sh`, true);
        for (const lib of ['libc.so.6', 'libm.so.6', 'libresolv.so.2', 'libpthread.so.0', 'libdl.so.2', 'librt.so.1', 'libnss_dns.so.2', 'libnss_files.so.2']) {
          installRaw(`glibc/${lib}`, `${gnuDir}/${lib}`, refreshGlibc || lib === 'libc.so.6');
        }
      }
      if (refreshGlibc) {
        const tagBytes = new util.TextEncoder().encodeInto(GLIBC_BUILD_TAG + ':' + abi);
        const tagFd = fileIo.openSync(buildTagPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        fileIo.writeSync(tagFd.fd, tagBytes.buffer);
        fileIo.closeSync(tagFd);
        hilog.info(DOMAIN, 'testTag', 'runtime build refreshed: %{public}s:%{public}s', GLIBC_BUILD_TAG, abi);
      }
      if (!this.isX86(abi)) {
        // Keep apt from replacing the rootfs libc: the runtime links against the
        // patched glibc staged above, and an apt libc6 upgrade would mix versions.
        const hold = 'Package: libc6 libc-bin libc6-dev libc-dev-bin\nPin: version *\nPin-Priority: -1\n';
        const holdBytes = new util.TextEncoder().encodeInto(hold);
        const holdFd = fileIo.openSync(`${sysroot}/etc/apt/preferences.d/99starshell-hold`, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        fileIo.writeSync(holdFd.fd, holdBytes.buffer);
        fileIo.closeSync(holdFd);
      }
      for (const lc of ['LC_ADDRESS', 'LC_COLLATE', 'LC_CTYPE', 'LC_IDENTIFICATION', 'LC_MEASUREMENT', 'LC_MONETARY', 'LC_NAME', 'LC_NUMERIC', 'LC_PAPER', 'LC_TELEPHONE', 'LC_TIME']) {
        installRaw(`locale/C.utf8/${lc}`, `${localeDir}/${lc}`);
      }
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to stage runtime: %{public}s', JSON.stringify(err));
    }
  }


  /** M1: copy the bundled Ubuntu base rootfs into filesDir and extract it over the sysroot in the
   *  background (sandbox cannot create symlinks, the extractor records them and materializes
   *  file targets so the dynamic loader works during the spike). */
  private ensureRootfsAsync(abi: string): void {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const marker = `${sysroot}/.starshell-rootfs`;
      if (fileIo.accessSync(marker)) {
        hilog.info(DOMAIN, 'testTag', 'rootfs already staged');
        return;
      }
      const archive = `${filesDir}/rootfs-${abi}.tar.gz`;
      let needsCopy = true;
      try {
        needsCopy = fileIo.statSync(archive).size < 28000000;
      } catch (err) {
        needsCopy = true;
      }
      if (needsCopy) {
        const rawPath = this.isX86(abi) ? 'rootfs-x86_64/ubuntu-base.tar.gz' : 'rootfs/ubuntu-base.tar.gz';
        // 28 MB copied asynchronously: a synchronous rawfile read + write stalled
        // the first frame on cold start.
        this.copyRootfsAsync(rawPath, archive)
          .then(() => {
            hilog.info(DOMAIN, 'testTag', 'rootfs archive copied');
            this.startRootfsStage(archive, sysroot);
          })
          .catch((err: Error) => {
            hilog.error(DOMAIN, 'testTag', 'rootfs copy failed: %{public}s', JSON.stringify(err));
          });
        return;
      }
      this.startRootfsStage(archive, sysroot);
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'ensureRootfs failed: %{public}s', JSON.stringify(err));
    }
  }

  private async copyRootfsAsync(rawPath: string, archive: string): Promise<void> {
    const bytes = await this.context.resourceManager.getRawFileContent(rawPath);
    const fd = fileIo.openSync(archive, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
    try {
      await fileIo.write(fd.fd, bytes.buffer);
    } finally {
      fileIo.closeSync(fd);
    }
  }

  /** Starts the background extraction and polls its state. */
  private startRootfsStage(archive: string, sysroot: string): void {
    if (!termBridge.startRootfsStage(archive, sysroot)) {
      hilog.warn(DOMAIN, 'testTag', 'rootfs staging already running');
      return;
    }
    let attempts = 0;
    const timer = setInterval(() => {
      attempts += 1;
      try {
        const status = termBridge.rootfsStageStatus();
        if (status.state === 2) {
          clearInterval(timer);
          hilog.info(DOMAIN, 'testTag', 'rootfs staged: %{public}s', status.detail);
          // The rootfs extractor writes merged-usr /lib entries (including
          // ld-linux-aarch64.so.1) over the staging area; re-install the patched
          // runtime afterwards so new processes load the sandbox-compatible ld.so.
          this.stageRuntime(this.runtimeAbi());
          AppStorage.setOrCreate('rootfsStaged', true);
        } else if (status.state === 3) {
          clearInterval(timer);
          hilog.error(DOMAIN, 'testTag', 'rootfs staging failed: %{public}s', status.detail);
        } else if (attempts > 600) {
          clearInterval(timer);
          hilog.error(DOMAIN, 'testTag', 'rootfs staging timed out');
        }
      } catch (err) {
        clearInterval(timer);
        hilog.error(DOMAIN, 'testTag', 'rootfs status failed: %{public}s', JSON.stringify(err));
      }
    }, 500);
  }

  /** Full-screen window: hand status/navigation bar insets to the page so the terminal grid
   *  and key bar never render underneath the system bars. */
  private applySafeArea(win: window.Window): void {
    try {
      const density = display.getDefaultDisplaySync().densityPixels;
      const system = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navigation = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const top = Math.ceil(system.topRect.height / density);
      const bottom = Math.ceil(Math.max(navigation.bottomRect.height, system.bottomRect.height) / density);
      AppStorage.setOrCreate('safeTop', top);
      AppStorage.setOrCreate('safeBottom', bottom);
      hilog.info(DOMAIN, 'testTag', 'safe area top=%{public}d bottom=%{public}d', top, bottom);
    } catch (err) {
      hilog.warn(DOMAIN, 'testTag', 'applySafeArea failed: %{public}s', JSON.stringify(err));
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
        this.applySafeArea(win);
        win.on('avoidAreaChange', () => {
          this.applySafeArea(win);
        });
        win.on('keyboardHeightChange', (height: number) => {
          AppStorage.setOrCreate('keyboardVisible', height > 0);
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