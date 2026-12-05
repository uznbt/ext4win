# Uninstall ext4win broker (butuh Administrator).
#
#   powershell -ExecutionPolicy Bypass -File broker\uninstall-broker.ps1
#   powershell -ExecutionPolicy Bypass -File broker\uninstall-broker.ps1 -RemoveData
#
# -RemoveData juga menghapus config dan log di C:\ProgramData\ext4win.

[CmdletBinding()]
param(
    [switch]$RemoveData
)

$ErrorActionPreference = "Stop"

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Jalankan PowerShell sebagai Administrator (Run as Administrator)."
}

$serviceName = "ext4win-broker"
$dataDir = Join-Path $env:ProgramData "ext4win"

$svc = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
if ($svc) {
    if ($svc.Status -ne "Stopped") {
        Stop-Service -Name $serviceName -Force
        Start-Sleep -Seconds 1
    }
    & sc.exe delete $serviceName | Out-Null
    Start-Sleep -Seconds 1
    Write-Host "Service $serviceName dihapus."
} else {
    Write-Host "Service $serviceName tidak terpasang."
}

if ($RemoveData) {
    if (Test-Path $dataDir) {
        Remove-Item -LiteralPath $dataDir -Recurse -Force
        Write-Host "Data broker dihapus: $dataDir"
    }
} else {
    Write-Host "Data broker dipertahankan: $dataDir"
    Write-Host "Gunakan -RemoveData untuk menghapus config/log."
}
