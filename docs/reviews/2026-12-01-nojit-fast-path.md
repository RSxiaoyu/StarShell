# 无 JIT 模式（`STARSHELL_FORCE_QEMU=1`）QEMU TCI 优化与同架构 Thunking 实测报告（2026-12-01）

> 设备：HUAWEI Pura X（Wi-Fi hdc `192.168.1.175:12345`，AArch64）· 实验分支：`exp/nojit-fast-path`（基于 `main` @ `7e88e7d`，未修改 `main`，未执行 `push`）

## 1. 验证约束与方法

- **强制无 JIT 链路**：所有阶段均在 `STARSHELL_FORCE_QEMU=1` 下通过 `starshell_qemu_global_dispatch` 启动 `/bin/bash`，全程不调用 `prctl(0x6a6974)`、不注入 `glibc-ohos` / `LD_PRELOAD`（日志首行验证 `[selftest] mode=qemu-global STARSHELL_FORCE_QEMU=1 (no prctl-jit, no LD_PRELOAD)` 与 `NOJIT_BENCH_BEGIN force_qemu=1 ld_preload=unset node_opts=--jitless`）。
- **基准套件（每阶段 3 次运行取中位数）**：
  - **B1（纯 CPU）**：`bench_cpu`（300,000 次试除素数判定，`primes=25997`），记录耗时与 `events/s`（因 sysroot 未安装 `sysbench`）。
  - **B2（内存/字符串密集）**：`bench_mem`（动态链接 `libc.so.6`，64 MiB `memset`+`memcpy`+`memcmp`+`memchr` + 64 MiB `strlen`+`strchr`+`strcmp`，校验和 `sink=67109896`）。
  - **B3（压缩/哈希）**：对 5,293,056 字节确定性测试文件 `/tmp/bench16m.bin`（`sha256: 94ec4d6ca6bbcaafab618121cf72d803cb969b003cd6bfe1bd8a87458f4e976b`）执行 `gzip -c | gzip -d > /dev/null` 与 `sha256sum`。
  - **B4（真实包管理）**：`apt-get update`（解析 158 MiB apt 索引缓存并尝试网络更新）。
  - **B5（交互启动与兼容性）**：`/bin/echo ok >/dev/null` × 20 耗时、`dpkg --version` 回归（基础 rootfs 未预装 `python3`/`node`，`B5_py` 跳过）。

---

## 2. Phase 0 → Phase 1 → Phase 2 真机量化对比（3 次中位数）

| 基准项 | Phase 0（原版 TCI） | Phase 1（优化 TCI） | Phase 1 加速比 | Phase 2（TCI + 同架构 Thunking） | Phase 2 相对 Phase 0 加速比 |
| --- | ---: | ---: | ---: | ---: | ---: |
| **B1 CPU（300k primes）** | 5,452.56 ms<br>(`55,020.06 events/s`) | 5,016.70 ms<br>(`59,800.30 events/s`) | **1.09×** | 4,921.05 ms<br>(`60,962.64 events/s`) | **1.11×** |
| **B2 内存/字符串（64 MiB）** | 6,195.60 ms | 4,829.07 ms | **1.28×** | **16.37 ms** | **378.47×** |
| **B3 `gzip -c \| gzip -d`** | 66,974 ms | 63,657 ms | **1.05×** | 63,502 ms | **1.05×** |
| **B3 `sha256sum`** | 2,272 ms | 1,533 ms | **1.48×** | 1,570 ms | **1.45×** |
| **B4 `apt-get update`** | 370,928 ms (`rc=100`) | 298,747 ms (`rc=100`) | **1.24×** | **270,381 ms** (`rc=100`) | **1.37×** |
| **B5 `/bin/echo` × 20** | 4,068 ms | 4,014 ms | **1.01×** | 3,876 ms | **1.05×** |

### 原始 3 次实测数据明细
- **Phase 0**：B1 `4778.91 / 5452.56 / 5756.83` ms；B2 `6195.60 / 6137.63 / 6839.32` ms；B3_gzip `66974 / 67255 / 66862` ms；B3_sha256 `2291 / 2250 / 2272` ms；B4_apt `371118 / 370928 / 370477` ms；B5_echo20 `3833 / 4068 / 4171` ms。
- **Phase 1**：B1 `4370.12 / 5016.70 / 5395.59` ms；B2 `4829.07 / 4804.01 / 4830.47` ms；B3_gzip `63657 / 63511 / 64001` ms；B3_sha256 `1583 / 1533 / 1491` ms；B4_apt `298747 / 299760 / 296345` ms；B5_echo20 `4014 / 4075 / 3554` ms。
- **Phase 2**：B1 `4304.59 / 4921.05 / 5331.51` ms；B2 `17.10 / 16.37 / 15.74` ms；B3_gzip `63502 / 63305 / 63900` ms；B3_sha256 `1570 / 1594 / 1503` ms；B4_apt `270381 / 270222 / 270576` ms；B5_echo20 `3876 / 4019 / 3776` ms。

---

