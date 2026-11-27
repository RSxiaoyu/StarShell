# M2 状态（2026-11-27 11:19）

## 已打通
- 干净重置 sysroot + 干净重装流程可用（native resetSysroot + rawfile restage）。
- 已可用命令：bash、coreutils、jq、curl、ssh（OpenSSH_9.6p1）。
- apt update / install / dpkg unpack+configure 主链路可用；perl、perl-modules、libgdbm 全部设置成功。
- 已修 shim：errno、假 root stat 归属、dirfd sidecar、raw 映射守卫、unlinkat(AT_REMOVEDIR)、symlink 物化、link sidecar 备份、账户工具拦截、ldconfig 拦截、apt no-recommends 配置。

## 剩余（M2 收口最后两项）
1. libsasl2-2 unpack：创建 './usr/share/doc/libsasl2-2/changelog.Debian.gz' 符号链接时父目录问题（即使预建 doc 目录仍失败，需看 transform 后的实际路径并补父目录创建逻辑）。
2. git 安装：dpkg cleanup 报 'unable to remove newly-extracted version of /usr/share/doc/git/contrib/hooks: Directory not empty'，需修复目录型 .dpkg-new 的 rename/递归清理（当前 execve 层 rm 拦截只做非递归删除）。

## 下一步
- 修上述两点后重跑 M2 目标 16/16，然后进入 M3（node/npm）。
