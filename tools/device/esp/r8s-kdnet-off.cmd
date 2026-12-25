@echo off
rem r8s-woa: turn KDNET off again. Run as Administrator from S:
set B=S:\EFI\Microsoft\Boot\BCD
if not exist %B% mountvol S: /S
bcdedit /store %B% /set {default} debug off || exit /b 1
echo KDNET is off. Restart Windows.
