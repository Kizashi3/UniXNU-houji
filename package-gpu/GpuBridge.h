// SPDX-License-Identifier: BSD-2-Clause-Patent
// What GpuPower.cpp (power, GMU, GX) hands to GpuCommand.cpp (the command processor), valid after the GMU cold start.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace nx769j_gpu {
void report(const char *text);                       // a status line, kept for the heartbeat
void progress(unsigned stage);                       // the stage number printed before a step that may hang
void markVerified();                                 // mode 9 is done: nx769j-quiet=1 repeats lines from here on
int gpuRead32(void *, uint32_t dword, uint32_t *value);   // GPU register window (dword offsets of a6xx.xml), ring I/O shape
int gpuWrite32(void *, uint32_t dword, uint32_t value);
uint32_t gpuRead(uint32_t dword);
void gpuWrite(uint32_t dword, uint32_t value);
uint32_t gpuReadRaw(uint32_t dword);                 // lock-free MMIO for ISR (GX guaranteed on when RBBM asserts SPI 300)
void gpuWriteRaw(uint32_t dword, uint32_t value);
void gmuWrite(uint32_t gpuDword, uint32_t value);    // a GMU register numbered from the GPU base (0x23b09 style)
int gmuReadCore(uint32_t gmuDword, uint32_t *value); // GMU core window dword (a6xx_gmu.xml offset, e.g. 0x5040)
int gmuWriteCore(uint32_t gmuDword, uint32_t value);
int gmuFenceStatus(void *, int clear, uint32_t *status); // GMU AHB fence status/clear for fenced WPTR writes
bool gpuIfpcWanted();
bool gpuIfpcArmed();
void gpuRegisterRptrShadow(const volatile uint32_t *shadow);
bool gpuArmIfpc();
bool gpuIfpcHoldAcquire();
void gpuIfpcHoldRelease();
int gpuVotePerf(unsigned level, unsigned *outPerf, unsigned *outBw, unsigned *outError);
int gpuVotePerfBw(unsigned level, bool zeroBw, unsigned *outPerf, unsigned *outBw, unsigned *outError);
volatile uint8_t *smmu();                            // the whole adreno SMMU window, mapped by stage 4
size_t smmuBytes();
uint64_t nowUs();
// Mode 9: GPU context, SQE, hw_init, ring, CP_INIT, one CP_MEM_WRITE. With zap, mode 10: the zap shader and secure mode off.
bool commandStart(bool zap);
} // namespace nx769j_gpu

class NativeAdrenoRing;
class NativeAdrenoSubmit;
struct NativeAdrenoRingClock;
namespace nx769j_gpu {
// After commandStart: the ring CP_INIT ran on and the clock its fences are waited with (GpuPublish.cpp hands them on).
NativeAdrenoRing *commandRing();
NativeAdrenoRingClock commandClock();
void openCpAperture();
void configurePreemption(NativeAdrenoSubmit *submit);
void gpuIrqStats(uint32_t *irqs, uint32_t *cpSw, uint32_t *attached);
bool gpuWaitIrq(unsigned timeoutUs);
// Mode 11: the user-client service (NativeAdrenoPublish) and the accelerator Metal and Turnip look up (IOAcceleratorES).
bool publish();
void publishReport();   // heartbeat line: connections opened and closed
void execReport();      // heartbeat line: live RBBM_STATUS, CP rptr/wptr, CP_HW_FAULT and SMMU FSR
} // namespace nx769j_gpu

extern "C" {
uint32_t houji_dvfs_flags(void);
int houji_cpu_dvfs_start(void);
int houji_cpu_dvfs_active(void);
void houji_gpu_dvfs_start(unsigned bootLevel);
void houji_dvfs_display_wait(void);
int houji_panel_is_blank(void);
}
