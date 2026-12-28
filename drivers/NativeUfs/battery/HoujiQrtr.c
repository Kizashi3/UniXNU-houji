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
extern void houji_sensors_mag_cal(int32_t bx_dut, int32_t by_dut, int32_t bz_dut, uint32_t status) __attribute__((weak));
extern void houji_sensors_akm_rotv(int32_t qx_q16, int32_t qy_q16, int32_t qz_q16, int32_t qw_q16, uint32_t status) __attribute__((weak));

volatile int32_t native_qrtr_stats[16];
char native_qrtr_text[96];

enum {
    kLocalNode   = 1,
    kLocatorPort = 1,
    kSscService  = 0x190,
    kSscPortBase = 20, /* 20=suid, 21..30=sensors, 35=oem_config */
    kSscPortOem  = 35,
};

enum {
    SNS_ACCEL    = 0,
    SNS_GYRO     = 1,
    SNS_MAG      = 2,
    SNS_ALS      = 3,
    SNS_PROX     = 4,
    SNS_MAG_CAL  = 5,
    SNS_ALS_RAW  = 6,
    SNS_AKM_ROTV = 7,
    SNS_COUNT    = 8,
    SNS_PRIMARY_COUNT = 8,
};

static const char *const kSnsTypes[SNS_COUNT] = {
    "accel", "gyro", "mag", "ambient_light_cal_strm", "proximity", "mag_cal", "ambient_light_raw", "akm_rotv"
};

static const uint32_t kSnsRates[SNS_COUNT] = {
    0x42480000u, /* accel:                   50.0 Hz (513) */
    0x42480000u, /* gyro:                    50.0 Hz (513) */
    0x41c80000u, /* mag:                     25.0 Hz (513) */
    0x40a00000u, /* ambient_light_cal_strm:   5.0 Hz (513, TCS3720 streaming lux+CRGB) */
    0u,          /* proximity:               on-change (514) */
    0u,          /* mag_cal:                 on-change (514) */
    0u,          /* ambient_light_raw:       on-change (514, OEM backlight config target) */
    0x41c80000u, /* akm_rotv:                25.0 Hz (513, Xiaomi 14 AKM 9-axis OIS-comp fusion) */
};

static volatile uint32_t gWantPanelBl = 1024u;
static uint32_t gSentPanelBl = 0xffffffffu;
static uint32_t gOemBlLogs = 0u;
static uint32_t gAlsPrevBl = 1024u;
static uint32_t gAlsNetAcc = 0u;
static uint32_t gAlsAccCnt = 0u;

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
    uint16_t txn = __atomic_add_fetch(&gSscTxn, 1u, __ATOMIC_RELAXED);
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

/* Lock-free panel backlight update from HoujiPanelPower; delivered on ADSP GLINK RX thread. */
void houji_ssc_set_display_backlight(uint32_t level)
{
    if (level > 4095u) level = 4095u;
    __atomic_store_n(&gWantPanelBl, level, __ATOMIC_RELEASE);
}

/* Notify under-OLED TCS3720 (sns_tcs3720_fb) of current OLED brightness via
 * SNS_PHYSICAL_SENSOR_OEM_CONFIG (msgid=2048, config_type=5, field 9=backlight) on dedicated
 * QRTR port kSscPortOem so it never replaces the active streaming subscription on port 24. */
