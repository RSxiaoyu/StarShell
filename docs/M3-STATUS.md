# M3 status (node/npm in the Ubuntu runtime)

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
- Only Ubuntu 24.04 (glibc 2.39) rootfs is supported; startup logs the guest runtime.