# ADR-001：Linux 运行时路线与破坏性重构边界

- 状态：已接受（2026-11-27 确认；2026-11-29 边界纠偏）
- 日期：2026-11-26
- 决策范围：StarShell 从"终端模拟器 + 精简用户态"转向"可运行绝大多数 Linux 软件的环境"
- 基线：git 提交 da481bc（源码快照；native/vendor 为 submodule）

## 1. 目标量化

必须达成（按优先级）：
- L1 常见 CLI：bash/dash、coreutils、git、curl、grep/sed/awk、tar/gzip/zstd、vim/nvim、python3。
- L2 语言运行时：node + npm（含依赖安装、符号链接、postinstall 脚本）、pip install。
- L3 包管理：apt update / install / remove、dpkg 状态库、maintainer scripts、update-alternatives。

明确非目标（写进产品边界，不做隐性承诺）：
- systemd/服务管理、mount/loop、内核模块、setuid/多用户、GUI 桌面、Android 兼容层。

## 2. 当前技术栈与目标的差距（有代码/真机证据）

| 约束/事实 | 证据 | 对目标的影响 |
|---|---|---|
| 沙箱内 exec=no | caps 探测 errno=13 | 所有进程启动必须自建 ELF loader，shebang/脚本/PATH 全部自理 |
| symlink EACCES | 真机验证 | npm、apt 包、git 大量依赖软链；当前用"复制+sidecar"补偿，语义不成立 |
| 无 /dev/ptmx | 真机验证 | 必须自建 tty 语义（termios/TIOCGWINSZ/pgrp/SIGWINCH） |
| prctl(0x6a6974) 可用（本机） | caps jit=true | 可匿名映射可执行内存；但接口未公开，随系统版本失效 |
| glibc 2.43 打无文件映射补丁 | rawfile/glibc | 每代 glibc 升级都要重打；补丁面越大风险越高 |
| 手写 apt 只解 data.tar | term-apt:291-312 | 不跑 postinst/alternatives → vim.basic、npm postinstall 类必坏 |
| 内置 toybox 先于 ELF 派发 | exec_shim.c:61-71 | apt 装的同名命令永远被劫持，生态不可预测 |
| 文本栈 cosmic-text | 依赖图 154 crates | 与"Linux 环境"目标无关，但拖慢构建/增大产物体积 |

结论：现有实现本质是"终端 + 精简用户态"，不是 Linux 环境。**最大错配不在渲染/VT（这两层是资产），而在 syscall/进程/文件语义层与包生态**：用自研组件模拟 Linux，而正确做法是运行发行版自带的真实工具。

## 3. 路线对比

| 维度 | A. 原生 loader + 真 rootfs | B. 全系统 VM（HiSH 路线） | C. A+B 混合 | D. 用户态 QEMU（现状兜底） |
|---|---|---|---|---|
| 兼容上限 | 高（取决于 shim 完备度） | 极高（真内核） | 极高 | 中 |
| 性能 | 接近原生 | TCG 翻译，明显慢 | 按需 | 慢 3-10 倍 |
| node/npm | 可行，依赖 JIT/symlink/fork 全链路 | 开箱即用 | 开箱即用 | 勉强 |
| 工程量 | 大（4 个内核替身） | 中（集成 QEMU+镜像） | 最大 | 小 |
| 体验/功耗 | 与终端一致 | 与终端割裂、内存/发热高 | 两套形态 | 可接受 |
| 风险 | 长尾 syscall、glibc 补丁 | 性能不达标即产品失败 | 两头维护 | 仅兜底 |

**决策：走 A+（原生运行时 + 真实发行版 rootfs + 真实 dpkg/apt/perl），QEMU-user 仅作兜底；不做全系统 VM。**
理由：产品前提是终端级响应与低功耗；Pura X 上 VM 的内存/发热/形态割裂会毁掉产品定位。A+ 的兼容上限由 shim 完备度决定，可以用验收清单收敛，而不是无限乐观。

