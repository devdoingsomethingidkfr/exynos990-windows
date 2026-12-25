/*
 * r8spcie.sys - PCIe bus for the Exynos 990 Wi-Fi chip (Qualcomm QCA6390).
 *
 * R8sProbe ("wifi boot" mode, from the UEFI Shell on every boot) powers the QCA6390,
 * brings up the PCIe link, maps CFG0 at 0x11FFE000 (iATU region 1), assigns BAR0 in the
 * PCIe memory window (iATU region 0) and leaves two volatile UEFI variables:
 *   R8sPcieUp  = 0x110117CB when the chip answered on this boot
 *   R8sPcieBar = { BAR0 address, BAR0 size }
 *
 * Without R8sPcieUp this driver touches nothing (reading CFG0 with the link down never
 * completes: that froze Windows). With it, it reads the chip's ID and reports one child,
 * named like the PCI device it is (PCI\VEN_17CB&DEV_1101&SUBSYS_...&REV_..), with BAR0 as
 * its memory resource and BUS_INTERFACE_STANDARD for config space (through CFG0).
 *
 * Not yet: interrupts (Samsung routes MSI through the DWC controller to one SPI), DMA
 * remapping, power management. Registry (device's Device Parameters): LinkUp, EndpointId,
 * Subsystem, ClassRev, BarAddress, BarSize, Child.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>
#include <initguid.h>
#include <wdmguid.h>
#include <ntstrsafe.h>

#define QCA6390_ID                 0x110117CB
#define QCA_CFG_PHYSICAL_ADDRESS   0x11FFE000ULL
#define QCA_CFG_LENGTH             0x2000
#define PCI_CFG_SPACE              0x1000      /* what the window can show: 4 KB */
#define ELBI_PHYSICAL              0x133B0000ULL
#define DBI_PHYSICAL               0x133F0000ULL
#define ELBI_IRQ_PULSE             0x000
#define ELBI_IRQ_MSI_RISE          (1UL << 29)
#define DBI_MSI_INTR0_STATUS       0x830
#define PCIE_GSIV                  346         /* SPI 314: the controller's line, MSIs arrive on it */

static const GUID R8sPcieVarGuid = { 0x7a3c2e51, 0x9b44, 0x4d0e, { 0x8f, 0x21, 0x6c, 0x5a, 0x0b, 0x13, 0xd9, 0xe2 } };

typedef struct _DEVICE_CONTEXT {
  PUCHAR    CfgBase;
  KSPIN_LOCK CfgLock;
  ULONG     EndpointId;
  ULONG     Subsystem;      /* cfg 0x2C */
  ULONG     ClassRev;       /* cfg 0x08 */
  ULONGLONG BarAddress;
  ULONGLONG BarSize;
  BOOLEAN   ChildCreated;
  PUCHAR    Elbi;
  PUCHAR    Dbi;
  PUCHAR    Bar;
  WDFINTERRUPT Interrupt;
  WDFTIMER  Timer;
  volatile LONG MsiCount;       /* interrupts with an MSI status bit */
  volatile LONG IrqCount;       /* every call of the ISR that found something */
  volatile LONG StatusSeen;     /* OR of all PCIE_MSI_INTR0_STATUS values */
  LONG      Reported;
  BOOLEAN   ShareIrq;     /* child gets the interrupt too (registry ChildIrq, default 1) */
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)

typedef struct _CHILD_CONTEXT {
  WDFDEVICE Parent;
  PKINTERRUPT ClearInterrupt;   /* our ISR on the child's interrupt: clears Samsung's controller */
} CHILD_CONTEXT, *PCHILD_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_CONTEXT, ChildGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtDeviceReleaseHardware;
EVT_WDF_DEVICE_RESOURCES_QUERY EvtChildResourcesQuery;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtChildPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtChildReleaseHardware;
KSERVICE_ROUTINE ChildClearIsr;
EVT_WDF_INTERRUPT_ISR EvtIsr;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED EvtD0EntryPostInterruptsEnabled;
EVT_WDF_TIMER EvtReportTimer;
EVT_WDF_DEVICE_RESOURCE_REQUIREMENTS_QUERY EvtChildResourceRequirementsQuery;

static VOID
SetValue(_In_ WDFDEVICE Device, _In_ PCWSTR Name, _In_ ULONG Value)
{
  WDFKEY key;
  UNICODE_STRING name;

  if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                          WDF_NO_OBJECT_ATTRIBUTES, &key))) {
    RtlInitUnicodeString(&name, Name);
    (VOID)WdfRegistryAssignULong(key, &name, Value);
    WdfRegistryClose(key);
  }
}

