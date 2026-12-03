/*
 * r8skeys.sys - the side keys of the Exynos 990 Galaxy S20 phones for Windows
 * (KMDF HID minidriver, lower filter under mshidkmdf.sys).
 *
 * All six phones (S20 FE, S20, S20+, S20 Ultra) wire the keys the same way
 * (Samsung DT gpio_keys; Mu-Silicium's KeypadDeviceLib reads the same pins):
 *   volume up    gpa0-3   active low
 *   volume down  gpa0-4   active low
 *   power        gpa2-4   active low
 * in the ALIVE pin controller at 0x15850000 (bank stride 0x20, CON +0, DAT +4).
 * The pins are read every 20 ms; no interrupt.
 *
 * Windows sees a HID consumer control (volume up / down: the volume flyout) and, for the
 * power key, a HID system control (System Power Down: Windows does what "When I press
 * the power button" says in the power options), as tablets' buttons do. No keyboard:
 * Windows only pops the touch keyboard up when no hardware keyboard is attached.
 * Device Parameters\PowerKey (DWORD): 2 = power button (default), 1 = Windows key (adds a
 * HID keyboard: the touch keyboard then stops popping up by itself; power + volume down
 * is Ctrl+Alt+Del), 0 = the power key does nothing.
 *
 * The page is mapped directly, not taken from _CRS: the touch driver already
 * claims the ALIVE block in its _CRS, and a second claim would conflict.
 *
 * Binds to ACPI\RWOA0006 (DSDT \_SB.KEYS). Registry (Device Parameters):
 * Presses (count), LastKeys (bit 0 up, 1 down, 2 power), Con (pin functions found).
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>

#define PINCTRL_ALIVE   0x15850000ULL
#define PINCTRL_SIZE    0x1000
#define BANK_GPA0       0x000
#define BANK_GPA2       0x040
#define GPIO_CON        0x00
#define GPIO_DAT        0x04
#define PIN_VOLUP       3       /* gpa0 */
#define PIN_VOLDOWN     4       /* gpa0 */
#define PIN_POWER       4       /* gpa2 */
#define POLL_MS         20

#define KEY_UP          0x1
#define KEY_DOWN        0x2
#define KEY_POWER       0x4

#define REPORTID_CONSUMER   1
#define REPORTID_KEYBOARD   2
#define REPORTID_SYSTEM     3

#define HID_MOD_LCTRL   0x01
#define HID_MOD_LALT    0x04
#define HID_MOD_LGUI    0x08
#define HID_KEY_DELETE  0x4C

static const UCHAR g_DescConsumer[] = {
    0x05, 0x0C,             /* Usage Page (Consumer) */
    0x09, 0x01,             /* Usage (Consumer Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, REPORTID_CONSUMER,/*   Report ID */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x02,             /*   Report Count (2) */
    0x09, 0xE9,             /*   Usage (Volume Increment) */
    0x09, 0xEA,             /*   Usage (Volume Decrement) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x95, 0x06,             /*   Report Count (6) */
    0x81, 0x03,             /*   Input (Const) */
    0xC0,                   /* End Collection */
};

static const UCHAR g_DescSystem[] = {
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x80,             /* Usage (System Control) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, REPORTID_SYSTEM,  /*   Report ID */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x01,             /*   Report Count (1) */
    0x09, 0x81,             /*   Usage (System Power Down) */
    0x81, 0x02,             /*   Input (Data,Var,Abs) */
    0x95, 0x07,             /*   Report Count (7) */
    0x81, 0x03,             /*   Input (Const) */
    0xC0,                   /* End Collection */
};

static const UCHAR g_DescKeyboard[] = {
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x06,             /* Usage (Keyboard) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, REPORTID_KEYBOARD,/*   Report ID */
    0x05, 0x07,             /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,             /*   Usage Minimum (Left Control) */
    0x29, 0xE7,             /*   Usage Maximum (Right GUI) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x01,             /*   Logical Maximum (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x08,             /*   Report Count (8) */
    0x81, 0x02,             /*   Input (Data,Var,Abs): modifiers */
    0x95, 0x01,             /*   Report Count (1) */
    0x75, 0x08,             /*   Report Size (8) */
    0x81, 0x03,             /*   Input (Const): reserved */
    0x95, 0x06,             /*   Report Count (6) */
    0x75, 0x08,             /*   Report Size (8) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x65,             /*   Logical Maximum (101) */
    0x19, 0x00,             /*   Usage Minimum (0) */
    0x29, 0x65,             /*   Usage Maximum (101) */
    0x81, 0x00,             /*   Input (Data,Array): keys */
    0xC0                    /* End Collection */
};

