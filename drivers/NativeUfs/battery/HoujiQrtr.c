/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* IPC router link to ADSP (GLINK "IPCRTR") + Service Locator + ADSP SSC (SNS_CLIENT_API 0x190) sensor hub client.
 * Subscribes to accel, gyro, mag, ambient_light, and proximity when ADSP sensor_pd publishes their SUIDs,
 * decodes IEEE-754 float32 payloads with pure integer math (-mgeneral-regs-only, zero FPU), applies
 * Xiaomi 14 verified axis orientations, and dispatches into HoujiNativeSensors (IOHIDDevice). */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "QcomQrtr.h"
#include "HoujiAdsp.h"

extern void IOLog(const char *format, ...);
extern void houji_sensors_accel(int32_t ax_mg, int32_t ay_mg, int32_t az_mg) __attribute__((weak));
extern void houji_sensors_gyro(int32_t gx_cdps, int32_t gy_cdps, int32_t gz_cdps) __attribute__((weak));
extern void houji_sensors_mag(int32_t mx_dut, int32_t my_dut, int32_t mz_dut) __attribute__((weak));
extern void houji_sensors_als(uint32_t lux) __attribute__((weak));
extern void houji_sensors_prox(uint8_t near) __attribute__((weak));

volatile int32_t native_qrtr_stats[16];
char native_qrtr_text[96];

enum {
    kLocalNode   = 1,
    kLocatorPort = 1,
    kSscService  = 0x190,
    kSscPortBase = 20, /* ports 20..25: 20=suid, 21=accel, 22=gyro, 23=mag, 24=als, 25=prox */
};

enum {
    SNS_ACCEL = 0,
    SNS_GYRO  = 1,
    SNS_MAG   = 2,
    SNS_ALS   = 3,
    SNS_PROX  = 4,
    SNS_COUNT = 5,
};

static const char *const kSnsTypes[SNS_COUNT] = {
    "accel", "gyro", "mag", "ambient_light", "proximity"
};

static const char *const kAudio[] = {"avs/audio", NULL};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd", 74, kAudio},
    {"msm/adsp/root_pd", 74, NULL},
    {"msm/adsp/sensor_pd", 74, NULL},
};

static QcomQrtr gQrtr;
static HoujiAdspChannel *gChannel;
static uint32_t gSscNode, gSscRemotePort;
static uint32_t gSscProbed;
static uint16_t gSscTxn;

typedef struct {
    uint64_t lo, hi;
    uint8_t  have_suid;
    uint8_t  subscribed;
    uint32_t rx_events;
    uint32_t sample_events;
} SscSensor;

static SscSensor gSns[SNS_COUNT];

static int send(void *context, const uint8_t *packet, uint32_t length)
{
    (void)context;
    return houji_adsp_send(gChannel, packet, length) ? -1 : 0;
}

static void hex(char *out, unsigned *at, unsigned cap, uint32_t value)
{
    char digits[8];
    unsigned n = 0;
    do { digits[n++] = "0123456789abcdef"[value & 15]; value >>= 4; } while (value && n < 8);
    while (n && *at + 1 < cap) out[(*at)++] = digits[--n];
}

static void counters(void)
{
    native_qrtr_stats[1] = (int32_t)gQrtr.rx_packets;
    native_qrtr_stats[2] = (int32_t)gQrtr.rx_data;
    native_qrtr_stats[3] = (int32_t)gQrtr.rx_bad;
    native_qrtr_stats[4] = (int32_t)gQrtr.tx_packets;
    native_qrtr_stats[5] = (int32_t)gQrtr.tx_refused;
    native_qrtr_stats[8] = gQrtr.hello_received ? (int32_t)gQrtr.remote_node : -1;
    native_qrtr_stats[9] = (int32_t)gQrtr.remote_count;
    native_qrtr_stats[12] = (int32_t)gQrtr.rx_unrouted;
    if (gQrtr.hello_received && native_qrtr_stats[0] == 2) native_qrtr_stats[0] = 3;
    unsigned at = 0;
    const unsigned cap = sizeof native_qrtr_text;
    for (uint32_t i = 0; i < gQrtr.remote_count && at + 4 < cap; ++i) {
        if (at) native_qrtr_text[at++] = ' ';
        hex(native_qrtr_text, &at, cap, gQrtr.remote[i].service);
        if (at + 1 < cap) native_qrtr_text[at++] = ':';
        hex(native_qrtr_text, &at, cap, gQrtr.remote[i].instance);
    }
    native_qrtr_text[at] = 0;
}