static BOOLEAN
LinkUpThisBoot(VOID)
{
  UNICODE_STRING name;
  ULONG value = 0, length = sizeof(value);

  RtlInitUnicodeString(&name, L"R8sPcieUp");
  return NT_SUCCESS(ExGetFirmwareEnvironmentVariable(&name, (LPGUID)&R8sPcieVarGuid, &value, &length, NULL)) &&
         value == QCA6390_ID;
}

static BOOLEAN
GetBar(_Out_ PULONGLONG Address, _Out_ PULONGLONG Size)
{
  UNICODE_STRING name;
  ULONGLONG value[2] = { 0, 0 };
  ULONG length = sizeof(value);

  *Address = 0;
  *Size = 0;
  RtlInitUnicodeString(&name, L"R8sPcieBar");
  if (!NT_SUCCESS(ExGetFirmwareEnvironmentVariable(&name, (LPGUID)&R8sPcieVarGuid, value, &length, NULL)) ||
      length != sizeof(value) || value[0] == 0 || value[1] == 0) {
    return FALSE;
  }
  *Address = value[0];
  *Size = value[1];
  return TRUE;
}

/* ---- config space through CFG0, for the child's BUS_INTERFACE_STANDARD ---- */

static ULONG
CfgAccess(_In_ PDEVICE_CONTEXT Ctx, _In_ BOOLEAN Write, _Inout_updates_bytes_(Length) PUCHAR Buffer,
          _In_ ULONG Offset, _In_ ULONG Length)
{
  KIRQL irql;
  ULONG done = 0;

  if (Ctx->CfgBase == NULL || Offset >= PCI_CFG_SPACE) {
    return 0;
  }
  if (Length > PCI_CFG_SPACE - Offset) {
    Length = PCI_CFG_SPACE - Offset;
  }

  KeAcquireSpinLock(&Ctx->CfgLock, &irql);
  /* 32-bit accesses only (the DesignWare CFG window), read-modify-write for partial words. */
  while (done < Length) {
    ULONG at = Offset + done;
    ULONG aligned = at & ~3U;
    ULONG shift = (at & 3U) * 8;
    ULONG n = 4 - (at & 3U);
    ULONG word;
    ULONG i;

    if (n > Length - done) {
      n = Length - done;
    }
    word = READ_REGISTER_ULONG((PULONG)(Ctx->CfgBase + aligned));
    if (Write) {
      for (i = 0; i < n; i++) {
        word &= ~(0xFFUL << (shift + i * 8));
        word |= (ULONG)Buffer[done + i] << (shift + i * 8);
      }
      WRITE_REGISTER_ULONG((PULONG)(Ctx->CfgBase + aligned), word);
    } else {
      for (i = 0; i < n; i++) {
        Buffer[done + i] = (UCHAR)(word >> (shift + i * 8));
      }
    }
    done += n;
  }
  KeReleaseSpinLock(&Ctx->CfgLock, irql);
  return done;
}

static ULONG
BusGetData(_In_ PVOID Context, _In_ ULONG DataType, _Out_writes_bytes_(Length) PVOID Buffer,
           _In_ ULONG Offset, _In_ ULONG Length)
{
  if (DataType != PCI_WHICHSPACE_CONFIG) {
    return 0;
  }
  return CfgAccess(DeviceGetContext((WDFDEVICE)Context), FALSE, (PUCHAR)Buffer, Offset, Length);
}

static ULONG
BusSetData(_In_ PVOID Context, _In_ ULONG DataType, _In_reads_bytes_(Length) PVOID Buffer,
           _In_ ULONG Offset, _In_ ULONG Length)
{
  if (DataType != PCI_WHICHSPACE_CONFIG) {
    return 0;
  }
  return CfgAccess(DeviceGetContext((WDFDEVICE)Context), TRUE, (PUCHAR)Buffer, Offset, Length);
}

static BOOLEAN
BusTranslateAddress(_In_ PVOID Context, _In_ PHYSICAL_ADDRESS BusAddress, _In_ ULONG Length,
                    _Out_ PULONG AddressSpace, _Out_ PPHYSICAL_ADDRESS TranslatedAddress)
{
  UNREFERENCED_PARAMETER(Context);
  UNREFERENCED_PARAMETER(Length);
  *AddressSpace = 0;                    /* memory; the iATU maps BAR0 1:1 */
  *TranslatedAddress = BusAddress;
  return TRUE;
}

