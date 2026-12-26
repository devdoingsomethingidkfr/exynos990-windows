// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos 8895 platform layer for maliwddm: provides the panel/HPD/scanout/
 * backlight/PCW/VDEC entry points expected by adapter.c, display.c, memory.c,
 * and command.c without touching RK3576 MMIO (VOP2, HDMI, DP, PWM, VDEC).
 *
 * The internal 1440x2960 panel uses the firmware mode and an emulated vsync.
 * ScanOut can map primary surfaces directly for the DPU; GOP remains the fallback.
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

/* ---- scan-out (r8s, Exynos 990): DECON_F window 5, IDMA channel 0, SysMMU_DPU0 ----
 * The S8 driver's zero-copy path, ported (2026-12-26). The panel is window 5 fed by IDMA
 * channel 0 at 0x19091000 reading the UEFI framebuffer 0xF1000000 (R8sProbe dputest: a base
 * address change latched in 7 ms). Channel 0 is SysMMU_DPU0's port L0 (sysmmu@19100000,
 * "L0, L5"); the SysMMU stitches Windows' scattered primary pages into one IOVA range the DMA
 * reads. Its registers are found at run time: SysMMU v7 (plain) or v8 with VCR ("VM" registers
 * at +0x8000: FLPT base 0x800C, invalidate 0x8010, CTRL_VM 0x8000), as exynos-iommu.c decides.
 * ScanOut = 1 in Device Parameters turns it on (S:\gpuv.cmd S); off by default. */
#define SCAN_DECON_PA        0x19050000u
#define SCAN_DMA_PA          0x19091000u
#define SCAN_MMU_PA          0x19100000u
#define SCAN_MMU_LEN         0x9000u
#define SCAN_SECTION         0x100000u
#define SCAN_ALIAS           0x10000000u
#define SCAN_GOP             0xF1000000u
#define SCAN_DIR_SIZE        0x4000u
#define SCAN_TABLE_SIZE      0x400u
#define DMA_ENABLE           0x000u
#define DMA_FORCE_LATCH     (1u << 4)
#define DMA_BASE             0x040u
#define DMA_SHADOW_BASE      0x840u
#define DECON_UPDATE         0x060u
#define DECON_TRIGGER        0x070u
#define DECON_UPDATE_WINDOW5 (0x80000000u | (1u << 5))
#define SMMU_CTRL            0x000u
#define SMMU_CFG             0x004u
#define SMMU_STATUS          0x008u
#define SMMU_PT              0x00cu
#define SMMU_FLUSH           0x010u
#define SMMU_VERSION         0x034u
#define SMMU_INT             0x060u
#define SMMU_CLEAR           0x064u
#define SMMU_FAULT_ADDRESS   0x070u
#define SMMU_ENABLE          5u
#define SMMU_BLOCK           7u
#define SMMU_CAPA0           0x030u
#define SMMU_CAPA1           0x038u
#define SMMU_CTRL_VM         0x8000u
#define SMMU_CFG_VM          0x8004u

/* Where this SysMMU keeps its page-table base and invalidate registers (v8 VCR: +0x8000). */
static ULONG ScanPtReg = SMMU_PT, ScanFlushReg = SMMU_FLUSH;
static BOOLEAN ScanVcr;
static ULONG ScanOriginalCtrlVm, ScanOriginalCfgVm;

static ULONG ScanRead(const UCHAR *Regs, ULONG Offset)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Regs + Offset));
}

static void ScanWrite(UCHAR *Regs, ULONG Offset, ULONG Value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Regs + Offset), Value);
}

/* A DIRQL caller never spins on code it may have interrupted. */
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

