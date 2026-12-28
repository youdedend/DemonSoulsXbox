/*
 * spu_synth2_stats.h - plain counters for the synth2 fast paths (diagnostic only).
 *
 * spu_synth2_fast.h increments these from the synth2 SPU thread; lv2_register.c reads them in the 5-second
 * [SYNTH2-PROF] line (fast(...)). The reads are not synchronized with the writes: each counter is a 64-bit
 * value that only grows, so a read may lag by a pass, and a delta is approximate by that much. Nothing reads them
 * for control, so no counter affects a result.
 *
 * The one definition is a weak (or selectany) object in this header, so the SPU header, lv2_register.c and the
 * standalone tests link against the same storage without a separate translation unit.
 *
 * rs_dec_reason[i] counts resampler declines (the native loop ran no pass) by guard index i, 1..20; the
 * numbering is in spu_synth2_fast.h (SPU_SYNTH2_RS_DEC_*). Index 0 is unused.
 */
#ifndef SPU_SYNTH2_STATS_H
#define SPU_SYNTH2_STATS_H

#include <stdint.h>

typedef struct spu_synth2_fast_stats {
    uint64_t clear_calls;        /* Fix 59 byte clear (00000AC4): calls that cleared at least one byte */
    uint64_t clear_bytes;        /* bytes cleared by those calls */
    uint64_t ramp_passes;        /* gain-ramp passes run natively (00002C20) */
    uint64_t mix_nat_passes;     /* mixer passes run by the AVX2+FMA loop (000063C8) */
    uint64_t mix_port_passes;    /* mixer passes run by the portable loop */
    uint64_t rs_nat_passes;      /* resampler passes run by the native loop (1090 -> 1120) */
    uint64_t rs_port_passes;     /* resampler passes run by the portable loop */
    uint64_t rs_nat_declines;    /* native resampler calls that ran no pass */
    uint64_t rs_dec_reason[24];  /* declines by guard index (1..20) */
} spu_synth2_fast_stats;

#if defined(_MSC_VER) && !defined(__clang__)
__declspec(selectany) spu_synth2_fast_stats g_spu_synth2_stats = {0};
#else
__attribute__((weak)) spu_synth2_fast_stats g_spu_synth2_stats = {0};
#endif

#endif /* SPU_SYNTH2_STATS_H */
