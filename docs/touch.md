# Touch screen (r8stouch.sys)

One driver for both touch controllers of the Exynos 990 S20 phones; the INF picks the chip
from the ACPI ID (it writes `Device Parameters\Chip`):

| Phones | ACPI ID | Controller | I2C | Status |
|---|---|---|---|---|
| S20 FE (r8s) | `RWOA0003` | Zinitix ZT7650 | `0x20` | works |
| S20, S20+, S20 Ultra (x1s, x1slte, y2s, y2slte, z3s) | `RWOA0005` | Samsung LSI S6SY79A (`sec_ts`, "y79a") | `0x48` | untested |

Both are on the same pins (HSI2C_15: `gpp5-6` SCL, `gpp5-7` SDA; attention `gpa1-0`), bit-banged.

## Mode (all phones)

`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA000x\0\Device Parameters\Mode` (DWORD),
read when the device starts (restart after changing it):

| Mode | Windows sees | Notes |
|---|---|---|
| 1 (default in WinPE) | an absolute mouse: a finger moves the pointer, touching = left button | needed in WinPE, which has no touch input |
| 2 (default in Windows) | a 10-finger HID touch screen | full Windows: touch keyboard pops up in text boxes, gestures |
| 3 | both | **don't**: each tap is delivered twice (mouse click + touch), so double-clicks everywhere |

Out of mode 3 without a keyboard: Registry Editor (Start → Windows Tools) opens keys with a
tap (the doubled tap is a double-click), and typing any digit other than 1–3 into `Mode`
(e.g. `00`) falls back to the default after a restart. Without a `Mode` value the driver
picks 2 in Windows and 1 in WinPE (it looks for the `Control\MiniNT` key).

## Samsung LSI S6SY79A (S20 / S20+ / S20 Ultra)

From Samsung's `sec_ts` driver (`drivers/input/touchscreen/sec_ts/y79a`) and the board DTs:

| | |
|---|---|
| Power | S2DOS05 LDO2 (`tsp_io`, 1.8 V) and LDO3 (`tsp_avdd`, 3.0 V), `regulator-boot-on`: left on by the bootloader, so no power control here |
| Protocol | one-byte commands, a read = command, stop, read (the DT sets `stop-after-trans` for LSI ICs). `0x55` boot status (`0x20` = app mode; else `0x12` reset and wait), `0x22` device id, `0x10` sense on, `0x62` clear event stack |
| Events | `0x60` reads one 16-byte event; byte 7 bits 4:0 = events still queued, read with `0x61`. Coordinate events have the ZT7650 layout, but touch ids start at 1; coordinates 0..4095 (`sec,max_coords`) |
| Registry | `BootStatus`, `ChipCode` (device id bytes 0-2), `Revision`, plus the counters below |

## Zinitix ZT7650 (S20 FE)

The S20 FE's panel controller is a **Zinitix ZT7650** at I2C address `0x20`.
`drivers/r8stouch` is a port of the r8sios XNU driver
(`xnu/files/bsd/dev/redwood_zinitix.c`, working under iOS on this phone):

| | |
|---|---|
| Bus | bit-banged on the HSI2C_15 pins: `gpp5-6` SCL, `gpp5-7` SDA (PERIC1 pinctrl `0x10730000`) |
| Power | `tsp_ldo_en` (3.0 V), enabled by `gpm21-0` (CMGP pinctrl `0x15C30000` + `0x2A0`) |
| Attention | `gpa1-0` (ALIVE pinctrl `0x15850000` + `0x20`), low while events are queued; polled |
| Protocol | 16-bit LE registers; vendor power-on (`0x10F0` enable, `0x17F0` chip code `0xE650`, `0x14F0`, `0x12F0`, `0x11F0` program start), then `0x0000` reset, touch mode `0`; 16-byte event records at `0x0200`/`0x0201` |
| Windows | KMDF lower filter under inbox `mshidkmdf.sys`. `Device Parameters\Mode`: 1 = absolute mouse (default; one finger moves the pointer, touching = left click), 2 = 10-finger HID touch screen, 3 = both |

ACPI: `\_SB.TSC0`, `_HID` `RWOA0003`, `_CRS` = the three pinctrl blocks.

## Install into the desktop WinPE

1. Unzip the **r8s-drivers-arm64** artifact of *Build Windows drivers (ARM64)* into `D:\woa\drivers`.
2. Administrator PowerShell: `tools\windows\Add-DesktopPe.ps1` (copies the drivers into
   `boot.wim` and runs `X:\r8s\install-drivers.cmd` when the desktop starts).
3. Phone in TWRP: flash a UEFI that has `TSC0`, then `tools\device\Deploy-DesktopPe.ps1 -NewBootMgr`
   (the 23H2 BCD has `testsigning` on, which test-signed drivers need).

## Reading what it did

After a restart: boot TWRP, run `tools\device\Pull-Logs.ps1`; the driver install and the touch state (every 30 s) are in `r8s-winlog.txt`. On the phone: `regedit` →
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RWOA0003\0\Device Parameters`:

| State | Meaning |
|---|---|
| 0 | hardware mapped, polling thread not started yet |
| 1 | running: the controller answered and was initialised |
| 2 | the bus is held low (no power to the controller?) |
| 3 | nothing answers at `0x20` |
| 4 | the software reset was not acknowledged |
| 5 | the touch-mode write was not acknowledged |

Also: `ChipCode` (`0xE650` = 58960 for a ZT7650; `0x17F0` = the firmware did not start),
`Revision`, `Firmware`, `ResolutionX/Y`, `Attempts`, and every ~30 s `Reads`, `Events`,
`FailedReads`.
