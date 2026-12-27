/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Xiaomi 14 (houji, SM8650) WCN7850 Bluetooth kernel driver.
 * Hardware verified from houji-stock.dts, gcc-sm8650.c, pinctrl-sm8650.c, and live silicon:
 *   - QUP2_SE6 GENI UART: 0x00898000 (size 0x4000), Wrapper: 0x008c0000 (size 0x2000)
 *   - GIC SPI 461 -> INTID 493 (UART14); TLMM summary SPI 208 -> INTID 240 (shared)
 *   - APPS SMMU SID 0x423 on shared bypass Bank 70 (serialized via houji_hw_lock)
 *   - TLMM (0x0f100000): GPIO 24..27 = qup2_se6 (func=1, CTS/RTS/TX/RX),
 *     GPIO 17 = BT_EN (output 16 mA), GPIO 18 = SW_CTRL (input pull-down).
 *   - GPIO 16 (WL_EN) and WCN7850 shared power rails are NEVER modified or powered off.
 *   - Bridges WCN7850 via QcaBluetooth (btqca + IBS + Skywalk com.apple.uart.sk.bluetooth). */

#include "HoujiGeniUart.h"
#include "HoujiBluetoothFirmware.h"
#include "HoujiBtHciShim.h"
#include "HoujiSmmuBypass.h"
#include "qbt.h"
#include "qbt_geni.h"
#include "qbt_transport.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

extern "C" {
int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                      uint32_t *readback, uint64_t *router);
int armcpu_spi_mask(uint32_t intid, bool masked);
int armcpu_spi_share(uint32_t intid, void (*handler)(void *), void *context);
void houji_hw_lock(void);
void houji_hw_unlock(void);
extern volatile uint32_t houji_bt_trace_budget;
}

extern "C" void *houji_bt_mem_alloc(size_t size) {
    return size ? IOMalloc(size) : nullptr;
}

extern "C" void houji_bt_mem_free(void *ptr, size_t size) {
    if (ptr && size) IOFree(ptr, size);
}

namespace {

/* SM8650 Xiaomi 14 hardware constants */
constexpr uint64_t kUartSeBase      = 0x00898000ULL;
constexpr size_t   kUartSeSize      = 0x00004000u;
constexpr uint64_t kQup2WrapBase    = 0x008c0000ULL;
constexpr size_t   kQup2WrapSize    = 0x00002000u;
constexpr uint64_t kTlmmBase        = 0x0f100000ULL;
constexpr uint64_t kSmmuBase        = 0x15000000ULL;
constexpr size_t   kSmmuSize        = 0x000d0000u;

constexpr uint32_t kUartIntid       = 493u; /* GIC SPI 461 (0x1cd) + 32 */
constexpr uint32_t kTlmmIntid       = 240u; /* GIC SPI 208 (0xd0)  + 32 */
constexpr uint16_t kUartSmmuSid     = 0x0423u;

constexpr unsigned kGpioBtEn        = 17u;  /* NEVER touch GPIO 16 (WL_EN)! */
constexpr unsigned kGpioSwCtrl      = 18u;
constexpr unsigned kGpioCts         = 24u;
constexpr unsigned kGpioRts         = 25u;
constexpr unsigned kGpioTx          = 26u;
constexpr unsigned kGpioRx          = 27u;

constexpr uint32_t kTlmmEgpioPresent = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable  = 1u << 12;

/* SM8650 TLMM interrupt config bits at +0x8 (verified from pinctrl-sm8650.c). */
constexpr uint32_t kTlmmIntrEnable   = 1u << 0;
constexpr uint32_t kTlmmIntrFallEdge = 2u << 2; /* falling edge (start bit HIGH->LOW) */
constexpr uint32_t kTlmmIntrRawEn    = 1u << 4;
constexpr uint32_t kTlmmIntrKpss     = 3u << 8; /* SM8650 pinctrl-sm8650.c: intr_target_bit=8, kpss_val=3 */

constexpr uint32_t kGeniFwRev        = 0x68u;
constexpr uint32_t kGeniLoopback     = 0x22cu;
constexpr uint32_t kGeniManualRfr    = 0x2acu;
constexpr uint32_t kGeniRfrReady     = 0x80000001u; /* manual RFR ON, NOT_READY=0 -> Host RTS LOW */
constexpr uint32_t kWrapHwVer        = 0x04u;

constexpr size_t   kDmaTotalBytes    = QBT_GENI_TX_SIZE + QBT_GENI_RX_COUNT * QBT_GENI_RX_SIZE; /* 20 KiB */

struct HoujiBtState {
    bool enabled;
    bool allowClkGate;
    bool traceHciEnabled;
    bool started;
    bool hwReady;
    bool btRunning;
    bool gated;
    bool loopbackMode;
    bool rxWakeArmed;
    uint64_t rxSeq;
    unsigned oversampling;
    uint32_t requestedBaud;
    uint32_t operatingBaud;
    uint8_t bdaddr[6];

    HoujiMmioRegion se;
    HoujiMmioRegion wrap;
    HoujiMmioRegion pinBtEn;
    HoujiMmioRegion pinSwCtrl;
    HoujiMmioRegion pinUart[4]; /* 24=CTS, 25=RTS, 26=TX, 27=RX */
    HoujiGeniClockState clk;

    IOBufferMemoryDescriptor *dmaDesc;
    uint8_t *dmaVa;
    uint64_t dmaPa;
    struct qbt_dma_buffer txBuf;
    struct qbt_dma_buffer rxBuf[QBT_GENI_RX_COUNT];

    struct qbt_geni geni;
    struct qbt *q;
    struct houji_bt_shim shim;
    bool wasTransportActive;

    IOLock *wakeLock;
    volatile uint32_t wakePending;
    volatile uint32_t rxWakeIrqs;
    volatile uint32_t rxWakeTotal;
    volatile uint32_t powerReq; /* 0=none, 1=on, 2=off */
    volatile int32_t coexReq;   /* -1=none, 0=off, 1=on */
    volatile uint32_t hciLogCount;

