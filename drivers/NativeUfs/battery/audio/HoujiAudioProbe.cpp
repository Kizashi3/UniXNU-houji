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
extern "C" { void houji_hw_lock(void); void houji_hw_unlock(void); }
#include "HoujiCs35l41.h"
#include "HoujiAudioAbi.h"
#include "QcomRpmh.h"
}
extern "C" IOLock *houji_rpmh_tcs2_lock(void);

extern "C" boolean_t pmap_valid_page(ppnum_t page);
extern "C" void houji_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_HoujiAudioService.cpp");
extern "C" void houji_audio_service_start(void);
extern "C" volatile int32_t houji_audio_service_stats[8];

extern "C" {
volatile int32_t  houji_audio_stats[16];
volatile uint32_t houji_audio_amps[CS35L41_NUM_AMPS][4];
volatile int32_t  houji_audio_sync[5] = {0, 0x7fffffff, -0x7fffffff, 0, 0};
volatile int32_t  houji_mic_stats[16];
volatile int32_t  houji_mic_capture[8];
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
constexpr uint32_t kBufferBytes  = 0x6000u;                         /* 24 KiB: 16 KiB play + 8 KiB capture */
constexpr uint32_t kCapOffset    = 0x4000u;                         /* 4 capture slots * 2048 B in upper 8 KiB */
constexpr uint32_t kCapSlots     = 4u;
constexpr uint32_t kCapBytes     = kPeriodFrames * HOUJI_AUDIO_IN_CHANNELS * 2u; /* 960 B mono 16-bit */
constexpr uint64_t kLpassTlmm    = 0x06e80000ULL;
constexpr uint64_t kTxMacro      = 0x06ae0000ULL;
constexpr uint64_t kVaMacro      = 0x06d44000ULL;
constexpr uint64_t kSwrTx        = 0x06d30000ULL;
constexpr uint64_t kRscDrv       = 0x17a20000ULL;
constexpr uint64_t kCmdDb        = 0x81c60000ULL;
constexpr unsigned kWcdResetPin  = 107u;  /* Xiaomi 14 DT: wcd939x_reset_active = gpio107 */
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
    uint32_t earpieceGainIdx = 13, earpieceRcvHigh = 0;
    int32_t  routePeak = 0;
    uintptr_t rcvPinVa = 0;
    volatile uint32_t wantRoute = HoujiAudioRouteSpeaker;
    volatile uint32_t wantVoiceMode = 0;
    uint32_t activeRoute = HoujiAudioRouteSpeaker;
    uint32_t activeVoiceMode = 0;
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
    Region swr, txMacro, vaMacro, lpi;
    uint8_t swrId = 0, wcdDev = 0;
    uint32_t micSmic = 5u;  /* SWR_MIC4 = 5 (ADC1 = AMIC1 bottom mic on Master Port 2 ch 1) */
    bool micReady = false, micRunning = false;
    uint32_t capInFlight = 0;
    uint64_t capAsked = 0, capDone = 0, capFirst = 0, capStopAsked = 0, capWriteFrame = 0;
    int32_t capSessionPeak = 0;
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
    static uint64_t sLastFailLogMs = 0;
    if (!sendGpr(packet, length)) {
        houji_audio_stats[1] = -5;
        const uint64_t now = nowMs();
        if (now - sLastFailLogMs >= 5000u) {
            sLastFailLogMs = now;
            houji_adsp_log_state("audio-send-fail");
        }
        return false;
    }
    ArAnswer a;
    const uint64_t end = nowMs() + 2000;
    while (nowMs() < end) {
        if (!nextAnswer(a, 2000)) break;
        if (a.opcode == AR_OP_MEM_MAP_DONE && opcode == AR_OP_MEM_MAP) {
            gAudio.handle = a.handle;
            houji_audio_stats[3] = (int32_t)a.handle;
            return true;
        }
        if ((a.opcode == AR_OP_PRM_REQ_DONE && opcode == AR_OP_PRM_REQUEST) ||
            (a.opcode == AR_OP_PRM_REL_DONE && opcode == AR_OP_PRM_RELEASE)) {
            houji_mic_stats[1] = (int32_t)a.status;
            return a.status == 0;
        }
        if (a.opcode == GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
            houji_audio_stats[1] = (int32_t)a.status;
            return a.status == 0;
        }
        if (gAudio.serving && (a.opcode == AR_OP_WRITE_DONE || a.opcode == AR_OP_READ_DONE)) {
            handle(a);
        }
    }
    houji_audio_stats[1] = -60;
    const uint64_t now = nowMs();
    if (now - sLastFailLogMs >= 5000u) {
        sLastFailLogMs = now;
        houji_adsp_log_state("audio-tmo");
    }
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
        houji_hw_lock();
        struct houji_smmu_plan plan = houji_smmu_plan_bypass(&io, kAudioStreams[i], gAudio.bufferPa, kBufferBytes);
        const char *err = plan.error ? plan.error : houji_smmu_configure_bypass(&io, &plan, kAudioStreams[i]);
        houji_hw_unlock();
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
    gAudio.rcvPinVa = rcv;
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
    IOLog("HOUJI-AUDIO: TLMM ok i2c0=0x%x->0x%x i2c1=0x%x->0x%x rst85=0x%x/0x%x rst111=0x%x/0x%x rcv70=%u(0x%x/0x%x)\n",
          i2cBefore[0], i2cAfter[0], i2cBefore[1], i2cAfter[1],
          rd32(rstBot, 0u), rd32(rstBot, 4u), rd32(rstTop, 0u), rd32(rstTop, 4u),
          gAudio.rcvHigh, rd32(rcv, 0u), rd32(rcv, 4u));
    return true;
}

