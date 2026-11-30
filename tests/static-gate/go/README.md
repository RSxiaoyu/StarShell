# static-gate #2：静态 ARM64 Go 多 goroutine 探针

StarShell「进程内 ELF loader + 静态二进制 svc #0 重写」实验的目标 #2：
一个真实的、纯 Go（CGO_ENABLED=0）、静态链接、非 PIE 的 Linux/arm64 多 goroutine 程序。

## 目录内容

| 文件 | 说明 |
| --- | --- |
| `main.go` | 探针源码：16 goroutine 压力 + procfs + /tmp 文件往返 + SIGTERM/SIGINT 自投递验证 |
| `go.mod` | 模块声明（Go 1.27 模块模式必需，无第三方依赖） |
| `build.ps1` | 一键：按需下载固定版本 Go → 交叉编译 → 静态性校验 → svc 统计 → 发布到 rawfile |
| `scan_svc.py` | 解析 ELF section header，仅在 `SHF_EXECINSTR` 段内统计 `svc #0`（编码 `0xd4000001`，小端字节 `01 00 00 d4`） |

## 探针行为

- `runtime.GOMAXPROCS(8)`，先打印 `GO_STATIC_OK pid=<pid> go=<version>`。
- 16 个 goroutine × 50 轮（共 800 次迭代），每轮：
  - 读 `/etc/os-release`；
  - 在 `/tmp` 用 `os.CreateTemp` 建文件，写入固定 payload、`Sync`、关闭、按路径读回并逐字节校验；
  - 读 `/proc/self/stat` 与 `/proc/self/maps`；
  - `os.Remove` 后 `os.Stat` 确认已不存在；
  - 任何错误经 `chan error` 汇总，`os.Exit(1)`。
- `signal.Notify` 注册 SIGTERM 与 SIGINT。所有 worker 结束后（避免与正常结束竞争），
  goroutine 延迟 300ms 向自身 `syscall.Kill(os.Getpid(), ...)` 投递 SIGTERM，再投递 SIGINT；
  每次用 `select` + `5s` 超时等待，收到即打印 `GO_SIGNAL_OK`。
- 最后打印 `GO_STRESS_DONE ok=<n> errors=<n>`，全部检查通过才 `exit 0`。

## 工具链

- Go **go1.27.4 windows/amd64**，官方 zip：`https://go.dev/dl/go1.27.4.windows-amd64.zip`
  （sha256 `178ab98950ac69ab25069307dc6ade79f3816e414cce95b4da166a115cde1e7e`，与 go.dev/dl API 一致）
- 解压位置：`<repo>/.exp-tmp/go`（构建脚本会在缺失时自动下载、校验 sha256 并解压）。
- 纯 Go 交叉编译，不需要 cgo / WSL / gcc。

## 构建（可复现）

```powershell
pwsh -File tests/static-gate/go/build.ps1
```

脚本内等价的核心命令：

```powershell
$env:GOOS = "linux"; $env:GOARCH = "arm64"; $env:CGO_ENABLED = "0"
go build -trimpath -buildmode=exe -ldflags "-s -w -extldflags=-static" -o entry/src/main/resources/rawfile/tests/staticgate-go .
```

未使用 `-buildmode=pie`。同一源码重复构建得到完全相同 sha256。

## 产物与 ELF 校验

- 路径：`entry/src/main/resources/rawfile/tests/staticgate-go`
- 大小：**1704096** 字节
- sha256：**05c825408ea963815046cd987fa1ebe3c724e8588d3574edc569cd73bd6eb257**

`llvm-readelf`（`D:\Programs\DevEco Studio\sdk\default\openharmony\native\llvm\bin\llvm-readelf.exe`）：

```
Class:   ELF64
Type:    EXEC (Executable file)
Machine: AArch64
Entry point address: 0x8D2E0

Program Headers (6): PHDR, NOTE, LOAD R E, LOAD R, LOAD RW, GNU_STACK
PT_INTERP: 无
.dynamic / DYNAMIC 段: 无
```

