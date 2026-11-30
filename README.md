# StarShell

HarmonyOS 上的原生 Vulkan 终端，内置真实 Ubuntu 用户态。终端界面由 ArkUI + Rust + Vulkan 直接绘制，
不使用 WebView；Linux 侧运行的是 Ubuntu 26.04.1 LTS rootfs 中的真实 `bash`/`apt`/`dpkg`/`node`/`npm`。
它不是整机虚拟机：动态链接 ELF 由进程内 ELF loader 原生执行；纯静态 ELF / static-PIE，以及
**没有 `prctl-rwx` 的设备上整个 Linux 用户态**，都交给同一份 `libqemu_aarch64.so`
（QEMU 10.1.0 linux-user，TCI 解释器）运行。

> 目标设备：HarmonyOS API 26（`targetSdkVersion` / `compatibleSdkVersion` 26.0.0），arm64 真机（需 `prctl-rwx`）与 x86_64 模拟器。
> 包名 `com.starshell.app`，模块 `entry`，设备形态 phone / tablet / 2in1。

![StarShell on Pura X](docs/evidence/2026-11-29-03-tab-completion.png)

## 当前能力

以下为 Pura X 真机（API 26）验收结果：

- 默认 shell 是 rootfs 内真实 Ubuntu `bash -i`；`apt-get install -y vim` 全链路 rc=0，`vim --version`
  为 VIM 9.1；`dpkg --configure -a`、`dpkg -i`/`dpkg -r` 与 `update-alternatives` 均正常。
- 语言与工具链：`node`/`npm`、`gcc`/`cc1`、`python3` 可执行；`gcc -shared` 与 `dlopen` 用例通过。
- 静态 ELF 兜底：静态 `/usr/sbin/ldconfig` rc=0 并生成 guest `/etc/ld.so.cache`（`ldconfig -p` 列出
  80 个 guest 库，无宿主路径 / `ld-musl` 泄漏）；纯静态 Go 探针（16 goroutine × 50 轮 + 信号 +
  `exec`）连续 3 轮 rc=0（`GO_STRESS_DONE ok=800 errors=0`）。
- 回归基线：`e2e_journey.sh` 12/12 PASS、`compat_audit.sh` 20/20，动态主路径无回退。
- 单份 TCI 双模：有 `prctl-rwx` 时动态 ELF 走 1.0x 原生、纯静态 ELF 走 QEMU TCI；
  无 `prctl-rwx` 时自动切全局 QEMU TCI（`exec` 全部进程内、`NODE_OPTIONS=--jitless`），
  `STARSHELL_FORCE_QEMU=1` 可在有 JIT 设备上演练该链路。无 JIT 真机实测待 Pura X 重连补验。
- 首启解包期间显示「正在初始化 Linux 环境...」全屏遮罩，完成后自动拉起真 Ubuntu `bash`；
  不再有 mksh/toybox/dropbear recovery 占位 shell（相关子模块与内置 `.so` 已移除）。
- x86_64 模拟器（HarmonyOS 7.0，API 26）：真 Ubuntu `bash` 交互可用；首启遮罩 + 自动拉起
  bash、多 Tab 新建/切换已在本机模拟器验证（模拟器本体的长时间稳定性另计）。
- 终端体验：Vulkan 渲染、字体缩放（60%–135%）实时重排、OSC 52 系统剪贴板、原生 IME、多标签，
  以及后台 `dataTransfer` 长时任务保活。
- 包体：debug（双 ABI，含两套 rootfs 与 TCI 兜底库）**93,889,302 B**（约 90 MiB）；release
  （arm64-only，打包时移出 x86_64 libs 与 x86_64 rootfs）**52,484,050 B**（约 50 MiB），仍含
  `libqemu_aarch64.so`（约 6.6 MB）。

本次提交新增设置页「重置 Linux 环境」：二次确认，默认勾选保留 `/root`（`~/.ssh`、`~/.pi`、
`~/.dsh` 与用户代码都在其中）；重置会关闭全部会话、重建 rootfs 并自动拉起新的 bash 会话，
失败时自动回退旧环境。

