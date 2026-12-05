#requires -RunAsAdministrator
<#
.SYNOPSIS
    Validasi runtime driver ext4drv pada VHD scratch.

.DESCRIPTION
    Script ini HANYA menyentuh VHD yang dibuatnya sendiri di -WorkDir.
    Partisi Linux live (Z:) tidak pernah dipilih atau di-mount R/W.

    Tahapan:
      1. cek admin, test signing, dan sertifikat uji
      2. bangun VHD scratch berisi partisi ext4 (via tests/scratch_vhd.py)
      3. start ext4drv tanpa AllowWrite -> mount RO
      4. baca file, pastikan write ditolak, lepas VHD, verifikasi hash
      5. set AllowWrite + WriteVolumeUuid khusus UUID scratch
      6. attach ulang -> mount RW, jalankan operasi create/write/append/
         truncate/sparse/rename/delete
      7. lepas VHD, verifikasi metadata + isi via ext4verify/ext4ref

.PARAMETER EnableTestSigning
    Jalankan bcdedit /set testsigning on lalu keluar. Reboot diperlukan.

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1 -EnableTestSigning
#>
[CmdletBinding()]
param(
    [string]$WorkDir = (Join-Path $env:ProgramData 'ext4drv-validation'),
    [string]$DriveLetter = 'S',
    [string]$DriverSys = '',
    [string]$DriverCer = '',
    [switch]$EnableTestSigning,
    [switch]$SkipRw,
    [switch]$KeepArtifacts
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
if (-not $DriverSys) {
    $DriverSys = Join-Path $Root 'driver\x64\Release\ext4drv\ext4drv.sys'
}
if (-not $DriverCer) {
    $DriverCer = Join-Path $Root 'driver\x64\Release\ext4drv.cer'
}
$DriverSys = [IO.Path]::GetFullPath($DriverSys)
$DriverCer = [IO.Path]::GetFullPath($DriverCer)
$WorkDir = [IO.Path]::GetFullPath($WorkDir)
$Vhd = Join-Path $WorkDir 'scratch.vhd'
$MetaPath = Join-Path $WorkDir 'scratch.json'

$LiveUuid = 'd61889ca48a14a0eb367f3bb4c68814b'
$ServiceKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\ext4drv'
$script:ActiveLetter = $null
$script:Attached = $false
$script:ServiceCreated = $false

function Write-Step([string]$Message) {
    Write-Host ""
    Write-Host "=== $Message ===" -ForegroundColor Cyan
}

function Assert-Admin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "Jalankan script ini dari PowerShell Administrator."
    }
}

function Test-TestSigning {
    $text = (& bcdedit.exe /enum '{current}' 2>&1 | Out-String)
    return ($text -match '(?im)^\s*testsigning\s+Yes\s*$')
}

function Set-Policy([bool]$Enable, [string]$Uuid = '') {
    if ($Enable -and -not (Test-Path $ServiceKey)) {
        New-Item -Path $ServiceKey -Force | Out-Null
    }
    if (Test-Path $ServiceKey) {
        if ($Enable) {
            New-ItemProperty -Path $ServiceKey -Name AllowWrite -PropertyType DWord -Value 1 -Force | Out-Null
            New-ItemProperty -Path $ServiceKey -Name WriteVolumeUuid -PropertyType String -Value $Uuid -Force | Out-Null
        } else {
            Remove-ItemProperty -Path $ServiceKey -Name AllowWrite -ErrorAction SilentlyContinue
            Remove-ItemProperty -Path $ServiceKey -Name WriteVolumeUuid -ErrorAction SilentlyContinue
        }
    }
    $parameters = Join-Path $ServiceKey 'Parameters'
    if (Test-Path $parameters) {
        Remove-ItemProperty -Path $parameters -Name AllowWrite -ErrorAction SilentlyContinue
        Remove-ItemProperty -Path $parameters -Name WriteVolumeUuid -ErrorAction SilentlyContinue
    }
}

function Get-DriverState {
    $svc = Get-Service -Name ext4drv -ErrorAction SilentlyContinue
    if (-not $svc) { return 'Missing' }
    return $svc.Status.ToString()
}

