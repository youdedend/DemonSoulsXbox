/* Host test: compact VP vertex strides (rsx_vtx_stride.h). Round 30, Task 1.
 * Covers every 16-bit mask, the attribute boundaries (3/4/7/8/15), slot and stride tables,
 * alignment, BaseVertexLocation math, and the 256-byte invariant over a mixed draw stream. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "rsx_vtx_stride.h"

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint32_t rng = 0x9E3779B9u;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

int main(void)
{
    /* Boundaries: the highest attribute decides the bucket. */
    CHECK(rsx_vtx_bucket(0x0000u) == 0);          /* no attributes */
    CHECK(rsx_vtx_bucket(1u << 0) == 0);          /* attr 0 */
    CHECK(rsx_vtx_bucket(1u << 3) == 0);          /* attr 3: last bucket-0 attribute */
    CHECK(rsx_vtx_bucket(1u << 4) == 1);          /* attr 4: first bucket-1 attribute */
    CHECK(rsx_vtx_bucket(1u << 7) == 1);          /* attr 7: last bucket-1 attribute */
    CHECK(rsx_vtx_bucket(1u << 8) == 2);          /* attr 8: first bucket-2 attribute */
    CHECK(rsx_vtx_bucket(1u << 15) == 2);         /* attr 15 */
    CHECK(rsx_vtx_bucket(0x000Fu) == 0);          /* attrs 0..3 */
    CHECK(rsx_vtx_bucket(0x00FFu) == 1);          /* attrs 0..7 */
    CHECK(rsx_vtx_bucket(0x0FFFu) == 2);          /* 4..11 mixed: attr 8 set */
    CHECK(rsx_vtx_bucket(0xFFFFu) == 2);          /* every attribute (inexact analysis) */
    CHECK(rsx_vtx_bucket(0xFFFF0000u) == 0);      /* only the low 16 bits count */

    /* Exhaustive: bucket matches the spec rule for every 16-bit mask. */
    for (uint32_t m = 0; m <= 0xFFFFu; m++) {
        unsigned want = (m & 0xFFF0u) == 0 ? 0u : (m & 0xFF00u) == 0 ? 1u : 2u;
        if (rsx_vtx_bucket(m) != want) { CHECK(0); break; }
    }
    CHECK(1);

    /* Slots and strides. */
    CHECK(rsx_vtx_slots(0) == 4 && rsx_vtx_slots(1) == 8 && rsx_vtx_slots(2) == 16);
    CHECK(rsx_vtx_stride(0) == 64 && rsx_vtx_stride(1) == 128 && rsx_vtx_stride(2) == 256);
    CHECK(rsx_vtx_stride(0) == rsx_vtx_slots(0) * RSX_VTX_SLOT_BYTES);
    CHECK(RSX_VTX_BASE_STRIDE == rsx_vtx_stride(2));
    /* Every stride divides the 256-byte invariant alignment. */
    for (unsigned b = 0; b < RSX_VTX_BUCKETS; b++) CHECK(RSX_VTX_BASE_STRIDE % rsx_vtx_stride(b) == 0);

    /* Bucket covers its attributes: all attributes below slots(b) fit, which is the property the
     * input layout relies on (NumElements = slots(b) covers every ATTRi the shader reads). */
    for (uint32_t m = 1; m <= 0xFFFFu; m += 7) {
        unsigned b = rsx_vtx_bucket(m);
        unsigned hi = 0;
        for (unsigned a = 0; a < 16; a++) if ((m >> a) & 1u) hi = a + 1;   /* highest attr + 1 */
        if (hi > rsx_vtx_slots(b)) { CHECK(0); break; }
    }
    CHECK(1);

    /* Alignment. */
    CHECK(rsx_vtx_align_up(0, 256) == 0);
    CHECK(rsx_vtx_align_up(1, 256) == 256);
    CHECK(rsx_vtx_align_up(255, 256) == 256);
    CHECK(rsx_vtx_align_up(256, 256) == 256);
    CHECK(rsx_vtx_align_up(257, 64) == 320);
    CHECK(rsx_vtx_aligned(0, 64) && rsx_vtx_aligned(128, 64) && !rsx_vtx_aligned(32, 64));
    CHECK(!rsx_vtx_aligned(64, 0));              /* zero stride is never aligned */

    /* BaseVertexLocation = byte_offset / stride, exact for aligned offsets. */
    CHECK(rsx_vtx_base_vertex(0, 64) == 0);
    CHECK(rsx_vtx_base_vertex(512, 64) == 8);
    CHECK(rsx_vtx_base_vertex(1024, 128) == 8);
    CHECK(rsx_vtx_base_vertex(256 * 37, 256) == 37);
    CHECK(rsx_vtx_base_vertex(64, 0) == 0);

    /* Invariant over a random mixed stream: quads (compact draws) round their end up to 256, the
     * triangle paths add whole 256-byte vertices. Every draw start must be aligned to its stride
     * and every base vertex must recover the exact start. */
    for (int trial = 0; trial < 200; trial++) {
        uint64_t off = 0;
        for (int d = 0; d < 400; d++) {
            unsigned b = rnd() % 3u;
            unsigned n = rnd() % 40u;                       /* vertices in this draw */
            unsigned S = rsx_vtx_stride(b);
            if (!rsx_vtx_aligned(off, S)) { CHECK(0); break; }
            if (rsx_vtx_base_vertex(off, S) * (int64_t)S != (int64_t)off) { CHECK(0); break; }
            if (b == 2) {
                off += (uint64_t)n * 256u;                  /* list/strip/ix path: stride 256 */
            } else {
                off = rsx_vtx_align_up(off + (uint64_t)n * S, 256);   /* compact quad path */
            }
            if (off % 256 != 0) { CHECK(0); break; }
        }
    }
    CHECK(1);

    printf("test_vtx_stride: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
