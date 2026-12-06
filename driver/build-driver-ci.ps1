#requires -Version 3.0
<#
.SYNOPSIS
    Build dan tanda-tangani driver uji ext4drv untuk GitHub Actions.

.DESCRIPTION
    Mencari Visual Studio dan WDK yang terpasang, mengompilasi driver dengan
    cl.exe/link.exe, lalu menandatanganinya dengan sertifikat uji yang dibuat
    di runner. Output: ext4drv.sys, ext4drv.inf, ext4drv.cer.

    Script ini tidak dipakai untuk build produksi. Untuk build lokal, gunakan
    build-driver.cmd atau ext4drv.vcxproj.
#>
[CmdletBinding()]
param(
    [string]$OutputDir = ''
)

$ErrorActionPreference = 'Stop'
$driverDir = $PSScriptRoot
$repoRoot = Split-Path -Parent $driverDir

if (-not $OutputDir) {
    $OutputDir = Join-Path $driverDir 'out'
}
$OutputDir = [IO.Path]::GetFullPath($OutputDir)
New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
foreach ($stale in @('ext4drv.sys', 'ext4drv.inf', 'ext4drv.cer')) {
    Remove-Item -Path (Join-Path $OutputDir $stale) -Force -ErrorAction SilentlyContinue
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe tidak ditemukan: $vswhere"
}

$vsPath = & $vswhere -latest -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -property installationPath | Select-Object -First 1
if (-not $vsPath) {
    throw 'Visual Studio dengan C++ build tools tidak ditemukan.'
}

$vsDevCmd = Join-Path $vsPath 'Common7\Tools\VsDevCmd.bat'
if (-not (Test-Path $vsDevCmd)) {
    throw "VsDevCmd.bat tidak ditemukan: $vsDevCmd"
}

$wdkRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
$wdkInclude = Join-Path $wdkRoot 'Include'
if (-not (Test-Path $wdkInclude)) {
    throw "WDK tidak ditemukan: $wdkInclude"
}

$wdkVersion = Get-ChildItem -Path $wdkInclude -Directory |
    Where-Object { Test-Path (Join-Path $_.FullName 'km\ntddk.h') } |
    Sort-Object Name -Descending |
    Select-Object -First 1
if (-not $wdkVersion) {
    throw 'Header WDK km (ntddk.h) tidak ditemukan.'
}
$wdkVersion = $wdkVersion.Name

$wdkKmInclude = Join-Path $wdkInclude "$wdkVersion\km"
$wdkSharedInclude = Join-Path $wdkInclude "$wdkVersion\shared"
$wdkUcrtInclude = Join-Path $wdkInclude "$wdkVersion\ucrt"
$wdkKmLib = Join-Path $wdkRoot "Lib\$wdkVersion\km\x64"
$wdkUcrtLib = Join-Path $wdkRoot "Lib\$wdkVersion\ucrt\x64"

foreach ($path in @($wdkKmInclude, $wdkKmLib)) {
    if (-not (Test-Path $path)) {
        throw "Komponen WDK tidak ditemukan: $path"
    }
}

$sysPath = Join-Path $OutputDir 'ext4drv.sys'
$driverObj = Join-Path $OutputDir 'driver.obj'
$coreObj = Join-Path $OutputDir 'ext4_core.obj'
$writeObj = Join-Path $OutputDir 'ext4_write.obj'
$crcObj = Join-Path $OutputDir 'ext4_crc32c.obj'

$tempRoot = $env:RUNNER_TEMP
if (-not $tempRoot) {
    $tempRoot = [IO.Path]::GetTempPath()
}
$buildCmd = Join-Path $tempRoot 'ext4win-build-driver.cmd'

