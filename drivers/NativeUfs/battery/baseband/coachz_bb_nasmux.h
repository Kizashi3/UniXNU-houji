/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * QMI_NAS (service 0x03) QRTR port multiplexer for SM8650 MPSS.
 *
 * iOS 18 CommCenter opens ~19 concurrent QMI_NAS clients on qmux1 (odd CIDs bound to Primary
 * subscription 0, even CIDs bound to Secondary subscription 1, plus unbound globals). Qualcomm
 * SM8650 MPSS enforces a hard limit of 10 concurrent QRTR client ports on QMI_NAS, causing every
 * client >= 11 (notably signal strength GetSigInfo 0x004f / SigInfoInd 0x0051, CellLocationInfo
 * 0x006c, and APACS/cell monitor clients) to fail permanently with QMI_ERR_CLIENT_IDS_EXHAUSTED (0x5).
 *
 * This multiplexer maps all host QMI_NAS clients onto 3 pooled QRTR ports (0x4200 = Primary sub 0,
 * 0x4201 = Secondary sub 1, 0x4202 = Unbound/default), remapping 16-bit QMI transaction IDs for
 * exact per-client response delivery, OR-unioning NAS 0x0003 IndicationRegister boolean TLVs so
 * no client can disable another client's indications on a shared pool, and routing indications back
 * to the registered host clients in that pool.
 */
#ifndef COACHZ_BB_NASMUX_H
#define COACHZ_BB_NASMUX_H

#include <stdint.h>
#include "coachz_bb_qmux.h"

#define CBN_SVC_NAS         0x03u
#define CBN_MSG_IND_REG     0x0003u
#define CBN_MSG_BIND_SUB    0x0045u

#define CBN_PORT_BASE       0x4200u
#define CBN_POOL_SUB0       0u
#define CBN_POOL_SUB1       1u
#define CBN_POOL_UNBOUND    2u
#define CBN_POOLS           3u

#define CBN_INFLIGHT          128u
#define CBN_TXN_EXPIRE_MS     30000u
#define CBN_INTERNAL_TXN_BASE 0xff00u

struct cbn_client {
    uint8_t active;
    uint8_t pool;
    uint8_t channel;
    uint8_t cid;
    uint8_t ind_known;
    uint8_t ind_on[32]; /* 256-bit bitmap of 1-byte TLV tags enabled in NAS 0x0003 */
};

struct cbn_txn {
    uint32_t ts_ms;
    uint16_t modem_txn;
    uint16_t host_txn;
    uint16_t msg_id;
    uint8_t  used;
    uint8_t  pool;
    uint8_t  channel;
    uint8_t  host_cid;
};

struct cbn_mux {
    struct cbn_client client[CBQ_MAX_CLIENTS];
    struct cbn_txn inflight[CBN_INFLIGHT];
    uint16_t next_txn;
    uint8_t  pool_used[CBN_POOLS];
    uint8_t  pool_release_pending[CBN_POOLS];
    uint32_t req_muxed, resp_matched, resp_orphan, ind_delivered, txn_evicted;
};

static inline void cbn_init(struct cbn_mux *m)
{
    __builtin_memset(m, 0, sizeof *m);
    m->next_txn = 1u;
}

static inline int cbn_is_port(uint32_t port)
{
    return port >= CBN_PORT_BASE && port < CBN_PORT_BASE + CBN_POOLS;
}

static inline void cbn_bit_set(uint8_t bits[32], uint8_t tag, int on)
{
    if (on) bits[tag >> 3] |= (uint8_t)(1u << (tag & 7u));
    else    bits[tag >> 3] &= (uint8_t)~(1u << (tag & 7u));
}

static inline int cbn_bit_get(const uint8_t bits[32], uint8_t tag)
{
    return (bits[tag >> 3] & (uint8_t)(1u << (tag & 7u))) != 0;
}

static inline uint32_t cbn_pool_active_count(const struct cbn_mux *m, uint32_t pool)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++)
        if (m->client[i].active && m->client[i].pool == pool) n++;
    return n;
}

static inline uint32_t cbn_pool_inflight_count(const struct cbn_mux *m, uint32_t pool)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < CBN_INFLIGHT; i++)
        if (m->inflight[i].used && m->inflight[i].pool == pool) n++;
    return n;
}

