# Cameras

Status: **main and front cameras take photos in the UEFI test (2026-12-27); r8scam 0.2 (main camera in Windows)
built, not tested yet.**

## Windows (r8scam 0.2)

1. UEFI boot option: `.\Probe-Wifi.ps1 -Mode boot -Cam` (add your usual `-Gpu -Perf ...`). Every boot the UEFI turns
   on the camera power domain, its D-TZPC (an SMC) and the camera rails; the sensors stay in reset.
2. `r8scam.sys` wakes the main camera when an app opens it: Samsung's tables, CSIS0 C-PHY, WDMA2 streaming into 4
   buffers, 960x720 YUY2 (2x2 Bayer bins, black level, grey-edge white balance, Jesvi-iOS's colour matrix, lens
   shading, tone curve), auto-exposure, a contrast autofocus sweep about a second after opening.
3. State: `S:\cam.cmd` in Windows writes `S:\r8s-cam.txt` (Services\r8scam\Status: Phase, SensorId, Frames,
   exposure, white balance, AfLens); `Pull-Logs.ps1` fetches it.

| Camera | Sensor | I2C | Master clock | Reset |
|---|---|---|---|---|
| Main (12 MP) | Samsung S5K2LD | bus 2, hsi2c@10580000 (gpp0-6/7), 0x10 | CIS_CLK0 (gpc0-0) | gpm22 |
| Front (32 MP) | Sony IMX616 | bus 1, hsi2c@10560000 (gpp0-2/3), 0x1A | CIS_CLK1 (gpc0-1) | gpm11 |
| Telephoto (8 MP) | SK hynix HI847 | bus 0, hsi2c@10550000 (gpp0-0/1), 0x21 | CIS_CLK2 (gpc0-2) | gpm32 |
| Ultra-wide (12 MP) | Samsung S5K3L6 | bus 5, hsi2c@15D70000 (gpm14/15), 0x2D | CIS_CLK3 (gpc0-3) | gpm33 |

Power rails come from the main PMIC (S2MPS19 LDO17M VDDIO 1.8 V for all; LDO23M/LDO20M/LDO19M, LDO18M, LDO8M per
camera) and GPIO-switched LDOs (gpm27, gpp2-6, gpa1-4, gpp5-2, gpg1-2). Everything is from the phone's live device
tree and Samsung's kernel (`is-cis-*.c`, `s2mps19_regulator.c`, `pinctrl-exynos-arm64.c`, `cmucal-sfr.c`).

## Stages

1. **Can we talk to the sensors?** (`R8sProbe` `camtest`) Power, clock, reset, read the ID registers. Done, not tested.
   Windows side: `r8scam` 0.1, a camera device that shows a test picture (Microsoft's AVStream sample), so
   the Camera app opens it.
2. **One raw frame.** Stream-on register list for one sensor (Samsung's setfile tables), the MIPI receiver
   (CSIS) and its DMA writing raw Bayer frames to RAM, the S2MPU grants for `csis_d0/d1`. No ISP: the ISP needs
   Samsung's firmware.
3. **Windows.** `r8scam` takes frames from the CSIS instead of the synthesizer, debayers them (CPU), offers NV12/YUY2.
4. Exposure/gain from the driver, the other cameras, the flash (RT8547).

## Testing stage 1

PC: `.\Build-Uefi.ps1`. TWRP: `.\Update-Phone.ps1 -NoDrivers`, then
```
.\Probe-Wifi.ps1 -Mode camtest -Reboot
```
Then TWRP again and `.\Pull-Logs.ps1` (the result is in `r8s-probe.txt`). The test runs once; put the normal boot
mode back with `.\Probe-Wifi.ps1 -Mode boot -Reboot` (add `-Gpu` if you use the GPU).

Variants (`-CamOpts`, several allowed):

| Option | When |
|---|---|
| `0` `1` `2` `3` | test one camera only (main, front, telephoto, ultra-wide) |
| `scan` | list every I2C address that answers (if the sensor answers at another address) |
| `slow` | 20 µs per I2C bit instead of 5 (long lines, weak pull-ups) |
| `nomclk` | no master clock (to see whether the clock is what's missing) |
| `vset` | set an LDO's voltage to the DT's value if it differs (otherwise that rail is left off for safety) |
| `keep` | leave the cameras powered after the test |

Example: `.\Probe-Wifi.ps1 -Mode camtest -CamOpts 0,scan,slow -Reboot`
