/*
 * r8sbatt.sys - the battery of the Exynos 990 Galaxy S20 phones for Windows
 * (KMDF battery miniclass driver on battc.sys).
 *
 * Every S20 has a MAX77705 (charger, fuel gauge, USB-C) on the HSI2C_7 pins,
 * gpp1-6/7 in the PERIC0 pin controller (0x10430000, gpp1 at +0x20). Windows has
 * no driver for that I2C controller, so the bus is bit-banged here, like the
 * touch driver does on HSI2C_15. The battery side only reads; the USB-C side below writes
 * the charger mode and the MUIC switch.
 *
 *   fuel gauge 0x36: RepSOC 0x06 (1/256 %), VCell 0x09 (78.125 uV), Current 0x0A
 *                    and AvgCurrent 0x0B (1.5625 uV / Rsense), RepCap 0x05,
 *                    FullCapRep 0x35, DesignCap 0x18, Temp 0x08 (1/256 C), Cycles 0x17
 *   charger    0x69: DETAILS_00 0xB3 bits 6:5 CHGIN_DTLS (3 = charger plugged in)
 *                    DETAILS_01 0xB4 bits 3:0 CHG_DTLS (0-3 charging, 4 done)
 *
 * Capacity unit: Samsung's driver uses raw * fg_resistor / 2 mAh, fg_resistor 2 on
 * the S20 FE / S20 / S20+ and 5 on the S20 Ultra. Told apart by DesignCap (the
 * Ultra's model is ~0x0708, the others ~0x0E00-0x0FF8); Device Parameters\FgResistor
 * overrides. Windows wants mWh: mAh * 3.85 V.
 *
 * Which of gpp1-6/7 is SCL is probed (the fuel gauge must answer).
 *
 * USB-C: every 500 ms the CCIC's CC state is read. An OTG device (we are the power source)
 * gets the charger's 5 V boost and the D+/D- switch routed to the USB PHY (the MUIC opens it
 * on every attach); a charger or PC, or nothing, gets buck + charging and no boost. Before
 * this, UEFI's boost stayed on in Windows whatever was plugged in later.
 *
 * Binds to ACPI\RWOA0007 (DSDT \_SB.BATT). Registry (Device Parameters), for
 * debugging: Found (0 = no answer, else the SCL pin), Percent, mV, mA, Online, CcStat,
 * ChargerMode, OtgOn, and the USB controller's registers (Usb*: PHY UTMI/HSP, DWC3
 * GCTL/GUCTL/GUSB2PHYCFG, xHCI PORTSC), refreshed when an OTG device is attached.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include <ntstrsafe.h>

#define PINCTRL_PERIC0  0x10430000ULL
#define PINCTRL_SIZE    0x1000
#define BANK_GPP1       0x020
#define GPIO_CON        0x00
#define GPIO_DAT        0x04
#define FUNC_INPUT      0x0
#define FUNC_OUTPUT     0x1
#define HALF_US         3

#define FG_ADDR         0x36
#define CHG_ADDR        0x69
#define FG_REPCAP       0x05
#define FG_REPSOC       0x06
#define FG_TEMP         0x08
#define FG_VCELL        0x09
#define FG_CURRENT      0x0A
#define FG_AVGCURRENT   0x0B
#define FG_CYCLES       0x17
#define FG_DESIGNCAP    0x18
#define FG_FULLCAPREP   0x35
#define CHG_DETAILS_00  0xB3
#define CHG_DETAILS_01  0xB4

#define NOMINAL_MV      3850
#define TICK_MS         500             /* USB-C state */
#define REFRESH_TICKS   10              /* battery every 5 s */

/* Charger mode (CHG_CNFG_00 [3:0]) and the USB-C controller (CCIC) page. */
#define CHG_CNFG_00     0xB7
#define CHG_CNFG_02     0xB9            /* [7:6] OTG_ILIM, 1 = 900 mA */
#define CHG_CNFG_06     0xBD            /* [3:2] CHGPROT, 3 = unlocked */
#define MODE_OTG_BITS   0x0A            /* boost + OTG: 4 -> E, 5 -> F, 0 -> A */
#define MODE_BUCK_CHG   0x05
#define USBC_ADDR       0x25
#define USBC_UIC_INT    0x02
#define USBC_CC_STATUS0 0x0A            /* [2:0] CCStat: 0 none, 1 we sink (charger/PC), 2 we source (OTG device) */
#define USBC_OP_WRITE   0x21
#define USBC_OP_END     0x41
#define USBC_OP_READ    0x51
#define OP_CTRL1_W      0x06
#define OP_CCCTRL1_R    0x0B
#define OP_CCCTRL1_W    0x0C
#define OP_CCCTRL2_R    0x0D
#define OP_CCCTRL3_R    0x0F
#define OP_CTRLREG3_R   0x1C
#define OP_CTRLREG3_W   0x1D
#define CCCTRL1_DRP     0x19            /* CCSrcSnk | CCSnkSrc | CCDetEn: Samsung's default (max77705_usbc probe) */
#define CTRLREG3_LOCKERR 0x02           /* lock error enable: with it the CC lines stay open after an error */
#define USBC_STATUS1    0x06
#define USBC_CC_STATUS1 0x0B
#define MUIC_COM_USB    0x09
#define CC_NONE         0
#define CC_SINK         1
#define CC_SOURCE       2

