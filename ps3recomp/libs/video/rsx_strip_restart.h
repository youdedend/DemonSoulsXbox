#ifndef PS3RECOMP_RSX_STRIP_RESTART_H
#define PS3RECOMP_RSX_STRIP_RESTART_H

/* Primitive-restart segmentation for the LIVE D3D12 upload path
 * (rsx_d3d12_backend.c: upload_strip_vp_indexed and the other indexed
 * strip/fan/list paths). rsx_draw_engine.c has its own tested restart
 * expansion, but that engine is never registered on D3D12 (its
 * set_default entry point is called only by the Vulkan backend), so the
 * console path needs the same rules here. Pure functions: tests/
 * test_rsx_strip_restart.c compiles and runs exactly this code on the
 * host, so what the Xbox executes and what CI tests is the same logic.
 *
 * Rules mirror rsx_dispatch.c:702-716 (the enable oracle, itself from
 * RPCS3 rsx_methods.h restart_index_enabled()) and rsx_draw_engine.c
 * :487-521 (the reference strip/fan expansion). */

/* Enable rule: the enable register must be set and, for 16-bit index
 * buffers, the configured sentinel must fit in 16 bits -- a wider value
 * disables restart entirely rather than truncating it. */
static inline int rsx_restart_active(u32 enable_reg, u32 restart_index,
                                     int index_is_u16)
{
    if (!enable_reg) return 0;
    if (index_is_u16 && restart_index > 0xFFFFu) return 0;
    return 1;
}

/* Expand one strip (fan=0) or fan (fan=1) draw of n guest indices into
 * triangle corner VALUES (the ix[] positions actually used, never the
 * sentinel itself):
 *  - a live sentinel (restart_on && ix[p]==restart_val) closes the current
 *    segment: it is never emitted, and the next vertex begins a new
 *    segment with triangle parity t=0 (winding restarts);
 *  - strip triangle t of a segment emits local positions
 *    (t+(t&1), t+1-(t&1), t+2) -- odd triangles swap their first two
 *    vertices, exactly rsx_draw_engine.c:493-497;
 *  - a fan segment fans around its OWN first vertex (draw_engine:511-521);
 *  - restart_on=0 collapses everything to a single segment: byte-identical
 *    triangles to the pre-restart loop (zero behavior change when off);
 *  - writes stop at out_cap corners, whole triangles only; returns the
 *    corners written (always a multiple of 3). A segment shorter than
 *    three vertices (leading/doubled sentinel) is dropped, as in
 *    draw_engine's "continue (drop)". */
static inline u32 rsx_expand_strip_restart(const u32* ix, u32 n, int restart_on,
                                           u32 restart_val, int fan,
                                           u32* out, u32 out_cap)
{
    u32 written = 0, seg = 0;
    while (seg < n) {
        u32 end = seg;
        while (end < n && !(restart_on && ix[end] == restart_val)) end++;
        u32 len = end - seg;
        u32 ntri = len >= 3 ? (len - 2) : 0;
        for (u32 t = 0; t < ntri; t++) {
            if (written + 3 > out_cap) return written;
            if (fan) {
                out[written++] = ix[seg];
                out[written++] = ix[seg + t + 1];
                out[written++] = ix[seg + t + 2];
            } else {
                out[written++] = ix[seg + t + (t & 1u)];
                out[written++] = ix[seg + t + 1u - (t & 1u)];
                out[written++] = ix[seg + t + 2u];
            }
        }
        seg = end + 1;  /* skip the sentinel itself; end==n ends the loop */
    }
    return written;
}

/* State carried across chunk boundaries of one continuous strip/fan run.
 * RSX splits a single TRIANGLE_STRIP into 256-index chunks inside one
 * BEGIN/END; the hardware concatenates them into one primitive stream, so
 * each chunk must NOT reset winding parity -- the seam triangles and the
 * t-parity continue from the previous chunk. */
typedef struct {
    int  open;         /* 1 = last chunk ended mid-segment (no trailing sentinel) */
    u32  seg_len;      /* vertices in that open segment so far */
    u32  last0, last1; /* strip: its last two vertex values */
    u32  apex;         /* fan: the segment's first vertex value */
} rsx_strip_run;

