<#
.SYNOPSIS
  Full image backup of the phone's Android (ArtisanROM or anything else),
  so Restore-Android.ps1 can put it back exactly as it was. Phone in TWRP.

.DESCRIPTION
  Saves every partition the phone exposes by name, streamed over USB to
  D:\woa\backups\android-*:
  boot (with root/KernelSU/Magisk), super (system/vendor/product), userdata
  (apps, settings, /data/adb modules such as Play Integrity fixes, your
  files), metadata (the encryption metadata userdata needs), uh, recovery,
  dtbo, vbmeta, EFS and the rest. It also saves the partition table of every
  UFS LUN.

  Only the 64 KiB blocks that hold data are sent, each with a CRC-32 made on
  the phone (with the CPU's CRC instructions) and checked on the PC as it
  arrives, plus a digest of the whole partition: a finished backup is known
  to be bit-exact. Partitions over 4 GiB go as several 4 GiB parts, and 4
  parts travel at once (-Parallel): adb multiplexes them over the one USB
  link, which a single stream can't fill.

  userdata is saved raw, still encrypted. That is what keeps everything
  intact, but it also means:
    - it only restores to THIS phone (the keys live in its security chip);
    - you can't open single files from it. Copy photos etc. separately.

  The helper bin/r8s-sparse trims /data's free space first, so the free
  space of userdata reads as zeros and isn't sent.
#>
param(
    [string]$OutDir = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })\backups",
    [switch]$SkipPcVerify,      # kept for old command lines: the check now runs during the copy
    [int]$Parallel = 4,
    [int]$ChunkKB = 64,
    [switch]$Force,
    [switch]$Fresh      # don't resume an unfinished backup; start a new folder
)
. "$PSScriptRoot\Common.ps1"
. "$PSScriptRoot\AdbStream.ps1"

$bl = Assert-R8sInRecovery
if ($OutDir -match '^[Cc]:' -and -not $env:WOA_ROOT) { throw "Refusing to write a multi-GB backup to C:. Use D:\woa\backups." }

$missing = Invoke-PhoneShell "for t in dd blockdev readlink; do command -v `$t >/dev/null 2>&1 || echo `$t; done"
if ($missing) { throw "TWRP is missing: $($missing -replace "`n", ', '). This TWRP build can't run the backup." }

# Resume the newest unfinished backup of this bootloader unless -Fresh.
$dest = $null
$done = @{}
if (-not $Fresh) {
    $dest = Get-ChildItem $OutDir -Directory -Filter "android-$bl-*" -ErrorAction SilentlyContinue |
        Where-Object { -not (Test-Path (Join-Path $_.FullName "manifest.json")) -and (Test-Path (Join-Path $_.FullName "progress.json")) } |
        Sort-Object Name | Select-Object -Last 1 -ExpandProperty FullName
}
if ($dest) {
    $list = Get-Content (Join-Path $dest "progress.json") -Raw | ConvertFrom-Json   # PS 5.1: assign first, so the array enumerates
    foreach ($r in $list) {
        if ($null -eq $r.Start) { continue }          # progress of the old (gzip) format: redo
        $f = Join-Path $dest $r.File
        if ((Test-Path $f) -and (Get-Item $f).Length -eq [int64]$r.Bytes) { $done[$r.File] = $r }
    }
    Write-Host "Resuming $dest ($($done.Count) parts already done and checked)." -ForegroundColor Cyan
} else {
    $stamp = Get-Date -Format "yyyyMMdd-HHmmss"
    $dest = Join-Path $OutDir "android-$bl-$stamp"
}
New-Item -ItemType Directory -Force -Path $dest | Out-Null
Invoke-PhoneShell "getprop" | Set-Content (Join-Path $dest "getprop.txt")
Invoke-PhoneShell "ls -l /dev/block/by-name/" | Set-Content (Join-Path $dest "by-name.txt")

# ---- trim + size estimate (while /data is still mounted) ------------------
Install-SparseHelper
$isMounted = { (Invoke-PhoneShell "grep -q ' /data ' /proc/mounts && echo yes || echo no") -eq "yes" }
if (-not (& $isMounted)) { Invoke-PhoneShell "mount /data 2>/dev/null; true" | Out-Null }
$dataUsedKB = 0
if (& $isMounted) {
    # Tell the storage which blocks are free, so they read back as zeros and
    # aren't copied. Safe: only unused space is affected.
    $trim = Invoke-PhoneShell "/tmp/r8s-sparse trim /data 2>&1; true"
    Write-Host "Trim /data: $trim"
    $df = Invoke-PhoneShell "df -k /data | tail -n 1"
    $f = $df.Trim() -split "\s+"
    if ($f.Count -ge 3 -and $f[2] -match '^\d+$') { $dataUsedKB = [int64]$f[2] }
    Write-Host ("/data in use: {0}" -f (Format-Size ($dataUsedKB * 1KB)))
} else {
    Write-Warning "TWRP can't mount /data, so free space can't be trimmed first. The scan below shows how much would be copied."
}

$still = Dismount-PhoneFilesystems
if ($still) { Write-Warning "Still mounted: $($still -join ', '). The backup should still be fine since TWRP isn't writing, but if a later restore won't boot, reboot TWRP, don't decrypt, and back up again." }

$parts = @(Get-PhonePartitions | Where-Object Size -gt 0 | Sort-Object Size)
# TWRP also lists whole UFS LUNs by name (sda, sdd, ...). A LUN that has its own
# partitions is already covered by them; copying it too would save the whole
# 128 GB disk a second time. Keep only LUNs without partitions (boot LUNs).
$skipped = @()
$parts = @($parts | Where-Object {
    if ($_.Node -match '^/dev/block/(sd[a-z])$') {
        $hasParts = (Invoke-PhoneShell "[ -b /dev/block/$($Matches[1])1 ] && echo yes || echo no") -eq "yes"
        if ($hasParts) { $script:skipped += $_.Name; return $false }
    }
    return $true
})
foreach ($n in $skipped) {
    Write-Host "skip $n (whole disk; its partitions are saved one by one)"
    foreach ($old in "$n.img.gz", "$n.sparse") { if ($dest) { Remove-Item (Join-Path $dest $old) -ErrorAction SilentlyContinue } }
}
if (-not ($parts | Where-Object Name -eq "userdata")) {
    if (-not $Force) { throw "No 'userdata' partition. If the phone is still partitioned for Windows (esp/win), Android isn't installed. Use -Force to back up anyway." }
}
$rawTotal = ($parts | Measure-Object Size -Sum).Sum
$userdataSize = ($parts | Where-Object { $_.Name -eq "userdata" } | Select-Object -First 1).Size
$estimate = $rawTotal - $userdataSize + [math]::Max($dataUsedKB * 1KB, 0) + 2GB
$drive = Get-PSDrive -Name ($dest.Substring(0, 1))
Write-Host ("{0} partitions, {1} raw. Expected backup size: about {2} or less. Free on {3}: {4}" -f `
    $parts.Count, (Format-Size $rawTotal), (Format-Size $estimate), $drive.Name, (Format-Size $drive.Free))
