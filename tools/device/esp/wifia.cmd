@echo off
rem r8s-woa: put the patched Qualcomm Wi-Fi driver, variant A, in place (made by Patch-Wifi.ps1 on the PC). Run as Administrator.
if not exist S:\EFI mountvol S: /S
set P=S:\r8s\wifipatch\A
set D=C:\Windows\System32\drivers\qcwlan6800sc81.sys
if not exist %P%\qcwlan6800sc81.sys (echo %P% missing: run Patch-Wifi.ps1 and Push-Drivers.ps1 on the PC & exit /b 1)
if not exist %D% (echo Qualcomm driver not installed yet: run S:\wifi.cmd first & exit /b 1)
certutil -f -addstore Root %P%\r8s-wifi-test.cer >nul
certutil -f -addstore TrustedPublisher %P%\r8s-wifi-test.cer >nul
takeown /f %D% >nul
icacls %D% /grant Administrators:F >nul
if not exist %D%.orig copy /y %D% %D%.orig >nul
copy /y %P%\qcwlan6800sc81.sys %D%
echo Variant A in place. Now: TWRP, Probe-Wifi.ps1 -Mode boot -Reboot (Wi-Fi on).
