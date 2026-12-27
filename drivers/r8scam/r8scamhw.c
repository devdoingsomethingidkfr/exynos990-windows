/*
 * r8scam hardware: the Galaxy S20 FE's main camera (Samsung S5K2LD) on the Exynos 990.
 *
 * Everything here is the recipe the UEFI test proved on the phone (R8sProbe.c, "camframe", 2026-12-27):
 *   - power: the UEFI's "campower" boot option leaves the CSIS domain on (and its D-TZPC set by an SMC), the MIPI
 *     receiver rails (LDO5S/LDO6S) and the camera rails on, the sensor in reset (gpm22 low) with no master clock;
 *   - sensor: reset high with MCLK0 (26 MHz), Samsung's Global_A3 + 2016x1512 30 fps tables (R8sCam2ld.h, from
 *     is-cis-2ld-setA.h), exposure 0x0202 / gain 0x0204, stream 0x0100;
 *   - receiver: CSIS0 (0x17030000), its C-PHY (0x170D1300, 3 trios, settle 7), Jesvi-iOS's register values;
 *   - DMA: WDMA2 (0x170C3000, mux 0x1702041C = 0), RAW10 packed, 2528 bytes a line; here all 32 frame slots point
 *     at 4 buffers in turn, so it streams;
 *   - lens: AK7377 at 0x0C on gpp8-0/1 (Samsung's is-actuator-ak737x.c), contrast autofocus at start.
 * The picture: each 2x2 Bayer block (GRBG) becomes one RGB pixel (1008x756, the centre 960x720 kept), black level,
 * grey-edge white balance, Jesvi-iOS's colour matrix for this sensor, lens shading, a tone curve, YUY2.
 * State for docs/camera.md goes to HKLM\SYSTEM\CurrentControlSet\Services\r8scam\Status (S:\cam.cmd).
 */
#include <ntddk.h>
#include "r8scamhw.h"

#define STATIC static
#include "R8sCam2ld.h"                       /* GPL-2.0 tables from Samsung's kernel, shared with R8sProbe */

/* ------------------------------------------------------------------ registers */

typedef struct { ULONG64 Pa; SIZE_T Len; volatile UCHAR *Va; } R8S_MAP;

static R8S_MAP gMap[] = {
    { 0x15860000, 0x4000 },     /* PMU */
    { 0x1A330000, 0x4000 },     /* CMU_TOP: CIS_CLK0, CSIS bus clock */
    { 0x17000000, 0x8000 },     /* CMU_CSIS */
    { 0x17030000, 0x1000 },     /* CSIS0 */
    { 0x170D1000, 0x1000 },     /* PHY bias + CSIS0 C-PHY */
    { 0x17020000, 0x1000 },     /* SYSREG ISPPRE (PHY reset, WDMA muxes) */
    { 0x170C0000, 0x5000 },     /* CSIS DMA */
    { 0x17110000, 0x1000 },     /* SysMMUs (must be in bypass) */
    { 0x17140000, 0x1000 },
    { 0x15C30000, 0x1000 },     /* CMGP pinctrl: gpm22 reset */
    { 0x10430000, 0x1000 },     /* PERIC0 pinctrl: gpp0 I2C, gpp2 */
    { 0x10730000, 0x1000 },     /* PERIC1 pinctrl: gpc0 MCLK, gpp8 AF I2C */
};

static volatile ULONG *
RegVa (ULONG64 Pa)
{
    for (ULONG i = 0; i < ARRAYSIZE (gMap); i++) {
        if (gMap[i].Va != NULL && Pa >= gMap[i].Pa && Pa + 4 <= gMap[i].Pa + gMap[i].Len) {
            return (volatile ULONG *)(gMap[i].Va + (Pa - gMap[i].Pa));
        }
    }
    return NULL;
}

static ULONG R32 (ULONG64 Pa) { volatile ULONG *v = RegVa (Pa); return v ? READ_REGISTER_ULONG (v) : 0xFFFFFFFF; }
static VOID  W32 (ULONG64 Pa, ULONG V) { volatile ULONG *v = RegVa (Pa); if (v) WRITE_REGISTER_ULONG (v, V); }

#define PMU        0x15860000ULL
#define CMU_TOP    0x1A330000ULL
#define CMU_CSIS   0x17000000ULL
#define CSIS       0x17030000ULL
#define PHY        0x170D1300ULL
#define BIAS       0x170D1000ULL
#define SYSREG     0x17020500ULL
#define ROUTE      0x1702041CULL
#define DMA        0x170C0000ULL
#define VC         (DMA + 0x3000)
#define CMN        (DMA + 0x3400)
#define GPM22      (0x15C30000ULL + 0x20 * 22)
#define PERIC0     0x10430000ULL
#define PERIC1     0x10730000ULL
#define AF_BANK    (PERIC1 + 0x60)

#define RAW_W      2016
#define RAW_H      1512
#define RAW_STRIDE 2528
#define RAW_SIZE   (RAW_STRIDE * RAW_H)
#define NBUF       4
#define TAIL       64                       /* last bytes of each buffer: 0xA5 until the DMA writes a frame */

static VOID Us (ULONG n) { KeStallExecutionProcessor (n); }
static VOID Ms (ULONG n) { LARGE_INTEGER t; t.QuadPart = -(LONGLONG)n * 10000; KeDelayExecutionThread (KernelMode, FALSE, &t); }

static BOOLEAN
Wait (ULONG64 Reg, ULONG Mask, ULONG Want, ULONG Usec)
{
    for (ULONG i = 0; i < Usec; i += 10) {
        if ((R32 (Reg) & Mask) == Want) return TRUE;
        Us (10);
    }
    return (R32 (Reg) & Mask) == Want;
}

/* ------------------------------------------------------------------ status in the registry */

static VOID
Stat (PCWSTR Name, ULONG Value)
{
    (void)RtlWriteRegistryValue (RTL_REGISTRY_SERVICES, L"r8scam\\Status", Name, REG_DWORD, &Value, sizeof (Value));
}

