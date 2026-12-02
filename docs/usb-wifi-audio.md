# USB, Wi-Fi and sound on r8s: what the hardware is and how to get each into Windows

Sources for the hardware facts: the stock G780FXXSOFYJ1 `boot.img` DTB and `dtbo.img`
(hw rev 5+ overlay), LineageOS `android_kernel_samsung_universal9830` (lineage-23.1),
Mu-Silicium `S5E9830Pkg/Library/PlatformUsbfnLib`, and the WinPE logs of 12 Nov
(`D:\woa\logs\20261112-120249`).

## Summary

| | Hardware | State | Next step | Effort |
|---|---|---|---|---|
| **USB host** | DWC3 at `0x10E00000` (SPI 310 = GSIV 342), Samsung USB 3.1 combo PHY at `0x10C00000`, MAX77705 Type-C/charger on HSI2C 7 | Inbox `usbxhci` loads, root hub works, an attached device fails with *Device Descriptor Request Failed* (code 43) | UsbHostDxe: switch the PHY to real host mode, set GUCTL as Samsung does (changed in UsbHostDxe, not yet tested) | small |
| **Network** | — | — | Once USB host works: a USB-C Ethernet/NCM adapter or phone tethering (inbox `UsbNcm.sys`) | none |
| **Wi-Fi** | Qualcomm QCA6390 on PCIe ch0 (`pcie@133B0000`), BT over UART | Nothing | Hard: Windows only drives ECAM-compliant PCIe, and this DWC host is not; MSI is the DWC internal controller | large |
| **Sound** | ABOX audio DSP subsystem; 2× Cirrus CS35L41 smart amps (TDM on ABOX UAIF2, I2C bus 31); DMICs via VTS; no headphone jack | Nothing | First USB-C audio (inbox USB Audio 2); speakers need an ACX/PortCls driver for ABOX + CS35L41 | large |

So the order is: **USB host first** — it unlocks network (USB Ethernet/NCM), sound
(USB-C headphones/DACs), keyboards and storage with no new Windows drivers.

## 1. USB host

### Hardware (stock DT)

- `usb@10E00000` → `dwc3`: `dr_mode = "otg"`, SPI 0x136 (= 310, GSIV 342, level),
  `phys = usb2-phy, usb3-phy` from `phy@10C00000`, `enable_sprs_transfer = <1>`,
  `adj-sof-accuracy = <0>`, `is_not_vbus_pad = <1>`, `ldos = <3>`, `ldo_number = <10 11 12>`.
- `phy@10C00000` `samsung,exynos-usbdrd-phy`, `phy_version = 0x301`, combo PHY, `pmu_offset = 0x72c`.
- PHY supplies (most likely what `ldo_number` refers to): S2MPS19 `LDO10M` (0.7–1.1 V), `LDO11M` (1.6–1.95 V), `LDO12M` (1.7–3.35 V),
  all `regulator-boot-on`. The S2MPS19 is reached through **ACPM IPC channel 2**, not
  directly (the same reason PmicDxe hangs). They are on at boot, which is why
  UEFI USB device mode works; nothing in Windows needs to touch them as long as
  nothing turns them off.
- VBUS and the D+/D− mux are in the **MAX77705** (`max77705@66` on `hsi2c@105C0000`,
  bus 7). UsbHostDxe already does OTG boost (charger page 0x69) and the MUIC
  `CTRL1_W = COM_USB` mailbox command (USB-C page 0x25).

### What the logs show

