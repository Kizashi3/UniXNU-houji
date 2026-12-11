// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji / SM8650) IRIS33 VPU platform glue for QcomIris + iOS 18 VideoToolbox paravirtualization.
// - Safe RPMh TCS-2 polling (NEVER touches IRQ_ENABLE bit 2; serialized with HoujiDvfs DDR BCM via houji_rpmh_tcs2_lock)
// - Kernel-embedded Xiaomi 14 signed vpu33_4v.mbn firmware (zero /private/var/ngpu filesystem race)
// - Paranoid APPS SMMU isolation (strictly picks free bank in [8..67] & free SMR slots >=20, zero collision with UFS/DPU/USB/Wi-Fi/bypass)
// - 588 MHz VideoCC clocks + QCOM_SCM_WAITQ_WAKE PAS auth + boot HFI SYS_INIT self-test + MVS0C auto-suspend
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <mach-o/loader.h>
#include <libkern/crypto/sha2.h>
#include "HoujiIrisInputs.h"
#include "PadIrisHfi.h"
#include "PadQualcommScm.h"
#include "QcomIrisDevice.h"

extern "C" {
#include "QcomMdt.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "Sm8550AppsSmmu.h"
#include "PadIrisClock.h"
#include "ArmSmmu4KLive.h"
#include "QcomIrisMmu.h"

boolean_t pmap_valid_page(ppnum_t);
int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
int armcpu_spi_mask(uint32_t, bool);
int vt_paravirt_attach(void);
IOLock *houji_rpmh_tcs2_lock(void);

extern unsigned long gPhysBase, gPhysSize, gVirtBase;
extern const struct mach_header_64 _mh_execute_header;

extern volatile uint32_t iris_media_stats[14];
extern volatile uint32_t vt_paravirt_stage;
extern volatile uint32_t vt_paravirt_opens;
extern volatile uint32_t vt_paravirt_messages;
extern volatile uint32_t vt_paravirt_sent;
extern volatile uint32_t vt_paravirt_dropped;
extern volatile uint32_t vt_paravirt_refused;
extern volatile uint32_t vt_host_sessions;
extern volatile uint32_t vt_host_frames_in;
extern volatile uint32_t vt_host_frames_out;
extern volatile uint32_t vt_host_errors;
extern volatile uint32_t vt_host_error_stage;
extern volatile int32_t vt_host_error_value;

volatile int32_t houji_video_stats[24];
char houji_video_text[128];
char houji_video_last_log[128];
volatile uint32_t houji_video_smmu_fault;
volatile int houji_vtpv_attach_rc;
}

namespace {
constexpr uint64_t kVpu = HOUJI_IRIS_VPU_BASE;
constexpr uint64_t kVpuSize = HOUJI_IRIS_VPU_BYTES;
constexpr uint64_t kRsc = 0x17a20000ULL;
constexpr uint64_t kCmdDb = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize = 0x20000ULL;
constexpr uint32_t kIntid = 32u + QCOM_IRIS_SPI;
constexpr uint32_t kMvs0Hz = 588000000u;
constexpr uint32_t kRscTcs = 0xd00u;
constexpr unsigned kOwnedTcs = 2u;
constexpr uint32_t kLevelNominal = 256u;
constexpr uint16_t kSids[2] = {HOUJI_IRIS_COMMAND_SID, HOUJI_IRIS_PIXEL_SID};
constexpr unsigned kPollBudget = 1000u;
constexpr uint32_t kSvcBoot = 0x01u, kBootSetRemoteState = 0x0au, kSvcMp = 0x0cu, kMpVideoVar = 0x08u;

struct DevicePage { uint32_t iova; uint64_t physical; };
constexpr DevicePage kDevicePages[3] = {
    {PadIrisTimer, 0x17421000ULL},
    {PadIrisFence, 0x00508000ULL},
    {PadIrisAon,   0x0aae0000ULL},
};

enum Stage { StMapped = 1, StDomain, StQueues, StInterrupt, StThreads, StReady };

struct Window { IOMemoryMap *map; volatile uint8_t *va; uint64_t size; };
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    w.size = size;
    return w.va != nullptr;
}
void unmap(Window &w) { if (w.map) w.map->release(); w = {}; }
void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
uint32_t rd(const Window &w, uint64_t at) { return *reinterpret_cast<volatile uint32_t *>(w.va + at); }
void wr(const Window &w, uint64_t at, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(w.va + at) = value; barrier(); }
uint64_t nowMs() { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000; }

void cleanToPoc(const volatile void *start, size_t length)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    barrier();
}

void fail(int step, int error) { houji_video_stats[1] = error; houji_video_stats[0] = -step; }

struct TablePages {
    struct Page { uint64_t physical; volatile uint64_t *mapping; IOBufferMemoryDescriptor *memory; };
    Page *pages = nullptr;
    size_t count = 0, capacity = 0;
    uint64_t limit = 0;
    ArmSmmu4KTablePages provider = {};

    size_t lowerBound(uint64_t physical) const
    {
        size_t low = 0, high = count;
        while (low < high) {
            const size_t mid = low + (high - low) / 2;
            if (pages[mid].physical < physical) low = mid + 1;
            else high = mid;
        }
        return low;
    }
    static int allocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping)
    {
        auto *self = static_cast<TablePages *>(cookie);
        if (self->count == self->capacity) {
            const size_t size = self->capacity ? self->capacity * 2 : 64;
            Page *made = IONewData(Page, size);
            if (!made) return 1;
            if (self->count) memcpy(made, self->pages, sizeof(Page) * self->count);
            if (self->pages) IODeleteData(self->pages, Page, self->capacity);
            self->pages = made;
            self->capacity = size;
        }
        IOBufferMemoryDescriptor *page = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            4096, (self->limit - 1) & ~UINT64_C(4095));
        if (!page) return 1;
        if (page->prepare() != kIOReturnSuccess) { page->release(); return 1; }
        IOByteCount length = 0;
        const addr64_t at = page->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
        void *virt = page->getBytesNoCopy();
        if (!at || (at & 4095) || at >= self->limit || length < 4096 || !virt) {
            page->complete(); page->release(); return 1;
        }
        memset(virt, 0, 4096);
        cleanToPoc(virt, 4096);
        const size_t i = self->lowerBound(at);
        memmove(self->pages + i + 1, self->pages + i, sizeof(Page) * (self->count - i));
        self->pages[i] = {at, static_cast<volatile uint64_t *>(virt), page};
        ++self->count;
        *physical = at;
        *mapping = static_cast<volatile uint64_t *>(virt);
        return 0;
    }
    static volatile uint64_t *find(void *cookie, uint64_t physical)
    {
        auto *self = static_cast<TablePages *>(cookie);
        const size_t i = self->lowerBound(physical);
        return i < self->count && self->pages[i].physical == physical ? self->pages[i].mapping : nullptr;
    }
    static int overlaps(void *cookie, uint64_t physical, uint64_t bytes)
    {
        auto *self = static_cast<TablePages *>(cookie);
        if (!bytes || !self->count) return 0;
        const size_t i = self->lowerBound(physical > 4095 ? physical - 4095 : 0);
        return i < self->count && self->pages[i].physical < physical + bytes;
    }
};

