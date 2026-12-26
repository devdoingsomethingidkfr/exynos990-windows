/** @file
  r8s-woa: hand the DWC3 USB controller to Windows in host mode.

  UEFI on the r8s only uses USB in device mode (FFU), and only when asked.
  Windows has no Exynos USB driver, but the DWC3 contains a standard xHCI
  host controller, which Windows' inbox usbxhci drives once the controller is
  in host mode and its PHY is powered. At ExitBootServices this powers the
  PHY (same sequence as the S5E9830 PlatformUsbfnLib), resets the core and
  selects host mode. The ACPI DSDT describes the controller as PNP0D10.

  VBUS (5 V to the USB device) is switched on through the MAX77705 charger
  (OTG boost mode), so plain OTG adapters and bus-powered hubs work.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/DebugLib.h>
#include <Library/PlatformUsbfnLib.h>
#include <Device/Dwc3.h>
#include <Protocol/EFIHsI2c.h>

// S5E9830 USB DRD PHY controller (same values as PlatformUsbfnLib's private header).
#define USBDRD_PHY_CTRL_BASE  0x10C00000
#define USBCON_UTMI           0x50
#define UTMI_FORCE_VBUSVALID  BIT5
#define UTMI_FORCE_BVALID     BIT4
#define UTMI_DP_PULLDOWN      BIT3
#define UTMI_DM_PULLDOWN      BIT2
#define USBCON_HSP            0x54
#define HSP_VBUSVLDEXTSEL     BIT13
#define HSP_VBUSVLDEXT        BIT12

// DWC3 GUCTL bits Samsung's kernel sets for this controller (drivers/usb/dwc3/core.c,
// DT "enable_sprs_transfer = <1>"): host IN auto-retry, and sparse control transfers
// (one control-transfer transaction per (micro)frame; fixes "device descriptor read" failures).
#define R8S_USB2_ONLY              1        // see the end of the host init
#define DWC3_GUCTL_HSTINAUTORETRY  BIT14
#define DWC3_GUCTL_SPRSCTRLTRANSEN BIT17

// MAX77705 (charger / USB-C) on HSI2C bus 7 (0x105C0000), charger page at 0x69.
// Registers from Linux include/linux/mfd/max77705-private.h (CHG base 0xB0).
#define MAX77705_I2C_BUS       7
#define MAX77705_CHG_ADDR      0x69
#define MAX77705_CHG_CNFG_00   0xB7     // [3:0] MODE: OTG | BOOST = 0x0A
#define MAX77705_CHG_CNFG_02   0xB9     // [7:6] OTG_ILIM: 1 = 900 mA
#define MAX77705_CHG_CNFG_06   0xBD     // [3:2] CHGPROT: 3 = settings unlocked
#define MAX77705_MODE_OTG      0x0A
#define MAX77705_CHG_DETAILS_00 0xB3    // [6:5] CHGIN_DTLS: 3 = VBUS valid (a charger or PC is plugged in)

// MAX77705 USB-C controller (CCIC) page at 0x25: a mailbox runs commands in
// its firmware. Write [opcode, data] from 0x21, write 0x41 to start, wait for
// UIC_INT (0x02) bit 7 (APCmdRes), read the echo from 0x51. Protocol from
// Samsung's max77705_usbc.c (via the mainline-style s10-linux max77705-typec).
#define MAX77705_USBC_ADDR        0x25
#define MAX77705_UIC_INT          0x02
#define MAX77705_UIC_APCMDRES     BIT7
#define MAX77705_OPCODE_WRITE     0x21
#define MAX77705_OPCODE_WRITE_END 0x41
#define MAX77705_OPCODE_READ      0x51
#define MAX77705_OP_CTRL1_W       0x06    // MUIC switch control
#define MAX77705_CC_STATUS0       0x0A    // [2:0] CCStat: 0 none, 1 we sink, 2 we source (OTG device)
#define MAX77705_CCSTAT_SOURCE    2
#define MAX77705_MUIC_COM_USB     0x09    // D+/D- to the USB PHY

STATIC EFI_EVENT  mExitBootServicesEvent;

//
// Turn the USB-C port's 5 V (VBUS) on: the MAX77705 boosts the battery to
// 5 V in OTG mode, as Android does when an OTG adapter is plugged in.
// Without it a keyboard or unpowered hub gets no power.
//
STATIC
VOID
UsbHostEnableVbus (
  VOID
  )
{
  EFI_HSI2C_PROTOCOL  *I2c;
  EFI_STATUS          Status;
  UINT8               Val;

  if (EFI_ERROR (gBS->LocateProtocol (&gEfiHsI2cProtocolGuid, NULL, (VOID **)&I2c))) {
    return;
  }

  Status = I2c->InitBus (MAX77705_I2C_BUS);
  if (EFI_ERROR (Status) && (Status != EFI_ALREADY_STARTED)) {
    return;
  }

  //
  // Something is already feeding 5 V in (PC or charger): never turn on our own
  // boost against it. Doing that reset or froze the phone right at
  // ExitBootServices whenever it was booted with the PC cable plugged in.
  //
  if (EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_DETAILS_00, &Val))) {
    return;
  }
  if (((Val >> 5) & 3) == 3) {
    return;
  }

  //
  // Only boost when an OTG device is attached (the CC lines say we are the source).
  // With nothing plugged in the boost used to stay on into Windows, and a charger
  // plugged in later then met our own 5 V. Windows' r8sbatt.sys follows later
  // attaches (and switches the boost and the MUIC itself).
  //
  if (EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_CC_STATUS0, &Val)) ||
      ((Val & 7) != MAX77705_CCSTAT_SOURCE))
  {
    return;
  }

  if (EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_06, &Val))) {
    return;
  }

  I2c->Write (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_06, (UINT8)(Val | 0x0C));

  if (!EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_02, &Val))) {
    I2c->Write (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_02, (UINT8)((Val & ~0xC0) | 0x40));
  }

  if (!EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_00, &Val))) {
    I2c->Write (MAX77705_I2C_BUS, MAX77705_CHG_ADDR, MAX77705_CHG_CNFG_00, (UINT8)(Val | MAX77705_MODE_OTG));   // 4 -> E, 5 -> F, as Samsung's charger driver
  }

  //
  // The CCIC firmware leaves its MUIC switch open after an attach, so D+/D-
  // never reach the PHY (the hub gets power but nothing enumerates). Route
  // them to USB, as Samsung's MUIC driver does on every attach. A later
  // attach opens the switch again: plug the adapter in before Windows starts.
  //
  gBS->Stall (100 * 1000);
  {
    UINT8  Cmd[2];
    UINTN  Wait;

    I2c->Read (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_UIC_INT, &Val);     // clear a stale APCmdRes
    Cmd[0] = MAX77705_OP_CTRL1_W;
    Cmd[1] = MAX77705_MUIC_COM_USB;
    if (EFI_ERROR (I2c->WriteBuffer (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_OPCODE_WRITE, Cmd, sizeof (Cmd)))) {
      return;
    }

    I2c->Write (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_OPCODE_WRITE_END, 0);
    for (Wait = 0; Wait < 100; Wait++) {                                        // up to 500 ms
      gBS->Stall (5 * 1000);
      if (!EFI_ERROR (I2c->Read (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_UIC_INT, &Val)) &&
          ((Val & MAX77705_UIC_APCMDRES) != 0))
      {
        break;
      }
    }

    I2c->ReadBuffer (MAX77705_I2C_BUS, MAX77705_USBC_ADDR, MAX77705_OPCODE_READ, Cmd, sizeof (Cmd));
  }
}

STATIC
VOID
EFIAPI
UsbHostOnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  USBFN_PLATFORM_DATA   Platform;
  EFI_PHYSICAL_ADDRESS  Base;
  UINT32                Reg;

  if (EFI_ERROR (UsbfnPlatformGetData (&Platform)) || (Platform.ControllerBase == 0)) {
    return;
  }

  Base = Platform.ControllerBase;

  UsbHostEnableVbus ();

  if (EFI_ERROR (UsbfnPlatformPhyInit ())) {
    return;
  }

  // PlatformUsbfnLib sets the PHY up for device mode, which turns the D+/D-
  // pull-downs off. A host (downstream) port needs both 15k pull-downs, or a
  // device's pull-up is never seen and nothing gets detected.
  MmioOr32 (USBDRD_PHY_CTRL_BASE + USBCON_UTMI, UTMI_DP_PULLDOWN | UTMI_DM_PULLDOWN);

  // PlatformUsbfnLib also forces "VBUS valid / B-session valid" and sets
  // HSP VBUSVLDEXT(SEL), which is what turns the device-side D+ pull-up on.
  // Samsung's host-mode PHY setup (phy_exynos_usb_v3p1_config_host_mode)
  // clears all four; with them left set the port behaves half like a device.
  MmioAnd32 (USBDRD_PHY_CTRL_BASE + USBCON_UTMI, ~(UINT32)(UTMI_FORCE_BVALID | UTMI_FORCE_VBUSVALID));
  MmioAnd32 (USBDRD_PHY_CTRL_BASE + USBCON_HSP, ~(UINT32)(HSP_VBUSVLDEXTSEL | HSP_VBUSVLDEXT));

  // Not a DWC3? Leave it alone.
  Reg = MmioRead32 (Base + DWC3_GSNPSID);
  if (((Reg & DWC3_GSNPSID_MASK) != DWC3_GSNPSID_USB3) && ((Reg & DWC3_GSNPSID_MASK) != DWC3_GSNPSID_USB31)) {
    return;
  }

  // Core + PHY soft reset (host-mode style: GCTL.CORESOFTRESET).
  MmioOr32 (Base + DWC3_GCTL, DWC3_GCTL_CORESOFTRESET);
  if (!Platform.SuperSpeedPhyDisabled) {
    MmioOr32 (Base + DWC3_GUSB3PIPECTL (0), DWC3_GUSB3PIPECTL_PHYSOFTRST);
  }

  MmioOr32 (Base + DWC3_GUSB2PHYCFG (0), DWC3_GUSB2PHYCFG_PHYSOFTRST);
  gBS->Stall (100);
  if (!Platform.SuperSpeedPhyDisabled) {
    MmioAnd32 (Base + DWC3_GUSB3PIPECTL (0), ~(UINT32)DWC3_GUSB3PIPECTL_PHYSOFTRST);
  }

  MmioAnd32 (Base + DWC3_GUSB2PHYCFG (0), ~(UINT32)DWC3_GUSB2PHYCFG_PHYSOFTRST);
  gBS->Stall (100);
  MmioAnd32 (Base + DWC3_GCTL, ~(UINT32)DWC3_GCTL_CORESOFTRESET);
  gBS->Stall (100);

  // PHY interface: UTMI width, no PHY suspend (Linux does the same quirks).
  Reg  = MmioRead32 (Base + DWC3_GUSB2PHYCFG (0));
  Reg &= ~(DWC3_GUSB2PHYCFG_PHYIF_MASK | DWC3_GUSB2PHYCFG_USBTRDTIM_MASK);
  Reg &= ~(DWC3_GUSB2PHYCFG_SUSPHY | DWC3_GUSB2PHYCFG_ENBLSLPM);
  if (Platform.UtmiWidth == UsbfnUtmiWidth16Bit) {
    Reg |= DWC3_GUSB2PHYCFG_PHYIF (UTMI_PHYIF_16_BIT) | DWC3_GUSB2PHYCFG_USBTRDTIM (USBTRDTIM_UTMI_16_BIT);
  } else {
    Reg |= DWC3_GUSB2PHYCFG_USBTRDTIM (USBTRDTIM_UTMI_8_BIT);
  }

  MmioWrite32 (Base + DWC3_GUSB2PHYCFG (0), Reg);

  if (Platform.SuperSpeedPhyDisabled) {
    MmioOr32 (Base + DWC3_GUSB3PIPECTL (0), DWC3_GUSB3PIPECTL_SUSPHY);
  } else {
    MmioAnd32 (Base + DWC3_GUSB3PIPECTL (0), ~(UINT32)DWC3_GUSB3PIPECTL_SUSPHY);
  }

  // Host mode.
  Reg  = MmioRead32 (Base + DWC3_GCTL);
  Reg &= ~(DWC3_GCTL_SCALEDOWN_MASK | DWC3_GCTL_DISSCRAMBLE | DWC3_GCTL_GBLHIBERNATIONEN | DWC3_GCTL_DSBLCLKGTNG);
  Reg &= ~DWC3_GCTL_PRTCAPDIR (DWC3_GCTL_PRTCAP_OTG);
  Reg |= DWC3_GCTL_PRTCAPDIR (DWC3_GCTL_PRTCAP_HOST);
  MmioWrite32 (Base + DWC3_GCTL, Reg);
  gBS->Stall (100);

  // After the core soft reset: Windows' usbxhci never touches the DWC3
  // global registers, so set what Samsung's dwc3_core_init sets here.
  MmioOr32 (Base + DWC3_GUCTL, DWC3_GUCTL_HSTINAUTORETRY | DWC3_GUCTL_SPRSCTRLTRANSEN);

  //
  // What Linux (TWRP, where the same hub, keyboard, LAN and storage work) leaves in the DWC3
  // global registers, read from debugfs regdump with the hub attached (Dump-UsbTwrp.ps1,
  // 2026-12-26). The difference that matters: Linux runs the USB 2.0 PHY interface 8 bits
  // wide (PHYIF 0, USBTRDTIM 9); we had set 16 bits (Mu's device-mode setting), and every
  // control transfer failed in Windows (Device Descriptor Request Failed, code 43). Also
  // REFCLKPER 50 ns and the 200 us host device timeout in GUCTL, GUCTL1, bus burst config.
  //
  MmioWrite32 (Base + 0xC100, 0x2222000F);                       // GSBUSCFG0
  MmioWrite32 (Base + 0xC104, 0x00002F00);                       // GSBUSCFG1
  MmioWrite32 (Base + 0xC110, 0x32C91004);                       // GCTL (host, PWRDNSCALE)
  MmioWrite32 (Base + 0xC11C, 0x01201988);                       // GUCTL1
  MmioWrite32 (Base + 0xC12C, 0x0CA368C8);                       // GUCTL
  MmioWrite32 (Base + DWC3_GUSB2PHYCFG (0), 0x00102540);         // 8-bit UTMI, TRDTIM 9, SUSPHY, ENBLSLPM
  MmioWrite32 (Base + DWC3_GUSB3PIPECTL (0), 0x09021003);
  //
  // GFLADJ (not in that dump): with the 8-bit fix the first hub enumerated, but nothing behind
  // it did: its status-change endpoint is a periodic transfer, scheduled on the controller's
  // frame timer. The reference clock is 20 MHz (REFCLKPER 50 ns), so the frame timer needs
  // 240MHZ_DECR = 240 / 20 = 12 with REFCLK_LPM_SEL and FLADJ 0 (Samsung's adj-sof-accuracy,
  // Linux dwc3_ref_clk_period), plus the DT's frame-length-adjustment 0x20 (SDBND_SEL).
  //
  MmioWrite32 (Base + 0xC630, (12U << 24) | BIT23 | BIT7 | 0x20);   // GFLADJ = 0x0C8000A0
  gBS->Stall (100);

#if R8S_USB2_ONLY
  // USB 2.0 only: hold the SuperSpeed (PIPE3) PHY in reset. Nothing sets up Samsung's USB3
  // combo PHY, and a USB 3 hub connected its SuperSpeed half first, which Windows could not
  // talk to ("Device Descriptor Request Failed", code 43). With no SuperSpeed receiver the
  // port never sees the SS termination and hubs and drives use their USB 2.0 side.
  MmioOr32 (Base + DWC3_GUSB3PIPECTL (0), DWC3_GUSB3PIPECTL_PHYSOFTRST);
#endif
}

EFI_STATUS
EFIAPI
UsbHostDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_NOTIFY,
                UsbHostOnExitBootServices,
                NULL,
                &gEfiEventExitBootServicesGuid,
                &mExitBootServicesEvent
                );
}
