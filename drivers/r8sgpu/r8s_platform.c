// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 8895 platform layer for maliwddm: provides the panel/HPD/scanout/
 * backlight/PCW/VDEC entry points expected by adapter.c, display.c, memory.c,
 * and command.c without touching RK3576 MMIO (VOP2, HDMI, DP, PWM, VDEC).
 *
 * The internal 1080x2400 panel uses the firmware mode and an emulated vsync.
 * ScanOut points the display at contiguous primaries; GOP remains the fallback.
 */
#include "maliwddm.h"
#include "wddm2.h"

/* ---- backlight (internal DSI panel; fixed 100% — AMOLED blanks cleanly via FbVa) ---- */

void MwBacklightStart(MW_ADAPTER *A)
{
    A->BlVa = NULL;
    A->BlLevel = 100;
    A->BlOff = FALSE;
}

BOOLEAN MwBacklightPresent(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
    return FALSE;
}

void MwBacklightStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwBacklightPower(MW_ADAPTER *A, BOOLEAN On)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(On);
}

NTSTATUS MwBacklightQueryInterface(MW_ADAPTER *A, PQUERY_INTERFACE Qi)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Qi);
    return STATUS_NOT_SUPPORTED;
}

/* ---- performance counters (PCW) ---- */

void MwPcwInit(void)
{
}

void MwPcwExit(void)
{
}

void MwPcwAttach(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwPcwDetach(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

/* ---- video decoder export/proxy ---- */

void MwVdecInit(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecStart(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecGone(MW_ADAPTER *A, MW_ALLOCATION *Alloc, ULONG Why)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Alloc);
    UNREFERENCED_PARAMETER(Why);
}

NTSTATUS MwEscapeVdecExport(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc, MW_ESCAPE_VDEC_EXPORT_DATA *D)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Esc);
    UNREFERENCED_PARAMETER(D);
    return STATUS_NOT_SUPPORTED;
}

void MwVdecKmdInit(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecKmdStart(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecKmdStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwVdecKmdDeviceGone(MW_DEVICE *Dev)
{
    UNREFERENCED_PARAMETER(Dev);
}

NTSTATUS MwEscapeVdecCall(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Esc);
    return STATUS_NOT_SUPPORTED;
}

/* ---- scan-out (r8s, Exynos 990): DECON_F window 5, IDMA channel 0, no SysMMU ----
 * Zero-copy the Jesvi-iOS way (MiniIOMobileFramebuffer.cpp fb_flip): the display DMA reads
 * physical addresses (its SysMMU stays in the bypass the bootloader left), so a frame it shows
 * must be one physically contiguous piece below 4 GB. The first try (2026-12-26) switched
 * SysMMU_DPU0 on as the S8 driver does and the phone stopped with WHEA 0x124 at 19 s: that block
 * is not touched any more.
 *
 * A pool of contiguous screen-sized slots is taken at start. When VidMm makes a primary resident
 * (MwScanMap, under the MMU lock, after its own pages were mapped), its picture is copied into a
 * free slot and the Mali MMU is pointed at the slot instead: the GPU draws there, and a flip is
 * IDMA0 BASE_Y8 = the slot's physical address plus a shadow update (R8sProbe dputest: latched in
 * 7 ms). CPU views of that primary (presents, the fallback copy) use the slot too (ScanVa). On
 * eviction (MwScanEvict) the panel goes back to the UEFI framebuffer, the picture is copied back to
 * VidMm's pages and the slot is freed. ScanOut = 1 (S:\gpuv.cmd S) turns it on; off by default. */
#define SCAN_DECON_PA        0x19050000u
#define SCAN_DMA_PA          0x19091000u
#define SCAN_GOP             0xF1000000u
#define DMA_BASE             0x040u
#define DMA_SHADOW_BASE      0x840u
#define DECON_UPDATE         0x060u
#define DECON_UPDATE_WINDOW5 (0x80000000u | (1u << 5))
#define SCAN_POOL_SLOTS      4u
#define SCAN_MAX_PITCH       4608u      /* 1152 pixels: the runtime pads rows */
#define DMA_SRC_SIZE         0x010u     /* height << 16 | source width in pixels (the stride) */
#define SCAN_GOP_SRC_SIZE    0x09600438u

static PFN_NUMBER *ScanPfn;     /* one slot's pages, filled under the MMU lock */

static ULONG ScanRead(const UCHAR *Regs, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Regs + Offset));
}

