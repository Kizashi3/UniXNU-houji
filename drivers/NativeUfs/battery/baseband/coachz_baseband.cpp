// SPDX-License-Identifier: BSD-2-Clause
// The cellular bridge: the IOKit side of Apple's PCIe baseband (AppleBaseband, AppleBasebandPCIControl and one
// AppleBasebandPCIInterface per channel, with the user-client classes the sandbox knows them by) over this SoC's modem. ABM and
// BBUpdater talk to these as to an MHI modem; the QMUX channels go to the modem's QMI services over QRTR (coachz_bb_qmux.h), the
// sahara channel is answered by a device end that reads and drops the firmware it is offered (coachz_bb_sahara.h), and the board
// methods are answered by coachz_bb_control.h. Started only with /chosen/coachz-baseband (tools/xnu_screen.py --baseband).
//
// Threads: the Wi-Fi thread owns QRTR (bsd/dev/coachz_wifi.c): it hands modem messages to coachz_baseband_qrtr and sends what
// coachz_baseband_poll gives it. User threads only queue. One lock covers the bridge state and the queues; user memory is copied
// outside it, and asynchronous reads complete on a thread call.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <kern/thread_call.h>
#include <kern/clock.h>

#include "coachz_bb_qmux.h"
#include <pexpert/pexpert.h>
#include "coachz_bb_nasmux.h"
#include "coachz_bb_gps.h"
#include "coachz_bb_sahara.h"
#include "coachz_bb_control.h"
#include "coachz_bb_channels.h"
#include "coachz_bb_data.h"
#include "coachz_bb_pdp.h"
#include "coachz_bb_esim.h"

#define BB_FRAME_MAX (64u * 1024u)       // one read or write: a QMUX frame, a SAHARA packet or a READ_DATA answer
// Frames waiting for ABM, per channel. At boot the 53 clients' registrations and indications arrive faster than ABM reads; with 64 the
// queue overflowed every boot (5 to 22 frames), a lost VOICE answer made CommCenter reset the baseband (ATCS_TIMEOUT) and lost UIM and
// NAS frames left the SIM and registration state stale until the SIM was reinserted. A dropped frame is a lost answer: keep room.
#define BB_QUEUE 1024u
#define BB_READS 8u                      // asynchronous reads waiting for a frame, per channel
#define BB_TX 512u                       // QMI messages waiting for the QRTR/GLINK thread
#define BB_SYNC_READ_SECONDS 30u

// Which SAHARA images the device end asks for. SBL1 (Qualcomm image id 0x15) is the first image a boot loader requests; the rest of
// a Mav16 boot (rpm, tz, apps, acdb, mba, qdsp6sw in the bbfw) follow once BBUpdater's log shows how it takes this one.
static const uint32_t bb_sahara_images[] = { 0x15 };

namespace {
struct bb_frame { uint32_t len; uint8_t *data; };
struct bb_read { OSAsyncReference64 reference; IOMemoryDescriptor *memory; uint32_t len; void *owner; };
struct bb_channel {
  bb_frame frames[BB_QUEUE];
  uint32_t head, count;
  bb_read reads[BB_READS];
  uint32_t reads_waiting;
  void *owner;
  uint32_t opens, frames_in, frames_out, frames_dropped, bytes_in, bytes_out;
};
struct bb_tx { uint32_t local_port, node, port, len; uint8_t *data; };
}

extern "C" void houji_ipa_set_qmap_version(uint32_t qmap_ver);

#define BB_TRACE_KINDS 512u
#define BB_TRACE_BUDGET 6000u
struct bb_heap_state {
  struct cbq_bridge qmux;
  struct cbs_device sahara;
  bb_channel ch[CBH_PUBLISHED];
  uint8_t out[BB_FRAME_MAX];
  struct cbp_client pdp_clients[CBQ_MAX_CLIENTS];
  uint8_t fix[2048];
  struct cbe esim;
  uint64_t trace_key[BB_TRACE_KINDS];
  uint32_t trace_count[BB_TRACE_KINDS];
  struct cbd_nas_pref nas_pref[2];
  struct cbd_dsd_ui dsd_ui[2];
  uint8_t dsd_sub[CBQ_MAX_CLIENTS];
  struct cbn_mux nasmux;
  struct cbg_state gps;
  uint8_t nas_out[4096];
  bb_tx txq[BB_TX];
  bb_tx uim_held[BB_TX];
  uint8_t uim_cid[BB_TX];
  /* Temporary LTE fallback state when Apple CommCenter issues QMI_NAS 0x00e2 ("Re-selecting LTE"). */
  uint8_t  lte_reselect_active;
  uint8_t  lte_reselect_in_call;
  uint8_t  lte_reselect_pool;
  uint16_t lte_reselect_saved_pref;
  uint16_t lte_reselect_txn;
  uint32_t lte_reselect_restore_at;
};
static bb_heap_state *bb_s;
#define bb_qmux        (bb_s->qmux)
#define bb_sahara      (bb_s->sahara)
#define bb_ch          (bb_s->ch)
#define bb_out         (bb_s->out)
#define bb_pdp_clients (bb_s->pdp_clients)
#define bb_fix         (bb_s->fix)
#define bb_esim        (bb_s->esim)
#define bb_trace_key   (bb_s->trace_key)
#define bb_trace_count (bb_s->trace_count)
#define bb_nas         (bb_s->nas_pref)
#define bb_dsd_ui      (bb_s->dsd_ui)
#define bb_dsd_sub     (bb_s->dsd_sub)
#define bb_nasmux      (bb_s->nasmux)
#define bb_gps         (bb_s->gps)
#define bb_nas_out     (bb_s->nas_out)
#define bb_txq         (bb_s->txq)
#define bb_uim_held    (bb_s->uim_held)
#define bb_uim_cid     (bb_s->uim_cid)

static IOLock *bb_lock;
static thread_call_t bb_complete_call;
static struct cbc_state bb_control;
static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped, bb_tx_retries, bb_del_retries;
static int (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);
static int (*bb_del_client)(uint32_t local_port);
static int bb_published;
static uint32_t bb_private_seen[64], bb_private_count, bb_ctl_logged;
static uint32_t bb_pdp_owners[CBQ_MAX_CLIENTS];
static struct cbd_setup bb_data;         // the data port setup ModemManager runs for IPA (coachz_bb_data.h)
static int bb_data_slot[2] = { -1, -1 }; // the bridge's own DPM and WDA clients
static uint32_t bb_endpoint_fixes, bb_activations;
static int bb_esim_slot = -1;
static int bb_gps_slot = -1;
static uint32_t bb_uim_head, bb_uim_count;
static uint8_t *bb_esim_in, *bb_esim_resp;
#define BB_ESIM_BYTES (1024u * 1024u)

static uint32_t bb_now_ms(void)
{
  uint64_t ticks, ns;
  clock_get_uptime(&ticks);
  absolutetime_to_nanoseconds(ticks, &ns);
  return (uint32_t)(ns / 1000000u);
}

extern "C" {
int coachz_baseband_enabled(void);
void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), int (*del_client)(uint32_t));
void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port);
void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port);
int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size);
void coachz_baseband_poll(void);
void coachz_baseband_report(unsigned second);
}

// ------------------------------------------------------------------ device tree
static OSData *bb_chosen(const char *path, const char *key)
{
  IORegistryEntry *entry = IORegistryEntry::fromPath(path, gIODTPlane);
  if (!entry) return nullptr;
  OSData *value = OSDynamicCast(OSData, entry->getProperty(key));
  if (value) value->retain();
  entry->release();
  return value;
}

extern "C" int coachz_baseband_enabled(void)
{
  static int cached = -1;
  if (cached < 0) {
    OSData *value = bb_chosen("/chosen", "coachz-baseband");
    uint32_t on = 0;
    if (value && value->getLength() == 4) memcpy(&on, value->getBytesNoCopy(), 4);
    OSSafeReleaseNULL(value);
    cached = on != 0;
  }
  return cached;
}

// ------------------------------------------------------------------ queues (bb_lock held)
static void bb_complete(thread_call_param_t, thread_call_param_t);

static void bb_init(void)
{
  if (bb_lock) return;
  bb_s = static_cast<bb_heap_state *>(IOMallocData(sizeof(bb_heap_state)));
  if (!bb_s) {
    printf("COACHZ baseband: IOMallocData(%zu) failed\n", sizeof(bb_heap_state));
    return;
  }
  bzero(bb_s, sizeof(bb_heap_state));
  bb_lock = IOLockAlloc();
  bb_complete_call = thread_call_allocate(bb_complete, nullptr);
  cbq_init(&bb_qmux);
  cbn_init(&bb_nasmux);
  cbg_init(&bb_gps);
  bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
           bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
  // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
  const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
  cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);
  cbc_init(&bb_control);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  cbd_nas_pref_init(&bb_nas[0]);
  cbd_nas_pref_init(&bb_nas[1]);
}

// Probe: QMI header fields of each message (service, type, message, transaction, length, QMI error), never TLV contents, so no APN,
// ICCID, APDU or address reaches the log. UIM, VINYL and WDS print every message; other services the first 6 of a kind, then each
// power of two. A budget keeps the log ring from filling; the periodic report says how many lines it held back.
static uint32_t bb_trace_lines, bb_trace_held;
static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)
{
  if (!service || n < 7u) return;   // CTL has its own SDU layout and its own lines
  const uint32_t type = sdu[0], txn = cbd_rd16(sdu + 1), message = cbd_rd16(sdu + 3);
  const uint32_t error = type == 2u ? (cbd_sdu_ok(sdu, n) ? cbd_error(sdu, n) : 0xfffeu) : 0u;
  const uint64_t key = 1u + ((uint64_t)((uint32_t)dir[0] << 8 | (uint32_t)dir[4]) << 48 |(uint64_t)service << 40 | (uint64_t)type << 32 |
    (uint64_t)message << 16 | error);
  uint32_t count = 0;
  for (uint32_t i = 0, at = (uint32_t)(key * 0x9e3779b97f4a7c15ull >> 55) % BB_TRACE_KINDS; i < BB_TRACE_KINDS; i++, at = (at + 1) % BB_TRACE_KINDS) {
    if (bb_trace_key[at] != key && bb_trace_key[at]) continue;
    bb_trace_key[at] = key;
    count = ++bb_trace_count[at];
    break;
  }
  const bool always = service == CBE_SVC_UIM || service == CBE_SVC_VINYL || service == CBD_SVC_WDS;
  if (!always && count > 6u && (count & (count - 1u))) return;
  if (bb_trace_lines >= BB_TRACE_BUDGET) { bb_trace_held++; return; }
  bb_trace_lines++;
  printf("COACHZ qmi: %s ch %u svc 0x%x cid %u type %u msg 0x%x txn %u len %u err 0x%x n %u t %u\n",
         dir, channel, service, cid, type, message, txn, n, error, count, bb_now_ms());
}
// A QMUX frame (I/F type 1, length, flags, service, client id, then the SDU).
static void bb_trace_frame(const char *dir, uint32_t channel, const uint8_t *frame, uint32_t len)
{
  if (len >= CBQ_HDR + 7u && frame[0] == 1u) bb_trace(dir, channel, frame[4], frame[5], frame + CBQ_HDR, len - CBQ_HDR);
}

static void bb_push(uint32_t channel, const uint8_t *data, uint32_t len)
{
  if (channel == CBH_QMUX1 || channel == CBH_QMUX2) bb_trace_frame("to-host", channel == CBH_QMUX1 ? 1u : 2u, data, len);
  bb_channel *c = &bb_ch[channel];
  uint8_t *copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || c->count == BB_QUEUE) {
    if (copy) IOFreeData(copy, len);
    // Probe: which answer was lost (header fields only).
    if (c->frames_dropped < 32u)
      printf("COACHZ baseband: dropped frame for ABM on channel %u (%s, %u queued, %u bytes) svc 0x%x type %u msg 0x%x\n", channel,
             copy ? "queue full" : "no memory", c->count, len, len > 4 ? data[4] : 0u, len > CBQ_HDR ? data[CBQ_HDR] : 0u,
             len > CBQ_HDR + 4 ? (uint32_t)(data[CBQ_HDR + 3] | data[CBQ_HDR + 4] << 8) : 0u);
    c->frames_dropped++;
    return;
  }
  memcpy(copy, data, len);
  c->frames[(c->head + c->count++) % BB_QUEUE] = { len, copy };
  c->frames_out++;
  c->bytes_out += len;
  IOLockWakeup(bb_lock, c, false);
  if (c->reads_waiting && bb_complete_call) thread_call_enter(bb_complete_call);
}

static bb_frame bb_pop(uint32_t channel)
{
  bb_channel *c = &bb_ch[channel];
  bb_frame f = { 0, nullptr };
  if (!c->count) return f;
  f = c->frames[c->head];
  c->head = (c->head + 1) % BB_QUEUE;
  c->count--;
  return f;
}

static void bb_flush(uint32_t channel)
{
  for (bb_frame f = bb_pop(channel); f.data; f = bb_pop(channel)) IOFreeData(f.data, f.len);
}

// A QMI message for the modem, sent by the Wi-Fi thread from coachz_baseband_poll.
static void bb_queue_tx(uint32_t local_port, uint32_t node, uint32_t port, const uint8_t *data, uint32_t len)
{
  uint8_t *copy = len ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
  if (!copy || bb_tx_count == BB_TX) {
    if (copy) IOFreeData(copy, len);
    bb_tx_dropped++;
    return;
  }
  memcpy(copy, data, len);
  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy };
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used && bb_qmux.client[slot].channel == CBQ_INTERNAL)
    bb_trace("int-tx", 0, bb_qmux.client[slot].service, bb_qmux.client[slot].cid, data, len);
}

// BBUEUR13Loader pushes the SBL with SendImage on pbl, frees that transport, opens sahara and waits 40 s for the loaded SBL's HELLO there. So the
// HELLO goes out when sahara opens after a SendImage.
static bool bb_boot_image_sent;

