# M1 状态：虚拟根/身份/时间戳已通，dpkg 卡在沙箱硬链接与软链语义（2026-11-26 21:0x）

## 本轮打通
- 状态栏遮挡：全屏 + 安全区（top 46vp / bottom 33vp）内缩，终端不再被压住。
- fs_shim 虚拟根覆盖：open/openat/stat/lstat/fstatat/statx/statvfs/statfs/access/faccessat/opendir/realpath/fopen/rename/unlink/mkdir/rmdir/chdir/readlink/execve/utimensat/utimes/lutimes/chmod/chmodat 等。
- 脚本执行：execve 支持 `#!`（apt-key、dpkg-preconfigure 依赖）。
- 假 root：getuid/geteuid/getgid/getegid 返回 0（STARSHELL_FAKE_ROOT=1），chown 系列假成功；dpkg 的超级用户检查已通过。
- 假 pty：posix_openpt/grantpt/unlockpt/ptsname 返回会话 tty；isatty 改为真实判定（修好 tar 拒绝从终端读）。
- mkstemp/mkostemp/mkstemps/mkdtemp 支持虚拟根（修好 apt 临时文件）。
- apt 状态目录（/var/lib/apt/lists/partial、/var/cache/apt/archives/partial、/var/log/apt 等）由 EntryAbility 每次启动创建。
- 真机结果：`apt-get update` 成功（UPD=0，列表落盘）；`apt-get install` 能完成下载并进入 dpkg unpack，dpkg 已读 DB（4370 files）并开始覆盖 perl-base。

## 当前阻塞（dpkg unpack）
- `unable to make backup link of './usr/bin/perl' before installing new version: No such file or directory` —— dpkg 依赖 **硬链接**（沙箱限制未知，需 link/linkat 虚拟根 + 失败回退 copy）。
- 更根本：包内含大量 **symlink**，沙箱只能建 sidecar；需要把 sidecar 语义接进 stat/lstat/open/readlink 全链路，dpkg 才能校验并安装。
- apt 的 debconf 钩子 `dpkg-preconfigure` 需要 perl-modules（当前 perl-base 缺 warnings.pm），安装 perl-modules 前该钩子报错但可忽略。

## 下一步
P0-5 收尾：link/linkat + symlink 全入口语义（含 dpkg 备份回退 copy）→ 重启 apt install less perl-modules-5.38 → `perl -e 'use threads'` 验证 clone3 补丁 → P0-7 tty/SIGWINCH。

## 临时设施
`rawfile/debug/probe.txt`：启动 4s 注入终端；glibc 重建需 bump GLIBC_BUILD_TAG。devecocli 的 Smoke FAIL_UI_OVERLAP 为隐藏 IME sink 误报。