/* Expand ONE chunk with carry. `run` in = state left by the previous chunk
 * when the caller verified continuity (next.first == prev.first+prev.count
 * AND same BEGIN/END epoch, fp, primitive, restart config, index array);
 * otherwise pass a zeroed run (fresh = the per-call behavior of
 * rsx_expand_strip_restart, byte-identical). `run` out = state for the next
 * chunk. Sentinel rules are unchanged: a live sentinel never becomes a
 * corner -- it closes the pending segment (straddling triangles that would
 * touch it are not emitted) and parity restarts at t=0 after it. Returns
 * corners written (a multiple of 3, capped by out_cap). */
static inline u32 rsx_expand_strip_chunk(const u32* ix, u32 n, int restart_on,
                                         u32 restart_val, int fan,
                                         rsx_strip_run* run, u32* out,
                                         u32 out_cap)
{
    u32 written = 0, p = 0;

    /* Continuation: emit the triangles of the combined segment (pending +
     * this chunk's leading run) that previous chunks have not emitted yet.
     * Triangle t of the combined segment uses positions (t+(t&1),
     * t+1-(t&1), t+2); only t in [max(seg_len-2,0), seg_len+s-3] is new,
     * and positions < seg_len resolve to the carried last two vertices. */
    if (run->open && run->seg_len >= 1 && n > 0) {
        u32 L = run->seg_len;
        u32 s = 0;
        while (s < n && !(restart_on && ix[s] == restart_val)) s++;
        u32 t_lo = (L >= 2) ? L - 2 : 0;
        for (u32 t = t_lo; t + 2 < L + s; t++) {
            if (written + 3 > out_cap) { run->open = 0; return written; }
            if (fan) {
                u32 a1 = t + 1, a2 = t + 2;
                out[written++] = run->apex;
                out[written++] = a1 >= L ? ix[a1 - L]
                              : (a1 + 1 == L ? run->last1 : run->last0);
                out[written++] = a2 >= L ? ix[a2 - L]
                              : (a2 + 1 == L ? run->last1 : run->last0);
            } else {
                u32 q[3];
                q[0] = t + (t & 1u);
                q[1] = t + 1u - (t & 1u);
                q[2] = t + 2u;
                for (int c = 0; c < 3; c++)
                    out[written++] = q[c] >= L ? ix[q[c] - L]
                                  : (q[c] + 1 == L ? run->last1 : run->last0);
            }
        }
        if (s == n) {
            /* pending segment continues to the end of this chunk */
            if (n >= 2) { run->last0 = ix[n - 2]; run->last1 = ix[n - 1]; }
            else if (n == 1) { run->last0 = run->last1; run->last1 = ix[0]; }
            run->seg_len = L + s;
            run->open = 1;
            return written;
        }
        p = s + 1;      /* sentinel at ix[s] closes the pending segment */
        run->open = 0;  /* (all of its triangles were emitted above) */
    }

    /* Fresh segments from cursor p: the plain per-segment expansion (also
     * the whole-array behavior of rsx_expand_strip_restart). */
    while (p < n) {
        if (restart_on && ix[p] == restart_val) { p++; continue; }
        u32 seg = p;
        while (p < n && !(restart_on && ix[p] == restart_val)) p++;
        u32 len = p - seg;
        u32 ntri = len >= 3 ? (len - 2) : 0;
        for (u32 t = 0; t < ntri; t++) {
            if (written + 3 > out_cap) { run->open = 0; return written; }
            if (fan) {
                out[written++] = ix[seg];
                out[written++] = ix[seg + t + 1];
                out[written++] = ix[seg + t + 2];
            } else {
                out[written++] = ix[seg + t + (t & 1u)];
                out[written++] = ix[seg + t + 1u - (t & 1u)];
                out[written++] = ix[seg + t + 2u];
            }
        }
        if (p < n) { p++; continue; }   /* sentinel closed it; keep scanning */
        run->open = 1;                  /* reached the end mid-segment */
        run->seg_len = len;
        if (len >= 2) { run->last0 = ix[p - 2]; run->last1 = ix[p - 1]; }
        else if (len == 1) { run->last0 = run->last1 = ix[p - 1]; }
        run->apex = ix[seg];
        return written;
    }
    run->open = 0;
    return written;
}

#endif  /* PS3RECOMP_RSX_STRIP_RESTART_H */
