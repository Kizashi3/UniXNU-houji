/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Qualcomm SM8650 (Lanai) IPA v5.5 / GSI v5.0 / QMAPv5 driver for Xiaomi 14 (houji).
 * Register offsets, field masks, SRAM layout, resource limits, and endpoint maps follow
 * Linux mainline drivers/net/ipa/{data/ipa_data-v5.5.c,reg/ipa_reg-v5.5.c,reg/gsi_reg-v5.0.c}.
 */
#include "HoujiIpaV55.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>
extern "C" void native_ufs_flush_logs_now(void);

namespace {

/* ---------------- Hardware MMIO Bases (SM8650) ---------------- */
constexpr uint64_t kSmmuBase      = 0x15000000ULL;
constexpr uint64_t kSmmuSize      = 0x000d0000ULL;
constexpr uint16_t kIpaSidAp      = 0x04a0u;
constexpr uint16_t kIpaSidUc      = 0x04a2u;

constexpr uint64_t kIpaRegBase    = 0x03f40000ULL;
constexpr uint64_t kIpaRegSize    = 0x00010000ULL;
constexpr uint64_t kIpaSharedBase = 0x03f50000ULL;
constexpr uint64_t kIpaSharedSize = 0x00005000ULL;
constexpr uint64_t kIpaGsiBase    = 0x03e04000ULL;
constexpr uint64_t kIpaGsiSize    = 0x00026000ULL;

/* ---------------- IPA v5.5 Registers (offset from kIpaRegBase) ---------------- */
constexpr uint32_t R_FLAVOR_0                  = 0x00000u;
constexpr uint32_t R_COMP_CFG                  = 0x00048u;
constexpr uint32_t R_ROUTE                     = 0x00054u;
constexpr uint32_t R_SHARED_MEM_SIZE           = 0x0005cu;
constexpr uint32_t R_QSB_MAX_WRITES            = 0x00070u;
constexpr uint32_t R_QSB_MAX_READS             = 0x00074u;
constexpr uint32_t R_LOCAL_PKT_PROC_CNTXT      = 0x00478u;
constexpr uint32_t R_IDLE_INDICATION_CFG       = 0x004a8u;
constexpr uint32_t R_QTIME_TIMESTAMP_CFG       = 0x004acu;
constexpr uint32_t R_TIMERS_XO_CLK_DIV_CFG     = 0x004b0u;
constexpr uint32_t R_TIMERS_PULSE_GRAN_CFG     = 0x004b4u;
constexpr uint32_t R_SRC_RSRC_GRP_BASE         = 0x00500u; /* +0x20*type +4*(grp/2) */
constexpr uint32_t R_DST_RSRC_GRP_BASE         = 0x00600u; /* +0x20*type +4*(grp/2) */

constexpr uint32_t R_ENDP_INIT_CFG             = 0x01008u; /* stride 0x80 */
constexpr uint32_t R_ENDP_INIT_NAT             = 0x0100cu;
constexpr uint32_t R_ENDP_INIT_HDR             = 0x01010u;
constexpr uint32_t R_ENDP_INIT_HDR_EXT         = 0x01014u;
constexpr uint32_t R_ENDP_INIT_HDR_META_MASK   = 0x01018u;
constexpr uint32_t R_ENDP_INIT_MODE            = 0x01020u;
constexpr uint32_t R_ENDP_INIT_AGGR            = 0x01024u;
constexpr uint32_t R_ENDP_INIT_HOL_BLOCK_EN    = 0x0102cu;
constexpr uint32_t R_ENDP_INIT_HOL_BLOCK_TIMER = 0x01030u;
constexpr uint32_t R_ENDP_INIT_DEAGGR          = 0x01034u;
constexpr uint32_t R_ENDP_INIT_RSRC_GRP        = 0x01038u;
constexpr uint32_t R_ENDP_INIT_SEQ             = 0x0103cu;
constexpr uint32_t R_ENDP_STATUS               = 0x01040u;
constexpr uint32_t R_ENDP_FILTER_CACHE_CFG     = 0x0105cu;
constexpr uint32_t R_ENDP_ROUTER_CACHE_CFG     = 0x01060u;

constexpr uint32_t R_IPA_IRQ_STTS              = 0x0c008u;
constexpr uint32_t R_IPA_IRQ_EN                = 0x0c00cu;
constexpr uint32_t R_IPA_IRQ_CLR               = 0x0c010u;
constexpr uint32_t R_IRQ_SUSPEND_INFO          = 0x0c030u;
constexpr uint32_t R_IRQ_SUSPEND_EN            = 0x0c050u;
constexpr uint32_t R_IRQ_SUSPEND_CLR           = 0x0c070u;

constexpr uint32_t kIpaIrqUc0                  = 1u << 2;
constexpr uint32_t kIpaIrqUc1                  = 1u << 3;

/* ---------------- GSI v5.0 Registers (EE=0 AP, offset from kIpaGsiBase) ---------------- */
constexpr uint32_t G_INTER_EE_SRC_CH_IRQ_MSK   = 0x0c01cu;
constexpr uint32_t G_INTER_EE_SRC_EV_IRQ_MSK   = 0x0c028u;
constexpr uint32_t G_CH_C_CNTXT_0              = 0x14000u; /* stride 0x80 */
constexpr uint32_t G_CH_C_CNTXT_1              = 0x14004u;
constexpr uint32_t G_CH_C_CNTXT_2              = 0x14008u;
constexpr uint32_t G_CH_C_CNTXT_3              = 0x1400cu;
constexpr uint32_t G_CH_C_QOS                  = 0x14048u;
constexpr uint32_t G_CH_C_SCRATCH_0            = 0x1404cu;
constexpr uint32_t G_CH_C_SCRATCH_1            = 0x14050u;
constexpr uint32_t G_CH_C_SCRATCH_2            = 0x14054u;
constexpr uint32_t G_CH_C_SCRATCH_3            = 0x14058u;
constexpr uint32_t G_EV_CH_E_CNTXT_0           = 0x1c000u; /* stride 0x80 */
constexpr uint32_t G_EV_CH_E_CNTXT_1           = 0x1c004u;
constexpr uint32_t G_EV_CH_E_CNTXT_2           = 0x1c008u;
constexpr uint32_t G_EV_CH_E_CNTXT_3           = 0x1c00cu;
constexpr uint32_t G_EV_CH_E_CNTXT_4           = 0x1c010u;
constexpr uint32_t G_EV_CH_E_CNTXT_8           = 0x1c020u;
constexpr uint32_t G_EV_CH_E_CNTXT_9           = 0x1c024u;
constexpr uint32_t G_EV_CH_E_CNTXT_10          = 0x1c028u;
constexpr uint32_t G_EV_CH_E_CNTXT_11          = 0x1c02cu;
constexpr uint32_t G_EV_CH_E_CNTXT_12          = 0x1c030u;
constexpr uint32_t G_EV_CH_E_CNTXT_13          = 0x1c034u;
constexpr uint32_t G_CH_C_DOORBELL_0           = 0x24000u; /* stride 0x08 */
constexpr uint32_t G_CH_C_DOORBELL_1           = 0x24004u; /* stride 0x08 */
constexpr uint32_t G_EV_CH_E_DOORBELL_0        = 0x24800u; /* stride 0x08 */
constexpr uint32_t G_EV_CH_E_DOORBELL_1        = 0x24804u; /* stride 0x08 */
constexpr uint32_t G_GSI_STATUS                = 0x25000u;
constexpr uint32_t G_CH_CMD                    = 0x25008u;
constexpr uint32_t G_EV_CH_CMD                 = 0x25010u;
constexpr uint32_t G_HW_PARAM_2                = 0x25040u;
constexpr uint32_t G_HW_PARAM_4                = 0x25050u;
constexpr uint32_t G_CNTXT_TYPE_IRQ            = 0x25080u;
constexpr uint32_t G_CNTXT_TYPE_IRQ_MSK        = 0x25088u;
constexpr uint32_t G_CNTXT_SRC_CH_IRQ          = 0x25090u;
constexpr uint32_t G_CNTXT_SRC_CH_IRQ_MSK      = 0x25094u;
constexpr uint32_t G_CNTXT_SRC_CH_IRQ_CLR      = 0x25098u;
constexpr uint32_t G_CNTXT_SRC_EV_IRQ          = 0x2509cu;
constexpr uint32_t G_CNTXT_SRC_EV_IRQ_MSK      = 0x250a0u;
constexpr uint32_t G_CNTXT_SRC_EV_IRQ_CLR      = 0x250a4u;
constexpr uint32_t G_CNTXT_SRC_IEOB_IRQ        = 0x250a8u;
constexpr uint32_t G_CNTXT_SRC_IEOB_IRQ_MSK    = 0x250acu;
constexpr uint32_t G_CNTXT_SRC_IEOB_IRQ_CLR    = 0x250b0u;
constexpr uint32_t G_CNTXT_GLOB_IRQ_STTS       = 0x25200u;
constexpr uint32_t G_CNTXT_GLOB_IRQ_EN         = 0x25204u;
constexpr uint32_t G_CNTXT_GLOB_IRQ_CLR        = 0x25208u;
constexpr uint32_t G_CNTXT_GSI_IRQ_STTS        = 0x2520cu;
constexpr uint32_t G_CNTXT_GSI_IRQ_EN          = 0x25210u;
constexpr uint32_t G_CNTXT_GSI_IRQ_CLR         = 0x25214u;
constexpr uint32_t G_CNTXT_INTSET              = 0x25220u;
constexpr uint32_t G_CNTXT_MSI_BASE_LSB        = 0x25230u;
constexpr uint32_t G_CNTXT_MSI_BASE_MSB        = 0x25234u;
constexpr uint32_t G_ERROR_LOG                 = 0x25240u;
constexpr uint32_t G_ERROR_LOG_CLR             = 0x25244u;

constexpr uint32_t kGsiElementSize = 16u;
constexpr uint32_t kGsiTypeGpi     = 2u; /* GSI_CHANNEL_TYPE_GPI (3 is XDCI!) */
constexpr uint32_t kGsiIrqChCtrl   = 1u << 0;
constexpr uint32_t kGsiIrqEvCtrl   = 1u << 1;
constexpr uint32_t kGsiIrqGlobEe   = 1u << 2;
constexpr uint32_t kGsiIrqIeob     = 1u << 3;
constexpr uint32_t kGsiGlobErrInt  = 1u << 0;
constexpr uint32_t kGsiGlobGpInt1  = 1u << 1;

constexpr uint32_t kGsiChCmdAlloc  = 0u;
constexpr uint32_t kGsiChCmdStart  = 1u;
constexpr uint32_t kGsiEvCmdAlloc  = 0u;
constexpr uint32_t kGsiChAllocated = 1u;
constexpr uint32_t kGsiChStarted   = 2u;
constexpr uint32_t kGsiEvAllocated = 1u;

/* IPA v5.5 SRAM regions (ipa_data-v5.5.c ipa_mem_local_data). */
struct IpaMemRegion {
    uint16_t offset;
    uint16_t size;
    uint8_t  canaries;
};

enum {
    M_UC_EVENT_RING = 0,
    M_UC_SHARED,
    M_UC_INFO,
    M_V4_FILTER_HASHED,
    M_V4_FILTER,
    M_V6_FILTER_HASHED,
    M_V6_FILTER,
    M_V4_ROUTE_HASHED,
    M_V4_ROUTE,
    M_V6_ROUTE_HASHED,
    M_V6_ROUTE,
    M_MODEM_HEADER,
    M_AP_HEADER,
    M_MODEM_PROC_CTX,
    M_AP_PROC_CTX,
    M_STATS_QUOTA_MODEM,
    M_STATS_QUOTA_AP,
    M_STATS_TETHERING,
    M_AP_V4_FILTER,
    M_AP_V6_FILTER,
    M_STATS_FILTER_ROUTE,
    M_STATS_DROP,
    M_MODEM,
    M_NAT_TABLE,
    M_PDN_CONFIG,
    M_COUNT
};

static const IpaMemRegion kMemV55[M_COUNT] = {
    { 0x0000, 0x1000, 0 }, /* UC_EVENT_RING */
    { 0x1000, 0x0080, 0 }, /* UC_SHARED */
    { 0x1080, 0x0200, 0 }, /* UC_INFO */
    { 0x1288, 0x0078, 2 }, /* V4_FILTER_HASHED */
    { 0x1308, 0x0078, 2 }, /* V4_FILTER */
    { 0x1388, 0x0078, 2 }, /* V6_FILTER_HASHED */
    { 0x1408, 0x0078, 2 }, /* V6_FILTER */
    { 0x1488, 0x0098, 2 }, /* V4_ROUTE_HASHED */
    { 0x1528, 0x0098, 2 }, /* V4_ROUTE */
    { 0x15c8, 0x0098, 2 }, /* V6_ROUTE_HASHED */
    { 0x1668, 0x0098, 2 }, /* V6_ROUTE */
    { 0x1708, 0x0240, 2 }, /* MODEM_HEADER */
    { 0x1948, 0x01e0, 0 }, /* AP_HEADER */
    { 0x1b40, 0x0b20, 2 }, /* MODEM_PROC_CTX */
    { 0x2660, 0x0200, 0 }, /* AP_PROC_CTX */
    { 0x2868, 0x0060, 2 }, /* STATS_QUOTA_MODEM */
    { 0x28c8, 0x0048, 0 }, /* STATS_QUOTA_AP */
    { 0x2910, 0x03c0, 0 }, /* STATS_TETHERING */
    { 0x29b8, 0x0188, 0 }, /* AP_V4_FILTER (unused on stock v5.5; overlaps STATS_TETHERING) */
    { 0x2b40, 0x0228, 0 }, /* AP_V6_FILTER */
    { 0x2cd0, 0x0ba0, 2 }, /* STATS_FILTER_ROUTE */
    { 0x3870, 0x0020, 0 }, /* STATS_DROP */
    { 0x3898, 0x0d48, 2 }, /* MODEM */
    { 0x45e0, 0x0900, 0 }, /* NAT_TABLE */
    { 0x4ee8, 0x0100, 2 }, /* PDN_CONFIG */
};

constexpr uint32_t kModemRouteCount = 11u;
constexpr uint32_t kRouteCount      = 0x0098u / 8u; /* 19 */
/* Filtering endpoints on v5.5: AP_MODEM_TX (2), MODEM_AP_TX (12), MODEM_DL_NLO_TX (15). */
constexpr uint64_t kFilteredMask    = (1ULL << 2) | (1ULL << 12) | (1ULL << 15);

/* 4 AP GSI channels for IPA v5.5. */
enum ApChanIdx {
    CH_CMD_TX = 0,
    CH_LAN_RX,
    CH_MODEM_TX,
    CH_MODEM_RX,
    CH_COUNT
};

struct ApChanSpec {
    uint8_t  ch_id;
    uint8_t  ev_id;
    uint8_t  ep_id;
    uint8_t  toward_ipa;
    uint8_t  command;
    uint8_t  rsrc_grp;
    uint8_t  tlv_count;
    uint8_t  low_weight;
    uint8_t  prefetch_mode;
    uint8_t  empty_lvl;
    uint16_t tre_count;
    uint16_t evt_count;
    uint32_t tre_off; /* byte offset in DMA block */
    uint32_t evt_off; /* byte offset in DMA block */
};

/* Largest rings placed first inside the 64 KiB-aligned base; IDs & QOS match stock Xiaomi 14 ipam.ko ipa3_ep_mapping[22]. */
static const ApChanSpec kApCh[CH_COUNT] = {
    /* ch_id, ev_id, ep_id, dir, cmd, rgrp, tlv, wt, pref, emp, tre, evt, tre_off, evt_off */
    { 12, 0, HOUJI_IPA_EP_AP_COMMAND_TX, 1, 1, 0, 20, 15, 1, 0, 256, 256, 0x04000u, 0x05000u },
    { 14, 1, HOUJI_IPA_EP_AP_LAN_RX,     0, 0, 0,  9,  1, 1, 0, 256, 256, 0x06000u, 0x07000u },
    { 11, 2, HOUJI_IPA_EP_AP_MODEM_TX,   1, 0, 0, 25,  1, 2, 3, 512, 512, 0x00000u, 0x02000u },
    {  1, 3, HOUJI_IPA_EP_AP_MODEM_RX,   0, 0, 1,  9,  1, 2, 3, 256, 256, 0x08000u, 0x09000u },
};

/* Contiguous DMA block layout (base aligned to 64 KiB). */
constexpr uint32_t kDmaEvtRpOff     = 0x0f000u; /* 4 * 64B event RP DDR writeback slots (qcom,ipa-gpi-event-rp-ddr) */
constexpr uint32_t kDmaZeroOff      = 0x10000u; /* 4 KiB zeroes */
constexpr uint32_t kDmaTableOff     = 0x11000u; /* 4 KiB (128B aligned) filter/route init table */
constexpr uint32_t kDmaCmdPayOff    = 0x12000u; /* 4 KiB immediate command payloads (32 * 32B) */
constexpr uint32_t kDmaLanRxOff     = 0x13000u; /* 16 * 8 KiB = 128 KiB */
constexpr uint32_t kLanRxBufCount   = 16u;
constexpr uint32_t kRxBufSize       = 8192u;
constexpr uint32_t kDmaModemRxOff   = 0x33000u; /* 32 * 8 KiB = 256 KiB */
constexpr uint32_t kModemRxBufCount = 32u;
constexpr uint32_t kDmaModemTxOff   = 0x73000u; /* 64 * 2 KiB = 128 KiB */
constexpr uint32_t kModemTxSlots    = 64u;
constexpr uint32_t kModemTxSlotSize = 2048u;
constexpr uint32_t kDmaUsedBytes    = 0x93000u;
constexpr uint32_t kDmaAllocBytes   = kDmaUsedBytes + 0x10000u;

/* IPA QMI messages (service 0x31). */
constexpr uint16_t kQmiIndRegister       = 0x0020u;
constexpr uint16_t kQmiInitDriver        = 0x0021u;
constexpr uint16_t kQmiInitComplete      = 0x0022u;
constexpr uint16_t kQmiDriverInitComp    = 0x0035u;

/* ---------------- Mapping & Barrier Helpers ---------------- */
struct MmWindow {
    IOMemoryMap      *map;
    volatile uint8_t *va;
};

static inline void dsb_sy() { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void dmb_ish() { __asm__ volatile("dmb ish" ::: "memory"); }

static bool mapMmio(MmWindow &w, uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    w.map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
    if (mem) mem->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
static void unmapMmio(MmWindow &w) {
    if (w.map) { w.map->release(); w.map = nullptr; }
    w.va = nullptr;
}

static inline uint32_t rd32(const MmWindow &w, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(w.va + off);
}
static inline void wr32(const MmWindow &w, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
    dsb_sy();
}

static inline uint16_t rdLe16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t rdLe32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t rdLe64(const uint8_t *p) {
    return (uint64_t)rdLe32(p) | ((uint64_t)rdLe32(p + 4) << 32);
}
static inline void wrLe16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wrLe32(uint8_t *p, uint32_t v) { wrLe16(p, (uint16_t)v); wrLe16(p + 2, (uint16_t)(v >> 16)); }
static inline void wrLe64(uint8_t *p, uint64_t v) { wrLe32(p, (uint32_t)v); wrLe32(p + 4, (uint32_t)(v >> 32)); }

static void cleanDcache(const void *ptr, size_t len) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    const uintptr_t end   = reinterpret_cast<uintptr_t>(ptr) + len;
    dsb_sy();
    for (uintptr_t p = start; p < end; p += 64) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    dsb_sy();
}

/* 32-bit IPA SMMU IOVA window matching SM8650 qcom,iommu-dma-addr-pool = <0x20000000 0x20000000>.
 * Overridden to gDmaPhys when boot-arg houji-ipa-smmu-bypass=1 is set. */
constexpr uint64_t gDmaIovaPool  = 0x20000000ULL;

/* ---------------- Driver Global State ---------------- */
static MmWindow gSmmuW, gSmmuCbW, gIpaRegW, gIpaSharedW, gIpaGsiW;
static IOBufferMemoryDescriptor *gSmmuTablesDesc, *gDmaDesc;
static uint32_t gSmmuBank = 0xffffffffu, gSmmuPages = 0;
static uint32_t gSmmuSlotAp = 0xffffffffu, gSmmuSlotUc = 0xffffffffu;
static uint32_t gSmmuAsid = 0;
static bool gSmmuBypass = false;
static uint8_t *gDmaBase = nullptr;
static uint64_t gDmaPhys = 0;
static uint64_t gDmaIova = gDmaIovaPool;
static uint32_t gImmCmdTrace = 0;

static uint32_t gMemOffset = 0, gMemSize = 0;
static uint32_t gGsiChannels = 0, gGsiEvents = 0;
static uint32_t gGsiErrors = 0;
static volatile bool gGsiCmdDone = false;

static uint32_t gTreIndex[CH_COUNT];
static uint32_t gEvtIndex[CH_COUNT];
static uint32_t gModemTxOut = 0;
static uint32_t gLanRxPosted = 0, gModemRxPosted = 0;

static bool gConfigured = false, gSetupOk = false, gUcLoaded = false;
static bool gModemServerKnown = false, gInitDriverSent = false;
static bool gModemReady = false, gUcReady = false, gIndRequested = false, gIndSent = false;
static bool gModemChannelsOpen = false;
static uint32_t gModemNode = 0, gModemPort = 0;
static uint32_t gPeerNode = 0, gPeerPort = 0;
static uint16_t gInitTxn = 1;
static uint32_t gQmapVer = 5;

static HoujiIpaQmiSendFn gQmiSend = nullptr;
static void *gQmiCtx = nullptr;
static HoujiIpaRxFn gRxCb = nullptr;

static uint64_t gLanRxPkts = 0, gModemRxPkts = 0, gModemRxIpPkts = 0, gModemRxDrops = 0;
static uint64_t gModemTxPkts = 0, gModemTxBytes = 0, gModemTxDrops = 0;

/* ---------------- 1. APPS SMMU Configuration for IPA Streams (0x4a0..0x4a7) ---------------- */
extern "C" void houji_hw_lock(void);
extern "C" void houji_hw_unlock(void);

struct HoujiIpaHwGuard {
    HoujiIpaHwGuard() { houji_hw_lock(); }
    ~HoujiIpaHwGuard() { houji_hw_unlock(); }
};

static int configureIpaSmmu() {
    HoujiIpaHwGuard smmuGuard;
    if (gSmmuBank != 0xffffffffu) return 0;
    if (!mapMmio(gSmmuW, kSmmuBase, kSmmuSize)) return -ENOMEM;

    int bypassArg = 0;
    if (PE_parse_boot_argn("houji-ipa-smmu-bypass", &bypassArg, sizeof(bypassArg)) && bypassArg == 1) {
        gSmmuBypass = true;
    }

    const uint32_t idr0 = rd32(gSmmuW, 0x20);
    const uint32_t idr1 = rd32(gSmmuW, 0x24);
    const uint32_t idr2 = rd32(gSmmuW, 0x28);
    unsigned groups = idr0 & 0xffu;
    if (groups > 128u) groups = 128u;
    const unsigned banks = idr1 & 0xffu;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if ((idr1 >> 31) || !groups || banks < 12u || banks > 128u || pages > 128u ||
        (pages + banks) * 4096u > kSmmuSize) {
        IOLog("HOUJI IPA: unsupported SMMU geometry idr0=0x%x idr1=0x%x idr2=0x%x\n", idr0, idr1, idr2);
        return -ENODEV;
    }

    uint64_t used[2] = {};
    unsigned slotAp = 0xffffffffu, slotUc = 0xffffffffu;
    bool apMapped = false, ucMapped = false;
    for (unsigned i = 0; i < groups; ++i) {
        const uint32_t smr = rd32(gSmmuW, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) {
            if (i >= 16u) {
                if (slotAp == 0xffffffffu) slotAp = i;
                else if (slotUc == 0xffffffffu) slotUc = i;
            }
            continue;
        }
        const uint32_t s2cr = rd32(gSmmuW, 0xc00u + 4u * i);
        const uint16_t mask = (uint16_t)((smr >> 16) & 0x7fffu);
        if ((((smr ^ kIpaSidAp) & 0x7fffu) & ~mask) == 0) {
            IOLog("HOUJI IPA: SID 0x%x already mapped slot=%u smr=0x%x s2cr=0x%x\n", kIpaSidAp, i, smr, s2cr);
            apMapped = true;
            slotAp = i;
        }
        if ((((smr ^ kIpaSidUc) & 0x7fffu) & ~mask) == 0) {
            IOLog("HOUJI IPA: SID 0x%x already mapped slot=%u smr=0x%x s2cr=0x%x\n", kIpaSidUc, i, smr, s2cr);
            ucMapped = true;
            slotUc = i;
        }
        if (((s2cr >> 16) & 3u) == 0) {
            const unsigned b = s2cr & 127u;
            used[b / 64u] |= 1ULL << (b % 64u);
        }
    }
    if (slotAp == 0xffffffffu || slotUc == 0xffffffffu) {
        IOLog("HOUJI IPA: no free SMMU SMR slots (ap=%u uc=%u)\n", slotAp, slotUc);
        return -ENOSPC;
    }

    /* Pick a truly unused context bank scanning down from banks-6 (avoids 70=UFS, 69=WiFi, 68=USB, and low firmware banks). */
    unsigned bank = 0xffffffffu;
    for (unsigned b = (banks > 6u ? banks - 6u : banks - 2u); b-- > 8u;) {
        if ((used[b / 64u] >> (b % 64u)) & 1ULL) continue;
        if (rd32(gSmmuW, 0x1000u + 4u * b) || rd32(gSmmuW, 0x1800u + 4u * b)) continue;
        if (rd32(gSmmuW, (pages + b) * 4096u) & 1u) continue;
        bank = b;
        break;
    }
    if (bank == 0xffffffffu) {
        IOLog("HOUJI IPA: no free SMMU context bank (banks=%u)\n", banks);
        return -ENOSPC;
    }

    const uint32_t cbOff = (pages + bank) * 4096u;
    uint64_t l1Pa = 0;

    if (gSmmuBypass) {
        /* Exact NativeUfs.cpp bypass_quirk: Stage-1 disabled (SCTLR=0) + VA64=1 + S1_TRANS_S2_BYPASS. */
        gDmaIova = gDmaPhys;
        wr32(gSmmuW, cbOff + 0x00u, 0u);                                        /* SCTLR = 0 first */
        wr32(gSmmuW, 0x1800u + 4u * bank, 1u);                                  /* CBA2R: VA64 */
        wr32(gSmmuW, 0x1000u + 4u * bank, 0x1f300u);                            /* CBAR: S1 + S2 bypass */
        wr32(gSmmuW, cbOff + 0x58u, rd32(gSmmuW, cbOff + 0x58u));               /* clear FSR */
        if (!apMapped) {
            wr32(gSmmuW, 0xc00u + 4u * slotAp, bank);
            wr32(gSmmuW, 0x800u + 4u * slotAp, 0x80000000u | kIpaSidAp);
        }
        if (!ucMapped) {
            wr32(gSmmuW, 0xc00u + 4u * slotUc, bank);
            wr32(gSmmuW, 0x800u + 4u * slotUc, 0x80000000u | kIpaSidUc);
        }
    } else {
        /* Exact Houji Wi-Fi (cb=69) Stage-1 setup: 16 KiB aligned 4-page table bundle, T0SZ=32, ASID=0x4700+bank. */
        gDmaIova = gDmaIovaPool;
        gSmmuTablesDesc = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryHostPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
            0x4000, 0x4000);
        if (!gSmmuTablesDesc || gSmmuTablesDesc->prepare() != kIOReturnSuccess) return -ENOMEM;
        IOByteCount tblContig = 0;
        const uint64_t tblPa = gSmmuTablesDesc->getPhysicalSegment(0, &tblContig, 0);
        if (!tblPa || tblContig < 0x4000 || (tblPa & 0x3fffULL)) {
            IOLog("HOUJI IPA: SMMU tables bad pa=0x%llx contig=%llu\n", (unsigned long long)tblPa, (unsigned long long)tblContig);
            return -ENOMEM;
        }
        auto *tblVa = static_cast<uint8_t *>(gSmmuTablesDesc->getBytesNoCopy());
        bzero(tblVa, 0x4000);
        auto *l1     = reinterpret_cast<uint64_t *>(tblVa + 0x0000);
        auto *l2     = reinterpret_cast<uint64_t *>(tblVa + 0x1000);
        auto *l2Smem = reinterpret_cast<uint64_t *>(tblVa + 0x2000);
        auto *l3Dma  = reinterpret_cast<uint64_t *>(tblVa + 0x3000);
        l1Pa                     = tblPa + 0x0000ULL;
        const uint64_t l2Pa      = tblPa + 0x1000ULL;
        const uint64_t l2SmemPa  = tblPa + 0x2000ULL;
        const uint64_t l3DmaPa   = tblPa + 0x3000ULL;

        /* L3 for 0x20000000..0x201fffff: 4 KiB pages, WB-RWA ISH, NS=1, AP=RW, AF=1, nG=1, UXN|PXN (0xf63). */
        const uint32_t dmaPages = (kDmaUsedBytes + 4095u) / 4096u;
        for (uint32_t pg = 0; pg < dmaPages; ++pg) {
            const uint64_t pa = (gDmaPhys + (uint64_t)pg * 4096ULL) & ~0xfffULL;
            l3Dma[pg] = pa | (3ULL << 53) | 0xf63ULL;
        }
        /* L2 for 0..1 GiB: IMEM 2 MiB @ 0x14600000 (NC AttrIdx=1 -> 0xf65) + L3 DMA pool @ 0x20000000 (idx 256). */
        l2[0x14600000u >> 21] = 0x14600000ULL | (3ULL << 53) | 0xf65ULL;
        l2[gDmaIovaPool >> 21] = l3DmaPa | 3ULL | (1ULL << 63);
        /* L2 for 2..3 GiB (0x80000000..0xbfffffff): ONLY SMEM 0x81c00000..0x81ffffff (indices 14, 15, NC). */
        l2Smem[14] = 0x81c00000ULL | (3ULL << 53) | 0xf65ULL;
        l2Smem[15] = 0x81e00000ULL | (3ULL << 53) | 0xf65ULL;
        /* L1 (T0SZ=32 -> 4 entries of 1 GiB): L1[0] + L1[2]; L1[1] and L1[3] (TZ/Gunyah 0xd8000000+) UNMAPPED. */
        l1[0] = l2Pa | 3ULL | (1ULL << 63);
        l1[2] = l2SmemPa | 3ULL | (1ULL << 63);
        cleanDcache(tblVa, 0x4000);

        unsigned asid = 0x4700u + bank;
        for (unsigned cand = 0; cand < 32u; ++cand) {
            bool taken = false;
            for (unsigned i = 0; i < banks; ++i) {
                const uint32_t o = (pages + i) * 4096u;
                if (!(rd32(gSmmuW, o) & 1u)) continue;
                if ((rd32(gSmmuW, o + 0x24u) >> 16) == asid || (rd32(gSmmuW, o + 0x2cu) >> 16) == asid) {
                    taken = true;
                    break;
                }
            }
            if (!taken) break;
            asid++;
        }
        gSmmuAsid = asid;

        /* Exact Houji Wi-Fi cb=69 programming sequence: SCTLR=0 FIRST, then CBA2R/CBAR/TCR2/TCR/TTBR/MAIR/TLB/SCTLR=0x1127. */
        wr32(gSmmuW, cbOff + 0x00u, 0u);                                        /* SCTLR = 0 first (clear reset garbage!) */
        wr32(gSmmuW, 0x1800u + 4u * bank, 1u);                                  /* CBA2R: VA64 */
        wr32(gSmmuW, 0x1000u + 4u * bank, 0x1f300u);                            /* CBAR: S1 + S2 bypass */
        wr32(gSmmuW, cbOff + 0x10u, 0x38011u);                                  /* TCR2: OAS=1(36b) | AS=1(16b ASID) | SEP=7 */
        wr32(gSmmuW, cbOff + 0x30u, 0x00803520u);                               /* TCR: T0SZ=32, WB ISH, 4K, EPD1 */
        const uint64_t ttbr0 = l1Pa | ((uint64_t)asid << 48);
        wr32(gSmmuW, cbOff + 0x24u, (uint32_t)(ttbr0 >> 32));                   /* TTBR0 hi */
        wr32(gSmmuW, cbOff + 0x20u, (uint32_t)ttbr0);                           /* TTBR0 lo */
        wr32(gSmmuW, cbOff + 0x2cu, asid << 16);                                /* TTBR1 hi */
        wr32(gSmmuW, cbOff + 0x28u, 0u);                                        /* TTBR1 lo */
        wr32(gSmmuW, cbOff + 0x38u, 0x000044ffu);                               /* MAIR0: idx0=0xff WB, idx1=0x44 NC */
        wr32(gSmmuW, cbOff + 0x3cu, 0u);
        wr32(gSmmuW, cbOff + 0x610u, asid);                                     /* TLBIASID */
        wr32(gSmmuW, cbOff + 0x7f0u, 0u);                                       /* TLBSYNC */
        for (unsigned i = 0; i < 1000 && (rd32(gSmmuW, cbOff + 0x7f4u) & 1u); ++i) IODelay(10);
        wr32(gSmmuW, cbOff + 0x58u, rd32(gSmmuW, cbOff + 0x58u));               /* clear FSR */
        wr32(gSmmuW, cbOff + 0x00u, 0x1127u);                                   /* M|TRE|AFE|CFRE|HUPCF|ASIDPNE */
        if (!apMapped) {
            wr32(gSmmuW, 0xc00u + 4u * slotAp, 0x02000000u | bank);             /* PRIVCFG=UNPRIV | bank (exact Wi-Fi) */
            wr32(gSmmuW, 0x800u + 4u * slotAp, 0x80000000u | kIpaSidAp);
        }
        if (!ucMapped) {
            wr32(gSmmuW, 0xc00u + 4u * slotUc, 0x02000000u | bank);
            wr32(gSmmuW, 0x800u + 4u * slotUc, 0x80000000u | kIpaSidUc);
        }
    }

    gSmmuBank = bank;
    gSmmuPages = pages;
    gSmmuSlotAp = slotAp;
    gSmmuSlotUc = slotUc;
    const uint32_t rSmr   = rd32(gSmmuW, 0x800u + 4u * slotAp);
    const uint32_t rS2cr  = rd32(gSmmuW, 0xc00u + 4u * slotAp);
    const uint32_t rCbar  = rd32(gSmmuW, 0x1000u + 4u * bank);
    const uint32_t rCba2r = rd32(gSmmuW, 0x1800u + 4u * bank);
    const uint32_t rSctlr = rd32(gSmmuW, cbOff + 0x00u);
    const uint32_t rTcr2  = rd32(gSmmuW, cbOff + 0x10u);
    const uint32_t rTcr   = rd32(gSmmuW, cbOff + 0x30u);
    const uint64_t rTtbr0 = (uint64_t)rd32(gSmmuW, cbOff + 0x20u) | ((uint64_t)rd32(gSmmuW, cbOff + 0x24u) << 32);
    const uint32_t rMair0 = rd32(gSmmuW, cbOff + 0x38u);
    const uint32_t rFsr   = rd32(gSmmuW, cbOff + 0x58u);
    unmapMmio(gSmmuW);
    mapMmio(gSmmuCbW, kSmmuBase + cbOff, 0x1000ULL);
    IOLog("HOUJI IPA: SMMU ok mode=%s bank=%u slot=%u asid=0x%x smr=0x%x s2cr=0x%x cbar=0x%x cba2r=0x%x sctlr=0x%x tcr2=0x%x tcr=0x%x ttbr0=0x%llx mair0=0x%x fsr=0x%x\n",
          gSmmuBypass ? "bypass" : "s1-4k", bank, slotAp, gSmmuAsid,
          rSmr, rS2cr, rCbar, rCba2r, rSctlr, rTcr2, rTcr, (unsigned long long)rTtbr0, rMair0, rFsr);
    return 0;
}

/* ---------------- 2. GSI v5.0 Ring & Command Helpers ---------------- */
static inline uint64_t gsiTrePhys(ApChanIdx idx, uint32_t entry) {
    return gDmaIova + kApCh[idx].tre_off + (uint64_t)(entry % kApCh[idx].tre_count) * kGsiElementSize;
}
static inline uint8_t *gsiTreVirt(ApChanIdx idx, uint32_t entry) {
    return gDmaBase + kApCh[idx].tre_off + (uint64_t)(entry % kApCh[idx].tre_count) * kGsiElementSize;
}
static inline uint64_t gsiEvtPhys(ApChanIdx idx, uint32_t entry) {
    return gDmaIova + kApCh[idx].evt_off + (uint64_t)(entry % kApCh[idx].evt_count) * kGsiElementSize;
}
static inline uint8_t *gsiEvtVirt(ApChanIdx idx, uint32_t entry) {
    return gDmaBase + kApCh[idx].evt_off + (uint64_t)(entry % kApCh[idx].evt_count) * kGsiElementSize;
}

static inline uint64_t gsiEvtRpPhys(ApChanIdx idx) {
    return gDmaIova + kDmaEvtRpOff + (uint64_t)idx * 64ULL;
}
static inline uint64_t gsiEvtRpRead(ApChanIdx idx) {
    dmb_ish();
    return rdLe64(gDmaBase + kDmaEvtRpOff + (uint64_t)idx * 64u);
}

static inline void gsiRingChDoorbell(ApChanIdx idx) {
    dmb_ish();
    const uint64_t a = gsiTrePhys(idx, gTreIndex[idx]);
    wr32(gIpaGsiW, G_CH_C_DOORBELL_1 + kApCh[idx].ch_id * 8u, (uint32_t)(a >> 32));
    wr32(gIpaGsiW, G_CH_C_DOORBELL_0 + kApCh[idx].ch_id * 8u, (uint32_t)a);
}

static inline void gsiRingEvtDoorbell(ApChanIdx idx) {
    dmb_ish();
    const uint32_t prev = (gEvtIndex[idx] + kApCh[idx].evt_count - 1u) % kApCh[idx].evt_count;
    const uint64_t a = gsiEvtPhys(idx, prev);
    wr32(gIpaGsiW, G_EV_CH_E_DOORBELL_1 + kApCh[idx].ev_id * 8u, (uint32_t)(a >> 32));
    wr32(gIpaGsiW, G_EV_CH_E_DOORBELL_0 + kApCh[idx].ev_id * 8u, (uint32_t)a);
}

static void gsiDrainIrqs() {
    for (unsigned iter = 0; iter < 32; ++iter) {
        const uint32_t pending = rd32(gIpaGsiW, G_CNTXT_TYPE_IRQ);
        if (!pending) break;
        if (pending & kGsiIrqChCtrl) {
            const uint32_t m = rd32(gIpaGsiW, G_CNTXT_SRC_CH_IRQ);
            if (m) {
                wr32(gIpaGsiW, G_CNTXT_SRC_CH_IRQ_CLR, m);
                gGsiCmdDone = true;
            }
        }
        if (pending & kGsiIrqEvCtrl) {
            const uint32_t m = rd32(gIpaGsiW, G_CNTXT_SRC_EV_IRQ);
            if (m) {
                wr32(gIpaGsiW, G_CNTXT_SRC_EV_IRQ_CLR, m);
                gGsiCmdDone = true;
            }
        }
        if (pending & kGsiIrqGlobEe) {
            const uint32_t st = rd32(gIpaGsiW, G_CNTXT_GLOB_IRQ_STTS);
            if (st & kGsiGlobErrInt) {
                const uint32_t err = rd32(gIpaGsiW, G_ERROR_LOG);
                wr32(gIpaGsiW, G_ERROR_LOG, 0);
                wr32(gIpaGsiW, G_ERROR_LOG_CLR, ~0u);
                ++gGsiErrors;
                if (gGsiErrors <= 8) {
                    IOLog("HOUJI IPA: GSI global error=0x%08x (ee=%u type=%u idx=%u code=%u)\n",
                          err, (err >> 28) & 0xf, (err >> 24) & 0xf, (err >> 19) & 0x1f, (err >> 12) & 0xf);
                }
            }
            if (st) wr32(gIpaGsiW, G_CNTXT_GLOB_IRQ_CLR, st);
            if (st & kGsiGlobGpInt1) gGsiCmdDone = true;
        }
        if (pending & kGsiIrqIeob) {
            const uint32_t m = rd32(gIpaGsiW, G_CNTXT_SRC_IEOB_IRQ);
            if (m) wr32(gIpaGsiW, G_CNTXT_SRC_IEOB_IRQ_CLR, m);
        }
        const uint32_t gsiSt = rd32(gIpaGsiW, G_CNTXT_GSI_IRQ_STTS);
        if (gsiSt) wr32(gIpaGsiW, G_CNTXT_GSI_IRQ_CLR, gsiSt);
    }
}

static int gsiWaitCmd(uint32_t timeoutMs) {
    for (unsigned ms = 0; ms < timeoutMs; ++ms) {
        gsiDrainIrqs();
        if (gGsiCmdDone) return 0;
        IOSleep(1);
    }
    gsiDrainIrqs();
    return gGsiCmdDone ? 0 : -ETIMEDOUT;
}

static uint32_t gsiEvtState(uint8_t evId) {
    return (rd32(gIpaGsiW, G_EV_CH_E_CNTXT_0 + evId * 0x80u) >> 20) & 0xfu;
}
static uint32_t gsiChState(uint8_t chId) {
    return (rd32(gIpaGsiW, G_CH_C_CNTXT_0 + chId * 0x80u) >> 20) & 0xfu;
}

static int gsiAllocAndProgramEvent(ApChanIdx idx) {
    const ApChanSpec &s = kApCh[idx];
    const uint32_t cur = gsiEvtState(s.ev_id);
    if (cur != kGsiEvAllocated) {
        gGsiCmdDone = false;
        wr32(gIpaGsiW, G_EV_CH_CMD, (kGsiEvCmdAlloc << 24) | s.ev_id);
        int rc = gsiWaitCmd(50);
        if (rc || gsiEvtState(s.ev_id) != kGsiEvAllocated) {
            IOLog("HOUJI IPA: evt %u alloc failed rc=%d state=%u\n", s.ev_id, rc, gsiEvtState(s.ev_id));
            return rc ? rc : -EIO;
        }
    }
    const uint32_t base = s.ev_id * 0x80u;
    const uint64_t phys = gDmaIova + s.evt_off;
    /* EV_CH_E_CNTXT_0: CHTYPE=GPI(2), INTYPE=1 (IRQ), EE=0 (AP), ELEMENT_SIZE=16 << 24 */
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_0 + base, kGsiTypeGpi | (1u << 7) | (kGsiElementSize << 24));
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_1 + base, (uint32_t)s.evt_count * kGsiElementSize);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_2 + base, (uint32_t)phys);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_3 + base, (uint32_t)(phys >> 32));
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_8 + base, 16u | (1u << 16)); /* MODT=16, MODC=1 (stock ipam.ko) */
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_9 + base, 0u);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_10 + base, 0u);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_11 + base, 0u);
    const uint64_t rpPhys = gsiEvtRpPhys(idx);
    wrLe64(gDmaBase + kDmaEvtRpOff + (uint64_t)idx * 64u, phys);
    cleanDcache(gDmaBase + kDmaEvtRpOff + (uint64_t)idx * 64u, 64u);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_12 + base, (uint32_t)rpPhys);
    wr32(gIpaGsiW, G_EV_CH_E_CNTXT_13 + base, (uint32_t)(rpPhys >> 32));
    gEvtIndex[idx] = 0;
    gsiRingEvtDoorbell(idx);
    return 0;
}

