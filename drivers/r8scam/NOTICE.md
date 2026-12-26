# r8scam: origin and licence

Based on Microsoft's AVStream sample `avstream/avshws` from
[microsoft/Windows-driver-samples](https://github.com/microsoft/Windows-driver-samples), Microsoft Public
License (MS-PL), Copyright (c) Microsoft Corporation.

Version 0.1 is that sample's simulated capture (colour bars and a clock) on the phone's ACPI camera device
(`ACPI\RWOA000B`), so Windows' Camera app has a camera to open. The real sensors come in later stages
(`docs/camera.md`): the frames will come from the Exynos 990's MIPI receiver instead of the synthesizer.

Changes: renamed (r8scam), ARM64 INF for `ACPI\RWOA000B`, the overlay text.
