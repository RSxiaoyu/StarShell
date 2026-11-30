# StarShell — 鸿蒙 7.0 下一代原生 Vulkan 终端模拟器工程规格书（Agent-Ready Spec）

> **基线声明**：本文件为早期 v0.1 初始工程规格基线，部分里程碑与运行时边界已被实现超越；当前实现与运行时边界以 [README.md](README.md) 与 [docs/ADR-001-linux-runtime.md](docs/ADR-001-linux-runtime.md) 为准。

> **目标平台**：HarmonyOS 7.0（麒麟 9000S / 9010 / 9020 及以上 / Maleoon GPU / ARM64，原生支持 Vulkan 1.1）  
> **设计原则**：极简高质量代码、零重复造轮子、全链路选用社区前沿高认可项目、Termux 级 Linux 生态兼容  
> **适用对象**：可直接作为本地 Coding Agent 的 `ARCHITECTURE.md` / `SPEC.md` 上下文，按 Phase 逐步拆解实现与验收。

---

## 1. 核心架构原则与边界约束

1. **彻底告别 WebView 与手写 VT 解析器**：前端渲染完全走 HarmonyOS 原生 [`XComponent`](https://developer.huawei.com/consumer/cn/doc/harmonyos-guides/napi-xcomponent-guidelines) + **Vulkan（[`VK_OHOS_surface`](https://developer.huawei.com/consumer/cn/doc/harmonyos-references/vulkan-guidelines)）**；终端状态机与转义序列解析直接嵌入 MIT 协议、ABI 稳定的 [`libghostty-vt 1.0`](https://mitchellh.com/writing/libghostty-1-0)。
2. **三层语言职责严格解耦（零冗余胶水）**：
   - **ArkTS（极薄声明式外壳）**：仅负责 `XComponent` 挂载、原生 IME 输入、触控手势、虚拟按键栏、多标签/分屏 UI 与设置持久化；禁止在 ArkTS 侧做任何 VT 解析或高频字符串拼接。
   - **Rust（渲染与会话控制核心，基于 [`ohos-rs`](https://github.com/ohos-rs/ohos-rs)）**：负责 `libghostty-vt` 安全封装、Vulkan 字形图集与 Kitty 图像渲染管线、字形整形与回退、多会话管理与 SSH/Mosh 传输驱动。
   - **纯 C11（沙箱执行与 POSIX 兼容底座）**：严格限定在 `procmgr`（`fork` 后 async-signal-safe 区域）、`elfloader`（内联汇编跳转）与 `LD_PRELOAD` `shim` 动态库；不引入 C++ 异常与重型运行时，保证代码极简、零未定义行为。
3. **禁止过度抽象与重型框架**：不引入 Electron/WebView/Qt/Skia 整套 GUI 引擎；终端渲染本质是**“背景矩形批处理 + 字形图集实例化 + 图像纹理贴片”**，直接用轻量 Vulkan 封装（`ash`）保持渲染核心在千行级别。

---

## 2. 前沿技术栈选型矩阵

| 模块 | 选定社区前沿项目 | 许可 | 选型理由 |
| :--- | :--- | :--- | :--- |
| **VT 解析与状态机** | [`libghostty-vt 1.0`](https://mitchellh.com/writing/libghostty-1-0) + [`libghostty-vt` / `ghostty-vt-sys`](https://crates.io/crates/ghostty-vt-sys) | MIT | 2026-11 发布稳定 C ABI；内置 `simdutf` + Google Highway SIMD + Wuffs Kitty 图像解码；零 `libc++` 依赖；原生覆盖 Kitty Graphics/Keyboard、OSC 133、Mode 2026 同步输出。鸿蒙集成可直接参考 [`wiedymi/libghostty-ohos`](https://github.com/wiedymi/libghostty-ohos)。 |
| **Vulkan 渲染后端** | 直接 [`VK_OHOS_surface`](https://developer.huawei.com/consumer/cn/doc/harmonyos-references/vulkan-guidelines)（Rust [`ash`](https://github.com/ash-rs/ash)）<br>*(备选：[`wgpu` v31+ OHOS Vulkan](https://github.com/frust-rs/frust/issues/21))* | MIT/Apache-2.0 | 麒麟 9000S / 9010 / 9020 及以上（Maleoon GPU）原生支持 Vulkan 1.1；仅依赖 **Vulkan 1.1 核心 + `VK_OHOS_surface`**（通过 `vkGetInstanceProcAddr` 动态获取 `vkCreateSurfaceOHOS`），不强依赖 Vulkan 1.3 扩展；直接绑定 `OHNativeWindow`，采用单 RenderPass + Instanced Draw + Storage Buffer，消除中间层开销，支持 120Hz VSync 脏行局部提交。 |
| **文本整形与光栅化** | 纯 Rust **[`cosmic-text`](https://github.com/pop-os/cosmic-text)**（底层即 `rustybuzz` + `swash` + `fontdb`，或直接使用 `rustybuzz` + `swash`） | MIT/Apache-2.0 | 零 C/C++ 交叉编译负担，原生支持编程连字、CJK 宽字符回退、彩色 Emoji 与亚像素渲染；针对鸿蒙沙箱无 `fontconfig` 环境，通过 `fontdb` 显式加载随包等宽主字体 + `/system/fonts/` 系统回退字体，并经动态矩形装箱（Shelf/Guillotine）维护单张 `R8`（灰度字形）+ `RGBA8`（彩色 Emoji/Kitty 图像）Vulkan 纹理图集。 |
| **ArkTS ↔ Native 桥接** | [`ohos-rs`](https://github.com/ohos-rs/ohos-rs)（`napi-ohos`） | MIT | 基于 `napi-rs` 的鸿蒙 Rust N-API 生态标准，零样板代码生成 `.d.ts` 类型声明；输入/控制指令走 N-API，渲染帧循环全驻留 Native 线程。 |
| **默认交互 Shell 与基础命令** | **`mksh` / `zsh`** + **`toybox`** + **`dropbear`**（随包原生 `.so`） | ISC/0BSD/MIT | 借鉴 [`a-Shell`](https://github.com/holzschu/a-shell) 与 [BetterSH](https://atomgit.com/qq_35859034/BetterSH/blob/main/feature/bsh_main/src/main/resources/rawfile/tools/install-dsh.sh) 路线：基础命令编为随包签名 `.so` 经 `fork + dlopen` 毫秒直启，100% 原生 ARM64 速度且默认即支持完整 POSIX 管道/重定向。 |
| **Termux 级 Linux 兼容底座** | **无文件映射补丁版 `glibc 2.43` + `shim` 家族 + 条件性 `elfloader` (`prctl('jit')`)** | MIT/LGPL | 保留 `glibc 2.43`（Ubuntu 26.04.1 LTS）无文件映射补丁路线（与系统 `musl` 进程隔离，支撑 Ubuntu `apt` 生态）。在鸿蒙 `exec=no(errno=13)`、`symlink=EACCES`、`/dev/ptmx=EACCES` 沙箱下，**`elfloader` + `prctl('jit')`（`route=prctl-rwx`）作为条件性加速路径**原生直跑 aarch64 ELF；无 `prctl-rwx` 的设备不提供 QEMU 兜底，直接回退 recovery shell；x86_64 模拟器使用 rootfs 自带 glibc 原生执行（无 box64）。 |
| **包管理与软件生态** | 内置 HTTPS **`apt`**（直连 Ubuntu Ports `main universe`）+ GitHub 托管 **`ohos-pkg`** | MIT | 抛弃单点私有源，默认开启国内 HTTPS 镜像（如清华/阿里云 `ubuntu-ports`）与 `main universe` 组件，自动求解依赖、代偿软链并隔离底层 `libc6/libstdc++6`。 |

---

## 3. 推荐工程目录结构

```text
StarShell/
├── AppScope/
├── feature/
│   └── term_core/                      # 共享 HAR（全端复用核心逻辑）
│       ├── src/main/ets/
│       │   ├── surface/TerminalView.ets    # XComponent SURFACE + IME + 手势 + 虚拟键栏
│       │   ├── session/SessionStore.ets    # 多标签/分屏与 OSC 133 命令块状态
│       │   └── pages/WorkspacePage.ets     # 极简自适应主界面（手机/折叠屏/平板）
│       └── libs/arm64-v8a/                 # Rust 核心 .so + 随包命令 .so + 补丁版 ld.so/libc
├── product/
│   ├── phone/                          # 手机薄 Entry（无强制 JIT 权限声明，运行期探测 prctl-rwx）
│   └── tablet/                         # 平板/2in1 薄 Entry（声明 JIT 权限 + 未来融合开发引擎适配）
├── native/
│   ├── Cargo.toml                      # Rust Workspace
│   ├── crates/
│   │   ├── term-bridge/                # ohos-rs N-API 导出层 + XComponent 生命周期回调
│   │   ├── term-vt/                    # libghostty-vt 1.0 安全封装 + OSC 133/52/Kitty 事件分发
│   │   ├── term-render-vk/             # 极简 Vulkan 渲染器（VK_OHOS_surface + Glyph Atlas + 2-Pass Shader）
│   │   ├── term-text/                  # 纯 Rust cosmic-text / rustybuzz+swash 整形、随包+/system/fonts/回退、图集打包
│   │   └── term-transport/             # SoftPTY 本地驱动 + SSH/Mosh 远端驱动（统一 Trait）
│   └── c-runtime/                      # 纯 C11 沙箱执行底座（CMake 独立构建）
│       ├── procmgr/                    # 能力探测(fork/exec/jit)、进程表、控制 socket、会话前台 PID
│       ├── elfloader/                  # 无 exec 沙箱 aarch64 ELF 装载 + guest_switch.S + icache 刷新
│       ├── shim/                       # fs_shim(软链) / pty_shim / tty_shim / exec_shim / dlopen_shim / netif_shim
│       └── apt-core/                   # 轻量 HTTPS(mbedTLS) + ar/zstd/xz/gzip + dpkg 依赖求解器
└── scripts/
    ├── build_ghostty_vt.sh             # Zig 交叉编译 libghostty_vt.a (aarch64-linux-musl/ohos)
    ├── glibc-ohos/                     # 2.43 可复现构建：fetch(SHA-256)/build/install + apply_patches.py + starshell_gate.c
    └── build_bundled_so.sh             # 交叉编译 mksh/toybox/dropbear/vim/python/node 命令 .so
```

---

## 4. Vulkan 渲染管线极简设计（麒麟 9000S/9010/9020+ Maleoon GPU 优化）

针对麒麟 9000S / 9010 / 9020 及以上 Maleoon GPU（Tile-Based Deferred Rendering，TBDR 架构），渲染管线**仅依赖 Vulkan 1.1 核心 + `VK_OHOS_surface`**（不强依赖 Vulkan 1.3 扩展），并最小化内存带宽与 RenderPass 切换：

1. **Surface 与交换链**：
   - 从 `OH_NativeXComponent_Callback::OnSurfaceCreated` 获取 `OHNativeWindow*`。
   - 启用实例扩展 `VK_KHR_surface` + `VK_OHOS_surface`，通过 `vkGetInstanceProcAddr` 动态获取 `vkCreateSurfaceOHOS` 创建 `VkSurfaceKHR`。
   - 使用 `VK_PRESENT_MODE_FIFO_KHR`（配合鸿蒙 VSync 回调按需触发，静态画面 **0 帧提交、0 GPU 唤醒**）。
2. **双阶段极简 Instanced Pipeline（全屏单次 RenderPass，仅 ~400 行核心 Vulkan 代码）**：
   - **数据同步**：仅当 `libghostty-vt` 标记存在脏行（dirty rows）时，将可视网格 `CellInstance[]`（背景色、前景色、字形 UV、下划线/光标标志）写入主机可见的 Ring-Buffered `VkBuffer`（3 帧飞行缓冲，零 CPU-GPU 停顿）。
   - **Pass 1（背景与光标）**：单次 `vkCmdDraw(6, cell_count, ...)` 绘制所有单元格背景色与光标块。
   - **Pass 2（字形与装饰）**：单次 `vkCmdDraw(6, glyph_count, ...)` 采样 `R8_UNORM` 灰度字形图集与 `R8G8B8A8_SRGB` 彩色 Emoji 图集，着色器内直接渲染下划线/波浪线/删除线（避免额外几何体）。
   - **Pass 3（可选 Kitty Graphics）**：仅在当前视口存在 Kitty 图像放置（placement）时，绑定对应 `VkImage` 绘制纹理四边形。
3. **TBDR 带宽优化**：
   - 始终使用 `VK_ATTACHMENT_LOAD_OP_CLEAR` + `VK_ATTACHMENT_STORE_OP_STORE`（且关闭 Depth/Stencil Attachment），避免将上一帧颜色缓冲从主存回读到片上 Tile Memory。

---

## 5. Termux 级兼容层设计要点

1. **统一传输抽象（`SessionDriver` Trait）**：
   - Rust 侧不耦合底层执行方式，只通过 `AsyncRead + AsyncWrite + resize(cols, rows) + send_signal(sig)` 与后端交互。
   - 默认驱动为本地 `SoftPTY + procmgr`；无缝扩展原生 SSH/Mosh 驱动，以及未来华为下放手机端「融合开发引擎」/ KVM 后的 MicroVM `vsock` 驱动。
2. **三层自适应执行路由（`procmgr`）**：
   - **Route A（内置 `.so`）**：命中 `mksh`/`toybox`/`dropbear`/`apt`/`python`/`node` 等命令表 → `fork() + dlopen()` 直调入口符号，零翻译、零装载延迟。
   - **Route B（条件性加速：`elfloader` 原生直跑）**：`apt` 安装的 Ubuntu `arm64` ELF，在 `caps.jit == true`（`prctl('jit', 0)` 成功）时走条件性加速路径，由 `elfloader` + 无文件映射补丁版 `glibc 2.43` 匿名读入并清理 icache（`dc cvau` / `ic ivau`）后直接跳转执行，**100% 原生 ARM64 性能**。
   - **Route C（无 JIT / 跨架构）**：`caps.jit == false` 时不再提供兜底，回退 recovery shell 并在日志明确提示；x86_64 ELF 由模拟器上 rootfs 自带 glibc 原生执行（无 qemu-user / box64）。
3. **`apt` 生态防坑规则**：
   - 强制排除列表：`libc6 libc6-dev libgcc-s1 libstdc++6 libcrypt1 gcc-14-base`（始终使用随包打过无文件映射补丁的底层库，避免 ABI 错位崩溃）。
   - 解包软链代偿：`.so` 软链展平为副本或解析表，`bin/` 下命令软链生成薄包装脚本。
   - **禁止调用 `/system/bin/*`**：默认 `PATH` 仅包含 `$BSH_SYSROOT/bin` 与 `$BSH_SYSROOT/usr/bin`，避免误触发系统原生 OHOS 二进制与自带 `musl` 冲突崩溃。

---

## 6. 给本地 Coding Agent 的分阶段执行与验收标准

请本地 Agent 严格按以下 4 个 Milestone 顺序推进，**每个 Milestone 必须通过对应验收门禁后再进入下一阶段**：

### Milestone 1：极简 Vulkan + `libghostty-vt` 渲染闭环（目标代码量 < 2,500 行）
- **任务**：
  1. 交叉编译 `libghostty_vt.a`（`aarch64-linux-ohos` / freestanding 或 musl）。
  2. 搭建 `ohos-rs` Workspace 与极薄 ArkTS `XComponent` 外壳。
  3. 用 `ash` 实现 `vkCreateSurfaceOHOS` + Swapchain + 2-Pass Instanced Glyph Atlas 渲染器，接入 `libghostty-vt` 脏行输出。
- **验收门禁**：
  - `ohos-rs` N-API 边界冒烟测试通过（ArkTS ↔ Rust 双向数据往返与 XComponent 生命周期回调无 Panic/崩溃）。
  - 真机稳定 120fps 渲染彩色 ANSI 测试脚本（`vttest` / 24-bit TrueColor 渐变 / CJK + 编程连字）。
  - 静态画面 GPU 占用为 0%；`cargo clippy -- -D warnings` 零警告。

### Milestone 2：原生交互体验与本地 `.so` 命令跑通
- **任务**：
  1. 补齐随包静态依赖 `.so` 的 `fork + dlopen` 最小验证（验证多进程隔离与入口符号直调可行性）。
  2. 补齐 ArkTS 原生 IME 组合输入、双指缩放、虚拟按键栏（`Ctrl`/`Alt`/`Esc`/`Tab`/方向键/滑动光标）与多标签隔离。
  3. 实现 C11 `procmgr` + `softpty`，接入交叉编译的 `libmksh.so`、`libtoybox.so`、`libsshcore.so`（dropbear）。
- **验收门禁**：
  - 打开终端默认直接进入 `mksh`（完整支持 `|` 管道、`>>` 重定向、带空格 `export` 与 `Ctrl+C` 信号中断）。
  - 可直接通过内置 `ssh` 连接远端 Linux 主机流畅运行 `nvim` / `tmux` / `htop`。

### Milestone 3：Termux 级 `elfloader` + `shim` + `apt` 生态闭环
- **任务**：
  1. 实现 `caps` 能力探测（`fork`/`exec`/`jit`）、条件性 `elfloader`、无文件映射补丁版 `glibc 2.43` 与 `shim` 家族。
  2. 集成原生 HTTPS `apt` 引擎（默认 `https://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports`，`resolute`，`main universe`）。
- **验收门禁**：
  - `apt update && apt install htop jq tmux git` 全程无报错。
  - **有 JIT 设备**（`caps.jit == true`）：通过 `elfloader` + 补丁版 `glibc 2.43` 以原生速度（非 QEMU）正常运行上述工具。
  - **无 JIT 设备**（`caps.jit == false`）：不提供 QEMU 兜底，回退 recovery shell；上述工具不可用。
  - 软链密集场景（`npm install` / `pip install` / `git clone`）通过 `fs_shim` 验收测试。

### Milestone 4：前沿差异化能力（Modern Terminal Features）
- **任务**：
  1. 接入 `libghostty-vt` 的 **OSC 133** 事件，实现移动端命令块（Block）长按复制输出与折叠。
  2. 接入 **Kitty Graphics Protocol**（`libghostty-vt` 内置 Wuffs 解码 → Vulkan 纹理上传）与 **Kitty Keyboard Protocol**。
  3. 接入 **OSC 52 / OSC 5522** 系统剪贴板同步与正则 Hints 触屏点击。
- **验收门禁**：
  - 终端内可直接渲染高清 Kitty 图像；命令块交互与外接蓝牙键盘快捷键全链路通过真机测试。
---

## 2026-11-28 运行时边界更新

- **仅支持 Ubuntu 26.04.1 LTS（resolute，glibc 2.43）rootfs**：arm64 真机使用补丁版 `glibc 2.43`（`ohos-2.43`），x86_64 模拟器直接使用 rootfs 自带 glibc（模拟器允许文件映射可执行页）。
- **QEMU-user 兜底已删除**：所有受支持设备均具备 `prctl-rwx`；无该能力的设备只能进入 recovery shell。包体因此减少约 7.6MB。
- 启动日志打印 `guest runtime: Ubuntu 26.04.1 <arch> / glibc 2.43`，不可用时显示 `none` 并回退 recovery mksh。
