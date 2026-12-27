@echo off
rem r8s-woa: once, as Administrator (mountvol S: /S first). Makes Windows install new drivers by itself at
rem startup: after Push-Drivers.ps1 in TWRP, just boot Windows. Remove with: schtasks /delete /tn r8s-autodrv /f
if not exist C:\r8s mkdir C:\r8s
copy /y "%~dp0autodrv.cmd" C:\r8s\autodrv.cmd >nul || (echo Could not copy autodrv.cmd & pause & exit /b 1)
schtasks /create /tn "r8s-autodrv" /tr "C:\r8s\autodrv.cmd" /sc onstart /ru SYSTEM /rl HIGHEST /f
if errorlevel 1 (echo Could not create the task. Run this as Administrator. & pause & exit /b 1)
echo.
echo Done: Windows now installs new drivers at startup. Installing what is waiting now ...
call C:\r8s\autodrv.cmd
if not exist S:\EFI mountvol S: /S
if exist S:\r8s-autodrv.txt type S:\r8s-autodrv.txt
pause
