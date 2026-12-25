<#
.SYNOPSIS
  Dual boot: put new drivers and a new UEFI on the phone, no reinstall. Phone in TWRP.

.DESCRIPTION
  - UEFI: copies <work folder>\Mu-<device>-RELEASE\Mu-<device>.img (or with -Cores the
    CPU-fix image Mu-<device>-cores.img) to dualboot\Mu.img, to
    Android's copy (/sdcard/r8s-dualboot/Mu.img, for to-windows.sh), and into the boot
    partition when Windows is the one that starts next.
  - Drivers: Push-Drivers.ps1 (<work folder>\drivers to the esp, with an installer).
  Then in Windows, as Administrator:  mountvol S: /S   and   S:\r8s-install-drivers.cmd
#>
param([switch]$NoDrivers, [switch]$NoUefi, [switch]$Cores, [switch]$Reboot)
# -Cores: use Mu-<device>-cores.img (the CPU fix: 6 cores) instead of the plain image (1 core).
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$dual = Join-Path $script:DefaultDataDir "dualboot"

if (-not $NoUefi) {
    $name = if ($Cores) { "Mu-$($script:Device)-cores.img" } else { "Mu-$($script:Device).img" }
    $mu = "$script:DefaultDataDir\Mu-$($script:Device)-RELEASE\$name"
    if (-not (Test-Path $mu)) { throw "No $mu." }
    Write-Host "UEFI: $mu ($((Get-Item $mu).LastWriteTime))"
    Copy-Item $mu (Join-Path $dual "Mu.img") -Force
    Invoke-PhoneShell "grep -q ' /data ' /proc/mounts || mount /data 2>/dev/null; true" | Out-Null
    if ((Invoke-PhoneShell "[ -d /data/media/0/r8s-dualboot ] && echo yes || echo no") -eq "yes") {
        Invoke-Adb push (Join-Path $dual "Mu.img") /data/media/0/r8s-dualboot/Mu.img | Out-Null
        Invoke-PhoneShell "chown 1023:1023 /data/media/0/r8s-dualboot/Mu.img; restorecon /data/media/0/r8s-dualboot/Mu.img 2>/dev/null; true" | Out-Null
        Write-Host "  Android's copy for to-windows.sh updated"
    }
    $uh = (Invoke-PhoneShell "head -c 65536 /dev/block/by-name/uh | tr -d '\000' | wc -c").Trim()
    if ($uh -eq "0") {
        # uh erased: Windows starts next, so the new UEFI goes into boot now.
        & "$PSScriptRoot\Switch-Os.ps1" -To windows -NoReboot
    } else {
        Write-Host "  Android starts next: the new UEFI goes into boot at the next switch to Windows."
    }
}

if (-not $NoDrivers) {
    & "$PSScriptRoot\Push-Drivers.ps1"
}
if ($Reboot) { Invoke-Adb reboot | Out-Null }
