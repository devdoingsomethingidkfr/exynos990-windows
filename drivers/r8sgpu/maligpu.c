// SPDX-License-Identifier: GPL-2.0
/*
 * Mali-G71 register access, power-up and job management for Exynos 8895.
 * Derived from the Mali-G52 implementation in drivers/malikm/gpu.c.
 */
#include "maligpu.h"

/* Poll (reg & mask) == want, 10 us apart, for up to Us microseconds. */
static BOOLEAN Poll(MK_GPU *Gpu, ULONG Off, ULONG Mask, ULONG Want, ULONG Us)
{
    for (ULONG i = 0; i <= Us / 10; i++) {
        if ((MK_RD(Gpu, Off) & Mask) == Want)
            return TRUE;
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

/* ---- power-up ---- */

enum { STEP_PMU = 1, STEP_ID, STEP_RESET, STEP_POWER, STEP_MMU, STEP_READY };

/* The firmware powers G3D via PMU/ACPM. A GPU access while EMBEDDED_G3D is
 * off is an SError/hang, so check EMBEDDED_G3D_STATUS before touching regs. */
static BOOLEAN PmuSaysGpuIsOn(const MK_GPU *Gpu)
{
    ULONG status;

    if (Gpu->Pmu == NULL)
        return FALSE;
    status = READ_REGISTER_ULONG((PULONG)((PUCHAR)Gpu->Pmu + EXYNOS_PMU_EMB_G3D_STATUS));
    return (status & EXYNOS_PMU_G3D_MASK) == EXYNOS_PMU_G3D_MASK;
}

static void ReadFeatures(MK_GPU *Gpu)
{
    GPU_FEATURES *f = &Gpu->F;
    ULONG id = MK_RD(Gpu, GPU_ID);

    f->Id = id >> 16;
    f->Revision = id & 0xffff;
    f->L2Features = MK_RD(Gpu, GPU_L2_FEATURES);
    f->CoreFeatures = MK_RD(Gpu, GPU_CORE_FEATURES);
    f->TilerFeatures = MK_RD(Gpu, GPU_TILER_FEATURES);
    f->MemFeatures = MK_RD(Gpu, GPU_MEM_FEATURES);
    f->MmuFeatures = MK_RD(Gpu, GPU_MMU_FEATURES);
    f->ThreadFeatures = MK_RD(Gpu, GPU_THREAD_FEATURES);
    f->MaxThreads = MK_RD(Gpu, GPU_THREAD_MAX_THREADS);
    f->MaxWorkgroupSize = MK_RD(Gpu, GPU_THREAD_MAX_WORKGROUP_SIZE);
    f->MaxBarrierSize = MK_RD(Gpu, GPU_THREAD_MAX_BARRIER_SIZE);
    f->CoherencyFeatures = MK_RD(Gpu, GPU_COHERENCY_FEATURES);   /* G52 has COHERENCY_REG */
    f->AfbcFeatures = MK_RD(Gpu, GPU_AFBC_FEATURES);
    for (ULONG i = 0; i < 4; i++)
        f->TextureFeatures[i] = MK_RD(Gpu, GPU_TEXTURE_FEATURES(i));
    f->AsPresent = MK_RD(Gpu, GPU_AS_PRESENT);
    f->JsPresent = MK_RD(Gpu, GPU_JS_PRESENT);
    for (ULONG i = 0; i < 16; i++)
        if (f->JsPresent & (1u << i))
            f->JsFeatures[i] = MK_RD(Gpu, GPU_JS_FEATURES(i));
    f->ShaderPresent = MK_RD(Gpu, GPU_SHADER_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_SHADER_PRESENT_HI) << 32);
    f->TilerPresent = MK_RD(Gpu, GPU_TILER_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_TILER_PRESENT_HI) << 32);
    f->L2Present = MK_RD(Gpu, GPU_L2_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_L2_PRESENT_HI) << 32);
    f->StackPresent = MK_RD(Gpu, GPU_STACK_PRESENT_LO) | ((ULONG64)MK_RD(Gpu, GPU_STACK_PRESENT_HI) << 32);
    f->ThreadTlsAlloc = MK_RD(Gpu, GPU_THREAD_TLS_ALLOC);
    f->NrCoreGroups = 0;
    for (ULONG64 m = f->L2Present; m != 0; m &= m - 1)
        f->NrCoreGroups++;
}

