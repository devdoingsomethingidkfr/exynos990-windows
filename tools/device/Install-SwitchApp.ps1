<#
.SYNOPSIS
  Install the "Windows" switch app on the phone (Android booted, USB debugging on).

.DESCRIPTION
  Installs r8s-switch.apk from D:\woa\r8s-switch-apk (the unzipped "r8s-switch-apk" build
  artifact) with adb, and copies to-windows.sh next to Android's Mu.img. The app shows a
  "Windows" icon and a quick settings tile; both ask, then restart the phone into Windows.

  It needs root: in KernelSU Next, Superuser, allow "Windows" once.
#>
param([string]$Apk = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })\r8s-switch-apk\r8s-switch.apk")
. "$PSScriptRoot\Common.ps1"

if (-not (Test-Path $Apk)) { throw "No $Apk. Download the r8s-switch-apk artifact and unzip it into $(Split-Path $Apk)." }
$state = (Invoke-AdbRaw @("get-state")).Out
if ($state.Trim() -ne "device") { throw "No phone in Android with USB debugging (adb get-state: '$state'). Allow the PC on the phone's prompt." }

Write-Host "Installing $Apk"
$r = Invoke-AdbRaw @("install", "-r", $Apk)
Write-Host $r.Out
if ($r.Code -ne 0) { throw "adb install failed: $($r.Out) $($r.Err)" }

$r = Invoke-AdbRaw @("shell", "ls /sdcard/r8s-dualboot/Mu.img")
if ($r.Code -ne 0) {
    Write-Host "Note: /sdcard/r8s-dualboot/Mu.img is missing; the app needs it. Update-Phone.ps1 (from TWRP) puts it there." -ForegroundColor Yellow
}
Write-Host "`nDone. On the phone: KernelSU Next > Superuser > allow 'Windows'. Then tap the 'Windows' icon, or add the 'Windows' quick settings tile." -ForegroundColor Green
