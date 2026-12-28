/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cirrus Logic CS35L41 initialization, OTP trim unpack, boost, and power sequencing
 * for Xiaomi 14 (houji, SM8650). Register facts verified against Linux mainline
 * sound/soc/codecs/cs35l41.c, cs35l41-lib.c, include/sound/cs35l41.h, and houji-stock.dts. */
#include "HoujiCs35l41.h"

static int rd(const Cs35l41Io *io, uint32_t reg, uint32_t *val) {
    return io->read32(io->ctx, reg, val);
}
static int wr(const Cs35l41Io *io, uint32_t reg, uint32_t val) {
    return io->write32(io->ctx, reg, val);
}
static int upd(const Cs35l41Io *io, uint32_t reg, uint32_t mask, uint32_t val) {
    uint32_t cur = 0;
    int rc = rd(io, reg, &cur);
    if (rc) return rc;
    uint32_t next = (cur & ~mask) | (val & mask);
    if (next == cur) return 0;
    return wr(io, reg, next);
}

static int test_key_unlock(const Cs35l41Io *io) {
    int rc = wr(io, CS35L41_TEST_KEY_CTL, 0x00000055u);
    if (!rc) rc = wr(io, CS35L41_TEST_KEY_CTL, 0x000000AAu);
    return rc;
}
static int test_key_lock(const Cs35l41Io *io) {
    int rc = wr(io, CS35L41_TEST_KEY_CTL, 0x000000CCu);
    if (!rc) rc = wr(io, CS35L41_TEST_KEY_CTL, 0x00000033u);
    return rc;
}

typedef struct { uint32_t reg; uint8_t shift; uint8_t size; } OtpElem;

/* Mainline Linux cs35l41-lib.c otp_map_1 / otp_map_2 (only element 91 differs: 0 vs 0x4000 bit 11). */
static const OtpElem kOtpCommonHead[] = {
    { 0x00002030u,  0,  4 }, { 0x00002030u,  7,  1 }, { 0x0000208Cu, 24,  6 },
    { 0x00002090u, 14,  4 }, { 0x00002090u, 10,  4 }, { 0x0000300Cu, 11,  4 },
    { 0x0000394Cu, 23,  2 },
    { 0x00003950u,  0,  7 }, { 0x00003950u,  8,  7 }, { 0x00003950u, 16,  8 }, { 0x00003950u, 24,  8 },
    { 0x00003954u,  0,  7 }, { 0x00003954u,  8,  7 }, { 0x00003954u, 16,  8 }, { 0x00003954u, 24,  8 },
    { 0x00003958u,  0,  7 }, { 0x00003958u,  8,  7 }, { 0x00003958u, 16,  8 }, { 0x00003958u, 24,  8 },
    { 0x0000395Cu,  0,  7 }, { 0x0000395Cu,  8,  7 }, { 0x0000395Cu, 16,  8 }, { 0x0000395Cu, 24,  8 },
    { 0x0000416Cu,  0,  8 }, { 0x00004160u,  0,  7 }, { 0x0000416Cu,  8,  8 }, { 0x00004160u, 16, 10 },
    { 0x0000416Cu, 16, 12 }, { 0x0000416Cu, 28,  1 },
    { 0x00004170u,  0,  6 }, { 0x00004170u,  6,  1 }, { 0x00004170u,  8,  6 },
    { 0x00004170u, 14,  1 }, { 0x00004170u, 16,  9 },
    { 0x00004360u,  0,  5 }, { 0x00004360u,  6,  9 },
    { 0x00004448u,  0,  8 }, { 0x00004448u,  8,  8 }, { 0x00004448u, 16,  8 }, { 0x00004448u, 24,  8 },
    { 0x0000444Cu,  0,  3 },
    { 0x00006E30u,  0,  5 }, { 0x00006E30u,  8,  5 }, { 0x00006E30u, 16,  5 }, { 0x00006E30u, 24,  5 },
    { 0x00006E34u,  0,  5 }, { 0x00006E34u,  8,  5 }, { 0x00006E34u, 16,  5 }, { 0x00006E34u, 24,  5 },
    { 0x00006E38u,  0,  5 }, { 0x00006E38u,  8,  5 }, { 0x00006E38u, 16,  5 }, { 0x00006E38u, 24,  5 },
    { 0x00006E3Cu,  0,  5 }, { 0x00006E3Cu,  8,  5 }, { 0x00006E3Cu, 16,  5 }, { 0x00006E3Cu, 24,  5 },
    { 0x00006E40u,  0,  5 }, { 0x00006E40u,  8,  5 }, { 0x00006E40u, 16,  5 }, { 0x00006E40u, 24,  5 },
    { 0x00006E44u,  0,  5 },
    { 0x00006E48u,  0, 10 }, { 0x00006E48u, 10, 10 }, { 0x00006E48u, 20, 10 },
    { 0x00006E4Cu,  0, 10 }, { 0x00006E4Cu, 10, 10 }, { 0x00006E4Cu, 20, 10 },
    { 0x00006E50u,  0, 10 }, { 0x00006E50u, 10, 10 }, { 0x00006E50u, 20, 10 },
    { 0x00006E54u,  0, 10 }, { 0x00006E54u, 10, 10 }, { 0x00006E54u, 20, 10 },
    { 0x00006E58u,  0, 10 }, { 0x00006E58u, 10, 10 }, { 0x00006E58u, 20, 10 },
    { 0x00006E5Cu,  0, 10 }, { 0x00006E5Cu, 10, 10 }, { 0x00006E5Cu, 20, 10 },
    { 0x00006E60u,  0, 10 }, { 0x00006E60u, 10, 10 }, { 0x00006E60u, 20, 10 },
    { 0x00006E64u,  0, 10 },
    { 0x00007418u,  7,  5 }, { 0x0000741Cu,  0,  5 }, { 0x0000741Cu, 11,  4 }, { 0x0000741Cu, 19,  4 },
    { 0x00007434u, 17,  1 }, { 0x00007434u, 18,  7 }, { 0x00007068u,  0,  9 },
    { 0x0000410Cu,  7,  1 }, { 0x0000400Cu,  0,  7 },
};

