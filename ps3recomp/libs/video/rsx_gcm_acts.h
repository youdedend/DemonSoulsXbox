/* Round 38 (Task 3): the 3D methods gcm_3d_acts() reports as acting, as a 2048-bit table.
 *
 * gcm_3d_acts(m) (cellGcmSys.c) is gcm_legacy_method_has_effect(m) plus 0x0050, 0x01A8 and 0x1800.
 * The FIFO run scanner asks it once per word, so the answer is held here instead: bit ((m >> 2) & 2047)
 * of rsx_gcm_acts_tab. Method values come from the header as (word & 0x1FFC), so they are always
 * 4-byte aligned and below 0x2000 and the index is exact. Any other value takes the function.
 *
 * Generated from the switch cases in cellGcmSys.c. test_vc_policy.c checks all 2048 entries against a
 * copy of the function, and xbox/ci_check.py checks that the case list here matches cellGcmSys.c. If a
 * method is added to gcm_legacy_method_has_effect, add it to this table too; both checks fail until
 * the two agree. */
#ifndef RSX_GCM_ACTS_H
#define RSX_GCM_ACTS_H

#include <stdint.h>

/* Methods in the table: 0x0050 0x0104 0x0180 0x01A4 0x01A8 0x1800 0x1D6C 0x1D70 0x1D74. */
static const uint64_t rsx_gcm_acts_tab[32] = {
    0x0000000000100000ULL, 0x0000060100000002ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000001ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
    0x0000000000000000ULL, 0x0000000038000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL,
};

/* 1 or 0 when the table answers for m; -1 when m is outside what it covers (not 4-byte aligned, or
 * at or above 0x2000). The caller takes the function for -1, so the answer is exact for every u32. */
static inline int rsx_gcm_acts_lookup(uint32_t m)
{
    if (m < 0x2000u && !(m & 3u)) {
        const uint32_t w = m >> 2;
        return (int)((rsx_gcm_acts_tab[w >> 6] >> (w & 63u)) & 1u);
    }
    return -1;
}

#endif /* RSX_GCM_ACTS_H */
