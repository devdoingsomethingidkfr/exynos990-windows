# CPU cores

The Exynos 990 has eight cores: four Cortex-A55 (GICC 0-3), two Cortex-A76 (GICC 4-5)
and two Samsung Mongoose M5 (GICC 6-7). Samsung's EL3 firmware doesn't hand Windows'
PSCI start-up its context id, so the UEFI (R8sParkDxe) starts the secondary cores
itself, parks them, and hands them to Windows through the ACPI parking protocol.

By default Windows gets 6 cores (A55 + A76). The two M5 cores are left out because on
the Exynos 9820 (Galaxy S10e) Windows crashed once it used its Mongoose cores; on the
990 it is untested.

## Trying all 8

Phone in TWRP, on the PC:

    .\Set-Cores.ps1 -Cores 8 -Reboot

or in Windows on the phone (Administrator command prompt):

    mountvol S: /S
    echo 8 once> S:\r8s-cores.cfg

then restart. "once" means the UEFI deletes the file as it reads it: if Windows
crashes or hangs on the M5 cores, hold Volume Down + Power and it comes back with 6.
Once 8 works, `.\Set-Cores.ps1 -Cores 8 -Keep` (or `echo 8> S:\r8s-cores.cfg`) keeps
it. `.\Set-Cores.ps1 -Clear` goes back to the default.

## The report

Every boot writes `\r8s-park.txt` on the ESP (`.\Pull-Logs.ps1`, or `type
S:\r8s-park.txt` in Windows): the mask used, the boot core's ID registers (MIDR,
AA64PFR0/1, DFR0, ISAR0/1, MMFR0-2, CTR, DCZID, CLIDR) and, for every core started,
the registers that differ. Windows reads the boot core's features and assumes every
core has them, so a feature the A55 has and the M5 lacks (an ISAR0/ISAR1/MMFR
difference) would explain a crash on the M5.

## Results so far (S20 FE, 2026-12-03)

All 8 cores start and park. With all 8 handed over, Windows stops at once with
MULTIPROCESSOR_CONFIGURATION_NOT_SUPPORTED (0x3E). The report: the A76s already differ
from the A55 boot core (PFR0, PFR1, MMFR2, CTR L1Ip) and Windows accepts them. The M5s
(MIDR 0x531F0040, implementer Samsung) have more on top: pointer authentication and
more in ISAR0/ISAR1 (superset), but less HPDS in MMFR1, a different CLIDR (LoUU/LoUIS 1),
trace in DFR0, and they sit in their own cluster (MPIDR_EL1 Aff2 = 1).

Next try: `8 real once` also gives the MADT the cores' own MPIDR values (the MADT
numbers them 0x0-0x5, 0x100, 0x101; the cores read 0x81000n00 and 0x8101nn00), in case
Windows trips over the topology rather than the features. ID registers can't be
changed from EL1; presenting a common feature set would need code at EL2.

`8 real once` (2026-12-03): the MADT got the real MPIDRs, same 0x3E at once. So it isn't
the topology: Windows rejects the M5 cores' feature set. The ID registers can only be
changed at EL2, and on this phone every core reaches UEFI and Windows in EL1 with
Samsung's firmware above it, so the M5 cores stay unused: Windows gets 6 cores.

## Two UEFI images (since 2026-12-25)

- `Mu-<device>.img`: the normal one, 6 cores. `Update-Phone.ps1` flashes it.
- `Mu-<device>-8cores.img`: the 8-core experiment (all 8 cores handed to Windows).
  `Update-Phone.ps1 -EightCores`. Windows still stops with 0x3E on it: the M5 cores'
  ID registers differ. Making it boot needs Windows' processor feature check patched.

## Patched kernel on disk: refused (2026-12-26)

`Patch-Kernel.ps1` + `S:\k8on.cmd` (the five 0x3E checks patched, test-signed `ntkrnl8.exe`): Windows doesn't
start at all, even on the 6-core UEFI ("Preparing Automatic Repair"). winload only loads a kernel signed by
Microsoft; test signing covers drivers, not the kernel. `K8Off.ps1` undoes it.

## In-memory patch (since 2026-12-26)

The 8-core UEFI now makes the same five changes in memory: R8sParkDxe arms an ExitBootServices handler when
an M5 core is handed over; by then winload has loaded and checked Microsoft's own ntoskrnl.exe and not yet
started it. The handler finds the kernel by the bytes around the first site, checks all five original
instructions, and only then patches (22621.1 only). The result goes into the volatile variable `R8sK8Patch`.
`nokpatch` in `\r8s-cores.cfg` turns it off.

**Result (2026-12-26): works.** With the 8-core UEFI and the in-memory patch, Windows starts and shows all
8 cores (4 × A55, 2 × A76, 2 × M5). Stability under load not tested yet.