static void ssc_sync_als_backlight(int force)
{
    if (!gSscProbed || !gSns[SNS_ALS_RAW].have_suid) return;
    uint32_t want = __atomic_load_n(&gWantPanelBl, __ATOMIC_ACQUIRE);
    if (!force && gSentPanelBl != 0xffffffffu) {
        if (want == gSentPanelBl) return;
        uint32_t diff = (want > gSentPanelBl) ? (want - gSentPanelBl) : (gSentPanelBl - want);
        if (want != 0u && gSentPanelBl != 0u && diff < 64u) return;
    }
    gSentPanelBl = want;

    uint8_t oem[24];
    uint32_t ol = 0;
    oem[ol++] = 0x08u; oem[ol++] = 5u; /* field 1: config_type = 5 (BACKLIGHT) */
    oem[ol++] = 0x48u;                 /* field 9: int32 backlight */
    ol += ssc_put_varint(oem + ol, want);

    uint8_t std_req[32];
    uint32_t st = 0;
    std_req[st++] = 0x12u; /* field 2: payload */
    st += ssc_put_varint(std_req + st, ol);
    memcpy(std_req + st, oem, ol); st += ol;

    uint8_t pb[128];
    uint32_t pl = 0;
    pb[pl++] = 0x0au; pb[pl++] = 18u;
    pb[pl++] = 0x09u; ssc_wr64(pb + pl, gSns[SNS_ALS_RAW].lo); pl += 8u;
    pb[pl++] = 0x11u; ssc_wr64(pb + pl, gSns[SNS_ALS_RAW].hi); pl += 8u;
    pb[pl++] = 0x15u; ssc_wr32(pb + pl, 2048u); pl += 4u; /* SNS_PHYSICAL_SENSOR_OEM_CONFIG */
    pb[pl++] = 0x1au; pb[pl++] = 4u; pb[pl++] = 0x08u; pb[pl++] = 0x01u; pb[pl++] = 0x10u; pb[pl++] = 0x01u;
    pb[pl++] = 0x22u;
    pl += ssc_put_varint(pb + pl, st);
    memcpy(pb + pl, std_req, st); pl += st;

    ssc_send_qmi(kSscPortOem, pb, pl);
    if (gOemBlLogs < 16u || (gOemBlLogs % 20u) == 0u) {
        IOLog("HOUJI SSC OEM-BL #%u: backlight=%u -> ambient_light_raw\n", gOemBlLogs + 1u, want);
    }
    gOemBlLogs++;
}

static void ssc_oem_port_rx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t len)
{
    (void)ctx; (void)q; (void)port; (void)node; (void)from; (void)data; (void)len;
}

/* Pure-integer Xiaomi 14 TCS3720 factory lux calculation from (C, R, G, B, gain_idx, atime_us):
 *   lux_base = (1839*C - 1176*R + 3909*G - 4580*B) / 100000  (at gain_idx=11, atime=20000us)
 *   scaled by 2^(11 - gain_idx) and (20000 / atime_us). */
