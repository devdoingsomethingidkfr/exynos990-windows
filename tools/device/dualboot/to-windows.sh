#!/system/bin/sh
# r8s-woa dual boot: start Windows next. Run as root:  su -c sh /sdcard/r8s-dualboot/to-windows.sh
# Writes the Windows UEFI (Mu.img, next to this script) to boot, erases Samsung's hypervisor
# (uh: Windows can't start with it), checks both, restarts. Android's own boot and uh are kept
# on the PC and in Windows; "Restart to Android" in Windows puts them back.
D=${1:-$(cd "$(dirname "$0")" && pwd)}   # Mu.img's folder: the argument, else next to this script
[ "$(id -u)" = 0 ] || { echo "Needs root: su -c sh $0"; exit 1; }
[ -f "$D/Mu.img" ] || { echo "No $D/Mu.img"; exit 1; }
[ -b /dev/block/by-name/win ] || { echo "This phone isn't set up for dual boot (no 'win' partition)."; exit 1; }
SIZE=$(stat -c %s "$D/Mu.img")
dd if="$D/Mu.img" of=/dev/block/by-name/boot bs=1048576 2>/dev/null && sync
A=$(sha256sum "$D/Mu.img" | cut -d' ' -f1)
B=$(head -c "$SIZE" /dev/block/by-name/boot | sha256sum | cut -d' ' -f1)
[ "$A" = "$B" ] || { echo "boot didn't verify ($B vs $A). Not restarting; fix it from TWRP (Switch-Os.ps1)."; exit 1; }
UH=$(blockdev --getsize64 /dev/block/by-name/uh)
dd if=/dev/zero of=/dev/block/by-name/uh bs="$UH" count=1 2>/dev/null && sync
echo "Windows next. Restarting..."
sleep 1
reboot
