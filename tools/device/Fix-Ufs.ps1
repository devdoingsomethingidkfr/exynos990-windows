<#
.SYNOPSIS
  Repair INACCESSIBLE_BOOT_DEVICE after a driver install that crashed half-way: the registry names an r8sufs
  DriverStore folder that never reached the disk. Creates that folder with the r8sufs files of a folder that is
  there. Adds files only: nothing existing is changed or deleted. Phone in TWRP.

  -Missing: the folder the registry names (from Pull-Hive.ps1). -From: a folder that has the files.
  2026-12-27: r8slog's crash during S:\drv.cmd left ImagePath = ...\r8sufs.inf_arm64_30d107e3b84ea9cb\r8sufs.sys.
#>
param(
    [string]$Missing = "r8sufs.inf_arm64_30d107e3b84ea9cb",
    [string]$From    = "r8sufs.inf_arm64_cf9082e002db4287",
    [switch]$RemoveHiberfile,   # ntfs-3g falls back to read-only while Windows' hibernation/fast-startup file
                                # says the volume is in use: this deletes hiberfil.sys (Windows makes a new one)
    [switch]$ClearJournal       # "unclean file system (0, 0)" after a crash: ntfsfix empties NTFS's journal
                                # (the changes the crash left unfinished) and asks Windows for a disk check
)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "win"
$repo = "/tmp/w/Windows/System32/DriverStore/FileRepository"

if ($ClearJournal) {
    # TWRP has no ntfsfix: a static ARM64 build of ntfs-3g's (GPL-2.0, github.com/tuxera/ntfs-3g) next to this
    # script in bin\, copied to the phone's /tmp for this run only.
    $own = Join-Path $PSScriptRoot "bin\ntfsfix"
    if (Test-Path $own) {
        Invoke-Adb push $own /tmp/r8s-ntfsfix | Out-Null
        Invoke-PhoneShell "chmod 755 /tmp/r8s-ntfsfix" | Out-Null
    }
    $fix = Invoke-PhoneShell ("umount /tmp/w 2>/dev/null; f=`$(ls /tmp/r8s-ntfsfix 2>/dev/null || command -v ntfsfix || ls /system/bin/ntfsfix 2>/dev/null); " +
        "if [ -z `"`$f`" ]; then echo NO-NTFSFIX; else `$f /dev/block/by-name/win 2>&1; echo exit=`$?; fi")
    Write-Host "ntfsfix:`n$fix"
    if ($fix -match 'NO-NTFSFIX') { throw "TWRP has no ntfsfix: nothing changed (tell Claude)" }
    if ($fix -notmatch 'exit=0') { throw "ntfsfix failed: nothing else done (tell Claude)" }
}

$m = Invoke-PhoneShell ("umount /tmp/w 2>/dev/null; mkdir -p /tmp/w; " +
    "if mount -t ntfs3 -o rw /dev/block/by-name/win /tmp/w 2>/tmp/r8s_mnt; then echo ntfs3-rw; " +
    "elif [ -x /system/bin/mount.ntfs ] && /system/bin/mount.ntfs -o rw$(if ($RemoveHiberfile) { ',remove_hiberfile' }) /dev/block/by-name/win /tmp/w 2>>/tmp/r8s_mnt; then echo ntfs-3g-rw; " +
    "else echo none; cat /tmp/r8s_mnt; fi")
Write-Host "mount: $m"
if ($m -match '^none') { throw "TWRP can't mount the Windows partition for writing: $m" }

try {
    $state = Invoke-PhoneShell ("[ -d '$repo/$From' ] && echo from-ok || echo from-missing; " +
        "[ -e '$repo/$Missing' ] && echo target-exists || echo target-absent; " +
        "ls -la '$repo/$From' 2>&1")
    Write-Host $state
    if ($state -notmatch 'from-ok') { throw "$From is not there: nothing changed" }
    # a folder left empty by an earlier try is fine; one with files in it is not
    $left = Invoke-PhoneShell "ls -A '$repo/$Missing' 2>/dev/null | wc -l"
    if ($state -match 'target-exists' -and $left.Trim() -ne "0") { throw "$Missing exists and has files: nothing changed (tell Claude)" }
    $mounted = Invoke-PhoneShell "grep ' /tmp/w ' /proc/mounts"
    Write-Host "mounted as: $mounted"
    if ($mounted -match ' ro,') {
        Write-Host ("ntfs-3g said:`n" + (Invoke-PhoneShell "cat /tmp/r8s_mnt"))
        throw "the Windows partition opened read-only: nothing changed (see what ntfs-3g said above)"
    }

    $r = Invoke-PhoneShell ("mkdir -p '$repo/$Missing' 2>&1 && cp '$repo/$From/r8sufs.sys' '$repo/$From/r8sufs.inf' " +
        "'$repo/$From/r8sufs.cat' '$repo/$Missing/' 2>&1 && sync && echo copied || echo FAILED")
    Write-Host "copy: $r"
    if ($r -notmatch 'copied') { throw "copy failed" }
} finally {
    Invoke-PhoneShell "sync; umount /tmp/w 2>/dev/null; true" | Out-Null
}

# Check it again on a fresh read-only mount: same bytes as the source.
$v = Invoke-PhoneShell ("mount -t ntfs3 -o ro /dev/block/by-name/win /tmp/w 2>/dev/null || /system/bin/mount.ntfs -o ro /dev/block/by-name/win /tmp/w 2>/dev/null || mount -t ntfs -o ro /dev/block/by-name/win /tmp/w; " +
    "cd '$repo'; md5sum '$From/r8sufs.sys' '$Missing/r8sufs.sys' '$From/r8sufs.cat' '$Missing/r8sufs.cat' '$From/r8sufs.inf' '$Missing/r8sufs.inf' 2>&1; " +
    "cd /; umount /tmp/w")
Write-Host $v
$sums = @($v -split "`n" | Where-Object { $_ -match '^[0-9a-f]{32} ' } | ForEach-Object { ($_ -split ' ')[0] })
if ($sums.Count -eq 6 -and $sums[0] -eq $sums[1] -and $sums[2] -eq $sums[3] -and $sums[4] -eq $sums[5]) {
    Write-Host "`nDone: $Missing has the storage driver again." -ForegroundColor Green
} else {
    Write-Warning "The check did not match: tell Claude before booting."
}
