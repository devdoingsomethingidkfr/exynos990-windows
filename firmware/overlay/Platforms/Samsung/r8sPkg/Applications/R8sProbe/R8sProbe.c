/** @file
  r8s-woa: Wi-Fi hardware probe (QCA6390 on PCIe GEN2 channel 0). UEFI Shell app.

  Run by startup.nsh when \r8s-probe.cfg exists on the ESP (Probe-Wifi.ps1 writes it). The
  cfg holds the mode; it is deleted first thing, so a hang can't repeat on the next boot.
  Everything is logged to \r8s-probe.txt (Pull-Logs.ps1 fetches it).

    gputest  the GPU's power domain (pd-embedded_g3d) on, clock through ACPM DVFS, Mali-G77 registers logged.
             "wifi boot gpu" does the same on every boot and leaves the GPU on for Windows (r8sgpu.sys).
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
STATIC BOOLEAN            mGpuOk;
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
STATIC UINT8  mPmicChannel = S2MPS19_SPEEDY;   // 0 main PMIC (S2MPS19), 1 sub PMIC (S2MPS22)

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

  Cmd[0] = Reg | ((UINT32)(Type & 0xF) << 8) | ((UINT32)mPmicChannel << 12);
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

  Cmd[0] = Reg | ((UINT32)(Type & 0xF) << 8) | ((UINT32)mPmicChannel << 12);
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
STATIC UINT64  mS2mpuFid = HVC_S2MPU_GRANT;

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
    Ret = R8sHvc (mS2mpuFid, mS2mpuId, At, S2MPU_GRANULE, S2MPU_RW);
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


// ================================================================ sound test ("sndtest", one-shot)
//
// The loudspeakers the way Jesvi-iOS plays them on the S20+ (same SoC; redwood_exynos_sound.c, snd=1 with
// snd_samsung=1): Samsung's audio DSP stays off and the AP drives ABOX itself: pd-aud on, CMU_AUD (PLL_AUD0
// 1179.648 MHz), the stock kernel's playback register set, RDMA3 -> SIFS0 -> UAIF2 (DSP_A, 4 x 32 bit, 6.144 MHz)
// -> the two CS35L41 amplifiers (bit-banged I2C on gpp4-2/3, 0x41 top = slot 0 reset gpb2-4, 0x40 bottom =
// slot 1 reset gpb2-5: the same in the S20 FE's device tree). Plays 3 s of 1 kHz at -20 dBFS with the
// amplifiers 24 dB under their full level, then stops. Every step logged (and flushed) first.
//
#define SND_PMU_AUD_CFG      0x1900
#define SND_PMU_AUD_STATUS   0x1904
#define SND_PMU_ABOX_PAD     0x1920
#define SND_CMU              0x18C00000
#define SND_ABOX             0x18C50000
#define SND_MMU              0x18E50000
#define SND_PERIC0           0x10430000
#define SND_GPP4             (SND_PERIC0 + 0x80)
#define SND_GPB1             (PERIC1_PINCTRL + 0x100)
#define SND_GPB2             (PERIC1_PINCTRL + 0x120)
#define SND_RDMA(o)          (SND_ABOX + 0x1300 + (o))           // RDMA3
#define SND_UAIF_CTRL0       (SND_ABOX + 0x520)
#define SND_UAIF_CTRL1       (SND_ABOX + 0x524)
#define SND_UAIF_STATUS      (SND_ABOX + 0x52C)
#define SND_RING_FRAMES      8160U                               // 170 periods of 1 kHz: no click at the wrap
#define SND_RING_BYTES       (SND_RING_FRAMES * 4)

extern UINT64  R8sSmc (UINT64 Function, UINT64 A1, UINT64 A2, UINT64 A3);

STATIC CONST UINT16  mSndRegOff[] = {
  0x0038, 0x0044, 0x0200, 0x0204, 0x0208, 0x020c, 0x0210, 0x0214, 0x0218, 0x021c, 0x0220, 0x0224, 0x0228, 0x022c,
  0x0230, 0x0234, 0x0238, 0x023c, 0x0240, 0x0244, 0x0248, 0x024c, 0x0250, 0x0254, 0x0258, 0x025c, 0x0260, 0x0264,
  0x0268, 0x026c, 0x0280, 0x0284, 0x0288, 0x028c, 0x0290, 0x0294, 0x0298, 0x029c, 0x02a0, 0x02b0, 0x02b4, 0x02b8,
  0x0300, 0x0304, 0x030c, 0x0310, 0x0328, 0x032c, 0x0330, 0x0334, 0x0338, 0x034c, 0x0350, 0x0354, 0x0358, 0x2710,
  0x2714, 0x2718, 0x271c, 0x2700
};
STATIC CONST UINT32  mSndRegVal[] = {
  0x00000010, 0x00000140, 0x03020202, 0x0000001b, 0x00000000, 0x00000000, 0x72100000, 0xffff3654, 0x02020202,
  0x02000202, 0x02000000, 0x02000200, 0x02000400, 0x00800600, 0x02000800, 0x02000a00, 0x02000c00, 0x02000e00,
  0x02001000, 0x02001200, 0x02001400, 0x02001600, 0x02c01800, 0x01a01ac0, 0x01a01c60, 0x01101e00, 0x02c02000,
  0x01a022c0, 0x01a02460, 0x01102600, 0x00802800, 0x02002a00, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
  0x00000000, 0x00000000, 0x00010008, 0x20010101, 0x01010101, 0x01010101, 0x00000000, 0x00000948, 0x00000000,
  0x00732100, 0x02000000, 0x02000200, 0x02000400, 0x02000600, 0x02000800, 0x02c00a00, 0x01a00cc0, 0x01a00e60,
  0x01901000, 0x00010000, 0x00000ccc, 0x00010000, 0x00000ccc, 0x9bb000fc
};

// cs35l41-tables.c otp_map_2 (from Jesvi-iOS): register, shift, size
STATIC CONST struct { UINT32 Reg; UINT8 Shift, Size; } mOtpMap[99] = {
  {0x02030,0,4}, {0x02030,7,1}, {0x0208c,24,6}, {0x02090,14,4}, {0x02090,10,4}, {0x0300c,11,4}, {0x0394c,23,2}, {0x03950,0,7},
  {0x03950,8,7}, {0x03950,16,8}, {0x03950,24,8}, {0x03954,0,7}, {0x03954,8,7}, {0x03954,16,8}, {0x03954,24,8}, {0x03958,0,7},
  {0x03958,8,7}, {0x03958,16,8}, {0x03958,24,8}, {0x0395c,0,7}, {0x0395c,8,7}, {0x0395c,16,8}, {0x0395c,24,8}, {0x0416c,0,8},
  {0x04160,0,7}, {0x0416c,8,8}, {0x04160,16,10}, {0x0416c,16,12}, {0x0416c,28,1}, {0x04170,0,6}, {0x04170,6,1}, {0x04170,8,6},
  {0x04170,14,1}, {0x04170,16,9}, {0x04360,0,5}, {0x04360,6,9}, {0x04448,0,8}, {0x04448,8,8}, {0x04448,16,8}, {0x04448,24,8},
  {0x0444c,0,3}, {0x06e30,0,5}, {0x06e30,8,5}, {0x06e30,16,5}, {0x06e30,24,5}, {0x06e34,0,5}, {0x06e34,8,5}, {0x06e34,16,5},
  {0x06e34,24,5}, {0x06e38,0,5}, {0x06e38,8,5}, {0x06e38,16,5}, {0x06e38,24,5}, {0x06e3c,0,5}, {0x06e3c,8,5}, {0x06e3c,16,5},
  {0x06e3c,24,5}, {0x06e40,0,5}, {0x06e40,8,5}, {0x06e40,16,5}, {0x06e40,24,5}, {0x06e44,0,5}, {0x06e48,0,10}, {0x06e48,10,10},
  {0x06e48,20,10}, {0x06e4c,0,10}, {0x06e4c,10,10}, {0x06e4c,20,10}, {0x06e50,0,10}, {0x06e50,10,10}, {0x06e50,20,10}, {0x06e54,0,10},
  {0x06e54,10,10}, {0x06e54,20,10}, {0x06e58,0,10}, {0x06e58,10,10}, {0x06e58,20,10}, {0x06e5c,0,10}, {0x06e5c,10,10}, {0x06e5c,20,10},
  {0x06e60,0,10}, {0x06e60,10,10}, {0x06e60,20,10}, {0x06e64,0,10}, {0x07418,7,5}, {0x0741c,0,5}, {0x0741c,11,4}, {0x0741c,19,4},
  {0x07434,17,1}, {0x07434,18,7}, {0x07068,0,9}, {0x0410c,7,1}, {0x0400c,0,7}, {0x04000,11,1}, {0x17040,0,8}, {0x17040,8,8},
  {0x17040,16,8}, {0x17040,24,8}, {0x17044,0,24},
};

STATIC
BOOLEAN
SndWait (
  IN UINTN   Addr,
  IN UINT32  Mask,
  IN UINT32  Want,
  IN UINT32  Us
  )
{
  UINT32  i;

  for (i = 0; i < Us; i += 10) {
    if ((R32 (Addr) & Mask) == Want) {
      return TRUE;
    }
    gBS->Stall (10);
  }
  return (R32 (Addr) & Mask) == Want;
}

STATIC VOID SndDiv (UINT32 Off, UINT32 Mask, UINT32 Val)
{
  W32 (SND_CMU + Off, (R32 (SND_CMU + Off) & ~Mask) | Val);
  SndWait (SND_CMU + Off, BIT16, 0, 1000);
}

// ---- bit-banged I2C on gpp4-2 (SCL) / gpp4-3 (SDA): a line is let go (input, the pull-up raises it) or pulled low
#define I2C_SCL  mI2cScl
#define I2C_SDA  mI2cSda
// The bus the bit-banged I2C runs on: the amps' gpp4-2/3 unless the camera test switches it.
STATIC UINTN   mI2cBank  = SND_GPP4;
STATIC UINT32  mI2cScl   = 2, mI2cSda = 3, mI2cDelay = 5;
STATIC VOID I2cLine (UINT32 Pin, BOOLEAN High)
{
  if (High) {
    W32 (mI2cBank, R32 (mI2cBank) & ~(0xFU << (Pin * 4)));                               // input
  } else {
    W32 (mI2cBank + 4, R32 (mI2cBank + 4) & ~(1U << Pin));
    W32 (mI2cBank, (R32 (mI2cBank) & ~(0xFU << (Pin * 4))) | (1U << (Pin * 4)));         // output low
  }
  gBS->Stall (mI2cDelay);
}
STATIC BOOLEAN I2cSda (VOID) { return (R32 (mI2cBank + 4) >> I2C_SDA) & 1; }
STATIC VOID I2cStart (VOID) { I2cLine (I2C_SDA, TRUE); I2cLine (I2C_SCL, TRUE); I2cLine (I2C_SDA, FALSE); I2cLine (I2C_SCL, FALSE); }
STATIC VOID I2cStop (VOID) { I2cLine (I2C_SDA, FALSE); I2cLine (I2C_SCL, TRUE); I2cLine (I2C_SDA, TRUE); }
STATIC BOOLEAN I2cByte (UINT8 B)       // TRUE = acknowledged
{
  UINT32   i;
  BOOLEAN  Ack;

  for (i = 0; i < 8; i++) {
    I2cLine (I2C_SDA, (B & 0x80) != 0);
    I2cLine (I2C_SCL, TRUE);
    I2cLine (I2C_SCL, FALSE);
    B <<= 1;
  }
  I2cLine (I2C_SDA, TRUE);
  I2cLine (I2C_SCL, TRUE);
  Ack = !I2cSda ();
  I2cLine (I2C_SCL, FALSE);
  return Ack;
}
STATIC UINT8 I2cRead (BOOLEAN Last)
{
  UINT32  i;
  UINT8   B = 0;

  I2cLine (I2C_SDA, TRUE);
  for (i = 0; i < 8; i++) {
    I2cLine (I2C_SCL, TRUE);
    B = (UINT8)((B << 1) | (I2cSda () ? 1 : 0));
    I2cLine (I2C_SCL, FALSE);
  }
  I2cLine (I2C_SDA, Last);             // ACK all but the last
  I2cLine (I2C_SCL, TRUE);
  I2cLine (I2C_SCL, FALSE);
  I2cLine (I2C_SDA, TRUE);
  return B;
}

STATIC BOOLEAN AmpWrite (UINT8 Addr, UINT32 Reg, UINT32 Val)
{
  UINT8    B[8] = { (UINT8)(Reg >> 24), (UINT8)(Reg >> 16), (UINT8)(Reg >> 8), (UINT8)Reg,
                    (UINT8)(Val >> 24), (UINT8)(Val >> 16), (UINT8)(Val >> 8), (UINT8)Val };
  BOOLEAN  Ok;
  UINT32   i;

  I2cStart ();
  Ok = I2cByte ((UINT8)(Addr << 1));
  for (i = 0; Ok && i < 8; i++) {
    Ok = I2cByte (B[i]);
  }
  I2cStop ();
  return Ok;
}

STATIC BOOLEAN AmpRead (UINT8 Addr, UINT32 Reg, UINT32 *Val)
{
  BOOLEAN  Ok;
  UINT32   i, V = 0;

  I2cStart ();
  Ok = I2cByte ((UINT8)(Addr << 1)) && I2cByte ((UINT8)(Reg >> 24)) && I2cByte ((UINT8)(Reg >> 16)) &&
       I2cByte ((UINT8)(Reg >> 8)) && I2cByte ((UINT8)Reg);
  if (Ok) {
    I2cStart ();                       // repeated start
    Ok = I2cByte ((UINT8)((Addr << 1) | 1));
    for (i = 0; Ok && i < 4; i++) {
      V = (V << 8) | I2cRead (i == 3);
    }
  }
  I2cStop ();
  *Val = V;
  return Ok;
}

STATIC BOOLEAN AmpUpd (UINT8 Addr, UINT32 Reg, UINT32 Mask, UINT32 Val)
{
  UINT32  Old;

  return AmpRead (Addr, Reg, &Old) && AmpWrite (Addr, Reg, (Old & ~Mask) | (Val & Mask));
}

STATIC VOID AmpKey (UINT8 Addr, BOOLEAN Unlock)
{
  AmpWrite (Addr, 0x40, Unlock ? 0x5555 : 0xCCCC);
  AmpWrite (Addr, 0x40, Unlock ? 0xAAAA : 0x3333);
}

STATIC BOOLEAN AmpOtp (UINT8 Addr)
{
  UINT32  Mem[32], Id = 0, Bit = 16, Word = 2, i, Size, Value, Mask;

  AmpKey (Addr, TRUE);
  if (!AmpRead (Addr, 0x10, &Id)) {
    return FALSE;
  }
  for (i = 0; i < 32; i++) {
    if (!AmpRead (Addr, 0x400 + 4 * i, &Mem[i])) {
      return FALSE;
    }
  }
  Id &= 0xF;
  if (((Mem[1] & 0xFFFFFFFE) != 0x1500) || ((Mem[2] & 0xFFFF) != 0x300) || (Id < 1) || (Id > 3)) {
    Log (L"  amp %x: OTP header %08x %08x id %u: not unpacked\n", Addr, Mem[1], Mem[2], Id);
    AmpKey (Addr, FALSE);
    return FALSE;
  }
  for (i = 0; i < 99; i++) {
    Size = mOtpMap[i].Size;
    if (Bit + Size - 1 >= 32) {
      Value = (Mem[Word] >> Bit) & ((1U << (32 - Bit)) - 1);
      Word++;
      Value |= (Mem[Word] & ((1U << (Bit + Size - 32)) - 1)) << (32 - Bit);
      Bit += Size - 32;
    } else {
      Value = (Mem[Word] >> Bit) & ((1U << Size) - 1);
      Bit += Size;
    }
    if (Bit == 32) {
      Bit = 0;
      Word++;
    }
    if ((mOtpMap[i].Reg != 0) && !((Id == 1) && (i == 93))) {
      Mask = ((1U << Size) - 1) << mOtpMap[i].Shift;
      if (!AmpUpd (Addr, mOtpMap[i].Reg, Mask, Value << mOtpMap[i].Shift)) {
        AmpKey (Addr, FALSE);
        return FALSE;
      }
    }
  }
  AmpKey (Addr, FALSE);
  return TRUE;
}

// reset released before; identified, trimmed, set up for UAIF2 (slave, DSP_A, 32-bit slots, 24 bits, 48 kHz, SCLK 6.144 MHz), muted
STATIC BOOLEAN AmpPrepare (UINT8 Addr, UINT32 Slot)
{
  UINT32  DevId = 0, RevId = 0, St = 0, i;

  if (!AmpRead (Addr, 0x0, &DevId) || !AmpRead (Addr, 0x4, &RevId)) {
    Log (L"  amp %x: does not answer\n", Addr);
    return FALSE;
  }
  Log (L"  amp %x: device %x revision %x\n", Addr, DevId, RevId);
  if (DevId != (((RevId & 0xF) % 2) ? 0x35B40U : 0x35A40U)) {
    Log (L"  amp %x: not a CS35L41\n", Addr);
    return FALSE;
  }
  AmpWrite (Addr, 0x10110, 0x7FFCFE3F);                              // IRQ1_MASK1
  if (RevId == 0xA0) {
    AmpKey (Addr, TRUE);
    AmpWrite (Addr, 0x3854, 0x05180240);
    AmpWrite (Addr, 0x7418, 0x9091A1C8);
    AmpWrite (Addr, 0x3014, 0x0200EE0E);
    AmpWrite (Addr, 0x381C, 0x00000051);
    AmpWrite (Addr, 0x0054, 0x00000004);
    AmpWrite (Addr, 0x10318, 0);
    AmpWrite (Addr, 0x10B18, 0);
    AmpKey (Addr, FALSE);
  }
  for (i = 0; i < 100; i++) {
    if (AmpRead (Addr, 0x1001C, &St) && (St & 2)) {                 // IRQ1_STATUS4 OTP_BOOT_DONE
      break;
    }
    gBS->Stall (1000);
  }
  if (!(St & 2)) {
    Log (L"  amp %x: OTP_BOOT_DONE never came (%x)\n", Addr, St);
    return FALSE;
  }
  if (!AmpOtp (Addr)) {
    Log (L"  amp %x: OTP trims not unpacked\n", Addr);
    return FALSE;
  }
  AmpUpd (Addr, 0x480C, 0x3, 0x3);                                   // SP_HIZ_CTRL
  AmpUpd (Addr, 0x3808, 0x7F, ((4100 - 1600) / 50) + 0x10);          // boost peak 4100 mA
  AmpUpd (Addr, 0x4808, 0xFF000000 | 0x0700 | 0x40 | 0x10 | 0x04 | 0x01, 32U << 24);   // SP_FORMAT: DSP_A, 32-bit slots
  AmpUpd (Addr, 0x4840, 0x3F, 24);                                   // SP_RX_WL
  AmpUpd (Addr, 0x4820, 0x3F3F, Slot | ((Slot ^ 1) << 8));           // SP_FRAME_RX_SLOT
  AmpUpd (Addr, 0x2C0C, 0x1F, 0x03);                                 // GLOBAL_CLK_CTRL: 48 kHz
  AmpUpd (Addr, 0x4804, 0x3F, 0x28);                                 // SP_RATE_CTRL: SCLK 6.144 MHz
  AmpUpd (Addr, 0x2C04, 0x0800, 0x0800);                             // PLL from SCLK
  AmpUpd (Addr, 0x2C04, 0x07E0, 0x28U << 5);
  AmpUpd (Addr, 0x2C04, 0x0010, 0);
  AmpUpd (Addr, 0x2C04, 0x0007, 0);
  AmpUpd (Addr, 0x2C04, 0x0800, 0);
  AmpUpd (Addr, 0x2C04, 0x0010, 0x0010);
  AmpWrite (Addr, 0x4C00, 0x08);                                     // DAC_PCM1_SRC = ASPRX1
  AmpUpd (Addr, 0x6000, 0x7FFU << 3, 0x400U << 3);                   // muted
  AmpUpd (Addr, 0x4800, 1U << 16, 1U << 16);                         // ASPRX1 on
  return TRUE;
}

STATIC BOOLEAN AmpUp (UINT8 Addr)
{
  UINT32  St = 0, t;

  AmpWrite (Addr, 0x40, 0x55);
  AmpWrite (Addr, 0x40, 0xAA);
  AmpWrite (Addr, 0x2084, 0x002F1AA0);
  AmpWrite (Addr, 0x40, 0xCC);
  AmpWrite (Addr, 0x40, 0x33);
  AmpUpd (Addr, 0x2014, 1, 1);                                       // PWR_CTRL1 GLOBAL_EN
  for (t = 0; t < 20; t++) {
    if (AmpRead (Addr, 0x10010, &St) && (St & (0x01000000 | 0x800281C0))) {
      break;
    }
    gBS->Stall (1000);
  }
  AmpWrite (Addr, 0x10010, 0x01000000);
  Log (L"  amp %x: power-up IRQ1_STATUS1 %08x (%a)\n", Addr, St,
       (St & 0x800281C0) ? "FAULT" : (St & 0x01000000) ? "done" : "not done");
  return (St & 0x01000000) && !(St & 0x800281C0);
}

STATIC VOID AmpDown (UINT8 Addr)
{
  UINT32  St = 0, t;

  AmpUpd (Addr, 0x6000, 0x7FFU << 3, 0x400U << 3);
  AmpUpd (Addr, 0x2014, 1, 0);
  for (t = 0; t < 20; t++) {
    if (AmpRead (Addr, 0x10010, &St) && (St & 0x00800000)) {
      break;
    }
    gBS->Stall (1000);
  }
  AmpWrite (Addr, 0x10010, 0x00800000);
  AmpWrite (Addr, 0x40, 0x55);
  AmpWrite (Addr, 0x40, 0xAA);
  AmpWrite (Addr, 0x2084, 0x002F1AA3);
  AmpWrite (Addr, 0x40, 0xCC);
  AmpWrite (Addr, 0x40, 0x33);
}


// Steps 1-3 of the sound test, also run on every "wifi boot" so Windows' r8saudio finds the audio block powered and
// clocked (pd-aud's DTZPC restore is an SMC and LDO4S needs ACPM: neither is easy from a Windows driver).
STATIC
BOOLEAN
SndPowerClocks (
  IN BOOLEAN  Ipc
  )
{
  UINT32                i, Con3;
  UINT8                 Ldo = 0;
  UINT64                Ret;

  if (!MapIo (SND_CMU, 0x4000, L"CMU_AUD") || !MapIo (SND_ABOX, 0x3000, L"ABOX") || !MapIo (SND_MMU, 0x9000, L"ABOX SysMMU") ||
      !MapIo (SND_PERIC0, 0x1000, L"PERIC0 pinctrl"))
  {
    return FALSE;
  }

  // 1. the amplifiers' VA (1.8 V): sub-PMIC S2MPS22 LDO4S, CTRL 0x2D, enable 7:6
  if (Ipc) {
    mPmicChannel = 1;
    if (!EFI_ERROR (PmicRead (1, 0x2D, &Ldo)) && ((Ldo & 0xC0) != 0xC0)) {
      PmicWrite (1, 0x2D, (UINT8)(Ldo | 0xC0));
      gBS->Stall (5000);
    }
    PmicRead (1, 0x2D, &Ldo);
    mPmicChannel = S2MPS19_SPEEDY;
    Log (L"LDO4S (amps' VA) CTRL now %02x\n", Ldo);
  } else {
    Log (L"no ACPM: LDO4S left as it is\n");
  }

  // 2. pd-aud
  Log (L"pd-aud status %x ...\n", R32 (PMU_BASE + SND_PMU_AUD_STATUS));
  if (!(R32 (PMU_BASE + SND_PMU_AUD_STATUS) & 1)) {
    W32 (PMU_BASE + SND_PMU_AUD_CFG, R32 (PMU_BASE + SND_PMU_AUD_CFG) | 1);
    if (!SndWait (PMU_BASE + SND_PMU_AUD_STATUS, 1, 1, 10000)) {
      Log (L"pd-aud does not power on\n");
      return FALSE;
    }
  }
  Log (L"DTZPC restore SMC ...\n");
  Ret = R8sSmc (0x82000410ULL, 1, 0x18E10204ULL, 2);
  W32 (PMU_BASE + SND_PMU_ABOX_PAD, R32 (PMU_BASE + SND_PMU_ABOX_PAD) | BIT11);
  Log (L"pd-aud on, SMC answers %lx, pads %x\n", Ret, R32 (PMU_BASE + SND_PMU_ABOX_PAD));

  // 3. CMU_AUD
  Con3 = R32 (SND_CMU + 0x10C);
  Log (L"PLL_AUD0 CON0 %x CON3 %x CON5 %x\n", R32 (SND_CMU + 0x100), Con3, R32 (SND_CMU + 0x114));
  {
    UINT64  M = (Con3 >> 16) & 0x3FF, P = (Con3 >> 8) & 0x3F, S = Con3 & 7, K = R32 (SND_CMU + 0x114) & 0xFFFF, Rate = 0;

    if ((P != 0) && (S <= 6)) {
      Rate = DivU64x64Remainder (MultU64x64 (26000000ULL, LShiftU64 (M, 16) + K), LShiftU64 (P, 16 + (UINTN)S), NULL);
    }
    if (!(Con3 & BIT29) || (Rate < 1179648000ULL - 118000) || (Rate > 1179648000ULL + 118000)) {
      Log (L"PLL_AUD0 at %lu Hz: setting 1179.648 MHz\n", Rate);
      W32 (SND_CMU + 0x100, R32 (SND_CMU + 0x100) & ~BIT4);
      SndWait (SND_CMU + 0x100, BIT7, 0, 1000);
      W32 (SND_CMU + 0x10C, R32 (SND_CMU + 0x10C) & ~BIT31);
      W32 (SND_CMU + 0x000, 4 * 500);
      W32 (SND_CMU + 0x114, (R32 (SND_CMU + 0x114) & ~0xFFFFU) | 31740);
      Con3 = R32 (SND_CMU + 0x10C) & ~((0x3FFU << 16) | (0x3FU << 8) | 7U);
      W32 (SND_CMU + 0x10C, Con3 | (181U << 16) | (4U << 8) | BIT4 | BIT31);
      if (!SndWait (SND_CMU + 0x10C, BIT29, BIT29, 10000)) {
        Log (L"PLL_AUD0 does not lock\n");
        return FALSE;
      }
      W32 (SND_CMU + 0x100, R32 (SND_CMU + 0x100) | BIT4);
      SndWait (SND_CMU + 0x100, BIT7, 0, 1000);
    } else {
      Log (L"PLL_AUD0 already at 1179.648 MHz\n");
    }
  }
  SndDiv (0x1804, 0x7, 5);                                           // BUS 196.6 MHz
  SndDiv (0x1808, 0x3, 2);                                           // BUSP
  SndDiv (0x1800, 0x1FF, 15);                                        // AUDIF 73.728 MHz
  SndDiv (0x1828, 0x1FF, 0);                                         // SCLK
  {
    STATIC CONST UINT32  Gates[] = { 0x2010, 0x2018, 0x2028, 0x2048, 0x2058, 0x205C, 0x2070, 0x2074, 0x2078, 0x2094, 0x20A0 };
    STATIC CONST UINT32  Qchs[]  = { 0x301C, 0x3028, 0x3044, 0x3048 };
    UINT32               g;

    for (i = 0; i < ARRAY_SIZE (Gates); i++) {
      g = R32 (SND_CMU + Gates[i]);
      W32 (SND_CMU + Gates[i], (g & BIT20) ? (g | BIT21) : (g & ~BIT28));
    }
    for (i = 0; i < ARRAY_SIZE (Qchs); i++) {
      W32 (SND_CMU + Qchs[i], (R32 (SND_CMU + Qchs[i]) & ~BIT0) | BIT1);
    }
  }
  W32 (SND_CMU + 0x1014, R32 (SND_CMU + 0x1014) & ~0x3U);           // UAIF2 from AUDIF
  SndWait (SND_CMU + 0x1014, BIT16, 0, 1000);
  Log (L"CMU_AUD set: CON3 %x BUS %x AUDIF %x\n", R32 (SND_CMU + 0x10C), R32 (SND_CMU + 0x1804), R32 (SND_CMU + 0x1800));

  return TRUE;
}

// S2mpuGrantRam with another HVC function id (the GPU variants), then back to the Wi-Fi one.
STATIC
VOID
S2mpuGrantRamFid (
  IN UINT64        Fid,
  IN UINT64        Id,
  IN CONST CHAR16  *Block
  )
{
  mS2mpuFid = Fid;
  S2mpuGrantRam (Id, Block);
  mS2mpuFid = HVC_S2MPU_GRANT;
}

// ---------------------------------------------------------------- GPU (Mali-G77 MP11)

//
// pd-embedded_g3d on, as Samsung's kernel does it (flexpmu_cal_local_exynos9830.h embedded_g3d_on, pmucal_local.c,
// exynos-el3_mon.c), then the clock through ACPM DVFS (acpm_dvfs.c exynos_acpm_set_rate; the DVFS channel is the
// clock-controller's acpm-ipc-channel, 0 in the live DT; G3D is dvfs index 10; rates in kHz). The GPU is left on for
// Windows: the ACPI GPU0 device reads EMBEDDED_G3D_STATUS in _STA, so r8sgpu.sys only loads when this worked.
//
#define G3D_PMU_CFG          0x2200
#define G3D_PMU_STAT         0x2204
#define G3D_PMU_OUT          0x2220
#define PMU_ATOMIC_SET       0xC000          // pmucal_set_bit_atomic: offset | 0xC000
#define G3D_CMU_TOP          0x1A330000      // PLL_G3D: CON0 +0x100, CON1 +0x104
#define G3D_CMU              0x18400000      // CMU_G3D: PLL_CON0_MUX_CLKCMU_EMBEDDED_G3D_USER +0x600
#define G3D_GPU              0x18500000      // mali@18500000, 0x5000
#define G3D_NEED_SMC         0x18410204      // pd-embedded_g3d need_smc
#define G3D_DVFS_IDX         10              // enum acpm_dvfs_id: G3D
#define G3D_START_KHZ        260000          // gpu_dvfs_start_clock (0x3F7A0)
#define ACPM_DVFS_CH_ID      0

STATIC ACPM_CH  mDvfsCh;

//
// Variants, as extra words in the mode (Probe-Wifi.ps1 -Gpu -GpuOpts low,bus,...):
//   gpulow     156 MHz instead of 260 (lowest DVFS level)     gpumid   572 MHz
//   gpuclk=NNN that clock in MHz (Probe-Wifi.ps1 -GpuMhz), through ACPM like the others
//   gpunodvfs  no ACPM call at all (clock left at the PLL's reset rate)
//   gpunoprep  skip the PLL / mux steps before the power-on (PMU only)
//   gpubus     also switch the G3D bus and switch muxes (CMU_G3D +0x610, +0x620) to their PLLs
//   gpugates   force CMU_G3D's clock gates on (manual mode) instead of automatic gating
//   gpus2mpu   grant all RAM to the GPU's four S2MPU instances (g3d0..3, DT indices 30..33)
//   gpus2mpuw  the same with the Wi-Fi HVC (0xC6000101) instead of the generic one (0xC6000100)
//
STATIC CONST CHAR8  *mGpuMode = "";
#define GPU_OPT(w)  (AsciiStrStr (mGpuMode, (w)) != NULL)

// The DVFS channel's table entry (found by id). Only the table and the queue indices are read.
STATIC
BOOLEAN
AcpmOpenDvfs (
  VOID
  )
{
  UINTN   Fw = APM_SRAM + ACPM_INITDATA;
  UINT32  IpcChannels = R32 (Fw + 8), IpcApMax = R32 (Fw + 24), i, k, Base;

  if ((IpcApMax == 0) || (IpcApMax > 32) || (IpcChannels == 0) || (IpcChannels >= APM_SRAM_SIZE)) {
    return FALSE;
  }
  for (i = 0; (i < IpcApMax) && (IpcChannels + (i + 1) * 72 <= APM_SRAM_SIZE); i++) {
    Base = APM_SRAM + IpcChannels + i * 72;
    if (R32 (Base) != ACPM_DVFS_CH_ID) {
      continue;
    }
    for (k = 16; k <= 48; k += 4) {
      if ((k != 28) && (k != 32) && (k != 36) && !SramOk (R32 (Base + k))) {
        Log (L"GPU: DVFS channel (table %d) queue offset +%d = 0x%x outside the SRAM\n", i, k, R32 (Base + k));
        return FALSE;
      }
    }
    mDvfsCh.Id      = R32 (Base);
    mDvfsCh.Type    = R32 (Base + 12);
    mDvfsCh.Poll    = R32 (Base + 68);
    mDvfsCh.TxRear  = APM_SRAM + R32 (Base + 16);
    mDvfsCh.TxFront = APM_SRAM + R32 (Base + 20);
    mDvfsCh.TxBase  = APM_SRAM + R32 (Base + 24);
    mDvfsCh.RxRear  = APM_SRAM + R32 (Base + 40);
    mDvfsCh.RxFront = APM_SRAM + R32 (Base + 44);
    mDvfsCh.RxBase  = APM_SRAM + R32 (Base + 48);
    mDvfsCh.Len     = R32 (Base + 52);
    mDvfsCh.Size    = R32 (Base + 56);
    Log (L"GPU: DVFS channel = table %d, id %d type %d poll %d, queue %d x %d B\n",
         i, mDvfsCh.Id, mDvfsCh.Type, mDvfsCh.Poll, mDvfsCh.Len, mDvfsCh.Size);
    return (mDvfsCh.Len != 0) && (mDvfsCh.Len <= 64) && (mDvfsCh.Size >= 16) && (mDvfsCh.Size <= 64);
  }
  Log (L"GPU: no ACPM channel with id %d\n", ACPM_DVFS_CH_ID);
  return FALSE;
}

STATIC
EFI_STATUS
AcpmDvfs (
  IN OUT UINT32  Cmd[4]
  )
{
  ACPM_CH     Save = mCh;
  EFI_STATUS  Status;

  mCh    = mDvfsCh;
  Status = AcpmSend (Cmd);
  mCh    = Save;
  return Status;
}

STATIC
VOID
GpuDump (
  VOID
  )
{
  UINTN  g = G3D_GPU;

  Log (L"GPU: GPU_ID %08x  L2_FEATURES %08x  CORE_FEATURES %08x  TILER_FEATURES %08x  MEM_FEATURES %08x\n",
       R32 (g + 0x000), R32 (g + 0x004), R32 (g + 0x008), R32 (g + 0x00C), R32 (g + 0x010));
  Log (L"GPU: MMU_FEATURES %08x  AS_PRESENT %08x  JS_PRESENT %08x  GPU_STATUS %08x  COHERENCY_FEATURES %08x\n",
       R32 (g + 0x014), R32 (g + 0x018), R32 (g + 0x01C), R32 (g + 0x034), R32 (g + 0x300));
  Log (L"GPU: SHADER_PRESENT %08x%08x  TILER_PRESENT %08x  L2_PRESENT %08x  STACK_PRESENT %08x\n",
       R32 (g + 0x104), R32 (g + 0x100), R32 (g + 0x110), R32 (g + 0x120), R32 (g + 0xE00));
  Log (L"GPU: THREAD_MAX_THREADS %x  MAX_WORKGROUP %x  MAX_BARRIER %x  THREAD_FEATURES %08x  THREAD_TLS_ALLOC %x\n",
       R32 (g + 0x0A0), R32 (g + 0x0A4), R32 (g + 0x0A8), R32 (g + 0x0AC), R32 (g + 0x310));
  Log (L"GPU: TEXTURE_FEATURES %08x %08x %08x %08x  JS0_FEATURES %08x JS1 %08x JS2 %08x\n",
       R32 (g + 0x0B0), R32 (g + 0x0B4), R32 (g + 0x0B8), R32 (g + 0x0BC), R32 (g + 0x0C0), R32 (g + 0x0C4), R32 (g + 0x0C8));
  Log (L"GPU: SHADER_READY %08x  TILER_READY %08x  L2_READY %08x  SHADER_CONFIG %08x  TILER_CONFIG %08x  L2_MMU_CONFIG %08x  JM_CONFIG %08x\n",
       R32 (g + 0x140), R32 (g + 0x150), R32 (g + 0x160), R32 (g + 0xF04), R32 (g + 0xF08), R32 (g + 0xF0C), R32 (g + 0xF00));
  Log (L"GPU: COHERENCY_ENABLE %08x  GPU_IRQ_RAWSTAT %08x  JOB_IRQ_RAWSTAT %08x  MMU_IRQ_RAWSTAT %08x  L2_CONFIG %08x\n",
       R32 (g + 0x304), R32 (g + 0x020), R32 (g + 0x1000), R32 (g + 0x2000), R32 (g + 0x048));
}

// Read only: the GPU's power state and PLL_G3D (CMU_TOP +0x10C, pll_0718x, FOUT = 26 MHz * M / (P << S)).
STATIC
VOID
GpuClockLog (
  VOID
  )
{
  UINT32  Con3, M, P, S;

  if (!MapIo (G3D_CMU_TOP, 0x1000, L"CMU_TOP")) {
    return;
  }
  Con3 = R32 (G3D_CMU_TOP + 0x10C);
  M    = (Con3 >> 16) & 0x3FF;
  P    = (Con3 >> 8) & 0x3F;
  S    = Con3 & 7;
  Log (L"GPU clock: EMBEDDED_G3D STATUS %x, PLL_G3D CON3 %08x (enable %d stable %d M %d P %d S %d) = %d MHz, CON0 %08x\n",
       R32 (PMU_BASE + G3D_PMU_STAT), Con3, (Con3 >> 31) & 1, (Con3 >> 29) & 1, M, P, S,
       (P != 0) ? (UINT32)((26ULL * M) / ((UINT64)P << S)) : 0, R32 (G3D_CMU_TOP + 0x100));
}

// "nogpu": the G3D domain off (embedded_g3d_off), so ACPI's GPU0 _STA says absent and Windows
// does not load r8sgpu. The bootloader leaves the GPU on, so this is the only way to keep it out.
STATIC
VOID
GpuOff (
  VOID
  )
{
  UINT32  i;

  if (!MapIo (G3D_CMU_TOP, 0x1000, L"CMU_TOP") || !MapIo (G3D_CMU, 0x4000, L"CMU_G3D")) {
    return;
  }
  if (!(R32 (PMU_BASE + G3D_PMU_STAT) & 1)) {
    Log (L"GPU: already off\n");
    return;
  }
  CLR32 (PMU_BASE + G3D_PMU_CFG, BIT0);
  for (i = 0; (i < 1000) && (R32 (PMU_BASE + G3D_PMU_STAT) & 1); i++) {
    gBS->Stall (10);
  }
  CLR32 (G3D_CMU + 0x600, BIT4);
  CLR32 (G3D_CMU_TOP + 0x100, BIT4);
  W32 (G3D_CMU_TOP + 0x104, 0x10000001);
  Log (L"GPU: switched off for Windows (STATUS %x after %d polls)\n", R32 (PMU_BASE + G3D_PMU_STAT), i);
}

// The display pipeline (DPU), after Jesvi-iOS's MiniIOMobileFramebuffer.cpp (same SoC, flips working there):
//   DECON_F 0x19050000: DATA_PATH_CONTROL_0 (+0x214) window w on = bit 4w; DATA_PATH_CONTROL_1 (+0x218) window
//   w's channel = bits 4w..4w+2; SHADOW_REG_UPDATE_REQ (+0x60) bit 31 global, bit w the window.
//   IDMA of channel c: 0x19090000 + 0x1000 * (c + 1) (the dpp node's first reg); BASE_Y8 +0x40, in use +0x840.
//   (0x19041000.. is the DPP colour pipe, not the DMA: the first dputest wrote there.)
//   The DMA registers read 0 to the non-secure side until the DPU's D-TZPC is restored: SMC 0x82000410
//   (1, 0x19010204, 2), pd-dpu's need_smc, as for the GPU.
#define DPU_DECON          0x19050000
#define DPU_DMA(c)         (0x19090000 + 0x1000 * ((c) + 1))
#define DPU_NEED_SMC       0x19010204

STATIC UINT32  mDpuWin = 0xFF, mDpuCh = 0xFF;

STATIC
VOID
DpuDump (
  IN BOOLEAN  Restore
  )
{
  UINTN   D = DPU_DECON;
  UINT32  w, n, P0, P1;
  UINT64  Ret;

  if (!MapIo (D, 0x2000, L"DECON0") || !MapIo (0x19090000, 0x8000, L"DPU DMA")) {
    return;
  }
  P0 = R32 (D + 0x214);
  P1 = R32 (D + 0x218);
  Log (L"DPU: DECON0 GLOBAL %08x SHADOW_REQ %08x TRIG %08x DATAPATH0 %08x DATAPATH1 %08x\n",
       R32 (D + 0x0), R32 (D + 0x60), R32 (D + 0x70), P0, P1);
  Log (L"DPU: IDMA0 as found: ENABLE %08x SRC_SIZE %08x BASE_Y8 %08x (in use %08x)\n",
       R32 (DPU_DMA (0) + 0x0), R32 (DPU_DMA (0) + 0x10), R32 (DPU_DMA (0) + 0x40), R32 (DPU_DMA (0) + 0x840));
  if (Restore) {
    Ret = R8sSmc (0x82000410ULL, 1, DPU_NEED_SMC, 2);
    Log (L"DPU: D-TZPC restore SMC answers %lx\n", Ret);
  }
  mDpuWin = mDpuCh = 0xFF;
  for (w = 0; w < 6; w++) {
    if (P0 & (1U << (4 * w))) {
      mDpuWin = w;
      mDpuCh  = (P1 >> (4 * w)) & 7;
    }
  }
  for (n = 0; n < 6; n++) {
    Log (L"DPU: IDMA%d ENABLE %08x IN_CON %08x SRC_SIZE %08x IMG_SIZE %08x BASE_Y8 %08x (in use %08x)%a\n", n,
         R32 (DPU_DMA (n) + 0x0), R32 (DPU_DMA (n) + 0x8), R32 (DPU_DMA (n) + 0x10), R32 (DPU_DMA (n) + 0x18),
         R32 (DPU_DMA (n) + 0x40), R32 (DPU_DMA (n) + 0x840), (n == mDpuCh) ? "  <- the panel's channel" : "");
  }
  Log (L"DPU: window %d on channel %d; the UEFI framebuffer (\"Display Reserved\") is at f1000000\n", mDpuWin, mDpuCh);
  {
    // The panel's real refresh: DECON FRAME_COUNT (+0x2A0) and TE_COUNT (+0x78) over 500 ms. The S20 FE mainline
    // port (bshbsh404, exynos990-dpu.c) found S-Boot leaves the panel at ~118-120 Hz in command mode.
    UINT32  F0 = MmioRead32 (D + 0x2A0), T0 = MmioRead32 (D + 0x78), F1, T1;
    gBS->Stall (500000);
    F1 = MmioRead32 (D + 0x2A0);
    T1 = MmioRead32 (D + 0x78);
    Log (L"DPU: panel refresh: %d frames/s (FRAME_COUNT %x -> %x), TE %d/s\n", (F1 - F0) * 2, F0, F1, (T1 - T0) * 2);
  }
}

// "dputest" (once): colour bars below 4 GB into the panel's channel's BASE_Y8, latched by a shadow update
// (global + the window) as Jesvi-iOS's flipNow() does; 4 s; then back to what it read before.
STATIC
VOID
DpuTest (
  VOID
  )
{
  UINTN                 D = DPU_DECON, Dma;
  EFI_PHYSICAL_ADDRESS  Buf = 0xFFFFFFFF;
  UINT32                *P, x, y, c, Old, Pages = EFI_SIZE_TO_PAGES (1080 * 2400 * 4), i;

  DpuDump (TRUE);
  if ((mDpuWin > 5) || (mDpuCh > 5)) {
    Log (L"dputest: no single window/channel found\n");
    return;
  }
  Dma = DPU_DMA (mDpuCh);
  Old = R32 (Dma + 0x40);
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Pages, &Buf))) {
    Log (L"dputest: no memory below 4 GB\n");
    return;
  }
  P = (UINT32 *)(UINTN)Buf;
  for (y = 0; y < 2400; y++) {
    c = (y < 800) ? 0xFFFF0000 : (y < 1600) ? 0xFF00FF00 : 0xFF0000FF;
    for (x = 0; x < 1080; x++) {
      P[y * 1080 + x] = ((x / 60 + y / 60) & 1) ? c : 0xFFFFFFFF;
    }
  }
  WriteBackDataCacheRange (P, 1080 * 2400 * 4);
  Log (L"dputest: colour bars at %lx, channel %d's BASE_Y8 was %08x\n", Buf, mDpuCh, Old);

  W32 (Dma + 0x40, (UINT32)Buf);
  W32 (D + 0x60, R32 (D + 0x60) | BIT31 | (1U << mDpuWin));
  for (i = 0; (i < 100) && (R32 (D + 0x60) & (BIT31 | (1U << mDpuWin))); i++) {
    gBS->Stall (1000);
  }
  Log (L"dputest: after %d ms: BASE_Y8 %08x, in use %08x, SHADOW_REQ %08x - colour bars on screen?\n",
       i, R32 (Dma + 0x40), R32 (Dma + 0x840), R32 (D + 0x60));
  gBS->Stall (4000000);

  W32 (Dma + 0x40, (Old != 0) ? Old : 0xF1000000);
  W32 (D + 0x60, R32 (D + 0x60) | BIT31 | (1U << mDpuWin));
  gBS->Stall (100000);
  Log (L"dputest: back: BASE_Y8 %08x in use %08x\n", R32 (Dma + 0x40), R32 (Dma + 0x840));
  gBS->FreePages (Buf, Pages);
}

// TRUE when the G3D domain is on, the GPU's registers are reachable and GPU_ID looks like a Mali.
//
// Clocks for Windows, as Jesvi-iOS's redwood_exynos_acpm.c sets them (ACPM DVFS channel, FREQ_REQ = domain, kHz;
// domains MIF 0, CL0 2 (A55), CL1 3 (A76), CL2 4 (M5), G3D 10). The bootloader leaves them low (Jesvi: the M5s at
// 266 MHz, the GPU at its boot clock) and Windows has no governor of its own here, so nothing raises them.
// Every boot: what each domain runs at (FREQ_GET, read only). "perf" (Probe-Wifi.ps1 -Perf): Jesvi's values that
// are not the tops -- memory 2028 MHz (its dvfs_mif), A55 1456 and A76 1794 (the first thermal step, its "mid"),
// GPU 572 (its frame floor; "gpuclk=" wins) -- in Jesvi's order. "perfm5": also the M5s at 1586 (mid), asked last as
// Jesvi does. Jesvi's warning: at the tops with no thermal control their phone reached 108 C and reset.
//
STATIC
VOID
ClockSetup (
  IN CONST CHAR8  *Mode
  )
{
  STATIC CONST struct { UINT32 Domain; CONST CHAR16 *Name; UINT32 Khz; } Set[] = {
    { 0, L"MIF (memory)", 2028000 }, { 2, L"CL0 (A55)", 1456000 }, { 3, L"CL1 (A76)", 1794000 },
    { 10, L"G3D (GPU)", 572000 }, { 4, L"CL2 (M5)", 1586000 },
  };
  UINT32      Cmd[4], i;
  EFI_STATUS  Status;
  BOOLEAN     Perf = AsciiStrStr (Mode, "perf") != NULL, Max = AsciiStrStr (Mode, "perfmax") != NULL;
  BOOLEAN     M5 = Max || (AsciiStrStr (Mode, "perfm5") != NULL);

  if (!AcpmOpenDvfs ()) {
    Log (L"clocks: no ACPM DVFS channel\n");
    return;
  }
  for (i = 0; i < ARRAY_SIZE (Set); i++) {
    Cmd[0] = Set[i].Domain; Cmd[1] = 0; Cmd[2] = 1 /* FREQ_GET */; Cmd[3] = 0;
    Status = AcpmDvfs (Cmd);
    Log (L"clocks: %s at boot: %d kHz (%r)\n", Set[i].Name, Cmd[1], Status);
  }
  if (!Perf) {
    return;
  }
  for (i = 0; i < ARRAY_SIZE (Set); i++) {
    if ((Set[i].Domain == 10) && (AsciiStrStr (Mode, "gpuclk=") != NULL)) {
      continue;                         // GpuOn asked for the clock given
    }
    if ((Set[i].Domain == 4) && !M5) {
      continue;
    }
    {
      // "perfmax": Jesvi-iOS's frame floor (gov_frame_khz: "the window server's frame is CPU work") for the big
      // cores, A76 2106 and M5 1898 (under the S20 FE mainline port's 2002 cap; no MINLOCK above 2106 needed).
      UINT32  Khz = Set[i].Khz;
      if (Max && (Set[i].Domain == 3)) {
        Khz = 2106000;
      } else if (Max && (Set[i].Domain == 4)) {
        Khz = 1898000;
      }
      Cmd[0] = Set[i].Domain; Cmd[1] = Khz; Cmd[2] = 0 /* FREQ_REQ */; Cmd[3] = 0;
    }
    Status = AcpmDvfs (Cmd);
    gBS->Stall (2000);
    Cmd[0] = Set[i].Domain; Cmd[1] = 0; Cmd[2] = 1; Cmd[3] = 0;
    (void)AcpmDvfs (Cmd);
    Log (L"clocks: %s asked (%r)%s\n", Set[i].Name, Status, (Max && ((Set[i].Domain == 3) || (Set[i].Domain == 4))) ? L" perfmax" : L"");
  }
  GpuClockLog ();
  if (mQuiet) {
    Print (L"clocks: performance set\n");
  }
}

