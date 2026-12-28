/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The data port as this modem has it. Portable and host-tested; no kernel code.
 *
 * Apple's PCIe modem carries data over MHI, and CommCenter names that port in its requests: WDS Bind Mux Data Port (0x00a2) and QOS
 * Bind Data Port (0x002b) carry the peripheral endpoint {type 3 (PCIe), interface 4} or only a mux id. Here data goes through the IPA,
 * whose port the modem knows as {type 4 (embedded), interface 1}, and the modem refuses a mux id without it (QMI_ERR_INVALID_ARG).
 * ModemManager does the same for its "ipa" driver (mm_port_net_driver_to_qmi_endpoint_type, initialize_endpoint_info): it names the
 * embedded endpoint in every bind, and before the first one it opens the hardware port with DPM Open Port (the IPA endpoint ids
 * Linux shows as modem/tx_endpoint_id and rx_endpoint_id, swapped as the modem sees them) and sets the data format with WDA Set Data
 * Format: raw IP, QMAP aggregation both ways, at most 32 datagrams and 32768 bytes per downlink aggregate. Of its QMAP versions
 * (QMAPv5, QMAPv4, QMAP, each tried until the modem reports it) IPA v4.2 takes MAPv4 (ipa_sysfs.c ipa_offload_string), so the
 * bridge asks for QMAPv4 and then QMAP.
 *
 * Message layouts are libqmi's (qmi-service-wds, -wda, -dpm); the QOS bind is Qualcomm's QOS 0x002b, whose endpoint TLV is 0x10 beside
 * CommCenter's mux id (0x11) and data port (0x12).
 */
#ifndef COACHZ_BB_DATA_H
#define COACHZ_BB_DATA_H

#include <stdint.h>

#define CBD_SVC_WDS 0x01u
#define CBD_SVC_QOS 0x04u
#define CBD_SVC_WDA 0x1au
#define CBD_SVC_MFSE 0x2cu
#define CBD_SVC_DPM 0x2fu
#define CBD_MFSE_SYNC 0x0020u
#define CBD_MFSE_REGISTER_SYNC_IND 0x0800u
#define CBD_WDS_BIND_MUX_DATA_PORT 0x00a2u
#define CBD_QOS_BIND_DATA_PORT 0x002bu
#define CBD_WDA_SET_DATA_FORMAT 0x0020u
#define CBD_WDA_GET_DATA_FORMAT 0x0021u
#define CBD_DPM_OPEN_PORT 0x0020u

#define CBD_EP_EMBEDDED 4u
#define CBD_EP_INTERFACE 1u
#define CBD_IPA_AP_MODEM_TX 2u        /* SM8650 IPA v5.5 endpoint ids (ipa_data-v5.5.c) */
#define CBD_IPA_AP_MODEM_RX 24u
#define CBD_LLP_RAW_IP 2u
#define CBD_DAP_QMAP 5u
#define CBD_DAP_QMAPV4 8u
#define CBD_DAP_QMAPV5 9u
#define CBD_DL_MAX_DATAGRAMS 32u
#define CBD_DL_MAX_SIZE 32768u

static const uint32_t cbd_daps[] = { CBD_DAP_QMAPV5, CBD_DAP_QMAPV4, CBD_DAP_QMAP };

static inline uint16_t cbd_rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t cbd_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void cbd_wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void cbd_wr32(uint8_t *p, uint32_t v) { cbd_wr16(p, v); cbd_wr16(p + 2, v >> 16); }

/* TLV writer: returns the bytes written, 0 when it does not fit */
static inline uint32_t cbd_tlv(uint8_t *p, uint32_t room, uint32_t type, const uint8_t *value, uint32_t len)
{
    if (room < 3u + len) return 0;
    p[0] = (uint8_t)type;
    cbd_wr16(p + 1, len);
    for (uint32_t i = 0; i < len; i++) p[3 + i] = value[i];
    return 3u + len;
}
static inline uint32_t cbd_tlv_u32(uint8_t *p, uint32_t room, uint32_t type, uint32_t v)
{
    uint8_t b[4];
    cbd_wr32(b, v);
    return cbd_tlv(p, room, type, b, 4);
}
static inline uint32_t cbd_tlv_endpoint(uint8_t *p, uint32_t room, uint32_t type)
{
    uint8_t b[8];
    cbd_wr32(b, CBD_EP_EMBEDDED);
    cbd_wr32(b + 4, CBD_EP_INTERFACE);
    return cbd_tlv(p, room, type, b, 8);
}

/* A whole SDU (flags, transaction, message, length, TLVs) whose TLVs are all well formed. */
static inline int cbd_sdu_ok(const uint8_t *sdu, uint32_t n)
{
    if (n < 7u || 7u + cbd_rd16(sdu + 5) > n) return 0;
    uint32_t at = 7u, end = 7u + cbd_rd16(sdu + 5);
    while (at < end) {
        if (end - at < 3u || 3u + cbd_rd16(sdu + at + 1) > end - at) return 0;
        at += 3u + cbd_rd16(sdu + at + 1);
    }
    return 1;
}
static inline const uint8_t *cbd_find(const uint8_t *sdu, uint32_t n, uint32_t type, uint32_t *len)
{
    if (!cbd_sdu_ok(sdu, n)) return 0;
    for (uint32_t at = 7u, end = 7u + cbd_rd16(sdu + 5); at < end; at += 3u + cbd_rd16(sdu + at + 1))
        if (sdu[at] == type) { *len = cbd_rd16(sdu + at + 1); return sdu + at + 3; }
    return 0;
}

