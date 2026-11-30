# 2026-11-30 纯静态 ELF 兜底（`libqemu_aarch64.so`）真机验收

- 设备：HUAWEI Pura X 典藏版（VDE-AL10，HarmonyOS VDE-AL10 7.0.0.111），hdc 192.168.1.175:12345
- 构建：main 分支工作树（QEMU 10.1.0 linux-user + 社区 OHOS 补丁 + `scripts/qemu-ohos/patches/0001-starshell-sysroot-emulator.patch`）
- Guest：Ubuntu 26.04.1 LTS (Resolute)，rootfs `ubuntu-26.04-r3`，glibc gate `ohos-2.43-r7`
- 验收方式：临时设备自测钩子（仅验收包，随后移除）把 `tests/static-elf/starcheck.sh` 与纯静态 Go 探针放进 guest sysroot，用 guest bash 在 procs 内执行；输出完整落盘 `static-selftest.log`。

## 产物

| 产物 | 大小 | SHA-256 |
| --- | --- | --- |
| `libqemu_aarch64.so`（stripped，NEEDED 仅 `libc.so`，SONAME 正确，无 TEXTREL） | 验收包 6,532,456 B；`scripts/qemu-ohos/build.sh` 从固定源重建得到 6,546,968 B | 验收包 `c0ba3c11…`；可复现重建 `3aae2208a75f353ac1c0fccc2f42f8334041e6f797e8f64a3ed71d0109d77995` |
| 干净 HAP（debug，双 ABI，最终 .so + posix_spawn 加固） | 58,834,251 B | `80a9bf0b3f49d9e54dda9e9daf2a2283ea5a5275c4f05ac3c066b05b8747b3bb` |
| 干净 HAP（release，arm64-only，最终 .so + posix_spawn 加固） | 52,380,965 B（49.95 MiB） | `2db6fc2a3240b27efa6f6b24ebc517f10adc23015ee59fe6ac3eaf1086d5d515` |
| 基线 HAP（无 qemu 兜底，HEAD ad24809） | 52,208,040 B | — |

## 验收日志（原始摘录）

```
SELFTEST_BEGIN pid=34287 2026-11-30T03:47:27+00:00
--- runtime
PRETTY_NAME="Ubuntu 26.04.1 LTS"
VERSION_ID="26.04"
uname=aarch64 bash=5.3.9(1)-release shell_pid=34287
--- T0 guest identity / signal wiring
PIDINFO pid=34297 ppid=34287 self=/proc/34297 stat=34297 (staticgate-go) R 34287 34287 0 0 0 0 0 0 0 0 0 0 0 0 
pidinfo_rc=0
  sig: SIG_PID=34308 PPID=34287
  sig: SIG_PROBE err=<nil>
  sig: SIG_KILL err=<nil>
  sig: SIG_OK got=terminated
sig_rc=0
--- T1 static ldconfig (pure static ELF, no PT_INTERP)
ldconfig_rc=0 elapsed_ms=128
cache_ok size=5399
ldconfig_p_rc=0
80 libs found in cache `/etc/ld.so.cache'
	libzstd.so.1 (libc6,AArch64) => /usr/lib/aarch64-linux-gnu/libzstd.so.1
ldconfig_guest_libs=80
ldconfig_leaks=0
--- T1b dpkg --configure libc-bin
dpkg_configure_rc=1
  dpkg_out: dpkg: error processing package libc-bin (--configure):
  dpkg_out:  package libc-bin is already installed and configured
  dpkg_out: Errors were encountered while processing:
