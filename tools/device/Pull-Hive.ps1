<#
.SYNOPSIS
  Copy Windows' SYSTEM registry hive off the phone and list the storage driver's files (read-only). Phone in TWRP.
  Saves to D:\woa\logs\hive-<time>\: SYSTEM (+ .LOG1/.LOG2), drivers.txt (r8sufs files with sizes).
  For INACCESSIBLE_BOOT_DEVICE: which r8sufs.sys the boot loads, and whether that file is there.
#>
param([string]$Out = ("$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })\logs\hive-" + (Get-Date -Format "yyyyMMdd-HHmmss")))
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "win"
New-Item -ItemType Directory -Force -Path $Out | Out-Null

$m = Invoke-PhoneShell ("umount /tmp/w 2>/dev/null; mkdir -p /tmp/w; " +
    "if mount -t ntfs3 -o ro /dev/block/by-name/win /tmp/w 2>/dev/null; then echo ntfs3; " +
    "elif [ -x /system/bin/mount.ntfs ] && /system/bin/mount.ntfs -o ro /dev/block/by-name/win /tmp/w 2>/dev/null; then echo ntfs-3g; " +
    "elif mount -t ntfs -o ro /dev/block/by-name/win /tmp/w 2>/dev/null; then echo ntfs; " +
    "else echo none; fi")
Write-Host "mount: $m"
if ($m -match '^none') { throw "TWRP can't mount NTFS here: $m" }

try {
    foreach ($i in @("SYSTEM", "SYSTEM.LOG1", "SYSTEM.LOG2")) {
        $r = Invoke-AdbRaw @("pull", "/tmp/w/Windows/System32/config/$i", $Out)
        Write-Host ("   {0}: {1}" -f $i, $(if ($r.Code -eq 0) { "ok" } else { $r.Err }))
    }
    $list = Invoke-PhoneShell ('cd /tmp/w/Windows/System32; ls -la drivers/r8s* 2>&1; ' +
        'for d in DriverStore/FileRepository/r8sufs.inf_arm64_*; do echo "== $d"; ls -la $d 2>&1; done')
    Set-Content -Path (Join-Path $Out "drivers.txt") -Value $list
    Write-Host "   drivers.txt"
} finally {
    Invoke-PhoneShell "umount /tmp/w 2>/dev/null; true" | Out-Null
}
Write-Host "`nDone: $Out" -ForegroundColor Green
