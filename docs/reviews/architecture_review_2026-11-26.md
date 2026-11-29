# StarShell 架构与交互审查（开放式）

> 日期：2026-11-26 ｜ 对象：D:/Code/StarShell ｜ 方式：只读代码审查 + 本地官方文档核对（devecocli docs）｜ 未修改任何代码
> 定位：原则、方案权衡、关键边界。具体实现留给本地 Agent 结合已安装的鸿蒙官方 Skills 与真机验证，本文不写死实现路径。

## 0. 一句话结论

底座（Vulkan + libghostty-vt + elfloader + glibc）已经验证；当前 4 个痛点不是能力缺口，而是**外壳与语义边界还没定义**：

1. **输入语义**：把 IME 当成“按键来源”用（1x1 哨兵 TextInput），而 IME 是“文本编辑客户端”。方向键/滑移属于编辑协议，结构上到不了终端。
2. **选区语义**：native 已有矩形高亮 + 线性取文的半成品，UI 却用全屏文本覆盖页绕过；而 libghostty-vt 自带完整选区模型（selection/grid_ref/formatter）尚未绑定。
3. **会话语义**：ArkTS 数组、native Vec、surface 重建三份“真相”，加上后台不读取 PTY、关闭不回收，导致会话状态不可信。
4. **包生态语义**：apt 只做“解包”，没做 dpkg 的“激活”（postinst/alternatives）；同时 exec 派发把内置命令放在 ELF 判定之前，apt 装的同名命令永远被劫持。
5. **交互外壳**：布局与高亮问题来自 @Builder 多参数按值传递、两行键数不一致等原型债，不是设计问题。

建议的收敛顺序：**先修会破坏正确性/生命周期的（渲染单线程、后台 drain、错误可见），再谈 IME 与选区的目标形态，最后做布局/会话形态与包生态激活层。** 理由：前 3 项各 0.5~1.5 人日，且会放大后面所有体验改动。

---

## 1. 事实基线（已核对，供后续判断）

### 1.1 ArkTS 外壳（entry/src/main/ets）
- 全部交互在单文件 Index.ets（423 行）：IME 哨兵、四种手势、标签栏、两行键栏、设置 sheet、选区覆盖页。
- native 导出 20 个接口，ArkTS 实际用 11 个；tickRender/setSelection/clearSelection/getSelectedText/setCursorBlink/getCommandBlockAt/probeCaps/probeForkDlopen/smokeTest 零调用，index.d.ts 与实现已漂移（d.ts:20-75）。
- 无 aboutToAppear/onPageShow/onBackPress/onConfigurationUpdate，无断点、无折叠状态监听（全 ets 目录 grep 无 display/mediaquery/fold）。
- KeyboardAvoidMode.RESIZE + 全屏沉浸（EntryAbility.ets:85-92）；标签栏仅 tabIds.length > 1 才渲染（Index.ets:180），新建入口在设置 sheet 里（Index.ets:144-158）。
- PASTE 直接调 pasteboard.getData()（Index.ets:60-69），module.json5 只声明 INTERNET，未申请 ohos.permission.READ_PASTEBOARD，失败被空 catch 吞掉。

### 1.2 Native 边界（native/crates/term-bridge/src/lib.rs）
- 全局 static STATE: Mutex<Option<AppState>>（:21）；AppState 把会话、VT、字体、渲染器、光标、选区塞进同一把锁（:125-148）。
- 帧循环在 native starshell-render 线程：poll(eventfd + **仅活动 tab** 的 PTY fd + 530ms 闪烁超时) → pump → render（:35-103）。
- 状态变更类 N-API 在**调用者线程内**同步 pump+render+present（write_input :504-521 等 10 处），因此 present 会发生在 ArkTS UI 线程。
- on_surface_created 直接新建 AppState（:881-884）：surface 重建 = 多标签全部丢失 + tab id 从 2 重新分配。
- 选区模型 Option<((row,col),(row,col))>，矩形高亮（:245-257），取文按行拼接（:653-671），只覆盖 viewport。
- 渲染器在 bridge 层拼 CellInstance，term-render-vk 不画选区/光标（flags 只是预留，render:44）。