    uint8_t loopRx[64];
    size_t loopRxLen;
};

HoujiBtState gBt = {};

inline uint32_t rd32(uintptr_t base, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

inline void wr32(uintptr_t base, uint32_t off, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint64_t monotonicNs() {
    uint64_t absTime = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(absTime, &ns);
    return ns;
}

inline void dcacheClean(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

inline void dcacheCleanInv(const void *ptr, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(ptr) + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void wakeWorker() {
    __atomic_store_n(&gBt.wakePending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gBt.wakePending)));
}

void sleepUntilNs(uint64_t targetNs) {
    if (__atomic_exchange_n(&gBt.wakePending, 0u, __ATOMIC_ACQ_REL) != 0u) return;
    const uint64_t now = monotonicNs();
    if (targetNs != UINT64_MAX && targetNs <= now) return;

    uint64_t deltaNs = (targetNs != UINT64_MAX) ? (targetNs - now) : 5000000000ULL;
    if (deltaNs > 5000000000ULL) deltaNs = 5000000000ULL; /* cap 5s */
    uint64_t deltaAbs = 0;
    nanoseconds_to_absolutetime(deltaNs, &deltaAbs);
    const uint64_t deadlineAbs = mach_absolute_time() + deltaAbs;

    assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gBt.wakePending)), THREAD_UNINT, deadlineAbs);
    if (__atomic_exchange_n(&gBt.wakePending, 0u, __ATOMIC_ACQ_REL) != 0u) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

void writeTlmmCfg(uintptr_t pinVa, uint32_t cfg);

/* ---- TLMM RX wake IRQ (GPIO 27, shared INTID 240) ---- */
void disarmRxWake() {
    if (!gBt.pinUart[3].va) return;
    wr32(gBt.pinUart[3].va, 0x08u, kTlmmIntrKpss);
    wr32(gBt.pinUart[3].va, 0x0cu, 0u);
    /* Restore GPIO 27 to UART RX function (func=1, pull-up=3, 2mA). */
    writeTlmmCfg(gBt.pinUart[3].va, (1u << 2) | 3u);
    gBt.rxWakeArmed = false;
}

bool armRxWake() {
    if (!gBt.pinUart[3].va) return false;
    wr32(gBt.pinUart[3].va, 0x08u, kTlmmIntrKpss);
    wr32(gBt.pinUart[3].va, 0x0cu, 0u);
    /* Switch GPIO 27 to GPIO input (func=0, pull-up=3) while UART clock is gated, matching houji-stock.dts sleep pinctrl. */
    writeTlmmCfg(gBt.pinUart[3].va, 3u);
    /* Arm falling-edge wake on UART RX start bit (HIGH->LOW) routed to KPSS. */
    wr32(gBt.pinUart[3].va, 0x08u, kTlmmIntrKpss | kTlmmIntrRawEn | kTlmmIntrFallEdge | kTlmmIntrEnable);
    if ((rd32(gBt.pinUart[3].va, 0x04u) & 1u) == 0u || (rd32(gBt.pinUart[3].va, 0x0cu) & 1u)) {
        disarmRxWake();
        return false;
    }
    gBt.rxWakeArmed = true;
    return true;
}

void tlmmSummaryIrqHandler(void *) {
    if (!gBt.pinUart[3].va) return;
    if ((rd32(gBt.pinUart[3].va, 0x0cu) & 1u) == 0u) return;
    /* Raw status keeps latching on every UART start bit while disarmed; only treat as wake if enabled. */
    if ((rd32(gBt.pinUart[3].va, 0x08u) & kTlmmIntrEnable) == 0u) return;
    /* Disarm and acknowledge ONLY our GPIO 27 interrupt; leave other TLMM pins untouched. */
    wr32(gBt.pinUart[3].va, 0x08u, kTlmmIntrKpss);
    wr32(gBt.pinUart[3].va, 0x0cu, 0u);
    gBt.rxWakeArmed = false;
    __atomic_add_fetch(&gBt.rxWakeIrqs, 1u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gBt.rxWakeTotal, 1u, __ATOMIC_RELAXED);
    wakeWorker();
}

void uartIrqHandler(void *) {
    qbt_geni_irq(&gBt.geni);
}

/* ---- qbt_geni_ops callbacks ---- */
uint32_t geniRead(void *, uint32_t off) { return rd32(gBt.se.va, off); }
void geniWrite(void *, uint32_t off, uint32_t v) { wr32(gBt.se.va, off, v); }
void geniBarrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); }

void geniSync(void *, const struct qbt_dma_buffer *b, size_t n, bool toDevice, bool tx) {
    if (!b || !b->bytes || !n) return;
    if (tx) {
        if (toDevice) dcacheClean(b->bytes, n);
    } else {
        dcacheCleanInv(b->bytes, n);
    }
}

uint64_t geniNowNs(void *) { return monotonicNs(); }
void geniIrqMask(void *, bool masked) { (void)armcpu_spi_mask(kUartIntid, masked); }
void geniWakeWorker(void *) { wakeWorker(); }

size_t geniReceive(void *, const uint8_t *data, size_t n) {
    if (gBt.loopbackMode) {
        size_t take = n;
        if (gBt.loopRxLen + take > sizeof(gBt.loopRx)) take = sizeof(gBt.loopRx) - gBt.loopRxLen;
        if (take) {
            memcpy(gBt.loopRx + gBt.loopRxLen, data, take);
            gBt.loopRxLen += take;
        }
        return n;
    }
    if (!gBt.q) return n;
    gBt.rxSeq += n;
    return qbt_receive(gBt.q, data, n);
}

/* ---- qbt_platform callbacks ---- */
void *platAlloc(void *, size_t n) { return IOMalloc(n); }
void platFree(void *, void *p, size_t n) { if (p && n) IOFree(p, n); }
uint64_t platNowNs(void *) { return monotonicNs(); }

size_t platUartWrite(void *, const uint8_t *data, size_t n) {
    return qbt_geni_write(&gBt.geni, data, n);
}

bool platUartDrained(void *) {
    return gBt.gated || qbt_geni_drained(&gBt.geni);
}