## 4. 目标架构

```
ArkTS 薄壳（UI/IME/键栏/会话）        ← 保留
        │ N-API（收窄为 facade + 事件）
term-bridge（会话、渲染调度、状态）     ← 保留，present 模型待改为 XComponent 帧驱动
        │
┌────────────── Linux runtime ──────────────────────────────┐
│ procmgr：进程表/作业控制/信号/管道/waitpid（fork 后走 loader）│
│ exec shim：shebang、PATH、argv/env、进程组、重定向           │
│ fs shim：rootfs 映射 + 软链 DB（open/stat/lstat/readlink/   │
│          readdir/rename/unlink/realpath/access/exec 全族）  │
│ tty shim：termios/TIOCGWINSZ/isatty/pgrp；PTY=socketpair     │
│ loader + patched glibc：DT_NEEDED/TLS/IFUNC/init_array/     │
│          static-pie/clone3/rseq（补丁面最小化）              │
├────────────────────────────────────────────────────────────┤
│ rootfs：Ubuntu 26.04.1 arm64 基础镜像（只读）+ 可写 overlay │
│   /usr/bin/{apt,dpkg,perl,dash,bash,coreutils,node,npm}     │
│   /var/lib/dpkg、/etc/alternatives 真实存在                 │
└────────────────────────────────────────────────────────────┘
        │
无 prctl-rwx 设备：全局 QEMU TCI（同一份 libqemu_aarch64.so，不注入 glibc-ohos）
```

### 破坏性清单（确认后执行）

退役/删除：
- `native/crates/term-apt` 的手写安装器（最多保留为"rootfs 下载器"）；
- procmgr 的 49 个零字节 applet stub 与 basename 优先派发；
- fs_shim 的"软链复制/\*.starshell_sym sidecar"补偿；
- 随包 mksh/toybox/dropbear 内置命令（已随 recovery 路径整体移除）。

保留并加固：
- Vulkan + libghostty-vt 渲染与 VT 语义（资产）；
- term-bridge 会话模型、listTabs、全 tab drain；
- elfloader + 无文件映射 glibc（作为加速路径，加版本门控）；
- procmgr 的 socketpair PTY 模型（补齐 tty 语义）。

## 5. 里程碑与验收

- M0（本次完成）：git 快照 + 本 ADR。
- M1 运行时保真 spike（1–2 天）：rootfs 内真实 `bash -c`、coreutils、`perl -v`、`dpkg --version` 可运行；`ln -s/readlink/lstat` 语义正确；管道/重定向/退出码/信号正确。
- M2 包管理（3–5 天）：`apt update && apt install -y vim git curl jq`；`dpkg -l`；postinst 的 update-alternatives 生效；remove 无残留。
- M3 node/npm（3–5 天）：`node -v`、`npm i express`（软链+postinstall）、`npm run build`（tsc）；记录失败模式并逐条收敛。
- M4 脚本长尾（持续）：tmux/nvim/python pip/tar/zstd 等；产出"包兼容矩阵"，按矩阵而非直觉排期。
- M5 收敛：删除 M0 清单中的旧路径，更新默认 PATH 与文档。

## 6. 风险与边界

- prctl JIT 未公开：能力探测 + 系统版本门控；无法启用时自动切到全局 QEMU TCI 模式（单份 `libqemu_aarch64.so`，不注入 `glibc-ohos`，导出 `NODE_OPTIONS=--jitless`）；调试可用 `STARSHELL_FORCE_QEMU=1` 在有 JIT 设备上强行走回落链路。
- glibc 补丁维护：补丁面最小化、锁定版本、构建脚本入库（当前 scripts/ 只有半成品）。
- 应用市场合规：apt/网络/JIT 需准备说明与"无 JIT 模式"。
- 性能预期：原生路径接近真机；qemu 兜底路径 npm 类负载会明显变慢，需在 UI 提示当前运行模式。

## 7. 待确认

