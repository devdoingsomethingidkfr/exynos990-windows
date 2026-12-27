<#
.SYNOPSIS
  Put the drivers in D:\woa\drivers on the phone's esp, with an installer for the installed
  Windows. Phone in TWRP. Then, in Windows: an Administrator command prompt,
      mountvol S: /S
      S:\r8s-install-drivers.cmd
  and restart.
#>
param([string]$Drivers = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })\drivers")
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
if (-not (Test-Path (Join-Path $Drivers "r8slog\r8slog.inf"))) { throw "$Drivers has no drivers: unzip r8s-drivers-arm64 there." }
$cmd = @'
@echo off
rem r8s-woa: install (update) the r8s drivers in this Windows. Run as Administrator.
cd /d "%~dp0"
for /r "r8s\drivers" %%c in (*.cer) do (
  certutil -f -addstore Root "%%c" >nul
  certutil -f -addstore TrustedPublisher "%%c" >nul
)
pnputil /add-driver "r8s\drivers\*.inf" /subdirs /install
if exist "r8s\dualboot\Restart-To-Android.ps1" if exist "%SystemDrive%\r8s\dualboot" (
  copy /y "r8s\dualboot\Restart-To-Android.ps1" "%SystemDrive%\r8s\dualboot\" >nul
  echo Updated the "Restart to Android" script.
)
echo.
echo Done. Restart Windows (Start, Power, Restart) to use the new drivers.
pause
'@
$tmp = Join-Path $env:TEMP "r8s-install-drivers.cmd"
[IO.File]::WriteAllText($tmp, ($cmd -replace "`r?`n", "`r`n"), [Text.Encoding]::ASCII)

Invoke-PhoneShell "umount /tmp/esp 2>/dev/null; mkdir -p /tmp/esp && mount -t vfat /dev/block/by-name/esp /tmp/esp && rm -rf /tmp/esp/r8s && mkdir -p /tmp/esp/r8s" | Out-Null
try {
    Write-Host "==> Copying $Drivers to the esp"
    Invoke-Adb push $Drivers /tmp/esp/r8s/ | Out-Null
    Invoke-PhoneShell "[ -d /tmp/esp/r8s/drivers ] || mv /tmp/esp/r8s/$(Split-Path $Drivers -Leaf) /tmp/esp/r8s/drivers; true" | Out-Null
    Invoke-Adb push $tmp /tmp/esp/r8s-install-drivers.cmd | Out-Null
    Invoke-Adb push $tmp /tmp/esp/drv.cmd | Out-Null                        # short name: S:\drv.cmd
    Invoke-PhoneShell "date > /tmp/esp/r8s/NEWDRIVERS" | Out-Null             # for the startup task (S:\autodrv-setup.cmd)
    foreach ($v in "A", "B") {                                  # patched Wi-Fi driver (Patch-Wifi.ps1)
        $pd = Join-Path $script:DefaultDataDir "wifi-patched\$v"
        if (-not (Test-Path (Join-Path $pd "qcwlan6800sc81.sys"))) { continue }
        Invoke-PhoneShell "mkdir -p /tmp/esp/r8s/wifipatch/$v" | Out-Null
        foreach ($f in Get-ChildItem $pd -File) { Invoke-Adb push $f.FullName "/tmp/esp/r8s/wifipatch/$v/$($f.Name)" | Out-Null }
        Write-Host "Patched Wi-Fi driver $v copied (S:\wifi$($v.ToLower()).cmd in Windows)"
    }
    $k8 = Join-Path $script:DefaultDataDir "k8"                # patched 8-core kernel (Patch-Kernel.ps1)
    if (Test-Path (Join-Path $k8 "ntkrnl8.exe")) {
        Invoke-PhoneShell "mkdir -p /tmp/esp/r8s/k8" | Out-Null
        foreach ($n in "ntkrnl8.exe", "r8s-wifi-test.cer") { Invoke-Adb push (Join-Path $k8 $n) "/tmp/esp/r8s/k8/$n" | Out-Null }
        Write-Host "Patched kernel copied (S:\k8on.cmd in Windows)"
    }
    $wifi = Join-Path $script:DefaultDataDir "wifi-driver"      # Qualcomm's Wi-Fi driver, installed by S:\wifi.cmd
    if (Test-Path (Join-Path $wifi "qcwlan6800sc8180.inf")) {
        Invoke-PhoneShell "mkdir -p /tmp/esp/r8s/wifi" | Out-Null
        foreach ($f in Get-ChildItem $wifi -File) { Invoke-Adb push $f.FullName "/tmp/esp/r8s/wifi/$($f.Name)" | Out-Null }
        Write-Host "Qualcomm Wi-Fi driver copied (install it in Windows with S:\wifi.cmd)"
    }
    foreach ($c in Get-ChildItem "$PSScriptRoot\esp\*.cmd" -ErrorAction SilentlyContinue) {
        Invoke-Adb push $c.FullName "/tmp/esp/$($c.Name)" | Out-Null      # kdon.cmd / kdoff.cmd (KDNET on/off)
    }
    $rta = Join-Path $PSScriptRoot "dualboot\Restart-To-Android.ps1"
    if (Test-Path $rta) {
        Invoke-PhoneShell "mkdir -p /tmp/esp/r8s/dualboot" | Out-Null
        Invoke-Adb push $rta /tmp/esp/r8s/dualboot/Restart-To-Android.ps1 | Out-Null
    }
    Write-Host (Invoke-PhoneShell "ls -R /tmp/esp/r8s | head -30; echo; echo S: commands:; cd /tmp/esp && ls *.cmd | tr '\n' ' '")
} finally {
    Invoke-PhoneShell "sync; umount /tmp/esp" | Out-Null
    Remove-Item $tmp -ErrorAction SilentlyContinue
}
Write-Host "`nDone. With the startup task (S:\autodrv-setup.cmd, once): just boot Windows, it installs them." -ForegroundColor Green
Write-Host "Without it: Administrator command prompt in Windows,  mountvol S: /S   then   S:\drv.cmd" -ForegroundColor Green
