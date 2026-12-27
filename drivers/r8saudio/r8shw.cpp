/*
 * r8saudio hardware: see r8shw.h. Register values and the amplifier setup are the ones R8sProbe's "sndtest"
 * played the S20 FE's speakers with (from Jesvi-iOS's redwood_exynos_sound.c, snd_samsung=1).
 */
#include <ntddk.h>
#include "r8shw.h"

#define PMU_PHYS        0x15860000ULL
#define CMU_PHYS        0x18C00000ULL
#define ABOX_PHYS       0x18C50000ULL
#define MMU_PHYS        0x18E50000ULL
#define PERIC0_PHYS     0x10430000ULL
#define PERIC1_PHYS     0x10730000ULL

#define RDMA(o)         (0x1300 + (o))          /* RDMA3 */
#define UAIF_CTRL0      0x520
#define UAIF_CTRL1      0x524
#define GPP4            0x080                   /* PERIC0: amp I2C SCL gpp4-2, SDA gpp4-3 */
#define GPB1            0x100                   /* PERIC1: aud-i2s2 gpb1-0..3 */
#define GPB2            0x120                   /* PERIC1: amp resets gpb2-4 (0x41), gpb2-5 (0x40) */
#define I2C_SCL         2
#define I2C_SDA         3

/* Amplifiers 24 dB under their full level: no speaker protection firmware here (Cirrus's DSP is not loaded). */
#define AMP_BELOW       (24 * 8)

static volatile UCHAR *gPmu, *gCmu, *gAbox, *gMmu, *gPeric0, *gPeric1;
static BOOLEAN gReady, gAmpOk[2], gRunning;
static const UCHAR gAmpAddr[2] = { 0x41, 0x40 };       /* top (slot 0), bottom (slot 1) */
static const ULONG gAmpReset[2] = { 4, 5 };
static FAST_MUTEX gLock;
static LONG gVolume;                    /* Windows' level, 1/65536 dB */
static BOOLEAN gMute;

/* the amplifiers' digital volume (1/8 dB two's complement in 13:3; 0x400 mute) for Windows' level, under our cap */
static ULONG AmpVolReg(VOID)
{
    LONG below = AMP_BELOW + (LONG)((-(LONGLONG)gVolume * 8) / 65536);

    if (gMute || below >= 816) {
        return 0x400;
    }
    return (ULONG)(-below) & 0x7FF;
}

