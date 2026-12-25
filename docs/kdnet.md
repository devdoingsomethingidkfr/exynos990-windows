# Internet from the PC over USB (KDNET USB EEM)

Windows' kernel debugger can run over a USB cable on Arm devices (KDNET-EEM-USB). While it
runs, Windows also shows a "Microsoft Kernel Debug Network Adapter" that carries normal
network traffic, so the PC can share its internet with the phone (Internet Connection
Sharing).

The UEFI's DBG2 table (R8sAcpi/DBG2.aslc) describes the DWC3 USB controller (\_SB.USB0,
0x10E00000) as debug port 0: type NET (0x8003), subtype 0x5143, the device-mode USB
controller kd_8003_5143.dll drives. Untested: whether that DLL works with the Exynos DWC3.

While the debugger owns the USB controller, USB host (hubs, OTG) is off.

Phone (Windows, Administrator command prompt), then restart:

    bcdedit /debug on
    bcdedit /dbgsettings net hostip:192.168.137.1 port:50000 key:1.2.3.4
    bcdedit /set {dbgsettings} busparams 0

PC: WinDbg, File > Attach to kernel > Net, port 50000, key 1.2.3.4; connect the phone with
USB. A "Windows KDNET USB-EEM Network Adapter" appears on the PC. Share the PC's internet
to it: Control Panel > Network Connections > the internet adapter > Properties > Sharing.

Off again: `bcdedit /debug off` on the phone.