static BOOLEAN ScanSetBase(MW_ADAPTER *A, ULONG Address)
{
    /* As Jesvi-iOS's flipNow(): the base, then a shadow update of the global set and the
     * window; DECON takes it at the next TE (command mode), within a frame. No force-latch,
     * no trigger change (the S8 needed those; the 990 latched without them in dputest). */
    KeMemoryBarrier();
    ScanWrite(A->ScanDma, DMA_BASE, Address);
    ScanWrite(A->ScanDecon, DECON_UPDATE, ScanRead(A->ScanDecon, DECON_UPDATE) | DECON_UPDATE_WINDOW5);
    for (ULONG i = 0; i < 40; i++) {
        if (ScanRead(A->ScanDma, DMA_SHADOW_BASE) == Address)
            return TRUE;
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            LARGE_INTEGER ms;
            ms.QuadPart = -10000;
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        } else {
            KeStallExecutionProcessor(50);
        }
    }
    return ScanRead(A->ScanDma, DMA_SHADOW_BASE) == Address;
}

static void ScanRecordRetirement(MW_ADAPTER *A)
{
    if (A->ScanCurrentIova != 0) {
        ULONG slot = (A->ScanCurrentIova - SCAN_ALIAS) / A->ScanSlotBytes;
        A->ScanSlot[slot]->ScanLastUse = KeQueryInterruptTime();
    }
}

static void ScanShowGop(MW_ADAPTER *A)
{
    if (!A->ScanPaging)
        return;
    if (ScanSetBase(A, SCAN_GOP)) {
        ScanRecordRetirement(A);
        A->ScanShowing = FALSE;
        A->ScanCurrentIova = 0;
        A->ScanToFbs++;
    }
}

static BOOLEAN ScanBlockRequests(MW_ADAPTER *A)
{
    ScanWrite(A->ScanMmu, SMMU_CTRL, SMMU_BLOCK);
    for (ULONG i = 0; i < 120; i++) {
        if ((ScanRead(A->ScanMmu, SMMU_STATUS) & 1u) != 0)
            return TRUE;
        KeStallExecutionProcessor(5);
    }
    ScanWrite(A->ScanMmu, SMMU_CTRL, SMMU_ENABLE);
    return FALSE;
}

static void ScanReleaseResources(MW_ADAPTER *A)
{
    if (A->ScanTables != NULL) {
        MmFreeContiguousMemorySpecifyCache(A->ScanTables, A->ScanTablesTotal, MmNonCached);
        A->ScanTables = NULL;
    }
    if (A->ScanMmu != NULL) {
        MmUnmapIoSpace(A->ScanMmu, SCAN_MMU_LEN);
        A->ScanMmu = NULL;
    }
    if (A->ScanDma != NULL) {
        MmUnmapIoSpace(A->ScanDma, 0x1000);
        A->ScanDma = NULL;
    }
    if (A->ScanDecon != NULL) {
        MmUnmapIoSpace(A->ScanDecon, 0x1000);
        A->ScanDecon = NULL;
    }
}

static BOOLEAN ScanEnable(MW_ADAPTER *A)
{
    if (ScanRead(A->ScanMmu, SMMU_CTRL) != A->ScanOriginalCtrl ||
        ScanRead(A->ScanDma, DMA_SHADOW_BASE) != SCAN_GOP)
        return FALSE;
    ULONG pt = (ULONG)(A->ScanTablesPa.QuadPart >> PAGE_SHIFT);
    /* exynos-iommu-reg.h __sysmmu_enable_nocount: (block,) cfg, FLPT base, invalidate all, enable. */
    ScanWrite(A->ScanMmu, ScanPtReg, pt);
    ScanWrite(A->ScanMmu, ScanFlushReg, 1);
    ScanWrite(A->ScanMmu, SMMU_CLEAR, MAXULONG);
    ScanWrite(A->ScanMmu, SMMU_CTRL, SMMU_ENABLE);
    if (ScanVcr)
        ScanWrite(A->ScanMmu, SMMU_CTRL_VM, SMMU_ENABLE);
    if (ScanRead(A->ScanMmu, ScanPtReg) != pt) {
        if (ScanVcr)
            ScanWrite(A->ScanMmu, SMMU_CTRL_VM, ScanOriginalCtrlVm);
        ScanWrite(A->ScanMmu, SMMU_CTRL, A->ScanOriginalCtrl);
        ScanWrite(A->ScanMmu, ScanPtReg, A->ScanOriginalPt);
        return FALSE;
    }
    A->ScanPaging = TRUE;
    A->ScanBlocked = FALSE;
    A->ScanOn = 1;
    return TRUE;
}

