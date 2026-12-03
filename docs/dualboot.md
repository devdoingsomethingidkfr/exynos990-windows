# Dual boot (Android + Windows)

Android keeps part of the data partition, Windows gets the rest. Switching takes seconds:
only the `boot` partition (Android's kernel / the Windows UEFI) and `uh` (Samsung's
hypervisor: Android needs it, Windows needs it erased) change.

## Setting it up (once)

Phone in TWRP, full backup done (`Backup-Android.ps1`: the safety net), then:

```powershell
cd D:\woa\r8s-woa\tools\device
.\Setup-DualBoot.ps1 -AndroidGB 60
```

It works in steps and remembers where it is; run it again whenever it says so.

1. **Save**: Android's boot and uh images, TWRP's own backup of `/data` (apps, settings,
   permissions, SELinux labels) and a copy of internal storage go to `D:\woa\dualboot`.
   The phone isn't changed (apart from the TWRP backup it writes into internal storage).
2. **Split**: userdata shrinks to `-AndroidGB`, `esp` + `win` take the rest. TWRP restarts.
3. **Back**: TWRP formats Android's smaller data partition (f2fs can't be shrunk in place),
   internal storage is copied back, TWRP restores `/data`. The phone starts Android: check it.
4. **Windows** (boot TWRP, run it again): builds Windows for the smaller `win`, copies it,
   switches to Windows.

If Android isn't right after step 3, `Restore-Android.ps1` puts the whole phone back,
partition table included.

Encrypted data: if Android's data uses file-based encryption, the script stops and asks for
`-AcceptEncryptedData`: TWRP's restore into a fresh partition may then not be accepted by
Android (it would ask for a reset), and the full backup is the way back.

## Switching

| From | To | How |
|---|---|---|
| Windows | Android | **Restart to Android** on the desktop (asks for administrator rights) |
| Android | Windows | the "Windows" app or quick settings tile (`Install-SwitchApp.ps1`; KernelSU Next: allow it as Superuser), or rooted: `su -c sh /sdcard/r8s-dualboot/to-windows.sh` |
| TWRP | either | `.\Switch-Os.ps1 -To windows` / `-To android` |

Windows driver updates no longer need a reinstall: `Push-Drivers.ps1` from TWRP, then the
installer script in Windows.