static PDMA_ADAPTER
BusGetDmaAdapter(_In_ PVOID Context, _In_ PDEVICE_DESCRIPTION DeviceDescriptor, _Out_ PULONG NumberOfMapRegisters)
{
  /* Hand it on to our own (ACPI) PDO: the HAL's adapter. The chip addresses RAM 1:1 (no
     SYSMMU on this channel) and isn't cache-coherent (PCW0 has no _CCA), which that adapter
     handles. */
  WDFDEVICE parent = (WDFDEVICE)Context;

  return IoGetDmaAdapter(WdfDeviceWdmGetPhysicalDevice(parent), DeviceDescriptor, NumberOfMapRegisters);
}

static VOID
BusInterfaceNoop(_In_ PVOID Context)
{
  UNREFERENCED_PARAMETER(Context);
}

/* ---- the child: the QCA6390 as a PCI device ---- */

NTSTATUS
EvtChildResourcesQuery(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Resources)
{
  PDEVICE_CONTEXT parent = DeviceGetContext(ChildGetContext(Device)->Parent);
  CM_PARTIAL_RESOURCE_DESCRIPTOR d;
  NTSTATUS status;

  if (parent->BarSize == 0) {
    return STATUS_SUCCESS;
  }
  RtlZeroMemory(&d, sizeof(d));
  d.Type = CmResourceTypeMemory;
  d.ShareDisposition = CmResourceShareDeviceExclusive;
  d.Flags = CM_RESOURCE_MEMORY_READ_WRITE;
  d.u.Memory.Start.QuadPart = (LONGLONG)parent->BarAddress;
  d.u.Memory.Length = (ULONG)parent->BarSize;
  status = WdfCmResourceListAppendDescriptor(Resources, &d);
  if (!NT_SUCCESS(status) || !parent->ShareIrq) {
    return status;
  }
  RtlZeroMemory(&d, sizeof(d));
  d.Type = CmResourceTypeInterrupt;
  d.ShareDisposition = CmResourceShareShared;
  d.Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE;
  d.u.Interrupt.Level = PCIE_GSIV;
  d.u.Interrupt.Vector = PCIE_GSIV;
  d.u.Interrupt.Affinity = (KAFFINITY)-1;
  return WdfCmResourceListAppendDescriptor(Resources, &d);
}

NTSTATUS
EvtChildResourceRequirementsQuery(_In_ WDFDEVICE Device, _In_ WDFIORESREQLIST Requirements)
{
  PDEVICE_CONTEXT parent = DeviceGetContext(ChildGetContext(Device)->Parent);
  WDFIORESLIST list;
  IO_RESOURCE_DESCRIPTOR d;
  NTSTATUS status;

  if (parent->BarSize == 0) {
    return STATUS_SUCCESS;
  }
  status = WdfIoResourceListCreate(Requirements, WDF_NO_OBJECT_ATTRIBUTES, &list);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  RtlZeroMemory(&d, sizeof(d));
  d.Option = 0;
  d.Type = CmResourceTypeMemory;
  d.ShareDisposition = CmResourceShareDeviceExclusive;
  d.Flags = CM_RESOURCE_MEMORY_READ_WRITE;
  d.u.Memory.Length = (ULONG)parent->BarSize;
  d.u.Memory.Alignment = (ULONG)parent->BarSize;
  d.u.Memory.MinimumAddress.QuadPart = (LONGLONG)parent->BarAddress;
  d.u.Memory.MaximumAddress.QuadPart = (LONGLONG)(parent->BarAddress + parent->BarSize - 1);
  status = WdfIoResourceListAppendDescriptor(list, &d);
  if (NT_SUCCESS(status) && parent->ShareIrq) {
    /* The controller's line, shared with the bus (which clears the MSI status). */
    RtlZeroMemory(&d, sizeof(d));
    d.Type = CmResourceTypeInterrupt;
    d.ShareDisposition = CmResourceShareShared;
    d.Flags = CM_RESOURCE_INTERRUPT_LEVEL_SENSITIVE;
    d.u.Interrupt.MinimumVector = PCIE_GSIV;
    d.u.Interrupt.MaximumVector = PCIE_GSIV;
    status = WdfIoResourceListAppendDescriptor(list, &d);
  }
  if (NT_SUCCESS(status)) {
    status = WdfIoResourceRequirementsListAppendIoResList(Requirements, list);
  }
  return status;
}

