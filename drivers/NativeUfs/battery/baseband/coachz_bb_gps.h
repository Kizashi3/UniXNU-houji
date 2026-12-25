/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Virtual QMI_PDS (0x06) <-> SM8650 MPSS QMI_LOC (0x10) bridge for iOS locationd (CLEurekaController).
 *
 * iPhone15,2 (Mav22) locationd expects Qualcomm QMI_PDS (0x06) over CommCenter QMUX; SM8650 MPSS
 * provides standard Qualcomm QMI_LOC (0x10) over QRTR. This header translates PDS requests to
 * QMI_LOC requests and QMI_LOC position indications to QMI_PDS_EVENT_REPORT_IND (0x0001).
 */
#ifndef COACHZ_BB_GPS_H
#define COACHZ_BB_GPS_H

#include <stdint.h>
#include <string.h>
#include "coachz_bb_qmux.h"

#define CBG_SVC_PDS 0x06u
#define CBG_SVC_LOC 0x10u

/* QMI_PDS message IDs (Apple CLEurekaController / CLQmiPdsController) */
#define CBG_PDS_SET_EVENT_REPORT            0x0001u
#define CBG_PDS_EVENT_REPORT_IND            0x0001u
#define CBG_PDS_GET_SERVICE_STATE           0x0020u
#define CBG_PDS_SERVICE_STATE_IND           0x0020u
#define CBG_PDS_SET_SERVICE_STATE           0x0021u
#define CBG_PDS_START_TRACKING_SESSION      0x0022u
#define CBG_PDS_GET_TRACKING_SESSION_STATE  0x0023u
#define CBG_PDS_END_TRACKING_SESSION        0x0024u
#define CBG_PDS_GET_DEFAULT_TRACKING        0x0029u
#define CBG_PDS_SET_DEFAULT_TRACKING        0x002Au
#define CBG_PDS_GET_AUTO_TRACKING_STATE     0x0030u
#define CBG_PDS_SET_AUTO_TRACKING_STATE     0x0031u
#define CBG_PDS_INJECT_ABS_TIME_REF         0x0032u
#define CBG_PDS_INJECT_POSITION_DATA        0x0033u
#define CBG_PDS_CANCEL_ONGOING_SESSION      0x004Cu

/* QMI_LOC v2 message IDs (SM8650 MPSS) */
#define CBG_LOC_INFORM_CLIENT_REVISION      0x0020u
#define CBG_LOC_REG_EVENTS                  0x0021u
#define CBG_LOC_SET_ENGINE_LOCK             0x003Au
#define CBG_LOC_START                       0x0022u
#define CBG_LOC_STOP                        0x0023u
#define CBG_LOC_EVENT_POSITION_REPORT_IND   0x0024u
#define CBG_LOC_EVENT_GNSS_SV_INFO_IND      0x0025u
#define CBG_LOC_EVENT_NMEA_IND              0x0026u
#define CBG_LOC_EVENT_ENGINE_STATE_IND      0x002Bu
#define CBG_LOC_EVENT_FIX_SESSION_STATE_IND 0x002Cu
#define CBG_LOC_INJECT_UTC_TIME             0x0038u
#define CBG_LOC_INJECT_POSITION             0x0039u
#define CBG_LOC_SET_OPERATION_MODE          0x004Au
#define CBG_LOC_REGISTER_MASTER_CLIENT      0x00BAu

/* QMI_LOC event registration mask bits */
#define CBG_LOC_MASK_POS_REPORT             (1ULL << 0)
#define CBG_LOC_MASK_GNSS_SV_INFO           (1ULL << 1)
#define CBG_LOC_MASK_NMEA                   (1ULL << 2)
#define CBG_LOC_MASK_ENGINE_STATE           (1ULL << 7)
#define CBG_LOC_MASK_FIX_SESSION_STATE      (1ULL << 8)

/* Packed 105-byte pds::tlv::parsedPositionData (verified from 22G100 locationd block encoding
 * {parsedPosData=ISCCCCCCSCQIddffffffffffffCfffC} and handleParsedPositionData offsets). */