MK_R8S_OPTS g_MkOpt = { 0, 0, 1, 7, 1, GPU_COHERENCY_NONE, 0, 1, 0 };
ULONG64 g_MkPtePage = 0xF47ULL, g_MkPteXn = 3ULL << 53;

void MkR8sConfigure(void)
{
    ULONG64 attr = g_MkOpt.Cached ? 1 : 0;
    if (g_MkOpt.Mmu == 1) {
        /* Mali LPAE: block 1 | ATTRINDX | read 0x40 | write 0x80 | shareability 9:8. */
        ULONG64 sh = g_MkOpt.Share == 0 ? 0x300 : g_MkOpt.Share == 1 ? 0x200 : 0;
        g_MkPtePage = 0x1 | (attr << 2) | 0x40 | 0x80 | sh;
        g_MkPteXn = 1ULL << 54;
    } else {
        ULONG64 sh = g_MkOpt.Share == 0 ? 0x300 : g_MkOpt.Share == 1 ? 0x200 : 0;
        g_MkPtePage = 0x3 | (attr << 2) | 0x40 | sh | 0x400 | 0x800;
        g_MkPteXn = 3ULL << 53;
    }
}

ULONG64 MkPteReadOnly(ULONG64 Pte)
{
    return g_MkOpt.Mmu == 1 ? (Pte & ~0x80ULL) : (Pte | (1ULL << 7));
}

static ULONG64 CoreMask(const MK_GPU *Gpu)
{
    ULONG64 m = Gpu->F.ShaderPresent;
    if (g_MkOpt.Cores != 0 && (m & g_MkOpt.Cores) != 0)
        m &= g_MkOpt.Cores;
    return m;
}

static BOOLEAN SoftReset(MK_GPU *Gpu)
{
    if (g_MkOpt.Reset == 0) {
        MK_WR(Gpu, GPU_INT_CLEAR, 0xffffffff);
        MK_WR(Gpu, GPU_INT_MASK, GPU_IRQ_FAULT | GPU_IRQ_MULTIPLE_FAULT);
        return TRUE;
    }
    /* Let an L2 power transition settle before resetting (was TMIX_8463 on the G71). */
    for (ULONG retry = 0; retry < 1000; retry++) {
        if ((MK_RD(Gpu, L2_PWRTRANS_LO) | MK_RD(Gpu, L2_PWRTRANS_HI)) == 0)
            break;
        KeStallExecutionProcessor(1);
    }

    MK_WR(Gpu, GPU_INT_MASK, 0);
    MK_WR(Gpu, GPU_INT_CLEAR, GPU_IRQ_RESET_COMPLETED);
    MK_WR(Gpu, GPU_CMD, g_MkOpt.Reset == 2 ? GPU_CMD_HARD_RESET : GPU_CMD_SOFT_RESET);
    if (!Poll(Gpu, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 10000)) {
        MK_WR(Gpu, GPU_CMD, GPU_CMD_HARD_RESET);
        if (!Poll(Gpu, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 10000))
            return FALSE;
    }
    MK_WR(Gpu, GPU_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, GPU_INT_MASK, GPU_IRQ_FAULT | GPU_IRQ_MULTIPLE_FAULT);
    return TRUE;
}

