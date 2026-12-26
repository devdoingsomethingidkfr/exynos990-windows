@echo off
rem r8s-woa: GPU (r8sgpu, Mali-G77) state for Pull-Logs (S:\r8s-gpu.txt). Run as Administrator.
if not exist S:\EFI mountvol S: /S
set O=S:\r8s-gpu.txt
echo === GPU0 device (ACPI\RWOA000A) === > %O%
if exist S:\r8s-gpuvariant.txt (set /p GV=<S:\r8s-gpuvariant.txt) else (set GV=A)
echo variant: %GV% >> %O%
pnputil /enum-devices /instanceid "ACPI\RWOA000A\0" /drivers >> %O% 2>&1
echo === display adapters === >> %O%
powershell -NoProfile -Command "Get-PnpDevice -Class Display | Format-List FriendlyName,InstanceId,Status,Problem,ProblemDescription" >> %O% 2>&1
echo === driver log (Device Parameters, maliwddm) === >> %O%
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA000A\0\Device Parameters" /s >> %O% 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Services\r8sgpu" /s >> %O% 2>&1
echo === dxdiag-style adapter info === >> %O%
powershell -NoProfile -Command "Get-CimInstance Win32_VideoController | Format-List Name,Status,DriverVersion,AdapterRAM,CurrentHorizontalResolution,CurrentVerticalResolution,CurrentRefreshRate" >> %O% 2>&1
echo === display / dxgkrnl events === >> %O%
wevtutil qe System /q:"*[System[Provider[@Name='Display' or @Name='Microsoft-Windows-DxgKrnl' or @Name='Microsoft-Windows-Kernel-PnP']]]" /c:40 /rd:true /f:text >> %O% 2>&1
copy /y C:\Windows\System32\drivers\dxgmms2.sys S:\r8s-dxgmms2.sys >nul
copy /y C:\Windows\System32\drivers\dxgkrnl.sys S:\r8s-dxgkrnl.sys >nul
echo Saved %O%. Next: TWRP, then Pull-Logs.ps1 on the PC.
