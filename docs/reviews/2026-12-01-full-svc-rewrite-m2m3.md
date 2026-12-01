# exp/full-svc-rewrite 真机实验报告（M2/M3 打通 + 量化对比）

> 分支：`exp/full-svc-rewrite`（未改 `main`、未 push） · 设备：Pura X `VDE-AL10` / HarmonyOS 7.0.0.111 / aarch64 · 日期：2026-12-01
> 开关：`STARSHELL_FULL_SVC_REWRITE=1`（零 glibc 源码补丁，加载 rootfs 原生 `ld-linux-aarch64.so.1` + `libc.so.6`，加载期 + `mmap`/`mprotect` 期重写全部 `svc #0`）

## 1. 结论

- **M2 全绿**：`apt-get install -y --no-install-recommends openssh-client` → `rc=0`、`dpkg -s openssh-client` = `install ok installed`；5 个 `.deb` 全部解包+configure；`ssh-keygen -t ed25519 -N "" -f /tmp/test_key` → `rc=0`，私钥 `0600`、公钥 `0644`；`ssh -V` = `OpenSSH_10.2p1 Ubuntu-2ubuntu3.8, OpenSSL 3.5.5`。
- **M3 全绿**：`python3` 3.14.4（`import json, ssl, ctypes` 通过，`ctypes` 指针 8 字节）；`gcc` 15.2 编译 C 程序并执行、`gcc -shared` + `dlopen` 返回 42；`node` v22.22.1（V8 JIT）执行 1e6 次循环 + 箭头函数内联无崩溃。
- **零未定义 libc 符号**：`llvm-nm -u` 对 `elfloader.o / static_gate.o / static_rewrite.o / static_gate_entry.o / guest_switch.o` 只列出 13 个内部 `starshell_*` 交叉引用，无任何 libc 符号。
- 真机 `/proc/self/maps` 证实在 full 模式子进程里加载了 `sysroot/usr/lib/aarch64-linux-gnu/libc.so.6`（rootfs 原生），Single-Gate 基线只加载 `glibc-ohos/libc.so.6`（补丁版）。

## 2. main `2cb1ea8` / `04df2ad` 加固项同步评估

| 加固项 | exp 分支状态 | 处理 |
| --- | --- | --- |
| `starshell_gate.c` 路径处理（`sg_normalize_path`、解析失败返回真实 errno 而不是落回宿主 syscall） | exp 分支该文件与 merge-base 相同，缺少 330 行加固 | **整体移植 main 版本**（`git show main:...` 字节级替换，LF 保持），static_gate.c 直接 `#include` 该文件，编译通过 |
| `elfloader.c` guest 栈边界（字符串区溢出检测、`ptr_slots`/auxv 完整栈占用校验、64 KiB 红区、失败全量 `munmap`） | exp 分支确实缺失 | **移植** `stack_layout_fail` + `__builtin_*_overflow` 校验，适配 exp 的 `out_envc/kept_envc` 环境裁剪分支 |
| `termios` ABI（内核 36 字节 `struct termios` vs glibc 60 字节） | exp 的 static_gate.c 用 NDK bionic `struct termios`（36 字节＝内核 ABI）编译，gate 内直接按内核布局读写，**不需要**该修复；仅 Single-Gate 的 `fs_shim_tty.c`（zig/glibc 头）存在旧写法，属基线遗留 | 未移植（记录为基线遗留风险） |
| `04df2ad` `build_native.ps1` 删除 `libfs_shim.so` 旧产物构建 | exp 的 `build_native.ps1` 仍保留该步骤 | 未移植（不影响本实验，注释记录） |

## 3. 卡点根因与修复（全部为门控层通用修复，非魔数 hack）