/* USB registers shown in Device Parameters (read only). */
#define USB_PHY_BASE    0x10C00000ULL   /* USBCON_UTMI +0x50, USBCON_HSP +0x54 */
#define DWC3_BASE       0x10E00000ULL   /* xHCI caps at +0, DWC3 globals at +0xC100 */
#define BATTERY_TAG     1

typedef struct _READING {
    BOOLEAN Valid;
    ULONG   Percent;        /* 0..100 */
    ULONG   Milli;          /* tenths of a percent, 0..1000 */
    ULONG   mV;
    LONG    mA;             /* average, + charging, - discharging */
    ULONG   RemainingmAh;
    ULONG   FullmAh;
    ULONG   DesignmAh;
    LONG    TenthsC;
    ULONG   Cycles;
    BOOLEAN Online;
    BOOLEAN Charging;
} READING;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE       Device;
    WDFWAITLOCK     Lock;           /* bus and Last */
    WDFWAITLOCK     ClassLock;
    PVOID           ClassHandle;
    WDFTIMER        Timer;
    volatile UCHAR *Gpp1;
    ULONG           PinScl;
    ULONG           PinSda;
    BOOLEAN         Found;
    ULONG           FgResistor;     /* 0 = from DesignCap */
    READING         Last;
    LONGLONG        LastTime;
    ULONG           Tick;
    UCHAR           CcStat;         /* last seen, 0xFF = not read yet */
    BOOLEAN         UsbcOk;
    ULONG           OtgOn;          /* times the 5 V output was switched on */
    BOOLEAN         ForceOtg;       /* registry ForceOtg = 1: 5 V out unless a charger/PC is seen */
    BOOLEAN         Boosting;       /* 5 V output on (OTG) */
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE EvtReleaseHardware;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT EvtSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP EvtSelfManagedIoCleanup;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS EvtWdmPreprocess;
EVT_WDF_TIMER EvtTimer;

/* ---------------------------------------------------------------- registry */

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

/* ---------------------------------------------------------------- bit-banged I2C */

static ULONG Rd(PDEVICE_CONTEXT Ctx, ULONG Off) { return READ_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpp1 + Off)); }
static VOID  Wr(PDEVICE_CONTEXT Ctx, ULONG Off, ULONG V) { WRITE_REGISTER_ULONG((volatile ULONG *)(Ctx->Gpp1 + Off), V); }

static VOID
Func(PDEVICE_CONTEXT Ctx, ULONG Pin, ULONG F)
{
    Wr(Ctx, GPIO_CON, (Rd(Ctx, GPIO_CON) & ~(0xFu << (Pin * 4))) | (F << (Pin * 4)));
}

static ULONG Get(PDEVICE_CONTEXT Ctx, ULONG Pin) { return (Rd(Ctx, GPIO_DAT) >> Pin) & 1; }

#define WAIT()          KeStallExecutionProcessor(HALF_US)
#define LOW(p)          Func(Ctx, (p), FUNC_OUTPUT)     /* DAT preset to 0 */
#define RELEASE(p)      Func(Ctx, (p), FUNC_INPUT)

static VOID
SclHigh(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    RELEASE(Ctx->PinScl);
    for (i = 0; i < 10000 && !Get(Ctx, Ctx->PinScl); i++) {     /* clock stretching */
        KeStallExecutionProcessor(1);
    }
}

static VOID
Start(PDEVICE_CONTEXT Ctx)      /* also a repeated start (SCL low on entry) */
{
    RELEASE(Ctx->PinSda); WAIT();
    SclHigh(Ctx);         WAIT();
    LOW(Ctx->PinSda);     WAIT();
    LOW(Ctx->PinScl);     WAIT();
}

static VOID
Stop(PDEVICE_CONTEXT Ctx)
{
    LOW(Ctx->PinSda);     WAIT();
    SclHigh(Ctx);         WAIT();
    RELEASE(Ctx->PinSda); WAIT();
}

static BOOLEAN
WriteByte(PDEVICE_CONTEXT Ctx, UCHAR B)
{
    BOOLEAN ack;
    int i;

    for (i = 7; i >= 0; i--) {
        if ((B >> i) & 1) { RELEASE(Ctx->PinSda); } else { LOW(Ctx->PinSda); }
        WAIT();
        SclHigh(Ctx);
        WAIT();
        LOW(Ctx->PinScl);
    }
    RELEASE(Ctx->PinSda);
    WAIT();
    SclHigh(Ctx);
    WAIT();
    ack = (BOOLEAN)(Get(Ctx, Ctx->PinSda) == 0);
    LOW(Ctx->PinScl);
    WAIT();
    return ack;
}

