/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Mali-G52 itself, shared by malikm (KMDF, Panfrost uAPI) and the WDDM
 * driver: power-up and reset, the GPU's page tables and address space, the
 * job slots and the interrupt status. No WDF, no scheduling, no objects:
 * the drivers decide who maps what and when jobs run.
 *
 * The sequences follow Linux Panfrost (panfrost_gpu.c, panfrost_mmu.c,
 * panfrost_job.c) for the G52; M1 proved the page table format and the job
 * registers on the board, M3 and M4 the rest.
 */
#pragma once
#include <ntddk.h>

/* ---- registers (names and offsets as in Linux panfrost_regs.h) ---- */
/* r8s (Galaxy S20 FE, Exynos 990): mali@18500000 in the phone's DT; the PMU page
 * holding pd-embedded_g3d (EMBEDDED_G3D_STATUS = PMU+0x2204, gpu_pmu_status_reg_offset,
 * local power mask 0x1). The G3D domain is powered by the UEFI (R8sProbe "gpu"). */
#define EXYNOS_GPU_PA             0x18500000ULL
#define EXYNOS_GPU_LEN            0x5000u
#define EXYNOS_PMU_PAGE_PA        0x15862000ULL
#define EXYNOS_PMU_PAGE_LEN       0x1000u
#define EXYNOS_PMU_EMB_G3D_STATUS 0x204u
#define EXYNOS_PMU_G3D_MASK       0x1u
#define R8S_MALI_G77_MODEL        0x9000u   /* tTRx: arch major 9, product major 0 */
/* kbase GPU_ID2_PRODUCT_MODEL: only arch major (15:12 of the top half) and product major (3:0)
 * name the model; arch minor/rev vary (the r8s reads GPU_ID 0x90800011: arch rev 8, r0p1). */
#define R8S_IS_G77(id16)          ((((id16) & 0xF00Fu)) == R8S_MALI_G77_MODEL)
/* What the UMD is told: Mesa 26.2 has no G77 row, but the G57 (tNAx, 0x9003) is the
 * same Valhall v9 job-manager design (kbase gives both the same feature list). */
#define R8S_UMD_PROD_ID           0x9003u

#define GPU_ID                  0x000
#define GPU_L2_FEATURES         0x004
#define GPU_CORE_FEATURES       0x008
#define GPU_TILER_FEATURES      0x00C
#define GPU_MEM_FEATURES        0x010
#define GPU_MMU_FEATURES        0x014
#define GPU_AS_PRESENT          0x018
#define GPU_JS_PRESENT          0x01C
#define GPU_INT_RAWSTAT         0x020
#define GPU_INT_CLEAR           0x024
#define GPU_INT_MASK            0x028
#define GPU_INT_STAT            0x02C
#define GPU_CMD                 0x030
#define GPU_STATUS              0x034
#define GPU_FAULT_STATUS        0x03C
#define GPU_FAULT_ADDRESS_LO    0x040
#define GPU_AFBC_FEATURES       0x04C
#define GPU_THREAD_MAX_THREADS  0x0A0
#define GPU_THREAD_MAX_WORKGROUP_SIZE 0x0A4
#define GPU_THREAD_MAX_BARRIER_SIZE 0x0A8
#define GPU_THREAD_FEATURES     0x0AC
#define GPU_TEXTURE_FEATURES(n) (0x0B0 + (n) * 4)
#define GPU_JS_FEATURES(n)      (0x0C0 + (n) * 4)
#define GPU_SHADER_PRESENT_LO   0x100
#define GPU_SHADER_PRESENT_HI   0x104
#define GPU_TILER_PRESENT_LO    0x110
#define GPU_TILER_PRESENT_HI    0x114
#define GPU_L2_PRESENT_LO       0x120
#define GPU_L2_PRESENT_HI       0x124
#define SHADER_READY_LO         0x140
#define TILER_READY_LO          0x150
#define L2_READY_LO             0x160
#define SHADER_PWRON_LO         0x180
#define TILER_PWRON_LO          0x190
#define L2_PWRON_LO             0x1A0
#define L2_PWRTRANS_LO          0x220
#define L2_PWRTRANS_HI          0x224
#define GPU_COHERENCY_FEATURES  0x300
#define GPU_COHERENCY_ENABLE    0x304
#define GPU_THREAD_TLS_ALLOC    0x310
#define GPU_STACK_PRESENT_LO    0xE00
#define GPU_STACK_PRESENT_HI    0xE04
#define GPU_JM_CONFIG           0xF00
#define GPU_SHADER_CONFIG       0xF04
#define GPU_TILER_CONFIG        0xF08
#define GPU_L2_MMU_CONFIG       0xF0C