static void locator(void *context, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length)
{
    (void)context;
    uint8_t answer[480];
    QcomQmiMessage m;
    uint32_t size = 0;
    native_qrtr_stats[6]++;
    if (!qcom_qmi_parse(data, length, &m)) {
        const uint8_t *name = qcom_qmi_tlv(&m, 0x01, &size);
        if (name) native_qrtr_stats[13] = (int32_t)(size | (size ? (uint32_t)name[0] << 8 : 0));
    }
    const uint32_t n = qcom_servloc_answer(kDomains, sizeof kDomains / sizeof kDomains[0], data, length, answer, sizeof answer);
    if (n && !qcom_qrtr_send_data(q, port, node, from, answer, n)) native_qrtr_stats[7]++;
}

/* ---- Pure-integer protobuf & IEEE-754 float32 helpers (zero FPU) ---- */
static uint32_t ssc_put_varint(uint8_t *p, uint32_t v)
{
    uint32_t n = 0;
    while (v >= 0x80u) { p[n++] = (uint8_t)((v & 0x7fu) | 0x80u); v >>= 7; }
    p[n++] = (uint8_t)v;
    return n;
}

static uint32_t ssc_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ssc_rd64(const uint8_t *p)
{
    return (uint64_t)ssc_rd32(p) | ((uint64_t)ssc_rd32(p + 4) << 32);
}

static void ssc_wr64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)(v >> (i * 8));
}

static void ssc_wr32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (i * 8));
}

/* Convert IEEE-754 binary32 bits to (int32_t)(val * scale) using pure integer math. */
static int32_t f32_to_scaled(uint32_t bits, int32_t scale)
{
    int sign = (bits >> 31) ? -1 : 1;
    int exp = (int)((bits >> 23) & 0xffu) - 127;
    uint32_t frac = bits & 0x7fffffu;
    if (exp == -127 || exp == 128) return 0; /* zero/subnormal/NaN/Inf */
    uint64_t mant = (1ULL << 23) | (uint64_t)frac;
    uint64_t num = mant * (uint64_t)(scale < 0 ? -scale : scale);
    int shift = 23 - exp;
    uint64_t mag = 0;
    if (shift > 0) {
        if (shift >= 63) mag = 0;
        else mag = (num + (1ULL << (shift - 1))) >> shift;
    } else if (shift == 0) {
        mag = num;
    } else {
        int lsh = -shift;
        if (lsh > 30) mag = 0x7fffffffULL;
        else mag = num << lsh;
    }
    if (mag > 0x7fffffffULL) mag = 0x7fffffffULL;
    int32_t res = (int32_t)mag;
    return (scale < 0 ? -sign : sign) * res;
}

static int pb_read_varint(const uint8_t *buf, uint32_t len, uint32_t *pos, uint64_t *val)
{
    uint64_t v = 0;
    uint32_t sh = 0;
    while (*pos < len && sh < 64u) {
        uint8_t b = buf[(*pos)++];
        v |= (uint64_t)(b & 0x7fu) << sh;
        if (!(b & 0x80u)) { *val = v; return 1; }
        sh += 7u;
    }
    return 0;
}

