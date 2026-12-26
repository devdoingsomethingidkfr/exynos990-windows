@echo off
rem r8s-woa: 5 V on the USB-C port whenever no charger/PC is attached (for hubs the USB-C controller does not detect). Run as Administrator, then restart.
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0007\0\Device Parameters" /v ForceOtg /t REG_DWORD /d 1 /f
echo Restart Windows now.
