// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng 08cde20e. Houji-specific addresses and own modem_a
// firmware only. Runs only after explicit mode 4 and successful read-only
// qualification. Resources touched by PAS are retained until reset on failure.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomQrtr.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "HoujiCmdDb.h"
#include "HoujiSmemSurvey.h"
#include "HoujiSpi.h"
#include "HoujiAdsp.h"
int houji_fw_open(const char *path, void **handle, uint64_t *size);
void houji_qrtr_start(void);
void houji_qrtr_poll(void) __attribute__((weak));
void houji_fastrpc_start(void);
void houji_fastrpc_launch(void);
int houji_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void houji_fw_close(void *handle);
void native_ufs_flush_logs_now(void);
}

#include "QcomRmtfs.h"
#include "HoujiFirmware.h"
#include "HoujiIpaV55.h"
#ifdef HOUJI_ENABLE_CELL_DATA_TEST
#include "HoujiCellDataTest.h"
#endif
#include "baseband/QcomBaseband.h"
#include "QcomTftp.h"
extern "C" int houji_nv_snapshot(unsigned, void **, uint64_t *);
extern "C" bool houji_mpss_rmtfs_unmanaged(uint64_t);
extern "C" bool houji_ipa_unmanaged(void);
extern "C" void houji_battery_start(void);
extern "C" void houji_audio_channel_register(void);
extern "C" void houji_audio_start(uint64_t mpssLowBase);
extern "C" void houji_ufs_checkpoint(const char *,unsigned);
// [0] stage (see Stage; negative: the step that failed), [1] last error, [2] IPCC interrupts, [3] the DSP's slave-kernel bits (-1 no
// item), [4] items (bit 0 SMP2P in 443, 1 out 429, 2 GLINK 478, 3 479, 4 480, 8 our partition, 9 global partition), [5] QMP state | AOSS
// link bits << 8, [6] RSC DRV id, [7] adsp.mbn KiB, [8] ms from the start call to "ready", [9] GLINK messages in, [10] out, [11] channels
// up (bit per client) | version agreed << 14 | link broken << 15, [12] channel opens nobody serves, [13] last SCM x0, [14] its x1,
// [15] votes: lcx index | lmx index << 8 | RSC done interrupts << 16
extern "C" {volatile int32_t native_adsp_stats[16]; char native_adsp_text[96];}

namespace {
enum Stage {
    StMapped = 1, StSurveyed = 2, StFirmware = 3, StSmp2p = 4, StDoorbells = 5, StLoadState = 6, StRails = 7, StDtb = 8, StLoaded = 9,
    StStarted = 10, StReady = 11, StGlink = 12, StChannel = 13,
};
constexpr uint64_t kSmem = 0x81d00000, kSmemSize = 0x200000, kMutex = 0x1f40000 + 3 * 0x1000, kIpcc = 0x406000, kAoss = 0xc300000;
constexpr uint64_t kRscDrv = 0x17a20000, kRscTcs = 0xd00, kCmdDb = 0x81c60000, kCmdDbSize = 0x20000;
constexpr uint64_t kAdspBase = 0x9df00000, kAdspSize = 0x4680000, kDtbBase = 0x9de80000, kDtbSize = 0x80000;
constexpr uint64_t kIpaFirmwareBase = 0x9b090000, kIpaFirmwareSize = 0xa000;
constexpr uint64_t kIpaGsiBase = 0x03e04000, kIpaGsiApRegisters = 0x25000;
constexpr uint64_t kIpaConfigBase = 0x03e00000 + 0x140000;
constexpr uint32_t kPasIpa = 15;
constexpr uint32_t kPasAdsp = 1, kPasDtb = 36, kRemotePid = 2, kItemIn = 443, kItemOut = 429, kItemCrash = 423;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kSpiIpcc = 229, kSpiRsc = 5, kMpssIpcc = 2, kMpssSmemHost = 1;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kEvSmp2p = 1, kEvGlink = 2, kEvAop = 4, kEvRsc = 8, kEvSend = 16, kEvMpss = 32;
constexpr unsigned kClients = 4, kQueue = 24;

struct Window {IOMemoryMap *map; volatile uint8_t *va;};
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) {if (w.map) w.map->release(); w = {};}
uint32_t rd(const Window &w, uint64_t at) {return *reinterpret_cast<volatile uint32_t *>(w.va + at);}
void wr(const Window &w, uint64_t at, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory");}
void fail(int step, int error) {native_adsp_stats[1] = error; native_adsp_stats[0] = -step; IOLog("HOUJI ADSP failure: step=%d error=%d\n",step,error);houji_ufs_checkpoint("ADSP startup failure; resources retained",0);}
void stage(int value) {
    // serviceGlink revisits the current stage for every packet. Checkpoint only
    // transitions: repeated battery replies must not trigger storage writes.
    if(native_adsp_stats[0]==value)return;
    native_adsp_stats[0]=value;IOLog("HOUJI ADSP stage=%d\n",value);
    houji_ufs_checkpoint("ADSP startup progress",0);
}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof native_adsp_text - 1; ++at) native_adsp_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof native_adsp_text - 1; ++i) native_adsp_text[at++] = text[i];
    native_adsp_text[at] = 0;
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
QcomSmem gSmem;
QcomSmemPartition gPart;
QcomSmp2p gP2p;
int gStopEntry = -1;
QcomQmp gQmp;
QcomGlink gGlink;
bool gGlinkStarted;
QcomRscLayout gLayout;
uint32_t gRscIrqBits;
volatile uint32_t gPending, gRscDone;

// ---- clients ----
struct Message {uint32_t length; uint8_t data[HOUJI_ADSP_MAX_MESSAGE];};
}  // namespace
struct HoujiAdspChannel {
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    int initiator;
    HoujiAdspClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Message *queue;  // kQueue slots
    uint32_t head, count;
    bool online;
};
namespace {
HoujiAdspChannel gClients[kClients];
uint32_t gClientCount;
IOLock *gClientLock;

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

// ---- interrupts: acknowledge, record, wake ----
void ipccIrq(void *) {
    uint32_t bits = 0;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = rd(gIpcc, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        wr(gIpcc, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) bits |= kEvSmp2p;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvGlink;
        else if (id == qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvAop;
        else if (id == qcom_ipcc_id(kMpssIpcc, QCOM_IPCC_SIGNAL_GLINK_QMP)) bits |= kEvMpss;
        else if (id == qcom_ipcc_id(kMpssIpcc, QCOM_IPCC_SIGNAL_SMP2P)) bits |= kEvMpss;
    }
    native_adsp_stats[2] = native_adsp_stats[2] + 1;
    if (bits) wake(bits);
}
void rscIrq(void *) {
    const uint32_t status = rd(gRsc, kRscTcs + gLayout.irq_status) & gRscIrqBits;
    if (!status) return;
    wr(gRsc, kRscTcs + gLayout.irq_clear, status);
    __atomic_fetch_or(&gRscDone, status, __ATOMIC_RELEASE);
    native_adsp_stats[15] = native_adsp_stats[15] + (1 << 16);
    wake(kEvRsc);
}

// Waits for an event up to ms milliseconds; returns the event bits (0: the deadline passed).
uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gPending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) {clear_wait(current_thread(), THREAD_AWAKENED); return bits;}
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
}

void ring(uint32_t client, uint32_t signal) {__asm__ volatile("dsb sy" ::: "memory"); wr(gIpcc, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));}
void kickAop(void *) {ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickGlink(void *) {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickMpssGlink(void *) {ring(kMpssIpcc, QCOM_IPCC_SIGNAL_GLINK_QMP);}
void kickSmp2p() {ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);}

// ---- SMEM helpers (allocation under the TCSR hardware mutex) ----
bool lockSmem() {
    // The mutex is held only for the few writes of one allocation by whichever processor has it; it is tried a bounded number of times.
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() {wr(gMutex, 0, 0);}
int sparseWord(void *ctx,uint32_t at,uint32_t *value) {
    const Window *w=static_cast<const Window *>(ctx);*value=rd(*w,at);return 1;
}
int partition(QcomSmemPartition *out) {
    HoujiSmemReader reader={sparseWord,&gSmemW,(uint32_t)kSmemSize,0,8192,0,0};
    HoujiSmemPart part={};int rc=houji_smem_partition_ro(&reader,0,kRemotePid,&part);
    if(rc)return rc;
    // The upstream writer uses exactly the same validated partition fields.
    return qcom_smem_partition(&gSmem,0,kRemotePid,out);
}
volatile uint8_t *item(uint16_t id,uint32_t *size) {
    HoujiSmemReader reader={sparseWord,&gSmemW,(uint32_t)kSmemSize,0,8192,0,0};
    HoujiSmemPart part={};uint32_t at=0,bytes=0;
    if(houji_smem_partition_ro(&reader,0,kRemotePid,&part) ||
       houji_smem_item_ro(&reader,&part,id,&at,&bytes) || (at&3))return nullptr;
    if(size)*size=bytes;return gSmemW.va+at;
}
int allocItem(uint16_t id,uint32_t size) {
    if(!lockSmem())return -16;
    int rc=partition(&gPart);
    if(!rc)rc=qcom_smem_alloc(&gSmem,&gPart,id,size);
    unlockSmem();
    if(rc && rc!=QcomSmemExists)return rc;
    uint32_t actual=0;return item(id,&actual) && actual>=size?0:-22;
}

void readCrashReason() {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof text - 1 && n < size; ++n) {const char c = (char)(rd(gSmemW,(at+(uint32_t)n)&~3u) >> (8*((at+n)&3))); if (!c) break; text[n] = c >= 32 && c < 127 ? c : '.';}
    text[n] = 0;
    if (n) note("crash: ", text);
}

// ---- startup survey: reads only ----
void survey() {
    int32_t bits = 0;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart)) {
        bits |= 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) bits |= 1 << i;
    }
    QcomSmemPartition global;
    if (!qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global)) bits |= 1 << 9;
    native_adsp_stats[4] = bits;
    native_adsp_stats[3] = -1;
    uint32_t inBytes=0;
    if (volatile uint8_t *in = item(kItemIn, &inBytes)) {
        if(inBytes<QCOM_SMP2P_ITEM_BYTES){native_adsp_stats[3]=1;return;}
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) native_adsp_stats[3] = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    const uint32_t up = 0xffff;
    native_adsp_stats[5] = (rd(gAoss, 0) == 0x4d41494cu ? 1 : 0) << 12 | (rd(gAoss, 0xc) == up) << 8 | (rd(gAoss, 0x24) == up) << 9 |
                           (rd(gAoss, 0x14) == up) << 10 | (rd(gAoss, 0x2c) == up) << 11;
    native_adsp_stats[6] = (int32_t)rd(gRsc, 0);
    readCrashReason();
}

void service(uint32_t bits);

// ---- RPMh proxy votes ----
QcomRpmhResource gLcx,gLmx,gXo;
bool gProxyHeld;
int gTcs=-1;
bool readResources() {
    Window db={};if(!mapWindow(db,kCmdDb,kCmdDbSize))return false;
    HoujiCmdDb r={sparseWord,&db,(uint32_t)kCmdDbSize,0,0};
    const bool ok=!houji_cmd_find(&r,"lcx.lvl",&gLcx) &&
      !houji_cmd_find(&r,"lmx.lvl",&gLmx) && !houji_cmd_find(&r,"xo.lvl",&gXo);
    unmap(db);return ok;
}
int submitProxyVotes(const uint32_t *addresses, const uint32_t *values, unsigned count = 3) {
    const unsigned tcs=1;const uint32_t base=kRscTcs+tcs*gLayout.tcs_stride;
    if(!rd(gRsc,base+gLayout.status) || rd(gRsc,base+gLayout.cmd_enable) ||
       (rd(gRsc,kRscTcs+gLayout.irq_status)&(1u<<tcs)))return -16;
    if(gTcs<0) {
        gTcs=tcs;gRscIrqBits=1u<<tcs;
        wr(gRsc,kRscTcs,rd(gRsc,kRscTcs)|gRscIrqBits);
    }
    QcomRpmhWrite writes[20];
    const unsigned n=qcom_rpmh_active_request(&gLayout,tcs,addresses,values,count,writes,20);
    if(!n)return -22;
    __atomic_store_n(&gRscDone,0,__ATOMIC_RELEASE);
    for(unsigned i=0;i<n;i++)wr(gRsc,kRscTcs+writes[i].offset,writes[i].value);
    uint64_t deadline;clock_interval_to_deadline(100,kMillisecondScale,&deadline);
    bool done=false;
    do {
        done=((__atomic_load_n(&gRscDone,__ATOMIC_ACQUIRE)|rd(gRsc,kRscTcs+gLayout.irq_status))&gRscIrqBits)!=0;
        if(done && rd(gRsc,base+gLayout.status))break;
        done=false;service(waitEvents(10));
    }while(mach_absolute_time()<deadline);
    if(!done)done=((__atomic_load_n(&gRscDone,__ATOMIC_ACQUIRE)|rd(gRsc,kRscTcs+gLayout.irq_status))&gRscIrqBits) &&
                 rd(gRsc,base+gLayout.status);
    if(!done)return -60; // Do not clear or reprogram an uncertain in-flight TCS.
    const unsigned m=qcom_rpmh_finish(&gLayout,tcs,writes,20);
    for(unsigned i=0;i<m;i++)wr(gRsc,kRscTcs+writes[i].offset,writes[i].value);
    return 0;
}
int vote(uint32_t lcx,uint32_t lmx,bool keepXo=false) {
    const uint32_t addresses[]={gLcx.address,gLmx.address,gXo.address};
    // Stock pineapple XO ARC has offset 0 and on value 3, not an aux index.
    const uint32_t values[]={lcx,lmx,(lcx||lmx||keepXo)?3u:0u};
    const int rc = submitProxyVotes(addresses, values);
    if (rc) return rc;
    native_adsp_stats[15]=(native_adsp_stats[15]&~0xffff)|(int32_t)(lcx|lmx<<8);
    gProxyHeld=lcx||lmx;return 0;
}

// ---- secure world calls ----
struct ScmResult {int64_t x0; uint64_t x1;};
ScmResult scm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c,
              uint64_t extra = 0, uint32_t svc = QCOM_SCM_SVC_PIL) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = qcom_scm_fn(svc, command), session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arginfo, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = extra, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 256) break;
            function = QCOM_SCM_INTERRUPTED;  // resume the interrupted call in its session
            session = x6;
        }
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    native_adsp_stats[13] = (int32_t)result.x0;
    native_adsp_stats[14] = (int32_t)result.x1;
    return result;
}
bool scmOk(const ScmResult &r) {return r.x0 == 0 && r.x1 == 0;}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// ---- a firmware image: parsed from its file, metadata handed over, segments written into the carveout ----
struct Image {  // plain data, zero at start: the two live in static storage (a few KiB of header table each, kept off the stack)
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
    bool prepared,submitted;
};
Image gDtbImage, gAdspImage;
int fileRead(void *context, uint64_t offset, void *to, size_t length) {return houji_fw_read(context, offset, to, length);}
void release(Image &image) {
    if (image.file) houji_fw_close(image.file);
    if(image.meta && !image.submitted) {
        if(image.prepared)image.meta->complete();
        image.meta->release();image.meta=nullptr;image.prepared=false;
    }
    // Submitted metadata is deliberately retained until reset, even on error.
    image.file=nullptr;
}
int openImage(Image &image, const char *path) {
    int rc = houji_fw_open(path, &image.file, &image.size);
    if (rc) {image.file = nullptr; return rc;}
    rc = qcom_mdt_parse(&image.mdt, image.size, fileRead, image.file);
    return rc ? 1000 - rc : 0;
}
// Compare the exact metadata presented to PAS with the stock MDT on the host.
uint32_t mpssMetadataCrc(const uint8_t *data, size_t size) {
    uint32_t crc = ~0u;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return ~crc;
}
extern "C" bool houji_mpss_low_unmanaged(uint64_t base);
Window gMpssLow;
uint64_t gMpssLowBase;
bool gIpaProbeEnabled;

