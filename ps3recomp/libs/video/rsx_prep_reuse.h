/* Task 2a: consecutive-draw reuse in the render_frame prepass.
 *
 * The prepass builds one draw's SRV window from exactly these inputs: the
 * program (fp_addr, which picks samp_mask), the depth surface (zeta_off, which
 * drives the TEX_DEPTH blank), and each unit's texture record. Within one
 * prepass nothing else it reads changes between two consecutive VP draws (no
 * offscreen target is created there, and the per-frame screen-copy and
 * sub-viewport state is fixed for the pass). So when this key matches the
 * previous VP draw's key, that draw's outputs (window, blank bits, tex_rt,
 * tex_ds, unit masks) are already the right ones and can be copied.
 *
 * Header-only so vp_index_harness tests the same comparison the backend runs. */
#ifndef PS3RECOMP_RSX_PREP_REUSE_H
#define PS3RECOMP_RSX_PREP_REUSE_H

#include <string.h>

typedef struct {
    unsigned int raw, off, w, h, fmt, dim, ctrl1, cube, mips, addr, filter, ctrl0, border, set;
} PrepKeyUnit;

typedef struct {
    unsigned int fp_addr, zeta_off, samp_mask, is_vp;
    PrepKeyUnit t[16];
} PrepKey;

/* Callers set every field through the fields below; the struct is memset first,
 * so padding is zero and memcmp is an exact field comparison. */
static inline int prep_key_equal(const PrepKey* a, const PrepKey* b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

#endif
