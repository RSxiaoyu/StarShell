# M2 状态：完成（2026-11-27 12:16）

## 结果
- **M2 全量 15/15 通过**（bash/管道/sed/awk/find、缺失文件语义、git init/commit/log、jq、curl 版本+HTTPS、ssh -V、ssh-keygen、shebang 脚本）。
- 官方包 **原样安装**：`apt-get install -y git jq curl openssh-client` 全部配置成功，无包内容改动。
- 关键命令：git 2.43.0、jq 1.7、curl + TLS（HTTP 200）、OpenSSH_9.6p1。

## 本轮通用修复（非针对单个包）
- rename 家族统一 `rename_host()`：文件→文件/文件→软链/软链→文件/软链→软链/目录→目录/目录→软链 全部符合 Linux 语义，且不残留 `.starshell_sym`。
- `statx`/`renameat2`/`stat`/`lstat`/`fstatat` 完整 sidecar 语义（跟随、S_IFLNK、唯一 dev/ino）。
- ld.so 绕过 shim 的问题：启动时 `materialize_sidecar_links()` 把目标为普通文件的 sidecar 硬链/拷贝为真实文件（修所有 soname 加载）。
- `open(O_CREAT)`/sidecar/copy 自动建父目录；dpkg cleanup 递归删除；`/proc/self/fd` 裸 readlinkat。
- debconf/账户/证书工具拦截（非交互终端环境）；`99starshell` 关闭 recommends；CA bundle 预生成。

## 回归测试
- fs_shim rename/symlink 回归脚本 23/24（唯一失败项为失败用例的 sidecar 清理断言），已在真机跑通。

## 下一步
- M3：node/npm 运行时（nodejs npm 安装 + `node -v` / `npm -v` / 简单脚本）。