function Stop-Driver([int]$TimeoutSec = 20) {
    if (-not (Get-Service -Name ext4drv -ErrorAction SilentlyContinue)) { return }
    & sc.exe stop ext4drv | Out-Null
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    while ((Get-Date) -lt $deadline) {
        if ((Get-DriverState) -eq 'Stopped') { return }
        Start-Sleep -Milliseconds 500
    }
    throw "Driver ext4drv tidak berhenti dalam $TimeoutSec detik (state: $(Get-DriverState))."
}

function Remove-DriverService {
    if (-not (Get-Service -Name ext4drv -ErrorAction SilentlyContinue)) { return }
    try { Stop-Driver } catch { Write-Warning "$_" }
    & sc.exe delete ext4drv | Out-Null
    $script:ServiceCreated = $false
}

function Install-DriverService {
    Remove-DriverService
    & sc.exe create ext4drv type= filesystem start= demand binPath= "`"$DriverSys`"" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "sc create gagal (exit $LASTEXITCODE)."
    }
    $script:ServiceCreated = $true
    & sc.exe start ext4drv | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "sc start gagal (exit $LASTEXITCODE). Cek Event Viewer/Driver Verifier."
    }
    $deadline = (Get-Date).AddSeconds(20)
    while ((Get-Date) -lt $deadline) {
        if ((Get-DriverState) -eq 'Running') { return }
        Start-Sleep -Milliseconds 500
    }
    throw "Driver ext4drv tidak Running (state: $(Get-DriverState))."
}

function Get-NewDiskNumber([int[]]$Before, [int64]$ExpectedSize) {
    $deadline = (Get-Date).AddSeconds(30)
    while ((Get-Date) -lt $deadline) {
        $new = @(Get-Disk | Where-Object { $_.Number -notin $Before })
        foreach ($disk in $new) {
            if ([math]::Abs([int64]$disk.Size - $ExpectedSize) -le 1MB) {
                return [int]$disk.Number
            }
        }
        Start-Sleep -Milliseconds 500
    }
    throw "Disk VHD baru tidak muncul (ukuran yang diharapkan $ExpectedSize byte)."
}

function Get-ScratchPartition([int]$DiskNumber, [int64]$Offset) {
    $deadline = (Get-Date).AddSeconds(20)
    while ((Get-Date) -lt $deadline) {
        $part = Get-Partition -DiskNumber $DiskNumber -ErrorAction SilentlyContinue |
            Where-Object { [int64]$_.Offset -eq $Offset } |
            Select-Object -First 1
        if ($part) { return $part }
        Update-HostStorageCache -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 500
    }
    throw "Partisi ext4 pada offset $Offset tidak terdeteksi."
}

function Get-ScratchVolume([object]$Partition) {
    $deadline = (Get-Date).AddSeconds(20)
    while ((Get-Date) -lt $deadline) {
        $vol = Get-Volume -Partition $Partition -ErrorAction SilentlyContinue
        if ($vol) { return $vol }
        $vol = Get-CimInstance Win32_Volume -ErrorAction SilentlyContinue |
            Where-Object { $_.Capacity -eq $Partition.Size -and $_.DriveType -eq 3 } |
            Select-Object -First 1
        if ($vol) { return $vol }
        Start-Sleep -Milliseconds 500
    }
    throw "Volume scratch tidak muncul."
}

function Get-VolumePath([object]$Volume) {
    if ($Volume.Path) { return [string]$Volume.Path }
    if ($Volume.DeviceID) { return [string]$Volume.DeviceID }
    throw "Volume tidak punya path \\?\Volume{...}."
}

function Convert-DriveLetter([object]$Value) {
    if ($null -eq $Value) { return '' }
    $text = [string]$Value
    if ($text.Length -ge 1) { return $text.Substring(0, 1) }
    return ''
}

function Mount-ScratchVolume([object]$Volume, [object]$Partition, [string]$PreferredLetter) {
    $letter = Convert-DriveLetter $Volume.DriveLetter
    if (-not $letter) {
        $letter = $PreferredLetter
        $target = "${letter}:"
        $volPath = Get-VolumePath $Volume
        & mountvol.exe $target $volPath | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Add-PartitionAccessPath -DiskNumber $Partition.DiskNumber `
                -PartitionNumber $Partition.PartitionNumber `
                -AccessPath $target -ErrorAction Stop
        }
    }

    $script:ActiveLetter = $letter
    $deadline = (Get-Date).AddSeconds(30)
    $last = ''
    while ((Get-Date) -lt $deadline) {
        try {
            $last = (& fsutil.exe fsinfo volumeinfo "${letter}:" 2>&1 | Out-String)
        } catch {
            $last = "$_"
        }
        if ($last -match '(?i)ext4') {
            return $letter
        }
        Start-Sleep -Milliseconds 500
    }
    throw "Volume ${letter}: tidak dikenali ext4drv. Output fsutil:`n$last"
}

