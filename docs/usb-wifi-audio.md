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

### Hot-plug (done, untested)

UEFI used to switch the 5 V boost on whenever no charger was plugged in, and it stayed
on in Windows: an OTG adapter plugged in later got power but its D+/D- switch was open
(the MUIC opens it on every attach), and a charger plugged in later met our own 5 V.
Now:

- UsbHostDxe only boosts when the CC lines say an OTG device is attached (CC_STATUS0
  CCStat = 2, "we are the source").
- `r8sbatt.sys` (the MAX77705 driver) polls CCStat every 500 ms in Windows: an OTG
  device gets the boost (charger mode | 0x0A, as Samsung's charger driver) and the
  `COM_USB` mailbox command; a charger/PC or nothing gets buck + charging. It records
  the USB controller's registers (PHY UTMI/HSP, DWC3 GCTL/GUCTL/GUSB2PHYCFG, xHCI
  PORTSC) in its `Device Parameters` on every OTG attach, for the test below.

Still host-only: plugging the phone into a PC doesn't switch it to device mode.

### Later

- **Role switch.** Switching between host (xHCI) and device (Windows' Synopsys UFX
  driver) on a PC attach, as Windows' URS stack does on Qualcomm phones.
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

### What the probe established

The Dec 4 UEFI probe powers BUCK4M, raises WLAN_EN, and brings the QCA6390 up at
Gen2 x1. It reads vendor/device `17CB:1101`, subsystem `010817CB`, and confirms BAR0
is a 64-bit, 1 MiB memory BAR. The endpoint advertises MSI (32-bit address, up to 32
messages, per-vector masking) and PCI Express capabilities; it has no MSI-X capability.

The config-space access path is the immediate blocker. iATU regions start unconfigured;
the probe's ECAM-shaped test reads return the endpoint for every bus-1 device number.
Writing a CFG0 target for device 1 still returns the device-0 header. Function number 1
does return all ones, so the alias is specifically across device numbers. Windows cannot
scan this as a normal PCI bus without creating duplicate/phantom devices. The MSI
capability alone also does not establish that the DWC MSI controller can be surfaced to
Windows: it currently routes through the controller's internal MSI block and ELBI SPI.

### Remaining work

1. Keep the existing UEFI probe as a hardware diagnostic; it is not a Windows Wi-Fi test.
2. Add an ACPI-described Exynos PCIe controller driver that owns power/PHY/link bring-up,
   serializes iATU config accesses, and exposes one QCA6390 child instead of asking
   Windows to scan the aliased device slots.
3. Determine whether the ARM64 Qualcomm WLAN driver accepts that child bus stack. A
   matching `PCI\VEN_17CB&DEV_1101` ID by itself does not prove the driver will start:
   PCI config access, BAR mapping, DMA, power, and interrupt interfaces must work.
4. Implement and test DWC MSI demultiplexing (or a supported INTx path), then supply the
   QCA6390 firmware and board data from a compatible source. The firmware files are not
   currently in this repository.

The custom bus is therefore the next software milestone, but it is not yet a Wi-Fi driver.
If the Qualcomm driver cannot work on a non-`pci.sys` parent, the fallback is a native
Windows WLAN driver, which is a substantially larger effort.

### Power: the blocker, and the probe (new)

The Wi-Fi chip's 0.95 V supply (S2MPS19 `BUCK4M`, "VDD_WIFI_0P95") is **not on at boot**
(no `regulator-boot-on` in the r8s DT), and the PMIC can only be reached through the ACPM
co-processor (it owns the SPEEDY bus; that is why PmicDxe hung). So nothing PCIe can work
until something talks to ACPM.

`R8sProbe.efi` (UEFI Shell app, on the esp) does that, from Samsung's `acpm_ipc.c` /
`acpm_mfd.c`: it reads the ACPM framework header and IPC channel table in the APM SRAM
(`0x2039000 + 0x7000`), and sends PMIC read/write commands on channel 2 (the DT's
`acpm-ipc-channel` for the PMIC) through the AP2APM mailbox (`0x15900000`). Modes:

- `acpm` (read only): channel table, PMIC chip id, BUCK4M CTRL/OUT1.
- `wifi`: BUCK4M on, WLAN_EN (gpb0-4) high, HSI1 PCIe clocks forced on, PHY isolation
  released (PMU `0x718`), PHY/PCS set up with Samsung's GEN2 tables and the Qualcomm
  Wi-Fi branches, controller reset, PERST, LTSSM, and on link-up the endpoint's config
  space through the CFG0 window. A QCA6390 answers as `17CB:1101`.