static void ScanWrite(UCHAR *Regs, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Regs + Offset), Value);
}

static BOOLEAN ScanTryLock(MW_ADAPTER *A)
{
    return InterlockedCompareExchange(&A->ScanGate, 1, 0) == 0;
}

static void ScanLock(MW_ADAPTER *A)
{
    LARGE_INTEGER pause;
    pause.QuadPart = -10000;
    while (!ScanTryLock(A))
        KeDelayExecutionThread(KernelMode, FALSE, &pause);
}

static void ScanUnlock(MW_ADAPTER *A)
{
    InterlockedExchange(&A->ScanGate, 0);
}

static PUCHAR ScanMapResource(MW_ADAPTER *A, ULONG Address, ULONG Length)
{
    DXGK_DEVICE_INFO info;
    if (!NT_SUCCESS(A->Dxgk.DxgkCbGetDeviceInformation(A->Dxgk.DeviceHandle, &info)))
        return NULL;
    PCM_RESOURCE_LIST list = info.TranslatedResourceList;
    for (ULONG l = 0; list != NULL && l < list->Count; l++) {
        PCM_PARTIAL_RESOURCE_LIST resources = &list->List[l].PartialResourceList;
        for (ULONG i = 0; i < resources->Count; i++) {
            const CM_PARTIAL_RESOURCE_DESCRIPTOR *r = &resources->PartialDescriptors[i];
            if (r->Type == CmResourceTypeMemory && r->u.Memory.Start.QuadPart == Address &&
                r->u.Memory.Length == Length)
                return MmMapIoSpaceEx(r->u.Memory.Start, Length, PAGE_READWRITE | PAGE_NOCACHE);
        }
    }
    return NULL;
}

/* Wait FALSE: a flip, as Jesvi-iOS's flipNow(): the base, then a shadow update of the global
 * set and the window, and back; DECON takes it at the next TE (command mode). Flips come at a
 * raised IRQL, where the first version's wait was 40 x 50 us = 2 ms against the 7 ms R8sProbe
 * measured: a flip "failed" and ScanOut turned itself off after 4 (log 20261226-211257). The
 * next flip checks this one landed (MwScanFlip). Wait TRUE (back to the UEFI framebuffer before
 * a slot is freed): waits for the latch, up to 40 ms. */
static BOOLEAN ScanSetBase(MW_ADAPTER *A, ULONG Address, BOOLEAN Wait)
{
    KeMemoryBarrier();
    ScanWrite(A->ScanDma, DMA_BASE, Address);
    ScanWrite(A->ScanDecon, DECON_UPDATE, ScanRead(A->ScanDecon, DECON_UPDATE) | DECON_UPDATE_WINDOW5);
    if (!Wait)
        return TRUE;
    BOOLEAN passive = KeGetCurrentIrql() <= APC_LEVEL;
    for (ULONG i = 0; i < (passive ? 40u : 800u); i++) {
        if (ScanRead(A->ScanDma, DMA_SHADOW_BASE) == Address)
            return TRUE;
        if (passive) {
            LARGE_INTEGER ms;
            ms.QuadPart = -10000;
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        } else {
            KeStallExecutionProcessor(50);
        }
    }
    return ScanRead(A->ScanDma, DMA_SHADOW_BASE) == Address;
}

/* The IDMA's source width (its stride, in pixels) for a surface of Pitch bytes; shadowed like
 * the base, so it lands with the same update. */
static void ScanSetPitch(MW_ADAPTER *A, ULONG Pitch)
{
    if (Pitch == A->ScanCurPitch)
        return;
    ScanWrite(A->ScanDma, DMA_SRC_SIZE, (A->Fb.Height << 16) | (Pitch / 4));
    A->ScanCurPitch = Pitch;
}

static ULONG ScanSlotOf(MW_ADAPTER *A, ULONG Address)
{
    return (ULONG)((Address - A->ScanTablesPa.LowPart) / A->ScanSlotBytes);
}

