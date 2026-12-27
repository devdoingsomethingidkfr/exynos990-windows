# GPU: Mali-G77 MP11 (r8sgpu)

Status: **built. The UEFI power-on works (2026-12-26): GPU_ID 0x90800011 (G77 r0p1), 11 shader cores (0x670077).**

## The pieces

| Piece | Where | What it does |
|---|---|---|
| GPU power-on | `R8sProbe.c` `GpuOn()`, mode `gputest` or `wifi boot gpu` | Powers the G3D domain like Samsung's kernel (`embedded_g3d_on` in `flexpmu_cal_local_exynos9830.h`), makes the GPU's registers reachable (DTZPC restore SMC `0x82000410(1, 0x18410204, 2)`), sets 260 MHz through ACPM DVFS (channel 0, G3D index 10, kHz), logs the GPU's ID registers to `r8s-probe.txt`. |
| ACPI device | `DSDT.asl` `GPU0`, `ACPI\RWOA000A` | Mali at 0x18500000, the PMU page 0x15862000, interrupts 333 (job), 334 (MMU), 332 (GPU). `_STA` reads `EMBEDDED_G3D_STATUS` (PMU+0x2204), so the device only exists when the UEFI powered the GPU. |
| Kernel driver | `drivers/r8sgpu` | WDDM display + render miniport. A port of Sexynos-WOA's Galaxy S8 Mali-G71 driver, which comes from gahingwoo's `wddm-mali-g52`. See `drivers/r8sgpu/NOTICE.md` for what changed. |
| User-mode driver | `maliumd_*.dll` | Mesa Panfrost under Mesa's D3D10 frontend, built by gahingwoo. The CI takes it from the woa-rockchip 0.6.3 driver package. It is not in this repository. |

## What is different from the Galaxy S8 driver

- Registers and the power-status bit for the Exynos 990.
- The Mali-G77's settings that Samsung's driver (kbase r38p1) applies: `SHADER_CONFIG` bit 29, the IDVS group size in `JM_CONFIG`, no bus limits in `L2_MMU_CONFIG`.
- GPU page tables in the AArch64 format. The G77 has no older Mali page-table mode.
- Mesa 26.2 has no G77 entry. The driver reports the G57's product ID (0x9003) to Mesa. The G57 and the G77 are the same Valhall v9 design; Samsung's driver gives them the same feature list.

## Testing

1. PC: `.\Build-Uefi.ps1`. Phone in TWRP: `.\Update-Phone.ps1 -NoDrivers`.
2. TWRP: `.\Probe-Wifi.ps1 -Mode boot -Gpu -Reboot`. The boot screen shows `GPU: ready` or `GPU: failed`.
3. Download the `r8s-drivers-arm64` artifact into `D:\woa\drivers`. TWRP: `.\Push-Drivers.ps1`.
4. Windows: Settings > Accessibility > Visual effects > Transparency effects **off** (Sexynos-WOA advises this). Then an admin Command Prompt: `mountvol S: /S`, `S:\drv.cmd`, restart.
5. Admin Command Prompt: `S:\gpu.cmd`. TWRP: `.\Pull-Logs.ps1`.

Samsung's bootloader leaves the GPU powered, so Windows finds it (and loads r8sgpu) even without `-Gpu`; `-Gpu` only adds the register unlock and the ACPM clock request. To keep the driver out (for example after a crash at boot): TWRP, `.\Probe-Wifi.ps1 -Mode boot -NoGpu -Reboot`. The UEFI then switches the GPU off, GPU0 disappears and Windows goes back to the Basic Display Driver.

## Variants

### If the boot screen says `GPU: failed` (UEFI side)

TWRP: `.\Probe-Wifi.ps1 -Mode boot -Gpu -GpuOpts <options> -Reboot`. Several options can be combined (`-GpuOpts low,bus`).

| Option | What it changes | Try it when the log says |
|---|---|---|
| `low` / `mid` | 156 / 572 MHz instead of 260 | anything odd with the clock; `low` is the safest |
| `nodvfs` | no ACPM call | the boot hangs after "DVFS channel" |
| `noprep` | only the PMU write, no PLL/mux steps | "domain does not come on" |
| `bus` | also switches the G3D bus/switch clock muxes to their PLLs | GPU_ID reads 0 or ffffffff, or jobs hang |
| `gates` | forces CMU_G3D's clock gates on | GPU_ID reads 0 |
| `s2mpu` | grants all RAM to the GPU's four S2MPUs (g3d0..3) with the generic HVC | MMU/bus faults on every job |
| `s2mpuw` | the same with the Wi-Fi HVC | `s2mpu` was refused |