static uint32_t tcs3720_crgb_to_lux(int32_t c, int32_t r, int32_t g, int32_t b, int32_t gain_idx, int32_t atime_us)
{
    int64_t num = 1839LL * (int64_t)c - 1176LL * (int64_t)r + 3909LL * (int64_t)g - 4580LL * (int64_t)b;
    /* Guard against 4-channel ADC saturation under direct flashlight/sunlight:
     * 1839 - 1176 + 3909 - 4580 = -8 < 0, so equal saturated counts would yield <= 0! */
    if (gain_idx <= 2 && c >= 10000 && num < (int64_t)c * 1000LL) {
        num = (int64_t)c * 1500LL;
    }
    if (num <= 0) return 0u;
    int32_t sh = 11 - gain_idx;
    if (sh > 11) sh = 11;
    if (sh < -4) sh = -4;
    if (sh >= 0) num <<= sh;
    else num >>= (-sh);
    int64_t den = (atime_us >= 1000 && atime_us <= 200000) ? ((int64_t)atime_us * 5LL) : 100000LL;
    int64_t lx = (num + den / 2LL) / den;
    if (lx < 0) lx = 0;
    if (lx > 100000) lx = 100000;
    return (uint32_t)lx;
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
        static uint32_t proxLog = 0;
        if (proxLog < 16u) {
            proxLog++;
            IOLog("HOUJI SSC prox #%u: msgid=%u ptype=%u plen=%u\n", proxLog, msgid, ptype, plen);
        }
        if (houji_sensors_prox) houji_sensors_prox(ptype == 1u ? 1u : 0u);
        return;
    }

    const int isCal = (idx == SNS_MAG_CAL && msgid == 1022u);
    if (!isCal && msgid != 1025u) {
        static uint32_t akmNonStd = 0;
        if (idx == SNS_AKM_ROTV && akmNonStd < 4u) {
            akmNonStd++;
            IOLog("HOUJI SSC akm_rotv non-1025 #%u: msgid=%u plen=%u\n", akmNonStd, msgid, plen);
        }
        return;
    }
    uint32_t fbits[12];
    memset(fbits, 0, sizeof fbits);
    uint32_t nf = 0, calSt = 0, evSt = 0, pos = 0;
    while (pos < plen) {
        uint64_t tag = 0;
        if (!pb_read_varint(pl, plen, &pos, &tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 5u && pos + 4u <= plen) {
            if (nf < 12u) fbits[nf++] = ssc_rd32(pl + pos);
            pos += 4u;
        } else if (fn == 1u && wt == 2u) {
            uint64_t blen = 0;
            if (!pb_read_varint(pl, plen, &pos, &blen) || blen > plen - pos) break;
            uint32_t end = pos + (uint32_t)blen;
            while (pos + 4u <= end && nf < 12u) { fbits[nf++] = ssc_rd32(pl + pos); pos += 4u; }
            pos = end;
        } else if (!isCal && fn == 2u && wt == 0u) {
            uint64_t v = 0;
            if (pb_read_varint(pl, plen, &pos, &v)) evSt = (uint32_t)v;
        } else if (isCal && fn == 4u && wt == 0u) {
            uint64_t v = 0;
            if (pb_read_varint(pl, plen, &pos, &v)) calSt = (uint32_t)v;
        } else {
            if (!pb_skip_field(pl, plen, &pos, wt)) break;
        }
    }
    if (!nf) return;
    if (isCal) {
        if (nf >= 3u) {
            gSns[idx].sample_events++;
            int32_t bx = f32_to_scaled(fbits[0], 10), by = f32_to_scaled(fbits[1], 10), bz = f32_to_scaled(fbits[2], 10);
            IOLog("HOUJI SSC mag_cal #%u: bias=(%d, %d, %d) duT st=%u\n", gSns[idx].sample_events, bx, by, bz, calSt);
            if (houji_sensors_mag_cal) houji_sensors_mag_cal(bx, by, bz, calSt);
        }
        return;
    }

    gSns[idx].sample_events++;
    uint32_t se = gSns[idx].sample_events;
    if (idx == SNS_ACCEL && nf >= 3u) {
        ssc_sync_als_backlight(0);
        int32_t ax = -f32_to_scaled(fbits[0], 102);
        int32_t ay = -f32_to_scaled(fbits[1], 102);
        int32_t az = -f32_to_scaled(fbits[2], 102);
        if (se <= 2u || (se % 500u) == 0u)
            IOLog("HOUJI SSC accel #%u: (%d, %d, %d) mg\n", se, ax, ay, az);
        if (houji_sensors_accel) houji_sensors_accel(ax, ay, az);
    } else if (idx == SNS_GYRO && nf >= 3u) {
        int32_t gx = f32_to_scaled(fbits[0], 5730);
        int32_t gy = f32_to_scaled(fbits[1], 5730);
        int32_t gz = f32_to_scaled(fbits[2], 5730);
        if (se <= 2u || (se % 500u) == 0u)
            IOLog("HOUJI SSC gyro #%u: (%d, %d, %d) cdps\n", se, gx, gy, gz);
        if (houji_sensors_gyro) houji_sensors_gyro(gx, gy, gz);
    } else if (idx == SNS_MAG && nf >= 3u) {
        int32_t mx = f32_to_scaled(fbits[0], 10);
        int32_t my = f32_to_scaled(fbits[1], 10);
        int32_t mz = f32_to_scaled(fbits[2], 10);
        if (se <= 2u || (se % 250u) == 0u)
            IOLog("HOUJI SSC mag #%u: (%d, %d, %d) duT\n", se, mx, my, mz);
        if (houji_sensors_mag) houji_sensors_mag(mx, my, mz);
    } else if (idx == SNS_AKM_ROTV && nf >= 4u) {
        int32_t qx = f32_to_scaled(fbits[0], 65536);
        int32_t qy = f32_to_scaled(fbits[1], 65536);
        int32_t qz = f32_to_scaled(fbits[2], 65536);
        int32_t qw = f32_to_scaled(fbits[3], 65536);
        if (se <= 5u || (se % 250u) == 0u)
            IOLog("HOUJI SSC akm_rotv #%u: q=(%d,%d,%d,%d) st=%u nf=%u\n", se, qx, qy, qz, qw, evSt, nf);
        if (houji_sensors_akm_rotv) houji_sensors_akm_rotv(qx, qy, qz, qw, evSt);
    } else if (idx == SNS_ALS && nf >= 1u) {
        int32_t v[8];
        memset(v, 0, sizeof v);
        for (uint32_t i = 0; i < nf && i < 8u; ++i) v[i] = f32_to_scaled(fbits[i], 1);
        uint32_t lx = 0u;
        {
            if (v[0] > 0) lx = (uint32_t)v[0];
            else if (v[1] > 0) lx = (uint32_t)v[1];
            else if (nf >= 8u && (v[4] > 0 || v[6] > 0)) lx = tcs3720_crgb_to_lux(v[4], v[5], v[6], v[7], v[2], v[3]);
            uint32_t curBl = __atomic_load_n(&gWantPanelBl, __ATOMIC_ACQUIRE);
            uint32_t netLx = lx;
            if (curBl == 0u) {
                /* Screen blanked: zero OLED leakage; cache pure ambient lux for instant wake copyEvent(). */
                if (gAlsPrevBl != 0u) { gAlsNetAcc = 0u; gAlsAccCnt = 0u; }
                gAlsPrevBl = 0u;
            } else {
                /* Subtract Xiaomi 14 factory white-OLED leakage (0.168*bl -> beta=176/1024=0.1719). */
                if (gAlsPrevBl == 0u) { gAlsNetAcc = 0u; gAlsAccCnt = 0u; }
                uint32_t blEff = (gAlsPrevBl == 0u) ? curBl : ((gAlsPrevBl + curBl) >> 1);
                gAlsPrevBl = curBl;
                uint32_t leak = (blEff * 176u) >> 10;
                netLx = (lx > leak) ? (lx - leak) : 0u;
            }
            gAlsNetAcc += netLx;
            if (++gAlsAccCnt >= 4u) {
                uint32_t avgNet = gAlsNetAcc >> 2;
                gAlsNetAcc = 0u;
                gAlsAccCnt = 0u;
                if (houji_sensors_als) houji_sensors_als(avgNet);
            }
            if (se <= 6u || (se % 120u) == 0u) {
                IOLog("HOUJI SSC als #%u: raw=%u net=%u bl=%u\n", se, lx, netLx, curBl);
            }
        }
    }
}

