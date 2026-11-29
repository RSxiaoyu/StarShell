# M3 status (node/npm in the Ubuntu runtime)

> 版本基线说明（2026-11-29）：本文时间线中出现的 24.04 / glibc 2.39 是当时的调试基线。当前交付基线已升级为
> **Ubuntu 26.04.1 LTS (resolute) / glibc 2.43**：arm64 使用补丁版 `ohos-2.43-r6`，x86_64 模拟器使用
> rootfs 自带 glibc。运行时边界见 README 与 `architecture_spec.md` 的「2026-11-28 运行时边界更新」。

## What works

- `apt-get update` on the phone (Pura X) against `ports.ubuntu.com` noble/noble-updates/noble-security:
  package lists fetch and verify.
- `dpkg`/`apt-get` install and unpack real Ubuntu packages (perl, tar, libexpat1,
  python3.12-minimal, dozens of node-* packages).
- `python3.12` / `python3` (3.12.3) run correctly after the ELF loader fix below.

## Loader bug found and fixed (important)

Ubuntu's `python3.12-minimal` is an **ET_EXEC** (non-PIE) binary at vaddr `0x400000`.
The ELF loader passed `AT_PHDR = load_bias + e_phoff`, treating the **file offset**
as a virtual address; for ET_EXEC that points into unmapped memory, so glibc's ld.so
segfaulted during startup. Fixed by translating `e_phoff` through the PT_LOAD segment
that contains the program headers. All PIE binaries masked the bug because their
first segment maps offset 0 at vaddr 0.

## Environment fixes (2026-11-27, second pass)

- Runtime baseline is snapshotted once in the guest shim constructor (`STARSHELL_SYSROOT`,
  `LD_PRELOAD`, `LD_LIBRARY_PATH`, `LOCPATH`, `TMPDIR`, `SSL_CERT_FILE`). Every exec entry point
  (`execve/execv/execvp/execvpe/execl/execlp/execle`, `posix_spawn/posix_spawnp`, plus new
  `system`/`popen`/`pclose`) funnels through one wrapper that merges missing variables back in,
  and the ELF loader repeats the merge as defense in depth (weak symbol hook) and resolves its
  interpreter sysroot from the merged envp instead of `getenv`.
- With that in place `dpkg --configure -a` reaches and runs `python3-minimal.postinst` (no more
  missing `STARSHELL_SYSROOT`), and `python3`/`python3.12` work.
- `py3compile` (byte-compilation) hangs when stdout is redirected (file or pipe) though it
  completes on a TTY; Python compiles on import, so `py3compile/pycompile/py3clean` are treated
  as successful no-ops by the shim for now (documented workaround).

## Deferred symlink materialization (2026-11-27, third pass)

