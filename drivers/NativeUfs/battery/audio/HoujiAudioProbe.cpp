// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) ADSP AudioReach + dual Cirrus Logic CS35L41 speaker playback driver.
//
// Boot args:
//   houji-audio=<mode>      bit 0 = enable service (default 1), bit 1 = play boot L/R/Both test tone (3)
//   houji-audio-tone-ms=N   override tone duration per phase (default 1500 ms total)
//   houji-audio-atten=N     boot tone attenuation in dB (default 18)
//   houji-audio-gain=N      CS35L41 analog PCM gain index 0..20 (default 16 = +16.5 dB)
//   houji-audio-rcv=0|1     TLMM GPIO 70 Top speaker/receiver switch (default 1 = HIGH)
//   audio-pa=<phys>         optional override for 24 KiB low-32-bit DMA buffer
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSharedPtr.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/vm_param.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "HoujiAdsp.h"
#include "HoujiGpr.h"
#include "HoujiAudioReach.h"
#include "HoujiGeniI2c.h"
#include "HoujiSmmuBypass.h"
#include "HoujiCs35l41.h"
#include "HoujiAudioAbi.h"
}

extern "C" boolean_t pmap_valid_page(ppnum_t page);
extern "C" void houji_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_HoujiAudioService.cpp");
extern "C" void houji_audio_service_start(void);
extern "C" volatile int32_t houji_audio_service_stats[8];

extern "C" {
volatile int32_t  houji_audio_stats[16];
volatile uint32_t houji_audio_amps[CS35L41_NUM_AMPS][4];
volatile int32_t  houji_audio_sync[5] = {0, 0x7fffffff, -0x7fffffff, 0, 0};
}

namespace {

constexpr uint32_t kIntentSize   = 512u;
constexpr uint32_t kIntentCount  = 20u;
constexpr uint32_t kRing         = 32u;
constexpr uint32_t kMessage      = 128u;
constexpr uint32_t kPort         = 0x2001u;

constexpr uint32_t kRate         = HOUJI_AUDIO_RATE;
constexpr uint32_t kChannels     = HOUJI_AUDIO_OUT_CHANNELS;
constexpr uint32_t kPeriodFrames = HOUJI_AUDIO_PERIOD_FRAMES;
constexpr uint32_t kPeriodBytes  = kPeriodFrames * kChannels * 2u;  /* 1920 B */
constexpr uint32_t kSlotStride   = 2048u;
constexpr uint32_t kPlaySlots    = 8u;
constexpr uint32_t kInFlight     = 4u;
constexpr uint32_t kBufferBytes  = 0x6000u;                         /* 24 KiB: 16 KiB play + 8 KiB spare */
constexpr uint32_t kRingFrames   = HOUJI_AUDIO_RING_FRAMES;
constexpr uint32_t kLeadFrames   = 4u * kPeriodFrames;
constexpr uint32_t kKeepMs       = 3000u;

/* SM8650 (pineapple) hardware addresses verified from houji-stock.dts, gcc-sm8650.c, pinctrl-sm8650.c. */
constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kSmmuBase     = 0x15000000ULL;
constexpr uint64_t kSmmuSize     = 0x000d0000ULL;
constexpr uint64_t kI2cSeBase    = 0x00880000ULL;  /* QUPv3_2 SE0 (i2c@880000) */
constexpr uint64_t kI2cSeSize    = 0x00004000ULL;

/* gcc-sm8650.c: GPLL0 enable @ 0x52020 bit 0; QUPv3 Wrap2 + S0 vote @ 0x52010 bits 0..4. */
constexpr uint32_t kGccGpll0Mode   = 0x00000u;
constexpr uint32_t kGccGpll0Enable = 0x52020u;
constexpr uint32_t kGccWrap2Vote   = 0x52010u;
constexpr uint32_t kGccWrap2Bits   = 0x1fu;
constexpr uint32_t kGccWrap2Halts[] = { 0x2328cu, 0x23290u, 0x23294u, 0x232a4u, 0x1e004u };
constexpr uint32_t kGccS0Rcg       = 0x1e010u;
constexpr uint32_t kCbcrClkOff     = 1u << 31;

/* GENI I2C 400 kHz from 19.2 MHz DFS level (mainline i2c-qcom-geni.c): div=2, high=5, low=12, cycle=24. */
constexpr uint32_t kSclCounters    = (5u << 20) | (12u << 10) | 24u;
constexpr uint32_t kClkCfg         = (2u << 4) | 1u;
constexpr uint32_t kGeniIosReg     = 0x908u;
constexpr uint32_t kGeniStatusReg  = 0x40u;

/* TLMM GPIOs (pinctrl-sm8650.c): func=1 for both qup2_se0 (0,1) and i2s1 (121..124). */
constexpr unsigned kI2sPins[]      = { 121u, 122u, 123u, 124u };
constexpr unsigned kI2cPins[]      = { 0u, 1u };
constexpr unsigned kResetBotPin    = 85u;   /* cs35l41@40 (B, Right) */
constexpr unsigned kResetTopPin    = 111u;  /* cs35l41@42 (T, Left)  */
constexpr unsigned kRcvSwitchPin   = 70u;   /* T rcv_gpio_high/low   */
constexpr uint32_t kTlmmEgpioPresent = 1u << 11;
constexpr uint32_t kTlmmEgpioEnable  = 1u << 12; /* 1 = APPS owns pin (qcom,apps), 0 = remote/eGPIO */

/* qcom,msm-audio-ion: iommus = <0x52 0x1001 0x80 0x52 0x1061 0x00>. */
constexpr uint16_t kAudioStreams[] = { 0x1001u, 0x1081u, 0x1061u };

/* Two Cirrus CS35L41 amps on QUP2 SE0: Amp 0 = Top/Left (0x42, slot 0), Amp 1 = Bottom/Right (0x40, slot 1). */
constexpr uint8_t  kAmpAddr[CS35L41_NUM_AMPS] = { CS35L41_ADDR_TOP, CS35L41_ADDR_BOT };
constexpr unsigned kAmpSlot[CS35L41_NUM_AMPS] = { 0u, 1u };

/* 750 Hz sine wave (64 samples per cycle @ 48 kHz). */
const int16_t kSine[64] = {
        0,   3212,   6393,   9512,  12539,  15446,  18204,  20787,
    23170,  25329,  27245,  28898,  30273,  31356,  32137,  32609,
    32767,  32609,  32137,  31356,  30273,  28898,  27245,  25329,
    23170,  20787,  18204,  15446,  12539,   9512,   6393,   3212,
        0,  -3212,  -6393,  -9512, -12539, -15446, -18204, -20787,
   -23170, -25329, -27245, -28898, -30273, -31356, -32137, -32609,
   -32767, -32609, -32137, -31356, -30273, -28898, -27245, -25329,
   -23170, -20787, -18204, -15446, -12539,  -9512,  -6393,  -3212
};

struct Region {
    OSSharedPtr<IOMemoryMap> keep;
    uintptr_t va = 0;
};

bool mapRegion(uint64_t phys, uint64_t length, Region &region, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, length);
    if (!mem) return false;
    region.keep = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | cache), OSNoRetain);
    mem->release();
    region.va = region.keep ? static_cast<uintptr_t>(region.keep->getVirtualAddress()) : 0;
    return region.va != 0;
}

