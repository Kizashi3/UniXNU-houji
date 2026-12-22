/* SPDX-License-Identifier: BSD-2-Clause */
/* Stage-A SM8650 5G data-call (DPM/WDA/WDS) & live ICMP/DNS TX/RX verifier over HoujiIpaV55. */
#ifndef HOUJI_CELL_DATA_TEST_H
#define HOUJI_CELL_DATA_TEST_H

#include "HoujiIpaV55.h"
#include "QcomQrtr.h"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <stdint.h>
#include <string.h>

namespace houji_cell_data {

enum Step {
    CD_IDLE = 0,
    CD_DPM_OPEN,
    CD_WDA_SET,
    CD_WDS_BIND,
    CD_WDS_FAMILY,
    CD_WDS_START,
    CD_WDS_SETTINGS,
    CD_PING,
    CD_DONE,
    CD_FAILED
};

constexpr uint32_t kSvcWds = 0x01u;
constexpr uint32_t kSvcWda = 0x1au;
constexpr uint32_t kSvcDpm = 0x2fu;
constexpr uint32_t kPortDataClient = 0x4006u;

struct State {
    Step     step;
    bool     waiting;
    uint16_t txn;
    uint16_t expectMsg;
    uint32_t expectSvc;
    uint64_t deadline;
    uint32_t dapTry;       /* 0 -> QMAPv5 (9), 1 -> QMAPv4 (8) */
    uint32_t startTry;     /* 0 -> default APN, 1 -> "cmnet" */
    uint32_t pktHandle;
    uint32_t ip4;          /* host-order IPv4 (MSB = first octet) */
    uint32_t gw4;
    uint32_t mask4;
    uint32_t dns1;
    uint32_t dns2;
    uint32_t mtu;
    uint32_t pingsSent;
    uint32_t pingsRcvd;
    uint32_t dnsRcvd;
    uint64_t nextPingAt;
};

static State gCd = {};

static inline void putLe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void putLe32(uint8_t *p, uint32_t v) { putLe16(p, (uint16_t)v); putLe16(p + 2, (uint16_t)(v >> 16)); }
static inline uint16_t getLe16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t getLe32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t addTlv(uint8_t *dst, uint8_t tag, const void *val, uint16_t len) {
    dst[0] = tag;
    putLe16(dst + 1, len);
    memcpy(dst + 3, val, len);
    return 3u + len;
}
static inline uint32_t addTlvU8(uint8_t *dst, uint8_t tag, uint8_t v) { return addTlv(dst, tag, &v, 1); }
static inline uint32_t addTlvU32(uint8_t *dst, uint8_t tag, uint32_t v) {
    uint8_t b[4]; putLe32(b, v); return addTlv(dst, tag, b, 4);
}
static inline uint32_t addTlvEp(uint8_t *dst, uint8_t tag) {
    uint8_t b[8]; putLe32(b, 4u /* EMBEDDED */); putLe32(b + 4, 1u /* iface 1 */);
    return addTlv(dst, tag, b, 8);
}

static uint16_t inetCsum(const uint8_t *buf, uint32_t len) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        sum += ((uint32_t)buf[i] << 8) | buf[i + 1];
    }
    if (len & 1u) sum += (uint32_t)buf[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return (uint16_t)~sum;
}