$lines = @(
    '@echo off',
    'setlocal',
    ('call "{0}" -arch=amd64 -host_arch=amd64 >nul' -f $vsDevCmd),
    'if errorlevel 1 exit /b 1',
    ('set "INCLUDE={0};{1};{2};%INCLUDE%"' -f $wdkKmInclude, $wdkSharedInclude, $wdkUcrtInclude),
    ('set "LIB={0};{1};%LIB%"' -f $wdkKmLib, $wdkUcrtLib),
    ('set "CFLAGS=/nologo /c /kernel /GS- /Zl /W4 /O2 /Oy- /D_AMD64_ /DAMD64 /D_WIN64 /DNTDDK /DNTDDI_VERSION=0x0A000010 /D_WIN32_WINNT=0x0A00"'),
    ('set "INCS=/I"{0}\src" /I"{1}\ext4core\include""' -f $driverDir, $repoRoot),
    ('cl %CFLAGS% %INCS% /Fo"{0}" "{1}\src\driver.c"' -f $driverObj, $driverDir),
    'if errorlevel 1 exit /b 1',
    ('cl %CFLAGS% %INCS% /Fo"{0}" "{1}\ext4core\src\ext4_core.c"' -f $coreObj, $repoRoot),
    'if errorlevel 1 exit /b 1',
    ('cl %CFLAGS% %INCS% /Fo"{0}" "{1}\ext4core\src\ext4_write.c"' -f $writeObj, $repoRoot),
    'if errorlevel 1 exit /b 1',
    ('cl %CFLAGS% %INCS% /Fo"{0}" "{1}\ext4core\src\ext4_crc32c.c"' -f $crcObj, $repoRoot),
    'if errorlevel 1 exit /b 1',
    ('link /nologo /DRIVER /SUBSYSTEM:NATIVE /MACHINE:X64 /ENTRY:DriverEntry /NODEFAULTLIB /OUT:"{0}" "{1}" "{2}" "{3}" "{4}" ntoskrnl.lib BufferOverflowK.lib hal.lib wdmsec.lib' -f $sysPath, $driverObj, $coreObj, $writeObj, $crcObj),
    'if errorlevel 1 exit /b 1',
    'exit /b 0'
)

Set-Content -Path $buildCmd -Value $lines -Encoding ASCII
& cmd.exe /d /c $buildCmd
if ($LASTEXITCODE -ne 0) {
    throw "Build driver gagal (exit $LASTEXITCODE)."
}
if (-not (Test-Path $sysPath)) {
    throw "Driver tidak dihasilkan: $sysPath"
}

Copy-Item -Path (Join-Path $driverDir 'ext4drv.inf') `
    -Destination (Join-Path $OutputDir 'ext4drv.inf') -Force

$certificate = New-SelfSignedCertificate `
    -Type CodeSigningCert `
    -Subject 'CN=ext4win CI test driver' `
    -CertStoreLocation 'Cert:\CurrentUser\My' `
    -KeyExportPolicy Exportable `
    -KeyAlgorithm RSA `
    -KeyLength 2048 `
    -HashAlgorithm SHA256 `
    -NotAfter (Get-Date).AddYears(5)

$pfxPath = Join-Path $OutputDir 'ext4drv.pfx'
$cerPath = Join-Path $OutputDir 'ext4drv.cer'
$password = [Guid]::NewGuid().ToString('N')
$securePassword = ConvertTo-SecureString -String $password -AsPlainText -Force

Export-PfxCertificate -Cert $certificate -FilePath $pfxPath `
    -Password $securePassword -Force | Out-Null
Export-Certificate -Cert $certificate -FilePath $cerPath -Force | Out-Null

$signtool = Join-Path $wdkRoot "bin\$wdkVersion\x64\signtool.exe"
if (-not (Test-Path $signtool)) {
    $signtool = Get-ChildItem -Path (Join-Path $wdkRoot 'bin') `
        -Recurse -Filter 'signtool.exe' -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match '\\x64\\signtool\.exe$' } |
        Sort-Object FullName -Descending |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $signtool) {
    throw 'signtool.exe tidak ditemukan.'
}

& $signtool sign /fd SHA256 /f $pfxPath /p $password $sysPath
if ($LASTEXITCODE -ne 0) {
    throw "Signing driver gagal (exit $LASTEXITCODE)."
}

foreach ($name in @('ext4drv.sys', 'ext4drv.inf', 'ext4drv.cer')) {
    $path = Join-Path $OutputDir $name
    if (-not (Test-Path $path)) {
        throw "Output driver tidak lengkap: $path"
    }
}

Remove-Item -Path $pfxPath -Force -ErrorAction SilentlyContinue
Remove-Item -Path ("Cert:\CurrentUser\My\" + $certificate.Thumbprint) `
    -Force -ErrorAction SilentlyContinue

Write-Host ''
Write-Host "OK: $sysPath" -ForegroundColor Green
Write-Host "OK: $cerPath" -ForegroundColor Green