int platUartSpeed(void *, uint32_t baud) {
    /* Quiesce GENI RX cleanly before switching clock/divider, then resume. */
    int qrc = qbt_geni_quiesce(&gBt.geni);
    if (qrc == -EINPROGRESS) {
        const uint64_t limit = monotonicNs() + 200000000ULL;
        while (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED && monotonicNs() < limit) {
            (void)qbt_geni_service(&gBt.geni);
            if (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED)
                IODelay(200);
        }
    }
    if (gBt.geni.state != QBT_GENI_STOPPED) {
        IOLog("HOUJI-BT: platUartSpeed(%u) quiesce failed state=%d\n", baud, (int)gBt.geni.state);
        return -EIO;
    }
    int rc = houji_geni_configure_baud(gBt.clk, gBt.se.va, &gBt.geni, baud, gBt.oversampling);
    if (rc != 0) return rc;
    return qbt_geni_resume(&gBt.geni);
}

int platUartFlow(void *, bool enabled) {
    qbt_geni_set_flow(&gBt.geni, enabled);
    return 0;
}

int platClock(void *, bool on) {
    if (on) {
        if (!gBt.gated) return 0;
        if (!houji_geni_clock_set(gBt.clk, true)) return -EIO;
        houji_geni_restore_clk_sel(gBt.clk, gBt.se.va);
        disarmRxWake();
        IODelay(10);
        gBt.gated = false;
        if (gBt.geni.state == QBT_GENI_STOPPED) {
            int rc = qbt_geni_resume(&gBt.geni);
            if (rc != 0) return rc;
        }
        return 0;
    }

    if (gBt.gated) return 0;
    if (!gBt.allowClkGate) return -EBUSY;

    const uint64_t seqBefore = gBt.rxSeq;
    int qrc = qbt_geni_quiesce(&gBt.geni);
    if (qrc == -EINPROGRESS) {
        const uint64_t limit = monotonicNs() + 50000000ULL;
        while (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED && monotonicNs() < limit) {
            (void)qbt_geni_service(&gBt.geni);
            if (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED)
                IODelay(100);
        }
    }
    if (gBt.geni.state != QBT_GENI_STOPPED) {
        if (gBt.geni.state == QBT_GENI_RUN) return -EBUSY;
        return -EIO;
    }
    if (seqBefore != gBt.rxSeq || qbt_transport_tx_pending()) {
        (void)qbt_geni_resume(&gBt.geni);
        return -EBUSY;
    }
    if (!armRxWake()) {
        (void)qbt_geni_resume(&gBt.geni);
        return -EBUSY;
    }
    /* Keep Host RTS asserted LOW (ready) while UART clock is gated so WCN7850 is NOT flow-controlled
     * and can transmit 0xFD (IBS_WAKE_IND) whenever it has Inquiry Results, Inquiry Complete, or BLE reports! */
    wr32(gBt.se.va, kGeniManualRfr, kGeniRfrReady);
    gBt.gated = true;
    if (!houji_geni_clock_set(gBt.clk, false)) {
        gBt.gated = false;
        disarmRxWake();
        (void)qbt_geni_resume(&gBt.geni);
        return -EIO;
    }
    return 0;
}

void platPump(void *) {
    if (!gBt.gated) {
        while (qbt_geni_service(&gBt.geni)) {}
    }
}

void platWaitUntil(void *, uint64_t deadlineNs) {
    /* Bounded wait used inside synchronous btqca bring-up commands. */
    uint64_t now = monotonicNs();
    if (deadlineNs <= now) return;
    uint64_t slice = now + 2000000ULL; /* wake at most every 2ms during boot */
    if (slice > deadlineNs) slice = deadlineNs;
    sleepUntilNs(slice);
}

size_t platReceive(void *, const uint8_t *data, size_t n) {
    return qbt_transport_receive(data, static_cast<uint32_t>(n));
}

int platFirmwareGet(void *, const char *name, const uint8_t **data, size_t *size) {
    return houji_bt_firmware_read(name, data, size);
}

void platFirmwarePut(void *, const uint8_t *data, size_t size) {
    houji_bt_firmware_free(data, size);
}

void platLog(void *, int level, const char *msg) {
    IOLog("HOUJI-BT[%d]: %s\n", level, msg ? msg : "");
}