static BOOLEAN GpuPowerOn(MK_GPU *Gpu)
{
    GPU_FEATURES *f = &Gpu->F;

    MK_LOG(Gpu, L"CoherencyEnableBefore", MK_RD(Gpu, GPU_COHERENCY_ENABLE));
    MK_LOG(Gpu, L"ShaderConfigBefore", MK_RD(Gpu, GPU_SHADER_CONFIG));
    MK_LOG(Gpu, L"TilerConfigBefore", MK_RD(Gpu, GPU_TILER_CONFIG));
    MK_LOG(Gpu, L"L2MmuConfigBefore", MK_RD(Gpu, GPU_L2_MMU_CONFIG));
    MK_LOG(Gpu, L"JmConfigBefore", MK_RD(Gpu, GPU_JM_CONFIG));

    /* Exynos 990 mali@18500000 is not coherent (no dma-coherent in the DT): COHERENCY_NONE = 31. */
    MK_WR(Gpu, GPU_COHERENCY_ENABLE, g_MkOpt.Coherency);

    /* Mali-G77 (tTRx) quirks, as kbase r38p1 applies them for every revision. */
    if (g_MkOpt.Quirks & 1)
        MK_WR(Gpu, GPU_SHADER_CONFIG, MK_RD(Gpu, GPU_SHADER_CONFIG) | SC_VAR_ALGORITHM);
    if (g_MkOpt.Quirks & 2)
        MK_WR(Gpu, GPU_JM_CONFIG, (MK_RD(Gpu, GPU_JM_CONFIG) & ~(0x3Fu << 16)) | JM_IDVS_GROUP_SIZE);
    if (g_MkOpt.Quirks & 4)
        MK_WR(Gpu, GPU_L2_MMU_CONFIG, MK_RD(Gpu, GPU_L2_MMU_CONFIG) & ~L2_MMU_TTRX_AID_MASK);
    MK_LOG(Gpu, L"CoherencyEnableAfter", MK_RD(Gpu, GPU_COHERENCY_ENABLE));
    MK_LOG(Gpu, L"ShaderConfigAfter", MK_RD(Gpu, GPU_SHADER_CONFIG));
    MK_LOG(Gpu, L"JmConfigAfter", MK_RD(Gpu, GPU_JM_CONFIG));
    MK_LOG(Gpu, L"L2MmuConfigAfter", MK_RD(Gpu, GPU_L2_MMU_CONFIG));

    MK_WR(Gpu, L2_PWRON_LO, (ULONG)f->L2Present);
    if (!Poll(Gpu, L2_READY_LO, 0xffffffff, (ULONG)f->L2Present, 20000)) {
        MK_LOG(Gpu, L"FailL2Ready", MK_RD(Gpu, L2_READY_LO));
        return FALSE;
    }
    MK_WR(Gpu, SHADER_PWRON_LO, (ULONG)CoreMask(Gpu));
    if (!Poll(Gpu, SHADER_READY_LO, 0xffffffff, (ULONG)CoreMask(Gpu), 20000)) {
        MK_LOG(Gpu, L"FailShaderReady", MK_RD(Gpu, SHADER_READY_LO));
        return FALSE;
    }
    MK_WR(Gpu, TILER_PWRON_LO, (ULONG)f->TilerPresent);
    return Poll(Gpu, TILER_READY_LO, 0xffffffff, (ULONG)f->TilerPresent, 1000);
}

static BOOLEAN AsWaitReady(MK_GPU *Gpu)
{
    return Poll(Gpu, AS0 + AS_STATUS, AS_STATUS_ACTIVE, 0, 10000);
}

static BOOLEAN AsEnable(MK_GPU *Gpu)
{
    if (!AsWaitReady(Gpu))
        return FALSE;

    MK_WR(Gpu, MMU_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, MMU_INT_MASK, 0xffffffff);
    /* AArch64 4 KB tables (Valhall has no legacy Mali LPAE mode): TTBR = the L0 table. */
    /* Legacy (R8sMmu 1): Mali LPAE, TRANSTAB | 7 (table, read-inner), TRANSCFG 0. */
    {
        BOOLEAN legacy = g_MkOpt.Mmu == 1;
        ULONG64 tt = legacy ? (Gpu->L0Pa | 0x7) : Gpu->L0Pa;
        ULONG64 ma = g_MkOpt.Memattr ? g_MkOpt.Memattr : legacy ? MK_MEMATTR_LEGACY : MK_MEMATTR_AARCH64;
        ULONG64 tc = legacy ? 0 : MK_TRANSCFG_AARCH64;
        MK_WR(Gpu, AS0 + AS_TRANSTAB_LO, (ULONG)tt);
        MK_WR(Gpu, AS0 + AS_TRANSTAB_HI, (ULONG)(tt >> 32));
        MK_WR(Gpu, AS0 + AS_MEMATTR_LO, (ULONG)ma);
        MK_WR(Gpu, AS0 + AS_MEMATTR_HI, (ULONG)(ma >> 32));
        MK_WR(Gpu, AS0 + AS_TRANSCFG_LO, (ULONG)tc);
        MK_WR(Gpu, AS0 + AS_TRANSCFG_HI, (ULONG)(tc >> 32));
        MK_LOG(Gpu, L"MmuFormat", g_MkOpt.Mmu);
        MK_LOG(Gpu, L"PtePageLo", (ULONG)g_MkPtePage);
    }
    MK_WR(Gpu, AS0 + AS_COMMAND, AS_COMMAND_UPDATE);
    return AsWaitReady(Gpu);
}