int publishTable(void *, volatile uint64_t *page, size_t bytes) { cleanToPoc(page, bytes); return 0; }

struct Video {
    Window vpu, gcc, videocc, smmu, rsc;
    IOLock *lock;
    struct qcom_iris_core core;
    struct qcom_iris_vpu_io vpuIo;
    struct pad_iris_clock_io ccIo;
    struct pad_iris_clock_state cc;
    struct sm8550_apps_smmu_domain domain;
    struct qcom_iris_mmu mmu;
    TablePages tables;
    QcomIrisBuffer uc;
    uint32_t faultIntid;
    bool voted, ready, initSignalled;
    IOSimpleLock *irqLock;
    unsigned irqDepth;
    volatile uint32_t irqPending;
    uint64_t suspendAt, recoveryAt;
    uint32_t workPending;
} v;

uint32_t vpuRead(void *, uint32_t offset) { return rd(v.vpu, offset); }
void vpuWrite(void *, uint32_t offset, uint32_t value) { wr(v.vpu, offset, value); }
void delayUs(void *, unsigned us) { IODelay(us); }
uint32_t ccRead(void *, enum pad_iris_clock_window w, uint32_t offset)
{
    return rd(w == PadIrisVideoGcc ? v.gcc : v.videocc, offset);
}
void ccWrite(void *, enum pad_iris_clock_window w, uint32_t offset, uint32_t value)
{
    wr(w == PadIrisVideoGcc ? v.gcc : v.videocc, offset, value);
}
uint32_t smmuRead(void *, uint32_t offset) { return rd(v.smmu, offset); }
void smmuWrite(void *, uint32_t offset, uint32_t value) { wr(v.smmu, offset, value); }
int kitRead32(void *, size_t at, uint32_t *value) { if (at + 4 > v.smmu.size) return 1; *value = rd(v.smmu, at); return 0; }
int kitRead64(void *, size_t at, uint64_t *value)
{
    if (at + 8 > v.smmu.size || (at & 7)) return 1;
    *value = *reinterpret_cast<volatile uint64_t *>(v.smmu.va + at);
    return 0;
}
int kitWrite32(void *, size_t at, uint32_t value) { if (at + 4 > v.smmu.size) return 1; wr(v.smmu, at, value); return 0; }
int kitWrite64(void *, size_t at, uint64_t value)
{
    if (at + 8 > v.smmu.size || (at & 7)) return 1;
    *reinterpret_cast<volatile uint64_t *>(v.smmu.va + at) = value;
    barrier();
    return 0;
}
int kitBarrier(void *) { barrier(); return 0; }

bool scmCall(uint32_t svc, uint32_t cmd, uint32_t args, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0)
{
    const auto res = padScmCall(qcom_scm_fn(svc, cmd), args, a0, a1, a2, a3);
    if (res.transport || res.result) {
        houji_video_stats[12] = (int32_t)res.transport;
        houji_video_stats[13] = (int32_t)res.result;
        return false;
    }
    return true;
}

// Xiaomi 14 SAFE RPMh vote on TCS 2: MXC=nominal(256), MMCX=nominal(256), MM1 enabled.
// CRITICAL: NEVER touch IRQ_ENABLE for TCS 2 (GIC SPI 5 belongs exclusively to HoujiAdspTransport TCS 1)!
// Strictly serialized with HoujiDvfs DDR BCM voter via houji_rpmh_tcs2_lock().
bool vote()
{
    if (v.voted) return true;
    Window dbw = {};
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    bool ok = db && mapWindow(dbw, kCmdDb, kCmdDbSize) && (v.rsc.va || mapWindow(v.rsc, kRsc, 0x10000));
    const uint32_t drvId = ok ? rd(v.rsc, 0) : 0xffffffffu;
    if (ok && (drvId == 0xffffffffu || (drvId & 0xff0000u) != 0x30000u)) ok = false;
    QcomRpmhResource rail[3] = {};
    uint32_t values[3] = {};
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = rd(dbw, i);
            memcpy(db + i, &w, 4);
        }
        const char *names[3] = {"mxc.lvl", "mmcx.lvl", "MM1"};
        for (unsigned i = 0; i < 3; ++i) {
            if (qcom_cmd_db_find(db, kCmdDbSize, names[i], &rail[i])) { ok = false; break; }
            houji_video_stats[14] |= (int32_t)(1u << i);
            if (i < 2 && (((rail[i].address >> 16) & 7) != 3 ||
                          qcom_rpmh_level_index(&rail[i], kLevelNominal, &values[i]))) { ok = false; break; }
        }
        if (ok && ((rail[2].address >> 16) & 7) != 5) ok = false;
        values[2] = (1u << 30) | (1u << 29) | 1u;
    }
    unmap(dbw);
    if (db) IOFreeData(db, kCmdDbSize);
    if (!ok) return false;

    const auto layout = qcom_rsc_layout(drvId);
    const uint32_t bit = 1u << kOwnedTcs;
    const uint64_t tcs = kRscTcs;
    const uint64_t own = tcs + kOwnedTcs * layout.tcs_stride;
    IOLock *tcsLock = houji_rpmh_tcs2_lock();
    if (!tcsLock) return false;
    IOLockLock(tcsLock);
    bool complete = false;
    do {
        if (rd(v.rsc, own + layout.status) != 1u) break;
        const uint32_t addresses[3] = {rail[0].address, rail[1].address, rail[2].address};
        QcomRpmhWrite ops[24];
        unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, addresses, values, 3, ops, 24);
        if (!n) break;
        // Clear any stale irq_status for TCS 2, write active request, and poll status/cmd_status ONLY (ZERO IRQ_ENABLE write!)
        wr(v.rsc, tcs + layout.irq_clear, bit);
        for (unsigned i = 0; i < n; ++i) wr(v.rsc, tcs + ops[i].offset, ops[i].value);
        constexpr uint32_t doneMask = (1u << 16) | (1u << 8);
        for (unsigned i = 0; i < 2000u; ++i) {
            if (rd(v.rsc, own + layout.status) == 1u) {
                bool allOk = true;
                for (unsigned j = 0; j < 3u; ++j) {
                    const uint32_t cst = rd(v.rsc, own + j * layout.cmd_stride + layout.cmd_data + 4u);
                    if (cst == 0xffffffffu || (cst & doneMask) != doneMask) { allOk = false; break; }
                }
                if (allOk) { complete = true; break; }
            }
            IODelay(10);
        }
        wr(v.rsc, own + layout.control, 1u << 16);
        n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 24);
        for (unsigned i = 0; i < n; ++i) wr(v.rsc, tcs + ops[i].offset, ops[i].value);
        wr(v.rsc, own + layout.wait_for_cmpl, 0);
        wr(v.rsc, tcs + layout.irq_clear, bit);
    } while (false);
    IOLockUnlock(tcsLock);
    v.voted = complete;
    return complete;
}