void platTraceHci(void *, bool tx, uint8_t type, const uint8_t *bytes, size_t len) {
    if (!gBt.traceHciEnabled) return;
    const uint32_t seq = __atomic_add_fetch(&gBt.hciLogCount, 1u, __ATOMIC_RELAXED);
    char hex[64];
    size_t pos = 0;
    const size_t show = len < 16u ? len : 16u;
    for (size_t i = 0; i < show && pos + 3u < sizeof(hex); ++i) {
        static const char d[] = "0123456789abcdef";
        hex[pos++] = d[(bytes[i] >> 4) & 0xfu];
        hex[pos++] = d[bytes[i] & 0xfu];
        if (i + 1u < show) hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    if (tx && type == 1u && len >= 3u) {
        const uint16_t op = static_cast<uint16_t>(bytes[0] | (bytes[1] << 8));
        IOLog("HOUJI-BT-HCI #%u TX CMD op=0x%04x plen=%u [%s]\n", seq, op, (unsigned)bytes[2], hex);
    } else if (!tx && type == 4u && len >= 2u) {
        if (bytes[0] == 0x0eu && len >= 6u) {
            const uint16_t op = static_cast<uint16_t>(bytes[3] | (bytes[4] << 8));
            IOLog("HOUJI-BT-HCI #%u RX CC  op=0x%04x st=0x%02x len=%zu [%s]\n",
                  seq, op, (unsigned)bytes[5], len, hex);
        } else if (bytes[0] == 0x0fu && len >= 6u) {
            const uint16_t op = static_cast<uint16_t>(bytes[4] | (bytes[5] << 8));
            IOLog("HOUJI-BT-HCI #%u RX CS  op=0x%04x st=0x%02x len=%zu [%s]\n",
                  seq, op, (unsigned)bytes[2], len, hex);
        } else {
            IOLog("HOUJI-BT-HCI #%u RX EV  ev=0x%02x len=%zu [%s]\n",
                  seq, (unsigned)bytes[0], len, hex);
        }
    }
}

/* ---- qbt_transport_ops callbacks ---- */
void transportWake(void *) { wakeWorker(); }

int transportPower(void *, bool enabled) {
    __atomic_store_n(&gBt.powerReq, enabled ? 1u : 2u, __ATOMIC_RELEASE);
    wakeWorker();
    return 0;
}

/* ---- Hardware setup helpers ---- */
bool setupSmmu() {
    HoujiMmioRegion smmu = {};
    if (!houji_geni_map_mmio(kSmmuBase, kSmmuSize, smmu)) {
        IOLog("HOUJI-BT: SMMU map failed\n");
        return false;
    }
    auto sRd = [](void *ctx, unsigned off) -> uint32_t {
        return rd32(*static_cast<uintptr_t *>(ctx), off);
    };
    auto sWr = [](void *ctx, unsigned off, uint32_t v) {
        wr32(*static_cast<uintptr_t *>(ctx), off, v);
    };
    const houji_smmu_io io = { &smmu.va, sRd, sWr };

    houji_hw_lock();
    const houji_smmu_plan plan = houji_smmu_plan_bypass(&io, kUartSmmuSid, gBt.dmaPa, kDmaTotalBytes);
    const char *err = plan.error ? plan.error : houji_smmu_configure_bypass(&io, &plan, kUartSmmuSid);
    houji_hw_unlock();

    houji_geni_unmap_mmio(smmu);
    if (err) {
        IOLog("HOUJI-BT: SMMU bypass sid=0x%x FAILED: %s (slot=%u bank=%u)\n",
              kUartSmmuSid, err, plan.slot, plan.bank);
        return false;
    }
    IOLog("HOUJI-BT: SMMU bypass sid=0x%x ok bank=%u slot=%u reuse=%d dmaPa=0x%llx\n",
          kUartSmmuSid, plan.bank, plan.slot, plan.reuse, (unsigned long long)gBt.dmaPa);
    return true;
}

bool setupDma() {
    gBt.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        kDmaTotalBytes, 0xfffffffffffff000ULL);
    if (!gBt.dmaDesc) return false;
    if (gBt.dmaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        gBt.dmaDesc->release();
        gBt.dmaDesc = nullptr;
        return false;
    }
    gBt.dmaVa = static_cast<uint8_t *>(gBt.dmaDesc->getBytesNoCopy());
    IOByteCount segLen = 0;
    gBt.dmaPa = static_cast<uint64_t>(gBt.dmaDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
    if (!gBt.dmaVa || !gBt.dmaPa || segLen < kDmaTotalBytes || (gBt.dmaPa & 63ULL)) {
        IOLog("HOUJI-BT: DMA alloc invalid va=%p pa=0x%llx seg=%llu\n",
              gBt.dmaVa, (unsigned long long)gBt.dmaPa, (unsigned long long)segLen);
        gBt.dmaDesc->complete(kIODirectionInOut);
        gBt.dmaDesc->release();
        gBt.dmaDesc = nullptr;
        return false;
    }
    memset(gBt.dmaVa, 0, kDmaTotalBytes);
    dcacheCleanInv(gBt.dmaVa, kDmaTotalBytes);

    gBt.txBuf.bytes = gBt.dmaVa;
    gBt.txBuf.address = gBt.dmaPa;
    gBt.txBuf.capacity = QBT_GENI_TX_SIZE;
    for (unsigned i = 0; i < QBT_GENI_RX_COUNT; ++i) {
        const size_t off = QBT_GENI_TX_SIZE + i * QBT_GENI_RX_SIZE;
        gBt.rxBuf[i].bytes = gBt.dmaVa + off;
        gBt.rxBuf[i].address = gBt.dmaPa + off;
        gBt.rxBuf[i].capacity = QBT_GENI_RX_SIZE;
    }
    return true;
}

void writeTlmmCfg(uintptr_t pinVa, uint32_t cfg) {
    const uint32_t old = rd32(pinVa, 0x00u);
    uint32_t next = cfg | kTlmmEgpioEnable;
    if (old & kTlmmEgpioPresent) next |= kTlmmEgpioPresent;
    wr32(pinVa, 0x00u, next);
}

bool setupTlmm() {
    const unsigned uartGpios[4] = { kGpioCts, kGpioRts, kGpioTx, kGpioRx };
    /* Pulls: CTS=pull-down(1), RTS=no-pull(0), TX=no-pull(0), RX=pull-up(3) so idle RX stays HIGH. */
    const uint32_t uartPulls[4] = { 1u, 0u, 0u, 3u };
    for (unsigned i = 0; i < 4u; ++i) {
        if (!houji_geni_map_mmio(kTlmmBase + (uint64_t)uartGpios[i] * 0x1000ULL, 0x1000u, gBt.pinUart[i]))
            return false;
        writeTlmmCfg(gBt.pinUart[i].va, (1u << 2) | (0u << 6) | uartPulls[i]); /* func=1, 2mA */
    }
    disarmRxWake();

    if (!houji_geni_map_mmio(kTlmmBase + (uint64_t)kGpioBtEn * 0x1000ULL, 0x1000u, gBt.pinBtEn) ||
        !houji_geni_map_mmio(kTlmmBase + (uint64_t)kGpioSwCtrl * 0x1000ULL, 0x1000u, gBt.pinSwCtrl))
        return false;

    /* SW_CTRL (GPIO 18): input, pull-down */
    writeTlmmCfg(gBt.pinSwCtrl.va, 1u);
    /* BT_EN (GPIO 17): output 16mA, keep current state until reset pulse */
    const uint32_t btEnBefore = rd32(gBt.pinBtEn.va, 0x04u);
    writeTlmmCfg(gBt.pinBtEn.va, (7u << 6) | (1u << 9));

    IOLog("HOUJI-BT: TLMM ok uart=%x/%x/%x/%x bt_en17(io=%x) sw_ctrl18(io=%x)\n",
          rd32(gBt.pinUart[0].va, 0), rd32(gBt.pinUart[1].va, 0),
          rd32(gBt.pinUart[2].va, 0), rd32(gBt.pinUart[3].va, 0),
          btEnBefore, rd32(gBt.pinSwCtrl.va, 0x04u));
    return true;
}

void setBtReset(bool high) {
    wr32(gBt.pinBtEn.va, 0x04u, high ? (1u << 1) : 0u);
}

void deriveBdAddr() {
    /* Try to derive deterministic BT MAC from /arm-io/wlan local-mac-address (+1, locally-administered unicast). */
    for (unsigned w = 0; w < 20u; ++w) {
        if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
            if (OSData *mac = OSDynamicCast(OSData, wlan->getProperty("local-mac-address"))) {
                if (mac->getLength() == 6u) {
                    memcpy(gBt.bdaddr, mac->getBytesNoCopy(), 6u);
                    gBt.bdaddr[0] = (gBt.bdaddr[0] & 0xfeu) | 0x02u;
                    gBt.bdaddr[5] = static_cast<uint8_t>(gBt.bdaddr[5] + 1u);
                    wlan->release();
                    return;
                }
            }
            wlan->release();
        }
        IOSleep(150);
    }
    /* Fallback deterministic locally-administered unicast MAC for houji SM8650 */
    static const uint8_t kFallback[6] = { 0x02, 0x86, 0x50, 0x14, 0x00, 0x01 };
    memcpy(gBt.bdaddr, kFallback, 6u);
}

