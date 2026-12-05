#requires -Version 3.0
<#
.SYNOPSIS
    Build MSI ext4win Control dengan WiX Toolset v6.

.DESCRIPTION
    Memerlukan wix.exe dari `dotnet tool install --global wix`.
    Driver bersifat opsional; jika -DriverDir diisi, file driver ikut ke MSI.
    Teks lisensi Apache 2.0 ikut dipasang dari LICENSE di root repo.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File installer\build-msi.ps1 `
        -Version 0.2.1 `
        -AppExe app\bin\Ext4WinControl.exe `
        -CleanupExe app\bin\Ext4WinCleanup.exe `
        -ReadmeFile app\README.md `
        -LicenseFile LICENSE `
        -CliExe cli\bin\ext4win.exe `
        -DriverDir driver\out
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$AppExe,
    [Parameter(Mandatory = $true)][string]$CleanupExe,
    [Parameter(Mandatory = $true)][string]$ReadmeFile,
    [string]$LicenseFile = '',
    [string]$CliExe = '',
    [string]$DriverDir = '',
    [string]$Output = ''
)

$ErrorActionPreference = 'Stop'
$installerDir = $PSScriptRoot
$repoRoot = Split-Path -Parent $installerDir
$wxs = Join-Path $installerDir 'Product.wxs'

if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    throw "Versi MSI harus x.y.z: $Version"
}
if (-not (Test-Path $wxs)) {
    throw "Sumber WiX tidak ditemukan: $wxs"
}

function Resolve-RequiredFile {
    param([string]$Path, [string]$Label)
    if (-not (Test-Path $Path)) {
        throw "$Label tidak ditemukan: $Path"
    }
    return [IO.Path]::GetFullPath((Resolve-Path $Path).Path)
}

$appFull = Resolve-RequiredFile $AppExe 'Aplikasi'
$cleanupFull = Resolve-RequiredFile $CleanupExe 'Cleanup'
$readmeFull = Resolve-RequiredFile $ReadmeFile 'README'
if (-not $LicenseFile) {
    $LicenseFile = Join-Path $repoRoot 'LICENSE'
}
$licenseFull = Resolve-RequiredFile $LicenseFile 'LICENSE'
$cliFull = ''
if ($CliExe) {
    $cliFull = Resolve-RequiredFile $CliExe 'CLI'
}

if (-not $Output) {
    $Output = Join-Path $repoRoot ('dist\ext4win-Control-{0}-x64.msi' -f $Version)
}
$Output = [IO.Path]::GetFullPath($Output)
$outDir = Split-Path -Parent $Output
if ($outDir) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}

$wixPath = ''
$wixCommand = Get-Command 'wix.exe' -ErrorAction SilentlyContinue
if ($wixCommand) {
    $wixPath = $wixCommand.Source
}
else {
    $candidate = Join-Path $env:USERPROFILE '.dotnet\tools\wix.exe'
    if (Test-Path $candidate) {
        $wixPath = $candidate
    }
}
if (-not $wixPath) {
    throw 'wix.exe tidak ditemukan. Jalankan: dotnet tool install --global wix --version 6.0.2'
}

$wixArgs = @(
    'build',
    '-arch', 'x64',
    '-o', $Output,
    '-d', "Version=$Version",
    '-d', "AppExe=$appFull",
    '-d', "CleanupExe=$cleanupFull",
    '-d', "ReadmeFile=$readmeFull",
    '-d', "LicenseFile=$licenseFull"
)

if ($cliFull) {
    $wixArgs += @('-d', "CliExe=$cliFull")
    Write-Host "CLI native ikut dipaketkan dari $cliFull"
}
else {
    Write-Host 'CLI native tidak dipaketkan.'
}

if ($DriverDir) {
    $driverFull = [IO.Path]::GetFullPath((Resolve-Path $DriverDir).Path)
    foreach ($name in @('ext4drv.sys', 'ext4drv.inf', 'ext4drv.cer')) {
        $path = Join-Path $driverFull $name
        if (-not (Test-Path $path)) {
            throw "File driver tidak ditemukan: $path"
        }
    }
    $wixArgs += @('-d', "DriverDir=$driverFull")
    Write-Host "Driver ikut dipaketkan dari $driverFull"
}
else {
    Write-Host 'Driver tidak dipaketkan; MSI hanya berisi aplikasi.'
}

$wixArgs += $wxs

Write-Host "Building $Output ..."
& $wixPath @wixArgs
if ($LASTEXITCODE -ne 0) {
    throw "WiX gagal (exit $LASTEXITCODE)."
}

Write-Host ''
Write-Host "OK: $Output" -ForegroundColor Green