### 1.3 执行与包（native/c-runtime、term-apt）
- procmgr 在 sysroot/bin 铺 49 个零字节 applet stub（procmgr.c:17-69），PATH 为 $SYSROOT/bin:$SYSROOT/usr/bin（:237-239）。
- execve 先按 basename 命中内置表（apt/ssh/toybox 约 60 个）再判 ELF（exec_shim.c:61-71）——绝对路径 /usr/bin/ls 也会被 toybox 接管。
- term-apt 只读 data.tar（term-apt:291-312），不读 control.tar，不跑 postinst，无 dpkg 状态库、无 alternatives。
- 派发表与 toybox 实际编译项不一致：awk/expr/gzip 在表内但 .config 关闭（toybox/.config:101,115,323）；md5sum/basename 已启用却无 stub。

### 1.4 工程化
- 工程内无 native 构建脚本（scripts 仅 build_libc_patched.sh）；libterm_bridge.so 94.7MB 未剥离版本在 entry/libs 与 dist 各一份；entry.zip 36.7MB、native/target 入库。
- 全仓 native 仅 6 个 #[test]；term-bridge/term-transport 零测试；生产路径零 native 日志（ArkTS 侧也只有 testTag 模板日志）。

---

## 2. 总体判断与优先级原则

**核心判断：native 核心（VT/渲染/执行）是资产，债集中在两处——ArkTS 外壳还是一次性原型；N-API 暴露的是内部状态切片而不是对外契约。**

排序原则（收益/风险比）：

| 序 | 事项 | 为什么排前面 |
|---|---|---|
| P0 | 渲染单线程化（UI 线程不 present） | 影响输入延迟/帧抖动，且会被 IME、选区拖动放大 |
| P0 | 会话生命周期闭环（全 tab drain、退出上报、进程回收） | 后台卡死/幽灵标签是“不可信”的根因，UI 修不了 |
| P0 | 错误可观测（native 日志 + 可判定错误码） | 没有它，后面所有改动都无法定位 |
| P1 | IME 自绘客户端（attach）+ 原生原位选区 | 痛点 1 的正解，依赖 P0 的延迟基础 |
| P1 | 布局/会话形态（固定网格键栏、会话 sheet、折叠断点） | 低风险、立刻可感 |
| P2 | 包生态激活层（派发规则 → alternatives → 安装索引） | 工作量大，但决定“Termux 级生态”是否成立 |
| P2 | staging 原子化 + 构建可复现 | 不做会持续产生“只有作者能跑”的问题 |

不要做的事（当前阶段）：大爆炸重写、引入 MVVM/状态框架、把同步 N-API 改成异步大改、为了布局把 XComponent 塞进 Tabs/TabContent。

---

## 3. 痛点一：输入法与原生文本选择体验

### 3.1 现状机制与根因

当前路径：点击画布 → requestFocus('ime_sink')（Index.ets:24-29）→ 1x1 隐形 TextInput（:231-263）→ onChange 逐字符 writeInput（:249-257）→ native 每字一次写 PTY + 整帧渲染（lib.rs:504-521）。

根因（按重要性）：

1. **IME 的编辑协议无法映射到终端语义**：软键盘的方向键/光标滑移是 IME 与“编辑框客户端”之间的 moveCursor/selectByMovement 事件，TextInput 内部消化；当前只接了 onChange/onSubmit，没接 onTextSelectionChange，且缓冲恒为 1 字符，即使接了也没有可映射的位移。
2. **终端光标位置对 ArkUI 不可见**：native 不导出 cursor 坐标/cell 尺寸/网格几何（term-vt 只暴露 cols/rows/cells），bridge 只有 getCellHeight。IME 候选窗与光标矩形只能锚在 (0,0)。
3. **组合/联想被“假编辑框”破坏**：每次提交后把哨兵写回（:258-259），在 IME 组合会话未结束时改写内容，可能打断组合；拉丁联想/纠错/整词替换与 1 字符编辑框不兼容（整词替换会被再次追加）。
4. **键盘避让导致终端重排**：RESIZE → XComponent 尺寸变 → recompute_grid + vt.resize + SIGWINCH（lib.rs:909-925）。对 vim/top/ssh 这类全屏程序，弹键盘=整屏重绘。
5. **物理键盘被 IME 优先消费**：官方按键派发顺序 onKeyPreIme → IME → onKeyEvent；当前 XComponent 无 focusable/onKeyEvent/onKeyPreIme，硬件键盘没有通路。

### 3.2 选区能力完成度：探针级半成品