static NTSTATUS
AddId(_In_ PWDFDEVICE_INIT Init, _In_ int Kind, _In_ PCWSTR Format, ...)
{
  WCHAR buffer[128];
  UNICODE_STRING s;
  va_list args;
  NTSTATUS status;

  va_start(args, Format);
  status = RtlStringCchVPrintfW(buffer, ARRAYSIZE(buffer), Format, args);
  va_end(args);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  RtlInitUnicodeString(&s, buffer);
  switch (Kind) {
  case 0:  return WdfPdoInitAssignDeviceID(Init, &s);
  case 1:  return WdfPdoInitAddHardwareID(Init, &s);
  default: return WdfPdoInitAddCompatibleID(Init, &s);
  }
}

static NTSTATUS
CreatePciChild(_In_ WDFDEVICE Parent)
{
  PDEVICE_CONTEXT ctx = DeviceGetContext(Parent);
  PWDFDEVICE_INIT init;
  WDF_PDO_EVENT_CALLBACKS pdoCallbacks;
  WDF_OBJECT_ATTRIBUTES attributes;
  WDF_QUERY_INTERFACE_CONFIG qiConfig;
  BUS_INTERFACE_STANDARD bus;
  WDFDEVICE child;
  UNICODE_STRING instance, description;
  ULONG ven = ctx->EndpointId & 0xFFFF, dev = ctx->EndpointId >> 16;
  ULONG rev = ctx->ClassRev & 0xFF, cls = ctx->ClassRev >> 8;
  NTSTATUS status;

  init = WdfPdoInitAllocate(Parent);
  if (init == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  status = AddId(init, 0, L"PCI\\VEN_%04X&DEV_%04X&SUBSYS_%08X&REV_%02X", ven, dev, ctx->Subsystem, rev);
  if (NT_SUCCESS(status)) status = AddId(init, 1, L"PCI\\VEN_%04X&DEV_%04X&SUBSYS_%08X&REV_%02X", ven, dev, ctx->Subsystem, rev);
  if (NT_SUCCESS(status)) status = AddId(init, 1, L"PCI\\VEN_%04X&DEV_%04X&SUBSYS_%08X", ven, dev, ctx->Subsystem);
  if (NT_SUCCESS(status)) status = AddId(init, 1, L"PCI\\VEN_%04X&DEV_%04X&REV_%02X", ven, dev, rev);
  if (NT_SUCCESS(status)) status = AddId(init, 1, L"PCI\\VEN_%04X&DEV_%04X", ven, dev);
  if (NT_SUCCESS(status)) status = AddId(init, 2, L"PCI\\VEN_%04X&CC_%06X", ven, cls);
  if (NT_SUCCESS(status)) status = AddId(init, 2, L"PCI\\CC_%06X", cls);
  if (NT_SUCCESS(status)) {
    RtlInitUnicodeString(&instance, L"0");
    status = WdfPdoInitAssignInstanceID(init, &instance);
  }
  if (NT_SUCCESS(status)) {
    RtlInitUnicodeString(&description, L"Qualcomm QCA6390 Wi-Fi (PCIe)");
    status = WdfPdoInitAddDeviceText(init, &description, &description, 0x0409);
  }
  if (!NT_SUCCESS(status)) {
    WdfDeviceInitFree(init);
    return status;
  }
  WdfPdoInitSetDefaultLocale(init, 0x0409);

  WDF_PDO_EVENT_CALLBACKS_INIT(&pdoCallbacks);
  pdoCallbacks.EvtDeviceResourcesQuery = EvtChildResourcesQuery;
  pdoCallbacks.EvtDeviceResourceRequirementsQuery = EvtChildResourceRequirementsQuery;
  WdfPdoInitSetEventCallbacks(init, &pdoCallbacks);

  {
    WDF_PNPPOWER_EVENT_CALLBACKS cb;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&cb);
    cb.EvtDevicePrepareHardware = EvtChildPrepareHardware;
    cb.EvtDeviceReleaseHardware = EvtChildReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &cb);
  }
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, CHILD_CONTEXT);
  status = WdfDeviceCreate(&init, &attributes, &child);
  if (!NT_SUCCESS(status)) {
    if (init != NULL) {
      WdfDeviceInitFree(init);
    }
    return status;
  }
  ChildGetContext(child)->Parent = Parent;

  RtlZeroMemory(&bus, sizeof(bus));
  bus.Size = sizeof(bus);
  bus.Version = 1;
  bus.Context = (PVOID)Parent;
  bus.InterfaceReference = BusInterfaceNoop;
  bus.InterfaceDereference = BusInterfaceNoop;
  bus.TranslateBusAddress = BusTranslateAddress;
  bus.GetDmaAdapter = BusGetDmaAdapter;
  bus.SetBusData = BusSetData;
  bus.GetBusData = BusGetData;
  WDF_QUERY_INTERFACE_CONFIG_INIT(&qiConfig, (PINTERFACE)&bus, &GUID_BUS_INTERFACE_STANDARD, NULL);
  status = WdfDeviceAddQueryInterface(child, &qiConfig);
  if (NT_SUCCESS(status)) {
    /* After DeviceAdd: lock/unlock makes KMDF report the new child (bus relations). */
    WdfFdoLockStaticChildListForIteration(Parent);
    status = WdfFdoAddStaticChild(Parent, child);
    WdfFdoUnlockStaticChildListFromIteration(Parent);
  }
  if (!NT_SUCCESS(status)) {
    WdfObjectDelete(child);
  }
  return status;
}

