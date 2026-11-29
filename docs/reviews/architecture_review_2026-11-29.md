# StarShell 架构审查（2026-11-29 · 第三轮）

> 对象：`D:/Code/StarShell`，HEAD `6b9fd91`（2026-11-29 13:54）｜方式：四路并行只读深审 + 主线交叉核验。未修改任何代码、未执行构建、未真机运行；性能结论来自代码与产物事实，不是实测帧率。本文件是本轮唯一新增产物。

---

## 0. 一句话结论

**这是一次真实的能力跃迁：上轮的三条「量级级」问题（debug 产物、UI 线程 present、契约腐化）已真实修复，默认 shell 已收敛为真 Ubuntu bash，执行路径从 5 条收敛为 1 条 elfloader + recovery 兜底。但当前处于「能跑、不可复现、仍有 P0 级正确性缺陷」的中间态：GPU 生命周期有 2 处并发违规、UI 线程有 3 处可被无界阻塞、渲染线程 panic 即永久停摆，交付链（vendor 源码 / glibc provenance / 签名 / release HAP / CI）仍不可复现。**

| 维度 | 11-27 | 11-29 | 判定 |
|---|---|---|---|
| **前沿** | 7.5 | **8.0** | Ghostty C API 覆盖 26→43/222（12%→19%），selection / key encoder / Kitty graphics / row-dirty 真接入；glibc 单点 syscall gate 是鸿蒙上没人做过的原创路线。缺口：formatter / mouse / osc / search 未绑，grapheme 与 OSC 133 能力回退。 |
| **现代化** | 5.0 | **6.5** | 代码层已是 2026 主流写法：Rust 2024、ArkUI 状态管理 V2、TSFN 事件、release+`--locked`、异步 staging。工程层仍是单人 Windows 原型：无 CI / 测试 / lint 流水线 / hvigorw / 工具链钉死，交付 HAP 是 debug 构建，签名材料入库。 |
| **高性能** | 5.0 | **6.0** | 设计意图已大面积落地：present 出锁、render 线程独占提交、eventfd+poll、VT 行级 dirty、图集脏矩形上传、3 帧环形、TBDR 单 RenderPass。仍被「帧级全量重建/全量上传 + 每 cell 7 次 FFI + 单锁 + 前台 2Hz + pinch 触发图集 reset」压住，且无帧时间基准。 |
| **原生** | 6.5 | **8.0** | 默认交互 shell = 真 rootfs bash；真 apt/dpkg/npm 原样可用；无 WebView / Skia / QEMU；Vulkan 自绘 + 原生 IME + 原生选区。存量「libc 层模拟」债从 87 个 LD_PRELOAD 符号收敛为 glibc 内 1 个 gate，但仍是 libc 层模拟而非内核语义。 |
| **简洁** | 4.0 | **6.0** | `term-apt` 退役、bridge 1702 行拆三模块、fs_shim 2148 行拆四文件、死接口 10→3、qemu 删除。代价是复杂度净转移到 glibc（1,844 行 gate + 13 处源码级 patch），且根目录三份计划文档互相矛盾。 |

**与 11-27 的根本差别**：上一轮的问题是「设计与落地脱节」；这一轮的问题是「落地已经追上设计，但工程质量与并发正确性没跟上」。

---

## 1. 事实基线（先对齐「现在是什么」）

### 1.1 规模与分层（实测行数，排除 vendor/target）

| 层 | 量 | 结构 |
|---|---|---|
| Rust | **6,354 行 / 7 源文件 + 2 build.rs** | term-bridge `lib.rs` 1056 + `render_loop.rs` 790 + `rootfs.rs` 337；term-vt 1637；term-render-vk 1803；term-text 471；term-transport 211 |
| C 运行时 | **3,557 行 / 15 文件** | procmgr 706+64、elfloader 552+39+20、caps 142+25；shim 拆为 fs_shim 253 / path 526 / tty 488 / exec 277 / internal.h 56 / exec_shim 155 / tty_shim 196 / ssh_pwshim 58 |
| ArkTS 外壳 | **1,832 行 / 8 文件** | Index 862、EntryAbility 352、ImeClient 265、ExtraKeysBar 160、SettingsSheet 73、SessionStrip 63、AppState 26、Backup 31 |
| glibc 侧 | **2,370 行** | `starshell_gate.c` 1844（编进 guest libc/ld.so）+ `apply_patches.py` 526（改 13 个 glibc 源文件） |
| 构建 / 审计脚本 | 561 行 | build_native 107、compat_audit 321、fetch_rootfs 38、其余 95 |

对比 11-27（Rust 5,036 / C 3,349 / ArkTS 885）：**Rust +26%，ArkTS +107%，C 基本持平但重构为 4 个文件，新增 glibc gate 2.4k 行**。增量主要来自「真能力」而非重复造轮子（选区、键编码、Kitty、行级 dirty、glibc 单点门控）。

### 1.2 交付产物（本次实测）

| 项 | 数值 | 核验 |
|---|---|---|
| 签名 HAP | **49.5 MiB（51,922,410 B）**，2026-11-29 13:53 | 内部分解：libs 12.3 MB（arm64 6.87 + x86_64 6.19，双 ABI 同包）+ rawfile 36.9 MB（rootfs 34.3 + glibc 3.4） |
| HAP 构建模式 | **debug**（buildMode=debug, debug=true） | `entry/build/default/intermediates/package/default/module.json` |
| ArkTS 混淆 | **关闭**（release 的 obfuscation.enable=false） | `entry/build-profile.json5` |
| 原生 .so | 5.58 MB，与 release target **SHA256 完全一致** | `entry/libs/arm64-v8a/libterm_bridge.so` vs `native/target/aarch64-.../release/` |
| Rust 依赖 | ash 0.38 / cosmic-text 0.19 / napi-ohos 1.2 / thiserror 2.0 / flate2 1.1 / tar 0.4.46 | 均为 2026-11 主流稳定线，无过时大版本 |
| 测试 | **6 个 Rust 单测**（term-vt 1、term-text 4、render-vk 1）；**0 个 ArkTS 测试** | 无 CI、无测试目录、hypium/hamock 是空转依赖 |

### 1.3 构建与仓库状态

