# M1 状态：apt 安装可用，perl 链可解包/配置；剩余 ldconfig SIGSYS 与 threads.pm 可见性（2026-11-26 21:4x）

## 本轮打通
- **apt-get install 端到端成功**（less、perl-modules-5.38，INST=0，Setting up 完成）。
- **dpkg 完整链路可用**：unpack、configure、备份链接、时间戳、chmod/chown、目录创建、维护脚本执行。
- perl 依赖链（libgdbm6t64/libgdbm-compat4t64/libperl5.38t64/perl）手动 `dpkg --unpack` + `dpkg --configure` 均成功（UNPACK=0 / CONF=0）。
- 关键 shim 修复：
  - **merged-/usr 映射**：沙箱建不了 /bin /sbin /lib /lib64 软链，统一重定向到 /usr；libc-bin 的 ldconfig 包装脚本因此能跑到。
  - **execvp/execvpe 支持脚本候选**（之前只认 ELF，导致 `ldconfig: not found`）。
  - **SIGSYS 捕获**：被 seccomp 拦截的 syscall 记录并返回 ENOSYS，避免 core dump。
  - prepare_runtime 额外写 ldconfig 空桩（但 apt 解包 libc-bin 会覆盖，见下）。

## 剩余阻塞
- libc-bin postinst 调 ldconfig 触发被 seccomp **kill** 的 syscall（STARSHELL 的 SIGSYS handler 无法恢复 kill 类拦截），apt 在 configure libc-bin 时返回 127；需在解包后、configure 前替换 ldconfig 为桩（dpkg hook）或把 ldconfig 触发从 postinst 绕过。
- `perl -e 'use threads'` 仍报找不到 threads.pm，但 `dpkg -S` 显示文件应位于 `/usr/lib/aarch64-linux-gnu/perl/5.38.2/threads.pm`，且偶发 ls 能看到该文件——疑似 dpkg 写入路径与 guest 查找路径的视图不一致（sidecar/hardlink 组合），需下一步定位。
- P0-7：tty/SIGWINCH 仍未收口。

## 下一步
1. libc-bin：dpkg Pre-Configure 钩子替换 ldconfig 桩。
2. 修 threads.pm 可见性 → 跑 `perl -e 'use threads'` 验证 clone3/rseq 补丁。
3. P0-7 + 清理 probe/临时设施。