/* Where the endpoint goes in a request for this modem: its TLV, and whether to add it beside a mux id (0x11) when it is missing. */
static inline uint32_t cbd_endpoint_tlv(uint32_t service, uint32_t message, int *insert)
{
    *insert = 0;
    if (service == CBD_SVC_WDS && message == CBD_WDS_BIND_MUX_DATA_PORT) { *insert = 1; return 0x10; }
    if (service == CBD_SVC_QOS && message == CBD_QOS_BIND_DATA_PORT) { *insert = 1; return 0x10; }
    if (service == CBD_SVC_WDA && message == CBD_WDA_SET_DATA_FORMAT) return 0x17;
    if (service == CBD_SVC_WDA && message == CBD_WDA_GET_DATA_FORMAT) return 0x10;
    return 0;
}

struct cbd_fix { uint32_t len, before_type, before_interface; uint8_t inserted; };

/* A request SDU with its endpoint for this modem's IPA port. `len` 0: the request goes as it is. before_type and before_interface
   are the endpoint the host named (0 when it named none). */
static inline struct cbd_fix cbd_endpoint_fix(uint32_t service, const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
    struct cbd_fix f = { 0, 0, 0, 0 };
    int insert;
    if (n < 7u || sdu[0] != 0) return f;
    const uint32_t type = cbd_endpoint_tlv(service, cbd_rd16(sdu + 3), &insert);
    uint32_t len = 0;
    if (!type || !cbd_sdu_ok(sdu, n)) return f;
    const uint8_t *ep = cbd_find(sdu, n, type, &len);
    if (ep && len == 8u) {
        f.before_type = cbd_rd32(ep);
        f.before_interface = cbd_rd32(ep + 4);
        if (f.before_type == CBD_EP_EMBEDDED && f.before_interface == CBD_EP_INTERFACE) return f;
    } else if (ep || !insert || !cbd_find(sdu, n, 0x11, &len)) {
        return f;
    }
    const uint32_t end = 7u + cbd_rd16(sdu + 5);
    uint32_t w = 7u;
    if (room < end + 11u) return f;
    for (uint32_t i = 0; i < 7u; i++) out[i] = sdu[i];
    for (uint32_t at = 7u; at < end; at += 3u + cbd_rd16(sdu + at + 1)) {
        const uint32_t l = cbd_rd16(sdu + at + 1);
        if (sdu[at] == type) { w += cbd_tlv_endpoint(out + w, room - w, type); continue; }
        w += cbd_tlv(out + w, room - w, sdu[at], sdu + at + 3, l);
    }
    if (!ep) { w += cbd_tlv_endpoint(out + w, room - w, type); f.inserted = 1; }
    cbd_wr16(out + 5, w - 7u);
    f.len = w;
    return f;
}

static inline uint32_t cbd_request(uint8_t *sdu, uint32_t txn, uint32_t message, uint32_t tlv_len)
{
    sdu[0] = 0;
    cbd_wr16(sdu + 1, txn);
    cbd_wr16(sdu + 3, message);
    cbd_wr16(sdu + 5, tlv_len);
    return 7u + tlv_len;
}
/* DPM Open Port with the IPA hardware port: {embedded, 1, rx endpoint = AP_MODEM_TX, tx endpoint = AP_MODEM_RX} */
static inline uint32_t cbd_dpm_open(uint8_t *sdu, uint32_t room, uint32_t txn)
{
    uint8_t port[17];
    if (room < 7u + 20u) return 0;
    port[0] = 1;
    cbd_wr32(port + 1, CBD_EP_EMBEDDED);
    cbd_wr32(port + 5, CBD_EP_INTERFACE);
    cbd_wr32(port + 9, CBD_IPA_AP_MODEM_TX);
    cbd_wr32(port + 13, CBD_IPA_AP_MODEM_RX);
    return cbd_request(sdu, txn, CBD_DPM_OPEN_PORT, cbd_tlv(sdu + 7, room - 7u, 0x11, port, sizeof port));
}
/* WDA Set Data Format: raw IP, `dap` both ways, the downlink limits, the embedded endpoint */
static inline uint32_t cbd_wda_set(uint8_t *sdu, uint32_t room, uint32_t txn, uint32_t dap)
{
    uint32_t w = 0;
    if (room < 7u + 5u * 7u + 11u) return 0;
    uint8_t *t = sdu + 7;
    const uint32_t r = room - 7u;
    w += cbd_tlv_u32(t + w, r - w, 0x11, CBD_LLP_RAW_IP);
    w += cbd_tlv_u32(t + w, r - w, 0x12, dap);
    w += cbd_tlv_u32(t + w, r - w, 0x13, dap);
    w += cbd_tlv_u32(t + w, r - w, 0x15, CBD_DL_MAX_DATAGRAMS);
    w += cbd_tlv_u32(t + w, r - w, 0x16, CBD_DL_MAX_SIZE);
    w += cbd_tlv_endpoint(t + w, r - w, 0x17);
    return cbd_request(sdu, txn, CBD_WDA_SET_DATA_FORMAT, w);
}

/* The QMI error of a response, or 0xffff when it carries no result */
static inline uint32_t cbd_error(const uint8_t *sdu, uint32_t n)
{
    uint32_t len = 0;
    const uint8_t *r = cbd_find(sdu, n, 0x02, &len);
    if (!r || len < 4u) return 0xffffu;
    return cbd_rd16(r) ? cbd_rd16(r + 2) : 0;
}
static inline uint32_t cbd_u32(const uint8_t *sdu, uint32_t n, uint32_t type)
{
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, type, &len);
    return v && len >= 4u ? cbd_rd32(v) : 0xffffffffu;
}