static ULONG Rd(volatile UCHAR *b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID Wr(volatile UCHAR *b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static const USHORT gAboxOff[] = {
    0x0038, 0x0044, 0x0200, 0x0204, 0x0208, 0x020c, 0x0210, 0x0214, 0x0218, 0x021c, 0x0220, 0x0224, 0x0228, 0x022c,
    0x0230, 0x0234, 0x0238, 0x023c, 0x0240, 0x0244, 0x0248, 0x024c, 0x0250, 0x0254, 0x0258, 0x025c, 0x0260, 0x0264,
    0x0268, 0x026c, 0x0280, 0x0284, 0x0288, 0x028c, 0x0290, 0x0294, 0x0298, 0x029c, 0x02a0, 0x02b0, 0x02b4, 0x02b8,
    0x0300, 0x0304, 0x030c, 0x0310, 0x0328, 0x032c, 0x0330, 0x0334, 0x0338, 0x034c, 0x0350, 0x0354, 0x0358, 0x2710,
    0x2714, 0x2718, 0x271c, 0x2700
};
static const ULONG gAboxVal[] = {
    0x00000010, 0x00000140, 0x03020202, 0x0000001b, 0x00000000, 0x00000000, 0x72100000, 0xffff3654, 0x02020202,
    0x02000202, 0x02000000, 0x02000200, 0x02000400, 0x00800600, 0x02000800, 0x02000a00, 0x02000c00, 0x02000e00,
    0x02001000, 0x02001200, 0x02001400, 0x02001600, 0x02c01800, 0x01a01ac0, 0x01a01c60, 0x01101e00, 0x02c02000,
    0x01a022c0, 0x01a02460, 0x01102600, 0x00802800, 0x02002a00, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00010008, 0x20010101, 0x01010101, 0x01010101, 0x00000000, 0x00000948, 0x00000000,
    0x00732100, 0x02000000, 0x02000200, 0x02000400, 0x02000600, 0x02000800, 0x02c00a00, 0x01a00cc0, 0x01a00e60,
    0x01901000, 0x00010000, 0x00000ccc, 0x00010000, 0x00000ccc, 0x9bb000fc
};

static const struct { ULONG Reg; UCHAR Shift, Size; } gOtpMap[99] = {
    {0x02030,0,4}, {0x02030,7,1}, {0x0208c,24,6}, {0x02090,14,4}, {0x02090,10,4}, {0x0300c,11,4}, {0x0394c,23,2}, {0x03950,0,7},
    {0x03950,8,7}, {0x03950,16,8}, {0x03950,24,8}, {0x03954,0,7}, {0x03954,8,7}, {0x03954,16,8}, {0x03954,24,8}, {0x03958,0,7},
    {0x03958,8,7}, {0x03958,16,8}, {0x03958,24,8}, {0x0395c,0,7}, {0x0395c,8,7}, {0x0395c,16,8}, {0x0395c,24,8}, {0x0416c,0,8},
    {0x04160,0,7}, {0x0416c,8,8}, {0x04160,16,10}, {0x0416c,16,12}, {0x0416c,28,1}, {0x04170,0,6}, {0x04170,6,1}, {0x04170,8,6},
    {0x04170,14,1}, {0x04170,16,9}, {0x04360,0,5}, {0x04360,6,9}, {0x04448,0,8}, {0x04448,8,8}, {0x04448,16,8}, {0x04448,24,8},
    {0x0444c,0,3}, {0x06e30,0,5}, {0x06e30,8,5}, {0x06e30,16,5}, {0x06e30,24,5}, {0x06e34,0,5}, {0x06e34,8,5}, {0x06e34,16,5},
    {0x06e34,24,5}, {0x06e38,0,5}, {0x06e38,8,5}, {0x06e38,16,5}, {0x06e38,24,5}, {0x06e3c,0,5}, {0x06e3c,8,5}, {0x06e3c,16,5},
    {0x06e3c,24,5}, {0x06e40,0,5}, {0x06e40,8,5}, {0x06e40,16,5}, {0x06e40,24,5}, {0x06e44,0,5}, {0x06e48,0,10}, {0x06e48,10,10},
    {0x06e48,20,10}, {0x06e4c,0,10}, {0x06e4c,10,10}, {0x06e4c,20,10}, {0x06e50,0,10}, {0x06e50,10,10}, {0x06e50,20,10}, {0x06e54,0,10},
    {0x06e54,10,10}, {0x06e54,20,10}, {0x06e58,0,10}, {0x06e58,10,10}, {0x06e58,20,10}, {0x06e5c,0,10}, {0x06e5c,10,10}, {0x06e5c,20,10},
    {0x06e60,0,10}, {0x06e60,10,10}, {0x06e60,20,10}, {0x06e64,0,10}, {0x07418,7,5}, {0x0741c,0,5}, {0x0741c,11,4}, {0x0741c,19,4},
    {0x07434,17,1}, {0x07434,18,7}, {0x07068,0,9}, {0x0410c,7,1}, {0x0400c,0,7}, {0x04000,11,1}, {0x17040,0,8}, {0x17040,8,8},
    {0x17040,16,8}, {0x17040,24,8}, {0x17044,0,24},
};

/* ---- bit-banged I2C on gpp4-2/3: a line is let go (input; the pull-up raises it) or pulled low ---- */

static VOID I2cLine(ULONG Pin, BOOLEAN High)
{
    if (High) {
        Wr(gPeric0, GPP4, Rd(gPeric0, GPP4) & ~(0xFUL << (Pin * 4)));
    } else {
        Wr(gPeric0, GPP4 + 4, Rd(gPeric0, GPP4 + 4) & ~(1UL << Pin));
        Wr(gPeric0, GPP4, (Rd(gPeric0, GPP4) & ~(0xFUL << (Pin * 4))) | (1UL << (Pin * 4)));
    }
    KeStallExecutionProcessor(5);
}
static BOOLEAN I2cSda(VOID) { return (Rd(gPeric0, GPP4 + 4) >> I2C_SDA) & 1; }
static VOID I2cStart(VOID) { I2cLine(I2C_SDA, TRUE); I2cLine(I2C_SCL, TRUE); I2cLine(I2C_SDA, FALSE); I2cLine(I2C_SCL, FALSE); }
static VOID I2cStop(VOID) { I2cLine(I2C_SDA, FALSE); I2cLine(I2C_SCL, TRUE); I2cLine(I2C_SDA, TRUE); }
static BOOLEAN I2cByte(UCHAR B)
{
    BOOLEAN ack;
    for (ULONG i = 0; i < 8; i++) {
        I2cLine(I2C_SDA, (B & 0x80) != 0);
        I2cLine(I2C_SCL, TRUE);
        I2cLine(I2C_SCL, FALSE);
        B = (UCHAR)(B << 1);
    }
    I2cLine(I2C_SDA, TRUE);
    I2cLine(I2C_SCL, TRUE);
    ack = !I2cSda();
    I2cLine(I2C_SCL, FALSE);
    return ack;
}
static UCHAR I2cRead(BOOLEAN Last)
{
    UCHAR b = 0;
    I2cLine(I2C_SDA, TRUE);
    for (ULONG i = 0; i < 8; i++) {
        I2cLine(I2C_SCL, TRUE);
        b = (UCHAR)((b << 1) | (I2cSda() ? 1 : 0));
        I2cLine(I2C_SCL, FALSE);
    }
    I2cLine(I2C_SDA, Last);
    I2cLine(I2C_SCL, TRUE);
    I2cLine(I2C_SCL, FALSE);
    I2cLine(I2C_SDA, TRUE);
    return b;
}

static BOOLEAN AmpWrite(UCHAR A, ULONG Reg, ULONG Val)
{
    UCHAR b[8] = { (UCHAR)(Reg >> 24), (UCHAR)(Reg >> 16), (UCHAR)(Reg >> 8), (UCHAR)Reg,
                   (UCHAR)(Val >> 24), (UCHAR)(Val >> 16), (UCHAR)(Val >> 8), (UCHAR)Val };
    BOOLEAN ok;
    I2cStart();
    ok = I2cByte((UCHAR)(A << 1));
    for (ULONG i = 0; ok && i < 8; i++) {
        ok = I2cByte(b[i]);
    }
    I2cStop();
    return ok;
}
static BOOLEAN AmpRead(UCHAR A, ULONG Reg, ULONG *Val)
{
    ULONG v = 0;
    BOOLEAN ok;
    I2cStart();
    ok = I2cByte((UCHAR)(A << 1)) && I2cByte((UCHAR)(Reg >> 24)) && I2cByte((UCHAR)(Reg >> 16)) &&
         I2cByte((UCHAR)(Reg >> 8)) && I2cByte((UCHAR)Reg);
    if (ok) {
        I2cStart();
        ok = I2cByte((UCHAR)((A << 1) | 1));
        for (ULONG i = 0; ok && i < 4; i++) {
            v = (v << 8) | I2cRead(i == 3);
        }
    }
    I2cStop();
    *Val = v;
    return ok;
}
static BOOLEAN AmpUpd(UCHAR A, ULONG Reg, ULONG Mask, ULONG Val)
{
    ULONG old;
    return AmpRead(A, Reg, &old) && AmpWrite(A, Reg, (old & ~Mask) | (Val & Mask));
}
static VOID AmpKey(UCHAR A, BOOLEAN Unlock)
{
    AmpWrite(A, 0x40, Unlock ? 0x5555 : 0xCCCC);
    AmpWrite(A, 0x40, Unlock ? 0xAAAA : 0x3333);
}
static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)Ms * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static BOOLEAN AmpOtp(UCHAR A)
{
    ULONG mem[32], id = 0, bit = 16, word = 2;

    AmpKey(A, TRUE);
    if (!AmpRead(A, 0x10, &id)) {
        return FALSE;
    }
    for (ULONG i = 0; i < 32; i++) {
        if (!AmpRead(A, 0x400 + 4 * i, &mem[i])) {
            return FALSE;
        }
    }
    id &= 0xF;
    if ((mem[1] & 0xFFFFFFFE) != 0x1500 || (mem[2] & 0xFFFF) != 0x300 || id < 1 || id > 3) {
        AmpKey(A, FALSE);
        return FALSE;
    }
    for (ULONG i = 0; i < 99; i++) {
        ULONG size = gOtpMap[i].Size, value;
        if (bit + size - 1 >= 32) {
            value = (mem[word] >> bit) & ((1UL << (32 - bit)) - 1);
            word++;
            value |= (mem[word] & ((1UL << (bit + size - 32)) - 1)) << (32 - bit);
            bit += size - 32;
        } else {
            value = (mem[word] >> bit) & ((1UL << size) - 1);
            bit += size;
        }
        if (bit == 32) {
            bit = 0;
            word++;
        }
        if (gOtpMap[i].Reg != 0 && !(id == 1 && i == 93)) {
            ULONG mask = ((1UL << size) - 1) << gOtpMap[i].Shift;
            if (!AmpUpd(A, gOtpMap[i].Reg, mask, value << gOtpMap[i].Shift)) {
                AmpKey(A, FALSE);
                return FALSE;
            }
        }
    }
    AmpKey(A, FALSE);
    return TRUE;
}

/* identified, trimmed, set up for UAIF2 (slave, DSP_A, 32-bit slots, 24 bits, 48 kHz, SCLK 6.144 MHz); muted, powered down */
static BOOLEAN AmpPrepare(UCHAR A, ULONG Slot)
{
    ULONG devid = 0, revid = 0, st = 0;

    if (!AmpRead(A, 0x0, &devid) || !AmpRead(A, 0x4, &revid) || devid != (((revid & 0xF) % 2) ? 0x35B40UL : 0x35A40UL)) {
        return FALSE;
    }
    AmpWrite(A, 0x10110, 0x7FFCFE3F);
    if (revid == 0xA0) {
        AmpKey(A, TRUE);
        AmpWrite(A, 0x3854, 0x05180240);
        AmpWrite(A, 0x7418, 0x9091A1C8);
        AmpWrite(A, 0x3014, 0x0200EE0E);
        AmpWrite(A, 0x381C, 0x00000051);
        AmpWrite(A, 0x0054, 0x00000004);
        AmpWrite(A, 0x10318, 0);
        AmpWrite(A, 0x10B18, 0);
        AmpKey(A, FALSE);
    }
    for (ULONG i = 0; i < 100; i++) {
        if (AmpRead(A, 0x1001C, &st) && (st & 2)) {
            break;
        }
        SleepMs(1);
    }
    if (!(st & 2) || !AmpOtp(A)) {
        return FALSE;
    }
    AmpUpd(A, 0x480C, 0x3, 0x3);
    AmpUpd(A, 0x3808, 0x7F, ((4100 - 1600) / 50) + 0x10);
    AmpUpd(A, 0x4808, 0xFF000000 | 0x0700 | 0x40 | 0x10 | 0x04 | 0x01, 32UL << 24);
    AmpUpd(A, 0x4840, 0x3F, 24);
    AmpUpd(A, 0x4820, 0x3F3F, Slot | ((Slot ^ 1) << 8));
    AmpUpd(A, 0x2C0C, 0x1F, 0x03);
    AmpUpd(A, 0x4804, 0x3F, 0x28);
    AmpUpd(A, 0x2C04, 0x0800, 0x0800);
    AmpUpd(A, 0x2C04, 0x07E0, 0x28UL << 5);
    AmpUpd(A, 0x2C04, 0x0010, 0);
    AmpUpd(A, 0x2C04, 0x0007, 0);
    AmpUpd(A, 0x2C04, 0x0800, 0);
    AmpUpd(A, 0x2C04, 0x0010, 0x0010);
    AmpWrite(A, 0x4C00, 0x08);
    AmpUpd(A, 0x6000, 0x7FFUL << 3, 0x400UL << 3);
    AmpUpd(A, 0x4800, 1UL << 16, 1UL << 16);
    return TRUE;
}

static VOID AmpUp(UCHAR A)
{
    ULONG st = 0;
    AmpWrite(A, 0x40, 0x55);
    AmpWrite(A, 0x40, 0xAA);
    AmpWrite(A, 0x2084, 0x002F1AA0);
    AmpWrite(A, 0x40, 0xCC);
    AmpWrite(A, 0x40, 0x33);
    AmpUpd(A, 0x2014, 1, 1);
    for (ULONG t = 0; t < 20; t++) {
        if (AmpRead(A, 0x10010, &st) && (st & (0x01000000 | 0x800281C0))) {
            break;
        }
        SleepMs(1);
    }
    AmpWrite(A, 0x10010, 0x01000000);
    if ((st & 0x01000000) && !(st & 0x800281C0)) {
        AmpUpd(A, 0x6000, 0x7FFUL << 3, AmpVolReg() << 3);
    }
}

static VOID AmpDown(UCHAR A)
{
    ULONG st = 0;
    AmpUpd(A, 0x6000, 0x7FFUL << 3, 0x400UL << 3);
    AmpUpd(A, 0x2014, 1, 0);
    for (ULONG t = 0; t < 20; t++) {
        if (AmpRead(A, 0x10010, &st) && (st & 0x00800000)) {
            break;
        }
        SleepMs(1);
    }
    AmpWrite(A, 0x10010, 0x00800000);
    AmpWrite(A, 0x40, 0x55);
    AmpWrite(A, 0x40, 0xAA);
    AmpWrite(A, 0x2084, 0x002F1AA3);
    AmpWrite(A, 0x40, 0xCC);
    AmpWrite(A, 0x40, 0x33);
}

static VOID SetReg(PDEVICE_OBJECT Pdo, PCWSTR Name, ULONG Value)
{
    HANDLE key;
    UNICODE_STRING n;

    if (Pdo == NULL || !NT_SUCCESS(IoOpenDeviceRegistryKey(Pdo, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, &key))) {
        return;
    }
    RtlInitUnicodeString(&n, Name);
    ZwSetValueKey(key, &n, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(key);
}

static volatile UCHAR *Map(ULONGLONG Phys, SIZE_T Size)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)Phys;
    return (volatile UCHAR *)MmMapIoSpaceEx(pa, Size, PAGE_READWRITE | PAGE_NOCACHE);
}

