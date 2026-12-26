// SPDX-License-Identifier: GPL-2.0
/*
 * r8s: the framebuffer copy split over several cores.
 *
 * Without a scanout engine pointed at our allocations every frame is a CPU copy of the
 * whole 1080x2400 primary (10 MB) into the firmware framebuffer. The primary is in
 * write-combined pages, which one core reads slowly (the watchdog measured 19 ms a frame on
 * the S20 FE, 2026-12-26): uncached reads are latency-bound, so several cores reading at
 * once get several times the bandwidth. Helper threads, each taking a band of rows.
 * R8sCopyThreads (Device Parameters): how many bands, 1 = the old single copy. Default 4.
 */
#include "maliwddm.h"

#define R8S_COPY_MAX 8

typedef struct {
    PUCHAR Dst, Src;
    ULONG DstPitch, SrcPitch, Bytes, Row0, Rows;
} R8S_BAND;

static struct {
    ULONG Count;                        /* helper threads running */
    KEVENT Go[R8S_COPY_MAX];
    KEVENT Done;
    volatile LONG Pending;
    volatile LONG Stop;
    R8S_BAND Band[R8S_COPY_MAX];
    PKTHREAD Thread[R8S_COPY_MAX];
} Cp;

static void CopyBand(const R8S_BAND *B)
{
    for (ULONG y = B->Row0; y < B->Row0 + B->Rows; y++)
        RtlCopyMemory(B->Dst + (SIZE_T)y * B->DstPitch, B->Src + (SIZE_T)y * B->SrcPitch, B->Bytes);
}

static VOID Helper(PVOID Context)
{
    ULONG i = (ULONG)(ULONG_PTR)Context;

    for (;;) {
        KeWaitForSingleObject(&Cp.Go[i], Executive, KernelMode, FALSE, NULL);
        if (Cp.Stop)
            break;
        CopyBand(&Cp.Band[i]);
        if (InterlockedDecrement(&Cp.Pending) == 0)
            KeSetEvent(&Cp.Done, IO_NO_INCREMENT, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* At PASSIVE_LEVEL from the adapter's copy thread. Threads - 1 helpers are made once. */
static void Start(ULONG Helpers)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE h;

    KeInitializeEvent(&Cp.Done, SynchronizationEvent, FALSE);
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    for (ULONG i = 0; i < Helpers && i < R8S_COPY_MAX; i++) {
        KeInitializeEvent(&Cp.Go[i], SynchronizationEvent, FALSE);
        if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, Helper, (PVOID)(ULONG_PTR)i)))
            break;
        if (!NT_SUCCESS(ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                  (PVOID *)&Cp.Thread[i], NULL)))
            Cp.Thread[i] = NULL;
        ZwClose(h);
        Cp.Count = i + 1;
    }
}

void R8sParallelCopy(MW_ADAPTER *A, PUCHAR Dst, ULONG DstPitch, PUCHAR Src, ULONG SrcPitch, ULONG Bytes, ULONG Rows)
{
    static LONG Want = -1;
    ULONG n, per, row = 0;

    if (Want < 0)
        Want = (LONG)MwSetting(A, L"R8sCopyThreads", 4);
    n = (ULONG)Want;
    if (n > R8S_COPY_MAX)
        n = R8S_COPY_MAX;
    if (n > 1 && Cp.Count == 0 && KeGetCurrentIrql() == PASSIVE_LEVEL)
        Start(n - 1);
    if (n <= 1 || Cp.Count == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL || Rows < 64) {
        R8S_BAND b = { Dst, Src, DstPitch, SrcPitch, Bytes, 0, Rows };
        CopyBand(&b);
        return;
    }
    n = Cp.Count + 1;                   /* the helpers and this thread */
    per = (Rows + n - 1) / n;
    Cp.Pending = (LONG)Cp.Count;
    for (ULONG i = 0; i < Cp.Count; i++) {
        R8S_BAND b = { Dst, Src, DstPitch, SrcPitch, Bytes, row, min(per, Rows - row) };
        Cp.Band[i] = b;
        row += b.Rows;
        KeSetEvent(&Cp.Go[i], IO_NO_INCREMENT, FALSE);
    }
    {
        R8S_BAND mine = { Dst, Src, DstPitch, SrcPitch, Bytes, row, Rows - row };
        CopyBand(&mine);
    }
    KeWaitForSingleObject(&Cp.Done, Executive, KernelMode, FALSE, NULL);
}

void R8sParallelCopyStop(void)
{
    if (Cp.Count == 0)
        return;
    Cp.Stop = 1;
    for (ULONG i = 0; i < Cp.Count; i++) {
        KeSetEvent(&Cp.Go[i], IO_NO_INCREMENT, FALSE);
        if (Cp.Thread[i] != NULL) {
            KeWaitForSingleObject(Cp.Thread[i], Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(Cp.Thread[i]);
            Cp.Thread[i] = NULL;
        }
    }
    Cp.Count = 0;
    Cp.Stop = 0;
}
