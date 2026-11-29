# StarShell 架构审查：前沿性 / 现代化 / 高性能 / 原生 / 简洁

> 日期：2026-11-27 ｜ 对象：`D:/Code/StarShell`（HEAD `50e526c`，M2 完成态）｜ 方式：只读审查
> 方法：三路并行深审（Rust 核心 / 渲染与桥 / Linux 运行时）+ 构建产物、依赖版本、仓库状态实测核验。未修改任何代码，未在真机运行；性能结论来自代码与产物核验，非实测。

## 0. 一句话结论

**这是一个「前沿但未收敛」的混合体**：Vulkan + libghostty-vt 的终端内核是真正的资产；Linux 兼容层是自研的 libc 级模拟，能力真实但债重；工程化仍停在原型阶段（debug 产物上线、无 CI、无测试、构建不可复现）。

| 维度 | 评分 | 判定 |
|---|---|---|
| 前沿 | 7.5/10 | 选型确实是 2026 年最前沿：Ghostty 开发头 + 直连 `VK_OHOS_surface` + `ash` + `cosmic-text` + `napi-ohos` + Rust 2024。但前沿只落在终端核心：ghostty C API 只吃了 12%，兼容层用的是逆向技法而非现代方案。 |
| 现代化 | 5/10 | 工具链现代（API 26 stage 模型、Zig 交叉编 glibc shim、`PasteButton` 安全控件、`UIContext` 新 API），但契约与形态落后：同步 N-API + 轮询、10 个死接口、手写 d.ts 漂移、无 TSFN/事件、构建只有 Windows PowerShell、无 CI。 |
| 高性能 | 5/10 | 设计意图 8 分，落地 4 分。FIFO/脏帧/3 帧飞行/单 RenderPass 都在，但**实际入库的是 opt-level 0 的 debug 产物（95MB vs release 5.1MB）**，且每次输入在 UI 线程同步 present、每次读包全量重扫全屏、每次新字形全量重传 4MB 图集。 |
| 原生 | 6.5/10 | 渲染/VT/文本栈是真原生（无 WebView、无 Skia、ARM64 直跑）；Linux 运行时是「libc 层模拟」而非原生 Linux：LD_PRELOAD 拦 ~90 个符号、假 root、sidecar 软链、5 条执行路径。 |
| 简洁 | 4/10 | 单文件、单锁、无框架是优点；但整体是 5 条执行路径（3 条生效）、3 套链接/路径实现、2 套 shim、1 个已死的 apt、3 份互相漂移的计划文档。复杂度已超出任何单人可维护的边界。 |

**如果只做三件事**：① 用 release 构建产物（体积 1/19、性能回到设计值）；② 把 present 收回 render 线程、删掉 basename 影子派发（默认 shell 统一走真 rootfs）；③ 恢复可复现构建（`.gitmodules` + bundled `.so` 构建脚本 + CI）。

## 1. 事实基线（先对齐「现在是什么」，再评价）

### 1.1 规模

| 层 | 量 | 说明 |
|---|---|---|
| Rust | 5,036 行 / 8 文件 | term-vt 1,118、term-bridge 1,702、term-render-vk 1,558、term-apt 约 470、term-text 313、term-transport 159 |
| C 运行时 | 3,349 行 / 12 文件（含头/汇编） | `fs_shim.c` 2,148 行（导出 87 个 libc 符号）、procmgr 435、elfloader、exec/tty/ssh shim |
| ArkTS 外壳 | 885 行 / 3 文件 | Index.ets 620、EntryAbility 238、Backup 27 |
| 入库产物 | 106.2MB libs + 32.5MB rawfile | `libterm_bridge.so` 95.3MiB（debug，已核验与 debug 产物 SHA256 相同）；rootfs 28.5MB |

### 1.2 当前真实形态（与 spec 的差异已很大）