static UCHAR
ReadByte(PDEVICE_CONTEXT Ctx, BOOLEAN Ack)
{
    UCHAR v = 0;
    int i;

    RELEASE(Ctx->PinSda);
    for (i = 0; i < 8; i++) {
        WAIT();
        SclHigh(Ctx);
        WAIT();
        v = (UCHAR)((v << 1) | Get(Ctx, Ctx->PinSda));
        LOW(Ctx->PinScl);
    }
    if (Ack) { LOW(Ctx->PinSda); } else { RELEASE(Ctx->PinSda); }
    WAIT();
    SclHigh(Ctx);
    WAIT();
    LOW(Ctx->PinScl);
    RELEASE(Ctx->PinSda);
    return v;
}

/* Take the pins and free a stuck bus (nine clocks). */
static BOOLEAN
Setup(PDEVICE_CONTEXT Ctx)
{
    ULONG i;

    RELEASE(Ctx->PinScl);
    RELEASE(Ctx->PinSda);
    Wr(Ctx, GPIO_DAT, Rd(Ctx, GPIO_DAT) & ~((1u << Ctx->PinScl) | (1u << Ctx->PinSda)));
    WAIT();
    for (i = 0; i < 9 && !Get(Ctx, Ctx->PinSda); i++) {
        LOW(Ctx->PinScl); WAIT();
        SclHigh(Ctx);     WAIT();
    }
    LOW(Ctx->PinScl);
    WAIT();
    Stop(Ctx);
    return (BOOLEAN)(Get(Ctx, Ctx->PinSda) && Get(Ctx, Ctx->PinScl));
}

/* SMBus read word (little endian): S addr+W reg Sr addr+R lo hi P. */
static BOOLEAN
ReadWord(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, USHORT *Value)
{
    BOOLEAN ok;
    UCHAR lo = 0, hi = 0;
    int tries;

    for (tries = 0; tries < 3; tries++) {
        Start(Ctx);
        ok = WriteByte(Ctx, (UCHAR)(Addr << 1)) && WriteByte(Ctx, Reg);
        if (ok) {
            Start(Ctx);
            ok = WriteByte(Ctx, (UCHAR)((Addr << 1) | 1));
            if (ok) {
                lo = ReadByte(Ctx, TRUE);
                hi = ReadByte(Ctx, FALSE);
            }
        }
        Stop(Ctx);
        if (ok) {
            *Value = (USHORT)(lo | (hi << 8));
            return TRUE;
        }
        KeStallExecutionProcessor(100);
    }
    return FALSE;
}

static BOOLEAN
ReadByteReg(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, UCHAR *Value)
{
    USHORT w;     /* a word read returns the register and the next one */

    if (!ReadWord(Ctx, Addr, Reg, &w)) {
        return FALSE;
    }
    *Value = (UCHAR)w;
    return TRUE;
}

/* S addr+W reg data... P */
static BOOLEAN
WriteRegs(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, const UCHAR *Data, ULONG Len)
{
    BOOLEAN ok;
    ULONG i;
    int tries;

    for (tries = 0; tries < 3; tries++) {
        Start(Ctx);
        ok = WriteByte(Ctx, (UCHAR)(Addr << 1)) && WriteByte(Ctx, Reg);
        for (i = 0; ok && i < Len; i++) {
            ok = WriteByte(Ctx, Data[i]);
        }
        Stop(Ctx);
        if (ok) {
            return TRUE;
        }
        KeStallExecutionProcessor(100);
    }
    return FALSE;
}

static BOOLEAN
WriteReg(PDEVICE_CONTEXT Ctx, UCHAR Addr, UCHAR Reg, UCHAR Value)
{
    return WriteRegs(Ctx, Addr, Reg, &Value, 1);
}

/* ---------------------------------------------------------------- MAX77705 */

static VOID
Refresh(PDEVICE_CONTEXT Ctx)
{
    READING r;
    USHORT soc, vcell, avg, rep, full, design, temp, cycles;
    UCHAR d0, d1;
    ULONG res;
    LARGE_INTEGER now;

    RtlZeroMemory(&r, sizeof(r));
    KeQuerySystemTimePrecise(&now);

    if (Ctx->Found &&
        ReadWord(Ctx, FG_ADDR, FG_REPSOC, &soc) &&
        ReadWord(Ctx, FG_ADDR, FG_VCELL, &vcell) &&
        ReadWord(Ctx, FG_ADDR, FG_AVGCURRENT, &avg) &&
        ReadWord(Ctx, FG_ADDR, FG_REPCAP, &rep) &&
        ReadWord(Ctx, FG_ADDR, FG_FULLCAPREP, &full) &&
        ReadWord(Ctx, FG_ADDR, FG_DESIGNCAP, &design)) {
        res = Ctx->FgResistor ? Ctx->FgResistor : (design != 0 && design < 0x0C00 ? 5 : 2);

        r.Valid = TRUE;
        r.Milli = ((ULONG)(soc >> 8) * 10) + ((soc & 0xFF) * 10 / 256);
        if (r.Milli > 1000) {
            r.Milli = 1000;
        }
        r.Percent = (r.Milli + 5) / 10;
        if (r.Percent > 100) {
            r.Percent = 100;
        }
        r.mV = (ULONG)vcell * 78125 / 1000000;
        r.mA = (LONG)(SHORT)avg * 15625 * (LONG)res / 100000;
        r.RemainingmAh = (ULONG)rep * res / 2;
        r.FullmAh = (ULONG)full * res / 2;
        r.DesignmAh = (ULONG)design * res / 2;
        if (ReadWord(Ctx, FG_ADDR, FG_TEMP, &temp)) {
            r.TenthsC = (LONG)(SHORT)temp * 10 / 256;
        }
        if (ReadWord(Ctx, FG_ADDR, FG_CYCLES, &cycles)) {
            r.Cycles = cycles / 100;        /* register counts 1% steps */
        }
        if (ReadByteReg(Ctx, CHG_ADDR, CHG_DETAILS_00, &d0) && ReadByteReg(Ctx, CHG_ADDR, CHG_DETAILS_01, &d1)) {
            r.Online = (BOOLEAN)(((d0 >> 5) & 3) == 3);
            r.Charging = (BOOLEAN)(r.Online && (d1 & 0xF) <= 3);
        } else {
            r.Online = (BOOLEAN)(r.mA > 0);
            r.Charging = r.Online;
        }
        if (Ctx->Boosting && r.mA <= 0) {
            /* Our own 5 V on the port (OTG) reads as a valid input: not a charger. */
            r.Online = FALSE;
            r.Charging = FALSE;
        }
    }

    Ctx->Last = r;
    Ctx->LastTime = now.QuadPart;
}