void MwScanStart(MW_ADAPTER *A)
{
    A->ScanSetting = MwSetting(A, L"ScanOut", 0) != 0;
    ULONG state = 1;
    if (!A->ScanSetting || A->Fb.PhysicAddress.QuadPart != SCAN_GOP ||
        A->Fb.Width != 1080 || A->Fb.Height != 2400 || A->Fb.Pitch != 4320)
        goto done;
    state = 2;
    A->ScanDecon = ScanMapResource(A, SCAN_DECON_PA, 0x1000);
    A->ScanDma = ScanMapResource(A, SCAN_DMA_PA, 0x1000);
    A->ScanMmu = ScanMapResource(A, SCAN_MMU_PA, SCAN_MMU_LEN);
    if (A->ScanDecon == NULL || A->ScanDma == NULL || A->ScanMmu == NULL)
        goto fail;
    {
        ULONG capa0 = ScanRead(A->ScanMmu, SMMU_CAPA0), capa1 = 0;
        if ((capa0 >> 11) & 1)                      /* MMU_CAPA1_EXIST */
            capa1 = ScanRead(A->ScanMmu, SMMU_CAPA1);
        ScanVcr = ((capa1 >> 14) & 1) != 0;         /* MMU_CAPA1_VCR_ENABLED */
        ScanPtReg = ScanVcr ? 0x800Cu : SMMU_PT;
        ScanFlushReg = ScanVcr ? 0x8010u : SMMU_FLUSH;
        MwLog(A, L"ScanMmuVersion", ScanRead(A->ScanMmu, SMMU_VERSION));
        MwLog(A, L"ScanMmuCapa0", capa0);
        MwLog(A, L"ScanMmuCapa1", capa1);
        MwLog(A, L"ScanMmuCtrl", ScanRead(A->ScanMmu, SMMU_CTRL));
        MwLog(A, L"ScanMmuCfg", ScanRead(A->ScanMmu, SMMU_CFG));
        MwLog(A, L"ScanMmuPt", ScanRead(A->ScanMmu, ScanPtReg));
        if (ScanVcr) {
            ScanOriginalCtrlVm = ScanRead(A->ScanMmu, SMMU_CTRL_VM);
            ScanOriginalCfgVm = ScanRead(A->ScanMmu, SMMU_CFG_VM);
            MwLog(A, L"ScanMmuCtrlVm", ScanOriginalCtrlVm);
        }
        MwLog(A, L"ScanDmaBase", ScanRead(A->ScanDma, DMA_BASE));
        MwLog(A, L"ScanDmaSize", ScanRead(A->ScanDma, 0x010));
        MwLog(A, L"ScanPaths", ScanRead(A->ScanDecon, 0x214));
        MwLog(A, L"ScanChannels", ScanRead(A->ScanDecon, 0x218));
    }
    state = 3;
    /* The UEFI's layout as R8sProbe found it: window 5 on (DATA_PATH_CONTROL_0 bit 20) fed by
     * channel 0 (DATA_PATH_CONTROL_1 bits 22:20 = 0), 1080x2400 from 0xF1000000, and the
     * SysMMU in bypass (CTRL enable bit clear). */
    if (ScanRead(A->ScanDma, DMA_BASE) != SCAN_GOP ||
        ScanRead(A->ScanDma, DMA_SHADOW_BASE) != SCAN_GOP ||
        ScanRead(A->ScanDma, 0x010) != 0x09600438 ||
        (ScanRead(A->ScanDecon, 0x214) & 0x00333333u) != (1u << 20) ||
        (ScanRead(A->ScanDecon, 0x218) & 0x00700000u) != 0 ||
        (ScanRead(A->ScanMmu, SMMU_CTRL) & 1u) != 0 ||
        (ScanVcr && (ScanRead(A->ScanMmu, SMMU_CTRL_VM) & 1u) != 0))
        goto fail;

    A->ScanSlotBytes = (ULONG)((A->FbSize + SCAN_SECTION - 1) & ~(SCAN_SECTION - 1));
    A->ScanSlotCount = MW_SCAN_SLOTS;
    ULONG sections = (A->ScanSlotBytes / SCAN_SECTION) * A->ScanSlotCount;
    A->ScanTablesTotal = SCAN_DIR_SIZE * 2 + sections * SCAN_TABLE_SIZE;
    PHYSICAL_ADDRESS low = {0}, high, boundary = {0};
    high.QuadPart = MAXULONG;
    state = 4;
    A->ScanTables = MmAllocateContiguousMemorySpecifyCache(A->ScanTablesTotal, low, high, boundary, MmNonCached);
    if (A->ScanTables == NULL)
        goto fail;
    RtlZeroMemory(A->ScanTables, A->ScanTablesTotal);
    ULONG64 raw = MmGetPhysicalAddress(A->ScanTables).QuadPart;
    ULONG64 aligned = (raw + SCAN_DIR_SIZE - 1) & ~((ULONG64)SCAN_DIR_SIZE - 1);
    A->ScanTablesPa.QuadPart = aligned;
    A->ScanTablesUsed = (ULONG)(aligned - raw);
    ULONG *directory = (ULONG *)((PUCHAR)A->ScanTables + A->ScanTablesUsed);
    for (ULONG off = 0; off < 32 * SCAN_SECTION; off += SCAN_SECTION)
        directory[(SCAN_GOP + off) >> 20] = ((SCAN_GOP + off) >> 4) | 0x32u;
    for (ULONG i = 0; i < sections; i++)
        directory[(SCAN_ALIAS >> 20) + i] = (ULONG)((aligned + SCAN_DIR_SIZE + i * SCAN_TABLE_SIZE) >> 4) | 1u;
    KeMemoryBarrier();
    A->ScanOriginalCtrl = ScanRead(A->ScanMmu, SMMU_CTRL);
    A->ScanOriginalCfg = ScanRead(A->ScanMmu, SMMU_CFG);
    A->ScanOriginalPt = ScanRead(A->ScanMmu, ScanPtReg);
    A->ScanOriginalTrigger = ScanRead(A->ScanDecon, DECON_TRIGGER);
    state = 5;
    if (!ScanEnable(A))
        goto fail;
    A->ScanReady = TRUE;
    state = 0;
    goto done;
fail:
    ScanReleaseResources(A);
done:
    MwLog(A, L"ScanOut", A->ScanReady);
    MwLog(A, L"ScanInitStatus", state);
}