/*
 * The chip's MSIs land in the DesignWare MSI controller (DBI 0x830) and Samsung's ELBI register,
 * which hold the controller's level interrupt up until cleared. Qualcomm's driver knows neither,
 * so this ISR, connected to the child's interrupt when the child starts (before Qualcomm's driver
 * connects its own: it runs first), clears both and returns FALSE so Windows goes on to Qualcomm's.
 */
BOOLEAN
ChildClearIsr(_In_ PKINTERRUPT Interrupt, _In_opt_ PVOID Context)
{
  PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
  ULONG pulse, status, n;

  UNREFERENCED_PARAMETER(Interrupt);
  if (ctx == NULL || ctx->Elbi == NULL || ctx->Dbi == NULL) {
    return FALSE;
  }
  for (n = 0; n < 8; n++) {             /* until both read 0: the line must drop, or it storms */
    pulse = READ_REGISTER_ULONG((PULONG)(ctx->Elbi + ELBI_IRQ_PULSE));
    status = READ_REGISTER_ULONG((PULONG)(ctx->Dbi + DBI_MSI_INTR0_STATUS));
    if (pulse == 0 && status == 0) {
      break;
    }
    if (status != 0) {
      WRITE_REGISTER_ULONG((PULONG)(ctx->Dbi + DBI_MSI_INTR0_STATUS), status);
      InterlockedIncrement(&ctx->MsiCount);
      InterlockedOr(&ctx->StatusSeen, (LONG)status);
    }
    if (pulse != 0) {
      WRITE_REGISTER_ULONG((PULONG)(ctx->Elbi + ELBI_IRQ_PULSE), pulse);
    }
    InterlockedIncrement(&ctx->IrqCount);
  }
  return FALSE;
}

NTSTATUS
EvtChildPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesRaw, _In_ WDFCMRESLIST ResourcesTranslated)
{
  PCHILD_CONTEXT cctx = ChildGetContext(Device);
  ULONG i, count = WdfCmResourceListGetCount(ResourcesTranslated);

  UNREFERENCED_PARAMETER(ResourcesRaw);
  for (i = 0; i < count && cctx->ClearInterrupt == NULL; i++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
    IO_CONNECT_INTERRUPT_PARAMETERS p;
    NTSTATUS status;

    if (r == NULL || r->Type != CmResourceTypeInterrupt || (r->Flags & CM_RESOURCE_INTERRUPT_MESSAGE)) {
      continue;
    }
    RtlZeroMemory(&p, sizeof(p));
    p.Version = CONNECT_FULLY_SPECIFIED;
    p.FullySpecified.PhysicalDeviceObject = WdfDeviceWdmGetDeviceObject(Device);
    p.FullySpecified.InterruptObject = &cctx->ClearInterrupt;
    p.FullySpecified.ServiceRoutine = ChildClearIsr;
    p.FullySpecified.ServiceContext = DeviceGetContext(cctx->Parent);
    p.FullySpecified.SynchronizeIrql = (KIRQL)r->u.Interrupt.Level;
    p.FullySpecified.ShareVector = TRUE;
    p.FullySpecified.Vector = r->u.Interrupt.Vector;
    p.FullySpecified.Irql = (KIRQL)r->u.Interrupt.Level;
    p.FullySpecified.InterruptMode = (r->Flags & CM_RESOURCE_INTERRUPT_LATCHED) ? Latched : LevelSensitive;
    p.FullySpecified.ProcessorEnableMask = r->u.Interrupt.Affinity;
    p.FullySpecified.Group = r->u.Interrupt.Group;
    status = IoConnectInterruptEx(&p);
    SetValue(cctx->Parent, L"ChildClearIsr", NT_SUCCESS(status) ? 1 : (ULONG)status);
    if (!NT_SUCCESS(status)) {
      cctx->ClearInterrupt = NULL;
    }
  }
  return STATUS_SUCCESS;
}