static void sendIcmpEcho(uint32_t srcIp, uint32_t dstIp, uint16_t seq) {
    uint8_t pkt[64];
    memset(pkt, 0, sizeof pkt);
    /* IPv4 header (20 bytes) */
    pkt[0] = 0x45; /* v4, IHL=5 */
    pkt[2] = 0; pkt[3] = sizeof pkt;
    pkt[4] = 0x48; pkt[5] = (uint8_t)seq; /* ID */
    pkt[6] = 0x40; pkt[7] = 0x00;         /* DF */
    pkt[8] = 64;                          /* TTL */
    pkt[9] = 1;                           /* ICMP */
    pkt[12] = (uint8_t)(srcIp >> 24); pkt[13] = (uint8_t)(srcIp >> 16);
    pkt[14] = (uint8_t)(srcIp >> 8);  pkt[15] = (uint8_t)srcIp;
    pkt[16] = (uint8_t)(dstIp >> 24); pkt[17] = (uint8_t)(dstIp >> 16);
    pkt[18] = (uint8_t)(dstIp >> 8);  pkt[19] = (uint8_t)dstIp;
    const uint16_t ipSum = inetCsum(pkt, 20);
    pkt[10] = (uint8_t)(ipSum >> 8); pkt[11] = (uint8_t)ipSum;

    /* ICMP Echo Request (44 bytes) */
    pkt[20] = 8; pkt[21] = 0; /* Echo Request */
    pkt[24] = 0x48; pkt[25] = 0x4a; /* id = "HJ" */
    pkt[26] = (uint8_t)(seq >> 8); pkt[27] = (uint8_t)seq;
    for (unsigned i = 28; i < sizeof pkt; ++i) pkt[i] = (uint8_t)i;
    const uint16_t icmpSum = inetCsum(pkt + 20, sizeof pkt - 20);
    pkt[22] = (uint8_t)(icmpSum >> 8); pkt[23] = (uint8_t)icmpSum;

    const int rc = houji_ipa_send_ip(1u, pkt, sizeof pkt);
    IOLog("HOUJI DATA: TX ICMP echo seq=%u %u.%u.%u.%u -> %u.%u.%u.%u rc=%d\n",
          seq,
          (srcIp >> 24) & 0xff, (srcIp >> 16) & 0xff, (srcIp >> 8) & 0xff, srcIp & 0xff,
          (dstIp >> 24) & 0xff, (dstIp >> 16) & 0xff, (dstIp >> 8) & 0xff, dstIp & 0xff, rc);
}

static void sendDnsQuery(uint32_t srcIp, uint32_t dstIp) {
    /* Minimal DNS A query for "apple.com" */
    static const uint8_t kDnsPayload[] = {
        0x48, 0x4a, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x05, 'a', 'p', 'p', 'l', 'e', 0x03, 'c', 'o', 'm', 0x00,
        0x00, 0x01, 0x00, 0x01
    };
    const uint32_t udpLen = 8u + sizeof kDnsPayload;
    const uint32_t totalLen = 20u + udpLen;
    uint8_t pkt[20u + 8u + sizeof kDnsPayload];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0x45;
    pkt[2] = (uint8_t)(totalLen >> 8); pkt[3] = (uint8_t)totalLen;
    pkt[4] = 0x48; pkt[5] = 0x53;
    pkt[6] = 0x40;
    pkt[8] = 64;
    pkt[9] = 17; /* UDP */
    pkt[12] = (uint8_t)(srcIp >> 24); pkt[13] = (uint8_t)(srcIp >> 16);
    pkt[14] = (uint8_t)(srcIp >> 8);  pkt[15] = (uint8_t)srcIp;
    pkt[16] = (uint8_t)(dstIp >> 24); pkt[17] = (uint8_t)(dstIp >> 16);
    pkt[18] = (uint8_t)(dstIp >> 8);  pkt[19] = (uint8_t)dstIp;
    const uint16_t ipSum = inetCsum(pkt, 20);
    pkt[10] = (uint8_t)(ipSum >> 8); pkt[11] = (uint8_t)ipSum;

    /* UDP header (sport=53053, dport=53, csum=0 valid for IPv4) */
    pkt[20] = (uint8_t)(53053 >> 8); pkt[21] = (uint8_t)(53053 & 0xff);
    pkt[22] = 0; pkt[23] = 53;
    pkt[24] = (uint8_t)(udpLen >> 8); pkt[25] = (uint8_t)udpLen;
    memcpy(pkt + 28, kDnsPayload, sizeof kDnsPayload);

    const int rc = houji_ipa_send_ip(1u, pkt, totalLen);
    IOLog("HOUJI DATA: TX DNS query apple.com -> %u.%u.%u.%u:53 rc=%d\n",
          (dstIp >> 24) & 0xff, (dstIp >> 16) & 0xff, (dstIp >> 8) & 0xff, dstIp & 0xff, rc);
}