static void bb_sahara_restart(void)
{
  struct cbs_out o;
  bb_flush(CBH_SAHARA);
  cbs_init(&bb_sahara, bb_sahara_images, sizeof bb_sahara_images / sizeof bb_sahara_images[0], 0x10000);
  cbs_start(&bb_sahara, &o);
  for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
  printf("COACHZ baseband: sahara hello\n");
}

static void bb_private_note(uint32_t service, uint32_t message)
{
  const uint32_t key = service << 16 | (message & 0xffff);
  for (uint32_t i = 0; i < bb_private_count; i++)
    if (bb_private_seen[i] == key) return;
  if (bb_private_count < 64) bb_private_seen[bb_private_count++] = key;
  printf("COACHZ baseband: private QMI service 0x%x message 0x%x answered not supported\n", service, message);
}

// ------------------------------------------------------------------ data port setup (bb_lock held)
static void bb_data_step(void)
{
  uint8_t sdu[128];
  uint32_t service = 0;
  const uint32_t n = cbd_next(&bb_data, sdu, sizeof sdu, &service);
  if (!n) {
    if (!bb_data.wda_error) {
      houji_ipa_set_qmap_version(bb_data.dl_dap == CBD_DAP_QMAPV5 ? 5u : (bb_data.dl_dap == CBD_DAP_QMAPV4 ? 4u : 1u));
    }
    printf("COACHZ baseband: data port: DPM open %s 0x%x; WDA set data format error 0x%x, link %d, uplink %d, downlink %d (asked %u), %d datagrams, %d bytes\n",
           bb_data.has_dpm ? "error" : "skipped, no service,", bb_data.dpm_error, bb_data.wda_error, (int)bb_data.llp, (int)bb_data.ul_dap,
           (int)bb_data.dl_dap, cbd_daps[bb_data.dap_index], (int)bb_data.dl_datagrams, (int)bb_data.dl_size);
    return;
  }
  int *slot = &bb_data_slot[service == CBD_SVC_DPM ? 0 : 1];
  if (*slot < 0) *slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, service);
  const struct cbq_server *server = cbq_server_find(&bb_qmux, service);
  if (*slot < 0 || !server) {
    printf("COACHZ baseband: data port: no client for service %u\n", service);
    bb_data.step = CBD_DONE;
    return;
  }
  bb_queue_tx(CBQ_PORT_BASE + (uint32_t)*slot, server->node, server->port, sdu, n);
}

static void bb_data_start(void)
{
  if (bb_data.step != CBD_IDLE) return;
  bb_data.has_dpm = cbq_server_find(&bb_qmux, CBD_SVC_DPM) != nullptr;
  bb_data.has_wda = cbq_server_find(&bb_qmux, CBD_SVC_WDA) != nullptr;
  bb_data_step();
}

// WDS is still entirely owned by CommCenter. Observe only wire lifecycle facts, never credentials or addresses.
static void bb_pdp_note(uint32_t local_port, uint32_t cid, uint32_t channel, const uint8_t *sdu, uint32_t n)
{
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  if (slot >= CBQ_MAX_CLIENTS || !cbd_sdu_ok(sdu, n)) return;
  const uint32_t owner = 1u + cid + (channel << 8);
  if (bb_pdp_owners[slot] != owner) {
    bzero(&bb_pdp_clients[slot], sizeof bb_pdp_clients[slot]);
    bb_pdp_clients[slot].family = 4; // WDS default family, overridden by Set IP Family or Start Network
    bb_pdp_owners[slot] = owner;
  }
  cbp_client &c = bb_pdp_clients[slot];
  if (cbp_observe(&c, sdu, n))
    printf("COACHZ pdp: WDS type %u message 0x%x txn %u mux %u family %u active %u error %u address-fields %u\n",
      sdu[0], cbd_rd16(sdu + 3), cbd_rd16(sdu + 1), c.mux, c.family, c.active,
      sdu[0] == 2 ? cbd_error(sdu, n) : 0, c.settings);
  const bool start_failed = sdu[0] == 2 && cbd_rd16(sdu + 3) == CBP_START && cbd_error(sdu, n);
  if (start_failed || (sdu[0] == 4 && cbd_rd16(sdu + 3) == CBP_STATUS && !c.active)) {
    // libqmi WDS 0x20 responses and 0x22 indications use the same call-end TLVs.
    uint32_t reason_size = 0, verbose_size = 0;
    const uint8_t *reason = cbd_find(sdu, n, 0x10, &reason_size);
    const uint8_t *verbose = cbd_find(sdu, n, 0x11, &verbose_size);
    printf("COACHZ pdp: %s cid %u channel %u mux %u family %u reason-present %u reason %u verbose-present %u type %u code %d\n",
      start_failed ? "start failed" : "disconnected", cid, channel, c.mux, c.family, reason && reason_size == 2u,
      reason && reason_size == 2u ? cbd_rd16(reason) : 0u, verbose && verbose_size == 4u,
      verbose && verbose_size == 4u ? cbd_rd16(verbose) : 0u,
      verbose && verbose_size == 4u ? static_cast<int16_t>(cbd_rd16(verbose + 2)) : 0);
  }
}

static void bb_pdp_after_rx(uint32_t local_port, const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  // Apple Mav22 CommCenter ignores QMI WDS Start Network (0x0020) 3GPP (type 6, e.g. code 51
  // ONLY_IPV6_ALLOWED on IMS) and MobileIP (type 1) failures in handleActivateResponse(),
  // waiting for a follow-up WDS_PKT_SRVC_STATUS_IND (0x0022) DISCONNECTED indication to release
  // the pending IP family; stock SM8650 MPSS never sends 0x0022 on a Start Network failure,
  // leaving IPv6-only IMS stuck in "qmiOnline: pend" after Airplane Mode toggles.
  if (r.service != CBD_SVC_WDS || !cbd_sdu_ok(sdu, n)) return;
  if (sdu[0] != 2u || cbd_rd16(sdu + 3) != CBP_START || !cbd_error(sdu, n)) return;
  uint32_t reason_size = 0, verbose_size = 0;
  const uint8_t *reason = cbd_find(sdu, n, 0x10u, &reason_size);
  const uint8_t *verbose = cbd_find(sdu, n, 0x11u, &verbose_size);
  if (!verbose || verbose_size != 4u) return;
  const uint16_t vtype = cbd_rd16(verbose);
  const uint16_t vcode = cbd_rd16(verbose + 2);
  if (vtype != 1u && vtype != 6u) return;
  const uint32_t slot = local_port - CBQ_PORT_BASE;
  const uint8_t family = (slot < CBQ_MAX_CLIENTS && (bb_pdp_clients[slot].family == 4u || bb_pdp_clients[slot].family == 6u))
    ? bb_pdp_clients[slot].family : 4u;
  uint8_t tlvs[21];
  uint32_t w = 0;
  tlvs[w++] = 0x01u; tlvs[w++] = 2u; tlvs[w++] = 0u; tlvs[w++] = 1u; tlvs[w++] = 0u;
  tlvs[w++] = 0x10u; tlvs[w++] = 2u; tlvs[w++] = 0u;
  if (reason && reason_size == 2u) { tlvs[w++] = reason[0]; tlvs[w++] = reason[1]; }
  else { tlvs[w++] = 1u; tlvs[w++] = 0u; }
  tlvs[w++] = 0x11u; tlvs[w++] = 4u; tlvs[w++] = 0u;
  tlvs[w++] = verbose[0]; tlvs[w++] = verbose[1]; tlvs[w++] = verbose[2]; tlvs[w++] = verbose[3];
  tlvs[w++] = 0x12u; tlvs[w++] = 1u; tlvs[w++] = 0u; tlvs[w++] = family;
  const uint32_t mlen = cbq_private_indication(CBP_STATUS, CBD_SVC_WDS, r.cid, tlvs, w, bb_out, sizeof bb_out);
  if (mlen) {
    bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, mlen);
    printf("COACHZ pdp: synthesized WDS 0x0022 disconnect ind cid %u ch %u fam %u vtype %u vcode %u\n",
           r.cid, r.channel, family, vtype, vcode);
  }
}

static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu);

static uint16_t bb_nas_next_int_txn(void)
{
  uint16_t t = bb_s->lte_reselect_txn;
  if (t < CBN_INTERNAL_TXN_BASE || t >= 0xfffeu) t = CBN_INTERNAL_TXN_BASE;
  bb_s->lte_reselect_txn = (uint16_t)(t + 1u);
  if (bb_s->lte_reselect_txn >= 0xfffeu) bb_s->lte_reselect_txn = CBN_INTERNAL_TXN_BASE;
  return t;
}

static bool bb_nas_send_mode_pref(uint8_t pool, uint16_t mode_pref, const char *reason)
{
  const struct cbq_server *srv = cbq_server_find(&bb_qmux, CBN_SVC_NAS);
  if (!srv || pool >= CBN_POOLS) return false;
  uint8_t sdu[24];
  const uint16_t txn = bb_nas_next_int_txn();
  sdu[0] = CBQ_QMI_REQUEST;
  cbq_wr16(sdu + 1, txn);
  cbq_wr16(sdu + 3, CBD_NAS_SET_SYS_SEL_PREF);
  uint32_t w = CBQ_SDU_HDR;
  uint8_t mb[2];
  cbd_wr16(mb, mode_pref);
  w += cbd_tlv(sdu + w, sizeof sdu - w, 0x11u, mb, 2u);
  const uint8_t dur = 0u; /* QMI_NAS_CHANGE_DURATION_POWER_CYCLE */
  w += cbd_tlv(sdu + w, sizeof sdu - w, 0x17u, &dur, 1u);
  cbq_wr16(sdu + 5, (uint16_t)(w - CBQ_SDU_HDR));
  bb_nasmux.pool_used[pool] = 1u;
  bb_queue_tx(CBN_PORT_BASE + (uint32_t)pool, srv->node, srv->port, sdu, w);
  printf("COACHZ nas: %s -> synthetic NAS 0x0033 mode_pref=0x%04x pool=%u txn=0x%04x\n",
         reason, (unsigned)mode_pref, (unsigned)pool, (unsigned)txn);
  return true;
}

static void bb_nas_lte_reselect_check(void)
{
  if (!bb_s || !bb_s->lte_reselect_active || bb_s->lte_reselect_in_call) return;
  if ((int32_t)(bb_now_ms() - bb_s->lte_reselect_restore_at) < 0) return;
  const uint16_t restore = bb_s->lte_reselect_saved_pref ? bb_s->lte_reselect_saved_pref : CBD_NAS_MODE_DEFAULT;
  const uint8_t pool = bb_s->lte_reselect_pool;
  bb_s->lte_reselect_active = 0u;
  bb_nas_send_mode_pref(pool, restore, "LTE fallback timer expired, restoring NR5G");
}