- 已有：归一化坐标 → cell → 矩形高亮 → 行拼接取文 → pasteboard（未接）。
- 缺失：手势状态机（长按选词/双击选词/三击选行）、手柄、放大镜、操作菜单、边缘自动滚动、滚动/新输出重锚、scrollback 选区。
- 语义矛盾：高亮是**矩形**，取文是**线性**；两者对“跨行选区”给出不同结果。
- 关键事实：随包编译进 libterm_bridge 的 libghostty-vt **已带完整选区实现**（include/ghostty/vt/selection.h、grid_ref_tracked.h、formatter.h 均存在；可导出 ghostty_selection_gesture_new / ghostty_terminal_select_all / ghostty_terminal_selection_adjust / ghostty_terminal_grid_ref），只是 term-vt 的 Rust FFI 一个都没绑。**原位选区不应手写模型，应绑库。**

### 3.3 三条路线对比（IME）

| 维度 | A. 继续哨兵 + onTextSelectionChange/onKeyPreIme | B. inputMethod.attach 自绘输入客户端（推荐目标） | C. 完全自绘输入条 + 本地行编辑 |
|---|---|---|---|
| 改动面 | 仅 ArkTS 40-80 行 | ArkTS 约 120 行 + bridge 100 + VT 100（约 250-400 行） | 300-600 行，另需抑制远端回显 |
| 联想/纠错 | 结构上失效 | 完整标准客户端语义（可回传“当前输入行”给 IME） | 系统 IME 基本不可用，中文灾难 |
| 光标映射 | 只能做“放大缓冲+复位”的 hack，绝对位置无解 | moveCursor(direction) 直接转 CSI；updateCursor(cursorInfo px) 精准锚定 | 仅行内自洽，全屏程序失效 |
| 选区/剪贴板 | 不变（仍走覆盖页） | IME 的 selectByRange/selectByMovement 可映射 native 选区 | 全自建 |
| 折叠/键盘 | RESIZE 重排不变 | 可改 OFFSET/NONE + keyboardHeightChange，消除 SIGWINCH | 完全可控 |
| 主要风险 | 低风险但**大概率解决不了痛点** | 各 IME 差异、attach 失败码 12800003（窗口失焦）、预上屏渲染、回调线程 | 产品风险最高 |
| 结论 | 仅止血/过渡 | 目标形态（先 ArkTS 验证，稳定后下沉 NDK TextEditorProxy） | 否决 |

官方能力核对（devecocli docs）：
- ArkTS inputMethod.getController().attach(showKeyboard, TextConfig)（10+）、attachWithUIContext（23+）、updateCursor/changeSelection/updateAttribute、showTextInput/hideTextInput（必须成对）、setPreviewText/finishTextPreview（17+）。
- 事件：insertText/deleteLeft/deleteRight/moveCursor/selectByRange/selectByMovement/sendFunctionKey/handleExtendAction/sendKeyboardStatus。
- NDK 对应 OH_InputMethodController_Attach + InputMethod_TextEditorProxy（libohinputmethod.so，12+），回调一一对应。
- 键盘：window.on('keyboardHeightChange')（onkeyboardheightchange7）与 KeyboardAvoidMode 的 OFFSET/RESIZE/NONE/OFFSET_WITH_CARET/RESIZE_WITH_CARET；注意 WITH_CARET 只服务文本组件。

### 3.4 与 HiSH / Termux 对照

- **Termux（同形态最可比）**：自定义 View 重写 onCreateInputConnection + BaseInputConnection，用 TYPE_NULL 规避联想，commitText/finishComposingText 取词，deleteSurroundingText 转 DEL；软件盘按键“通常不触发 onKey 回调”。选区是线性模型 + 折行拼接，长按选词、水滴手柄 PopupWindow、悬浮 ActionMode（复制/粘贴/更多），无放大镜；选中期间冻结自动滚动并随行移位。**结论：IME 走编辑客户端协议、选区自己拥有，和路线 B 同构。**
- **HiSH**：终端是 ArkWeb + xterm.js，IME/选区交给浏览器隐藏 textarea 与选择引擎；硬件键走 XComponent 的 onKeyEvent。它的 onSelectionChange 甚至没进 javaScriptProxy.methodList，也是半成品。**路线不可复用，但“让系统文本引擎做选区”的思路仅在 Web 里成立。**
- **Termony（同仓参考）**：已有 inputMethod.attach(false, ...) + updateCursor 先例（reference/Termony/.../Index.ets:86-113,169），但注释直言 updating cursor position is complicated、且用 500ms 延时规避焦点竞争——可作为最小原型参考，不能照抄。