static void onRxIp(uint32_t mux, const uint8_t *ip, uint32_t len, uint32_t ver) {
    if (ver == 4u && len >= 20u) {
        const uint8_t ihl = (uint8_t)((ip[0] & 0x0fu) * 4u);
        const uint8_t proto = ip[9];
        if (proto == 1u && len >= (uint32_t)ihl + 8u) {
            const uint8_t type = ip[ihl + 0];
            const uint8_t code = ip[ihl + 1];
            const uint16_t id  = (uint16_t)(((uint16_t)ip[ihl + 4] << 8) | ip[ihl + 5]);
            const uint16_t seq = (uint16_t)(((uint16_t)ip[ihl + 6] << 8) | ip[ihl + 7]);
            if (type == 0u) ++gCd.pingsRcvd;
            IOLog("HOUJI DATA: RX IPv4 ICMP mux=%u %u.%u.%u.%u -> %u.%u.%u.%u len=%u type=%u code=%u id=0x%x seq=%u\n",
                  mux, ip[12], ip[13], ip[14], ip[15], ip[16], ip[17], ip[18], ip[19],
                  len, type, code, id, seq);
        } else if (proto == 17u && len >= (uint32_t)ihl + 20u) {
            const uint16_t sport = (uint16_t)(((uint16_t)ip[ihl + 0] << 8) | ip[ihl + 1]);
            const uint16_t dport = (uint16_t)(((uint16_t)ip[ihl + 2] << 8) | ip[ihl + 3]);
            const uint16_t dnsId = (uint16_t)(((uint16_t)ip[ihl + 8] << 8) | ip[ihl + 9]);
            const uint16_t anCnt = (uint16_t)(((uint16_t)ip[ihl + 14] << 8) | ip[ihl + 15]);
            if (sport == 53u) ++gCd.dnsRcvd;
            IOLog("HOUJI DATA: RX IPv4 UDP mux=%u %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u len=%u dns_id=0x%x an=%u\n",
                  mux, ip[12], ip[13], ip[14], ip[15], sport, ip[16], ip[17], ip[18], ip[19], dport,
                  len, dnsId, anCnt);
        } else {
            IOLog("HOUJI DATA: RX IPv4 mux=%u proto=%u %u.%u.%u.%u -> %u.%u.%u.%u len=%u\n",
                  mux, proto, ip[12], ip[13], ip[14], ip[15], ip[16], ip[17], ip[18], ip[19], len);
        }
    } else {
        IOLog("HOUJI DATA: RX IPv%u mux=%u len=%u\n", ver, mux, len);
    }
}

static bool sendQmi(QcomQrtr *qrtr, uint32_t svc, uint16_t msg, const uint8_t *tlvs, uint16_t tlvLen) {
    const int idx = qcom_qrtr_find_remote(qrtr, svc);
    if (idx < 0) return false;
    uint8_t buf[160];
    if (7u + tlvLen > sizeof buf) return false;
    gCd.txn = (uint16_t)((gCd.txn + 1u) & 0xffffu);
    if (!gCd.txn) gCd.txn = 1;
    buf[0] = QCOM_QMI_REQUEST;
    putLe16(buf + 1, gCd.txn);
    putLe16(buf + 3, msg);
    putLe16(buf + 5, tlvLen);
    if (tlvLen) memcpy(buf + 7, tlvs, tlvLen);
    const auto &srv = qrtr->remote[idx];
    if (qcom_qrtr_send_data(qrtr, kPortDataClient, srv.node, srv.port, buf, 7u + tlvLen) != 0) return false;
    gCd.waiting = true;
    gCd.expectSvc = svc;
    gCd.expectMsg = msg;
    clock_interval_to_deadline(8000, kMillisecondScale, &gCd.deadline);
    return true;
}