/* The setup ModemManager runs before its first bind, as a sequence of requests and answers. */
enum cbd_step { CBD_IDLE, CBD_DPM, CBD_WDA, CBD_DONE };
struct cbd_setup {
    enum cbd_step step;
    uint32_t txn, dap_index, dpm_error, wda_error;
    uint32_t llp, ul_dap, dl_dap, dl_datagrams, dl_size;   /* as the modem reports them, 0xffffffff when it did not */
    uint8_t has_dpm, has_wda;
};
/* Next request: its service in *service and its SDU in `sdu`; 0 when there is none. Call at the start and after each answer. */
static inline uint32_t cbd_next(struct cbd_setup *s, uint8_t *sdu, uint32_t room, uint32_t *service)
{
    s->txn = (s->txn + 1u) & 0xffffu;
    if (!s->txn) s->txn = 1;
    if (s->step == CBD_IDLE) {
        s->dpm_error = s->wda_error = 0xffffu;
        s->llp = s->ul_dap = s->dl_dap = s->dl_datagrams = s->dl_size = 0xffffffffu;
        s->step = CBD_DPM;
        if (s->has_dpm) { *service = CBD_SVC_DPM; return cbd_dpm_open(sdu, room, s->txn); }
    }
    if (s->step == CBD_DPM) {
        s->step = CBD_WDA;
        s->dap_index = 0;
        if (s->has_wda) { *service = CBD_SVC_WDA; return cbd_wda_set(sdu, room, s->txn, cbd_daps[0]); }
    } else if (s->step == CBD_WDA && s->has_wda && (s->wda_error || s->dl_dap != cbd_daps[s->dap_index]) &&
               s->dap_index + 1u < sizeof cbd_daps / sizeof cbd_daps[0]) {
        s->dap_index++;
        *service = CBD_SVC_WDA;
        return cbd_wda_set(sdu, room, s->txn, cbd_daps[s->dap_index]);
    }
    s->step = CBD_DONE;
    return 0;
}
/* An answer for the request in flight. 1 when it was that one. */
static inline int cbd_answer(struct cbd_setup *s, uint32_t service, const uint8_t *sdu, uint32_t n)
{
    if (n < 7u || sdu[0] != 0x02 || cbd_rd16(sdu + 1) != s->txn) return 0;
    if (s->step == CBD_DPM && service == CBD_SVC_DPM && cbd_rd16(sdu + 3) == CBD_DPM_OPEN_PORT) {
        s->dpm_error = cbd_error(sdu, n);
        return 1;
    }
    if (s->step == CBD_WDA && service == CBD_SVC_WDA && cbd_rd16(sdu + 3) == CBD_WDA_SET_DATA_FORMAT) {
        s->wda_error = cbd_error(sdu, n);
        s->llp = cbd_u32(sdu, n, 0x11);
        s->ul_dap = cbd_u32(sdu, n, 0x12);
        s->dl_dap = cbd_u32(sdu, n, 0x13);
        s->dl_datagrams = cbd_u32(sdu, n, 0x15);
        s->dl_size = cbd_u32(sdu, n, 0x16);
        return 1;
    }
    return 0;
}

/*
 * Baseband activation (BSP 0xe2, ActivationRegister 0xb00c, QMIMav13ActivationCommandDriver): CommCenter registers, then takes the
 * state from the indication of the same id, TLV 0x01, one byte of bsp::ActivationState (0 kActivated, 1 kReady, 2 kNotReady, 3 kError).
 * An Apple modem reports kActivated once its activation ticket is accepted; until then CommCenter keeps /cc/props/baseband_activated
 * false, which stops operator names, network attach and data contexts. This modem has no activation lock: it is activated.
 *
 * The same indication carries the service provisioned state. Without it CommCenter keeps baseband_service_provisioned_states at
 * kUnknown and gives up the operator name ("not provisioned"), and the interface shows no service while the modem is registered.
 * TLV 0x4f (one byte, parseLegacyTlvs): 2 is kProvisioned (maps 2->2), 3 kNotProvisioned (3->1). TLV 0x50 and 0x51 (one byte each,
 * slot one and two, parseMutableTlvs): mapped through {0, 3, 1, 2, 4}, so wire 3 -> 2 (kCardProvisionedStateProvisioned), while wire
 * 2 -> 1 (kCardProvisionedStateProvisioningFailed). TLV 0x53 (one byte, DualSimCapable) and TLV 0x54 (one byte, 5GCapable)
 * populate ActivationInfo+0x200/+0x202 so ActivationController::getDualSimCapability / kSubscriberGetDualSimCapability report DSDS
 * capable instead of kUnknown (without 0x53 SpringBoard keeps dual SIM disabled and ignores slot two).
 *
 * TLV 0x56 and 0x57 (Slot1IsAccepted, Slot2IsAccepted, one byte, nonzero true) are the activation's verdict on each slot's SIM, the
 * SIM lock. While slot one is not accepted CommCenter logs "Baseband activation result is unexpected!" and "BB activated, but there
 * is no SIM" on every activation query and sets the service provisioned state back to kUnknown. This modem has no SIM lock: both
 * slots are accepted.
 *
 * Whether a slot holds a SIM at all is the slot's own record in ActivationInfo (slot one at +0x60, its present flag at +0x110; slot
 * two at +0x110, flag at +0x1c0). parseMutableTlvs fills slot one's record, and sets the flag, from TLV 0x42 (ActivationIccidSlot1,
 * 10 bytes); 0x43 is its IMSI (8 bytes), 0x44 and 0x45 its GIDs, 0x46 to 0x49 the same for slot two. ActivationInfo +0x1c8 is the OR of
 * the two flags, and pp reads it: without 0x42 every activation query ends in "BB activated, but there is no SIM". pp then hands each
 * slot's ICCID and IMSI to carrier bundle matching (kCTPostponementInfoICCID, kCTPostponementInfoIMSI) through
 * createActivationStringFromData, which prints the bytes as hex and drops a trailing F: both are BCD in reading order, padded with F.
 * With the ICCID alone matching answers "There is no CarrierID or SIM Info present", the bundle technology stays kUnknown and the
 * carrier bundle is never set up (no APN, no data context). So each slot's ICCID and IMSI, as read from its card, go into the
 * indication once known, and TLV 0x51 is emitted once slot two has a SIM.
 */