NTSTATUS
EvtChildReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST ResourcesTranslated)
{
  PCHILD_CONTEXT cctx = ChildGetContext(Device);

  UNREFERENCED_PARAMETER(ResourcesTranslated);
  if (cctx->ClearInterrupt != NULL) {
    IO_DISCONNECT_INTERRUPT_PARAMETERS d;

    RtlZeroMemory(&d, sizeof(d));
    d.Version = CONNECT_FULLY_SPECIFIED;
    d.ConnectionContext.InterruptObject = cctx->ClearInterrupt;
    IoDisconnectInterruptEx(&d);
    cctx->ClearInterrupt = NULL;
  }
  return STATUS_SUCCESS;
}

/* ---- interrupts: the DesignWare MSI controller's line ---- */

/*
 * Level line: ELBI IRQ_PULSE bit 29 says an MSI arrived; PCIE_MSI_INTR0_STATUS says which
 * vector(s). Both are write-1-to-clear. For now the bus counts them (step 3 test); next,
 * the child (Qualcomm's driver) gets the line too.
 */
BOOLEAN
EvtIsr(_In_ WDFINTERRUPT Interrupt, _In_ ULONG MessageID)
{
  PDEVICE_CONTEXT ctx = DeviceGetContext(WdfInterruptGetDevice(Interrupt));
  ULONG pulse, status;

  UNREFERENCED_PARAMETER(MessageID);
  if (ctx->Elbi == NULL || ctx->Dbi == NULL) {
    return FALSE;
  }
  pulse = READ_REGISTER_ULONG((PULONG)(ctx->Elbi + ELBI_IRQ_PULSE));
  status = READ_REGISTER_ULONG((PULONG)(ctx->Dbi + DBI_MSI_INTR0_STATUS));
  if (pulse == 0 && status == 0) {
    return FALSE;
  }
  if (status != 0) {
    WRITE_REGISTER_ULONG((PULONG)(ctx->Dbi + DBI_MSI_INTR0_STATUS), status);
    InterlockedIncrement(&ctx->MsiCount);
    InterlockedOr(&ctx->StatusSeen, (LONG)status);
  }
  WRITE_REGISTER_ULONG((PULONG)(ctx->Elbi + ELBI_IRQ_PULSE), pulse);
  InterlockedIncrement(&ctx->IrqCount);
  /*
   * Shared with the child: return FALSE so Windows also calls the child's ISR (its driver
   * checks its own chip). If the child's ISR ran first and claimed it, the line stays up
   * until this runs and clears the controller, so nothing is lost.
   */
  return ctx->ShareIrq ? FALSE : TRUE;
}

/* Every 2 s at PASSIVE_LEVEL (one-shot timer that restarts itself: passive timers can't be
   periodic): the counters to the registry, when they changed. */
VOID
EvtReportTimer(_In_ WDFTIMER Timer)
{
  WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
  PDEVICE_CONTEXT ctx = DeviceGetContext(device);
  LONG n = ctx->IrqCount;

  if (n != ctx->Reported) {
    ctx->Reported = n;
    SetValue(device, L"IrqCount", (ULONG)n);
    SetValue(device, L"MsiCount", (ULONG)ctx->MsiCount);
    SetValue(device, L"MsiStatusSeen", (ULONG)ctx->StatusSeen);
  }
  WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(2000));
}

/*
 * Test: with the interrupt connected, reset the chip's MHI (BHI_INTVEC = 0, MHICTRL.RESET).
 * The chip answers with an MSI, which should show up as MsiCount in the registry.
 */