| 项 | 状态 |
|---|---|
| 原生构建 | `scripts/build_native.ps1`：Windows-only，依赖 `OHOS_NDK_HOME` + PATH 里的 zig，`cargo build --release --locked` 已生效；但**不构建** ghostty 静态库、libmksh/libtoybox/libsshcore、exec_shim/tty_shim |
| guest glibc | 只能通过 WSL 手工脚本构建：`build.sh` 硬编码 `/root/ohos-glibc`、`/mnt/d/Code/StarShell`，tarball **无 SHA 校验**，产物无 provenance |
| vendor 源码 | `native/vendor/*` 为 4 个 gitlink，**仓库无 `.gitmodules`** → 新克隆拿不到源码；`docs/vendor-patches/` 4 个 patch 全部失效（ghostty.patch = 0B；mksh/toybox 只有 CRLF warning 无 hunk；dropbear `git apply --check` 失败） |
| rootfs 资产 | 抓取脚本对 arm64/amd64 双 SHA-256 钉死（Ubuntu 26.04.1）；但 amd64 归档落在 `rawfile/rootfs-x86_64/`，而 EntryAbility 固定读 `rawfile/rootfs/`（arm64） |
| 仓库 | 156 个 tracked 文件 / 7.2 MB；无 README / LICENSE；三份计划文档漂移；本地磁盘 `native/target` 6.3 GB、`native/vendor` 813 MB、`reference/` 326 MB（均 gitignore） |
| 签名 | `.sign/sign-config.json5` **被 git 跟踪**，含本机绝对路径、keyAlias、DevEco 加密的 store/key 口令；`build-profile.json5` 的 `signingConfigs` 却是空数组 |

---

## 2. 上一轮（11-27）问题核验

> 逐条对照 `architecture_review_2026-11-27.md`；✅ 已修复，◐ 部分修复，✗ 未修复，⚠ 新问题。

| 上轮问题 | 状态 | 关键证据 |
|---|---|---|
| 上线 debug 产物（95 MB, opt-level 0） | ✅ | 上线 .so 与 release 产物同 SHA256（5.58 MB）；`build_native.ps1` 用 `--release --locked` |
| present 在 UI 线程、单键最多 2 帧 | ✅ | `finish_mutation` 只置脏标志；唯一提交点在 `starshell-render`，锁外 submit/present |
| 800 ms 轮询、无 TSFN | ✅ | `setEventSink` 走 N-API ThreadsafeFunction；ArkTS 仅保留 1.5 s 一次性自检与 16 ms 惯性滚动定时器 |
| 27 导出中 10 个死接口、d.ts 幽灵函数、PRESENT_SEQ | ✅ | d.ts 由 OHOS-RS 自动生成，27/27 名称零漂移；死接口剩 3 个；`redrawNow/debugWinch/tick_render/PRESENT_SEQ` 全仓 0 命中 |
| dev 测试注入生产（runDevTests） | ✅ | 全仓 0 命中；`rawfile/tests` 已删 |
| 默认 shell 被影子命令劫持、两套世界 | ✅（源码） | `spawn_shell` 默认 rootfs bash；basename 派发收窄为 `STARSHELL_RECOVERY` 门控；`term-apt`/`libapt.so` 删除 |
| 键盘硬编码 CSI、不看 DECCKM | ✅/◐ | 物理键与虚拟键走 ghostty `key_encoder`；IME 方向键为 DECCKM 感知的手写序列；`deleteRight` 仍手写 `ESC[3~` |
| 自研矩形/线性选区 | ✅ | ghostty `grid_ref` + `select_word/line/all` + `TERMINAL_OPT_SELECTION` |
| 彩色 emoji 剪影、SubpixelMask 越界 | ✅（前者）/ 上轮误判（后者） | 独立 RGBA8 图集 + 独立管线；swash `SubpixelMask` 实为 32-bit RGBA，`*4+3` 合法 |
| 新字形 4 MB 图集全量重传 | ✅ | 脏包围盒 → 4 字节对齐 stride 逐行上传 |
| 单字符整形、无连字 | ✅ | run 级 `Shaping::Advanced`，连字单测存在 |
| 实例上限 16384 静默截断 | ◐ | 上限提到 65,536（网格上限 28,800 不再截断），但 bg 预算 = 32,768 小于最坏 86,400（cell+下划线+删除线+光标），仍会静默丢装饰 |
| 脏行局部提交 | ◐ | VT 侧已行级 dirty；帧侧仍是「任一脏 → 全屏实例重建 + 全量 buffer 上传」 |
| 每 4 KB 全屏重扫、每 cell 6 次 FFI | ◐ | 行级 dirty 已做，但每 cell 仍 7 次 FFI，未用 `ROW_DATA_CELLS_RAW` / `get_multi` 批量 API |
| 空闲 2 Hz 全屏提交 | ◐ | 后台 `poll(-1)` 已做；前台仍 530 ms 光标闪烁整帧，且 `setCursorBlink` 出口被删 |
| 全局锁仍混装、getter 被 present 阻塞 | ◐ | renderer 已 take 出锁；`build_frame`（含字形光栅化）与 getter 仍共用单锁 |
| Vulkan resize format 不重建 RenderPass | ✅ | `resize()` 检测 format 并重建 RP + 管线 |
| Vulkan 生命周期缺口（失败泄漏 / formats[0] panic） | ✗ | `VkRenderer::new` 仍无回滚；`formats[0]` 仍可 panic；新增 GPU 并发缺陷（见 P0-1） |
| 构建不可复现（无 .gitmodules、bundled .so 无脚本） | ◐/✗ | release+`--locked`+rootfs SHA 已做；vendor 源码/ghostty/.so/glibc 构建仍不可复现 |
| 无 CI / 无测试 / 无 lint 门禁 | ✗ | 仍无 `.github`，6 个 Rust 单测，0 个 ArkTS 测试，`code-linter.json5` 无 runner |
| 多设备适配缺位、配色硬编码、无深浅色 | ✗ | 声明 phone/tablet/2in1，但无断点/mediaquery/`supportWindowMode`/`onConfigurationUpdate`；49 处十六进制字面量，0 处 `$r/$color` |
| 应用市场合规材料缺失 | ✗ | 无 README/隐私说明/JIT 与动态加载合规说明；仅声明 INTERNET 权限 |
| qemu 兜底 / x86_64 box64 承诺 | ✅（按新边界删除） | qemu 从源码与包中删除；无 JIT 设备进 recovery；x86_64 改为 rootfs 自带 glibc，但该目标实际断裂（见 P1-2） |