static int gsiAllocAndProgramChannel(ApChanIdx idx) {
    const ApChanSpec &s = kApCh[idx];
    const uint32_t cur = gsiChState(s.ch_id);
    if (cur != kGsiChAllocated) {
        gGsiCmdDone = false;
        wr32(gIpaGsiW, G_CH_CMD, (kGsiChCmdAlloc << 24) | s.ch_id);
        int rc = gsiWaitCmd(50);
        if (rc || gsiChState(s.ch_id) != kGsiChAllocated) {
            IOLog("HOUJI IPA: ch %u alloc failed rc=%d state=%u\n", s.ch_id, rc, gsiChState(s.ch_id));
            return rc ? rc : -EIO;
        }
    }
    const uint32_t base = s.ch_id * 0x80u;
    const uint64_t phys = gDmaIova + s.tre_off;
    /* GSI v5.0+: ERINDEX is in CH_C_CNTXT_1[31:24], NOT CH_C_CNTXT_0! */
    uint32_t c0 = kGsiTypeGpi | (kGsiElementSize << 24);
    if (s.toward_ipa) c0 |= (1u << 7);
    wr32(gIpaGsiW, G_CH_C_CNTXT_0 + base, c0);
    wr32(gIpaGsiW, G_CH_C_CNTXT_1 + base, ((uint32_t)s.tre_count * kGsiElementSize) | ((uint32_t)s.ev_id << 24));
    wr32(gIpaGsiW, G_CH_C_CNTXT_2 + base, (uint32_t)phys);
    wr32(gIpaGsiW, G_CH_C_CNTXT_3 + base, (uint32_t)(phys >> 32));

    /* CH_C_QOS (stock gsim.ko v3.0): WRR_WEIGHT[3:0] | PREFETCH_MODE[13:10] | EMPTY_LVL[23:16] | USE_DB_ENG[24]. */
    const uint32_t qos = (uint32_t)(s.low_weight & 0xfu) |
                         ((uint32_t)(s.prefetch_mode & 0xfu) << 10) |
                         ((uint32_t)(s.empty_lvl & 0xffu) << 16) |
                         (1u << 24); /* USE_DB_ENG=1, DB_IN_BYTES=0 */
    wr32(gIpaGsiW, G_CH_C_QOS + base, qos);

    /* Stock Xiaomi 14 ipam.ko writes all zeros to CH_C_SCRATCH_0..3 for IPA hw_ver > 0xd (v5.5). */
    wr32(gIpaGsiW, G_CH_C_SCRATCH_0 + base, 0u);
    wr32(gIpaGsiW, G_CH_C_SCRATCH_1 + base, 0u);
    wr32(gIpaGsiW, G_CH_C_SCRATCH_2 + base, 0u);
    wr32(gIpaGsiW, G_CH_C_SCRATCH_3 + base, 0u);

    gTreIndex[idx] = 0;
    return 0;
}