- 产品是**两个东西叠在一起**：Vulkan 终端模拟器 + Ubuntu 24.04 rootfs Linux 运行时。`architecture_spec.md` 描述的 M1–M4（纯终端特性）已被 `docs/ADR-001-linux-runtime.md` 的 M0–M5（Linux 环境保真）取代，但两份文档都还在、都未标注废弃。
- 默认交互 shell 仍是随包 `libmksh.so`（`term-bridge:941/1538`），不是 rootfs 的 bash。
- 执行路径共 5 条、生效 3 条：
  1. 内置 `.so`：`fork + socketpair + dlopen`（mksh/toybox/dropbear/hello）；
  2. basename 影子派发：`apt`→`libapt.so`、`ssh`→`libsshcore.so`、约 60 个 toybox applet（`exec_shim.c:44-71`，先于 ELF 判定）；
  3. 真 rootfs ELF：`elfloader` 匿名映射 + 打补丁 glibc 2.39；
  4. qemu-user 兜底：代码在（`exec_shim.c:127-156`），但没有路径虚拟化，实际不可用；
  5. 真 `execve`：沙箱禁止，尾随回落即死路。
- M2 验收（apt/git/jq/curl/ssh）全部通过 **`bash -c`** 注入执行（`rawfile/tests/m2.sh`），走的是第 3 条路；默认 mksh 交互走第 1/2 条路 —— **验收覆盖的不是默认体验**。

### 1.3 仓库与构建状态

- git 仅 120 个受跟踪文件（4.55MiB）；`native/vendor/*` 是 gitlink，但 **仓库没有 `.gitmodules`、`.git/config` 里也没有 submodule 配置** → 新克隆拿不到 vendor 源码，无法构建。
- `scripts/build_native.ps1` 是唯一 native 构建入口，只重建 4 个产物（glibc shim、OHOS shim、libprocmgr.a、libterm_bridge.so）；**ghostty 静态库、libmksh/libtoybox/libsshcore/libqemu、以及被静态链进 libmksh 的 `exec_shim.c`/`tty_shim.c` 都没有构建脚本**（已用二进制字符串验证 exec_shim 在 libmksh.so 内）。
- 无 CI、无 ArkTS 测试、Rust 仅 6 个单测（且不含渲染/VT 集成）；根目录无 README / LICENSE；`app.json5` 的 `vendor` 仍是 `example`。
- 工作区 6.9GB：`reference/`（4 个上游参考仓库）、206 张 `ss_*.png`、`entry.zip`、`native/target/`、`1/` 缓存 —— 均已 gitignore，但仍在磁盘上。

## 2. 五个维度逐项判定

### 2.1 前沿：确实前沿，但只前沿在「终端核心」

**真前沿的部分**
- `libghostty-vt`（vendor 为 Ghostty `1.4.1-dev`，ABI `libghostty-vt.so.1.0.3`）：用 Zig 交叉编静态库、手写 C ABI、无 bindgen，路线与 Ghostty 官方 C API 一致。
- 直连 `VK_OHOS_surface`：`vkGetInstanceProcAddr` 动态取 `vkCreateSurfaceOHOS`（`term-render-vk:194-199`），不依赖 wgpu/Skia/WebView，这是鸿蒙上目前没人走通的路线。
- 依赖版本（2026-11 实测 crates.io）：`cosmic-text 0.19`、`napi-ohos 1.2.0`、`ohos-xcomponent-binding 0.6.1`、`tar 0.4.46` 均为最新稳定版；`ash 0.38.0+1.3.281` 也是最新（ash 发布节奏本就慢）；Rust edition 2024。
- 代码写法确实现代：`let-else`、let-chains、`as_chunks`、`c"..."` 字面量、`unsafe extern`，无 `unwrap` 滥用（生产路径 1 个 `expect`）。

**前沿止步的地方**
- **只绑定了 26 / 214 个 `GHOSTTY_API`（12%）**。`selection.h`(19)、`grid_ref*`(10)、`formatter.h`(7)、`key/encoder`(5)+`key/event`(16)、`mouse`(17)、`osc.h`(8)、`search/snapshot` 全部未绑（`term-vt:100-315` 手写 extern 清单）。
  - 后果 A：选区是自己用归一化坐标写的矩形/线性模型（`term-bridge:219/763-790`），与 ghostty 的 selection/grid_ref 语义不兼容；
  - 后果 B：键盘是 ArkTS 里硬编码 CSI（`Index.ets:280-299`），不查 DECCKM 应用光标模式，vim/tmux 里方向键语义会错；ghostty 的 `key_encoder_encode` 就是正解，却没绑。
  - 后果 C：OSC 133 用「以 `$ ` / `# ` 开头」的行启发式替代（`term-vt:1054-1086`），不是解析器给的 `semantic_prompt` 状态。
