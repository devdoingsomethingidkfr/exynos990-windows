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
  uses them. Build with -D R8S_PARK_MASK=0xFE to try them.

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
#include <Guid/Acpi.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/Acpi.h>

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

extern UINT8  R8sParkStub[];
extern UINT8  R8sParkStubEnd[];

//
// {6F2B8E57-3C41-4D9A-B1E0-7A5C93D2F4A8}
//
STATIC EFI_GUID  gR8sParkVarGuid = { 0x6F2B8E57, 0x3C41, 0x4D9A, { 0xB1, 0xE0, 0x7A, 0x5C, 0x93, 0xD2, 0xF4, 0xA8 } };

STATIC EFI_EVENT  mReadyToBootEvent;
STATIC BOOLEAN    mDone;
STATIC CHAR8      mLog[2048];
STATIC UINTN      mLogLen;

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

  ParkLog ("mask=0x%x stub=%u B\n", R8S_PARK_MASK, (UINT32)StubSize);

  Madt = FindTable (EFI_ACPI_6_3_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE);
  if (Madt == NULL) {
    ParkLog ("no MADT installed: nothing done\n");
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

    if ((R8S_PARK_MASK & (1u << Index)) != 0) {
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
      if ((R8S_PARK_MASK & (1u << Index)) == 0) {
        ParkLog ("GICC %u MPIDR 0x%lx: not in the mask, disabled\n", (UINT32)Index, Mpidr);
      }
    }
  }

  Madt->Checksum = 0;
  Madt->Checksum = CalculateCheckSum8 ((UINT8 *)Madt, Madt->Length);
  ParkLog ("%u core(s) parked, Windows sees %u\n", (UINT32)Parked, (UINT32)(Parked + 1));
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
