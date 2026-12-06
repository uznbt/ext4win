#requires -Version 3.0
<#
.SYNOPSIS
    Install aplikasi ext4win Control ke Windows dan daftarkan uninstaller.

.DESCRIPTION
    Menyalin Ext4WinControl.exe ke %ProgramFiles%\ext4win, membuat shortcut
    Start Menu, dan mendaftarkan entri "ext4win Control" di
    Settings > Apps > Installed apps (Add/Remove Programs).

    Opsi -InstallDriver juga menyalin driver, mengimpor sertifikat uji, dan
    membuat service ext4drv. Opsi -EnableTestSigning mengaktifkan test signing
    bila belum aktif (perlu reboot).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File app\install.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File app\install.ps1 -InstallDriver -EnableTestSigning
#>
[CmdletBinding()]
param(
    [string]$DriverPath = '',
    [switch]$InstallDriver,
    [switch]$EnableTestSigning,
    [switch]$NoDesktopShortcut,
    [switch]$NoLaunch
)

$ErrorActionPreference = 'Stop'
$appDir = $PSScriptRoot
$repoRoot = Split-Path -Parent $appDir
$version = '0.2.6'
$serviceName = 'ext4drv'
$installDir = Join-Path $env:ProgramFiles 'ext4win'
$exeSource = Join-Path $appDir 'bin\Ext4WinControl.exe'
$exeDest = Join-Path $installDir 'Ext4WinControl.exe'
$cliSource = Join-Path $repoRoot 'cli\bin\ext4win.exe'
$cliDest = Join-Path $installDir 'ext4win.exe'
$uninstallSource = Join-Path $appDir 'uninstall.ps1'
$uninstallDest = Join-Path $installDir 'uninstall.ps1'
$licenseSource = Join-Path $repoRoot 'LICENSE'
$uninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\ext4win'

if ($DriverPath) {
    $DriverPath = [IO.Path]::GetFullPath($DriverPath)
}

function Test-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# Windows tidak memanggil DriverUnload selama driver filesystem masih punya
# device object; sc stop akan macet di STOP_PENDING. Minta driver melepas
# control device-nya lebih dulu (driver 0.2.6+). Pada driver lama IOCTL ini
# gagal dan perilakunya sama seperti sebelumnya.
function Invoke-PrepareDriverUnload {
    try {
        if (-not ('Ext4Win.DriverControl' -as [type])) {
            Add-Type -ReferencedAssemblies 'System.dll' -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace Ext4Win {
    internal static class DriverControl {
        private const uint PrepareUnloadIoctl = 0x0008A000;
        private const uint GenericRead = 0x80000000;
        private const uint GenericWrite = 0x40000000;
        private const uint FileShareRead = 0x00000001;
        private const uint FileShareWrite = 0x00000002;
        private const uint OpenExisting = 3;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern SafeFileHandle CreateFile(string fileName,
            uint desiredAccess, uint shareMode, IntPtr securityAttributes,
            uint creationDisposition, uint flagsAndAttributes, IntPtr templateFile);

        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool DeviceIoControl(SafeFileHandle device,
            uint ioControlCode, IntPtr inBuffer, uint inBufferSize,
            IntPtr outBuffer, uint outBufferSize, out uint bytesReturned,
            IntPtr overlapped);

        public static string TryPrepareUnload() {
            using (SafeFileHandle handle = CreateFile(@"\\.\ext4drv",
                GenericRead | GenericWrite, FileShareRead | FileShareWrite,
                IntPtr.Zero, OpenExisting, 0, IntPtr.Zero)) {
                if (handle.IsInvalid) {
                    return new Win32Exception(Marshal.GetLastWin32Error()).Message;
                }

                uint returned;
                if (!DeviceIoControl(handle, PrepareUnloadIoctl, IntPtr.Zero, 0,
                        IntPtr.Zero, 0, out returned, IntPtr.Zero)) {
                    return new Win32Exception(Marshal.GetLastWin32Error()).Message;
                }
            }
            return null;
        }
    }
}
'@
        }
        $errorText = [Ext4Win.DriverControl]::TryPrepareUnload()
        if ($errorText) {
            Write-Verbose ('Prepare unload driver gagal: ' + $errorText)
        }
    }
    catch {
        Write-Verbose ('Prepare unload driver gagal: ' + $_.Exception.Message)
    }
}

function Test-TestSigningEnabled {
    $lines = & bcdedit.exe /enum '{current}' 2>$null
    if ($LASTEXITCODE -ne 0) { return $false }
    foreach ($line in $lines) {
        if ($line -match '^\s*testsigning\s+(\S+)') {
            return ($matches[1] -eq 'Yes')
        }
    }
    return $false
}