// A request for the modem, with the data port named as this modem has it.
static void bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service == CBD_SVC_WDS) bb_pdp_note(r.local_port, r.cid, r.channel, sdu, r.len);
  bb_sim_request(r, sdu);
  if (r.service == CBE_SVC_UIM && bb_esim.route_failed) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_INTERNAL, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  if (r.service == CBE_SVC_UIM && bb_esim_in && bb_esim_resp &&
      (bb_esim.freeze || (!bb_esim.slots.known && r.len >= 7 && cbd_rd16(sdu + 3) == CBE_UIM_GET_CARD_STATUS))) {
    uint8_t *copy = bb_uim_count < BB_TX ? static_cast<uint8_t *>(IOMallocData(r.len)) : nullptr;
    if (copy) {
      memcpy(copy, sdu, r.len);
      const uint32_t slot = (bb_uim_head + bb_uim_count++) % BB_TX;
      bb_uim_held[slot] = { r.local_port, r.node, r.port, r.len, copy };
      bb_uim_cid[slot] = r.cid;
    } else {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_DEVICE_IN_USE, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    }
    return;
  }
  if (r.service == CBN_SVC_NAS && r.channel < CBQ_CHANNELS && cbd_sdu_ok(sdu, r.len) && sdu[0] == CBQ_QMI_REQUEST) {
    const uint16_t nas_msg = cbd_rd16(sdu + 3);
    if (nas_msg == 0x00e2u) {
      // Apple CommCenter issues QMI_NAS 0x00e2 ("Re-selecting LTE as the current RAT") when a 5G NR
      // cell lacks VoNR/autonomous EPSFB (EPSInviteResponseTimeout = 6s). Stock SM8650 MPSS always
      // rejects 0x00e2 with QMI_ERR_INTERNAL (3), aborting the call on NR. Answer QMI_ERR_NONE and
      // bridge LTE reselection via standard QMI_NAS 0x0033 (SetSystemSelectionPreference) on the
      // subscription's pooled QRTR port, then auto-restore NR5G after the call ends.
      const uint32_t ans = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (ans) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, ans);
      uint8_t pool = CBN_POOL_SUB0;
      const uint32_t slot = r.local_port - CBQ_PORT_BASE;
      if (slot < CBQ_MAX_CLIENTS && bb_nasmux.client[slot].active) pool = bb_nasmux.client[slot].pool;
      uint32_t rm_len = 0;
      const uint8_t *rm = cbd_find(sdu, r.len, 0x01u, &rm_len);
      const uint16_t rat_mask = (rm && rm_len >= 2u) ? cbd_rd16(rm) : 0u;
      const uint32_t nsub = (pool == CBN_POOL_SUB1) ? 1u : 0u;
      if ((rat_mask & CBD_NAS_MODE_LTE) && !(rat_mask & CBD_NAS_MODE_NR5G)) {
        const uint16_t saved = bb_s->lte_reselect_active
            ? bb_s->lte_reselect_saved_pref
            : (bb_nas[nsub].cur_mode_pref ? bb_nas[nsub].cur_mode_pref
               : (bb_nas[nsub].base_mode_pref ? bb_nas[nsub].base_mode_pref : CBD_NAS_MODE_DEFAULT));
        if ((saved & CBD_NAS_MODE_NR5G) && bb_nas[nsub].nr != 0) {
          const uint16_t lte_pref = (uint16_t)((saved & ~CBD_NAS_MODE_NR5G) | CBD_NAS_MODE_LTE);
          if (!bb_s->lte_reselect_active) {
            bb_s->lte_reselect_saved_pref = saved;
            bb_s->lte_reselect_active = 1u;
            bb_s->lte_reselect_in_call = 0u;
            bb_s->lte_reselect_pool = pool;
            bb_s->lte_reselect_restore_at = bb_now_ms() + 45000u;
            bb_nas_send_mode_pref(pool, lte_pref, "NAS 0x00e2 LTE reselect");
          } else {
            bb_s->lte_reselect_restore_at = bb_now_ms() + 45000u;
            if ((bb_nas[nsub].cur_mode_pref & CBD_NAS_MODE_NR5G) != 0u) {
              bb_nas_send_mode_pref(pool, lte_pref, "NAS 0x00e2 LTE reselect retry");
            } else {
              printf("COACHZ nas: NAS 0x00e2 answered ok (LTE fallback already active, extended 45s)\n");
            }
          }
        } else {
          printf("COACHZ nas: NAS 0x00e2 rat=0x%04x answered ok (sub=%u NR5G already off, cur=0x%04x)\n",
                 (unsigned)rat_mask, nsub, (unsigned)bb_nas[nsub].cur_mode_pref);
        }
      } else if (rat_mask == 0u || (rat_mask & CBD_NAS_MODE_NR5G)) {
        if (bb_s->lte_reselect_active) {
          const uint16_t restore = bb_s->lte_reselect_saved_pref ? bb_s->lte_reselect_saved_pref : CBD_NAS_MODE_DEFAULT;
          const uint8_t rpool = bb_s->lte_reselect_pool;
          bb_s->lte_reselect_active = 0u;
          bb_s->lte_reselect_in_call = 0u;
          bb_nas_send_mode_pref(rpool, restore, "NAS 0x00e2 cleared, restoring NR5G");
        } else {
          printf("COACHZ nas: NAS 0x00e2 rat=0x%04x answered ok\n", (unsigned)rat_mask);
        }
      }
      return;
    }
    if (nas_msg == 0x00a1u && bb_s->lte_reselect_active) {
      uint32_t cs_len = 0, ct_len = 0;
      const uint8_t *cs = cbd_find(sdu, r.len, 0x01u, &cs_len);
      const uint8_t *ct = cbd_find(sdu, r.len, 0x10u, &ct_len);
      const bool is_voice = (!ct || ct_len < 1u || (ct[0] & 0x01u) != 0u);
      if (cs && cs_len >= 4u && is_voice) {
        const uint32_t st = cbd_rd32(cs);
        if (st == 0u || st == 2u) {
          bb_s->lte_reselect_in_call = 1u;
        } else if (st == 1u) {
          bb_s->lte_reselect_in_call = 0u;
          bb_s->lte_reselect_restore_at = bb_now_ms() + 15000u;
        }
        printf("COACHZ nas: LTE fallback observed NAS 0x00a1 state=%u -> in_call=%u\n",
               st, (unsigned)bb_s->lte_reselect_in_call);
      }
    }
  }
  if (r.service == CBD_SVC_DSD && cbd_sdu_ok(sdu, r.len) && sdu[0] == CBQ_QMI_REQUEST && cbd_rd16(sdu + 3) == 0x0034u) {
    uint32_t blen = 0;
    const uint8_t *bv = cbd_find(sdu, r.len, 0x01u, &blen);
    const uint32_t dslot = r.local_port - CBQ_PORT_BASE;
    if (bv && blen >= 4u && dslot < CBQ_MAX_CLIENTS) {
      const uint32_t bsub = cbd_rd32(bv);
      bb_dsd_sub[dslot] = (bsub == 2u) ? 1u : 0u;
    }
  }
  uint32_t nas_sub = 0u;
  if (r.service == CBN_SVC_NAS) {
    const uint32_t nslot = r.local_port - CBQ_PORT_BASE;
    if (nslot < CBQ_MAX_CLIENTS && bb_nasmux.client[nslot].active && bb_nasmux.client[nslot].pool == CBN_POOL_SUB1)
      nas_sub = 1u;
  }
  const struct cbd_nas_fix nf = cbd_nas_sys_sel_fix(&bb_nas[nas_sub], r.service, sdu, r.len, bb_fix, sizeof bb_fix);
  if (bb_s->lte_reselect_active && r.service == CBN_SVC_NAS && cbd_sdu_ok(sdu, r.len) &&
      sdu[0] == CBQ_QMI_REQUEST && cbd_rd16(sdu + 3) == CBD_NAS_SET_SYS_SEL_PREF) {
    uint32_t mp_len = 0;
    if (nf.has_apple_rat || cbd_find(sdu, r.len, 0x11u, &mp_len)) {
      bb_s->lte_reselect_active = 0u;
      bb_s->lte_reselect_in_call = 0u;
      printf("COACHZ nas: host NAS 0x0033 cancelled pending LTE fallback restore\n");
    }
  }
  const uint8_t *nas_payload = sdu;
  uint32_t nas_len = r.len;
  if (nf.len) {
    printf("COACHZ baseband: NAS 0x33 translated (sub=%u): apple(nr=%d lte=%d 3g=%d 2g=%d) -> mode_pref 0x%04x (base 0x%04x) nr_dis=%u(%u)\n",
           nas_sub, (int)bb_nas[nas_sub].nr, (int)bb_nas[nas_sub].lte, (int)bb_nas[nas_sub].umts, (int)bb_nas[nas_sub].gsm,
           (unsigned)nf.mode_pref, (unsigned)bb_nas[nas_sub].base_mode_pref,
           (unsigned)nf.has_nr_disable, (unsigned)nf.nr_disable_val);
    nas_payload = bb_fix;
    nas_len = nf.len;
  }
  if (r.service == CBN_SVC_NAS && r.channel < CBQ_CHANNELS) {
    uint32_t mux_port = 0;
    const uint32_t mlen = cbn_to_modem(&bb_nasmux, r.local_port - CBQ_PORT_BASE, r.channel, r.cid,
                                       nas_payload, nas_len, bb_now_ms(), bb_nas_out, sizeof bb_nas_out, &mux_port);
    if (mlen) bb_queue_tx(mux_port, r.node, r.port, bb_nas_out, mlen);
    else bb_qmux.dropped++;
    return;
  }
  if (nf.len) {
    bb_queue_tx(r.local_port, r.node, r.port, bb_fix, nf.len);
    return;
  }
  const struct cbd_fix f = cbd_endpoint_fix(r.service, sdu, r.len, bb_fix, sizeof bb_fix);
  if (!f.len) {
    bb_queue_tx(r.local_port, r.node, r.port, sdu, r.len);
    return;
  }
  if (bb_endpoint_fixes++ < 8)
    printf("COACHZ baseband: data port: service %u message 0x%x endpoint %u/%u %s %u/%u\n", r.service, (uint32_t)(sdu[3] | sdu[4] << 8),
           f.before_type, f.before_interface, f.inserted ? "added as" : "now", CBD_EP_EMBEDDED, CBD_EP_INTERFACE);
  bb_queue_tx(r.local_port, r.node, r.port, bb_fix, f.len);
}

// eSIM control runs on the same QRTR owner as the other QMI traffic (bb_lock held).
// Only explicit VINYL commands may switch slots or send an APDU. Idle discovery reads slot status.
static uint8_t bb_iccid[2][CBD_ICCID_BYTES], bb_imsi[2][CBD_IMSI_BYTES], bb_iccid_known[2], bb_imsi_known[2];
static uint8_t bb_act_known, bb_act_channel, bb_act_cid;
static void bb_activation_indicate(void);

static void bb_esim_step(void)
{
  if (!bb_esim_in || !bb_esim_resp) return;
  const struct cbq_server *server = cbq_server_find(&bb_qmux, CBE_SVC_UIM);
  if (!server) return;
  if (bb_esim_slot < 0) bb_esim_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBE_SVC_UIM);
  if (bb_esim_slot < 0) return;
  const uint32_t now = bb_now_ms();
  while (!bb_esim.freeze && !bb_esim.route_failed && (bb_esim.slots.known || (bb_esim.step == CBE_S_IDLE && bb_esim.txn)) &&
         bb_uim_count && bb_tx_count < BB_TX) {
    bb_tx &held = bb_uim_held[bb_uim_head];
    const uint32_t index = held.local_port - CBQ_PORT_BASE;
    if (index < CBQ_MAX_CLIENTS && bb_qmux.client[index].used && bb_qmux.client[index].service == CBE_SVC_UIM &&
        bb_qmux.client[index].cid == bb_uim_cid[bb_uim_head]) {
      bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = held;
    } else IOFreeData(held.data, held.len);
    bb_uim_head = (bb_uim_head + 1) % BB_TX; bb_uim_count--;
  }
  for (uint32_t i = 0; i < CBE_JOBS; i++) {
    struct cbe_job *j = &bb_esim.job[i];
    if (j->state && cbq_client_find(&bb_qmux, j->channel, CBE_SVC_VINYL, j->cid) < 0) {
      if ((int)i == bb_esim.active) cbe_finish(&bb_esim, 1, CBE_R_INACTIVE, 0, now);
      else j->state = CBE_J_FREE;
    }
  }
  if (bb_esim.session && bb_esim.active < 0 &&
      cbq_client_find(&bb_qmux, bb_esim.session_channel, CBE_SVC_VINYL, bb_esim.session_cid) < 0)
    cbe_session_release(&bb_esim, now, 2);
  cbe_tick(&bb_esim, now);
  if (bb_esim.req_len) {
    const uint32_t queued = bb_tx_count;
    bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_esim_slot, server->node, server->port, bb_esim.req, bb_esim.req_len);
    if (bb_tx_count != queued) bb_esim.req_len = 0;
  }
  for (uint32_t i = 0; i < 4 && bb_esim.done_pending; i++) {
    const struct cbe_job *done = &bb_esim.done;
    if (cbq_client_find(&bb_qmux, done->channel, CBE_SVC_VINYL, done->cid) < 0) {
      if (bb_esim.step == CBE_S_IDLE) bb_esim.done_pending = 0;
      break;
    }
    const uint32_t channel = done->channel ? CBH_QMUX2 : CBH_QMUX1;
    if (bb_ch[channel].count == BB_QUEUE) break;
    const uint32_t chunk = bb_esim.done_chunk, pending = bb_esim.done_pending, queued = bb_ch[channel].count;
    uint8_t qmux = 0;
    const uint32_t n = cbe_output(&bb_esim, &qmux, bb_out, sizeof bb_out);
    if (!n) break;
    bb_push(channel, bb_out, n);
    if (bb_ch[channel].count == queued) { bb_esim.done_chunk = chunk; bb_esim.done_pending = (uint8_t)pending; break; }
  }
  struct cbe_event event;
  while (cbe_take_event(&bb_esim, &event)) {
    printf("COACHZ baseband: esim event %u a%u b%u c%u d%u e%u\n", event.kind, event.a, event.b, event.c, event.d, event.e);
    if (event.kind == CBE_EV_SLOTS) {
      printf("COACHZ baseband: UIM slot_status n=%u s1(pres=%u act=%u log=%u) s2(pres=%u act=%u log=%u)\n",
             bb_esim.slots.count,
             bb_esim.slots.present[0], bb_esim.slots.is_active[0], bb_esim.slots.logical_of[0],
             bb_esim.slots.present[1], bb_esim.slots.is_active[1], bb_esim.slots.logical_of[1]);
    }
  }
}

// The activation indication (coachz_bb_data.h) to the BSP client that registered, with slot 1 & slot 2 ICCID/IMSI once read.
static void bb_activation_indicate(void)
{
  if (!bb_act_known) return;
  uint8_t tlvs[CBD_ACTIVATION_SIM_TLVS];
  const uint32_t t = cbd_activation_state(tlvs, sizeof tlvs,
      bb_iccid_known[0] ? bb_iccid[0] : nullptr, bb_imsi_known[0] ? bb_imsi[0] : nullptr,
      bb_iccid_known[1] ? bb_iccid[1] : nullptr, bb_imsi_known[1] ? bb_imsi[1] : nullptr);
  const uint32_t n = cbq_private_indication(CBD_BSP_ACTIVATION_REGISTER, CBD_SVC_BSP, bb_act_cid, tlvs, t, bb_out, sizeof bb_out);
  if (n) bb_push(bb_act_channel, bb_out, n);
}

