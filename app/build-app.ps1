#requires -Version 3.0
<#
.SYNOPSIS
    Build aplikasi kontrol ext4win (WinForms, .NET Framework 4.x).

.DESCRIPTION
    Hanya membutuhkan csc.exe dari .NET Framework yang sudah ada di Windows
    10/11. Tidak perlu Visual Studio.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File app\build-app.ps1
#>
[CmdletBinding()]
param(
    [string]$Output = '',
    [string]$DriverDir = ''
)

$ErrorActionPreference = 'Stop'
$appDir = $PSScriptRoot
$source = Join-Path $appDir 'Ext4WinControl.cs'
$cleanupSource = Join-Path $appDir 'Ext4WinCleanup.cs'
$driverControlSource = Join-Path $appDir 'Ext4DriverControl.cs'
$manifest = Join-Path $appDir 'app.manifest'

if (-not (Test-Path $source)) {
    throw "Sumber tidak ditemukan: $source"
}
if (-not (Test-Path $cleanupSource)) {
    throw "Sumber cleanup tidak ditemukan: $cleanupSource"
}
if (-not (Test-Path $driverControlSource)) {
    throw "Sumber kontrol driver tidak ditemukan: $driverControlSource"
}
if (-not (Test-Path $manifest)) {
    throw "Manifest tidak ditemukan: $manifest"
}

$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path $csc)) {
    $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319\csc.exe'
}
if (-not (Test-Path $csc)) {
    throw "csc.exe .NET Framework 4.x tidak ditemukan."
}

if (-not $Output) {
    $Output = Join-Path $appDir 'bin\Ext4WinControl.exe'
}
$Output = [IO.Path]::GetFullPath($Output)
$outDir = Split-Path -Parent $Output
if ($outDir) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}
$cleanupOutput = Join-Path $outDir 'Ext4WinCleanup.exe'

# Driver uji dibundel ke dalam EXE supaya build portable bisa dipakai tanpa
# menyalin folder driver terpisah. App akan mengekstraknya ke
# %ProgramData%\ext4win\driver saat pertama kali dijalankan.
$resourceArgs = @()
if ($DriverDir) {
    $driverFull = [IO.Path]::GetFullPath((Resolve-Path $DriverDir).Path)
    foreach ($name in @('ext4drv.sys', 'ext4drv.inf', 'ext4drv.cer')) {
        $path = Join-Path $driverFull $name
        if (-not (Test-Path $path)) {
            throw "File driver tidak ditemukan: $path"
        }
        $resourceArgs += "/resource:$path,$name"
    }
    Write-Host "Driver dibundel ke aplikasi dari $driverFull"
}
else {
    Write-Host 'Driver tidak dibundel; aplikasi hanya mencari file di sekitar EXE.'
}

Write-Host "Compiling $source ..."
$cscArgs = @(
    '/nologo',
    '/target:winexe',
    '/platform:anycpu',
    '/optimize+',
    "/out:$Output",
    "/win32manifest:$manifest",
    '/reference:System.dll',
    '/reference:System.Core.dll',
    '/reference:System.Drawing.dll',
    '/reference:System.Windows.Forms.dll',
    '/reference:System.ServiceProcess.dll',
    '/reference:System.Management.dll'
)
$cscArgs += $resourceArgs
$cscArgs += $source
$cscArgs += $driverControlSource

& $csc @cscArgs
if ($LASTEXITCODE -ne 0) {
    throw "Kompilasi aplikasi gagal (exit $LASTEXITCODE)."
}

Write-Host "Compiling $cleanupSource ..."
$cleanupArgs = @(
    '/nologo',
    '/target:winexe',
    '/platform:anycpu',
    '/optimize+',
    "/out:$cleanupOutput",
    '/reference:System.dll',
    '/reference:System.Core.dll',
    '/reference:System.ServiceProcess.dll',
    $cleanupSource,
    $driverControlSource
)

& $csc @cleanupArgs
if ($LASTEXITCODE -ne 0) {
    throw "Kompilasi cleanup gagal (exit $LASTEXITCODE)."
}

Write-Host ""
Write-Host "OK: $Output" -ForegroundColor Green
Write-Host "OK: $cleanupOutput" -ForegroundColor Green
Write-Host "Jalankan sebagai Administrator (UAC akan muncul)."
