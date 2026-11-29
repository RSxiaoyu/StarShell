# StarShell

HarmonyOS 上的原生 Vulkan 终端 + 真实 Ubuntu 运行时。不是模拟器、不是 WebView、不是 QEMU：
终端界面由 ArkUI + Rust + Vulkan 直接绘制，Linux 用户态是 Ubuntu 26.04.1 LTS rootfs 里的
真实 `bash`/`apt`/`dpkg`/`node`/`npm`，以 `fork` + 进程内 ELF loader 执行。

> 目标设备：HarmonyOS API 26（`targetSdkVersion` / `compatibleSdkVersion` 26.0.0），arm64 真机（需 `prctl-rwx`）与 x86_64 模拟器。
> 包名 `com.starshell.app`，模块 `entry`，设备形态 phone / tablet / 2in1。

![StarShell on Pura X](docs/evidence/2026-11-29-03-tab-completion.png)

## 当前状态

- M1（渲染闭环）、M2（apt/dpkg 包管理）、M3（node/npm）均已真机验收；默认交互 shell 是 rootfs 中的
  真实 Ubuntu `bash -i`，`apt-get install` 直接可用。
- 2026-11-29 已修复（详见 `docs/reviews/architecture_review_2026-11-29.md` 第 8 节）：GPU 生命周期并发、
  UI 线程无界阻塞、渲染线程 panic 停摆、字形缓存回归、首启 recovery 会话不升级、rootfs 失败无提示。
- 2026-11-29 夜单轮真机回归（Pura X）：`Smoke: PASS`；OSC 52 写入链路通过（系统剪贴板实收
  `osc52-test`）；后台 `dataTransfer` 长时任务申请/释放与系统通知均正常；`compat_audit.sh` 当前
  **15/20** —— 5 项失败全部是 `python3.14` / `gcc-15` 这类 **ET_EXEC** 在 elfloader 用
  `MAP_FIXED_NOREPLACE` 映射时撞上 fork 继承的 app 低地址映射（`EEXIST`）；同轮 `apt-get update`
  4 分钟未返回，`pi` / `dsh` / `node-pty` 检查因此未执行。elfloader 已加入“清理继承区间后重试”
  的回退，但受单轮部署限制尚未上机复验。
- 仍在收敛：真增量帧 / 拆锁、recovery 内置二进制的可复现重建；真机回归还缺
  ET_EXEC/audit 20/20 复验、apt 网络诊断、IME 提交、大段粘贴压测、旋转/分屏 resize、
  x86_64 模拟器整链路（物理键盘需真实蓝牙/USB 键盘验证）。
- 本仓库不包含 release 签名材料（`.sign/` 已从 git 移出）；`devecocli build --build-mode release`
  可产出 `buildMode=release` 的 HAP（本地仍用调试证书签名）。`scripts/build_hap_release.ps1`
  会把 x86_64 libs 临时移出后打包，得到 arm64-only 的 release HAP（约 43.6 MiB，debug 构建仍保留双 ABI）。
- 字体：仅随包 JetBrains Mono Regular；bold/italic 统一映射到 Regular 面（请求 BOLD 会让
  cosmic-text 在带 `/system/fonts` 的设备上回退到比例字体，破坏等宽网格）。

## 分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| ArkTS 外壳 | `entry/src/main/ets/` | XComponent 挂载、原生 IME、手势、键栏、多会话与设置；不含 VT 解析 |
| Rust 核心 | `native/crates/` | `term-bridge`（N-API/会话/渲染调度）、`term-vt`（libghostty-vt 绑定）、`term-render-vk`（Vulkan）、`term-text`（整形/图集）、`term-transport`（PTY 驱动） |
| C11 运行时 | `native/c-runtime/` | `procmgr`/`elfloader`/`caps` + `shim`（路径、tty、exec、软链 sidecar） |
| guest glibc | `scripts/glibc-ohos/` | 无文件映射补丁版 glibc + syscall gate（arm64 使用） |
| 资源 | `entry/src/main/resources/rawfile/` | rootfs 归档、补丁版 glibc、字体、locale、SSL 证书 |

