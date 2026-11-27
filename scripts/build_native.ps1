# StarShell native build driver (Windows / DevEco SDK + Zig + Rust).
# Rebuilds: glibc guest shim, OHOS shim, procmgr/elfloader static lib, term-bridge cdylib.
# Usage: pwsh -NoProfile -File scripts/build_native.ps1
$ErrorActionPreference = 'Stop'

$root = Split-Path $PSScriptRoot -Parent
$ndk = $env:OHOS_NDK_HOME
if (-not $ndk) { throw 'OHOS_NDK_HOME is not set (DevEco Studio SDK native dir).' }
$zig = (Get-Command zig -ErrorAction SilentlyContinue).Source
if (-not $zig) { throw 'zig is required (cross-compiles the glibc guest shim).' }

$nativeRoot = Join-Path $ndk 'native'
$clang = Join-Path $nativeRoot 'llvm\bin\clang.exe'
$clangBase = @('--target=aarch64-linux-ohos', '-fPIC', '-O2', '-std=gnu11')

function Write-Step([string]$message) { Write-Host "==> $message" -ForegroundColor Cyan }
function Show-Hash([string]$file) {
    $hash = (Get-FileHash -Algorithm SHA256 $file).Hash.Substring(0, 16).ToLower()
    $size = (Get-Item $file).Length
    Write-Host ("    {0}  {1}  {2} bytes" -f $hash, $file.Replace($root + "\", ""), $size)
}

$shimDir = Join-Path $root 'native\c-runtime\shim'

Write-Step 'glibc guest shim (zig cc, glibc 2.39 target)'
$glibcShim = Join-Path $root 'entry\src\main\resources\rawfile\glibc\libfs_shim_glibc.so'
$zigArgs = @('cc', '-target', 'aarch64-linux-gnu.2.39', '-shared', '-fPIC', '-O2', '-std=gnu11',
    '-DSTARSHELL_GLIBC_EXEC', '-Wno-pointer-bool-conversion',
    '-I', '../elfloader', '-I', '../procmgr',
    'fs_shim.c', '../elfloader/elfloader.c', '../elfloader/guest_switch.S',
    '-o', $glibcShim)
Push-Location $shimDir
try {
    & $zig @zigArgs
    if ($LASTEXITCODE -ne 0) { throw 'glibc shim build failed' }
} finally { Pop-Location }
Show-Hash $glibcShim

Write-Step 'OHOS guest shim (NDK clang, symlink only)'
$ohosShim = Join-Path $root 'entry\libs\arm64-v8a\libfs_shim.so'
$ohosArgs = $clangBase + @('-shared', '-I', '../elfloader', '-I', '../procmgr', 'fs_shim.c', '-o', $ohosShim)
Push-Location $shimDir
try {
    & $clang @ohosArgs
    if ($LASTEXITCODE -ne 0) { throw 'OHOS shim build failed' }
} finally { Pop-Location }
Show-Hash $ohosShim

Write-Step 'procmgr + elfloader static library (NDK clang)'
$procDir = Join-Path $root 'native\c-runtime\procmgr'
$procBuild = Join-Path $procDir 'build'
New-Item -ItemType Directory -Force $procBuild | Out-Null
Push-Location $procDir
try {
    foreach ($unit in @(@('procmgr.c', 'procmgr.o'), @('caps.c', 'caps.o'))) {
        & $clang @clangBase ('-I', '.', '-c', $unit[0], '-o', (Join-Path $procBuild $unit[1]))
        if ($LASTEXITCODE -ne 0) { throw "compile failed: $($unit[0])" }
    }
    & $clang @clangBase ('-I', '.', '-c', '../elfloader/elfloader.c', '-o', (Join-Path $procBuild 'elfloader.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: elfloader.c' }
    & $clang @clangBase ('-c', '../elfloader/guest_switch.S', '-o', (Join-Path $procBuild 'guest_switch.o'))
    if ($LASTEXITCODE -ne 0) { throw 'compile failed: guest_switch.S' }
} finally { Pop-Location }
$archive = Join-Path $procBuild 'libprocmgr.a'
Remove-Item -Force $archive -ErrorAction SilentlyContinue
& (Join-Path $nativeRoot 'llvm\bin\llvm-ar.exe') rcs $archive (Join-Path $procBuild 'procmgr.o') (Join-Path $procBuild 'caps.o') (Join-Path $procBuild 'elfloader.o') (Join-Path $procBuild 'guest_switch.o')
if ($LASTEXITCODE -ne 0) { throw 'archive failed' }
Show-Hash $archive

Write-Step 'term-bridge cdylib (cargo, aarch64-unknown-linux-ohos)'
$env:CC_aarch64_unknown_linux_ohos = $clang
$env:AR_aarch64_unknown_linux_ohos = Join-Path $nativeRoot 'llvm\bin\llvm-ar.exe'
$env:CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_LINKER = $clang
$env:CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_RUSTFLAGS = '-C link-arg=--target=aarch64-linux-ohos'
Push-Location (Join-Path $root 'native')
try {
    cargo build --release --locked --target aarch64-unknown-linux-ohos -p term-bridge
    if ($LASTEXITCODE -ne 0) { throw 'cargo build failed' }
} finally { Pop-Location }
$builtSo = Join-Path $root 'native\target\aarch64-unknown-linux-ohos\release\libterm_bridge.so'
Copy-Item $builtSo (Join-Path $root 'entry\libs\arm64-v8a\libterm_bridge.so') -Force
Copy-Item $builtSo (Join-Path $root 'native\crates\term-bridge\dist\arm64-v8a\libterm_bridge.so') -Force
Show-Hash $builtSo
Write-Host 'Native build completed.' -ForegroundColor Green