static int gsiStartChannel(ApChanIdx idx) {
    const ApChanSpec &s = kApCh[idx];
    if (gsiChState(s.ch_id) == kGsiChStarted) return 0;
    gGsiCmdDone = false;
    wr32(gIpaGsiW, G_CH_CMD, (kGsiChCmdStart << 24) | s.ch_id);
    int rc = gsiWaitCmd(50);
    if (rc || gsiChState(s.ch_id) != kGsiChStarted) {
        IOLog("HOUJI IPA: ch %u start failed rc=%d state=%u\n", s.ch_id, rc, gsiChState(s.ch_id));
        return rc ? rc : -EIO;
    }
    const uint64_t ringBase = gDmaIova + s.tre_off;
    wr32(gIpaGsiW, G_CH_C_DOORBELL_1 + s.ch_id * 8u, (uint32_t)(ringBase >> 32));
    return 0;
}

/* ---------------- 3. Immediate Commands on AP_COMMAND_TX (ch 12) ---------------- */
struct ImmCmd {
    uint16_t opcode;
    uint8_t  payload[24];
};

static int gsiCommitImmCmds(const ImmCmd *cmds, uint32_t count) {
    if (!count || count > 16u) return -EINVAL;
    uint8_t *payBase = gDmaBase + kDmaCmdPayOff;
    uint64_t payPhys = gDmaIova + kDmaCmdPayOff;

    for (uint32_t i = 0; i < count; ++i) {
        uint8_t *p = payBase + i * 32u;
        memset(p, 0, 32u);
        memcpy(p, cmds[i].payload, 24u);
        uint8_t *tre = gsiTreVirt(CH_CMD_TX, gTreIndex[CH_CMD_TX]);
        wrLe64(tre + 0, payPhys + i * 32u);
        wrLe16(tre + 8, cmds[i].opcode);
        wrLe16(tre + 10, 0);
        uint32_t flags = (3u << 16); /* GSI_RE_IMMD_CMD */
        if (i + 1u < count) flags |= (1u << 0);     /* CHAIN */
        else flags |= (1u << 9) | (1u << 10);       /* IEOT | BEI on last TX TRE */
        wrLe32(tre + 12, flags);
        cleanDcache(tre, kGsiElementSize);
        gTreIndex[CH_CMD_TX]++;
    }
    cleanDcache(payBase, count * 32u);

    const uint32_t evId = kApCh[CH_CMD_TX].ev_id;
    const uint32_t evCount = kApCh[CH_CMD_TX].evt_count;
    const uint32_t evBaseLo = (uint32_t)(gDmaIova + kApCh[CH_CMD_TX].evt_off);
    const uint32_t before = gEvtIndex[CH_CMD_TX] % evCount;
    const bool trace = (++gImmCmdTrace <= 2u);
    if (trace) {
        const uint32_t cbase = kApCh[CH_CMD_TX].ch_id * 0x80u;
        const uint32_t ebase = evId * 0x80u;
        const uint8_t *t0 = gsiTreVirt(CH_CMD_TX, gTreIndex[CH_CMD_TX] - count);
        IOLog("HOUJI IPA: db-pre#%u n=%u op=0x%x db_val=0x%x ch0=0x%x ch1=0x%x ch2=0x%x ch3=0x%x qos=0x%x s2=0x%x s3=0x%x ev0=0x%x ev1=0x%x ev2=0x%x ev4=0x%x tre0=%016llx:%08x:%08x\n",
              gImmCmdTrace, count, cmds[0].opcode, (uint32_t)gsiTrePhys(CH_CMD_TX, gTreIndex[CH_CMD_TX]),
              rd32(gIpaGsiW, G_CH_C_CNTXT_0 + cbase), rd32(gIpaGsiW, G_CH_C_CNTXT_1 + cbase),
              rd32(gIpaGsiW, G_CH_C_CNTXT_2 + cbase), rd32(gIpaGsiW, G_CH_C_CNTXT_3 + cbase),
              rd32(gIpaGsiW, G_CH_C_QOS + cbase), rd32(gIpaGsiW, G_CH_C_SCRATCH_2 + cbase),
              rd32(gIpaGsiW, G_CH_C_SCRATCH_3 + cbase),
              rd32(gIpaGsiW, G_EV_CH_E_CNTXT_0 + ebase), rd32(gIpaGsiW, G_EV_CH_E_CNTXT_1 + ebase),
              rd32(gIpaGsiW, G_EV_CH_E_CNTXT_2 + ebase), rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + ebase),
              (unsigned long long)rdLe64(t0), rdLe32(t0 + 8), rdLe32(t0 + 12));
        native_ufs_flush_logs_now();
    }

    gsiRingChDoorbell(CH_CMD_TX);
    if (trace) {
        IOLog("HOUJI IPA: db-post#%u ev4=0x%x rp_ddr=0x%llx gsi_irq=0x%x smmu_fsr=0x%x\n",
              gImmCmdTrace, rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + evId * 0x80u),
              (unsigned long long)gsiEvtRpRead(CH_CMD_TX),
              rd32(gIpaGsiW, G_CNTXT_TYPE_IRQ), gSmmuCbW.va ? rd32(gSmmuCbW, 0x58u) : 0u);
        native_ufs_flush_logs_now();
    }

    for (unsigned ms = 0; ms < 100; ++ms) {
        gsiDrainIrqs();
        const uint32_t hw = rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + evId * 0x80u);
        const uint32_t cur = ((hw - evBaseLo) / kGsiElementSize) % evCount;
        if (cur != before) {
            dmb_ish();
            while (gEvtIndex[CH_CMD_TX] % evCount != cur) {
                gEvtIndex[CH_CMD_TX]++;
            }
            gsiRingEvtDoorbell(CH_CMD_TX);
            return 0;
        }
        IOSleep(1);
    }
    const uint32_t fsr = gSmmuCbW.va ? rd32(gSmmuCbW, 0x58u) : 0u;
    const uint32_t fsynr0 = gSmmuCbW.va ? rd32(gSmmuCbW, 0x68u) : 0u;
    const uint64_t far = gSmmuCbW.va ? ((uint64_t)rd32(gSmmuCbW, 0x60u) | ((uint64_t)rd32(gSmmuCbW, 0x64u) << 32)) : 0ULL;
    IOLog("HOUJI IPA: imm cmd timeout count=%u first_op=0x%x ch_st=%u gsi_err=%u ev_rp=0x%x fsr=0x%x fsynr0=0x%x far=0x%llx\n",
          count, cmds[0].opcode, gsiChState(kApCh[CH_CMD_TX].ch_id), gGsiErrors,
          rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + evId * 0x80u), fsr, fsynr0, (unsigned long long)far);
    native_ufs_flush_logs_now();
    return -ETIMEDOUT;
}

