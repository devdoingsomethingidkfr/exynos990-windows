@echo off
rem r8s-woa: pick a GPU driver variant (r8sgpu), then restart Windows. Run as Administrator.
rem   S:\gpuv.cmd A   default (what the driver does with no settings)
rem   S:\gpuv.cmd B   older Mali page-table format (if the GPU faults on every job)
rem   S:\gpuv.cmd C   GPU memory not cached (if the picture is garbled / has stale tiles)
rem   S:\gpuv.cmd D   outer-shareable memory (another cache setting to try after C)
rem   S:\gpuv.cmd E   none of the G77 settings from Samsung's driver
rem   S:\gpuv.cmd F   no GPU reset at start (if the driver hangs or fails at "reset")
rem   S:\gpuv.cmd G   one shader core only (if it crashes under load or gets hot)
rem   S:\gpuv.cmd H   tell Mesa the real chip (G77) instead of the G57
rem   S:\gpuv.cmd I   display only: the GPU is not used, the desktop still goes through the driver
rem   S:\gpuv.cmd J   Direct3D 10.0 instead of 10.1 (if apps crash in the user-mode driver)
rem   S:\gpuv.cmd K   B + C together
rem   S:\gpuv.cmd L   C + G + J (slowest, safest rendering)
rem   S:\gpuv.cmd M   hard GPU reset at start (if the first boot after TWRP hangs the GPU)
rem   S:\gpuv.cmd N   screen copy on one core (to compare with the default 4)
rem   S:\gpuv.cmd S   zero-copy display (ScanOut): the screen reads the GPU's frames directly, no copy
rem   S:\gpuv.cmd X   turn the driver off (Basic Display comes back after a restart)
rem   S:\gpuv.cmd Y   turn it back on
if not exist S:\EFI mountvol S: /S
set K="HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA000A\0\Device Parameters"
set V=%1
if "%V%"=="" (echo Give a letter, A to N, S, X or Y. See the top of S:\gpuv.cmd. & exit /b 1)
if /i "%V%"=="X" (pnputil /disable-device "ACPI\RWOA000A\0" & echo Driver off. Restart Windows. & exit /b 0)
if /i "%V%"=="Y" (pnputil /enable-device "ACPI\RWOA000A\0" & echo Driver on. Restart Windows. & exit /b 0)
for %%n in (R8sMmu R8sShare R8sCached R8sQuirks R8sReset R8sCores R8sProdId R8sNoGpu UmdDdi R8sJsFlush R8sCoherency R8sMemattrLo R8sMemattrHi R8sCopyThreads ScanOut) do reg delete %K% /v %%n /f >nul 2>&1
if /i "%V%"=="B" call :set R8sMmu 1
if /i "%V%"=="C" call :set R8sCached 0
if /i "%V%"=="D" call :set R8sShare 1
if /i "%V%"=="E" call :set R8sQuirks 0
if /i "%V%"=="F" call :set R8sReset 0
if /i "%V%"=="G" call :set R8sCores 1
if /i "%V%"=="H" call :set R8sProdId 0
if /i "%V%"=="I" call :set R8sNoGpu 1
if /i "%V%"=="J" call :set UmdDdi 100
if /i "%V%"=="K" (call :set R8sMmu 1 & call :set R8sCached 0)
if /i "%V%"=="M" call :set R8sReset 2
if /i "%V%"=="N" call :set R8sCopyThreads 1
if /i "%V%"=="S" call :set ScanOut 1
if /i "%V%"=="L" (call :set R8sCached 0 & call :set R8sCores 1 & call :set UmdDdi 100)
echo %V%> S:\r8s-gpuvariant.txt
echo Variant %V% set. Restart Windows, then S:\gpu.cmd to save the driver's log.
exit /b 0
:set
reg add %K% /v %1 /t REG_DWORD /d %2 /f >nul
echo   %1 = %2
exit /b 0
