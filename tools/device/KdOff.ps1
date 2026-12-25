<#
.SYNOPSIS
  Turn Windows' kernel debugger (KDNET) off from TWRP, when Windows won't boot with it on.

.DESCRIPTION
  Copies the phone's BCD (esp \EFI\Microsoft\Boot\BCD) to the PC, runs bcdedit on that copy
  (debug off on {default}), and puts it back. Phone in TWRP. Run as Administrator (bcdedit).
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
    Copy-Item $bcd "$bcd.before-kdoff" -Force
    $out = & bcdedit /store $bcd /set "{default}" debug off 2>&1
    Write-Host $out
    if ($LASTEXITCODE -ne 0) { throw "bcdedit failed (run this PowerShell as Administrator)." }
    Invoke-Adb push $bcd /tmp/esp/EFI/Microsoft/Boot/BCD | Out-Null
    Invoke-PhoneShell "sync" | Out-Null
    Write-Host "Debugger off. The old BCD is saved as $bcd.before-kdoff." -ForegroundColor Green
} finally {
    Invoke-PhoneShell "umount /tmp/esp" | Out-Null
}
if ($Reboot) { Invoke-Adb reboot | Out-Null }