STATIC
BOOLEAN
GpuOn (
  IN BOOLEAN  Ipc
  )
{
  UINT32      Cmd[4], i, Id, Khz;
  UINT64      Ret;
  EFI_STATUS  Status;

  if (!MapIo (PMU_BASE + PMU_ATOMIC_SET, 0x4000, L"PMU atomic set") || !MapIo (G3D_CMU_TOP, 0x1000, L"CMU_TOP") ||
      !MapIo (G3D_CMU, 0x4000, L"CMU_G3D") || !MapIo (G3D_GPU, 0x5000, L"Mali"))
  {
    return FALSE;
  }

  Log (L"GPU: EMBEDDED_G3D CONFIG %x STATUS %x OUT %x;  PLL_G3D CON0 %08x CON1 %08x;  G3D_USER mux %08x\n",
       R32 (PMU_BASE + G3D_PMU_CFG), R32 (PMU_BASE + G3D_PMU_STAT), R32 (PMU_BASE + G3D_PMU_OUT),
       R32 (G3D_CMU_TOP + 0x100), R32 (G3D_CMU_TOP + 0x104), R32 (G3D_CMU + 0x600));

  Log (L"GPU: options '%a'; G3D_BUS_USER %08x G3D_SWITCH_USER %08x; GPU gate %08x; TOP G3D_BUS gate %08x G3D_SWITCH gate %08x div %08x\n",
       mGpuMode, R32 (G3D_CMU + 0x610), R32 (G3D_CMU + 0x620), R32 (G3D_CMU + 0x2010),
       R32 (G3D_CMU_TOP + 0x2000), R32 (G3D_CMU_TOP + 0x2074), R32 (G3D_CMU_TOP + 0x1868));

  if (R32 (PMU_BASE + G3D_PMU_STAT) & 1) {
    Log (L"GPU: domain already on\n");
  } else {
    if (!GPU_OPT ("gpunoprep")) {
      W32 (G3D_CMU_TOP + 0x104, 0x30000003);                      // PLL_CON1_PLL_G3D
      SET32 (G3D_CMU_TOP + 0x100, BIT4);                          // PLL_CON0_PLL_G3D
      SET32 (G3D_CMU + 0x600, BIT4);                              // PLL_CON0_MUX_CLKCMU_EMBEDDED_G3D_USER
    }
    W32 (PMU_BASE + (G3D_PMU_OUT | PMU_ATOMIC_SET), 0x2);         // EMBEDDED_G3D_OUT |= 2
    gBS->Stall (0x118);
    SET32 (PMU_BASE + G3D_PMU_CFG, BIT0);                         // EMBEDDED_G3D_CONFIGURATION
    for (i = 0; (i < 1000) && !(R32 (PMU_BASE + G3D_PMU_STAT) & 1); i++) {
      gBS->Stall (10);
    }
    if (!(R32 (PMU_BASE + G3D_PMU_STAT) & 1)) {
      Log (L"GPU: domain does not come on (STATUS %x); switching it back off\n", R32 (PMU_BASE + G3D_PMU_STAT));
      CLR32 (PMU_BASE + G3D_PMU_CFG, BIT0);
      CLR32 (G3D_CMU + 0x600, BIT4);
      CLR32 (G3D_CMU_TOP + 0x100, BIT4);
      W32 (G3D_CMU_TOP + 0x104, 0x10000001);
      return FALSE;
    }
    Log (L"GPU: domain on after %d polls\n", i);
  }

  if (GPU_OPT ("gpubus")) {
    SET32 (G3D_CMU + 0x610, BIT4);                                // PLL_CON0_MUX_CLKCMU_G3D_BUS_USER
    SET32 (G3D_CMU + 0x620, BIT4);                                // PLL_CON0_MUX_CLKCMU_G3D_SWITCH_USER
    Log (L"GPU: bus muxes now %08x %08x\n", R32 (G3D_CMU + 0x610), R32 (G3D_CMU + 0x620));
  }
  if (GPU_OPT ("gpugates")) {
    // CLK_CON_GAT_*: bit 21 MANUAL, bit 20 CG_VALUE (on). CMU_G3D's gates 0x200c..0x2050.
    for (i = 0x200C; i <= 0x2050; i += 4) {
      SET32 (G3D_CMU + i, BIT21 | BIT20);
    }
    SET32 (G3D_CMU_TOP + 0x2000, BIT21 | BIT20);                  // CLKCMU_G3D_BUS
    SET32 (G3D_CMU_TOP + 0x2074, BIT21 | BIT20);                  // CLKCMU_G3D_SWITCH
    Log (L"GPU: gates forced on (GPU gate %08x)\n", R32 (G3D_CMU + 0x2010));
  }

  // DTZPC restore: without it the GPU's registers are secure-only and a read is an SError.
  Ret = R8sSmc (0x82000410ULL, 1, G3D_NEED_SMC, 2);
  Log (L"GPU: DTZPC restore SMC answers %lx\n", Ret);
  if ((UINT32)Ret != 0) {
    Log (L"GPU: refused - not touching the GPU's registers\n");
    return FALSE;
  }

  // Clock and voltage: ACPM DVFS.
  Khz = GPU_OPT ("gpulow") ? 156000 : GPU_OPT ("gpumid") ? 572000 : G3D_START_KHZ;
  {
    // "gpuclk=NNN" (Probe-Wifi.ps1 -GpuMhz): that many MHz, 100 to 900; ACPM picks the level and its voltage.
    CONST CHAR8  *C = AsciiStrStr (mGpuMode, "gpuclk=");
    if (C != NULL) {
      UINTN  Mhz = AsciiStrDecimalToUintn (C + 7);
      if ((Mhz >= 100) && (Mhz <= 900)) {
        Khz = (UINT32)Mhz * 1000;
      }
      Log (L"GPU: gpuclk=%d MHz asked: %d kHz\n", Mhz, Khz);
    }
  }
  if (GPU_OPT ("gpunodvfs")) {
    Log (L"GPU: gpunodvfs - no ACPM call\n");
  } else if (Ipc && AcpmOpenDvfs ()) {
    Cmd[0] = G3D_DVFS_IDX; Cmd[1] = 0; Cmd[2] = 1 /* FREQ_GET */; Cmd[3] = 0;
    Status = AcpmDvfs (Cmd);
    Log (L"GPU: ACPM FREQ_GET ... %r  %08x %d %x %x\n", Status, Cmd[0], Cmd[1], Cmd[2], Cmd[3]);
    Cmd[0] = G3D_DVFS_IDX; Cmd[1] = Khz; Cmd[2] = 0 /* FREQ_REQ */; Cmd[3] = 0;
    Status = AcpmDvfs (Cmd);
    Log (L"GPU: ACPM FREQ_REQ %d kHz ... %r  %08x %d %x %x\n", Khz, Status, Cmd[0], Cmd[1], Cmd[2], Cmd[3]);
    gBS->Stall (2000);
    Cmd[0] = G3D_DVFS_IDX; Cmd[1] = 0; Cmd[2] = 1; Cmd[3] = 0;
    Status = AcpmDvfs (Cmd);
    Log (L"GPU: ACPM FREQ_GET ... %r  %08x %d %x %x\n", Status, Cmd[0], Cmd[1], Cmd[2], Cmd[3]);
  } else {
    Log (L"GPU: no ACPM DVFS: clock left at the PLL's reset rate\n");
  }
  Log (L"GPU: PLL_G3D CON0 %08x CON1 %08x\n", R32 (G3D_CMU_TOP + 0x100), R32 (G3D_CMU_TOP + 0x104));
  GpuClockLog ();

  if (GPU_OPT ("gpus2mpu")) {
    UINT64  Fid = GPU_OPT ("gpus2mpuw") ? HVC_S2MPU_GRANT : (HVC_S2MPU_GRANT - 1);
    UINT64  Probe;
    for (i = 30; i <= 33; i++) {
      // One granule first: if the hypervisor refuses this instance, skip the rest of it.
      Probe = R8sHvc (Fid, i, 0x80000000ULL, S2MPU_GRANULE, S2MPU_RW);
      Log (L"GPU: S2MPU g3d%d (index %d) HVC %lx: first granule answers %lx\n", i - 30, i, Fid, Probe);
      if (Probe == 0) {
        S2mpuGrantRamFid (Fid, i, L"GPU");
      }
    }
  }

  Id = R32 (G3D_GPU);
  GpuDump ();
  // The model is arch major (31:28) + product major (19:16) only (kbase GPU_ID2_PRODUCT_MODEL):
  // this phone reads 0x90800011 (arch rev 8, r0p1).
  if (((Id >> 16) & 0xF00F) != 0x9000) {
    Log (L"GPU: GPU_ID %08x is not a Mali-G77 (expected 9xx0xxxx)\n", Id);
    return FALSE;
  }
  Log (L"GPU: Mali-G77 r%dp%d ready for Windows\n", (Id >> 12) & 0xF, (Id >> 4) & 0xFF);
  return TRUE;
}