### 3.5 目标形态与关键边界

目标：**Vulkan 仍是唯一渲染器；ArkUI 只做输入外壳（焦点/键盘生命周期、手柄、菜单、虚拟键、设置）；native 拥有 VT 语义（光标、选区、预上屏、网格策略、PTY 映射）。**

必须在 native：
- 光标 cell 坐标 + 像素矩形（供 updateCursor/避让/滚动到光标）；
- 选区模型与锚点（用 ghostty selection + grid_ref_tracked，滚动/新输出自动重锚）；
- 每行选区区间高亮（render.h 的 ROW_DATA_SELECTION 语义），与取文共用同一模型；
- 预上屏文本绘制（否则只能“提交即上屏”）；
- IME 事件 → PTY/CSI 映射，bracketed paste / OSC52；
- 键盘弹出时的网格策略（保持行列，滚动到光标）。

交给 ArkUI/系统：键盘显隐与高度、手柄视觉与拖拽命中、操作菜单、pasteboard/UDMF、折叠/旋转/避让、无障碍。

边界（重要）：
- IME **不产控制键**：Esc/Tab/Ctrl/方向键仍归虚拟键栏与硬件键盘；不要期望 IME 产生这些键。
- 系统选区手柄/放大镜只服务 ArkUI 文本组件；Vulkan SURFACE 没有公共“系统手柄”接口。SelectionContainer（26.0.0+）面向多文本节点；UIContext Magnifier 能否快照 SURFACE 未证实。
- attach 要求窗口获焦，attach/detach 成对，否则资源泄漏；不能让哨兵和 attach 两个客户端并存。
- 覆盖页 Text 方案只是临时兜底：它丢 SGR 颜色/反色/宽字符对齐，且是长按瞬间快照。

### 3.6 分步最小验证

1. **第 1 步（IME，1-2 天）**：保留画布，加可获焦锚点，attach(true, {inputAttribute:{TEXT, NONE}, cursorInfo:{...}})，先只打日志验证 insertText/deleteLeft/deleteRight/moveCursor/sendFunctionKey 在 Pura X 三家输入法（小艺/百度/搜狗）下的行为，再把 4 条接到 PTY；同时监听 keyboardHeightChange 观察重排。验收：中文提交、退格、回车正确；**光标手势能产生 moveCursor**；键盘弹起行数不变。不通过则回退 A。
2. **第 2 步（选区，2-3 天）**：bridge 增加 cursor 几何 + ghostty 选区最小子集（grid_ref + select_word + selection_adjust + 行区间高亮 + formatter 取文），长按选词、拖拽扩展 + 边缘自动滚动、ArkUI 两个手柄 + 浮层菜单（复制/全选/粘贴）。验收：滚动/新输出后选区不漂移；取文与高亮一致；折行拼接正确。

---

## 4. 痛点二：终端 UI 布局与多会话管理

### 4.1 键栏根因（逐条）

1. **宽度不对齐**：每个键 .layoutWeight(1)（Index.ets:74），第一行 10 键（:380-394）、第二行 9 键（:398-407）→ 两行键宽天然不同；FN 层 12 键（:364-375）形成第三种宽度。Pura X 展开 440vp 时约 41.0 vs 45.8vp，折叠 326vp 时约 29.6 vs 33.1vp。
2. **高亮不刷新**：KeyItem 是 @Builder 且传 3 个参数，active 按值传入。官方文档（devecocli: arkts-builder）明确：**@Builder 默认按值传递，状态变量改变不会引起函数内 UI 刷新；传入两个以上参数不触发动态渲染**。因此 CTRL/ALT/FN 锁存态停在首帧。stateStyles 只按交互状态取样式，不适合做锁存高亮。
3. **单位/尺寸**：键高 34（vp）、字号 12（默认 fp）→ 系统大字号下裁切；PASTE/PGUP/HOME 在折叠态 29.6~33.1vp 键内会换行或裁切。
4. **PASTE 实际失效**（顺带发现）：getData() 需受限权限 ohos.permission.READ_PASTEBOARD（或改用 PasteButton 安全控件），当前无声明、失败静默。

