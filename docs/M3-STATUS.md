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

## Remaining blocker for `npm`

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