BOOLEAN MkGpuBringup(MK_GPU *Gpu)
{
    if (!PmuSaysGpuIsOn(Gpu))
        return FALSE;
    if (!SoftReset(Gpu))
        return FALSE;
    if (!GpuPowerOn(Gpu))
        return FALSE;
    if (!AsEnable(Gpu))
        return FALSE;
    MK_WR(Gpu, JOB_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, JOB_INT_MASK, 0x00070007);   /* done and error, slots 0-2 */
    return TRUE;
}

NTSTATUS MkGpuInit(MK_GPU *Gpu)
{
    MK_LOG(Gpu, L"Step", STEP_PMU);
    if (!PmuSaysGpuIsOn(Gpu))
        return STATUS_DEVICE_NOT_READY;

    MK_LOG(Gpu, L"Step", STEP_ID);
    MK_LOG(Gpu, L"GpuId", MK_RD(Gpu, GPU_ID));
    if ((MK_RD(Gpu, GPU_ID) >> 16) != R8S_MALI_G77_MODEL)
        return STATUS_DEVICE_CONFIGURATION_ERROR;

    MK_LOG(Gpu, L"Step", STEP_RESET);
    if (!SoftReset(Gpu))
        return STATUS_DEVICE_NOT_READY;
    ReadFeatures(Gpu);
    MK_LOG(Gpu, L"ShaderPresent", (ULONG)Gpu->F.ShaderPresent);
    MK_LOG(Gpu, L"MmuFeatures", Gpu->F.MmuFeatures);

    MK_LOG(Gpu, L"Step", STEP_POWER);
    if (!GpuPowerOn(Gpu))
        return STATUS_DEVICE_NOT_READY;

    MK_LOG(Gpu, L"Step", STEP_MMU);
    if (!AsEnable(Gpu))
        return STATUS_IO_TIMEOUT;
    MK_WR(Gpu, JOB_INT_CLEAR, 0xffffffff);
    MK_WR(Gpu, JOB_INT_MASK, 0x00070007);

    Gpu->Ready = TRUE;
    MK_LOG(Gpu, L"Step", STEP_READY);
    return STATUS_SUCCESS;
}

void MkGpuStop(MK_GPU *Gpu)
{
    if (!Gpu->Ready)
        return;
    MK_WR(Gpu, JOB_INT_MASK, 0);
    MK_WR(Gpu, MMU_INT_MASK, 0);
    MK_WR(Gpu, GPU_INT_MASK, 0);
    Gpu->Ready = FALSE;
}

/* ---- page tables ---- */

static PULONG64 AllocTable(PULONG64 Pa)
{
    PHYSICAL_ADDRESS low, high, skip;
    PVOID p;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFFFULL;        /* the GPU sees 40 bits */
    skip.QuadPart = 0;
    /* Uncached, so the GPU's walker sees every write without maintenance. */
    p = MmAllocateContiguousMemorySpecifyCache(PAGE_SIZE, low, high, skip, MmNonCached);
    if (p == NULL)
        return NULL;
    RtlZeroMemory(p, PAGE_SIZE);
    *Pa = (ULONG64)MmGetPhysicalAddress(p).QuadPart;
    return (PULONG64)p;
}