static VOID
StatText (PCWSTR Name, PCWSTR Text)
{
    (void)RtlWriteRegistryValue (RTL_REGISTRY_SERVICES, L"r8scam\\Status", Name, REG_SZ, (PVOID)Text,
                                 (ULONG)((wcslen (Text) + 1) * sizeof (WCHAR)));
}

/* ------------------------------------------------------------------ GPIO, I2C (bit-banged on the HSI2C pins) */

static VOID
GpioOut (ULONG64 Bank, ULONG Pin, ULONG Val)
{
    W32 (Bank + 4, (R32 (Bank + 4) & ~(1u << Pin)) | ((Val & 1) << Pin));
    W32 (Bank, (R32 (Bank) & ~(0xFu << (Pin * 4))) | (1u << (Pin * 4)));
}

static ULONG64 gI2cBank = PERIC0;
static ULONG   gScl = 6, gSda = 7;

static VOID
I2cLine (ULONG Pin, BOOLEAN High)
{
    if (High) {
        W32 (gI2cBank, R32 (gI2cBank) & ~(0xFu << (Pin * 4)));                         /* input: pulled up */
    } else {
        W32 (gI2cBank + 4, R32 (gI2cBank + 4) & ~(1u << Pin));
        W32 (gI2cBank, (R32 (gI2cBank) & ~(0xFu << (Pin * 4))) | (1u << (Pin * 4)));   /* output low */
    }
    Us (3);
}
static BOOLEAN I2cSda (VOID) { return (R32 (gI2cBank + 4) >> gSda) & 1; }
static VOID I2cStart (VOID) { I2cLine (gSda, TRUE); I2cLine (gScl, TRUE); I2cLine (gSda, FALSE); I2cLine (gScl, FALSE); }
static VOID I2cStop (VOID) { I2cLine (gSda, FALSE); I2cLine (gScl, TRUE); I2cLine (gSda, TRUE); }

static BOOLEAN
I2cByte (UCHAR B)
{
    for (ULONG i = 0; i < 8; i++) {
        I2cLine (gSda, (B & 0x80) != 0);
        I2cLine (gScl, TRUE);
        I2cLine (gScl, FALSE);
        B <<= 1;
    }
    I2cLine (gSda, TRUE);
    I2cLine (gScl, TRUE);
    BOOLEAN Ack = !I2cSda ();
    I2cLine (gScl, FALSE);
    return Ack;
}

static UCHAR
I2cRead (BOOLEAN Last)
{
    UCHAR B = 0;
    I2cLine (gSda, TRUE);
    for (ULONG i = 0; i < 8; i++) {
        I2cLine (gScl, TRUE);
        B = (UCHAR)((B << 1) | (I2cSda () ? 1 : 0));
        I2cLine (gScl, FALSE);
    }
    I2cLine (gSda, Last);
    I2cLine (gScl, TRUE);
    I2cLine (gScl, FALSE);
    I2cLine (gSda, TRUE);
    return B;
}

#define SENSOR 0x10

static BOOLEAN
SenW16 (USHORT Reg, USHORT Val)
{
    I2cStart ();
    BOOLEAN Ok = I2cByte (SENSOR << 1) && I2cByte ((UCHAR)(Reg >> 8)) && I2cByte ((UCHAR)Reg) &&
                 I2cByte ((UCHAR)(Val >> 8)) && I2cByte ((UCHAR)Val);
    I2cStop ();
    return Ok;
}

static BOOLEAN
SenR16 (USHORT Reg, USHORT *Val)
{
    I2cStart ();
    BOOLEAN Ok = I2cByte (SENSOR << 1) && I2cByte ((UCHAR)(Reg >> 8)) && I2cByte ((UCHAR)Reg);
    if (Ok) {
        I2cStart ();
        Ok = I2cByte ((SENSOR << 1) | 1);
        if (Ok) {
            UCHAR Hi = I2cRead (FALSE), Lo = I2cRead (TRUE);
            *Val = (USHORT)((Hi << 8) | Lo);
        }
    }
    I2cStop ();
    return Ok;
}

/* Samsung's table walk: 0xFFF1 burst address, 0xFFF2 burst data (one transfer of up to 200 words), 0xFFF3 delay. */
static BOOLEAN
SenApply (const UINT16 *T, SIZE_T Pairs)
{
    SIZE_T i = 0;
    while (i < Pairs) {
        USHORT Reg = T[2 * i], Val = T[2 * i + 1];
        if (Reg == 0xFFF1) {
            USHORT Burst = Val;
            i++;
            while (i < Pairs && T[2 * i] == 0xFFF2) {
                I2cStart ();
                BOOLEAN Ok = I2cByte (SENSOR << 1) && I2cByte ((UCHAR)(Burst >> 8)) && I2cByte ((UCHAR)Burst);
                for (ULONG n = 0; Ok && n < 200 && i < Pairs && T[2 * i] == 0xFFF2; n++, i++) {
                    Ok = I2cByte ((UCHAR)(T[2 * i + 1] >> 8)) && I2cByte ((UCHAR)T[2 * i + 1]);
                }
                I2cStop ();
                if (!Ok) return FALSE;
            }
        } else if (Reg == 0xFFF3) {
            Us (Val);
            i++;
        } else {
            if (!SenW16 (Reg, Val)) return FALSE;
            i++;
        }
    }
    return TRUE;
}

static VOID
SenExposure (ULONG Lines, ULONG Gain16)
{
    SenW16 (0xFCFC, 0x4000);
    SenW16 (0x0340, 22564);                 /* frame length (30 fps) */
    SenW16 (0x0202, (USHORT)Lines);
    SenW16 (0x0204, (USHORT)(Gain16 * 2));  /* 0x20 = 1x */
}

static VOID
SenStream (BOOLEAN On)
{
    if (On) SenW16 (0x0BCC, 0x0100);
    SenW16 (0x0100, On ? 0x0100 : 0x0000);
}

/* ------------------------------------------------------------------ AF lens (AK7377 at 0x0C on gpp8-0/1) */