/* Fresh enough reading (re-reads after a second). Lock held by the caller. */
static VOID
GetReading(PDEVICE_CONTEXT Ctx, READING *Out)
{
    LARGE_INTEGER now;

    KeQuerySystemTimePrecise(&now);
    if (!Ctx->Last.Valid || now.QuadPart - Ctx->LastTime > 10000000LL) {
        Refresh(Ctx);
    }
    *Out = Ctx->Last;
}

/* ---------------------------------------------------------------- battery class callbacks */

static NTSTATUS
QueryTag(PVOID Context, PULONG BatteryTag)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;

    if (!ctx->Found) {
        *BatteryTag = BATTERY_TAG_INVALID;
        return STATUS_NO_SUCH_DEVICE;
    }
    *BatteryTag = BATTERY_TAG;
    return STATUS_SUCCESS;
}

#define CopyString(S, B, L, R)  CopyBytes(S, (ULONG)sizeof(S), B, L, R)

static NTSTATUS
CopyBytes(PCWSTR S, ULONG size, PVOID Buffer, ULONG BufferLength, PULONG Returned)
{

    *Returned = size;
    if (BufferLength < size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, S, size);
    return STATUS_SUCCESS;
}

static ULONG ToMwh(ULONG mAh) { return mAh * NOMINAL_MV / 1000; }

static NTSTATUS
QueryInformation(PVOID Context, ULONG BatteryTag, BATTERY_QUERY_INFORMATION_LEVEL Level, LONG AtRate,
                 PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    READING r;
    ULONG value = 0;
    PVOID src = &value;
    ULONG size = sizeof(ULONG);
    BATTERY_INFORMATION info;

    UNREFERENCED_PARAMETER(AtRate);
    *ReturnedLength = 0;
    if (BatteryTag != BATTERY_TAG) {
        return STATUS_NO_SUCH_DEVICE;
    }

    WdfWaitLockAcquire(ctx->Lock, NULL);
    GetReading(ctx, &r);
    WdfWaitLockRelease(ctx->Lock);

    switch (Level) {
    case BatteryInformation:
        RtlZeroMemory(&info, sizeof(info));
        info.Capabilities = BATTERY_SYSTEM_BATTERY;
        info.Technology = 1;                                /* rechargeable */
        RtlCopyMemory(info.Chemistry, "LION", 4);
        info.DesignedCapacity = ToMwh(r.DesignmAh ? r.DesignmAh : 4000);
        info.FullChargedCapacity = ToMwh(r.FullmAh ? r.FullmAh : (r.DesignmAh ? r.DesignmAh : 4000));
        info.DefaultAlert1 = info.FullChargedCapacity * 7 / 100;    /* low */
        info.DefaultAlert2 = info.FullChargedCapacity * 4 / 100;    /* critical */
        info.CriticalBias = 0;
        info.CycleCount = r.Cycles;
        src = &info;
        size = sizeof(info);
        break;

    case BatteryTemperature:
        value = (ULONG)(r.TenthsC + 2732);                  /* tenths of a kelvin */
        break;

    case BatteryEstimatedTime:
        value = BATTERY_UNKNOWN_TIME;
        if (r.Valid && !r.Online && r.mA < -10) {
            value = (ULONG)((ULONGLONG)r.RemainingmAh * 3600 / (ULONG)(-r.mA));
        }
        break;

    case BatteryDeviceName:
        return CopyString(L"Galaxy S20 battery", Buffer, BufferLength, ReturnedLength);
    case BatteryManufactureName:
        return CopyString(L"Samsung", Buffer, BufferLength, ReturnedLength);
    case BatteryUniqueID:
        return CopyString(L"EXYNOS990-MAX77705", Buffer, BufferLength, ReturnedLength);
    case BatterySerialNumber:
        return CopyString(L"0", Buffer, BufferLength, ReturnedLength);

    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    *ReturnedLength = size;
    if (BufferLength < size) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlCopyMemory(Buffer, src, size);
    return STATUS_SUCCESS;
}

static NTSTATUS
SetInformation(PVOID Context, ULONG BatteryTag, BATTERY_SET_INFORMATION_LEVEL Level, PVOID Buffer)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS
QueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS Status)
{
    PDEVICE_CONTEXT ctx = (PDEVICE_CONTEXT)Context;
    READING r;

    if (BatteryTag != BATTERY_TAG) {
        return STATUS_NO_SUCH_DEVICE;
    }
    WdfWaitLockAcquire(ctx->Lock, NULL);
    GetReading(ctx, &r);
    WdfWaitLockRelease(ctx->Lock);

    RtlZeroMemory(Status, sizeof(*Status));
    if (!r.Valid) {
        Status->PowerState = BATTERY_POWER_ON_LINE;
        Status->Capacity = BATTERY_UNKNOWN_CAPACITY;
        Status->Voltage = BATTERY_UNKNOWN_VOLTAGE;
        Status->Rate = (LONG)BATTERY_UNKNOWN_RATE;
        return STATUS_SUCCESS;
    }
    if (r.Online) {
        Status->PowerState |= BATTERY_POWER_ON_LINE;
    }
    if (r.Charging) {
        Status->PowerState |= BATTERY_CHARGING;
    } else if (!r.Online) {
        Status->PowerState |= BATTERY_DISCHARGING;
    }
    if (!r.Online && r.Percent <= 4) {
        Status->PowerState |= BATTERY_CRITICAL;
    }
    /* Windows shows Capacity / FullChargedCapacity: scale the gauge's own percentage. */
    Status->Capacity = ToMwh(r.FullmAh ? r.FullmAh : (r.DesignmAh ? r.DesignmAh : 4000)) * r.Milli / 1000;
    Status->Voltage = r.mV;
    Status->Rate = (LONG)((LONGLONG)r.mA * (LONGLONG)r.mV / 1000);
    return STATUS_SUCCESS;
}

