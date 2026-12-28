// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (SM8650) ADSP sensorspd FastRPC reverse-file listener (fastrpcglink-apps-dsp).
// Serves Xiaomi 14's own factory-calibrated /sensors/registry/* files read-only from LUN 5 "persist" ext4
// so ADSP sns_registry probes lsm6dso (accel+gyro), ak0991x (mag), and tcs3720 (ALS+prox) on SNS_CLIENT_API.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "HoujiAdsp.h"
#include "HoujiFastrpc.h"
#include "HoujiPersistExt4.h"
#include "audio/HoujiSmmuBypass.h"
void houji_ssc_requery_suids(void) __attribute__((weak));
int houji_ssc_query_next_missing(int start_idx) __attribute__((weak));
void houji_ssc_resubscribe_silent(void) __attribute__((weak));
void houji_ssc_log_status(const char *tag) __attribute__((weak));
void houji_sensors_log_status(void) __attribute__((weak));
}

extern "C" boolean_t pmap_valid_page(ppnum_t page);

namespace {

constexpr uint64_t kSmmuBase = 0x15000000ULL;
constexpr uint64_t kSmmuSize = 0x000d0000ULL;
/* DT qcom,msm_fastrpc_compute_cb11 (adsp sensorspd, pd-type=3): iommus <0x51 0x1004 0x80>, <0x51 0x1044 0x20>. */
constexpr uint16_t kSnsSids[] = { 0x1004u, 0x1084u, 0x1044u, 0x1064u };
constexpr uint64_t kSnsSidHi  = 4ULL << 32;  /* lower 5 bits of 0x1004 = 4 */

/* 40-byte SM8650 FastRPC GLINK message (verified against frpc-adsprpc.ko fastrpc_transport_send). */
struct __attribute__((packed)) FastrpcMsg {
    uint32_t pid;
    uint32_t tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
};

struct __attribute__((packed)) FastrpcRsp {
    uint64_t ctx;
    int32_t  retval;
};

struct __attribute__((packed)) FastrpcRemoteBuf {
    uint64_t pv;
    uint64_t len;
};

struct __attribute__((packed)) FastrpcInvokeBuf {
    uint32_t num;
    uint32_t pgidx;
};

struct __attribute__((packed)) FastrpcPhyPage {
    uint64_t addr;
    uint64_t size;
};

constexpr uint32_t kSc(uint32_t m, uint32_t in, uint32_t out) {
    return (m << 24) | ((in & 0xffu) << 16) | ((out & 0xffu) << 8);
}

constexpr uint32_t kArenaBytes = 256u * 1024u;  /* 256 KiB low-32-bit DMA arena */
constexpr uint32_t kMaxFiles   = 32u;
constexpr uint32_t kMaxDirs    = 8u;

struct OpenFile {
    bool used;
    bool synth;
    uint32_t ino;
    uint32_t size;
    uint32_t pos;
    const char *synthData;
};

struct OpenDir {
    bool used;
    uint32_t ino;
    uint32_t cursor;
};

struct FastrpcState {
    HoujiAdspChannel *ch = nullptr;
    IOLock *lock = nullptr;
    uint32_t up = 0;
    uint32_t started = 0;
    uint32_t rspReady = 0;
    uint64_t rspCtx = 0;
    int32_t  rspRet = 0;
    uint32_t rspLen = 0;

    IODeviceMemory *arenaMem = nullptr;
    IOMemoryMap *arenaMap = nullptr;
    uint8_t *arenaVa = nullptr;
    uint64_t arenaPa = 0;
    uint64_t arenaDsp = 0;

