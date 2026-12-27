<#
.SYNOPSIS
  After a driver install that crashed half-way (2026-12-27): the registry names, for every r8s driver, a DriverStore
  folder that may never have reached the disk, and that driver does not load (touch, keys, Wi-Fi ...). For each
  folder in -Folders that is missing, the driver's newest folder that is there is copied in its place. Adds files
  only: nothing existing is changed or deleted. Phone in TWRP.
  -ClearJournal: ntfsfix first (an unclean NTFS after a crash or a fast-startup shutdown), as Fix-Ufs.ps1.
  -DryRun: only say what is missing and what would be copied.
#>
param(
    [string[]]$Folders = @(
        "r8saudio.inf_arm64_3bad2086139e5ba2", "r8sbatt.inf_arm64_62edc477d3c9796e", "r8scam.inf_arm64_707d5213ad839345",
        "r8sgpu.inf_arm64_1cf37bac02c1163b", "r8skeys.inf_arm64_8b399aa82c038f03", "r8slog.inf_arm64_ccc7f5ec9cc685cb",
        "r8spcie.inf_arm64_3db83e21ef0886b6", "r8stouch.inf_arm64_7027d357fdaa900e", "r8sufs.inf_arm64_30d107e3b84ea9cb"),
    [switch]$ClearJournal,
    [switch]$DryRun
)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "win"
$repo = "/tmp/w/Windows/System32/DriverStore/FileRepository"

if ($ClearJournal -and -not $DryRun) {
    $own = Join-Path $PSScriptRoot "bin\ntfsfix"
    if (-not (Test-Path $own)) { throw "bin\ntfsfix is missing" }
    Invoke-Adb push $own /tmp/r8s-ntfsfix | Out-Null
    $fix = Invoke-PhoneShell "umount /tmp/w 2>/dev/null; chmod 755 /tmp/r8s-ntfsfix; /tmp/r8s-ntfsfix /dev/block/by-name/win 2>&1; echo exit=`$?"
    Write-Host "ntfsfix:`n$fix"
    if ($fix -notmatch 'exit=0') { throw "ntfsfix failed: nothing else done (tell Claude)" }
}

$opt = $(if ($DryRun) { "ro" } else { "rw" })
$m = Invoke-PhoneShell ("umount /tmp/w 2>/dev/null; mkdir -p /tmp/w; " +
    "/system/bin/mount.ntfs -o $opt /dev/block/by-name/win /tmp/w 2>/tmp/r8s_mnt && grep ' /tmp/w ' /proc/mounts || { echo none; cat /tmp/r8s_mnt; }")
Write-Host "mount: $m"
if ($m -match '^none') { throw "TWRP can't mount the Windows partition: $m" }
if (-not $DryRun -and $m -match ' ro,') { throw "opened read-only (run with -ClearJournal): nothing changed" }

$bad = 0
try {
    foreach ($f in $Folders) {
        $name = ($f -split '\.inf_')[0]
        # the newest folder of the same driver that has its .sys
        $src = Invoke-PhoneShell ("cd '$repo'; [ -s '$f/$name.sys' ] && echo PRESENT && exit; " +
            "ls -td $name.inf_arm64_* 2>/dev/null | while read d; do [ -s `"`$d/$name.sys`" ] && [ `"`$d`" != '$f' ] && echo `$d && break; done")
        $src = $src.Trim()
        if ($src -eq "PRESENT") { Write-Host ("   {0,-10} ok, its folder is there" -f $name); continue }
        if (-not $src) { Write-Warning "   $name : missing and no other copy to take"; $bad++; continue }
        if ($DryRun) { Write-Host ("   {0,-10} MISSING -> would copy {1}" -f $name, $src); continue }
        $r = Invoke-PhoneShell ("cd '$repo'; mkdir -p '$f' 2>&1; for x in '$src'/*; do cp `"`$x`" '$f/' 2>&1; done; sync; " +
            "ls -la '$f' 2>&1; if cmp '$src/$name.sys' '$f/$name.sys' 2>&1; then echo copied; else echo FAILED; fi")
        Write-Host ("   {0,-10} MISSING -> copied from {1}:" -f $name, $src)
        Write-Host $r
        if ($r -notmatch 'copied') { $bad++ }
    }
} finally {
    Invoke-PhoneShell "sync; umount /tmp/w 2>/dev/null; true" | Out-Null
}
if ($bad) { Write-Warning "$bad driver(s) not fixed: tell Claude" } else { Write-Host "`nDone." -ForegroundColor Green }