uint32_t rd32(uintptr_t base, uint32_t reg) { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
void wr32(uintptr_t base, uint32_t reg, uint32_t val) {
    *reinterpret_cast<volatile uint32_t *>(base + reg) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t ioRd(void *ctx, uint32_t reg) { return rd32(reinterpret_cast<uintptr_t>(ctx), reg); }
void ioWr(void *ctx, uint32_t reg, uint32_t val) { wr32(reinterpret_cast<uintptr_t>(ctx), reg, val); }
uint32_t smmuRd(void *ctx, unsigned o) { return rd32(reinterpret_cast<uintptr_t>(ctx), o); }
void smmuWr(void *ctx, unsigned o, uint32_t v) { wr32(reinterpret_cast<uintptr_t>(ctx), o, v); }

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

uint64_t dfsSrcHz(unsigned sel) {
    return sel == 0 ? 19200000ULL : sel == 1 ? 600000000ULL : sel == 6 ? 300000000ULL : 0ULL;
}
uint64_t dfsLevelHz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src = (cfg >> 8) & 7u, mode = (cfg >> 12) & 3u, hid = cfg & 0x1fu;
    uint64_t prate = dfsSrcHz(src);
    if (hid) { prate *= 2ULL; prate /= (hid + 1u); }
    if (mode) {
        uint32_t m = mreg & 0xffffu;
        uint32_t n = ((~nreg) & 0xffffu) + m;
        if (n) { prate *= m; prate /= n; }
    }
    return prate;
}

bool rangeUnmanaged(uint64_t start, uint64_t size) {
    const uint64_t pageBytes = 1ULL << PAGE_SHIFT;
    if ((start & (pageBytes - 1ULL)) || (size & (pageBytes - 1ULL))) return false;
    for (uint64_t a = start; a < start + size; a += pageBytes) {
        if (pmap_valid_page(static_cast<ppnum_t>(a >> PAGE_SHIFT))) return false;
    }
    return true;
}

void stage(int s) {
    houji_audio_stats[0] = s;
    IOLog("HOUJI-AUDIO: stage=%d\n", s);
}
void fail(int s) {
    houji_audio_stats[0] = -s;
    IOLog("HOUJI-AUDIO: FAILED at stage=%d status=%d\n", s, houji_audio_stats[1]);
}

struct Audio {
    Region gccLow, gcc1e, gcc23, gccVote, smmu, se, low;
    Region pins[16];
    unsigned pinCount = 0;
    GeniI2c bus = {};

    uint64_t mpssLowBase = 0;
    uint64_t bufferPa = 0;
    uint64_t dspAddr = 0;
    uint8_t *bufferVa = nullptr;

    HoujiAdspChannel *channel = nullptr;
    IOLock *lock = nullptr;
    IOSimpleLock *ringLock = nullptr;
    struct { uint32_t length; uint8_t data[kMessage]; } ring[kRing];
    uint32_t ringHead = 0, ringCount = 0, token = 0, handle = 0;
    volatile uint32_t up = 0;

    uint32_t mode = 1, toneMs = 0, atten = 36, gainIdx = 16, rcvHigh = 1;
    uint32_t ampsFound = 0;
    uint32_t i2cErrLogged = 0;

    OSSharedPtr<IOBufferMemoryDescriptor> control, outRing, inRing;
    HoujiAudioControl *ctl = nullptr;
    int16_t *out = nullptr;
    int16_t *in = nullptr;
    volatile uint32_t want = 0;
    volatile uint32_t serving = 0;
    bool running = false, statusRead = false, tone = false;
    uint64_t next = 0, done = 0, first = 0, stopAsked = 0;
    uint32_t inFlight = 0;
    int64_t baseLead = 0;
    volatile uint32_t started = 0;
};

Audio gAudio;

void dspState(void *, int up) {
    __atomic_store_n(&gAudio.up, up ? 1u : 0u, __ATOMIC_RELEASE);
    if (gAudio.lock) IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
}

void dspReceive(void *, const uint8_t *data, uint32_t length) {
    if (!gAudio.ringLock) return;
    IOSimpleLockLock(gAudio.ringLock);
    if (gAudio.ringCount < kRing) {
        auto &slot = gAudio.ring[(gAudio.ringHead + gAudio.ringCount) % kRing];
        slot.length = length < kMessage ? length : kMessage;
        memcpy(slot.data, data, slot.length);
        gAudio.ringCount++;
    }
    IOSimpleLockUnlock(gAudio.ringLock);
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
}

bool nextAnswer(ArAnswer &a, uint32_t ms) {
    const uint64_t end = nowMs() + ms;
    for (;;) {
        uint8_t data[kMessage];
        uint32_t length = 0;
        IOSimpleLockLock(gAudio.ringLock);
        if (gAudio.ringCount) {
            auto &slot = gAudio.ring[gAudio.ringHead];
            length = slot.length;
            memcpy(data, slot.data, length);
            gAudio.ringHead = (gAudio.ringHead + 1u) % kRing;
            gAudio.ringCount--;
        }
        IOSimpleLockUnlock(gAudio.ringLock);
        if (length) {
            if (ar_parse(data, length, &a) == ArBad) continue;
            houji_audio_stats[2] = houji_audio_stats[2] + 1;
            houji_audio_stats[12] = (int32_t)a.opcode;
            return true;
        }
        const uint64_t now = nowMs();
        if (now >= end) return false;
        uint64_t deadline = 0;
        clock_interval_to_deadline((uint32_t)(end - now), kMillisecondScale, &deadline);
        IOLockLock(gAudio.lock);
        if (!gAudio.ringCount) IOLockSleepDeadline(gAudio.lock, &gAudio.ringCount, deadline, THREAD_UNINT);
        IOLockUnlock(gAudio.lock);
    }
}

bool sendGpr(const uint8_t *packet, uint32_t length) {
    return length && gAudio.channel && houji_adsp_send(gAudio.channel, packet, length) == 0;
}

void handle(const ArAnswer &a);

bool command(uint32_t length, const uint8_t *packet, uint32_t opcode) {
    if (!sendGpr(packet, length)) return false;
    ArAnswer a;
    const uint64_t end = nowMs() + 2000;
    while (nowMs() < end) {
        if (!nextAnswer(a, 2000)) break;
        if (a.opcode == AR_OP_MEM_MAP_DONE && opcode == AR_OP_MEM_MAP) {
            gAudio.handle = a.handle;
            houji_audio_stats[3] = (int32_t)a.handle;
            return true;
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            houji_audio_stats[1] = (int32_t)a.status;
            return a.status == 0;
        }
        if (gAudio.serving && a.opcode == AR_OP_WRITE_DONE) {
            handle(a);
        }
    }
    houji_audio_stats[1] = -60;
    return false;
}

/* ---- GENI I2C polled CS35L41 register I/O (32-bit big-endian reg & value) ---- */
static inline uint32_t bswap32(uint32_t w) {
    return ((w & 0xffu) << 24) | ((w & 0xff00u) << 8) | ((w >> 8) & 0xff00u) | ((w >> 24) & 0xffu);
}

bool i2cXfer(uint8_t addr, const uint8_t *tx, uint32_t txLen, uint32_t rxLen, uint32_t *rxVal) {
    GeniI2c &g = gAudio.bus;
    g.address = addr;
    const int started = rxLen ? geni_i2c_start_read_bytes(&g, tx, txLen, rxLen)
                              : geni_i2c_start_write_bytes(&g, tx, txLen);
    if (started) return false;
    for (int tries = 3; tries > 0; ) {
        for (unsigned i = 0; i < 1000; ++i) {
            const int r = geni_i2c_poll(&g);
            if (r == GeniDone) {
                if (rxVal) *rxVal = bswap32(g.rx);
                return true;
            }
            if (r == GeniFailed) {
                houji_audio_stats[13] = houji_audio_stats[13] + 1;
                if (gAudio.i2cErrLogged < 12u) {
                    gAudio.i2cErrLogged++;
                    IOLog("HOUJI-AUDIO: I2C fail addr=0x%02x tx=%u rx=%u err=%u m_irq=0x%08x ios=0x%x st=0x%x\n",
                          addr, txLen, rxLen, g.error, g.error_status,
                          rd32(gAudio.se.va, kGeniIosReg), rd32(gAudio.se.va, kGeniStatusReg));
                }
                return false;
            }
            IODelay(20);
        }
        if (geni_i2c_timeout(&g) != GeniPending) break;
        --tries;
    }
    houji_audio_stats[13] = houji_audio_stats[13] + 1;
    if (gAudio.i2cErrLogged < 12u) {
        gAudio.i2cErrLogged++;
        IOLog("HOUJI-AUDIO: I2C timeout addr=0x%02x tx=%u rx=%u err=%u m_irq=0x%08x ios=0x%x st=0x%x\n",
              addr, txLen, rxLen, g.error, g.error_status,
              rd32(gAudio.se.va, kGeniIosReg), rd32(gAudio.se.va, kGeniStatusReg));
    }
    return false;
}

int ampRead32(void *ctx, uint32_t reg, uint32_t *val) {
    const uint8_t addr = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(ctx));
    const uint8_t tx[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg };
    return i2cXfer(addr, tx, 4u, 4u, val) ? 0 : -1;
}