static NTSTATUS
SetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY Notify)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Notify);
    /* The timer notifies on every change of percentage, plug or charging state. */
    return BatteryTag == BATTERY_TAG ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS
DisableStatusNotify(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- USB-C */

/* Route D+/D- to the USB PHY: the CCIC firmware opens its MUIC switch on every attach, and
   Samsung's MUIC driver closes it again with this mailbox command (as UsbHostDxe does). */
static VOID
UsbcComUsb(PDEVICE_CONTEXT Ctx)
{
    UCHAR cmd[2] = { OP_CTRL1_W, MUIC_COM_USB }, v = 0;
    USHORT echo = 0;
    int i;

    (VOID)ReadByteReg(Ctx, USBC_ADDR, USBC_UIC_INT, &v);           /* clear a stale APCmdRes */
    if (!WriteRegs(Ctx, USBC_ADDR, USBC_OP_WRITE, cmd, 2) || !WriteReg(Ctx, USBC_ADDR, USBC_OP_END, 0)) {
        return;
    }
    for (i = 0; i < 100; i++) {                                     /* up to 500 ms */
        KeStallExecutionProcessor(5000);
        if (ReadByteReg(Ctx, USBC_ADDR, USBC_UIC_INT, &v) && (v & 0x80)) {
            break;
        }
    }
    (VOID)ReadWord(Ctx, USBC_ADDR, USBC_OP_READ, &echo);
}

/* Charger mode for the USB-C state: an OTG device (we are the source) gets the 5 V boost;
   a charger or PC, or nothing, gets buck + charging. The boost is never left on against
   an incoming 5 V. Returns the mode written (or the current one). */
static UCHAR
UsbcSetMode(PDEVICE_CONTEXT Ctx, BOOLEAN Otg)
{
    UCHAR cnfg0 = 0, v = 0, mode, want;

    if (!ReadByteReg(Ctx, CHG_ADDR, CHG_CNFG_00, &cnfg0)) {
        return 0xFF;
    }
    mode = cnfg0 & 0x0F;
    want = Otg ? (UCHAR)(mode | MODE_OTG_BITS) : (UCHAR)(mode & ~MODE_OTG_BITS);
    if (!Otg && (want & 0x05) != 0x05) {
        want = MODE_BUCK_CHG;               /* never leave buck/charging off */
    }
    if (want == mode) {
        return mode;
    }
    if (ReadByteReg(Ctx, CHG_ADDR, CHG_CNFG_06, &v) && ((v >> 2) & 3) != 3) {
        (VOID)WriteReg(Ctx, CHG_ADDR, CHG_CNFG_06, (UCHAR)(v | 0x0C));
    }
    if (Otg && ReadByteReg(Ctx, CHG_ADDR, CHG_CNFG_02, &v)) {
        (VOID)WriteReg(Ctx, CHG_ADDR, CHG_CNFG_02, (UCHAR)((v & ~0xC0) | 0x40));
    }
    (VOID)WriteReg(Ctx, CHG_ADDR, CHG_CNFG_00, (UCHAR)((cnfg0 & 0xF0) | want));
    return want;
}

/* One CCIC mailbox command: opcode + data in, the first answer byte (after the echoed
   opcode) out. FALSE if the I2C failed or no answer came within 500 ms. */
static BOOLEAN
UsbcOpcode(PDEVICE_CONTEXT Ctx, UCHAR Op, const UCHAR *Data, ULONG Len, UCHAR *Answer)
{
    UCHAR cmd[4], v = 0;
    USHORT res = 0;
    ULONG i;

    if (Len > 3) {
        return FALSE;
    }
    cmd[0] = Op;
    for (i = 0; i < Len; i++) {
        cmd[1 + i] = Data[i];
    }
    (VOID)ReadByteReg(Ctx, USBC_ADDR, USBC_UIC_INT, &v);           /* clear a stale APCmdRes */
    if (!WriteRegs(Ctx, USBC_ADDR, USBC_OP_WRITE, cmd, 1 + Len) || !WriteReg(Ctx, USBC_ADDR, USBC_OP_END, 0)) {
        return FALSE;
    }
    for (i = 0; i < 100; i++) {
        KeStallExecutionProcessor(5000);
        if (ReadByteReg(Ctx, USBC_ADDR, USBC_UIC_INT, &v) && (v & 0x80)) {
            break;
        }
    }
    if (i == 100 || !ReadWord(Ctx, USBC_ADDR, USBC_OP_READ, &res) || (UCHAR)res != Op) {
        return FALSE;
    }
    if (Answer != NULL) {
        *Answer = (UCHAR)(res >> 8);
    }
    return TRUE;
}

/*
 * Once at start: what the CCIC's CC logic is set to, and Samsung's own start-up fix-ups.
 * Seen on the S20 FE in Windows: a charger attaches (CCStat 1) but a hub never does
 * (CCStat stays 0, so the 5 V boost never comes on), while the same hub works in TWRP,
 * where Samsung's max77705_usbc driver has run its probe. That probe clears the "lock
 * error" bit (CTRLREG3 bit 1, set when the CC lines were forced open, e.g. by the last
 * shutdown) and assumes CCCTRL1 = CCSrcSnk | CCSnkSrc | CCDetEn (dual role). Registry:
 * UsbcCcCtrl1/2/3, UsbcCtrlReg3 as found (0x100 = no answer), UsbcFixed (bit 0 lock error
 * cleared, bit 1 CCCTRL1 written), UsbcStatus1, UsbcCcStatus1. UsbcFix = 0 skips the
 * fix-ups.
 */
static VOID
UsbcSetup(PDEVICE_CONTEXT Ctx, BOOLEAN Fix)
{
    UCHAR c1 = 0, c2 = 0, c3 = 0, r3 = 0, v = 0, d;
    BOOLEAN ok1, ok2, ok3, okr;
    ULONG fixed = 0;

    ok1 = UsbcOpcode(Ctx, OP_CCCTRL1_R, NULL, 0, &c1);
    ok2 = UsbcOpcode(Ctx, OP_CCCTRL2_R, NULL, 0, &c2);
    ok3 = UsbcOpcode(Ctx, OP_CCCTRL3_R, NULL, 0, &c3);
    okr = UsbcOpcode(Ctx, OP_CTRLREG3_R, NULL, 0, &r3);
    SetValue(Ctx, L"UsbcCcCtrl1", ok1 ? c1 : 0x100);
    SetValue(Ctx, L"UsbcCcCtrl2", ok2 ? c2 : 0x100);
    SetValue(Ctx, L"UsbcCcCtrl3", ok3 ? c3 : 0x100);
    SetValue(Ctx, L"UsbcCtrlReg3", okr ? r3 : 0x100);

    if (Fix) {
        if (okr && (r3 & CTRLREG3_LOCKERR)) {
            d = (UCHAR)(r3 & ~CTRLREG3_LOCKERR);
            if (UsbcOpcode(Ctx, OP_CTRLREG3_W, &d, 1, NULL)) {
                fixed |= 1;
            }
        }
        if (ok1 && (c1 & CCCTRL1_DRP) != CCCTRL1_DRP) {
            d = (UCHAR)(c1 | CCCTRL1_DRP);
            if (UsbcOpcode(Ctx, OP_CCCTRL1_W, &d, 1, NULL)) {
                fixed |= 2;
            }
        }
    }
    SetValue(Ctx, L"UsbcFixed", fixed);
    if (ReadByteReg(Ctx, USBC_ADDR, USBC_STATUS1, &v)) {
        SetValue(Ctx, L"UsbcStatus1", v);
    }
    if (ReadByteReg(Ctx, USBC_ADDR, USBC_CC_STATUS1, &v)) {
        SetValue(Ctx, L"UsbcCcStatus1", v);
    }
}

/* Every tick: follow the USB-C attach state. Lock held. */
static VOID
UsbcPoll(PDEVICE_CONTEXT Ctx)
{
    UCHAR st = 0, cc, mode;
    BOOLEAN src;

    if (!Ctx->Found || !ReadByteReg(Ctx, USBC_ADDR, USBC_CC_STATUS0, &st)) {
        return;
    }
    Ctx->UsbcOk = TRUE;
    cc = st & 7;
    if (cc == Ctx->CcStat) {
        return;
    }
    Ctx->CcStat = cc;
    /*
     * ForceOtg: the USB-C controller never reported a hub (CcStat stayed 0, so no 5 V and the
     * hub stayed dark), while TWRP powers the same hub. Treat "nothing seen" as an OTG device
     * too; a charger or PC (CC_SINK) still gets buck + charging.
     */
    src = (BOOLEAN)(cc == CC_SOURCE || (Ctx->ForceOtg && cc != CC_SINK));
    mode = UsbcSetMode(Ctx, src);
    Ctx->Boosting = src;
    if (src) {
        Ctx->OtgOn++;
        KeStallExecutionProcessor(100 * 1000);      /* 5 V up before the switch closes */
        UsbcComUsb(Ctx);
    }
    SetValue(Ctx, L"CcStat", cc);
    SetValue(Ctx, L"ChargerMode", mode);
    SetValue(Ctx, L"OtgOn", Ctx->OtgOn);
}

/* USB controller registers, for debugging host mode (read only). */
static VOID
DumpUsb(PDEVICE_CONTEXT Ctx)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *phy, *xhci;
    ULONG caplen, ports, i;
    WCHAR name[16];

    pa.QuadPart = (LONGLONG)USB_PHY_BASE;
    phy = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READONLY | PAGE_NOCACHE);
    if (phy != NULL) {
        SetValue(Ctx, L"UsbUtmi", READ_REGISTER_ULONG((volatile ULONG *)(phy + 0x50)));
        SetValue(Ctx, L"UsbHsp", READ_REGISTER_ULONG((volatile ULONG *)(phy + 0x54)));
        MmUnmapIoSpace((PVOID)phy, 0x1000);
    }
    pa.QuadPart = (LONGLONG)DWC3_BASE;
    xhci = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x10000, PAGE_READONLY | PAGE_NOCACHE);
    if (xhci != NULL) {
        SetValue(Ctx, L"UsbGsnpsid", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC120)));
        SetValue(Ctx, L"UsbGctl", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC110)));
        SetValue(Ctx, L"UsbGuctl", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC12C)));
        SetValue(Ctx, L"UsbGusb2phycfg", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC200)));
        SetValue(Ctx, L"UsbGfladj", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC630)));
        SetValue(Ctx, L"UsbGuctl1", READ_REGISTER_ULONG((volatile ULONG *)(xhci + 0xC11C)));
        caplen = READ_REGISTER_ULONG((volatile ULONG *)xhci) & 0xFF;
        ports = (READ_REGISTER_ULONG((volatile ULONG *)(xhci + 4)) >> 24) & 0xFF;
        SetValue(Ctx, L"UsbPorts", ports);
        for (i = 0; i < ports && i < 4 && caplen != 0; i++) {
            RtlStringCchPrintfW(name, 16, L"UsbPortsc%u", i + 1);
            SetValue(Ctx, name, READ_REGISTER_ULONG((volatile ULONG *)(xhci + caplen + 0x400 + 0x10 * i)));
        }
        MmUnmapIoSpace((PVOID)xhci, 0x10000);
    }
}