static void ScanRecordRetirement(MW_ADAPTER *A)
{
    if (A->ScanCurrentIova != 0) {
        MW_ALLOCATION *p = A->ScanSlot[ScanSlotOf(A, A->ScanCurrentIova)];
        if (p != NULL)
            p->ScanLastUse = KeQueryInterruptTime();
    }
}

static void ScanShowGop(MW_ADAPTER *A)
{
    if (!A->ScanPaging)
        return;
    ScanSetPitch(A, A->Fb.Pitch);
    if (ScanSetBase(A, SCAN_GOP, KeGetCurrentIrql() <= APC_LEVEL)) {
        ScanRecordRetirement(A);
        A->ScanShowing = FALSE;
        A->ScanCurrentIova = 0;
        A->ScanToFbs++;
    }
}

static void ScanReleaseResources(MW_ADAPTER *A)
{
    if (A->ScanTables != NULL) {
        MmFreeContiguousMemorySpecifyCache(A->ScanTables, A->ScanTablesTotal, MmWriteCombined);
        A->ScanTables = NULL;
    }
    if (ScanPfn != NULL) {
        ExFreePoolWithTag(ScanPfn, MW_TAG);
        ScanPfn = NULL;
    }
    if (A->ScanDma != NULL) {
        MmUnmapIoSpace(A->ScanDma, 0x1000);
        A->ScanDma = NULL;
    }
    if (A->ScanDecon != NULL) {
        /* the TE-locked vsync (command.c VsyncTeTick) reads it from a timer callback */
        PUCHAR decon = A->ScanDecon;
        A->ScanDecon = NULL;
        KeMemoryBarrier();
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            LARGE_INTEGER ms;
            ms.QuadPart = -10000;
            for (ULONG i = 0; i < 100 && A->VsyncInCb != 0; i++)
                KeDelayExecutionThread(KernelMode, FALSE, &ms);
        }
        MmUnmapIoSpace(decon, 0x1000);
    }
}

