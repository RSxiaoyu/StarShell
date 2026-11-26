# ADR-001：Linux 运行时路线与破坏性重构边界

- 状态：提议（等待确认）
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
| glibc 2.39 打无文件映射补丁 | rawfile/glibc | 每代 glibc 升级都要重打；补丁面越大风险越高 |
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
│ rootfs：Ubuntu noble arm64 基础镜像（只读）+ 可写 overlay    │
│   /usr/bin/{apt,dpkg,perl,dash,bash,coreutils,node,npm}     │
│   /var/lib/dpkg、/etc/alternatives 真实存在                 │
└────────────────────────────────────────────────────────────┘
        │
qemu-user（仅当 loader/caps 失败时的降级通道）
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

- prctl JIT 未公开：能力探测 + 系统版本门控 + 自动降级 qemu；设置项可关闭。
- glibc 补丁维护：补丁面最小化、锁定版本、构建脚本入库（当前 scripts/ 只有半成品）。
- 应用市场合规：apt/网络/JIT 需准备说明与"无 JIT 模式"。
- 性能预期：原生路径接近真机；qemu 兜底路径 npm 类负载会明显变慢，需在 UI 提示当前运行模式。

## 7. 待确认

1. 是否确认 A+（原生 + 真 rootfs，推荐）？若你更看重"100% 兼容"而接受 VM 的性能/形态代价，则改走 B。
2. L1–L3 的验收包清单是否按第 5 节？有无必须支持的特定软件（例如 code-server、docker、python 科学栈）？