int powerOnController(void *)
{
    if (!vote()) return -EIO;
    if (!pad_iris_clock_configure(&v.ccIo, &v.cc, kMvs0Hz) ||
        !pad_iris_clock_controller_on(&v.ccIo, &v.cc)) {
        houji_video_stats[11] = (int32_t)(v.cc.failed_step | (v.cc.failed_value << 8));
        return -EIO;
    }
    return 0;
}
int powerOnHardware(void *)
{
    if (pad_iris_clock_hardware_on(&v.ccIo, &v.cc)) return 0;
    houji_video_stats[11] = (int32_t)(v.cc.failed_step | (v.cc.failed_value << 8));
    return -EIO;
}
int setHwmode(void *) { return pad_iris_clock_hardware_mode(&v.ccIo, &v.cc, true) ? 0 : -EIO; }
void powerOffHardware(void *)
{
    (void)pad_iris_clock_hardware_mode(&v.ccIo, &v.cc, false);
    pad_iris_clock_hardware_off(&v.ccIo, &v.cc);
}
void powerOffController(void *)
{
    constexpr uint32_t kAonMvpNocSwReset = 0xe0018u;
    constexpr uint32_t kAonMvpNocClkCtrl = 0xe0020u;
    constexpr uint32_t kAonSpare = 0xe0028u;
    pad_iris_clock_controller_reset(&v.ccIo);
    wr(v.vpu, kAonMvpNocClkCtrl, rd(v.vpu, kAonMvpNocClkCtrl) | 1u);
    wr(v.vpu, kAonMvpNocSwReset, rd(v.vpu, kAonMvpNocSwReset) | 1u);
    bool spareReady = false;
    for (unsigned waited = 0; waited <= 50000u; waited += 1000u) {
        if ((rd(v.vpu, kAonSpare) & 1u) == 0u) { spareReady = true; break; }
        IODelay(1000);
    }
    if (spareReady) {
        wr(v.vpu, kAonSpare, rd(v.vpu, kAonSpare) | 2u);
        pad_iris_clock_xo_reset(&v.ccIo, true);
        wr(v.vpu, kAonMvpNocSwReset, rd(v.vpu, kAonMvpNocSwReset) & ~1u);
        IODelay(90);
        pad_iris_clock_xo_reset(&v.ccIo, false);
        wr(v.vpu, kAonSpare, 0u);
        wr(v.vpu, kAonMvpNocClkCtrl, rd(v.vpu, kAonMvpNocClkCtrl) & ~1u);
    }
    pad_iris_clock_controller_off(&v.ccIo, &v.cc);
}