static int pb_skip_field(const uint8_t *buf, uint32_t len, uint32_t *pos, uint32_t wt)
{
    uint64_t v = 0;
    if (wt == 0u) return pb_read_varint(buf, len, pos, &v);
    if (wt == 1u) { if (*pos + 8u > len) return 0; *pos += 8u; return 1; }
    if (wt == 2u) {
        if (!pb_read_varint(buf, len, pos, &v) || v > len - *pos) return 0;
        *pos += (uint32_t)v;
        return 1;
    }
    if (wt == 5u) { if (*pos + 4u > len) return 0; *pos += 4u; return 1; }
    return 0;
}

static void ssc_send_qmi(uint32_t lport, const uint8_t *pb, uint32_t pl)
{
    uint8_t qmi[220];
    if (pl + 12u > sizeof qmi) return;
    uint16_t tlv_len = (uint16_t)(2u + pl);
    uint16_t sdu_len = (uint16_t)(3u + tlv_len);
    uint16_t txn = ++gSscTxn;
    qmi[0] = 0u;
    qmi[1] = (uint8_t)txn; qmi[2] = (uint8_t)(txn >> 8);
    qmi[3] = 0x20u; qmi[4] = 0x00u; /* SNS_CLIENT_REQ_V01 */
    qmi[5] = (uint8_t)sdu_len; qmi[6] = (uint8_t)(sdu_len >> 8);
    qmi[7] = 0x01u;
    qmi[8] = (uint8_t)tlv_len; qmi[9] = (uint8_t)(tlv_len >> 8);
    qmi[10] = (uint8_t)pl; qmi[11] = (uint8_t)(pl >> 8);
    memcpy(qmi + 12u, pb, pl);
    qcom_qrtr_send_data(&gQrtr, lport, gSscNode, gSscRemotePort, qmi, 7u + sdu_len);
}

/* Subscribe to a sensor SUID on its dedicated QRTR local port (kSscPortBase + 1 + idx).
 * rate_bits: IEEE-754 float32 sample rate (e.g. 0x42480000 = 50.0 Hz, 0x41c80000 = 25.0 Hz), or 0 for ON_CHANGE (514). */
static void ssc_subscribe_sensor(int idx, uint32_t rate_bits)
{
    if (idx < 0 || idx >= SNS_COUNT || !gSns[idx].have_suid || gSns[idx].subscribed) return;
    gSns[idx].subscribed = 1;

    uint8_t cfg[16];
    uint32_t cl = 0;
    uint32_t msgid = 514u; /* SNS_STD_SENSOR_MSGID_SNS_STD_ON_CHANGE_CONFIG */
    if (rate_bits) {
        msgid = 513u; /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_CONFIG */
        cfg[cl++] = 0x0du; /* field 1 (sample_rate), wire type 5 (fixed32) */
        ssc_wr32(cfg + cl, rate_bits); cl += 4u;
    }

    uint8_t std_req[32];
    uint32_t st = 0;
    if (cl) {
        std_req[st++] = 0x12u; /* field 2 (payload) */
        st += ssc_put_varint(std_req + st, cl);
        memcpy(std_req + st, cfg, cl); st += cl;
    }

    uint8_t pb[128];
    uint32_t pl = 0;
    pb[pl++] = 0x0au; pb[pl++] = 18u;
    pb[pl++] = 0x09u; ssc_wr64(pb + pl, gSns[idx].lo); pl += 8u;
    pb[pl++] = 0x11u; ssc_wr64(pb + pl, gSns[idx].hi); pl += 8u;
    pb[pl++] = 0x15u; ssc_wr32(pb + pl, msgid); pl += 4u;
    /* field 3: suspend_config { client_proc_type=APSS(0), delivery_type=WAKEUP(0) } */
    pb[pl++] = 0x1au; pb[pl++] = 4u; pb[pl++] = 0x08u; pb[pl++] = 0x00u; pb[pl++] = 0x10u; pb[pl++] = 0x00u;
    /* field 4: request (sns_std_request) */
    pb[pl++] = 0x22u;
    pl += ssc_put_varint(pb + pl, st);
    if (st) { memcpy(pb + pl, std_req, st); pl += st; }

    ssc_send_qmi(kSscPortBase + 1u + (uint32_t)idx, pb, pl);
    IOLog("HOUJI SSC: subscribed '%s' port=%u msgid=%u lo=0x%016llx hi=0x%016llx\n",
          kSnsTypes[idx], kSscPortBase + 1u + (uint32_t)idx, msgid,
          (unsigned long long)gSns[idx].lo, (unsigned long long)gSns[idx].hi);
}