#define GPU_CMD_SOFT_RESET      0x01
#define GPU_CMD_HARD_RESET      0x02
#define GPU_IRQ_FAULT           (1u << 0)
#define GPU_IRQ_MULTIPLE_FAULT  (1u << 7)
#define GPU_IRQ_RESET_COMPLETED (1u << 8)

#define TC_CLOCK_GATE_OVERRIDE           (1u << 0)
#define JM_FORCE_COHERENCY_FEATURES_SHIFT 2
#define GPU_COHERENCY_ACE_LITE           (1u << 0)
#define GPU_COHERENCY_ACE                (1u << 1)
#define GPU_COHERENCY_NONE               31u

#define JOB_INT_RAWSTAT         0x1000
#define JOB_INT_CLEAR           0x1004
#define JOB_INT_MASK            0x1008
#define JOB_INT_STAT            0x100C
#define JOB_INT_JS_STATE        0x1010
#define JS_BASE                 0x1800
#define JS_SLOT(n)              (JS_BASE + (n) * 0x80)
#define JS_HEAD_LO              0x00
#define JS_HEAD_HI              0x04
#define JS_TAIL_LO              0x08
#define JS_TAIL_HI              0x0C
#define JS_COMMAND              0x20
#define JS_STATUS               0x24
#define JS_HEAD_NEXT_LO         0x40
#define JS_HEAD_NEXT_HI         0x44
#define JS_AFFINITY_NEXT_LO     0x50
#define JS_AFFINITY_NEXT_HI     0x54
#define JS_CONFIG_NEXT          0x58
#define JS_COMMAND_NEXT         0x60
#define JS_COMMAND_NOP          0x00
#define JS_COMMAND_START        0x01
#define JS_COMMAND_SOFT_STOP    0x02
#define JS_COMMAND_HARD_STOP    0x03
/* Act only if the chain on the slot was started with JOB_CHAIN_FLAG 0 (or
 * 1), so a stop meant for a chain that has just finished cannot hit the
 * next one (HW_FEATURE_JOBCHAIN_DISAMBIGUATION, which the G52 has). */
#define JS_COMMAND_SOFT_STOP_0  0x04
#define JS_COMMAND_HARD_STOP_0  0x05
#define JS_COMMAND_SOFT_STOP_1  0x06
#define JS_COMMAND_HARD_STOP_1  0x07

/* JS_STATUS: the exception code of the chain the slot last ran. */
#define JS_STATUS_DONE          0x01
#define JS_STATUS_STOPPED       0x03    /* soft-stopped; resume from JS_TAIL */
#define JS_STATUS_TERMINATED    0x04    /* hard-stopped */
#define JS_STATUS_ACTIVE        0x08

#define JS_CONFIG_START_FLUSH_CLEAN_INVALIDATE (3u << 8)
#define JS_CONFIG_JOB_CHAIN_FLAG (1u << 11)
#define JS_CONFIG_END_FLUSH_CLEAN_INVALIDATE (3u << 12)
#define JS_CONFIG_THREAD_PRI(n) ((n) << 16)

#define MMU_INT_RAWSTAT         0x2000
#define MMU_INT_CLEAR           0x2004
#define MMU_INT_MASK            0x2008
#define MMU_INT_STAT            0x200C
#define AS0                     0x2400
#define AS_TRANSTAB_LO          0x00
#define AS_TRANSTAB_HI          0x04
#define AS_MEMATTR_LO           0x08
#define AS_MEMATTR_HI           0x0C
#define AS_LOCKADDR_LO          0x10
#define AS_LOCKADDR_HI          0x14
#define AS_COMMAND              0x18
#define AS_FAULTSTATUS          0x1C
#define AS_FAULTADDRESS_LO      0x20
#define AS_FAULTADDRESS_HI      0x24
#define AS_STATUS               0x28
#define AS_TRANSCFG_LO          0x30
#define AS_TRANSCFG_HI          0x34
#define AS_COMMAND_UPDATE       0x01
#define AS_COMMAND_LOCK         0x02
#define AS_COMMAND_FLUSH_PT     0x04
#define AS_COMMAND_FLUSH_MEM    0x05
#define AS_STATUS_ACTIVE        0x01

