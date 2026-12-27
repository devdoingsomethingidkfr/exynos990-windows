/*
 * r8slog.sys - r8s-woa Windows -> firmware log handoff (KMDF).
 *
 * Binds to ACPI\RWOA0002 (DSDT \_SB.WLOG), whose _CRS is a reserved RAM
 * region that survives a warm reset. Anything written to \\.\R8sLog
 * (e.g. "pnputil /enum-devices > \\.\R8sLog") is appended there. After
 * Windows reboots, the firmware's R8sDiag.efi saves it as \r8s-winlog.txt.
 *
 * Some bits of DRAM flip during the reset, so the region holds WINLOG_COPIES
 * identical slices (64-byte header + text) and the firmware takes a bitwise
 * majority vote. Shared layout: see R8sDiag.c.
 *
 * The driver also writes a line every 5 s ("alive t=...") and, if Windows
 * bugchecks, the stop code, so a crash or hang shows in the log. Every 5 s
 * it also copies new text from X:\Windows\r8s-log.txt, which the startup
 * script writes, so the script never has to open the device.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#include <wdf.h>

#define WINLOG_MAGIC   0x31474F4C57533852ULL      /* "R8SWLOG1" */
#define WINLOG_COPIES  5

/* Inbox: the last 16 KB of the region, after the 5 slices (unused by the firmware's vote).
 * r8sufs.sys (which may not do file I/O where it runs) appends text there; the 5 s timer
 * copies it into the log. Layout: ULONG Magic, Check, GenLow, GenHigh, Head; text at +64. */
#define INBOX_SIZE     0x4000
#define INBOX_HDR      64
#define INBOX_DATA     (INBOX_SIZE - INBOX_HDR)
#define INBOX_MAGIC    0x49534655u                /* "UFSI" */

/*
 * Restart. Samsung's EL3 firmware answers PSCI SYSTEM_RESET with NOT_SUPPORTED, so Windows'
 * own restart ends in INTERNAL_POWER_ERROR (0xA0, 0xBEEF, ..., 0x84000009, -1). Android and the
 * UEFI restart through the PMU instead; so does this driver: from a last-chance shutdown
 * notification (file systems flushed, just before the HAL's PSCI call), and 15 s after a
 * bugcheck. As Mu-Silicium S5E9830 ResetSystemLib ResetCold().
 */
#define PMU_BASE                 0x15860000ULL
#define PMU_SIZE                 0x4000
#define PMU_RST_STAT             0x0404
#define PMU_SEC_DEBUG_MAGIC      0x0808
#define PMU_SWRESET              0x3A00
#define SEC_REBOOT_NORMAL        0x4E
#define SEC_REBOOT_END_OFFSET    16

/*
 * Power off, as Samsung's kernel (exynos-reboot.c) and Mu's ResetShutdown(): wait for the power
 * key to be released, turn the PMIC's automatic restarts off (S2MPS19 RTC WTSR/SMPL, otherwise
 * it powers back up), then drop PS_HOLD. The PMIC is only reachable through the ACPM
 * co-processor: commands go into its IPC queue in the APM SRAM and a mailbox interrupt wakes it
 * (Samsung's acpm_ipc.c / acpm_mfd.c; the same client as the firmware's R8sProbe.efi).
 * Windows says restart or shut down in the system power IRP (ShutdownType); if that hasn't
 * come by the last-chance notification, it restarts as before.
 */
#define PMU_PS_HOLD_CONTROL      0x030C
#define PS_HOLD_EN               (1u << 8)
#define ALIVE_PINCTRL            0x15850000ULL
#define GPA2_DAT                 0x44           /* gpa2-4: power key, low = pressed */
#define APM_MAILBOX              0x15900000ULL
#define APM_SRAM                 0x02039000ULL
#define APM_SRAM_SIZE            0x38000
#define ACPM_INITDATA            0x7000
#define ACPM_MFD_CH              2
#define MBOX_INTGR0              0x08
#define MBOX_INTCR1              0x20
#define S2MPS19_RTC              0x02           /* "type" (I2C page) of the PMIC's RTC */
#define RTC_WTSR_SMPL            0x01           /* [7] SMPL, [6] WTSR enable */

typedef struct _WINLOG_HEADER {
    ULONG64 Magic;
    ULONG   Length;       /* bytes of text after the header */
    ULONG   Capacity;
    ULONG   Writes;
    ULONG   Reserved[11];
} WINLOG_HEADER;

C_ASSERT(sizeof(WINLOG_HEADER) == 64);

typedef struct _DEVICE_CONTEXT {
    volatile UCHAR  *Base;
    SIZE_T          Size;
    SIZE_T          Slice;        /* bytes per copy */
    ULONG           Length;       /* authoritative copy of the header fields */
    ULONG           Capacity;
    ULONG           Writes;
    WDFSPINLOCK     Lock;
    WDFTIMER        Timer;
    WDFWORKITEM     WorkItem;
    LONGLONG        Mirrored;     /* bytes of \SystemRoot\r8s-log.txt already copied */
    volatile UCHAR  *Inbox;       /* the 16 KB after the copies, written by r8sufs.sys */
    ULONG64         InboxGen;
    ULONG           InboxRead;    /* inbox Head already copied */
    BOOLEAN         BugCheckRegistered;
    KBUGCHECK_CALLBACK_RECORD BugCheckRecord;
} DEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE                   DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD           R8sLogDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE     R8sLogPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE     R8sLogReleaseHardware;
EVT_WDF_IO_QUEUE_IO_WRITE           R8sLogWrite;
EVT_WDF_IO_QUEUE_IO_READ            R8sLogRead;
EVT_WDF_TIMER                       R8sLogTimer;
EVT_WDF_WORKITEM                    R8sLogMirrorFile;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS    R8sLogShutdown;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS    R8sLogPower;
KBUGCHECK_CALLBACK_ROUTINE          R8sLogBugCheck;