/* Parse a single sns_client_event_msg_sns_client_event (msgid + payload) for sensor idx. */
static void ssc_handle_sensor_event(int idx, uint32_t msgid, const uint8_t *pl, uint32_t plen)
{
    gSns[idx].rx_events++;
    if (idx == SNS_PROX && msgid == 769u) { /* SNS_PROXIMITY_MSGID_SNS_PROXIMITY_EVENT */
        uint32_t pos = 0;
        uint32_t ptype = 0;
        while (pos < plen) {
            uint64_t tag = 0;
            if (!pb_read_varint(pl, plen, &pos, &tag)) break;
            uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
            if (fn == 1u && wt == 0u) {
                uint64_t v = 0;
                if (pb_read_varint(pl, plen, &pos, &v)) ptype = (uint32_t)v;
            } else {
                if (!pb_skip_field(pl, plen, &pos, wt)) break;
            }
        }
        if (houji_sensors_prox) houji_sensors_prox(ptype == 1u ? 1u : 0u);
        return;
    }

    if (msgid != 1025u) return; /* SNS_STD_SENSOR_MSGID_SNS_STD_SENSOR_EVENT */
    uint32_t fbits[4] = {0, 0, 0, 0};
    uint32_t nf = 0;
    uint32_t pos = 0;
    while (pos < plen) {
        uint64_t tag = 0;
        if (!pb_read_varint(pl, plen, &pos, &tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 5u && pos + 4u <= plen) {
            if (nf < 4u) fbits[nf++] = ssc_rd32(pl + pos);
            pos += 4u;
        } else if (fn == 1u && wt == 2u) {
            uint64_t blen = 0;
            if (!pb_read_varint(pl, plen, &pos, &blen) || blen > plen - pos) break;
            uint32_t end = pos + (uint32_t)blen;
            while (pos + 4u <= end && nf < 4u) {
                fbits[nf++] = ssc_rd32(pl + pos);
                pos += 4u;
            }
            pos = end;
        } else {
            if (!pb_skip_field(pl, plen, &pos, wt)) break;
        }
    }
    if (!nf) return;

    gSns[idx].sample_events++;
    uint32_t se = gSns[idx].sample_events;
    if (idx == SNS_ACCEL && nf >= 3u) {
        /* ADSP reports m/s^2 in Android frame (+X right, +Y up, +Z out of screen when upright: y=+9.81).
         * Apple CoreMotion/IOHIDEventDriver gravity convention: upright portrait -> y=-1.000g (milli-g).
         * Scale m/s^2 -> milli-g: * 102 (1000 / 9.80665 ~= 101.97). Negate all 3 for Apple gravity sign. */
        int32_t ax = -f32_to_scaled(fbits[0], 102);
        int32_t ay = -f32_to_scaled(fbits[1], 102);
        int32_t az = -f32_to_scaled(fbits[2], 102);
        if (se <= 2u || (se % 500u) == 0u)
            IOLog("HOUJI SSC accel #%u: (%d, %d, %d) mg\n", se, ax, ay, az);
        if (houji_sensors_accel) houji_sensors_accel(ax, ay, az);
    } else if (idx == SNS_GYRO && nf >= 3u) {
        /* ADSP reports rad/s -> centi-deg/s: * 5730 (180/pi * 100 ~= 5729.58). */
        int32_t gx = f32_to_scaled(fbits[0], 5730);
        int32_t gy = f32_to_scaled(fbits[1], 5730);
        int32_t gz = f32_to_scaled(fbits[2], 5730);
        if (se <= 2u || (se % 500u) == 0u)
            IOLog("HOUJI SSC gyro #%u: (%d, %d, %d) cdps\n", se, gx, gy, gz);
        if (houji_sensors_gyro) houji_sensors_gyro(gx, gy, gz);
    } else if (idx == SNS_MAG && nf >= 3u) {
        /* ADSP reports microTesla (uT) -> deci-uT (* 10). */
        int32_t mx = f32_to_scaled(fbits[0], 10);
        int32_t my = f32_to_scaled(fbits[1], 10);
        int32_t mz = f32_to_scaled(fbits[2], 10);
        if (se <= 2u || (se % 250u) == 0u)
            IOLog("HOUJI SSC mag #%u: (%d, %d, %d) duT\n", se, mx, my, mz);
        if (houji_sensors_mag) houji_sensors_mag(mx, my, mz);
    } else if (idx == SNS_ALS && nf >= 1u) {
        int32_t lx = f32_to_scaled(fbits[0], 1);
        if (lx < 0) lx = 0;
        if (se <= 3u || (se % 50u) == 0u)
            IOLog("HOUJI SSC als #%u: %d lux\n", se, lx);
        if (houji_sensors_als) houji_sensors_als((uint32_t)lx);
    }
}

/* Parse QMI SNS_CLIENT_REPORT_IND_V01 (0x0022) TLV 0x02 (sns_client_event_msg protobuf). */
static void ssc_sensor_port_rx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t len)
{
    (void)q; (void)port; (void)node; (void)from;
    int idx = (int)(uintptr_t)ctx;
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m) || m.type != 4u || (m.message != 0x0021u && m.message != 0x0022u && m.message != 0x0023u)) return;
    uint32_t tlen = 0;
    const uint8_t *tv = qcom_qmi_tlv(&m, 0x02u, &tlen);
    if (!tv || tlen <= 2u) return;
    uint32_t plen = (uint32_t)tv[0] | ((uint32_t)tv[1] << 8);
    const uint8_t *pb = tv + 2u;
    if (plen > tlen - 2u) plen = tlen - 2u;

    /* sns_client_event_msg: field 1 = suid, field 2 = repeated sns_client_event */
    uint32_t pos = 0;
    while (pos < plen) {
        uint64_t tag = 0;
        if (!pb_read_varint(pb, plen, &pos, &tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
        if (fn == 2u && wt == 2u) {
            uint64_t elen = 0;
            if (!pb_read_varint(pb, plen, &pos, &elen) || elen > plen - pos) break;
            const uint8_t *ev = pb + pos;
            uint32_t evlen = (uint32_t)elen;
            pos += evlen;
            uint32_t ep = 0, msgid = 0;
            const uint8_t *epay = NULL;
            uint32_t epaylen = 0;
            while (ep < evlen) {
                uint64_t etag = 0;
                if (!pb_read_varint(ev, evlen, &ep, &etag)) break;
                uint32_t efn = (uint32_t)(etag >> 3), ewt = (uint32_t)(etag & 7u);
                if (efn == 1u && ewt == 5u && ep + 4u <= evlen) {
                    msgid = ssc_rd32(ev + ep); ep += 4u;
                } else if (efn == 3u && ewt == 2u) {
                    uint64_t pl2 = 0;
                    if (!pb_read_varint(ev, evlen, &ep, &pl2) || pl2 > evlen - ep) break;
                    epay = ev + ep; epaylen = (uint32_t)pl2; ep += epaylen;
                } else {
                    if (!pb_skip_field(ev, evlen, &ep, ewt)) break;
                }
            }
            if (epay && epaylen) ssc_handle_sensor_event(idx, msgid, epay, epaylen);
        } else {
            if (!pb_skip_field(pb, plen, &pos, wt)) break;
        }
    }
}

static void houji_ssc_suid_rx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t len)
{
    (void)ctx; (void)q; (void)port; (void)node; (void)from;
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m)) return;
    static uint32_t rxLog = 0;
    if (rxLog < 24u) {
        rxLog++;
        IOLog("HOUJI SSC RX #%u: type=%u msg=0x%04x len=%u\n", rxLog, m.type, m.message, len);
    }
    if (m.type != 4u || (m.message != 0x0021u && m.message != 0x0022u && m.message != 0x0023u)) return;
    uint32_t tlen = 0;
    const uint8_t *tv = qcom_qmi_tlv(&m, 0x02u, &tlen);
    if (!tv || tlen <= 2u) return;
    uint32_t plen = (uint32_t)tv[0] | ((uint32_t)tv[1] << 8);
    const uint8_t *pb = tv + 2u;
    if (plen > tlen - 2u) plen = tlen - 2u;
    if (rxLog <= 25u) {
        IOLog("HOUJI SSC IND #%u: dt_scan plen=%u first=%02x %02x %02x %02x\n",
              rxLog, plen, plen > 0 ? pb[0] : 0, plen > 1 ? pb[1] : 0, plen > 2 ? pb[2] : 0, plen > 3 ? pb[3] : 0);
    }

    /* Extract data_type string & first non-lookup SUID from SNS_SUID_EVENT */
    char dt[24];
    dt[0] = 0;
    for (uint32_t pos = 0; pos + 3u < plen; ++pos) {
        if (pb[pos] == 0x0au && pb[pos + 1u] >= 3u && pb[pos + 1u] <= 20u && pos + 2u + pb[pos + 1u] <= plen) {
            uint32_t k = pb[pos + 1u], ok = 1;
            for (uint32_t j = 0; j < k; j++) {
                uint8_t c = pb[pos + 2u + j];
                if (!((c >= 'a' && c <= 'z') || c == '_')) { ok = 0; break; }
            }
            if (ok) {
                memcpy(dt, pb + pos + 2u, k);
                dt[k] = 0;
            }
        }
    }
    int matchIdx = -1;
    for (int i = 0; i < SNS_COUNT; ++i) {
        if (strcmp(dt, kSnsTypes[i]) == 0) { matchIdx = i; break; }
    }
    for (uint32_t pos = 0; pos + 18u <= plen; ++pos) {
        if (pb[pos] == 0x09u && pb[pos + 9u] == 0x11u) {
            uint64_t lo = ssc_rd64(pb + pos + 1u);
            uint64_t hi = ssc_rd64(pb + pos + 10u);
            if (lo != 0xababababababababULL || hi != 0xababababababababULL) {
                IOLog("HOUJI SSC SUID: type='%s' lo=0x%016llx hi=0x%016llx\n",
                      dt, (unsigned long long)lo, (unsigned long long)hi);
                if (matchIdx >= 0 && !gSns[matchIdx].have_suid) {
                    gSns[matchIdx].lo = lo;
                    gSns[matchIdx].hi = hi;
                    gSns[matchIdx].have_suid = 1;
                    static const uint32_t kRates[SNS_COUNT] = {
                        0x42480000u, /* accel: 50.0 Hz */
                        0x42480000u, /* gyro:  50.0 Hz */
                        0x41c80000u, /* mag:   25.0 Hz */
                        0u,          /* ambient_light: on-change */
                        0u,          /* proximity: on-change */
                    };
                    ssc_subscribe_sensor(matchIdx, kRates[matchIdx]);
                }
            }
            pos += 17u;
        }
    }
}