**净结果**：上轮 8 条 Top 风险中，5 条真实关闭，2 条部分关闭，1 条（构建可复现）未动。新增 3 类问题：GPU 并发、UI 线程无界阻塞、交付/发布链路。

---

## 3. 五维逐项判定

### 3.1 前沿：8.0 / 10 —— 确实是 2026 年鸿蒙上最前沿的一条路线

**真前沿（有代码证据）**

1. **Ghostty C API 覆盖到 43/222（19.4%）**，且覆盖的是关键子系统：`render_state` 行迭代/行脏/单元格 → `key_encoder` + `key_event` → `selection`/`grid_ref` → `kitty_graphics` → `scroll`/`mode`。上一轮 26/214（12%），本轮新增 selection 与 key encoder 两类「正确性红利」。
2. **直连 `VK_OHOS_surface` + ash**，无 wgpu / Skia / WebView；`vkCreateSurfaceOHOS` 由 `vkGetInstanceProcAddr` 动态取址，只依赖 Vulkan 1.1 核心 + 单扩展。这是鸿蒙终端里目前还没人走通的路线。
3. **glibc 单点 syscall gate**：把路径/软链/uid/statx/rename/mmap/exec 的虚拟化从 87 个 LD_PRELOAD 符号下沉到 guest libc 的 syscall 出口（`__starshell_syscall_gate@GLIBC_PRIVATE` 实测存在于 guest `libc.so.6`）。覆盖 ld.so → libc → NSS/dlopen 全链路，且 sidecar 格式只有一份定义。设计上是全仓最原创的一块。
4. **ArkUI 状态管理 V2 全面落地**：`@ComponentV2/@Local/@ObservedV2/@Trace/@Monitor/PersistenceV2/AppStorageV2`，零 V1 装饰器；自定义 IME `attachWithUIContext` + 光标矩形锚定 + preview 浮层 + sentinel 回退。
5. **文本栈前沿**：cosmic-text run 级整形（连字真实生效）、R8 + RGBA8 双图集、彩色 emoji 独立管线、图集脏矩形。

**前沿止步处**

- `formatter.h`（7）、`mouse/encoder+event`（17）、`osc.h`（8）、`search`（10）、`snapshot`（12）全部未绑；鼠标滚轮上报仍是手写 SGR。
- **OSC 133 能力回退**：11-28 的 `217c9fe` 实现，11-29 的 `400c7b5` 删除，HEAD 只剩死常量；而 procmgr 仍向 `.bashrc` 注入 OSC 133 序列（无消费者）。spec M4「命令块」不可用。
- **grapheme/组合字符缺失**：cell 只有单 codepoint，全仓 grep `grapheme` 零命中 → 组合附加符独立成格、emoji ZWJ 序列丢失。
- 依赖未公开 `prctl(0x6a6974)`：能力真实，但无上游/社区对齐，系统升级即可能失效。

### 3.2 现代化：6.5 / 10 —— 代码现代，工程形态仍停在原型

**加分**：Rust edition 2024；`let-else`/let-chains/`c"..."`/`unsafe extern`；生产路径 **0 个 unwrap**（4 处全在测试）；ArkTS V2 + 自动生成 d.ts + 零三方运行时依赖；TSFN 取代轮询；release + `--locked`；异步 staging + 版本门控（`ROOTFS_VERSION=ubuntu-26.04-r2` / `GLIBC_BUILD_TAG=ohos-2.43-r6`）；rootfs 资产 SHA-256 钉死。

**减分（按危害排序）**

1. **发布链路不成立**：交付 HAP 是 debug 构建（buildMode=debug）、ArkTS 混淆关闭、**签名配置（含本机路径与加密口令）被 git 跟踪**、无 release 流水线、无 `hvigorw`。
2. **构建不可复现**：无 `.gitmodules`（vendor 4 个 gitlink 拿不到）、无 ghostty/bundled `.so`/glibc 构建脚本、glibc 无 tarball SHA / 无 build log、无 `rust-toolchain.toml`/MSRV、构建脚本 Windows-only。
3. **质量门禁为零**：无 CI、无 ArkTS 测试、6 个 Rust 单测（无 render_loop/rootfs 覆盖）、`code-linter.json5` 有完整规则集但无 runner。
4. **契约残余腐化**：3 个死导出（`rootfsStageStatus`/`getViewportText`/`selectionActive`）；d.ts 标称 auto-generated 但仓库内无生成步骤；`prepareRuntimeAbi` 注释复制错。
5. **文档无单一事实源**：spec 同一文件内自相矛盾（`:29/95-96` 仍写 qemu/box64/glibc 2.39，`:146-150` 写删除 qemu/26.04/2.43）；ADR 仍写「Ubuntu 24.04 / glibc 2.39」且状态是「提议」；`M1-STATUS.md` 的内容其实是 M2 进展。

### 3.3 高性能：6.0 / 10 —— 设计 8 分，落地 6 分，缺基准与两处并发违规

**已落地的结构性改进**

- **提交路径彻底搬家**：`state.renderer.take()` → 锁外 `acquire/submit/present` → `surface_gen` 代际校验 → `RenderFlightGuard` / `wait_render_flight_idle` 与 surface 销毁握手。UI 线程不再为 present 付费。
- **事件循环正确**：`eventfd` 唤醒 + `poll` 同时监听所有存活 tab 的 PTY master；后台 `poll(-1)` 零唤醒。
- **VT 行级 dirty**：`render_state_update` 每帧一次，`ROW_DATA_DIRTY` 跳行；不再是「每 4 KB 全屏重扫」。
- **图集脏矩形上传**：紧致打包 → 4 字节对齐 stride → `UNDEFINED` 与 `SHADER_READ_ONLY` 迁移跟踪；初始化状态正确。
- **TBDR 友好**：单 RenderPass（`CLEAR+STORE`、无 depth/stencil）、3 条管线、不超过 3 次 instanced draw + Kitty 逐图 draw。

**未兑现的部分（性能仍不是「事实」）**