void MwScanStart(MW_ADAPTER *A)
{
    A->ScanSetting = MwSetting(A, L"ScanOut", 0) != 0;
    A->ScanMmu = NULL;
    ULONG state = 1;
    if (!A->ScanSetting || A->Fb.PhysicAddress.QuadPart != SCAN_GOP ||
        A->Fb.Width != 1080 || A->Fb.Height != 2400 || A->Fb.Pitch != 4320)
        goto done;
    state = 2;
    A->ScanDecon = ScanMapResource(A, SCAN_DECON_PA, 0x1000);
    A->ScanDma = ScanMapResource(A, SCAN_DMA_PA, 0x1000);
    if (A->ScanDecon == NULL || A->ScanDma == NULL)
        goto fail;
    {
        /* The panel's real refresh, from DECON FRAME_COUNT over 200 ms (S20 FE mainline port: S-Boot leaves it at
         * ~118-120 Hz). R8sHz120 (display.c) reports 120 Hz to Windows only when this says >= 100. */
        LARGE_INTEGER wait;
        ULONG f0 = ScanRead(A->ScanDecon, 0x2A0), f1;
        wait.QuadPart = -2000000;
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
        f1 = ScanRead(A->ScanDecon, 0x2A0);
        A->PanelHz = (f1 - f0) * 5;
        MwLog(A, L"PanelHz", A->PanelHz);
    }
    MwLog(A, L"ScanDmaBase", ScanRead(A->ScanDma, DMA_BASE));
    MwLog(A, L"ScanDmaShadow", ScanRead(A->ScanDma, DMA_SHADOW_BASE));
    MwLog(A, L"ScanDmaSize", ScanRead(A->ScanDma, 0x010));
    MwLog(A, L"ScanPaths", ScanRead(A->ScanDecon, 0x214));
    MwLog(A, L"ScanChannels", ScanRead(A->ScanDecon, 0x218));
    state = 3;
    /* The UEFI's layout as R8sProbe found it: window 5 on (DATA_PATH_CONTROL_0 bit 20) fed by
     * channel 0 (DATA_PATH_CONTROL_1 bits 22:20 = 0), 1080x2400 read from 0xF1000000 itself,
     * i.e. physical addresses (Jesvi's test: no SysMMU in the way). */
    if (ScanRead(A->ScanDma, DMA_BASE) != SCAN_GOP ||
        ScanRead(A->ScanDma, DMA_SHADOW_BASE) != SCAN_GOP ||
        ScanRead(A->ScanDma, 0x010) != 0x09600438 ||
        (ScanRead(A->ScanDecon, 0x214) & 0x00333333u) != (1u << 20) ||
        (ScanRead(A->ScanDecon, 0x218) & 0x00700000u) != 0)
        goto fail;

    state = 4;
    A->ScanSlotBytes = (ULONG)ROUND_TO_PAGES((SIZE_T)SCAN_MAX_PITCH * A->Fb.Height);
    ScanPfn = (PFN_NUMBER *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                            (A->ScanSlotBytes >> PAGE_SHIFT) * sizeof(PFN_NUMBER), MW_TAG);
    if (ScanPfn == NULL)
        goto fail;
    {
        PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
        high.QuadPart = 0xFFFFFFFFull;
        for (ULONG n = SCAN_POOL_SLOTS; n >= 2 && A->ScanTables == NULL; n--) {
            A->ScanTablesTotal = A->ScanSlotBytes * n;
            A->ScanTables = MmAllocateContiguousMemorySpecifyCache(A->ScanTablesTotal, low, high,
                                                                   boundary, MmWriteCombined);
            A->ScanSlotCount = n;
        }
    }
    if (A->ScanTables == NULL)
        goto fail;
    state = 5;
    A->ScanTablesPa = MmGetPhysicalAddress(A->ScanTables);
    if (A->ScanTablesPa.QuadPart + A->ScanTablesTotal > 0x100000000ull)
        goto fail;
    RtlZeroMemory(A->ScanTables, A->ScanTablesTotal);
    KeMemoryBarrier();
    MwLog(A, L"ScanPoolPa", A->ScanTablesPa.LowPart);
    MwLog(A, L"ScanPoolSlots", A->ScanSlotCount);
    A->ScanCurPitch = A->Fb.Pitch;
    A->ScanPaging = TRUE;       /* "scan-out active": the display may be pointed at a slot */
    A->ScanOn = 1;
    A->ScanReady = TRUE;
    state = 0;
    goto done;
fail:
    ScanReleaseResources(A);
    A->ScanSlotCount = 0;
done:
    MwLog(A, L"ScanOut", A->ScanReady);
    MwLog(A, L"ScanInitStatus", state);
}

static void ScanDisable(MW_ADAPTER *A)
{
    A->ScanOn = 0;
    ScanShowGop(A);
}

void MwScanStop(MW_ADAPTER *A)
{
    ScanLock(A);
    BOOLEAN wasReady = A->ScanReady;
    A->ScanReady = FALSE;
    if (wasReady) {
        ScanDisable(A);
        /* The slots stay while any primary still lives in one: the GPU maps them. */
        BOOLEAN used = FALSE;
        for (ULONG i = 0; i < A->ScanSlotCount; i++)
            used |= A->ScanSlot[i] != NULL;
        if (!used && ScanRead(A->ScanDma, DMA_SHADOW_BASE) == SCAN_GOP)
            ScanReleaseResources(A);
    }
    ScanUnlock(A);
}

void MwScanToFb(MW_ADAPTER *A)
{
    if (!ScanTryLock(A))
        return;
    if (A->ScanShowing)
        ScanShowGop(A);
    else if (A->ScanReady && A->ScanPaging)
        ScanWrite(A->ScanDecon, DECON_UPDATE, DECON_UPDATE_WINDOW5);   /* command mode: a new frame */
    ScanUnlock(A);
}

BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How)
{
    UNREFERENCED_PARAMETER(How);
    if (A != NULL && Width == A->Fb.Width && Height == A->Fb.Height) {
        A->Scaled = FALSE;
        A->ScrW = Width;
        A->ScrH = Height;
        A->ScrHow = MW_SCL_IDENTITY;
        return TRUE;
    }
    return FALSE;
}

