/* In-game performance HUD (rsx_hud.c). Included by rsx_d3d12_backend.c
 * AFTER <d3d12.h> -- the pass signature needs the D3D12 types. */
#ifndef RSX_HUD_H
#define RSX_HUD_H

#ifdef _WIN32 /* the D3D12 types below: host (Linux) builds see an empty
               * declaration block, matching rsx_d3d12_backend.c's guard */

#include <d3d12.h>

/* Window stats mirrored from the backend's [PERF] print -- the same numbers
 * the log line shows. Refreshes once per perf window (every 20 frames). */
typedef struct rsx_hud_stats {
    double fps;
    double pso_s;
    double guest_pct;
    double tex_s;       /* texture upload time in the window  */
    double rf_s;        /* render_frame time in the window    */
    int    miss;
    int    ntex;        /* texture upload calls               */
    int    nverts;      /* vertices converted                 */
    int    pso_calls;   /* guest-FP PSO lookups ~= draw count */
    int    fp_n;        /* cached fragment pipelines          */
} rsx_hud_stats;

extern rsx_hud_stats g_rsx_hud;

/* Draw the HUD into rtv (the frame's render target, currently in
 * RENDER_TARGET state). No-op when HUD=0 or initialization failed. */
void rsx_hud_pass(ID3D12Device* dev, ID3D12GraphicsCommandList* cl,
                  D3D12_CPU_DESCRIPTOR_HANDLE rtv, unsigned w, unsigned h);

#endif /* _WIN32 */

#endif /* RSX_HUD_H */
