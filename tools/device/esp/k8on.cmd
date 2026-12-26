@echo off
rem r8s-woa: boot Windows with the patched kernel (ntkrnl8.exe, from Patch-Kernel.ps1) for the 8-core UEFI. Run as Administrator.
if not exist S:\EFI mountvol S: /S
if not exist S:\r8s\k8\ntkrnl8.exe (echo S:\r8s\k8\ntkrnl8.exe missing: run Patch-Kernel.ps1 and Push-Drivers.ps1 on the PC & exit /b 1)
certutil -f -addstore Root S:\r8s\k8\r8s-wifi-test.cer >nul
certutil -f -addstore TrustedPublisher S:\r8s\k8\r8s-wifi-test.cer >nul
copy /y S:\r8s\k8\ntkrnl8.exe C:\Windows\System32\ntkrnl8.exe
bcdedit /set {current} kernel ntkrnl8.exe
echo Patched kernel on. Undo: S:\k8off.cmd (or K8Off.ps1 from TWRP).