int ampWrite32(void *ctx, uint32_t reg, uint32_t val) {
    const uint8_t addr = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(ctx));
    const uint8_t tx[8] = {
        (uint8_t)(reg >> 24), (uint8_t)(reg >> 16), (uint8_t)(reg >> 8), (uint8_t)reg,
        (uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val
    };
    return i2cXfer(addr, tx, 8u, 0u, nullptr) ? 0 : -1;
}

void ampSleepMs(void *, uint32_t ms) { IOSleep(ms); }

Cs35l41Io makeAmpIo(unsigned amp) {
    return Cs35l41Io{ reinterpret_cast<void *>(static_cast<uintptr_t>(kAmpAddr[amp])), ampRead32, ampWrite32, ampSleepMs };
}

/* ---- Step 1: Low 32-bit DMA buffer & APPS SMMU bypass ---- */
bool setupBuffer() {
    uint64_t pa = 0;
    if (PE_parse_boot_argn("audio-pa", &pa, sizeof(pa)) && pa != 0) {
        if ((pa & 0xfffu) || pa + kBufferBytes > 0x100000000ULL) return false;
    } else if (gAudio.mpssLowBase != 0) {
        /* [mpssLowBase + 0x1000 .. + 0x6FFF] (24 KiB): UEFI-reserved, excluded from XNU,
         * unused after startMpss() completes PAS 38/15/4, completely disjoint from RMTFS (+0x8000). */
        pa = gAudio.mpssLowBase + 0x1000ULL;
        if (pa + kBufferBytes > 0x100000000ULL || !rangeUnmanaged(pa, kBufferBytes)) {
            IOLog("HOUJI-AUDIO: mpssLowBase+0x1000=0x%llx rejected\n", (unsigned long long)pa);
            return false;
        }
    } else {
        pa = 0xd0000000ULL;
        if (!rangeUnmanaged(pa, kBufferBytes)) {
            IOLog("HOUJI-AUDIO: fallback 0xd0000000 managed by XNU\n");
            return false;
        }
    }
    if (!mapRegion(pa, kBufferBytes, gAudio.low, kIOMapWriteCombineCache)) return false;
    gAudio.bufferPa = pa;
    gAudio.dspAddr  = pa | (1ULL << 32);  /* ADSP audio stream index 1 (0x1001 & 0xf) */
    gAudio.bufferVa = reinterpret_cast<uint8_t *>(gAudio.low.va);
    memset(gAudio.bufferVa, 0, kBufferBytes);
    IOLog("HOUJI-AUDIO: low DMA buffer pa=0x%llx dspAddr=0x%llx bytes=0x%x\n",
          (unsigned long long)gAudio.bufferPa, (unsigned long long)gAudio.dspAddr, kBufferBytes);
    return true;
}

