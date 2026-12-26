@echo off
rem r8s-woa: back to 5 V only when the USB-C controller detects an OTG device. Run as Administrator, then restart.
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0007\0\Device Parameters" /v ForceOtg /t REG_DWORD /d 0 /f
echo Restart Windows now.
