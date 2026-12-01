# StarShell 构建手册

## 1. 环境前置

- **Windows 主机**：DevEco Studio（HarmonyOS API 26，`OHOS_NDK_HOME` 指向 SDK 根目录）、`devecocli`、Rust `stable`（含 `aarch64-unknown-linux-ohos` / `x86_64-unknown-linux-ohos` target）、`zig`（0.17+）、PowerShell 7、`hdc`。
- **WSL2（Linux x86_64 构建机）**：`meson`、`ninja`、`pkg-config`、`python3`、`curl`、`tar`、`gcc`、`gawk`、`bison`、`make`，以及 **Linux 版 OHOS SDK Native NDK**（`OHOS_LINUX_NDK=/path/to/ohos-sdk/linux/native`）。

## 2. 一次性资产准备

```pwsh
# 1) 初始化 ghostty 子模块
git submodule update --init --recursive

# 2) 拉取 Ubuntu 26.04.1 LTS rootfs 归档（SHA-256 严格校验）
pwsh -NoProfile -File scripts/fetch_rootfs.ps1
```

## 3. 构建预编译运行底座（WSL2）

### 3.1 QEMU TCI + 同架构 Thunking 运行时（`libqemu_aarch64.so`）

```bash
export OHOS_LINUX_NDK=/home/xiaoyu/ohos-sdk/linux/native
cd /mnt/d/Code/StarShell
bash scripts/qemu-ohos/build.sh
# 产物：scripts/qemu-ohos/build/libqemu_aarch64.so（约 7.40 MiB，仅依赖 libc.so）
```

- 如需清理缓存全量重编：`bash scripts/qemu-ohos/build.sh --clean`。
- 所有第三方源码（`qemu`、`glib`、`libffi`、`pcre2`、`zlib`、`xz`、`zstd`）均按脚本固定 SHA-256 校验。

### 3.2 补丁版 `glibc 2.43`（仅在修改 `scripts/glibc-ohos/` 时需要）

仓库已在 `entry/src/main/resources/rawfile/glibc/` 预置 `ohos-2.43-r9` 产物。如需在 WSL 重建并回填：

```bash
cd /mnt/d/Code/StarShell
STARSHELL_GLIBC_HOME=/home/xiaoyu/ohos-glibc bash scripts/glibc-ohos/build.sh
STARSHELL_GLIBC_HOME=/home/xiaoyu/ohos-glibc bash scripts/glibc-ohos/install.sh
```

> 若修改了 `starshell_gate_hooks` ABI，需同步重建 `libfs_shim_glibc.so` 并递增 `RootfsManager.ets` 中的 `GLIBC_BUILD_TAG`。

## 4. 构建原生库与 HAP（Windows）

```pwsh
# 构建 arm64-v8a 原生库（打包 libqemu_aarch64.so、libfs_shim_glibc.so、libprocmgr.a、libterm_bridge.so）
pwsh -NoProfile -File scripts/build_native.ps1 -Arch arm64-v8a

# 可选：x86_64 模拟器原生库
pwsh -NoProfile -File scripts/build_native.ps1 -Arch x86_64

# 调试 HAP（双 ABI）
devecocli build

# 发布 HAP（仅 arm64-v8a，自动临时移出 x86_64 资产以瘦身）
pwsh -NoProfile -File scripts/build_hap_release.ps1
```

## 5. 部署与真机回归

```pwsh
hdc install -r entry/build/default/outputs/default/entry-default-signed.hap
hdc shell "aa force-stop com.starshell.app; aa start -a EntryAbility -b com.starshell.app"

# 读取启动自检日志（starcheck.sh）
hdc file recv /data/app/el2/100/base/com.starshell.app/haps/entry/files/static-selftest.log .
```

## 6. 常见排障

- **`.sh` 脚本在 WSL 报 `set: pipefail\r`**：Windows Git `core.autocrlf` 导致换行变为 CRLF；仓库已配置 `.gitattributes` 锁定 LF，本地可执行 `sed -i 's/\r$//' <file.sh>` 修正。
- **`build_native.ps1` 找不到 `libqemu_aarch64.so`**：先在 WSL 执行 `scripts/qemu-ohos/build.sh`，或传入 `-QemuStaticLib <path>` / `-SkipQemuStatic`。
