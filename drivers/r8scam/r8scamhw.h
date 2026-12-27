/*
 * r8scam: the Galaxy S20 FE's main camera (Samsung S5K2LD) on the Exynos 990, for the AVStream part of the driver.
 * The recipe is the one proven in the UEFI test (R8sProbe camframe, docs/camera.md): sensor tables, CSIS0 C-PHY,
 * WDMA2, plus the AK7377 lens for autofocus. The UEFI's boot option "campower" (Probe-Wifi.ps1 -Cam) has already
 * switched on the camera domain, its D-TZPC and the rails; the sensor waits in reset.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define R8SCAM_OUT_W  960
#define R8SCAM_OUT_H  720

NTSTATUS R8sCamHwInit (VOID);                   // map the registers (PASSIVE_LEVEL, once)
VOID     R8sCamHwDone (VOID);
NTSTATUS R8sCamStart (VOID);                    // wake the sensor and stream (a worker thread; frames come ~3 s later)
VOID     R8sCamStop (VOID);                     // stop streaming and put the sensor back in reset
// The newest picture as YUY2, Width x Height, Stride bytes a line (any IRQL <= DISPATCH_LEVEL). Grey until the first
// frame. FALSE if the size is not the camera's.
BOOLEAN  R8sCamCopyFrame (PUCHAR Dst, ULONG Width, ULONG Height, ULONG Stride);
// A number in Services\r8scam\Status (PASSIVE_LEVEL only), for the AVStream side's steps.
VOID     R8sCamLog (PCWSTR Name, ULONG Value);

#ifdef __cplusplus
}
#endif