struct __attribute__((packed)) cbg_pds_parsed_pos {
    uint32_t valid_mask;        /* +0x00 */
    uint16_t year;              /* +0x04 */
    uint8_t  month;             /* +0x06 (1..12) */
    uint8_t  day_of_week;       /* +0x07 (0=Mon..6=Sun or 0=Sun..6=Sat) */
    uint8_t  day;               /* +0x08 (1..31) */
    uint8_t  hour;              /* +0x09 (0..23) */
    uint8_t  minute;            /* +0x0a (0..59) */
    uint8_t  second;            /* +0x0b (0..59) */
    uint16_t millisecond;       /* +0x0c (0..999) */
    uint8_t  leap_seconds;      /* +0x0e (18 for 2017+) */
    uint64_t timestamp_ms;      /* +0x0f (UTC ms since 1970-01-01) */
    uint32_t time_unc_ms;       /* +0x17 (ms) */
    double   latitude;          /* +0x1b (degrees) */
    double   longitude;         /* +0x23 (degrees) */
    float    alt_ellipsoid;     /* +0x2b (meters) */
    float    alt_sealevel;      /* +0x2f (meters) */
    float    hor_speed;         /* +0x33 (m/s) */
    float    vert_speed;        /* +0x37 (m/s) */
    float    heading;           /* +0x3b (degrees) */
    float    hor_unc_circular;  /* +0x3f (meters) */
    float    hor_unc_semi_maj;  /* +0x43 (meters) */
    float    hor_unc_semi_min;  /* +0x47 (meters) */
    float    hor_unc_azimuth;   /* +0x4b (degrees) */
    float    vert_unc;          /* +0x4f (meters) */
    float    speed_unc;         /* +0x53 (m/s) */
    float    heading_unc;       /* +0x57 (degrees) */
    uint8_t  hor_unc_conf;      /* +0x5b (0..100%) */
    float    pdop;              /* +0x5c */
    float    hdop;              /* +0x60 */
    float    vdop;              /* +0x64 */
    uint8_t  fix_type;          /* +0x68 (0=unknown, 1=2D/3D) */
};
_Static_assert(sizeof(struct cbg_pds_parsed_pos) == 0x69u, "parsedPosData must be 105 bytes");

/* valid_mask bits verified from 22G100 CLEurekaController::handleParsedPositionData */
#define CBG_VM_TIME_UTC        (1u << 0)
#define CBG_VM_TIME_MS         (1u << 1)
#define CBG_VM_TIME_UNC        (1u << 2)
#define CBG_VM_LEAP_SEC        (1u << 3)
#define CBG_VM_LAT             (1u << 4)
#define CBG_VM_LON             (1u << 5)
#define CBG_VM_ALT_ELLIP       (1u << 6)
#define CBG_VM_ALT_MSL         (1u << 7)
#define CBG_VM_HOR_SPEED       (1u << 8)
#define CBG_VM_VERT_SPEED      (1u << 9)
#define CBG_VM_HEADING         (1u << 10)
#define CBG_VM_HUNC_CIRC       (1u << 11)
#define CBG_VM_HUNC_MAJ        (1u << 12)
#define CBG_VM_HUNC_MIN        (1u << 13)
#define CBG_VM_HUNC_AZ         (1u << 14)
#define CBG_VM_VUNC            (1u << 15)
#define CBG_VM_SUNC            (1u << 16)
#define CBG_VM_HEAD_UNC        (1u << 17)
#define CBG_VM_HOR_CONF        (1u << 18)
#define CBG_VM_PDOP            (1u << 19)
#define CBG_VM_HDOP            (1u << 20)
#define CBG_VM_VDOP            (1u << 21)

