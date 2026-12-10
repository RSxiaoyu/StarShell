# StarShell native build driver (Windows / DevEco SDK + Zig + Rust).
# Rebuilds: OHOS shim, procmgr/elfloader static lib, term-bridge cdylib.
# On arm64-v8a it also rebuilds the glibc guest shim used by the staged rootfs,
# and packs the pure-static-ELF fallback libqemu_aarch64.so into entry/libs.
# Usage: pwsh -NoProfile -File scripts/build_native.ps1 [-Arch arm64-v8a|x86_64]
#          [-QemuStaticLib <path>] [-SkipQemuStatic] [-IncludeProbes[:$false]]
param(
    [ValidateSet('arm64-v8a', 'x86_64')][string]$Arch = 'arm64-v8a',
    # QEMU linux-user fallback; defaults to the WSL build output location.
    [string]$QemuStaticLib = '',
    [switch]$SkipQemuStatic,
    [switch]$IncludeProbes = $true
)
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot -Parent
$ndk = $env:OHOS_NDK_HOME
if (-not $ndk) { throw 'OHOS_NDK_HOME is not set (DevEco Studio SDK native dir).' }
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) { throw 'zig is required (cross-compiles the glibc guest shim and ghostty).' }

$archMap = @{
    'arm64-v8a' = @{ Rust = 'aarch64-unknown-linux-ohos'; ClangTarget = 'aarch64-linux-ohos'; ZigGlibc = 'aarch64-linux-gnu.2.39' }
    'x86_64'    = @{ Rust = 'x86_64-unknown-linux-ohos';    ClangTarget = 'x86_64-linux-ohos';    ZigGlibc = 'x86_64-linux-gnu.2.39' }
}
$cfg = $archMap[$Arch]
$nativeRoot = Join-Path $ndk 'native'
$clang = Join-Path $nativeRoot 'llvm\bin\clang.exe'
$llvmAr = Join-Path $nativeRoot 'llvm\bin\llvm-ar.exe'
$clangBase = @("--target=$($cfg.ClangTarget)", '-fPIC', '-O2', '-std=gnu11')

