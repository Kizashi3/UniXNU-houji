/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Cleanroom host-to-controller H4 HCI compatibility shim for iOS 18.6.2 bluetoothd on WCN7850. */
#include "HoujiBtHciShim.h"

#include <sys/systm.h>

static void synth_push(struct houji_bt_shim *s, const uint8_t *ev, size_t n)
{
    if (!n || n > sizeof(s->synth) - s->synth_len) {
        s->synth_dropped++;
        return;
    }
    uint16_t tail = (uint16_t)((s->synth_head + s->synth_len) % sizeof(s->synth));
    size_t first = sizeof(s->synth) - tail;
    if (first > n) first = n;
    memcpy(s->synth + tail, ev, first);
    if (n > first) memcpy(s->synth, ev + first, n - first);
    s->synth_len = (uint16_t)(s->synth_len + n);
}

static void synth_cmd_complete(struct houji_bt_shim *s, uint16_t op, uint8_t status,
                               const uint8_t *extra, size_t extra_len)
{
    uint8_t ev[64];
    if (extra_len > sizeof(ev) - 7u) extra_len = sizeof(ev) - 7u;
    ev[0] = 0x04u; /* H4 HCI Event */
    ev[1] = 0x0eu; /* Command Complete */
    ev[2] = (uint8_t)(4u + extra_len);
    ev[3] = 0x01u; /* Num HCI Command Packets */
    ev[4] = (uint8_t)(op & 0xffu);
    ev[5] = (uint8_t)(op >> 8);
    ev[6] = status;
    if (extra_len && extra) memcpy(ev + 7, extra, extra_len);
    synth_push(s, ev, 7u + extra_len);
}

static void log_vsc(struct houji_bt_shim *s, uint16_t op, const uint8_t *params, uint8_t plen, const char *action)
{
    if (s->vsc_log_count >= 256u) return;
    s->vsc_log_count++;
    char hex[64];
    size_t pos = 0;
    size_t show = plen < 16u ? plen : 16u;
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < show && pos + 3u < sizeof(hex); ++i) {
        hex[pos++] = d[(params[i] >> 4) & 0xfu];
        hex[pos++] = d[params[i] & 0xfu];
        if (i + 1u < show) hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    printf("HOUJI-BT-SHIM #%u %s op=0x%04x plen=%u [%s]\n",
           s->vsc_log_count, action, (unsigned)op, (unsigned)plen, hex);
}

static void handle_complete_cmd(
    struct houji_bt_shim *s,
    void (*pass_cb)(void *ctx, const uint8_t *bytes, size_t n),
    void *ctx)
{
    if (s->cmd_len < 4u || s->cmd_buf[0] != 0x01u) {
        pass_cb(ctx, s->cmd_buf, s->cmd_len);
        return;
    }
    uint16_t op = (uint16_t)(s->cmd_buf[1] | ((uint16_t)s->cmd_buf[2] << 8));
    uint8_t plen = s->cmd_buf[3];
    const uint8_t *params = s->cmd_buf + 4;

    /* 1. Optional BT Core command 0x0c5b (Write_Default_Erroneous_Data_Reporting) absent on WCN7850 */
    if (op == 0x0c5bu) {
        s->cmds_intercepted++;
        log_vsc(s, op, params, plen, "EMUL-0c5b");
        synth_cmd_complete(s, op, 0x00u, NULL, 0);
        return;
    }

    /* 2. Apple/Broadcom vendor-specific commands (OGF == 0x3f: opcodes 0xfc00..0xffff).
     *    NEVER forward to Qualcomm WCN7850 (prevents Qualcomm EDL/baud opcode collisions!). */
    if ((op >> 10) == 0x3fu) {
        s->cmds_intercepted++;
        s->vscs_intercepted++;
        log_vsc(s, op, params, plen, "EMUL-VSC");
        synth_cmd_complete(s, op, 0x00u, NULL, 0);
        return;
    }

    s->cmds_passed++;
    pass_cb(ctx, s->cmd_buf, s->cmd_len);
}