## 3. 各阶段优化落点与原因分析

1. **Phase 0 阻塞项根因与修复（已合入 `0001-starshell-sysroot-emulator.patch`）**：
   - 修复了全局无 JIT 模式下 `bash` 子进程 `execve` 报 `Unable to read random bytes: Bad file descriptor` 的缺陷：`crypto/random-platform.c` 在 `qcrypto_random_init()` 中 `getrandom(NULL, 0, 0)` 探测失败后回落到 `open("/dev/urandom", O_CLOEXEC)`，被 `starshell_close_cloexec_fds()` 关闭导致 `loader_exec()` 失败。改为 `getrandom(&probe, 1, 0)` 探测并在 `EBADF` 时重开 `/dev/urandom`。
   - 在 `starshell_exec_static_image()` 的 `siglongjmp()` 前补充 `tb_flush(thread_cpu)`，避免进程内 `execve` 复用旧进程 TB 缓存。
2. **Phase 1（TCI 编译与热循环榨干 + 语义对齐）**：
   - `scripts/qemu-ohos/build.sh`：启用 `-O3 -flto=thin -fomit-frame-pointer -fzero-call-used-regs=skip -march=armv8.2-a`（`ld.lld 15.0.4` 顺利通过 `thin` LTO 链接），并为静态依赖 `zlib`/`pcre2`/`libffi` 开启 `-O3 -fPIC`；修复 `ZLIB_URL` 为 GitHub 官方源（保持原 SHA-256）。
   - `scripts/qemu-ohos/patches/0002-starshell-tci-fast-helper.patch`：在 `tcg/tci.c` 中为 0–6 个整型/指针参数的 helper 增加 AArch64 AAPCS64 直调路径，跳过 `libffi` `ffi_call()`；并将 `tcg_qemu_tb_exec` 的 `switch (opc)` 改造为 computed goto（`tci_dispatch[256]` + `TCI_NEXT()`）。
   - `native/c-runtime/elfloader/qemu_dispatch.c`：在 `starshell_tty_is_vpty()` 缓存 `STARSHELL_TTY_INODE` 解析结果，消除每次 `ioctl` 的 `getenv + sscanf`。
   - `0001-starshell-sysroot-emulator.patch`：同步 `main` (`ab868b3`) 的 16 槽进程内模拟硬链 `st_nlink=2`（`linkat` 拷贝回退 + `host_to_target_stat64`/`statx` 折叠 + `unlinkat` 清理）与 `NETLINK_AUDIT` socket 虚拟化。
   - **现象解读**：`B3_sha256`（含大量 helper 调用）提速 **1.48×**、`B2` 提速 **1.28×**、`B4_apt` 提速 **1.24×**；纯整型 ALU+分支循环（`B1`、`B3_gzip`）受限于 TCI 字节码每条指令的 `regs[]` 访存与 TCG 翻译开销，纯解释提速上限约 **1.05×–1.11×**。
3. **Phase 2（同架构 AArch64 原生库 Thunking）**：
   - 新增 `scripts/qemu-ohos/patches/0003-starshell-aarch64-thunking.patch`（`linux-user/starshell_thunk.c/h`、`mmap.c`、`syscall.c`、`helper-a64.h`、`translate-a64.c`）。
   - 在 `target_mmap` 映射 `PROT_EXEC` 段时解析 `libc.so.6` 与 `libz.so.1` 的 `.dynsym`：对普通 `STT_FUNC` 在函数入口写入 `HLT #0x53xx; RET`；对 `libc.so.6` 的 `STT_GNU_IFUNC` 在解析器入口写入 `HLT #0x54xx; RET`，在 `ld.so` 重定位时直接返回 guest stub 页地址（`HLT` 天然通过 `btype_destination_ok` 的 BTI 检查）。
   - **第 1 批（`libc.so.6`）**：`memcpy`/`memmove`/`memset`/`memcmp`/`memchr`/`strlen`/`strnlen`/`strcmp`/`strncmp`/`strchr` 经 `g2h()` 直调宿主原生 ARM64 实现，**B2 从 6,195.60 ms 降至 16.37 ms（378.47×）**，且校验和 `sink=67109896` 完全一致。
   - **第 2 批（`libz.so.1`）**：`crc32*`/`adler32*`/`uncompress`/`compress*`/`inflate*`/`deflate*` 复用静态链入的原生 `zlib 1.3.1`，推动 `B4_apt` 进一步降至 **270,381 ms（1.37×）**。`B3` 的 GNU `gzip` 与 Rust `sha256sum` 内置静态实现未经过 `libz.so.1`，因此耗时与 Phase 1 持平。
   - **T1 扩展（`libc.so.6` 扩展族 + `libm.so.6` + `liblzma.so.5` + `libzstd.so.1`）**：
     - `libc.so.6` 补充 `strstr`/`memmem`/`strrchr`/`memrchr`/`rawmemchr`/`strspn`/`strcspn`/`strcpy`/`strncpy`/`stpcpy`/`bcmp`；`B2` 进一步降至 **10.95 ms**（相对 Phase 0 **565.81×**），扩展字符串/内存断言全部通过（`bench_t1_rc=0`）。
     - `libm.so.6` 拦截 `sin`/`cos`/`tan`/`asin`/`acos`/`atan`/`atan2`/`exp`/`exp2`/`log`/`log2`/`log10`/`pow`/`hypot`/`fmod`/`floor`/`ceil`/`trunc`/`round`（直接读写 `CPUARMState.vfp.zregs[0..1].d[0]`）：20 万次标量浮点组合（100 万次 `libm` 调用）仅耗时 **621.68 ms**（`acc=1338706.4545`）。
     - `scripts/qemu-ohos/build.sh` 静态引入 `xz 5.6.3`（`liblzma.a`）与 `zstd 1.5.6`（`libzstd.a`），在 `0003` 中对 `liblzma.so.5` 严格校验 `allocator == NULL`、对 `libzstd.so.1` 使用不透明句柄表隔离宿主机指针：实测 `ZSTD` 4 MiB 压缩+解压 **4.36 ms**（`ok=1`），`LZMA` 1 MiB 压缩+解压 **14.64 ms**（`ok=1`；修复了 `lzma_stream_buffer_decode` 第 9 参数按 AAPCS64 从栈指针 `x[31]` 读取），`apt-get update` 单轮进一步降至 **267,871 ms**（**1.38×**）。

