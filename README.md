[English](README.md) | [简体中文](README_zh-CN.md)

# StarShell

Native Vulkan terminal emulator for **HarmonyOS (API 26)** with a real **Ubuntu 26.04.1 LTS** userland. ArkUI + Rust + Vulkan render directly to `XComponent` (`libghostty-vt` state machine), while guest Linux binaries execute at 1.0× native speed when `prctl-rwx` is available, or transparently through an optimized QEMU TCI + same-arch AArch64 thunking runtime when JIT is restricted.

![StarShell on Pura X](docs/evidence/2026-11-29-03-tab-completion.png)

## Architecture & Execution Routing

```mermaid
flowchart TD
    UI["ArkUI V2 Shell (entry/src/main/ets)"] --> BR["Rust Core: term-bridge / term-vt / term-render-vk (libghostty-vt + Vulkan 1.1)"]
    BR --> RT["C11 Sandbox Runtime (procmgr / elfloader / shim)"]
    RT -->|"prctl(0x6a6974) probe"| CAP{"caps.can_jit_rwx and !STARSHELL_FORCE_QEMU"}
    CAP -->|"Yes + Dynamic ELF"| DYN["In-process elfloader + patched glibc 2.43 Single-Gate (1.0x native)"]
    CAP -->|"Yes + Static ELF"| STC["Freestanding svc #0 rewrite (b stub, 1.0x native; QEMU fallback on fail)"]
    CAP -->|"No / Forced No-JIT"| QEM["Global QEMU 10.1.0 TCI + AArch64 Thunking (libc/libm/libz/libzstd/liblzma)"]
```

- **Rendering & UX**: `XComponent` + Vulkan 1.1 (`VK_OHOS_surface`) + `libghostty-vt`; zero-swapchain-resize keyboard animation, multi-tab sessions, Termux-style dual-row function bar, pinch-to-zoom, OSC 52 clipboard, and `dataTransfer` background keepalive.
- **Linux Userland**: Real Ubuntu 26.04.1 LTS (`resolute`, `glibc 2.43` tag `ohos-2.43-r9`) with `bash`, `apt`, `dpkg`, `.starshell_sym` virtual symlinks, 16-slot emulated hardlinks (`st_nlink=2`), `NETLINK_AUDIT` virtualization, and SoftPTY.
- **Docs**: [Architecture](docs/architecture.md) · [Building](docs/building.md) · [ADR-001](docs/ADR-001-linux-runtime.md) · [No-JIT Benchmark Report](docs/reviews/2026-12-01-nojit-fast-path.md)

## Real-Device Benchmarks (HUAWEI Pura X, HarmonyOS 7.0)

| Mode & Workload | Result | Comparison / Notes |
| --- | --- | --- |
| **JIT: `sysbench cpu --threads=1`** | **5,214.38** events/s | 10.2× vs HiSH sideload JIT; 14.7× vs HiSH store |
| **JIT: `sysbench cpu --threads=4`** | **16,543.22** events/s | 39.2× vs HiSH store |
| **JIT: `time -p seq 1 100000`** | **0.04 s** | 76.8× vs HiSH store |
| **JIT Static: `/usr/sbin/ldconfig`** | **69 ms** (`rc=0`) | Freestanding `svc #0` rewrite (1.0× native) |
| **No-JIT (`STARSHELL_FORCE_QEMU=1`): 64 MiB mem/str** | **10.95 ms** | **565.81×** vs stock TCI (6,195.60 ms) |
| **No-JIT: `libzstd` 4 MiB / `liblzma` 1 MiB** | **4.36 ms** / **14.64 ms** | Same-arch AArch64 native thunking (`ok=1`) |

## Quick Build

See [docs/building.md](docs/building.md) for prerequisites (`DevEco Studio`, `OHOS_NDK_HOME`, `OHOS_LINUX_NDK`, Rust, `zig`, WSL2) and troubleshooting.

```pwsh
# 1. Submodule (ghostty) & rootfs archives (SHA-256 pinned)
git submodule update --init --recursive
pwsh -NoProfile -File scripts/fetch_rootfs.ps1

# 2. QEMU 10.1.0 TCI + AArch64 thunking runtime (in Linux/WSL)
wsl -e bash -c "cd /mnt/d/Code/StarShell && OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native bash scripts/qemu-ohos/build.sh"

# 3. Native libraries (arm64-v8a / x86_64)
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a

# 4. Build & sign HAP (debug or arm64-only release)
devecocli build
pwsh -NoProfile -File scripts/build_hap_release.ps1

# 5. Deploy to device
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
```

## License & Third-Party Notices

StarShell is licensed under the [MIT License](LICENSE) (`native/vendor/ghostty` is MIT). `libqemu_aarch64.so` (7.40 MiB) is a **GPL-2.0** derivative of QEMU 10.1.0 linux-user; its pinned tarballs, patches, and build script live in [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md). Prebuilt `glibc 2.43` is **LGPL-2.1-or-later**. Full notices and source pointers are in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), [`COPYING`](COPYING), and [`COPYING.LIB`](COPYING.LIB).
