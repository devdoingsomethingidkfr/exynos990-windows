//
// R8sParkStub.S - ACPI Multiprocessor Parking Protocol stub for the Exynos 990.
//
// Not executed in place: R8sParkDxe copies the bytes between R8sParkStub and
// R8sParkStubEnd to offset 0x800 (the firmware half) of each secondary core's
// 4 KiB mailbox page and starts the core there with PSCI CPU_ON. So the code is
// position-independent: no literals, no absolute addresses.
//
// x0 at entry is NOT used: Samsung's EL3 does not hand over the CPU_ON context id
// (seen on the Exynos 9810 and 9820 ports; the likely reason Windows' own PSCI
// start of the secondaries fails here). The stub finds its mailbox from its PC.
//
// Mailbox page (ACPI "Multiprocessor Startup for ARM Platforms"):
//   +0x000 UINT32 ProcessorId   written by the OS (firmware sets 0xFFFFFFFF)
//   +0x008 UINT64 JumpAddress   written by the OS; 0 = keep waiting
//   +0x800        this stub
//   +0xF00 UINT64[13]           the core's ID registers (R8sParkIdRegs order), before the mark
//   +0xFE0 UINT32 0x5A5ABEEF    alive mark, written by the core itself
//   +0xFE8 UINT64 CurrentEL     as the core sees it (EL1 = 0x4)
//   +0xFF0 UINT64 MPIDR_EL1     as the core sees it
//   +0xFF8 UINT64 polls         rises while the core waits
//
// The core runs with the MMU off, so its loads and stores go straight to DRAM.
// It polls (no WFI/WFE): nothing has enabled its GIC CPU interface, so a wake-up
// SGI from Windows is not guaranteed to end a WFI. Each poll cleans+invalidates
// the mailbox line first, in case the OS wrote it through a cacheable mapping.
// On release: clear JumpAddress (the spec's acknowledgement), x0 = mailbox, jump.
//
// Same design as the exynos-woa (Galaxy S9 / S10e) parking stub that runs
// Windows on 6 cores of an Exynos 9820.
//
// SPDX-License-Identifier: BSD-2-Clause-Patent
//

#include <AsmMacroLib.h>

// The ID registers that tell cores apart (and that Windows reads on the boot core
// and assumes for all): MIDR, REVIDR, AA64PFR0/1, AA64DFR0, AA64ISAR0/1,
// AA64MMFR0/1/2, CTR_EL0, DCZID_EL0, CLIDR_EL1. Generic encodings: every assembler.
.macro DUMP_ID_REGS base, off, tmp
  mrs   \tmp, s3_0_c0_c0_0
  str   \tmp, [\base, #(\off + 0x00)]
  mrs   \tmp, s3_0_c0_c0_6
  str   \tmp, [\base, #(\off + 0x08)]
  mrs   \tmp, s3_0_c0_c4_0
  str   \tmp, [\base, #(\off + 0x10)]
  mrs   \tmp, s3_0_c0_c4_1
  str   \tmp, [\base, #(\off + 0x18)]
  mrs   \tmp, s3_0_c0_c5_0
  str   \tmp, [\base, #(\off + 0x20)]
  mrs   \tmp, s3_0_c0_c6_0
  str   \tmp, [\base, #(\off + 0x28)]
  mrs   \tmp, s3_0_c0_c6_1
  str   \tmp, [\base, #(\off + 0x30)]
  mrs   \tmp, s3_0_c0_c7_0
  str   \tmp, [\base, #(\off + 0x38)]
  mrs   \tmp, s3_0_c0_c7_1
  str   \tmp, [\base, #(\off + 0x40)]
  mrs   \tmp, s3_0_c0_c7_2
  str   \tmp, [\base, #(\off + 0x48)]
  mrs   \tmp, s3_3_c0_c0_1
  str   \tmp, [\base, #(\off + 0x50)]
  mrs   \tmp, s3_3_c0_c0_7
  str   \tmp, [\base, #(\off + 0x58)]
  mrs   \tmp, s3_1_c0_c0_1
  str   \tmp, [\base, #(\off + 0x60)]
.endm

// VOID R8sParkIdRegs (UINT64 Out[13]): the same registers on the calling (boot) core.
ASM_FUNC(R8sParkIdRegs)
  DUMP_ID_REGS x0, 0, x1
  ret

ASM_FUNC(R8sParkStub)
  adr   x1, .                       // PA of this copy (MMU off: VA == PA)
  and   x1, x1, #0xFFFFFFFFFFFFF000 // -> mailbox page

  DUMP_ID_REGS x1, 0xF00, x2
  mrs   x2, CurrentEL
  str   x2, [x1, #0xFE8]
  mrs   x2, mpidr_el1
  str   x2, [x1, #0xFF0]
  movz  w2, #0xBEEF
  movk  w2, #0x5A5A, lsl #16
  str   w2, [x1, #0xFE0]
  dsb   sy

  mov   x6, #0
1:
  movz  w3, #0x2000                 // a short delay: three idle cores should not hammer DRAM
2:
  subs  w3, w3, #1
  b.ne  2b
  add   x6, x6, #1
  str   x6, [x1, #0xFF8]
  dc    civac, x1
  dsb   sy
  ldr   x2, [x1, #8]                // JumpAddress
  cbz   x2, 1b

  str   xzr, [x1, #8]               // acknowledge
  dsb   sy
  mov   x0, x1                      // x0 = mailbox PA
  br    x2

  // A plain label in the same section: ASM_FUNC would start a new section, and the
  // copy length (End - Stub) must cover exactly the code above.
  .global ASM_PFX(R8sParkStubEnd)
ASM_PFX(R8sParkStubEnd):
  nop