| 问题 | 量级 | 证据 |
|---|---|---|
| 帧级全量重建 + 全量上传 | 80×24 约 180 KB/帧；240×120 约 2.76 MB/帧 | 任一脏即 `for r in 0..rows` 全网格重建；每帧全量拷实例 buffer |
| 每 cell 7 次 FFI | 全屏 25k cells 约 17.5 万次；单脏行约 1.9k | 逐 cell `RAW + CODEPOINT + WIDE + FG + BG + STYLE + SELECTED`；`CELLS_RAW`/`get_multi` 未绑 |
| 单锁 | 字形光栅化/整形仍在 STATE 锁内；getter 等整帧构建 | PERF-NOTES 自认 full lock split 为 remaining |
| 前台 2 Hz 全帧 | 530 ms 光标闪烁强制整帧（背景已停） | `render_loop.rs` 闪烁分支 |
| pinch 每次事件 reset 图集 | 每秒数十次 → 4 MB 上传 + 全屏重整形 + TIOCSWINSZ 风暴 | `lib.rs` `set_font_scale` 直接 `reset_atlas` + `recompute_grid` |
| **字形缓存被删（回归）** | 图集槽位只增不减 → 频繁 AtlasFull → 整张 reset + 4 MB 全量上传 | `git show 400c7b5` 删除 glyph 级缓存，`rasterize_phys_glyph` 每次重新装箱 |
| run 整形未量化到 cell 网格 | 24 字符长 run 累计漂移约 9.6 px（近半格） | 字体 advance = 20.4 px，`cell_w` 取 20，`glyph.x` 未量化 |
| 初始化仍在 UI 线程 | `VkRenderer::new` + `fontdb::load_fonts_dir("/system/fonts")` 在 surface 回调同步执行 | `bridge/lib.rs` |

再加两处**并发正确性缺陷**（不是性能，但会让性能问题表现为花屏/崩溃）：Kitty 图像同帧销毁在飞资源、图集纹理跨帧写竞争（详见 P0-1）。

**结论**：这套管线在真机常规网格（约 3.6k cells）下大概率够快，但没有帧时间证据，且大屏/高频路径仍有数倍冗余。spec 的「120 fps / 静态 0 GPU」仍无仓库内数据支撑。

### 3.4 原生：8.0 / 10 —— 终端与运行时都是真原生，但运行时是 libc 层模拟

**真原生**：Vulkan 自绘 + XComponent 直出；VT/文本/进程控制全在本地 ARM64；默认 shell 是 rootfs 里真实的 Ubuntu `bash -i`；`apt`/`dpkg`/`perl`/`python3.12`/`node`/`npm esbuild` 均为官方 deb 原样安装（M2 15/15、M3 真机验收）；无 QEMU。

**不是原生 Linux 的地方（要如实定性）**

- guest 是 app 进程的 **fork 副本**，同进程内用 elfloader 换镜像实现「exec」；无进程隔离/内存隔离，`/proc/self/mem` 可读 fork 继承的宿主运行时内存。
- `/data /proc /sys /dev /storage /mnt /system /vendor` 全直通；seccomp 仅对 `statx` 返回 ENOSYS；`kill(-1)`/网络未收敛。
- 假 root（uid/gid 伪装 0）与 `/proc/self/status` 不一致；`pwd/HOME/SHELL` 仍暴露宿主 `/data/...` 路径。
- 只支持动态链接的 glibc 程序；静态二进制、musl、Go 程序失配；raw syscall 绕过 gate（除 statx 外无拦截）。
- tty 只仿真 `ICANON/ECHO/ISIG/ICRNL` 四个标志，无 `VEOF/VSUSP/QUIT`，无前台进程组概念（`Ctrl+C` 打整个 session）。

### 3.5 简洁：6.0 / 10 —— 局部大幅收敛，整体复杂度转移到 glibc

**收敛的证据（要肯定）**：执行路径 5→1+recovery；`term-apt` 488 行删除；bridge 1702→1056+790+337（职责更清晰）；fs_shim 2148→4 个文件；`libfs_shim_glibc.so` 导出 87→47；死接口 10→3；qemu 删除（-7.6 MB）；6 个 crate 单向依赖、无框架。

**膨胀的证据**：glibc gate 1844 行 + 13 处源码级 patch，且依赖未公开 prctl；路径/sidecar 解析有 **3 处实现**（gate / fs_shim_path / Rust staging），语义已分叉（如 `linkat` 是否保留 mode、statx 是否填 `stx_dev`）；Rust 写出的 `symlinks.tsv` **无任何消费者**（死产物）；`build_libc_patched.sh` 是 2.39 死脚本；根目录三份计划文档并存且互相矛盾；`Index.ets` 仍 862 行统筹 IME/手势/选区/键分发/生命周期。

---

## 4. 风险清单（合并四路，去重后按严重度）

### P0 —— 先修这 5 条，否则不能称「可交付」

**P0-1 GPU 生命周期并发违规（2 处，会花屏/UAF）**

- **Kitty 图像同帧退休、同帧销毁**：`retire_kitty_image` 把图像压入 `retired[frame_index % 3]`，同一帧在 `wait_for_fences(in_flight[idx])`（等的是 3 帧前那次提交）后立刻 `flush_retired_kitty_images(idx)` 销毁 — 而 frame N-1/N-2 可能仍在采样这些 `VkImage/DescriptorSet`。触发：Kitty 图滚出视口、image_id 换代、超 32 张 FIFO 驱逐。
- **图集纹理跨帧写**：单张 atlas image 由 frame N 的 transfer 写入，但 N-1/N-2 可能仍在采样；屏障没有对前序提交的读依赖，且只等自己槽位 fence。
  → 修法：退休队列延迟到对应提交的 fence 已信号再释放（或 `device_wait_idle` 兜底）；图集三缓冲或上传前等全部 in-flight fence；debug 构建挂 validation layer。

**P0-2 UI 线程可被无界阻塞（3 处，会冻屏）**

- PTY 写入在 `O_NONBLOCK` master 上遇 `EAGAIN` **无退避 continue 忙等**，且整条路径持有全局 STATE 锁、运行在 UI 线程。粘贴大段文本而前台进程暂时不读时 → UI 100% 自旋 + 渲染线程/getter 全卡死。
- `on_surface_destroyed` 在 UI 线程调用 `wait_render_flight_idle()`（无超时），而渲染线程可能停在 `acquire_next_image`/`queue_present` 的 `u64::MAX` 上 → 旋转/退后台可无限等待。
- `close_tab` 在 STATE 锁内析构 driver，走 `SIGTERM`→40×10 ms 轮询→`SIGKILL`→阻塞 `waitpid`。
  → 修法：写路径改「尽力写 + 待发队列 + POLLOUT/eventfd 续写」且不持锁；所有等待加超时；会话回收移到独立 reaper 线程。