function Dismount-ScratchVolume {
    if (-not $script:ActiveLetter) { return }
    $target = "$($script:ActiveLetter):"
    & mountvol.exe $target /p | Out-Null
    Start-Sleep -Milliseconds 500
    if (Test-Path "$target\") {
        try {
            $part = Get-Partition -DriveLetter $script:ActiveLetter -ErrorAction Stop
            Remove-PartitionAccessPath -DiskNumber $part.DiskNumber `
                -PartitionNumber $part.PartitionNumber `
                -AccessPath $target -ErrorAction SilentlyContinue
        } catch {
            Write-Warning "Gagal melepas mount point ${target}: $_"
        }
    }
    $script:ActiveLetter = $null
}

function Mount-ScratchVhd([object]$Meta) {
    if ($script:Attached) { throw "VHD sudah ter-attach." }
    $before = @(Get-Disk | Select-Object -ExpandProperty Number)
    Mount-DiskImage -ImagePath $Vhd -StorageType VHD -ErrorAction Stop | Out-Null
    $script:Attached = $true
    try {
        $diskNumber = Get-NewDiskNumber -Before $before -ExpectedSize ([int64]$Meta.disk_size)
        $disk = Get-Disk -Number $diskNumber
        if ($disk.IsOffline) { Set-Disk -Number $diskNumber -IsOffline $false }
        if ($disk.IsReadOnly) { Set-Disk -Number $diskNumber -IsReadOnly $false }
        $part = Get-ScratchPartition -DiskNumber $diskNumber -Offset ([int64]$Meta.partition_offset)
        if ([int64]$part.Size -ne [int64]$Meta.partition_size) {
            throw "Ukuran partisi salah: $($part.Size) != $($Meta.partition_size)."
        }
        $vol = Get-ScratchVolume -Partition $part
        return @{ DiskNumber = $diskNumber; Partition = $part; Volume = $vol }
    } catch {
        throw
    }
}

function Dismount-ScratchVhd {
    if (-not $script:Attached) { return }
    Dismount-ScratchVolume
    try { Stop-Driver } catch { Write-Warning "Stop driver sebelum detach: $_" }
    try {
        Dismount-DiskImage -ImagePath $Vhd -ErrorAction Stop | Out-Null
        $script:Attached = $false
    } catch {
        throw "Gagal melepas VHD: $_. Pastikan tidak ada handle terbuka."
    }
}

