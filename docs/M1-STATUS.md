# M1 状态：真发行版用户态 + 自建 patched glibc 已在真机跑通（2026-11-26）

## 已完成
- P0-1 可重建：`scripts/build_native.ps1`（shim/loader/procmgr/term-bridge）+ `scripts/glibc-ohos/build.sh`（patched glibc 2.39）。
- **patched glibc 从源码重建**（WSL + aarch64-linux-gnu-gcc）：`scripts/glibc-ohos/apply_patches.py` 自动打入三个补丁：
  1. `elf/dl-map-segments.h`：可执行段改为匿名映射 + pread64 填充 + JIT prctl(0x6a6974) 包住 mprotect（沙箱拒绝文件映射 PROT_EXEC）；
  2. `clone-internal.c`/`spawni.c`：禁用 clone3（沙箱 seccomp SIGSYS），强制 clone 回退；
  3. `rseq-internal.h`：跳过 rseq 注册。
  产物 strip 后与云端版本尺寸接近（libc 1.59MB / ld.so 203KB），导出符号 3046 vs 3048（缺 2 个 GLIBC_PRIVATE 的 nscd 符号）。
- rootfs：Ubuntu Base 24.04.3 arm64 首启原生解包（2559 files / 654 dirs / 194 links 中 93 条物化）；HAP 63MB。
- 真机验收（Pura X / HOS 7.0.0.111，重建 glibc 生效）：
  - `bash --version` → 5.2.21(1)-release
  - `dpkg --version` → 1.22.6 (arm64)
  - `perl -v` → 5.38.2 aarch64-linux-gnu-thread-multi
  - 全部 elfloader + 自建 glibc 原生执行（无 qemu）。

## 当前阻塞（下一步 P0-5）
- `perl -e 'use threads'` 失败：`Can't Locate threads.pm ... /usr/lib/aarch64-linux-gnu/perl/5.38` —— 不是 clone3 问题，而是 **虚拟根缺失**：guest 的 `/usr/lib/...` 仍指向宿主。线程/现代 Perl 模块需要 rootfs 路径映射。
- 因此 P0-5（fs_shim 虚拟根 + 软链全入口）是解锁 apt/perl modules/node 的关键。

## 开发期便利设施（M1 收口时移除）
- `rawfile/debug/probe.txt`：每次启动 4s 后把内容注入终端，用于真机验收。
- EntryAbility 的 `.glibc-build` tag 机制：glibc 重新构建后需 bump `GLIBC_BUILD_TAG` 才会替换设备上的旧库。

## 下一步顺序
P0-5（虚拟根 + 软链全入口）→ P0-4/P0-6（exec/PATH）→ P0-7（tty/SIGWINCH）→ 真 `apt-get update/install` → M3 node/npm。
