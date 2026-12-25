@echo off
rem r8s-woa: install Qualcomm's Wi-Fi driver (QCA6390, qcwlan6800sc8180) from S:\r8s\wifi. Run as Administrator.
if not exist S:\r8s\wifi\qcwlan6800sc8180.inf mountvol S: /S
if not exist S:\r8s\wifi\qcwlan6800sc8180.inf (echo No S:\r8s\wifi: run Update-Phone.ps1 with D:\woa\wifi-driver present & exit /b 1)
pnputil /add-driver S:\r8s\wifi\qcwlan6800sc8180.inf /install
echo.
echo If Windows bluescreens or hangs from now on: TWRP, then Probe-Wifi.ps1 -Off (the Wi-Fi device disappears, the driver never loads).