## 分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| ArkTS 外壳 | `entry/src/main/ets/` | XComponent 挂载、原生 IME、手势、键栏、多会话与设置；不含 VT 解析 |
| Rust 核心 | `native/crates/` | `term-bridge`（N-API/会话/渲染调度）、`term-vt`（libghostty-vt 绑定）、`term-render-vk`（Vulkan）、`term-text`（整形/图集）、`term-transport`（PTY 驱动） |
| C11 运行时 | `native/c-runtime/` | `procmgr`/`elfloader`/`caps` + `shim`（路径、tty、exec、软链 sidecar） |
| guest glibc | `scripts/glibc-ohos/` | 无文件映射补丁版 glibc + syscall gate（arm64 使用） |
| 统一 QEMU 底座 | `scripts/qemu-ohos/` | 单份 `libqemu_aarch64.so`（QEMU 10.1.0 linux-user + TCI）：纯静态 ELF 兜底，无 JIT 时承载整个 guest；固定源 + 补丁链 |
| 资源 | `entry/src/main/resources/rawfile/` | rootfs 归档、补丁版 glibc、字体、locale、SSL 证书 |

## 构建

前置：DevEco Studio（API 26 SDK）、`OHOS_NDK_HOME` 指向 SDK `native` 目录、Rust stable、`zig`、
PowerShell 7。仓库不含 `hvigorw` 与签名材料，HAP 由 DevEco Studio 或完整 hvigor 环境构建。

```pwsh
# 1. 取 vendor 源码（仅 ghostty 子模块，commit 由 gitlink 钉死）
git submodule update --init --recursive

# 2. 取 rootfs 资产（SHA-256 钉死；默认 arm64 真机 + x86_64 模拟器都取）
pwsh -NoProfile -File scripts/fetch_rootfs.ps1

# 3. 构建静态 ELF 兜底库（Linux/WSL + OHOS Linux SDK NDK；首次会构建静态依赖）
export OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native
./scripts/qemu-ohos/build.sh        # -> scripts/qemu-ohos/build/libqemu_aarch64.so

# 4. 编译原生库（OHOS shim、procmgr/elfloader、Rust cdylib、arm64/x86_64 guest glibc shim；
#    arm64 自动打包兜底库，x86_64 为模拟器构建原生库）
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a
pwsh -NoProfile -File scripts/build_native.ps1 -Arch x86_64
#    不含兜底库的构建用 -SkipQemuStatic，静态 ELF 会以明确错误降级

# 5a. 调试构建（双 ABI）：devecocli build
# 5b. release HAP（arm64-only，自动 park x86_64 libs 后 clean build）：
pwsh -NoProfile -File scripts/build_hap_release.ps1
```

vendor 本地改动约定见 `docs/vendor-patches/`（当前 vendor 树与钉死的上游 commit 一致，没有本地 patch），
重出与校验方法见 [`docs/vendor-patches/README.md`](docs/vendor-patches/README.md)。

## 运行时边界

- **版本基线**：仅支持 Ubuntu 26.04.1 LTS（resolute，glibc 2.43）rootfs（`ubuntu-26.04-r3`）。arm64
  使用补丁版 glibc 2.43 gate（`ohos-2.43-r7` + `libfs_shim_glibc.so`），x86_64 模拟器使用 rootfs
  自带 glibc。
- **两条执行路径**：动态链接 ELF 走进程内 `elfloader` + gate 的 1.0x 原生路径；纯静态 ELF / static-PIE
  走 `libqemu_aarch64.so`（QEMU 10.1.0 linux-user，用户态、单进程，不是整机模拟）。静态路径的路径
  映射、`.starshell_sym` sidecar 与伪 root 语义与 gate 对齐。