NTSTATUS R8sHwInit(_In_opt_ PDEVICE_OBJECT Pdo)
{
    ULONG i;

    ExInitializeFastMutex(&gLock);
    gPmu = Map(PMU_PHYS, 0x4000);
    gCmu = Map(CMU_PHYS, 0x4000);
    gAbox = Map(ABOX_PHYS, 0x5000);     /* to the capture side: WDMA4 0x3400, ASRC 0x4000 */
    gMmu = Map(MMU_PHYS, 0x9000);
    gPeric0 = Map(PERIC0_PHYS, 0x1000);
    gPeric1 = Map(PERIC1_PHYS, 0x1000);
    if (!gPmu || !gCmu || !gAbox || !gMmu || !gPeric0 || !gPeric1) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    /* pd-aud must be on (the UEFI's job, with its SMC): touching ABOX with it off would hang. */
    SetReg(Pdo, L"PdAudStatus", Rd(gPmu, 0x1904));
    SetReg(Pdo, L"PllAud0Con3", Rd(gCmu, 0x10C));
    if (!(Rd(gPmu, 0x1904) & 1) || !(Rd(gCmu, 0x10C) & (1UL << 29))) {
        SetReg(Pdo, L"Ready", 0);
        return STATUS_SUCCESS;          /* the endpoint still appears; it plays nothing (Ready 0) */
    }

    /* ABOX: SysMMU off (the DMA reads physical addresses), DRAM on, the stock playback register set, UAIF2 */
    if ((Rd(gMmu, 0) & 7) || (Rd(gMmu, 0x8000) & 1)) {
        Wr(gMmu, 0x8000, 0);
        Wr(gMmu, 0, 0);
    }
    Wr(gAbox, 0x10, 1);
    for (i = 0; i < 1000 && !(Rd(gAbox, 0x14) & 1); i++) {
        KeStallExecutionProcessor(10);
    }
    Wr(gAbox, RDMA(0), Rd(gAbox, RDMA(0)) & ~1UL);
    Wr(gAbox, UAIF_CTRL0, Rd(gAbox, UAIF_CTRL0) & ~1UL);
    for (i = 0; i < ARRAYSIZE(gAboxOff); i++) {
        Wr(gAbox, gAboxOff[i], gAboxVal[i]);
    }
    Wr(gAbox, 0x290, 0);
    Wr(gAbox, 0x40, (Rd(gAbox, 0x40) & ~(0xFUL << 8)) | (1UL << 8));
    Wr(gCmu, 0x1834, (Rd(gCmu, 0x1834) & ~0x1FFUL) | 11);              /* UAIF2 6.144 MHz */
    for (i = 0; i < 100 && (Rd(gCmu, 0x1834) & (1UL << 16)); i++) {
        KeStallExecutionProcessor(10);
    }
    Wr(gAbox, UAIF_CTRL0, (Rd(gAbox, UAIF_CTRL0) & ~((1UL << 2) | 1UL)) | (1UL << 2));
    Wr(gAbox, UAIF_CTRL1, 0x1BCDF7DF);
    for (i = 0; i < 4; i++) {
        Wr(gPeric1, GPB1, (Rd(gPeric1, GPB1) & ~(0xFUL << (i * 4))) | (2UL << (i * 4)));
        Wr(gPeric1, GPB1 + 8, Rd(gPeric1, GPB1 + 8) & ~(0xFUL << (i * 4)));
    }
    Wr(gAbox, RDMA(0x18), 0x800000);
    Wr(gAbox, RDMA(0x1C), 0x10000);
    Wr(gAbox, RDMA(0x24), 0x3);

    /* the amplifiers: reset pulse, then identified, trimmed, set up, muted and powered down */
    for (i = 0; i < 2; i++) {
        Wr(gPeric1, GPB2 + 4, Rd(gPeric1, GPB2 + 4) & ~(1UL << gAmpReset[i]));
        Wr(gPeric1, GPB2, (Rd(gPeric1, GPB2) & ~(0xFUL << (gAmpReset[i] * 4))) | (1UL << (gAmpReset[i] * 4)));
    }
    SleepMs(2);
    for (i = 0; i < 2; i++) {
        Wr(gPeric1, GPB2 + 4, Rd(gPeric1, GPB2 + 4) | (1UL << gAmpReset[i]));
    }
    SleepMs(3);
    I2cLine(I2C_SCL, TRUE);
    I2cLine(I2C_SDA, TRUE);
    for (ULONG tries = 0; tries < 4 && !(gAmpOk[0] && gAmpOk[1]); tries++) {
        for (i = 0; i < 2; i++) {
            if (!gAmpOk[i]) {
                gAmpOk[i] = AmpPrepare(gAmpAddr[i], i);
            }
        }
        if (!(gAmpOk[0] && gAmpOk[1])) {
            SleepMs(250 * (tries + 1));
        }
    }
    SetReg(Pdo, L"AmpTop", gAmpOk[0]);
    SetReg(Pdo, L"AmpBottom", gAmpOk[1]);
    gReady = gAmpOk[0] || gAmpOk[1];
    SetReg(Pdo, L"Ready", gReady);
    return STATUS_SUCCESS;
}

