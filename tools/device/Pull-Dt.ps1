<#
.SYNOPSIS
  Copy the phone's device tree (what Android's kernel was told about the hardware) and the
  list of I2C chips to the PC, for the USB work. Phone in TWRP. Nothing is changed.

.DESCRIPTION
  Saves to <work folder>\dt: fdt.dtb (the live device tree, /sys/firmware/fdt), i2c.txt
  (every I2C device the kernel has: bus, address, driver name), and usb.txt (TWRP's view
  of the USB, Type-C and charger drivers).
#>
. "$PSScriptRoot\Common.ps1"

$null = Assert-R8sInRecovery
$out = Join-Path $script:DefaultDataDir "dt"
New-Item -ItemType Directory -Force $out | Out-Null

Invoke-Adb pull /sys/firmware/fdt (Join-Path $out "fdt.dtb") | Out-Null
$i2c = Invoke-PhoneShell "for d in /sys/bus/i2c/devices/*; do n=`$(cat `$d/name 2>/dev/null); dr=`$(basename `$(readlink `$d/driver) 2>/dev/null); echo `"`$(basename `$d) `$n `$dr`"; done; true"
[IO.File]::WriteAllText((Join-Path $out "i2c.txt"), $i2c)
$usb = Invoke-PhoneShell ("ls /sys/class/typec /sys/class/power_supply /sys/class/dual_role_usb /sys/class/usb_role 2>&1; " +
    "for f in /sys/class/power_supply/*/type /sys/class/power_supply/*/online; do echo `"`$f: `$(cat `$f 2>/dev/null)`"; done; " +
    "ls /sys/bus/platform/drivers 2>/dev/null | grep -i -E 'usb|dwc|pdic|ccic|muic|s2m|max|pd|typec|charger|otg'; " +
    "dmesg 2>/dev/null | grep -i -E 'pdic|ccic|muic|s2mu|max77|usbpd|typec|otg|vbus|dwc3' | tail -80; true")
[IO.File]::WriteAllText((Join-Path $out "usb.txt"), $usb)
Get-ChildItem $out | ForEach-Object { Write-Host ("  {0} ({1} bytes)" -f $_.Name, $_.Length) }
Write-Host "`nSaved to $out" -ForegroundColor Green