static DEVICE_CONTEXT *gCtx;           /* for the bugcheck callback */
static volatile ULONG *gPmu;           /* PMU registers, for the restart */
static volatile UCHAR *gApmSram;       /* ACPM, for the power off */
static volatile UCHAR *gApmMbox;
static volatile UCHAR *gAlive;
static POWER_ACTION   gShutdownType = PowerActionNone;   /* from the S5 system power IRP */
static BOOLEAN        gS5Seen, gLastChanceDone;
static ULONG_PTR      *gBugCheckData;  /* ntoskrnl's KiBugCheckData, if exported */

/*
 * Loaded drivers, refreshed every 5 s at PASSIVE_LEVEL, so the bugcheck callback can name the
 * code addresses it finds on the stack (Windows can't write a crash dump on this phone).
 */
typedef struct _R8S_MOD { ULONG64 Base; ULONG Size; char Name[28]; } R8S_MOD;
#define R8S_MAX_MODS 320
static R8S_MOD        gMods[R8S_MAX_MODS];
static volatile LONG  gModCount;
NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG Class, PVOID Info, ULONG Length, PULONG ReturnLength);
typedef struct _R8S_RTL_MODULE {
    HANDLE Section; PVOID MappedBase; PVOID ImageBase; ULONG ImageSize; ULONG Flags;
    USHORT LoadOrderIndex; USHORT InitOrderIndex; USHORT LoadCount; USHORT OffsetToFileName;
    UCHAR FullPathName[256];
} R8S_RTL_MODULE;

/* --- raw log access (no locking; callers serialise) ------------------- */

static void
StoreHeader(DEVICE_CONTEXT *Ctx)
{
    WINLOG_HEADER Hdr;
    ULONG         c, i;

    RtlZeroMemory(&Hdr, sizeof(Hdr));
    Hdr.Magic    = WINLOG_MAGIC;
    Hdr.Length   = Ctx->Length;
    Hdr.Capacity = Ctx->Capacity;
    Hdr.Writes   = Ctx->Writes;

    for (c = 0; c < WINLOG_COPIES; c++) {
        for (i = 0; i < sizeof(Hdr); i++) {
            Ctx->Base[c * Ctx->Slice + i] = ((const UCHAR *)&Hdr)[i];
        }
    }
}

static void
AppendRaw(DEVICE_CONTEXT *Ctx, const UCHAR *Data, SIZE_T Len)
{
    SIZE_T Room, i;
    ULONG  c;

    if ((Ctx->Base == NULL) || (Ctx->Length >= Ctx->Capacity)) {
        return;
    }

    Room = Ctx->Capacity - Ctx->Length;
    if (Len > Room) {
        Len = Room;
    }

    /* Device (non-cached) memory: plain byte stores into every copy. */
    for (c = 0; c < WINLOG_COPIES; c++) {
        volatile UCHAR *Dst = Ctx->Base + c * Ctx->Slice + sizeof(WINLOG_HEADER) + Ctx->Length;
        for (i = 0; i < Len; i++) {
            Dst[i] = Data[i];
        }
    }

    Ctx->Length += (ULONG)Len;
    Ctx->Writes++;
    StoreHeader(Ctx);
}

static SIZE_T
StrLen(const char *Text)
{
    SIZE_T Len = 0;
    while (Text[Len] != '\0') {
        Len++;
    }

    return Len;
}

/* Tiny formatter: decimal and hex numbers into a line, no CRT needed (any IRQL). */
static char *
PutStr(char *P, char *End, const char *S)
{
    while ((*S != '\0') && (P < End)) {
        *P++ = *S++;
    }

    return P;
}

static char *
PutDec(char *P, char *End, ULONG64 V)
{
    char  Tmp[24];
    int   n = 0;

    do {
        Tmp[n++] = (char)('0' + (V % 10));
        V /= 10;
    } while ((V != 0) && (n < (int)sizeof(Tmp)));

    while ((n > 0) && (P < End)) {
        *P++ = Tmp[--n];
    }

    return P;
}

static char *
PutHex(char *P, char *End, ULONG64 V, int Digits)
{
    static const char Hex[] = "0123456789abcdef";
    int i;

    P = PutStr(P, End, "0x");
    for (i = Digits - 1; (i >= 0) && (P < End); i--) {
        *P++ = Hex[(V >> (i * 4)) & 0xF];
    }

    return P;
}

static void
AppendLine(DEVICE_CONTEXT *Ctx, const char *Text, BOOLEAN Locked)
{
    if (Locked) {
        WdfSpinLockAcquire(Ctx->Lock);
    }

    AppendRaw(Ctx, (const UCHAR *)Text, StrLen(Text));

    if (Locked) {
        WdfSpinLockRelease(Ctx->Lock);
    }
}

static void
PmuReset(void)
{
    volatile ULONG *Pmu = gPmu;
    ULONG          V;

    if (Pmu == NULL) {
        return;
    }
    V = Pmu[PMU_SEC_DEBUG_MAGIC / 4];
    V &= ~(0xFFu << SEC_REBOOT_END_OFFSET);
    V |= (ULONG)SEC_REBOOT_NORMAL << SEC_REBOOT_END_OFFSET;
    Pmu[PMU_SEC_DEBUG_MAGIC / 4] = V;           /* a normal restart, not a panic (no upload mode) */
    Pmu[PMU_RST_STAT / 4] = 0;
    KeMemoryBarrier();
    Pmu[PMU_SWRESET / 4] = Pmu[PMU_SWRESET / 4] | 2;
    KeStallExecutionProcessor(1000000);
}