static BOOLEAN ScanDisable(MW_ADAPTER *A)
{
    A->ScanOn = 0;
    if (!A->ScanPaging)
        return TRUE;
    if (!A->ScanBlocked)
        A->ScanBlocked = ScanBlockRequests(A);
    ScanShowGop(A);
    if (A->ScanCurrentIova != 0 || ScanRead(A->ScanDma, DMA_SHADOW_BASE) != SCAN_GOP)
        return FALSE;
    if (ScanVcr)
        ScanWrite(A->ScanMmu, SMMU_CTRL_VM, ScanOriginalCtrlVm);
    ScanWrite(A->ScanMmu, SMMU_CTRL, A->ScanOriginalCtrl);
    ScanWrite(A->ScanMmu, SMMU_CFG, A->ScanOriginalCfg);
    ScanWrite(A->ScanMmu, ScanPtReg, A->ScanOriginalPt);
    ScanWrite(A->ScanMmu, ScanFlushReg, 1);
    ScanWrite(A->ScanMmu, SMMU_CLEAR, MAXULONG);
    A->ScanPaging = FALSE;
    A->ScanBlocked = FALSE;
    return TRUE;
}

void MwScanStop(MW_ADAPTER *A)
{
    ScanLock(A);
    A->ScanReady = FALSE;
    if (ScanDisable(A))
        ScanReleaseResources(A);
    ScanUnlock(A);
}