NTSTATUS
EvtD0EntryPostInterruptsEnabled(_In_ WDFDEVICE Device, _In_ WDF_POWER_DEVICE_STATE PreviousState)
{
  PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
  ULONG bhi;

  UNREFERENCED_PARAMETER(PreviousState);
  SetValue(Device, L"IrqCount", 0);
  SetValue(Device, L"MsiCount", 0);
  if (ctx->Bar == NULL || ctx->Elbi == NULL) {
    return STATUS_SUCCESS;
  }
  bhi = READ_REGISTER_ULONG((PULONG)(ctx->Bar + 0x28));
  SetValue(Device, L"MhiStatusBefore", READ_REGISTER_ULONG((PULONG)(ctx->Bar + 0x48)));
  if (bhi != 0 && bhi + 0x40 <= ctx->BarSize) {
    WRITE_REGISTER_ULONG((PULONG)(ctx->Bar + bhi + 0x20), 0);       /* BHI_INTVEC = vector 0 */
  }
  WRITE_REGISTER_ULONG((PULONG)(ctx->Bar + 0x38),
                       READ_REGISTER_ULONG((PULONG)(ctx->Bar + 0x38)) | 0x2);   /* MHI_RESET */
  if (ctx->Timer != NULL) {
    WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(2000));
  }
  return STATUS_SUCCESS;
}

/* ---- the bus device (ACPI\RWOA0008) ---- */

