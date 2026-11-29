# ADR-001：Linux 运行时路线与破坏性重构边界

- 状态：已接受（2026-11-27 确认；2026-11-29 边界纠偏）
- 日期：2026-11-26
- 决策范围：StarShell 从"终端模拟器 + 精简用户态"转向"可运行绝大多数 Linux 软件的环境"
- 基线：git 提交 da481bc（源码快照；native/vendor 为 submodule，其本地改动另存 docs/vendor-patches/）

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
recovery shell（无 prctl-rwx 时的回退；qemu-user 已删除）
```

### 破坏性清单（确认后执行）

退役/删除：
- `native/crates/term-apt` 的手写安装器（最多保留为"rootfs 下载器"）；
- procmgr 的 49 个零字节 applet stub 与 basename 优先派发；
- fs_shim 的"软链复制/\*.starshell_sym sidecar"补偿；
- toybox/mksh 的主 PATH 地位（降级为 recovery shell）。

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

- prctl JIT 未公开：能力探测 + 系统版本门控 + 无法启用时回退 recovery shell（qemu 兜底已删除）；设置项可关闭。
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
- 因此删除 qemu 分支与库：无 `prctl-rwx` 的设备直接回退 recovery shell 并在日志中明确提示；
- 运行时边界收敛为唯一一条：**Ubuntu 26.04.1 LTS（resolute）/ glibc 2.43**：arm64 真机使用补丁版
  `ohos-2.43-r6`，x86_64 模拟器使用 rootfs 自带 glibc；启动时日志打印 guest runtime 与 rootfs 状态。
