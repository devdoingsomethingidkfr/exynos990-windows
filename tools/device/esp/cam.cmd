@echo off
rem r8s-woa: camera (r8scam) state for Pull-Logs (S:\r8s-cam.txt). Run as Administrator, after opening the Camera app.
if not exist S:\EFI mountvol S: /S
set O=S:\r8s-cam.txt
echo === CAM0 device (ACPI\RWOA000B) === > %O%
pnputil /enum-devices /instanceid "ACPI\RWOA000B\0" /drivers >> %O% 2>&1
powershell -NoProfile -Command "Get-PnpDevice -Class Camera,Image -ErrorAction SilentlyContinue | Format-List FriendlyName,InstanceId,Status,Problem" >> %O% 2>&1
echo === driver state (Services\r8scam\Status) === >> %O%
reg query "HKLM\SYSTEM\CurrentControlSet\Services\r8scam\Status" >> %O% 2>&1
echo === camera / kernel-pnp events === >> %O%
wevtutil qe System /q:"*[System[Provider[@Name='Microsoft-Windows-Kernel-PnP' or @Name='r8scam']]]" /c:20 /rd:true /f:text >> %O% 2>&1
echo Saved %O%. Next: TWRP, then Pull-Logs.ps1 on the PC.