// CommCenter's own EF_ICCID and EF_IMSI reads: the request's client, transaction, slot and file. Never logs card values.
struct bb_sim_read { uint8_t used, channel, cid, slot, sess; uint16_t txn, file; };
static bb_sim_read bb_sim_reads[16];
static uint32_t bb_sim_next;
static void bb_sim_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_UIM) return;
  const uint32_t file = cbd_uim_read_file(sdu, r.len);
  if (file != CBD_EF_ICCID && file != CBD_EF_IMSI) return;
  uint8_t sess = 0;
  const uint8_t slot = cbd_uim_read_slot(sdu, r.len, &sess);
  static uint32_t uim_req_log = 0;
  if (uim_req_log++ < 12u) {
    printf("COACHZ baseband: UIM 0x0020 req file=0x%04x cid=%u sess=%u -> slot=%u\n",
           file, (unsigned)r.cid, (unsigned)sess, (unsigned)(slot + 1u));
  }
  bb_sim_reads[bb_sim_next++ % 16u] = { 1, r.channel, r.cid, slot, sess, cbd_rd16(sdu + 1), (uint16_t)file };
}
static void bb_sim_answer(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service != CBD_SVC_UIM || n < 7u || sdu[0] != 2u || cbd_rd16(sdu + 3) != CBD_UIM_READ_TRANSPARENT) return;
  for (auto &q : bb_sim_reads) {
    if (!q.used || q.channel != r.channel || q.cid != r.cid || q.txn != cbd_rd16(sdu + 1)) continue;
    q.used = 0;
    uint8_t ef[16], value[CBD_ICCID_BYTES];
    const uint32_t len = cbd_uim_read_content(sdu, n, ef, sizeof ef);
    const bool iccid = q.file == CBD_EF_ICCID;
    if (iccid ? !cbd_iccid_from_ef(ef, len, value) : !cbd_imsi_from_ef(ef, len, value)) return;
    const uint8_t s = q.slot < 2u ? q.slot : 0u;
    uint8_t *have = iccid ? bb_iccid[s] : bb_imsi[s];
    uint8_t *known = iccid ? &bb_iccid_known[s] : &bb_imsi_known[s];
    const uint32_t size = iccid ? CBD_ICCID_BYTES : CBD_IMSI_BYTES;
    if (*known && !memcmp(value, have, size)) return;
    memcpy(have, value, size); *known = 1;
    printf("COACHZ baseband: slot %u %s read from the card (sess=%u), activation indication %s\n",
           (unsigned)(s + 1u), iccid ? "ICCID" : "IMSI", (unsigned)q.sess,
           bb_act_known ? "sent again with it" : "waits for registration");
    bb_activation_indicate();
    return;
  }
}

// Zero-PII diagnostic summary of QMI_UIM 0x002f (GetCardStatus resp) and 0x0032 (CardStatusChange ind) TLV 0x10.
static void bb_uim_diag_rx(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service != CBD_SVC_UIM || !cbd_sdu_ok(sdu, n)) return;
  const uint32_t msg = cbd_rd16(sdu + 3);
  if (!((sdu[0] == CBQ_QMI_RESPONSE && msg == CBE_UIM_GET_CARD_STATUS && !cbd_error(sdu, n)) ||
        (sdu[0] == CBQ_QMI_INDICATION && msg == CBE_UIM_CARD_STATUS_CHANGE))) return;
  uint32_t len = 0;
  const uint8_t *cs = cbd_find(sdu, n, 0x10, &len);
  if (!cs || len < 9u) return;
  const uint16_t gw_pri = cbd_rd16(cs + 0);
  const uint16_t gw_sec = cbd_rd16(cs + 4);
  const uint8_t cards = cs[8];
  uint8_t st[2] = { 0xffu, 0xffu }, err[2] = { 0xffu, 0xffu }, apps[2] = { 0u, 0u };
  uint32_t at = 9u;
  for (uint32_t c = 0; c < cards && at + 6u <= len; c++) {
    const uint8_t c_st = cs[at], c_err = cs[at + 4], c_apps = cs[at + 5];
    if (c < 2u) { st[c] = c_st; err[c] = c_err; apps[c] = c_apps; }
    at += 6u;
    for (uint32_t a = 0; a < c_apps; a++) {
      if (at + 7u > len) { at = len; break; }
      const uint8_t aid_len = cs[at + 6];
      if (at + 14u + aid_len > len) { at = len; break; }
      at += 14u + aid_len;
    }
  }
  static uint64_t last_sig = ~0ULL;
  static uint32_t log_cnt = 0;
  const uint64_t sig = ((uint64_t)gw_pri) | ((uint64_t)gw_sec << 16) | ((uint64_t)cards << 32) |
      ((uint64_t)st[0] << 40) | ((uint64_t)err[0] << 44) | ((uint64_t)st[1] << 48) | ((uint64_t)err[1] << 52) |
      ((uint64_t)(apps[0] & 0xfu) << 56) | ((uint64_t)(apps[1] & 0xfu) << 60);
  if (sig != last_sig || log_cnt < 2u) {
    last_sig = sig;
    log_cnt++;
    printf("COACHZ baseband: UIM 0x%04x gw_pri=0x%04x gw_sec=0x%04x cards=%u c0(st=%u err=%u apps=%u) c1(st=%u err=%u apps=%u)\n",
           msg, gw_pri, gw_sec, cards, st[0], err[0], apps[0], st[1], err[1], apps[1]);
  }
}

static uint32_t bb_sub_for_client(uint8_t channel, uint32_t service, uint8_t cid)
{
  const int idx = cbq_client_find(&bb_qmux, channel, service, cid);
  if (idx < 0 || (uint32_t)idx >= CBQ_MAX_CLIENTS) return 0u;
  if (service == CBN_SVC_NAS) {
    return (bb_nasmux.client[idx].active && bb_nasmux.client[idx].pool == CBN_POOL_SUB1) ? 1u : 0u;
  }
  if (service == CBD_SVC_DSD) {
    return bb_dsd_sub[idx] ? 1u : 0u;
  }
  return 0u;
}

static void bb_dsd_emit_clear(uint32_t sub)
{
  struct cbd_dsd_ui &du = bb_dsd_ui[sub & 1u];
  if (!du.known || !du.last_ui_5g) return;
  if (cbq_client_find(&bb_qmux, du.channel, CBD_SVC_DSD, du.cid) < 0) {
    du.known = 0;
    return;
  }
  uint8_t tlvs[32];
  const uint32_t t = cbd_dsd_ui_tlv_clear(du.last_tech, du.last_rat, du.last_so_lo, du.last_so_hi, tlvs, sizeof tlvs);
  const uint32_t m = cbq_private_indication(CBD_DSD_UI_INFO_IND, CBD_SVC_DSD, du.cid, tlvs, t, bb_out, sizeof bb_out);
  if (m) bb_push(du.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, m);
  du.last_ui_5g = 0;
  printf("COACHZ baseband: DSD 0x6a cleared stale 5G ui_mask (sub=%u rat=%u, 5G disabled)\n", sub & 1u, du.last_rat);
}

static void bb_nas_dsd_after_rx(const struct cbq_result &r, const uint8_t *sdu, uint32_t n)
{
  if (r.service == CBD_SVC_NAS) {
    const uint32_t sub = bb_sub_for_client(r.channel, CBD_SVC_NAS, r.cid);
    if (cbd_nas_pref_observe(&bb_nas[sub], r.service, sdu, n)) {
      if (bb_nas[sub].nr == 0 && (bb_nas[sub].cur_mode_pref & CBD_NAS_MODE_NR5G) == 0u &&
          bb_dsd_ui[sub].known && bb_dsd_ui[sub].last_ui_5g && bb_dsd_ui[sub].last_rat != CBD_DSD_RAT_5G) {
        bb_dsd_emit_clear(sub);
      }
    }
    return;
  }
  if (r.service == CBD_SVC_DSD && cbd_sdu_ok(sdu, n) && sdu[0] == 4u && cbd_rd16(sdu + 3) == CBD_DSD_SYSTEM_STATUS_IND) {
    uint32_t len = 0;
    const uint8_t *v = cbd_find(sdu, n, 0x10, &len);
    if (v && len >= 17u && v[0] >= 1u) {
      const uint32_t sub = bb_sub_for_client(r.channel, CBD_SVC_DSD, r.cid);
      struct cbd_dsd_ui &du = bb_dsd_ui[sub];
      du.known = 1;
      du.channel = r.channel;
      du.cid = r.cid;
      du.last_tech = cbd_rd32(v + 1);
      du.last_rat = cbd_rd32(v + 5);
      du.last_so_lo = cbd_rd32(v + 9);
      du.last_so_hi = cbd_rd32(v + 13);
      if (bb_nas[sub].nr == 0 && du.last_rat != CBD_DSD_RAT_5G && (du.last_so_hi & 0x0000ff00u) == 0u && du.last_ui_5g) {
        bb_dsd_emit_clear(sub);
      }
    }
  }
}

// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)
{
  const uint32_t message = (uint32_t)(sdu[3] | sdu[4] << 8);
  if (r.service == CBE_SVC_VINYL) {
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push(channel, bb_out, n);
    return 1;
  }
  // Carrier bundle files (coachz_bb_data.h): accepted and dropped, each segment acknowledged with the next segment number.
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SEND_FILE) {
    struct cbd_file_segment f;
    if (!cbd_bsp_file_segment(sdu, r.len, &f)) return 0;
    uint8_t tlvs[8];
    const uint32_t t = cbd_bsp_file_answer(&f, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    if (f.segment + 1u == f.count) {
      // The file is complete: report it received as an Apple modem does (FileTransferStatus), or CommCenter times out after 22 s.
      uint8_t done[12];
      const uint32_t d = cbd_bsp_file_done(&f, done, sizeof done);
      const uint32_t m = cbq_private_indication(CBD_BSP_FILE_TRANSFER_STATUS, r.service, r.cid, done, d, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
      printf("COACHZ baseband: carrier file type %u sub %u taken (%u segments, last %u bytes), dropped, transfer status sent\n", f.type, f.subscription, f.count, f.bytes);
    }
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_CHIP_INFO) {
    uint8_t tlvs[12];
    const uint32_t t = cbd_bsp_chip_info(CBS_CHIP_ID, CBS_SERIAL, tlvs, sizeof tlvs);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_SET_CONFIG) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    printf("COACHZ baseband: baseband config (SetConfig) taken\n");
    return 1;
  }
  if (r.service == CBD_SVC_BSP && message == CBD_BSP_ACTIVATION_REGISTER) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, 0, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    bb_act_known = 1; bb_act_channel = (uint8_t)channel; bb_act_cid = r.cid;
    bb_activation_indicate();
    if (bb_activations++ < 6)
      printf("COACHZ baseband: activation register answered, dsds=1 5g=1 card_prov=3, s1(iccid=%u imsi=%u) s2(iccid=%u imsi=%u)\n",
             bb_iccid_known[0], bb_imsi_known[0], bb_iccid_known[1], bb_imsi_known[1]);
    return 1;
  }
  if (r.service == CBD_SVC_MFSE && message == CBD_MFSE_REGISTER_SYNC_IND) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBD_SVC_MFSE && message == CBD_MFSE_SYNC) {
    /* Return QMI error != 0 (0x47 QMI_ERR_NO_EFFECT) + TLV 0x11 = u32(0x1f) so QMIRFSCommandDriver
     * takes its "Nothing to sync" path (dirty=0, status=1) and cancels the 9s RFS sync watchdog. */
    uint8_t tlvs[8];
    const uint32_t t = cbd_tlv_u32(tlvs, sizeof tlvs, 0x11, 0x1fu);
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0x47u, tlvs, t, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    printf("COACHZ baseband: MFSE sync answered (nothing to sync)\n");
    return 1;
  }
  if (r.service == CBQ_SVC_PDS) {
    bb_gps.pds_req_rx++;
    bb_gps.pds_client_valid = 1u;
    bb_gps.pds_channel = (channel == CBH_QMUX2) ? 1u : 0u;
    bb_gps.pds_cid = r.cid;

    auto send_loc_req = [&](const uint8_t *req, uint32_t req_len) {
      if (!req_len) return;
      const struct cbq_server *srv = cbq_server_find(&bb_qmux, CBG_SVC_LOC);
      if (!srv) return;
      if (bb_gps_slot < 0) bb_gps_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBG_SVC_LOC);
      if (bb_gps_slot < 0) return;
      bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_gps_slot, srv->node, srv->port, req, req_len);
    };
    auto emit_service_state_ind = [&]() {
      uint8_t st[5];
      uint8_t val[2] = { bb_gps.service_enabled, bb_gps.tracking };
      const uint32_t tl = cbg_put_tlv(st, sizeof st, 0x01u, val, 2u);
      const uint32_t m = cbq_private_indication(CBG_PDS_SERVICE_STATE_IND, CBG_SVC_PDS, r.cid, st, tl, bb_out, sizeof bb_out);
      if (m) { bb_push(channel, bb_out, m); bb_gps.pds_ind_tx++; }
    };
    auto start_loc = [&]() {
      bb_gps.want_tracking = 1u;
      bb_gps.tracking = 1u;
      if (bb_gps.loc_registered && !bb_gps.loc_started) {
        uint8_t lreq[96];
        send_loc_req(lreq, cbg_build_loc_start(&bb_gps, lreq, sizeof lreq));
        bb_gps.loc_started = 1u;
        printf("COACHZ gps: QMI_LOC start (interval=%u ms)\n", bb_gps.interval_ms);
      }
    };
    auto stop_loc = [&]() {
      bb_gps.want_tracking = 0u;
      if (bb_gps.loc_started) {
        uint8_t lreq[32];
        send_loc_req(lreq, cbg_build_loc_stop(&bb_gps, lreq, sizeof lreq));
        bb_gps.loc_started = 0u;
      }
      bb_gps.tracking = 0u;
      printf("COACHZ gps: QMI_LOC stop\n");
    };

    bool seen = false;
    for (uint32_t i = 0; i < bb_gps.seen_count; i++) if (bb_gps.seen_msgs[i] == message) { seen = true; break; }
    if (!seen) {
      if (bb_gps.seen_count < 32u) bb_gps.seen_msgs[bb_gps.seen_count++] = (uint16_t)message;
      printf("COACHZ gps: PDS req msg=0x%04x len=%u cid=%u\n", message, r.len, r.cid);
    }

    if (message == CBG_PDS_GET_SERVICE_STATE) {
      uint8_t tlvs[8];
      uint8_t val[2] = { bb_gps.service_enabled, bb_gps.tracking };
      const uint32_t t = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, val, 2u);
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    if (message == CBG_PDS_SET_SERVICE_STATE) {
      uint32_t vlen = 0;
      const uint8_t *v = cbg_find_tlv(sdu, r.len, 0x01u, &vlen);
      const uint8_t prev = bb_gps.service_enabled;
      if (v && vlen >= 1u) bb_gps.service_enabled = v[0] ? 1u : 0u;
      if (bb_gps.service_enabled != prev)
        printf("COACHZ gps: PDS setServiceState %u -> %u\n", prev, bb_gps.service_enabled);
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      if (!bb_gps.service_enabled && bb_gps.loc_started) stop_loc();
      emit_service_state_ind();
      return 1;
    }
    if (message == CBG_PDS_GET_DEFAULT_TRACKING) {
      uint8_t tlvs[16], cfg[10];
      cfg[0] = bb_gps.op_mode;
      cfg[1] = 255u;
      cbg_wr32(cfg + 2, bb_gps.interval_ms / 1000u ? bb_gps.interval_ms / 1000u : 1u);
      cbg_wr32(cfg + 6, bb_gps.accuracy_m);
      const uint32_t t = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, cfg, 10u);
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    if (message == CBG_PDS_SET_DEFAULT_TRACKING) {
      uint32_t vlen = 0;
      const uint8_t *v = cbg_find_tlv(sdu, r.len, 0x01u, &vlen);
      if (v && vlen >= 10u) {
        bb_gps.op_mode = v[0];
        const uint32_t iv_off = (vlen >= 12u) ? 4u : 2u;
        const uint32_t ac_off = (vlen >= 12u) ? 8u : 6u;
        uint32_t iv_s = cbg_rd32(v + iv_off);
        bb_gps.interval_ms = (iv_s && iv_s <= 60u) ? (iv_s * 1000u) : 1000u;
        bb_gps.accuracy_m = cbg_rd32(v + ac_off);
        printf("COACHZ gps: PDS setDefaultTracking mode=%u iv=%ums acc=%um vlen=%u\n",
               bb_gps.op_mode, bb_gps.interval_ms, bb_gps.accuracy_m, vlen);
      }
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    if (message == CBG_PDS_START_TRACKING_SESSION) {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      start_loc();
      emit_service_state_ind();
      return 1;
    }
    if (message == CBG_PDS_END_TRACKING_SESSION || message == CBG_PDS_CANCEL_ONGOING_SESSION) {
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      stop_loc();
      emit_service_state_ind();
      return 1;
    }
    if (message == CBG_PDS_GET_AUTO_TRACKING_STATE) {
      uint8_t tlvs[8];
      uint8_t val[1] = { bb_gps.tracking };
      const uint32_t t = cbg_put_tlv(tlvs, sizeof tlvs, 0x01u, val, 1u);
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, tlvs, t, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    if (message == CBG_PDS_SET_AUTO_TRACKING_STATE) {
      uint32_t vlen = 0;
      const uint8_t *v = cbg_find_tlv(sdu, r.len, 0x01u, &vlen);
      const uint8_t want = (v && vlen >= 1u) ? (v[0] ? 1u : 0u) : 0u;
      printf("COACHZ gps: PDS setAutoTracking=%u (en=%u track=%u loc=%u)\n",
             want, bb_gps.service_enabled, bb_gps.tracking, bb_gps.loc_started);
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      if (want) {
        bb_gps.service_enabled = 1u;
        start_loc();
      } else {
        stop_loc();
      }
      emit_service_state_ind();
      return 1;
    }
    if (message == CBG_PDS_INJECT_ABS_TIME_REF) {
      uint32_t vlen = 0;
      const uint8_t *v = cbg_find_tlv(sdu, r.len, 0x01u, &vlen);
      if (v && vlen >= 12u) {
        uint8_t lreq[48];
        send_loc_req(lreq, cbg_build_loc_inject_utc(&bb_gps, cbg_rd64(v), cbg_rd32(v + 8), lreq, sizeof lreq));
      }
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == CBQ_SVC_AUDIO && message == CBQ_AUDIO_NOTIFY_IP_VERSION) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    static uint32_t audio_ipver_cnt;
    if (audio_ipver_cnt++ < 16u) {
      printf("COACHZ baseband: AUDIO (0xe1) NotifyIpVersion (0x0038) answered ok (#%u)\n", audio_ipver_cnt);
    }
    return 1;
  }
  if (r.service == CBQ_SVC_MS) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    if (message == 0x003fu) {
      /* ServiceInitializeIndication (msgId=0x003f): TLV 0x02 result OK + TLV 0x01 u32 status=0. */
      uint8_t tlvs[16];
      uint32_t t = 0;
      tlvs[t++] = 0x02u; tlvs[t++] = 4u; tlvs[t++] = 0u;
      tlvs[t++] = 0u; tlvs[t++] = 0u; tlvs[t++] = 0u; tlvs[t++] = 0u;
      t += cbd_tlv_u32(tlvs + t, sizeof tlvs - t, 0x01u, 0u);
      const uint32_t m = cbq_private_indication(0x003fu, r.service, r.cid, tlvs, t, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
    }
    static uint32_t ms_seen[16], ms_seen_n;
    bool seen = false;
    for (uint32_t i = 0; i < ms_seen_n; i++) if (ms_seen[i] == message) { seen = true; break; }
    if (!seen) {
      if (ms_seen_n < 16) ms_seen[ms_seen_n++] = message;
      printf("COACHZ baseband: MS (0x52) msg 0x%x answered ok%s\n", message, message == 0x003fu ? " + init ind" : "");
    }
    return 1;
  }
  return 0;
}

