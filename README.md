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
- 2026-11-30 **纯静态 ELF 兜底（路线 A）**：动态链接程序继续走 Single-Gate 1.0x 原生路径；无 `PT_INTERP`
  的静态 ELF / static-PIE 在 fork 出的 guest 子进程内 `dlopen` `libqemu_aarch64.so`（QEMU 10.1.0
  linux-user）执行。真机（Pura X）验收：静态 `/usr/sbin/ldconfig` rc=0 且生成 guest `/etc/ld.so.cache`
  （`ldconfig -p` 列出 80 个 guest 库，零 `ld-musl`/宿主路径泄漏）；`apt-get install -y vim` rc=0（含
  `libc-bin` trigger）、`vim --version` = VIM 9.1；纯静态 Go 探针（16 goroutine × 50 轮 + 信号 +
  `exec /usr/bin/true`）连续 3 轮 rc=0（`GO_STRESS_DONE ok=800 errors=0`）；`e2e_journey.sh` 12/12
  PASS、动态 20 次 exec 595ms，动态主路径无回退。
- 2026-11-29 已修复（详见 `docs/reviews/architecture_review_2026-11-29.md` 第 8 节）：GPU 生命周期并发、
  UI 线程无界阻塞、渲染线程 panic 停摆、字形缓存回归、首启 recovery 会话不升级、rootfs 失败无提示。
- 2026-11-29 真机最终验收（Pura X，clean build）：`Smoke: PASS`；`compat_audit.sh` **20/20
  (100% PASS)**；`pi` 1.7.0 `rc=0`、`dsh` 0.2.2-rc.5 `rc=0`、`node-pty`（dsh 全局安装）
  `rc=0`。OSC 52 写入链路通过（系统剪贴板实收 `osc52-test`）；后台 `dataTransfer` 长时任务
  申请/释放与系统通知均正常。
- 同日修复**非 PIE ET_EXEC**（python3.14 / gcc-15 / cc1）在 elfloader 中的映射回归：guest
  链接基址 0x400000 与 fork 继承的 app 镜像冲突时，改为 **原子 `MAP_FIXED`** 替换（不再先
  `munmap`，避免 posix_spawn 子进程在空窗期崩溃）；loader 的 program headers、argv/envp/path
  快照与 guest argv 改用 `mmap(NULL)` 高地址分配，映射后不再调用 libc 分配器。
  `gcc -shared` 编译与 `dlopen` 用例恢复通过。
- `apt-get update` 进程本身已不挂死/无权限错误（`rc=0`，约 145s）；设备当前 VPN 代理的
  `198.18.0.0/15` fake-IP 导致所有 InRelease 拉取连接失败，apt 使用旧索引返回 0，属网络环境
  问题而非 gate 回归；非代理网络下需再验一次真实拉取。
- `vim` / `vi` 等 alternatives：shim 不再把 `update-alternatives` 当 no-op 伪造；apt 安装后
  正常生成 `/usr/bin/vim` → `/etc/alternatives/vim` 链接（真机验证 `vim 9.1` 可执行）。
  SoftPTY 下 Vim 的退格也已修复：UI 发送 DEL(0x7f) 而该会话 Vim 的 kbs 解析为 `^H`，procmgr
  现在把 DEL 归一化为 BS（真机验证 `iabc<BS>X` 得到 `abX`）。
- SoftPTY 行规程改为宿主侧 n_tty：`ICANON/ECHO/ECHOE/ICRNL/ISIG` 状态机、行缓冲与
  `VERASE/VKILL/VEOF/VINTR/VQUIT/VSUSP` 默认 c_cc（`VERASE=^?`），`ECHO=0` 绝不回显；
  VEOF 空行通过专用 event socketpair 让 guest `read` 返回一次瞬态 0（不关闭会话），
  移除了 procmgr 无条件 `0x7f→0x08` 的改写。真机交互用例覆盖退格回显/擦除、密码不回显、
  Ctrl-C/D/Z；`stty -a` 显示 `erase = ^?; rows 40; columns 120`。