Run it with `tools\device\Probe-Wifi.ps1 [-Mode wifi] -Reboot` (phone in TWRP; or the
installer's Tools page), then TWRP + `Pull-Logs.ps1` → `r8s-probe.txt`.

`Probe-Wifi.ps1` arms the probe for the next UEFI Shell boot. `startup.nsh` runs it once,
then continues into Windows in that same boot; the probe leaves the chip powered so the
Windows-side test can follow. The probe itself only validates UEFI bring-up and config
access—it does not test Windows enumeration or Wi-Fi networking. Once a Windows driver
build is ready, the next test can reuse this same probe-first boot and inspect Windows
device/install logs afterward; no new hardware probe is needed before then.

The ACPM client is also what sound (the CS35L41 supplies) and battery charging control
would need.

### Options, in order of realism

1. **USB Wi-Fi or USB Ethernet** after USB host works. Win11 ARM64 ships
   `UsbNcm.sys` (CDC-NCM: many USB-C Ethernet adapters, Android/iPhone tethering).
   RNDIS reportedly isn't available on Windows ARM64.
2. **Custom Exynos PCIe bus driver**: the current direction. It must hide aliased slots,
   expose one QCA child, manage the PCIe endpoint's BAR and supply DMA/config interfaces,
   and handle interrupts. The first checkpoint is whether the ARM64 Qualcomm driver starts
   on this bus; a child node appearing in Device Manager is not yet working Wi-Fi.
3. **Native WLAN driver** if the vendor driver requires the Microsoft PCI bus stack. This
   would require implementing the WLAN control/data path, firmware loading, and Windows
   networking integration, and is a much larger project.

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


### Every-boot bring-up and r8spcie (2026-12-25)

r8spcie froze Windows when it started: it read CFG0 while the QCA6390 was unpowered and
the link down (only the one-shot probe brings them up), and that read never completes.
Now:

- `Probe-Wifi.ps1 -Mode boot` writes `wifi boot`: R8sProbe keeps the cfg and does the
  bring-up on every boot. `Probe-Wifi.ps1 -Off` stops it.
- When the link is up and the ID is 17CB:1101, R8sProbe sets the volatile UEFI variable
  `R8sPcieUp` {7A3C2E51-9B44-4D0E-8F21-6C5A0B13D9E2}.
- r8spcie reads that variable first. Without it, it doesn't touch the hardware (registry
  `LinkUp` = 0). With it, it reads CFG0 and writes `EndpointId` (LinkUp = 1).
- PCW0 is visible again (_STA 0x0F).

### Step 2: the QCA6390 as a PCI device (2026-12-25)

- R8sProbe sizes BAR0, places it at 0x11000000 (iATU region 0, MEM, 1:1), opens the root
  port's memory window and turns on memory + bus mastering. It logs BAR0's first MHI
  registers and sets `R8sPcieBar` = {address, size}.
- r8spcie reports a child `PCI\VEN_17CB&DEV_1101&SUBSYS_<cfg 2C>&REV_<rev>` with BAR0 as
  its memory resource and BUS_INTERFACE_STANDARD for config space (through CFG0).
  Registry: ClassRev, Subsystem, BarAddress, BarSize, Child (NTSTATUS of creating it).
- Not yet: interrupts, DMA, power. No driver binds the child yet.

### Step 3: interrupts, part 1 (2026-12-25)

From Samsung's pcie-exynos-host-v0.c (EP_QC_WIFI): MSIs go to the DesignWare MSI
controller (DBI 0x820/0x824 target, 0x828 enable, 0x82C mask, 0x830 status); ELBI
IRQ_EN_PULSE bit 29 routes "MSI rising" to the controller's one GIC line, SPI 314 =
GSIV 346 (level). Android's cnss2 uses 16 vectors (MHI 3, CE 5, WAKE 1, DP 7).

R8sProbe now programs that (target = a reserved page below 4 GB), points the endpoint's
MSI capability at it (data 0, up to 16 vectors), and self-tests: BHI_INTVEC = 0 plus
MHICTRL.RESET should make the chip send an MSI, seen in PCIE_MSI_INTR0_STATUS.
`R8sPcieMsi` = {target, vectors} for Windows.

### Step 3: interrupts, part 2

PCW0's _CRS now has ELBI, DBI and Interrupt 346 (level, shared). r8spcie's ISR clears
ELBI IRQ_PULSE and PCIE_MSI_INTR0_STATUS and counts; after the interrupt is connected it
resets the chip's MHI once (the chip answers with an MSI). Registry: IrqCount, MsiCount,
MsiStatusSeen, MhiStatusBefore. Next: give the child the shared line for Qualcomm's driver.
Needs the UEFI with the new _CRS: with an older one r8spcie's interrupt has no resource.

### Step 3: what the chip does after reset (2026-12-25)

After PCIE_SOC_WAKE + PCIE_SOC_GLOBAL_RESET the chip answers: MHICTRL.RESET clears within
1 ms, MHISTATUS goes 0000FF04 -> 0, BHI execenv 0 (boot ROM / PBL). MHIVER reads
DEADBEEF even then (unimplemented register, not "asleep"). In the boot ROM the chip sends
no MSI until it gets its first stage: R8sProbe now does mhi_fw_load_bhi with the first
512 KB of the phone's own /vendor/firmware/qca6390/amss20.bin (Pull-WifiFw.ps1;
Probe-Wifi copies it to \EFI\r8s\amss.bin) and logs BHI status / execenv / MSI status.
(The earlier BHI_INTVEC write used 0x3C; BHI_INTVEC is 0x20.)

