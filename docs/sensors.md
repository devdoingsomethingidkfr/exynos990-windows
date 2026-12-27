# Sensors (accelerometer, gyroscope, magnetometer, light/proximity)

Status: **UEFI test written (steps 1-4), not tested.** `.\Probe-Wifi.ps1 -Mode shubtest -Reboot` (`-ShubStep 1..3` to stop earlier).

## Where they are

None of the motion sensors is wired to the Exynos 990 itself. They sit behind a **sensor hub**: the MCU inside the
Broadcom BCM4775 B1 GNSS chip (`compatible = "ssp,BCM4773"`), reached over **SPI 14** and five pins. Samsung's
`exynos9830-sensorhub_03.dtsi` (included by every `exynos990-r8s_eur_open_*.dts`) is pin for pin what Jesvi-iOS uses
on the S20 (`xnu/files/bsd/dev/redwood_ssp.c`, its header comment):

| Signal | Pin |
|---|---|
| SPI 14 (spi@10650000, USI mode word 0x10421044) | gpp3-4..7 (function 2, no pull), 25 MHz max, mode 3 |
| NSTDBY (`ssp-gps-pwr-en`) | gpp6-3, output |
| MCU_REQ | gpb0-5, output |
| MCU_RESP | gpm19-0, input |
| HOST_REQ | gpa1-7, input, pull-down |
| AP_SLEEP (`ssp-batch-wake-irq`) | gpa0-5, output high while the AP runs |
| SHUB_INT | gpa4-0 (gyro time stamps for the camera; unused) |
| supply `vdd_mcu_1p8` | S2MPS19 LDO21M |

## The hub's firmware

The hub's ROM must be sent a RAM patch at power-up. Samsung's kernel has one per phone in
`drivers/sensorhub/brcm/bbdpl/q_os/`: the S20 FE's is **`bbd_patch_file_r8.h`** (ASIC 0x004775B1, `HUBB20062500`,
patch address 0x00800161, the same as the S20's `picasso`). Its `<Blob=...>` hex is the binary: 367 records
`[0xF1][u16 length][u32 address][data]`, 336704 bytes. It is Broadcom's: it is **not** in this repository; the PC
keeps it at `D:\woa\fw-sensors\bcm_sensorhub_a1.bin` (made from the kernel header).

## Plan (Jesvi-iOS's steps on the S20)

1. UEFI `shubtest`: LDO21M on, USI14 clocks (CMU_PERIC0) and SPI set up, AP_SLEEP high, NSTDBY low 20 ms then high,
   an SSI read (control byte 0x50): what the hub's ROM says.
2. The ROM: autobaud burst, the transport layer's sync, the version (RPC 0x00 -> 0x03).
3. The patch: 367 WRITE_MEM RPCs (0x05, reliable packets), START_APP (0x2E) at 0x00800161, sync, version.
4. Samsung's sensor protocol (SSP, inside RPC 0x20/0x21): init done, WHOAMI, AP type/revision, sensor list.
5. Gyro and accelerometer samples in the log while the phone turns.
6. Windows: a sensor driver (SensorsCx) for the accelerometer (auto-rotate), gyro, magnetometer, light.

The protocol layers (SSI frames, Broadcom transport packets with CRC-8 0x4D, RPC TLVs, SSP) are documented in
Jesvi-iOS's `redwood_bcm_shub.h` (APSL 2.0) and Samsung's GPL `drivers/sensorhub/brcm/bbdpl/`; the port here is
written from those facts against Samsung's GPL code, not copied from the APSL files.