static ImmCmd makeHdrInitLocal(uint32_t localOff, uint16_t size, uint64_t sysAddr) {
    ImmCmd c = {};
    c.opcode = 0x09u; /* IPA_CMD_HDR_INIT_LOCAL */
    wrLe64(c.payload + 0, sysAddr);
    const uint32_t off = gMemOffset + localOff;
    const uint32_t flags = (uint32_t)(size & 0xfffu) | ((off & 0xffffu) << 12);
    wrLe32(c.payload + 8, flags);
    wrLe32(c.payload + 12, 0);
    return c;
}

static ImmCmd makeDmaSharedMem(uint32_t localOff, uint16_t size, uint64_t sysAddr) {
    ImmCmd c = {};
    c.opcode = 0x13u; /* IPA_CMD_DMA_SHARED_MEM (v4.0+: skip_clear=0, clear_opt=0 in opcode) */
    wrLe16(c.payload + 0, 0);
    wrLe16(c.payload + 2, size);
    wrLe16(c.payload + 4, (uint16_t)(gMemOffset + localOff));
    wrLe16(c.payload + 6, 0); /* direction = 0 (toward IPA) */
    wrLe64(c.payload + 8, sysAddr);
    return c;
}

static ImmCmd makeTableInit(uint16_t opcode, uint16_t nhashSize, uint32_t nhashOff, uint64_t nhashAddr,
                            uint16_t hashSize, uint32_t hashOff, uint64_t hashAddr) {
    ImmCmd c = {};
    c.opcode = opcode;
    uint64_t flags = ((uint64_t)(nhashSize & 0xfffu) << 28) |
                     ((uint64_t)((gMemOffset + nhashOff) & 0xffffu) << 40);
    if (hashSize) {
        flags |= (uint64_t)(hashSize & 0xfffu) |
                 ((uint64_t)((gMemOffset + hashOff) & 0xffffu) << 12);
        wrLe64(c.payload + 0, hashAddr);
    }
    wrLe64(c.payload + 8, flags);
    wrLe64(c.payload + 16, nhashAddr);
    return c;
}

