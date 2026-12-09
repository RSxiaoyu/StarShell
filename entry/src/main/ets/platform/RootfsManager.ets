/*
 * Linux runtime rootfs management: initial staging plus the "reset Linux
 * environment" flow used by the settings sheet.
 *
 * The reset reuses the same safe upgrade path as a bundled rootfs version
 * bump: kill guests, protect /root, atomically rename the old sysroot aside,
 * re-extract the bundled Ubuntu archive, then restore /root and spawn a fresh
 * bash session. Nothing is downloaded and no user data outside /root is kept.
 */

import { common } from '@kit.AbilityKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { fileIo } from '@kit.CoreFileKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { AppStorageV2 } from '@kit.ArkUI';
import { util } from '@kit.ArkTS';
import termBridge from 'libterm_bridge.so';
import { RuntimeShellState } from '../state/AppShellState';

const DOMAIN = 0x0000;
const TAG = 'StarShell';

export const ROOTFS_VERSION: string = 'ubuntu-26.04-r3';
const ABI_ARM64: string = 'arm64-v8a';
const ABI_X86_64: string = 'x86_64';
const ROOTFS_MIN_BYTES: number = 28000000;
const STAGE_TIMEOUT_MS: number = 180000;
const STAGE_POLL_MS: number = 400;
const ENABLE_STATIC_SELFTEST: boolean = false;

export type ResetStatusSink = (status: string) => void;

function runtimeState(): RuntimeShellState {
  return AppStorageV2.connect(RuntimeShellState, 'starshell_runtime', () => new RuntimeShellState())!;
}

export function runtimeAbi(): string {
  try {
    if (deviceInfo.abiList.includes('x86_64')) {
      return ABI_X86_64;
    }
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'deviceInfo unavailable: %{public}s', JSON.stringify(err));
  }
  return ABI_ARM64;
}

function isX86(abi: string): boolean {
  return abi === ABI_X86_64;
}

function rootfsRawPath(abi: string): string {
  return isX86(abi) ? 'rootfs-x86_64/ubuntu-base.tar.gz' : 'rootfs/ubuntu-base.tar.gz';
}

function sleep(ms: number): Promise<void> {
  return new Promise<void>((resolve: () => void) => {
    setTimeout(resolve, ms);
  });
}

async function exists(path: string): Promise<boolean> {
  try {
    return await fileIo.access(path);
  } catch (_err) {
    return false;
  }
}