static BOOLEAN
AfW (UCHAR Reg, UCHAR Val)
{
    ULONG64 b = gI2cBank; ULONG c = gScl, d = gSda;
    gI2cBank = AF_BANK; gScl = 0; gSda = 1;
    I2cStart ();
    BOOLEAN Ok = I2cByte (0x0C << 1) && I2cByte (Reg) && I2cByte (Val);
    I2cStop ();
    gI2cBank = b; gScl = c; gSda = d;
    return Ok;
}

static VOID
AfMove (ULONG Pos)
{
    AfW (0x00, (UCHAR)((Pos & 0x1FF) >> 1));
    AfW (0x01, (UCHAR)((Pos & 1) << 7));
}

/* ------------------------------------------------------------------ receiver + DMA */

static ULONG gCsi4, gCsi8, gCsi704, gCsi600, gCsi690, gSys, gMux, gDiv, gQch;
static PUCHAR gBuf[NBUF];
static PHYSICAL_ADDRESS gBufPa[NBUF];

static VOID
RxSetup (UCHAR Settle)
{
    W32 (CSIS + 4, R32 (CSIS + 4) & ~1u);
    W32 (CSIS + 4, R32 (CSIS + 4) | 2);
    Wait (CSIS + 4, 2, 0, 100);
    W32 (SYSREG, gSys & ~1u);                                   /* CSIS0 PHY held in reset */
    for (ULONG k = 0; k < 3; k++) W32 (PHY + 0x100 + 0x100 * k, 0);
    Us (200);
    W32 (BIAS + 0x00, 0x10);
    W32 (BIAS + 0x04, 0x110);
    W32 (BIAS + 0x08, 0x3223);
    W32 (BIAS + 0x10, 0x40);
    for (ULONG k = 0; k < 3; k++) {                             /* Samsung's 0503_0000 C-PHY, as Jesvi-iOS */
        ULONG64 b = PHY + 0x100 + 0x100 * k;
        W32 (b + 0x04, 0x1450); W32 (b + 0x08, 0x9);    W32 (b + 0x0C, 0x82C8); W32 (b + 0x10, 0x1);
        W32 (b + 0x14, 0x8680); W32 (b + 0x18, 0x4000); W32 (b + 0x1C, 0x200);  W32 (b + 0x20, 0x638);
        W32 (b + 0x24, 0x40);
        W32 (b + 0x30, (R32 (b + 0x30) & ~0x1FFu) | Settle);
        W32 (b + 0x34, 0x32);
        W32 (b + 0x40, R32 (b + 0x40) & ~1u);
        W32 (b + 0x64, 0x1503); W32 (b + 0x68, 0x33);
        W32 (b, 1);
    }
    Us (200);
    W32 (SYSREG, gSys | 1);
    W32 (CSIS + 4, (gCsi4 & ~((7u << 13) | (3u << 10) | (3u << 8) | (1u << 21) | 3u)) | (1u << 21) | (3u << 10) | (2u << 8));
    W32 (CSIS + 8, gCsi8 | (1u << 4));
    W32 (CSIS + 0x704, (gCsi704 & ~0x1Fu) | (0xFu << 1));
    W32 (CSIS + 0x40, (0x2Bu << 2) | (2u << 12));               /* VC0 RAW10 */
    W32 (CSIS + 0x44, ((ULONG)RAW_H << 16) | RAW_W);
    W32 (CSIS + 0x600, gCsi600 | (1u << 31));                   /* LRTE EPD_EN (DT lrte 1) */
    W32 (CSIS + 0x690, gCsi690 | (1u << 23));
    W32 (CSIS + 0x0C, 0xF);
    W32 (CSIS + 0x704, R32 (CSIS + 0x704) | 1);
    W32 (CSIS + 0x10, 0x00FFF07F);
    W32 (CSIS + 0x18, 0x7F);
    W32 (CSIS + 4, R32 (CSIS + 4) | 1);
    Us (2000);
}

static VOID
DmaArm (VOID)
{
    W32 (ROUTE, 0);                                             /* CSIS0 -> WDMA2 */
    W32 (DMA + 8, R32 (DMA + 8) | 2);
    W32 (CMN + 0x14, R32 (CMN + 0x14) & ~1u);
    W32 (CMN + 0x08, R32 (CMN + 0x08));
    W32 (CMN + 0x00, R32 (CMN + 0x00) & ~1u);
    W32 (CMN + 0x1C, R32 (CMN + 0x1C) & ~3u);
    W32 (CMN + 0x04, 0x01111110);
    W32 (VC + 4, (R32 (VC + 4) & ~0x7Fu) | 7);                  /* RAW10 packed */
    W32 (VC + 8, 0);
    W32 (VC + 12, 0);
    W32 (VC + 0xA4, RAW_W);
    for (ULONG i = 0; i < 32; i++) W32 (VC + 0x10 + 4 * i, gBufPa[i % NBUF].LowPart);
    W32 (VC + 0xB0, 0xFFFFFFFF);
    W32 (DMA + 0x24, 0x00804640);
    W32 (DMA + 0x28, ((ULONG)RAW_H << 16) | RAW_W);
    W32 (DMA + 0x20, 0x400FFFFF);
    W32 (VC + 0, 3);
    KeMemoryBarrier ();
}

static BOOLEAN
DmaStop (VOID)
{
    W32 (DMA + 0x20, R32 (DMA + 0x20) & ~(1u << 31));
    W32 (VC + 0, 0);
    W32 (CMN + 0x14, R32 (CMN + 0x14) | 1);
    for (ULONG i = 0; i < 100; i++) {
        if ((R32 (CMN + 8) & (1u << 16)) && !(R32 (VC + 0x90) & 1)) {
            W32 (CMN + 0x14, R32 (CMN + 0x14) & ~1u);
            return TRUE;
        }
        Ms (1);
    }
    return FALSE;
}

static VOID
MarkTail (ULONG b)
{
    RtlFillMemory (gBuf[b] + RAW_SIZE - TAIL, TAIL, 0xA5);
    KeMemoryBarrier ();
}

