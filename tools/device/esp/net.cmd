@echo off
rem r8s-woa: Wi-Fi state for Pull-Logs (S:\r8s-net.txt). Run as Administrator while connected to Wi-Fi.
if not exist S:\EFI mountvol S: /S
set O=S:\r8s-net.txt
echo === r8spcie counters === > %O%
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0008\0\Device Parameters" >> %O% 2>&1
echo === S2MPU (UEFI probe) === >> %O%
find "S2MPU" S:\r8s-probe.txt >> %O% 2>&1
echo === ipconfig === >> %O%
ipconfig /all >> %O% 2>&1
echo === wlan === >> %O%
netsh wlan show interfaces >> %O% 2>&1
netsh wlan show drivers >> %O% 2>&1
echo === packets per interface === >> %O%
netsh interface ipv4 show subinterfaces >> %O% 2>&1
netstat -e >> %O% 2>&1
powershell -NoProfile -Command "Get-NetAdapterStatistics | Format-List Name,ReceivedBytes,ReceivedUnicastPackets,ReceivedBroadcastPackets,ReceivedDiscardedPackets,ReceivedPacketErrors,SentBytes,SentUnicastPackets,SentBroadcastPackets,OutboundDiscardedPackets,OutboundPacketErrors" >> %O% 2>&1
echo === WLAN events === >> %O%
wevtutil qe Microsoft-Windows-WLAN-AutoConfig/Operational /c:40 /rd:true /f:text >> %O% 2>&1
echo === System events (driver) === >> %O%
wevtutil qe System /q:"*[System[(Level=1 or Level=2 or Level=3)]]" /c:40 /rd:true /f:text >> %O% 2>&1
echo Saved %O%. Next: TWRP, then Pull-Logs.ps1 on the PC.
