/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm GENI QUPv3 I2C polled state machine for SM8650. */
#ifndef HOUJI_GENI_I2C_H
#define HOUJI_GENI_I2C_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define GENI_CLK_CFG         0x48u
#define GENI_IF_DISABLE      0x64u
#define GENI_FW_REVISION     0x68u
#define GENI_BYTE_GRAN       0x254u
#define GENI_DMA_MODE        0x258u
#define GENI_TX_PACK0        0x260u
#define GENI_TX_PACK1        0x264u
#define GENI_TX_LEN          0x26cu
#define GENI_RX_LEN          0x270u
#define GENI_SCL_COUNTERS    0x278u
#define GENI_RX_PACK0        0x284u
#define GENI_RX_PACK1        0x288u
#define GENI_M_CMD0          0x600u
#define GENI_M_CMD_CTRL      0x604u
#define GENI_M_IRQ_STATUS    0x610u
#define GENI_M_IRQ_EN        0x614u
#define GENI_M_IRQ_CLEAR     0x618u
#define GENI_TX_FIFO         0x700u
#define GENI_RX_FIFO         0x780u
#define GENI_TX_FIFO_STATUS  0x800u
#define GENI_RX_FIFO_STATUS  0x804u
#define GENI_TX_WATERMARK    0x80cu
#define GENI_SE_IRQ_EN       0xe1cu
#define GENI_HW_PARAM_0      0xe24u
#define GENI_HW_PARAM_1      0xe28u

#define GENI_M_CMD_DONE      (1u << 0)
#define GENI_M_CMD_OVERRUN   (1u << 1)
#define GENI_M_ILLEGAL_CMD   (1u << 2)
#define GENI_M_CMD_FAILURE   (1u << 3)
#define GENI_M_CMD_CANCEL    (1u << 4)
#define GENI_M_CMD_ABORT     (1u << 5)
#define GENI_M_GP_IRQ        (0x3fu << 9)
#define GENI_M_TX_WATERMARK  (1u << 30)
#define GENI_M_ERRORS        (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | GENI_M_GP_IRQ)
#define GENI_M_IRQ_WANTED    (GENI_M_CMD_DONE | GENI_M_ERRORS | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | GENI_M_TX_WATERMARK)
#define GENI_SE_M_IRQ_EN     (1u << 2)
#define GENI_CMD_CTRL_ABORT  (1u << 1)
#define GENI_CMD_CTRL_CANCEL (1u << 2)
#define GENI_PROTO_I2C       3u
#define GENI_OP_WRITE        1u
#define GENI_OP_READ         2u
#define GENI_STOP_STRETCH    (1u << 2)

typedef struct {
    uint32_t (*read)(void *ctx, uint32_t reg);
    void (*write)(void *ctx, uint32_t reg, uint32_t value);
    void *ctx;
} GeniIo;

enum { GeniIdle, GeniTxWait, GeniWriteDone, GeniReadDone, GeniCancelling, GeniAborting };
enum { GeniPending = 0, GeniDone = 1, GeniFailed = 2 };
enum { GeniOk = 0, GeniErrBusy = 1, GeniErrBus = 2, GeniErrTimeout = 3, GeniErrNoData = 4, GeniErrState = 5 };

typedef struct {
    GeniIo io;
    uint8_t address, phase, reading, hold;
    uint8_t error, tx_words, rx_length;
    uint32_t tx[2], length, rx, error_status;
    uint32_t done, failed, timeouts;
} GeniI2c;

int geni_i2c_prepare(GeniI2c *g, const GeniIo *io, uint8_t address, uint32_t *config);
int geni_i2c_start_write_bytes(GeniI2c *g, const uint8_t *bytes, uint32_t length);
int geni_i2c_start_read_bytes(GeniI2c *g, const uint8_t *bytes, uint32_t length, uint32_t read_length);
int geni_i2c_poll(GeniI2c *g);
int geni_i2c_timeout(GeniI2c *g);

#ifdef __cplusplus
}
#endif
#endif