BOOLEAN R8sHwReady(VOID) { return gReady; }

VOID R8sHwStart(_In_ PHYSICAL_ADDRESS Buffer, _In_ ULONG Bytes)
{
    ULONG start = (ULONG)Buffer.QuadPart, period = Bytes / 2;

    if (!gReady || Buffer.QuadPart > 0xFFFFFFFFLL || Bytes < 64) {
        return;
    }
    ExAcquireFastMutex(&gLock);
    if (!gRunning) {
        period -= period % 16;
        Wr(gAbox, RDMA(0x00), (((1UL << 3) | 1UL) << 8) | (4UL << 19));    /* 16-bit stereo, burst 4, off */
        Wr(gAbox, RDMA(0x08), start);
        Wr(gAbox, RDMA(0x0C), start + Bytes);
        Wr(gAbox, RDMA(0x10), period > 4096 ? 4096 : period);
        Wr(gAbox, RDMA(0x14), start);
        Wr(gAbox, UAIF_CTRL0, Rd(gAbox, UAIF_CTRL0) | 1);
        Wr(gAbox, RDMA(0x00), Rd(gAbox, RDMA(0x00)) | 1);
        for (ULONG i = 0; i < 2; i++) {
            if (gAmpOk[i]) {
                AmpUp(gAmpAddr[i]);
            }
        }
        gRunning = TRUE;
    }
    ExReleaseFastMutex(&gLock);
}