- `hints`（正则提示点击）在 `libghostty-vt` 里**根本不存在**（35 个头文件零命中），spec 里写的「接入正则 Hints」是伪需求，需要自研，不能算前沿红利。
- `ureq 2.12` 落后当前 3.5（只影响已死的 term-apt）。
- **兼容层是全仓最反前沿的一块**：依赖未公开 `prctl(0x6a6974)`、`SIGSYS→ENOSYS`、文本 sidecar 软链、假 root —— 这是「沙箱考古」，能跑但不可持续。

### 2.2 现代化：工具链现代，工程形态落后

**加分**
- HarmonyOS API 26 stage 模型、`XComponent(SURFACE)` + `module_exports` 生命周期、`PasteButton` 安全控件（无需 `READ_PASTEBOARD` 权限，比上一版正确）、`UIContext.getPromptAction/FocusController`（替换了已废弃的全局 API）。
- C 侧用 Zig `cc` 交叉编 glibc shim（`build_native.ps1:25-37`），比自建 toolchain 干净；rootfs 资产用 SHA-256 钉死（`fetch_rootfs.ps1:6`）。
- 依赖分层干净：6 个 crate 单向依赖，无循环，无重型框架。

**减分（按危害排序）**
1. **同步 N-API + 轮询**：27 个导出全是同步标量调用（唯一 4 个 object）；`Index.ets` 用 `setInterval(16ms)` 每 50 tick（800ms）拉 `listTabs`+`bridgeStatus`（`Index:71-89`）—— 60 次/秒空转唤醒，tab 退出最迟 0.8s 才可见；渲染失败提示也滞后 0.8s。等价现代做法是 TSFN 事件回调 + `@Watch`，本仓库零使用。
2. **接口契约已腐化**：27 个导出里 10 个无调用方（`smoke_test/probe_fork_dlopen/probe_caps/set_selection/clear_selection/get_selected_text/set_cursor_blink/get_command_block_at/tick_render/prepare_runtime`）；`PRESENT_SEQ` 只写从不读（`lib.rs:71/546`）；`entry/src/main/cpp/types/.../index.d.ts` 还留着实现里已不存在的 `redrawNow()`/`debugWinch()`。
3. **开发期代码进生产路径**：`EntryAbility.onWindowStageCreate` 4 秒后自动 `runDevTests()`（`EntryAbility:164-203/233-235`），会从 rawfile 写脚本并注入 shell 执行，release 里同样生效。
4. **构建不可复现**：无 `.gitmodules`、bundled `.so` 无脚本、`build_native.ps1` 只支持 Windows + `OHOS_NDK_HOME` + 系统 `zig`。
5. **无自动化质量门**：无 CI、无 ArkTS 测试、6 个 Rust 单测；spec 承诺的 `cargo clippy -- -D warnings` 无法验证（仓库无 lint 配置、无流水线）。
6. **多设备适配缺位**：`deviceTypes` 声明 phone/tablet/2in1，但 ets 目录零 `mediaquery`/折叠态/断点/`onConfigurationUpdate`/`onBackPress`；配色全硬编码（Tokyo Night 一套），无深色/浅色资源。

### 2.3 高性能：设计 8 分，落地 4 分

先说结论：**这台设备上跑的不是它设计的那套管线**。

**(a) 上线的是 debug 产物（单项最大问题）**
- `scripts/build_native.ps1:79-84` 执行 `cargo build`（无 `--release`），并复制 `target/.../debug/libterm_bridge.so` 到 `entry/libs`；实测 `entry/libs/arm64-v8a/libterm_bridge.so` 与 debug 产物 SHA256 完全一致。
- 体积：debug 95.3MiB vs release 5.1MiB（**19×**）；release profile 已配 `lto="thin" strip="symbols" opt-level=3`（`native/Cargo.toml:30-34`），只是没人用。
- 含义：opt-level 0 + debug assertions 跑 VT 解析/逐 cell 提取/字形光栅，属于「设计值 × 数十倍」的差距；且 95MB 未剥离 .so 会影响冷启动动态链接与整包体积（libs+rawfile 约 140MB）。

