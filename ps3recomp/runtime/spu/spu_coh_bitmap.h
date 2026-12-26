/*
 * ps3recomp - the SPU reserved-line bitmap, for inline store paths
 *
 * Every guest store asks whether an SPU has reserved its 128-byte line
 * (spu_coherency.h). The PPU store paths test the bitmap here, inline, rather
 * than through a call into spu_coherency.c.
 *
 * g_spu_coh_bits is NULL until an SPU reserves its first line, so a title that
 * runs no SPU code pays one load and branch per store. It is one merged
 * definition per program (selectany / weak): a target that links the store
 * paths without spu_coherency.c, such as the PPU loader fixtures, sees NULL
 * and never a reserved line.
 */

#ifndef SPU_COH_BITMAP_H
#define SPU_COH_BITMAP_H

#include <stdint.h>

#if defined(_MSC_VER)
#  define SPU_COH_SHARED __declspec(selectany)
#else
#  define SPU_COH_SHARED __attribute__((weak))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SPU_COH_LINE_SHIFT  7   /* 128-byte lines */

/* One bit per line over the 32-bit guest address space; spu_coherency.c
 * publishes it on the first reservation and only ever sets bits. */
SPU_COH_SHARED const unsigned char* g_spu_coh_bits = 0;

static inline int spu_coh_line_reserved(uint32_t addr)
{
    const unsigned char* bits = g_spu_coh_bits;
    if (!bits) return 0;
    const uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    return (bits[line >> 3] >> (line & 7)) & 1;
}

/* The same test for the SPU DMA PUT path (spu_dma.h), which used to make it
 * through the out-of-line spu_coh_is_reserved (fix 77). Like that call it
 * stays in program order and re-reads both the pointer and the byte every
 * time: the PUT path re-tests lines after its copy and must see a mark made
 * meanwhile. */
static inline int spu_coh_line_reserved_now(uint32_t addr)
{
    const uint32_t line = addr >> SPU_COH_LINE_SHIFT;
    const unsigned char* bits;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    bits = __atomic_load_n(&g_spu_coh_bits, __ATOMIC_RELAXED);
    if (!bits) return 0;
    return (__atomic_load_n(&bits[line >> 3], __ATOMIC_RELAXED) >> (line & 7)) & 1;
}

/* Round 37: is any reserved-line bit set for lines [a0>>7, a1>>7] (inclusive)? Pure over `bits`, so the host test
 * runs this exact code. Conservative in the one direction that matters: a wrapped range (a1 < a0) or one spanning
 * 64 KiB of bitmap answers 1 and sends the caller to its exact, locked path. The bitmap is only ever set, so a 0
 * answer is exact: no reservation in the range existed when the bytes were read. */
static inline int spu_coh_range_bits(const unsigned char* bits, uint32_t a0, uint32_t a1)
{
    if (!bits) return 0;
    if (a1 < a0) return 1;
    const uint32_t l0 = a0 >> SPU_COH_LINE_SHIFT, l1 = a1 >> SPU_COH_LINE_SHIFT;
    const uint32_t b0 = l0 >> 3, b1 = l1 >> 3;
    if (b1 - b0 >= 65536u) return 1;
    for (uint32_t b = b0; ; b++) {
        unsigned v = (unsigned)__atomic_load_n(&bits[b], __ATOMIC_RELAXED);
        if (b == b0) v &= (0xFFu << (l0 & 7u)) & 0xFFu;
        if (b == b1) v &= 0xFFu >> (7u - (l1 & 7u));
        if (v) return 1;
        if (b == b1) break;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* SPU_COH_BITMAP_H */