static void setDataProp(IORegistryEntry *entry, const char *key, const void *bytes, unsigned len) {
    if (!entry) return;
    if (OSData *d = OSData::withBytes(bytes, len)) {
        entry->setProperty(key, d);
        d->release();
    }
}

void publishDeviceTreeProperties(uint32_t speed) {
    const uint32_t encLe = 1u; /* H4 / UART.SK */
    const uint32_t spdLe = speed;
    const uint32_t leFlag = 1u;

    if (IORegistryEntry *bt = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane)) {
        setDataProp(bt, "transport-encoding", &encLe, sizeof(encLe));
        setDataProp(bt, "transport-speed", &spdLe, sizeof(spdLe));
        setDataProp(bt, "local-mac-address", gBt.bdaddr, sizeof(gBt.bdaddr));
        if (IOService *svc = OSDynamicCast(IOService, bt)) {
            svc->registerService();
        }
        bt->release();
        IOLog("HOUJI-BT: published /arm-io/bluetooth enc=%u speed=%u mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
              encLe, spdLe, gBt.bdaddr[0], gBt.bdaddr[1], gBt.bdaddr[2],
              gBt.bdaddr[3], gBt.bdaddr[4], gBt.bdaddr[5]);
    } else {
        /* Fallback: publish IOService("bluetooth") directly under /arm-io if ADT node missing */
        IOLog("HOUJI-BT: WARNING /arm-io/bluetooth not found in gIODTPlane; creating fallback IOService\n");
        if (IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane)) {
            if (IOService *svc = new IOService) {
                if (svc->init()) {
                    svc->setName("bluetooth");
                    svc->setProperty("compatible", "qcom,wcn7850-bt");
                    svc->setProperty("device_type", "bluetooth");
                    setDataProp(svc, "transport-encoding", &encLe, sizeof(encLe));
                    setDataProp(svc, "transport-speed", &spdLe, sizeof(spdLe));
                    setDataProp(svc, "local-mac-address", gBt.bdaddr, sizeof(gBt.bdaddr));
                    svc->attachToParent(armIo, gIODTPlane);
                    if (IOService *armSvc = OSDynamicCast(IOService, armIo)) {
                        svc->attach(armSvc);
                    }
                    svc->registerService();
                }
                svc->release();
            }
            armIo->release();
        }
    }

    if (IORegistryEntry *prod = IORegistryEntry::fromPath("/product", gIODTPlane)) {
        if (!prod->getProperty("bluetooth-le")) {
            setDataProp(prod, "bluetooth-le", &leFlag, sizeof(leFlag));
        }
        prod->release();
    }
}

bool runGeniLoopbackTest() {
    static const uint8_t kPattern[16] = {
        0x01, 0x03, 0x0c, 0x00, 0x55, 0xaa, 0x12, 0x34,
        0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0xfe, 0xfd
    };
    gBt.loopbackMode = true;
    gBt.loopRxLen = 0;
    memset(gBt.loopRx, 0, sizeof(gBt.loopRx));

    int rc = houji_geni_configure_baud(gBt.clk, gBt.se.va, &gBt.geni, 115200u, gBt.oversampling);
    if (rc != 0) {
        gBt.loopbackMode = false;
        IOLog("HOUJI-BT: loopback set_rate failed rc=%d\n", rc);
        return false;
    }
    wr32(gBt.se.va, kGeniLoopback, 3u); /* TX_RX + CTS_RTS internal loopback */
    rc = qbt_geni_start(&gBt.geni);
    if (rc != 0) {
        wr32(gBt.se.va, kGeniLoopback, 0u);
        gBt.loopbackMode = false;
        IOLog("HOUJI-BT: loopback geni_start failed rc=%d\n", rc);
        return false;
    }
    qbt_geni_set_flow(&gBt.geni, false);

    size_t sent = qbt_geni_write(&gBt.geni, kPattern, sizeof(kPattern));
    const uint64_t limit = monotonicNs() + 150000000ULL;
    while (gBt.loopRxLen < sizeof(kPattern) && monotonicNs() < limit && gBt.geni.state == QBT_GENI_RUN) {
        (void)qbt_geni_service(&gBt.geni);
        if (gBt.loopRxLen < sizeof(kPattern)) sleepUntilNs(monotonicNs() + 2000000ULL);
    }

    const bool matched = (sent == sizeof(kPattern)) && (gBt.loopRxLen == sizeof(kPattern)) &&
                         (memcmp(gBt.loopRx, kPattern, sizeof(kPattern)) == 0);
    IOLog("HOUJI-BT: GENI loopback %s sent=%zu rx=%zu irqs=%llu tx_dma=%llu rx_dma=%llu errs=%llu/%llu\n",
          matched ? "PASS" : "FAIL", sent, gBt.loopRxLen,
          (unsigned long long)gBt.geni.stats.interrupts,
          (unsigned long long)gBt.geni.stats.tx_dma,
          (unsigned long long)gBt.geni.stats.rx_dma,
          (unsigned long long)gBt.geni.stats.dma_errors,
          (unsigned long long)gBt.geni.stats.line_errors);

    /* Quiesce back to STOPPED and disable loopback */
    (void)qbt_geni_quiesce(&gBt.geni);
    const uint64_t qLim = monotonicNs() + 100000000ULL;
    while (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED && monotonicNs() < qLim) {
        (void)qbt_geni_service(&gBt.geni);
        if (gBt.geni.state != QBT_GENI_STOPPED) IODelay(200);
    }
    wr32(gBt.se.va, kGeniLoopback, 0u);
    qbt_geni_set_flow(&gBt.geni, true);
    gBt.loopbackMode = false;
    return matched && gBt.geni.state == QBT_GENI_STOPPED;
}