**(b) present 在 UI 线程、锁内、每键一帧**
- 头注释写「Vulkan 提交只在 starshell-render」（`term-bridge:99`），但所有改状态的 N-API 都调 `finish_mutation`（`term-bridge:1500-1508`）→ `render_frame`（:303）→ `queue_submit`/`queue_present`（`term-render-vk:1456/1468`），**同步发生在 ArkTS UI 线程**。
- 该路径里还有 `wait_for_fences(..., u64::MAX)`（vk:1185）与 `acquire_next_image(..., u64::MAX)`（vk:1190）；FIFO present（vk:777）。
- 结果：一次按键 = UI 线程整帧重建 + 提交 + present，随后 wake render 线程再 pump 回显再整帧 present —— **单键最多 2 整帧、2 次 present**；IME 逐字符循环（`Index:471-478`）时是 2N 帧，无合并。
- 全局一把 `Mutex<Option<AppState>>`（`term-bridge:68`）混装会话/VT/字体/渲染器/选区；render 线程从构造 pollfd 到整帧提交全程持锁，只读 getter（`listTabs/cellHeight/bridgeStatus`）也要抢同一把锁 → 一次 present 可以阻塞 UI 的 tab 读取。

**(c) 每 4KB 读包全量重扫全屏，每 cell 6 次 FFI**
- `write_bytes` → `sync_render_state`（`term-vt:524-711`）：`render_state_update` 后**无条件遍历全部 rows × cells**，每 cell 依次 `ghostty_cell_get`(codepoint/wide) + `row_cells_get`(fg/bg/style) 约 6 次 C 调用。
- 80×24 屏 ≈ 1.1 万次 FFI / 4KB；240×120 屏 ≈ 17 万次 FFI / 包 —— 大屏小字号时单核占用会直接吃掉渲染预算。ghostty 头文件本已提供 `ROW_DATA_CELLS_RAW` 批量视图 + `begin/end_update`，一个都没用。
- 之后 `render_frame` 又对全屏做一次实例重建（`bridge:332-452`），`dirty` 只决定「要不要走全量」，不提供增量。

**(d) 4MB 图集全量重传 + 无彩色 emoji**
- 任一新字形 → 整张 2048² R8（4MiB）上传（`term-text:277-283` → `vk:1241-1289`），无脏矩形、无双图集/LRU；满了整张 reset 并清缓存（`term-text:237-244`）。
- 只打包 `JetBrainsMono-Regular.ttf`，却按 `(codepoint,size,bold,italic)` 4 键缓存并设置 Weight/Style（`term-text:208-220`）→ 同一字形存 4 份，图集浪费 4×。
- `SwashContent::Color` 只取 alpha（`term-text:251-255`）→ **彩色 emoji 全部退化为剪影**；`SubpixelMask` 按 4 通道取 `*4+3`，与该分支 3 通道布局不符，存在错色/越界风险。
- 「单字符一个 Buffer」整形（`term-text:214-222`）→ **连字不可能出现**，组合字符/多 codepoint grapheme 丢失；spec 里「编程连字 + 彩色 Emoji」两项均未达成。

**(e) 空闲也不省电、大屏会静默截断**
- `cursor_blink` 默认 true（`bridge:1569`），530ms 翻转强制整帧（`bridge:164-167`）；ArkTS 从不调 `setCursorBlink(false)`（该接口是死接口）→ **空闲也有 2Hz 全屏提交**，与 spec「静态画面 0 帧提交 / 0 GPU 唤醒」相反。
- `MAX_INSTANCES_PER_FRAME = 16384`（`vk:19`），但网格上限 240×120 = 28800（`bridge:234-235`）；超出的 bg/glyph 实例被 `min()` 静默截断（`vk:1174-1177`）→ 平板/2in1 小字号下会「丢半屏」，无告警。
- `TextEngine::new` 同步 `fontdb::load_fonts_dir("/system/fonts")`（`term-text:128-138`）在 surface 创建回调里做，系统字体多时首帧变慢；字体目录不存在则静默 tofu。

**(f) 冷启动与运行时开销**
- 首次启动在 `EntryAbility.onCreate` **同步**读 28.5MB rawfile 并落盘（`EntryAbility:109-115`），每次启动强制重写 ca bundle（:67）；glibc 库首次 ~3MB。UI 线程阻塞。
- glibc 补丁把代码段改成匿名 mmap 私有拷贝 + 禁 rseq（`apply_patches.py:16-96/143-147`）→ 多进程负载（npm/apt）内存放大、无 page cache 共享，部分抵消「原生速度」。
- 没有基准/帧时间采集：spec 的「120fps / 静态 0 GPU」没有任何仓库内数据支撑，属于未验证承诺。

