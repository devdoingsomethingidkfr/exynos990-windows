# r8sgpu: origin and licence

GPL-2.0 (see `LICENSE`, the upstream text). This subtree stays GPL-2.0.

- Source: [Lumid-Off/Sexynos-WOA](https://github.com/Lumid-Off/Sexynos-WOA) `Drivers/Exynos8895MaliWddm`
  (commit adbcd62, Dec 4 2026), the Galaxy S8's Mali-G71 WDDM driver.
- Which is derived from [gahingwoo/wddm-mali-g52](https://github.com/gahingwoo/wddm-mali-g52)
  (`drivers/maliwddm`, `drivers/common/maligpu`, `include/maliwddm_abi.h`), Copyright Ga Hing Woo.
  `cache.asm` is taken from there unchanged.
- Hardware details for the Exynos 990 (G3D power domain, Mali-G77 quirks) come from Samsung's
  kernel for the S20 series (LineageOS android_kernel_samsung_universal9830, `bv_r38p1`).

## What changed for the r8s (Galaxy S20 FE, Exynos 990, Mali-G77 MP11)

- Registers: Mali at 0x18500000, the PMU page 0x15862000 (EMBEDDED_G3D_STATUS +0x204, bit 0).
- GPU_ID gate: tTRx (0x9000) instead of the G71.
- tTRx quirks as kbase r38p1: SHADER_CONFIG SC_VAR_ALGORITHM, JM_CONFIG IDVS group size 0xF,
  L2_MMU_CONFIG AID limits cleared.
- GPU page tables in the AArch64 4 KB format (Valhall has no legacy Mali LPAE mode).
- The UMD (Mesa Panfrost, 26.2) has no G77 entry: the KMD reports the G57 product id (0x9003),
  the same Valhall v9 job-manager design.
- `cache.c` (clang inline asm) replaced by upstream's `cache.asm` so MSVC builds it.

The user-mode half (`maliumd_*.dll`, Mesa, MIT) is not in this repository: the CI takes it from
gahingwoo's woa-rockchip 0.6.3 driver package when it builds the r8sgpu package.
