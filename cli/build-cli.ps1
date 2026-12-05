#requires -Version 3.0
<#
.SYNOPSIS
    Build CLI native ext4win.exe dengan MSVC.

.DESCRIPTION
    Memakai compiler C dari Visual Studio Build Tools yang sudah terpasang
    (vswhere + VsDevCmd). Tidak membutuhkan Python, CMake, atau NuGet.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File cli\build-cli.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File cli\build-cli.ps1 -Version 0.3.0
#>
[CmdletBinding()]
param(
    [string]$Version = '0.2.1',
    [string]$Output = ''
)

$ErrorActionPreference = 'Stop'
$cliDir = $PSScriptRoot
$repoRoot = Split-Path -Parent $cliDir

if ($Version -notmatch '^\d+\.\d+\.\d+$') {
    throw "Versi CLI harus x.y.z: $Version"
}
if (-not $Output) {
    $Output = Join-Path $cliDir 'bin\ext4win.exe'
}
$Output = [IO.Path]::GetFullPath($Output)
$outDir = Split-Path -Parent $Output
if ($outDir) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}

$sources = @(
    (Join-Path $cliDir 'ext4win.c'),
    (Join-Path $cliDir 'common.c'),
    (Join-Path $cliDir 'inspect.c'),
    (Join-Path $cliDir 'readcmd.c'),
    (Join-Path $cliDir 'writecmd.c'),
    (Join-Path $cliDir 'blockdev.c'),
    (Join-Path $cliDir 'parttable.c'),
    (Join-Path $repoRoot 'ext4core\src\ext4_core.c'),
    (Join-Path $repoRoot 'ext4core\src\ext4_write.c'),
    (Join-Path $repoRoot 'ext4core\src\ext4_crc32c.c')
)
foreach ($source in $sources) {
    if (-not (Test-Path $source)) {
        throw "Sumber tidak ditemukan: $source"
    }
}

$clArgs = @(
    '/nologo',
    '/O2',
    '/W4',
    '/std:c11',
    '/D_CRT_SECURE_NO_WARNINGS',
    ('/DEXT4WIN_VERSION=\"' + $Version + '\"'),
    ('/I' + (Join-Path $repoRoot 'ext4core\include')),
    ('/I' + $cliDir),
    ('/Fe:' + $Output)
)
foreach ($source in $sources) {
    $clArgs += $source
}
$clArgs += @('/link', 'advapi32.lib')

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$clOnPath = Get-Command 'cl.exe' -ErrorAction SilentlyContinue
if ($clOnPath) {
    Write-Host "Memakai cl.exe dari PATH..."
    & $clOnPath.Source @clArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Kompilasi CLI gagal (exit $LASTEXITCODE)."
    }
}
else {
    if (-not (Test-Path $vswhere)) {
        throw 'Visual Studio Build Tools tidak ditemukan. Pasang "Desktop development with C++".'
    }
    $installation = & $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath
    if (-not $installation) {
        throw 'Komponen MSVC x64 tidak ditemukan di Visual Studio.'
    }
    $vsDevCmd = Join-Path $installation 'Common7\Tools\VsDevCmd.bat'
    if (-not (Test-Path $vsDevCmd)) {
        throw "VsDevCmd.bat tidak ditemukan: $vsDevCmd"
    }
    Write-Host "Memakai MSVC dari $installation ..."
    $envCommand = 'call "{0}" -arch=x64 -host_arch=x64 >nul && set' -f $vsDevCmd
    $envLines = & cmd.exe /d /s /c $envCommand
    if ($LASTEXITCODE -ne 0) {
        throw "Gagal menyiapkan environment MSVC (exit $LASTEXITCODE)."
    }
    foreach ($line in $envLines) {
        if ($line -match '^([^=]+)=(.*)$') {
            [Environment]::SetEnvironmentVariable($matches[1], $matches[2])
        }
    }
    $clPath = ''
    if ($env:VCToolsInstallDir) {
        $candidate = Join-Path $env:VCToolsInstallDir 'bin\Hostx64\x64\cl.exe'
        if (Test-Path $candidate) {
            $clPath = $candidate
        }
    }
    if (-not $clPath) {
        $cl = Get-Command 'cl.exe' -ErrorAction SilentlyContinue
        if ($cl) { $clPath = $cl.Source }
    }
    if (-not $clPath) {
        throw 'cl.exe tidak ditemukan setelah VsDevCmd dijalankan.'
    }
    & $clPath @clArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Kompilasi CLI gagal (exit $LASTEXITCODE)."
    }
}

if (-not (Test-Path $Output)) {
    throw "Build selesai tetapi $Output tidak ditemukan."
}
Write-Host ''
Write-Host "OK: $Output" -ForegroundColor Green