最小修复（任选，按成本递增）：直接属性绑定（最少改动）→ KeyItem 改单对象字面量参数（官方支持引用传递刷新）→ 改 @Component + @Prop → 三个修饰键改 Toggle({type: ToggleType.Button})（BetterSH 同款，语义最正）。推荐直接属性绑定 + Toggle 组合。

### 4.2 会话管理现状

- **双份真相**：ArkTS tabIds/activeTabId（Index.ets:18-19，初始写死 [1]）与 native Vec<TabSession>（lib.rs:131-148）；无 listTabs 快照接口，UI 无法回读。
- **surface 重建即重置**：on_surface_created 新建 AppState（:881-884）→ 标签丢失、id 从 2 重用；ArkTS 数组保留 → 幽灵标签/ForEach key 重复/切换关闭全部失效。这是“切后台回来多标签全丢/关不掉”的结构性原因。
- **后台 tab 不读 PTY**：poll 只监听活动 tab（:57-61），后台输出堆积到 socketpair 写满后**子进程阻塞**；EOF 被静默 break（:184-199），tab 不关、无提示。
- **关闭不闭环**：starshell_session_close 只 SIGHUP + 一次 waitpid(WNOHANG)（procmgr.c:353-370）→ zombie/残留；create_tab 无上限。
- **入口不直观**：标签栏仅 >1 才出现、+ 在设置里、× 热区约 25vp（<40vp 下限）、标签只有 #id、无横向滚动、标签栏出现/消失导致 XComponent 高度跳 32vp（触发 SIGWINCH 重排）。
- 设置 sheet 高 260vp 且无 Scroll（Index.ets:417-421），折叠态 326×326 有裁切风险。

### 4.3 会话形态选项（Pura X 折叠 326×326 sm*md / 展开 440×707 sm*lg，官方 bpta-purax-guide）

| 形态 | 适用 | 成本/风险 | 结论 |
|---|---|---|---|
| A 顶部常驻可横滚 tab 条（修正现状） | 展开态多会话 | 低；吃最紧的竖向空间 | 可做“状态展示+快速切换”，不作为主入口 |
| B 底部 bindSheet 会话列表 | 单手可达、折叠/展开通用 | 中（需补 tab 元数据）；sheet 与软键盘同现需处理 | **推荐主线**：键栏一个“会话”按钮 → 列表（序号/OSC 标题/最近命令），点击切换、长按重命名、新建并入 |
| C 侧栏 SideBarContainer | 平板/2in1/宽断点 | 高；440vp 展开态侧栏 200vp 会把终端压到 240vp | 暂不做（Pura X 不划算） |

不做的边界：
- 不用 Tabs/TabContent 承载终端分页（一页签一内容视图，会把 XComponent 卷进切换，与全局单 STATE 冲突）。
- 不做 BetterSH 式多 Ability 窗口/并排分屏（单 renderer + 全局 STATE 硬约束，需先做 per-surface state）。
- 不做悬停态上下分屏；悬停只做折痕避让 padding。

### 4.4 键栏设计原则（少即是多）

- 默认单行 8 键 ESC/TAB/CTRL/ALT/←/↑/↓/→；可收起第二行 8 键 / - | ~ FN PASTE ⚙ ⌨；FN 层 F1-F12 用 2×6；HOME/END/PGUP/PGDN 收进 FN（滚动已有双指 pan，不必常驻）。
- 统一固定列网格（8 列或 2×6 复用一个 Grid），所有行同列；顺带解决对齐。
- 修饰键 CTRL/ALT 保持一次性、FN latched；用 Toggle 呈现。
- 方向键当前恒发 CSI，未区分 DECCKM 应用光标模式；后续用 libghostty-vt 的 key encoder 替代硬编码（全屏程序兼容）。
- 可配置性只做“标准/紧凑/关闭”三档 + PersistentStorage，不做逐键编辑器。

### 4.5 键盘避让：两条都成立，但语义不同

- **RESIZE（现状，Termux 同款）**：简单，但弹键盘=改行列+SIGWINCH，全屏程序重绘。
- **OFFSET/NONE + keyboardHeightChange 主动滚动光标**：无 SIGWINCH，但遮挡与光标可见要自管。
- 判断：如果目标是“终端行为正确性”，倾向后者；如果要先稳住体验，保留 RESIZE 并把网格最小行数从 8 提高/做滚动。**两者都不要和 attach 混用自动避让**（attach 不产生编辑框，系统不会自动避让）。