// One write from ABM on a channel, after its bytes were copied in.
static void bb_host_write(uint32_t channel, const uint8_t *data, uint32_t len)
{
  bb_channel *c = &bb_ch[channel];
  c->frames_in++;
  c->bytes_in += len;
  if (channel == CBH_SAHARA) {
    const enum cbs_state before = bb_sahara.state;
    for (uint32_t at = 0; at < len && bb_sahara.state != CBS_FAILED;) {
      struct cbs_out o;
      const uint32_t used = cbs_receive(&bb_sahara, data + at, len - at, &o);
      for (uint32_t i = 0; i < o.count; i++) bb_push(CBH_SAHARA, o.data[i], o.len[i]);
      if (!used) break;
      at += used;
    }
    if (bb_sahara.state != before && bb_sahara.state == CBS_COMMAND)
      printf("COACHZ baseband: sahara command mode\n");
    if (bb_sahara.state != before && (bb_sahara.state == CBS_FINISHED || bb_sahara.state == CBS_FAILED || bb_sahara.state == CBS_WAIT_DONE))
      printf("COACHZ baseband: sahara %s, image %u of %u (id 0x%x), host mode %u status %u, last command %u, %u requests, %llu bytes\n",
             bb_sahara.state == CBS_FINISHED ? "finished" : bb_sahara.state == CBS_FAILED ? "failed" : "image read",
             bb_sahara.image_index + 1, bb_sahara.image_count, bb_sahara.images[bb_sahara.image_index], bb_sahara.host_mode,
             bb_sahara.host_status, bb_sahara.last_command, bb_sahara.requests, bb_sahara.bytes);
    return;
  }
  if (channel != CBH_QMUX1 && channel != CBH_QMUX2) return;   // counted above, nothing behind it yet
  const uint32_t qmux = channel == CBH_QMUX1 ? 0 : 1;
  bb_trace_frame("host", qmux + 1u, data, len);
  const struct cbq_result r = cbq_from_host(&bb_qmux, qmux, data, len, bb_out, sizeof bb_out);
  switch (r.kind) {
  case CBQ_TO_HOST:
    bb_push(channel, bb_out, r.len);
    cbn_sync_freed(&bb_nasmux, &bb_qmux);
    if (!data[4] && cbq_rd16(data + CBQ_HDR + 2) == CBQ_CTL_SYNC) {
      if (bb_act_known && bb_act_channel == channel) bb_act_known = 0;
      for (auto &q : bb_sim_reads) if (q.used && q.channel == qmux) q.used = 0;
      for (uint32_t si = 0; si < 2u; si++)
        if (bb_dsd_ui[si].known && bb_dsd_ui[si].channel == qmux) bzero(&bb_dsd_ui[si], sizeof bb_dsd_ui[si]);
      if (bb_gps.pds_client_valid && bb_gps.pds_channel == qmux) bb_gps.pds_client_valid = 0u;
    }
    // The first WDS client ABM takes: set the data port up as ModemManager does before its first bind.
    if (r.service == CBD_SVC_WDS && r.local_port && cbq_rd16(data + CBQ_HDR + 2) == CBQ_CTL_GET_CLIENT_ID) bb_data_start();
    if (bb_qmux.ctl_other != bb_ctl_logged) {
      bb_ctl_logged = bb_qmux.ctl_other;
      printf("COACHZ baseband: CTL message 0x%x accepted without action\n", (uint32_t)(data[CBQ_HDR + 2] | data[CBQ_HDR + 3] << 8));
    }
    break;
  case CBQ_TO_MODEM:
    // Apple's report configuration this modem's firmware does not know (coachz_bb_data.h): accepted here, not forwarded.
    if (cbd_vendor_reporting(r.service, data + CBQ_HDR, r.len)) {
      const uint32_t n = cbq_private_answer(data + CBQ_HDR, r.service, r.cid, 0, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      break;
    }
    // Stock SM8650 MPSS hijacks QMI_VOICE (0x09) DialCall (0x0020) normal voice calls (call_type=0) into
    // modem-side VoLTE (call_type=2 VOICE_IP), whose 0x002e status indications Apple CommCenter ignores
    // ("Ignoring the indication for Call Type Other"), trapping a zombie call in CurrentCalls and blocking
    // the switch to IMSCallCommandDriver. Reject normal CS DialCall immediately so CommCenter cleans up
    // cleanly and switches to AP-owned IMS as soon as SIP REGISTER completes (emergency call_type=9 passes).
    if (r.service == 0x09u && cbd_sdu_ok(data + CBQ_HDR, r.len) &&
        data[CBQ_HDR] == CBQ_QMI_REQUEST && cbd_rd16(data + CBQ_HDR + 3) == 0x0020u) {
      uint32_t ct_len = 0;
      const uint8_t *ct = cbd_find(data + CBQ_HDR, r.len, 0x10u, &ct_len);
      const uint8_t call_type = (ct && ct_len >= 1u) ? ct[0] : 0x00u;
      if (call_type == 0x00u || call_type == 0x02u) {
        const uint32_t n = cbq_private_answer(data + CBQ_HDR, r.service, r.cid, CBQ_ERR_NOT_SUPPORTED, nullptr, 0, bb_out, sizeof bb_out);
        if (n) bb_push(channel, bb_out, n);
        printf("COACHZ voice: rejected CS DialCall 0x0020 (call_type=%u cid=%u; use AP IMS)\n", call_type, r.cid);
        break;
      }
    }
    bb_to_modem(r, data + CBQ_HDR);
    break;
  case CBQ_PRIVATE: {
    const uint8_t *sdu = data + CBQ_HDR;
    if (bb_private_answer(channel, r, sdu)) break;
    bb_private_note(r.service, (uint32_t)(sdu[3] | sdu[4] << 8));
    const uint32_t n = cbq_private_unsupported(sdu, r.service, r.cid, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    break;
  }
  case CBQ_DROP:
    break;
  }
}

// ------------------------------------------------------------------ asynchronous completions
// IOUserClient::sendAsyncResult64 is a protected static; this never-instantiated subclass only forwards to it.
class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
};

static void bb_finish_read(bb_read *read, IOReturn result, const uint8_t *data, uint32_t len)
{
  io_user_reference_t args[1] = { 0 };
  if (data && read->memory) {
    const uint32_t n = len < read->len ? len : read->len;
    args[0] = read->memory->writeBytes(0, data, n);
    if (len > read->len) result = kIOReturnOverrun;
  }
  if (read->memory) {
    read->memory->complete();
    read->memory->release();
    read->memory = nullptr;
  }
  CoachzBasebandAsync::send(read->reference, result, args, 1);
}

static void bb_complete(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    bb_read read;
    bb_frame frame = { 0, nullptr };
    bool found = false;
    IOLockLock(bb_lock);
    for (uint32_t c = 0; c < CBH_PUBLISHED && !found; c++) {
      bb_channel *ch = &bb_ch[c];
      if (!ch->reads_waiting || !ch->count) continue;
      read = ch->reads[0];
      memmove(&ch->reads[0], &ch->reads[1], (--ch->reads_waiting) * sizeof ch->reads[0]);
      frame = bb_pop(c);
      found = true;
    }
    IOLockUnlock(bb_lock);
    if (!found) return;
    bb_finish_read(&read, kIOReturnSuccess, frame.data, frame.len);
    IOFreeData(frame.data, frame.len);
  }
}

// Every read a client has waiting ends with `result` (close, abort).
static void bb_abort_reads(uint32_t channel, void *owner, IOReturn result)
{
  bb_read ended[BB_READS];
  uint32_t n = 0;
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[channel];
  for (uint32_t i = 0; i < ch->reads_waiting;) {
    if (!owner || ch->reads[i].owner == owner) {
      ended[n++] = ch->reads[i];
      memmove(&ch->reads[i], &ch->reads[i + 1], (--ch->reads_waiting - i) * sizeof ch->reads[0]);
    } else {
      i++;
    }
  }
  IOLockWakeup(bb_lock, ch, false);
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) bb_finish_read(&ended[i], result, nullptr, 0);
}

// ------------------------------------------------------------------ user memory
static uint8_t *bb_copy_in(task_t task, mach_vm_address_t address, uint32_t len)
{
  if (!len || len > BB_FRAME_MAX) return nullptr;
  IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(address, len, kIODirectionOut, task);
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(len));
  bool ok = memory && copy && memory->prepare() == kIOReturnSuccess;
  if (ok) {
    ok = memory->readBytes(0, copy, len) == len;
    memory->complete();
  }
  OSSafeReleaseNULL(memory);
  if (!ok && copy) {
    IOFreeData(copy, len);
    copy = nullptr;
  }
  return copy;
}