int bringUpController() {
    if (gBt.btRunning) {
        struct qbt_info info = {};
        qbt_get_info(gBt.q, &info);
        qbt_transport_power_result(true, 0, info.firmware, info.baud);
        return 0;
    }

    disarmRxWake();
    gBt.gated = false;
    __atomic_store_n(&gBt.rxWakeIrqs, 0u, __ATOMIC_RELEASE);
    if (!houji_geni_clock_set(gBt.clk, true)) {
        IOLog("HOUJI-BT: clock enable failed\n");
        qbt_transport_power_result(true, EIO, "", gBt.operatingBaud);
        return -EIO;
    }

    if (gBt.geni.state != QBT_GENI_STOPPED) {
        const struct qbt_geni_ops gops = {
            nullptr, geniRead, geniWrite, geniBarrier, geniSync,
            geniNowNs, geniIrqMask, geniWakeWorker, geniReceive
        };
        int prc = qbt_geni_prepare(&gBt.geni, &gops, &gBt.txBuf, gBt.rxBuf);
        if (prc != 0) {
            IOLog("HOUJI-BT: qbt_geni_prepare failed rc=%d\n", prc);
            qbt_transport_power_result(true, -prc, "", gBt.operatingBaud);
            return prc;
        }
    }

    int rrc = houji_geni_configure_baud(gBt.clk, gBt.se.va, &gBt.geni, 115200u, gBt.oversampling);
    if (rrc != 0) {
        qbt_transport_power_result(true, -rrc, "", gBt.operatingBaud);
        return rrc;
    }

    /* Hardware reset WCN7850 BT core via GPIO 17 (BT_EN). NEVER touch GPIO 16 (WL_EN)! */
    const uint32_t swBefore = rd32(gBt.pinSwCtrl.va, 0x04u) & 1u;
    setBtReset(false);
    IOSleep(50);
    const uint32_t swLow = rd32(gBt.pinSwCtrl.va, 0x04u) & 1u;
    setBtReset(true);
    IOSleep(100);
    const uint32_t swHigh = rd32(gBt.pinSwCtrl.va, 0x04u) & 1u;
    IOLog("HOUJI-BT: BT_EN pulsed (sw_ctrl: before=%u low=%u high=%u)\n", swBefore, swLow, swHigh);

    int src = qbt_geni_start(&gBt.geni);
    if (src != 0) {
        IOLog("HOUJI-BT: qbt_geni_start failed rc=%d\n", src);
        qbt_transport_power_result(true, -src, "", gBt.operatingBaud);
        return src;
    }
    qbt_geni_set_flow(&gBt.geni, true);

    IOLog("HOUJI-BT: starting qbt_boot(baud=%u, mac=%02x:%02x:%02x:%02x:%02x:%02x)\n",
          gBt.operatingBaud, gBt.bdaddr[0], gBt.bdaddr[1], gBt.bdaddr[2],
          gBt.bdaddr[3], gBt.bdaddr[4], gBt.bdaddr[5]);

    int brc = qbt_boot(gBt.q, gBt.operatingBaud, gBt.bdaddr);
    struct qbt_info info = {};
    struct qbt_stats st = {};
    qbt_get_info(gBt.q, &info);
    qbt_get_stats(gBt.q, &st);

    if (brc != 0) {
        IOLog("HOUJI-BT: qbt_boot FAILED rc=%d state=%u rom=0x%x patch=0x%x soc=0x%x tlv=%llu/%llu rx=%llu tx=%llu\n",
              brc, info.state, info.rom, info.patch, info.soc,
              (unsigned long long)st.tlv_sent, (unsigned long long)st.tlv_acks,
              (unsigned long long)st.rx_bytes, (unsigned long long)st.tx_bytes);
        (void)qbt_geni_quiesce(&gBt.geni);
        qbt_transport_power_result(true, -brc > 0 ? -brc : EIO, info.firmware, gBt.operatingBaud);
        return brc;
    }

    qbt_set_service(gBt.q, true);
    gBt.btRunning = true;
    IOLog("HOUJI-BT: qbt_boot PASS fw='%s' rom=0x%x patch=0x%x soc=0x%x prod=0x%x baud=%u tlv=%llu/%llu\n",
          info.firmware, info.rom, info.patch, info.soc, info.product, info.baud,
          (unsigned long long)st.tlv_sent, (unsigned long long)st.tlv_acks);
    qbt_transport_power_result(true, 0, info.firmware, info.baud);
    return 0;
}

void shutDownController() {
    if (!gBt.btRunning) {
        qbt_transport_power_result(false, 0, "", gBt.operatingBaud);
        return;
    }
    if (gBt.gated) {
        (void)platClock(nullptr, true);
    }
    (void)qbt_shutdown(gBt.q);
    if (!gBt.gated) {
        (void)qbt_geni_quiesce(&gBt.geni);
        const uint64_t limit = monotonicNs() + 100000000ULL;
        while (gBt.geni.state != QBT_GENI_STOPPED && gBt.geni.state != QBT_GENI_FAILED && monotonicNs() < limit) {
            (void)qbt_geni_service(&gBt.geni);
            if (gBt.geni.state != QBT_GENI_STOPPED) IODelay(200);
        }
    }
    disarmRxWake();
    setBtReset(false);
    (void)houji_geni_clock_set(gBt.clk, false);
    gBt.gated = false;
    __atomic_store_n(&gBt.rxWakeIrqs, 0u, __ATOMIC_RELEASE);
    gBt.btRunning = false;
    IOLog("HOUJI-BT: controller powered OFF (BT_EN=0, S6 gated; WL_EN & rails untouched)\n");
    qbt_transport_power_result(false, 0, "", gBt.operatingBaud);
}

