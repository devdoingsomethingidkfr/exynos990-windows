@echo off
rem r8s-woa: back to Windows' own kernel. Run as Administrator.
bcdedit /deletevalue {current} kernel
echo Back to ntoskrnl.exe.
