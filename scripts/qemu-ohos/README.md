# QEMU user-mode static-ELF fallback (`libqemu_aarch64.so`)

StarShell runs *dynamically linked* guest ELFs through its in-process loader +
patched glibc gate (the 1.0x native path).  A single dlopen()-able copy of
**QEMU 10.1.0 linux-user**, built here with the **TCI interpreter**
(`--enable-tcg-interpreter`, no JIT/exec-memory requirement), covers both
remaining cases:

* guest programs that are statically linked (no `PT_INTERP`) and cannot use
the gate, dispatched from the already-forked guest child;
* devices without `prctl-rwx`, where the whole guest (starting with
`/usr/bin/bash`) runs under the same library in global mode.

This directory contains everything needed to rebuild that library
reproducibly; the resulting `.so` is a build artifact and is not committed.

## Quick start

```bash
# Linux x86_64 build host (WSL works); OHOS Linux SDK NDK required:
export OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native   # has llvm/ + sysroot/
./scripts/qemu-ohos/build.sh            # first run downloads + builds deps
./scripts/qemu-ohos/build.sh --clean    # wipe cache and rebuild
```

Output: `scripts/qemu-ohos/build/libqemu_aarch64.so` (~7.40 MiB stripped; TCI + AArch64 thunking).
`scripts/build_native.ps1 -Arch arm64-v8a` copies it into
`entry/libs/arm64-v8a/` for HAP packaging; pass `-QemuStaticLib <path>` for a
prebuilt library or `-SkipQemuStatic` to build a HAP without the fallback.

## Pinned sources (SHA-256 verified on every build)

| Source | Version | SHA-256 |
| --- | --- | --- |
| qemu | 10.1.0 | `e0517349b50ca73ebec2fa85b06050d5c463ca65c738833bd8fc1f15f180be51` |
| glib | 2.82.0 | `f4c82ada51366bddace49d7ba54b33b4e4d6067afa3008e4847f41cb9b5c38d3` |
| libffi | 3.4.6 | `b0dea9df23c863a7a50e825440f3ebffabd65df1497108e5d437747843895a4e` |
| pcre2 | 10.44 | `86b9cb0aa3bcb7994faa88018292bc704cdbb708e785f7c74352ff6ea7d3175b` |
| zlib | 1.3.1 | `9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23` |
| xz (liblzma) | 5.6.3 | `b1d45295d3f71f25a4c9101bd7c8d16cb56348bbef3bbc738da0351e17c73317` |
| zstd (libzstd) | 1.5.6 | `8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1` |

All seven dependencies are linked **statically** into the library (`zlib` fetched from GitHub releases), so the only
`DT_NEEDED` entry is the OHOS system `libc.so`.  All static archives are built with
`-O3 -fPIC` (`b_staticpic=true`), which meson requires when static archives are
linked into a shared library.

## Patch chain

1. `patches/upstream/*.patch` — the community OHOS user-mode port of QEMU
   (vroot path relocation, OHOS JIT `prctl`, fake-root credentials, OHOS
   build fixes), derived from the GPL-2.0 `hackeris/qemu`
   `termony-qemu-10-vroot` branch.  These are applied first, in order.
2. `patches/0001-starshell-sysroot-emulator.patch` — StarShell's sysroot & syscall delta:
   * `util/path.c` + `include/qemu/path.h`: `STARSHELL_SYSROOT` path mapping
     with the same semantics as `scripts/glibc-ohos/starshell_gate.c`
     (merged-`/usr` fold, passthrough namespaces, `.starshell_sym` sidecar
     resolution and virtual-symlink synthesis);
   * `linux-user/syscall.c`: sidecar-aware stat/readlink/getdents/symlink/
     unlink/rename/mkdir/faccessat/chmod/utimes, virtual credentials and
     umask, openat2/close_range fallbacks, 16-slot emulated hardlink (`st_nlink=2`)
     and `NETLINK_AUDIT` socketpair virtualization;
   * `crypto/random-platform.c`: `getrandom()` probe and `EBADF` reopen fallback
     for `/dev/urandom` after in-process `execve()` fd cleanup;
   * `linux-user/main.c`, `linux-user/syscall.c`: `-L` activation and
     `execve()` virtualization (`tb_flush` + `starshell_signal_reset_after_exec()`);
   * `linux-user/syscall.c`: `tty_ioctl` host-op emulation for SoftPTY;
   * `meson.build`, `meson_options.txt`, `linux-user/starshell_entry.c`,
     `linux-user/starshell.map`: build `libqemu_aarch64.so` (`--enable-starshell-libqemu`).