void btWorkerThread(void *, wait_result_t) {
    IOLog("HOUJI-BT: worker started (QUP2_SE6 @ 0x%llx, intid=%u, tlmm=%u, sid=0x%x)\n",
          (unsigned long long)kUartSeBase, kUartIntid, kTlmmIntid, kUartSmmuSid);

    if (!houji_geni_map_mmio(kUartSeBase, kUartSeSize, gBt.se) ||
        !houji_geni_map_mmio(kQup2WrapBase, kQup2WrapSize, gBt.wrap) ||
        !houji_geni_clock_init(gBt.clk)) {
        IOLog("HOUJI-BT: MMIO/clock map failed\n");
        return;
    }

    if (!setupDma() || !setupSmmu() || !setupTlmm()) {
        IOLog("HOUJI-BT: DMA/SMMU/TLMM setup failed\n");
        return;
    }

    if (!houji_geni_clock_set(gBt.clk, true)) {
        IOLog("HOUJI-BT: initial QUP2_S6 clock enable failed\n");
        return;
    }

    const uint32_t hwVer = rd32(gBt.wrap.va, kWrapHwVer);
    const uint32_t fwRev = rd32(gBt.se.va, kGeniFwRev);
    const uint32_t proto = (fwRev >> 8) & 0xffu;
    gBt.oversampling = (hwVer >= 0x02050000u) ? 16u : 32u;
    gBt.operatingBaud = houji_geni_pick_fast_baud(gBt.clk, gBt.oversampling, gBt.requestedBaud);
    IOLog("HOUJI-BT: GENI wrap_ver=0x%x fw_rev=0x%x proto=%u osr=%u operating_baud=%u\n",
          hwVer, fwRev, proto, gBt.oversampling, gBt.operatingBaud);

    if (proto != 2u) {
        IOLog("HOUJI-BT: QUP2_SE6 proto=%u is not UART (expected 2)\n", proto);
        return;
    }

    /* Attach UART14 GIC SPI 493 (masked initially) and shared TLMM summary IRQ 240. */
    uint32_t rb = 0;
    uint64_t rt = 0;
    int irc = armcpu_spi_attach(kUartIntid, false, uartIrqHandler, nullptr, &rb, &rt);
    (void)armcpu_spi_mask(kUartIntid, true);
    int trc = armcpu_spi_share(kTlmmIntid, tlmmSummaryIrqHandler, nullptr);
    IOLog("HOUJI-BT: IRQs attached uart=%u(rc=%#x rb=%#x) tlmm=%u(rc=%#x)\n",
          kUartIntid, irc, rb, kTlmmIntid, trc);
    if (irc != 0) return;

    const struct qbt_geni_ops gops = {
        nullptr, geniRead, geniWrite, geniBarrier, geniSync,
        geniNowNs, geniIrqMask, geniWakeWorker, geniReceive
    };
    int prc = qbt_geni_prepare(&gBt.geni, &gops, &gBt.txBuf, gBt.rxBuf);
    if (prc != 0) {
        IOLog("HOUJI-BT: qbt_geni_prepare failed rc=%d\n", prc);
        return;
    }

    /* Verify GENI DMA + SMMU SID 0x423 + GIC SPI 493 end-to-end via internal loopback! */
    if (!runGeniLoopbackTest()) {
        IOLog("HOUJI-BT: GENI loopback test FAILED; aborting BT bring-up safely\n");
        return;
    }

    /* Initialize qbt protocol core and register kern.qbt_* sysctls early. */
    const struct qbt_platform pops = {
        nullptr, platAlloc, platFree, platNowNs,
        platUartWrite, platUartDrained, platUartSpeed, platUartFlow,
        platClock, platPump, platWaitUntil, platReceive,
        platFirmwareGet, platFirmwarePut, platLog, platTraceHci
    };
    gBt.q = qbt_create(&pops);
    if (!gBt.q) {
        IOLog("HOUJI-BT: qbt_create failed\n");
        return;
    }

    const struct qbt_transport_ops tops = { nullptr, transportWake, transportPower };
    int xrc = qbt_transport_init(&tops);
    IOLog("HOUJI-BT: qbt_transport_init rc=%d\n", xrc);

    /* Wait for /arm-io/wlan MAC (short) and publish /arm-io/bluetooth properties. */
    deriveBdAddr();
    publishDeviceTreeProperties(gBt.operatingBaud);
    gBt.hwReady = true;

    /* Wait up to 60s for gpuaddon extraction to stage WCN7850 BT firmware in /private/var/ngpu/firmware/qca/. */
    bool fwReady = false;
    for (unsigned i = 0; i < 240u; ++i) {
        if (houji_bt_firmware_exists("qca/hmtbtfw20.tlv")) {
            fwReady = true;
            break;
        }
        IOSleep(250);
    }
    if (!fwReady) {
        IOLog("HOUJI-BT: firmware /private/var/ngpu/firmware/qca/hmtbtfw20.tlv not found after 60s; idling until requested\n");
        qbt_transport_power_result(true, ENOENT, "", gBt.operatingBaud);
    } else {
        (void)bringUpController();
    }

    /* Main event-driven worker loop (zero polling spin). */
    uint8_t txTmp[2048];
    uint64_t lastStatsNs = monotonicNs();
    for (;;) {
        const uint32_t preq = __atomic_exchange_n(&gBt.powerReq, 0u, __ATOMIC_ACQ_REL);
        if (preq == 1u) {
            (void)bringUpController();
        } else if (preq == 2u) {
            shutDownController();
        }

        const int32_t creq = __atomic_exchange_n(&gBt.coexReq, -1, __ATOMIC_ACQ_REL);
        if (creq >= 0 && gBt.q) {
            qbt_set_wifi_coex(gBt.q, creq != 0);
        }

        if (__atomic_exchange_n(&gBt.rxWakeIrqs, 0u, __ATOMIC_ACQ_REL) != 0u && gBt.btRunning) {
            qbt_rx_wake(gBt.q);
            /* GPIO wake consumed the first 0xFD (IBS_WAKE_IND) byte while UART clock was gated. */
            const uint8_t wakeByte = 0xfdu;
            gBt.rxSeq++;
            (void)qbt_receive(gBt.q, &wakeByte, 1u);
        }

        if (gBt.btRunning) {
            if (!gBt.gated) {
                while (qbt_geni_service(&gBt.geni)) {}
            }

            const bool nowActive = qbt_transport_active();
            if (nowActive && !gBt.wasTransportActive) {
                houji_bt_shim_reset(&gBt.shim);
            }
            gBt.wasTransportActive = nowActive;

            /* Drain host TX from UART.SK through cleanroom HCI compatibility shim into qbt. */
            for (;;) {
                const uint32_t pend = qbt_transport_tx_pending();
                if (!pend) break;
                const size_t cap = qbt_transmit_capacity(gBt.q);
                if (cap < 300u) break;
                size_t want = pend;
                if (want > cap - 260u) want = cap - 260u;
                if (want > sizeof(txTmp)) want = sizeof(txTmp);
                const uint32_t got = qbt_transport_tx_take(txTmp, static_cast<uint32_t>(want));
                if (!got) break;
                auto passTx = [](void *c, const uint8_t *b, size_t n) {
                    (void)qbt_transmit(static_cast<struct qbt *>(c), b, n);
                };
                houji_bt_shim_feed_tx(&gBt.shim, txTmp, got, passTx, gBt.q);
            }

            qbt_step(gBt.q);
            if (!gBt.gated) {
                while (qbt_geni_service(&gBt.geni)) {}
            }

            /* Flush any synthetic Command Complete replies strictly at H4 RX packet boundary. */
            if (houji_bt_shim_has_synth(&gBt.shim) && qbt_rx_at_boundary(gBt.q)) {
                auto sendRx = [](void *, const uint8_t *b, uint32_t n) -> uint32_t {
                    return qbt_transport_receive(b, n);
                };
                houji_bt_shim_flush_rx(&gBt.shim, sendRx, nullptr);
            }

            /* Periodic compact telemetry every 30s while active */
            const uint64_t now = monotonicNs();
            if (now - lastStatsNs >= 30000000000ULL) {
                lastStatsNs = now;
                struct qbt_info info = {};
                struct qbt_stats st = {};
                qbt_get_info(gBt.q, &info);
                qbt_get_stats(gBt.q, &st);
                IOLog("HOUJI-BT-STATS: fw='%s' baud=%u rom=0x%x active=%d tx=%llu rx=%llu host=%llu deliv=%llu sleep=%llu wake=%llu rxwake=%u gated=%d rev=%llu err=%llu/%llu/%llu disc=inq:%u/%u/%x,ext:%u/%u/%x,ir:%u,le:%u,lee:%u shim=%u/%u/%u\n",
                      info.firmware, info.baud, info.rom,
                      qbt_transport_active() ? 1 : 0,
                      (unsigned long long)st.tx_bytes, (unsigned long long)st.rx_bytes,
                      (unsigned long long)st.host_bytes, (unsigned long long)st.delivered_bytes,
                      (unsigned long long)st.clock_sleeps, (unsigned long long)st.wake_ind,
                      __atomic_load_n(&gBt.rxWakeTotal, __ATOMIC_RELAXED), gBt.gated ? 1 : 0,
                      (unsigned long long)st.clock_reverts,
                      (unsigned long long)gBt.geni.stats.line_errors, (unsigned long long)gBt.geni.stats.dma_errors, (unsigned long long)st.malformed,
                      st.discovery.sent[QBT_INQUIRY], st.discovery.replied[QBT_INQUIRY], (unsigned)st.discovery.status[QBT_INQUIRY],
                      st.discovery.sent[QBT_LE_EXT_SCAN_ENABLE], st.discovery.replied[QBT_LE_EXT_SCAN_ENABLE], (unsigned)st.discovery.status[QBT_LE_EXT_SCAN_ENABLE],
                      st.discovery.inquiry_results, st.discovery.le_reports, st.discovery.le_extended_reports,
                      gBt.shim.cmds_passed, gBt.shim.cmds_intercepted, gBt.shim.vscs_intercepted);
            }
        }

        /* Compute next bounded wake deadline across qbt IBS timers and GENI stop timers. */
        uint64_t deadline = UINT64_MAX;
        if (gBt.btRunning) {
            const uint64_t d1 = qbt_deadline(gBt.q);
            const uint64_t d2 = gBt.gated ? UINT64_MAX : qbt_geni_deadline(&gBt.geni);
            deadline = (d1 < d2) ? d1 : d2;
            if (qbt_transport_tx_pending() && qbt_transmit_capacity(gBt.q)) {
                continue; /* immediate more TX work */
            }
        }
        sleepUntilNs(deadline);
    }
}

} // namespace

