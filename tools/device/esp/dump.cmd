@echo off
rem r8s-woa: copy Windows crash dumps to the esp so Pull-Logs.ps1 brings them to the PC. Run as Administrator.
if not exist S:\EFI mountvol S: /S
if not exist C:\Windows\Minidump\*.dmp (echo No crash dumps in C:\Windows\Minidump & exit /b 1)
if not exist S:\r8s-dumps mkdir S:\r8s-dumps
del /q S:\r8s-dumps\*.dmp 2>nul
for /f "delims=" %%f in ('dir /b /o-d C:\Windows\Minidump\*.dmp') do copy /y "C:\Windows\Minidump\%%f" S:\r8s-dumps\ >nul
dir /b S:\r8s-dumps
echo Copied. Next: TWRP, then Pull-Logs.ps1 on the PC.