function Assert-ReadOnly([string]$Letter) {
    $root = "${Letter}:\"
    $hello = [IO.File]::ReadAllText((Join-Path $root 'hello.txt'))
    if ($hello -notmatch 'scratch VHD') { throw "Isi hello.txt tidak sesuai." }

    $big = [IO.File]::ReadAllBytes((Join-Path $root 'big.bin'))
    if ($big.Length -ne 300000) { throw "Panjang big.bin salah: $($big.Length)." }
    if ($big[0] -ne 7 -or $big[299999] -ne (([int64]299999 * 31 + 7) -band 0xFF)) {
        throw "Pola big.bin tidak sesuai."
    }

    $nested = [IO.File]::ReadAllText((Join-Path $root 'dir\nested.txt'))
    if ($nested.Trim() -ne 'nested content') { throw "Isi nested.txt tidak sesuai." }

    # Symlink ext4 harus tampil sebagai reparse point dan bisa dibaca lewat
    # FSCTL_GET_REPARSE_POINT. Target absolut dinormalisasi driver menjadi
    # path relatif terhadap direktori induk symlink.
    foreach ($linkName in @('link-hello.txt', 'dir\link-nested.txt')) {
        $link = Join-Path $root $linkName
        $attrs = [IO.File]::GetAttributes($link)
        if (($attrs -band [IO.FileAttributes]::ReparsePoint) -eq 0) {
            throw "$linkName tidak ditandai sebagai reparse point."
        }
        $query = & fsutil.exe reparsepoint query $link 2>&1
        if ($LASTEXITCODE -ne 0) {
            throw "FSCTL_GET_REPARSE_POINT gagal untuk $linkName : $query"
        }
        $text = ($query | Out-String)
        if ($linkName -like '*nested*') {
            if ($text -notmatch 'nested\.txt') {
                throw "Target reparse point $linkName tidak berisi nested.txt: $text"
            }
        } elseif ($text -notmatch 'hello\.txt') {
            throw "Target reparse point $linkName tidak berisi hello.txt: $text"
        }
    }

    # CreateFile tanpa FILE_OPEN_REPARSE_POINT harus mengikuti symlink
    # (STATUS_REPARSE) dan membaca isi target, bukan daftar nama target.
    $throughHello = [IO.File]::ReadAllText((Join-Path $root 'link-hello.txt'))
    if ($throughHello -notmatch 'scratch VHD') {
        throw "Baca melalui link-hello.txt tidak mengikuti symlink."
    }
    $throughNested = [IO.File]::ReadAllText((Join-Path $root 'dir\link-nested.txt'))
    if ($throughNested.Trim() -ne 'nested content') {
        throw "Baca melalui dir\link-nested.txt tidak mengikuti symlink."
    }

    # Symlink direktori pada komponen tengah: dirlink -> dir harus diikuti
    # saat membuka dirlink\nested.txt dan dirlink\link-nested.txt.
    $throughDirLink = [IO.File]::ReadAllText((Join-Path $root 'dirlink\nested.txt'))
    if ($throughDirLink.Trim() -ne 'nested content') {
        throw "Baca melalui dirlink\nested.txt tidak mengikuti symlink direktori."
    }
    $throughDirLinkNested = [IO.File]::ReadAllText((Join-Path $root 'dirlink\link-nested.txt'))
    if ($throughDirLinkNested.Trim() -ne 'nested content') {
        throw "Baca melalui dirlink\link-nested.txt tidak mengikuti symlink direktori."
    }

    # Trailing separator pada symlink: driver mengembalikan STATUS_REPARSE
    # dengan Reserved = 2 byte agar separator ikut diteruskan ke target.
    $dirTail = & cmd.exe /d /c "dir /b `"$root\dirlink\`" 2>&1"
    if ($LASTEXITCODE -ne 0) {
        throw "Listing dirlink\ dengan trailing separator gagal: $dirTail"
    }
    if (($dirTail -join "`n") -notmatch 'nested\.txt') {
        throw "Trailing separator pada dirlink tidak diteruskan ke target."
    }

    $probe = Join-Path $root 'ro-probe.txt'
    $failed = $false
    try {
        [IO.File]::WriteAllText($probe, 'should not be written')
    } catch {
        $failed = $true
    }
    if (-not $failed) { throw "Mount RO menerima operasi tulis." }
    if (Test-Path -LiteralPath $probe) { throw "Mount RO membuat ro-probe.txt." }
    Write-Host "RO OK: baca berhasil, write ditolak."
}