int mapMpssMetadata() {
    uint32_t page = 0;
    if (!PE_parse_boot_argn("mpss-page", &page, sizeof(page))) return -2;
    const uint64_t base = (uint64_t)page << 12;
    if (!houji_mpss_low_unmanaged(base)) return -22;
    if (!mapWindow(gMpssLow, base, 0x8000, kIOMapWriteCombineCache)) return -12;
    const uint32_t magic = rd(gMpssLow, 0);
    const uint32_t headerBase = rd(gMpssLow, 4);
    const uint32_t metadataBytes = rd(gMpssLow, 8);
    IOLog("HOUJI MPSS: low metadata page=0x%x base=0x%llx magic=0x%x header_base=0x%x size=0x%x\n",
          page, (unsigned long long)base, magic, headerBase, metadataBytes);
    if (magic != 0x5353504d || headerBase != (uint32_t)base) {
        unmap(gMpssLow);
        return -5;
    }
    gMpssLowBase = base;
    return 0;
}

int copyLowPasMetadata(uint32_t pas, const uint8_t *src, uint64_t bytes, uint64_t &phys) {
    uint32_t at, limit;
    switch (pas) {
    case 38:
        at = 0x1000; limit = gIpaProbeEnabled ? 0x3000 : 0x4000;
        break;
    case kPasIpa:
        if (!gIpaProbeEnabled) return -EINVAL;
        at = 0x3000; limit = 0x5000;
        break;
    case 4:
        at = gIpaProbeEnabled ? 0x5000 : 0x4000; limit = 0x8000;
        break;
    default:
        return -EINVAL;
    }
    if (!gMpssLow.va || !bytes || bytes > limit - at || (bytes & 3)) return -22;
    auto *dest = reinterpret_cast<volatile uint32_t *>(gMpssLow.va + at);
    const auto *words = reinterpret_cast<const uint32_t *>(src);
    for (uint32_t i = 0; i < bytes / 4; ++i) dest[i] = words[i];
    __asm__ volatile("dsb sy" ::: "memory");
    for (uint32_t i = 0; i < bytes / 4; ++i)
        if (dest[i] != words[i]) return -5;
    phys = gMpssLowBase + at;
    IOLog("HOUJI MPSS: pas=%u low_readback=ok bytes=%llu above4g=%d\n",
          pas, (unsigned long long)bytes, !!(phys >> 32));
    return 0;
}

// init_image with the metadata in physically contiguous memory, then the memory setup of a relocatable image.
int authenticateHeader(Image &image, uint32_t pas, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes,
                                                                 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    image.prepared=true;
    uint8_t *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    if (!va) return -12;
    if (qcom_mdt_metadata(&image.mdt, fileRead, image.file, va, bytes)) return -5;
    IOByteCount contiguous = 0;
    uint64_t phys = image.meta->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    const bool useLowMetadata = pas == 38 || pas == 4 || pas == kPasIpa;
    if (useLowMetadata) {
        IOLog("HOUJI MPSS: pas=%u metadata=%llu crc32=%08x contiguous=%llu aligned=%d staging_above4g=%d\n",
              pas, (unsigned long long)bytes, mpssMetadataCrc(va, bytes),
              (unsigned long long)contiguous, !(phys & 4095), !!(phys >> 32));
        if ((phys & 4095) || contiguous < bytes) return -22;
    }
    if (!phys) return -12;
    if (useLowMetadata && gMpssLowBase) {
        const int rc = copyLowPasMetadata(pas, va, bytes, phys);
        if (rc) return rc;
    } else {
        cleanToPoc(va, bytes);
        image.submitted = true;
    }
    if (!scmOk(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pas, phys, 0))) return -1;
    if (image.mdt.relocatable &&
        !scmOk(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pas, base, qcom_mdt_span(&image.mdt))))
        return -2;
    return 0;
}
int loadSegments(Image &image, uint64_t base, uint64_t size) {
    Window region = {};
    if (!mapWindow(region, base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < image.mdt.count; ++i) {
        const QcomMdtSegment &s = image.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image.mdt, i, base, size, &at)) {rc = -7; break;}
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (houji_fw_read(image.file, s.file_offset + done, bounce, n)) {rc = -5; break;}
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFree(bounce, kChunk);
    unmap(region);
    return rc;
}

// ---- events ----
uint32_t gSlave;
bool gHandedOver;
void serviceSmp2p() {
    if (!gP2p.in) {
        uint32_t bytes=0;volatile uint8_t *in=item(kItemIn,&bytes);
        if (in && bytes>=QCOM_SMP2P_ITEM_BYTES) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    gSlave = value;
    native_adsp_stats[3] = (int32_t)value;
    if ((changed & value & kFatal)) readCrashReason();
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        // Defer dropping proxy votes to the main loop; never recurse into vote().
    }
}

void applyClients();
void pumpSends();
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    pumpSends();
    uint32_t up = 0;
    for (unsigned i = 0; i < gClientCount; ++i) if (gClients[i].glink && gClients[i].glink->up) up |= 1u << i;
    native_adsp_stats[9] = (int32_t)gGlink.rx_messages;
    native_adsp_stats[10] = (int32_t)gGlink.tx_messages;
    native_adsp_stats[11] = (int32_t)(up | (uint32_t)gGlink.version_agreed << 14 | (uint32_t)gGlink.broken << 15);
    native_adsp_stats[12] = (int32_t)gGlink.unknown_opens;
    if (gGlink.unknown_opens && strncmp(native_adsp_text, "crash: ", 7)) note("open: ", gGlink.unknown_names);
    if (gGlink.version_agreed && native_adsp_stats[0] >= StReady && native_adsp_stats[0] < StGlink) stage(StGlink);
    if (up && native_adsp_stats[0] >= StGlink) stage(StChannel);
}
void service(uint32_t bits) {
    if (bits & kEvAop) qcom_qmp_step(&gQmp);
    if (bits & (kEvSmp2p | kEvGlink)) serviceSmp2p();
    if (bits & (kEvGlink | kEvSend)) {applyClients(); serviceGlink();}
}
// Runs events until done() holds or ms pass; returns done().
template <typename F> bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        service(waitEvents((uint32_t)(left / 1000000) + 1));
    }
    return true;
}

// ---- client glue (DSP thread side) ----
void clientState(void *context, QcomGlinkChannel *, int up) {
    HoujiAdspChannel *c = static_cast<HoujiAdspChannel *>(context);
    IOLockLock(gClientLock);c->online=up!=0;c->head=c->count=0;IOLockUnlock(gClientLock);
    if (c->client.state) c->client.state(c->context, up);
}
void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    HoujiAdspChannel *c = static_cast<HoujiAdspChannel *>(context);
    if (c->client.receive) c->client.receive(c->context, data, length);
}
void applyClients() {
    if (!gGlinkStarted) return;
    const QcomGlinkClient glue = {clientState, clientReceive};
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        HoujiAdspChannel &c = gClients[i];
        if (!c.glink) c.glink = qcom_glink_channel(&gGlink, c.name, c.intent_size, c.intent_count, c.storage, &glue, &c, c.initiator);
    }
    IOLockUnlock(gClientLock);
}
void pumpSends() {
    for (unsigned i = 0; i < gClientCount; ++i) {
        HoujiAdspChannel &c = gClients[i];
        if (!c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) {IOLockUnlock(gClientLock); break;}
            Message *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            // Only this thread takes messages off the queue, so m stays valid while the lock is dropped for the send.
            const int rc = qcom_glink_send(&gGlink, c.glink, m->data, m->length);

            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1) % kQueue;
            c.count--;
            IOLockUnlock(gClientLock);
        }
    }
}

// ---- the bring-up ----
bool gIrq;
bool attachIrqs() {
    // Do not enable a level interrupt with an unhandled old source pending.
    if(rd(gRsc,kRscTcs+gLayout.irq_status)&rd(gRsc,kRscTcs)) {
        fail(StDoorbells,-16);return false;
    }
    int rc=houji_spi_attach(32+kSpiIpcc,0,ipccIrq,nullptr,nullptr,nullptr);
    if(rc){fail(StDoorbells,rc);return false;}
    rc=houji_spi_attach(32+kSpiRsc,0,rscIrq,nullptr,nullptr,nullptr);
    if(rc){fail(StDoorbells,rc);return false;}
    const uint32_t enable[]={qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS,QCOM_IPCC_SIGNAL_SMP2P),
      qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS,QCOM_IPCC_SIGNAL_GLINK_QMP),
      qcom_ipcc_id(QCOM_IPCC_CLIENT_AOP,QCOM_IPCC_SIGNAL_GLINK_QMP)};
    for(uint32_t id:enable)wr(gIpcc,QCOM_IPCC_RECV_ENABLE,id);
    gIrq=true;return true;
}

int openFirmware(Image &dtb,Image &adsp) {
    int rc=openImage(dtb,"adsp_dtb");if(!rc)rc=openImage(adsp,"adsp");
    if(!rc && (qcom_mdt_span(&dtb.mdt)>kDtbSize || qcom_mdt_span(&adsp.mdt)>kAdspSize))rc=-7;
    return rc;
}

bool start() {
    Image &dtb=gDtbImage,&adsp=gAdspImage;
    int rc=openFirmware(dtb,adsp);
    if(rc){fail(StFirmware,rc);release(dtb);release(adsp);return false;}
    native_adsp_stats[7] = (int32_t)(adsp.size >> 10);
    stage(StFirmware);
    if (native_adsp_stats[3] > 0) {fail(StFirmware, -114); release(dtb); release(adsp); return false;}  // running already: left alone

    // Our SMP2P item, before the DSP starts (it looks for it at boot).
    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) {fail(StSmp2p, rc); release(dtb); release(adsp); return false;}
    if((rc=allocItem(kItemGlinkDesc,32)) || (rc=allocItem(kItemGlinkTx,kGlinkFifo))){fail(StSmp2p,rc);return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(item(kItemOut, nullptr)), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    if(gStopEntry<0){fail(StSmp2p,gStopEntry);return false;}
    stage(StSmp2p);
    if (!attachIrqs()) {release(dtb); release(adsp); return false;}
    kickSmp2p();
    stage(StDoorbells);

    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase)
        waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0;});
    native_adsp_stats[5] = (native_adsp_stats[5] & ~0xff) | (gQmp.state & 0xff);
    if (gQmp.state != QcomQmpOpen) {fail(StLoadState, gQmp.state); release(dtb); release(adsp); return false;}
    if(qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}")!=QcomQmpSending){fail(StLoadState,-16);return false;}
    if (!waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen;})) {
        // A timeout does not establish mailbox ownership: leave it intact.
        fail(StLoadState, -60); release(dtb); release(adsp); return false;
    }
    stage(StLoadState);

    uint32_t lcx=0,lmx=0;
    if(!readResources() || qcom_rpmh_level_index(&gLcx,0xffffffffu,&lcx) ||
       qcom_rpmh_level_index(&gLmx,0xffffffffu,&lmx)) {
        fail(StRails,-2);release(dtb);release(adsp);return false;
    }
    if ((rc = vote(lcx, lmx))) {fail(StRails, rc); release(dtb); release(adsp); return false;}
    stage(StRails);

    // The DSP's devicetree image first, as its own authenticated image, then the DSP image.
    if ((rc = authenticateHeader(dtb, kPasDtb, kDtbBase)) || (rc = loadSegments(dtb, kDtbBase, kDtbSize)) ||
        (rc = scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtb, 0, 0)) ? 0 : -3)) {
        fail(StDtb, rc); release(dtb); release(adsp); return false;
    }
    stage(StDtb);
    if ((rc = authenticateHeader(adsp, kPasAdsp, kAdspBase)) || (rc = loadSegments(adsp, kAdspBase, kAdspSize))) {
        fail(StLoaded, rc); release(dtb); release(adsp); return false;
    }
    stage(StLoaded);
    const uint64_t began = mach_absolute_time();
    if (!scmOk(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0))) {
        fail(StStarted, -3); release(dtb); release(adsp); return false;
    }
    stage(StStarted);
    const bool ready = waitUntil(5000, [] {return (gSlave & (kReady | kFatal)) != 0;});
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_adsp_stats[8] = (int32_t)(ns / 1000000);
    release(dtb);
    release(adsp);  // PAS metadata remains retained until reset
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        return false;
    }
    stage(StReady);
    return true;
}

bool startGlink() {
    int rc = 0; // Both AP-owned items were allocated before DSP startup.
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf || size<kGlinkFifo) {fail(StGlink, rc ? rc : -2); return false;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    // Descriptor words: our FIFO's tail and head, then the DSP's FIFO's tail and head.
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    applyClients();
    serviceGlink();
    return true;
}

// Read-only MPSS qualification on the same worker that owns the FAT reader.
// Houji pineapple-modem-pas reserves separate regions for MPSS and its DTB.
int checkMpssImage(const char *name, uint64_t base, uint64_t capacity) {
    static Image image;
    int rc = openImage(image, name);
    if (!rc) {
        const QcomMdtImage &mdt = image.mdt;
        const QcomMdtSegment &hash = mdt.segment[mdt.hash];
        if (mdt.min_address != base || mdt.max_address > base + capacity ||
            !hash.file_size || hash.file_offset > image.size ||
            hash.file_size > image.size - hash.file_offset)
            rc = QcomMdtOutside;
        for (unsigned i = 0; !rc && i < mdt.count; ++i) {
            if (!mdt.segment[i].load) continue;
            uint64_t offset = 0;
            rc = qcom_mdt_place(&mdt, i, base, capacity, &offset);
        }
    }
    IOLog("HOUJI MPSS: image=%s rc=%d bytes=%llu\n", name, rc,
          (unsigned long long)(rc ? 0 : image.size));
    release(image);
    return rc;
}

extern "C" unsigned houji_mpss_unmanaged(void);

bool surveyMpssResources() {
    const unsigned mask = houji_mpss_unmanaged();
    const uint32_t args = qcom_scm_args(1, QCOM_SCM_VAL, 0, 0);
    const ScmResult mss = scm(QCOM_SCM_PAS_IS_SUPPORTED, args, 4, 0, 0);
    const ScmResult dtb = scm(QCOM_SCM_PAS_IS_SUPPORTED, args, 38, 0, 0);
    IOLog("HOUJI MPSS: unmanaged=0x%x pas4=%d/%u pas38=%d/%u\n", mask,
          (int)mss.x0, (unsigned)mss.x1, (int)dtb.x0, (unsigned)dtb.x1);
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) {
        IOLog("HOUJI MPSS: cmd-db map failed\n");
        return false;
    }
    const char *names[] = {"cx.lvl", "mx.lvl", "mss.lvl", "mxc.lvl", "xo.lvl"};
    for (const char *name : names) {
        HoujiCmdDb reader = {sparseWord, &db, (uint32_t)kCmdDbSize, 0, 0};
        QcomRpmhResource resource = {};
        const int rc = houji_cmd_find(&reader, name, &resource);
        IOLog("HOUJI MPSS: resource=%s rc=%d address=0x%x levels=%u\n",
              name, rc, resource.address, (unsigned)resource.level_count);
    }
    unmap(db);
    return mask == 0x1f && !mss.x0 && mss.x1 == 1 && !dtb.x0 && dtb.x1 == 1;
}

