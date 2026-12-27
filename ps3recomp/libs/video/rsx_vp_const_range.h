/* Round 39 (Task 2): how many VP constant slots a vertex program reads, from its decompiled HLSL.
 * Pure C, no D3D and no globals, so the host test (tests/vp_index/test_vc_policy.c) can drive it.
 *
 * The per-draw constant slot (rsx_d3d12_backend.c vp_record_cb_body) used to copy all 512 float4s
 * (8192 B) into write-combined upload memory on every draw. A program that reads vp_c[0..k] only needs
 * the first k+1 slots. The viewport tail (posscale/posoffset) sits at fixed slots 512 and 513 and is
 * always written by the caller, so trimming the bank never touches it.
 *
 * Rules, conservative by construction:
 *   - a literal vp_c[N] read -> N+1 slots;
 *   - any non-literal read (relative addressing, vp_c[(base + a0) & 511]) -> all 512;
 *   - the cbuffer declaration "float4 vp_c[512];" is not a read and is skipped;
 *   - at least 4 slots always (c0..c3: the fixed-projection path reads and writes them);
 *   - no reads at all -> 4 (the floor).
 * Returns RSX_VP_CONST_ALL for NULL or any case it cannot classify. */
#ifndef RSX_VP_CONST_RANGE_H
#define RSX_VP_CONST_RANGE_H

#include <string.h>

#define RSX_VP_CONST_ALL 512
#define RSX_VP_CONST_MIN 4

static inline int rsx_vp_const_slots_needed(const char* hlsl)
{
    if (!hlsl) return RSX_VP_CONST_ALL;
    static const char key[] = "vp_c[";
    const size_t klen = sizeof key - 1;
    static const char decl[] = "float4 ";
    const size_t dlen = sizeof decl - 1;
    int hi = 0;
    const char* p = hlsl;
    while ((p = strstr(p, key)) != NULL) {
        const char* at = p;          /* the 'v' of vp_c[ */
        p += klen;
        /* The declaration "float4 vp_c[512];" is the only text with vp_c[ right after "float4 ". */
        if ((size_t)(at - hlsl) >= dlen && memcmp(at - dlen, decl, dlen) == 0)
            continue;
        if (*p < '0' || *p > '9') return RSX_VP_CONST_ALL;   /* relative or computed index */
        unsigned v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (unsigned)(*p - '0');
            if (v > RSX_VP_CONST_ALL) return RSX_VP_CONST_ALL;
            p++;
        }
        if ((int)v + 1 > hi) hi = (int)v + 1;
    }
    if (hi < RSX_VP_CONST_MIN) hi = RSX_VP_CONST_MIN;
    if (hi > RSX_VP_CONST_ALL) hi = RSX_VP_CONST_ALL;
    return hi;
}

#endif /* RSX_VP_CONST_RANGE_H */
