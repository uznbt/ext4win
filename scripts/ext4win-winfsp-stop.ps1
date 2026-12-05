<#
.SYNOPSIS
    Hentikan proses mount ext4 read-only (WinFsp) yang sedang berjalan.

.DESCRIPTION
    Mencari proses Python yang menjalankan `ext4ref winfsp`, lalu
    menghentikannya. Drive akan hilang dari Explorer dan device ditutup
    dengan rapi oleh proses tersebut.
#>
$ErrorActionPreference = 'Stop'

$targets = Get-CimInstance Win32_Process -Filter "Name = 'python.exe' OR Name = 'pythonw.exe'" |
    Where-Object { $_.CommandLine -match 'ext4ref\s+winfsp' }

if (-not $targets) {
    Write-Host "Tidak ada mount ext4 WinFsp yang berjalan."
    return
}

foreach ($proc in $targets) {
    Write-Host "Menghentikan PID $($proc.ProcessId): $($proc.CommandLine)"
    Stop-Process -Id $proc.ProcessId -Force
}

Write-Host "Selesai."