/* --- ACPM IPC (polled), for the PMIC ---------------------------------- */

static ULONG R32(volatile UCHAR *B, ULONG Off) { return READ_REGISTER_ULONG((volatile ULONG *)(B + Off)); }
static void  W32(volatile UCHAR *B, ULONG Off, ULONG V) { WRITE_REGISTER_ULONG((volatile ULONG *)(B + Off), V); }

/* One command on the PMIC channel; Cmd in, the answer out. FALSE on a timeout (100 ms). */
static BOOLEAN
AcpmSend(ULONG Cmd[4])
{
    volatile UCHAR *S = gApmSram;
    ULONG Fw, Ch, Id, TxFront, TxRear, TxBase, RxFront, RxRear, RxBase, Len, Size, Front, Rear, Next, i, j, k, Got;
    static ULONG Seq = 1;

    if (S == NULL || gApmMbox == NULL) {
        return FALSE;
    }
    Fw = ACPM_INITDATA;
    if (R32(S, Fw + 24) <= ACPM_MFD_CH || R32(S, Fw + 8) >= APM_SRAM_SIZE) {
        return FALSE;
    }
    Ch = R32(S, Fw + 8) + ACPM_MFD_CH * 72;                 /* struct ipc_channel */
    Id = R32(S, Ch);
    TxRear = R32(S, Ch + 16); TxFront = R32(S, Ch + 20); TxBase = R32(S, Ch + 24);
    RxRear = R32(S, Ch + 40); RxFront = R32(S, Ch + 44); RxBase = R32(S, Ch + 48);
    Len = R32(S, Ch + 52); Size = R32(S, Ch + 56);
    if (Len == 0 || Len > 64 || Size < 16 || Size > 64 || TxBase >= APM_SRAM_SIZE || RxBase >= APM_SRAM_SIZE) {
        return FALSE;
    }

    Front = R32(S, TxFront);
    Next = (Front + 1) % Len;
    for (i = 0; i < 1000 && Next == R32(S, TxRear); i++) {
        KeStallExecutionProcessor(100);
    }
    if (Next == R32(S, TxRear)) {
        return FALSE;
    }
    Seq = (Seq % 63) + 1;
    Cmd[0] = (Cmd[0] & ~(0x3Fu << 16)) | (Seq << 16);
    for (j = 0; j < Size / 4; j++) {
        W32(S, TxBase + Size * Front + 4 * j, j < 4 ? Cmd[j] : 0);
    }
    W32(S, TxFront, Next);
    W32(gApmMbox, MBOX_INTGR0, (1u << Id) << 16);

    for (i = 0; i < 1000; i++) {
        Front = R32(S, RxFront);
        Rear = R32(S, RxRear);
        for (j = Rear; j != Front; j = (j + 1) % Len) {
            Got = R32(S, RxBase + Size * j);
            if (((Got >> 16) & 0x3F) == Seq) {
                Cmd[0] = Got;
                Cmd[1] = R32(S, RxBase + Size * j + 4);
                Cmd[2] = R32(S, RxBase + Size * j + 8);
                Cmd[3] = R32(S, RxBase + Size * j + 12);
                if (j != Rear) {
                    for (k = 0; k < Size / 4; k++) {
                        W32(S, RxBase + Size * j + 4 * k, R32(S, RxBase + Size * Rear + 4 * k));
                    }
                }
                W32(S, RxRear, (Rear + 1) % Len);
                W32(gApmMbox, MBOX_INTCR1, 1u << Id);
                return TRUE;
            }
        }
        KeStallExecutionProcessor(100);
    }
    return FALSE;
}

/* acpm_mfd: cmd[0] = reg | type << 8 | speedy channel 0 << 12; cmd[1] = func | value << 8.
   Answer: cmd[1] [15:8] data, [31:24] error. */
static BOOLEAN
PmicRead(UCHAR Type, UCHAR Reg, UCHAR *Val)
{
    ULONG Cmd[4] = { 0 };

    Cmd[0] = Reg | ((ULONG)Type << 8);
    if (!AcpmSend(Cmd) || ((Cmd[1] >> 24) & 0xFF) != 0) {
        return FALSE;
    }
    *Val = (UCHAR)(Cmd[1] >> 8);
    return TRUE;
}

static BOOLEAN
PmicWrite(UCHAR Type, UCHAR Reg, UCHAR Val)
{
    ULONG Cmd[4] = { 0 };

    Cmd[0] = Reg | ((ULONG)Type << 8);
    Cmd[1] = 1 | ((ULONG)Val << 8);
    return AcpmSend(Cmd) && ((Cmd[1] >> 24) & 0xFF) == 0;
}

