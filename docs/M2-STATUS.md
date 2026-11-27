# M2 状态（2026-11-27 11:06）

## 本轮进展
- 干净重置 sysroot 后重新验证（新增 native resetSysroot 调试入口），确认根因修复在新环境同样有效。
- **ssh 已安装可用**：ssh -V → OpenSSH_9.6p1 Ubuntu-3ubuntu13.20。
  - 修掉 addgroup/groupadd 的 audit netlink 问题：execve 层静默成功拦截 groupadd/useradd/groupdel/userdel/groupmod/usermod。
  - 修掉 chgrp _ssh 失败：同样拦截 chgrp/chown。
  - 修掉 update-alternatives 链：link() 对 sidecar 源做 sidecar 复制（dpkg 备份链接）。
- prepareRuntime 新增：写 /etc/apt/apt.conf.d/99starshell（Install-Recommends/Suggests=false，避免 xauth/X11 链路）、预置 _ssh/_apt 行。
- 已安装可用：jq、curl、ssh、adduser。
- M2 最近完整跑：pass=11 fail=4（失败为 git 未装成 + curl 文件偶发缺失）。

## 当前问题
- apt install git curl 失败：dpkg 在 unpack libperl5.38t64 / perl / libcurl3t64-gnutls / git 后出现 dpkg: error while cleaning up（首条错误被 tail 截断，需要看 /tmp/gc.log 前段）。
- 多次失败安装后 dpkg 状态仍有残留，需要清理后再装 git。

## 下一步
1. tail -40 /tmp/gc.log 看 cleanup 前的首条错误，修对应 shim 语义（大概率是 .dpkg-new 删除/rename 组合）。
2. 重装 git，然后 M2 目标 16/16。
3. 之后 M3（node/npm）。