/* ---------------- 4. IPA v5.5 Endpoint & Hardware Configuration ---------------- */
static void configResourceLimitsV55() {
    struct Lim { uint8_t min, max; };
    /* ipa_data-v5.5.c: 5 SRC resource types x 6 groups (UL, DL, UN2, UN3, URLLC, U_RX_QC). */
    static const Lim src[5][6] = {
        { {3, 9}, {4, 10}, {0, 0}, {0, 0}, {1, 63}, {0, 63} },  /* PKT_CONTEXTS */
        { {9, 9}, {12, 12}, {0, 0}, {0, 0}, {10, 10}, {0, 0} }, /* DESCRIPTOR_LISTS */
        { {9, 9}, {24, 24}, {0, 0}, {0, 0}, {20, 20}, {0, 0} }, /* DESCRIPTOR_BUFF */
        { {0, 63}, {0, 63}, {0, 0}, {0, 0}, {1, 63}, {0, 63} }, /* HPS_DMARS */
        { {22, 22}, {16, 16}, {0, 0}, {0, 0}, {16, 16}, {0, 0} },/* ACK_ENTRIES */
    };
    /* 3 DST resource types x 7 groups (UL, DL, UN2, UN3, UN4, UC, DRB_IP). */
    static const Lim dst[3][8] = {
        { {6, 6}, {5, 5}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {39, 39}, {0, 0} }, /* DATA_SECTORS */
        { {0, 3}, {0, 3}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},   {0, 0} }, /* DPS_DMARS */
        { {0, 63}, {0, 63}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0} }, /* ULSO_SEGMENTS */
    };
    auto packPair = [](Lim x, Lim y) -> uint32_t {
        return (uint32_t)(x.min & 0x3fu) | ((uint32_t)(x.max & 0x3fu) << 8) |
               ((uint32_t)(y.min & 0x3fu) << 16) | ((uint32_t)(y.max & 0x3fu) << 24);
    };
    for (uint32_t t = 0; t < 5; ++t) {
        wr32(gIpaRegW, R_SRC_RSRC_GRP_BASE + t * 0x20u + 0x0u, packPair(src[t][0], src[t][1]));
        wr32(gIpaRegW, R_SRC_RSRC_GRP_BASE + t * 0x20u + 0x4u, packPair(src[t][2], src[t][3]));
        wr32(gIpaRegW, R_SRC_RSRC_GRP_BASE + t * 0x20u + 0x8u, packPair(src[t][4], src[t][5]));
    }
    for (uint32_t t = 0; t < 3; ++t) {
        wr32(gIpaRegW, R_DST_RSRC_GRP_BASE + t * 0x20u + 0x0u, packPair(dst[t][0], dst[t][1]));
        wr32(gIpaRegW, R_DST_RSRC_GRP_BASE + t * 0x20u + 0x4u, packPair(dst[t][2], dst[t][3]));
        wr32(gIpaRegW, R_DST_RSRC_GRP_BASE + t * 0x20u + 0x8u, packPair(dst[t][4], dst[t][5]));
        wr32(gIpaRegW, R_DST_RSRC_GRP_BASE + t * 0x20u + 0xcu, packPair(dst[t][6], dst[t][7]));
    }
}

static void configApEndpointsV55() {
    auto epOff = [](uint32_t reg, uint32_t ep) { return reg + ep * 0x80u; };

    /* 1. AP_COMMAND_TX (ep 14): DMA -> AP_LAN_RX (16), rsrc_grp=0, SEQ_DMA (0). */
    {
        constexpr uint32_t ep = HOUJI_IPA_EP_AP_COMMAND_TX;
        wr32(gIpaRegW, epOff(R_ENDP_INIT_CFG, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_NAT, ep), 0u); /* BYPASS */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_EXT, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_MODE, ep), 3u | (HOUJI_IPA_EP_AP_LAN_RX << 4)); /* IPA_DMA -> ep 16 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_AGGR, ep), 0u); /* BYPASS_AGGR */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_DEAGGR, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_RSRC_GRP, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_SEQ, ep), 0x00u); /* IPA_SEQ_DMA */
        wr32(gIpaRegW, epOff(R_ENDP_STATUS, ep), 0u);
    }

    /* 2. AP_LAN_RX (ep 16): aggr=1 (5 KB, 500us), status_en=1, pad_align=2, rsrc_grp=0. */
    {
        constexpr uint32_t ep = HOUJI_IPA_EP_AP_LAN_RX;
        wr32(gIpaRegW, epOff(R_ENDP_INIT_CFG, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_EXT, ep), (2u << 10)); /* pad_align=2 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_META_MASK, ep), 0u);
        /* AGGR_EN=1 (ENABLE_AGGR), AGGR_TYPE=4 (GENERIC), BYTE_LIMIT=5 KB (<<5), TIME_LIMIT=5*100us (<<12), GRAN=0 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_AGGR, ep), 1u | (4u << 2) | (5u << 5) | (5u << 12));
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HOL_BLOCK_EN, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_RSRC_GRP, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_STATUS, ep), 1u); /* STATUS_EN=1 */
    }

    /* 3. AP_MODEM_TX (ep 2): QMAPv5 (hdr_len=8), CS_OFFLOAD_INLINE (1, off=1), status->MODEM_AP_RX(21), SEQ=0x04. */
    {
        constexpr uint32_t ep = HOUJI_IPA_EP_AP_MODEM_TX;
        wr32(gIpaRegW, epOff(R_ENDP_INIT_CFG, ep), (1u << 1) | (1u << 3)); /* CS_OFFLOAD_INLINE, offset=4B/4=1 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_NAT, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR, ep), 8u | (1u << 6)); /* HDR_LEN=8 (MAP+V5CSUM), OFST_META_VALID=1 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_EXT, ep), 1u);         /* HDR_ENDIANNESS=1 (BE) */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_MODE, ep), 0u);            /* IPA_BASIC */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_AGGR, ep), 0u);            /* BYPASS_AGGR */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_DEAGGR, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_RSRC_GRP, ep), 0u);        /* SRC_UL */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_SEQ, ep), 0x04u);          /* IPA_SEQ_2_PASS_SKIP_LAST_UC */
        wr32(gIpaRegW, epOff(R_ENDP_STATUS, ep), 1u | (HOUJI_IPA_EP_MODEM_AP_RX << 1));
    }

    /* 4. AP_MODEM_RX (ep 23): QMAPv5 (hdr_len=8), CS_OFFLOAD_INLINE (1), aggr=1 (5 KB, 500us, SW_EOF), rsrc_grp=1. */
    {
        constexpr uint32_t ep = HOUJI_IPA_EP_AP_MODEM_RX;
        wr32(gIpaRegW, epOff(R_ENDP_INIT_CFG, ep), (1u << 1)); /* CS_OFFLOAD_INLINE */
        /* HDR_LEN=8, OFST_META_VALID(6), OFST_META=1 (mux_id, <<7), OFST_PKT_SIZE_VALID(19), OFST_PKT_SIZE=2 (<<20) */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR, ep), 8u | (1u << 6) | (1u << 7) | (1u << 19) | (2u << 20));
        /* HDR_ENDIANNESS(0) | TOTAL_LEN_OR_PAD_VALID(1) | PAYLOAD_LEN_INC_PADDING(3) */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_EXT, ep), 1u | (1u << 1) | (1u << 3));
        /* cpu_to_be32(0x000000ff) = 0xff000000 */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HDR_META_MASK, ep), 0xff000000u);
        /* AGGR_EN=1, AGGR_TYPE=4 (GENERIC), BYTE_LIMIT=5 KB, TIME_LIMIT=5*100us, SW_EOF_ACTIVE(23) */
        wr32(gIpaRegW, epOff(R_ENDP_INIT_AGGR, ep), 1u | (4u << 2) | (5u << 5) | (5u << 12) | (1u << 23));
        wr32(gIpaRegW, epOff(R_ENDP_INIT_HOL_BLOCK_EN, ep), 0u);
        wr32(gIpaRegW, epOff(R_ENDP_INIT_RSRC_GRP, ep), 1u); /* DST_DL */
        wr32(gIpaRegW, epOff(R_ENDP_STATUS, ep), 0u);
    }
}

/* ---------------- 5. RX Buffer Posting & Polling ---------------- */
static void postRxBuf(ApChanIdx idx, uint32_t bufOff, uint32_t bufIndex) {
    const uint64_t phys = gDmaIova + bufOff + (uint64_t)bufIndex * kRxBufSize;
    uint8_t *tre = gsiTreVirt(idx, gTreIndex[idx]);
    wrLe64(tre + 0, phys);
    wrLe16(tre + 8, (uint16_t)kRxBufSize);
    wrLe16(tre + 10, 0);
    wrLe32(tre + 12, (2u << 16) | (1u << 9)); /* GSI_RE_XFER | IEOT */
    gTreIndex[idx]++;
}

static void handleModemRxBuffer(const uint8_t *buf, uint32_t totalLen) {
    uint32_t pos = 0;
    while (pos + 4u <= totalLen) {
        const uint8_t flags = buf[pos + 0];
        const uint8_t muxId = buf[pos + 1];
        const uint16_t pktLen = (uint16_t)(((uint16_t)buf[pos + 2] << 8) | buf[pos + 3]);
        if (!pktLen) break;

        if (flags & 0x80u) {
            /* QMAP command frame: skip */
            const uint32_t frame = 4u + pktLen;
            if (pos + frame > totalLen) break;
            pos += frame;
            continue;
        }

        uint32_t hdrLen = 4u;
        uint32_t trailerLen = 0u;
        if (gQmapVer == 5) {
            if (!(flags & 0x40u)) {
                ++gModemRxDrops;
                break;
            }
            hdrLen = 8u; /* 4B MAP header + 4B MAPv5 csum header */
        } else if (gQmapVer == 4) {
            trailerLen = 8u; /* 8B MAPv4 DL csum trailer */
        }

        const uint32_t frame = hdrLen + pktLen + trailerLen;
        if (pos + frame > totalLen) {
            ++gModemRxDrops;
            break;
        }
        const uint32_t pad = flags & 0x3fu;
        if (pad < pktLen) {
            const uint8_t *ip = buf + pos + hdrLen;
            const uint32_t ipLen = pktLen - pad;
            const uint32_t ipVer = ipLen ? (uint32_t)(ip[0] >> 4) : 0u;
            ++gModemRxIpPkts;
            if (gRxCb && (ipVer == 4u || ipVer == 6u)) {
                gRxCb(muxId, ip, ipLen, ipVer);
            }
        }
        pos += frame;
    }
}

