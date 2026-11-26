# M1 状态：真发行版用户态已在真机跑通（2026-11-26）

## 已完成
- P0-1 可重建：`scripts/build_native.ps1` 一条命令产出 glibc shim / OHOS shim / procmgr+elfloader / term-bridge；重建的两份 shim 与入库版本**导出符号完全一致**（glibc 45/45，musl 14304B 字节一致）。
- rootfs 资产：`scripts/fetch_rootfs.ps1` 固定 Ubuntu Base 24.04.3 arm64（sha256 校验）；M1 期间以 rawfile 内嵌（HAP 35→63MB），发布版改为首启下载。
- 原生解包：`start_rootfs_stage` 后台线程解 tar.gz 到 sysroot（沙箱不能建软链 → 194 条写入 `sysroot/.starshell/symlinks.tsv`，其中 93 条目标是普通文件的先物化为副本，供动态链接器解析 soname）。
- 真机结果（Pura X / HOS 7.0.0.111）：
  - 解包：`files=2559 dirs=654 links=194 materialized=93 hardlinks=2`，约 10s。
  - `bash --version` → GNU bash 5.2.21(1)-release (aarch64-unknown-linux-gnu)
  - `dpkg --version` → Debian 'dpkg' 1.22.6 (arm64)
  - `perl -v` → perl 5.38.2 (aarch64-linux-gnu-thread-multi)
  - 均由 elfloader + patched glibc 2.39 原生执行（非 qemu）。

## 尚未完成（M1 剩余）
1. 软链运行时语义：当前只"物化文件目标"，`ln -s/readlink/lstat/readdir/realpath/rename` 仍走旧 sidecar 逻辑（P0-5，BetterSH 检查表 22 条验收）。
2. 虚拟根（proot 语义）：guest 读 `/etc/passwd`、`/var/lib/dpkg`、`/usr/lib/...` 仍落到宿主；apt/dpkg -l 因此不可用（P0-5）。
3. exec 收口：真 ELF 优先于内置 basename 派发；PATH 仍以 `sysroot/bin` 的 0 字节 stub 优先（P0-4/P0-6）。
4. tty：`isatty` 对重定向也恒真，SIGWINCH 只到会话 leader（P0-7）。
5. patched glibc 补丁源缺失：`scripts/build_libc_patched.sh` 仍只是注释，clone3/rseq/fopen 迭代受阻塞。
6. 临时探针：`Index.ets` 的 `onRootfsStaged` 会在首次解包完成时自动执行一次验收命令，M1 收口时删除。

## 下一步顺序
P0-5（虚拟根 + 软链全入口）→ P0-4/P0-6（exec/PATH）→ P0-7（tty/SIGWINCH）→ 真 `apt-get update/install` → M3 node/npm。
