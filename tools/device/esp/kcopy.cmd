@echo off
rem r8s-woa: copy Windows' kernel to the esp for the 8-core work (Pull-Logs.ps1 brings it to the PC). Run as Administrator.
if not exist S:\EFI mountvol S: /S
copy /y C:\Windows\System32\ntoskrnl.exe S:\r8s-ntoskrnl.exe
ver > S:\r8s-winver.txt
echo Copied. Next: TWRP, then Pull-Logs.ps1 on the PC.