static void pollRxChannel(ApChanIdx idx, uint32_t bufOff, uint32_t bufCount, uint32_t &posted, bool isModem) {
    const uint32_t evId = kApCh[idx].ev_id;
    const uint32_t evCount = kApCh[idx].evt_count;
    const uint32_t evBaseLo = (uint32_t)(gDmaIova + kApCh[idx].evt_off);
    const uint32_t hw = rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + evId * 0x80u);
    const uint32_t cur = ((hw - evBaseLo) / kGsiElementSize) % evCount;
    if (cur == gEvtIndex[idx] % evCount) return;

    dmb_ish();
    uint32_t reposted = 0;
    while (gEvtIndex[idx] % evCount != cur) {
        const uint8_t *ev = gsiEvtVirt(idx, gEvtIndex[idx]);
        const uint16_t rxLen = rdLe16(ev + 8);
        const uint32_t slot = posted % bufCount;
        posted++;
        if (isModem) {
            ++gModemRxPkts;
            if (rxLen > 0 && rxLen <= kRxBufSize) {
                handleModemRxBuffer(gDmaBase + bufOff + (uint64_t)slot * kRxBufSize, rxLen);
            }
        } else {
            ++gLanRxPkts;
        }
        postRxBuf(idx, bufOff, slot);
        ++reposted;
        gEvtIndex[idx]++;
    }
    gsiRingEvtDoorbell(idx);
    if (reposted) gsiRingChDoorbell(idx);
}

static void pollModemTx() {
    const uint32_t evId = kApCh[CH_MODEM_TX].ev_id;
    const uint32_t evCount = kApCh[CH_MODEM_TX].evt_count;
    const uint32_t evBaseLo = (uint32_t)(gDmaIova + kApCh[CH_MODEM_TX].evt_off);
    const uint32_t hw = rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + evId * 0x80u);
    const uint32_t cur = ((hw - evBaseLo) / kGsiElementSize) % evCount;
    if (cur == gEvtIndex[CH_MODEM_TX] % evCount) return;

    dmb_ish();
    const uint32_t treBaseLo = (uint32_t)(gDmaIova + kApCh[CH_MODEM_TX].tre_off);
    const uint32_t treCount = kApCh[CH_MODEM_TX].tre_count;
    while (gEvtIndex[CH_MODEM_TX] % evCount != cur) {
        const uint8_t *ev = gsiEvtVirt(CH_MODEM_TX, gEvtIndex[CH_MODEM_TX]);
        const uint32_t xferLo = (uint32_t)rdLe64(ev + 0);
        const uint32_t treIdx = ((xferLo - treBaseLo) / kGsiElementSize) % treCount;
        const uint32_t oldest = (gTreIndex[CH_MODEM_TX] - gModemTxOut) % treCount;
        const uint32_t done = (treIdx + treCount - oldest) % treCount + 1u;
        if (done <= gModemTxOut) gModemTxOut -= done;
        gEvtIndex[CH_MODEM_TX]++;
    }
    gsiRingEvtDoorbell(CH_MODEM_TX);
}

/* ---------------- 6. IPA QMI Handshake (service 0x31) ---------------- */
struct QmiBuf {
    uint8_t *p;
    size_t   room, len;
};
static void qbPut(QmiBuf &b, const void *src, size_t n) {
    if (b.len + n <= b.room) memcpy(b.p + b.len, src, n);
    b.len += n;
}
static void qbU8(QmiBuf &b, uint8_t v) { qbPut(b, &v, 1); }
static void qbU16(QmiBuf &b, uint16_t v) { uint8_t x[2]; wrLe16(x, v); qbPut(b, x, 2); }
static void qbU32(QmiBuf &b, uint32_t v) { uint8_t x[4]; wrLe32(x, v); qbPut(b, x, 4); }
static void qbTlvU8(QmiBuf &b, uint8_t t, uint8_t v) { qbU8(b, t); qbU16(b, 1); qbU8(b, v); }
static void qbTlvU32(QmiBuf &b, uint8_t t, uint32_t v) { qbU8(b, t); qbU16(b, 4); qbU32(b, v); }
static void qbTlvPair(QmiBuf &b, uint8_t t, uint32_t a, uint32_t c) { qbU8(b, t); qbU16(b, 8); qbU32(b, a); qbU32(b, c); }

static size_t buildInitDriverReq(uint8_t *out, size_t room, uint16_t txn) {
    QmiBuf b = { out, room, 0 };
    qbU8(b, 0x00u); /* QMI_REQUEST */
    qbU16(b, txn);
    qbU16(b, kQmiInitDriver);
    qbU16(b, 0u);

    /* Exact TLV set & order from Linux ipa_qmi.c / ipa_qmi_msg.c for IPA v5.5. */
    qbTlvU32(b, 0x10, 3u); /* IPA_QMI_PLATFORM_TYPE_MSM_ANDROID */
    qbTlvPair(b, 0x11, gMemOffset + kMemV55[M_MODEM_HEADER].offset,
              gMemOffset + kMemV55[M_MODEM_HEADER].offset + kMemV55[M_MODEM_HEADER].size - 1u);
    qbTlvPair(b, 0x12, gMemOffset + kMemV55[M_V4_ROUTE].offset, kModemRouteCount - 1u);
    qbTlvPair(b, 0x13, gMemOffset + kMemV55[M_V6_ROUTE].offset, kModemRouteCount - 1u);
    qbTlvU32(b, 0x14, gMemOffset + kMemV55[M_V4_FILTER].offset);
    qbTlvU32(b, 0x15, gMemOffset + kMemV55[M_V6_FILTER].offset);
    qbTlvPair(b, 0x16, gMemOffset + kMemV55[M_MODEM].offset, kMemV55[M_MODEM].size);
    qbTlvU32(b, 0x17, HOUJI_IPA_EP_AP_MODEM_RX); /* 23 */
    qbTlvU8(b, 0x18, gUcLoaded ? 1u : 0u);       /* skip_uc_load */
    qbTlvPair(b, 0x19, gMemOffset + kMemV55[M_MODEM_PROC_CTX].offset,
              gMemOffset + kMemV55[M_MODEM_PROC_CTX].offset + kMemV55[M_MODEM_PROC_CTX].size - 1u);
    qbTlvPair(b, 0x1b, gMemOffset + kMemV55[M_V4_ROUTE_HASHED].offset, kModemRouteCount - 1u);
    qbTlvPair(b, 0x1c, gMemOffset + kMemV55[M_V6_ROUTE_HASHED].offset, kModemRouteCount - 1u);
    qbTlvU32(b, 0x1d, gMemOffset + kMemV55[M_V4_FILTER_HASHED].offset);
    qbTlvU32(b, 0x1e, gMemOffset + kMemV55[M_V6_FILTER_HASHED].offset);
    qbTlvU32(b, 0x1f, gMemOffset + kMemV55[M_STATS_QUOTA_MODEM].offset);
    qbTlvU32(b, 0x20, gMemOffset + kMemV55[M_STATS_QUOTA_MODEM].size);
    qbTlvU32(b, 0x21, gMemOffset + kMemV55[M_STATS_DROP].offset);
    qbTlvU32(b, 0x22, gMemOffset + kMemV55[M_STATS_DROP].size);

    if (b.len > b.room || b.len < 7u) return 0;
    wrLe16(out + 5, (uint16_t)(b.len - 7u));
    return b.len;
}

static size_t buildSimpleQmi(uint8_t *out, size_t room, uint8_t type, uint16_t txn, uint16_t msgId) {
    if (room < 14u) return 0;
    out[0] = type;
    wrLe16(out + 1, txn);
    wrLe16(out + 3, msgId);
    wrLe16(out + 5, 7u);
    out[7] = 0x02u; /* QMI result TLV */
    wrLe16(out + 8, 4u);
    wrLe16(out + 10, 0u); /* SUCCESS */
    wrLe16(out + 12, 0u); /* ERR_NONE */
    return 14u;
}

static void maybeSendInitDriver() {
    if (!gSetupOk || !gModemServerKnown || gInitDriverSent || !gQmiSend) return;
    uint8_t buf[256];
    const size_t n = buildInitDriverReq(buf, sizeof buf, gInitTxn++);
    if (!n) return;
    const int rc = gQmiSend(gQmiCtx, 1, gModemNode, gModemPort, buf, (uint32_t)n);
    IOLog("HOUJI IPA: QMI INIT_DRIVER -> %u:0x%x bytes=%u rc=%d\n", gModemNode, gModemPort, (unsigned)n, rc);
    if (!rc) gInitDriverSent = true;
}

static void openModemDataChannels() {
    if (gModemChannelsOpen || !gSetupOk) return;
    int rc = gsiStartChannel(CH_MODEM_TX);
    if (rc) {
        IOLog("HOUJI IPA: MODEM_TX start failed rc=%d\n", rc);
        return;
    }
    rc = gsiStartChannel(CH_MODEM_RX);
    if (rc) {
        IOLog("HOUJI IPA: MODEM_RX start failed rc=%d\n", rc);
        return;
    }
    gModemRxPosted = 0;
    for (uint32_t i = 0; i < kModemRxBufCount; ++i) {
        postRxBuf(CH_MODEM_RX, kDmaModemRxOff, i);
    }
    gsiRingChDoorbell(CH_MODEM_RX);
    gModemChannelsOpen = true;
    IOLog("HOUJI IPA: MODEM DATA CHANNELS OPEN! tx_ch=%u(ep%u) rx_ch=%u(ep%u) rx_bufs=%u\n",
          kApCh[CH_MODEM_TX].ch_id, kApCh[CH_MODEM_TX].ep_id,
          kApCh[CH_MODEM_RX].ch_id, kApCh[CH_MODEM_RX].ep_id, kModemRxBufCount);
}

static void stepHandshake() {
    if (!gModemReady || !gUcReady) return;
    if (gIndRequested && !gIndSent && gQmiSend) {
        uint8_t ind[16];
        const size_t n = buildSimpleQmi(ind, sizeof ind, 0x04u, gInitTxn++, kQmiInitComplete);
        const int rc = gQmiSend(gQmiCtx, 0, gPeerNode, gPeerPort, ind, (uint32_t)n);
        IOLog("HOUJI IPA: QMI INIT_COMPLETE ind -> %u:0x%x rc=%d\n", gPeerNode, gPeerPort, rc);
        if (!rc) gIndSent = true;
    }
    if (gIndSent) {
        openModemDataChannels();
    }
}

static void pollIpaUcIrqs() {
    if (!gConfigured) return;
    const uint32_t st = rd32(gIpaRegW, R_IPA_IRQ_STTS);
    if (!st) return;
    wr32(gIpaRegW, R_IPA_IRQ_CLR, st);
    if (st & kIpaIrqUc1) {
        /* IPA_MEM_UC_SHARED offset 12 is u8 response (1 = INIT_COMPLETED). */
        const uint32_t off = gMemOffset + kMemV55[M_UC_SHARED].offset;
        const uint8_t rsp = gIpaSharedW.va[off + 12];
        const uint16_t ver = (uint16_t)gIpaSharedW.va[off + 36] | ((uint16_t)gIpaSharedW.va[off + 37] << 8);
        if (rsp == 1u) gUcLoaded = true;
        IOLog("HOUJI IPA: uC IRQ st=0x%x rsp=%u iface_ver=0x%x loaded=%d\n", st, rsp, ver, gUcLoaded ? 1 : 0);
    } else if (st & kIpaIrqUc0) {
        const uint32_t off = gMemOffset + kMemV55[M_UC_SHARED].offset;
        const uint8_t ev = gIpaSharedW.va[off + 20];
        if (ev != 2u) { /* ignore LOG_INFO(2) */
            IOLog("HOUJI IPA: uC event=%u st=0x%x\n", ev, st);
        }
    }
}

} // namespace

