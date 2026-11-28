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
import { AppStorageV2, display, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import termBridge from 'libterm_bridge.so';
import { RuntimeShellState } from '../state/AppShellState';

const DOMAIN = 0x0000;
const GLIBC_BUILD_TAG = 'ohos-2.43-r2';
const ROOTFS_VERSION = 'ubuntu-26.04-r2';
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
    this.initRuntimeAsync(abi);
  }

  private async initRuntimeAsync(abi: string): Promise<void> {
    const filesDir = this.context.filesDir;
    const sysroot = `${filesDir}/sysroot`;
    const versionPath = `${sysroot}/.starshell-rootfs-version`;
    let versionMatch = false;
    try {
      if (fileIo.accessSync(versionPath)) {
        versionMatch = fileIo.readTextSync(versionPath).trim() === ROOTFS_VERSION;
      }
    } catch (_e) {
      versionMatch = false;
    }
    if (!versionMatch) {
      const oldSysroot = `${filesDir}/sysroot.old-${Date.now()}`;
      try {
        if (fileIo.accessSync(sysroot)) {
          fileIo.renameSync(sysroot, oldSysroot);
          hilog.info(DOMAIN, 'testTag', 'moved old sysroot for rootfs upgrade -> %{public}s', ROOTFS_VERSION);
          fileIo.rmdir(oldSysroot).catch((err: Error) => {
            hilog.warn(DOMAIN, 'testTag', 'async rmdir old sysroot failed: %{public}s', JSON.stringify(err));
          });
        }
      } catch (err) {
        hilog.warn(DOMAIN, 'testTag', 'move old sysroot failed: %{public}s', JSON.stringify(err));
      }
      const archive = `${filesDir}/rootfs-${abi}.tar.gz`;
      try {
        if (fileIo.accessSync(archive)) {
          fileIo.unlinkSync(archive);
        }
      } catch (_e) {
        // Ignore if archive does not exist.
      }
      termBridge.prepareRuntimeAbi(sysroot, abi);
    }
    await this.stageRuntimeAsync(abi);
    await this.ensureRootfsAsync(abi);
  }

  private runtimeState(): RuntimeShellState {
    return AppStorageV2.connect(RuntimeShellState, 'starshell_runtime', () => new RuntimeShellState())!;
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

  private async stageRuntimeAsync(abi: string): Promise<void> {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const glibcDir = `${filesDir}/glibc-ohos`;
      const localeDir = `${sysroot}/usr/lib/locale/C.utf8`;
      for (const dir of [`${filesDir}/home`, `${filesDir}/tmp`, glibcDir, sysroot, `${sysroot}/bin`, `${sysroot}/usr`, `${sysroot}/usr/local`, `${sysroot}/usr/local/bin`, `${sysroot}/usr/lib`, `${sysroot}/usr/lib/locale`, localeDir, `${sysroot}/tmp`, `${sysroot}/etc`, `${sysroot}/etc/ssl`, `${sysroot}/etc/ssl/certs`]) {
        if (!fileIo.accessSync(dir)) {
          fileIo.mkdirSync(dir, true);
        }
      }
      const rm = this.context.resourceManager;
      const expectedTag = `${GLIBC_BUILD_TAG}:${abi}`;
      const buildTagPath = `${glibcDir}/.glibc-build`;
      let refreshGlibc = true;
      try {
        if (fileIo.accessSync(buildTagPath)) {
          const currentTag = fileIo.readTextSync(buildTagPath).trim();
          refreshGlibc = currentTag !== expectedTag;
        }
      } catch (err) {
        refreshGlibc = true;
      }
      const installRaw = async (rawPath: string, dest: string, force: boolean = false): Promise<void> => {
        if (!force && fileIo.accessSync(dest)) {
          return;
        }
        const data = await rm.getRawFileContent(rawPath);
        const tmpDest = `${dest}.tmp`;
        const fd = fileIo.openSync(tmpDest, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        try {
          await fileIo.write(fd.fd, data.buffer);
        } finally {
          fileIo.closeSync(fd);
        }
        fileIo.renameSync(tmpDest, dest);
      };
      await installRaw('ssl/cacert.pem', `${sysroot}/etc/ssl/certs/ca-certificates.crt`, true);
      await installRaw('scripts/compat_audit.sh', `${sysroot}/usr/local/bin/compat_audit.sh`, true);
      await installRaw('scripts/vt_visual_check.sh', `${sysroot}/usr/local/bin/vt_visual_check.sh`, true);
      if (!this.isX86(abi)) {
        await installRaw('glibc/ld-linux-aarch64.so.1', `${glibcDir}/ld-linux-aarch64.so.1`, true);
        await installRaw('glibc/libfs_shim_glibc.so', `${glibcDir}/libfs_shim_glibc.so`, true);
        await installRaw('glibc/sh', `${sysroot}/bin/sh`, false);
        for (const lib of ['libc.so.6', 'libm.so.6', 'libresolv.so.2', 'libpthread.so.0', 'libdl.so.2', 'librt.so.1', 'libnss_dns.so.2', 'libnss_files.so.2']) {
          await installRaw(`glibc/${lib}`, `${glibcDir}/${lib}`, refreshGlibc || lib === 'libc.so.6');
        }
      }
      if (refreshGlibc) {
        const tagBytes = new util.TextEncoder().encodeInto(expectedTag);
        const tagFd = fileIo.openSync(buildTagPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        try {
          await fileIo.write(tagFd.fd, tagBytes.buffer);
        } finally {
          fileIo.closeSync(tagFd);
        }
        hilog.info(DOMAIN, 'testTag', 'runtime build refreshed: %{public}s', expectedTag);
      }
      // Clean up legacy apt hold file so users can install/upgrade any package freely.
      const legacyHold = `${sysroot}/etc/apt/preferences.d/99starshell-hold`;
      try {
        if (fileIo.accessSync(legacyHold)) {
          fileIo.unlinkSync(legacyHold);
          hilog.info(DOMAIN, 'testTag', 'removed legacy 99starshell-hold');
        }
      } catch (_e) {
        // Ignore cleanup errors if not present.
      }
      for (const lc of ['LC_ADDRESS', 'LC_COLLATE', 'LC_CTYPE', 'LC_IDENTIFICATION', 'LC_MEASUREMENT', 'LC_MONETARY', 'LC_NAME', 'LC_NUMERIC', 'LC_PAPER', 'LC_TELEPHONE', 'LC_TIME']) {
        await installRaw(`locale/C.utf8/${lc}`, `${localeDir}/${lc}`);
      }
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to stage runtime: %{public}s', JSON.stringify(err));
    }
  }


  /** M1: copy the bundled Ubuntu base rootfs into filesDir and extract it over the sysroot in the
   *  background (sandbox cannot create symlinks, the extractor records them and materializes
   *  file targets so the dynamic loader works during the spike). */
  private async ensureRootfsAsync(abi: string): Promise<void> {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const marker = `${sysroot}/.starshell-rootfs`;
      const versionPath = `${sysroot}/.starshell-rootfs-version`;
      let versionMatch = false;
      try {
        if (fileIo.accessSync(versionPath)) {
          versionMatch = fileIo.readTextSync(versionPath).trim() === ROOTFS_VERSION;
        }
      } catch (_e) {
        versionMatch = false;
      }
      if (fileIo.accessSync(marker) && versionMatch) {
        hilog.info(DOMAIN, 'testTag', 'rootfs already staged (%{public}s)', ROOTFS_VERSION);
        this.runtimeState().rootfsStaged = true;
        return;
      }
      const archive = `${filesDir}/rootfs-${abi}.tar.gz`;
      let needsCopy = true;
      try {
        needsCopy = !versionMatch || fileIo.statSync(archive).size < 28000000;
      } catch (err) {
        needsCopy = true;
      }
      if (needsCopy) {
        await this.copyRootfsAsync('rootfs/ubuntu-base.tar.gz', archive);
        hilog.info(DOMAIN, 'testTag', 'rootfs archive copied');
      }
      const verFd = fileIo.openSync(versionPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
      try {
        await fileIo.write(verFd.fd, new util.TextEncoder().encodeInto(`${ROOTFS_VERSION}\n`).buffer);
      } finally {
        fileIo.closeSync(verFd);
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

  /** Starts the background extraction; completion arrives via EVENT_SESSION_CHANGED ("runtime ready"). */
  private startRootfsStage(archive: string, sysroot: string): void {
    if (!termBridge.startRootfsStage(archive, sysroot)) {
      hilog.warn(DOMAIN, 'testTag', 'rootfs staging already running');
    }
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
      const rt = this.runtimeState();
      rt.safeTop = top;
      rt.safeBottom = bottom;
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
          const visible = height > 0;
          const rt = this.runtimeState();
          if (rt.keyboardVisible !== visible) {
            rt.keyboardVisible = visible;
          }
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