1. 是否确认 A+（原生 + 真 rootfs，推荐）？若你更看重"100% 兼容"而接受 VM 的性能/形态代价，则改走 B。
2. L1–L3 的验收包清单是否按第 5 节？有无必须支持的特定软件（例如 code-server、docker、python 科学栈）？

## 8. 参考实现对比（2026-11，结论已确认）

| 项目 | 前端 | 执行底座 | 包生态 | 设备 | 取舍 |
|---|---|---|---|---|---|
| HiSH（MIT） | ArkWeb + xterm.js / 原生 VNC | 全系统 QEMU VM + 完整内核 + Alpine（可导入 Ubuntu/Debian 镜像） | VM 内真 apt/apk | 手机/平板/2in1 | 兼容性上限，性能最低；应用市场版禁 JIT |
| Harmonix | hterm | QEMU **user-mode** + `harmonix install` 部署 Alpine/Ubuntu rootfs | rootfs 内 apk | HarmonyOS PC | 真 rootfs 但 TCG 慢；含沙箱软链修复、HNP 分发 |
| Termony（MIT） | 原生终端 | HNP 原生包 + elf-loader + proot + qemu-vroot | 自建 HNP（bash/gcc/git/python…），rootfs 内 apk/apt | HarmonyOS PC | 原生速度但非 Debian 生态 |
| BetterSH（无 LICENSE） | ArkWeb + xterm.js | 软 PTY + 命令 .so + 进程内 elfloader + shim 家族 | 自研 pkg（OHOS 预编译包 + 设备内 SDK） | 平板/2in1 + 手机变体 | Node22/npm/Python 完整，但 musl + 自建生态，非 apt |

关键结论：
- **没有项目同时做到"原生速度 + 真 Debian apt"**：HiSH/Harmonix 的真包管理器在模拟里跑；Termony/BetterSH 原生速度但用自建包生态。这正是 A+ 的空位。
- **JIT 双形态是硬约束**：HiSH 市场版禁用 JIT；BetterSH 提供 phone 无 JIT 变体与 `--jitless`。StarShell 必须实现 JIT → elfloader、无 JIT → qemu-user 的同一 rootfs 双路径，并在 UI 明示当前模式。
- **运行时规格参考 BetterSH**（`feature/bsh_main/src/main/cpp/shim/README.md`）：软链表示法与拦截清单、`readdir`/`realpath`/`lstat`/`rename` 语义、`/proc/self/exe` 替身、TLS `R_AARCH64_TLSDESC`、npm `.bin` 软链与 N-API 扩展、node-gyp 链路。其 README 已把坑列全，我们按清单验收，避免重复试错。
- 法律边界：HiSH/Termony 为 MIT（引用需注明）；termux-app 为 GPLv3（仅参考设计）；**BetterSH 仓库无 LICENSE，只能参考设计，不得复制代码**。

M1 验收按上述规格细化（不是"能跑 bash"就算过）：
1. rootfs 内真 `bash/dash/coreutils/perl/dpkg --version` 可执行；
2. `ln -s/readlink/lstat/readdir/realpath/rename` 语义与真 Linux 一致（对照 BetterSH 的 errno 表）；
3. 管道/重定向/退出码/信号/SIGWINCH 正确；
4. 无 JIT 设备自动降级 qemu-user 并提示。
---

## 2026-11-27 更新：移除 qemu-user 兜底

实现与真机验证后确认：

- 目标设备（Pura X / API 26 模拟器）均提供 `prctl-rwx`（`route=elfloader(prctl-rwx)`），
  guest ELF 由进程内 `elfloader` + 补丁/rootfs glibc 直接运行；
- QEMU TCG 同样需要可执行内存（无 prctl-rwx 时也无法运行），保留 7.6MB 的
  `libqemu_aarch64.so` 只增加包体、不提供真实兜底；