- Rootfs 软链单层化：解包期所有文件/目录软链（含 merged-`/usr` 的 `/bin`、`/sbin`、`/lib`）
  统一写成 `.starshell_sym` sidecar，不再物化目录/副本；EntryAbility 不再预建 `${sysroot}/bin`
  或写 `bin/sh`，`ROOTFS_VERSION=ubuntu-26.04-r3`。真机 `test -L /bin /lib /sbin`、
  `readlink /bin=usr/bin`、`dpkg -i/-r` 全部通过，`/bin is a directory` 类错误消失。
- 对照 proot/qemu-user 补 gate：xattr 八项、`fanotify_mark`、AF_UNIX `sendto/getsockname/
  getpeername/accept` 地址重映射；`openat2` NULL→`-EFAULT`；`close_range` 关闭 fd 前触发
  vpty close hook；mount/handle/新 mount API 明确 `-EPERM/-ENOSYS`；merged 折叠改为布局感知，
  与 sidecar 单一表示共存。
- 渲染长行网格修复：glyph 列号改由 `cosmic-text` 原生 `LayoutGlyph.start`（cluster 首字节）
  推导，不再用浮点 advance 取整；连字 `===`/`->!==` 与 300 字符 ASCII run 均严格落在
  整数格。`term-text` 新增真实 `JetBrainsMono-Regular.ttf` 单测（`ligature_clusters_anchor_to_native_start`、
  `long_ascii_run_never_skips_a_cell`），真机截图 `root@localhost:~# ===` / `-> !==` 不再左移压字。
- vpty 改按底层 socketpair `(st_dev, st_ino)` 识别 master/slave，天然覆盖 `dup/dup2/dup3/F_DUPFD_CLOEXEC` 与任意高 fd；`scripts/vpty_dup_test.c` 复现 `openpty → F_DUPFD_CLOEXEC(61)
  → tcgetattr/tcsetattr/isatty` 全 0/1，且规范读被无 `SA_RESTART` 的 SIGALRM 打断时返回
  `-1/EINTR`（不再 poll 重试吞信号）。真机验证输出 `VPty_DUP ... isatty=1/0`、
  `EINTR_READ rc=-1 errno=4`。
- 渲染并发重构：`TextEngine` 与字形/图集缓存移出全局 `STATE`，由渲染线程独占；UI 只读缓存
  的 `cell_w/h/baseline`。每帧在短锁内抓取 VT 快照与每行 revision，锁外只对变更行整形；
  `term-render-vk::RowInstanceCache` 按行缓存 bg/glyph/color 实例，支持命中、局部脏行、
  atlas reset/布局变更全量失效（3 个单测）。光标改为独立叠加实例，闪烁不再触发全屏重排。
  `TabSession.driver` 改为 `Option<Box<dyn SessionDriver>>`，`raw_fd()` 收进 trait。
- 真机渲染验收：`seq 1 50000 | tail`、`===`/`-> !==`、设置页字体 60%→135% 切换均无残影/
  花屏/崩溃；`e2e_journey.sh` 全绿，最终干净 HAP `Smoke: PASS`。
- 新增 `scripts/e2e_journey.sh`（merged 软链、stty erase、dpkg configure、自建 .deb 安装/卸载）
  并随 HAP 安装到 `/usr/local/bin`；真机软链接/包管理/交互/渲染/OSC52/后台保活验收全绿。
- 运行时去包特化 / 单层化：`fs_shim_exec.c` 删除 21 项工具白名单与 dpkg 清树逻辑；procmgr
  不再每 fork 创建 apt/dpkg/npmrc/policy-rc.d/.bashrc 或注入 GIT_*/DPKG_*/CURL_*，Guest 环境
  固定为标准 Linux 路径（PATH、HOME=/root、TMPDIR=/tmp、SHELL、SSL_CERT_FILE）；gate 统一接管
  `getdents64`（隐藏 `.starshell_sym`）、`mknodat`、`inotify_add_watch`、`truncate`、
  `close_range`、`openat2`（宿主 syscall 被封闭时转为 openat）。真机（带工具链的 sysroot）
  `compat_audit` 20/20，`dpkg --configure -a`、`apt-get check`、`dpkg -i`/`dpkg -r` 均 rc=0；
  OSC 52 与后台长时任务无回退。已知限制：静态链接程序绕过 gate（静态 `ldconfig` 会看到宿主
  `/lib`、`/etc`，`ldconfig -N` 正常）；清空应用数据后基础 rootfs 不含 gcc/python3/node/git，
  需按需 apt 安装。