static inline void cbn_maybe_schedule_release(struct cbn_mux *m, uint32_t pool)
{
    if (pool < CBN_POOLS && m->pool_used[pool] &&
        !cbn_pool_active_count(m, pool) && !cbn_pool_inflight_count(m, pool)) {
        m->pool_release_pending[pool] = 1u;
        m->pool_used[pool] = 0u;
    }
}

static inline void cbn_free_slot(struct cbn_mux *m, unsigned slot)
{
    if (slot >= CBQ_MAX_CLIENTS || !m->client[slot].active) return;
    const uint32_t pool = m->client[slot].pool;
    const uint8_t ch = m->client[slot].channel;
    const uint8_t cid = m->client[slot].cid;
    __builtin_memset(&m->client[slot], 0, sizeof m->client[slot]);
    for (unsigned i = 0; i < CBN_INFLIGHT; i++) {
        if (m->inflight[i].used && m->inflight[i].channel == ch && m->inflight[i].host_cid == cid)
            m->inflight[i].used = 0;
    }
    cbn_maybe_schedule_release(m, pool);
}

/* Keep cbn_mux in strict lockstep with cbq_bridge whenever clients are freed/synced/reset. */
static inline void cbn_sync_freed(struct cbn_mux *m, const struct cbq_bridge *b)
{
    int any_freed = 0;
    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
        if (!m->client[i].active) continue;
        const struct cbq_client *c = &b->client[i];
        if (!c->used || c->channel >= CBQ_CHANNELS || c->service != CBN_SVC_NAS ||
            c->channel != m->client[i].channel || c->cid != m->client[i].cid) {
            cbn_free_slot(m, i);
            any_freed = 1;
        }
    }
    if (any_freed) {
        for (unsigned p = 0; p < CBN_POOLS; p++) cbn_maybe_schedule_release(m, p);
    }
}

static inline void cbn_reset_all(struct cbn_mux *m)
{
    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
        if (m->client[i].active) __builtin_memset(&m->client[i], 0, sizeof m->client[i]);
    }
    __builtin_memset(m->inflight, 0, sizeof m->inflight);
    for (unsigned p = 0; p < CBN_POOLS; p++) {
        if (m->pool_used[p]) {
            m->pool_release_pending[p] = 1u;
            m->pool_used[p] = 0u;
        }
    }
}

static inline uint32_t cbn_take_release(struct cbn_mux *m)
{
    for (unsigned p = 0; p < CBN_POOLS; p++) {
        if (m->pool_release_pending[p]) {
            m->pool_release_pending[p] = 0u;
            return CBN_PORT_BASE + p;
        }
    }
    return 0u;
}

static inline void cbn_requeue_release(struct cbn_mux *m, uint32_t port)
{
    if (cbn_is_port(port)) m->pool_release_pending[port - CBN_PORT_BASE] = 1u;
}

static inline int cbn_sdu_valid(const uint8_t *sdu, uint32_t n)
{
    if (n < CBQ_SDU_HDR) return 0;
    const uint32_t tlen = cbq_rd16(sdu + 5);
    if (CBQ_SDU_HDR + tlen > n) return 0;
    uint32_t at = CBQ_SDU_HDR, end = CBQ_SDU_HDR + tlen;
    while (at < end) {
        if (end - at < 3u) return 0;
        const uint32_t l = cbq_rd16(sdu + at + 1);
        if (3u + l > end - at) return 0;
        at += 3u + l;
    }
    return 1;
}

static inline int cbn_txn_in_use(const struct cbn_mux *m, uint32_t pool, uint16_t txn)
{
    for (unsigned i = 0; i < CBN_INFLIGHT; i++)
        if (m->inflight[i].used && m->inflight[i].pool == pool && m->inflight[i].modem_txn == txn)
            return 1;
    return 0;
}