static const uint8_t *ssc_unwrap_ind(const uint8_t *data, uint32_t len, uint32_t *plenOut)
{
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, len, &m) || m.type != 4u || (m.message != 0x0021u && m.message != 0x0022u && m.message != 0x0023u)) return NULL;
    uint32_t tlen = 0;
    const uint8_t *tv = qcom_qmi_tlv(&m, 0x02u, &tlen);
    if (!tv || tlen <= 2u) return NULL;
    uint32_t plen = (uint32_t)tv[0] | ((uint32_t)tv[1] << 8);
    if (plen > tlen - 2u) plen = tlen - 2u;
    *plenOut = plen;
    return tv + 2u;
}

/* Parse QMI SNS_CLIENT_REPORT_IND_V01 (0x0022) TLV 0x02 (sns_client_event_msg protobuf). */
static void ssc_sensor_port_rx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t len)
{
    (void)q; (void)port; (void)node; (void)from;
    int idx = (int)(uintptr_t)ctx;
    uint32_t plen = 0;
    const uint8_t *pb = ssc_unwrap_ind(data, len, &plen);
    if (!pb) return;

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

static void ssc_parse_suid_payload(const uint8_t *sp, uint32_t splen)
{
    char dt[40];
    dt[0] = 0;
    uint64_t firstLo = 0, firstHi = 0;
    int have = 0;
    uint32_t p = 0;
    while (p < splen) {
        uint64_t tag = 0;
        if (!pb_read_varint(sp, splen, &p, &tag)) break;
        uint32_t fn = (uint32_t)(tag >> 3), wt = (uint32_t)(tag & 7u);
        if (fn == 1u && wt == 2u) {
            uint64_t sl = 0;
            if (!pb_read_varint(sp, splen, &p, &sl) || sl > splen - p) break;
            uint32_t k = (sl < sizeof(dt) - 1u) ? (uint32_t)sl : (uint32_t)(sizeof(dt) - 1u);
            memcpy(dt, sp + p, k);
            dt[k] = 0;
            p += (uint32_t)sl;
        } else if (fn == 2u && wt == 2u) {
            uint64_t sl = 0;
            if (!pb_read_varint(sp, splen, &p, &sl) || sl > splen - p) break;
            const uint8_t *su = sp + p;
            uint32_t sulen = (uint32_t)sl;
            p += sulen;
            uint64_t lo = 0, hi = 0;
            uint32_t sp2 = 0, got = 0;
            while (sp2 < sulen) {
                uint64_t stag = 0;
                if (!pb_read_varint(su, sulen, &sp2, &stag)) break;
                uint32_t sfn = (uint32_t)(stag >> 3), swt = (uint32_t)(stag & 7u);
                if (sfn == 1u && swt == 1u && sp2 + 8u <= sulen) {
                    lo = ssc_rd64(su + sp2); sp2 += 8u; got |= 1u;
                } else if (sfn == 2u && swt == 1u && sp2 + 8u <= sulen) {
                    hi = ssc_rd64(su + sp2); sp2 += 8u; got |= 2u;
                } else {
                    if (!pb_skip_field(su, sulen, &sp2, swt)) break;
                }
            }
            if (got == 3u && !have && (lo != 0xababababababababULL || hi != 0xababababababababULL)) {
                firstLo = lo; firstHi = hi; have = 1;
            }
        } else {
            if (!pb_skip_field(sp, splen, &p, wt)) break;
        }
    }
    if (!have || !dt[0]) return;
    IOLog("HOUJI SSC SUID: type='%s' lo=0x%016llx hi=0x%016llx\n",
          dt, (unsigned long long)firstLo, (unsigned long long)firstHi);
    for (int i = 0; i < SNS_COUNT; ++i) {
        if (strcmp(dt, kSnsTypes[i]) == 0) {
            if (!gSns[i].have_suid) {
                gSns[i].lo = firstLo;
                gSns[i].hi = firstHi;
                gSns[i].have_suid = 1;
                if (i == SNS_ALS_RAW) ssc_sync_als_backlight(1);
                ssc_subscribe_sensor(i, kSnsRates[i]);
            }
            break;
        }
    }
}

static void houji_ssc_suid_rx(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t len)
{
    (void)ctx; (void)q; (void)port; (void)node; (void)from;
    uint32_t plen = 0;
    const uint8_t *pb = ssc_unwrap_ind(data, len, &plen);
    if (!pb) return;

    /* Properly walk sns_client_event_msg -> field 2 (events) -> field 3 (payload: sns_suid_event). */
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
            if (msgid == 768u && epay && epaylen) ssc_parse_suid_payload(epay, epaylen);
        } else {
            if (!pb_skip_field(pb, plen, &pos, wt)) break;
        }
    }
}