static void reset() {
    memset(&gCd, 0, sizeof gCd);
}

static void onQmiReply(const uint8_t *data, uint32_t length) {
    QcomQmiMessage m = {};
    if (qcom_qmi_parse(data, length, &m) || m.type != QCOM_QMI_RESPONSE) return;
    if (!gCd.waiting || m.transaction != gCd.txn || m.message != gCd.expectMsg) return;
    gCd.waiting = false;

    uint32_t rsz = 0;
    const uint8_t *res = qcom_qmi_tlv(&m, 0x02, &rsz);
    const uint16_t err = (res && rsz >= 4u) ? (getLe16(res) ? getLe16(res + 2) : 0u) : 0xffffu;

    switch (gCd.step) {
    case CD_DPM_OPEN:
        IOLog("HOUJI DATA: DPM OpenPort err=0x%x\n", err);
        gCd.step = CD_WDA_SET;
        break;
    case CD_WDA_SET: {
        uint32_t sz = 0;
        const uint8_t *v;
        const uint32_t llp = ((v = qcom_qmi_tlv(&m, 0x11, &sz)) && sz >= 4) ? getLe32(v) : 0xffffffffu;
        const uint32_t ul  = ((v = qcom_qmi_tlv(&m, 0x12, &sz)) && sz >= 4) ? getLe32(v) : 0xffffffffu;
        const uint32_t dl  = ((v = qcom_qmi_tlv(&m, 0x13, &sz)) && sz >= 4) ? getLe32(v) : 0xffffffffu;
        const uint32_t dg  = ((v = qcom_qmi_tlv(&m, 0x15, &sz)) && sz >= 4) ? getLe32(v) : 0xffffffffu;
        const uint32_t dsz = ((v = qcom_qmi_tlv(&m, 0x16, &sz)) && sz >= 4) ? getLe32(v) : 0xffffffffu;
        IOLog("HOUJI DATA: WDA SetDataFormat try=%u err=0x%x llp=%u ul=%u dl=%u dgram=%u sz=%u\n",
              gCd.dapTry, err, llp, ul, dl, dg, dsz);
        if ((err != 0 || (dl != 9u && dl != 8u)) && gCd.dapTry == 0) {
            gCd.dapTry = 1; /* retry QMAPv4 */
        } else {
            houji_ipa_set_qmap_version(dl == 9u ? 5u : (dl == 8u ? 4u : 1u));
            gCd.step = CD_WDS_BIND;
        }
        break;
    }
    case CD_WDS_BIND:
        IOLog("HOUJI DATA: WDS BindMuxDataPort (mux=1) err=0x%x\n", err);
        gCd.step = (err == 0) ? CD_WDS_FAMILY : CD_FAILED;
        break;
    case CD_WDS_FAMILY:
        IOLog("HOUJI DATA: WDS SetIpFamily (IPv4) err=0x%x\n", err);
        gCd.step = CD_WDS_START;
        break;
    case CD_WDS_START: {
        uint32_t sz = 0;
        const uint8_t *v;
        if (err == 0) {
            gCd.pktHandle = ((v = qcom_qmi_tlv(&m, 0x01, &sz)) && sz >= 4) ? getLe32(v) : 0u;
            IOLog("HOUJI DATA: WDS StartNetworkInterface OK! handle=0x%x\n", gCd.pktHandle);
            gCd.step = CD_WDS_SETTINGS;
        } else {
            const uint16_t cer = ((v = qcom_qmi_tlv(&m, 0x10, &sz)) && sz >= 2) ? getLe16(v) : 0xffffu;
            const uint16_t vtype = ((v = qcom_qmi_tlv(&m, 0x11, &sz)) && sz >= 4) ? getLe16(v) : 0xffffu;
            const uint16_t vcode = (v && sz >= 4) ? getLe16(v + 2) : 0xffffu;
            IOLog("HOUJI DATA: WDS StartNetworkInterface try=%u err=0x%x cer=%u verbose=(%u,%u)\n",
                  gCd.startTry, err, cer, vtype, vcode);
            if (gCd.startTry == 0) gCd.startTry = 1;
            else gCd.step = CD_FAILED;
        }
        break;
    }
    case CD_WDS_SETTINGS: {
        uint32_t sz = 0;
        const uint8_t *v;
        if ((v = qcom_qmi_tlv(&m, 0x1e, &sz)) && sz >= 4) gCd.ip4   = getLe32(v);
        if ((v = qcom_qmi_tlv(&m, 0x20, &sz)) && sz >= 4) gCd.gw4   = getLe32(v);
        if ((v = qcom_qmi_tlv(&m, 0x21, &sz)) && sz >= 4) gCd.mask4 = getLe32(v);
        if ((v = qcom_qmi_tlv(&m, 0x15, &sz)) && sz >= 4) gCd.dns1  = getLe32(v);
        if ((v = qcom_qmi_tlv(&m, 0x16, &sz)) && sz >= 4) gCd.dns2  = getLe32(v);
        if ((v = qcom_qmi_tlv(&m, 0x29, &sz)) && sz >= 4) gCd.mtu   = getLe32(v);
        IOLog("HOUJI DATA: WDS Settings err=0x%x ip=%u.%u.%u.%u gw=%u.%u.%u.%u mask=%u.%u.%u.%u dns1=%u.%u.%u.%u dns2=%u.%u.%u.%u mtu=%u\n",
              err,
              (gCd.ip4 >> 24) & 0xff, (gCd.ip4 >> 16) & 0xff, (gCd.ip4 >> 8) & 0xff, gCd.ip4 & 0xff,
              (gCd.gw4 >> 24) & 0xff, (gCd.gw4 >> 16) & 0xff, (gCd.gw4 >> 8) & 0xff, gCd.gw4 & 0xff,
              (gCd.mask4 >> 24) & 0xff, (gCd.mask4 >> 16) & 0xff, (gCd.mask4 >> 8) & 0xff, gCd.mask4 & 0xff,
              (gCd.dns1 >> 24) & 0xff, (gCd.dns1 >> 16) & 0xff, (gCd.dns1 >> 8) & 0xff, gCd.dns1 & 0xff,
              (gCd.dns2 >> 24) & 0xff, (gCd.dns2 >> 16) & 0xff, (gCd.dns2 >> 8) & 0xff, gCd.dns2 & 0xff,
              gCd.mtu);
        if (gCd.ip4) {
            gCd.step = CD_PING;
            gCd.nextPingAt = 0;
        } else {
            gCd.step = CD_FAILED;
        }
        break;
    }
    default:
        break;
    }
}