// Only publish a new AP-owned entry on a cold link. Never reset an existing
// channel, allocate a peer item, or signal a remote processor that is offline.
QcomSmp2p gMpssP2p;
int gMpssIpaSmp2pEntry = -1;
bool gMpssIpaClkAnswered;
bool gMpssRequested;
bool gMpssDataEnabled;
bool gMpssNasRegistered;
bool gMpssNasPsAttached;
int prepareMpssOutbound() {
    if (!lockSmem()) return -16;
    QcomSmemPartition part = {};
    int rc = qcom_smem_partition(&gSmem, 0, 1, &part);
    uint32_t at = 0, bytes = 0;
    if (!rc) {
        const int inbound = qcom_smem_find(&gSmem, &part, 435, &at, &bytes);
        if (inbound != QcomSmemMissing) rc = inbound ? inbound : -114;
    }
    if (!rc) rc = qcom_smem_alloc(&gSmem, &part, 428, QCOM_SMP2P_ITEM_BYTES);
    if (!rc) rc = qcom_smem_find(&gSmem, &part, 428, &at, &bytes);
    if (!rc && (bytes != QCOM_SMP2P_ITEM_BYTES || (at & 3))) rc = -22;
    if (!rc) {
        QcomSmp2p &local = gMpssP2p;
        auto *out = reinterpret_cast<volatile uint32_t *>(gSmemW.va + at);
        qcom_smp2p_init_out(&local, out, 0, 1);
        if (qcom_smp2p_add_entry(&local, "master-kernel") != 0) rc = -22;
        if (!rc) gMpssIpaSmp2pEntry = qcom_smp2p_add_entry(&local, "ipa");
        if (!rc) rc = qcom_smp2p_check_in(out, 1, 0);
    }
    if (!rc) {
        const int ipaSmemRc = qcom_smem_alloc(&gSmem, &part, 497, 0xb000);
        uint32_t iat = 0, ibytes = 0;
        const int ipaFindRc = qcom_smem_find(&gSmem, &part, 497, &iat, &ibytes);
        IOLog("HOUJI IPA: SMEM item 497 alloc=%d find=%d at=0x%x bytes=0x%x smp2p_entry=%d\n",
              ipaSmemRc, ipaFindRc, iat, ibytes, gMpssIpaSmp2pEntry);
    }
    unlockSmem();
    return rc;
}

// Both the SMEM lookup and the SMP2P version check can return -2.
// Report the exact stage and never interpret a missing entry as a zero state.
void surveyMpssChannel() {
    HoujiSmemReader reader = {sparseWord, &gSmemW, (uint32_t)kSmemSize, 0, 8192, 0, 0};
    HoujiSmemPart part = {};
    const int rc = houji_smem_partition_ro(&reader, 0, 1, &part);
    IOLog("HOUJI MPSS: partition_rc=%d size=%u free=%u\n",
          rc, part.size, part.cached - part.uncached);
    if (rc) return;
    const uint16_t ids[] = {428, 435, 478, 479, 480};
    for (uint16_t id : ids) {
        uint32_t at = 0, bytes = 0;
        const int found = houji_smem_item_ro(&reader, &part, id, &at, &bytes);
        IOLog("HOUJI MPSS: item=%u lookup_rc=%d bytes=%u\n", (unsigned)id, found, bytes);
        if (found || id != 435) continue;
        if ((at & 3) || bytes < QCOM_SMP2P_ITEM_BYTES) {
            IOLog("HOUJI MPSS: invalid inbound extent\n");
            continue;
        }
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(gSmemW.va + at);
        view.remote_pid = 1;
        const int header = qcom_smp2p_check_in(view.in, 0, 1);
        const int index = header ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        IOLog("HOUJI MPSS: inbound_header_rc=%d slave_index=%d\n", header, index);
        if (index >= 0) {
            const uint32_t state = qcom_smp2p_in_value(&view, index);
            IOLog("HOUJI MPSS: state=0x%x ready_bit=%d fatal_bit=%d\n",
                  state, !!(state & kReady), !!(state & kFatal));
        }
    }
}

void surveyMpss() {
    int enabled = 0;
    if (!PE_parse_boot_argn("houji-mpss-probe", &enabled, sizeof(enabled)) || (enabled < 1 || enabled > 3))
        return;
    const int dtb = checkMpssImage("modem_dtb", 0x9b000000, 0x80000);
    const int modem = checkMpssImage("modem", 0x8bc00000, 0xf400000);
    IOLog("HOUJI MPSS: layout_ok=%d\n", !dtb && !modem);
    surveyMpssChannel();
    if (!dtb && !modem && surveyMpssResources() && enabled >= 2) {
        const int rc = prepareMpssOutbound();
        IOLog("HOUJI MPSS: master-kernel create_rc=%d\n", rc);
        if (!rc) surveyMpssChannel();
        gMpssRequested = !rc && enabled == 3;
    }
}


// The three no-map ranges in Houji's mpss_dsm_mem_reg, in DT order.
// SCM MP_ASSIGN uses the first three arguments in registers and the remaining
// four in a DMA buffer. Only these fixed, unmanaged pools are transferable.
int assignMpssPools() {
    static const uint64_t pools[][2] = {
        {0x86b00000, 0x4900000}, {0x8b400000, 0x800000}, {0x84800000, 0x200000}
    };
    auto *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        4096, 0xfffffffffffff000ull);
    if (!buf) return -12;
    if (buf->prepare() != kIOReturnSuccess) { buf->release(); return -12; }
    const uint64_t phys = buf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    auto *words = static_cast<uint64_t *>(buf->getBytesNoCopy());
    int rc = (!phys || !words) ? -12 : 0;
    for (unsigned i = 0; !rc && i < 3; ++i) {
        bzero(words, 4096);
        words[0] = pools[i][0];
        words[1] = pools[i][1];
        words[8] = 3; // source VMID HLOS (one uint32_t)
        words[16] = (6ull << 32) | 15; // MSS_MSA, read/write, no context
        words[24] = 4;
        words[25] = phys + 128;
        words[26] = 24;
        words[27] = 0;
        cleanToPoc(words, 256);
        const uint32_t args = 7 | (QCOM_SCM_RO << 4) | (QCOM_SCM_RO << 8) | (QCOM_SCM_RO << 12);
        const ScmResult result = scm(0x16, args, phys, 16, phys + 64, phys + 192, 0x0c);
        IOLog("HOUJI MPSS: pool=%u assign=%d/%d\n", i, (int)result.x0, (int)result.x1);
        if (!scmOk(result)) rc = -5;
    }
    buf->complete();
    buf->release();
    return rc;
}

int mpssPower() {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return -12;
    HoujiCmdDb reader = {sparseWord, &db, (uint32_t)kCmdDbSize, 0, 0};
    QcomRpmhResource cx = {}, mss = {};
    uint32_t levels[] = {0, 0, 3};
    // The stock mx-supply is the MSS ARC, not the system MX ARC.
    const bool valid = !houji_cmd_find(&reader, "cx.lvl", &cx) &&
        !houji_cmd_find(&reader, "mss.lvl", &mss) &&
        !qcom_rpmh_level_index(&cx, 0x180, &levels[0]) &&
        !qcom_rpmh_level_index(&mss, 0x140, &levels[1]) &&
        cx.levels[levels[0]] >= 0x180 && mss.levels[levels[1]] >= 0x140;
    unmap(db);
    IOLog("HOUJI MPSS: rails valid=%d cx=%u mss=%u\n", valid, levels[0], levels[1]);
    if (!valid) return -22;
    if (qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: modem, val: on}") != QcomQmpSending)
        return -16;
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) return -60;
    const uint32_t addresses[] = {cx.address, mss.address, gXo.address};
    return submitProxyVotes(addresses, levels);
}

int stageMpssImage(Image &image, uint32_t pas, uint64_t base, uint64_t capacity) {
    int rc = authenticateHeader(image, pas, base);
    IOLog("HOUJI MPSS: pas=%u header=%d scm=%d/%d\n", pas, rc, native_adsp_stats[13], native_adsp_stats[14]);
    if (rc) return rc;
    rc = loadSegments(image, base, capacity);
    IOLog("HOUJI MPSS: pas=%u load=%d\n", pas, rc);
    return rc;
}

int resetMpssImage(uint32_t pas) {
    const ScmResult result = scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1,0,0,0), pas, 0, 0);
    IOLog("HOUJI MPSS: pas=%u auth_reset=%d/%d\n", pas, (int)result.x0, (int)result.x1);
    return scmOk(result) ? 0 : -5;
}

int voteIpaClock() {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return -ENOMEM;
    HoujiCmdDb reader = {sparseWord, &db, (uint32_t)kCmdDbSize, 0, 0};
    HoujiCmdAux ip0 = {}, sn3 = {}, sn0 = {}, sh1 = {}, sh0 = {}, mc0 = {}, cn0 = {}, acv = {};
    const int rcIp0 = houji_cmd_find_aux(&reader, "IP0", &ip0);
    const int rcSn3 = houji_cmd_find_aux(&reader, "SN3", &sn3);
    const int rcSn0 = houji_cmd_find_aux(&reader, "SN0", &sn0);
    const int rcSh1 = houji_cmd_find_aux(&reader, "SH1", &sh1);
    const int rcSh0 = houji_cmd_find_aux(&reader, "SH0", &sh0);
    const int rcMc0 = houji_cmd_find_aux(&reader, "MC0", &mc0);
    const int rcCn0 = houji_cmd_find_aux(&reader, "CN0", &cn0);
    const int rcAcv = houji_cmd_find_aux(&reader, "ACV", &acv);
    unmap(db);
    if (rcIp0 || ip0.length != 8) return -EINVAL;
    const uint32_t unitKhz = houji_cmd_u32(ip0.bytes);
    if (!unitKhz) return -EINVAL;
    constexpr uint32_t kProbeRateKHz = 120000; // IPA v5.5 reference's initial core rate.
    const uint32_t ipVote = kProbeRateKHz / unitKhz;
    if (!ipVote || ipVote > 0x3fff) return -EINVAL;
    const uint32_t ipCmd = (1u << 30) | (1u << 29) | (ipVote << 14) | ipVote;
    IOLog("HOUJI IPA: IP0 address=0x%x unit_khz=%u vote=%u\n", ip0.address, unitKhz, ipVote);
    int rc = submitProxyVotes(&ip0.address, &ipCmd, 1);
    if (rc) return rc;

    /* Vote ALL SM8650 BCMs on IPA memory (aggre2_noc->SN3->SN0->SH1->SH0->MC0/ACV) & config (SH1->CN0) paths. */
    auto voteBcm = [&](const char *name, int findRc, const HoujiCmdAux &aux, uint32_t fixedVote) -> int {
        if (findRc || !aux.address) {
            IOLog("HOUJI IPA: %s missing rc=%d\n", name, findRc);
            return 0;
        }
        uint32_t v = fixedVote;
        if (!v) {
            v = 0x400u;
            const uint32_t unit = (aux.length >= 4) ? houji_cmd_u32(aux.bytes) : 0u;
            const uint16_t width = (aux.length >= 6) ? houji_cmd_u16(aux.bytes + 4) : 0u;
            if (unit && width) {
                const uint64_t x = (((2500000ULL * width + 15ULL) / 16ULL) * 1000ULL + unit - 1ULL) / unit;
                v = x < 1 ? 1u : (x > 0x3fff ? 0x3fffu : (uint32_t)x);
            }
        }
        const uint32_t cmd = (1u << 30) | (1u << 29) | (v << 14) | v;
        const int r = submitProxyVotes(&aux.address, &cmd, 1);
        IOLog("HOUJI IPA: %s addr=0x%x vote=%u rc=%d\n", name, aux.address, v, r);
        return r;
    };
    if (int r = voteBcm("SN3", rcSn3, sn3, 0)) return r;
    voteBcm("SN0", rcSn0, sn0, 0x400u);
    voteBcm("SH1", rcSh1, sh1, 1u);
    voteBcm("SH0", rcSh0, sh0, 0x400u);
    voteBcm("MC0", rcMc0, mc0, 0x400u);
    voteBcm("CN0", rcCn0, cn0, 1u);
    voteBcm("ACV", rcAcv, acv, 1u);

    /* AOSS QMP ipa_pc=0 (disable IPA register power-collapse retention, matching Linux ipa_power_retention(false)). */
    const int qSend = qcom_qmp_send(&gQmp, "{ class: bcm, res: ipa_pc, val: 0 }");
    bool qDone = false;
    if (qSend == QcomQmpSending) {
        qDone = waitUntil(500, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; });
    }
    IOLog("HOUJI IPA: QMP ipa_pc=0 send=%d done=%d state=%d\n", qSend, qDone ? 1 : 0, (int)gQmp.state);
    return 0;
}

int readIpaLayout() {
    // AP execution environment. Read the GSI v5.5 status before accessing its parameters.
    Window gsi = {};
    if (!mapWindow(gsi, kIpaGsiBase + kIpaGsiApRegisters, 0x1000)) return -ENOMEM;
    uint32_t status = rd(gsi, 0);
    for (unsigned attempt = 0; attempt < 20 && !(status & 1u); ++attempt) {
        IOSleep(5);
        status = rd(gsi, 0);
    }
    if (status == UINT32_MAX || !(status & 1u)) {
        unmap(gsi);
        IOLog("HOUJI IPA: GSI AP status=0x%x\n", status);
        return -EIO;
    }
    const uint32_t channelParam = rd(gsi, 0x40), eventParam = rd(gsi, 0x50);
    unmap(gsi);
    IOLog("HOUJI IPA: GSI AP status=0x%x channels=%u events=%u\n",
          status, channelParam & 0xff, eventParam & 0xff);

    // Houji uses a separate IPA configuration base at wrapper + 0x140000.
    Window config = {};
    if (!mapWindow(config, kIpaConfigBase, 0x1000)) return -ENOMEM;
    const uint32_t version = rd(config, 0x44), shared = rd(config, 0x5c);
    unmap(config);
    IOLog("HOUJI IPA: version=0x%x SRAM restricted=0x%x size=0x%x\n",
          version, (shared >> 16) * 8, (shared & 0xffff) * 8);
    if (!version || version == UINT32_MAX || shared == UINT32_MAX ||
        channelParam == UINT32_MAX || eventParam == UINT32_MAX ||
        !(shared & 0xffff) || !(channelParam & 0xff) || !(eventParam & 0xff)) return -EIO;
    return 0;
}

struct IpaGsiResource {
    uint32_t context, command, irqStatus, irqMask, irqClear, index;
};

uint32_t ipaGsiState(const Window &context, const IpaGsiResource &resource) {
    return (rd(context, resource.index * 0x80) >> 20) & 0xf;
}

int transitionIpaGsiResource(const Window &control, const IpaGsiResource &resource, bool allocate) {
    Window context = {};
    if (!mapWindow(context, kIpaGsiBase + resource.context, 0x1000)) return -ENOMEM;
    constexpr uint32_t kFree = 0, kAllocated = 1, kError = 0xf;
    constexpr uint32_t kAllocate = 0, kDeallocate = 0xa;
    const uint32_t bit = 1u << resource.index;
    uint32_t state = ipaGsiState(context, resource);
    int rc = -EBUSY;
    const bool irqEnabled = (rd(control, resource.irqMask) & bit) != 0;
    const bool pending = (rd(control, resource.irqStatus) & bit) != 0;
    if (state == (allocate ? kFree : kAllocated) && pending) {
        // The pre-MPSS probe owns these AP commands. A completion bit can outlive its context.
        wr(control, resource.irqClear, bit);
    }
    if (state == (allocate ? kFree : kAllocated) && !(rd(control, resource.irqStatus) & bit)) {
        const uint32_t command = ((allocate ? kAllocate : kDeallocate) << 24) | resource.index;
        wr(control, resource.command, command);
        const uint32_t expected = allocate ? kAllocated : kFree;
        rc = -ETIMEDOUT;
        for (unsigned attempt = 0; attempt != 50; ++attempt) {
            state = ipaGsiState(context, resource);
            if (state == expected || state == kError) {
                if (rd(control, resource.irqStatus) & bit) wr(control, resource.irqClear, bit);
                rc = state == expected ? 0 : -EIO;
                break;
            }
            IOSleep(1);
        }
    }
    unmap(context);
    IOLog("HOUJI IPA: GSI command=0x%x index=%u allocate=%d state=%u irq_enabled=%d was_pending=%d rc=%d\n",
          resource.command, resource.index, allocate, state, irqEnabled, pending, rc);
    return rc;
}