static void houji_ssc_query_suid(const char *dtype)
{
    uint32_t dlen = (uint32_t)strlen(dtype);
    uint8_t suid_req[48];
    uint32_t sr = 0;
    suid_req[sr++] = 0x0au;
    sr += ssc_put_varint(suid_req + sr, dlen);
    memcpy(suid_req + sr, dtype, dlen); sr += dlen;
    suid_req[sr++] = 0x10u; suid_req[sr++] = 0x01u; /* register_updates = true */

    uint8_t std_req[56];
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
        gSscProbed = 0u;
        gSentPanelBl = 0xffffffffu;
        gAlsNetAcc = gAlsAccCnt = 0u;
        memset(gSns, 0, sizeof gSns);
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
            qcom_qrtr_bind(&gQrtr, kSscPortOem, ssc_oem_port_rx, NULL);
            for (int s = 0; s < SNS_COUNT; ++s) {
                qcom_qrtr_bind(&gQrtr, kSscPortBase + 1u + (uint32_t)s, ssc_sensor_port_rx, (void *)(uintptr_t)s);
            }
            /* Only query accel immediately in RX callback; watchdog thread queries the rest spaced by 100ms
             * so the 8-slot IPCRTR GLINK TX ring never overflows during ADSP service discovery! */
            houji_ssc_query_suid(kSnsTypes[SNS_ACCEL]);
        }
    }
    counters();
}

