# M1 状态：apt/dpkg + perl threads 全部通过（2026-11-26 22:13）

## 里程碑
- **apt install 端到端**：less / perl-modules-5.38 / perl 完成（INST=0）。
- **dpkg configure 全通**：libc-bin 2.39-0ubuntu8.5 配置成功。
- **perl 线程验证通过**：`perl -e 'use threads; threads->create(...)->join'` → **THREAD_OK**。
  - 证明 clone3 回退/rseq 处理正常（pthread_create 成功）；
  - 证明 sidecar 软链与 dlopen 在真实发行版运行时可穿透。

## 相关 shim 修复（本轮）
- `stat64/lstat64/fstatat64/fstat64`：perl 用 LFS 变体做文件测试，之前未拦截导致 threads.pm "找不到"。
- `dlopen` 路径翻译：ld.so 内部不走 shim，绝对路径经 remap + 中间目录 sidecar 展开后再 dlopen（threads.so 加载成功）。
- execve 拦截 `ldconfig/ldconfig.real` → _exit(0)（Gemini 方案），libc-bin configure 不再 127。
- `resolve_components_host()` 中间目录 sidecar 逐段展开。

## 剩余（收尾）
- P0-7：tty/SIGWINCH（isatty 已真实判定；SIGWINCH 只到会话 leader）。
- 清理开发临时设施：rawfile/debug/probe.txt、EntryAbility 自动探针、GLIBC_BUILD_TAG 流程说明。
- M2/M3：node/npm、真实脚本场景批测。