static inline uint16_t cbn_alloc_txn(struct cbn_mux *m, uint32_t pool, uint8_t channel, uint8_t host_cid,
                                     uint16_t host_txn, uint16_t msg_id, uint32_t now_ms)
{
    /* Pick a unique non-zero modem transaction id below CBN_INTERNAL_TXN_BASE for this pool. */
    uint16_t mtxn = m->next_txn;
    for (unsigned tries = 0; tries < (CBN_INTERNAL_TXN_BASE - 1u); tries++) {
        if (!mtxn || mtxn >= CBN_INTERNAL_TXN_BASE) mtxn = 1u;
        if (!cbn_txn_in_use(m, pool, mtxn)) break;
        mtxn++;
    }
    m->next_txn = (uint16_t)(mtxn + 1u);
    if (!m->next_txn || m->next_txn >= CBN_INTERNAL_TXN_BASE) m->next_txn = 1u;

    /* Find a free or expired slot; otherwise evict the oldest entry. */
    int pick = -1;
    int oldest = 0;
    uint32_t oldest_age = 0;
    for (unsigned i = 0; i < CBN_INFLIGHT; i++) {
        if (!m->inflight[i].used) { pick = (int)i; break; }
        const uint32_t age = now_ms - m->inflight[i].ts_ms;
        if (age >= CBN_TXN_EXPIRE_MS) { pick = (int)i; m->txn_evicted++; break; }
        if (age >= oldest_age) { oldest_age = age; oldest = (int)i; }
    }
    if (pick < 0) { pick = oldest; m->txn_evicted++; }
    m->inflight[pick] = (struct cbn_txn){
        now_ms, mtxn, host_txn, msg_id, 1u, (uint8_t)pool, channel, host_cid
    };
    return mtxn;
}

/*
 * Prepare an outgoing host QMI_NAS request SDU for transmission over the pooled QRTR port.
 * Writes the rewritten SDU (with remapped txn and, for NAS 0x0003, unioned TLV flags) into `out`
 * and sets `*out_port`. Returns output SDU length, or 0 on error.
 */
static inline uint32_t cbn_to_modem(struct cbn_mux *m, uint32_t slot, uint8_t channel, uint8_t host_cid,
                                    const uint8_t *sdu, uint32_t n, uint32_t now_ms,
                                    uint8_t *out, uint32_t room, uint32_t *out_port)
{
    if (slot >= CBQ_MAX_CLIENTS || n < CBQ_SDU_HDR || n > room || sdu[0] != CBQ_QMI_REQUEST) return 0u;
    struct cbn_client *cl = &m->client[slot];
    if (!cl->active || cl->channel != channel || cl->cid != host_cid) {
        if (cl->active) cbn_free_slot(m, slot);
        cl->active = 1u;
        cl->pool = CBN_POOL_UNBOUND;
        cl->channel = channel;
        cl->cid = host_cid;
        cl->ind_known = 0u;
        __builtin_memset(cl->ind_on, 0, sizeof cl->ind_on);
        /* QMI_NAS TLV 0x13 (ServingSystemInd 0x0024) is enabled by default on new NAS clients. */
        cbn_bit_set(cl->ind_on, 0x13u, 1);
    }

    const uint16_t host_txn = cbq_rd16(sdu + 1);
    const uint16_t msg_id   = cbq_rd16(sdu + 3);
    const uint32_t tlen     = cbq_rd16(sdu + 5);
    const int valid_tlvs    = cbn_sdu_valid(sdu, n);

    /* NAS 0x0045 BindSubscription: move client to the subscription's dedicated pool before sending.
     * Keep old_pool (typically UNBOUND 0x4202) open so any pre-bind inflight txns or later clients stay intact. */
    if (msg_id == CBN_MSG_BIND_SUB && valid_tlvs) {
        uint32_t vlen = 0;
        const uint8_t *v = cbq_tlv(sdu + CBQ_SDU_HDR, tlen, 0x01u, &vlen);
        if (v && vlen >= 1u) {
            const uint8_t new_pool = (v[0] == 0u) ? CBN_POOL_SUB0 :
                                     (v[0] == 1u) ? CBN_POOL_SUB1 : CBN_POOL_UNBOUND;
            cl->pool = new_pool;
        }
    }

    const uint32_t pool = cl->pool;
    for (uint32_t i = 0; i < n; i++) out[i] = sdu[i];

    /* NAS 0x0003 IndicationRegister: record per-client 1-byte flags and OR-union across active pool clients.
     * Always keep default-ON TLV 0x13 (ServingSystemInd) enabled on the pooled modem port and filter on RX. */
    if (msg_id == CBN_MSG_IND_REG && valid_tlvs) {
        cl->ind_known = 1u;
        const uint32_t end = CBQ_SDU_HDR + tlen;
        for (uint32_t at = CBQ_SDU_HDR; at < end; ) {
            const uint8_t tag = sdu[at];
            const uint32_t l  = cbq_rd16(sdu + at + 1);
            if (l == 1u) cbn_bit_set(cl->ind_on, tag, sdu[at + 3] != 0u);
            at += 3u + l;
        }
        for (uint32_t at = CBQ_SDU_HDR; at < end; ) {
            const uint8_t tag = out[at];
            const uint32_t l  = cbq_rd16(out + at + 1);
            if (l == 1u && out[at + 3] == 0u) {
                if (tag == 0x13u) {
                    out[at + 3] = 1u;
                } else {
                    for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
                        if (m->client[i].active && m->client[i].pool == pool && cbn_bit_get(m->client[i].ind_on, tag)) {
                            out[at + 3] = 1u;
                            break;
                        }
                    }
                }
            }
            at += 3u + l;
        }
    }

    const uint16_t mtxn = cbn_alloc_txn(m, pool, channel, host_cid, host_txn, msg_id, now_ms);
    cbq_wr16(out + 1, mtxn);
    m->pool_used[pool] = 1u;
    m->req_muxed++;
    *out_port = CBN_PORT_BASE + pool;
    return n;
}

