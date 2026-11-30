# Pure-static ELF fallback acceptance assets

StarShell runs dynamically linked guest binaries through its native in-process
loader (1.0x).  Pure static ELFs (no `PT_INTERP`) are dispatched to
`libqemu_aarch64.so` (QEMU 10.1.0 linux-user); see
`scripts/qemu-ohos/README.md` and `docs/ADR-001-linux-runtime.md`.

Nothing in this directory is shipped in the HAP.  These are reproducible
probes and the acceptance checklist used on real hardware.

## Contents

| Path | Purpose |
| --- | --- |
| `go/` | Pure-Go (`CGO_ENABLED=0`) static ARM64 probe: 16 goroutines x 50 iterations of `/etc/os-release` reads, `/tmp` file round-trips, procfs reads, then SIGTERM/SIGINT self-delivery, plus `exec` mode that execve()s the dynamic `/usr/bin/true` (native-loader handoff), `sig`, `repo` and `pidinfo` helpers. |
| `dynamic/pstest.c` | Dynamically linked glibc probe for the `posix_spawn` path: spawns the static `/usr/sbin/ldconfig` (and `posix_spawnp`), plus a dynamic `/bin/echo` control, and checks `waitpid` status. Catches the SIGABRT-rwlock deadlock a `signal()`-based reset would cause inside a spawn child. |
| `fs/fs-test.c` | Static ARM64 probe for the sysroot/sidecar filesystem semantics (67 assertions): lstat/stat/statx/readlink/getdents/symlink/unlink/rename/mkdir/faccessat/fchmodat2/utimensat, including dirfd-relative forms. |
| `fs/stage-sysroot.sh` | Builds a minimal staged sysroot (top-level `.starshell_sym` links) for the fs probe. |
| `fs/run-fs-test.sh` | Runs the fs probe against the staged sysroot with a host build of the patched QEMU. |
| `starcheck.sh` | Acceptance checklist executed inside the guest session on the device. |

## Local (x86_64 host, aarch64 guest) probes

Build the host `qemu-aarch64` from the patched source tree (see
`scripts/qemu-ohos/build.sh`; `--enable-starshell-libqemu` not needed for the
host build) and then:

```bash
# filesystem/sidecar semantics
bash tests/static-elf/fs/stage-sysroot.sh
bash tests/static-elf/fs/run-fs-test.sh        # expects: 67 passed, 0 failed

# Go probe (static ELF -> QEMU)
pwsh -File tests/static-elf/go/build.ps1
qemu-aarch64 -L <staged-ubuntu-arm64-rootfs> /usr/local/bin/staticgate-go
```

## Device acceptance

1. Build `scripts/qemu-ohos/build/libqemu_aarch64.so` and the HAP
   (`scripts/build_native.ps1 -Arch arm64-v8a` + `devecocli build`).
2. Temporarily add a device self-test hook (not committed): an
   `EntryAbility.maybeRunStaticSelftest()` that copies
   `tests/static-elf/starcheck.sh` + the built `staticgate-go` into the staged
   sysroot (`<sysroot>/usr/local/bin/`) and runs
   `<sysroot>/usr/bin/bash <sysroot>/usr/local/bin/starcheck.sh` in a detached
   child, streaming output to `<filesDir>/static-selftest.log`.
3. `hdc uninstall com.starshell.app`, install the HAP, launch it and wait for
   `SELFTEST_END`; read the log with
   `hdc file recv .../files/static-selftest.log`.
4. Also run the spawn regression inside the guest: `/tmp/pstest` (built from
   `dynamic/pstest.c`, transferred via the device harness) must print
   `PSTEST_OK`; a `signal()`-based reset deadlocks in the `posix_spawn` child.
5. Expected (Pura X, 2026-11-30): static `ldconfig` rc=0 with a guest
   `/etc/ld.so.cache` and zero `ld-musl`/host-path leaks; `apt-get install -y
   vim` rc=0; three consecutive Go stress rounds rc=0; three `exec` handoffs
   rc=0; `e2e_journey.sh` 12/12.
6. Remove the hook and rebuild the HAP for delivery.