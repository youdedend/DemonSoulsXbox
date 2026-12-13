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

#endif  /* PS3RECOMP_RSX_STRIP_RESTART_H */