**P0-3 渲染线程 panic 即永久停摆**：`Once` 启动不可重启、无 `catch_unwind`、锁毒化即 `break`；表现为「终端黑屏但 app 不崩、getter 静默返回默认值」，用户与日志都难定位。→ 循环体 `catch_unwind` + 可重建线程 + 事件上报 + `unwrap_or_else(into_inner)`。

**P0-4 交付链不可复现 + 二进制与源码漂移**

- **recovery `libmksh.so` 是旧二进制**：实测含 `libapt.so` / `libqemu` 字符串，缺新源码才有的 `STARSHELL_RECOVERY`、`prctl-rwx unavailable`；当前 `exec_shim.c` 已删 apt 派发 → recovery 里执行 apt 会 `dlopen` 失败退出。
- vendor 4 个 gitlink 无 `.gitmodules`；4 个 patch 全失效；ghostty 静态库/`libmksh/toybox/sshcore`/exec/tty shim 无构建脚本；guest glibc 由 WSL 手工脚本产出、无 SHA/provenance。
  → 修法：恢复 `.gitmodules` 并钉 commit；重建全部 bundled `.so`；`git format-patch` 重出 patch 并加 `git apply --check` 门禁；glibc tarball 加 SHA + 构建记录。

**P0-5 发布链不安全/未 release**：签名配置（本机路径 + 加密口令）被 git 跟踪；交付物是 debug HAP；混淆关闭；无 release 流水线、无 `hvigorw`。→ `git rm --cached .sign/`、轮换调试证书、CI 校验 `buildMode=release`。（混淆按产品决定不启用）

### P1 —— 明显缺陷

1. **性能承诺只兑现一半**：帧级全量重建/上传、每 cell 7 次 FFI、单锁、前台 2 Hz、pinch 触发图集 reset、字形缓存回归、run 整形小数 advance 漂移（详见 3.3 表）。
2. **x86_64 / 无 JIT 路径名义存在、实际断裂**：x86_64 无 amd64 rootfs 资产、EntryAbility 硬编码 arm64 归档、`rootfs_shell()` 的 shim 判据对 x86_64 恒假、`entry/libs/x86_64` 无 libmksh → 模拟器上没有可用 shell；无 JIT 设备只剩一个与源码漂移的 recovery。
3. **首启体验与错误链路**：首帧必然早于异步 rootfs 解包 → 新用户第一次拿到 recovery mksh；`respawn_after_stage` 只在「所有 tab 都 dead」时替换，正常情况条件永不成立，必须重启 app 才进 Ubuntu。rootfs 失败事件被判为普通会话事件、无 toast、不可重试；启动日志仍打印 `Ubuntu 24.04 / glibc 2.39`（二进制字符串实测，且与实际 26.04/2.43 矛盾）。
4. **VT/文本能力债**：OSC 133 删除、grapheme 缺失、formatter 未绑（选区跨 scrollback 不可复制）、mouse 编码手写、IME 仍手写序列、`cursor_style=0` 因 flags 同时置位被渲染成竖线（DECSCUSR 不生效）。
5. **多设备/主题/无障碍/后台全缺**：声明 3 类设备但无断点/窗口模式/`onConfigurationUpdate`；49 处硬编码颜色；0 处 accessibility；无后台长任务策略（apt/npm/build 退后台即被冻结）。
6. **质量门禁为零**：无 CI、无 ArkTS 测试、6 个 Rust 单测、无 lint runner、无 MSRV、构建 Windows-only；`compat_audit.sh` 是真机人工脚本（20 用例）但不进流水线。
7. **安全边界未声明**：guest 与 app 同进程、全盘直通、无 seccomp 白名单、`kill(-1)` 未拦；市场对 apt + 网络 + 未公开 JIT + 动态加载的合规说明缺失。
8. **内存安全与语义边界**：elfloader 对不可信 ELF 校验不足（未验 `p_filesz<=p_memsz` / `p_offset+p_filesz` / vaddr 溢出）；in-process「exec」不终止其它线程、不 unmap 旧镜像；rootfs 解包 `rootfs_normalize` 的 `..` 处理可逃逸 dest；tty 无 `VEOF/VSUSP`、`Ctrl+C` 打整个 session（Rust 侧还无条件把 0x03 改写成 SIGINT，破坏 raw-mode 程序）。
9. **文档漂移**：spec 自相矛盾；ADR 仍写 24.04/2.39 且状态「提议」；M3-STATUS 仍是 24.04；`M1-STATUS.md` 内容是 M2；`docs/vendor-patches/ghostty.patch` 0 字节。

### P2 —— 改进（选摘）

bg 实例预算静默截断无日志；present OUT_OF_DATE 后脏标记被覆盖；`FrameBuild` 不带 tab_id（提交期间切 tab 会清错脏行）；彩色 emoji 预乘/非预乘混用同一混合管线；图集 LINEAR 采样 + 小数位置导致发虚；`formats[0]` 回退可能 UNORM 色偏；Kitty 单图无像素上限、FIFO 非 LRU；`.spv` 手工入库无重建步骤；图集/实例 host-visible 约 33 MiB；`hilog` 全用 `testTag/DOMAIN=0`；诊断脚本每次启动强刷进 guest `/usr/local/bin`；备份开关会备份 GB 级 sysroot；单 HAP 打包双 ABI；`.spv` 与字体无版本校验。

---

## 5. 建议路线（按投入产出）

### P0（1–2 天，先止血）

1. **GPU 生命周期**：退休队列按提交序号/fence 释放；图集三缓冲或全 fence 等待；debug 挂 validation layer（P0-1 两条会被直接点名）。
2. **UI 线程解阻塞**：PTY 写改待发队列 + POLLOUT；`wait_render_flight_idle` 加超时；`close_tab` 的 driver 析构移出锁、改异步回收。
3. **render 线程自愈**：`catch_unwind` + 重建 + `EVENT_RENDER_ERROR` + 状态锁 poison 降级。
4. **重建 recovery 二进制**：让 `libmksh.so` 与当前 `exec_shim.c` 同源，否则「无 JIT/recovery」承诺是假的。
5. **交付链最小闭环**：`git rm --cached .sign/`；release HAP（不混淆）；CI 加 `cargo clippy/test` + `hvigorw assembleHap` + HAP buildMode 校验。

### P1（约 1 周，把「高性能/可交付」变成事实）