### 2.4 原生：渲染真原生，运行时半原生

**真原生**：Vulkan 自绘 + XComponent SURFACE 直出，无 WebView/xterm.js/Skia；VT/文本/进程控制全在本地 ARM64；`fork+dlopen` 启动 bundled 命令是毫秒级（相对 QEMU 的真实优势）。

**不是原生 Linux，而是 libc 层模拟**：
- `fs_shim.c` 2148 行、导出 87 个 libc 符号（含 open/stat/exec/pty/uid-gid/utime/link/rename 全族），这是「自研内核替身」，能力真实但长尾无限；
- 只覆盖**动态链接的 glibc 程序**：静态二进制、musl、Go 程序全部失配，因为拦截点在 libc 而非 syscall；
- 假 root（`STARSHELL_FAKE_ROOT=1`，uid/gid 全伪装 0）、`/proc /dev /sys` 直通宿主、`/proc/self/exe` 未映射、`pwd` 会泄漏宿主 `/data/storage/.../sysroot` 路径；
- 软链语义靠 `*.starshell_sym` 文本 + 物化拷贝，**dpkg 认为的链接、磁盘上的文件、sidecar 三者可以不一致**（这也是 M2 反复修 rename/statx 的根因）；
- 两套 sidecar 实现（Rust 解包只物化文件目标、C 运行时另一套）+ merged-/usr 硬编码兜底；`posix_spawn` 丢 `file_actions/attrp`；`readdir` 没隐藏 sidecar。
- **两条世界线并存**：mksh 里 `ls`→toybox、`ssh`→dropbear、`apt`→自研 libapt（只解 data.tar，无 postinst/alternatives）；bash 里同名命令→真 rootfs。同一个命令两种行为，APT 装的软件在默认 shell 里永远被影子命令劫持。qemu 兜底缺路径虚拟化，无 JIT 设备实际没有可用降级路径。

**定位**：介于 Termony（elf-loader + proot）与 Harmonix（rootfs + QEMU）之间，但少了 proot 的路径虚拟化、少了可用的 QEMU 兜底；相对 Termux 少了真 fs 语义；相对 HiSH 有速度优势但无 VM 级兼容上限。ADR 说的「原生速度 + 真 Debian apt」空位在原理上仍成立，当前实现却退化成「自建小生态 + 影子命令层」。

### 2.5 简洁：局部克制，整体膨胀

**克制的地方（要肯定）**：6 个 crate 边界清楚、无循环依赖；渲染器 1558 行完成 Vulkan 1.1 + 2-Pass instanced + atlas + kitty，没有引框架；ArkTS 无状态框架、无 MVVM 教条；`fs_shim` 单源双目标（glibc/OHOS 变体）避免了复制。

**膨胀的证据**：
- 5 条执行路径（3 条生效）、2 套 shim、3 套链接/路径实现（解包物化 / C 运行时 sidecar / merged-usr 硬编码）；
- 已死但仍在交付物的东西：`term-apt`（workspace 成员，libapt.so 2.5MB 仍在 libs、仍被 exec_shim 劫持，但核心已无调用方）、`prepare_runtime`（导出无调用、职责被 procmgr 重复实现）、`tick_render`/`PRESENT_SEQ`、10 个死 N-API、d.ts 幽灵函数；
- 单文件混装：`term-bridge` 1702 行同时放会话/渲染调度/rootfs 解包/CA 打包/sidecar 物化（约 390 行与桥无关）；`Index.ets` 620 行同时放 IME/手势/键栏/会话条/设置页/选区蒙层；
- 文档三份计划并存且互相漂移（spec 的 M1–M4、ADR 的 M0–M5、M1/M2-STATUS），没有一份「当前架构」的单一事实源。

## 3. 与 spec / ADR 的漂移（承诺 vs 代码）

