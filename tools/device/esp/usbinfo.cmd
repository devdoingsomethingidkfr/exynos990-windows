@echo off
rem r8s-woa: USB state for Pull-Logs (S:\r8s-usbwin.txt). Run as Administrator with the hub/OTG device plugged in.
if not exist S:\EFI mountvol S: /S
set O=S:\r8s-usbwin.txt
echo === r8sbatt (USB-C, charger, USB registers at the last OTG attach) === > %O%
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0007\0\Device Parameters" >> %O% 2>&1
echo === USB devices === >> %O%
pnputil /enum-devices /connected /class USB /problem >> %O% 2>&1
pnputil /enum-devices /class USB >> %O% 2>&1
echo === every USB / HID device (Get-PnpDevice) === >> %O%
powershell -NoProfile -Command "Get-PnpDevice | Where-Object { $_.InstanceId -match '^(USB|HID)' } | Format-List FriendlyName,InstanceId,Status,Problem,Class" >> %O% 2>&1
echo === USB events === >> %O%
wevtutil qe System /q:"*[System[Provider[@Name='USBXHCI' or @Name='USBHUB3' or @Name='Microsoft-Windows-Kernel-PnP']]]" /c:40 /rd:true /f:text >> %O% 2>&1
echo Saved %O%. Next: TWRP, then Pull-Logs.ps1 on the PC.