#define CBD_SVC_BSP 0xe2u
#define CBD_BSP_ACTIVATION_REGISTER 0xb00cu
#define CBD_ACTIVATED 0u
#define CBD_PROVISIONED 2u
#define CBD_CARD_PROVISIONED 3u
#define CBD_ACCEPTED 1u
#define CBD_ICCID_BYTES 10u
#define CBD_IMSI_BYTES 8u
#define CBD_ACTIVATION_TLVS 32u
#define CBD_ACTIVATION_SIM_TLVS (CBD_ACTIVATION_TLVS + 2u * (3u + CBD_ICCID_BYTES + 3u + CBD_IMSI_BYTES))
static inline uint32_t cbd_activation_state(uint8_t *tlvs, uint32_t room,
    const uint8_t *iccid1, const uint8_t *imsi1,
    const uint8_t *iccid2, const uint8_t *imsi2)
{
    const uint8_t state = CBD_ACTIVATED, legacy_prov = CBD_PROVISIONED, card_prov = CBD_CARD_PROVISIONED, accepted = CBD_ACCEPTED, enabled = 1u;
    const uint32_t need = CBD_ACTIVATION_TLVS
        + (iccid1 ? 3u + CBD_ICCID_BYTES : 0u)
        + (iccid1 && imsi1 ? 3u + CBD_IMSI_BYTES : 0u)
        + (iccid2 ? 3u + CBD_ICCID_BYTES : 0u)
        + (iccid2 && imsi2 ? 3u + CBD_IMSI_BYTES : 0u);
    if (room < need) return 0;
    uint32_t w = cbd_tlv(tlvs, room, 0x01, &state, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x4f, &legacy_prov, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x50, &card_prov, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x51, &card_prov, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x53, &enabled, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x54, &enabled, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x56, &accepted, 1);
    w += cbd_tlv(tlvs + w, room - w, 0x57, &accepted, 1);
    if (iccid1) w += cbd_tlv(tlvs + w, room - w, 0x42, iccid1, CBD_ICCID_BYTES);
    if (iccid1 && imsi1) w += cbd_tlv(tlvs + w, room - w, 0x43, imsi1, CBD_IMSI_BYTES);
    if (iccid2) w += cbd_tlv(tlvs + w, room - w, 0x46, iccid2, CBD_ICCID_BYTES);
    if (iccid2 && imsi2) w += cbd_tlv(tlvs + w, room - w, 0x47, imsi2, CBD_IMSI_BYTES);
    return w;
}

/* After a carrier bundle change CommCenter (QMIBasebandSettingsDriver) pushes the bundle's files: BSP 0xa000, one 1024-byte segment
 * per request, TLV 0x01 {u16 file type, u16 segment, u16 segment count, data}; then SetConfig 0xe00d (TLV 0x10, one byte) for the IMSI
 * switch and multi-PDN settings. Each segment's answer must carry TLV 0x40 ExpectedSegmentInfo, the next segment number (u16): it is
 * compared with the one sendSegmentWithData_sync expects ("Next segment numbers are not matching"), and the last segment ends the file.
 * Unsupported answers made CommCenter leave the configuration uncached, so every boot it pushed, reset the baseband to apply it and
 * pushed again, about every 12 seconds. These files are Apple's Mav16 carrier configuration; this modem has its own, so the bridge
 * takes them as an Apple modem would and drops them, as it drops the images sahara sends. */
#define CBD_BSP_SEND_FILE 0xa000u
#define CBD_BSP_SET_CONFIG 0xe00du
struct cbd_file_segment { uint16_t type, segment, count; uint32_t bytes; uint8_t subscription; };
static inline int cbd_bsp_file_segment(const uint8_t *sdu, uint32_t n, struct cbd_file_segment *f)
{
    uint32_t len = 0, slen = 0;
    if (!cbd_sdu_ok(sdu, n) || sdu[0] != 0u || cbd_rd16(sdu + 3) != CBD_BSP_SEND_FILE) return 0;
    const uint8_t *v = cbd_find(sdu, n, 0x01, &len);
    if (!v || len < 6u) return 0;
    const uint8_t *sub = cbd_find(sdu, n, 0x10, &slen);
    f->type = cbd_rd16(v); f->segment = cbd_rd16(v + 2); f->count = cbd_rd16(v + 4); f->bytes = len - 6u;
    f->subscription = (sub && slen == 1u && sub[0] != 0u) ? sub[0] : 1u;
    return f->count && f->segment < f->count;
}
/* When a file's last segment is answered CommCenter logs "complete, waiting for indication from baseband" and waits 22 seconds for
 * FileTransferStatus, BSP indication 0xa001 (QMIBasebandSettingsDriver::bootstrap): TLV 0x01 {u8 QMIFileType, the type the segments
 * carried; u8 QMIFileTransferResult, 0 success}, TLV 0x10 SubscriptionID (echoed from the BSP request: 1 for slot one, 2 for slot two).
 * Without it the push times out as failed and the configuration is not cached. */