| spec/ADR 承诺 | 现状 | 证据 |
|---|---|---|
| 静态画面 0 帧提交 | 默认 2Hz 全屏提交（光标闪烁） | `bridge:1569`、`:164-167`，`set_cursor_blink` 无调用方 |
| 真机 120fps 验收 | 无基准、无帧时间采集；当前为 debug 构建 | 仓库无 bench；`build_native.ps1:79` |
| 脏行局部提交 | 任何脏行 → 全屏重建 + 全量实例上传 | `bridge:309/332-452` |
| cosmic-text 连字/彩色 Emoji | 单字符整形、R8 只取 alpha | `term-text:214-222/251-255` |
| ghostty 选区/Kitty Keyboard | 自研矩形选区、硬编码 CSI | `term-bridge:219/763-790`、`Index.ets:280-299` |
| 退役 term-apt / toybox 主地位 | 都还在生产路径（默认 shell 劫持） | `exec_shim.c:44-71`，`libapt.so` 仍在 libs |
| M1 < 2,500 行 | Rust 5,036 + C 3,349 | `-` |
| 无 JIT 设备降级 qemu | qemu 无路径虚拟化，实际不可用 | `exec_shim.c:127-156`，guest 侧无 qemu 分支 |
| x86_64 → box64 | 全仓无 box64/proot/ptrace | grep 零命中 |
| 正则 Hints | libghostty-vt 无 hints API | 35 个头文件零命中 |
| 改动另存 docs/vendor-patches | 仅 dropbear 有 1 个真实 hunk；mksh/toybox patch 全是 CRLF warning；ghostty.patch 0 字节 | `docs/vendor-patches/` |

## 4. 架构风险 Top 8

1. **debug 产物上线**：体积 ×19、性能 ×N，且掩盖了所有真实性能问题（现在测出来的数都不可信）。
2. **present 在 UI 线程 + 全局锁**：输入延迟、掉帧、`listTabs` 被 present 阻塞，且违反代码自身声明的线程契约。
3. **两套命令世界**：默认 shell 被影子命令劫持，M2 验收与用户实际体验不是同一条路径；`apt` 装的东西在默认 shell 里可能永远不生效。
4. **sidecar 软链语义**：dpkg/链接/磁盘三方不一致，长尾 bug 会持续以「某个包装不上」的形式出现。
5. **构建不可复现**：vendor 无 `.gitmodules`、5 个 bundled `.so` 与 exec/tty shim 无构建脚本 → 生产二进制无法审计、无法回归、无法交接。
6. **glibc 补丁 + 未公开 prctl**：系统升级即可能失效；补丁脚本无校验、硬编码 WSL 路径。
7. **Vulkan 生命周期缺口**：`resize` 不按新 format 重建 RenderPass（旋转/分屏可能 validation 错）、`VkRenderer::new` 失败路径泄漏、`formats[0]` 可 panic；panic 会毒化全局锁且 render 线程不重启。
8. **合规与体积**：JIT/apt/网络在应用市场的说明材料未准备；载荷近 140MB（libs+rawfile）远超同类（Termux ~120MB 含完整 rootfs，但无 100MB .so）。

## 5. 建议（按投入产出排序）

### P0 — 1~2 天，立刻改变量级
1. **发 release 产物**：`build_native.ps1` 加 `--release` 并复制 release `.so`（顺带 `--locked`）。收益：体积 95.3→5.1MB，opt-level 回 3，所有性能结论回归可信。
2. **present 收回 render 线程**：`finish_mutation` 只做 `pump + mark_dirty + wake`，删掉其中的 `render_frame`；渲染只在 `starshell-render` 发生。收益：UI 线程不再等 fence/acquire，单键从 ≤2 帧降到 ~1 帧。
3. **空闲真零提交**：失焦/无输入时 ArkTS 调 `setCursorBlink(false)`（接口已有）或改成「有输入才闪」。
4. **接口收敛**：重新生成 d.ts（去掉 `redrawNow/debugWinch`，补 4 个 rootfs 接口），删 10 个死接口 + `PRESENT_SEQ`/`tick_render`；删掉 `EntryAbility` 里的 dev 测试注入。
5. **resize 正确性**：swapchain format 变化时重建 RenderPass；acquire OOD 立即 wake 重试；`VkRenderer::new` 失败回滚。