### 3.1 `execve` 错误码透传（本任务主阻塞）
`starshell_static_execve_hook` 通过 `starshell_call_on_stack()`（汇编 trampoline，声明返回 `long`）调用 `starshell_elf_load_and_exec()`（实际返回 `int`）。AArch64 写 `w0` 会零扩展高 32 位，因此 loader 的 `-ENOENT(-2)` 到达 C 侧变成 **`0x00000000FFFFFFFE = +4294967294`**，`rc < 0` 为假 → 统一被改写成 `-ENOEXEC(-8)` → 原生 glibc `execvpe()` 对 `/usr/local/bin/dpkg-split` 触发 `/bin/sh` 回退（`cannot open ...`），PATH 搜索中断，dpkg 解包失败。

修复：`static_gate.c` 增加 `sg_call_loader_on_stack()`，把 trampoline 结果 `(int)` 重新符号扩展；`sg_exec_script` 同步修正。修复后 PATH 探测恢复 `ENOENT`，dpkg 正常跳到 `/usr/bin/dpkg-split`。

### 3.2 门控层通用 hardlink `st_nlink` 模拟（HarmonyOS 拒绝 `link(2)`）
真机实测 app/shell 域下 `link(2)` 一律 `EPERM`（`/data/local/tmp` 同样拒绝）。门控原本只做拷贝回退，`shadow` 的 `do_lock_file()` 依赖 `link()` 后 `nlink == 2` 判定持锁，于是 `useradd/groupadd` 报 `lock file already used (nlink: 1)`。

按约定实现 16 槽进程内模拟硬链表 `{dev, ino, dst_host_path}`：
1. `linkat` 因宿主拒绝回退 `sg_copy_file_host` 成功后，`stat(src)` 记录 `(st_dev, st_ino)` 与 `dst_host_path`；
2. `fstat`/`newfstatat`/`statx` 返回路径命中且 dst 仍存在时把 `st_nlink` 抬到 2（`statx` 同步 `stx_nlink`）；
3. `unlinkat` 删除 dst 时移除槽位；dst 消失的槽在命中检查时惰性回收。

### 3.3 audit netlink 虚拟化（shadow 强制 `audit_open()`）
应用无 `CAP_AUDIT_WRITE`、内核不提供 audit netlink，`shadow` 的 `audit_open()` 失败即 `exit(1)`。门控对 `socket(AF_NETLINK, ..., NETLINK_AUDIT)` 返回一个无害的 AF_UNIX socket（审计记录是旁路信息，工具忽略 `audit_log_user_message` 失败），`useradd/groupadd` 得以执行。

### 3.4 shebang 脚本“被调用名”保留（`addgroup` → `adduser`）
`/usr/sbin/addgroup` 是指向 `adduser` 的 symlink（sidecar 表示）。execve 解析 sidecar 后丢掉原始 spelling，脚本 `$0` 变成 `/usr/sbin/adduser`，于是 `addgroup --system _ssh` 被当成 adduser 执行（建了 user 而非 group），postinst `chgrp _ssh` 失败。门控在 execve/execveat 解析前记录 guest spelling，`sg_exec_script` 用它作为解释器的脚本参数；修复后 `getent group _ssh` = `_ssh:x:101:`。

### 3.5 运行期目录权限（Perl taint 拒绝 world-writable PATH）
rootfs 解包器仅对文件应用 tar 模式，隐式创建的父目录沿用进程 umask（app umask=0 → 0777），`/usr`、`/usr/bin` 等 777 使 `#!/usr/bin/perl -T` 的 adduser 拒绝启动（`Insecure directory in $ENV{PATH}`）。`rootfs.rs::ensure_guest_layout` 新增 `repair_guest_dir_modes()`：每次启动遍历 sysroot，目录去除组/其他写位（`/tmp`、`/var/tmp`、`/dev/shm` 保持 1777），自愈已有 staging，无需重新解包。

## 4. 真机量化对比（Pura X，同机同脚本，3 次取中位数）