- 当时因此删除 qemu 分支与库，无 `prctl-rwx` 的设备一度只能回退 recovery shell（该决定已被 2026-11-30 的单份 TCI 双模取代）；
- 运行时边界收敛为唯一一条：**Ubuntu 26.04.1 LTS（resolute）/ glibc 2.43**：arm64 真机使用补丁版
  `ohos-2.43-r7`，x86_64 模拟器使用 rootfs 自带 glibc；启动时日志打印 guest runtime 与 rootfs 状态。
---

## 2026-11-30 更新：纯静态 ELF 兜底接入 `libqemu_aarch64.so`（路线 A）

### 背景

上一阶段的动态主路径由「进程内 `elfloader` + 补丁版 glibc 单 gate」承担，达到 1.0x 原生裸跑；但**纯静态 ELF（无 `PT_INTERP`）**的 `svc #0` 完全绕过 gate，直接命中宿主：

- `/usr/sbin/ldconfig`（Ubuntu 静态 PIE）报 `Can't link /lib/libc.so to ld-musl-aarch64.so.1`、`Read-only file system`，无法生成 guest `/etc/ld.so.cache`；
- `apt-get install vim` 在 `Processing triggers for libc-bin` 调用静态 ldconfig 时失败（rc=100）；
- 纯静态 Go 程序看到的是宿主 `/etc`/`/lib`（`open /etc/os-release: no such file`、`GO_STRESS_DONE ok=0 errors=800`）。

路线 B（把静态镜像里的 `svc` 站点重写到进程内 gate）的完整实验保留在 `exp/static-svc-rewrite` 分支作为存档，**不合并进 `main`**；本任务改为路线 A：只对静态 ELF 分流到用户态 QEMU，动态主路径零改动。

### 决策

**动态 ELF → Single-Gate 1.0x 原生路径；纯静态 ELF / static-PIE → `libqemu_aarch64.so`（QEMU 10.1.0 linux-user）兜底。**

- 分流点只有一个：`elfloader.c` 里 `interp[0] == '\0'` 的静态分支。动态 ELF 的代码路径逐字节未改。
- QEMU 以 **动态库** 形态构建（`--enable-starshell-libqemu`），只导出 `starshell_qemu_aarch64_main`，`NEEDED` 仅 OHOS 系统 `libc.so`。
- **禁止在宿主父进程提前 `dlopen`**：库只在 procmgr fork 出的 guest 子进程内按需加载，避免破坏进程的 `prctl(0x6a6974)` 可执行映射权限。

### 集成形态

`prebuilt` 产物：`scripts/qemu-ohos/build/libqemu_aarch64.so`（≈6.5 MiB stripped）。构建可复现：

- `scripts/qemu-ohos/build.sh`：固定上游 tarball（qemu 10.1.0 / glib 2.82.0 / pcre2 10.44 / zlib 1.3.1）并校验 SHA-256；
- `scripts/qemu-ohos/patches/upstream/`：社区 OHOS user-mode 移植的 33 个补丁（vroot 路径重定位、OHOS JIT prctl、伪 root、OHOS 构建修复）；
- `scripts/qemu-ohos/patches/0001-starshell-sysroot-emulator.patch`：StarShell 自己的增量（sysroot/sidecar/execve/伪凭证/umask/被封锁 syscall）。

加载与调用：

1. **OHOS（musl）侧**：procmgr 的初始进程直接 `dlopen()` 并调用入口。
2. **Guest（glibc）侧**：宿主 glibc 加载器无法加载 OHOS musl 构建的 `.so`，因此 musl 运行时在 guest 子进程创建时通过 `STARSHELL_HOST_OPS=<hex>` 发布一个描述符（含 `run_static`、qemu host-ops、musl thread pointer）；guest shim 用一小段汇编把 `TPIDR_EL0` 切到 musl 线程指针后调用 `run_static`，随后 QEMU 完全运行在 OHOS 一侧，进程仍是同一个（保持 exec 语义）。

### Guest 虚拟化语义（与 Single-Gate 对齐）

`util/path.c` + `linux-user/syscall.c` 按 `starshell_gate.c` 的协议实现：

