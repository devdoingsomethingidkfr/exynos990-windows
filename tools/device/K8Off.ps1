<#
.SYNOPSIS
  Back to Windows' own kernel (ntoskrnl.exe) from TWRP, when the patched 8-core kernel won't boot.

.DESCRIPTION
  Copies the phone's BCD (esp \EFI\Microsoft\Boot\BCD) to the PC, runs bcdedit on that copy
  (the "kernel" option removed from {default}), and puts it back. Phone in TWRP. Run as Administrator (bcdedit).
#>
param([switch]$Reboot)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$work = Join-Path $script:DefaultDataDir "scratch\bcd"
New-Item -ItemType Directory -Force $work | Out-Null
$bcd = Join-Path $work "BCD"
Remove-Item "$work\*" -Force -ErrorAction SilentlyContinue

Invoke-PhoneShell "mkdir -p /tmp/esp; umount /tmp/esp 2>/dev/null; mount -t vfat /dev/block/by-name/esp /tmp/esp" | Out-Null
try {
    Invoke-Adb pull /tmp/esp/EFI/Microsoft/Boot/BCD $bcd | Out-Null
    Copy-Item $bcd "$bcd.before-k8off" -Force
    $out = & bcdedit /store $bcd /deletevalue "{default}" kernel 2>&1
    Write-Host $out
    if ($LASTEXITCODE -ne 0) { throw "bcdedit failed (run this PowerShell as Administrator)." }
    Invoke-Adb push $bcd /tmp/esp/EFI/Microsoft/Boot/BCD | Out-Null
    Invoke-PhoneShell "sync" | Out-Null
    Write-Host "Patched kernel off. The old BCD is saved as $bcd.before-k8off." -ForegroundColor Green
} finally {
    Invoke-PhoneShell "umount /tmp/esp" | Out-Null
}
if ($Reboot) { Invoke-Adb reboot | Out-Null }
