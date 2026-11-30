# StarShell

HarmonyOS 上的原生 Vulkan 终端，内置真实 Ubuntu 26.04.1 LTS 用户态。终端由 ArkUI + Rust + Vulkan
直接绘制，Linux 侧运行发行版自带的 `bash`/`apt`/`dpkg`/`node`/`npm`；动态链接 ELF 以 1.0x 原生
速度执行，纯静态 ELF 与缺少 JIT 的设备由单份 QEMU TCI 运行时承接。

> 目标平台：HarmonyOS API 26（`targetSdkVersion` / `compatibleSdkVersion` 26.0.0），arm64 真机
> 与 x86_64 模拟器。包名 `com.starshell.app`，模块 `entry`，设备形态 phone / tablet / 2in1。

![StarShell on Pura X](docs/evidence/2026-11-29-03-tab-completion.png)

## 特性

- **终端渲染与交互**：`XComponent` + Vulkan 原生渲染，`libghostty-vt` 终端状态机；原生 IME，终端
  视图与功能键栏随输入法动画同步上移；多标签、常驻双层 Termux 风格功能键栏（修饰键/导航/方向键/F1–F12/
  INS/DEL/IME 开关）、捏合字体缩放实时重排、OSC 52 剪贴板，以及后台 `dataTransfer` 长时任务保活。
- **Linux 用户态**：Ubuntu 26.04.1 LTS rootfs 中的真实 `bash`，`apt`/`dpkg`/`update-alternatives`
  与 `node`/`npm`/`gcc`/`python3` 可用；进程内 loader + patched glibc Single-Gate 负责路径、
  软链 sidecar 与伪 root 语义。
- **双模运行时**：单份 `libqemu_aarch64.so`（QEMU 10.1.0 linux-user + TCI 解释器）；设备具备
  `prctl-rwx` 时动态 ELF 走 1.0x 原生、纯静态 ELF 交给 QEMU；设备缺少 `prctl-rwx` 时整个
  guest 在 QEMU 内运行并导出 `NODE_OPTIONS=--jitless`；`STARSHELL_FORCE_QEMU=1` 用于链路演练。
- **环境管理**：设置页「重置 Linux 环境」支持保留 `/root` 个人目录；首启解包显示初始化遮罩并
  自动拉起 `bash`；`e2e_journey.sh` 与 `compat_audit.sh` 随包提供回归用例。

## 性能实测

HUAWEI Pura X（HarmonyOS 7.0，API 26），`sysbench 1.0.20`，二次热跑（括号内为 StarShell 相对竞品的倍数）：

| 基准 | StarShell | HiSH 侧载 JIT | HiSH 应用市场 |
| --- | --- | --- | --- |
| `sysbench cpu --threads=1` | **5,214.38** events/s | 513.07（10.2×） | 354.44（14.7×） |
| `sysbench cpu --threads=4` | **16,543.22** events/s | — | 422.45（39.2×） |
| `time -p seq 1 100000` | **0.04 s** | — | 3.07 s（76.8×） |

## 架构

| 层 | 位置 | 职责 |
| --- | --- | --- |
| ArkTS 外壳 | `entry/src/main/ets/` | XComponent 挂载、原生 IME、手势、键栏、多会话与设置 |
| Rust 核心 | `native/crates/` | `term-bridge`（N-API/会话/渲染调度）、`term-vt`、`term-render-vk`、`term-text`、`term-transport` |
| C11 运行时 | `native/c-runtime/` | `procmgr`、`elfloader`、`caps` 与 `shim`（路径、tty、exec、软链 sidecar） |
| guest glibc gate | `scripts/glibc-ohos/` | 无文件映射补丁版 glibc + syscall gate（arm64 原生路径） |
| QEMU TCI 底座 | `scripts/qemu-ohos/` | 单份 `libqemu_aarch64.so`：QEMU 10.1.0 linux-user + TCI 解释器 |
| 资源 | `entry/src/main/resources/rawfile/` | rootfs 归档、guest glibc shim、字体、locale、SSL 证书 |

## 构建

前置：DevEco Studio（API 26）、`OHOS_NDK_HOME`、Rust stable、`zig`、PowerShell 7。

```pwsh
# 1. vendor 源码（ghostty，commit 由 gitlink 钉死）
git submodule update --init --recursive

# 2. rootfs 资产（SHA-256 钉死，arm64 与 x86_64）
pwsh -NoProfile -File scripts/fetch_rootfs.ps1

# 3. QEMU TCI 底座（Linux/WSL 构建机 + OHOS Linux SDK NDK）
export OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native
./scripts/qemu-ohos/build.sh        # -> scripts/qemu-ohos/build/libqemu_aarch64.so

# 4. 原生库
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a
pwsh -NoProfile -File scripts/build_native.ps1 -Arch x86_64

# 5. HAP：调试（双 ABI）或 release（arm64-only）
devecocli build
pwsh -NoProfile -File scripts/build_hap_release.ps1
```

## 许可

本项目以 [MIT License](LICENSE) 发布；`native/vendor/ghostty` 为 MIT。`libqemu_aarch64.so` 为
QEMU 10.1.0 linux-user 派生构建，以 **GPL-2.0** 分发，固定 tarball（SHA-256 校验）、完整补丁链
与构建脚本见 [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md)。

第三方组件（ghostty MIT、QEMU GPL-2.0、预编译 GNU glibc LGPL-2.1+、JetBrains Mono OFL-1.1、
Mozilla CA 证书包 MPL-2.0）的版权归属、完整许可文本与源码获取方式见
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)；GPL-2.0 与 LGPL-2.1 全文分别见
[`COPYING`](COPYING) 与 [`COPYING.LIB`](COPYING.LIB)。