- `STARSHELL_SYSROOT` 优先映射 + merged-`/usr` 折叠 + passthrough（`/data /proc /sys /dev /storage /mnt /system /vendor`）；
- `.starshell_sym` sidecar 完整解析：`stat/lstat/statx/readlink/getdents64/symlink/unlink/rename/mkdir/faccessat/fchmodat/utimensat`，readdir 折叠隐藏 sidecar 并呈现 `DT_LNK`；
- 伪 root（uid/gid=0、stat owner=0）与 guest `umask` 语义；
- 宿主被封的 syscall 兜底：`openat2`→`openat`、`close_range` 轮询模拟、`clone3`/`rseq` 保持 `ENOSYS` 让 guest libc 走通用回退；
- 桥接上下文里 musl TLS 缓存了父进程身份，`getpid/getppid/gettid` 改为直接内核 syscall，保证 guest 自我信号/线程语义正确。

### `execve()` 双路处理

- **静态 → 动态**：QEMU 内 fork 一个子进程，子进程把控制权交回 `ops->exec_native`（StarShell 原生 elfloader，1.0x 路径），父进程等待并按子进程退出码结束，宿主 `waitpid` 语义不变；
- **静态 → 静态**：QEMU 进程内 `loader_exec()` 换镜像（同 pid），`cpu_loop` 重启；
- **shebang**：模拟 Linux `binfmt_script`，解释器若是动态 ELF 则走原生交回，静态则进程内换镜像。

### 优雅降级

- 构建变体没有打包 `.so` 时：`scripts/build_native.ps1 -SkipQemuStatic`，`elfloader` 输出 `[elfloader] static ELF ... needs libqemu_aarch64.so: ...` 并返回 `-ENOENT`，不会静默崩溃；
- 同一进程内“原生交接之后再 exec 静态程序”（QEMU 二次进入）明确拒绝并打印诊断，避免破坏模拟器全局状态。

### 已知边界

- 静态 → 动态交回使用 fork 子进程，pid 与 exec 前不同（真实 Linux exec 保持 pid）；对绝大多数 CLI 无影响。
- QEMU 路径是 TCG 翻译执行，明显慢于原生；仅用于静态 ELF 兜底，不作通用运行时。
- 许可：QEMU 及其补丁为 GPL-2.0，HAP 内分发的 `libqemu_aarch64.so` 亦是 GPL-2.0；本仓库提供固定的上游源、完整补丁链与构建脚本以满足对应源码提供义务。StarShell 自身代码仍为 MIT。

### 真机验收（Pura X，2026-11-30）

验收结果见 `README.md` 的「当前状态」与 `docs/evidence/2026-11-30-static-elf-fallback.md`。
### 追加加固（2026-11-30，代码审查后）

- **`posix_spawn` 子进程里的信号重置**：动态 glibc 父进程用 `posix_spawn` 拉起静态 ELF 时，
  glibc `__spawni` 在 clone 跨越期间持有 SIGABRT 读写锁（读锁），子进程若用 libc
  `signal()/sigaction()` 会尝试取写锁而死锁。guest 桥的 exec 语义重置改为复用
  `elfloader.c` 的原始 `SYS_rt_sigaction`（内核结构布局）实现
  `starshell_reset_signal_state_for_exec()`；同时该路径上的诊断输出改为直接 `write(2)`，
  避免 vfork 子进程触碰 stdio/locale 锁。
- **TP 切换改为纯汇编 trampoline**：原先 `starshell_call_musl()` 用内联汇编执行 `blr`，
  对 x0-x18/FP 调用者保存寄存器的 clobber 声明不完整（`x4/x5` 曾是只读输入）。现改为
  `guest_switch.S` 中的 AAPCS 函数（保存 `TPIDR_EL0`、切 musl TP、`blr`、恢复），C 侧只做
  普通函数调用，彻底移出编译器寄存器模型。