    uint32_t tgid = 0x1001u;
    uint32_t nextCtx = 1u;
    OpenFile files[kMaxFiles] = {};
    OpenDir  dirs[kMaxDirs] = {};
};

FastrpcState gRpc;

const char *findSub(const char *hay, const char *needle) {
    return hay ? strnstr(hay, needle, strlen(hay)) : nullptr;
}
uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

void rpcState(void *, int up) {
    __atomic_store_n(&gRpc.up, up ? 1u : 0u, __ATOMIC_RELEASE);
    if (gRpc.lock) IOLockWakeup(gRpc.lock, &gRpc.up, false);
}

void rpcReceive(void *, const uint8_t *data, uint32_t len) {
    if (!gRpc.lock) return;
    IOLockLock(gRpc.lock);
    if (len >= sizeof(FastrpcRsp)) {
        FastrpcRsp r;
        memcpy(&r, data, sizeof r);
        gRpc.rspCtx = r.ctx;
        gRpc.rspRet = r.retval;
        gRpc.rspLen = len;
        gRpc.rspReady = 1u;
        IOLockWakeup(gRpc.lock, &gRpc.rspReady, false);
    }
    IOLockUnlock(gRpc.lock);
}

bool setupDmaAndSmmu() {
    /* Map 256 KiB of unmanaged non-secure low-4G DDR (0xd7a00000, below mpss-page 0xd7bf8000 and tz 0xd8000000)
     * using the exact same WriteCombine pattern proven by HoujiAudioProbe (0xd7bf9000). */
    uint64_t pa = 0xd7a00000ULL;
    PE_parse_boot_argn("fastrpc-pa", &pa, sizeof pa);
    if ((pa & 0xfffULL) || pa + kArenaBytes > 0x100000000ULL) {
        IOLog("HOUJI FASTRPC: invalid arena pa=0x%llx\n", (unsigned long long)pa);
        return false;
    }
    for (uint64_t off = 0; off < kArenaBytes; off += 4096ULL) {
        if (pmap_valid_page(static_cast<ppnum_t>((pa + off) >> 12))) {
            IOLog("HOUJI FASTRPC: arena pa=0x%llx managed by XNU\n", (unsigned long long)(pa + off));
            return false;
        }
    }
    gRpc.arenaMem = IODeviceMemory::withRange(pa, kArenaBytes);
    gRpc.arenaMap = gRpc.arenaMem ? gRpc.arenaMem->map(kIOMapWriteCombineCache) : nullptr;
    if (!gRpc.arenaMap) {
        IOLog("HOUJI FASTRPC: failed to map 256K low DMA arena at 0x%llx\n", (unsigned long long)pa);
        return false;
    }
    gRpc.arenaPa = pa;
    gRpc.arenaVa = reinterpret_cast<uint8_t *>(gRpc.arenaMap->getVirtualAddress());
    gRpc.arenaDsp = kSnsSidHi | gRpc.arenaPa;
    memset(gRpc.arenaVa, 0, kArenaBytes);

    /* Bypass APPS SMMU bank 70 for sensorspd SIDs (reuses existing bank 70 from HoujiAudioProbe). */
    IODeviceMemory *mem = IODeviceMemory::withRange(kSmmuBase, kSmmuSize);
    IOMemoryMap *map = mem ? mem->map() : nullptr;
    if (!map) {
        if (mem) mem->release();
        IOLog("HOUJI FASTRPC: failed to map APPS SMMU\n");
        return false;
    }
    uintptr_t smmu = static_cast<uintptr_t>(map->getVirtualAddress());
    auto smmuRd = [](void *ctx, unsigned off) -> uint32_t {
        return *reinterpret_cast<volatile uint32_t *>(*static_cast<uintptr_t *>(ctx) + off);
    };
    auto smmuWr = [](void *ctx, unsigned off, uint32_t v) {
        *reinterpret_cast<volatile uint32_t *>(*static_cast<uintptr_t *>(ctx) + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    const houji_smmu_io io = { &smmu, smmuRd, smmuWr };
    for (uint16_t sid : kSnsSids) {
        houji_hw_lock();
        const houji_smmu_plan plan = houji_smmu_plan_bypass(&io, sid, gRpc.arenaPa, kArenaBytes);
        const char *err = houji_smmu_configure_bypass(&io, &plan, sid);
        houji_hw_unlock();
        if (err) {
            IOLog("HOUJI FASTRPC: SMMU bypass sid=0x%x failed: %s\n", sid, err);
            map->release(); mem->release();
            return false;
        }
    }
    map->release();
    mem->release();
    IOLog("HOUJI FASTRPC: arena pa=0x%llx dsp=0x%llx sids=0x1004/44/64/84 ok\n",
          (unsigned long long)gRpc.arenaPa, (unsigned long long)gRpc.arenaDsp);
    return true;
}

/* Synchronous FastRPC invoke using gRpc.arenaVa:
 *   [0x0000..0x0FFF]: metadata page (FastrpcInvokeBuf[] + FastrpcPhyPage[])
 *   [0x1000..0x3FFFF]: data payload buffers (64-byte aligned) */
struct BufDesc {
    void    *ptr;
    uint32_t len;
};

int fastrpcInvoke(uint32_t pid, uint32_t handle, uint32_t sc,
                  const BufDesc *inBufs, uint32_t nIn,
                  const BufDesc *outBufs, uint32_t nOut,
                  uint32_t timeoutMs)
{
    const uint32_t total = nIn + nOut;
    if (total > 16u) return -22;

    /* Exact SM8650 frpc-adsprpc.ko metadata layout (verified from get_args disassembly):
     *   [0 .. total*16)            : FastrpcRemoteBuf rpra[total]  (16B each: {pv, len})
     *   [total*16 .. total*24)     : FastrpcInvokeBuf ibufs[total] (8B each:  {num, pgidx})
     *   [total*24 .. total*40)     : FastrpcPhyPage   pages[total] (16B each: {page_addr, page_size})
     * Each data buffer is 4096-byte page aligned in [0x1000..0x3FFFF] so low 12 bits of pv == 0. */
    uint8_t *meta = gRpc.arenaVa;
    memset(meta, 0, 4096u);
    auto *rpra  = reinterpret_cast<FastrpcRemoteBuf *>(meta);
    auto *ibufs = reinterpret_cast<FastrpcInvokeBuf *>(meta + total * sizeof(FastrpcRemoteBuf));
    auto *pages = reinterpret_cast<FastrpcPhyPage *>(meta + total * (sizeof(FastrpcRemoteBuf) + sizeof(FastrpcInvokeBuf)));

    uint32_t off = 4096u;
    uint32_t outOffs[16] = {};
    for (uint32_t i = 0; i < total; ++i) {
        const BufDesc &bd = (i < nIn) ? inBufs[i] : outBufs[i - nIn];
        const uint32_t len = bd.len;
        const uint32_t pgSize = (len + 4095u) & ~4095u;
        if (len && off + pgSize > kArenaBytes) return -12;
        ibufs[i].num = len ? 1u : 0u;
        ibufs[i].pgidx = i;
        if (len) {
            if (i < nIn && bd.ptr) memcpy(gRpc.arenaVa + off, bd.ptr, len);
            else memset(gRpc.arenaVa + off, 0, len);
            rpra[i].pv   = static_cast<uint64_t>(off);
            rpra[i].len  = len;
            pages[i].addr = gRpc.arenaDsp + off;
            pages[i].size = pgSize;
            if (i >= nIn) outOffs[i - nIn] = off;
            off += pgSize;
        } else {
            rpra[i].pv = 0;
            rpra[i].len = 0;
            pages[i].addr = 0;
            pages[i].size = 0;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");

    /* Low 4 bits of msg.ctx carry fl->pd = 2 (SENSORS_PD, verified from fastrpc_init_attach_process). */
    const uint64_t ctx = ((uint64_t)(++gRpc.nextCtx) << 4) | 2ULL;
    FastrpcMsg msg = {};
    msg.pid = pid;
    msg.tid = gRpc.tgid;
    msg.ctx = ctx;
    msg.handle = handle;
    msg.sc = sc;
    msg.addr = gRpc.arenaDsp;
    msg.size = 4096u;

    IOLockLock(gRpc.lock);
    gRpc.rspReady = 0;
    IOLockUnlock(gRpc.lock);

    if (houji_adsp_send(gRpc.ch, &msg, sizeof msg) != 0) return -5;

    uint64_t deadline = 0;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    IOLockLock(gRpc.lock);
    while (!gRpc.rspReady) {
        if (IOLockSleepDeadline(gRpc.lock, &gRpc.rspReady, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            if (!gRpc.rspReady) { IOLockUnlock(gRpc.lock); return -60; }
            break;
        }
    }
    const int32_t ret = gRpc.rspRet;
    gRpc.rspReady = 0;
    IOLockUnlock(gRpc.lock);

    __asm__ volatile("dsb sy" ::: "memory");
    if (ret == 0) {
        for (uint32_t i = 0; i < nOut; ++i) {
            if (outBufs[i].len && outBufs[i].ptr) {
                memcpy(outBufs[i].ptr, gRpc.arenaVa + outOffs[i], outBufs[i].len);
            }
        }
    }
    return ret;
}

/* Synthetic config/socinfo files that sns_registry may probe alongside /mnt/vendor/persist/sensors/registry. */
static const char kSnsRegConfig[] =
    "version=14\n"
    "file=hw_platform=/sys/devices/soc0/hw_platform\n"
    "file=platform_subtype=/sys/devices/soc0/platform_subtype\n"
    "file=platform_subtype_id=/sys/devices/soc0/platform_subtype_id\n"
    "file=platform_version=/sys/devices/soc0/platform_version\n"
    "file=soc_id=/sys/devices/soc0/soc_id\n"
    "file=input=json.lst\n"
    "file=revision=/sys/devices/soc0/revision\n"
    "file=output=/mnt/vendor/persist/sensors/registry/registry\n"
    "property=persist.vendor.sensors.enable.property=/mnt/vendor/persist/sensors/registry/file1\n"
    "property=persist.vendor.sensors.enable.property1=/mnt/vendor/persist/sensors/registry/file2\n";

static bool gAfterJsonLst = false;

const char *matchSynthFile(const char *path) {
    if (!path) return nullptr;
    if (strcmp(path, "/vendor/etc/sensors/sns_reg_config") == 0) return kSnsRegConfig;
    if (findSub(path, "/json.lst")) { gAfterJsonLst = true; return "lsm6dso_0.json\n"; }
    if (findSub(path, "/sensors/config/") && findSub(path, ".json")) return "{}";
    if (findSub(path, "/sys/devices/soc0/hw_platform")) return "MTP\n";
    if (findSub(path, "/sys/devices/soc0/platform_subtype_id")) return "0\n";
    if (findSub(path, "/sys/devices/soc0/platform_subtype")) return "Unknown\n";
    if (findSub(path, "/sys/devices/soc0/platform_version")) return "65536\n";
    if (findSub(path, "/sys/devices/soc0/soc_id")) return "557\n";
    if (findSub(path, "/sys/devices/soc0/revision")) return "2.0\n";
    return nullptr;
}

/* Normalize DSP requested path into LUN 5 persist-relative path ("/sensors/..."). */
const char *toPersistPath(const char *in, char *buf, size_t cap) {
    if (!in || !in[0]) return nullptr;
    const size_t ilen = strlen(in);
    if (ilen >= 3u && strcmp(in + ilen - 3u, ".so") == 0) return nullptr;
    const char *p = findSub(in, "/persist/");
    if (p) {
        p += 8; /* points to "/..." */
    } else if (strncmp(in, "sensors/", 8) == 0) {
        snprintf(buf, cap, "/%s", in);
        return buf;
    } else if (strncmp(in, "/sensors/", 9) == 0) {
        p = in;
    } else {
        /* Try directly under /sensors/registry/registry/<name> or /sensors/registry/<name> */
        snprintf(buf, cap, "/sensors/registry/registry/%s", in);
        HoujiExt4Stat st;
        if (houji_persist_ext4_stat(buf, &st) == 0) return buf;
        snprintf(buf, cap, "/sensors/registry/%s", in);
        if (houji_persist_ext4_stat(buf, &st) == 0) return buf;
        return nullptr;
    }
    snprintf(buf, cap, "%s", p);
    return buf;
}

int openPersistFile(const char *rawPath, uint32_t *fdOut) {
    const char *synth = matchSynthFile(rawPath);
    if (synth) {
        for (uint32_t i = 0; i < kMaxFiles; ++i) {
            if (!gRpc.files[i].used) {
                gRpc.files[i] = { true, true, 0, (uint32_t)strlen(synth), 0, synth };
                *fdOut = i + 1u;
                return 0;
            }
        }
        return -1;
    }
    char norm[256];
    const char *pp = toPersistPath(rawPath, norm, sizeof norm);
    if (!pp) return -1;
    HoujiExt4Stat st = {};
    if (houji_persist_ext4_stat(pp, &st) != 0 || (st.mode & 0xf000u) == 0x4000u) return -1;
    for (uint32_t i = 0; i < kMaxFiles; ++i) {
        if (!gRpc.files[i].used) {
            gRpc.files[i] = { true, false, st.ino, st.size, 0, nullptr };
            *fdOut = i + 1u;
            return 0;
        }
    }
    return -1;
}

/* Pack / unpack adsp_listener next2 serialized buffer arrays (verified from libadsprpc.so @ 0x4f7ec):
 * Input array (inRaw):
 *   For each of nIn inputs:  [uint32_t len]; if len > 0: align pos to 8B, [uint8_t data[len]] (no trailing pad)
 *   For each of nOut outputs: [uint32_t reqLen] (4B each, no data)
 * Output array (outRaw):
 *   For each of nOut outputs: [uint32_t len]; if len > 0: align pos to 8B, [uint8_t data[len]] (no trailing pad) */
struct Slice { const uint8_t *p; uint32_t len; };

uint32_t unpackNext2(const uint8_t *buf, uint32_t bufLen,
                     uint32_t nIn, Slice *inOut, uint32_t maxIn,
                     uint32_t nOut, uint32_t *outReqLens, uint32_t maxOut)
{
    uint32_t pos = 0, got = 0;
    for (uint32_t i = 0; i < nIn && i < maxIn; ++i) {
        if (pos + 4u > bufLen) break;
        const uint32_t l = rd32(buf + pos);
        pos += 4u;
        if (l > 0u) {
            pos = (pos + 7u) & ~7u;
            if (l > bufLen - pos) break;
            inOut[i] = { buf + pos, l };
            pos += l;
        } else {
            inOut[i] = { nullptr, 0u };
        }
        got++;
    }
    for (uint32_t j = 0; j < nOut && j < maxOut; ++j) {
        if (pos + 4u <= bufLen) {
            outReqLens[j] = rd32(buf + pos);
            pos += 4u;
        } else {
            outReqLens[j] = 0u;
        }
    }
    return got;
}

uint32_t packSlice(uint8_t *dst, uint32_t cap, uint32_t pos, const void *data, uint32_t len) {
    if (pos + 4u > cap) return pos;
    wr32(dst + pos, len);
    pos += 4u;
    if (len > 0u) {
        const uint32_t aligned = (pos + 7u) & ~7u;
        if (aligned + len > cap) return pos;
        if (aligned > pos) memset(dst + pos, 0, aligned - pos);
        pos = aligned;
        if (data) memcpy(dst + pos, data, len);
        else memset(dst + pos, 0, len);
        pos += len;
    }
    return pos;
}

uint32_t packPaddedSlice(uint8_t *dst, uint32_t cap, uint32_t pos,
                         const void *data, uint32_t dataLen, uint32_t targetLen)
{
    const uint32_t len = targetLen ? targetLen : dataLen;
    if (pos + 4u > cap) return pos;
    wr32(dst + pos, len);
    pos += 4u;
    if (len > 0u) {
        const uint32_t aligned = (pos + 7u) & ~7u;
        if (aligned + len > cap) return pos;
        if (aligned > pos) memset(dst + pos, 0, aligned - pos);
        pos = aligned;
        const uint32_t cp = dataLen < len ? dataLen : len;
        if (cp && data) memcpy(dst + pos, data, cp);
        if (len > cp) memset(dst + pos + cp, 0, len - cp);
        pos += len;
    }
    return pos;
}

__attribute__((noinline)) void copySliceStr(const Slice &s, char *dst, size_t cap) {
    uint32_t n = (s.p && s.len < cap - 1u) ? s.len : (s.p ? (uint32_t)(cap - 1u) : 0u);
    if (n) memcpy(dst, s.p, n);
    dst[n] = 0;
}

__attribute__((noinline)) OpenFile *getOpenFd(const Slice &s, uint32_t minLen) {
    if (s.len < minLen || !s.p) return nullptr;
    uint32_t fd = rd32(s.p);
    if (fd < 1u || fd > kMaxFiles || !gRpc.files[fd - 1u].used) return nullptr;
    return &gRpc.files[fd - 1u];
}

/* Handle one reverse-RPC call from ADSP sensorspd (apps_remotectl handle=0, apps_std handle=0x100). */
int32_t dispatchReverseRpc(uint32_t handle, uint32_t sc,
                           const uint8_t *inRaw, uint32_t inRawLen,
                           uint8_t *outRaw, uint32_t outCap, uint32_t *outLen)
{
    *outLen = 0;
    const uint32_t method = (sc >> 24) & 0xffu;
    const uint32_t nIn    = (sc >> 16) & 0xffu;
    const uint32_t nOut   = (sc >> 8)  & 0xffu;
    Slice in[16] = {};
    uint32_t outReq[16] = {};
    const uint32_t got = unpackNext2(inRaw, inRawLen, nIn, in, 16, nOut, outReq, 16);

    static uint32_t logCnt = 0;
    logCnt++;

    /* handle 0 = apps_remotectl */
    if (handle == 0u) {
        if (method == 0u && got >= 2u) { /* apps_remotectl_open(name, &handle, &dlerr, &dlret) */
            char uri[128];
            uint32_t ulen = in[1].len < sizeof(uri) - 1u ? in[1].len : sizeof(uri) - 1u;
            memcpy(uri, in[1].p, ulen); uri[ulen] = 0;
            uint32_t outScalars[2] = { 0, 0 };
            if (findSub(uri, "apps_std")) {
                outScalars[0] = 0x100u; /* apps_std handle */
                outScalars[1] = 0u;
                uint32_t pos = packPaddedSlice(outRaw, outCap, 0, outScalars, sizeof outScalars, outReq[0]);
                if (nOut >= 2u) pos = packPaddedSlice(outRaw, outCap, pos, "", 1u, outReq[1]);
                *outLen = pos;
                return 0;
            }
            return -1;
        }
        if (method == 1u) { /* apps_remotectl_close(h, &dlerr, dlerrstr) */
            uint32_t dlerr = 0u;
            uint32_t pos = packPaddedSlice(outRaw, outCap, 0, &dlerr, 4u, outReq[0]);
            if (nOut >= 2u) pos = packPaddedSlice(outRaw, outCap, pos, "", 1u, outReq[1]);
            *outLen = pos;
            return 0;
        }
        return -1;
    }

    /* handle 0x100 = apps_std (exact SM8650 method IDs verified from libadsprpc.so @ 0x5028c):
     *   0=fopen, 1=freopen, 2=fflush, 3=fclose, 4=fread, 5=fwrite, 6=fgetpos, 7=fsetpos,
     *   8=ftell, 9=fseek, 10=flen, 11=rewind, 12=feof, 13=ferror, 14=clearerr, 15=fprint_log,
     *   16=getenv, 17=setenv, 18=unsetenv, 19=fopen_with_env, 20=fgets, 21=get_search_paths,
     *   22=fileExists, 23=fsync, 24=fremove, 25=ftrunc, 26=opendir, 27=closedir, 28=readdir,
     *   29=mkdir, 30=rmdir, 31=stat */
    if (handle == 0x100u) {
        switch (method) {
        case 0u:
        case 19u: { /* fopen(name, mode) / fopen_with_env(env, delim, name, mode) */
            const uint32_t idx = (method == 19u) ? 3u : 1u;
            if (got <= idx) return -1;
            char name[256];
            copySliceStr(in[idx], name, sizeof name);
            uint32_t fd = 0;
            if (openPersistFile(name, &fd) != 0) return 0x20u;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &fd, 4u, outReq[0]);
            return 0;
        }
        case 3u: {
            if (got >= 1u) { if (OpenFile *f = getOpenFd(in[0], 4u)) f->used = false; }
            return 0;
        }
        case 4u: { /* apps_std_fread(sin, buf, len, &readlen, &eof) */
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 8u) : nullptr;
            if (!fp) return -1;
            uint32_t want = rd32(in[0].p + 4u);
            OpenFile &f = *fp;
            if (want > 49152u) want = 49152u;
            uint8_t *tmp = want ? static_cast<uint8_t *>(IOMallocData(want)) : nullptr;
            if (want && !tmp) return -1;
            uint32_t gotBytes = 0;
            if (f.pos < f.size && want) {
                if (f.synth) {
                    gotBytes = f.size - f.pos;
                    if (gotBytes > want) gotBytes = want;
                    memcpy(tmp, f.synthData + f.pos, gotBytes);
                } else {
                    if (houji_persist_ext4_read(f.ino, f.pos, tmp, want, &gotBytes) != 0) {
                        if (tmp) IOFreeData(tmp, want);
                        return -1;
                    }
                }
                f.pos += gotBytes;
            }
            uint32_t eof = (f.pos >= f.size) ? 1u : 0u;
            uint32_t hdr[2] = { gotBytes, eof };
            uint32_t pos = packPaddedSlice(outRaw, outCap, 0, hdr, sizeof hdr, outReq[0]);
            pos = packPaddedSlice(outRaw, outCap, pos, tmp, gotBytes, outReq[1]);
            if (tmp) IOFreeData(tmp, want);
            *outLen = pos;
            return 0;
        }
        case 20u: { /* apps_std_fgets(sin, buf, len, &eof) */
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 8u) : nullptr;
            if (!fp) return -1;
            uint32_t want = rd32(in[0].p + 4u);
            OpenFile &f = *fp;
            char line[512] = {};
            if (want > sizeof(line) - 1u) want = sizeof(line) - 1u;
            uint32_t gotBytes = 0;
            if (f.pos < f.size && want > 1u) {
                uint32_t maxRd = want - 1u;
                if (f.synth) {
                    uint32_t rem = f.size - f.pos;
                    if (maxRd > rem) maxRd = rem;
                    for (uint32_t k = 0; k < maxRd; ++k) {
                        line[gotBytes++] = f.synthData[f.pos + k];
                        if (line[gotBytes - 1u] == '\n') break;
                    }
                } else {
                    uint32_t r = 0;
                    if (houji_persist_ext4_read(f.ino, f.pos, line, maxRd, &r) != 0) return -1;
                    for (uint32_t k = 0; k < r; ++k) {
                        gotBytes++;
                        if (line[k] == '\n') break;
                    }
                }
                f.pos += gotBytes;
            }
            line[gotBytes] = 0;
            uint32_t eof = (gotBytes == 0 && f.pos >= f.size) ? 1u : 0u;
            uint32_t pos = packPaddedSlice(outRaw, outCap, 0, &eof, 4u, outReq[0]);
            pos = packPaddedSlice(outRaw, outCap, pos, line, gotBytes + 1u, outReq[1]);
            *outLen = pos;
            return 0;
        }
        case 8u: {
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 4u) : nullptr;
            if (!fp) return -1;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &fp->pos, 4u, outReq[0]);
            return 0;
        }
        case 9u: {
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 12u) : nullptr;
            if (!fp) return -1;
            int32_t off = (int32_t)rd32(in[0].p + 4u);
            uint32_t wh = rd32(in[0].p + 8u);
            OpenFile &f = *fp;
            int64_t np = (wh == 0u) ? off : (wh == 1u ? (int64_t)f.pos + off : (int64_t)f.size + off);
            if (np < 0) np = 0;
            if (np > (int64_t)f.size) np = f.size;
            f.pos = (uint32_t)np;
            return 0;
        }
        case 10u: {
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 4u) : nullptr;
            if (!fp) return -1;
            uint64_t sz = fp->size;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &sz, 8u, outReq[0]);
            return 0;
        }
        case 11u: {
            if (got >= 1u) { if (OpenFile *fp = getOpenFd(in[0], 4u)) fp->pos = 0; }
            return 0;
        }
        case 12u: {
            OpenFile *fp = (got >= 1u) ? getOpenFd(in[0], 4u) : nullptr;
            uint32_t eof = (!fp || fp->pos >= fp->size) ? 1u : 0u;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &eof, 4u, outReq[0]);
            return 0;
        }
        case 13u: { /* apps_std_ferror */
            uint32_t err = 0u;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &err, 4u, outReq[0]);
            return 0;
        }
        case 16u: { /* apps_std_getenv(name, &val, &valLenReq) */
            const char *val = "/mnt/vendor/persist/sensors/registry/registry;/mnt/vendor/persist/sensors/registry";
            uint32_t vlen = (uint32_t)strlen(val) + 1u;
            uint32_t pos = packPaddedSlice(outRaw, outCap, 0, &vlen, 4u, outReq[0]);
            pos = packPaddedSlice(outRaw, outCap, pos, val, vlen, outReq[1]);
            *outLen = pos;
            return 0;
        }
        case 22u: { /* apps_std_fileExists(path, &exists) */
            uint8_t exists = 0;
            if (got >= 2u) {
                char name[256] = {};
                uint32_t nlen = in[1].len < sizeof(name) - 1u ? in[1].len : sizeof(name) - 1u;
                if (nlen && in[1].p) memcpy(name, in[1].p, nlen);
                char norm[256];
                HoujiExt4Stat st;
                if (matchSynthFile(name) || (toPersistPath(name, norm, sizeof norm) && houji_persist_ext4_stat(norm, &st) == 0))
                    exists = 1;
            }
            *outLen = packPaddedSlice(outRaw, outCap, 0, &exists, 1u, outReq[0]);
            return 0;
        }
        case 26u: { /* apps_std_opendir(name, &dir) */
            if (got < 2u) return -1;
            char name[256] = {};
            uint32_t nlen = in[1].len < sizeof(name) - 1u ? in[1].len : sizeof(name) - 1u;
            if (nlen && in[1].p) memcpy(name, in[1].p, nlen);
            char norm[256];
            const char *pp = toPersistPath(name, norm, sizeof norm);
            HoujiExt4Stat st = {};
            if (!pp || houji_persist_ext4_stat(pp, &st) != 0 || (st.mode & 0xf000u) != 0x4000u) {
                return 0x20u;
            }
            for (uint32_t i = 0; i < kMaxDirs; ++i) {
                if (!gRpc.dirs[i].used) {
                    gRpc.dirs[i] = { true, st.ino, 0 };
                    uint64_t dh = (uint64_t)(i + 1u);
                    *outLen = packPaddedSlice(outRaw, outCap, 0, &dh, 8u, outReq[0]);
                    return 0;
                }
            }
            return -1;
        }
        case 27u: { /* apps_std_closedir(dir) */
            if (got >= 1u && in[0].len >= 8u) {
                uint32_t dh = rd32(in[0].p);
                if (dh >= 1u && dh <= kMaxDirs) gRpc.dirs[dh - 1u].used = false;
            }
            return 0;
        }
        case 28u: { /* apps_std_readdir(dir, &dirent, &eof) */
            if (got < 1u || in[0].len < 8u) return -1;
            uint32_t dh = rd32(in[0].p);
            if (dh < 1u || dh > kMaxDirs || !gRpc.dirs[dh - 1u].used) return -1;
            OpenDir &d = gRpc.dirs[dh - 1u];
            struct __attribute__((packed)) {
                int32_t ino;
                char name[256];
            } ent = {};
            uint32_t childIno = 0;
            int rc = houji_persist_ext4_readdir(d.ino, &d.cursor, ent.name, 255u, &childIno);
            uint32_t eof = (rc == 1) ? 0u : 1u;
            ent.ino = (int32_t)childIno;
            uint8_t ob[264] = {};
            memcpy(ob, &ent, 260u);
            wr32(ob + 260u, eof);
            *outLen = packPaddedSlice(outRaw, outCap, 0, ob, 264u, outReq[0]);
            return 0;
        }
        case 31u: { /* apps_std_stat(path, &st) */
            if (got < 2u) return -1;
            char name[256] = {};
            uint32_t nlen = in[1].len < sizeof(name) - 1u ? in[1].len : sizeof(name) - 1u;
            if (nlen && in[1].p) memcpy(name, in[1].p, nlen);
            char norm[256];
            HoujiExt4Stat st = {};
            const char *synth = matchSynthFile(name);
            int found = 0;
            if (synth) {
                st.ino = 1; st.mode = 0100644; st.size = (uint32_t)strlen(synth);
                found = 1;
            } else {
                const char *pp = toPersistPath(name, norm, sizeof norm);
                if (pp && houji_persist_ext4_stat(pp, &st) == 0) found = 1;
            }
            if (findSub(name, "json.lst") && houji_ssc_requery_suids) {
                static uint32_t requeried = 0;
                if (!__atomic_exchange_n(&requeried, 1u, __ATOMIC_ACQ_REL)) {
                    IOLog("HOUJI FASTRPC: registry load reached json.lst -> scheduling SSC SUID requery (+2s)\n");
                    thread_t th = nullptr;
                    auto delayed = [](void *, wait_result_t) {
                        auto querySpaced = []() {
                            if (!houji_ssc_query_next_missing) {
                                if (houji_ssc_requery_suids) houji_ssc_requery_suids();
                                return;
                            }
                            int next = 0;
                            while (next < 10) {
                                int hit = houji_ssc_query_next_missing(next);
                                if (hit < 0) break;
                                IOSleep(80);
                                next = hit + 1;
                            }
                        };
                        IOSleep(2000);
                        querySpaced();
                        IOSleep(5000);
                        querySpaced();
                        thread_terminate(current_thread());
                    };
                    if (kernel_thread_start(delayed, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
                }
            }
            if (!found) return 0x20u; /* AEE_ENOSUCHFILE */
            struct __attribute__((packed)) {
                uint64_t tsz;
                uint64_t dev;
                uint64_t ino;
                uint32_t mode;
                uint32_t nlink;
                uint64_t rdev;
                uint64_t size;
                uint64_t atim_sec, atim_nsec;
                uint64_t mtim_sec, mtim_nsec;
                uint64_t ctim_sec, ctim_nsec;
            } sb = {};
            sb.ino = st.ino ? st.ino : 1u;
            sb.mode = st.mode ? st.mode : 0100644u;
            sb.nlink = 1u;
            sb.size = st.size;
            sb.atim_sec = sb.mtim_sec = sb.ctim_sec = 1230768000ULL;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &sb, sizeof sb, outReq[0]);
            return 0;
        }
        case 5u: { /* apps_std_fwrite -> report all bytes written (read-only persist) */
            uint32_t written = (got >= 2u) ? in[1].len : 0u;
            *outLen = packPaddedSlice(outRaw, outCap, 0, &written, 4u, outReq[0]);
            return 0;
        }
        case 2u: case 14u: case 15u: case 17u: case 18u: case 23u: case 29u: /* fflush, clearerr, fprint_log, setenv, unsetenv, fsync, mkdir */
            return 0;
        default:
            return 0x27u; /* AEE_EUNSUPPORTED */
        }
    }
    return -1;
}

