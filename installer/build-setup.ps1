#requires -Version 3.0
<#
.SYNOPSIS
    Build ext4win Setup EXE (bootstrapper MSI).

.DESCRIPTION
    Mengompilasi installer\Setup.cs dengan csc.exe .NET Framework 4.x dan
    menanamkan MSI sebagai resource "ext4win.msi". Hasilnya satu file EXE
    yang menjalankan wizard instalasi Windows saat diklik dua kali.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File installer\build-setup.ps1 `
        -Msi dist\ext4win-Setup-0.2.5-x64.msi `
        -Output dist\ext4win-Setup-0.2.5-x64.exe
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Msi,
    [string]$Output = ''
)

$ErrorActionPreference = 'Stop'
$installerDir = $PSScriptRoot
$source = Join-Path $installerDir 'Setup.cs'
$driverControlSource = Join-Path (Split-Path -Parent $installerDir) 'app\Ext4DriverControl.cs'
$manifest = Join-Path $installerDir 'setup.manifest'

if (-not (Test-Path $source)) {
    throw "Sumber setup tidak ditemukan: $source"
}
if (-not (Test-Path $driverControlSource)) {
    throw "Sumber kontrol driver tidak ditemukan: $driverControlSource"
}
if (-not (Test-Path $manifest)) {
    throw "Manifest setup tidak ditemukan: $manifest"
}

$msiFull = [IO.Path]::GetFullPath((Resolve-Path $Msi).Path)

if (-not $Output) {
    $Output = [IO.Path]::ChangeExtension($msiFull, '.exe')
}
$Output = [IO.Path]::GetFullPath($Output)
$outDir = Split-Path -Parent $Output
if ($outDir) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}

$csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path $csc)) {
    $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework\v4.0.30319\csc.exe'
}
if (-not (Test-Path $csc)) {
    throw 'csc.exe .NET Framework 4.x tidak ditemukan.'
}

Write-Host "Compiling setup EXE dengan MSI: $msiFull"
$cscArgs = @(
    '/nologo',
    '/target:winexe',
    '/platform:anycpu',
    '/optimize+',
    "/out:$Output",
    "/win32manifest:$manifest",
    "/resource:$msiFull,ext4win.msi",
    '/reference:System.dll',
    '/reference:System.ServiceProcess.dll',
    '/reference:System.Windows.Forms.dll',
    $source,
    $driverControlSource
)

& $csc @cscArgs
if ($LASTEXITCODE -ne 0) {
    throw "Kompilasi setup gagal (exit $LASTEXITCODE)."
}

Write-Host ''
Write-Host "OK: $Output" -ForegroundColor Green