/* ---------------------------------------------------------------- WDF */

VOID
EvtTimer(WDFTIMER Timer)
{
    PDEVICE_CONTEXT ctx = GetContext(WdfTimerGetParentObject(Timer));
    READING before, after;
    UCHAR cc;

    WdfWaitLockAcquire(ctx->Lock, NULL);
    cc = ctx->CcStat;
    UsbcPoll(ctx);
    before = ctx->Last;
    if (++ctx->Tick % REFRESH_TICKS == 0 || cc != ctx->CcStat) {
        Refresh(ctx);
    }
    after = ctx->Last;
    WdfWaitLockRelease(ctx->Lock);
    if (cc != ctx->CcStat && ctx->CcStat == CC_SOURCE) {
        DumpUsb(ctx);
    }

    if (after.Valid != before.Valid || after.Percent != before.Percent ||
        after.Online != before.Online || after.Charging != before.Charging) {
        SetValue(ctx, L"Percent", after.Percent);
        SetValue(ctx, L"mV", after.mV);
        SetValue(ctx, L"mA", (ULONG)after.mA);
        SetValue(ctx, L"Online", after.Online);
        WdfWaitLockAcquire(ctx->ClassLock, NULL);
        if (ctx->ClassHandle != NULL) {
            BatteryClassStatusNotify(ctx->ClassHandle);
        }
        WdfWaitLockRelease(ctx->ClassLock);
    }
    WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(TICK_MS));
}