- 仍在收敛：recovery 内置二进制的可复现重建；真机回归还缺 IME 提交、
  大段粘贴压测、旋转/分屏 resize、x86_64 模拟器整链路（物理键盘需真实蓝牙/USB 键盘验证）。
- 本仓库不包含 release 签名材料（`.sign/` 已从 git 移出）；`devecocli build --build-mode release`
  可产出 `buildMode=release` 的 HAP（本地仍用调试证书签名）。`scripts/build_hap_release.ps1`
  会把 x86_64 libs 临时移出后打包，得到 arm64-only 的 release HAP（含 `libqemu_aarch64.so` 约 **49.96 MiB**（52,389,706 B）；
  接入静态 ELF 兜底前为 43.6 MiB，debug 双 ABI 包为 58,826,560 B）。
- 字体：仅随包 JetBrains Mono Regular；bold/italic 统一映射到 Regular 面（请求 BOLD 会让
  cosmic-text 在带 `/system/fonts` 的设备上回退到比例字体，破坏等宽网格）。

## 分层

| 层 | 位置 | 职责 |
| --- | --- | --- |
| ArkTS 外壳 | `entry/src/main/ets/` | XComponent 挂载、原生 IME、手势、键栏、多会话与设置；不含 VT 解析 |
| Rust 核心 | `native/crates/` | `term-bridge`（N-API/会话/渲染调度）、`term-vt`（libghostty-vt 绑定）、`term-render-vk`（Vulkan）、`term-text`（整形/图集）、`term-transport`（PTY 驱动） |
| C11 运行时 | `native/c-runtime/` | `procmgr`/`elfloader`/`caps` + `shim`（路径、tty、exec、软链 sidecar） |
| guest glibc | `scripts/glibc-ohos/` | 无文件映射补丁版 glibc + syscall gate（arm64 使用） |
| 静态 ELF 兜底 | `scripts/qemu-ohos/` | QEMU 10.1.0 linux-user（arm64）构建为 `libqemu_aarch64.so`：可复现补丁链 + OHOS 静态依赖 |
| 资源 | `entry/src/main/resources/rawfile/` | rootfs 归档、补丁版 glibc、字体、locale、SSL 证书 |

## 构建

前置：DevEco Studio（API 26 SDK）、`OHOS_NDK_HOME` 指向 SDK `native` 目录、Rust stable、`zig`、PowerShell 7。
本仓库**不含** `hvigorw` 与签名材料，HAP 由 DevEco Studio 或完整 hvigor 环境构建。

```pwsh
# 1. 取 vendor 源码（4 个 submodule，commit 由 gitlink 钉死）
git submodule update --init --recursive

# 2. 取 rootfs 资产（上游 SHA-256 钉死；arm64 真机 / x86_64 模拟器）
pwsh -NoProfile -File scripts/fetch_rootfs.ps1 -Arch arm64

# 3. 构建纯静态 ELF 兜底库（Linux/WSL + OHOS Linux SDK NDK；首次会构建静态依赖）
export OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native
./scripts/qemu-ohos/build.sh        # -> scripts/qemu-ohos/build/libqemu_aarch64.so

# 4. 编译原生库（OHOS shim + Rust cdylib + glibc guest shim；自动把上面的 .so 打进 entry/libs）
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a
#    精简/调试构建没有 .so 时用 -SkipQemuStatic（纯静态 ELF 会以清晰错误降级）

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
- **动态 + 静态分层**：动态链接的 glibc 程序走 1.0x 原生 gate 路径；纯静态 ELF / static-PIE 走
  `libqemu_aarch64.so`（QEMU user-mode）兜底，路径/软链/凭证语义与 gate 对齐，但速度显著慢于原生。
  已知边界：静态程序 `execve` 动态程序时由 fork 子进程交回原生 loader（pid 会变化）；同一进程二次进入
  模拟器会被明确拒绝（见 `docs/ADR-001-linux-runtime.md` 2026-11-30 更新）。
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
- [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md)：静态 ELF 兜底库的固定源、补丁链、构建与许可说明

## 许可

本项目以 [MIT License](LICENSE) 发布。`native/vendor/` 下第三方源码保留其各自许可证
（ghostty MIT、mksh ISC、toybox 0BSD、dropbear MIT）。