struct cbg_state {
    uint8_t  pds_client_valid;
    uint8_t  pds_channel;      /* 0 = qmux1, 1 = qmux2 */
    uint8_t  pds_cid;
    uint8_t  service_enabled;  /* 0/1 */
    uint8_t  tracking;         /* 0/1 */
    uint8_t  loc_registered;   /* 0/1 */
    uint8_t  loc_started;      /* 0/1 */
    uint8_t  loc_init_step;    /* 0..5 */
    uint8_t  want_tracking;    /* 0/1 */
    uint8_t  op_mode;          /* 0 = standalone, 1 = ms-based, 2 = ms-assisted */
    uint32_t interval_ms;      /* default 1000 */
    uint32_t accuracy_m;       /* default 50 */
    uint16_t loc_txn;
    uint32_t pos_ind_rx;
    uint32_t pos_fix_ok;
    uint32_t sv_ind_rx;
    uint32_t last_sv_vis;
    uint32_t last_sv_used;
    uint32_t pds_req_rx;
    uint32_t pds_ind_tx;
    uint16_t seen_msgs[32];
    uint32_t seen_count;
};

static inline void cbg_init(struct cbg_state *g)
{
    __builtin_memset(g, 0, sizeof *g);
    g->service_enabled = 1u;
    g->interval_ms = 1000u;
    g->accuracy_m = 50u;
}

static inline uint32_t cbg_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t cbg_rd64(const uint8_t *p)
{
    return (uint64_t)cbg_rd32(p) | ((uint64_t)cbg_rd32(p + 4) << 32);
}
static inline void cbg_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void cbg_wr64(uint8_t *p, uint64_t v)
{
    cbg_wr32(p, (uint32_t)v); cbg_wr32(p + 4, (uint32_t)(v >> 32));
}

static inline uint32_t cbg_build_qmi_req(uint8_t *out, uint32_t cap, uint16_t txn, uint16_t msg,
                                         const uint8_t *tlvs, uint32_t tlv_len)
{
    if (CBQ_SDU_HDR + tlv_len > cap) return 0;
    out[0] = CBQ_QMI_REQUEST;
    cbq_wr16(out + 1, txn);
    cbq_wr16(out + 3, msg);
    cbq_wr16(out + 5, tlv_len);
    if (tlv_len && tlvs) memcpy(out + CBQ_SDU_HDR, tlvs, tlv_len);
    return CBQ_SDU_HDR + tlv_len;
}

static inline uint32_t cbg_put_tlv(uint8_t *out, uint32_t cap, uint8_t type, const void *val, uint16_t len)
{
    if (3u + len > cap) return 0;
    out[0] = type;
    cbq_wr16(out + 1, len);
    if (len && val) memcpy(out + 3, val, len);
    return 3u + len;
}

static inline const uint8_t *cbg_find_tlv(const uint8_t *sdu, uint32_t sdu_len, uint8_t type, uint32_t *out_len)
{
    if (sdu_len < CBQ_SDU_HDR) return NULL;
    uint32_t payload = cbq_rd16(sdu + 5);
    if (CBQ_SDU_HDR + payload > sdu_len) payload = sdu_len - CBQ_SDU_HDR;
    uint32_t at = CBQ_SDU_HDR;
    const uint32_t end = CBQ_SDU_HDR + payload;
    while (at + 3u <= end) {
        const uint8_t t = sdu[at];
        const uint32_t l = cbq_rd16(sdu + at + 1);
        if (at + 3u + l > end) break;
        if (t == type) {
            if (out_len) *out_len = l;
            return sdu + at + 3u;
        }
        at += 3u + l;
    }
    return NULL;
}