static BOOLEAN
TailWritten (ULONG b)
{
    volatile UCHAR *t = gBuf[b] + RAW_STRIDE * (RAW_H - 1);     /* the last line's picture bytes */
    ULONG Same = 0;
    for (ULONG i = 0; i < 32; i++) Same += (t[i * 8] == 0xA5);
    return Same < 24;
}

/* C-PHY trio dropout (2 of every 6 bytes 0, run 3): the share of zero bytes per trio on a few lines. */
static BOOLEAN
TrioDropout (const UCHAR *P)
{
    ULONG Zero[3] = { 0 }, Tot[3] = { 0 };
    for (ULONG y = 100; y < RAW_H; y += 200) {
        const UCHAR *R = P + y * RAW_STRIDE;
        for (ULONG x = 0; x < 2520; x++) {
            if ((x % 5) == 4) continue;
            ULONG l = (x / 2) % 3;
            Tot[l]++;
            Zero[l] += (R[x] == 0);
        }
    }
    for (ULONG l = 0; l < 3; l++) if (Zero[l] * 100 > Tot[l] * 40) return TRUE;
    return FALSE;
}

/* ------------------------------------------------------------------ the picture */

static const UCHAR gTone[1024] = {    /* x(1+x/4)/(1+x) shoulder, then gamma 1/2.2 (as the PC converter) */
    0, 14, 19, 22, 25, 28, 30, 33, 35, 37, 38, 40, 42, 43, 45, 46, 47, 49, 50, 51, 52, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64,
    65, 66, 66, 67, 68, 69, 70, 71, 71, 72, 73, 74, 74, 75, 76, 77, 77, 78, 79, 79, 80, 81, 81, 82, 83, 83, 84, 85, 85, 86, 87, 87,
    88, 88, 89, 90, 90, 91, 91, 92, 92, 93, 93, 94, 95, 95, 96, 96, 97, 97, 98, 98, 99, 99, 100, 100, 101, 101, 102, 102, 103, 103, 104, 104,
    104, 105, 105, 106, 106, 107, 107, 108, 108, 109, 109, 109, 110, 110, 111, 111, 112, 112, 112, 113, 113, 114, 114, 114, 115, 115, 116, 116, 116, 117, 117, 118,
    118, 118, 119, 119, 120, 120, 120, 121, 121, 121, 122, 122, 122, 123, 123, 124, 124, 124, 125, 125, 125, 126, 126, 126, 127, 127, 127, 128, 128, 128, 129, 129,
    129, 130, 130, 130, 131, 131, 131, 132, 132, 132, 133, 133, 133, 134, 134, 134, 135, 135, 135, 135, 136, 136, 136, 137, 137, 137, 138, 138, 138, 138, 139, 139,
    139, 140, 140, 140, 141, 141, 141, 141, 142, 142, 142, 143, 143, 143, 143, 144, 144, 144, 144, 145, 145, 145, 146, 146, 146, 146, 147, 147, 147, 147, 148, 148,
    148, 148, 149, 149, 149, 150, 150, 150, 150, 151, 151, 151, 151, 152, 152, 152, 152, 153, 153, 153, 153, 154, 154, 154, 154, 155, 155, 155, 155, 156, 156, 156,
    156, 156, 157, 157, 157, 157, 158, 158, 158, 158, 159, 159, 159, 159, 159, 160, 160, 160, 160, 161, 161, 161, 161, 162, 162, 162, 162, 162, 163, 163, 163, 163,
    164, 164, 164, 164, 164, 165, 165, 165, 165, 165, 166, 166, 166, 166, 167, 167, 167, 167, 167, 168, 168, 168, 168, 168, 169, 169, 169, 169, 169, 170, 170, 170,
    170, 170, 171, 171, 171, 171, 171, 172, 172, 172, 172, 172, 173, 173, 173, 173, 173, 174, 174, 174, 174, 174, 175, 175, 175, 175, 175, 176, 176, 176, 176, 176,
    176, 177, 177, 177, 177, 177, 178, 178, 178, 178, 178, 178, 179, 179, 179, 179, 179, 180, 180, 180, 180, 180, 180, 181, 181, 181, 181, 181, 182, 182, 182, 182,
    182, 182, 183, 183, 183, 183, 183, 183, 184, 184, 184, 184, 184, 185, 185, 185, 185, 185, 185, 186, 186, 186, 186, 186, 186, 187, 187, 187, 187, 187, 187, 188,
    188, 188, 188, 188, 188, 189, 189, 189, 189, 189, 189, 189, 190, 190, 190, 190, 190, 190, 191, 191, 191, 191, 191, 191, 192, 192, 192, 192, 192, 192, 193, 193,
    193, 193, 193, 193, 193, 194, 194, 194, 194, 194, 194, 195, 195, 195, 195, 195, 195, 195, 196, 196, 196, 196, 196, 196, 196, 197, 197, 197, 197, 197, 197, 198,
    198, 198, 198, 198, 198, 198, 199, 199, 199, 199, 199, 199, 199, 200, 200, 200, 200, 200, 200, 200, 201, 201, 201, 201, 201, 201, 201, 202, 202, 202, 202, 202,
    202, 202, 203, 203, 203, 203, 203, 203, 203, 203, 204, 204, 204, 204, 204, 204, 204, 205, 205, 205, 205, 205, 205, 205, 206, 206, 206, 206, 206, 206, 206, 206,
    207, 207, 207, 207, 207, 207, 207, 208, 208, 208, 208, 208, 208, 208, 208, 209, 209, 209, 209, 209, 209, 209, 209, 210, 210, 210, 210, 210, 210, 210, 210, 211,
    211, 211, 211, 211, 211, 211, 212, 212, 212, 212, 212, 212, 212, 212, 213, 213, 213, 213, 213, 213, 213, 213, 213, 214, 214, 214, 214, 214, 214, 214, 214, 215,
    215, 215, 215, 215, 215, 215, 215, 216, 216, 216, 216, 216, 216, 216, 216, 217, 217, 217, 217, 217, 217, 217, 217, 217, 218, 218, 218, 218, 218, 218, 218, 218,
    219, 219, 219, 219, 219, 219, 219, 219, 219, 220, 220, 220, 220, 220, 220, 220, 220, 220, 221, 221, 221, 221, 221, 221, 221, 221, 222, 222, 222, 222, 222, 222,
    222, 222, 222, 223, 223, 223, 223, 223, 223, 223, 223, 223, 224, 224, 224, 224, 224, 224, 224, 224, 224, 224, 225, 225, 225, 225, 225, 225, 225, 225, 225, 226,
    226, 226, 226, 226, 226, 226, 226, 226, 227, 227, 227, 227, 227, 227, 227, 227, 227, 228, 228, 228, 228, 228, 228, 228, 228, 228, 228, 229, 229, 229, 229, 229,
    229, 229, 229, 229, 229, 230, 230, 230, 230, 230, 230, 230, 230, 230, 231, 231, 231, 231, 231, 231, 231, 231, 231, 231, 232, 232, 232, 232, 232, 232, 232, 232,
    232, 232, 233, 233, 233, 233, 233, 233, 233, 233, 233, 233, 234, 234, 234, 234, 234, 234, 234, 234, 234, 234, 235, 235, 235, 235, 235, 235, 235, 235, 235, 235,
    235, 236, 236, 236, 236, 236, 236, 236, 236, 236, 236, 237, 237, 237, 237, 237, 237, 237, 237, 237, 237, 238, 238, 238, 238, 238, 238, 238, 238, 238, 238, 238,
    239, 239, 239, 239, 239, 239, 239, 239, 239, 239, 239, 240, 240, 240, 240, 240, 240, 240, 240, 240, 240, 241, 241, 241, 241, 241, 241, 241, 241, 241, 241, 241,
    242, 242, 242, 242, 242, 242, 242, 242, 242, 242, 242, 243, 243, 243, 243, 243, 243, 243, 243, 243, 243, 243, 243, 244, 244, 244, 244, 244, 244, 244, 244, 244,
    244, 244, 245, 245, 245, 245, 245, 245, 245, 245, 245, 245, 245, 246, 246, 246, 246, 246, 246, 246, 246, 246, 246, 246, 246, 247, 247, 247, 247, 247, 247, 247,
    247, 247, 247, 247, 248, 248, 248, 248, 248, 248, 248, 248, 248, 248, 248, 248, 249, 249, 249, 249, 249, 249, 249, 249, 249, 249, 249, 249, 250, 250, 250, 250,
    250, 250, 250, 250, 250, 250, 250, 250, 251, 251, 251, 251, 251, 251, 251, 251, 251, 251, 251, 251, 252, 252, 252, 252, 252, 252, 252, 252, 252, 252, 252, 252,
    253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 254, 255, 255, 255, 255, 255, 255, 255,
};
static USHORT gShade[1024];                 /* lens shading gain (x256) by squared radius */
static PUCHAR gOut[2];                      /* YUY2, double-buffered */
static LONG   gOutReady = -1;               /* the newest gOut index */
static KSPIN_LOCK gOutLock;
static LONG   gWbR = 412, gWbB = 525;       /* white balance gains (x256) */