static bool bb_async(IOExternalMethodArguments *args) { return args->asyncWakePort != MACH_PORT_NULL && args->asyncReference; }

static void bb_reply(IOExternalMethodArguments *args, IOReturn result, uint32_t count, uint64_t a = 0, uint64_t b = 0)
{
  io_user_reference_t values[2] = { a, b };
  OSAsyncReference64 reference;
  memset(reference, 0, sizeof reference);
  memcpy(reference, args->asyncReference, sizeof(io_user_reference_t) *
         (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
  CoachzBasebandAsync::send(reference, result, values, count);
}

// ------------------------------------------------------------------ AppleBasebandPCIInterface
class AppleBasebandPCIUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIUserClient)
  task_t fTask;
  uint32_t fChannel;
public:
  bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override
  {
    fTask = task;
    return IOUserClient::initWithTask(task, security, type, properties);
  }
  void setChannel(uint32_t channel) { fChannel = channel; }
  IOReturn clientClose() override
  {
    closeChannel();
    terminate();
    return kIOReturnSuccess;
  }
  void closeChannel()
  {
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    IOLockLock(bb_lock);
    if (bb_ch[fChannel].owner == this) bb_ch[fChannel].owner = nullptr;
    IOLockUnlock(bb_lock);
  }
  IOReturn write(IOExternalMethodArguments *args);
  IOReturn read(IOExternalMethodArguments *args);
  IOReturn readRegister(IOExternalMethodArguments *args);
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndStructors(AppleBasebandPCIUserClient, IOUserClient)

IOReturn AppleBasebandPCIUserClient::write(IOExternalMethodArguments *args)
{
  uint8_t *copy = nullptr;
  uint32_t len = 0;
  if (bb_async(args)) {
    if (args->scalarInputCount < 2) return kIOReturnBadArgument;
    len = (uint32_t)args->scalarInput[1];
    copy = bb_copy_in(fTask, args->scalarInput[0], len);
  } else if (args->structureInputDescriptor) {
    IOMemoryDescriptor *memory = args->structureInputDescriptor;
    len = (uint32_t)memory->getLength();
    copy = len && len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    bool ok = copy && memory->prepare() == kIOReturnSuccess;
    if (ok) {
      ok = memory->readBytes(0, copy, len) == len;
      memory->complete();
    }
    if (!ok && copy) {
      IOFreeData(copy, len);
      copy = nullptr;
    }
  } else if (args->structureInput && args->structureInputSize) {
    len = args->structureInputSize;
    copy = len <= BB_FRAME_MAX ? static_cast<uint8_t *>(IOMallocData(len)) : nullptr;
    if (copy) memcpy(copy, args->structureInput, len);
  }
  if (!copy) return kIOReturnBadArgument;
  IOLockLock(bb_lock);
  bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  IOFreeData(copy, len);
  if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 1, len);
  return kIOReturnSuccess;
}

IOReturn AppleBasebandPCIUserClient::read(IOExternalMethodArguments *args)
{
  if (bb_async(args)) {
    if (args->scalarInputCount < 2 || !args->scalarInput[1]) return kIOReturnBadArgument;
    bb_read r;
    memset(&r, 0, sizeof r);
    memcpy(r.reference, args->asyncReference, sizeof(io_user_reference_t) *
           (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
    r.len = (uint32_t)args->scalarInput[1];
    r.owner = this;
    r.memory = IOMemoryDescriptor::withAddressRange(args->scalarInput[0], r.len, kIODirectionIn, fTask);
    if (!r.memory || r.memory->prepare() != kIOReturnSuccess) {
      OSSafeReleaseNULL(r.memory);
      return kIOReturnVMError;
    }
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool queued = ch->reads_waiting < BB_READS;
    if (queued) ch->reads[ch->reads_waiting++] = r;
    if (queued && ch->count && bb_complete_call) thread_call_enter(bb_complete_call);
    IOLockUnlock(bb_lock);
    if (!queued) {
      r.memory->complete();
      r.memory->release();
      return kIOReturnNoResources;
    }
    return kIOReturnSuccess;
  }
  // synchronous: the next frame, waiting up to BB_SYNC_READ_SECONDS
  uint64_t deadline = 0;
  clock_interval_to_deadline(BB_SYNC_READ_SECONDS, kSecondScale, &deadline);
  IOLockLock(bb_lock);
  bb_channel *ch = &bb_ch[fChannel];
  int waited = THREAD_AWAKENED;
  while (!ch->count && ch->owner == this && waited == THREAD_AWAKENED)
    waited = IOLockSleepDeadline(bb_lock, ch, deadline, THREAD_INTERRUPTIBLE);
  bb_frame frame = bb_pop(fChannel);
  IOLockUnlock(bb_lock);
  if (!frame.data) return waited == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
  IOReturn result = kIOReturnSuccess;
  if (args->structureOutputDescriptor) {
    IOMemoryDescriptor *memory = args->structureOutputDescriptor;
    const uint32_t room = (uint32_t)memory->getLength(), n = frame.len < room ? frame.len : room;
    if (memory->prepare() == kIOReturnSuccess) {
      memory->writeBytes(0, frame.data, n);
      memory->complete();
      args->structureOutputDescriptorSize = n;
    } else {
      result = kIOReturnVMError;
    }
    if (frame.len > room) result = kIOReturnOverrun;
  } else if (args->structureOutput) {
    const uint32_t n = frame.len < args->structureOutputSize ? frame.len : args->structureOutputSize;
    memcpy(args->structureOutput, frame.data, n);
    if (frame.len > args->structureOutputSize) result = kIOReturnOverrun;
    args->structureOutputSize = n;
  } else {
    result = kIOReturnBadArgument;
  }
  IOFreeData(frame.data, frame.len);
  return result;
}

// IOABPClass::readRegister: one scalar, the register, and a structure output of the size asked for.
IOReturn AppleBasebandPCIUserClient::readRegister(IOExternalMethodArguments *args)
{
  if (args->scalarInputCount < 1) return kIOReturnBadArgument;
  const uint32_t reg = (uint32_t)args->scalarInput[0];   // pbl
  static uint32_t seen;
  if (reg < 32 && !(__atomic_fetch_or(&seen, 1u << reg, __ATOMIC_RELAXED) & (1u << reg)))
    printf("COACHZ baseband: %s register %u read, %u bytes\n", cbh_published[fChannel], reg,
           args->structureOutputDescriptor ? (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize);
  if (args->structureOutput && args->structureOutputSize) {
    cbs_read_register(reg, static_cast<uint8_t *>(args->structureOutput), args->structureOutputSize);
    return kIOReturnSuccess;
  }
  if (IOMemoryDescriptor *memory = args->structureOutputDescriptor) {
    const uint32_t size = (uint32_t)memory->getLength();
    if (!size || size > BB_FRAME_MAX) return kIOReturnBadArgument;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(size));
    if (!data) return kIOReturnNoMemory;
    cbs_read_register(reg, data, size);
    IOReturn result = memory->prepare();
    if (result == kIOReturnSuccess) {
      memory->writeBytes(0, data, size);
      memory->complete();
      args->structureOutputDescriptorSize = size;
    }
    IOFreeData(data, size);
    return result;
  }
  return kIOReturnBadArgument;
}

// Selectors and shapes: coachz_bb_channels.h (libIOABP's IOConnectCall* sites).
IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    return free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
  }
  case 1:     // close
    closeChannel();
    return kIOReturnSuccess;
  case 2:
    return write(args);
  case 3:
    return read(args);
  case 4: {   // sendImage (BHI): the modem is already running; the image is accepted and dropped
    const uint64_t len = bb_async(args)
        ? (args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull)
        : (args->structureInputDescriptor ? (uint64_t)args->structureInputDescriptor->getLength()
                                          : (uint64_t)args->structureInputSize);
    printf("COACHZ baseband: %s sendImage %llu bytes dropped (async=%d)\n", cbh_published[fChannel], len, bb_async(args) ? 1 : 0);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) {
      bb_reply(args, kIOReturnSuccess, 2, len, 0);
    } else if (args->scalarOutput && args->scalarOutputCount >= 2) {
      args->scalarOutput[0] = len;
      args->scalarOutput[1] = 0;
      args->scalarOutputCount = 2;
    }
    return kIOReturnSuccess;
  }
  case 5:
    return readRegister(args);
  case 6:     // abort channel: pending reads end
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 7:     // start channel
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 11:    // register time event: none is ever sent
    return kIOReturnSuccess;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\n", cbh_published[fChannel], selector);
    return kIOReturnUnsupported;
  }
}

class AppleBasebandPCIInterface : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIInterface)
  uint32_t fChannel;
public:
  bool setup(uint32_t channel)
  {
    fChannel = channel;
    return setProperty(CBH_PROTOCOL_KEY, cbh_published[channel]);
  }
  // IOABPClass::start_nl puts ABPInterfaceProtocol straight in the IOServiceMatching dictionary. IOKit does not compare a key it does not know: the
  // family's matchPropertyTable does, and without it every client gets whichever channel comes first.
  bool matchPropertyTable(OSDictionary *table, SInt32 *score) override
  {
    return IOService::matchPropertyTable(table, score) && matchProtocol(table);
  }
  bool matchPropertyTable(OSDictionary *table) override
  {
    return IOService::matchPropertyTable(table) && matchProtocol(table);
  }
  bool matchProtocol(OSDictionary *table) const
  {
    OSString *wanted = OSDynamicCast(OSString, table->getObject(CBH_PROTOCOL_KEY));
    return !wanted || wanted->isEqualTo(cbh_published[fChannel]);
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) override
  {
    if (!out) return kIOReturnBadArgument;
    *out = nullptr;
    static uint32_t seen;
    if (!(__atomic_fetch_or(&seen, 1u << fChannel, __ATOMIC_RELAXED) & (1u << fChannel)))
      printf("COACHZ baseband: first user client on %s\n", cbh_published[fChannel]);
    AppleBasebandPCIUserClient *client = OSTypeAlloc(AppleBasebandPCIUserClient);
    if (!client) return kIOReturnNoMemory;
    client->setChannel(fChannel);
    if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
      client->release();
      return kIOReturnError;
    }
    if (!client->start(this)) {
      client->detach(this);
      client->release();
      return kIOReturnError;
    }
    *out = client;
    return kIOReturnSuccess;
  }
  IOReturn newUserClient(task_t task, void *security, UInt32 type, IOUserClient **out) override
  {
    return newUserClient(task, security, type, nullptr, out);
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIInterface, IOService)

// ------------------------------------------------------------------ AppleBasebandPCIControl
class AppleBasebandPCIControlUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandPCIControlUserClient)
  OSAsyncReference64 fLogs;
  bool fLogsPending;
public:
  void endLogs()
  {
    if (!fLogsPending) return;
    fLogsPending = false;
    io_user_reference_t none[1] = { 0 };
    CoachzBasebandAsync::send(fLogs, kIOReturnAborted, none, 1);
  }
  IOReturn clientClose() override
  {
    endLogs();
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    switch (selector) {
    case 0:   // open
    case 3:   // logger tune
      return kIOReturnSuccess;
    case 1:   // close
      endLogs();
      return kIOReturnSuccess;
    case 2:   // read logs: there are none; the request waits until close
      if (!bb_async(args) || fLogsPending) return kIOReturnBadArgument;
      memset(fLogs, 0, sizeof fLogs);
      memcpy(fLogs, args->asyncReference, sizeof(io_user_reference_t) *
             (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
      fLogsPending = true;
      return kIOReturnSuccess;
    default:
      return kIOReturnUnsupported;
    }
  }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControlUserClient, IOUserClient)

template <class Client>
static IOReturn bb_open(IOService *service, task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  if (!out) return kIOReturnBadArgument;
  *out = nullptr;
  Client *client = OSTypeAlloc(Client);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->attach(service)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(service)) {
    client->detach(service);
    client->release();
    return kIOReturnError;
  }
  *out = client;
  return kIOReturnSuccess;
}

class AppleBasebandPCIControl : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIControl)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    static uint32_t seen;
    if (!__atomic_exchange_n(&seen, 1, __ATOMIC_RELAXED)) printf("COACHZ baseband: first user client on AppleBasebandPCIControl\n");
    return bb_open<AppleBasebandPCIControlUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBasebandPCIControl, IOService)