#include <pshpack1.h>
typedef struct _CONSUMER_REPORT {
    UCHAR ReportId;
    UCHAR Keys;             /* bit 0 volume up, bit 1 volume down */
} CONSUMER_REPORT;

typedef struct _SYSTEM_REPORT {
    UCHAR ReportId;
    UCHAR Buttons;          /* bit 0 System Power Down */
} SYSTEM_REPORT;

typedef struct _KEYBOARD_REPORT {
    UCHAR ReportId;
    UCHAR Modifiers;
    UCHAR Reserved;
    UCHAR Key[6];
} KEYBOARD_REPORT;
#include <poppack.h>



typedef struct _DEVICE_CONTEXT {
    WDFDEVICE       Device;
    WDFQUEUE        ReadQueue;
    volatile UCHAR *Alive;
    PKTHREAD        Thread;
    KEVENT          StopEvent;
    ULONG           PowerKey;
    UCHAR           Desc[sizeof(g_DescConsumer) + sizeof(g_DescKeyboard) + sizeof(g_DescSystem)];
    USHORT          DescLen;
    UCHAR           LastSystem;
    UCHAR           LastConsumer;
    UCHAR           LastModifiers;
    UCHAR           LastKey;
    BOOLEAN         Pending;        /* a changed report could not be delivered yet */
    LONG            Presses;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY EvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT EvtD0Exit;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL EvtInternalIoctl;
KSTART_ROUTINE KeysThread;

static VOID
SetValue(PDEVICE_CONTEXT Ctx, PCWSTR Name, ULONG Value)
{
    WDFKEY key;
    UNICODE_STRING name;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        return;
    }
    RtlInitUnicodeString(&name, Name);
    (VOID)WdfRegistryAssignULong(key, &name, Value);
    WdfRegistryClose(key);
}

static ULONG
Rd32(volatile UCHAR *Base, ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + Off));
}

/* Make a pin a plain input (function 0) unless it already is one or an external interrupt (0xF). */
static VOID
MakeInput(volatile UCHAR *Bank, ULONG Pin)
{
    ULONG con = Rd32(Bank, GPIO_CON), f = (con >> (Pin * 4)) & 0xF;

    if (f != 0x0 && f != 0xF) {
        WRITE_REGISTER_ULONG((volatile ULONG *)(Bank + GPIO_CON), con & ~(0xFu << (Pin * 4)));
    }
}

static UCHAR
ReadKeys(PDEVICE_CONTEXT Ctx)
{
    ULONG a0 = Rd32(Ctx->Alive + BANK_GPA0, GPIO_DAT), a2 = Rd32(Ctx->Alive + BANK_GPA2, GPIO_DAT);
    UCHAR keys = 0;

    if ((a0 & (1u << PIN_VOLUP)) == 0) {
        keys |= KEY_UP;
    }
    if ((a0 & (1u << PIN_VOLDOWN)) == 0) {
        keys |= KEY_DOWN;
    }
    if ((a2 & (1u << PIN_POWER)) == 0) {
        keys |= KEY_POWER;
    }
    return keys;
}

/* Complete one pended IOCTL_HID_READ_REPORT; FALSE if HID class has none waiting. */
static BOOLEAN
Deliver(PDEVICE_CONTEXT Ctx, const VOID *Data, ULONG Size)
{
    WDFREQUEST req;
    WDFMEMORY mem;
    NTSTATUS status;

    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Ctx->ReadQueue, &req))) {
        return FALSE;
    }
    status = WdfRequestRetrieveOutputMemory(req, &mem);
    if (NT_SUCCESS(status)) {
        status = WdfMemoryCopyFromBuffer(mem, 0, (PVOID)Data, Size);
    }
    WdfRequestCompleteWithInformation(req, status, NT_SUCCESS(status) ? Size : 0);
    return TRUE;
}