// ---------------------------------------------------------------- cameras (first step: can we talk to them?)

//
// "camtest": power each camera like Samsung's sensor-module power_seq (scenario_normal_on, live DT), give it
// its master clock, take it out of reset and read its ID registers over I2C (bit-banged on the HSI2C pins).
// Nothing is streamed: this only shows whether the sensors answer. Rails, GPIOs and clocks from the live DT
// and Samsung's kernel (s2mps19_regulator.c, pinctrl-exynos-arm64.c exynos9830 banks, cmucal-sfr.c CIS_CLKn).
//   2LD (main, 12 MP)   I2C ch2 hsi2c@10580000 gpp0-6/7  0x10, MCLK 0 gpc0-0, reset gpm22
//   IMX616 (front)      I2C ch1 hsi2c@10560000 gpp0-2/3  0x1A, MCLK 1 gpc0-1, reset gpm11
//   HI847 (tele)        I2C ch0 hsi2c@10550000 gpp0-0/1  0x21, MCLK 2 gpc0-2, reset gpm32
//   3L6 (ultra-wide)    I2C ch5 hsi2c@15D70000 gpm14/15  0x2D, MCLK 3 gpc0-3, reset gpm33
// Variants (extra words): cam0..cam3 one sensor only; camnomclk; camvset (set an LDO's voltage when it is not
// what the DT says - otherwise that rail is left off); camslow (20 us I2C bit time); camkeep (leave them on);
// camscan (also list every address that answers on that bus).
//
#define CAM_ALIVE        0x15850000      // gpa1 +0x20
#define CAM_CMGP         0x15C30000      // gpm<n>: 1-pin banks, gpm11 +0x160 ... gpm33 +0x420
#define CAM_PERIC0       0x10430000      // gpp0 +0x00, gpp2 +0x40
#define CAM_PERIC1       0x10730000      // gpp5 +0x00, gpc0 +0xA0, gpg1 +0xC0
#define CAM_CMU_TOP      0x1A330000      // CIS_CLKn: mux +0x1018+4n, div +0x1814+4n, gate +0x201C+4n
#define CAM_GPM(n)       (CAM_CMGP + 0x20 * (n))
#define CAM_OPT(w)       (AsciiStrStr (mCamMode, (w)) != NULL)

STATIC CONST CHAR8  *mCamMode = "";

typedef struct { UINT8 Reg; UINT8 Sel; CONST CHAR16 *Name; } CAM_LDO;     // S2MPS19 LDOxM: CTRL reg, VSEL for the DT voltage
typedef struct { UINTN Bank; UINT8 Pin; } CAM_PIN;
typedef struct {
  CONST CHAR16  *Name;
  UINT8         Addr, Mclk;
  CAM_PIN       Scl, Sda, Reset;
  CAM_PIN       LdoEn[2];         // GPIO-enabled external LDOs (Bank 0 = none)
  CAM_LDO       Ldo[4];           // PMIC rails besides VDDIO (Reg 0 = none)
  UINT16        IdReg;            // the register with the model number
} CAM_SENSOR;

// LDO17M VDDIO_1.8V_CAM (group 1: 0.7 V + 25 mV -> 0x2C) is shared by all four.
STATIC CONST CAM_LDO  mCamVddio = { 0x56, 0x2C, L"LDO17M VDDIO_1.8V_CAM" };

STATIC CONST CAM_SENSOR  mCams[4] = {
  { L"S5K2LD (main)", 0x10, 0, { CAM_PERIC0, 6 }, { CAM_PERIC0, 7 }, { CAM_GPM (22), 0 },
    { { CAM_GPM (27), 0 }, { CAM_PERIC0 + 0x40, 6 } },
    { { 0x5C, 0x1C, L"LDO23M VDDPHY_1.05V_CAM" }, { 0x59, 0x28, L"LDO20M VDD_VM_2.8V_OIS" }, { 0x58, 0x2C, L"LDO19M VDDD_1.8V_OIS" }, { 0 } },
    0x0000 },
  { L"IMX616 (front)", 0x1A, 1, { CAM_PERIC0, 2 }, { CAM_PERIC0, 3 }, { CAM_GPM (11), 0 },
    { { CAM_ALIVE + 0x20, 4 }, { 0, 0 } },
    { { 0x57, 0x1C, L"LDO18M VDDD_1.05V_VT" }, { 0 }, { 0 }, { 0 } },
    0x0016 },
  { L"HI847 (telephoto)", 0x21, 2, { CAM_PERIC0, 0 }, { CAM_PERIC0, 1 }, { CAM_GPM (32), 0 },
    { { CAM_PERIC1 + 0xC0, 2 }, { CAM_PERIC0 + 0x40, 6 } },
    { { 0x59, 0x28, L"LDO20M VDD_VM_2.8V_OIS" }, { 0x58, 0x2C, L"LDO19M VDDD_1.8V_OIS" }, { 0 }, { 0 } },
    0x0716 },
  { L"S5K3L6 (ultra-wide)", 0x2D, 3, { CAM_GPM (14), 0 }, { CAM_GPM (15), 0 }, { CAM_GPM (33), 0 },
    { { CAM_PERIC1 + 0x00, 2 }, { 0, 0 } },
    { { 0x4D, 0x1E, L"LDO8M VDDD_1.05V_WIDESUB" }, { 0 }, { 0 }, { 0 } },
    0x0000 },
};

// S2MPS19 LDO on (enable bits 7:6 = 11). Only when its voltage is the DT's, unless camvset.
STATIC
BOOLEAN
CamLdo (
  IN CONST CAM_LDO  *L,
  IN BOOLEAN        On
  )
{
  UINT8  V = 0, N;

  mPmicChannel = S2MPS19_SPEEDY;
  if (EFI_ERROR (PmicRead (S2MPS19_PMIC, L->Reg, &V))) {
    Log (L"  %s: no PMIC answer\n", L->Name);
    return FALSE;
  }
  if (!On) {
    PmicWrite (S2MPS19_PMIC, L->Reg, (UINT8)(V & 0x3F));
    return TRUE;
  }
  if ((V & 0x3F) != L->Sel) {
    if (!CAM_OPT ("camvset")) {
      Log (L"  %s: CTRL %02x, voltage code %02x is not the DT's %02x - left alone (camvset sets it)\n", L->Name, V, V & 0x3F, L->Sel);
      return FALSE;
    }
    V = (UINT8)((V & 0xC0) | L->Sel);
  }
  N = (UINT8)(V | 0xC0);
  PmicWrite (S2MPS19_PMIC, L->Reg, N);
  PmicRead (S2MPS19_PMIC, L->Reg, &N);
  Log (L"  %s: CTRL %02x -> %02x\n", L->Name, V, N);
  return (N & 0xC0) == 0xC0;
}

