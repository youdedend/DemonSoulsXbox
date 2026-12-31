/*
 * Strip-restart segmentation for the live D3D12 upload path.
 *
 * rsx_d3d12_backend.c upload_strip_vp_indexed/upload_tris_vp_indexed expand
 * their strips/fans through rsx_strip_restart.h; this test compiles the very
 * same header on the host, so the logic the Xbox executes is the logic CI
 * runs. Rules mirror rsx_dispatch.c:702-716 (enable oracle) and
 * rsx_draw_engine.c:487-521 (reference expansion).
 *
 * Build:
 *   cc -std=gnu17 -Wall -Wextra -I ps3recomp/include \
 *      -I ps3recomp/libs/video \
 *      ps3recomp/libs/video/tests/test_rsx_strip_restart.c \
 *      -o /tmp/test_rsx_strip_restart
 */
#include <stdio.h>
#include <string.h>

typedef unsigned int u32;  /* the header assumes the includer's u32 */
#include "rsx_strip_restart.h"

static int fails;
#define CHECK(cond, ...)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fails++;                                                      \
            printf("FAIL %s:%d ", __FILE__, __LINE__);                    \
            printf(__VA_ARGS__);                                          \
            printf("\n");                                                 \
        }                                                                 \
    } while (0)

int main(void)
{
    /* 1. Enable rule (rsx_dispatch.c:702-716): a 16-bit index buffer
     *    disables restart when the configured sentinel does not fit in 16
     *    bits (no truncation); 32-bit buffers keep wide sentinels. */
    CHECK(rsx_restart_active(1, 0xFFFFu, 1) == 1,
          "u16 buffer + 0xFFFF sentinel is active");
    CHECK(rsx_restart_active(1, 0x10000u, 1) == 0,
          "u16 buffer + sentinel >0xFFFF disables restart");
    CHECK(rsx_restart_active(1, 0xFFFFFFFFu, 1) == 0,
          "u16 buffer + 0xFFFFFFFF disables restart");
    CHECK(rsx_restart_active(1, 0x10000u, 0) == 1,
          "u32 buffer + wide sentinel stays active");
    CHECK(rsx_restart_active(0, 0xFFFFu, 1) == 0,
          "enable register off keeps restart off");

    /* 2. 16-bit strip cut by 0xFFFF: two 4-vertex segments, 2+2 triangles,
     *    the sentinel never fetched as a vertex, odd triangles swapped. */
    {
        u32 ix[] = {10, 11, 12, 13, 0xFFFFu, 20, 21, 22, 23};
        u32 out[64];
        u32 n = rsx_expand_strip_restart(ix, 9, 1, 0xFFFFu, 0, out, 64);
        u32 want[] = {10, 11, 12, 12, 11, 13, 20, 21, 22, 22, 21, 23};
        CHECK(n == 12, "u16 cut: 12 corners (got %u)", n);
        CHECK(n == 12 && memcmp(out, want, sizeof want) == 0,
              "u16 cut: segment values + per-segment winding");
        for (u32 i = 0; i < n; i++)
            CHECK(out[i] != 0xFFFFu, "sentinel 0xFFFF never emitted");
        /* Parity reset: the first triangle after the cut is in increasing
         * order (t=0 of the new segment), not the swapped form a carried-over
         * odd parity would produce. */
        CHECK(n == 12 && out[6] < out[7] && out[7] < out[8],
              "winding parity restarts at t=0 after the cut");
    }

    /* 3. 32-bit strip cut by 0xFFFFFFFF: same segmentation. */
    {
        u32 ix[] = {1, 2, 3, 4, 0xFFFFFFFFu, 5, 6, 7, 8};
        u32 out[64];
        u32 n = rsx_expand_strip_restart(ix, 9, 1, 0xFFFFFFFFu, 0, out, 64);
        u32 want[] = {1, 2, 3, 3, 2, 4, 5, 6, 7, 7, 6, 8};
        CHECK(n == 12 && memcmp(out, want, sizeof want) == 0,
              "u32 cut 0xFFFFFFFF: values + winding (n=%u)", n);
        for (u32 i = 0; i < n; i++)
            CHECK(out[i] != 0xFFFFFFFFu, "sentinel 0xFFFFFFFF never emitted");
    }

    /* 4. Parity proof with an odd-length first segment: the second
     *    segment's first triangle must still start unswapped. */
    {
        u32 ix[] = {10, 11, 12, 0xFFFFu, 20, 21, 22};
        u32 out[64];
        u32 n = rsx_expand_strip_restart(ix, 7, 1, 0xFFFFu, 0, out, 64);
        CHECK(n == 6, "odd first segment: 6 corners (got %u)", n);
        CHECK(n == 6 && out[3] == 20 && out[4] == 21 && out[5] == 22,
              "segment after cut starts at t=0 (unswapped)");
    }

    /* 5. The >0xFFFF disabled rule end to end: with the rule off, a
     *    0x10000 value in the stream is an ordinary vertex, not a cut. */
    {
        u32 ix[] = {1, 2, 3, 0x10000u, 4, 5, 6};
        u32 out[64];
        int on = rsx_restart_active(1, 0x10000u, 1);  /* == 0 for u16 */
        u32 n = rsx_expand_strip_restart(ix, 7, on, 0x10000u, 0, out, 64);
        CHECK(on == 0, "rule disables restart for u16 + 0x10000");
        CHECK(n == 15, "disabled rule: one segment, 15 corners (got %u)", n);
        int found = 0;
        for (u32 i = 0; i < n; i++) if (out[i] == 0x10000u) found = 1;
        CHECK(found, "disabled rule: 0x10000 emitted as a normal vertex");
        /* Same stream on a u32 buffer: the rule allows restart and cuts. */
        on = rsx_restart_active(1, 0x10000u, 0);
        n = rsx_expand_strip_restart(ix, 7, on, 0x10000u, 0, out, 64);
        CHECK(on == 1 && n == 6, "u32 rule allows the cut (n=%u)", n);
    }

    /* 6. Fans: each segment fans around its OWN first vertex. */
    {
        u32 ix[] = {1, 2, 3, 4};
        u32 out[64];
        u32 n = rsx_expand_strip_restart(ix, 4, 0, 0xFFFFu, 1, out, 64);
        u32 want[] = {1, 2, 3, 1, 3, 4};
        CHECK(n == 6 && memcmp(out, want, sizeof want) == 0,
              "fan: apex is the segment's first vertex (n=%u)", n);

        u32 ix2[] = {1, 2, 3, 0xFFFFu, 5, 6, 7, 8};
        n = rsx_expand_strip_restart(ix2, 8, 1, 0xFFFFu, 1, out, 64);
        u32 want2[] = {1, 2, 3, 5, 6, 7, 5, 7, 8};
        CHECK(n == 9 && memcmp(out, want2, sizeof want2) == 0,
              "fan cut: second fan apexes on 5, not 1 (n=%u)", n);
    }

    /* 7. Edges: degenerate segments, sentinels at both ends, doubled
     *    sentinels, cap stops on whole triangles. */
    {
        u32 out[64];
        u32 ix1[] = {1, 2};
        CHECK(rsx_expand_strip_restart(ix1, 2, 0, 0xFFFFu, 0, out, 64) == 0,
              "n<3 emits nothing");

        u32 ix2[] = {0xFFFFu, 1, 2, 3};
        CHECK(rsx_expand_strip_restart(ix2, 4, 1, 0xFFFFu, 0, out, 64) == 3
              && out[0] == 1 && out[1] == 2 && out[2] == 3,
              "leading sentinel: empty segment dropped");

        u32 ix3[] = {1, 2, 3, 0xFFFFu};
        CHECK(rsx_expand_strip_restart(ix3, 4, 1, 0xFFFFu, 0, out, 64) == 3,
              "trailing sentinel: no phantom triangle after the cut");

        u32 ix4[] = {1, 2, 3, 0xFFFFu, 0xFFFFu, 4, 5, 6};
        CHECK(rsx_expand_strip_restart(ix4, 8, 1, 0xFFFFu, 0, out, 64) == 6
              && out[3] == 4 && out[5] == 6,
              "doubled sentinel: empty segment skipped");

        u32 ix5[] = {1, 2, 3, 4, 5};
        CHECK(rsx_expand_strip_restart(ix5, 5, 0, 0xFFFFu, 0, out, 4) == 3,
              "out_cap keeps whole triangles only");
    }

    /* 8. Zero behavior change when restart is off: the expansion equals the
     *    classic strip loop (swap odd triangles), segment or not. */
    {
        u32 ix[] = {10, 11, 12, 13, 14};
        u32 out[64];
        u32 n = rsx_expand_strip_restart(ix, 5, 0, 0xFFFFu, 0, out, 64);
        u32 want[] = {10, 11, 12, 12, 11, 13, 12, 13, 14};
        CHECK(n == 9 && memcmp(out, want, sizeof want) == 0,
              "restart off == classic strip loop (n=%u)", n);
    }

    /* 9. Chunk coalescing: RSX splits one strip into 256-index chunks inside
     *    a single BEGIN/END. The chunked expansion with carry must produce
     *    the EXACT triangle list and winding parity of the whole strip --
     *    including across restart cuts, at cut-on-boundary splits, and at
     *    odd chunk sizes (parity offset both ways). */
    {
        static u32 big[600], whole[4096], chunked[4096];
        rsx_strip_run run;
        u32 i, off, wc, nw;

        for (i = 0; i < 600; i++) big[i] = 1000 + i;
        big[400] = 0xFFFFu;   /* restart cut inside chunk 2 of a 256 split */
        nw = rsx_expand_strip_restart(big, 600, 1, 0xFFFFu, 0, whole, 4096);

        /* (a) 256/256/88: the production split, cut mid-chunk */
        memset(&run, 0, sizeof run);
        wc = 0; off = 0;
        { u32 sizes[3] = {256, 256, 88};
          for (i = 0; i < 3; i++) {
              wc += rsx_expand_strip_chunk(big + off, sizes[i], 1, 0xFFFFu, 0,
                                           &run, chunked + wc, 4096 - wc);
              off += sizes[i];
          } }
        CHECK(wc == nw && memcmp(chunked, whole, (size_t)nw * 4) == 0,
              "256-chunks == whole strip incl. mid-chunk cut (wc=%u nw=%u)",
              wc, nw);

        /* (b) the cut lands exactly on a chunk boundary (next chunk opens
         *     on the sentinel: the pending segment must close, no carry) */
        memset(&run, 0, sizeof run);
        wc = 0; off = 0;
        { u32 sizes[3] = {400, 1, 199};
          for (i = 0; i < 3; i++) {
              wc += rsx_expand_strip_chunk(big + off, sizes[i], 1, 0xFFFFu, 0,
                                           &run, chunked + wc, 4096 - wc);
              off += sizes[i];
          } }
        CHECK(wc == nw && memcmp(chunked, whole, (size_t)nw * 4) == 0,
              "cut exactly at chunk boundary (wc=%u nw=%u)", wc, nw);

        /* (c) odd chunk sizes: the carry parity offset (seg_len odd/even)
         *     is exercised in both directions */
        memset(&run, 0, sizeof run);
        wc = 0; off = 0;
        { u32 sizes[3] = {255, 257, 88};
          for (i = 0; i < 3; i++) {
              wc += rsx_expand_strip_chunk(big + off, sizes[i], 1, 0xFFFFu, 0,
                                           &run, chunked + wc, 4096 - wc);
              off += sizes[i];
          } }
        CHECK(wc == nw && memcmp(chunked, whole, (size_t)nw * 4) == 0,
              "odd chunk sizes == whole strip (wc=%u nw=%u)", wc, nw);

        /* (d) a single FRESH chunk must equal the whole-array expansion
         *     byte-for-byte (zero-behavior-change guarantee of the backend,
         *     which now always goes through rsx_expand_strip_chunk) */
        { u32 ix[] = {10, 11, 12, 13, 0xFFFFu, 20, 21, 22, 23};
          u32 a[64], b[64];
          memset(&run, 0, sizeof run);
          u32 na = rsx_expand_strip_chunk(ix, 9, 1, 0xFFFFu, 0, &run, a, 64);
          u32 nb = rsx_expand_strip_restart(ix, 9, 1, 0xFFFFu, 0, b, 64);
          CHECK(na == nb && memcmp(a, b, (size_t)na * 4) == 0,
                "fresh chunk == whole-array expansion (na=%u nb=%u)", na, nb);
          CHECK(run.open == 1 && run.seg_len == 4,
                "fresh chunk leaves the open tail state (open=%d len=%u)",
                run.open, run.seg_len);
        }

        /* (e) fan chunks: apex carried across the seam, with and without a
         *     cut, plus a cut landing exactly on the boundary */
        { static u32 fwhole[512], fchunk[512];
          static u32 fbig[300];
          u32 fi;
          for (fi = 0; fi < 300; fi++) fbig[fi] = 500 + fi;

          /* no cut: pure carry across the seam */
          nw = rsx_expand_strip_restart(fbig, 300, 0, 0xFFFFu, 1, fwhole, 512);
          memset(&run, 0, sizeof run);
          wc = 0; off = 0;
          { u32 sizes[2] = {200, 100};
            for (i = 0; i < 2; i++) {
                wc += rsx_expand_strip_chunk(fbig + off, sizes[i], 0, 0xFFFFu, 1,
                                             &run, fchunk + wc, 512 - wc);
                off += sizes[i];
            } }
          CHECK(wc == nw && memcmp(fchunk, fwhole, (size_t)nw * 4) == 0,
                "fan carry across seam == whole fan (wc=%u nw=%u)", wc, nw);

          /* cut mid-chunk2: carry up to the sentinel, fresh fan after it */
          fbig[250] = 0xFFFFu;
          nw = rsx_expand_strip_restart(fbig, 300, 1, 0xFFFFu, 1, fwhole, 512);
          memset(&run, 0, sizeof run);
          wc = 0; off = 0;
          { u32 sizes[2] = {200, 100};
            for (i = 0; i < 2; i++) {
                wc += rsx_expand_strip_chunk(fbig + off, sizes[i], 1, 0xFFFFu, 1,
                                             &run, fchunk + wc, 512 - wc);
                off += sizes[i];
            } }
          CHECK(wc == nw && memcmp(fchunk, fwhole, (size_t)nw * 4) == 0,
                "fan carry + mid-chunk cut == whole fan (wc=%u nw=%u)",
                wc, nw);

          /* cut exactly on the boundary: next chunk opens on the sentinel */
          fbig[250] = 500 + 250;          /* undo the cut */
          fbig[200] = 0xFFFFu;
          nw = rsx_expand_strip_restart(fbig, 300, 1, 0xFFFFu, 1, fwhole, 512);
          memset(&run, 0, sizeof run);
          wc = 0; off = 0;
          { u32 sizes[2] = {200, 100};
            for (i = 0; i < 2; i++) {
                wc += rsx_expand_strip_chunk(fbig + off, sizes[i], 1, 0xFFFFu, 1,
                                             &run, fchunk + wc, 512 - wc);
                off += sizes[i];
            } }
          CHECK(wc == nw && memcmp(fchunk, fwhole, (size_t)nw * 4) == 0,
                "fan cut on boundary == whole fan (wc=%u nw=%u)", wc, nw);
        }
    }

    if (fails) {
        printf("test_rsx_strip_restart: %d FAILURES\n", fails);
        return 1;
    }
    printf("PASS strip-restart segmentation: enable rule, u16/u32 cuts, "
           "parity reset, fan apex, edges, off-path identity\n");
    return 0;
}
