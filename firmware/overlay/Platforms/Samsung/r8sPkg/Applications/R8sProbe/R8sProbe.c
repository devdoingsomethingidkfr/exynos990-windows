/** @file
  r8s-woa: Wi-Fi hardware probe (QCA6390 on PCIe GEN2 channel 0). UEFI Shell app.

  Run by startup.nsh when \r8s-probe.cfg exists on the ESP (Probe-Wifi.ps1 writes it). The
  cfg holds the mode; it is deleted first thing, so a hang can't repeat on the next boot.
  Everything is logged to \r8s-probe.txt (Pull-Logs.ps1 fetches it).

    acpm   read only: the ACPM co-processor's IPC channel table (APM SRAM), and the PMIC
           registers of the Wi-Fi supply (S2MPS19 BUCK4M) read through ACPM IPC.
    wifi   acpm, then: BUCK4M on (VDD_WIFI_0P95: not on at boot, and only ACPM can reach
           the PMIC), WLAN_EN high, the PCIe GEN2 PHY/controller brought up as Samsung's
           kernel does for a Qualcomm Wi-Fi endpoint (pcie-exynos-host-v0.c,
           pcie-exynos9830-v0-cal.c), link training, then the endpoint's config space read
           through the CFG0 window. Leaves the chip powered.

  Hardware facts from the stock r8s DT (exynos9830-pcie.dtsi, exynos990-r8s_common.dtsi,
  exynos990-r8s_pm_00.dtsi) and Samsung's kernel (acpm_ipc.c, acpm_mfd.c).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/BaseLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>

// ---------------------------------------------------------------- addresses

#define APM_MAILBOX     0x15900000      // AP2APM mailbox
#define APM_SRAM        0x02039000      // APM SRAM (0x38000)
#define APM_SRAM_SIZE   0x38000
#define ACPM_INITDATA   0x7000          // struct acpm_framework, offset in SRAM
#define MBOX_INTGR0     0x08
#define MBOX_INTCR1     0x20
#define MBOX_INTSR1     0x28
#define ACPM_MFD_CH     2               // DT acpm-ipc-channel for the PMIC (acpm_mfd)

#define S2MPS19_PMIC    0x01            // "type": I2C address of the PMIC page
#define S2MPS19_SPEEDY  0               // "channel": main PMIC bus
#define B4M_CTRL        0x26            // [7:6] enable (3 = on)
#define B4M_OUT1        0x27
#define PMIC_ID_TOP_REG 0x00            // TOP page reg 0: chip id

#define PERIC1_PINCTRL  0x10730000      // gpb0 at +0xE0 (WLAN_EN = gpb0-4)
#define HSI1_PINCTRL    0x13040000      // gpf0 at +0x00 (CLKREQ gpf0-0 func 2, PERST gpf0-1 out)
#define BANK_GPB0       0xE0
#define BANK_GPF0       0x00

#define CMU_HSI1        0x13000000
#define PMU_BASE        0x15860000
#define PMU_PCIE0_PHY   0x718           // [0] PHY isolation release

#define PCIE_ELBI       0x133B0000
#define PCIE_PHY        0x133E0000
#define PCIE_SYSREG     0x13021044
#define PCIE_DBI        0x133F0000
#define PCIE_PCS        0x133D0000
#define PCIE_CFG        0x11FFE000      // CFG0 window, 8 KB
#define PCIE_ECAM_TEST  0x11D00000      // 2 MB span; bus-1 test window is +1 MB, clear of PCIE_CFG

// ELBI
#define ELBI_IRQ_PULSE         0x000
#define ELBI_LTSSM_EN          0x02C
#define ELBI_LINKUP            0x074
#define ELBI_PM_DSTATE         0x088
#define ELBI_EXIT_L1_MODE      0x0F4
#define ELBI_LINKDOWN_RST_SEL  0x1B8
#define ELBI_SOFT_CORE_RESET   0x1D0
#define ELBI_INIT_RSTN         0x288
#define ELBI_CMN_RSTN          0x28C
#define ELBI_LANE_RSTN         0x290
#define ELBI_TRSV_RSTN         0x294
#define ELBI_QCH_SEL           0x2C8

// DBI (root port config space + port logic)
#define DBI_LINK_CTRL_STAT     0x80
#define DBI_PORT_LINK_CTRL     0x710
#define DBI_GEN2_CTRL          0x80C
#define DBI_MISC_CONTROL       0x8BC
#define DBI_AUX_CLK_FREQ       0xB40
#define DBI_L1_SUBSTATES       0xB44
#define ATU_VIEWPORT           0x900
#define ATU_CR1                0x904
#define ATU_CR2                0x908
#define ATU_LOWER_BASE         0x90C
#define ATU_UPPER_BASE         0x910
#define ATU_LIMIT              0x914
#define ATU_LOWER_TARGET       0x918
#define ATU_UPPER_TARGET       0x91C

// ---------------------------------------------------------------- log

STATIC EFI_FILE_PROTOCOL  *mRoot;
STATIC BOOLEAN            mBootMode;     // "wifi boot": every boot, before Windows
STATIC EFI_FILE_PROTOCOL  *mLog;
STATIC BOOLEAN            mQuiet;        // "wifi boot": log to RAM, write once at the end
STATIC CHAR8              mQuietBuf[32768];
STATIC UINTN              mQuietLen;

STATIC
VOID
Log (
  IN CONST CHAR16  *Fmt,
  ...
  )
{
  VA_LIST  Args;
  CHAR16   Buf[256];
  CHAR8    Ascii[256];
  UINTN    Len;

  VA_START (Args, Fmt);
  UnicodeVSPrint (Buf, sizeof (Buf), Fmt, Args);
  VA_END (Args);
  UnicodeStrToAsciiStrS (Buf, Ascii, sizeof (Ascii));
  Len = AsciiStrLen (Ascii);
  if (mQuiet) {
    // Every boot ("wifi boot"): nothing on screen, the log kept in RAM and written once at
    // the end (printing to the screen and flushing the file per line was most of the time).
    if (mQuietLen + Len < sizeof (mQuietBuf)) {
      CopyMem (mQuietBuf + mQuietLen, Ascii, Len);
      mQuietLen += Len;
    }
    return;
  }
  Print (L"%s", Buf);
  if (mLog != NULL) {
    mLog->Write (mLog, &Len, Ascii);
    mLog->Flush (mLog);              // written line by line: a hang still leaves the log
  }
}

//
// Set for Windows when the bring-up worked (link up, QCA6390 answering): r8spcie.sys reads
// it and only touches the PCIe config window when it's there (else that read hangs).
//
STATIC EFI_GUID  mR8sPcieVarGuid = { 0x7a3c2e51, 0x9b44, 0x4d0e, { 0x8f, 0x21, 0x6c, 0x5a, 0x0b, 0x13, 0xd9, 0xe2 } };

STATIC
VOID
OpenFiles (
  IN  EFI_HANDLE  ImageHandle,
  OUT CHAR8       *Mode,
  IN  UINTN       ModeSize
  )
{
  EFI_LOADED_IMAGE_PROTOCOL        *Img;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Cfg;
  UINTN                            Size;

  Mode[0] = 0;
  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Img)) ||
      EFI_ERROR (gBS->HandleProtocol (Img->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
      EFI_ERROR (Fs->OpenVolume (Fs, &mRoot)))
  {
    return;
  }

  // Read the mode, then delete the cfg before doing anything risky.
  if (!EFI_ERROR (mRoot->Open (mRoot, &Cfg, L"\\r8s-probe.cfg", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    Size = ModeSize - 1;
    if (EFI_ERROR (Cfg->Read (Cfg, &Size, Mode))) {
      Size = 0;
    }
    Mode[Size] = 0;
    while (Size > 0 && (Mode[Size - 1] == '\n' || Mode[Size - 1] == '\r' || Mode[Size - 1] == ' ')) {
      Mode[--Size] = 0;
    }
    if (AsciiStrStr (Mode, "boot") == NULL) {
      Cfg->Delete (Cfg);           // one-shot: closes it too
    } else {
      Cfg->Close (Cfg);            // "wifi boot": kept, so the bring-up runs on every boot
    }
    mRoot->Flush (mRoot);
  }

  if (!EFI_ERROR (mRoot->Open (mRoot, &mLog, L"\\r8s-probe.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0))) {
    mLog->Delete (mLog);           // start a fresh file
    mLog = NULL;
  }
  mRoot->Open (mRoot, &mLog, L"\\r8s-probe.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
}

#define R32(a)       MmioRead32 ((UINTN)(a))
#define W32(a, v)    MmioWrite32 ((UINTN)(a), (UINT32)(v))
#define SET32(a, m)  W32 ((a), R32 (a) | (m))
#define CLR32(a, m)  W32 ((a), R32 (a) & ~(UINT32)(m))

// ---------------------------------------------------------------- MMIO mapping

// Not all of these are in the firmware's memory map: add them to the GCD as uncached MMIO,
// which makes the CPU driver map them. Already-mapped ranges are left alone.
STATIC
BOOLEAN
MapIo (
  IN EFI_PHYSICAL_ADDRESS  Base,
  IN UINT64                Size,
  IN CONST CHAR16          *Name
  )
{
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;
  EFI_STATUS                       Status;

  Status = gDS->GetMemorySpaceDescriptor (Base, &Desc);
  if (!EFI_ERROR (Status) && (Desc.GcdMemoryType != EfiGcdMemoryTypeNonExistent)) {
    if ((Desc.Attributes & (EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB)) == 0) {
      gDS->SetMemorySpaceAttributes (Base, Size, EFI_MEMORY_UC);
    }
    return TRUE;
  }
  Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, Base, Size, EFI_MEMORY_UC | EFI_MEMORY_RUNTIME);
  if (!EFI_ERROR (Status)) {
    Status = gDS->SetMemorySpaceAttributes (Base, Size, EFI_MEMORY_UC);
  }
  if (EFI_ERROR (Status)) {
    Log (L"map %s 0x%lx +0x%lx ... %r\n", Name, Base, Size, Status);
    return FALSE;
  }
  return TRUE;
}

// ---------------------------------------------------------------- ACPM IPC

typedef struct {
  UINT32  Id, Type, Poll;
  UINT32  TxFront, TxRear, TxBase;      // AP -> APM ("rx" from the APM's side)
  UINT32  RxFront, RxRear, RxBase;      // APM -> AP
  UINT32  Len, Size;
} ACPM_CH;

STATIC ACPM_CH  mCh;

STATIC
BOOLEAN
SramOk (
  IN UINT32  Offset
  )
{
  return (Offset + 4 <= APM_SRAM_SIZE) && ((Offset & 3) == 0);
}

// The word at an SRAM offset as text, or "@<offset>?" when the offset isn't in the SRAM.
STATIC
CONST CHAR16 *
SramVal (
  IN UINT32  Offset,
  IN UINTN   Slot
  )
{
  STATIC CHAR16  Buf[4][24];

  if (SramOk (Offset)) {
    UnicodeSPrint (Buf[Slot], sizeof (Buf[Slot]), L"%d", MmioRead32 (APM_SRAM + Offset));
  } else {
    UnicodeSPrint (Buf[Slot], sizeof (Buf[Slot]), L"@%x?", Offset);
  }
  return Buf[Slot];
}
STATIC UINT32   mSeq = 1;

STATIC
BOOLEAN
AcpmInit (
  VOID
  )
{
  UINTN   Fw = APM_SRAM + ACPM_INITDATA;
  UINT32  IpcChannels, IpcApMax, i, Base;

  IpcChannels = R32 (Fw + 8);
  IpcApMax    = R32 (Fw + 24);
  Log (L"ACPM framework at SRAM+0x%x: plugins %d, ipc_channels 0x%x, num_ipc %d, ipc_ap_max %d, ipc_max %d\n",
       ACPM_INITDATA, R32 (Fw + 4), IpcChannels, R32 (Fw + 12), IpcApMax, R32 (Fw + 40));
  if ((IpcApMax == 0) || (IpcApMax > 32) || (IpcChannels == 0) || (IpcChannels >= APM_SRAM_SIZE)) {
    Log (L"  framework header doesn't look valid: no IPC.\n");
    return FALSE;
  }

  //
  // The channel table itself reads fine, but a channel's queues can sit in a part of the
  // SRAM the AP may not read (two runs on the S20 FE hung on channel 3, even with its
  // offsets inside the SRAM). So for every channel only the table entry is logged (the
  // offsets, nothing read through them); the queues are read for the PMIC channel only.
  //
  for (i = 0; (i < IpcApMax) && (IpcChannels + (i + 1) * 72 <= APM_SRAM_SIZE); i++) {
    Base = APM_SRAM + IpcChannels + i * 72;        // struct ipc_channel
    Log (
      L"  ch%-2d id %2d type %d owner %d poll %d  q %d x %d B  to-APM rear/front/base @%x @%x @%x  from-APM @%x @%x @%x\n",
      i, R32 (Base), R32 (Base + 12), R32 (Base + 8), R32 (Base + 68), R32 (Base + 52), R32 (Base + 56),
      R32 (Base + 16), R32 (Base + 20), R32 (Base + 24), R32 (Base + 40), R32 (Base + 44), R32 (Base + 48)
      );
  }

  Base = APM_SRAM + IpcChannels + ACPM_MFD_CH * 72;
  if (SramOk (R32 (Base + 16)) && SramOk (R32 (Base + 20)) && SramOk (R32 (Base + 40)) && SramOk (R32 (Base + 44))) {
    Log (L"  PMIC ch%d: to-APM front %s rear %s  from-APM front %s rear %s\n", ACPM_MFD_CH,
      SramVal (R32 (Base + 20), 0), SramVal (R32 (Base + 16), 1), SramVal (R32 (Base + 44), 2), SramVal (R32 (Base + 40), 3));
  }

  Base        = APM_SRAM + IpcChannels + ACPM_MFD_CH * 72;
  for (i = 16; i <= 48; i += 4) {
    if ((i != 28) && (i != 32) && (i != 36) && !SramOk (R32 (Base + i))) {
      Log (L"  PMIC channel %d: queue offset +%d = 0x%x is outside the SRAM: no IPC.\n", ACPM_MFD_CH, i, R32 (Base + i));
      return FALSE;
    }
  }

  mCh.Id      = R32 (Base);
  mCh.Type    = R32 (Base + 12);
  mCh.Poll    = R32 (Base + 68);
  mCh.TxRear  = APM_SRAM + R32 (Base + 16);       // ch.rx_rear
  mCh.TxFront = APM_SRAM + R32 (Base + 20);       // ch.rx_front
  mCh.TxBase  = APM_SRAM + R32 (Base + 24);       // ch.rx_base
  mCh.RxRear  = APM_SRAM + R32 (Base + 40);       // ch.tx_rear
  mCh.RxFront = APM_SRAM + R32 (Base + 44);       // ch.tx_front
  mCh.RxBase  = APM_SRAM + R32 (Base + 48);       // ch.tx_base
  mCh.Len     = R32 (Base + 52);
  mCh.Size    = R32 (Base + 56);
  if ((mCh.Len == 0) || (mCh.Len > 64) || (mCh.Size < 16) || (mCh.Size > 64)) {
    Log (L"  PMIC channel %d has an odd queue (%d x %d): no IPC.\n", ACPM_MFD_CH, mCh.Len, mCh.Size);
    return FALSE;
  }
  return TRUE;
}

// One command on the PMIC channel; Cmd[0..3] in, the answer out. EFI_TIMEOUT after 100 ms.
STATIC
EFI_STATUS
AcpmSend (
  IN OUT UINT32  Cmd[4]
  )
{
  UINT32  Front, Rear, Next, Seq, i, j, Got;

  Front = R32 (mCh.TxFront);
  Next  = (Front + 1) % mCh.Len;
  for (i = 0; i < 1000 && Next == R32 (mCh.TxRear); i++) {
    gBS->Stall (100);
  }
  if (Next == R32 (mCh.TxRear)) {
    return EFI_NOT_READY;                          // queue full
  }

  Seq = mSeq;
  mSeq = (mSeq % 63) + 1;
  Cmd[0] = (Cmd[0] & ~(0x3FU << 16)) | (Seq << 16);
  for (j = 0; j < mCh.Size / 4; j++) {
    W32 (mCh.TxBase + mCh.Size * Front + 4 * j, j < 4 ? Cmd[j] : 0);
  }
  W32 (mCh.TxFront, Next);
  W32 (APM_MAILBOX + MBOX_INTGR0, (1U << mCh.Id) << 16);

  for (i = 0; i < 1000; i++) {                      // 100 ms
    Front = R32 (mCh.RxFront);
    Rear  = R32 (mCh.RxRear);
    for (j = Rear; j != Front; j = (j + 1) % mCh.Len) {
      Got = R32 (mCh.RxBase + mCh.Size * j);
      if (((Got >> 16) & 0x3F) == Seq) {
        Cmd[0] = Got;
        Cmd[1] = R32 (mCh.RxBase + mCh.Size * j + 4);
        Cmd[2] = R32 (mCh.RxBase + mCh.Size * j + 8);
        Cmd[3] = R32 (mCh.RxBase + mCh.Size * j + 12);
        if (j != Rear) {                            // as the kernel: move the oldest into the hole
          UINT32  k;
          for (k = 0; k < mCh.Size / 4; k++) {
            W32 (mCh.RxBase + mCh.Size * j + 4 * k, R32 (mCh.RxBase + mCh.Size * Rear + 4 * k));
          }
        }
        W32 (mCh.RxRear, (Rear + 1) % mCh.Len);
        W32 (APM_MAILBOX + MBOX_INTCR1, 1U << mCh.Id);
        return EFI_SUCCESS;
      }
    }
    gBS->Stall (100);
  }
  return EFI_TIMEOUT;
}

// acpm_mfd protocol: cmd[0] = reg | type << 8 | channel << 12; cmd[1] = func | value << 8;
// answer: cmd[1] bits 15:8 = data, 31:24 = return code.
STATIC
EFI_STATUS
PmicRead (
  IN  UINT8  Type,
  IN  UINT8  Reg,
  OUT UINT8  *Val
  )
{
  UINT32      Cmd[4] = { 0 };
  EFI_STATUS  Status;

  Cmd[0] = Reg | ((UINT32)(Type & 0xF) << 8) | ((UINT32)S2MPS19_SPEEDY << 12);
  Cmd[1] = 0;                                       // FUNC_READ
  Status = AcpmSend (Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  *Val = (UINT8)(Cmd[1] >> 8);
  return ((Cmd[1] >> 24) & 0xFF) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC
EFI_STATUS
PmicWrite (
  IN UINT8  Type,
  IN UINT8  Reg,
  IN UINT8  Val
  )
{
  UINT32      Cmd[4] = { 0 };
  EFI_STATUS  Status;

  Cmd[0] = Reg | ((UINT32)(Type & 0xF) << 8) | ((UINT32)S2MPS19_SPEEDY << 12);
  Cmd[1] = 1 | ((UINT32)Val << 8);                  // FUNC_WRITE
  Status = AcpmSend (Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return ((Cmd[1] >> 24) & 0xFF) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

// ---------------------------------------------------------------- GPIO

STATIC
VOID
GpioOut (
  IN UINTN   Bank,
  IN UINT32  Pin,
  IN UINT32  Value
  )
{
  W32 (Bank + 4, (R32 (Bank + 4) & ~(1U << Pin)) | ((Value & 1) << Pin));
  W32 (Bank + 0, (R32 (Bank + 0) & ~(0xFU << (Pin * 4))) | (1U << (Pin * 4)));
}

STATIC
VOID
GpioFunc (
  IN UINTN   Bank,
  IN UINT32  Pin,
  IN UINT32  Func
  )
{
  W32 (Bank + 0, (R32 (Bank + 0) & ~(0xFU << (Pin * 4))) | (Func << (Pin * 4)));
}

// ---------------------------------------------------------------- PCIe GEN2 (ch0)

// pcie-exynos9830-v0-cal.c exynos_pcie_phy_config(), "26MHz gen2", EP_QC_WIFI branches.
STATIC CONST UINT8  mCmn[48] = {
  0x01, 0xE1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0C, 0x71, 0x45, 0x65, 0x24, 0x33, 0x18, 0xE3, 0xFC,
  0xD8, 0x05, 0xE6, 0x80, 0x00, 0x00, 0x00, 0x00, 0x60, 0x11, 0x00, 0xA0, 0x05, 0x04, 0x18, 0x88,
  0xC0, 0xFF, 0x9B, 0x52, 0x22, 0x30, 0x4F, 0xDC, 0x40, 0x00, 0x00, 0x00, 0x00, 0x0B, 0x00, 0x80,
};
STATIC CONST UINT8  mTrsv[80] = {
  0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xC0, 0xFF, 0xFF, 0x3F, 0x8C, 0xC8, 0x02, 0x01, 0x88, 0x80,
  0x06, 0x90, 0x6C, 0x66, 0x09, 0x61, 0x42, 0x44, 0xC6, 0x50, 0x0A, 0x33, 0x58, 0xE7, 0x20, 0x22,
  0x80, 0x38, 0x05, 0x85, 0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x55, 0x15, 0xAC, 0xAA, 0x3E, 0x00,
  0x00, 0x00, 0x20, 0x3F, 0x00, 0x03, 0x40, 0x00, 0x10, 0x07, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x85, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
};

STATIC
VOID
PciePhyConfig (
  VOID
  )
{
  UINT32  i, v;

  SET32 (PCIE_SYSREG, BIT1);                                         // PCS_HIGH_SPEED
  v = R32 (PCIE_SYSREG + 0xC);
  v = (((v & ~(0xFU << 4)) & ~(0xFU << 2)) | (0x3U << 2)) & ~BIT1;
  W32 (PCIE_SYSREG + 0xC, v);
  SET32 (PCIE_SYSREG + 0xC, BIT12);                                  // lane0 enable

  W32 (PCIE_ELBI + ELBI_INIT_RSTN, 1);
  W32 (PCIE_ELBI + ELBI_LANE_RSTN, 1);
  W32 (PCIE_ELBI + ELBI_TRSV_RSTN, 1);
  W32 (PCIE_ELBI + ELBI_CMN_RSTN, 1);
  gBS->Stall (10);
  W32 (PCIE_ELBI + ELBI_INIT_RSTN, 0);
  W32 (PCIE_ELBI + ELBI_LANE_RSTN, 0);
  W32 (PCIE_ELBI + ELBI_TRSV_RSTN, 0);
  W32 (PCIE_ELBI + ELBI_CMN_RSTN, 0);
  gBS->Stall (10);
  W32 (PCIE_ELBI + ELBI_INIT_RSTN, 1);

  for (i = 0; i < 48; i++) {
    W32 (PCIE_PHY + i * 4, mCmn[i]);
  }
  for (i = 0; i < 80; i++) {
    W32 (PCIE_PHY + (0x30 + i) * 4, mTrsv[i]);
  }

  W32 (PCIE_PCS + 0xF8, 0x70);                                       // tx latency
  W32 (PCIE_PCS + 0x100, 0x89);                                      // refclk out (QC Wi-Fi)
  W32 (PCIE_PCS + 0x104, 0x50);
  v = R32 (PCIE_PCS + 0xC);
  W32 (PCIE_PCS + 0xC, v & ~(BIT1 | BIT4));
  W32 (PCIE_PHY + 0x11C, (R32 (PCIE_PHY + 0x11C) & ~(0xFU << 1)) | (0x4U << 1));
  W32 (PCIE_PHY + 0x120, (R32 (PCIE_PHY + 0x120) & ~(0x1FU << 1)) | (0x6U << 1));

  gBS->Stall (1000);
  W32 (PCIE_ELBI + ELBI_LANE_RSTN, 1);
  W32 (PCIE_ELBI + ELBI_TRSV_RSTN, 1);
  W32 (PCIE_ELBI + ELBI_CMN_RSTN, 1);
  gBS->Stall (5000);
}

STATIC
VOID
PcieSetupRc (
  VOID
  )
{
  UINT32  v;

  // dw_pcie_setup: one lane.
  W32 (PCIE_DBI + DBI_PORT_LINK_CTRL, (R32 (PCIE_DBI + DBI_PORT_LINK_CTRL) & ~(0x3FU << 16)) | (1U << 16));
  W32 (PCIE_DBI + DBI_GEN2_CTRL, (R32 (PCIE_DBI + DBI_GEN2_CTRL) & ~(0x1FU << 8)) | (1U << 8));
  // dw_pcie_setup_rc: BARs, interrupt pin, bus numbers, command.
  W32 (PCIE_DBI + 0x10, 0x00000004);
  W32 (PCIE_DBI + 0x14, 0);
  W32 (PCIE_DBI + DBI_MISC_CONTROL, 1);                              // RO registers writable
  W32 (PCIE_DBI + 0x3C, (R32 (PCIE_DBI + 0x3C) & 0xFFFF00FF) | 0x100);
  W32 (PCIE_DBI + 0x18, (R32 (PCIE_DBI + 0x18) & 0xFF000000) | 0x00FF0100);
  W32 (PCIE_DBI + 0x04, (R32 (PCIE_DBI + 0x04) & 0xFFFF0000) | 0x0107);
  // exynos_pcie_setup_rc
  W32 (PCIE_DBI + 0x00, 0xA5A0144D);                                 // Samsung / 0xA5A0 (cosmetic, as the kernel)
  v = R32 (PCIE_DBI + 0x70 + 0x0C);                                  // LNKCAP: x1, 5 GT/s, L1 exit 64 us
  v &= ~((7U << 15) | (0x3FU << 4) | 0xFU);
  v |= (6U << 15) | (1U << 4) | 2U;
  W32 (PCIE_DBI + 0x70 + 0x0C, v);
  W32 (PCIE_DBI + DBI_AUX_CLK_FREQ, 0x1A);                          // 26 MHz
  W32 (PCIE_DBI + DBI_L1_SUBSTATES, 0xEA);
  W32 (PCIE_DBI + 0x40 + 4, 0);                                      // PM control/status
  SET32 (PCIE_DBI + 0x70 + 0x10, BIT5);                              // retrain link
  W32 (PCIE_DBI + 0x70 + 0x30, (R32 (PCIE_DBI + 0x70 + 0x30) & ~0xFU) | 2);   // target GEN2
  SET32 (PCIE_DBI + DBI_LINK_CTRL_STAT, BIT7);                       // extended synch (QC Wi-Fi)
}

STATIC
BOOLEAN
PcieTrain (
  VOID
  )
{
  UINT32  Try, i, v = 0;

  for (Try = 0; Try < 5; Try++) {
    SET32 (PCIE_PCS + 0xEC, BIT3);                                   // ignore rx elecidle during DBI access
    PciePhyConfig ();
    W32 (PCIE_ELBI + ELBI_SOFT_CORE_RESET, 0);
    gBS->Stall (20);
    W32 (PCIE_ELBI + ELBI_SOFT_CORE_RESET, 1);
    gBS->Stall (10000);
    GpioOut (HSI1_PINCTRL + BANK_GPF0, 1, 1);                        // PERST high
    gBS->Stall (20000);
    SET32 (PCIE_ELBI + ELBI_EXIT_L1_MODE, BIT0 | BIT4);
    W32 (PCIE_ELBI + ELBI_LINKDOWN_RST_SEL, BIT1);
    CLR32 (PCIE_ELBI + ELBI_QCH_SEL, 0xFFF);                         // no clock gating
    PcieSetupRc ();
    CLR32 (PCIE_PCS + 0xEC, BIT3);
    Log (L"  try %d: D-state %x, linkup reg %x before LTSSM\n", Try + 1,
         R32 (PCIE_ELBI + ELBI_PM_DSTATE) & 7, R32 (PCIE_ELBI + ELBI_LINKUP));
    W32 (PCIE_ELBI + ELBI_LTSSM_EN, 1);
    for (i = 0; i < 12000; i++) {                                    // 120 ms, as the kernel
      v = R32 (PCIE_ELBI + ELBI_LINKUP) & 0x1F;
      if ((v >= 0x0D) && (v <= 0x14)) {
        Log (L"  LINK UP (LTSSM 0x%x) after %d us\n", v, i * 10);
        return TRUE;
      }
      gBS->Stall (10);
    }
    Log (L"  no link: LTSSM 0x%x (0x00-0x02 detect: nothing answered; 0x03-0x0C polling/config: it's there but training fails)\n", v);
    GpioOut (HSI1_PINCTRL + BANK_GPF0, 1, 0);                        // PERST low, retry
    W32 (PCIE_ELBI + ELBI_LTSSM_EN, 0);
    gBS->Stall (10000);
  }
  return FALSE;
}

//
// Step 2 of Wi-Fi: give the QCA6390 its memory (BAR0) the way a PCI bus would, so Windows
// can hand it to a driver. BAR0 is sized (write all-ones, read back), placed at PCIE_MEM
// (start of the PCIe window, clear of the CFG0 and ECAM-test windows), and reached through
// iATU region 0 (MEM, identity). The root port forwards that range; the endpoint gets
// memory + bus mastering. Windows gets {address, size} in R8sPcieBar.
//

//
// Step 3 of Wi-Fi: interrupts. As Samsung's pcie-exynos-host-v0.c does for the QCA6390:
// MSI writes from the chip go to a target address the DesignWare controller catches
// (PCIE_MSI_ADDR_LO/HI); each vector sets a bit in PCIE_MSI_INTR0_STATUS, and ELBI
// IRQ_PULSE bit 29 (MSI rising) raises the one GIC line, SPI 314 (GSIV 346).
// The endpoint's MSI capability gets that address, data 0, up to 16 vectors.
// Self-test: reset the chip's MHI (BHI_INTVEC = 0, MHICTRL.RESET); the chip answers with
// an MSI, polled here in PCIE_MSI_INTR0_STATUS. Windows gets {target, vectors} in R8sPcieMsi.
//
#define PCIE_MEM       0x11000000
#define PCIE_MEM_MAX   0x00D00000      // up to 0x11D00000 (the ECAM test window)
// MHI BHI registers (offsets from BHIOFF; Linux drivers/bus/mhi/common.h)
#define BHI_IMGADDR_LOW     0x08
#define BHI_IMGADDR_HIGH    0x0C
#define BHI_IMGSIZE         0x10
#define BHI_IMGTXDB         0x18
#define BHI_INTVEC          0x20
#define BHI_EXECENV         0x28
#define BHI_STATUS          0x2C
#define BHI_ERRCODE         0x30
#define SBL_SIZE            0x80000     // QCA6390: the boot ROM loads the first 512 KB of amss.bin
#define DBI_MSI_ADDR_LO     0x820
#define DBI_MSI_ADDR_HI     0x824
#define DBI_MSI_INTR0_EN    0x828
#define DBI_MSI_INTR0_MASK  0x82C
#define DBI_MSI_INTR0_STAT  0x830
#define ELBI_IRQ_EN_PULSE   0x00C
#define ELBI_IRQ_MSI_RISE   BIT29

//
// The S2MPU. Samsung's hypervisor keeps a stage-2 memory protection unit in front of the
// PCIe block (HSI1): the chip may only read or write 64 KB granules it was granted, through
// HVC 0xC6000101 (the call Samsung's own Wi-Fi drivers use; found in Jesvi-iOS,
// redwood_exynos_pcie.c, after z3s's brcmfmac s2mpu.c). x1 = VID 1 << 16 | S2MPU index 24
// (HSI1), x2 = address, x3 = size, x4 = 3 (read + write). Without a grant the chip's reads
// fail: the boot ROM's EF128100.
//
#define HVC_S2MPU_GRANT   0xC6000101ULL
#define S2MPU_HSI1        ((1ULL << 16) | 24ULL)
#define S2MPU_GRANULE     0x10000ULL
#define S2MPU_RW          3ULL

extern UINT64  R8sHvc (UINT64 Function, UINT64 A1, UINT64 A2, UINT64 A3, UINT64 A4);

// S2MPU instance the grants go to: index in the DT's s2mpu instance-names (hsi0 23 = USB,
// hsi1 24 = PCIe) | VID << 16.
STATIC UINT64  mS2mpuId = S2MPU_HSI1;

// Grant [Base, Base + Size) granule by granule. Returns the number refused; *First = first answer.
STATIC
UINT32
S2mpuGrant (
  IN  UINT64  Base,
  IN  UINT64  Size,
  OUT UINT64  *First
  )
{
  UINT64  At, Ret;
  UINT32  Refused = 0;

  *First = 0;
  for (At = Base & ~(S2MPU_GRANULE - 1); At < Base + Size; At += S2MPU_GRANULE) {
    Ret = R8sHvc (HVC_S2MPU_GRANT, mS2mpuId, At, S2MPU_GRANULE, S2MPU_RW);
    if (Ret != 0) {
      if (Refused++ == 0) {
        *First = Ret;
      }
    }
  }
  return Refused;
}

//
// For Windows: Qualcomm's driver takes its DMA buffers from anywhere in RAM, so every RAM
// range Windows may use (conventional, boot services, loader) is granted to the PCIe block.
// The grants live in the hypervisor and outlast ExitBootServices. Like a laptop without an
// IOMMU: the Wi-Fi chip can reach that RAM.
//
STATIC
VOID
S2mpuGrantRam (
  IN UINT64        Id,
  IN CONST CHAR16  *Block
  )
{
  EFI_MEMORY_DESCRIPTOR  *Map = NULL, *D;
  UINTN                  Size = 0, Key, DescSize, n;
  UINT32                 DescVer, Ranges = 0, Refused = 0;
  UINT64                 Bytes = 0, First = 0, F;
  EFI_STATUS             Status;

  mS2mpuId = Id;
  Status = gBS->GetMemoryMap (&Size, Map, &Key, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL) {
    Log (L"  S2MPU: no memory map (%r)\n", Status);
    return;
  }
  Size += 8 * DescSize;
  Map   = AllocatePool (Size);
  if ((Map == NULL) || EFI_ERROR (gBS->GetMemoryMap (&Size, Map, &Key, &DescSize, &DescVer))) {
    Log (L"  S2MPU: no memory map\n");
    return;
  }
  for (n = 0; n < Size / DescSize; n++) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + n * DescSize);
    if ((D->Type != EfiConventionalMemory) && (D->Type != EfiBootServicesCode) && (D->Type != EfiBootServicesData) &&
        (D->Type != EfiLoaderCode) && (D->Type != EfiLoaderData))
    {
      continue;
    }
    Refused += S2mpuGrant (D->PhysicalStart, EFI_PAGES_TO_SIZE (D->NumberOfPages), &F);
    if ((F != 0) && (First == 0)) {
      First = F;
    }
    Bytes += EFI_PAGES_TO_SIZE (D->NumberOfPages);
    Ranges++;
  }
  FreePool (Map);
  Log (L"  S2MPU: RAM granted to the %s block: %u ranges, %lu MB, %u granules refused (first answer %lx)\n",
       Block, Ranges, RShiftU64 (Bytes, 20), Refused, First);
  mS2mpuId = S2MPU_HSI1;
}

//
// One SBL handoff after a fresh chip reset. Returns PCIE_MSI_INTR0_STATUS (0 = no MSI).
//
STATIC
UINT32
BhiTry (
  IN UINT32        Bhi,
  IN CONST CHAR16  *File,
  IN UINT64        MaxAddr,
  IN BOOLEAN       Grant,
  IN CONST CHAR8   *Label
  )
{
  UINT64                First;
  UINT32                Refused;
  EFI_FILE_PROTOCOL     *Fw = NULL;
  EFI_PHYSICAL_ADDRESS  Img = MaxAddr;
  UINTN                 Len = SBL_SIZE;
  UINT32                i, Bs = 0, LastBs = 0xFFFFFFFF, LastEe = 0xFFFFFFFF, Ee, St = 0;

  Log (L"  --- try %a ---\n", Label);
  if ((mRoot == NULL) || EFI_ERROR (mRoot->Open (mRoot, &Fw, (CHAR16 *)File, EFI_FILE_MODE_READ, 0))) {
    Log (L"  no %s on the ESP (Probe-Wifi copies it)\n", File);
    return 0;
  }
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, EFI_SIZE_TO_PAGES (SBL_SIZE), &Img))) {
    Log (L"  no buffer below %lx\n", MaxAddr);
    Fw->Close (Fw);
    return 0;
  }
  ZeroMem ((VOID *)(UINTN)Img, SBL_SIZE);
  Fw->Read (Fw, &Len, (VOID *)(UINTN)Img);
  Fw->Close (Fw);
  WriteBackDataCacheRange ((VOID *)(UINTN)Img, SBL_SIZE);
  if (Grant) {
    Refused = S2mpuGrant (Img, SBL_SIZE, &First);
    Log (L"  S2MPU grant %08x +%x: %u granules refused (first answer %lx)\n", (UINT32)Img, SBL_SIZE, Refused, First);
  }

  // Fresh chip: wake, global reset, MHI reset, BHI interrupt vector 0.
  W32 (PCIE_MEM + 0x3004, 1);
  W32 (PCIE_MEM + 0x3008, R32 (PCIE_MEM + 0x3008) | BIT0);
  gBS->Stall (10000);
  W32 (PCIE_MEM + 0x3008, R32 (PCIE_MEM + 0x3008) & ~BIT0);
  gBS->Stall (50000);
  W32 (PCIE_MEM + 0x3004, 1);
  W32 (PCIE_MEM + 0x38, R32 (PCIE_MEM + 0x38) | BIT1);
  for (i = 0; (i < 100) && (R32 (PCIE_MEM + 0x38) & BIT1); i++) {
    gBS->Stall (1000);
  }
  W32 (PCIE_MEM + Bhi + BHI_INTVEC, 0);
  Log (L"  %u bytes at %08x (starts %08x); reset done in %u ms, execenv %08x, cmd %08x\n", (UINT32)Len, (UINT32)Img,
       *(UINT32 *)(UINTN)Img, i, R32 (PCIE_MEM + Bhi + BHI_EXECENV), R32 (PCIE_CFG + 0x04));

  W32 (PCIE_DBI + DBI_MSI_INTR0_STAT, 0xFFFFFFFF);
  W32 (PCIE_MEM + Bhi + BHI_STATUS, 0);
  W32 (PCIE_MEM + Bhi + BHI_IMGADDR_HIGH, (UINT32)RShiftU64 (Img, 32));
  W32 (PCIE_MEM + Bhi + BHI_IMGADDR_LOW, (UINT32)Img);
  W32 (PCIE_MEM + Bhi + BHI_IMGSIZE, (UINT32)Len);
  W32 (PCIE_MEM + Bhi + BHI_IMGTXDB, 0x1A5A1234);
  for (i = 0; i < 1500; i++) {
    Bs = R32 (PCIE_MEM + Bhi + BHI_STATUS);
    Ee = R32 (PCIE_MEM + Bhi + BHI_EXECENV);
    St = R32 (PCIE_DBI + DBI_MSI_INTR0_STAT);
    if ((Bs != LastBs) || (Ee != LastEe)) {
      Log (L"    %4u ms: BHI status %08x execenv %08x errcode %08x MSI %08x\n", i, Bs, Ee,
           R32 (PCIE_MEM + Bhi + BHI_ERRCODE), St);
      LastBs = Bs;
      LastEe = Ee;
    }
    if ((St != 0) && (((Bs >> 30) & 3) == 2)) {
      break;                                                         // loaded, and its MSI came
    }
    if ((St != 0) && (i > 50)) {
      break;                                                         // error reported with an MSI
    }
    gBS->Stall (1000);
  }
  Log (L"  result %a: status %08x execenv %08x errcode %08x errdbg %08x %08x %08x MSI %08x\n", Label,
       R32 (PCIE_MEM + Bhi + BHI_STATUS), R32 (PCIE_MEM + Bhi + BHI_EXECENV), R32 (PCIE_MEM + Bhi + BHI_ERRCODE),
       R32 (PCIE_MEM + Bhi + 0x34), R32 (PCIE_MEM + Bhi + 0x38), R32 (PCIE_MEM + Bhi + 0x3C), St);
  return St;
}

STATIC
VOID
PcieMsiSetupAndTest (
  IN UINT32  BarSize
  )
{
  EFI_PHYSICAL_ADDRESS  Page = 0xFFFFFFFF;
  UINT32                Ptr, Hdr = 0, Ctrl, Mmc, Mme, DataOff, i, St = 0, Bhi, Pulse;
  UINT64                Var[2];
  EFI_STATUS            Status;

  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &Page))) {
    Log (L"  MSI: no page for the target address\n");
    return;
  }
  ZeroMem ((VOID *)(UINTN)Page, EFI_PAGE_SIZE);

  // Root complex: target address, all 32 vectors enabled and unmasked, MSI -> IRQ line.
  W32 (PCIE_DBI + DBI_MSI_ADDR_LO, (UINT32)Page);
  W32 (PCIE_DBI + DBI_MSI_ADDR_HI, 0);
  W32 (PCIE_DBI + DBI_MSI_INTR0_EN, 0xFFFFFFFF);
  W32 (PCIE_DBI + DBI_MSI_INTR0_MASK, 0);
  W32 (PCIE_DBI + DBI_MSI_INTR0_STAT, 0xFFFFFFFF);
  SET32 (PCIE_ELBI + ELBI_IRQ_EN_PULSE, ELBI_IRQ_MSI_RISE);
  W32 (PCIE_ELBI + ELBI_IRQ_PULSE, R32 (PCIE_ELBI + ELBI_IRQ_PULSE));

  // Endpoint: find the MSI capability (ID 5).
  Ptr = R32 (PCIE_CFG + 0x34) & 0xFC;
  for (i = 0; (i < 48) && (Ptr >= 0x40); i++) {
    Hdr = R32 (PCIE_CFG + Ptr);
    if ((Hdr & 0xFF) == 0x05) {
      break;
    }
    Ptr = (Hdr >> 8) & 0xFC;
  }
  if ((Ptr < 0x40) || ((Hdr & 0xFF) != 0x05)) {
    Log (L"  MSI: the endpoint has no MSI capability\n");
    return;
  }
  Ctrl    = Hdr >> 16;
  Mmc     = (Ctrl >> 1) & 7;                                         // log2 of vectors it can do
  Mme     = (Mmc > 4) ? 4 : Mmc;                                     // up to 16
  DataOff = (Ctrl & BIT7) ? 0xC : 0x8;
  W32 (PCIE_CFG + Ptr + 4, (UINT32)Page);
  if (Ctrl & BIT7) {
    W32 (PCIE_CFG + Ptr + 8, 0);
  }
  W32 (PCIE_CFG + Ptr + DataOff, R32 (PCIE_CFG + Ptr + DataOff) & 0xFFFF0000);   // data 0
  Ctrl = (Ctrl & ~(7U << 4)) | (Mme << 4) | BIT0;
  W32 (PCIE_CFG + Ptr, (Hdr & 0xFFFF) | (Ctrl << 16));
  Log (L"  MSI: target %08x, cap at %02x, %a, can %u vectors, enabled %u; ctrl now %04x\n",
       (UINT32)Page, Ptr, (Hdr & (BIT7 << 16)) ? "64-bit" : "32-bit", 1U << Mmc, 1U << Mme,
       R32 (PCIE_CFG + Ptr) >> 16);

  W32 (PCIE_CFG + Ptr + 0x0C, 0);                                    // per-vector mask (cap has PVM)

  //
  // The first run read MHIVER = DEADBEEF and MHICTRL.RESET stayed set: the chip's SoC wasn't
  // running. Do what Linux ath11k does first (ath11k_pci_sw_reset): wake it
  // (PCIE_SOC_WAKE 0x3004), pulse PCIE_SOC_GLOBAL_RESET (0x3008 bit 0, 10 ms each way),
  // then give its boot ROM up to 2 s to come up before the MHI reset.
  //
  W32 (PCIE_MEM + 0x3004, 1);
  gBS->Stall (5000);
  Log (L"  SoC before reset: global reset %08x, MHIVER %08x\n", R32 (PCIE_MEM + 0x3008), R32 (PCIE_MEM + 0x8));
  W32 (PCIE_MEM + 0x3008, R32 (PCIE_MEM + 0x3008) | BIT0);
  gBS->Stall (10000);
  W32 (PCIE_MEM + 0x3008, R32 (PCIE_MEM + 0x3008) & ~BIT0);
  gBS->Stall (10000);
  for (i = 0; i < 200; i++) {
    if (R32 (PCIE_MEM + 0x8) != 0xDEADBEEF) {
      break;
    }
    gBS->Stall (10000);
  }
  W32 (PCIE_MEM + 0x3004, 1);
  Log (L"  SoC after reset (%u ms): global reset %08x, MHIVER %08x, cfg 04 %08x\n", i * 10,
       R32 (PCIE_MEM + 0x3008), R32 (PCIE_MEM + 0x8), R32 (PCIE_CFG + 0x04));

  // Self-test through MHI.
  Bhi = R32 (PCIE_MEM + 0x28);
  Log (L"  MHI before: ver %08x ctrl %08x status %08x bhioff %08x\n", R32 (PCIE_MEM + 0x8),
       R32 (PCIE_MEM + 0x38), R32 (PCIE_MEM + 0x48), Bhi);
  if ((Bhi != 0) && (Bhi + 0x40 <= BarSize)) {
    Log (L"  BHI before: execenv %08x status %08x\n", R32 (PCIE_MEM + Bhi + 0x28), R32 (PCIE_MEM + Bhi + 0x2C));
    W32 (PCIE_MEM + Bhi + BHI_INTVEC, 0);                            // vector 0 for BHI events
  }
  W32 (PCIE_MEM + 0x38, R32 (PCIE_MEM + 0x38) | BIT1);              // MHICTRL.MHI_RESET
  for (i = 0; (i < 100) && (R32 (PCIE_MEM + 0x38) & BIT1); i++) {
    gBS->Stall (1000);
  }
  Log (L"  MHI reset done after %u ms: MHISTATUS %08x, execenv %08x (0 = boot ROM)\n", i, R32 (PCIE_MEM + 0x48),
       ((Bhi != 0) && (Bhi + 0x40 <= BarSize)) ? R32 (PCIE_MEM + Bhi + BHI_EXECENV) : 0xFFFFFFFF);

  //
  // In the boot ROM the chip sends nothing until it is given its first stage (SBL): Linux
  // mhi_fw_load_bhi. The second run showed the boot ROM refusing it for good (BHI status
  // FFFFFFFF, errcode EF128100, errdbg = our address and size). To tell "can't read our
  // RAM" from "doesn't like the image", three tries, each after a fresh chip reset:
  //   A  the phone's own amss.bin, buffer anywhere below 4 GB (as before)
  //   B  the Windows driver's wlanfw.bin (Qualcomm's laptop build), same kind of buffer
  //   C  the phone's amss.bin again, buffer below 0xA0000000 (another part of RAM)
  // Same error code for all three = the chip can't read host memory (DMA path).
  //
  Log (L"  root port: cmd %08x BAR0 %08x BAR1 %08x; endpoint cmd %08x\n", R32 (PCIE_DBI + 0x04),
       R32 (PCIE_DBI + 0x10), R32 (PCIE_DBI + 0x14), R32 (PCIE_CFG + 0x04));
  if (mBootMode) {
    // Every boot: no test loads (Qualcomm's driver loads the firmware itself); just make the
    // RAM reachable for the chip.
    S2mpuGrantRam (S2MPU_HSI1, L"PCIe");
  } else if ((Bhi != 0) && (Bhi + 0x40 <= BarSize)) {
    // All three always: the chip also raises vector 0 to report a failed load, so an MSI
    // alone doesn't mean success (first run stopped after A because of that).
    St  = BhiTry (Bhi, L"\\EFI\\r8s\\amss.bin", 0xFFFFFFFF, FALSE, "A (phone amss.bin, no S2MPU grant)");
    St |= BhiTry (Bhi, L"\\EFI\\r8s\\amss.bin", 0xFFFFFFFF, TRUE, "B (phone amss.bin, S2MPU granted)");
    St |= BhiTry (Bhi, L"\\EFI\\r8s\\wlanfw.bin", 0xFFFFFFFF, TRUE, "C (Windows wlanfw.bin, S2MPU granted)");
  }
  St = R32 (PCIE_DBI + DBI_MSI_INTR0_STAT);
  if ((Bhi != 0) && (Bhi + 0x40 <= BarSize)) {
    Log (L"  BHI at the end: status %08x execenv %08x errcode %08x errdbg %08x %08x %08x\n",
         R32 (PCIE_MEM + Bhi + BHI_STATUS), R32 (PCIE_MEM + Bhi + BHI_EXECENV), R32 (PCIE_MEM + Bhi + BHI_ERRCODE),
         R32 (PCIE_MEM + Bhi + 0x34), R32 (PCIE_MEM + Bhi + 0x38), R32 (PCIE_MEM + Bhi + 0x3C));
  }
  Pulse = R32 (PCIE_ELBI + ELBI_IRQ_PULSE);
  Log (L"  MSI test: INTR0 status %08x after %u ms, ELBI pulse %08x (bit 29 = MSI) -> %a\n", St, i, Pulse,
       (St != 0) ? "the chip CAN interrupt" : "no MSI seen");
  Log (L"  MHI after: ctrl %08x status %08x\n", R32 (PCIE_MEM + 0x38), R32 (PCIE_MEM + 0x48));
  W32 (PCIE_DBI + DBI_MSI_INTR0_STAT, 0xFFFFFFFF);
  W32 (PCIE_ELBI + ELBI_IRQ_PULSE, Pulse);

  Var[0] = Page;
  Var[1] = 1U << Mme;
  Status = gRT->SetVariable (L"R8sPcieMsi", &mR8sPcieVarGuid,
             EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS, sizeof (Var), Var);
  Log (L"  R8sPcieMsi variable for Windows: %r\n", Status);
}

STATIC
VOID
PcieAssignBar0 (
  VOID
  )
{
  UINT32      Lo, Hi, Size, Bar[2];
  UINT64      Var[2];
  EFI_STATUS  St;

  if (R32 (PCIE_CFG) != 0x110117CB) {
    return;
  }

  Lo = R32 (PCIE_CFG + 0x10);
  W32 (PCIE_CFG + 0x04, R32 (PCIE_CFG + 0x04) & ~0x7U);             // decoding off while sizing
  W32 (PCIE_CFG + 0x10, 0xFFFFFFFF);
  Bar[0] = R32 (PCIE_CFG + 0x10);
  Hi = 0;
  if ((Lo & 0x6) == 0x4) {                                           // 64-bit BAR
    W32 (PCIE_CFG + 0x14, 0xFFFFFFFF);
    Bar[1] = R32 (PCIE_CFG + 0x14);
    Hi = Bar[1];
  }
  Size = ~(Bar[0] & ~0xFU) + 1;
  Log (L"  BAR0: was %08x, sizing reads %08x %08x -> %a %u KB\n", Lo, Bar[0], Hi,
       ((Lo & 0x6) == 0x4) ? "64-bit" : "32-bit", Size / 1024);
  if ((Size == 0) || (Size > PCIE_MEM_MAX) || (Hi != 0xFFFFFFFF && (Lo & 0x6) == 0x4)) {
    Log (L"  BAR0 size doesn't fit the window: not assigned\n");
    W32 (PCIE_CFG + 0x10, Lo);
    return;
  }

  W32 (PCIE_CFG + 0x10, PCIE_MEM | (Lo & 0xF));
  if ((Lo & 0x6) == 0x4) {
    W32 (PCIE_CFG + 0x14, 0);
  }

  // iATU region 0: MEM, CPU PCIE_MEM.. -> PCI PCIE_MEM..
  W32 (PCIE_DBI + ATU_VIEWPORT, 0);
  W32 (PCIE_DBI + ATU_LOWER_BASE, PCIE_MEM);
  W32 (PCIE_DBI + ATU_UPPER_BASE, 0);
  W32 (PCIE_DBI + ATU_LIMIT, PCIE_MEM + Size - 1);
  W32 (PCIE_DBI + ATU_LOWER_TARGET, PCIE_MEM);
  W32 (PCIE_DBI + ATU_UPPER_TARGET, 0);
  W32 (PCIE_DBI + ATU_CR1, 0);                                       // MEM
  W32 (PCIE_DBI + ATU_CR2, BIT31);
  gBS->Stall (100);

  // Root port: memory window base/limit (type 1 header 0x20), memory + bus master.
  W32 (PCIE_DBI + 0x20, ((PCIE_MEM >> 16) & 0xFFF0) | ((PCIE_MEM + Size - 1) & 0xFFF00000));
  W32 (PCIE_DBI + 0x04, R32 (PCIE_DBI + 0x04) | 0x6);
  // Endpoint: memory + bus master.
  W32 (PCIE_CFG + 0x04, (R32 (PCIE_CFG + 0x04) & ~0x7U) | 0x6);

  Log (L"  BAR0 at %08x; cfg 04 %08x 10 %08x; root 20 %08x\n", PCIE_MEM, R32 (PCIE_CFG + 0x04),
       R32 (PCIE_CFG + 0x10), R32 (PCIE_DBI + 0x20));
  Log (L"  BAR0 +0 %08x +4 %08x +8 %08x (MHI regs)\n", R32 (PCIE_MEM), R32 (PCIE_MEM + 4), R32 (PCIE_MEM + 8));

  Var[0] = PCIE_MEM;
  Var[1] = Size;
  St = gRT->SetVariable (L"R8sPcieBar", &mR8sPcieVarGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS, sizeof (Var), Var);
  Log (L"  R8sPcieBar variable for Windows: %r\n", St);

  PcieMsiSetupAndTest (Size);
}

STATIC
VOID
PcieReadEndpoint (
  VOID
  )
{
  UINT32  i, Id, v, CapOff, CapHdr, CapId, CapNext, CapCtl, Cmd;
  UINT32  Bar0, Bar1, Mask0, Mask1;
  UINT64  BarMask, BarSize;

  v = R32 (PCIE_DBI + DBI_LINK_CTRL_STAT);
  Log (L"  link: GEN%d x%d\n", (v >> 16) & 0xF, (v >> 20) & 0x3F);
  W32 (PCIE_ELBI + ELBI_IRQ_PULSE, R32 (PCIE_ELBI + ELBI_IRQ_PULSE));

  // Preserve the pre-probe map in the log before replacing the CFG0/ECAM
  // regions. This shows which viewport the firmware actually used for the
  // fixed config aperture when the endpoint first came up.
  for (i = 0; i < 4; i++) {
    W32 (PCIE_DBI + ATU_VIEWPORT, i);
    Log (L"  iATU %d before probe: base %08x limit %08x target %08x ctrl1 %08x ctrl2 %08x\n",
         i, R32 (PCIE_DBI + ATU_LOWER_BASE), R32 (PCIE_DBI + ATU_LIMIT),
         R32 (PCIE_DBI + ATU_LOWER_TARGET), R32 (PCIE_DBI + ATU_CR1), R32 (PCIE_DBI + ATU_CR2));
  }

  // iATU viewport 1: CFG0 to bus 1, device 0, function 0.
  W32 (PCIE_DBI + ATU_VIEWPORT, 1);
  W32 (PCIE_DBI + ATU_LOWER_BASE, PCIE_CFG);
  W32 (PCIE_DBI + ATU_UPPER_BASE, 0);
  W32 (PCIE_DBI + ATU_LIMIT, PCIE_CFG + 0x2000 - 1);
  W32 (PCIE_DBI + ATU_LOWER_TARGET, 1U << 24);
  W32 (PCIE_DBI + ATU_UPPER_TARGET, 0);
  W32 (PCIE_DBI + ATU_CR1, 4);                                       // CFG0
  W32 (PCIE_DBI + ATU_CR2, BIT31);
  gBS->Stall (100);

  Id = R32 (PCIE_CFG);
  if (Id == 0x110117CB) {
    EFI_STATUS  St = gRT->SetVariable (L"R8sPcieUp", &mR8sPcieVarGuid,
                       EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS, sizeof (Id), &Id);
    Log (L"  R8sPcieUp variable for Windows: %r\n", St);
  }
  Log (L"  endpoint: vendor %04x device %04x%s\n", Id & 0xFFFF, Id >> 16,
       (Id == 0x110117CB) ? L"  = Qualcomm QCA6390 (Windows: PCI\\VEN_17CB&DEV_1101)" : L"");
  for (i = 0; i < 0x40; i += 16) {
    Log (L"  cfg %02x: %08x %08x %08x %08x\n", i, R32 (PCIE_CFG + i), R32 (PCIE_CFG + i + 4),
         R32 (PCIE_CFG + i + 8), R32 (PCIE_CFG + i + 12));
  }

  //
  // Windows reads PCI config space only in the standard ECAM layout (bus << 20 | dev << 15 |
  // fn << 12). The DesignWare iATU has a "config shift mode" (REGION_CTRL_2 bit 28) that
  // takes the device/function from those address bits. Linux maps bus 1 at CPU base + 1 MB
  // with a zero PCI target address. Mirror that setup: device 0 must read as the QCA6390,
  // function 1 and device 1 must read as nothing.
  //
  Log (L"  DesignWare version %08x type %08x\n", R32 (PCIE_DBI + 0x8F8), R32 (PCIE_DBI + 0x8FC));
  W32 (PCIE_DBI + ATU_VIEWPORT, 2);
  W32 (PCIE_DBI + ATU_LOWER_BASE, PCIE_ECAM_TEST + 0x100000);
  W32 (PCIE_DBI + ATU_UPPER_BASE, 0);
  W32 (PCIE_DBI + ATU_LIMIT, PCIE_ECAM_TEST + 0x200000 - 1);
  W32 (PCIE_DBI + ATU_LOWER_TARGET, 0);
  W32 (PCIE_DBI + ATU_UPPER_TARGET, 0);
  W32 (PCIE_DBI + ATU_CR1, 4);                                       // CFG0
  W32 (PCIE_DBI + ATU_CR2, BIT31 | BIT28);                           // enable, CFG shift mode
  gBS->Stall (100);
  v = R32 (PCIE_DBI + ATU_CR2);
  Log (L"  ECAM test: region 2 CTRL2 reads %08x (shift mode %a)\n", v, (v & BIT28) ? "kept" : "NOT supported");
  if ((v & BIT28) != 0) {
    Log (L"  ECAM ATU2: base %08x limit %08x target %08x ctrl1 %08x ctrl2 %08x\n",
         R32 (PCIE_DBI + ATU_LOWER_BASE), R32 (PCIE_DBI + ATU_LIMIT),
         R32 (PCIE_DBI + ATU_LOWER_TARGET), R32 (PCIE_DBI + ATU_CR1), v);
    Log (L"  ECAM dev 0 fn 0: %08x %08x (should be 110117CB, as above)\n", R32 (PCIE_ECAM_TEST + 0x100000), R32 (PCIE_ECAM_TEST + 0x100008));
    Log (L"  ECAM dev 0 fn 1: %08x (should be FFFFFFFF)\n", R32 (PCIE_ECAM_TEST + 0x101000));
    for (i = 0; i < 32; i++) {
      Log (L"  ECAM bus 1 dev %02x fn 0: %08x\n", i,
           R32 (PCIE_ECAM_TEST + 0x100000 + (i << 15)));
    }
  }

  // Samsung's Exynos driver selects the requested BDF through the CFG0 target address.
  // Verify that explicit device-1 routing returns no device, then restore QCA6390 at dev 0.
  W32 (PCIE_DBI + ATU_VIEWPORT, 1);
  W32 (PCIE_DBI + ATU_LOWER_TARGET, (1U << 24) | (1U << 19));  // bus 1, device 1, function 0
  gBS->Stall (100);
  Log (L"  CFG0 dev 1 target readback %08x ctrl2 %08x; config %08x (target 01080000, config FFFFFFFF expected)\n",
       R32 (PCIE_DBI + ATU_LOWER_TARGET), R32 (PCIE_DBI + ATU_CR2), R32 (PCIE_CFG));
  Log (L"  CFG0 dev 1 header: command %08x class/rev %08x subsystem %08x BAR0 %08x BAR1 %08x\n",
       R32 (PCIE_CFG + 4), R32 (PCIE_CFG + 8), R32 (PCIE_CFG + 0x2C),
       R32 (PCIE_CFG + 0x10), R32 (PCIE_CFG + 0x14));
  W32 (PCIE_DBI + ATU_LOWER_TARGET, (1U << 24) | (1U << 16));  // bus 1, device 0, function 1
  gBS->Stall (100);
  Log (L"  CFG0 dev 0 fn 1 target %08x config %08x class/rev %08x subsystem %08x (config FFFFFFFF expected)\n",
       R32 (PCIE_DBI + ATU_LOWER_TARGET), R32 (PCIE_CFG), R32 (PCIE_CFG + 8), R32 (PCIE_CFG + 0x2C));
  W32 (PCIE_DBI + ATU_LOWER_TARGET, 1U << 24);                 // restore bus 1, device 0
  gBS->Stall (100);
  Log (L"  CFG0 dev 0 target readback %08x config %08x (target 01000000, config 110117CB expected)\n",
       R32 (PCIE_DBI + ATU_LOWER_TARGET), R32 (PCIE_CFG));

  // The device's command register is zero with memory decoding off. Probe the
  // 64-bit BAR size using the PCI all-ones convention, then restore both words.
  Cmd  = R32 (PCIE_CFG + 4);
  Bar0 = R32 (PCIE_CFG + 0x10);
  Bar1 = R32 (PCIE_CFG + 0x14);
  Log (L"  BAR probe: command %08x BAR0 %08x BAR1 %08x\n", Cmd, Bar0, Bar1);
  if (((Cmd & 3) == 0) && ((Bar0 & 1) == 0) && (((Bar0 >> 1) & 3) == 2)) {
    W32 (PCIE_CFG + 0x10, 0xFFFFFFFF);
    W32 (PCIE_CFG + 0x14, 0xFFFFFFFF);
    gBS->Stall (100);
    Mask0 = R32 (PCIE_CFG + 0x10);
    Mask1 = R32 (PCIE_CFG + 0x14);
    W32 (PCIE_CFG + 0x14, Bar1);
    W32 (PCIE_CFG + 0x10, Bar0);
    gBS->Stall (100);
    BarMask = ((UINT64)Mask1 << 32) | (Mask0 & 0xFFFFFFF0U);
    BarSize = ~BarMask + 1;
    Log (L"  BAR0 64-bit mask %08x:%08x size %lx restored %08x:%08x\n",
         Mask1, Mask0, BarSize, R32 (PCIE_CFG + 0x14), R32 (PCIE_CFG + 0x10));
  } else {
    Log (L"  BAR0 size probe skipped: memory decode active, or BAR0 is not a 64-bit memory BAR\n");
  }

  // Dump the conventional capability list, especially MSI/MSI-X, which a
  // Windows bus driver would need to describe to the Qualcomm miniport.
  CapOff = R32 (PCIE_CFG + 0x34) & 0xFC;
  for (i = 0; i < 48 && CapOff >= 0x40 && CapOff < 0x100; i++) {
    CapHdr  = R32 (PCIE_CFG + CapOff);
    CapId   = CapHdr & 0xFF;
    CapNext = (CapHdr >> 8) & 0xFC;
    CapCtl  = CapHdr >> 16;
    Log (L"  PCI capability @%02x: id %02x next %02x control %04x\n", CapOff, CapId, CapNext, CapCtl);
    if (CapId == 0x05) {
      if ((CapCtl & BIT7) != 0) {
        Log (L"    MSI-64 address %08x:%08x data %04x\n",
             R32 (PCIE_CFG + CapOff + 8), R32 (PCIE_CFG + CapOff + 4), R32 (PCIE_CFG + CapOff + 12) & 0xFFFF);
      } else {
        Log (L"    MSI-32 address %08x data %04x\n",
             R32 (PCIE_CFG + CapOff + 4), R32 (PCIE_CFG + CapOff + 8) & 0xFFFF);
      }
    } else if (CapId == 0x11) {
      Log (L"    MSI-X table %08x PBA %08x\n",
           R32 (PCIE_CFG + CapOff + 4), R32 (PCIE_CFG + CapOff + 8));
    }
    if ((CapNext == 0) || (CapNext == CapOff)) {
      break;
    }
    CapOff = CapNext;
  }

  W32 (PCIE_DBI + ATU_VIEWPORT, 2);
  W32 (PCIE_DBI + ATU_CR2, 0);                                       // region off again

  PcieAssignBar0 ();
}

// ---------------------------------------------------------------- main

//
// "usbtest" (one-shot): is USB (DWC3, HSI0 = S2MPU instance 23) behind an S2MPU we can grant
// to? Granting all RAM to it in "wifi boot" hung the boot (or took minutes), so: one granule
// per VID, each step logged and flushed before the call, then 16 granules with a VID that
// answered 0.
//
STATIC
VOID
UsbS2mpuTest (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  Buf = 0xFFFFFFFF;
  UINT64                Ret, Vid, Good = 0xFF;
  UINT32                i, Refused = 0;

  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, 32, &Buf))) {
    Log (L"usbtest: no buffer\n");
    return;
  }
  Buf = (Buf + S2MPU_GRANULE - 1) & ~(S2MPU_GRANULE - 1);       // 64 KB aligned, inside the 128 KB
  Log (L"usbtest: PCIe (HSI1, instance 24) VID 1 first, for comparison ...\n");
  Log (L"usbtest:   answer %lx\n", R8sHvc (HVC_S2MPU_GRANT, S2MPU_HSI1, Buf, S2MPU_GRANULE, S2MPU_RW));
  // VID 0 hung on the first call (2026-12-26): PCIe's VID 1 and VID 2 only.
  for (Vid = 1; Vid <= 2; Vid++) {
    Log (L"usbtest: HSI0 (instance 23) VID %lu, one granule at %lx ...\n", Vid, Buf);
    Ret = R8sHvc (HVC_S2MPU_GRANT, (Vid << 16) | 23, Buf, S2MPU_GRANULE, S2MPU_RW);
    Log (L"usbtest:   answer %lx\n", Ret);
    if ((Ret == 0) && (Good == 0xFF)) {
      Good = Vid;
    }
  }
  if (Good == 0xFF) {
    Log (L"usbtest: no VID accepted for HSI0\n");
    return;
  }
  Log (L"usbtest: 16 granules with VID %lu ...\n", Good);
  for (i = 0; i < 16; i++) {
    if (R8sHvc (HVC_S2MPU_GRANT, (Good << 16) | 23, 0x880000000ULL + i * S2MPU_GRANULE, S2MPU_GRANULE, S2MPU_RW) != 0) {
      Refused++;
    }
  }
  Log (L"usbtest: done, %u of 16 refused\n", Refused);
}

EFI_STATUS
EFIAPI
R8sProbeMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CHAR8       Mode[32];
  BOOLEAN     Ipc, Wifi;
  UINT8       Ctrl = 0, Out = 0, Id = 0;
  EFI_STATUS  Status;
  UINT32      i;

  OpenFiles (ImageHandle, Mode, sizeof (Mode));
  Wifi      = (AsciiStrnCmp (Mode, "wifi", 4) == 0);   // "wifi" (once) or "wifi boot" (every boot)
  mBootMode = (AsciiStrStr (Mode, "boot") != NULL);
  mQuiet    = mBootMode && (AsciiStrStr (Mode, "verbose") == NULL);
  if (AsciiStrStr (Mode, "usbtest") != NULL) {
    UsbS2mpuTest ();
    goto Done;
  }
  if (mQuiet) {
    Print (L"Wi-Fi: powering the chip ...\n");
  }
  Log (L"=== r8s-woa Wi-Fi probe, mode '%a' ===\n", Mode[0] ? Mode : "acpm");

  if (!MapIo (APM_SRAM & ~0xFFFULL, 0x39000, L"APM SRAM") || !MapIo (APM_MAILBOX, 0x1000, L"APM mailbox") ||
      !MapIo (PERIC1_PINCTRL, 0x1000, L"PERIC1 pinctrl") || !MapIo (HSI1_PINCTRL, 0x1000, L"HSI1 pinctrl") ||
      !MapIo (CMU_HSI1, 0x8000, L"CMU HSI1") || !MapIo (PMU_BASE, 0x4000, L"PMU") ||
      !MapIo (0x13020000, 0x10000, L"SYSREG HSI1"))
  {
    Log (L"Can't map the registers; stopping.\n");
    goto Done;
  }

  // 1. ACPM
  Ipc = AcpmInit ();
  if (Ipc) {
    Log (L"PMIC channel: id %d type %d poll %d, queue %d x %d B\n", mCh.Id, mCh.Type, mCh.Poll, mCh.Len, mCh.Size);
    Status = PmicRead (0x00, PMIC_ID_TOP_REG, &Id);
    Log (L"S2MPS19 TOP reg 0x00 (chip id)          ... %r  0x%02x\n", Status, Id);
    Status = PmicRead (S2MPS19_PMIC, B4M_CTRL, &Ctrl);
    Log (L"S2MPS19 BUCK4M CTRL (VDD_WIFI_0P95)     ... %r  0x%02x (%a)\n", Status, Ctrl, (Ctrl & 0xC0) ? "on" : "off");
    Status = PmicRead (S2MPS19_PMIC, B4M_OUT1, &Out);
    Log (L"S2MPS19 BUCK4M OUT1                     ... %r  0x%02x\n", Status, Out);
    if (EFI_ERROR (Status)) {
      Ipc = FALSE;
    }
  }

  Log (L"WLAN_EN gpb0-4: CON %08x DAT %02x;  PERST gpf0-1 / CLKREQ gpf0-0: CON %08x DAT %02x\n",
       R32 (PERIC1_PINCTRL + BANK_GPB0), R32 (PERIC1_PINCTRL + BANK_GPB0 + 4),
       R32 (HSI1_PINCTRL + BANK_GPF0), R32 (HSI1_PINCTRL + BANK_GPF0 + 4));
  Log (L"CMU_HSI1 PCIE_USER mux %08x; gates:", R32 (CMU_HSI1 + 0x620));
  for (i = 0x2000; i <= 0x2038; i += 4) {
    if ((i == 0x2000) || (i >= 0x2024)) {
      Log (L" %x=%08x", i, R32 (CMU_HSI1 + i));
    }
  }
  Log (L"\nPMU PCIE0 PHY control (0x718) %08x; sysreg %08x %08x\n", R32 (PMU_BASE + PMU_PCIE0_PHY),
       R32 (PCIE_SYSREG), R32 (PCIE_SYSREG + 0xC));

  if (!Wifi) {
    Log (L"Read-only run done. Run Probe-Wifi.ps1 -Mode wifi for the bring-up.\n");
    goto Done;
  }

  // 2. Power
  Log (L"--- bring-up ---\n");
  if (!Ipc) {
    Log (L"No ACPM IPC: can't switch the Wi-Fi supply on. Trying the link anyway (it fails if BUCK4M is off).\n");
  } else if ((Ctrl & 0xC0) != 0xC0) {
    Status = PmicWrite (S2MPS19_PMIC, B4M_CTRL, (UINT8)(Ctrl | 0xC0));
    PmicRead (S2MPS19_PMIC, B4M_CTRL, &Ctrl);
    Log (L"BUCK4M on                               ... %r  CTRL now 0x%02x\n", Status, Ctrl);
    gBS->Stall (5000);
  }
  GpioOut (PERIC1_PINCTRL + BANK_GPB0, 4, 1);
  Log (L"WLAN_EN high; waiting 100 ms\n");
  gBS->Stall (100000);

  // 3. Clocks, PHY isolation, pins
  if (!MapIo (0x133B0000, 0x50000, L"PCIe GEN2") || !MapIo (0x11000000, 0x1000000, L"PCIe window")) {
    Log (L"Can't map the PCIe registers; stopping.\n");
    goto Done;
  }
  for (i = 0x2024; i <= 0x2038; i += 4) {
    SET32 (CMU_HSI1 + i, BIT20 | BIT21);                             // manual, on
  }
  SET32 (CMU_HSI1 + 0x2000, BIT20 | BIT21);
  SET32 (PMU_BASE + PMU_PCIE0_PHY, BIT0);
  GpioFunc (HSI1_PINCTRL + BANK_GPF0, 0, 2);                         // CLKREQ
  GpioOut (HSI1_PINCTRL + BANK_GPF0, 1, 0);                          // PERST low
  // phy_all_pwrdn_clear
  SET32 (PCIE_SYSREG + 0xC, BIT12);
  CLR32 (PCIE_PCS + 0x100, BIT6);
  CLR32 (PCIE_PCS + 0x104, BIT7);
  W32 (PCIE_PHY + 0x20 * 4, 0xC0);
  W32 (PCIE_PHY + 0x57 * 4, 0x7E);
  Log (L"clocks/isolation/pins set: PMU %08x, ELBI linkup reg %08x\n", R32 (PMU_BASE + PMU_PCIE0_PHY), R32 (PCIE_ELBI + ELBI_LINKUP));

  // 4. Link
  if (PcieTrain ()) {
    PcieReadEndpoint ();
  } else {
    Log (L"No link after 5 tries. If BUCK4M didn't turn on, the chip has no power.\n");
  }

Done:
  Log (L"=== probe done ===\n");
  if (mQuiet) {
    UINTN  n = mQuietLen;

    if (mLog != NULL) {
      mLog->Write (mLog, &n, mQuietBuf);
    }
    Print (L"Wi-Fi: %a\n", (AsciiStrStr (mQuietBuf, "S2MPU: RAM granted") != NULL) ? "ready" : "failed (see r8s-probe.txt)");
  }
  if (mLog != NULL) {
    mLog->Close (mLog);
  }
  return EFI_SUCCESS;
}