即：ET_EXEC、静态、无 PT_INTERP，满足 loader 实验要求。

## svc #0 站点统计

- `.text`（唯一可执行段，file_off 0x1000 / vaddr 0x11000 / size 0xa5544）内字节模式 `01 00 00 d4` 共 **36 处**；
- `llvm-objdump -d` 反汇编交叉核对同样 **36 条 `svc #0`**；`scan_svc.py` 输出的虚拟地址与未剥离符号的同源构建逐一吻合。
- 36 处分布在 31 个函数。地址对本产物有效（剥离只删符号表，不改变代码布局），可直接用于 loader 侧断点/校验：

```
0x1d0dc internal/runtime/syscall/linux.Syscall6.abi0
0x8d368 runtime.exit.abi0
0x8d384 runtime.exitThread.abi0
0x8d3a4 runtime.open.abi0
0x8d3c8 runtime.closefd.abi0
0x8d3f0 runtime.write1.abi0
0x8d410 runtime.read.abi0
0x8d464 runtime.usleep.abi0
0x8d484 runtime.gettid.abi0
0x8d494 runtime.raise.abi0
0x8d4a0 runtime.raise.abi0
0x8d4b4 runtime.raise.abi0
0x8d4c4 runtime.raiseproc.abi0
0x8d4d4 runtime.raiseproc.abi0
0x8d4e4 runtime.getpid.abi0
0x8d500 runtime.tgkill.abi0
0x8d520 runtime.timer_create.abi0
0x8d544 runtime.timer_settime.abi0
0x8d558 runtime.timer_delete.abi0
0x8d580 runtime.mincore.abi0
0x8d630 runtime.walltime.abi0
0x8d710 runtime.nanotime1.abi0
0x8d764 runtime.rtsigprocmask.abi0
0x8d794 runtime.rt_sigaction.abi0
0x8d9ac runtime.sysMmap.abi0
0x8da3c runtime.sysMunmap.abi0
0x8daa0 runtime.madvise.abi0
0x8dacc runtime.futex.abi0
0x8db0c runtime.clone.abi0
0x8db3c runtime.clone.abi0
0x8db78 runtime.clone.abi0
0x8db8c runtime.sigaltstack.abi0
0x8dbb4 runtime.osyield.abi0
0x8dbd0 runtime.sched_getaffinity.abi0
0x9ca8c syscall.rawVforkSyscall.abi0
0x9cadc syscall.rawSyscallNoError.abi0
```

## 逻辑冒烟验证

用同一份源码构建 `linux/amd64` 版本（`CGO_ENABLED=0`），在 WSL `archlinux` (x86_64) 中实际运行：

```
GO_STATIC_OK pid=222 go=go1.27.4
GO_SIGNAL_OK sig=SIGTERM caught=terminated
GO_SIGNAL_OK sig=SIGINT caught=interrupt
GO_STRESS_DONE ok=800 errors=0
WSL_EXIT=0
```

说明探针逻辑（800 轮并发文件/procfs、信号自投递、退出码）正确。arm64 产物本身未在本机执行，
因为本机没有 arm64 运行环境；其静态性与指令编码已由 readelf/objdump 校验。

## 说明与偏差

- `-extldflags=-static` 在 `CGO_ENABLED=0` 时由 Go internal linker 忽略（保留以声明意图）；
  实际静态性来自 `CGO_ENABLED=0` + internal linker，产物无 `.dynamic`、无 `PT_INTERP`。
- Go 1.27 处于模块模式，若无 `go.mod` 会报 `cannot find main module`，故新增 `go.mod`。
- 最终二进制按指定路径放置为无扩展名文件 `rawfile/tests/staticgate-go`；本目录只保留源码与脚本。
- 未修改任何既有仓库源码，未执行任何 git 操作（无 commit/checkout）。