// Allocate and reclaim the AP command channel and an event ring. Neither ring is armed for DMA.
int probeIpaGsiAllocation() {
    Window control = {};
    if (!mapWindow(control, kIpaGsiBase + kIpaGsiApRegisters, 0x1000)) return -ENOMEM;
    constexpr IpaGsiResource command = {0x14000, 0x08, 0x90, 0x94, 0x98, 12};
    constexpr IpaGsiResource event = {0x1c000, 0x10, 0x9c, 0xa0, 0xa4, 0};
    const uint32_t status = rd(control, 0);
    const uint32_t channels = rd(control, 0x40) & 0xff, events = rd(control, 0x50) & 0xff;
    int rc = -ENODEV;
    if (status != UINT32_MAX && (status & 1) && command.index < channels && event.index < events) {
        rc = transitionIpaGsiResource(control, event, true);
        if (!rc) {
            rc = transitionIpaGsiResource(control, command, true);
            if (!rc) rc = transitionIpaGsiResource(control, command, false);
            const int eventRc = transitionIpaGsiResource(control, event, false);
            if (!rc) rc = eventRc;
        }
    }
    unmap(control);
    return rc;
}

int probeIpaFirmware(int probe) {
    if (!gMpssLowBase || !houji_ipa_unmanaged()) return -EINVAL;
    const ScmResult supported = scm(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, 0, 0, 0), kPasIpa, 0, 0);
    IOLog("HOUJI IPA: PAS support=%d/%d\n", (int)supported.x0, (int)supported.x1);
    if (supported.x0 || supported.x1 != 1) return -ENOTSUP;
    static Image ipa;
    int rc = openImage(ipa, "ipa_fws");
    if (!rc && (!ipa.mdt.relocatable || qcom_mdt_span(&ipa.mdt) > kIpaFirmwareSize)) rc = -EINVAL;
    if (!rc) rc = voteIpaClock();
    IOLog("HOUJI IPA: preflight_rc=%d\n", rc);
    if (!rc && gMpssDataEnabled) {
        const int preCfgRc = houji_ipa_config();
        IOLog("HOUJI IPA: pre_pas15_config_rc=%d\n", preCfgRc);
        native_ufs_flush_logs_now();
    }
    if (!rc) rc = stageMpssImage(ipa, kPasIpa, kIpaFirmwareBase, kIpaFirmwareSize);
    if (!rc) rc = resetMpssImage(kPasIpa);
    release(ipa);
    if (!rc && probe >= 2) {
        const int layout = readIpaLayout();
        IOLog("HOUJI IPA: layout_probe_rc=%d\n", layout);
        if (!layout && probe == 3) IOLog("HOUJI IPA: allocation_probe_rc=%d\n", probeIpaGsiAllocation());
    }
    return rc;
}

void serviceMpssIpaSmp2p();
int awaitMpssReady() {
    uint64_t deadline;
    clock_interval_to_deadline(8000, kMillisecondScale, &deadline);
    while (mach_absolute_time() < deadline) {
        if (!gMpssP2p.in) {
            HoujiSmemReader reader = {sparseWord, &gSmemW, (uint32_t)kSmemSize, 0, 8192, 0, 0};
            HoujiSmemPart part = {};
            uint32_t at = 0, bytes = 0;
            if (!houji_smem_partition_ro(&reader, 0, 1, &part) &&
                !houji_smem_item_ro(&reader, &part, 435, &at, &bytes) &&
                !(at & 3) && bytes >= QCOM_SMP2P_ITEM_BYTES)
                gMpssP2p.in = reinterpret_cast<volatile uint32_t *>(gSmemW.va + at);
        }
        uint32_t state = 0, changed = 0;
        if (qcom_smp2p_service(&gMpssP2p, "slave-kernel", &state, &changed))
            ring(kMpssIpcc, QCOM_IPCC_SIGNAL_SMP2P);
        serviceMpssIpaSmp2p();
        if (state & kFatal) return -5;
        if (state & kReady) return 0;
        service(waitEvents(10));
    }
    return -60;
}

// MPSS and LPASS use different SMEM partitions and GLINK rings. Keep their QRTR endpoints
// independent, and log only status fields. All MPSS callbacks run on the same worker.
enum {kMpssWds = 1, kMpssDms = 2, kMpssNas = 3, kMpssUim = 11, kMpssPdc = 36, kMpssPort = 0x4000};
constexpr uint16_t kMpssSetOperatingMode = 0x002e;
constexpr uint16_t kMpssSetFccAuthentication = 0x555f;
constexpr uint16_t kMpssGetCardStatus = 0x002f;
constexpr uint16_t kMpssChangeProvisioning = 0x0038;
constexpr uint16_t kMpssGetNasPreference = 0x0034;
constexpr uint16_t kMpssGetSelectedConfig = 0x0022;
constexpr uint16_t kMpssNoProvisioning = 0xffff;
constexpr uint8_t kMpssOnline = 0, kMpssLowPower = 1, kMpssOffline = 3, kMpssPersistentLowPower = 5;
struct MpssQuery {
    uint32_t service;
    uint16_t message, transaction;
    uint32_t node, port;
};
MpssQuery gMpssQueries[] = {
    {kMpssDms, 0x002d, 0, 0, 0}, {kMpssUim, kMpssGetCardStatus, 0, 0, 0},
    {kMpssNas, 0x0024, 0, 0, 0}, {kMpssWds, 0x0022, 0, 0, 0},
    {kMpssUim, kMpssChangeProvisioning, 0, 0, 0},
    {kMpssDms, kMpssSetFccAuthentication, 0, 0, 0},
    {kMpssDms, kMpssSetOperatingMode, 0, 0, 0},
    {kMpssNas, kMpssGetNasPreference, 0, 0, 0}, {kMpssPdc, kMpssGetSelectedConfig, 0, 0, 0}
};
unsigned gMpssOperatingMode = 255, gMpssOnlineAttempts;
bool gMpssOnlineAccepted;
bool gMpssLowPowerRequested;
bool gMpssFccAuthAttempted, gMpssFccAuthAccepted;
uint8_t gMpssRequestedMode;
uint16_t gMpssPrimaryGw = kMpssNoProvisioning;
uint8_t gMpssSlot1Aid[32];
uint8_t gMpssSlot1AidLength;
bool gMpssProvisionAttempted;
bool gMpssNasPreferenceRequested;
uint8_t gMpssPdcRequests;
QcomGlink gMpssGlink;
QcomGlinkChannel *gMpssChannel;
QcomQrtr gMpssQrtr;
uint8_t *gMpssIntents;
QcomGlinkChannel *gMpssAtChannel;
uint8_t *gMpssAtIntents;
enum class MpssAtStep { ReadBefore, ReadCapabilities, Enable, ReadAfter, Done };
MpssAtStep gMpssAtStep;
bool gMpssAtWaiting, gMpssAtDiscardLine;
bool gMpssAtAllowReset, gMpssAtSupportsReset, gMpssAtUseReset;
int gMpssAtFunction = -1;
uint64_t gMpssAtDeadline;
uint64_t gMpssAtResetAfter;
uint64_t gMpssAtVerifyAfter;
char gMpssAtLine[64];
unsigned gMpssAtLineLength;
struct MpssPacket {uint32_t length; uint8_t data[4096];};
uint8_t *gMpssQrtrTxBuf;
bool gMpssBasebandEnabled;
uint64_t gMpssNextBbReport;
unsigned gMpssBbReportSec;
constexpr unsigned kMpssQueueCap = 256u;
constexpr unsigned kMpssLocalIntents = 16u;
MpssPacket *gMpssQueue;
unsigned gMpssHead, gMpssQueued, gMpssQueuePeak, gMpssSendDrops;
uint16_t gMpssTxn;
uint64_t gMpssNextQuery;
bool gMpssHello;

QcomRmtfs gMpssRmtfs = {};
Window gMpssRmtfsWindow;
bool gMpssRmtfsReady;

int prepareMpssRmtfs() {
    if (!gMpssLow.map || rd(gMpssLow, 8) != 0x408000) return -EINVAL;
    const uint64_t base = gMpssLowBase + 0x8000;
    if (!houji_mpss_rmtfs_unmanaged(base) || !mapWindow(gMpssRmtfsWindow, base, 0x400000, kIOMapWriteCombineCache))
        return -ENOMEM;
    for (unsigned file = 0; file < 4; ++file) {
        void *data = nullptr;
        const int rc = houji_nv_snapshot(file, &data, &gMpssRmtfs.bytes[file]);
        IOLog("HOUJI CELL: NV snapshot index=%u rc=%d bytes=%llu\n", file, rc,
              (unsigned long long)gMpssRmtfs.bytes[file]);
        if (rc) return -rc;
        gMpssRmtfs.image[file] = static_cast<uint8_t *>(data);
    }
    auto *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, 4096, 0xfffffffffffff000ull);
    if (!buf) return -ENOMEM;
    if (buf->prepare() != kIOReturnSuccess) {buf->release();return -ENOMEM;}
    const uint64_t physical = buf->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    auto *words = static_cast<uint64_t *>(buf->getBytesNoCopy());
    if (!physical || !words) {buf->complete();buf->release();return -ENOMEM;}
    bzero(words,4096);
    words[0]=base;words[1]=0x400000;
    words[8]=3;
    words[16]=(6ull<<32)|3; // HLOS RW
    words[19]=(6ull<<32)|15; // MSS_MSA RW
    words[24]=4;words[25]=physical+128;words[26]=48;
    cleanToPoc(words,256);
    const uint32_t args=7|(QCOM_SCM_RO<<4)|(QCOM_SCM_RO<<8)|(QCOM_SCM_RO<<12);
    const ScmResult result=scm(0x16,args,physical,16,physical+64,physical+192,0x0c);
    IOLog("HOUJI CELL: RMTFS share=%d/%d\n",(int)result.x0,(int)result.x1);
    if (!scmOk(result)) return -EIO; // Retain PAS-referenced descriptors after a partial operation.
    buf->complete();buf->release();
    gMpssRmtfs.shared=reinterpret_cast<volatile uint32_t *>(gMpssRmtfsWindow.va);
    gMpssRmtfs.physical=(uint32_t)base;
    gMpssRmtfs.capacity=0x400000;
    gMpssRmtfsReady=true;
    return 0;
}

void receiveMpssRmtfs(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                      const uint8_t *data, uint32_t length) {
    if (node != 0 || !gMpssRmtfsReady) return;
    uint8_t response[32];
    const uint32_t bytes=qcom_rmtfs_answer(&gMpssRmtfs,data,length,response);
    if (!bytes) return;
    __asm__ volatile("dsb sy" ::: "memory");
    const int rc=qcom_qrtr_send_data(q,port,node,from,response,bytes);
    if (length>=QCOM_QMI_HEADER && (data[3]!=3 || response[10] || rc))
        IOLog("HOUJI CELL: RMTFS msg=%u result=%u error=%u send=%d\n",(unsigned)data[3],
              (unsigned)response[10],(unsigned)response[12],rc);
}

// Modem protection-domain registry from modem_a modemr.jsn / modemuo.jsn
// (msm/modem/root_pd: gps/gps_service; msm/modem/oem_pd: oempd/srv1; both
// qmi_instance_id 180, and tms/servreg is implicit in qcom_servloc_answer).
static const char *const kMpssRootServices[] = {"gps/gps_service", NULL};
static const char *const kMpssOemServices[] = {"oempd/srv1", NULL};
static const QcomPdDomain kMpssDomains[] = {
    {"msm/modem/root_pd", 180, kMpssRootServices},
    {"msm/modem/oem_pd", 180, kMpssOemServices},
};
unsigned gMpssLocatorRequests, gMpssLocatorAnswers;
unsigned gMpssLocatorLastMessage;
char gMpssLocatorLastService[40];

void receiveMpssLocator(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                        const uint8_t *data, uint32_t length) {
    if (node != 0) return;
    ++gMpssLocatorRequests;
    QcomQmiMessage message = {};
    if (!qcom_qmi_parse(data, length, &message)) {
        gMpssLocatorLastMessage = message.message;
        uint32_t size = 0;
        const uint8_t *name = qcom_qmi_tlv(&message, 0x01, &size);
        unsigned n = 0;
        for (; name && n < size && n + 1 < sizeof gMpssLocatorLastService; ++n)
            gMpssLocatorLastService[n] = (name[n] >= 32 && name[n] < 127) ? (char)name[n] : '.';
        gMpssLocatorLastService[n] = 0;
    }
    uint8_t answer[480];
    const uint32_t bytes = qcom_servloc_answer(kMpssDomains, sizeof kMpssDomains / sizeof kMpssDomains[0],
                                               data, length, answer, sizeof answer);
    const int rc = bytes ? qcom_qrtr_send_data(q, port, node, from, answer, bytes) : -1;
    if (!bytes || rc) {
        IOLog("HOUJI CELL: SERVLOC msg=0x%x service=%s answer=%u send=%d\n",
              gMpssLocatorLastMessage, gMpssLocatorLastService, bytes, rc);
        return;
    }
    ++gMpssLocatorAnswers;
    IOLog("HOUJI CELL: SERVLOC msg=0x%x service=%s answer=%u\n",
          gMpssLocatorLastMessage, gMpssLocatorLastService, bytes);
}


QcomTftpServer *gMpssTftp;
bool gMpssTftpReady;

int mpssTftpOpenRo(void *, const char *relPath, void **handle, uint64_t *size) {
    return houji_mpss_file_open(relPath, handle, size);
}
int mpssTftpReadRo(void *, void *handle, uint64_t offset, void *dst, uint32_t length) {
    return houji_mpss_file_read(handle, offset, dst, length);
}
void mpssTftpCloseRo(void *, void *handle) {
    houji_mpss_file_close(handle);
}
int mpssTftpSend(void *, uint32_t localPort, uint32_t remoteNode, uint32_t remotePort,
                 const uint8_t *data, uint32_t length) {
    return qcom_qrtr_send_data(&gMpssQrtr, localPort, remoteNode, remotePort, data, length);
}
void mpssTftpLog(void *, const char *ev, const char *path, uint32_t a, uint32_t b, uint32_t c) {
    IOLog("HOUJI CELL: TFTP %s path=%s a=%u b=%u c=%u\n", ev, path, a, b, c);
}
void receiveMpssTftpReq(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t from,
                        const uint8_t *data, uint32_t length) {
    if (node != 0 || !gMpssTftpReady || !gMpssTftp) return;
    qcom_tftp_handle_request(gMpssTftp, node, from, data, length);
}
void receiveMpssTftpTid(void *, QcomQrtr *, uint32_t port, uint32_t node, uint32_t from,
                        const uint8_t *data, uint32_t length) {
    if (node != 0 || !gMpssTftpReady || !gMpssTftp) return;
    qcom_tftp_handle_tid(gMpssTftp, port, node, from, data, length);
}

int mpssIpaQmiSend(void *, int is_client, uint32_t node, uint32_t port, const void *data, uint32_t length) {
    return qcom_qrtr_send_data(&gMpssQrtr, is_client ? 0x4005u : 0x4004u, node, port,
                               static_cast<const uint8_t *>(data), length);
}
void receiveMpssIpaSrv(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    houji_ipa_on_qmi(0, node, from, data, length);
}
void receiveMpssIpaCli(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    houji_ipa_on_qmi(1, node, from, data, length);
}
#ifdef HOUJI_ENABLE_CELL_DATA_TEST
void receiveMpssDataCli(void *, QcomQrtr *, uint32_t, uint32_t, uint32_t, const uint8_t *data, uint32_t length) {
    houji_cell_data::onQmiReply(data, length);
}
#endif
int mpssBasebandSend(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length) {
    return qcom_qrtr_send_data(&gMpssQrtr, local_port, node, port, static_cast<const uint8_t *>(message), length);
}
int mpssBasebandDelClient(uint32_t local_port) {
    return qcom_qrtr_send_del_client(&gMpssQrtr, local_port);
}
void mpssQrtrServerHook(void *, int is_new, uint32_t service, uint32_t instance, uint32_t node, uint32_t port) {
    if (is_new) {
        if (gMpssDataEnabled && service == HOUJI_IPA_QMI_SERVICE) houji_ipa_on_modem_server(node, port);
        if (gMpssBasebandEnabled) coachz_baseband_new_server(service, instance, node, port);
    } else {
        if (gMpssBasebandEnabled) coachz_baseband_del_server(service, node, port);
    }
}
void mpssQrtrLookupHook(void *, int is_new, uint32_t service, uint32_t instance, uint32_t node, uint32_t port) {
    IOLog("HOUJI CELL: lookup new=%d service=0x%x instance=0x%x node=%u port=%u\n",
          is_new, service, instance, node, port);
}

