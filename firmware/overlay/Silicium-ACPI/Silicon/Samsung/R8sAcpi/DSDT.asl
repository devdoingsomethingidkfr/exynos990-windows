// r8s-woa: Silicium-ACPI S5E9830 DSDT + devices for the Galaxy S20 FE (r8s).
DefinitionBlock ("DSDT.aml", "DSDT", 2, "SAMSUN", "S5E9830 ", 4)
{
    Scope (\_SB)
    {
        Device (CPU0)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 0)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU1)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 1)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU2)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 2)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU3)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 3)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU4)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 4)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU5)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 5)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU6)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 6)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (CPU7)
        {
            Name (_HID, "ACPI0007")
            Name (_UID, 7)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        //
        // r8s-woa: USB DRD controller (Synopsys DWC3 @ 0x10E00000, DT
        // usb@10E00000/dwc3, GIC SPI 310 = GSIV 342, level-high). UsbHostDxe
        // leaves it in host mode at ExitBootServices; its xHCI block is driven
        // by Windows' inbox usbxhci through the PNP0D10 compatible ID.
        // DMA is not cache-coherent on this SoC (no dma-coherent in the DT).
        //
        Device (USB0)
        {
            Name (_HID, "RWOA0001")
            Name (_CID, "PNP0D10")
            Name (_UID, 0)
            Name (_CCA, 0)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x10E00000, 0x00010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 342 }
            })
        }

        //
        // r8s-woa: RAM log handed from Windows to the firmware across a reboot
        // (r8slog.sys -> \\.\R8sLog; R8sDiag saves it as \r8s-winlog.txt).
        // Must match "Windows Log" in r8sPkg MemoryMapLib.
        //
        Device (WLOG)
        {
            Name (_HID, "RWOA0002")
            Name (_UID, 0)

            // Hidden when R8sProbe wrote "NLOG" in the region's last word (Probe-Wifi.ps1 -NoLog): a rescue when
            // r8slog.sys itself stops Windows (2026-12-27). r8slog's 5 copies end before that word.
            OperationRegion (WLFL, SystemMemory, 0xFDF0FFFC, 4)
            Field (WLFL, DWordAcc, NoLock, Preserve) { WLOF, 32 }
            Method (_STA, 0, NotSerialized)
            {
                If (LEqual (WLOF, 0x474F4C4E)) { Return (0x00) }
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0xFDB10000, 0x00400000)
            })
        }

        //
        // r8s-woa: touch screen, Zinitix ZT7650 at I2C 0x20 on gpp5-6/7 (the HSI2C_15
        // pins), bit-banged by r8stouch.sys. Power: gpm21-0 (tsp_ldo_en). Attention:
        // gpa1-0, polled. The pinctrl blocks it uses, in this order: PERIC1, ALIVE, CMGP.
        //
        Device (TSC0)
        {
            Name (_HID, "RWOA0003")
            Name (_UID, 0)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x10730000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x15850000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x15C30000, 0x00001000)
            })
        }

        //
        // r8s-woa: side keys (all Exynos 990 S20s: volume up gpa0-3, volume down gpa0-4,
        // power gpa2-4, active low). r8skeys.sys polls the ALIVE pin controller, which TSC0
        // already lists in its _CRS, so this device claims nothing and maps it itself.
        //
        Device (KEYS)
        {
            Name (_HID, "RWOA0006")
            Name (_UID, 0)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        //
        // r8s-woa: battery. MAX77705 fuel gauge (0x36) and charger (0x69) on the HSI2C_7
        // pins gpp1-6/7 (PERIC0 0x10430000); r8sbatt.sys bit-bangs them read-only and
        // maps the pin controller itself.
        //
        Device (BATT)
        {
            Name (_HID, "RWOA0007")
            Name (_UID, 0)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        //
        // r8s-woa: the loudspeakers (ABOX 0x18C50000 + two Cirrus CS35L41 on bit-banged I2C),
        // driven by r8saudio.sys. R8sProbe ("wifi boot") powers pd-aud and sets CMU_AUD first.
        //
        Device (AUD0)
        {
            Name (_HID, "RWOA0009")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x18C50000, 0x00003000)
            })
        }

        //
        // r8s-woa: the cameras, for r8scam.sys. Stage 1 (test picture) needs no resources; the MIPI
        // receiver (CSIS) and the sensors' I2C buses come in later stages (docs/camera.md).
        //
        Device (CAM0)
        {
            Name (_HID, "RWOA000B")
            Name (_UID, 0)
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        //
        // r8s-woa: Mali-G77 MP11 (mali@18500000), for r8sgpu.sys. The UEFI powers the G3D domain
        // (R8sProbe "gpu"); _STA reads EMBEDDED_G3D_STATUS (PMU+0x2204 bit 0) so the device only
        // exists when that worked: a register access with the domain off is an SError. With no
        // GPU0, Windows keeps the Basic Display Driver on the firmware framebuffer.
        // Interrupts: DT JOB 0x12D, MMU 0x12E, GPU 0x12C (SPI + 32).
        //
        Device (GPU0)
        {
            Name (_HID, "RWOA000A")
            Name (_UID, 0)
            Name (_CCA, 0)
            OperationRegion (G3PM, SystemMemory, 0x15862204, 4)
            Field (G3PM, DWordAcc, NoLock, Preserve) { G3ST, 32 }
            Method (_STA, 0, NotSerialized)
            {
                If (And (G3ST, 1)) { Return (0x0F) }
                Return (0x00)
            }
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x18500000, 0x00005000)
                Memory32Fixed (ReadWrite, 0x15862000, 0x00001000)
                Memory32Fixed (ReadOnly, 0x1A330000, 0x00001000)   // CMU_TOP: PLL_G3D, to read the real clock
                Memory32Fixed (ReadWrite, 0x19050000, 0x00001000)  // DECON_F (ScanOut: shadow update)
                Memory32Fixed (ReadWrite, 0x19091000, 0x00001000)  // IDMA channel 0 (ScanOut: base address)
                Memory32Fixed (ReadWrite, 0x19100000, 0x00009000)  // SysMMU_DPU0 (ScanOut: page tables)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 333 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 334 }
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 332 }
            })
        }

        //
        // r8s-woa: Exynos PCIe channel 0 (QCA6390 Wi-Fi) diagnostic bus parent.
        // The one-shot UEFI probe configures iATU CFG0 before Windows starts; r8spcie
        // reads this aperture and reports a child only when 17CB:1101 is present.
        // This first stage intentionally does not bind the Qualcomm WLAN driver.
        //
        Device (PCW0)
        {
            Name (_HID, "RWOA0008")
            Name (_UID, 0)
            // The Wi-Fi chip's DMA is not cache coherent on the Exynos 990 (Jesvi-iOS maps its
            // DMA pool non-cacheable). Without _CCA Windows assumed coherent: Qualcomm's driver
            // read stale rings and packets (Wi-Fi associated, the WPA key exchange then failed).
            // The child's DMA adapter comes from this device (r8spcie forwards GetDmaAdapter).
            Name (_CCA, 0)

            // r8spcie only reads CFG0 when R8sProbe ("wifi boot") brought the link up on
            // this boot (UEFI variable R8sPcieUp); otherwise it leaves the hardware alone.
            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            // CFG0, ELBI, DBI. The controller's interrupt (SPI 314 = GSIV 346, level; MSIs from
            // the chip arrive on it) is not listed here: r8spcie hands it to the Wi-Fi child
            // alone. Shared between this device and the child it gave Qualcomm's driver Code 12.
            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x11FFE000, 0x00002000)
                Memory32Fixed (ReadWrite, 0x133B0000, 0x00001000)
                Memory32Fixed (ReadWrite, 0x133F0000, 0x00001000)
            })
        }

        //
        // r8s-woa: UFS host controller (Samsung UFSHCI @ 0x13100000; DT ufs@0x13100000:
        // HCI +0x000, vendor +0x1100, GIC SPI 321 = GSIV 353; dma-coherent). Driven by
        // r8sufs.sys, polled, on the link UEFI's UfsDxe brought up.
        //
        Device (UFS0)
        {
            Name (_HID, "RWOA0004")
            Name (_UID, 0)
            Name (_CCA, 1)

            Method (_STA, 0, NotSerialized) { Return (0x0F) }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x13100000, 0x00002000)
                //
                // Storport will not start an adapter without an interrupt resource,
                // even a polled one (code 10, 0xC0000225), and connects it as
                // level-sensitive only (Galaxy S9+ project, Exynos9810 DSDT). This is
                // the UFS line itself (DT: <0 141 4>, level high); it never asserts:
                // r8sufs keeps UFS IE = 0 and clears the request IOC bit.
                //
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 353 }
            })
        }
    }
}

