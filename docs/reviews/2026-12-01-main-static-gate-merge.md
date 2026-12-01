# main 静态门控合入 + 通用修复落地（2026-12-01）

> 设备：Pura X `VDE-AL10` / HarmonyOS 7.0.0.111 · 分支：`merge/static-svc-rewrite` → `main` · 未 push

## 1. 本回合做了什么

1. **4 个通用门控/文件系统修复在 main 生效**（已含于 main 提交 `ab868b3`），并补了让它们在 rtld 编译单元下可编译的修正（`c3bbbc5`：helper 移出 `!IS_IN (rtld)` 区）：
   - `rootfs.rs` 目录权限自愈（Perl `-T` 不再拒绝 world-writable PATH）
   - `starshell_gate.c` 16 槽模拟硬链 `st_nlink=2`（copy 回退 + stat 折叠 + unlink 回收）
   - `NETLINK_AUDIT` socket 虚拟化（shadow `audit_open()` 不再 abort）
   - shebang 被调用名保留（`addgroup`→`adduser` 分派）
2. **补上 main 上长期潜伏的 shebang 缺陷**：`#!/bin/sh` 解释器是 `/usr/bin/sh → dash` 的 `.starshell_sym` sidecar，shim 之前把解释器映射成宿主字面路径 `/sysroot/usr/bin/sh`，loader 必然 `ENOENT`（任何 `#!/bin/sh` maintainer script 都无法运行）。现改为**把 guest 解释器路径交回门控 execve**，由门控解析 sidecar 后再交给 loader；并新增 `exec_name_hook` 让脚本拿到**被调用名**（`argv[0]` 不可靠：shell 传的是相对命令名）。
3. **门控源码新增 `exec_name_hook` 字段 + 调用点**（`starshell_gate.c`），shim 侧捕获并在 `exec_script` 中使用；`libfs_shim_glibc.so` 重新 zig 构建。
4. **补丁版 glibc 重建**（WSL archlinux，`scripts/glibc-ohos/build.sh`，GNU libc 2.43）并 `install.sh` 回填 `rawfile/glibc/`；`GLIBC_BUILD_TAG` 升到 `ohos-2.43-r9` 以让设备刷新。
5. **合入 static-svc-rewrite 门控**（来自 `exp/full-svc-rewrite` 的静态 gate 实现）：`static_gate.c/h`、`static_gate_entry.S`、`static_rewrite.c/h`、`freestanding.h`；elfloader 改为同源实现并**保留 main 的 QEMU 回退**（仅当 `starshell_static_gate_init()` 不可用时启用，静态 ELF 默认真机走 svc 重写）。
6. **回归脚手架**：`procmgr/selftest.c` + `term-bridge` 的 `runStaticSelftest` + `RootfsManager` 启动后自动跑 `sysroot/usr/local/bin/starcheck.sh`（日志 `files/static-selftest.log`），并把 static-gate 资产从 rawfile 安装到 sysroot。

## 2. 真机回归结果（Single-Gate 默认模式，`.exp-tmp/merge_test6.log`）

### 2.1 静态 ELF 走 svc 重写（无 QEMU）
| 用例 | 结果 | 耗时 |
| --- | --- | ---: |
| `/usr/sbin/ldconfig`（纯静态） | rc=0，`ldconfig -p` 输出 142 libs | **89 ms** |
| `staticgate-go simple/busy/pid/goro`（静态 Go，多 goroutine） | 全 rc=0，`bad=0` | 62–90 ms |
| `staticgate-go tmp`（并发临时文件） | rc=0，`bad=0` | 208 ms |
| 静态→动态 `execve`（`staticgate-go exec`） | rc=0 | — |

### 2.2 通用修复在 Single-Gate 生效
| 用例 | 结果 |
| --- | --- |
| 进程内 `link()`+`stat()` | `nlink_src=2`（模拟硬链生效） |
| `dpkg --configure -a` | **rc=0**（此前 openssh-client 一直 half-configured） |
| `apt-get install -y --no-install-recommends openssh-client` | **rc=0**，`Status: install ok installed` |
| 删掉 `_ssh` 账号后跑真实 postinst | `group_after=_ssh:x:101:`（addgroup→adduser→useradd 全链路通过） |
| `ssh-keygen -t ed25519 -N "" -f /tmp/test_key` | rc=0，私钥 **0600** / 公钥 0644 |
| 动态回归 `ls`/`echo`/`python3`/`node -v` | 全 rc=0 |

> 手工执行 postinst 时 `deb-systemd-helper was not called from dpkg`、`dpkg-maintscript-helper: couldn't identify the package` 是脱离 dpkg 调用的预期告警；真实 `dpkg --configure -a`/`apt-get install` 均 rc=0。

## 3. 尚未覆盖 / 风险

1. `x86_64` 模拟器链路未验证（静态门控仅在 `__aarch64__` 实现，x86_64 为 `-ENOSYS` 桩，动态路径不受影响）。
2. QEMU 回退只在 `starshell_static_gate_init()` 失败时触发；`libqemu_aarch64.so` 仍随包（release 体积可后续再裁剪）。
3. 模拟硬链表为进程内 16 槽、仅对 `link` 源路径抬升 `nlink`（shadow/dpkg 场景已验证足够；跨进程不可见）。
4. 补丁版 glibc 属于预编译二进制，后续 glibc 升级需在 WSL 重跑 `scripts/glibc-ohos/build.sh` + `install.sh`。
5. `exec_name_hook` 扩展了 `starshell_gate_hooks` ABI：**libc 与 `libfs_shim_glibc.so` 必须成对重建**（本提交已同步，tag 升至 `ohos-2.43-r9`）。

## 4. 复现

```pwsh
# 1) 重建补丁版 glibc（WSL/Linux）
wsl -d archlinux -- env -i HOME=/home/xiaoyu PATH=/usr/local/sbin:/usr/local/bin:/usr/bin:/usr/sbin:/bin:/sbin \
  STARSHELL_GLIBC_HOME=/home/xiaoyu/ohos-glibc bash -lc \
  'cd /mnt/d/Code/StarShell && bash scripts/glibc-ohos/build.sh && bash scripts/glibc-ohos/install.sh'
# 2) 原生库 + HAP + 安装
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a
devecocli build
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
hdc shell "aa force-stop com.starshell.app; aa start -a EntryAbility -b com.starshell.app"
# 3) 读取自检日志
hdc file recv /data/app/el2/100/base/com.starshell.app/haps/entry/files/static-selftest.log .
```