STATIC BOOLEAN CamRead16 (UINT8 Addr, UINT16 Reg, UINT16 *Val)
{
  BOOLEAN  Ok;
  UINT8    Hi, Lo;

  I2cStart ();
  Ok = I2cByte ((UINT8)(Addr << 1)) && I2cByte ((UINT8)(Reg >> 8)) && I2cByte ((UINT8)Reg);
  if (Ok) {
    I2cStart ();
    Ok = I2cByte ((UINT8)((Addr << 1) | 1));
    if (Ok) {
      Hi = I2cRead (FALSE);
      Lo = I2cRead (TRUE);
      *Val = (UINT16)((Hi << 8) | Lo);
    }
  }
  I2cStop ();
  return Ok;
}

STATIC
VOID
CamMclk (
  IN UINT8    Ch,
  IN BOOLEAN  On
  )
{
  if (On) {
    W32 (CAM_CMU_TOP + 0x1018 + 4 * Ch, R32 (CAM_CMU_TOP + 0x1018 + 4 * Ch) & ~1U);           // mux: OSCCLK 26 MHz
    W32 (CAM_CMU_TOP + 0x1814 + 4 * Ch, R32 (CAM_CMU_TOP + 0x1814 + 4 * Ch) & ~0x1FU);        // divide by 1
    SET32 (CAM_CMU_TOP + 0x201C + 4 * Ch, BIT21 | BIT20);                                      // gate on (manual)
    GpioFunc (CAM_PERIC1 + 0xA0, Ch, 2);                                                       // gpc0-n: CIS_CLKn
  } else {
    GpioFunc (CAM_PERIC1 + 0xA0, Ch, 0);
    CLR32 (CAM_CMU_TOP + 0x201C + 4 * Ch, BIT21 | BIT20);
  }
}

//
// Camera stage 2 ("camframe" with "camtest cam0"): one RAW10 frame from the main S5K2LD, saved to \r8s-cam0.raw.
// Jesvi-iOS's rear-main recipe for the S20's S5K2LD (redwood_camera_s20.c: cam_s20_identify's stream part,
// cam_s20_cphy_2ld_config, the one-frame test on WDMA2), which Samsung's S20 FE device tree matches register for
// register (exynos990-r8s_camera.dtsi: rear main on CSIS0, C-PHY, DMA2 0x170C3000, mux 0x1702041C). The sensor reads
// revision 0xA301 here (2026-12-27), Jesvi's: Samsung's Global_A3, then the 2016x1512 30 fps mode (R8sCam2ld.h).
// Frame: 2016x1512 RAW10 packed (four pixels in five bytes), lines 2528 bytes apart; the rest of the buffer 0xA5.
//
#include "R8sCam2ld.h"
#include "R8sCamImx616.h"

#define CF_PMU       0x15860000
#define CF_CMU_TOP   0x1A330000
#define CF_CMU_CSIS  0x17000000
#define CF_BIAS      0x170D1000
#define CF_SYSREG    0x17020500
#define CF_DMA       0x170C0000
#define CF_GUARD     16384

STATIC BOOLEAN
CamW16 (UINT8 Addr, UINT16 Reg, UINT16 Val)
{
  BOOLEAN  Ok;
  I2cStart ();
  Ok = I2cByte ((UINT8)(Addr << 1)) && I2cByte ((UINT8)(Reg >> 8)) && I2cByte ((UINT8)Reg) &&
       I2cByte ((UINT8)(Val >> 8)) && I2cByte ((UINT8)Val);
  I2cStop ();
  return Ok;
}

// Samsung's table walk (is-cis.c / Jesvi's cam_3j1_apply): a burst is one transfer of up to 200 words to its address.
STATIC BOOLEAN
CamApply (UINT8 Addr, CONST UINT16 *T, UINTN Pairs)
{
  UINTN    i = 0, n;
  UINT16   BurstReg;
  BOOLEAN  Ok;

  while (i < Pairs) {
    UINT16  Reg = T[2 * i], Val = T[2 * i + 1];
    if (Reg == 0xFFF1) {
      BurstReg = Val;
      i++;
      while ((i < Pairs) && (T[2 * i] == 0xFFF2)) {
        I2cStart ();
        Ok = I2cByte ((UINT8)(Addr << 1)) && I2cByte ((UINT8)(BurstReg >> 8)) && I2cByte ((UINT8)BurstReg);
        for (n = 0; Ok && (n < 200) && (i < Pairs) && (T[2 * i] == 0xFFF2); n++, i++) {
          Ok = I2cByte ((UINT8)(T[2 * i + 1] >> 8)) && I2cByte ((UINT8)T[2 * i + 1]);
        }
        I2cStop ();
        if (!Ok) {
          Log (L"  table: burst to %04x refused at pair %d\n", BurstReg, i);
          return FALSE;
        }
      }
    } else if (Reg == 0xFFF3) {
      gBS->Stall (Val);
      i++;
    } else {
      if (!CamW16 (Addr, Reg, Val)) {
        Log (L"  table: write %04x=%04x refused at pair %d\n", Reg, Val, i);
        return FALSE;
      }
      i++;
    }
  }
  return TRUE;
}

STATIC BOOLEAN
CfWait (UINTN Reg, UINT32 Mask, UINT32 Want, UINTN Us)
{
  for ( ; Us > 0; Us -= 10) {
    if ((R32 (Reg) & Mask) == Want) {
      return TRUE;
    }
    gBS->Stall (10);
    if (Us < 10) break;
  }
  return (R32 (Reg) & Mask) == Want;
}

// S2MPS22 (sub PMIC, ACPM channel 1) LDO5S CTRL 0x2E = 0xCC and LDO6S CTRL 0x2F = 0xEC (s2mps22-regulator.h: LDO5S group 3,
// 700 mV + 12.5 mV x 12 = 850 mV; LDO6S group 2, 700 mV + 25 mV x 44 = 1800 mV). Only those exact values are written.
STATIC
BOOLEAN
CamMipiRails (
  VOID
  )
{
  STATIC CONST UINT8  Reg[2] = { 0x2E, 0x2F }, Want[2] = { 0xCC, 0xEC };
  STATIC CONST CHAR16 *CONST  Name[2] = { L"LDO5S VDD_MIPI_CSI_0P85_AP", L"LDO6S VDD_MIPI_CSI_1P8_AP" };
  UINT8               V, N;
  UINTN               i;
  BOOLEAN             Ok = TRUE;

  mPmicChannel = 1;
  for (i = 0; i < 2; i++) {
    V = 0;
    if (EFI_ERROR (PmicRead (1, Reg[i], &V))) {
      Log (L"  %s: no PMIC answer\n", Name[i]);
      Ok = FALSE;
      continue;
    }
    N = V;
    if (V != Want[i]) {
      PmicWrite (1, Reg[i], Want[i]);
      gBS->Stall (2000);
      PmicRead (1, Reg[i], &N);
    }
    Log (L"  %s: CTRL %02x -> %02x\n", Name[i], V, N);
    if (N != Want[i]) {
      Ok = FALSE;
    }
  }
  mPmicChannel = S2MPS19_SPEEDY;
  if (Ok) {
    gBS->Stall (1000);
  }
  return Ok;
}

//
// Camera stage 2 ("camframe"): a clean, exposed RAW10 frame from the main S5K2LD (\r8s-cam0.raw) and the front IMX616
// (\r8s-cam1.raw). Up to CF_TRIES captures each: the receiver is set up again every time (rotating the PHY settle),
// a capture where one lane/trio delivered nothing (2 of every 6 bytes 0 on the rear, run 3) is thrown away, and the
// exposure is corrected from the previous capture's brightness (a simple auto-exposure).
// Rear: Jesvi-iOS's S20 recipe (CSIS0, C-PHY 3 trios, WDMA2, mux 0x1702041C = 0), which the r8s DT matches.
// Front: the r8s DT's is_sensor1 (CSIS1, D-PHY 4 lanes) on WDMA2 (mux 0x1702041C = 1: run 7's clean frame; the DT's
// WDMA1 gave DMA FIFO full in run 6 and is only the fallback), lines 4080 bytes apart, with Jesvi-iOS's
// front receiver recipe (cam_s20_dphy_3j1_config, CSIS1 PHY 0x170D2B00, ISPPRE sysreg bit 3), and Samsung's IMX616
// mode H (3264x2448 30 fps, 2054 Mbps; skew delay 2 for 2000-3000 Mbps per __set_phy_cfg_0503_0000_dcphy()).
//
#define CF_TRIES     5

typedef struct {
  CONST CHAR16  *Name, *File;
  UINTN         Csis, Phy, Vc, Route;     // Vc: the WDMA's VC0 registers (its common block is Vc + 0x400)
  UINT32        RouteVal, Qch, SysBit;
  BOOLEAN       Cphy;
  UINT32        Lanes, Cmn, W, H, Stride;
  UINT8         Settle[CF_TRIES];
  UINT32        Skew;
  UINT32        LinesMax, Lines0, Gain0, GainMax;    // gain in 1/16 (16 = 1x)
} CAM_FRAME;

STATIC CONST CAM_FRAME  mCfRear = {
  L"S5K2LD (main)", L"\\r8s-cam0.raw", 0x17030000, 0x170D1300, 0x170C3000, 0x1702041C, 0, 0x3060, BIT0,
  TRUE, 3, BIT21 | (3U << 10) | (2U << 8), 2016, 1512, 2528, { 7, 7, 8, 6, 7 }, 0,
  22400, 16384, 64, 256
};
STATIC CONST CAM_FRAME  mCfFront = {
  L"IMX616 (front)", L"\\r8s-cam1.raw", 0x17040000, 0x170D2B00, 0x170C3000, 0x1702041C, 1, 0x3064, BIT3,
  FALSE, 4, (2U << 13) | (2U << 10) | (3U << 8), 3264, 2448, 4080, { 10, 10, 9, 11, 10 }, 2,
  2490, 2400, 64, 256
};

STATIC BOOLEAN
CamW8 (UINT8 Addr, UINT16 Reg, UINT8 Val)
{
  BOOLEAN  Ok;
  I2cStart ();
  Ok = I2cByte ((UINT8)(Addr << 1)) && I2cByte ((UINT8)(Reg >> 8)) && I2cByte ((UINT8)Reg) && I2cByte (Val);
  I2cStop ();
  return Ok;
}

STATIC BOOLEAN
CamApply8 (UINT8 Addr, CONST UINT16 *T, UINTN Pairs)
{
  UINTN  i;
  for (i = 0; i < Pairs; i++) {
    if (!CamW8 (Addr, T[2 * i], (UINT8)T[2 * i + 1])) {
      Log (L"  table: write %04x=%02x refused at pair %d\n", T[2 * i], T[2 * i + 1], i);
      return FALSE;
    }
  }
  return TRUE;
}

// The sensors: tables, exposure (lines, gain/16) and stream on/off.
STATIC BOOLEAN
CfSensorInit (CONST CAM_FRAME *F, UINT8 Addr)
{
  if (F->Cphy) {
    return CamApply (Addr, m2ldGlobalA3, ARRAY_SIZE (m2ldGlobalA3) / 2) &&
           CamApply (Addr, m2ld2016x1512, ARRAY_SIZE (m2ld2016x1512) / 2);
  }
  return CamApply8 (Addr, mImx616Global, ARRAY_SIZE (mImx616Global) / 2) &&
         CamApply8 (Addr, mImx616Bin3264, ARRAY_SIZE (mImx616Bin3264) / 2);
}

STATIC VOID
CfExposure (CONST CAM_FRAME *F, UINT8 Addr, UINT32 Lines, UINT32 Gain)
{
  if (F->Cphy) {                    // S5K2LD: 0x0204 0x20 = 1x; frame length 22564 lines
    CamW16 (Addr, 0xFCFC, 0x4000);
    CamW16 (Addr, 0x0340, 22564);
    CamW16 (Addr, 0x0202, (UINT16)Lines);
    CamW16 (Addr, 0x0204, (UINT16)(Gain * 2));
  } else {                          // IMX616: gain = 1024 / (1024 - code); frame length 2518 lines
    UINT32  Code = 1024 - (1024 * 16) / Gain;
    CamW8 (Addr, 0x0104, 1);
    CamW8 (Addr, 0x0202, (UINT8)(Lines >> 8)); CamW8 (Addr, 0x0203, (UINT8)Lines);
    CamW8 (Addr, 0x0204, (UINT8)(Code >> 8));  CamW8 (Addr, 0x0205, (UINT8)Code);
    CamW8 (Addr, 0x0104, 0);
  }
}

STATIC BOOLEAN
CfStream (CONST CAM_FRAME *F, UINT8 Addr, BOOLEAN On)
{
  if (F->Cphy) {
    if (On) {
      CamW16 (Addr, 0x0BCC, 0x0100);
    }
    return CamW16 (Addr, 0x0100, On ? 0x0100 : 0x0000);
  }
  return CamW8 (Addr, 0x0100, On ? 1 : 0);
}

// The receiver: CSIS reset, the PHY (held in its ISPPRE reset while set up), then the CSIS for VC0 RAW10 W x H.
STATIC VOID
CfRxSetup (CONST CAM_FRAME *F, UINT32 Csi4, UINT32 Csi8, UINT32 Csi704, UINT32 Csi600, UINT32 Csi690, UINT32 Sys, UINT8 Settle)
{
  UINTN  k, b, P = F->Phy, C = F->Csis;

  W32 (C + 4, R32 (C + 4) & ~1U);
  W32 (C + 4, R32 (C + 4) | BIT1);
  CfWait (C + 4, BIT1, 0, 100);
  W32 (CF_SYSREG, Sys & ~F->SysBit);
  if (!F->Cphy) {
    W32 (P, 0);
  }
  for (k = 0; k < F->Lanes; k++) {
    W32 (P + 0x100 + 0x100 * k, 0);
  }
  gBS->Stall (200);
  W32 (CF_BIAS + 0x00, 0x10);
  W32 (CF_BIAS + 0x04, 0x110);
  W32 (CF_BIAS + 0x08, 0x3223);
  if (F->Cphy) {
    W32 (CF_BIAS + 0x10, 0x40);
    for (k = 0; k < F->Lanes; k++) {
      b = P + 0x100 + 0x100 * k;
      W32 (b + 0x04, 0x1450); W32 (b + 0x08, 0x9);    W32 (b + 0x0C, 0x82C8); W32 (b + 0x10, 0x1);
      W32 (b + 0x14, 0x8680); W32 (b + 0x18, 0x4000); W32 (b + 0x1C, 0x200);  W32 (b + 0x20, 0x638);
      W32 (b + 0x24, 0x40);
      W32 (b + 0x30, (R32 (b + 0x30) & ~0x1FFU) | Settle);
      W32 (b + 0x34, 0x32);
      W32 (b + 0x40, R32 (b + 0x40) & ~1U);
      W32 (b + 0x64, 0x1503); W32 (b + 0x68, 0x33);
      W32 (b, 1);
    }
  } else {
    // D-PHY clock lane, then the data lanes (Samsung's skew update lands on the previous lane, as Jesvi keeps it).
    W32 (P + 0x04, 0x1450); W32 (P + 0x08, 0x8); W32 (P + 0x10, 0x2); W32 (P + 0x14, 0x8680);
    W32 (P + 0x18, 0x4000); W32 (P + 0x30, 0x301);
    W32 (P, 1);
    for (k = 0; k < F->Lanes; k++) {
      b = P + 0x100 + 0x100 * k;
      W32 (b + 0x04, 0x1450);
      W32 (b + 0x10, 0x2);
      W32 (P + 0x100 * k + 0x10, (R32 (P + 0x100 * k + 0x10) & ~(3U << 8)) | (F->Skew << 8));
      W32 (b + 0x14, 0x8680);
      W32 (b + 0x18, 0x4000);
      W32 (b + 0x30, (R32 (b + 0x30) & ~0x1FFU) | Settle);     // settle, settle_clk_sel 0 (>= 1500 Mbps)
      W32 (b + 0x34, 3);
      W32 (b + 0x40, R32 (b + 0x40) | 1);                      // skew calibration on (>= 1500 Mbps)
      W32 (b + 0x50, 0x81A);
      W32 (b, 1);
    }
  }
  gBS->Stall (200);
  W32 (CF_SYSREG, Sys | F->SysBit);
  W32 (C + 4, (Csi4 & ~((7U << 13) | (3U << 10) | (3U << 8) | BIT21 | 3U)) | F->Cmn);
  W32 (C + 8, Csi8 | BIT4);
  W32 (C + 0x704, (Csi704 & ~0x1FU) | (0xFU << 1));
  W32 (C + 0x40, (0x2BU << 2) | (2U << 12));
  W32 (C + 0x44, (F->H << 16) | F->W);
  W32 (C + 0x600, F->Cphy ? (Csi600 | BIT31) : (Csi600 & ~BIT31));      // LRTE EPD_EN: the 2LD's DT lrte 1 only
  W32 (C + 0x690, Csi690 | BIT23);
  W32 (C + 0x0C, 0xF);
  W32 (C + 0x704, R32 (C + 0x704) | 1);
  W32 (C + 0x10, 0x00FFF07F);
  W32 (C + 0x18, 0x7F);
  W32 (C + 4, R32 (C + 4) | 1);
  gBS->Stall (2000);
}

// The WDMA (Jesvi's one-frame test): CSIS -> WDMA, RAW10 packed (format 7), all 32 slots at the frame.
STATIC VOID
CfDmaArm (CONST CAM_FRAME *F, UINT32 Frame)
{
  UINTN  i, V = F->Vc, M = F->Vc + 0x400;

  W32 (F->Route, F->RouteVal);
  W32 (CF_DMA + 8, R32 (CF_DMA + 8) | 2);
  W32 (M + 0x14, R32 (M + 0x14) & ~1U);
  W32 (M + 0x08, R32 (M + 0x08));                   // old sources (write 1 to clear)
  W32 (M + 0x00, R32 (M + 0x00) & ~1U);
  W32 (M + 0x1C, R32 (M + 0x1C) & ~3U);
  W32 (M + 0x04, 0x01111110);
  W32 (V + 4, (R32 (V + 4) & ~0x7FU) | 7);
  W32 (V + 8, 0);
  W32 (V + 12, 0);
  W32 (V + 0xA4, F->W);
  for (i = 0; i < 32; i++) {
    W32 (V + 0x10 + 4 * i, Frame);
  }
  W32 (V + 0xB0, 0xFFFFFFFF);
  W32 (CF_DMA + 0x24, 0x00804640);
  W32 (CF_DMA + 0x28, (F->H << 16) | F->W);
  W32 (CF_DMA + 0x20, 0x400FFFFF);
  W32 (V + 0, 3);
  MemoryFence ();
}

STATIC BOOLEAN
CfDmaStop (CONST CAM_FRAME *F)
{
  UINTN  i, V = F->Vc, M = F->Vc + 0x400;

  W32 (CF_DMA + 0x20, R32 (CF_DMA + 0x20) & ~BIT31);
  W32 (V + 0, 0);
  W32 (M + 0x14, R32 (M + 0x14) | 1);
  for (i = 0; i < 100; i++) {
    if ((R32 (M + 8) & BIT16) && !(R32 (V + 0x90) & 1)) {
      W32 (M + 0x14, R32 (M + 0x14) & ~1U);
      return TRUE;
    }
    gBS->Stall (1000);
  }
  return FALSE;
}

// What a capture holds: bytes written, the share of 0 bytes per lane/trio (MSB bytes only), mean and 99th
// percentile above black (64), on a 10-bit scale.
STATIC VOID
CfLook (CONST CAM_FRAME *F, UINT8 *P, UINT32 *Changed, UINT32 *WorstLane, UINT32 *Mean, UINT32 *P99)
{
  UINT32  Zero[4] = { 0 }, Tot[4] = { 0 }, Hist[256] = { 0 }, y, x, l, n = 0, c = 0;
  UINT64  Sum = 0;
  UINT32  RowBytes = F->W * 5 / 4;

  InvalidateDataCacheRange (P, F->Stride * F->H);
  for (x = 0; x < F->Stride * F->H; x += 7) {
    c += (P[x] != 0xA5);
  }
  *Changed = c * 7;
  for (y = 8; y < F->H; y += 8) {
    UINT8  *R = P + y * F->Stride;
    for (x = 0; x < RowBytes; x++) {
      if ((x % 5) == 4) {
        continue;                                    // the low bits of four pixels
      }
      l = F->Cphy ? (x / 2) % 3 : x % 4;
      Tot[l]++;
      Zero[l] += (R[x] == 0);
      Hist[R[x]]++;
      Sum += R[x];
      n++;
    }
  }
  *WorstLane = 0;
  for (l = 0; l < F->Lanes; l++) {
    if (Tot[l] != 0) {
      *WorstLane = MAX (*WorstLane, Zero[l] * 100 / Tot[l]);
    }
  }
  *Mean = (n != 0) ? (UINT32)((Sum * 4) / n) : 0;
  *Mean = (*Mean > 64) ? (*Mean - 64) : 0;
  for (x = 0, c = 0; x < 256; x++) {
    c += Hist[x];
    if (c >= n - n / 100) {
      break;
    }
  }
  *P99 = (x * 4 > 64) ? (x * 4 - 64) : 0;
}

// The main camera's autofocus actuator: AK7377 (r8s DT is-actuator@0C "wide AF", product id at 0xF3 = 0x0E/0x13/0x00)
// on its own I2C bus, hsi2c24 = gpp8-0 (SCL) / gpp8-1 (SDA), powered by the main camera's AF LDO (gpp2-6) and
// VDD_VM_2.8V_OIS, which the camera test already switched on. Samsung's is-actuator-ak737x.c: CONT1 0x02 = 0x40
// standby, 0x00 active, 0x20 sleep; position 9 bits: 0x00 = pos >> 1, 0x01 = (pos & 1) << 7.
#define AF_BANK  (CAM_PERIC1 + 0x60)
#define AF_ADDR  0x0C

