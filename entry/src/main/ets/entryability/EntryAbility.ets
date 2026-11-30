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
import { AppStorageV2, KeyboardAvoidMode, window } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import termBridge from 'libterm_bridge.so';
import { RuntimeShellState } from '../state/AppShellState';
import { BackgroundKeepAlive } from '../platform/BackgroundKeepAlive';

const DOMAIN = 0x0000;
const GLIBC_BUILD_TAG = 'ohos-2.43-r7';
const ROOTFS_VERSION = 'ubuntu-26.04-r3';
const ABI_ARM64 = 'arm64-v8a';
const ABI_X86_64 = 'x86_64';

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
      if (await fileIo.access(versionPath)) {
        versionMatch = (await fileIo.readText(versionPath)).trim() === ROOTFS_VERSION;
      }
    } catch (_e) {
      versionMatch = false;
    }
    if (!versionMatch) {
      const oldSysroot = `${filesDir}/sysroot.old-${Date.now()}`;
      try {
        if (await fileIo.access(sysroot)) {
          await fileIo.rename(sysroot, oldSysroot);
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
        if (await fileIo.access(archive)) {
          await fileIo.unlink(archive);
        }
      } catch (_e) {
        // Ignore if archive does not exist.
      }
      termBridge.prepareRuntimeAbi(sysroot, abi);
    }
    await this.stageRuntimeAsync(abi);
    await this.ensureRootfsAsync(abi);
    this.maybeRunStaticSelftest();
  }

  /** Experiment exp/static-svc-rewrite: kick the staged guest self-check once. */
  private async maybeRunStaticSelftest(): Promise<void> {
    try {
      await this.context.resourceManager.getRawFileContent('tests/static-gate/starcheck.sh');
    } catch (_e) {
      return;
    }
    try {
      termBridge.runStaticSelftest(this.context.filesDir, `${this.context.filesDir}/sysroot`);
    } catch (err) {
      hilog.warn(DOMAIN, 'testTag', 'runStaticSelftest threw: %{public}s', JSON.stringify(err));
    }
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

  /** Rawfile path of the bundled Ubuntu base archive for the running ABI. */
  private rootfsRawPath(abi: string): string {
    return this.isX86(abi) ? 'rootfs-x86_64/ubuntu-base.tar.gz' : 'rootfs/ubuntu-base.tar.gz';
  }

  private async stageRuntimeAsync(abi: string): Promise<void> {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const glibcDir = `${filesDir}/glibc-ohos`;
      const localeDir = `${sysroot}/usr/lib/locale/C.utf8`;
      for (const dir of [`${filesDir}/tmp`, glibcDir, sysroot, `${sysroot}/root`, `${sysroot}/usr`, `${sysroot}/usr/local`, `${sysroot}/usr/local/bin`, `${sysroot}/usr/lib`, `${sysroot}/usr/lib/locale`, localeDir, `${sysroot}/tmp`, `${sysroot}/var/tmp`, `${sysroot}/usr/sbin`, `${sysroot}/etc`, `${sysroot}/etc/ssl`, `${sysroot}/etc/ssl/certs`]) {
        if (!(await fileIo.access(dir))) {
          await fileIo.mkdir(dir, true);
        }
      }
      const rm = this.context.resourceManager;
      const expectedTag = `${GLIBC_BUILD_TAG}:${abi}`;
      const buildTagPath = `${glibcDir}/.glibc-build`;
      let refreshGlibc = true;
      try {
        if (await fileIo.access(buildTagPath)) {
          const currentTag = (await fileIo.readText(buildTagPath)).trim();
          refreshGlibc = currentTag !== expectedTag;
        }
      } catch (err) {
        refreshGlibc = true;
      }
      const installRaw = async (rawPath: string, dest: string, force: boolean = false): Promise<void> => {
        if (!force && (await fileIo.access(dest))) {
          return;
        }
        const data = await rm.getRawFileContent(rawPath);
        const tmpDest = `${dest}.tmp`;
        const fd = await fileIo.open(tmpDest, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        try {
          await fileIo.write(fd.fd, data.buffer);
        } finally {
          await fileIo.close(fd);
        }
        await fileIo.rename(tmpDest, dest);
      };
      await installRaw('ssl/cacert.pem', `${sysroot}/etc/ssl/certs/ca-certificates.crt`, true);
      await installRaw('scripts/compat_audit.sh', `${sysroot}/usr/local/bin/compat_audit.sh`, true);
      await installRaw('scripts/e2e_journey.sh', `${sysroot}/usr/local/bin/e2e_journey.sh`, true);
      await installRaw('scripts/vt_visual_check.sh', `${sysroot}/usr/local/bin/vt_visual_check.sh`, true);
      // Experiment exp/static-svc-rewrite: static svc-gate self-check assets.
      try {
        await installRaw('tests/static-gate/starcheck.sh', `${sysroot}/usr/local/bin/starcheck.sh`, true);
        await installRaw('tests/static-gate/staticgate-go', `${sysroot}/usr/local/bin/staticgate-go`, true);
        await installRaw('tests/static-gate/staticgate-asm', `${sysroot}/usr/local/bin/staticgate-asm`, true);
      } catch (_e) {
        // Experiment assets are absent in normal builds.
      }
      if (!this.isX86(abi)) {
        await installRaw('glibc/ld-linux-aarch64.so.1', `${glibcDir}/ld-linux-aarch64.so.1`, true);
        await installRaw('glibc/libfs_shim_glibc.so', `${glibcDir}/libfs_shim_glibc.so`, true);
        for (const lib of ['libc.so.6', 'libm.so.6', 'libresolv.so.2', 'libpthread.so.0', 'libdl.so.2', 'librt.so.1', 'libnss_dns.so.2', 'libnss_files.so.2']) {
          await installRaw(`glibc/${lib}`, `${glibcDir}/${lib}`, refreshGlibc || lib === 'libc.so.6');
        }
      }
      if (refreshGlibc) {
        const tagBytes = new util.TextEncoder().encodeInto(expectedTag);
        const tagFd = await fileIo.open(buildTagPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
        try {
          await fileIo.write(tagFd.fd, tagBytes.buffer);
        } finally {
          await fileIo.close(tagFd);
        }
        hilog.info(DOMAIN, 'testTag', 'runtime build refreshed: %{public}s', expectedTag);
      }
      for (const lc of ['LC_ADDRESS', 'LC_COLLATE', 'LC_CTYPE', 'LC_IDENTIFICATION', 'LC_MEASUREMENT', 'LC_MONETARY', 'LC_NAME', 'LC_NUMERIC', 'LC_PAPER', 'LC_TELEPHONE', 'LC_TIME']) {
        await installRaw(`locale/C.utf8/${lc}`, `${localeDir}/${lc}`);
      }
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'Failed to stage runtime: %{public}s', JSON.stringify(err));
    }
  }


  /** M1: copy the bundled Ubuntu base rootfs into filesDir and extract it over the sysroot in the
   *  background. The sandbox cannot create symlinks, so the extractor records every archive link
   *  (including the merged-/usr /bin, /sbin and /lib links) as a `.starshell_sym` sidecar, the
   *  single representation the guest gate and loader follow. */
  private async ensureRootfsAsync(abi: string): Promise<void> {
    try {
      const filesDir = this.context.filesDir;
      const sysroot = `${filesDir}/sysroot`;
      const marker = `${sysroot}/.starshell-rootfs`;
      const versionPath = `${sysroot}/.starshell-rootfs-version`;
      let versionMatch = false;
      try {
        if (await fileIo.access(versionPath)) {
          versionMatch = (await fileIo.readText(versionPath)).trim() === ROOTFS_VERSION;
        }
      } catch (_e) {
        versionMatch = false;
      }
      if ((await fileIo.access(marker)) && versionMatch) {
        hilog.info(DOMAIN, 'testTag', 'rootfs already staged (%{public}s)', ROOTFS_VERSION);
        this.runtimeState().rootfsStaged = true;
        return;
      }
      const archive = `${filesDir}/rootfs-${abi}.tar.gz`;
      let needsCopy = true;
      try {
        needsCopy = !versionMatch || (await fileIo.stat(archive)).size < 28000000;
      } catch (err) {
        needsCopy = true;
      }
      if (needsCopy) {
        const rawPath = this.rootfsRawPath(abi);
        try {
          await this.copyRootfsAsync(rawPath, archive);
          hilog.info(DOMAIN, 'testTag', 'rootfs archive copied from rawfile/%{public}s', rawPath);
        } catch (err) {
          const message = `缺少 ${abi} rootfs 资产 rawfile/${rawPath}`;
          hilog.error(DOMAIN, 'testTag', 'rootfs asset missing: %{public}s (%{public}s)', message, JSON.stringify(err));
          this.runtimeState().rootfsError = message;
          return;
        }
      }
      const verFd = await fileIo.open(versionPath, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
      try {
        await fileIo.write(verFd.fd, new util.TextEncoder().encodeInto(`${ROOTFS_VERSION}\n`).buffer);
      } finally {
        await fileIo.close(verFd);
      }
      this.startRootfsStage(archive, sysroot);
    } catch (err) {
      hilog.error(DOMAIN, 'testTag', 'ensureRootfs failed: %{public}s', JSON.stringify(err));
    }
  }

  private async copyRootfsAsync(rawPath: string, archive: string): Promise<void> {
    const bytes = await this.context.resourceManager.getRawFileContent(rawPath);
    const fd = await fileIo.open(archive, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
    try {
      await fileIo.write(fd.fd, bytes.buffer);
    } finally {
      await fileIo.close(fd);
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
      const uiContext = win.getUIContext();
      const system = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
      const navigation = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
      const cutout = win.getWindowAvoidArea(window.AvoidAreaType.TYPE_CUTOUT);
      const top = Math.ceil(uiContext.px2vp(Math.max(system.topRect.height, cutout.topRect.height)));
      const bottom = Math.ceil(uiContext.px2vp(
        Math.max(navigation.bottomRect.height, system.bottomRect.height, cutout.bottomRect.height)
      ));
      const left = Math.ceil(uiContext.px2vp(Math.max(system.leftRect.width, cutout.leftRect.width)));
      const right = Math.ceil(uiContext.px2vp(Math.max(system.rightRect.width, cutout.rightRect.width)));
      const rt = this.runtimeState();
      rt.safeTop = top;
      rt.safeBottom = bottom;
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
    // Main window is created, set main page for this ability
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onWindowStageCreate');

    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        hilog.error(DOMAIN, 'testTag', 'Failed to load the content. Cause: %{public}s', JSON.stringify(err));
        return;
      }
      windowStage.getMainWindow().then((win) => {
        this.mainWin = win;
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
          const visible = height > 0;
          const rt = this.runtimeState();
          if (rt.keyboardVisible !== visible) {
            rt.keyboardVisible = visible;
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
    // Main window is destroyed, release UI related resources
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
    // Ability has brought to foreground
    BackgroundKeepAlive.setBackground(false);
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onForeground');
  }

  onBackground(): void {
    // Ability has back to background
    BackgroundKeepAlive.setBackground(true);
    hilog.info(DOMAIN, 'testTag', '%{public}s', 'Ability onBackground');
  }
}