### 4.6 真机 10 分钟可验证改动

1. 三个锁存键改直接属性/Toggle → 点 CTRL/ALT/FN 立即高亮。
2. 键栏改固定 8 列 + FN 2×6 → 两行左右边缘对齐、折叠态不裁切。
3. 标签栏常驻（折叠态收胶囊）+ 常驻 +；× 热区 ≥40vp；native 返回 false/0 时不改 UI。
4. 新建会话移出设置，并入会话列表/顶栏；sheet 加 Scroll。
5. PASTE 换 PasteButton（或补权限）并加失败 toast。

---

## 5. 痛点三：包生态与内置命令一致性

### 5.1 复现链（证据）

apt install vim → term-apt 下载索引（term-apt:133-153）→ 只挑 data.tar（:291-312）→ 软链 deferred，目标已存在则复制成真文件，8 轮不解析则写 .starshell_sym sidecar（:319-378）→ 完成。**control.tar 里的 postinst/triggers 从未被读取，没人执行 update-alternatives** → /usr/bin/vim（由 alternatives 生成，不在 deb 数据包里）不存在，只剩 vim.basic。

附带缺口：
- VIMRUNTIME 未设置（procmgr.c:219-236），vim 按 /usr/share/vim/vim91 找 runtime；
- sidecar 对 guest 不可执行（只有 fs_shim 的 is_elf_file 识别）；
- 脚本型命令（#!/bin/sh wrapper）当前跑不起来：applet 侧非 ELF 回落 real_execve（exec_shim.c:161-164），guest 侧 execvp 只接受 ELF（fs_shim.c:217-259），而内核 exec 被禁；
- apt 无 installed 记账/版本判断/remove；未知子命令返回 0（会骗过脚本）；-y 被当包名（term-apt:422-431）。

### 5.2 冲突面

- PATH 里 $SYSROOT/bin 在前（procmgr.c:237-239），且 basename 派发在 ELF 判定之前（exec_shim.c:61-71）→ 装 openssh-client 后 ssh 永远走 dropbear；装 coreutils 后 ls/cp/sed 还是 toybox。
- 两套 shim 规则不一致：交互 mksh 走 exec_shim（会派发内置），bash -c ls 走 LD_PRELOAD=libfs_shim_glibc.so（只认 ELF、无内置派发）→ 同一个 ls 在两种上下文行为不同（ENOENT vs toybox）。
- 内置表自身不自洽：toybox .config 开了 240 个 applet，派发表约 60 个，stub 49 个；awk/expr/gzip 在派发表但编译关闭；md5sum/basename 启用却无 stub。
- 内置 .so 入库且无构建来源（无 CMake/Makefile/build.sh 关联 vendor 源码）→ 版本长期静止，与 apt 生态形成“新包+旧内置”的隐性共存。
- architecture_spec.md:97-100 只规定排除表/PATH/软链代偿，**没有规定同名命令优先级政策**。

### 5.3 选项与推荐组合

| 选项 | 工作量 | 通用性 | 维护 | 失败模式 |
|---|---|---|---|---|
| A 完整 dpkg（control.tar + 跑脚本 + status/alternatives DB + 自带 dpkg） | 月级 | 高 | 高 | 脚本任意行为、递归、覆盖系统库、安全面 |
| B alternatives 轻量解析 + 安装后一次性跑白名单脚本 | 周级 | 覆盖 vi/vim/editor/pager/cc | 中 | 正则漏抓、脚本内 ldconfig/systemctl 中断 |
| C 安装后扫描 + wrapper/索引（实体 ELF 全可用） | 天级 | 中 | 低 | wrapper 需脚本执行能力；argv[0] 要保持 |
| D 只维护内置表、apt 隔离到 /usr/bin | 极小 | 低 | 低 | 仍按 basename 劫持；脚本不可复现 |

推荐组合：**先修派发规则（“真 ELF 优先，stub 才内置”，apt/ssh 只靠 PATH 命中）→ C 的安装索引 + wrapper（exec -a 保留 argv[0]，BetterSH 已实战验证）→ B 的 alternatives“只解析不执行”**。A 不做，D 不照搬（我们无 exec/无符号链接）。

### 5.4 契约与边界

