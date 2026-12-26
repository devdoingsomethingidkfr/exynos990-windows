# GPU: Mali-G77 MP11 (r8sgpu)

Status: **built, not tested on the phone yet.**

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

To turn the GPU off again (for example after a crash at boot): TWRP, `.\Probe-Wifi.ps1 -Mode boot -Reboot` (without `-Gpu`). The GPU0 device then disappears and Windows goes back to the Basic Display Driver.