function Invoke-RwOperations([string]$Letter) {
    $root = "${Letter}:\"
    $utf8 = New-Object System.Text.UTF8Encoding($false)

    [IO.File]::WriteAllText((Join-Path $root 'rw-probe.txt'), 'probe', $utf8)
    if (-not (Test-Path -LiteralPath (Join-Path $root 'rw-probe.txt'))) {
        throw "Mount RW tidak bisa membuat file."
    }
    Remove-Item -LiteralPath (Join-Path $root 'rw-probe.txt') -Force

    # Hard link: dua nama, satu inode; hapus satu nama tidak menghapus data.
    $hlSource = Join-Path $root 'rw-hardlink.txt'
    $hlAlias = Join-Path $root 'rw-hardlink-alias.txt'
    [IO.File]::WriteAllText($hlSource, "hardlink`n", $utf8)
    & fsutil.exe hardlink create $hlAlias $hlSource | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "fsutil hardlink create gagal." }
    if ([IO.File]::ReadAllText($hlAlias, $utf8) -ne "hardlink`n") {
        throw "Isi hard link salah."
    }
    Remove-Item -LiteralPath $hlAlias -Force
    if (-not (Test-Path -LiteralPath $hlSource)) {
        throw "Menghapus alias ikut menghapus inode hard link."
    }
    if ([IO.File]::ReadAllText($hlSource, $utf8) -ne "hardlink`n") {
        throw "Isi sumber hard link berubah setelah alias dihapus."
    }
    Remove-Item -LiteralPath $hlSource -Force

    # Hardlink relatif: nama relatif terhadap direktori kerja. Win32 mungkin
    # mengirim RootDirectory + FileName relatif; driver mendukung keduanya.
    $hlRelSource = Join-Path $root 'rw-hardlink-rel-source.txt'
    $hlRelAlias = Join-Path $root 'rw-hardlink-rel-alias.txt'
    [IO.File]::WriteAllText($hlRelSource, "hardlink-relative`n", $utf8)
    Push-Location $root
    try {
        & fsutil.exe hardlink create 'rw-hardlink-rel-alias.txt' 'rw-hardlink-rel-source.txt' | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "hardlink relatif gagal." }
    } finally {
        Pop-Location
    }
    if ([IO.File]::ReadAllText($hlRelAlias, $utf8) -ne "hardlink-relative`n") {
        throw "Isi hardlink relatif salah."
    }

    # Hardlink dengan tujuan melalui symlink direktori: resolver driver harus
    # mengikuti dirlink -> dir sehingga alias dibuat di /dir.
    $hlDirSource = Join-Path $root 'rw-hardlink-dirlink.txt'
    [IO.File]::WriteAllText($hlDirSource, "hardlink-dirlink`n", $utf8)
    $hlDirAlias = Join-Path $root 'dirlink\rw-hardlink-in-dir.txt'
    & fsutil.exe hardlink create $hlDirAlias $hlDirSource | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "hardlink lewat dirlink gagal." }
    if ([IO.File]::ReadAllText((Join-Path $root 'dir\rw-hardlink-in-dir.txt'), $utf8) -ne "hardlink-dirlink`n") {
        throw "Isi hardlink lewat dirlink salah."
    }

    # Rename dengan tujuan melalui symlink direktori: FileRenameInformation
    # membawa path lengkap sehingga resolver engine mengikuti dirlink.
    $renameSrc = Join-Path $root 'rw-rename-src.txt'
    $renameDst = Join-Path $root 'dirlink\rw-rename-dst.txt'
    [IO.File]::WriteAllText($renameSrc, "renamed-through-dirlink`n", $utf8)
    Move-Item -LiteralPath $renameSrc -Destination $renameDst
    if (Test-Path -LiteralPath $renameSrc) { throw "Sumber rename masih ada." }
    if ([IO.File]::ReadAllText((Join-Path $root 'dir\rw-rename-dst.txt'), $utf8) -ne "renamed-through-dirlink`n") {
        throw "Isi hasil rename lewat dirlink salah."
    }

    New-Item -ItemType Directory -Path (Join-Path $root 'rwdir') | Out-Null
    $created = Join-Path $root 'rwdir\created.txt'
    [IO.File]::WriteAllText($created, "created`n", $utf8)
    [IO.File]::AppendAllText($created, "appended`n", $utf8)
    Move-Item -LiteralPath $created -Destination (Join-Path $root 'rwdir\renamed.txt')
    Rename-Item -LiteralPath (Join-Path $root 'rwdir') -NewName 'rwrenamed'

    $renamed = Join-Path $root 'rwrenamed\renamed.txt'
    $text = [IO.File]::ReadAllText($renamed, $utf8)
    if ($text -ne "created`nappended`n") { throw "Isi hasil append/rename salah: $text" }

    $big = New-Object byte[] 131072
    for ($i = 0; $i -lt $big.Length; $i++) {
        $big[$i] = [byte](($i * 17 + 3) -band 0xFF)
    }
    $bigPath = Join-Path $root 'rw-big.bin'
    [IO.File]::WriteAllBytes($bigPath, $big)
    $stream = [IO.File]::Open($bigPath, [IO.FileMode]::Open,
        [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
    try {
        $stream.SetLength(120000)
        $stream.SetLength(140000)
        $stream.Flush($true)
    } finally {
        $stream.Dispose()
    }
    $grown = [IO.File]::ReadAllBytes($bigPath)
    if ($grown.Length -ne 140000) { throw "Truncate/grow menghasilkan $($grown.Length) byte." }
    if ($grown[119999] -ne $big[119999]) { throw "Byte terakhir area data salah." }
    if ($grown[120000] -ne 0 -or $grown[139999] -ne 0) { throw "Area grow tidak berisi nol." }

    $sparsePath = Join-Path $root 'rw-sparse.bin'
    $stream = [IO.File]::Open($sparsePath, [IO.FileMode]::Create,
        [IO.FileAccess]::Write, [IO.FileShare]::None)
    try {
        [void]$stream.Seek(500000, [IO.SeekOrigin]::Begin)
        $stream.WriteByte([byte]0xAB)
        $stream.Flush($true)
    } finally {
        $stream.Dispose()
    }
    if ((Get-Item -LiteralPath $sparsePath).Length -ne 500001) {
        throw "Ukuran sparse file salah."
    }

    # Baca lewat symlink awal (dibuat ext4ref) harus mengikuti target.
    if ([IO.File]::ReadAllText((Join-Path $root 'link-hello.txt'), $utf8) -notmatch 'scratch VHD') {
        throw "Baca melalui link-hello.txt tidak mengikuti symlink."
    }
    if ([IO.File]::ReadAllText((Join-Path $root 'dir\link-nested.txt'), $utf8).Trim() -ne 'nested content') {
        throw "Baca melalui dir\link-nested.txt tidak mengikuti symlink."
    }

    # FSCTL_SET_REPARSE_POINT: mklink harus membuat symlink ext4 baru.
    # Target relatif disimpan apa adanya; target absolut pada volume yang
    # sama dikonversi menjadi path absolut ext4. mklink /D belum didukung
    # karena representasi ext4 symlink bukan direktori.
    $symTarget = Join-Path $root 'rw-symlink-target.txt'
    [IO.File]::WriteAllText($symTarget, "symlink-target`n", $utf8)
    $relLink = Join-Path $root 'rw-link-relative.txt'
    & cmd.exe /c "mklink `"$relLink`" `"rw-symlink-target.txt`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mklink target relatif gagal." }
    $absLink = Join-Path $root 'rw-link-absolute.txt'
    & cmd.exe /c "mklink `"$absLink`" `"$symTarget`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mklink target absolut gagal." }

    foreach ($entry in @(
            @{ Link = $relLink; Needle = 'rw-symlink-target\.txt' },
            @{ Link = $absLink; Needle = 'rw-symlink-target\.txt' })) {
        $query = & fsutil.exe reparsepoint query $entry.Link 2>&1
        if ($LASTEXITCODE -ne 0 -or
            (($query | Out-String) -notmatch $entry.Needle)) {
            throw "Reparse point hasil mklink tidak sesuai untuk $($entry.Link): $query"
        }
    }
    if ([IO.File]::ReadAllText($symTarget, $utf8) -ne "symlink-target`n") {
        throw "Target symlink berubah setelah mklink."
    }

    # Baca melalui symlink hasil mklink harus mengikuti target.
    if ([IO.File]::ReadAllText($relLink, $utf8) -ne "symlink-target`n") {
        throw "Baca melalui symlink relatif tidak mengikuti target."
    }
    if ([IO.File]::ReadAllText($absLink, $utf8) -ne "symlink-target`n") {
        throw "Baca melalui symlink absolut tidak mengikuti target."
    }

    # Open normal dengan write/overwrite harus mengikuti symlink dan menulis
    # ke target, bukan ke inode symlink.
    $writeTarget = Join-Path $root 'rw-link-write-target.txt'
    [IO.File]::WriteAllText($writeTarget, "before`n", $utf8)
    $writeLink = Join-Path $root 'rw-link-write.txt'
    & cmd.exe /c "mklink `"$writeLink`" `"rw-link-write-target.txt`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mklink target tulis gagal." }
    [IO.File]::WriteAllText($writeLink, "through-link`n", $utf8)
    if ([IO.File]::ReadAllText($writeTarget, $utf8) -ne "through-link`n") {
        throw "Menulis melalui symlink tidak menulis ke target."
    }
    if ([IO.File]::ReadAllText($writeLink, $utf8) -ne "through-link`n") {
        throw "Membaca kembali melalui symlink tulis tidak sesuai."
    }

    # FSCTL_SET_REPARSE_POINT pada direktori kosong: mklink /D mengubah
    # direktori menjadi symlink ext4 pada inode yang sama (bukan file).
    $dirLink = Join-Path $root 'rw-dirlink'
    & cmd.exe /c "mklink /D `"$dirLink`" `"dir`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mklink /D gagal." }
    $query = & fsutil.exe reparsepoint query $dirLink 2>&1
    if ($LASTEXITCODE -ne 0 -or (($query | Out-String) -notmatch 'dir')) {
        throw "Reparse point directory symlink tidak sesuai: $query"
    }
    if ([IO.File]::ReadAllText((Join-Path $root 'rw-dirlink\nested.txt'), $utf8).Trim() -ne 'nested content') {
        throw "Baca melalui rw-dirlink tidak mengikuti symlink direktori."
    }

    # FSCTL_DELETE_REPARSE_POINT: symlink berubah menjadi file reguler kosong
    # pada inode yang sama; fsutil membuka handle dengan
    # FILE_OPEN_REPARSE_POINT.
    $delLink = Join-Path $root 'rw-link-delete.txt'
    & cmd.exe /c "mklink `"$delLink`" `"rw-symlink-target.txt`"" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "mklink target hapus gagal." }
    & fsutil.exe reparsepoint delete $delLink | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "FSCTL_DELETE_REPARSE_POINT gagal." }
    $delAttrs = [IO.File]::GetAttributes($delLink)
    if (($delAttrs -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "rw-link-delete.txt masih reparse point setelah delete."
    }
    if ((Get-Item -LiteralPath $delLink).Length -ne 0) {
        throw "rw-link-delete.txt bukan file kosong setelah delete."
    }

    [IO.File]::WriteAllText((Join-Path $root 'rw-temp.txt'), 'temp', $utf8)
    Remove-Item -LiteralPath (Join-Path $root 'rw-temp.txt') -Force

    New-Item -ItemType Directory -Path (Join-Path $root 'rw-del') | Out-Null
    [IO.File]::WriteAllText((Join-Path $root 'rw-del\x.txt'), 'x', $utf8)
    Remove-Item -LiteralPath (Join-Path $root 'rw-del') -Recurse -Force
    if (Test-Path -LiteralPath (Join-Path $root 'rw-del')) {
        throw "Direktori rw-del tidak terhapus."
    }

    $names = @(Get-ChildItem -LiteralPath $root -Force | Select-Object -ExpandProperty Name)
    Write-Host ("RW OK: " + ($names -join ', '))
}

