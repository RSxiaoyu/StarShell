# M2 进展：真机脚本批测 12/16 通过（2026-11-26 22:34）

> 说明（2026-11-29）：本文件名为 `M1-STATUS`，但内容实际记录的是 **M2（包管理/工具链）** 进展。
> M1（渲染闭环）状态见 `architecture_spec.md` 第 6 节与 `M2-STATUS.md`。

## 本轮修复
- **errno 根因**：shim 把 glibc `syscall()` 的 -1 误当 -errno 取反，所有失败路径 errno 变成 EPERM(1)。修正后 `cat 不存在文件` 恢复 ENOENT，git 可正常读取 .git。
- **假 root 的 stat 归属**：`getuid()=0` 但文件 stat uid 仍是 app uid，导致 git 报 dubious ownership。现在 stat/lstat/fstatat 在假 root 下把 st_uid/st_gid 伪装为 0，git init/add/commit/log 全部通过。
- **prepareRuntime 预建目录**：补 `/usr/share/man/man1..man9`、`/usr/share/doc`、`/usr/share/info`、`/etc/alternatives`。
- M2 批测夹具：rawfile `tests/m2.sh` 由 EntryAbility 写入 filesDir 并注入 shell 执行（DEV 用）。

## M2 当前结果（pass=12 fail=4）
通过：bash/管道/sed/awk/find、不存在文件语义、git 全流程、jq。
失败（全部由 apt 安装 adduser/openssh-client 链失败引起）：
- `apt-get install adduser jq curl openssh-client` → RC=100
- dpkg 报 `error setting timestamps of '/usr/share/man/man8/addgroup.8.gz.dpkg-new': No such file or directory`
- 连带 ssh/curl 未安装 → ssh-version/ssh-keygen/curl-net 失败。

## 下一步（已定位方向）
- dpkg unpack 使用 **dirfd（其 root fd）+ 相对路径** 调 `utimensat/chmod/unlinkat/renameat`；当前 shim 的 sidecar 守卫只在 `dirfd==AT_FDCWD` 生效，导致对 sidecar 软链的 `.dpkg-new` 时间戳失败。
- 修法：对 dirfd != AT_FDCWD 的情况，用 `/proc/self/fd/<dirfd>` 拼出 host 路径并做 sidecar 检查/无操作返回。
- 完成后重跑 M2 期望 16/16。
