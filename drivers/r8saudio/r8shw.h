/*
 * r8saudio: the S20 FE's speaker hardware (ABOX RDMA3 -> UAIF2 -> two CS35L41). The UEFI (R8sProbe, every
 * "wifi boot") powers pd-aud, does EL3's DTZPC restore, switches the amplifiers' 1.8 V on and sets CMU_AUD;
 * this does ABOX's routing and the amplifiers, then streams Windows' WaveRT buffer.
 */
#pragma once

NTSTATUS R8sHwInit(_In_opt_ PDEVICE_OBJECT Pdo);
VOID     R8sHwStart(_In_ PHYSICAL_ADDRESS Buffer, _In_ ULONG Bytes);
VOID     R8sHwStop(VOID);
ULONG    R8sHwPosition(_In_ ULONG Bytes);   /* where the DMA reads, bytes into the buffer */
BOOLEAN  R8sHwReady(VOID);
VOID     R8sHwSetVolume(_In_ LONG Volume);   /* Windows' endpoint volume, 1/65536 dB (-96..0 dB) */
VOID     R8sHwSetMute(_In_ BOOLEAN Mute);
