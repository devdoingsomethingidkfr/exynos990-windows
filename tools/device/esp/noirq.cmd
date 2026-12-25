@echo off
rem r8s-woa test: Wi-Fi device without the interrupt (undo: S:\irq.cmd). Run as Administrator, then restart.
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0008\0\Device Parameters" /v ChildIrq /t REG_DWORD /d 0 /f
echo Restart Windows now.
