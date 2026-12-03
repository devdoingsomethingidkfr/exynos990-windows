# The installer app

`exynos990-windows-installer-<x64|arm64>.zip` (from a release, or the "Build installer app"
workflow): unzip it anywhere, run `Exynos990WindowsInstaller.exe` (it asks for administrator
rights: building the Windows image needs DISM). Keep the `scripts` folder next to the exe.

**The user does:** unlock the bootloader, turn on USB debugging (the app's guide page walks
through both), and press phone buttons when the app asks.

**The app does, in order** (each step resumes if something stops it):

1. checks the PC (NTFS work folder with ~80 GB free; default `<biggest non-C: drive>\woa`);
2. downloads Google's platform-tools; checks Samsung's USB driver (opens its page if missing);
3. finds the phone over adb, refuses a locked bootloader or a phone that isn't an Exynos S20;
4. downloads `Mu-<device>.img`, `esp-<device>.img.gz` and the drivers from the newest release
   that has them, checked against the release's `SHA256SUMS`;
5. gets Windows 11 23H2 ARM64 from Microsoft through UUP dump (or uses a picked / existing ISO);
6. TWRP: if the phone isn't in TWRP, restarts it into Download mode and flashes ArtisanROM's
   TWRP package (its own Odin-protocol client on Samsung's COM port, no Odin/Zadig). Only
   `recovery` and `vbmeta*` from the package are written, since the backup hasn't happened yet;
7. `Backup-Phone.ps1` + `Backup-Android.ps1`;
8. asks once before anything destructive;
9. `Flash-Uefi.ps1`, `Erase-UH.ps1`, `Partition-Phone.ps1` (+ TWRP restart),
   `Build-WindowsImage.ps1`, `Flash-Windows.ps1`, then restarts the phone into Windows.

**Restore Android:** phone in TWRP (or the app tells how), pick the backup, press the button:
`Restore-Android.ps1` pass 1 (partition table), TWRP restart, pass 2 (every partition, checked),
restart to Android.

The scripts run unattended through two environment variables: `WOA_ROOT` (work folder, default
`D:\woa`) and `WOA_YES=1` (answers the YES prompts; the app asked the user once). Restore-Android
exits with 3 after pass 1.

Device list and download links: `installer/S20Installer/manifest.json`. The app reads the copy
on the `main` branch when it can, so links can be fixed without a new app.

Untested parts: the Download-mode flasher (written from Heimdall's protocol description, never
run against a phone), the UUP dump download, and the whole flow on hardware.