// ------------------------------------------------------------------ AppleBaseband
class AppleBasebandUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleBasebandUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    uint64_t out[4] = { 0 };
    uint32_t nout = args->scalarOutputCount < 4 ? args->scalarOutputCount : 4;
    IOLockLock(bb_lock);
    const int result = cbc_call(&bb_control, selector, args->scalarInput, args->scalarInputCount, out, &nout);
    const bool is_reset = !result && (selector == CBC_RESET_MODEM || selector == CBC_POWERCYCLE ||
                          (selector == CBC_POWER && args->scalarInputCount && args->scalarInput[0]));
    // A reset or power-on goes back to before SendImage: nothing greets until the next one.
    if (is_reset) {
      bb_boot_image_sent = false;
      bb_flush(CBH_SAHARA);
      bb_flush(CBH_QMUX1);
      bb_flush(CBH_QMUX2);
      // Drop queued host-originated QMI TX frames so stale pre-reset traffic cannot leak past reset,
      // while preserving any internal bridge (DPM/WDA/eSIM) frames.
      uint32_t kept = 0;
      for (uint32_t i = 0; i < bb_tx_count; i++) {
        bb_tx item = bb_txq[(bb_tx_head + i) % BB_TX];
        const uint32_t slot = item.local_port - CBQ_PORT_BASE;
        const bool is_internal = !cbn_is_port(item.local_port) && item.local_port >= CBQ_PORT_BASE &&
                                 slot < CBQ_MAX_CLIENTS && bb_qmux.client[slot].used &&
                                 bb_qmux.client[slot].channel == CBQ_INTERNAL;
        if (is_internal) bb_txq[(bb_tx_head + kept++) % BB_TX] = item;
        else IOFreeData(item.data, item.len);
      }
      bb_tx_count = kept;
      while (bb_uim_count) {
        IOFreeData(bb_uim_held[bb_uim_head].data, bb_uim_held[bb_uim_head].len);
        bb_uim_head = (bb_uim_head + 1) % BB_TX;
        bb_uim_count--;
      }
      for (unsigned i = 0; i < CBQ_MAX_CLIENTS; i++) {
        if (bb_qmux.client[i].used && bb_qmux.client[i].channel < CBQ_CHANNELS) cbq_client_free(&bb_qmux, i);
      }
      cbn_reset_all(&bb_nasmux);
      bb_s->lte_reselect_active = 0u;
      bb_s->lte_reselect_in_call = 0u;
      bb_s->lte_reselect_saved_pref = 0u;
      bb_act_known = 0;
      bzero(bb_sim_reads, sizeof bb_sim_reads);
      bzero(bb_pdp_clients, sizeof bb_pdp_clients);
      bzero(bb_pdp_owners, sizeof bb_pdp_owners);
      bzero(bb_dsd_ui, sizeof bb_dsd_ui);
      bzero(bb_dsd_sub, sizeof bb_dsd_sub);
    }
    IOLockUnlock(bb_lock);
    if (selector == CBC_RESET_MODEM || selector == CBC_POWER || selector == CBC_POWERCYCLE)
      printf("COACHZ baseband: AppleBaseband ctl sel=%u in0=%llu rc=%d resets=%u\n",
             selector, args->scalarInputCount ? args->scalarInput[0] : 0ull, result, bb_control.resets);
    if (result == CBC_UNSUPPORTED) printf("COACHZ baseband: AppleBaseband selector %u unsupported\n", selector);
    for (uint32_t i = 0; i < nout; i++) args->scalarOutput[i] = out[i];
    args->scalarOutputCount = nout;
    return result;
  }
};
OSDefineMetaClassAndStructors(AppleBasebandUserClient, IOUserClient)

class AppleBaseband : public IOService {
  OSDeclareDefaultStructors(AppleBaseband)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleBasebandUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleBaseband, IOService)

#include "coachz_bb_pdp.cpp"

// ------------------------------------------------------------------ the data plane's kernel services
// ABM's data::TransportService calls ApplePDPHelperInterface::getInstance()->enableMetadataTrailer() without a null check, and getInstance
// is null without an AppleIPAppender service to open. ApplePDPHelper picks its variant by which PDP manager is registered; this is the Mav
// one. Nothing is behind them until pdp_ip exists: every AppleIPAppender method (0 addFlow ... 20 registerFilterRuleCallBack, libApplePDPHelper)
// succeeds with zeroed outputs, and the first use of each selector is logged.
class AppleIPAppenderUserClient : public IOUserClient {
  OSDeclareDefaultStructors(AppleIPAppenderUserClient)
public:
  IOReturn clientClose() override
  {
    terminate();
    return kIOReturnSuccess;
  }
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override
  {
    if (!args) return kIOReturnBadArgument;
    // Capture the first call shape for each helper operation, including the traffic gate.
    // Payloads can contain network identities. Record only sizes and counts.
    static uint32_t shapes_seen;
    if (selector < 32 && !(__atomic_fetch_or(&shapes_seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ pdp: appender selector %u scalar-in %u scalar-out %u struct-in %llu struct-out %llu descriptor-in %llu descriptor-out %llu\n",
        selector, args->scalarInputCount, args->scalarOutputCount,
        static_cast<unsigned long long>(args->structureInputSize), static_cast<unsigned long long>(args->structureOutputSize),
        static_cast<unsigned long long>(args->structureInputDescriptor ? args->structureInputDescriptor->getLength() : 0),
        static_cast<unsigned long long>(args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : 0));
    if (selector == 16) {
      if (args->scalarInputCount != 2) return kIOReturnBadArgument;
      return bb_pdp_block(static_cast<uint32_t>(args->scalarInput[0]), static_cast<uint32_t>(args->scalarInput[1]));
    }
    static uint32_t seen;
    if (selector < 32 && !(__atomic_fetch_or(&seen, 1u << selector, __ATOMIC_RELAXED) & (1u << selector)))
      printf("COACHZ baseband: AppleIPAppender selector %u answered with zeros\n", selector);
    for (uint32_t i = 0; i < args->scalarOutputCount; i++) args->scalarOutput[i] = 0;
    if (args->structureOutput && args->structureOutputSize) bzero(args->structureOutput, args->structureOutputSize);
    if (args->structureOutputDescriptor) args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(AppleIPAppenderUserClient, IOUserClient)

class AppleIPAppender : public IOService {
  OSDeclareDefaultStructors(AppleIPAppender)
public:
  IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override
  {
    return bb_open<AppleIPAppenderUserClient>(this, t, s, type, p, out);
  }
  IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override { return newUserClient(t, s, type, nullptr, out); }
};
OSDefineMetaClassAndStructors(AppleIPAppender, IOService)

// libPCITransport's pci::event::PDPListener matches the base class, ApplePDPHelper the leaf and AppleBasebandPCIPDPManager.
class AppleBasebandPCIPDPManagerBase : public IOService {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManagerBase)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManagerBase, IOService)

class AppleBasebandPCIPDPManager : public AppleBasebandPCIPDPManagerBase {
  OSDeclareDefaultStructors(AppleBasebandPCIPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIPDPManager, AppleBasebandPCIPDPManagerBase)

class AppleBasebandPCIMAVPDPManager : public AppleBasebandPCIPDPManager {
  OSDeclareDefaultStructors(AppleBasebandPCIMAVPDPManager)
};
OSDefineMetaClassAndStructors(AppleBasebandPCIMAVPDPManager, AppleBasebandPCIPDPManager)

// ------------------------------------------------------------------ publication and the Wi-Fi thread's entry points
template <class Service>
static Service *bb_publish(IOService *provider, uint32_t channel = ~0u)
{
  Service *service = OSTypeAlloc(Service);
  bool ok = service && service->init();
  if (ok && channel != ~0u) {
    AppleBasebandPCIInterface *interface = OSDynamicCast(AppleBasebandPCIInterface, service);
    ok = interface && interface->setup(channel);
  }
  ok = ok && service->attach(provider);
  if (ok && !service->start(provider)) {
    service->detach(provider);
    ok = false;
  }
  if (!ok) {
    OSSafeReleaseNULL(service);
    return nullptr;
  }
  service->registerService();
  return service;
}

// The modem's QRTR is up (GLINK started): publish the services ABM looks for. `send` and `del_client` run on the QRTR/GLINK thread only.
extern "C" void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), int (*del_client)(uint32_t))
{
  if (!coachz_baseband_enabled() || bb_published) return;
  bb_init();
  if (!bb_lock) return;
  bb_pdp_init();
  bb_send = send;
  bb_del_client = del_client;
  IOService *provider = IOService::getResourceService();
  int made = 0;
  if (AppleBaseband *bb = provider ? bb_publish<AppleBaseband>(provider) : nullptr) {
    bb->setProperty("NativeSandboxGrantProcess",
                    "WirelessRadioManagerd,CommCenter,CommCenterMobileHelper,CommCenterRootHelper,abm-helper,DumpBasebandCrash");
    made += 1;
  }
  made += provider && bb_publish<AppleBasebandPCIControl>(provider);
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) made += provider && bb_publish<AppleBasebandPCIInterface>(provider, c);
  made += provider && bb_publish<AppleBasebandPCIMAVPDPManager>(provider);
  made += provider && bb_publish<AppleIPAppender>(provider);
  bb_published = 1;
  printf("COACHZ baseband: %d of %u services published (AppleBaseband, AppleBasebandPCIControl, %u channels, the PDP manager, AppleIPAppender)\n", made, 4u + CBH_PUBLISHED, CBH_PUBLISHED);
}

extern "C" void coachz_baseband_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port)
{
  if (!coachz_baseband_enabled()) return;
  bb_init();
  if (!bb_lock) return;
  IOLockLock(bb_lock);
  cbq_server_new(&bb_qmux, service, version_instance, node, port);
  IOLockUnlock(bb_lock);
}

extern "C" void coachz_baseband_del_server(uint32_t service, uint32_t node, uint32_t port)
{
  if (!bb_lock) return;
  IOLockLock(bb_lock);
  cbq_server_del(&bb_qmux, service, node, port);
  if (service == CBD_SVC_WDS) bzero(bb_pdp_clients, sizeof bb_pdp_clients);
  IOLockUnlock(bb_lock);
}

