# M2 状态（2026-11-27 11:27）

## 本轮新增修复
- link_create_host_path 里 /proc/self/fd 改用裸 readlinkat（之前被 shim 的 readlink strip 成 guest 路径）。
- write_sidecar/copy/物化前调用 ensure_parent_dirs（裸 mkdirat）自动建父目录。
- open(O_CREAT) 路径统一 ensure_parent_dirs，修复 dpkg 在不存在父目录下创建 .dpkg-new。
- dpkg cleanup rm 拦截改为递归删除 remove_tree_host（getdents64），修 Directory not empty。

## 当前进度
- libsasl2-modules-db：安装成功（RC=0）。
- libsasl2-2 / libcurl3t64-gnutls / git：仍 RC=1（具体首条错误需在最新构建下再抓）。
- 已稳定可用：bash/coreutils/jq/curl/ssh。

## 下一步
1. 用最新构建抓 libsasl2-2 与 git 的首条 dpkg 错误（head -8），逐个修。
2. 完成后跑 M2 全量，目标 16/16 → M3。
