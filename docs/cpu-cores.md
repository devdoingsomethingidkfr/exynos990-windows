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