bool setupSmmu() {
    if (!mapRegion(kSmmuBase, kSmmuSize, gAudio.smmu)) return false;
    const struct houji_smmu_io io = { reinterpret_cast<void *>(gAudio.smmu.va), smmuRd, smmuWr };
    int32_t result = 0;
    for (unsigned i = 0; i < sizeof(kAudioStreams) / sizeof(kAudioStreams[0]); ++i) {
        struct houji_smmu_plan plan = houji_smmu_plan_bypass(&io, kAudioStreams[i], gAudio.bufferPa, kBufferBytes);
        const char *err = plan.error ? plan.error : houji_smmu_configure_bypass(&io, &plan, kAudioStreams[i]);
        if (!err) {
            result |= 1 << i;
            IOLog("HOUJI-AUDIO: SMMU bypass sid=0x%x bank=%u slot=%u reuse=%d\n",
                  kAudioStreams[i], plan.bank, plan.slot, plan.reuse);
        } else {
            IOLog("HOUJI-AUDIO: SMMU sid=0x%x failed: %s (slot=%u bank=%u)\n",
                  kAudioStreams[i], err, plan.slot, plan.bank);
        }
    }
    houji_audio_stats[9] = result;
    return (result & 1) != 0;
}

/* ---- Step 2: TLMM Pins (Secondary I2S, QUP2 SE0 I2C, RCV switch, CS35L41 resets) ---- */
bool setupPins() {
    auto mapPin = [](unsigned gpio) -> uintptr_t {
        if (gAudio.pinCount >= 16u || !mapRegion(kTlmmBase + (uint64_t)gpio * 0x1000ULL, 0x1000u, gAudio.pins[gAudio.pinCount]))
            return 0;
        return gAudio.pins[gAudio.pinCount++].va;
    };
    /* Secondary I2S/TDM: gpio121..124, func=1, 8 mA (code 3), no pull. */
    for (unsigned g : kI2sPins) {
        uintptr_t p = mapPin(g);
        if (!p) return false;
        wr32(p, 0u, (1u << 2) | (3u << 6));
    }
    /* QUP2 SE0 I2C: gpio0 (SDA), gpio1 (SCL), func=1 on SM8650, 2 mA (code 0), pull-up (3).
     * CRITICAL on SM8650: gpio0/gpio1 are eGPIO-capable pins (bit 11 = egpio_present).
     * Bit 12 (egpio_enable) MUST be set to 1 (qcom,apps) so APPS QUP2_SE0 owns the pins;
     * leaving bit 12 = 0 routes them to the remote/island subsystem! */
    uint32_t i2cBefore[2] = {}, i2cAfter[2] = {};
    for (unsigned i = 0; i < 2u; ++i) {
        uintptr_t p = mapPin(kI2cPins[i]);
        if (!p) return false;
        const uint32_t old = rd32(p, 0u);
        i2cBefore[i] = old;
        uint32_t next = (1u << 2) | (0u << 6) | 3u | kTlmmEgpioEnable;
        if (old & kTlmmEgpioPresent) next |= kTlmmEgpioPresent;
        wr32(p, 0u, next);
        i2cAfter[i] = rd32(p, 0u);
    }
    /* Top speaker / receiver analog switch (GPIO 70). */
    uintptr_t rcv = mapPin(kRcvSwitchPin);
    if (!rcv) return false;
    wr32(rcv, 4u, gAudio.rcvHigh ? (1u << 1) : 0u);
    wr32(rcv, 0u, (1u << 9) | (gAudio.rcvHigh ? 3u : 0u));

    /* Hardware reset both CS35L41 amps (GPIO 85 = Bottom 0x40, GPIO 111 = Top 0x42).
     * Matches houji-stock.dts cirrus_reset_default_0/1: output-high, bias-disable, 16 mA (code 7). */
    uintptr_t rstBot = mapPin(kResetBotPin);
    uintptr_t rstTop = mapPin(kResetTopPin);
    if (!rstBot || !rstTop) return false;
    wr32(rstBot, 4u, 0u); wr32(rstBot, 0u, (1u << 9) | (7u << 6));
    wr32(rstTop, 4u, 0u); wr32(rstTop, 0u, (1u << 9) | (7u << 6));
    IOSleep(5);
    wr32(rstBot, 4u, 1u << 1);
    wr32(rstTop, 4u, 1u << 1);
    IOSleep(10);
    IOLog("HOUJI-AUDIO: TLMM ok i2c0=0x%x->0x%x i2c1=0x%x->0x%x rst85=0x%x/0x%x rst111=0x%x/0x%x rcv70=%u\n",
          i2cBefore[0], i2cAfter[0], i2cBefore[1], i2cAfter[1],
          rd32(rstBot, 0u), rd32(rstBot, 4u), rd32(rstTop, 0u), rd32(rstTop, 4u), gAudio.rcvHigh);
    return true;
}

/* ---- Step 3: SM8650 GCC QUPv3 Wrap2 S0 clocks & GENI I2C engine ---- */
bool setupClocks() {
    if (!mapRegion(kGccBase,          0x1000u, gAudio.gccLow)  ||
        !mapRegion(kGccBase + 0x1e000, 0x1000u, gAudio.gcc1e)  ||
        !mapRegion(kGccBase + 0x23000, 0x1000u, gAudio.gcc23)  ||
        !mapRegion(kGccBase + 0x52000, 0x1000u, gAudio.gccVote))
        return false;

    wr32(gAudio.gccVote.va, kGccGpll0Enable & 0xfffu, rd32(gAudio.gccVote.va, kGccGpll0Enable & 0xfffu) | 1u);
    for (unsigned i = 0; i < 10000 && !(rd32(gAudio.gccLow.va, kGccGpll0Mode) & (1u << 31)); ++i) IODelay(10);

    wr32(gAudio.gccVote.va, kGccWrap2Vote & 0xfffu, rd32(gAudio.gccVote.va, kGccWrap2Vote & 0xfffu) | kGccWrap2Bits);
    auto rdHalt = [](uint32_t reg) -> uint32_t {
        const uintptr_t page = ((reg >> 12) == 0x1eu) ? gAudio.gcc1e.va : gAudio.gcc23.va;
        return rd32(page, reg & 0xfffu);
    };
    bool ok = false;
    for (unsigned i = 0; i < 2000 && !ok; ++i) {
        ok = true;
        for (uint32_t reg : kGccWrap2Halts) {
            const uint32_t v = rdHalt(reg);
            if ((v & kCbcrClkOff) && !(v & 2u)) ok = false;
        }
        if (!ok) IODelay(10);
    }
    IOLog("HOUJI-AUDIO: GCC QUP2_S0 clocks ok=%d vote=0x%x halts=%x/%x/%x/%x/%x\n",
          ok, rd32(gAudio.gccVote.va, kGccWrap2Vote & 0xfffu),
          rdHalt(kGccWrap2Halts[0]), rdHalt(kGccWrap2Halts[1]), rdHalt(kGccWrap2Halts[2]),
          rdHalt(kGccWrap2Halts[3]), rdHalt(kGccWrap2Halts[4]));
    return ok;
}

