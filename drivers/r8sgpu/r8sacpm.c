/*
 * r8sacpm.c: temperatures and clocks of the Exynos 990 from Windows, through the ACPM firmware, and the
 * heat safety for Probe-Wifi.ps1 -Perf. R8sThermal = 1 (S:\gpuv.cmd T) turns it on; off by default.
 *
 * Transport: the same polled ACPM IPC as R8sProbe.efi's AcpmSend and r8slog.c (APM SRAM queues, AP2APM
 * mailbox INTGR0 / INTCR1; sequence number in cmd[0] bits 21:16).
 *   TMU  channel 9 (r8s downstream dt acpm_tmu; the S20 FE mainline port's exynos990-acpm-thermal.c and
 *        upstream exynos-acpm-tmu.c): INIT 0x01, READ_TEMP 0x02; cmd[1] = type | zone << 16, the answer
 *        cmd[1] = type | ret << 8 | zone << 16 | temperature (C, signed) << 24. Zones BIG 0, MID 1, LITTLE 2, G3D 3.
 *        Readings outside -40..150 C are dropped (mainline: a bad transfer must not look like a hot chip).
 *   DVFS channel 0: FREQ_REQ 0 / FREQ_GET 1, cmd = { domain, kHz, type } (Jesvi-iOS redwood_exynos_acpm.c
 *        set_rate); domains MIF 0, CL0 2, CL1 3, CL2 4, G3D 10.
 * Policy (Jesvi-iOS's domains[] table: the step at 90 C to the "safe" clocks, back 10 C lower): the hottest
 * zone at 90 C or more puts G3D 455 MHz, CL1 1482, CL0 1053; below 80 C -Perf's clocks come back. Without -Perf
 * (GPU PLL under 500 MHz) it only reads. Every 10 s the temperatures and clocks go to the
 * registry (T_Big, T_Mid, T_Little, T_G3d, Clk*Khz, ThermalSteps, AcpmErrors).
 * GPL-2.0 (this driver).
 */
#include "maliwddm.h"

#define APM_SRAM_PA       0x02039000u
#define APM_SRAM_SIZE     0x38000u
#define APM_MAILBOX_PA    0x15900000u
#define ACPM_INITDATA     0x7000u
#define MBOX_INTGR0       0x08u
#define MBOX_INTCR1       0x20u
#define ACPM_TMU_CH       9u
#define ACPM_DVFS_CH      0u
#define THERMAL_HOT       90
#define THERMAL_COOL      80

typedef struct {
    ULONG Id, Len, Size, TxRear, TxFront, TxBase, RxRear, RxFront, RxBase;
} ACPM_Q;

static volatile UCHAR *gSram, *gMbox;
static ACPM_Q gTmu, gDvfs;
static ULONG gSeq = 1;
static KEVENT gStop;
static PKTHREAD gThread;
static FAST_MUTEX gLock;

static ULONG R32(ULONG Off) { return READ_REGISTER_ULONG((volatile ULONG *)(gSram + Off)); }
static void W32(ULONG Off, ULONG V) { WRITE_REGISTER_ULONG((volatile ULONG *)(gSram + Off), V); }

static BOOLEAN QueueOpen(ULONG Id, ACPM_Q *Q)
{
    ULONG chans = R32(ACPM_INITDATA + 8), max = R32(ACPM_INITDATA + 24);
    if (max == 0 || max > 32 || chans == 0 || chans >= APM_SRAM_SIZE)
        return FALSE;
    for (ULONG i = 0; i < max && chans + (i + 1) * 72 <= APM_SRAM_SIZE; i++) {
        ULONG b = chans + i * 72;
        if (R32(b) != Id)
            continue;
        Q->Id = Id;
        Q->TxRear = R32(b + 16); Q->TxFront = R32(b + 20); Q->TxBase = R32(b + 24);
        Q->RxRear = R32(b + 40); Q->RxFront = R32(b + 44); Q->RxBase = R32(b + 48);
        Q->Len = R32(b + 52); Q->Size = R32(b + 56);
        if (Q->Len == 0 || Q->Len > 64 || Q->Size < 16 || Q->Size > 64 ||
            Q->TxBase >= APM_SRAM_SIZE || Q->RxBase >= APM_SRAM_SIZE ||
            Q->TxBase + Q->Len * Q->Size > APM_SRAM_SIZE || Q->RxBase + Q->Len * Q->Size > APM_SRAM_SIZE)
            return FALSE;
        return TRUE;
    }
    return FALSE;
}