- The shim now records `(link, target)` pairs when a symlink's target is not yet unpacked and
  materializes the real hardlink/copy as soon as the target appears: hooks on `openat` (O_CREAT),
  `rename`/`renameat`/`renameat2` (dpkg's `.dpkg-new` landing), and an `execve` fallback for
  sidecar-only executables. `STARSHELL_MATERIALIZE_SYMLINKS=1 <cmd>` runs a one-shot sweep over
  the sysroot to repair links that already existed before the hooks (sidecar -> real file).
- Sweep verified: `/usr/bin/node` became a real file.

## New blocker discovered during node/npm verification

- `apt-get install nodejs npm` on the existing sysroot also **upgraded libc6 in the rootfs**
  (2.39-0ubuntu8.12). After that, guest processes start hitting
  `ld.so: object '.../libfs_shim_glibc.so' from LD_PRELOAD cannot be preloaded (failed to map
  segment)` and `libc.so.6: failed to map segment`, i.e. a mix of staged patched glibc and the
  upgraded rootfs libc/ld.so breaks the executable-mapping patch path.
- `node -v` additionally still cannot find `libuv.so.1` (the apt libuv package was only unpacked,
  not configured, so its links were not materialized in that run).
- Plan: re-stage a clean sysroot (fresh 24.04 base), then (a) verify the deferred materialization
  hooks with a clean `apt-get install -y nodejs npm` that does NOT upgrade libc6 (pin libc6, or
  flush the package lists to the base version), (b) run the node/npm/.bin/postinstall acceptance.
  Rootfs re-staging discards the apt-installed packages from the debugging session.

## 2026-11-27 evening: materialization fixes and remaining node extraction issue

- Fixed a serious shim bug: `execve` used an **uninitialized `resolved` buffer** when a path was
  neither ELF nor a sidecar, so random stack bytes were executed as a script (this produced the
  bizarre `preinst called with unknown argument --fsys-tarfile`). `resolved[0] = 0` now and the
  script fallback uses `pathname`; `dpkg-deb --fsys-tarfile` works in a pipe and apt proceeds
  much further.
- Materialization must not copy a target that is still being written: dpkg opens targets with
  O_CREAT before content, which created **zero-length links** (`libexpat.so.1`, `node`, `npm`, ...).
  Zero-size targets now defer (sidecar kept), the O_CREAT hook was removed, and rename/exec/sweep
  cover the final file.
- After any apt transaction that upgrades rootfs libc6, the staged patched glibc must be refreshed:
  bumping `GLIBC_BUILD_TAG` (now `ohos-2.39-r3`) re-installs the patched ld/libc on next launch and
  restores execution (`ls` verified). A future pass should automate this when libc6 changes.

## Remaining blocker: nodejs package extraction

- On a **fresh sysroot**, `apt-get install -y --no-install-recommends nodejs` configures everything
  except `nodejs` itself: `update-alternatives: alternative path /usr/bin/nodejs doesn't exist`, and
  `/usr/bin/node` ends up **0 bytes**. The package ships `/usr/bin/node` and `/usr/bin/nodejs` as
  (likely) a hardlink pair; `dpkg-deb`'s hardlink extraction through the shim is the next thing to
  diagnose (extend the deferred-materialization idea to `link()`/hardlinks and verify the file data
  lands before configuration).
- `npm` (which pulls python3) is blocked behind this nodejs step; the env fixes make python3 itself
  work on a clean runtime.

## 2026-11-27 late: sidecar-following ld.so (terminal fix)

- Rebuilt patched glibc 2.39 with a `dl-load.c` patch (`_dl_ohos_open_sidecar`): when
  `open_verify` cannot open a shared object, it follows `<path>.starshell_sym` up to 8 hops
  (relative targets supported) and loads the real file. `.starshell_sym` is now the single
  truth for symlinks: the shim no longer materializes/copies, has no pending queue and no
  sweep mode.
- `link()`/`linkat()`: native hardlink first; on EACCES/EPERM/EXDEV the shim copies the
  sidecar for symlink-to-symlink hardlinks and byte-copies real files preserving mode.
- Two additional fixes were required and verified:
  1. `exec_script` handed the interpreter a **host staging path** as argv[1]; it now strips
     the sysroot prefix (npm/npx scripts could not find their own .js payload before).
  2. The rootfs extractor overwrites `sysroot/lib/ld-linux-aarch64.so.1` with the merged-usr
     rootfs copy; `EntryAbility` now re-runs `stageRuntime()` after extraction completes
     (tag `ohos-2.39-r5`).
- apt is pinned away from libc6 (`/etc/apt/preferences.d/99starshell-hold`, verified candidate
  `(none)`); `update-alternatives` is treated as a no-op because the compiled C tool cannot see
  sidecar symlinks and package real paths already exist.
- Clean runtime: `apt-get install -y --no-install-recommends nodejs npm` now **configures
  completely** (`dpkg --configure -a` passes) and `node -v` prints `v18.19.1`.

## New blocker: V8 JavaScript heap

- Running any JS (`node -e "console.log(1)"`, npm/npx scripts) fails with
  `Fatal javascript OOM in MemoryChunk allocation failed during deserialization` / `Trace/breakpoint
  trap`. The engine's large virtual reservation/memory-chunk mmap appears to be rejected by the
  sandbox (plain `node -v` works because it does not initialize V8).
- Next: measure `ulimit -v`/`/proc/self/limits` inside the guest, probe large `mmap(PROT_NONE)`
  reservations, then either raise the limit in procmgr or run node with a build/flag set that
  avoids the reservation (e.g. pointer-compression disabled). `.bin`/postinstall acceptance is
  blocked on this step.

## V8 JIT fixed; npm still crashes (2026-11-27 late)

- `node --jitless -e` proved the W^X hypothesis. The shim now wraps
  `mmap/mmap64/mprotect`: when the syscall fails on a `PROT_EXEC` operation the shim
  toggles `prctl(0x6a6974)` and retries. V8 actually fails with **EINVAL** on
  `mprotect(PROT_READ|WRITE|EXEC)`, so EINVAL (plus ENOMEM) was added to the retry set.
  Result: `node -e 'console.log(3+4)'` prints `7` — JIT works.
- `exec_script` shebang parsing was broken: the interpreter token was NUL-terminated
  before the optional shebang argument was read, so `#!/usr/bin/env node` lost `node`.
  Fixed; `npm`/`npx` scripts now reach the JS entry point.
- Guest runtimes issue `statx` as a raw syscall (libuv), bypassing the path-mapping
  shim; procmgr now installs a seccomp filter returning ENOSYS for statx so libuv
  falls back to `stat()`, which the shim translates.
- Current state: `node`, `npx-cli.js`, simple scripts and JIT loops work; `npm-cli.js`
  (and therefore `npm`) still **segfaults**, even with `--jitless`. `npx-cli.js` prints
  `9.2.0`. Next: isolate which libuv/fs call npm's startup makes that crashes
  (`fs.statSync/readFileSync/realpathSync/readdirSync` probe was queued).

## 2026-11-28: npm works end-to-end; V8 JIT stability is the remaining issue

- Root cause of the npm SIGSEGV was **not** a Node-specific bug: the elfloader put the
  guest argv/env **pointers** on the stack but left the strings in the parent process, so
  libuv's `uv_setup_args`/process-title trick computed a bogus span and memset over random
  memory. The loader now copies argv/env strings onto the guest stack contiguously in
  ascending order (kernel-like layout). This fixed `process.title`, `npm -v`, `npm --version`,
  `npm ls`, `npm init -y` and `npm i`.
- statx: the guest seccomp filter returns ENOSYS so libuv falls back to `stat()`; the shim's
  own statx wrapper now also falls back to fstatat and fills `struct statx` (coreutils `ls`
  no longer fails with 'Function not implemented').
- V8 JIT: mprotect(RWX) fails with **EINVAL** in the sandbox; mmap/mprotect wrappers enable
  the prctl JIT toggle once per process and retry on EACCES/EPERM/ENOMEM/EINVAL.
- Acceptance evidence on a clean runtime:
  - `apt-get install -y --no-install-recommends nodejs npm` configures completely;
  - `node -v` -> v18.19.1; `npm -v` / `npm --version` -> 9.2.0;
  - `npm init -y`, `npm ls`, `npm i esbuild` work; package.json records
    `"esbuild": "^0.28.2"`;
  - `node_modules/.bin/esbuild --version` -> 0.28.2 (postinstall fetched the native binary).
- Remaining instability: heavier V8 JIT workloads (async `child_process`, some npm runs)
  can hit a V8 abort ('Trace/breakpoint trap', BaselineBatchCompiler) and npm occasionally
  reports its own 'Exit handler never called!' after the work completed. Next: enable the
  JIT prctl once in procmgr **before** the guest exec (removing the retry race entirely),
  then re-run the acceptance.

## 2026-11-28: M3 acceptance reached; remaining V8 JIT flakiness

- Additional general fixes: procmgr enables the JIT prctl once **before** the guest exec
  (no mprotect retry races for the whole process tree); the guest main stack is 8 MB
  (the kernel default assumed by Node/V8) instead of 2 MB.
- Verified on the phone:
  - `node -v` -> v18.19.1, `npm -v` / `npm --version` -> 9.2.0, `npm ls`, `npm init -y`;
  - `npm i --no-audit --no-fund esbuild` installs, writes `"esbuild": "^0.28.2"` to
    package.json and `node_modules/.bin/esbuild --version` prints 0.28.2 (postinstall ran);
  - `NODE_OPTIONS=--jitless npm ...` runs async child processes reliably (verified
    `child_process.execFile` prints `OK hi`).
- Open issue: **JIT code execution is flaky** for async `child_process` workloads: V8 aborts
  with a `Trace/breakpoint trap` inside `BaselineBatchCompiler` (stack:
  `ClearExceptionFlag -> BaselineBatchCompiler::CompileBatch -> TieringManager::OnInterruptTick ->
  Runtime_BytecodeBudgetInterrupt`). `--jitless` is stable, so the sandbox's JIT memory
  semantics still differ from what V8 expects. Likely next leads: fork()+child exec path
  (malloc/dlopen in the forked child) and the sandbox's code-range/mprotect semantics.
- Workaround until fixed: set `NODE_OPTIONS=--jitless` for Node workloads in this runtime.

## Remaining blocker for `npm`

- `apt-get install nodejs npm` unpacks the node-* tree but configuration fails because
  **symlinks created by dpkg are stored as sidecars only**: `libuv.so.1` exists only as
  `libuv.so.1.starshell_sym` and `/usr/bin/node`/`nodejs` alternatives are dangling, so the
  dynamic loader cannot find `libuv.so.1` and `update-alternatives` rejects `/usr/bin/nodejs`.
  Root cause: dpkg creates the symlink *before* the target file in the same package; the shim's
  `materialize_file_link` fails at that moment and permanently falls back to a sidecar.
- Planned fix: defer materialization — record pending (link, target) pairs in the shim and
  materialize the real hardlink/copy when the target file is created (observable in `openat`),
  plus a fallback sweep when executing a path that is only a sidecar.


- `npm` => `node-gyp` => `python3`; `python3-minimal`'s postinst runs `/usr/bin/python3.12`
  and still hits `[elfloader] interp /lib/ld-linux-aarch64.so.1 missing and
  STARSHELL_SYSROOT unset` because that particular exec receives a hand-built
  environment (dpkg maintainer-script path) that bypasses the shim's `execve`
  augmentation. Interactive `python3.12`/`python3` work.
- Next: cover the remaining exec path (likely `posix_spawn`/`__execve` inside glibc,
  which does not go through the interposed `execve`), or have the loader fall back to
  the compiled-in sysroot path instead of erroring when the variable is absent.

## Runtime boundary / package size

- qemu-user fallback removed (`libqemu_aarch64.so`, 7.6 MB) after confirming everyone
  supported device exposes `prctl-rwx`; exec of guest ELF now always goes through the
  in-process ELF loader. HAP: 81.0 MB -> 73.8 MB.
- Ubuntu 26.04.1 LTS (glibc 2.43) rootfs is the current baseline; startup logs the guest runtime.

## 2026-11-28 M3 closure: V8 JIT prctl fix & npm background-script workaround

- **V8 JIT race fixed (`elfloader.c`, `fs_shim.c`)**:
  - `elfloader.c`: removed the `prctl(PR_SET_JIT, 0, 1, 0, 0)` re-lock after `mprotect(PROT_EXEC)` in `load_elf_image()`, and added an explicit `prctl(PR_SET_JIT, 0, 0, 0, 0)` right before `starshell_guest_switch()` so guest entry always starts with JIT enabled and never toggles it off.
  - `fs_shim.c`: removed the process-wide `g_jit_enabled` gate in `starshell_jit_enable()` so the slow-path `mmap`/`mprotect(PROT_EXEC)` retry always invokes `syscall(SYS_prctl, 0x6a6974L, 0, 0, 0, 0)` (open-only, compatible with per-thread kernel JIT state without closing on other threads).
  - Verified on Pura X (`arm64-v8a`): no `BaselineBatchCompiler` abort / `Trace/breakpoint trap` across `node node_modules/esbuild/install.js`, `npm i --no-audit --no-fund --foreground-scripts esbuild` (`added 2 packages in 6s`), and `./node_modules/.bin/esbuild --version` (`0.28.2`).
- **`Exit handler never called!` root-cause leads (unrelated to V8 JIT)**:
  - Reproduced deterministically under `npm rebuild` / `npm i --no-audit --no-fund esbuild` right after `build:run:postinstall` starts (~14 ms, before any script output), **even with `node --jitless`** (`node --trace-exit` prints no `process.exit()` stack, meaning the Node/libuv event loop drained empty).
  - `--foreground-scripts` (`stdio: 'inherit'`) and direct `node node_modules/esbuild/install.js` both succeed 100% of the time, isolating the issue to `@npmcli/run-script` / `@npmcli/promise-spawn` piped `stdio` background child-process handling in `npm 9.2.0` + `Node v18.19.1`.
  - **Workaround**: `procmgr.c` (`ensure_sysroot_applets`) now seeds `/etc/npmrc` with `foreground-scripts=true` when absent so `npm install` / `rebuild` runs scripts in foreground mode cleanly. M3 closed.