/* Convert UTC Unix ms -> Gregorian calendar fields (civil_from_days by Howard Hinnant). */
static inline void cbg_utc_ms_to_calendar(uint64_t utc_ms, struct cbg_pds_parsed_pos *p)
{
    const uint64_t total_sec = utc_ms / 1000ULL;
    p->millisecond = (uint16_t)(utc_ms % 1000ULL);
    const uint32_t sec_of_day = (uint32_t)(total_sec % 86400ULL);
    p->hour   = (uint8_t)(sec_of_day / 3600u);
    p->minute = (uint8_t)((sec_of_day % 3600u) / 60u);
    p->second = (uint8_t)(sec_of_day % 60u);
    const int64_t z = (int64_t)(total_sec / 86400ULL) + 719468LL;
    const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    const uint32_t doe = (uint32_t)(z - era * 146097LL);
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    int64_t y = (int64_t)yoe + era * 400LL;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;
    const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
    const uint32_t m = mp < 10u ? mp + 3u : mp - 9u;
    y += (m <= 2u);
    p->year = (uint16_t)y;
    p->month = (uint8_t)m;
    p->day = (uint8_t)d;
    /* 1970-01-01 was Thursday (day_of_week: 0=Mon..6=Sun -> 3) */
    p->day_of_week = (uint8_t)(((total_sec / 86400ULL) + 3ULL) % 7ULL);
}

static inline uint32_t cbg_build_loc_register_master(struct cbg_state *g, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[12], b4[4];
    cbg_wr32(b4, 0xbaabcdefu); /* SM8650 LocApiV02::registerMasterClient key */
    uint32_t n = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, b4, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_REGISTER_MASTER_CLIENT, tlvs, n);
}

static inline uint32_t cbg_build_loc_inform_rev(struct cbg_state *g, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[12], b4[4];
    cbg_wr32(b4, 2u); /* client revision = 2 */
    uint32_t n = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, b4, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_INFORM_CLIENT_REVISION, tlvs, n);
}

static inline uint32_t cbg_build_loc_set_engine_lock(struct cbg_state *g, uint32_t lock_type, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[12], b4[4];
    cbg_wr32(b4, lock_type); /* 1 = eQMI_LOC_LOCK_NONE_V02 */
    uint32_t n = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, b4, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_SET_ENGINE_LOCK, tlvs, n);
}

static inline uint32_t cbg_build_loc_set_op_mode(struct cbg_state *g, uint32_t mode, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[12], b4[4];
    cbg_wr32(b4, mode); /* 1 = DEFAULT, 4 = STANDALONE */
    uint32_t n = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, b4, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_SET_OPERATION_MODE, tlvs, n);
}

static inline uint32_t cbg_build_loc_reg_events(struct cbg_state *g, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[48], mbytes[8], b4[4];
    uint32_t t = 0;
    /* TLV 0x01: eventRegMask (POS_REPORT | GNSS_SV_INFO | ENGINE_STATE | FIX_SESSION_STATE) */
    cbg_wr64(mbytes, CBG_LOC_MASK_POS_REPORT | CBG_LOC_MASK_GNSS_SV_INFO |
                     CBG_LOC_MASK_ENGINE_STATE | CBG_LOC_MASK_FIX_SESSION_STATE);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x01u, mbytes, 8u);
    /* SM8650 QMI_LOC v02 IDL (verified from stock libloc_api_v02.so):
     * TLV 0x10 = clientName ("MHAL", 4 bytes), TLV 0x11 = u32(1), TLV 0x12 = u8(0) */
    static const char cname[4] = {'M', 'H', 'A', 'L'};
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x10u, cname, 4u);
    cbg_wr32(b4, 1u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x11u, b4, 4u);
    const uint8_t flag = 0u;
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x12u, &flag, 1u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_REG_EVENTS, tlvs, t);
}

static inline uint32_t cbg_build_loc_start(struct cbg_state *g, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[64];
    uint32_t t = 0;
    const uint8_t session_id = 1u;
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x01u, &session_id, 1u);
    uint8_t u32b[4];
    /* TLV 0x10: fixRecurrence = 1 (PERIODIC) */
    cbg_wr32(u32b, 1u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x10u, u32b, 4u);
    /* TLV 0x11: horizontalAccuracyLevel = 3 (HIGH) */
    cbg_wr32(u32b, 3u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x11u, u32b, 4u);
    /* TLV 0x12: intermediateReportState = 1 (ENABLE) */
    cbg_wr32(u32b, 1u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x12u, u32b, 4u);
    /* TLV 0x13: minInterval (ms) */
    uint32_t iv = g->interval_ms < 1000u ? 1000u : g->interval_ms;
    cbg_wr32(u32b, iv);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x13u, u32b, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_START, tlvs, t);
}