/* ---- the GPU virtual address space, as Linux Panfrost lays it out ---- */
#define MK_VA_START             0x2000000ULL            /* 32 MB */
#define MK_VA_END               0x100000000ULL          /* 4 GB */
#define MK_VA_PAGES             ((ULONG)((MK_VA_END - MK_VA_START) >> PAGE_SHIFT))
#define MK_EXEC_WINDOW          0x1000000ULL            /* the PC is 24 bits */

/* Mali LPAE page table entries. */
/* Page-table format and attributes are chosen at start from the registry
 * (r8s variants, MkR8sConfigure). Default: Valhall's AArch64 4 KB stage-1
 * format (kbase mmu_mode_aarch64; panfrost ARM_64_LPAE_S1): a leaf is
 * page | ATTRINDX 1 (write-back) | AP unprivileged | inner shareable | AF | nG. */
typedef struct _MK_R8S_OPTS {
    ULONG Mmu;          /* R8sMmu: 0 AArch64, 1 legacy Mali LPAE (the G71 driver's format) */
    ULONG Share;        /* R8sShare: 0 inner, 1 outer, 2 not shareable */
    ULONG Cached;       /* R8sCached: 1 write-back (ATTRINDX 1), 0 non-cacheable (ATTRINDX 0) */
    ULONG Quirks;       /* R8sQuirks: bit 0 SC_VAR_ALGORITHM, 1 IDVS group size, 2 L2 AID limits off */
    ULONG Reset;        /* R8sReset: 1 soft (hard if soft times out), 0 none, 2 hard */
    ULONG Coherency;    /* R8sCoherency: GPU_COHERENCY_ENABLE value, 31 = none */
    ULONG Cores;        /* R8sCores: shader core mask to power/use, 0 = every core present */
    ULONG JsFlush;      /* R8sJsFlush: 1 clean+invalidate caches at job start and end, 0 none */
    ULONG64 Memattr;    /* R8sMemattrLo/Hi: AS_MEMATTR override, 0 = computed */
} MK_R8S_OPTS;
extern MK_R8S_OPTS g_MkOpt;
extern ULONG64 g_MkPtePage, g_MkPteXn;
void MkR8sConfigure(void);              /* after g_MkOpt is filled: compute PTE bits */
ULONG64 MkPteReadOnly(ULONG64 Pte);
#define MK_PTE_TABLE            0x3ULL
#define MK_PTE_PAGE             g_MkPtePage
#define MK_PTE_XN               g_MkPteXn
/* AS_MEMATTR (AArch64) from the io-pgtable MAIR (idx 0 0x44 non-cacheable, idx 1 0xff
 * write-back) through panthor's mair_to_memattr(), not coherent: idx 1 0x8F, the rest 0x4C. */
#define MK_MEMATTR_AARCH64      0x4C4C4C4C4C4C8F4CULL
#define MK_MEMATTR_LEGACY       0x0000000000888d88ULL
/* AS_TRANSCFG: ADRMODE_AARCH64_4K, INA_BITS(55 - 48), PTW_MEMATTR_WB, PTW_RA. */
#define MK_TRANSCFG_AARCH64     (6ULL | (7ULL << 6) | (2ULL << 24) | (1ULL << 30))
/* tTRx quirks (kbase r38p1 mali_kbase_pm_driver.c / mali_kbase_l2_mmu_config.c). */
#define SC_VAR_ALGORITHM        (1u << 29)          /* TTRX_2968_TTRX_3162 */
#define JM_IDVS_GROUP_SIZE      (0xFu << 16)        /* IDVS_GROUP_SIZE feature, default 0xF */
#define L2_MMU_TTRX_AID_MASK    0x0003FF80u         /* read limit 12:7, write limit 17:13 -> 0 */

typedef struct _GPU_FEATURES {
    ULONG Id, Revision;
    ULONG64 ShaderPresent, TilerPresent, L2Present, StackPresent;
    ULONG AsPresent, JsPresent;
    ULONG L2Features, CoreFeatures, TilerFeatures, MemFeatures, MmuFeatures;
    ULONG ThreadFeatures, MaxThreads, MaxWorkgroupSize, MaxBarrierSize;
    ULONG CoherencyFeatures, AfbcFeatures, ThreadTlsAlloc, NrCoreGroups;
    ULONG TextureFeatures[4];
    ULONG JsFeatures[16];
} GPU_FEATURES;

/* Diagnostics go wherever the owning driver keeps them (the registry). */
typedef void (*MK_LOG_FN)(void *Owner, PCWSTR Name, ULONG Value);