VOID R8sHwStop(VOID)
{
    if (!gReady) {
        return;
    }
    ExAcquireFastMutex(&gLock);
    if (gRunning) {
        for (ULONG i = 0; i < 2; i++) {
            if (gAmpOk[i]) {
                AmpDown(gAmpAddr[i]);
            }
        }
        Wr(gAbox, RDMA(0x00), Rd(gAbox, RDMA(0x00)) & ~1UL);
        Wr(gAbox, UAIF_CTRL0, Rd(gAbox, UAIF_CTRL0) & ~1UL);
        gRunning = FALSE;
    }
    ExReleaseFastMutex(&gLock);
}

ULONG R8sHwPosition(_In_ ULONG Bytes)
{
    ULONG st;

    if (!gRunning || Bytes == 0) {
        return 0;
    }
    st = Rd(gAbox, RDMA(0x30));
    return (((((st >> 12) & 0xFFFF) << 4) + (st & 0xFFF)) % Bytes);
}

static VOID ApplyVolume(VOID)
{
    if (!gReady || KeGetCurrentIrql() > APC_LEVEL) {
        return;
    }
    ExAcquireFastMutex(&gLock);
    if (gRunning) {
        for (ULONG i = 0; i < 2; i++) {
            if (gAmpOk[i]) {
                AmpUpd(gAmpAddr[i], 0x6000, 0x7FFUL << 3, AmpVolReg() << 3);
            }
        }
    }
    ExReleaseFastMutex(&gLock);
}

