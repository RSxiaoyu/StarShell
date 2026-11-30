# Builds the pure-static ARM64 Go probe used by the static-ELF acceptance run.
# The binary is intentionally NOT committed: build it on demand and push it
# into the device sysroot / staging hook only for acceptance builds.
param(
    [string]$Go = 'go',
    [string]$OutDir = "$PSScriptRoot/out"
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $OutDir | Out-Null
$env:GOOS = 'linux'
$env:GOARCH = 'arm64'
$env:CGO_ENABLED = '0'
Push-Location $PSScriptRoot
try {
    & $Go build -trimpath -buildmode=exe -ldflags '-s -w' -o (Join-Path $OutDir 'staticgate-go') .
    if ($LASTEXITCODE -ne 0) { throw 'go build failed' }
} finally { Pop-Location }
& $Go version | Out-Null
$out = Join-Path $OutDir 'staticgate-go'
$hash = (Get-FileHash -Algorithm SHA256 $out).Hash.ToLower()
Write-Host ("built {0} bytes sha256={1}" -f (Get-Item $out).Length, $hash)