/* Match a QMI_NAS response arriving on a pooled QRTR port back to its originating host client. */
static inline int cbn_match_response(struct cbn_mux *m, uint32_t dst_port, const uint8_t *sdu, uint32_t n,
                                     uint8_t *out_channel, uint8_t *out_cid, uint16_t *out_host_txn)
{
    if (!cbn_is_port(dst_port) || n < CBQ_SDU_HDR || sdu[0] != CBQ_QMI_RESPONSE) return 0;
    const uint32_t pool = dst_port - CBN_PORT_BASE;
    const uint16_t mtxn = cbq_rd16(sdu + 1);
    const uint16_t msg  = cbq_rd16(sdu + 3);
    for (unsigned i = 0; i < CBN_INFLIGHT; i++) {
        struct cbn_txn *t = &m->inflight[i];
        if (t->used && t->pool == pool && t->modem_txn == mtxn && t->msg_id == msg) {
            *out_channel  = t->channel;
            *out_cid      = t->host_cid;
            *out_host_txn = t->host_txn;
            t->used = 0u;
            m->resp_matched++;
            return 1;
        }
    }
    m->resp_orphan++;
    return 0;
}

/* Map standard QMI_NAS indication IDs to their NAS 0x0003 IndicationRegister TLV tag (0 = unsolicited/broadcast). */
static inline uint8_t cbn_ind_tag(uint16_t msg_id)
{
    switch (msg_id) {
    case 0x0024u: return 0x13u; /* Serving System Ind (default ON until cleared by 0x13=0) */
    case 0x0034u: return 0x10u; /* System Selection Preference Ind */
    case 0x004cu: return 0x17u; /* Network Time Ind */
    case 0x004eu: return 0x18u; /* System Info Ind */
    case 0x0051u: return 0x19u; /* Sig Info Ind */
    case 0x0052u: return 0x1au; /* Err Rate Ind */
    case 0x0054u: return 0x16u; /* Managed Roaming Ind */
    case 0x0061u: return 0x26u; /* Operator Name Data Ind */
    case 0x0066u: return 0x23u; /* RF Band Info Ind */
    case 0x0068u: return 0x25u; /* Network Reject Ind */
    default:      return 0u;    /* Unsolicited (e.g. 0x003a, 0x013b) -> fan out to pool */
    }
}

/* Collect destination (channel, cid) targets for a QMI_NAS indication arriving on `dst_port`. */
static inline uint32_t cbn_ind_targets(struct cbn_mux *m, uint32_t dst_port, uint16_t msg_id,
                                       uint8_t *out_ch, uint8_t *out_cid, uint32_t max_targets)
{
    if (!cbn_is_port(dst_port)) return 0u;
    const uint32_t pool = dst_port - CBN_PORT_BASE;
    const uint8_t tag = cbn_ind_tag(msg_id);
    uint32_t count = 0u;
    if (tag) {
        for (unsigned i = 0; i < CBQ_MAX_CLIENTS && count < max_targets; i++) {
            const struct cbn_client *cl = &m->client[i];
            if (cl->active && cl->pool == pool && cbn_bit_get(cl->ind_on, tag)) {
                out_ch[count]  = cl->channel;
                out_cid[count] = cl->cid;
                count++;
            }
        }
    } else {
        /* Unsolicited indication: deliver to all active clients in pool. */
        for (unsigned i = 0; i < CBQ_MAX_CLIENTS && count < max_targets; i++) {
            const struct cbn_client *cl = &m->client[i];
            if (cl->active && cl->pool == pool) {
                out_ch[count]  = cl->channel;
                out_cid[count] = cl->cid;
                count++;
            }
        }
    }
    m->ind_delivered += count;
    return count;
}

#endif /* COACHZ_BB_NASMUX_H */
