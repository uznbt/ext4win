#requires -Version 3.0
<#
.SYNOPSIS
    Uninstall ext4win Control dan service driver ext4drv.

.DESCRIPTION
    Dipanggil dari Settings > Apps > Installed apps, atau manual sebagai
    Administrator. Menghapus policy tulis, service ext4drv, data driver,
    shortcut, entri uninstall, dan folder aplikasi.

    Uninstall ditolak jika masih ada volume ext4 ter-mount.
#>
[CmdletBinding()]
param(
    [switch]$Quiet
)

$ErrorActionPreference = 'Stop'
$serviceName = 'ext4drv'
$brokerServiceName = 'ext4win-broker'
$installDir = Join-Path $env:ProgramFiles 'ext4win'
$uninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\ext4win'
$serviceKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\ext4drv'

function Test-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# Windows tidak memanggil DriverUnload selama driver filesystem masih punya
# device object; sc stop akan macet di STOP_PENDING. Minta driver melepas
# control device-nya lebih dulu (driver 0.2.6+).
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

function Remove-LegacyBroker {
    $broker = Get-Service -Name $brokerServiceName -ErrorAction SilentlyContinue
    if ($broker) {
        if ($broker.Status -ne 'Stopped') {
            & sc.exe stop $brokerServiceName | Out-Null
            $deadline = (Get-Date).AddSeconds(10)
            do {
                Start-Sleep -Milliseconds 250
                $broker = Get-Service -Name $brokerServiceName -ErrorAction SilentlyContinue
            } while ($broker -and $broker.Status -ne 'Stopped' -and (Get-Date) -lt $deadline)
        }
        & sc.exe delete $brokerServiceName | Out-Null
    }

    Get-Process -Name 'Ext4WinBroker' -ErrorAction SilentlyContinue | ForEach-Object {
        try {
            Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 300
        }
        catch {
            # Proses bisa berakhir saat diperiksa; abaikan.
        }
    }
}

if (-not (Test-Administrator)) {
    $argument = '-NoProfile -ExecutionPolicy Bypass -File "{0}"' -f $PSCommandPath
    if ($Quiet) { $argument += ' -Quiet' }
    Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $argument -Wait
    exit
}

try {
    if (-not $Quiet) { Write-Host 'Memeriksa volume ext4 yang masih ter-mount...' }

    $mounted = Get-MountedExt4Volumes
    if ($mounted.Count -gt 0) {
        throw ('Masih ada volume ext4 ter-mount: {0}. Unmount dulu sebelum uninstall.' -f
            ($mounted -join ', '))
    }

    if (-not $Quiet) { Write-Host 'Menghentikan dan menghapus service ext4drv...' }

    Stop-InstalledApp
    Remove-LegacyBroker

    # Cabut policy lebih dulu supaya volume tidak bisa dibuka R/W bila proses
    # uninstall terhenti di tengah jalan.
    $policyPaths = @($serviceKey, "$serviceKey\Parameters")
    foreach ($path in $policyPaths) {
        foreach ($name in @('AllowWrite', 'WriteVolumeUuid')) {
            Remove-ItemProperty -Path $path -Name $name -ErrorAction SilentlyContinue
        }
    }

    $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
    if ($service) {
        if ($service.Status -ne 'Stopped') {
            Invoke-PrepareDriverUnload
            & sc.exe stop $serviceName | Out-Null
            $deadline = (Get-Date).AddSeconds(20)
            do {
                Start-Sleep -Milliseconds 300
                $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
            } while ($service -and $service.Status -ne 'Stopped' -and (Get-Date) -lt $deadline)

            if ($service -and $service.Status -ne 'Stopped') {
                throw 'Service ext4drv tidak berhenti. Unmount semua volume ext4 lalu coba lagi.'
            }
        }

        & sc.exe delete $serviceName | Out-Null
        $deadline = (Get-Date).AddSeconds(20)
        do {
            Start-Sleep -Milliseconds 300
            $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
        } while ($service -and (Get-Date) -lt $deadline)

        if ($service) {
            throw 'Service ext4drv masih terdaftar. Restart Windows lalu jalankan uninstall lagi.'
        }
    }

    Remove-Item -Path (Join-Path $env:ProgramData 'ext4win') -Recurse -Force `
        -ErrorAction SilentlyContinue
    Remove-Item -Path (Join-Path ([Environment]::GetFolderPath('CommonPrograms')) 'ext4win') `
        -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item -Path (Join-Path ([Environment]::GetFolderPath('CommonDesktopDirectory')) `
        'Ext4Win Control.lnk') -Force -ErrorAction SilentlyContinue
    Remove-Item -Path $uninstallKey -Recurse -Force -ErrorAction SilentlyContinue

    if (-not $Quiet) {
        Write-Host 'Service ext4drv dan data ext4win dihapus.' -ForegroundColor Green
        Write-Host 'Sertifikat uji TIDAK dihapus. Hapus manual dari certlm.msc bila perlu.'
    }

    # Folder aplikasi tidak bisa dihapus saat script masih berjalan dari folder
    # itu. Jadwalkan lewat file .cmd sementara agar quoting path dengan spasi aman.
    $cleanup = Join-Path $env:TEMP ('ext4win-cleanup-{0}.cmd' -f ([Guid]::NewGuid().ToString('N')))
    $cleanupLines = @(
        '@echo off',
        'ping -n 3 127.0.0.1 >nul',
        ('rmdir /s /q "{0}"' -f $installDir),
        'del /f /q "%~f0"'
    )
    Set-Content -Path $cleanup -Value $cleanupLines -Encoding ASCII
    Start-Process -FilePath $cleanup -WindowStyle Hidden
}
catch {
    if (-not $Quiet) {
        Write-Host ''
        Write-Host ('Uninstall gagal: ' + $_.Exception.Message) -ForegroundColor Red
        Read-Host 'Tekan Enter untuk menutup'
    }
    exit 1
}
