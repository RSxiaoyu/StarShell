# M1 完成：Ubuntu 根文件系统 + apt/dpkg + perl threads + SIGWINCH（2026-11-26 22:18）

## M1 验收结果（真机 HUAWEI Pura X / HOS 7.0.0.111）
- **发行版用户态**：Ubuntu Base 24.04.3 arm64 原生运行（elfloader + 自建 patched glibc 2.39，无 qemu）。
- **apt/dpkg 完整可用**：
  - `apt-get update` 成功；
  - `apt-get install` 成功安装 less / perl-modules-5.38 / perl 等（维护脚本、configure、triggers、pager、ldconfig 全部走通）；
  - `dpkg -l` 显示 **97 个 ii 包**。
- **运行时语义**：
  - `cat /etc/os-release` → Ubuntu 24.04.3 LTS；
  - `perl -e 'use threads' ...` → **THREAD_OK**（clone3/rseq、dlopen、sidecar 软链、stat64 全部验证）；
  - `ln/stat/lstat/rename/unlink/utimens/mkstemp` 等虚拟根语义可用。
- **SIGWINCH**：procmgr 扫描 /proc 按 session id 广播，会话内子进程可收到（GOT_WINCH 验证）。
- **UI**：沉浸式全屏 + 安全区内缩（top 46vp / bottom 33vp），状态栏不再遮挡终端。

## 关键实现（可复现）
- `scripts/build_native.ps1`：OHOS shim / glibc shim / procmgr+elfloader / term-bridge。
- `scripts/glibc-ohos/`：patched glibc 2.39（匿名可执行段映射、clone3/rseq 禁用）构建脚本。
- `scripts/fetch_rootfs.ps1`：rootfs 资产固定 sha256。
- fs_shim 虚拟根：路径重映射 + merged-usr + 中间目录 sidecar 逐段展开 + sidecar 语义 + stat64 族 + dlopen 翻译 + ldconfig execve 拦截 + SIGSYS 恢复。
- procmgr：apt 状态目录、PATH/stub 清理、假 root env、SIGWINCH 会话广播。

## 已清理
- 开发期自动探针（rawfile/debug/probe.txt、EntryAbility runProbe）已移除；应用启动后为干净 shell。

## 下一步（M2/M3）
- M2：真实脚本场景批测（bash 脚本、git、ssh、apt 常用包）。
- M3：node/npm 运行时（需 pthread、dlopen、/proc、网络等更多语义验证）。