STATIC UINTN    mAfSaveBank;
STATIC UINT32   mAfSaveScl, mAfSaveSda;

STATIC VOID
AfBus (BOOLEAN On)
{
  if (On) {
    mAfSaveBank = mI2cBank; mAfSaveScl = mI2cScl; mAfSaveSda = mI2cSda;
    mI2cBank = AF_BANK; mI2cScl = 0; mI2cSda = 1;
    I2cLine (mI2cScl, TRUE);
    I2cLine (mI2cSda, TRUE);
  } else {
    mI2cBank = mAfSaveBank; mI2cScl = mAfSaveScl; mI2cSda = mAfSaveSda;
  }
}

STATIC BOOLEAN
AfW (UINT8 Reg, UINT8 Val)
{
  BOOLEAN  Ok;
  I2cStart ();
  Ok = I2cByte (AF_ADDR << 1) && I2cByte (Reg) && I2cByte (Val);
  I2cStop ();
  return Ok;
}

STATIC BOOLEAN
AfR (UINT8 Reg, UINT8 *Val)
{
  BOOLEAN  Ok;
  I2cStart ();
  Ok = I2cByte (AF_ADDR << 1) && I2cByte (Reg);
  if (Ok) {
    I2cStart ();
    Ok = I2cByte ((AF_ADDR << 1) | 1);
    if (Ok) {
      *Val = I2cRead (TRUE);
    }
  }
  I2cStop ();
  return Ok;
}

STATIC BOOLEAN
CamAfInit (VOID)
{
  UINT8    Id = 0xFF;
  BOOLEAN  Ok;

  AfBus (TRUE);
  Log (L"  AF bus gpp8: SCL %d SDA %d\n", (R32 (mI2cBank + 4) >> mI2cScl) & 1, (R32 (mI2cBank + 4) >> mI2cSda) & 1);
  Ok = AfW (0x02, 0x40);                             // standby
  gBS->Stall (2000);
  Ok = Ok && AfR (0xF3, &Id);
  Log (L"  AF actuator AK737x at 0x0C: %a, product id %02x\n", Ok ? "answers" : "SILENT", Id);
  if (Ok) {
    Ok = AfW (0x00, 250 >> 1) && AfW (0x01, (250 & 1) << 7) && AfW (0x02, 0x00);    // Samsung's first position, active
    gBS->Stall (20000);
  }
  AfBus (FALSE);
  return Ok;
}

STATIC VOID
CamAfMove (UINT32 Pos)
{
  AfBus (TRUE);
  AfW (0x00, (UINT8)((Pos & 0x1FF) >> 1));
  AfW (0x01, (UINT8)((Pos & 1) << 7));
  AfBus (FALSE);
  gBS->Stall (30000);                                // let the lens settle
}

STATIC VOID
CamAfOff (VOID)
{
  // Samsung's soft landing (vendor_soft_landing_list 80, 30 ms, 8, 30 ms), then sleep
  CamAfMove (80);
  CamAfMove (8);
  AfBus (TRUE);
  AfW (0x02, 0x20);
  AfBus (FALSE);
}

// Sharpness: the centre half of the picture, every 4th line, the difference between same-colour pixels two apart
// (8-bit tops of the RAW10 pixels), divided by the brightness so exposure does not count.
STATIC UINT32
CfSharp (CONST CAM_FRAME *F, CONST UINT8 *P)
{
  UINT64  Sum = 0, Lev = 0;
  UINT32  y, g, G0 = F->W / 16, G1 = F->W / 4 - F->W / 16;
  for (y = F->H / 4; y < F->H * 3 / 4; y += 4) {
    CONST UINT8  *R = P + y * F->Stride;
    for (g = G0; g < G1; g++) {
      CONST UINT8  *B = R + g * 5;
      Sum += (B[0] > B[2] ? B[0] - B[2] : B[2] - B[0]) + (B[1] > B[3] ? B[1] - B[3] : B[3] - B[1]);
      Lev += B[0] + B[1] + B[2] + B[3];
    }
  }
  return (UINT32)((Sum * 100000) / (Lev + 1));
}

typedef struct {
  CONST CAM_FRAME  *F;
  CAM_FRAME        G;
  UINT8            Addr, *P;
  UINTN            Size, Total;
  UINT32           Csi4, Csi8, Csi704, Csi600, Csi690, Sys;
  UINT32           Changed, Worst, Mean, P99, Sharp;
  BOOLEAN          Clean;
} CF_CTX;

// One capture: exposure, receiver, link check, DMA armed between frames, one frame, look at it.
// 0 = captured (X->Clean says whether usable), 1 = no link, 2 = the DMA did not stop (its buffer must stay).
STATIC UINTN
CfShot (CF_CTX *X, UINT32 Try, UINT8 Settle, UINT32 Lines, UINT32 Gain)
{
  CONST CAM_FRAME  *F = X->F;
  UINT8            *P = X->P;
  UINT32           Fc0, Fc1, PhyOr = 0, PhyAnd = 0xFFFFFFFF, Irq = 0, CsiIrq = 0, CsiErr = 0, DmaErr = 0, Fro = 0, Ms = 0, GuardBad;
  UINTN            i;

  SetMem (P - CF_GUARD, X->Total, 0xA5);
  WriteBackInvalidateDataCacheRange (P - CF_GUARD, X->Total);
  CfExposure (F, X->Addr, Lines, Gain);
  CfRxSetup (F, X->Csi4, X->Csi8, X->Csi704, X->Csi600, X->Csi690, X->Sys, Settle);
  // The link first (stream on, the CSIS's VC0 frame counter 0x500 must move), so a dead link never leaves a DMA armed.
  W32 (F->Csis + 0x14, R32 (F->Csis + 0x14));
  W32 (F->Csis + 0x1C, R32 (F->Csis + 0x1C));
  Fc0 = R32 (F->Csis + 0x500);
  if (!CfStream (F, X->Addr, TRUE)) {
    Log (L"  try %d: stream on refused\n", Try);
  }
  for (i = 0; i < 400; i++) {
    UINT32  Ps = R32 (F->Csis + 0x700);
    PhyOr |= Ps; PhyAnd &= Ps;
    CsiIrq |= R32 (F->Csis + 0x14);
    CsiErr |= R32 (F->Csis + 0x1C);
    if (R32 (F->Csis + 0x500) != Fc0) {
      break;
    }
    gBS->Stall (1000);
  }
  Fc1 = R32 (F->Csis + 0x500);
  CfStream (F, X->Addr, FALSE);
  if (Fc1 == Fc0) {
    Log (L"  try %d: settle %d: NO frames on the link in 400 ms (PHY status or %08x and %08x, CSIS src0 %08x src1 %08x, "
         L"CMN %08x, PHY ctrl %08x)\n", Try, Settle, PhyOr, PhyAnd, CsiIrq, CsiErr, R32 (F->Csis + 4), R32 (F->Csis + 0x704));
    return 1;
  }
  // Arm the DMA between frames (the front's frame has almost no gap; armed mid-frame it errs and never stops).
  gBS->Stall (60000);
  W32 (F->Csis + 0x14, R32 (F->Csis + 0x14));
  W32 (F->Csis + 0x1C, R32 (F->Csis + 0x1C));
  CsiIrq = 0; CsiErr = 0;
  CfDmaArm (&X->G, (UINT32)(UINTN)P);
  CfStream (F, X->Addr, TRUE);
  for (Ms = 0; Ms < 1000; Ms++) {
    Irq |= R32 (X->G.Vc + 0x400 + 8);
    if ((Irq & BIT12) && (DmaErr == 0)) {
      DmaErr = R32 (X->G.Vc + 0x400 + 0x18) | BIT31;
      Fro = R32 (X->G.Vc + 0x400 + 0x24);
    }
    CsiIrq |= R32 (F->Csis + 0x14);
    CsiErr |= R32 (F->Csis + 0x1C);
    if (Irq & (BIT8 | BIT12)) {
      break;
    }
    gBS->Stall (1000);
  }
  CfStream (F, X->Addr, FALSE);
  if (Irq & BIT12) {
    Log (L"  try %d: WDMA %lx error (FIFO full): irq %08x, error code %08x, dropped %08x, after %d ms\n",
         Try, X->G.Vc, Irq, DmaErr & ~BIT31, Fro, Ms);
  }
  if (!CfDmaStop (&X->G)) {
    Log (L"  try %d: WDMA %lx did NOT stop (CSIS src0 %08x src1 %08x): its buffer stays reserved\n", Try, X->G.Vc, CsiIrq, CsiErr);
    return 2;
  }
  CfLook (F, P, &X->Changed, &X->Worst, &X->Mean, &X->P99);
  for (i = 0, GuardBad = 0; i < CF_GUARD; i++) {
    GuardBad += ((P - CF_GUARD)[i] != 0xA5) + (P[X->Size + i] != 0xA5);
  }
  X->Clean = (Irq & BIT8) && !(Irq & BIT12) && (X->Changed > X->Size / 10 * 9) && (X->Worst < 40) && (GuardBad == 0);
  X->Sharp = X->Clean ? CfSharp (F, P) : 0;
  Log (L"  try %d: WDMA %lx, settle %d, exposure %d lines x%d.%02d: %a after %d ms (DMA irq %08x, CSIS src0 %08x src1 %08x), "
       L"%d bytes, worst lane %d%% zero, level %d / p99 %d -> %a\n",
       Try, X->G.Vc, Settle, Lines, Gain / 16, (Gain % 16) * 100 / 16, (Irq & BIT8) ? "frame done" : "no frame end", Ms, Irq, CsiIrq,
       CsiErr, X->Changed, X->Worst, X->Mean, X->P99, X->Clean ? "clean" : "BAD");
  return 0;
}

