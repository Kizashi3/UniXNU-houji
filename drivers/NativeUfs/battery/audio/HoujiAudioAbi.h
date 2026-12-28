/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared ABI between kernel HoujiAudioService.cpp and userland HoujiAudioPlugIn.c. */
#ifndef HOUJI_AUDIO_ABI_H
#define HOUJI_AUDIO_ABI_H
#include <stdint.h>

#define HOUJI_AUDIO_CLASS         "HoujiAudio"
#define HOUJI_AUDIO_MAGIC         0x484a4155u  /* 'HJAU' */
#define HOUJI_AUDIO_VERSION       1u

#define HOUJI_AUDIO_RATE          48000u
#define HOUJI_AUDIO_OUT_CHANNELS  2u
#define HOUJI_AUDIO_IN_CHANNELS   1u
#define HOUJI_AUDIO_PERIOD_FRAMES 480u         /* 10 ms @ 48 kHz */
#define HOUJI_AUDIO_RING_FRAMES   65536u       /* 1.37 s */

enum {
    HoujiAudioMemoryControl = 0,
    HoujiAudioMemoryOutput  = 1,
    HoujiAudioMemoryInput   = 2,
};

enum {
    HoujiAudioStartOutput   = 0,
    HoujiAudioStopOutput    = 1,
    HoujiAudioStartInput    = 2,
    HoujiAudioStopInput     = 3,
    HoujiAudioSetHostClock  = 4,
    HoujiAudioSetRoute      = 5,   /* scalar[0]: 0 = Speaker (stereo), 1 = Receiver / Earpiece (top mono + GPIO 70) */
    HoujiAudioSetVoiceMode  = 6,   /* scalar[0]: 0 = normal, 1 = active voice call (DTX hold) */
};

enum {
    HoujiAudioRouteSpeaker  = 0u,
    HoujiAudioRouteReceiver = 1u,
};

enum {
    HoujiAudioOutputRunning = 1u << 0,
    HoujiAudioInputRunning  = 1u << 1,
    HoujiAudioOutputReady   = 1u << 2,
    HoujiAudioInputReady    = 1u << 3,
};

typedef struct {
    uint32_t magic, version;
    uint32_t rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
    volatile uint32_t state;
    volatile uint32_t route_flags; /* bit 0 = active_route (0=Spk,1=Rcv), bit 1 = voice_mode */
    uint64_t ticks_per_frame_q32;              /* host ticks per frame, 32.32 fixed point */
    volatile uint64_t out_anchor_host, in_anchor_host;
    volatile uint64_t out_frames, in_frames;
    volatile uint32_t out_late, in_late;
    volatile uint32_t out_seq, in_seq;
    volatile uint64_t out_written;
    volatile uint64_t in_written;
    volatile uint64_t out_written_host;
    volatile uint32_t out_holes;
} HoujiAudioControl;

#define HOUJI_AUDIO_DIAG_OFFSET 2048u
#define HOUJI_AUDIO_DIAG_SLOTS  32u

typedef struct {
    volatile uint32_t count, loads;
    volatile uint32_t selector[HOUJI_AUDIO_DIAG_SLOTS], where[HOUJI_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli, volume_sets;
    volatile uint32_t mix_peak;
    volatile uint32_t in_misses;
    volatile int32_t  ahead_min, ahead_max, behind_min, behind_max;
    volatile uint32_t io_frames, writes;
    volatile uint32_t overlaps, overlap_max;
    volatile uint32_t frames_total, gaps, gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end, last_host;
    volatile int32_t  skew_min, skew_max;
    volatile int32_t  io_pri, io_base, io_policy, io_tc, io_pri_min;
    volatile uint32_t io_period, io_computation, io_constraint;
    volatile uint32_t host_clock;
    volatile int32_t  host_clock_result;
} HoujiAudioDiag;

#endif