必须支持：alternatives（自有 JSON DB + wrapper，覆盖 vi/editor/pager/cc/java）；软链语义（库复制、命令 wrapper）；ldconfig 可 no-op（LD_LIBRARY_PATH 已覆盖）；update-ca-certificates 应真做（现在只在 EntryAbility 一次性铺 cacert.pem）；trigger 类产物（gschemas/fc-cache/mime）显式降级并提示。

显式拒绝：libc6/libstdc++6/ld.so/dpkg/apt 自身/perl 依赖链/setuid/useradd/mount/systemd 本体。

透明提示：装完打印“跳过 N 个维护脚本（已代偿 M 条 alternatives）”，明细落 sysroot/var/lib/starshell/skipped.json；apt help 明写“非 Debian apt，无 remove/upgrade”；未知子命令改非 0。

### 5.5 验收

apt update 有包数；apt install jq 且 echo 管道输出 1；apt install vim 后 vim --version 可用（无 E484）；bash -c 'ls' 与提示符 ls 一致；apt install -y jq 成功；装 ca-certificates 有提示；重复安装幂等；command -v 唯一且与真实执行一致。

---

## 6. 痛点四：代码质量与架构债

### 6.1 现状地图

- N-API：20 个同步标量接口，无 async/TSFN；d.ts 两份手抄且漂移；9 个死接口。
- 线程：渲染线程常驻（前后台不暂停），present 会发生在 UI 线程/XComponent 回调线程；全局锁内做 Vulkan 提交。
- 错误面：渲染器/PTY spawn/resize 全部 .ok() / let _ =；生产路径零日志；3 处 expect（其中 :873 在 XComponent 回调内，跨 FFI panic 直接 abort）。
- 构建：无 native 构建脚本、产物入库、94MB 未剥离 .so 两份、entry.zip 与 target 入库。
- staging：EntryAbility 同步写 2.5MB rawfile，无 tmp+rename，存在即跳过且无版本 → 升级后新旧库混用、中断留截断。

### 6.2 Top 5 重构（收益/成本）

| # | 项 | 目标 | 最小动作 | 成本 | 时机 |
|---|---|---|---|---|---|
| 1 | 渲染单线程化 | UI 线程任一次 native 调用 <2ms，present 只在 starshell-render | 10 个状态接口去掉同步 pump+render，改为 mark_dirty + wake（已有 eventfd）；surface_changed 同理 | 1~1.5d | 立刻 |
| 2 | 会话生命周期闭环 | 后台不阻塞、退出可见、关闭无残留 | poll 集合加全部 tab fd、每轮 drain；EOF/错误打 dead 标记 + 新增“取会话事件”只读接口；close 改 SIGTERM→限时 SIGKILL→回收 | ~1d | 立刻 |
| 3 | 可观测性 + 错误面 | 黑屏/spawn/swapchain/staging 失败都能定位 | 加 OH_LOG 宏（只初始化/失败路径）；关键 N-API 失败抛可辨识错误，ArkTS 统一 toast | 0.5~1d | 立刻/并行 |
| 4 | staging 原子化 + 版本 | 升级/被杀自愈，冷启不重写 2.5MB | tmp + fsync + rename；版本文件由 versionCode 派生；失败 gate 住 surface 创建 | 0.5~1d | 立刻 |
| 5 | native 构建脚本化 | 一条命令从源码到 entry/libs | scripts/build_native.sh（cargo + c-runtime）；产物移出版本管理 | 1~2d | 之后 |

次优（暂缓）：Index.ets 拆 TerminalSurface/KeyBar/SettingsSheet + 单一 TermBridge facade；tab 单一真相源（先补 listTabs 快照）；tty_shim/fs_shim 合并。

### 6.3 三个不要动

1. XComponent SURFACE + ohos-rs 单库 + 同步标量 N-API 的边界形状——问题在调用时机与返回值语义，不在边界本身，不要 async 化重写。
2. SoftPTY = socketpair + fork + dlopen 的 procmgr 底座——sandbox（无 ptmx/exec=no）下的合理折衷，只需收敛 fork 后子进程段为 async-signal-safe。
3. 单 RenderPass + 三次 instanced draw + R8 图集的 ash 渲染器——职责清晰、脏帧驱动，不要迁 wgpu/Skia。

### 6.4 风险清单