constexpr uint32_t kQwesService = 0x423u, kQwesInstance = 1u, kQwesPort = 0x4006u;
constexpr uint32_t kMinkSvc5009 = 0x1391u, kMinkInst5009 = 0x101u, kMinkPort5009 = 0x4007u;
constexpr uint32_t kMinkSvc5013 = 0x1395u, kMinkInst5013 = 0x101u, kMinkPort5013 = 0x4008u;
unsigned gMinkProbeLogged;

void logHexSnippet(const char *tag, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    char hex[193];
    static const char kDigits[] = "0123456789abcdef";
    const uint32_t n = length < 96u ? length : 96u;
    for (uint32_t i = 0; i < n; ++i) {
        hex[i * 2] = kDigits[data[i] >> 4];
        hex[i * 2 + 1] = kDigits[data[i] & 0xf];
    }
    hex[n * 2] = 0;
    IOLog("%s: port=0x%x from=%u:%u len=%u hex=%s%s\n",
          tag, port, node, from, length, hex, length > n ? "..." : "");
}

unsigned qwesExtractFids(const uint8_t *buf, uint32_t len, uint32_t *out, unsigned cap) {
    unsigned count = 0;
    uint32_t pos = 0;
    while (pos < len && count < cap) {
        const uint8_t b = buf[pos++];
        const uint8_t major = b >> 5;
        const uint8_t ai = b & 0x1fu;
        uint64_t val = 0;
        if (ai < 24u) {
            val = ai;
        } else if (ai == 24u && pos + 1u <= len) {
            val = buf[pos++];
        } else if (ai == 25u && pos + 2u <= len) {
            val = ((uint64_t)buf[pos] << 8) | buf[pos + 1];
            pos += 2u;
        } else if (ai == 26u && pos + 4u <= len) {
            val = ((uint64_t)buf[pos] << 24) | ((uint64_t)buf[pos + 1] << 16) |
                  ((uint64_t)buf[pos + 2] << 8) | buf[pos + 3];
            pos += 4u;
        } else if (ai == 27u && pos + 8u <= len) {
            for (unsigned k = 0; k < 8u; ++k) val = (val << 8) | buf[pos + k];
            pos += 8u;
        } else if (ai == 31u) {
            continue;
        } else {
            break;
        }
        if (major == 2u || major == 3u) {
            if (val > len - pos) break;
            pos += (uint32_t)val;
        } else if (major == 0u && val >= 100u && val <= 65535u) {
            bool dup = false;
            for (unsigned j = 0; j < count; ++j) if (out[j] == (uint32_t)val) dup = true;
            if (!dup) out[count++] = (uint32_t)val;
        }
    }
    if (!count) out[count++] = 1118u;
    return count;
}

uint32_t qwesPutCborUint(uint8_t *p, uint32_t v) {
    if (v < 24u) { p[0] = (uint8_t)v; return 1u; }
    if (v < 256u) { p[0] = 0x18u; p[1] = (uint8_t)v; return 2u; }
    if (v < 65536u) { p[0] = 0x19u; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)v; return 3u; }
    p[0] = 0x1au; p[1] = (uint8_t)(v >> 24); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 8); p[4] = (uint8_t)v;
    return 5u;
}

const uint8_t *qwesSerialForFid(uint32_t fid) {
    // Verified stock Xiaomi 14 (houji) PFM license serials from /mnt/vendor/persist/data/pfm/licenses/
    static const uint8_t kSerSmartTx[20] = {
        0x40,0xcf,0x0a,0xb0,0xf6,0x13,0xf2,0xb4,0xb0,0x2c,0xcd,0xfd,0x00,0x00,0x01,0x8a,0x6b,0x58,0xf8,0xff
    };
    static const uint8_t kSerRfStd[20] = {
        0x10,0xd2,0x60,0x34,0xae,0x22,0x29,0xe7,0x5a,0x79,0xf9,0x2f,0x00,0x00,0x01,0x8a,0x6b,0x55,0xac,0x74
    };
    static const uint8_t kSerDualSim[20] = {
        0x22,0x85,0xdb,0x53,0x21,0x8e,0xea,0x8e,0x14,0x29,0x43,0x04,0x00,0x00,0x01,0x8a,0x6b,0x57,0x83,0xa3
    };
    static const uint8_t kSerCts[20] = {
        0x78,0xaf,0xf7,0xd1,0x60,0xd2,0x61,0x6d,0xfe,0xf7,0x26,0x7d,0x00,0x00,0x01,0x88,0xb0,0xdf,0x73,0x13
    };
    if (fid == 1105u) return kSerRfStd;
    if (fid == 1122u || fid == 1112u || fid == 1117u || fid == 1109u) return kSerDualSim;
    if (fid == 898u) return kSerCts;
    return kSerSmartTx;
}

void receiveMpssQwes(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                     const uint8_t *data, uint32_t length) {
    logHexSnippet("HOUJI QWES rx", port, node, from, data, length);
    QcomQmiMessage m = {};
    if (qcom_qmi_parse(data, length, &m) || m.type != QCOM_QMI_REQUEST) return;
    if (m.message != 0x0020u && m.message != 0x0021u) return;

    uint32_t sz1 = 0, sz2 = 0, sz3 = 0, sz4 = 0;
    const uint8_t *t1 = qcom_qmi_tlv(&m, 0x01u, &sz1);
    const uint8_t *t2 = qcom_qmi_tlv(&m, 0x02u, &sz2);
    const uint8_t *t3 = qcom_qmi_tlv(&m, 0x03u, &sz3);
    const uint8_t *t4 = qcom_qmi_tlv(&m, 0x04u, &sz4);
    const uint32_t tid = (t1 && sz1 >= 4u) ? ((uint32_t)t1[0] | ((uint32_t)t1[1] << 8) | ((uint32_t)t1[2] << 16) | ((uint32_t)t1[3] << 24)) : 0u;
    const uint16_t flags = (t2 && sz2 >= 2u) ? (uint16_t)(t2[0] | ((uint16_t)t2[1] << 8)) : 0u;
    const uint8_t isSec = (t3 && sz3 >= 1u) ? t3[0] : 0u;
    uint32_t cborInLen = 0;
    const uint8_t *cborIn = nullptr;
    if (t4 && sz4 >= 2u) {
        cborInLen = (uint32_t)(t4[0] | ((uint32_t)t4[1] << 8));
        if (cborInLen > sz4 - 2u) cborInLen = sz4 - 2u;
        cborIn = t4 + 2u;
    }
    IOLog("HOUJI QWES: req msg=0x%x qtxn=%u tid=%u flags=0x%x secure=%u cbor_in=%u\n",
          (unsigned)m.message, (unsigned)m.transaction, tid, (unsigned)flags, (unsigned)isSec, cborInLen);

    // 1. Send QMI RESP (TLV 0x02 result=0/err=0, TLV 0x10 status=0)
    uint8_t resp[QCOM_QMI_HEADER + 14u] = {
        QCOM_QMI_RESPONSE, (uint8_t)m.transaction, (uint8_t)(m.transaction >> 8),
        (uint8_t)m.message, (uint8_t)(m.message >> 8), 14u, 0u,
        0x02u, 4u, 0u, 0u, 0u, 0u, 0u,
        0x10u, 4u, 0u, 0u, 0u, 0u, 0u
    };
    const int rcResp = qcom_qrtr_send_data(q, port, node, from, resp, sizeof resp);

    // 2. Build Non-secure output CBOR: [[fid, pk_hash(32B), serial(20B), 0], ...]
    static const uint8_t kPkHash[32] = {
        0xdd,0x0c,0xba,0x2f,0x30,0x00,0xeb,0x65,0xfd,0xe9,0x93,0x24,0x44,0xcc,0x05,0xee,
        0xe4,0x9a,0xa0,0x08,0x9f,0x62,0xd4,0x82,0x8c,0x92,0xfe,0x27,0xe7,0x88,0x8f,0xbf
    };
    uint32_t fids[8];
    const unsigned nFids = (cborIn && cborInLen) ? qwesExtractFids(cborIn, cborInLen, fids, 8u) : (fids[0] = 1118u, 1u);

    uint8_t cborOut[640];
    uint32_t cp = 0;
    cborOut[cp++] = (uint8_t)(0x80u | nFids);
    for (unsigned i = 0; i < nFids && cp + 64u <= sizeof cborOut; ++i) {
        cborOut[cp++] = 0x84u; // 4-element array: [fid, licensee_hash, serial, status]
        cp += qwesPutCborUint(cborOut + cp, fids[i]);
        cborOut[cp++] = 0x58u; cborOut[cp++] = 32u;
        memcpy(cborOut + cp, kPkHash, 32u); cp += 32u;
        cborOut[cp++] = 0x54u; // bstr(20)
        memcpy(cborOut + cp, qwesSerialForFid(fids[i]), 20u); cp += 20u;
        cborOut[cp++] = 0x00u; // status = 0 (valid)
    }

    // 3. Send QMI IND 0x0020 (TLV 0x01 status=0, TLV 0x02 flags, TLV 0x03 is_secure, TLV 0x04 uint16 len + cbor)
    uint8_t ind[QCOM_QMI_HEADER + 7u + 5u + 4u + 5u + sizeof cborOut];
    uint32_t ip = QCOM_QMI_HEADER;
    ind[ip++] = 0x01u; ind[ip++] = 4u; ind[ip++] = 0u; ind[ip++] = 0u; ind[ip++] = 0u; ind[ip++] = 0u; ind[ip++] = 0u;
    ind[ip++] = 0x02u; ind[ip++] = 2u; ind[ip++] = 0u; ind[ip++] = (uint8_t)flags; ind[ip++] = (uint8_t)(flags >> 8);
    ind[ip++] = 0x03u; ind[ip++] = 1u; ind[ip++] = 0u; ind[ip++] = isSec;
    const uint16_t t4Len = (uint16_t)(2u + cp);
    ind[ip++] = 0x04u; ind[ip++] = (uint8_t)t4Len; ind[ip++] = (uint8_t)(t4Len >> 8);
    ind[ip++] = (uint8_t)cp; ind[ip++] = (uint8_t)(cp >> 8);
    memcpy(ind + ip, cborOut, cp); ip += cp;
    const uint16_t indPay = (uint16_t)(ip - QCOM_QMI_HEADER);
    ind[0] = QCOM_QMI_INDICATION;
    ind[1] = (uint8_t)m.transaction; ind[2] = (uint8_t)(m.transaction >> 8);
    ind[3] = 0x20u; ind[4] = 0x00u;
    ind[5] = (uint8_t)indPay; ind[6] = (uint8_t)(indPay >> 8);
    const int rcInd = qcom_qrtr_send_data(q, port, node, from, ind, ip);
    IOLog("HOUJI QWES: sent resp=%d ind=%d n_fids=%u fid0=%u cbor_out=%u\n",
          rcResp, rcInd, nFids, fids[0], cp);
}

void receiveMpssMinkProbe(void *, QcomQrtr *, uint32_t port, uint32_t node, uint32_t from,
                          const uint8_t *data, uint32_t length) {
    if (gMinkProbeLogged < 48u) {
        ++gMinkProbeLogged;
        logHexSnippet("HOUJI MINK rx", port, node, from, data, length);
    }
}

int mpssQrtrUnroutedHook(void *, uint32_t dst_port, uint32_t src_node, uint32_t src_port, const uint8_t *data, uint32_t length) {
    if (!gMpssBasebandEnabled) return 0;
    return coachz_baseband_qrtr(dst_port, src_node, src_port, data, length);
}
void serviceMpssIpaSmp2p() {
    if (!gMpssP2p.in || gMpssIpaSmp2pEntry < 0) return;
    uint32_t val = 0, chg = 0;
    bool kick = qcom_smp2p_service(&gMpssP2p, "ipa", &val, &chg) != 0;
    if ((val & 1u) && !gMpssIpaClkAnswered) {
        gMpssIpaClkAnswered = true;
        if (qcom_smp2p_update(&gMpssP2p, gMpssIpaSmp2pEntry, 3u, 3u)) kick = true;
        IOLog("HOUJI IPA: answered SMP2P ipa-clock-query val=0x%x -> 0x3\n", val);
    }
    if (kick) ring(kMpssIpcc, QCOM_IPCC_SIGNAL_SMP2P);
}

int sendMpssQrtr(void *, const uint8_t *data, uint32_t length) {
    if (!gMpssQueue || gMpssQueued == kMpssQueueCap || length > sizeof gMpssQueue[0].data) return -1;
    MpssPacket &packet = gMpssQueue[(gMpssHead + gMpssQueued++) % kMpssQueueCap];
    packet.length = length;
    memcpy(packet.data, data, length);
    if (gMpssQueued > gMpssQueuePeak) gMpssQueuePeak = gMpssQueued;
    return 0;
}

void drainMpssQueue() {
    while (gMpssQueue && gMpssQueued && gMpssChannel && gMpssChannel->up) {
        const MpssPacket &packet = gMpssQueue[gMpssHead];
        const int rc = qcom_glink_send(&gMpssGlink, gMpssChannel, packet.data, packet.length);
        if (rc == QcomGlinkAgain || rc == QcomGlinkNotOpen) break;
        if (rc != QcomGlinkOk) {
            if (++gMpssSendDrops <= 8u)
                IOLog("HOUJI CELL: dropping bad GLINK TX packet len=%u rc=%d\n", packet.length, rc);
        }
        gMpssHead = (gMpssHead + 1u) % kMpssQueueCap;
        --gMpssQueued;
    }
}

unsigned mpssLe16(const uint8_t *p) {return p[0] | (unsigned)p[1] << 8;}

int64_t mpssScalar(const QcomQmiMessage &message, uint8_t tag, uint32_t width) {
    uint32_t size = 0;
    const uint8_t *value = qcom_qmi_tlv(&message, tag, &size);
    if (!value || size != width || width > 4) return -1;
    uint32_t result = 0;
    for (uint32_t i = 0; i < width; ++i) result |= (uint32_t)value[i] << (8 * i);
    return result;
}

int mpssConfigIdLength(const QcomQmiMessage &message, uint8_t tag) {
    uint32_t size = 0;
    const uint8_t *value = qcom_qmi_tlv(&message, tag, &size);
    return value && size && (uint32_t)value[0] + 1 == size ? value[0] : -1;
}