static VOID
Update(PDEVICE_CONTEXT Ctx, UCHAR Keys)
{
    UCHAR consumer = 0, mods = 0, key = 0, sys = 0;
    BOOLEAN ok = TRUE;

    if (Ctx->PowerKey == 2 && (Keys & KEY_POWER)) {
        sys = 1;
    }
    if (Ctx->PowerKey == 1 && (Keys & (KEY_POWER | KEY_DOWN)) == (KEY_POWER | KEY_DOWN)) {
        mods = HID_MOD_LCTRL | HID_MOD_LALT;        /* Ctrl+Alt+Del */
        key = HID_KEY_DELETE;
    } else {
        if ((Keys & KEY_POWER) && Ctx->PowerKey == 1) {
            mods = HID_MOD_LGUI;
        }
        if (Keys & KEY_DOWN) {
            consumer |= 0x2;
        }
    }
    if (Keys & KEY_UP) {
        consumer |= 0x1;
    }

    if (consumer != Ctx->LastConsumer) {
        CONSUMER_REPORT rep = { REPORTID_CONSUMER, consumer };

        if (Deliver(Ctx, &rep, sizeof(rep))) {
            Ctx->LastConsumer = consumer;
        } else {
            ok = FALSE;
        }
    }
    if (Ctx->PowerKey == 2 && sys != Ctx->LastSystem) {
        SYSTEM_REPORT rep = { REPORTID_SYSTEM, sys };

        if (Deliver(Ctx, &rep, sizeof(rep))) {
            Ctx->LastSystem = sys;
        } else {
            ok = FALSE;
        }
    }
    if (Ctx->PowerKey == 1 && (mods != Ctx->LastModifiers || key != Ctx->LastKey)) {
        KEYBOARD_REPORT rep;

        RtlZeroMemory(&rep, sizeof(rep));
        rep.ReportId = REPORTID_KEYBOARD;
        rep.Modifiers = mods;
        rep.Key[0] = key;
        if (Deliver(Ctx, &rep, sizeof(rep))) {
            Ctx->LastModifiers = mods;
            Ctx->LastKey = key;
        } else {
            ok = FALSE;
        }
    }
    Ctx->Pending = !ok;     /* retry on the next poll: a lost "released" would leave a key stuck */
}

VOID
KeysThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    LARGE_INTEGER poll;
    UCHAR last = 0xFF, keys;

    poll.QuadPart = -10000LL * POLL_MS;
    for (;;) {
        if (KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &poll) == STATUS_SUCCESS) {
            break;
        }
        keys = ReadKeys(ctx);
        if (keys != last || ctx->Pending) {
            if (keys != last && last != 0xFF && (keys & ~last) != 0) {
                ctx->Presses++;
                SetValue(ctx, L"Presses", (ULONG)ctx->Presses);
                SetValue(ctx, L"LastKeys", keys);
            }
            last = keys;
            Update(ctx, keys);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS
EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PHYSICAL_ADDRESS pa;
    WDFKEY key;
    UNICODE_STRING name;
    ULONG v;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    pa.QuadPart = (LONGLONG)PINCTRL_ALIVE;
    ctx->Alive = (volatile UCHAR *)MmMapIoSpaceEx(pa, PINCTRL_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (ctx->Alive == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    ctx->PowerKey = 2;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&name, L"PowerKey");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &v)) && v <= 2) {
            ctx->PowerKey = v;
        }
        WdfRegistryClose(key);
    }
    /* The report descriptor: volume always; then the keyboard (Windows key) or the power button. */
    RtlCopyMemory(ctx->Desc, g_DescConsumer, sizeof(g_DescConsumer));
    ctx->DescLen = sizeof(g_DescConsumer);
    if (ctx->PowerKey == 1) {
        RtlCopyMemory(ctx->Desc + ctx->DescLen, g_DescKeyboard, sizeof(g_DescKeyboard));
        ctx->DescLen += sizeof(g_DescKeyboard);
    } else if (ctx->PowerKey == 2) {
        RtlCopyMemory(ctx->Desc + ctx->DescLen, g_DescSystem, sizeof(g_DescSystem));
        ctx->DescLen += sizeof(g_DescSystem);
    }

    SetValue(ctx, L"Con", (Rd32(ctx->Alive + BANK_GPA0, GPIO_CON) & 0xFF000) | ((Rd32(ctx->Alive + BANK_GPA2, GPIO_CON) >> 16) & 0xF));
    MakeInput(ctx->Alive + BANK_GPA0, PIN_VOLUP);
    MakeInput(ctx->Alive + BANK_GPA0, PIN_VOLDOWN);
    MakeInput(ctx->Alive + BANK_GPA2, PIN_POWER);
    return STATUS_SUCCESS;
}