if ($drive.Free -lt $estimate -and -not $Force) { throw "Not enough free space on $($drive.Name):. Free some up or use -Force." }

# ---- partition tables ------------------------------------------------------
$luns = @()
foreach ($lun in "sda","sdb","sdc","sdd","sde","sdf","sdg","sdh") {
    if ((Invoke-PhoneShell "[ -b /dev/block/$lun ] && echo yes || echo no") -ne "yes") { continue }
    $ss = [int](Invoke-PhoneShell "blockdev --getss /dev/block/$lun")
    $bytes = [int64](Invoke-PhoneShell "blockdev --getsize64 /dev/block/$lun")
    $sectors = [int64]($bytes / $ss)
    $n = [int64][math]::Min(64, $sectors)
    foreach ($which in "head", "tail") {
        $skip = if ($which -eq "head") { 0 } else { $sectors - $n }
        Invoke-PhoneShell "dd if=/dev/block/$lun of=/tmp/r8s_gpt.bin bs=$ss skip=$skip count=$n 2>/dev/null" | Out-Null
        Invoke-Adb pull /tmp/r8s_gpt.bin (Join-Path $dest "gpt_${lun}_$which.bin") | Out-Null
    }
    Invoke-PhoneShell "rm -f /tmp/r8s_gpt.bin" | Out-Null
    $layout = Get-GptLayout ([IO.File]::ReadAllBytes((Join-Path $dest "gpt_${lun}_head.bin"))) $ss
    Write-Host ("GPT {0}: {1}" -f $lun, $(if ($layout) { "saved" } else { "no GPT (boot LUN), saved raw" }))
    $luns += [pscustomobject]@{ Name = $lun; SectorSize = $ss; Bytes = $bytes; SavedSectors = $n; HasGpt = [bool]$layout }
}

# ---- partitions ------------------------------------------------------------
# One job per partition, or per 4 GiB part of a big one. Biggest first, so the long ones
# start early and the small ones fill the gaps.
$PartBytes = 4GB
$jobs = @()
$kept = @()
foreach ($p in $parts) {
    foreach ($old in "$($p.Name).img.gz", "$($p.Name).sparse") { Remove-Item (Join-Path $dest $old) -ErrorAction SilentlyContinue }
    $count = [int][math]::Ceiling($p.Size / $PartBytes)
    $pp = @()
    for ($k = 0; $k -lt $count; $k++) {
        $start = [int64]$k * $PartBytes
        $len = [math]::Min($PartBytes, $p.Size - $start)
        $file = if ($count -eq 1) { "$($p.Name).r8s" } else { "$($p.Name).$k.r8s" }
        $pp += [pscustomobject]@{ File = $file; Start = $start; Len = $len }
    }
    # (TWRP's adbd has no separate stderr for exec-out: anything the helper prints there would land
    # in the data stream, so it goes to /dev/null; a helper failure shows as a cut-off stream.)
    # Resume whole partitions only: parts of one partition saved on both sides of an Android
    # boot (the phone may have been started in between) would not fit together.
    $all = @($pp | Where-Object { $done.ContainsKey($_.File) -and [int64]$done[$_.File].Start -eq $_.Start -and [int64]$done[$_.File].Length -eq $_.Len })
    if ($all.Count -eq $pp.Count) { foreach ($x in $pp) { $kept += $done[$x.File] }; continue }
    if ($all.Count -gt 0) { Write-Host "  $($p.Name): only $($all.Count) of $($pp.Count) parts were saved last time; saving it again from the start" }
    foreach ($x in $pp) {
        $jobs += New-R8sJob $x.File "dump" "/tmp/r8s-sparse dump $($p.Node) $ChunkKB $($x.Start) $($x.Len) 2>/dev/null" (Join-Path $dest $x.File) $x.Start $x.Len
    }
}
$jobs = @($jobs | Sort-Object Length -Descending)
Write-Host ("{0} parts to copy ({1} already done), {2} at a time." -f $jobs.Count, $kept.Count, $Parallel)
Write-Host ("Phone CRC: {0}" -f (Invoke-PhoneShell "/tmp/r8s-sparse crc"))

