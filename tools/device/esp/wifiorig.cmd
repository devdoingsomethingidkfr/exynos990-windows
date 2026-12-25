@echo off
rem r8s-woa: put Qualcomm's original Wi-Fi driver back. Run as Administrator.
set D=C:\Windows\System32\drivers\qcwlan6800sc81.sys
if not exist %D%.orig (echo No saved original & exit /b 1)
copy /y %D%.orig %D%
echo Original back in place.