static inline uint32_t cbg_build_loc_stop(struct cbg_state *g, uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[8];
    const uint8_t session_id = 1u;
    uint32_t t = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, &session_id, 1u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_STOP, tlvs, t);
}

static inline uint32_t cbg_build_loc_inject_utc(struct cbg_state *g, uint64_t utc_ms, uint32_t unc_ms,
                                                uint8_t *out, uint32_t cap)
{
    uint8_t tlvs[32];
    uint32_t t = 0;
    uint8_t b8[8], b4[4];
    cbg_wr64(b8, utc_ms);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x01u, b8, 8u);
    cbg_wr32(b4, unc_ms ? unc_ms : 3500u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x02u, b4, 4u);
    return cbg_build_qmi_req(out, cap, ++g->loc_txn, CBG_LOC_INJECT_UTC_TIME, tlvs, t);
}

/* Translate QMI_LOC_EVENT_POSITION_REPORT_IND (0x0024) -> QMI_PDS_EVENT_REPORT_IND (0x0001) QMUX frame. */
static inline uint32_t cbg_translate_loc_pos_to_pds(struct cbg_state *g, const uint8_t *sdu, uint32_t sdu_len,
                                                    uint8_t *frame_out, uint32_t frame_cap,
                                                    uint32_t *out_status, int *out_has_coords,
                                                    uint32_t *out_hunc_m,
                                                    int32_t *out_lat_e6, int32_t *out_lon_e6)
{
    uint32_t len = 0;
    const uint8_t *v;
    uint32_t status = 1u; /* default IN_PROGRESS */
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x01u, &len)) && len == 4u) status = cbg_rd32(v);
    if (out_status) *out_status = status;

    struct cbg_pds_parsed_pos pos;
    __builtin_memset(&pos, 0, sizeof pos);
    pos.leap_seconds = 18u;
    uint32_t vm = CBG_VM_LEAP_SEC;

    int has_lat = 0, has_lon = 0;
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x10u, &len)) && len == 8u) { memcpy(&pos.latitude, v, 8); vm |= CBG_VM_LAT; has_lat = 1; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x11u, &len)) && len == 8u) { memcpy(&pos.longitude, v, 8); vm |= CBG_VM_LON; has_lon = 1; }
    const int valid_coords = (has_lat && has_lon && (status == 0u || pos.latitude != 0.0 || pos.longitude != 0.0));
    if (out_has_coords) *out_has_coords = valid_coords;
    if (!valid_coords) return 0;
    if (out_lat_e6) *out_lat_e6 = (int32_t)(pos.latitude * 1000000.0);
    if (out_lon_e6) *out_lon_e6 = (int32_t)(pos.longitude * 1000000.0);

    float hunc_c = 50.0f;
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x12u, &len)) && len == 4u) { memcpy(&pos.hor_unc_circular, v, 4); hunc_c = pos.hor_unc_circular; vm |= CBG_VM_HUNC_CIRC; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x13u, &len)) && len == 4u) { memcpy(&pos.hor_unc_semi_min, v, 4); vm |= CBG_VM_HUNC_MIN; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x14u, &len)) && len == 4u) { memcpy(&pos.hor_unc_semi_maj, v, 4); vm |= CBG_VM_HUNC_MAJ; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x15u, &len)) && len == 4u) { memcpy(&pos.hor_unc_azimuth, v, 4); vm |= CBG_VM_HUNC_AZ; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x16u, &len)) && len == 1u) { pos.hor_unc_conf = v[0]; vm |= CBG_VM_HOR_CONF; }
    else { pos.hor_unc_conf = 68u; vm |= CBG_VM_HOR_CONF; }

    uint8_t hor_rel = 3u, vert_rel = 2u; /* default MEDIUM / LOW */
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x17u, &len)) && len == 4u) { uint32_t r = cbg_rd32(v); if (r <= 4u) hor_rel = (uint8_t)r; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x18u, &len)) && len == 4u) { memcpy(&pos.hor_speed, v, 4); vm |= CBG_VM_HOR_SPEED; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x19u, &len)) && len == 4u) { memcpy(&pos.speed_unc, v, 4); vm |= CBG_VM_SUNC; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x1Au, &len)) && len == 4u) { memcpy(&pos.alt_ellipsoid, v, 4); vm |= CBG_VM_ALT_ELLIP; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x1Bu, &len)) && len == 4u) { memcpy(&pos.alt_sealevel, v, 4); vm |= CBG_VM_ALT_MSL; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x1Cu, &len)) && len == 4u) { memcpy(&pos.vert_unc, v, 4); vm |= CBG_VM_VUNC; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x1Eu, &len)) && len == 4u) { uint32_t r = cbg_rd32(v); if (r <= 4u) vert_rel = (uint8_t)r; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x1Fu, &len)) && len == 4u) { memcpy(&pos.vert_speed, v, 4); vm |= CBG_VM_VERT_SPEED; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x20u, &len)) && len == 4u) { memcpy(&pos.heading, v, 4); vm |= CBG_VM_HEADING; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x21u, &len)) && len == 4u) { memcpy(&pos.heading_unc, v, 4); vm |= CBG_VM_HEAD_UNC; }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x22u, &len)) && len == 8u) {
        pos.timestamp_ms = cbg_rd64(v);
        cbg_utc_ms_to_calendar(pos.timestamp_ms, &pos);
        vm |= CBG_VM_TIME_UTC | CBG_VM_TIME_MS;
    }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x23u, &len)) && len == 4u) {
        float tunc_f = 0.0f;
        memcpy(&tunc_f, v, 4);
        if (tunc_f >= 0.0f && tunc_f < 1000000.0f) {
            pos.time_unc_ms = (uint32_t)tunc_f;
            vm |= CBG_VM_TIME_UNC;
        }
    }
    if ((v = cbg_find_tlv(sdu, sdu_len, 0x26u, &len)) && len == 12u) {
        memcpy(&pos.pdop, v, 4);
        memcpy(&pos.hdop, v + 4, 4);
        memcpy(&pos.vdop, v + 8, 4);
        vm |= CBG_VM_PDOP | CBG_VM_HDOP | CBG_VM_VDOP;
    }
    pos.fix_type = (vm & (CBG_VM_ALT_ELLIP | CBG_VM_ALT_MSL)) ? 2u : 1u;
    pos.valid_mask = vm;
    if (out_hunc_m) *out_hunc_m = (hunc_c >= 0.0f && hunc_c < 1000000.0f) ? (uint32_t)hunc_c : 999999u;

    /* Assemble QMI_PDS_EVENT_REPORT_IND (0x0001) TLVs */
    uint8_t tlvs[256];
    uint32_t t = 0;
    uint8_t b4[4];
    /* TLV 0x12: sessionStatus (1 byte uint8_t! verified from 22G100 locationd+0x1599380: cmp w1, #1) */
    const uint8_t st8 = (status == 0u) ? 0u : (status == 1u ? 1u : 2u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x12u, &st8, 1u);
    /* TLV 0x13: parsedPositionData (105 bytes) */
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x13u, &pos, (uint16_t)sizeof pos);
    /* TLV 0x1C: positionSource (1 = GPS) */
    cbg_wr32(b4, 1u);
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x1Cu, b4, 4u);
    /* TLV 0x20: positionReliability ({horRel, vertRel}) */
    uint8_t rel[2] = { hor_rel, vert_rel };
    t += cbg_put_tlv(tlvs + t, sizeof tlvs - t, 0x20u, rel, 2u);

    if (!g->pds_client_valid) return 0;
    return cbq_private_indication(CBG_PDS_EVENT_REPORT_IND, CBG_SVC_PDS, g->pds_cid, tlvs, t, frame_out, frame_cap);
}

#endif /* COACHZ_BB_GPS_H */