typedef struct _MK_GPU {
    volatile ULONG *Regs;
    SIZE_T RegsLength;
    volatile ULONG *Pmu;
    SIZE_T PmuLength;
    BOOLEAN Ready;              /* powered and AS0 live: registers may be touched */
    GPU_FEATURES F;

    /* AS0's page tables: L0, one L1, up to four L2 (one per GB), L3 on demand.
     * Callers serialise map and unmap. */
    PULONG64 L0, L1, L2[4];
    PULONG64 L3[4][512];
    ULONG64 L0Pa;
    RTL_BITMAP VaMap;
    PULONG VaBits;

    /* What the ISR collected, for whoever waits on jobs. */
    volatile LONG JobIrqStatus; /* JOB_INT_STAT bits */
    volatile LONG MmuIrqStatus, GpuIrqStatus;
    ULONG Irqs, Resets, LastMmuFault;
    ULONG64 LastFaultAddress;

    MK_LOG_FN Log;
    void *LogOwner;
} MK_GPU;

#define MK_RD(g, o)     READ_REGISTER_ULONG((PULONG)((PUCHAR)(g)->Regs + (o)))
#define MK_WR(g, o, v)  WRITE_REGISTER_ULONG((PULONG)((PUCHAR)(g)->Regs + (o)), (v))
#define MK_LOG(g, n, v) do { if ((g)->Log) (g)->Log((g)->LogOwner, (n), (v)); } while (0)

/* Complete every store this CPU has made, to memory the GPU reads through a
 * write-combined (Normal non-cacheable) mapping, before the GPU is told. */
#if defined(__clang__)
#define MkStoreBarrier() __dsb(_ARM64_BARRIER_SY)
#else
#define MkStoreBarrier() __dsb(_ARM64_BARRIER_SY)
#endif

/* Power-up from cold; Bringup again after a fault (reset, power, AS0, masks). */
NTSTATUS MkGpuInit(MK_GPU *Gpu);
BOOLEAN MkGpuBringup(MK_GPU *Gpu);
void MkGpuStop(MK_GPU *Gpu);

/* Page tables and addresses. MkVaAlloc keeps executable ranges inside one
 * 16 MB window (the shader program counter is 24 bits). */
NTSTATUS MkMmuInit(MK_GPU *Gpu);
void MkMmuFree(MK_GPU *Gpu);
BOOLEAN MkVaAlloc(MK_GPU *Gpu, ULONG Pages, BOOLEAN Exec, ULONG64 *Va);
void MkVaFree(MK_GPU *Gpu, ULONG64 Va, ULONG Pages);
NTSTATUS MkMmuMapPages(MK_GPU *Gpu, ULONG64 Va, const PFN_NUMBER *Pfn, ULONG Pages, BOOLEAN NoExec);
void MkMmuUnmapPages(MK_GPU *Gpu, ULONG64 Va, ULONG Pages);
ULONG64 MkMmuFlushRegion(ULONG64 Va, ULONG Pages);
BOOLEAN MkMmuFlushStep(MK_GPU *Gpu, ULONG64 Region, ULONG Command, ULONG *Phase);

/* Jobs: start a chain on a slot without waiting; collect its done (bit
 * slot) and error (bit 16 + slot) status, from the ISR or the raw register. */
void MkJobStart(MK_GPU *Gpu, ULONG Slot, ULONG64 Jc, BOOLEAN ChainFlag);
ULONG MkJobTakeStatus(MK_GPU *Gpu, ULONG Slot);
ULONG MkJobSlotStatus(MK_GPU *Gpu, ULONG Slot);
ULONG MkJobRawStat(MK_GPU *Gpu);       /* JOB_INT_RAWSTAT, not acknowledged */
void MkJobHardStop(MK_GPU *Gpu, ULONG Slot);

/* Soft-stop the chain on a slot if it was started with this chain flag. The
 * chain stops at a point it can be resumed from (between jobs, or between
 * tiles of a fragment job), raises the slot's error bit, and leaves
 * JS_STATUS_STOPPED with JS_HEAD = JS_TAIL = the job to resume at; starting
 * that address again continues the chain. If the chain finishes first, the
 * slot reports done and the stop does nothing. */
void MkJobSoftStop(MK_GPU *Gpu, ULONG Slot, BOOLEAN ChainFlag);
ULONG64 MkJobHead(MK_GPU *Gpu, ULONG Slot);
ULONG64 MkJobTail(MK_GPU *Gpu, ULONG Slot);

/* One handler for all three lines; claims whatever is pending. */
BOOLEAN MkIsr(MK_GPU *Gpu);