- **静态兜底边界**：TCG 翻译执行，明显慢于原生；静态程序 `execve` 动态程序时由 fork 子进程交回
  原生 loader（pid 会变化）；同一进程二次进入模拟器会被明确拒绝。
- **无 JIT 回落**：`can_jit_rwx == false` 时整套 guest 改由同一份 `libqemu_aarch64.so`（TCI）
  运行 `/usr/bin/bash`，`execve` 全部在 QEMU 内 `loader_exec`，不注入 `glibc-ohos`/
  `LD_PRELOAD`，导出 `NODE_OPTIONS=--jitless`；socketpair SoftPTY 的 termios/winsize 由 QEMU
  侧 ioctl 仿真承担。
- **不是进程隔离**：guest 是 app 进程的 fork 副本，`exec` 由进程内 loader 换镜像；
  `/data /proc /sys /dev /storage` 等直通，seccomp 仅拦截 `statx`。
- **伪 root**：uid/gid 伪装为 0，但与内核语义不一致；无前台进程组与多用户语义。
- **权限与后台**：声明 `ohos.permission.INTERNET` 与 `ohos.permission.KEEP_BACKGROUND_RUNNING`，
  并使用后台 `dataTransfer` 长时任务保活；apt 走 HTTPS。
- **x86_64 模拟器**：使用 amd64 Ubuntu rootfs 与 rootfs 自带 glibc（无补丁 gate）；额外加载
  x86_64 版 `libfs_shim_glibc.so` 做路径/sidecar 重定向。为让 stock ld.so 找到库，文件级软链在
  解包时物化为 hardlink/copy，目录级软链（merged-/usr 的 `/bin`、`/lib`）仍用 `.starshell_sym`
  sidecar，由该 shim 解析。
- **组成**：`native/vendor/ghostty`（最后一个、也是唯一的 vendor 子模块，commit 由 gitlink 钉死）
  与 `scripts/qemu-ohos/` 的固定源 + 补丁链。
- 应用市场合规材料（apt / 网络 / 动态加载说明、隐私）尚未完成。

## 文档

- [`architecture_spec.md`](architecture_spec.md)：早期 v0.1 工程规格基线（部分里程碑与边界已被实现超越）
- [`docs/ADR-001-linux-runtime.md`](docs/ADR-001-linux-runtime.md)：Linux 运行时路线决策，含 2026-11-27 / 11-30 边界更新
- [`docs/M1-STATUS.md`](docs/M1-STATUS.md)、[`docs/M3-STATUS.md`](docs/M3-STATUS.md)：里程碑状态（历史基线）
- [`docs/PERF-NOTES.md`](docs/PERF-NOTES.md)、[`docs/IME-ATTACH-NOTES.md`](docs/IME-ATTACH-NOTES.md)：性能与 IME 记录
- [`docs/reviews/`](docs/reviews/README.md)：架构审查索引
- [`docs/vendor-patches/`](docs/vendor-patches/README.md)：vendor 改动约定（当前只有 ghostty，且无本地 patch）
- [`docs/evidence/`](docs/evidence/)：真机验收证据（截图与日志摘录）
- [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md)：静态 ELF 兜底库的固定源、补丁链、构建与许可说明

## 许可

本项目以 [MIT License](LICENSE) 发布。`native/vendor/` 只剩 ghostty（MIT）；mksh ISC、
toybox 0BSD、dropbear MIT 源码已随后续的 recovery 路径移除一并删除，不再随仓库分发。

`libqemu_aarch64.so` 是 QEMU 10.1.0 linux-user 的派生构建，以 **GPL-2.0** 分发。其固定的上游
tarball（SHA-256 校验）、完整补丁链与构建脚本见 [`scripts/qemu-ohos/`](scripts/qemu-ohos/README.md)，
可据此重建对应源码；该库在 HAP 内以独立 `.so` 动态加载，与 MIT 协议的主项目代码保持边界。分发
包含该 `.so` 的 HAP 时需同时满足 GPL-2.0 的源码提供义务。