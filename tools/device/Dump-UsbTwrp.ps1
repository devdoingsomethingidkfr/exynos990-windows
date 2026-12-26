<#
.SYNOPSIS
  Record the USB controller's registers in TWRP while a hub/keyboard works there, to compare
  with Windows (where the same hub fails with code 43). Phone in TWRP. Nothing is changed.

.DESCRIPTION
  Starts a small recorder on the phone, then asks you to swap the PC cable for the hub. The
  recorder waits up to 2 minutes for a USB device to appear, saves the DWC3 register dump
  (debugfs regdump), the USB device list and the PHY registers to /tmp, and the script pulls
  them to <work folder>\dt\usb-twrp.txt once the PC cable is back.
#>
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$out = Join-Path $script:DefaultDataDir "dt"
New-Item -ItemType Directory -Force $out | Out-Null

$rec = @'
O=/tmp/usb-twrp.txt
rm -f $O /tmp/usb-twrp.done
mount -t debugfs none /sys/kernel/debug 2>/dev/null
i=0
while [ $i -lt 120 ]; do
  if ls /sys/bus/usb/devices/ 2>/dev/null | grep -q '^1-1'; then break; fi
  sleep 1; i=$((i+1))
done
sleep 5
{
  echo "=== waited $i s; USB devices ==="
  for d in /sys/bus/usb/devices/*; do echo "$(basename $d): $(cat $d/idVendor 2>/dev/null):$(cat $d/idProduct 2>/dev/null) speed=$(cat $d/speed 2>/dev/null) $(cat $d/product 2>/dev/null)"; done
  echo "=== dwc3 regdump ==="
  for f in $(find /sys/kernel/debug -name regdump 2>/dev/null); do echo "--- $f"; cat $f; done
  echo "=== dwc3 debugfs files ==="
  find /sys/kernel/debug -path '*dwc3*' 2>/dev/null | head -50
  echo "=== PHY / xHCI (devmem, if TWRP has it) ==="
  for a in 0x10C00000 0x10C00004 0x10C00008 0x10C0000C 0x10C00010 0x10C00014 0x10C00018 0x10C0001C 0x10C00030 0x10C00034 0x10C00038 0x10C0003C 0x10C00050 0x10C00054 0x10C00058 0x10C0005C 0x10C00060 0x10C00064 0x10C00068 0x10C0006C 0x10C00070 0x10C00074 0x10C00078 0x10C0007C 0x10C00080 0x10C00084; do
    echo "$a $(devmem $a 32 2>&1 || busybox devmem $a 32 2>&1)"
  done
  echo "=== dmesg (usb) ==="
  dmesg | grep -i -E 'usb|xhci|dwc3|phy' | tail -120
} > $O 2>&1
touch /tmp/usb-twrp.done
'@ -replace "`r", ""
$recLocal = Join-Path $env:TEMP "r8s-usbrec.sh"
[IO.File]::WriteAllText($recLocal, $rec, (New-Object Text.UTF8Encoding $false))
Invoke-Adb push $recLocal /tmp/r8s-usbrec.sh | Out-Null
Invoke-PhoneShell "rm -f /tmp/usb-twrp.done; (nohup sh /tmp/r8s-usbrec.sh >/dev/null 2>&1 &) ; true" | Out-Null

Write-Host "`nRecorder running on the phone (2 minutes)." -ForegroundColor Green
Write-Host "1. Unplug the PC cable from the phone."
Write-Host "2. Plug in the hub with the keyboard; check that the keyboard works in TWRP."
Write-Host "3. Wait 15 seconds, unplug the hub, plug the PC cable back in."
Read-Host "Press Enter here when the PC cable is back in"
& $script:Adb wait-for-recovery 2>$null
for ($i = 0; $i -lt 30; $i++) {
    if ((Invoke-PhoneShell "[ -f /tmp/usb-twrp.done ] && echo yes || echo no") -eq "yes") { break }
    Start-Sleep 2
}
Invoke-Adb pull /tmp/usb-twrp.txt (Join-Path $out "usb-twrp.txt") | Out-Null
Write-Host "Saved $(Join-Path $out 'usb-twrp.txt')" -ForegroundColor Green