void fastrpcWorker(void *, wait_result_t) {
    /* Let HoujiAudioProbe finish APPS SMMU bank 70 setup + speaker/mic bringup first (zero SMMU race). */
    IOSleep(2000);
    /* Wait for fastrpcglink-apps-dsp channel to come UP. */
    while (!__atomic_load_n(&gRpc.up, __ATOMIC_ACQUIRE)) IOSleep(50);
    IOLog("HOUJI FASTRPC: fastrpcglink-apps-dsp UP\n");

    /* Wait slightly for UFS LUN 5 persist to be ready, then init ext4 + DMA/SMMU. */
    for (int t = 0; t < 40 && !houji_persist_ext4_init(); ++t) IOSleep(100);
    if (!setupDmaAndSmmu()) return;

    /* Step 1: INIT_ATTACH_SNS (fl->pd=2 in msg.ctx) on handle=1, sc=kSc(0, 1, 0), in[0]={tgid, 4}.
     * Verified directly against SM8650 frpc-adsprpc.ko fastrpc_init_attach_process. */
    uint32_t tgidArg = gRpc.tgid;
    BufDesc inAttach[1] = { { &tgidArg, sizeof tgidArg } };
    int rc = fastrpcInvoke(0u, 1u, kSc(0u, 1u, 0u), inAttach, 1u, nullptr, 0u, 5000u);
    IOLog("HOUJI FASTRPC: INIT_ATTACH_SNS tgid=0x%x rc=%d (0x%x)\n", gRpc.tgid, rc, (uint32_t)rc);
    if (rc != 0) return;

    /* Step 2: adsp_listener_init2 on static listener handle=3 (method=3, 0 in, 0 out). */
    const uint32_t lstHandle = 3u;
    rc = fastrpcInvoke(gRpc.tgid, lstHandle, kSc(3u, 0u, 0u), nullptr, 0u, nullptr, 0u, 3000u);
    IOLog("HOUJI FASTRPC: adsp_listener_init2 rc=%d\n", rc);
    if (rc != 0) {
        rc = fastrpcInvoke(gRpc.tgid, lstHandle, kSc(2u, 0u, 0u), nullptr, 0u, nullptr, 0u, 3000u);
        IOLog("HOUJI FASTRPC: adsp_listener_init(legacy) rc=%d\n", rc);
        if (rc != 0) return;
    }

    /* Step 3: remotectl_open("adsp_default_listener") via handle=0, sc=kSc(0, 2, 2)
     * (in[0]={nameLen, dlerrCap}, in[1]=name, out[0]={handle, dlerr}, out[1]=dlerrstr). */
    const char defUri[] = "adsp_default_listener";
    char dlerrStr[256] = {};
    uint32_t openInScalars[2] = { (uint32_t)sizeof(defUri), (uint32_t)sizeof(dlerrStr) };
    uint32_t openOutScalars[2] = { 0u, 0u };
    BufDesc inOpen[2]  = { { openInScalars, sizeof openInScalars }, { const_cast<char *>(defUri), (uint32_t)sizeof(defUri) } };
    BufDesc outOpen[2] = { { openOutScalars, sizeof openOutScalars }, { dlerrStr, (uint32_t)sizeof(dlerrStr) } };
    rc = fastrpcInvoke(gRpc.tgid, 0u, kSc(0u, 2u, 2u), inOpen, 2u, outOpen, 2u, 3000u);
    const uint32_t defHandle = openOutScalars[0];
    IOLog("HOUJI FASTRPC: open('adsp_default_listener') rc=%d (0x%x) handle=0x%x dlerr=%d '%s'\n",
          rc, (uint32_t)rc, defHandle, (int32_t)openOutScalars[1], dlerrStr);

    /* Step 4: adsp_default_listener_register() on defHandle, sc=0 (verified from libssc_default_listener.so). */
    if (rc == 0 && defHandle != 0u) {
        int rrc = fastrpcInvoke(gRpc.tgid, defHandle, kSc(0u, 0u, 0u), nullptr, 0u, nullptr, 0u, 3000u);
        IOLog("HOUJI FASTRPC: adsp_default_listener_register(0x%x) rc=%d (0x%x)\n", defHandle, rrc, (uint32_t)rrc);
    }

    /* Step 4: Reverse-RPC listener loop (adsp_listener_next2, method=4, 2 in, 2 out). */
    constexpr uint32_t kRpcBufCap = 65536u;
    uint8_t *inBufsRaw  = static_cast<uint8_t *>(IOMallocData(kRpcBufCap));
    uint8_t *outBufsRaw = static_cast<uint8_t *>(IOMallocData(kRpcBufCap));
    if (!inBufsRaw || !outBufsRaw) return;
    uint32_t prevCtx = 0;
    int32_t  prevRet = 0;
    uint32_t prevOutLen = 0;
    uint32_t revCount = 0;
    for (;;) {
        uint32_t nextInScalars[4] = { prevCtx, (uint32_t)prevRet, prevOutLen, (uint32_t)kRpcBufCap };
        uint32_t nextOutScalars[4] = {};
        BufDesc nIn[2]  = { { nextInScalars, sizeof nextInScalars }, { outBufsRaw, prevOutLen } };
        BufDesc nOut[2] = { { nextOutScalars, sizeof nextOutScalars }, { inBufsRaw, (uint32_t)kRpcBufCap } };
        rc = fastrpcInvoke(gRpc.tgid, lstHandle, kSc(4u, 2u, 2u), nIn, 2u, nOut, 2u, 60000u);
        if (rc == -60) {
            /* Idle timeout: re-issue wait with ctx=0 so we don't spin CPU. */
            prevCtx = 0; prevRet = 0; prevOutLen = 0;
            continue;
        }
        if (rc == -5) {
            IOLog("HOUJI FASTRPC: transport down (rc=-5), stopping listener\n");
            break;
        }
        if (rc != 0) {
            if (rc != -2147482112) IOLog("HOUJI FASTRPC: next2 ended rc=%d\n", rc);
            IOSleep(1000);
            prevCtx = 0; prevRet = 0; prevOutLen = 0;
            continue;
        }
        const uint32_t ctx    = nextOutScalars[0];
        const uint32_t handle = nextOutScalars[1];
        const uint32_t sc     = nextOutScalars[2];
        const uint32_t inReq  = nextOutScalars[3];
        const uint32_t avail  = inReq <= kRpcBufCap ? inReq : (uint32_t)kRpcBufCap;
        prevCtx = ctx;
        prevOutLen = 0;
        prevRet = dispatchReverseRpc(handle, sc, inBufsRaw, avail, outBufsRaw, kRpcBufCap, &prevOutLen);
        if ((++revCount % 500u) == 0u) {
            IOLog("HOUJI FASTRPC: served %u reverse-RPC calls\n", revCount);
        }
    }
}

} // namespace