### Step 3c: the child gets the interrupt and DMA (for Qualcomm's driver)

The QCA6390 child now also gets GSIV 346 (level, shared) as an interrupt resource, and
its BUS_INTERFACE_STANDARD GetDmaAdapter hands on to the parent's PDO (the HAL adapter:
1:1 addresses, not cache-coherent). The bus ISR clears the controller and returns FALSE
so the child's ISR runs too. ChildIrq = 0 (DWORD, bus device's Device Parameters) turns
the sharing off.

### The S2MPU: why the chip couldn't read its firmware (2026-12-25)

The boot ROM refused the SBL (BHI status FFFFFFFF, errcode EF128100, errdbg = our address
and size) while MSIs (writes the DWC controller catches itself) did arrive. Jesvi-iOS
(redwood_exynos_pcie.c) shows why: Samsung's hypervisor, still at EL2 with uh erased, keeps
an S2MPU in front of the PCIe block (HSI1). The chip may only reach 64 KB granules granted
through HVC 0xC6000101 (x1 = 1 << 16 | 24, x2 = address, x3 = 0x10000, x4 = 3 = read +
write), the call Samsung's own Wi-Fi drivers make (z3s brcmfmac s2mpu.c). R8sProbe now tries
the SBL handoff without and with the grant. For Windows, the RAM Qualcomm's driver uses for
DMA will need the same grants.

Result (2026-12-25): with the S2MPU grant the boot ROM took the SBL from both the phone's
amss20.bin and Qualcomm's wlanfw20.mbn: BHI status 9A5A1234 (bits 31:30 = 2, success),
execenv 1 (SBL), MHISTATUS 0x101 (READY). Without it: EF128100, and the endpoint's PCI
status shows Received Target Abort. In "wifi boot" mode R8sProbe now grants all RAM Windows
may use (conventional, boot services, loader) and skips the test loads; Qualcomm's driver
(D:\woa\wifi-driver, copied by Push-Drivers, installed with S:\wifi.cmd) loads the firmware.

Qualcomm's driver and the missing MSI (2026-12-25): the driver registers only MSI handlers
with NDIS (NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS: InterruptHandler, DpcHandler and the line
Enable/Disable are NULL, MsiSupported 1). The Exynos 990's GIC-400 has no MSI for Windows, so
NDIS connected the line and called InterruptHandler = 0: bugcheck 0xD1 (0, 9, 8, 0) as r8slog
recorded. Its "no MSI support" string is only a log line. tools/device/Patch-Wifi.ps1 patches
the user's own copy on the PC: line handlers in .text slack that call the MSI handlers (variant
A: ids 0-2 with the chip on 1 vector; B: ids 0-15 with 16 vectors), and the granted message count
forced (the chip's vector tables exist for 32/16/8/1). r8spcie 0.6 connects an ISR of its own to
the child's interrupt that clears the DesignWare MSI status and Samsung's ELBI pulse.

**Wi-Fi works (2026-12-26, tested on the phone):** with patched variant B, r8spcie 0.6 and
PCW0 `_CCA 0`, Windows connected to WPA2 Wi-Fi with internet. The last missing piece was cache
coherency: without `_CCA` Windows treated the PCIe DMA as coherent and the WPA key exchange
timed out (576 bytes received vs 57 KB sent).

**USB host works (2026-12-26, tested on the phone):** keyboard behind a USB 2.0 hub in Windows.
What it took, compared against Linux's registers in TWRP with the same hub working
(Dump-UsbTwrp.ps1): GUSB2PHYCFG 8-bit UTMI (0x00102540; we had Mu's 16-bit device-mode
setting: code 43 on every control transfer), GUCTL/GUCTL1/GSBUSCFG0/1/GCTL as Linux, and
GFLADJ for the 20 MHz reference clock (240MHZ_DECR 12, REFCLK_LPM_SEL; without it the hub
enumerated but nothing behind it, its status-change endpoint being periodic). Power: hubs
aren't seen by the MAX77705 CC logic, so r8sbatt's ForceOtg (S:\otgon.cmd) supplies 5 V
whenever no charger/PC is attached. USB 3 SuperSpeed is held off (PIPE3 PHY in reset).

**Speakers work (2026-12-26, tested on the phone):** r8saudio (WaveRT on Microsoft's
SimpleAudioSample) plays through ABOX RDMA3 -> UAIF2 -> both CS35L41, the sequence from
Jesvi-iOS's S20+ driver, first proven by R8sProbe's sndtest. The UEFI ("wifi boot") switches
LDO4S on, powers pd-aud (with EL3's DTZPC restore) and sets CMU_AUD; the driver does ABOX and
the amplifiers. Capped 24 dB under the amplifiers' full level (no Cirrus protection firmware).