function Invoke-ExtractAndVerify([string]$Mode, [string]$ImagePath, [string]$ExpectSha) {
    & python (Join-Path $Root 'tests\scratch_vhd.py') extract --vhd $Vhd --out $ImagePath | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Ekstraksi partisi gagal." }
    $pyArgs = @((Join-Path $Root 'tests\verify_scratch_rw.py'),
                '--image', $ImagePath, '--mode', $Mode)
    if ($ExpectSha) { $pyArgs += @('--expect-sha', $ExpectSha) }
    & python @pyArgs
    if ($LASTEXITCODE -ne 0) { throw "Verifikasi $Mode gagal." }
}

# ------------------------------------------------------------------ main

Assert-Admin
if (-not (Test-Path $DriverSys)) { throw "Driver belum dibuild: $DriverSys" }
if (-not (Test-Path $DriverCer)) { throw "Sertifikat tidak ada: $DriverCer" }

if (-not (Test-TestSigning)) {
    if ($EnableTestSigning) {
        & bcdedit.exe /set testsigning on | Out-Null
        Write-Host "Test signing diaktifkan. Reboot Windows lalu jalankan ulang script ini." -ForegroundColor Yellow
        exit 3
    }
    throw "Test signing belum aktif. Jalankan script ini dengan -EnableTestSigning lalu reboot."
}

