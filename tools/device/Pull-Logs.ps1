<#
.SYNOPSIS
  Copy the boot-test logs from the phone's ESP to D:\woa\logs and show them.
  Phone must be in TWRP.

.DESCRIPTION
  r8s-diag.txt  - firmware self-test (R8sDiag.efi)
  r8s-trace.txt - every firmware call Windows Boot Manager made (R8sTrace.efi),
                  written line by line, so it shows the last call before a hang.
  r8s-probe.txt - the Wi-Fi hardware probe (R8sProbe.efi, see Probe-Wifi.ps1)
  r8s-park.txt  - which CPU cores the UEFI started for Windows (see Set-Cores.ps1)
  r8s-usb.txt   - USB-C state saved from Windows (docs/keys-battery.md)
  r8s-winlog.txt - what WinPE logged (devices, drivers, USB), handed to the
                  firmware through RAM across a reboot and saved by R8sDiag.
                  Pulling it also clears the "new Windows log" flag, so the
                  next boot goes on to Windows again.
#>
param([string]$OutDir = "$(if ($env:WOA_ROOT) { $env:WOA_ROOT } else { 'D:\woa' })\logs")
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$null = Get-PartitionNode "esp"
$dest = Join-Path $OutDir (Get-Date -Format "yyyyMMdd-HHmmss")
New-Item -ItemType Directory -Force -Path $dest | Out-Null

Invoke-PhoneShell "mkdir -p /tmp/esp; umount /tmp/esp 2>/dev/null; mount -t vfat /dev/block/by-name/esp /tmp/esp" | Out-Null
try {
    foreach ($f in "r8s-diag.txt", "r8s-trace.txt", "r8s-winlog.txt", "r8s-probe.txt", "r8s-park.txt", "r8s-usb.txt", "r8s-evt.txt", "r8s-net.txt", "r8s-usbwin.txt", "r8s-winver.txt", "r8s-gpu.txt", "r8s-dxgmms2.sys", "r8s-dxgkrnl.sys", "r8s-cam0.raw", "r8s-cam1.raw", "r8s-cam.txt", "r8s-autodrv.txt") {
        $exists = Invoke-PhoneShell "[ -f /tmp/esp/$f ] && echo yes || echo no"
        if ($exists -ne "yes") { Write-Host "($f not found on the ESP)"; continue }
        Invoke-Adb pull "/tmp/esp/$f" (Join-Path $dest $f) | Out-Null
    }
    # Windows' kernel copied by S:\kcopy.cmd (binary, for the 8-core work).
    if ((Invoke-PhoneShell "[ -f /tmp/esp/r8s-ntoskrnl.exe ] && echo yes || echo no") -eq "yes") {
        Invoke-Adb pull /tmp/esp/r8s-ntoskrnl.exe (Join-Path $dest "ntoskrnl.exe") | Out-Null
        Write-Host "kernel: ntoskrnl.exe"
    }
    # Crash dumps copied there by S:\dump.cmd (binary: listed, not printed).
    $dumps = Invoke-PhoneShell "ls /tmp/esp/r8s-dumps 2>/dev/null; true"
    foreach ($d in ($dumps -split "`n" | ? { $_ -match '\.dmp$' })) {
        New-Item -ItemType Directory -Force -Path (Join-Path $dest "dumps") | Out-Null
        Invoke-Adb pull "/tmp/esp/r8s-dumps/$($d.Trim())" (Join-Path $dest "dumps\$($d.Trim())") | Out-Null
        Write-Host "crash dump: dumps\$($d.Trim())"
    }
    Invoke-PhoneShell "rm -f /tmp/esp/r8s-winlog-new; sync" | Out-Null
}
finally { Invoke-PhoneShell "umount /tmp/esp" | Out-Null }

foreach ($f in Get-ChildItem $dest -File -Filter *.txt) {
    Write-Host "`n===== $($f.Name) =====" -ForegroundColor Cyan
    # The Shell writes UCS-2 or ASCII depending on version; let PowerShell detect it.
    Get-Content $f.FullName | Select-Object -Last 80 | Out-Host
}
Write-Host "`nSaved in $dest (the full files; above are the last 80 lines of each)."
