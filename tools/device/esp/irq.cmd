@echo off
rem r8s-woa: give the Wi-Fi device the interrupt again (default). Run as Administrator, then restart.
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0008\0\Device Parameters" /v ChildIrq /t REG_DWORD /d 1 /f
echo Restart Windows now.