int loadFirmwareImage()
{
    for (uint64_t at = HOUJI_IRIS_REGION_BASE; at < (uint64_t)HOUJI_IRIS_REGION_BASE + HOUJI_IRIS_REGION_BYTES; at += PAGE_SIZE) {
        if (pmap_valid_page((ppnum_t)(at >> PAGE_SHIFT))) {
            IOLog("HOUJI-IRIS33: region %#llx overlaps normal RAM!\n", (unsigned long long)at);
            return -EBUSY;
        }
    }
    static const uint8_t kExpectedSha256[32] = {
        0x34, 0xa2, 0x3b, 0x36, 0xdb, 0xfe, 0x88, 0xc9,
        0xc1, 0x99, 0x53, 0x4a, 0x47, 0x34, 0x65, 0x4d,
        0xe9, 0x95, 0xce, 0x06, 0x8d, 0xcb, 0xfc, 0xa0,
        0x26, 0x40, 0xbb, 0x38, 0xa7, 0xac, 0x44, 0x87,
    };
    const struct mach_header_64 *cands[2] = {
        &_mh_execute_header,
        reinterpret_cast<const struct mach_header_64 *>(gVirtBase),
    };
    struct segment_command_64 fwSeg;
    bzero(&fwSeg, sizeof fwSeg);
    bool foundSeg = false;
    for (unsigned ci = 0; ci < 2 && !foundSeg; ++ci) {
        const struct mach_header_64 *h = cands[ci];
        if (!h || h->magic != MH_MAGIC_64 || h->ncmds > 512 || h->sizeofcmds > 0x40000) continue;
        const uint8_t *p = reinterpret_cast<const uint8_t *>(h + 1);
        size_t left = h->sizeofcmds;
        bool bad = false;
        for (unsigned i = 0; i < h->ncmds; ++i) {
            if (left < sizeof(struct load_command)) { bad = true; break; }
            struct load_command lc;
            memcpy(&lc, p, sizeof lc);
            if (lc.cmdsize < 8 || lc.cmdsize > left || (lc.cmdsize & 7)) { bad = true; break; }
            if (lc.cmd == LC_SEGMENT_64 && lc.cmdsize >= sizeof(struct segment_command_64)) {
                struct segment_command_64 seg;
                memcpy(&seg, p, sizeof seg);
                if (!strncmp(seg.segname, "__IRIS_FW", 16)) {
                    if (foundSeg || lc.cmdsize != sizeof(seg) || seg.nsects || seg.flags ||
                        seg.initprot != VM_PROT_READ || seg.maxprot != VM_PROT_READ) {
                        bad = true; break;
                    }
                    fwSeg = seg;
                    foundSeg = true;
                }
            }
            p += lc.cmdsize;
            left -= lc.cmdsize;
        }
        if (bad || left) foundSeg = false;
    }
    if (!foundSeg || fwSeg.filesize < 4096u || fwSeg.filesize > (8u * 1024u * 1024u) ||
        fwSeg.vmaddr < gVirtBase || fwSeg.vmsize < fwSeg.filesize ||
        fwSeg.vmaddr - gVirtBase > gPhysSize ||
        fwSeg.vmsize > gPhysSize - (fwSeg.vmaddr - gVirtBase)) {
        IOLog("HOUJI-IRIS33: __IRIS_FW segment missing or invalid (found=%u size=%llu)\n",
              foundSeg ? 1u : 0u, (unsigned long long)fwSeg.filesize);
        return -ENOENT;
    }
    const uint64_t fwPhys = gPhysBase + (fwSeg.vmaddr - gVirtBase);
    IOMemoryDescriptor *fwMem = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(fwPhys), static_cast<IOByteCount>(fwSeg.filesize), kIODirectionIn);
    if (!fwMem) return -ENOMEM;
    IOMemoryMap *fwMap = fwMem->map(kIOMapReadOnly | kIOMapCopybackCache);
    if (!fwMap || !fwMap->getVirtualAddress() || fwMap->getLength() < fwSeg.filesize) {
        if (fwMap) fwMap->release();
        fwMem->release();
        return -ENOMEM;
    }
    const uint8_t *fwBytes = reinterpret_cast<const uint8_t *>(fwMap->getVirtualAddress());
    const uint32_t fwLen = static_cast<uint32_t>(fwSeg.filesize);
    uint8_t digest[32];
    SHA256_CTX shaCtx;
    SHA256_Init(&shaCtx);
    SHA256_Update(&shaCtx, fwBytes, fwLen);
    SHA256_Final(digest, &shaCtx);
    if (memcmp(digest, kExpectedSha256, sizeof digest) != 0) {
        IOLog("HOUJI-IRIS33: __IRIS_FW sha256 mismatch (len=%u)\n", fwLen);
        fwMap->release();
        fwMem->release();
        return -EFTYPE;
    }
    IOLog("HOUJI-IRIS33: __IRIS_FW mapped read-only (%u B, phys=%#llx, sha256 OK)\n",
          fwLen, (unsigned long long)fwPhys);

    struct MemSlice { const uint8_t *data; uint64_t len; };
    struct MemReader {
        static int read(void *ctx, uint64_t offset, void *to, size_t length) {
            const auto *m = static_cast<const MemSlice *>(ctx);
            if (!m || offset > m->len || length > m->len - offset) return -1;
            if (length) memcpy(to, m->data + offset, length);
            return 0;
        }
    };
    MemSlice slice = {fwBytes, fwLen};
    QcomMdtImage image = {};
    if (qcom_mdt_parse(&image, fwLen, &MemReader::read, &slice)) {
        fwMap->release(); fwMem->release(); return -EINVAL;
    }
    const uint64_t span = qcom_mdt_span(&image);
    if (!span || span > HOUJI_IRIS_REGION_BYTES) {
        fwMap->release(); fwMem->release(); return -ENOMEM;
    }
    uint64_t offsets[QCOM_MDT_MAX_SEGMENTS] = {};
    for (unsigned i = 0; i < image.count; ++i) {
        if (!image.segment[i].load) continue;
        if (qcom_mdt_place(&image, i, HOUJI_IRIS_REGION_BASE, HOUJI_IRIS_REGION_BYTES, &offsets[i])) {
            fwMap->release(); fwMem->release(); return -ENOMEM;
        }
    }
    const uint64_t metaBytes = qcom_mdt_metadata_size(&image);
    if (!metaBytes) {
        fwMap->release(); fwMem->release(); return -EINVAL;
    }

    Window region = {};
    IOBufferMemoryDescriptor *meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        metaBytes, UINT64_C(0xfffffffff000));
    int rc = 0;
    bool initialized = false;
    if (!meta || meta->prepare() != kIOReturnSuccess) {
        if (meta) { meta->release(); meta = nullptr; }
        rc = -ENOMEM;
    }
    if (!rc) {
        IOByteCount contiguous = 0;
        const uint64_t phys = meta->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
        void *va = meta->getBytesNoCopy();
        if (!phys || (phys & 4095) || contiguous < metaBytes || !va) {
            rc = -EINVAL;
        } else if (qcom_mdt_metadata(&image, &MemReader::read, &slice, static_cast<uint8_t *>(va), metaBytes)) {
            rc = -EINVAL;
        } else {
            cleanToPoc(va, metaBytes);
            if (!scmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE,
                         qcom_scm_args(2, 0, QCOM_SCM_RW, 0), QCOM_IRIS_PAS_ID, phys))
                rc = -EIO;
            else
                initialized = true;
        }
        meta->complete();
        meta->release();
    }
    if (!rc && !scmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP, 3, QCOM_IRIS_PAS_ID,
                        HOUJI_IRIS_REGION_BASE, span))
        rc = -EIO;
    if (!rc && !mapWindow(region, HOUJI_IRIS_REGION_BASE, HOUJI_IRIS_REGION_BYTES, kIOMapWriteCombineCache))
        rc = -ENOMEM;
    if (!rc) {
        for (unsigned i = 0; i < image.count; ++i) {
            const auto &seg = image.segment[i];
            if (!seg.load) continue;
            uint8_t *dest = const_cast<uint8_t *>(region.va) + offsets[i];
            if (seg.file_size) memcpy(dest, fwBytes + seg.file_offset, seg.file_size);
            if (seg.memory_size > seg.file_size) bzero(dest + seg.file_size, seg.memory_size - seg.file_size);
        }
        barrier();
        unmap(region);
        if (!scmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET, 1, QCOM_IRIS_PAS_ID))
            rc = -EIO;
    }
    if (!rc && !scmCall(kSvcMp, kMpVideoVar, 4, 0, HOUJI_IRIS_COMMAND_IOVA, HOUJI_IRIS_CP_BASE, HOUJI_IRIS_CP_BYTES))
        rc = -EIO;
    if (rc && initialized)
        scmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID);
    fwMap->release();
    fwMem->release();
    return rc;
}