static void step(QcomQrtr *qrtr, bool nasReady) {
    if (gCd.waiting) {
        if (mach_absolute_time() >= gCd.deadline) {
            IOLog("HOUJI DATA: QMI timeout step=%u svc=0x%x msg=0x%x\n", (unsigned)gCd.step, gCd.expectSvc, gCd.expectMsg);
            gCd.waiting = false;
            gCd.step = CD_FAILED;
        }
        return;
    }

    uint8_t tlvs[96];
    uint32_t w = 0;

    switch (gCd.step) {
    case CD_IDLE:
        if (!houji_ipa_is_ready() || !nasReady) return;
        IOLog("HOUJI DATA: IPA+5G ready -> starting DPM/WDA/WDS data call!\n");
        gCd.step = CD_DPM_OPEN;
        /* fallthrough */
    case CD_DPM_OPEN:
        if (qcom_qrtr_find_remote(qrtr, kSvcDpm) < 0) {
            IOLog("HOUJI DATA: DPM service absent, skipping to WDA\n");
            gCd.step = CD_WDA_SET;
            return;
        }
        {
            uint8_t port[17];
            port[0] = 1; /* 1 hardware port entry */
            putLe32(port + 1, 4u);                        /* EMBEDDED */
            putLe32(port + 5, 1u);                        /* iface 1 */
            putLe32(port + 9, HOUJI_IPA_EP_AP_MODEM_TX);  /* 2 */
            putLe32(port + 13, HOUJI_IPA_EP_AP_MODEM_RX); /* 23 */
            w = addTlv(tlvs, 0x11, port, sizeof port);
            sendQmi(qrtr, kSvcDpm, 0x0020u, tlvs, (uint16_t)w);
        }
        break;
    case CD_WDA_SET: {
        const uint32_t dap = (gCd.dapTry == 0) ? 9u /* QMAPv5 */ : 8u /* QMAPv4 */;
        w += addTlvU32(tlvs + w, 0x11, 2u);     /* RAW_IP */
        w += addTlvU32(tlvs + w, 0x12, dap);    /* UL_DAP */
        w += addTlvU32(tlvs + w, 0x13, dap);    /* DL_DAP */
        w += addTlvU32(tlvs + w, 0x15, 32u);    /* DL max datagrams */
        w += addTlvU32(tlvs + w, 0x16, 32768u); /* DL max size */
        w += addTlvEp(tlvs + w, 0x17);
        sendQmi(qrtr, kSvcWda, 0x0020u, tlvs, (uint16_t)w);
        break;
    }
    case CD_WDS_BIND:
        w += addTlvEp(tlvs + w, 0x10);
        w += addTlvU8(tlvs + w, 0x11, 1u); /* mux_id = 1 */
        sendQmi(qrtr, kSvcWds, 0x00a2u, tlvs, (uint16_t)w);
        break;
    case CD_WDS_FAMILY:
        w += addTlvU8(tlvs + w, 0x01, 4u); /* IPv4 */
        sendQmi(qrtr, kSvcWds, 0x004du, tlvs, (uint16_t)w);
        break;
    case CD_WDS_START:
        if (gCd.startTry == 1) {
            static const char kApn[] = "cmnet";
            w += addTlv(tlvs + w, 0x14, kApn, sizeof(kApn) - 1u);
        }
        w += addTlvU8(tlvs + w, 0x19, 4u); /* IPv4 */
        sendQmi(qrtr, kSvcWds, 0x0020u, tlvs, (uint16_t)w);
        break;
    case CD_WDS_SETTINGS:
        w += addTlvU32(tlvs + w, 0x10, 0x00001710u); /* DNS + IP + GW + Mask + MTU */
        sendQmi(qrtr, kSvcWds, 0x002du, tlvs, (uint16_t)w);
        break;
    case CD_PING:
        if (mach_absolute_time() < gCd.nextPingAt) return;
        if (gCd.pingsSent < 3u) {
            ++gCd.pingsSent;
            sendIcmpEcho(gCd.ip4, 0xdf050505u /* 223.5.5.5 */, (uint16_t)gCd.pingsSent);
            if (gCd.pingsSent == 1u) {
                const uint32_t dns = gCd.dns1 ? gCd.dns1 : 0xdf050505u;
                sendDnsQuery(gCd.ip4, dns);
            }
            if (gCd.pingsSent == 2u && gCd.dns1) {
                sendIcmpEcho(gCd.ip4, gCd.dns1, 100u);
            }
            clock_interval_to_deadline(1500, kMillisecondScale, &gCd.nextPingAt);
        } else {
            IOLog("HOUJI DATA: ping test done sent=%u icmp_rcvd=%u dns_rcvd=%u\n",
                  gCd.pingsSent, gCd.pingsRcvd, gCd.dnsRcvd);
            gCd.step = CD_DONE;
        }
        break;
    default:
        break;
    }
}

} // namespace houji_cell_data

#endif /* HOUJI_CELL_DATA_TEST_H */