void MwScanToFb(MW_ADAPTER *A)
{
    if (!ScanTryLock(A))
        return;
    BOOLEAN shown = A->ScanShowing;
    if (shown)
        ScanShowGop(A);
    else if (A->ScanReady && A->ScanPaging) {
        // The CPU updated GOP. Request a fresh panel frame in command mode.
        ScanWrite(A->ScanDecon, DECON_UPDATE, DECON_UPDATE_WINDOW5);
    }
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

static BOOLEAN ScanCheckFault(MW_ADAPTER *A)
{
    if (!A->ScanPaging || A->ScanBlocked)
        return FALSE;
    ULONG fault = ScanRead(A->ScanMmu, SMMU_INT);
    if (fault == 0)
        return FALSE;
    A->ScanFaultAddr = ScanRead(A->ScanMmu, SMMU_FAULT_ADDRESS);
    A->ScanFaults++;
    A->ScanAutoOff++;
    A->ScanOn = 0;
    ScanShowGop(A);
    ScanWrite(A->ScanMmu, SMMU_CLEAR, fault);
    return TRUE;
}

void MwScanCheck(MW_ADAPTER *A)
{
    if (!A->ScanReady || !ScanTryLock(A))
        return;
    ScanCheckFault(A);
    ScanUnlock(A);
}

void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    if (!A->ScanReady)
        return;
    ScanLock(A);
    if (!On) {
        A->ScanResume = A->ScanOn != 0;
        (void)ScanDisable(A);
    } else if (A->ScanResume && !A->ScanPaging) {
        A->ScanResume = FALSE;
        (void)ScanEnable(A);
    }
    ScanUnlock(A);
}

ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    ULONG status = MAXULONG;
    if (FaultAddr != NULL)
        *FaultAddr = 0;
    if (Which != 0 || !ScanTryLock(A))
        return status;
    if (A->ScanReady) {
        status = ScanRead(A->ScanMmu, SMMU_STATUS);
        if (FaultAddr != NULL)
            *FaultAddr = A->ScanFaultAddr;
    }
    ScanUnlock(A);
    return status;
}