- **静态 ELF 早判分流**：`elfloader` 先只读 ehdr/phdrs 判定 `PT_INTERP`，无解释器即直接交
  QEMU（由它映射镜像），不再先完整 `load_elf_image()` 再 `munmap`：省掉一次整镜像 I/O，
  也避免静态 ET_EXEC 在进入模拟器前临时覆盖继承的低地址区间（原路径仍保留为防御性兜底）。
- 真机回归（Pura X）：新增 `posix_spawn` 探针（静态 ldconfig / 动态 echo / `posix_spawnp`）
  输出 `PSTEST_OK` rc=0，无 futex 死锁；静态 Go `simple/sig/nosig/exec` 全 rc=0；静态
  `ldconfig` rc=0；`e2e_journey.sh` 12/12。

---

## 2026-11-30 更新：单份 TCI 双模自适配 + recovery 路径移除

### 决策

- 只维护、只打包**一份** `scripts/qemu-ohos/build/libqemu_aarch64.so`，构建时开启
  `--enable-tcg-interpreter`：该库不依赖 JIT/可执行匿名内存，可作为无 `prctl-rwx` 设备的
  完整运行底座，也可继续作为有 JIT 设备上纯静态 ELF 的兜底。
- `procmgr` 按 `caps.can_jit_rwx` 统一分流（`STARSHELL_FORCE_QEMU=1` 强制模拟无 JIT）：
  - 有 JIT：动态 ELF → 进程内 `elfloader` + 补丁 glibc Single-Gate（1.0x 原生）；纯静态
    ELF / static-PIE → `libqemu_aarch64.so`（TCI）。
  - 无 JIT：整机全局 QEMU TCI——直接由 `libqemu_aarch64.so` 启动 `/usr/bin/bash`，
    `ops->exec_native = NULL`（execve 全部在 QEMU 内 `loader_exec` 换镜像），不注入
    `glibc-ohos` / `LD_PRELOAD`（跑 Ubuntu 自带 `ld.so`/`libc.so.6`），并导出
    `NODE_OPTIONS=--jitless`。
- QEMU 侧为 socketpair SoftPTY 增加 termios/TIOCGWINSZ ioctl 仿真（`tty_ioctl` host ops），
  行规程仍由 `procmgr` 的 n_tty 状态机承担；进程内 execve 新增
  `starshell_signal_reset_after_exec()`（只清 guest 信号状态，不重复初始化宿主 rt 信号表）。

### recovery 路径移除

- 删除 `native/vendor/{mksh,toybox,dropbear}` 三个子模块与 `.gitmodules` 对应项、
  `docs/vendor-patches/dropbear.patch`、`procmgr` 的 recovery `dlopen` 启动路径、
  `term-bridge` 的 `is_recovery`/`user_input_seen`/`respawn_after_stage()` 升级状态机
  与 `STARSHELL_RECOVERY`。仓库只剩 `native/vendor/ghostty`（MIT）。
- 首启解包空窗期改为全屏「正在初始化 Linux 环境...」遮罩；解包完成后自动 `createTab()`
  拉起真 Ubuntu `bash`，不再先闪出占位 shell。

### x86_64 模拟器（同一份源码，不同 ABI）

- 模拟器没有 `prctl-rwx` 需求：动态 ELF 仍由进程内 elfloader 加载 amd64 rootfs 的 bash，
  但使用 rootfs 自带 glibc（没有补丁 gate）。为补齐路径/sidecar 语义，新增 x86_64 版
  `libfs_shim_glibc.so` 安装到 `glibc-ohos` 并作为 `LD_PRELOAD`。
- stock ld.so 不经过 shim 的 libc 拦截，因此解包 x86_64 rootfs 时把**文件级**软链物化为
  hardlink/copy，**目录级**软链（merged-/usr 的 `/bin`、`/lib`）仍是 `.starshell_sym`
  sidecar 由 shim 解析。