int houji_ssc_query_next_missing(int start_idx)
{
    if (!gSscProbed) return -1;
    for (int s = start_idx; s < SNS_PRIMARY_COUNT; ++s) {
        if (!gSns[s].have_suid) {
            houji_ssc_query_suid(kSnsTypes[s]);
            return s;
        }
    }
    return -1;
}

void houji_ssc_resubscribe_silent(void)
{
    if (!gSscProbed) return;
    ssc_sync_als_backlight(1);
    for (int s = 0; s < SNS_COUNT; ++s) {
        if (!gSns[s].have_suid || gSns[s].sample_events != 0u) continue;
        const int isAls = s == SNS_ALS || s == SNS_ALS_RAW;
        if (!isAls && gSns[s].rx_events != 0u) continue;
        gSns[s].subscribed = 0;
        ssc_subscribe_sensor(s, kSnsRates[s]);
    }
}

int houji_ssc_boot_ready(void)
{
    return gSns[SNS_ACCEL].sample_events > 0u ? 1 : 0;
}

void houji_ssc_log_status(const char *tag)
{
    IOLog("HOUJI SSC(%s): probed=%u suid=%u%u%u%u%u%u%u%u smp=%u/%u/%u/%u/%u/%u/%u\n",
          tag ? tag : "wd", gSscProbed,
          gSns[0].have_suid, gSns[1].have_suid, gSns[2].have_suid, gSns[3].have_suid,
          gSns[4].have_suid, gSns[5].have_suid, gSns[6].have_suid, gSns[7].have_suid,
          gSns[0].sample_events, gSns[1].sample_events, gSns[2].sample_events,
          gSns[3].sample_events, gSns[4].sample_events, gSns[5].sample_events, gSns[7].sample_events);
}

void houji_ssc_requery_suids(void)
{
    if (!gSscProbed) return;
    uint32_t missing = 0;
    for (int s = 0; s < SNS_PRIMARY_COUNT; ++s) {
        if (!gSns[s].have_suid) missing++;
    }
    if (!missing) return;
    IOLog("HOUJI SSC: re-querying %u/%u sensor SUIDs on node=%u port=%u\n", missing, SNS_PRIMARY_COUNT, gSscNode, gSscRemotePort);
    if (missing == SNS_PRIMARY_COUNT) houji_adsp_log_state("ssc-requery");
    for (int s = 0; s < SNS_PRIMARY_COUNT; ++s) {
        if (!gSns[s].have_suid) houji_ssc_query_suid(kSnsTypes[s]);
    }
}

void houji_qrtr_poll(void)
{
    if (gQrtr.resume_count) qcom_qrtr_flush_resumes(&gQrtr);
}

void houji_qrtr_start(void)
{
    static const HoujiAdspClient client = {linkState, linkReceive};
    qcom_qrtr_init(&gQrtr, kLocalNode, send, NULL);
    qcom_qrtr_add_service(&gQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, locator, NULL);
    gChannel = houji_adsp_channel("IPCRTR", 4096, 8, 0, &client, NULL);
    native_qrtr_stats[0] = gChannel ? 1 : -1;
}
