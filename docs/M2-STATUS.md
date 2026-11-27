# M2 状态（2026-11-27 11:38）

## 本轮进展
- libsasl2-2、libsasl2-modules-db、libcurl3t64-gnutls 均已安装成功（Setting up）。
- git 仍卡在同一处：`unable to install new version of './usr/share/git-core/contrib/hooks': No such file or directory`。
- 已定位：dpkg 把钩子 symlink 的 `.dpkg-new` 重命名成功后，**后续 stat/lstat 校验**通过 shim 的最终组件解析，把 sidecar 解析成其目标（`../../doc/git/contrib/hooks`），目标不存在 → ENOENT → dpkg 判定安装失败。
- 新增修复合入：link/sidecar 路径归一化（`./`）、`sidecar_guest_path/target` 归一化、`rename` 相对路径、`open(O_CREAT)` 父目录、递归 cleanup、裸 readlinkat。

## 下一步（明确）
1. 修 stat/lstat 的 **最终 symlink 语义**：stat 应跟随 sidecar 目标（但 `..` 相对目标要正确解析），lstat 应返回 S_IFLNK 而不是解析后的 target；避免 dpkg 校验误判。
2. 重装 git → 跑 M2 16/16 → M3（node/npm）。