VOID R8sHwSetVolume(_In_ LONG Volume)
{
    if (Volume > 0) {
        Volume = 0;
    }
    if (Volume != gVolume) {
        gVolume = Volume;
        ApplyVolume();
    }
}

VOID R8sHwSetMute(_In_ BOOLEAN Mute)
{
    if (Mute != gMute) {
        gMute = Mute;
        ApplyVolume();
    }
}


/* ---------------------------------------------------------------------------------------------------------------
 * The built-in microphone: Jesvi-iOS's S20 path (redwood_exynos_sound.c: mic.slif, mic.cap, exynos_mic_start_path;
 * docs/devices/x1slte/audio.md), which the S20 FE shares: DMIC1 -> VTS's DMIC_AUD0 (0x15350000) -> its serial LIF
 * (0x15340000) -> ABOX UAIF6 -> NSRC4 -> WDMA4. The UEFI's "micpower" (Probe-Wifi.ps1 -Mic) has powered the VTS
 * domain (its SMC), its bridges and clocks and set the DMIC pins; with VTS off nothing here touches it (a VTS access
 * with its domain off hangs the bus). Jesvi's finding: all three DMIC converters must run, even with one microphone,
 * or the serial LIF delivers zeros. The hardware gives 8 channels of right-aligned signed 24 bits at 48 kHz; Windows
 * gets channel 0 (the main microphone) on both channels as 32-bit PCM.
 */
#define VTS_SYS_PHYS     0x15511000ULL
#define VTS_DMIC_PHYS    0x15350000ULL         /* DMIC_AUD0; AUD1 +0x10000, AUD2 +0x20000 */
#define VTS_SLIF_PHYS    0x15340000ULL
#define GPP4_MICBIAS     1                      /* gpp4-1: MICBIAS1 (main_micbias_1p8); 2 and 3 are the amps' I2C */
#define MIC_WDMA         0x3400
#define MIC_UAIF6_0      0x0560
#define MIC_UAIF6_1      0x0564
#define MIC_ROUTE1       0x0044
#define MIC_QCH_DIS      0x0038
#define MIC_BUF_BYTES    0x40000                 /* 256 KB: 8192 frames of 8 x 32 bits, 170 ms */
#define MIC_FRAMES       (MIC_BUF_BYTES / 32)

static const struct { USHORT Off; ULONG Val; } gMicAbox[] = {     /* Samsung's capture run, as Jesvi applies it */
    { 0x0304, 0x00000000 }, { 0x0310, 0x00032170 },
    { 0x0328, 0x02000000 }, { 0x032c, 0x02000200 }, { 0x0330, 0x02000400 }, { 0x0334, 0x02000600 },
    { 0x0338, 0x00800800 }, { 0x034c, 0x02c00a00 }, { 0x0350, 0x01a00cc0 }, { 0x0354, 0x01a00e60 },
    { 0x0358, 0x01901000 },
    { 0x4000, 0x9bb000bc }, { 0x4010, 0x00010000 }, { 0x4014, 0x00000ccc }, { 0x4018, 0x00010000 },
    { 0x401c, 0x00000ccc },
};

static volatile UCHAR *gVtsSys, *gDmic[3], *gSlif;
static volatile ULONG *gMicBuf;
static PHYSICAL_ADDRESS gMicBufPa;
static BOOLEAN gMicRunning;
static ULONG gMicSaved[ARRAYSIZE(gMicAbox)], gMicSavedRoute, gMicSavedQch, gMicSavedU0, gMicSavedU1, gMicSavedMux, gMicSavedDiv;
static ULONG gMicRd;                            /* the next ring frame Windows gets */
static LONG gMicLast;                           /* the last sample given (repeated on an underrun) */
static UCHAR gMicPart[8];                       /* a frame cut between two reads */
static ULONG gMicPartAt = 8;
static ULONG gMicUnderruns, gMicSkips;
static PDEVICE_OBJECT gMicPdo;

static VOID MicDiv(volatile UCHAR *b, ULONG Off, ULONG Ratio)
{
    Wr(b, Off, (Rd(b, Off) & ~0x1FFUL) | Ratio);
    for (ULONG i = 0; i < 100 && (Rd(b, Off) & (1UL << 16)); i++) {
        KeStallExecutionProcessor(10);
    }
}

static VOID MicOpen(volatile UCHAR *b, ULONG Off)
{
    ULONG was = Rd(b, Off);
    if (Off >= 0x3000) {
        Wr(b, Off, (was & ~1UL) | 2UL);
    } else if (Off >= 0x2000) {
        Wr(b, Off, (was & (1UL << 20)) ? (was | (1UL << 21)) : (was & ~(1UL << 28)));
    }
}

/* the WDMA's position: ABOX 3.0.1's period index (bits 27:20) and byte count (19:0), in frames */
static ULONG MicPos(VOID)
{
    ULONG st = Rd(gAbox, MIC_WDMA + 0x30);
    ULONG bytes = ((st >> 20) & 0xFF) * (MIC_BUF_BYTES / 2) + (st & 0xFFFFF);
    return (bytes % MIC_BUF_BYTES) / 32;
}