- 本轮验证：模拟器首启遮罩 → 自动拉起 `bash-5.3$`（无 recovery 闪屏、无 IME attach 崩溃）、
  多 Tab 新建/切换正常。模拟器本体在持续交互负载下多次非应用栈崩溃，基础命令输入与设置页
  重置的模拟器复验未完成；arm64 真机无 JIT 链路同样待 Pura X 重连后补验。

### 验证（本轮可复现部分）

- WSL 宿主侧用 TCI 版 `libqemu_aarch64.so` 直接驱动：
  `bash -c 'echo TCI_GLOBAL_OK; exec /usr/bin/true'` → 输出 `TCI_GLOBAL_OK`、退出码 0；
  `exec /usr/bin/false` → 退出码 1；`exec /bin/echo EXEC_DYNAMIC_OK` → 输出且退出码 0，
  覆盖 TCI 解释器、`ops->exec_native == NULL` 的进程内 `loader_exec` 与 exec 状态传播。
- OHOS arm64 的 `libqemu_aarch64.so` 用 `--enable-tcg-interpreter` 构建，`NEEDED` 仅
  `libc.so`，只导出 `starshell_qemu_aarch64_main`（约 6.6 MB）。

### 许可

- 主项目 MIT；`native/vendor/ghostty` MIT。
- `libqemu_aarch64.so` 为 QEMU 10.1.0 linux-user 派生物，**GPL-2.0**：固定 tarball
  SHA-256 + 完整补丁链 + 构建脚本都在 `scripts/qemu-ohos/`，HAP 内以独立 `.so` 动态加载，
  与 MIT 主项目保持边界；分发含该库的 HAP 时需履行 GPL-2.0 源码提供义务。

---

## 2026-12-01 最终裁决：静态 `svc #0` 重写合入主干与无 JIT TCI + Thunking 优化

1. **有 JIT 静态 ELF 主路径（`static_rewrite`）**：将 `static_gate.c/h`、`static_gate_entry.S`、`static_rewrite.c/h` 合入 `main`（`7e88e7d`）。`elfloader` 在映射纯静态 ELF（无 `PT_INTERP`）后扫描代码段将 `svc #0` 原地重写为 `b <stub>`，使静态 Go / `/usr/sbin/ldconfig` 等二进制以 1.0× 原生速度运行（`ldconfig` 69 ms）；仅在 `starshell_static_gate_init()` 不可用时回退 `libqemu_aarch64.so`。
2. **全量零补丁备胎归档**：完全去除补丁版 glibc、仅靠 `svc #0` 重写同时承接动态与静态 ELF 的实验线已达成 M3 验收并作为 tag `exp-full-svc-rewrite-m3-pass` 归档，其通用修复（目录权限自愈、16 槽模拟硬链 `st_nlink=2`、`NETLINK_AUDIT` socket 虚拟化、shebang 被调用名保留）已反向合入 `main`。
3. **无 JIT 模式（`STARSHELL_FORCE_QEMU=1` / 受限设备）**：合入 `exp/nojit-fast-path`（`3f062fc`），保留单份 `libqemu_aarch64.so`（7.40 MiB，GPL-2.0）：
   - `0001-starshell-sysroot-emulator.patch`：补齐 `crypto/random-platform.c` `EBADF` 自愈、`starshell_exec_static_image` `tb_flush` 以及 16 槽模拟硬链 + `NETLINK_AUDIT` 语义对齐；
   - `0002-starshell-tci-fast-helper.patch`：TCI computed goto 分发 + 0–6 参整型 helper 直调（跳过 `ffi_call`）；
   - `0003-starshell-aarch64-thunking.patch`：利用 Guest/Host 同为 AArch64（AAPCS64）优势，拦截 `libc.so.6`（含 `STT_GNU_IFUNC`）、`libm.so.6`、`libz.so.1`、`liblzma.so.5`（`xz 5.6.3`）与 `libzstd.so.1`（`zstd 1.5.6`）直调宿主原生实现，64 MiB 内存/字符串密集测试从 6,195.60 ms 降至 10.95 ms（565.81×）。