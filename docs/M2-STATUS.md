# M2 进展（2026-11-26 22:45）

## 已修复（本轮）
- **errno 语义**：glibc `syscall()` 返回 -1 被误当 -errno 取反 → 所有失败路径 errno 变 EPERM；已修正。
- **假 root 的 stat 归属**：stat/lstat/fstatat 在假 root 下把 uid/gid 伪装为 0（git dubious ownership 修复）。
- **dirfd 场景 sidecar**：utimensat/chmod/fchmodat/fstatat/unlinkat/renameat 支持 dirfd != AT_FDCWD（经 /proc/self/fd 解析 host 路径）。
- **unlinkat AT_REMOVEDIR**：不再误走 unlink（修复 rm -rf 报 "Is a directory"）。
- **symlink 物化**：目标为普通文件时改为硬链接/拷贝（apt 在 apt-dpkg-install-* 里用 symlink 指向 deb，dpkg --recursive 必须看到真文件）。
- **debconf 钩子**：prepare_runtime 删除 `/etc/apt/apt.conf.d/70debconf`（PTY 壳下 dpkg-preconfigure 传空包列表）。
- **标准目录预建**：/usr/share/man/man1..9、doc、info、etc/alternatives。

## M2 现状
- 最近一次完整跑：**pass=9~12 / fail=4**；失败集中在 apt 安装 jq/curl/openssh-client 一步。
- 已定位并修复 dpkg --recursive 空目录问题（symlink 物化）；当前 apt 因多次失败安装留下 **broken dpkg 状态**（libssh-4 等 unpacked 未 configure），`apt -f install` 在 20s 内未返回（疑似网络/等待），需下轮先 `dpkg --configure -a` 清理状态再一次性安装依赖链。

## 下一步
1. 清理 dpkg broken 状态（必要时重置 /var/lib/dpkg/updates）。
2. 一次安装完整依赖链并重跑 M2，目标 16/16。
3. 之后进入 M3（node/npm）。
