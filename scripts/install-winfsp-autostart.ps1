<#
.SYNOPSIS
    Pasang atau lepas auto-start mount ext4 read-only (WinFsp) saat login.

.DESCRIPTION
    Membuat shortcut di folder Startup milik user (tanpa Administrator).
    Shortcut menjalankan ext4win-winfsp-startup.vbs, yang memasang drive Z:
    lewat service broker.

.PARAMETER Uninstall
    Hapus shortcut auto-start.
#>
param(
    [switch]$Uninstall
)

$ErrorActionPreference = 'Stop'
$startup = [Environment]::GetFolderPath('Startup')
$shortcutPath = Join-Path $startup 'ext4win (ext4 read-only).lnk'

if ($Uninstall) {
    if (Test-Path $shortcutPath) {
        Remove-Item $shortcutPath -Force
        Write-Host "Auto-start dihapus: $shortcutPath"
    } else {
        Write-Host "Auto-start belum terpasang."
    }
    return
}

$project = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$vbs = Join-Path $PSScriptRoot 'ext4win-winfsp-startup.vbs'
$hidden = Join-Path $PSScriptRoot 'ext4win-winfsp-hidden.cmd'

foreach ($file in @($vbs, $hidden)) {
    if (-not (Test-Path $file)) {
        throw "File tidak ditemukan: $file"
    }
}

$wscript = Join-Path $env:WINDIR 'System32\wscript.exe'
$shell = New-Object -ComObject WScript.Shell
$link = $shell.CreateShortcut($shortcutPath)
$link.TargetPath = $wscript
$link.Arguments = '"' + $vbs + '"'
$link.WorkingDirectory = $project
$link.WindowStyle = 7
$link.Description = 'Mount ext4 CachyOS read-only (WinFsp)'
$link.Save()

Write-Host "Auto-start terpasang: $shortcutPath"
Write-Host "Drive       : Z: (read-only)"
Write-Host "Log         : $env:TEMP\ext4win-winfsp.log"
Write-Host ""
Write-Host "Untuk melepas: scripts\ext4win-winfsp-stop.ps1"