STATIC
VOID
CamFrame (
  IN CONST CAM_FRAME  *F,
  IN UINT8            Addr
  )
{
  STATIC CONST UINTN  MapB[] = { CF_PMU, 0x4000, CF_CMU_TOP, 0x4000, CF_CMU_CSIS, 0x8000, 0x17030000, 0x1000, 0x17040000, 0x1000,
                                 0x170D1000, 0x1000, 0x170D2000, 0x1000, CF_SYSREG & ~0xFFFU, 0x1000, CF_DMA, 0x5000,
                                 0x17110000, 0x1000, 0x17140000, 0x1000 };
  EFI_PHYSICAL_ADDRESS  Buf = 0xFFFFFFFF;
  UINTN                 Size = F->Stride * F->H, Total = Size + 2 * CF_GUARD, Pages = EFI_SIZE_TO_PAGES (Total), i, t;
  CF_CTX                X;
  UINT32                RouteSave = 0, Stuck = 0;
  UINT32                Csi4, Csi8, Csi704, Csi600, Csi690, Sys, Mux, Div, Qch;
  UINT32                Lines = F->Lines0, Gain = F->Gain0, Mean, P99, Scale;
  UINT8                 *P, *Keep = NULL;
  BOOLEAN               Stopped = TRUE, Good = FALSE, Clean;
  EFI_STATUS            Status;
  UINT8                 Kept = 0;              // 0 nothing, 1 a damaged capture, 2 a clean one
  STATIC CONST CHAR16   *KeptName[] = { L"none", L"damaged: no clean capture", L"clean", L"clean, exposure not settled" };

  Log (L"--- camera stage 2: %s, up to %d captures ---\n", F->Name, CF_TRIES);
  for (i = 0; i < ARRAY_SIZE (MapB); i += 2) {
    if (!MapIo (MapB[i], MapB[i + 1], L"camera frame")) {
      Log (L"  map %lx failed\n", MapB[i]);
      return;
    }
  }
  Mux = R32 (CF_CMU_TOP + 0x104C);
  Div = R32 (CF_CMU_TOP + 0x1848);

  // The CSIS power domain (PMU 0x1D80/0x1D84) and its D-TZPC (exynos9830.dts pd-csis need_smc).
  if (!(R32 (CF_PMU + 0x1D84) & 1)) {
    W32 (CF_PMU + 0x1D80, R32 (CF_PMU + 0x1D80) | 1);
    CfWait (CF_PMU + 0x1D84, 1, 1, 20000);
    Log (L"  CSIS domain was off: turned on, status %x\n", R32 (CF_PMU + 0x1D84));
  }
  if (!(R32 (CF_PMU + 0x1D84) & 1)) {
    Log (L"  CSIS domain does not power on: stop\n");
    return;
  }
  Qch = R32 (CF_CMU_CSIS + F->Qch);
  Log (L"  CSIS D-TZPC SMC answers %lx\n", R8sSmc (0x82000410ULL, 1, 0x17010204ULL, 2));
  if ((R32 (0x17110000) & 3) || (R32 (0x17140000) & 3)) {
    Log (L"  a camera SysMMU translates: the DMA would not write physical addresses: stop\n");
    return;
  }
  if ((R32 (F->Vc) | R32 (F->Vc + 0x90)) & 1) {
    Log (L"  the WDMA is already active: stop\n");
    return;
  }
  // The MIPI receiver PHYs' own rails (r8s DT mipi_phy_csis*: LDO5S 0.85 V, LDO6S 1.8 V); unpowered, the first
  // PHY access is a synchronous external abort (run 2). Jesvi-iOS found them on at 0xCC / 0xEC.
  if (!CamMipiRails ()) {
    Log (L"  MIPI PHY rails not on: stop before touching the PHY\n");
    return;
  }

  // Reserved memory: if a DMA ever fails to stop, Windows must never get these pages.
  Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, Pages, &Buf);
  if (EFI_ERROR (Status)) {
    Log (L"  no buffer below 4 GB: %r\n", Status);
    return;
  }
  P = (UINT8 *)(UINTN)Buf + CF_GUARD;
  Keep = AllocatePool (Size);

  if (!CfSensorInit (F, Addr)) {
    Log (L"  the sensor refused its tables\n");
    goto Done;
  }
  Log (L"  sensor tables sent\n");

  // The CSIS bus clock as Samsung's capture has it (TOP 0x104C = 1, 0x1848 = 0: else overflow), the CSIS's
  // Q-channel and the MIPI PHY isolation (PMU 0x730 bit 0).
  W32 (CF_CMU_TOP + 0x104C, (Mux & ~3U) | 1);
  CfWait (CF_CMU_TOP + 0x104C, BIT16, 0, 1000);
  W32 (CF_CMU_TOP + 0x1848, Div & ~15U);
  CfWait (CF_CMU_TOP + 0x1848, BIT16, 0, 1000);
  W32 (CF_CMU_CSIS + F->Qch, (Qch & ~7U) | 1);
  if (!(R32 (CF_PMU + 0x0730) & 1)) {
    W32 (CF_PMU + 0x0730, R32 (CF_PMU + 0x0730) | 1);
  }
  Csi4 = R32 (F->Csis + 4); Csi8 = R32 (F->Csis + 8); Csi704 = R32 (F->Csis + 0x704);
  Csi600 = R32 (F->Csis + 0x600); Csi690 = R32 (F->Csis + 0x690); Sys = R32 (CF_SYSREG);
  Log (L"  receiver: CSIS %08x %08x %08x, sysreg %08x, PHY %08x; CMU_CSIS Q-channels 3058 %08x 3060 %08x 3064 %08x 3078 %08x 307C %08x, PMU 730 %08x\n",
       Csi4, Csi8, Csi704, Sys, R32 (F->Phy + 0x100), R32 (CF_CMU_CSIS + 0x3058), R32 (CF_CMU_CSIS + 0x3060), R32 (CF_CMU_CSIS + 0x3064),
       R32 (CF_CMU_CSIS + 0x3078), R32 (CF_CMU_CSIS + 0x307C), R32 (CF_PMU + 0x730));

  RouteSave = R32 (0x1702041C);
  X.F = F; X.Addr = Addr; X.P = P; X.Size = Size; X.Total = Total;
  X.Csi4 = Csi4; X.Csi8 = Csi8; X.Csi704 = Csi704; X.Csi600 = Csi600; X.Csi690 = Csi690; X.Sys = Sys;
  for (t = 0; t < CF_TRIES; t++) {
    // The front alternates WDMA2 (proven by the rear; mux 0x1702041C = 1 takes CSIS1) and its DT's WDMA1 (run 6:
    // DMA FIFO full there).
    X.G = *F;
    if (!F->Cphy && ((t % 2) == 1)) {
      X.G.Vc = 0x170C2000; X.G.Route = 0x17020418; X.G.RouteVal = 1;
    }
    if (Stuck & (1U << ((X.G.Vc >> 12) & 7))) {
      Log (L"  try %d: WDMA at %lx did not stop earlier: skipped\n", t + 1, X.G.Vc);
      continue;
    }
    if (!Stopped) {                                  // the last buffer stays reserved; take a new one
      Buf = 0xFFFFFFFF;
      if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, Pages, &Buf))) {
        Log (L"  no new buffer: stop\n");
        break;
      }
      P = X.P = (UINT8 *)(UINTN)Buf + CF_GUARD;
      Stopped = TRUE;
    }
    i = CfShot (&X, t + 1, F->Settle[t], Lines, Gain);
    if (i == 2) {
      Stopped = FALSE;
      Stuck |= 1U << ((X.G.Vc >> 12) & 7);
      continue;
    }
    if (i == 1) {
      continue;
    }
    Clean = X.Clean; Mean = X.Mean; P99 = X.P99;
    if (Clean && (Keep != NULL)) {
      CopyMem (Keep, P, Size);
      Kept = 2;
    } else if ((Keep != NULL) && (X.Changed > Size / 2) && (Kept == 0)) {
      CopyMem (Keep, P, Size);
      Kept = 1;
    }
    if (Clean) {
      // auto-exposure: the level toward 120 of 959, without letting the brightest 1% clip (900)
      Scale = (Mean != 0) ? (120 * 256) / Mean : 1024;
      if ((P99 != 0) && ((900 * 256) / P99 < Scale)) {
        Scale = (900 * 256) / P99;
      }
      Scale = MIN (MAX (Scale, 32), 2048);
      if ((Scale >= 160) && (Scale <= 410)) {        // within x0.62 .. x1.6: good enough
        Good = TRUE;
        break;
      }
      {
        UINT64  Want = ((UINT64)Lines * Gain * Scale) / 256;
        UINT64  L = Want / 16;                       // lines at 1x
        if (L <= F->LinesMax) {
          Lines = (UINT32)MAX (L, 8);
          Gain = 16;
        } else {
          Lines = F->LinesMax;
          Gain = (UINT32)MIN (Want / F->LinesMax, F->GainMax);
        }
      }
    }
  }

  // Autofocus (rear): Samsung's camera does contrast + phase-detect AF through its ISP; here plain contrast AF:
  // move the AK7377 lens (0 = infinity .. 511 = macro), take a frame at each step, keep the sharpest.
  if (F->Cphy && (Kept >= 2) && Stopped && (Stuck == 0) && CamAfInit ()) {
    UINT32  Pos, Best = 250, BestSharp = 0, Lo, Hi, Step, Pass, Shots = 0;
    for (Pass = 0; Pass < 2; Pass++) {
      if (Pass == 0) {
        Lo = 0; Hi = 480; Step = 40;
      } else {
        Lo = (Best > 32) ? Best - 32 : 0; Hi = MIN (Best + 32, 511); Step = 8;
      }
      for (Pos = Lo; Pos <= Hi; Pos += Step) {
        UINT32  r, Try;
        if ((Pass == 1) && (Pos == Best)) {
          continue;
        }
        CamAfMove (Pos);
        for (Try = 0; Try < 2; Try++) {              // once more if a trio dropped out
          X.G = *F;
          r = CfShot (&X, 100 + Shots++, F->Settle[0], Lines, Gain);
          if ((r != 0) || X.Clean) {
            break;
          }
        }
        if (r == 2) {
          Stopped = FALSE;
          Stuck |= 1U << ((X.G.Vc >> 12) & 7);
          break;
        }
        if ((r == 0) && X.Clean) {
          Log (L"  AF lens %d: sharpness %d\n", Pos, X.Sharp);
          if (X.Sharp > BestSharp) {
            BestSharp = X.Sharp; Best = Pos;
          }
        }
      }
      if (Stuck != 0) {
        break;
      }
    }
    if ((Stuck == 0) && (BestSharp != 0)) {
      CamAfMove (Best);
      for (i = 0; i < 3; i++) {
        X.G = *F;
        if ((CfShot (&X, 200 + i, F->Settle[0], Lines, Gain) == 0) && X.Clean) {
          CopyMem (Keep, P, Size);
          Log (L"  AF: lens at %d (sharpness %d), photo taken there\n", Best, X.Sharp);
          break;
        }
      }
    }
    CamAfOff ();
  }
  if (!Good && (Kept == 2)) {
    Kept = 3;
  }

  W32 (F->Csis + 4, R32 (F->Csis + 4) & ~1U);
  if (Stuck == 0) {
    W32 (0x1702041C, RouteSave);
  }
  W32 (CF_CMU_CSIS + F->Qch, Qch);
  W32 (CF_CMU_TOP + 0x1848, Div);
  W32 (CF_CMU_TOP + 0x104C, Mux);

  if ((Keep != NULL) && (Kept != 0) && (mRoot != NULL)) {
    EFI_FILE_PROTOCOL  *Fh;
    UINTN              Len = Size;
    if (!EFI_ERROR (mRoot->Open (mRoot, &Fh, (CHAR16 *)F->File, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
      Fh->Delete (Fh);                               // an old, bigger file would keep its tail
    }
    if (!EFI_ERROR (mRoot->Open (mRoot, &Fh, (CHAR16 *)F->File, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0))) {
      Status = Fh->Write (Fh, &Len, Keep);
      Fh->Close (Fh);
      Log (L"  saved %s (%s; %dx%d RAW10 packed, %d bytes a line): %r\n", F->File, KeptName[Kept], F->W, F->H, F->Stride, Status);
    }
  } else {
    Log (L"  nothing to save\n");
  }

Done:
  if (Keep != NULL) {
    FreePool (Keep);
  }
  if (Stopped) {
    gBS->FreePages (Buf, Pages);
  }
}


STATIC
VOID
CamTestOne (
  IN CONST CAM_SENSOR  *C,
  IN BOOLEAN           Ipc
  )
{
  UINT32  i, Found = 0;
  UINT16  Id = 0, Rev = 0, Sony = 0, Hynix = 0;
  BOOLEAN Ok;

  Log (L"--- %s: I2C 0x%02x, MCLK %d ---\n", C->Name, C->Addr, C->Mclk);
  GpioOut (C->Reset.Bank, C->Reset.Pin, 0);                                // sen_rst low
  if (Ipc) {
    CamLdo (&mCamVddio, TRUE);
  }
  gBS->Stall (500);
  for (i = 0; i < 2; i++) {
    if (C->LdoEn[i].Bank != 0) {
      GpioOut (C->LdoEn[i].Bank, C->LdoEn[i].Pin, 1);
      Log (L"  GPIO LDO enable %lx pin %d high\n", C->LdoEn[i].Bank, C->LdoEn[i].Pin);
    }
  }
  for (i = 0; Ipc && (i < 4) && (C->Ldo[i].Reg != 0); i++) {
    CamLdo (&C->Ldo[i], TRUE);
  }
  gBS->Stall (1000);
  if (!CAM_OPT ("camnomclk")) {
    CamMclk (C->Mclk, TRUE);
    Log (L"  MCLK %d: mux %08x div %08x gate %08x, gpc0 CON %08x\n", C->Mclk, R32 (CAM_CMU_TOP + 0x1018 + 4 * C->Mclk),
         R32 (CAM_CMU_TOP + 0x1814 + 4 * C->Mclk), R32 (CAM_CMU_TOP + 0x201C + 4 * C->Mclk), R32 (CAM_PERIC1 + 0xA0));
  }
  gBS->Stall (1500);
  GpioOut (C->Reset.Bank, C->Reset.Pin, 1);                                // sen_rst high
  gBS->Stall (10000);

  // Bit-banged I2C on the sensor's bus pins (a 1-pin gpm bank has its pin at 0; both in one bank otherwise).
  if (C->Scl.Bank == C->Sda.Bank) {
    mI2cBank = C->Scl.Bank; mI2cScl = C->Scl.Pin; mI2cSda = C->Sda.Pin;
    mI2cDelay = CAM_OPT ("camslow") ? 20 : 5;
    I2cLine (mI2cScl, TRUE);
    I2cLine (mI2cSda, TRUE);
    Log (L"  I2C lines idle: SCL %d SDA %d (1 1 = pulled up, the sensor's VDDIO is on)\n",
         (R32 (mI2cBank + 4) >> mI2cScl) & 1, (R32 (mI2cBank + 4) >> mI2cSda) & 1);
    Ok = CamRead16 (C->Addr, 0x0000, &Id);
    CamRead16 (C->Addr, 0x0002, &Rev);
    CamRead16 (C->Addr, 0x0016, &Sony);
    CamRead16 (C->Addr, 0x0716, &Hynix);
    Log (L"  %s: %a  [0x0000] %04x  [0x0002] %04x  [0x0016] %04x  [0x0716] %04x  (model register 0x%04x)\n",
         C->Name, Ok ? "ANSWERS" : "no answer", Id, Rev, Sony, Hynix, C->IdReg);
    if (Ok && (Id == 0x20CD) && (C->Addr == 0x10) && CAM_OPT ("camframe")) {
      CamFrame (&mCfRear, C->Addr);
    }
    if (Ok && (Sony == 0x0616) && (C->Addr == 0x1A) && CAM_OPT ("camframe")) {
      CamFrame (&mCfFront, C->Addr);
    }
    if (CAM_OPT ("camscan")) {
      for (i = 0x08; i < 0x78; i++) {
        I2cStart ();
        if (I2cByte ((UINT8)(i << 1))) {
          Log (L"  address 0x%02x answers\n", i);
          Found++;
        }
        I2cStop ();
      }
      Log (L"  scan: %d addresses answer\n", Found);
    }
    mI2cBank = SND_GPP4; mI2cScl = 2; mI2cSda = 3; mI2cDelay = 5;
  } else {
    // 3L6: SCL and SDA are two 1-pin banks (gpm14, gpm15): one bank per line.
    UINTN  SclBank = C->Scl.Bank, SdaBank = C->Sda.Bank;
    Log (L"  (two-bank bus: SCL %lx SDA %lx) idle levels %d %d\n", SclBank, SdaBank, R32 (SclBank + 4) & 1, R32 (SdaBank + 4) & 1);
    // Bit-bang with one bank per line: use the generic helpers per line by swapping the bank around each edge.
    // Kept simple: an address-only probe and the ID read through a tiny local loop.
    {
      UINT8   Bytes[3] = { (UINT8)(C->Addr << 1), 0x00, 0x00 };
      UINT32  b, k;
      BOOLEAN Ack = TRUE;
      #define L2(bank, h) do { if (h) W32 ((bank), R32 (bank) & ~0xFU); else { W32 ((bank) + 4, R32 ((bank) + 4) & ~1U); W32 ((bank), (R32 (bank) & ~0xFU) | 1U); } gBS->Stall (mI2cDelay); } while (0)
      L2 (SdaBank, 1); L2 (SclBank, 1); L2 (SdaBank, 0); L2 (SclBank, 0);           // start
      for (b = 0; Ack && b < 3; b++) {
        for (k = 0; k < 8; k++) { L2 (SdaBank, (Bytes[b] << k) & 0x80); L2 (SclBank, 1); L2 (SclBank, 0); }
        L2 (SdaBank, 1); L2 (SclBank, 1); Ack = !(R32 (SdaBank + 4) & 1); L2 (SclBank, 0);
      }
      if (Ack) {
        L2 (SdaBank, 1); L2 (SclBank, 1); L2 (SdaBank, 0); L2 (SclBank, 0);         // repeated start
        for (k = 0; k < 8; k++) { L2 (SdaBank, ((C->Addr << 1) | 1) << k & 0x80); L2 (SclBank, 1); L2 (SclBank, 0); }
        L2 (SdaBank, 1); L2 (SclBank, 1); Ack = !(R32 (SdaBank + 4) & 1); L2 (SclBank, 0);
        Id = 0;
        for (b = 0; Ack && b < 2; b++) {
          L2 (SdaBank, 1);
          for (k = 0; k < 8; k++) { L2 (SclBank, 1); Id = (UINT16)((Id << 1) | (R32 (SdaBank + 4) & 1)); L2 (SclBank, 0); }
          L2 (SdaBank, b == 1); L2 (SclBank, 1); L2 (SclBank, 0);
        }
      }
      L2 (SdaBank, 0); L2 (SclBank, 1); L2 (SdaBank, 1);                             // stop
      #undef L2
      Log (L"  %s: %a  [0x0000] %04x\n", C->Name, Ack ? "ANSWERS" : "no answer", Id);
    }
  }

  if (!CAM_OPT ("camkeep")) {
    GpioOut (C->Reset.Bank, C->Reset.Pin, 0);
    if (!CAM_OPT ("camnomclk")) {
      CamMclk (C->Mclk, FALSE);
    }
    for (i = 0; Ipc && (i < 4) && (C->Ldo[i].Reg != 0); i++) {
      CamLdo (&C->Ldo[i], FALSE);
    }
    for (i = 0; i < 2; i++) {
      if (C->LdoEn[i].Bank != 0) {
        GpioOut (C->LdoEn[i].Bank, C->LdoEn[i].Pin, 0);
      }
    }
  }
}

STATIC
VOID
CamTest (
  IN BOOLEAN  Ipc
  )
{
  UINT32  i;
  CHAR8   One[5] = "cam0";

  if (!MapIo (CAM_ALIVE, 0x1000, L"ALIVE pinctrl") || !MapIo (CAM_CMGP, 0x1000, L"CMGP pinctrl") ||
      !MapIo (CAM_PERIC0, 0x1000, L"PERIC0 pinctrl") || !MapIo (CAM_PERIC1, 0x1000, L"PERIC1 pinctrl") ||
      !MapIo (CAM_CMU_TOP, 0x4000, L"CMU_TOP"))
  {
    return;
  }
  if (!Ipc) {
    Log (L"camtest: no ACPM - the PMIC rails cannot be switched; trying with what is on\n");
  }
  for (i = 0; i < 4; i++) {
    One[3] = (CHAR8)('0' + i);
    if ((AsciiStrStr (mCamMode, "cam0") || AsciiStrStr (mCamMode, "cam1") || AsciiStrStr (mCamMode, "cam2") ||
         AsciiStrStr (mCamMode, "cam3")) && !CAM_OPT (One))
    {
      continue;
    }
    CamTestOne (&mCams[i], Ipc);
  }
  if (Ipc && !CAM_OPT ("camkeep")) {
    CamLdo (&mCamVddio, FALSE);
  }
}

//
// "micpower" in the boot mode (Probe-Wifi.ps1 -Mic): the microphone path's power and clocks for Windows' r8saudio,
// every boot, after the sound block (SndPowerClocks). Jesvi-iOS's S20 recipe (redwood_exynos_sound.c mic.bus,
// mic.pd, mic.clk; docs/devices/x1slte/audio.md), which the S20 FE shares (exynos990-r8s_sound.dtsi includes the
// S20's hubble_sound.dtsi: DMIC1 -> MICBIAS1 gpp4-1, the DMICs on VTS's gpv0). VTS is its own power domain behind
// CMU_APM's and BUS1's bridges, and its D-TZPC is restored by an SMC; Jesvi: a read of CMU_VTS with any of it off
// froze the phone, so the order is bridges, domain, SMC, then CMU_VTS. The DMIC converters, the serial LIF and ABOX's
// capture side are the driver's, while recording.
//
#define MIC_CMU_APM     0x15800000
#define MIC_CMU_BUS1    0x1A400000
#define MIC_CMU_VTS     0x15500000
#define MIC_DLL_APM     0x158B0000
#define MIC_SYS_APM     0x15820000
#define MIC_VTS_GPIO    0x15580000
#define MIC_PMU_VTS     0x2D00      // VTS_CONFIGURATION; STATUS +4
#define MIC_VTS_SMC     0x15410204  // pd-vts need_smc

STATIC VOID
MicOpen (UINTN Reg)                 // Jesvi's mic_open_reg: a gate on, a Q-channel's clock requested
{
  UINT32  Was = R32 (Reg);
  if ((Reg & 0xFFFF) >= 0x3000) {
    W32 (Reg, (Was & ~BIT0) | BIT1);
  } else if ((Reg & 0xFFFF) >= 0x2000) {
    W32 (Reg, (Was & BIT20) ? (Was | BIT21) : (Was & ~BIT28));
  }
}

STATIC VOID
MicDiv (UINTN Reg, UINT32 Ratio)    // Jesvi's mic_div: the low 9 bits, then BUSY (bit 16) waited
{
  W32 (Reg, (R32 (Reg) & ~0x1FFU) | Ratio);
  SndWait (Reg, BIT16, 0, 1000);
}

STATIC
BOOLEAN
MicPowerForWindows (
  VOID
  )
{
  STATIC CONST UINT16  Apm[]  = { 0x2010, 0x2044, 0x205C, 0x2064, 0x3060, 0x3078, 0x3080 };
  STATIC CONST UINT16  Bus1[] = { 0x2034, 0x2084, 0x20B4, 0x3088, 0x30D8, 0x3108 };
  UINT32               i;
  UINT64               Ret;

  if (!MapIo (MIC_CMU_APM, 0x4000, L"CMU_APM") || !MapIo (MIC_CMU_BUS1, 0x4000, L"CMU_BUS1") ||
      !MapIo (MIC_DLL_APM, 0x1000, L"DLL_APM") || !MapIo (MIC_SYS_APM, 0x1000, L"SYSREG_APM") ||
      !MapIo (PMU_BASE, 0x4000, L"PMU") || !MapIo (SND_CMU, 0x4000, L"CMU_AUD"))
  {
    return FALSE;
  }
  // 1. the bridges (mic.bus: gates and Q-channels only)
  for (i = 0; i < ARRAY_SIZE (Apm); i++) {
    MicOpen (MIC_CMU_APM + Apm[i]);
  }
  for (i = 0; i < ARRAY_SIZE (Bus1); i++) {
    MicOpen (MIC_CMU_BUS1 + Bus1[i]);
  }
  // 2. the VTS domain and its D-TZPC (mic.pd)
  if (!(R32 (PMU_BASE + MIC_PMU_VTS + 4) & 1)) {
    W32 (PMU_BASE + MIC_PMU_VTS, R32 (PMU_BASE + MIC_PMU_VTS) | 1);
    SndWait (PMU_BASE + MIC_PMU_VTS + 4, 1, 1, 100000);
  }
  if (!(R32 (PMU_BASE + MIC_PMU_VTS + 4) & 1)) {
    Log (L"mic: the VTS domain does not power on (STATUS %08x)\n", R32 (PMU_BASE + MIC_PMU_VTS + 4));
    return FALSE;
  }
  Ret = R8sSmc (0x82000410ULL, 1, MIC_VTS_SMC, 2);
  Log (L"mic: VTS domain on, D-TZPC SMC answers %lx\n", Ret);
  if (!MapIo (MIC_CMU_VTS, 0x4000, L"CMU_VTS") || !MapIo (MIC_VTS_GPIO, 0x1000, L"VTS pinctrl")) {
    return FALSE;
  }
  // 3. the clocks (mic.clk): DLL_APM locked and the VTS bus on it, then 48 kHz / 24 bits as Samsung's vts_s_lif
  W32 (MIC_DLL_APM + 0x4, 0x726);
  W32 (MIC_SYS_APM + 0x440, 0x111);
  SndWait (MIC_SYS_APM + 0x444, 1, 1, 10000);
  MicDiv (MIC_CMU_APM + 0x640, R32 (MIC_CMU_APM + 0x640) | BIT4);
  MicDiv (MIC_CMU_APM + 0x1004, R32 (MIC_CMU_APM + 0x1004) | 1);
  MicDiv (SND_CMU + 0x1818, 15);                       // DIV_CLK_AUD_DMIC0: PLL_AUD0 / 16
  MicOpen (SND_CMU + 0x2000);                          // CLK_AUD_DMIC0
  W32 (MIC_CMU_VTS + 0x600, R32 (MIC_CMU_VTS + 0x600) | BIT4);   // VTS_AUD0_USER
  gBS->Stall (10);
  MicDiv (MIC_CMU_VTS + 0x1004, 1);                    // MUX_DMIC_AUD: AUD0
  MicDiv (MIC_CMU_VTS + 0x1804, 5);                    // DIV_DMIC_AUD: / 6
  MicDiv (MIC_CMU_VTS + 0x180C, 3);                    // DIV_DMIC_AUD_PAD: / 4
  MicDiv (MIC_CMU_VTS + 0x1808, 3);                    // DIV_DMIC_AUD_DIV2: / 4
  MicDiv (MIC_CMU_VTS + 0x100C, 1);                    // MUX_SERIAL_LIF: AUD0
  MicDiv (MIC_CMU_VTS + 0x181C, 7);                    // DIV_SERIAL_LIF: / 8
  // 4. the main microphone's pins: gpv0-0 the DMIC clock, gpv0-3 its data (function 2, pull-down)
  GpioFunc (MIC_VTS_GPIO, 0, 2);
  GpioFunc (MIC_VTS_GPIO, 3, 2);
  W32 (MIC_VTS_GPIO + 8, (R32 (MIC_VTS_GPIO + 8) & ~(0xFU | (0xFU << 12))) | 1U | (1U << 12));
  Log (L"mic: AUD DMIC0 div %08x gate %08x; VTS AUD0_USER %08x DMIC_AUD %08x/%08x PAD %08x DIV2 %08x SLIF %08x/%08x; gpv0 %08x\n",
       R32 (SND_CMU + 0x1818), R32 (SND_CMU + 0x2000), R32 (MIC_CMU_VTS + 0x600), R32 (MIC_CMU_VTS + 0x1004),
       R32 (MIC_CMU_VTS + 0x1804), R32 (MIC_CMU_VTS + 0x180C), R32 (MIC_CMU_VTS + 0x1808), R32 (MIC_CMU_VTS + 0x100C),
       R32 (MIC_CMU_VTS + 0x181C), R32 (MIC_VTS_GPIO));
  return TRUE;
}

//
// "campower" in the boot mode (Probe-Wifi.ps1 -Cam): what Windows' r8scam.sys cannot do itself, every boot. The CSIS
// power domain and its D-TZPC (an SMC: secure firmware), the MIPI receiver rails (LDO5S/LDO6S on the sub PMIC) and
// the main and front cameras' rails (ACPM: the GPU driver owns ACPM in Windows). The sensors stay in reset with no
// master clock: r8scam.sys wakes them when the Camera app opens one.
//
STATIC
BOOLEAN
CamPowerForWindows (
  IN BOOLEAN  Ipc
  )
{
  UINT32  c, i;

  if (!Ipc || !MapIo (CAM_ALIVE, 0x1000, L"ALIVE pinctrl") || !MapIo (CAM_CMGP, 0x1000, L"CMGP pinctrl") ||
      !MapIo (CAM_PERIC0, 0x1000, L"PERIC0 pinctrl") || !MapIo (CAM_PERIC1, 0x1000, L"PERIC1 pinctrl") ||
      !MapIo (CAM_CMU_TOP, 0x4000, L"CMU_TOP") || !MapIo (CF_PMU, 0x4000, L"PMU"))
  {
    return FALSE;
  }
  if (!(R32 (CF_PMU + 0x1D84) & 1)) {
    W32 (CF_PMU + 0x1D80, R32 (CF_PMU + 0x1D80) | 1);
    CfWait (CF_PMU + 0x1D84, 1, 1, 20000);
  }
  if (!(R32 (CF_PMU + 0x1D84) & 1)) {
    Log (L"cameras: the CSIS domain does not power on\n");
    return FALSE;
  }
  Log (L"cameras: CSIS D-TZPC SMC answers %lx\n", R8sSmc (0x82000410ULL, 1, 0x17010204ULL, 2));
  if (!CamMipiRails ()) {
    return FALSE;
  }
  W32 (CF_PMU + 0x0730, R32 (CF_PMU + 0x0730) | 1);           // MIPI PHY isolation off
  CamLdo (&mCamVddio, TRUE);
  for (c = 0; c < 2; c++) {                                    // main and front
    CONST CAM_SENSOR  *C = &mCams[c];
    GpioOut (C->Reset.Bank, C->Reset.Pin, 0);
    for (i = 0; i < 2; i++) {
      if (C->LdoEn[i].Bank != 0) {
        GpioOut (C->LdoEn[i].Bank, C->LdoEn[i].Pin, 1);
      }
    }
    for (i = 0; (i < 4) && (C->Ldo[i].Reg != 0); i++) {
      CamLdo (&C->Ldo[i], TRUE);
    }
  }
  return TRUE;
}

// ---------------------------------------------------------------- sensor hub ("shubtest")
//
// The S20 FE's motion sensors sit behind the MCU inside the Broadcom BCM4775 B1 GNSS chip ("ssp,BCM4773"): SPI 14 and
// five pins, pin for pin the S20's (exynos9830-sensorhub_03.dtsi; Jesvi-iOS's redwood_ssp.c works with the same).
// This test powers it, sets up the SPI, wakes its ROM (autobaud burst, transport sync, version), sends it the S20 FE's
// RAM patch (\r8s-shub.bin, from Samsung's bbd_patch_file_r8.h, put there by Probe-Wifi.ps1), starts it and asks the
// version again. Written from the protocol facts in Samsung's GPL drivers/sensorhub/brcm/bbdpl/ and Jesvi-iOS's notes:
//   SSI      SPI frames [0x58 write / 0x50 read][u16 length LE][bytes] (+2 zero bytes after a write's data, where the
//            hub says how many it took); its first MISO byte is a status, the next two how much it has
//   packets  ESC(0xB0) 0x00 [seq][size][flags][details by flag bit][payload][CRC-8] ESC 0x01, 0xB0/0x11/0x13 escaped
//            (0x03/0x04/0x05); CRC-8 poly 0x4D from 0 over size..payload, nibbles swapped
//   RPCs     [id][len][data], id/len one byte below 0x80, else two (big-endian, bit 15 set)
// Steps (shubtest words): shub1 look only; shub2 + power and SPI and one read; shub3 + ROM sync and version;
// default (shubtest alone) also the patch and its start.
//
#define SH_SPI          0x10650000
#define SH_USI_MODE     0x10421044
#define SH_CMU_PERIC0   0x10400000
#define SH_CMU_TOP      0x1A330000
#define SH_PERIC0_PIN   0x10430000      // gpp3 +0x60
#define SH_PERIC1_PIN   0x10730000      // gpp6 +0x20, gpb0 +0xE0
#define SH_ALIVE_PIN    0x15850000      // gpa0 +0x00, gpa1 +0x20
#define SH_CMGP_PIN     0x15C30000      // gpm19 +0x260
#define SH_GPP3         (SH_PERIC0_PIN + 0x60)
#define SH_GPP6         (SH_PERIC1_PIN + 0x20)
#define SH_GPB0         (SH_PERIC1_PIN + 0xE0)
#define SH_GPA0         (SH_ALIVE_PIN + 0x00)
#define SH_GPA1         (SH_ALIVE_PIN + 0x20)
#define SH_GPM19        (SH_CMGP_PIN + 0x260)
#define SH_FIFO         64
#define SH_FRAME        2048
#define SH_TLMAX        1100
#define SH_ESC          0xB0
#define SH_PATCH_ENTRY  0x00800161

STATIC UINT8   mShTx[SH_FRAME + 8], mShRx[SH_FRAME + 8], mShStatus;
STATIC UINT32  mShSpiErr, mShFrames, mShBytesIn, mShGarbage, mShBadPkt, mShPackets;
// transport layer state
STATIC UINT8   mShTxSeq, mShTxRel, mShRxSeq, mShRxRel, mShRelAcked;
STATIC BOOLEAN mShRxRelAny, mShRelAckSeen, mShRelNacked, mShSynced, mShVerSeen, mShAckWant;
STATIC UINT16  mShAckFlags;
STATIC UINT8   mShAckRel;
STATIC UINT32  mShVer[3], mShUnacked;
// receiver (unescape)
STATIC UINT8   mShPkt[SH_TLMAX + 32];
STATIC UINTN   mShPktLen;
STATIC BOOLEAN mShInPkt, mShEsc;

STATIC UINT32 ShPin (UINTN Bank, UINT32 Pin) { return (R32 (Bank + 4) >> Pin) & 1; }
STATIC VOID   ShOut (UINTN Bank, UINT32 Pin, UINT32 V) { GpioOut (Bank, Pin, V); }
STATIC VOID   ShPull (UINTN Bank, UINT32 Pin, UINT32 Pud) { W32 (Bank + 8, (R32 (Bank + 8) & ~(0xFU << (Pin * 4))) | (Pud << (Pin * 4))); }

// ---- the SPI (USI14 of PERIC0), polled, chip select by SLAVE_SEL bit 0
STATIC UINT32 ShRxLevel (UINT32 St) { return (St >> 15) & (2 * SH_FIFO - 1); }
STATIC UINT32 ShTxLevel (UINT32 St) { return (St >> 6) & (2 * SH_FIFO - 1); }

STATIC VOID
ShFlush (VOID)
{
  UINT32  Ch = R32 (SH_SPI + 0x00) & ~3U, i;
  W32 (SH_SPI + 0x20, 0);
  W32 (SH_SPI + 0x00, Ch);
  W32 (SH_SPI + 0x00, Ch | BIT5);                 // software reset while both FIFOs empty
  for (i = 0; (i < 1000) && ShTxLevel (R32 (SH_SPI + 0x14)); i++) {
    gBS->Stall (1);
  }
  for (i = 0; (i < 1000) && ShRxLevel (R32 (SH_SPI + 0x14)); i++) {
    (VOID)R32 (SH_SPI + 0x1C);
  }
  W32 (SH_SPI + 0x00, Ch);
  W32 (SH_SPI + 0x24, 0x1E);
  W32 (SH_SPI + 0x24, 0);
}

STATIC VOID
ShSpiSetup (VOID)
{
  STATIC CONST UINT16  Gates[] = { 0x20D8, 0x2084, 0x20A4 };   // RSTNSYNC_CLK_PERIC0_USI14_USI, TOP1 IPCLK_5, TOP1 PCLK_5
  UINT32               i;

  for (i = 0; i < ARRAY_SIZE (Gates); i++) {
    W32 (SH_CMU_PERIC0 + Gates[i], R32 (SH_CMU_PERIC0 + Gates[i]) | BIT20 | BIT21);
  }
  W32 (SH_CMU_PERIC0 + 0x3058, R32 (SH_CMU_PERIC0 + 0x3058) | 3);            // Q-channel USI14_USI
  W32 (SH_CMU_PERIC0 + 0x1820, (R32 (SH_CMU_PERIC0 + 0x1820) & ~0xFU) | 15);  // IP clock / 16: 25 MHz, SCLK 6.25 MHz
  SndWait (SH_CMU_PERIC0 + 0x1820, BIT16, 0, 1000);
  W32 (SH_USI_MODE, 2);                                                       // the USI as an SPI
  for (i = 4; i < 8; i++) {                                                   // gpp3-4..7: the bus, function 2, no pull
    ShPull (SH_GPP3, i, 0);
    GpioFunc (SH_GPP3, i, 2);
  }
  W32 (SH_SPI + 0xC4, 0);                         // USI_CON: out of reset
  W32 (SH_SPI + 0x0C, BIT0);                      // chip select inactive
  W32 (SH_SPI + 0x10, 0);
  W32 (SH_SPI + 0x08, 0);
  W32 (SH_SPI + 0x20, 0);
  W32 (SH_SPI + 0x24, 0x1E);
  W32 (SH_SPI + 0x24, 0);
  W32 (SH_SPI + 0x28, 0);                         // 8-bit words, no swap
  W32 (SH_SPI + 0x00, BIT2 | BIT3);               // master, mode 3 (CPOL, CPHA), channels off
  W32 (SH_SPI + 0x08, 0x3FFU << 19);              // byte-wide, no DMA, longest trailing count
  W32 (SH_SPI + 0x2C, 0);                         // feedback delay 0
  ShFlush ();
}

// one transfer of Len bytes (chip select held), half a FIFO at a time
STATIC BOOLEAN
ShXfer (UINT32 Len)
{
  UINT32  Done = 0, n, Got, i, t, St;

  W32 (SH_SPI + 0x0C, 0);
  while (Done < Len) {
    n = MIN (Len - Done, SH_FIFO / 2);
    ShFlush ();
    for (i = 0; i < n; i++) {
      W32 (SH_SPI + 0x18, mShTx[Done + i]);
    }
    W32 (SH_SPI + 0x00, R32 (SH_SPI + 0x00) | 3);
    for (Got = 0, t = 0; (Got < n) && (t < 10000); ) {
      St = R32 (SH_SPI + 0x14);
      if (ShRxLevel (St)) {
        mShRx[Done + Got++] = (UINT8)R32 (SH_SPI + 0x1C);
      } else {
        gBS->Stall (1);
        t++;
      }
    }
    W32 (SH_SPI + 0x00, R32 (SH_SPI + 0x00) & ~3U);
    if (Got != n) {
      if (mShSpiErr++ < 3) {
        Log (L"shub: SPI stopped at %u of %u (STATUS %08x CH_CFG %08x)\n", Done + Got, Len, R32 (SH_SPI + 0x14), R32 (SH_SPI + 0x00));
      }
      ShFlush ();
      W32 (SH_SPI + 0x0C, BIT0);
      return FALSE;
    }
    Done += n;
  }
  W32 (SH_SPI + 0x0C, BIT0);
  return TRUE;
}

STATIC VOID
ShLogFrame (CONST CHAR16 *Dir, CONST UINT8 *P, UINTN N)
{
  CHAR16  Line[3 * 20 + 1];
  UINTN   i, k = 0;
  if (mShFrames++ >= 40) {
    return;
  }
  for (i = 0; (i < N) && (i < 20); i++) {
    k += UnicodeSPrint (Line + k, sizeof (Line) - k * sizeof (CHAR16), L"%02x ", P[i]);
  }
  Line[k] = 0;
  Log (L"shub: spi %s %u: %s%s\n", Dir, N, Line, (N > 20) ? L"..." : L"");
}

// ---- packets
STATIC UINT8
ShCrc8 (CONST UINT8 *P, UINTN N)
{
  UINT8  C = 0;
  UINTN  b;
  while (N-- > 0) {
    C ^= *P++;
    for (b = 0; b < 8; b++) {
      C = (C & 0x80) ? (UINT8)((C << 1) ^ 0x4D) : (UINT8)(C << 1);
    }
  }
  return (UINT8)((C << 4) | (C >> 4));
}

STATIC UINTN
ShPut (UINT8 *Out, UINTN At, UINT8 B)
{
  UINT8  E = (B == SH_ESC) ? 0x03 : (B == 0x11) ? 0x04 : (B == 0x13) ? 0x05 : 0xFF;
  if (E != 0xFF) {
    Out[At++] = SH_ESC;
    Out[At++] = E;
  } else {
    Out[At++] = B;
  }
  return At;
}

// a packet framed and escaped; Details[] indexed by flag bit
STATIC UINTN
ShBuild (UINT8 *Out, UINT8 Seq, UINT16 Flags, CONST UINT8 *Details, CONST UINT8 *Payload, UINT16 Size)
{
  UINT8   Raw[SH_TLMAX + 32], D[16];
  UINTN   n = 0, At = 0, b, i;

  CopyMem (D, Details, 16);
  if (Size > 0xFF) {
    Flags |= BIT6;
    D[6] = (UINT8)(Size >> 8);
  }
  if (Flags > 0xFF) {
    Flags |= BIT7;
    D[7] = (UINT8)(Flags >> 8);
  }
  Raw[n++] = Seq;
  Raw[n++] = (UINT8)Size;
  Raw[n++] = (UINT8)Flags;
  for (b = 0; b < 16; b++) {
    if (Flags & (1U << b)) {
      Raw[n++] = D[b];
    }
  }
  CopyMem (Raw + n, Payload, Size);
  n += Size;
  Raw[n] = ShCrc8 (Raw + 1, n - 1);
  n++;
  Out[At++] = SH_ESC;
  Out[At++] = 0x00;
  for (i = 0; i < n; i++) {
    At = ShPut (Out, At, Raw[i]);
  }
  Out[At++] = SH_ESC;
  Out[At++] = 0x01;
  return At;
}

STATIC VOID ShRpcs (CONST UINT8 *P, UINTN N);

STATIC VOID
ShHandle (CONST UINT8 *Raw, UINTN Len)
{
  UINT8   D[16] = { 0 };
  UINT16  Flags, Size;
  UINTN   At = 3, b;

  if (Len < 4) {
    mShBadPkt++;
    return;
  }
  Size = Raw[1];
  Flags = Raw[2];
  for (b = 0; b < 16; b++) {
    if (!(Flags & (1U << b))) {
      continue;
    }
    if (At >= Len) {
      mShBadPkt++;
      return;
    }
    D[b] = Raw[At++];
    if (b == 6) {
      Size |= (UINT16)(D[6] << 8);
    } else if (b == 7) {
      Flags |= (UINT16)(D[7] << 8);
    }
  }
  if ((Len - At != (UINTN)Size + 1) || (ShCrc8 (Raw + 1, Len - 2) != Raw[Len - 1])) {
    if (mShBadPkt++ < 8) {
      Log (L"shub: a packet refused (%u bytes, size %u)\n", Len, Size);
    }
    return;
  }
  mShPackets++;
  if (Flags & BIT2) {                             // RELIABLE_ACK
    mShRelAcked = D[2];
    mShRelAckSeen = TRUE;
  }
  if (Flags & BIT3) {                             // RELIABLE_NACK
    mShRelNacked = TRUE;
  }
  if (Flags & BIT8) {                             // the transport layer's own: the sync answer
    if ((Size >= 8) && (Raw[At] == 1)) {
      mShTxSeq = (UINT8)(Raw[At + 2] + 1);
      mShTxRel = (UINT8)(Raw[At + 4] + 1);
      mShRxSeq = Raw[At + 5];
      mShRxRel = (UINT8)(Raw[At + 6] - 1);
      mShRxRelAny = TRUE;
      mShSynced = TRUE;
      Log (L"shub: sync answered (next seq %u, next reliable %u)\n", mShTxSeq, mShTxRel);
    }
    return;
  }
  mShRxSeq = Raw[0];
  if (Flags & BIT1) {                             // RELIABLE
    UINT8  Rel = D[1];
    if (mShRxRelAny && (Rel == mShRxRel)) {
      mShAckWant = TRUE; mShAckFlags = BIT2; mShAckRel = Rel;
      return;
    }
    if (mShRxRelAny && (Rel != (UINT8)(mShRxRel + 1))) {
      mShAckWant = TRUE; mShAckFlags = BIT3; mShAckRel = mShRxRel;
      return;
    }
    mShRxRel = Rel;
    mShRxRelAny = TRUE;
    mShAckWant = TRUE; mShAckFlags = BIT2; mShAckRel = Rel;
  } else if ((Size > 0) && (++mShUnacked >= 100)) {
    mShAckWant = TRUE; mShAckFlags = 0; mShAckRel = 0;
  }
  if (Size > 0) {
    ShRpcs (Raw + At, Size);
  }
}

STATIC VOID
ShFeed (CONST UINT8 *P, UINTN N)
{
  UINTN  i;
  UINT8  B;
  mShBytesIn += (UINT32)N;
  for (i = 0; i < N; i++) {
    B = P[i];
    if (mShEsc) {
      mShEsc = FALSE;
      if (B == 0x00) {
        mShInPkt = TRUE;
        mShPktLen = 0;
        continue;
      }
      if (B == 0x01) {
        if (mShInPkt) {
          mShInPkt = FALSE;
          ShHandle (mShPkt, mShPktLen);
        }
        continue;
      }
      B = (B == 0x03) ? SH_ESC : (B == 0x04) ? 0x11 : (B == 0x05) ? 0x13 : 0;
      if (B == 0) {
        mShInPkt = FALSE;
        continue;
      }
    } else if (B == SH_ESC) {
      mShEsc = TRUE;
      continue;
    } else if ((B == 0x11) || (B == 0x13)) {
      continue;
    }
    if (!mShInPkt) {
      mShGarbage++;
      continue;
    }
    if (mShPktLen >= sizeof (mShPkt)) {
      mShInPkt = FALSE;
      continue;
    }
    mShPkt[mShPktLen++] = B;
  }
}

// ---- SSI frames
STATIC BOOLEAN
ShSsiRx (VOID)
{
  UINT16  Len, Len2;
  ZeroMem (mShTx, 3);
  mShTx[0] = 0x50;
  if (!ShXfer (3)) {
    return FALSE;
  }
  mShStatus = mShRx[0];
  Len = (UINT16)(mShRx[1] | (mShRx[2] << 8));
  if (Len == 0) {
    Len = 254;                                    // read anyway (Samsung's bcm_ssi_rx)
  }
  Len = MIN (Len, SH_FRAME - 3);
  ZeroMem (mShTx, (UINTN)Len + 3);
  mShTx[0] = 0x50;
  if (!ShXfer ((UINT32)Len + 3)) {
    return FALSE;
  }
  mShStatus = mShRx[0];
  Len2 = (UINT16)(mShRx[1] | (mShRx[2] << 8));
  Len = MIN (Len, Len2);
  ShLogFrame (L"rx", mShRx, (UINTN)Len + 3);
  ShFeed (mShRx + 3, Len);
  return TRUE;
}

STATIC BOOLEAN
ShSsiTx (CONST UINT8 *P, UINTN M)
{
  UINT8   Pending[SH_FRAME];
  UINTN   Left = M, t;
  UINT16  NRead, Taken;

  if (M > SH_FRAME - 8) {
    return FALSE;
  }
  CopyMem (Pending, P, M);
  for (t = 0; (t < 3) && (Left > 0); t++) {
    mShTx[0] = 0x58;
    mShTx[1] = (UINT8)Left;
    mShTx[2] = (UINT8)(Left >> 8);
    CopyMem (mShTx + 3, Pending, Left);
    mShTx[3 + Left] = 0;
    mShTx[4 + Left] = 0;
    if (!ShXfer ((UINT32)Left + 5)) {
      return FALSE;
    }
    ShLogFrame (L"tx", mShTx, Left + 5);
    mShStatus = mShRx[0];
    NRead = (UINT16)(mShRx[1] | (mShRx[2] << 8));
    Taken = (UINT16)(mShRx[3 + Left] | (mShRx[4 + Left] << 8));
    if (NRead > 0) {
      ShFeed (mShRx + 3, MIN (NRead, Left));
    }
    if (Taken >= Left) {
      return TRUE;
    }
    CopyMem (Pending, Pending + Taken, Left - Taken);
    Left -= Taken;
  }
  return Left == 0;
}

STATIC BOOLEAN
ShPayAck (VOID)
{
  UINT8  D[16] = { 0 }, B[40];
  UINTN  n;
  if (!mShAckWant) {
    return TRUE;
  }
  mShAckWant = FALSE;
  D[0] = mShRxSeq;
  D[2] = mShAckRel;
  D[3] = mShAckRel;
  mShUnacked = 0;
  n = ShBuild (B, mShTxSeq++, (UINT16)(BIT0 | mShAckFlags), D, NULL, 0);
  return ShSsiTx (B, n);
}

// an exchange: MCU_REQ up, 1 ms, what the hub has (HOST_REQ), our bytes, MCU_REQ down
STATIC BOOLEAN
ShExchange (CONST UINT8 *P, UINTN N)
{
  BOOLEAN  Ok = TRUE;
  UINTN    At, Chunk, Frames = 0;

  ShOut (SH_GPB0, 5, 1);
  gBS->Stall (1000);
  while (Ok && ShPin (SH_GPA1, 7) && (Frames++ < 64)) {
    Ok = ShSsiRx () && ShPayAck ();
  }
  for (At = 0; Ok && (At < N); At += Chunk) {
    Chunk = MIN (N - At, SH_FRAME - 16);
    Ok = ShSsiTx (P + At, Chunk) && ShPayAck ();
    while (Ok && ShPin (SH_GPA1, 7) && (Frames++ < 64)) {
      Ok = ShSsiRx () && ShPayAck ();
    }
  }
  ShOut (SH_GPB0, 5, 0);
  return Ok;
}

// read what the hub has for Ms milliseconds, or until *Done
STATIC VOID
ShPump (UINT32 Ms, BOOLEAN *Done)
{
  UINT32  i;
  for (i = 0; i < Ms * 2; i++) {
    if ((Done != NULL) && *Done) {
      return;
    }
    if (ShPin (SH_GPA1, 7)) {
      ShExchange (NULL, 0);
    } else {
      gBS->Stall (500);
    }
  }
}

STATIC BOOLEAN
ShSend (UINT16 Flags, CONST UINT8 *Payload, UINT16 Size, BOOLEAN Reliable)
{
  STATIC UINT8  S[2 * SH_TLMAX + 64];
  UINT8         D[16] = { 0 };
  UINTN         n;

  if (!(Flags & BIT8)) {
    if (mShUnacked > 0) {
      Flags |= BIT0;
      D[0] = mShRxSeq;
      mShUnacked = 0;
    }
    if (Reliable) {
      Flags |= BIT1;
      D[1] = mShTxRel;
    }
  }
  n = ShBuild (S, mShTxSeq++, Flags, D, Payload, Size);
  return ShExchange (S, n);
}

STATIC BOOLEAN
ShSendReliable (CONST UINT8 *Payload, UINT16 Size)
{
  UINT8   Rel = mShTxRel;
  UINT32  t, i;

  for (t = 0; t < 10; t++) {
    mShRelAckSeen = FALSE;
    mShRelNacked = FALSE;
    mShTxRel = Rel;
    if (!ShSend (0, Payload, Size, TRUE)) {
      continue;
    }
    for (i = 0; i < 2500; i++) {                  // 500 ms
      if (mShRelAckSeen && (mShRelAcked == Rel)) {
        mShTxRel = (UINT8)(Rel + 1);
        return TRUE;
      }
      if (mShRelNacked) {
        break;
      }
      if (ShPin (SH_GPA1, 7)) {
        ShExchange (NULL, 0);
      } else {
        gBS->Stall (200);
      }
    }
  }
  mShTxRel = (UINT8)(Rel + 1);
  return FALSE;
}

// ---- RPCs
STATIC UINTN
ShNum (CONST UINT8 *P, UINTN N, UINT16 *V)
{
  if (N < 1) {
    return 0;
  }
  if (P[0] < 0x80) {
    *V = P[0];
    return 1;
  }
  if (N < 2) {
    return 0;
  }
  *V = (UINT16)(((P[0] & 0x7F) << 8) | P[1]);
  return 2;
}

STATIC UINTN
ShRpcPut (UINT8 *Out, UINT16 Id, CONST UINT8 *Data, UINT16 Len)
{
  UINTN  n = 0;
  if (Id < 0x80) { Out[n++] = (UINT8)Id; } else { Out[n++] = (UINT8)(0x80 | (Id >> 8)); Out[n++] = (UINT8)Id; }
  if (Len < 0x80) { Out[n++] = (UINT8)Len; } else { Out[n++] = (UINT8)(0x80 | (Len >> 8)); Out[n++] = (UINT8)Len; }
  CopyMem (Out + n, Data, Len);
  return n + Len;
}

STATIC UINT32 Le32 (CONST UINT8 *P) { return (UINT32)P[0] | ((UINT32)P[1] << 8) | ((UINT32)P[2] << 16) | ((UINT32)P[3] << 24); }

STATIC VOID
ShRpcs (CONST UINT8 *P, UINTN N)
{
  UINTN   At = 0, k;
  UINT16  Id, Len;
  while (At < N) {
    if ((k = ShNum (P + At, N - At, &Id)) == 0) return;
    At += k;
    if ((k = ShNum (P + At, N - At, &Len)) == 0) return;
    At += k;
    if (At + Len > N) return;
    if ((Id == 0x03) && (Len >= 12)) {           // VERSION: asic, rom, patch level
      mShVer[0] = Le32 (P + At); mShVer[1] = Le32 (P + At + 4); mShVer[2] = Le32 (P + At + 8);
      mShVerSeen = TRUE;
    } else if ((Id == 0x19) || (Id == 0x402)) {   // the hub's log text
      CHAR8  T[100];
      UINTN  m = MIN ((UINTN)Len > 2 ? Len - 2 : 0, sizeof (T) - 1);
      CopyMem (T, P + At + 2, m);
      T[m] = 0;
      Log (L"shub: hub log: %a\n", T);
    } else {
      Log (L"shub: RPC %x, %u bytes\n", Id, Len);
    }
    At += Len;
  }
}

STATIC BOOLEAN
ShVersion (CONST CHAR16 *Who)
{
  STATIC CONST UINT8  Req[2] = { 0x00, 0x00 };
  UINT32              t;
  mShVerSeen = FALSE;
  for (t = 0; t < 5; t++) {
    if (!ShSendReliable (Req, 2)) {
      Log (L"shub: %s: the version request not acknowledged (try %u)\n", Who, t + 1);
    }
    ShPump (250, &mShVerSeen);
    if (mShVerSeen) {
      Log (L"shub: %s: ASIC %08x, ROM %08x, patch level %08x\n", Who, mShVer[0], mShVer[1], mShVer[2]);
      return TRUE;
    }
  }
  Log (L"shub: %s: no version\n", Who);
  return FALSE;
}

STATIC BOOLEAN
ShSync (CONST CHAR16 *Who)
{
  UINT8   Burst[36];
  UINT32  a, s;
  SetMem (Burst, sizeof (Burst), 0x80);
  mShSynced = FALSE;
  for (a = 0; a < 5; a++) {
    ShExchange (Burst, sizeof (Burst));           // the autobaud burst
    ShPump (100, NULL);
    for (s = 1; s <= 6; s++) {
      UINT8  Req[2] = { 0, (UINT8)s };            // "sequence request", attempt s
      ShSend (BIT8 | BIT9, Req, 2, FALSE);
      ShPump (100, &mShSynced);
      if (mShSynced) {
        return TRUE;
      }
    }
    Log (L"shub: %s: no sync answer (try %u; %u bytes read, %u packets, %u refused, %u garbage; status %02x, HOST_REQ %u, MCU_RESP %u)\n",
         Who, a + 1, mShBytesIn, mShPackets, mShBadPkt, mShGarbage, mShStatus, ShPin (SH_GPA1, 7), ShPin (SH_GPM19, 0));
  }
  return FALSE;
}

STATIC
VOID
ShubTest (
  IN CONST CHAR8  *Mode,
  IN BOOLEAN      Ipc
  )
{
  UINT8               Ldo = 0;
  UINTN               Step = AsciiStrStr (Mode, "shub1") ? 1 : AsciiStrStr (Mode, "shub2") ? 2 : AsciiStrStr (Mode, "shub3") ? 3 : 4;
  EFI_FILE_PROTOCOL   *Fw = NULL;
  UINT8               *Patch = NULL;
  UINTN               Size = 0, At, Sent = 0, Records = 0;

  Log (L"--- sensor hub test (step %u) ---\n", Step);
  if (!MapIo (SH_SPI, 0x1000, L"SPI14") || !MapIo (SH_USI_MODE & ~0xFFFULL, 0x1000, L"USI14 mode") ||
      !MapIo (SH_CMU_PERIC0, 0x4000, L"CMU_PERIC0") || !MapIo (SH_CMU_TOP, 0x4000, L"CMU_TOP") ||
      !MapIo (SH_PERIC0_PIN, 0x1000, L"PERIC0 pinctrl") || !MapIo (SH_PERIC1_PIN, 0x1000, L"PERIC1 pinctrl") ||
      !MapIo (SH_ALIVE_PIN, 0x1000, L"ALIVE pinctrl") || !MapIo (SH_CMGP_PIN, 0x1000, L"CMGP pinctrl"))
  {
    return;
  }
  // 1. what is on
  if (Ipc) {
    mPmicChannel = S2MPS19_SPEEDY;
    PmicRead (S2MPS19_PMIC, 0x5A, &Ldo);
  }
  Log (L"shub: 1: LDO21M (vdd_mcu_1p8) CTRL %02x; CMU_TOP PERIC0_IP gate %08x; USI14 mux %08x div %08x gates %08x %08x %08x qch %08x; USI mode %x\n",
       Ldo, R32 (SH_CMU_TOP + 0x20D0), R32 (SH_CMU_PERIC0 + 0x690), R32 (SH_CMU_PERIC0 + 0x1820), R32 (SH_CMU_PERIC0 + 0x20D8),
       R32 (SH_CMU_PERIC0 + 0x2084), R32 (SH_CMU_PERIC0 + 0x20A4), R32 (SH_CMU_PERIC0 + 0x3058), R32 (SH_USI_MODE));
  Log (L"shub: 1: pins: gpp3 CON %08x; NSTDBY gpp6-3 %u, MCU_REQ gpb0-5 %u, MCU_RESP gpm19-0 %u, HOST_REQ gpa1-7 %u, AP_SLEEP gpa0-5 %u\n",
       R32 (SH_GPP3), ShPin (SH_GPP6, 3), ShPin (SH_GPB0, 5), ShPin (SH_GPM19, 0), ShPin (SH_GPA1, 7), ShPin (SH_GPA0, 5));
  if ((R32 (SH_CMU_TOP + 0x20D0) & BIT20) && !(R32 (SH_CMU_TOP + 0x20D0) & BIT21)) {
    Log (L"shub: 1: PERIC0's IP clock is gated: stopping\n");
    return;
  }
  if (Step < 2) {
    return;
  }
  // 2. power (LDO21M 1.8 V: voltage code 0x2C, enable 7:6) and the SPI, the hub out of standby
  if (!Ipc || ((Ldo & 0x3F) != 0x2C)) {
    Log (L"shub: 2: LDO21M's voltage code %02x is not 1.8 V's 0x2C (or no ACPM): stopping\n", Ldo & 0x3F);
    return;
  }
  if ((Ldo & 0xC0) != 0xC0) {
    PmicWrite (S2MPS19_PMIC, 0x5A, (UINT8)(Ldo | 0xC0));
    PmicRead (S2MPS19_PMIC, 0x5A, &Ldo);
  }
  Log (L"shub: 2: LDO21M now %02x\n", Ldo);
  gBS->Stall (20000);
  ShSpiSetup ();
  ShPull (SH_GPM19, 0, 0);
  GpioFunc (SH_GPM19, 0, 0);                      // MCU_RESP input
  ShOut (SH_GPB0, 5, 0);                          // MCU_REQ low
  ShPull (SH_GPA1, 7, 1);
  GpioFunc (SH_GPA1, 7, 0);                       // HOST_REQ input, pull-down
  ShOut (SH_GPA0, 5, 1);                          // AP_SLEEP high: the AP runs
  ShOut (SH_GPP6, 3, 0);                          // NSTDBY low 20 ms, then high: the chip starts in its ROM
  gBS->Stall (20000);
  ShOut (SH_GPP6, 3, 1);
  gBS->Stall (50000);
  Log (L"shub: 2: SPI up (USI14 div %08x, USI mode %x); HOST_REQ %u, MCU_RESP %u\n", R32 (SH_CMU_PERIC0 + 0x1820), R32 (SH_USI_MODE),
       ShPin (SH_GPA1, 7), ShPin (SH_GPM19, 0));
  ShOut (SH_GPB0, 5, 1);
  gBS->Stall (1000);
  ShSsiRx ();
  ShOut (SH_GPB0, 5, 0);
  Log (L"shub: 2: the first read: status %02x, %u bytes, SPI errors %u\n", mShStatus, mShBytesIn, mShSpiErr);
  if (Step < 3) {
    goto Off;
  }
  // 3. the ROM: autobaud, sync, version
  if (!ShSync (L"3") || !ShVersion (L"3 (ROM)")) {
    goto Off;
  }
  if (Step < 4) {
    goto Off;
  }
  // 4. the patch: \r8s-shub.bin, records [0xF1][u16 n][u32 address][data], each one WRITE_MEM (0x05), reliable
  if ((mRoot == NULL) || EFI_ERROR (mRoot->Open (mRoot, &Fw, L"\\r8s-shub.bin", EFI_FILE_MODE_READ, 0))) {
    Log (L"shub: 4: no \\r8s-shub.bin on the ESP (Probe-Wifi.ps1 copies D:\\woa\\fw-sensors\\bcm_sensorhub_a1.bin)\n");
    goto Off;
  }
  Size = 512 * 1024;
  Patch = AllocatePool (Size);
  if (Patch == NULL) {
    Fw->Close (Fw);
    goto Off;
  }
  Fw->Read (Fw, &Size, Patch);
  Fw->Close (Fw);
  Log (L"shub: 4: the patch: %u bytes\n", Size);
  for (At = 0; At + 3 <= Size; ) {
    UINT16  N = (UINT16)(Patch[At + 1] | (Patch[At + 2] << 8));
    UINT8   Pay[SH_TLMAX], Body[6 + 1024];
    UINTN   k;
    if ((Patch[At] != 0xF1) || (N < 4) || (N - 4 > 1024) || (At + 3 + N > Size)) {
      Log (L"shub: 4: an odd record at %u (type %02x, %u bytes): stopping\n", At, Patch[At], N);
      goto Off;
    }
    CopyMem (Body, Patch + At + 3, 4);            // address
    Body[4] = (UINT8)(N - 4);
    Body[5] = (UINT8)((N - 4) >> 8);
    CopyMem (Body + 6, Patch + At + 7, N - 4);
    k = ShRpcPut (Pay, 0x05, Body, (UINT16)(6 + N - 4));
    Records++;
    if (!ShSendReliable (Pay, (UINT16)k)) {
      Log (L"shub: 4: write %u (%08x, %u bytes) not acknowledged: stopping\n", Records, Le32 (Patch + At + 3), N - 4);
      goto Off;
    }
    Sent++;
    At += 3 + N;
  }
  Log (L"shub: 4: all %u writes sent; starting it at %08x\n", Sent, SH_PATCH_ENTRY);
  {
    UINT8  Entry[4] = { (UINT8)SH_PATCH_ENTRY, (UINT8)(SH_PATCH_ENTRY >> 8), (UINT8)(SH_PATCH_ENTRY >> 16), (UINT8)(SH_PATCH_ENTRY >> 24) };
    UINT8  Pay[16];
    UINTN  k = ShRpcPut (Pay, 0x2E, Entry, 4);
    ShSend (0, Pay, (UINT16)k, FALSE);
  }
  gBS->Stall (40000);
  mShTxSeq = mShTxRel = mShRxSeq = mShRxRel = 0;
  mShRxRelAny = FALSE;
  mShInPkt = mShEsc = FALSE;
  if (ShSync (L"4 (patch)")) {
    ShVersion (L"4 (patch)");
  }
  ShPump (500, NULL);                             // what the hub's firmware says first (its log)

Off:
  Log (L"shub: done: %u bytes read, %u packets, %u refused, %u garbage, SPI errors %u; the hub back in standby\n",
       mShBytesIn, mShPackets, mShBadPkt, mShGarbage, mShSpiErr);
  ShOut (SH_GPP6, 3, 0);
  ShOut (SH_GPB0, 5, 0);
  if (Patch != NULL) {
    FreePool (Patch);
  }
}

STATIC
VOID
SndTest (
  IN BOOLEAN  Ipc
  )
{
  STATIC CONST INT16    Tone[48] = {
    0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249, 3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995, 1638,
    1254, 848, 428, 0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249, -3277, -3249, -3165, -3028,
    -2838, -2600, -2317, -1995, -1639, -1254, -848, -428,
  };
  EFI_PHYSICAL_ADDRESS  Buf = 0xFFFFFFFF;
  INT16                 *Pcm;
  UINT32                i, St, Pos[6], Vol;
  BOOLEAN               Top, Bot;
  CONST UINT32          Below = 24 * 8;                              // 24 dB under the amplifiers' full level

  Log (L"--- sound test ---\n");
  if (!SndPowerClocks (Ipc)) {
    return;
  }

  // 4. the DMA ring (below 4 GB, ABOX's SysMMU off so it is read by physical address)
  if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, EFI_SIZE_TO_PAGES (SND_RING_BYTES), &Buf))) {
    Log (L"no buffer\n");
    return;
  }
  Pcm = (INT16 *)(UINTN)Buf;
  for (i = 0; i < SND_RING_FRAMES; i++) {
    Pcm[2 * i] = Pcm[2 * i + 1] = Tone[i % 48];
  }
  WriteBackDataCacheRange (Pcm, SND_RING_BYTES);

  // 5. ABOX: the stock kernel's playback register set, UAIF2 4 x 32 bit, RDMA3 on our ring
  Log (L"ABOX IP %x version %x; SysMMU CTRL %x CTRL_VM %x\n", R32 (SND_ABOX), R32 (SND_ABOX + 4), R32 (SND_MMU), R32 (SND_MMU + 0x8000));
  if ((R32 (SND_MMU) & 7) || (R32 (SND_MMU + 0x8000) & 1)) {
    W32 (SND_MMU + 0x8000, 0);
    W32 (SND_MMU, 0);
    Log (L"SysMMU turned off\n");
  }
  W32 (SND_ABOX + 0x10, 1);                                          // SYSPOWER_CTRL: DRAM on
  SndWait (SND_ABOX + 0x14, 1, 1, 10000);
  W32 (SND_RDMA (0), R32 (SND_RDMA (0)) & ~1U);
  W32 (SND_UAIF_CTRL0, R32 (SND_UAIF_CTRL0) & ~1U);
  for (i = 0; i < ARRAY_SIZE (mSndRegOff); i++) {
    W32 (SND_ABOX + mSndRegOff[i], mSndRegVal[i]);
  }
  W32 (SND_ABOX + 0x290, 0);                                         // SIFS_CNT0 (UAIF master)
  W32 (SND_ABOX + 0x40, (R32 (SND_ABOX + 0x40) & ~(0xFU << 8)) | (1U << 8));   // ROUTE_CTRL0: UAIF2 from SIFS0
  SndDiv (0x1834, 0x1FF, 11);                                        // UAIF2 6.144 MHz
  W32 (SND_UAIF_CTRL0, (R32 (SND_UAIF_CTRL0) & ~(BIT2 | BIT0)) | BIT2 | BIT0);
  W32 (SND_UAIF_CTRL1, 0x1BCDF7DF);                                  // DSP_A, 4 slots x 32 bits
  for (i = 0; i < 4; i++) {                                          // gpb1-0..3: aud-i2s2 (function 2, no pull)
    GpioFunc (SND_GPB1, i, 2);
    W32 (SND_GPB1 + 8, R32 (SND_GPB1 + 8) & ~(0xFU << (i * 4)));
  }
  W32 (SND_RDMA (0x18), 0x800000);
  W32 (SND_RDMA (0x1C), 0x10000);
  W32 (SND_RDMA (0x24), 0x3);
  W32 (SND_RDMA (0x00), (((1U << 3) | 1U) << 8) | (4U << 19));      // 16-bit stereo, burst 4
  W32 (SND_RDMA (0x08), (UINT32)Buf);
  W32 (SND_RDMA (0x0C), (UINT32)Buf + SND_RING_BYTES);
  W32 (SND_RDMA (0x10), 4096);
  W32 (SND_RDMA (0x14), (UINT32)Buf);
  Log (L"ABOX routed: ROUTE0 %x UAIF2 %x %x; RDMA3 ring %lx\n", R32 (SND_ABOX + 0x40), R32 (SND_UAIF_CTRL0), R32 (SND_UAIF_CTRL1), Buf);

  // 6. the amplifiers
  GpioOut (SND_GPB2, 4, 0);
  GpioOut (SND_GPB2, 5, 0);
  gBS->Stall (2000);
  GpioOut (SND_GPB2, 4, 1);
  GpioOut (SND_GPB2, 5, 1);
  gBS->Stall (3000);
  I2cLine (I2C_SCL, TRUE);
  I2cLine (I2C_SDA, TRUE);
  Log (L"I2C lines: SCL %u SDA %u (both should be 1)\n", (R32 (SND_GPP4 + 4) >> I2C_SCL) & 1, (R32 (SND_GPP4 + 4) >> I2C_SDA) & 1);
  Top = AmpPrepare (0x41, 0);
  Bot = AmpPrepare (0x40, 1);
  if (!Top && !Bot) {
    Log (L"no amplifier: stopping\n");
    return;
  }

  // 7. start: UAIF2, RDMA3; does the DMA move?
  W32 (SND_UAIF_CTRL0, R32 (SND_UAIF_CTRL0) | 1);
  W32 (SND_RDMA (0), R32 (SND_RDMA (0)) | 1);
  for (i = 0; i < 6; i++) {
    gBS->Stall (5000);
    St = R32 (SND_RDMA (0x30));
    Pos[i] = ((((St >> 12) & 0xFFFF) << 4) + (St & 0xFFF)) % SND_RING_BYTES / 4;
  }
  Log (L"RDMA3 CTRL0 %x STATUS %x; frames %u %u %u %u %u %u; UAIF2 STATUS %x\n", R32 (SND_RDMA (0)), St,
       Pos[0], Pos[1], Pos[2], Pos[3], Pos[4], Pos[5], R32 (SND_UAIF_STATUS));

  // 8. the amplifiers up, the volume, 3 s of tone, then all off
  Vol = (UINT32)(-(INT32)Below) & 0x7FF;
  if (Top && AmpUp (0x41)) {
    AmpUpd (0x41, 0x6000, 0x7FFU << 3, Vol << 3);
  }
  if (Bot && AmpUp (0x40)) {
    AmpUpd (0x40, 0x6000, 0x7FFU << 3, Vol << 3);
  }
  Log (L"playing 3 s of 1 kHz (-20 dBFS, amplifiers 24 dB under full) ...\n");
  gBS->Stall (3000000);
  St = R32 (SND_RDMA (0x30));
  Log (L"after 3 s: RDMA3 STATUS %x UAIF2 STATUS %x\n", St, R32 (SND_UAIF_STATUS));
  if (Top) {
    AmpDown (0x41);
  }
  if (Bot) {
    AmpDown (0x40);
  }
  W32 (SND_RDMA (0), R32 (SND_RDMA (0)) & ~1U);
  W32 (SND_UAIF_CTRL0, R32 (SND_UAIF_CTRL0) & ~1U);
  gBS->FreePages (Buf, EFI_SIZE_TO_PAGES (SND_RING_BYTES));
  Log (L"sound test done\n");
}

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
  CHAR8       Mode[128];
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

  if (AsciiStrStr (Mode, "sndtest") != NULL) {
    SndTest (Ipc);
    goto Done;
  }
  if (AsciiStrStr (Mode, "shubtest") != NULL) {
    ShubTest (Mode, Ipc);
    goto Done;
  }
  if (AsciiStrStr (Mode, "camtest") != NULL) {
    Log (L"--- camera test ---\n");
    mCamMode = Mode;
    CamTest (Ipc);
    goto Done;
  }
  if (AsciiStrStr (Mode, "nogpu") != NULL) {
    GpuClockLog ();
    GpuOff ();                          // rescue: no GPU0 device, Windows keeps Basic Display
    if (mQuiet) {
      Print (L"GPU: off\n");
    }
  } else if ((AsciiStrStr (Mode, "boot") != NULL) && (AsciiStrStr (Mode, "gpu") == NULL)) {
    GpuClockLog ();                     // read only: what the bootloader left the GPU at
  }
  if (AsciiStrStr (Mode, "dputest") != NULL) {
    Log (L"--- display direct-flip test ---\n");
    DpuTest ();
    goto Done;
  }
  if ((AsciiStrStr (Mode, "boot") != NULL) || (AsciiStrStr (Mode, "dpu") != NULL)) {
    DpuDump (TRUE);                     // the display pipeline, and its D-TZPC restored (r8sgpu flips)
  }
  if ((AsciiStrStr (Mode, "gpu") != NULL) && (AsciiStrStr (Mode, "nogpu") == NULL)) {
    // "gputest" (once) or "... gpu" in the boot mode: G3D domain on and left on for Windows' r8sgpu.
    Log (L"--- GPU power for Windows ---\n");
    mGpuMode = Mode;
    mGpuOk   = GpuOn (Ipc);
    Log (L"GPU: %a\n", mGpuOk ? "ready" : "FAILED");
    if (mQuiet) {
      Print (L"GPU: %a\n", mGpuOk ? "ready" : "failed");
    }
    if (AsciiStrStr (Mode, "gputest") != NULL) {
      goto Done;
    }
  }
  if (mBootMode && (AsciiStrStr (Mode, "campower") != NULL)) {
    BOOLEAN  CamOk = CamPowerForWindows (Ipc);
    Log (L"cameras: %a\n", CamOk ? "powered for Windows" : "FAILED");
    if (mQuiet) {
      Print (L"Cameras: %a\n", CamOk ? "powered" : "failed");
    }
  }
  if (mBootMode) {
    // "nolog" (Probe-Wifi.ps1 -NoLog): the DSDT hides WLOG (r8slog.sys) while the region's last word is "NLOG".
    // Written every boot, so it goes away again without the word.
    if (MapIo (0xFDF0F000, 0x1000, L"Windows Log flag")) {
      MmioWrite32 (0xFDF0FFFC, (AsciiStrStr (Mode, "nolog") != NULL) ? 0x474F4C4E : 0);
      WriteBackDataCacheRange ((VOID *)(UINTN)0xFDF0FFC0, 64);
      Log (L"WLOG (r8slog.sys): %a\n", (AsciiStrStr (Mode, "nolog") != NULL) ? "hidden from Windows (nolog)" : "shown");
    }
  }
  if (mBootMode && Ipc) {
    Log (L"--- clocks for Windows ---\n");
    ClockSetup (Mode);
  }
  if (mBootMode) {
    // Every boot: the audio block powered and clocked for Windows' r8saudio (it does ABOX and the amplifiers).
    Log (L"--- sound power/clocks for Windows ---\n");
    {
      BOOLEAN  SndOk = SndPowerClocks (Ipc);
      Log (L"sound: %a\n", SndOk ? "ready" : "FAILED");
      if (SndOk && (AsciiStrStr (Mode, "micpower") != NULL)) {
        Log (L"mic: %a\n", MicPowerForWindows () ? "powered for Windows" : "FAILED");
      }
    }
  }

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