VOID R8sMicInit(_In_opt_ PDEVICE_OBJECT Pdo)
{
    PHYSICAL_ADDRESS lo = { 0 }, hi, skip = { 0 };
    hi.QuadPart = 0xFFFFFFFF;
    gMicPdo = Pdo;
    gVtsSys = Map(VTS_SYS_PHYS, 0x1000);
    for (ULONG i = 0; i < 3; i++) {
        gDmic[i] = Map(VTS_DMIC_PHYS + 0x10000ULL * i, 0x1000);
    }
    gSlif = Map(VTS_SLIF_PHYS, 0x1000);
    gMicBuf = (volatile ULONG *)MmAllocateContiguousMemorySpecifyCache(MIC_BUF_BYTES, lo, hi, skip, MmWriteCombined);
    if (gMicBuf != NULL) {
        gMicBufPa = MmGetPhysicalAddress((PVOID)gMicBuf);
    }
    SetReg(Pdo, L"MicVtsStatus", gPmu ? Rd(gPmu, 0x2D04) : 0xFFFFFFFF);
}

BOOLEAN R8sMicRunning(VOID) { return gMicRunning; }

BOOLEAN R8sMicStart(VOID)
{
    ULONG i;

    if (gMicRunning) {
        return TRUE;
    }
    /* ABOX up (the speakers' init) and the VTS domain on (the UEFI's micpower), else nothing is touched */
    if (!gReady || gVtsSys == NULL || gSlif == NULL || gMicBuf == NULL || gDmic[0] == NULL || gDmic[1] == NULL ||
        gDmic[2] == NULL || !(Rd(gPmu, 0x2D04) & 1) || KeGetCurrentIrql() > APC_LEVEL) {
        SetReg(gMicPdo, L"MicStart", 0);
        return FALSE;
    }
    ExAcquireFastMutex(&gLock);
    for (i = 0; i < ARRAYSIZE(gMicAbox); i++) {
        gMicSaved[i] = Rd(gAbox, gMicAbox[i].Off);
    }
    gMicSavedRoute = Rd(gAbox, MIC_ROUTE1);
    gMicSavedQch = Rd(gAbox, MIC_QCH_DIS);
    gMicSavedU0 = Rd(gAbox, MIC_UAIF6_0);
    gMicSavedU1 = Rd(gAbox, MIC_UAIF6_1);
    gMicSavedMux = Rd(gCmu, 0x1024);
    gMicSavedDiv = Rd(gCmu, 0x1844);
    /* MICBIAS1: gpp4-1 output high (only that pin: the amplifiers' I2C is on 2 and 3, under the same lock) */
    Wr(gPeric0, GPP4 + 4, Rd(gPeric0, GPP4 + 4) | (1UL << GPP4_MICBIAS));
    Wr(gPeric0, GPP4, (Rd(gPeric0, GPP4) & ~(0xFUL << (GPP4_MICBIAS * 4))) | (1UL << (GPP4_MICBIAS * 4)));
    /* mic.slif: VTS's DMIC_IF for DMIC_AUD0..2, UAIF6's bit clock from the serial LIF, the pads, the converters */
    Wr(gVtsSys, 0x00, Rd(gVtsSys, 0x00) | 0x1C0);
    Wr(gCmu, 0x1024, 1);                        /* MUX_CLK_AUD_UAIF6: AUDIO_LIF_BCLKI */
    Wr(gCmu, 0x1844, 0);
    Wr(gVtsSys, 0x10, 7);                       /* SEL_PAD_AUD */
    Wr(gVtsSys, 0x14, 0x38);                    /* SEL_DIV2_CLK */
    for (i = 0; i < 3; i++) {
        Wr(gDmic[i], 0x04, 0x8C63004CUL);
        Wr(gDmic[i], 0x08, 0x1717);
        Wr(gDmic[i], 0x10, 0x85);
        Wr(gDmic[i], 0x00, 0xA0030000UL);
    }
    Wr(gSlif, 0x104, 0x2017);                   /* CONFIG_MASTER */
    Wr(gSlif, 0x108, 0x2017);                   /* CONFIG_SLAVE */
    Wr(gSlif, 0x110, 0xFFFFFFFFUL);             /* SAMPLE_PCNT */
    Wr(gSlif, 0x114, 7);                        /* INPUT_EN: all three converters */
    for (i = 0; i < 4; i++) {
        Wr(gSlif, 0x118 + 4 * i, 0x800000);     /* VOL_SET */
        Wr(gSlif, 0x128 + 4 * i, 1);            /* VOL_CHANGE */
    }
    Wr(gSlif, 0x138, 0x76543210UL);             /* CHANNEL_MAP */
    Wr(gSlif, 0x100, 0x101);                    /* CTRL: both interfaces */
    Wr(gSlif, 0x10C, 0x11);                     /* CONFIG_DONE */
    Wr(gSlif, 0x300, 0);                        /* no AHB dump */
    /* mic.cap: UAIF6's clocks, the capture register set, NSRC4 from UAIF6, WDMA4 into our ring */
    MicOpen(gCmu, 0x2038);
    MicOpen(gCmu, 0x3038);
    Wr(gAbox, MIC_QCH_DIS, Rd(gAbox, MIC_QCH_DIS) | (1UL << (2 + 6)));
    Wr(gAbox, MIC_WDMA, Rd(gAbox, MIC_WDMA) & ~1UL);
    Wr(gAbox, MIC_UAIF6_0, Rd(gAbox, MIC_UAIF6_0) & ~2UL);
    for (i = 0; i < ARRAYSIZE(gMicAbox); i++) {
        Wr(gAbox, gMicAbox[i].Off, gMicAbox[i].Val);
    }
    Wr(gAbox, MIC_ROUTE1, (Rd(gAbox, MIC_ROUTE1) & ~(0x1FUL << 20)) | (14UL << 20));
    Wr(gAbox, MIC_UAIF6_1, 0x175D75D7UL);
    RtlZeroMemory((PVOID)gMicBuf, MIC_BUF_BYTES);
    KeMemoryBarrier();
    Wr(gAbox, MIC_WDMA + 0x08, gMicBufPa.LowPart);                   /* BUF_STR */
    Wr(gAbox, MIC_WDMA + 0x0C, gMicBufPa.LowPart + MIC_BUF_BYTES);   /* BUF_END */
    Wr(gAbox, MIC_WDMA + 0x10, MIC_BUF_BYTES / 2);                   /* BUF_OFFSET */
    Wr(gAbox, MIC_WDMA + 0x14, gMicBufPa.LowPart);                   /* STR_POINT */
    Wr(gAbox, MIC_WDMA + 0x18, 0x00800000);                          /* VOL_FACTOR */
    Wr(gAbox, MIC_WDMA + 0x1C, 0x00010000);                          /* VOL_CHANGE */
    Wr(gAbox, MIC_WDMA + 0x24, 0x00000002);                          /* BIT_CTRL0 */
    Wr(gAbox, MIC_WDMA, 0x00201720);                                 /* 24 bits, 8 channels, buffer update */
    Wr(gAbox, MIC_UAIF6_0, 0x01880012UL);                            /* UAIF6 slave, DSP_A, 8 x 24 bits, receiver on */
    Wr(gAbox, MIC_WDMA, 0x00201721);
    ExReleaseFastMutex(&gLock);
    SleepMs(20);                                /* the converters' power-up and filters settle */
    gMicRd = MicPos();
    gMicLast = 0;
    gMicPartAt = 8;
    gMicUnderruns = gMicSkips = 0;
    gMicRunning = TRUE;
    SetReg(gMicPdo, L"MicStart", 1);
    SetReg(gMicPdo, L"MicWdmaStatus", Rd(gAbox, MIC_WDMA + 0x30));
    return TRUE;
}