int loadFirmware(void *)
{
    const int rc = loadFirmwareImage();
    houji_video_stats[10] = rc;
    return rc;
}
void unloadFirmware(void *) { scmCall(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1, QCOM_IRIS_PAS_ID); }
int setRemoteState(void *, bool resume)
{
    if (!scmCall(kSvcBoot, kBootSetRemoteState, 2, resume ? 1 : 0, 0)) return -EIO;
    if (resume) houji_video_stats[9] = houji_video_stats[9] + 1;
    return 0;
}

void irqDepth(int change)
{
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(v.irqLock);
    const unsigned before = v.irqDepth;
    v.irqDepth = change > 0 ? before + 1 : before ? before - 1 : 0;
    if (!before && v.irqDepth) armcpu_spi_mask(kIntid, true);
    else if (before && !v.irqDepth) armcpu_spi_mask(kIntid, false);
    IOSimpleLockUnlockEnableInterrupt(v.irqLock, state);
}
void enableIrq(void *) { irqDepth(-1); }
void disableIrq(void *) { irqDepth(1); }
void primary(void *)
{
    irqDepth(1);
    houji_video_stats[3] = houji_video_stats[3] + 1;
    __atomic_store_n(&v.irqPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&v.irqPending);
}
void smmuFaultIrq(void *)
{
    const unsigned offset = (v.domain.pages + v.domain.bank) * 4096u;
    const uint32_t fsr = rd(v.smmu, offset + 0x58u);
    __atomic_store_n(&houji_video_smmu_fault, fsr, __ATOMIC_RELEASE);
    if (v.faultIntid) armcpu_spi_mask(v.faultIntid, true);
}

bool waitInit(void *, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!v.initSignalled && mach_absolute_time() < deadline)
        IOLockSleepDeadline(v.lock, &v.initSignalled, deadline, THREAD_UNINT);
    const bool signalled = v.initSignalled;
    v.initSignalled = false;
    return signalled;
}
void signalInit(void *) { v.initSignalled = true; IOLockWakeup(v.lock, &v.initSignalled, false); }
void scheduleWork(uint64_t *slot, unsigned ms)
{
    *slot = nowMs() + ms;
    if (!*slot) *slot = 1;
    __atomic_store_n(&v.workPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&v.workPending);
}
void scheduleRecovery(void *, unsigned ms) { scheduleWork(&v.recoveryAt, ms); }
void scheduleSuspend(void *, unsigned ms) { scheduleWork(&v.suspendAt, ms); }
uint64_t nowOp(void *) { return nowMs(); }
void logText(void *, const char *text)
{
    if (!strncmp(text, "video-firmware", 14) || !strncmp(text, "vfw", 3))
        strlcpy(houji_video_text, text, sizeof houji_video_text);
    else {
        strlcpy(houji_video_last_log, text, sizeof houji_video_last_log);
        IOLog("HOUJI-IRIS33-FW: %s\n", text);
    }
}

const struct qcom_iris_core_ops kOps = {
    nullptr, powerOnController, powerOnHardware, setHwmode, powerOffHardware, powerOffController,
    loadFirmware, unloadFirmware, setRemoteState, enableIrq, disableIrq, waitInit, signalInit,
    scheduleRecovery, scheduleSuspend, nowOp, logText
};

void note()
{
    houji_video_stats[5] = (int32_t)v.core.state;
    houji_video_stats[6] = (int32_t)v.core.last_error;
    houji_video_stats[7] = (int32_t)v.core.recoveries;
    houji_video_stats[15] = (int32_t)v.mmu.last_status;
    houji_video_stats[16] = (int32_t)(v.mmu.iova.allocated / 4096);
}

void irqThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "houji-iris33-irq");
    for (;;) {
        assert_wait((event_t)&v.irqPending, THREAD_UNINT);
        if (__atomic_exchange_n(&v.irqPending, 0u, __ATOMIC_ACQ_REL))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else {
            thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&v.irqPending, 0u, __ATOMIC_RELEASE);
        }
        IOLockLock(v.lock);
        const bool enable = qcom_iris_core_thread(&v.core);
        houji_video_stats[4] = houji_video_stats[4] + 1;
        note();
        IOLockUnlock(v.lock);
        if (enable) irqDepth(-1);
    }
}

void workThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "houji-iris33-work");
    for (;;) {
        IOLockLock(v.lock);
        const uint64_t now = nowMs();
        if (v.recoveryAt && now >= v.recoveryAt) {
            v.recoveryAt = 0;
            qcom_iris_core_recover(&v.core);
        }
        if (v.suspendAt && nowMs() >= v.suspendAt) {
            v.suspendAt = 0;
            const bool was = v.core.suspended;
            qcom_iris_core_autosuspend(&v.core);
            if (!was && v.core.suspended) houji_video_stats[8] = houji_video_stats[8] + 1;
        }
        note();
        uint64_t next = UINT64_MAX;
        if (v.recoveryAt && v.recoveryAt < next) next = v.recoveryAt;
        if (v.suspendAt && v.suspendAt < next) next = v.suspendAt;
        IOLockUnlock(v.lock);
        if (next == UINT64_MAX) assert_wait((event_t)&v.workPending, THREAD_UNINT);
        else {
            const uint64_t t = nowMs();
            uint64_t deadline;
            clock_interval_to_deadline(next > t ? (uint32_t)(next - t) : 0, kMillisecondScale, &deadline);
            assert_wait_deadline((event_t)&v.workPending, THREAD_UNINT, deadline);
        }
        if (__atomic_exchange_n(&v.workPending, 0u, __ATOMIC_ACQ_REL))
            clear_wait(current_thread(), THREAD_AWAKENED);
        else {
            thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&v.workPending, 0u, __ATOMIC_RELEASE);
        }
    }
}

void *hostAllocate(void *, size_t bytes) { return IOMallocData(bytes); }
void hostRelease(void *, void *memory, size_t bytes) { IOFreeData(memory, bytes); }

int mapPrepared(IOMemoryDescriptor *memory, uint64_t first, uint64_t end, uint32_t align, uint32_t *iova)
{
    size_t count = 0;
    for (uint64_t at = first; at < end;) {
        IOByteCount length = 0;
        const addr64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        if (!pa || (pa & 4095) || !length) return -EFAULT;
        if (pa + length > (UINT64_C(1) << v.mmu.arena.config.output_bits)) return -EFAULT;
        at += length > end - at ? end - at : length;
        ++count;
    }
    struct qcom_iris_segment *segments = IONewData(struct qcom_iris_segment, count);
    if (!segments) return -ENOMEM;
    size_t n = 0;
    for (uint64_t at = first; at < end; ++n) {
        IOByteCount length = 0;
        const addr64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        const uint64_t take = length > end - at ? end - at : length;
        segments[n] = {pa, (take + 4095) & ~UINT64_C(4095)};
        at += take;
    }
    const int rc = qcom_iris_mmu_map(&v.mmu, segments, count, align, iova);
    IODeleteData(segments, struct qcom_iris_segment, count);
    return rc;
}

// Paranoid Xiaomi 14 APPS SMMU bank/slot picker:
// Guarantees ZERO collision with UFS (bank 0, slot 0), DPU (bank 3, slot 3), reserved bank 4,
// USB DWC3 (bank 68, slot 16), WCN7850 Wi-Fi (bank 69, slot 1), and shared bypass (bank 70).
int pickSafeSmmuDomain(const struct sm8550_apps_smmu_io *io, const uint16_t *sids, unsigned count, struct sm8550_apps_smmu_domain *d)
{
    int rc = sm8550_apps_smmu_pick(io, sids, count, d);
    if (rc) return rc;
    const unsigned banks = d->id1 & 255u;
    const unsigned slots = d->id0 & 255u;
    const unsigned pages = d->pages;
    if (d->bank < 8u || d->bank >= (banks > 3u ? banks - 3u : banks)) {
        bool used[128] = {false};
        for (unsigned i = 0; i < slots; ++i) {
            const uint32_t smr = io->read(io->context, 0x800u + i * 4u);
            const uint32_t s2cr = io->read(io->context, 0xc00u + i * 4u);
            if ((smr & (1u << 31)) && (((s2cr >> 16) & 3u) == 0u) && (s2cr & 255u) < banks)
                used[s2cr & 255u] = true;
        }
        unsigned chosen = banks;
        for (unsigned b = 8u; b + 3u < banks; ++b) {
            if (used[b]) continue;
            const unsigned cb = (pages + b) * 4096u;
            if (io->read(io->context, 0x1000u + b * 4u) || io->read(io->context, 0x1800u + b * 4u) ||
                (io->read(io->context, cb) & 1u) || (io->read(io->context, cb + 0x58u) & 0xc00001feu)) continue;
            chosen = b;
            break;
        }
        if (chosen == banks) return -ENOSPC;
        d->bank = chosen;
    }
    unsigned found = 0;
    for (unsigned i = 20u; i < slots && found < count; ++i) {
        const uint32_t smr = io->read(io->context, 0x800u + i * 4u);
        if (!(smr & (1u << 31))) d->slots[found++] = i;
    }
    if (found < count) return -ENOSPC;
    return 0;
}