NTSTATUS
EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (ctx->Alive != NULL) {
        MmUnmapIoSpace((PVOID)ctx->Alive, PINCTRL_SIZE);
        ctx->Alive = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
EvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Previous)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    HANDLE h;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Previous);
    KeClearEvent(&ctx->StopEvent);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, KeysThread, ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&ctx->Thread, NULL);
    ZwClose(h);
    return status;
}

NTSTATUS
EvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Target);
    KeSetEvent(&ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    if (ctx->Thread != NULL) {
        KeWaitForSingleObject(ctx->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(ctx->Thread);
        ctx->Thread = NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS
CopyOut(WDFREQUEST Request, const VOID *Data, ULONG Size)
{
    WDFMEMORY mem;
    NTSTATUS status = WdfRequestRetrieveOutputMemory(Request, &mem);

    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = WdfMemoryCopyFromBuffer(mem, 0, (PVOID)Data, Size);
    if (NT_SUCCESS(status)) {
        WdfRequestSetInformation(Request, Size);
    }
    return status;
}

VOID
EvtInternalIoctl(WDFQUEUE Queue, WDFREQUEST Request, size_t OutLen, size_t InLen, ULONG Code)
{
    PDEVICE_CONTEXT ctx = GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status;

    UNREFERENCED_PARAMETER(OutLen);
    UNREFERENCED_PARAMETER(InLen);

    switch (Code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
    {
        HID_DESCRIPTOR hd;

        RtlZeroMemory(&hd, sizeof(hd));
        hd.bLength = sizeof(HID_DESCRIPTOR);
        hd.bDescriptorType = 0x21;
        hd.bcdHID = 0x0111;
        hd.bCountry = 0;
        hd.bNumDescriptors = 1;
        hd.DescriptorList[0].bReportType = 0x22;
        hd.DescriptorList[0].wReportLength = ctx->DescLen;
        status = CopyOut(Request, &hd, sizeof(hd));
    }
        break;

    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        status = CopyOut(Request, ctx->Desc, ctx->DescLen);
        break;

    case IOCTL_HID_GET_DEVICE_ATTRIBUTES: {
        HID_DEVICE_ATTRIBUTES attr;

        RtlZeroMemory(&attr, sizeof(attr));
        attr.Size = sizeof(attr);
        attr.VendorID = 0x04E8;         /* Samsung */
        attr.ProductID = 0x0990;        /* Exynos 990 keys (made up) */
        attr.VersionNumber = 0x0100;
        status = CopyOut(Request, &attr, sizeof(attr));
        break;
    }

    case IOCTL_HID_READ_REPORT:
        status = WdfRequestForwardToIoQueue(Request, ctx->ReadQueue);
        if (NT_SUCCESS(status)) {
            return;                     /* completed by the thread with the next key change */
        }
        break;

    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
    case IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST:
        status = STATUS_SUCCESS;
        break;

    default:
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    WdfRequestComplete(Request, status);
}

NTSTATUS
EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qcfg;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    WdfFdoInitSetFilter(Init);      /* lower filter under mshidkmdf.sys */

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    pnp.EvtDeviceD0Exit = EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&Init, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ctx = GetContext(device);
    ctx->Device = device;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
    qcfg.EvtIoInternalDeviceControl = EvtInternalIoctl;
    status = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qcfg, WdfIoQueueDispatchManual);
    qcfg.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->ReadQueue);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