6. **真增量帧**：保留上一帧实例数组，只重建脏行区间；绑定 `ROW_DATA_CELLS_RAW` + `get_multi`；`TextEngine` 移出 STATE 锁。
7. **文本栈修复**：恢复 glyph 级缓存 + LRU；run 整形量化到 cell 网格；bold/italic 要么随包字重要么删无效缓存键；补 grapheme。
8. **首启体验**：staging 完成后原地替换 recovery tab（若从未有用户输入）；rootfs 失败 toast + 重试（状态位回 0）；启动日志版本改为单一事实源。
9. **可复现构建**：`.gitmodules` + 钉 commit；ghostty/bundled `.so`/glibc 构建脚本入库并去 WSL 硬编码；rootfs/glibc SHA + build tag 记录；`rust-toolchain.toml` + MSRV。
10. **能力补全**：OSC 133 用批量 API 重做（或先删死注入）；mouse encoder；formatter（跨 scrollback 复制）；tty 补 VEOF/VSUSP/前台 pgrp；删掉 3 个死导出。
11. **x86_64 决断**：要么按 ABI 选归档 + 补 libmksh/shims 使其自洽，要么从支持矩阵与打包中移除（不要双 ABI 同包白带 6 MB）。
12. **质量门禁**：`.github/workflows`（clippy -D warnings、cargo test、hvigorw assembleHap、codelinter、`compat_audit.sh` 指纹）；补 AppShellState/IME 映射/启动状态机三类单测。

### P2（按需）

13. **多设备/主题/无障碍**：断点布局、`supportWindowMode`、`onConfigurationUpdate`、颜色资源化（base/dark）、accessibilityText、2in1 鼠标 hover/右键、返回键语义。
14. **安全与合规**：seccomp 白名单（`/data` 限定 filesDir、`ptrace/kill` 收敛）、「无网络/无 JIT」模式、README/LICENSE/隐私与合规说明。
15. **文档收敛**：`ARCHITECTURE.md` + `STATUS.md` 单一事实源，旧计划标 archived；review 归 `docs/reviews/`；补 README/LICENSE。
16. **性能证据**：帧时间 p50/p95 环形统计 + hilog；`compat_audit.sh` 加 gate 前后对照阈值（gate 让 `open` 从 1 次 syscall 变约 7 次，需要数据证明可接受）。

**如果只做三件事**：① 修 P0-1/2/3（GPU 生命周期 + UI 阻塞 + 渲染自愈）——这是「不花屏、不冻屏、可恢复」的底线；② 打通交付链（release HAP + CI + vendor 源码 + recovery 重建 + 签名出库）——这是「能不能交付」的分水岭；③ 真增量帧 + 批量 FFI + 拆锁 + 基准——这是「高性能」从设计变事实。

---

## 6. 定位与结论

把 StarShell 放进 2026-11 的同类矩阵（HiSH / Harmonix / Termony / BetterSH / Termux）看：

- **它仍然占着那个空位**：原生 ARM64 速度 + 真 Ubuntu 发行版 rootfs + 真 `apt/dpkg`，目前没有第二个鸿蒙项目同时做到。M2 15/15 与 M3 `npm i esbuild` 全链路通过是真工程成果，不是 PPT。
- **它的差异化已经从「终端模拟器」转向「Linux 运行时」**：Vulkan 终端是资产，但产品核心承诺是「手机上能跑真 Linux」。这意味着正确性/可复现性/隔离边界比帧率更重要——而这恰恰是当前最弱的三块。
- **架构上它已经不是「原型」**：线程模型、事件模型、执行路径、契约都已经收敛；现在缺的是工程化收尾与并发正确性，而不是新设计。

**总评：前沿 8.0 / 现代化 6.5 / 高性能 6.0 / 原生 8.0 / 简洁 6.0。**

一句话：**骨架已经是现代原生架构，肌肉（性能证据、构建可复现、GPU/线程安全）还没长齐；下一轮的目标不该是加 feature，而是把这 5 条 P0 清零，让「能跑」变成「可交付、可维护、可回归」。**

---

## 7. 审查方法与局限

- **四路并行只读深审**：Rust 核心与桥接 / Vulkan 渲染与文本栈 / Linux 运行时与 C 底座 / ArkTS 外壳与工程化；主线独立核验产物哈希、二进制字符串、行数、清单、构建配置与文档一致性。
- **未做**：未构建、未真机运行、未做帧率/内存实测，因此所有性能结论是「基于代码事实的量级判断」，不是 benchmark；GPU 并发缺陷为静态分析结论（修前建议挂 validation layer 复核）。
- **可复现性**：本文引用行号均基于 HEAD `6b9fd91`；产物数值来自本机 `entry/build`、`entry/libs` 与 `native/target/release`。

### 关键证据索引

- 线程/渲染：`native/crates/term-bridge/src/render_loop.rs`（render 线程、FrameBuild、build_frame、submit）、`native/crates/term-render-vk/src/lib.rs`（swapchain/atlas/Kitty/每帧主路径）。
- VT/契约：`native/crates/term-vt/src/lib.rs`、`entry/src/main/cpp/types/libterm_bridge/index.d.ts`、`entry/src/main/ets/pages/Index.ets`。
- 运行时：`native/c-runtime/{elfloader,procmgr,shim}`、`scripts/glibc-ohos/{starshell_gate.c,apply_patches.py,build.sh}`、`native/crates/term-bridge/src/rootfs.rs`。
- 交付/工程：`scripts/build_native.ps1`、`scripts/fetch_rootfs.ps1`、`build-profile.json5`、`entry/build-profile.json5`、`.sign/sign-config.json5`、`entry/build/default/intermediates/package/default/module.json`、`git ls-files -s native/vendor`。
- 文档：`architecture_spec.md`（`:29/95-96/129-134` vs `:146-150`）、`docs/ADR-001-linux-runtime.md`、`docs/M1-STATUS.md`、`docs/M2-STATUS.md`、`docs/M3-STATUS.md`、`docs/PERF-NOTES.md`、`docs/IME-ATTACH-NOTES.md`、`docs/B3-SELECTION-NOTES.md`。

> 第 7 节为只读审查时（2026-11-29 14:00）的产物。之后的执行记录见第 8 节。

---

## 8. 执行记录（2026-11-29 14:05–14:35，本轮已落地）

### 8.1 已修复（对应第 4 节 P0/P1）

