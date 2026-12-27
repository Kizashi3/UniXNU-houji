/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cleanroom host-to-controller H4 HCI compatibility shim for iOS 18.6.2 bluetoothd on WCN7850.
 * - Passes standard Bluetooth Core 5.4 HCI commands & all ACL/SCO/ISO packets untouched.
 * - Synthesizes Command Complete (status=0x00) for optional commands absent on WCN7850 (e.g. 0x0c5b).
 * - Prevents Apple/Broadcom VSCs (OGF=0x3f, op>=0xfc00) from colliding with Qualcomm WCN7850 EDL opcodes,
 *   logging them and synthesizing clean Command Complete replies.
 * - Synthetic events are queued and flushed strictly at H4 RX packet boundaries. */
#ifndef HOUJI_BT_HCI_SHIM_H
#define HOUJI_BT_HCI_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct houji_bt_shim {
    /* H4 host TX parser state */
    uint8_t type;
    uint8_t hdr[4];
    uint8_t hdr_have;
    uint8_t hdr_need;
    uint32_t body_rem;
    uint8_t cmd_buf[260];
    uint16_t cmd_len;

    /* Queued synthetic H4 controller->host events (flushed at RX packet boundary) */
    uint8_t synth[1024];
    uint16_t synth_head;
    uint16_t synth_len;

    /* Diagnostics */
    uint32_t cmds_passed;
    uint32_t cmds_intercepted;
    uint32_t vscs_intercepted;
    uint32_t synth_dropped;
    uint32_t vsc_log_count;
};

void houji_bt_shim_reset(struct houji_bt_shim *s);

/* Feed host->controller H4 bytes from UART.SK. Writes pass-through bytes to pass_cb. */
void houji_bt_shim_feed_tx(
    struct houji_bt_shim *s,
    const uint8_t *data,
    size_t len,
    void (*pass_cb)(void *ctx, const uint8_t *bytes, size_t n),
    void *ctx);

/* Flush queued synthetic events into UART.SK when controller RX is at a packet boundary. */
bool houji_bt_shim_has_synth(const struct houji_bt_shim *s);
void houji_bt_shim_flush_rx(
    struct houji_bt_shim *s,
    uint32_t (*rx_cb)(void *ctx, const uint8_t *bytes, uint32_t n),
    void *ctx);

#ifdef __cplusplus
}
#endif

#endif
