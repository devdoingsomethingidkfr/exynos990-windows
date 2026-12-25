@echo off
rem r8s-woa: save the crash records from the System event log (Kernel-Power 41 has the bugcheck code and its 4 values) to the esp. Run as Administrator.
if not exist S:\EFI mountvol S: /S
wevtutil qe System /q:"*[System[(EventID=41 or EventID=1001 or EventID=161 or EventID=46)]]" /c:10 /rd:true /f:text > S:\r8s-evt.txt
wevtutil qe System /q:"*[System[(EventID=41)]]" /c:3 /rd:true /f:xml >> S:\r8s-evt.txt
reg query "HKLM\SYSTEM\CurrentControlSet\Control\CrashControl" >> S:\r8s-evt.txt
wmic pagefile list brief >> S:\r8s-evt.txt 2>&1
type S:\r8s-evt.txt | find /c /v "" 
echo Saved S:\r8s-evt.txt. Next: TWRP, then Pull-Logs.ps1 on the PC.