#define CBD_BSP_FILE_TRANSFER_STATUS 0xa001u
static inline uint32_t cbd_bsp_file_done(const struct cbd_file_segment *f, uint8_t *tlvs, uint32_t room)
{
    const uint8_t status[2] = { (uint8_t)f->type, 0 }, subscription = f->subscription ? f->subscription : 1u;
    if (room < 9u) return 0;
    uint32_t w = cbd_tlv(tlvs, room, 0x01, status, 2);
    w += cbd_tlv(tlvs + w, room - w, 0x10, &subscription, 1);
    return w;
}
/* The TLVs of a segment's successful answer: the next segment number. */
static inline uint32_t cbd_bsp_file_answer(const struct cbd_file_segment *f, uint8_t *tlvs, uint32_t room)
{
    uint8_t next[2] = { (uint8_t)(f->segment + 1u), (uint8_t)((f->segment + 1u) >> 8) };
    return room >= 5u ? cbd_tlv(tlvs, room, 0x40, next, 2) : 0;
}

/* Apple's Mav16 firmware adds vendor messages to the standard services, and this modem's firmware answers them QMI_ERR_INVALID_QMI_CMD.
 * Message 0x555b on NAS (frequency reporting mode, TLV 0xb0 of one byte) and on WDS (link statistics, TLVs 0x01 and 0x10 of nine bytes)
 * only configure reports: CommCenter logs "Could not set frequency reporting mode" and ABM "Failed to Setting link stats" when they fail.
 * The bridge accepts both without action, as it takes the carrier files; no reports follow. */
#define CBD_SVC_NAS 0x03u
#define CBD_SVC_DSD 0x2au
#define CBD_VENDOR_REPORTING 0x555bu
#define CBD_NAS_SMART_DATA_MODE 0x5569u
static inline int cbd_vendor_reporting(uint32_t service, const uint8_t *sdu, uint32_t n)
{
    if (!cbd_sdu_ok(sdu, n) || sdu[0] != 0u) return 0;
    const uint32_t msg = cbd_rd16(sdu + 3);
    if ((service == CBD_SVC_NAS || service == CBD_SVC_WDS) && msg == CBD_VENDOR_REPORTING) return 1;
    if (service == CBD_SVC_NAS && msg == CBD_NAS_SMART_DATA_MODE) return 1;
    return 0;
}

/* BSP 0xb001 (queryActivationStatus): TLV 0x01 ChipInformation {u32 chip id, u32 serial number}. CommCenter puts both in the activation
 * postponement info (kCTPostponementInfoBasebandChipID, ...BasebandSerialNumber) and ABM publishes them; unanswered it logs "Unable to
 * get chip id and serial number" on every query. The bridge answers the same two values BBUpdater already read over BHI and sahara. */
#define CBD_BSP_CHIP_INFO 0xb001u
static inline uint32_t cbd_bsp_chip_info(uint32_t chip, uint32_t serial, uint8_t *tlvs, uint32_t room)
{
    const uint8_t v[8] = { (uint8_t)chip, (uint8_t)(chip >> 8), (uint8_t)(chip >> 16), (uint8_t)(chip >> 24),
                           (uint8_t)serial, (uint8_t)(serial >> 8), (uint8_t)(serial >> 16), (uint8_t)(serial >> 24) };
    return room >= 11u ? cbd_tlv(tlvs, room, 0x01, v, 8) : 0;
}

/* CommCenter reads EF_ICCID and EF_IMSI itself: UIM Read Transparent (0x20), TLV 0x02 {u16 file id, u8 path length, path}. The answer
 * carries TLV 0x11 {u16 content length, content} (libqmi qmi-service-uim.json). Files are stored as on the card (TS 31.102). */
#define CBD_SVC_UIM 0x0bu
#define CBD_UIM_READ_TRANSPARENT 0x0020u
#define CBD_EF_ICCID 0x2fe2u
#define CBD_EF_IMSI 0x6f07u
static inline uint32_t cbd_uim_read_file(const uint8_t *sdu, uint32_t n)
{
    uint32_t len = 0;
    if (!cbd_sdu_ok(sdu, n) || sdu[0] != 0u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT) return 0;
    const uint8_t *file = cbd_find(sdu, n, 0x02, &len);
    return file && len >= 3u ? cbd_rd16(file) : 0u;
}
/* QMI_UIM TLV 0x01 Session Information byte 0 (qmi-enums-uim.h):
 * Slot 1 (0): 0=PriGW, 1=Pri1x, 4=Nonprov1, 6=Card1, 8=Logical1
 * Slot 2 (1): 2=SecGW, 3=Sec1x, 5=Nonprov2, 7=Card2, 9=Logical2 */