void receiveMpssPdcIndication(const QcomQmiMessage &message, uint32_t node, uint32_t port) {
    if (message.message != kMpssGetSelectedConfig || !gMpssPdcRequests) return;
    for (const auto &query : gMpssQueries) {
        if (query.service != kMpssPdc || query.node != node || query.port != port) continue;
        const int64_t token = mpssScalar(message, 0x10, 4);
        if (token < 1 || token > gMpssPdcRequests) return;
        char activeIdHex[41] = "none";
        char pendingIdHex[41] = "none";
        const char digits[] = "0123456789abcdef";
        uint32_t activeTlvBytes = 0, pendingTlvBytes = 0;
        const uint8_t *activeId = qcom_qmi_tlv(&message, 0x11, &activeTlvBytes);
        const uint8_t *pendingId = qcom_qmi_tlv(&message, 0x12, &pendingTlvBytes);
        const int activeLength = mpssConfigIdLength(message, 0x11);
        const int pendingLength = mpssConfigIdLength(message, 0x12);
        if (activeId && activeLength >= 0 && activeTlvBytes == (uint32_t)activeLength + 1) {
            const int loggedLength = activeLength < 20 ? activeLength : 20;
            for (int i = 0; i < loggedLength; ++i) {
                activeIdHex[i * 2] = digits[activeId[i + 1] >> 4];
                activeIdHex[i * 2 + 1] = digits[activeId[i + 1] & 0x0f];
            }
            if (activeLength > loggedLength) {
                activeIdHex[37] = activeIdHex[38] = activeIdHex[39] = '.';
                activeIdHex[40] = 0;
            } else {
                activeIdHex[loggedLength * 2] = 0;
            }
        }
        if (pendingId && pendingLength >= 0 && pendingTlvBytes == (uint32_t)pendingLength + 1) {
            const int loggedLength = pendingLength < 20 ? pendingLength : 20;
            for (int i = 0; i < loggedLength; ++i) {
                pendingIdHex[i * 2] = digits[pendingId[i + 1] >> 4];
                pendingIdHex[i * 2 + 1] = digits[pendingId[i + 1] & 0x0f];
            }
            if (pendingLength > loggedLength) {
                pendingIdHex[37] = pendingIdHex[38] = pendingIdHex[39] = '.';
                pendingIdHex[40] = 0;
            } else {
                pendingIdHex[loggedLength * 2] = 0;
            }
        }
        IOLog("HOUJI CELL: PDC type=%u result=%d active_id_bytes=%d active_id_hex=%s pending_id_bytes=%d pending_id_hex=%s\n",
              (unsigned)token - 1, (int)mpssScalar(message, 0x01, 2), activeLength, activeIdHex,
              pendingLength, pendingIdHex);
        return;
    }
}

void updateMpssCardStatus(const uint8_t *value, uint32_t size) {
    gMpssPrimaryGw = kMpssNoProvisioning;
    gMpssSlot1AidLength = 0;
    if (size < 9) return;
    gMpssPrimaryGw = (uint16_t)mpssLe16(value);
    const unsigned slotCount = value[8];
    const int slot1State = slotCount && size >= 10 ? value[9] : -1;
    IOLog("HOUJI CELL: UIM slots=%u first_slot_state=%d primary_gw=0x%04x\n",
          slotCount, slot1State, (unsigned)gMpssPrimaryGw);
    if (!slotCount || size < 22) return;
    const unsigned appCount = value[14];
    if (!appCount) return;
    const unsigned type = value[15], state = value[16], aidLength = value[21];
    IOLog("HOUJI CELL: UIM first_slot apps=%u first_app_type=%u first_app_state=%u aid_bytes=%u\n",
          appCount, type, state, aidLength);
    // Slot 1, a single USIM, and no existing primary GW session.
    if (gMpssPrimaryGw != kMpssNoProvisioning || slot1State != 1 || appCount != 1 ||
        type != 2 || (state != 1 && state != 7) || !aidLength ||
        aidLength > sizeof gMpssSlot1Aid || size - 22 < aidLength + 7) return;
    memcpy(gMpssSlot1Aid, value + 22, aidLength);
    gMpssSlot1AidLength = (uint8_t)aidLength;
}

void receiveMpssReply(void *, QcomQrtr *, uint32_t, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    QcomQmiMessage message = {};
    if (qcom_qmi_parse(data, length, &message)) return;
    if (message.type == QCOM_QMI_INDICATION) receiveMpssPdcIndication(message, node, port);
    if (message.type != QCOM_QMI_RESPONSE) return;
    for (auto &query : gMpssQueries) {
        if (!query.transaction || message.transaction != query.transaction || message.message != query.message ||
            node != query.node || port != query.port) continue;
        query.transaction = 0;
        uint32_t size = 0;
        const uint8_t *result = qcom_qmi_tlv(&message, 0x02, &size);
        if (!result || size != 4 || mpssLe16(result)) {
            IOLog("HOUJI CELL: QMI service=%u msg=0x%x error=%d\n", query.service, message.message,
                  (result && size == 4) ? (int)mpssLe16(result + 2) : -1);
            return;
        }
        if (query.service == kMpssDms && query.message == kMpssSetOperatingMode) {
            if (gMpssRequestedMode == kMpssOnline) {
                gMpssOnlineAccepted = true;
                IOLog("HOUJI CELL: DMS online request accepted\n");
            } else {
                IOLog("HOUJI CELL: DMS low-power request accepted\n");
            }
            return;
        }
        if (query.service == kMpssDms && query.message == kMpssSetFccAuthentication) {
            gMpssFccAuthAccepted = true;
            IOLog("HOUJI CELL: DMS FCC authentication accepted\n");
            return;
        }
        if (query.service == kMpssUim && query.message == kMpssChangeProvisioning) {
            IOLog("HOUJI CELL: UIM slot 1 provisioning request accepted\n");
            return;
        }
        if (query.service == kMpssNas && query.message == kMpssGetNasPreference) {
            IOLog("HOUJI CELL: NAS preferences emergency=%d rat_mask=%d selection=%d domain=%lld\n",
                  (int)mpssScalar(message, 0x10, 1), (int)mpssScalar(message, 0x11, 2),
                  (int)mpssScalar(message, 0x16, 1), (long long)mpssScalar(message, 0x18, 4));
            return;
        }
        if (query.service == kMpssPdc) return; // Selected configs arrive in the token-matched indication.
        const uint8_t *value = qcom_qmi_tlv(&message, query.service == kMpssUim ? 0x10 : 0x01, &size);
        if (!value || !size) {
            IOLog("HOUJI CELL: QMI service=%u msg=0x%x missing status\n", query.service, message.message);
            return;
        }
        switch (query.service) {
        case kMpssDms:
            gMpssOperatingMode = value[0];
            {
                uint32_t reasonBytes=0, restrictionBytes=0;
                const uint8_t *reason=qcom_qmi_tlv(&message,0x10,&reasonBytes);
                const uint8_t *restriction=qcom_qmi_tlv(&message,0x11,&restrictionBytes);
                IOLog("HOUJI CELL: DMS mode=%u offline_reason=%lld reason_bytes=%u hardware_restricted=%d restriction_bytes=%u\n",
                      gMpssOperatingMode,
                      (long long)(reason && (reasonBytes == 2 || reasonBytes == 4) ?
                                  mpssScalar(message, 0x10, reasonBytes) : -1),
                      reasonBytes, (restriction && restrictionBytes == 1) ? restriction[0] : -1, restrictionBytes);
            }
            break;
        case kMpssUim:
            updateMpssCardStatus(value, size);
            break;
        case kMpssNas:
            if (size >= 5 && value[4] <= size - 5) {
                gMpssNasRegistered = (value[0] == 1u);
                gMpssNasPsAttached = (value[2] == 1u);
                uint32_t plmnSize = 0;
                const uint8_t *plmn = qcom_qmi_tlv(&message, 0x12, &plmnSize);
                IOLog("HOUJI CELL: NAS registration=%u cs=%u ps=%u radio=%d mcc=%d mnc=%d\n",
                      (unsigned)value[0], (unsigned)value[1], (unsigned)value[2], value[4] ? value[5] : -1,
                      (plmn && plmnSize >= 4) ? (int)mpssLe16(plmn) : -1,
                      (plmn && plmnSize >= 4) ? (int)mpssLe16(plmn + 2) : -1);
            }
            break;
        case kMpssWds:
            IOLog("HOUJI CELL: WDS packet_status=%u\n", (unsigned)value[0]);
            break;
        }
        return;
    }
}

void mpssGlinkState(void *, QcomGlinkChannel *, int up) {
    IOLog("HOUJI CELL: MPSS IPCRTR up=%d\n", up);
    gMpssHead = gMpssQueued = 0;
    gMpssHello = false;
    gMpssOperatingMode=255;gMpssOnlineAttempts=0;gMpssOnlineAccepted=false;
    gMpssFccAuthAttempted=false;gMpssFccAuthAccepted=false;
    gMpssLowPowerRequested = false;
    gMpssPrimaryGw = kMpssNoProvisioning;
    gMpssSlot1AidLength = 0;
    gMpssProvisionAttempted = false;
    gMpssNasPreferenceRequested = false;
    gMpssPdcRequests = 0;
    gMpssLocatorRequests = gMpssLocatorAnswers = 0;
    gMpssLocatorLastMessage = 0;
    gMpssLocatorLastService[0] = 0;
    for (auto &query : gMpssQueries) query.transaction = 0;
    if (!up) return;
    qcom_qrtr_init(&gMpssQrtr, 1, sendMpssQrtr, nullptr);
    if (!gMpssQrtrTxBuf) gMpssQrtrTxBuf = static_cast<uint8_t *>(IOMalloc(4096));
    if (gMpssQrtrTxBuf) { gMpssQrtr.tx_buf = gMpssQrtrTxBuf; gMpssQrtr.tx_buf_size = 4096u; }
    gMpssQrtr.on_server = mpssQrtrServerHook;
    gMpssQrtr.on_lookup = mpssQrtrLookupHook;
    gMpssQrtr.on_unrouted = mpssQrtrUnroutedHook;
    gMpssQrtr.hook_context = nullptr;
    gMinkProbeLogged = 0;
    qcom_qrtr_bind(&gMpssQrtr, kMpssPort, receiveMpssReply, nullptr);
    if (gMpssRmtfsReady)
        qcom_qrtr_add_service(&gMpssQrtr, 14, 1, 0x4001, receiveMpssRmtfs, nullptr);
    qcom_qrtr_add_service(&gMpssQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, 0x4002, receiveMpssLocator, nullptr);
    qcom_qrtr_add_service(&gMpssQrtr, kQwesService, kQwesInstance, kQwesPort, receiveMpssQwes, nullptr);
    {
        int minkProbe = 1;
        PE_parse_boot_argn("houji-mink-probe", &minkProbe, sizeof minkProbe);
        if (minkProbe) {
            qcom_qrtr_add_service(&gMpssQrtr, kMinkSvc5009, kMinkInst5009, kMinkPort5009, receiveMpssMinkProbe, nullptr);
            qcom_qrtr_add_service(&gMpssQrtr, kMinkSvc5013, kMinkInst5013, kMinkPort5013, receiveMpssMinkProbe, nullptr);
        }
    }
    {
        static const QcomTftpOps kTftpOps = {mpssTftpOpenRo, mpssTftpReadRo, mpssTftpCloseRo, mpssTftpSend, mpssTftpLog, nullptr};
        if (!gMpssTftp) gMpssTftp = static_cast<QcomTftpServer *>(IOMalloc(sizeof(QcomTftpServer)));
        if (gMpssTftp) { qcom_tftp_init(gMpssTftp, 0x4003, 0x4010, &kTftpOps); gMpssTftpReady = true; }
        qcom_qrtr_add_service(&gMpssQrtr, QCOM_TFTP_SERVICE, QCOM_TFTP_INSTANCE_MSS, 0x4003, receiveMpssTftpReq, nullptr);
        for (unsigned ti = 0; ti < QCOM_TFTP_MAX_SESSIONS; ++ti)
            qcom_qrtr_bind(&gMpssQrtr, 0x4010u + ti, receiveMpssTftpTid, nullptr);
    }
    gMpssNasRegistered = false;
    gMpssNasPsAttached = false;
#ifdef HOUJI_ENABLE_CELL_DATA_TEST
    houji_cell_data::reset();
#endif
    if (gMpssDataEnabled) {
        qcom_qrtr_add_service(&gMpssQrtr, HOUJI_IPA_QMI_SERVICE, HOUJI_IPA_QMI_HOST_INSTANCE,
                              0x4004u, receiveMpssIpaSrv, nullptr);
        qcom_qrtr_bind(&gMpssQrtr, 0x4005u, receiveMpssIpaCli, nullptr);
#ifdef HOUJI_ENABLE_CELL_DATA_TEST
        if (!gMpssBasebandEnabled) {
            qcom_qrtr_bind(&gMpssQrtr, houji_cell_data::kPortDataClient, receiveMpssDataCli, nullptr);
            houji_ipa_set_rx_callback(houji_cell_data::onRxIp);
        }
#endif
    }
    if (gMpssBasebandEnabled) {
        coachz_baseband_configure(mpssBasebandSend, mpssBasebandDelClient);
        gMpssNextBbReport = 0;
        gMpssBbReportSec = 0;
    }
    qcom_qrtr_start(&gMpssQrtr);
    gMpssNextQuery = 0;
}

void mpssAtState(void *, QcomGlinkChannel *, int up) {
    IOLog("HOUJI CELL: DS AT channel up=%d step=%u awaiting=%d\n",
          up, (unsigned)gMpssAtStep, gMpssAtWaiting);
    if (!up) {
        const bool confirmReset = gMpssAtUseReset &&
            ((gMpssAtStep == MpssAtStep::Enable && gMpssAtWaiting) || gMpssAtStep == MpssAtStep::ReadAfter);
        gMpssAtWaiting = false;
        gMpssAtStep = confirmReset ? MpssAtStep::ReadAfter : MpssAtStep::Done;
        if (confirmReset) clock_interval_to_deadline(1500, kMillisecondScale, &gMpssAtVerifyAfter);
    }
}

void skipAtSpace(const char *&text) {
    while (*text == ' ' || *text == '\t') ++text;
}

int readAtNumber(const char *&text) {
    skipAtSpace(text);
    if (*text < '0' || *text > '9') return -1;
    int value = 0;
    while (*text >= '0' && *text <= '9' && value <= 127)
        value = value * 10 + *text++ - '0';
    if (value > 127) return -1;
    skipAtSpace(text);
    return value;
}

bool atListIncludesOne(const char *&text, bool &includesOne) {
    skipAtSpace(text);
    if (*text++ != '(') return false;
    includesOne = false;
    for (;;) {
        const int first = readAtNumber(text);
        if (first < 0) return false;
        int last = first;
        if (*text == '-') {
            ++text;
            last = readAtNumber(text);
            if (last < first) return false;
        }
        if (first <= 1 && last >= 1) includesOne = true;
        if (*text == ')') {
            ++text;
            skipAtSpace(text);
            return true;
        }
        if (*text++ != ',') return false;
    }
}

void mpssAtResultLine() {
    const char *line = gMpssAtLine;
    if (!strncmp(line, "+CFUN:", 6) && gMpssAtStep != MpssAtStep::Enable) {
        const char *value = line + 6;
        if (gMpssAtStep == MpssAtStep::ReadCapabilities) {
            bool full = false, reset = false;
            gMpssAtSupportsReset = atListIncludesOne(value, full) && *value++ == ',' &&
                                  atListIncludesOne(value, reset) && !*value && full && reset;
        } else {
            const int mode = readAtNumber(value);
            if (mode >= 0 && !*value) gMpssAtFunction = mode;
        }
        return;
    }
    const bool ok = !strcmp(line, "OK");
    if (!ok && strcmp(line, "ERROR") && strncmp(line, "+CME ERROR:", 11)) return;
    gMpssAtWaiting = false;
    const MpssAtStep step = gMpssAtStep;
    gMpssAtStep = MpssAtStep::Done;
    if (step == MpssAtStep::ReadCapabilities) {
        IOLog("HOUJI CELL: AT CFUN capability result=%d reset_supported=%d\n", ok, gMpssAtSupportsReset);
        if (ok && gMpssAtSupportsReset) {
            gMpssAtUseReset = true;
            gMpssAtStep = MpssAtStep::Enable;
            // Let the recovery log worker persist the reported capability before the reset.
            clock_interval_to_deadline(5500, kMillisecondScale, &gMpssAtResetAfter);
        }
        return;
    }
    if (step == MpssAtStep::Enable) {
        IOLog("HOUJI CELL: AT CFUN full-function reset=%d result=%d\n", gMpssAtUseReset, ok);
        if (ok) {
            gMpssAtStep = MpssAtStep::ReadAfter;
            if (gMpssAtUseReset) clock_interval_to_deadline(1500, kMillisecondScale, &gMpssAtVerifyAfter);
        }
        return;
    }
    IOLog("HOUJI CELL: AT CFUN query after_enable=%d result=%d value=%d\n",
          step == MpssAtStep::ReadAfter, ok, gMpssAtFunction);
    if (step == MpssAtStep::ReadBefore && ok && gMpssOperatingMode == kMpssOffline) {
        if (gMpssAtFunction == 0 || gMpssAtFunction == 4)
            gMpssAtStep = MpssAtStep::Enable;
        if (gMpssAtFunction == 7 && gMpssAtAllowReset)
            gMpssAtStep = MpssAtStep::ReadCapabilities;
    }
}

void mpssAtReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    for (uint32_t i = 0; i < length && gMpssAtWaiting; ++i) {
        if (data[i] == '\r' || data[i] == '\n') {
            if (!gMpssAtDiscardLine && gMpssAtLineLength) {
                gMpssAtLine[gMpssAtLineLength] = 0;
                mpssAtResultLine();
            }
            gMpssAtLineLength = 0;
            gMpssAtDiscardLine = false;
        } else if (gMpssAtLineLength + 1 < sizeof gMpssAtLine) {
            gMpssAtLine[gMpssAtLineLength++] = (char)data[i];
        } else {
            gMpssAtDiscardLine = true;
        }
    }
}

void serviceMpssAt() {
    if (!gMpssAtChannel || !gMpssAtChannel->up || gMpssAtStep == MpssAtStep::Done) return;
    if (gMpssAtWaiting) {
        if (mach_absolute_time() >= gMpssAtDeadline) {
            IOLog("HOUJI CELL: AT CFUN timeout step=%u\n", (unsigned)gMpssAtStep);
            gMpssAtWaiting = false;
            gMpssAtStep = MpssAtStep::Done;
        }
        return;
    }
    if (gMpssPrimaryGw != 0) return;
    const bool enable = gMpssAtStep == MpssAtStep::Enable;
    if (enable && gMpssAtUseReset && mach_absolute_time() < gMpssAtResetAfter) return;
    if (gMpssAtStep == MpssAtStep::ReadAfter && mach_absolute_time() < gMpssAtVerifyAfter) return;
    if (enable && gMpssOperatingMode != kMpssOffline) {
        gMpssAtStep = MpssAtStep::Done;
        return;
    }
    const char *command = "AT+CFUN?\r";
    if (gMpssAtStep == MpssAtStep::ReadCapabilities) command = "AT+CFUN=?\r";
    if (enable) command = gMpssAtUseReset ? "AT+CFUN=1,1\r" : "AT+CFUN=1\r";
    if (qcom_glink_send(&gMpssGlink, gMpssAtChannel, command, (uint32_t)strlen(command)) != QcomGlinkOk) return;
    gMpssAtFunction = -1;
    gMpssAtSupportsReset = false;
    gMpssAtLineLength = 0;
    gMpssAtDiscardLine = false;
    gMpssAtWaiting = true;
    clock_interval_to_deadline(8000, kMillisecondScale, &gMpssAtDeadline);
    IOLog("HOUJI CELL: AT CFUN sent step=%u\n", (unsigned)gMpssAtStep);
}

void mpssGlinkReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    const uint32_t previous = gMpssQrtr.remote_count;
    qcom_qrtr_receive(&gMpssQrtr, data, length);
    for (uint32_t i = previous; i < gMpssQrtr.remote_count; ++i) {
        const auto &server = gMpssQrtr.remote[i];
        IOLog("HOUJI CELL: server service=0x%x instance=0x%x node=%u port=%u\n",
              server.service, server.instance, server.node, server.port);
        /* IPA/Baseband NEW_SERVER already dispatched by mpssQrtrServerHook */
    }
    if (length >= QCOM_QRTR_HEADER && data[0] == 1 && data[4] == QCOM_QRTR_DATA &&
        gMpssQrtr.rx_unrouted && gMpssQrtr.rx_unrouted <= 8) {
        QcomQmiMessage message = {};
        if (!qcom_qmi_parse(data + QCOM_QRTR_HEADER, length - QCOM_QRTR_HEADER, &message))
            IOLog("HOUJI CELL: unrouted QMI type=%u msg=0x%x bytes=%u\n",
                  (unsigned)message.type, (unsigned)message.message, message.length);
    }
}

void readMpssCrash() {
    QcomSmemPartition part = {};
    uint32_t at = 0, bytes = 0;
    int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part);
    if (!rc) rc = qcom_smem_find(&gSmem, &part, 421, &at, &bytes);
    IOLog("HOUJI CELL: MPSS crash item421 rc=%d bytes=%u\n", rc, bytes);
    if (rc || !bytes) return;
    char reason[256];
    unsigned n = 0;
    for (; n < sizeof reason - 1 && n < bytes; ++n) {
        const unsigned index = at + n;
        const uint8_t ch = (uint8_t)(rd(gSmemW, index & ~3u) >> ((index & 3) * 8));
        if (!ch) break;
        reason[n] = (ch >= 32 && ch < 127) ? (char)ch : '.';
    }
    reason[n] = 0;
    IOLog("HOUJI CELL: MPSS crash reason=%s\n", reason);
}

bool selectMpssMode(bool provision, uint8_t &mode) {
    int enabled = 0;
    if (gMpssAtChannel || !PE_parse_boot_argn("houji-cell-online", &enabled, sizeof enabled) ||
        (enabled != 1 && enabled != 2) || gMpssOnlineAccepted || gMpssOnlineAttempts >= 3 ||
        (provision && gMpssPrimaryGw != 0)) return false;
    if (gMpssOperatingMode == kMpssOffline && enabled == 2) {
        if (gMpssLowPowerRequested) return false;
        mode = kMpssLowPower;
        return true;
    }
    if (gMpssOperatingMode != kMpssLowPower && gMpssOperatingMode != kMpssOffline && gMpssOperatingMode != kMpssPersistentLowPower) return false;
    mode = kMpssOnline;
    return true;
}

void queryMpssStatus() {
    int provisionSlot1 = 0;
    const bool provision = PE_parse_boot_argn("houji-uim-slot1", &provisionSlot1, sizeof provisionSlot1) &&
                           provisionSlot1 == 1;
    int diagnostic = 0;
    const bool collectPreferences = PE_parse_boot_argn("houji-cell-diag", &diagnostic, sizeof diagnostic) &&
                                    diagnostic == 1 && (!provision || gMpssPrimaryGw == 0);
    int fccAuth = 0;
    const bool requestFccAuth = PE_parse_boot_argn("houji-cell-fcc", &fccAuth, sizeof fccAuth) && fccAuth == 1;
    for (auto &query : gMpssQueries) {
        const bool setMode = query.service == kMpssDms && query.message == kMpssSetOperatingMode;
        const bool authenticateFcc = query.service == kMpssDms && query.message == kMpssSetFccAuthentication;
        const bool setProvision = query.service == kMpssUim && query.message == kMpssChangeProvisioning;
        const bool getNasPreference = query.service == kMpssNas && query.message == kMpssGetNasPreference;
        const bool getPdcConfig = query.service == kMpssPdc;
        if (query.transaction)
            IOLog("HOUJI CELL: QMI service=%u msg=0x%x timeout\n", query.service, query.message);
        query.transaction = 0;
        if (setProvision && (!provision || gMpssProvisionAttempted || !gMpssSlot1AidLength)) continue;
        if (authenticateFcc && (!requestFccAuth || gMpssFccAuthAttempted ||
            (gMpssOperatingMode != kMpssOffline && gMpssOperatingMode != kMpssLowPower) ||
            (provision && gMpssPrimaryGw != 0))) continue;
        if (setMode && requestFccAuth && !gMpssFccAuthAccepted) continue;
        if (getNasPreference && (!collectPreferences || gMpssNasPreferenceRequested)) continue;
        if (getPdcConfig && (!collectPreferences || gMpssPdcRequests >= 2)) continue;
        uint8_t mode = kMpssOnline;
        if (setMode && !selectMpssMode(provision, mode)) continue;
        const int remote = qcom_qrtr_find_remote(&gMpssQrtr, query.service);
        if (remote < 0) continue;
        const auto &server = gMpssQrtr.remote[remote];
        if (!++gMpssTxn) ++gMpssTxn;
        uint8_t request[QCOM_QMI_HEADER + 10 + sizeof gMpssSlot1Aid] = {
            QCOM_QMI_REQUEST, (uint8_t)gMpssTxn, (uint8_t)(gMpssTxn >> 8),
            (uint8_t)query.message, (uint8_t)(query.message >> 8)
        };
        if (setMode) {
            const uint8_t operatingMode[] = {0x01, 1, 0, mode};
            request[5] = sizeof operatingMode;
            memcpy(request + QCOM_QMI_HEADER, operatingMode, sizeof operatingMode);
        } else if (setProvision) {
            const uint8_t aidLength = gMpssSlot1AidLength;
            // TLV 1 activates primary GW. TLV 0x10 names slot 1 and its USIM AID.
            const uint8_t activation[] = {0x01, 2, 0, 0, 1, 0x10, (uint8_t)(2 + aidLength), 0, 1, aidLength};
            request[5] = (uint8_t)(sizeof activation + aidLength);
            memcpy(request + QCOM_QMI_HEADER, activation, sizeof activation);
            memcpy(request + QCOM_QMI_HEADER + sizeof activation, gMpssSlot1Aid, aidLength);
        } else if (getPdcConfig) {
            const uint8_t type = gMpssPdcRequests; // Platform (0) then software (1).
            const uint8_t selection[] = {0x01, 4, 0, type, 0, 0, 0, 0x10, 4, 0, (uint8_t)(type + 1), 0, 0, 0};
            request[5] = sizeof selection;
            memcpy(request + QCOM_QMI_HEADER, selection, sizeof selection);
        }
        const uint32_t bytes = QCOM_QMI_HEADER + request[5];
        if (!qcom_qrtr_send_data(&gMpssQrtr, kMpssPort, server.node, server.port, request, bytes)) {
            if (getNasPreference) gMpssNasPreferenceRequested = true;
            if (getPdcConfig) {
                IOLog("HOUJI CELL: PDC selected config query type=%u\n", (unsigned)gMpssPdcRequests);
                ++gMpssPdcRequests;
            }
            if (setProvision) {
                gMpssProvisionAttempted = true;
                IOLog("HOUJI CELL: UIM slot 1 provisioning requested\n");
            }
            if (authenticateFcc) {
                gMpssFccAuthAttempted = true;
                IOLog("HOUJI CELL: DMS FCC authentication requested\n");
            }
            if (setMode) {
                gMpssRequestedMode = mode;
                if (mode == kMpssLowPower) {
                    gMpssLowPowerRequested = true;
                    IOLog("HOUJI CELL: DMS low-power requested before online\n");
                } else {
                    ++gMpssOnlineAttempts;
                    IOLog("HOUJI CELL: DMS online attempt=%u\n", gMpssOnlineAttempts);
                }
            }
            query.transaction = gMpssTxn;
            query.node = server.node;
            query.port = server.port;
        }
    }
    IOLog("HOUJI CELL: RMTFS sectors read=%llu written=%llu\n",
          (unsigned long long)gMpssRmtfs.read_sectors,(unsigned long long)gMpssRmtfs.written_sectors);
    IOLog("HOUJI CELL: QRTR node=%u servers=%u dms=%d uim=%d nas=%d wds=%d\n", gMpssQrtr.remote_node,
          gMpssQrtr.remote_count, qcom_qrtr_find_remote(&gMpssQrtr, kMpssDms) >= 0,
          qcom_qrtr_find_remote(&gMpssQrtr, kMpssUim) >= 0, qcom_qrtr_find_remote(&gMpssQrtr, kMpssNas) >= 0,
          qcom_qrtr_find_remote(&gMpssQrtr, kMpssWds) >= 0);
    if (gMpssTftp) IOLog("HOUJI CELL: TFTP rrq_ok=%u rrq_err=%u wrq_ok=%u sent=%llu recv=%llu tx_refused=%u\n",
          gMpssTftp->rrq_ok, gMpssTftp->rrq_err, gMpssTftp->wrq_ok,
          (unsigned long long)gMpssTftp->bytes_sent, (unsigned long long)gMpssTftp->bytes_recv,
          gMpssQrtr.tx_refused);
    IOLog("HOUJI CELL: SERVLOC requests=%u answers=%u last_msg=0x%x last_service=%s\n",
          gMpssLocatorRequests, gMpssLocatorAnswers, gMpssLocatorLastMessage, gMpssLocatorLastService);
    if (gMpssDataEnabled) houji_ipa_report();
}

void serviceMpssGlink() {
    if (!gMpssChannel) return;
    uint32_t state = 0, changed = 0;
    if (qcom_smp2p_service(&gMpssP2p, "slave-kernel", &state, &changed))
        ring(kMpssIpcc, QCOM_IPCC_SIGNAL_SMP2P);
    const int received = (state & kFatal) ? -EIO : qcom_glink_poll(&gMpssGlink);
    if (received < 0) {
        IOLog("HOUJI CELL: MPSS GLINK rc=%d state=0x%x\n", received, state);
        if (state & kFatal) readMpssCrash();
        IOLog("HOUJI CELL: link stats rx=%u bad=%u unrouted=%u tx=%u refused=%u opens=%s\n",
              gMpssQrtr.rx_packets, gMpssQrtr.rx_bad, gMpssQrtr.rx_unrouted,
              gMpssQrtr.tx_packets, gMpssQrtr.tx_refused, gMpssGlink.unknown_names);
        wr(gIpcc, QCOM_IPCC_RECV_DISABLE, qcom_ipcc_id(kMpssIpcc, QCOM_IPCC_SIGNAL_GLINK_QMP));
        gMpssChannel = nullptr;
        return;
    }
    if (gMpssChannel->up && mach_absolute_time() >= gMpssNextQuery) {
        if (gMpssQrtr.hello_received) {
            gMpssHello = true;
            if (!gMpssBasebandEnabled) {
                queryMpssStatus();
            } else {
                gMpssBbReportSec += 5;
                if (gMpssBbReportSec <= 60 || (gMpssBbReportSec % 20) == 0) {
                    IOLog("HOUJI CELL LINK: t=%u s smp2p=0x%x glink(rx=%u tx=%u drop=%u rxd_retry=%u ireq=%u) qrtr(rx=%u tx=%u ref=%u res=%u/%u/%u unrt=%u bad=%u) q=%u/%u sdrop=%u\n",
                          gMpssBbReportSec, state,
                          gMpssGlink.rx_messages, gMpssGlink.tx_messages, gMpssGlink.dropped,
                          gMpssGlink.rx_done_retried, gMpssGlink.intent_reqs,
                          gMpssQrtr.rx_packets, gMpssQrtr.tx_packets, gMpssQrtr.tx_refused,
                          gMpssQrtr.resumes_sent, gMpssQrtr.resumes_retried, gMpssQrtr.resumes_dropped,
                          gMpssQrtr.rx_unrouted, gMpssQrtr.rx_bad,
                          gMpssQueued, gMpssQueuePeak, gMpssSendDrops);
                    if (gMpssDataEnabled) houji_ipa_report();
                    coachz_baseband_report(gMpssBbReportSec);
                }
            }
        } else {
            if (gMpssHello) mpssGlinkState(nullptr, gMpssChannel, 1);
            else qcom_qrtr_start(&gMpssQrtr);
            IOLog("HOUJI CELL: waiting for QRTR hello packets=%u bad=%u\n", gMpssQrtr.rx_packets, gMpssQrtr.rx_bad);
        }
        clock_interval_to_deadline(5000, kMillisecondScale, &gMpssNextQuery);
    }
    qcom_qrtr_flush_resumes(&gMpssQrtr);
    drainMpssQueue();
    serviceMpssIpaSmp2p();
    if (gMpssDataEnabled) {
        houji_ipa_poll();
#ifdef HOUJI_ENABLE_CELL_DATA_TEST
        if (!gMpssBasebandEnabled) {
            houji_cell_data::step(&gMpssQrtr, gMpssNasRegistered && gMpssNasPsAttached);
        }
#endif
    }
    if (gMpssBasebandEnabled) {
        coachz_baseband_poll();
    }
    serviceMpssAt();
    qcom_qrtr_flush_resumes(&gMpssQrtr);
    drainMpssQueue();
}