static uint32_t bitmask32(unsigned hi, unsigned lo) {
    const unsigned width = hi - lo + 1u;
    if (width >= 32u) return 0xffffffffu;
    return ((1u << width) - 1u) << lo;
}

static int unpack_otp(const Cs35l41Io *io, uint32_t *out_otpid)
{
    uint32_t otpid = 0;
    if (rd(io, CS35L41_OTPID, &otpid)) return -1;
    if (out_otpid) *out_otpid = otpid;
    int map2 = 0;
    switch (otpid) {
    case 1u: case 8u: map2 = 0; break;
    case 2u: case 3u: case 6u: map2 = 1; break;
    default: return -2;
    }

    uint32_t mem[CS35L41_OTP_SIZE_WORDS];
    for (unsigned i = 0; i < CS35L41_OTP_SIZE_WORDS; ++i) {
        if (rd(io, CS35L41_OTP_MEM0 + i * 4u, &mem[i])) return -3;
    }

    unsigned bit_offset = 16u, word_offset = 2u;
    const unsigned total = (unsigned)(sizeof(kOtpCommonHead) / sizeof(kOtpCommonHead[0])) + 1u;
    for (unsigned i = 0; i < total; ++i) {
        OtpElem e;
        if (i < total - 1u) {
            e = kOtpCommonHead[i];
        } else {
            e.reg = map2 ? 0x00004000u : 0u;
            e.shift = map2 ? 11u : 0u;
            e.size = 1u;
        }
        uint32_t val = 0;
        if (e.size > 0) {
            if (bit_offset + e.size - 1u >= 32u) {
                val = (mem[word_offset] & bitmask32(31u, bit_offset)) >> bit_offset;
                word_offset++;
                if (word_offset >= CS35L41_OTP_SIZE_WORDS) return -4;
                val |= (mem[word_offset] & bitmask32(bit_offset + e.size - 33u, 0u)) << (32u - bit_offset);
                bit_offset = bit_offset + e.size - 32u;
            } else {
                val = (mem[word_offset] & bitmask32(bit_offset + e.size - 1u, bit_offset)) >> bit_offset;
                bit_offset += e.size;
            }
            if (bit_offset == 32u) { bit_offset = 0; word_offset++; }
        }
        if (e.reg != 0u) {
            uint32_t mask = bitmask32(e.shift + e.size - 1u, e.shift);
            if (upd(io, e.reg, mask, val << e.shift)) return -5;
        }
    }
    return 0;
}

static int wait_boot_done(const Cs35l41Io *io)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 40; ++i) {
        if (rd(io, CS35L41_IRQ1_STATUS4, &v) == 0 && (v & CS35L41_IRQ4_OTP_BOOT_DONE)) {
            uint32_t s3 = 0;
            if (rd(io, CS35L41_IRQ1_STATUS3, &s3) || (s3 & CS35L41_IRQ3_OTP_BOOT_ERR)) return -2;
            return 0;
        }
        io->sleep_ms(io->ctx, 2);
    }
    return -1;
}