function Write-Step([string]$message) { Write-Host "==> $message" -ForegroundColor Cyan }
function Show-Hash([string]$file) {
    $hash = (Get-FileHash -Algorithm SHA256 $file).Hash.Substring(0, 16).ToLower()
    $size = (Get-Item $file).Length
    Write-Host ("    {0}  {1}  {2} bytes" -f $hash, $file.Replace($root + '\', ''), $size)
}

$shimDir = Join-Path $root 'native\c-runtime\shim'
$libsDir = Join-Path $root "entry\libs\$Arch"
New-Item -ItemType Directory -Force $libsDir | Out-Null

Write-Step 'qemu static ELF fallback (libqemu_aarch64.so)'
if ($SkipQemuStatic) {
    Write-Host '    -SkipQemuStatic: pure static ELFs will fail with -ENOENT (no fallback packed)' -ForegroundColor Yellow
} elseif ($Arch -ne 'arm64-v8a') {
    Write-Host "    arm64-v8a only; nothing to pack for $Arch" -ForegroundColor Yellow
} else {
    $qemuSrc = if ($QemuStaticLib) {
        if ([IO.Path]::IsPathRooted($QemuStaticLib)) { $QemuStaticLib } else { Join-Path $root $QemuStaticLib }
    } else {
        Join-Path $root 'scripts\qemu-ohos\build\libqemu_aarch64.so'
    }
    if (Test-Path -LiteralPath $qemuSrc -PathType Leaf) {
        $qemuHapSo = Join-Path $libsDir 'libqemu_aarch64.so'
        Copy-Item -LiteralPath $qemuSrc -Destination $qemuHapSo -Force
        Show-Hash $qemuHapSo
    } else {
        throw ("libqemu_aarch64.so not found at `"$qemuSrc`". Build the OHOS qemu linux-user" +
            " shared library into scripts/qemu-ohos/build/, pass -QemuStaticLib <path>, or" +
            " build with -SkipQemuStatic to omit the pure-static-ELF fallback.")
    }
}

Write-Step 'glibc guest shim (zig cc, glibc 2.39 target)'
if ($Arch -eq 'arm64-v8a') {
    Write-Host '    arm64-v8a uses full-svc-rewrite with native rootfs glibc (no guest shim packed)' -ForegroundColor Yellow
} else {
    $glibcRawDir = Join-Path $root 'entry\src\main\resources\rawfile\glibc-x86_64'
    New-Item -ItemType Directory -Force $glibcRawDir | Out-Null
    $glibcShim = Join-Path $glibcRawDir 'libfs_shim_glibc.so'
    $zigArgs = @('cc', '-target', $cfg.ZigGlibc, '-shared', '-fPIC', '-O2', '-std=gnu11',
        '-DSTARSHELL_GLIBC_EXEC', '-Wno-pointer-bool-conversion',
        '-fno-vectorize', '-fno-slp-vectorize', '-fno-builtin',
        '-I', '../elfloader', '-I', '../procmgr',
        'fs_shim.c', 'fs_shim_path.c', 'fs_shim_exec.c', 'fs_shim_tty.c',
        '../elfloader/elfloader.c', '../elfloader/qemu_dispatch.c',
        '../elfloader/guest_switch.S',
        '../elfloader/static_gate.c', '../elfloader/static_gate_entry.S',
        '../elfloader/static_rewrite.c',
        '-o', $glibcShim)
    Push-Location $shimDir
    try {
        & $zig @zigArgs
        if ($LASTEXITCODE -ne 0) { throw 'glibc shim build failed' }
    } finally { Pop-Location }
    Show-Hash $glibcShim
}

Write-Step 'rawfile runtime manifest hash'
$rawRoot = Join-Path $root 'entry\src\main\resources\rawfile'
$manifestTargets = @(
    (Join-Path $rawRoot 'glibc'),
    (Join-Path $rawRoot 'glibc-x86_64'),
    (Join-Path $rawRoot 'svc')
)
$manifestFiles = foreach ($dir in $manifestTargets) {
    if (Test-Path -LiteralPath $dir -PathType Container) {
        Get-ChildItem -LiteralPath $dir -File -Recurse | Where-Object { $_.Name -ne '.manifest-hash' }
    }
}
$manifestLines = $manifestFiles | Sort-Object FullName | ForEach-Object {
    $rel = $_.FullName.Substring($rawRoot.Length + 1).Replace('\', '/')
    $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $_.FullName).Hash.ToLower()
    "$rel`:$sha"
}
$sha256 = [System.Security.Cryptography.SHA256]::Create()
try {
    $bytes = [System.Text.Encoding]::UTF8.GetBytes(($manifestLines -join "`n"))
    $manifestHash = -join ($sha256.ComputeHash($bytes) | ForEach-Object { $_.ToString('x2') })
} finally {
    $sha256.Dispose()
}
$manifestPath = Join-Path $rawRoot 'svc\.manifest-hash'
[System.IO.File]::WriteAllText($manifestPath, "$manifestHash`n", [System.Text.UTF8Encoding]::new($false))
Show-Hash $manifestPath

Write-Step "procmgr + elfloader static library (NDK clang, $Arch)"
$procDir = Join-Path $root 'native\c-runtime\procmgr'
$procBuild = Join-Path $procDir "build\$Arch"
New-Item -ItemType Directory -Force $procBuild | Out-Null
Push-Location $procDir
try {
    foreach ($unit in @(@('procmgr.c', 'procmgr.o'), @('caps.c', 'caps.o'), @('selftest.c', 'selftest.o'))) {
        & $clang @clangBase ('-I', '.', '-c', $unit[0], '-o', (Join-Path $procBuild $unit[1]))
        if ($LASTEXITCODE -ne 0) { throw "compile failed: $($unit[0])" }
    }
    $freestandingFlags = if ($Arch -eq 'arm64-v8a') { @('-mgeneral-regs-only', '-fno-builtin') } else { @('-fno-builtin') }
    & $clang @clangBase @freestandingFlags ('-I', '.', '-c', '../elfloader/elfloader.c', '-o', (Join-Path $procBuild 'elfloader.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: elfloader.c' }
    & $clang @clangBase ('-I', '.', '-c', '../elfloader/qemu_dispatch.c', '-o', (Join-Path $procBuild 'qemu_dispatch.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: qemu_dispatch.c' }
    & $clang @clangBase ('-c', '../elfloader/guest_switch.S', '-o', (Join-Path $procBuild 'guest_switch.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: guest_switch.S' }
    & $clang @clangBase @freestandingFlags ('-c', '../elfloader/static_gate.c', '-o', (Join-Path $procBuild 'static_gate.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: static_gate.c' }
    & $clang @clangBase ('-c', '../elfloader/static_gate_entry.S', '-o', (Join-Path $procBuild 'static_gate_entry.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: static_gate_entry.S' }
    & $clang @clangBase @freestandingFlags ('-c', '../elfloader/static_rewrite.c', '-o', (Join-Path $procBuild 'static_rewrite.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: static_rewrite.c' }
    if ($IncludeProbes) {
        & $clang @clangBase ('-I', '../probes', '-c', '../probes/arch_probe.c', '-o', (Join-Path $procBuild 'arch_probe.o'))
        if ($LASTEXITCODE -ne 0) { throw 'compile failed: arch_probe.c' }
        & $clang @clangBase ('-I', '../probes', '-c', '../probes/seccomp_scan.c', '-o', (Join-Path $procBuild 'seccomp_scan.o'))
        if ($LASTEXITCODE -ne 0) { throw 'compile failed: seccomp_scan.c' }
    }
} finally { Pop-Location }
$archive = Join-Path $procBuild 'libprocmgr.a'
Remove-Item -Force $archive -ErrorAction SilentlyContinue
$archiveObjs = @(
    (Join-Path $procBuild 'procmgr.o'),
    (Join-Path $procBuild 'caps.o'),
    (Join-Path $procBuild 'selftest.o'),
    (Join-Path $procBuild 'elfloader.o'),
    (Join-Path $procBuild 'qemu_dispatch.o'),
    (Join-Path $procBuild 'guest_switch.o'),
    (Join-Path $procBuild 'static_gate.o'),
    (Join-Path $procBuild 'static_gate_entry.o'),
    (Join-Path $procBuild 'static_rewrite.o')
)
if ($IncludeProbes) {
    $archiveObjs += @(
        (Join-Path $procBuild 'arch_probe.o'),
        (Join-Path $procBuild 'seccomp_scan.o')
    )
}
& $llvmAr rcs $archive @archiveObjs
if ($LASTEXITCODE -ne 0) { throw 'archive failed' }
Show-Hash $archive

$probeSo = Join-Path $libsDir 'libss_probe.so'
if ($IncludeProbes) {
    & $clang @clangBase '-shared' '-Wl,-soname,libss_probe.so' (Join-Path $root 'native\c-runtime\probes\ss_probe_lib.c') '-o' $probeSo
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: libss_probe.so' }
    $llvmObjdump = Join-Path $nativeRoot 'llvm\bin\llvm-objdump.exe'
    $svcCount = (& $llvmObjdump -d $probeSo | Select-String -Pattern '\bsvc\s+#0\b').Count
    if ($svcCount -gt 0) { throw "libss_probe.so contains $svcCount unrewritten svc #0" }
    Write-Host "    offline svc #0 audit: libss_probe.so svc_count=$svcCount" -ForegroundColor Green
    Show-Hash $probeSo
} else {
    Remove-Item -Force $probeSo -ErrorAction SilentlyContinue
    Write-Host '    -IncludeProbes:$false: skipped libss_probe.so and probe objects' -ForegroundColor Yellow
}

Write-Step "term-bridge cdylib (cargo, $($cfg.Rust))"
$envUpper = ($cfg.Rust -replace '-', '_')
$env:STARSHELL_PROCMGR_LIB_DIR = $procBuild
$env:STARSHELL_ENABLE_PROBES = if ($IncludeProbes) { '1' } else { '0' }
Set-Item -Path "env:CC_$envUpper" -Value $clang
Set-Item -Path "env:AR_$envUpper" -Value $llvmAr
$targetEnv = "CARGO_TARGET_$($envUpper.ToUpper())"
Set-Item -Path "env:${targetEnv}_LINKER" -Value $clang
Set-Item -Path "env:${targetEnv}_RUSTFLAGS" -Value "-C link-arg=--target=$($cfg.ClangTarget)"
Push-Location (Join-Path $root 'native')
try {
    cargo build --release --locked --target $($cfg.Rust) -p term-bridge
    if ($LASTEXITCODE -ne 0) { throw 'cargo build failed' }
} finally { Pop-Location }
$builtSo = Join-Path $root "native\target\$($cfg.Rust)\release\libterm_bridge.so"
$distDir = Join-Path $root "native\crates\term-bridge\dist\$Arch"
New-Item -ItemType Directory -Force $distDir | Out-Null
Copy-Item $builtSo (Join-Path $libsDir 'libterm_bridge.so') -Force
Copy-Item $builtSo (Join-Path $distDir 'libterm_bridge.so') -Force
Show-Hash $builtSo
Write-Host "Native build completed ($Arch)." -ForegroundColor Green
