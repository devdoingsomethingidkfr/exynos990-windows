@echo off
rem r8s-woa: turn on KDNET over USB EEM (internet shared from the PC). Run as Administrator from S:
set B=S:\EFI\Microsoft\Boot\BCD
if not exist %B% (echo No %B%: run  mountvol S: /S  first & exit /b 1)
bcdedit /store %B% /set {default} debug on || exit /b 1
bcdedit /store %B% /dbgsettings net hostip:192.168.137.1 port:50000 key:1.2.3.4 || exit /b 1
bcdedit /store %B% /set {dbgsettings} busparams 0 || exit /b 1
echo.
echo KDNET is on. Restart Windows; on the PC: WinDbg, Attach to kernel, Net, port 50000, key 1.2.3.4.