int cs35l41_init_device(const Cs35l41Io *io, unsigned slot, unsigned gain_idx, Cs35l41Info *info)
{
    if (!io || !io->read32 || !io->write32 || !io->sleep_ms) return -1;
    if (info) {
        info->devid = info->revid = info->otpid = info->irq1 = info->irq3 = 0;
        info->otp_ok = 0;
    }

    /* 1. Soft reset + wait for OTP_BOOT_DONE. */
    if (wr(io, CS35L41_SFT_RESET, CS35L41_SOFTWARE_RESET)) {
        if (wait_boot_done(io)) return -10;
        if (wr(io, CS35L41_SFT_RESET, CS35L41_SOFTWARE_RESET)) return -11;
    }
    io->sleep_ms(io->ctx, 3);
    if (wait_boot_done(io)) return -12;

    /* 2. Verify DEVID & REVID. */
    uint32_t devid = 0, revid = 0;
    if (rd(io, CS35L41_DEVID, &devid) || rd(io, CS35L41_REVID, &revid)) return -13;
    if (info) { info->devid = devid; info->revid = revid; }
    if (devid != CS35L41_CHIP_ID && devid != CS35L41R_CHIP_ID) return -14;

    /* 3. Unlock test key -> Rev B0/B2 silicon errata -> OTP trim unpack -> lock test key. */
    if (test_key_unlock(io)) return -15;
    static const struct { uint32_t reg, val; } kErrata[] = {
        { CS35L41_VIMON_SPKMON_RESYNC, 0x00000000u },
        { 0x00004310u,                 0x00000000u },
        { CS35L41_VPVBST_FS_SEL,       0x00000000u },
        { CS35L41_BSTCVRT_DCM_CTRL,    0x00000051u },
        { CS35L41_DSP1_YM_ACCEL_PL0,   0x00000000u },
        { CS35L41_DSP1_XM_ACCEL_PL0,   0x00000000u },
        { CS35L41_PWR_CTRL2,           0x00000000u },
        { CS35L41_AMP_GAIN_CTRL,       0x00000000u },
        { CS35L41_ASP_TX3_SRC,         0x00000000u },
        { CS35L41_ASP_TX4_SRC,         0x00000000u },
        { CS35L41_DSP1_CCM_CORE_CTRL,  0x00000000u },
    };
    for (unsigned i = 0; i < sizeof(kErrata) / sizeof(kErrata[0]); ++i) {
        if (wr(io, kErrata[i].reg, kErrata[i].val)) { test_key_lock(io); return -16; }
    }
    uint32_t otpid = 0;
    int otp_rc = unpack_otp(io, &otpid);
    if (info) { info->otpid = otpid; info->otp_ok = (otp_rc == 0) ? 1 : otp_rc; }
    if (test_key_lock(io)) return -17;

    /* 4. Mask all IRQ1 lines (we poll status registers). */
    if (wr(io, CS35L41_IRQ1_MASK1, 0xffffffffu) ||
        wr(io, CS35L41_IRQ1_MASK2, 0xffffffffu) ||
        wr(io, CS35L41_IRQ1_MASK3, 0xffffffffu) ||
        wr(io, CS35L41_IRQ1_MASK4, 0xffffffffu)) return -18;

    /* 5. GPIO2 output enable + src=4 (matches houji-stock.dts cirrus,gpio-config2). */
    if (upd(io, CS35L41_GPIO2_CTRL1, 0x80001000u, 0x00000000u)) return -19;
    if (upd(io, CS35L41_GPIO_PAD_CONTROL, 0x07000000u, 4u << 24)) return -20;

    /* 6. Internal Class-H boost for Xiaomi 14 (1000 nH, 15 uF, 4000 mA). */
    /* K1=0x24, K2=0x24 (lbst=0, cap_range=0), slope=0x75, lbst=0, ipk=(4000-1600)/50+0x10=0x40. */
    if (upd(io, CS35L41_BSTCVRT_COEFF,      0x0000ffffu, 0x24u | (0x24u << 8))) return -21;
    if (upd(io, CS35L41_BSTCVRT_SLOPE_LBST, 0x0000ff03u, (0x75u << 8) | 0u))    return -22;
    if (upd(io, CS35L41_BSTCVRT_PEAK_CUR,   0x0000007fu, 0x40u))                return -23;
    if (upd(io, CS35L41_BSTCVRT_VCTRL2,     0x00000003u, 0x01u))                return -24; /* Class-H tracking */
    if (upd(io, CS35L41_PWR_CTRL2,          0x00000030u, 0x20u))                return -25; /* BST_EN = default (2) */

    /* 7. SDOUT Hi-Z when unused (cirrus,asp-sdout-hiz = 3). */
    if (upd(io, CS35L41_SP_HIZ_CTRL, 0x00000003u, 0x03u)) return -26;

    /* 8. ASP Serial Port: I2S consumer (slave), 16-bit slot & word, 48 kHz, BCLK = 1.536 MHz. */
    if (upd(io, CS35L41_SP_FORMAT,
            0xffff0755u,
            (16u << 24) | (16u << 16) | (2u << 8))) return -27;
    if (upd(io, CS35L41_SP_RX_WL, 0x0000003fu, 16u)) return -28;
    if (upd(io, CS35L41_GLOBAL_CLK_CTRL, 0x0000001fu, 0x03u)) return -29;

    /* 9. PLL lock to SCLK = 1.536 MHz (code 0x1B, PLLSRC_SCLK = 0). */
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x0800u, 0x0800u))       return -30;
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x07e0u, 0x1bu << 5))    return -31;
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x0010u, 0x0000u))       return -32;
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x0007u, 0x0000u))       return -33;
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x0800u, 0x0000u))       return -34;
    if (upd(io, CS35L41_PLL_CLK_CTRL, 0x0010u, 0x0010u))       return -35;

    /* 10. Direct ASP RX1 -> DAC PCM1 (bypasses Halo DSP1), assign L/R slot, gain, 0 dB dig vol + 4 ms ramp. */
    if (wr(io, CS35L41_DAC_PCM1_SRC, 0x08u)) return -36;
    if (upd(io, CS35L41_SP_FRAME_RX_SLOT, 0x0000003fu, slot & 0x3fu)) return -37;
    if (gain_idx > 20u) gain_idx = 20u;
    if (upd(io, CS35L41_AMP_GAIN_CTRL, 0x000003e0u, gain_idx << 5)) return -38;
    /* 0x00008000 default (0.0 dB) | 4 (4 ms soft ramp). */
    if (wr(io, CS35L41_AMP_DIG_VOL_CTRL, 0x00008004u)) return -39;

    /* Clear latched IRQ status flags. */
    wr(io, CS35L41_IRQ1_STATUS1, 0xffffffffu);
    wr(io, CS35L41_IRQ1_STATUS3, 0xffffffffu);
    return 0;
}