async function writeText(path: string, text: string): Promise<void> {
  const fd = await fileIo.open(path, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
  try {
    await fileIo.write(fd.fd, new util.TextEncoder().encodeInto(text).buffer);
  } finally {
    await fileIo.close(fd);
  }
}

async function copyRawAsset(ctx: common.UIAbilityContext, rawPath: string, dest: string): Promise<void> {
  const bytes = await ctx.resourceManager.getRawFileContent(rawPath);
  const fd = await fileIo.open(dest, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
  try {
    await fileIo.write(fd.fd, bytes.buffer);
  } finally {
    await fileIo.close(fd);
  }
}

async function removePath(path: string): Promise<void> {
  if (!(await exists(path))) {
    return;
  }
  try {
    await fileIo.rmdir(path);
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'remove %{public}s failed: %{public}s', path, JSON.stringify(err));
  }
}

/** Installs the runtime files that live inside the sysroot (certs, scripts, locale). */
export async function stageRuntimeAsync(ctx: common.UIAbilityContext, abi: string,
  forceRefresh: boolean = false): Promise<void> {
  try {
    const filesDir = ctx.filesDir;
    const sysroot = `${filesDir}/sysroot`;
    const glibcDir = `${filesDir}/glibc-ohos`;
    const localeDir = `${sysroot}/usr/lib/locale/C.utf8`;
    const rm = ctx.resourceManager;
    let expectedHash = '';
    try {
      const rawHash = await rm.getRawFileContent('svc/.manifest-hash');
      expectedHash = util.TextDecoder.create('utf-8').decodeToString(rawHash).trim();
    } catch (_err) {
      expectedHash = '';
    }
    const manifestPath = `${filesDir}/tmp/.runtime-manifest-hash`;
    let refreshGlibc = forceRefresh || expectedHash.length === 0;
    if (!refreshGlibc) {
      try {
        if (await fileIo.access(manifestPath)) {
          const currentHash = (await fileIo.readText(manifestPath)).trim();
          refreshGlibc = currentHash !== `${expectedHash}:${abi}`;
        } else {
          refreshGlibc = true;
        }
      } catch (_err) {
        refreshGlibc = true;
      }
    }
    if (!refreshGlibc &&
      (await exists(`${sysroot}/etc/ssl/certs/ca-certificates.crt`)) &&
      (await exists(`${sysroot}/usr/local/bin/systemctl`)) &&
      (await exists(`${sysroot}/usr/sbin/policy-rc.d`)) &&
      (!isX86(abi) || (await exists(`${glibcDir}/libfs_shim_glibc.so`))) &&
      (await exists(`${localeDir}/LC_CTYPE`))) {
      if (ENABLE_STATIC_SELFTEST) {
        try {
          const installStage2 = async (rawPath: string, dest: string): Promise<void> => {
            const data = await rm.getRawFileContent(rawPath);
            const fd = await fileIo.open(`${dest}.tmp`, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.TRUNC);
            try { await fileIo.write(fd.fd, data.buffer); } finally { await fileIo.close(fd); }
            await fileIo.rename(`${dest}.tmp`, dest);
          };
          await installStage2('tests/stage2/starcheck.sh', `${sysroot}/usr/local/bin/starcheck.sh`);
          await installStage2('tests/stage2/seccomp_scan_static', `${sysroot}/usr/local/bin/seccomp_scan_static`);
          await installStage2('tests/stage2/seccomp_scan_dyn', `${sysroot}/usr/local/bin/seccomp_scan_dyn`);
          await installStage2('tests/stage2/l1_l2_poc', `${sysroot}/usr/local/bin/l1_l2_poc`);
        } catch (_err) {}
      }
      return;
    }
    for (const dir of [`${filesDir}/tmp`, glibcDir, sysroot, `${sysroot}/root`, `${sysroot}/usr`,
      `${sysroot}/usr/local`, `${sysroot}/usr/local/bin`, `${sysroot}/usr/lib`, `${sysroot}/usr/lib/locale`,
      localeDir, `${sysroot}/tmp`, `${sysroot}/var/tmp`, `${sysroot}/usr/sbin`, `${sysroot}/etc`,
      `${sysroot}/etc/ssl`, `${sysroot}/etc/ssl/certs`]) {
      if (!(await fileIo.access(dir))) {
        await fileIo.mkdir(dir, true);
      }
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
    await installRaw('ssl/cacert.pem', `${sysroot}/etc/ssl/certs/ca-certificates.crt`, refreshGlibc);
    await installRaw('svc/systemctl', `${sysroot}/usr/local/bin/systemctl`, refreshGlibc);
    await installRaw('svc/journalctl', `${sysroot}/usr/local/bin/journalctl`, refreshGlibc);
    await installRaw('svc/policy-rc.d', `${sysroot}/usr/sbin/policy-rc.d`, refreshGlibc);
    try {
      await installRaw('scripts/compat_audit.sh', `${sysroot}/usr/local/bin/compat_audit.sh`, refreshGlibc);
      await installRaw('scripts/e2e_journey.sh', `${sysroot}/usr/local/bin/e2e_journey.sh`, refreshGlibc);
      await installRaw('scripts/vt_visual_check.sh', `${sysroot}/usr/local/bin/vt_visual_check.sh`, refreshGlibc);
    } catch (_err) {
      hilog.info(DOMAIN, TAG, 'debug scripts absent from rawfile');
    }
    // Static svc-gate & stage2 regression assets (explicitly enabled debug builds only).
    if (ENABLE_STATIC_SELFTEST) {
      try {
        await installRaw('tests/stage2/starcheck.sh', `${sysroot}/usr/local/bin/starcheck.sh`, true);
        await installRaw('tests/stage2/seccomp_scan_static', `${sysroot}/usr/local/bin/seccomp_scan_static`, true);
        await installRaw('tests/stage2/seccomp_scan_dyn', `${sysroot}/usr/local/bin/seccomp_scan_dyn`, true);
        await installRaw('tests/stage2/l1_l2_poc', `${sysroot}/usr/local/bin/l1_l2_poc`, true);
        await installRaw('tests/static-gate/starcheck.sh', `${sysroot}/usr/local/bin/starcheck.sh`, refreshGlibc);
        await installRaw('tests/static-gate/staticgate-go', `${sysroot}/usr/local/bin/staticgate-go`, refreshGlibc);
        await installRaw('tests/static-gate/staticgate-asm', `${sysroot}/usr/local/bin/staticgate-asm`, refreshGlibc);
      } catch (_err) {
        hilog.info(DOMAIN, TAG, 'static-gate assets absent from rawfile');
      }
    }
    if (isX86(abi)) {
      // The emulator runs the stock Ubuntu glibc; only the libc-level fs shim
      // is needed (path relocation + sidecars), not a patched libc.
      await installRaw('glibc-x86_64/libfs_shim_glibc.so', `${glibcDir}/libfs_shim_glibc.so`, refreshGlibc);
    }
    if (refreshGlibc && expectedHash.length > 0) {
      await writeText(manifestPath, `${expectedHash}:${abi}\n`);
      hilog.info(DOMAIN, TAG, 'runtime build refreshed: %{public}s:%{public}s', expectedHash, abi);
    }
    for (const lc of ['LC_ADDRESS', 'LC_COLLATE', 'LC_CTYPE', 'LC_IDENTIFICATION', 'LC_MEASUREMENT',
      'LC_MONETARY', 'LC_NAME', 'LC_NUMERIC', 'LC_PAPER', 'LC_TELEPHONE', 'LC_TIME']) {
      await installRaw(`locale/C.utf8/${lc}`, `${localeDir}/${lc}`);
    }
    // Re-apply 0755 permissions on staged svc/* binaries (systemctl, journalctl, policy-rc.d).
    termBridge.prepareRuntimeAbi(sysroot, abi);
  } catch (err) {
    hilog.error(DOMAIN, TAG, 'Failed to stage runtime: %{public}s', JSON.stringify(err));
    throw err as Error;
  }
}

async function ensureRootfsArchiveAsync(ctx: common.UIAbilityContext, abi: string): Promise<string> {
  const archive = `${ctx.filesDir}/rootfs-${abi}.tar.gz`;
  let ready = false;
  try {
    ready = (await fileIo.stat(archive)).size >= ROOTFS_MIN_BYTES;
  } catch (_err) {
    ready = false;
  }
  if (!ready) {
    const rawPath = rootfsRawPath(abi);
    await copyRawAsset(ctx, rawPath, archive);
    hilog.info(DOMAIN, TAG, 'rootfs archive copied from rawfile/%{public}s', rawPath);
  }
  return archive;
}

async function waitForRootfsStage(): Promise<void> {
  const deadline = Date.now() + STAGE_TIMEOUT_MS;
  while (Date.now() < deadline) {
    const stage = termBridge.rootfsStageStatus();
    if (stage.state === 2) {
      return;
    }
    if (stage.state === 3) {
      throw new Error(stage.detail.length > 0 ? stage.detail : 'rootfs 解包失败');
    }
    await sleep(STAGE_POLL_MS);
  }
  throw new Error('rootfs 解包超时');
}

/**
 * Transactional rootfs replacement: protects /root, atomically parks the old
 * sysroot for rollback, extracts & verifies the bundled rootfs, restores /root
 * and runtime libraries, and only then deletes the parked old sysroot.
 */
async function replaceSysrootTransactionalAsync(ctx: common.UIAbilityContext, abi: string,
  preserveRoot: boolean, removeStaleArchive: boolean, onStatus?: ResetStatusSink): Promise<void> {
  const filesDir = ctx.filesDir;
  const sysroot = `${filesDir}/sysroot`;
  const stamp = Date.now();
  const oldSysroot = `${filesDir}/sysroot.old-${stamp}`;
  const preservedRoot = `${filesDir}/root-preserved-${stamp}`;
  let movedRoot = false;
  let movedSysroot = false;

  try {
    if (preserveRoot && (await exists(`${sysroot}/root`))) {
      onStatus?.('正在保护 /root 个人目录…');
      await fileIo.rename(`${sysroot}/root`, preservedRoot);
      movedRoot = true;
    }
    onStatus?.('正在备份旧环境…');
    if (await exists(sysroot)) {
      await fileIo.rename(sysroot, oldSysroot);
      movedSysroot = true;
    }
    if (removeStaleArchive) {
      const archive = `${filesDir}/rootfs-${abi}.tar.gz`;
      if (await exists(archive)) {
        await fileIo.unlink(archive);
      }
    }

    onStatus?.('正在解包内置 Ubuntu rootfs…');
    termBridge.prepareRuntimeAbi(sysroot, abi);
    const archive = await ensureRootfsArchiveAsync(ctx, abi);
    if (!termBridge.startRootfsStage(archive, sysroot)) {
      throw new Error('rootfs 解包启动失败（可能已有解包任务在运行）');
    }
    await waitForRootfsStage();
    await writeText(`${sysroot}/.starshell-rootfs-version`, `${ROOTFS_VERSION}\n`);

    if (movedRoot) {
      onStatus?.('正在恢复 /root 个人目录…');
      await removePath(`${sysroot}/root`);
      await fileIo.rename(preservedRoot, `${sysroot}/root`);
      movedRoot = false;
    }
    onStatus?.('正在恢复运行库与脚本…');
    await stageRuntimeAsync(ctx, abi, true);
    runtimeState().rootfsError = '';
    runtimeState().rootfsStaged = true;
    if (movedSysroot) {
      fileIo.rmdir(oldSysroot).catch((err: Error) => {
        hilog.warn(DOMAIN, TAG, 'async rmdir old sysroot failed: %{public}s', JSON.stringify(err));
      });
    }
  } catch (err) {
    hilog.error(DOMAIN, TAG, 'transactional rootfs replace failed: %{public}s', JSON.stringify(err));
    onStatus?.('操作失败，正在回退旧环境…');
    await removePath(sysroot);
    if (movedSysroot && (await exists(oldSysroot))) {
      try {
        await fileIo.rename(oldSysroot, sysroot);
      } catch (renameErr) {
        hilog.error(DOMAIN, TAG, 'restore old sysroot failed: %{public}s', JSON.stringify(renameErr));
      }
    }
    if (movedRoot && (await exists(preservedRoot)) && (await exists(`${sysroot}/root`))) {
      await removePath(`${sysroot}/root`);
    }
    if (movedRoot && (await exists(preservedRoot)) && (await exists(sysroot))) {
      try {
        await fileIo.rename(preservedRoot, `${sysroot}/root`);
      } catch (restoreErr) {
        hilog.error(DOMAIN, TAG, 'restore /root failed: %{public}s', JSON.stringify(restoreErr));
      }
    }
    throw err as Error;
  }
}

/** Initial startup path: version bump handling + async staging. */
export async function initRuntimeAsync(ctx: common.UIAbilityContext, abi: string): Promise<void> {
  const filesDir = ctx.filesDir;
  const sysroot = `${filesDir}/sysroot`;
  const versionPath = `${sysroot}/.starshell-rootfs-version`;
  let versionMatch = false;
  try {
    if (await fileIo.access(versionPath)) {
      versionMatch = (await fileIo.readText(versionPath)).trim() === ROOTFS_VERSION;
    }
  } catch (_err) {
    versionMatch = false;
  }

  if (!versionMatch && (await exists(`${sysroot}/.starshell-rootfs`))) {
    hilog.info(DOMAIN, TAG, 'upgrading existing sysroot -> %{public}s (preserving /root)', ROOTFS_VERSION);
    try {
      await replaceSysrootTransactionalAsync(ctx, abi, true, true);
    } catch (err) {
      hilog.error(DOMAIN, TAG, 'rootfs upgrade rolled back: %{public}s', JSON.stringify(err));
      runtimeState().rootfsError = 'rootfs 升级失败，已回退旧环境';
    }
    if (ENABLE_STATIC_SELFTEST) {
      maybeRunStaticSelftest(ctx);
    }
    return;
  }

  try {
    if (!termBridge.prepareRuntimeAbi(sysroot, abi)) {
      hilog.error(DOMAIN, TAG, 'prepareRuntimeAbi failed for %{public}s', abi);
    }
  } catch (err) {
    hilog.error(DOMAIN, TAG, 'prepareRuntimeAbi threw: %{public}s', JSON.stringify(err));
  }
  await stageRuntimeAsync(ctx, abi);
  await ensureRootfsAsync(ctx, abi);
  if (ENABLE_STATIC_SELFTEST) {
    maybeRunStaticSelftest(ctx);
  }
}

/** Regression scaffolding: run the staged guest self-check once (experiment assets only). */
function maybeRunStaticSelftest(ctx: common.UIAbilityContext): void {
  try {
    const filesDir = ctx.filesDir;
    termBridge.runStaticSelftest(filesDir, `${filesDir}/sysroot`);
    hilog.info(DOMAIN, TAG, 'static selftest launched');
  } catch (err) {
    hilog.warn(DOMAIN, TAG, 'runStaticSelftest threw: %{public}s', JSON.stringify(err));
  }
}

/** Copies/extracts the bundled Ubuntu base when it is not staged yet. */
export async function ensureRootfsAsync(ctx: common.UIAbilityContext, abi: string): Promise<void> {
  try {
    const filesDir = ctx.filesDir;
    const sysroot = `${filesDir}/sysroot`;
    const marker = `${sysroot}/.starshell-rootfs`;
    const versionPath = `${sysroot}/.starshell-rootfs-version`;
    let versionMatch = false;
    try {
      if (await fileIo.access(versionPath)) {
        versionMatch = (await fileIo.readText(versionPath)).trim() === ROOTFS_VERSION;
      }
    } catch (_err) {
      versionMatch = false;
    }
    if ((await fileIo.access(marker)) && versionMatch) {
      hilog.info(DOMAIN, TAG, 'rootfs already staged (%{public}s)', ROOTFS_VERSION);
      runtimeState().rootfsStaged = true;
      return;
    }
    const archive = await ensureRootfsArchiveAsync(ctx, abi);
    if (!termBridge.startRootfsStage(archive, sysroot)) {
      hilog.warn(DOMAIN, TAG, 'rootfs staging already running');
    }
    // Record the bundled version only after extraction actually succeeded: a
    // failed or killed first stage is retried on the next launch instead of
    // being mistaken for a complete sysroot.
    waitForRootfsStage().then(() => {
      writeText(versionPath, `${ROOTFS_VERSION}\n`).catch((err: Error) => {
        hilog.warn(DOMAIN, TAG, 'write rootfs version failed: %{public}s', JSON.stringify(err));
      });
    }).catch((err: Error) => {
      hilog.error(DOMAIN, TAG, 'rootfs staging failed: %{public}s', JSON.stringify(err));
    });
  } catch (err) {
    hilog.error(DOMAIN, TAG, 'ensureRootfs failed: %{public}s', JSON.stringify(err));
    runtimeState().rootfsError = 'rootfs 准备失败';
  }
}

/**
 * Rebuilds the Linux environment with the bundled rootfs.
 *
 * Sessions are killed first, /root is optionally parked outside the sysroot,
 * the old sysroot is renamed away (atomic), the bundled archive is extracted
 * again, and a fresh bash session is spawned. Any failure rolls the old sysroot
 * back so the user never ends up without a working shell.
 */
export async function resetLinuxEnvironment(ctx: common.UIAbilityContext, abi: string,
  preserveRoot: boolean, onStatus: ResetStatusSink): Promise<void> {
  onStatus('正在关闭全部会话…');
  termBridge.closeAllSessions();
  for (let i = 0; i < 20; i++) {
    await sleep(100);
    try {
      if (termBridge.listTabs().length === 0) {
        break;
      }
    } catch (_err) {
      break;
    }
  }

  try {
    await replaceSysrootTransactionalAsync(ctx, abi, preserveRoot, false, onStatus);
  } finally {
    try {
      if (termBridge.listTabs().length === 0) {
        onStatus('正在启动新会话…');
        termBridge.createTab();
      }
    } catch (err) {
      hilog.error(DOMAIN, TAG, 'recreate session after reset failed: %{public}s', JSON.stringify(err));
    }
  }
}