/* One command, Cmd[0..3] in and the answer out; FALSE after 100 ms. */
static BOOLEAN AcpmSend(ACPM_Q *Q, ULONG Cmd[4])
{
    ULONG front, rear, next, seq, i, j, got;
    BOOLEAN ok = FALSE;

    ExAcquireFastMutex(&gLock);
    front = R32(Q->TxFront);
    next = (front + 1) % Q->Len;
    for (i = 0; i < 1000 && next == R32(Q->TxRear); i++)
        KeStallExecutionProcessor(100);
    if (next == R32(Q->TxRear))
        goto out;
    seq = gSeq;
    gSeq = (gSeq % 63) + 1;
    Cmd[0] = (Cmd[0] & ~(0x3Fu << 16)) | (seq << 16);
    for (j = 0; j < Q->Size / 4; j++)
        W32(Q->TxBase + Q->Size * front + 4 * j, j < 4 ? Cmd[j] : 0);
    W32(Q->TxFront, next);
    WRITE_REGISTER_ULONG((volatile ULONG *)(gMbox + MBOX_INTGR0), (1u << Q->Id) << 16);
    for (i = 0; i < 1000 && !ok; i++) {
        front = R32(Q->RxFront);
        rear = R32(Q->RxRear);
        for (j = rear; j != front && front < Q->Len && rear < Q->Len; j = (j + 1) % Q->Len) {
            got = R32(Q->RxBase + Q->Size * j);
            if (((got >> 16) & 0x3F) != seq)
                continue;
            Cmd[0] = got;
            Cmd[1] = R32(Q->RxBase + Q->Size * j + 4);
            Cmd[2] = R32(Q->RxBase + Q->Size * j + 8);
            Cmd[3] = R32(Q->RxBase + Q->Size * j + 12);
            if (j != rear)
                for (ULONG k = 0; k < Q->Size / 4; k++)
                    W32(Q->RxBase + Q->Size * j + 4 * k, R32(Q->RxBase + Q->Size * rear + 4 * k));
            W32(Q->RxRear, (rear + 1) % Q->Len);
            WRITE_REGISTER_ULONG((volatile ULONG *)(gMbox + MBOX_INTCR1), 1u << Q->Id);
            ok = TRUE;
            break;
        }
        if (!ok)
            KeStallExecutionProcessor(100);
    }
out:
    ExReleaseFastMutex(&gLock);
    return ok;
}

static LONG ReadTemp(ULONG Zone)
{
    ULONG c[4] = { 0, 0x02 | (Zone << 16), 0, 0 };
    if (!AcpmSend(&gTmu, c) || (CHAR)((c[1] >> 8) & 0xFF) < 0)
        return MINLONG;
    LONG t = (CHAR)(c[1] >> 24);
    return (t < -40 || t > 150) ? MINLONG : t;
}

static void FreqReq(ULONG Domain, ULONG Khz)
{
    ULONG c[4] = { Domain, Khz, 0, 0 };
    (void)AcpmSend(&gDvfs, c);
}

/* Perf: what Probe-Wifi -Perf -PerfM5 sets (R8sProbe ClockSetup), the clocks a cool-down comes back to (also after
 * -PerfMax: back at these, not at its 2106/1898); Safe: Jesvi-iOS's hot step. The M5s are in: they are the hottest
 * (Jesvi: 89 C at their top). Without -PerfM5 they sit at 266 MHz and never get near 90 C. */
static const struct { ULONG Domain; PCWSTR Name; ULONG Safe; ULONG Perf; } kDom[] = {
    { 2, L"ClkCl0Khz", 1053000, 1456000 }, { 3, L"ClkCl1Khz", 1482000, 1794000 },
    { 4, L"ClkCl2Khz", 1196000, 1586000 }, { 10, L"ClkG3dKhz", 455000, 572000 },
};