线程安全（锁内渲染/device wait idle、fork 于多线程进程）；N-API 生命周期（surface 重建整份替换 STATE，旧 tab/PTY 全丢）；Vulkan 资源（new 中途失败不回收、resize 后 framebuffers 空可 panic、kitty 纹理失败泄漏）；进程/PTY（WNOHANG zombie、/tmp 残留、后台 fd 不 drain、无 tab 上限）；崩溃恢复（会话/字体/光标全内存、无恢复；staging 可能留坏库；无 onBackPress/onMemoryLevel/onConfigurationUpdate）。

---

## 7. 建议的收敛顺序（非唯一解，按依赖排列）

阶段 0（可并行，半天）：错误日志 + PASTE 权限 + 键栏高亮/网格 —— 立刻可感知，不触碰架构。
阶段 1（1-2 天）：渲染单线程化 + 后台 tab drain + 会话事件/退出提示。**这一步做完，后面所有体验改动才有可信的延迟基线。**
阶段 2（2-4 天）：IME attach 原型（ArkTS 先行，三家 IME 日志验证）→ 补 cursor 几何 → 选区最小子集（ghostty selection + 行区间高亮 + 手柄/菜单）。
阶段 3（2-3 天）：会话列表 sheet + tab 修正 + Pura X 断点/折叠 + OSC 标题元数据。
阶段 4（1 周+）：包生态激活层（派发规则 → 索引/wrapper → alternatives 解析）。
阶段 5（并行）：构建脚本化 + staging 原子化。

### 与官方 Skills 的衔接（留给本地 Agent 动态决定）

| 决策点 | 建议加载的 Skill |
|---|---|
| 构建/真机/文档查询/预览 | deveco-cli |
| IME attach、TextInput 事件、键盘避让、SelectionContainer/Magnifier 能力边界 | hmos-arkui-knowledge-retriever、hmos-one-sdk-skill |
| 折叠态/悬停态/断点布局、避让区、沉浸式 | hmos-multidevice-fold-state、hmos-multidevice-avoid-areas、hmos-window-immersive、hmos-multidevice-scenario-entry |
| 键栏/会话 UI 视觉与 Pura X 形态 | hmos-design-visual-mobile、hmos-multidevice-interaction-methods |
| 刷新范围/滑动/转场性能 | hmos-arkui-performance-analysis |
| API 26 兼容、废弃接口 | hmos-arkts-deprecated-interface-checker、hmos-arkts-syntax-checker |
| native 内存/崩溃 | hmos-native-memleak-analysis、hmos-cppcrash-analysis |

本文只给到“方向 + 边界 + 验收口径”，键位细节、视觉、sheet 形态、alternatives 数据结构等留给本地 Agent 结合 Skills 与真机决定。

---

## 8. 待真机确认（勿臆造）

1. 小艺/百度/搜狗在 Pura X 7.0 上是否真的发 moveCursor/deleteLeft/deleteRight/sendFunctionKey（含滑移手势）。
2. attach 的失败条件（窗口获焦、12800003）与前后台切换后的 re-attach 策略。
3. UIContext Magnifier 能否快照 XComponent SURFACE 内容。
4. NDK TextEditorProxy 回调线程与 Rust 全局 Mutex 的互斥/死锁风险。
5. Pura X 折叠/悬停态下键盘避让与折痕避让的实际表现。
6. ghostty selection FFI 绑定量级（headers 齐全，但 ABI 版本锁定与 libghostty-vt 1.0 行为需验证）。
7. 后台 tab drain 方案对 socketpair 缓冲区与进程数的实际影响（压力：多 tab 跑 yes/下载）。

---

## 9. 关键证据索引

- IME：Index.ets:4,14,24-29,231-263,258-259；lib.rs:504-521；term-vt:753-769。
- 选区：lib.rs:147,245-257,583-603,607-671,740,767,785,814；render:44；ghostty include: selection.h / grid_ref_tracked.h / formatter.h。
- 会话：lib.rs:21,35-103,57-61,125-148,750-821,881-884；procmgr.c:353-370；Index.ets:18-19,180-227。
- 布局：Index.ets:72-91,178-227,360-412,417-421；module.json5:14-18。
- 包生态：term-apt:291-378,422-431；exec_shim.c:44-71,161-164；procmgr.c:17-69,237-239；toybox/.config:101,115,323；fs_shim.c:217-259。
- 构建/可观测：build.rs:4-18；EntryAbility.ets:31-69；lib.rs:865,873,918。
