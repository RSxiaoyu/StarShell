# Packages a release HAP for the phone target (arm64-v8a only).
# Debug builds keep both ABIs for the x86_64 emulator; a release package must not
# carry the ~6 MB x86_64 libs, so the x86_64 staging directory is parked while
# hvigor collects libs and restored afterwards.
param()
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent

Write-Host "==> building arm64-v8a native libraries" -ForegroundColor Cyan
& pwsh -NoProfile -File (Join-Path $PSScriptRoot "build_native.ps1") -Arch arm64-v8a
if ($LASTEXITCODE -ne 0) { throw "native build failed" }

$libs = Join-Path $root "entry\libs"
$x86 = Join-Path $libs "x86_64"
# Park outside entry/libs: hvigor treats every subdirectory of libs as an ABI.
$parked = Join-Path $root "entry\libs-x86_64-parked"
# The arm64 release package must not carry the emulator rootfs (~35 MB).
$x86Rootfs = Join-Path $root "entry\src\main\resources\rawfile\rootfs-x86_64"
# Park outside resources/: hvigor treats every subdirectory there as a qualifier.
$parkedRootfs = Join-Path $root "entry\rawfile-x86_64-parked"
# The x86_64 guest glibc shim (~160 KiB) is dead weight in an arm64-only HAP.
$x86Glibc = Join-Path $root "entry\src\main\resources\rawfile\glibc-x86_64"
$parkedGlibc = Join-Path $root "entry\rawfile-glibc-x86_64-parked"
$restored = $false
$restoredRootfs = $false
$restoredGlibc = $false
try {
    if (Test-Path $x86) {
        if (Test-Path $parked) { Remove-Item -Recurse -Force $parked }
        Move-Item $x86 $parked
        Write-Host "==> parked x86_64 libs for release packaging" -ForegroundColor Yellow
    }
    if (Test-Path $x86Rootfs) {
        if (Test-Path $parkedRootfs) { Remove-Item -Recurse -Force $parkedRootfs }
        Move-Item $x86Rootfs $parkedRootfs
        Write-Host "==> parked x86_64 rootfs for release packaging" -ForegroundColor Yellow
    }
    if (Test-Path $x86Glibc) {
        if (Test-Path $parkedGlibc) { Remove-Item -Recurse -Force $parkedGlibc }
        Move-Item $x86Glibc $parkedGlibc
        Write-Host "==> parked x86_64 guest glibc shim for release packaging" -ForegroundColor Yellow
    }
    Write-Host "==> clean + assemble release HAP" -ForegroundColor Cyan
    & devecocli build clean
    & devecocli build --build-mode release
    if ($LASTEXITCODE -ne 0) { throw "hvigor release build failed" }
}
finally {
    if ((Test-Path $parked) -and -not (Test-Path $x86)) {
        Move-Item $parked $x86
        $restored = $true
    }
    if ((Test-Path $parkedRootfs) -and -not (Test-Path $x86Rootfs)) {
        Move-Item $parkedRootfs $x86Rootfs
        $restoredRootfs = $true
    }
    if ((Test-Path $parkedGlibc) -and -not (Test-Path $x86Glibc)) {
        Move-Item $parkedGlibc $x86Glibc
        $restoredGlibc = $true
    }
}

$hap = Join-Path $root "entry\build\default\outputs\default\entry-default-signed.hap"
if (-not (Test-Path $hap)) { throw "signed HAP not found: $hap" }
$size = [math]::Round((Get-Item $hap).Length / 1MB, 2)
Write-Host ("==> release HAP: {0} ({1} MiB, x86_64 libs {2}, x86_64 rootfs {3}, x86_64 guest glibc {4})" -f $hap, $size, $(if ($restored) { "excluded" } else { "included" }), $(if ($restoredRootfs) { "excluded" } else { "included" }), $(if ($restoredGlibc) { "excluded" } else { "included" })) -ForegroundColor Green