/* Power off; falls back to a restart if the phone is still running 3 s later. */
static void
PmuPowerOff(DEVICE_CONTEXT *Ctx)
{
    UCHAR v = 0, w = 0;
    ULONG i;
    BOOLEAN rd = FALSE, wr = FALSE;

    /* A held power key would switch it straight back on (Samsung waits too). */
    for (i = 0; gAlive != NULL && i < 50 && (R32(gAlive, GPA2_DAT) & (1u << 4)) == 0; i++) {
        KeStallExecutionProcessor(100000);
    }
    rd = PmicRead(S2MPS19_RTC, RTC_WTSR_SMPL, &v);
    if (rd) {
        wr = PmicWrite(S2MPS19_RTC, RTC_WTSR_SMPL, (UCHAR)(v & ~0xC0));
        (VOID)PmicRead(S2MPS19_RTC, RTC_WTSR_SMPL, &w);
    }
    {
        char Line[120], *P = Line, *End = Line + sizeof(Line) - 1;
        P = PutStr(P, End, "\r\n[r8slog] power off: PMIC WTSR/SMPL ");
        P = PutStr(P, End, rd ? (wr ? "off (" : "write failed (") : "not reachable (");
        P = PutHex(P, End, v, 2);
        P = PutStr(P, End, " -> ");
        P = PutHex(P, End, w, 2);
        P = PutStr(P, End, "), PS_HOLD low\r\n");
        *P = '\0';
        AppendLine(Ctx, Line, TRUE);
    }
    if (gPmu != NULL) {
        gPmu[PMU_PS_HOLD_CONTROL / 4] = gPmu[PMU_PS_HOLD_CONTROL / 4] & ~PS_HOLD_EN;
        KeMemoryBarrier();
    }
    for (i = 0; i < 30; i++) {
        KeStallExecutionProcessor(100000);
    }
    AppendLine(Ctx, "[r8slog] still running after PS_HOLD low: restarting instead\r\n", TRUE);
    PmuReset();
}

static void
FinalAction(DEVICE_CONTEXT *Ctx, const char *Why)
{
    AppendLine(Ctx, Why, TRUE);
    if (gS5Seen && gShutdownType == PowerActionShutdownOff) {
        PmuPowerOff(Ctx);
    }
    AppendLine(Ctx, "[r8slog] restarting through the PMU (no PSCI SYSTEM_RESET here)\r\n", TRUE);
    PmuReset();
}

/* --- driver ------------------------------------------------------------ */

/* --- processor features every core has (8 cores) -------------------------------------------------
 * The 8-core UEFI's in-memory kernel patch skips Windows' check that all cores have the same features
 * (0x3E). The Mongoose M5s have more than the A55s and A76s (ID_AA64ISAR1: JSCVT, FCMA, LRCPC2,
 * pointer authentication; r8s-park.txt), and Windows then reported the M5's: IsProcessorFeaturePresent(44)
 * (PF_ARM_V83_JSCVT) said TRUE on a chip whose six other cores lack it. Chromium's V8 (Edge, Brave) used
 * FJCVTZS and every page crashed on an A55/A76 with STATUS_ILLEGAL_INSTRUCTION (2026-12-27).
 * Here each core's ID_AA64ISAR0/1_EL1 is read and every feature in SharedUserData->ProcessorFeatures that
 * not all cores have is turned off (never on). Runs at DriverEntry, before programs start. */
static ULONG64 gIsar0Min = ~0ULL, gIsar1Min = ~0ULL;
static ULONG   gFeatCleared, gFeatCores;

static ULONG Field(ULONG64 Reg, ULONG Shift) { return (ULONG)((Reg >> Shift) & 0xF); }

static void
FixProcessorFeatures(void)
{
    static const struct { UCHAR Pf; UCHAR Isar; UCHAR Shift; UCHAR Min; } Map[] = {
        { 30, 0, 4, 1 },    /* PF_ARM_V8_CRYPTO: AES */
        { 31, 0, 16, 1 },   /* PF_ARM_V8_CRC32 */
        { 34, 0, 20, 2 },   /* PF_ARM_V81_ATOMIC: LSE */
        { 43, 0, 44, 1 },   /* PF_ARM_V82_DP: dot product */
        { 44, 1, 12, 1 },   /* PF_ARM_V83_JSCVT */
        { 45, 1, 20, 1 },   /* PF_ARM_V83_LRCPC */
    };
    ULONG n = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS), i;

    for (i = 0; i < n; i++) {
        PROCESSOR_NUMBER pn;
        GROUP_AFFINITY   aff, old;
        ULONG64          a, b;
        ULONG            f;

        if (!NT_SUCCESS(KeGetProcessorNumberFromIndex(i, &pn)))
            continue;
        RtlZeroMemory(&aff, sizeof(aff));
        aff.Group = pn.Group;
        aff.Mask = (KAFFINITY)1 << pn.Number;
        KeSetSystemGroupAffinityThread(&aff, &old);
        a = (ULONG64)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 6, 0));     /* ID_AA64ISAR0_EL1 */
        b = (ULONG64)_ReadStatusReg(ARM64_SYSREG(3, 0, 0, 6, 1));     /* ID_AA64ISAR1_EL1 */
        KeRevertToUserGroupAffinityThread(&old);
        gFeatCores++;
        /* the smallest of each 4-bit field */
        for (f = 0; f < 64; f += 4) {
            if (Field(a, f) < Field(gIsar0Min, f))
                gIsar0Min = (gIsar0Min & ~(0xFULL << f)) | ((ULONG64)Field(a, f) << f);
            if (Field(b, f) < Field(gIsar1Min, f))
                gIsar1Min = (gIsar1Min & ~(0xFULL << f)) | ((ULONG64)Field(b, f) << f);
        }
    }
    if (gFeatCores < 2)
        return;
    {
        /* KI_USER_SHARED_DATA is read-only in the kernel on Windows 11 (a write there was PAGE_FAULT_IN_NONPAGED_AREA
         * at every start, 2026-12-27): the page is written through a mapping of its own, as the kernel does
         * (MmWriteableSharedUserData). The programs' view (0x7FFE0000) is the same page. */
        PMDL               mdl = IoAllocateMdl((PVOID)KI_USER_SHARED_DATA, PAGE_SIZE, FALSE, FALSE, NULL);
        KUSER_SHARED_DATA *w = NULL;

        if (mdl == NULL)
            return;
        MmBuildMdlForNonPagedPool(mdl);
        w = (KUSER_SHARED_DATA *)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                                              NormalPagePriority | MdlMappingNoExecute);
        if (w != NULL) {
            for (i = 0; i < ARRAYSIZE(Map); i++) {
                ULONG64 reg = Map[i].Isar ? gIsar1Min : gIsar0Min;
                if (Field(reg, Map[i].Shift) < Map[i].Min && SharedUserData->ProcessorFeatures[Map[i].Pf]) {
                    w->ProcessorFeatures[Map[i].Pf] = FALSE;
                    gFeatCleared |= 1u << (Map[i].Pf - 30);
                }
            }
            MmUnmapLockedPages(w, mdl);
        }
        IoFreeMdl(mdl);
    }
}