/* Jesvi-iOS's colour matrix for the S5K2LD (x1024) */
static const LONG kCcm[9] = { 1626, -350, -252, -417, 1806, -366, -447, -245, 1716 };

typedef struct { ULONG Sum[3]; ULONG64 Edge[3]; ULONG Hist[64]; ULONG N; ULONG Sharp; } STATS;

static VOID
BuildTables (VOID)
{
    for (ULONG r = 0; r < 1024; r++) {                         /* lens shading: 1 + 0.6 r^2 (r^2 = index / 1023) */
        gShade[r] = (USHORT)(256 + (154 * r) / 1023);
    }
}

/* One frame: RAW10 packed GRBG -> 960x720 YUY2, and statistics for AE/AWB/AF. Only the 8-bit tops are used. */
static VOID
Develop (const UCHAR *Raw, PUCHAR Out, STATS *S)
{
    RtlZeroMemory (S, sizeof (*S));
    const LONG Black = 16;
    const LONG cx = R8SCAM_OUT_W / 2, cy = R8SCAM_OUT_H / 2;
    ULONG64 SharpSum = 0;
    for (ULONG oy = 0; oy < R8SCAM_OUT_H; oy++) {
        const UCHAR *r0 = Raw + (ULONG64)(2 * (oy + 18)) * RAW_STRIDE;
        const UCHAR *r1 = r0 + RAW_STRIDE;
        PUCHAR o = Out + (ULONG64)oy * R8SCAM_OUT_W * 2;
        LONG dy = (LONG)oy - cy;
        LONG pr = 0, pg = 0, pb = 0;
        BOOLEAN statRow = (oy % 8) == 4;
        for (ULONG ox = 0; ox < R8SCAM_OUT_W; ox += 2) {
            LONG Y[2], U = 0, V = 0;
            for (ULONG k = 0; k < 2; k++) {
                ULONG q = ox + k + 24;                          /* quad index in the 1008-wide binned picture */
                ULONG g = q / 2, h = (q & 1) * 2;               /* 4-pixel group, pixel pair inside it */
                const UCHAR *a = r0 + g * 5 + h, *b = r1 + g * 5 + h;
                LONG G = ((LONG)a[0] + b[1]) / 2 - Black, R = (LONG)a[1] - Black, B = (LONG)b[0] - Black;
                if (G < 0) G = 0;
                if (R < 0) R = 0;
                if (B < 0) B = 0;
                if (statRow && ((ox & 7) == 0)) {
                    S->Sum[0] += R; S->Sum[1] += G; S->Sum[2] += B;
                    S->Edge[0] += (ULONG64)((R - pr) * (R - pr)); S->Edge[1] += (ULONG64)((G - pg) * (G - pg));
                    S->Edge[2] += (ULONG64)((B - pb) * (B - pb));
                    ULONG m = (ULONG)(G > R ? (G > B ? G : B) : (R > B ? R : B));
                    S->Hist[m >> 2]++;
                    S->N++;
                    pr = R; pg = G; pb = B;
                }
                if (oy > R8SCAM_OUT_H / 4 && oy < R8SCAM_OUT_H * 3 / 4 && ox > R8SCAM_OUT_W / 4 && ox < R8SCAM_OUT_W * 3 / 4 && (oy & 3) == 0) {
                    LONG d = (LONG)a[0] - (LONG)a[2];
                    SharpSum += (ULONG)(d < 0 ? -d : d);
                }
                /* linear 10-bit: x4, white balance, lens shading */
                LONG dx = (LONG)(ox + k) - cx;
                ULONG ri = (ULONG)(((ULONG64)(dx * dx + dy * dy) * 2979) >> 20);     /* * 1023 / (480^2 + 360^2) */
                ULONG sh = gShade[ri > 1023 ? 1023 : ri];
                R = (R * 4 * gWbR / 256) * (LONG)sh / 256;
                G = (G * 4) * (LONG)sh / 256;
                B = (B * 4 * gWbB / 256) * (LONG)sh / 256;
                LONG Rc = (kCcm[0] * R + kCcm[1] * G + kCcm[2] * B) / 1024;
                LONG Gc = (kCcm[3] * R + kCcm[4] * G + kCcm[5] * B) / 1024;
                LONG Bc = (kCcm[6] * R + kCcm[7] * G + kCcm[8] * B) / 1024;
                Rc = gTone[Rc < 0 ? 0 : (Rc > 1023 ? 1023 : Rc)];
                Gc = gTone[Gc < 0 ? 0 : (Gc > 1023 ? 1023 : Gc)];
                Bc = gTone[Bc < 0 ? 0 : (Bc > 1023 ? 1023 : Bc)];
                Y[k] = ((66 * Rc + 129 * Gc + 25 * Bc + 128) >> 8) + 16;
                U += ((-38 * Rc - 74 * Gc + 112 * Bc + 128) >> 8) + 128;
                V += ((112 * Rc - 94 * Gc - 18 * Bc + 128) >> 8) + 128;
            }
            o[0] = (UCHAR)Y[0]; o[1] = (UCHAR)(U / 2); o[2] = (UCHAR)Y[1]; o[3] = (UCHAR)(V / 2);
            o += 4;
        }
    }
    S->Sharp = (ULONG)(SharpSum / 64);
}