void MwScanNativeWindow(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

ULONG MwScanWhy(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    if (!A->ScanReady || !A->ScanOn)
        return MW_SCAN_WHY_OFF;
    if (P == NULL || P->ScanIova == 0)
        return MW_SCAN_WHY_NOT_MAPPED;
    if (MwFlipDegrees(A, P) != 0)
        return MW_SCAN_WHY_ROTATED;
    return 0;
}

BOOLEAN MwScanUsable(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    return MwScanWhy(A, P) == 0;
}

void MwScanCheck(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    if (!A->ScanReady)
        return;
    ScanLock(A);
    if (!On) {
        A->ScanResume = A->ScanOn != 0;
        ScanDisable(A);
    } else if (A->ScanResume) {
        A->ScanResume = FALSE;
        A->ScanOn = 1;
    }
    ScanUnlock(A);
}

ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Which);
    if (FaultAddr != NULL)
        *FaultAddr = 0;
    return MAXULONG;
}

BOOLEAN MwScanFlip(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    if (!A->ScanReady || !ScanTryLock(A))
        return FALSE;
    BOOLEAN shown = FALSE;
    if (A->SourceVisible && MwScanWhy(A, P) == 0) {
        ULONG address = P->ScanIova;
        /* the last flip should have landed by now (one TE, ~16 ms): count the late ones
         * (ScanFaults, the address in ScanFaultAddr); nothing is turned off for them */
        ULONG latched = ScanRead(A->ScanDma, DMA_SHADOW_BASE);
        if (A->ScanCurrentIova != 0 && latched != A->ScanCurrentIova) {
            A->ScanFaults++;
            A->ScanFaultAddr = latched;
        }
        if (address != A->ScanCurrentIova)
            ScanRecordRetirement(A);
        A->ScanCurrentIova = address;
        ScanSetPitch(A, P->Pitch);
        shown = ScanSetBase(A, address, FALSE);
        A->ScanShowing = TRUE;
        P->ScanLastUse = KeQueryInterruptTime();
        A->ScanFlips++;
    }
    ScanUnlock(A);
    return shown;
}

ULONG MwScan2Why(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return MW_SCAN_WHY_OFF;
}

BOOLEAN MwScan2Flip(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return FALSE;
}

void MwScan2ToFb(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Mst);
    UNREFERENCED_PARAMETER(Cfg);
    UNREFERENCED_PARAMETER(Pa);
}