## 构建

前置：DevEco Studio（API 26 SDK）、`OHOS_NDK_HOME` 指向 SDK `native` 目录、Rust stable、`zig`、PowerShell 7。
本仓库**不含** `hvigorw` 与签名材料，HAP 由 DevEco Studio 或完整 hvigor 环境构建。

```pwsh
# 1. 取 vendor 源码（4 个 submodule，commit 由 gitlink 钉死）
git submodule update --init --recursive

# 2. 取 rootfs 资产（上游 SHA-256 钉死；arm64 真机 / x86_64 模拟器）
pwsh -NoProfile -File scripts/fetch_rootfs.ps1 -Arch arm64

# 3. 编译原生库（OHOS shim + Rust cdylib + glibc guest shim）
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a

# 4a. 开发/调试（双 ABI，供模拟器）：devecocli build（debug）或 DevEco Studio Build Hap(s)
# 4b. 发布包（arm64-only，自动 park x86_64 libs 后 clean build）：
pwsh -NoProfile -File scripts/build_hap_release.ps1
```

vendor 本地改动以 `docs/vendor-patches/` 中的 patch 记录（当前只有 dropbear 有改动），
重出与校验方法见 [`docs/vendor-patches/README.md`](docs/vendor-patches/README.md)。

## 运行时边界（必须如实理解）

- **版本基线**：仅支持 Ubuntu 26.04.1 LTS（resolute，glibc 2.43）rootfs。arm64 使用补丁版
  `glibc 2.43`（`ohos-2.43-r6`），x86_64 模拟器直接使用 rootfs 自带 glibc。
- **无 QEMU / 无 JIT 兜底**：没有 `prctl-rwx` 的设备不能运行 guest Linux，只能回退 recovery shell。
- **不是进程隔离**：guest 是 app 进程的 fork 副本，`exec` 由进程内 elfloader 换镜像实现；
  `/data /proc /sys /dev /storage` 等直通，seccomp 仅拦截 `statx`。
- **只支持动态链接的 glibc 程序**：静态二进制、musl、Go 程序不保证可运行；raw syscall 可绕过路径 gate。
- **伪 root**：uid/gid 伪装为 0，但与内核语义不一致；无前台进程组/多用户语义。
- **网络**：仅声明 `ohos.permission.INTERNET`；apt 走 HTTPS，`kill(-1)`/网络权限收敛尚未做。
- 应用市场合规材料（apt/网络/动态加载说明、隐私）尚未完成。

## 文档

- [`architecture_spec.md`](architecture_spec.md)：工程规格与里程碑验收（含 2026-11-28 运行时边界更新）
- [`docs/ADR-001-linux-runtime.md`](docs/ADR-001-linux-runtime.md)：Linux 运行时路线决策（已接受）
- [`docs/M1-STATUS.md`](docs/M1-STATUS.md)、[`docs/M3-STATUS.md`](docs/M3-STATUS.md)：里程碑状态与踩坑记录（历史基线）
- [`docs/PERF-NOTES.md`](docs/PERF-NOTES.md)、[`docs/IME-ATTACH-NOTES.md`](docs/IME-ATTACH-NOTES.md)：性能与 IME 备注
- [`docs/reviews/`](docs/reviews/README.md)：三轮架构审查索引（11-26 开放审查、11-27 五维审查、11-29 风险清单）
- `docs/vendor-patches/`：vendor 本地改动的可还原 patch 与重出/校验方法

## 许可

本项目以 [MIT License](LICENSE) 发布。`native/vendor/` 下第三方源码保留其各自许可证
（ghostty MIT、mksh ISC、toybox 0BSD、dropbear MIT）。