NTSTATUS
EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PHYSICAL_ADDRESS pa;
    WDFKEY key;
    UNICODE_STRING name;
    USHORT w;
    ULONG v, attempt;

    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    pa.QuadPart = (LONGLONG)PINCTRL_PERIC0;
    ctx->Gpp1 = (volatile UCHAR *)MmMapIoSpaceEx(pa, PINCTRL_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (ctx->Gpp1 == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    ctx->Gpp1 += BANK_GPP1;

    ctx->FgResistor = 0;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&name, L"FgResistor");
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &name, &v)) && v >= 1 && v <= 20) {
            ctx->FgResistor = v;
        }
        WdfRegistryClose(key);
    }

    /* gpp1-6/7: try SCL 6 / SDA 7 first (the HSI2C_15 order the touch driver uses), then swapped. */
    ctx->Found = FALSE;
    for (attempt = 0; attempt < 2 && !ctx->Found; attempt++) {
        ctx->PinScl = attempt == 0 ? 6 : 7;
        ctx->PinSda = attempt == 0 ? 7 : 6;
        if (Setup(ctx) && ReadWord(ctx, FG_ADDR, FG_VCELL, &w) && w != 0 && w != 0xFFFF) {
            ctx->Found = TRUE;
        }
    }
    SetValue(ctx, L"Found", ctx->Found ? ctx->PinScl : 0);   /* 0 = no answer, else the SCL pin */
    ctx->CcStat = 0xFF;
    if (ctx->Found) {
        ULONG fix = 1;

        if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
            ULONG force = 0;

            RtlInitUnicodeString(&name, L"UsbcFix");
            (VOID)WdfRegistryQueryULong(key, &name, &fix);
            RtlInitUnicodeString(&name, L"ForceOtg");
            (VOID)WdfRegistryQueryULong(key, &name, &force);
            ctx->ForceOtg = (BOOLEAN)(force != 0);
            WdfRegistryClose(key);
        }
        UsbcSetup(ctx, fix != 0);
        UsbcPoll(ctx);                  /* fixes the mode UEFI left (its boost is unconditional) */
    }
    DumpUsb(ctx);
    if (ctx->Found) {
        Refresh(ctx);
        SetValue(ctx, L"Percent", ctx->Last.Percent);
        SetValue(ctx, L"mV", ctx->Last.mV);
        SetValue(ctx, L"mA", (ULONG)ctx->Last.mA);
        SetValue(ctx, L"Online", ctx->Last.Online);
    }
    return STATUS_SUCCESS;      /* no gauge: the battery reports "not present" instead of failing */
}