static void houji_ssc_watchdog_thread(void *, wait_result_t) {
    for (int tick = 1; tick <= 30; ++tick) {
        IOSleep(2000);
        if (houji_ssc_query_next_missing) {
            int next = 0;
            while (next < 10) {
                int hit = houji_ssc_query_next_missing(next);
                if (hit < 0) break;
                IOSleep(100);
                next = hit + 1;
            }
        }
        if (tick == 10 || tick == 16 || tick == 24) {
            if (houji_ssc_resubscribe_silent) houji_ssc_resubscribe_silent();
        }
        if (tick == 8 || tick == 18 || tick == 28) {
            if (houji_ssc_log_status) houji_ssc_log_status(tick == 8 ? "t16s" : (tick == 18 ? "t36s" : "t56s"));
            if (houji_sensors_log_status) houji_sensors_log_status();
        }
    }
    thread_terminate(current_thread());
}

extern "C" void houji_fastrpc_start(void) {
    {
        static uint32_t wdStarted = 0;
        if (!__atomic_exchange_n(&wdStarted, 1u, __ATOMIC_ACQ_REL)) {
            thread_t wd = nullptr;
            if (kernel_thread_start(houji_ssc_watchdog_thread, nullptr, &wd) == KERN_SUCCESS) thread_deallocate(wd);
        }
    }
    uint32_t en = 1u;
    PE_parse_boot_argn("houji-fastrpc", &en, sizeof en);
    if (!en) return;
    if (__atomic_exchange_n(&gRpc.started, 1u, __ATOMIC_ACQ_REL)) return;
    gRpc.lock = IOLockAlloc();
    static const HoujiAdspClient client = { rpcState, rpcReceive };
    gRpc.ch = houji_adsp_channel("fastrpcglink-apps-dsp", 256u, 8u, 0, &client, nullptr);
    IOLog("HOUJI FASTRPC: registered fastrpcglink-apps-dsp ch=%p\n", gRpc.ch);
}

extern "C" void houji_fastrpc_launch(void) {
    static uint32_t launched = 0;
    if (!gRpc.ch || !gRpc.lock) return;
    if (__atomic_exchange_n(&launched, 1u, __ATOMIC_ACQ_REL)) return;
    thread_t th = nullptr;
    if (kernel_thread_start(fastrpcWorker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
}
