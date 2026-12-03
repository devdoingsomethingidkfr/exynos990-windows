<#
.SYNOPSIS
  Choose how many CPU cores the r8s UEFI hands to Windows (phone in TWRP).

.DESCRIPTION
  Writes \r8s-cores.cfg on the phone's esp; R8sParkDxe (in the Mu UEFI) reads it on the
  next boot:
    -Cores 8   all eight: also the two Samsung Mongoose M5 cores (experimental)
    -Cores 6   the default: four Cortex-A55 + two Cortex-A76
  By default the setting is used ONCE: the UEFI deletes the file as it reads it, so if
  Windows crashes on the M5 cores the next boot is back to 6 by itself. -Keep makes it
  stay. -Clear removes the file.

  Every boot also writes \r8s-park.txt on the esp: which cores started, and each core's
  ID registers compared with the boot core's (Pull-Logs.ps1 fetches it).

  The same from Windows on the phone (Administrator command prompt):
    mountvol S: /S
    echo 8 once> S:\r8s-cores.cfg
    type S:\r8s-park.txt

.EXAMPLE
  .\Set-Cores.ps1 -Cores 8 -Reboot
#>
param(
    [ValidateSet(6, 8)][int]$Cores = 8,
    [switch]$Keep,
    [switch]$Real,      # also give the MADT the cores' own MPIDR values (topology test)
    [switch]$Clear,
    [switch]$Reboot
)
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "esp"
Invoke-PhoneShell "mkdir -p /tmp/esp; umount /tmp/esp 2>/dev/null; mount -t vfat /dev/block/by-name/esp /tmp/esp" | Out-Null
try {
    if ($Clear) {
        Invoke-PhoneShell "rm -f /tmp/esp/r8s-cores.cfg" | Out-Null
        Write-Host "Cleared: the UEFI uses its built-in default (6 cores)." -ForegroundColor Green
    } else {
        $text = "$Cores" + $(if ($Real) { " real" } else { "" }) + $(if ($Keep) { "" } else { " once" })
        $local = Join-Path $env:TEMP "r8s-cores.cfg"
        [IO.File]::WriteAllText($local, "$text`r`n", [Text.Encoding]::ASCII)
        Invoke-Adb push $local /tmp/esp/r8s-cores.cfg | Out-Null
        Remove-Item $local
        Write-Host "r8s-cores.cfg: '$text'" -ForegroundColor Green
    }
    $log = Invoke-PhoneShell "cat /tmp/esp/r8s-park.txt 2>/dev/null; true"
    if ($log) { Write-Host "`nLast boot's core report (r8s-park.txt):"; Write-Host $log }
} finally {
    Invoke-PhoneShell "sync; umount /tmp/esp" | Out-Null
}

if (-not $Clear -and -not $Keep) {
    Write-Host "Used on the next boot only. If Windows crashes or hangs: hold Volume Down + Power; it comes back with 6 cores."
}
if ($Reboot) { Invoke-Adb reboot | Out-Null }