bool startPlatform()
{
    if (!mapWindow(v.vpu, kVpu, kVpuSize) || !mapWindow(v.gcc, HOUJI_IRIS_GCC_BASE, HOUJI_IRIS_GCC_SIZE) ||
        !mapWindow(v.videocc, HOUJI_IRIS_CC_BASE, HOUJI_IRIS_CC_SIZE) ||
        !mapWindow(v.smmu, SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE)) {
        fail(StMapped, -ENOMEM);
        return false;
    }
    v.lock = IOLockAlloc();
    v.irqLock = IOSimpleLockAlloc();
    if (!v.lock || !v.irqLock) { fail(StMapped, -ENOMEM); return false; }
    v.vpuIo = {nullptr, vpuRead, vpuWrite, delayUs};
    v.ccIo = {nullptr, ccRead, ccWrite, delayUs};
    houji_video_stats[0] = StMapped;

    {
        const struct sm8550_apps_smmu_io io = {nullptr, smmuRead, smmuWrite};
        int rc = pickSafeSmmuDomain(&io, kSids, 2, &v.domain);
        if (rc) { fail(StDomain, rc); return false; }
        static const uint8_t oas[6] = {32, 36, 40, 42, 44, 48};
        const unsigned code = (v.domain.id2 >> 4) & 15, output = code < 6 ? oas[code] : 0;
        if (!output) { fail(StDomain, -ENOTSUP); return false; }
        v.tables.limit = UINT64_C(1) << output;
        v.tables.provider = {&v.tables, TablePages::allocate, TablePages::find, TablePages::overlaps};
        const struct qcom_iris_mmu_memory memory = {nullptr, hostAllocate, hostRelease};
        const ArmSmmu4KLiveVisibility visibility = {nullptr, publishTable};
        rc = qcom_iris_mmu_prepare(&v.mmu, &memory, &v.tables.provider, &visibility, output);
        const ArmSmmu4KIo kit = {nullptr, (size_t)SM8550_APPS_SMMU_SIZE, kitRead32, kitRead64, kitWrite32, kitWrite64, kitBarrier};
        constexpr unsigned interrupts[] = HOUJI_IRIS_CB_INTIDS;
        if (!rc && v.domain.bank < sizeof(interrupts) / sizeof(*interrupts)) {
            v.faultIntid = interrupts[v.domain.bank];
            (void)armcpu_spi_attach(v.faultIntid, false, smmuFaultIrq, nullptr, nullptr, nullptr);
        }
        if (!rc) rc = qcom_iris_mmu_program(&v.mmu, &kit, v.domain.bank, v.domain.asid, kPollBudget);
        for (unsigned i = 0; !rc && i < 3; ++i)
            rc = qcom_iris_mmu_map_fixed(&v.mmu, kDevicePages[i].iova, kDevicePages[i].physical, 4096, 0, 2);
        if (!rc) rc = sm8550_apps_smmu_route(&io, &v.domain);
        houji_video_stats[2] = (int32_t)(v.domain.bank | (v.domain.asid << 8) | (output << 24));
        houji_video_stats[15] = (int32_t)v.mmu.last_status;
        if (rc) { fail(StDomain, rc); return false; }
    }
    houji_video_stats[0] = StDomain;

    const uint32_t region = qcom_iris_uc_region_size();
    {
        IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            (IOOptionBits)kIODirectionInOut, region,
            ((UINT64_C(1) << v.mmu.arena.config.output_bits) - 1) & ~UINT64_C(4095));
        if (!memory || memory->prepare() != kIOReturnSuccess) {
            if (memory) memory->release();
            fail(StQueues, -ENOMEM);
            return false;
        }
        bzero(memory->getBytesNoCopy(), region);
        uint32_t iova = 0;
        const int rc = mapPrepared(memory, 0, region, 1u << 20, &iova);
        if (rc) { memory->complete(); memory->release(); fail(StQueues, rc); return false; }
        v.uc = {memory, iova, 0, region, memory->getBytesNoCopy(), nullptr};
    }
    uint8_t *base = static_cast<uint8_t *>(v.uc.cpu);
    const struct qcom_iris_queues queues = {base, v.uc.iova};
    qcom_iris_core_setup(&v.core, &kOps, &v.vpuIo, &queues,
                         reinterpret_cast<volatile uint32_t *>(base + PadIrisSfrOffset),
                         v.uc.iova + (uint32_t)PadIrisSfrOffset, 4);
    {
        uint32_t logging = 0;
        if (PE_parse_boot_argn("log-video", &logging, sizeof logging) && logging)
            v.core.debug_level = 1 | 2 | 8;
    }
    houji_video_stats[0] = StQueues;

    v.irqDepth = 1;
    if (armcpu_spi_attach(kIntid, false, primary, nullptr, nullptr, nullptr)) {
        fail(StInterrupt, -EIO);
        return false;
    }
    armcpu_spi_mask(kIntid, true);
    houji_video_stats[0] = StInterrupt;

    thread_t thread = nullptr;
    if (kernel_thread_start(irqThread, nullptr, &thread) != KERN_SUCCESS) { fail(StThreads, -ENOMEM); return false; }
    thread_deallocate(thread);
    if (kernel_thread_start(workThread, nullptr, &thread) != KERN_SUCCESS) { fail(StThreads, -ENOMEM); return false; }
    thread_deallocate(thread);
    __atomic_store_n(&v.ready, true, __ATOMIC_RELEASE);
    houji_video_stats[0] = StReady;
    return true;
}

