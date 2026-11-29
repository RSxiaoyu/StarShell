# Vendor patches

`native/vendor/*` 以 git submodule（gitlink）钉死上游 commit。submodule 的工作树若有本地改动，
必须能从这里记录的 patch 还原，否则构建不可复现。

## 钉死的上游版本

`git ls-tree HEAD native/vendor/<name>` 记录在父仓库 index 中；`.gitmodules` 提供 URL：

| path | url | commit | 本地改动 |
| --- | --- | --- | --- |
| `native/vendor/dropbear` | https://github.com/mkj/dropbear.git | `99baf1828c13e88de048e641d03694bfe8923251` | `dropbear.patch`（OHOS `getpass` 回退） |
| `native/vendor/ghostty` | https://github.com/ghostty-org/ghostty.git | `57c8bb9dbc97b416980d7c84483666a88245a5f7` | 无（ghostty.patch 已删除） |
| `native/vendor/mksh` | https://github.com/MirBSD/mksh.git | `341752823184238dc9b2b0a22b48da984f25442d` | 无（mksh.patch 已删除） |
| `native/vendor/toybox` | https://github.com/landley/toybox.git | `6a0c0ef5eeb2c43e4feef9781398c1718b8bddcb` | 无（toybox.patch 已删除） |

## 重新生成与校验

在仓库根目录执行（`-c core.autocrlf=false` 保证 patch 是工作树的字节级差异，
否则 Windows 的 CRLF 转换会产生「只有 warning、没有 hunk」的假 patch）：

```pwsh
foreach ($n in 'dropbear','ghostty','mksh','toybox') {
  cmd /c "git -C native/vendor/$n -c core.autocrlf=false diff > docs/vendor-patches/$n.patch 2>nul"
  if ((Get-Item docs/vendor-patches/$n.patch).Length -eq 0) { Remove-Item docs/vendor-patches/$n.patch }
}
# 还原性校验（在对应 vendor 目录内反向 apply 预演）
git -C native/vendor/dropbear apply --reverse --check docs/vendor-patches/dropbear.patch
```

## 说明

- **dropbear**：唯一有本地源码改动的 vendor。`src/compat.c` 末尾增加 `__OHOS__` 下的
  `getpass` 回退（SoftPTY 无 `/dev/tty`）。该工作树文件是 313 行 CRLF + 19 行 LF 的混合换行，
  因此 `core.autocrlf=false` 的 patch 表现为整文件重写（+330/−310）；这是逐字节可还原的差异，
  语义改动只有末尾 20 行 `#ifdef __OHOS__` 块。`git apply --reverse --check` 通过。
- **ghostty / mksh / toybox**：工作树与钉死的上游 commit 逐字节一致（`git diff` 为空，
  `git add -n -u` 为空；`git status` 里的 ` M` 只是 CRLF 期望值造成的 stat 噪声），
  没有可记录的源码差异，因此删除原先 0 字节/仅含 warning 的 patch 文件，而不是伪造为空 patch。
- 新增 vendor 本地改动时：先改 `native/vendor/<name>` 工作树，再按上面的命令重出 patch 并跑反向校验。