static inline uint8_t cbd_uim_read_slot(const uint8_t *sdu, uint32_t n, uint8_t *sess_out)
{
    uint32_t len = 0;
    const uint8_t *sess = cbd_find(sdu, n, 0x01, &len);
    const uint8_t st = (sess && len >= 1u) ? sess[0] : 0u;
    if (sess_out) *sess_out = st;
    return (st == 2u || st == 3u || st == 5u || st == 7u || st == 9u) ? 1u : 0u;
}
/* The content of a successful read, at most room bytes: its length, or 0. */
static inline uint32_t cbd_uim_read_content(const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
    uint32_t len = 0;
    if (!cbd_sdu_ok(sdu, n) || sdu[0] != 2u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT || cbd_error(sdu, n)) return 0;
    const uint8_t *r = cbd_find(sdu, n, 0x11, &len);
    if (!r || len < 2u || cbd_rd16(r) != len - 2u || len - 2u > room) return 0;
    for (uint32_t i = 0; i < len - 2u; i++) out[i] = r[2 + i];
    return len - 2u;
}
/* EF_ICCID keeps each digit pair low nibble first: swap into reading order. */
static inline int cbd_iccid_from_ef(const uint8_t *ef, uint32_t n, uint8_t out[CBD_ICCID_BYTES])
{
    if (n != CBD_ICCID_BYTES) return 0;
    for (uint32_t i = 0; i < CBD_ICCID_BYTES; i++) out[i] = (uint8_t)(ef[i] << 4 | ef[i] >> 4);
    return 1;
}
/* EF_IMSI: a length byte (digit bytes that follow), then digit 1 in the high nibble of the first byte above the parity nibble, then
 * pairs low nibble first, F filling. Repacked in reading order, padded with F. */