/* ------------------------------------------------------------------ the worker */

static PETHREAD gThread;
static volatile LONG gStop;
static ULONG gLines = 16384, gGain = 64;     /* exposure: lines, gain/16 */

static VOID
Publish (ULONG Which)
{
    KIRQL Irql;
    KeAcquireSpinLock (&gOutLock, &Irql);
    gOutReady = (LONG)Which;
    KeReleaseSpinLock (&gOutLock, Irql);
}

static VOID
AutoExposure (const STATS *S)
{
    if (S->N == 0) return;
    ULONG Mean = S->Sum[1] * 4 / S->N;                          /* green, 10-bit above black */
    ULONG c = 0, p99 = 0;
    for (ULONG i = 0; i < 64; i++) { c += S->Hist[i]; if (c >= S->N - S->N / 100) { p99 = i * 16; break; } }
    ULONG Scale = Mean ? (120 * 256) / Mean : 1024;
    if (p99 && (900 * 256) / p99 < Scale) Scale = (900 * 256) / p99;
    if (Scale > 2048) Scale = 2048;
    if (Scale < 32) Scale = 32;
    if (Scale > 230 && Scale < 285) return;                     /* within 10 %: leave it */
    Scale = (Scale + 256) / 2;                                  /* half way: no pumping */
    ULONG64 Want = (ULONG64)gLines * gGain * Scale / 256;
    ULONG64 L = Want / 16;
    if (L <= 22400) { gLines = (ULONG)(L < 8 ? 8 : L); gGain = 16; }
    else { gLines = 22400; gGain = (ULONG)(Want / 22400); if (gGain > 256) gGain = 256; if (gGain < 16) gGain = 16; }
    SenExposure (gLines, gGain);
}

static VOID
AutoWhite (const STATS *S)
{
    if (S->Edge[0] == 0 || S->Edge[2] == 0) return;
    /* grey edge: sqrt(mean edge^2) per channel; gain = G / channel, kept to real lights, smoothed */
    LONG64 r = (LONG64)S->Edge[0], g = (LONG64)S->Edge[1], b = (LONG64)S->Edge[2];
    LONG wr, wb;
    /* sqrt ratio without floats: compare squares */
    LONG lo = 154, hi = 717;                                    /* 0.6 .. 2.8 */
    while (lo < hi) { LONG m = (lo + hi + 1) / 2; if ((LONG64)m * m * r <= (LONG64)256 * 256 * g) lo = m; else hi = m - 1; }
    wr = lo;
    lo = 154; hi = 717;
    while (lo < hi) { LONG m = (lo + hi + 1) / 2; if ((LONG64)m * m * b <= (LONG64)256 * 256 * g) lo = m; else hi = m - 1; }
    wb = lo;
    gWbR = (gWbR * 7 + wr) / 8;
    gWbB = (gWbB * 7 + wb) / 8;
}