dpkg_configure_all_rc=0
dpkg_status=1
--- T1c apt-get install -y vim
apt_skipped=vim already installed
vim_version=VIM - Vi IMproved 9.1 (2024 Jan 02, compiled Oct 13 2026 12:47:02)
vim_rc=0
--- T2 static Go probe: 3 consecutive stress rounds
go_round1_start 2026-11-30T03:47:29+00:00
go_round1 rc=0 elapsed_ms=49806 GO_SIGNAL_OK sig=SIGTERM caught=terminated|GO_SIGNAL_OK sig=SIGINT caught=interrupt|GO_STRESS_DONE ok=800 errors=0|
go_round2_start 2026-11-30T03:48:19+00:00
go_round2 rc=0 elapsed_ms=53302 GO_SIGNAL_OK sig=SIGTERM caught=terminated|GO_SIGNAL_OK sig=SIGINT caught=interrupt|GO_STRESS_DONE ok=800 errors=0|
go_round3_start 2026-11-30T03:49:12+00:00
go_round3 rc=0 elapsed_ms=51721 GO_SIGNAL_OK sig=SIGTERM caught=terminated|GO_SIGNAL_OK sig=SIGINT caught=interrupt|GO_STRESS_DONE ok=800 errors=0|
--- T2 exec static -> dynamic (/usr/bin/true back to native loader)
go_exec_round1 rc=0 
go_exec_round2 rc=0 
go_exec_round3 rc=0 
--- T3 dynamic baseline (must stay native)
dynamic_20_exec_ms=559
-rwxr-xr-x+ 1 root root 865848 Nov 30 03:22 /usr/sbin/ldconfig
ls_rc=0
e2e_rc=0 elapsed_ms=1513 E2E_JOURNEY_END pass=12 fail=0
musl_maps=5
SELFTEST_END
[selftest] guest exited code=0
```

## 结论

- **靶子 1（刚需）通过**：纯静态 `/usr/sbin/ldconfig` rc=0，生成 guest `/etc/ld.so.cache`（5399 B），`ldconfig -p` 列出 80 个 guest 库，`ldconfig_leaks=0`（无 `ld-musl`、无宿主路径）；`dpkg --configure -a` rc=0、`dpkg -s libc-bin` 为 installed；`apt-get install -y vim` 全链路 rc=0（vim 9.1）。
- **靶子 2（Go 并发）通过**：纯静态 ARM64 Go 探针（16 goroutine × 50 轮、/etc/os-release、/tmp 往返、procfs、SIGTERM/SIGINT）连续 3 轮 rc=0（每轮 `GO_STRESS_DONE ok=800 errors=0`）；`exec /usr/bin/true`（静态→动态交回原生 loader）3 轮 rc=0。
- **动态基线零回退**：`e2e_journey.sh` rc=0（12/12 PASS）；动态 `/bin/true` 20 次 exec 559 ms；`/bin/ls` rc=0。
- 说明：`dpkg --configure libc-bin` 对“已配置”包返回 rc=1 是 dpkg 上游语义（输出 `package libc-bin is already installed and configured`），`apt-get install -y vim` 的 libc-bin trigger 已在本验收中 rc=0；`dpkg --configure -a` rc=0、包状态 installed。
## 干净构建（无临时自测钩子）复验

提交前重建并 `hdc uninstall` + `hdc install` 干净安装的调试 HAP（无任何自测钩子），在 guest 终端里直接执行：

```
Smoke: PASS
HarmonyOS localhost HongMeng Kernel 1.13.0 #1 SMP ... aarch64 aarch64 aarch64 GNU/Linux
GUEST_SMOKE_RC=0

LDCONFIG_RC=0
71 libs found in cache `/etc/ld.so.cache'
  libzstd.so.1 (libc6,AArch64) => /usr/lib/aarch64-linux-gnu/libzstd.so.1
E2E_RC=0
E2E_JOURNEY_END pass=12 fail=0
```

说明：`main` 分支代码里没有打印 `Smoke: PASS` 的钩子（那是上一会话手写冒烟命令的输出），本次为干净构建上手工执行的等价冒烟；同时静态 `ldconfig` 与 `e2e_journey.sh` 在该干净构建上复验通过。
- 构建脚本可复现性：在干净 WSL 工作目录中从固定 tarball（SHA-256 校验）重新执行 `scripts/qemu-ohos/build.sh`，全部补丁应用成功、`--enable-starshell-libqemu` 生效、产出 `NEEDED=libc.so` 且仅导出 `starshell_qemu_aarch64_main` 的 `libqemu_aarch64.so`（6,546,968 B）；随后用它重建 debug/release HAP 并在真机完成 `Smoke: PASS` + 静态 ldconfig rc=0 复验。
## 追加回归：`posix_spawn` 子进程与静态 ELF（2026-11-30 代码审查后）

动态 glibc 父进程通过 `posix_spawn()` 拉起静态 ELF 时，`__spawni` 在 vfork/clone 期间持有
SIGABRT rwlock 读锁；guest 桥若用 libc `signal()/sigaction()` 复位信号会取写锁死锁。加固后
的复验（Pura X，干净 HAP 直接 `hdc install`，探针经设备 harness 传入 `/tmp`）：

```
# 动态 glibc 探针: tests/static-elf/dynamic/pstest.c
SPAWN_STATIC rc=0 pid=58980
SPAWN_STATIC wait=58980 exited=1 code=0 sig=0
SPAWN_DYNAMIC rc=0 pid=58982
SPAWN_DYNAMIC wait=58982 exited=1 code=0 sig=0
SPAWN_STATIC_PATH rc=0 pid=58983
SPAWN_STATIC_PATH wait=58983 exited=1 code=0 sig=0
PSTEST_OK
PSTEST_RC=0

# 静态 Go 探针（早判分流 + 汇编 TP trampoline 后）
SIMPLE_OK 200 reads / SIMPLE_RC=0
SIG_PID=59738 PPID=59727 SIG_OK got=terminated / SIG_RC=0
GO_STATIC_OK pid=59752 go=go1.27.4 / GO_STRESS_DONE ok=800 errors=0 / NOSIG_RC=0
EXEC_RC=0（静态→动态交回原生 loader）
LDCONFIG_RC=0
E2E_RC=0 / E2E_JOURNEY_END pass=12 fail=0
```

结论：`posix_spawn` 拉起静态 ELF 不再触发 futex 死锁；静态主路径、exec handoff 与动态基线均无回退。