NTSTATUS
EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);
    if (ctx->Gpp1 != NULL) {
        /* Hand the pins back as inputs. */
        Func(ctx, ctx->PinScl, FUNC_INPUT);
        Func(ctx, ctx->PinSda, FUNC_INPUT);
        MmUnmapIoSpace((PVOID)(ctx->Gpp1 - BANK_GPP1), PINCTRL_SIZE);
        ctx->Gpp1 = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS
EvtSelfManagedIoInit(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    BATTERY_MINIPORT_INFO info;
    PVOID handle = NULL;
    NTSTATUS status;

    RtlZeroMemory(&info, sizeof(info));
    info.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    info.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
    info.Context = ctx;
    info.QueryTag = QueryTag;
    info.QueryInformation = QueryInformation;
    info.SetInformation = SetInformation;
    info.QueryStatus = QueryStatus;
    info.SetStatusNotify = SetStatusNotify;
    info.DisableStatusNotify = DisableStatusNotify;
    info.Pdo = WdfDeviceWdmGetPhysicalDevice(Device);
    info.DeviceName = NULL;

    status = BatteryClassInitializeDevice(&info, &handle);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    WdfWaitLockAcquire(ctx->ClassLock, NULL);
    ctx->ClassHandle = handle;
    WdfWaitLockRelease(ctx->ClassLock);

    WdfTimerStart(ctx->Timer, WDF_REL_TIMEOUT_IN_MS(TICK_MS));
    return STATUS_SUCCESS;
}

VOID
EvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PVOID handle;

    WdfTimerStop(ctx->Timer, TRUE);
    WdfWaitLockAcquire(ctx->ClassLock, NULL);
    handle = ctx->ClassHandle;
    ctx->ClassHandle = NULL;
    WdfWaitLockRelease(ctx->ClassLock);
    if (handle != NULL) {
        BatteryClassUnload(handle);
    }
}

/* IOCTLs and WMI go to the battery class; what it does not take goes down the stack. */
NTSTATUS
EvtWdmPreprocess(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT ctx = GetContext(Device);
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    WdfWaitLockAcquire(ctx->ClassLock, NULL);
    if (ctx->ClassHandle != NULL) {
        if (sp->MajorFunction == IRP_MJ_DEVICE_CONTROL) {
            status = BatteryClassIoctl(ctx->ClassHandle, Irp);
        }
    }
    WdfWaitLockRelease(ctx->ClassLock);

    if (status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(Irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return status;
}

NTSTATUS
EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_TIMER_CONFIG tcfg;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(Driver);

    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, EvtWdmPreprocess, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    pnp.EvtDeviceSelfManagedIoInit = EvtSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoCleanup = EvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&Init, &attrs, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    ctx = GetContext(device);
    ctx->Device = device;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &ctx->Lock);
    if (NT_SUCCESS(status)) {
        status = WdfWaitLockCreate(&attrs, &ctx->ClassLock);
    }
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_TIMER_CONFIG_INIT(&tcfg, EvtTimer);
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    attrs.ExecutionLevel = WdfExecutionLevelPassive;    /* the bit-banged bus sleeps-waits */
    return WdfTimerCreate(&tcfg, &attrs, &ctx->Timer);
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