extern "C" {

int houji_bluetooth_enabled(void) {
    uint32_t en = 1u;
    PE_parse_boot_argn("houji-bt", &en, sizeof(en));
    return en != 0u ? 1 : 0;
}

void houji_bt_set_wifi_coex(int active) {
    __atomic_store_n(&gBt.coexReq, active ? 1 : 0, __ATOMIC_RELEASE);
    wakeWorker();
}

void houji_bluetooth_start(void) {
    if (gBt.started) return;
    gBt.started = true;
    gBt.enabled = (houji_bluetooth_enabled() != 0);
    if (!gBt.enabled) {
        IOLog("HOUJI-BT: disabled by boot-arg houji-bt=0\n");
        return;
    }
    uint32_t baudArg = 0u;
    PE_parse_boot_argn("houji-bt-baud", &baudArg, sizeof(baudArg));
    gBt.requestedBaud = baudArg;
    uint32_t clkGate = 1u;
    PE_parse_boot_argn("houji-bt-clkgate", &clkGate, sizeof(clkGate));
    gBt.allowClkGate = (clkGate != 0u);
    uint32_t traceArg = 0u;
    PE_parse_boot_argn("houji-bt-trace", &traceArg, sizeof(traceArg));
    gBt.traceHciEnabled = (traceArg != 0u);
    gBt.coexReq = -1;

    thread_t th = THREAD_NULL;
    if (kernel_thread_start(btWorkerThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        IOLog("HOUJI-BT: failed to start worker thread\n");
    }
}

} // extern "C"
