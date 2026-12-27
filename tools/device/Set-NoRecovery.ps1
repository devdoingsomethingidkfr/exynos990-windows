<#
.SYNOPSIS
  Stop Windows from going to "Preparing Automatic Repair" after failed starts: on this phone Windows' recovery
  environment does not get past that screen. Sets recoveryenabled No and bootstatuspolicy IgnoreAllFailures in the
  BCD on the phone's ESP (bcdedit /store on the PC: run PowerShell as Administrator). Phone in TWRP.
  A copy of the BCD as it was is kept in D:\woa\backup\. -Undo puts recovery back.
#>
param([switch]$Undo)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw "bcdedit needs PowerShell run as Administrator" }

$root = $(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })
$work = Join-Path $root "scratch\bcd"
$back = Join-Path $root ("backup\BCD-" + (Get-Date -Format "yyyyMMdd-HHmmss"))
New-Item -ItemType Directory -Force -Path $work, (Split-Path $back) | Out-Null
$bcd = Join-Path $work "BCD"
Remove-Item -Force -ErrorAction SilentlyContinue $bcd, "$bcd.LOG", "$bcd.LOG1", "$bcd.LOG2"

Invoke-PhoneShell "mkdir -p /tmp/esp; umount /tmp/esp 2>/dev/null; mount -t vfat /dev/block/by-name/esp /tmp/esp" | Out-Null
try {
    $r = Invoke-AdbRaw @("pull", "/tmp/esp/EFI/Microsoft/Boot/BCD", $bcd)
    if ($r.Code -ne 0) { throw "could not copy the BCD off the phone: $($r.Err)" }
    Copy-Item $bcd $back
    Write-Host "BCD copied (backup: $back)"
    $v = $(if ($Undo) { @("Yes", "DisplayAllFailures") } else { @("No", "IgnoreAllFailures") })
    & bcdedit /store $bcd /set "{default}" recoveryenabled $v[0]
    if ($LASTEXITCODE -ne 0) { throw "bcdedit failed: nothing written to the phone" }
    & bcdedit /store $bcd /set "{default}" bootstatuspolicy $v[1]
    if ($LASTEXITCODE -ne 0) { throw "bcdedit failed: nothing written to the phone" }
    & bcdedit /store $bcd /enum "{default}" | Select-String "recoveryenabled|bootstatuspolicy|description"
    Remove-Item -Force -ErrorAction SilentlyContinue "$bcd.LOG", "$bcd.LOG1", "$bcd.LOG2"
    $r = Invoke-AdbRaw @("push", $bcd, "/tmp/esp/EFI/Microsoft/Boot/BCD")
    if ($r.Code -ne 0) { throw "could not write the BCD back: $($r.Err)" }
    Invoke-PhoneShell "rm -f /tmp/esp/EFI/Microsoft/Boot/BCD.LOG /tmp/esp/EFI/Microsoft/Boot/BCD.LOG1 /tmp/esp/EFI/Microsoft/Boot/BCD.LOG2; sync" | Out-Null
} finally {
    Invoke-PhoneShell "umount /tmp/esp 2>/dev/null; true" | Out-Null
}
Write-Host "`nDone: Windows starts without Automatic Repair$(if ($Undo) { ' (recovery back on)' })." -ForegroundColor Green