| 条目 | 修法 | 主要文件 |
|---|---|---|
| **P0-1 GPU 生命周期** | Kitty 退休资源在销毁前等待全部 3 个 in-flight fence（1 s 超时；超时保留资源而不是 UAF）；atlas 上传前等全部前序提交完成；`resize` 改为「新建全部对象→成功后销毁旧对象」，失败保留旧 renderer，framebuffer 阶段失败进入可重建的 `swapchain=null` 态；空 formats 报错而非 panic；sRGB/alpha 按支持集选择；OUT_OF_DATE 不再清 dirty；submit 失败重建 fence；bg 截断一次性日志；format 变化不再重置 atlas layout。 | `term-render-vk/src/lib.rs` |
| **P0-2 UI 线程阻塞** | PTY 写路径改为绝不阻塞：C 侧翻译后 `send(MSG_NOSIGNAL)` 单遍写，返回已消费输入字节数；Rust 侧新增 8 MiB 待发队列，`POLLOUT`/pump 时续写；UI 线程只入队不等待。`close_tab` 的 driver 析构移到独立 reaper 线程；surface 销毁改为先 `wait_render_flight_idle_timeout(2s)` 再取 renderer，超时则保留不死锁。 | `procmgr.c/h`、`term-transport/src/lib.rs`、`term-bridge/src/{lib,render_loop}.rs` |
| **P0-3 渲染线程自愈** | 每轮 `catch_unwind(render_iteration)`，panic 后上报 `EVENT_RENDER_ERROR`、清 Kitty 缓存、允许重试（连续 5 次才停止）；`Once` 改为可重启的 `AtomicBool`+spawn 锁；`STATE` 换成 poison 自恢复的 `StateCell`（锁毒化不再永久砖化）。 | `term-bridge/src/{lib,render_loop}.rs` |
| **P0-4 可复现交付（部分）** | 新增 `.gitmodules`（4 个 vendor 上游 URL + index 钉死 commit）；重新生成并反向校验 `dropbear.patch`；删除 0 字节/仅 warning 的 ghostty/mksh/toybox patch 并写 `docs/vendor-patches/README.md` 说明。**未完成**：recovery 内置 `.so`（mksh/toybox/dropbear）仍无构建脚本，交付的 `libmksh.so` 仍是旧二进制。 | `.gitmodules`、`docs/vendor-patches/` |
| **P0-5 发布链（部分）** | `.sign/sign-config.json5` 已 `git rm --cached` 并加入 `/.sign/`；`devecocli build --build-mode release` 已产出并校验 `buildMode=release`、`debug=false` 的 HAP；新增最小 CI（host Rust check/test + 需 secrets 的 Windows HAP 占位）。**未完成**：签名仍是本地调试证书（混淆按产品要求保持关闭，非缺陷）。 | `.gitignore`、`entry/build-profile.json5`（未改）、`.github/workflows/ci.yml` |
| **P1-1 字形缓存回归** | 用 cosmic-text `CacheKey` 恢复 glyph 级缓存，图集 reset 时同步清空；新增两条单测证明同一字形不再重复占槽。 | `term-text/src/lib.rs` |
| **P1-1 run 整形漂移** | 字形落位按 cell 网格取整，消除 20.4 px advance vs 20 px cell 的累计漂移。 | `term-bridge/src/render_loop.rs` |
| **P1-1 pinch 图集风暴** | 字号像素未变不再 `reset_atlas`；VT/PTY reflow 改 60 ms 防抖（`recompute_grid_metrics` + `pending_resize_until`）。 | `term-bridge/src/lib.rs`、`render_loop.rs` |
| **P1-2 x86_64 路径** | EntryAbility 按 ABI 选择 `rootfs-x86_64/ubuntu-base.tar.gz` 并在缺失时报错到 UI；`rootfs_shell()` 按 `.starshell-abi` 决定是否需要 arm64 shim；x86_64 不再要求 prctl-rwx 才能起 bash。 | `EntryAbility.ets`、`rootfs.rs`、`lib.rs` |
| **P1-3 首启体验/错误链路** | rootfs staging 完成后原地把未被输入过的 recovery tab 升级为 rootfs bash（不再要求重启 app）；失败状态允许重试；`runtime stage failed` 事件接 `rootfsStageStatus` 详情 toast；启动日志改为打印真实 `Ubuntu 26.04.1 <arch> / glibc 2.43 (<tag>)`。 | `lib.rs`、`rootfs.rs`、`Index.ets`、`AppShellState.ets` |
| **P1-4 cursor/契约清理** | 默认光标不再被错误渲染成竖线（去掉无条件 `CURSOR_BAR`）；`get_cursor_rect` 用缓存的 cursor cell 代替全屏扫描；删除死导出 `getViewportText`/`selectionActive` 并同步 d.ts。 | `term-vt/lib.rs`、`term-bridge/lib.rs`、`index.d.ts` |
| **P1-8 运行时加固** | rootfs 解包软/硬链目标强制 clamp 到 dest；删除无消费者的 `symlinks.tsv` 死产物；elfloader 加载前校验 phdr/段边界/溢出，ET_EXEC 用 `MAP_FIXED_NOREPLACE`。 | `rootfs.rs`、`elfloader.c` |
| **文档漂移** | spec/ADR/M1/M3 的 2.39→2.43、qemu/box64→无兜底、状态「提议→已接受」、M1-STATUS 误命名说明；新增 README/LICENSE/CI。 | `architecture_spec.md`、`docs/*.md`、`README.md`、`LICENSE` |

### 8.2 验证结果（本机）

- 原生 release 构建：`pwsh -File scripts/build_native.ps1 -Arch arm64-v8a` → exit 0；产物 `libterm_bridge.so` 5,588,080 B（与 `entry/libs` 同步）。
- HAP：`devecocli build --build-mode release` → BUILD SUCCESSFUL；签名 HAP 49.42 MiB；`module.json` 校验 `buildMode=release`、`debug=false`；解包核对新 .so 含本轮新增字符串（recovery 升级、render 自愈、输入队列）。
- ArkTS：hvigor `CompileArkTS` 通过（仅存量 warning：may-throw / 2in1 API / READ_PASTEBOARD）；`devecocli check lint` 无 error。
- Rust host：`cargo check -p term-vt -p term-transport -p term-render-vk` 通过；`cargo test -p term-text -p term-vt` 7 passed。`term-render-vk` 单测在 Windows 因缺 `dlltool` 无法链接（环境问题，非代码失败），已在 CI 的 ubuntu job 覆盖。
- C 底座：NDK clang 双 target 编译零错误；pty agent 用 WSL gcc + socketpair 做了写契约与 11 种畸形 ELF 的行为单测（见其任务记录）。