static void FreeTable(PULONG64 T)
{
    if (T != NULL)
        MmFreeContiguousMemorySpecifyCache(T, PAGE_SIZE, MmNonCached);
}

NTSTATUS MkMmuInit(MK_GPU *Gpu)
{
    ULONG64 l1pa;
    SIZE_T bytes = ((SIZE_T)MK_VA_PAGES + 31) / 32 * 4;

    Gpu->L0 = AllocTable(&Gpu->L0Pa);
    Gpu->L1 = AllocTable(&l1pa);
    Gpu->VaBits = (PULONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, 'kmlM');
    if (Gpu->L0 == NULL || Gpu->L1 == NULL || Gpu->VaBits == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    Gpu->L0[0] = l1pa | MK_PTE_TABLE;
    RtlInitializeBitMap(&Gpu->VaMap, Gpu->VaBits, MK_VA_PAGES);
    RtlClearAllBits(&Gpu->VaMap);
    return STATUS_SUCCESS;
}

void MkMmuFree(MK_GPU *Gpu)
{
    for (ULONG g = 0; g < 4; g++) {
        for (ULONG i = 0; i < 512; i++) {
            FreeTable(Gpu->L3[g][i]);
            Gpu->L3[g][i] = NULL;
        }
        FreeTable(Gpu->L2[g]);
        Gpu->L2[g] = NULL;
    }
    FreeTable(Gpu->L1);
    FreeTable(Gpu->L0);
    Gpu->L1 = Gpu->L0 = NULL;
    if (Gpu->VaBits != NULL)
        ExFreePoolWithTag(Gpu->VaBits, 'kmlM');
    Gpu->VaBits = NULL;
}

/* The L3 table covering Va, created on first use. */
static PULONG64 L3For(MK_GPU *Gpu, ULONG64 Va)
{
    ULONG g = (ULONG)(Va >> 30) & 3, m = (ULONG)(Va >> 21) & 511;
    ULONG64 pa;

    if (Gpu->L2[g] == NULL) {
        Gpu->L2[g] = AllocTable(&pa);
        if (Gpu->L2[g] == NULL)
            return NULL;
        Gpu->L1[g] = pa | MK_PTE_TABLE;
    }
    if (Gpu->L3[g][m] == NULL) {
        Gpu->L3[g][m] = AllocTable(&pa);
        if (Gpu->L3[g][m] == NULL)
            return NULL;
        Gpu->L2[g][m] = pa | MK_PTE_TABLE;
    }
    return Gpu->L3[g][m];
}

static ULONG Fls64(ULONG64 X)
{
    ULONG idx;
    return _BitScanReverse64(&idx, X) ? idx + 1 : 0;
}

/* panfrost_mmu.c: a naturally aligned power-of-two range, with the
 * low bits encoding log2(size) - 1. */
ULONG64 MkMmuFlushRegion(ULONG64 Va, ULONG Pages)
{
    ULONG64 end = Va + ((ULONG64)Pages << PAGE_SHIFT) - 1;
    ULONG width = Fls64(Va ^ end);
    if (width < 15)
        width = 15;                         /* AS_LOCK_REGION_MIN_SIZE: 32 KB */
    return (Va & ~((1ULL << width) - 1)) | (width - 1);
}

/* At the interrupt level with the reset path excluded. Never spin with
 * interrupts masked: the caller returns here once the prior command idles. */
BOOLEAN MkMmuFlushStep(MK_GPU *Gpu, ULONG64 Region, ULONG Command, ULONG *Phase)
{
    if (MK_RD(Gpu, AS0 + AS_STATUS) & AS_STATUS_ACTIVE)
        return FALSE;
    if (*Phase == 0) {
        MK_WR(Gpu, AS0 + AS_LOCKADDR_LO, (ULONG)Region);
        MK_WR(Gpu, AS0 + AS_LOCKADDR_HI, (ULONG)(Region >> 32));
        MK_WR(Gpu, AS0 + AS_COMMAND, AS_COMMAND_LOCK);
        *Phase = 1;
    }
    if (*Phase == 1) {
        if (MK_RD(Gpu, AS0 + AS_STATUS) & AS_STATUS_ACTIVE)
            return FALSE;
        MK_WR(Gpu, AS0 + AS_COMMAND, Command);
        *Phase = 2;
    }
    return (MK_RD(Gpu, AS0 + AS_STATUS) & AS_STATUS_ACTIVE) == 0;
}

BOOLEAN MkVaAlloc(MK_GPU *Gpu, ULONG Pages, BOOLEAN Exec, ULONG64 *Va)
{
    ULONG hint = 0, idx;

    if (Exec && (ULONG64)Pages * PAGE_SIZE > MK_EXEC_WINDOW)
        return FALSE;
    for (ULONG tries = 0; tries < 512; tries++) {
        idx = RtlFindClearBits(&Gpu->VaMap, Pages, hint);
        if (idx == 0xFFFFFFFF)
            return FALSE;
        ULONG64 start = MK_VA_START + ((ULONG64)idx << PAGE_SHIFT);
        ULONG64 last = start + ((ULONG64)Pages << PAGE_SHIFT) - 1;
        if (!Exec || (start / MK_EXEC_WINDOW) == (last / MK_EXEC_WINDOW)) {
            RtlSetBits(&Gpu->VaMap, idx, Pages);
            *Va = start;
            return TRUE;
        }
        hint = (ULONG)(((last & ~(MK_EXEC_WINDOW - 1)) - MK_VA_START) >> PAGE_SHIFT);
    }
    return FALSE;
}

void MkVaFree(MK_GPU *Gpu, ULONG64 Va, ULONG Pages)
{
    RtlClearBits(&Gpu->VaMap, (ULONG)((Va - MK_VA_START) >> PAGE_SHIFT), Pages);
}

NTSTATUS MkMmuMapPages(MK_GPU *Gpu, ULONG64 Va, const PFN_NUMBER *Pfn, ULONG Pages, BOOLEAN NoExec)
{
    ULONG64 attr = MK_PTE_PAGE | (NoExec ? MK_PTE_XN : 0);

    for (ULONG i = 0; i < Pages; i++) {
        ULONG64 va = Va + ((ULONG64)i << PAGE_SHIFT);
        PULONG64 l3 = L3For(Gpu, va);
        if (l3 == NULL) {
            /* Undo what was written; the tables themselves stay. */
            for (ULONG j = 0; j < i; j++) {
                ULONG64 v = Va + ((ULONG64)j << PAGE_SHIFT);
                L3For(Gpu, v)[(v >> 12) & 511] = 0;
            }
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        l3[(va >> 12) & 511] = ((ULONG64)Pfn[i] << PAGE_SHIFT) | attr;
    }
    MkStoreBarrier();
    return STATUS_SUCCESS;
}

void MkMmuUnmapPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages)
{
    for (ULONG i = 0; i < Pages; i++) {
        ULONG64 va = Va + ((ULONG64)i << PAGE_SHIFT);
        PULONG64 l3 = Gpu->L3[(va >> 30) & 3][(va >> 21) & 511];
        if (l3 != NULL)
            l3[(va >> 12) & 511] = 0;
    }
    MkStoreBarrier();
}

/* ---- jobs ---- */

void MkJobStart(MK_GPU *Gpu, ULONG Slot, ULONG64 Jc, BOOLEAN ChainFlag)
{
    ULONG cfg = 0 /* AS0 */ | JS_CONFIG_THREAD_PRI(8) |
                (g_MkOpt.JsFlush ? (JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE | JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE) : 0) |
                (ChainFlag ? JS_CONFIG_JOB_CHAIN_FLAG : 0);

    MK_WR(Gpu, JS_SLOT(Slot) + JS_HEAD_NEXT_LO, (ULONG)Jc);
    MK_WR(Gpu, JS_SLOT(Slot) + JS_HEAD_NEXT_HI, (ULONG)(Jc >> 32));
    MK_WR(Gpu, JS_SLOT(Slot) + JS_AFFINITY_NEXT_LO, (ULONG)CoreMask(Gpu));
    MK_WR(Gpu, JS_SLOT(Slot) + JS_AFFINITY_NEXT_HI, (ULONG)(CoreMask(Gpu) >> 32));
    MK_WR(Gpu, JS_SLOT(Slot) + JS_CONFIG_NEXT, cfg);
    MkStoreBarrier();
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND_NEXT, JS_COMMAND_START);
}

