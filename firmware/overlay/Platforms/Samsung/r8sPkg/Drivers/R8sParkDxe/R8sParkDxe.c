/** @file
  R8sParkDxe - Windows on more than one core of the Exynos 990, through the ACPI
  Multiprocessor Parking Protocol.

  Windows starts secondary cores with PSCI CPU_ON and a context id. Samsung's EL3
  starts the core but does not hand over the context id, so every Windows
  secondary dies on entry (CPUs 1-7: code 10). The exynos-woa project
  (github.com/ilyatbn/exynos-woa, notes/m14-smp.md) got around this on the
  Exynos 9810 (Galaxy S9) and 9820 (Galaxy S10e) by having the firmware start the
  cores itself, park each one in a polling stub in its own mailbox page, and tell
  Windows through the MADT (GICC ParkingProtocolVersion 1 + ParkedAddress) to
  release them there. This driver does the same for the Exynos 990:

    - At ReadyToBoot (once), one 4 KiB page per core in R8S_PARK_MASK, below 4 GiB,
      EfiReservedMemoryType; the stub at +0x800.
    - One core at a time: PSCI CPU_ON (0xC4000003, SMC), then wait up to 2 s for
      the core's alive mark. (On the 9820, CPU_ON calls sent back to back only
      started the last core.)
    - Patch the installed MADT: parked cores get version 1 + their mailbox; every
      other enabled secondary is disabled, so Windows never tries PSCI on it.
    - The FADT keeps PSCI_COMPLIANT (the Galaxy S9 combination): Windows uses the
      mailbox for parked GICCs and still restarts through PSCI/r8slog.

  R8S_PARK_MASK: bit n = n-th GICC in the MADT. Default 0x3E: the three other
  Cortex-A55s and the two Cortex-A76s. The two Mongoose M5 cores (GICC 6, 7) are
  left out: on the 9820 the big Mongoose cores start but Windows dies once it
  uses them. To try them without rebuilding, put \r8s-cores.cfg on the ESP
  (Set-Cores.ps1): "8" (mask 0xFE), "6" (0x3E) or a hex mask, optionally followed
  by "once": the file is then deleted as it is read, so if Windows dies on those
  cores the next boot is back to the default.

  Each started core records its ID registers in its mailbox before the alive mark;
  the log lists the boot core's and, for every other core, those that differ (a
  feature the boot core has and another core lacks is a likely reason for Windows
  to die on that core). The log also goes to \r8s-park.txt on the ESP.

  What happened is kept in the volatile variable R8sPark (gR8sParkVarGuid, text),
  which R8sDiag prints, and in DEBUG output.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/ArmLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/TimerLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>
#include <Guid/FileInfo.h>
#include <Guid/Acpi.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/Acpi.h>

// build.sh builds Mu-<device>.img with 0x3E (6 cores) and the experimental
// Mu-<device>-8cores.img with 0xFE (all 8; Windows still stops with 0x3E on them).
#ifndef R8S_PARK_MASK
#define R8S_PARK_MASK  0x3E
#endif

#define PSCI_CPU_ON_64      0xC4000003u
#define MAX_GICC            16
#define GICC_TYPE           0x0B
#define GICC_FLAGS          12          // UINT32, bit 0 = enabled
#define GICC_PARK_VERSION   16          // UINT32
#define GICC_PARKED_ADDR    24          // UINT64
#define GICC_MPIDR          68          // UINT64
#define MADT_FIRST_ENTRY    44

#define MB_PROCESSOR_ID     0x000
#define MB_JUMP_ADDRESS     0x008
#define MB_STUB             0x800
#define MB_MARK             0xFE0
#define MB_EL               0xFE8
#define MB_MPIDR            0xFF0
#define PARK_MARK           0x5A5ABEEFu
#define PARK_WAIT_US        2000000
#define PARK_WAIT_STEP_US   1000

#define MB_IDS              0xF00
#define ID_COUNT            13

extern VOID   R8sParkIdRegs (UINT64 *Out);
extern UINT8  R8sParkStub[];
extern UINT8  R8sParkStubEnd[];

//
// {6F2B8E57-3C41-4D9A-B1E0-7A5C93D2F4A8}
//
STATIC EFI_GUID  gR8sParkVarGuid = { 0x6F2B8E57, 0x3C41, 0x4D9A, { 0xB1, 0xE0, 0x7A, 0x5C, 0x93, 0xD2, 0xF4, 0xA8 } };

STATIC EFI_EVENT  mReadyToBootEvent;
STATIC BOOLEAN    mDone;
STATIC CHAR8      mLog[8192];
STATIC UINT32     mMask = R8S_PARK_MASK;
STATIC BOOLEAN    mRealMpidr;               // "real" in r8s-cores.cfg: MADT MPIDRs = what the cores read
STATIC BOOLEAN    mNoKpatch;                // "nokpatch" in r8s-cores.cfg: no in-memory kernel patch
STATIC BOOLEAN    mNoEff;                   // "noeff" in r8s-cores.cfg: leave the GICC efficiency classes at 0
STATIC UINT64     mBootIds[ID_COUNT];

STATIC CONST CHAR8  *mIdNames[ID_COUNT] = {
  "MIDR", "REVIDR", "PFR0", "PFR1", "DFR0", "ISAR0", "ISAR1", "MMFR0", "MMFR1", "MMFR2", "CTR", "DCZID", "CLIDR"
};
STATIC UINTN      mLogLen;

STATIC VOID ArmK8Patch (VOID);

STATIC
VOID
ParkLog (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  UINTN    n;

  if (mLogLen >= sizeof (mLog) - 1) {
    return;
  }

  VA_START (Marker, Format);
  n = AsciiVSPrint (mLog + mLogLen, sizeof (mLog) - mLogLen, Format, Marker);
  VA_END (Marker);
  DEBUG ((DEBUG_WARN, "R8sPark: %a", mLog + mLogLen));
  mLogLen += n;
}

STATIC
UINT32
Rd32 (
  IN UINTN  Address
  )
{
  InvalidateDataCacheRange ((VOID *)Address, sizeof (UINT32));
  return *(volatile UINT32 *)Address;
}

STATIC
UINT64
Rd64 (
  IN UINTN  Address
  )
{
  InvalidateDataCacheRange ((VOID *)Address, sizeof (UINT64));
  return *(volatile UINT64 *)Address;
}

STATIC
EFI_ACPI_DESCRIPTION_HEADER *
FindTable (
  IN UINT32  Signature
  )
{
  EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp = NULL;
  EFI_ACPI_DESCRIPTION_HEADER                   *Xsdt;
  UINTN                                         Count, Index;
  UINT64                                        Entry;

  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gEfiAcpi20TableGuid, (VOID **)&Rsdp)) || (Rsdp == NULL) ||
      (Rsdp->XsdtAddress == 0))
  {
    return NULL;
  }

  Xsdt  = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Rsdp->XsdtAddress;
  Count = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
  for (Index = 0; Index < Count; Index++) {
    Entry = ReadUnaligned64 ((UINT64 *)((UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER) + Index * sizeof (UINT64)));
    if ((Entry != 0) && (((EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Entry)->Signature == Signature)) {
      return (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)Entry;
    }
  }

  return NULL;
}

//
// The ESP: the FAT file system with \EFI on it (the first one, if several).
//
STATIC
EFI_FILE_PROTOCOL *
FindEspRoot (
  VOID
  );

//
// At ReadyToBoot of a direct Windows boot, the boot manager may not have connected
// every partition yet: if no file system has \EFI, connect all block devices and look
// again.
//
STATIC
EFI_FILE_PROTOCOL *
OpenEspRoot (
  VOID
  )
{
  EFI_FILE_PROTOCOL  *Root;
  EFI_HANDLE         *Handles;
  UINTN              Count, Index;

  Root = FindEspRoot ();
  if (Root != NULL) {
    return Root;
  }

  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; Index < Count; Index++) {
      gBS->ConnectController (Handles[Index], NULL, NULL, TRUE);
    }

    FreePool (Handles);
  }

  Root = FindEspRoot ();
  ParkLog ("ESP %a after connecting the block devices\n", Root != NULL ? "found" : "still not found");
  return Root;
}

STATIC
EFI_FILE_PROTOCOL *
FindEspRoot (
  VOID
  )
{
  EFI_HANDLE                       *Handles;
  UINTN                            Count, Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root, *Dir;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    return NULL;
  }

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root)))
    {
      continue;
    }

    if (!EFI_ERROR (Root->Open (Root, &Dir, L"\\EFI", EFI_FILE_MODE_READ, 0))) {
      Dir->Close (Dir);
      FreePool (Handles);
      return Root;
    }

    Root->Close (Root);
  }

  FreePool (Handles);
  return NULL;
}

//
// \r8s-cores.cfg: "8", "6" or a hex mask ("0xFE"), then optionally "once".
//
STATIC
VOID
ReadCoresConfig (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_FILE_PROTOCOL  *F;
  CHAR8              Buf[64];
  UINTN              Size = sizeof (Buf) - 1, i;
  UINT32             Mask = 0;
  BOOLEAN            Once;

  if ((Root == NULL) || EFI_ERROR (Root->Open (Root, &F, L"\\r8s-cores.cfg", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    return;
  }

  ZeroMem (Buf, sizeof (Buf));
  if (EFI_ERROR (F->Read (F, &Size, Buf))) {
    Size = 0;
  }

  Buf[Size] = 0;
  for (i = 0; Buf[i] != 0; i++) {
    if ((Buf[i] >= 'A') && (Buf[i] <= 'Z')) {
      Buf[i] = (CHAR8)(Buf[i] - 'A' + 'a');
    } else if ((Buf[i] == '\r') || (Buf[i] == '\n') || (Buf[i] == '\t')) {
      Buf[i] = ' ';
    }
  }

  i = 0;
  while ((Buf[i] == ' ') || (Buf[i] == '\t') || (Buf[i] == '\r') || (Buf[i] == '\n') || ((UINT8)Buf[i] >= 0x80)) {
    i++;                                    // spaces, a UTF-8 BOM
  }

  if ((Buf[i] == '0') && (Buf[i + 1] == 'x')) {
    Mask = (UINT32)AsciiStrHexToUintn (Buf + i);
  } else if ((Buf[i] == '8') && ((Buf[i + 1] < '0') || (Buf[i + 1] > '9'))) {
    Mask = 0xFE;
  } else if ((Buf[i] == '6') && ((Buf[i + 1] < '0') || (Buf[i + 1] > '9'))) {
    Mask = 0x3E;
  }

  Once       = (AsciiStrStr (Buf, "once") != NULL);
  mRealMpidr = (AsciiStrStr (Buf, "real") != NULL);
  mNoKpatch  = (AsciiStrStr (Buf, "nokpatch") != NULL);
  mNoEff     = (AsciiStrStr (Buf, "noeff") != NULL);
  if (Mask != 0) {
    mMask = Mask & 0xFFFE;
  }

  ParkLog ("r8s-cores.cfg: \"%a\" -> mask 0x%x%a\n", Buf + i, mMask, Once ? " (once: file deleted)" : "");
  if (Once) {
    F->Delete (F);                          // closes it too
  } else {
    F->Close (F);
  }

  Root->Flush (Root);
}

STATIC
VOID
WriteLogFile (
  IN EFI_FILE_PROTOCOL  *Root
  )
{
  EFI_FILE_PROTOCOL  *F;
  UINTN              Size = mLogLen;

  if (Root == NULL) {
    return;
  }

  if (!EFI_ERROR (Root->Open (Root, &F, L"\\r8s-park.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
    F->Delete (F);                          // start a new file, not overwrite part of the old one
  }

  if (!EFI_ERROR (Root->Open (Root, &F, L"\\r8s-park.txt", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0))) {
    F->Write (F, &Size, mLog);
    F->Close (F);
  }

  Root->Flush (Root);
}

STATIC
VOID
LogIds (
  IN UINTN   Index,
  IN UINT64  *Ids
  )
{
  UINTN  k, Diffs = 0;

  for (k = 1; k < ID_COUNT; k++) {
    if (Ids[k] != mBootIds[k]) {
      if (Diffs++ == 0) {
        ParkLog ("  GICC %u MIDR 0x%lx differs from the boot core:", (UINT32)Index, Ids[0]);
      }

      ParkLog (" %a 0x%lx (boot 0x%lx)", mIdNames[k], Ids[k], mBootIds[k]);
    }
  }

  if (Diffs == 0) {
    ParkLog ("  GICC %u MIDR 0x%lx: other ID registers as on the boot core", (UINT32)Index, Ids[0]);
  }

  ParkLog ("\n");
}

STATIC
VOID
ParkSecondaries (
  VOID
  )
{
  EFI_ACPI_DESCRIPTION_HEADER  *Madt;
  UINT8                        *Gicc[MAX_GICC];
  UINTN                        GiccCount = 0, Offset, Index, Boot = MAX_UINTN, Parked = 0;
  UINT64                       BootMpidr, Mpidr;
  UINTN                        StubSize = (UINTN)(R8sParkStubEnd - R8sParkStub);
  EFI_PHYSICAL_ADDRESS         Page;
  EFI_STATUS                   Status;
  ARM_SMC_ARGS                 Smc;
  UINTN                        Waited;
  BOOLEAN                      Ok;

  EFI_FILE_PROTOCOL            *Root;
  UINT64                       Ids[ID_COUNT];
  UINTN                        k;

  Root = OpenEspRoot ();
  ReadCoresConfig (Root);
  R8sParkIdRegs (mBootIds);
  ParkLog ("mask=0x%x (built-in 0x%x) stub=%u B, ESP %a\n", mMask, R8S_PARK_MASK, (UINT32)StubSize, Root != NULL ? "found" : "not found");
  ParkLog ("boot core:");
  for (k = 0; k < ID_COUNT; k++) {
    ParkLog (" %a 0x%lx", mIdNames[k], mBootIds[k]);
  }

  ParkLog ("\n");

  Madt = FindTable (EFI_ACPI_6_3_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE);
  if (Madt == NULL) {
    ParkLog ("no MADT installed: nothing done\n");
    WriteLogFile (Root);
    if (Root != NULL) {
      Root->Close (Root);
    }

    return;
  }

  for (Offset = MADT_FIRST_ENTRY; Offset + 2 <= Madt->Length && GiccCount < MAX_GICC;) {
    UINT8  *Sub = (UINT8 *)Madt + Offset;

    if (Sub[1] == 0) {
      break;
    }

    if ((Sub[0] == GICC_TYPE) && (Sub[1] >= GICC_MPIDR + 8)) {
      Gicc[GiccCount++] = Sub;
    }

    Offset += Sub[1];
  }

  //
  // Processor Power Efficiency Class (GICC offset 76, ACPI 6.0): the 990's GICCs 0-3 are the Cortex-A55s, 4-5 the
  // A76s, 6-7 the Mongoose M5s. All at 0, Windows sees eight equal cores and puts the desktop compositor (dwm.exe)
  // on an A55 as readily as on a big core; with classes it keeps foreground work on the big ones. "noeff" in
  // r8s-cores.cfg leaves them at 0.
  //
  if ((GiccCount == 8) && !mNoEff) {
    STATIC CONST UINT8  Class[8] = { 0, 0, 0, 0, 1, 1, 2, 2 };
    for (Index = 0; Index < GiccCount; Index++) {
      if (Gicc[Index][1] >= 77) {
        Gicc[Index][76] = Class[Index];
      }
      ParkLog ("GICC %u: MPIDR 0x%lx, efficiency class %u\n", (UINT32)Index,
        ReadUnaligned64 ((UINT64 *)(Gicc[Index] + GICC_MPIDR)), (UINT32)Gicc[Index][76]);
    }
  }

  //
  // The boot core: its GICC MPIDR equals MPIDR_EL1's affinity bits. (On the 990 the
  // little/mid cores read 0x81000x00, MT set, core number in Aff1, while the DT and
  // the MADT number them 0x0-0x5; the 9820 port found Windows does not mind.)
  //
  BootMpidr = ArmReadMpidr () & 0xFF00FFFFFFULL;
  for (Index = 0; Index < GiccCount; Index++) {
    Mpidr = ReadUnaligned64 ((UINT64 *)(Gicc[Index] + GICC_MPIDR));
    if ((Mpidr == BootMpidr) || ((BootMpidr & 0xFF00) && (Mpidr == ((BootMpidr >> 8) & 0xFF)))) {
      Boot = Index;
      break;
    }
  }

  if (Boot == MAX_UINTN) {
    Boot = 0;
  }

  ParkLog ("%u GICC, boot core MPIDR_EL1 0x%lx = GICC %u\n", (UINT32)GiccCount, ArmReadMpidr (), (UINT32)Boot);

  for (Index = 0; Index < GiccCount; Index++) {
    UINT8  *G = Gicc[Index];

    if (Index == Boot) {
      continue;
    }

    if ((ReadUnaligned32 ((UINT32 *)(G + GICC_FLAGS)) & 1) == 0) {
      continue;
    }

    Mpidr = ReadUnaligned64 ((UINT64 *)(G + GICC_MPIDR));
    Ok    = FALSE;

    if ((mMask & (1u << Index)) != 0) {
      Page   = 0xFFFFFFFF;
      Status = gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, 1, &Page);
      if (EFI_ERROR (Status)) {
        ParkLog ("GICC %u: no page (%r)\n", (UINT32)Index, Status);
      } else {
        ZeroMem ((VOID *)(UINTN)Page, EFI_PAGE_SIZE);
        *(UINT32 *)(UINTN)(Page + MB_PROCESSOR_ID) = 0xFFFFFFFF;
        CopyMem ((VOID *)(UINTN)(Page + MB_STUB), R8sParkStub, StubSize);
        WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Page, EFI_PAGE_SIZE);
        InvalidateInstructionCacheRange ((VOID *)(UINTN)Page, EFI_PAGE_SIZE);

        ZeroMem (&Smc, sizeof (Smc));
        Smc.Arg0 = PSCI_CPU_ON_64;
        Smc.Arg1 = Mpidr;
        Smc.Arg2 = Page + MB_STUB;
        Smc.Arg3 = 0;
        ArmCallSmc (&Smc);

        for (Waited = 0; Waited < PARK_WAIT_US; Waited += PARK_WAIT_STEP_US) {
          if (Rd32 (Page + MB_MARK) == PARK_MARK) {
            break;
          }

          MicroSecondDelay (PARK_WAIT_STEP_US);
        }

        if (Rd32 (Page + MB_MARK) == PARK_MARK) {
          InvalidateDataCacheRange ((VOID *)(UINTN)(Page + MB_IDS), ID_COUNT * sizeof (UINT64));
          CopyMem (Ids, (VOID *)(UINTN)(Page + MB_IDS), sizeof (Ids));
          LogIds (Index, Ids);
        }

        if ((INTN)Smc.Arg0 != 0) {
          ParkLog ("GICC %u MPIDR 0x%lx: CPU_ON -> %d\n", (UINT32)Index, Mpidr, (INT32)Smc.Arg0);
        } else if (Rd32 (Page + MB_MARK) != PARK_MARK) {
          ParkLog ("GICC %u MPIDR 0x%lx: CPU_ON ok, no mark after %u ms\n", (UINT32)Index, Mpidr, (UINT32)(Waited / 1000));
        } else if (((Rd64 (Page + MB_EL) >> 2) & 3) != 1) {
          ParkLog ("GICC %u MPIDR 0x%lx: started in EL%u, not EL1: not offered\n", (UINT32)Index, Mpidr,
            (UINT32)((Rd64 (Page + MB_EL) >> 2) & 3));
        } else {
          Ok = TRUE;
          ParkLog ("GICC %u MPIDR 0x%lx: parked at 0x%lx after %u ms, MPIDR_EL1 0x%lx\n", (UINT32)Index, Mpidr,
            Page, (UINT32)(Waited / 1000), Rd64 (Page + MB_MPIDR));
          WriteUnaligned32 ((UINT32 *)(G + GICC_PARK_VERSION), 1);
          if (mRealMpidr) {
            WriteUnaligned64 ((UINT64 *)(G + GICC_MPIDR), Rd64 (Page + MB_MPIDR) & 0xFF00FFFFFFULL);
          }

          WriteUnaligned64 ((UINT64 *)(G + GICC_PARKED_ADDR), Page);
          Parked++;
        }
      }
    }

    if (!Ok) {
      //
      // Not parked: disable it, so Windows doesn't try PSCI on it (that fails anyway).
      // A core whose CPU_ON succeeded but never marked is left as it is.
      //
      WriteUnaligned32 ((UINT32 *)(G + GICC_FLAGS), ReadUnaligned32 ((UINT32 *)(G + GICC_FLAGS)) & ~1u);
      if ((mMask & (1u << Index)) == 0) {
        ParkLog ("GICC %u MPIDR 0x%lx: not in the mask, disabled\n", (UINT32)Index, Mpidr);
      }
    }
  }

  Madt->Checksum = 0;
  Madt->Checksum = CalculateCheckSum8 ((UINT8 *)Madt, Madt->Length);
  if (mRealMpidr) {
    //
    // The MADT numbers the cores 0x0-0x5, 0x100, 0x101 (Aff0 = core), while the cores
    // themselves read 0x81000n00 / 0x8101nn00 (MT set, core in Aff1, the M5 cluster in
    // Aff2): with "real", the MADT gets the cores' own values (affinity bits only).
    //
    WriteUnaligned64 ((UINT64 *)(Gicc[Boot] + GICC_MPIDR), ArmReadMpidr () & 0xFF00FFFFFFULL);
    ParkLog ("real: MADT MPIDRs set to the cores' MPIDR_EL1 affinity values\n");
  }

  ParkLog ("%u core(s) parked, Windows sees %u\n", (UINT32)Parked, (UINT32)(Parked + 1));
  ArmK8Patch ();
  WriteLogFile (Root);
  if (Root != NULL) {
    Root->Close (Root);
  }
}

//
// 8 cores: Windows 11 22621.1's ntoskrnl stops with 0x3E (MULTIPROCESSOR_CONFIGURATION_NOT_SUPPORTED)
// when the Mongoose M5 cores' features differ from the boot core's. A patched copy on disk can't be used:
// winload only accepts a kernel signed by Microsoft (test signing covers drivers, not the kernel). So the
// same five changes as tools/device/Patch-Kernel.ps1 are made in memory instead, at ExitBootServices, when
// winload has loaded and checked ntoskrnl.exe and before it starts it (as EfiGuard does on PCs). The file
// on disk stays Microsoft's. Only for that build: the first site is found by its surrounding bytes, the
// others must hold their original instruction at the same distance, or nothing is changed.
//
typedef struct {
  UINT32  Rva;
  UINT32  Old, New;           // little-endian instruction words
} K8_SITE;

STATIC CONST K8_SITE  mK8Sites[5] = {
  { 0xA41D8C, 0x54FFFF40, 0x17FFFFFA },   // INIT:   pointer authentication summary, b.eq -> b
  { 0x99EBA8, 0x54000AA1, 0xD503201F },   // PAGELK: feature word compare, b.ne -> nop
  { 0x99EBB8, 0x54000A21, 0xD503201F },
  { 0x99EBCC, 0x54000981, 0xD503201F },   //         AArch32 EL0
  { 0x99D728, 0x540000A0, 0x14000005 },   //         CTR line sizes, b.eq -> b
};
// 16 bytes before the first site, the site, 4 after (unique in 22621.1's ntoskrnl.exe).
STATIC CONST UINT8  mK8Pattern[24] = {
  0xc0, 0x03, 0x5f, 0xd6, 0xc8, 0x16, 0x00, 0xb0, 0x08, 0x79, 0x69, 0x39, 0xdf, 0x01, 0x08, 0x6b,
  0x40, 0xff, 0xff, 0x54, 0x01, 0x7c, 0x40, 0xd3
};

STATIC EFI_EVENT  mK8Event;
STATIC VOID       *mK8Map;
STATIC UINTN      mK8MapSize;
STATIC CHAR8      mK8Result[160];

STATIC
VOID
EFIAPI
OnExitBootServicesK8 (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN                  Size = mK8MapSize, Key, DescSize, n, i;
  UINT32                 DescVer, Done = 0;
  EFI_MEMORY_DESCRIPTOR  *D;
  UINT8                  *P, *End;
  UINTN                  Base = 0;

  if ((mK8Map == NULL) || EFI_ERROR (gBS->GetMemoryMap (&Size, mK8Map, &Key, &DescSize, &DescVer))) {
    AsciiSPrint (mK8Result, sizeof (mK8Result), "no memory map");
    goto Out;
  }
  for (n = 0; (n < Size / DescSize) && (Base == 0); n++) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mK8Map + n * DescSize);
    if ((D->Type != EfiLoaderCode) && (D->Type != EfiLoaderData)) {
      continue;
    }
    P   = (UINT8 *)(UINTN)D->PhysicalStart;
    End = P + EFI_PAGES_TO_SIZE (D->NumberOfPages) - sizeof (mK8Pattern);
    for ( ; P <= End; P += 4) {
      if ((*(UINT32 *)P == 0xd65f03c0) && (CompareMem (P, mK8Pattern, sizeof (mK8Pattern)) == 0)) {
        Base = (UINTN)P + 16 - mK8Sites[0].Rva;
        for (i = 0; i < 5; i++) {
          if (*(volatile UINT32 *)(Base + mK8Sites[i].Rva) != mK8Sites[i].Old) {
            Base = 0;               // not this one (or another build)
            break;
          }
        }
        if (Base != 0) {
          break;
        }
      }
    }
  }
  if (Base == 0) {
    AsciiSPrint (mK8Result, sizeof (mK8Result), "kernel 22621.1 not found in memory: not patched");
    goto Out;
  }
  for (i = 0; i < 5; i++) {
    *(volatile UINT32 *)(Base + mK8Sites[i].Rva) = mK8Sites[i].New;
    WriteBackDataCacheRange ((VOID *)(Base + mK8Sites[i].Rva), 4);
    InvalidateInstructionCacheRange ((VOID *)(Base + mK8Sites[i].Rva), 4);
    Done++;
  }
  AsciiSPrint (mK8Result, sizeof (mK8Result), "kernel at 0x%lx (MZ %a): %u sites patched", (UINT64)Base,
               (*(UINT16 *)Base == 0x5A4D) ? "yes" : "no", Done);
Out:
  gRT->SetVariable (L"R8sK8Patch", &gR8sParkVarGuid, EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         AsciiStrLen (mK8Result), mK8Result);
}

STATIC
VOID
ArmK8Patch (
  VOID
  )
{
  if ((mMask & 0xC0) == 0) {
    return;                         // no M5 core handed over: Windows accepts the cores as they are
  }
  if (mNoKpatch) {
    ParkLog ("8 cores: in-memory kernel patch off (nokpatch)\n");
    return;
  }
  mK8MapSize = 256 * 1024;
  mK8Map     = AllocatePool (mK8MapSize);
  if ((mK8Map == NULL) ||
      EFI_ERROR (gBS->CreateEvent (EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_NOTIFY, OnExitBootServicesK8, NULL, &mK8Event)))
  {
    ParkLog ("8 cores: could not arm the in-memory kernel patch\n");
    return;
  }
  ParkLog ("8 cores: in-memory kernel patch armed (ntoskrnl 22621.1, 5 sites, at ExitBootServices)\n");
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mDone) {
    return;
  }

  mDone = TRUE;
  gBS->CloseEvent (Event);
  ParkSecondaries ();
  gRT->SetVariable (
         L"R8sPark",
         &gR8sParkVarGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         mLogLen,
         mLog
         );
}

EFI_STATUS
EFIAPI
R8sParkDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_CALLBACK,
                OnReadyToBoot,
                NULL,
                &gEfiEventReadyToBootGuid,
                &mReadyToBootEvent
                );
}