3. `patches/0002-starshell-tci-fast-helper.patch` — `tcg/tci.c` computed goto
   dispatch (`tci_dispatch[256]`) and direct AArch64 AAPCS64 helper call fast path
   (bypassing `libffi` `ffi_call()` for 0–6 integer/pointer arguments).
4. `patches/0003-starshell-aarch64-thunking.patch` — `linux-user/starshell_thunk.c/h`,
   `mmap.c`, `translate-a64.c`: intercept `PROT_EXEC` mappings of `libc.so.6`
   (including `STT_GNU_IFUNC` resolvers), `libm.so.6`, `libz.so.1`, `liblzma.so.5`,
   and `libzstd.so.1` via `HLT #0x53xx`/`#0x54xx`, forwarding to host native AArch64
   implementations with `g2h()` translation and strict `NULL`-allocator checks.

## Build environment notes

* Use the **Linux** OHOS SDK NDK, not the Windows one.
* `--extra-cflags='-D__user= -D_LINUX_SYSINFO_H'` works around unsanitised
  kernel headers (`linux/capability.h` uses `__user`) and the duplicate
  `struct sysinfo` definition between musl's `sys/sysinfo.h` and
  `linux/sysinfo.h`.
* `--disable-vhost-user` is required because the libvhost-user subproject
  conflicts with the OHOS `linux/virtio_ring.h` headers.
* `--enable-tcg-interpreter` is required: `procmgr` falls back to global QEMU
  mode when `caps.can_jit_rwx` is false and `STARSHELL_FORCE_QEMU=1` forces
  the same path on JIT-capable devices.
* Only `ninja libqemu_aarch64.so` is built (not the unrelated tests).

## Runtime integration

`native/c-runtime/elfloader/elfloader.c` dispatches the static branch to
`native/c-runtime/elfloader/qemu_dispatch.c`:

* on the OHOS (musl) side the library is `dlopen()`ed **inside the already
  forked guest child** (never in the app's main process, which keeps
  `prctl(0x6a6974)` executable-mapping permission intact);
* the guest (glibc) side cannot load an OHOS-built library with its own
  linker, so the musl runtime publishes `STARSHELL_HOST_OPS`
  (`native/c-runtime/elfloader/qemu_host.h`); the guest shim switches
  `TPIDR_EL0` to the musl thread pointer, calls the published entry, and the
  emulator then runs entirely on the OHOS side of the process;
* when a static guest calls `execve()` on a dynamically linked binary the
  emulator hands control back through `ops->exec_native` to the native
  StarShell loader; in global no-JIT mode `exec_native` is NULL and qemu's own
  `loader_exec()` replaces every image in-process;
* `procmgr` (`native/c-runtime/procmgr/procmgr.c`) decides between the native
  path and global QEMU mode from `caps.can_jit_rwx` / `STARSHELL_FORCE_QEMU`,
  and skips the `glibc-ohos`/`LD_PRELOAD` injection in global mode.

## Licensing

The emulator is QEMU (GPL-2.0) plus GPL-2.0 patches; the resulting
`libqemu_aarch64.so` is therefore GPL-2.0.  This repository ships the exact
build scripts, pinned upstream sources and the complete patch chain so the
corresponding source can be rebuilt.  StarShell's own code remains MIT.