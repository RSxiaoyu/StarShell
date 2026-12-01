# StarShell 系统架构

> 基线：HarmonyOS API 26 · `main` @ `3f062fc` · `glibc 2.43`（`ohos-2.43-r9`）· `libqemu_aarch64.so`（7.40 MiB）

## 1. 三层解耦架构

| 层 | 语言 / 技术 | 源码路径 | 核心职责 |
| --- | --- | --- | --- |
| **交互外壳** | ArkTS（ArkUI V2） | `entry/src/main/ets/` | `XComponent` 挂载、原生 IME（零 swapchain 重建键盘跟随动画）、手势、双层 Termux 功能键栏、多标签与 rootfs 解包管理 |
| **渲染与调度** | Rust（`ohos-rs` + `ash`） | `native/crates/` | `term-bridge`（N-API 桥接）、`term-vt`（`libghostty-vt` 封装）、`term-render-vk`（Vulkan 1.1 单 RenderPass 实例化渲染 + Maleoon TBDR 优化）、`term-text`（`cosmic-text`/`rustybuzz`/`swash` + `R8`/`RGBA8` 图集） |
| **沙箱执行底座** | 纯 C11 + 汇编 | `native/c-runtime/` | `procmgr`（能力探测、SoftPTY `n_tty`、进程管理）、`elfloader`（内存装载、`guest_switch.S`、`static_gate` / `static_rewrite`）、`shim`（`fs_shim`/`exec_shim`/`tty_shim`） |

## 2. 执行路由与双模运行

```mermaid
flowchart LR
    P["procmgr 启动子进程"] --> J{"caps.can_jit_rwx 且 !STARSHELL_FORCE_QEMU"}
    J -->|"是"| E["elfloader 检查 PT_INTERP"]
    E -->|"动态 ELF"| G["补丁 glibc 2.43 Single-Gate (1.0x 原生)"]
    E -->|"静态 ELF"| S["static_rewrite: svc #0 -> b stub (1.0x 原生)"]
    S -->|"初始化/重写失败"| Q["dlopen(libqemu_aarch64.so) TCI 兜底"]
    J -->|"否"| QG["starshell_qemu_global_dispatch (全量走 TCI, 无 LD_PRELOAD)"]
    QG --> TH["同架构 AArch64 Thunking (HLT #0x53xx / #0x54xx)"]
    Q --> TH
```

## 3. HarmonyOS 沙箱约束与对策

1. **`execve` 被禁（`EACCES`）与匿名可执行页门控**：
   - 仅 `fork()` 允许。父进程通过 `prctl(0x6a6974)` 探测 `can_jit_rwx`：
   - **动态 ELF（Single-Gate）**：由 `elfloader` 匿名映射 ELF 至内存、`dc cvau`/`ic ivau` 刷 I-Cache 后跳转至补丁版 `glibc 2.43`（`scripts/glibc-ohos/starshell_gate.c`），配合 `libfs_shim_glibc.so` 与 `guest_switch.S` 切回 musl TP 调用宿主能力。
   - **静态 ELF（`static_rewrite`）**：扫描只读代码段将每条 `svc #0` 替换为跳往跳板页的分支指令 `b <stub>`（`static_gate_entry.S` → `static_gate.c`），使纯静态 Go / `ldconfig` 等二进制同样以 1.0× 原生速度直跑；失败时自动回退到 `libqemu_aarch64.so`。
2. **无 JIT 设备 / `STARSHELL_FORCE_QEMU=1`**：
   - `procmgr` 直接通过 `starshell_qemu_global_dispatch` 加载单份 `libqemu_aarch64.so`（QEMU 10.1.0 `--enable-tcg-interpreter`，禁用匿名 `PROT_EXEC`），不注入 `glibc-ohos` 与 `LD_PRELOAD`，并导出 `NODE_OPTIONS=--jitless`。
   - **TCI 热循环与同架构 Thunking**：`tcg/tci.c` 采用 computed goto 分发与 0–6 参整型 helper 直调（跳过 `libffi`）；`target_mmap` 在映射 `PROT_EXEC` 段时解析 `libc.so.6`（含 `STT_GNU_IFUNC` 解析器）、`libm.so.6`、`libz.so.1`、`liblzma.so.5`、`libzstd.so.1` 的 `.dynsym`，写入 `HLT #0x53xx`/`#0x54xx` 魔数桩（天然兼容 BTI），经 `g2h()` 直调宿主原生 ARM64 实现。
3. **文件系统与内核接口虚拟化（双端对齐）**：
   - **路径与虚拟软链**：`STARSHELL_SYSROOT` 路径重定位、merged-`/usr` 折叠与 `<name>.starshell_sym` sidecar 机制在 `starshell_gate.c`（有 JIT）与 QEMU `util/path.c`（无 JIT）保持一致语义。
   - **硬链 `st_nlink=2` 与 `NETLINK_AUDIT`**：沙箱禁止 `link(2)` 与 audit netlink；门控与 QEMU `linux-user/syscall.c` 均维护 16 槽进程内模拟硬链表（拷贝回退 + `stat` 折叠 + `unlink` 清理）并虚拟化 `NETLINK_AUDIT` socketpair，保障 `dpkg` / `useradd` / `openssh-client` 正常工作。
   - **SoftPTY**：socketpair 承载终端 I/O，`procmgr` 维护 `n_tty` 行规程与 side-channel 状态文件；全局 QEMU 模式通过 `tty_ioctl` host op 复用同一套状态（并缓存 `STARSHELL_TTY_INODE`）。
4. **全量零补丁备胎归档**：
   - 全量不依赖补丁版 glibc、完全靠 `static_rewrite` 承接动态/静态 ELF 的实验线已验证 M3 并作为 tag `exp-full-svc-rewrite-m3-pass` 归档，当前主干采用兼容性更稳的「glibc Single-Gate + 静态 `svc #0` 重写 + 无 JIT Thunking」组合。