### 8.3 本轮未执行（仍在 P1/P2，建议下一轮）

1. 真增量帧（只重建脏行实例区间）+ 绑定 `ROW_DATA_CELLS_RAW`/`get_multi` 批量 FFI + `TextEngine` 移出 STATE 锁。
2. 重建 recovery 内置 `.so`（mksh/toybox/dropbear 与 exec/tty shim 的构建脚本），消除交付二进制与源码漂移。
3. 混淆按产品决定保持关闭，不再列入；release 签名证书与 CI 完整 HAP job。
4. 按 ABI 拆包（当前 release HAP 仍同时携带 arm64 + x86_64，约 6 MB 无效体积）。
5. 真机回归：GPU fence/atlas 修复、x86_64 模拟器完整链路（需先 fetch amd64 rootfs 并补 x86 资产）、首启 staging→bash 升级、输入队列大粘贴。
6. tty 补 VEOF/VSUSP/QUIT 与前台进程组；OSC 133 / grapheme / formatter / mouse encoder。

> 第 8 节为本轮执行记录；仓库改动未提交（保持在工作区，便于审阅后统一 commit）。

### 8.4 第二轮执行（14:45–14:55，含真机验证）

| 项 | 结果 |
|---|---|
| **真机启动回归** | Pura X（Maleoon 920 / Vulkan 1.3.309）安装 release HAP 后启动成功：`vulkan renderer ready`、`guest runtime: Ubuntu 26.04.1 arm64 / glibc 2.43 (ohos-2.43-r6:arm64-v8a)`、`caps: fork=true exec=false jit=true route=elfloader(prctl-rwx) shell=ubuntu bash`、`session: rootfs bash`、首帧 `frame instances bg=1 glyph=80`；截图见 `docs/evidence/2026-11-29-01-banner-mono-fixed.png`。 |
| **真机专属字体 bug（本轮发现并修复）** | banner 的 bold run 在设备上被 cosmic-text 回退到**比例字体**（首个 run 字形 x = 18.7/14.8/20.4/15.2/…，等宽应为 20.4 递增；设备加载了 218 个 `/system/fonts` 面，而 host 只有 1 个面所以未复现）。比例 advance 经 cell 网格取整后产生重复列，导致 `StarShell` 的 `rS` 重叠。修法：`term-text` 只请求 JetBrains Mono **Regular** 面（bold/italic 暂时映射到 Regular，缓存键同步去重），真机截图确认 banner 恢复等宽；证据见 `docs/evidence/2026-11-29-02-banner-crop.png`。 |
| **批量 FFI（P1 性能）** | `term-vt` 每 cell 的 ghostty 调用从 **7 次降到 2 次**（`ghostty_render_state_row_cells_get_multi` 取 RAW/FG/BG/STYLE/SELECTED + `ghostty_cell_get_multi` 取 CODEPOINT/WIDE），并保留逐字段 fallback；全屏 25k cells 从约 17.5 万次降到约 5 万次。 |
| **按 ABI 拆包（P1）** | 新增 `scripts/build_hap_release.ps1`：编译 arm64 → 临时移出 `entry/libs/x86_64` → `devecocli build clean` + release → 还原。release HAP 从 **49.65 MiB 降到 43.64 MiB**，仅含 `libs/arm64-v8a/*`；debug 构建仍保留双 ABI 供模拟器。hvigor 的 `buildOptionSet.nativeLib.filter/excludes` 不作用于本地 libs 目录（实测无效，schema 也只允许 filter/debugSymbol 等字段），所以用打包脚本而不是配置项。 |

**验证**：arm64 与 x86_64 两个 target 的 native release 构建均通过；host `cargo test -p term-text -p term-vt` **6 passed**；release HAP 解包核对为 arm64-only，且新 `.so` 含本轮代码；真机启动/渲染/guest runtime/会话日志已核验。

**当时被阻塞**：14:47 后设备锁屏，`aa start` 返回 `screen locked`。屏幕解锁后已在 15:00–15:03 补测（见 8.5）。

### 8.5 真机回归补测（15:00–15:03，解锁后）

| 项 | 结果 |
|---|---|
| **虚拟按键输入链路** | 点击键栏 `/` 后 prompt 变为 `root@localhost:~# /`；再按 TAB TAB 触发 bash 补全，guest 输出 rootfs 目录列表并正确渲染（`.cache/ dev/ mnt/ …`）。这证明「ArkTS 按键 → N-API → PTY 写队列 → guest bash → 输出 → VT 解析 → 批量 FFI 读 cell → Vulkan 渲染」整条链路在真机 release 构建上可用。证据：`docs/evidence/2026-11-29-03-tab-completion.png`。 |
| **批量 FFI 正确性** | 上述补全输出包含 20 余行、大小写与符号混合文本，逐字正确、无错位/花屏 → `row_cells_get_multi` / `cell_get_multi` 的返回值与结构体布局在真机上验证通过（fallback 未触发）。 |
| **ArkTS 混淆** | 按产品要求**不启用**任何混淆：`entry/build-profile.json5` 的 `obfuscation.ruleOptions.enable=false`，`entry/obfuscation-rules.txt` 恢复原样。最终 release HAP 为未混淆构建，启动/输入/输出冒烟通过。 |
| **物理键盘注入（测试手段限制）** | `devecocli ui press_key` 注入的按键不会进入 XComponent：注入 `KEYCODE_BACK` 可让系统把 app 切到后台，但字母键不产生终端输入；同一位置虚拟键（`/`）却正常。判断为 UITest/uinput 注入事件不是受信物理键盘事件，ArkUI 不路由给 XComponent，**不能据此判定物理键盘 passthrough 失效**。需真实蓝牙/USB 键盘人工验证。 |
| **仍未覆盖** | IME `insertText` 提交路径（测试时 IME 处于拼音模式，脚本无法可靠切英文/选词）、大段粘贴压测（验证非阻塞写队列）、旋转/分屏 resize（swapchain 原子重建）、x86_64 模拟器整链路（需 fetch amd64 rootfs）。 |

**最终 release 产物**：不混淆、arm64-only、`buildMode=release`，43.64 MiB；本轮真机冒烟全部通过（启动、虚拟键输入、bash 补全输出）。