### P1 — 1 周，把「高性能」从设计变成事实
6. **增量渲染**：按 dirty rows 只重建对应实例；VT 侧改用 `ROW_DATA_CELLS_RAW` 批量读 + `begin/end_update`（每 4KB 从 ~1.1 万次 FFI 降到 ~120 次）；图集改脏矩形上传。
7. **拆锁**：`renderer/atlas` 从全局 `STATE` 拆出独立锁，render 线程锁内快照、锁外提交；只读 N-API 不再被 present 阻塞。
8. **统一世界**：删 `exec_shim` 的 basename 派发（保留绝对路径 recovery 白名单），默认 shell 改 rootfs `bash`（mksh 降级为 recovery）；退役 `term-apt`/`libapt.so`，删 `prepare_runtime`。收益：验收路径 = 用户路径。
9. **构建可复现**：恢复 `.gitmodules`；把 `exec_shim.c`/`tty_shim.c`/libmksh/toybox/dropbear/qemu/ghostty 的构建步骤写进脚本；加 CI（`cargo clippy -D warnings` + `cargo test` + `hvigorw assembleHap`）。
10. **输入批处理**：IME `onChange` 按输入生命周期合并成一次 `writeInput`（长按连发/滑移也不逐字提交）。

### P2 — 按需，决定「前沿体验」是否成立
11. **补绑 ghostty**：selection/grid_ref/formatter、`key/encoder`（换掉硬编码 CSI，正确 DECCKM）、`semantic_prompt`（换掉 `"$ "` 启发式）；删掉自研选区与启发表。
12. **文本栈修缺**：彩色 emoji 独立 RGBA 页、修 `SubpixelMask` 通道、去掉 bold/italic 无效缓存键、图集 LRU/双缓冲。
13. **外壳现代化**：TSFN 事件替代 800ms 轮询、session 列表 sheet、折叠/断点/深色浅色、`onBackPress`/`onConfigurationUpdate`、设置持久化（`PersistentStorage`）。

## 6. 与昨天审查（2026-11-26）的对照：已修复项

为公平起见，下列上一轮问题已修复，且质量不错：
- 会话单一真相源：新增 `listTabs`，ArkTS 不再自维护 tab 列表（`bridge:1446-1463`、`Index:105-118`）。
- 后台 tab 全部 drain：poll 集合含所有非 dead tab（`bridge:112-129`），退出检测/回收已闭环（`procmgr.c:316-328/419-470`：EOF→-1、SIGTERM→SIGKILL→reap）。
- surface 重建保留会话：只换 renderer 不重建 AppState（`bridge:1601-1626`）。
- 可观测性：hilog + `bridge_status.last_error` + ArkTS toast（`bridge:39-66/122-135`）。
- 粘贴：改 `PasteButton` 安全控件，不再依赖 `READ_PASTEBOARD`（`Index:310-333`）。
- 键栏锁存高亮/对齐：改直接属性绑定 + 8 列网格（`Index:593-650`）。
- 构建脚本化起点：`build_native.ps1`；rootfs 资产 SHA-256 固定。
- M2 真机验证：官方 deb 原样安装，git/jq/curl(TLS)/ssh-keygen 全部跑通 —— 这是硬工程成果。

## 7. 证据索引

- 线程/渲染：`term-bridge:68/99/303-551/1500-1508/1578-1683`；`term-render-vk:19/1133-1204/1241-1289/1456-1483`。
- N-API 契约：`term-bridge:555-1702`；`Index.ets:68-89/464-481`；`entry/src/main/cpp/types/libterm_bridge/index.d.ts`。
- 文本/图集：`term-text:53-110/196-289/251-259/277-283`。
- VT/FFI：`term-vt:100-315/431-468/524-711`；`vendor/ghostty/include/ghostty/vt/`（214 个 `GHOSTTY_API`）。
- Linux 运行时：`procmgr.c:220-293/316-328/419-470`；`exec_shim.c:44-166`；`fs_shim.c:199-300/501-526/923-937/1724-1730`；`elfloader.c:176-215`。
- 构建/产物：`scripts/build_native.ps1:79-84`；`native/Cargo.toml:30-34`；`entry/libs`（106.2MB）；`native/target/.../debug|release`。
- 文档漂移：`architecture_spec.md`、`docs/ADR-001-linux-runtime.md`、`docs/M1-STATUS.md`、`docs/M2-STATUS.md`。
