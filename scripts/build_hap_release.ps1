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
$restored = $false
try {
    if (Test-Path $x86) {
        if (Test-Path $parked) { Remove-Item -Recurse -Force $parked }
        Move-Item $x86 $parked
        Write-Host "==> parked x86_64 libs for release packaging" -ForegroundColor Yellow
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
}

$hap = Join-Path $root "entry\build\default\outputs\default\entry-default-signed.hap"
if (-not (Test-Path $hap)) { throw "signed HAP not found: $hap" }
$size = [math]::Round((Get-Item $hap).Length / 1MB, 2)
Write-Host ("==> release HAP: {0} ({1} MiB, x86_64 libs {2})" -f $hap, $size, $(if ($restored) { "excluded" } else { "included" })) -ForegroundColor Green