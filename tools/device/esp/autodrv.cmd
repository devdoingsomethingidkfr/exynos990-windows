@echo off
rem r8s-woa: runs at every Windows start (scheduled task "r8s-autodrv", as SYSTEM; set up once with
rem S:\autodrv-setup.cmd). If Push-Drivers.ps1 left new drivers on the esp (S:\r8s\NEWDRIVERS), it installs
rem them like S:\drv.cmd, writes S:\r8s-autodrv.txt, and restarts Windows only if pnputil says it must.
setlocal
set MOUNTED=0
if not exist S:\EFI (
  mountvol S: /S
  set MOUNTED=1
)
if not exist S:\r8s\NEWDRIVERS goto done
set L=S:\r8s-autodrv.txt
echo === r8s-autodrv %date% %time% === > %L%
rem every driver run signs with its own certificate: trust all of them (one in each driver folder)
for /r S:\r8s\drivers %%c in (*.cer) do (
  echo certificate %%c >> %L%
  certutil -f -addstore Root "%%c" >> %L% 2>&1
  certutil -f -addstore TrustedPublisher "%%c" >> %L% 2>&1
)
pnputil /add-driver "S:\r8s\drivers\*.inf" /subdirs /install >> %L% 2>&1
set RC=%errorlevel%
echo pnputil exit code %RC% >> %L%
del /f S:\r8s\NEWDRIVERS
if exist "S:\r8s\dualboot\Restart-To-Android.ps1" if exist "%SystemDrive%\r8s\dualboot" copy /y "S:\r8s\dualboot\Restart-To-Android.ps1" "%SystemDrive%\r8s\dualboot\" >nul
set REBOOT=0
if "%RC%"=="3010" set REBOOT=1
findstr /i /c:"reboot is needed" %L% >nul && set REBOOT=1
if "%REBOOT%"=="1" (
  echo restarting: pnputil needs a restart >> %L%
  shutdown /r /t 20 /c "r8s-woa: new drivers installed, restarting in 20 seconds"
  goto done
)
:done
rem the last line: refresh this script's copy in C:\r8s (the one the task runs) from the esp, unmount, end
(if exist S:\autodrv.cmd copy /y S:\autodrv.cmd C:\r8s\autodrv.cmd >nul) & (if "%MOUNTED%"=="1" mountvol S: /D) & exit /b 0