NTSTATUS
DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    UNICODE_STRING    Name;

    RtlInitUnicodeString(&Name, L"KiBugCheckData");
    gBugCheckData = (ULONG_PTR *)MmGetSystemRoutineAddress(&Name);
    FixProcessorFeatures();

    WDF_DRIVER_CONFIG_INIT(&Config, R8sLogDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &Config, WDF_NO_HANDLE);
}

NTSTATUS
R8sLogDeviceAdd(_In_ WDFDRIVER Driver, _Inout_ PWDFDEVICE_INIT DeviceInit)
{
    NTSTATUS                     Status;
    WDF_PNPPOWER_EVENT_CALLBACKS Pnp;
    WDF_OBJECT_ATTRIBUTES        Attr;
    WDF_IO_QUEUE_CONFIG          QueueConfig;
    WDF_TIMER_CONFIG             TimerConfig;
    WDFDEVICE                    Device;
    DEVICE_CONTEXT               *Ctx;
    DECLARE_CONST_UNICODE_STRING(Name, L"\\Device\\R8sLog");
    DECLARE_CONST_UNICODE_STRING(Link, L"\\DosDevices\\R8sLog");

    UNREFERENCED_PARAMETER(Driver);

    WdfDeviceInitSetIoType(DeviceInit, WdfDeviceIoBuffered);
    Status = WdfDeviceInitAssignName(DeviceInit, &Name);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, R8sLogShutdown, IRP_MJ_SHUTDOWN, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    {
        UCHAR Minor = IRP_MN_SET_POWER;

        Status = WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, R8sLogPower, IRP_MJ_POWER, &Minor, 1);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&Pnp);
    Pnp.EvtDevicePrepareHardware = R8sLogPrepareHardware;
    Pnp.EvtDeviceReleaseHardware = R8sLogReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &Pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DEVICE_CONTEXT);
    Status = WdfDeviceCreate(&DeviceInit, &Attr, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Ctx = GetContext(Device);
    RtlZeroMemory(Ctx, sizeof(*Ctx));

    if (gPmu == NULL) {
        PHYSICAL_ADDRESS Pa;

        Pa.QuadPart = (LONGLONG)PMU_BASE;
        gPmu = (volatile ULONG *)MmMapIoSpaceEx(Pa, PMU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        Pa.QuadPart = (LONGLONG)APM_SRAM;
        gApmSram = (volatile UCHAR *)MmMapIoSpaceEx(Pa, APM_SRAM_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        Pa.QuadPart = (LONGLONG)APM_MAILBOX;
        gApmMbox = (volatile UCHAR *)MmMapIoSpaceEx(Pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
        Pa.QuadPart = (LONGLONG)ALIVE_PINCTRL;
        gAlive = (volatile UCHAR *)MmMapIoSpaceEx(Pa, 0x1000, PAGE_READONLY | PAGE_NOCACHE);
    }
    (VOID)IoRegisterLastChanceShutdownNotification(WdfDeviceWdmGetDeviceObject(Device));

    WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
    Attr.ParentObject = Device;
    Status = WdfSpinLockCreate(&Attr, &Ctx->Lock);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_TIMER_CONFIG_INIT_PERIODIC(&TimerConfig, R8sLogTimer, 5000);
    TimerConfig.AutomaticSerialization = FALSE;     /* own spinlock */
    WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
    Attr.ParentObject = Device;
    Status = WdfTimerCreate(&TimerConfig, &Attr, &Ctx->Timer);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    {
        WDF_WORKITEM_CONFIG WorkConfig;

        WDF_WORKITEM_CONFIG_INIT(&WorkConfig, R8sLogMirrorFile);
        WorkConfig.AutomaticSerialization = FALSE;
        WDF_OBJECT_ATTRIBUTES_INIT(&Attr);
        Attr.ParentObject = Device;
        Status = WdfWorkItemCreate(&WorkConfig, &Attr, &Ctx->WorkItem);
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
    }

    Status = WdfDeviceCreateSymbolicLink(Device, &Link);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchSequential);
    QueueConfig.EvtIoWrite = R8sLogWrite;
    QueueConfig.EvtIoRead  = R8sLogRead;
    return WdfIoQueueCreate(Device, &QueueConfig, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
}

NTSTATUS
R8sLogPrepareHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Raw, _In_ WDFCMRESLIST Translated)
{
    DEVICE_CONTEXT                  *Ctx = GetContext(Device);
    PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc;
    ULONG                           i, Count;
    char                            Line[128], *P, *End = Line + sizeof(Line) - 1;

    UNREFERENCED_PARAMETER(Raw);

    Count = WdfCmResourceListGetCount(Translated);
    for (i = 0; i < Count; i++) {
        Desc = WdfCmResourceListGetDescriptor(Translated, i);
        if ((Desc != NULL) && (Desc->Type == CmResourceTypeMemory) && (Desc->u.Memory.Length > WINLOG_COPIES * PAGE_SIZE)) {
            Ctx->Size = Desc->u.Memory.Length;
            Ctx->Base = (volatile UCHAR *)MmMapIoSpaceEx(Desc->u.Memory.Start, Ctx->Size, PAGE_READWRITE | PAGE_NOCACHE);
            break;
        }
    }

    if (Ctx->Base == NULL) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    /* Fresh log every boot: the firmware has saved (and cleared) the last one. */
    Ctx->Slice    = (Ctx->Size / WINLOG_COPIES) & ~(SIZE_T)(PAGE_SIZE - 1);
    Ctx->Capacity = (ULONG)(Ctx->Slice - sizeof(WINLOG_HEADER));
    Ctx->Length   = 0;
    Ctx->Writes   = 0;
    StoreHeader(Ctx);
    gCtx = Ctx;

    Ctx->Inbox = NULL;
    if (Ctx->Size >= WINLOG_COPIES * Ctx->Slice + INBOX_SIZE) {
        volatile ULONG *H;

        Ctx->Inbox = Ctx->Base + Ctx->Size - INBOX_SIZE;
        H = (volatile ULONG *)Ctx->Inbox;
        Ctx->InboxGen = ((ULONG64)H[3] << 32) | H[2];
        Ctx->InboxRead = H[4];
        /* Left over from the last boot (r8sufs started later in that boot than "now"): skip it.
         * If r8sufs already started in this boot (a boot driver), copy everything. */
        if ((H[0] == INBOX_MAGIC) && (H[1] == (INBOX_MAGIC ^ H[2] ^ H[3])) && (Ctx->InboxGen <= KeQueryInterruptTime())) {
            Ctx->InboxRead = 0;
        }
    }

    P = PutStr(Line, End, "\r\n[r8slog] driver started, ");
    P = PutDec(P, End, WINLOG_COPIES);
    P = PutStr(P, End, " copies x ");
    P = PutDec(P, End, Ctx->Capacity);
    P = PutStr(P, End, " bytes, bugcheck data ");
    P = PutStr(P, End, (gBugCheckData != NULL) ? "found" : "not exported");
    P = PutStr(P, End, "\r\n");
    *P = '\0';
    AppendLine(Ctx, Line, TRUE);

    P = PutStr(Line, End, "[r8slog] processor features on all ");
    P = PutDec(P, End, gFeatCores);
    P = PutStr(P, End, " cores: ISAR0 ");
    P = PutHex(P, End, gIsar0Min, 16);
    P = PutStr(P, End, " ISAR1 ");
    P = PutHex(P, End, gIsar1Min, 16);
    P = PutStr(P, End, "; turned off (PF 30+bit): ");
    P = PutHex(P, End, gFeatCleared, 4);
    P = PutStr(P, End, (gFeatCleared & (1u << 14)) ? " (JSCVT off: Edge/Brave pages)\r\n" : "\r\n");
    *P = '\0';
    AppendLine(Ctx, Line, TRUE);

    KeInitializeCallbackRecord(&Ctx->BugCheckRecord);
    Ctx->BugCheckRegistered = KeRegisterBugCheckCallback(&Ctx->BugCheckRecord, R8sLogBugCheck, NULL, 0, (PUCHAR)"r8slog");

    WdfTimerStart(Ctx->Timer, WDF_REL_TIMEOUT_IN_MS(5000));
    return STATUS_SUCCESS;
}

NTSTATUS
R8sLogReleaseHardware(_In_ WDFDEVICE Device, _In_ WDFCMRESLIST Translated)
{
    DEVICE_CONTEXT *Ctx = GetContext(Device);

    UNREFERENCED_PARAMETER(Translated);

    WdfTimerStop(Ctx->Timer, TRUE);
    WdfWorkItemFlush(Ctx->WorkItem);
    if (Ctx->BugCheckRegistered) {
        KeDeregisterBugCheckCallback(&Ctx->BugCheckRecord);
        Ctx->BugCheckRegistered = FALSE;
    }

    gCtx = NULL;
    if (Ctx->Base != NULL) {
        MmUnmapIoSpace((PVOID)Ctx->Base, Ctx->Size);
        Ctx->Base = NULL;
    }

    return STATUS_SUCCESS;
}

static void
DrainInbox(DEVICE_CONTEXT *Ctx)
{
    volatile ULONG *H;
    ULONG64        Gen;
    ULONG          Head, Count, i;
    static UCHAR   Buffer[INBOX_DATA];      /* timer callbacks do not overlap */

    if (Ctx->Inbox == NULL) {
        return;
    }
    H = (volatile ULONG *)Ctx->Inbox;
    if ((H[0] != INBOX_MAGIC) || (H[1] != (INBOX_MAGIC ^ H[2] ^ H[3]))) {
        return;
    }
    Gen = ((ULONG64)H[3] << 32) | H[2];
    if (Gen != Ctx->InboxGen) {             /* r8sufs (re)started */
        Ctx->InboxGen = Gen;
        Ctx->InboxRead = 0;
    }
    Head = H[4];
    Count = Head - Ctx->InboxRead;
    if (Count == 0) {
        return;
    }
    if (Count > INBOX_DATA) {
        AppendLine(Ctx, "\r\n[r8slog] (r8sufs inbox overflowed, some lines lost)\r\n", TRUE);
        Ctx->InboxRead = Head - INBOX_DATA;
        Count = INBOX_DATA;
    }
    for (i = 0; i < Count; i++) {
        Buffer[i] = Ctx->Inbox[INBOX_HDR + (Ctx->InboxRead + i) % INBOX_DATA];
    }
    Ctx->InboxRead = Head;
    WdfSpinLockAcquire(Ctx->Lock);
    AppendRaw(Ctx, Buffer, Count);
    WdfSpinLockRelease(Ctx->Lock);
}

VOID
R8sLogTimer(_In_ WDFTIMER Timer)
{
    DEVICE_CONTEXT *Ctx = GetContext(WdfTimerGetParentObject(Timer));
    char           Line[64], *P, *End = Line + sizeof(Line) - 1;

    P = PutStr(Line, End, "[r8slog] alive t=");
    P = PutDec(P, End, KeQueryInterruptTime() / 10000000ULL);
    P = PutStr(P, End, " s\r\n");
    *P = '\0';
    AppendLine(Ctx, Line, TRUE);
    DrainInbox(Ctx);

    WdfWorkItemEnqueue(Ctx->WorkItem);     /* copy new text from the file (PASSIVE_LEVEL) */
}

static VOID
R8sLogRefreshModules(VOID)
{
    ULONG          Need = 0, i, n, j;
    PVOID          Buf;
    R8S_RTL_MODULE *M;

    ZwQuerySystemInformation(11 /* SystemModuleInformation */, &n, sizeof(n), &Need);
    if (Need == 0) {
        return;
    }
    Need += 4096;
    Buf = ExAllocatePool2(POOL_FLAG_PAGED, Need, 'gls8');
    if (Buf == NULL) {
        return;
    }
    if (NT_SUCCESS(ZwQuerySystemInformation(11, Buf, Need, &Need))) {
        n = *(ULONG *)Buf;
        M = (R8S_RTL_MODULE *)((UCHAR *)Buf + sizeof(ULONG_PTR));
        if (n > R8S_MAX_MODS) {
            n = R8S_MAX_MODS;
        }
        gModCount = 0;
        for (i = 0; i < n; i++) {
            const UCHAR *Nm = M[i].FullPathName + (M[i].OffsetToFileName < 256 ? M[i].OffsetToFileName : 0);
            gMods[i].Base = (ULONG64)(ULONG_PTR)M[i].ImageBase;
            gMods[i].Size = M[i].ImageSize;
            for (j = 0; j + 1 < sizeof(gMods[i].Name) && Nm[j] != 0; j++) {
                gMods[i].Name[j] = (char)Nm[j];
            }
            gMods[i].Name[j] = 0;
        }
        gModCount = (LONG)n;
    }
    ExFreePoolWithTag(Buf, 'gls8');
}

static const R8S_MOD *
R8sLogFindMod(ULONG64 A)
{
    LONG i;

    for (i = 0; i < gModCount; i++) {
        if (A >= gMods[i].Base && A - gMods[i].Base < gMods[i].Size) {
            return &gMods[i];
        }
    }
    return NULL;
}

/* At bugcheck: every value on the current stack that points into a loaded driver (return
 * addresses, and the saved LR/PC of the trap frame). Pages are checked before reading. */
static VOID
R8sLogStackScan(DEVICE_CONTEXT *Ctx)
{
    char           Line[96], *P, *End = Line + sizeof(Line) - 1;
    ULONG_PTR      Here = (ULONG_PTR)&Line, A, Stop = Here + 24 * 1024;
    ULONG          Hits = 0;
    const R8S_MOD *M;

    for (A = Here & ~(ULONG_PTR)7; A < Stop && Hits < 48; A += 8) {
        if (((A & (PAGE_SIZE - 1)) == 0 || A == (Here & ~(ULONG_PTR)7)) && !MmIsAddressValid((PVOID)A)) {
            break;
        }
        M = R8sLogFindMod(*(ULONG64 *)A);
        if (M == NULL) {
            continue;
        }
        P = PutStr(Line, End, "[r8slog]   sp+");
        P = PutHex(P, End, A - Here, 4);
        P = PutStr(P, End, " ");
        P = PutStr(P, End, M->Name);
        P = PutStr(P, End, "+");
        P = PutHex(P, End, *(ULONG64 *)A - M->Base, 6);
        P = PutStr(P, End, "\r\n");
        *P = '\0';
        AppendLine(Ctx, Line, FALSE);
        Hits++;
    }
    P = PutStr(Line, End, "[r8slog]   stack scan: ");
    P = PutDec(P, End, Hits);
    P = PutStr(P, End, " hits, drivers known ");
    P = PutDec(P, End, (ULONG64)gModCount);
    P = PutStr(P, End, "\r\n");
    *P = '\0';
    AppendLine(Ctx, Line, FALSE);
}

/*
 * The startup script writes to a normal file, X:\Windows\r8s-log.txt
 * (\SystemRoot\r8s-log.txt): cmd.exe redirection to a file always works,
 * and anything new in it is copied into the log RAM here every 5 s.
 */
VOID
R8sLogMirrorFile(_In_ WDFWORKITEM WorkItem)
{
    DEVICE_CONTEXT    *Ctx = GetContext(WdfWorkItemGetParentObject(WorkItem));
    UNICODE_STRING    Path;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK   Iosb;
    HANDLE            File;
    LARGE_INTEGER     Offset;
    NTSTATUS          Status;
    static UCHAR      Buffer[16 * 1024];    /* work items run one at a time */

    R8sLogRefreshModules();
    RtlInitUnicodeString(&Path, L"\\SystemRoot\\r8s-log.txt");
    InitializeObjectAttributes(&Oa, &Path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = ZwCreateFile(&File, GENERIC_READ | SYNCHRONIZE, &Oa, &Iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    for (;;) {
        Offset.QuadPart = Ctx->Mirrored;
        Status = ZwReadFile(File, NULL, NULL, NULL, &Iosb, Buffer, sizeof(Buffer), &Offset, NULL);
        if (!NT_SUCCESS(Status) || (Iosb.Information == 0)) {
            break;
        }

        WdfSpinLockAcquire(Ctx->Lock);
        AppendRaw(Ctx, Buffer, Iosb.Information);
        WdfSpinLockRelease(Ctx->Lock);
        Ctx->Mirrored += (LONGLONG)Iosb.Information;
    }

    ZwClose(File);
}

VOID
R8sLogBugCheck(_In_ PVOID Buffer, _In_ ULONG Length)
{
    DEVICE_CONTEXT *Ctx = gCtx;
    char           Line[160], *P, *End = Line + sizeof(Line) - 1;
    int            i;

    UNREFERENCED_PARAMETER(Buffer);
    UNREFERENCED_PARAMETER(Length);

    if (Ctx == NULL) {
        return;
    }

    /* HIGH_LEVEL, one processor running: no locks. */
    P = PutStr(Line, End, "\r\n[r8slog] BUGCHECK at t=");
    P = PutDec(P, End, KeQueryInterruptTime() / 10000000ULL);
    P = PutStr(P, End, " s");
    if (gBugCheckData != NULL) {
        P = PutStr(P, End, ": code ");
        P = PutHex(P, End, gBugCheckData[0], 8);
        for (i = 1; i <= 4; i++) {
            P = PutStr(P, End, " ");
            P = PutHex(P, End, gBugCheckData[i], 16);
        }
    }

    P = PutStr(P, End, "\r\n");
    *P = '\0';
    AppendLine(Ctx, Line, FALSE);
    R8sLogStackScan(Ctx);
    AppendLine(Ctx, "[r8slog] restarting through the PMU in 15 s\r\n", FALSE);

    /* Windows would restart with PSCI SYSTEM_RESET, which this firmware lacks: the screen would
     * stay up forever. Leave the stop code on screen for a while, then restart. */
    for (i = 0; i < 150; i++) {
        KeStallExecutionProcessor(100000);
    }
    PmuReset();
}

/* Last-chance shutdown (restart or shut down): file systems are flushed, next the HAL would call
 * PSCI SYSTEM_RESET / SYSTEM_OFF, which Samsung's firmware does not have. Shut down (PMIC + PS_HOLD)
 * if the S5 power IRP said so, else restart through the PMU. */
NTSTATUS
R8sLogShutdown(_In_ WDFDEVICE Device, _Inout_ PIRP Irp)
{
    DEVICE_CONTEXT *Ctx = GetContext(Device);

    gLastChanceDone = TRUE;
    FinalAction(Ctx, gS5Seen ? "\r\n[r8slog] last-chance shutdown (after the S5 IRP)\r\n"
                             : "\r\n[r8slog] last-chance shutdown (no S5 IRP yet: shut down or restart unknown)\r\n");
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

/* System power IRPs: remember whether Windows is shutting down or restarting. */
NTSTATUS
R8sLogPower(_In_ WDFDEVICE Device, _Inout_ PIRP Irp)
{
    PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);

    if (Sp->Parameters.Power.Type == SystemPowerState &&
        Sp->Parameters.Power.State.SystemState == PowerSystemShutdown) {
        DEVICE_CONTEXT *Ctx = GetContext(Device);

        gShutdownType = Sp->Parameters.Power.ShutdownType;
        gS5Seen = TRUE;
        AppendLine(Ctx, gShutdownType == PowerActionShutdownOff ? "\r\n[r8slog] S5 IRP: shut down\r\n"
                                                                : "\r\n[r8slog] S5 IRP: restart\r\n", TRUE);
        if (gLastChanceDone) {                  /* the last-chance notification came first */
            FinalAction(Ctx, "[r8slog] S5 after last-chance\r\n");
        }
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

VOID
R8sLogWrite(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t Length)
{
    DEVICE_CONTEXT *Ctx = GetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS       Status;
    PVOID          Buffer;
    size_t         Size;

    if (Length == 0) {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
        return;
    }

    Status = WdfRequestRetrieveInputBuffer(Request, 1, &Buffer, &Size);
    if (!NT_SUCCESS(Status) || (Ctx->Base == NULL)) {
        WdfRequestComplete(Request, NT_SUCCESS(Status) ? STATUS_DEVICE_NOT_READY : Status);
        return;
    }

    WdfSpinLockAcquire(Ctx->Lock);
    AppendRaw(Ctx, (const UCHAR *)Buffer, Size);
    WdfSpinLockRelease(Ctx->Lock);

    /* Report everything as written so cmd.exe redirection never errors when full. */
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, Size);
}

VOID
R8sLogRead(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t Length)
{
    UNREFERENCED_PARAMETER(Queue);
    UNREFERENCED_PARAMETER(Length);

    /* Nothing to read back; EOF. */
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
}