/* ---- Step 3: SM8650 GCC QUPv3 Wrap2 S0 clocks & GENI I2C engine ---- */
bool setupClocks() {
    if (!mapRegion(kGccBase,          0x1000u, gAudio.gccLow)  ||
        !mapRegion(kGccBase + 0x1e000, 0x1000u, gAudio.gcc1e)  ||
        !mapRegion(kGccBase + 0x23000, 0x1000u, gAudio.gcc23)  ||
        !mapRegion(kGccBase + 0x52000, 0x1000u, gAudio.gccVote))
        return false;

    houji_hw_lock();
    wr32(gAudio.gccVote.va, kGccGpll0Enable & 0xfffu, rd32(gAudio.gccVote.va, kGccGpll0Enable & 0xfffu) | 1u);
    houji_hw_unlock();
    for (unsigned i = 0; i < 10000 && !(rd32(gAudio.gccLow.va, kGccGpll0Mode) & (1u << 31)); ++i) IODelay(10);

    houji_hw_lock();
    wr32(gAudio.gccVote.va, kGccWrap2Vote & 0xfffu, rd32(gAudio.gccVote.va, kGccWrap2Vote & 0xfffu) | kGccWrap2Bits);
    houji_hw_unlock();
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

void setRcvPin(bool high) {
    if (!gAudio.rcvPinVa) return;
    wr32(gAudio.rcvPinVa, 4u, high ? (1u << 1) : 0u);
    wr32(gAudio.rcvPinVa, 0u, (1u << 9) | (high ? 3u : 0u));
}

void applyRoute(uint32_t route) {
    const bool rcv = (route == HoujiAudioRouteReceiver);
    setRcvPin(rcv ? (gAudio.earpieceRcvHigh != 0u) : (gAudio.rcvHigh != 0u));
    /* Amp 0 = Top/Left (0x42, earpiece + top speaker), Amp 1 = Bottom/Right (0x40, speaker only). */
    if (gAudio.ampsFound & 1u) {
        const Cs35l41Io ioTop = makeAmpIo(0u);
        (void)cs35l41_set_gain(&ioTop, rcv ? gAudio.earpieceGainIdx : gAudio.gainIdx);
        if (gAudio.running) (void)cs35l41_power_up(&ioTop);
    }
    if (gAudio.ampsFound & 2u) {
        const Cs35l41Io ioBot = makeAmpIo(1u);
        if (rcv) {
            (void)cs35l41_power_down(&ioBot);
        } else if (gAudio.running) {
            (void)cs35l41_set_gain(&ioBot, gAudio.gainIdx);
            (void)cs35l41_power_up(&ioBot);
        }
    }
    gAudio.activeRoute = rcv ? HoujiAudioRouteReceiver : HoujiAudioRouteSpeaker;
    if (gAudio.ctl) {
        uint32_t rf = (gAudio.activeRoute & 1u) | ((gAudio.activeVoiceMode ? 1u : 0u) << 1);
        __atomic_store_n(&gAudio.ctl->route_flags, rf, __ATOMIC_RELEASE);
    }
    const int32_t prevPeak = gAudio.routePeak;
    gAudio.routePeak = 0;
    IOLog("HOUJI-AUDIO: route -> %s (gpio70=%u[0x%x/0x%x] topGain=%u bot=%s running=%d prevPeak=%d)\n",
          rcv ? "RECEIVER" : "SPEAKER",
          rcv ? (gAudio.earpieceRcvHigh != 0u ? 1u : 0u) : (gAudio.rcvHigh != 0u ? 1u : 0u),
          gAudio.rcvPinVa ? rd32(gAudio.rcvPinVa, 0u) : 0u,
          gAudio.rcvPinVa ? rd32(gAudio.rcvPinVa, 4u) : 0u,
          rcv ? gAudio.earpieceGainIdx : gAudio.gainIdx,
          rcv ? "OFF" : (gAudio.running ? "ON" : "IDLE"),
          gAudio.running ? 1 : 0, prevPeak);
}

void powerUpAmps() {
    const bool rcv = (gAudio.activeRoute == HoujiAudioRouteReceiver);
    setRcvPin(rcv ? (gAudio.earpieceRcvHigh != 0u) : (gAudio.rcvHigh != 0u));
    for (unsigned a = 0; a < CS35L41_NUM_AMPS; ++a) {
        if (!(gAudio.ampsFound & (1u << a))) continue;
        if (rcv && a == 1u) continue; /* Keep bottom speaker powered down in earpiece mode */
        const Cs35l41Io io = makeAmpIo(a);
        (void)cs35l41_set_gain(&io, (rcv && a == 0u) ? gAudio.earpieceGainIdx : gAudio.gainIdx);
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
    if (peak > gAudio.routePeak) gAudio.routePeak = peak;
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
        const bool rcv = (!gAudio.tone && gAudio.activeRoute == HoujiAudioRouteReceiver);
        for (uint32_t i = 0; i < kPeriodFrames; ++i) {
            const uint32_t idx = (uint32_t)((startFrame + i) % kRingFrames) * kChannels;
            const int16_t l = gAudio.out[idx];
            const int16_t r = gAudio.out[idx + 1u];
            if (rcv) {
                int32_t mono = ((int32_t)l + (int32_t)r) >> 1;
                if (mono > 32767) mono = 32767;
                else if (mono < -32768) mono = -32768;
                dst[2u * i]     = (int16_t)mono;
                dst[2u * i + 1] = (int16_t)mono; /* amp[1] is powered down; fill both slots safely */
            } else {
                dst[2u * i]     = l;
                dst[2u * i + 1] = r;
            }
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
    gAudio.routePeak = 0;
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
    IOLog("HOUJI-AUDIO: output stopped (sent=%d ret=%d late=%u route=%s routePeak=%d maxPeak=%d)\n",
          houji_audio_stats[4], houji_audio_stats[5], gAudio.ctl->out_late,
          gAudio.activeRoute == HoujiAudioRouteReceiver ? "RECEIVER" : "SPEAKER",
          gAudio.routePeak, houji_audio_service_stats[7] & 0xffff);
}


/* ---- P2-3: Xiaomi 14 WCD939x SoundWire + TX-Macro + AudioReach CODEC_TX3 Capture ---- */
bool micRails() {
    constexpr size_t kDbSize = 0x20000;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kDbSize));
    if (!db) return false;
    Region dbw, rsc;
    bool ok = mapRegion(kCmdDb, kDbSize, dbw) && mapRegion(kRscDrv, 0x10000, rsc);
    if (ok) {
        for (size_t i = 0; i < kDbSize; i += 4) {
            const uint32_t w = rd32(dbw.va, (uint32_t)i);
            memcpy(db + i, &w, 4);
        }
        /* Verified from Xiaomi 14 DT wcd939x-codec + rpmh-regulator-{ldob15,ldoc3,bobb1}:
         *   ldob15 (pmic5-ldo): 1800 mV, HPM=7
         *   ldoc3  (pmic5-ldo): 1200 mV (0x124f80 uV!), HPM=7
         *   bobb1  (pmic5-bob): 3300 mV, AUTO=2 (NEVER 7!) */
        static const struct { const char *name; uint32_t mv; uint32_t mode; } rails[] = {
            { "ldob15", 1800u, 7u },
            { "ldoc3",  1200u, 7u },
            { "bobb1",  3300u, 2u },
        };
        QcomRpmhResource res[3] = {};
        for (unsigned i = 0; i < 3; ++i) {
            if (qcom_cmd_db_find(db, kDbSize, rails[i].name, &res[i])) {
                IOLog("HOUJI-MIC: cmd-db missing %s\n", rails[i].name);
                ok = false;
                break;
            }
        }
        if (ok) {
            const QcomRscLayout layout = qcom_rsc_layout(rd32(rsc.va, 0));
            const uint32_t own = 0xd00u + 2u * layout.tcs_stride;
            IOLock *tcsLock = houji_rpmh_tcs2_lock();
            if (tcsLock) IOLockLock(tcsLock);
            auto sendBatch = [&](const uint32_t *addrs, const uint32_t *vals, unsigned cnt) -> bool {
                for (unsigned w = 0; w < 200u && rd32(rsc.va, own + layout.status) != 1u; ++w) IODelay(50);
                if (rd32(rsc.va, own + layout.status) != 1u) return false;
                QcomRpmhWrite ops[24];
                const unsigned n = qcom_rpmh_active_request(&layout, 2, addrs, vals, cnt, ops, 24);
                if (!n) return false;
                wr32(rsc.va, 0xd00u + layout.irq_clear, 1u << 2);
                for (unsigned i = 0; i < n; ++i) wr32(rsc.va, 0xd00u + ops[i].offset, ops[i].value);
                bool done = false;
                for (unsigned w = 0; w < 2000u; ++w) {
                    if (rd32(rsc.va, own + layout.status) == 1u) { done = true; break; }
                    IODelay(20);
                }
                const unsigned m = qcom_rpmh_finish(&layout, 2, ops, 24);
                for (unsigned i = 0; i < m; ++i) wr32(rsc.va, 0xd00u + ops[i].offset, ops[i].value);
                return done;
            };
            unsigned voted = 0;
            for (unsigned i = 0; i < 3; ++i) {
                const uint32_t addrs[3] = { res[i].address + 8u, res[i].address, res[i].address + 4u };
                const uint32_t vals[3]  = { rails[i].mode, rails[i].mv, 1u };
                if (sendBatch(addrs, vals, 3)) voted++;
            }
            if (tcsLock) IOLockUnlock(tcsLock);
            houji_mic_stats[2] = (int32_t)voted;
            ok = (voted == 3u);
            IOLog("HOUJI-MIC: rails voted=%u/3 (ldob15=0x%x ldoc3=0x%x bobb1=0x%x)\n",
                  voted, res[0].address, res[1].address, res[2].address);
        }
    }
    IOFreeData(db, kDbSize);
    return ok;
}

bool micPrm() {
    uint8_t b[GPR_MAX_PACKET];
    auto runPrm = [&](uint32_t len) -> uint32_t {
        houji_mic_stats[1] = -1;
        const bool ok = command(len, b, AR_OP_PRM_REQUEST);
        return ok ? 0u : (houji_mic_stats[1] == -1 ? 0xffu : ((uint32_t)houji_mic_stats[1] & 0xffu ? (uint32_t)houji_mic_stats[1] & 0xffu : 0xfeu));
    };
    uint32_t st = 0;
    /* IMPORTANT: src_port MUST be kPort (0x2001), NOT AR_PRM_IID (2)! */
    st |= runPrm(ar_prm_vote(b, sizeof b, kPort, ++gAudio.token, AR_HW_MACRO, 1));
    st |= runPrm(ar_prm_vote(b, sizeof b, kPort, ++gAudio.token, AR_HW_DCODEC, 1)) << 8;
    static const struct { uint32_t hz, attr; } clks[] = { { 19200000u, 1u }, { 9600000u, 1u }, { 19200000u, 0u } };
    uint32_t taken = 0, clk = 0;
    for (unsigned i = 0; i < 3 && !taken; ++i) {
        clk = runPrm(ar_prm_clock_attr(b, sizeof b, kPort, ++gAudio.token, AR_CLK_TX_CORE_MCLK, clks[i].hz, clks[i].attr));
        if (!clk) taken = i + 1;
    }
    uint32_t vaTaken = 0, vaClk = 0;
    for (unsigned i = 0; i < 3 && !vaTaken; ++i) {
        vaClk = runPrm(ar_prm_clock_attr(b, sizeof b, kPort, ++gAudio.token, AR_CLK_VA_CORE_MCLK, clks[i].hz, clks[i].attr));
        if (!vaClk) vaTaken = i + 1;
    }
    st |= (clk << 16) | (taken << 24);
    houji_mic_stats[1] = (int32_t)st;
    IOLog("HOUJI-MIC: PRM status=0x%08x (macro=%u dcodec=%u txclk=%u/%u vaclk=%u/%u)\n",
          st, st & 0xffu, (st >> 8) & 0xffu, clk, taken, vaClk, vaTaken);
    return (st & 0xffffu) == 0;
}

uint32_t swrPack(uint8_t data, uint8_t dev, uint8_t id, uint16_t reg) {
    return reg | ((uint32_t)id << 16) | ((uint32_t)dev << 20) | ((uint32_t)data << 24);
}
uint8_t swrNextId() { gAudio.swrId = gAudio.swrId < 14 ? (uint8_t)(gAudio.swrId + 1) : 0; return gAudio.swrId; }
bool swrWrite(uint8_t dev, uint16_t reg, uint8_t value) {
    for (unsigned i = 0; i < 100 && ((rd32(gAudio.swr.va, 0x5050u) >> 8) & 0x1fu) >= 8u; ++i) IODelay(50);
    wr32(gAudio.swr.va, 0x5020u, swrPack(value, dev, swrNextId(), reg));
    return true;
}
bool swrRead(uint8_t dev, uint16_t reg, uint8_t *value) {
    const uint8_t id = swrNextId();
    wr32(gAudio.swr.va, 0x5024u, swrPack(1u, dev, id, reg));
    for (unsigned i = 0; i < 200; ++i) {
        if ((rd32(gAudio.swr.va, 0x5050u) >> 16) & 0x1fu) {
            const uint32_t v = rd32(gAudio.swr.va, 0x5040u);
            if (((v >> 8) & 0xfu) == id) { *value = (uint8_t)v; return true; }
            wr32(gAudio.swr.va, 0x308u, 1u);
            break;
        }
        IODelay(50);
    }
    houji_mic_stats[14] = houji_mic_stats[14] + 1;
    return false;
}
bool swrUpdate(uint8_t dev, uint16_t reg, uint8_t mask, uint8_t value) {
    uint8_t v = 0;
    if (!swrRead(dev, reg, &v)) return false;
    return swrWrite(dev, reg, (uint8_t)((v & ~mask) | (value & mask)));
}

bool micGraphsCmd(uint32_t op) {
    static const uint32_t up[2]   = { AR_SG_MIC, AR_SG_CAPTURE };
    static const uint32_t down[2] = { AR_SG_CAPTURE, AR_SG_MIC };
    const uint32_t *seq = (op == AR_OP_GRAPH_STOP || op == AR_OP_GRAPH_CLOSE) ? down : up;
    uint8_t b[GPR_MAX_PACKET];
    for (unsigned i = 0; i < 2; ++i) {
        if (!command(ar_graph_command(b, sizeof b, kPort, ++gAudio.token, op, seq[i]), b, op)) return false;
    }
    return true;
}

bool submitCap(uint64_t period) {
    const uint32_t slot = (uint32_t)(period % kCapSlots);
    uint8_t b[GPR_MAX_PACKET];
    const uint64_t addr = gAudio.dspAddr + kCapOffset + (uint64_t)slot * kSlotStride;
    if (!sendGpr(b, ar_read(b, sizeof b, kPort, (uint32_t)period, addr, gAudio.handle, kCapBytes))) return false;
    gAudio.capInFlight++;
    gAudio.capAsked++;
    houji_mic_capture[2] = (int32_t)gAudio.capAsked;
    return true;
}

void startInput() {
    if (!gAudio.micReady || gAudio.micRunning) return;
    if (!micGraphsCmd(AR_OP_GRAPH_PREPARE) || !micGraphsCmd(AR_OP_GRAPH_START)) {
        IOLog("HOUJI-MIC: startInput graph cmd failed\n");
        return;
    }
    if (gAudio.in) memset(gAudio.in, 0, kRingFrames * HOUJI_AUDIO_IN_CHANNELS * 2u);
    const uint64_t nowF = framesNow();
    gAudio.capWriteFrame = nowF > kPeriodFrames ? nowF - kPeriodFrames : 0;
    gAudio.capFirst = gAudio.capDone;
    gAudio.capSessionPeak = 0;
    gAudio.capInFlight = 0;
    gAudio.micRunning = true;
    while (gAudio.capInFlight < kCapSlots) {
        if (!submitCap(gAudio.capAsked)) break;
    }
    __atomic_or_fetch(&gAudio.ctl->state, HoujiAudioInputRunning, __ATOMIC_ACQ_REL);
    IOLog("HOUJI-MIC: input started (writeFrame=%llu)\n", (unsigned long long)gAudio.capWriteFrame);
}

void stopInput() {
    if (!gAudio.micRunning) return;
    gAudio.micRunning = false;
    __atomic_and_fetch(&gAudio.ctl->state, ~HoujiAudioInputRunning, __ATOMIC_ACQ_REL);
    micGraphsCmd(AR_OP_GRAPH_STOP);
    IOLog("HOUJI-MIC: input stopped (asked=%llu done=%llu sessPeak=%d maxPeak=%d)\n",
          (unsigned long long)gAudio.capAsked, (unsigned long long)gAudio.capDone,
          gAudio.capSessionPeak, houji_mic_capture[5]);
}

bool micBringUp() {
    const uint64_t t0 = nowMs();
    uint32_t micEn = 1u;
    PE_parse_boot_argn("houji-mic", &micEn, sizeof micEn);
    if (!micEn) { IOLog("HOUJI-MIC: disabled via boot-arg\n"); return false; }
    uint32_t smic = 5u;  /* SWR_MIC4 (Master Port 2 ch 1 = ADC1 = AMIC1 bottom primary mic) */
    PE_parse_boot_argn("houji-mic-smic", &smic, sizeof smic);
    gAudio.micSmic = smic;

    houji_mic_stats[0] = 1;
    if (!micRails()) { houji_mic_stats[0] = -1; return false; }

    /* Reset WCD939x via TLMM GPIO 107 (active low, output 16 mA). */
    Region rst;
    if (!mapRegion(kTlmmBase + (uint64_t)kWcdResetPin * 0x1000ULL, 0x1000u, rst)) { houji_mic_stats[0] = -2; return false; }
    wr32(rst.va, 4u, 0u);
    wr32(rst.va, 0u, (1u << 9) | (7u << 6));
    IOSleep(20);
    wr32(rst.va, 4u, 1u << 1);
    IOSleep(20);

    houji_mic_stats[0] = 3;
    if (!micPrm()) { houji_mic_stats[0] = -3; return false; }

    /* SM8650 LPI pinctrl (0x06e80000): tx_swr clk=0, data0=1, data1=2, data2=14 -> func1, 4mA (1<<6), slew=1 (1<<11), bus-hold on data. */
    houji_mic_stats[0] = 4;
    if (!mapRegion(kLpassTlmm, 0xf000u, gAudio.lpi)) { houji_mic_stats[0] = -4; return false; }
    static const struct { unsigned pin; uint32_t pull; } lpiPins[] = { { 0u, 0u }, { 1u, 2u }, { 2u, 2u }, { 14u, 2u } };
    for (const auto &lp : lpiPins) {
        wr32(gAudio.lpi.va, lp.pin * 0x1000u, (1u << 11) | (1u << 6) | (1u << 2) | lp.pull);
    }
    IOLog("HOUJI-MIC: LPI pins configured\n");

    /* VA-Macro + TX-Macro clocks & SoundWire clock reset pulse. */
    houji_mic_stats[0] = 5;
    if (!mapRegion(kVaMacro, 0x1000u, gAudio.vaMacro) || !mapRegion(kTxMacro, 0x1000u, gAudio.txMacro)) {
        houji_mic_stats[0] = -5;
        return false;
    }
    const uintptr_t va = gAudio.vaMacro.va, tx = gAudio.txMacro.va;
    wr32(va, 0x00u, rd32(va, 0x00u) | 1u);
    wr32(va, 0x04u, rd32(va, 0x04u) | 3u);
    wr32(va, 0x04u, (rd32(va, 0x04u) & ~2u) | 1u);
    wr32(va, 0x80u, rd32(va, 0x80u) | 2u);
    for (uint32_t r = 0xd0u; r <= 0xd8u; r += 4u) wr32(va, r, (rd32(va, r) & ~0xeeu) | 0xccu);
    wr32(va, 0x08u, rd32(va, 0x08u) | 2u);
    wr32(va, 0x08u, rd32(va, 0x08u) | 1u);
    wr32(va, 0x08u, rd32(va, 0x08u) & ~2u);
    wr32(tx, 0x90u, rd32(tx, 0x90u) | 1u);
    wr32(tx, 0x00u, rd32(tx, 0x00u) | 1u);
    wr32(tx, 0x04u, rd32(tx, 0x04u) | 1u);
    wr32(tx, 0x08u, rd32(tx, 0x08u) | 2u);
    wr32(tx, 0x08u, rd32(tx, 0x08u) | 1u);
    wr32(tx, 0x08u, rd32(tx, 0x08u) & ~2u);
    houji_mic_stats[10] = (int32_t)rd32(tx, 0x00u);
    houji_mic_stats[11] = (int32_t)rd32(va, 0x00u);

    /* TX/VA SoundWire Master (0x06d30000): soft reset, 50x16 frame, auto-enum, clock start. */
    houji_mic_stats[0] = 6;
    if (!mapRegion(kSwrTx, 0x10000u, gAudio.swr)) { houji_mic_stats[0] = -6; return false; }
    const uintptr_t m = gAudio.swr.va;
    const uint32_t swrVer = rd32(m, 0x00u);
    houji_mic_stats[3] = (int32_t)swrVer;
    if ((swrVer >> 24) != 2u) {
        IOLog("HOUJI-MIC: unexpected SWRM ver=0x%08x\n", swrVer);
        houji_mic_stats[0] = -7;
        return false;
    }
    wr32(m, 0x008u, 1u);
    IOSleep(1);
    wr32(m, 0x101cu, (1u << 3) | 7u);
    wr32(m, 0x500u, 1u);
    wr32(m, 0x1048u, (rd32(m, 0x1048u) & ~(0x1fu << 17)) | (0x1fu << 17));
    wr32(m, 0x018u, 1u);
    wr32(m, 0x5060u, 1u);
    wr32(m, 0x314u, 7u | (1u << 31));
    wr32(m, 0x004u, 1u);
    wr32(m, 0x004u, 2u);
    wr32(m, 0x5008u, 0xffffffffu);
    wr32(m, 0x5004u, 0x1ffffu);
    wr32(m, 0x004u, 3u);
    for (unsigned i = 0; i < 500 && !(rd32(m, 0x5064u) & 1u); ++i) IOSleep(1);
    houji_mic_stats[4] = (int32_t)rd32(m, 0x5064u);

    houji_mic_stats[0] = 7;
    uint32_t slaves = 0;
    for (unsigned i = 0; i < 200 && !((slaves = rd32(m, 0x1090u)) & 0x3fffcu); ++i) IOSleep(5);
    houji_mic_stats[5] = (int32_t)slaves;
    if (!(slaves & 0x3fffcu)) {
        IOLog("HOUJI-MIC: no SoundWire slaves attached (ver=0x%08x st=0x%x int=0x%x)\n",
              swrVer, rd32(m, 0x5064u), rd32(m, 0x5000u));
        houji_mic_stats[0] = -8;
        return false;
    }
    unsigned dev = 1u;
    while (dev < 11u && ((slaves >> (2u * dev)) & 3u) == 0u) ++dev;
    gAudio.wcdDev = (uint8_t)dev;
    uint8_t id0 = 0, id1 = 0;
    if (swrRead(gAudio.wcdDev, 0x50u, &id0) && swrRead(gAudio.wcdDev, 0x51u, &id1))
        houji_mic_stats[9] = (int32_t)(id0 | ((uint32_t)id1 << 8));
    IOLog("HOUJI-MIC: SWRM ver=0x%08x slaves=0x%x dev=%u devId=0x%04x\n",
          swrVer, slaves, dev, houji_mic_stats[9]);

    /* WCD939x codec init + Micbias1/3/4 + AMIC1 -> ADC1 + Slave DP1 prep (table-driven for __TEXT_EXEC headroom). */
    houji_mic_capture[0] = 1;
    struct RegOp { uint16_t reg; uint8_t mask; uint8_t val; };
    static const RegOp kWcdOps[] = {
        { 0x3103u, 0x0eu, 0x0eu }, { 0x3103u, 0x80u, 0x80u }, { 0u, 0u, 1u }, { 0x3103u, 0x40u, 0x40u }, { 0u, 0u, 1u },
        { 0x312au, 0x10u, 0x00u }, { 0x3029u, 0xf0u, 0x80u }, { 0x3001u, 0x80u, 0x80u }, { 0x3001u, 0x40u, 0x40u }, { 0u, 0u, 10u },
        { 0x3001u, 0x40u, 0x00u }, { 0x345bu, 0x02u, 0x02u }, { 0x31e1u, 0xffu, 0x14u }, { 0x31dfu, 0x1fu, 0x08u },
        { 0x34d0u, 0xffu, 0x55u }, { 0x34d1u, 0xffu, 0x44u }, { 0x34d2u, 0xffu, 0x11u }, { 0x34d3u, 0xffu, 0x00u }, { 0x34d4u, 0xffu, 0x00u },
        { 0x306bu, 0xe0u, 0xe0u }, { 0x306eu, 0xe0u, 0xe0u }, { 0x3071u, 0xe0u, 0xe0u }, { 0x3074u, 0xe0u, 0xe0u }, { 0x308fu, 0x01u, 0x00u },
        { 0x306cu, 0x07u, 0x01u }, { 0x306fu, 0x07u, 0x01u }, { 0x3072u, 0x07u, 0x01u }, { 0x3075u, 0x07u, 0x01u },
        { 0x3409u, 0xf0u, 0xf0u }, { 0x3408u, 0x18u, 0x18u }, { 0x3417u, 0x01u, 0x01u },
        { 0x3022u, 0x3fu, 0x23u }, { 0x3022u, 0xc0u, 0x40u },
        { 0x3025u, 0x3fu, 0x23u }, { 0x3025u, 0xc0u, 0x40u },
        { 0x3026u, 0x3fu, 0x23u }, { 0x3026u, 0xc0u, 0x40u },
        { 0u, 0u, 5u },
        { 0x3405u, 0xffu, 0x00u }, { 0x345au, 0x0fu, 0x0fu }, { 0x3127u, 0x3fu, 0x11u },
        { 0x3457u, 0x03u, 0x02u }, { 0x300fu, 0x40u, 0x40u }, { 0x3410u, 0x0fu, 0x03u },
        { 0x3409u, 0x10u, 0x10u }, { 0x300fu, 0x40u, 0x00u }, { 0x300eu, 0x1fu, 18u },
        { 0x0102u, 0xffu, 0x00u }, { 0x0103u, 0xffu, 0x00u }, { 0x0105u, 0xffu, 0x01u },
    };
    bool ok = true;
    for (const auto &op : kWcdOps) {
        if (!op.reg) { IOSleep(op.val); continue; }
        ok = ok && (op.mask == 0xffu ? swrWrite(gAudio.wcdDev, op.reg, op.val) : swrUpdate(gAudio.wcdDev, op.reg, op.mask, op.val));
    }
    if (!ok) { houji_mic_capture[0] = -2; return false; }

    houji_mic_capture[0] = 3;
    static const uint8_t kDpOff[7] = { 0x22u, 0x23u, 0x24u, 0x25u, 0x26u, 0x28u, 0x20u };
    static const uint8_t kDpVal[7] = { 1u,    0u,    0u,    0u,    0x0fu, 1u,    0x01u };
    for (uint16_t bank = 0; bank <= 0x10u && ok; bank += 0x10u) {
        for (unsigned j = 0; j < 7u && ok; ++j)
            ok = swrWrite(gAudio.wcdDev, (uint16_t)(0x100u + kDpOff[j] + bank), kDpVal[j]);
    }
    if (!ok) { houji_mic_capture[0] = -3; return false; }

    /* Master DP2 (ch_mask=0x01, lane=1, H=0..15) + atomic SoundWire bank switch. */
    wr32(m, 0x122cu, 0u);
    for (uint32_t bank = 0; bank < 2u; ++bank) {
        wr32(m, 0x1224u + 0x40u * bank, 0x01u | (0x01u << 24));
        wr32(m, 0x1228u + 0x40u * bank, 0x01u);
        wr32(m, 0x1234u + 0x40u * bank, 0xf0u);
    }
    const uint32_t curBank = rd32(m, 0x104Cu) & 1u, nextBank = curBank ^ 1u;
    wr32(m, 0x101Cu + 0x40u * nextBank, 0x0fu);
    wr32(m, 0x5020u, swrPack(0x0fu, 0xFu, 0xFu, nextBank ? 0x70u : 0x60u));
    IOSleep(15);
    const uint32_t newBank = rd32(m, 0x104Cu) & 1u;
    uint8_t rb[6] = {};
    const uint16_t rbAddr[6] = { 0x300eu, 0x300fu, 0x3127u, 0x3410u, (uint16_t)(0x120u + (newBank ? 0x10u : 0u)), (uint16_t)(0x128u + (newBank ? 0x10u : 0u)) };
    for (unsigned i = 0; i < 6u; ++i) swrRead(gAudio.wcdDev, rbAddr[i], &rb[i]);
    IOLog("HOUJI-MIC: SWR bank %u->%u r=%02x,%02x,%02x,%02x,%02x,%02x m=0x%08x\n",
          curBank, newBank, rb[0], rb[1], rb[2], rb[3], rb[4], rb[5], rd32(m, 0x1224u + 0x40u * newBank));

    /* TX-Macro DEC0: SWR_MIC, 48 kHz, 150 Hz HPF, HPF zero-gate release (0x418), +6 dB vol (0x40c). */
    houji_mic_capture[0] = 4;
    wr32(tx, 0x100u, (rd32(tx, 0x100u) & ~0xfu) | (gAudio.micSmic & 0xfu));
    wr32(tx, 0x104u, (rd32(tx, 0x104u) & ~3u) | 1u);
    wr32(tx, 0x404u, (rd32(tx, 0x404u) & ~((3u << 5) | (3u << 1))) | (2u << 5));
    wr32(tx, 0x400u, (rd32(tx, 0x400u) & ~0x3fu) | 0x34u);
    wr32(tx, 0x418u, (rd32(tx, 0x418u) & ~3u) | 2u);
    wr32(tx, 0x418u, (rd32(tx, 0x418u) & ~3u) | 1u);
    IOSleep(6);
    wr32(tx, 0x40cu, 0x06u);

    /* Open & configure AudioReach capture graphs (CODEC_DMA_TX3, 48 kHz mono 16-bit PCM). */
    houji_mic_capture[0] = 5;
    uint8_t b[GPR_MAX_PACKET];
    const ArFormat f = { kRate, 16u, HOUJI_AUDIO_IN_CHANNELS };
    if (!command(ar_open_mic_device(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { houji_mic_capture[0] = -6; return false; }
    if (!command(ar_config_mic_device(b, sizeof b, kPort, ++gAudio.token, &f, 1u), b, AR_OP_SET_CFG)) { houji_mic_capture[0] = -7; return false; }
    if (!command(ar_open_capture_stream(b, sizeof b, kPort, ++gAudio.token), b, AR_OP_GRAPH_OPEN)) { houji_mic_capture[0] = -8; return false; }
    if (!command(ar_config_capture_stream(b, sizeof b, kPort, ++gAudio.token, &f), b, AR_OP_SET_CFG)) { houji_mic_capture[0] = -9; return false; }
    if (!micGraphsCmd(AR_OP_GRAPH_PREPARE) || !micGraphsCmd(AR_OP_GRAPH_START)) { houji_mic_capture[0] = -10; return false; }

    IOSleep(300);
    wr32(tx, 0x400u, rd32(tx, 0x400u) & ~0x10u);

    /* Boot self-test + automatic SWR_MIC channel probe (if default smic is silent after settle). */
    houji_mic_capture[0] = 6;
    uint64_t sum = 0, samples = 0;
    int32_t peak = 0, nonzero = 0;
    uint32_t back = 0, tok = 0;
    static const uint32_t kCands[9] = { 0u, 1u, 5u, 2u, 6u, 3u, 4u, 7u, 8u };
    uint32_t bestSmic = gAudio.micSmic;
    int32_t bestPeak = -1, bestNz = 0;
    uint64_t bestSum = 0, bestSmp = 0;
    for (unsigned ci = 0; ci < 9u; ++ci) {
        const uint32_t c = (ci == 0u) ? gAudio.micSmic : kCands[ci];
        if (ci > 0u && c == gAudio.micSmic) continue;
        if (ci > 0u) wr32(tx, 0x100u, (rd32(tx, 0x100u) & ~0xfu) | (c & 0xfu));
        const uint32_t drainN = (ci == 0u) ? 15u : 6u, measN = (ci == 0u) ? 25u : 10u, total = drainN + measN;
        uint32_t asked = 0, got = 0;
        int32_t cp = 0, cnz = 0;
        uint64_t csum = 0, csmp = 0;
        while (asked < kCapSlots && asked < total) {
            const uint32_t slot = asked % kCapSlots;
            if (!sendGpr(b, ar_read(b, sizeof b, kPort, tok + asked, gAudio.dspAddr + kCapOffset + (uint64_t)slot * kSlotStride, gAudio.handle, kCapBytes))) break;
            asked++;
        }
        while (got < total) {
            ArAnswer a;
            if (!nextAnswer(a, 1000u)) { houji_mic_capture[0] = -12; break; }
            if (a.opcode == AR_OP_READ_DONE) {
                houji_mic_capture[1] = (int32_t)a.status;
                if (got >= drainN) {
                    const uint64_t rel = a.address >= (gAudio.dspAddr + kCapOffset) ? (a.address - (gAudio.dspAddr + kCapOffset)) : 0;
                    const uint32_t slot = (uint32_t)(rel / kSlotStride) % kCapSlots;
                    const int16_t *p = reinterpret_cast<const int16_t *>(gAudio.bufferVa + kCapOffset + (uint64_t)slot * kSlotStride);
                    const uint32_t count = (a.data_bytes ? a.data_bytes : kCapBytes) / 2u;
                    for (uint32_t i = 0; i < count && i < kPeriodFrames; ++i) {
                        const int32_t v = p[i] < 0 ? -p[i] : p[i];
                        csum += (uint32_t)v; csmp++;
                        if (v > cp) cp = v;
                        if (v) cnz++;
                    }
                }
                got++;
                houji_mic_capture[4] += (int32_t)a.data_bytes;
                if (asked < total) {
                    const uint32_t slot = asked % kCapSlots;
                    if (sendGpr(b, ar_read(b, sizeof b, kPort, tok + asked, gAudio.dspAddr + kCapOffset + (uint64_t)slot * kSlotStride, gAudio.handle, kCapBytes)))
                        asked++;
                }
            }
        }
        tok += total + 16u;
        if (ci == 0u) back = got;
        else IOLog("HOUJI-MIC: probe smic=%u pk=%d nz=%d\n", c, cp, cnz);
        if (cp > bestPeak) { bestPeak = cp; bestNz = cnz; bestSum = csum; bestSmp = csmp; bestSmic = c; }
        if (bestPeak >= 15 || got < total) break;
    }
    gAudio.micSmic = bestSmic;
    wr32(tx, 0x100u, (rd32(tx, 0x100u) & ~0xfu) | (gAudio.micSmic & 0xfu));
    peak = bestPeak > 0 ? bestPeak : 0; nonzero = bestNz; sum = bestSum; samples = bestSmp;
    houji_mic_capture[3] = (int32_t)back;
    houji_mic_capture[5] = peak;
    houji_mic_capture[6] = samples ? (int32_t)(sum / samples) : 0;
    houji_mic_capture[7] = nonzero;
    micGraphsCmd(AR_OP_GRAPH_STOP);
    houji_mic_stats[15] = (int32_t)(nowMs() - t0);
    if (back >= 40u) {
        houji_mic_capture[0] = 7;
        houji_mic_stats[0] = 9;
        gAudio.micReady = true;
    }
    IOLog("HOUJI-MIC: bringup done in %d ms ready=%d smic=%u back=%u bytes=%d peak=%d mean=%d nz=%d st=%d\n",
          houji_mic_stats[15], gAudio.micReady, gAudio.micSmic, back,
          houji_mic_capture[4], peak, houji_mic_capture[6], nonzero, houji_mic_capture[1]);
    return gAudio.micReady;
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
    } else if (a.opcode == AR_OP_READ_DONE) {
        houji_mic_capture[1] = (int32_t)a.status;
        if (gAudio.capInFlight) gAudio.capInFlight--;
        gAudio.capDone++;
        houji_mic_capture[3] = (int32_t)gAudio.capDone;
        if (gAudio.micRunning && gAudio.in && a.address >= gAudio.dspAddr + kCapOffset) {
            const uint64_t rel = a.address >= (gAudio.dspAddr + kCapOffset) ? (a.address - (gAudio.dspAddr + kCapOffset)) : 0;
            const uint32_t slot = (uint32_t)(rel / kSlotStride) % kCapSlots;
            const int16_t *src = reinterpret_cast<const int16_t *>(gAudio.bufferVa + kCapOffset + (uint64_t)slot * kSlotStride);
            const uint32_t count = (a.data_bytes ? a.data_bytes : kCapBytes) / 2u;
            const uint32_t n = count < kPeriodFrames ? count : kPeriodFrames;
            int32_t pk = 0;
            uint64_t wf = gAudio.capWriteFrame;
            for (uint32_t i = 0; i < n; ++i, ++wf) {
                const int16_t s = src[i];
                gAudio.in[wf % kRingFrames] = s;
                const int32_t av = s < 0 ? -s : s;
                if (av > pk) pk = av;
            }
            if (pk > gAudio.capSessionPeak) gAudio.capSessionPeak = pk;
            if (pk > houji_mic_capture[5]) houji_mic_capture[5] = pk;
            gAudio.capWriteFrame = wf;
            __atomic_store_n(&gAudio.ctl->in_written, wf, __ATOMIC_RELEASE);
            const uint64_t sessPeriods = gAudio.capDone - gAudio.capFirst;
            gAudio.ctl->in_frames = sessPeriods * kPeriodFrames;
            if (sessPeriods == 50u || (sessPeriods > 0u && (sessPeriods % 200u) == 0u)) {
                IOLog("HOUJI-MIC: cap periods=%llu wf=%llu pk=%d sessPeak=%d\n",
                      (unsigned long long)sessPeriods, (unsigned long long)wf, pk, gAudio.capSessionPeak);
            }
            while (gAudio.capInFlight < kCapSlots && submitCap(gAudio.capAsked)) {}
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
            const uint32_t wr = __atomic_load_n(&gAudio.wantRoute, __ATOMIC_ACQUIRE);
            const uint32_t wv = __atomic_load_n(&gAudio.wantVoiceMode, __ATOMIC_ACQUIRE);
            if (wv != gAudio.activeVoiceMode) {
                gAudio.activeVoiceMode = wv;
                if (gAudio.ctl) {
                    uint32_t rf = (gAudio.activeRoute & 1u) | ((wv ? 1u : 0u) << 1);
                    __atomic_store_n(&gAudio.ctl->route_flags, rf, __ATOMIC_RELEASE);
                }
                IOLog("HOUJI-AUDIO: voice_mode -> %u\n", wv);
            }
            if (wr != gAudio.activeRoute) {
                applyRoute(wr);
            }
            const uint32_t keepMs = gAudio.activeVoiceMode ? 15000u : kKeepMs;
            static uint64_t sLastInFailMs = 0, sLastOutFailMs = 0;
            if (want & HoujiAudioInputRunning) {
                gAudio.capStopAsked = 0;
                if (!gAudio.micRunning && gAudio.micReady && nowMs() - sLastInFailMs >= 500u) {
                    startInput();
                    if (!gAudio.micRunning) sLastInFailMs = nowMs();
                }
            } else if (gAudio.micRunning && !gAudio.capStopAsked) {
                gAudio.capStopAsked = nowMs();
            } else if (gAudio.micRunning && nowMs() - gAudio.capStopAsked >= keepMs) {
                gAudio.capStopAsked = 0;
                stopInput();
            }
            if (want & HoujiAudioOutputRunning) {
                gAudio.stopAsked = 0;
                if (!gAudio.running && nowMs() - sLastOutFailMs >= 500u) {
                    startOutput();
                    if (!gAudio.running) sLastOutFailMs = nowMs();
                }
            } else if (gAudio.running && !gAudio.stopAsked) {
                gAudio.stopAsked = nowMs();
            } else if (gAudio.running && nowMs() - gAudio.stopAsked >= keepMs) {
                gAudio.stopAsked = 0;
                stopOutput();
            }
        }
        ArAnswer a;
        if (nextAnswer(a, 50u)) handle(a);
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

    (void)micBringUp();
    uint32_t readyBits = HoujiAudioOutputReady | (gAudio.micReady ? HoujiAudioInputReady : 0u);
    __atomic_store_n(&gAudio.ctl->state, gAudio.ctl->state | readyBits, __ATOMIC_RELEASE);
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
    case HoujiAudioStartInput:  if (gAudio.micReady) __atomic_or_fetch(&gAudio.want,  HoujiAudioInputRunning, __ATOMIC_ACQ_REL); break;
    case HoujiAudioStopInput:   __atomic_and_fetch(&gAudio.want, ~HoujiAudioInputRunning, __ATOMIC_ACQ_REL); break;
    default: return -1;
    }
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
    return 0;
}

extern "C" int houji_audio_set_route(uint32_t route) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return -1;
    const uint32_t r = (route == HoujiAudioRouteReceiver) ? HoujiAudioRouteReceiver : HoujiAudioRouteSpeaker;
    __atomic_store_n(&gAudio.wantRoute, r, __ATOMIC_RELEASE);
    IOLockWakeup(gAudio.lock, &gAudio.ringCount, false);
    return 0;
}

extern "C" int houji_audio_set_voice_mode(uint32_t mode) {
    if (!__atomic_load_n(&gAudio.serving, __ATOMIC_ACQUIRE)) return -1;
    __atomic_store_n(&gAudio.wantVoiceMode, mode ? 1u : 0u, __ATOMIC_RELEASE);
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
    PE_parse_boot_argn("houji-earpiece-rcv",  &gAudio.earpieceRcvHigh, sizeof(gAudio.earpieceRcvHigh));
    PE_parse_boot_argn("houji-earpiece-gain", &gAudio.earpieceGainIdx, sizeof(gAudio.earpieceGainIdx));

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
