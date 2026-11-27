# M2 状态（2026-11-27 11:45）

## 本轮进展
- 找到并修掉 coreutils/dpkg 的 syscall 盲区：新增 **statx** 与 **renameat2** 包装（含 RENAME_NOREPLACE），`stat`/`mv` 对 sidecar 软链已正确工作（symlink 27 / MV=0 / readlink 正确）。
- libsasl2-2 / libsasl2-modules-db / libcurl3t64-gnutls 均已安装成功。
- `stat` 增加 sidecar_follow：正确解析 `..` 相对目标并逐级跟随；`lstat` 保持 S_IFLNK。

## git 现状
- 仍报 `unable to install new version of './usr/share/git-core/contrib/hooks'`。
- `dpkg-deb -R` 显示该条目在包内是 **目录**（含示例 hooks），dpkg 在 shim 下对目录 `.dpkg-new`→`hooks` 的 rename 语义仍不兼容。
- 设备上重打包方案失败（dpkg-deb -R 在 shim 下解 control 失败）。

## 下一步
1. 在 **WSL/PC 侧**重打包 git.deb（移除 contrib/hooks 目录），hdc 推送到设备安装；git 其余部分不受影响。
2. 装好后跑 M2 16/16，然后 M3（node/npm）。
