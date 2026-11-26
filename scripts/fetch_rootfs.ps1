# Fetch the Ubuntu base rootfs used by the M1 Linux runtime spike.
# Asset: ubuntu-base-24.04.3-base-arm64.tar.gz (28.5MB), pinned by SHA-256.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$url = 'https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.3-base-arm64.tar.gz'
$sha = '7b2dced6dd56ad5e4a813fa25c8de307b655fdabc6ea9213175a92c48dabb048'
$dest = Join-Path $root 'entry\src\main\resources\rawfile\rootfs\ubuntu-base.tar.gz'
New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
if (Test-Path $dest) {
    $existing = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLower()
    if ($existing -eq $sha) { Write-Host "rootfs asset already present: $dest"; exit 0 }
}
Write-Host "downloading $url"
Invoke-WebRequest -Uri $url -OutFile $dest
$actual = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLower()
if ($actual -ne $sha) { Remove-Item $dest; throw "sha256 mismatch: $actual" }
Write-Host "rootfs asset ready: $dest"
