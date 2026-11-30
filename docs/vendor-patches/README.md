# vendor 本地改动记录

`native/vendor/` 现在只剩一个子模块 **ghostty**（MIT，`term-vt` 上游），commit 由 gitlink 钉死。
mksh / toybox / dropbear 三个 recovery 子模块及对应内置 `.so` 已随 recovery 路径一起移除，仓库不再提供、也不再构建它们。

当前 vendor 树与钉死的上游 commit 逐字节一致，没有本地 patch。`dropbear.patch` 已删除。

## 新增或修改 vendor 源码时的约定

1. 在对应子模块内完成改动并用 `git -C native/vendor/<name> diff` 生成 patch，放到本目录，命名 `<name>.patch`。
2. 在本文件的表格里记录：子模块、上游 URL、钉死的 commit、patch 文件。
3. 校验方式：

```pwsh
git submodule update --init --recursive
git -C native/vendor/ghostty apply --reverse --check docs/vendor-patches/<name>.patch
```