static void houji_ssc_query_suid(const char *dtype)
{
    uint32_t dlen = (uint32_t)strlen(dtype);
    uint8_t suid_req[40];
    uint32_t sr = 0;
    suid_req[sr++] = 0x0au;
    sr += ssc_put_varint(suid_req + sr, dlen);
    memcpy(suid_req + sr, dtype, dlen); sr += dlen;
    suid_req[sr++] = 0x10u; suid_req[sr++] = 0x01u; /* register_updates = true */

    uint8_t std_req[48];
    uint32_t st = 0;
    std_req[st++] = 0x12u;
    st += ssc_put_varint(std_req + st, sr);
    memcpy(std_req + st, suid_req, sr); st += sr;

    uint8_t pb[128];
    uint32_t pl = 0;
    pb[pl++] = 0x0au; pb[pl++] = 18u;
    pb[pl++] = 0x09u; memset(pb + pl, 0xab, 8); pl += 8u;
    pb[pl++] = 0x11u; memset(pb + pl, 0xab, 8); pl += 8u;
    pb[pl++] = 0x15u; ssc_wr32(pb + pl, 512u); pl += 4u; /* SNS_SUID_MSGID_SNS_SUID_REQ */
    pb[pl++] = 0x1au; pb[pl++] = 4u; pb[pl++] = 0x08u; pb[pl++] = 0x00u; pb[pl++] = 0x10u; pb[pl++] = 0x00u;
    pb[pl++] = 0x22u;
    pl += ssc_put_varint(pb + pl, st);
    memcpy(pb + pl, std_req, st); pl += st;

    ssc_send_qmi(kSscPortBase, pb, pl);
}

