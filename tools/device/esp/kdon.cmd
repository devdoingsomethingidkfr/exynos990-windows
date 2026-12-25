@echo off
rem r8s-woa: turn on KDNET over USB EEM (internet shared from the PC). Run as Administrator.
rem /dbgsettings does not work with /store, so the {dbgsettings} values are set one by one.
set B=S:\EFI\Microsoft\Boot\BCD
if not exist %B% mountvol S: /S
if not exist %B% (echo No %B% & exit /b 1)
bcdedit /store %B% /enum {dbgsettings} >nul 2>&1 || bcdedit /store %B% /create {dbgsettings} /d "Debugger Settings"
bcdedit /store %B% /set {dbgsettings} debugtype NET || exit /b 1
bcdedit /store %B% /set {dbgsettings} hostip 192.168.137.1 || exit /b 1
bcdedit /store %B% /set {dbgsettings} port 50000 || exit /b 1
bcdedit /store %B% /set {dbgsettings} key 1.2.3.4 || exit /b 1
bcdedit /store %B% /set {dbgsettings} busparams 0 || exit /b 1
bcdedit /store %B% /set {globalsettings} inherit {dbgsettings} {emssettings} {badmemory}
bcdedit /store %B% /set {default} debug on || exit /b 1
echo.
bcdedit /store %B% /enum {dbgsettings}
echo KDNET is on. Restart Windows; on the PC: WinDbg, Attach to kernel, Net, port 50000, key 1.2.3.4.
