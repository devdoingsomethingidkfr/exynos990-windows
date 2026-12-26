/** @file
  r8s-woa: the SPEEDY protocol (PMIC register access) through the ACPM co-processor.

  On current S20 FE bootloaders (binary 24 and up) the ACPM co-processor owns the SPEEDY bus
  to the PMICs: Mu-Silicium's SpeedyDxe drives the bus directly, its transfers never
  complete, and PmicDxe hung the boot. Linux on the same firmware goes through ACPM
  (drivers/mfd/samsung/acpm-mfd: IPC channel 2). This driver does the same and installs
  gEfiSpeedyProtocolGuid in SpeedyDxe's place, so PmicDxe runs unchanged.

  acpm_mfd message: cmd[0] = reg | type << 8 | channel << 12 (+ sequence << 16);
  cmd[1] = func (0 read, 1 write) | value << 8; answer cmd[1] bits 15:8 data, 31:24 error.
  SPEEDY bus number = ACPM channel, slave = type.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/EFISpeedy.h>

#define APM_MAILBOX    0x15900000      // AP2APM mailbox
#define APM_SRAM       0x02039000      // APM SRAM
#define APM_SRAM_SIZE  0x38000
#define ACPM_INITDATA  0x7000          // struct acpm_framework
#define MBOX_INTGR0    0x08
#define MBOX_INTCR1    0x20
#define ACPM_MFD_CH    2               // DT acpm-ipc-channel of acpm_mfd

#define R32(a)     MmioRead32 ((UINTN)(a))
#define W32(a, v)  MmioWrite32 ((UINTN)(a), (UINT32)(v))

STATIC struct {
  UINT32  Id, Len, Size;
  UINTN   TxFront, TxRear, TxBase, RxFront, RxRear, RxBase;
} mCh;
STATIC BOOLEAN  mReady;
STATIC UINT32   mSeq = 1;

STATIC
BOOLEAN
SramOk (
  IN UINT32  Offset
  )
{
  return (Offset != 0) && (Offset < APM_SRAM_SIZE) && ((Offset & 3) == 0);
}

STATIC
BOOLEAN
AcpmInit (
  VOID
  )
{
  UINTN   Fw = APM_SRAM + ACPM_INITDATA, Base;
  UINT32  IpcChannels = R32 (Fw + 8), IpcApMax = R32 (Fw + 24), i;

  if ((IpcApMax <= ACPM_MFD_CH) || (IpcApMax > 32) || (IpcChannels == 0) || (IpcChannels + (ACPM_MFD_CH + 1) * 72 > APM_SRAM_SIZE)) {
    return FALSE;
  }
  // Only channel 2's own entry and queues are read: other channels' queues can sit where the
  // AP may not read (that hung an early probe).
  Base = APM_SRAM + IpcChannels + ACPM_MFD_CH * 72;
  for (i = 16; i <= 48; i += 4) {
    if ((i != 28) && (i != 32) && (i != 36) && !SramOk (R32 (Base + i))) {
      return FALSE;
    }
  }
  mCh.Id      = R32 (Base);
  mCh.TxRear  = APM_SRAM + R32 (Base + 16);
  mCh.TxFront = APM_SRAM + R32 (Base + 20);
  mCh.TxBase  = APM_SRAM + R32 (Base + 24);
  mCh.RxRear  = APM_SRAM + R32 (Base + 40);
  mCh.RxFront = APM_SRAM + R32 (Base + 44);
  mCh.RxBase  = APM_SRAM + R32 (Base + 48);
  mCh.Len     = R32 (Base + 52);
  mCh.Size    = R32 (Base + 56);
  return (mCh.Id < 16) && (mCh.Len != 0) && (mCh.Len <= 64) && (mCh.Size >= 16) && (mCh.Size <= 64);
}

// One command; EFI_TIMEOUT after 100 ms.
STATIC
EFI_STATUS
AcpmSend (
  IN OUT UINT32  Cmd[4]
  )
{
  UINT32  Front, Rear, Next, Seq, i, j, k, Got;

  Front = R32 (mCh.TxFront) % mCh.Len;
  Next  = (Front + 1) % mCh.Len;
  for (i = 0; i < 1000 && Next == R32 (mCh.TxRear); i++) {
    gBS->Stall (100);
  }
  if (Next == R32 (mCh.TxRear)) {
    return EFI_ABORTED;                                 // queue full
  }
  Seq    = mSeq;
  mSeq   = (mSeq % 63) + 1;
  Cmd[0] = (Cmd[0] & ~(0x3FU << 16)) | (Seq << 16);
  for (j = 0; j < mCh.Size / 4; j++) {
    W32 (mCh.TxBase + mCh.Size * Front + 4 * j, j < 4 ? Cmd[j] : 0);
  }
  W32 (mCh.TxFront, Next);
  W32 (APM_MAILBOX + MBOX_INTGR0, (1U << mCh.Id) << 16);

  for (i = 0; i < 1000; i++) {
    Front = R32 (mCh.RxFront) % mCh.Len;
    Rear  = R32 (mCh.RxRear) % mCh.Len;
    for (j = Rear; j != Front; j = (j + 1) % mCh.Len) {
      Got = R32 (mCh.RxBase + mCh.Size * j);
      if (((Got >> 16) & 0x3F) != Seq) {
        continue;
      }
      Cmd[0] = Got;
      Cmd[1] = R32 (mCh.RxBase + mCh.Size * j + 4);
      Cmd[2] = R32 (mCh.RxBase + mCh.Size * j + 8);
      Cmd[3] = R32 (mCh.RxBase + mCh.Size * j + 12);
      if (j != Rear) {                                  // as the kernel: oldest into the hole
        for (k = 0; k < mCh.Size / 4; k++) {
          W32 (mCh.RxBase + mCh.Size * j + 4 * k, R32 (mCh.RxBase + mCh.Size * Rear + 4 * k));
        }
      }
      W32 (mCh.RxRear, (Rear + 1) % mCh.Len);
      W32 (APM_MAILBOX + MBOX_INTCR1, 1U << mCh.Id);
      return EFI_SUCCESS;
    }
    gBS->Stall (100);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
EFIAPI
AcpmSpeedyRead (
  IN  UINT8  BusNumber,
  IN  UINT8  Slave,
  IN  UINT8  Address,
  OUT UINT8  *Data
  )
{
  UINT32      Cmd[4] = { 0 };
  EFI_STATUS  Status;

  if (Data == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (!mReady) {
    return EFI_NOT_READY;
  }
  Cmd[0] = Address | ((UINT32)(Slave & 0xF) << 8) | ((UINT32)(BusNumber & 0xF) << 12);
  Status = AcpmSend (Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  *Data = (UINT8)(Cmd[1] >> 8);
  return ((Cmd[1] >> 24) & 0xFF) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcpmSpeedyWrite (
  IN UINT8  BusNumber,
  IN UINT8  Slave,
  IN UINT8  Address,
  IN UINT8  Data
  )
{
  UINT32      Cmd[4] = { 0 };
  EFI_STATUS  Status;

  if (!mReady) {
    return EFI_NOT_READY;
  }
  Cmd[0] = Address | ((UINT32)(Slave & 0xF) << 8) | ((UINT32)(BusNumber & 0xF) << 12);
  Cmd[1] = 1 | ((UINT32)Data << 8);
  Status = AcpmSend (Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return ((Cmd[1] >> 24) & 0xFF) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcpmSpeedyBurstRead (
  IN  UINT8  BusNumber,
  IN  UINT8  Slave,
  IN  UINT8  Address,
  IN  UINT8  DataCount,
  OUT UINT8  *Data
  )
{
  EFI_STATUS  Status;
  UINT8       i;

  if ((Data == NULL) || (DataCount < 2)) {
    return EFI_INVALID_PARAMETER;
  }
  for (i = 0; i < DataCount; i++) {
    Status = AcpmSpeedyRead (BusNumber, Slave, (UINT8)(Address + i), &Data[i]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
AcpmSpeedyBurstWrite (
  IN UINT8  BusNumber,
  IN UINT8  Slave,
  IN UINT8  Address,
  IN UINT8  DataCount,
  IN UINT8  *Data
  )
{
  EFI_STATUS  Status;
  UINT8       i;

  if ((Data == NULL) || (DataCount < 2)) {
    return EFI_INVALID_PARAMETER;
  }
  for (i = 0; i < DataCount; i++) {
    Status = AcpmSpeedyWrite (BusNumber, Slave, (UINT8)(Address + i), Data[i]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }
  return EFI_SUCCESS;
}

STATIC EFI_SPEEDY_PROTOCOL  mSpeedy = {
  AcpmSpeedyRead, AcpmSpeedyWrite, AcpmSpeedyBurstRead, AcpmSpeedyBurstWrite
};

EFI_STATUS
EFIAPI
R8sAcpmSpeedyDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  mReady = AcpmInit ();
  DEBUG ((DEBUG_WARN, "R8sAcpmSpeedyDxe: ACPM PMIC channel %a\n", mReady ? "ready" : "not found"));
  // Installed either way: without ACPM every call returns EFI_NOT_READY at once, so PmicDxe
  // can't hang on the bus.
  return gBS->InstallMultipleProtocolInterfaces (&ImageHandle, &gEfiSpeedyProtocolGuid, &mSpeedy, NULL);
}