static KSTART_ROUTINE ThermalThread;
static VOID ThermalThread(PVOID Ctx)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Ctx;
    static const PCWSTR names[4] = { L"T_Big", L"T_Mid", L"T_Little", L"T_G3d" };
    ULONG start[ARRAYSIZE(kDom)], tick = 0, steps = 0, errors = 0;
    BOOLEAN hot = FALSE;
    LARGE_INTEGER second;
    second.QuadPart = -10000000;

    /* ACPM does not answer FREQ_GET here (it reads 0; Jesvi-iOS saw the same, run 20). The clocks to come
     * back to are -Perf's when the GPU's PLL says the UEFI set them (572 MHz or more), else no step is taken. */
    /* (decided at the first reading, a second in: the driver reads the GPU's PLL after this thread starts) */
    BOOLEAN perfKnown = FALSE;
    for (ULONG d = 0; d < ARRAYSIZE(kDom); d++)
        start[d] = 0;
    while (KeWaitForSingleObject(&gStop, Executive, KernelMode, FALSE, &second) == STATUS_TIMEOUT) {
        LONG t[4], worst = MINLONG;
        /* A->GpuClk is read from the PLL at StartDevice (MapGpu), which comes after AddDevice started this thread:
         * the earlier versions looked a second in, before it, and always found "no -Perf". 5 s in, it is set. */
        if (!perfKnown && tick >= 5 && A->GpuClk != 0) {
            BOOLEAN perf = A->GpuClk >= 500000000u;
            for (ULONG d = 0; d < ARRAYSIZE(kDom); d++)
                start[d] = perf ? kDom[d].Perf : 0;
            MwLog(A, L"ThermalPerf", perf);
            perfKnown = TRUE;
        }
        for (ULONG z = 0; z < 4; z++) {
            t[z] = ReadTemp(z);
            if (t[z] == MINLONG)
                errors++;
            else if (t[z] > worst)
                worst = t[z];
        }
        if (worst != MINLONG && !hot && worst >= THERMAL_HOT) {
            for (ULONG d = 0; d < ARRAYSIZE(kDom); d++)
                if (kDom[d].Safe != 0 && start[d] > kDom[d].Safe)
                    FreqReq(kDom[d].Domain, kDom[d].Safe);
            hot = TRUE;
            steps++;
            MwLog(A, L"ThermalSteps", steps);
            MwLog(A, L"ThermalHotC", (ULONG)worst);
        } else if (worst != MINLONG && hot && worst < THERMAL_COOL) {
            for (ULONG d = 0; d < ARRAYSIZE(kDom); d++)
                if (kDom[d].Safe != 0 && start[d] > kDom[d].Safe)
                    FreqReq(kDom[d].Domain, start[d]);
            hot = FALSE;
        }
        if (++tick % 10 == 0) {
            for (ULONG z = 0; z < 4; z++)
                MwLog(A, names[z], (ULONG)t[z]);
            MwLog(A, L"ClkG3dHzNow", MwGpuClkHzNow(A));
            MwLog(A, L"ThermalHot", hot);
            MwLog(A, L"AcpmErrors", errors);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

void MwAcpmStart(MW_ADAPTER *A)
{
    PHYSICAL_ADDRESS pa;
    HANDLE h;
    ULONG state = 1;

    if (MwSetting(A, L"R8sThermal", 0) == 0)
        goto done;
    ExInitializeFastMutex(&gLock);
    KeInitializeEvent(&gStop, NotificationEvent, FALSE);
    state = 2;
    pa.QuadPart = APM_SRAM_PA;
    gSram = (volatile UCHAR *)MmMapIoSpaceEx(pa, APM_SRAM_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = APM_MAILBOX_PA;
    gMbox = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (gSram == NULL || gMbox == NULL)
        goto fail;
    state = 3;
    if (!QueueOpen(ACPM_TMU_CH, &gTmu) || !QueueOpen(ACPM_DVFS_CH, &gDvfs))
        goto fail;
    state = 4;
    {
        ULONG c[4] = { 0, 0x01, 0, 0 };     /* TMU INIT */
        if (!AcpmSend(&gTmu, c))
            goto fail;
        MwLog(A, L"TmuInitRet", (c[1] >> 8) & 0xFF);
    }
    state = 5;
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, ThermalThread, A)))
        goto fail;
    (void)ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&gThread, NULL);
    ZwClose(h);
    state = 0;
    goto done;
fail:
    if (gSram != NULL) { MmUnmapIoSpace((PVOID)gSram, APM_SRAM_SIZE); gSram = NULL; }
    if (gMbox != NULL) { MmUnmapIoSpace((PVOID)gMbox, 0x1000); gMbox = NULL; }
done:
    MwLog(A, L"ThermalStatus", state);
}

void MwAcpmStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
    if (gThread == NULL)
        return;
    KeSetEvent(&gStop, 0, FALSE);
    KeWaitForSingleObject(gThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(gThread);
    gThread = NULL;
    MmUnmapIoSpace((PVOID)gSram, APM_SRAM_SIZE); gSram = NULL;
    MmUnmapIoSpace((PVOID)gMbox, 0x1000); gMbox = NULL;
}