bool setupBus() {
    if (!mapRegion(kI2cSeBase, kI2cSeSize, gAudio.se)) return false;
    const uintptr_t se  = gAudio.se.va;
    const uintptr_t rcg = gAudio.gcc1e.va + (kGccS0Rcg & 0xfffu);
    unsigned level = 0xffu;
    for (unsigned l = 0; l < 8u && level == 0xffu; ++l) {
        const uint64_t hz = dfsLevelHz(rd32(rcg, 0x1cu + 4u * l), rd32(rcg, 0x5cu + 4u * l), rd32(rcg, 0x9cu + 4u * l));
        if (hz == 19200000ULL) level = l;
    }
    const uint32_t fwRev = rd32(se, GENI_FW_REVISION);
    const uint32_t proto = (fwRev >> 8) & 0xffu;
    const uint32_t ifDis = rd32(se, GENI_IF_DISABLE);
    const uint32_t clk0  = rd32(se, GENI_CLK_CFG);
    const uint32_t scl0  = rd32(se, GENI_SCL_COUNTERS);
    IOLog("HOUJI-AUDIO: GENI QUP2_SE0 fw=0x%x proto=%u if_dis=0x%x clk=0x%x scl=0x%x dfs19m=%u\n",
          fwRev, proto, ifDis, clk0, scl0, level);
    houji_audio_stats[10] = (int32_t)((proto << 24) | (clk0 & 0xffffffu));
    if (proto != GENI_PROTO_I2C) return false;
    if (!(clk0 & 1u) || !scl0) {
        if (level == 0xffu) return false;
        wr32(se, 0x28u,  rd32(se, 0x28u) | 0x7fu);
        wr32(se, 0xe30u, rd32(se, 0xe30u) | 0xfu);
        wr32(se, 0x24u,  0x7fu);
        wr32(se, 0x20u,  1u);
        wr32(se, 0xe18u, 0u);
        wr32(se, 0x7cu,  level);
        wr32(se, GENI_CLK_CFG,      kClkCfg);
        wr32(se, GENI_SCL_COUNTERS, kSclCounters);
    }
    const GeniIo io = { ioRd, ioWr, reinterpret_cast<void *>(se) };
    uint32_t cfg = 0;
    if (geni_i2c_prepare(&gAudio.bus, &io, CS35L41_ADDR_TOP, &cfg)) return false;
    IOLog("HOUJI-AUDIO: GENI ready clk=0x%x scl=0x%x ios=0x%x st=0x%x\n",
          rd32(se, GENI_CLK_CFG), rd32(se, GENI_SCL_COUNTERS),
          rd32(se, kGeniIosReg), rd32(se, kGeniStatusReg));
    houji_audio_stats[10] = (int32_t)cfg;
    return true;
}

/* ---- Step 4: Dual Cirrus CS35L41 Amps ---- */
bool setupAmps() {
    uint32_t found = 0;
    for (unsigned a = 0; a < CS35L41_NUM_AMPS; ++a) {
        const Cs35l41Io io = makeAmpIo(a);
        Cs35l41Info info = {};
        const int rc = cs35l41_init_device(&io, kAmpSlot[a], gAudio.gainIdx, &info);
        houji_audio_amps[a][0] = info.devid;
        houji_audio_amps[a][1] = info.revid;
        IOLog("HOUJI-AUDIO: amp[%u] addr=0x%02x slot=%u rc=%d devid=0x%x rev=0x%x otpid=%u otp=%d\n",
              a, kAmpAddr[a], kAmpSlot[a], rc, info.devid, info.revid, info.otpid, info.otp_ok);
        if (rc == 0) found |= (1u << a);
    }
    gAudio.ampsFound = found;
    houji_audio_stats[6] = (int32_t)found;
    if (!found) {
        static const uint8_t kProbeAddrs[] = { 0x40u, 0x41u, 0x42u, 0x43u, 0x28u, 0x2au };
        for (uint8_t pa : kProbeAddrs) {
            uint32_t devid = 0;
            const int rc = ampRead32(reinterpret_cast<void *>(static_cast<uintptr_t>(pa)), CS35L41_DEVID, &devid);
            IOLog("HOUJI-AUDIO: probe addr=0x%02x rc=%d devid=0x%x err=%u m_irq=0x%08x ios=0x%x\n",
                  pa, rc, devid, gAudio.bus.error, gAudio.bus.error_status, rd32(gAudio.se.va, kGeniIosReg));
        }
    }
    return found != 0;
}

void powerUpAmps() {
    for (unsigned a = 0; a < CS35L41_NUM_AMPS; ++a) {
        if (!(gAudio.ampsFound & (1u << a))) continue;
        const Cs35l41Io io = makeAmpIo(a);
        const int rc = cs35l41_power_up(&io);
        if (rc) IOLog("HOUJI-AUDIO: amp[%u] power_up rc=%d\n", a, rc);
    }
}

void powerDownAmps() {
    for (unsigned a = 0; a < CS35L41_NUM_AMPS; ++a) {
        if (!(gAudio.ampsFound & (1u << a))) continue;
        const Cs35l41Io io = makeAmpIo(a);
        cs35l41_power_down(&io);
    }
}

void readAmpStatus() {
    int32_t locked = 0, errors = 0;
    for (unsigned a = 0; a < CS35L41_NUM_AMPS; ++a) {
        if (!(gAudio.ampsFound & (1u << a))) continue;
        const Cs35l41Io io = makeAmpIo(a);
        uint32_t s1 = 0, s3 = 0;
        if (cs35l41_read_status(&io, &s1, &s3) == 0) {
            houji_audio_amps[a][2] = s1;
            houji_audio_amps[a][3] = s3;
            if (s3 & CS35L41_IRQ3_PLL_LOCK) locked |= (1 << a);
            if (s1 & CS35L41_IRQ1_ERRORS)   errors |= (1 << a);
            IOLog("HOUJI-AUDIO: amp[%u] status irq1=0x%08x (pup=%d err=%d) irq3=0x%08x (pll_lock=%d)\n",
                  a, s1, !!(s1 & CS35L41_IRQ1_PUP_DONE), !!(s1 & CS35L41_IRQ1_ERRORS),
                  s3, !!(s3 & CS35L41_IRQ3_PLL_LOCK));
        }
    }
    houji_audio_stats[7] = locked;
    houji_audio_stats[8] = errors;
}

/* ---- Step 5: ADSP SPF Readiness & AudioReach Graphs ---- */
bool waitChannelUp(uint32_t ms) {
    const uint64_t end = nowMs() + ms;
    while (!__atomic_load_n(&gAudio.up, __ATOMIC_ACQUIRE)) {
        if (nowMs() >= end) return false;
        IOSleep(10);
    }
    return true;
}