static BOOLEAN
StartSensor (VOID)
{
    USHORT Id = 0;
    GpioOut (GPM22, 0, 0);                                      /* reset low */
    Us (1000);
    /* MCLK0: OSCCLK 26 MHz, divide by 1, gate on, gpc0-0 = CIS_CLK0 */
    W32 (CMU_TOP + 0x1018, R32 (CMU_TOP + 0x1018) & ~1u);
    W32 (CMU_TOP + 0x1814, R32 (CMU_TOP + 0x1814) & ~0x1Fu);
    W32 (CMU_TOP + 0x201C, R32 (CMU_TOP + 0x201C) | (1u << 21) | (1u << 20));
    W32 (PERIC1 + 0xA0, (R32 (PERIC1 + 0xA0) & ~0xFu) | 2);
    Us (1500);
    GpioOut (GPM22, 0, 1);                                      /* reset high */
    Ms (10);
    gI2cBank = PERIC0; gScl = 6; gSda = 7;
    I2cLine (gScl, TRUE);
    I2cLine (gSda, TRUE);
    BOOLEAN Ok = SenR16 (0x0000, &Id);
    Stat (L"SensorId", Ok ? Id : 0xFFFFFFFF);
    if (!Ok || Id != 0x20CD) return FALSE;
    StatText (L"Phase", L"sending the sensor tables");
    if (!SenApply (m2ldGlobalA3, ARRAYSIZE (m2ldGlobalA3) / 2) || !SenApply (m2ld2016x1512, ARRAYSIZE (m2ld2016x1512) / 2)) {
        StatText (L"Phase", L"the sensor refused its tables");
        return FALSE;
    }
    return TRUE;
}

static VOID
StopSensor (VOID)
{
    SenStream (FALSE);
    AfMove (80); Ms (30); AfMove (8); Ms (30); AfW (0x02, 0x20);   /* Samsung's soft landing, then sleep */
    GpioOut (GPM22, 0, 0);
    W32 (PERIC1 + 0xA0, R32 (PERIC1 + 0xA0) & ~0xFu);
    W32 (CMU_TOP + 0x201C, R32 (CMU_TOP + 0x201C) & ~((1u << 21) | (1u << 20)));
}

static BOOLEAN
StartStream (UCHAR Settle)
{
    SenStream (FALSE);
    Ms (40);
    RxSetup (Settle);
    for (ULONG b = 0; b < NBUF; b++) MarkTail (b);
    W32 (CSIS + 0x14, R32 (CSIS + 0x14));
    W32 (CSIS + 0x1C, R32 (CSIS + 0x1C));
    DmaArm ();
    SenExposure (gLines, gGain);
    SenStream (TRUE);
    return TRUE;
}

