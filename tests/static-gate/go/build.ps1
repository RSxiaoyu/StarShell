#Requires -Version 7.0
<#
.SYNOPSIS
  Build the StarShell static-gate probe: linux/arm64, CGO-disabled, static,
  non-PIE (ET_EXEC, no PT_INTERP), then publish it as a rawfile test resource.

.DESCRIPTION
  The Go toolchain is bootstrapped on demand into <repo>/.exp-tmp/go from the
  official go.dev windows-amd64 zip (pinned version + sha256), because cgo is
  not needed: pure-Go cross-compilation from Windows produces a genuine static
  Linux/arm64 executable with the Go internal linker.

  The probe is the #2 target of the StarShell experiment that rewrites
  "svc #0" sites in static ELF binaries loaded by the in-process ELF loader.

.EXAMPLE
  pwsh -File tests/static-gate/go/build.ps1
  pwsh -File tests/static-gate/go/build.ps1 -GoExe C:\Go\bin\go.exe
#>
[CmdletBinding()]
param(
    [string]$GoExe = "",
    [string]$ReadElf = "D:\Programs\DevEco Studio\sdk\default\openharmony\native\llvm\bin\llvm-readelf.exe",
    [string]$Python = ""
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
$out = Join-Path $root "entry\src\main\resources\rawfile\tests\staticgate-go"
$goVersion = "go1.27.4"
$goZipSha256 = "178ab98950ac69ab25069307dc6ade79f3816e414cce95b4da166a115cde1e7e"

if (-not $GoExe) { $GoExe = Join-Path $root ".exp-tmp\go\bin\go.exe" }

# --- 1. Bootstrap the pinned Go toolchain (only when it is not there) ------
if (-not (Test-Path $GoExe)) {
    $zip = Join-Path $root ".exp-tmp\dl\$goVersion.windows-amd64.zip"
    if (-not (Test-Path $zip)) {
        Write-Host "downloading $goVersion.windows-amd64.zip ..."
        New-Item -ItemType Directory -Force -Path (Split-Path $zip) | Out-Null
        Invoke-WebRequest "https://go.dev/dl/$goVersion.windows-amd64.zip" -OutFile $zip -UseBasicParsing
    }
    $sha = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    if ($sha -ne $goZipSha256) { throw "sha256 mismatch for $zip : $sha" }
    Write-Host "extracting $zip ..."
    Expand-Archive $zip -DestinationPath (Join-Path $root ".exp-tmp") -Force
    if (-not (Test-Path $GoExe)) { throw "Go toolchain not found after extraction: $GoExe" }
}

# --- 2. Cross-compile: pure Go, static, non-PIE ---------------------------
$env:GOOS = "linux"
$env:GOARCH = "arm64"
$env:CGO_ENABLED = "0"
Push-Location $PSScriptRoot
try {
    # -buildmode=exe keeps ET_EXEC (never PIE); -extldflags=-static is a no-op
    # without cgo but documents the intent.
    & $GoExe build -trimpath -buildmode=exe -ldflags "-s -w -extldflags=-static" -o $out .
    if ($LASTEXITCODE -ne 0) { throw "go build failed ($LASTEXITCODE)" }
}
finally { Pop-Location }

# --- 3. Verify the ELF is genuinely static -------------------------------
$header = & $ReadElf -h $out
$programHeaders = & $ReadElf -l $out
$dynamic = & $ReadElf -d $out 2>&1

$typeLine = ($header | Select-String "Type:").Line.Trim()
if ($typeLine -notmatch "EXEC") { throw "not ET_EXEC: $typeLine" }
if ($programHeaders -match "INTERP") { throw "PT_INTERP present in $out" }
if ($dynamic -match "Dynamic section") { throw "dynamic section present in $out" }
Write-Host "ELF type      : $typeLine"
Write-Host "PT_INTERP     : none"
Write-Host "dynamic sect  : none"

# --- 4. svc #0 site census -----------------------------------------------
if (-not $Python) {
    $cmd = Get-Command python -ErrorAction SilentlyContinue
    if ($cmd) { $Python = $cmd.Source }
}
if ($Python) {
    & $Python (Join-Path $PSScriptRoot "scan_svc.py") $out
} else {
    Write-Warning "python not found; skipping svc #0 census (see scan_svc.py)"
}

# --- 5. Provenance -------------------------------------------------------
$item = Get-Item $out
$hash = (Get-FileHash $out -Algorithm SHA256).Hash.ToLower()
Write-Host ("binary        : {0} ({1} bytes)" -f $item.FullName, $item.Length)
Write-Host "sha256        : $hash"
