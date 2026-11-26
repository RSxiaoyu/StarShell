# M1 状态：apt/dpkg 完整可用；perl threads 仍卡在 @INC 查找（2026-11-26 22:0x）

## 已打通
- **apt install 端到端**：less、perl-modules-5.38、perl 全部完成（INST=0）。
- **dpkg configure 全链路**：`dpkg --configure -a` 成功 `Setting up libc-bin (2.39-0ubuntu8.5)`。
- **ldconfig 拦截生效**：execve 入口按 basename 拦截 `ldconfig/ldconfig.real` → `_exit(0)`；apt 升级覆盖文件也不受影响（LDC=0，libc-bin configure 通过）。
- **中间目录软链展开生效**：`resolve_components_host()` 逐段展开 sidecar；`/usr/lib/aarch64-linux-gnu/perl/5.38`（→5.38.2）下的 `threads.pm` 已能被 `open()` 打开（OPEN=OK）。

## 剩余
- `perl -e 'use threads'` 仍报 "Can't locate threads.pm in @INC"，但：
  - `dpkg -S` 确认文件在 `libperl5.38t64`；
  - 直接 `perl -e 'open(..., "/usr/lib/aarch64-linux-gnu/perl/5.38/threads.pm")'` 返回 **OPEN=OK**。
  - 说明 perl 内部 @INC 搜索路径与 shim 的 open/stat 视图仍有细微差异（可能是 perl 用 openat/fstatat 组合或对 @INC 目录先做 stat 再拼路径），下一步用 STARSHELL 调试日志比对具体 syscall 路径。
- P0-7 tty/SIGWINCH 未收口。

## 下一步
1. 记录 perl require 期间实际调用的 open/stat 路径（shim 增加 STARSHELL_PATH_DBG 日志）定位差异。
2. threads 通过后验证 clone3/rseq 补丁。
3. P0-7 + 清理 probe/临时设施。
