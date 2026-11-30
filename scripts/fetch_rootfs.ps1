# Fetch the Ubuntu base rootfs used by the Linux runtime (pinned by SHA-256).
# arm64: phone target; x86_64: HarmonyOS emulator target.
# Usage: pwsh -NoProfile -File scripts/fetch_rootfs.ps1 [-Arch arm64|x86_64|all]
param([ValidateSet('arm64', 'x86_64', 'all')][string]$Arch = 'all')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent

$assets = @{
    'arm64' = @{
        Url  = 'https://cdimage.ubuntu.com/ubuntu-base/releases/26.04/release/ubuntu-base-26.04.1-base-arm64.tar.gz'
        Sha  = '7b2dced6dd56ad5e4a813fa25c8de307b655fdabc6ea9213175a92c48dabb048'
        Dest = 'entry\src\main\resources\rawfile\rootfs\ubuntu-base.tar.gz'
    }
    'x86_64' = @{
        Url  = 'https://cdimage.ubuntu.com/ubuntu-base/releases/26.04/release/ubuntu-base-26.04.1-base-amd64.tar.gz'
        # cdimage regenerated the amd64 26.04.1 base image after the original pin;
        # this hash matches the current release (arm64 is unchanged).
        Sha  = 'a496a960472ce474a59590b8987d3a1135d3cbef1991f3b1abe8cacfea8bf85a'
        Dest = 'entry\src\main\resources\rawfile\rootfs-x86_64\ubuntu-base.tar.gz'
    }
}

$targets = if ($Arch -eq 'all') { @('arm64', 'x86_64') } else { @($Arch) }
foreach ($name in $targets) {
    $asset = $assets[$name]
    $dest = Join-Path $root $asset.Dest
    New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
    if (Test-Path $dest) {
        $existing = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLower()
        if ($existing -eq $asset.Sha) {
            Write-Host "rootfs asset already present ($name): $dest"
            continue
        }
    }
    Write-Host "downloading $name rootfs: $($asset.Url)"
    Invoke-WebRequest -Uri $asset.Url -OutFile $dest
    $actual = (Get-FileHash -Algorithm SHA256 $dest).Hash.ToLower()
    if ($actual -ne $asset.Sha) { Remove-Item $dest; throw "sha256 mismatch for $name`: $actual" }
    Write-Host "rootfs asset ready ($name): $dest"
}