# M1 状态：虚拟根 + PATH 打通，apt 已能联网（2026-11-26）

## 已完成
- P0-1 可重建：`scripts/build_native.ps1` + `scripts/glibc-ohos/`（自建 patched glibc 2.39：匿名可执行段映射、clone3/rseq 禁用）。
- M1 rootfs：Ubuntu Base 24.04.3 arm64 首启原生解包进 sysroot（HAP 63MB）。
- **P0-5 虚拟根（核心已通）**：fs_shim 对 open/openat/stat/lstat/fstatat/access/faccessat/opendir/realpath/fopen/rename/unlink/mkdir/rmdir/chdir/readlink/execve 全部做 guest→sysroot 重映射；`/proc /dev /sys /data /storage /mnt` 直通；返回路径时剥离前缀。
- **P0-6 PATH/桩清理**：procmgr 删除 49 个零字节 applet 桩、PATH 改为 usr/bin 优先；内嵌执行需用裸 syscall 检查 interp（避免被 shim 自拦截）。
- **脚本 shebang 支持**：execve 对非 ELF 解析 `#!`，经 elfloader 加载解释器（`/bin/sh`→rootfs dash）。
- 真机验收（虚拟根生效后）：
  - `cat /etc/os-release` → `PRETTY_NAME="Ubuntu 24.04.3 LTS"`
  - `DPKG_PAGER=cat dpkg -l` → 正常输出表头（读取虚拟 `/var/lib/dpkg/status`）
  - `apt-get --version` → `apt 2.8.3 (arm64)`
  - `apt-get update` → 已走到网络/签名阶段（apt-key 需 shebang 支持，已实现；待解锁后复测）
- UI：改为全屏 + 安全区（状态栏 46vp/导航条 33vp）内缩，终端不再被状态栏遮挡。

## 阻塞 / 待办
- 设备锁屏，`devecocli run` 无法自动解锁（需用户手动解锁后复测 apt）。
- `devecocli run` 的 Smoke 报 FAIL_UI_OVERLAP：命中 1×1 隐藏 IME TextInput 被 XComponent 覆盖，属误报（可把 sink 移出 Stack 消除）。
- 剩余 M1：apt 安装验证（需 rootfs 可写 + maintainer 脚本）、软链运行时语义（sidecar/manifest 全入口）、tty/SIGWINCH（P0-7）。
- 临时探针：`rawfile/debug/probe.txt` 启动 4s 注入终端；M1 收口移除。

## 下一步
解锁后复测 `apt-get update && apt-get install -y --no-install-recommends less perl-modules-5.38`，再跑 `perl -e 'use threads'` 验证 clone3 补丁；随后收口软链与 tty。