/* Called with the MMU lock held, right after VidMm's pages were mapped at P->GpuVa. */
void MwScanMap(MW_ADAPTER *A, struct _MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    UNREFERENCED_PARAMETER(Pfn);
    if (!A->ScanReady || (P->Flags & MW_ALLOC_PRIMARY) == 0)
        return;
    /* Why a primary is refused, as bits (Wd_ScanLastWhy): 1 size, 2 pitch, 4 pages, 8 format,
     * 16 no MDL or an MDL offset, 32 no CPU view, 64 the Mali MMU refused the slot. A pitch from
     * 4320 to SCAN_MAX_PITCH is taken (rows padded by the runtime): the IDMA's source width is
     * set to it per flip (ScanSetPitch). */
    ULONG why = 0, bytes = P->Pitch * P->Height;
    if (P->Width != A->Fb.Width || P->Height != A->Fb.Height)
        why |= 1;
    if (P->Pitch < A->Fb.Pitch || P->Pitch > SCAN_MAX_PITCH || (P->Pitch & 3) != 0)
        why |= 2;
    if (why == 0 && Pages < BYTES_TO_PAGES(bytes))
        why |= 4;
    if (P->Format != D3DDDIFMT_A8R8G8B8 && P->Format != D3DDDIFMT_X8R8G8B8)
        why |= 8;
    if (P->Mdl == NULL || MmGetMdlByteOffset(P->Mdl) != 0)
        why |= 16;
    PUCHAR src = NULL;
    if (why == 0) {
        src = (PUCHAR)MmGetSystemAddressForMdlSafe(P->Mdl, NormalPagePriority | MdlMappingNoExecute);
        if (src == NULL)
            why |= 32;
    }
    if (why != 0) {
        A->ScanLastW = P->Width;
        A->ScanLastH = P->Height;
        A->ScanLastPitch = P->Pitch;
        A->ScanLastFormat = (ULONG)P->Format;
        A->ScanLastPages = Pages;
        A->ScanLastWhy = why;
        A->ScanMismatch++;
        return;
    }
    src += (SIZE_T)P->MdlPage << PAGE_SHIFT;
    /* only the allocation's own pages: the rest of the GPU VA range is someone else's */
    ULONG slotPages = BYTES_TO_PAGES(bytes);

    ScanLock(A);
    if (!A->ScanReady || P->ScanIova != 0)
        goto done;
    ULONG slot;
    for (slot = 0; slot < A->ScanSlotCount && A->ScanSlot[slot] != NULL; slot++) {}
    if (slot == A->ScanSlotCount) {
        A->ScanNoSlot++;
        goto done;
    }
    PUCHAR va = (PUCHAR)A->ScanTables + (SIZE_T)slot * A->ScanSlotBytes;
    ULONG64 pa = (ULONG64)A->ScanTablesPa.QuadPart + (ULONG64)slot * A->ScanSlotBytes;
    /* The picture so far (VidMm may have filled it), then the GPU's view moves to the slot. */
    RtlCopyMemory(va, src, bytes);
    KeMemoryBarrier();
    for (ULONG i = 0; i < slotPages; i++)
        ScanPfn[i] = (PFN_NUMBER)((pa >> PAGE_SHIFT) + i);
    if (!NT_SUCCESS(MkMmuMapPages(&A->Gpu, P->GpuVa, ScanPfn, slotPages, (P->Flags & MW_ALLOC_NOEXEC) != 0)) ||
        !NT_SUCCESS(MwFlushMmu(A, P->GpuVa, slotPages, FALSE))) {
        /* back to VidMm's pages */
        (void)MkMmuMapPages(&A->Gpu, P->GpuVa, Pfn, slotPages, (P->Flags & MW_ALLOC_NOEXEC) != 0);
        (void)MwFlushMmu(A, P->GpuVa, slotPages, FALSE);
        A->ScanLastWhy = 64;
        A->ScanMismatch++;
        goto done;
    }
    A->ScanSlot[slot] = P;
    P->ScanLastUse = 0;
    P->ScanVa = va;
    P->ScanIova = (ULONG)pa;
    A->ScanMaps++;
done:
    ScanUnlock(A);
}

/* Leaves the slot. CopyBack: the picture goes back to VidMm's pages (an eviction: VidMm keeps
 * them), and the GPU's view with it. Called with the MMU lock held. */
static void ScanLeave(MW_ADAPTER *A, struct _MW_ALLOCATION *P, BOOLEAN CopyBack)
{
    if (P->ScanIova == 0)
        return;
    ScanLock(A);
    ULONG iova = P->ScanIova;
    if (iova == 0)
        goto done;
    if (A->ScanCurrentIova == iova || A->ScanShowing) {
        ScanShowGop(A);
        if (A->ScanCurrentIova == iova) {
            /* the panel did not go back: keep the slot (the DMA may read it) */
            A->ScanOn = 0;
            A->ScanAutoOff++;
            A->ScanShowing = FALSE;
            A->ScanCurrentIova = 0;
        }
    }
    ULONG slot = ScanSlotOf(A, iova);
    if (CopyBack && P->Mdl != NULL && P->MdlPages != 0) {
        PUCHAR dst = (PUCHAR)MmGetSystemAddressForMdlSafe(P->Mdl, NormalPagePriority | MdlMappingNoExecute);
        if (dst != NULL) {
            dst += (SIZE_T)P->MdlPage << PAGE_SHIFT;
            SIZE_T bytes = (SIZE_T)P->Pitch * P->Height;
            RtlCopyMemory(dst, P->ScanVa, bytes);
            MwDcCleanInvalidate(dst, bytes);
            PPFN_NUMBER pfn = MmGetMdlPfnArray(P->Mdl) + P->MdlPage;
            ULONG pages = (ULONG)BYTES_TO_PAGES(bytes);
            if (pages > P->MdlPages)
                pages = P->MdlPages;
            (void)MkMmuMapPages(&A->Gpu, P->GpuVa, pfn, pages, (P->Flags & MW_ALLOC_NOEXEC) != 0);
            (void)MwFlushMmu(A, P->GpuVa, pages, FALSE);
        }
    }
    P->ScanIova = 0;
    P->ScanVa = NULL;
    P->ScanLastUse = 0;
    A->ScanSlot[slot] = NULL;
done:
    ScanUnlock(A);
}