int startMpssGlink() {
    QcomSmemPartition part = {};
    int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kMpssSmemHost, &part);
    if (rc) return rc;
    uint32_t desc = 0, tx = 0, rx = 0, descBytes = 0, txBytes = 0, rxBytes = 0;
    if ((rc = qcom_smem_find(&gSmem, &part, kItemGlinkDesc, &desc, &descBytes)) ||
        (rc = qcom_smem_find(&gSmem, &part, kItemGlinkTx, &tx, &txBytes)) ||
        (rc = qcom_smem_find(&gSmem, &part, kItemGlinkRx, &rx, &rxBytes))) return rc;
    if (((desc | tx | rx) & 3) || descBytes < 16 || txBytes != kGlinkFifo || rxBytes != kGlinkFifo)
        return -EINVAL;
    auto *d = reinterpret_cast<volatile uint32_t *>(gSmemW.va + desc);
    // The AP owns TX head and RX tail. Refuse to reset a previously opened AP endpoint.
    if (d[1] || d[2] || d[0] >= txBytes || d[3] >= rxBytes) return -EBUSY;
    const QcomGlinkFifo txFifo = {&d[1], &d[0], gSmemW.va + tx, txBytes};
    const QcomGlinkFifo rxFifo = {&d[3], &d[2], gSmemW.va + rx, rxBytes};
    qcom_glink_init(&gMpssGlink, txFifo, rxFifo, kickMpssGlink, nullptr);
    const QcomGlinkClient client = {mpssGlinkState, mpssGlinkReceive};
    if (!gMpssIntents) gMpssIntents = static_cast<uint8_t *>(IOMalloc(kMpssLocalIntents * 4096));
    if (!gMpssQueue) gMpssQueue = static_cast<MpssPacket *>(IOMalloc(kMpssQueueCap * sizeof(MpssPacket)));
    if (!gMpssIntents || !gMpssQueue) return -ENOMEM;
    gMpssChannel = qcom_glink_channel(&gMpssGlink, "IPCRTR", 4096, kMpssLocalIntents, gMpssIntents, &client, nullptr, 1);
    if (!gMpssChannel) return -ENOSPC;
    int atProbe = 0;
    if (PE_parse_boot_argn("houji-cell-at", &atProbe, sizeof atProbe) && (atProbe == 1 || atProbe == 2)) {
        gMpssAtAllowReset = atProbe == 2;
        const QcomGlinkClient atClient = {mpssAtState, mpssAtReceive};
        if (!gMpssAtIntents) gMpssAtIntents = static_cast<uint8_t *>(IOMalloc(2 * 0x4000));
        gMpssAtChannel = gMpssAtIntents ? qcom_glink_channel(&gMpssGlink, "DS", 0x4000, 2, gMpssAtIntents, &atClient, nullptr, 1) : nullptr;
        IOLog("HOUJI CELL: DS AT registration=%d\n", gMpssAtChannel != nullptr);
    }
    wr(gIpcc, QCOM_IPCC_RECV_ENABLE, qcom_ipcc_id(kMpssIpcc, QCOM_IPCC_SIGNAL_GLINK_QMP));
    IOLog("HOUJI CELL: MPSS GLINK attached rx_pending=%u\n", d[3]);
    serviceMpssGlink();
    return 0;
}

// One shot in the serialized ADSP worker. PAS-owned resources and proxy votes
// stay pinned until the timed recovery reboot, including on partial startup.
void startMpss() {
    static Image dtb, modem;
    if (houji_mpss_unmanaged() != 0x1f) return;
    int low = 0, ipa = 0, dataMode = 0;
    gMpssBasebandEnabled = coachz_baseband_enabled() != 0;
    gMpssDataEnabled = gMpssBasebandEnabled || (PE_parse_boot_argn("houji-cell-data", &dataMode, sizeof dataMode) && dataMode == 1);
    gIpaProbeEnabled = gMpssDataEnabled || (PE_parse_boot_argn("houji-ipa-probe", &ipa, sizeof ipa) && ipa >= 1 && ipa <= 3);
    if (PE_parse_boot_argn("houji-mpss-low", &low, sizeof(low)) && low == 1) {
        const int mapped = mapMpssMetadata();
        IOLog("HOUJI MPSS: low_map_rc=%d\n", mapped);
        if (mapped) return;
    }
    int rc = openImage(dtb, "modem_dtb");
    if (!rc) rc = openImage(modem, "modem");
    if (!rc && (dtb.mdt.min_address != 0x9b000000 || qcom_mdt_span(&dtb.mdt) > 0x80000 ||
                modem.mdt.min_address != 0x8bc00000 || qcom_mdt_span(&modem.mdt) > 0xf400000))
        rc = -22;
    // Match qcom_q6v5_pas: prepare the DTB in the load phase, then
    // enable proxy rails before authenticating it in the start phase.
    if (!rc) rc = assignMpssPools();
    int useRmtfs = 0;
    if (!rc && PE_parse_boot_argn("houji-rmtfs", &useRmtfs, sizeof(useRmtfs)) && useRmtfs == 1) {
        const int rmtfs = prepareMpssRmtfs();
        IOLog("HOUJI CELL: RMTFS prepare=%d\n", rmtfs);
        if (rmtfs) rc=rmtfs;
    }
    if (!rc) rc = stageMpssImage(dtb, 38, 0x9b000000, 0x80000);
    if (!rc) {
        rc = mpssPower();
        IOLog("HOUJI MPSS: power_rc=%d\n", rc);
    }
    if (!rc && gMpssDataEnabled) {
        native_ufs_flush_logs_now();
        int irc = houji_ipa_prepare_smmu(mpssIpaQmiSend, nullptr);
        IOLog("HOUJI IPA: smmu_rc=%d\n", irc);
        native_ufs_flush_logs_now();
        if (!irc) irc = probeIpaFirmware(1);
        IOLog("HOUJI IPA: pas15_rc=%d\n", irc);
        native_ufs_flush_logs_now();
        if (!irc) irc = houji_ipa_config_and_setup();
        IOLog("HOUJI IPA: full_bringup_rc=%d\n", irc);
        native_ufs_flush_logs_now();
    } else if (!rc && gIpaProbeEnabled) {
        IOLog("HOUJI IPA: firmware_probe_rc=%d\n", probeIpaFirmware(ipa));
    }
    if (!rc) rc = resetMpssImage(38);
    if (!rc) rc = stageMpssImage(modem, 4, 0x8bc00000, 0xf400000);
    if (!rc) {
        ring(kMpssIpcc, QCOM_IPCC_SIGNAL_SMP2P);
        rc = resetMpssImage(4);
    }
    release(dtb);
    release(modem);
    if (!rc) rc = awaitMpssReady();
    IOLog("HOUJI MPSS: startup_rc=%d\n", rc);
    surveyMpssChannel();
    if (!rc) IOLog("HOUJI CELL: MPSS GLINK start_rc=%d\n", startMpssGlink());
}

void adspWorker() {
    if(!mapWindow(gSmemW,kSmem,kSmemSize) || !mapWindow(gMutex,kMutex,0x1000) ||
       !mapWindow(gIpcc,kIpcc,0x1000) || !mapWindow(gAoss,kAoss,0x1000) || !mapWindow(gRsc,kRscDrv,0x10000)) {
        fail(StMapped,-12);return;
    }
    gSmem={gSmemW.va,(uint32_t)kSmemSize};gLayout=qcom_rsc_layout(rd(gRsc,0));
    stage(StMapped);survey();stage(StSurveyed);
    surveyMpss();
    if(!(native_adsp_stats[4]&(1<<8)) || !start() || !startGlink())return;
    if (gMpssRequested) startMpss();
    houji_audio_start(gMpssLowBase);
    houji_fastrpc_launch();
    bool adspDead = false;
    uint64_t nextAdspReport = 0;
    uint32_t adspReportSec = 0;
    clock_interval_to_deadline(5000, kMillisecondScale, &nextAdspReport);
    for(;;) {
        if (!adspDead) {
            serviceSmp2p();
            applyClients();
            serviceGlink();
            if (&houji_qrtr_poll) houji_qrtr_poll();
            if ((gSlave & kFatal) || gGlink.broken) {
                readCrashReason();
                houji_adsp_log_state("fatal");
                IOLog("HOUJI ADSP: loop exit slave=0x%x broken=%d text='%s'\n", gSlave, gGlink.broken, native_adsp_text);
                for (unsigned i = 0; i < gClientCount; i++) clientState(&gClients[i], gClients[i].glink, 0);
                fail(StChannel, -5);
                adspDead = true;
                if (!gMpssChannel) return;
            }
            if (!adspDead && gHandedOver && gProxyHeld) {
                int rc = vote(0, 0, gMpssRequested);
                if (rc) {
                    fail(StRails, rc);
                    adspDead = true;
                    if (!gMpssChannel) return;
                }
            }
            if (!adspDead && mach_absolute_time() >= nextAdspReport) {
                adspReportSec += (adspReportSec < 60u) ? 5u : 60u;
                if (adspReportSec <= 60u || (adspReportSec % 60u) == 0u) {
                    char tag[16];
                    snprintf(tag, sizeof(tag), "t=%us", adspReportSec);
                    houji_adsp_log_state(tag);
                }
                clock_interval_to_deadline(adspReportSec < 60u ? 5000u : 60000u, kMillisecondScale, &nextAdspReport);
            }
        }
        bool pending = false;
        if (!adspDead) {
            IOLockLock(gClientLock);
            for (unsigned i = 0; i < gClientCount; i++) pending |= gClients[i].count != 0;
            IOLockUnlock(gClientLock);
        }
        const uint32_t waitMs = gMpssChannel
            ? (gMpssBasebandEnabled ? 2u : ((gMpssQueued || gMpssDataEnabled) ? 10u : 250u))
            : (pending ? 10u : 250u);
        const uint32_t ev = waitEvents(waitMs) | ((!adspDead && pending) ? kEvSend : 0u);
        if (!adspDead) service(ev);
        else if (ev & kEvAop) qcom_qmp_step(&gQmp);
        if (gMpssChannel) serviceMpssGlink();
    }
}
}  // namespace

extern "C" HoujiAdspChannel *houji_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count, int initiator,
                                                const HoujiAdspClient *client, void *context) {
    if (!gClientLock || !name || !client || !intent_size || intent_size>4096 || strlen(name)>=QCOM_GLINK_NAME || !intent_count || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) return nullptr;
    uint8_t *storage = static_cast<uint8_t *>(IOMalloc((vm_size_t)intent_size * intent_count));
    Message *queue = static_cast<Message *>(IOMalloc(sizeof(Message) * kQueue));
    IOLockLock(gClientLock);
    HoujiAdspChannel *c = gClientCount < kClients && storage && queue ? &gClients[gClientCount] : nullptr;
    if (c) {
        bzero(c, sizeof *c);
        strlcpy(c->name, name, sizeof c->name);
        c->intent_size = intent_size; c->intent_count = intent_count; c->initiator = initiator;
        c->client = *client; c->context = context; c->storage = storage; c->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!c) {
        if (storage) IOFree(storage, (vm_size_t)intent_size * intent_count);
        if (queue) IOFree(queue, sizeof(Message) * kQueue);
        return nullptr;
    }
    wake(kEvSend);
    return c;
}

extern "C" void houji_adsp_log_state(const char *tag) {
    uint32_t liveSlave = gSlave;
    if (gP2p.in && !qcom_smp2p_check_in(gP2p.in, 0, kRemotePid)) {
        const int idx = qcom_smp2p_find_in(&gP2p, "slave-kernel");
        if (idx >= 0) liveSlave = qcom_smp2p_in_value(&gP2p, idx);
    }
    const uint32_t txH = gGlink.tx.head ? *gGlink.tx.head : 0u;
    const uint32_t txT = gGlink.tx.tail ? *gGlink.tx.tail : 0u;
    const uint32_t rxH = gGlink.rx.head ? *gGlink.rx.head : 0u;
    const uint32_t rxT = gGlink.rx.tail ? *gGlink.rx.tail : 0u;
    uint32_t upMask = 0u, q[4] = {}, rint[4] = {}, lpend[4] = {};
    if (gClientLock) {
        IOLockLock(gClientLock);
        const unsigned n = gClientCount < 4u ? gClientCount : 4u;
        for (unsigned i = 0; i < n; ++i) {
            q[i] = gClients[i].count;
            if (gClients[i].online) upMask |= (1u << i);
            QcomGlinkChannel *gc = gClients[i].glink;
            if (gc) {
                for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
                    if (gc->remote[k].valid && !gc->remote[k].busy) rint[i]++;
                for (unsigned k = 0; k < gc->intent_count && k < QCOM_GLINK_MAX_LOCAL_INTENTS; ++k)
                    if (gc->local[k].rx_done_pending) lpend[i]++;
            }
        }
        IOLockUnlock(gClientLock);
    }
    IOLog("HOUJI ADSP LINK(%s): st=%d slave=0x%x(live=0x%x) brk=%u irqs=%d tx(h=%u t=%u msg=%u) rx(h=%u t=%u msg=%u data=%u drop=%u rxd=%u ireq=%u) ch(up=0x%x q=%u/%u/%u/%u rint=%u/%u/%u/%u rxdp=%u/%u/%u/%u) text='%s'\n",
          tag ? tag : "?", native_adsp_stats[0], gSlave, liveSlave, (unsigned)gGlink.broken, native_adsp_stats[2],
          txH, txT, gGlink.tx_messages, rxH, rxT, gGlink.rx_messages, gGlink.rx_data,
          gGlink.dropped, gGlink.rx_done_retried, gGlink.intent_reqs,
          upMask, q[0], q[1], q[2], q[3], rint[0], rint[1], rint[2], rint[3],
          lpend[0], lpend[1], lpend[2], lpend[3], native_adsp_text);
}

extern "C" int houji_adsp_send(HoujiAdspChannel *c, const void *data, uint32_t length) {
    if (!c || !data || !length) return -2;
    if (length > HOUJI_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(gClientLock);
    if (!c->online || c->count == kQueue) {IOLockUnlock(gClientLock); return -1;}
    Message &m = c->queue[(c->head + c->count) % kQueue];
    memcpy(m.data, data, length);
    m.length = length;
    c->count++;
    IOLockUnlock(gClientLock);
    wake(kEvSend);
    return 0;
}

extern "C" void houji_adsp_run(void) {
    if(native_adsp_stats[0])return;
    gClientLock=IOLockAlloc();if(!gClientLock){fail(StMapped,-12);return;}
    houji_qrtr_start();houji_fastrpc_start();houji_battery_start();houji_audio_channel_register();adspWorker();
    // No clients may use a failed generation. The registered IRQ contexts and
    // any PAS-referenced memory stay alive until this temporary boot resets.
    for(unsigned i=0;i<gClientCount;i++)clientState(&gClients[i],gClients[i].glink,0);
}

extern "C" int coachz_modem_data_send(uint32_t mux, const uint8_t *ip, uint32_t length) {
    const int rc = houji_ipa_send_ip(mux, ip, length);
    return rc < 0 ? -rc : rc;
}

extern "C" void coachz_modem_data_receiver(void (*receiver)(uint32_t mux, const uint8_t *ip, uint32_t length, uint32_t ip_version)) {
    houji_ipa_set_rx_callback(receiver);
}