function Wait-ServiceState {
    param(
        [Parameter(Mandatory = $true)][string]$Status,
        [int]$TimeoutSeconds = 20
    )
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
        if (-not $service) { return ($Status -eq 'Missing') }
        if ($service.Status.ToString() -eq $Status) { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

function Get-MountedExt4Volumes {
    $found = New-Object System.Collections.Generic.List[string]
    try {
        foreach ($drive in [IO.DriveInfo]::GetDrives()) {
            try {
                if ($drive.IsReady -and $drive.DriveFormat -eq 'ext4') {
                    [void]$found.Add($drive.Name)
                }
            }
            catch {
                # Drive belum siap; abaikan.
            }
        }
    }
    catch {
        # Enumerasi drive gagal; coba WMI di bawah.
    }
    if ($found.Count -eq 0) {
        try {
            Get-CimInstance Win32_LogicalDisk -ErrorAction SilentlyContinue |
                Where-Object { $_.FileSystem -eq 'ext4' } |
                ForEach-Object { [void]$found.Add($_.DeviceID) }
        }
        catch {
            # WMI tidak tersedia; biarkan kosong.
        }
    }
    return $found.ToArray()
}

function Stop-InstalledApp {
    Get-Process -Name 'Ext4WinControl' -ErrorAction SilentlyContinue | ForEach-Object {
        try {
            if ($_.Path -and $_.Path.StartsWith($installDir, [StringComparison]::OrdinalIgnoreCase)) {
                Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue
                Start-Sleep -Milliseconds 300
            }
        }
        catch {
            # Proses bisa berakhir saat diperiksa; abaikan.
        }
    }
}

if (-not (Test-Administrator)) {
    $argument = '-NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $PSCommandPath
    if ($DriverPath) { $argument += (' -DriverPath "{0}"' -f $DriverPath) }
    if ($InstallDriver) { $argument += ' -InstallDriver' }
    if ($EnableTestSigning) { $argument += ' -EnableTestSigning' }
    if ($NoDesktopShortcut) { $argument += ' -NoDesktopShortcut' }
    if ($NoLaunch) { $argument += ' -NoLaunch' }
    Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argument -Wait
    exit
}

if (-not (Test-Path $uninstallSource)) {
    throw "Script uninstall tidak ditemukan: $uninstallSource"
}
if (-not (Test-Path $licenseSource)) {
    throw "Lisensi tidak ditemukan: $licenseSource"
}

if (-not (Test-Path $exeSource)) {
    Write-Host 'Ext4WinControl.exe belum ada; menjalankan build-app.ps1...'
    & (Join-Path $appDir 'build-app.ps1')
    if (-not (Test-Path $exeSource)) {
        throw "Build selesai tetapi $exeSource tidak ditemukan."
    }
}

Stop-InstalledApp

Write-Host "Memasang ext4win Control ke $installDir ..."
New-Item -ItemType Directory -Path $installDir -Force | Out-Null
Copy-Item -Path $exeSource -Destination $exeDest -Force
if (Test-Path $cliSource) {
    Copy-Item -Path $cliSource -Destination $cliDest -Force
    Write-Host "CLI native: $cliDest"
}
else {
    Write-Host 'CLI native belum dibangun; jalankan cli\build-cli.ps1 untuk memasangnya.'
}
Copy-Item -Path $uninstallSource -Destination $uninstallDest -Force
Copy-Item -Path $licenseSource -Destination (Join-Path $installDir 'LICENSE') -Force

$shell = New-Object -ComObject WScript.Shell
$startMenuDir = Join-Path ([Environment]::GetFolderPath('CommonPrograms')) 'ext4win'
New-Item -ItemType Directory -Path $startMenuDir -Force | Out-Null
$shortcut = $shell.CreateShortcut((Join-Path $startMenuDir 'Ext4Win Control.lnk'))
$shortcut.TargetPath = $exeDest
$shortcut.WorkingDirectory = $installDir
$shortcut.IconLocation = "$exeDest,0"
$shortcut.Description = 'Panel kontrol driver ext4drv'
$shortcut.Save()

if (-not $NoDesktopShortcut) {
    $desktop = [Environment]::GetFolderPath('CommonDesktopDirectory')
    if ($desktop) {
        $desktopShortcut = $shell.CreateShortcut(
            (Join-Path $desktop 'Ext4Win Control.lnk'))
        $desktopShortcut.TargetPath = $exeDest
        $desktopShortcut.WorkingDirectory = $installDir
        $desktopShortcut.IconLocation = "$exeDest,0"
        $desktopShortcut.Description = 'Panel kontrol driver ext4drv'
        $desktopShortcut.Save()
    }
}

$powershell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$uninstallString = '"{0}" -NoProfile -ExecutionPolicy Bypass -File "{1}"' -f `
    $powershell, $uninstallDest
$quietUninstallString = $uninstallString + ' -Quiet'
$estimatedSize = [int]((Get-Item $exeDest).Length / 1KB)

New-Item -Path $uninstallKey -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name DisplayName -Value 'ext4win Control' `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name DisplayVersion -Value $version `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name Publisher -Value 'uznbt' `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name DisplayIcon -Value $exeDest `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name InstallLocation -Value $installDir `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name UninstallString -Value $uninstallString `
    -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name QuietUninstallString `
    -Value $quietUninstallString -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name URLInfoAbout `
    -Value 'https://github.com/uznbt/ext4win' -PropertyType String -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name NoModify -Value 1 `
    -PropertyType DWord -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name NoRepair -Value 1 `
    -PropertyType DWord -Force | Out-Null
New-ItemProperty -Path $uninstallKey -Name EstimatedSize -Value $estimatedSize `
    -PropertyType DWord -Force | Out-Null

if ($InstallDriver) {
    if (-not $DriverPath) {
        $candidates = @(
            (Join-Path $repoRoot 'driver\x64\Release\ext4drv\ext4drv.sys'),
            (Join-Path $repoRoot 'driver\x64\Release\ext4drv.sys')
        )
        $DriverPath = $candidates | Where-Object { Test-Path $_ } |
            Select-Object -First 1
    }
    if (-not $DriverPath -or -not (Test-Path $DriverPath)) {
        throw 'Driver .sys tidak ditemukan. Bangun driver lebih dulu atau isi -DriverPath.'
    }

    $mounted = Get-MountedExt4Volumes
    if ($mounted.Count -gt 0) {
        throw ('Masih ada volume ext4 ter-mount: {0}. Unmount dulu sebelum install/update driver.' -f
            ($mounted -join ', '))
    }

    $driverDir = Join-Path $env:ProgramData 'ext4win\driver'
    $driverDest = Join-Path $driverDir 'ext4drv.sys'
    New-Item -ItemType Directory -Path $driverDir -Force | Out-Null
    Copy-Item -Path $DriverPath -Destination $driverDest -Force

    $certificate = [IO.Path]::ChangeExtension($DriverPath, '.cer')
    if (-not (Test-Path $certificate)) {
        $certificate = Join-Path (Split-Path -Parent $DriverPath) 'ext4drv.cer'
    }
    if (Test-Path $certificate) {
        Copy-Item -Path $certificate -Destination (Join-Path $driverDir 'ext4drv.cer') -Force
        & certutil.exe -addstore -f Root $certificate | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Gagal mengimpor sertifikat ke Root.' }
        & certutil.exe -addstore -f TrustedPublisher $certificate | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Gagal mengimpor sertifikat ke TrustedPublisher.' }
    }
    else {
        Write-Warning 'Sertifikat .cer tidak ditemukan di sebelah driver; driver uji mungkin tidak bisa dimuat.'
    }

    $rebootNeeded = $false
    if ($EnableTestSigning) {
        if (Test-TestSigningEnabled) {
            Write-Host 'Test signing sudah aktif.'
        }
        else {
            & bcdedit.exe /set testsigning on | Out-Null
            if ($LASTEXITCODE -ne 0) {
                throw 'Gagal mengaktifkan test signing. Secure Boot mungkin harus dimatikan.'
            }
            $rebootNeeded = $true
        }
    }
    elseif (-not (Test-TestSigningEnabled)) {
        Write-Warning 'Test signing tidak aktif. Driver uji tidak akan bisa dimuat sampai diaktifkan dan Windows di-reboot.'
    }

    $existing = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
    if ($existing) {
        Write-Host 'Menghentikan service ext4drv lama...'
        Invoke-PrepareDriverUnload
        & sc.exe stop $serviceName | Out-Null
        if (-not (Wait-ServiceState -Status 'Stopped' -TimeoutSeconds 20)) {
            throw 'Service ext4drv tidak berhenti. Unmount semua volume ext4 lalu coba lagi. ' +
                  'Jika driver versi lama masih berjalan, restart Windows lebih dulu.'
        }
        & sc.exe delete $serviceName | Out-Null
        if (-not (Wait-ServiceState -Status 'Missing' -TimeoutSeconds 20)) {
            throw 'Service ext4drv masih ada setelah dihapus. Reboot Windows lalu coba lagi.'
        }
    }

    & sc.exe create $serviceName type= filesys start= demand binPath= "`"$driverDest`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'sc create ext4drv gagal.' }

    if ($rebootNeeded) {
        Write-Host 'Service dibuat. Reboot Windows sebelum menjalankan driver.' -ForegroundColor Yellow
    }
    else {
        & sc.exe start $serviceName | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Warning 'Driver gagal start. Cek test signing, sertifikat, dan Event Viewer.'
        }
        elseif (-not (Wait-ServiceState -Status 'Running' -TimeoutSeconds 20)) {
            Write-Warning 'Driver tidak mencapai status Running. Cek Event Viewer/Driver Verifier.'
        }
    }
}

Write-Host ''
Write-Host "ext4win Control $version terpasang di $installDir" -ForegroundColor Green
Write-Host 'Uninstall lewat Settings > Apps > Installed apps > ext4win Control.'
Write-Host 'Sertifikat uji tidak dihapus otomatis saat uninstall.'

if (-not $NoLaunch) {
    Start-Process -FilePath $exeDest
}