int cs35l41_power_up(const Cs35l41Io *io)
{
    if (!io) return -1;
    if (upd(io, CS35L41_SP_ENABLES, 1u << 16, 1u << 16)) return -1;  /* ASPRX1_EN */
    if (upd(io, CS35L41_PWR_CTRL2, 0x31u, 0x21u))        return -2;  /* BST_EN=2 | AMP_EN=1 */
    /* Mainline cs35l41_pup_patch */
    if (test_key_unlock(io)) return -3;
    if (wr(io, 0x00002084u, 0x002F1AA0u)) { test_key_lock(io); return -4; }
    if (test_key_lock(io)) return -5;
    /* GLOBAL_EN = 1; amp completes PUP once ADSP drives SCLK/LRCLK on Secondary I2S. */
    if (upd(io, CS35L41_PWR_CTRL1, 1u, 1u)) return -6;
    return 0;
}

int cs35l41_power_down(const Cs35l41Io *io)
{
    if (!io) return -1;
    upd(io, CS35L41_PWR_CTRL1, 1u, 0u);  /* GLOBAL_EN = 0 */
    io->sleep_ms(io->ctx, 5);
    /* Mainline cs35l41_pdn_patch */
    if (!test_key_unlock(io)) {
        wr(io, 0x00002084u, 0x002F1AA3u);
        test_key_lock(io);
    }
    upd(io, CS35L41_PWR_CTRL2, 1u, 0u);      /* AMP_EN = 0, keep BST_EN */
    upd(io, CS35L41_SP_ENABLES, 1u << 16, 0u);
    wr(io, CS35L41_IRQ1_STATUS1, CS35L41_IRQ1_PDN_DONE | CS35L41_IRQ1_PUP_DONE);
    return 0;
}

int cs35l41_read_status(const Cs35l41Io *io, uint32_t *irq1, uint32_t *irq3)
{
    uint32_t s1 = 0, s3 = 0;
    if (rd(io, CS35L41_IRQ1_STATUS1, &s1) || rd(io, CS35L41_IRQ1_STATUS3, &s3)) return -1;
    wr(io, CS35L41_IRQ1_STATUS1, 0xffffffffu);
    wr(io, CS35L41_IRQ1_STATUS3, 0xffffffffu);
    if (irq1) *irq1 = s1;
    if (irq3) *irq3 = s3;
    return 0;
}

int cs35l41_set_gain(const Cs35l41Io *io, unsigned gain_idx)
{
    if (!io) return -1;
    if (gain_idx > 20u) gain_idx = 20u;
    return upd(io, CS35L41_AMP_GAIN_CTRL, 0x000003e0u, gain_idx << 5);
}