NTSTATUS
EvtDevicePrepareHardware(
  _In_ WDFDEVICE Device,
  _In_ WDFCMRESLIST ResourcesRaw,
  _In_ WDFCMRESLIST ResourcesTranslated
  )
{
  PDEVICE_CONTEXT ctx = DeviceGetContext(Device);
  ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
  ULONG index;
  NTSTATUS status;

  /*
   * The PCIe interrupt (GSIV 346) goes to the Wi-Fi child alone now: sharing it between PCW0
   * (ACPI) and the child gave Qualcomm's driver Code 12. Only an older UEFI still lists it in
   * PCW0's _CRS; then this driver takes it as before.
   */
  for (index = 0; index < count; index++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

    if (r != NULL && r->Type == CmResourceTypeInterrupt && ctx->Interrupt == NULL) {
      WDF_INTERRUPT_CONFIG ic;

      WDF_INTERRUPT_CONFIG_INIT(&ic, EvtIsr, NULL);
      ic.InterruptRaw = WdfCmResourceListGetDescriptor(ResourcesRaw, index);
      ic.InterruptTranslated = r;
      if (!NT_SUCCESS(WdfInterruptCreate(Device, &ic, WDF_NO_OBJECT_ATTRIBUTES, &ctx->Interrupt))) {
        ctx->Interrupt = NULL;
      }
    }
  }

  if (!LinkUpThisBoot()) {
    SetValue(Device, L"LinkUp", 0);     /* nothing brought the link up: don't touch it */
    return STATUS_SUCCESS;
  }
  SetValue(Device, L"LinkUp", 1);

  for (index = 0; index < count; index++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

    if (r != NULL && r->Type == CmResourceTypeMemory) {
      if (r->u.Memory.Start.QuadPart == (LONGLONG)ELBI_PHYSICAL && ctx->Elbi == NULL) {
        ctx->Elbi = (PUCHAR)MmMapIoSpace(r->u.Memory.Start, 0x1000, MmNonCached);
      } else if (r->u.Memory.Start.QuadPart == (LONGLONG)DBI_PHYSICAL && ctx->Dbi == NULL) {
        ctx->Dbi = (PUCHAR)MmMapIoSpace(r->u.Memory.Start, 0x1000, MmNonCached);
      }
    }
  }

  for (index = 0; index < count; index++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR resource =
      WdfCmResourceListGetDescriptor(ResourcesTranslated, index);

    if (resource == NULL || resource->Type != CmResourceTypeMemory ||
        resource->u.Memory.Start.QuadPart != QCA_CFG_PHYSICAL_ADDRESS ||
        resource->u.Memory.Length < QCA_CFG_LENGTH) {
      continue;
    }

    ctx->CfgBase = (PUCHAR)MmMapIoSpace(resource->u.Memory.Start, QCA_CFG_LENGTH, MmNonCached);
    if (ctx->CfgBase == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->EndpointId = READ_REGISTER_ULONG((PULONG)ctx->CfgBase);
    SetValue(Device, L"EndpointId", ctx->EndpointId);
    if (ctx->EndpointId != QCA6390_ID) {
      MmUnmapIoSpace(ctx->CfgBase, QCA_CFG_LENGTH);
      ctx->CfgBase = NULL;
      return STATUS_SUCCESS;            /* say so in the registry, don't fail the device */
    }
    ctx->ClassRev = READ_REGISTER_ULONG((PULONG)(ctx->CfgBase + 0x08));
    ctx->Subsystem = READ_REGISTER_ULONG((PULONG)(ctx->CfgBase + 0x2C));
    SetValue(Device, L"ClassRev", ctx->ClassRev);
    SetValue(Device, L"Subsystem", ctx->Subsystem);

    if (GetBar(&ctx->BarAddress, &ctx->BarSize)) {
      PHYSICAL_ADDRESS pa;

      SetValue(Device, L"BarAddress", (ULONG)ctx->BarAddress);
      SetValue(Device, L"BarSize", (ULONG)ctx->BarSize);
      pa.QuadPart = (LONGLONG)ctx->BarAddress;
      ctx->Bar = (PUCHAR)MmMapIoSpace(pa, 0x1000, MmNonCached);   /* MHI registers only */
    } else {
      SetValue(Device, L"BarAddress", 0);
    }

    if (!ctx->ChildCreated) {
      status = CreatePciChild(Device);
      SetValue(Device, L"Child", (ULONG)status);
      if (NT_SUCCESS(status)) {
        ctx->ChildCreated = TRUE;
      }
    }
    return STATUS_SUCCESS;
  }

  return STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS
EvtDeviceReleaseHardware(
  _In_ WDFDEVICE Device,
  _In_ WDFCMRESLIST ResourcesTranslated
  )
{
  PDEVICE_CONTEXT ctx = DeviceGetContext(Device);

  UNREFERENCED_PARAMETER(ResourcesTranslated);
  ctx->Interrupt = NULL;                /* deleted by the framework after this */
  if (ctx->Timer != NULL) {
    WdfTimerStop(ctx->Timer, TRUE);
  }
  if (ctx->CfgBase != NULL) {
    MmUnmapIoSpace(ctx->CfgBase, QCA_CFG_LENGTH);
    ctx->CfgBase = NULL;
  }
  if (ctx->Bar != NULL) {
    MmUnmapIoSpace(ctx->Bar, 0x1000);
    ctx->Bar = NULL;
  }
  if (ctx->Elbi != NULL) {
    MmUnmapIoSpace(ctx->Elbi, 0x1000);
    ctx->Elbi = NULL;
  }
  if (ctx->Dbi != NULL) {
    MmUnmapIoSpace(ctx->Dbi, 0x1000);
    ctx->Dbi = NULL;
  }
  return STATUS_SUCCESS;
}

NTSTATUS
EvtDriverDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
  WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
  WDF_OBJECT_ATTRIBUTES attributes;
  WDFDEVICE device;
  PDEVICE_CONTEXT ctx;
  NTSTATUS status;

  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
  pnpCallbacks.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
  pnpCallbacks.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
  pnpCallbacks.EvtDeviceD0EntryPostInterruptsEnabled = EvtD0EntryPostInterruptsEnabled;
  WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_CONTEXT);
  status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  ctx = DeviceGetContext(device);
  RtlZeroMemory(ctx, sizeof(*ctx));
  KeInitializeSpinLock(&ctx->CfgLock);
  ctx->ShareIrq = TRUE;
  {
    WDFKEY key;
    UNICODE_STRING name;
    ULONG v;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
      RtlInitUnicodeString(&name, L"ChildIrq");
      if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &v))) {
        ctx->ShareIrq = (v != 0);
      }
      WdfRegistryClose(key);
    }
  }

  {
    WDF_TIMER_CONFIG tc;
    WDF_OBJECT_ATTRIBUTES ta;

    WDF_TIMER_CONFIG_INIT(&tc, EvtReportTimer);
    WDF_OBJECT_ATTRIBUTES_INIT(&ta);
    ta.ParentObject = device;
    ta.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tc, &ta, &ctx->Timer);
    if (!NT_SUCCESS(status)) {
      ctx->Timer = NULL;
    }
  }
  return STATUS_SUCCESS;
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
  WDF_DRIVER_CONFIG config;
  WDF_DRIVER_CONFIG_INIT(&config, EvtDriverDeviceAdd);
  return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
