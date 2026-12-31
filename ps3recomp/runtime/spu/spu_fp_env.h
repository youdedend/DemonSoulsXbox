/*
 * ps3recomp - SPU worker floating-point environment (Round 37)
 *
 * A PS3 SPU always flushes denormals to zero (flush-to-zero on input and output). An x86 host thread
 * takes a microcode assist, roughly 100 cycles, for each denormal it touches, unless MXCSR says otherwise.
 * Setting FTZ (bit 15) and DAZ (bit 6) on the SPU worker threads makes host denormal handling match the
 * hardware. The bit is per thread, so it is set only inside the SPU worker entry points, never on a PPU
 * thread: PPU code (Havok physics included) keeps the default MXCSR.
 *
 * DES_SPU_FTZ (default 1): 0 leaves MXCSR alone on SPU workers. Read on each worker entry (a thread start,
 * not a per-instruction cost).
 *
 * Header-only and static inline, so no new link dependency for the TUs that include it (spu_raw.c is
 * #included by its tests, for one).
 */
#ifndef SPU_FP_ENV_H
#define SPU_FP_ENV_H

#include <stdlib.h>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#  include <xmmintrin.h>
#  define SPU_FP_ENV_X86 1
#else
#  define SPU_FP_ENV_X86 0
#endif

/* MXCSR bits: FTZ = bit 15 (0x8000), DAZ = bit 6 (0x0040). Same values as _MM_FLUSH_ZERO_ON and
 * _MM_DENORMALS_ZERO_ON; written as a mask so the helper needs no SSE3 header. */
#define SPU_FP_FTZ_DAZ_MASK 0x8040u

/* 1 unless DES_SPU_FTZ is set to 0. */
static inline int spu_fp_env_wanted(void)
{
    const char* e = getenv("DES_SPU_FTZ");
    return e ? (atoi(e) != 0) : 1;
}

/* Call once at the top of an SPU worker host thread. A no-op on non-x86 hosts and when DES_SPU_FTZ=0. */
static inline void spu_fp_env_enter_spu_thread(void)
{
#if SPU_FP_ENV_X86
    if (spu_fp_env_wanted())
        _mm_setcsr(_mm_getcsr() | SPU_FP_FTZ_DAZ_MASK);
#endif
}

#endif /* SPU_FP_ENV_H */
