@echo off
rem r8s-woa: tell Windows the Wi-Fi chip has no MSI (one shared interrupt line). Run as Administrator, then restart.
powershell -NoProfile -Command "Get-ChildItem 'HKLM:\SYSTEM\CurrentControlSet\Enum\PCI\VEN_17CB*' | Get-ChildItem | ForEach-Object { $k = $_.PSPath + '\Device Parameters\Interrupt Management\MessageSignaledInterruptProperties'; New-Item $k -Force | Out-Null; Set-ItemProperty $k MSISupported 0; 'MSI off: ' + $_.PSChildName }"
echo Restart Windows now.
