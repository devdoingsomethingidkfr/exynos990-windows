# The other Exynos 990 S20 phones

The S20 FE (r8s) is where everything was developed and tested. The Galaxy S20 (x1slte, x1s),
S20+ (y2slte, y2s) and S20 Ultra (z3s) are built from the same sources. This page says what
that is based on and what to check first on one of them.

## What is the same, and how we know

From Samsung's board device trees (LineageOS `android_kernel_samsung_universal9830`,
`arch/arm64/boot/dts/samsung/exynos990-<codename>_*.dts` and the `exynos9830-hubble*` /
`exynos990-r8s*` includes) and Mu-Silicium's x1s package:

| Part | S20 FE | S20 / S20+ / S20 Ultra | Same code? |
|---|---|---|---|
| SoC, GIC, UFS, microSD, PMU, USB DWC3 + PHY | S5E9830 | S5E9830 | yes |
| USB-C / charger | MAX77705 on HSI2C 7 (`universal9830_if-pmic-max77705.dtsi`) | same include | yes (UsbHostDxe) |
| Side keys | gpa0-4 down, gpa0-3 up, gpa2-4 power | same (`hubble_input_common`) | yes |
| Boot image DTB | Mu's `r8s.dtb` | Mu's `x1s.dtb` is the same generic Exynos 990 DTB | yes |
| Debug-snapshot region (r8slog's RAM log at `0xFDB10000`) | `exynos9830-rmem.dtsi` | same SoC include | yes |
| Panel / frame buffer | 1080×2400 | 1440×3200 (Mu's x1s uses this) | generated |
| Touch | Zinitix ZT7650 @ 0x20, power from `gpm21-0` | Samsung LSI S6SY79A @ 0x48, power from S2DOS05 (boot-on) | driver has both |
| RAM | 6 or 8 GB | 8 (LTE), 12 (5G), 12/16 GB (Ultra) | read at run time |

The 5G and LTE versions of a model differ in the modem only, which Windows doesn't use.

## RAM size and EL2 memory

Mu-Silicium reads the RAM size at run time. The one fixed entry that depended on it was the
EL2 early memory Samsung's bootloader keeps at the top of DRAM (r8s 8 GB: `0x9_FEC00000`
+20 MiB; x1s 12 GB: `0xA_FE800000` +24 MiB). That entry is gone: the generated
RamManagerLib now leaves the top 64 MiB of whatever RAM the phone has out of the memory map.
This also fixes the 6 GB S20 FE, where the old fixed entry pointed past the end of RAM.

## What to check first on an untested phone

1. **UEFI** (`Mu-<codename>.img`): the Silicium logo and boot menu appear, the picture is the
   right size. Then the UEFI Shell from the ESP (`Partition-Phone.ps1` step).
2. **R8sDiag** (`\r8s-diag.txt` on the ESP, `Pull-Logs.ps1`): the memory map and the self-tests.
3. **Windows**: same steps as the S20 FE. Touch starts in mouse mode; if it doesn't move the
   pointer, the registry values under `Enum\ACPI\RWOA0005\0\Device Parameters` say why
   (`State` 3 = no answer at 0x48, 4 = the chip stays in boot mode, `BootStatus`).

Not verified for these phones: the bootloader binary revisions that accept Mu-Silicium
(BIT-23/24 for the S20 FE), and whether erasing `uh` behaves the same.