bool dspReady() {
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned q = 0; q < 100; ++q) {
        const GprPacket pkt = {
            .dst_domain = GPR_DOMAIN_ADSP, .src_domain = GPR_DOMAIN_APPS,
            .src_port = kPort, .dst_port = GPR_PORT_APM,
            .token = ++gAudio.token, .opcode = GPR_OP_APM_GET_SPF_STATE
        };
        if (sendGpr(b, gpr_encode(b, sizeof(b), &pkt, nullptr, 0))) {
            const uint64_t end = nowMs() + 1000;
            ArAnswer a;
            while (nowMs() < end && nextAnswer(a, 1000)) {
                if (a.opcode == GPR_OP_APM_SPF_STATE) {
                    houji_audio_stats[1] = (int32_t)a.status;
                    if (a.status == 1) {
                        IOLog("HOUJI-AUDIO: ADSP SPF ready (queries=%u)\n", q + 1u);
                        return true;
                    }
                    break;
                }
                if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == GPR_OP_APM_GET_SPF_STATE) {
                    houji_audio_stats[1] = (int32_t)a.status;
                    break;
                }
            }
        }
        IOSleep(100);
    }
    fail(51);
    return false;
}

bool openGraphs() {
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = { kRate, 16u, (uint16_t)kChannels };
    if (!command(ar_open_speaker_device(b, sizeof(b), kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { fail(54); return false; }
    if (!command(ar_config_speaker_device(b, sizeof(b), kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(55); return false; }
    if (!command(ar_open_playback_stream(b, sizeof(b), kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { fail(56); return false; }
    if (!command(ar_config_playback_stream(b, sizeof(b), kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(57); return false; }
    if (!command(ar_config_playback_shmem(b, sizeof(b), kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { fail(58); return false; }
    if (!command(ar_map(b, sizeof(b), kPort, ++gAudio.token, gAudio.dspAddr, kBufferBytes), b, AR_OP_MEM_MAP)) { fail(59); return false; }
    IOLog("HOUJI-AUDIO: AudioReach speaker+playback graphs open, mem handle=0x%x\n", gAudio.handle);
    return true;
}

bool graphsCmd(uint32_t opcode) {
    uint8_t b[GPR_MAX_PACKET];
    const uint32_t sgs[2] = {
        opcode == AR_OP_GRAPH_STOP ? AR_SG_PLAY : AR_SG_SPEAKER,
        opcode == AR_OP_GRAPH_STOP ? AR_SG_SPEAKER : AR_SG_PLAY,
    };
    for (unsigned i = 0; i < 2; ++i) {
        if (!command(ar_graph_command(b, sizeof(b), kPort, ++gAudio.token, opcode, sgs[i]), b, opcode)) {
            IOLog("HOUJI-AUDIO: graph cmd 0x%x sg=0x%x failed status=%d\n", opcode, sgs[i], houji_audio_stats[1]);
            return false;
        }
    }
    return true;
}

/* ---- Step 6: Shared CoreAudio Ring + Playback Streaming Loop ---- */
bool setupShared() {
    const IOOptionBits shared = static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    gAudio.control = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, 4096, 4096), OSNoRetain);
    gAudio.outRing = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * kChannels * 2u, 4096), OSNoRetain);
    gAudio.inRing  = OSSharedPtr<IOBufferMemoryDescriptor>(
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, shared, kRingFrames * HOUJI_AUDIO_IN_CHANNELS * 2u, 4096), OSNoRetain);
    if (!gAudio.control || !gAudio.outRing || !gAudio.inRing) return false;
    gAudio.ctl = static_cast<HoujiAudioControl *>(gAudio.control->getBytesNoCopy());
    gAudio.out = static_cast<int16_t *>(gAudio.outRing->getBytesNoCopy());
    gAudio.in  = static_cast<int16_t *>(gAudio.inRing->getBytesNoCopy());
    memset(gAudio.ctl, 0, 4096);
    memset(gAudio.out, 0, kRingFrames * kChannels * 2u);
    memset(gAudio.in,  0, kRingFrames * HOUJI_AUDIO_IN_CHANNELS * 2u);

    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    HoujiAudioControl *c = gAudio.ctl;
    c->rate                = kRate;
    c->out_channels        = kChannels;
    c->in_channels         = HOUJI_AUDIO_IN_CHANNELS;
    c->period_frames       = kPeriodFrames;
    c->ring_frames         = kRingFrames;
    c->lead_frames         = kLeadFrames;
    c->ticks_per_frame_q32 = (uint64_t)(((__uint128_t)1000000000ULL * tb.denom << 32) / ((uint64_t)kRate * tb.numer));
    c->out_anchor_host     = mach_absolute_time();
    c->in_anchor_host      = c->out_anchor_host;
    c->version             = HOUJI_AUDIO_VERSION;
    __atomic_store_n(&c->magic, HOUJI_AUDIO_MAGIC, __ATOMIC_RELEASE);
    return true;
}

uint64_t framesNow() {
    const uint64_t now = mach_absolute_time(), anchor = gAudio.ctl->out_anchor_host;
    return now > anchor ? (uint64_t)(((__uint128_t)(now - anchor) << 32) / gAudio.ctl->ticks_per_frame_q32) : 0;
}

void notePeak(const int16_t *p, uint32_t count) {
    int32_t peak = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const int32_t v = p[i] < 0 ? -p[i] : p[i];
        if (v > peak) peak = v;
    }
    if (peak > 0x7fff) peak = 0x7fff;
    const uint32_t cur = (uint32_t)houji_audio_service_stats[7] & 0xffffu;
    if ((uint32_t)peak > cur)
        houji_audio_service_stats[7] = (int32_t)(((uint32_t)houji_audio_service_stats[7] & 0xffff0000u) | (uint32_t)peak);
}

void syncPlayback() {
    constexpr int64_t kDriftLimit = 3 * (int64_t)kPeriodFrames;
    const uint64_t now = framesNow(), played = gAudio.done - gAudio.first;
    const int64_t lead = (int64_t)(gAudio.next * kPeriodFrames) - (int64_t)now;
    if (played < 2 * kInFlight) return;
    if (played == 2 * kInFlight) {
        gAudio.baseLead = lead;
        houji_audio_sync[4] = (int32_t)lead;
        const int64_t want = lead + 2 * (int64_t)kPeriodFrames;
        gAudio.ctl->lead_frames = (uint32_t)(want < (int64_t)kLeadFrames ? kLeadFrames : want > 24000 ? 24000 : want);
        return;
    }
    const int64_t drift = lead - gAudio.baseLead;
    if (drift < houji_audio_sync[1]) houji_audio_sync[1] = (int32_t)drift;
    if (drift > houji_audio_sync[2]) houji_audio_sync[2] = (int32_t)drift;
    if (drift < -kDriftLimit || drift > kDriftLimit) {
        const int64_t target = (int64_t)now + gAudio.baseLead;
        gAudio.next = target > 0 ? (uint64_t)(target / (int64_t)kPeriodFrames) : 0;
        houji_audio_sync[0] = houji_audio_sync[0] + 1;
    }
}

bool submit(uint64_t period) {
    const uint32_t slot = (uint32_t)(period % kPlaySlots);
    int16_t *dst = reinterpret_cast<int16_t *>(gAudio.bufferVa + slot * kSlotStride);
    const uint64_t startFrame = period * kPeriodFrames;
    const bool haveFresh = gAudio.tone || (gAudio.ctl->out_written >= startFrame + kPeriodFrames);
    if (haveFresh) {
        for (uint32_t i = 0; i < kPeriodFrames; ++i) {
            const uint32_t idx = (uint32_t)((startFrame + i) % kRingFrames) * kChannels;
            dst[2u * i]     = gAudio.out[idx];
            dst[2u * i + 1] = gAudio.out[idx + 1u];
            if (!gAudio.tone) { gAudio.out[idx] = 0; gAudio.out[idx + 1u] = 0; }
        }
        if (!gAudio.tone) notePeak(dst, kPeriodFrames * kChannels);
    } else {
        memset(dst, 0, kPeriodBytes);
        gAudio.ctl->out_late = gAudio.ctl->out_late + 1u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    uint8_t b[GPR_MAX_PACKET];
    const uint64_t addr = gAudio.dspAddr + (uint64_t)slot * kSlotStride;
    if (!sendGpr(b, ar_write(b, sizeof(b), kPort, ++gAudio.token, addr, gAudio.handle, kPeriodBytes)))
        return false;
    gAudio.inFlight++;
    houji_audio_stats[4] = houji_audio_stats[4] + 1;
    return true;
}

void startOutput() {
    if (gAudio.running) return;
    powerUpAmps();
    if (!graphsCmd(AR_OP_GRAPH_PREPARE) || !graphsCmd(AR_OP_GRAPH_START)) {
        powerDownAmps();
        return;
    }
    if (!gAudio.tone) memset(gAudio.out, 0, kRingFrames * kChannels * 2u);
    gAudio.next = gAudio.done = gAudio.first = (framesNow() + kPeriodFrames - 1u) / kPeriodFrames;
    gAudio.ctl->out_frames = 0;
    gAudio.inFlight = 0;
    gAudio.statusRead = false;
    gAudio.running = true;
    while (gAudio.inFlight < kInFlight && submit(gAudio.next)) gAudio.next++;
    __atomic_or_fetch(&gAudio.ctl->state, HoujiAudioOutputRunning, __ATOMIC_ACQ_REL);
    houji_audio_stats[14] = houji_audio_stats[14] + 1;
    IOLog("HOUJI-AUDIO: output started (tone=%d starts=%d)\n", gAudio.tone, houji_audio_stats[14] & 0xffff);
}

void stopOutput() {
    if (!gAudio.running) return;
    gAudio.running = false;
    __atomic_and_fetch(&gAudio.ctl->state, ~HoujiAudioOutputRunning, __ATOMIC_ACQ_REL);
    graphsCmd(AR_OP_GRAPH_STOP);
    powerDownAmps();
    houji_audio_stats[14] = houji_audio_stats[14] + (1 << 16);
    IOLog("HOUJI-AUDIO: output stopped (sent=%d ret=%d late=%u peak=%d)\n",
          houji_audio_stats[4], houji_audio_stats[5], gAudio.ctl->out_late, houji_audio_service_stats[7] & 0xffff);
}

void handle(const ArAnswer &a) {
    if (a.opcode == AR_OP_WRITE_DONE) {
        houji_audio_stats[5] = houji_audio_stats[5] + 1;
        if (a.status) houji_audio_stats[1] = (int32_t)a.status;
        if (gAudio.inFlight) gAudio.inFlight--;
        gAudio.done++;
        gAudio.ctl->out_frames = (gAudio.done - gAudio.first) * kPeriodFrames;
        if (gAudio.running) {
            if (!gAudio.tone) syncPlayback();
            while (gAudio.inFlight < kInFlight && submit(gAudio.next)) gAudio.next++;
        }
        if (gAudio.running && !gAudio.statusRead && (gAudio.done - gAudio.first) == 10u) {
            readAmpStatus();
            gAudio.statusRead = true;
        }
    } else if (a.opcode == GPR_OP_BASIC_RESULT && a.status) {
        houji_audio_stats[1] = (int32_t)a.status;
    }
}

void serve(uint32_t ms) {
    const uint64_t end = ms ? nowMs() + ms : 0;
    for (;;) {
        const uint32_t want = __atomic_load_n(&gAudio.want, __ATOMIC_ACQUIRE);
        if (!ms) {
            if (want & HoujiAudioOutputRunning) {
                gAudio.stopAsked = 0;
                if (!gAudio.running) startOutput();
            } else if (gAudio.running && !gAudio.stopAsked) {
                gAudio.stopAsked = nowMs();
            } else if (gAudio.running && nowMs() - gAudio.stopAsked >= kKeepMs) {
                gAudio.stopAsked = 0;
                stopOutput();
            }
        }
        ArAnswer a;
        if (nextAnswer(a, gAudio.running ? 100u : 1000u)) handle(a);
        if (end && nowMs() >= end) return;
    }
}

void playBootTone() {
    const unsigned shift = gAudio.atten / 6u > 15u ? 15u : gAudio.atten / 6u;
    const uint32_t phaseMs = gAudio.toneMs / 3u ? gAudio.toneMs / 3u : 400u;
    IOLog("HOUJI-AUDIO: playing boot stereo test tone (750Hz atten=%udB phase=%ums)\n", gAudio.atten, phaseMs);
    gAudio.tone = true;
    /* Phase 1: Left (Top 0x42, slot 0) */
    for (uint32_t i = 0; i < kRingFrames; ++i) {
        gAudio.out[2u * i]     = (int16_t)(kSine[i % 64u] >> shift);
        gAudio.out[2u * i + 1] = 0;
    }
    startOutput();
    serve(phaseMs);
    /* Phase 2: Right (Bottom 0x40, slot 1) */
    for (uint32_t i = 0; i < kRingFrames; ++i) {
        gAudio.out[2u * i]     = 0;
        gAudio.out[2u * i + 1] = (int16_t)(kSine[i % 64u] >> shift);
    }
    serve(phaseMs);
    /* Phase 3: Both Stereo */
    for (uint32_t i = 0; i < kRingFrames; ++i) {
        const int16_t s = (int16_t)(kSine[i % 64u] >> shift);
        gAudio.out[2u * i] = s;
        gAudio.out[2u * i + 1] = s;
    }
    serve(phaseMs);
    /* Flush silence before amp shutdown to prevent pop */
    memset(gAudio.out, 0, kRingFrames * kChannels * 2u);
    serve(80u);
    stopOutput();
    gAudio.tone = false;
    houji_audio_service_stats[7] = 0;
    stage(57);
}

bool publishService() {
    void *loadHandle = OSMetaClass::preModLoad("com.apple.iokit.IOStorageFamily");
    if (!loadHandle) {
        IOLog("HOUJI-AUDIO: OSMetaClass::preModLoad failed\n");
        return false;
    }
    houji_audio_service_static_init();
    const OSReturn postRc = OSMetaClass::postModLoad(loadHandle);
    if (postRc != kOSReturnSuccess) {
        IOLog("HOUJI-AUDIO: OSMetaClass::postModLoad failed rc=0x%x\n", (unsigned)postRc);
        return false;
    }
    houji_audio_service_start();
    return houji_audio_service_stats[0] == 1;
}

void audioThread(void *, wait_result_t) {
    const uint64_t t0 = nowMs();
    stage(10);
    if (!setupShared()) { fail(9);  thread_terminate(current_thread()); return; }
    if (!setupBuffer()) { fail(10); thread_terminate(current_thread()); return; }
    if (!setupSmmu())   { fail(11); thread_terminate(current_thread()); return; }
    stage(20);
    if (!setupPins())   { fail(20); thread_terminate(current_thread()); return; }
    stage(30);
    if (!setupClocks()) { fail(30); thread_terminate(current_thread()); return; }
    if (!setupBus())    { fail(31); thread_terminate(current_thread()); return; }
    stage(40);
    if (!setupAmps())   { fail(40); thread_terminate(current_thread()); return; }
    stage(50);
    if (!gAudio.channel || !waitChannelUp(30000u)) { fail(50); thread_terminate(current_thread()); return; }
    stage(51);
    if (!dspReady())    { thread_terminate(current_thread()); return; }
    stage(52);
    if (!openGraphs())  { thread_terminate(current_thread()); return; }
    stage(56);
    if (gAudio.toneMs) playBootTone();

    stage(58);
    if (!publishService()) { fail(58); thread_terminate(current_thread()); return; }

    __atomic_store_n(&gAudio.ctl->state, gAudio.ctl->state | HoujiAudioOutputReady, __ATOMIC_RELEASE);
    __atomic_store_n(&gAudio.serving, 1u, __ATOMIC_RELEASE);
    houji_audio_stats[15] = (int32_t)(nowMs() - t0);
    stage(60);
    IOLog("HOUJI-AUDIO: READY in %d ms (amps=0x%x locked=0x%x err=0x%x)\n",
          houji_audio_stats[15], houji_audio_stats[6], houji_audio_stats[7], houji_audio_stats[8]);
    serve(0);
    thread_terminate(current_thread());
}

}  // namespace

extern "C" IOBufferMemoryDescriptor *houji_audio_memory(uint32_t type) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return nullptr;
    IOBufferMemoryDescriptor *m =
        type == HoujiAudioMemoryControl ? gAudio.control.get() :
        type == HoujiAudioMemoryOutput  ? gAudio.outRing.get() :
        type == HoujiAudioMemoryInput   ? gAudio.inRing.get()  : nullptr;
    if (m) m->retain();
    return m;
}

extern "C" int houji_audio_request(uint32_t selector) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return -1;
    switch (selector) {
    case HoujiAudioStartOutput: __atomic_or_fetch(&gAudio.want,  HoujiAudioOutputRunning, __ATOMIC_ACQ_REL); break;
    case HoujiAudioStopOutput:  __atomic_and_fetch(&gAudio.want, ~HoujiAudioOutputRunning, __ATOMIC_ACQ_REL); break;
    case HoujiAudioStartInput:  return 0;
    case HoujiAudioStopInput:   return 0;
    default: return -1;
    }
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
    return 0;
}

/* Called inside houji_adsp_run() BEFORE adspWorker() starts GLINK, so "adsp_apps" is ready when ADSP opens it. */
extern "C" void houji_audio_channel_register(void) {
    uint32_t mode = 1u;  /* enabled by default; houji-audio=0 disables; houji-audio=3 adds boot test tone */
    PE_parse_boot_argn("houji-audio", &mode, sizeof(mode));
    gAudio.mode = mode;
    if (!mode) {
        IOLog("HOUJI-AUDIO: disabled by houji-audio=0\n");
        return;
    }
    gAudio.toneMs = (mode & 2u) ? 1500u : 0u;
    PE_parse_boot_argn("houji-audio-tone-ms", &gAudio.toneMs, sizeof(gAudio.toneMs));
    PE_parse_boot_argn("houji-audio-atten",   &gAudio.atten,  sizeof(gAudio.atten));
    PE_parse_boot_argn("houji-audio-gain",    &gAudio.gainIdx, sizeof(gAudio.gainIdx));
    PE_parse_boot_argn("houji-audio-rcv",     &gAudio.rcvHigh, sizeof(gAudio.rcvHigh));

    if (!gAudio.lock)     gAudio.lock     = IOLockAlloc();
    if (!gAudio.ringLock) gAudio.ringLock = IOSimpleLockAlloc();
    if (!gAudio.lock || !gAudio.ringLock) { fail(2); return; }

    static const HoujiAdspClient client = { dspState, dspReceive };
    gAudio.channel = houji_adsp_channel("adsp_apps", kIntentSize, kIntentCount, 0, &client, nullptr);
    IOLog("HOUJI-AUDIO: registered adsp_apps channel=%p mode=%u toneMs=%u gain=%u\n",
          gAudio.channel, gAudio.mode, gAudio.toneMs, gAudio.gainIdx);
}

/* Called by adspWorker() right after startMpss() finishes (so SMMU and low buffer are settled). */
extern "C" void houji_audio_start(uint64_t mpssLowBase) {
    if (!gAudio.mode || __atomic_exchange_n(&gAudio.started, 1u, __ATOMIC_ACQ_REL)) return;
    gAudio.mpssLowBase = mpssLowBase;
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(audioThread, nullptr, &thread) != KERN_SUCCESS) {
        fail(3);
        return;
    }
    thread_deallocate(thread);
}