The first log line `GPU: options ...` also records the bus muxes and gates as the bootloader left them.

### If Windows has trouble with the driver (Windows side)

Admin Command Prompt: `S:\gpuv.cmd <letter>`, restart. `S:\gpu.cmd` then records which variant was active.

| Letter | Change | For |
|---|---|---|
| A | defaults | |
| B | older Mali page-table format | the GPU faults on every job (MmuStatus in the log) |
| C | GPU memory not cached | garbled picture, stale tiles |
| D | outer-shareable memory | after C, another cache setting |
| E | none of Samsung's G77 settings | hangs right after start |
| F | no GPU reset at start | the log stops at the reset step |
| G | one shader core | crashes under load, heat |
| H | Mesa told the real chip (G77) | if the G57 disguise causes wrong rendering (Mesa may refuse it) |
| I | display only (GPU not used) | desktop through the driver without 3D, to separate display from GPU problems |
| J | Direct3D 10.0 instead of 10.1 | apps crash in the user-mode driver |
| K | B + C | |
| L | C + G + J | slowest, safest rendering |
| X / Y | driver off / on | back to Basic Display without TWRP |

The registry values behind the letters (Device Parameters of `ACPI\RWOA000A\0`): `R8sMmu`, `R8sShare`, `R8sCached`,
`R8sQuirks`, `R8sReset`, `R8sCores`, `R8sProdId`, `R8sNoGpu`, `UmdDdi`, `R8sJsFlush`, `R8sCoherency`, `R8sMemattrLo/Hi`.

## Smoothness (2026-12-27)

| What | How to turn it on | Where |
|---|---|---|
| Zero-copy display (ScanOut): the panel reads the GPU's frames from contiguous slots below 4 GB, no SysMMU | `S:\gpuv.cmd S` | driver |
| Vsync on the panel's real frame starts (DECON FRAME_COUNT) | on with `S` (`VsyncTe 0` turns it off) | driver |
| 120 Hz: Windows told the panel's real rate, only if measured >= 100 Hz (`PanelHz`) | `S:\gpuv.cmd R` (implies S) | driver |
| Temperatures, live clocks, heat safety (90 C: safe clocks, back below 80 C) through ACPM | `S:\gpuv.cmd T` | driver |
| Faster clocks every boot: memory 2028, A55 1456, A76 1794, GPU 572 MHz | `.\Probe-Wifi.ps1 -Mode boot -Perf -Reboot` | UEFI |
| M5 big cores 1586 MHz too | add `-PerfM5` | UEFI |
| GPU at another clock (572, 702 ...) | add `-GpuMhz 702` | UEFI |

Several letters at once: `S:\gpuv.cmd S R T`. Each run clears the others first.

Sources: Jesvi-iOS (MiniIOMobileFramebuffer.cpp: flips, frame counters; redwood_exynos_acpm.c: clock tables,
thermal steps; its 120 Hz switch is for the S20's S6E3HAB panel, not used here). The S20 FE mainline Linux port
(bshbsh404/galaxy-s20fe-mainline-linux, GPL-2.0: exynos990-dpu.c "the bootloader's TE runs ~118 Hz", the
ACPM TMU channel 9 thermal driver, the ACPM MINLOCK limits). The S20 FE shipped with three panels (EA8076,
EA8079, S6E3FC3): no panel command is sent.

Logs (S:\gpu.cmd): `PanelHz`, `Hz120`, `Wd_VsyncTeHits/Miss`, `Wd_Scan*`, `T_Big/T_Mid/T_Little/T_G3d`,
`Clk*Khz`, `ThermalSteps`, `ThermalStatus`; the UEFI log has `clocks:` lines and `DPU: panel refresh`.

`-PerfMax` (with `-Perf`): the big cores at Jesvi-iOS's frame floor, A76 2106 and M5 1898 MHz (the desktop's frame
is processor work). With `S:\gpuv.cmd T` a hot step (90 C) drops to A55 1053, A76 1482, M5 1196, GPU 455 and comes
back to `-Perf -PerfM5`'s clocks below 80 C. The 8-core UEFI also gives Windows the cores' efficiency classes
(A55 0, A76 1, M5 2; `noeff` in r8s-cores.cfg leaves them at 0). 2026-12-27, -Perf -PerfM5, 120 Hz, classes:
best second 120 fps; busy seconds 9 smooth, 21 medium, 48 slow (at 120 Hz "slow" is under 72 fps).