void houji_bt_shim_reset(struct houji_bt_shim *s)
{
    if (!s) return;
    memset(s, 0, sizeof(*s));
}

void houji_bt_shim_feed_tx(
    struct houji_bt_shim *s,
    const uint8_t *data,
    size_t len,
    void (*pass_cb)(void *ctx, const uint8_t *bytes, size_t n),
    void *ctx)
{
    size_t i = 0;
    while (i < len) {
        if (!s->type) {
            uint8_t t = data[i++];
            if (t == 0x01u) {
                s->type = 0x01u;
                s->hdr_have = 0;
                s->hdr_need = 3u;
                s->body_rem = 0;
                s->cmd_buf[0] = 0x01u;
                s->cmd_len = 1u;
            } else if (t == 0x02u || t == 0x03u || t == 0x05u) {
                s->type = t;
                s->hdr_have = 0;
                s->hdr_need = (t == 0x03u) ? 3u : 4u;
                s->body_rem = 0;
                pass_cb(ctx, &t, 1u);
            } else {
                pass_cb(ctx, &t, 1u);
            }
        } else if (s->type == 0x01u) {
            if (s->hdr_need) {
                uint8_t b = data[i++];
                s->hdr[s->hdr_have++] = b;
                if (s->cmd_len < sizeof(s->cmd_buf)) s->cmd_buf[s->cmd_len++] = b;
                if (--s->hdr_need == 0) {
                    s->body_rem = s->hdr[2];
                    if (s->body_rem == 0) {
                        s->type = 0;
                        handle_complete_cmd(s, pass_cb, ctx);
                    }
                }
            } else {
                size_t take = len - i;
                if (take > s->body_rem) take = s->body_rem;
                if (s->cmd_len + take <= sizeof(s->cmd_buf)) {
                    memcpy(s->cmd_buf + s->cmd_len, data + i, take);
                    s->cmd_len = (uint16_t)(s->cmd_len + take);
                }
                i += take;
                s->body_rem -= (uint32_t)take;
                if (s->body_rem == 0) {
                    s->type = 0;
                    handle_complete_cmd(s, pass_cb, ctx);
                }
            }
        } else {
            /* Pass ACL (2), SCO (3), ISO (5) payloads straight through with zero buffering */
            if (s->hdr_need) {
                uint8_t b = data[i++];
                s->hdr[s->hdr_have++] = b;
                pass_cb(ctx, &b, 1u);
                if (--s->hdr_need == 0) {
                    s->body_rem = (s->type == 0x03u) ? s->hdr[2] :
                        (uint32_t)(s->hdr[2] | ((uint32_t)s->hdr[3] << 8)) &
                        (s->type == 0x05u ? 0x3fffu : 0xffffu);
                    if (s->body_rem == 0) s->type = 0;
                }
            } else {
                size_t take = len - i;
                if (take > s->body_rem) take = s->body_rem;
                pass_cb(ctx, data + i, take);
                i += take;
                s->body_rem -= (uint32_t)take;
                if (s->body_rem == 0) s->type = 0;
            }
        }
    }
}

bool houji_bt_shim_has_synth(const struct houji_bt_shim *s)
{
    return s && s->synth_len > 0u;
}

void houji_bt_shim_flush_rx(
    struct houji_bt_shim *s,
    uint32_t (*rx_cb)(void *ctx, const uint8_t *bytes, uint32_t n),
    void *ctx)
{
    while (s && s->synth_len > 0u) {
        uint16_t contig = (uint16_t)(sizeof(s->synth) - s->synth_head);
        if (contig > s->synth_len) contig = s->synth_len;
        uint32_t sent = rx_cb(ctx, s->synth + s->synth_head, contig);
        if (!sent) break;
        if (sent > contig) sent = contig;
        s->synth_head = (uint16_t)((s->synth_head + sent) % sizeof(s->synth));
        s->synth_len = (uint16_t)(s->synth_len - sent);
    }
}