static void linkState(void *context, int up)
{
    (void)context;
    if (up) {
        native_qrtr_stats[10]++;
        gQrtr.hello_sent = gQrtr.hello_received = 0;
        gQrtr.remote_count = 0;
        gQrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        native_qrtr_stats[0] = 2;
        qcom_qrtr_start(&gQrtr);
    } else {
        native_qrtr_stats[11]++;
        if (native_qrtr_stats[0] > 1) native_qrtr_stats[0] = 1;
    }
    counters();
}

static void linkReceive(void *context, const uint8_t *data, uint32_t length)
{
    (void)context;
    const uint32_t prev = gQrtr.remote_count;
    qcom_qrtr_receive(&gQrtr, data, length);
    for (uint32_t i = prev; i < gQrtr.remote_count; ++i) {
        IOLog("HOUJI ADSP-QRTR: server service=0x%x inst=0x%x node=%u port=%u\n",
              gQrtr.remote[i].service, gQrtr.remote[i].instance,
              gQrtr.remote[i].node, gQrtr.remote[i].port);
        if (gQrtr.remote[i].service == kSscService && !gSscProbed) {
            gSscProbed = 1u;
            gSscNode = gQrtr.remote[i].node;
            gSscRemotePort = gQrtr.remote[i].port;
            qcom_qrtr_bind(&gQrtr, kSscPortBase, houji_ssc_suid_rx, NULL);
            for (int s = 0; s < SNS_COUNT; ++s) {
                qcom_qrtr_bind(&gQrtr, kSscPortBase + 1u + (uint32_t)s, ssc_sensor_port_rx, (void *)(uintptr_t)s);
                houji_ssc_query_suid(kSnsTypes[s]);
            }
        }
    }
    counters();
}

void houji_ssc_requery_suids(void)
{
    if (!gSscProbed) return;
    uint32_t missing = 0;
    for (int s = 0; s < SNS_COUNT; ++s) {
        if (!gSns[s].have_suid) missing++;
    }
    if (!missing) return;
    IOLog("HOUJI SSC: re-querying %u/%u sensor SUIDs on node=%u port=%u\n", missing, SNS_COUNT, gSscNode, gSscRemotePort);
    for (int s = 0; s < SNS_COUNT; ++s) {
        if (!gSns[s].have_suid) houji_ssc_query_suid(kSnsTypes[s]);
    }
}

void houji_qrtr_start(void)
{
    static const HoujiAdspClient client = {linkState, linkReceive};
    qcom_qrtr_init(&gQrtr, kLocalNode, send, NULL);
    qcom_qrtr_add_service(&gQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, locator, NULL);
    gChannel = houji_adsp_channel("IPCRTR", 1024, 8, 0, &client, NULL);
    native_qrtr_stats[0] = gChannel ? 1 : -1;
}
