@echo off
rem r8s-woa: turn KDNET off again. Run as Administrator from S:
set B=S:\EFI\Microsoft\Boot\BCD
if not exist %B% (echo No %B%: run  mountvol S: /S  first & exit /b 1)
bcdedit /store %B% /set {default} debug off || exit /b 1
echo KDNET is off. Restart Windows.