/* ---------------- Public C API ---------------- */
extern "C" int houji_ipa_prepare_smmu(HoujiIpaQmiSendFn send_fn, void *send_ctx) {
    gQmiSend = send_fn;
    gQmiCtx = send_ctx;
    if (!gDmaDesc) {
        gDmaDesc = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kDmaAllocBytes, 4096);
        if (!gDmaDesc || gDmaDesc->prepare() != kIOReturnSuccess) {
            IOLog("HOUJI IPA: DMA alloc (%u B) failed\n", kDmaAllocBytes);
            return -ENOMEM;
        }
        IOByteCount contig = 0;
        const uint64_t rawPhys = gDmaDesc->getPhysicalSegment(0, &contig, 0);
        if (!rawPhys || contig < kDmaAllocBytes) {
            IOLog("HOUJI IPA: DMA not contiguous (got %llu/%u)\n", (unsigned long long)contig, kDmaAllocBytes);
            return -ENOMEM;
        }
        const uint64_t alignPad = (0x10000ULL - (rawPhys & 0xffffULL)) & 0xffffULL;
        gDmaPhys = rawPhys + alignPad;
        gDmaBase = static_cast<uint8_t *>(gDmaDesc->getBytesNoCopy()) + alignPad;
        bzero(gDmaBase, kDmaUsedBytes);
        cleanDcache(gDmaBase, kDmaUsedBytes);
    }
    int rc = configureIpaSmmu();
    if (rc) return rc;
    IOLog("HOUJI IPA: pre-PAS15 ready dma_phys=0x%llx iova=0x%llx\n",
          (unsigned long long)gDmaPhys, (unsigned long long)gDmaIova);
    return 0;
}

extern "C" int houji_ipa_config(void) {
    if (gConfigured) return 0;
    if (!mapMmio(gIpaRegW, kIpaRegBase, kIpaRegSize) ||
        !mapMmio(gIpaSharedW, kIpaSharedBase, kIpaSharedSize) ||
        !mapMmio(gIpaGsiW, kIpaGsiBase, kIpaGsiSize)) {
        IOLog("HOUJI IPA: MMIO map failed reg=%d sh=%d gsi=%d\n",
              gIpaRegW.va != nullptr, gIpaSharedW.va != nullptr, gIpaGsiW.va != nullptr);
        return -ENOMEM;
    }

    {
        MmWindow smmuChk = {};
        if (mapMmio(smmuChk, kSmmuBase, 0x2000ULL)) {
            const uint32_t gfsr = rd32(smmuChk, 0x48u);
            const uint32_t smrAp = (gSmmuSlotAp != 0xffffffffu) ? rd32(smmuChk, 0x800u + 4u * gSmmuSlotAp) : 0u;
            const uint32_t s2crAp = (gSmmuSlotAp != 0xffffffffu) ? rd32(smmuChk, 0xc00u + 4u * gSmmuSlotAp) : 0u;
            const uint32_t cbar = (gSmmuBank != 0xffffffffu) ? rd32(smmuChk, 0x1000u + 4u * gSmmuBank) : 0u;
            const uint32_t sctlr = gSmmuCbW.va ? rd32(gSmmuCbW, 0x00u) : 0u;
            const uint32_t fsr = gSmmuCbW.va ? rd32(gSmmuCbW, 0x58u) : 0u;
            IOLog("HOUJI IPA: cfg1 mmio mapped smmu gfsr=0x%x smr=0x%x s2cr=0x%x cbar=0x%x sctlr=0x%x fsr=0x%x\n",
                  gfsr, smrAp, s2crAp, cbar, sctlr, fsr);
            unmapMmio(smmuChk);
        } else {
            IOLog("HOUJI IPA: cfg1 mmio mapped\n");
        }
        native_ufs_flush_logs_now();
    }
    /* ipa_hardware_config (v5.5) - runs BEFORE PAS 15 (matching Linux ipa_probe) once IP0/BCMs are on. */
    const uint32_t flv = rd32(gIpaRegW, R_FLAVOR_0);
    uint32_t comp = rd32(gIpaRegW, R_COMP_CFG);
    IOLog("HOUJI IPA: cfg2 flavor0=0x%x comp=0x%x\n", flv, comp); native_ufs_flush_logs_now();
    if (!flv || flv == 0xffffffffu || comp == 0xffffffffu) {
        IOLog("HOUJI IPA: cfg2 regs unavailable pre-PAS15, deferring\n");
        native_ufs_flush_logs_now();
        return -EAGAIN;
    }
    comp |= (1u << 7) | (1u << 8); /* GSI_MULTI_INORDER_RD_DIS | GSI_MULTI_INORDER_WR_DIS */
    wr32(gIpaRegW, R_COMP_CFG, comp);
    wr32(gIpaRegW, R_QSB_MAX_WRITES, 0u);
    wr32(gIpaRegW, R_QSB_MAX_READS, 12u | (8u << 4)); /* DDR=12, PCIe=8 */

    /* ipa_qtime_config (v5.5) */
    wr32(gIpaRegW, R_TIMERS_XO_CLK_DIV_CFG, 0u);
    wr32(gIpaRegW, R_QTIME_TIMESTAMP_CFG, (14u << 8) | (24u << 16));
    wr32(gIpaRegW, R_TIMERS_PULSE_GRAN_CFG, (3u << 0) | (4u << 3) | (5u << 6) | (5u << 9));
    wr32(gIpaRegW, R_TIMERS_XO_CLK_DIV_CFG, 191u);
    wr32(gIpaRegW, R_TIMERS_XO_CLK_DIV_CFG, 191u | (1u << 31));

    /* Dynamic clock division */
    wr32(gIpaRegW, R_IDLE_INDICATION_CFG, 256u);

    /* ipa_mem_config: read SHARED_MEM_SIZE and write canaries */
    const uint32_t sm = rd32(gIpaRegW, R_SHARED_MEM_SIZE);
    IOLog("HOUJI IPA: cfg3 sm=0x%x\n", sm); native_ufs_flush_logs_now();
    gMemOffset = (sm >> 16) * 8u;
    gMemSize   = (sm & 0xffffu) * 8u;
    if (!gMemSize || gMemOffset + kMemV55[M_PDN_CONFIG].offset + kMemV55[M_PDN_CONFIG].size > kIpaSharedSize) {
        IOLog("HOUJI IPA: bad SRAM layout offset=0x%x size=0x%x\n", gMemOffset, gMemSize);
        return -EINVAL;
    }
    for (unsigned i = 0; i < M_COUNT; ++i) {
        for (unsigned c = 1; c <= kMemV55[i].canaries; ++c) {
            const uint32_t at = gMemOffset + kMemV55[i].offset - 4u * c;
            wr32(gIpaSharedW, at, 0xdeadbeefu);
        }
    }

    /* ipa_interrupt_config + ipa_uc_config */
    wr32(gIpaRegW, R_IPA_IRQ_EN, 0u);
    wr32(gIpaRegW, R_IPA_IRQ_CLR, ~0u);
    wr32(gIpaRegW, R_IRQ_SUSPEND_EN, 0u);
    wr32(gIpaRegW, R_IRQ_SUSPEND_CLR, ~0u);
    wr32(gIpaRegW, R_IPA_IRQ_EN, kIpaIrqUc0 | kIpaIrqUc1);

    /* ipa_table_config: zero filter & router cache cfg registers */
    static const uint32_t kFilterEps[3] = { 2u, 12u, 15u };
    for (uint32_t ep : kFilterEps) wr32(gIpaRegW, R_ENDP_FILTER_CACHE_CFG + ep * 0x80u, 0u);
    for (uint32_t r = 0; r < kRouteCount; ++r) wr32(gIpaRegW, R_ENDP_ROUTER_CACHE_CFG + r * 0x80u, 0u);

    /* ipa_resource_config */
    configResourceLimitsV55();

    gConfigured = true;
    IOLog("HOUJI IPA: config ok flavor0=0x%x sram_off=0x%x sram_sz=0x%x dma_phys=0x%llx\n",
          rd32(gIpaRegW, R_FLAVOR_0), gMemOffset, gMemSize, (unsigned long long)gDmaPhys);
    return 0;
}