---

## 4. 产物与补丁规模

| 阶段 | `libqemu_aarch64.so` 体积 | 相对 Phase 0 变化 |
| --- | ---: | ---: |
| Phase 0（原版 TCI） | 6,635,344 B（6.33 MiB） | — |
| Phase 1（`-O3 -flto=thin` + computed goto + fast-helper） | 6,987,104 B（6.66 MiB） | +351,760 B（+5.30%） |
| Phase 2（+ AArch64 Thunking：libc/libz） | 7,059,992 B（6.73 MiB） | +424,648 B（+6.40%） |
| Phase 2 T1（+ libc 扩展/libm/liblzma/libzstd） | 7,757,400 B（7.40 MiB） | +1,122,056 B（+16.91%） |

- `scripts/qemu-ohos/patches/0001-starshell-sysroot-emulator.patch`：3,316 行
- `scripts/qemu-ohos/patches/0002-starshell-tci-fast-helper.patch`：816 行
- `scripts/qemu-ohos/patches/0003-starshell-aarch64-thunking.patch`：985 行

---

## 5. Phase 3 评估结论（高频 CLI 预签名 `.so` 试点）

- **可行性**：`dash` 在 sysroot 中仅 **133,864 B**（~131 KiB），`busybox` 典型体积 ~600–900 KiB。在无 JIT 模式下，将其编译为导出 `main` 符号的 HAP 预签名 `.so`（`entry/libs/arm64-v8a/libdash.so` 等），由 `procmgr` 在 `fork()` 后的子进程通过 `dlopen` + 1.0× 原生直跑，可消除 shell 脚本自身解释器启动的 ~190–200 ms/次（B5 `/bin/echo` × 20 实测约 3.88 s，主要耗时在 `execve` + `ld.so` + `libc` 初始化）与循环控制流开销。
- **包体与维护权衡**：单个 `libdash.so` 仅增包 ~0.13 MiB，但需要为每个纳入的 CLI 单独维护 OHOS musl 构建脚本、系统调用/路径虚拟化垫片（`fs_shim`）及 `execve` 分派表；建议仅针对最高频的 `/bin/sh`（`dash`）做按需试点，其余动态工具继续由 Phase 2 的 `TCI + 同架构 Thunking` 覆盖即可。

---

## 6. 兼容性边界与剩余风险

1. **`B4_apt` 返回 `rc=100`**：测试机网络环境下 `archive.ubuntu.com/ubuntu/dists/resolute-backports/InRelease` 与 `security.ubuntu.com/.../InRelease` 拉取失败（`Failed to fetch`），`apt-get update` 耗时包含网络超时重试，因此真实 CPU 解析加速比被网络等待部分掩盖。
2. **`B5_py` 与 `node --jitless`**：当前基础 rootfs 未预装 `python3` 与 `node`，本次仅完成 `dpkg --version`（`1.23.7 arm64`）与 `B2`/`B3` 校验和回归；若后续在 rootfs 中安装 `python3`，`libz.so.1` 与 `libc.so.6` Thunking 将直接生效。
3. **`libz.so.1` `z_stream` 假设**：`inflateInit*` / `deflateInit*` Thunk 强制将 `zalloc`/`zfree`/`opaque` 置为 `NULL` 以使用宿主 `malloc`/`free`；若遇到自带 guest 自定义内存分配器回调的罕见 `zlib` 调用方，需回退或跳过该流。
4. **实验脚手架**：`exp/nojit-fast-path` 分支中 `selftest.c` 与 `RootfsManager.ets` 临时挂载了 `nojit_bench.sh` / `bench_cpu` / `bench_mem` 基准资产，合入生产前需剥离测试脚手架。
