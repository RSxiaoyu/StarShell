# StarShell

HarmonyOS（API 26）原生 Vulkan 终端模拟器，内置真实 **Ubuntu 26.04.1 LTS** 用户态。终端渲染由 ArkUI + Rust + Vulkan 直接驱动 `XComponent`（`libghostty-vt` 状态机）；Linux 侧在具备 `prctl-rwx` 时以 1.0× 原生速度直跑动态与静态 ELF，在无 JIT 受限环境自动切换至优化版 QEMU TCI + 同架构 AArch64 原生库 Thunking。

![StarShell fastfetch](docs/assets/starshell-fastfetch.jpg) ![StarShell running dsh web](docs/assets/starshell-dsh.jpg)

## 双模态架构与执行路由

```mermaid
flowchart TD
    UI["ArkUI V2 外壳 (entry/src/main/ets)"] --> BR["Rust 核心: term-bridge / term-vt / term-render-vk (libghostty-vt + Vulkan 1.1)"]
    BR --> RT["C11 沙箱运行时 (procmgr / elfloader / shim)"]
    RT -->|"prctl(0x6a6974) 能力探测"| CAP{"caps.can_jit_rwx 且 !STARSHELL_FORCE_QEMU"}
    CAP -->|"有 JIT + 动态 ELF"| DYN["进程内 elfloader + 补丁 glibc 2.43 Single-Gate (1.0x 原生)"]
    CAP -->|"有 JIT + 静态 ELF"| STC["Freestanding svc #0 重写 (b stub, 1.0x 原生; 失败回退 QEMU)"]
    CAP -->|"无 JIT / 强制回落"| QEM["全局 QEMU 10.1.0 TCI + 同架构 Thunking (libc/libm/libz/libzstd/liblzma)"]
```

- **渲染与交互**：`XComponent` + Vulkan 1.1（`VK_OHOS_surface`）+ `libghostty-vt`；键盘动画零 swapchain 重建、多标签会话、双层 Termux 风格功能键栏、捏合字体缩放、OSC 52 剪贴板及 `dataTransfer` 后台保活。
- **Linux 用户态**：真实 Ubuntu 26.04.1 LTS（`resolute`，`glibc 2.43` 标签 `ohos-2.43-r9`），支持 `bash`/`apt`/`dpkg`、`.starshell_sym` 虚拟软链、16 槽模拟硬链（`st_nlink=2`）、`NETLINK_AUDIT` 虚拟化、2-fd 共享控制页 SoftPTY、单线程 `launcher`、`STARSHELL_VUID` 虚拟多用户降权、`STARSHELL_BIND_MOUNTS` 虚拟挂载及轻量 `systemctl`/`journalctl` 服务替身。
- **深入文档**：[架构说明](docs/architecture.md) · [构建手册](docs/building.md) · [ADR-001 架构决策](docs/ADR-001-linux-runtime.md) · [无 JIT 优化实测报告](docs/reviews/2026-12-01-nojit-fast-path.md)

## 真机实测性能（HUAWEI Pura X，HarmonyOS 7.0）

对比基线：HiSH 侧载 JIT 版与 HiSH 应用市场版（均配置 10 核 / 8192 MiB 内存）；数值为多次连续运行均值。

| 模式与测试项 | StarShell 实测 | 对比 / 说明 |
| --- | --- | --- |
| **有 JIT：`sysbench cpu --threads=1`** | **5,202.72** events/s（5,185–5,213） | 领先 HiSH 侧载 JIT（524.79）**9.9×**、应用市场版（418.37）**12.4×** |
| **有 JIT：`sysbench cpu --threads=4`** | **16,352.28** events/s（16,281–16,428） | 领先 HiSH 侧载 JIT（1,584.59）**10.3×**、应用市场版（1,417.37）**11.5×** |
| **有 JIT：`time -p seq 1 100000`** | **0.03–0.04 s**（均值 0.037 s） | 领先 HiSH 侧载 JIT（0.26 s）**7.1×**、应用市场版（0.34 s）**9.3×** |
| **有 JIT 静态 ELF：`/usr/sbin/ldconfig`** | **0.05–0.07 s** | Freestanding `svc #0` 重写（1.0× 原生，完整重建 `ld.so.cache`） |
| **无 JIT（`STARSHELL_FORCE_QEMU=1`）：64 MiB 内存/字符串** | **10.95 ms** | 相对原版 TCI（6,195.60 ms）提速 **565.81×** |
| **无 JIT：`libzstd` 4 MiB / `liblzma` 1 MiB** | **4.36 ms** / **14.64 ms** | 同架构 AArch64 原生 Thunking（`ok=1`） |

## 快速构建

完整前置依赖与交叉编译排障见 [docs/building.md](docs/building.md)。

```pwsh
# 1. 拉取 ghostty 子模块与 rootfs 归档（SHA-256 校验）
git submodule update --init --recursive
pwsh -NoProfile -File scripts/fetch_rootfs.ps1

# 2. 构建 QEMU 10.1.0 TCI + 同架构 Thunking 运行时（Linux/WSL）
wsl -e bash -c "cd /mnt/d/Code/StarShell && OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native bash scripts/qemu-ohos/build.sh"

# 3. 构建原生库（arm64-v8a / x86_64）
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a

# 4. 打包签名 HAP（调试双 ABI 或 arm64 release）
devecocli build
pwsh -NoProfile -File scripts/build_hap_release.ps1

# 5. 安装至真机
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
```

## 许可与第三方声明

StarShell 主体以 [MIT License](LICENSE) 发布（`native/vendor/ghostty` 为 MIT）。`libqemu_aarch64.so`（7.40 MiB）为 QEMU 10.1.0 linux-user 派生构建，以 **GPL-2.0** 分发，固定源码校验、补丁链与构建脚本见 [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md)。预编译 `glibc 2.43` 为 **LGPL-2.1-or-later**。完整声明见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)、[`COPYING`](COPYING) 与 [`COPYING.LIB`](COPYING.LIB)。
