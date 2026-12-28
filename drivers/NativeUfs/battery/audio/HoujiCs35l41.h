/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cirrus Logic CS35L41 dual-speaker driver for Xiaomi 14 (houji, SM8650).
 * Board DT (houji-stock.dts):
 *   QUP2 SE0 (i2c@880000):
 *     Amp 0 (T, Left,  slot 0): I2C 0x42, reset GPIO 111, RCV/SPK switch GPIO 70 HIGH
 *     Amp 1 (B, Right, slot 1): I2C 0x40, reset GPIO 85
 *   Internal Class-H boost: 1000 nH, 15 uF, 4000 mA, asp-sdout-hiz=3, gpio2 out src=4. */
#ifndef HOUJI_CS35L41_H
#define HOUJI_CS35L41_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define CS35L41_NUM_AMPS           2u
#define CS35L41_ADDR_TOP           0x42u  /* Left / Top speaker, slot 0 */
#define CS35L41_ADDR_BOT           0x40u  /* Right / Bottom speaker, slot 1 */

/* Registers (32-bit big-endian address & data over I2C). */
#define CS35L41_DEVID              0x00000000u
#define CS35L41_REVID              0x00000004u
#define CS35L41_OTPID              0x00000010u
#define CS35L41_SFT_RESET          0x00000020u
#define CS35L41_TEST_KEY_CTL       0x00000040u
#define CS35L41_OTP_MEM0           0x00000400u
#define CS35L41_PWR_CTRL1          0x00002014u
#define CS35L41_PWR_CTRL2          0x00002018u
#define CS35L41_PWR_CTRL3          0x0000201Cu
#define CS35L41_GPIO_PAD_CONTROL   0x0000242Cu
#define CS35L41_PLL_CLK_CTRL       0x00002C04u
#define CS35L41_GLOBAL_CLK_CTRL    0x00002C0Cu
#define CS35L41_BSTCVRT_VCTRL1     0x00003800u
#define CS35L41_BSTCVRT_VCTRL2     0x00003804u
#define CS35L41_BSTCVRT_PEAK_CUR   0x00003808u
#define CS35L41_BSTCVRT_COEFF      0x00003810u
#define CS35L41_BSTCVRT_SLOPE_LBST 0x00003814u
#define CS35L41_BSTCVRT_DCM_CTRL   0x0000381Cu
#define CS35L41_VIMON_SPKMON_RESYNC 0x00004100u
#define CS35L41_VPVBST_FS_SEL      0x00004400u
#define CS35L41_SP_ENABLES         0x00004800u
#define CS35L41_SP_FORMAT          0x00004808u
#define CS35L41_SP_HIZ_CTRL        0x0000480Cu
#define CS35L41_SP_FRAME_RX_SLOT   0x00004820u
#define CS35L41_SP_RX_WL           0x00004840u
#define CS35L41_DAC_PCM1_SRC       0x00004C00u
#define CS35L41_ASP_TX3_SRC        0x00004C28u
#define CS35L41_ASP_TX4_SRC        0x00004C2Cu
#define CS35L41_AMP_DIG_VOL_CTRL   0x00006000u
#define CS35L41_AMP_GAIN_CTRL      0x00006C04u
#define CS35L41_IRQ1_STATUS1       0x00010010u
#define CS35L41_IRQ1_STATUS2       0x00010014u
#define CS35L41_IRQ1_STATUS3       0x00010018u
#define CS35L41_IRQ1_STATUS4       0x0001001Cu
#define CS35L41_IRQ1_MASK1         0x00010110u
#define CS35L41_IRQ1_MASK2         0x00010114u
#define CS35L41_IRQ1_MASK3         0x00010118u
#define CS35L41_IRQ1_MASK4         0x0001011Cu
#define CS35L41_GPIO2_CTRL1        0x0001100Cu
#define CS35L41_DSP1_CCM_CORE_CTRL 0x02BC1000u
#define CS35L41_DSP1_XM_ACCEL_PL0  0x02BC2020u
#define CS35L41_DSP1_YM_ACCEL_PL0  0x02BC20E0u

#define CS35L41_CHIP_ID            0x00035A40u
#define CS35L41R_CHIP_ID           0x00035B40u
#define CS35L41_SOFTWARE_RESET     0x5A000000u
#define CS35L41_OTP_SIZE_WORDS     32u

#define CS35L41_IRQ1_PUP_DONE      (1u << 24)
#define CS35L41_IRQ1_PDN_DONE      (1u << 23)
#define CS35L41_IRQ1_ERRORS        ((1u << 31) | (1u << 17) | (1u << 6))
#define CS35L41_IRQ3_PLL_LOCK      (1u << 1)
#define CS35L41_IRQ3_OTP_BOOT_ERR  (1u << 31)
#define CS35L41_IRQ4_OTP_BOOT_DONE (1u << 1)

/* Abstract register I/O callback supplied by HoujiAudioProbe.cpp. Returns 0 on success. */
typedef struct {
    void *ctx;
    int  (*read32)(void *ctx, uint32_t reg, uint32_t *val);
    int  (*write32)(void *ctx, uint32_t reg, uint32_t val);
    void (*sleep_ms)(void *ctx, uint32_t ms);
} Cs35l41Io;

typedef struct {
    uint32_t devid;
    uint32_t revid;
    uint32_t otpid;
    uint32_t irq1;
    uint32_t irq3;
    int      otp_ok;
} Cs35l41Info;

/* Full probe + errata + OTP trim unpack + Xiaomi 14 boost + 48 kHz 16-bit I2S config.
 * slot: 0 = Left (Top 0x42), 1 = Right (Bottom 0x40).
 * gain_idx: 0..20 (analog PCM gain, default 16 = +16.5 dB; Xiaomi speaker uses 18).
 * Returns 0 on success, negative step code on failure. */
int cs35l41_init_device(const Cs35l41Io *io, unsigned slot, unsigned gain_idx, Cs35l41Info *info);
int cs35l41_power_up(const Cs35l41Io *io);
int cs35l41_power_down(const Cs35l41Io *io);
int cs35l41_read_status(const Cs35l41Io *io, uint32_t *irq1, uint32_t *irq3);
int cs35l41_set_gain(const Cs35l41Io *io, unsigned gain_idx);

#ifdef __cplusplus
}
#endif
#endif