$results = [System.Collections.ArrayList]@($kept)
$nodeOf = @{}; $sizeOf = @{}
foreach ($p in $parts) { $nodeOf[$p.Name] = $p.Node; $sizeOf[$p.Name] = $p.Size }
$saveProgress = {
    param($j)
    $name = $j.Name -replace '(\.\d+)?\.r8s$', ''
    [void]$results.Add([pscustomobject]@{ Name = $name; Node = $nodeOf[$name]; Size = $sizeOf[$name]; File = $j.Name;
                                          Start = $j.Start; Length = $j.Length; Digest = $j.Digest; NonZero = $j.NonZero;
                                          Chunks = $j.Chunks; Bytes = (Get-Item $j.File).Length })
    ConvertTo-Json -InputObject @($results) -Depth 3 | Set-Content (Join-Path $dest "progress.json")
}
$swAll = [Diagnostics.Stopwatch]::StartNew()
$expect = $rawTotal - $userdataSize + [math]::Max($dataUsedKB * 1KB, 0)
try {
    $null = Invoke-R8sJobs $jobs $Parallel "Backing up" $expect $saveProgress
} catch {
    if ((Invoke-AdbRaw @("get-state")).Out -ne "recovery") {
        throw ("The phone disconnected during the backup. Nothing on the phone was changed. " +
               "Plug it back in, boot TWRP, and run .\Backup-Android.ps1 again: it continues where it stopped.")
    }
    throw "Backup stopped: $($_.Exception.Message). Run .\Backup-Android.ps1 again: finished parts are kept."
}

# One entry per partition, with its parts.
$entries = @()
foreach ($p in $parts) {
    $pieces = @($results | Where-Object Name -eq $p.Name | Sort-Object { [int64]$_.Start })
    $covered = ($pieces | Measure-Object Length -Sum).Sum
    if ($covered -ne $p.Size) { throw "$($p.Name): the saved parts cover $covered of $($p.Size) bytes." }
    $nz = ($pieces | Measure-Object NonZero -Sum).Sum
    $entries += [pscustomobject]@{ Name = $p.Name; Node = $p.Node; Size = $p.Size; Format = "r8s2"; ChunkKB = $ChunkKB;
                                   NonZero = $nz; Pieces = @($pieces | ForEach-Object { [pscustomobject]@{ File = $_.File; Start = $_.Start; Length = $_.Length; Digest = $_.Digest; Bytes = $_.Bytes } }) }
    Write-Host ("  {0,-16} {1,10} -> {2,10}" -f $p.Name, (Format-Size $p.Size), (Format-Size $nz))
}
$ud = $entries | Where-Object Name -eq "userdata"
if ($ud -and $dataUsedKB -gt 0 -and $ud.NonZero -gt (3 * $dataUsedKB * 1KB + 4GB)) {
    Write-Warning ("userdata sent {0} of blocks but holds only {1} of files: the trim didn't reach the storage, so this backup is bigger than it needs to be (still complete)." -f (Format-Size $ud.NonZero), (Format-Size ($dataUsedKB * 1KB)))
}
$results = $entries

$manifest = [pscustomobject]@{
    Format     = 2
    Created    = (Get-Date).ToString("s")
    Bootloader = $bl
    Device     = $script:Device
    Partitions = $results
    Luns       = $luns
}
$manifest | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $dest "manifest.json")
Invoke-PhoneShell "mount /data 2>/dev/null; true" | Out-Null   # so TWRP shows the storage size again

$total = ($results | ForEach-Object { $_.Pieces } | Measure-Object Bytes -Sum).Sum
Write-Host ("`nBackup complete: {0}`n{1} partitions, {2} on disk, took {3:hh\:mm\:ss}." -f $dest, $results.Count, (Format-Size $total), $swAll.Elapsed)
Write-Host "Restore with: .\Restore-Android.ps1   (phone in TWRP)"
Write-Host "Keep a second copy of this folder somewhere else."