// QRTR data for one of the bridge's client ports (or pooled NAS mux ports): 1 when the port is the bridge's.
extern "C" int coachz_baseband_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t, const void *body, uint32_t size)
{
  const bool is_nasmux = cbn_is_port(dst_port);
  if (!is_nasmux && (dst_port < CBQ_PORT_BASE || dst_port >= CBQ_PORT_BASE + CBQ_MAX_CLIENTS)) return 0;
  if (!bb_lock) return 1;
  IOLockLock(bb_lock);
  if (is_nasmux) {
    const uint8_t *sdu = static_cast<const uint8_t *>(body);
    const struct cbq_server *srv = cbq_server_find(&bb_qmux, CBN_SVC_NAS);
    if (!srv || srv->node != src_node || size < CBQ_SDU_HDR || CBQ_SDU_HDR + cbq_rd16(sdu + 5) > size ||
        CBQ_HDR + size > sizeof bb_out) {
      bb_qmux.dropped++;
      IOLockUnlock(bb_lock);
      return 1;
    }
    if (sdu[0] == CBQ_QMI_RESPONSE) {
      const uint16_t mtxn = cbq_rd16(sdu + 1);
      if (mtxn >= CBN_INTERNAL_TXN_BASE && mtxn != 0xffffu) {
        printf("COACHZ nas: internal NAS resp msg=0x%04x txn=0x%04x port=0x%x err=0x%x\n",
               (unsigned)cbq_rd16(sdu + 3), (unsigned)mtxn, (unsigned)dst_port,
               (unsigned)cbd_error(sdu, size));
        IOLockUnlock(bb_lock);
        return 1;
      }
      uint8_t ch = 0, cid = 0;
      uint16_t host_txn = 0;
      if (cbn_match_response(&bb_nasmux, dst_port, sdu, size, &ch, &cid, &host_txn) &&
          cbq_client_find(&bb_qmux, ch, CBN_SVC_NAS, cid) >= 0) {
        cbq_frame_header(bb_out, size, CBN_SVC_NAS, cid);
        memcpy(bb_out + CBQ_HDR, sdu, size);
        cbq_wr16(bb_out + CBQ_HDR + 1, host_txn);
        bb_push(ch == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + size);
        struct cbq_result r = { CBQ_TO_HOST, CBQ_HDR + size, src_node, 0, dst_port, ch, CBN_SVC_NAS, cid };
        bb_nas_dsd_after_rx(r, sdu, size);
      }
    } else if (sdu[0] == CBQ_QMI_INDICATION) {
      // Transient LTE<->NR RAT mismatch during post-EPSFB redial makes SM8650 emit QMI NAS Ind 0x00e4
      // (MMTel UAC response) with TLV 0x01 = 3 (Invalid). Apple CommCenter then stalls in silentRedial
      // calling QMI NAS 0x00e2 ("Re-selecting LTE") which SM8650 rejects with QMI_ERR_INTERNAL (3).
      // While the IMS PDP (mux 2) is active, promote transient Invalid(3) -> Success(1) so SIP INVITE
      // proceeds immediately over pdp_ip1.
      const uint8_t *ind_sdu = sdu;
      uint8_t mmtel_buf[128];
      if (cbd_sdu_ok(sdu, size) && cbd_rd16(sdu + 3) == 0x00e4u && size <= sizeof mmtel_buf) {
        uint32_t vlen = 0, rlen = 0;
        const uint8_t *st = cbd_find(sdu, size, 0x01u, &vlen);
        const uint8_t *rt = cbd_find(sdu, size, 0x03u, &rlen);
        if (st && vlen == 4u && cbd_rd32(st) == 3u) {
          bool ims_active = false;
          for (uint32_t k = 0; k < CBQ_MAX_CLIENTS; k++) {
            if (bb_pdp_owners[k] && bb_pdp_clients[k].mux == 2u && bb_pdp_clients[k].active) {
              ims_active = true;
              break;
            }
          }
          if (ims_active) {
            memcpy(mmtel_buf, sdu, size);
            const size_t off = (size_t)(st - sdu);
            mmtel_buf[off] = 1u; mmtel_buf[off + 1] = 0u; mmtel_buf[off + 2] = 0u; mmtel_buf[off + 3] = 0u;
            ind_sdu = mmtel_buf;
            printf("COACHZ nas: promoted MMTel 0x00e4 Invalid(3) -> Success(1) (rat=0x%x, ims_active=1)\n",
                   (rt && rlen >= 1u) ? rt[0] : 0xffu);
          }
        }
      }
      uint8_t chs[64], cids[64];
      const uint32_t n = cbn_ind_targets(&bb_nasmux, dst_port, cbq_rd16(ind_sdu + 3), chs, cids, 64u);
      for (uint32_t i = 0; i < n; i++) {
        if (cbq_client_find(&bb_qmux, chs[i], CBN_SVC_NAS, cids[i]) < 0) continue;
        cbq_frame_header(bb_out, size, CBN_SVC_NAS, cids[i]);
        memcpy(bb_out + CBQ_HDR, ind_sdu, size);
        bb_push(chs[i] == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + size);
      }
      if (n) {
        struct cbq_result r = { CBQ_TO_HOST, CBQ_HDR + size, src_node, 0, dst_port, chs[0], CBN_SVC_NAS, cids[0] };
        bb_nas_dsd_after_rx(r, ind_sdu, size);
      }
    } else {
      bb_qmux.dropped++;
    }
    IOLockUnlock(bb_lock);
    return 1;
  }
  const struct cbq_result r = cbq_from_modem(&bb_qmux, dst_port, src_node, static_cast<const uint8_t *>(body), size, bb_out, sizeof bb_out);
  if (r.kind == CBQ_TO_HOST && r.channel == CBQ_INTERNAL) {
    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
    if (bb_esim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_esim_slot) {
      cbe_answer(&bb_esim, static_cast<const uint8_t *>(body), size, bb_now_ms());
    } else if (bb_gps_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_gps_slot) {
      const uint8_t *sdu = static_cast<const uint8_t *>(body);
      static uint32_t loc_hex_logs = 0;
      if (loc_hex_logs < 24u && size >= CBQ_SDU_HDR) {
        loc_hex_logs++;
        char hb[80];
        uint32_t nshow = size < 24u ? size : 24u, at = 0;
        for (uint32_t i = 0; i < nshow && at + 3u < sizeof hb; i++) {
          hb[at++] = "0123456789abcdef"[sdu[i] >> 4];
          hb[at++] = "0123456789abcdef"[sdu[i] & 15];
          hb[at++] = ' ';
        }
        hb[at] = 0;
        printf("COACHZ gps: LOC rx #%u type=%u msg=0x%04x txn=%u len=%u hex=%s\n",
               loc_hex_logs, sdu[0], cbq_rd16(sdu + 3), cbq_rd16(sdu + 1), size, hb);
      }
      if (size >= CBQ_SDU_HDR && sdu[0] == CBQ_QMI_INDICATION) {
        const uint16_t mid = cbq_rd16(sdu + 3);
        if (mid == CBG_LOC_EVENT_POSITION_REPORT_IND) {
          bb_gps.pos_ind_rx++;
          uint32_t st = 99u, hunc = 0u;
          int32_t lat_e6 = 0, lon_e6 = 0;
          int has_coords = 0;
          const uint32_t flen = cbg_translate_loc_pos_to_pds(&bb_gps, sdu, size, bb_out, sizeof bb_out, &st, &has_coords, &hunc, &lat_e6, &lon_e6);
          if (has_coords) bb_gps.pos_fix_ok++;
          if (flen) {
            bb_push(bb_gps.pds_channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, flen);
            bb_gps.pds_ind_tx++;
          }
          if (bb_gps.pos_ind_rx <= 5u || (bb_gps.pos_ind_rx % 10u) == 0u || (has_coords && bb_gps.pos_fix_ok <= 5u))
            printf("COACHZ gps: LOC pos ind #%u status=%u coords=%d lat=%d lon=%d hunc=%um fwd=%u\n",
                   bb_gps.pos_ind_rx, st, has_coords, lat_e6, lon_e6, hunc, flen ? 1u : 0u);
        } else if (mid == CBG_LOC_EVENT_GNSS_SV_INFO_IND) {
          bb_gps.sv_ind_rx++;
          uint32_t vlen = 0;
          const uint8_t *sv = cbg_find_tlv(sdu, size, 0x10u, &vlen);
          if (sv && vlen >= 1u) {
            bb_gps.last_sv_vis = sv[0];
            uint32_t used = 0;
            for (uint32_t i = 0; i < sv[0] && 1u + (i + 1u) * 32u <= vlen; i++) {
              const uint32_t svst = cbg_rd32(sv + 1u + i * 32u + 14u);
              if (svst == 3u) used++;
            }
            bb_gps.last_sv_used = used;
          }
          if (bb_gps.sv_ind_rx <= 3u || (bb_gps.sv_ind_rx % 15u) == 0u)
            printf("COACHZ gps: LOC sv ind #%u vis=%u used=%u\n", bb_gps.sv_ind_rx, bb_gps.last_sv_vis, bb_gps.last_sv_used);
        } else if (mid == CBG_LOC_EVENT_ENGINE_STATE_IND || mid == CBG_LOC_EVENT_FIX_SESSION_STATE_IND) {
          uint32_t vlen = 0;
          const uint8_t *v = cbg_find_tlv(sdu, size, 0x01u, &vlen);
          printf("COACHZ gps: LOC state ind msg=0x%04x val=%u\n", mid, (v && vlen == 4u) ? cbg_rd32(v) : 99u);
        }
      } else if (size >= CBQ_SDU_HDR && sdu[0] == CBQ_QMI_RESPONSE) {
        printf("COACHZ gps: LOC resp msg=0x%04x err=%u\n", cbq_rd16(sdu + 3), cbd_error(sdu, size));
      }
    } else if (cbd_answer(&bb_data, r.service, static_cast<const uint8_t *>(body), size)) bb_data_step();
  } else if (r.kind == CBQ_TO_HOST) {
    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);
    // A temporary eUICC card-status indication is not the restored logical SIM.
    const uint8_t *sdu = static_cast<const uint8_t *>(body);
    if (bb_esim.freeze && r.service == CBE_SVC_UIM && size >= 7 &&
        sdu[0] == CBQ_QMI_INDICATION && cbd_rd16(sdu + 3) == 0x32u) {
      IOLockUnlock(bb_lock);
      return 1;
    }
    uint32_t fixed = cbe_card_status_fix(&bb_esim, r.service,
      static_cast<const uint8_t *>(body), size, bb_fix, sizeof bb_fix);
    if (!fixed && r.service == CBD_SVC_DSD) {
      const uint32_t dsub = bb_sub_for_client(r.channel, CBD_SVC_DSD, r.cid);
      fixed = cbd_dsd_ui_fix(&bb_nas[dsub], &bb_dsd_ui[dsub], r.service, r.channel, r.cid, sdu, size, bb_fix, sizeof bb_fix);
      if (fixed) printf("COACHZ baseband: DSD 0x6a clamped 5G ui_mask=0 (sub=%u rat=%u, 5G disabled)\n", dsub, bb_dsd_ui[dsub].last_rat);
    }
    if (fixed) {
      cbq_frame_header(bb_out, fixed, r.service, r.cid);
      memcpy(bb_out + CBQ_HDR, bb_fix, fixed);
      bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, CBQ_HDR + fixed);
    } else bb_push(r.channel == 0 ? CBH_QMUX1 : CBH_QMUX2, bb_out, r.len);
    bb_uim_diag_rx(r, sdu, size);
    bb_sim_answer(r, sdu, size);   // after the answer itself: bb_activation_indicate reuses bb_out
    bb_nas_dsd_after_rx(r, sdu, size);
    bb_pdp_after_rx(dst_port, r, sdu, size);
  }
  IOLockUnlock(bb_lock);
  return 1;
}

// On the QRTR/GLINK thread: first drain DEL_CLIENT (so releases always precede post-reset traffic),
// then drain queued QMI requests. Never drop on queue-full: re-queue at head and retry next tick.
extern "C" void coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return;
  IOLockLock(bb_lock);
  cbn_sync_freed(&bb_nasmux, &bb_qmux);
  bb_esim_step();
  bb_nas_lte_reselect_check();
  IOLockUnlock(bb_lock);

  bool del_stalled = false;
  if (bb_del_client) {
    for (uint32_t i = 0; i < 32u; i++) {
      IOLockLock(bb_lock);
      uint32_t port = cbq_next_release(&bb_qmux);
      if (!port) port = cbn_take_release(&bb_nasmux);
      IOLockUnlock(bb_lock);
      if (!port) break;
      if (bb_del_client(port) != 0) {
        IOLockLock(bb_lock);
        if (cbn_is_port(port)) cbn_requeue_release(&bb_nasmux, port);
        else cbq_requeue_release(&bb_qmux, port);
        bb_del_retries++;
        IOLockUnlock(bb_lock);
        del_stalled = true;
        break;
      }
    }
  }

  if (!del_stalled) {
    for (uint32_t i = 0; i < 32u; i++) {
      bb_tx item = { 0, 0, 0, 0, nullptr };
      IOLockLock(bb_lock);
      if (bb_tx_count) {
        item = bb_txq[bb_tx_head];
        bb_tx_head = (bb_tx_head + 1u) % BB_TX;
        bb_tx_count--;
      }
      IOLockUnlock(bb_lock);
      if (!item.data) break;
      if (bb_send(item.local_port, item.node, item.port, item.data, item.len) == 0) {
        IOFreeData(item.data, item.len);
      } else {
        IOLockLock(bb_lock);
        if (bb_tx_count < BB_TX) {
          bb_tx_head = (bb_tx_head + BB_TX - 1u) % BB_TX;
          bb_txq[bb_tx_head] = item;
          bb_tx_count++;
        } else {
          IOFreeData(item.data, item.len);
          bb_tx_dropped++;
        }
        bb_tx_retries++;
        IOLockUnlock(bb_lock);
        break;
      }
    }
  }
  bb_pdp_poll();
}

extern "C" void coachz_baseband_report(unsigned second)
{
  if (!bb_lock || !bb_published) return;
  bb_pdp_report(second);
  IOLockLock(bb_lock);
  uint32_t clients = 0, servers = 0;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; i++) clients += bb_qmux.client[i].used;
  for (uint32_t i = 0; i < CBQ_MAX_SERVERS; i++) servers += bb_qmux.server[i].present;
  printf("COACHZ baseband: %u s: %u QMI services, %u clients, dropped %u/%u retries %u/%u; sahara state %u, %u executes, %u requests; board calls %u (%u unsupported, %u resets); data port step %u, %u endpoints named, %u activations; nasmux req=%u resp=%u/%u ind=%u evict=%u\n",
         second, servers, clients, bb_qmux.dropped, bb_tx_dropped, bb_tx_retries, bb_del_retries, bb_sahara.state, bb_sahara.executes, bb_sahara.requests, bb_control.calls, bb_control.unsupported, bb_control.resets,
         bb_data.step, bb_endpoint_fixes, bb_activations,
         bb_nasmux.req_muxed, bb_nasmux.resp_matched, bb_nasmux.resp_orphan, bb_nasmux.ind_delivered, bb_nasmux.txn_evicted);
  printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget\n", second, bb_trace_lines, bb_trace_held);
  if (bb_gps.pds_req_rx || bb_gps.loc_started || bb_gps.pos_ind_rx || bb_gps.sv_ind_rx) {
    printf("COACHZ gps: %u s: en=%u track=%u loc=%u/%u pds_req=%u pds_ind=%u pos=%u(ok=%u) sv=%u(vis=%u,used=%u)\n",
           second, bb_gps.service_enabled, bb_gps.tracking, bb_gps.loc_registered, bb_gps.loc_started,
           bb_gps.pds_req_rx, bb_gps.pds_ind_tx, bb_gps.pos_ind_rx, bb_gps.pos_fix_ok,
           bb_gps.sv_ind_rx, bb_gps.last_sv_vis, bb_gps.last_sv_used);
  }
  {
    uint32_t gps_test = 0;
    const bool test_on = (second >= 25u && PE_parse_boot_argn("houji-gps-test", &gps_test, sizeof gps_test) && gps_test);
    if (test_on) bb_gps.want_tracking = 1u;
    if ((bb_gps.pds_client_valid || bb_gps.want_tracking) && (!bb_gps.loc_registered || (bb_gps.want_tracking && !bb_gps.loc_started))) {
      const struct cbq_server *srv = cbq_server_find(&bb_qmux, CBG_SVC_LOC);
      if (srv) {
        if (bb_gps_slot < 0) bb_gps_slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, CBG_SVC_LOC);
        if (bb_gps_slot >= 0) {
          uint8_t lreq[96];
          uint32_t n = 0;
          if (!bb_gps.loc_registered) {
            if (bb_gps.loc_init_step == 0u) n = cbg_build_loc_register_master(&bb_gps, lreq, sizeof lreq);
            else if (bb_gps.loc_init_step == 1u) n = cbg_build_loc_inform_rev(&bb_gps, lreq, sizeof lreq);
            else if (bb_gps.loc_init_step == 2u) n = cbg_build_loc_set_engine_lock(&bb_gps, 1u, lreq, sizeof lreq);
            else if (bb_gps.loc_init_step == 3u) n = cbg_build_loc_set_op_mode(&bb_gps, 4u, lreq, sizeof lreq);
            else if (bb_gps.loc_init_step == 4u) {
              n = cbg_build_loc_reg_events(&bb_gps, lreq, sizeof lreq);
              if (n) { bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_gps_slot, srv->node, srv->port, lreq, n); }
              clock_sec_t csec = 0; clock_usec_t cusec = 0;
              clock_get_calendar_microtime(&csec, &cusec);
              if (csec > 1700000000ULL) {
                n = cbg_build_loc_inject_utc(&bb_gps, (uint64_t)csec * 1000ULL + (uint64_t)(cusec / 1000u), 3500u, lreq, sizeof lreq);
              } else { n = 0; }
              bb_gps.loc_registered = 1u;
            }
            if (n) bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_gps_slot, srv->node, srv->port, lreq, n);
            printf("COACHZ gps: LOC init step %u sent len=%u\n", bb_gps.loc_init_step, n);
            bb_gps.loc_init_step++;
          } else if (bb_gps.want_tracking && !bb_gps.loc_started) {
            n = cbg_build_loc_start(&bb_gps, lreq, sizeof lreq);
            if (n) bb_queue_tx(CBQ_PORT_BASE + (uint32_t)bb_gps_slot, srv->node, srv->port, lreq, n);
            bb_gps.loc_started = 1u;
            bb_gps.tracking = 1u;
            printf("COACHZ gps: QMI_LOC start sent len=%u (interval=%u ms)\n", n, bb_gps.interval_ms);
          }
        }
      }
    }
  }
  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
    const bb_channel *ch = &bb_ch[c];
    if (ch->opens)
      printf("COACHZ baseband: %s: opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\n",
             cbh_published[c], ch->opens, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
             ch->reads_waiting);
  }
  IOLockUnlock(bb_lock);
}
