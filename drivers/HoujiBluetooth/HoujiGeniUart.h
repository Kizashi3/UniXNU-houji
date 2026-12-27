/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8650 (pineapple) GCC_QUPV3_WRAP2_S6 clock and GENI UART rate helper for Xiaomi 14 (houji). */
#ifndef HOUJI_GENI_UART_H
#define HOUJI_GENI_UART_H

#include <stdint.h>
#include <stdbool.h>
#include <IOKit/IOMemoryDescriptor.h>

struct qbt_geni;

struct HoujiMmioRegion {
    IOMemoryDescriptor *mem;
    IOMemoryMap *map;
    uintptr_t va;
};

struct HoujiGeniClockState {
    HoujiMmioRegion gccLow;   /* 0x00100000 (GPLL0 mode/lock) */
    HoujiMmioRegion gcc1e;    /* 0x0011e000 (S6 CBCR 0x1e754, RCG 0x1e760) */
    HoujiMmioRegion gcc23;    /* 0x00123000 (Wrap2 AHB/core CBCRs) */
    HoujiMmioRegion gccVote;  /* 0x00152000 (GPLL0 vote 0x52020, Wrap2 vote 0x52010) */
    bool mapped;
    bool dfsEnabled;
    uint64_t dfsHz[8];
    unsigned lastDfsLevel;
    uint32_t lastSourceHz;
    uint32_t lastBaud;
};

bool houji_geni_map_mmio(uint64_t pa, size_t size, HoujiMmioRegion &out);
void houji_geni_unmap_mmio(HoujiMmioRegion &reg);

bool houji_geni_clock_init(HoujiGeniClockState &clk);
bool houji_geni_clock_set(HoujiGeniClockState &clk, bool enable);
uint32_t houji_geni_pick_fast_baud(const HoujiGeniClockState &clk, unsigned oversampling, uint32_t requested);
int houji_geni_configure_baud(HoujiGeniClockState &clk, uintptr_t seVa, struct qbt_geni *g,
                              uint32_t baud, unsigned oversampling);
void houji_geni_restore_clk_sel(const HoujiGeniClockState &clk, uintptr_t seVa);

#endif