extern "C" int houji_ipa_config_and_setup(void) {
    int cfgRc = houji_ipa_config();
    if (cfgRc) return cfgRc;
    if (gSetupOk) return 0;

    /* 1. Wait for GSI_STATUS.ENABLED */
    uint32_t st = rd32(gIpaGsiW, G_GSI_STATUS);
    for (unsigned i = 0; i < 40 && !(st & 1u); ++i) {
        IOSleep(5);
        st = rd32(gIpaGsiW, G_GSI_STATUS);
    }
    if (!(st & 1u)) {
        IOLog("HOUJI IPA: GSI not enabled status=0x%x\n", st);
        return -EIO;
    }
    gGsiChannels = rd32(gIpaGsiW, G_HW_PARAM_2) & 0xffu;
    gGsiEvents   = rd32(gIpaGsiW, G_HW_PARAM_4) & 0xffu;

    /* 2. GSI IRQ masks (polling mode, unmask type/src so status bits latch cleanly) */
    wr32(gIpaGsiW, G_CNTXT_TYPE_IRQ_MSK, 0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_CH_IRQ_MSK, 0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_EV_IRQ_MSK, 0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_IEOB_IRQ_MSK, 0u);
    wr32(gIpaGsiW, G_CNTXT_GLOB_IRQ_EN, 0u);
    wr32(gIpaGsiW, G_CNTXT_GSI_IRQ_EN, 0u);
    wr32(gIpaGsiW, G_INTER_EE_SRC_CH_IRQ_MSK, 0u);
    wr32(gIpaGsiW, G_INTER_EE_SRC_EV_IRQ_MSK, 0u);

    wr32(gIpaGsiW, G_CNTXT_SRC_CH_IRQ_CLR, ~0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_EV_IRQ_CLR, ~0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_IEOB_IRQ_CLR, ~0u);
    wr32(gIpaGsiW, G_CNTXT_GLOB_IRQ_CLR, ~0u);
    wr32(gIpaGsiW, G_CNTXT_GSI_IRQ_CLR, ~0u);
    wr32(gIpaGsiW, G_ERROR_LOG_CLR, ~0u);

    wr32(gIpaGsiW, G_CNTXT_INTSET, 1u); /* IRQ (not MSI) */
    wr32(gIpaGsiW, G_CNTXT_MSI_BASE_LSB, 0u);
    wr32(gIpaGsiW, G_CNTXT_MSI_BASE_MSB, 0u);
    wr32(gIpaGsiW, G_ERROR_LOG, 0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_CH_IRQ_MSK, ~0u);
    wr32(gIpaGsiW, G_CNTXT_SRC_EV_IRQ_MSK, ~0u);
    wr32(gIpaGsiW, G_CNTXT_GLOB_IRQ_EN, kGsiGlobErrInt | kGsiGlobGpInt1);
    wr32(gIpaGsiW, G_CNTXT_TYPE_IRQ_MSK, kGsiIrqChCtrl | kGsiIrqEvCtrl | kGsiIrqGlobEe);

    IOLog("HOUJI IPA: setup1 gsi_ch=%u gsi_ev=%u\n", gGsiChannels, gGsiEvents); native_ufs_flush_logs_now();
    /* 3. Allocate & program all 4 AP event rings and 4 AP channels (bisected with flush + sleep). */
    for (unsigned i = 0; i < CH_COUNT; ++i) {
        int rc = gsiAllocAndProgramEvent(static_cast<ApChanIdx>(i));
        if (rc) return rc;
        rc = gsiAllocAndProgramChannel(static_cast<ApChanIdx>(i));
        if (rc) return rc;
    }
    IOLog("HOUJI IPA: setup1b rings_programmed gsi_irq=0x%x glob=0x%x gen=0x%x err=0x%x\n",
          rd32(gIpaGsiW, G_CNTXT_TYPE_IRQ), rd32(gIpaGsiW, G_CNTXT_GLOB_IRQ_STTS),
          rd32(gIpaGsiW, G_CNTXT_GSI_IRQ_STTS), rd32(gIpaGsiW, G_ERROR_LOG));
    native_ufs_flush_logs_now();

    /* 4. Configure all 4 AP IPA endpoints */
    configApEndpointsV55();

    /* 5. Start AP_COMMAND_TX (ch 12) */
    int rc = gsiStartChannel(CH_CMD_TX);
    if (rc) return rc;

    IOLog("HOUJI IPA: setup2 cmd_tx started ch0=0x%x ch4=0x%x ev4=0x%x rp_ddr=0x%llx gsi_irq=0x%x\n",
          rd32(gIpaGsiW, G_CH_C_CNTXT_0 + kApCh[CH_CMD_TX].ch_id * 0x80u),
          rd32(gIpaGsiW, G_CH_C_CNTXT_0 + 0x10u + kApCh[CH_CMD_TX].ch_id * 0x80u),
          rd32(gIpaGsiW, G_EV_CH_E_CNTXT_4 + kApCh[CH_CMD_TX].ev_id * 0x80u),
          (unsigned long long)gsiEvtRpRead(CH_CMD_TX),
          rd32(gIpaGsiW, G_CNTXT_TYPE_IRQ));
    native_ufs_flush_logs_now();
    IOSleep(20);
    /* 5b. 1-TRE NO-OP REGISTER_WRITE(0,0,0,0) probe to isolate doorbell/TRE fetch vs DMA_SHARED_MEM. */
    {
        ImmCmd noopCmd = {};
        noopCmd.opcode = 0x0cu; /* IPA_CMD_REGISTER_WRITE (mask=0 => no-op) */
        rc = gsiCommitImmCmds(&noopCmd, 1);
        IOLog("HOUJI IPA: setup2b noop_cmd rc=%d\n", rc);
        native_ufs_flush_logs_now();
        if (rc) return rc;
    }
    /* 6. ipa_mem_setup via immediate commands */
    cleanDcache(gDmaBase + kDmaZeroOff, 4096u);
    const uint64_t zeroPhys = gDmaIova + kDmaZeroOff;
    ImmCmd memCmds[4];
    memCmds[0] = makeHdrInitLocal(kMemV55[M_MODEM_HEADER].offset,
                                  (uint16_t)(kMemV55[M_MODEM_HEADER].size + kMemV55[M_AP_HEADER].size),
                                  zeroPhys);
    memCmds[1] = makeDmaSharedMem(kMemV55[M_MODEM_PROC_CTX].offset, kMemV55[M_MODEM_PROC_CTX].size, zeroPhys);
    memCmds[2] = makeDmaSharedMem(kMemV55[M_AP_PROC_CTX].offset, kMemV55[M_AP_PROC_CTX].size, zeroPhys);
    memCmds[3] = makeDmaSharedMem(kMemV55[M_MODEM].offset, kMemV55[M_MODEM].size, zeroPhys);
    rc = gsiCommitImmCmds(memCmds, 4);
    if (rc) {
        IOLog("HOUJI IPA: ipa_mem_setup imm cmd failed rc=%d\n", rc);
        return rc;
    }
    wr32(gIpaRegW, R_LOCAL_PKT_PROC_CNTXT, (gMemOffset + kMemV55[M_MODEM_PROC_CTX].offset) & 0x3ffffu);
    IOLog("HOUJI IPA: setup3 mem_setup ok\n"); native_ufs_flush_logs_now();

    /* 7. ipa_table_setup via immediate commands (unshifted filter bitmap on v5.0+, hashed + non-hashed!) */
    uint8_t *tbl = gDmaBase + kDmaTableOff;
    const uint64_t tblPhys = gDmaIova + kDmaTableOff;
    wrLe64(tbl + 0, 0ULL);            /* zero rule */
    wrLe64(tbl + 8, kFilteredMask);   /* v5.0+: NO << 1 shift! */
    for (uint32_t i = 0; i < kRouteCount; ++i) {
        wrLe64(tbl + 16u + i * 8u, tblPhys);
    }
    cleanDcache(tbl, 4096u);
    dmb_ish();

    const uint16_t routeBytes = kMemV55[M_V4_ROUTE].size; /* 0x98 */
    const uint16_t filtActiveBytes = (1u + 3u) * 8u;      /* bitmap + 3 filtering endpoints = 0x20 */
    const uint16_t filtTailBytes   = (uint16_t)(kMemV55[M_V4_FILTER].size - filtActiveBytes); /* 0x58 */

    ImmCmd tblCmds[8];
    tblCmds[0] = makeTableInit(0x07u, /* V4_ROUTING_INIT */
                               routeBytes, kMemV55[M_V4_ROUTE].offset, tblPhys + 16u,
                               routeBytes, kMemV55[M_V4_ROUTE_HASHED].offset, tblPhys + 16u);
    tblCmds[1] = makeTableInit(0x08u, /* V6_ROUTING_INIT */
                               routeBytes, kMemV55[M_V6_ROUTE].offset, tblPhys + 16u,
                               routeBytes, kMemV55[M_V6_ROUTE_HASHED].offset, tblPhys + 16u);
    tblCmds[2] = makeTableInit(0x03u, /* V4_FILTER_INIT */
                               filtActiveBytes, kMemV55[M_V4_FILTER].offset, tblPhys + 8u,
                               filtActiveBytes, kMemV55[M_V4_FILTER_HASHED].offset, tblPhys + 8u);
    tblCmds[3] = makeDmaSharedMem(kMemV55[M_V4_FILTER].offset + filtActiveBytes, filtTailBytes, zeroPhys);
    tblCmds[4] = makeDmaSharedMem(kMemV55[M_V4_FILTER_HASHED].offset + filtActiveBytes, filtTailBytes, zeroPhys);
    tblCmds[5] = makeTableInit(0x04u, /* V6_FILTER_INIT */
                               filtActiveBytes, kMemV55[M_V6_FILTER].offset, tblPhys + 8u,
                               filtActiveBytes, kMemV55[M_V6_FILTER_HASHED].offset, tblPhys + 8u);
    tblCmds[6] = makeDmaSharedMem(kMemV55[M_V6_FILTER].offset + filtActiveBytes, filtTailBytes, zeroPhys);
    tblCmds[7] = makeDmaSharedMem(kMemV55[M_V6_FILTER_HASHED].offset + filtActiveBytes, filtTailBytes, zeroPhys);
    rc = gsiCommitImmCmds(tblCmds, 8);
    if (rc) {
        IOLog("HOUJI IPA: ipa_table_setup imm cmd failed rc=%d\n", rc);
        return rc;
    }
    IOLog("HOUJI IPA: setup4 table_setup ok\n"); native_ufs_flush_logs_now();

    /* 8. Start AP_LAN_RX (ch 13), post 16 buffers, set default route -> ep 16 */
    rc = gsiStartChannel(CH_LAN_RX);
    if (rc) return rc;
    gLanRxPosted = 0;
    for (uint32_t i = 0; i < kLanRxBufCount; ++i) {
        postRxBuf(CH_LAN_RX, kDmaLanRxOff, i);
    }
    gsiRingChDoorbell(CH_LAN_RX);
    /* ROUTE: DEF_PIPE=16, FRAG_DEF_PIPE=16<<8, DEF_HDR_TABLE(26), DEF_RETAIN_HDR(27) */
    wr32(gIpaRegW, R_ROUTE, HOUJI_IPA_EP_AP_LAN_RX | (HOUJI_IPA_EP_AP_LAN_RX << 8) | (1u << 26) | (1u << 27));

    gSetupOk = true;
    IOLog("HOUJI IPA: setup COMPLETE! gsi_ch=%u gsi_ev=%u imm_cmds=OK lan_rx_bufs=%u smmu_fsr=0x%x\n",
          gGsiChannels, gGsiEvents, kLanRxBufCount,
          (gSmmuCbW.va ? rd32(gSmmuCbW, 0x58u) : 0u));
    maybeSendInitDriver();
    return 0;
}

extern "C" void houji_ipa_on_modem_server(uint32_t node, uint32_t port) {
    gModemNode = node;
    gModemPort = port;
    gModemServerKnown = true;
    IOLog("HOUJI IPA: discovered modem IPA service at %u:0x%x\n", node, port);
    maybeSendInitDriver();
}

extern "C" void houji_ipa_on_qmi(int is_client, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    if (!data || length < 7u) return;
    const uint8_t type = data[0];
    const uint16_t txn = rdLe16(data + 1);
    const uint16_t msg = rdLe16(data + 3);
    const uint16_t tlvLen = rdLe16(data + 5);
    if (7u + tlvLen > length) return;

    if (is_client) {
        if (type == 0x02u && msg == kQmiInitDriver) {
            uint16_t res = 1, err = 0xffff;
            for (uint32_t at = 7u; at + 3u <= 7u + tlvLen;) {
                const uint8_t t = data[at];
                const uint16_t l = rdLe16(data + at + 1);
                if (at + 3u + l > 7u + tlvLen) break;
                if (t == 0x02u && l >= 4u) {
                    res = rdLe16(data + at + 3);
                    err = rdLe16(data + at + 5);
                }
                at += 3u + l;
            }
            IOLog("HOUJI IPA: QMI INIT_DRIVER_RSP res=%u err=%u\n", res, err);
            if (res == 0 && err == 0) {
                gModemReady = true;
                stepHandshake();
            }
        }
        return;
    }

    /* Server port (0x31 v1 inst 1): handle INDICATION_REGISTER (0x20) & DRIVER_INIT_COMPLETE (0x35). */
    if (type == 0x00u && (msg == kQmiIndRegister || msg == kQmiDriverInitComp)) {
        gPeerNode = node;
        gPeerPort = port;
        uint8_t rsp[16];
        const size_t n = buildSimpleQmi(rsp, sizeof rsp, 0x02u, txn, msg);
        const int rc = gQmiSend ? gQmiSend(gQmiCtx, 0, node, port, rsp, (uint32_t)n) : -ENODEV;
        IOLog("HOUJI IPA: QMI server req 0x%x from %u:0x%x -> rsp rc=%d\n", msg, node, port, rc);
        if (!rc) {
            if (msg == kQmiIndRegister) gIndRequested = true;
            else gUcReady = true;
            stepHandshake();
        }
    }
}

extern "C" void houji_ipa_set_rx_callback(HoujiIpaRxFn cb) { gRxCb = cb; }
extern "C" void houji_ipa_set_qmap_version(uint32_t qmap_ver) { gQmapVer = qmap_ver; }
extern "C" int  houji_ipa_is_ready(void) { return gModemChannelsOpen ? 1 : 0; }

extern "C" int houji_ipa_send_ip(uint32_t mux_id, const uint8_t *ip, uint32_t length) {
    if (!gModemChannelsOpen || !ip || !length || length > 1500u || mux_id >= 255u) return -EINVAL;
    pollModemTx();
    if (gModemTxOut >= kModemTxSlots - 1u) {
        ++gModemTxDrops;
        return -EBUSY;
    }

    const uint32_t slot = gTreIndex[CH_MODEM_TX] % kModemTxSlots;
    uint8_t *frame = gDmaBase + kDmaModemTxOff + (uint64_t)slot * kModemTxSlotSize;
    uint32_t hdrLen = 4u;
    if (gQmapVer == 5) {
        hdrLen = 8u;
        frame[0] = 0x40u; /* MAP_NEXT_HEADER_FLAG, pad=0, data */
        frame[1] = (uint8_t)mux_id;
        frame[2] = (uint8_t)(length >> 8);
        frame[3] = (uint8_t)length;
        frame[4] = 0x04u; /* RMNET_MAP_HEADER_TYPE_CSUM_OFFLOAD (2 << 1), NXT_HDR=0 */
        frame[5] = 0x00u; /* software checksum */
        frame[6] = 0x00u;
        frame[7] = 0x00u;
    } else if (gQmapVer == 4) {
        hdrLen = 8u;
        frame[0] = 0x00u;
        frame[1] = (uint8_t)mux_id;
        frame[2] = (uint8_t)(length >> 8);
        frame[3] = (uint8_t)length;
        frame[4] = frame[5] = frame[6] = frame[7] = 0x00u;
    } else {
        frame[0] = 0x00u;
        frame[1] = (uint8_t)mux_id;
        frame[2] = (uint8_t)(length >> 8);
        frame[3] = (uint8_t)length;
    }
    memcpy(frame + hdrLen, ip, length);
    const uint32_t totalLen = hdrLen + length;

    uint8_t *tre = gsiTreVirt(CH_MODEM_TX, gTreIndex[CH_MODEM_TX]);
    wrLe64(tre + 0, gDmaIova + kDmaModemTxOff + (uint64_t)slot * kModemTxSlotSize);
    wrLe16(tre + 8, (uint16_t)totalLen);
    wrLe16(tre + 10, 0);
    wrLe32(tre + 12, (2u << 16) | (1u << 9)); /* GSI_RE_XFER | IEOT */
    gTreIndex[CH_MODEM_TX]++;
    gModemTxOut++;
    gsiRingChDoorbell(CH_MODEM_TX);
    ++gModemTxPkts;
    gModemTxBytes += length;
    return 0;
}

extern "C" void houji_ipa_poll(void) {
    if (!gConfigured) return;
    pollIpaUcIrqs();
    if (!gSetupOk) return;
    gsiDrainIrqs();
    pollRxChannel(CH_LAN_RX, kDmaLanRxOff, kLanRxBufCount, gLanRxPosted, false);
    if (gModemChannelsOpen) {
        pollRxChannel(CH_MODEM_RX, kDmaModemRxOff, kModemRxBufCount, gModemRxPosted, true);
        pollModemTx();
    }
}

extern "C" void houji_ipa_report(void) {
    if (!gConfigured) return;
    const uint32_t fsr = (gSmmuBank != 0xffffffffu) ? (gSmmuCbW.va ? rd32(gSmmuCbW, 0x58u) : 0u) : 0u;
    IOLog("HOUJI IPA: status setup=%d uc=%d hs=(m=%d u=%d ir=%d is=%d) open=%d tx=%llu(%lluB out=%u) rx=%llu(ip=%llu drop=%llu) lan=%llu gsi_err=%u fsr=0x%x\n",
          gSetupOk ? 1 : 0, gUcLoaded ? 1 : 0,
          gModemReady ? 1 : 0, gUcReady ? 1 : 0, gIndRequested ? 1 : 0, gIndSent ? 1 : 0,
          gModemChannelsOpen ? 1 : 0,
          (unsigned long long)gModemTxPkts, (unsigned long long)gModemTxBytes, gModemTxOut,
          (unsigned long long)gModemRxPkts, (unsigned long long)gModemRxIpPkts, (unsigned long long)gModemRxDrops,
          (unsigned long long)gLanRxPkts, gGsiErrors, fsr);
}