WinPE (12 Nov): `ACPI\RWOA0001` binds `usbxhci` ("Standard USB 3.10 eXtensible Host
Controller"), `USB\ROOT_HUB30` starts, the attached device shows as
`USB\VID_0000&PID_0002` *Unknown USB Device (Device Descriptor Request Failed)*,
problem code 43. So the controller, interrupt, VBUS and the D+/D− mux work: the port
sees a connect and resets it, but the first control transfer fails.

Full Windows has not been tested with an OTG adapter since; do that after the fix.

### Two differences from Samsung's kernel (fixed in UsbHostDxe)

1. **The PHY is still in device mode.** UsbHostDxe calls `UsbfnPlatformPhyInit()`
   (Mu's device-mode init), which sets `USBCON_UTMI` (`0x10C00050`)
   `FORCE_BVALID | FORCE_VBUSVALID` and `USBCON_HSP` (`0x10C00054`)
   `VBUSVLDEXTSEL | VBUSVLDEXT`. UsbHostDxe then only adds the D+/D− pull-downs.
   Samsung's `phy_exynos_usb_v3p1_config_host_mode()`
   (`drivers/phy/samsung/phy-exynos-usb3p1.c`) sets the pull-downs **and clears all
   four**. Samsung's own comment calls the HSP step "Disable Pull-up Register": with
   `VBUSVLDEXT` set the PHY keeps its device-side D+ pull-up, so the port is half host,
   half device. That matches "connect seen, descriptor read fails".
2. **GUCTL.** Samsung's `dwc3_core_init()` always sets `GUCTL.USBHSTINAUTORETRYEN`
   (bit 14), and with `enable_sprs_transfer = <1>` also `GUCTL.SPRSCTRLTRANSEN`
   (bit 17, "sparse control transaction"). The same bit was proposed upstream as a
   DWC3 host quirk for devices that otherwise fail `device descriptor read`.
   Windows' `usbxhci` doesn't know DWC3 global registers, so the firmware must set them.
   They are set after the core soft reset in UsbHostDxe.

Other Samsung settings, kept as they are for now: `GCTL.PWRDNSCALE` = 26 MHz/16 kHz
(1625), `GCTL.SOFITPSYNC` cleared, `GUSB2PHYCFG.SUSPHY/ENBLSLPM` set (UsbHostDxe
clears them, like Linux's `dis_u2_susphy` quirk: safer for a first test). `GFLADJ`
is untouched because the r8s DT has no `snps,quirk-frame-length-adjustment`.

### Test plan

1. Build UEFI, flash, boot full Windows with an OTG adapter + a USB stick or keyboard
   plugged in **before** power-on (a later attach re-opens the MUIC switch).
2. Device Manager: the device should enumerate. If it still fails, R8sDiag should
   dump `0x10C00050/54` and DWC3 `GCTL/GUCTL/GUSB2PHYCFG/PORTSC` after
   ExitBootServices (via the r8slog RAM log) to compare with Samsung's values.
3. If it works: try a USB-C Ethernet adapter (NCM or a Realtek/ASIX with an ARM64
   driver) and USB-C headphones.

### Later

- **Hot-plug / role switch.** Today the role is fixed at boot (host if VBUS is absent,
  untouched if a PC is attached). A proper solution is a small KMDF driver for the
  MAX77705 CC interrupt that re-sends `COM_USB` on attach and switches between host
  (xHCI) and device (Windows' Synopsys UFX driver) — that is what Windows' URS
  (USB role switch) stack does on Qualcomm phones. Not needed for a docked setup.
- **SuperSpeed.** The PHY node also maps a combo PHY (`0x10AE0000`, `0x10AF0000`,
  `has_combo_phy = <1>`; on Exynos this is usually the USB3/DisplayPort PHY); start with USB 2.0 only and check `Platform.SuperSpeedPhyDisabled`.

## 2. Wi-Fi and Bluetooth (QCA6390)

### Hardware

- `qcom,cnss-qca6390`: `wlan-en-gpio` = gpb0-4 (via fixups), host-wake = gpa0-7,
  supply `VDD_WIFI_0P95` (S2MPS19 `BUCK4M`, also the BT supply), a 40 MB reserved
  `wifi_region` (`shared-dma-pool`, allocated in `0x8000_0000`–`0xFFFF_FFFF`).
- PCIe channel 0, `pcie@133B0000` (`samsung,exynos-pcie`, IP 0x983000), 1 lane,
  overlay sets `max-link-speed = <2>`, `use-msi = "true"`, `ep-device-type = <5>`
  (QC Wi-Fi). Registers: elbi `0x133B0000`, phy `0x133E0000`, dbi `0x133F0000`,
  pcs `0x133D0000`, config window `0x11FFE000` (8 KB), memory window
  `0x11000000`–`0x11FEFFFF`; one SPI 0x13a (= 314, GSIV 346).
  PCIe ch1 (`pcie@13D20000`) is the modem (`ep-device-type = <4>`).
- Bluetooth is the same chip over a UART (`qca,qca6390` node with three GPIOs).
- Linux uses Qualcomm's CNSS2 + MHI stack. Windows has an ARM64 Qualcomm driver for
  "QCA639x" (`qcwlan6800sc8180.inf`, made for Snapdragon 8cx / SC8180X laptops),
  which binds `PCI\VEN_17CB&DEV_1101`.

### Why it's hard

1. **Windows only enumerates PCIe through ECAM** (MCFG). The DWC root complex has its
   root port config in DBI and reaches devices through an iATU-mapped 8 KB CFG0
   window: not ECAM. The Raspberry Pi 4 has the same problem; its UEFI exposes the
   one device behind the bridge (VL805 xHCI) as a plain ACPI platform device instead.
   That trick works for xHCI (no PCI driver needed) but not for a Wi-Fi chip whose
   driver is a PCI driver.
2. **No usable MSI for Windows.** The GIC is GICv2 without v2m frames; MSIs go to
   the DWC internal MSI controller and come out as the single ELBI SPI. Windows can't
   program that, so the Wi-Fi driver would get only INTx, and even INTx needs the
   Samsung ELBI IRQ status cleared, which no generic driver does.
3. **Bring-up**: PHY/PCS init (Samsung CAL `pcie-exynos9830-rc-cal.c`), PERST, CLKREQ,
   WLAN_EN, the 0.95 V supply through ACPM, and the QCA6390 firmware (amss/m3/board data).
4. The Windows Qualcomm driver is built for Qualcomm laptops and may expect Qualcomm
   platform pieces (PEP, board data in ACPI) we don't have.

### Options, in order of realism

1. **USB Wi-Fi or USB Ethernet** after USB host works. Win11 ARM64 ships
   `UsbNcm.sys` (CDC-NCM: many USB-C Ethernet adapters, Android/iPhone tethering).
   RNDIS reportedly isn't available on Windows ARM64.
2. **Firmware-side PCIe bring-up + "ECAM-shaped" window**, then try Qualcomm's driver:
   UEFI does the PHY/link bring-up and programs the iATU so bus 1 dev 0 appears at an
   ECAM offset, MCFG describes only bus 1, INTx via `_PRT`. Risky: device-number
   aliasing in the CFG0 window (accesses to dev 1–31 must not land on other memory),
   no MSI, and an unknown driver.
3. **Own KMDF bus driver** that does config access through DBI/iATU itself and
   creates a PDO for the QCA6390, plus our own interrupt handling. Then we'd still
   need Qualcomm's driver to accept a non-pci.sys parent, or write a WLAN driver
   (NetAdapterCx + WDI, MHI, firmware loading): months of work.

Recommendation: **don't start Wi-Fi now**; use USB networking. Revisit PCIe when
everything else works; the same PCIe work would also reach the modem.

## 3. Sound

### Hardware

- **ABOX** (`abox@18c50000`): Samsung's audio subsystem with its own DSP cores
  (`abox-core@18c55000`…), its own GIC (`0x18CF1000`), SRAM `0x18D00000`, timer,
  RDMA/WDMA engines, mixers, ASRC and UAIF (I2S/TDM ports, `0x18C50500 + 0x10·n`).
  Android runs Samsung firmware on the ABOX DSP and talks to it over shared-memory IPC.
- **Speakers**: two **CS35L41** smart amps on HSI2C bus 31 (`hsi2c@10680000`):
  `0x40` = bottom speaker (`cs35l40-bot`, right channel, reset GPIO), `0x41` =
  earpiece/receiver (`cs35l40-rcv`). Both on **UAIF2**, `format = "dsp_a"` (TDM).
  VA from S2MPS22 `LDO4S` (1.8 V), VP from VBAT.
- **Mics**: DMIC1/DMIC2 via the VTS (voice trigger) block's DMIC pads, with MICBIAS
  supplies. **No headphone jack**: wired audio is USB-C (via USB or the ABOX USB path).
- Machine driver `samsung,picasso-prince`.

### Options

1. **USB-C audio** (headphones with a DAC, USB-C dongles): inbox USB Audio Class
   driver once USB host works. Nothing to write.
2. **Speakers through ABOX without the DSP firmware**: an ACX (WaveRT) driver that
   powers the ABOX block, programs one RDMA → UAIF2 path itself, and a CS35L41
   control part over I2C (reset, ASP/TDM config, boost, unmute). Open question,
   to check in Samsung's `sound/soc/samsung/abox/` before writing anything: whether
   RDMA → UAIF works with the ABOX DSP held in reset (the kernel programs those
   SFRs itself, but the mixer/ASRC path may need the firmware). The CS35L41 can
   play without its DSP firmware loaded (plain ASP-to-amp), at lower loudness and
   without speaker protection: keep the volume conservative.
3. **Full ABOX with Samsung firmware**: load the ABOX firmware from the vendor
   partition and speak its IPC. Much larger; only if 2 turns out impossible.

Recommendation: USB-C audio first (free with USB host); then a feasibility test
for 2 from UEFI (power ABOX, one RDMA → UAIF2, CS35L41 init, play a tone) before
any Windows driver.

## Sources

- Stock DT: `D:\woa\backups\G780FXXSOFYJ1-20261126-202717\boot.img`, `dtbo.img`
  (decoded with a small FDT dumper; overlay #2 = hw rev 5–255).
- [LineageOS android_kernel_samsung_universal9830](https://github.com/LineageOS/android_kernel_samsung_universal9830)
  (lineage-23.1): `drivers/phy/samsung/phy-exynos-usb3p1.c`,
  `drivers/usb/dwc3/core.c`, `drivers/pci/controller/dwc/pcie-exynos-rc.c`,
  `pcie-exynos-host-v0.c`.
- [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)
  `Silicon/Samsung/S5E9830Pkg/Library/PlatformUsbfnLib/BoardInit.c`.
- [DWC3 GUCTL.SPRSCTRLTRANSEN quirk discussion](https://lore.kernel.org/all/Yc3UuSRkgiopJ5jp@kroah.com/T/).
- [Linux: ACPI considerations for PCI host bridges](https://www.kernel.org/doc/html/v5.13/PCI/acpi-info.html) (ECAM/MCFG).
- [RPi4 UEFI: xHCI as an ACPI platform device because the PCIe bridge isn't ECAM](https://patchew.org/EDK2/20191219121434.2856-1-pete@akeo.ie/20191219121434.2856-7-pete@akeo.ie).
- [USB device class drivers included in Windows](https://learn.microsoft.com/windows-hardware/drivers/usbcon/supported-usb-classes) (UsbNcm).
- [ACX audio class extensions](https://learn.microsoft.com/windows-hardware/drivers/audio/acx-audio-class-extensions-overview).
