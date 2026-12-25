/*
 * r8spcie.sys - first-stage PCIe/ Wi-Fi bus diagnostic for the Exynos 990.
 *
 * UEFI's one-shot R8sProbe configures iATU region 1 for QCA6390 CFG0 and leaves
 * the endpoint powered while Windows boots. This driver owns the ACPI-described
 * aperture, confirms the endpoint ID, and reports one diagnostic child PDO.
 * The child intentionally has a private ID: it must not bind qcwlan until the
 * bus can provide a real BAR, DMA, power, and interrupt implementation.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>

#define QCA6390_ID                 0x110117CB
#define QCA_CFG_PHYSICAL_ADDRESS   0x11FFE000ULL
#define QCA_CFG_LENGTH             0x2000

/* Set by R8sProbe ("wifi boot" mode) only when it powered the QCA6390 and brought the
   link up on this boot. Without it CFG0 must not be read: the read never completes. */
static const GUID R8sPcieVarGuid = { 0x7a3c2e51, 0x9b44, 0x4d0e, { 0x8f, 0x21, 0x6c, 0x5a, 0x0b, 0x13, 0xd9, 0xe2 } };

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

typedef struct _DEVICE_CONTEXT {
  PVOID CfgBase;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtDriverDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtDeviceReleaseHardware;

static NTSTATUS
CreateDiagnosticChild(_In_ WDFDEVICE Parent)
{
  NTSTATUS status;
  PWDFDEVICE_INIT pdoInit;
  WDFDEVICE child;
  WDF_OBJECT_ATTRIBUTES attributes;
  UNICODE_STRING deviceId;
  UNICODE_STRING instanceId;
  UNICODE_STRING hardwareId;
  UNICODE_STRING description;

  pdoInit = WdfPdoInitAllocate(Parent);
  if (pdoInit == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  RtlInitUnicodeString(&deviceId, L"R8S\\QCA6390_PROBE");
  RtlInitUnicodeString(&instanceId, L"0000");
  RtlInitUnicodeString(&hardwareId, L"R8S\\QCA6390_PROBE");
  RtlInitUnicodeString(&description, L"Qualcomm QCA6390 (diagnostic only)");

  status = WdfPdoInitAssignDeviceID(pdoInit, &deviceId);
  if (NT_SUCCESS(status)) {
    status = WdfPdoInitAssignInstanceID(pdoInit, &instanceId);
  }
  if (NT_SUCCESS(status)) {
    status = WdfPdoInitAddHardwareID(pdoInit, &hardwareId);
  }
  if (NT_SUCCESS(status)) {
    status = WdfPdoInitAddDeviceText(pdoInit, &description, &description, 0x0409);
  }
  if (!NT_SUCCESS(status)) {
    WdfDeviceInitFree(pdoInit);
    return status;
  }
  WdfPdoInitSetDefaultLocale(pdoInit, 0x0409);

  WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
  status = WdfDeviceCreate(&pdoInit, &attributes, &child);
  if (!NT_SUCCESS(status)) {
    if (pdoInit != NULL) {
      WdfDeviceInitFree(pdoInit);
    }
    return status;
  }

  status = WdfFdoAddStaticChild(Parent, child);
  if (!NT_SUCCESS(status)) {
    WdfObjectDelete(child);
  }
  return status;
}

NTSTATUS
EvtDevicePrepareHardware(
  _In_ WDFDEVICE Device,
  _In_ WDFCMRESLIST ResourcesRaw,
  _In_ WDFCMRESLIST ResourcesTranslated
  )
{
  PDEVICE_CONTEXT context = DeviceGetContext(Device);
  ULONG count = WdfCmResourceListGetCount(ResourcesTranslated);
  ULONG index;

  UNREFERENCED_PARAMETER(ResourcesRaw);

  if (!LinkUpThisBoot()) {
    SetValue(Device, L"LinkUp", 0);     /* nothing brought the link up: don't touch it */
    return STATUS_SUCCESS;
  }
  SetValue(Device, L"LinkUp", 1);

  for (index = 0; index < count; index++) {
    PCM_PARTIAL_RESOURCE_DESCRIPTOR resource =
      WdfCmResourceListGetDescriptor(ResourcesTranslated, index);
    ULONG endpointId;

    if (resource == NULL || resource->Type != CmResourceTypeMemory ||
        resource->u.Memory.Start.QuadPart != QCA_CFG_PHYSICAL_ADDRESS ||
        resource->u.Memory.Length < QCA_CFG_LENGTH) {
      continue;
    }

    context->CfgBase = MmMapIoSpace(
      resource->u.Memory.Start,
      QCA_CFG_LENGTH,
      MmNonCached
      );
    if (context->CfgBase == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }

    endpointId = READ_REGISTER_ULONG((PULONG)context->CfgBase);
    SetValue(Device, L"EndpointId", endpointId);
    if (endpointId != QCA6390_ID) {
      MmUnmapIoSpace(context->CfgBase, QCA_CFG_LENGTH);
      context->CfgBase = NULL;
      return STATUS_DEVICE_NOT_CONNECTED;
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
  PDEVICE_CONTEXT context = DeviceGetContext(Device);

  UNREFERENCED_PARAMETER(ResourcesTranslated);
  if (context->CfgBase != NULL) {
    MmUnmapIoSpace(context->CfgBase, QCA_CFG_LENGTH);
    context->CfgBase = NULL;
  }
  return STATUS_SUCCESS;
}

NTSTATUS
EvtDriverDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
  WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
  WDF_OBJECT_ATTRIBUTES attributes;
  WDFDEVICE device;
  PDEVICE_CONTEXT context;
  NTSTATUS status;

  UNREFERENCED_PARAMETER(Driver);

  WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);
  pnpCallbacks.EvtDevicePrepareHardware = EvtDevicePrepareHardware;
  pnpCallbacks.EvtDeviceReleaseHardware = EvtDeviceReleaseHardware;
  WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnpCallbacks);

  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DEVICE_CONTEXT);
  status = WdfDeviceCreate(&DeviceInit, &attributes, &device);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  context = DeviceGetContext(device);
  context->CfgBase = NULL;
  return CreateDiagnosticChild(device);
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
  WDF_DRIVER_CONFIG config;
  WDF_DRIVER_CONFIG_INIT(&config, EvtDriverDeviceAdd);
  return WdfDriverCreate(
    DriverObject,
    RegistryPath,
    WDF_NO_OBJECT_ATTRIBUTES,
    &config,
    WDF_NO_HANDLE
    );
}