Write-Step "Persiapan"
New-Item -ItemType Directory -Path $WorkDir -Force | Out-Null
if (-not (Get-Command python -ErrorAction SilentlyContinue)) {
    throw "python tidak ditemukan di PATH."
}
if (Test-Path $Vhd) {
    try {
        Dismount-DiskImage -ImagePath $Vhd -ErrorAction SilentlyContinue | Out-Null
    } catch {
        Write-Warning "VHD lama mungkin masih ter-attach: $_"
    }
}
& certutil.exe -addstore -f Root $DriverCer | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Gagal memasang sertifikat uji ke Root." }
& certutil.exe -addstore -f TrustedPublisher $DriverCer | Out-Null
if ($LASTEXITCODE -ne 0) { throw "Gagal memasang sertifikat uji ke TrustedPublisher." }

Set-Policy $false
try {
    Write-Step "Bangun VHD scratch"
    & python (Join-Path $Root 'tests\scratch_vhd.py') build --vhd $Vhd --json $MetaPath | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "Pembuatan VHD scratch gagal." }
    $meta = Get-Content -LiteralPath $MetaPath -Raw | ConvertFrom-Json
    if ($meta.uuid -eq $LiveUuid) { throw "UUID scratch tidak boleh sama dengan partisi live." }
    if ([int64]$meta.disk_size -le 0 -or [int64]$meta.partition_size -le 0) {
        throw "Metadata VHD tidak valid."
    }

    Write-Step "Start driver (read-only)"
    Install-DriverService
    $mounted = Mount-ScratchVhd -Meta $meta
    $letter = Mount-ScratchVolume -Volume $mounted.Volume -Partition $mounted.Partition -PreferredLetter $DriveLetter
    Assert-ReadOnly -Letter $letter

    Write-Step "Lepas VHD, verifikasi mount RO"
    Dismount-ScratchVhd
    Invoke-ExtractAndVerify -Mode 'ro' -ImagePath (Join-Path $WorkDir 'ro-part.img') `
        -ExpectSha ([string]$meta.partition_sha256)

    if (-not $SkipRw) {
        Write-Step "Aktifkan R/W hanya untuk UUID scratch"
        Set-Policy $true -Uuid ([string]$meta.uuid)
        Install-DriverService
        $mounted = Mount-ScratchVhd -Meta $meta
        $letter = Mount-ScratchVolume -Volume $mounted.Volume -Partition $mounted.Partition -PreferredLetter $DriveLetter
        Write-Host "Volume R/W: ${letter}: (UUID $($meta.uuid))"
        Invoke-RwOperations -Letter $letter

        Write-Step "Lepas VHD, verifikasi hasil R/W"
        Dismount-ScratchVhd
        Set-Policy $false
        Invoke-ExtractAndVerify -Mode 'rw' -ImagePath (Join-Path $WorkDir 'rw-part.img')
        Write-Host "SEMUA VALIDASI RUNTIME LULUS." -ForegroundColor Green
    } else {
        Write-Host "RO saja; fase R/W dilewati (-SkipRw)." -ForegroundColor Yellow
    }
}
finally {
    Set-Policy $false
    try { Dismount-ScratchVhd } catch { Write-Warning "Cleanup VHD: $_" }
    try { Remove-DriverService } catch { Write-Warning "Cleanup service: $_" }
    if (-not $KeepArtifacts) {
        Remove-Item -LiteralPath $WorkDir -Recurse -Force -ErrorAction SilentlyContinue
    } else {
        Write-Host "Artefak disimpan di $WorkDir"
    }
}