/* What the ISR saw plus what the raw register says now, so a misrouted
 * interrupt only costs latency. The raw bits are acknowledged. */
ULONG MkJobTakeStatus(MK_GPU *Gpu, ULONG Slot)
{
    ULONG mine = (1u << Slot) | (1u << (16 + Slot));
    ULONG bits = (ULONG)InterlockedAnd(&Gpu->JobIrqStatus, ~(LONG)mine) & mine;
    ULONG raw = MK_RD(Gpu, JOB_INT_RAWSTAT) & mine;

    if (raw != 0)
        MK_WR(Gpu, JOB_INT_CLEAR, raw);
    return bits | raw;
}

ULONG MkJobRawStat(MK_GPU *Gpu)
{
    return MK_RD(Gpu, JOB_INT_RAWSTAT);
}

ULONG MkJobSlotStatus(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_STATUS);
}

void MkJobHardStop(MK_GPU *Gpu, ULONG Slot)
{
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND, JS_COMMAND_HARD_STOP);
}

void MkJobSoftStop(MK_GPU *Gpu, ULONG Slot, BOOLEAN ChainFlag)
{
    MK_WR(Gpu, JS_SLOT(Slot) + JS_COMMAND, ChainFlag ? JS_COMMAND_SOFT_STOP_1 : JS_COMMAND_SOFT_STOP_0);
}