static inline int cbd_imsi_from_ef(const uint8_t *ef, uint32_t n, uint8_t out[CBD_IMSI_BYTES])
{
    uint8_t digits[16];
    uint32_t count = 0;
    if (n < 2u || !ef[0] || ef[0] > 8u || n < 1u + ef[0]) return 0;
    for (uint32_t i = 1; i <= ef[0]; i++) {
        const uint8_t lo = ef[i] & 0xfu, hi = ef[i] >> 4;
        if (i > 1u) { if (lo > 9u) break; digits[count++] = lo; }
        if (hi > 9u) break;
        digits[count++] = hi;
    }
    if (count < 6u || count > 15u) return 0;
    for (uint32_t i = 0; i < CBD_IMSI_BYTES; i++) {
        const uint8_t a = 2u * i < count ? digits[2u * i] : 0xfu, b = 2u * i + 1u < count ? digits[2u * i + 1u] : 0xfu;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return 1;
}

/*
 * Apple iOS 18 CommCenter RAT & 5G/4G/3G/2G/SA switching (NAS 0x0033 SetSystemSelectionPreference / 0x0034 GetSystemSelectionPreference):
 * On Apple's Mav22 baseband, Settings -> Cellular -> Voice & Data toggles send Apple-proprietary NAS 0x0033 TLVs without TLV 0x11 (mode_pref):
 *   - 0xa5 (u8):  nas::tlv::EnableNr   (0 = 4G / disable 5G, 1 = enable 5G), paired with 0xa4 (reason) and 0xa6 (NR roaming config)
 *   - 0x31 (u8):  nas::tlv::EnableLTE  (0 = disable LTE, 1 = enable LTE), paired with 0xa0 (reason)
 *   - 0x32 (u8):  nas::tlv::Enable3G   (0 = disable UMTS, 1 = enable UMTS)
 *   - 0xa7 (u8):  nas::tlv::Enable2G   (0 = disable GSM, 1 = enable GSM)
 *   - 0x2e (u32): nas::tlv::NRDisableMode (0 = SA+NSA, 1 = SA disabled / NSA only, 2 = NSA disabled / SA only), paired with 0xa4
 * Qualcomm SM8650 MPSS ignores 0xa0..0xa7 and 0x31/0x32, returning QMI_ERR_NONE while leaving mode_pref stuck at 0x005c (GSM|UMTS|LTE|NR5G).
 * Translate those Apple RAT toggle TLVs into standard Qualcomm TLV 0x11 (mode_pref) + TLV 0x17 (change_duration = permanent, RAM-only via RMTFS),
 * and strip Apple-only TLVs while preserving Qualcomm's TLV 0x2e (nr5g_disable_mode).
 */
#define CBD_NAS_SET_SYS_SEL_PREF 0x0033u
#define CBD_NAS_GET_SYS_SEL_PREF 0x0034u
#define CBD_NAS_MODE_CDMA_1X     0x0001u
#define CBD_NAS_MODE_CDMA_HDR    0x0002u
#define CBD_NAS_MODE_GSM         0x0004u
#define CBD_NAS_MODE_UMTS        0x0008u
#define CBD_NAS_MODE_LTE         0x0010u
#define CBD_NAS_MODE_TDSCDMA     0x0020u
#define CBD_NAS_MODE_NR5G        0x0040u
#define CBD_NAS_MODE_DEFAULT     (CBD_NAS_MODE_GSM | CBD_NAS_MODE_UMTS | CBD_NAS_MODE_LTE | CBD_NAS_MODE_NR5G)

struct cbd_nas_pref {
    uint16_t base_mode_pref;   /* union of RAT bits the modem advertised in NAS 0x0034 TLV 0x11 */
    uint16_t cur_mode_pref;    /* last mode_pref observed from modem or sent by host */
    int8_t nr, lte, umts, gsm; /* -1 = inherit base_mode_pref, 0 = disabled, 1 = enabled */
    uint8_t nr_disable_mode;
    uint8_t init_done;
};
static inline void cbd_nas_pref_init(struct cbd_nas_pref *p)
{
    p->base_mode_pref = CBD_NAS_MODE_DEFAULT;
    p->cur_mode_pref = CBD_NAS_MODE_DEFAULT;
    p->nr = p->lte = p->umts = p->gsm = -1;
    p->nr_disable_mode = 0;
    p->init_done = 1;
}
static inline int cbd_nas_pref_observe(struct cbd_nas_pref *p, uint32_t service, const uint8_t *sdu, uint32_t n)
{
    if (!p->init_done) cbd_nas_pref_init(p);
    if (service != CBD_SVC_NAS || !cbd_sdu_ok(sdu, n)) return 0;
    if ((sdu[0] != 2u && sdu[0] != 4u) || cbd_rd16(sdu + 3) != CBD_NAS_GET_SYS_SEL_PREF) return 0;
    int updated = 0;
    uint32_t len = 0;
    const uint8_t *mp = cbd_find(sdu, n, 0x11, &len);
    if (mp && len == 2u) {
        const uint16_t v = cbd_rd16(mp);
        if (v) {
            p->base_mode_pref |= v;
            p->cur_mode_pref = v;
            updated = 1;
        }
    }
    const uint8_t *nd = cbd_find(sdu, n, 0x2b, &len);
    if (nd && len == 4u) {
        p->nr_disable_mode = (uint8_t)cbd_rd32(nd);
        updated = 1;
    }
    return updated;
}
struct cbd_nas_fix {
    uint32_t len;
    uint16_t mode_pref;
    uint8_t has_apple_rat;
    uint8_t has_nr_disable;
    uint8_t nr_disable_val;
};
static inline struct cbd_nas_fix cbd_nas_sys_sel_fix(struct cbd_nas_pref *p, uint32_t service,
                                                     const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
    struct cbd_nas_fix f = { 0, 0, 0, 0, 0 };
    if (!p->init_done) cbd_nas_pref_init(p);
    if (service != CBD_SVC_NAS || !cbd_sdu_ok(sdu, n) || sdu[0] != 0u || cbd_rd16(sdu + 3) != CBD_NAS_SET_SYS_SEL_PREF) return f;
    uint32_t len = 0;
    const uint8_t *mp = cbd_find(sdu, n, 0x11, &len);
    const int has_mp = (mp && len == 2u);
    if (has_mp) {
        const uint16_t v = cbd_rd16(mp);
        p->cur_mode_pref = v;
        p->nr   = (v & CBD_NAS_MODE_NR5G) ? 1 : 0;
        p->lte  = (v & CBD_NAS_MODE_LTE)  ? 1 : 0;
        p->umts = (v & CBD_NAS_MODE_UMTS) ? 1 : 0;
        p->gsm  = (v & CBD_NAS_MODE_GSM)  ? 1 : 0;
    }
    const uint8_t *en_nr  = cbd_find(sdu, n, 0xa5, &len); const int has_nr  = (en_nr  && len == 1u);
    const uint8_t *en_lte = cbd_find(sdu, n, 0x31, &len); const int has_lte = (en_lte && len == 1u);
    const uint8_t *en_3g  = cbd_find(sdu, n, 0x32, &len); const int has_3g  = (en_3g  && len == 1u);
    const uint8_t *en_2g  = cbd_find(sdu, n, 0xa7, &len); const int has_2g  = (en_2g  && len == 1u);
    const uint8_t *nr_dis = cbd_find(sdu, n, 0x2e, &len); const int has_nd  = (nr_dis && len == 4u);
    const int has_meta = (cbd_find(sdu, n, 0xa0, &len) != 0) || (cbd_find(sdu, n, 0xa4, &len) != 0) || (cbd_find(sdu, n, 0xa6, &len) != 0);
    const int has_dur  = (cbd_find(sdu, n, 0x17, &len) != 0);
    if (has_nr)  p->nr   = en_nr[0]  ? 1 : 0;
    if (has_lte) p->lte  = en_lte[0] ? 1 : 0;
    if (has_3g)  p->umts = en_3g[0]  ? 1 : 0;
    if (has_2g)  p->gsm  = en_2g[0]  ? 1 : 0;
    if (has_nd) {
        p->nr_disable_mode = (uint8_t)cbd_rd32(nr_dis);
        f.has_nr_disable = 1;
        f.nr_disable_val = p->nr_disable_mode;
    }
    f.has_apple_rat = (uint8_t)(has_nr || has_lte || has_3g || has_2g);
    if (!f.has_apple_rat && !(has_nd && has_meta)) return f;

    uint16_t mode = p->base_mode_pref ? p->base_mode_pref : CBD_NAS_MODE_DEFAULT;
    if (p->gsm  >= 0) mode = p->gsm  ? (uint16_t)(mode | CBD_NAS_MODE_GSM)  : (uint16_t)(mode & ~CBD_NAS_MODE_GSM);
    if (p->umts >= 0) mode = p->umts ? (uint16_t)(mode | CBD_NAS_MODE_UMTS) : (uint16_t)(mode & ~CBD_NAS_MODE_UMTS);
    if (p->lte  >= 0) mode = p->lte  ? (uint16_t)(mode | CBD_NAS_MODE_LTE)  : (uint16_t)(mode & ~CBD_NAS_MODE_LTE);
    if (p->nr   >= 0) mode = p->nr   ? (uint16_t)(mode | CBD_NAS_MODE_NR5G) : (uint16_t)(mode & ~CBD_NAS_MODE_NR5G);
    if (p->lte == 0)  mode = (uint16_t)(mode & ~CBD_NAS_MODE_NR5G);
    if (!mode)        mode = CBD_NAS_MODE_GSM;
    f.mode_pref = has_mp ? p->cur_mode_pref : mode;

    const uint32_t end = 7u + cbd_rd16(sdu + 5);
    if (room < end + 12u) return f;
    uint32_t w = 7u;
    for (uint32_t i = 0; i < 7u; i++) out[i] = sdu[i];
    for (uint32_t at = 7u; at < end; at += 3u + cbd_rd16(sdu + at + 1)) {
        const uint8_t t = sdu[at];
        const uint32_t l = cbd_rd16(sdu + at + 1);
        if (t == 0x31u || t == 0x32u || t == 0xa0u || t == 0xa4u || t == 0xa5u || t == 0xa6u || t == 0xa7u) continue;
        const uint32_t add = cbd_tlv(out + w, room - w, t, sdu + at + 3, l);
        if (!add) { struct cbd_nas_fix z = { 0, 0, 0, 0, 0 }; return z; }
        w += add;
    }
    if (f.has_apple_rat && !has_mp) {
        uint8_t mb[2];
        cbd_wr16(mb, mode);
        const uint32_t add = cbd_tlv(out + w, room - w, 0x11, mb, 2);
        if (!add) { struct cbd_nas_fix z = { 0, 0, 0, 0, 0 }; return z; }
        w += add;
        p->cur_mode_pref = mode;
    }
    if (!has_dur) {
        const uint8_t perm = 1u; /* QMI_NAS_CHANGE_DURATION_PERMANENT (memory-only via RMTFS) */
        const uint32_t add = cbd_tlv(out + w, room - w, 0x17, &perm, 1);
        if (!add) { struct cbd_nas_fix z = { 0, 0, 0, 0, 0 }; return z; }
        w += add;
    }
    cbd_wr16(out + 5, w - 7u);
    f.len = w;
    return f;
}

/*
 * DSD 0x006a (UI_INFO_IND) stale 5G icon guard:
 * Qualcomm SM8650 holds or delays DSD 0x006a UI_INFO_IND when dropping from 5G (rat=6) to LTE (rat=3), leaving CommCenter's
 * data ui modifier stuck on kNewRadioUltraWideBand/kNewRadioBasic ("reported data mode adjusted to kNRNSA (ui modifier)").
 * When the user explicitly disables 5G (nr == 0) and the serving bearer is non-5G, clear ui_mask to 0 so the status bar
 * switches to 4G immediately without waiting for any modem 5G icon hysteresis timer.
 */
#define CBD_DSD_SYSTEM_STATUS_IND 0x0026u
#define CBD_DSD_UI_INFO_IND       0x006au
#define CBD_DSD_RAT_5G            6u

struct cbd_dsd_ui {
    uint32_t last_tech, last_rat, last_so_lo, last_so_hi;
    uint8_t last_ui_5g;
    uint8_t known;
    uint8_t channel;
    uint8_t cid;
};
static inline uint32_t cbd_dsd_ui_tlv_clear(uint32_t tech, uint32_t rat, uint32_t so_lo, uint32_t so_hi, uint8_t *tlvs, uint32_t room)
{
    uint8_t v[24];
    cbd_wr32(v + 0, tech);
    cbd_wr32(v + 4, rat);
    cbd_wr32(v + 8, so_lo);
    cbd_wr32(v + 12, so_hi);
    cbd_wr32(v + 16, 0u);
    cbd_wr32(v + 20, 0u);
    return cbd_tlv(tlvs, room, 0x10, v, sizeof v);
}
/* Clamp a DSD 0x006a indication's ui_mask to 0 when 5G is explicitly disabled and RAT != 5G. Returns fixed SDU length, or 0. */
static inline uint32_t cbd_dsd_ui_fix(const struct cbd_nas_pref *nas, struct cbd_dsd_ui *u,
                                      uint32_t service, uint8_t channel, uint8_t cid,
                                      const uint8_t *sdu, uint32_t n, uint8_t *out, uint32_t room)
{
    if (service != CBD_SVC_DSD || !cbd_sdu_ok(sdu, n) || sdu[0] != 4u || cbd_rd16(sdu + 3) != CBD_DSD_UI_INFO_IND) return 0;
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, 0x10, &len);
    if (!v || len < 24u) return 0;
    u->known = 1; u->channel = channel; u->cid = cid;
    u->last_tech = cbd_rd32(v + 0);
    u->last_rat = cbd_rd32(v + 4);
    u->last_so_lo = cbd_rd32(v + 8);
    u->last_so_hi = cbd_rd32(v + 12);
    const int ui_5g = (cbd_rd32(v + 16) != 0u || cbd_rd32(v + 20) != 0u);
    u->last_ui_5g = (uint8_t)ui_5g;
    if (!nas->init_done || nas->nr != 0 || u->last_rat == CBD_DSD_RAT_5G || !ui_5g) return 0;
    const uint32_t total = 7u + cbd_rd16(sdu + 5);
    if (room < total) return 0;
    for (uint32_t i = 0; i < total; i++) out[i] = sdu[i];
    const uint32_t off = (uint32_t)(v - sdu);
    cbd_wr32(out + off + 16, 0u);
    cbd_wr32(out + off + 20, 0u);
    u->last_ui_5g = 0;
    return total;
}

#endif /* COACHZ_BB_DATA_H */