| 用例 | 全量 svc 重写（零 glibc 补丁） | glibc Single-Gate（补丁版） | 比值 |
| --- | ---: | ---: | ---: |
| `/bin/echo` ×50 | 2376 ms（47.5 ms/次） | 1478 ms（29.6 ms/次） | 1.61× |
| `python3 -c 'import json,ssl,ctypes'` | 274 ms | 177 ms | 1.55× |
| `node -e '1e6 循环'` | 564 ms | 520 ms | 1.08× |
| `gcc -O2 hello.c` | 544 ms | 524 ms | 1.04× |
| `./hello`（gcc 产物） | 115 ms | 55 ms | 2.09×（抖动大：65~170 ms） |
| `gcc -shared libx.so` | 642 ms | 383 ms | 1.68× |
| `apt-get update`（gpgv 直通） | 2988 ms（2639/3337） | 3084 ms（2871/3296） | 0.97× |

解读：
- **进程创建/短命进程**（`echo`、`gcc` 产物）在 full 模式慢 1.6~2.1×：每次 exec 要走原生 `ld.so` 依赖解析，并对每个新映射的 `.so` 可执行页做 `svc` 扫描 + 桩分配 + `mprotect`（Single-Gate 的补丁版 glibc 是“一次门控、无扫描”）。
- **长跑运行时**（`node` V8 JIT、`python3`、`gcc` 编译主体）差距收窄到 1.0~1.1×，说明稳态 syscall 开销基本可忽略。
- **`apt-get update` 是网络/IO 主导**，两种模式无显著差异。
- 全量重写的收益：**零 glibc 补丁**、镜像可换任意 Ubuntu 原生 libc；代价是 exec/映射密集路径的扫描开销与 ~1.0× 稳态税。

## 5. 代码量

- 实验分支相对 main merge-base（`ad24809`，排除 vendor/二进制/rootfs 资产）：**约 +4035 / -513 行**，其中 `freestanding.h`（未跟踪）另 +291 行。
- 本会话新增/修改（净）：约 **+290 行**，集中在：`scripts/glibc-ohos/starshell_gate.c`（模拟硬链表 + exec 名保留 ≈135）、`static_gate.c`（trampoline 符号扩展 + audit socket ≈50）、`elfloader.c`（栈边界加固 ≈55）、`rootfs.rs`（目录权限自愈 ≈49）。

## 6. 剩余风险点

1. **模拟硬链表是进程内 16 槽**：跨进程 link→stat 不可见；同一 inode 被多进程并发 link 时 `nlink` 只对源路径生效（shadow/maintscript 场景已验证足够）。
2. **`nscd` 子进程 `SIGSEGV`（signal 11）**：shadow 在 `nscd_flush_cache()` 里 fork 子进程 exec 缺失的 `/usr/sbin/nscd` 后子进程崩溃；父进程只打 warning、不影响 rc。疑似 fork 子进程内“exec 失败返回路径”的栈/状态问题，未根因定位（不建议在 M2/M3 量产路径依赖 nscd）。
3. **裸 `svc` 或未重写页仍可绕过门控**：仅文件映射的可执行页被重写，纯匿名 JIT 页（V8/libffi）按设计跳过；若 guest 生成不经过门控的代码，路径虚拟化失效。
4. **`link(2)` 语义仍不完整**：拷贝语义下两个名字的写入会分叉；dst 侧 `st_nlink` 不抬升（表只按源身份命中）。
5. **Single-Gate 基线的 `fs_shim_tty.c` 仍是旧 termios 写法**（main `2cb1ea8` 已修，本分支未移植，属基线遗留）。
6. 性能数据是单机单次采样（3 reps），apt 计时受设备网络代理影响，仅作量级对比。

## 7. 复现路径

```pwsh
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a
devecocli build
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
hdc shell "aa force-stop com.starshell.app; aa start -a EntryAbility -b com.starshell.app"
# 自检脚本随 HAP 安装到 sysroot/usr/local/bin/starcheck.sh，由 EntryAbility 自动执行
hdc file recv /data/app/el2/100/base/com.starshell.app/haps/entry/files/static-selftest.log ./static-selftest.log
```

关键日志：本仓库 `.exp-tmp/m2e.log`（M2 全绿）、`.exp-tmp/m3a.log`（M3 全绿）、`.exp-tmp/bench2.log`（量化对比原始数据）、`.exp-tmp/apt_full.log`（修复前失败现场）。