static VOID
Worker (PVOID Ctx)
{
    UNREFERENCED_PARAMETER (Ctx);
    STATS S;
    ULONG Frames = 0, Bad = 0, Restarts = 0, Out = 0, Last = NBUF - 1, Settle = 7;
    ULONG AfState = 0, AfPos = 0, AfBest = 250, AfBestSharp = 0, AfWait = 0, AfLo = 0, AfHi = 480, AfStep = 40;
    BOOLEAN Streaming = FALSE;

    ExSetTimerResolution (10000, TRUE);                         /* 1 ms sleeps */
    StatText (L"Phase", L"waking the sensor");
    gMux = R32 (CMU_TOP + 0x104C);
    gDiv = R32 (CMU_TOP + 0x1848);
    if (!(R32 (PMU + 0x1D84) & 1)) {
        StatText (L"Phase", L"the camera domain is off: boot with Probe-Wifi.ps1 -Mode boot -Cam");
        goto Out;
    }
    if (!StartSensor ()) {
        if (R32 (PMU + 0x1D84) & 1) StatText (L"Phase", L"the sensor does not answer");
        goto Out;
    }
    /* the CSIS bus clock as Samsung's capture has it, the CSIS Q-channel, the MIPI PHY isolation */
    W32 (CMU_TOP + 0x104C, (gMux & ~3u) | 1);
    Wait (CMU_TOP + 0x104C, 1u << 16, 0, 1000);
    W32 (CMU_TOP + 0x1848, gDiv & ~15u);
    Wait (CMU_TOP + 0x1848, 1u << 16, 0, 1000);
    gQch = R32 (CMU_CSIS + 0x3060);
    W32 (CMU_CSIS + 0x3060, (gQch & ~7u) | 1);
    W32 (PMU + 0x730, R32 (PMU + 0x730) | 1);
    gCsi4 = R32 (CSIS + 4); gCsi8 = R32 (CSIS + 8); gCsi704 = R32 (CSIS + 0x704);
    gCsi600 = R32 (CSIS + 0x600); gCsi690 = R32 (CSIS + 0x690); gSys = R32 (SYSREG);
    if ((R32 (0x17110000) & 3) || (R32 (0x17140000) & 3) || ((R32 (VC) | R32 (VC + 0x90)) & 1)) {
        StatText (L"Phase", L"a camera SysMMU translates or the DMA is busy");
        goto Out;
    }
    /* the lens: standby, active at Samsung's first position */
    AfW (0x02, 0x40); Us (2000); AfMove (250); AfW (0x02, 0x00);
    Streaming = StartStream ((UCHAR)Settle);
    StatText (L"Phase", L"streaming");

    while (!gStop) {
        Ms (2);
        ULONG Irq = R32 (CMN + 8);
        if (Irq) W32 (CMN + 8, Irq);
        if (Irq & (1u << 12)) Stat (L"DmaErrors", Irq);
        /* the newest written buffer after Last */
        LONG Got = -1;
        for (ULONG i = 1; i <= NBUF; i++) {
            ULONG b = (Last + i) % NBUF;
            if (TailWritten (b)) Got = (LONG)b;
        }
        if (Got < 0) continue;
        Last = (ULONG)Got;
        Frames++;
        if (TrioDropout (gBuf[Got])) {
            for (ULONG b = 0; b < NBUF; b++) MarkTail (b);
            if (++Bad >= 3) {                                   /* a trio never locked: set the link up again */
                DmaStop ();
                Settle = (Settle == 7) ? 8 : 7;
                StartStream ((UCHAR)Settle);
                Stat (L"Restarts", ++Restarts);
                Bad = 0;
            }
            continue;
        }
        Bad = 0;
        for (ULONG b = 0; b < NBUF; b++) if (b != (ULONG)Got) MarkTail (b);
        Develop (gBuf[Got], gOut[Out], &S);
        MarkTail ((ULONG)Got);
        Publish (Out);
        Out ^= 1;
        if ((Frames % 3) == 0 && AfState != 1) AutoExposure (&S);
        AutoWhite (&S);
        /* autofocus once the exposure has had a second: sweep 0..480 by 40, then +-32 by 8 */
        if (AfState == 0 && Frames > 30) { AfState = 1; AfPos = AfLo; AfMove (AfPos); AfWait = 2; }
        else if (AfState == 1) {
            if (AfWait) { AfWait--; }
            else {
                if (S.Sharp > AfBestSharp) { AfBestSharp = S.Sharp; AfBest = AfPos; }
                AfPos += AfStep;
                if (AfPos > AfHi) {
                    if (AfStep == 40) { AfStep = 8; AfLo = AfBest > 32 ? AfBest - 32 : 0; AfHi = AfBest + 32; AfPos = AfLo; }
                    else { AfState = 2; AfMove (AfBest); Stat (L"AfLens", AfBest); Stat (L"AfSharp", AfBestSharp); continue; }
                }
                AfMove (AfPos); AfWait = 2;
            }
        }
        if ((Frames % 30) == 0) {
            Stat (L"Frames", Frames); Stat (L"ExposureLines", gLines); Stat (L"Gain16", gGain);
            Stat (L"WbR256", (ULONG)gWbR); Stat (L"WbB256", (ULONG)gWbB); Stat (L"Sharpness", S.Sharp);
        }
    }

Out:
    if (Streaming) DmaStop ();
    StopSensor ();
    W32 (CSIS + 4, R32 (CSIS + 4) & ~1u);
    if (gQch) W32 (CMU_CSIS + 0x3060, gQch);
    W32 (CMU_TOP + 0x1848, gDiv);
    W32 (CMU_TOP + 0x104C, gMux);
    Stat (L"Frames", Frames);
    StatText (L"Phase", gStop ? L"stopped" : L"failed (see Phase before)");
    ExSetTimerResolution (0, FALSE);
    PsTerminateSystemThread (STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ interface */

VOID
R8sCamLog (PCWSTR Name, ULONG Value)
{
    if (KeGetCurrentIrql () == PASSIVE_LEVEL) Stat (Name, Value);
}

NTSTATUS
R8sCamHwInit (VOID)
{
    PHYSICAL_ADDRESS Lo = { 0 }, Hi, Skip = { 0 };
    Hi.QuadPart = 0xFFFFFFFF;
    KeInitializeSpinLock (&gOutLock);
    (void)RtlCreateRegistryKey (RTL_REGISTRY_SERVICES, L"r8scam\\Status");
    for (ULONG i = 0; i < ARRAYSIZE (gMap); i++) {
        PHYSICAL_ADDRESS pa; pa.QuadPart = (LONGLONG)gMap[i].Pa;
        gMap[i].Va = (volatile UCHAR *)MmMapIoSpaceEx (pa, gMap[i].Len, PAGE_READWRITE | PAGE_NOCACHE);
        if (gMap[i].Va == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    }
    for (ULONG b = 0; b < NBUF; b++) {
        gBuf[b] = (PUCHAR)MmAllocateContiguousMemorySpecifyCache (RAW_SIZE, Lo, Hi, Skip, MmWriteCombined);
        if (gBuf[b] == NULL) return STATUS_INSUFFICIENT_RESOURCES;
        gBufPa[b] = MmGetPhysicalAddress (gBuf[b]);
    }
    for (ULONG o = 0; o < 2; o++) {
        gOut[o] = (PUCHAR)ExAllocatePool2 (POOL_FLAG_NON_PAGED, R8SCAM_OUT_W * R8SCAM_OUT_H * 2, 'maCr');
        if (gOut[o] == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    }
    BuildTables ();
    StatText (L"Phase", L"loaded");
    return STATUS_SUCCESS;
}

VOID
R8sCamHwDone (VOID)
{
    R8sCamStop ();
    for (ULONG i = 0; i < ARRAYSIZE (gMap); i++) {
        if (gMap[i].Va) { MmUnmapIoSpace ((PVOID)gMap[i].Va, gMap[i].Len); gMap[i].Va = NULL; }
    }
    for (ULONG b = 0; b < NBUF; b++) if (gBuf[b]) { MmFreeContiguousMemory (gBuf[b]); gBuf[b] = NULL; }
    for (ULONG o = 0; o < 2; o++) if (gOut[o]) { ExFreePoolWithTag (gOut[o], 'maCr'); gOut[o] = NULL; }
}

NTSTATUS
R8sCamStart (VOID)
{
    HANDLE h;
    if (gThread != NULL) return STATUS_SUCCESS;
    if (gBuf[0] == NULL) return STATUS_DEVICE_NOT_READY;
    gStop = 0;
    gOutReady = -1;
    NTSTATUS st = PsCreateSystemThread (&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, Worker, NULL);
    if (!NT_SUCCESS (st)) return st;
    st = ObReferenceObjectByHandle (h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&gThread, NULL);
    ZwClose (h);
    return st;
}

VOID
R8sCamStop (VOID)
{
    if (gThread == NULL) return;
    InterlockedExchange (&gStop, 1);
    KeWaitForSingleObject (gThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject (gThread);
    gThread = NULL;
}

BOOLEAN
R8sCamCopyFrame (PUCHAR Dst, ULONG Width, ULONG Height, ULONG Stride)
{
    KIRQL Irql;
    if (Width != R8SCAM_OUT_W || Height != R8SCAM_OUT_H) return FALSE;
    KeAcquireSpinLock (&gOutLock, &Irql);
    LONG w = gOutReady;
    if (w < 0) {
        for (ULONG y = 0; y < Height; y++) {
            PUCHAR d = Dst + (ULONG64)y * Stride;
            for (ULONG x = 0; x < Width * 2; x += 2) { d[x] = 64; d[x + 1] = 128; }
        }
    } else {
        for (ULONG y = 0; y < Height; y++) {
            RtlCopyMemory (Dst + (ULONG64)y * Stride, gOut[w] + (ULONG64)y * Width * 2, Width * 2);
        }
    }
    KeReleaseSpinLock (&gOutLock, Irql);
    return TRUE;
}