BOOLEAN MwScanFlip(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    if (!A->ScanReady || !ScanTryLock(A))
        return FALSE;
    BOOLEAN shown = FALSE;
    if (A->SourceVisible && MwScanWhy(A, P) == 0 && !ScanCheckFault(A)) {
        ULONG address = P->ScanIova;
        if (address != A->ScanCurrentIova)
            ScanRecordRetirement(A);
        A->ScanCurrentIova = address;
        shown = ScanSetBase(A, address);
        A->ScanShowing = TRUE;
        P->ScanLastUse = KeQueryInterruptTime();
        if (shown) {
            A->ScanFlips++;
        } else {
            A->ScanOn = 0;
            A->ScanAutoOff++;
            ScanShowGop(A);
        }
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

static ULONG *ScanSlotPtes(MW_ADAPTER *A, ULONG Slot)
{
    SIZE_T offset = A->ScanTablesUsed + SCAN_DIR_SIZE + ((SIZE_T)Slot * A->ScanSlotBytes / SCAN_SECTION) * SCAN_TABLE_SIZE;
    return (ULONG *)((PUCHAR)A->ScanTables + offset);
}

void MwScanMap(MW_ADAPTER *A, struct _MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    if (!A->ScanReady || (P->Flags & MW_ALLOC_PRIMARY) == 0)
        return;
    if (P->Width != A->Fb.Width || P->Height != A->Fb.Height ||
        P->Pitch != A->Fb.Pitch || Pages < BYTES_TO_PAGES(A->FbSize) ||
        (P->Format != D3DDDIFMT_A8R8G8B8 && P->Format != D3DDDIFMT_X8R8G8B8) ||
        MmGetMdlByteOffset(P->Mdl) != 0) {
        A->ScanLastW = P->Width;
        A->ScanLastH = P->Height;
        A->ScanLastPitch = P->Pitch;
        A->ScanMismatch++;
        return;
    }
    Pages = BYTES_TO_PAGES(A->FbSize);
    for (ULONG i = 0; i < Pages; i++) {
        if (Pfn[i] == 0 || Pfn[i] >= (1u << 24)) {
            A->ScanMismatch++;
            return;
        }
    }

    ScanLock(A);
    if (!A->ScanReady || P->ScanIova != 0)
        goto done;
    ULONG slot;
    for (slot = 0; slot < A->ScanSlotCount && A->ScanSlot[slot] != NULL; slot++) {}
    if (slot == A->ScanSlotCount) {
        A->ScanNoSlot++;
        goto done;
    }
    ULONG *ptes = ScanSlotPtes(A, slot);
    for (ULONG i = 0; i < Pages; i++)
        ptes[i] = ((ULONG)Pfn[i] << 8) | 0x0Eu;
    KeMemoryBarrier();
    if (A->ScanPaging)
        ScanWrite(A->ScanMmu, ScanFlushReg, 1);
    A->ScanSlot[slot] = P;
    P->ScanLastUse = 0;
    P->ScanIova = SCAN_ALIAS + slot * A->ScanSlotBytes;
    A->ScanMaps++;
done:
    ScanUnlock(A);
}

void MwScanUnmap(MW_ADAPTER *A, struct _MW_ALLOCATION *P)
{
    if (P->ScanIova == 0)
        return;
    ScanLock(A);
    ULONG iova = P->ScanIova;
    if (iova == 0)
        goto done;
    ULONG slot = (iova - SCAN_ALIAS) / A->ScanSlotBytes;
    BOOLEAN recent = P->ScanLastUse != 0 && KeQueryInterruptTime() - P->ScanLastUse < 500000;
    BOOLEAN resume = FALSE;
    if (A->ScanReady && A->ScanPaging && !A->ScanBlocked && (recent || A->ScanCurrentIova == iova)) {
        A->ScanBlocked = ScanBlockRequests(A);
        resume = A->ScanBlocked;
        ScanShowGop(A);
        if (!A->ScanBlocked) {
            // Let any previous bus reads complete after returning to GOP.
            LARGE_INTEGER drain;
            drain.QuadPart = -500000;
            KeDelayExecutionThread(KernelMode, FALSE, &drain);
            A->ScanOn = 0;
            A->ScanAutoOff++;
        }
    }
    if (A->ScanCurrentIova == iova) {
        BOOLEAN gopActive = ScanRead(A->ScanDma, DMA_SHADOW_BASE) == A->Fb.PhysicAddress.LowPart;
        A->ScanShowing = FALSE;
        A->ScanCurrentIova = 0;
        // Keep translation blocked only if the DMA latch did not return to GOP.
        if (!gopActive) {
            A->ScanOn = 0;
            A->ScanAutoOff++;
            resume = FALSE;
        }
    }
    P->ScanIova = 0;
    P->ScanLastUse = 0;
    A->ScanSlot[slot] = NULL;
    if (A->ScanTables != NULL)
        RtlZeroMemory(ScanSlotPtes(A, slot), A->ScanSlotBytes / PAGE_SIZE * sizeof(ULONG));
    KeMemoryBarrier();
    if (A->ScanPaging)
        ScanWrite(A->ScanMmu, ScanFlushReg, 1);
    if (resume) {
        ScanWrite(A->ScanMmu, SMMU_CTRL, SMMU_ENABLE);
        A->ScanBlocked = FALSE;
    }
done:
    ScanUnlock(A);
}

NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D)
{
    if (D->Mode != 3)
        return STATUS_NOT_SUPPORTED;
    D->Status = A->ScanReady ? (A->ScanOn != 0) | (A->ScanPaging ? 2u : 0u) |
                                      (A->ScanShowing ? 4u : 0u) : MAXULONG;
    D->Mmu0Status = MwScanMmuStatus(A, 0, NULL);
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