unsigned startPhase;
void probeWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "houji-iris33");
    unsigned enabled = 1;
    PE_parse_boot_argn("houji-iris33", &enabled, sizeof enabled);
    if (!enabled) {
        IOLog("HOUJI-IRIS33: disabled by boot-arg houji-iris33=0\n");
        __atomic_store_n(&startPhase, 2u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    // Wait briefly so USB DWC3 (bank 68) and Wi-Fi (bank 69) settle their SMMU/TCS-2 boot init.
    IOSleep(2500);
    IOLog("HOUJI-IRIS33: starting SM8650 VPU3.3 bring-up (segment=__IRIS_FW, region=%#x/%#x)\n",
          HOUJI_IRIS_REGION_BASE, HOUJI_IRIS_REGION_BYTES);
    if (!startPlatform()) {
        IOLog("HOUJI-IRIS33: startPlatform FAILED stage=%d err=%d cb=%u smmu_st=%d\n",
              houji_video_stats[0], houji_video_stats[1],
              (unsigned)(houji_video_stats[2] & 0xffu), houji_video_stats[15]);
        __atomic_store_n(&startPhase, 2u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    // Boot-time HFI Gen2 SYS_INIT self-test (verifies RPMh + VideoCC + PAS auth + HFI + MVS0C auto-suspend!)
    IOLockLock(v.lock);
    const int grc = qcom_iris_core_get(&v.core);
    const int irc = (grc == 0) ? qcom_iris_core_init(&v.core) : grc;
    if (grc == 0) qcom_iris_core_put(&v.core);
    note();
    IOLockUnlock(v.lock);
    IOLog("HOUJI-IRIS33: SYS_INIT rc=%d (get=%d) state=%d cb=%u slots=(%u,%u) asid=%u fw_rc=%d cc=%#x scm=(%d,%d) rpmh=%#x irqs=%d fault=%#x ver=\"%s\"\n",
          irc, grc, (int)v.core.state, v.domain.bank, v.domain.slots[0], v.domain.slots[1],
          v.domain.asid, houji_video_stats[10], houji_video_stats[11],
          houji_video_stats[12], houji_video_stats[13], houji_video_stats[14],
          houji_video_stats[3], houji_video_smmu_fault,
          v.core.version[0] ? v.core.version : houji_video_text);
    if (irc == 0) {
        houji_vtpv_attach_rc = vt_paravirt_attach() ? -1 : 1;
        IOLog("HOUJI-IRIS33: vt_paravirt_attach rc=%d stage=%u\n", houji_vtpv_attach_rc, vt_paravirt_stage);
    } else {
        IOLog("HOUJI-IRIS33: skipping vt_paravirt_attach because SYS_INIT failed (%d)\n", irc);
    }
    __atomic_store_n(&startPhase, 2u, __ATOMIC_RELEASE);

    uint32_t lastMsgs = 0, lastIn = 0, lastOut = 0, lastErr = 0, lastSusp = 0;
    for (unsigned ticks = 0; ticks < 120u; ++ticks) {
        IOSleep(5000);
        const uint32_t susp = (uint32_t)houji_video_stats[8];
        if (vt_paravirt_messages != lastMsgs || vt_host_frames_in != lastIn ||
            vt_host_frames_out != lastOut || vt_host_errors != lastErr ||
            (susp != lastSusp && ticks <= 4u)) {
            lastMsgs = vt_paravirt_messages;
            lastIn = vt_host_frames_in;
            lastOut = vt_host_frames_out;
            lastErr = vt_host_errors;
            lastSusp = susp;
            IOLog("HOUJI-IRIS33-STATS: opens=%u msgs=%u sent=%u drop=%u sess=%u in=%u out=%u err=%u(%u/%d) susp=%u res=%d fault=%#x media=(o=%u c=%u src=%u f=%u pic=%u)\n",
                  vt_paravirt_opens, vt_paravirt_messages, vt_paravirt_sent, vt_paravirt_dropped,
                  vt_host_sessions, vt_host_frames_in, vt_host_frames_out,
                  vt_host_errors, vt_host_error_stage, vt_host_error_value,
                  susp, houji_video_stats[9], houji_video_smmu_fault,
                  iris_media_stats[0], iris_media_stats[1], iris_media_stats[2],
                  iris_media_stats[4], iris_media_stats[11]);
        }
    }
    thread_terminate(current_thread());
}
}  // namespace

bool QcomIrisDeviceReady(void) { return __atomic_load_n(&v.ready, __ATOMIC_ACQUIRE); }
IOLock *QcomIrisDeviceLock(void) { return v.lock; }
struct qcom_iris_core *QcomIrisDeviceCore(void) { return QcomIrisDeviceReady() ? &v.core : nullptr; }

int QcomIrisDeviceAllocate(uint64_t bytes, QcomIrisBuffer *b)
{
    *b = {};
    bytes = (bytes + 4095) & ~UINT64_C(4095);
    const uint64_t limit = UINT64_C(1) << v.mmu.arena.config.output_bits;
    IOBufferMemoryDescriptor *memory = limit >= (UINT64_C(1) << 36)
        ? IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPageable, bytes, 4096)
        : IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut, bytes, (limit - 1) & ~UINT64_C(4095));
    if (!memory) return -ENOMEM;
    if (memory->prepare() != kIOReturnSuccess) { memory->release(); return -ENOMEM; }
    bzero(memory->getBytesNoCopy(), (size_t)bytes);
    uint32_t iova = 0;
    const int rc = mapPrepared(memory, 0, bytes, 4096, &iova);
    if (rc) { memory->complete(); memory->release(); return rc; }
    *b = {memory, iova, 0, bytes, memory->getBytesNoCopy(), nullptr};
    houji_video_stats[17] = houji_video_stats[17] + 1;
    return 0;
}

int QcomIrisDeviceMap(IOMemoryDescriptor *memory, uint64_t offset, uint64_t length, QcomIrisBuffer *b)
{
    *b = {};
    if (!memory || !length || offset + length > memory->getLength() || offset + length < offset) return -EINVAL;
    const uint64_t first = offset & ~UINT64_C(4095), end = (offset + length + 4095) & ~UINT64_C(4095);
    if (memory->prepare(kIODirectionInOut) != kIOReturnSuccess) return -ENOMEM;
    uint32_t iova = 0;
    const int rc = mapPrepared(memory, first, end, 4096, &iova);
    if (rc) { memory->complete(kIODirectionInOut); return rc; }
    memory->retain();
    *b = {memory, iova, (uint32_t)(offset - first), end - first, nullptr, nullptr};
    houji_video_stats[17] = houji_video_stats[17] + 1;
    return 0;
}

void QcomIrisDeviceRelease(QcomIrisBuffer *b)
{
    if (!b || !b->memory) return;
    if (b->bytes) qcom_iris_mmu_unmap(&v.mmu, b->iova, (uint32_t)b->bytes);
    b->memory->complete(kIODirectionInOut);
    b->memory->release();
    *b = {};
}

int QcomIrisDeviceSend(const void *message, uint32_t size) { return qcom_iris_core_send(&v.core, message, size); }
bool QcomIrisDeviceWait(struct qcom_iris_session *s, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!s->responded && s->state != QcomIrisError && mach_absolute_time() < deadline)
        IOLockSleepDeadline(v.lock, s, deadline, THREAD_UNINT);
    return s->responded;
}
void QcomIrisDeviceSignal(struct qcom_iris_session *s) { IOLockWakeup(v.lock, s, false); }
int QcomIrisDeviceAllocateInternal(uint32_t bytes, uint64_t *device_addr, void **handle)
{
    QcomIrisBuffer *b = IOMallocType(QcomIrisBuffer);
    const int rc = QcomIrisDeviceAllocate(bytes, b);
    if (rc) { IOFreeType(b, QcomIrisBuffer); return rc; }
    *device_addr = b->iova;
    *handle = b;
    return 0;
}
void QcomIrisDeviceReleaseInternal(void *handle)
{
    auto *b = static_cast<QcomIrisBuffer *>(handle);
    if (!b) return;
    QcomIrisDeviceRelease(b);
    IOFreeType(b, QcomIrisBuffer);
}

extern "C" void houji_iris33_start(void)
{
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&startPhase, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t worker = THREAD_NULL;
    if (kernel_thread_start(probeWorker, nullptr, &worker) == KERN_SUCCESS)
        thread_deallocate(worker);
    else {
        fail(0, -EAGAIN);
        __atomic_store_n(&startPhase, 2u, __ATOMIC_RELEASE);
    }
}