void MwScanUnmap(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    ScanLeave(A, P, FALSE);
}

void MwScanEvict(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    ScanLeave(A, P, TRUE);
}

NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D)
{
    if (D->Mode != 3)
        return STATUS_NOT_SUPPORTED;
    D->Status = A->ScanReady ? (A->ScanOn != 0) | (A->ScanPaging ? 2u : 0u) |
                                      (A->ScanShowing ? 4u : 0u) : MAXULONG;
    D->Mmu0Status = MAXULONG;
    D->Mmu1Status = MAXULONG;
    D->Flips = A->ScanFlips;
    D->Maps = A->ScanMaps;
    D->ToFbs = A->ScanToFbs;
    D->Mismatch = A->ScanMismatch;
    D->NoSlot = A->ScanNoSlot;
    D->FbPa = A->Fb.PhysicAddress.LowPart;
    D->Faults = A->ScanFaults;
    D->FaultAddr = A->ScanFaultAddr;
    return STATUS_SUCCESS;
}

/* ---- display HPD / dual-head (single fixed internal panel) ---- */

void MwHpdBlackEvent(MW_ADAPTER *A, LONG Why)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Why);
}

BOOLEAN MwHpdFbEnter(MW_ADAPTER *A)
{
    /* GOP framebuffer stays mapped across adapter lifetime; return TRUE so
     * command.c's copy thread and SetVidPnSourceVisibility always update A->FbVa. */
    return A != NULL && A->FbVa != NULL;
}

void MwHpdFbLeave(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwHpdSettings(MW_ADAPTER *A)
{
    RtlZeroMemory(&A->Hdmi, sizeof(A->Hdmi));
    A->Hdmi.Dsi = TRUE;
    A->Hdmi.Children = 1;
}

NTSTATUS MwHpdReserve(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
    return STATUS_NOT_SUPPORTED;
}

void MwHpdStart(MW_ADAPTER *A)
{
    A->Hdmi.Dsi = TRUE;
    A->Hdmi.Children = 1;
    A->Hdmi.Expose = FALSE;
    A->Hdmi.Extend = FALSE;
}

void MwHpdStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

void MwHpdDisplayStop(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}

NTSTATUS MwHpdQueryChildRelations(MW_ADAPTER *A, PDXGK_CHILD_DESCRIPTOR C, ULONG Size)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(C);
    UNREFERENCED_PARAMETER(Size);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwHpdQueryChildStatus(MW_ADAPTER *A, PDXGK_CHILD_STATUS S)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(S);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwHpdQueryDeviceDescriptor(MW_ADAPTER *A, ULONG ChildUid, PDXGK_DEVICE_DESCRIPTOR D)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(ChildUid);
    UNREFERENCED_PARAMETER(D);
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

NTSTATUS MwHpdIsSupportedVidPn(MW_ADAPTER *A, DXGKARG_ISSUPPORTEDVIDPN *Arg)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwHpdEnumVidPnCofuncModality(MW_ADAPTER *A, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Arg)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwHpdCommitVidPn(MW_ADAPTER *A, const DXGKARG_COMMITVIDPN *Arg)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwHpdRecommendMonitorModes(MW_ADAPTER *A, const DXGKARG_RECOMMENDMONITORMODES *Arg)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS MwDualSetAddress(MW_ADAPTER *A, const DXGKARG_SETVIDPNSOURCEADDRESS *Arg)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_INVALID_PARAMETER;
}

NTSTATUS MwDualVisibility(MW_ADAPTER *A, BOOLEAN Visible)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(Visible);
    return STATUS_INVALID_PARAMETER;
}

ULONG MwDualSourceOfAlloc(MW_ADAPTER *A, const struct _MW_ALLOCATION *P)
{
    UNREFERENCED_PARAMETER(A);
    UNREFERENCED_PARAMETER(P);
    return 0;
}

void MwDualCopy(MW_ADAPTER *A)
{
    UNREFERENCED_PARAMETER(A);
}