VOID R8sMicStop(VOID)
{
    ULONG i;

    if (!gMicRunning || KeGetCurrentIrql() > APC_LEVEL) {
        return;
    }
    gMicRunning = FALSE;
    ExAcquireFastMutex(&gLock);
    Wr(gAbox, MIC_WDMA, Rd(gAbox, MIC_WDMA) & ~1UL);
    Wr(gAbox, MIC_UAIF6_0, Rd(gAbox, MIC_UAIF6_0) & ~2UL);
    Wr(gSlif, 0x300, 0);
    Wr(gSlif, 0x100, 0);
    Wr(gSlif, 0x114, 0);
    for (i = 0; i < 3; i++) {
        Wr(gDmic[i], 0, Rd(gDmic[i], 0) & ~(1UL << 31));
    }
    for (i = 0; i < ARRAYSIZE(gMicAbox); i++) {
        Wr(gAbox, gMicAbox[i].Off, gMicSaved[i]);
    }
    Wr(gAbox, MIC_ROUTE1, gMicSavedRoute);
    Wr(gAbox, MIC_QCH_DIS, gMicSavedQch);
    Wr(gAbox, MIC_UAIF6_1, gMicSavedU1);
    Wr(gAbox, MIC_UAIF6_0, gMicSavedU0 & ~2UL);
    Wr(gCmu, 0x1024, gMicSavedMux);
    Wr(gCmu, 0x1844, gMicSavedDiv);
    Wr(gPeric0, GPP4 + 4, Rd(gPeric0, GPP4 + 4) & ~(1UL << GPP4_MICBIAS));   /* MICBIAS1 off */
    ExReleaseFastMutex(&gLock);
    SetReg(gMicPdo, L"MicUnderruns", gMicUnderruns);
    SetReg(gMicPdo, L"MicSkips", gMicSkips);
}

/*
 * Windows' capture buffer: Bytes of 48 kHz stereo 32-bit PCM (any IRQL <= DISPATCH_LEVEL). One ring frame per output
 * frame; the last sample repeated when the ring has none yet, old frames dropped when Windows falls far behind.
 */
VOID R8sMicFill(_Out_writes_bytes_(Bytes) PUCHAR Dst, _In_ ULONG Bytes)
{
    ULONG pos = MicPos();
    ULONG avail = (pos + MIC_FRAMES - gMicRd) % MIC_FRAMES;

    if (avail > MIC_FRAMES / 2) {               /* far behind: keep the newest 20 ms */
        gMicRd = (pos + MIC_FRAMES - 960) % MIC_FRAMES;
        avail = 960;
        gMicSkips++;
    }
    while (Bytes > 0) {
        if (gMicPartAt >= 8) {
            if (avail > 0) {
                LONG s24 = ((LONG)(gMicBuf[gMicRd * 8] << 8)) >> 8;
                gMicLast = s24 * 256;
                gMicRd = (gMicRd + 1) % MIC_FRAMES;
                avail--;
            } else {
                gMicUnderruns++;
            }
            RtlCopyMemory(gMicPart, &gMicLast, 4);
            RtlCopyMemory(gMicPart + 4, &gMicLast, 4);
            gMicPartAt = 0;
        }
        *Dst++ = gMicPart[gMicPartAt++];
        Bytes--;
    }
}
