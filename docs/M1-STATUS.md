# M1 状态：apt 安装端到端打通（2026-11-26 21:2x）

## 里程碑
- **apt-get install 成功**：`less` 与 `perl-modules-5.38` 完成下载、解包、配置（`INST=0`，日志出现 "Setting up less (590-2ubuntu2.1)" / "Setting up perl-modules-5.38"）。
- **dpkg unpack/configure 可用**：单包/多包 `dpkg --unpack`、`dpkg --configure -a` 均通过；备份链接、时间戳、chmod/chown、目录创建全部走通。
- apt 状态目录改由 native `termBridge.prepareRuntime(sysroot)` 每次启动递归创建（Rust create_dir_all），解决了 /var/lib/dpkg 缺失问题。
- 真机 UI：全屏 + 安全区内缩（top 46vp / bottom 33vp），状态栏不再遮挡终端。

## 关键 shim 语义（本轮定稿）
- sidecar 软链：`symlink/symlinkat` 任意 errno 都回退为 sidecar（支持 dirfd/cwd/绝对路径），`lstat` 报 S_IFLNK，`rename/unlink` 同步迁移/删除 sidecar，`utimensat/utimes/chmod` 对 sidecar 无操作成功。
- `link/linkat`：虚拟根翻译 + 真 link 失败时拷贝回退（dpkg 备份链接）。
- 之前引入的"sidecar 全链路解析"曾导致路径解析回归（stat/ls 全部 ENOENT），已回退，保留上述最小集。

## 剩余问题
- 安装 `perl` 包（libgdbm-compat4t64/libperl5.38t64/perl）时 apt 调用 dpkg 失败（需看完整日志定位，可能是新目录/sidecar 组合场景）；threads 验证因此未完成。
- P0-7：tty/SIGWINCH（isatty 已按真实 fd 判定，SIGWINCH 仍只到会话 leader）。
- devecocli Smoke FAIL_UI_OVERLAP 为隐藏 IME sink 误报。

## 下一步
1. 定位 perl 包安装失败（apt dpkg 子进程日志）。
2. 完成 `perl -e 'use threads'` 验证 clone3 补丁。
3. P0-7 收口后清理 probe/临时设施并更新 ADR。