ULONG64 MkJobHead(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_HEAD_LO) | ((ULONG64)MK_RD(Gpu, JS_SLOT(Slot) + JS_HEAD_HI) << 32);
}

ULONG64 MkJobTail(MK_GPU *Gpu, ULONG Slot)
{
    return MK_RD(Gpu, JS_SLOT(Slot) + JS_TAIL_LO) | ((ULONG64)MK_RD(Gpu, JS_SLOT(Slot) + JS_TAIL_HI) << 32);
}

/* ---- interrupts ---- */

/* One handler for all three lines (job, MMU, GPU): it claims whatever is
 * pending, so a wrong line order in the DSDT costs nothing. */
BOOLEAN MkIsr(MK_GPU *Gpu)
{
    ULONG j, m, g;

    if (!Gpu->Ready || !PmuSaysGpuIsOn(Gpu))
        return FALSE;
    j = MK_RD(Gpu, JOB_INT_STAT);
    m = MK_RD(Gpu, MMU_INT_STAT);
    g = MK_RD(Gpu, GPU_INT_STAT);
    if ((j | m | g) == 0)
        return FALSE;
    if (j != 0) {
        MK_WR(Gpu, JOB_INT_CLEAR, j);
        InterlockedOr(&Gpu->JobIrqStatus, (LONG)j);
    }
    if (m != 0) {
        Gpu->LastMmuFault = MK_RD(Gpu, AS0 + AS_FAULTSTATUS);
        Gpu->LastFaultAddress = MK_RD(Gpu, AS0 + AS_FAULTADDRESS_LO) |
                                ((ULONG64)MK_RD(Gpu, AS0 + AS_FAULTADDRESS_HI) << 32);
        MK_WR(Gpu, MMU_INT_CLEAR, m);
        InterlockedOr(&Gpu->MmuIrqStatus, (LONG)m);
    }
    if (g != 0) {
        InterlockedOr(&Gpu->GpuIrqStatus, (LONG)(g & (GPU_IRQ_FAULT | GPU_IRQ_MULTIPLE_FAULT)));
        MK_WR(Gpu, GPU_INT_CLEAR, g);
    }
    Gpu->Irqs++;
    return TRUE;
}
