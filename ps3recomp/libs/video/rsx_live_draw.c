/*
 * ps3recomp - Track B live NV4097 draw path (implementation)
 *
 * See rsx_live_draw.h. This is the validated capture-replay D3D12 engine
 * (libs/video/tests/replay_main.c) lifted into a runtime module and driven by
 * the live FIFO consumer instead of an .rxs file:
 *   - rsx_dispatch register-file model (shared, unchanged)
 *   - NV40 VP/FP -> HLSL decompilers (shared, unchanged)
 *   - B1 render/sampler state -> D3D12 PSO + dynamic samplers + mip chains
 *
 * Differences from the harness:
 *   - guest memory comes from an injected resolver (the runtime's vm_base map),
 *     not a private arena;
 *   - present goes to a swap chain bound to the runtime's window, not a PPM
 *     readback;
 *   - the whole engine is gated behind RSX_DRAW (default ON; "0" = off).
 *
 * Clean-room: NV40 ISA/register facts from envytools rnndb + Mesa nv30 +
 * psdevwiki; RPCS3 as a read-only fact oracle only.
 */

#include "rsx_live_draw.h"
#include "ps3emu/yz_runtime_config.h"
#include "ps3emu/yz_frontier_trace.h"
#include "ps3emu/log_first.h"

/* UWP: the live-draw overlay is a desktop Win32/GDI debug tool (its own
 * window, raw input, GetForegroundWindow). An AppContainer process cannot
 * import those, so under PS3RECOMP_UWP the file takes the same no-op stub set
 * POSIX uses -- the live-draw is a diagnostic, not a core render path. */
#if !defined(_WIN32) || defined(PS3RECOMP_UWP)

/* Non-Windows: the whole path is a no-op (D3D12 is Windows-only). */
int  rsx_live_draw_enabled(void) { return 0; }
int  rsx_live_draw_init(void* hwnd, u32 w, u32 h, rsx_live_guest_ptr_fn f, void* u)
{ (void)hwnd; (void)w; (void)h; (void)f; (void)u; return 0; }
void rsx_live_draw_seed_registers(const u32* r, u32 n) { (void)r; (void)n; }
void rsx_live_draw_seed_transform_program(const u32* w, u32 n) { (void)w; (void)n; }
void rsx_live_draw_seed_transform_constants(const u32* w, u32 n) { (void)w; (void)n; }
void rsx_live_draw_set_display_buffer(
    u32 b, u32 l, u32 o, u32 p, u32 w, u32 h)
{ (void)b; (void)l; (void)o; (void)p; (void)w; (void)h; }
void rsx_live_draw_method(u32 m, u32 a) { (void)m; (void)a; }
void rsx_live_draw_set_fifo_position(u32 g, u32 p) { (void)g; (void)p; }
void rsx_live_draw_note_inline_transfer(u32 d, u32 o, u32 v)
{ (void)d; (void)o; (void)v; }
int  rsx_live_draw_blit(u32 sl, u32 sa, u32 sp, u32 dl, u32 da, u32 dp, u32 w, u32 h)
{ (void)sl; (void)sa; (void)sp; (void)dl; (void)da; (void)dp; (void)w; (void)h; return 0; }
int  rsx_live_draw_resolve_blit(u32 sl, u32 sa, u32 sp, u32 ds, u32 dt, u32 dl, u32 da,
                                u32 dp, u32 x, u32 y, u32 w, u32 h)
{ (void)sl; (void)sa; (void)sp; (void)ds; (void)dt; (void)dl; (void)da; (void)dp;
  (void)x; (void)y; (void)w; (void)h; return 0; }
void rsx_live_draw_note_resolve(u32 sl, u32 sa, u32 dl, u32 da)
{ (void)sl; (void)sa; (void)dl; (void)da; }
void rsx_live_draw_flush(void) {}
void rsx_live_draw_present(u32 b) { (void)b; }
void rsx_live_draw_set_movie_mode(int on) { (void)on; }
void rsx_live_draw_present_rgba(const uint8_t* r, u32 w, u32 h) { (void)r; (void)w; (void)h; }
u32  rsx_live_draw_get_frames(void) { return 0; }
void* rsx_live_draw_get_present_thread_handle(void) { return NULL; }
u32  rsx_live_draw_get_last_draws(void) { return 0; }
u32  rsx_live_draw_get_res_scale(void) { return 1; }
u32  rsx_live_draw_get_res_scale_q(void) { return 4; }
double rsx_live_draw_get_present_fps(void) { return 0.0; }
#ifdef __APPLE__   /* macOS: the vblanks the window host has shown frames on (rsx_metal_backend.m) */
int  rsx_metal_backend_display_vblank(unsigned long long* vb_us, double* period_us);
int  rsx_live_draw_display_vblank(unsigned long long* vb_us, double* period_us) { return rsx_metal_backend_display_vblank(vb_us, period_us); }
#else
int  rsx_live_draw_display_vblank(unsigned long long* vb_us, double* period_us) { (void)vb_us; (void)period_us; return 0; }
#endif
void rsx_live_draw_dump_present_samples(void) {}
void rsx_live_draw_a010_probe_begin(void) {}
int  rsx_live_draw_a010_probe_active(void) { return 0; }
int  rsx_live_draw_a010_world_ready(void) { return 1; }
int  rsx_live_draw_debug_dump_surface(u32 l, u32 o, const char* p)
{ (void)l; (void)o; (void)p; return -1; }
void rsx_live_draw_set_a010_camera_matrix(const float* m) { (void)m; }
void rsx_live_draw_shutdown(void) {}

#if !defined(_WIN32)
/* Image overlay (trophy popup, boss rush timer): the D3D12 pass is Windows-only. */
void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{ (void)rgba; (void)w; (void)h; (void)cx; (void)bottom; (void)height; }
#endif

/* Referenced from shared runtime code compiled on every host (macOS, Linux):
 * keep positive no-op stubs here so the D3D12-first perf engine stays a
 * bounded follow-up instead of a half-migrated one. */
int  rsx_live_draw_ready(void) { return 0; }
void ps3_perf_note(const char* fmt, ...) { (void)fmt; }
void ps3_perf_watch_thread(const char* name) { (void)name; }
unsigned ps3_ld_frame_index(void) { return 0; }   /* the D3D12 engine's frame count: log tags only */
void ps3_perf_step_begin(void) {}
volatile int g_ps3_present_black;   /* DES_SKIP_INTRO's black window: D3D12 only, ignored here */
/* The overlays (Demon's Souls' boss rush timer): Linux with the Vulkan backend
 * (PS3RECOMP_RSX_VULKAN, a PUBLIC definition of this library) draws both in
 * rsx_vulkan_backend.c; macOS draws the image one in rsx_metal_backend.m.
 * Every other non-Windows build keeps these no-ops. */
#if !defined(PS3RECOMP_RSX_VULKAN) || defined(__APPLE__)
void ps3_overlay_set(int line, const char* text) { (void)line; (void)text; }
#endif
#if !defined(PS3RECOMP_RSX_VULKAN) && !defined(__APPLE__) && !(defined(_WIN32) && defined(PS3RECOMP_UWP))
void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{ (void)rgba; (void)w; (void)h; (void)cx; (void)bottom; (void)height; }
#endif
/*
 * ps3_thread_cpu_us: CPU time consumed by the calling thread, in microseconds.
 *
 * The POSIX branch used clock_gettime(CLOCK_THREAD_CPUTIME_ID), which the UCRT
 * does not have at all (neither the function nor the clock id). GetThreadTimes
 * is WINAPI_PARTITION_APP (processthreadsapi.h) and reports exactly that: user
 * plus kernel time for this thread, in FILETIME's 100 ns units.
 *
 * This block is the "no live-draw engine" branch, which UWP takes -- and UWP
 * has no <windows.h> here, so it is asked for explicitly.
 */
#ifdef PS3RECOMP_UWP
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <time.h>
#endif
unsigned long long ps3_thread_cpu_us(void)
{
#ifdef PS3RECOMP_UWP
    FILETIME create, exit_t, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &create, &exit_t, &kernel, &user))
        return 0;
    unsigned long long k = ((unsigned long long)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
    unsigned long long u = ((unsigned long long)user.dwHighDateTime) << 32 | user.dwLowDateTime;
    return (k + u) / 10ull;   /* 100 ns -> us */
#else
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t))
        return 0;
    return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)(t.tv_nsec / 1000);
#endif
}

#else /* _WIN32 */

#define _CRT_SECURE_NO_WARNINGS

#include "rsx_dispatch.h"
#include "rsx_fp_decompiler.h"
static unsigned long long g_ld_bind_white = 0, g_ld_bind_real = 0, g_ld_bind_surf = 0;
/* Set once PS1 VRAM actually holds a drawn frame (see the PS1_PC heartbeat).
 * Every surface dump before this is an early-boot snapshot of a framebuffer the
 * PS1 has not drawn into yet -- which is what made nonblack=0 look like a broken
 * pipeline when it was the correct reading of an empty source. */
static volatile long g_ld_ps1_vram_ready = 0;
#include "rsx_restart_cuts.h"
#include "rsx_vertex_compact.h"
#include "rsx_vp_decompiler.h"

#include <ctype.h>
#include <intrin.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(YZ_PERF_CLEAN) || defined(_MSC_VER)
#define LD_DIAG_ENABLED(name) 0
#else
/* Cached per call site: several of these sit on per-draw paths. */
#define LD_DIAG_ENABLED(name) ({ static int _ld_diag = -1; \
    if (_ld_diag < 0) _ld_diag = getenv(name) != NULL; _ld_diag; })
#endif
#include <string.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>   /* perf_thread_cpu */
#include <io.h>         /* _get_osfhandle: ld_plog_sync */
#include <initguid.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>   /* DXGI_FEATURE_PRESENT_ALLOW_TEARING (LD_ALLOW_TEARING) */
#include <dxgi1_6.h>   /* IDXGIFactory6::EnumAdapterByGpuPreference (fix 109) */
#include <d3dcompiler.h>
#include "rsx_vertex_formats.h"
#include "rsx_tex_pack.h"   /* texture dump / replace (NOTES fix 60) */
#include "rsx_texture_layout.h"   /* rsx_texture_cube_face_stride: full-chain, 128-byte aligned cube faces (fix 146) */
#include "rsx_post_fx.h"   /* the picture options (PS3_AA, PS3_SHARPEN, PS3_LUT, ...): ld_post_* */
#include "../../third_party/smaa/smaa_hlsl.h"   /* PS3_AA=smaa (MIT, third_party/smaa/LICENSE.txt) */
#include "../../third_party/smaa/AreaTex.h"
#include "../../third_party/smaa/SearchTex.h"
#include "ps3emu/thread_name.h"   /* names the render thread "rsx render" (fix 148) */
#include <sys/stat.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

/* Armed by the a010 AUTH repair only after its animation palette is resident. */
extern volatile LONG g_yz_a010_reference_camera_active;
/* Published when the Sunshine Orphanage AUTH root becomes live. */
extern volatile LONG g_yz_a010_root_active;
/* Opt-in headless gameplay-proof handshake, owned jointly with cellPad.c. */
extern volatile LONG g_yz_movement_proof_phase;
extern volatile unsigned long long g_yz_auto_start_tick;

/* ---------------------------------------------------------------------------
 * Engine state (module-static; single live RSX)
 * -----------------------------------------------------------------------*/

/* RTV slots reserved for the swap chain (the surface cache's RTVs follow them). How many buffers the
 * swap chain really has: ld_swap_count() -- 3 by default, LD_SWAP_COUNT=2 the old two (Demon's Souls
 * NOTES fix 58: with two, the next frame's submits queued behind a swap copy waiting for the display
 * after every catch-up pair). */
#define LD_SWAP_BUFFERS  3
static u32 ld_swap_count(void)
{
    static u32 n;
    if (!n) { const char* e = getenv("LD_SWAP_COUNT"); n = (e && *e == '2') ? 2 : 3; }
    return n;
}
/* Frame queue cap (Demon's Souls NOTES fix 134). With vsync presents the swap chain held up to 2 frames behind
 * the one on screen, and its depth changed with every catch-up burst (missed vblank ticks fired back to back
 * after a long frame): each change was a slip between game time and screen time, and 2 queued frames meant
 * 41-49 ms from present to screen. LD_FRAME_LATENCY=<1..3>: a frame-latency waitable swap chain with that many
 * frames; before a vsync Present the drain thread waits until the queue has room, so a burst's second frame goes
 * out one refresh later instead of queuing. Uncapped / tearing presents never wait. OFF by default (0): the wait
 * runs on the thread that also ticks the guest clock, and on a plain full-screen flip (fix 135) it held a frame
 * a whole extra refresh every ~2.4 s. The "lat" / "slip" perf notes below are always on. */
static HANDLE g_ld_latency_wait;
static int ld_frame_latency(void)
{
    static int n = -1;
    if (n < 0) { const char* e = getenv("LD_FRAME_LATENCY"); n = e ? atoi(e) : 0; if (n < 0 || n > 3) n = 0; }
    return n;
}
#define MAX_SURFACES     64
#define MAX_TEXTURES     1024
#define MAX_RETIRED_TEXTURES 4096
#define MAX_VTEX         64
#define MAX_SAMPLERS     128
/*
 * A full live boot carries shader pairs from startup movies, menus, and AUTH
 * into the orphanage.  The old 256-entry cap was already exhausted there,
 * causing 155/328 sampled a010 groups to return NULL from get_pso().  The
 * one-frame reference alone uses 197 pairs.  A full visible boot through
 * orphanage and into Akiyama measured 2,296 distinct requested PSO keys before
 * the first presentation stall, so use the next power of two with headroom.
 */
#define MAX_PSOS         8192
#define FORMER_MAX_SHADER_BLOBS 2048
#define MAX_SHADER_BLOBS 8192
#define MAX_REJECTED_PSO_KEYS 8192
#define UPLOAD_SIZE      (64u * 1024 * 1024)
#define SHADER_DISK_CACHE_MAGIC   0x43535A59u /* "YZSC" */
/* v2: OP_KIL now emits discard (was a dropped TODO) â€” cached v1 pixel
 * shaders would silently keep the old no-discard codegen. */
/* v3: source precision modifiers (clamp/saturate on fragment operands) are now emitted. */
#define SHADER_DISK_CACHE_VERSION 3u
#define SHADER_DISK_CACHE_MAX_BLOB (4u * 1024u * 1024u)

#define SRV_WHITE        0
#define SRV_SURFACE_BASE 1
#define SRV_ZDEPTH_BASE  (SRV_SURFACE_BASE + MAX_SURFACES)
#define SRV_TEXTURE_BASE (SRV_ZDEPTH_BASE + MAX_SURFACES)
#define SRV_VTEX_BASE    (SRV_TEXTURE_BASE + MAX_TEXTURES)
#define SRV_HEAP_SLOTS   (SRV_VTEX_BASE + MAX_VTEX)
#define SRV_DEPTH_SOURCE_BASE SRV_HEAP_SLOTS
#define UAV_ZDEPTH_BASE   (SRV_DEPTH_SOURCE_BASE + MAX_SURFACES)
/* Per-surface copy a draw samples when it reads its own render target. */
#define SRV_FEEDBACK_BASE (UAV_ZDEPTH_BASE + MAX_SURFACES)
/* Top-left windows of a surface for smaller textures that alias it (see surface_window). */
#define LD_SWIN_PER       2
#define SRV_SURF_WIN_BASE (SRV_FEEDBACK_BASE + MAX_SURFACES)
/* A zeta's depth repacked as RSX D24S8 bytes in an RGBA8 texture, for colour-format reads of it (zdepth_argb). */
#define SRV_ZARGB_BASE    (SRV_SURF_WIN_BASE + MAX_SURFACES * LD_SWIN_PER)
#define UAV_ZARGB_BASE    (SRV_ZARGB_BASE + MAX_SURFACES)
#define SRV_OVERLAY        (UAV_ZARGB_BASE + MAX_SURFACES)   /* the image overlay's texture (ps3_overlay_image) */
/* The picture options' textures (rsx_post_fx.h, ld_post_*): FXAA's output, the filter pass's output, the LUT. */
#define SRV_POST_A         (SRV_OVERLAY + 1)
#define SRV_POST_B         (SRV_OVERLAY + 2)
#define SRV_POST_LUT       (SRV_OVERLAY + 3)
#define SRV_POST_EDGES     (SRV_OVERLAY + 4)   /* PS3_AA=smaa: its edges, weights and two lookup textures */
#define SRV_POST_WEIGHTS   (SRV_OVERLAY + 5)
#define SRV_POST_AREA      (SRV_OVERLAY + 6)
#define SRV_POST_SEARCH    (SRV_OVERLAY + 7)
#define SRV_CPU_HEAP_SLOTS (SRV_POST_SEARCH + 1)
#define SRV_TABLE_SIZE   16
#define LD_PRES_TABLES   4   /* the scaled present's own tables after the ring (ld_present_table) */
#define LD_PRES_TABLE0   SRV_RING_TABLES
#define SRV_OVI_TABLE    (SRV_RING_TABLES + LD_PRES_TABLES)   /* the image overlay's own table, after the present's */
#define LD_POST_TABLES   16  /* the picture options' own tables (up to 4 a frame), after the overlay's, used in turn */
#define SRV_POST_TABLE0  (SRV_OVI_TABLE + 1)
#define SRV_RING_TABLES  4096

#define SMP_DEFAULT      0
#define SMP_CACHE_SLOTS  MAX_SAMPLERS
#define SMP_TABLE_SIZE   16
/* A shader-visible SAMPLER heap is hard-capped at 2048 descriptors by D3D12
 * (D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE). SMP_RING_TABLES*SMP_TABLE_SIZE
 * must stay <= 2048, else CreateDescriptorHeap fails. Identical sampler
 * tables share entries, so this is 128 unique tables between GPU flushes. */
#define SMP_RING_TABLES  128

#define CB_BLOCK_BYTES   ((512 + 2) * 16)
#define CB_BLOCK_ALIGNED ((CB_BLOCK_BYTES + 255) & ~255u)
#define CB_RING_BYTES    (CB_BLOCK_ALIGNED * SRV_RING_TABLES)
#define PS_CB_RING_BYTES CB_RING_BYTES
#define LD_VARIANT_SET_CAPACITY (MAX_SHADER_BLOBS * 2u)

#define VERT_STRIDE      (16 * 4 * 4)   /* 16 attrs * float4                  */
#define VERT_BUFFER_SIZE (256u * 1024u * 1024u)
#define INDEX_BUFFER_SIZE (64u * 1024u * 1024u)
#define LD_INVALID_SURFACE 0xFFFFFFFFu

/* gcm texture format bytes (mirror rsx_dispatch.h) */
#define TEX_FMT_B8         0x81
#define TEX_FMT_A1R5G5B5   0x82
#define TEX_FMT_A4R4G4B4   0x83
#define TEX_FMT_R5G6B5     0x84
#define TEX_FMT_A8R8G8B8   0x85
#define TEX_FMT_DXT1       0x86
#define TEX_FMT_DXT23      0x87
#define TEX_FMT_DXT45      0x88
#define TEX_FMT_G8B8       0x8B
#define TEX_FMT_DEPTH24_D8 0x90
#define TEX_FMT_LINEAR     0x20
#define TEX_FMT_UNNORM     0x40
#define TEX_FMT_BASE_MASK  0x9F
#define TEX_FMT_D8R8G8B8   0x9E
/* The base format a texture decodes as. D8R8G8B8 has A8R8G8B8's layout (the
 * D3D12/Vulkan backends map both to B8G8R8A8), but nothing here knew it: the
 * span came out 0, the decode failed and the draw bound the white fallback.
 * Demon's Souls draws its light-glare sprites from 64x64 D8R8G8B8 textures, so
 * every glare became a solid quad in its vertex colour -- the big white,
 * salmon and green rectangles in the Nexus and its intro cutscenes (NOTES
 * fix 35). */
static inline u32 ld_tex_base_fmt(u32 format)
{
    const u32 base = format & TEX_FMT_BASE_MASK & ~(u32)TEX_FMT_UNNORM;
    return base == TEX_FMT_D8R8G8B8 ? TEX_FMT_A8R8G8B8 : base;
}

typedef struct {
    u32 location, offset;
    ID3D12Resource* tex;
    u32 w, h;                 /* guest size: the key and every guest-side comparison */
    u32 sq;                   /* resolution scale in quarters (4 = 1x, 6 = 1.5x): the resource is
                               * ld_sd(w, sq) x ld_sd(h, sq) (ld_surface_scale) */
    DXGI_FORMAT fmt;
    ID3D12Resource* fb_tex;   /* feedback copy, see surface_feedback_srv */
    u32 pitch;                /* guest row pitch of colour target 0 (bytes), 0 = unknown */
    /* Top-left windows of the surface for smaller aliasing textures (see surface_window). */
    struct { ID3D12Resource* tex; ID3D12Resource* src; u32 w, h, wgen, used; } swin[LD_SWIN_PER];
    u32 swin_wgen;            /* bumped by every write into the surface; a window older than it is recopied */
    u32 used_frame;           /* last frame bound as a target or sampled (surface_get's eviction) */
    u32 target_frame;         /* 1 + last frame a draw rendered into it, 0 = never (fix 128) */
#if !defined(YZ_PERF_CLEAN)
    u32 resource_serial;
    u32 last_write_generation;
    u32 last_write_kind;
    u32 last_create_generation;
    u32 last_draw_generation;
    u32 last_clear_generation;
    u32 last_copy_generation;
    u32 last_blit_generation;
    u32 last_resolve_generation;
    u32 last_other_generation;
    u32 last_guest_blit_generation;
    u32 last_present_copy_generation;
#endif
} surface_t;
typedef struct {
    u32 location, offset, pitch, width, height;
    int valid;
    int resolve_src;   /* surface slot + 1 a scaled blit resolves into this buffer; 0 = none */
} display_buffer_t;
typedef struct {
    u32 location, offset;
    ID3D12Resource* tex;
    ID3D12Resource* snapshot;
    u32 w, h;                 /* guest units, like snapshot_w/h and argb_w/h */
    u32 sq;                   /* resolution scale (quarters) of the backing, snapshot and argb resources */
    u32 snapshot_w, snapshot_h;
    D3D12_RESOURCE_STATES snapshot_state;
    int cleared;
    int had_write;
    int snapshot_valid;
    ID3D12Resource* argb;     /* zdepth_argb: depth as A8R8G8B8 bytes */
    u32 argb_w, argb_h;
    int argb_valid;
    u64 draws;
    u64 depth_test_draws;
    u64 depth_write_draws;
    u64 depth_both_draws;
    int reject_logged;
} zdepth_t;
typedef struct {
    u32 location, offset, format, width, height, pitch, remap;
    u32 cubemap;
    ID3D12Resource* tex;
    u64 content_hash;
    u32 last_hash_frame;
    u64 last_use_serial;
    u64 sample_hash;    /* texture_sample_hash at the last full hash */
    u32 stable;         /* consecutive full hashes that found no change */
    int tp_idx;         /* texture pack slot (rsx_tex_pack.h) when tp_state != 0 */
    u8  tp_state;       /* 0 none, 1 replacement still loading, 2 tex IS the replacement */
    u8  refreshes;      /* content changes since it last held still (saturating); dumps stop after 2 */
    u8  tp_lod;         /* tp_state 2: log2(replacement width / guest width), see sampler_slot_tp */
    u8  rearms;         /* times refreshes was reset for new art (saturating; dumps re-arm at most 8 times) */
    u8  kbm_shown;      /* the icon set it is set up for: 0 = PS3 art, 1 = keyboard / mouse, 2 = Xbox (fix 163) */
    int kbm_idx;        /* texture pack slot of its keyboard / mouse icons (<dir>\kbm), -1 none (fix 91) */
    int xbox_idx;       /* texture pack slot of its Xbox button icons (<dir>\xbox), -1 none (fix 163) */
} texcache_t;
typedef struct {
    u32 location, offset, format, width, height, pitch;
    ID3D12Resource* tex;
    u64 content_hash;
    u32 last_hash_frame;
} vtexcache_t;
struct ld_pso_job;
typedef struct { u64 key; ID3D12PipelineState* pso; struct ld_pso_job* job; } psocache_t;   /* job: being built (fix 62) */
typedef struct {
    u64 hash;
    u32 source_length;
    char* source;
    ID3DBlob* blob;
} shader_blob_t;
typedef struct {
    shader_blob_t entries[MAX_SHADER_BLOBS];
    u32 count;
    u64 retained_source_bytes;
    u64 retained_blob_bytes;
} shader_blob_cache_t;
typedef struct {
    u32 magic;
    u32 version;
    u32 stage;
    u32 source_length;
    u32 blob_length;
    u32 reserved;
    u64 source_hash;
} shader_disk_cache_header;

typedef struct {
    int              enabled;    /* RSX_DRAW resolved                     */
    int              ready;      /* device + resources up                    */

    ID3D12Device*              dev;
    ID3D12CommandQueue*        queue;
    ID3D12CommandAllocator*    alloc;
    ID3D12GraphicsCommandList* list;
    ID3D12Fence*               fence;
    HANDLE                     fence_event;
    u64                        fence_value;

    IDXGISwapChain3*           swap;
    ID3D12Resource*            backbuf[LD_SWAP_BUFFERS];
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_step;

    surface_t                  surfaces[MAX_SURFACES];
    u32                        n_surfaces;
    display_buffer_t           display_buffers[8];

    ID3D12DescriptorHeap*      dsv_heap;
    u32                        dsv_step;
    ID3D12Resource*            depth;
    int                        depth_cleared;
    zdepth_t                   zdepths[MAX_SURFACES];
    u32                        n_zdepths;

    ID3D12DescriptorHeap*      srv_cpu_heap;
    ID3D12DescriptorHeap*      srv_heap;
    u32                        srv_step, srv_ring_used;
    ID3D12Resource*            white_tex;
    texcache_t                 textures[MAX_TEXTURES];
    u32                        n_textures;
    vtexcache_t                vtex[MAX_VTEX];
    u32                        n_vtex;
    ID3D12Resource*            retired_textures[MAX_RETIRED_TEXTURES];
    u32                        n_retired_textures;
    ID3D12Resource*            upload;
    u8*                        upload_mapped;
    u32                        upload_used;

    /* Optional host-movie UI compositor. The guest keeps rendering captions
     * into its ordinary offscreen surface. Each guest flip reads back the
     * latest sparse overlay for blending over each 30 Hz host movie frame. */
    ID3D12Resource*            movie_upload;
    u8*                        movie_upload_mapped;
    ID3D12Resource*            movie_overlay_readback;
    u8*                        movie_overlay_rgba;
    u8*                        movie_overlay_mask;
    u32                        movie_overlay_pitch;
    int                        movie_overlay_valid;
    u64                        movie_overlay_frames;

    ID3D12DescriptorHeap*      smp_cpu_heap;
    /* fix 116: the heaps' start handles, read once after they are created (a heap's start never
     * changes; memset(&g) clears these with the heaps). Used by srv_cpu / smp_cpu / srv_table /
     * sampler_table, which asked the heap on every call (~20 COM calls per draw). */
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu_start, srv_heap_cpu_start, smp_cpu_start, smp_heap_cpu_start;
    D3D12_GPU_DESCRIPTOR_HANDLE srv_heap_gpu_start, smp_heap_gpu_start;
    ID3D12DescriptorHeap*      smp_heap;
    u32                        smp_step, smp_ring_used;
    u32                        smp_ring_slots[SMP_RING_TABLES][SMP_TABLE_SIZE];
    u64                        smp_keys[SMP_CACHE_SLOTS];
    u32                        n_samplers;

    ID3D12RootSignature*       rootsig_x;
    ID3D12RootSignature*       depth_snapshot_rootsig;
    ID3D12PipelineState*       depth_snapshot_pso;
    ID3D12PipelineState*       depth_argb_pso;
    ID3D12RootSignature*       downsample_rootsig;
    ID3D12PipelineState*       downsample_pso[4];
    DXGI_FORMAT                downsample_fmt[4];
    psocache_t                 psos[MAX_PSOS];
    u32                        n_psos;
    u32                        pso_index[2 * MAX_PSOS];   /* fix 115: psos slot + 1 by key hash, 0 = empty */
    shader_blob_cache_t        vs_blobs;
    shader_blob_cache_t        ps_blobs;

    ID3D12Resource*            cb;
    u8*                        cb_mapped;
    u32                        cb_used;

    /* Separate transient b1 arena for buffered fragment constants. It uses
     * the existing constant-buffer ring budget rather than changing any
     * texture or vertex upload-ring capacity. */
    ID3D12Resource*            ps_cb;
    u8*                        ps_cb_mapped;
    u32                        ps_cb_used;
    rsx_fp_constant_block      fp_constants;
    float                      fp_alpha_ref;
    char                       fp_constant_mode;

    ID3D12Resource*            vb;
    u8*                        vb_mapped;
    u32                        vb_used;
    ID3D12Resource*            ib;
    u32*                       ib_mapped;
    u32                        ib_used;

    u32                        width, height;
    rsx_live_guest_ptr_fn      guest_ptr;
    void*                      guest_user;

    rsx_dispatch               rsx;
    /*
     * Startup-selected Stage-1 isolation mode.  The hot draw path only reads
     * these bits; environment parsing is completed once in init.
     *
     * L = legacy
     * H = hoisted descriptor/base fetch
     * M = H + masked shader signature/input layout
     * C = M + compact payload/stride
     */
    u32                        vertex_features;
    char                       vertex_mode;
    char                       vertex_diag_dir[MAX_PATH];
    /* fix 118: graphics state sink_end_impl last recorded on g.list (see ld_gfx_begin). */
    u64                        gfx_epoch;   /* bumped by every non-draw path that sets state on g.list */
    struct {
        u64 fence, epoch;
        ID3D12PipelineState* pso;
        ID3D12RootSignature* rs;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv[4], dsv;
        ID3D12Resource* rt_res[4];
        ID3D12Resource* ds_res;
        u32 rt_set, n_rt, have_dsv, heaps_set, smp_set, vp_set, sc_set, ref_set, topo_set, stencil_ref;
        UINT64 smp_tbl;
        D3D12_VIEWPORT vp;
        D3D12_RECT sc;
    } gs;
} ld_state;

static ld_state g;

#define LD_VERTEX_HOIST_FETCH       (1u << 0)
#define LD_VERTEX_MASK_SIGNATURE    (1u << 1)
#define LD_VERTEX_COMPACT_PAYLOAD   (1u << 2)

static int ld_vertex_hoist_fetch(void)
{
    return (g.vertex_features & LD_VERTEX_HOIST_FETCH) != 0;
}

static int ld_vertex_mask_signature(void)
{
    return (g.vertex_features & LD_VERTEX_MASK_SIGNATURE) != 0;
}

static int ld_vertex_compact_payload(void)
{
    return (g.vertex_features & LD_VERTEX_COMPACT_PAYLOAD) != 0;
}

static const char* ld_vertex_mode_name(void)
{
    switch (g.vertex_mode) {
    case 'H': return "H-hoist";
    case 'M': return "M-mask";
    case 'C': return "C-compact";
    default:  return "L-legacy";
    }
}

static int ld_fp_constants_buffered(void)
{
    return g.fp_constant_mode == 'B';
}

static const char* ld_fp_constant_mode_name(void)
{
    return ld_fp_constants_buffered() ? "buffered" : "literal";
}

static int g_ld_dred_dumped = 0;
static u32 g_ld_frames = 0;
static ID3D12InfoQueue* g_ld_info_queue = NULL;
static int g_ld_debug_layer_enabled = 0;

typedef struct {
    int valid;
    u64 key;
    u64 vp_hash;
    u32 vp_start, vp_instrs;
    u32 fp_location, fp_offset, fp_size, fp_control;
    u32 cube_mask, vtex_mask, txl_mask;
    u32 input_mask, input_stride;
    u32 packed_offsets;
} ld_pso_metadata;

static ld_pso_metadata g_ld_current_pso;
static u64 g_ld_flip_requested = 0;
static u64 g_ld_flip_consumed = 0;
static u32 g_ld_last_requested_buffer = UINT32_MAX;
static u32 g_ld_last_consumed_buffer = UINT32_MAX;
static u32 g_ld_last_present_target = UINT32_MAX;
static u64 g_ld_last_dump_fingerprint = 0;
#if !defined(YZ_PERF_CLEAN)
static u32 g_ld_surface_generation = 0;
static u32 g_ld_surface_resource_serial = 0;
static u32 g_ld_guest_blit_generation = 0;
static u32 g_ld_present_copy_generation = 0;
static u64 g_ld_vertex_constant_ring_recycles = 0;
static u32 g_ld_frame_vertex_constant_ring_recycles = 0;
static u32 g_ld_fifo_get = 0;
static u32 g_ld_fifo_put = 0;
static volatile LONG g_ld_diag_post_movie_pending = 0;
static volatile LONG g_ld_diag_post_movie_presents = 0;

enum {
    LD_SURFACE_WRITE_NONE = 0,
    LD_SURFACE_WRITE_CREATE = 1,
    LD_SURFACE_WRITE_DRAW = 2,
    LD_SURFACE_WRITE_CLEAR = 3,
    LD_SURFACE_WRITE_COPY = 4,
    LD_SURFACE_WRITE_BLIT = 5,
    LD_SURFACE_WRITE_RESOLVE = 6,
    LD_SURFACE_WRITE_OTHER = 7
};

static u32 g_ld_last_draw_target = 0xFFFFFFFFu;   /* the early write-back's "drawing moved on" test */
static void ld_surface_note_write(u32 target, u32 kind)
{
    if (target >= MAX_SURFACES)
        return;
    if (kind == LD_SURFACE_WRITE_DRAW) g_ld_last_draw_target = target;
    surface_t* surface = &g.surfaces[target];
    const u32 generation = ++g_ld_surface_generation;
    surface->swin_wgen++;
    surface->last_write_generation = generation;
    surface->last_write_kind = kind;
    switch (kind) {
    case LD_SURFACE_WRITE_CREATE:
        surface->last_create_generation = generation;
        break;
    case LD_SURFACE_WRITE_DRAW:
        surface->last_draw_generation = generation;
        break;
    case LD_SURFACE_WRITE_CLEAR:
        surface->last_clear_generation = generation;
        break;
    case LD_SURFACE_WRITE_COPY:
        surface->last_copy_generation = generation;
        break;
    case LD_SURFACE_WRITE_BLIT:
        surface->last_blit_generation = generation;
        break;
    case LD_SURFACE_WRITE_RESOLVE:
        surface->last_resolve_generation = generation;
        break;
    default:
        surface->last_other_generation = generation;
        break;
    }
}
#else
#define ld_surface_note_write(target, kind) \
    do { if ((target) < MAX_SURFACES) g.surfaces[(target)].swin_wgen++; } while (0)
#endif

#define LD_LAYOUT_CACHE_CAP 256u
typedef struct {
    int valid;
    rsx_vertex_layout_plan plan;
} ld_layout_cache_entry;

static ld_layout_cache_entry g_ld_layout_cache[LD_LAYOUT_CACHE_CAP];
static u32 g_ld_layout_cache_count = 0;

static void ld_layout_plan_get(u32 mask, rsx_vertex_layout_plan* out)
{
    mask &= 0xFFFFu;
    for (u32 i = 0; i < g_ld_layout_cache_count; i++) {
        if (g_ld_layout_cache[i].valid &&
            g_ld_layout_cache[i].plan.mask == mask) {
            *out = g_ld_layout_cache[i].plan;
            return;
        }
    }
    rsx_vertex_layout_plan_init(out, mask);
    if (g_ld_layout_cache_count < LD_LAYOUT_CACHE_CAP) {
        ld_layout_cache_entry* entry =
            &g_ld_layout_cache[g_ld_layout_cache_count++];
        entry->valid = 1;
        entry->plan = *out;
    }
}

#define LD_RECENT_DRAW_CAP 128u
typedef struct {
    u64 serial;
    u64 pso_key;
    u32 frame;
    u32 vp_start, vp_instrs;
    u32 fp_location, fp_offset, fp_size, fp_control;
    u32 cube_mask, vtex_mask, txl_mask, texture_mask;
    u32 primitive, vertices, target, zslot;
    u32 clip_x, clip_y, clip_w, clip_h;
    u32 srv_ring_used, sampler_ring_used, cb_used, vb_used;
    /* fix 116: the descriptor slots themselves; descriptor_signature (their FNV-1a, which only this
     * dump prints) is computed when the dump runs instead of on every draw. */
    u32 has_vtex;
    u32 desc_slots[SRV_TABLE_SIZE], desc_smp[SMP_TABLE_SIZE], desc_vtex[SRV_TABLE_SIZE];
} ld_recent_draw;

static ld_recent_draw g_ld_recent_draws[LD_RECENT_DRAW_CAP];
static u64 g_ld_recent_draw_total = 0;

/*
 * Isolated pre-cleanup benchmark measurement. Record only successful
 * swap-chain presents: one QPC call and fixed-ring stores, with no allocation,
 * configuration lookup, sorting, or logging in the presentation path.
 */
#define LD_PRESENT_RING_CAP 16384u
typedef struct {
    u64 present_id;
    u32 guest_frame;
    LONGLONG qpc;
    u64 process_kernel_100ns;
    u64 process_user_100ns;
    u64 present_thread_kernel_100ns;
    u64 present_thread_user_100ns;
    u32 present_thread_id;
} ld_present_sample;
static ld_present_sample g_ld_present_ring[LD_PRESENT_RING_CAP];
static u64 g_ld_present_total = 0;
static LONGLONG g_ld_qpc_frequency = 0;
static int g_ld_present_dumped = 0;
static int g_ld_schedule_diag = 0;
#if defined(YZ_PPU_SAMPLE)
static HANDLE g_ld_present_thread_handle = NULL;
#endif

static void ld_present_measure_dump(void);
#if defined(YZ_PERF_PROFILE)
extern void spu_perf_window_begin(u32 guest_frame);
extern void spu_perf_window_dump(u32 guest_frame);
extern void spu_perf_frame_sample_record(u32 guest_frame);
extern void spu_perf_frame_sample_dump(u32 guest_start, u32 guest_end);
#endif
#if defined(YZ_PPU_SAMPLE)
extern void yz_ppu_perf_window_begin(u32 guest_frame);
extern void yz_ppu_perf_window_dump(u32 guest_frame);
#endif

static void ld_present_measure_init(void)
{
    LARGE_INTEGER frequency;
    memset(g_ld_present_ring, 0, sizeof(g_ld_present_ring));
    g_ld_present_total = 0;
    g_ld_present_dumped = 0;
    g_ld_schedule_diag = getenv("RSX_SCHEDULE_DIAG") != NULL;
    if (QueryPerformanceFrequency(&frequency))
        g_ld_qpc_frequency = frequency.QuadPart;
    else
        g_ld_qpc_frequency = 0;
}

static void ld_present_measure_record(u32 guest_frame)
{
#if defined(YZ_PPU_SAMPLE)
    if (!g_ld_present_thread_handle) {
        HANDLE duplicate = NULL;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                            GetCurrentProcess(), &duplicate, 0, FALSE,
                            DUPLICATE_SAME_ACCESS)) {
            HANDLE previous = (HANDLE)InterlockedCompareExchangePointer(
                (PVOID volatile*)&g_ld_present_thread_handle, duplicate, NULL);
            if (previous)
                CloseHandle(duplicate);
        }
    }
#endif
    LARGE_INTEGER now;
    if (!QueryPerformanceCounter(&now))
        return;
    const u64 present_id = g_ld_present_total + 1u;
    ld_present_sample* sample =
        &g_ld_present_ring[(present_id - 1u) & (LD_PRESENT_RING_CAP - 1u)];
    sample->present_id = present_id;
    sample->guest_frame = guest_frame;
    sample->qpc = now.QuadPart;
    if (g_ld_schedule_diag) {
        FILETIME creation = {0}, exit = {0}, kernel = {0}, user = {0};
        ULARGE_INTEGER value;
        if (GetProcessTimes(GetCurrentProcess(), &creation, &exit,
                            &kernel, &user)) {
            value.LowPart = kernel.dwLowDateTime;
            value.HighPart = kernel.dwHighDateTime;
            sample->process_kernel_100ns = value.QuadPart;
            value.LowPart = user.dwLowDateTime;
            value.HighPart = user.dwHighDateTime;
            sample->process_user_100ns = value.QuadPart;
        }
        if (GetThreadTimes(GetCurrentThread(), &creation, &exit,
                           &kernel, &user)) {
            value.LowPart = kernel.dwLowDateTime;
            value.HighPart = kernel.dwHighDateTime;
            sample->present_thread_kernel_100ns = value.QuadPart;
            value.LowPart = user.dwLowDateTime;
            value.HighPart = user.dwHighDateTime;
            sample->present_thread_user_100ns = value.QuadPart;
        }
        sample->present_thread_id = GetCurrentThreadId();
    }
    g_ld_present_total = present_id;
#if defined(YZ_PPU_SAMPLE)
    {
        static int sample_present = -1;
        static u32 sample_start = 1578u;
        static u32 sample_end = 2178u;
        if (sample_present < 0) {
            sample_present =
                getenv("PPU_SAMPLE_RUN") != NULL &&
                getenv("PPU_SAMPLE_PRESENT") != NULL;
            const char* start_text = getenv("PPU_SAMPLE_START");
            const char* frames_text = getenv("PPU_SAMPLE_FRAMES");
            if (start_text) {
                const unsigned long parsed = strtoul(start_text, NULL, 0);
                if (parsed <= UINT32_MAX)
                    sample_start = (u32)parsed;
            }
            if (frames_text) {
                unsigned long parsed = strtoul(frames_text, NULL, 0);
                if (parsed < 4u) parsed = 4u;
                if (parsed > 600u) parsed = 600u;
                sample_end = sample_start + (u32)parsed;
            }
        }
        const int game_present = guest_frame == g_ld_frames + 1u;
#if defined(YZ_PERF_PROFILE)
        if (sample_present && game_present &&
            guest_frame >= sample_start && guest_frame <= sample_end)
            spu_perf_frame_sample_record(guest_frame);
#endif
        if (sample_present && game_present && guest_frame == sample_start)
            yz_ppu_perf_window_begin(guest_frame);
        else if (sample_present && game_present && guest_frame == sample_end) {
            yz_ppu_perf_window_dump(guest_frame);
#if defined(YZ_PERF_PROFILE)
            spu_perf_frame_sample_dump(sample_start, sample_end);
#endif
        }
    }
#endif
#if defined(YZ_PERF_PROFILE)
    if (guest_frame == 1578u)
        spu_perf_window_begin(guest_frame);
    else if (guest_frame == 1582u)
        spu_perf_window_dump(guest_frame);
#endif
    /*
     * The controlled A010 benchmark ends at guest frame 2293.  Flush the
     * already-recorded fixed ring exactly at that endpoint so an unrelated
     * host-window teardown cannot truncate the authoritative raw samples.
     * This is outside the measured timestamp operation and runs once.
     */
    if (guest_frame == 2293u)
        ld_present_measure_dump();
}

static void ld_present_measure_dump(void)
{
    if (g_ld_present_dumped || g_ld_present_total == 0 ||
        g_ld_qpc_frequency <= 0)
        return;
    g_ld_present_dumped = 1;

    char path[256];
    snprintf(path, sizeof(path), "scratch\\present_qpc_%lu.csv",
             (unsigned long)GetCurrentProcessId());
    FILE* f = fopen(path, "wb");
    if (!f)
        return;

    fprintf(f, "# qpc_frequency=%lld\n", g_ld_qpc_frequency);
    if (g_ld_schedule_diag) {
        fprintf(f, "present_id,guest_frame,qpc,process_kernel_100ns,"
                   "process_user_100ns,present_thread_kernel_100ns,"
                   "present_thread_user_100ns,present_thread_id\n");
    } else {
        fprintf(f, "present_id,guest_frame,qpc\n");
    }
    const u64 first =
        g_ld_present_total > LD_PRESENT_RING_CAP
            ? g_ld_present_total - LD_PRESENT_RING_CAP + 1u : 1u;
    for (u64 present_id = first; present_id <= g_ld_present_total;
         ++present_id) {
        const ld_present_sample* sample =
            &g_ld_present_ring[(present_id - 1u) &
                               (LD_PRESENT_RING_CAP - 1u)];
        if (sample->present_id == present_id) {
            if (g_ld_schedule_diag) {
                fprintf(f, "%llu,%u,%lld,%llu,%llu,%llu,%llu,%u\n",
                        (unsigned long long)sample->present_id,
                        sample->guest_frame, sample->qpc,
                        (unsigned long long)sample->process_kernel_100ns,
                        (unsigned long long)sample->process_user_100ns,
                        (unsigned long long)sample->present_thread_kernel_100ns,
                        (unsigned long long)sample->present_thread_user_100ns,
                        sample->present_thread_id);
            } else {
                fprintf(f, "%llu,%u,%lld\n",
                        (unsigned long long)sample->present_id,
                        sample->guest_frame, sample->qpc);
            }
        }
    }
    fclose(f);
    fprintf(stderr,
            "[present-qpc] preserved %llu successful presents at %lld Hz in %s\n",
            (unsigned long long)(g_ld_present_total - first + 1u),
            g_ld_qpc_frequency, path);
}

static u64 g_ld_texture_cache_full = 0;
static u64 g_ld_texture_use_serial = 0;

static const char* ld_d3d_severity_name(D3D12_MESSAGE_SEVERITY severity)
{
    switch (severity) {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "corruption";
        case D3D12_MESSAGE_SEVERITY_ERROR: return "error";
        case D3D12_MESSAGE_SEVERITY_WARNING: return "warning";
        case D3D12_MESSAGE_SEVERITY_INFO: return "info";
        default: return "message";
    }
}

static void ld_drain_info_queue(const char* where)
{
    if (!g_ld_info_queue) return;
    const u64 count =
        g_ld_info_queue->lpVtbl->GetNumStoredMessages(g_ld_info_queue);
    for (u64 i = 0; i < count; i++) {
        SIZE_T bytes = 0;
        if (FAILED(g_ld_info_queue->lpVtbl->GetMessage(
                g_ld_info_queue, i, NULL, &bytes)) ||
            !bytes || bytes > 1024u * 1024u)
            continue;
        D3D12_MESSAGE* message = (D3D12_MESSAGE*)malloc(bytes);
        if (!message) break;
        if (SUCCEEDED(g_ld_info_queue->lpVtbl->GetMessage(
                g_ld_info_queue, i, message, &bytes))) {
            fprintf(stderr,
                    "[d3d-debug] where=%s frame=%u severity=%s id=%u %s\n",
                    where, g_ld_frames,
                    ld_d3d_severity_name(message->Severity),
                    (unsigned)message->ID,
                    message->pDescription
                        ? message->pDescription : "<no description>");
        }
        free(message);
    }
    if (count)
        g_ld_info_queue->lpVtbl->ClearStoredMessages(g_ld_info_queue);
}

static u64 fnv1a(const void* data, u32 n, u64 h);   /* fix 116: used by the dump below */
static void ld_dump_recent_draws(void)
{
    const u64 first =
        g_ld_recent_draw_total > LD_RECENT_DRAW_CAP
            ? g_ld_recent_draw_total - LD_RECENT_DRAW_CAP + 1u : 1u;
    fprintf(stderr,
            "[draw-history] total=%llu retained=%llu..%llu\n",
            (unsigned long long)g_ld_recent_draw_total,
            (unsigned long long)first,
            (unsigned long long)g_ld_recent_draw_total);
    for (u64 serial = first; serial <= g_ld_recent_draw_total; serial++) {
        const ld_recent_draw* draw =
            &g_ld_recent_draws[(serial - 1u) & (LD_RECENT_DRAW_CAP - 1u)];
        if (draw->serial != serial) continue;
        u64 descriptor_signature = fnv1a(draw->desc_slots, sizeof(draw->desc_slots), 1469598103934665603ull);
        descriptor_signature = fnv1a(draw->desc_smp, sizeof(draw->desc_smp), descriptor_signature);
        if (draw->has_vtex)
            descriptor_signature = fnv1a(draw->desc_vtex, sizeof(draw->desc_vtex), descriptor_signature);
        fprintf(stderr,
                "[draw-history] serial=%llu frame=%u key=%016llX "
                "vp=%u+%u fp=%u:0x%X+%u ctrl=0x%X "
                "mask{tex=%04X cube=%04X vtex=%04X txl=%04X} "
                "prim=%u verts=%u target=%u z=%u "
                "clip=%u,%u %ux%u desc=%016llX "
                "ring{srv=%u smp=%u cb=%u vb=%u}\n",
                (unsigned long long)draw->serial, draw->frame,
                (unsigned long long)draw->pso_key,
                draw->vp_start, draw->vp_instrs,
                draw->fp_location, draw->fp_offset, draw->fp_size,
                draw->fp_control, draw->texture_mask, draw->cube_mask,
                draw->vtex_mask, draw->txl_mask, draw->primitive,
                draw->vertices, draw->target, draw->zslot,
                draw->clip_x, draw->clip_y, draw->clip_w, draw->clip_h,
                (unsigned long long)descriptor_signature,
                draw->srv_ring_used, draw->sampler_ring_used,
                draw->cb_used, draw->vb_used);
    }
}

static const char* ld_dred_op_name(D3D12_AUTO_BREADCRUMB_OP op)
{
    switch (op) {
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRTV";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDSV";
        case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
        case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
        case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
        default: return "other";
    }
}

static void ld_enable_dred(void)
{
    ID3D12DeviceRemovedExtendedDataSettings* settings = NULL;
    const HRESULT hr = D3D12GetDebugInterface(
        &IID_ID3D12DeviceRemovedExtendedDataSettings, (void**)&settings);
    if (FAILED(hr) || !settings) {
        fprintf(stderr, "[dred] settings unavailable hr=0x%08lX\n",
                (unsigned long)hr);
        return;
    }
    settings->lpVtbl->SetAutoBreadcrumbsEnablement(
        settings, D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->lpVtbl->SetPageFaultEnablement(
        settings, D3D12_DRED_ENABLEMENT_FORCED_ON);
    settings->lpVtbl->Release(settings);
    fprintf(stderr, "[dred] auto-breadcrumbs and page-fault tracking enabled\n");
}

static void ld_enable_debug_layer(void)
{
    if (!getenv("RSX_D3D_DEBUG")) return;
    ID3D12Debug* debug = NULL;
    const HRESULT hr = D3D12GetDebugInterface(
        &IID_ID3D12Debug, (void**)&debug);
    if (FAILED(hr) || !debug) {
        fprintf(stderr,
                "[d3d-debug] validation layer unavailable hr=0x%08lX\n",
                (unsigned long)hr);
        return;
    }
    debug->lpVtbl->EnableDebugLayer(debug);
    debug->lpVtbl->Release(debug);
    g_ld_debug_layer_enabled = 1;
    fprintf(stderr, "[d3d-debug] validation layer enabled\n");
}

static void ld_open_info_queue(void)
{
    if (!g_ld_debug_layer_enabled || !g.dev) return;
    const HRESULT hr = g.dev->lpVtbl->QueryInterface(
        g.dev, &IID_ID3D12InfoQueue, (void**)&g_ld_info_queue);
    if (FAILED(hr) || !g_ld_info_queue) {
        fprintf(stderr,
                "[d3d-debug] info queue unavailable hr=0x%08lX\n",
                (unsigned long)hr);
        return;
    }
    D3D12_MESSAGE_SEVERITY severities[] = {
        D3D12_MESSAGE_SEVERITY_CORRUPTION,
        D3D12_MESSAGE_SEVERITY_ERROR,
        D3D12_MESSAGE_SEVERITY_WARNING
    };
    D3D12_INFO_QUEUE_FILTER filter = {0};
    filter.AllowList.NumSeverities =
        (UINT)(sizeof(severities) / sizeof(severities[0]));
    filter.AllowList.pSeverityList = severities;
    g_ld_info_queue->lpVtbl->AddStorageFilterEntries(
        g_ld_info_queue, &filter);
    g_ld_info_queue->lpVtbl->SetMessageCountLimit(
        g_ld_info_queue, 65536u);
    fprintf(stderr,
            "[d3d-debug] info queue attached (warning/error/corruption)\n");
}

static void ld_dump_dred(const char* where, HRESULT trigger_hr)
{
    if (g_ld_dred_dumped++ || !g.dev) return;
    ld_drain_info_queue(where);
    ld_dump_recent_draws();
    const HRESULT removed = g.dev->lpVtbl->GetDeviceRemovedReason(g.dev);
    fprintf(stderr,
            "[dred] trigger=%s hr=0x%08lX removed=0x%08lX frame=%u "
            "surfaces=%u zetas=%u textures=%u psos=%u\n",
            where, (unsigned long)trigger_hr, (unsigned long)removed,
            g_ld_frames, g.n_surfaces, g.n_zdepths, g.n_textures, g.n_psos);

    ID3D12DeviceRemovedExtendedData1* dred = NULL;
    HRESULT hr = g.dev->lpVtbl->QueryInterface(
        g.dev, &IID_ID3D12DeviceRemovedExtendedData1, (void**)&dred);
    if (FAILED(hr) || !dred) {
        fprintf(stderr, "[dred] query failed hr=0x%08lX\n",
                (unsigned long)hr);
        return;
    }

    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbs = {0};
    hr = dred->lpVtbl->GetAutoBreadcrumbsOutput1(dred, &breadcrumbs);
    fprintf(stderr, "[dred] breadcrumbs hr=0x%08lX\n", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        const D3D12_AUTO_BREADCRUMB_NODE1* node =
            breadcrumbs.pHeadAutoBreadcrumbNode;
        for (u32 node_index = 0; node && node_index < 16;
             node = node->pNext, node_index++) {
            const u32 last = node->pLastBreadcrumbValue
                ? *node->pLastBreadcrumbValue : 0;
            fprintf(stderr,
                    "[dred] node=%u list=%s queue=%s count=%u last=%u\n",
                    node_index,
                    node->pCommandListDebugNameA
                        ? node->pCommandListDebugNameA : "<unnamed>",
                    node->pCommandQueueDebugNameA
                        ? node->pCommandQueueDebugNameA : "<unnamed>",
                    node->BreadcrumbCount, last);
            if (!node->pCommandHistory || !node->BreadcrumbCount) continue;
            const u32 first = last > 8 ? last - 8 : 0;
            u32 end = last + 8;
            if (end >= node->BreadcrumbCount)
                end = node->BreadcrumbCount - 1;
            for (u32 i = first; i <= end; i++) {
                const D3D12_AUTO_BREADCRUMB_OP op = node->pCommandHistory[i];
                fprintf(stderr,
                        "[dred]   op[%u]%s=%u(%s)\n",
                        i, i == last ? "*" : "",
                        (unsigned)op, ld_dred_op_name(op));
            }
        }
    }

    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault = {0};
    hr = dred->lpVtbl->GetPageFaultAllocationOutput1(dred, &fault);
    fprintf(stderr,
            "[dred] page-fault hr=0x%08lX va=0x%016llX\n",
            (unsigned long)hr,
            (unsigned long long)fault.PageFaultVA);
    if (SUCCEEDED(hr)) {
        const D3D12_DRED_ALLOCATION_NODE1* lists[2] = {
            fault.pHeadExistingAllocationNode,
            fault.pHeadRecentFreedAllocationNode
        };
        const char* labels[2] = {"existing", "recent-freed"};
        for (u32 list = 0; list < 2; list++) {
            const D3D12_DRED_ALLOCATION_NODE1* allocation = lists[list];
            for (u32 i = 0; allocation && i < 16;
                 allocation = allocation->pNext, i++) {
                fprintf(stderr,
                        "[dred] %s[%u] type=%u name=%s object=%p\n",
                        labels[list], i, (unsigned)allocation->AllocationType,
                        allocation->ObjectNameA
                            ? allocation->ObjectNameA : "<unnamed>",
                        (const void*)allocation->pObject);
            }
        }
    }
    dred->lpVtbl->Release(dred);
    fflush(stderr);
}
static u64 g_ld_texture_cache_evictions = 0;
static u64 g_ld_texture_decode_fail = 0;
static u64 g_ld_zdepth_srv_binds = 0;
static u64 g_ld_zdepth_srv_reject_no_write = 0;
static u64 g_ld_vtex_binds = 0;
static u64 g_ld_vtex_uploads = 0;
static u64 g_ld_vtex_refreshes = 0;
static u64 g_ld_vtex_unsupported = 0;
static u64 g_ld_vtex_enabled = 0;
static u64 g_ld_vtex_missing_for_txl = 0;
static u64 g_ld_divider_fetches = 0;
static char g_ld_shader_disk_dir[MAX_PATH];
static int g_ld_shader_disk_ready = -1;
static u64 g_ld_shader_disk_hits[2] = {0, 0};
static u64 g_ld_shader_disk_misses[2] = {0, 0};
static u64 g_ld_shader_disk_writes[2] = {0, 0};
static u64 g_ld_shader_disk_rejects = 0;

/*
 * Profile-lane-only renderer accounting.  These counters deliberately live
 * outside ld_state so the clean benchmark lane keeps the exact same state
 * layout and hot path.  Emit only slow/interesting frames plus a sparse
 * heartbeat; the orphanage window is therefore visible without turning the
 * log itself into a benchmark cost.
 */
typedef enum {
    LD_FLUSH_PRESENT = 0,
    LD_FLUSH_GUEST_REFERENCE,
    LD_FLUSH_VERTEX_RING,
    LD_FLUSH_VERTEX_CONSTANT_RING,
    LD_FLUSH_RETIRE_QUEUE,
    LD_FLUSH_MOVIE,
    LD_FLUSH_MOVIE_PRESENT,
    LD_FLUSH_READBACK,
    LD_FLUSH_PIXEL_CONSTANT_RING,
    LD_FLUSH_DESCRIPTOR_RING,
    LD_FLUSH_SHUTDOWN,
    LD_FLUSH_REASON_COUNT
} ld_flush_reason;

#if defined(YZ_PERF_PROFILE)
typedef enum {
    LD_REJECT_WORLD = 0,
    LD_REJECT_CHARACTER,
    LD_REJECT_UI,
    LD_REJECT_OTHER,
    LD_REJECT_CLASS_COUNT
} ld_reject_class;

typedef struct {
    u64 pso_lookups;
    u64 pso_hits;
    u64 pso_misses;
    u64 pso_probes;
    u64 pso_full;
    u64 vs_blob_lookups;
    u64 vs_blob_hits;
    u64 vs_blob_misses;
    u64 vs_blob_inserts;
    u64 vs_blob_full_rejects;
    u64 ps_blob_lookups;
    u64 ps_blob_hits;
    u64 ps_blob_misses;
    u64 ps_blob_inserts;
    u64 ps_blob_full_rejects;
    u64 vs_compile_calls;
    u64 ps_compile_calls;
    u64 vs_unique;
    u64 ps_unique;
    u64 vs_post_boundary_distinct;
    u64 vs_post_boundary_repeats;
    u64 ps_post_boundary_distinct;
    u64 ps_post_boundary_repeats;
    u64 create_pso_calls;
    u64 decompile_qpc;
    u64 vs_blob_lookup_qpc;
    u64 ps_blob_lookup_qpc;
    u64 vs_compile_qpc;
    u64 ps_compile_qpc;
    u64 create_pso_qpc;
    u64 flush_qpc;
    u64 fence_wait_qpc;
    u64 flush_reason[LD_FLUSH_REASON_COUNT];
    u64 flush_reason_qpc[LD_FLUSH_REASON_COUNT];
    u64 fence_reason_qpc[LD_FLUSH_REASON_COUNT];
    u64 input_vertices;
    u64 expanded_vertices;
    u64 used_attribute_draws;
    u64 used_attribute_sum;
    u64 legacy_vertex_upload_bytes;
    u64 vertex_upload_bytes;
    u64 vertex_fetch_pack_qpc;
    u64 sink_end_qpc;
    u64 texture_upload_bytes;
    u64 texture_decode_calls;
    u64 texture_decode_qpc;
    u64 ps_constant_allocations;
    u64 ps_constant_upload_bytes;
    u64 ps_constant_upload_qpc;
    u64 ps_constant_capacity_failures;
} ld_profile_counts;

typedef struct {
    ld_profile_counts total;
    ld_profile_counts previous;
    u64 vs_hashes[MAX_SHADER_BLOBS];
    u64 ps_hashes[MAX_SHADER_BLOBS];
    u64 ps_raw_exact_hashes[LD_VARIANT_SET_CAPACITY];
    u64 ps_raw_constant_hashes[LD_VARIANT_SET_CAPACITY];
    u64 ps_exact_source_hashes[LD_VARIANT_SET_CAPACITY];
    u64 ps_constant_specialized_hashes[LD_VARIANT_SET_CAPACITY];
    u64 ps_canonical_hashes[LD_VARIANT_SET_CAPACITY];
    u32 n_ps_raw_exact_hashes;
    u32 n_ps_raw_constant_hashes;
    u32 n_vs_hashes;
    u32 n_ps_hashes;
    u32 n_ps_exact_source_hashes;
    u32 n_ps_constant_specialized_hashes;
    u32 n_ps_canonical_hashes;
    u64 ps_variant_tracking_overflow;
    u32 frame_upload_high;
    u32 frame_vb_high;
    u32 frame_retired_high;
    u32 total_upload_high;
    u32 total_vb_high;
    u32 total_retired_high;
    u32 frame_used_attribute_max;
    u32 total_used_attribute_max;
    u64 measured_frames;
    u64 compile_free_frames;
    double total_frame_ms;
    double compile_free_frame_ms;
    u64 previous_packets;
    u64 previous_groups;
    u64 previous_executed;
    u64 previous_evictions;
    u64 previous_refreshes;
    LONGLONG previous_present_qpc;
    LONGLONG qpc_frequency;
    IDXGIAdapter3* adapter;
    u64 rejected_pso_keys[MAX_REJECTED_PSO_KEYS];
    u8 rejected_pso_class_masks[MAX_REJECTED_PSO_KEYS];
    u32 n_rejected_pso_keys;
    u64 rejected_pso_requests[LD_REJECT_CLASS_COUNT];
    u32 rejected_pso_unique[LD_REJECT_CLASS_COUNT];
    u32 first_pso_full_frame;
} ld_profile_state;

static ld_profile_state g_ld_profile;

static LONGLONG ld_profile_qpc(void)
{
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

static void ld_profile_note_ring_highwater(void)
{
    if (g.upload_used > g_ld_profile.frame_upload_high)
        g_ld_profile.frame_upload_high = g.upload_used;
    if (g.upload_used > g_ld_profile.total_upload_high)
        g_ld_profile.total_upload_high = g.upload_used;
    if (g.vb_used > g_ld_profile.frame_vb_high)
        g_ld_profile.frame_vb_high = g.vb_used;
    if (g.vb_used > g_ld_profile.total_vb_high)
        g_ld_profile.total_vb_high = g.vb_used;
    if (g.n_retired_textures > g_ld_profile.frame_retired_high)
        g_ld_profile.frame_retired_high = g.n_retired_textures;
    if (g.n_retired_textures > g_ld_profile.total_retired_high)
        g_ld_profile.total_retired_high = g.n_retired_textures;
}
#else
static void ld_profile_note_ring_highwater(void) {}
#endif

static volatile LONG g_ld_a010_probe_active = 0;
static u32 g_ld_a010_probe_start_frame = 0;
static u32 g_ld_a010_probe_sample = 0;
static u64 g_ld_a010_probe_touched = 0;
static volatile LONG g_ld_a010_camera_ready = 0;
static volatile LONG g_ld_a010_world_ready = 0;
static u32 g_ld_a010_camera_bits[16];

static void ld_movement_camera_snapshot(LONG phase)
{
    fprintf(stderr,
            "[movement-frontier-rsx] phase=%ld frame=%u root=%ld "
            "reference_active=%ld camera_ready=%ld\n",
            phase, g_ld_frames,
            InterlockedCompareExchange(&g_yz_a010_root_active, 0, 0),
            InterlockedCompareExchange(
                &g_yz_a010_reference_camera_active, 0, 0),
            InterlockedCompareExchange(&g_ld_a010_camera_ready, 0, 0));
    for (u32 row = 0; row < 4u; ++row) {
        fprintf(stderr,
                "[movement-frontier-rsx-camera] phase=%ld row=%u "
                "constant=%08X/%08X/%08X/%08X "
                "fallback=%08X/%08X/%08X/%08X\n",
                phase, row,
                g.rsx.constants[108u + row][0],
                g.rsx.constants[108u + row][1],
                g.rsx.constants[108u + row][2],
                g.rsx.constants[108u + row][3],
                g_ld_a010_camera_bits[row * 4u + 0u],
                g_ld_a010_camera_bits[row * 4u + 1u],
                g_ld_a010_camera_bits[row * 4u + 2u],
                g_ld_a010_camera_bits[row * 4u + 3u]);
    }
    fflush(stderr);
}
/* Host movie presentation and the FIFO consumer live on different threads but
 * share one D3D12 command list. Normal gameplay remains single-producer and
 * bypasses this lock; the active-reader handshake closes the movie-mode
 * transition race without putting every ordinary RSX method behind an SRW
 * lock. Host-frame priority prevents a flood of guest caption commands from
 * starving Present when the window is backgrounded. */
static SRWLOCK g_ld_access_lock = SRWLOCK_INIT;
static volatile LONG g_ld_guest_active = 0;
static volatile LONG g_ld_host_waiting = 0;

static const u8* guest_ptr(u32 location, u32 offset, u32 min_bytes)
{
    if (!g.guest_ptr) return NULL;
    return g.guest_ptr(g.guest_user, location, offset, min_bytes);
}
static u64 fnv1a(const void* data, u32 n, u64 h);
static u64 ld_dump_surface_ppm(const char* path, const surface_t* surface);
static u64 live_legacy_pso_key(void);
static void ld_vertex_diag_emit(const char* reason, int dump_surface);
static int fetch_attr(u32 i, u32 base, u32 vertex_id, u32 base_index, float out[4]);

/* ---------------------------------------------------------------------------
 * enable gate
 * -----------------------------------------------------------------------*/
/* The engine is up and drawing (its device, lists and swap chain exist). cellGcmSys.c then stops
 * feeding the legacy rsx_state (Demon's Souls NOTES fix 58). */
int rsx_live_draw_ready(void) { return g.ready; }

int rsx_live_draw_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        /* Opt-in in this tree. Upstream (caner's Yakuza fork) defaults this ON
         * because that runner has no other renderer; here rsx_d3d12_backend.c
         * is still the default for every other title, so the live engine has
         * to be asked for. (The YZ_RSX_DRAW alias his scripts used went with
         * the title-hack drain; RSX_LIVE_DRAW is the one spelling.) */
        const char* e = getenv("RSX_LIVE_DRAW");
        cached = (e && e[0] != '0') ? 1 : 0;
    }
    return cached;
}

/* ---------------------------------------------------------------------------
 * B1 render/sampler state decode (identical facts to replay_main.c)
 * -----------------------------------------------------------------------*/
#define M_BLEND_ENABLE       0x0310
#define M_ALPHA_TEST_ENABLE  0x0304
#define M_ALPHA_FUNC         0x0308
#define M_ALPHA_REF          0x030C
#define M_BLEND_SFACTOR      0x0314
#define M_BLEND_DFACTOR      0x0318
#define M_BLEND_EQUATION     0x0320
#define M_DEPTH_FUNC         0x0A6C
#define M_DEPTH_WRITE        0x0A70
#define M_DEPTH_TEST_ENABLE  0x0A74
#define M_CULL_FACE          0x1830
#define M_FRONT_FACE         0x1834
#define M_CULL_FACE_ENABLE   0x183C
#define M_COLOR_MASK         0x0324
/* Stencil + scissor (raw NV4097 offsets, same convention as above; RPCS3
 * gcm_enums.h consulted as a read-only numbering oracle). */
#define M_STENCIL_TEST_ENABLE 0x0328
#define M_STENCIL_MASK        0x032C
#define M_STENCIL_FUNC        0x0330
#define M_STENCIL_FUNC_REF    0x0334
#define M_STENCIL_FUNC_MASK   0x0338
#define M_STENCIL_OP_FAIL     0x033C
#define M_STENCIL_OP_ZFAIL    0x0340
#define M_STENCIL_OP_ZPASS    0x0344
#define M_TWO_SIDED_STENCIL   0x0348
#define M_BACK_STENCIL_FUNC   0x0350
#define M_BACK_STENCIL_OP_FAIL  0x035C
#define M_BACK_STENCIL_OP_ZFAIL 0x0360
#define M_BACK_STENCIL_OP_ZPASS 0x0364
#define M_SCISSOR_HORIZONTAL  0x08C0
#define M_SCISSOR_VERTICAL    0x08C4
#define M_ZSTENCIL_CLEAR      0x1D8C

static D3D12_COMPARISON_FUNC gcm_cmp(u32 f)
{
    switch (f) {
    case 0x0200: return D3D12_COMPARISON_FUNC_NEVER;
    case 0x0201: return D3D12_COMPARISON_FUNC_LESS;
    case 0x0202: return D3D12_COMPARISON_FUNC_EQUAL;
    case 0x0203: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case 0x0204: return D3D12_COMPARISON_FUNC_GREATER;
    case 0x0205: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case 0x0206: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    default:     return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}
static D3D12_BLEND gcm_blend_factor(u32 f, int alpha)
{
    switch (f) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static D3D12_BLEND_OP gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;
    }
}

/* SURFACE_COLOR_TARGET selector -> number of colour targets written, A first.
 * 0x02 (B alone) and anything unknown draw to A only, as before. */
static u32 ld_rt_count(u32 sel)
{
    switch (sel) {
    case 0x13: return 2;
    case 0x17: return 3;
    case 0x1F: return 4;
    default:   return 1;
    }
}

typedef struct {
    u32 alpha_test_enable, alpha_func, alpha_ref_raw, alpha_ref_format;
    u32 blend_enable, sf_rgb, df_rgb, sf_a, df_a, eq_rgb, eq_a;
    u32 depth_test, depth_write, depth_func;
    u32 cull_enable, cull_face, front_face;
    u32 color_mask;
    /* TM: this title renders HDR into FP16 (SURFACE_FORMAT 0xB) targets;
     * the RTV format is PSO state, so it belongs in the key. */
    u32 rt_fmt;   /* DXGI format of the colour targets, from ld_surface_dxgi */
    /* Colour targets the draw writes (SURFACE_COLOR_TARGET: A, AB, ABC,
     * ABCD). GH3's venue pass writes A and B; the post pass then samples B.
     * With only A bound, B stayed empty and that pass painted the scene
     * black. NumRenderTargets is PSO state, so it is keyed too. */
    u32 rt_count;
    /* Stencil is PSO state in D3D12, so it lives here and feeds the PSO key
     * like every other field. The reference value is dynamic
     * (OMSetStencilRef) and deliberately NOT part of this struct. */
    u32 stencil_enable, stencil_two_sided;
    u32 s_func, s_func_mask, s_write_mask, s_fail, s_zfail, s_zpass;
    u32 bs_func, bs_fail, bs_zfail, bs_zpass;
} render_state_t;

/* Host format of a SURFACE_FORMAT colour field. FP16 is the HDR scene format; the FP32 ones carry
 * values outside 0..1 -- Demon's Souls reduces scene luminance through F_X32 targets (320x180 ->
 * 64x64 -> 16x16) and an RGBA8 host target clamped and quantised it. LD_FP32_RT=0 = old behaviour. */
#define RSX_SURFACE_FMT_F_W32Z32Y32X32 0xC
#define RSX_SURFACE_FMT_F_X32          0xD
static DXGI_FORMAT ld_surface_dxgi(u32 color_format)
{
    static int fp32 = -1;
    if (fp32 < 0) { const char* e = getenv("LD_FP32_RT"); fp32 = (e && e[0] == '0') ? 0 : 1; }
    if (color_format == RSX_SURFACE_FMT_F_W16Z16Y16X16) return DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (fp32 && color_format == RSX_SURFACE_FMT_F_X32) return DXGI_FORMAT_R32_FLOAT;
    if (fp32 && color_format == RSX_SURFACE_FMT_F_W32Z32Y32X32) return DXGI_FORMAT_R32G32B32A32_FLOAT;
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

static void decode_render_state(render_state_t* rs)
{
    memset(rs, 0, sizeof(*rs));
    rs->alpha_test_enable = rsx_dsp_reg(&g.rsx, M_ALPHA_TEST_ENABLE) & 1;
    rs->alpha_func = rsx_dsp_reg(&g.rsx, M_ALPHA_FUNC);
    rs->alpha_ref_raw = rsx_dsp_reg(&g.rsx, M_ALPHA_REF);
    rsx_dsp_surface alpha_surface;
    rsx_dsp_get_surface(&g.rsx, &alpha_surface);
    rs->alpha_ref_format = alpha_surface.color_format;
    rs->rt_fmt = (u32)ld_surface_dxgi(alpha_surface.color_format);
    rs->rt_count = ld_rt_count(alpha_surface.color_target);
    rs->blend_enable = rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1;
    const u32 sf = rsx_dsp_reg(&g.rsx, M_BLEND_SFACTOR);
    const u32 df = rsx_dsp_reg(&g.rsx, M_BLEND_DFACTOR);
    const u32 eq = rsx_dsp_reg(&g.rsx, M_BLEND_EQUATION);
    rs->sf_rgb = sf & 0xFFFF; rs->sf_a = sf >> 16;
    rs->df_rgb = df & 0xFFFF; rs->df_a = df >> 16;
    rs->eq_rgb = eq & 0xFFFF; rs->eq_a = eq >> 16;
    rs->depth_test  = rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1;
    /* LD_NO_DEPTH=1: disable the depth test on every draw. A probe for draws
     * that vanish -- Tornado Outbreak's UI text fails its depth test here (not
     * yet understood), and this is how its menus are readable meanwhile. */
    { static int nd = -1; if (nd < 0) nd = getenv("LD_NO_DEPTH") ? 1 : 0; if (nd) rs->depth_test = 0; }
    rs->depth_write = rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1;
    rs->depth_func  = rsx_dsp_reg(&g.rsx, M_DEPTH_FUNC);
    rs->cull_enable = rsx_dsp_reg(&g.rsx, M_CULL_FACE_ENABLE) & 1;
    rs->cull_face   = rsx_dsp_reg(&g.rsx, M_CULL_FACE);
    rs->front_face  = rsx_dsp_reg(&g.rsx, M_FRONT_FACE);
    /* s31 (scratch/s31_blue_emitter.md): honor the RAW register â€” 0 is a
     * legitimate game-written "write no color channels" (the character
     * shadow-mask depth-prime pass). rsx_dispatch_init seeds the nv40
     * reset default (0x01010101), so never-written reads as all-on. */
    rs->color_mask  = rsx_dsp_reg(&g.rsx, M_COLOR_MASK);
    rs->stencil_enable    = rsx_dsp_reg(&g.rsx, M_STENCIL_TEST_ENABLE) & 1;
    rs->stencil_two_sided = rsx_dsp_reg(&g.rsx, M_TWO_SIDED_STENCIL) & 1;
    rs->s_func       = rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC);
    rs->s_func_mask  = rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_MASK) & 0xFF;
    rs->s_write_mask = rsx_dsp_reg(&g.rsx, M_STENCIL_MASK) & 0xFF;
    rs->s_fail       = rsx_dsp_reg(&g.rsx, M_STENCIL_OP_FAIL);
    rs->s_zfail      = rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZFAIL);
    rs->s_zpass      = rsx_dsp_reg(&g.rsx, M_STENCIL_OP_ZPASS);
    rs->bs_func      = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_FUNC);
    rs->bs_fail      = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_FAIL);
    rs->bs_zfail     = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_ZFAIL);
    rs->bs_zpass     = rsx_dsp_reg(&g.rsx, M_BACK_STENCIL_OP_ZPASS);
}

/* GL stencil-op enums (the NV4097 payload) -> D3D12. Zero (never seeded by
 * the game before first use) and GL_KEEP both map to KEEP. */
static D3D12_STENCIL_OP gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return D3D12_STENCIL_OP_ZERO;      /* GL_ZERO */
    case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
    case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;  /* GL_INCR (clamped) */
    case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;  /* GL_DECR (clamped) */
    case 0x150A: return D3D12_STENCIL_OP_INVERT;
    case 0x8507: return D3D12_STENCIL_OP_INCR;      /* GL_INCR_WRAP */
    case 0x8508: return D3D12_STENCIL_OP_DECR;      /* GL_DECR_WRAP */
    case 0x1E00: default: return D3D12_STENCIL_OP_KEEP;
    }
}

static void apply_render_state(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd,
                               const render_state_t* rs)
{
    D3D12_RENDER_TARGET_BLEND_DESC* b = &pd->BlendState.RenderTarget[0];
    /* nv40_3d COLOR_MASK byte layout (Mesa/nouveau nv40_3d.xml.h, MIT/X11):
     * B=[0:7] G=[8:15] R=[16:23] A=[24:31]; any nonzero byte = channel on.
     * (s31: was hardcoded ENABLE_ALL â€” the blue-character class' live twin.) */
    b->RenderTargetWriteMask =
        (((rs->color_mask       ) & 0xFF) ? D3D12_COLOR_WRITE_ENABLE_BLUE  : 0) |
        (((rs->color_mask >>  8 ) & 0xFF) ? D3D12_COLOR_WRITE_ENABLE_GREEN : 0) |
        (((rs->color_mask >> 16 ) & 0xFF) ? D3D12_COLOR_WRITE_ENABLE_RED   : 0) |
        (((rs->color_mask >> 24 ) & 0xFF) ? D3D12_COLOR_WRITE_ENABLE_ALPHA : 0);
    if (rs->blend_enable) {
        b->BlendEnable   = TRUE;
        b->SrcBlend      = gcm_blend_factor(rs->sf_rgb, 0);
        b->DestBlend     = gcm_blend_factor(rs->df_rgb, 0);
        b->BlendOp       = gcm_blend_op(rs->eq_rgb);
        b->SrcBlendAlpha = gcm_blend_factor(rs->sf_a, 1);
        b->DestBlendAlpha= gcm_blend_factor(rs->df_a, 1);
        b->BlendOpAlpha  = gcm_blend_op(rs->eq_a);
    }
    pd->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    if (rs->cull_enable && rs->cull_face) {
        const u32 f = rs->cull_face;
        pd->RasterizerState.CullMode = (f == 0x0404) ? D3D12_CULL_MODE_FRONT
                                     : (f == 0x0405) ? D3D12_CULL_MODE_BACK
                                                     : D3D12_CULL_MODE_NONE;
    } else {
        pd->RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    }
    /* Y-negating viewport epilogue mirrors winding; take the front sense
     * straight from the guest value (validated in B1). */
    pd->RasterizerState.FrontCounterClockwise = (rs->front_face == 0x0901);
    if (g.depth) {
        pd->DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        pd->DepthStencilState.DepthEnable = rs->depth_test ? TRUE : FALSE;
        pd->DepthStencilState.DepthWriteMask =
            rs->depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        pd->DepthStencilState.DepthFunc = gcm_cmp(rs->depth_func);
        if (rs->stencil_enable) {
            pd->DepthStencilState.StencilEnable    = TRUE;
            pd->DepthStencilState.StencilReadMask  = (UINT8)rs->s_func_mask;
            pd->DepthStencilState.StencilWriteMask = (UINT8)rs->s_write_mask;
            pd->DepthStencilState.FrontFace.StencilFunc = gcm_cmp(rs->s_func);
            pd->DepthStencilState.FrontFace.StencilFailOp = gcm_stencil_op(rs->s_fail);
            pd->DepthStencilState.FrontFace.StencilDepthFailOp = gcm_stencil_op(rs->s_zfail);
            pd->DepthStencilState.FrontFace.StencilPassOp = gcm_stencil_op(rs->s_zpass);
            /* Two-sided off: nv40 applies the front state to both faces. */
            if (rs->stencil_two_sided) {
                pd->DepthStencilState.BackFace.StencilFunc = gcm_cmp(rs->bs_func);
                pd->DepthStencilState.BackFace.StencilFailOp = gcm_stencil_op(rs->bs_fail);
                pd->DepthStencilState.BackFace.StencilDepthFailOp = gcm_stencil_op(rs->bs_zfail);
                pd->DepthStencilState.BackFace.StencilPassOp = gcm_stencil_op(rs->bs_zpass);
            } else {
                pd->DepthStencilState.BackFace = pd->DepthStencilState.FrontFace;
            }
        } else {
            pd->DepthStencilState.StencilEnable = FALSE;
        }
    }
}

static D3D12_TEXTURE_ADDRESS_MODE gcm_wrap(u32 w)
{
    switch (w & 0xF) {
    case 1: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 3: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case 6:
    case 7:
    case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}

static D3D12_SAMPLER_DESC decode_sampler(const rsx_dsp_texture* t)
{
    D3D12_SAMPLER_DESC sd = {0};
    const u32 minf = (t->filter >> 16) & 0x7;
    const u32 magf = (t->filter >> 24) & 0x7;
    const int min_linear = (minf == 2 || minf == 4 || minf == 6);
    const int mag_linear = (magf == 2);
    const int mip_linear = (minf == 5 || minf == 6);
    const int mip_present = (minf >= 3);
    D3D12_FILTER_TYPE mnf = min_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE mgf = mag_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE mpf = mip_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_ENCODE_BASIC_FILTER(mnf, mgf, mpf, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    sd.AddressU = gcm_wrap(t->wrap);
    sd.AddressV = gcm_wrap(t->wrap >> 8);
    sd.AddressW = gcm_wrap(t->wrap >> 16);
    const u32 max_lod_fx = (t->control0 >> 7)  & 0xFFF;
    const u32 min_lod_fx = (t->control0 >> 19) & 0xFFF;
    sd.MinLOD = (float)min_lod_fx / 256.0f;
    sd.MaxLOD = mip_present ? (float)max_lod_fx / 256.0f : 0.0f;
    if (sd.MaxLOD < sd.MinLOD) sd.MaxLOD = sd.MinLOD;
    sd.MaxAnisotropy = 1;
    /* Anisotropic filtering (NOTES fix 149, issue #19): TEXTURE_CONTROL0 bits 4-6 are the RSX's max
     * anisotropy (0..7 = 1, 2, 4, 6, 8, 10, 12, 16x); LD_ANISO=<1-16> raises it for every texture that is
     * linear in min, mag and mip -- point-filtered and unmipped ones (UI, fonts, lookups) stay as they are.
     * The game asks for 2x / 4x / 16x on many of its textures; until now every sampler was 1x. LD_ANISO=0 = off
     * (1x everywhere, as before -- for weak integrated GPUs). */
    {
        static const u8 k_aniso[8] = { 1, 2, 4, 6, 8, 10, 12, 16 };
        static int user = -1;
        if (user < 0) {
            const char* e = getenv("LD_ANISO");
            user = e ? atoi(e) : 1;
            /* PS3_ANISO=2..16 (the launchers' name, as on Metal): at least that much; <= 1 = the game's own. */
            const char* pa = e ? NULL : getenv("PS3_ANISO");
            if (pa && atoi(pa) > 1) {
                user = atoi(pa);
                fprintf(stderr, "[live-draw] anisotropic filtering %dx (PS3_ANISO)\n", user > 16 ? 16 : user);
            }
            if (user < 0) user = 0;
            if (user > 16) user = 16;
        }
        u32 a = user == 0 ? 1u : k_aniso[(t->control0 >> 4) & 7];
        if ((u32)user > a) a = (u32)user;
        if (a > 1 && min_linear && mag_linear && mip_linear && mip_present) {
            sd.Filter = D3D12_FILTER_ANISOTROPIC;
            sd.MaxAnisotropy = a;
        }
        static int log_on = -1;   /* LD_ANISO_LOG=1: each guest anisotropy setting, once */
        if (log_on < 0) { const char* e = getenv("LD_ANISO_LOG"); log_on = e && e[0] == '1'; }
        if (log_on) {
            static u32 seen;
            const u32 g = (t->control0 >> 4) & 7, bit = 1u << (g + 8 * (min_linear && mag_linear && mip_linear));
            if (!(seen & bit)) { seen |= bit; fprintf(stderr, "[aniso] guest %ux (bits %u), trilinear %d -> %ux\n",
                                                      k_aniso[g], g, min_linear && mag_linear && mip_linear, sd.MaxAnisotropy); }
        }
    }
    return sd;
}
/* Cache key of a sampler: exactly the fields decode_sampler reads, so two states share a descriptor only when
 * they decode alike. The previous key kept wrap bits 0-11 (U and V, none of W at bits 16-19) and shifted the 21-bit
 * LOD field of control0 left by 18, which drops its top seven bits: min LOD (control0 bits 19-30) above bit 20
 * and the W address mode were lost, so states differing only there reused another state's descriptor. */
static u64 sampler_key(const rsx_dsp_texture* t)
{
    const u64 minf    = (t->filter >> 16) & 0x7;
    const u64 magf    = (t->filter >> 24) & 0x7;
    const u64 wrap_u  = t->wrap & 0xF;
    const u64 wrap_v  = (t->wrap >> 8) & 0xF;
    const u64 wrap_w  = (t->wrap >> 16) & 0xF;
    const u64 max_lod = (t->control0 >> 7) & 0xFFF;
    const u64 min_lod = (t->control0 >> 19) & 0xFFF;
    const u64 aniso   = (t->control0 >> 4) & 0x7;   /* fix 149; bits 42-46 belong to sampler_slot_tp */
    return minf | (magf << 3) | (wrap_u << 6) | (wrap_v << 10) | (wrap_w << 14) | (max_lod << 18) | (min_lod << 30) |
           (aniso << 48);
}

/* ---------------------------------------------------------------------------
 * descriptor heap helpers
 * -----------------------------------------------------------------------*/
static D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle(u32 idx)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    g.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.rtv_heap, &h);
    h.ptr += (size_t)idx * g.rtv_step;
    return h;
}
static D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu(u32 slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.srv_cpu_start;   /* fix 116 */
    h.ptr += (size_t)slot * g.srv_step;
    return h;
}
static void srv_write(u32 slot, ID3D12Resource* tex)
{
    g.dev->lpVtbl->CreateShaderResourceView(g.dev, tex, NULL, srv_cpu(slot));
}
static void srv_write_zdepth(u32 slot, ID3D12Resource* tex)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    /* The replay-proven depth snapshot broadcasts depth to RGB. Mirror that
     * mapping directly in the native SRV and force alpha to one. */
    sd.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
        D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
        D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
    sd.Texture2D.MipLevels = 1;
    g.dev->lpVtbl->CreateShaderResourceView(
        g.dev, tex, &sd, srv_cpu(slot));
}
static void srv_write_depth_source(u32 slot, ID3D12Resource* tex)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g.dev->lpVtbl->CreateShaderResourceView(
        g.dev, tex, &sd, srv_cpu(slot));
}
static void uav_write_zdepth(u32 slot, ID3D12Resource* tex)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {0};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g.dev->lpVtbl->CreateUnorderedAccessView(
        g.dev, tex, NULL, &ud, srv_cpu(slot));
}
/* LD_PRES_HAZARD=1 (test): the ring table a scaled present took (or, with ld_present_table, the one it would
 * have taken) and that present's fence; a later srv_table() handing out the same table while the fence has not
 * passed is the old flashing at 2x -- counted, the first ones logged. */
static u32 g_ld_pres_hz_table = 0xFFFFFFFFu;
static u64 g_ld_pres_hz_fence;
static void ld_pres_hazard_check(u32 table)
{
    static int on = -1;
    static u32 hits, checks;
    if (on < 0) on = getenv("LD_PRES_HAZARD") ? 1 : 0;
    if (!on || table != g_ld_pres_hz_table || !g_ld_pres_hz_fence) return;
    checks++;
    const u64 done = g.fence->lpVtbl->GetCompletedValue(g.fence);
    if (done < g_ld_pres_hz_fence) {
        hits++;
        if (hits <= 8 || (hits % 500) == 0)
            fprintf(stderr, "[present] hazard %u: ring table %u written again while its present (fence %llu, "
                    "done %llu) was on the GPU (%u reuses checked)\n", hits, table,
                    (unsigned long long)g_ld_pres_hz_fence, (unsigned long long)done, checks);
    }
    g_ld_pres_hz_table = 0xFFFFFFFFu;   /* once per present */
}
static D3D12_GPU_DESCRIPTOR_HANDLE srv_table(const u32 slots[SRV_TABLE_SIZE])
{
    if (g.srv_ring_used >= SRV_RING_TABLES) {
        D3D12_GPU_DESCRIPTOR_HANDLE invalid = {0};
        return invalid;
    }
    const u32 base = g.srv_ring_used++ * SRV_TABLE_SIZE;
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    D3D12_CPU_DESCRIPTOR_HANDLE src[SRV_TABLE_SIZE];
    const UINT dst_size = SRV_TABLE_SIZE;
    dst = g.srv_heap_cpu_start;   /* fix 116 */
    dst.ptr += (size_t)base * g.srv_step;
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++)
        src[i] = srv_cpu(slots[i]);
    g.dev->lpVtbl->CopyDescriptors(
        g.dev, 1, &dst, &dst_size, SRV_TABLE_SIZE, src, NULL,
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE h = g.srv_heap_gpu_start;   /* fix 116 */
    h.ptr += (u64)base * g.srv_step;
    ld_pres_hazard_check(base / SRV_TABLE_SIZE);
    return h;
}

/* The scaled present's own descriptor tables (2x and up, a resized window: fix 74). It took one from the ring
 * above, but with LD_PRESENT_SPLIT the render thread only waits for the frame's own work after Present, so the
 * next frame's draws wrote over that table while the present was still queued on the GPU: the box filter sampled
 * whatever texture a later draw had put there (flashing, wrong pictures; 1x is a plain copy, no table). Fixed
 * tables after the ring, used in turn: the present that last used one finished presents ago.
 * LD_PRES_OWN=0 = the ring as before. */
static D3D12_GPU_DESCRIPTOR_HANDLE g_ld_pres_table;   /* set while the present draws: the table to use */
/* Set while the present reads the picture options' output (ld_post_apply; in PIXEL_SHADER_RESOURCE) instead of
 * the presented surface: its SRV slot replaces SRV_SURFACE_BASE + si below, and no surface barrier is needed. */
static ID3D12Resource* g_ld_pres_src_tex;
static u32 g_ld_pres_src_srv;
static int ld_pres_own(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_PRES_OWN"); on = !(e && e[0] == '0'); }
    return on;
}
static D3D12_GPU_DESCRIPTOR_HANDLE ld_present_table(u32 si)
{
    static u32 n;
    const u32 t = LD_PRES_TABLE0 + (n++ % LD_PRES_TABLES);
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src[SRV_TABLE_SIZE];
    const UINT dst_size = SRV_TABLE_SIZE;
    g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_heap, &dst);
    dst.ptr += (size_t)t * SRV_TABLE_SIZE * g.srv_step;
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++)
        src[i] = srv_cpu(i ? SRV_WHITE : g_ld_pres_src_tex ? g_ld_pres_src_srv : SRV_SURFACE_BASE + si);
    g.dev->lpVtbl->CopyDescriptors(g.dev, 1, &dst, &dst_size, SRV_TABLE_SIZE, src, NULL,
                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.srv_heap, &h);
    h.ptr += (u64)t * SRV_TABLE_SIZE * g.srv_step;
    return h;
}
static int depth_snapshot_descriptors(
    u32 zindex, D3D12_GPU_DESCRIPTOR_HANDLE* out_source,
    D3D12_GPU_DESCRIPTOR_HANDLE* out_destination)
{
    if (zindex >= MAX_SURFACES || g.srv_ring_used >= SRV_RING_TABLES)
        return 0;
    const u32 base = g.srv_ring_used++ * SRV_TABLE_SIZE;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(
        g.srv_heap, &cpu);
    cpu.ptr += (size_t)base * g.srv_step;
    g.dev->lpVtbl->CopyDescriptorsSimple(
        g.dev, 1, cpu, srv_cpu(SRV_DEPTH_SOURCE_BASE + zindex),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cpu.ptr += g.srv_step;
    g.dev->lpVtbl->CopyDescriptorsSimple(
        g.dev, 1, cpu, srv_cpu(UAV_ZDEPTH_BASE + zindex),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(
        g.srv_heap, &gpu);
    gpu.ptr += (u64)base * g.srv_step;
    *out_source = gpu;
    gpu.ptr += g.srv_step;
    *out_destination = gpu;
    return 1;
}
static D3D12_CPU_DESCRIPTOR_HANDLE smp_cpu(u32 slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.smp_cpu_start;   /* fix 116 */
    h.ptr += (size_t)slot * g.smp_step;
    return h;
}
/* fix 116: verified hints in front of the sampler-key and sampler-table scans. Keys in g.smp_keys and
 * tables in g.smp_ring_slots[0, smp_ring_used) are unique (each is added only after its scan missed), so
 * a hint that still holds the same key / slots is exactly the index the scan returns; anything else
 * falls back to the scan. No reset hook is needed: the check is against the live arrays. */
static u16 g_smp_key_hint[1024];   /* smp_keys index + 1 */
static u8  g_smp_tbl_hint[1024];   /* smp_ring_slots index + 1 (SMP_RING_TABLES <= 255) */
typedef char ld_smp_tbl_hint_fits[SMP_RING_TABLES <= 255 && SMP_CACHE_SLOTS <= 65535 ? 1 : -1];
static inline u32 ld_smp_key_bucket(u64 key) { return (u32)((key * 0x9E3779B97F4A7C15ull) >> 54) & 1023u; }
static inline u32 ld_smp_tbl_bucket(const u32* s)
{
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u32 i = 0; i < SMP_TABLE_SIZE; i++) h = (h ^ s[i]) * 0x100000001B3ull;
    return (u32)(h >> 54) & 1023u;
}
static inline int ld_smp_key_find(u64 key, u32* out)
{
    const u32 hb = ld_smp_key_bucket(key), c = g_smp_key_hint[hb];
    if (c && c - 1 < g.n_samplers && g.smp_keys[c - 1] == key) { *out = 1 + (c - 1); return 1; }
    for (u32 i = 0; i < g.n_samplers; i++)
        if (g.smp_keys[i] == key) { g_smp_key_hint[hb] = (u16)(i + 1); *out = 1 + i; return 1; }
    return 0;
}
static inline void ld_smp_key_added(u64 key, u32 index) { g_smp_key_hint[ld_smp_key_bucket(key)] = (u16)(index + 1); }
static u32 sampler_slot(const rsx_dsp_texture* t, u64 key)
{
    { u32 s; if (ld_smp_key_find(key, &s)) return s; }   /* fix 116 */
    if (g.n_samplers >= SMP_CACHE_SLOTS) return SMP_DEFAULT;
    D3D12_SAMPLER_DESC sd = decode_sampler(t);
    const u32 slot = 1 + g.n_samplers;
    g.dev->lpVtbl->CreateSampler(g.dev, &sd, smp_cpu(slot));
    ld_smp_key_added(key, g.n_samplers);   /* fix 116 */
    g.smp_keys[g.n_samplers++] = key;
    return slot;
}
/* Sampler for a texture pack replacement `lod` mip levels larger than the guest texture (NOTES fix 60).
 * The guest's LOD range counts guest levels, and a texture without mips is clamped to level 0 -- which
 * on a 4x replacement drawn at the original size samples the 4x level minified, shimmering, with the
 * generated mips unused. Here the range may go `lod` levels further down (level lod is the guest's
 * level 0) and keeps its top open for the extra detail; no-mip textures filter between the levels. */
static u32 sampler_slot_tp(const rsx_dsp_texture* t, u32 lod)
{
    const u64 key = sampler_key(t) | (1ull << 42) | ((u64)(lod & 15) << 43);
    { u32 s; if (ld_smp_key_find(key, &s)) return s; }   /* fix 116 */
    if (g.n_samplers >= SMP_CACHE_SLOTS) return SMP_DEFAULT;
    D3D12_SAMPLER_DESC sd = decode_sampler(t);
    const u32 minf = (t->filter >> 16) & 0x7;
    const u32 min_lod_fx = (t->control0 >> 19) & 0xFFF;
    if (minf >= 3) {   /* guest mips: same range, shifted down by lod, top open unless clamped */
        sd.MinLOD = min_lod_fx ? (float)min_lod_fx / 256.0f + (float)lod : 0.0f;
        sd.MaxLOD += (float)lod;
    } else {
        const int min_linear = (minf == 2 || minf == 4 || minf == 6);
        const int mag_linear = ((t->filter >> 24) & 0x7) == 2;
        sd.Filter = D3D12_ENCODE_BASIC_FILTER(
            min_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
            mag_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
            D3D12_FILTER_TYPE_LINEAR, D3D12_FILTER_REDUCTION_TYPE_STANDARD);
        sd.MinLOD = 0.0f;
        sd.MaxLOD = (float)lod;
    }
    if (sd.MaxLOD < sd.MinLOD) sd.MaxLOD = sd.MinLOD;
    const u32 slot = 1 + g.n_samplers;
    g.dev->lpVtbl->CreateSampler(g.dev, &sd, smp_cpu(slot));
    ld_smp_key_added(key, g.n_samplers);   /* fix 116 */
    g.smp_keys[g.n_samplers++] = key;
    return slot;
}
static D3D12_GPU_DESCRIPTOR_HANDLE sampler_table(const u32 slots[SMP_TABLE_SIZE])
{
    const u32 hb = ld_smp_tbl_bucket(slots);   /* fix 116: verified hint first */
    { const u32 c = g_smp_tbl_hint[hb];
      if (c && c - 1 < g.smp_ring_used &&
          memcmp(g.smp_ring_slots[c - 1], slots, sizeof(g.smp_ring_slots[0])) == 0) {
          D3D12_GPU_DESCRIPTOR_HANDLE cached = g.smp_heap_gpu_start;
          cached.ptr += (u64)((c - 1) * SMP_TABLE_SIZE) * g.smp_step;
          return cached;
      } }
    for (u32 i = 0; i < g.smp_ring_used; i++) {
        if (memcmp(g.smp_ring_slots[i], slots, sizeof(g.smp_ring_slots[i])) == 0) {
            g_smp_tbl_hint[hb] = (u8)(i + 1);
            D3D12_GPU_DESCRIPTOR_HANDLE cached = g.smp_heap_gpu_start;   /* fix 116 */
            cached.ptr += (u64)(i * SMP_TABLE_SIZE) * g.smp_step;
            return cached;
        }
    }
    /* The caller preflights capacity before recording render-state commands,
     * because a command-list flush here would discard that state. */
    if (g.smp_ring_used >= SMP_RING_TABLES) {
        D3D12_GPU_DESCRIPTOR_HANDLE invalid = {0};
        return invalid;
    }
    const u32 base = g.smp_ring_used++ * SMP_TABLE_SIZE;
    memcpy(g.smp_ring_slots[base / SMP_TABLE_SIZE], slots,
           sizeof(g.smp_ring_slots[0]));
    g_smp_tbl_hint[hb] = (u8)(base / SMP_TABLE_SIZE + 1);   /* fix 116 */
    D3D12_CPU_DESCRIPTOR_HANDLE dst;
    D3D12_CPU_DESCRIPTOR_HANDLE src[SMP_TABLE_SIZE];
    const UINT dst_size = SMP_TABLE_SIZE;
    dst = g.smp_heap_cpu_start;   /* fix 116 */
    dst.ptr += (size_t)base * g.smp_step;
    for (u32 i = 0; i < SMP_TABLE_SIZE; i++)
        src[i] = smp_cpu(slots[i]);
    g.dev->lpVtbl->CopyDescriptors(
        g.dev, 1, &dst, &dst_size, SMP_TABLE_SIZE, src, NULL,
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    D3D12_GPU_DESCRIPTOR_HANDLE h = g.smp_heap_gpu_start;   /* fix 116 */
    h.ptr += (u64)base * g.smp_step;
    return h;
}

/* ---------------------------------------------------------------------------
 * command list submit/wait (simple synchronous model, like the harness)
 * -----------------------------------------------------------------------*/
/* LD_FLUSH_STATS=1: per 150 presented frames, flushes per frame by reason and the time spent waiting
 * on the GPU fence -- how much of a frame is the CPU waiting for the GPU (every flush is synchronous). */
static LONGLONG g_ldfs_wait, g_ldfs_t0;
static u32 g_ldfs_n[LD_FLUSH_REASON_COUNT];
static void ld_flush_stats_frame(void)
{
    static int on = -1; static u32 frames;
    if (on < 0) on = getenv("LD_FLUSH_STATS") ? 1 : 0;
    if (!on) return;
    LARGE_INTEGER now, f; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    if (!g_ldfs_t0) g_ldfs_t0 = now.QuadPart;
    if (++frames < 150) return;
    const double span = (double)(now.QuadPart - g_ldfs_t0) * 1000.0 / (double)f.QuadPart;
    u32 tot = 0; for (u32 i = 0; i < LD_FLUSH_REASON_COUNT; i++) tot += g_ldfs_n[i];
    fprintf(stderr, "[flush-stats] %.2f ms/frame, %.1f flushes/frame (present %u ref %u vring %u cring %u retire %u readback %u pring %u dring %u), fence wait %.2f ms/frame\n",
            span / frames, (double)tot / frames, g_ldfs_n[LD_FLUSH_PRESENT], g_ldfs_n[LD_FLUSH_GUEST_REFERENCE],
            g_ldfs_n[LD_FLUSH_VERTEX_RING], g_ldfs_n[LD_FLUSH_VERTEX_CONSTANT_RING], g_ldfs_n[LD_FLUSH_RETIRE_QUEUE],
            g_ldfs_n[LD_FLUSH_READBACK], g_ldfs_n[LD_FLUSH_PIXEL_CONSTANT_RING], g_ldfs_n[LD_FLUSH_DESCRIPTOR_RING],
            (double)g_ldfs_wait * 1000.0 / (double)f.QuadPart / frames);
    memset(g_ldfs_n, 0, sizeof g_ldfs_n); g_ldfs_wait = 0; g_ldfs_t0 = now.QuadPart; frames = 0;
}

/* Mid-frame kicks (LD_KICK_DRAWS=<n>, default 64, 0 = off). Every flush here is
 * synchronous and a frame normally has exactly one, at present -- so the GPU
 * only started a frame once the CPU had recorded all of it, and the RSX
 * thread then waited ~4 ms for it (Demon's Souls, 720p). A kick submits what
 * is recorded so far without waiting and carries on in a fresh allocator, so
 * the GPU renders while the CPU records and the wait at present is only the
 * tail. Nothing is reused before the next synchronous flush, which waits for
 * everything as before: rings, uploads, readbacks and retired textures are
 * untouched by a kick. Every draw binds its complete state, so a list break
 * between two draws changes nothing. */
#define LD_KICK_ALLOCS 32u
static void ld_ts_open(void);   /* GPU timing (fix 203), below ld_pipe_present */
static ID3D12CommandAllocator* g_ld_kick_alloc[LD_KICK_ALLOCS];
static u32 g_ld_kick_n, g_ld_kick_draws;
static u64 g_ld_kicks_total;

/* Frame pipelining (LD_PIPELINE=0 = off, the old synchronous present). The
 * present flush used to wait for the GPU to finish the whole frame before the
 * walker went on, ~2.4 ms a frame in Boletarian Palace, on the thread the
 * guest's command producer is waiting for -- the last thing between that area
 * and a locked 60 (NOTES fix 36). Now a present submits and returns; the wait is
 * for the PREVIOUS frame, which is long done by then.
 *
 * What a present flush used to recycle on the assumption the GPU was idle is
 * double-buffered: the command allocator and the mid-frame kick allocators,
 * the 64 MB texture upload arena, and the retired-texture list each come in
 * two sets, swapped at every present; a set is reset only after the fence of
 * the frame that used it. The draw rings (vertex, index, constants,
 * descriptor tables) were never reset at a present -- they wrap only through
 * a flush that waits for everything -- so they need nothing. Every other flush
 * still waits for all submitted work.
 *
 * The render-target write-back (fix 21) still lands before the walker goes on:
 * committing it a few ms later, mid next frame, broke the tutorial's exposure
 * (black / grey / olive screens) -- the game reads those values back right
 * after the frame. So each small FP32 target is copied out as soon as drawing
 * moves on to another target (ld_wb_early, from ld_kick_after_draw), and that
 * work is kicked at once; the present then waits only until the GPU is past
 * the last such copy, which it normally already is. A copy that could only be
 * recorded at the present (the target was still current) waits for the frame,
 * as before. */
static ID3D12CommandAllocator* g_ld_pipe_alloc;                      /* the idle set */
static ID3D12CommandAllocator* g_ld_pipe_kick[LD_KICK_ALLOCS];
static u32                     g_ld_pipe_kick_n;
static ID3D12Resource*         g_ld_pipe_upload;
static u8*                     g_ld_pipe_upload_mapped;
static ID3D12Resource*         g_ld_pipe_retired[MAX_RETIRED_TEXTURES];
static u32                     g_ld_pipe_n_retired;
static u64                     g_ld_pipe_fence;      /* fence of the frame using the idle set */
static u64                     g_ld_wb_early_v;      /* fence after the last early write-back copy */
static int                     g_ld_wb_unkicked;     /* write-back copies recorded but not submitted yet */
static void ld_rt_writeback_commit(void);
static int ld_rt_writeback_record_one(u32 i);

/* LD_PIPELINE: 0 = the old synchronous present (wait, then Present); 1, the
 * default = present first: the frame is submitted and handed to the swap chain,
 * and only then does the walker wait for the GPU -- the GPU is still idle at the
 * start of every frame, so nothing below races; 2 = full pipelining, the next
 * frame recorded while the GPU finishes this one. 2 reaches a steady 60 in
 * Boletarian Palace but intermittently left the tutorial's exposure stuck (flat
 * black / grey / olive frames), a race not found yet -- experimental only. */
volatile int g_ps3_present_black;   /* see ld_present_copied: the window shows black while set */
static int ld_pipe_mode(void)
{
    static int m = -1;
    if (m < 0) { const char* e = getenv("LD_PIPELINE"); m = e ? atoi(e) : 1; if (m < 0 || m > 2) m = 1; }
    return m;
}
static int ld_pipe_on(void) { return ld_pipe_mode() != 0; }

/* ZPASS occlusion counts (LD_OCCLUSION=0 = off: every query reports 0xFFFF, as
 * the GCM walker always did). RSX counts the samples that pass the depth and
 * stencil tests while SET_ZPASS_PIXEL_COUNT_ENABLE (0x17CC) is set (off after a
 * reset); CLEAR_REPORT_VALUE (0x17C8) type 1 zeroes the counter and GET_REPORT
 * (0x1800) type 1 stores it. Here every draw made while counting is on gets a
 * D3D12 occlusion query; a report is the sum of the queries since the last
 * clear, resolved into a read-back buffer before each submit and stored
 * (gcm_report_store_value) once the fence of that submit has passed -- a frame
 * late at most; the title checks its own label for the report and reads the
 * previous value until the new one is in. Demon's Souls' lens flares draw a
 * 24x24 probe quad 300 units out along the light and divide the count by the
 * quad's area: with 0xFFFF every flare drew at ~114x full strength and was never
 * hidden behind walls (NOTES fix 38). LD_OCC_DBG=1 logs the first 64 reports
 * (3 = all); LD_CAPTURE_ON_ZPASS=<n> captures (LD_F12_CAPTURE) the frame after
 * the n-th report. */
#define LD_OCC_Q        65536u   /* queries in the heap (a ring, free-running indices) */
#define LD_OCC_PENDING  4096u    /* reports waiting for their counts */
typedef struct { u32 off, from, to; int main_mem; u64 fence; } ld_occ_report;
static ID3D12QueryHeap* g_occ_heap;
static ID3D12Resource* g_occ_rb;
static const u64* g_occ_map;
static int g_occ_on = -1, g_occ_enabled, g_occ_main_mem;
static u32 g_occ_next, g_occ_clear, g_occ_resolved, g_occ_done;
static ld_occ_report g_occ_pend[LD_OCC_PENDING];
static u32 g_occ_ph, g_occ_pt;   /* pending ring head (next free) / tail (oldest) */
static u64 g_occ_reports, g_occ_queries;
static u32 g_ld_cap_req;         /* LD_CAPTURE_ON_ZPASS: capture when g_ld_frames + 1 reaches this */
extern int g_gcm_zpass_by_host;
void gcm_report_store_value(int main_mem, u32 off, u32 value);

static int ld_occ_ready(void)
{
    if (g_occ_on >= 0) return g_occ_on;
    g_occ_on = 0;
    const char* e = getenv("LD_OCCLUSION");
    if ((e && *e == '0') || !g.dev) return 0;
    D3D12_QUERY_HEAP_DESC qd = {0};
    qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION; qd.Count = LD_OCC_Q;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = LD_OCC_Q * 8ull;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* map = NULL;
    if (FAILED(g.dev->lpVtbl->CreateQueryHeap(g.dev, &qd, &IID_ID3D12QueryHeap, (void**)&g_occ_heap)) ||
        FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                   D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&g_occ_rb)) ||
        FAILED(g_occ_rb->lpVtbl->Map(g_occ_rb, 0, NULL, &map))) {
        fprintf(stderr, "[occlusion] query heap unavailable; ZPASS reports stay 0xFFFF\n");
        return 0;
    }
    g_occ_map = (const u64*)map;
    g_occ_on = 1;
    g_gcm_zpass_by_host = 1;
    fprintf(stderr, "[occlusion] ZPASS reports measured with %u GPU occlusion queries\n", LD_OCC_Q);
    return 1;
}

/* NV4097 methods the occlusion counter follows (raw method, subchannel bits included). */
static void ld_method_run(u32 sb, u32 method, int incr, const u32* be, u32 count);   /* fix 117, below */
/* fix 117: ld_occ_method's own filter, tested inline so the other ~all method words make no call. */
static inline int ld_occ_wants(u32 method)
{
    const u32 m = method & 0x1FFFu;
    return m == 0x17CCu || m == 0x17C8u || m == 0x1800u || m == 0x01A8u;
}
static void ld_occ_method(u32 method, u32 arg)
{
    const u32 m = method & 0x1FFFu;
    if (m != 0x17CCu && m != 0x17C8u && m != 0x1800u && m != 0x01A8u) return;
    if (m == 0x01A8u) { g_occ_main_mem = arg == 0xFEED0001u || arg == 0xBAD68000u; return; }
    if (!ld_occ_ready()) return;
    if (m == 0x17CCu) g_occ_enabled = arg != 0;
    else if (m == 0x17C8u) { if (arg == 1u) g_occ_clear = g_occ_next; }
    else if ((arg >> 24) == 1u) {
        if (g_occ_ph - g_occ_pt >= LD_OCC_PENDING) return;   /* full: this one keeps its old value */
        ld_occ_report* r = &g_occ_pend[g_occ_ph++ % LD_OCC_PENDING];
        r->off = arg & 0xFFFFFFu; r->from = g_occ_clear; r->to = g_occ_next;
        r->main_mem = g_occ_main_mem; r->fence = 0;
        g_occ_reports++;
        { static long on_n = -2; if (on_n == -2) { const char* e = getenv("LD_CAPTURE_ON_ZPASS"); on_n = e ? atol(e) : -1; }
          if (on_n >= 0 && g_occ_reports == (u64)on_n + 1u) g_ld_cap_req = g_ld_frames + 1u; }
    }
}

/* Around each draw: the query index, or ~0u when not counting. sq = the target's resolution scale
 * in quarters: its sample count is divided by (sq/4)^2, so the game's visibility ratio stays
 * native (fix 74, fractional scales fix 108). */
static unsigned char g_occ_scale[LD_OCC_Q];
static u32 ld_occ_begin(u32 sq)
{
    if (!g_occ_enabled || g_occ_on != 1) return ~0u;
    if (g_occ_next - g_occ_done >= LD_OCC_Q - 1u) return ~0u;   /* ring full (never seen) */
    const u32 q = g_occ_next++;
    g_occ_scale[q % LD_OCC_Q] = (unsigned char)(sq ? sq : 4u);
    g.list->lpVtbl->BeginQuery(g.list, g_occ_heap, D3D12_QUERY_TYPE_OCCLUSION, q % LD_OCC_Q);
    g_occ_queries++;
    return q;
}
static void ld_occ_end(u32 q)
{
    if (q != ~0u)
        g.list->lpVtbl->EndQuery(g.list, g_occ_heap, D3D12_QUERY_TYPE_OCCLUSION, q % LD_OCC_Q);
}

/* Before a command list is closed: copy its query results to the read-back
 * buffer, and give every waiting report the fence that submit will signal. */
static void ld_occ_resolve(void)
{
    if (g_occ_on != 1) return;
    while (g_occ_resolved != g_occ_next) {
        const u32 first = g_occ_resolved % LD_OCC_Q;
        u32 n = g_occ_next - g_occ_resolved;
        if (first + n > LD_OCC_Q) n = LD_OCC_Q - first;
        g.list->lpVtbl->ResolveQueryData(g.list, g_occ_heap, D3D12_QUERY_TYPE_OCCLUSION,
                                         first, n, g_occ_rb, first * 8ull);
        g_occ_resolved += n;
    }
    for (u32 i = g_occ_pt; i != g_occ_ph; i++) {
        ld_occ_report* r = &g_occ_pend[i % LD_OCC_PENDING];
        if (!r->fence) r->fence = g.fence_value + 1u;
    }
}

/* Store the counts of every report whose submit has completed. */
static void ld_occ_complete(void)
{
    if (g_occ_on != 1) return;
    /* Nothing waiting: no later report can reach back past the last clear. */
    if (g_occ_pt == g_occ_ph) { g_occ_done = g_occ_clear; return; }
    const u64 done = g.fence->lpVtbl->GetCompletedValue(g.fence);
    while (g_occ_pt != g_occ_ph) {
        ld_occ_report* r = &g_occ_pend[g_occ_pt % LD_OCC_PENDING];
        if (!r->fence || r->fence > done) break;
        u64 sum = 0;
        for (u32 q = r->from; q != r->to; q++) {
            const u64 n = g_occ_map[q % LD_OCC_Q], a = (u64)g_occ_scale[q % LD_OCC_Q] * g_occ_scale[q % LD_OCC_Q];
            sum += a > 16 ? (n * 16 + a - 1) / a : n;   /* rounded up: one visible guest pixel stays visible */
        }
        gcm_report_store_value(r->main_mem, r->off, sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)sum);
        { static int dbg = -1; static u32 shown; if (dbg < 0) dbg = getenv("LD_OCC_DBG") ? atoi(getenv("LD_OCC_DBG")) : 0;
          if (dbg && (dbg >= 3 || shown < 64u)) { shown++;
              fprintf(stderr, "[occlusion] frame %u report off=0x%X draws=%u samples=%llu (reports %llu, queries %llu)\n",
                      g_ld_frames, r->off, r->to - r->from, (unsigned long long)sum,
                      (unsigned long long)g_occ_reports, (unsigned long long)g_occ_queries); } }
        g_occ_done = r->from;   /* later reports start at this clear or a later one */
        g_occ_pt++;
    }
    if (g_occ_pt == g_occ_ph) g_occ_done = g_occ_clear;
}

/* Slow submits and fence waits in the perf log (NOTES fix 129): "ecl <k|f> <ms>" for an ExecuteCommandLists
 * of 10 ms or more (k = mid-frame kick, f = flush) and "fwait <ms>" for a fence wait of 30 ms or more, each
 * with the adapter's local / non-local memory use and budget in MB. WDDM makes a list's resources resident
 * inside ExecuteCommandLists, so a long one with usage near budget is paging. */
static IDXGIAdapter3* g_ld_adapter3;
extern unsigned long long ps3_qpc_us(void);
void ps3_perf_note(const char* fmt, ...);
static void ld_slow_note(const char* what, unsigned long long us)
{
    DXGI_QUERY_VIDEO_MEMORY_INFO lm, nm;
    memset(&lm, 0, sizeof lm); memset(&nm, 0, sizeof nm);
    if (g_ld_adapter3) {
        g_ld_adapter3->lpVtbl->QueryVideoMemoryInfo(g_ld_adapter3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &lm);
        g_ld_adapter3->lpVtbl->QueryVideoMemoryInfo(g_ld_adapter3, 0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nm);
    }
    ps3_perf_note("%s %.1f vram %.0f/%.0f sys %.0f/%.0f", what, us / 1000.0,
                  lm.CurrentUsage / 1048576.0, lm.Budget / 1048576.0, nm.CurrentUsage / 1048576.0, nm.Budget / 1048576.0);
}
static void ld_ecl(ID3D12CommandList* const* lists, const char* what)
{
    const unsigned long long t0 = ps3_qpc_us();
    g.queue->lpVtbl->ExecuteCommandLists(g.queue, 1, lists);
    const unsigned long long dt = ps3_qpc_us() - t0;
    if (dt >= 10000) ld_slow_note(what, dt);
}

static void ld_pipe_wait(u64 v)
{
    if (!v || g.fence->lpVtbl->GetCompletedValue(g.fence) >= v) return;
    LARGE_INTEGER w0, w1; QueryPerformanceCounter(&w0);
    if (SUCCEEDED(g.fence->lpVtbl->SetEventOnCompletion(g.fence, v, g.fence_event)))
        WaitForSingleObject(g.fence_event, INFINITE);
    QueryPerformanceCounter(&w1); g_ldfs_wait += w1.QuadPart - w0.QuadPart;
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f);   /* fix 129 */
      const unsigned long long us = (unsigned long long)((w1.QuadPart - w0.QuadPart) * 1000000 / f.QuadPart);
      if (us >= 30000) ld_slow_note("fwait p", us); }
}

/* The present flush's tail when pipelining: the list holding frame v is
 * submitted and signalled. */
static void ld_pipe_present(u64 v)
{
    if (!g_ld_pipe_alloc &&
        FAILED(g.dev->lpVtbl->CreateCommandAllocator(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                   &IID_ID3D12CommandAllocator, (void**)&g_ld_pipe_alloc)))
        g_ld_pipe_alloc = NULL;
    if (!g_ld_pipe_upload) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = UPLOAD_SIZE;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE rr = {0, 0};
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                       D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g_ld_pipe_upload)) ||
            FAILED(g_ld_pipe_upload->lpVtbl->Map(g_ld_pipe_upload, 0, &rr, (void**)&g_ld_pipe_upload_mapped))) {
            if (g_ld_pipe_upload) g_ld_pipe_upload->lpVtbl->Release(g_ld_pipe_upload);
            g_ld_pipe_upload = NULL; g_ld_pipe_upload_mapped = NULL;
        }
    }
    if (!g_ld_pipe_alloc || !g_ld_pipe_upload) {
        /* No second set: the synchronous present, as before. */
        static int warned; if (!warned++) fprintf(stderr, "[live-draw] frame pipelining unavailable -- synchronous presents\n");
        ld_pipe_wait(v);
        for (u32 i = 0; i < g.n_retired_textures; i++) g.retired_textures[i]->lpVtbl->Release(g.retired_textures[i]);
        g.n_retired_textures = 0;
        g.alloc->lpVtbl->Reset(g.alloc);
        for (u32 k = 0; k < g_ld_kick_n; k++) g_ld_kick_alloc[k]->lpVtbl->Reset(g_ld_kick_alloc[k]);
        g_ld_kick_n = 0; g_ld_kick_draws = 0;
        g.list->lpVtbl->Reset(g.list, g.alloc, NULL);
        ld_ts_open();
        g.upload_used = 0;
        return;
    }
    /* The idle set belongs to the previous frame: wait for it, then recycle it. */
    ld_pipe_wait(g_ld_pipe_fence);
    for (u32 i = 0; i < g_ld_pipe_n_retired; i++) g_ld_pipe_retired[i]->lpVtbl->Release(g_ld_pipe_retired[i]);
    g_ld_pipe_n_retired = 0;
    g_ld_pipe_alloc->lpVtbl->Reset(g_ld_pipe_alloc);
    for (u32 k = 0; k < g_ld_pipe_kick_n; k++) g_ld_pipe_kick[k]->lpVtbl->Reset(g_ld_pipe_kick[k]);
    /* Swap: this frame's set goes idle until fence v; the recycled one is current. */
    { ID3D12CommandAllocator* t = g.alloc; g.alloc = g_ld_pipe_alloc; g_ld_pipe_alloc = t; }
    for (u32 k = 0; k < LD_KICK_ALLOCS; k++) {
        ID3D12CommandAllocator* t = g_ld_kick_alloc[k]; g_ld_kick_alloc[k] = g_ld_pipe_kick[k]; g_ld_pipe_kick[k] = t; }
    g_ld_pipe_kick_n = g_ld_kick_n;
    { ID3D12Resource* t = g.upload; g.upload = g_ld_pipe_upload; g_ld_pipe_upload = t;
      u8* m = g.upload_mapped; g.upload_mapped = g_ld_pipe_upload_mapped; g_ld_pipe_upload_mapped = m; }
    memcpy(g_ld_pipe_retired, g.retired_textures, g.n_retired_textures * sizeof g.retired_textures[0]);
    g_ld_pipe_n_retired = g.n_retired_textures;
    g.n_retired_textures = 0;
    g_ld_pipe_fence = v;
    g_ld_kick_n = 0;
    g_ld_kick_draws = 0;
    g.list->lpVtbl->Reset(g.list, g.alloc, NULL);
    ld_ts_open();
    g.upload_used = 0;
}

/* GPU timing (LD_GPU_TS, Demon's Souls NOTES fix 203): a timestamp at the start and at the end of every command
 * list this renderer submits, read back once its fence has passed. One queue runs its lists in order, so the
 * time between one list's end and the next one's start is time the GPU had nothing of ours to do. Once a second
 * the perf log gets "gpu <busy %> <idle ms in the second> <longest idle ms> <idles of 2 ms+> <submits>
 * <warm chunks> <warm ms>". It was written to see how bursty the load is: a PC whose power supply trips on the
 * RTX 4090's idle-to-full power steps ran other games for hours but this port only for minutes, because every
 * frame left the GPU idle from the end of one frame until the next one's first kick. On with the perf log
 * (LD_PRESENT_LOG), LD_GPU_TS=0 off, =1 on without it (the "gpu" line then goes to stderr). */
#define LD_TS_Q    8192u   /* timestamps in the heap (a ring) */
#define LD_TS_PEND 2048u   /* submits waiting for their fence */
typedef struct { u64 fence; u32 b, e; } ld_ts_rec;
static ID3D12QueryHeap* g_ts_heap;
static ID3D12Resource* g_ts_rb;
static const u64* g_ts_map;
static u64 g_ts_freq;
static u32 g_ts_next, g_ts_open = ~0u, g_ts_ph, g_ts_pt;
static int g_ts_on = -1;
static ld_ts_rec g_ts_pend[LD_TS_PEND];
static u64 g_ts_last_end, g_ts_busy, g_ts_idle, g_ts_maxidle;
static u32 g_ts_drops, g_ts_submits;
static unsigned long long g_ts_report_at;
static volatile LONG g_warm_chunks;      /* GPU power smoothing (below): chunks run, and their GPU time */
static volatile LONG64 g_warm_us;
static volatile u64 g_ld_fence_pub;      /* the last value this renderer signalled on g.fence */
static int ld_ts_ready(void)
{
    if (g_ts_on >= 0) return g_ts_on;
    g_ts_on = 0;
    const char* e = getenv("LD_GPU_TS");
    if (e ? e[0] != '1' : !getenv("LD_PRESENT_LOG")) return 0;
    if (!g.dev || !g.queue) return 0;
    D3D12_QUERY_HEAP_DESC qd = {0};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = LD_TS_Q;
    if (FAILED(g.dev->lpVtbl->CreateQueryHeap(g.dev, &qd, &IID_ID3D12QueryHeap, (void**)&g_ts_heap))) return 0;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (u64)LD_TS_Q * 8u;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                   D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&g_ts_rb)) ||
        FAILED(g_ts_rb->lpVtbl->Map(g_ts_rb, 0, NULL, (void**)&g_ts_map)) ||
        FAILED(g.queue->lpVtbl->GetTimestampFrequency(g.queue, &g_ts_freq)) || !g_ts_freq) {
        g_ts_map = NULL;
        return 0;
    }
    g_ts_on = 1;
    fprintf(stderr, "[live-draw] GPU timing on (timestamp clock %llu Hz)\n", (unsigned long long)g_ts_freq);
    return 1;
}
/* After every Reset of g.list (and its creation): the start stamp of the list being recorded. */
static void ld_ts_open(void)
{
    if (!ld_ts_ready()) return;
    g_ts_open = g_ts_next++ % LD_TS_Q;
    g.list->lpVtbl->EndQuery(g.list, g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, g_ts_open);
}
/* Right before every Close of g.list: the end stamp; the callers Signal ++g.fence_value next. */
static void ld_ts_close(void)
{
    if (g_ts_open == ~0u || !g_ts_heap) return;
    const u32 b = g_ts_open, e = g_ts_next++ % LD_TS_Q;
    g_ts_open = ~0u;
    g.list->lpVtbl->EndQuery(g.list, g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, e);
    g.list->lpVtbl->ResolveQueryData(g.list, g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, b, 1, g_ts_rb, (u64)b * 8u);
    g.list->lpVtbl->ResolveQueryData(g.list, g_ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, e, 1, g_ts_rb, (u64)e * 8u);
    if (g_ts_ph - g_ts_pt >= LD_TS_PEND) return;   /* not read for a long time: drop this one */
    ld_ts_rec* r = &g_ts_pend[g_ts_ph++ % LD_TS_PEND];
    r->fence = g.fence_value + 1; r->b = b; r->e = e;
}
/* Reads the stamps of every submit whose fence has passed; once a second writes the "gpu" line. */
static void ld_ts_complete(void)
{
    if (g_ts_on != 1) return;
    const u64 done = g.fence->lpVtbl->GetCompletedValue(g.fence);
    while (g_ts_pt != g_ts_ph && g_ts_pend[g_ts_pt % LD_TS_PEND].fence <= done) {
        const ld_ts_rec* r = &g_ts_pend[g_ts_pt++ % LD_TS_PEND];
        const u64 tb = g_ts_map[r->b], te = g_ts_map[r->e];
        if (te < tb || te - tb > g_ts_freq) continue;   /* a stamp overwritten by the ring: skip */
        g_ts_busy += te - tb; g_ts_submits++;
        if (g_ts_last_end && tb > g_ts_last_end) {
            const u64 idle = tb - g_ts_last_end;
            if (idle < g_ts_freq) {
                g_ts_idle += idle;
                if (idle > g_ts_maxidle) g_ts_maxidle = idle;
                if (idle * 500u >= g_ts_freq) g_ts_drops++;   /* 2 ms or more */
            }
        }
        if (te > g_ts_last_end) g_ts_last_end = te;
    }
    const unsigned long long now = ps3_qpc_us();
    if (!g_ts_report_at) g_ts_report_at = now + 1000000ull;
    if (now < g_ts_report_at) return;
    const double span = (double)(now - g_ts_report_at + 1000000ull);   /* us */
    g_ts_report_at = now + 1000000ull;
    const double f = (double)g_ts_freq / 1e6;   /* ticks per us */
    const double busy_us = g_ts_busy / f;
    const LONG wc = InterlockedExchange(&g_warm_chunks, 0);
    const LONG64 wus = InterlockedExchange64(&g_warm_us, 0);
    char line[192];
    snprintf(line, sizeof line, "gpu %.1f %.1f %.2f %u %u %ld %.1f", 100.0 * busy_us / span, g_ts_idle / f / 1000.0,
             g_ts_maxidle / f / 1000.0, g_ts_drops, g_ts_submits, (long)wc, wus / 1000.0);
    if (getenv("LD_PRESENT_LOG")) ps3_perf_note("%s", line); else fprintf(stderr, "[live-draw] %s\n", line);
    g_ts_busy = g_ts_idle = g_ts_maxidle = 0; g_ts_drops = g_ts_submits = 0;
}

/* GPU power smoothing (LD_GPU_WARM=<0..4>, Demon's Souls NOTES fix 203). Between frames our GPU work stops
 * completely until the next frame's first kick (see ld_pipe_mode), so the card falls toward idle and jumps back
 * to full load 60+ times a second. On some PCs those power steps trip the power supply's protection (a hard
 * power-off), while games that keep the GPU busy run for hours. A thread of its own fills those gaps: whenever
 * every list this renderer submitted has finished, it submits one short chunk (about 0.3 ms) of arithmetic with
 * no memory traffic on the same queue, and waits for it before the next. Same queue: a chunk never runs beside
 * frame work, so the peak does not rise -- only the floor between frames does. A frame submitted meanwhile waits
 * for at most that one chunk. Levels 1-4 = how much of the GPU a chunk keeps busy (more = a higher floor and
 * more watts). It runs from the start, before the first frame is shown (boot and loading screens were the
 * gap that still cut power: the Spider-Man port at boot), and stops only while the window is minimised or gone
 * and nothing is presented (closing), starting again with the next frame or when the window is back.
 * Off by default: it costs power and heat, and a PC without the problem does not need it. */
static int g_warm_level;
static ID3D12RootSignature* g_warm_rs;
static ID3D12PipelineState* g_warm_pso;
static ID3D12Resource* g_warm_buf;
static volatile unsigned long long g_ld_last_present_us;
static HWND g_ld_hwnd;                 /* the game window (defined again below: a C tentative definition) */
static DWORD WINAPI ld_warm_thread(LPVOID unused)
{
    (void)unused;
    ps3_thread_name("rsx gpu warm");
    ID3D12CommandAllocator* al = NULL; ID3D12GraphicsCommandList* li = NULL; ID3D12Fence* wf = NULL;
    HANDLE ev_w = CreateEventA(NULL, FALSE, FALSE, NULL), ev_m = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (FAILED(g.dev->lpVtbl->CreateCommandAllocator(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                   &IID_ID3D12CommandAllocator, (void**)&al)) ||
        FAILED(g.dev->lpVtbl->CreateCommandList(g.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, NULL,
                   &IID_ID3D12GraphicsCommandList, (void**)&li)) ||
        FAILED(li->lpVtbl->Close(li)) ||
        FAILED(g.dev->lpVtbl->CreateFence(g.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&wf)) ||
        !ev_w || !ev_m) {
        fprintf(stderr, "[live-draw] GPU power smoothing: setup failed, off\n");
        return 0;
    }
    static const u32 groups_for_level[5] = {0, 128, 512, 2048, 8192};
    const u32 groups = groups_for_level[g_warm_level];
    u32 iters = 2000;                  /* adjusted so one chunk takes about 0.3 ms */
    u64 wv = 0;
    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
    for (;;) {
        const unsigned long long now = ps3_qpc_us();
        const int presenting = g_ld_last_present_us && now - g_ld_last_present_us <= 250000ull;
        const HWND wnd = g_ld_hwnd;
        const int shown = wnd && IsWindow(wnd) && !IsIconic(wnd);   /* boot / loading: no frames yet, still warm */
        if (!g.ready || !(presenting || shown)) { Sleep(20); continue; }
        const u64 pub = g_ld_fence_pub;
        if (g.fence->lpVtbl->GetCompletedValue(g.fence) < pub) {   /* frame work still running: wait for it */
            if (SUCCEEDED(g.fence->lpVtbl->SetEventOnCompletion(g.fence, pub, ev_m))) WaitForSingleObject(ev_m, 4);
            continue;
        }
        if (FAILED(al->lpVtbl->Reset(al)) || FAILED(li->lpVtbl->Reset(li, al, g_warm_pso))) { Sleep(20); continue; }
        li->lpVtbl->SetComputeRootSignature(li, g_warm_rs);
        li->lpVtbl->SetComputeRoot32BitConstant(li, 0, iters, 0);
        li->lpVtbl->SetComputeRootUnorderedAccessView(li, 1, g_warm_buf->lpVtbl->GetGPUVirtualAddress(g_warm_buf));
        li->lpVtbl->Dispatch(li, groups, 1, 1);
        if (FAILED(li->lpVtbl->Close(li))) { Sleep(20); continue; }
        ID3D12CommandList* l1[] = {(ID3D12CommandList*)li};
        LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
        g.queue->lpVtbl->ExecuteCommandLists(g.queue, 1, l1);
        g.queue->lpVtbl->Signal(g.queue, wf, ++wv);
        if (wf->lpVtbl->GetCompletedValue(wf) < wv) {
            wf->lpVtbl->SetEventOnCompletion(wf, wv, ev_w);
            if (WaitForSingleObject(ev_w, 200) != WAIT_OBJECT_0) continue;   /* device trouble: try again later */
        }
        QueryPerformanceCounter(&t1);
        const LONG64 us = (LONG64)((t1.QuadPart - t0.QuadPart) * 1000000 / qf.QuadPart);
        InterlockedIncrement(&g_warm_chunks); InterlockedAdd64(&g_warm_us, us);
        /* aim at 0.3 ms a chunk: short enough that a frame waiting behind one does not notice */
        if (us > 450 && iters > 50) iters = iters * 3 / 4;
        else if (us < 200 && iters < 2000000) iters = iters * 5 / 4 + 1;
    }
}
static void ld_warm_start(void)
{
    const char* e = getenv("LD_GPU_WARM");
    g_warm_level = e ? atoi(e) : 0;
    if (g_warm_level <= 0) { g_warm_level = 0; return; }
    if (g_warm_level > 4) g_warm_level = 4;
    static const char src[] =
        "RWByteAddressBuffer o : register(u0);\n"
        "cbuffer C : register(b0) { uint iters; };\n"
        "[numthreads(64, 1, 1)]\n"
        "void main(uint3 id : SV_DispatchThreadID) {\n"
        "    float a = id.x * 1e-7f, b = 1.0001f;\n"
        "    [loop] for (uint i = 0; i < iters; i++) { a = mad(a, b, 1e-7f); b = mad(b, 0.99999f, 1e-6f); }\n"
        "    if (a == 12345.678f) o.Store(id.x * 4 % 65536, asuint(a));\n"   /* never true; keeps the loop */
        "}\n";
    ID3DBlob* cs = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3DCompile(src, sizeof(src) - 1u, "ld_gpu_warm", NULL, NULL, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
        fprintf(stderr, "[live-draw] GPU power smoothing: shader failed: %s\n",
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        return;
    }
    if (err) err->lpVtbl->Release(err);
    D3D12_ROOT_PARAMETER p[2] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.ShaderRegister = 0; p[0].Constants.Num32BitValues = 1;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    p[1].Descriptor.ShaderRegister = 0;
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {0}; rsd.NumParameters = 2; rsd.pParameters = p;
    ID3DBlob* sig = NULL;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
    if (err) err->lpVtbl->Release(err);
    if (SUCCEEDED(hr)) {
        hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                                                &IID_ID3D12RootSignature, (void**)&g_warm_rs);
        sig->lpVtbl->Release(sig);
    }
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {0};
        pd.pRootSignature = g_warm_rs;
        pd.CS.pShaderBytecode = cs->lpVtbl->GetBufferPointer(cs); pd.CS.BytecodeLength = cs->lpVtbl->GetBufferSize(cs);
        hr = g.dev->lpVtbl->CreateComputePipelineState(g.dev, &pd, &IID_ID3D12PipelineState, (void**)&g_warm_pso);
    }
    cs->lpVtbl->Release(cs);
    if (SUCCEEDED(hr)) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = 65536;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        hr = g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void**)&g_warm_buf);
    }
    if (FAILED(hr) || !CreateThread(NULL, 0, ld_warm_thread, NULL, 0, NULL)) {
        fprintf(stderr, "[live-draw] GPU power smoothing: setup failed (hr=0x%08lX), off\n", (unsigned long)hr);
        return;
    }
    fprintf(stderr, "[live-draw] GPU power smoothing on: level %d (LD_GPU_WARM)\n", g_warm_level);
    ps3_perf_note("info gpu_warm %d", g_warm_level);
}

static void ld_flush(ld_flush_reason reason)
{
    if (reason < LD_FLUSH_REASON_COUNT) g_ldfs_n[reason]++;
    ld_ts_complete();
#if defined(YZ_PERF_PROFILE)
    const LONGLONG flush_begin = ld_profile_qpc();
    g_ld_profile.total.flush_reason[reason]++;
    ld_profile_note_ring_highwater();
#else
    (void)reason;
#endif
    ld_occ_resolve();
    ld_ts_close();
    const HRESULT close_hr = g.list->lpVtbl->Close(g.list);
    if (FAILED(close_hr)) {
        fprintf(stderr,
                "[d3d-fail] command-list Close hr=0x%08lX frame=%u\n",
                (unsigned long)close_hr, g_ld_frames);
        ld_dump_dred("Close", close_hr);
        g.ready = 0;
        return;
    }
    ID3D12CommandList* lists[] = {(ID3D12CommandList*)g.list};
    ld_ecl(lists, "ecl f");   /* fix 129 */
    const u64 v = ++g.fence_value;
    const HRESULT signal_hr =
        g.queue->lpVtbl->Signal(g.queue, g.fence, v);
    if (FAILED(signal_hr)) {
        fprintf(stderr,
                "[d3d-fail] queue Signal hr=0x%08lX frame=%u\n",
                (unsigned long)signal_hr, g_ld_frames);
        ld_dump_dred("Signal", signal_hr);
        g.ready = 0;
        return;
    }
    g_ld_fence_pub = v;
    /* Frame pipelining (ld_pipe_present below): a present returns without
     * waiting for its own frame. */
    if (reason == LD_FLUSH_PRESENT && ld_pipe_on()) {
        ld_drain_info_queue("flush");
        ld_pipe_present(v);
        return;
    }
    if (g.fence->lpVtbl->GetCompletedValue(g.fence) < v) {
#if defined(YZ_PERF_PROFILE)
        const LONGLONG wait_begin = ld_profile_qpc();
#endif
        const HRESULT event_hr =
            g.fence->lpVtbl->SetEventOnCompletion(
                g.fence, v, g.fence_event);
        if (FAILED(event_hr)) {
            fprintf(stderr,
                    "[d3d-fail] fence SetEventOnCompletion "
                    "hr=0x%08lX frame=%u\n",
                    (unsigned long)event_hr, g_ld_frames);
            ld_dump_dred("SetEventOnCompletion", event_hr);
            g.ready = 0;
            return;
        }
        { LARGE_INTEGER w0, w1; QueryPerformanceCounter(&w0);
          WaitForSingleObject(g.fence_event, INFINITE);
          QueryPerformanceCounter(&w1); g_ldfs_wait += w1.QuadPart - w0.QuadPart;
          LARGE_INTEGER f; QueryPerformanceFrequency(&f);   /* fix 129 */
          const unsigned long long us = (unsigned long long)((w1.QuadPart - w0.QuadPart) * 1000000 / f.QuadPart);
          if (us >= 30000) ld_slow_note("fwait f", us); }
#if defined(YZ_PERF_PROFILE)
        const u64 wait_ticks = (u64)(ld_profile_qpc() - wait_begin);
        g_ld_profile.total.fence_wait_qpc += wait_ticks;
        g_ld_profile.total.fence_reason_qpc[reason] += wait_ticks;
#endif
    }
    ld_drain_info_queue("flush");
    ld_occ_complete();
    /* Dynamic guest textures can replace a cached D3D resource while an
     * earlier draw in this command list still references the old one.  The
     * fence above is the first safe point at which those old resources may be
     * released. */
    for (u32 i = 0; i < g.n_retired_textures; i++)
        g.retired_textures[i]->lpVtbl->Release(g.retired_textures[i]);
    g.n_retired_textures = 0;
    g.alloc->lpVtbl->Reset(g.alloc);
    for (u32 k = 0; k < g_ld_kick_n; k++)   /* complete: the fence above covers every kick */
        g_ld_kick_alloc[k]->lpVtbl->Reset(g_ld_kick_alloc[k]);
    g_ld_kick_n = 0;
    g_ld_kick_draws = 0;
    g.list->lpVtbl->Reset(g.list, g.alloc, NULL);
    ld_ts_open();
    g.upload_used = 0;
#if defined(YZ_PERF_PROFILE)
    const u64 flush_ticks = (u64)(ld_profile_qpc() - flush_begin);
    g_ld_profile.total.flush_qpc += flush_ticks;
    g_ld_profile.total.flush_reason_qpc[reason] += flush_ticks;
#endif
}

/* Called after each draw: submit the recorded work without waiting once
 * LD_KICK_DRAWS draws have accumulated (see LD_KICK_ALLOCS above). */
static int ld_kick_now(void);
static void ld_kick_after_draw(void)
{
    /* Early write-back (see ld_pipe_present): drawing moved off a small FP32
     * target -- copy it out now and submit, so its data is ready long before
     * the present. */
    int force = 0;
    if (ld_pipe_mode() == 2) {
        static u32 last = 0xFFFFFFFFu;
        const u32 cur = g_ld_last_draw_target;
        if (cur != last) {
            if (last < g.n_surfaces && ld_rt_writeback_record_one(last)) { force = 1; g_ld_wb_unkicked = 1; }
            last = cur;
        }
    }
    static int every = -1;
    if (every < 0) { const char* e = getenv("LD_KICK_DRAWS"); every = e ? atoi(e) : 128;   /* fix 55: was 64 */
                     if (every < 0) every = 0;
                     fprintf(stderr, "[live-draw] mid-frame kick every %d draws%s\n", every, every ? "" : " (off)"); }
    if (!every) every = 0x7FFFFFFF;   /* kicks off: only the early write-back ones */
    if ((++g_ld_kick_draws < (u32)every && !force) || g_ld_kick_n >= LD_KICK_ALLOCS)
        return;
    ld_kick_now();
}

/* Submit what is recorded so far without waiting, on the next kick allocator (none left or
 * none creatable: 0, nothing submitted). The list starts empty again; draws set their own state. */
static int ld_kick_now(void)
{
    if (g_ld_kick_n >= LD_KICK_ALLOCS) return 0;
    ID3D12CommandAllocator** next = &g_ld_kick_alloc[g_ld_kick_n];
    if (!*next && FAILED(g.dev->lpVtbl->CreateCommandAllocator(
            g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)next))) {
        *next = NULL;
        return 0;
    }
    ld_occ_resolve();
    ld_ts_close();
    if (FAILED(g.list->lpVtbl->Close(g.list))) { g.ready = 0; return 0; }
    ID3D12CommandList* lists[] = {(ID3D12CommandList*)g.list};
    ld_ecl(lists, "ecl k");   /* fix 129 */
    g.queue->lpVtbl->Signal(g.queue, g.fence, ++g.fence_value);
    g_ld_fence_pub = g.fence_value;
    g.list->lpVtbl->Reset(g.list, *next, NULL);
    ld_ts_open();
    g_ld_kick_n++;
    g_ld_kick_draws = 0;
    g_ld_kicks_total++;
    if (g_ld_wb_unkicked) { g_ld_wb_early_v = g.fence_value; g_ld_wb_unkicked = 0; }
    return 1;
}

/* Public wrapper for the RSX SET_REFERENCE / sync fence: block until the GPU
 * has finished all queued draws (mirrors RPCS3 nv406e::set_reference's sync(),
 * RSXThread.cpp), so the game's REF poll advances only after the GPU has really
 * caught up. Without it our async consumer writes REF instantly and races ahead
 * of real GPU time (measured: ours skips the fence wait RPCS3 performs). Gated
 * at the call site by RSX_FENCE_SYNC. */
void rsx_live_draw_flush(void)
{
    if (g.ready) ld_flush(LD_FLUSH_GUEST_REFERENCE);
}

static void retire_texture(ID3D12Resource* tex)
{
    if (!tex) return;
    if (g.n_retired_textures >= MAX_RETIRED_TEXTURES)
        ld_flush(LD_FLUSH_RETIRE_QUEUE);
    g.retired_textures[g.n_retired_textures++] = tex;
    ld_profile_note_ring_highwater();
}

/* ---------------------------------------------------------------------------
 * texture upload (single-level + mip)
 * -----------------------------------------------------------------------*/
static u32 log2_u32(u32 v) { u32 n = 0; while (v > 1) { v >>= 1; n++; } return n; }
static u32 morton_index(u32 x, u32 y, u32 lw, u32 lh)
{
    u32 idx = 0, shift = 0;
    while (lw || lh) {
        if (lw) { idx |= (x & 1) << shift; x >>= 1; shift++; lw--; }
        if (lh) { idx |= (y & 1) << shift; y >>= 1; shift++; lh--; }
    }
    return idx;
}
static u8 remap_comp(const u8 s[4], u32 remap, u32 comp)
{
    const u32 op  = (remap >> (8 + comp * 2)) & 3;
    const u32 sel = (remap >> (comp * 2)) & 3;
    if (op == 0) return 0;
    if (op == 1) return 255;
    return s[sel];
}
static void decode_texel(u32 base_fmt, const u8* p, u32 remap, u8 d[4])
{
    u8 s[4];
    switch (base_fmt) {
    /* B8 is one channel. Broadcasting it to alpha as well is arguably more
     * faithful (the YUV movie combine shader samples each plane's .w), but
     * DO NOT do it until the USM decode actually fills those planes: while
     * they are empty it only makes the garbage VISIBLE, putting green noise
     * behind the title screen and every other movie-backed UI. Tried
     * 2026-09-01, reverted the same session. See ydkj-live-draw-rebuild. */
    case TEX_FMT_B8: s[0] = 255; s[1] = s[2] = s[3] = p[0]; break;
    case TEX_FMT_A4R4G4B4: {
        const u16 v = (u16)((p[0] << 8) | p[1]);
        s[0] = (u8)(((v >> 12) & 0xF) * 17); s[1] = (u8)(((v >> 8) & 0xF) * 17);
        s[2] = (u8)(((v >> 4) & 0xF) * 17);  s[3] = (u8)((v & 0xF) * 17); break;
    }
    case TEX_FMT_A1R5G5B5: {
        const u16 v = (u16)((p[0] << 8) | p[1]);
        /* LD_FORCE_A1_OPAQUE=1: experiment, not a fix. A PS1 15-bit pixel uses
         * the top bit as a semi-transparency FLAG, and it is clear for ordinary
         * opaque pixels -- so decoding it as A1R5G5B5 alpha gives alpha=0 for
         * essentially the whole framebuffer. If the pipeline then blends on
         * source alpha, every pixel is discarded and the surface reads black,
         * which is exactly what LD_SURF_DUMP reports for all nine surfaces.
         * This flips alpha to opaque so that theory can be tested in one run
         * instead of argued about. */
        { static int fo = -1;
          if (fo < 0) fo = getenv("LD_FORCE_A1_OPAQUE") ? 1 : 0;
          s[0] = fo ? 255 : ((v & 0x8000) ? 255 : 0); }
        s[1] = (u8)(((v >> 10) & 0x1F) * 255 / 31);
        s[2] = (u8)(((v >> 5) & 0x1F) * 255 / 31);
        s[3] = (u8)((v & 0x1F) * 255 / 31); break;
    }
    case TEX_FMT_R5G6B5: {
        const u16 v = (u16)((p[0] << 8) | p[1]);
        s[0] = 255;
        s[1] = (u8)(((v >> 11) & 0x1F) * 255 / 31);
        s[2] = (u8)(((v >> 5) & 0x3F) * 255 / 63);
        s[3] = (u8)((v & 0x1F) * 255 / 31); break;
    }
    case TEX_FMT_G8B8:
        s[0] = 255;
        s[1] = s[2] = p[0];
        s[3] = p[1];
        break;
    case RSX_TEX_FMT_W16Z16Y16X16_FLOAT: {
        /* Four big-endian halves, X Y Z W -> R G B A. Values are linear and
         * may exceed 1.0 (these are render targets), so clamp rather than
         * wrap. Decoded to 8-bit because the cache is RGBA8 throughout. */
        for (int c = 0; c < 4; c++) {
            const u16 hbits = (u16)((p[c * 2] << 8) | p[c * 2 + 1]);
            const int  exp  = (hbits >> 10) & 0x1F;
            const int  man  = hbits & 0x3FF;
            float f;
            if (exp == 0)        f = (float)man * (1.0f / 16384.0f) * (1.0f / 64.0f);
            else if (exp == 31)  f = 1.0f;
            else {
                float m = 1.0f + (float)man / 1024.0f;
                int   e = exp - 15;
                while (e > 0) { m *= 2.0f; e--; }
                while (e < 0) { m *= 0.5f; e++; }
                f = m;
            }
            if (hbits & 0x8000) f = 0.0f;   /* negative -> clamp to zero */
            if (f > 1.0f) f = 1.0f;
            /* s[] is A,R,G,B; the halves arrive X,Y,Z,W = R,G,B,A. */
            const u8 v = (u8)(f * 255.0f + 0.5f);
            if (c == 3) s[0] = v; else s[c + 1] = v;
        }
        break;
    }
    case TEX_FMT_DEPTH24_D8: s[0] = 255; s[1] = s[2] = s[3] = p[0]; break;
    default: s[0] = p[0]; s[1] = p[1]; s[2] = p[2]; s[3] = p[3]; break;
    }
    d[0] = remap_comp(s, remap, 1);
    d[1] = remap_comp(s, remap, 2);
    d[2] = remap_comp(s, remap, 3);
    d[3] = remap_comp(s, remap, 0);
}

typedef struct { u32 w, h; const u8* data; u32 row_bytes, rows; } tex_level_t;

/* Texture creation per frame, for the perf log ("texc <textures> <ms>", NOTES fix 62): arriving
 * somewhere new creates dozens at once, and each CreateCommittedResource is a driver allocation. */
extern unsigned long long ps3_qpc_us(void);

/* ---------------------------------------------------------------------------
 * Guest textures in large heaps (Demon's Souls NOTES fix 63).
 *
 * Each CreateCommittedResource is its own driver allocation, ~0.37 ms; arriving in Boletaria 1-1
 * and running into the first soldiers created ~200 textures in a few frames (one 95 ms frame,
 * ~70 ms of it this). Now textures are placed resources in LD_TEX_HEAP_MB (default 64) MB heaps:
 * one heap allocation serves hundreds of textures and CreatePlacedResource is cheap.
 *
 * Freeing: textures are already released only after the GPU is done with them (retire list +
 * fence), so a block can be reused once its resource is destroyed. Each placed texture carries a
 * private-data object (SetPrivateDataInterface); D3D12 releases it when the resource dies, and its
 * last Release returns the block -- no release site had to change. A texture whose mips would not
 * all fit in the upload ring (the copy loop stops there) stays committed, so placed memory is
 * always fully written before use. LD_TEX_PLACED=0 = committed for every texture, as before.
 * ------------------------------------------------------------------------*/
#define TEXH_UNIT 4096u                          /* allocation granule (small-resource alignment) */
typedef struct { u32 off, len; } texh_ext_t;     /* in units */
typedef struct {
    ID3D12Heap* heap;
    u32 units;
    texh_ext_t* free;                            /* sorted by off, coalesced */
    u32 n_free, cap_free;
} texh_t;
static texh_t g_texh[64];
static u32 g_n_texh;
static SRWLOCK g_texh_lock = SRWLOCK_INIT;
static int g_texh_on = -1;
static u32 g_texh_mb = 64;
static unsigned long long g_texh_placed, g_texh_fallback;
static volatile LONG64 g_texh_freed;

static int texh_alloc_in(texh_t* h, u32 len, u32 align, u32* out)
{
    for (u32 i = 0; i < h->n_free; i++) {
        texh_ext_t* e = &h->free[i];
        const u32 start = (e->off + align - 1) / align * align;
        if (start + len > e->off + e->len) continue;
        const u32 end = start + len, e_end = e->off + e->len;
        if (start == e->off && end == e_end) {                      /* whole extent */
            memmove(e, e + 1, (h->n_free - i - 1) * sizeof *e); h->n_free--;
        } else if (start == e->off) { e->off = end; e->len = e_end - end; }
        else if (end == e_end) { e->len = start - e->off; }
        else {                                                       /* split in two */
            if (h->n_free == h->cap_free) {
                texh_ext_t* nf = (texh_ext_t*)realloc(h->free, (h->cap_free * 2) * sizeof *nf);
                if (!nf) return 0;
                h->free = nf; h->cap_free *= 2; e = &h->free[i];
            }
            memmove(e + 2, e + 1, (h->n_free - i - 1) * sizeof *e); h->n_free++;
            h->free[i + 1].off = end; h->free[i + 1].len = e_end - end;
            e->len = start - e->off;
        }
        *out = start;
        return 1;
    }
    return 0;
}

static void texh_free(u32 hi, u32 off, u32 len)
{
    AcquireSRWLockExclusive(&g_texh_lock);
    texh_t* h = &g_texh[hi];
    u32 i = 0;
    while (i < h->n_free && h->free[i].off < off) i++;
    const int join_prev = i > 0 && h->free[i - 1].off + h->free[i - 1].len == off;
    const int join_next = i < h->n_free && off + len == h->free[i].off;
    if (join_prev && join_next) {
        h->free[i - 1].len += len + h->free[i].len;
        memmove(&h->free[i], &h->free[i + 1], (h->n_free - i - 1) * sizeof h->free[0]); h->n_free--;
    } else if (join_prev) h->free[i - 1].len += len;
    else if (join_next) { h->free[i].off = off; h->free[i].len += len; }
    else {
        if (h->n_free == h->cap_free) {
            texh_ext_t* nf = (texh_ext_t*)realloc(h->free, (h->cap_free * 2) * sizeof *nf);
            if (!nf) { ReleaseSRWLockExclusive(&g_texh_lock); return; }   /* leak the block */
            h->free = nf; h->cap_free *= 2;
        }
        memmove(&h->free[i + 1], &h->free[i], (h->n_free - i) * sizeof h->free[0]); h->n_free++;
        h->free[i].off = off; h->free[i].len = len;
    }
    ReleaseSRWLockExclusive(&g_texh_lock);
}

/* The private-data object: its last Release (when D3D12 destroys the texture) frees the block. */
typedef struct texh_tag { const struct texh_tag_vtbl* vt; volatile LONG ref; u32 hi, off, len; } texh_tag_t;
typedef struct texh_tag_vtbl {
    HRESULT (STDMETHODCALLTYPE* QueryInterface)(texh_tag_t*, REFIID, void**);
    ULONG (STDMETHODCALLTYPE* AddRef)(texh_tag_t*);
    ULONG (STDMETHODCALLTYPE* Release)(texh_tag_t*);
} texh_tag_vtbl;
static HRESULT STDMETHODCALLTYPE texh_tag_qi(texh_tag_t* t, REFIID iid, void** out)
{
    if (IsEqualIID(iid, &IID_IUnknown)) { *out = t; InterlockedIncrement(&t->ref); return S_OK; }
    *out = NULL; return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE texh_tag_addref(texh_tag_t* t) { return (ULONG)InterlockedIncrement(&t->ref); }
static ULONG STDMETHODCALLTYPE texh_tag_release(texh_tag_t* t)
{
    const LONG r = InterlockedDecrement(&t->ref);
    if (r == 0) { texh_free(t->hi, t->off, t->len); free(t); InterlockedIncrement64(&g_texh_freed); }
    return (ULONG)r;
}
static const texh_tag_vtbl g_texh_tag_vtbl = { texh_tag_qi, texh_tag_addref, texh_tag_release };
/* {6A0E8F31-3C5B-4C1D-9B7E-62D0F3A9C541} */
static const GUID g_texh_guid = { 0x6a0e8f31, 0x3c5b, 0x4c1d, { 0x9b, 0x7e, 0x62, 0xd0, 0xf3, 0xa9, 0xc5, 0x41 } };

/* A texture placed in a heap, or NULL (caller makes it committed). Renderer thread only. */
static ID3D12Resource* texh_create(D3D12_RESOURCE_DESC* rd)
{
    if (g_texh_on < 0) {
        const char* e = getenv("LD_TEX_PLACED"); g_texh_on = !(e && *e == '0');
        const char* m = getenv("LD_TEX_HEAP_MB"); if (m && atoi(m) >= 8) g_texh_mb = (u32)atoi(m);
    }
    if (!g_texh_on) return NULL;
    rd->Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    D3D12_RESOURCE_ALLOCATION_INFO ai;
    g.dev->lpVtbl->GetResourceAllocationInfo(g.dev, &ai, 0, 1, rd);
    if (ai.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {     /* not small: 64 KB */
        rd->Alignment = 0;
        g.dev->lpVtbl->GetResourceAllocationInfo(g.dev, &ai, 0, 1, rd);
    }
    if (ai.SizeInBytes == UINT64_MAX || ai.SizeInBytes > (u64)g_texh_mb * 1024 * 1024 / 4) {
        rd->Alignment = 0; g_texh_fallback++; return NULL;              /* huge: own allocation */
    }
    const u32 len = (u32)((ai.SizeInBytes + TEXH_UNIT - 1) / TEXH_UNIT);
    const u32 align = (u32)(ai.Alignment / TEXH_UNIT);
    u32 hi = 0, off = 0; int got = 0;
    AcquireSRWLockExclusive(&g_texh_lock);
    for (hi = 0; hi < g_n_texh && !got; ) { if (texh_alloc_in(&g_texh[hi], len, align ? align : 1, &off)) got = 1; else hi++; }
    if (!got && g_n_texh < sizeof g_texh / sizeof g_texh[0]) {
        D3D12_HEAP_DESC hd = {0};
        hd.SizeInBytes = (u64)g_texh_mb * 1024 * 1024;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        texh_t* h = &g_texh[g_n_texh];
        const unsigned long long t0 = ps3_qpc_us();
        if (SUCCEEDED(g.dev->lpVtbl->CreateHeap(g.dev, &hd, &IID_ID3D12Heap, (void**)&h->heap))) {
            h->units = (u32)(hd.SizeInBytes / TEXH_UNIT);
            h->cap_free = 64; h->free = (texh_ext_t*)malloc(h->cap_free * sizeof *h->free);
            if (h->free) {
                h->free[0].off = 0; h->free[0].len = h->units; h->n_free = 1;
                fprintf(stderr, "[tex-heap] heap %u: %u MB (%.1f ms); so far %llu placed, %llu freed\n",
                        g_n_texh, g_texh_mb, (ps3_qpc_us() - t0) / 1000.0,
                        g_texh_placed, (unsigned long long)g_texh_freed);
                hi = g_n_texh++;
                got = texh_alloc_in(h, len, align ? align : 1, &off);
            } else { h->heap->lpVtbl->Release(h->heap); h->heap = NULL; }
        } else {
            g_texh_on = 0;
            fprintf(stderr, "[tex-heap] CreateHeap failed: committed textures from now on\n");
        }
    }
    ReleaseSRWLockExclusive(&g_texh_lock);
    if (!got) { rd->Alignment = 0; g_texh_fallback++; return NULL; }
    ID3D12Resource* tex = NULL;
    if (FAILED(g.dev->lpVtbl->CreatePlacedResource(g.dev, g_texh[hi].heap, (u64)off * TEXH_UNIT, rd,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                   &IID_ID3D12Resource, (void**)&tex))) {
        texh_free(hi, off, len); rd->Alignment = 0; g_texh_fallback++; return NULL;
    }
    texh_tag_t* tag = (texh_tag_t*)malloc(sizeof *tag);
    if (!tag) { tex->lpVtbl->Release(tex); texh_free(hi, off, len); rd->Alignment = 0; return NULL; }
    tag->vt = &g_texh_tag_vtbl; tag->ref = 1; tag->hi = hi; tag->off = off; tag->len = len;
    if (FAILED(tex->lpVtbl->SetPrivateDataInterface(tex, &g_texh_guid, (const IUnknown*)tag))) {   /* AddRefs */
        tex->lpVtbl->Release(tex); free(tag); texh_free(hi, off, len);
        rd->Alignment = 0; g_texh_fallback++; return NULL;
    }
    texh_tag_release(tag);   /* now owned by the resource */
    g_texh_placed++;
    return tex;
}
static u32 g_ld_frame_texc_n;
static unsigned long long g_ld_frame_texc_us;

static ID3D12Resource* create_texture_mipped(DXGI_FORMAT fmt, const tex_level_t* lv, u32 n)
{
    if (n == 0) return NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = lv[0].w; rd.Height = lv[0].h; rd.DepthOrArraySize = 1;
    rd.MipLevels = (u16)n; rd.Format = fmt; rd.SampleDesc.Count = 1;
    ID3D12Resource* tex = NULL;
    const unsigned long long tc0 = ps3_qpc_us();
    /* Placed in a heap (fix 63) when every level fits in the upload ring now -- the copy loop stops
     * at a full ring, and placed memory is not cleared, so it must be written completely. */
    int fits = 1;
    { u64 at = g.upload_used;
      for (u32 m = 0; m < n; m++) {
          at = (at + 511) & ~(u64)511;
          at += (u64)((lv[m].row_bytes + 255) & ~255u) * lv[m].rows;
      }
      fits = at <= UPLOAD_SIZE;
      for (u32 m = 1; m < n && fits; m++) {
          const u32 dw = lv[0].w >> m ? lv[0].w >> m : 1, dh = lv[0].h >> m ? lv[0].h >> m : 1;
          if (lv[m].w < dw || lv[m].h < dh) fits = 0;   /* copy would leave part of it unwritten */
      } }
    HRESULT chr = S_OK;
    if (fits) tex = texh_create(&rd);
    if (tex) {   /* reused heap memory: tell the GPU the old occupant is gone */
        D3D12_RESOURCE_BARRIER ab = {0};
        ab.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        ab.Aliasing.pResourceAfter = tex;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &ab);
    } else
        chr = g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                     &IID_ID3D12Resource, (void**)&tex);
    g_ld_frame_texc_n++;
    g_ld_frame_texc_us += ps3_qpc_us() - tc0;
    if (FAILED(chr))
        return NULL;
    for (u32 m = 0; m < n; m++) {
        const u32 pitch = (lv[m].row_bytes + 255) & ~255u;
        const u32 start = (g.upload_used + 511) & ~511u;
        if ((u64)start + (u64)pitch * lv[m].rows > UPLOAD_SIZE) break;
        for (u32 y = 0; y < lv[m].rows; y++)
            memcpy(g.upload_mapped + start + (size_t)y * pitch,
                   lv[m].data + (size_t)y * lv[m].row_bytes, lv[m].row_bytes);
        D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
        src.pResource = g.upload; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = start;
        src.PlacedFootprint.Footprint.Format = fmt;
        src.PlacedFootprint.Footprint.Width = lv[m].w;
        src.PlacedFootprint.Footprint.Height = lv[m].h;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = pitch;
        dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = m;
        g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);
        g.upload_used = start + pitch * lv[m].rows;
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.texture_upload_bytes +=
            (u64)pitch * lv[m].rows;
#endif
        ld_profile_note_ring_highwater();
    }
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    return tex;
}

/* Cubemap faces are stored face-major in guest memory. D3D12 subresources use
 * that same order: face * mip_count + mip. */
static ID3D12Resource* create_texture_cube(
    DXGI_FORMAT fmt, const tex_level_t* lv, u32 n_mips)
{
    if (!n_mips) return NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = lv[0].w; rd.Height = lv[0].h; rd.DepthOrArraySize = 6;
    rd.MipLevels = (u16)n_mips; rd.Format = fmt; rd.SampleDesc.Count = 1;
    ID3D12Resource* tex = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&tex)))
        return NULL;
    for (u32 face = 0; face < 6; face++) {
        for (u32 mip = 0; mip < n_mips; mip++) {
            const tex_level_t* level = &lv[face * n_mips + mip];
            const u32 pitch = (level->row_bytes + 255) & ~255u;
            const u32 start = (g.upload_used + 511) & ~511u;
            if ((u64)start + (u64)pitch * level->rows > UPLOAD_SIZE) {
                tex->lpVtbl->Release(tex);
                return NULL;
            }
            for (u32 y = 0; y < level->rows; y++)
                memcpy(g.upload_mapped + start + (size_t)y * pitch,
                       level->data + (size_t)y * level->row_bytes,
                       level->row_bytes);
            D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
            src.pResource = g.upload;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = start;
            src.PlacedFootprint.Footprint.Format = fmt;
            src.PlacedFootprint.Footprint.Width = level->w;
            src.PlacedFootprint.Footprint.Height = level->h;
            src.PlacedFootprint.Footprint.Depth = 1;
            src.PlacedFootprint.Footprint.RowPitch = pitch;
            dst.pResource = tex;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = face * n_mips + mip;
            g.list->lpVtbl->CopyTextureRegion(
                g.list, &dst, 0, 0, 0, &src, NULL);
            g.upload_used = start + pitch * level->rows;
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.texture_upload_bytes +=
                (u64)pitch * level->rows;
#endif
            ld_profile_note_ring_highwater();
        }
    }
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    return tex;
}

static ID3D12Resource* create_texture_rgba(const u8* rgba, u32 w, u32 h)
{
    tex_level_t lv = { w, h, rgba, w * 4, h };
    return create_texture_mipped(DXGI_FORMAT_R8G8B8A8_UNORM, &lv, 1);
}

/* Cube maps (Demon's Souls NOTES fix 146, issue #24): the RSX stores each face as the FULL declared mip
 * chain, and starts every face on a 128-byte boundary (disc TPFs: 5 * align128(chain) + chain). The faces
 * used to be read back to back at total / 6, so faces 1-5 came from the wrong place whenever a chain is
 * not a multiple of 128 bytes (64x64 ARGB with 7 levels: 21844 bytes, stride 21888) or the DXT path cut
 * the chain at 4x4. rsx_texture_cube_face_stride is what rsx_draw_engine and the Metal backend use.
 * 0 = no RSX layout for this format: the caller keeps the old back-to-back reading.
 * LD_CUBE_LOG=1 prints each new (format, size, levels) once with the old and new stride. */
static u32 ld_cube_face_stride(const rsx_dsp_texture* t, u32 old_face_span)
{
    const int linear = (t->format & TEX_FMT_LINEAR) != 0;
    const u32 levels = t->mipmaps ? t->mipmaps : 1;
    const u32 stride = rsx_texture_cube_face_stride(t->format, t->width, t->height, levels,
                                                    linear ? t->pitch : 0);
    static int log_on = -1;
    if (log_on < 0) { const char* e = getenv("LD_CUBE_LOG"); log_on = e && e[0] == '1'; }
    if (log_on) {
        static u32 seen[64]; static int n_seen;
        const u32 key = (t->format & 0xFFu) << 24 ^ t->width << 13 ^ t->height << 2 ^ levels;
        int i = 0;
        while (i < n_seen && seen[i] != key) i++;
        if (i == n_seen && n_seen < 64) {
            seen[n_seen++] = key;
            fprintf(stderr, "[cube] fmt %02X %ux%u mips=%u face %u -> %u\n", t->format & 0xFFu,
                    t->width, t->height, levels, old_face_span, stride);
        }
    }
    return stride;
}

static u32 texture_source_span(const rsx_dsp_texture* t)
{
    const u32 base_fmt = ld_tex_base_fmt(t->format);
    const int linear = (t->format & TEX_FMT_LINEAR) != 0;
    u32 texel_size = 0, block_size = 0;
    switch (base_fmt) {
    case TEX_FMT_DXT1:  block_size = 8; break;
    case TEX_FMT_DXT23:
    case TEX_FMT_DXT45: block_size = 16; break;
    case TEX_FMT_B8: texel_size = 1; break;
    case TEX_FMT_A4R4G4B4:
    case TEX_FMT_A1R5G5B5:
    case TEX_FMT_R5G6B5:
    case TEX_FMT_G8B8: texel_size = 2; break;
    case RSX_TEX_FMT_W16Z16Y16X16_FLOAT: texel_size = 8; break;
    case TEX_FMT_A8R8G8B8:
    case TEX_FMT_DEPTH24_D8: texel_size = 4; break;
    default: return 0;
    }
    if (!t->width || !t->height || t->width > 4096 || t->height > 4096 ||
        t->dimension != 2)
        return 0;
    u32 n_mips = t->mipmaps ? t->mipmaps : 1;
    if (n_mips > 14) n_mips = 14;
    /* A pitch-linear (LN) texture cannot carry a mip chain -- the RSX samples
     * only its base level and ignores the mipmap count in SET_TEXTURE_FORMAT.
     * Honouring that count instead walks `off += pitch * mh` through whatever
     * guest memory follows the base image and builds every lower level out of
     * it, and a minified draw then samples that garbage.
     *
     * Cherry-picked by hand from flow/live-draw 3f4bdb9, where flOw's EULA
     * showed "banded olive stripes with a ghosted second copy of the page".
     * Twisted Metal binds PS1 VRAM pitch-linear (fmt 0xE2/0xE1 carry
     * TEX_FMT_LINEAR) and shows banded green/magenta stripes, which is the same
     * symptom on the same mechanism. */
    if (linear) n_mips = 1;
    if (t->cubemap && block_size) {
        n_mips = 1;
        for (u32 d = (t->width < t->height ? t->width : t->height) / 4;
             d > 1; d >>= 1)
            n_mips++;
        if (t->mipmaps && n_mips > t->mipmaps)
            n_mips = t->mipmaps;
        if (n_mips > 14) n_mips = 14;
    }
    u32 mw = t->width, mh = t->height, span = 0;
    for (u32 m = 0; m < n_mips; m++) {
        if (block_size)
            span += ((mw + 3) / 4) * block_size * ((mh + 3) / 4);
        else {
            const u32 pitch = (m == 0 && linear && t->pitch)
                ? t->pitch : mw * texel_size;
            span += pitch * mh;
        }
        if (mw == 1 && mh == 1) break;
        mw = mw > 1 ? mw >> 1 : 1;
        mh = mh > 1 ? mh >> 1 : 1;
    }
    if (t->cubemap) {
        /* five whole strides, then the last face's full declared chain (fix 146) */
        const int lin = (t->format & TEX_FMT_LINEAR) != 0;
        rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
        const u32 n = rsx_texture_mip_chain(t->format, t->width, t->height, t->mipmaps ? t->mipmaps : 1,
                                            lin ? t->pitch : 0, lv);
        const u32 stride = ld_cube_face_stride(t, span);
        if (n && stride) {
            const u32 chain = lv[n - 1].offset + lv[n - 1].tl.face_bytes;
            const u32 full = stride * 5u + chain;
            return full > span * 6 ? full : span * 6;   /* never less than before */
        }
    }
    return t->cubemap ? span * 6 : span;
}

/* LD_RSTATS=1: per-frame renderer work counters, printed every 300 frames. */
static u64 g_rs_draws, g_rs_key_b, g_rs_src_b, g_rs_copy_b, g_rs_tex_b, g_rs_tex_n;
static u32 g_ld_frame_draws;   /* draws recorded since the last present (perf log, last column) */
static u64 g_rs_miss_empty, g_rs_miss_live, g_rs_miss_old;

static u64 texture_content_hash(const rsx_dsp_texture* t, int* readable)
{
    const u32 span = texture_source_span(t);
    g_rs_tex_b += span; g_rs_tex_n++;
    const u8* src = span ? guest_ptr(t->location, t->offset, span) : NULL;
    if (!src) {
        *readable = 0;
        return 0;
    }
    /* LD_TEXSRC_DBG=1: is the guest data there AT ALL?
     *
     * "Draws execute, forced green fills the screen, the sampled texture is
     * black" keeps arriving as the same question, and the decoded-RGBA dump
     * cannot answer it: that dump lives on the uncompressed path, so a DXT
     * texture -- which is most of a real game's atlas -- never reaches it.
     * Counting non-zero SOURCE bytes covers every format and separates "the
     * upload never happened" from "decode ate it". */
    { static int ts = -1; static int tsn = 0;
      if (ts < 0) ts = getenv("LD_TEXSRC_DBG") ? 1 : 0;
      if (ts && tsn < 16) {
          u32 nz = 0;
          for (u32 q = 0; q < span; q++) if (src[q]) nz++;
          char head[80]; int hn = 0;
          for (u32 q = 0; q < 16 && q < span; q++)
              hn += snprintf(head + hn, sizeof head - hn, "%02X", src[q]);
          fprintf(stderr, "[tex-src] loc=%u off=0x%08X %ux%u fmt=0x%02X mips=%u"
                          " remap=0x%08X filter=0x%08X head=%s"
                          " span=%u nonzero=%u\n",
                  t->location, t->offset, t->width, t->height,
                  t->format & 0xFF, t->mipmaps, t->remap, t->filter, head,
                  span, nz);
          fflush(stderr);
          tsn++;
      } }

    /* One hash per cached texture per presented frame.  Word-at-a-time FNV is
     * deliberately cheap; this is a mutation detector, not a content ID.
     * Four independent lanes over each 32 bytes, folded at the end: one FNV
     * chain is a multiply's latency per 8 bytes, and this was ~13% of the
     * renderer thread in Demon's Souls' Boletarian Palace (NOTES fix 34). Every
     * byte still feeds the hash, so any change is still seen. */
    u64 hash = 1469598103934665603ull;
    u32 i = 0;
    { u64 h0 = hash, h1 = hash ^ 1u, h2 = hash ^ 2u, h3 = hash ^ 3u;
      for (; i + 32 <= span; i += 32) {
          u64 w[4];
          memcpy(w, src + i, sizeof w);
          h0 = (h0 ^ w[0]) * 1099511628211ull;
          h1 = (h1 ^ w[1]) * 1099511628211ull;
          h2 = (h2 ^ w[2]) * 1099511628211ull;
          h3 = (h3 ^ w[3]) * 1099511628211ull;
      }
      hash = (((h0 * 1099511628211ull ^ h1) * 1099511628211ull ^ h2) * 1099511628211ull) ^ h3; }
    for (; i + 8 <= span; i += 8) {
        u64 word;
        memcpy(&word, src + i, sizeof(word));
        hash ^= word;
        hash *= 1099511628211ull;
    }
    for (; i < span; i++) {
        hash ^= src[i];
        hash *= 1099511628211ull;
    }
    *readable = 1;
    return hash;
}

/* Sparse probe of a texture's source: 64 bytes out of every 4 KB, plus the
 * last 64. 0 with *readable = 0 for textures under 32 KB, which are cheap
 * enough to hash in full every frame. */
static u64 texture_sample_hash(const rsx_dsp_texture* t, int* readable)
{
    *readable = 0;
    const u32 span = texture_source_span(t);
    if (span < (32u << 10)) return 0;
    const u8* src = guest_ptr(t->location, t->offset, span);
    if (!src) return 0;
    u64 h = 1469598103934665603ull ^ span;
    for (u32 o = 0; o + 64 <= span; o += 4096) {
        u64 w[8];
        memcpy(w, src + o, sizeof w);
        for (u32 k = 0; k < 8; k++) h = (h ^ w[k]) * 1099511628211ull;
    }
    { u64 w[8]; memcpy(w, src + span - 64, sizeof w);
      for (u32 k = 0; k < 8; k++) h = (h ^ w[k]) * 1099511628211ull; }
    g_rs_tex_b += span / 64;
    *readable = 1;
    return h;
}

/* LD_TEX_HASH_EVERY=1: hash every bound texture in full every frame, as
 * before NOTES fix 48. Default: a texture whose full hash has not changed for
 * 8 checks gets only the sparse probe (texture_sample_hash) per frame and a
 * full hash every 16th frame (staggered by slot); a probe mismatch hashes in
 * full at once. A wholesale rewrite (streaming a new texture into the same
 * address) changes the probe; an edit the probe misses is still found within
 * 16 frames, and a texture that keeps changing stays on full hashes. */
static int ld_tex_adaptive(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_TEX_HASH_EVERY"); on = (e && e[0] == '1') ? 0 : 1; }
    return on;
}

static ID3D12Resource* decode_guest_texture(const rsx_dsp_texture* t, u32 remap)
{
    const u32 base_fmt = ld_tex_base_fmt(t->format);
    const int linear = (t->format & TEX_FMT_LINEAR) != 0;
    const u32 w = t->width, h = t->height;
    /* Dimension 1 is a 1D texture: the same texel layout as a 2D one of height
     * 1 (Demon's Souls' 256x1 A8R8G8B8 colour ramps), so it decodes as one.
     * Dimension 3 (volume) is still unsupported. */
    if (!w || !h || w > 4096 || h > 4096 || (t->dimension != 2 && t->dimension != 1))
        return NULL;
    u32 n_mips = t->mipmaps ? t->mipmaps : 1;
    if (n_mips > 14) n_mips = 14;
    /* A pitch-linear (LN) texture cannot carry a mip chain -- the RSX samples
     * only its base level and ignores the mipmap count in SET_TEXTURE_FORMAT.
     * Honouring that count instead walks `off += pitch * mh` through whatever
     * guest memory follows the base image and builds every lower level out of
     * it, and a minified draw then samples that garbage.
     *
     * Cherry-picked by hand from flow/live-draw 3f4bdb9, where flOw's EULA
     * showed "banded olive stripes with a ghosted second copy of the page".
     * Twisted Metal binds PS1 VRAM pitch-linear (fmt 0xE2/0xE1 carry
     * TEX_FMT_LINEAR) and shows banded green/magenta stripes, which is the same
     * symptom on the same mechanism. */
    if (linear) n_mips = 1;

    if (base_fmt == TEX_FMT_DXT1 || base_fmt == TEX_FMT_DXT23 ||
        base_fmt == TEX_FMT_DXT45) {
        const DXGI_FORMAT dxgi = base_fmt == TEX_FMT_DXT1 ? DXGI_FORMAT_BC1_UNORM
                               : base_fmt == TEX_FMT_DXT23 ? DXGI_FORMAT_BC2_UNORM
                                                           : DXGI_FORMAT_BC3_UNORM;
        const u32 block = base_fmt == TEX_FMT_DXT1 ? 8 : 16;
        const u32 total = texture_source_span(t);
        const u8* src = guest_ptr(t->location, t->offset, total);
        if (!src) return NULL;
        if (t->cubemap) {
            n_mips = 1;
            for (u32 d = (w < h ? w : h) / 4; d > 1; d >>= 1)
                n_mips++;
            if (t->mipmaps && n_mips > t->mipmaps)
                n_mips = t->mipmaps;
            if (n_mips > 14) n_mips = 14;
            const u32 face_stride = ld_cube_face_stride(t, total / 6);   /* fix 146 */
            const u32 face_span = face_stride ? face_stride : total / 6;
            tex_level_t cube_levels[6 * 14];
            u32 level = 0;
            for (u32 face = 0; face < 6; face++) {
                u32 mw = w, mh = h, off = 0;
                for (u32 mip = 0; mip < n_mips; mip++) {
                    const u32 bw = (mw + 3) / 4, bh = (mh + 3) / 4;
                    cube_levels[level].w = (mw + 3) & ~3u;
                    cube_levels[level].h = (mh + 3) & ~3u;
                    cube_levels[level].data =
                        src + (size_t)face * face_span + off;
                    cube_levels[level].row_bytes = bw * block;
                    cube_levels[level].rows = bh;
                    level++;
                    off += bw * block * bh;
                    mw = mw > 1 ? mw >> 1 : 1;
                    mh = mh > 1 ? mh >> 1 : 1;
                }
            }
            return create_texture_cube(dxgi, cube_levels, n_mips);
        }
        tex_level_t levels[14];
        u32 mw = w, mh = h, off = 0, n = 0;
        for (u32 m = 0; m < n_mips; m++) {
            const u32 bw = (mw + 3) / 4, bh = (mh + 3) / 4;
            levels[n].w = (mw + 3) & ~3u;
            levels[n].h = (mh + 3) & ~3u;
            levels[n].data = src + off;
            levels[n].row_bytes = bw * block;
            levels[n].rows = bh;
            n++;
            off += bw * block * bh;
            if (mw == 1 && mh == 1) break;
            mw = mw > 1 ? mw >> 1 : 1;
            mh = mh > 1 ? mh >> 1 : 1;
        }
        return create_texture_mipped(dxgi, levels, n);
    }

    u32 texel_size;
    switch (base_fmt) {
    case TEX_FMT_B8: texel_size = 1; break;
    case TEX_FMT_A4R4G4B4:
    case TEX_FMT_A1R5G5B5:
    case TEX_FMT_R5G6B5:
    case TEX_FMT_G8B8: texel_size = 2; break;
    case TEX_FMT_A8R8G8B8:
    case TEX_FMT_DEPTH24_D8: texel_size = 4; break;
    case RSX_TEX_FMT_W16Z16Y16X16_FLOAT: texel_size = 8; break;
    default: return NULL;
    }
    if (!linear && ((w & (w - 1)) || (h & (h - 1)))) return NULL;
    const u32 span = texture_source_span(t);
    const u8* src = guest_ptr(t->location, t->offset, span);
    if (!src) return NULL;

    if (t->cubemap) {
        u32 available_mips = 1;
        for (u32 mw = w, mh = h; mw > 1 || mh > 1; available_mips++) {
            mw = mw > 1 ? mw >> 1 : 1;
            mh = mh > 1 ? mh >> 1 : 1;
        }
        if (n_mips > available_mips) n_mips = available_mips;
        const u32 face_stride = ld_cube_face_stride(t, span / 6);   /* fix 146 */
        const u32 face_span = face_stride ? face_stride : span / 6;
        u8* rgba[6 * 14] = {0};
        tex_level_t cube_levels[6 * 14];
        u32 level = 0;
        int oom = 0;
        for (u32 face = 0; face < 6 && !oom; face++) {
            u32 mw = w, mh = h, off = 0;
            for (u32 mip = 0; mip < n_mips; mip++) {
                const u32 pitch = (mip == 0 && linear && t->pitch)
                    ? t->pitch : mw * texel_size;
                rgba[level] = (u8*)malloc((size_t)mw * mh * 4);
                if (!rgba[level]) {
                    oom = 1;
                    break;
                }
                const u32 lw = log2_u32(mw), lh = log2_u32(mh);
                const u8* level_src =
                    src + (size_t)face * face_span + off;
                for (u32 y = 0; y < mh; y++)
                    for (u32 x = 0; x < mw; x++) {
                        const u8* pixel = linear
                            ? level_src + (size_t)y * pitch +
                                (size_t)x * texel_size
                            : level_src +
                                (size_t)morton_index(x, y, lw, lh) *
                                    texel_size;
                        decode_texel(
                            base_fmt, pixel, remap,
                            rgba[level] + ((size_t)y * mw + x) * 4);
                    }
                cube_levels[level].w = mw;
                cube_levels[level].h = mh;
                cube_levels[level].data = rgba[level];
                cube_levels[level].row_bytes = mw * 4;
                cube_levels[level].rows = mh;
                level++;
                off += pitch * mh;
                if (mw == 1 && mh == 1) break;
                mw = mw > 1 ? mw >> 1 : 1;
                mh = mh > 1 ? mh >> 1 : 1;
            }
        }
        ID3D12Resource* resource = (!oom && level == 6 * n_mips)
            ? create_texture_cube(
                DXGI_FORMAT_R8G8B8A8_UNORM, cube_levels, n_mips)
            : NULL;
        for (u32 i = 0; i < level; i++) free(rgba[i]);
        return resource;
    }

    u8* rgba[14] = {0};
    tex_level_t levels[14];
    u32 mw = w, mh = h, off = 0, n = 0;
    int oom = 0;
    for (u32 m = 0; m < n_mips; m++) {
        const u32 pitch = (m == 0 && linear && t->pitch)
            ? t->pitch : mw * texel_size;
        rgba[n] = (u8*)malloc((size_t)mw * mh * 4);
        if (!rgba[n]) { oom = 1; break; }
        const u32 lw = log2_u32(mw), lh = log2_u32(mh);
        const u8* level_src = src + off;
        /* LD_PLANE_DUMP=1: write the first few big single-channel (B8) planes
         * straight out as PGM, exactly as the guest laid them down. Settles
         * "is the video decode producing an image?" without guessing from the
         * composited frame. ponytail: one-shot debug, costs nothing when off. */
        { static int pd = -1; static int pdn = 0;
          if (pd < 0) { const char* e = getenv("LD_PLANE_DUMP"); pd = e ? atoi(e) : 0; }
          if (pd && (int)g_ld_frames >= pd && m == 0 && base_fmt == TEX_FMT_B8 && mw >= 320 && pdn < 6) {
              char fn[128];
              snprintf(fn, sizeof fn, "scratch/plane_%02d_%ux%u_p%u.pgm", pdn, mw, mh, pitch);
              FILE* pf = fopen(fn, "wb");
              if (pf) {
                  fprintf(pf, "P5\n%u %u\n255\n", mw, mh);
                  for (u32 yy = 0; yy < mh; yy++)
                      fwrite(level_src + (size_t)yy * pitch, 1, mw, pf);
                  fclose(pf);
                  fprintf(stderr, "[plane-dump] %s linear=%d\n", fn, linear);
              }
              pdn++;
          } }
        for (u32 y = 0; y < mh; y++)
            for (u32 x = 0; x < mw; x++) {
                const u8* pixel = linear
                    ? level_src + (size_t)y * pitch + (size_t)x * texel_size
                    : level_src + (size_t)morton_index(x, y, lw, lh) * texel_size;
                decode_texel(base_fmt, pixel, remap,
                             rgba[n] + ((size_t)y * mw + x) * 4);
            }
        /* LD_TEXRGBA_DUMP=1: the DECODED level-0 RGBA, with a non-black count
         * and the remap that produced it.
         *
         * Forcing the fragment shader to green fills every surface completely
         * (368,640 = 720x512 and 921,600 = 1280x720), so the draws reach the
         * GPU and write every pixel -- the only thing left is that the sampled
         * texture comes back black. The guest MEMORY has content (PS1 VRAM
         * carries the BIOS boot screen), so the question is whether decode
         * preserves it. remap is applied here, and a remap that zeroes channels
         * would produce exactly this. */
        { static int td = -1; static int tdn = 0; static u32 tdf = 0;
          /* LD_TEXRGBA_DUMP=<hex fmt>: only that base format -- the 12-dump
           * cap otherwise fills with whatever decodes first. */
          if (td < 0) { const char* e = getenv("LD_TEXRGBA_DUMP");
                        td = e ? 1 : 0; tdf = e ? (u32)strtoul(e, 0, 16) : 0; }
          const int td_this = td && !(tdf > 1 && base_fmt != tdf);
          /* No size floor: the floor was picked for one title's full-screen
           * textures and silently skipped every UI atlas, which is the size
           * a 2D layer is made of. The dump is opt-in; dump what was asked. */
          if (td_this && m == 0 && tdn < 12 && mw && mh) {
              u64 nb = 0, na = 0;
              for (u32 q = 0; q < mw * mh; q++) {
                  const u8* px = rgba[n] + (size_t)q * 4;
                  if (px[0] || px[1] || px[2]) nb++;
                  if (px[3] > 0x1A) na++;
              }
              char fn[160];
              snprintf(fn, sizeof fn, "scratch/tex_%02d_%ux%u_f%02X.ppm",
                       tdn, mw, mh, base_fmt);
              FILE* tf = fopen(fn, "wb");
              if (tf) {
                  fprintf(tf, "P6\n%u %u\n255\n", mw, mh);
                  for (u32 q = 0; q < mw * mh; q++)
                      fwrite(rgba[n] + (size_t)q * 4, 1, 3, tf);
                  fclose(tf);
              }
              fprintf(stderr, "[tex-rgba] %s fmt=0x%02X remap=0x%04X linear=%d"
                              " pitch=%u nonblack=%llu/%u alpha>0x1A=%llu\n",
                      fn, base_fmt, remap, linear, pitch,
                      (unsigned long long)nb, mw * mh, (unsigned long long)na);
              tdn++;
          } }
        levels[n].w = mw;
        levels[n].h = mh;
        levels[n].data = rgba[n];
        levels[n].row_bytes = mw * 4;
        levels[n].rows = mh;
        n++;
        off += pitch * mh;
        if (mw == 1 && mh == 1) break;
        mw = mw > 1 ? mw >> 1 : 1;
        mh = mh > 1 ? mh >> 1 : 1;
    }
    ID3D12Resource* resource = (!oom && n)
        ? create_texture_mipped(DXGI_FORMAT_R8G8B8A8_UNORM, levels, n) : NULL;
    for (u32 m = 0; m < n; m++) free(rgba[m]);
    return resource;
}

static ID3D12Resource* decode_guest_texture_profiled(
    const rsx_dsp_texture* texture, u32 remap)
{
#if defined(YZ_PERF_PROFILE)
    const LONGLONG begin = ld_profile_qpc();
    g_ld_profile.total.texture_decode_calls++;
#endif
    ID3D12Resource* result = decode_guest_texture(texture, remap);
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.texture_decode_qpc +=
        (u64)(ld_profile_qpc() - begin);
#endif
    return result;
}

static u32 tp_dxgi_of(const texcache_t* entry);
static void write_texture_srv(u32 index, const texcache_t* entry)
{
    if (entry->tp_state == 2) {   /* texture pack replacement: drawn as stored, see tp_lookup */
        if (tp_dxgi_of(entry) == DXGI_FORMAT_BC4_UNORM) {   /* one channel: grey, alpha 1 */
            D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
            desc.Format = DXGI_FORMAT_BC4_UNORM;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
            desc.Texture2D.MipLevels = (UINT)-1;
            g.dev->lpVtbl->CreateShaderResourceView(g.dev, entry->tex, &desc,
                                                    srv_cpu(SRV_TEXTURE_BASE + index));
        } else {
            srv_write(SRV_TEXTURE_BASE + index, entry->tex);
        }
        return;
    }
    const u32 base_fmt = ld_tex_base_fmt(entry->format);
    const int compressed = base_fmt == TEX_FMT_DXT1 ||
                           base_fmt == TEX_FMT_DXT23 ||
                           base_fmt == TEX_FMT_DXT45;
    if (entry->cubemap) {
        static const u32 sel2d3d[4] = { 3, 0, 1, 2 };
        static const u32 out2comp[4] = { 1, 2, 3, 0 };
        u32 mapping[4];
        for (u32 out = 0; out < 4; out++) {
            const u32 comp = out2comp[out];
            const u32 op = (entry->remap >> (8 + comp * 2)) & 3;
            const u32 sel = (entry->remap >> (comp * 2)) & 3;
            mapping[out] = op == 0 ? 4 : op == 1 ? 5 : sel2d3d[sel];
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
        desc.Format = !compressed ? DXGI_FORMAT_R8G8B8A8_UNORM
                    : base_fmt == TEX_FMT_DXT1 ? DXGI_FORMAT_BC1_UNORM
                    : base_fmt == TEX_FMT_DXT23 ? DXGI_FORMAT_BC2_UNORM
                                                : DXGI_FORMAT_BC3_UNORM;
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        desc.Shader4ComponentMapping =
            !compressed || entry->remap == 0xAAE4
            ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
            : mapping[0] | (mapping[1] << 3) | (mapping[2] << 6) |
              (mapping[3] << 9) | (1u << 12);
        desc.TextureCube.MipLevels = (UINT)-1;
        g.dev->lpVtbl->CreateShaderResourceView(
            g.dev, entry->tex, &desc, srv_cpu(SRV_TEXTURE_BASE + index));
    } else if (compressed && entry->remap != 0xAAE4) {
        static const u32 sel2d3d[4] = { 3, 0, 1, 2 };
        static const u32 out2comp[4] = { 1, 2, 3, 0 };
        u32 mapping[4];
        for (u32 out = 0; out < 4; out++) {
            const u32 comp = out2comp[out];
            const u32 op = (entry->remap >> (8 + comp * 2)) & 3;
            const u32 sel = (entry->remap >> (comp * 2)) & 3;
            mapping[out] = op == 0 ? 4 : op == 1 ? 5 : sel2d3d[sel];
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC desc = {0};
        desc.Format = base_fmt == TEX_FMT_DXT1 ? DXGI_FORMAT_BC1_UNORM
                    : base_fmt == TEX_FMT_DXT23 ? DXGI_FORMAT_BC2_UNORM
                                                : DXGI_FORMAT_BC3_UNORM;
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Shader4ComponentMapping = mapping[0] | (mapping[1] << 3) |
                                       (mapping[2] << 6) | (mapping[3] << 9) |
                                       (1u << 12);
        desc.Texture2D.MipLevels = (UINT)-1;
        g.dev->lpVtbl->CreateShaderResourceView(
            g.dev, entry->tex, &desc, srv_cpu(SRV_TEXTURE_BASE + index));
    } else {
        srv_write(SRV_TEXTURE_BASE + index, entry->tex);
    }
}

/* ---------------------------------------------------------------------------
 * texture packs, GPU half (NOTES fix 60; files, keys and threads in
 * rsx_tex_pack.c). A replacement is uploaded once and kept here with one
 * reference; every cache entry drawing it holds its own, so dropping ours
 * (tp_trim, over LD_TEX_REPLACE_MB) never pulls a texture out from under a draw.
 * -----------------------------------------------------------------------*/
static ID3D12Resource** g_tp_res;   /* per pack slot: the uploaded replacement */
static u32* g_tp_used;              /* frame it was last bound */
static u64* g_tp_size;
static u32* g_tp_w;                 /* its width and DXGI format (sampler LOD shift, BC4 view) */
static u32* g_tp_dxgi;
static u32* g_tp_ask;               /* frame tp_resident last asked for it (READY sweep) */
static u32* g_tp_retry;             /* after a failed upload: frame to try again */
static u32 g_tp_sweep_frame;
static u64 g_tp_bytes, g_tp_cap;
static u32 g_tp_upload_frame;
static u64 g_tp_frame_bytes;

static int tp_gpu_ready(void)
{
    static int st = -1;
    if (st >= 0) return st;
    st = 0;
    if (!texpack_replace_on()) return st;
    const int n = texpack_count();
    g_tp_res = (ID3D12Resource**)calloc((size_t)n, sizeof *g_tp_res);
    g_tp_used = (u32*)calloc((size_t)n, sizeof *g_tp_used);
    g_tp_size = (u64*)calloc((size_t)n, sizeof *g_tp_size);
    g_tp_w = (u32*)calloc((size_t)n, sizeof *g_tp_w);
    g_tp_dxgi = (u32*)calloc((size_t)n, sizeof *g_tp_dxgi);
    g_tp_ask = (u32*)calloc((size_t)n, sizeof *g_tp_ask);
    g_tp_retry = (u32*)calloc((size_t)n, sizeof *g_tp_retry);
    if (!g_tp_res || !g_tp_used || !g_tp_size || !g_tp_w || !g_tp_dxgi || !g_tp_ask || !g_tp_retry) {
        fprintf(stderr, "[texpack] out of memory -- replacements off\n");
        return st;
    }
    const char* e = getenv("LD_TEX_REPLACE_MB");
    g_tp_cap = (u64)((e && atoi(e) > 0) ? atoi(e) : 4096) << 20;
    st = 1;
    return st;
}

/* Own upload buffer per replacement (retired with the frame like any texture):
 * a 4096x4096 RGBA chain is 85 MB, more than the shared upload ring holds. */
static ID3D12Resource* tp_upload(const texpack_image* im, u64* size_out)
{
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = im->w; rd.Height = im->h; rd.DepthOrArraySize = 1;
    rd.MipLevels = (u16)im->n_levels; rd.Format = (DXGI_FORMAT)im->dxgi; rd.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[TEXPACK_MAX_LEVELS];
    UINT rows[TEXPACK_MAX_LEVELS];
    UINT64 row_size[TEXPACK_MAX_LEVELS], total = 0;
    g.dev->lpVtbl->GetCopyableFootprints(g.dev, &rd, 0, im->n_levels, 0, fp, rows, row_size, &total);
    if (!total || total == (UINT64)-1) return NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource* tex = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                      &IID_ID3D12Resource, (void**)&tex)))
        return NULL;
    D3D12_HEAP_PROPERTIES up = {0}; up.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = NULL;
    u8* mapped = NULL;
    D3D12_RANGE none = {0, 0};
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &up, D3D12_HEAP_FLAG_NONE, &bd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                      &IID_ID3D12Resource, (void**)&buf)) ||
        FAILED(buf->lpVtbl->Map(buf, 0, &none, (void**)&mapped))) {
        if (buf) buf->lpVtbl->Release(buf);
        tex->lpVtbl->Release(tex);
        return NULL;
    }
    for (u32 m = 0; m < im->n_levels; m++) {
        const u32 n = rows[m] < im->lev[m].rows ? rows[m] : im->lev[m].rows;
        const size_t bytes = row_size[m] < im->lev[m].row_bytes ? (size_t)row_size[m] : im->lev[m].row_bytes;
        for (u32 y = 0; y < n; y++)
            memcpy(mapped + fp[m].Offset + (size_t)y * fp[m].Footprint.RowPitch,
                   im->lev[m].data + (size_t)y * im->lev[m].row_bytes, bytes);
    }
    buf->lpVtbl->Unmap(buf, 0, NULL);
    for (u32 m = 0; m < im->n_levels; m++) {
        D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
        src.pResource = buf; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp[m];
        dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = m;
        g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);
    }
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    retire_texture(buf);   /* released once this frame's commands have run */
    *size_out = total;
    return tex;
}

/* Over the cap: drop our reference to the least recently bound replacements
 * that no cache entry holds any more (dropping a held one frees nothing and a
 * second entry with that key would upload a second copy). They reload from
 * disk if needed. */
static void tp_trim(int keep)
{
    const int n = texpack_count();
    while (g_tp_bytes > g_tp_cap) {
        int victim = -1;
        for (int i = 0; i < n; i++) {
            if (!g_tp_res[i] || i == keep || g_tp_used[i] == g_ld_frames) continue;
            if (victim >= 0 && g_tp_used[i] >= g_tp_used[victim]) continue;
            const ULONG refs = g_tp_res[i]->lpVtbl->AddRef(g_tp_res[i]);
            g_tp_res[i]->lpVtbl->Release(g_tp_res[i]);
            if (refs > 2) continue;   /* ours + the probe = 2; more = still drawn (or retiring) */
            victim = i;
        }
        if (victim < 0) break;
        g_tp_res[victim]->lpVtbl->Release(g_tp_res[victim]);
        g_tp_res[victim] = NULL;
        g_tp_bytes -= g_tp_size[victim];
        g_tp_size[victim] = 0;
        texpack_set_state(victim, TEXPACK_IDLE);
    }
}

/* The uploaded replacement for pack slot idx, or NULL while it loads (asks for
 * the load the first time). At most 64 MB of uploads per frame, so walking into
 * a big new area does not hitch for every texture at once. */
static ID3D12Resource* tp_resident(int idx)
{
    g_tp_ask[idx] = g_ld_frames;
    const int st = texpack_state(idx);
    if (st == TEXPACK_RESIDENT && g_tp_res[idx]) { g_tp_used[idx] = g_ld_frames; return g_tp_res[idx]; }
    if (st == TEXPACK_IDLE || st == TEXPACK_RESIDENT) {
        if (g_tp_retry[idx] && g_ld_frames < g_tp_retry[idx]) return NULL;
        texpack_set_state(idx, TEXPACK_IDLE);
        texpack_request(idx);
        return NULL;
    }
    if (st != TEXPACK_READY) return NULL;   /* queued, loading or failed */
    const texpack_image* im = texpack_image_get(idx);
    if (g_tp_upload_frame != g_ld_frames) { g_tp_upload_frame = g_ld_frames; g_tp_frame_bytes = 0; }
    if (g_tp_frame_bytes && g_tp_frame_bytes + im->bytes > (64ull << 20)) return NULL;   /* next frame */
    u64 size = 0;
    ID3D12Resource* r = tp_upload(im, &size);
    if (!r) {
        fprintf(stderr, "[texpack] GPU upload failed: %s (%ux%u, %u levels, DXGI %u) -- retrying in 10 s\n",
                texpack_path(idx), im->w, im->h, im->n_levels, im->dxgi);
        g_tp_retry[idx] = g_ld_frames + 600;   /* out of video memory, most likely: not for good */
        texpack_image_release(idx, TEXPACK_IDLE);
        return NULL;
    }
    g_tp_frame_bytes += im->bytes;
    static u32 nlog; static int all = -1;   /* LD_TEX_LOG=1: every load, not the first 32 */
    if (all < 0) { const char* e = getenv("LD_TEX_LOG"); all = (e && *e == '1'); }
    if (++nlog <= 32 || all || (nlog & 255) == 0)
        fprintf(stderr, "[texpack] loaded %s (%ux%u, %u levels) -- %u so far, %.0f MB\n",
                texpack_path(idx), im->w, im->h, im->n_levels, nlog,
                (double)(g_tp_bytes + size) / (1 << 20));
    g_tp_w[idx] = im->w;
    g_tp_dxgi[idx] = im->dxgi;
    g_tp_retry[idx] = 0;
    texpack_image_release(idx, TEXPACK_RESIDENT);
    g_tp_res[idx] = r;
    g_tp_size[idx] = size;
    g_tp_bytes += size;
    g_tp_used[idx] = g_ld_frames;
    tp_trim(idx);
    return r;
}

static u32 tp_dxgi_of(const texcache_t* entry) { return g_tp_dxgi ? g_tp_dxgi[entry->tp_idx] : 0; }

static u8 tp_lod_of(int idx, u32 guest_w)
{
    u8 lod = 0;
    while (lod < 15 && guest_w && ((u64)guest_w << (lod + 1)) <= g_tp_w[idx]) lod++;
    return lod;
}

/* Loads finished for an entry that stopped asking (its content changed, it was
 * evicted, it is drawn only now and then) would keep their decoded image in RAM
 * for good: upload those not asked for in 2 s, so the RAM copy goes and the
 * next bind finds them ready (tp_trim drops them again when over the cap and
 * nothing draws them). Every 64 frames, within the per-frame upload budget. */
static void tp_sweep(void)
{
    if (!g_tp_res || g_tp_sweep_frame == g_ld_frames || (g_ld_frames & 63u)) return;
    g_tp_sweep_frame = g_ld_frames;
    const int n = texpack_count();
    for (int i = 0; i < n; i++)
        if (texpack_state(i) == TEXPACK_READY && g_ld_frames - g_tp_ask[i] > 120u)
            tp_resident(i);
}

/* Level 0 of t exactly as the guest laid it down, to the dump worker. */
static void tp_dump(const rsx_dsp_texture* t, u64 key, u32 base, u32 remap)
{
    const int linear = (t->format & TEX_FMT_LINEAR) != 0;
    const u32 w = t->width, h = t->height;
    u32 n;
    if (base == TEX_FMT_DXT1 || base == TEX_FMT_DXT23 || base == TEX_FMT_DXT45)
        n = ((w + 3) / 4) * ((h + 3) / 4) * (base == TEX_FMT_DXT1 ? 8u : 16u);
    else {
        const u32 ts = base == TEX_FMT_B8 ? 1u : base == TEX_FMT_A8R8G8B8 ? 4u : 2u;
        if (!linear && ((w & (w - 1)) || (h & (h - 1)))) return;   /* not decodable either */
        const u32 pitch = (linear && t->pitch) ? t->pitch : w * ts;
        n = linear ? pitch * (h - 1) + w * ts : w * h * ts;
    }
    const u8* src = guest_ptr(t->location, t->offset, n);
    if (src)
        texpack_dump(key, base, linear, w, h, t->pitch, remap, t->mipmaps ? t->mipmaps : 1,
                     t->location, t->offset, src, n, decode_texel);
}

/* The button icon set wanted now (fix 91 keyboard / mouse, fix 163 Xbox): 0 PS3, 1 kbm, 2 Xbox. Read once a
 * frame, the same for every bind of it. */
static int tp_kbm_want(void)
{
    static u32 frame = 0xFFFFFFFFu;
    static int want;
    if (frame != g_ld_frames) { frame = g_ld_frames; want = texpack_icon_set(); }
    return want;
}
/* The set an entry should show: the wanted one when it has a file for it, else the PS3 art. */
static u8 tp_icon_set_for(const texcache_t* e)
{
    const int w = tp_kbm_want();
    return (u8)((w == 1 && e->kbm_idx >= 0) ? 1 : (w == 2 && e->xbox_idx >= 0) ? 2 : 0);
}

/* A texture's guest content (hash) is new: dump it if asked, and return its
 * replacement (one reference for the caller's cache entry) when one is loaded.
 * e's tp_idx / tp_state / tp_lod / kbm_idx / kbm_shown are what the entry
 * should carry from now on. A texture with keyboard / mouse icons (kbm_idx)
 * gets those while they are wanted, else its replace\ file or the guest art. */
static ID3D12Resource* tp_lookup(const rsx_dsp_texture* t, u64 hash, u32 remap, u32 refreshes, texcache_t* e)
{
    e->tp_idx = -1; e->tp_state = 0; e->tp_lod = 0; e->kbm_idx = -1; e->xbox_idx = -1; e->kbm_shown = 0;
    const u32 base = ld_tex_base_fmt(t->format);
    if (t->cubemap || t->dimension != 2 || !texpack_supported_fmt(base)) return NULL;
    const u64 key = texpack_key(hash, base, t->width, t->height, remap);
    /* a texture rewritten over and over (a movie, a render copy) is not art: dump the first few */
    if (refreshes < 3 && texpack_dump_claim(key)) tp_dump(t, key, base, remap);
    if (!tp_gpu_ready()) return NULL;
    e->kbm_idx = texpack_kbm_find(key);
    e->xbox_idx = texpack_xbox_find(key);
    e->kbm_shown = tp_icon_set_for(e);
    const int idx = e->kbm_shown == 1 ? e->kbm_idx : e->kbm_shown == 2 ? e->xbox_idx : texpack_find(key);
    if (idx < 0) return NULL;
    e->tp_idx = idx;
    ID3D12Resource* r = tp_resident(idx);
    if (r) {
        r->lpVtbl->AddRef(r);
        e->tp_state = 2;
        e->tp_lod = tp_lod_of(idx, t->width);
        return r;
    }
    e->tp_state = texpack_state(idx) == TEXPACK_FAILED ? 0 : 1;
    return NULL;
}

static ID3D12Resource* decode_guest_texture_profiled(const rsx_dsp_texture* t, u32 remap);
/* Cache hit on a texture with keyboard / mouse icons after the input switched (pad <-> keyboard / mouse):
 * set it up again for the other set -- the kbm file, or the replace\ file / guest art. Its content is
 * unchanged (same hash), so no dump. If nothing can be made now it keeps what it has and tries again
 * at the next bind. */
static void tp_kbm_switch(const rsx_dsp_texture* t, texcache_t* entry, u32 index, u32 remap)
{
    texcache_t n = *entry;
    ID3D12Resource* r = tp_lookup(t, entry->content_hash, remap, 255u, &n);
    if (!r) r = decode_guest_texture_profiled(t, remap);
    if (!r) return;
    ID3D12Resource* old = entry->tex;
    entry->tex = r;
    entry->tp_idx = n.tp_idx; entry->tp_state = n.tp_state; entry->tp_lod = n.tp_lod;
    entry->kbm_idx = n.kbm_idx; entry->xbox_idx = n.xbox_idx; entry->kbm_shown = n.kbm_shown;
    write_texture_srv(index, entry);
    retire_texture(old);
    static u32 said;
    if (said++ < 16)
        fprintf(stderr, "[texpack] button icons -> %s (%u:0x%08X %ux%u)\n",
                n.kbm_shown == 1 ? "keyboard / mouse" : n.kbm_shown == 2 ? "Xbox" : "PS3",
                t->location, t->offset, t->width, t->height);
}

/* Cache hit on an entry with a replacement: keep its use time, or swap it in
 * once its background load has finished. */
static void tp_poll(texcache_t* entry, u32 index)
{
    if (entry->tp_state == 2) { g_tp_used[entry->tp_idx] = g_ld_frames; return; }
    ID3D12Resource* r = tp_resident(entry->tp_idx);
    if (!r) {
        if (texpack_state(entry->tp_idx) == TEXPACK_FAILED) entry->tp_state = 0;
        return;
    }
    r->lpVtbl->AddRef(r);
    ID3D12Resource* old = entry->tex;
    entry->tex = r;
    entry->tp_state = 2;
    entry->tp_lod = tp_lod_of(entry->tp_idx, entry->width);
    write_texture_srv(index, entry);
    retire_texture(old);
}

/* Decode a guest texture descriptor into a cached SRV slot.  Unlike the old
 * descriptor-only cache, re-hash the source once per frame and refresh the
 * D3D resource when the game rewrites the same guest address. */
static int ld_memo_check(void);
static void ld_memo_report(const char* what, unsigned long long a, unsigned long long b);
static u32 texture_srv_slot(const rsx_dsp_texture* t)
{
    const u32 remap = t->remap & 0xFFFF;
    if (g_tp_res) tp_sweep();
    static int refresh_enabled = -1;
    if (refresh_enabled < 0)
        refresh_enabled = getenv("RSX_NO_TEX_REFRESH") ? 0 : 1;

    /* Lookup memo (NOTES fix 55): the scan compared 8 fields of every cached texture (~280) for
     * every bound texture. Keys are unique -- an entry is only added after a scan finds none -- so
     * starting at a remembered index whose fields match finds exactly what the scan would.
     * LD_TEX_MEMO=0 = off. */
    static u32 tmemo[4096]; static int tmemo_on = -1;
    if (tmemo_on < 0) { const char* e = getenv("LD_TEX_MEMO"); tmemo_on = (e && *e == '0') ? 0 : 1; }
    /* fix 116: a mixed hash of all eight key fields. The old index kept only offset bits 0..16 (the
     * low bits of a product) and shifted height / location out, so textures at aligned offsets with
     * the same format shared a few slots and fell back to the full scan. Only the hit rate changes:
     * a slot is still verified field by field. */
    u32 tslot;
    { u64 a = (u64)t->offset | ((u64)t->location << 32) | ((u64)t->format << 34) | ((u64)t->cubemap << 63);
      u64 c = (u64)t->width | ((u64)t->height << 16) | ((u64)t->pitch << 32) | ((u64)remap << 48);
      u64 h = (a ^ (c * 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
      h ^= h >> 31; h *= 0x94D049BB133111EBull; h ^= h >> 29;
      tslot = (u32)(h >> 52) & 4095u; }
    u32 tstart = 0;
    if (tmemo_on && tmemo[tslot] && tmemo[tslot] - 1 < g.n_textures) tstart = tmemo[tslot] - 1;
    for (u32 i = tstart; i < g.n_textures; i++) {
        texcache_t* entry = &g.textures[i];
        if (entry->location != t->location || entry->offset != t->offset ||
            entry->format != t->format || entry->width != t->width ||
            entry->height != t->height || entry->pitch != t->pitch ||
            entry->remap != remap || entry->cubemap != t->cubemap) {
            if (i == tstart && tstart) { tstart = 0; i = (u32)-1; }   /* memo stale: full scan */
            continue;
        }
        if (tstart && ld_memo_check()) {   /* the first match of a scan from 0 must be this one */
            u32 k = 0;
            for (; k < g.n_textures; k++) {
                const texcache_t* q = &g.textures[k];
                if (q->location == t->location && q->offset == t->offset && q->format == t->format &&
                    q->width == t->width && q->height == t->height && q->pitch == t->pitch &&
                    q->remap == remap && q->cubemap == t->cubemap) break;
            }
            ld_memo_report("texture slot", i, k);
        }
        tmemo[tslot] = i + 1;
        if ((entry->kbm_idx >= 0 || entry->xbox_idx >= 0) && entry->kbm_shown != tp_icon_set_for(entry))
            tp_kbm_switch(t, entry, i, remap);
        if (entry->tp_state) tp_poll(entry, i);
        if (refresh_enabled && entry->tex && entry->last_hash_frame != g_ld_frames &&
            entry->stable >= 8u && entry->refreshes == 0 && ((g_ld_frames + i) & 15u) != 0 && ld_tex_adaptive()) {
            /* refreshes == 0 (Demon's Souls NOTES fix 138): only a texture that has never changed in place gets
             * the sparse probe. One the title rewrites (the load screen's character portraits, movie frames)
             * can change only where the probe does not look -- the portrait then showed without its face for
             * up to 16 frames at a time. Once rewritten, it is hashed in full whenever it is used. */
            int sr = 0;
            const u64 sh = texture_sample_hash(t, &sr);
            if (sr && sh == entry->sample_hash)
                entry->last_hash_frame = g_ld_frames;   /* probe unchanged: no full hash */
        }
        if (refresh_enabled && entry->tex &&
            entry->last_hash_frame != g_ld_frames) {
            int readable = 0;
            const u64 hash = texture_content_hash(t, &readable);
            /* LD_TEX_RACE=1: hash the SAME source twice, back to back. The two
             * reads are microseconds apart, so they can only disagree if a
             * guest thread is writing this texture right now -- i.e. we are
             * decoding a half-written image. Pure observation; it changes
             * nothing. Counts per source so one torn texture is attributable. */
            { static int race = -1;
              if (race < 0) race = getenv("LD_TEX_RACE") ? 1 : 0;
              if (race && readable) {
                  int r2 = 0;
                  const u64 again = texture_content_hash(t, &r2);
                  static unsigned long long checks = 0, torn = 0;
                  checks++;
                  if (r2 && again != hash) torn++;
                  if ((checks % 256) == 0)
                      fprintf(stderr,
                              "[tex-race] src=%u:0x%08X %ux%u  torn %llu/%llu reads"
                              " (%.1f%%)\n",
                              t->location, t->offset, t->width, t->height,
                              (unsigned long long)torn,
                              (unsigned long long)checks,
                              100.0 * (double)torn / (double)checks);
              } }
            /* LD_FBDBG=1: account for the PS1 framebuffer specifically
             * (location 1, offset 0x400000, the 1024x512 fmt 0xE2 texture the
             * PS3 side composites). Its guest memory demonstrably fills up --
             * PS1 VRAM goes from 0 to 75,527 non-zero words -- yet
             * [tex-refresh] fires only 6 times in 90 seconds. Three different
             * things produce that, and they need different fixes: the texture
             * is rarely BOUND, the span is unreadable so `readable` is 0, or
             * the hash genuinely does not change. Count all three. */
            { static int fbd = -1;
              if (fbd < 0) fbd = getenv("LD_FBDBG") ? 1 : 0;
              if (fbd && t->location == 1u && t->offset == 0x400000u) {
                  static unsigned long long checks = 0, unread = 0, changed = 0;
                  checks++;
                  if (!readable) unread++;
                  if (readable && hash != entry->content_hash) changed++;
                  if ((checks % 64) == 0 || checks < 4)
                      fprintf(stderr, "[fbdbg] ps1fb checks=%llu unreadable=%llu"
                                      " changed=%llu span=%u %ux%u pitch=%u\n",
                              checks, unread, changed,
                              texture_source_span(t), t->width, t->height,
                              t->pitch);
              } }
            entry->last_hash_frame = g_ld_frames;
            const u32 prev_stable = entry->stable;
            if (readable) {
                if (hash == entry->content_hash) { if (entry->stable < 255u) entry->stable++; }
                else entry->stable = 0;
                int sr = 0;
                entry->sample_hash = texture_sample_hash(t, &sr);
            }
            if (readable && hash != entry->content_hash) {
                /* a slot reused for new art after holding still for ~15 s dumps again (8 times at most:
                 * a movie or render copy that pauses now and then must not keep dumping) */
                if (prev_stable >= 64u && entry->rearms < 8u) { entry->refreshes = 0; entry->rearms++; }
                if (entry->refreshes < 255u) entry->refreshes++;
                texcache_t tpn;
                tpn.tp_idx = -1; tpn.tp_state = 0; tpn.tp_lod = 0; tpn.kbm_idx = -1; tpn.xbox_idx = -1; tpn.kbm_shown = 0;
                ID3D12Resource* replacement = texpack_active()
                    ? tp_lookup(t, hash, remap, entry->refreshes, &tpn) : NULL;
                if (!replacement)
                    replacement = decode_guest_texture_profiled(t, remap);
                if (replacement) {
                    ID3D12Resource* old = entry->tex;
                    entry->tex = replacement;
                    entry->content_hash = hash;
                    entry->tp_idx = tpn.tp_idx;
                    entry->tp_state = tpn.tp_state;
                    entry->tp_lod = tpn.tp_lod;
                    entry->kbm_idx = tpn.kbm_idx;
                    entry->xbox_idx = tpn.xbox_idx;
                    entry->kbm_shown = tpn.kbm_shown;
                    write_texture_srv(i, entry);
                    retire_texture(old);
                    static u32 refresh_count = 0;
                    refresh_count++;
                    if (refresh_count <= 64 || (refresh_count & 255) == 0)
                        fprintf(stderr,
                                "[tex-refresh] n=%u frame=%u unit-src=%u:0x%08X "
                                "fmt=0x%02X %ux%u\n",
                                refresh_count, g_ld_frames, t->location, t->offset,
                                t->format, t->width, t->height);
                }
            }
        }
        entry->last_use_serial = ++g_ld_texture_use_serial;
        return entry->tex ? SRV_TEXTURE_BASE + i : SRV_WHITE;
    }

    u32 index;
    ID3D12Resource* evicted = NULL;
    const int cache_was_full = g.n_textures >= MAX_TEXTURES;
    if (!cache_was_full) {
        index = g.n_textures++;
    } else {
        /*
         * A full boot plus a010 binds far more than 128 distinct guest
         * texture descriptors. Returning SRV_WHITE after the fixed cache
         * filled made the recovered orphanage render as flat green/black
         * geometry. Reuse the least-recently-used descriptor while keeping
         * its resource alive until the open command list reaches a fence.
         * The shader-visible draw table already contains a descriptor copy,
         * so rewriting this CPU cache slot cannot alter earlier draws.
         */
        g_ld_texture_cache_full++;
        index = 0;
        for (u32 i = 1; i < g.n_textures; i++)
            if (g.textures[i].last_use_serial <
                g.textures[index].last_use_serial)
                index = i;
        evicted = g.textures[index].tex;
        g_ld_texture_cache_evictions++;
        if (g_ld_texture_cache_full <= 16 ||
            (g_ld_texture_cache_full & (g_ld_texture_cache_full - 1)) == 0)
            fprintf(stderr,
                    "[texture-cache] FULL cap=%u lru-evictions=%llu\n",
                    MAX_TEXTURES,
                    (unsigned long long)g_ld_texture_cache_evictions);
    }

    texcache_t replacement;
    memset(&replacement, 0, sizeof(replacement));
    replacement.location = t->location;
    replacement.offset = t->offset;
    replacement.format = t->format;
    replacement.width = t->width;
    replacement.height = t->height;
    replacement.pitch = t->pitch;
    replacement.remap = remap;
    replacement.cubemap = t->cubemap;
    replacement.last_hash_frame = g_ld_frames;
    replacement.last_use_serial = ++g_ld_texture_use_serial;
    int readable = 0;
    replacement.content_hash = texture_content_hash(t, &readable);
    replacement.tp_idx = -1;
    replacement.kbm_idx = -1;
    replacement.xbox_idx = -1;
    replacement.tex = (readable && texpack_active())
        ? tp_lookup(t, replacement.content_hash, remap, 0, &replacement)
        : NULL;
    if (!replacement.tex)
        replacement.tex = decode_guest_texture_profiled(t, remap);
    if (replacement.tex) {
        texcache_t* entry = &g.textures[index];
        if (evicted)
            retire_texture(evicted);
        *entry = replacement;
        write_texture_srv(index, entry);
    } else {
        if (!cache_was_full)
            g.textures[index] = replacement;
        g_ld_texture_decode_fail++;
        if (g_ld_texture_decode_fail <= 16 ||
            (g_ld_texture_decode_fail & (g_ld_texture_decode_fail - 1)) == 0)
            fprintf(stderr,
                    "[texture-cache] decode failed n=%llu src=%u:0x%08X "
                    "fmt=0x%02X %ux%u pitch=%u\n",
                    (unsigned long long)g_ld_texture_decode_fail,
                    t->location, t->offset, t->format, t->width, t->height,
                    t->pitch);
    }
    return replacement.tex ? SRV_TEXTURE_BASE + index : SRV_WHITE;
}

typedef struct {
    DXGI_FORMAT dxgi;
    u32 bytes_per_texel;
    u32 component_bytes;
} vertex_texture_format_t;

static int vertex_texture_format(
    const rsx_dsp_vertex_texture* vt, vertex_texture_format_t* out)
{
    if (!vt || vt->dimension != 2 || vt->cubemap)
        return 0;
    vertex_texture_format_t format = {DXGI_FORMAT_UNKNOWN, 0, 0};
    switch (vt->format & TEX_FMT_BASE_MASK) {
    case RSX_TEX_FMT_W16Z16Y16X16_FLOAT:
        format.dxgi = DXGI_FORMAT_R16G16B16A16_FLOAT;
        format.bytes_per_texel = 8;
        format.component_bytes = 2;
        break;
    case RSX_TEX_FMT_W32Z32Y32X32_FLOAT:
        format.dxgi = DXGI_FORMAT_R32G32B32A32_FLOAT;
        format.bytes_per_texel = 16;
        format.component_bytes = 4;
        break;
    case RSX_TEX_FMT_X32_FLOAT:
        format.dxgi = DXGI_FORMAT_R32_FLOAT;
        format.bytes_per_texel = 4;
        format.component_bytes = 4;
        break;
    case RSX_TEX_FMT_Y16X16_FLOAT:
        format.dxgi = DXGI_FORMAT_R16G16_FLOAT;
        format.bytes_per_texel = 4;
        format.component_bytes = 2;
        break;
    default:
        return 0;
    }
    if (out)
        *out = format;
    return 1;
}

static int vertex_texture_trace_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0)
        enabled = getenv("RSX_VTEX_TRACE") ? 1 : 0;
    return enabled;
}

static u32 vertex_texture_mask(void)
{
    u32 mask = 0;
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        if (!vt.enabled) continue;
        g_ld_vtex_enabled++;
        if (vertex_texture_format(&vt, NULL)) {
            mask |= 1u << u;
        } else {
            g_ld_vtex_unsupported++;
            static u32 warned = 0;
            if (PS3_LOG_FIRST(warned, 16) && vertex_texture_trace_enabled())
                fprintf(stderr,
                        "[vtex] enabled but unsupported unit=%u off=0x%08X "
                        "fmt=0x%02X dim=%u cube=%u %ux%u pitch=%u ctl=0x%08X\n",
                        u, vt.offset, vt.format, vt.dimension, vt.cubemap,
                        vt.width, vt.height, vt.pitch, vt.control0);
        }
    }
    return mask;
}

static u64 vertex_texture_hash(const rsx_dsp_vertex_texture* vt,
                               const u8** out_src, u32* out_pitch)
{
    vertex_texture_format_t format;
    if (!vertex_texture_format(vt, &format) || !vt->width || !vt->height ||
        vt->width > 4096 || vt->height > 4096)
        return 0;
    const u64 row_bytes64 = (u64)vt->width * format.bytes_per_texel;
    const u64 pitch64 = vt->pitch ? vt->pitch : row_bytes64;
    const u64 span64 = pitch64 * vt->height;
    if (row_bytes64 > UINT32_MAX || pitch64 < row_bytes64 ||
        pitch64 > UINT32_MAX || span64 > UINT32_MAX)
        return 0;
    const u32 pitch = (u32)pitch64;
    const u32 span = (u32)span64;
    const u8* src = span ? guest_ptr(vt->location, vt->offset, span) : NULL;
    if (out_src) *out_src = src;
    if (out_pitch) *out_pitch = pitch;
    return src ? fnv1a(src, span, 1469598103934665603ull) : 0;
}

static ID3D12Resource* decode_vertex_texture(
    const rsx_dsp_vertex_texture* vt, u64* out_hash)
{
    vertex_texture_format_t format;
    if (!vertex_texture_format(vt, &format) || !vt->width || !vt->height ||
        vt->width > 4096 || vt->height > 4096)
        return NULL;
    const u8* src = NULL;
    u32 pitch = 0;
    const u64 hash = vertex_texture_hash(vt, &src, &pitch);
    if (!src) return NULL;
    const u32 row_bytes = vt->width * format.bytes_per_texel;
    if (pitch < row_bytes)
        return NULL;
    u8* staging = (u8*)malloc((size_t)row_bytes * vt->height);
    if (!staging) return NULL;
    for (u32 y = 0; y < vt->height; y++) {
        const u8* srow = src + (size_t)y * pitch;
        u8* drow = staging + (size_t)y * row_bytes;
        const u32 components = row_bytes / format.component_bytes;
        for (u32 c = 0; c < components; c++) {
            const u8* source =
                srow + (size_t)c * format.component_bytes;
            u8* destination =
                drow + (size_t)c * format.component_bytes;
            for (u32 byte = 0; byte < format.component_bytes; byte++)
                destination[byte] =
                    source[format.component_bytes - 1u - byte];
        }
    }
    tex_level_t level = {
        vt->width, vt->height, staging, row_bytes, vt->height
    };
    ID3D12Resource* tex = create_texture_mipped(format.dxgi, &level, 1);
    free(staging);
    if (tex) {
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = tex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
        if (out_hash) *out_hash = hash;
    }
    return tex;
}

static void write_vertex_texture_srv(u32 index, ID3D12Resource* tex)
{
    rsx_dsp_vertex_texture descriptor = {0};
    vertex_texture_format_t format;
    if (index >= g.n_vtex)
        return;
    descriptor.format = g.vtex[index].format;
    descriptor.dimension = 2;
    if (!vertex_texture_format(&descriptor, &format))
        return;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = format.dxgi;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g.dev->lpVtbl->CreateShaderResourceView(
        g.dev, tex, &sd, srv_cpu(SRV_VTEX_BASE + index));
}

static u32 vertex_texture_srv_slot(const rsx_dsp_vertex_texture* vt)
{
    for (u32 i = 0; i < g.n_vtex; i++) {
        vtexcache_t* e = &g.vtex[i];
        if (e->location != vt->location || e->offset != vt->offset ||
            e->format != vt->format || e->width != vt->width ||
            e->height != vt->height || e->pitch != vt->pitch)
            continue;
        if (e->tex && e->last_hash_frame != g_ld_frames) {
            const u64 hash = vertex_texture_hash(vt, NULL, NULL);
            e->last_hash_frame = g_ld_frames;
            if (hash && hash != e->content_hash) {
                u64 replacement_hash = 0;
                ID3D12Resource* replacement =
                    decode_vertex_texture(vt, &replacement_hash);
                if (replacement) {
                    ID3D12Resource* old = e->tex;
                    e->tex = replacement;
                    e->content_hash = replacement_hash;
                    write_vertex_texture_srv(i, e->tex);
                    retire_texture(old);
                    g_ld_vtex_refreshes++;
                }
            }
        }
        return e->tex ? SRV_VTEX_BASE + i : SRV_WHITE;
    }
    if (g.n_vtex >= MAX_VTEX) return SRV_WHITE;
    const u32 index = g.n_vtex++;
    vtexcache_t* e = &g.vtex[index];
    memset(e, 0, sizeof(*e));
    e->location = vt->location;
    e->offset = vt->offset;
    e->format = vt->format;
    e->width = vt->width;
    e->height = vt->height;
    e->pitch = vt->pitch;
    e->last_hash_frame = g_ld_frames;
    e->tex = decode_vertex_texture(vt, &e->content_hash);
    if (e->tex) {
        write_vertex_texture_srv(index, e->tex);
        g_ld_vtex_uploads++;
        if (vertex_texture_trace_enabled())
            fprintf(stderr,
                    "[vtex] upload unit-data %u:0x%08X fmt=0x%02X %ux%u pitch=%u\n",
                    vt->location, vt->offset, vt->format,
                    vt->width, vt->height, vt->pitch);
    }
    return e->tex ? SRV_VTEX_BASE + index : SRV_WHITE;
}

/* ---------------------------------------------------------------------------
 * surfaces (color RTs keyed by location/offset), rendered into then presented
 * -----------------------------------------------------------------------*/
/* fp constants are stored as raw bits; the shader reads them as floats. */
static float ld_c2f(u32 bits) { float f; memcpy(&f, &bits, sizeof f); return f; }

static int ld_wb_pending(u32 i);   /* write-back copy of slot i not stored yet */

/* Internal resolution scale (Demon's Souls NOTES fix 74). LD_RES_SCALE=<1.25..4> renders the title's
 * screen-sized colour and depth targets at that multiple of their guest size: a surface keeps its
 * guest w/h (cache key, texture aliasing, write-back, every guest-unit comparison) and records sc;
 * only the D3D12 resources, the viewport / scissor, GPU copy boxes, readbacks and the present work
 * in host pixels (w*sc). Guest-visible results stay at guest size: normalised and UNNORM texture
 * coordinates are guest-relative, occlusion counts are divided by sc*sc, and targets under 128x128
 * (the 16x16 and 64x64 FP32 luminance results written back to guest memory, fix 21) stay at 1x.
 * Targets larger than the canvas (a 2048x2048 shadow map) only with LD_RES_SCALE_SHADOW=1 (finer,
 * but the compare's bilinear PCF then blurs over one host texel: harder shadow edges).
 * Fixed at startup. */
static HWND g_ld_hwnd;                 /* the game window (rsx_live_draw_init) */
static int g_ld_tearing;   /* LD_ALLOW_TEARING=1 and the PC supports it: VRR (G-Sync / FreeSync) presents */
static u32 g_ld_out_w, g_ld_out_h;     /* swap chain size: the window's client area (ld_swap_follow_window) */

/* ---------------------------------------------------------------------------------------------
 * Text overlay (a title's port code shows a few short lines on top of the game picture, e.g. Demon's
 * Souls' boss rush timer). ps3_overlay_set(line, text) from any thread; the present draws the lines
 * centred at the top of the swap chain buffer with a built-in 5x7 font, every lit pixel run a
 * ClearRenderTargetView rect (no shaders, no textures). Line 0 is large, the others smaller. NULL or
 * "" clears a line; nothing is drawn while every line is empty.
 * --------------------------------------------------------------------------------------------- */
#include "../../../xbox/ui/ui_theme_c.h"   /* generated from xbox/ui/ui_theme.h */

#define LD_OV_LINES 4
#define LD_OV_CHARS 48
static CRITICAL_SECTION g_ld_ov_lock;
static volatile LONG g_ld_ov_init;
static char g_ld_ov_text[LD_OV_LINES][LD_OV_CHARS];
static volatile int g_ld_ov_any;

static void ld_ov_lock_init(void)
{
    if (InterlockedCompareExchange(&g_ld_ov_init, 1, 0) == 0) {
        InitializeCriticalSection(&g_ld_ov_lock);
        InterlockedExchange(&g_ld_ov_init, 2);
    }
    while (g_ld_ov_init != 2) YieldProcessor();
}

void ps3_overlay_set(int line, const char* text)
{
    if (line < 0 || line >= LD_OV_LINES) return;
    ld_ov_lock_init();
    EnterCriticalSection(&g_ld_ov_lock);
    size_t k = 0;
    if (text) for (; text[k] && k < LD_OV_CHARS - 1; k++) g_ld_ov_text[line][k] = text[k];
    g_ld_ov_text[line][k] = 0;
    int any = 0;
    for (int i = 0; i < LD_OV_LINES; i++) if (g_ld_ov_text[i][0]) any = 1;
    g_ld_ov_any = any;
    LeaveCriticalSection(&g_ld_ov_lock);
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost column. */
static const unsigned char* ld_ov_glyph(char c)
{
    static const unsigned char digits[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C} };
    static const unsigned char letters[26][7] = {
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
        {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F} };
    static const unsigned char colon[7] = {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00};
    static const unsigned char dot[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const unsigned char dash[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const unsigned char plus[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
    static const unsigned char apos[7]  = {0x0C,0x04,0x08,0x00,0x00,0x00,0x00};
    static const unsigned char slash[7] = {0x01,0x01,0x02,0x04,0x08,0x10,0x10};
    static const unsigned char lpar[7]  = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const unsigned char rpar[7]  = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    switch (c) {
    case ':': return colon; case '.': return dot; case '-': return dash; case '+': return plus;
    case '\'': return apos; case '/': return slash; case '(': return lpar; case ')': return rpar;
    default: return NULL;
    }
}

/* Called at the present with the swap chain buffer in PRESENT state. */
static void ld_overlay_draw(ID3D12Resource* bb, u32 bbi)
{
    if (!g_ld_ov_any || !bb) return;
    char text[LD_OV_LINES][LD_OV_CHARS];
    ld_ov_lock_init();
    EnterCriticalSection(&g_ld_ov_lock);
    memcpy(text, g_ld_ov_text, sizeof text);
    LeaveCriticalSection(&g_ld_ov_lock);
    const int ow = (int)g_ld_out_w, oh = (int)g_ld_out_h;
    if (ow < 64 || oh < 64) return;
    enum { MAXR = 3000 };
    static D3D12_RECT fg[MAXR], bgr[LD_OV_LINES];
    int nfg = 0, nbg = 0;
    /* TV safe area: 5% of each edge in 1080p reference units (96 px across,
     * 54 px down), scaled to the real output, so text never lands in the
     * overscan band a television may crop. */
    const int safeX = (ow * LD_THEME_SAFE_X + 960) / 1920;   /* 5% of 1080p, scaled */
    const int safeY = (oh * LD_THEME_SAFE_Y + 540) / 1080;
    const int safe  = safeY > safeX ? safeY : safeX;
    int y = safe;
    for (int li = 0; li < LD_OV_LINES; li++) {
        const int len = (int)strlen(text[li]);
        if (!len) continue;
        int px = li == 0 ? oh / 200 : oh / 320;
        if (px < 1) px = 1;
        int cw = 6 * px, w = len * cw - px, h = 7 * px;
        /* Rows wider than the safe box shrink their glyph pitch until they fit.
         * px follows cw down (a 5 px glyph needs at least 5 px of pitch), so a
         * compressed row gets smaller letters rather than overflowing glyphs. */
        const int maxw = ow - 2 * safeX;
        if (maxw > 0 && w > maxw) {
            cw = maxw / (len ? len : 1);
            if (cw < 5) cw = 5;
            px = cw / 6;
            if (px < 1) px = 1;
            w = len * cw - px;
            h = 7 * px;
        }
        const int x0 = (ow - w) / 2, pad = 2 * px;
        if (nbg < LD_OV_LINES) {
            D3D12_RECT r = { x0 - pad, y - pad, x0 + w + pad, y + h + pad };
            if (r.left < 0) r.left = 0;
            if (r.right > ow) r.right = ow;
            /* Vertical: keep the whole row inside the safe area. */
            if (r.top < safe) r.top = safe;
            if (r.bottom > oh - safe) r.bottom = oh - safe;
            if (r.bottom > r.top) bgr[nbg++] = r;
        }
        for (int ci = 0; ci < len; ci++) {
            const unsigned char* gl = ld_ov_glyph(text[li][ci]);
            if (!gl) continue;
            const int gx = x0 + ci * cw;
            for (int row = 0; row < 7; row++)
                for (int col = 0; col < 5; ) {
                    if (!(gl[row] & (0x10 >> col))) { col++; continue; }
                    int end = col;
                    while (end < 5 && (gl[row] & (0x10 >> end))) end++;
                    if (nfg < MAXR) {
                        D3D12_RECT r = { gx + col * px, y + row * px, gx + end * px, y + (row + 1) * px };
                        if (r.left >= 0 && r.right <= ow && r.bottom <= oh) fg[nfg++] = r;
                    }
                    col = end;
                }
        }
        y += h + 3 * pad;
    }
    if (!nfg && !nbg) return;
    /* Colours come from the theme mirror (xbox/ui/ui_theme_c.h), which is
     * generated from xbox/ui/ui_theme.h and checked in sync by ci_check.py. */
    const float* bgc = LD_THEME_BG;
    const float* fgc = LD_THEME_TEXT;
    D3D12_RESOURCE_BARRIER kb = {0};
    kb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    kb.Transition.pResource = bb;
    kb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    kb.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    kb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
    /* one rect per clear: a 58-rect ClearRenderTargetView failed fast (0xC0000409) on the swap chain buffer */
    for (int i = 0; i < nbg; i++) g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(bbi), bgc, 1, &bgr[i]);
    for (int i = 0; i < nfg; i++) g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(bbi), fgc, 1, &fg[i]);
    kb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    kb.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
}
/* The scale in quarter steps (fix 108): LD_RES_SCALE / DES_RES_SCALE = 1, 1.25, 1.5, 2, 3 or 4
 * (any quarter step from 1 to 4 works). 1.25x renders the 1280x720 targets at 1600x900, 1.5x at
 * 1920x1080. Returns 4 for 1x. */
static u32 ld_res_scale(void)
{
    static u32 s;
    if (!s) {
        const char* e = getenv("LD_RES_SCALE");
        if (!e) e = getenv("DES_RES_SCALE");   /* the Demon's Souls launchers' name */
        const double v = e ? atof(e) : 1.0;
        const long q = (long)(v * 4.0 + 0.5);
        s = q < 4 ? 4u : q > 16 ? 16u : (u32)q;
        if (s > 4) fprintf(stderr, "[res-scale] internal resolution %.2fx (screen-sized targets: %ux%u)\n",
                           s / 4.0, (1280u * s + 2u) / 4u, (720u * s + 2u) / 4u);
    }
    return s;
}
/* A guest size or coordinate in host pixels at quarter scale sq. Both edges of a rectangle go through
 * it, so neighbouring rectangles still meet exactly at fractional scales. */
static inline u32 ld_sd(u32 v, u32 sq) { return sq == 4u ? v : (u32)(((u64)v * sq + 2u) / 4u); }
static u32 ld_surface_scale(u32 gw, u32 gh)
{
    const u32 S = ld_res_scale();
    if (S == 4 || !gw || !gh || ld_sd(gw, S) > 16384u || ld_sd(gh, S) > 16384u) return 4;
    if (gw > g.width || gh > g.height) {
        static int big = -1;
        if (big < 0) { const char* e = getenv("LD_RES_SCALE_SHADOW"); big = e && e[0] == '1'; }
        return big ? S : 4;
    }
    /* From 128x128 up: a pass that binds the scene's zeta (scaled: canvas-padded backing) can have
     * a small colour target -- Demon's Souls' 128x128 passes depth-test against the 1280x720 depth
     * -- and colour and depth must share a scale. Below that: the 64x64 / 16x16 luminance results
     * written back to guest memory (fix 21), which bind no zeta. */
    return gw >= 128u && gh >= 128u ? S : 4;
}
#define LD_HW(s) ld_sd((s)->w, (s)->sq)   /* host size of a surface_t / zdepth_t */
#define LD_HH(s) ld_sd((s)->h, (s)->sq)

static u32 surface_get(u32 location, u32 offset, u32 want_w, u32 want_h,
                       DXGI_FORMAT want_fmt)
{
    if (!want_w) want_w = g.width;
    if (!want_h) want_h = g.height;
    /* Key on the DIMENSIONS as well as location/offset.
     *
     * Keying on location/offset alone meant a redeclaration of the same offset
     * at a different size STOLE the slot and recreated the D3D12 resource,
     * throwing the old contents away. ps1_netemu renders two passes at two
     * sizes -- the PS1 composite at 720x512 and the PS3 output at 1280x720 --
     * and it alternates between them, so that path fired 9,573 times in a
     * 90-second run:
     *
     *     [surfsz] live surface 0x0 redeclared 720x512 -> 1280x720 (content dropped)
     *     [surfsz] live surface 0x1401C00 redeclared 1280x720 -> 720x512 (content dropped)
     *
     * Every frame of both passes was being destroyed by the other. Giving each
     * (offset, size) its own surface lets both keep their contents.
     *
     * ponytail: two surfaces over the same guest memory do not alias, so a pass
     * that renders at one size and samples at the other will not see the
     * other's pixels. That is strictly better than the old behaviour, which saw
     * NOBODY's pixels, and it is the smaller change. If a title ever needs true
     * aliasing, the fix is one surface plus a copy on redeclare -- not going
     * back to destroying content. */
    u32 slot = MAX_SURFACES;
    for (u32 i = 0; i < g.n_surfaces; i++)
        if (g.surfaces[i].location == location && g.surfaces[i].offset == offset &&
            g.surfaces[i].w == want_w && g.surfaces[i].h == want_h &&
            g.surfaces[i].fmt == want_fmt)
            return i;
    /* Never destroy a usable render target because a malformed live command
     * briefly decoded a guest pointer as clip dimensions.  The known-good
     * orphanage stream never exceeds 1280x1024; D3D12 rejects the observed
     * 1280x16452 declaration and the old path then dereferenced a null
     * resource.  Preserve the prior surface so diagnostics can capture the
     * actual world pass while the bad command link is isolated. */
    if (want_w > 8192u || want_h > 8192u) {
        static u32 invalid_surface_logs = 0;
        if (PS3_LOG_FIRST(invalid_surface_logs, 32u))
            fprintf(stderr,
                    "[surface-guard] rejected implausible surface 0x%X "
                    "%ux%u; preserving slot=%s\n",
                    offset, want_w, want_h,
                    slot < MAX_SURFACES ? "existing" : "none");
        return slot < MAX_SURFACES ? slot : LD_INVALID_SURFACE;
    }
    int evicted = 0;
    if (g.n_surfaces >= MAX_SURFACES) {
        /* Full: reuse the surface unused longest, if it has been idle for
         * LD_SURF_EVICT_FRAMES (default 120). Slots were never freed, and
         * Demon's Souls places its post-processing chain at new local-memory
         * addresses after map loads and on turning to soul form; after a
         * few loads every new target was dropped -- the 16x16 exposure passes
         * among them, so the scene was tone-mapped with garbage: black world,
         * full-screen coloured static after dying (NOTES fix 40). */
        static long idle_min = -1;
        if (idle_min < 0) { const char* e = getenv("LD_SURF_EVICT_FRAMES");
                            idle_min = e ? atol(e) : 120; }
        u32 best = LD_INVALID_SURFACE, best_idle = 0;
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const u32 idle = g_ld_frames - g.surfaces[i].used_frame;
            if (idle_min > 0 && idle >= (u32)idle_min && idle > best_idle && !ld_wb_pending(i) &&
                i != g_ld_last_present_target && i != g_ld_last_draw_target)
                { best = i; best_idle = idle; }
        }
        static u32 full_logs = 0;
        if (best == LD_INVALID_SURFACE) {
            if (PS3_LOG_FIRST(full_logs, 8))
                fprintf(stderr, "[surfsz] surface table full (%u); dropping "
                                "%u:0x%X %ux%u\n",
                        (unsigned)MAX_SURFACES, location, offset, want_w, want_h);
            return LD_INVALID_SURFACE;
        }
        if (PS3_LOG_FIRST(full_logs, 32))
            fprintf(stderr, "[surfsz] surface table full; slot %u (%u:0x%X %ux%u, idle %u frames) "
                            "reused for %u:0x%X %ux%u\n", best, g.surfaces[best].location,
                    g.surfaces[best].offset, g.surfaces[best].w, g.surfaces[best].h, best_idle,
                    location, offset, want_w, want_h);
        slot = best;
        evicted = 1;
    } else
        slot = g.n_surfaces;
    const u32 want_sc = ld_surface_scale(want_w, want_h);
    { static u32 new_logs = 0;
      if (PS3_LOG_FIRST(new_logs, 24))
          fprintf(stderr, "[surfsz] new live surface %u:0x%X %ux%u (slot %u)%s\n",
                  location, offset, want_w, want_h, slot, want_sc > 4 ? " scaled" : ""); }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = ld_sd(want_w, want_sc); rd.Height = ld_sd(want_h, want_sc); rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.Format = want_fmt; rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = rd.Format;
    surface_t* s = &g.surfaces[slot];
    ID3D12Resource* replacement = NULL;
    const HRESULT create_hr = g.dev->lpVtbl->CreateCommittedResource(
        g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
        &IID_ID3D12Resource, (void**)&replacement);
    if (FAILED(create_hr)) {
        static u32 surface_fail_logs = 0;
        if (PS3_LOG_FIRST(surface_fail_logs, 32)) {
            const HRESULT removed = g.dev->lpVtbl->GetDeviceRemovedReason(g.dev);
            fprintf(stderr,
                    "[surface-fail] color %u:0x%X %ux%u hr=0x%08lX "
                    "removed=0x%08lX slot=%u count=%u\n",
                    location, offset, want_w, want_h,
                    (unsigned long)create_hr, (unsigned long)removed,
                    slot, g.n_surfaces);
        }
        /* A resize failure must not poison an existing usable slot. */
        return !evicted && slot < g.n_surfaces && s->tex ? slot : LD_INVALID_SURFACE;
    }
    /* Draws already recorded in the open command list can still reference
     * the old render target.  Release it only after ld_flush fences that list,
     * just like dynamic texture and zeta replacements. */
    if (s->tex)
        retire_texture(s->tex);
    if (s->fb_tex) {                 /* sized for the old resource */
        retire_texture(s->fb_tex);
        s->fb_tex = NULL;
    }
    for (u32 j = 0; j < LD_SWIN_PER; j++)   /* windows are sized and typed for the old resource */
        if (s->swin[j].tex) { retire_texture(s->swin[j].tex); s->swin[j].tex = NULL; }
    s->tex = replacement;
    s->location = location; s->offset = offset; s->w = want_w; s->h = want_h;
    s->sq = want_sc;
    s->fmt = want_fmt;
    s->pitch = 0;
    s->used_frame = g_ld_frames;
#if !defined(YZ_PERF_CLEAN)
    s->resource_serial = ++g_ld_surface_resource_serial;
#endif
    ld_surface_note_write(slot, LD_SURFACE_WRITE_CREATE);
    /* RTVs for surfaces live above the swap-chain backbuffer RTVs */
    g.dev->lpVtbl->CreateRenderTargetView(g.dev, s->tex,
        NULL, rtv_handle(LD_SWAP_BUFFERS + slot));
    srv_write(SRV_SURFACE_BASE + slot, s->tex);
    if (slot == g.n_surfaces) g.n_surfaces++;
    return slot;
}

/* A texture smaller than the colour surface it aliases reads the surface's memory texel for
 * sample, i.e. the top-left tex_w x tex_h of the surface, not the whole surface scaled into it. a title's scene
 * renders into 0x01FB0000 with SURFACE_FORMAT 0xA0B5148 (A8R8G8B8, antialias 5 = 2x2 samples), raw clip 2560x1440,
 * pitch 10240, viewport 1280x720. rsx_dsp_get_surface multiplies the clip by the sample grid (PR #281), so
 * the host surface is 5120x2880, but the game draws only its viewport, 2560x1440 samples, which is all the guest
 * memory holds (pitch 10240 = 2560 x 4 bytes; tile 7 is 0xE10000 = 10240 x 1440 bytes). The downsample then binds
 * 0x01FB0000 as a 2560x1440 A8R8G8B8 linear texture; bound to the whole 5120x2880 surface, its normalised
 * coordinates took the scene from the top-left quarter only, and every later pass (640x360 bloom chain, final
 * composite) showed the scene in a corner. On the RSX texel (x,y) of a linear texture is the byte at
 * y*pitch + x*bpp, which for an equal pitch and texel size is sample (x,y) of the surface. A 2D SRV cannot select a
 * sub-rectangle, so, the top-left w x h of the surface is copied into a w x h
 * texture of the surface's format (kept per surface and size, recopied only after the surface was written), and
 * clamp, filtering and texel size then see the texture the guest declared.
 * Returns the SRV slot, or -1 to bind the whole surface as before: equal size, a texture larger than the surface,
 * not a linear 2D texture, unknown or different texel size, or a texture pitch that differs from the surface's
 * guest pitch (the texture then does not walk the surface's rows; the old behaviour is kept, unproven either way).
 * LD_SWIN=0 = old behaviour. LD_ALIAS_DBG=1 logs each sub-rect mapping ([alias-subrect]). */
static int ld_swin_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_SWIN"); on = (e && e[0] == '0') ? 0 : 1;
                  fprintf(stderr, "[swin] %s (LD_SWIN)\n", on ? "on" : "off"); }
    return on;
}
/* Guest bytes per texel of a texture format (modifier bits ignored); 0 = compressed or not listed. */
static u32 ld_tex_texel_bytes(u32 format)
{
    switch (format & TEX_FMT_BASE_MASK) {
    case RSX_TEX_FMT_B8: return 1u;
    case RSX_TEX_FMT_A1R5G5B5: case RSX_TEX_FMT_A4R4G4B4: case RSX_TEX_FMT_R5G6B5: case RSX_TEX_FMT_G8B8: return 2u;
    case RSX_TEX_FMT_A8R8G8B8: case RSX_TEX_FMT_DEPTH24_D8: case RSX_TEX_FMT_X32_FLOAT: case RSX_TEX_FMT_Y16X16_FLOAT:
        return 4u;
    case RSX_TEX_FMT_W16Z16Y16X16_FLOAT: return 8u;
    case RSX_TEX_FMT_W32Z32Y32X32_FLOAT: return 16u;
    default: return 0u;
    }
}
static u64 g_ld_swin_copies;
static int surface_window(u32 si, const rsx_dsp_texture* t, int dbg)
{
    surface_t* s = &g.surfaces[si];
    const u32 w = t->width, h = t->height;
    if (!ld_swin_on() || !s->tex || !w || !h) return -1;
    if (w == s->w && h == s->h) return -1;           /* exact-size alias: the whole surface, unchanged */
    if (w > s->w || h > s->h) return -1;
    const u32 sb = s->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u :
                   s->fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16u : 4u;   /* the surface formats live-draw creates */
    const u32 tb = ld_tex_texel_bytes(t->format);
    if (t->dimension != 2u || t->cubemap || !(t->format & TEX_FMT_LINEAR) || !s->pitch ||
        t->pitch != s->pitch || tb != sb) {
        if (dbg) {
            static u32 n_keep;
            if (n_keep++ < 24)
                fprintf(stderr, "[alias-subrect] keep whole surface: tex %u:0x%08X fmt=0x%02X %ux%u pitch=%u "
                        "(%u B/texel) vs surface[%u] %ux%u pitch=%u (%u B/texel)\n", t->location, t->offset,
                        t->format, w, h, t->pitch, tb, si, s->w, s->h, s->pitch, sb);
        }
        return -1;
    }
    static u32 use_clock;
    u32 k = LD_SWIN_PER;
    for (u32 j = 0; j < LD_SWIN_PER; j++)
        if (s->swin[j].tex && s->swin[j].src == s->tex && s->swin[j].w == w && s->swin[j].h == h) { k = j; break; }
    if (k == LD_SWIN_PER) {
        k = 0;
        for (u32 j = 1; j < LD_SWIN_PER; j++)
            if (!s->swin[j].tex || (s->swin[k].tex && s->swin[j].used < s->swin[k].used)) k = j;
        if (s->swin[k].tex) retire_texture(s->swin[k].tex);   /* the open command list may still read it */
        s->swin[k].tex = NULL;
        D3D12_RESOURCE_DESC rd;
        s->tex->lpVtbl->GetDesc(s->tex, &rd);              /* the surface's format and sample count */
        rd.Width = ld_sd(w, s->sq); rd.Height = ld_sd(h, s->sq); rd.Alignment = 0;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        ID3D12Resource* wt = NULL;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&wt))) {
            static u32 n_fail;
            if (n_fail++ < 8)
                fprintf(stderr, "[swin] create failed %u:0x%X %ux%u: whole surface bound\n", s->location, s->offset,
                        w, h);
            return -1;
        }
        s->swin[k].tex = wt; s->swin[k].src = s->tex; s->swin[k].w = w; s->swin[k].h = h;
        s->swin[k].wgen = s->swin_wgen - 1u;
        srv_write(SRV_SURF_WIN_BASE + si * LD_SWIN_PER + k, wt);
        static u32 n_log;
        if (n_log++ < 16)
            fprintf(stderr, "[swin] %u:0x%X surface %ux%u pitch=%u -> window %ux%u (slot %u.%u)\n",
                    s->location, s->offset, s->w, s->h, s->pitch, w, h, si, k);
    }
    if (dbg) {
        static u32 n_hit;
        if (n_hit++ < 24)
            fprintf(stderr, "[alias-subrect] tex %u:0x%08X fmt=0x%02X %ux%u pitch=%u -> surface[%u] %ux%u "
                    "texels [0,%u)x[0,%u) (window %u)\n", t->location, t->offset, t->format, w, h, t->pitch, si,
                    s->w, s->h, w, h, k);
    }
    s->swin[k].used = ++use_clock;
    if (s->swin[k].wgen != s->swin_wgen) {
        D3D12_RESOURCE_BARRIER b[2] = {0};
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[0].Transition.pResource = s->tex;
        b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[1].Transition.pResource = s->swin[k].tex;
        b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s->swin[k].tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = s->tex;         src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_BOX box = { 0, 0, 0, ld_sd(w, s->sq), ld_sd(h, s->sq), 1 };
        g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, &box);
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
        s->swin[k].wgen = s->swin_wgen;
        if ((++g_ld_swin_copies & 0x3FFFu) == 1u)
            fprintf(stderr, "[swin] copies=%llu frame=%u\n", (unsigned long long)g_ld_swin_copies, g_ld_frames);
    }
    return (int)(SRV_SURF_WIN_BASE + si * LD_SWIN_PER + k);
}

/* A draw that samples its own render target. RSX reads and writes the same
 * surface in one pass (GH3's post pass reads the scene at 0x200000 while
 * drawing into 0x200000); D3D12 cannot, and the lookup used to fall back to
 * guest VRAM -- empty, so the pass painted the scene black. Snapshot the
 * target into a per-surface copy and sample that. Returns the SRV slot, or
 * SRV_WHITE if the copy cannot be made. */
static u32 surface_feedback_srv(u32 slot)
{
    surface_t* s = &g.surfaces[slot];
    if (!s->tex) return SRV_WHITE;
    D3D12_RESOURCE_BARRIER b[2] = {0};
    for (int k = 0; k < 2; k++) {
        b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[k].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    int fresh = 0;
    if (!s->fb_tex) {
        D3D12_RESOURCE_DESC rd;
        s->tex->lpVtbl->GetDesc(s->tex, &rd);
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
                g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&s->fb_tex))) {
            s->fb_tex = NULL;
            return SRV_WHITE;
        }
        srv_write(SRV_FEEDBACK_BASE + slot, s->fb_tex);
        fresh = 1;
    }
    b[0].Transition.pResource = s->tex;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = s->fb_tex;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->lpVtbl->ResourceBarrier(g.list, fresh ? 1 : 2, b);
    g.list->lpVtbl->CopyResource(g.list, s->fb_tex, s->tex);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    return SRV_FEEDBACK_BASE + slot;
}

/* Find the live surface whose guest rows (at `pitch`) contain byte `abs`, with
 * room for a w x h rect there. Returns the slot and the rect's origin. */
static int surface_containing(u32 location, u32 abs, u32 pitch, u32 w, u32 h,
                              u32* ox, u32* oy)
{
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const surface_t* s = &g.surfaces[i];
        if (!s->tex || s->location != location || abs < s->offset) continue;
        const u32 d = abs - s->offset, y = d / pitch, x = (d % pitch) / 4u;
        if (x + w <= s->w && y + h <= s->h) { *ox = x; *oy = y; return (int)i; }
    }
    return -1;
}

/* NV3089 scaled-image blit whose SOURCE is a live surface: the pixels exist
 * only on the GPU, so the guest-memory copy in cellGcmSys moves black. GH3
 * copies its 1040x592 scene out to 0x1651500 every frame, runs its post pass
 * sampling that copy, and copies it back -- all black, so attract mode showed
 * only its overlay. Do the copy on the GPU, creating a live surface for the
 * destination so later texture lookups at that address find it. 1:1 only.
 * Returns 1 when handled, <= 0 when not (reason codes in ld_blit_gpu). */
static FILE* s_csv_file;       /* defined with live_draw_csv_emit */
static int   s_csv_gate_open;

static int ld_blit_gpu(u32 src_loc, u32 src_abs, u32 src_pitch,
                       u32 dst_loc, u32 dst_abs, u32 dst_pitch, u32 w, u32 h);
int rsx_live_draw_blit(u32 src_loc, u32 src_abs, u32 src_pitch,
                       u32 dst_loc, u32 dst_abs, u32 dst_pitch, u32 w, u32 h)
{
    const int r = ld_blit_gpu(src_loc, src_abs, src_pitch, dst_loc, dst_abs, dst_pitch, w, h);
    if (s_csv_file && s_csv_gate_open) {
        fprintf(s_csv_file, "#blit,%u,%u:0x%X/%u,%u:0x%X/%u,%ux%u,gpu=%d\n", g_ld_frames,
                src_loc, src_abs, src_pitch, dst_loc, dst_abs, dst_pitch, w, h, r);
        fflush(s_csv_file);
    }
    /* LD_BLIT_DUMP=<dir>: while the CSV gate is open, read back the first four
     * blits' destination surfaces right after the copy (one frame's worth). */
    { static const char* dir = (const char*)-1; static u32 n;
      if (dir == (const char*)-1) dir = getenv("LD_BLIT_DUMP");
      if (!(s_csv_file && s_csv_gate_open)) n = 0;
      else if (dir && r == 1 && n < 4) {
          u32 dx, dy;
          const int di = surface_containing(dst_loc, dst_abs, dst_pitch, w, h, &dx, &dy);
          if (di >= 0) {
              char path[MAX_PATH * 2];
              snprintf(path, sizeof(path), "%s\\blit_f%06u_%u_dst%08X.ppm", dir, g_ld_frames, n,
                       g.surfaces[di].offset);
              ld_dump_surface_ppm(path, &g.surfaces[di]);
          }
          n++;
      } }
    return r;
}

/* A SCALED NV3089 blit out of a live surface cannot be a CopyTextureRegion.
 * The one that matters is a supersampled scene resolved into a display buffer
 * (Tornado Outbreak renders 2x2 and downsamples into its scanout in 512x512
 * tiles): the guest-memory copy moves black and the flip presented whatever
 * surface happened to be current. When such a blit lands on a display buffer's
 * origin, remember the source surface; the flip presents it (at the host
 * surface's size) when the buffer has no live surface of its own.
 * ponytail: scanout alias, not a real scaled copy -- a title that samples the
 * resolved buffer as a texture still sees black; add a draw-based scaled blit
 * then. */
/* A k x k box-filter downsample from one live surface into another, drawn as
 * a full-viewport triangle over the destination rect: a resolve cannot be a
 * CopyTextureRegion once the source holds its samples (an antialiased target
 * is kept at its sample resolution, rsx_dispatch.h). Pipelines are made on
 * first use, one per render-target format. Returns 1 when drawn. */
static int ld_downsample_to(u32 si, u32 sx, u32 sy, u32 k, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                            DXGI_FORMAT fmt, u32 dx, u32 dy, u32 w, u32 h)
{
    ID3D12PipelineState* pso = NULL;
    u32 n = 0;
    for (; n < 4 && g.downsample_pso[n]; n++)
        if (g.downsample_fmt[n] == fmt) { pso = g.downsample_pso[n]; break; }
    if (!pso) {
        if (n == 4) return 0;
        static const char src[] =
            "Texture2D<float4> s : register(t0);\n"
            "cbuffer c : register(b0) { int2 so; int2 dorg; int k; };\n"
            "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
            "    float2 t = float2((id << 1) & 2, id & 2);\n"
            "    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);\n"
            "}\n"
            "float4 ps(float4 p : SV_Position) : SV_Target {\n"
            "    int2 b = so + (int2(p.xy) - dorg) * k;\n"
            "    float4 a = 0;\n"
            "    for (int y = 0; y < k; y++)\n"
            "        for (int x = 0; x < k; x++) a += s.Load(int3(b + int2(x, y), 0));\n"
            "    return a / (k * k);\n"
            "}\n";
        ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
        HRESULT hr = D3DCompile(src, sizeof(src) - 1u, "ld_downsample", NULL, NULL,
                                "vs", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err);
        if (err) { err->lpVtbl->Release(err); err = NULL; }
        if (SUCCEEDED(hr))
            hr = D3DCompile(src, sizeof(src) - 1u, "ld_downsample", NULL, NULL,
                            "ps", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err);
        if (err) { err->lpVtbl->Release(err); err = NULL; }
        if (SUCCEEDED(hr) && !g.downsample_rootsig) {
            D3D12_DESCRIPTOR_RANGE range = {0};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            D3D12_ROOT_PARAMETER rp[2] = {0};
            rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            rp[0].Constants.Num32BitValues = 5;
            rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp[1].DescriptorTable.NumDescriptorRanges = 1;
            rp[1].DescriptorTable.pDescriptorRanges = &range;
            rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rsd = {0};
            rsd.NumParameters = 2; rsd.pParameters = rp;
            ID3DBlob* sig = NULL;
            hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
            if (err) err->lpVtbl->Release(err);
            if (SUCCEEDED(hr)) {
                hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                        sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature,
                        (void**)&g.downsample_rootsig);
                sig->lpVtbl->Release(sig);
            }
        }
        if (SUCCEEDED(hr)) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
            pd.pRootSignature = g.downsample_rootsig;
            pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
            pd.VS.BytecodeLength = vsb->lpVtbl->GetBufferSize(vsb);
            pd.PS.pShaderBytecode = psb->lpVtbl->GetBufferPointer(psb);
            pd.PS.BytecodeLength = psb->lpVtbl->GetBufferSize(psb);
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = 0xFFFFFFFFu;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = fmt;
            pd.SampleDesc.Count = 1;
            hr = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &pd,
                    &IID_ID3D12PipelineState, (void**)&pso);
        }
        if (vsb) vsb->lpVtbl->Release(vsb);
        if (psb) psb->lpVtbl->Release(psb);
        if (FAILED(hr) || !pso) {
            static u32 fail_logs = 0;
            if (PS3_LOG_FIRST(fail_logs, 8))
                fprintf(stderr, "[live-draw] downsample pipeline for format %u failed hr=0x%08lX\n",
                        (unsigned)fmt, (unsigned long)hr);
            return 0;
        }
        g.downsample_pso[n] = pso; g.downsample_fmt[n] = fmt;
    }
    u32 slots[SRV_TABLE_SIZE];
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++) slots[i] = SRV_WHITE;
    slots[0] = g_ld_pres_src_tex ? g_ld_pres_src_srv : SRV_SURFACE_BASE + si;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = g_ld_pres_table.ptr ? g_ld_pres_table : srv_table(slots);
    if (!table.ptr) return 0;

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g.surfaces[si].tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (!g_ld_pres_src_tex) g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, pso);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g.downsample_rootsig);
    const u32 c[5] = {sx, sy, dx, dy, k};
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 5, c, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const D3D12_VIEWPORT vp = {(float)dx, (float)dy, (float)w, (float)h, 0.0f, 1.0f};
    const D3D12_RECT sc = {(LONG)dx, (LONG)dy, (LONG)(dx + w), (LONG)(dy + h)};
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (!g_ld_pres_src_tex) g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    return 1;
}
/* Coordinates in host pixels of both surfaces. */
static int ld_downsample(u32 si, u32 sx, u32 sy, u32 k,
                         u32 di, u32 dx, u32 dy, u32 w, u32 h)
{
    g.gfx_epoch++;   /* fix 118: ld_downsample_to sets graphics state on g.list */
    return ld_downsample_to(si, sx, sy, k, rtv_handle(LD_SWAP_BUFFERS + di), g.surfaces[di].fmt,
                            dx, dy, w, h);
}

/* The copy half of a scaled resolve, done on the GPU. The host surface holds
 * the guest's grid 1:1 -- an antialiased target is kept at its sample
 * resolution (Tornado Outbreak: pitch 10240 = 2560 guest pixels, host surface
 * 2560x1440) -- so the guest position is the host position and a ds x dt
 * resolve is a k x k box downsample. Each tile lands in a live surface at the display buffer it writes
 * into, so the flip presents a snapshot taken at resolve time -- presenting
 * the source live (the alias below) showed whatever the title rendered into
 * it next, and the menu flickered to black on two frames in three.
 * Returns 1 when copied. */
/* Scaled resolve as a draw. NV3089 scales with independent 20.12 factors per
 * axis; Twisted Metal resolves its 1280x704 scene into a 642x432 rect at
 * (39,24) of a 720x480 display buffer (ds ~1.99, dt ~1.63), which no
 * CopyTextureRegion can express. Draw one triangle covering the destination
 * rect and sample the source surface with a linear clamp sampler.
 * One root signature, one PSO per destination format (cached). */
static ID3D12RootSignature* g_sblit_rs;
static struct { DXGI_FORMAT fmt; ID3D12PipelineState* pso; } g_sblit_pso[4];

static ID3D12PipelineState* ld_scaled_blit_pso(DXGI_FORMAT fmt)
{
    for (int i = 0; i < 4; i++)
        if (g_sblit_pso[i].pso && g_sblit_pso[i].fmt == fmt) return g_sblit_pso[i].pso;
    static const char src[] =
        "cbuffer C : register(b0) { float4 r; };\n"
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
        "V vs(uint id : SV_VertexID) {\n"
        "    V o; float2 q = float2((id << 1) & 2, id & 2);\n"
        "    o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);\n"
        "    o.uv = r.xy + (r.zw - r.xy) * q; return o; }\n"
        "float4 ps(V i) : SV_Target { return t0.SampleLevel(s0, i.uv, 0); }\n";
    if (!g_sblit_rs) {
        D3D12_DESCRIPTOR_RANGE range = {0};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER p[2] = {0};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants.Num32BitValues = 4;
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[1].DescriptorTable.NumDescriptorRanges = 1;
        p[1].DescriptorTable.pDescriptorRanges = &range;
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC smp = {0};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rsd = {0};
        rsd.NumParameters = 2; rsd.pParameters = p;
        rsd.NumStaticSamplers = 1; rsd.pStaticSamplers = &smp;
        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
            if (err) err->lpVtbl->Release(err);
            return NULL;
        }
        HRESULT hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                         sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&g_sblit_rs);
        sig->lpVtbl->Release(sig);
        if (FAILED(hr)) { g_sblit_rs = NULL; return NULL; }
    }
    ID3DBlob* vs = NULL; ID3DBlob* ps = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3DCompile(src, sizeof(src) - 1u, "scaled_blit", NULL, NULL, "vs", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(src, sizeof(src) - 1u, "scaled_blit", NULL, NULL, "ps", "ps_5_0", 0, 0, &ps, &err))) {
        fprintf(stderr, "[scaled-blit] shader compile failed: %s\n",
                err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        if (vs) vs->lpVtbl->Release(vs);
        return NULL;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = g_sblit_rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs); pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps); pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = fmt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
    HRESULT hr = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
    if (FAILED(hr)) { fprintf(stderr, "[scaled-blit] PSO failed hr=0x%08lX\n", (unsigned long)hr); return NULL; }
    for (int i = 0; i < 4; i++)
        if (!g_sblit_pso[i].pso) { g_sblit_pso[i].fmt = fmt; g_sblit_pso[i].pso = pso; break; }
    return pso;
}

/* Draw source surface rect (sx,sy,sw,sh) scaled into the destination surface rect (dx,dy,dw,dh),
 * both in guest pixels: the source is normalised by its guest size and the destination rect is
 * multiplied by the destination's resolution scale (fix 74), so it also copies between surfaces of
 * different scale. Returns 1 when recorded. */
static int ld_scaled_blit(u32 si, float sx, float sy, float sw, float sh,
                          u32 di, u32 dx, u32 dy, u32 dw, u32 dh)
{
    surface_t* s = &g.surfaces[si];
    surface_t* d = &g.surfaces[di];
    if (!s->tex || !d->tex || !s->w || !s->h || !dw || !dh) return 0;
    ID3D12PipelineState* pso = ld_scaled_blit_pso(d->fmt);
    if (!pso) return 0;
    u32 slots[SRV_TABLE_SIZE];
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++) slots[i] = SRV_WHITE;
    slots[0] = SRV_SURFACE_BASE + si;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    if (!table.ptr) return 0;
    g.gfx_epoch++;   /* fix 118: this blit sets graphics state on g.list */

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = s->tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(LD_SWAP_BUFFERS + di);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, pso);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g_sblit_rs);
    const float r[4] = { sx / (float)s->w, sy / (float)s->h,
                         (sx + sw) / (float)s->w, (sy + sh) / (float)s->h };
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 4, r, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const u32 ds = d->sq ? d->sq : 4u;
    const u32 x0 = ld_sd(dx, ds), y0 = ld_sd(dy, ds), x1 = ld_sd(dx + dw, ds), y1 = ld_sd(dy + dh, ds);
    D3D12_VIEWPORT vp = { (float)x0, (float)y0, (float)(x1 - x0), (float)(y1 - y0), 0.0f, 1.0f };
    D3D12_RECT sc = { (LONG)x0, (LONG)y0, (LONG)x1, (LONG)y1 };
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    ld_surface_note_write(di, LD_SURFACE_WRITE_COPY);
    { static int n = 0; if (n++ < 4)
        fprintf(stderr, "[scaled-blit] surf %u (%.0f,%.0f %.0fx%.0f) -> surf %u (%u,%u %ux%u)\n",
                si, sx, sy, sw, sh, di, dx, dy, dw, dh); }
    return 1;
}

/* ---------------------------------------------------------------------------------------------
 * Image overlay (Demon's Souls' boss rush timer, NOTES fix 100): ps3_overlay_image(rgba, w, h, cx, bottom, height)
 * from any thread hands over a premultiplied RGBA8 picture (w x h, at most LD_OVI_W x LD_OVI_H); the present draws
 * it alpha-blended over the swap chain buffer, centred at cx * the buffer's width, its bottom edge at bottom * its
 * height and height * its height tall (the aspect kept, so it scales with the window). rgba NULL hides it. A new
 * picture goes up through one of 3 upload slots (a frame still on the GPU keeps its own) into one fixed texture.
 * --------------------------------------------------------------------------------------------- */
#define LD_OVI_W 2048
#define LD_OVI_H 512
#define LD_OVI_SLOT ((u64)LD_OVI_W * 4u * LD_OVI_H)
static uint8_t* g_ld_ovi_px;
static int g_ld_ovi_w, g_ld_ovi_h;
static float g_ld_ovi_cx, g_ld_ovi_bottom, g_ld_ovi_height;
static volatile LONG g_ld_ovi_gen;        /* bumped by every ps3_overlay_image */
static LONG g_ld_ovi_up = -1;             /* the generation in the texture */
static ID3D12Resource* g_ld_ovi_tex;
static ID3D12Resource* g_ld_ovi_upl;
static uint8_t* g_ld_ovi_map;
static u32 g_ld_ovi_next;
static int g_ld_ovi_bad;                  /* creating the texture failed: never again */
static ID3D12PipelineState* g_ld_ovi_pso;

void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{
    ld_ov_lock_init();
    EnterCriticalSection(&g_ld_ov_lock);
    if (!rgba || w <= 0 || h <= 0 || w > LD_OVI_W || h > LD_OVI_H) {
        g_ld_ovi_w = g_ld_ovi_h = 0;
    } else {
        uint8_t* np = (uint8_t*)realloc(g_ld_ovi_px, (size_t)w * h * 4u);
        if (np) {
            g_ld_ovi_px = np;
            memcpy(np, rgba, (size_t)w * h * 4u);
            g_ld_ovi_w = w; g_ld_ovi_h = h;
            g_ld_ovi_cx = cx; g_ld_ovi_bottom = bottom; g_ld_ovi_height = height;
        }
    }
    InterlockedIncrement(&g_ld_ovi_gen);
    LeaveCriticalSection(&g_ld_ov_lock);
}

static ID3D12PipelineState* ld_overlay_image_pso(void)
{
    if (g_ld_ovi_pso) return g_ld_ovi_pso;
    if (!ld_scaled_blit_pso(DXGI_FORMAT_R8G8B8A8_UNORM) || !g_sblit_rs) return NULL;   /* its root signature */
    static const char src[] =
        "cbuffer C : register(b0) { float4 r; };\n"
        "Texture2D t0 : register(t0);\n"
        "SamplerState s0 : register(s0);\n"
        "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
        "V vs(uint id : SV_VertexID) {\n"
        "    V o; float2 q = float2((id << 1) & 2, id & 2);\n"
        "    o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1);\n"
        "    o.uv = r.xy + (r.zw - r.xy) * q; return o; }\n"
        "float4 ps(V i) : SV_Target { return t0.SampleLevel(s0, i.uv, 0); }\n";
    ID3DBlob* vs = NULL; ID3DBlob* ps = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3DCompile(src, sizeof(src) - 1u, "overlay_image", NULL, NULL, "vs", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(src, sizeof(src) - 1u, "overlay_image", NULL, NULL, "ps", "ps_5_0", 0, 0, &ps, &err))) {
        if (err) err->lpVtbl->Release(err);
        if (vs) vs->lpVtbl->Release(vs);
        return NULL;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = g_sblit_rs;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs); pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps); pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    D3D12_RENDER_TARGET_BLEND_DESC* bl = &pd.BlendState.RenderTarget[0];
    bl->BlendEnable = TRUE;   /* premultiplied alpha */
    bl->SrcBlend = D3D12_BLEND_ONE; bl->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; bl->BlendOp = D3D12_BLEND_OP_ADD;
    bl->SrcBlendAlpha = D3D12_BLEND_ONE; bl->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; bl->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    bl->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xFFFFFFFFu;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;   /* the swap chain's */
    pd.SampleDesc.Count = 1;
    HRESULT hr = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &pd, &IID_ID3D12PipelineState, (void**)&g_ld_ovi_pso);
    vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
    if (FAILED(hr)) { g_ld_ovi_pso = NULL; fprintf(stderr, "[overlay] image PSO failed hr=0x%08lX\n", (unsigned long)hr); }
    return g_ld_ovi_pso;
}

static int ld_overlay_image_resources(void)
{
    if (g_ld_ovi_tex) return 1;
    if (g_ld_ovi_bad) return 0;
    g_ld_ovi_bad = 1;
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = LD_OVI_W; td.Height = LD_OVI_H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&g_ld_ovi_tex))) {
        g_ld_ovi_tex = NULL;
        return 0;
    }
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 3u * LD_OVI_SLOT; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* map = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g_ld_ovi_upl)) ||
        FAILED(g_ld_ovi_upl->lpVtbl->Map(g_ld_ovi_upl, 0, NULL, &map))) {
        if (g_ld_ovi_upl) g_ld_ovi_upl->lpVtbl->Release(g_ld_ovi_upl);
        g_ld_ovi_tex->lpVtbl->Release(g_ld_ovi_tex);
        g_ld_ovi_tex = NULL; g_ld_ovi_upl = NULL;
        return 0;
    }
    g_ld_ovi_map = (uint8_t*)map;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g.dev->lpVtbl->CreateShaderResourceView(g.dev, g_ld_ovi_tex, &sd, srv_cpu(SRV_OVERLAY));
    /* Its own table after the ring (the heap has one table more): a ring table can be full on a busy frame (the
     * overlay was skipped: flicker while loading) and is recycled at every descriptor flush. */
    {
        D3D12_CPU_DESCRIPTOR_HANDLE dst;
        g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_heap, &dst);
        dst.ptr += (size_t)SRV_OVI_TABLE * SRV_TABLE_SIZE * g.srv_step;
        D3D12_CPU_DESCRIPTOR_HANDLE src[SRV_TABLE_SIZE];
        const UINT n = SRV_TABLE_SIZE;
        for (u32 i = 0; i < SRV_TABLE_SIZE; i++) src[i] = srv_cpu(i ? SRV_WHITE : SRV_OVERLAY);
        g.dev->lpVtbl->CopyDescriptors(g.dev, 1, &dst, &n, SRV_TABLE_SIZE, src, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    g_ld_ovi_bad = 0;
    return 1;
}

/* Called at the present with the swap chain buffer in PRESENT state, after ld_overlay_draw. */
static void ld_overlay_image_draw(ID3D12Resource* bb, u32 bbi)
{
    if (!g_ld_ovi_gen || !bb) return;
    ld_ov_lock_init();
    EnterCriticalSection(&g_ld_ov_lock);
    const int w = g_ld_ovi_w, h = g_ld_ovi_h;
    const float cx = g_ld_ovi_cx, bottom = g_ld_ovi_bottom, height = g_ld_ovi_height;
    if (w <= 0 || h <= 0 || !g_ld_ovi_px || !ld_overlay_image_resources()) { LeaveCriticalSection(&g_ld_ov_lock); return; }
    const LONG gen = g_ld_ovi_gen;
    if (gen != g_ld_ovi_up) {
        const u32 slot = g_ld_ovi_next++ % 3u;
        uint8_t* dst = g_ld_ovi_map + slot * LD_OVI_SLOT;
        for (int y = 0; y < h; y++) memcpy(dst + (size_t)y * LD_OVI_W * 4u, g_ld_ovi_px + (size_t)y * w * 4u, (size_t)w * 4u);
        D3D12_RESOURCE_BARRIER tb = {0};
        tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        tb.Transition.pResource = g_ld_ovi_tex;
        tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        tb.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        tb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &tb);
        D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
        dl.pResource = g_ld_ovi_tex; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
        sl.pResource = g_ld_ovi_upl; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        sl.PlacedFootprint.Offset = slot * LD_OVI_SLOT;
        sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sl.PlacedFootprint.Footprint.Width = (UINT)w; sl.PlacedFootprint.Footprint.Height = (UINT)h;
        sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = LD_OVI_W * 4u;
        g.list->lpVtbl->CopyTextureRegion(g.list, &dl, 0, 0, 0, &sl, NULL);
        tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &tb);
        g_ld_ovi_up = gen;
    }
    LeaveCriticalSection(&g_ld_ov_lock);
    const int ow = (int)g_ld_out_w, oh = (int)g_ld_out_h;
    if (ow < 64 || oh < 64 || height <= 0.0f) return;
    ID3D12PipelineState* pso = ld_overlay_image_pso();
    if (!pso) return;
    D3D12_GPU_DESCRIPTOR_HANDLE table;   /* the overlay's own table, after the ring */
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.srv_heap, &table);
    table.ptr += (u64)SRV_OVI_TABLE * SRV_TABLE_SIZE * g.srv_step;
    const float dh = height * (float)oh, dw = dh * (float)w / (float)h;
    const float x = cx * (float)ow - dw * 0.5f, y = bottom * (float)oh - dh;
    D3D12_RESOURCE_BARRIER kb = {0};
    kb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    kb.Transition.pResource = bb;
    kb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    kb.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    kb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(bbi);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, pso);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g_sblit_rs);
    /* texel centres of the picture's edges: nothing past them (an older, wider picture) is ever blended in */
    const float r[4] = { 0.5f / LD_OVI_W, 0.5f / LD_OVI_H, ((float)w - 0.5f) / LD_OVI_W, ((float)h - 0.5f) / LD_OVI_H };
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 4, r, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const D3D12_VIEWPORT vp = { x, y, dw, dh, 0.0f, 1.0f };
    D3D12_RECT sc = { (LONG)(x < 0 ? 0 : x), (LONG)(y < 0 ? 0 : y), (LONG)(x + dw), (LONG)(y + dh) };
    if (sc.right > ow) sc.right = ow;
    if (sc.bottom > oh) sc.bottom = oh;
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    kb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    kb.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
}

int rsx_live_draw_resolve_blit(u32 src_loc, u32 src_abs, u32 src_pitch, u32 ds, u32 dt,
                               u32 dst_loc, u32 dst_abs, u32 dst_pitch,
                               u32 out_x, u32 out_y, u32 out_w, u32 out_h)
{
    if (!g.ready || !src_pitch || !dst_pitch || !ds || !dt) return 0;
    /* Uneven or fractional factors cannot be a copy; they are drawn. */
    const int scaled = ds != dt || ds < 0x100000u || (ds & 0xFFFFFu) != 0;
    /* Source surface and the rect's guest position inside it. */
    /* The CLOSEST base at or below the address: surfaces' guest ranges
     * overlap (a stale surface at 0x0 "contains" 0x12804 too), and taking the
     * first match copied every 0x10000 tile out of that black surface. */
    int si = -1; u32 gx = 0, gy = 0;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const surface_t* s = &g.surfaces[i];
        if (!s->tex || s->location != src_loc || src_abs < s->offset) continue;
        const u32 d = src_abs - s->offset;
        if (d / src_pitch >= 2u * s->h) continue;
        if (si >= 0 && g.surfaces[si].offset > s->offset) continue;
        si = (int)i; gx = (d % src_pitch) / 4u; gy = d / src_pitch;
    }
    if (si < 0) return 0;
    /* Destination: the display buffer this tile writes into. */
    int bi = -1;
    for (u32 b = 0; b < 8; b++) {
        const display_buffer_t* d = &g.display_buffers[b];
        if (d->valid && d->location == dst_loc && dst_abs >= d->offset &&
            dst_abs < d->offset + d->pitch * d->height) { bi = (int)b; break; }
    }
    if (bi < 0) return 0;
    const display_buffer_t* db = &g.display_buffers[bi];
    const u32 dx = (dst_abs - db->offset) % db->pitch / 4u + out_x;
    const u32 dy = (dst_abs - db->offset) / db->pitch + out_y;
    const u32 slot = surface_get(db->location, db->offset, db->width, db->height, g.surfaces[si].fmt);
    if (slot == LD_INVALID_SURFACE || (int)slot == si) return 0;
    surface_t* dst = &g.surfaces[slot];
    if (scaled) {
        /* Source extent in the blit's source units, which match host pixels
         * for a surface the host renders at its guest size. */
        u32 w = out_w, h = out_h;
        if (dx >= dst->w || dy >= dst->h) return 0;
        if (dx + w > dst->w) w = dst->w - dx;
        if (dy + h > dst->h) h = dst->h - dy;
        const float sw = (float)out_w * ((float)ds / 1048576.0f);
        const float sh = (float)out_h * ((float)dt / 1048576.0f);
        return ld_scaled_blit((u32)si, (float)gx, (float)gy, sw, sh, slot, dx, dy, w, h);
    }
    if (dst->fmt != g.surfaces[si].fmt) return 0;
    const u32 k = ds >> 20;                       /* 20.12 fixed -> integer factor */
    const u32 sx = gx, sy = gy;
    u32 w = out_w, h = out_h;
    if (dx >= dst->w || dy >= dst->h || sx >= g.surfaces[si].w || sy >= g.surfaces[si].h) return 0;
    if (dx + w > dst->w) w = dst->w - dx;
    if (dy + h > dst->h) h = dst->h - dy;
    if (sx + w * k > g.surfaces[si].w) w = (g.surfaces[si].w - sx) / k;
    if (sy + h * k > g.surfaces[si].h) h = (g.surfaces[si].h - sy) / k;
    if (!w || !h) return 0;
    const u32 ssc = g.surfaces[si].sq, dsc = dst->sq;
    /* different resolution scales: no copy can express it (fix 74); nor a downsample at a
     * fractional scale, whose guest pixel is no whole number of host pixels (fix 108) */
    if (ssc != dsc || (k > 1 && (ssc & 3u)))
        return ld_scaled_blit((u32)si, (float)sx, (float)sy, (float)(w * k), (float)(h * k),
                              slot, dx, dy, w, h);
    if (k > 1) {
        if (!ld_downsample((u32)si, ld_sd(sx, ssc), ld_sd(sy, ssc), k, slot, ld_sd(dx, ssc), ld_sd(dy, ssc),
                           ld_sd(w, ssc), ld_sd(h, ssc)))
            return 0;
        ld_surface_note_write(slot, LD_SURFACE_WRITE_COPY);
        return 1;
    }
    ID3D12Resource* s = g.surfaces[si].tex;
    D3D12_RESOURCE_BARRIER b[2] = {0};
    for (int q = 0; q < 2; q++) {
        b[q].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[q].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[q].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    b[0].Transition.pResource = s;        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = dst->tex; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    D3D12_TEXTURE_COPY_LOCATION sl = {0}, dl = {0};
    sl.pResource = s;        sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.pResource = dst->tex; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box = { ld_sd(sx, ssc), ld_sd(sy, ssc), 0, ld_sd(sx + w, ssc), ld_sd(sy + h, ssc), 1 };
    {   /* the destination's own rounding may differ by a pixel at a fractional scale: clamp */
        const u32 ddx = ld_sd(dx, ssc), ddy = ld_sd(dy, ssc), dmw = LD_HW(dst), dmh = LD_HH(dst);
        if (ddx + (box.right - box.left) > dmw) box.right = box.left + (dmw > ddx ? dmw - ddx : 0);
        if (ddy + (box.bottom - box.top) > dmh) box.bottom = box.top + (dmh > ddy ? dmh - ddy : 0);
        if (box.right > box.left && box.bottom > box.top)
            g.list->lpVtbl->CopyTextureRegion(g.list, &dl, ddx, ddy, 0, &sl, &box);
    }
    for (int q = 0; q < 2; q++) {
        b[q].Transition.StateBefore = b[q].Transition.StateAfter;
        b[q].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    ld_surface_note_write(slot, LD_SURFACE_WRITE_COPY);
    if (s_csv_file && s_csv_gate_open) {
        fprintf(s_csv_file, "#resolve,%u,%u:0x%X,%u:0x%X,%u,%u,%ux%u\n", g_ld_frames,
                src_loc, src_abs, dst_loc, dst_abs, sx, sy, w, h);
        fflush(s_csv_file);
    }
    return 1;
}

void rsx_live_draw_note_resolve(u32 src_loc, u32 src_abs, u32 dst_loc, u32 dst_abs)
{
    if (!g.ready) return;
    for (u32 b = 0; b < 8; b++) {
        display_buffer_t* d = &g.display_buffers[b];
        if (!d->valid || d->location != dst_loc || d->offset != dst_abs) continue;
        for (u32 i = 0; i < g.n_surfaces; i++) {
            const surface_t* s = &g.surfaces[i];
            if (s->tex && s->location == src_loc && s->offset == src_abs) {
                if (d->resolve_src != (int)i + 1)
                    fprintf(stderr, "[live-draw] display buffer %u resolves from surface %u (0x%X)\n",
                            b, i, s->offset);
                d->resolve_src = (int)i + 1;
                return;
            }
        }
    }
}

static int ld_blit_gpu(u32 src_loc, u32 src_abs, u32 src_pitch,
                       u32 dst_loc, u32 dst_abs, u32 dst_pitch, u32 w, u32 h)
{
    if (!g.ready || !src_pitch || !dst_pitch || !w || !h) return 0;
    u32 sx, sy, dx = 0, dy = 0;
    const int si = surface_containing(src_loc, src_abs, src_pitch, w, h, &sx, &sy);
    if (si < 0) return -1;            /* source is not a live surface */
    int di = surface_containing(dst_loc, dst_abs, dst_pitch, w, h, &dx, &dy);
    if (di < 0) {
        const u32 slot = surface_get(dst_loc, dst_abs, dst_pitch / 4u, h,
                                     g.surfaces[si].fmt);
        if (slot == LD_INVALID_SURFACE) return -2;
        di = (int)slot;
        if (w > g.surfaces[di].w || h > g.surfaces[di].h) return -3;
    }
    if (di == si) return -4;
    if (g.surfaces[di].fmt != g.surfaces[si].fmt) return -5;
    const u32 bsc = g.surfaces[si].sq;
    if (bsc != g.surfaces[di].sq)   /* different resolution scales: draw it (fix 74) */
        return ld_scaled_blit((u32)si, (float)sx, (float)sy, (float)w, (float)h, (u32)di, dx, dy, w, h) ? 1 : -6;
    ID3D12Resource* src = g.surfaces[si].tex;
    ID3D12Resource* dst = g.surfaces[di].tex;
    D3D12_RESOURCE_BARRIER b[2] = {0};
    for (int k = 0; k < 2; k++) {
        b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[k].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[k].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    b[0].Transition.pResource = src; b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.pResource = dst; b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    D3D12_TEXTURE_COPY_LOCATION s = {0}, d = {0};
    s.pResource = src; s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.pResource = dst; d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box = { sx * bsc, sy * bsc, 0, (sx + w) * bsc, (sy + h) * bsc, 1 };
    g.list->lpVtbl->CopyTextureRegion(g.list, &d, dx * bsc, dy * bsc, 0, &s, &box);
    for (int k = 0; k < 2; k++) {
        b[k].Transition.StateBefore = b[k].Transition.StateAfter;
        b[k].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    ld_surface_note_write((u32)di, LD_SURFACE_WRITE_COPY);
    return 1;
}

static u32 current_surface(void)
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    const u32 slot = surface_get(sf.color_location[0], sf.color_offset[0],
                                 sf.clip_w, sf.clip_h,
                                 ld_surface_dxgi(sf.color_format));
    if (slot != LD_INVALID_SURFACE) {
        g.surfaces[slot].pitch = sf.color_pitch[0];
        g.surfaces[slot].used_frame = g_ld_frames;
    }
    return slot;
}

/* On RSX each zeta (depth) address is distinct memory. The offline renderer's
 * s31 fix proved that sharing one D3D depth resource across all of this game's
 * shadow, scene and post-processing passes cross-contaminates later depth
 * tests. Keep the legacy shared target only as a bounded allocation fallback. */
static int honor_zeta_track(void)
{
    static int initialized = 0;
    static int enabled = 1;
    if (!initialized) {
        initialized = 1;
        enabled = getenv("RSX_NO_ZETA_TRACK") ? 0 : 1;
        fprintf(stderr, "[zetatrack] live per-zeta depth %s\n",
                enabled ? "ON" : "OFF (legacy shared target)");
    }
    return enabled;
}

static D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle(u32 slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    g.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.dsv_heap, &h);
    h.ptr += (size_t)slot * g.dsv_step;
    return h;
}

/* The R32F snapshot is sized from the clip of the first pass that bound the
 * zeta. A title that first binds its full-screen zeta with a smaller clip
 * (a 512x512 pass into a 1280x720 depth buffer) kept a 512x512 snapshot, and
 * every later full-size read of that depth saw 0 outside the top-left
 * corner. Grow the snapshot to the largest clip bound since, within the
 * depth resource. */
static void zdepth_grow_snapshot(u32 i, u32 rt_w, u32 rt_h)
{
    zdepth_t* z = &g.zdepths[i];
    if (!z->snapshot) return;
    u32 nw = rt_w < z->w ? rt_w : z->w, nh = rt_h < z->h ? rt_h : z->h;
    if (nw < z->snapshot_w) nw = z->snapshot_w;
    if (nh < z->snapshot_h) nh = z->snapshot_h;
    if (nw == z->snapshot_w && nh == z->snapshot_h) return;
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = ld_sd(nw, z->sq);
    rd.Height = ld_sd(nh, z->sq);
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Resource* snap = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
            &IID_ID3D12Resource, (void**)&snap))) {
        fprintf(stderr, "[zetatrack] snapshot grow failed %u:0x%X %ux%u\n",
                z->location, z->offset, nw, nh);
        return;
    }
    fprintf(stderr, "[zetatrack] snapshot %u:0x%X grown %ux%u -> %ux%u\n",
            z->location, z->offset, z->snapshot_w, z->snapshot_h, nw, nh);
    /* The open command list may still read the old one. */
    retire_texture(z->snapshot);
    z->snapshot = snap;
    z->snapshot_w = nw;
    z->snapshot_h = nh;
    z->snapshot_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    srv_write_zdepth(SRV_ZDEPTH_BASE + i, z->snapshot);
    uav_write_zdepth(UAV_ZDEPTH_BASE + i, z->snapshot);
    /* The depth resource still holds what the old snapshot held (a clear
     * would have invalidated both): resolve it again at the next read. */
    if (z->snapshot_valid) z->had_write = 1;
    z->snapshot_valid = 0;
}

/* Returns DSV slot 1+i. Slot 0 is the legacy shared depth fallback. */
static u32 zdepth_get(u32 location, u32 offset, u32 rt_w, u32 rt_h)
{
    if (!honor_zeta_track()) return 0;
    /* The DSV must cover the complete live framebuffer/viewport it is bound
     * with.  Some early passes declare a smaller clip than the active canvas;
     * allocating only that clip causes the D3D device to reject later
     * surface/PSO creation.  Sampling a declared-size window from this padded
     * backing remains a separate SRV concern. */
    u32 want_w = rt_w > g.width ? rt_w : g.width;
    u32 want_h = rt_h > g.height ? rt_h : g.height;
    /* Scale of the backing (canvas-padded), the same as every colour target bound with it (fix 74). */
    const u32 want_sc = ld_surface_scale(want_w, want_h);
    u32 slot = MAX_SURFACES;
    for (u32 i = 0; i < g.n_zdepths; i++) {
        zdepth_t* z = &g.zdepths[i];
        if (z->location == location && z->offset == offset) {
            if (z->w >= want_w && z->h >= want_h && z->sq == want_sc) {
                zdepth_grow_snapshot(i, rt_w, rt_h);
                return 1 + i;
            }
            slot = i;
            break;
        }
    }
    if (slot == MAX_SURFACES) {
        if (g.n_zdepths >= MAX_SURFACES) {
            fprintf(stderr, "[zetatrack] live cache full; shared fallback\n");
            return 0;
        }
        slot = g.n_zdepths;
    } else {
        zdepth_t* old = &g.zdepths[slot];
        if (old->sq == want_sc) {   /* across scales the old size would bypass ld_surface_scale (fix 74) */
            if (want_w < old->w) want_w = old->w;
            if (want_h < old->h) want_h = old->h;
        }
        fprintf(stderr,
                "[zetatrack] live zeta %u:0x%X outgrown %ux%u -> %ux%u (scale %u -> %u)\n",
                location, offset, old->w, old->h, want_w, want_h, old->sq, want_sc);
        if (old->tex) {
            /* Draws already recorded in the open command list may still
             * reference this DSV.  D3D12 command lists do not retain resource
             * lifetimes for the application, so release it only after the
             * next submit/fence completes. */
            retire_texture(old->tex);
            old->tex = NULL;
        }
        if (old->snapshot) {
            retire_texture(old->snapshot);
            old->snapshot = NULL;
        }
        if (old->argb) {
            retire_texture(old->argb);
            old->argb = NULL;
        }
        old->argb_valid = 0;
    }

    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = ld_sd(want_w, want_sc);
    rd.Height = ld_sd(want_h, want_sc);
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32G8X24_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv = {0};
    /* Optimized clear values must use the typed DSV format even though the
     * resource itself is typeless so it can also be exposed through an SRV. */
    cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    cv.DepthStencil.Depth = 1.0f;
    zdepth_t* z = &g.zdepths[slot];
    HRESULT create_hr = g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
            &IID_ID3D12Resource, (void**)&z->tex);
    if (FAILED(create_hr)) {
        fprintf(stderr,
                "[zetatrack] live create failed %u:0x%X hr=0x%08lX; shared fallback\n",
                location, offset, (unsigned long)create_hr);
        z->tex = NULL;
        return 0;
    }
    z->location = location;
    z->offset = offset;
    z->w = want_w;
    z->h = want_h;
    z->sq = want_sc;
    z->had_write = 0;
    z->snapshot_valid = 0;
    z->snapshot_w = rt_w ? rt_w : want_w;
    z->snapshot_h = rt_h ? rt_h : want_h;
    if (z->snapshot_w > want_w) z->snapshot_w = want_w;
    if (z->snapshot_h > want_h) z->snapshot_h = want_h;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsvd = {0};
    dsvd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g.dev->lpVtbl->CreateDepthStencilView(
        g.dev, z->tex, &dsvd, dsv_handle(1 + slot));

    /* D3D12 forbids a partial CopyTextureRegion from a depth/stencil
     * resource.  Keep the replay-proven logical dimensions and resolve the
     * depth plane with a compute shader instead; that is a normal SRV read,
     * not a depth-resource copy operation. */
    D3D12_RESOURCE_DESC snapshot_rd = {0};
    snapshot_rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    snapshot_rd.Width = ld_sd(z->snapshot_w, want_sc);
    snapshot_rd.Height = ld_sd(z->snapshot_h, want_sc);
    snapshot_rd.DepthOrArraySize = 1;
    snapshot_rd.MipLevels = 1;
    snapshot_rd.Format = DXGI_FORMAT_R32_FLOAT;
    snapshot_rd.SampleDesc.Count = 1;
    snapshot_rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    HRESULT snapshot_hr = g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &snapshot_rd,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
            &IID_ID3D12Resource, (void**)&z->snapshot);
    if (FAILED(snapshot_hr)) {
        fprintf(stderr,
                "[zetatrack] live snapshot create failed %u:0x%X "
                "%ux%u hr=0x%08lX; guest fallback\n",
                location, offset, z->snapshot_w, z->snapshot_h,
                (unsigned long)snapshot_hr);
        z->snapshot = NULL;
    } else {
        z->snapshot_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        srv_write_depth_source(SRV_DEPTH_SOURCE_BASE + slot, z->tex);
        srv_write_zdepth(SRV_ZDEPTH_BASE + slot, z->snapshot);
        uav_write_zdepth(UAV_ZDEPTH_BASE + slot, z->snapshot);
    }
    g.list->lpVtbl->ClearDepthStencilView(
        g.list, dsv_handle(1 + slot),
        D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        1.0f, 0, 0, NULL);
    z->cleared = 1;
    fprintf(stderr,
            "[zetatrack] live new #%u %u:0x%X backing=%ux%u "
            "clip=%ux%u canvas=%ux%u\n",
            slot, location, offset, want_w, want_h,
            rt_w, rt_h, g.width, g.height);
    if (slot == g.n_zdepths) g.n_zdepths++;
    return 1 + slot;
}

/* Preserve the last completed depth-writing pass before the guest clears or
 * reuses its live zeta.  The replay renderer gets these bytes from its
 * captured cross-frame memory image; live rendering must explicitly retain
 * the equivalent GPU result because the guest never reads it back to CPU
 * VRAM. */
static int zdepth_snapshot(u32 slot)
{
    if (!slot) return 0;
    zdepth_t* z = &g.zdepths[slot - 1];
    if (!z->snapshot || !g.depth_snapshot_rootsig ||
        !g.depth_snapshot_pso)
        return 0;
    if (!z->had_write) return z->snapshot_valid;

    D3D12_GPU_DESCRIPTOR_HANDLE source_table, destination_table;
    if (!depth_snapshot_descriptors(
            slot - 1u, &source_table, &destination_table)) {
        fprintf(stderr,
                "[zetatrack] depth snapshot descriptor ring exhausted "
                "at frame %u\n",
                g_ld_frames);
        return z->snapshot_valid;
    }

    D3D12_RESOURCE_BARRIER bars[2] = {0};
    u32 nbar = 0;
    bars[nbar].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bars[nbar].Transition.pResource = z->tex;
    bars[nbar].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bars[nbar].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    bars[nbar].Transition.StateAfter =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    nbar++;
    if (z->snapshot_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        bars[nbar].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bars[nbar].Transition.pResource = z->snapshot;
        bars[nbar].Transition.Subresource =
            D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bars[nbar].Transition.StateBefore = z->snapshot_state;
        bars[nbar].Transition.StateAfter =
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        nbar++;
    }
    g.list->lpVtbl->ResourceBarrier(g.list, nbar, bars);

    g.gfx_epoch++;   /* fix 118: a compute pass replaces the graphics state on g.list */
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, g.depth_snapshot_pso);
    g.list->lpVtbl->SetComputeRootSignature(
        g.list, g.depth_snapshot_rootsig);
    g.list->lpVtbl->SetComputeRootDescriptorTable(
        g.list, 0, source_table);
    g.list->lpVtbl->SetComputeRootDescriptorTable(
        g.list, 1, destination_table);
    const u32 zsnap_size[2] = {ld_sd(z->snapshot_w, z->sq), ld_sd(z->snapshot_h, z->sq)};
    g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 2, 2, zsnap_size, 0);
    g.list->lpVtbl->Dispatch(
        g.list, (zsnap_size[0] + 7u) / 8u,
        (zsnap_size[1] + 7u) / 8u, 1);

    D3D12_RESOURCE_BARRIER uav_done = {0};
    uav_done.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uav_done.UAV.pResource = z->snapshot;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &uav_done);

    D3D12_RESOURCE_BARRIER done[2] = {0};
    done[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    done[0].Transition.pResource = z->tex;
    done[0].Transition.Subresource =
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    done[0].Transition.StateBefore =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    done[0].Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    done[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    done[1].Transition.pResource = z->snapshot;
    done[1].Transition.Subresource =
        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    done[1].Transition.StateBefore =
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    done[1].Transition.StateAfter =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, done);
    z->snapshot_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    z->snapshot_valid = 1;
    z->had_write = 0;
    z->argb_valid = 0;
    return 1;
}

/* A colour-format (A8R8G8B8) read of a zeta address. On the RSX that reads the D24S8 words as
 * bytes: A = depth bits 23-16, R = 15-8, G = 7-0, B = stencil. Demon's Souls rebuilds depth that
 * way (dot(tex.wxy, c)) for its depth/motion blur factor; the live zeta exists only on the host,
 * the read fell through to guest VRAM and the blur covered the whole screen (NOTES fix 22).
 * This packs the R32F snapshot into those bytes (stencil 0) with a compute pass, once per depth
 * write. Returns the SRV slot, or 0. LD_DEPTH_AS_COLOR=0 = old behaviour. */
static u32 zdepth_argb(u32 i)
{
    zdepth_t* z = &g.zdepths[i];
    if (!g.depth_argb_pso || !zdepth_snapshot(1 + i) || !z->snapshot) return 0;
    if (z->argb_valid && z->argb && z->argb_w == z->snapshot_w && z->argb_h == z->snapshot_h)
        return SRV_ZARGB_BASE + i;
    if (!z->argb || z->argb_w != z->snapshot_w || z->argb_h != z->snapshot_h) {
        if (z->argb) { retire_texture(z->argb); z->argb = NULL; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = ld_sd(z->snapshot_w, z->sq); rd.Height = ld_sd(z->snapshot_h, z->sq); rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&z->argb))) {
            z->argb = NULL;
            return 0;
        }
        z->argb_w = z->snapshot_w; z->argb_h = z->snapshot_h;
        srv_write(SRV_ZARGB_BASE + i, z->argb);
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {0};
        ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g.dev->lpVtbl->CreateUnorderedAccessView(g.dev, z->argb, NULL, &ud, srv_cpu(UAV_ZARGB_BASE + i));
    }
    if (g.srv_ring_used >= SRV_RING_TABLES) return 0;
    const u32 base = g.srv_ring_used++ * SRV_TABLE_SIZE;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_heap, &cpu);
    cpu.ptr += (size_t)base * g.srv_step;
    g.dev->lpVtbl->CopyDescriptorsSimple(g.dev, 1, cpu, srv_cpu(SRV_ZDEPTH_BASE + i),
                                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cpu.ptr += g.srv_step;
    g.dev->lpVtbl->CopyDescriptorsSimple(g.dev, 1, cpu, srv_cpu(UAV_ZARGB_BASE + i),
                                         D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE src_table, dst_table;
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.srv_heap, &src_table);
    src_table.ptr += (u64)base * g.srv_step;
    dst_table = src_table; dst_table.ptr += g.srv_step;

    D3D12_RESOURCE_BARRIER b[2] = {0};
    for (int k = 0; k < 2; k++) {
        b[k].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[k].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    b[0].Transition.pResource = z->snapshot;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[1].Transition.pResource = z->argb;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    g.gfx_epoch++;   /* fix 118: a compute pass replaces the graphics state on g.list */
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, g.depth_argb_pso);
    g.list->lpVtbl->SetComputeRootSignature(g.list, g.depth_snapshot_rootsig);
    g.list->lpVtbl->SetComputeRootDescriptorTable(g.list, 0, src_table);
    g.list->lpVtbl->SetComputeRootDescriptorTable(g.list, 1, dst_table);
    const u32 zsnap_size[2] = {ld_sd(z->argb_w, z->sq), ld_sd(z->argb_h, z->sq)};
    g.list->lpVtbl->SetComputeRoot32BitConstants(g.list, 2, 2, zsnap_size, 0);
    g.list->lpVtbl->Dispatch(g.list, (zsnap_size[0] + 7u) / 8u, (zsnap_size[1] + 7u) / 8u, 1);
    for (int k = 0; k < 2; k++) {
        const D3D12_RESOURCE_STATES s = b[k].Transition.StateBefore;
        b[k].Transition.StateBefore = b[k].Transition.StateAfter;
        b[k].Transition.StateAfter = s;
    }
    g.list->lpVtbl->ResourceBarrier(g.list, 2, b);
    z->argb_valid = 1;
    return SRV_ZARGB_BASE + i;
}

/* ---------------------------------------------------------------------------
 * PSO cache (VP+FP+render-state keyed)
 * -----------------------------------------------------------------------*/
static u64 fnv1a(const void* data, u32 n, u64 h)
{
    const u8* p = (const u8*)data;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

static int sampler_table_needs_flush(const u32 slots[SMP_TABLE_SIZE])
{
    if (g.smp_ring_used < SMP_RING_TABLES) return 0;
    for (u32 i = 0; i < g.smp_ring_used; i++)
        if (memcmp(g.smp_ring_slots[i], slots,
                   sizeof(g.smp_ring_slots[i])) == 0)
            return 0;
    return 1;
}

static u32 shader_disk_cache_stage_index(u32 stage)
{
    return stage == 'V' ? 0u : 1u;
}

static void shader_disk_cache_progress(u64 value)
{
    if (value > 4u && (value & (value - 1u)) != 0u)
        return;
    fprintf(stderr,
            "[shader-disk-cache] hits{vs=%llu ps=%llu} "
            "misses{vs=%llu ps=%llu} writes{vs=%llu ps=%llu} "
            "rejects=%llu\n",
            (unsigned long long)g_ld_shader_disk_hits[0],
            (unsigned long long)g_ld_shader_disk_hits[1],
            (unsigned long long)g_ld_shader_disk_misses[0],
            (unsigned long long)g_ld_shader_disk_misses[1],
            (unsigned long long)g_ld_shader_disk_writes[0],
            (unsigned long long)g_ld_shader_disk_writes[1],
            (unsigned long long)g_ld_shader_disk_rejects);
}

static int shader_disk_cache_prepare(void)
{
    if (g_ld_shader_disk_ready >= 0)
        return g_ld_shader_disk_ready;
    g_ld_shader_disk_ready = 0;
    if (getenv("RSX_NO_SHADER_DISK_CACHE")) {
        fprintf(stderr, "[shader-disk-cache] disabled\n");
        return 0;
    }

    const char* override_dir = getenv("RSX_SHADER_CACHE_DIR");
    if (override_dir && override_dir[0]) {
        if (snprintf(g_ld_shader_disk_dir, sizeof(g_ld_shader_disk_dir),
                     "%s", override_dir) < 0 ||
            strlen(g_ld_shader_disk_dir) >= sizeof(g_ld_shader_disk_dir) - 1u)
            return 0;
    } else {
        CreateDirectoryA("scratch", NULL);
        snprintf(g_ld_shader_disk_dir, sizeof(g_ld_shader_disk_dir),
                 "scratch\\rsx_shader_cache_v%u",
                 SHADER_DISK_CACHE_VERSION);
    }

    if (!CreateDirectoryA(g_ld_shader_disk_dir, NULL) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        fprintf(stderr,
                "[shader-disk-cache] cannot create '%s' error=%lu\n",
                g_ld_shader_disk_dir, (unsigned long)GetLastError());
        return 0;
    }
    const DWORD attributes = GetFileAttributesA(g_ld_shader_disk_dir);
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        !(attributes & FILE_ATTRIBUTE_DIRECTORY))
        return 0;

    g_ld_shader_disk_ready = 1;
    { char pat[MAX_PATH], f[MAX_PATH]; WIN32_FIND_DATAA fd;   /* fix 62: half-written files of killed runs */
      snprintf(pat, sizeof pat, "%s\\*.tmp.*", g_ld_shader_disk_dir);
      HANDLE h = FindFirstFileA(pat, &fd);
      if (h != INVALID_HANDLE_VALUE) {
          do { snprintf(f, sizeof f, "%s\\%s", g_ld_shader_disk_dir, fd.cFileName); DeleteFileA(f); }
          while (FindNextFileA(h, &fd));
          FindClose(h);
      } }
    fprintf(stderr, "[shader-disk-cache] enabled dir='%s' version=%u\n",
            g_ld_shader_disk_dir, SHADER_DISK_CACHE_VERSION);
    return 1;
}

static int shader_disk_cache_path(
    char path[MAX_PATH], u32 stage, u64 hash, u32 source_length)
{
    if (!shader_disk_cache_prepare())
        return 0;
    const int length = snprintf(
        path, MAX_PATH, "%s\\%c_%016llX_%08X.bin",
        g_ld_shader_disk_dir, (char)stage,
        (unsigned long long)hash, source_length);
    return length > 0 && length < MAX_PATH;
}

static ID3DBlob* shader_disk_cache_load(
    u32 stage, const char* source, u32 source_length, u64 hash)
{
    char path[MAX_PATH];
    const u32 stage_index = shader_disk_cache_stage_index(stage);
    if (!shader_disk_cache_path(path, stage, hash, source_length))
        return NULL;

    FILE* file = fopen(path, "rb");
    if (!file) {
        const u64 value = (u64)InterlockedIncrement64((volatile LONG64*)&g_ld_shader_disk_misses[stage_index]);
        shader_disk_cache_progress(value);
        return NULL;
    }

    shader_disk_cache_header header;
    memset(&header, 0, sizeof(header));
    int valid = fread(&header, sizeof(header), 1, file) == 1 &&
        header.magic == SHADER_DISK_CACHE_MAGIC &&
        header.version == SHADER_DISK_CACHE_VERSION &&
        header.stage == stage && header.source_hash == hash &&
        header.source_length == source_length && source_length <= 256u * 1024u &&
        header.blob_length > 0 &&
        header.blob_length <= SHADER_DISK_CACHE_MAX_BLOB;
    char* stored_source = NULL;
    ID3DBlob* blob = NULL;
    if (valid) {
        stored_source = (char*)malloc(source_length ? source_length : 1u);
        valid = stored_source != NULL &&
            fread(stored_source, 1, source_length, file) == source_length &&
            memcmp(stored_source, source, source_length) == 0;
    }
    if (valid) {
        valid = SUCCEEDED(D3DCreateBlob(header.blob_length, &blob)) && blob &&
            fread(blob->lpVtbl->GetBufferPointer(blob), 1,
                  header.blob_length, file) == header.blob_length;
    }
    free(stored_source);
    fclose(file);

    if (!valid) {
        if (blob)
            blob->lpVtbl->Release(blob);
        DeleteFileA(path);
        g_ld_shader_disk_rejects++;
        const u64 value = (u64)InterlockedIncrement64((volatile LONG64*)&g_ld_shader_disk_misses[stage_index]);
        shader_disk_cache_progress(value);
        return NULL;
    }

    const u64 value = (u64)InterlockedIncrement64((volatile LONG64*)&g_ld_shader_disk_hits[stage_index]);
    shader_disk_cache_progress(value);
    return blob;
}


/* Read the whole disk shader cache into the in-memory blob caches on a background thread at start
 * (Demon's Souls NOTES fix 63). Opening the files one by one when pipelines are first built cost
 * ~6 ms each when they were not in the OS file cache (scanned on open): the first gameplay frame
 * after loading a save built 87 pipelines and froze 584 ms, 542 of it in disk-cache reads. The
 * whole cache is ~13 MB and is read during the logos. Entries that fail any check are skipped (the
 * normal per-file path still validates and deletes them). RSX_SHADER_PRELOAD=0 = off. */
static void shader_blob_cache_insert_accounted(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, ID3DBlob* blob, u32 stage, int hash_seen);
static DWORD WINAPI shader_disk_preload(LPVOID unused)
{
    (void)unused;
    const unsigned long long t0 = ps3_qpc_us();
    char pat[MAX_PATH], path[MAX_PATH];
    snprintf(pat, sizeof pat, "%s\\*.bin", g_ld_shader_disk_dir);
    WIN32_FIND_DATAA fd;
    HANDLE fh = FindFirstFileA(pat, &fd);
    if (fh == INVALID_HANDLE_VALUE) return 0;
    u32 n = 0; unsigned long long bytes = 0;
    char* buf = NULL; size_t cap = 0;
    do {
        const char st = fd.cFileName[0];
        if (st != 'V' && st != 'P') continue;
        const size_t size = (size_t)fd.nFileSizeLow;
        if (fd.nFileSizeHigh || size < sizeof(shader_disk_cache_header) || size > 2u * 1024 * 1024) continue;
        if (size > cap) { char* nb = (char*)realloc(buf, size); if (!nb) break; buf = nb; cap = size; }
        snprintf(path, sizeof path, "%s\\%s", g_ld_shader_disk_dir, fd.cFileName);
        FILE* f = fopen(path, "rb");
        if (!f) continue;
        const size_t got = fread(buf, 1, size, f);
        fclose(f);
        if (got != size) continue;
        shader_disk_cache_header h;
        memcpy(&h, buf, sizeof h);
        if (h.magic != SHADER_DISK_CACHE_MAGIC || h.version != SHADER_DISK_CACHE_VERSION ||
            h.stage != (u32)st || h.source_length > 256u * 1024u || !h.blob_length ||
            h.blob_length > SHADER_DISK_CACHE_MAX_BLOB ||
            sizeof h + (size_t)h.source_length + h.blob_length != size) continue;
        const char* src = buf + sizeof h;
        if (fnv1a(src, h.source_length, 1469598103934665603ull) != h.source_hash) continue;
        ID3DBlob* blob = NULL;
        if (FAILED(D3DCreateBlob(h.blob_length, &blob)) || !blob) continue;
        memcpy(blob->lpVtbl->GetBufferPointer(blob), src + h.source_length, h.blob_length);
        shader_blob_cache_insert_accounted(st == 'V' ? &g.vs_blobs : &g.ps_blobs, src, h.source_length,
                                           h.source_hash, blob, (u32)st, 0);
        blob->lpVtbl->Release(blob);   /* the cache holds its own reference */
        n++; bytes += size;
    } while (FindNextFileA(fh, &fd));
    FindClose(fh);
    free(buf);
    fprintf(stderr, "[shader-disk-cache] preloaded %u shaders (%.1f MB) in %.0f ms\n",
            n, bytes / 1048576.0, (ps3_qpc_us() - t0) / 1000.0);
    return 0;
}

static void shader_disk_cache_store(
    u32 stage, const char* source, u32 source_length, u64 hash,
    ID3DBlob* blob)
{
    if (!blob || source_length > 256u * 1024u)
        return;
    const size_t blob_length = blob->lpVtbl->GetBufferSize(blob);
    if (!blob_length || blob_length > SHADER_DISK_CACHE_MAX_BLOB)
        return;

    char path[MAX_PATH], temporary[MAX_PATH];
    if (!shader_disk_cache_path(path, stage, hash, source_length))
        return;
    const int temporary_length = snprintf(
        temporary, sizeof(temporary), "%s.tmp.%lu.%lu", path,
        (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    if (temporary_length <= 0 || temporary_length >= sizeof(temporary))
        return;

    shader_disk_cache_header header;
    memset(&header, 0, sizeof(header));
    header.magic = SHADER_DISK_CACHE_MAGIC;
    header.version = SHADER_DISK_CACHE_VERSION;
    header.stage = stage;
    header.source_length = source_length;
    header.blob_length = (u32)blob_length;
    header.source_hash = hash;

    FILE* file = fopen(temporary, "wb");
    if (!file)
        return;
    const int wrote = fwrite(&header, sizeof(header), 1, file) == 1 &&
        fwrite(source, 1, source_length, file) == source_length &&
        fwrite(blob->lpVtbl->GetBufferPointer(blob), 1,
               blob_length, file) == blob_length &&
        fflush(file) == 0;
    fclose(file);
    if (!wrote || !MoveFileExA(
            temporary, path,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(temporary);
        return;
    }

    const u32 stage_index = shader_disk_cache_stage_index(stage);
    const u64 value = (u64)InterlockedIncrement64((volatile LONG64*)&g_ld_shader_disk_writes[stage_index]);
    shader_disk_cache_progress(value);
}

static u64 ld_hash_structural_render_state(
    const render_state_t* state, u64 hash)
{
#define LD_HASH_RENDER_FIELD(name) \
    hash = fnv1a(&state->name, sizeof(state->name), hash)
    /* Alpha payload is deliberately absent. Enable and compare mode still
     * select distinct shader/PSO behavior. Every other D3D12 render-state
     * field is listed explicitly so struct padding can never become identity. */
    LD_HASH_RENDER_FIELD(alpha_test_enable);
    LD_HASH_RENDER_FIELD(alpha_func);
    LD_HASH_RENDER_FIELD(blend_enable);
    LD_HASH_RENDER_FIELD(sf_rgb);
    LD_HASH_RENDER_FIELD(df_rgb);
    LD_HASH_RENDER_FIELD(sf_a);
    LD_HASH_RENDER_FIELD(df_a);
    LD_HASH_RENDER_FIELD(eq_rgb);
    LD_HASH_RENDER_FIELD(eq_a);
    LD_HASH_RENDER_FIELD(depth_test);
    LD_HASH_RENDER_FIELD(depth_write);
    LD_HASH_RENDER_FIELD(depth_func);
    LD_HASH_RENDER_FIELD(cull_enable);
    LD_HASH_RENDER_FIELD(cull_face);
    LD_HASH_RENDER_FIELD(front_face);
    LD_HASH_RENDER_FIELD(color_mask);
    LD_HASH_RENDER_FIELD(rt_fmt);
    LD_HASH_RENDER_FIELD(rt_count);
    LD_HASH_RENDER_FIELD(stencil_enable);
    LD_HASH_RENDER_FIELD(stencil_two_sided);
    LD_HASH_RENDER_FIELD(s_func);
    LD_HASH_RENDER_FIELD(s_func_mask);
    LD_HASH_RENDER_FIELD(s_write_mask);
    LD_HASH_RENDER_FIELD(s_fail);
    LD_HASH_RENDER_FIELD(s_zfail);
    LD_HASH_RENDER_FIELD(s_zpass);
    LD_HASH_RENDER_FIELD(bs_func);
    LD_HASH_RENDER_FIELD(bs_fail);
    LD_HASH_RENDER_FIELD(bs_zfail);
    LD_HASH_RENDER_FIELD(bs_zpass);
#undef LD_HASH_RENDER_FIELD
    return hash;
}

/*
 * PSO identity includes render state, but D3DCompile only consumes the final
 * generated shader text.  Keep those cache boundaries separate: one exact
 * HLSL program is compiled once and its bytecode is reused by every PSO state
 * variant that references it.  The source bytes are retained for collision-
 * safe equality; the 64-bit hash is only an index accelerator.
 */
/* Both caches are used by the renderer and the pipeline workers (fix 62). */
static SRWLOCK g_ld_blob_lock = SRWLOCK_INIT;

/* A shader being compiled right now (fix 62): a second pipeline that needs the same new shader (a
 * character's main and shadow passes) waits for that compile instead of running fxc on it too. */
static SRWLOCK g_ld_cc_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_ld_cc_cv = CONDITION_VARIABLE_INIT;
static struct { u64 hash; u32 len, stage; } g_ld_cc[64];
static u32 g_ld_n_cc;
/* 1 = this thread compiles it (call ld_compile_release after inserting); 0 = another thread was
 * compiling it and has finished -- look in the cache (it may have failed). */
static int ld_compile_claim(u32 stage, u64 hash, u32 len)
{
    AcquireSRWLockExclusive(&g_ld_cc_lock);
    int waited = 0;
    for (;;) {
        u32 i = 0;
        while (i < g_ld_n_cc && !(g_ld_cc[i].hash == hash && g_ld_cc[i].len == len && g_ld_cc[i].stage == stage)) i++;
        if (i == g_ld_n_cc) break;
        waited = 1;
        SleepConditionVariableSRW(&g_ld_cc_cv, &g_ld_cc_lock, INFINITE, 0);
    }
    int mine = 0;
    if (!waited && g_ld_n_cc < sizeof g_ld_cc / sizeof g_ld_cc[0]) {
        g_ld_cc[g_ld_n_cc].hash = hash; g_ld_cc[g_ld_n_cc].len = len; g_ld_cc[g_ld_n_cc].stage = stage;
        g_ld_n_cc++; mine = 1;
    }
    ReleaseSRWLockExclusive(&g_ld_cc_lock);
    return mine ? 1 : (waited ? 0 : 2);   /* 2: table full, compile without a claim */
}
static void ld_compile_release(u32 stage, u64 hash, u32 len)
{
    AcquireSRWLockExclusive(&g_ld_cc_lock);
    for (u32 i = 0; i < g_ld_n_cc; i++)
        if (g_ld_cc[i].hash == hash && g_ld_cc[i].len == len && g_ld_cc[i].stage == stage) {
            g_ld_cc[i] = g_ld_cc[--g_ld_n_cc]; break; }
    ReleaseSRWLockExclusive(&g_ld_cc_lock);
    WakeAllConditionVariable(&g_ld_cc_cv);
}

static ID3DBlob* shader_blob_cache_find_locked(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, int* post_boundary_hit, int* hash_seen);
static ID3DBlob* shader_blob_cache_find(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, int* post_boundary_hit, int* hash_seen)
{
    AcquireSRWLockShared(&g_ld_blob_lock);
    ID3DBlob* b = shader_blob_cache_find_locked(cache, source, source_length, hash,
                                                post_boundary_hit, hash_seen);
    ReleaseSRWLockShared(&g_ld_blob_lock);
    return b;
}
static ID3DBlob* shader_blob_cache_find_locked(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, int* post_boundary_hit, int* hash_seen)
{
    if (post_boundary_hit)
        *post_boundary_hit = 0;
    if (hash_seen)
        *hash_seen = 0;
    for (u32 i = 0; i < cache->count; i++) {
        shader_blob_t* entry = &cache->entries[i];
        if (entry->hash != hash)
            continue;
        if (hash_seen)
            *hash_seen = 1;
        if (
            entry->source_length != source_length ||
            memcmp(entry->source, source, source_length) != 0)
            continue;
        if (post_boundary_hit && i >= FORMER_MAX_SHADER_BLOBS)
            *post_boundary_hit = 1;
        entry->blob->lpVtbl->AddRef(entry->blob);
        return entry->blob;
    }
    return NULL;
}

typedef enum {
    SHADER_BLOB_INSERT_SKIPPED = 0,
    SHADER_BLOB_INSERTED,
    SHADER_BLOB_INSERT_FULL
} shader_blob_insert_result;

static shader_blob_insert_result shader_blob_cache_insert(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, ID3DBlob* blob)
{
    if (!blob)
        return SHADER_BLOB_INSERT_SKIPPED;
    if (cache->count >= MAX_SHADER_BLOBS)
        return SHADER_BLOB_INSERT_FULL;
    char* source_copy = (char*)malloc((size_t)source_length + 1u);
    if (!source_copy)
        return SHADER_BLOB_INSERT_SKIPPED;
    memcpy(source_copy, source, source_length);
    source_copy[source_length] = '\0';
    shader_blob_t* entry = &cache->entries[cache->count++];
    entry->hash = hash;
    entry->source_length = source_length;
    entry->source = source_copy;
    entry->blob = blob;
    blob->lpVtbl->AddRef(blob);
    cache->retained_source_bytes += source_length;
    cache->retained_blob_bytes += blob->lpVtbl->GetBufferSize(blob);
    return SHADER_BLOB_INSERTED;
}

static void shader_blob_cache_insert_accounted(
    shader_blob_cache_t* cache, const char* source, u32 source_length,
    u64 hash, ID3DBlob* blob, u32 stage, int hash_seen)
{
    AcquireSRWLockExclusive(&g_ld_blob_lock);
    const u32 count_before = cache->count;
    ID3DBlob* already = shader_blob_cache_find_locked(cache, source, source_length, hash, NULL, NULL);
    const shader_blob_insert_result result = already ? SHADER_BLOB_INSERT_SKIPPED
        : shader_blob_cache_insert(cache, source, source_length, hash, blob);
    if (already) already->lpVtbl->Release(already);   /* another thread put it in first */
    ReleaseSRWLockExclusive(&g_ld_blob_lock);
#if defined(YZ_PERF_PROFILE)
    if (stage == 'V') {
        if (result == SHADER_BLOB_INSERTED) {
            g_ld_profile.total.vs_blob_inserts++;
            if (count_before >= FORMER_MAX_SHADER_BLOBS && !hash_seen)
                g_ld_profile.total.vs_post_boundary_distinct++;
        } else if (result == SHADER_BLOB_INSERT_FULL) {
            g_ld_profile.total.vs_blob_full_rejects++;
        }
    } else {
        if (result == SHADER_BLOB_INSERTED) {
            g_ld_profile.total.ps_blob_inserts++;
            if (count_before >= FORMER_MAX_SHADER_BLOBS && !hash_seen)
                g_ld_profile.total.ps_post_boundary_distinct++;
        } else if (result == SHADER_BLOB_INSERT_FULL) {
            g_ld_profile.total.ps_blob_full_rejects++;
        }
    }
#else
    (void)count_before;
    (void)result;
    (void)stage;
    (void)hash_seen;
#endif
}

static void shader_blob_cache_release(shader_blob_cache_t* cache)
{
    for (u32 i = 0; i < cache->count; i++) {
        shader_blob_t* entry = &cache->entries[i];
        if (entry->blob)
            entry->blob->lpVtbl->Release(entry->blob);
        free(entry->source);
    }
    memset(cache, 0, sizeof(*cache));
}

#if defined(YZ_PERF_PROFILE)
static void ld_profile_note_hlsl(
    const char* hlsl, u64 hashes[MAX_SHADER_BLOBS], u32* count, u64* unique)
{
    const size_t length = strlen(hlsl);
    const u64 hash = fnv1a(
        hlsl, (u32)length, 1469598103934665603ull);
    for (u32 i = 0; i < *count; i++)
        if (hashes[i] == hash)
            return;
    if (*count < MAX_SHADER_BLOBS)
        hashes[(*count)++] = hash;
    (*unique)++;
}

static int ld_profile_note_hash(
    u64 hash, u64 hashes[LD_VARIANT_SET_CAPACITY], u32* count)
{
    if (!hash)
        hash = 1;
    u32 slot = (u32)hash & (LD_VARIANT_SET_CAPACITY - 1u);
    for (u32 probe = 0; probe < LD_VARIANT_SET_CAPACITY; ++probe) {
        if (hashes[slot] == hash)
            return 0;
        if (hashes[slot] == 0) {
            hashes[slot] = hash;
            (*count)++;
            return 1;
        }
        slot = (slot + 1u) & (LD_VARIANT_SET_CAPACITY - 1u);
    }
    g_ld_profile.ps_variant_tracking_overflow++;
    return 0;
}

static void ld_profile_note_fp_variants(
    const u8* fp_uc, u32 fp_size, u32 fp_ctrl_key, u32 cube_mask,
    const render_state_t* state)
{
    const u64 seed = 1469598103934665603ull;
    u64 raw_constant = fnv1a(fp_uc, fp_size, seed);
    u64 raw_exact = raw_constant;
    u64 canonical = rsx_fp_structural_hash(fp_uc, fp_size, seed);
    if (!canonical)
        return;

    const u32 alpha_enable = state->alpha_test_enable ? 1u : 0u;
    const u32 alpha_func = alpha_enable ? state->alpha_func : 0u;
#define LD_HASH_FP_SOURCE_FIELD(value) do { \
    const u32 _field = (value); \
    raw_exact = fnv1a(&_field, sizeof(_field), raw_exact); \
    raw_constant = fnv1a( \
        &_field, sizeof(_field), raw_constant); \
    canonical = fnv1a(&_field, sizeof(_field), canonical); \
} while (0)
    LD_HASH_FP_SOURCE_FIELD(fp_ctrl_key);
    LD_HASH_FP_SOURCE_FIELD(cube_mask);
    LD_HASH_FP_SOURCE_FIELD(alpha_enable);
    LD_HASH_FP_SOURCE_FIELD(alpha_func);
#undef LD_HASH_FP_SOURCE_FIELD

    float alpha_ref = 0.0f;
    if (alpha_enable && alpha_func != 0x0207u) {
        alpha_ref = rsx_fp_alpha_ref(
            state->alpha_ref_raw, state->alpha_ref_format);
        raw_exact = fnv1a(
            &alpha_ref, sizeof(alpha_ref), raw_exact);
    }

    const int new_raw_constant = ld_profile_note_hash(
        raw_constant, g_ld_profile.ps_raw_constant_hashes,
        &g_ld_profile.n_ps_raw_constant_hashes);
    const int new_raw_exact = ld_profile_note_hash(
        raw_exact, g_ld_profile.ps_raw_exact_hashes,
        &g_ld_profile.n_ps_raw_exact_hashes);
    if (new_raw_constant || new_raw_exact) {
        u64 literal = rsx_fp_literal_source_hash(
            fp_uc, fp_size, seed);
        literal = fnv1a(
            &fp_ctrl_key, sizeof(fp_ctrl_key), literal);
        literal = fnv1a(
            &cube_mask, sizeof(cube_mask), literal);
        literal = fnv1a(
            &alpha_enable, sizeof(alpha_enable), literal);
        literal = fnv1a(
            &alpha_func, sizeof(alpha_func), literal);
        if (new_raw_constant)
            ld_profile_note_hash(
                literal,
                g_ld_profile.ps_constant_specialized_hashes,
                &g_ld_profile.n_ps_constant_specialized_hashes);
        if (new_raw_exact) {
            u64 exact_source = literal;
            if (alpha_enable && alpha_func != 0x0207u) {
                char alpha_literal[64];
                const int length = snprintf(
                    alpha_literal, sizeof(alpha_literal), "%.9g",
                    (double)alpha_ref);
                if (length > 0 &&
                    (u32)length < sizeof(alpha_literal))
                    exact_source = fnv1a(
                        alpha_literal, (u32)length, exact_source);
            }
            ld_profile_note_hash(
                exact_source, g_ld_profile.ps_exact_source_hashes,
                &g_ld_profile.n_ps_exact_source_hashes);
        }
    }
    ld_profile_note_hash(
        canonical, g_ld_profile.ps_canonical_hashes,
        &g_ld_profile.n_ps_canonical_hashes);
}
#endif

static u32 vp_txl_unit_mask(const u8* ucode, u32 instrs)
{
    u32 mask = 0;
    for (u32 i = 0; i < instrs; i++) {
        const u8* p = ucode + i * 16;
        const u32 d1 = (u32)p[4] | ((u32)p[5] << 8) |
                       ((u32)p[6] << 16) | ((u32)p[7] << 24);
        if (((d1 >> 22) & 0x1Fu) != 0x19u) continue;
        const u32 d2 = (u32)p[8] | ((u32)p[9] << 8) |
                       ((u32)p[10] << 16) | ((u32)p[11] << 24);
        mask |= 1u << ((d2 >> 8) & 3u);
    }
    return mask;
}

/* LD_PSO_TIME=1: per new PSO, ms spent compiling HLSL (cache misses) and creating the PSO. */
extern unsigned long long ps3_qpc_us(void);
/* Per thread: build_pso also runs on the pipeline workers (NOTES fix 62). */
static __declspec(thread) unsigned long long g_ld_pso_t_vs, g_ld_pso_t_ps, g_ld_pso_t_create, g_ld_pso_t_disk;
static __declspec(thread) int g_ld_on_pso_worker;   /* this thread is a pipeline worker */

/* Perf log (LD_PRESENT_LOG=<file>): the present lines (see Present below) and "# <us> <what>"
 * lines from ps3_perf_note() anywhere -- shader compiles, slow file reads, the title's own
 * per-step lines and marks -- in one file on one clock. Written from LD_PRESENT_LOG_FROM seconds
 * after the first line (default 180) for LD_PRESENT_LOG_SECS seconds (default 60, 0 = until
 * exit), flushed every second so a run that is closed or crashes keeps its log. */
static SRWLOCK g_ld_plog_lock = SRWLOCK_INIT;
static FILE* g_ld_plog;
static volatile int g_ld_plog_on = -1;
static unsigned long long g_ld_plog_from, g_ld_plog_end, g_ld_plog_flushed;
/* The log file, locked (ld_plog_end unlocks), or NULL outside the logged window. */
static FILE* ld_plog_begin(unsigned long long t)
{
    if (g_ld_plog_on == 0) return NULL;
    AcquireSRWLockExclusive(&g_ld_plog_lock);
    if (g_ld_plog_on < 0) {
        const char* e = getenv("LD_PRESENT_LOG");
        const char* fr = getenv("LD_PRESENT_LOG_FROM");
        const char* s = getenv("LD_PRESENT_LOG_SECS");
        const double secs = s ? atof(s) : 60.0;
        g_ld_plog = e ? fopen(e, "w") : NULL;
        g_ld_plog_from = t + (unsigned long long)((fr ? atof(fr) : 180.0) * 1e6);
        g_ld_plog_end = secs > 0.0 ? g_ld_plog_from + (unsigned long long)(secs * 1e6) : ~0ull;
        g_ld_plog_on = g_ld_plog ? 1 : 0;
    }
    if (g_ld_plog_on == 1 && t >= g_ld_plog_end) { fclose(g_ld_plog); g_ld_plog = NULL; g_ld_plog_on = 0; }
    if (g_ld_plog_on == 1 && t >= g_ld_plog_from) return g_ld_plog;
    ReleaseSRWLockExclusive(&g_ld_plog_lock);
    return NULL;
}
static void ld_plog_end(unsigned long long t)
{
    if (t - g_ld_plog_flushed >= 1000000ull) { fflush(g_ld_plog); g_ld_plog_flushed = t; }
    ReleaseSRWLockExclusive(&g_ld_plog_lock);
}
/* Once a second (perf_thread_cpu): the log written through to the disk, not only to Windows' file cache, so a
 * run that ends in a hard power cut keeps all but its last second (Demon's Souls NOTES fix 203). */
static void ld_plog_sync(void)
{
    HANDLE h = NULL;
    AcquireSRWLockExclusive(&g_ld_plog_lock);
    if (g_ld_plog_on == 1 && g_ld_plog) { fflush(g_ld_plog); h = (HANDLE)_get_osfhandle(_fileno(g_ld_plog)); }
    ReleaseSRWLockExclusive(&g_ld_plog_lock);
    if (h && h != INVALID_HANDLE_VALUE) FlushFileBuffers(h);
}
/* Under Wine / Proton QueryThreadCycleTime and QueryProcessCycleTime are stubs that report 0, so a
 * Linux log had every thread at 0% and no render / step CPU (Demon's Souls NOTES fix 79). There the
 * CPU times come from GetThreadTimes / GetProcessTimes (100 ns units at scheduler-tick resolution:
 * right over the 1 s "thr" lines, coarse for one frame), in the same TSC-tick units. The log says
 * which clock it has ("info cpu_clock ..."). */
static int perf_cpu_from_times(void)
{
    static volatile int v = -1;
    if (v < 0) {   /* LD_PERF_CPU_TIMES=1 (TEST): the Wine path on Windows, to compare */
        ULONG64 c = 0; const char* e = getenv("LD_PERF_CPU_TIMES");
        v = ((e && e[0] == '1') || !QueryProcessCycleTime(GetCurrentProcess(), &c) || c == 0) ? 1 : 0;
    }
    return v;
}
static ULONG64 perf_ft_100ns(FILETIME k, FILETIME u)
{
    return (((ULONG64)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONG64)u.dwHighDateTime << 32) | u.dwLowDateTime);
}
static ULONG64 perf_thread_cycles(HANDLE h, double tsc_per_us)
{
    if (!perf_cpu_from_times()) { ULONG64 c = 0; QueryThreadCycleTime(h, &c); return c; }
    FILETIME a, b, k, u;
    return GetThreadTimes(h, &a, &b, &k, &u) ? (ULONG64)((double)perf_ft_100ns(k, u) / 10.0 * tsc_per_us) : 0;
}
static ULONG64 perf_process_cycles(double tsc_per_us)
{
    if (!perf_cpu_from_times()) { ULONG64 c = 0; QueryProcessCycleTime(GetCurrentProcess(), &c); return c; }
    FILETIME a, b, k, u;
    return GetProcessTimes(GetCurrentProcess(), &a, &b, &k, &u) ? (ULONG64)((double)perf_ft_100ns(k, u) / 10.0 * tsc_per_us) : 0;
}
/* CPU time the calling thread has used, in microseconds, for the perf log: a late frame whose
 * thread was busy the whole time was computing, one whose thread was mostly idle was waiting.
 * QueryThreadCycleTime counts TSC ticks; the TSC rate is measured once (a 20 ms sleep). */
unsigned ps3_ld_frame_index(void) { return g_ld_frames; }
/* Where the last present put the guest picture in the back buffer (letterbox, fix 74), for the menu pointer
 * (Demon's Souls pointing): back buffer ow x oh, picture at dx,dy size dw x dh. One 64-bit word per pair so a
 * reader on the pad thread never sees half an update. */
static volatile LONG64 s_pres_out, s_pres_pos, s_pres_size;
static void ld_pres_note(u32 ow, u32 oh, u32 dx, u32 dy, u32 dw, u32 dh)
{
    InterlockedExchange64(&s_pres_out, (LONG64)(((u64)ow << 32) | oh));
    InterlockedExchange64(&s_pres_pos, (LONG64)(((u64)dx << 32) | dy));
    InterlockedExchange64(&s_pres_size, (LONG64)(((u64)dw << 32) | dh));
}
/* Client pixel (cx, cy) of a client area cw x ch -> menu layout units (1280 x 720, what menu.drb and the dialog
 * matrices use, whatever the internal resolution). The swap chain may lag the client size (it follows after a few
 * stable presents) or stay fixed (LD_SWAP_RESIZE=0, DXGI stretches it): scale client -> back buffer first.
 * 0 = no present yet, or the point is in a black bar / outside the window. */
int ps3_host_client_to_guest(int cx, int cy, int cw, int ch, float* gx, float* gy)
{
    const u64 o = (u64)s_pres_out, p = (u64)s_pres_pos, s = (u64)s_pres_size;
    const u32 ow = (u32)(o >> 32), oh = (u32)o, dx = (u32)(p >> 32), dy = (u32)p, dw = (u32)(s >> 32), dh = (u32)s;
    if (!ow || !oh || !dw || !dh || cw <= 0 || ch <= 0) return 0;
    const double bx = (cx + 0.5) * ow / cw, by = (cy + 0.5) * oh / ch;
    const double x = (bx - dx) * 1280.0 / dw, y = (by - dy) * 720.0 / dh;
    *gx = (float)x; *gy = (float)y;
    return x >= 0 && y >= 0 && x < 1280.0 && y < 720.0;
}   /* menu pointing logs (Demon's Souls port debug) */
unsigned long long ps3_thread_cpu_us(void)
{
    /* No cycle counter (Wine): thread times come in 10 ms ticks, noise over one frame, and each read is a
     * wineserver round trip taken under the log lock. Not measured there; the report says so. */
    if (perf_cpu_from_times()) return 0;
    static volatile double tsc_per_us;
    if (tsc_per_us == 0.0) {
        const unsigned long long q0 = ps3_qpc_us(), c0 = __rdtsc();
        Sleep(20);
        const unsigned long long q1 = ps3_qpc_us(), c1 = __rdtsc();
        tsc_per_us = (double)(c1 - c0) / (double)(q1 > q0 ? q1 - q0 : 1);
    }
    ULONG64 cyc = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cyc);
    return (unsigned long long)((double)cyc / tsc_per_us);
}
void ps3_perf_note(const char* fmt, ...)
{
    if (g_ld_plog_on == 0) return;
    const unsigned long long t = ps3_qpc_us();
    FILE* f = ld_plog_begin(t);
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "# %llu ", t);
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
    ld_plog_end(t);
}

/* Late-step stack samples for the perf log (DES_PERF_STACKS=1): the title calls
 * ps3_perf_step_begin() at the top of every frame step on its main thread. A sampler thread
 * watches the step's age; once a step runs DES_PERF_STACK_MS (default 28) ms it suspends the
 * main thread -- and each watched thread: guest threads named in DES_PERF_STACK_THREADS
 * (comma-separated, e.g. "HighGraphics"), and "rsx", this renderer's thread -- every 4 ms (at
 * most 8 times a step), walks its stack with the x64 unwind tables and logs
 * "# <us> stack <thread> <step age ms> <frames from other modules> <exe RVA> ..." (only frames
 * in the exe; symbolise with llvm-symbolizer against the PDB). Nothing is written while a thread
 * is suspended (it may hold the CRT or log lock). */
static volatile LONG64 g_perf_step_t0;
static struct { HANDLE h; char tag[32]; } g_perf_thr[6];
static volatile LONG g_perf_n_thr = 1;   /* slot 0 is the main thread's (ps3_perf_step_begin) */
static int g_perf_stacks = -1;
static volatile int g_perf_started;   /* main registered: later threads append */
static int perf_stacks_on(void)
{
    if (g_perf_stacks < 0) { const char* e = getenv("DES_PERF_STACKS"); g_perf_stacks = (e && *e == '1') ? 1 : 0; }
    return g_perf_stacks;
}
static void perf_add_thread(const char* tag)
{
    const LONG i = InterlockedIncrement(&g_perf_n_thr) - 1;
    if (i >= (LONG)(sizeof g_perf_thr / sizeof g_perf_thr[0])) { InterlockedDecrement(&g_perf_n_thr); return; }
    HANDLE h = NULL;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    int k = 0;
    for (; tag[k] && k < 31; k++) g_perf_thr[i].tag[k] = tag[k] == ' ' ? '_' : tag[k];
    g_perf_thr[i].tag[k] = 0;
    g_perf_thr[i].h = h;   /* last: the sampler skips a slot whose handle is not set yet */
}
/* A guest thread starting (sys_ppu_thread.c): watch it if DES_PERF_STACK_THREADS names it. */
void ps3_perf_watch_thread(const char* name)
{
    if (!perf_stacks_on() || !name) return;
    const char* list = getenv("DES_PERF_STACK_THREADS");
    const size_t n = strlen(name);
    for (const char* p = list; p && *p; ) {
        const char* c = strchr(p, ',');
        const size_t len = c ? (size_t)(c - p) : strlen(p);
        /* A space in the name matches '_' in the list, as the log writes it ("spu__synth2_Group:0"). */
        size_t k = 0;
        if (len == n)
            for (; k < n; k++) if (!(p[k] == name[k] || (name[k] == ' ' && p[k] == '_'))) break;
        if (len == n && k == n) { perf_add_thread(name); return; }
        p = c ? c + 1 : NULL;
    }
}
/* The sampled thread's stack range, from its TEB (NT_TIB StackBase / StackLimit). */
static int perf_stack_range(HANDLE h, ULONG64* lo, ULONG64* hi)
{
    typedef LONG (WINAPI *nqit_fn)(HANDLE, int, PVOID, ULONG, PULONG);
    static nqit_fn nqit;
    if (!nqit) nqit = (nqit_fn)(void*)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    struct { LONG exit_status; PVOID teb; ULONG_PTR pid, tid, affinity; LONG prio, base_prio; } tbi;
    if (!nqit || nqit(h, 0 /* ThreadBasicInformation */, &tbi, sizeof tbi, NULL) < 0 || !tbi.teb) return 0;
    const NT_TIB* tib = (const NT_TIB*)tbi.teb;
    *hi = (ULONG64)tib->StackBase; *lo = (ULONG64)tib->StackLimit;
    return *hi > *lo;
}
/* Walking a suspended thread's stack can meet frames without unwind data (lifted SPU code, a
 * thread on its way out) and wander off: a read through a garbage stack pointer crashed the game
 * inside ntdll (Demon's Souls NOTES fix 75). And the unwinder's own lookups take ntdll locks the
 * suspended thread may hold. So: suspend, copy the top of its stack, resume, then unwind the copy
 * -- the stack pointer has to stay inside the copy, and any fault just ends the sample. */
static int perf_sample(HANDLE h, ULONG64 base, ULONG64* pcs, int max, int* other)
{
    enum { COPY = 64 * 1024 };
    static ULONG64 buf[COPY / 8];   /* one sampler thread */
    int n = 0; *other = 0;
    CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
    ULONG64 lo = 0, hi = 0, rsp0 = 0, len = 0;
    if (SuspendThread(h) == (DWORD)-1) return 0;
    int ok = 0;
    if (GetThreadContext(h, &c)) {
        __try {
            if (perf_stack_range(h, &lo, &hi) && c.Rsp >= lo && c.Rsp < hi) {
                rsp0 = c.Rsp;
                len = hi - rsp0 < COPY ? hi - rsp0 : COPY;
                memcpy(buf, (const void*)rsp0, (size_t)len);
                ok = 1;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = 0;
        }
    }
    ResumeThread(h);
    if (!ok) return 0;
    const ULONG64 b0 = (ULONG64)buf, b1 = b0 + len;
    c.Rsp = b0;
    if (c.Rbp >= rsp0 && c.Rbp < rsp0 + len) c.Rbp = b0 + (c.Rbp - rsp0);
    __try {
        for (int depth = 0; depth < 64 && c.Rip && n < max; depth++) {
            if (c.Rsp < b0 || c.Rsp + 8 > b1) break;
            ULONG64 img = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &img, NULL);
            if (img == base) pcs[n++] = c.Rip - base;
            else if (n == 0) (*other)++;
            if (!fn) { c.Rip = *(ULONG64*)c.Rsp; c.Rsp += 8; continue; }   /* leaf */
            PVOID hd; ULONG64 est;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, fn, &c, &hd, &est, NULL);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        /* keep the frames found so far */
    }
    return n;
}
static DWORD WINAPI perf_stack_sampler(LPVOID unused)
{
    (void)unused;
    const char* e = getenv("DES_PERF_STACK_MS");
    const unsigned long long after = (unsigned long long)((e ? atof(e) : 28.0) * 1000.0);
    const ULONG64 base = (ULONG64)GetModuleHandleW(NULL);
    LONG64 sampled_step = 0; int n_this_step = 0; unsigned long long next_at = 0;
    /* DES_PERF_STACK_EVERY=<ms>: also sample the watched threads other than main (rsx, named guest
     * threads) every <ms>, late step or not -- a profile of where the renderer spends its frames. */
    const char* ev = getenv("DES_PERF_STACK_EVERY");
    const unsigned long long every = ev ? (unsigned long long)(atof(ev) * 1000.0) : 0;
    unsigned long long next_every = 0;
    for (;;) {
        Sleep(1);
        const LONG64 t0 = g_perf_step_t0;
        if (!t0) continue;
        const unsigned long long now = ps3_qpc_us();
        if (every && now >= next_every) {
            next_every = now + every;
            const LONG nt = g_perf_n_thr;
            for (LONG i = 1; i < nt; i++) {
                if (!g_perf_thr[i].h) continue;
                ULONG64 pcs[48]; int other;
                const int n = perf_sample(g_perf_thr[i].h, base, pcs, 48, &other);
                if (!n) continue;
                char line[48 * 12 + 96];
                int at = snprintf(line, sizeof line, "stack %s -1 %d", g_perf_thr[i].tag, other);
                for (int k = 0; k < n && at < (int)sizeof line - 12; k++) at += snprintf(line + at, sizeof line - at, " %llX", pcs[k]);
                ps3_perf_note("%s", line);
            }
        }
        if (t0 != sampled_step) { sampled_step = t0; n_this_step = 0; next_at = (unsigned long long)t0 + after; }
        if (now < next_at || n_this_step >= 8) continue;
        const LONG nt = g_perf_n_thr;
        for (LONG i = 0; i < nt; i++) {
            if (!g_perf_thr[i].h) continue;
            ULONG64 pcs[48]; int other;
            const int n = perf_sample(g_perf_thr[i].h, base, pcs, 48, &other);
            if (i == 0 && g_perf_step_t0 != t0) break;   /* the step ended meanwhile */
            if (!n) continue;
            char line[48 * 12 + 96];
            int at = snprintf(line, sizeof line, "stack %s %.1f %d", g_perf_thr[i].tag,
                              (now - (unsigned long long)t0) / 1000.0, other);
            for (int k = 0; k < n && at < (int)sizeof line - 12; k++) at += snprintf(line + at, sizeof line - at, " %llX", pcs[k]);
            ps3_perf_note("%s", line);
        }
        if (g_perf_step_t0 != t0) { n_this_step = 8; continue; }
        n_this_step++; next_at = now + 4000;
    }
}
/* Per-thread CPU for the perf log (Demon's Souls NOTES fix 58): once a second
 * "# <us> thr <process %> <name>=<%> ..." -- the busiest host threads by name (ps3_thread_name:
 * "ppu HighGraphics", "spu ...", the renderer), % of one core over that second, from
 * QueryThreadCycleTime. A stretch of late frames then says which thread was saturated and which
 * sat waiting. Threads that started and ended within the second are not seen. DES_PERF_THREADS=0
 * = off. */
static DWORD WINAPI perf_thread_cpu(LPVOID unused)
{
    (void)unused;
    typedef HRESULT (WINAPI *get_desc_fn)(HANDLE, PWSTR*);
    const get_desc_fn get_desc = (get_desc_fn)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
    enum { MAXT = 512 };
    static struct { DWORD tid; ULONG64 cyc; char name[40]; int seen; } tab[MAXT];
    int nt = 0;
    const DWORD pid = GetCurrentProcessId();
    const unsigned long long c0 = __rdtsc(), q0 = ps3_qpc_us();
    Sleep(50);
    const double tsc_per_us = (double)(__rdtsc() - c0) / (double)(ps3_qpc_us() - q0);
    unsigned long long last = ps3_qpc_us();
    { typedef const char* (__cdecl *wine_ver_fn)(void);   /* the host: Windows, or Wine / Proton on Linux */
      const wine_ver_fn wv = (wine_ver_fn)(void*)GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version");
      ps3_perf_note("info host %s %s", wv ? "wine" : "windows", wv ? wv() : "-"); }
    ps3_perf_note("info cpu_clock %s", perf_cpu_from_times()
        ? "thread_times (no cycle counter, e.g. Wine/Proton: per-frame CPU is coarse)" : "cycles");
    ULONG64 proc_last = perf_process_cycles(tsc_per_us);
    { extern void sys_timer_usleep_stats(unsigned long long*, unsigned long long*, unsigned long long*,
                                         unsigned long long*);
      unsigned long long z0, z1, z2, z3; sys_timer_usleep_stats(&z0, &z1, &z2, &z3); }   /* start-up's sleeps */
    for (;;) {
        Sleep(1000);
        const unsigned long long now = ps3_qpc_us();
        const double span = (double)(now - last) * tsc_per_us / 100.0;   /* cycles per 1% of a core */
        last = now;
        struct { char name[40]; double pct; } agg[64]; int na = 0;
        for (int i = 0; i < nt; i++) tab[i].seen = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        THREADENTRY32 te; te.dwSize = sizeof te;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            const ULONG64 cyc = perf_thread_cycles(h, tsc_per_us);
            int k = 0;
            while (k < nt && tab[k].tid != te.th32ThreadID) k++;
            if (k == nt && nt < MAXT) {
                tab[nt].tid = te.th32ThreadID; tab[nt].cyc = cyc; tab[nt].name[0] = 0;
                PWSTR w = NULL;
                if (get_desc && SUCCEEDED(get_desc(h, &w)) && w) {
                    int j = 0;
                    for (; w[j] && j < 39; j++) tab[nt].name[j] = (w[j] == L' ' || w[j] > 126) ? '_' : (char)w[j];
                    tab[nt].name[j] = 0; LocalFree(w); }
                if (!tab[nt].name[0]) snprintf(tab[nt].name, sizeof tab[nt].name, "tid%lu", (unsigned long)te.th32ThreadID);
                tab[nt].seen = 1; nt++; CloseHandle(h); continue;   /* new: counted from the next second */
            }
            CloseHandle(h);
            if (k == nt) continue;
            tab[k].seen = 1;
            if (cyc < tab[k].cyc) continue;   /* a failed read (0, e.g. the thread just ended): skip, no wrap */
            const double pct = (double)(cyc - tab[k].cyc) / span;
            tab[k].cyc = cyc;
            int a = 0;
            while (a < na && strcmp(agg[a].name, tab[k].name)) a++;
            if (a == na && na < 64) { memcpy(agg[na].name, tab[k].name, 40); agg[na].pct = 0; na++; }
            if (a < na) agg[a].pct += pct;
        }
        CloseHandle(snap);
        /* threads gone since the last snapshot: drop them */
        for (int i = 0; i < nt; ) { if (!tab[i].seen) { tab[i] = tab[--nt]; } else i++; }   /* also 0-CPU ones */
        const ULONG64 proc = perf_process_cycles(tsc_per_us);
        const double proc_pct = (double)(proc - proc_last) / span; proc_last = proc;
        char line[1024]; int len = snprintf(line, sizeof line, "thr %.0f", proc_pct);
        for (int shown = 0; shown < 10; shown++) {
            int best = -1;
            for (int a = 0; a < na; a++) if (agg[a].pct >= 2.0 && (best < 0 || agg[a].pct > agg[best].pct)) best = a;
            if (best < 0) break;
            len += snprintf(line + len, sizeof line - len, " %s=%.0f", agg[best].name, agg[best].pct);
            agg[best].pct = -1.0;
            if (len >= (int)sizeof line - 64) break;
        }
        ps3_perf_note("%s", line);
        { extern void sys_timer_usleep_stats(unsigned long long*, unsigned long long*, unsigned long long*,
                                             unsigned long long*);
          unsigned long long n, req, over, late;   /* "slp <sleeps> <us asked> <us late> <1 ms+ late>" (fix 79) */
          sys_timer_usleep_stats(&n, &req, &over, &late);
          if (n) ps3_perf_note("slp %llu %llu %llu %llu", n, req, over, late); }
        ld_plog_sync();
    }
    return 0;
}

void ps3_perf_step_begin(void)
{
    static int started, thr_started;
    if (!thr_started) {
        thr_started = 1;
        const char* e = getenv("DES_PERF_THREADS");
        if (!(e && *e == '0')) { HANDLE t = CreateThread(NULL, 0, perf_thread_cpu, NULL, 0, NULL); if (t) CloseHandle(t); }
    }
    if (!perf_stacks_on()) return;
    if (!started) {
        started = 1;
        /* The main thread goes in slot 0, kept free for it (no shuffle racing a thread that
         * registers at the same moment). */
        { HANDLE h = NULL;
          DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                          THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
          memcpy(g_perf_thr[0].tag, "main", 5);
          g_perf_thr[0].h = h; }
        g_perf_started = 1;
        HANDLE t = CreateThread(NULL, 0, perf_stack_sampler, NULL, 0, NULL);
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(t); }
        ps3_perf_note("info exe_base %llX", (unsigned long long)(ULONG64)GetModuleHandleW(NULL));
    }
    g_perf_step_t0 = (LONG64)ps3_qpc_us();
}
static ID3D12PipelineState* build_pso(
    const char* vs_hlsl, const char* ps_hlsl, const render_state_t* rs,
    const rsx_vertex_layout_plan* masked_layout, int packed_offsets)
{
    ID3DBlob *vs = NULL, *ps = NULL, *err = NULL;
    static u32 compile_fail_logs = 0;
    static u32 create_fail_logs = 0;
    const u32 vs_length = (u32)strlen(vs_hlsl);
    const u32 ps_length = (u32)strlen(ps_hlsl);
    const u64 vs_hash = fnv1a(
        vs_hlsl, vs_length, 1469598103934665603ull);
    const u64 ps_hash = fnv1a(
        ps_hlsl, ps_length, 1469598103934665603ull);
#if defined(YZ_PERF_PROFILE)
    ld_profile_note_hlsl(
        vs_hlsl, g_ld_profile.vs_hashes, &g_ld_profile.n_vs_hashes,
        &g_ld_profile.total.vs_unique);
    ld_profile_note_hlsl(
        ps_hlsl, g_ld_profile.ps_hashes, &g_ld_profile.n_ps_hashes,
        &g_ld_profile.total.ps_unique);
    g_ld_profile.total.vs_blob_lookups++;
    const LONGLONG vs_lookup_begin = ld_profile_qpc();
#endif
    int vs_post_boundary_hit = 0;
    int vs_hash_seen = 0;
    vs = shader_blob_cache_find(
        &g.vs_blobs, vs_hlsl, vs_length, vs_hash,
        &vs_post_boundary_hit, &vs_hash_seen);
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.vs_blob_lookup_qpc +=
        (u64)(ld_profile_qpc() - vs_lookup_begin);
#endif
    HRESULT vs_hr = S_OK;
    if (vs) {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.vs_blob_hits++;
        if (vs_post_boundary_hit)
            g_ld_profile.total.vs_post_boundary_repeats++;
#endif
    } else {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.vs_blob_misses++;
#endif
        { const unsigned long long td = ps3_qpc_us();
        vs = shader_disk_cache_load('V', vs_hlsl, vs_length, vs_hash);
        g_ld_pso_t_disk += ps3_qpc_us() - td; }
        if (vs) {
            shader_blob_cache_insert_accounted(
                &g.vs_blobs, vs_hlsl, vs_length, vs_hash, vs,
                'V', vs_hash_seen);
        } else {
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.vs_compile_calls++;
            const LONGLONG compile_begin = ld_profile_qpc();
#endif
            const int vs_claim = ld_compile_claim('V', vs_hash, vs_length);   /* fix 62 dedupe */
            if (!vs_claim)
                vs = shader_blob_cache_find(&g.vs_blobs, vs_hlsl, vs_length, vs_hash, NULL, NULL);
            int vs_compiled = 0;
            if (!vs) {
            const unsigned long long t0 = ps3_qpc_us();
            vs_hr = D3DCompile(
                vs_hlsl, vs_length, "xvs", NULL, NULL, "main",
                "vs_5_0", 0, 0, &vs, &err);
            g_ld_pso_t_vs += ps3_qpc_us() - t0;
            vs_compiled = 1; }
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.vs_compile_qpc +=
                (u64)(ld_profile_qpc() - compile_begin);
#endif
            if (vs_compiled && SUCCEEDED(vs_hr)) {
                shader_disk_cache_store(
                    'V', vs_hlsl, vs_length, vs_hash, vs);
                shader_blob_cache_insert_accounted(
                    &g.vs_blobs, vs_hlsl, vs_length, vs_hash, vs,
                    'V', vs_hash_seen);
            }
            if (vs_claim == 1)
                ld_compile_release('V', vs_hash, vs_length);
        }
    }
    if (FAILED(vs_hr)) {
        if (PS3_LOG_FIRST(compile_fail_logs, 32)) {
            const char* msg = err ? (const char*)err->lpVtbl->GetBufferPointer(err)
                                  : "no compiler diagnostic";
            fprintf(stderr, "[pso-fail] vertex compile: %.768s\n", msg);
        }
        if (err) err->lpVtbl->Release(err); return NULL;
    }
    if (err) {
        err->lpVtbl->Release(err);
        err = NULL;
    }
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.ps_blob_lookups++;
    const LONGLONG ps_lookup_begin = ld_profile_qpc();
#endif
    int ps_post_boundary_hit = 0;
    int ps_hash_seen = 0;
    ps = shader_blob_cache_find(
        &g.ps_blobs, ps_hlsl, ps_length, ps_hash,
        &ps_post_boundary_hit, &ps_hash_seen);
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.ps_blob_lookup_qpc +=
        (u64)(ld_profile_qpc() - ps_lookup_begin);
#endif
    HRESULT ps_hr = S_OK;
    if (ps) {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.ps_blob_hits++;
        if (ps_post_boundary_hit)
            g_ld_profile.total.ps_post_boundary_repeats++;
#endif
    } else {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.ps_blob_misses++;
#endif
        { const unsigned long long td = ps3_qpc_us();
        ps = shader_disk_cache_load('P', ps_hlsl, ps_length, ps_hash);
        g_ld_pso_t_disk += ps3_qpc_us() - td; }
        if (ps) {
            shader_blob_cache_insert_accounted(
                &g.ps_blobs, ps_hlsl, ps_length, ps_hash, ps,
                'P', ps_hash_seen);
        } else {
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.ps_compile_calls++;
            const LONGLONG compile_begin = ld_profile_qpc();
#endif
            const int ps_claim = ld_compile_claim('P', ps_hash, ps_length);   /* fix 62 dedupe */
            if (!ps_claim)
                ps = shader_blob_cache_find(&g.ps_blobs, ps_hlsl, ps_length, ps_hash, NULL, NULL);
            int ps_compiled = 0;
            if (!ps) {
            const unsigned long long t0 = ps3_qpc_us();
            ps_hr = D3DCompile(
                ps_hlsl, ps_length, "xps", NULL, NULL, "main",
                "ps_5_0", 0, 0, &ps, &err);
            g_ld_pso_t_ps += ps3_qpc_us() - t0;
            ps_compiled = 1; }
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.ps_compile_qpc +=
                (u64)(ld_profile_qpc() - compile_begin);
#endif
            if (ps_compiled && SUCCEEDED(ps_hr)) {
                shader_disk_cache_store(
                    'P', ps_hlsl, ps_length, ps_hash, ps);
                shader_blob_cache_insert_accounted(
                    &g.ps_blobs, ps_hlsl, ps_length, ps_hash, ps,
                    'P', ps_hash_seen);
            }
            if (ps_claim == 1)
                ld_compile_release('P', ps_hash, ps_length);
        }
    }
    if (FAILED(ps_hr)) {
        if (PS3_LOG_FIRST(compile_fail_logs, 32)) {
            const char* msg = err ? (const char*)err->lpVtbl->GetBufferPointer(err)
                                  : "no compiler diagnostic";
            fprintf(stderr, "[pso-fail] pixel compile: %.768s\n", msg);
        }
        if (err) err->lpVtbl->Release(err);
        vs->lpVtbl->Release(vs); return NULL;
    }
    if (err) {
        err->lpVtbl->Release(err);
        err = NULL;
    }
    D3D12_INPUT_ELEMENT_DESC il[16];
    const u32 input_count =
        masked_layout ? masked_layout->count : RSX_DSP_NUM_VERTEX_ATTR;
    for (u32 slot = 0; slot < input_count; slot++) {
        const u32 attr =
            masked_layout ? masked_layout->attrs[slot] : slot;
        D3D12_INPUT_ELEMENT_DESC e = {
            "ATTR", attr, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,
            masked_layout && !packed_offsets ? attr * 16u : slot * 16u,
            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0
        };
        il[slot] = e;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = g.rootsig_x;
    pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
    pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
    pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
    pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
    pd.InputLayout.pInputElementDescs = input_count ? il : NULL;
    pd.InputLayout.NumElements = input_count;
    apply_render_state(&pd, rs);
    pd.SampleMask = 0xFFFFFFFFu;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = rs->rt_count ? rs->rt_count : 1;
    for (u32 r = 0; r < pd.NumRenderTargets; r++)
        pd.RTVFormats[r] = (DXGI_FORMAT)rs->rt_fmt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = NULL;
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.create_pso_calls++;
    const LONGLONG create_begin = ld_profile_qpc();
#endif
    const unsigned long long create_t0 = ps3_qpc_us();
    HRESULT hr = g.dev->lpVtbl->CreateGraphicsPipelineState(
        g.dev, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    g_ld_pso_t_create += ps3_qpc_us() - create_t0;
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.create_pso_qpc +=
        (u64)(ld_profile_qpc() - create_begin);
#endif
    if (FAILED(hr)) {
        const HRESULT removed = g.dev->lpVtbl->GetDeviceRemovedReason(g.dev);
        if (PS3_LOG_FIRST(create_fail_logs, 32))
            fprintf(stderr,
                    "[pso-fail] create hr=0x%08lX removed=0x%08lX "
                    "depth{test=%u write=%u func=%u} blend=%u "
                    "cull{enable=%u face=%u}\n",
                    (unsigned long)hr, (unsigned long)removed,
                    rs->depth_test, rs->depth_write, rs->depth_func,
                    rs->blend_enable, rs->cull_enable, rs->cull_face);
        if (removed != S_OK)
            { if (!g_ld_on_pso_worker) ld_dump_dred("CreateGraphicsPipelineState", hr); }
    }
    vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
    return SUCCEEDED(hr) ? pso : NULL;
}

/* ---------------------------------------------------------------------------
 * Pipelines built off the drain thread (Demon's Souls NOTES fix 62).
 *
 * The thread that drains the guest FIFO also runs the guest vblank clock and presents
 * (boot_main vblank_ticker). A new pipeline used to be built right there: D3DCompile (a
 * skinned-character vertex program takes ~300 ms in fxc), a disk-cache file read, the
 * driver's CreateGraphicsPipelineState (up to ~100 ms the first time). Every millisecond of
 * that held up the vblank handler and the frame's fences, so the game's main thread sat
 * waiting -- the "game step late (thread waiting)" hitches in new areas, and 0.3-1.3 s
 * freezes for new shaders.
 *
 * Now a miss still decompiles here (cheap, static buffers). If both shaders are already compiled
 * (in memory or the disk cache) the pipeline is built here as before -- identical frames. Only a
 * pipeline that needs fxc goes to LD_PSO_THREADS (default 2) workers, and its draws are skipped
 * until it is ready: the object shows a few frames late instead of freezing the game. Draws into a
 * display buffer and full-screen passes (no depth test, <= 6 vertices: post-process, tone map,
 * blits later passes read) never skip: they build or wait as before. Two pipelines needing the
 * same new shader share one compile. LD_PSO_ASYNC=0 = the old path everywhere.
 * Perf log: "psoa <vs ms> <ps ms> <create ms> <ms from request to ready> <draws skipped>" per
 * worker-built pipeline, "psow <ms> <built here>" when a must-draw waited >= 1 ms, "psof" per
 * frame for the builds still done here.
 * ------------------------------------------------------------------------*/
typedef struct ld_pso_job {
    struct ld_pso_job* next;          /* queue link */
    int state;                        /* 0 queued, 1 building, 2 done -- under g_ld_pq_lock */
    HANDLE done;                      /* manual reset, set at state 2 */
    u32 slot;                         /* g.psos[] index */
    char *vs, *ps;
    render_state_t rs;
    rsx_vertex_layout_plan layout;
    int has_layout, packed;
    int create_only;                  /* shaders were cached: only the driver build (fix 128) */
    ID3D12PipelineState* pso;
    unsigned long long t_vs, t_ps, t_create, t_submit, t_done;
    u32 skipped;
} ld_pso_job;

static CRITICAL_SECTION g_ld_pq_lock;
static CONDITION_VARIABLE g_ld_pq_cv;
static ld_pso_job *g_ld_pq_head, *g_ld_pq_tail;
static HANDLE g_ld_pq_thr[8];
static int g_ld_pq_nthr;
static volatile LONG g_ld_pq_quit;
static int g_ld_pso_async = -1;
/* fix 128: LD_PSO_ASYNC_CREATE (default on; 0 = fix 62 as it was) also sends a new pipeline whose shaders
 * are already compiled to the workers -- the driver's CreateGraphicsPipelineState, 20-50 ms each the
 * first time a pipeline is ever seen, up to ~12 in one frame on the walk into Boletaria 1-1. Its draws
 * skip like fix 62's (the object appears a frame or a few late). So that a build the driver has cached
 * (~1 ms) still shows at once, the drain thread waits for such builds up to LD_PSO_WAIT_US (default
 * 3000) per frame in total before it skips. */
static int g_ld_pso_async_create = -1;
static unsigned long long g_ld_pso_wait_budget_us = 3000, g_ld_pso_wait_left_us = 3000;
static u32 g_ld_pso_pending[1024];    /* g.psos[] slots with a job */
static u32 g_ld_n_pso_pending;
static u32 g_ld_frame_pso_n;                      /* pipelines built on this thread this frame */
static unsigned long long g_ld_frame_pso_us, g_ld_frame_pso_disk_us;
static unsigned long long g_ld_pso_async_n, g_ld_pso_async_skips;
static u32 g_ld_draw_nverts;   /* defined (tentatively) again below, next to its other users */

static void ld_pso_job_run(ld_pso_job* j)
{
    g_ld_pso_t_vs = g_ld_pso_t_ps = g_ld_pso_t_create = 0;
    j->pso = build_pso(j->vs, j->ps, &j->rs, j->has_layout ? &j->layout : NULL, j->packed);
    j->t_vs = g_ld_pso_t_vs; j->t_ps = g_ld_pso_t_ps; j->t_create = g_ld_pso_t_create;
    j->t_done = ps3_qpc_us();
}

static void ld_pso_job_finish(ld_pso_job* j)
{
    /* The event is set before the lock goes: once state 2 is visible the renderer may free j. */
    EnterCriticalSection(&g_ld_pq_lock);
    j->state = 2;
    SetEvent(j->done);
    LeaveCriticalSection(&g_ld_pq_lock);
}

static DWORD WINAPI ld_pso_worker(LPVOID unused)
{
    (void)unused;
    g_ld_on_pso_worker = 1;
    for (;;) {
        EnterCriticalSection(&g_ld_pq_lock);
        while (!g_ld_pq_head && !g_ld_pq_quit)
            SleepConditionVariableCS(&g_ld_pq_cv, &g_ld_pq_lock, INFINITE);
        if (g_ld_pq_quit) { LeaveCriticalSection(&g_ld_pq_lock); return 0; }
        ld_pso_job* j = g_ld_pq_head;
        g_ld_pq_head = j->next;
        if (!g_ld_pq_head) g_ld_pq_tail = NULL;
        j->next = NULL;
        j->state = 1;
        LeaveCriticalSection(&g_ld_pq_lock);
        ld_pso_job_run(j);
        ld_pso_job_finish(j);
    }
}

static int ld_pso_async_on(void)
{
    if (g_ld_pso_async >= 0) return g_ld_pso_async;
    const char* e = getenv("LD_PSO_ASYNC");
    g_ld_pso_async = !(e && *e == '0');
    if (!g_ld_pso_async) return 0;
    const char* t = getenv("LD_PSO_THREADS");
    { const char* c = getenv("LD_PSO_ASYNC_CREATE"); g_ld_pso_async_create = !(c && *c == '0'); }
    { const char* w = getenv("LD_PSO_WAIT_US");
      if (w) g_ld_pso_wait_budget_us = g_ld_pso_wait_left_us = strtoull(w, 0, 0); }
    int n = t ? atoi(t) : (g_ld_pso_async_create ? 4 : 2);   /* fix 128: 4 when driver builds go here too */
    if (n < 1) n = 1;
    if (n > 8) n = 8;
    InitializeCriticalSection(&g_ld_pq_lock);
    InitializeConditionVariable(&g_ld_pq_cv);
    shader_disk_cache_prepare();          /* its lazy init is not thread-safe: do it here */
    for (int i = 0; i < n; i++) {
        HANDLE h = CreateThread(NULL, 0, ld_pso_worker, NULL, 0, NULL);
        if (!h) break;
        SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadDescription(h, L"rsx_pso_worker");
        g_ld_pq_thr[g_ld_pq_nthr++] = h;
    }
    if (!g_ld_pq_nthr) { g_ld_pso_async = 0; DeleteCriticalSection(&g_ld_pq_lock); }
    fprintf(stderr, "[pso-async] %s: %d workers for new shader compiles\n",
            g_ld_pso_async ? "on" : "off (no threads)", g_ld_pq_nthr);
    return g_ld_pso_async;
}

/* Queue a build; the g.psos[] slot is the caller's. NULL = could not queue (build it now). */
static ld_pso_job* ld_pso_submit(u32 slot, const char* vs, const char* ps, const render_state_t* rs,
                                 const rsx_vertex_layout_plan* layout, int packed, int create_only)
{
    if (g_ld_n_pso_pending >= sizeof g_ld_pso_pending / sizeof g_ld_pso_pending[0]) return NULL;
    ld_pso_job* j = (ld_pso_job*)calloc(1, sizeof *j);
    if (!j) return NULL;
    j->vs = _strdup(vs); j->ps = _strdup(ps);
    j->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!j->vs || !j->ps || !j->done) {
        free(j->vs); free(j->ps); if (j->done) CloseHandle(j->done); free(j);
        return NULL;
    }
    j->slot = slot;
    j->rs = *rs;
    if (layout) { j->layout = *layout; j->has_layout = 1; }
    j->packed = packed;
    j->create_only = create_only;
    j->t_submit = ps3_qpc_us();
    g_ld_pso_pending[g_ld_n_pso_pending++] = slot;
    EnterCriticalSection(&g_ld_pq_lock);
    if (g_ld_pq_tail) g_ld_pq_tail->next = j; else g_ld_pq_head = j;
    g_ld_pq_tail = j;
    LeaveCriticalSection(&g_ld_pq_lock);
    WakeConditionVariable(&g_ld_pq_cv);
    g_ld_pso_async_n++;
    return j;
}

/* A finished job: its pipeline goes into the table (NULL = failed, cached like before). */
static void ld_pso_harvest(u32 slot)
{
    ld_pso_job* j = g.psos[slot].job;
    g.psos[slot].pso = j->pso;
    g.psos[slot].job = NULL;
    { static int on = -1; if (on < 0) on = getenv("LD_PSO_TIME") ? 1 : 0;
      if (on) fprintf(stderr, "[pso-time] frame %u pso %u: vs compile %.1f ms, ps compile %.1f ms, "
                      "create %.1f ms (async: ready after %.1f ms, %u draws skipped)\n",
                      g_ld_frames, slot, j->t_vs / 1000.0, j->t_ps / 1000.0, j->t_create / 1000.0,
                      (j->t_done - j->t_submit) / 1000.0, j->skipped); }
    if (j->t_vs + j->t_ps + j->t_create >= 1000 || j->skipped)
        ps3_perf_note("psoa %.1f %.1f %.1f %.1f %u", j->t_vs / 1000.0, j->t_ps / 1000.0,
                      j->t_create / 1000.0, (j->t_done - j->t_submit) / 1000.0, j->skipped);
    CloseHandle(j->done); free(j->vs); free(j->ps); free(j);
    for (u32 i = 0; i < g_ld_n_pso_pending; i++)
        if (g_ld_pso_pending[i] == slot) { g_ld_pso_pending[i] = g_ld_pso_pending[--g_ld_n_pso_pending]; break; }
}

static int ld_pso_job_done(const ld_pso_job* j)
{
    EnterCriticalSection(&g_ld_pq_lock);
    const int d = j->state == 2;
    LeaveCriticalSection(&g_ld_pq_lock);
    return d;
}

/* Once a frame: finished jobs whose pipeline was not asked for again still get logged / freed. */
static void ld_pso_sweep(void)
{
    for (u32 i = 0; i < g_ld_n_pso_pending; ) {
        const u32 slot = g_ld_pso_pending[i];
        if (ld_pso_job_done(g.psos[slot].job)) ld_pso_harvest(slot);   /* swaps the last one in */
        else i++;
    }
}

/* Does skipping this draw show? Display-buffer targets and full-screen passes. */
static int ld_pso_draw_critical(void)
{
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    for (u32 i = 0; i < 8; i++) {
        const display_buffer_t* d = &g.display_buffers[i];
        if (d->valid && d->location == sf.color_location[0] && d->offset == sf.color_offset[0])
            return 1;
    }
    if (g_ld_draw_nverts <= 6) {
        render_state_t rs;
        decode_render_state(&rs);
        if (!rs.depth_test) return 1;
    }
    /* fix 128: with driver-only builds skipping too, a skipped draw must be one the game draws again
     * next frame, so that it is late and not lost. Never skip: a draw into a colour target no draw
     * rendered into this frame or the last (a render-to-texture done once, at load or on an event, and
     * sampled later), a depth-only pass (a shadow map: receivers sample it, and its absence changes
     * their pipeline keys, so the whole lit scene would blink), or a draw inside an occlusion count. */
    if (g_ld_pso_async_create > 0) {
        if (g_occ_enabled && g_occ_on == 1) return 1;
        render_state_t rs;
        decode_render_state(&rs);
        if (!rs.color_mask && rs.depth_write) return 1;
        u32 tf = 0;
        for (u32 i = 0; i < MAX_SURFACES; i++)
            if (g.surfaces[i].tex && g.surfaces[i].location == sf.color_location[0] &&
                g.surfaces[i].offset == sf.color_offset[0]) { tf = g.surfaces[i].target_frame; break; }
        if (tf < g_ld_frames || !tf) return 1;   /* not drawn into this frame or the last */
    }
    return 0;
}

/* Would this pipeline run fxc? No when both shaders are in memory or in the disk cache: then it
 * is built right here as before (deterministic, ~1-2 ms), and only real compiles go to a worker. */
static int ld_pso_needs_compile(const char* vs, const char* ps)
{
    for (int k = 0; k < 2; k++) {
        const char* src = k ? ps : vs;
        const u32 len = (u32)strlen(src);
        const u64 h = fnv1a(src, len, 1469598103934665603ull);
        ID3DBlob* b = shader_blob_cache_find(k ? &g.ps_blobs : &g.vs_blobs, src, len, h, NULL, NULL);
        if (b) { b->lpVtbl->Release(b); continue; }
        char path[MAX_PATH];
        if (shader_disk_cache_path(path, k ? 'P' : 'V', h, len) &&
            GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) continue;
        return 1;
    }
    return 0;
}

/* The draw at slot's pipeline is being compiled. A draw whose loss would show (display buffer,
 * full-screen pass) gets it now -- built here if no worker has started it, else waited for, as
 * before fix 62. Any other draw is skipped until it is ready (the object appears a few frames late
 * instead of freezing the game). Returns the pipeline, or NULL = skip. */
static ID3D12PipelineState* ld_pso_wait(u32 slot)
{
    ld_pso_job* j = g.psos[slot].job;
    if (!ld_pso_draw_critical()) {
        /* fix 128: a driver-only build gets what is left of this frame's wait budget first. */
        if (j->create_only && g_ld_pso_wait_left_us && !ld_pso_job_done(j)) {
            const unsigned long long t0 = ps3_qpc_us();
            unsigned long long e = 0;
            do {
                SwitchToThread();   /* the workers run below normal priority */
                e = ps3_qpc_us() - t0;
            } while (e < g_ld_pso_wait_left_us && !ld_pso_job_done(j));
            g_ld_pso_wait_left_us = e < g_ld_pso_wait_left_us ? g_ld_pso_wait_left_us - e : 0;
        }
        if (ld_pso_job_done(j)) { ld_pso_harvest(slot); return g.psos[slot].pso; }
        j->skipped++;
        g_ld_pso_async_skips++;
        return NULL;
    }
    const unsigned long long t0 = ps3_qpc_us();
    int run_here = 0;
    EnterCriticalSection(&g_ld_pq_lock);
    if (j->state == 0) {   /* still queued: take it out, build it on this thread */
        ld_pso_job** pp = &g_ld_pq_head; ld_pso_job* prev = NULL;
        while (*pp && *pp != j) { prev = *pp; pp = &(*pp)->next; }
        if (*pp) {
            *pp = j->next;
            if (g_ld_pq_tail == j) g_ld_pq_tail = prev;
            j->next = NULL; j->state = 1; run_here = 1;
        }
    }
    LeaveCriticalSection(&g_ld_pq_lock);
    if (run_here) { ld_pso_job_run(j); ld_pso_job_finish(j); }
    else WaitForSingleObject(j->done, INFINITE);
    const unsigned long long waited = ps3_qpc_us() - t0;
    if (waited >= 1000) ps3_perf_note("psow %.1f %d", waited / 1000.0, run_here);
    ld_pso_harvest(slot);
    return g.psos[slot].pso;
}

/* Shutdown: stop the workers before the device goes (they call into it). */
static void ld_pso_async_shutdown(void)
{
    if (g_ld_pso_async <= 0) return;
    EnterCriticalSection(&g_ld_pq_lock);
    g_ld_pq_quit = 1;
    LeaveCriticalSection(&g_ld_pq_lock);
    WakeAllConditionVariable(&g_ld_pq_cv);
    if (g_ld_pq_nthr) WaitForMultipleObjects((DWORD)g_ld_pq_nthr, g_ld_pq_thr, TRUE, 5000);
    for (int i = 0; i < g_ld_pq_nthr; i++) CloseHandle(g_ld_pq_thr[i]);
    g_ld_pq_nthr = 0;
    while (g_ld_n_pso_pending) {
        const u32 slot = g_ld_pso_pending[0];
        ld_pso_job* j = g.psos[slot].job;
        if (j->state != 2) { j->pso = NULL; j->state = 2; }   /* never built */
        ld_pso_harvest(slot);
    }
    fprintf(stderr, "[pso-async] %llu pipelines built off-thread, %llu draws skipped while building\n",
            g_ld_pso_async_n, g_ld_pso_async_skips);
}

/* The vertex program's length, FNV hash, texture-fetch mask, branch-bit use and input mask depend
 * only on the vp[] words: recomputed only when the start slot changes or a program word was written
 * since (rsx_dispatch_vp_generation; every vp[] write bumps it). The byte-wise hash ran twice per draw
 * over the whole program -- ~4% of the renderer thread by the Boletaria scaffolding (NOTES fix 48).
 * fix 115: one memo for get_pso and ld_current_vertex_layout, which re-ran the input analysis
 * (rsx_vp_analyze_inputs) and the size walk on every draw; the branch-bit scan joins it. Same values
 * as before. Caller checked start < RSX_DSP_VP_INSTR. */
static struct { u32 valid, start, gen, instrs, txl, in_mask; int brb; u64 hash; } vpm;
static void ld_vpm_update(u32 start)
{
    extern u32 rsx_dispatch_vp_generation;
    const u32 gen = rsx_dispatch_vp_generation;
    if (vpm.valid && vpm.start == start && vpm.gen == gen) return;
    const u8* uc = (const u8*)(g.rsx.vp + start * 4);
    vpm.instrs = rsx_vp_program_size_instrs(uc, (RSX_DSP_VP_INSTR - start) * 16);
    vpm.hash = fnv1a(uc, vpm.instrs * 16, 1469598103934665603ull);
    vpm.txl = vp_txl_unit_mask(uc, vpm.instrs);
    vpm.brb = rsx_vp_uses_branch_bits(uc, vpm.instrs * 16);
    rsx_vp_input_analysis analysis = {0xFFFFu, 0};
    if (!vpm.instrs ||
        rsx_vp_analyze_inputs(uc, vpm.instrs * 16, &analysis) != (int)vpm.instrs ||
        !analysis.exact)
        analysis.input_mask = 0xFFFFu;
    vpm.in_mask = analysis.input_mask;
    vpm.start = start; vpm.gen = gen; vpm.valid = 1;
}

static int ld_current_vertex_layout(rsx_vertex_layout_plan* layout)
{
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (start >= RSX_DSP_VP_INSTR) {
        ld_layout_plan_get(0xFFFFu, layout);
        return 0;
    }
    ld_vpm_update(start);   /* fix 115 */
    ld_layout_plan_get(vpm.in_mask, layout);
    return vpm.instrs != 0;
}

/* LD_PSO_DBG=1: name the first bail-out of each kind in get_pso(). Every exit
 * there returns NULL silently and the caller only counts drop{pso=N}, so a
 * title whose draws ALL die in this function has no way to say which gate
 * rejected them. One line per distinct reason, so a stuck title prints a
 * handful of lines rather than one per draw. */
static void ld_pso_bail(int* said, const char* reason)
{
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("LD_PSO_DBG") ? 1 : 0;
    if (!dbg || *said) return;
    *said = 1;
    fprintf(stderr, "[pso-bail] %s\n", reason);
    fflush(stderr);
}
#define LD_PSO_BAIL(reason) \
    do { static int _said_ = 0; ld_pso_bail(&_said_, (reason)); } while (0)

static u32 g_ld_draw_nverts;   /* vertex count of the draw being set up (diagnostics) */
/* Fragment-program memo (Demon's Souls NOTES fix 55). get_pso decoded the bound program's size
 * (rsx_fp_program_size) and hashed it byte by byte (rsx_fp_structural_hash, FNV-1a) on every draw --
 * ~7% of the renderer thread. Both read only the instruction blocks (the inline constant slots,
 * which games patch per draw, are skipped). So per program address a copy of the program and its
 * constant-slot mask is kept: when every instruction block still matches the copy byte for byte,
 * the size and the structural hash (per seed) are what those functions would return.
 * LD_FP_MEMO=0 = off. */
#define LD_FPM_N 64u
#define LD_FPM_BYTES 4096u
typedef struct {
    u32 loc, off, size, valid;
    u64 seed[4], shash[4]; u32 next_seed;
    u8 cmask[LD_FPM_BYTES / 16 / 8];
    u8 code[LD_FPM_BYTES];
} ld_fpm_t;
static ld_fpm_t g_fpm[LD_FPM_N];
static ld_fpm_t* g_fpm_cur;   /* the entry ld_fpm_size matched or filled for this draw */

static unsigned long long g_memo_checks, g_memo_bad;
static int ld_memo_check(void)   /* LD_MEMO_CHECK=1 (debug): compute both ways, log differences */
{
    static int on = -1;
    if (on < 0) on = getenv("LD_MEMO_CHECK") ? 1 : 0;
    return on;
}
static void ld_memo_report(const char* what, unsigned long long a, unsigned long long b)
{
    g_memo_checks++;
    if (a != b && ++g_memo_bad <= 20)
        fprintf(stderr, "[memo-check] MISMATCH %s: memo %llX original %llX\n", what, a, b);
    if ((g_memo_checks & 0xFFFFF) == 0)
        fprintf(stderr, "[memo-check] %llu checks, %llu mismatches\n", g_memo_checks, g_memo_bad);
}

static int ld_fpm_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_FP_MEMO"); on = (e && *e == '0') ? 0 : 1; }
    return on;
}

static int ld_fpm_same(const ld_fpm_t* m, const u8* p)
{
    for (u32 b = 0; b < m->size / 16; b++) {
        if (m->cmask[b / 8] & (1u << (b & 7))) continue;
        u64 x[2], y[2];
        memcpy(x, p + b * 16, 16); memcpy(y, m->code + b * 16, 16);
        if (x[0] != y[0] || x[1] != y[1]) return 0;
    }
    return 1;
}

/* = rsx_fp_program_size(head, 0x10000) for the program at (loc, off); head maps >= 16 bytes. */
static u32 ld_fpm_size(u32 loc, u32 off, const u8* head)
{
    g_fpm_cur = NULL;
    if (!ld_fpm_on()) return rsx_fp_program_size(head, 0x10000);
    ld_fpm_t* m = &g_fpm[((off >> 4) ^ (off >> 12) ^ (loc << 5)) & (LD_FPM_N - 1u)];
    if (m->valid && m->loc == loc && m->off == off) {
        const u8* p = guest_ptr(loc, off, m->size);
        if (p && ld_fpm_same(m, p)) {
            g_fpm_cur = m;
            if (ld_memo_check()) ld_memo_report("fp size", m->size, rsx_fp_program_size(head, 0x10000));
            return m->size;
        }
    }
    const u32 size = rsx_fp_program_size(head, 0x10000);
    u8 cm[LD_FPM_BYTES / 16 / 8];
    const u8* p = size && size <= LD_FPM_BYTES ? guest_ptr(loc, off, size) : NULL;
    if (p && rsx_fp_program_layout(p, 0x10000, cm, sizeof cm) == size) {
        m->loc = loc; m->off = off; m->size = size; m->valid = 1;
        memcpy(m->cmask, cm, sizeof cm);
        memcpy(m->code, p, size);
        m->seed[0] = m->seed[1] = m->seed[2] = m->seed[3] = 0; m->next_seed = 0;
        m->shash[0] = m->shash[1] = m->shash[2] = m->shash[3] = 0;
        g_fpm_cur = m;
    } else m->valid = 0;
    return size;
}

/* = rsx_fp_structural_hash(uc, size, seed), from the memo entry ld_fpm_size matched. */
static u64 ld_fpm_structural(const u8* uc, u32 size, u64 seed)
{
    ld_fpm_t* m = g_fpm_cur;
    if (!m || m->size != size) return rsx_fp_structural_hash(uc, size, seed);
    for (u32 i = 0; i < 4; i++)
        if (m->shash[i] && m->seed[i] == seed) {
            if (ld_memo_check()) ld_memo_report("fp hash", m->shash[i], rsx_fp_structural_hash(uc, size, seed));
            return m->shash[i];
        }
    const u64 h = rsx_fp_structural_hash(uc, size, seed);
    if (h) { const u32 i = m->next_seed++ & 3u; m->seed[i] = seed; m->shash[i] = h; }
    return h;
}

/* fix 115: a hashed index over g.psos (linear probing, load <= 0.5 since MAX_PSOS is checked before
 * every append). Keys in g.psos are unique -- an entry is appended only after a lookup of that key
 * missed -- and slots never move, so the index finds exactly the slot the old front-to-back scan
 * found. Render thread only (the PSO workers never touch g.psos); memset(&g) clears it with n_psos.
 * LD_PSO_INDEX=0 = the old scan for the lookup (the index is still kept). */
#define LD_PSO_INDEX_MASK (2u * MAX_PSOS - 1u)
typedef char ld_pso_index_pow2[(MAX_PSOS & (MAX_PSOS - 1)) == 0 ? 1 : -1];   /* the mask needs a power of two */
static u32 ld_pso_home(u64 key) { return (u32)((key * 0x9E3779B97F4A7C15ull) >> 40) & LD_PSO_INDEX_MASK; }
static int ld_pso_index_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_PSO_INDEX"); on = !(e && *e == '0'); }
    return on;
}
static u32 ld_pso_find(u64 key)
{
    if (!ld_pso_index_on()) {
        for (u32 i = 0; i < g.n_psos; i++) {
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.pso_probes++;
#endif
            if (g.psos[i].key == key) return i;
        }
        return UINT32_MAX;
    }
    for (u32 h = ld_pso_home(key);; h = (h + 1) & LD_PSO_INDEX_MASK) {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.pso_probes++;   /* index probes since fix 115 (scan steps before) */
#endif
        const u32 s = g.pso_index[h];
        if (!s) return UINT32_MAX;
        if (g.psos[s - 1].key == key) return s - 1;
    }
}
static void ld_pso_append(u64 key, ID3D12PipelineState* pso, ld_pso_job* job)
{
    const u32 i = g.n_psos++;
    g.psos[i].key = key; g.psos[i].pso = pso; g.psos[i].job = job;
    u32 h = ld_pso_home(key);
    while (g.pso_index[h]) h = (h + 1) & LD_PSO_INDEX_MASK;
    g.pso_index[h] = i + 1;
}

static ID3D12PipelineState* get_pso(
    const rsx_vertex_layout_plan* masked_layout, int packed_payload, u32* pending)
{
    memset(&g_ld_current_pso, 0, sizeof(g_ld_current_pso));
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (start >= RSX_DSP_VP_INSTR) { LD_PSO_BAIL("no vertex program uploaded (vp start out of range)"); return NULL; }
    const u8* vp_uc = (const u8*)(g.rsx.vp + start * 4);
    ld_vpm_update(start);   /* the shared vertex-program memo (fixes 48, 115) */
    const u32 vp_instrs = vpm.instrs;
    if (!vp_instrs) { LD_PSO_BAIL("vertex program has zero instructions"); return NULL; }

    u32 fp_loc = 0;
    const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
    const u8* fp_uc = guest_ptr(fp_loc, fp_off, 16);
    if (!fp_uc) { LD_PSO_BAIL("fragment program address does not resolve to guest memory"); return NULL; }
    const u32 fp_size = ld_fpm_size(fp_loc, fp_off, fp_uc);
    if (!fp_size) {
        /* No END-bit instruction in 64 KB: the bytes at (location, offset) are
         * not a fragment program. Almost always the LOCATION is wrong, not the
         * offset -- the same class of bug caner hit in Yakuza with textures --
         * so report the register the guest actually wrote and the head of what
         * we read, which is what says local-vs-main. */
        static int said = 0;
        /* LD_PSO_DBG=3: report every distinct failing program register (up to
         * 16), not just the first -- tells "one bad program" from "all bad". */
        { static u32 seen[16]; static int nseen = 0;
          const char* dbg = getenv("LD_PSO_DBG");
          if (dbg && atoi(dbg) >= 3) {
              const u32 reg = rsx_dsp_reg(&g.rsx, 0x08E4);
              int k = 0;
              while (k < nseen && seen[k] != reg) k++;
              if (k == nseen && nseen < 16) {
                  seen[nseen++] = reg;
                  fprintf(stderr, "[pso-bail] distinct FP reg 0x%08X empty (frame %u)\n",
                          reg, (unsigned)g_ld_frames);
              }
          } }
        if (!said && getenv("LD_PSO_DBG")) {
            said = 1;
            fprintf(stderr,
                    "[pso-bail] fragment program size reads as zero: "
                    "reg=0x%08X -> loc=%u off=0x%08X, first words "
                    "%08X %08X %08X %08X\n",
                    rsx_dsp_reg(&g.rsx, 0x08E4 /* M_FP_ACTIVE_PROGRAM */), fp_loc, fp_off,
                    rsx_fp_read_word(fp_uc + 0), rsx_fp_read_word(fp_uc + 4),
                    rsx_fp_read_word(fp_uc + 8), rsx_fp_read_word(fp_uc + 12));
            /* All-zero here has two very different causes: the offset resolved
             * into the wrong memory, or nothing ever wrote the buffer. Scan
             * forward for the first non-zero byte -- a hit a few hundred bytes
             * on means the region IS populated and the offset is wrong; no hit
             * across 64 KB means the producer never ran. */
            {
                const u8* q = guest_ptr(fp_loc, fp_off, 0x10000);
                u32 i = 0;
                if (q) { while (i < 0x10000u && !q[i]) i++; }
                if (!q)
                    fprintf(stderr, "[pso-bail]   (64 KB window not mapped)\n");
                else if (i == 0x10000u)
                    fprintf(stderr, "[pso-bail]   64 KB from here is entirely "
                                    "zero -- nothing ever wrote this buffer\n");
                else
                    fprintf(stderr, "[pso-bail]   first non-zero byte at "
                                    "+0x%X -- the region is populated, the "
                                    "offset is wrong\n", i);
                /* LD_PSO_DBG=2: hexdump the window, so it can be read as
                 * microcode or as something else (allocator headers, ...). */
                if (q && atoi(getenv("LD_PSO_DBG")) >= 2) {
                    for (u32 r = 0; r < 0x200; r += 16)
                        fprintf(stderr, "[pso-bail]   +%03X: %08X %08X %08X %08X\n", r,
                                rsx_fp_read_word(q + r), rsx_fp_read_word(q + r + 4),
                                rsx_fp_read_word(q + r + 8), rsx_fp_read_word(q + r + 12));
                }
            }
            fflush(stderr);
        }
        return NULL;
    }
    /* re-resolve with the true size to validate the whole program is mapped */
    fp_uc = guest_ptr(fp_loc, fp_off, fp_size);
    if (!fp_uc) { LD_PSO_BAIL("fragment program is not fully mapped in guest memory"); return NULL; }

    /* Fragment output register mode (fp16 h0 vs fp32 r0) is driven by the
     * SHADER_CONTROL word bit 0x40 (same fix as the replay harness â€” the
     * AUTO heuristic returned stale fp32 scratch for h0-writing materials);
     * fold the deciding bit into the cache key so a program reused under a
     * different export mode gets its own PSO. Kill-switch RSX_FP_CTRL_AUTO=1
     * restores the old heuristic for the A/B. */
    static int ctrl_auto = -1;
    if (ctrl_auto < 0) ctrl_auto = getenv("RSX_FP_CTRL_AUTO") ? 1 : 0;
    const u32 fp_ctrl = ctrl_auto ? RSX_FP_CTRL_AUTO : rsx_dsp_shader_control(&g.rsx);
    u32 cube_mask = 0;
    /* fix 115: the 16 units are decoded once here and reused by the shadow and UNNORM loops below
     * (rsx_dsp_get_texture is a pure read of g.rsx, which nothing in get_pso writes). */
    rsx_dsp_texture tex[RSX_DSP_NUM_TEXTURES];
    for (u32 unit = 0; unit < RSX_DSP_NUM_TEXTURES; unit++) {
        rsx_dsp_get_texture(&g.rsx, unit, &tex[unit]);
        if (tex[unit].enabled && tex[unit].cubemap)
            cube_mask |= 1u << unit;
    }
    const u32 vtex_mask = vertex_texture_mask();
    const u32 txl_mask = vpm.txl;
    if (txl_mask && !(txl_mask & vtex_mask)) {
        g_ld_vtex_missing_for_txl++;
        static u32 warned = 0;
        if (PS3_LOG_FIRST(warned, 32) && vertex_texture_trace_enabled()) {
            fprintf(stderr,
                    "[vtex] TXL shader has no supported binding txl=0x%X "
                    "bound=0x%X start=%u instrs=%u\n",
                    txl_mask, vtex_mask, start, vp_instrs);
            for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
                if (!((txl_mask >> u) & 1u)) continue;
                const u32 base = 0x0900 + u * 0x20;
                fprintf(stderr,
                        "[vtex] raw u%u off=%08X fmt=%08X wrap=%08X "
                        "ctl0=%08X ctl3=%08X filter=%08X rect=%08X\n",
                        u, rsx_dsp_reg(&g.rsx, base),
                        rsx_dsp_reg(&g.rsx, base + 4),
                        rsx_dsp_reg(&g.rsx, base + 8),
                        rsx_dsp_reg(&g.rsx, base + 12),
                        rsx_dsp_reg(&g.rsx, base + 16),
                        rsx_dsp_reg(&g.rsx, base + 20),
                        rsx_dsp_reg(&g.rsx, base + 24));
            }
        }
    }

    render_state_t rs;
    decode_render_state(&rs);
    if (rsx_fp_collect_constants(
            fp_uc, fp_size, &g.fp_constants) < 0) {
        LD_PSO_BAIL("fragment program constant collection failed");
        return NULL;
    }
    /* LD_FPCONST=<pso key hex> [LD_FPCONST_FROM=<frame>]: the inline fragment
     * constants of that pipeline's first draws, as floats -- a shader whose
     * output is all black is either sampling black or multiplying by a zero
     * constant, and only the values say which. */
    { static u64 ck = 1; static u32 from, n, csurf = ~0u;
      if (ck == 1) { const char* e = getenv("LD_FPCONST"); ck = e ? _strtoui64(e, 0, 16) : 0;
                     e = getenv("LD_FPCONST_FROM"); from = e ? (u32)atoi(e) : 0;
                     /* LD_FPCONST_SURF=<offset hex>: the same dump for draws into that colour surface */
                     e = getenv("LD_FPCONST_SURF"); if (e) { csurf = (u32)strtoul(e, NULL, 16); if (!ck) ck = 2; } }
      int csurf_hit = 0;
      if (csurf != ~0u) { rsx_dsp_surface fsf; rsx_dsp_get_surface(&g.rsx, &fsf); csurf_hit = fsf.color_offset[0] == csurf; }
      /* LD_FPCONST_TEX0=<offset hex>: draws whose texture unit 0 is at that offset (one mesh) */
      { static u32 ctex = 1;
        if (ctex == 1) { const char* e = getenv("LD_FPCONST_TEX0"); ctex = e ? (u32)strtoul(e, NULL, 16) : ~0u;
                         if (ctex != ~0u && !ck) ck = 2; }
        if (ctex != ~0u) { rsx_dsp_texture t0; rsx_dsp_get_texture(&g.rsx, 0, &t0);
                           csurf_hit = t0.enabled && t0.offset == ctex; } }
      /* LD_FPCONST_VERTS=<n>: draws with exactly n vertices (after strip/fan expansion, the CSV's verts) */
      { static long cv = -2;
        if (cv == -2) { const char* e = getenv("LD_FPCONST_VERTS"); cv = e ? atol(e) : -1; if (cv >= 0 && !ck) ck = 2; }
        if (cv >= 0) csurf_hit = g_ld_draw_nverts == (u32)cv; }
      if (ck && g_ld_frames >= from && n < 6 && (live_legacy_pso_key() == ck || csurf_hit)) {
          n++;
          fprintf(stderr, "[fpconst] frame %u key %016llx fp loc=%u off=0x%08X size=%u count=%u\n", g_ld_frames,
                  (unsigned long long)live_legacy_pso_key(), fp_loc, fp_off, fp_size, g.fp_constants.count);
          /* LD_FPCONST_VPC=<first>,<count>: also print those vertex-program constants */
          { const char* e = getenv("LD_FPCONST_VPC");
            if (e) { u32 c0 = (u32)strtoul(e, NULL, 0), cn = 8; const char* cm = strchr(e, ',');
                     if (cm) cn = (u32)strtoul(cm + 1, NULL, 0);
                     for (u32 c = c0; c < c0 + cn && c < RSX_DSP_NUM_CONSTANTS; c++)
                         fprintf(stderr, "    vc%u %g %g %g %g\n", c, ld_c2f(g.rsx.constants[c][0]),
                                 ld_c2f(g.rsx.constants[c][1]), ld_c2f(g.rsx.constants[c][2]),
                                 ld_c2f(g.rsx.constants[c][3])); } }
          if (n == 1) {   /* the draw's vertex attributes: format/stride and vertices 0..2 decoded */
              const u32 vbase = rsx_dsp_vertex_data_base_offset(&g.rsx);
              for (u32 at = 0; at < 16; at++) {
                  rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, at, &va);
                  if (!va.type || !va.size) continue;
                  fprintf(stderr, "    attr%u type=%u size=%u stride=%u loc=%u off=0x%08X base=0x%X:", at, va.type, va.size, va.stride,
                          va.location, va.offset, vbase);
                  for (u32 vi = 0; vi < 3; vi++) {
                      float o4[4] = {0, 0, 0, 1};
                      fetch_attr(at, vbase, vi, 0, o4);
                      fprintf(stderr, " (%.3f %.3f %.3f %.3f)", o4[0], o4[1], o4[2], o4[3]);
                  }
                  fprintf(stderr, "\n");
              }
          }
          /* First dump only: every other copy of this program in guest memory
           * (same first 64 bytes) and its last two constants -- a program that
           * is patched in a copy the draw does not point at shows up here. */
          if (n == 1) {   /* LD_MEMDUMP=<dir>: guest main (512 MB) + RSX local (256 MB) to files */
              extern uint8_t* vm_base;
              const char* md = getenv("LD_MEMDUMP");
              if (md && vm_base) {
                  /* 64 KB at a time; uncommitted guest pages are written as zeros. */
                  static const struct { const char* name; u32 ea, len; } rg[2] = {
                      { "main_00000000.bin", 0x00000000u, 0x20000000u },
                      { "local_C0000000.bin", 0xC0000000u, 0x10000000u } };
                  static uint8_t zero[0x10000];
                  for (int r = 0; r < 2; r++) {
                      char fn[MAX_PATH]; FILE* f;
                      snprintf(fn, sizeof fn, "%s/%s", md, rg[r].name);
                      if (!(f = fopen(fn, "wb"))) continue;
                      for (u32 o = 0; o < rg[r].len; o += 0x1000u) {   /* per page */
                          const uint8_t* p = vm_base + rg[r].ea + o;
                          MEMORY_BASIC_INFORMATION mbi;
                          const int ok = VirtualQuery(p, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                                         !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
                          fwrite(ok ? p : zero, 1, 0x1000u, f);
                      }
                      fclose(f);
                  }
                  fprintf(stderr, "[fpconst] memory dumped to %s\n", md);
              }
          }
          if (n == 1) {   /* where (0, 2, 0, 1) lives un-swapped in main memory */
              extern uint8_t* vm_base;
              static const uint8_t pat[16] = {0,0,0,0, 0x40,0,0,0, 0,0,0,0, 0x3F,0x80,0,0};
              int hits = 0;
              for (u32 o = 0; vm_base && o + 16 <= 0x20000000u && hits < 40; o += 4)
                  if (memcmp(vm_base + o, pat, 16) == 0) {
                      hits++;
                      fprintf(stderr, "    tone-vec ea=0x%08X  before: %08X %08X %08X %08X\n", o,
                              o >= 16 ? __builtin_bswap32(*(const u32*)(vm_base + o - 16)) : 0,
                              o >= 16 ? __builtin_bswap32(*(const u32*)(vm_base + o - 12)) : 0,
                              o >= 16 ? __builtin_bswap32(*(const u32*)(vm_base + o - 8)) : 0,
                              o >= 16 ? __builtin_bswap32(*(const u32*)(vm_base + o - 4)) : 0);
                  }
          }
          if (n == 1) {   /* the program itself, as host-order words */
              for (u32 o = 0; o < fp_size; o += 16)
                  fprintf(stderr, "    uc+%03X %08X %08X %08X %08X\n", o,
                          rsx_fp_read_word(fp_uc + o), rsx_fp_read_word(fp_uc + o + 4),
                          rsx_fp_read_word(fp_uc + o + 8), rsx_fp_read_word(fp_uc + o + 12));
          }
          if (n == 1 && fp_size >= 64) {
              /* All of guest main memory too, not only what is IO-mapped. */
              { extern uint8_t* vm_base;
                for (u32 o = 0; vm_base && o + fp_size <= 0x20000000u; o += 16) {
                    if (memcmp(vm_base + o, fp_uc, 64) != 0) continue;
                    rsx_fp_constant_block cb;
                    if (rsx_fp_collect_constants(vm_base + o, fp_size, &cb) < 0 || cb.count < 2) continue;
                    const u32 a = cb.count - 2;
                    fprintf(stderr, "    copy ea=0x%08X%s c%u=(%g %g %g %g)\n", o,
                            (vm_base + o == fp_uc) ? " <- drawn" : "", a,
                            ld_c2f(cb.values[a][0]), ld_c2f(cb.values[a][1]),
                            ld_c2f(cb.values[a][2]), ld_c2f(cb.values[a][3]));
                } }
              for (u32 loc = 0; loc < 2; loc++) {
                  const u32 span = loc ? 0x0F900000u : 0x10000000u;
                  const u8* base = guest_ptr(loc, 0, span);
                  if (!base) continue;
                  for (u32 o = 0; o + fp_size <= span; o += 16) {
                      /* instruction words only: a patched copy differs in its constants */
                      if (memcmp(base + o, fp_uc, 16) != 0 ||
                          (fp_size >= 0x390 && memcmp(base + o + 0x380, fp_uc + 0x380, 16) != 0)) continue;
                      rsx_fp_constant_block cb;
                      if (rsx_fp_collect_constants(base + o, fp_size, &cb) < 0 || cb.count < 2) continue;
                      const u32 a = cb.count - 2, b = cb.count - 1;
                      fprintf(stderr, "    copy loc=%u off=0x%08X%s c%u=(%g %g %g %g) c%u=(%g %g %g %g)\n",
                              loc, o, (loc == fp_loc && o == fp_off) ? " <- drawn" : "",
                              a, ld_c2f(cb.values[a][0]), ld_c2f(cb.values[a][1]), ld_c2f(cb.values[a][2]), ld_c2f(cb.values[a][3]),
                              b, ld_c2f(cb.values[b][0]), ld_c2f(cb.values[b][1]), ld_c2f(cb.values[b][2]), ld_c2f(cb.values[b][3]));
                  }
              }
          }
          for (u32 c = 0; c < g.fp_constants.count; c++)
              fprintf(stderr, "    c%-2u %12.5g %12.5g %12.5g %12.5g\n", c,
                      ld_c2f(g.fp_constants.values[c][0]), ld_c2f(g.fp_constants.values[c][1]),
                      ld_c2f(g.fp_constants.values[c][2]), ld_c2f(g.fp_constants.values[c][3]));
      } }
    g.fp_alpha_ref = rsx_fp_alpha_ref(
        rs.alpha_ref_raw, rs.alpha_ref_format);

    u64 key = vpm.hash;
    if (ld_fp_constants_buffered())
        key = ld_fpm_structural(fp_uc, fp_size, key);
    else
        key = fnv1a(fp_uc, fp_size, key);
    if (!key) {
        LD_PSO_BAIL("shader hash collapsed to zero");
        return NULL;
    }
    const u32 fp_ctrl_key = fp_ctrl & 0x4Eu;   /* 32-bit exports, depth export */
    key = fnv1a(&fp_ctrl_key, sizeof(fp_ctrl_key), key);
    key = fnv1a(&cube_mask, sizeof(cube_mask), key);
    key = fnv1a(&vtex_mask, sizeof(vtex_mask), key);
    /* Depth-texture comparison (Demon's Souls NOTES fix 70). A shadow map is a depth texture whose
     * TEXTURE_ADDRESS zfunc asks the RSX to compare the stored depth with the lookup's reference
     * and return 0 or 1; the fragment program only sees that result. The translator supports it
     * (rsx_fp_shadow_desc, the shared engine and Metal use it) but this renderer never passed the
     * state, so every shadow lookup returned the raw stored depth (~1.0) and the game lit what it
     * meant to shadow ("white shadows", GitHub issue #10). Layouts the translator cannot compare
     * (enabled=2: float depth, cubes, mips...) keep the raw sampling instead of failing the draw.
     * LD_SHADOW_COMPARE=0 = raw sampling everywhere, as before. */
    rsx_fp_shadow_desc shadow[16];
    memset(shadow, 0, sizeof shadow);
    int any_shadow = 0;
    u32 shadow_sc[16] = {0}, any_shadow_sc = 0;   /* UNNORM compare units on a scaled snapshot (fix 74) */
    { static int on = -1;
      if (on < 0) { const char* e = getenv("LD_SHADOW_COMPARE"); on = !(e && *e == '0'); }
      const u32 sampled = on ? rsx_fp_texture_units(fp_uc, fp_size) : 0;
      for (u32 u = 0; u < 16; u++) {
          if (!(sampled & (1u << u))) continue;
          const rsx_dsp_texture t = tex[u];   /* fix 115 */
          if (!t.enabled) continue;
          rsx_fp_shadow_desc_from_texture(&shadow[u], t.format, t.dimension, t.cubemap, t.mipmaps,
                                          t.filter, t.wrap, t.control0);
          /* The compare reads depth from .r, which only the R32F zeta snapshot provides: a D16
           * texture, or a D24 one that will be read from guest memory, keeps raw sampling. */
          if (shadow[u].enabled == 1) {
              int snap = 0;
              if ((t.format & TEX_FMT_BASE_MASK & ~(u32)TEX_FMT_UNNORM) == TEX_FMT_DEPTH24_D8)
                  for (u32 zi = 0; zi < g.n_zdepths; zi++)
                      if (g.zdepths[zi].location == t.location && g.zdepths[zi].offset == t.offset &&
                          (g.zdepths[zi].had_write || g.zdepths[zi].snapshot_valid)) {
                          snap = 1;
                          if (shadow[u].unnormalized && g.zdepths[zi].sq > 4)
                              { shadow_sc[u] = g.zdepths[zi].sq; any_shadow_sc = 1; }
                          break;
                      }
              if (!snap) memset(&shadow[u], 0, sizeof shadow[u]);
          }
          if (shadow[u].enabled == 2) {
              static u32 said;
              if (PS3_LOG_FIRST(said, 8))
                  fprintf(stderr, "[shadow] unit %u: comparison layout not supported (fmt 0x%X dim %u "
                          "cube %u mips %u filter 0x%X) -- raw depth\n", u, t.format, t.dimension,
                          t.cubemap, t.mipmaps, t.filter);
              memset(&shadow[u], 0, sizeof shadow[u]);
          }
          if (shadow[u].enabled) any_shadow = 1;
      } }
    if (any_shadow) key = fnv1a(shadow, sizeof shadow, key);
    if (any_shadow_sc) key = fnv1a(shadow_sc, sizeof shadow_sc, key);
    /* LD_TEXFLAG_LOG=1 (GitHub #46, Demon's Souls NOTES fix 206): the per-texture colour flags this path does
     * not apply yet -- SET_TEXTURE_ADDRESS gamma (sRGB decode, bits 23:20) and UNSIGNED_REMAP_BIASED (bit 12,
     * -1..1 normals) -- which the shared draw engine (macOS) does apply. Logs the first 64 program/unit pairs
     * that sample a flagged texture, with the shader packer (0x1FEC, sRGB output) and the colour format, so a
     * run where a surface looks wrong shows whether the game uses them there. Log only: nothing is changed. */
    { static int on = -1;
      if (on < 0) { const char* e = getenv("LD_TEXFLAG_LOG"); on = e && *e == '1'; }
      static u32 said, seen_n; static u64 seen[64];
      if (on && said < 64) {
          u8 gm[RSX_DSP_NUM_TEXTURES] = {0}, em[RSX_DSP_NUM_TEXTURES] = {0};
          for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES; u++)
              if (tex[u].enabled) {
                  gm[u] = rsx_texture_gamma_mask(tex[u].format, tex[u].remap, tex[u].filter, tex[u].wrap);
                  em[u] = rsx_texture_expand_mask(tex[u].format, tex[u].remap, tex[u].filter, tex[u].wrap);
              }
          const u32 gu = rsx_fp_texture_gamma_units(fp_uc, fp_size, gm);
          const u32 eu = rsx_fp_texture_expand_units(fp_uc, fp_size, em);
          for (u32 u = 0; u < RSX_DSP_NUM_TEXTURES && said < 64; u++) {
              if (!((gu | eu) & (1u << u))) continue;
              const u64 id = ((u64)fp_loc << 63) ^ ((u64)fp_off << 8) ^ u;
              int dup = 0;
              for (u32 i = 0; i < seen_n; i++) if (seen[i] == id) { dup = 1; break; }
              if (dup) continue;
              if (seen_n < 64) seen[seen_n++] = id;
              said++;
              fprintf(stderr, "[live-draw] texture colour flags: fp %u:0x%08X unit %u fmt 0x%02X gamma 0x%X%s "
                      "expand 0x%X%s wrap 0x%08X filter 0x%08X remap 0x%08X packer 0x%X colour fmt 0x%X\n",
                      fp_loc, fp_off, u, tex[u].format, gm[u], (gu >> u) & 1 ? "" : "(unused)",
                      em[u], (eu >> u) & 1 ? "" : "(unused)", tex[u].wrap, tex[u].filter, tex[u].remap,
                      rsx_dsp_reg(&g.rsx, 0x1FECu), rsx_dsp_reg(&g.rsx, 0x0208u) & 0x1Fu);
          }
      } }
    /* BRB/CLB outcomes are baked into the program (rsx_vp_set_branch_bits). */
    const int vp_branch_bits_used = vpm.brb;   /* fix 115: memoised with the program */
    const u32 vp_branch_bits = vp_branch_bits_used ? rsx_dsp_reg(&g.rsx, 0x1FF8u) : 0;
    if (vp_branch_bits_used)
        key = fnv1a(&vp_branch_bits, sizeof(vp_branch_bits), key);
    /* Texel-addressed (RSX_TEX_FMT_UNNORM) units need their coordinates divided
     * by the texture size in the shader -- D3D12 has no unnormalised addressing
     * mode. The divisor is baked into the HLSL, so the sizes are part of the
     * PSO identity and must be in the key. */
    u32 unnorm_mask = 0;
    u32 unnorm_dim[16][3] = {{0}};
    for (u32 uu = 0; uu < 16; uu++) {
        const rsx_dsp_texture ut = tex[uu];   /* fix 115 */
        if (!ut.enabled || !(ut.format & TEX_FMT_UNNORM)) continue;
        if (!ut.width || !ut.height) continue;
        unnorm_mask |= 1u << uu;
        unnorm_dim[uu][0] = ut.width;
        unnorm_dim[uu][1] = ut.height;
        /* A depth texture bound to a zeta's snapshot reads that host
         * resource, which is as large as the largest pass that used the zeta
         * (bounded by the zeta), not as large as the texture. Texel
         * coordinates address the resource, so divide by its size: a texture
         * smaller than the zeta then reads its top-left corner, as it does in
         * VRAM, instead of a stretched copy of the whole depth buffer. */
        if ((ut.format & TEX_FMT_BASE_MASK & ~(u32)TEX_FMT_UNNORM) ==
                TEX_FMT_DEPTH24_D8) {
            for (u32 zi = 0; zi < g.n_zdepths; zi++) {
                const zdepth_t* z = &g.zdepths[zi];
                if (z->location != ut.location || z->offset != ut.offset)
                    continue;
                /* Only when the bind will take the snapshot (it has, or
                 * will copy, a depth-writing pass); a zeta that was only
                 * cleared is read from guest memory at texture size. */
                if (z->snapshot && (z->had_write || z->snapshot_valid) &&
                    z->snapshot_w >= ut.width &&
                    z->snapshot_h >= ut.height) {
                    unnorm_dim[uu][0] = z->snapshot_w;
                    unnorm_dim[uu][1] = z->snapshot_h;
                }
                break;
            }
        }
    }
    key = fnv1a(&unnorm_mask, sizeof(unnorm_mask), key);
    if (unnorm_mask) key = fnv1a(unnorm_dim, sizeof(unnorm_dim), key);
    /* A scaled target (fix 74): programs that read WPOS get it in guest pixels. Not in the key at
     * 1x, so unscaled keys (and the disk shader cache) stay as they were. */
    u32 wpos_sc = 4;   /* quarters */
    { rsx_dsp_surface wsf; rsx_dsp_get_surface(&g.rsx, &wsf);
      wpos_sc = ld_surface_scale(wsf.clip_w ? wsf.clip_w : g.width, wsf.clip_h ? wsf.clip_h : g.height); }
    if (wpos_sc > 4) key = fnv1a(&wpos_sc, sizeof(wpos_sc), key);
    if (masked_layout) {
        static const u32 masked_layout_tag = 0x314B534Du; /* "MSK1" */
        const u32 payload_stride =
            packed_payload ? masked_layout->stride : VERT_STRIDE;
        key = fnv1a(
            &masked_layout_tag, sizeof(masked_layout_tag), key);
        key = fnv1a(
            &masked_layout->mask, sizeof(masked_layout->mask), key);
        key = fnv1a(
            &payload_stride, sizeof(payload_stride), key);
        key = fnv1a(
            &packed_payload, sizeof(packed_payload), key);
    }
    if (ld_fp_constants_buffered())
        key = ld_hash_structural_render_state(&rs, key);
    else
        key = fnv1a(&rs, sizeof(rs), key);
#if defined(YZ_PERF_PROFILE)
    ld_profile_note_fp_variants(
        fp_uc, fp_size, fp_ctrl_key, cube_mask, &rs);
#endif
    g_ld_current_pso.valid = 1;
    g_ld_current_pso.key = key;
    g_ld_current_pso.vp_hash = vpm.hash;
    g_ld_current_pso.vp_start = start;
    g_ld_current_pso.vp_instrs = vp_instrs;
    g_ld_current_pso.fp_location = fp_loc;
    g_ld_current_pso.fp_offset = fp_off;
    g_ld_current_pso.fp_size = fp_size;
    g_ld_current_pso.fp_control = fp_ctrl;
    g_ld_current_pso.cube_mask = cube_mask;
    g_ld_current_pso.vtex_mask = vtex_mask;
    g_ld_current_pso.txl_mask = txl_mask;
    g_ld_current_pso.input_mask =
        masked_layout ? masked_layout->mask : 0xFFFFu;
    g_ld_current_pso.input_stride =
        masked_layout && packed_payload
            ? masked_layout->stride : VERT_STRIDE;
    g_ld_current_pso.packed_offsets =
        masked_layout && packed_payload;

#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.pso_lookups++;
#endif
    { const u32 i = ld_pso_find(key);   /* fix 115: hashed index instead of a scan */
      if (i != UINT32_MAX) {
#if defined(YZ_PERF_PROFILE)
          g_ld_profile.total.pso_hits++;
#endif
          if (g.psos[i].job) {   /* being built (fix 62) */
              if (!ld_pso_job_done(g.psos[i].job)) { *pending = i; return NULL; }
              ld_pso_harvest(i);
          }
          return g.psos[i].pso;
      } }
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.pso_misses++;
#endif
    if (g.n_psos >= MAX_PSOS) {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.pso_full++;
#endif
        LD_PSO_BAIL("PSO cache full (MAX_PSOS)");
        return NULL;
    }

    static char vs_hlsl[256 * 1024];
    static char ps_hlsl[256 * 1024];
    ID3D12PipelineState* pso = NULL;
#if defined(YZ_PERF_PROFILE)
    const LONGLONG decompile_begin = ld_profile_qpc();
#endif
    rsx_vp_set_branch_base(rsx_dsp_vp_start(&g.rsx));
    rsx_vp_set_branch_bits(vp_branch_bits);
    const int vi = masked_layout
        ? rsx_vp_decompile_compact_ex(
            vp_uc, vp_instrs * 16, vtex_mask, masked_layout->mask,
            vs_hlsl, sizeof(vs_hlsl))
        : rsx_vp_decompile_ex(
            vp_uc, vp_instrs * 16, vtex_mask, vs_hlsl, sizeof(vs_hlsl));
    u32 decompiled_constant_count = 0;
    int fi;
    if (ld_fp_constants_buffered()) {
        fi = any_shadow   /* fix 70 */
            ? rsx_fp_decompile_buffered_shadow_ex(
                fp_uc, fp_size, fp_ctrl, cube_mask, shadow, ps_hlsl,
                sizeof(ps_hlsl), &decompiled_constant_count)
            : rsx_fp_decompile_buffered_ex(
                fp_uc, fp_size, fp_ctrl, cube_mask, ps_hlsl,
                sizeof(ps_hlsl), &decompiled_constant_count);
        if (any_shadow && fi <= 0) {   /* e.g. TXB/TXL on a compare unit: raw sampling, as before */
            static u32 said;
            if (PS3_LOG_FIRST(said, 8))
                fprintf(stderr, "[shadow] comparison not translatable for fp 0x%08X -- raw depth\n", fp_off);
            fi = rsx_fp_decompile_buffered_ex(
                fp_uc, fp_size, fp_ctrl, cube_mask, ps_hlsl,
                sizeof(ps_hlsl), &decompiled_constant_count);
        }
        if (fi > 0 &&
            decompiled_constant_count != g.fp_constants.count)
            fi = -1;
        if (fi > 0 && rs.alpha_test_enable &&
            rsx_fp_apply_alpha_test_buffered(
                ps_hlsl, sizeof(ps_hlsl), rs.alpha_func) < 0)
            fi = -1;
        if (fi > 0) {
            const int np = rsx_fp_apply_unnorm_scale(
                ps_hlsl, sizeof(ps_hlsl), unnorm_mask, unnorm_dim, cube_mask, 0u);
            { static int n = 0;
              if (PS3_LOG_FIRST(n, 8))
                  fprintf(stderr, "[unnorm] mask=0x%X cube=0x%X dim0=%ux%u"
                                  " patched=%d\n",
                          unnorm_mask, cube_mask, unnorm_dim[0][0],
                          unnorm_dim[0][1], np); }
            if (np < 0) fi = -1;
        }
    } else {
        fi = rsx_fp_decompile_ex(
            fp_uc, fp_size, fp_ctrl, cube_mask,
            ps_hlsl, sizeof(ps_hlsl));
        if (fi > 0 && rs.alpha_test_enable &&
            rsx_fp_apply_alpha_test(
                ps_hlsl, sizeof(ps_hlsl), rs.alpha_func,
                g.fp_alpha_ref) < 0)
            fi = -1;
        if (fi > 0 && rsx_fp_apply_unnorm_scale(
                ps_hlsl, sizeof(ps_hlsl), unnorm_mask,
                unnorm_dim, cube_mask, 0u) < 0)
            fi = -1;
    }
    /* Scaled targets and snapshots (fix 74): WPOS in guest pixels; an UNNORM compare's texel
     * coordinates over the guest size (its helper divides by the host GetDimensions). */
    if (fi > 0 && wpos_sc > 4 &&
        ((wpos_sc & 3u) ? rsx_fp_apply_wpos_scale(ps_hlsl, sizeof(ps_hlsl), wpos_sc / 4.0f)
                        : rsx_fp_apply_wpos_grid(ps_hlsl, sizeof(ps_hlsl), wpos_sc / 4u, wpos_sc / 4u)) < 0)
        fi = -1;
    for (u32 u = 0; fi > 0 && any_shadow_sc && u < 16; u++) {
        if (!shadow_sc[u]) continue;
        char fn[48], rep[64];
        snprintf(fn, sizeof fn, "float4 _rsx_shadow%u(float3 coordinate) {", u);
        snprintf(rep, sizeof rep, "    float2 uv = coordinate.xy * (%.2f / size);\n", shadow_sc[u] / 4.0);
        static const char old_uv[] = "    float2 uv = coordinate.xy / size;\n";
        char* at = strstr(ps_hlsl, fn);
        char* uv = at ? strstr(at, old_uv) : NULL;
        const size_t len = strlen(ps_hlsl), lo = sizeof old_uv - 1u, ln = strlen(rep);
        if (!uv || len - lo + ln + 1 > sizeof(ps_hlsl)) { fi = -1; break; }
        memmove(uv + ln, uv + lo, len - (size_t)(uv - ps_hlsl) - lo + 1);
        memcpy(uv, rep, ln);
    }
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.decompile_qpc +=
        (u64)(ld_profile_qpc() - decompile_begin);
#endif
    /* LD_FORCE_GREEN=1: make every fragment program return solid green.
     *
     * The same trick as LD_CLEAR_TEST, applied one stage later. Clears are
     * visible on these surfaces and draws are not, while the engine reports
     * 18,452 groups executed with zero drops and the GPU state cannot discard
     * anything (viewport 0,0 720x512, scissor full, depth test off, colour mask
     * all channels, blend off, cull off). Two possibilities remain and they need
     * opposite fixes: the draws reach the GPU and the SAMPLED DATA is black, or
     * they never reach it and the accounting is wrong. Green separates them. */
    { static int fg = -1;
      /* LD_FORCE_GREEN=<pso key hex> limits it to one PSO. */
      static u64 gk = 0;
      if (fg < 0) { const char* e = getenv("LD_FORCE_GREEN"); fg = e ? 1 : 0;
                    gk = e ? _strtoui64(e, 0, 16) : 0; if (gk == 1) gk = 0; }
      if (fg && fi > 0 && (!gk || gk == live_legacy_pso_key())) {
          /* The emulated alpha test discards before the return, so replacing
           * only the return still showed nothing for a failing alpha. */
          for (char* d = strstr(ps_hlsl, "discard;"); d; d = strstr(d, "discard;"))
              memcpy(d, "        ", 8);
          char* r = NULL;   /* the LAST return: helpers (shadow compare, fix 70) come first */
          for (char* q = strstr(ps_hlsl, "    return "); q; q = strstr(q + 1, "    return ")) r = q;
          if (r) {
              char* semi = strchr(r, ';');
              if (semi) {
                  const char rep[] = "    return float4(0,1,0,1);";
                  const size_t rl = sizeof(rep) - 1;
                  const size_t old = (size_t)(semi + 1 - r);
                  const size_t used = strlen(ps_hlsl);
                  if (used - old + rl + 1 <= sizeof(ps_hlsl)) {
                      memmove(r + rl, semi + 1, used - (size_t)(semi + 1 - ps_hlsl) + 1);
                      memcpy(r, rep, rl);
                  }
              }
          }
      } }
    /* LD_FORCE_COL0=1: every vertex program outputs white COLOR0 -- separates
     * "the VS computes a wrong colour" from everything downstream of it. */
    /* LD_FORCE_COL0=<pso key hex> limits it to one PSO. */
    { static int fc = -1; static u64 fk = 0;
      if (fc < 0) { const char* e = getenv("LD_FORCE_COL0"); fc = e ? 1 : 0;
                    fk = e ? _strtoui64(e, 0, 16) : 0; if (fk == 1) fk = 0; }
      char* c0 = fc && vi > 0 && (!fk || fk == live_legacy_pso_key())
                 ? strstr(vs_hlsl, "Out.col0 = o[1];") : NULL;
      if (c0) memcpy(c0, "Out.col0=1+0*_p;", 16); }   /* same length, in place */
    /* LD_PS_OUT=<fp offset hex>:<hlsl expr>: DIAGNOSTIC -- that fragment program's colour output
     * becomes float4(<expr>) (e.g. "h[5].xyz,1"), to see an intermediate value on screen. */
    { static int po = -1; static u32 po_off; static const char* po_expr;
      if (po < 0) { const char* e = getenv("LD_PS_OUT"); po = 0;
                    if (e && strchr(e, ':')) { po = 1; po_off = (u32)strtoul(e, NULL, 16); po_expr = strchr(e, ':') + 1; } }
      if (po && fi > 0 && fp_off == po_off) {
          char* o = strstr(ps_hlsl, "float4 _o0 = ");
          if (!o) o = strstr(ps_hlsl, "float4 _o = ");
          char* semi = o ? strchr(o, ';') : NULL;
          if (semi) {
              char rep[512];
              const int head = (int)(strchr(o, '=') - o) + 2;
              snprintf(rep, sizeof rep, "%.*sfloat4(%s)", head, o, po_expr);
              const size_t rl = strlen(rep), old = (size_t)(semi - o), used = strlen(ps_hlsl);
              if (used - old + rl + 1 <= sizeof(ps_hlsl)) {
                  memmove(o + rl, semi, used - (size_t)(semi - ps_hlsl) + 1);
                  memcpy(o, rep, rl);
                  fprintf(stderr, "[ps-out] fp 0x%08X output -> float4(%s)\n", fp_off, po_expr);
              }
          }
      } }
    /* LD_HLSL_DUMP=<dir>: files named by the PSO key the draw CSV prints. */
    { static const char* hd = (const char*)-1;
      if (hd == (const char*)-1) hd = getenv("LD_HLSL_DUMP");
      if (hd) {
        char fn[MAX_PATH]; FILE* f;
        snprintf(fn, sizeof fn, "%s/hlsl_%016llx.vs.txt", hd, (unsigned long long)live_legacy_pso_key());
        f = fopen(fn, "wb"); if (f) { fputs(vi > 0 ? vs_hlsl : "<vp fail>", f); fclose(f); }
        snprintf(fn, sizeof fn, "%s/hlsl_%016llx.ps.txt", hd, (unsigned long long)live_legacy_pso_key());
        f = fopen(fn, "wb"); if (f) { fputs(fi > 0 ? ps_hlsl : "<fp fail>", f); fclose(f); }
        /* ...and by fragment-program address: the key hashes the ucode's embedded constants,
         * so a program with per-frame constants never matches the key a later draw prints. */
        snprintf(fn, sizeof fn, "%s/hlsl_fp%u_%08X.ps.txt", hd, fp_loc, fp_off);
        f = fopen(fn, "wb"); if (f) { fputs(fi > 0 ? ps_hlsl : "<fp fail>", f); fclose(f); }
        snprintf(fn, sizeof fn, "%s/hlsl_fp%u_%08X.vs.txt", hd, fp_loc, fp_off);
        f = fopen(fn, "wb"); if (f) { fputs(vi > 0 ? vs_hlsl : "<vp fail>", f); fclose(f); }
      } }
    int ld_needs_fxc = 0;
    if (vi > 0 && fi > 0 && ld_pso_async_on() &&
        ((ld_needs_fxc = ld_pso_needs_compile(vs_hlsl, ps_hlsl)) || g_ld_pso_async_create)) {   /* fix 62, 128 */
        ld_pso_job* job = ld_pso_submit(g.n_psos, vs_hlsl, ps_hlsl, &rs, masked_layout, packed_payload,
                                        !ld_needs_fxc);
        if (job) {
            *pending = g.n_psos;
            ld_pso_append(key, NULL, job);   /* fix 115 */
            return NULL;
        }
    }
    if (vi > 0 && fi > 0) {
        g_ld_pso_t_vs = g_ld_pso_t_ps = g_ld_pso_t_create = g_ld_pso_t_disk = 0;
        const unsigned long long tb = ps3_qpc_us();
        pso = build_pso(
            vs_hlsl, ps_hlsl, &rs, masked_layout, packed_payload);
        { static int on = -1; if (on < 0) on = getenv("LD_PSO_TIME") ? 1 : 0;
          if (on) fprintf(stderr, "[pso-time] frame %u pso %u: vs compile %.1f ms, ps compile %.1f ms, create %.1f ms\n",
                          g_ld_frames, g.n_psos, g_ld_pso_t_vs / 1000.0, g_ld_pso_t_ps / 1000.0,
                          g_ld_pso_t_create / 1000.0); }
        if (g_ld_pso_t_vs + g_ld_pso_t_ps + g_ld_pso_t_create >= 1000)
            ps3_perf_note("pso %.1f %.1f %.1f", g_ld_pso_t_vs / 1000.0, g_ld_pso_t_ps / 1000.0,
                          g_ld_pso_t_create / 1000.0);
        g_ld_frame_pso_n++;                                  /* psof (fix 62) */
        g_ld_frame_pso_us += ps3_qpc_us() - tb;
        g_ld_frame_pso_disk_us += g_ld_pso_t_disk;
    }

    ld_pso_append(key, pso, NULL);   /* fix 115 */
    return pso;
}

static int ld_upload_pixel_constants(u32* out_offset)
{
    if (out_offset)
        *out_offset = 0;
    if (!ld_fp_constants_buffered())
        return 1;
    if (!g.ps_cb || !g.ps_cb_mapped)
        return 0;

    /* HLSL uses a one-element placeholder array for programs with no inline
     * constants so fp_alpha retains a valid 16-byte slot. */
    const u32 value_slots =
        g.fp_constants.count ? g.fp_constants.count : 1u;
    const u32 data_bytes = (value_slots + 1u) * 16u;
    u32 offset = 0;
    u32 allocation_bytes = 0;
    int plan = rsx_fp_constant_ring_plan(
        g.ps_cb_used, PS_CB_RING_BYTES, data_bytes,
        &offset, &allocation_bytes);
    if (plan < 0) {
#if defined(YZ_PERF_PROFILE)
        g_ld_profile.total.ps_constant_capacity_failures++;
#endif
        return 0;
    }
    if (plan == 0) {
        ld_flush(LD_FLUSH_PIXEL_CONSTANT_RING);
        if (!g.ready)
            return 0;
        g.ps_cb_used = 0;
        plan = rsx_fp_constant_ring_plan(
            g.ps_cb_used, PS_CB_RING_BYTES, data_bytes,
            &offset, &allocation_bytes);
        if (plan != 1) {
#if defined(YZ_PERF_PROFILE)
            g_ld_profile.total.ps_constant_capacity_failures++;
#endif
            return 0;
        }
    }

#if defined(YZ_PERF_PROFILE)
    const LONGLONG upload_begin = ld_profile_qpc();
#endif
    u8* destination = g.ps_cb_mapped + offset;
    memset(destination, 0, data_bytes);
    if (g.fp_constants.count)
        memcpy(
            destination, g.fp_constants.values,
            (size_t)g.fp_constants.count * 16u);
    memcpy(
        destination + value_slots * 16u,
        &g.fp_alpha_ref, sizeof(g.fp_alpha_ref));
    g.ps_cb_used += allocation_bytes;
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.ps_constant_allocations++;
    g_ld_profile.total.ps_constant_upload_bytes += data_bytes;
    g_ld_profile.total.ps_constant_upload_qpc +=
        (u64)(ld_profile_qpc() - upload_begin);
#endif
    if (out_offset)
        *out_offset = offset;
    return 1;
}

/* ---------------------------------------------------------------------------
 * Draw accumulation sink (mirrors the harness sink)
 * -----------------------------------------------------------------------*/
typedef struct { float a[16][4]; } vtx_t;
typedef struct { u32 first, count; } batch_t;
/* Packets one draw may queue (Demon's Souls NOTES fix 64). An RSX DRAW_ARRAYS / DRAW_INDEX_ARRAY packet
 * covers at most 256 vertices or indices, so the old 256 entries capped a draw at 65,536 and dropped
 * the rest ("qfull" in the stats line): the Storm King arena's large meshes lost whole sections.
 * 16384 packets = 4M vertices per draw. */
#define DC_MAX_BATCHES 16384u

typedef struct {
    /* INLINE_ARRAY source for this primitive, or NULL. The stream is the
     * vertices themselves, in guest byte order, so the fetch path reads it
     * with the same big-endian decoders it uses for a vertex array -- only
     * the base pointer differs. inl_off[i] is attribute i's byte offset
     * within one inline vertex; the attributes are packed in ascending
     * index order, which is what makes the offsets derivable at all (an
     * inline stream carries no per-array offset registers). */
    const u8* inl; u32 inl_bytes, inl_stride; u32 inl_off[16];
    batch_t arr[DC_MAX_BATCHES]; u32 n_arr;
    batch_t idx[DC_MAX_BATCHES]; u32 n_idx;
    u32     n_packets;
    vtx_t*  verts; u32 n_verts, cap_verts;
    rsx_vertex_ref* refs; u32 n_refs, cap_refs;
    u32     n_source_refs;
    int     refs_remapped;
    rsx_vertex_remap ref_remap;
    u8* compact_verts; u64 compact_capacity;
    rsx_vertex_layout_plan layout;
    rsx_vertex_fetch_plan fetch_plan;
    int     fetch_ok;
    /* Primitive-restart cut points (s25 port of the replay-harness fix):
     * a guest index equal to the RSX restart sentinel is a cut marker, not
     * a vertex reference (RPCS3 RSXThread.cpp:398); fetch_batches records
     * the n_verts position at each one and the STRIP/FAN expansion must
     * not bridge across a cut. */
    u32*    cuts; u32 n_cuts, cap_cuts;
} draw_ctx;

static draw_ctx dc;

static void dc_reset(void)
{
    dc.n_arr = dc.n_idx = dc.n_verts = dc.n_refs = 0;
    dc.n_source_refs = 0;
    dc.refs_remapped = 0;
    dc.n_packets = 0;
    dc.n_cuts = 0;
    dc.fetch_ok = 1;
    dc.inl = NULL; dc.inl_bytes = dc.inl_stride = 0;
}
static void push_vert(const vtx_t* v)
{
    if (dc.n_verts >= dc.cap_verts) {
        u32 nc = dc.cap_verts ? dc.cap_verts * 2 : 4096;
        vtx_t* nv = (vtx_t*)realloc(dc.verts, (size_t)nc * sizeof(vtx_t));
        if (!nv) { dc.fetch_ok = 0; return; }
        dc.verts = nv; dc.cap_verts = nc;
    }
    dc.verts[dc.n_verts++] = *v;
}

static void push_compact_ref(u32 vertex_id, u32 base_index)
{
    if (dc.n_refs >= dc.cap_refs) {
        const u32 next_capacity = dc.cap_refs ? dc.cap_refs * 2u : 4096u;
        rsx_vertex_ref* refs = (rsx_vertex_ref*)realloc(
            dc.refs, (size_t)next_capacity * sizeof(*refs));
        if (!refs) {
            dc.fetch_ok = 0;
            return;
        }
        dc.refs = refs;
        dc.cap_refs = next_capacity;
    }
    dc.refs[dc.n_refs].vertex_id = vertex_id;
    dc.refs[dc.n_refs].base_index = base_index;
    dc.n_refs++;
}

static int reserve_compact_vertices(u64 bytes)
{
    if (bytes <= dc.compact_capacity)
        return 1;
    if (bytes > SIZE_MAX)
        return 0;
    u64 next_capacity = dc.compact_capacity ? dc.compact_capacity : 1u << 20;
    while (next_capacity < bytes) {
        if (next_capacity > SIZE_MAX / 2u)
            return 0;
        next_capacity *= 2u;
    }
    u8* vertices = (u8*)realloc(
        dc.compact_verts, (size_t)next_capacity);
    if (!vertices)
        return 0;
    dc.compact_verts = vertices;
    dc.compact_capacity = next_capacity;
    return 1;
}

static int reserve_legacy_vertices(u32 count)
{
    if (count <= dc.cap_verts)
        return 1;
    u32 next_capacity = dc.cap_verts ? dc.cap_verts : 4096u;
    while (next_capacity < count) {
        if (next_capacity > UINT32_MAX / 2u)
            return 0;
        next_capacity *= 2u;
    }
    vtx_t* vertices = (vtx_t*)realloc(
        dc.verts, (size_t)next_capacity * sizeof(*vertices));
    if (!vertices)
        return 0;
    dc.verts = vertices;
    dc.cap_verts = next_capacity;
    return 1;
}

static float ld_be_f32(const u8* p)
{
    const u32 v = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                  ((u32)p[2] << 8) | (u32)p[3];
    float f;
    memcpy(&f, &v, 4);
    return f;
}

static float ld_be_f16(const u8* p)
{
    const u16 h = (u16)((p[0] << 8) | p[1]);
    const u32 sign = (u32)(h >> 15) << 31;
    const u32 exp = (h >> 10) & 0x1F;
    const u32 man = h & 0x3FF;
    u32 out;
    if (exp == 0)
        out = sign;
    else if (exp == 31)
        out = sign | 0x7F800000u | (man << 13);
    else
        out = sign | ((exp + 112) << 23) | (man << 13);
    float f;
    memcpy(&f, &out, 4);
    return f;
}

static int fetch_attr(u32 i, u32 base, u32 vertex_id, u32 base_index,
                      float out[4])
{
    rsx_dsp_vertex_attr a;
    rsx_dsp_get_vertex_attr(&g.rsx, i, &a);
    if (!a.type || !a.size) return 0;
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    const u32 elem_size = rsx_vertex_attrib_size(a.type, a.size);
    const u32 stride = a.stride ? a.stride : elem_size;
    const u32 divider_mask = rsx_dsp_reg(&g.rsx, 0x1FC0);
    if (a.frequency >= 2)
        g_ld_divider_fetches++;
    const u32 source_element = rsx_vertex_element_index(
        vertex_id, base_index, a.frequency,
        (divider_mask >> i) & 1u);
    const u8* p;
    if (dc.inl) {
        /* Inline vertices ignore the array offset and the data base: the
         * stream IS the array, packed at the declared stride. */
        const u64 at = (u64)source_element * dc.inl_stride + dc.inl_off[i];
        if (at + elem_size > dc.inl_bytes) return 0;
        p = dc.inl + at;
    } else {
        p = guest_ptr(
            a.location,
            rsx_dsp_resolve_vertex_offset(base, a.offset) + source_element * stride,
            elem_size);
    }
    if (!p) return 0;
    for (u32 c = 0; c < a.size && c < 4; c++) {
        switch (a.type) {
        case RSX_VTX_TYPE_FLOAT:
            out[c] = ld_be_f32(p + c * 4);
            break;
        case RSX_VTX_TYPE_HALF:
            out[c] = ld_be_f16(p + c * 2);
            break;
        case RSX_VTX_TYPE_UNORM8:
            out[c] = p[c] / 255.0f;
            break;
        case RSX_VTX_TYPE_UINT8:
            out[c] = (float)p[c];
            break;
        case RSX_VTX_TYPE_SNORM16: {
            const s16 v = (s16)((p[c * 2] << 8) | p[c * 2 + 1]);
            out[c] = rsx_s1_to_float(v);
            break;
        }
        case RSX_VTX_TYPE_SINT16: {
            const s16 v = (s16)((p[c * 2] << 8) | p[c * 2 + 1]);
            out[c] = (float)v;
            break;
        }
        case RSX_VTX_TYPE_CMP32: {
            const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) |
                          ((u32)p[2] << 8) | (u32)p[3];
            s32 x = (s32)(w & 0x7FF);          if (x & 0x400) x -= 0x800;
            s32 y = (s32)((w >> 11) & 0x7FF); if (y & 0x400) y -= 0x800;
            s32 z = (s32)((w >> 22) & 0x3FF); if (z & 0x200) z -= 0x400;
            out[0] = (float)x / 1023.0f;
            out[1] = (float)y / 1023.0f;
            out[2] = (float)z / 511.0f;
            out[3] = 1.0f;
            return 1;
        }
        default:
            return 0;
        }
    }
    return 1;
}

static void fetch_one(u32 base, u32 vertex_id, u32 base_index)
{
    vtx_t v;
    for (u32 i = 0; i < 16; i++) {
        rsx_dsp_vertex_attr a;
        rsx_dsp_get_vertex_attr(&g.rsx, i, &a);
        if (a.type && a.size &&
            fetch_attr(i, base, vertex_id, base_index, v.a[i])) continue;
        if (i == 0) { dc.fetch_ok = 0; return; }
        rsx_dsp_vertex_default(&g.rsx, i, v.a[i]);
        if (i == 3 && v.a[3][0] == 0 && v.a[3][1] == 0 && v.a[3][2] == 0 && v.a[3][3] == 1)
            v.a[3][0] = v.a[3][1] = v.a[3][2] = 1.0f;
    }
    push_vert(&v);
}

static void fetch_batches(void)
{
    const u32 base = rsx_dsp_vertex_data_base_offset(&g.rsx);
    for (u32 r = 0; r < dc.n_arr && dc.fetch_ok; r++)
        for (u32 i = 0; i < dc.arr[r].count && dc.fetch_ok; i++)
            fetch_one(base, dc.arr[r].first + i, 0);
    if (!dc.n_idx) return;
    const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    rsx_dsp_index_array ia; rsx_dsp_get_index_array(&g.rsx, &ia);
    /* Restart sentinel handling, same rule as the replay harness (RPCS3
     * RSXThread.cpp:398 "if (value == restart) continue" + rsx_methods.h
     * restart_index_enabled()/restart_index()): record a cut, never fetch
     * the phantom vertex. Kill-switch RSX_NO_RESTART shared with the
     * harness for byte-exact A/B. */
    static int s_no_restart = -1;
    if (s_no_restart < 0) s_no_restart = getenv("RSX_NO_RESTART") ? 1 : 0;
    const int restart_en = !s_no_restart && rsx_dsp_restart_index_enabled(&g.rsx, ia.is_u32);
    const u32 restart_val = rsx_dsp_restart_index(&g.rsx);
    for (u32 r = 0; r < dc.n_idx && dc.fetch_ok; r++)
        for (u32 i = 0; i < dc.idx[r].count && dc.fetch_ok; i++) {
            const u32 esz = ia.is_u32 ? 4 : 2;
            const u8* ip = guest_ptr(ia.location, ia.offset + (dc.idx[r].first + i) * esz, esz);
            if (!ip) { dc.fetch_ok = 0; return; }
            const u32 index = ia.is_u32
                ? (((u32)ip[0] << 24) | ((u32)ip[1] << 16) | ((u32)ip[2] << 8) | ip[3])
                : (u32)((ip[0] << 8) | ip[1]);
            if (restart_en && index == restart_val) {
                if (!rsx_restart_cut_push(&dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                                          dc.n_verts)) {
                    dc.fetch_ok = 0;
                    return;
                }
                continue;
            }
            fetch_one(base, index, base_index);
        }
}

static void fetch_batches_hoisted(
    const rsx_vertex_layout_plan* layout, int packed_payload)
{
    for (u32 batch = 0; batch < dc.n_arr && dc.fetch_ok; batch++)
        for (u32 i = 0; i < dc.arr[batch].count && dc.fetch_ok; i++)
            push_compact_ref(dc.arr[batch].first + i, 0);

    if (dc.n_idx && dc.fetch_ok) {
        const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
        rsx_dsp_index_array index_array;
        rsx_dsp_get_index_array(&g.rsx, &index_array);
        const u32 element_size = index_array.is_u32 ? 4u : 2u;
        static int no_restart = -1;
        if (no_restart < 0)
            no_restart = getenv("RSX_NO_RESTART") ? 1 : 0;
        const int restart_enabled =
            !no_restart &&
            rsx_dsp_restart_index_enabled(&g.rsx, index_array.is_u32);
        const u32 restart_value = rsx_dsp_restart_index(&g.rsx);

        for (u32 batch = 0; batch < dc.n_idx && dc.fetch_ok; batch++) {
            const u32 first = dc.idx[batch].first;
            const u32 count = dc.idx[batch].count;
            const u64 start64 =
                (u64)index_array.offset + (u64)first * element_size;
            const u64 bytes64 = (u64)count * element_size;
            const u8* contiguous = NULL;
            if (count && start64 <= UINT32_MAX &&
                bytes64 <= UINT32_MAX &&
                start64 + bytes64 <= 0x100000000ull) {
                contiguous = guest_ptr(
                    index_array.location, (u32)start64, (u32)bytes64);
            }
            for (u32 i = 0; i < count && dc.fetch_ok; i++) {
                const u32 source_offset =
                    index_array.offset + (first + i) * element_size;
                const u8* source = contiguous
                    ? contiguous + (size_t)i * element_size
                    : guest_ptr(
                        index_array.location, source_offset, element_size);
                if (!source) {
                    dc.fetch_ok = 0;
                    break;
                }
                const u32 index = index_array.is_u32
                    ? (((u32)source[0] << 24) |
                       ((u32)source[1] << 16) |
                       ((u32)source[2] << 8) | source[3])
                    : (u32)((source[0] << 8) | source[1]);
                if (restart_enabled && index == restart_value) {
                    if (!rsx_restart_cut_push(
                            &dc.cuts, &dc.n_cuts, &dc.cap_cuts,
                            dc.n_refs)) {
                        dc.fetch_ok = 0;
                        break;
                    }
                    continue;
                }
                push_compact_ref(index, base_index);
            }
        }
    }

    if (!dc.fetch_ok)
        return;
    dc.n_source_refs = dc.n_refs;
    if (packed_payload && dc.n_refs > 1) {
        u32 unique_refs = dc.n_refs;
        if (rsx_vertex_remap_build(
                &dc.ref_remap, dc.refs, dc.n_refs, &unique_refs)) {
            dc.refs_remapped = unique_refs < dc.n_refs;
            dc.n_refs = unique_refs;
        }
    }
    dc.layout = *layout;
    rsx_vertex_fetch_plan_init(
        &dc.fetch_plan, &g.rsx, layout,
        (rsx_vertex_guest_ptr_fn)g.guest_ptr, g.guest_user);
    rsx_vertex_fetch_plan_set_inline(&dc.fetch_plan, &g.rsx, dc.inl, dc.inl_bytes);
    rsx_vertex_fetch_plan_prepare(&dc.fetch_plan, dc.refs, dc.n_refs);
    for (u32 slot = 0; slot < layout->count; slot++) {
        const u32 attr = layout->attrs[slot];
        if (dc.fetch_plan.attr[attr].desc.frequency >= 2)
            g_ld_divider_fetches += dc.n_refs;
    }
    if (packed_payload) {
        const u64 required = (u64)dc.n_refs * layout->stride;
        if (!reserve_compact_vertices(required)) {
            dc.fetch_ok = 0;
            return;
        }
        /* Attribute-major loops (same bytes as rsx_vertex_fetch_one per
         * vertex, see tests/test_vertex_fetch_plan.c). */
        if (!rsx_vertex_fetch_many(&dc.fetch_plan, dc.refs, dc.n_refs,
                                   dc.compact_verts)) {
            dc.fetch_ok = 0;
            return;
        }
    } else {
        /*
         * H and M deliberately retain the complete legacy payload.  With an
         * all-attribute layout, slot order is register order, so the helper
         * writes exactly the original attribute*16 byte offsets.
         */
        if (!reserve_legacy_vertices(dc.n_refs)) {
            dc.fetch_ok = 0;
            return;
        }
        /* Legacy treats an absent ATTR0 as a failed group, even though other
         * absent attributes use their RSX current/default value. */
        if (dc.n_refs &&
            (!dc.fetch_plan.attr[0].desc.type ||
             !dc.fetch_plan.attr[0].desc.size)) {
            dc.fetch_ok = 0;
            return;
        }
        for (u32 i = 0; i < dc.n_refs; i++) {
            if (!rsx_vertex_fetch_one(
                    &dc.fetch_plan, &dc.refs[i],
                    (u8*)&dc.verts[i])) {
                dc.fetch_ok = 0;
                return;
            }
        }
    }
    dc.n_verts = dc.n_refs;
}

static const float* dc_vertex_attr(
    u32 vertex, u32 attr, float fallback[4])
{
    if (!ld_vertex_compact_payload())
        return dc.verts[vertex].a[attr];
    const s8 slot = dc.layout.slot_by_attr[attr];
    if (slot >= 0 && vertex < dc.n_verts)
        return (const float*)(
            dc.compact_verts + (u64)vertex * dc.layout.stride +
            (u32)slot * 16u);
    memcpy(fallback, dc.fetch_plan.attr[attr].default_value, 16);
    return fallback;
}

/* Diagnostic-only counterpart to dc_vertex_attr().  Compact rendering omits
 * attributes the active vertex program does not read, but the legacy replay
 * fingerprint contains all sixteen RSX attributes.  Re-fetch an omitted,
 * enabled attribute from the original guest reference so a CSV hash compares
 * the producer bytes rather than the two renderers' different upload layouts. */
static const float* dc_vertex_attr_canonical(
    u32 vertex, u32 attr, float fallback[4])
{
    if (!ld_vertex_compact_payload())
        return dc.verts[vertex].a[attr];
    const s8 slot = dc.layout.slot_by_attr[attr];
    if (slot >= 0 && vertex < dc.n_verts)
        return (const float*)(
            dc.compact_verts + (u64)vertex * dc.layout.stride +
            (u32)slot * 16u);

    const rsx_vertex_fetch_attr* fetch = &dc.fetch_plan.attr[attr];
    if (vertex < dc.n_verts && fetch->desc.type && fetch->desc.size &&
        fetch->elem_size) {
        const rsx_vertex_ref* ref = &dc.refs[vertex];
        const u32 element = rsx_vertex_element_index(
            ref->vertex_id, ref->base_index, fetch->desc.frequency,
            (dc.fetch_plan.divider_mask >> attr) & 1u);
        const u64 offset =
            (u64)rsx_dsp_resolve_vertex_offset(dc.fetch_plan.base_offset,
                                               fetch->desc.offset) +
            (u64)element * fetch->stride;
        if (offset <= UINT32_MAX) {
            const u8* source = guest_ptr(
                fetch->desc.location, (u32)offset, fetch->elem_size);
            if (source && rsx_vertex_decode_element(
                    fetch->desc.type, fetch->desc.size,
                    source, fallback))
                return fallback;
        }
    }
    memcpy(fallback, fetch->default_value, 16);
    return fallback;
}

/* primitive ids = raw NV4097 VERTEX_BEGIN_END arg (rsx_dispatch stores it raw;
 * matches the replay harness). These were off by one (4/5/6/7), which dropped
 * EVERY quad/triangle draw through the switch's default: return -> black. */
#define PRIM_TRIANGLES       5
#define PRIM_TRIANGLE_STRIP  6
#define PRIM_TRIANGLE_FAN    7
#define PRIM_QUADS           8

/* Live-draw activity counters (verification: is real geometry flowing, or only
 * clears?). Reported per presented frame in rsx_live_draw_present. */
/* DRAW_ARRAYS/DRAW_INDEX_ARRAY writes are packets. Multiple packets between a
 * single BEGIN/END are deliberately coalesced into one D3D12 DrawInstanced,
 * so comparing packet count directly with executed D3D draws was invalid.
 * Keep two independently balanced ledgers instead:
 *
 *   packets_seen = packets_queued + packets_movie + packets_queue_full
 *   groups_seen  = groups_executed + every group_drop_* outcome
 *
 * An END with no accepted packet is counted separately as groups_empty and is
 * not a render attempt. This makes every early return explicit. */
typedef struct ld_stats {
    unsigned long long packets_seen;
    unsigned long long packets_queued;
    unsigned long long packets_movie;
    unsigned long long packets_queue_full;
    unsigned long long groups_seen;
    unsigned long long groups_empty;
    unsigned long long groups_executed;
    unsigned long long group_drop_fetch;
    unsigned long long group_drop_degenerate;
    unsigned long long group_drop_primitive;
    unsigned long long group_drop_alloc;
    unsigned long long group_drop_pso;
    unsigned long long group_drop_ring;
    unsigned long long group_drop_surface;
    unsigned long long clears;
    unsigned long long clear_drop_surface;
    unsigned long long implicit_depth_clears;
} ld_stats;

static ld_stats g_ld_stats;

void rsx_live_draw_a010_probe_begin(void)
{
    if ((!getenv("RSX_A010_PROBE") &&
         !getenv("RSX_A010_SURFACE_DUMP")) || !g.ready)
        return;
    /*
     * Targeted surface readbacks submit and fence the open D3D12 list. When
     * surface capture alone is requested, defer that cost until AUTH confirms
     * that both the character palette and verified camera are synchronized.
     * Explicit RSX_A010_PROBE retains its scene-open diagnostic behavior.
     */
    if (!getenv("RSX_A010_PROBE") &&
        InterlockedCompareExchange(
            &g_yz_a010_reference_camera_active, 0, 0) == 0)
        return;
    if (g_yz_runtime_config.a010_start_reference) {
        /* Deterministic visual-verification camera derived from the shipped
         * cam_Came_000_002.cmt frame 612. Install it on the RSX thread as soon
         * as the a010 probe opens so a later blocked PPU scene update cannot
         * prevent the reference matrix from reaching the first world draws. */
        static const float reference_matrix_612[16] = {
             3.18890834f,   -0.000270011135f,  0.08452246f,   5.81511511f,
            -0.0102274104f,  5.65674844f,      0.403935942f, -18.5085361f,
             0.0264371686f,  0.0712562195f,   -0.997207931f,  9.99292802f,
             0.0264345249f,  0.0712490938f,   -0.99710821f,  10.0919287f,
        };
        static const float reference_matrix_874[16] = {
             6.80647601f,   -0.00327668415f,  0.611324803f, -36.9135075f,
             0.00523179535f, 12.1491076f,     0.00686819648f, -38.8146474f,
             0.0894642733f,  0.000524588748f,-0.996090306f, -11.7467763f,
             0.0894553268f,  0.000524536289f,-0.995990697f, -11.6456016f,
        };
        const float* reference_matrix =
            g_yz_runtime_config.a010_reference_874
                ? reference_matrix_874 : reference_matrix_612;
        rsx_live_draw_set_a010_camera_matrix(reference_matrix);
    }
    CreateDirectoryA("scratch\\a010_probe", NULL);
    g_ld_a010_probe_start_frame = g_ld_frames;
    g_ld_a010_probe_sample = 0;
    g_ld_a010_probe_touched = 0;
    InterlockedExchange(&g_ld_a010_world_ready, 0);
    InterlockedExchange(&g_ld_a010_probe_active, 1);
    fprintf(stderr,
            "[a010-probe] BEGIN live_frame=%u surfaces=%u packets=%llu groups=%llu\n",
            g_ld_frames, g.n_surfaces, g_ld_stats.packets_seen,
            g_ld_stats.groups_seen);
    fflush(stderr);
}

int rsx_live_draw_a010_probe_active(void)
{
    return InterlockedCompareExchange(&g_ld_a010_probe_active, 0, 0) != 0;
}

int rsx_live_draw_a010_world_ready(void)
{
    return InterlockedCompareExchange(&g_ld_a010_world_ready, 0, 0) != 0;
}

static unsigned long long ld_groups_accounted(void)
{
    return g_ld_stats.groups_executed + g_ld_stats.group_drop_fetch +
           g_ld_stats.group_drop_degenerate + g_ld_stats.group_drop_primitive +
           g_ld_stats.group_drop_alloc + g_ld_stats.group_drop_pso +
           g_ld_stats.group_drop_ring + g_ld_stats.group_drop_surface;
}

#if defined(YZ_PERF_PROFILE)
static double ld_profile_ticks_ms(u64 ticks)
{
    return g_ld_profile.qpc_frequency
        ? (double)ticks * 1000.0 / (double)g_ld_profile.qpc_frequency
        : 0.0;
}

static void ld_profile_present(u32 frame)
{
    const LONGLONG now = ld_profile_qpc();
    const double frame_ms = ld_profile_ticks_ms(
        (u64)(now - g_ld_profile.previous_present_qpc));
    const ld_profile_counts* total = &g_ld_profile.total;
    const ld_profile_counts* previous = &g_ld_profile.previous;
#define LD_PROFILE_DELTA(field) (total->field - previous->field)
    const u64 packets =
        g_ld_stats.packets_seen - g_ld_profile.previous_packets;
    const u64 groups =
        g_ld_stats.groups_seen - g_ld_profile.previous_groups;
    const u64 executed =
        g_ld_stats.groups_executed - g_ld_profile.previous_executed;
    const u64 evictions =
        g_ld_texture_cache_evictions - g_ld_profile.previous_evictions;
    const u64 refreshes =
        g_ld_vtex_refreshes - g_ld_profile.previous_refreshes;
    const u64 used_attribute_draws =
        LD_PROFILE_DELTA(used_attribute_draws);
    const double used_attribute_average = used_attribute_draws
        ? (double)LD_PROFILE_DELTA(used_attribute_sum) /
              (double)used_attribute_draws
        : 0.0;
    const int compile_free =
        LD_PROFILE_DELTA(vs_compile_calls) == 0 &&
        LD_PROFILE_DELTA(ps_compile_calls) == 0;
    g_ld_profile.measured_frames++;
    g_ld_profile.total_frame_ms += frame_ms;
    if (compile_free) {
        g_ld_profile.compile_free_frames++;
        g_ld_profile.compile_free_frame_ms += frame_ms;
    }
    /*
     * The two matched visual-validation windows are deliberately small.
     * Emit one aggregate line per presented frame there so an improvement
     * below the generic 250 ms slow-frame threshold remains measurable.
     * Scene identity is still established by the run driver's asset marker
     * and screenshots; these values are only run-local capture locators.
     */
    const int matched_window =
        (frame >= 2240u && frame <= 2300u) ||
        (frame >= 4800u && frame <= 4900u);
    const int emit =
        frame <= 16u || matched_window || (frame & 63u) == 0u ||
        frame_ms >= 250.0 ||
        LD_PROFILE_DELTA(pso_misses) != 0 ||
        LD_PROFILE_DELTA(pso_full) != 0 ||
        LD_PROFILE_DELTA(flush_reason[LD_FLUSH_VERTEX_RING]) != 0 ||
        LD_PROFILE_DELTA(flush_reason[LD_FLUSH_RETIRE_QUEUE]) != 0 ||
        LD_PROFILE_DELTA(
            flush_reason[LD_FLUSH_PIXEL_CONSTANT_RING]) != 0 ||
        LD_PROFILE_DELTA(ps_constant_capacity_failures) != 0;

    if (emit) {
        DXGI_QUERY_VIDEO_MEMORY_INFO memory = {0};
        if (g_ld_profile.adapter)
            g_ld_profile.adapter->lpVtbl->QueryVideoMemoryInfo(
                g_ld_profile.adapter, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
                &memory);
        fprintf(stderr,
                "[rsx-perf] frame=%u dt_ms=%.3f "
                "pso{look=%llu hit=%llu miss=%llu miss_total=%llu "
                "probes=%llu full=%llu cached=%u capacity=%u mem_kb=%.1f} "
                "reject{requests=%llu unique=%u "
                "world=%llu/%u character=%llu/%u "
                "ui=%llu/%u other=%llu/%u} "
                "hlsl{vs_lookup=%llu vs_hit=%llu vs_compile=%llu "
                "vs_new=%llu vs_unique=%u ps_lookup=%llu ps_hit=%llu "
                "ps_compile=%llu ps_new=%llu ps_unique=%u} "
                "time_ms{decompile=%.3f vs_compile=%.3f ps_compile=%.3f "
                "create_pso=%.3f flush=%.3f fence=%.3f draw_cpu=%.3f} "
                "vertex{path=%s used_avg=%.3f used_draws=%llu used_max=%u "
                "legacy_mb=%.3f actual_mb=%.3f fetch_pack_ms=%.3f} "
                "vb_sync{flushes=%llu flush_ms=%.3f wait_ms=%.3f} "
                "frame{compile_free=%u} "
                "draw{packets=%llu groups=%llu exec=%llu "
                "input_v=%llu expanded_v=%llu vb_mb=%.3f} "
                "flush{present=%llu ref=%llu vb=%llu retire=%llu "
                "movie=%llu movie_present=%llu readback=%llu} "
                "tex{cached=%u evict=%llu refresh=%llu upload_mb=%.3f "
                "decode=%llu decode_ms=%.3f upload_hi_mb=%.3f "
                "retired_hi=%u} "
                "rings{vb_hi_mb=%.3f upload_total_hi_mb=%.3f "
                "vb_total_hi_mb=%.3f retired_total_hi=%u} "
                "vram{usage_mb=%.1f budget_mb=%.1f reservation_mb=%.1f}\n",
                frame, frame_ms,
                (unsigned long long)LD_PROFILE_DELTA(pso_lookups),
                (unsigned long long)LD_PROFILE_DELTA(pso_hits),
                (unsigned long long)LD_PROFILE_DELTA(pso_misses),
                (unsigned long long)total->pso_misses,
                (unsigned long long)LD_PROFILE_DELTA(pso_probes),
                (unsigned long long)LD_PROFILE_DELTA(pso_full),
                g.n_psos,
                MAX_PSOS,
                (double)sizeof(g.psos) / 1024.0,
                (unsigned long long)total->pso_full,
                g_ld_profile.n_rejected_pso_keys,
                (unsigned long long)
                    g_ld_profile.rejected_pso_requests[LD_REJECT_WORLD],
                g_ld_profile.rejected_pso_unique[LD_REJECT_WORLD],
                (unsigned long long)
                    g_ld_profile.rejected_pso_requests[LD_REJECT_CHARACTER],
                g_ld_profile.rejected_pso_unique[LD_REJECT_CHARACTER],
                (unsigned long long)
                    g_ld_profile.rejected_pso_requests[LD_REJECT_UI],
                g_ld_profile.rejected_pso_unique[LD_REJECT_UI],
                (unsigned long long)
                    g_ld_profile.rejected_pso_requests[LD_REJECT_OTHER],
                g_ld_profile.rejected_pso_unique[LD_REJECT_OTHER],
                (unsigned long long)LD_PROFILE_DELTA(vs_blob_lookups),
                (unsigned long long)LD_PROFILE_DELTA(vs_blob_hits),
                (unsigned long long)LD_PROFILE_DELTA(vs_compile_calls),
                (unsigned long long)LD_PROFILE_DELTA(vs_unique),
                g_ld_profile.n_vs_hashes,
                (unsigned long long)LD_PROFILE_DELTA(ps_blob_lookups),
                (unsigned long long)LD_PROFILE_DELTA(ps_blob_hits),
                (unsigned long long)LD_PROFILE_DELTA(ps_compile_calls),
                (unsigned long long)LD_PROFILE_DELTA(ps_unique),
                g_ld_profile.n_ps_hashes,
                ld_profile_ticks_ms(LD_PROFILE_DELTA(decompile_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(vs_compile_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(ps_compile_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(create_pso_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(flush_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(fence_wait_qpc)),
                ld_profile_ticks_ms(LD_PROFILE_DELTA(sink_end_qpc)),
                ld_vertex_mode_name(),
                used_attribute_average,
                (unsigned long long)used_attribute_draws,
                g_ld_profile.frame_used_attribute_max,
                (double)LD_PROFILE_DELTA(legacy_vertex_upload_bytes) /
                    (1024.0 * 1024.0),
                (double)LD_PROFILE_DELTA(vertex_upload_bytes) /
                    (1024.0 * 1024.0),
                ld_profile_ticks_ms(
                    LD_PROFILE_DELTA(vertex_fetch_pack_qpc)),
                (unsigned long long)
                    LD_PROFILE_DELTA(
                        flush_reason[LD_FLUSH_VERTEX_RING]),
                ld_profile_ticks_ms(
                    LD_PROFILE_DELTA(
                        flush_reason_qpc[LD_FLUSH_VERTEX_RING])),
                ld_profile_ticks_ms(
                    LD_PROFILE_DELTA(
                        fence_reason_qpc[LD_FLUSH_VERTEX_RING])),
                compile_free ? 1u : 0u,
                (unsigned long long)packets,
                (unsigned long long)groups,
                (unsigned long long)executed,
                (unsigned long long)LD_PROFILE_DELTA(input_vertices),
                (unsigned long long)LD_PROFILE_DELTA(expanded_vertices),
                (double)LD_PROFILE_DELTA(vertex_upload_bytes) /
                    (1024.0 * 1024.0),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_PRESENT]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_GUEST_REFERENCE]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_VERTEX_RING]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_RETIRE_QUEUE]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_MOVIE]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_MOVIE_PRESENT]),
                (unsigned long long)
                    LD_PROFILE_DELTA(flush_reason[LD_FLUSH_READBACK]),
                g.n_textures,
                (unsigned long long)evictions,
                (unsigned long long)refreshes,
                (double)LD_PROFILE_DELTA(texture_upload_bytes) /
                    (1024.0 * 1024.0),
                (unsigned long long)
                    LD_PROFILE_DELTA(texture_decode_calls),
                ld_profile_ticks_ms(
                    LD_PROFILE_DELTA(texture_decode_qpc)),
                (double)g_ld_profile.frame_upload_high /
                    (1024.0 * 1024.0),
                g_ld_profile.frame_retired_high,
                (double)g_ld_profile.frame_vb_high /
                    (1024.0 * 1024.0),
                (double)g_ld_profile.total_upload_high /
                    (1024.0 * 1024.0),
                (double)g_ld_profile.total_vb_high /
                    (1024.0 * 1024.0),
                g_ld_profile.total_retired_high,
                (double)memory.CurrentUsage / (1024.0 * 1024.0),
                (double)memory.Budget / (1024.0 * 1024.0),
                (double)memory.CurrentReservation / (1024.0 * 1024.0));
        fprintf(stderr,
                "[shader-cache-perf] frame=%u "
                "vs{count=%u capacity=%u lookups=%llu hits=%llu "
                "misses=%llu inserts=%llu full_rejects=%llu "
                "compile_calls=%llu lookup_ms=%.3f compile_ms=%.3f "
                "post2048_distinct=%llu post2048_repeats=%llu "
                "source_bytes=%llu blob_bytes=%llu} "
                "ps{count=%u capacity=%u lookups=%llu hits=%llu "
                "misses=%llu inserts=%llu full_rejects=%llu "
                "compile_calls=%llu lookup_ms=%.3f compile_ms=%.3f "
                "post2048_distinct=%llu post2048_repeats=%llu "
                "source_bytes=%llu blob_bytes=%llu}\n",
                frame,
                g.vs_blobs.count, MAX_SHADER_BLOBS,
                (unsigned long long)total->vs_blob_lookups,
                (unsigned long long)total->vs_blob_hits,
                (unsigned long long)total->vs_blob_misses,
                (unsigned long long)total->vs_blob_inserts,
                (unsigned long long)total->vs_blob_full_rejects,
                (unsigned long long)total->vs_compile_calls,
                ld_profile_ticks_ms(total->vs_blob_lookup_qpc),
                ld_profile_ticks_ms(total->vs_compile_qpc),
                (unsigned long long)total->vs_post_boundary_distinct,
                (unsigned long long)total->vs_post_boundary_repeats,
                (unsigned long long)g.vs_blobs.retained_source_bytes,
                (unsigned long long)g.vs_blobs.retained_blob_bytes,
                g.ps_blobs.count, MAX_SHADER_BLOBS,
                (unsigned long long)total->ps_blob_lookups,
                (unsigned long long)total->ps_blob_hits,
                (unsigned long long)total->ps_blob_misses,
                (unsigned long long)total->ps_blob_inserts,
                (unsigned long long)total->ps_blob_full_rejects,
                (unsigned long long)total->ps_compile_calls,
                ld_profile_ticks_ms(total->ps_blob_lookup_qpc),
                ld_profile_ticks_ms(total->ps_compile_qpc),
                (unsigned long long)total->ps_post_boundary_distinct,
                (unsigned long long)total->ps_post_boundary_repeats,
                 (unsigned long long)g.ps_blobs.retained_source_bytes,
                 (unsigned long long)g.ps_blobs.retained_blob_bytes);
        const u32 collapsed_by_constants =
            g_ld_profile.n_ps_constant_specialized_hashes >=
                    g_ld_profile.n_ps_canonical_hashes
                ? g_ld_profile.n_ps_constant_specialized_hashes -
                      g_ld_profile.n_ps_canonical_hashes
                : 0;
        const u32 collapsed_by_alpha =
            g_ld_profile.n_ps_exact_source_hashes >=
                    g_ld_profile.n_ps_constant_specialized_hashes
                ? g_ld_profile.n_ps_exact_source_hashes -
                      g_ld_profile.n_ps_constant_specialized_hashes
                : 0;
        fprintf(
            stderr,
            "[fp-constant-perf] frame=%u mode=%s "
            "variants{exact_source=%u constant_specialized=%u "
            "canonical=%u collapsed_constants=%u collapsed_alpha=%u "
            "tracking_overflow=%llu} "
            "cb{allocations=%llu upload_bytes=%llu upload_ms=%.3f "
            "ring_used=%u ring_capacity=%u capacity_failures=%llu "
            "flushes=%llu flush_ms=%.3f wait_ms=%.3f}\n",
            frame, ld_fp_constant_mode_name(),
            g_ld_profile.n_ps_exact_source_hashes,
            g_ld_profile.n_ps_constant_specialized_hashes,
            g_ld_profile.n_ps_canonical_hashes,
            collapsed_by_constants, collapsed_by_alpha,
            (unsigned long long)
                g_ld_profile.ps_variant_tracking_overflow,
            (unsigned long long)
                LD_PROFILE_DELTA(ps_constant_allocations),
            (unsigned long long)
                LD_PROFILE_DELTA(ps_constant_upload_bytes),
            ld_profile_ticks_ms(
                LD_PROFILE_DELTA(ps_constant_upload_qpc)),
            g.ps_cb_used, PS_CB_RING_BYTES,
            (unsigned long long)
                LD_PROFILE_DELTA(ps_constant_capacity_failures),
            (unsigned long long)LD_PROFILE_DELTA(
                flush_reason[LD_FLUSH_PIXEL_CONSTANT_RING]),
            ld_profile_ticks_ms(LD_PROFILE_DELTA(
                flush_reason_qpc[LD_FLUSH_PIXEL_CONSTANT_RING])),
            ld_profile_ticks_ms(LD_PROFILE_DELTA(
                fence_reason_qpc[LD_FLUSH_PIXEL_CONSTANT_RING])));
        fflush(stderr);
    }

    g_ld_profile.previous = g_ld_profile.total;
    g_ld_profile.previous_packets = g_ld_stats.packets_seen;
    g_ld_profile.previous_groups = g_ld_stats.groups_seen;
    g_ld_profile.previous_executed = g_ld_stats.groups_executed;
    g_ld_profile.previous_evictions = g_ld_texture_cache_evictions;
    g_ld_profile.previous_refreshes = g_ld_vtex_refreshes;
    g_ld_profile.previous_present_qpc = now;
    g_ld_profile.frame_upload_high = 0;
    g_ld_profile.frame_vb_high = 0;
    g_ld_profile.frame_retired_high = 0;
    g_ld_profile.frame_used_attribute_max = 0;
#undef LD_PROFILE_DELTA
}
#endif

static int ld_target_trace_enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("RSX_TARGET_TRACE") ? 1 : 0;
    return enabled;
}

static void ld_trace_target(const char* event, u32 target, u32 mask)
{
    if (!ld_target_trace_enabled()) return;
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);
    fprintf(stderr,
            "[rsx-target] frame=%u event=%s target=%u loc=%u off=0x%08X "
            "fmt=0x%X pitch=%u clip=%u,%u+%ux%u mask=0x%02X\n",
            g_ld_frames, event, target, sf.color_location[0], sf.color_offset[0],
            sf.color_format, sf.color_pitch[0], sf.clip_x, sf.clip_y,
            sf.clip_w, sf.clip_h, mask);
}

/* Movie mode: while a host-decoded movie owns the window
 * (rsx_live_draw_present_rgba), do not make the default boot process the
 * guest's otherwise invisible RSX stream.  That experiment materially changes
 * CRI/movie handoff scheduling and regressed the proven title/menu path.
 * RSX_MOVIE_TRACK keeps the state-tracking experiment available for a
 * focused post-movie A/B once the transition itself is deterministic. */
static volatile int g_ld_movie_mode = 0;
static int g_ld_movie_track_rsx = -1;
static int g_ld_movie_composite_ui = -1;

#if defined(YZ_PERF_PROFILE)
static int ld_vp_has_indexed_constants(const u8* ucode, u32 instrs)
{
    for (u32 i = 0; i < instrs; i++) {
        const u8* p = ucode + i * 16u + 12u;
        const u32 d3 = (u32)p[0] | ((u32)p[1] << 8) |
                       ((u32)p[2] << 16) | ((u32)p[3] << 24);
        if ((d3 >> 1) & 1u)
            return 1;
    }
    return 0;
}

static ld_reject_class ld_classify_rejected_pso(u32 target)
{
    const u32 start = g_ld_current_pso.vp_start;
    const u8* vp_uc = start < RSX_DSP_VP_INSTR
        ? (const u8*)(g.rsx.vp + start * 4)
        : NULL;
    if (vp_uc && ld_vp_has_indexed_constants(
            vp_uc, g_ld_current_pso.vp_instrs))
        return LD_REJECT_CHARACTER;

    render_state_t rs;
    decode_render_state(&rs);
    if (target < g.n_surfaces) {
        const surface_t* surface = &g.surfaces[target];
        int scanout = 0;
        for (u32 i = 0; i < 8; i++) {
            const display_buffer_t* display = &g.display_buffers[i];
            if (display->valid &&
                display->location == surface->location &&
                display->offset == surface->offset) {
                scanout = 1;
                break;
            }
        }
        if (scanout && !rs.depth_test && rs.blend_enable)
            return LD_REJECT_UI;
        if (rs.depth_test ||
            surface->offset == 0x00E40000u ||
            surface->offset == 0x01800000u)
            return LD_REJECT_WORLD;
    }
    return LD_REJECT_OTHER;
}

static void ld_profile_note_rejected_pso(void)
{
    if (!g_ld_current_pso.valid || g.n_psos < MAX_PSOS)
        return;

    rsx_dsp_surface rsx_surface;
    rsx_dsp_get_surface(&g.rsx, &rsx_surface);
    u32 target = LD_INVALID_SURFACE;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        if (g.surfaces[i].location == rsx_surface.color_location[0] &&
            g.surfaces[i].offset == rsx_surface.color_offset[0]) {
            target = i;
            break;
        }
    }
    const ld_reject_class draw_class = ld_classify_rejected_pso(target);
    const u8 class_bit = (u8)(1u << (u32)draw_class);
    g_ld_profile.rejected_pso_requests[draw_class]++;

    u32 key_index = g_ld_profile.n_rejected_pso_keys;
    for (u32 i = 0; i < g_ld_profile.n_rejected_pso_keys; i++) {
        if (g_ld_profile.rejected_pso_keys[i] ==
            g_ld_current_pso.key) {
            key_index = i;
            break;
        }
    }
    if (key_index == g_ld_profile.n_rejected_pso_keys) {
        if (key_index >= MAX_REJECTED_PSO_KEYS)
            return;
        g_ld_profile.rejected_pso_keys[key_index] =
            g_ld_current_pso.key;
        g_ld_profile.rejected_pso_class_masks[key_index] = 0;
        g_ld_profile.n_rejected_pso_keys++;
    }
    if (!(g_ld_profile.rejected_pso_class_masks[key_index] & class_bit)) {
        g_ld_profile.rejected_pso_class_masks[key_index] |= class_bit;
        g_ld_profile.rejected_pso_unique[draw_class]++;
    }

    if (!g_ld_profile.first_pso_full_frame) {
        g_ld_profile.first_pso_full_frame = g_ld_frames;
        const u32 surface_offset = target < g.n_surfaces
            ? g.surfaces[target].offset
            : 0;
        fprintf(stderr,
                "[pso-capacity] reached count=%u capacity=%u "
                "movie=%d orphanage_world_ready=%d "
                "first_rejected_key=%016llx class=%u "
                "surface=0x%08X frame_locator=%u\n",
                g.n_psos, MAX_PSOS, g_ld_movie_mode,
                InterlockedCompareExchange(
                    &g_ld_a010_world_ready, 0, 0) != 0,
                (unsigned long long)g_ld_current_pso.key,
                (u32)draw_class, surface_offset, g_ld_frames);
        fflush(stderr);
    }
}
#endif

static int ld_movie_composite_ui_enabled(void)
{
    if (g_ld_movie_composite_ui < 0)
        g_ld_movie_composite_ui = getenv("RSX_MOVIE_COMPOSITE_UI") ? 1 : 0;
    return g_ld_movie_composite_ui;
}

static void ld_movie_reset_rings(void)
{
    g.vb_used = 0;
    g.ib_used = 0;
    g.cb_used = 0;
    g.ps_cb_used = 0;
    g.srv_ring_used = 0;
    g.smp_ring_used = 0;
    g.depth_cleared = 0;
}

static int ld_movie_overlay_ensure(void)
{
    if (g.movie_upload && g.movie_upload_mapped &&
        g.movie_overlay_readback && g.movie_overlay_rgba &&
        g.movie_overlay_mask)
        return 1;

    g.movie_overlay_pitch = (g.width * 4 + 255) & ~255u;
    const UINT64 rb_size = (UINT64)g.movie_overlay_pitch * g.height;
    D3D12_HEAP_PROPERTIES hp = {0};
    D3D12_RESOURCE_DESC bd = {0};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = rb_size;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&g.movie_overlay_readback))) {
        fprintf(stderr, "[movie-ui] readback allocation failed\n");
        return 0;
    }
    g.movie_overlay_rgba = (u8*)malloc((size_t)g.width * g.height * 4);
    g.movie_overlay_mask = (u8*)malloc((size_t)g.width * g.height);
    if (!g.movie_overlay_rgba || !g.movie_overlay_mask) {
        free(g.movie_overlay_rgba);
        free(g.movie_overlay_mask);
        g.movie_overlay_rgba = NULL;
        g.movie_overlay_mask = NULL;
        g.movie_overlay_readback->lpVtbl->Release(g.movie_overlay_readback);
        g.movie_overlay_readback = NULL;
        fprintf(stderr, "[movie-ui] CPU overlay allocation failed\n");
        return 0;
    }

    /* Do not reuse the general guest upload ring for host frames. Guest draw
     * commands recorded between flips can still reference that memory; a
     * dedicated upload buffer lets host presentation append to the same
     * command list without a second fence/wait on every movie frame. */
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(
            g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&g.movie_upload))) {
        free(g.movie_overlay_rgba);
        free(g.movie_overlay_mask);
        g.movie_overlay_rgba = NULL;
        g.movie_overlay_mask = NULL;
        g.movie_overlay_readback->lpVtbl->Release(g.movie_overlay_readback);
        g.movie_overlay_readback = NULL;
        fprintf(stderr, "[movie-ui] host upload allocation failed\n");
        return 0;
    }
    D3D12_RANGE no_read = {0, 0};
    if (FAILED(g.movie_upload->lpVtbl->Map(
            g.movie_upload, 0, &no_read, (void**)&g.movie_upload_mapped))) {
        g.movie_upload->lpVtbl->Release(g.movie_upload);
        g.movie_upload = NULL;
        free(g.movie_overlay_rgba);
        free(g.movie_overlay_mask);
        g.movie_overlay_rgba = NULL;
        g.movie_overlay_mask = NULL;
        g.movie_overlay_readback->lpVtbl->Release(g.movie_overlay_readback);
        g.movie_overlay_readback = NULL;
        fprintf(stderr, "[movie-ui] host upload map failed\n");
        return 0;
    }
    return 1;
}

/* Start movies from a known transparent guest surface. This removes the stale
 * pre-movie frame before the game begins drawing captions, while leaving the
 * swap chain entirely owned by the 30 Hz host presenter. */
static void ld_movie_overlay_begin(void)
{
    g.movie_overlay_valid = 0;
    g.movie_overlay_frames = 0;
    if (!ld_movie_overlay_ensure()) return;

    ld_flush(LD_FLUSH_MOVIE);
    const float transparent[4] = {0, 0, 0, 0};
    for (u32 i = 0; i < g.n_surfaces; i++) {
        g.list->lpVtbl->ClearRenderTargetView(
            g.list, rtv_handle(LD_SWAP_BUFFERS + i), transparent, 0, NULL);
        ld_surface_note_write(i, LD_SURFACE_WRITE_OTHER);
    }
    if (g.n_surfaces) ld_flush(LD_FLUSH_MOVIE);
    ld_movie_reset_rings();
    fprintf(stderr, "[movie-ui] compositor armed (%ux%u, %u guest surfaces)\n",
            g.width, g.height, g.n_surfaces);
    fflush(stderr);
}

/* Capture the guest's latest offscreen result without presenting it. The
 * guest target is not a true transparent overlay: depending on the auth
 * sequence it can contain black, a fade, or a complete rendered scene.
 * Extract only low-saturation bright glyphs from the subtitle-safe lower band
 * and synthesize a small dark outline. The decoded movie therefore remains the
 * background even when the guest rendered an opaque full-screen image. */
static void ld_movie_capture_overlay(void)
{
    if (!ld_movie_overlay_ensure()) return;
    const u32 target = current_surface();
    if (target == LD_INVALID_SURFACE || g.surfaces[target].sq != 4 ||   /* fix 74: footprint is guest-sized */
        g.surfaces[target].w != g.width || g.surfaces[target].h != g.height) {
        g.movie_overlay_valid = 0;
        return;
    }
    ID3D12Resource* rt = g.surfaces[target].tex;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = g.movie_overlay_readback;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = g.width;
    dst.PlacedFootprint.Footprint.Height = g.height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = g.movie_overlay_pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    ld_flush(LD_FLUSH_MOVIE);

    const SIZE_T rb_size = (SIZE_T)g.movie_overlay_pitch * g.height;
    u8* mapped = NULL;
    D3D12_RANGE rr = {0, rb_size};
    if (FAILED(g.movie_overlay_readback->lpVtbl->Map(
            g.movie_overlay_readback, 0, &rr, (void**)&mapped))) {
        g.movie_overlay_valid = 0;
        return;
    }
    for (u32 y = 0; y < g.height; y++)
        memcpy(g.movie_overlay_rgba + (size_t)y * g.width * 4,
               mapped + (size_t)y * g.movie_overlay_pitch,
               (size_t)g.width * 4);
    D3D12_RANGE wr = {0, 0};
    g.movie_overlay_readback->lpVtbl->Unmap(
        g.movie_overlay_readback, 0, &wr);

    const u64 total = (u64)g.width * g.height;
    const u32 band_y0 = g.height * 52 / 100;
    const u32 band_y1 = g.height * 96 / 100;
    const u32 band_x0 = g.width * 5 / 100;
    const u32 band_x1 = g.width * 95 / 100;
    const u64 band_pixels =
        (u64)(band_y1 - band_y0) * (band_x1 - band_x0);
    u64 glyph_pixels = 0;
    memset(g.movie_overlay_mask, 0, (size_t)total);

    for (u32 y = band_y0; y < band_y1; y++) {
        for (u32 x = band_x0; x < band_x1; x++) {
            const u64 i = (u64)y * g.width + x;
            const u8* p = g.movie_overlay_rgba + i * 4;
            const int hi = p[0] > p[1]
                ? (p[0] > p[2] ? p[0] : p[2])
                : (p[1] > p[2] ? p[1] : p[2]);
            const int lo = p[0] < p[1]
                ? (p[0] < p[2] ? p[0] : p[2])
                : (p[1] < p[2] ? p[1] : p[2]);
            if (hi < 145 || hi - lo > 52)
                continue;
            int coverage = (hi - 96) * 255 / 159;
            if (coverage < 64) coverage = 64;
            if (coverage > 255) coverage = 255;
            g.movie_overlay_mask[i] = (u8)coverage;
            glyph_pixels++;
        }
    }

    /* A value of 1 denotes the synthetic outline; 64..255 are glyph
     * coverage. Work from a copy condition (>=64) so dilation does not grow
     * recursively. */
    if (glyph_pixels >= 8 && glyph_pixels < band_pixels / 6) {
        for (u32 y = band_y0; y < band_y1; y++) {
            for (u32 x = band_x0; x < band_x1; x++) {
                const u64 i = (u64)y * g.width + x;
                if (g.movie_overlay_mask[i] < 64)
                    continue;
                const u32 ya = y > 1 ? y - 2 : 0;
                const u32 yb = y + 2 < g.height ? y + 2 : g.height - 1;
                const u32 xa = x > 1 ? x - 2 : 0;
                const u32 xb = x + 2 < g.width ? x + 2 : g.width - 1;
                for (u32 oy = ya; oy <= yb; oy++)
                    for (u32 ox = xa; ox <= xb; ox++) {
                        u8* m = &g.movie_overlay_mask[(u64)oy * g.width + ox];
                        if (!*m) *m = 1;
                    }
            }
        }
    }
    g.movie_overlay_valid =
        glyph_pixels >= 8 && glyph_pixels < band_pixels / 6;
    g.movie_overlay_frames++;
    if (g.movie_overlay_frames <= 16 ||
        (g.movie_overlay_frames & 63) == 0 ||
        (!g.movie_overlay_valid && glyph_pixels)) {
        fprintf(stderr,
                "[movie-ui] overlay=%llu glyphs=%llu/%llu %s\n",
                (unsigned long long)g.movie_overlay_frames,
                (unsigned long long)glyph_pixels,
                (unsigned long long)band_pixels,
                g.movie_overlay_valid ? "accepted" : "rejected");
        fflush(stderr);
    }

    /* A guest flip still marks a new texture-generation boundary even though
     * the guest surface is not sent to the swap chain. */
    g_ld_frames++;
    ld_movie_reset_rings();
}

static void sink_begin(void* u, const rsx_dispatch* r, u32 prim) { (void)u; (void)r; (void)prim; dc_reset(); }
static void sink_draw_arrays(void* u, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)u; (void)r; g_ld_stats.packets_seen++;
    if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) {
        g_ld_stats.packets_movie++;
        return;
    }
    dc.n_packets++;
    if (dc.n_arr >= DC_MAX_BATCHES) { g_ld_stats.packets_queue_full++; return; }
    dc.arr[dc.n_arr].first = first; dc.arr[dc.n_arr].count = count; dc.n_arr++;
    g_ld_stats.packets_queued++;
}
/* INLINE_ARRAY arrives as one finished stream instead of a (first, count)
 * range, so plan the layout here -- offsets and stride come from the VTXFMT
 * declaration -- and queue it as an ordinary consecutive batch. Everything
 * downstream (topology, textures, PSO, upload) is then identical to a draw
 * out of a vertex array, because by then it IS one. */
static void sink_inline_array(void* u, const rsx_dispatch* r,
                              const u8* data, u32 bytes)
{
    (void)u; (void)r;
    g_ld_stats.packets_seen++;
    if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) {
        g_ld_stats.packets_movie++;
        return;
    }

    const u32 stride = rsx_vertex_inline_layout(&g.rsx, dc.inl_off);
    if (!stride || bytes < stride) { g_ld_stats.packets_queue_full++; return; }

    dc.inl = data; dc.inl_bytes = bytes; dc.inl_stride = stride;
    dc.n_packets++;
    if (dc.n_arr >= DC_MAX_BATCHES) { g_ld_stats.packets_queue_full++; return; }
    dc.arr[dc.n_arr].first = 0; dc.arr[dc.n_arr].count = bytes / stride;
    dc.n_arr++;
    g_ld_stats.packets_queued++;
}

static void sink_draw_index(void* u, const rsx_dispatch* r, u32 first, u32 count)
{
    (void)u; (void)r; g_ld_stats.packets_seen++;
    if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) {
        g_ld_stats.packets_movie++;
        return;
    }
    dc.n_packets++;
    if (dc.n_idx >= DC_MAX_BATCHES) { g_ld_stats.packets_queue_full++; return; }
    dc.idx[dc.n_idx].first = first; dc.idx[dc.n_idx].count = count; dc.n_idx++;
    g_ld_stats.packets_queued++;
}

void rsx_live_draw_set_a010_camera_matrix(const float* matrix16)
{
    if (!matrix16) {
        InterlockedExchange(&g_ld_a010_camera_ready, 0);
        return;
    }
    memcpy(g_ld_a010_camera_bits, matrix16, sizeof(g_ld_a010_camera_bits));
    MemoryBarrier();
    InterlockedExchange(&g_ld_a010_camera_ready, 1);
}

/* Hash the same pre-cubemap/pre-VTF PSO inputs used by the reference replay's
 * RSX_DRAW_CSV.  Keeping this legacy key lets a live draw be matched directly
 * to the known-good a010 capture even though the current live PSO key contains
 * additional feature masks. */
static u64 live_legacy_pso_key(void)
{
    const u32 start = rsx_dsp_vp_start(&g.rsx);
    if (start >= RSX_DSP_VP_INSTR)
        return 0;
    const u8* vp_uc = (const u8*)(g.rsx.vp + start * 4);
    const u32 vp_instrs = rsx_vp_program_size_instrs(
        vp_uc, (RSX_DSP_VP_INSTR - start) * 16);
    if (!vp_instrs)
        return 0;

    u32 fp_loc = 0;
    const u32 fp_off = rsx_dsp_fragment_program(&g.rsx, &fp_loc);
    const u8* fp_uc = guest_ptr(fp_loc, fp_off, 16);
    if (!fp_uc)
        return 0;
    const u32 fp_size = rsx_fp_program_size(fp_uc, 0x10000);
    if (!fp_size)
        return 0;
    fp_uc = guest_ptr(fp_loc, fp_off, fp_size);
    if (!fp_uc)
        return 0;

    u64 key = fnv1a(vp_uc, vp_instrs * 16, 1469598103934665603ull);
    key = fnv1a(fp_uc, fp_size, key);
    const u32 fp_ctrl_key = rsx_dsp_shader_control(&g.rsx) & 0x4Eu;
    key = fnv1a(&fp_ctrl_key, sizeof(fp_ctrl_key), key);
    render_state_t rs;
    decode_render_state(&rs);
    return fnv1a(&rs, sizeof(rs), key);
}

/* Hash the canonical sixteen-attribute vertex stream in source occurrence
 * order.  Compact mode may deduplicate the uploaded payload, so hashing its
 * packed bytes directly is not comparable with the legacy replay renderer.
 * Re-expanding through the remap and applying the RSX defaults produces the
 * same vtx_t byte stream on both paths and places the producer/consumer
 * boundary immediately after guest-memory vertex decoding. */
static u64 live_decoded_vertex_hash(u64 attr_hash[16])
{
    u64 hash = 1469598103934665603ull;
    for (u32 attr = 0; attr < 16; attr++)
        attr_hash[attr] = 1469598103934665603ull;
    const u32 count = dc.n_source_refs ? dc.n_source_refs : dc.n_verts;
    for (u32 occurrence = 0; occurrence < count; occurrence++) {
        const u32 vertex = dc.refs_remapped
            ? rsx_vertex_remap_index(&dc.ref_remap, occurrence)
            : occurrence;
        for (u32 attr = 0; attr < 16; attr++) {
            float fallback[4];
            const float* value =
                dc_vertex_attr_canonical(vertex, attr, fallback);
            hash = fnv1a(value, 16u, hash);
            attr_hash[attr] = fnv1a(value, 16u, attr_hash[attr]);
        }
    }
    return hash;
}

/* RSX_DRAW_CSV=path: uncapped per-draw fingerprints for direct comparison
 * with the working RPCS3 .rxs replay.  Default-off and renderer-neutral. */
/* The open RSX_DRAW_CSV and its gate, for marker rows from outside a draw
 * (rsx_live_draw_blit notes each 2D copy where it falls in the draw stream). */
static FILE* s_csv_file;
static int   s_csv_gate_open = 1;

static void ld_vtxdump(void)
{
    /* LD_VTXDUMP_VERTS=<n>[,<first const>,<count>]: for draws with dc.n_verts == n (first 4), the
     * decoded attributes of vertices 0..3 and, optionally, a range of vertex-program constants --
     * a mesh that draws but lands nowhere has either bad inputs or bad transform constants. */
    { static long vn = -2; static u32 vc0, vcn, vhits;
      if (vn == -2) { const char* e = getenv("LD_VTXDUMP_VERTS"); vn = e ? atol(e) : -1;
                      const char* c = e ? strchr(e, ',') : NULL;
                      if (c) { vc0 = (u32)strtoul(c + 1, NULL, 0); c = strchr(c + 1, ',');
                               vcn = c ? (u32)strtoul(c + 1, NULL, 0) : 0; } }
      /* LD_VTXDUMP_SURF=<offset hex>: list the counts of the first 40 draws into that surface */
      { static u32 ls = 1, lsn;
        if (ls == 1) { const char* e = getenv("LD_VTXDUMP_SURF"); ls = e ? (u32)strtoul(e, NULL, 16) : ~0u; }
        if (ls != ~0u && lsn < 40) { rsx_dsp_surface vsf; rsx_dsp_get_surface(&g.rsx, &vsf);
            if (vsf.color_offset[0] == ls) {
                lsn++;
                fprintf(stderr, "[vtxdump] frame %u draw into 0x%X: n_verts=%u n_refs=%u n_source_refs=%u\n",
                        g_ld_frames, ls, dc.n_verts, dc.n_refs, dc.n_source_refs); } } }
      if (vn >= 0 && (dc.n_verts == (u32)vn || dc.n_source_refs == (u32)vn) && vhits < 4) {
          vhits++;
          const u32 vbase = rsx_dsp_vertex_data_base_offset(&g.rsx);
          { rsx_dsp_surface vsf; rsx_dsp_get_surface(&g.rsx, &vsf);
            fprintf(stderr, "[vtxdump] frame %u n_verts=%u refs=%u surf=0x%X\n", g_ld_frames, dc.n_verts,
                    dc.n_refs, vsf.color_offset[0]); }
          for (u32 at = 0; at < 16; at++) {
              rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, at, &va);
              if (!va.type || !va.size) continue;
              fprintf(stderr, "    attr%u type=%u size=%u stride=%u off=0x%X:", at, va.type, va.size, va.stride,
                      va.offset);
              for (u32 vi = 0; vi < 4; vi++) {
                  float o4[4] = {0, 0, 0, 1};
                  fetch_attr(at, vbase, vi, 0, o4);
                  fprintf(stderr, " (%.3f %.3f %.3f %.3f)", o4[0], o4[1], o4[2], o4[3]);
              }
              fprintf(stderr, "\n");
          }
          { rsx_dsp_vertex_attr a0v; rsx_dsp_get_vertex_attr(&g.rsx, 0, &a0v);   /* raw bytes, vertices 0..2 */
            const u32 st = a0v.stride ? a0v.stride : 16;
            const u8* gp = guest_ptr(a0v.location, a0v.offset + vbase, st * 3);
            for (u32 vi = 0; gp && vi < 3; vi++) {
                fprintf(stderr, "    raw v%u @%u:0x%X:", vi, a0v.location, a0v.offset + vbase + vi * st);
                for (u32 k = 0; k < st && k < 64; k++) fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", gp[vi * st + k]);
                fprintf(stderr, "\n");
            }
            /* every other copy of vertex 0 (same 12 position bytes) in main and local memory */
            if (gp && vhits == 1) {
                for (u32 loc = 0; loc < 2; loc++) {
                    const u32 span = loc ? 0x0F900000u : 0x10000000u;
                    const u8* base = guest_ptr(loc, 0, span);
                    if (!base) continue;
                    u32 found = 0;
                    for (u32 o = 0; o + 64 <= span && found < 12; o += 4)
                        if (memcmp(base + o, gp, 12) == 0) {
                            found++;
                            fprintf(stderr, "    copy loc=%u 0x%08X%s:", loc, o,
                                    (base + o == gp) ? " <- drawn" : "");
                            for (u32 k = 0; k < st && k < 64; k++)
                                fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", base[o + k]);
                            fprintf(stderr, "\n");
                        }
                }
            } }
          for (u32 c = vc0; c < vc0 + vcn && c < RSX_DSP_NUM_CONSTANTS; c++)
              fprintf(stderr, "    vc%u %g %g %g %g\n", c, ld_c2f(g.rsx.constants[c][0]),
                      ld_c2f(g.rsx.constants[c][1]), ld_c2f(g.rsx.constants[c][2]),
                      ld_c2f(g.rsx.constants[c][3]));
      } }
}

/* LD_F12_CAPTURE=<dir>: F12 in the game window records the next frame -- every draw's target
 * before the draw (<dir>\f<frame>\draw_*.ppm) and the draw log (draws.csv) -- so a glitch
 * that cannot be scripted can be captured by whoever sees it. */
static const char* s_cap_dir = (const char*)-1;
static u32 s_cap_frame = ~0u;
static unsigned s_cap_calls;
static char s_cap_csv[MAX_PATH * 2];   /* this capture's draw log */
static int s_cap_state;    /* 1 = armed (starts at the next present), 2 = recording this present interval */
static char s_cap_sub[MAX_PATH];
static void ld_capture_poll(void)
{
    if (s_cap_dir == (const char*)-1) s_cap_dir = getenv("LD_F12_CAPTURE");
    if (!s_cap_dir) return;
    if (s_cap_state == 2) { s_cap_state = 0; if (s_csv_file) fflush(s_csv_file);
                            fprintf(stderr, "[capture] done: %u draws%c", s_cap_calls, 10); s_cap_calls = 0; }
    else if (s_cap_state == 1) s_cap_state = 2;
    static int was_down = 0;
    /* LD_CAPTURE_AT=<frame>[,<frame>...]: the same capture without a key (scripted tests);
     * several frames, so a glitch whose exact frame varies run to run is still caught. */
    static long at[16]; static int n_at = -1;
    if (n_at < 0) { n_at = 0; const char* e = getenv("LD_CAPTURE_AT");
        while (e && *e && n_at < 16) { at[n_at++] = strtol(e, (char**)&e, 10); if (*e == ',') e++; else break; } }
    const int down = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
    int timed = 0;
    for (int k = 0; k < n_at; k++) if (at[k] >= 0 && g_ld_frames + 1 == (u32)at[k]) timed = 1;
    if (g_ld_cap_req && g_ld_frames + 1 >= g_ld_cap_req) { timed = 1; g_ld_cap_req = 0; }
    if ((down && !was_down) || timed) {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (timed || pid == GetCurrentProcessId()) {
            s_cap_frame = g_ld_frames + 1;
            snprintf(s_cap_sub, sizeof s_cap_sub, "%s\\f%06u", s_cap_dir, s_cap_frame);
            CreateDirectoryA(s_cap_dir, NULL);
            CreateDirectoryA(s_cap_sub, NULL);
            s_cap_state = 1;
            fprintf(stderr, "[capture] F12: recording frame %u into %s\n", s_cap_frame, s_cap_sub);
        }
    }
    was_down = down;
}
static int ld_capture_active(void)
{
    return s_cap_dir && s_cap_dir != (const char*)-1 && s_cap_state == 2;
}

static void live_draw_csv_emit(u32 prim, u32 n_tri, const char* outcome)
{
    ld_vtxdump();
#if defined(YZ_PERF_CLEAN) && !defined(YZ_PERF_PROFILE)
    (void)prim;
    (void)n_tri;
    (void)outcome;
#else
    static int inited = 0;
    static FILE* file = NULL;
    static u64 draw = 0;
    /* RSX_DRAW_CSV_FROM=<frame>: skip rows before that frame. Logging every
     * draw from boot slows a 10-minute run to an hour. */
    if (s_cap_dir && s_cap_dir != (const char*)-1) {
        if (!ld_capture_active()) return;
        s_cap_calls++;
        static u32 cap_open = ~0u;
        if (cap_open != s_cap_frame) {        /* a new capture: its own draws.csv */
            if (s_csv_file) fclose(s_csv_file);
            snprintf(s_cap_csv, sizeof s_cap_csv, "%s\\draws.csv", s_cap_sub);
            inited = 0; file = NULL; s_csv_file = NULL; draw = 0;
            cap_open = s_cap_frame;
        }
    } else
    { static long from = -1;
      if (from < 0) { const char* e = getenv("RSX_DRAW_CSV_FROM"); from = e ? atol(e) : 0; }
      if ((long)g_ld_frames < from) return; }
    /* RSX_DRAW_CSV_GATE=<file>: rows only while <file> exists (polled every
     * 512 draws), so a capture can be switched on when the scene of interest
     * is on screen instead of guessing its frame number. */
    { static const char* gate = (const char*)-1; static int open_gate = 0; static unsigned poll;
      if (gate == (const char*)-1) gate = getenv("RSX_DRAW_CSV_GATE");
      if (gate) {
          if ((poll++ & 511u) == 0) { struct stat st; open_gate = stat(gate, &st) == 0; }
          s_csv_gate_open = open_gate;
          if (!open_gate) return;
      } }
    static int a010_only = -1;
    if (a010_only < 0) a010_only = getenv("RSX_DRAW_CSV_A010_ONLY") != NULL;
    if (a010_only) {
        if (InterlockedCompareExchange(
                &g_yz_a010_root_active, 0, 0) == 0)
            return;
    }
    if (!inited) {
        inited = 1;
        const char* path = ld_capture_active() ? s_cap_csv : getenv("RSX_DRAW_CSV");
        if (path && path[0]) {
            file = fopen(path, "w");
            s_csv_file = file;
            if (file) {
                fprintf(file,
                    "draw,frame,outcome,surf,prim,verts,source_verts,decoded_hash,"
                    "pso_key,regs_hash,vp_hash,"
                    "const_hash,blend,dtest,dwrite,dfunc,cull,cullface,"
                    "frontface,cmask,vpx,vpy,vpw,vph,sclx,scly,sclz,"
                    "trnx,trny,trnz,clipw,cliph,zeta_off,zeta_pitch,zeta_loc,"
                    "seen_vtex,seen_vtxfmt,seen_freqdiv,"
                    "attr0_hash,attr1_hash,attr2_hash,attr3_hash,"
                    "attr4_hash,attr5_hash,attr6_hash,attr7_hash,"
                    "attr8_hash,attr9_hash,attr10_hash,attr11_hash,"
                    "attr12_hash,attr13_hash,attr14_hash,attr15_hash,"
                    "active_attr_mask,used_attr_mask,tex\n");
                fprintf(stderr, "[live-diff] RSX_DRAW_CSV armed: %s\n", path);
            } else {
                fprintf(stderr, "[live-diff] cannot open RSX_DRAW_CSV: %s\n",
                        path);
            }
            fflush(stderr);
        }
    }
    if (!file)
        return;

    const u32 target = current_surface();
    const u32 surf = target < g.n_surfaces ? g.surfaces[target].offset : 0;
    /* LD_DRAW_DUMP=<dir> [LD_DRAW_DUMP_EVERY=k, default 10]: in the first
     * gated frame, read back each k-th draw's target BEFORE it is recorded,
     * named by frame-relative index -- bisects which draw changes a surface. */
    { static const char* dir = (const char*)-1; static u32 every, frame = ~0u, idx, dumped_frame = ~0u;
      if (dir == (const char*)-1) { dir = getenv("LD_DRAW_DUMP");
          const char* e = getenv("LD_DRAW_DUMP_EVERY"); every = e ? (u32)atoi(e) : 10; if (!every) every = 10; }
      if (frame != g_ld_frames) { frame = g_ld_frames; idx = 0; }
      /* LD_DRAW_DUMP_FRAMES=<n> (default 1): dump that many consecutive frames */
      static u32 nframes = 0, first_frame = ~0u;
      if (!nframes) { const char* e = getenv("LD_DRAW_DUMP_FRAMES"); nframes = e ? (u32)atoi(e) : 1; if (!nframes) nframes = 1; }
      const int cap = ld_capture_active();
      if ((cap || (dir && (first_frame == ~0u || frame - first_frame < nframes))) && target < g.n_surfaces &&
          (cap || (idx % every) == 0)) {
          if (!cap && first_frame == ~0u) first_frame = frame;
          dumped_frame = frame;
          char path[MAX_PATH * 2];
          snprintf(path, sizeof(path), "%s\\draw_f%06u_i%04u_%08X.ppm", cap ? s_cap_sub : dir, frame, idx, surf);
          ld_dump_surface_ppm(path, &g.surfaces[target]);
      }
      idx++; }
    const u64 regs_hash = fnv1a(
        g.rsx.regs, RSX_DSP_NUM_REGS * sizeof(g.rsx.regs[0]),
        1469598103934665603ull);
    const u64 vp_hash = fnv1a(
        g.rsx.vp, sizeof(g.rsx.vp), 1469598103934665603ull);
    const u64 const_hash = fnv1a(
        g.rsx.constants, sizeof(g.rsx.constants), 1469598103934665603ull);
    render_state_t rs;
    decode_render_state(&rs);
    rsx_dsp_viewport vp;
    rsx_dsp_get_viewport(&g.rsx, &vp);
    rsx_dsp_surface sf;
    rsx_dsp_get_surface(&g.rsx, &sf);

    u32 seen_vtex = 0, seen_vtxfmt = 0;
    for (u32 i = 0; i < 32; i++)
        seen_vtex += g.rsx.seen[(0x0900u >> 2) + i];
    for (u32 i = 0; i < 16; i++)
        seen_vtxfmt += g.rsx.seen[(0x1740u >> 2) + i];
    const u32 seen_freqdiv = g.rsx.seen[0x1FC0u >> 2];
    u64 attr_hash[16];
    const u64 decoded_hash = live_decoded_vertex_hash(attr_hash);
    u32 active_attr_mask = 0;
    for (u32 attr = 0; attr < 16; attr++)
        if (dc.fetch_plan.attr[attr].desc.type &&
            dc.fetch_plan.attr[attr].desc.size)
            active_attr_mask |= 1u << attr;

    fprintf(file,
        "%llu,%u,%s,0x%X,%u,%u,%u,%016llx,"
        "%016llx,%016llx,%016llx,%016llx,"
        "%u,%u,%u,0x%X,%u,0x%X,0x%X,0x%08X,"
        "%u,%u,%u,%u,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,"
        "%u,%u,0x%X,%u,%u,%u,%u,%u",
        (unsigned long long)draw++, g_ld_frames, outcome, surf, prim, n_tri,
        dc.n_source_refs ? dc.n_source_refs : dc.n_verts,
        (unsigned long long)decoded_hash,
        (unsigned long long)live_legacy_pso_key(),
        (unsigned long long)regs_hash, (unsigned long long)vp_hash,
        (unsigned long long)const_hash,
        rs.blend_enable, rs.depth_test, rs.depth_write, rs.depth_func,
        rs.cull_enable, rs.cull_face, rs.front_face, rs.color_mask,
        vp.x, vp.y, vp.w, vp.h,
        vp.scale[0], vp.scale[1], vp.scale[2],
        vp.translate[0], vp.translate[1], vp.translate[2],
        sf.clip_w, sf.clip_h, sf.zeta_offset, sf.zeta_pitch, sf.zeta_location,
        seen_vtex, seen_vtxfmt, seen_freqdiv);
    for (u32 attr = 0; attr < 16; attr++)
        fprintf(file, ",%016llx", (unsigned long long)attr_hash[attr]);
    fprintf(file, ",0x%04X,0x%04X,",
            active_attr_mask, dc.layout.mask & 0xFFFFu);
    /* Enabled fragment texture units, so a pass that samples a surface (or an
     * empty copy of one) is visible in the row: unit:loc:offset:fmt:WxH. */
    for (u32 u = 0; u < 16; u++) {
        rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
        if (t.enabled)
            fprintf(file, "%u:%u:%X:%02X:%ux%u ", u, t.location, t.offset,
                    t.format & 0xFF, t.width, t.height);
    }
    if (rs.blend_enable)
        fprintf(file, "bf=%X/%X/%X/%X eq=%X/%X ", rs.sf_rgb, rs.df_rgb, rs.sf_a, rs.df_a,
                rs.eq_rgb, rs.eq_a);
    fprintf(file, "at=%u/0x%X/0x%X ", rs.alpha_test_enable, rs.alpha_func, rs.alpha_ref_raw);
    /* The fragment program (LD_HLSL_DUMP's hlsl_fp<loc>_<off> files). */
    { u32 fl = 0; const u32 fo = rsx_dsp_fragment_program(&g.rsx, &fl);
      fprintf(file, "fp=%u_%08X ", fl, fo); }
    fprintf(file, "sc=%08X/%08X ", rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL), rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL));
    if (rs.stencil_enable)
        fprintf(file, "st=%X/%X/%X/%X/%X/%X ref=%X ", rs.s_func, rs.s_func_mask, rs.s_write_mask, rs.s_fail, rs.s_zfail, rs.s_zpass, rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC + 4));
    /* Inline draws (HUD sprites): the largest vertex-colour alpha byte, attr 3
     * as UB4 -- an element faded to 0 is drawn but invisible. */
    if (dc.inl && dc.inl_stride) {
        rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, 3, &va);
        if (va.type == RSX_VTX_TYPE_UNORM8 && va.size == 4) {
            u32 amax = 0;
            for (u32 o = dc.inl_off[3] + 3; o < dc.inl_bytes; o += dc.inl_stride)
                if (dc.inl[o] > amax) amax = dc.inl[o];
            fprintf(file, "va=%u ", amax);
        }
        /* ...and the xy bounding box of attr 0 when it is float (screen-space HUD). */
        rsx_dsp_vertex_attr p0; rsx_dsp_get_vertex_attr(&g.rsx, 0, &p0);
        if (p0.type == RSX_VTX_TYPE_FLOAT && p0.size >= 2) {
            float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
            for (u32 o = dc.inl_off[0]; o + 8 <= dc.inl_bytes; o += dc.inl_stride) {
                u32 xb = (dc.inl[o] << 24) | (dc.inl[o+1] << 16) | (dc.inl[o+2] << 8) | dc.inl[o+3];
                u32 yb = (dc.inl[o+4] << 24) | (dc.inl[o+5] << 16) | (dc.inl[o+6] << 8) | dc.inl[o+7];
                float x, y; memcpy(&x, &xb, 4); memcpy(&y, &yb, 4);
                if (x < x0) x0 = x; if (x > x1) x1 = x; if (y < y0) y0 = y; if (y > y1) y1 = y;
            }
            fprintf(file, "bb=%.0f,%.0f-%.0f,%.0f ", x0, y0, x1, y1);
        }
    }
    fprintf(file, "A=%u:%X/%u fmt=%u rt=%u ", sf.color_location[0], sf.color_offset[0], sf.color_pitch[0], sf.color_format, sf.raster_type);
    fprintf(file, "ct=0x%X B=%u:%X C=%u:%X D=%u:%X ", sf.color_target,
            sf.color_location[1], sf.color_offset[1], sf.color_location[2], sf.color_offset[2],
            sf.color_location[3], sf.color_offset[3]);
    fputc('\n', file);
    fflush(file);
#endif
}

/* RSX_A010_GEOM: trace one stable orphanage mesh.  This is draw 520 from
 * the healthy a010 reference: a 270-vertex triangle strip on the main world
 * surface with PSO 7d9f....  The model-initialization repair now reproduces
 * this exact tuple in the live stream.  Keeping the tuple exact makes the gate
 * quiet outside a010 while allowing capture/playback only after known-good
 * world geometry has actually reached the backend. */
static void live_a010_geom_trace(u32 prim, u32 n_tri)
{
    static int enabled = -1;
    static u32 logged = 0;
    static u32 reference_logged = 0;
    if (enabled < 0)
        enabled = getenv("RSX_A010_GEOM") ? 1 : 0;
    if (prim != PRIM_TRIANGLE_STRIP || n_tri != 270)
        return;

    const u32 target = current_surface();
    const u32 surf =
        target < g.n_surfaces ? g.surfaces[target].offset : 0;
    const u64 key = live_legacy_pso_key();
    if (surf != 0x01800000u || key != 0x7d9f528329f20c52ull)
        return;
    /*
     * This topology/PSO/surface tuple is the stable Kiryu mesh measured in
     * the healthy a010 capture. Reaching this point means vertex fetch has
     * completed and the scene has produced real world geometry, rather than
     * only clears and fullscreen post-processing draws.
     */
    if (InterlockedCompareExchange(&g_ld_a010_world_ready, 1, 0) == 0) {
        fprintf(stderr,
                "[a010-world-ready] frame=%u surface=0x%X "
                "pso=%016llx vertices=%u\n",
                g_ld_frames, surf, (unsigned long long)key, n_tri);
        fflush(stderr);
    }
    if (!enabled)
        return;
    if (InterlockedCompareExchange(
            &g_yz_a010_reference_camera_active, 0, 0) != 0) {
        if (reference_logged >= 8)
            return;
        reference_logged++;
    } else {
        if (logged >= 8)
            return;
        logged++;
    }

    float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f};
    float mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    u32 nan_count = 0;
    for (u32 vi = 0; vi < dc.n_verts; vi++) {
        float fallback[4];
        const float* p = dc_vertex_attr(vi, 0, fallback);
        for (u32 k = 0; k < 4; k++) {
            if (p[k] != p[k]) {
                nan_count++;
                continue;
            }
            if (p[k] < mn[k]) mn[k] = p[k];
            if (p[k] > mx[k]) mx[k] = p[k];
        }
    }

    const u32 base = rsx_dsp_vertex_data_base_offset(&g.rsx);
    const u32 base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    rsx_dsp_index_array ia;
    rsx_dsp_get_index_array(&g.rsx, &ia);
    rsx_dsp_vertex_attr a0, a7;
    rsx_dsp_get_vertex_attr(&g.rsx, 0, &a0);
    rsx_dsp_get_vertex_attr(&g.rsx, 7, &a7);

    fprintf(stderr,
        "[a010-geom] match=%u frame=%u fetched=%u expanded=%u cuts=%u "
        "pos=[%.6g %.6g %.6g %.6g]-[%.6g %.6g %.6g %.6g] nan=%u "
        "decoded_hash=%016llx\n",
        logged, g_ld_frames, dc.n_verts, n_tri, dc.n_cuts,
        mn[0], mn[1], mn[2], mn[3], mx[0], mx[1], mx[2], mx[3],
        nan_count,
        (unsigned long long)fnv1a(
            ld_vertex_compact_payload()
                ? (const void*)dc.compact_verts
                : (const void*)dc.verts,
            ld_vertex_compact_payload()
                ? (u32)((u64)dc.n_verts * dc.layout.stride)
                : (u32)((u64)dc.n_verts * sizeof(vtx_t)),
            1469598103934665603ull));
    fprintf(stderr,
        "[a010-geom] base=0x%X base_index=%u "
        "idx(loc=%u off=0x%X u32=%u first=%u count=%u) "
        "a0(type=%u size=%u stride=%u loc=%u off=0x%X freq=%u) "
        "a7(type=%u size=%u stride=%u loc=%u off=0x%X freq=%u)\n",
        base, base_index,
        ia.location, ia.offset, ia.is_u32,
        dc.n_idx ? dc.idx[0].first : 0,
        dc.n_idx ? dc.idx[0].count : 0,
        a0.type, a0.size, a0.stride, a0.location, a0.offset, a0.frequency,
        a7.type, a7.size, a7.stride, a7.location, a7.offset, a7.frequency);

    for (u32 slot = 108; slot <= 115; slot++) {
        const u32* c = rsx_dsp_constant(&g.rsx, slot);
        union { u32 u; float f; } v[4];
        for (u32 k = 0; k < 4; k++) v[k].u = c[k];
        fprintf(stderr,
            "[a010-geom] c%u=(%.6g %.6g %.6g %.6g) "
            "raw=%08X/%08X/%08X/%08X\n",
            slot, v[0].f, v[1].f, v[2].f, v[3].f,
            v[0].u, v[1].u, v[2].u, v[3].u);
    }
    {
        const u32* c = rsx_dsp_constant(&g.rsx, 467);
        union { u32 u; float f; } v[4];
        for (u32 k = 0; k < 4; k++) v[k].u = c[k];
        fprintf(stderr,
            "[a010-geom] c467=(%.6g %.6g %.6g %.6g)\n",
            v[0].f, v[1].f, v[2].f, v[3].f);
    }
    {
        float camera[4][4];
        float c467[4];
        for (u32 row = 0; row < 4; row++)
            memcpy(camera[row], rsx_dsp_constant(&g.rsx, 108u + row),
                   sizeof(camera[row]));
        memcpy(c467, rsx_dsp_constant(&g.rsx, 467), sizeof(c467));
        rsx_dsp_viewport vp;
        rsx_dsp_get_viewport(&g.rsx, &vp);
        float sx_min = 1e30f, sy_min = 1e30f;
        float sx_max = -1e30f, sy_max = -1e30f;
        float w_min = 1e30f, w_max = -1e30f;
        u32 finite = 0, in_front = 0, in_view = 0;
        for (u32 vi = 0; vi < dc.n_verts; vi++) {
            float p_fallback[4], weight_fallback[4], bone_fallback[4];
            const float* p = dc_vertex_attr(vi, 0, p_fallback);
            const float* weight =
                dc_vertex_attr(vi, 1, weight_fallback);
            const float* bone =
                dc_vertex_attr(vi, 7, bone_fallback);
            const float pw = p[3] != 0.0f ? p[3] : 1.0f;
            /*
             * Exact transform used by healthy PSO 7d9f...: ATTR7 selects
             * four 3-row bone matrices at c112+, ATTR1.yzw supplies weights
             * 1..3, and weight 0 is implicit.  The old probe incorrectly
             * treated c112..c115 as one fixed 4x4 matrix.
             */
            const float influence[4] = {
                c467[1] - weight[1] - weight[2] - weight[3],
                weight[1], weight[2], weight[3]
            };
            float skin[3][4] = {{0}};
            for (u32 inf = 0; inf < 4; inf++) {
                const u32 base_slot =
                    (u32)(bone[inf] * c467[0]);
                for (u32 row = 0; row < 3; row++) {
                    const float* palette = (const float*)
                        rsx_dsp_constant(
                            &g.rsx, (112u + base_slot + row) & 511u);
                    for (u32 lane = 0; lane < 4; lane++)
                        skin[row][lane] +=
                            influence[inf] * palette[lane];
                }
            }
            const float r7x =
                p[0]*skin[0][0] + p[1]*skin[0][1] +
                p[2]*skin[0][2] + pw*skin[0][3];
            const float r7y =
                p[0]*skin[1][0] + p[1]*skin[1][1] +
                p[2]*skin[1][2] + pw*skin[1][3];
            const float r7z =
                p[0]*skin[2][0] + p[1]*skin[2][1] +
                p[2]*skin[2][2] + pw*skin[2][3];
            const float r4w =
                c467[2] * (p[0] + p[1] + p[2]) + pw;
            const float cx =
                r7x*camera[0][0] + r7y*camera[0][1] +
                r7z*camera[0][2] + r4w*camera[0][3];
            const float cy =
                r7x*camera[1][0] + r7y*camera[1][1] +
                r7z*camera[1][2] + r4w*camera[1][3];
            const float cw =
                r7x*camera[3][0] + r7y*camera[3][1] +
                r7z*camera[3][2] + r4w*camera[3][3];
            if (cx != cx || cy != cy || cw != cw || cw == 0.0f)
                continue;
            finite++;
            if (cw > 0.0f) in_front++;
            if (cw < w_min) w_min = cw;
            if (cw > w_max) w_max = cw;
            const float sx = (cx / cw) * vp.scale[0] + vp.translate[0];
            const float sy = (cy / cw) * vp.scale[1] + vp.translate[1];
            if (sx < sx_min) sx_min = sx;
            if (sx > sx_max) sx_max = sx;
            if (sy < sy_min) sy_min = sy;
            if (sy > sy_max) sy_max = sy;
            if (cw > 0.0f && sx >= 0.0f && sx < (float)vp.w &&
                sy >= 0.0f && sy < (float)vp.h)
                in_view++;
        }
        fprintf(stderr,
                "[a010-clip] frame=%u finite=%u/%u front=%u view=%u "
                "screen=[%.3f %.3f]-[%.3f %.3f] w=[%.6g %.6g] "
                "viewport=%ux%u\n",
                g_ld_frames, finite, dc.n_verts, in_front, in_view,
                sx_min, sy_min, sx_max, sy_max, w_min, w_max,
                vp.w, vp.h);
        if (InterlockedCompareExchange(
                &g_yz_a010_reference_camera_active, 0, 0) != 0) {
            static LONG acceptance_written = 0;
            if (InterlockedCompareExchange(
                    &acceptance_written, 1, 0) == 0) {
                FILE* acceptance =
                    fopen("scratch\\a010_acceptance.txt", "a");
                if (acceptance) {
                    fprintf(acceptance,
                            "reference-mesh frame=%u finite=%u/%u "
                            "front=%u view=%u screen=%.3f,%.3f,"
                            "%.3f,%.3f viewport=%u,%u\n",
                            g_ld_frames, finite, dc.n_verts,
                            in_front, in_view, sx_min, sy_min,
                            sx_max, sy_max, vp.w, vp.h);
                    fclose(acceptance);
                }
            }
        }
    }
    fflush(stderr);
}

typedef enum {
    LD_COMPACT_EXPAND_OK = 1,
    LD_COMPACT_EXPAND_DEGENERATE = 0,
    LD_COMPACT_EXPAND_ALLOC = -1,
    LD_COMPACT_EXPAND_PRIMITIVE = -2
} ld_compact_expand_result;

static void compact_vertex_copy(
    u8* destination, u32 destination_vertex, u32 source_vertex)
{
    if (!dc.layout.stride)
        return;
    memcpy(
        destination + (u64)destination_vertex * dc.layout.stride,
        dc.compact_verts + (u64)source_vertex * dc.layout.stride,
        dc.layout.stride);
}

static ld_compact_expand_result expand_compact_topology(
    u32 prim, u8** expanded, u32* expanded_vertices, int* owned)
{
    *expanded = dc.compact_verts;
    *expanded_vertices = 0;
    *owned = 0;
    const u32 segment_count = dc.n_cuts + 1;
    switch (prim) {
    case PRIM_TRIANGLES:
        *expanded_vertices = dc.n_verts - dc.n_verts % 3;
        break;
    case PRIM_TRIANGLE_STRIP: {
        if (dc.n_verts < 3)
            return LD_COMPACT_EXPAND_DEGENERATE;
        u32 total = 0;
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_verts, segment, &begin, &count);
            if (count >= 3) total += (count - 2) * 3;
        }
        if (!total)
            return LD_COMPACT_EXPAND_DEGENERATE;
        *expanded_vertices = total;
        if (!dc.layout.stride)
            break;
        *expanded = (u8*)malloc((size_t)total * dc.layout.stride);
        if (!*expanded)
            return LD_COMPACT_EXPAND_ALLOC;
        *owned = 1;
        u32 write = 0;
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_verts, segment, &begin, &count);
            if (count < 3) continue;
            for (u32 i = 0; i + 2 < count; i++) {
                if (i & 1) {
                    compact_vertex_copy(*expanded, write++, begin + i + 1);
                    compact_vertex_copy(*expanded, write++, begin + i);
                    compact_vertex_copy(*expanded, write++, begin + i + 2);
                } else {
                    compact_vertex_copy(*expanded, write++, begin + i);
                    compact_vertex_copy(*expanded, write++, begin + i + 1);
                    compact_vertex_copy(*expanded, write++, begin + i + 2);
                }
            }
        }
        break;
    }
    case PRIM_TRIANGLE_FAN: {
        if (dc.n_verts < 3)
            return LD_COMPACT_EXPAND_DEGENERATE;
        u32 total = 0;
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_verts, segment, &begin, &count);
            if (count >= 3) total += (count - 2) * 3;
        }
        if (!total)
            return LD_COMPACT_EXPAND_DEGENERATE;
        *expanded_vertices = total;
        if (!dc.layout.stride)
            break;
        *expanded = (u8*)malloc((size_t)total * dc.layout.stride);
        if (!*expanded)
            return LD_COMPACT_EXPAND_ALLOC;
        *owned = 1;
        u32 write = 0;
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_verts, segment, &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                compact_vertex_copy(*expanded, write++, begin);
                compact_vertex_copy(*expanded, write++, begin + i);
                compact_vertex_copy(*expanded, write++, begin + i + 1);
            }
        }
        break;
    }
    case PRIM_QUADS: {
        const u32 quads = dc.n_verts / 4;
        if (!quads)
            return LD_COMPACT_EXPAND_DEGENERATE;
        *expanded_vertices = quads * 6;
        if (!dc.layout.stride)
            break;
        *expanded = (u8*)malloc(
            (size_t)*expanded_vertices * dc.layout.stride);
        if (!*expanded)
            return LD_COMPACT_EXPAND_ALLOC;
        *owned = 1;
        u32 write = 0;
        for (u32 quad = 0; quad < quads; quad++) {
            const u32 base = quad * 4;
            compact_vertex_copy(*expanded, write++, base);
            compact_vertex_copy(*expanded, write++, base + 1);
            compact_vertex_copy(*expanded, write++, base + 2);
            compact_vertex_copy(*expanded, write++, base + 2);
            compact_vertex_copy(*expanded, write++, base + 3);
            compact_vertex_copy(*expanded, write++, base);
        }
        break;
    }
    default:
        return LD_COMPACT_EXPAND_PRIMITIVE;
    }
    return *expanded_vertices
        ? LD_COMPACT_EXPAND_OK : LD_COMPACT_EXPAND_DEGENERATE;
}

static u32 topology_index_count(u32 prim)
{
    const u32 segment_count = dc.n_cuts + 1;
    switch (prim) {
    case PRIM_TRIANGLES:
        return dc.n_source_refs - dc.n_source_refs % 3u;
    case PRIM_TRIANGLE_STRIP:
    case PRIM_TRIANGLE_FAN: {
        u32 total = 0;
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_source_refs,
                segment, &begin, &count);
            (void)begin;
            if (count >= 3) total += (count - 2) * 3;
        }
        return total;
    }
    case PRIM_QUADS:
        return (dc.n_source_refs / 4) * 6;
    default:
        return 0;
    }
}

static u32 topology_vertex_index(u32 occurrence)
{
    return dc.refs_remapped
        ? rsx_vertex_remap_index(&dc.ref_remap, occurrence)
        : occurrence;
}

static void write_topology_indices(u32 prim, u32* indices)
{
    u32 write = 0;
    const u32 segment_count = dc.n_cuts + 1;
    switch (prim) {
    case PRIM_TRIANGLES: {
        const u32 count =
            dc.n_source_refs - dc.n_source_refs % 3u;
        for (u32 occurrence = 0; occurrence < count; occurrence++)
            indices[write++] = topology_vertex_index(occurrence);
        break;
    }
    case PRIM_TRIANGLE_STRIP:
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_source_refs,
                segment, &begin, &count);
            if (count < 3) continue;
            for (u32 i = 0; i + 2 < count; i++) {
                indices[write++] = topology_vertex_index(
                    begin + i + (i & 1u));
                indices[write++] = topology_vertex_index(
                    begin + i + 1u - (i & 1u));
                indices[write++] = topology_vertex_index(begin + i + 2u);
            }
        }
        break;
    case PRIM_TRIANGLE_FAN:
        for (u32 segment = 0; segment < segment_count; segment++) {
            u32 begin, count;
            rsx_restart_segment_bounds(
                dc.cuts, dc.n_cuts, dc.n_source_refs,
                segment, &begin, &count);
            if (count < 3) continue;
            for (u32 i = 1; i + 1 < count; i++) {
                indices[write++] = topology_vertex_index(begin);
                indices[write++] = topology_vertex_index(begin + i);
                indices[write++] = topology_vertex_index(begin + i + 1u);
            }
        }
        break;
    case PRIM_QUADS:
        for (u32 quad = 0; quad < dc.n_source_refs / 4; quad++) {
            const u32 base = quad * 4;
            indices[write++] = topology_vertex_index(base);
            indices[write++] = topology_vertex_index(base + 1u);
            indices[write++] = topology_vertex_index(base + 2u);
            indices[write++] = topology_vertex_index(base + 2u);
            indices[write++] = topology_vertex_index(base + 3u);
            indices[write++] = topology_vertex_index(base);
        }
        break;
    }
}

/* ---------------------------------------------------------------------------
 * Converted-vertex cache (LD_VCACHE=0 turns it off).
 *
 * Most of a frame's draws are static meshes whose guest vertex and index bytes
 * do not change from frame to frame, yet every draw re-gathered its indices,
 * de-duplicated them and decoded every attribute of every vertex to floats --
 * about half of the RSX thread's time in Demon's Souls. A draw is described
 * by its key (attribute registers, bases, batches, primitive, restart rule and
 * the index bytes themselves); a hit re-hashes the guest vertex ranges the
 * converted copy was made from and, when they are unchanged, uploads the
 * stored vertices and topology indices instead of converting again.
 * -----------------------------------------------------------------------*/
#define LD_VC_SLOTS      8192u
#define LD_VC_MAX_RANGES 16u
#define LD_VC_BUDGET     (384ull << 20)
typedef struct {
    u64 key, src_hash;
    const u8* range_p[LD_VC_MAX_RANGES];
    u32 range_n[LD_VC_MAX_RANGES];
    u32 n_ranges;
    u32 n_verts, n_source_refs, n_tri, indexed, stride;
    u8* verts;          /* n_verts * stride bytes, then n_tri u32 indices */
    u64 bytes;
    u32 last_frame;
    u32 vca_off;        /* gpu: offset of verts in the GPU-visible arena */
    u8 vca_cls, gpu;    /* gpu: verts live in the arena (write-only, never read back) */
    u8 stable;          /* consecutive full source checks that found no change */
    u32 checked_frame;  /* frame of the last source check (1-based; 0 = never) */
    u64 sample_hash;    /* ld_vc_sample_hash at the last full check */
} ld_vc_entry;
static ld_vc_entry* g_ld_vc;
static u64 g_ld_vc_bytes;
static u64 g_ld_vc_hits, g_ld_vc_misses, g_ld_vc_stale, g_ld_vc_skips;

/* GPU-visible home for the converted-vertex cache (LD_VC_GPU=0 = off).
 * A hit used to memcpy the stored vertices and indices into the per-frame
 * upload ring again -- ~46 MB a frame by the Boletaria 1-1 scaffolding, the
 * largest single cost of the renderer thread there (NOTES fix 48). Now a
 * cached draw's converted data is written once, into this persistently mapped
 * upload-heap buffer, and the draw binds it in place. The ring is upload heap
 * too, so the GPU reads the same memory type as before.
 * Blocks are power-of-two classes (256 B .. 16 MB) carved from a bump pointer;
 * a larger free block is split when a class is empty. A freed block may still
 * be read by submitted or recorded work, so it waits in a pending list until
 * the fence covering everything recorded at the time of the free completes. */
#define LD_VCA_SIZE      (256ull << 20)
#define LD_VCA_MIN_SHIFT 8u
#define LD_VCA_CLASSES   17u          /* 2^8 .. 2^24 */
#define LD_VCA_PENDING   16384u
static ID3D12Resource* g_vca;
static u8* g_vca_map;
static u64 g_vca_gpu, g_vca_bump;
static u32* g_vca_free[LD_VCA_CLASSES];
static u32 g_vca_nfree[LD_VCA_CLASSES], g_vca_capfree[LD_VCA_CLASSES];
static struct { u64 fence; u32 off; u32 cls; } g_vca_pend[LD_VCA_PENDING];
static u32 g_vca_ph, g_vca_pt;       /* pending ring head / tail */
static u64 g_vca_fails;

static int ld_vca_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("LD_VC_GPU");
        on = (e && e[0] == '0') ? 0 : 1;
        if (on && g.dev) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = LD_VCA_SIZE;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_RANGE rr = {0, 0};
            if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                           D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g_vca)) ||
                FAILED(g_vca->lpVtbl->Map(g_vca, 0, &rr, (void**)&g_vca_map))) {
                if (g_vca) g_vca->lpVtbl->Release(g_vca);
                g_vca = NULL; g_vca_map = NULL;
            }
        }
        if (!g_vca) on = 0;
        else g_vca_gpu = g_vca->lpVtbl->GetGPUVirtualAddress(g_vca);
        fprintf(stderr, "[vcache] GPU-resident arena %s\n", on ? "on (256 MB)" : "off");
    }
    return on;
}

static void ld_vc_free(ld_vc_entry* e);

static void ld_vca_push_free(u32 cls, u32 off)
{
    if (g_vca_nfree[cls] == g_vca_capfree[cls]) {
        const u32 cap = g_vca_capfree[cls] ? g_vca_capfree[cls] * 2u : 256u;
        u32* n = (u32*)realloc(g_vca_free[cls], cap * sizeof(u32));
        if (!n) return;   /* leaks the block; harmless */
        g_vca_free[cls] = n; g_vca_capfree[cls] = cap;
    }
    g_vca_free[cls][g_vca_nfree[cls]++] = off;
}

/* Move pending frees whose fence has completed onto the free lists. */
static void ld_vca_reclaim(void)
{
    if (g_vca_pt == g_vca_ph) return;
    const u64 done = g.fence->lpVtbl->GetCompletedValue(g.fence);
    while (g_vca_pt != g_vca_ph && g_vca_pend[g_vca_pt % LD_VCA_PENDING].fence <= done) {
        const u32 i = g_vca_pt % LD_VCA_PENDING;
        ld_vca_push_free(g_vca_pend[i].cls, g_vca_pend[i].off);
        g_vca_pt++;
    }
}

/* A block of at least `bytes`; 0 = none (the caller falls back to malloc). */
static int ld_vca_alloc(u64 bytes, u32* off, u32* cls_out)
{
    u32 cls = 0;
    while (cls < LD_VCA_CLASSES && (1ull << (cls + LD_VCA_MIN_SHIFT)) < bytes) cls++;
    if (cls >= LD_VCA_CLASSES) return 0;
    ld_vca_reclaim();
    if (g_vca_nfree[cls]) {
        *off = g_vca_free[cls][--g_vca_nfree[cls]];
        *cls_out = cls;
        return 1;
    }
    const u64 sz = 1ull << (cls + LD_VCA_MIN_SHIFT);
    if (g_vca_bump + sz <= LD_VCA_SIZE) {
        *off = (u32)g_vca_bump;
        g_vca_bump += sz;
        *cls_out = cls;
        return 1;
    }
    for (u32 c = cls + 1; c < LD_VCA_CLASSES; c++) {
        if (!g_vca_nfree[c]) continue;
        u32 o = g_vca_free[c][--g_vca_nfree[c]];
        while (c > cls) {   /* split: keep the low half, free the high half */
            c--;
            ld_vca_push_free(c, o + (u32)(1ull << (c + LD_VCA_MIN_SHIFT)));
        }
        *off = o;
        *cls_out = cls;
        return 1;
    }
    /* Full: drop the arena entries not drawn in the last few frames. Their
     * blocks come back once the GPU is past them; this draw uses malloc. */
    g_vca_fails++;
    for (u32 i = 0; i < LD_VC_SLOTS; i++)
        if (g_ld_vc[i].verts && g_ld_vc[i].gpu && g_ld_vc[i].last_frame + 4 < g_ld_frames)
            ld_vc_free(&g_ld_vc[i]);
    return 0;
}

static void ld_vca_release(u32 cls, u32 off)
{
    if (g_vca_ph - g_vca_pt >= LD_VCA_PENDING) {
        ld_vca_reclaim();
        if (g_vca_ph - g_vca_pt >= LD_VCA_PENDING) return;   /* leak rather than reuse early */
    }
    const u32 i = g_vca_ph % LD_VCA_PENDING;
    g_vca_pend[i].fence = g.fence_value + 1u;   /* covers everything recorded so far */
    g_vca_pend[i].off = off;
    g_vca_pend[i].cls = cls;
    g_vca_ph++;
}

static int ld_vc_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("LD_VCACHE");
        /* The draw CSV and its vertex dumps read dc's converted vertices,
         * which a hit never fills. */
        on = (e && e[0] == '0') || getenv("RSX_DRAW_CSV") ? 0 : 1;
        if (on) g_ld_vc = (ld_vc_entry*)calloc(LD_VC_SLOTS, sizeof(ld_vc_entry));
        if (!g_ld_vc) on = 0;
        fprintf(stderr, "[vcache] converted-vertex cache %s\n", on ? "on" : "off");
    }
    return on;
}

static inline u64 ld_vc_rotl(u64 x, int r) { return (x << r) | (x >> (64 - r)); }

/* Mutation detector over guest bytes: four independent multiply lanes so
 * the loop runs at memory speed rather than one multiply's latency. */
static u64 ld_vc_hash(const u8* p, size_t n, u64 seed)
{
    const u64 P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full;
    u64 a = seed ^ P1, b = seed + P2, c = ld_vc_rotl(seed, 17) ^ P2,
        d = seed * P1 + 1;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        u64 w[4];
        memcpy(w, p + i, 32);
        a = ld_vc_rotl(a ^ w[0], 29) * P1;
        b = ld_vc_rotl(b ^ w[1], 29) * P1;
        c = ld_vc_rotl(c ^ w[2], 29) * P1;
        d = ld_vc_rotl(d ^ w[3], 29) * P1;
    }
    u64 h = ld_vc_rotl(a, 1) + ld_vc_rotl(b, 7) + ld_vc_rotl(c, 12) +
            ld_vc_rotl(d, 18) + (u64)n * P2;
    for (; i + 8 <= n; i += 8) {
        u64 w;
        memcpy(&w, p + i, 8);
        h = ld_vc_rotl(h ^ (w * P2), 31) * P1;
    }
    for (; i < n; i++)
        h = (h ^ p[i]) * P1;
    h ^= h >> 33; h *= P2; h ^= h >> 29;
    return h;
}

/* The draw's key, or 0 when this draw must not be cached (inline vertices,
 * unreadable indices). */
static u64 ld_vc_key(u32 prim, const rsx_vertex_layout_plan* layout)
{
    if (dc.inl || (!dc.n_arr && !dc.n_idx))
        return 0;
    /* The slot layout is a pure function of the mask. */
    u64 h = ld_vc_hash((const u8*)&layout->mask, sizeof(layout->mask), prim);
    struct {
        u32 base_offset, base_index, divider, restart_en, restart_val;
        u32 n_arr, n_idx;
        rsx_dsp_index_array ia;
    } hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.base_offset = rsx_dsp_vertex_data_base_offset(&g.rsx);
    hdr.base_index = rsx_dsp_vertex_data_base_index(&g.rsx);
    hdr.divider = rsx_dsp_reg(&g.rsx, 0x1FC0);
    hdr.n_arr = dc.n_arr;
    hdr.n_idx = dc.n_idx;
    if (dc.n_idx) {
        rsx_dsp_get_index_array(&g.rsx, &hdr.ia);
        static int no_restart = -1;
        if (no_restart < 0) no_restart = getenv("RSX_NO_RESTART") ? 1 : 0;
        hdr.restart_en = !no_restart &&
            rsx_dsp_restart_index_enabled(&g.rsx, hdr.ia.is_u32);
        hdr.restart_val = rsx_dsp_restart_index(&g.rsx);
    }
    h = ld_vc_hash((const u8*)&hdr, sizeof(hdr), h);
    for (u32 slot = 0; slot < layout->count; slot++) {
        struct { rsx_dsp_vertex_attr a; float def[4]; } at;
        memset(&at, 0, sizeof(at));
        rsx_dsp_get_vertex_attr(&g.rsx, layout->attrs[slot], &at.a);
        rsx_dsp_vertex_default(&g.rsx, layout->attrs[slot], at.def);
        h = ld_vc_hash((const u8*)&at, sizeof(at), h);
    }
    if (dc.n_arr)
        h = ld_vc_hash((const u8*)dc.arr, (size_t)dc.n_arr * sizeof(dc.arr[0]), h);
    if (dc.n_idx) {
        h = ld_vc_hash((const u8*)dc.idx, (size_t)dc.n_idx * sizeof(dc.idx[0]), h);
        const u32 esz = hdr.ia.is_u32 ? 4u : 2u;
        for (u32 r = 0; r < dc.n_idx; r++) {
            const u64 start = (u64)hdr.ia.offset + (u64)dc.idx[r].first * esz;
            const u64 bytes = (u64)dc.idx[r].count * esz;
            if (!bytes) continue;
            if (start + bytes > 0x100000000ull) return 0;
            const u8* ip = guest_ptr(hdr.ia.location, (u32)start, (u32)bytes);
            if (!ip) return 0;
            g_rs_key_b += bytes;
            h = ld_vc_hash(ip, (size_t)bytes, h);
        }
    }
    return h ? h : 1;
}

static u64 ld_vc_src_hash(const ld_vc_entry* e)
{
    u64 h = 0x51ED270B27F3A4C1ull;
    for (u32 i = 0; i < e->n_ranges; i++) {
        g_rs_src_b += e->range_n[i];
        h = ld_vc_hash(e->range_p[i], e->range_n[i], h);
    }
    return h;
}

/* Sparse probe of the source ranges: ranges up to 4 KB in full, longer ones
 * 32 bytes out of every 1 KB plus their last 32. */
static u64 ld_vc_sample_hash(const ld_vc_entry* e)
{
    u64 h = 0x2545F4914F6CDD1Dull;
    for (u32 i = 0; i < e->n_ranges; i++) {
        const u8* p = e->range_p[i];
        const u32 n = e->range_n[i];
        if (n <= 4096u) { h = ld_vc_hash(p, n, h); continue; }
        for (u32 o = 0; o + 32 <= n; o += 1024) h = ld_vc_hash(p + o, 32, h);
        h = ld_vc_hash(p + n - 32, 32, h);
        g_rs_src_b += n / 32;
    }
    return h;
}

/* LD_VC_HASH_EVERY=1: re-hash a cached draw's whole source on every draw, as
 * before NOTES fix 48. Default: once per frame per entry (later draws of the
 * same key in the frame reuse the answer), and an entry unchanged for 8 checks
 * gets the sparse probe, with a full check every 16th frame (staggered by
 * slot); a probe mismatch checks in full at once. Vertex data that keeps
 * changing (CPU skinning, particles) stays on full checks. */
static int ld_vc_adaptive(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_VC_HASH_EVERY"); on = (e && e[0] == '1') ? 0 : 1; }
    return on;
}

/* The guest ranges the fetch plan just read, merged where attributes
 * interleave in one buffer. 0 when some attribute was not read from one
 * stable range (it took the per-vertex fallback), so the draw is not cached. */
static int ld_vc_collect_ranges(ld_vc_entry* e)
{
    e->n_ranges = 0;
    for (u32 slot = 0; slot < dc.layout.count; slot++) {
        const rsx_vertex_fetch_attr* f = &dc.fetch_plan.attr[dc.layout.attrs[slot]];
        if (!f->desc.type || !f->desc.size)
            continue;
        if (!f->stable_base || !f->elem_size)
            return 0;
        const u64 len = (u64)(f->stable_last - f->stable_first) * f->stride + f->elem_size;
        if (len > UINT32_MAX)
            return 0;
        const u8* p = f->stable_base;
        const u8* q = p + len;
        u32 k = 0;
        for (; k < e->n_ranges; k++) {
            const u8* rp = e->range_p[k];
            const u8* rq = rp + e->range_n[k];
            if (p <= rq && rp <= q) {   /* overlap or touch: merge */
                const u8* np = p < rp ? p : rp;
                const u8* nq = q > rq ? q : rq;
                e->range_p[k] = np;
                e->range_n[k] = (u32)(nq - np);
                break;
            }
        }
        if (k == e->n_ranges) {
            if (e->n_ranges >= LD_VC_MAX_RANGES)
                return 0;
            e->range_p[e->n_ranges] = p;
            e->range_n[e->n_ranges] = (u32)len;
            e->n_ranges++;
        }
    }
    return 1;
}

static void ld_vc_free(ld_vc_entry* e)
{
    if (e->gpu) ld_vca_release(e->vca_cls, e->vca_off);
    else free(e->verts);
    g_ld_vc_bytes -= e->bytes;
    memset(e, 0, sizeof(*e));
}

/* Over budget: drop everything not drawn in the last few frames. */
static void ld_vc_trim(void)
{
    if (g_ld_vc_bytes <= LD_VC_BUDGET)
        return;
    for (u32 i = 0; i < LD_VC_SLOTS; i++)
        if (g_ld_vc[i].verts && g_ld_vc[i].last_frame + 4 < g_ld_frames)
            ld_vc_free(&g_ld_vc[i]);
    if (g_ld_vc_bytes > LD_VC_BUDGET)
        for (u32 i = 0; i < LD_VC_SLOTS; i++)
            if (g_ld_vc[i].verts && g_ld_vc[i].last_frame != g_ld_frames)
                ld_vc_free(&g_ld_vc[i]);
}

static void ld_vc_stats_frame(void)
{
    static int on = -1;
    if (on < 0) on = getenv("LD_VCACHE_STATS") ? 1 : 0;
    if (!on || !g_ld_vc || (g_ld_frames % 300) != 0)
        return;
    fprintf(stderr, "[vcache] frame %u: %llu hits, %llu misses, %llu stale, %llu uncacheable, %.1f MB\n",
            g_ld_frames, (unsigned long long)g_ld_vc_hits, (unsigned long long)g_ld_vc_misses,
            (unsigned long long)g_ld_vc_stale, (unsigned long long)g_ld_vc_skips,
            (double)g_ld_vc_bytes / 1048576.0);
    g_ld_vc_hits = g_ld_vc_misses = g_ld_vc_stale = g_ld_vc_skips = 0;
}

static void ld_rstats_frame(void)
{
    static int on = -1;
    if (on < 0) on = getenv("LD_RSTATS") ? 1 : 0;
    if (!on || (g_ld_frames % 300) != 0)
        return;
    const double f = 300.0, mb = 1048576.0;
    fprintf(stderr, "[rstats] frame %u per frame: %.0f draws, index hash %.2f MB, vertex-src hash %.2f MB, "
                    "ring copy %.2f MB, %.0f textures hashed %.2f MB, %u textures cached, vc %llu hit %llu miss %llu stale %llu skip, "
                    "vc %.1f MB, arena bump %.1f MB, %llu arena fails; misses into empty %llu / live %llu / old %llu slots\n",
            g_ld_frames, g_rs_draws / f, g_rs_key_b / f / mb, g_rs_src_b / f / mb, g_rs_copy_b / f / mb,
            g_rs_tex_n / f, g_rs_tex_b / f / mb, g.n_textures,
            (unsigned long long)g_ld_vc_hits, (unsigned long long)g_ld_vc_misses,
            (unsigned long long)g_ld_vc_stale, (unsigned long long)g_ld_vc_skips,
            g_ld_vc_bytes / mb, g_vca_bump / mb, (unsigned long long)g_vca_fails,
            (unsigned long long)g_rs_miss_empty, (unsigned long long)g_rs_miss_live, (unsigned long long)g_rs_miss_old);
    g_rs_miss_empty = g_rs_miss_live = g_rs_miss_old = 0;
    g_rs_draws =g_rs_key_b = g_rs_src_b = g_rs_copy_b = g_rs_tex_b = g_rs_tex_n = 0;
    g_ld_vc_hits = g_ld_vc_misses = g_ld_vc_stale = g_ld_vc_skips = 0;
}

/* fix 118: current_surface() on surface registers the caller already decoded. */
static u32 current_surface_from(const rsx_dsp_surface* sf)
{
    const u32 slot = surface_get(sf->color_location[0], sf->color_offset[0],
                                 sf->clip_w, sf->clip_h,
                                 ld_surface_dxgi(sf->color_format));
    if (slot != LD_INVALID_SURFACE) {
        g.surfaces[slot].pitch = sf->color_pitch[0];
        g.surfaces[slot].used_frame = g_ld_frames;
        g.surfaces[slot].target_frame = g_ld_frames + 1;   /* fix 128 */
    }
    return slot;
}
/* fix 118: skip a state call that would set what the command list already holds from this function's
 * previous draw. g.gs is valid while its fence is g.fence_value (every g.list Reset comes after
 * ++g.fence_value) and its epoch is g.gfx_epoch (every other path that sets graphics or compute state
 * on g.list bumps it: ld_downsample, ld_scaled_blit, zdepth_snapshot, zdepth_argb; the present path's
 * ld_downsample_to / ld_present_bilinear are always followed by the present flush). Resources a draw
 * binds are released only after a flush (retire_texture), so a resource pointer is never reused while
 * g.gs can still hold it. LD_STATE_ELIDE=0 = every call, as before. */
static int ld_state_elide(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_STATE_ELIDE"); on = !(e && e[0] == '0'); }
    return on;
}
static int ld_no_depth(void)   /* decode_render_state's LD_NO_DEPTH, for the zeta counters */
{
    static int nd = -1;
    if (nd < 0) nd = getenv("LD_NO_DEPTH") ? 1 : 0;
    return nd;
}

static void sink_end_impl(void* user, const rsx_dispatch* r)
{
    (void)user; (void)r;
    if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) return;
    if (!dc.n_packets) { g_ld_stats.groups_empty++; return; }
    g_ld_stats.groups_seen++;
    /*
     * a010's native per-mesh constant builder can overwrite the otherwise
     * valid reconstructed camera with NaNs after the ordinary camera upload.
     * Repair at the last measured boundary, immediately before the draw
     * consumes the constants. Once the synchronized a010 reference is armed,
     * replace finite-but-wrong native uploads too: the measured failure
     * matrix is finite, yet projects the model thousands of pixels offscreen.
     */
    if (InterlockedCompareExchange(&g_ld_a010_camera_ready, 0, 0) != 0) {
        int camera_has_nan = 0;
        for (u32 slot = 108; slot <= 111 && !camera_has_nan; slot++)
            for (u32 lane = 0; lane < 4; lane++) {
                const u32 bits = g.rsx.constants[slot][lane];
                if ((bits & 0x7F800000u) == 0x7F800000u &&
                    (bits & 0x007FFFFFu) != 0) {
                    camera_has_nan = 1;
                    break;
                }
            }
        if (camera_has_nan || g_yz_runtime_config.a010_start_reference ||
            InterlockedCompareExchange(
                &g_yz_a010_reference_camera_active, 0, 0) != 0) {
            for (u32 i = 0; i < 16; i++)
                g.rsx.constants[108 + i / 4][i % 4] =
                    g_ld_a010_camera_bits[i];
            static u64 repairs = 0;
            repairs++;
            if (repairs <= 16 || (repairs & (repairs - 1)) == 0) {
                fprintf(stderr,
                        "[a010-rsx-camera-repair] n=%llu frame=%u "
                        "c108=%08X/%08X/%08X/%08X\n",
                        (unsigned long long)repairs, g_ld_frames,
                        g.rsx.constants[108][0], g.rsx.constants[108][1],
                        g.rsx.constants[108][2], g.rsx.constants[108][3]);
                fflush(stderr);
            }
        }
    }
    /* A polygon is a convex fan around its first vertex -- what the register-
     * file engine (rsx_draw_engine.c) and the null backend already make of one.
     * Left unmapped it was dropped outright: Twisted Metal's legal screens
     * submit 16-vertex polygons. */
    const u32 prim = g.rsx.current_primitive == 10u /* POLYGON */
        ? PRIM_TRIANGLE_FAN : g.rsx.current_primitive;
    rsx_vertex_layout_plan used_layout;
    ld_current_vertex_layout(&used_layout);
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.used_attribute_draws++;
    g_ld_profile.total.used_attribute_sum += used_layout.count;
    if (used_layout.count > g_ld_profile.frame_used_attribute_max)
        g_ld_profile.frame_used_attribute_max = used_layout.count;
    if (used_layout.count > g_ld_profile.total_used_attribute_max)
        g_ld_profile.total_used_attribute_max = used_layout.count;
    const LONGLONG fetch_pack_begin = ld_profile_qpc();
#endif
    ld_vc_entry* vc_hit = NULL;
    ld_vc_entry* vc_slot = NULL;
    u64 vc_key = 0;
    if (ld_vertex_compact_payload() && ld_vc_enabled()) {
        vc_key = ld_vc_key(prim, &used_layout);
        if (vc_key) {
            ld_vc_entry* e = &g_ld_vc[vc_key & (LD_VC_SLOTS - 1u)];
            vc_slot = e;
            if (e->verts && e->key == vc_key && e->stride == used_layout.stride) {
                const u32 slot = (u32)(vc_key & (LD_VC_SLOTS - 1u));
                if (ld_vc_adaptive() && e->checked_frame == g_ld_frames + 1u)
                    vc_hit = e;   /* already checked this frame */
                else if (ld_vc_adaptive() && e->stable >= 8u &&
                         ((g_ld_frames + slot) & 15u) != 0 &&
                         ld_vc_sample_hash(e) == e->sample_hash) {
                    vc_hit = e;
                    e->checked_frame = g_ld_frames + 1u;
                } else if (ld_vc_src_hash(e) == e->src_hash) {
                    vc_hit = e;
                    e->checked_frame = g_ld_frames + 1u;
                    if (e->stable < 255u) e->stable++;
                    e->sample_hash = ld_vc_sample_hash(e);
                } else {
                    e->stable = 0;
                    g_ld_vc_stale++;
                }
            } else {
                g_ld_vc_misses++;
                if (!e->verts) g_rs_miss_empty++;
                else if (e->last_frame + 1u >= g_ld_frames) g_rs_miss_live++;
                else g_rs_miss_old++;
            }
        } else {
            g_ld_vc_skips++;
        }
    }
    if (vc_hit) {
        g_ld_vc_hits++;
        vc_hit->last_frame = g_ld_frames;
        dc.n_verts = vc_hit->n_verts;
        dc.n_source_refs = vc_hit->n_source_refs;
    } else if (ld_vertex_compact_payload()) {
        fetch_batches_hoisted(&used_layout, 1);
    } else if (ld_vertex_hoist_fetch()) {
        rsx_vertex_layout_plan legacy_layout;
        ld_layout_plan_get(0xFFFFu, &legacy_layout);
        fetch_batches_hoisted(&legacy_layout, 0);
    } else {
        fetch_batches();
    }
    if (!dc.n_source_refs)
        dc.n_source_refs = dc.n_verts;
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.vertex_fetch_pack_qpc +=
        (u64)(ld_profile_qpc() - fetch_pack_begin);
#endif
    if (!dc.n_verts || !dc.fetch_ok) { g_ld_stats.group_drop_fetch++; return; }

    /* Preserve validated occurrence order while allowing repeated compact
     * vertex references to share one fetched and uploaded payload. */
    int indexed = 0;
    if (vc_hit) {
        indexed = (int)vc_hit->indexed;
    } else if (!rsx_vertex_topology_plan(prim, dc.refs_remapped, &indexed)) {
        g_ld_stats.group_drop_primitive++;
        return;
    }
    u32 n_tri = vc_hit ? vc_hit->n_tri : indexed
        ? topology_index_count(prim)
        : dc.n_source_refs - dc.n_source_refs % 3;

    if (!n_tri) {
        g_ld_stats.group_drop_degenerate++;
        return;
    }

    live_a010_geom_trace(prim, n_tri);

    const u32 vertex_stride =
        ld_vertex_compact_payload() ? used_layout.stride : VERT_STRIDE;
    const u32 uploaded_vertices = indexed ? dc.n_verts : n_tri;
    const void* vertex_data = vc_hit ? (const void*)vc_hit->verts
        : ld_vertex_compact_payload()
        ? (const void*)dc.compact_verts : (const void*)dc.verts;
    const u64 draw_vb_bytes = (u64)uploaded_vertices * vertex_stride;
    const u64 draw_ib_bytes = indexed ? (u64)n_tri * sizeof(u32) : 0;
    /* A miss on a cacheable draw keeps its converted vertices and topology
     * indices (written here rather than read back out of the write-combined
     * upload ring). */
    const u32* vc_indices = vc_hit ? (const u32*)(vc_hit->verts + draw_vb_bytes) : NULL;
    /* Non-zero: this draw binds its vertices / indices in place in the
     * GPU-resident vertex-cache arena and skips the upload ring. */
    u64 vca_vb = 0, vca_ib = 0;
    if (vc_hit && vc_hit->gpu) {
        vca_vb = g_vca_gpu + vc_hit->vca_off;
        vca_ib = vca_vb + ((draw_vb_bytes + 15u) & ~15ull);
        vc_indices = NULL;   /* write-combined: never read back */
    }
    if (!vc_hit && vc_slot && draw_vb_bytes + draw_ib_bytes <= (16u << 20)) {
        ld_vc_entry fresh;
        memset(&fresh, 0, sizeof(fresh));
        if (ld_vc_collect_ranges(&fresh)) {
            u32 a_off = 0, a_cls = 0;
            /* In the arena the indices start 16-byte aligned (an index
             * buffer view must be aligned to its 4-byte format). */
            const u64 a_ib_at = (draw_vb_bytes + 15u) & ~15ull;
            const int in_arena = ld_vca_enabled() &&
                ld_vca_alloc(a_ib_at + draw_ib_bytes, &a_off, &a_cls);
            const u64 ib_at = in_arena ? a_ib_at : draw_vb_bytes;
            u8* mem = in_arena ? g_vca_map + a_off
                               : (u8*)malloc((size_t)(draw_vb_bytes + draw_ib_bytes));
            if (mem) {
                if (in_arena) {
                    fresh.gpu = 1;
                    fresh.vca_off = a_off;
                    fresh.vca_cls = (u8)a_cls;
                }
                if (vc_slot->verts) ld_vc_free(vc_slot);
                memcpy(mem, vertex_data, (size_t)draw_vb_bytes);
                if (indexed)
                    write_topology_indices(prim, (u32*)(mem + ib_at));
                fresh.key = vc_key;
                fresh.src_hash = ld_vc_src_hash(&fresh);
                fresh.n_verts = dc.n_verts;
                fresh.n_source_refs = dc.n_source_refs;
                fresh.n_tri = n_tri;
                fresh.indexed = (u32)indexed;
                fresh.stride = used_layout.stride;
                fresh.verts = mem;
                fresh.bytes = in_arena ? 1ull << (a_cls + LD_VCA_MIN_SHIFT)
                                       : draw_vb_bytes + draw_ib_bytes;
                fresh.last_frame = g_ld_frames;
                *vc_slot = fresh;
                g_ld_vc_bytes += fresh.bytes;
                if (in_arena) {
                    vca_vb = g_vca_gpu + a_off;
                    vca_ib = vca_vb + ib_at;
                    vc_indices = NULL;
                } else {
                    vc_indices = (const u32*)(mem + draw_vb_bytes);
                }
                ld_vc_trim();
            }
        } else {
            g_ld_vc_skips++;
        }
    }
    const u64 vb_capacity = VERT_BUFFER_SIZE;
    if (vca_vb) {
        /* In place in the arena: nothing to copy into the rings. */
    } else if (draw_vb_bytes > vb_capacity || draw_ib_bytes > INDEX_BUFFER_SIZE) {
        live_draw_csv_emit(prim, n_tri, "drop_vbring_oversize");
        g_ld_stats.group_drop_ring++;
        return;
    }
    g_rs_draws++;
    g_ld_frame_draws++;
    if (!vca_vb) {
    if ((u64)g.vb_used + draw_vb_bytes > vb_capacity ||
        (u64)g.ib_used + draw_ib_bytes > INDEX_BUFFER_SIZE) {
        /*
         * The replay-proven renderer recycles this upload ring mid-frame.
         * Live used to drop every remaining draw instead, which discarded
         * 181/184 sampled a010 groups after the orphanage workload filled the
         * 256K-vertex ring.  We are still before this draw's memcpy, so it is
         * safe to submit/wait and reuse every transient draw ring here.
         */
        ld_flush(LD_FLUSH_VERTEX_RING);
        g.vb_used = 0;
        g.ib_used = 0;
        g.cb_used = 0;
        g.ps_cb_used = 0;
        g.srv_ring_used = 0;
        g.smp_ring_used = 0;
    }
    g_rs_copy_b += draw_vb_bytes + draw_ib_bytes;
    if (draw_vb_bytes)
        memcpy(
            g.vb_mapped + g.vb_used, vertex_data,
            (size_t)draw_vb_bytes);
    if (indexed && vc_indices)
        memcpy((u8*)g.ib_mapped + g.ib_used, vc_indices, (size_t)draw_ib_bytes);
    else if (indexed)
        write_topology_indices(
            prim, (u32*)((u8*)g.ib_mapped + g.ib_used));
    }

    g_ld_draw_nverts = dc.n_verts;   /* LD_FPCONST_VERTS */
    u32 pso_pending = 0xFFFFFFFFu;
    ID3D12PipelineState* pso = get_pso(
        ld_vertex_mask_signature() ? &used_layout : NULL,
        ld_vertex_compact_payload(), &pso_pending);
    if (!pso && pso_pending != 0xFFFFFFFFu) {
        pso = ld_pso_wait(pso_pending);   /* NOTES fix 62 */
        if (!pso && g.psos[pso_pending].job) {
            live_draw_csv_emit(prim, n_tri, "drop_pso_pending");
            return;
        }
    }
    if (!pso) {
#if defined(YZ_PERF_PROFILE)
        ld_profile_note_rejected_pso();
#endif
        live_draw_csv_emit(prim, n_tri, "drop_pso");
        g_ld_stats.group_drop_pso++;
        return;   /* no fallback in live path */
    }
    u32 vertex_cb_offset = 0;
    int vertex_cb_plan = rsx_vertex_constant_ring_plan(
        g.cb_used, CB_RING_BYTES, CB_BLOCK_ALIGNED, &vertex_cb_offset);
    if (vertex_cb_plan == 0) {
#if !defined(YZ_PERF_CLEAN)
        g_ld_vertex_constant_ring_recycles++;
        g_ld_frame_vertex_constant_ring_recycles++;
        yz_frontier_trace_emit(
            YZ_FT_PARITY_CB_RECYCLE, g_ld_frames, g_ld_last_present_target,
            g.cb_used, CB_RING_BYTES, CB_BLOCK_ALIGNED,
            (u32)g_ld_stats.groups_executed,
            g_ld_fifo_get, g_ld_fifo_put);
#endif
        ld_flush(LD_FLUSH_VERTEX_CONSTANT_RING);
        if (!g.ready)
            return;
        g.cb_used = 0;
        vertex_cb_plan = rsx_vertex_constant_ring_plan(
            g.cb_used, CB_RING_BYTES, CB_BLOCK_ALIGNED,
            &vertex_cb_offset);
    }
    if (vertex_cb_plan != 1) {
        live_draw_csv_emit(prim, n_tri, "drop_cbring_invalid");
        g_ld_stats.group_drop_ring++;
        return;
    }
    g.cb_used = vertex_cb_offset;
    u32 ps_cb_offset = 0;
    if (!ld_upload_pixel_constants(&ps_cb_offset)) {
        live_draw_csv_emit(prim, n_tri, "drop_ps_cbring");
        g_ld_stats.group_drop_ring++;
        return;
    }

    rsx_dsp_surface sf;   /* fix 118: the surface registers, decoded once per draw */
    rsx_dsp_get_surface(&g.rsx, &sf);
    const u32 target = current_surface_from(&sf);
    if (target == LD_INVALID_SURFACE) {
        live_draw_csv_emit(prim, n_tri, "drop_surface");
        g_ld_stats.group_drop_surface++;
        return;
    }
    /* LD_SKIP_SAMPLING=<hex offset>: drop draws that sample a texture at that
     * offset. Debug only -- removing a post-process pass shows whether the
     * scene under it has any colour at all. */
    { static int64_t skip = -2;
      if (skip == -2) { const char* e = getenv("LD_SKIP_SAMPLING"); skip = e ? (int64_t)strtoul(e, 0, 16) : -1; }
      if (skip >= 0)
          for (u32 u = 0; u < 16; u++) {
              rsx_dsp_texture st; rsx_dsp_get_texture(&g.rsx, u, &st);
              if (st.enabled && st.offset == (u32)skip) return;
          } }
    /* LD_TRACE_PSO=<hex key>: raw vertex attributes + unit-0 texels of the
     * first three draws with that CSV pso_key. */
    { static u64 tk = 1; static int tn;
      if (tk == 1) { const char* e = getenv("LD_TRACE_PSO"); tk = e ? _strtoui64(e, 0, 16) : 0; }
      if (tk && live_legacy_pso_key() == tk && tn >= 3) {
          static u32 every;
          if (dc.inl && (++every % 60) == 0)
              fprintf(stderr, "[pso-trace] frame=%u col=%02X%02X%02X%02X\n", g_ld_frames,
                      dc.inl[16], dc.inl[17], dc.inl[18], dc.inl[19]);
      }
      /* LD_TRACE_PSO_FROM=<frame>: the first three draws at or after that
       * frame -- a PSO's first uses can predate the data it later draws. */
      static long tfrom = -1;
      if (tfrom < 0) { const char* e = getenv("LD_TRACE_PSO_FROM"); tfrom = e ? atol(e) : 0; }
      if (tk && tn < 3 && live_legacy_pso_key() == tk && (long)g_ld_frames >= tfrom) {
          tn++;
          if (dc.inl) {
              fprintf(stderr, "[pso-trace] inline stride=%u bytes=%u:", dc.inl_stride, dc.inl_bytes);
              for (u32 k = 0; k < dc.inl_bytes && k < 6 * dc.inl_stride; k++)
                  fprintf(stderr, "%s%02X", (k % dc.inl_stride) ? "" : " |", dc.inl[k]);
              fprintf(stderr, "\n");
          }
          for (u32 ai = 0; ai < 16; ai++) {
              rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, ai, &va);
              if (!va.type) continue;
              fprintf(stderr, "[pso-trace] attr%u type=%u size=%u stride=%u loc=%u off=0x%X:",
                      ai, va.type, va.size, va.stride, va.location, va.offset);
              for (u32 vi = 0; vi < 6; vi++) {
                  const u8* p = guest_ptr(va.location, va.offset + vi * va.stride, 16);
                  if (!p) break;
                  fprintf(stderr, " |");
                  for (u32 k = 0; k < (va.type == RSX_VTX_TYPE_FLOAT ? 4u * va.size : 4u) && k < 16; k++)
                      fprintf(stderr, "%02X", p[k]);
              }
              fprintf(stderr, "\n");
          }
          /* The raw array registers and base (the attrN lines above print the
           * decoded offset only), and the constant colour a disabled attr3
           * feeds -- the two things a draw that vanishes is usually missing. */
          fprintf(stderr, "[pso-trace] vdata base_offset=0x%X base_index=%u raw attr0 off=0x%08X fmt=0x%08X\n",
                  rsx_dsp_vertex_data_base_offset(&g.rsx), rsx_dsp_vertex_data_base_index(&g.rsx),
                  rsx_dsp_reg(&g.rsx, 0x1680), rsx_dsp_reg(&g.rsx, 0x1740));
          { float d3[4]; rsx_dsp_vertex_default(&g.rsx, 3, d3);
            fprintf(stderr, "[pso-trace] attr3 const=%g %g %g %g\n", d3[0], d3[1], d3[2], d3[3]); }
          /* Every non-zero transform constant (raw words), so the VS can be
           * evaluated offline against exactly what this draw saw. */
          for (u32 q = 0; q < 512; q++) {
              const u32* w = g.rsx.constants[q];
              if (!(w[0] | w[1] | w[2] | w[3])) continue;
              fprintf(stderr, "[pso-const] %u %08X %08X %08X %08X\n", q, w[0], w[1], w[2], w[3]);
          }
          for (u32 ai = 0; ai < 16; ai++) {   /* the constant value each attribute falls back to */
              float d[4]; rsx_dsp_vertex_default(&g.rsx, ai, d);
              fprintf(stderr, "[pso-vdef] %u %g %g %g %g\n", ai, d[0], d[1], d[2], d[3]);
          }
          { u32 fl = 0; const u32 fo = rsx_dsp_fragment_program(&g.rsx, &fl);
            const u8* fp = guest_ptr(fl, fo, 16 * 16);
            if (fp) { fprintf(stderr, "[pso-trace] fp %u:0x%X:", fl, fo);
                      for (u32 k = 0; k < 16 * 16; k++) fprintf(stderr, "%s%02X", (k & 15) ? "" : " ", fp[k]);
                      fprintf(stderr, "\n"); } }
          rsx_dsp_texture t0; rsx_dsp_get_texture(&g.rsx, 0, &t0);
          const u8* tp = guest_ptr(t0.location, t0.offset, 32);
          if (tp) { { rsx_dsp_texture t1; rsx_dsp_get_texture(&g.rsx, 1, &t1); fprintf(stderr, "[pso-trace] outmask=0x%X inmask=0x%X tex0 fmt=0x%X remap=0x%X wrap=0x%X border=0x%08X filter=0x%X tex1 remap=0x%X wrap=0x%X:", rsx_dsp_reg(&g.rsx, 0x1FF4), rsx_dsp_reg(&g.rsx, 0x1FF0), t0.format, t0.remap, t0.wrap, rsx_dsp_reg(&g.rsx, 0x1A1C), t0.filter, t1.remap, t1.wrap); }
                    for (u32 k = 0; k < 32; k++) fprintf(stderr, "%02X", tp[k]);
                    fprintf(stderr, "\n"); }
      } }
    /* LD_FORCE_VA=1: debug -- inline draws whose UB4 vertex colour (attr 3)
     * has alpha 0 everywhere get alpha 255, to see what a faded-out element is. */
    { static int fva = -1; if (fva < 0) fva = getenv("LD_FORCE_VA") ? 1 : 0;
      if (fva && dc.inl && dc.inl_stride) {
          rsx_dsp_vertex_attr va; rsx_dsp_get_vertex_attr(&g.rsx, 3, &va);
          if (va.type == RSX_VTX_TYPE_UNORM8 && va.size == 4) {
              u32 amax = 0;
              for (u32 o = dc.inl_off[3] + 3; o < dc.inl_bytes; o += dc.inl_stride)
                  if (dc.inl[o] > amax) amax = dc.inl[o];
              if (!amax)
                  for (u32 o = dc.inl_off[3] + 3; o < dc.inl_bytes; o += dc.inl_stride)
                      ((u8*)dc.inl)[o] = 255;
          } } }
    /* LD_SKIP_PSO=<hex key>: drop draws with that CSV pso_key. Debug only. */
    { static u64 skipk = 1;
      if (skipk == 1) { const char* e = getenv("LD_SKIP_PSO"); skipk = e ? _strtoui64(e, 0, 16) : 0; }
      if (skipk && live_legacy_pso_key() == skipk) return; }
    /* MRT: colour targets B..D, resolved (and created) here, before any of
     * this draw's commands are recorded. They share A's format and clip. */
    u32 mrt[4] = { target, 0, 0, 0 };
    u32 n_mrt = 1;
    {
        const u32 want = ld_rt_count(sf.color_target);   /* fix 118: sf (decoded above) */
        for (u32 r = 1; r < want; r++) {
            const u32 s = surface_get(sf.color_location[r], sf.color_offset[r],
                                      sf.clip_w, sf.clip_h,
                                      ld_surface_dxgi(sf.color_format));
            if (s == LD_INVALID_SURFACE || s == target) break;
            mrt[n_mrt++] = s;
        }
    }
    live_draw_csv_emit(prim, n_tri, "execute");
    if (rsx_live_draw_a010_probe_active() && target < 64)
        g_ld_a010_probe_touched |= 1ull << target;
    { static u32 last_target = LD_INVALID_SURFACE;
      if (target != last_target) { ld_trace_target("draw", target, 0); last_target = target; } }
    rsx_dsp_viewport vp;
    rsx_dsp_get_viewport(&g.rsx, &vp);
    const u32 current_zslot = g.depth
        ? zdepth_get(sf.zeta_location, sf.zeta_offset, sf.clip_w, sf.clip_h)
        : 0;
    if (current_zslot && g.zdepths[current_zslot - 1].sq != g.surfaces[target].sq) {
        static u32 n;   /* fix 74: depth would be tested at the wrong host positions */
        if (PS3_LOG_FIRST(n, 8))
            fprintf(stderr, "[res-scale] colour %ux%u (scale %u) drawn with zeta 0x%X (scale %u)\n",
                    g.surfaces[target].w, g.surfaces[target].h, g.surfaces[target].sq,
                    sf.zeta_offset, g.zdepths[current_zslot - 1].sq);
    }
    u32 slots[SRV_TABLE_SIZE], smp_slots[SMP_TABLE_SIZE];
    u32 surf_used[SRV_TABLE_SIZE], n_surf_used = 0;
    u32 zdepth_used[SRV_TABLE_SIZE], n_zdepth_used = 0;
    u32 texture_mask = 0;
    for (u32 u = 0; u < SRV_TABLE_SIZE; u++) slots[u] = SRV_WHITE;
    for (u32 u = 0; u < SMP_TABLE_SIZE; u++) smp_slots[u] = SMP_DEFAULT;
    /* A draw that samples its own zeta while not writing depth (deferred
     * lighting reading the scene depth it also depth-tests against, soft
     * particles) reads the snapshot: the zeta does not change during such a
     * draw, so that is what RSX returns. Before, it fell back to guest VRAM,
     * which the host-side depth never reaches (depth 0). A draw that writes
     * the zeta it reads keeps that fallback. */
    const int self_zeta_read = current_zslot &&
        !((rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u) &&
          (rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u));
    /* LD_UNITS=1: every enabled texture unit of every draw that samples PS1
     * VRAM, once per distinct combination.
     *
     * ps1_netemu's display composite is a Cg program picked from seven
     * (CG_fp_gradient / orientation / mofix / smart / upscale / upscale_smart /
     * sharpen) and its uniforms are texture0, texture1 and hwidth -- TWO
     * textures. Every probe here so far has looked at unit 0 only, so "the
     * renderer reads the right bytes" was never actually tested for the second
     * one. This lists them. */
    { static int lu = -1; static u32 seen[8]; static int ns;
      if (lu < 0) lu = getenv("LD_UNITS") ? 1 : 0;
      if (lu) {
          u32 key = 0; int ps1 = 0;
          for (u32 q = 0; q < SRV_TABLE_SIZE; q++) {
              rsx_dsp_texture tq; rsx_dsp_get_texture(&g.rsx, q, &tq);
              if (!tq.enabled) continue;
              key = key * 31u + (tq.offset ^ (tq.format << 8) ^ (q << 24));
              if (tq.location == 1u && tq.offset >= 0x400000u &&
                  tq.offset < 0x480000u) ps1 = 1;
          }
          if (ps1) {
              int fresh = 1;
              for (int z = 0; z < ns; z++) if (seen[z] == key) fresh = 0;
              if (fresh && ns < 8) {
                  seen[ns++] = key;
                  fprintf(stderr, "[units] draw sampling PS1 VRAM:");
                  for (u32 q = 0; q < SRV_TABLE_SIZE; q++) {
                      rsx_dsp_texture tq; rsx_dsp_get_texture(&g.rsx, q, &tq);
                      if (!tq.enabled) continue;
                      fprintf(stderr, " u%u[%u:0x%08X fmt=0x%02X %ux%u p=%u]",
                              q, tq.location, tq.offset, tq.format,
                              tq.width, tq.height, tq.pitch);
                  }
                  fprintf(stderr, "\n");
              }
          }
      } }
    for (u32 u = 0; u < SRV_TABLE_SIZE; u++) {
        /* fix 116: a disabled unit is skipped below without any other effect, so test its enable bit
         * (rsx_dsp_get_texture's `enabled` = control0 >> 31, control0 at method 0x1A00 + unit * 0x20 +
         * 0x0C, rsx_dispatch.c M_TEX_OFFSET) before decoding the whole unit. */
        if (!(rsx_dsp_reg(&g.rsx, 0x1A00u + u * 0x20u + 0x0Cu) >> 31)) continue;
        rsx_dsp_texture t; rsx_dsp_get_texture(&g.rsx, u, &t);
        /* LD_PS1_BUF0=1 -- DIAGNOSTIC, not a fix. Force a 24-bit PS1 VRAM
         * bind at buffer 1 (offset 0x4003C0) to sample buffer 0 (0x400000).
         *
         * After the intro FMV both the driven and undriven paths end on a blank
         * screen, and during it every bind is 0x4003C0 while the content that
         * exists -- the decoded FMV frame -- sits in buffer 0. That is the shape
         * of a display flip parked on the buffer the game is not drawing into.
         * If forcing buffer 0 puts a picture back on screen the flip is the bug;
         * if the screen stays blank it is not. Nothing else distinguishes those
         * two, and the override is one line. */
        { static int fb0 = -1;
          if (fb0 < 0) fb0 = getenv("LD_PS1_BUF0") ? 1 : 0;
          if (fb0 && t.location == 1u && t.offset == 0x4003C0u)
              t.offset = 0x400000u; }
        if (!t.enabled) continue;
        texture_mask |= 1u << u;
        smp_slots[u] = sampler_slot(&t, sampler_key(&t));
        /* Pick WHICH surface at this offset to sample.
         *
         * Matching on (location, offset) alone was fine when only one surface
         * could exist per offset. Now that surfaces are keyed on size too --
         * they have to be, or the two passes destroy each other's contents --
         * several can, and taking the first match by offset takes an arbitrary
         * one. ps1_netemu composites the PS1 framebuffer into a 720x512 surface
         * at offset 0x0 and then upscales into a 1280x720 output; the upscale
         * pass samples offset 0x0 and was getting the EMPTY 1280x720 surface
         * that happens to sit earlier in the table.
         *
         * Prefer the surface whose dimensions match what the texture
         * descriptor actually declares; failing that, the most recently drawn
         * one, which is the only other defensible answer. */
        int sampled = -1;
        /* An address can be both a colour target and a zeta (a shadow map
         * pass that binds the same memory as both, colour writes masked).
         * A depth-format read of an address with a written host zeta is a
         * depth read: try the zeta first. Before, the colour surface at the
         * same address was taken (zeros). */
        int zeta_pref = 0;
        if ((t.format & TEX_FMT_BASE_MASK & ~(u32)TEX_FMT_UNNORM) == TEX_FMT_DEPTH24_D8)
            for (u32 i = 0; i < g.n_zdepths; i++)
                if (g.zdepths[i].location == t.location &&
                    g.zdepths[i].offset == t.offset &&
                    (g.zdepths[i].had_write || g.zdepths[i].snapshot_valid)) {
                    zeta_pref = 1;
                    break;
                }
        if (!zeta_pref) { u32 best_gen = 0; int size_hit = 0;
          for (u32 i = 0; i < g.n_surfaces; i++) {
              const surface_t* sf_i = &g.surfaces[i];
              if (sf_i->location != t.location || sf_i->offset != t.offset ||
                  i == target)
                  continue;
              /* A twin of the current target (same memory, other format) is not a separate
               * texture: the draw reads its own render target, which the feedback copy below
               * handles. Demon's Souls' exposure adaptation samples its own previous value;
               * binding the empty RGBA8 twin pinned the exposure near 0.5 (NOTES fix 21). */
              if (target < g.n_surfaces && g.surfaces[target].location == sf_i->location &&
                  g.surfaces[target].offset == sf_i->offset)
                  continue;
              /* Surfaces are keyed on format too, so the same address and size can exist as an
               * RGBA8 and an FP32 surface (Demon's Souls' 64x64 F_X32 luminance target gets an
               * RGBA8 twin from a transient surface state). Of the size matches, take the one
               * drawn into last; the first one found was the empty twin. */
              if (sf_i->w == t.width && sf_i->h == t.height) {
                  if (!size_hit || sf_i->last_draw_generation > best_gen) {
                      sampled = (int)i; best_gen = sf_i->last_draw_generation; }
                  size_hit = 1;
                  continue;
              }
              if (size_hit) continue;
              /* Demon's Souls NOTES fix 139: not a surface a sixteenth of the texture's area or less -- it cannot
               * hold what the texture means. The title logo movie's first frame buffer (1280x720 at local
               * 0x4123480) is memory where a 64x64 render target of the game had been: back at the title every
               * fourth movie frame sampled that leftover surface, black ("the logo starts flashing"). A partial
               * overlap stays (ps1_netemu samples its 720x512 surface as a 1024x512 texture). */
              if ((u64)sf_i->w * sf_i->h * 16u <= (u64)t.width * t.height) continue;
              if (sampled < 0 || sf_i->last_draw_generation > best_gen) {
                  sampled = (int)i;
                  best_gen = sf_i->last_draw_generation;
              }
          } }
        /* LD_UVDBG=1: the texture coordinates of the draw that samples the PS1
         * framebuffer. Placed here rather than in fetch_batches because that
         * function is not on this draw's path -- probing it printed nothing at
         * all, which is how that was established.
         *
         * This is the last unmeasured link: the PS3 side binds all 1024x512 of
         * PS1 VRAM as ONE texture, so which part reaches the screen is decided
         * entirely by these UVs, and every pixel the PS1 draws lives at
         * x >= 640 while columns 0..639 are black. */
        { static int uvd = -1;
          if (uvd < 0) uvd = getenv("LD_UVDBG") ? 1 : 0;
          if (uvd && t.location == 1u && t.offset == 0x400000u) {
              static unsigned long n = 0;
              if (PS3_LOG_FIRST(n, 4)) {
                  const u32 vbase = rsx_dsp_vertex_data_base_offset(&g.rsx);
                  fprintf(stderr, "[uvdbg] unit=%u ps1fb %ux%u pitch=%u fmt=0x%02X"
                                  " base=0x%X target=%u\n",
                          u, t.width, t.height, t.pitch, t.format,
                          vbase, target);
                  /* The GPU state that can silently discard a draw. Clears are
                   * visible on these surfaces and the draws are not, so one of
                   * these is throwing the fragments away. */
                  { const u32 sch = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
                    const u32 scv = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
                    fprintf(stderr, "[uvdbg]   vp=(%u,%u %ux%u) scale=(%.2f %.2f)"
                                    " xlate=(%.2f %.2f) scissor=(%u+%u, %u+%u)"
                                    " depth_test=%u zwrite=%u zfunc=0x%X"
                                    " colmask=0x%08X blend=%u cull=%u/%u"
                                    " surf=%ux%u\n",
                            vp.x, vp.y, vp.w, vp.h,
                            vp.scale[0], vp.scale[1],
                            vp.translate[0], vp.translate[1],
                            sch & 0xFFFFu, sch >> 16, scv & 0xFFFFu, scv >> 16,
                            rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u,
                            rsx_dsp_reg(&g.rsx, 0x0A78) & 1u,
                            rsx_dsp_reg(&g.rsx, 0x0A7C),
                            rsx_dsp_reg(&g.rsx, M_COLOR_MASK),
                            rsx_dsp_reg(&g.rsx, M_BLEND_ENABLE) & 1u,
                            rsx_dsp_reg(&g.rsx, 0x1918) & 1u,
                            rsx_dsp_reg(&g.rsx, 0x090C),
                            sf.clip_w, sf.clip_h);
                    /* The PS1 framebuffer's fragment program unpacks the
                     * sampled value arithmetically (NV40 has no integer ops):
                     *
                     *   r0 = sample(tex0, tc0 * (1/1024, 1/512))
                     *   r0 = r0 * fp_constants[0].x + fp_constants[0].y
                     *   r0 = floor(r0) / 8.0
                     *   r0 = sign-preserving truncate
                     *   r0 = r0 * fp_constants[1].x + fp_constants[1].y
                     *
                     * So the output depends entirely on those two constants.
                     * Wrong or absent, it produces exactly the repeating stripe
                     * pattern the composite currently shows. */
                    fprintf(stderr, "[uvdbg]   fp_const count=%u mode=%c"
                                    " c0=(%.6f %.6f %.6f %.6f)"
                                    " c1=(%.6f %.6f %.6f %.6f)\n",
                            g.fp_constants.count, g.fp_constant_mode,
                            ld_c2f(g.fp_constants.count > 0u ? g.fp_constants.values[0][0] : 0u),
                            ld_c2f(g.fp_constants.count > 0u ? g.fp_constants.values[0][1] : 0u),
                            ld_c2f(g.fp_constants.count > 0u ? g.fp_constants.values[0][2] : 0u),
                            ld_c2f(g.fp_constants.count > 0u ? g.fp_constants.values[0][3] : 0u),
                            ld_c2f(g.fp_constants.count > 1u ? g.fp_constants.values[1][0] : 0u),
                            ld_c2f(g.fp_constants.count > 1u ? g.fp_constants.values[1][1] : 0u),
                            ld_c2f(g.fp_constants.count > 1u ? g.fp_constants.values[1][2] : 0u),
                            ld_c2f(g.fp_constants.count > 1u ? g.fp_constants.values[1][3] : 0u));
                  }
                  for (u32 vi = 0; vi < 4; vi++) {
                      float pos[4] = {0,0,0,1}, tc[4] = {0,0,0,1};
                      const int okp = fetch_attr(0, vbase, vi, 0, pos);
                      const int okt = fetch_attr(8, vbase, vi, 0, tc);
                      fprintf(stderr, "[uvdbg]   v%u pos%s(%.1f %.1f) tc%s(%.4f %.4f)\n",
                              vi, okp ? "" : "!", pos[0], pos[1],
                              okt ? "" : "!", tc[0], tc[1]);
                  }
              }
          } }
        /* LD_TEXBIND_WATCH=<offset hex>: how a texture at that offset is bound (first 32 binds). */
        { static int tw = -1; static u32 tw_off, tw_n;
          if (tw < 0) { const char* e = getenv("LD_TEXBIND_WATCH"); tw = e ? 1 : 0;
                        tw_off = e ? (u32)strtoul(e, NULL, 16) : 0; }
          if (tw && t.offset == tw_off && tw_n++ < 32)
              fprintf(stderr, "[texbind] frame %u unit %u tex %u:0x%X fmt=0x%02X %ux%u pitch=%u remap=0x%X "
                      "-> sampled=%d (fmt %d %ux%u) target=%u zeta_pref=%d\n",
                      g_ld_frames, u, t.location, t.offset, t.format, t.width, t.height, t.pitch, t.remap,
                      sampled, sampled >= 0 ? (int)g.surfaces[sampled].fmt : -1,
                      sampled >= 0 ? g.surfaces[sampled].w : 0, sampled >= 0 ? g.surfaces[sampled].h : 0,
                      target, zeta_pref);
          if (tw && t.offset == tw_off && tw_n <= 2 && t.pitch && t.height) {   /* guest bytes, middle row */
              const u8* gp = guest_ptr(t.location, t.offset, t.pitch * t.height);
              if (gp) {
                  fprintf(stderr, "[texbind]   row %u:", t.height / 2);
                  for (u32 k = 0; k < 48 && k < t.pitch; k++)
                      fprintf(stderr, "%s%02X", (k & 3) ? "" : " ", gp[(t.height / 2) * t.pitch + t.pitch / 4 + k]);
                  fprintf(stderr, "\n");
              }
          } }
        if (sampled < 0 && LD_DIAG_ENABLED("LD_ALIAS_DBG")) {
            static u32 n_dbg = 0;
            if (PS3_LOG_FIRST(n_dbg, 24)) {
                fprintf(stderr, "[alias-miss] tex %u:0x%08X fmt=0x%02X %ux%u target=%u surf:",
                        t.location, t.offset, t.format, t.width, t.height, target);
                for (u32 i = 0; i < g.n_surfaces; i++)
                    fprintf(stderr, " [%u]%u:0x%08X %ux%u", i, g.surfaces[i].location,
                            g.surfaces[i].offset, g.surfaces[i].w, g.surfaces[i].h);
                fprintf(stderr, "\n");
            }
        }
        if (sampled < 0 && !zeta_pref && g.surfaces[target].location == t.location &&
            g.surfaces[target].offset == t.offset) {
            /* Reads its own render target: sample a copy of it. */
            slots[u] = surface_feedback_srv(target);
            g_ld_bind_surf++;
        } else if (sampled >= 0) {
            g.surfaces[sampled].used_frame = g_ld_frames;
            /* LD_ALIAS_DBG also reports the HIT. A texture that aliases a render
             * surface when it should not is exactly as interesting as one that
             * fails to alias when it should, and only the miss was visible --
             * so a title whose every bind resolves to a surface (binds[real=0
             * surf=N] in the frame stats) had no way to show WHY. Guitar Hero
             * III does that: every bind lands on a surface and not one real
             * texture is ever created, so the screen stays black. */
            static int alias_dbg = -1;
            if (alias_dbg < 0) alias_dbg = getenv("LD_ALIAS_DBG") != NULL;
            if (alias_dbg) {
                static u32 n_hit = 0;
                if (PS3_LOG_FIRST(n_hit, 24))
                    fprintf(stderr, "[alias-hit] tex %u:0x%08X fmt=0x%02X %ux%u "
                            "-> surface[%d] %u:0x%08X %ux%u" "\n",
                            t.location, t.offset, t.format, t.width, t.height,
                            sampled, g.surfaces[sampled].location,
                            g.surfaces[sampled].offset,
                            g.surfaces[sampled].w, g.surfaces[sampled].h);
            }
            {   /* a smaller texture reads the surface's top-left samples, texel for sample */
                const int sw = surface_window((u32)sampled, &t, alias_dbg);
                if (sw >= 0) { slots[u] = (u32)sw; g_ld_bind_surf++; continue; }
            }
            slots[u] = SRV_SURFACE_BASE + sampled;
            g_ld_bind_surf++;
            int seen = 0;
            for (u32 k = 0; k < n_surf_used; k++) if (surf_used[k] == (u32)sampled) seen = 1;
            if (!seen && n_surf_used < SRV_TABLE_SIZE) surf_used[n_surf_used++] = (u32)sampled;
        } else {
            int sampled_depth = -1;
            const u32 texture_base_fmt =
                t.format & TEX_FMT_BASE_MASK & ~(u32)TEX_FMT_UNNORM;
            /* Mirror the replay-proven depth-RT contract: address and format
             * must match, and the pass must have executed a depth-writing draw.
             * Clear-only zetas intentionally fall through to guest VRAM. */
            if (texture_base_fmt == TEX_FMT_DEPTH24_D8)
                for (u32 i = 0; i < g.n_zdepths; i++)
                    if (g.zdepths[i].location == t.location &&
                        g.zdepths[i].offset == t.offset &&
                        (current_zslot != 1 + i || self_zeta_read)) {
                        if (zdepth_snapshot(1 + i))
                            sampled_depth = (int)i;
                        else {
                            g_ld_zdepth_srv_reject_no_write++;
                            if (!g.zdepths[i].reject_logged &&
                                rsx_live_draw_a010_probe_active()) {
                                g.zdepths[i].reject_logged = 1;
                                fprintf(stderr,
                                    "[zetatrack] a010 reject #%u %u:0x%X "
                                    "draws=%llu dtest=%llu dwrite=%llu "
                                    "both=%llu snapshot=%d\n",
                                    i, g.zdepths[i].location,
                                    g.zdepths[i].offset,
                                    (unsigned long long)g.zdepths[i].draws,
                                    (unsigned long long)
                                        g.zdepths[i].depth_test_draws,
                                    (unsigned long long)
                                        g.zdepths[i].depth_write_draws,
                                    (unsigned long long)
                                        g.zdepths[i].depth_both_draws,
                                    g.zdepths[i].snapshot_valid);
                            }
                        }
                        break;
                    }
            /* A8R8G8B8 read of a zeta that has host depth: the depth as D24S8 bytes (zdepth_argb). */
            u32 argb_slot = 0;
            if (sampled_depth < 0 && texture_base_fmt == RSX_TEX_FMT_A8R8G8B8)
                for (u32 i = 0; i < g.n_zdepths; i++)
                    if (g.zdepths[i].location == t.location && g.zdepths[i].offset == t.offset &&
                        (current_zslot != 1 + i || self_zeta_read) &&
                        (g.zdepths[i].had_write || g.zdepths[i].snapshot_valid)) {
                        argb_slot = zdepth_argb(i);
                        break;
                    }
            if (argb_slot) {
                slots[u] = argb_slot;
                g_ld_zdepth_srv_binds++;
            } else if (sampled_depth >= 0) {
                slots[u] = SRV_ZDEPTH_BASE + sampled_depth;
                g_ld_zdepth_srv_binds++;
                int seen = 0;
                for (u32 k = 0; k < n_zdepth_used; k++)
                    if (zdepth_used[k] == (u32)sampled_depth) seen = 1;
                if (!seen && n_zdepth_used < SRV_TABLE_SIZE)
                    zdepth_used[n_zdepth_used++] = (u32)sampled_depth;
            } else {
                slots[u] = texture_srv_slot(&t);
                if (slots[u] == SRV_WHITE) g_ld_bind_white++; else g_ld_bind_real++;
                if (slots[u] >= SRV_TEXTURE_BASE && slots[u] < SRV_TEXTURE_BASE + MAX_TEXTURES) {
                    const texcache_t* te = &g.textures[slots[u] - SRV_TEXTURE_BASE];
                    if (te->tp_state == 2 && te->tp_lod) {
                        const u32 tps = sampler_slot_tp(&t, te->tp_lod);
                        if (tps != SMP_DEFAULT) smp_slots[u] = tps;   /* sampler cache full: keep the guest's */
                    }
                }
            }
        }
    }

    const u32 vtex_mask = vertex_texture_mask();
    u32 vtex_slots[SRV_TABLE_SIZE];
    for (u32 u = 0; u < SRV_TABLE_SIZE; u++)
        vtex_slots[u] = SRV_WHITE;
    /* Resolve and upload every vertex texture before recording this draw's
     * graphics state.  Cache refresh can retire a texture and flush the open
     * command list; doing that after SetPipelineState/root bindings silently
     * loses those bindings on the replacement list. */
    for (u32 u = 0; u < RSX_DSP_NUM_VERTEX_TEXTURES; u++) {
        if (!((vtex_mask >> u) & 1u)) continue;
        rsx_dsp_vertex_texture vt;
        rsx_dsp_get_vertex_texture(&g.rsx, u, &vt);
        vtex_slots[u] = vertex_texture_srv_slot(&vt);
        if (vtex_slots[u] != SRV_WHITE)
            g_ld_vtex_binds++;
        else
            g_ld_vtex_unsupported++;
    }
    const u32 required_srv_tables = 1u + (vtex_mask != 0);
    if (g.srv_ring_used + required_srv_tables > SRV_RING_TABLES ||
        sampler_table_needs_flush(smp_slots)) {
        /* Every descriptor referenced by the old command list is consumed
         * before recycling its shader-visible heap entries. Texture upload
         * commands recorded while resolving slots are also completed here;
         * no render-state command for this draw has been recorded yet. */
        ld_flush(LD_FLUSH_DESCRIPTOR_RING);
        if (!g.ready) return;
        g.srv_ring_used = 0;
        g.smp_ring_used = 0;
    }

    D3D12_RESOURCE_BARRIER bar = {0};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    for (u32 k = 0; k < n_surf_used; k++) {
        bar.Transition.pResource = g.surfaces[surf_used[k]].tex;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &bar);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(LD_SWAP_BUFFERS + target);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv; int have_dsv = 0;
    if (g.depth) {
        dsv = dsv_handle(current_zslot);
        have_dsv = 1;
        if (current_zslot) {
            zdepth_t* z = &g.zdepths[current_zslot - 1];
            if (!z->cleared) {
                g.list->lpVtbl->ClearDepthStencilView(
                    g.list, dsv,
                    D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                    1.0f, 0, 0, NULL);
                z->cleared = 1;
                z->had_write = 0;
                g_ld_stats.implicit_depth_clears++;
            }
        } else if (!g.depth_cleared) {
            g.list->lpVtbl->ClearDepthStencilView(g.list, dsv,
                D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
            g.depth_cleared = 1;
            g_ld_stats.implicit_depth_clears++;
        }
    }
    if (!ld_state_elide() || g.gs.fence != g.fence_value || g.gs.epoch != g.gfx_epoch) {   /* fix 118 */
        memset(&g.gs, 0, sizeof g.gs);
        g.gs.fence = g.fence_value;
        g.gs.epoch = g.gfx_epoch;
    }
    {
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
        ID3D12Resource* rres[4];
        rtvs[0] = rtv; rres[0] = g.surfaces[target].tex;
        for (u32 r = 1; r < n_mrt; r++) {
            rtvs[r] = rtv_handle(LD_SWAP_BUFFERS + mrt[r]);
            rres[r] = g.surfaces[mrt[r]].tex;
        }
        ID3D12Resource* dres = !have_dsv ? NULL
                             : current_zslot ? g.zdepths[current_zslot - 1].tex : g.depth;
        if (!g.gs.rt_set || g.gs.n_rt != n_mrt || g.gs.have_dsv != (u32)have_dsv ||
            memcmp(g.gs.rtv, rtvs, n_mrt * sizeof rtvs[0]) ||
            memcmp(g.gs.rt_res, rres, n_mrt * sizeof rres[0]) ||
            (have_dsv && (g.gs.dsv.ptr != dsv.ptr || g.gs.ds_res != dres))) {
            g.list->lpVtbl->OMSetRenderTargets(g.list, n_mrt, rtvs, FALSE,
                                               have_dsv ? &dsv : NULL);
            g.gs.rt_set = 1; g.gs.n_rt = n_mrt; g.gs.have_dsv = (u32)have_dsv;
            memcpy(g.gs.rtv, rtvs, n_mrt * sizeof rtvs[0]);
            memcpy(g.gs.rt_res, rres, n_mrt * sizeof rres[0]);
            if (have_dsv) g.gs.dsv = dsv;
            g.gs.ds_res = dres;
        }
    }
    if (!g.gs.heaps_set) {
        ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
        g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
        g.gs.heaps_set = 1;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = srv_table(slots);
    const D3D12_GPU_DESCRIPTOR_HANDLE stbl = sampler_table(smp_slots);
    D3D12_GPU_DESCRIPTOR_HANDLE vtex_table = {0};
    if (vtex_mask)
        vtex_table = srv_table(vtex_slots);

    const float W0 = sf.clip_w ? (float)sf.clip_w : (float)g.width;
    const float H0 = sf.clip_h ? (float)sf.clip_h : (float)g.height;
    /* The guest viewport is in pixels; an antialiased surface's clip is in
     * samples (aa_sx x aa_sy per pixel), so map NDC over the pixel extent.
     * The target's resolution scale (fix 74) only enlarges the host viewport. */
    const u32 tsc = g.surfaces[target].sq ? g.surfaces[target].sq : 4u;   /* quarters */
    const float W = (float)ld_sd((u32)W0, tsc), H = (float)ld_sd((u32)H0, tsc);
    const float Wv = W0 / (float)sf.aa_sx;
    const float Hv = H0 / (float)sf.aa_sy;
    float xf[8] = {1, 1, 1, 0, 0, 0, 0, 0};
    if (vp.scale[0] != 0.0f || vp.translate[0] != 0.0f) {
        xf[0] = vp.scale[0] / (Wv * 0.5f);
        xf[1] = -(vp.scale[1] / (Hv * 0.5f));
        xf[2] = vp.scale[2];
        xf[4] = (vp.translate[0] - Wv * 0.5f) / (Wv * 0.5f);
        xf[5] = -((vp.translate[1] - Hv * 0.5f) / (Hv * 0.5f));
        xf[6] = vp.translate[2];
    }
    u8* cbdst = g.cb_mapped + g.cb_used;
    memcpy(cbdst, g.rsx.constants, RSX_DSP_NUM_CONSTANTS * 16);
    memcpy(cbdst + 512 * 16, xf, sizeof(xf));

    if (g.gs.pso != pso) { g.list->lpVtbl->SetPipelineState(g.list, pso); g.gs.pso = pso; }   /* fix 118 */
    if (g.gs.rs != g.rootsig_x) {
        g.list->lpVtbl->SetGraphicsRootSignature(g.list, g.rootsig_x);
        g.gs.rs = g.rootsig_x;
        g.gs.smp_set = 0;   /* a different root signature drops the root arguments */
    }
    g.list->lpVtbl->SetGraphicsRootConstantBufferView(
        g.list, 0, g.cb->lpVtbl->GetGPUVirtualAddress(g.cb) + g.cb_used);
    if (ld_fp_constants_buffered())
        g.list->lpVtbl->SetGraphicsRootConstantBufferView(
            g.list, 4,
            g.ps_cb->lpVtbl->GetGPUVirtualAddress(g.ps_cb) +
                ps_cb_offset);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    if (!g.gs.smp_set || g.gs.smp_tbl != stbl.ptr) {   /* fix 118 */
        g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 2, stbl);
        g.gs.smp_set = 1; g.gs.smp_tbl = stbl.ptr;
    }
    if (vtex_mask)
        g.list->lpVtbl->SetGraphicsRootDescriptorTable(
            g.list, 3, vtex_table);
    g.cb_used += CB_BLOCK_ALIGNED;

    D3D12_VIEWPORT dvp = {0, 0, W, H, 0.0f, 1.0f};
    D3D12_RECT sc = {
        0, 0,
        (LONG)(g.surfaces[target].w ? LD_HW(&g.surfaces[target]) : ld_sd(g.width, tsc)),
        (LONG)(g.surfaces[target].h ? LD_HH(&g.surfaces[target]) : ld_sd(g.height, tsc))
    };
    /* Guest scissor, intersected with the surface rect. The nv40 reset value
     * is a full-window 4096x4096; never-written regs read 0 here, so an
     * unwritten scissor means "no scissor". A WRITTEN zero width or height is
     * a real, empty scissor and must clip everything: GH3's gameplay venue
     * sits under a ViewportElement whose clip window is off-screen (scissor
     * x=1039 w=0), and drawing it full-screen painted its never-rendered
     * texture over the whole scene. */
    {
        const u32 sh = rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL);
        const u32 sv = rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL);
        /* The scissor is in pixels too: scale it to the sample grid. */
        const u32 ax = sf.aa_sx, ay = sf.aa_sy;
        const u32 gx = (sh & 0xFFFFu) * ax, gy = (sv & 0xFFFFu) * ay;
        const LONG sx = (LONG)ld_sd(gx, tsc), sw = (LONG)ld_sd(gx + (sh >> 16) * ax, tsc) - sx;
        const LONG sy = (LONG)ld_sd(gy, tsc), svh = (LONG)ld_sd(gy + (sv >> 16) * ay, tsc) - sy;
        const int written = g.rsx.seen[M_SCISSOR_HORIZONTAL >> 2] != 0 ||
                            g.rsx.seen[M_SCISSOR_VERTICAL >> 2] != 0;
        if (written) {
            if (sx > sc.left)            sc.left   = sx;
            if (sy > sc.top)             sc.top    = sy;
            if (sx + sw  < sc.right)     sc.right  = sx + sw;
            if (sy + svh < sc.bottom)    sc.bottom = sy + svh;
            if (sc.right  < sc.left)     sc.right  = sc.left;
            if (sc.bottom < sc.top)      sc.bottom = sc.top;
        }
    }
    if (!g.gs.vp_set || memcmp(&g.gs.vp, &dvp, sizeof dvp)) {   /* fix 118 */
        g.list->lpVtbl->RSSetViewports(g.list, 1, &dvp); g.gs.vp = dvp; g.gs.vp_set = 1; }
    if (!g.gs.sc_set || memcmp(&g.gs.sc, &sc, sizeof sc)) {
        g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc); g.gs.sc = sc; g.gs.sc_set = 1; }
    /* Dynamic stencil reference (kept out of the PSO key on purpose). */
    { const u32 ref = rsx_dsp_reg(&g.rsx, M_STENCIL_FUNC_REF) & 0xFFu;
      if (!g.gs.ref_set || g.gs.stencil_ref != ref) {
          g.list->lpVtbl->OMSetStencilRef(g.list, ref); g.gs.stencil_ref = ref; g.gs.ref_set = 1; } }

    D3D12_VERTEX_BUFFER_VIEW vbv;
    vbv.BufferLocation = vca_vb ? vca_vb
                                : g.vb->lpVtbl->GetGPUVirtualAddress(g.vb) + g.vb_used;
    vbv.StrideInBytes = vertex_stride;
    vbv.SizeInBytes = (u32)draw_vb_bytes;
    if (vertex_stride)
        g.list->lpVtbl->IASetVertexBuffers(g.list, 0, 1, &vbv);
    if (!g.gs.topo_set) {   /* fix 118: always TRIANGLELIST */
        g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); g.gs.topo_set = 1; }
    {
        const u64 serial = ++g_ld_recent_draw_total;
        ld_recent_draw* draw =
            &g_ld_recent_draws[(serial - 1u) & (LD_RECENT_DRAW_CAP - 1u)];
        memset(draw, 0, sizeof(*draw));
        draw->serial = serial;
        draw->frame = g_ld_frames;
        draw->pso_key = g_ld_current_pso.key;
        memcpy(draw->desc_slots, slots, sizeof(draw->desc_slots));   /* fix 116 */
        memcpy(draw->desc_smp, smp_slots, sizeof(draw->desc_smp));
        draw->has_vtex = vtex_mask != 0;
        if (vtex_mask) memcpy(draw->desc_vtex, vtex_slots, sizeof(draw->desc_vtex));
        draw->vp_start = g_ld_current_pso.vp_start;
        draw->vp_instrs = g_ld_current_pso.vp_instrs;
        draw->fp_location = g_ld_current_pso.fp_location;
        draw->fp_offset = g_ld_current_pso.fp_offset;
        draw->fp_size = g_ld_current_pso.fp_size;
        draw->fp_control = g_ld_current_pso.fp_control;
        draw->cube_mask = g_ld_current_pso.cube_mask;
        draw->vtex_mask = g_ld_current_pso.vtex_mask;
        draw->txl_mask = g_ld_current_pso.txl_mask;
        draw->texture_mask = texture_mask;
        draw->primitive = prim;
        draw->vertices = n_tri;
        draw->target = target;
        draw->zslot = current_zslot;
        draw->clip_x = sf.clip_x;
        draw->clip_y = sf.clip_y;
        draw->clip_w = sf.clip_w;
        draw->clip_h = sf.clip_h;
        draw->srv_ring_used = g.srv_ring_used;
        draw->sampler_ring_used = g.smp_ring_used;
        draw->cb_used = g.cb_used;
        draw->vb_used = g.vb_used;
    }
    if (indexed) {
        D3D12_INDEX_BUFFER_VIEW ibv;
        ibv.BufferLocation = vca_vb ? vca_ib
            : g.ib->lpVtbl->GetGPUVirtualAddress(g.ib) + g.ib_used;
        ibv.SizeInBytes = (u32)draw_ib_bytes;
        ibv.Format = DXGI_FORMAT_R32_UINT;
        g.list->lpVtbl->IASetIndexBuffer(g.list, &ibv);
        const u32 occ_q = ld_occ_begin(g.surfaces[target].sq);
        g.list->lpVtbl->DrawIndexedInstanced(
            g.list, n_tri, 1, 0, 0, 0);
        ld_occ_end(occ_q);
    } else {
        const u32 occ_q = ld_occ_begin(g.surfaces[target].sq);
        g.list->lpVtbl->DrawInstanced(g.list, n_tri, 1, 0, 0);
        ld_occ_end(occ_q);
    }
    ld_surface_note_write(target, LD_SURFACE_WRITE_DRAW);
    for (u32 r = 1; r < n_mrt; r++)
        ld_surface_note_write(mrt[r], LD_SURFACE_WRITE_DRAW);
    if (current_zslot) {
        /* fix 118: decode_render_state's two fields, without the rest of its decode */
        const u32 depth_test = ld_no_depth() ? 0u : (rsx_dsp_reg(&g.rsx, M_DEPTH_TEST_ENABLE) & 1u);
        const u32 depth_write = rsx_dsp_reg(&g.rsx, M_DEPTH_WRITE) & 1u;
        zdepth_t* z = &g.zdepths[current_zslot - 1];
        z->draws++;
        if (depth_test) z->depth_test_draws++;
        if (depth_write) z->depth_write_draws++;
        if (depth_test && depth_write)
            z->depth_both_draws++;
        /* A write-enable bit alone does not prove that this draw produced a
         * usable depth map.  With depth testing disabled RSX does not execute
         * the depth pass represented by this tracked zeta. */
        if (depth_test && depth_write)
            z->had_write = 1;
    }
    g_ld_stats.groups_executed++;
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.input_vertices += dc.n_source_refs;
    g_ld_profile.total.expanded_vertices += n_tri;
    g_ld_profile.total.legacy_vertex_upload_bytes +=
        (u64)(prim == PRIM_TRIANGLES ? n_tri : dc.n_source_refs) *
        VERT_STRIDE;
    g_ld_profile.total.vertex_upload_bytes += draw_vb_bytes;
#endif

    for (u32 k = 0; k < n_surf_used; k++) {
        bar.Transition.pResource = g.surfaces[surf_used[k]].tex;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &bar);
    }
    /* After the sampled surfaces are back in RENDER_TARGET: the early
     * write-back in here copies a surface out and expects that state. */
    ld_kick_after_draw();
    /* A guest-side failure can occur before the next flip even though useful
     * orphanage draws have already reached internal world targets.  Preserve
     * a few progressively later surface snapshots directly from the draw
     * stream so presentation is not a prerequisite for visual diagnosis. */
    if (LD_DIAG_ENABLED("RSX_A010_EAGER_DUMP") &&
        InterlockedCompareExchange(&g_ld_a010_world_ready, 0, 0) != 0) {
        static u64 eager_origin = 0;
        static u32 eager_sample = 0;
        if (!eager_origin)
            eager_origin = g_ld_stats.groups_executed;
        if (eager_sample < 4u &&
            g_ld_stats.groups_executed >=
                eager_origin + (u64)eager_sample * 32u) {
            CreateDirectoryA("scratch\\a010_probe", NULL);
            for (u32 i = 0; i < g.n_surfaces; i++) {
                const u32 off = g.surfaces[i].offset;
                if (off != 0x00E40000u && off != 0x01800000u &&
                    off != 0x02D10000u && off != 0x02710000u &&
                    off != 0x01440000u)
                    continue;
                char path[256];
                snprintf(path, sizeof(path),
                         "scratch\\a010_probe\\eager_%03u_group_%08llu_"
                         "surface_%02u_off_%08X.ppm",
                         eager_sample,
                         (unsigned long long)g_ld_stats.groups_executed,
                         i, off);
                ld_dump_surface_ppm(path, &g.surfaces[i]);
            }
            fprintf(stderr,
                    "[a010-eager-dump] sample=%u groups=%llu surfaces=%u\n",
                    eager_sample,
                    (unsigned long long)g_ld_stats.groups_executed,
                    g.n_surfaces);
            eager_sample++;
            fflush(stderr);
        }
    }
    if (!vca_vb) {
        g.vb_used += (u32)draw_vb_bytes;
        g.ib_used += (u32)draw_ib_bytes;
    }
    ld_profile_note_ring_highwater();
}

static void sink_end(void* user, const rsx_dispatch* r)
{
#if defined(YZ_PERF_PROFILE)
    const LONGLONG begin = ld_profile_qpc();
#endif
    sink_end_impl(user, r);
#if defined(YZ_PERF_PROFILE)
    g_ld_profile.total.sink_end_qpc += (u64)(ld_profile_qpc() - begin);
#endif
}

static void sink_clear(void* user, const rsx_dispatch* r, u32 mask)
{
    (void)user; (void)r;
    if (g_ld_movie_mode && !ld_movie_composite_ui_enabled()) return;
    g_ld_stats.clears++;
    const u32 target = current_surface();
    if (target == LD_INVALID_SURFACE) { g_ld_stats.clear_drop_surface++; return; }
    if (rsx_live_draw_a010_probe_active() && target < 64)
        g_ld_a010_probe_touched |= 1ull << target;
    if (ld_target_trace_enabled()) {
        static u32 last_clear_target = LD_INVALID_SURFACE;
        const int changed = target != last_clear_target;
        if (changed) {
            ld_trace_target("clear-target", target, mask);
            last_clear_target = target;
        }
        /* A broken scene can issue tens of thousands of clears. Preserve the
         * opening sequence and a periodic heartbeat without turning tracing
         * itself into a scheduler perturbation. Target changes are always
         * emitted above. */
        if (g_ld_stats.clears <= 256 || (g_ld_stats.clears & 1023) == 0) {
            const u32 z = rsx_dsp_clear_zstencil(&g.rsx);
            fprintf(stderr,
                    "[rsx-clear] frame=%u n=%llu target=%u mask=0x%02X "
                    "argb=0x%08X z24=0x%06X stencil=0x%02X\n",
                    g_ld_frames, g_ld_stats.clears, target, mask,
                    rsx_dsp_clear_color(&g.rsx), z >> 8, z & 0xFF);
        }
    }
    if (s_csv_file && s_csv_gate_open) {
        fprintf(s_csv_file, "#clear,%u,0x%X,mask=0x%02X,scissor=0x%08X/0x%08X,cmask=0x%08X,argb=0x%08X\n",
                g_ld_frames, g.surfaces[target].offset, mask,
                rsx_dsp_reg(&g.rsx, M_SCISSOR_HORIZONTAL), rsx_dsp_reg(&g.rsx, M_SCISSOR_VERTICAL),
                rsx_dsp_reg(&g.rsx, M_COLOR_MASK), rsx_dsp_clear_color(&g.rsx));
        fflush(s_csv_file);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(LD_SWAP_BUFFERS + target);
    if (mask & (RSX_CLEAR_COLOR_R | RSX_CLEAR_COLOR_G | RSX_CLEAR_COLOR_B | RSX_CLEAR_COLOR_A)) {
        const u32 c = rsx_dsp_clear_color(&g.rsx);
        float col[4] = { ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f,
                         (c & 0xFF) / 255.0f, ((c >> 24) & 0xFF) / 255.0f };
        /* LD_CLEAR_TEST=1: clear to magenta instead of the guest's colour.
         *
         * This validates the MEASUREMENT, not the renderer. LD_SURF_DUMP
         * reports nonblack=0 for every surface, and every conclusion drawn from
         * that depends on the readback actually being able to see a non-black
         * pixel. If magenta clears still read back as 0, the readback is broken
         * and those conclusions are void. Establish that X would be visible
         * before concluding X never happens. */
        { static int ct = -1;
          if (ct < 0) ct = getenv("LD_CLEAR_TEST") ? 1 : 0;
          if (ct) { col[0] = 1.0f; col[1] = 0.0f; col[2] = 1.0f; col[3] = 1.0f; } }
        g.list->lpVtbl->ClearRenderTargetView(g.list, rtv, col, 0, NULL);
        ld_surface_note_write(target, LD_SURFACE_WRITE_CLEAR);
    }
    if ((mask & (RSX_CLEAR_DEPTH | RSX_CLEAR_STENCIL)) && g.depth) {
        rsx_dsp_surface sf;
        rsx_dsp_get_surface(&g.rsx, &sf);
        const u32 zslot = zdepth_get(sf.zeta_location, sf.zeta_offset,
                                     sf.clip_w, sf.clip_h);
        D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_handle(zslot);
        D3D12_CLEAR_FLAGS clear_flags = (D3D12_CLEAR_FLAGS)0;
        if (mask & RSX_CLEAR_DEPTH)
            clear_flags = (D3D12_CLEAR_FLAGS)(clear_flags | D3D12_CLEAR_FLAG_DEPTH);
        if (mask & RSX_CLEAR_STENCIL)
            clear_flags = (D3D12_CLEAR_FLAGS)(clear_flags | D3D12_CLEAR_FLAG_STENCIL);
        /* ZSTENCIL_CLEAR_VALUE is laid out as the zeta is: depth24 << 8 |
         * stencil8 for Z24S8, a bare depth16 for Z16 (SURFACE_FORMAT depth
         * field 1). Read as Z24S8, a Z16 surface's 0xFFFF -- its far plane --
         * would clear it to 255/16777215, nearly the near plane, and every
         * LESS or LEQUAL draw into it would then fail. The nv40 reset
         * 0xFFFFFF00 seeded by rsx_dispatch_init clears to 1.0 / 0. Same
         * decode as the draw engine's clear. */
        {
            const u32 zs = rsx_dsp_reg(&g.rsx, M_ZSTENCIL_CLEAR);
            const int z16 = sf.depth_format == 1u;
            const float cd = !zs ? 1.0f
                           : z16 ? (float)(zs & 0xFFFFu) / 65535.0f
                                 : (float)(zs >> 8) / 16777215.0f;
            g.list->lpVtbl->ClearDepthStencilView(g.list, dsv,
                clear_flags, cd, z16 ? (UINT8)0 : (UINT8)(zs & 0xFFu), 0, NULL);
        }
        if (zslot) {
            g.zdepths[zslot - 1].cleared = 1;
            if (mask & RSX_CLEAR_DEPTH) {
                g.zdepths[zslot - 1].had_write = 0;
                /* Each guest zeta owns a distinct live resource.  A clear
                 * invalidates its older published image; do not resolve it
                 * speculatively.  The first later texture consumer resolves
                 * the newly written pass exactly once. */
                g.zdepths[zslot - 1].snapshot_valid = 0;
            }
        } else {
            if (mask & RSX_CLEAR_DEPTH)
                g.depth_cleared = 1;
        }
    }
}

static void sink_flip(void* user, const rsx_dispatch* r, u32 arg)
{
    (void)user; (void)r;
    const u32 buffer_id = arg & 7u;
    g_ld_flip_requested++;
    g_ld_last_requested_buffer = buffer_id;
    if (g_ld_movie_mode) {
        if (ld_movie_composite_ui_enabled()) ld_movie_capture_overlay();
        g_ld_flip_consumed++;
        g_ld_last_consumed_buffer = buffer_id;
        return;
    }
    rsx_live_draw_present(buffer_id);
    g_ld_flip_consumed++;
    g_ld_last_consumed_buffer = buffer_id;
}

/* ---------------------------------------------------------------------------
 * device / resource setup
 * -----------------------------------------------------------------------*/
static int make_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE xrange = {0};
    xrange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    xrange.NumDescriptors = SRV_TABLE_SIZE;
    D3D12_DESCRIPTOR_RANGE srange = {0};
    srange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    srange.NumDescriptors = SMP_TABLE_SIZE;
    D3D12_DESCRIPTOR_RANGE vrange = {0};
    vrange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    vrange.NumDescriptors = RSX_DSP_NUM_VERTEX_TEXTURES;
    vrange.BaseShaderRegister = 16;
    D3D12_ROOT_PARAMETER xp[5] = {0};
    xp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    xp[0].Descriptor.ShaderRegister = 0;
    xp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    xp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    xp[1].DescriptorTable.NumDescriptorRanges = 1;
    xp[1].DescriptorTable.pDescriptorRanges = &xrange;
    xp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    xp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    xp[2].DescriptorTable.NumDescriptorRanges = 1;
    xp[2].DescriptorTable.pDescriptorRanges = &srange;
    xp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    xp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    xp[3].DescriptorTable.NumDescriptorRanges = 1;
    xp[3].DescriptorTable.pDescriptorRanges = &vrange;
    xp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    xp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    xp[4].Descriptor.ShaderRegister = 1;
    xp[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC vsmp[RSX_DSP_NUM_VERTEX_TEXTURES] = {0};
    for (u32 i = 0; i < RSX_DSP_NUM_VERTEX_TEXTURES; i++) {
        vsmp[i].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        vsmp[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        vsmp[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        vsmp[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        vsmp[i].MaxLOD = D3D12_FLOAT32_MAX;
        vsmp[i].ShaderRegister = i;
        vsmp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    rsd.NumParameters = 5; rsd.pParameters = xp;
    rsd.NumStaticSamplers = RSX_DSP_NUM_VERTEX_TEXTURES;
    rsd.pStaticSamplers = vsmp;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        if (err) err->lpVtbl->Release(err); return -1;
    }
    HRESULT hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                                                    sig->lpVtbl->GetBufferSize(sig),
                                                    &IID_ID3D12RootSignature, (void**)&g.rootsig_x);
    sig->lpVtbl->Release(sig);
    return SUCCEEDED(hr) ? 0 : -1;
}

static int make_depth_snapshot_pipeline(void)
{
    static const char source[] =
        "Texture2D<float> depth_source : register(t0);\n"
        "RWTexture2D<float> depth_destination : register(u0);\n"
        "cbuffer zsnap_size : register(b0) { uint2 size; };\n"
        "[numthreads(8, 8, 1)]\n"
        "void main(uint3 id : SV_DispatchThreadID) {\n"
        "    uint width = size.x, height = size.y;\n"
        "    if (id.x < width && id.y < height)\n"
        "        depth_destination[id.xy] = "
        "depth_source.Load(int3(id.xy, 0));\n"
        "}\n";
    ID3DBlob* shader = NULL;
    ID3DBlob* errors = NULL;
    HRESULT hr = D3DCompile(
        source, sizeof(source) - 1u, "depth_snapshot_compute", NULL, NULL,
        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        &shader, &errors);
    if (FAILED(hr)) {
        fprintf(stderr,
                "[zetatrack] depth snapshot shader compile failed "
                "hr=0x%08lX: %s\n",
                (unsigned long)hr,
                errors ? (const char*)errors->lpVtbl->GetBufferPointer(errors)
                       : "<no diagnostics>");
        if (errors) errors->lpVtbl->Release(errors);
        return -1;
    }
    if (errors) errors->lpVtbl->Release(errors);

    D3D12_DESCRIPTOR_RANGE ranges[2] = {0};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER parameters[3] = {0};
    for (u32 i = 0; i < 2; ++i) {
        parameters[i].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable.NumDescriptorRanges = 1;
        parameters[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    /* The output size as 2 root constants (b0): Wine's HLSL compiler (vkd3d, 9.0 and 11.0)
     * has no methods on RWTexture2D, so GetDimensions there failed the whole live-draw init. */
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants.ShaderRegister = 0;
    parameters[2].Constants.Num32BitValues = 2;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC description = {0};
    description.NumParameters = 3;
    description.pParameters = parameters;
    ID3DBlob* serialized = NULL;
    ID3DBlob* signature_errors = NULL;
    hr = D3D12SerializeRootSignature(
        &description, D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized, &signature_errors);
    if (FAILED(hr)) {
        fprintf(stderr,
                "[zetatrack] depth snapshot root signature failed "
                "hr=0x%08lX: %s\n",
                (unsigned long)hr,
                signature_errors
                    ? (const char*)signature_errors->lpVtbl->GetBufferPointer(
                          signature_errors)
                    : "<no diagnostics>");
        if (signature_errors)
            signature_errors->lpVtbl->Release(signature_errors);
        shader->lpVtbl->Release(shader);
        return -1;
    }
    if (signature_errors)
        signature_errors->lpVtbl->Release(signature_errors);
    hr = g.dev->lpVtbl->CreateRootSignature(
        g.dev, 0, serialized->lpVtbl->GetBufferPointer(serialized),
        serialized->lpVtbl->GetBufferSize(serialized),
        &IID_ID3D12RootSignature, (void**)&g.depth_snapshot_rootsig);
    serialized->lpVtbl->Release(serialized);
    if (FAILED(hr)) {
        shader->lpVtbl->Release(shader);
        return -1;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline = {0};
    pipeline.pRootSignature = g.depth_snapshot_rootsig;
    pipeline.CS.pShaderBytecode = shader->lpVtbl->GetBufferPointer(shader);
    pipeline.CS.BytecodeLength = shader->lpVtbl->GetBufferSize(shader);
    hr = g.dev->lpVtbl->CreateComputePipelineState(
        g.dev, &pipeline, &IID_ID3D12PipelineState,
        (void**)&g.depth_snapshot_pso);
    shader->lpVtbl->Release(shader);
    if (FAILED(hr)) return -1;

    /* zdepth_argb: the snapshot as RSX D24S8 bytes (A = bits 23-16, R = 15-8, G = 7-0). */
    static const char argb_source[] =
        "Texture2D<float> depth_source : register(t0);\n"
        "RWTexture2D<unorm float4> depth_argb : register(u0);\n"
        "cbuffer zsnap_size : register(b0) { uint2 size; };\n"
        "[numthreads(8, 8, 1)]\n"
        "void main(uint3 id : SV_DispatchThreadID) {\n"
        "    uint width = size.x, height = size.y;\n"
        "    if (id.x >= width || id.y >= height) return;\n"
        "    uint d = (uint)(saturate(depth_source.Load(int3(id.xy, 0))) * 16777215.0 + 0.5);\n"
        "    depth_argb[id.xy] = float4((float)((d >> 8) & 255u), (float)(d & 255u), 0.0,\n"
        "                               (float)(d >> 16)) / 255.0;\n"
        "}\n";
    { const char* e = getenv("LD_DEPTH_AS_COLOR"); if (e && e[0] == '0') return 0; }
    ID3DBlob* argb_cs = NULL;
    errors = NULL;
    hr = D3DCompile(argb_source, sizeof(argb_source) - 1u, "depth_argb_compute", NULL, NULL,
                    "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &argb_cs, &errors);
    if (FAILED(hr)) {
        fprintf(stderr, "[zetatrack] depth-as-colour shader compile failed: %s\n",
                errors ? (const char*)errors->lpVtbl->GetBufferPointer(errors) : "<no diagnostics>");
        if (errors) errors->lpVtbl->Release(errors);
        return 0;   /* optional: colour reads of a zeta keep the old path */
    }
    if (errors) errors->lpVtbl->Release(errors);
    pipeline.CS.pShaderBytecode = argb_cs->lpVtbl->GetBufferPointer(argb_cs);
    pipeline.CS.BytecodeLength = argb_cs->lpVtbl->GetBufferSize(argb_cs);
    if (FAILED(g.dev->lpVtbl->CreateComputePipelineState(g.dev, &pipeline, &IID_ID3D12PipelineState,
                                                         (void**)&g.depth_argb_pso)))
        g.depth_argb_pso = NULL;
    argb_cs->lpVtbl->Release(argb_cs);
    return 0;
}

/* Display vblank source (Demon's Souls NOTES fix 53). The guest vblank clock (boot_main's ticker)
 * ran on its own QPC timer: 100.000 Hz against a monitor at 99.99 Hz. The two drift past each other,
 * and each time the frame hand-over lands on a display refresh boundary the frames come out 3 / 1
 * refreshes for a second or two instead of an even 2 / 2 -- short judder bursts with every frame on
 * time. This thread waits for the window's real vblanks (IDXGIOutput::WaitForVBlank) and keeps a
 * least-squares fit of their times (period + phase) over the last 256; the ticker places its ticks
 * on that grid when its own rate is a whole multiple of the display's. LD_VBLANK_LOCK=0 = off.
 * Demon's Souls NOTES fix 133: the samples now come from the swap chain's frame statistics when it
 * has them (SyncRefreshCount + SyncQPCTime: the driver's own vblank count and time, read after each
 * Present). WaitForVBlank wake-ups are late by a varying amount and, on Windows 11 26300, the call
 * spins: from run to run the fit put the same display at 60.004-60.030 Hz (its frame statistics:
 * 60.001-60.004), the guest clock wandered 59.89-60.00 Hz over 20 s windows, frames queued up to 3
 * deep and every change of depth was an 8.3 ms slip between game time and screen time. The thread only waits for vblanks while the statistics are missing
 * (before the first present, or after a mode change). LD_VBLANK_STATS=0 = the old WaitForVBlank source. */
#define LDVB_N 256
static struct {
    SRWLOCK lock;                                          /* the fitted grid (readers: the ticker) */
    SRWLOCK wlock;                                         /* the samples: one writer at a time */
    double t[LDVB_N]; long long k[LDVB_N]; int n, head;   /* samples: QPC us, refresh index */
    double base_us, period_us; int valid;                  /* fitted grid: a vblank at base, every period */
    long long idx; double last_t;
    int since_fit;                                         /* samples since the last fit */
    volatile LONG from_stats;                              /* 1: samples come from frame statistics */
} g_ldvb;

static double ldvb_now_us(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e6 / (double)f.QuadPart;
}

static void ldvb_fit(void)
{
    /* two passes: fit, drop samples more than 1 ms off the line (late wake-ups), fit again */
    double sk = 0, st = 0, skk = 0, skt = 0, a = 0, b = 0; int m = 0;
    for (int pass = 0; pass < 2; pass++) {
        sk = st = skk = skt = 0; m = 0;
        const double k0 = (double)g_ldvb.k[(g_ldvb.head - g_ldvb.n + LDVB_N) % LDVB_N];
        for (int i = 0; i < g_ldvb.n; i++) {
            const int j = (g_ldvb.head - g_ldvb.n + i + LDVB_N) % LDVB_N;
            const double k = (double)g_ldvb.k[j] - k0, t = g_ldvb.t[j];
            if (pass && fabs(t - (a + b * k)) > 1000.0) continue;
            sk += k; st += t; skk += k * k; skt += k * t; m++;
        }
        const double d = m * skk - sk * sk;
        if (m < 32 || d <= 0) return;
        b = (m * skt - sk * st) / d; a = (st - b * sk) / m;
        if (!pass) continue;
        const double kn = (double)g_ldvb.k[(g_ldvb.head - 1 + LDVB_N) % LDVB_N] - k0;
        AcquireSRWLockExclusive(&g_ldvb.lock);
        g_ldvb.period_us = b; g_ldvb.base_us = a + b * kn;   /* the grid point of the newest sample */
        g_ldvb.valid = b > 2000.0 && b < 50000.0;
        ReleaseSRWLockExclusive(&g_ldvb.lock);
    }
}

/* One vblank sample (time, refresh index); the caller holds wlock. */
static void ldvb_add(double t, long long k)
{
    g_ldvb.idx = k; g_ldvb.last_t = t;
    g_ldvb.t[g_ldvb.head] = t; g_ldvb.k[g_ldvb.head] = k;
    g_ldvb.head = (g_ldvb.head + 1) % LDVB_N;
    if (g_ldvb.n < LDVB_N) g_ldvb.n++;
    if (g_ldvb.period_us <= 0 && g_ldvb.n >= 8) {   /* first estimate before the fit has samples */
        const int j0 = (g_ldvb.head - g_ldvb.n + LDVB_N) % LDVB_N;
        if (k > g_ldvb.k[j0]) g_ldvb.period_us = (t - g_ldvb.t[j0]) / (double)(k - g_ldvb.k[j0]);
    }
    if (g_ldvb.n >= 32 && ++g_ldvb.since_fit >= 16) { g_ldvb.since_fit = 0; ldvb_fit(); }
}

static DWORD WINAPI ldvb_thread(LPVOID unused)
{
    (void)unused;
    IDXGIOutput* out = NULL;
    double next_query = 0;
    for (;;) {
        if (g_ldvb.from_stats) { Sleep(50); continue; }   /* fix 133: the present path feeds the fit */
        const double now = ldvb_now_us();
        if (!out || now >= next_query) {           /* the window may move to another monitor */
            if (out) { out->lpVtbl->Release(out); out = NULL; }
            if (FAILED(g.swap->lpVtbl->GetContainingOutput(g.swap, &out))) { out = NULL; Sleep(100); continue; }
            next_query = now + 5e6;
        }
        if (FAILED(out->lpVtbl->WaitForVBlank(out))) { out->lpVtbl->Release(out); out = NULL; Sleep(10); continue; }
        const double t = ldvb_now_us();
        AcquireSRWLockExclusive(&g_ldvb.wlock);
        if (!g_ldvb.from_stats) {
            long long k = g_ldvb.idx + 1;
            if (g_ldvb.n && g_ldvb.period_us > 0) {     /* whole refreshes since the last sample (missed waits) */
                long long steps = (long long)floor((t - g_ldvb.last_t) / g_ldvb.period_us + 0.5);
                if (steps < 1) steps = 1;
                if (steps > 100000) { g_ldvb.n = 0; steps = 1; }   /* long stall / monitor change: start over */
                k = g_ldvb.idx + steps;
            }
            ldvb_add(t, k);
        }
        ReleaseSRWLockExclusive(&g_ldvb.wlock);
    }
}

/* fix 134: present-to-screen delay for the perf recording. Each Present's number and time go in a ring; when the
 * frame statistics name the present a vblank showed, the delay is that vblank's time minus the present's. Notes:
 * "lat <min> <median> <max>" (ms) once a second, "slip <from> <to>" when it moves by over 2 ms -- a slip between
 * game time and screen time, the judder PresentMon showed (fix 133). */
static struct { UINT cnt; double t; } g_ld_pres_ring[64];
static void ld_pres_ring_note(void)
{
    UINT lp = 0;
    if (g.swap && SUCCEEDED(g.swap->lpVtbl->GetLastPresentCount(g.swap, &lp))) {
        g_ld_pres_ring[lp & 63].cnt = lp; g_ld_pres_ring[lp & 63].t = ldvb_now_us(); }
}
static void ld_pres_latency(UINT present_count, double vblank_us)
{
    static double last = -1, win[128], win_t0; static int nw;
    const int i = (int)(present_count & 63);
    if (g_ld_pres_ring[i].cnt != present_count || g_ld_pres_ring[i].t <= 0) return;
    const double lat = (vblank_us - g_ld_pres_ring[i].t) / 1000.0;
    if (lat < 0 || lat > 500) return;
    if (last >= 0 && fabs(lat - last) > 2.0) ps3_perf_note("slip %.1f %.1f", last, lat);
    last = lat;
    if (nw < 128) win[nw++] = lat;
    if (!win_t0) win_t0 = vblank_us;
    if (vblank_us - win_t0 >= 1e6 && nw) {
        for (int a = 1; a < nw; a++) { const double v = win[a]; int b = a; while (b > 0 && win[b - 1] > v) { win[b] = win[b - 1]; b--; } win[b] = v; }
        ps3_perf_note("lat %.1f %.1f %.1f", win[0], win[nw / 2], win[nw - 1]);
        nw = 0; win_t0 = vblank_us;
    }
}

/* fix 133: after a Present, the swap chain's frame statistics -- the driver's count and QPC time of
 * the vblank that last showed a frame -- as the fit's sample (one per new refresh count). They switch
 * the source over (the WaitForVBlank thread parks); a second without them hands it back. */
static void ldvb_from_stats(void)
{
    static int on = -1; static UINT last_sync; static double good_us; static int said;
    if (on < 0) { const char* e = getenv("LD_VBLANK_STATS"); const char* l = getenv("LD_VBLANK_LOCK");
                  on = !(e && e[0] == '0') && !(l && l[0] == '0'); }
    if (!on || !g.swap) return;
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    DXGI_FRAME_STATISTICS fs; memset(&fs, 0, sizeof fs);
    const double now = ldvb_now_us();
    const HRESULT hr = g.swap->lpVtbl->GetFrameStatistics(g.swap, &fs);
    if (hr == DXGI_ERROR_FRAME_STATISTICS_DISJOINT) {   /* output or mode changed: a new series */
        AcquireSRWLockExclusive(&g_ldvb.wlock);
        if (g_ldvb.from_stats) { g_ldvb.n = 0; g_ldvb.since_fit = 0; }
        ReleaseSRWLockExclusive(&g_ldvb.wlock);
        last_sync = 0;
    }
    if (FAILED(hr) || !fs.SyncQPCTime.QuadPart || !fs.SyncRefreshCount) {
        if (g_ldvb.from_stats && now - good_us > 1e6) {      /* gone for a second: back to WaitForVBlank */
            AcquireSRWLockExclusive(&g_ldvb.wlock);
            g_ldvb.n = 0; g_ldvb.since_fit = 0; last_sync = 0;
            InterlockedExchange(&g_ldvb.from_stats, 0);
            ReleaseSRWLockExclusive(&g_ldvb.wlock);
            fprintf(stderr, "[vblank-lock] frame statistics stopped: back to WaitForVBlank\n");
            said = 0;
        }
        return;
    }
    good_us = now;
    if (fs.SyncRefreshCount == last_sync) return;
    const double t = (double)fs.SyncQPCTime.QuadPart * 1e6 / (double)f.QuadPart;
    ld_pres_latency(fs.PresentCount, t);   /* fix 134 */
    AcquireSRWLockExclusive(&g_ldvb.wlock);
    if (!g_ldvb.from_stats || (long long)fs.SyncRefreshCount <= g_ldvb.idx ||
        (long long)fs.SyncRefreshCount - g_ldvb.idx > 100000) {   /* switch-over, or a counter jump: new series */
        g_ldvb.n = 0; g_ldvb.since_fit = 0;
        InterlockedExchange(&g_ldvb.from_stats, 1);
    } else if (g_ldvb.n && g_ldvb.period_us > 0) {
        /* the time since the last sample has to match the refreshes counted: if not, another monitor's
         * or another mode's counter took over without a DISJOINT -- do not fit the two together */
        const double want = (double)((long long)fs.SyncRefreshCount - g_ldvb.idx) * g_ldvb.period_us;
        if (fabs(t - g_ldvb.last_t - want) > 0.25 * g_ldvb.period_us) { g_ldvb.n = 0; g_ldvb.since_fit = 0; }
    }
    ldvb_add(t, (long long)fs.SyncRefreshCount);
    ReleaseSRWLockExclusive(&g_ldvb.wlock);
    last_sync = fs.SyncRefreshCount;
    if (!said) { said = 1; fprintf(stderr, "[vblank-lock] vblank times from the swap chain's frame statistics "
                                           "(LD_VBLANK_STATS=0 = WaitForVBlank)\n"); }
}

/* The fitted display grid: a recent vblank time (QPC us) and the refresh period. 0 until locked. */
int rsx_live_draw_display_vblank(unsigned long long* vb_us, double* period_us)
{
    AcquireSRWLockShared(&g_ldvb.lock);
    const int ok = g_ldvb.valid;
    if (ok) {
        if (vb_us) *vb_us = (unsigned long long)g_ldvb.base_us;
        if (period_us) *period_us = g_ldvb.period_us;
    }
    ReleaseSRWLockShared(&g_ldvb.lock);
    return ok;
}

static void ldvb_start(void)
{
    const char* e = getenv("LD_VBLANK_LOCK");
    if (e && e[0] == '0') return;
    InitializeSRWLock(&g_ldvb.lock);
    InitializeSRWLock(&g_ldvb.wlock);
    HANDLE th = CreateThread(NULL, 0, ldvb_thread, NULL, 0, NULL);
    if (th) { SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL); CloseHandle(th); }
    fprintf(stderr, "[vblank-lock] display vblank source %s\n", th ? "started" : "FAILED");
}

int rsx_live_draw_init(void* hwnd, u32 width, u32 height,
                       rsx_live_guest_ptr_fn guest_fn, void* guest_user)
{
    if (!rsx_live_draw_enabled()) return 0;
    if (g.ready) return 0;
    ld_present_measure_init();
#if defined(YZ_PERF_PROFILE)
    memset(&g_ld_profile, 0, sizeof(g_ld_profile));
    {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        g_ld_profile.qpc_frequency = frequency.QuadPart;
        g_ld_profile.previous_present_qpc = ld_profile_qpc();
    }
#endif
    g.width = width; g.height = height;
    g.guest_ptr = guest_fn; g.guest_user = guest_user;
    {
        const char* requested = getenv("RSX_FP_CONSTANT_MODE");
        char mode = 'B';
        if (requested && requested[0]) {
            if ((requested[0] == 'L' || requested[0] == 'l') &&
                (!requested[1] ||
                 _stricmp(requested, "literal") == 0))
                mode = 'L';
            else if ((requested[0] == 'B' || requested[0] == 'b') &&
                     (!requested[1] ||
                      _stricmp(requested, "buffered") == 0))
                mode = 'B';
            else
                fprintf(
                    stderr,
                    "[rsx-fp-constants] unknown "
                    "RSX_FP_CONSTANT_MODE='%s'; using buffered\n",
                    requested);
        }
        g.fp_constant_mode = mode;
        fprintf(
            stderr,
            "[rsx-fp-constants] mode=%s (startup-selected) "
            "d3dcompile_flags1=0x0 d3dcompile_flags2=0x0\n",
            ld_fp_constant_mode_name());
    }
    {
        const char* requested = getenv("RSX_VERTEX_MODE");
        const char* old_path = getenv("RSX_VERTEX_PATH");
        char mode = 'C';
        if (requested && requested[0] && !requested[1]) {
            mode = (char)toupper((unsigned char)requested[0]);
        } else if (!requested && old_path) {
            mode = strcmp(old_path, "compact") == 0 ? 'C' : 'L';
        }
        switch (mode) {
        case 'L':
            g.vertex_features = 0;
            break;
        case 'H':
            g.vertex_features = LD_VERTEX_HOIST_FETCH;
            break;
        case 'M':
            g.vertex_features =
                LD_VERTEX_HOIST_FETCH | LD_VERTEX_MASK_SIGNATURE;
            break;
        case 'C':
            g.vertex_features =
                LD_VERTEX_HOIST_FETCH | LD_VERTEX_MASK_SIGNATURE |
                LD_VERTEX_COMPACT_PAYLOAD;
            break;
        default:
            fprintf(stderr,
                    "[rsx-vertex] unknown RSX_VERTEX_MODE='%s'; "
                    "using C\n",
                    requested ? requested : "");
            mode = 'C';
            g.vertex_features =
                LD_VERTEX_HOIST_FETCH | LD_VERTEX_MASK_SIGNATURE |
                LD_VERTEX_COMPACT_PAYLOAD;
            break;
        }
        g.vertex_mode = mode;
#if !defined(YZ_PERF_CLEAN)
        const char* diag_dir = getenv("RSX_VERTEX_DIAG_DIR");
        if (diag_dir && diag_dir[0]) {
            strncpy(
                g.vertex_diag_dir, diag_dir,
                sizeof(g.vertex_diag_dir) - 1u);
            g.vertex_diag_dir[sizeof(g.vertex_diag_dir) - 1u] = '\0';
        }
#endif
        fprintf(stderr,
                "[rsx-vertex] mode=%s features=0x%X "
                "(startup-selected)\n",
                ld_vertex_mode_name(), g.vertex_features);
    }
    g_ld_flip_requested = 0;
    g_ld_flip_consumed = 0;
    g_ld_last_requested_buffer = UINT32_MAX;
    g_ld_last_consumed_buffer = UINT32_MAX;
    g_ld_last_present_target = UINT32_MAX;
#if !defined(YZ_PERF_CLEAN)
    g_ld_surface_generation = 0;
    g_ld_surface_resource_serial = 0;
    g_ld_guest_blit_generation = 0;
    g_ld_present_copy_generation = 0;
    g_ld_vertex_constant_ring_recycles = 0;
    g_ld_frame_vertex_constant_ring_recycles = 0;
    g_ld_fifo_get = 0;
    g_ld_fifo_put = 0;
    InterlockedExchange(&g_ld_diag_post_movie_pending, 0);
    InterlockedExchange(&g_ld_diag_post_movie_presents, 0);
#endif
    g_ld_last_dump_fingerprint = 0;
    memset(g_ld_layout_cache, 0, sizeof(g_ld_layout_cache));
    g_ld_layout_cache_count = 0;

    ld_enable_debug_layer();
    ld_enable_dred();
    IDXGIFactory4* factory = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory))) return -1;
    /* The GPU (fix 109). A NULL adapter is Windows' default one, and on a laptop with two GPUs
     * (Optimus: an Intel chip drives the screen, an NVIDIA / AMD one renders) that is usually the
     * integrated chip: a GTX 1070 laptop ran the tutorial at ~36 fps on its UHD 630 and hung there.
     * Ask DXGI for the high-performance GPU first, as rsx_d3d12_backend.c does. DES_GPU=integrated
     * (or LD_GPU=integrated) picks the low-power one instead. The swap chain stays on the screen's
     * adapter; Windows copies the frames across, as for any game on such a laptop. */
    {
        const char* ge = getenv("LD_GPU");
        if (!ge) ge = getenv("DES_GPU");
        const int low = ge && (ge[0] == 'i' || ge[0] == 'I' || ge[0] == 'l' || ge[0] == 'L');
        IDXGIFactory6* f6 = NULL;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(factory, &IID_IDXGIFactory6, (void**)&f6)) && f6) {
            IDXGIAdapter1* ad = NULL;
            for (UINT ai = 0; !g.dev && f6->lpVtbl->EnumAdapterByGpuPreference(f6, ai,
                     low ? DXGI_GPU_PREFERENCE_MINIMUM_POWER : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                     &IID_IDXGIAdapter1, (void**)&ad) != DXGI_ERROR_NOT_FOUND; ai++) {
                DXGI_ADAPTER_DESC1 d;
                if (SUCCEEDED(ad->lpVtbl->GetDesc1(ad, &d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                                                (void**)&g.dev)))
                    fprintf(stderr, "[gpu] %ls (%llu MB own memory, vendor %04X)%s\n", d.Description,
                            (unsigned long long)(d.DedicatedVideoMemory >> 20), d.VendorId,
                            low ? " -- the low-power GPU (DES_GPU=integrated)" : "");
                ad->lpVtbl->Release(ad); ad = NULL;
            }
            f6->lpVtbl->Release(f6);
        }
    }
    if (!g.dev) {   /* Windows before 1803 (no IDXGIFactory6), or no adapter took it: the default one */
        if (FAILED(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&g.dev))) {
            factory->lpVtbl->Release(factory); return -1;
        }
        fprintf(stderr, "[gpu] Windows' default GPU\n");
    }
#if defined(YZ_PERF_PROFILE)
    {
        LUID luid = {0};
        g.dev->lpVtbl->GetAdapterLuid(g.dev, &luid);
        factory->lpVtbl->EnumAdapterByLuid(
            factory, luid, &IID_IDXGIAdapter3,
            (void**)&g_ld_profile.adapter);
    }
#endif
    { LUID luid = {0};   /* fix 129: memory use for the slow-submit notes */
      g.dev->lpVtbl->GetAdapterLuid(g.dev, &luid);
      if (FAILED(factory->lpVtbl->EnumAdapterByLuid(factory, luid, &IID_IDXGIAdapter3, (void**)&g_ld_adapter3)))
          g_ld_adapter3 = NULL; }
    ld_open_info_queue();
    D3D12_COMMAND_QUEUE_DESC qd = {0};
    g.dev->lpVtbl->CreateCommandQueue(g.dev, &qd, &IID_ID3D12CommandQueue, (void**)&g.queue);
    g.dev->lpVtbl->CreateCommandAllocator(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                          &IID_ID3D12CommandAllocator, (void**)&g.alloc);
    g.dev->lpVtbl->CreateCommandList(g.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc, NULL,
                                     &IID_ID3D12GraphicsCommandList, (void**)&g.list);
    if (g.queue) g.queue->lpVtbl->SetName(g.queue, L"rsx-live-queue");
    if (g.list) g.list->lpVtbl->SetName(g.list, L"rsx-live-list");
    g.dev->lpVtbl->CreateFence(g.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&g.fence);
    g.fence_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (g.list && g.fence) { ld_ts_open(); ld_warm_start(); }   /* GPU timing + power smoothing (fix 203) */

    /* swap chain bound to the runtime's HWND */
    DXGI_SWAP_CHAIN_DESC1 scd = {0};
    scd.Width = width; scd.Height = height; scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1; scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = ld_swap_count(); scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    /* LD_ALLOW_TEARING=1 (DES_VRR, the launcher's G-Sync / FreeSync box): a vsync-off present may tear, which
     * is what lets a variable-refresh monitor show each frame when it is ready; without it the flip model
     * composes the frame at the next refresh. Off by default (on a screen without VRR it tears). */
    { const char* e = getenv("LD_ALLOW_TEARING");
      if (e && e[0] == '1') {
          IDXGIFactory5* f5 = NULL;
          BOOL ok = FALSE;
          if (SUCCEEDED(factory->lpVtbl->QueryInterface(factory, &IID_IDXGIFactory5, (void**)&f5)) && f5) {
              if (FAILED(f5->lpVtbl->CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &ok, sizeof ok)))
                  ok = FALSE;
              f5->lpVtbl->Release(f5);
          }
          g_ld_tearing = ok ? 1 : 0;
          fprintf(stderr, "[present] G-Sync / FreeSync (tearing allowed): %s\n",
                  ok ? "on" : "not supported on this PC, off");
      } }
    if (g_ld_tearing) scd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    if (ld_frame_latency()) scd.Flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;   /* fix 134 */
    IDXGISwapChain1* sc1 = NULL;
    if (FAILED(factory->lpVtbl->CreateSwapChainForHwnd(factory, (IUnknown*)g.queue,
            (HWND)hwnd, &scd, NULL, NULL, &sc1))) {
        factory->lpVtbl->Release(factory); return -1;
    }
    sc1->lpVtbl->QueryInterface(sc1, &IID_IDXGISwapChain3, (void**)&g.swap);
    sc1->lpVtbl->Release(sc1);
    if (g.swap && ld_frame_latency()) {   /* fix 134: at most LD_FRAME_LATENCY frames queued (vsync presents) */
        g.swap->lpVtbl->SetMaximumFrameLatency(g.swap, (UINT)ld_frame_latency());
        g_ld_latency_wait = g.swap->lpVtbl->GetFrameLatencyWaitableObject(g.swap);
        fprintf(stderr, "[present] frame queue capped at %d (LD_FRAME_LATENCY)%s\n", ld_frame_latency(),
                g_ld_latency_wait ? "" : " -- no waitable object, cap off");
    }
    /* Alt+Enter is the window's borderless toggle (rsx_null_backend.c, fix 69), not DXGI's
     * exclusive-fullscreen switch, which would change the display mode under the vblank lock. */
    factory->lpVtbl->MakeWindowAssociation(factory, (HWND)hwnd, DXGI_MWA_NO_ALT_ENTER);
    g_ld_hwnd = (HWND)hwnd; g_ld_out_w = width; g_ld_out_h = height;
    { const char* e = getenv("LD_TEST_CLIENT");   /* TEST (fix 74): window client size, e.g. 1720x720 */
      unsigned cw = 0, ch = 0;
      if (e && sscanf(e, "%ux%u", &cw, &ch) == 2 && cw && ch) {
          RECT r = { 0, 0, (LONG)cw, (LONG)ch };
          AdjustWindowRect(&r, (DWORD)GetWindowLongA((HWND)hwnd, GWL_STYLE), FALSE);
          SetWindowPos((HWND)hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top,
                       SWP_NOMOVE | SWP_NOZORDER | SWP_ASYNCWINDOWPOS);
      } }
    if (g.swap) ldvb_start();   /* NOTES fix 53 */
    factory->lpVtbl->Release(factory);

    /* RTV heap: [0..LD_SWAP_BUFFERS) backbuffers (ld_swap_count() of them used), then the surface cache */
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = LD_SWAP_BUFFERS + MAX_SURFACES + 4;   /* + the picture options' four targets (LD_RTV_POST) */
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&g.rtv_heap);
    g.rtv_step = g.dev->lpVtbl->GetDescriptorHandleIncrementSize(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (u32 i = 0; i < ld_swap_count(); i++) {
        g.swap->lpVtbl->GetBuffer(g.swap, i, &IID_ID3D12Resource, (void**)&g.backbuf[i]);
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, g.backbuf[i], NULL, rtv_handle(i));
    }

    /* upload arena */
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = UPLOAD_SIZE;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g.upload);
    D3D12_RANGE rr = {0, 0};
    g.upload->lpVtbl->Map(g.upload, 0, &rr, (void**)&g.upload_mapped);

    bd.Width = VERT_BUFFER_SIZE;
    g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g.vb);
    g.vb->lpVtbl->Map(g.vb, 0, &rr, (void**)&g.vb_mapped);

    bd.Width = INDEX_BUFFER_SIZE;
    g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g.ib);
    g.ib->lpVtbl->Map(g.ib, 0, &rr, (void**)&g.ib_mapped);

    bd.Width = CB_RING_BYTES;
    g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g.cb);
    g.cb->lpVtbl->Map(g.cb, 0, &rr, (void**)&g.cb_mapped);

    bd.Width = PS_CB_RING_BYTES;
    g.dev->lpVtbl->CreateCommittedResource(
        g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
        D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
        &IID_ID3D12Resource, (void**)&g.ps_cb);
    if (g.ps_cb)
        g.ps_cb->lpVtbl->Map(
            g.ps_cb, 0, &rr, (void**)&g.ps_cb_mapped);

    /* SRV heaps */
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = SRV_CPU_HEAP_SLOTS; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&g.srv_cpu_heap);
    hd.NumDescriptors = SRV_RING_TABLES * SRV_TABLE_SIZE
                        + LD_PRES_TABLES * SRV_TABLE_SIZE    /* + the scaled present's own (ld_present_table) */
                        + SRV_TABLE_SIZE                     /* + the image overlay's own (SRV_OVI_TABLE) */
                        + LD_POST_TABLES * SRV_TABLE_SIZE;   /* + the picture options' (SRV_POST_TABLE0) */
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &hd, &IID_ID3D12DescriptorHeap, (void**)&g.srv_heap);
    g.srv_step = g.dev->lpVtbl->GetDescriptorHandleIncrementSize(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    /* sampler heaps */
    D3D12_DESCRIPTOR_HEAP_DESC shd = {0};
    shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    shd.NumDescriptors = SMP_CACHE_SLOTS + 1; shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &shd, &IID_ID3D12DescriptorHeap, (void**)&g.smp_cpu_heap);
    shd.NumDescriptors = SMP_RING_TABLES * SMP_TABLE_SIZE;
    shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &shd, &IID_ID3D12DescriptorHeap, (void**)&g.smp_heap);
    g.smp_step = g.dev->lpVtbl->GetDescriptorHandleIncrementSize(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    /* Fail init (fall back to null present) rather than crash later if any
     * shader-visible/CPU descriptor heap didn't create -- e.g. an over-limit
     * sampler heap would return NULL here and fault in sampler_table. */
    if (!g.srv_cpu_heap || !g.srv_heap || !g.smp_cpu_heap || !g.smp_heap) {
        fprintf(stderr, "[live-draw] descriptor heap alloc failed "
                "(srv_cpu=%p srv=%p smp_cpu=%p smp=%p)\n",
                (void*)g.srv_cpu_heap, (void*)g.srv_heap,
                (void*)g.smp_cpu_heap, (void*)g.smp_heap);
        return -1;
    }
    /* fix 116: the start handles, once (see ld_state) */
    g.srv_cpu_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_cpu_heap, &g.srv_cpu_start);
    g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_heap, &g.srv_heap_cpu_start);
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.srv_heap, &g.srv_heap_gpu_start);
    g.smp_cpu_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.smp_cpu_heap, &g.smp_cpu_start);
    g.smp_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.smp_heap, &g.smp_heap_cpu_start);
    g.smp_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.smp_heap, &g.smp_heap_gpu_start);
    {
        D3D12_SAMPLER_DESC def = {0};
        def.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        def.AddressU = def.AddressV = def.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        def.MaxLOD = D3D12_FLOAT32_MAX; def.MaxAnisotropy = 1;
        g.dev->lpVtbl->CreateSampler(g.dev, &def, smp_cpu(SMP_DEFAULT));
    }

    /* depth */
    D3D12_DESCRIPTOR_HEAP_DESC dhd = {0};
    dhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dhd.NumDescriptors = 1 + MAX_SURFACES;
    g.dev->lpVtbl->CreateDescriptorHeap(g.dev, &dhd, &IID_ID3D12DescriptorHeap, (void**)&g.dsv_heap);
    g.dsv_step = g.dev->lpVtbl->GetDescriptorHandleIncrementSize(
        g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    {
        D3D12_HEAP_PROPERTIES dhp = {0}; dhp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC drd = {0};
        drd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        drd.Width = ld_sd(width, ld_res_scale()); drd.Height = ld_sd(height, ld_res_scale()); drd.DepthOrArraySize = 1;
        drd.MipLevels = 1; drd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; drd.SampleDesc.Count = 1;
        drd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE dcv = {0}; dcv.Format = drd.Format; dcv.DepthStencil.Depth = 1.0f;
        if (SUCCEEDED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &dhp, D3D12_HEAP_FLAG_NONE, &drd,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &dcv, &IID_ID3D12Resource, (void**)&g.depth))) {
            D3D12_CPU_DESCRIPTOR_HANDLE dh;
            g.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.dsv_heap, &dh);
            g.dev->lpVtbl->CreateDepthStencilView(g.dev, g.depth, NULL, dh);
        } else {
            g.depth = NULL;
        }
    }

    if (make_root_signature() != 0 ||
        make_depth_snapshot_pipeline() != 0)
        return -1;

    static const u8 white[4] = {255, 255, 255, 255};
    g.white_tex = create_texture_rgba(white, 1, 1);
    if (g.white_tex) srv_write(SRV_WHITE, g.white_tex);

    /* dispatcher + sink */
    rsx_dispatch_sink sink = {0};
    sink.user = &g;
    sink.clear = sink_clear;
    sink.begin = sink_begin;
    sink.end = sink_end;
    sink.draw_arrays = sink_draw_arrays;
    sink.inline_array = sink_inline_array;
    sink.draw_index_array = sink_draw_index;
    sink.flip = sink_flip;
    rsx_dispatch_init(&g.rsx, &sink);
    vpm.valid = 0;   /* fix 115: rsx_dispatch_init clears vp[] without a generation bump */

    /* Fix 63: shader cache into memory in the background (the logos and first load hide it). */
    { const char* e = getenv("RSX_SHADER_PRELOAD");
      if (!(e && *e == '0') && shader_disk_cache_prepare()) {
          HANDLE t = CreateThread(NULL, 0, shader_disk_preload, NULL, 0, NULL);
          if (t) { SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(t); }
      } }

    { extern void (*g_gcm_live_method_run)(u32, u32, int, const u32*, u32);   /* fix 117 */
      const char* e = getenv("LD_METHOD_RUN");
      if (!(e && *e == '0')) g_gcm_live_method_run = ld_method_run; }
    g.ready = 1;
    g.enabled = 1;
    return 0;
}

void rsx_live_draw_seed_registers(const u32* regs, u32 count)
{
    if (g.ready) rsx_dispatch_seed_registers(&g.rsx, regs, count);
}
void rsx_live_draw_seed_transform_program(const u32* words, u32 count)
{
    if (g.ready) rsx_dispatch_seed_transform_program(&g.rsx, words, count);
}
void rsx_live_draw_seed_transform_constants(const u32* words, u32 count)
{
    if (g.ready) rsx_dispatch_seed_transform_constants(&g.rsx, words, count);
}

void rsx_live_draw_set_display_buffer(
    u32 buffer_id, u32 location, u32 offset, u32 pitch, u32 width, u32 height)
{
    if (buffer_id >= 8) return;
    display_buffer_t* display = &g.display_buffers[buffer_id];
    display->location = location;
    display->offset = offset;
    display->pitch = pitch;
    display->width = width;
    display->height = height;
    display->valid = width && height;
    display->resolve_src = 0;
    fprintf(stderr,
            "[live-draw] display buffer %u = loc%u:0x%08X pitch=%u %ux%u\n",
            buffer_id, location, offset, pitch, width, height);
}

static int g_ld_state_trace = -1;   /* RSX_VERTEX_STATE_TRACE; file scope since fix 117 */
void rsx_live_draw_method(u32 method, u32 arg)
{
    /* Bounded ingress trace for the a010 live-vs-capture comparison.  Keep the
     * raw method (including its FIFO subchannel bits) visible: if an SPU-built
     * command list binds NV4097 on a different subchannel, feeding the raw
     * 0x2xxx-shifted method into the canonical dispatcher silently stores the
     * state in the wrong register bank. */
    static u32 state_trace_lines = 0;
    if (g_ld_state_trace < 0)
        g_ld_state_trace = getenv("RSX_VERTEX_STATE_TRACE") ? 1 : 0;
    const int state_trace = g_ld_state_trace;
    if (state_trace && state_trace_lines < 512) {
        const u32 canonical = method & 0x1FFCu;
        const int vertex_texture =
            canonical >= 0x0900u && canonical < 0x0980u;
        const int vertex_format =
            canonical >= 0x1740u && canonical < 0x1780u;
        const int frequency_divider = canonical == 0x1FC0u;
        if (vertex_texture || vertex_format || frequency_divider) {
            fprintf(stderr,
                    "[rsx-vstate] frame=%u raw=0x%04X sub=%u canonical=0x%04X "
                    "arg=0x%08X\n",
                    g_ld_frames, method & 0xFFFFu, (method >> 13) & 7u,
                    canonical, arg);
            fflush(stderr);
            state_trace_lines++;
        }
    }

    const int composite = ld_movie_composite_ui_enabled();
    const int serialized = composite || g_ld_debug_layer_enabled;
    if (serialized) {
        for (;;) {
            if (g_ld_movie_mode || g_ld_host_waiting) {
                while (g_ld_host_waiting)
                    SwitchToThread();
                AcquireSRWLockExclusive(&g_ld_access_lock);
                if (!g.ready) {
                    ReleaseSRWLockExclusive(&g_ld_access_lock);
                    return;
                }
                if (g_ld_movie_mode && !composite) {
                    if (g_ld_movie_track_rsx < 0)
                        g_ld_movie_track_rsx =
                            getenv("RSX_MOVIE_TRACK") ? 1 : 0;
                    if (!g_ld_movie_track_rsx) {
                        ReleaseSRWLockExclusive(&g_ld_access_lock);
                        return;
                    }
                }
                { if (ld_occ_wants(method)) ld_occ_method(method, arg); rsx_dispatch_method(&g.rsx, method, arg); }
                ReleaseSRWLockExclusive(&g_ld_access_lock);
                return;
            }
            InterlockedIncrement(&g_ld_guest_active);
            MemoryBarrier();
            if (!g_ld_movie_mode && !g_ld_host_waiting) {
                if (g.ready)
                    { if (ld_occ_wants(method)) ld_occ_method(method, arg); rsx_dispatch_method(&g.rsx, method, arg); }
                InterlockedDecrement(&g_ld_guest_active);
                return;
            }
            InterlockedDecrement(&g_ld_guest_active);
        }
    }

    if (!g.ready) return;
    if (g_ld_movie_mode) {
        if (g_ld_movie_track_rsx < 0)
            g_ld_movie_track_rsx = getenv("RSX_MOVIE_TRACK") ? 1 : 0;
        if (!g_ld_movie_track_rsx) return;
    }
    { if (ld_occ_wants(method)) ld_occ_method(method, arg); rsx_dispatch_method(&g.rsx, method, arg); }
}

/* fix 117: the words of one FIFO header (cellGcmSys.c's walker, g_gcm_live_method_run), args big-endian at
 * be[]. Word for word what rsx_live_draw_method(sb | method_k, arg_k) does: whenever any of its other paths
 * could apply -- the vertex-state trace, the serialised movie-composite / debug-layer path, not ready,
 * movie mode, an occlusion method -- the word goes through rsx_live_draw_method itself; otherwise it is
 * rsx_dispatch_method, done by rsx_dispatch_method_run, which re-checks movie mode and readiness before
 * every word and returns after any word that may have reached a sink. LD_METHOD_RUN=0 = off. */
static void ld_method_run(u32 sb, u32 method, int incr, const u32* be, u32 count)
{
    if (g_ld_state_trace < 0) g_ld_state_trace = getenv("RSX_VERTEX_STATE_TRACE") ? 1 : 0;
    for (u32 k = 0; k < count; ) {
        const u32 mk = incr ? method + 4u * k : method;
        if (g_ld_state_trace || ld_movie_composite_ui_enabled() || g_ld_debug_layer_enabled ||
            !g.ready || g_ld_movie_mode || ld_occ_wants(mk)) {
            u32 a; memcpy(&a, be + k, 4);
            rsx_live_draw_method(sb | mk, _byteswap_ulong(a));
            k++;
            continue;
        }
        u32 e = k + 1;
        if (incr) while (e < count && !ld_occ_wants(method + 4u * e)) e++;
        else e = count;
        k += rsx_dispatch_method_run(&g.rsx, sb, mk, incr, be + k, e - k, &g_ld_movie_mode, (const volatile int*)&g.ready);
    }
}

void rsx_live_draw_set_movie_mode(int on)
{
    static unsigned long long suppressed_at_start = 0;
    const int composite = ld_movie_composite_ui_enabled();
    const int serialized = composite || g_ld_debug_layer_enabled;
    if (on && rsx_live_draw_a010_probe_active()) {
        fprintf(stderr,
                "[a010-probe] END movie-mode live_frame=%u elapsed_frames=%u "
                "surfaces=%u samples=%u touched=0x%016llX\n",
                g_ld_frames, g_ld_frames - g_ld_a010_probe_start_frame,
                g.n_surfaces, g_ld_a010_probe_sample,
                (unsigned long long)g_ld_a010_probe_touched);
        fflush(stderr);
        InterlockedExchange(&g_ld_a010_probe_active, 0);
    }
    if (serialized) {
        InterlockedExchange(&g_ld_host_waiting, 1);
        if (on) InterlockedExchange((volatile LONG*)&g_ld_movie_mode, 1);
        while (InterlockedCompareExchange(&g_ld_guest_active, 0, 0) != 0)
            SwitchToThread();
        AcquireSRWLockExclusive(&g_ld_access_lock);
    }
    if (on) {
        suppressed_at_start = g_ld_stats.packets_movie;
        if (composite) ld_movie_overlay_begin();
        else g_ld_movie_mode = 1;
    } else {
        if (composite) {
            g.movie_overlay_valid = 0;
            /* Do not expose a partially rendered auth/fade surface between
             * the last host movie frame and the next clean guest scene. */
            ld_flush(LD_FLUSH_MOVIE);
            const float black[4] = {0, 0, 0, 1};
            for (u32 i = 0; i < g.n_surfaces; i++) {
                g.list->lpVtbl->ClearRenderTargetView(
                    g.list, rtv_handle(LD_SWAP_BUFFERS + i), black, 0, NULL);
                ld_surface_note_write(i, LD_SURFACE_WRITE_OTHER);
            }
            if (g.n_surfaces) ld_flush(LD_FLUSH_MOVIE);
            ld_movie_reset_rings();
            InterlockedExchange((volatile LONG*)&g_ld_movie_mode, 0);
            fprintf(stderr, "[movie-ui] compositor disarmed after %llu guest overlays\n",
                    (unsigned long long)g.movie_overlay_frames);
            fflush(stderr);
        } else {
            g_ld_movie_mode = 0;
        }
        if (!composite && g_ld_movie_track_rsx > 0) {
            fprintf(stderr,
                    "[live-draw] movie handoff: tracked RSX state, suppressed %llu guest draw packets\n",
                    g_ld_stats.packets_movie - suppressed_at_start);
            fflush(stderr);
        }
#if !defined(YZ_PERF_CLEAN)
        if (g.vertex_diag_dir[0]) {
            InterlockedExchange(&g_ld_diag_post_movie_presents, 0);
            InterlockedExchange(&g_ld_diag_post_movie_pending, 1);
        }
#endif
    }
    ld_vertex_diag_emit(on ? "movie-begin" : "movie-end", 0);
    if (serialized) {
        ReleaseSRWLockExclusive(&g_ld_access_lock);
        InterlockedExchange(&g_ld_host_waiting, 0);
    }
}

u32 rsx_live_draw_get_frames(void) { return g_ld_frames; }

void rsx_live_draw_set_fifo_position(u32 get, u32 put)
{
#if defined(YZ_PERF_CLEAN)
    (void)get;
    (void)put;
#else
    g_ld_fifo_get = get;
    g_ld_fifo_put = put;
#endif
}

void rsx_live_draw_note_inline_transfer(u32 dma, u32 offset, u32 value)
{
#if defined(YZ_PERF_CLEAN)
    (void)dma;
    (void)offset;
    (void)value;
#else
    if (!g.ready || !yz_frontier_trace_is_armed())
        return;
    const u32 location = dma == 0xFEED0000u ? 0u :
                         dma == 0xFEED0001u ? 1u : UINT32_MAX;
    if (location == UINT32_MAX)
        return;
    for (u32 i = 0; i < g.n_surfaces; ++i) {
        surface_t* surface = &g.surfaces[i];
        const u64 begin = surface->offset;
        const u64 end = begin + (u64)surface->w * surface->h * 4u;
        if (surface->location != location || offset < begin || offset >= end)
            continue;
        surface->last_guest_blit_generation = ++g_ld_guest_blit_generation;
        yz_frontier_trace_emit(
            YZ_FT_PARITY_GUEST_BLIT, i, location,
            surface->last_guest_blit_generation, offset, value,
            g_ld_fifo_get, g_ld_fifo_put, surface->last_write_generation);
    }
#endif
}

void* rsx_live_draw_get_present_thread_handle(void)
{
#if defined(YZ_PPU_SAMPLE)
    return (void*)InterlockedCompareExchangePointer(
        (PVOID volatile*)&g_ld_present_thread_handle, NULL, NULL);
#else
    return NULL;
#endif
}

static u32 g_ld_last_frame_draws = 0;
/* Draws in the last COMPLETED frame (title-bar telemetry: distinguishes
 * "presenting fresh content" from "flipping a static image" -- the dead
 * journal-consumer limp state renders ~0 draws/frame while flips tick). */
u32 rsx_live_draw_get_last_draws(void) { return g_ld_last_frame_draws; }
/* The internal resolution scale in use (DES_RES_SCALE / LD_RES_SCALE, fix 74), for the window title:
 * the title's size is the game's own framebuffer, which made a 4x run look like 1280x720 (GitHub #19). */
u32 rsx_live_draw_get_res_scale(void) { return ld_res_scale() / 4u; }   /* whole part */
u32 rsx_live_draw_get_res_scale_q(void) { return ld_res_scale(); }      /* quarters (fix 108) */

double rsx_live_draw_get_present_fps(void)
{
    const u64 total = g_ld_present_total;
    if (total < 2u || g_ld_qpc_frequency <= 0)
        return 0.0;

    const u64 available =
        total < LD_PRESENT_RING_CAP ? total : LD_PRESENT_RING_CAP;
    const ld_present_sample* newest =
        &g_ld_present_ring[(total - 1u) & (LD_PRESENT_RING_CAP - 1u)];
    if (newest->present_id != total)
        return 0.0;

    const ld_present_sample* oldest = newest;
    u64 intervals = 0;
    for (u64 back = 1u; back < available; ++back) {
        const u64 present_id = total - back;
        const ld_present_sample* candidate =
            &g_ld_present_ring[(present_id - 1u) &
                               (LD_PRESENT_RING_CAP - 1u)];
        if (candidate->present_id != present_id)
            break;
        oldest = candidate;
        intervals = back;
        const double elapsed =
            (double)(newest->qpc - oldest->qpc) /
            (double)g_ld_qpc_frequency;
        /*
         * Keep at least a 15-second view and about 30 intervals when possible;
         * cap at 30 seconds so sub-1-FPS operation still updates usefully.
         */
        if (elapsed >= 30.0 || (elapsed >= 15.0 && intervals >= 30u))
            break;
    }

    const LONGLONG ticks = newest->qpc - oldest->qpc;
    return intervals != 0u && ticks > 0
        ? (double)intervals * (double)g_ld_qpc_frequency / (double)ticks
        : 0.0;
}

void rsx_live_draw_dump_present_samples(void)
{
    ld_present_measure_dump();
}

/* Present a host-decoded RGBA8 frame to the window: copy it straight into the
 * swap-chain backbuffer (both R8G8B8A8_UNORM at the swap size) and Present.
 * The frame is clamped to the backbuffer size. Call from a single thread with
 * movie mode on (so guest draws don't touch g.list). */
void rsx_live_draw_present_rgba(const uint8_t* rgba, u32 w, u32 h)
{
    const int composite = ld_movie_composite_ui_enabled();
    const int serialized = composite || g_ld_debug_layer_enabled;
    if (serialized) {
        InterlockedExchange(&g_ld_host_waiting, 1);
        AcquireSRWLockExclusive(&g_ld_access_lock);
    }
    if (!g.ready || !rgba) {
        if (serialized) {
            ReleaseSRWLockExclusive(&g_ld_access_lock);
            InterlockedExchange(&g_ld_host_waiting, 0);
        }
        return;
    }
    if (composite && !ld_movie_overlay_ensure()) {
        ReleaseSRWLockExclusive(&g_ld_access_lock);
        InterlockedExchange(&g_ld_host_waiting, 0);
        return;
    }
    if (w > g.width)  w = g.width;
    if (h > g.height) h = g.height;
    const u32 pitch = (w * 4 + 255) & ~255u;          /* D3D12 copy pitch align */
    if ((UINT64)pitch * h > UPLOAD_SIZE) {
        if (serialized) {
            ReleaseSRWLockExclusive(&g_ld_access_lock);
            InterlockedExchange(&g_ld_host_waiting, 0);
        }
        return;
    }

    u8* host_upload = composite ? g.movie_upload_mapped : g.upload_mapped;
    for (u32 y = 0; y < h; y++) {
        u8* dstrow = host_upload + (size_t)y * pitch;
        memcpy(dstrow, rgba + (size_t)y * w * 4, (size_t)w * 4);
        if (composite && g.movie_overlay_valid && g.movie_overlay_rgba &&
            g.movie_overlay_mask) {
            const u8* ov = g.movie_overlay_rgba + (size_t)y * g.width * 4;
            const u8* mask =
                g.movie_overlay_mask + (size_t)y * g.width;
            for (u32 x = 0; x < w; x++, ov += 4) {
                const int coverage = mask[x];
                if (!coverage) continue;
                u8* out = dstrow + (size_t)x * 4;
                if (coverage == 1) {
                    out[0] = (u8)((out[0] * 64 + 127) / 255);
                    out[1] = (u8)((out[1] * 64 + 127) / 255);
                    out[2] = (u8)((out[2] * 64 + 127) / 255);
                    continue;
                }
                const int white = ov[0] > ov[1]
                    ? (ov[0] > ov[2] ? ov[0] : ov[2])
                    : (ov[1] > ov[2] ? ov[1] : ov[2]);
                for (int c = 0; c < 3; c++) {
                    const int v =
                        (white * coverage +
                         out[c] * (255 - coverage) + 127) / 255;
                    out[c] = (u8)v;
                }
                out[3] = 255;
            }
        }
    }

    const u32 bbi = g.swap->lpVtbl->GetCurrentBackBufferIndex(g.swap);
    ID3D12Resource* bb = g.backbuf[bbi];

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = bb; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
    src.pResource = composite ? g.movie_upload : g.upload;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = 0;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    src.PlacedFootprint.Footprint.Width = w;
    src.PlacedFootprint.Footprint.Height = h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    ld_flush(LD_FLUSH_MOVIE_PRESENT);
    {
        const HRESULT present_hr = g.swap->lpVtbl->Present(g.swap, 1, 0);
        if (SUCCEEDED(present_hr))
            ld_present_measure_record(g_ld_frames);
        else {
            fprintf(stderr,
                    "[d3d-fail] movie Present hr=0x%08lX frame=%u\n",
                    (unsigned long)present_hr, g_ld_frames);
            ld_dump_dred("MoviePresent", present_hr);
            g.ready = 0;
        }
    }
    if (serialized) {
        ReleaseSRWLockExclusive(&g_ld_access_lock);
        InterlockedExchange(&g_ld_host_waiting, 0);
    }
}

/* Env-gated (RSX_DUMP) framebuffer dump: read the current color surface back
 * and write a binary PPM. Self-contained -- creates + releases its own readback
 * buffer, so no init/struct changes. Uses g.list which ld_flush leaves open. */
/* Readback texel -> 8-bit RGB.  This title renders HDR into FP16 targets, so a
 * dump has to tone it down rather than reinterpret the bytes.  Reinhard keeps
 * the whole range visible without pretending to match the guest tonemapper. */
static void ld_dump_texel_rgb(const u8* p, int fp16, u8* out)
{
    if (!fp16) { out[0] = p[0]; out[1] = p[1]; out[2] = p[2]; return; }
    for (int c = 0; c < 3; c++) {
        const u16 h = (u16)(p[c * 2] | (p[c * 2 + 1] << 8));
        const int ex = (h >> 10) & 0x1F, ma = h & 0x3FF;
        float f;
        if (ex == 0)       f = (float)ma * (1.0f / 16384.0f) * (1.0f / 64.0f);
        else if (ex == 31) f = 65504.0f;
        else { f = 1.0f + (float)ma / 1024.0f;
               int k = ex - 15;
               while (k > 0) { f *= 2.0f; k--; }
               while (k < 0) { f *= 0.5f; k++; } }
        if (h & 0x8000) f = 0.0f;
        f = f / (1.0f + f);                          /* Reinhard */
        out[c] = (u8)(f * 255.0f + 0.5f);
    }
}

/* --record: when set, ld_dump_surface_ppm appends to this ffmpeg pipe instead
 * of opening `path`, and skips its per-dump diagnostics (every frame goes
 * through here while recording). */
static FILE* g_ld_record_to;

/* Render-target write-back for small FP32 targets. Live-draw keeps render targets on the host, but a
 * game may read one with the CPU: Demon's Souls reduces scene luminance into 16x16 F_X32 targets in
 * local memory and its auto-exposure reads them back. Nothing ever reached guest memory, the CPU read 0
 * and the exposure (shader global 0x87.x) stayed 0 -- a black world (NOTES fix 20/21). At each present
 * the small FP32 surfaces are copied into persistent readback buffers before the present flush and
 * stored into guest memory (big-endian floats, at the guest pitch) after it, so the CPU sees the
 * result one flip later, as it would on the console. LD_RT_WRITEBACK=0 = off;
 * LD_RT_WRITEBACK_MAX=<texels> (default 4096) caps the surface size; LD_RT_WRITEBACK_DBG=1 logs.
 * Only a surface drawn, cleared or copied into since its last write-back is stored: the GPU writes
 * memory only when it renders. Storing every small FP32 surface ever seen kept writing the targets of a
 * finished session after quit-to-title; the game's local-memory heap (DLRegularHeap 0x1AD6370) had
 * reused them for block headers, its free lists picked up luminance floats as links (-11.8 =
 * 0xC13CED98) and it overwrote live data -- the final-copy quad at local 0xD0 (black screen), vertex
 * buffers (stretched triangles). NOTES fix 31. */
static struct { ID3D12Resource* rb; u32 size, pitch, w, h, texel, location, offset, guest_pitch, wgen; int pending; }
    g_ld_wb[MAX_SURFACES];
static int ld_wb_pending(u32 i) { return i < MAX_SURFACES && g_ld_wb[i].pending; }
static int ld_wb_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_RT_WRITEBACK"); on = (e && e[0] == '0') ? 0 : 1; }
    return on;
}
/* Record surface i's copy if it is a write-back target rendered since its last
 * one; 1 if a copy was recorded. */
static int ld_rt_writeback_record_one(u32 i)
{
    if (!ld_wb_on() || i >= g.n_surfaces || i >= MAX_SURFACES) return 0;
    static u32 max_texels;
    if (!max_texels) { const char* e = getenv("LD_RT_WRITEBACK_MAX"); max_texels = e ? (u32)atoi(e) : 4096u;
                       if (!max_texels) max_texels = 4096u; }
    {
        surface_t* sf = &g.surfaces[i];
        const u32 texel = sf->fmt == DXGI_FORMAT_R32_FLOAT ? 4u :
                          sf->fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16u : 0u;
        if (!texel || !sf->tex || !sf->w || !sf->h || sf->w * sf->h > max_texels || sf->sq != 4) return 0;
        if (g_ld_wb[i].rb && g_ld_wb[i].wgen == sf->swin_wgen) return 0;   /* not rendered since */
        const u32 pitch = (sf->w * texel + 255) & ~255u;
        const u32 size = pitch * sf->h;
        if (g_ld_wb[i].rb && g_ld_wb[i].size < size) { retire_texture(g_ld_wb[i].rb); g_ld_wb[i].rb = NULL; }
        if (!g_ld_wb[i].rb) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size;
            bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
            bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&g_ld_wb[i].rb)))
                { g_ld_wb[i].rb = NULL; return 0; }
            g_ld_wb[i].size = size;
        }
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = sf->tex;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
        D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
        src.pResource = sf->tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = g_ld_wb[i].rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format = sf->fmt;
        dst.PlacedFootprint.Footprint.Width = sf->w;
        dst.PlacedFootprint.Footprint.Height = sf->h;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = pitch;
        g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
        g_ld_wb[i].pitch = pitch; g_ld_wb[i].w = sf->w; g_ld_wb[i].h = sf->h; g_ld_wb[i].texel = texel;
        g_ld_wb[i].location = sf->location; g_ld_wb[i].offset = sf->offset;
        g_ld_wb[i].guest_pitch = sf->pitch ? sf->pitch : sf->w * texel;
        g_ld_wb[i].wgen = sf->swin_wgen;
        g_ld_wb[i].pending = 1;
    }
    return 1;
}
/* Every write-back target not copied yet; 1 if any copy was recorded. */
static int ld_rt_writeback_record(void)
{
    int any = 0;
    for (u32 i = 0; i < g.n_surfaces && i < MAX_SURFACES; i++) any |= ld_rt_writeback_record_one(i);
    return any;
}
/* After the flush that executed ld_rt_writeback_record's copies. */
static void ld_rt_writeback_commit(void)
{
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("LD_RT_WRITEBACK_DBG") ? 1 : 0;
    for (u32 i = 0; i < MAX_SURFACES; i++) {
        if (!g_ld_wb[i].pending) continue;
        g_ld_wb[i].pending = 0;
        const u32 row = g_ld_wb[i].w * g_ld_wb[i].texel;
        if (g_ld_wb[i].guest_pitch < row) continue;
        u8* gp = (u8*)guest_ptr(g_ld_wb[i].location, g_ld_wb[i].offset,
                                g_ld_wb[i].guest_pitch * (g_ld_wb[i].h - 1) + row);
        if (!gp) continue;
        const u8* px = NULL; D3D12_RANGE rr = {0, (SIZE_T)g_ld_wb[i].size};
        if (FAILED(g_ld_wb[i].rb->lpVtbl->Map(g_ld_wb[i].rb, 0, &rr, (void**)&px))) continue;
        for (u32 y = 0; y < g_ld_wb[i].h; y++) {
            const u32* srow = (const u32*)(px + (SIZE_T)y * g_ld_wb[i].pitch);
            u8* drow = gp + (SIZE_T)y * g_ld_wb[i].guest_pitch;
            for (u32 k = 0; k < row / 4u; k++) {
                const u32 v = srow[k];
                drow[k * 4 + 0] = (u8)(v >> 24); drow[k * 4 + 1] = (u8)(v >> 16);
                drow[k * 4 + 2] = (u8)(v >> 8);  drow[k * 4 + 3] = (u8)v;
            }
        }
        if (dbg) {
            static u32 n_logs;
            if (n_logs++ < 64 || (g_ld_frames % 300) == 0) {
                float f0, fc; memcpy(&f0, px, 4);
                memcpy(&fc, px + (SIZE_T)(g_ld_wb[i].h / 2) * g_ld_wb[i].pitch + (g_ld_wb[i].w / 2) * g_ld_wb[i].texel, 4);
                fprintf(stderr, "[rt-wb] frame %u %u:0x%X %ux%u texel %u -> guest (pitch %u) [0]=%g [mid]=%g\n",
                        g_ld_frames, g_ld_wb[i].location, g_ld_wb[i].offset, g_ld_wb[i].w, g_ld_wb[i].h,
                        g_ld_wb[i].texel, g_ld_wb[i].guest_pitch, f0, fc);
            }
        }
        D3D12_RANGE wr = {0, 0};
        g_ld_wb[i].rb->lpVtbl->Unmap(g_ld_wb[i].rb, 0, &wr);
    }
}

static u64 ld_dump_surface_ppm(const char* path, const surface_t* surface)
{
    ID3D12Resource* rt = surface ? surface->tex : NULL;
    if (!rt) return UINT64_MAX;
    const u32 width = LD_HW(surface);
    const u32 height = LD_HH(surface);
    if (!width || !height) return UINT64_MAX;
    const int fp16 = surface->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
    const u32 texel = fp16 ? 8u : 4u;
    const u32 pitch = (width * texel + 255) & ~255u;             /* 256-align */
    const UINT64 rb_size = (UINT64)pitch * height;

    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = rb_size;
    bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&rb)))
        return UINT64_MAX;

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = rt;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    src.pResource = rt; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = surface->fmt;
    dst.PlacedFootprint.Footprint.Width = width;
    dst.PlacedFootprint.Footprint.Height = height;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);

    ld_flush(LD_FLUSH_READBACK);                   /* copy completes on the GPU */

    u64 nonblack = UINT64_MAX;
    u64 fingerprint = 1469598103934665603ull;
    u8* px = NULL; D3D12_RANGE rr = {0, (SIZE_T)rb_size};
    if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, (void**)&px))) {
        nonblack = 0;
        if (!g_ld_record_to) {   /* raw texels, to tell an FP16 target from 8-bit data read as one */
            const u8* r0 = px + (SIZE_T)(height / 4) * pitch + (width / 4) * texel;
            fprintf(stderr, "[dump-raw] %s fmt=%d texel=%u bytes:", path, (int)surface->fmt, texel);
            for (u32 bi = 0; bi < 16; bi++) fprintf(stderr, " %02X", r0[bi]);
            fprintf(stderr, "\n");
        }
        FILE* f = g_ld_record_to ? g_ld_record_to : fopen(path, "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", width, height);
            for (u32 y = 0; y < height; y++) {
                const u8* row = px + (SIZE_T)y * pitch;
                for (u32 x = 0; x < width; x++) {
                    const u8* pixel = row + x * texel;
                    u8 rgb[3]; ld_dump_texel_rgb(pixel, fp16, rgb);
                    if (rgb[0] || rgb[1] || rgb[2])
                        nonblack++;
                    fingerprint = fnv1a(rgb, 3, fingerprint);
                    fwrite(rgb, 1, 3, f);  /* RGBA->RGB */
                }
            }
            if (f != g_ld_record_to) {
                fclose(f);
                fprintf(stderr, "[live-draw] wrote %s\n", path);
            }
        } else {
            for (u32 y = 0; y < height; y++) {
                const u8* row = px + (SIZE_T)y * pitch;
                for (u32 x = 0; x < width; x++) {
                    const u8* pixel = row + x * texel;
                    u8 rgb[3]; ld_dump_texel_rgb(pixel, fp16, rgb);
                    if (rgb[0] || rgb[1] || rgb[2])
                        nonblack++;
                    fingerprint = fnv1a(rgb, 3, fingerprint);
                }
            }
        }
        D3D12_RANGE wr = {0, 0};
        rb->lpVtbl->Unmap(rb, 0, &wr);
        g_ld_last_dump_fingerprint = fingerprint;
    }
    rb->lpVtbl->Release(rb);
    return nonblack;
}

/* LD_VIDEO=<out.mkv>: a showcase capture of the presented frames that does not slow the game
 * (Demon's Souls NOTES fix 51). LD_RECORD reads every frame back behind a blocking flush; here the
 * copy goes into a ring of readback buffers, is picked up a few presents later once the GPU has
 * passed its fence, and a writer thread pipes it to ffmpeg. Frames land on a fixed LD_VIDEO_FPS grid
 * (default 60) by their present time -- a frame that stayed up longer is repeated -- so the video
 * shows the pacing a viewer saw. LD_VIDEO_FFMPEG=<ffmpeg.exe> (default "ffmpeg" on PATH),
 * LD_VIDEO_ENC=<ffmpeg output codec args> (default NVENC H.264, constant quality 18). Matroska
 * output stays playable when the process is killed instead of exiting. */
#define LD_VIDEO_RING 4
#define LD_VIDEO_QUEUE 12
static struct {
    int on;                       /* 0 unread, 1 on, 2 start at the next frame, -1 off */
    u32 w, h, src_pitch, fmt;     /* fixed by the first frame */
    int fp16, bgra;
    struct { ID3D12Resource* rb; u64 fence; u64 t_us; int busy; } ring[LD_VIDEO_RING];
    struct { u8* px; u64 t_us; } q[LD_VIDEO_QUEUE];
    u32 q_head, q_tail;           /* producer writes tail, writer reads head */
    SRWLOCK lock; CONDITION_VARIABLE cv;
    FILE* pipe;
    double fps;
    u64 frames, dropped, written;
} g_ldv;

static u64 ldv_now_us(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (u64)((double)c.QuadPart * 1e6 / (double)f.QuadPart);
}

static DWORD WINAPI ldv_writer(LPVOID unused)
{
    (void)unused;
    const size_t fb = (size_t)g_ldv.w * g_ldv.h * 4;
    u8* last = (u8*)malloc(fb); u8* conv = (u8*)malloc(fb);
    u64 last_t = 0; double grid = 0; int have = 0;
    const double step = 1e6 / g_ldv.fps;
    for (;;) {
        AcquireSRWLockExclusive(&g_ldv.lock);
        while (g_ldv.q_head == g_ldv.q_tail)
            SleepConditionVariableSRW(&g_ldv.cv, &g_ldv.lock, INFINITE, 0);
        const u32 k = g_ldv.q_head % LD_VIDEO_QUEUE;
        ReleaseSRWLockExclusive(&g_ldv.lock);
        u8* px = g_ldv.q[k].px; const u64 t = g_ldv.q[k].t_us;
        if (!have) fprintf(stderr, "[video] first frame qpc_us=%llu\n", (unsigned long long)t);
        if (have) {                      /* the previous frame was on screen from last_t until t */
            if (grid < (double)last_t) grid = (double)last_t;
            while (grid < (double)t) {
                if (fwrite(last, 1, fb, g_ldv.pipe) != fb) { fprintf(stderr, "[video] ffmpeg pipe closed\n"); return 0; }
                g_ldv.written++; grid += step;
            }
        }
        /* rows tightly packed, 4 bytes a pixel, in the pix_fmt ffmpeg was told */
        for (u32 y = 0; y < g_ldv.h; y++) {
            const u8* srow = px + (size_t)y * g_ldv.src_pitch;
            u8* drow = last + (size_t)y * g_ldv.w * 4;
            if (!g_ldv.fp16) memcpy(drow, srow, (size_t)g_ldv.w * 4);
            else for (u32 x = 0; x < g_ldv.w; x++) { ld_dump_texel_rgb(srow + x * 8, 1, drow + x * 4); drow[x * 4 + 3] = 255; }
        }
        (void)conv;
        last_t = t; have = 1;
        AcquireSRWLockExclusive(&g_ldv.lock);
        g_ldv.q_head++;
        ReleaseSRWLockExclusive(&g_ldv.lock);
        if ((g_ldv.written % 600) < 2 && g_ldv.written)
            fprintf(stderr, "[video] %llu frames presented, %llu written, %llu dropped\n",
                    (unsigned long long)g_ldv.frames, (unsigned long long)g_ldv.written,
                    (unsigned long long)g_ldv.dropped);
    }
}

static int ldv_start(const surface_t* sf)
{
    const char* out = getenv("LD_VIDEO");
    const char* ff = getenv("LD_VIDEO_FFMPEG");
    const char* enc = getenv("LD_VIDEO_ENC");
    const char* fe = getenv("LD_VIDEO_FPS");
    g_ldv.fps = fe ? atof(fe) : 60.0; if (g_ldv.fps < 1) g_ldv.fps = 60.0;
    g_ldv.w = LD_HW(sf); g_ldv.h = LD_HH(sf);
    g_ldv.fp16 = sf->fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
    g_ldv.bgra = sf->fmt == DXGI_FORMAT_B8G8R8A8_UNORM || sf->fmt == DXGI_FORMAT_B8G8R8X8_UNORM;
    g_ldv.fmt = (u32)sf->fmt;
    g_ldv.src_pitch = (LD_HW(sf) * (g_ldv.fp16 ? 8u : 4u) + 255) & ~255u;
    char cmd[MAX_PATH * 4];
    snprintf(cmd, sizeof cmd,
             "\"\"%s\" -loglevel error -y -f rawvideo -pix_fmt %s -s %ux%u -r %g -i - %s \"%s\"\"",
             ff && ff[0] ? ff : "ffmpeg", g_ldv.bgra ? "bgra" : "rgba", LD_HW(sf), LD_HH(sf), g_ldv.fps,
             enc && enc[0] ? enc : LD_HW(sf) > 4096u   /* 4x internal resolution: over NVENC's width limit */
                 ? "-vf scale=-2:2160:flags=area -c:v h264_nvenc -preset p6 -rc vbr -cq 18 -b:v 0 -pix_fmt yuv420p"
                 : "-c:v h264_nvenc -preset p6 -rc vbr -cq 18 -b:v 0 -pix_fmt yuv420p", out);
    g_ldv.pipe = _popen(cmd, "wb");
    fprintf(stderr, "[video] %s -> %s (%ux%u fmt %d, %g fps grid)\n", g_ldv.pipe ? "ffmpeg" : "FAILED to start ffmpeg",
            out, LD_HW(sf), LD_HH(sf), (int)sf->fmt, g_ldv.fps);
    if (!g_ldv.pipe) return 0;
    const size_t sz = (size_t)g_ldv.src_pitch * g_ldv.h;
    for (int i = 0; i < LD_VIDEO_QUEUE; i++) g_ldv.q[i].px = (u8*)malloc(sz);
    InitializeSRWLock(&g_ldv.lock); InitializeConditionVariable(&g_ldv.cv);
    HANDLE th = CreateThread(NULL, 0, ldv_writer, NULL, 0, NULL);
    if (th) CloseHandle(th);
    return th != NULL;
}

/* At each present, with the presented surface: hand finished copies to the writer, then record
 * this frame's copy into a free ring slot. Never waits on the GPU. */
static void ldv_frame(const surface_t* sf)
{
    if (!g_ldv.on) { const char* e = getenv("LD_VIDEO"); g_ldv.on = (e && e[0]) ? 2 : -1; }
    if (g_ldv.on < 0 || !sf || !sf->tex) return;
    if (g_ldv.on == 2) { g_ldv.on = ldv_start(sf) ? 1 : -1; if (g_ldv.on < 0) return; }
    const u64 done = g.fence->lpVtbl->GetCompletedValue(g.fence);
    const size_t sz = (size_t)g_ldv.src_pitch * g_ldv.h;
    for (;;) {                                   /* oldest finished copy first, in present order */
        int best = -1;
        for (int i = 0; i < LD_VIDEO_RING; i++)
            if (g_ldv.ring[i].busy && (best < 0 || g_ldv.ring[i].t_us < g_ldv.ring[best].t_us)) best = i;
        if (best < 0 || g_ldv.ring[best].fence > done) break;
        ID3D12Resource* rb = g_ldv.ring[best].rb;
        AcquireSRWLockExclusive(&g_ldv.lock);
        const int full = g_ldv.q_tail - g_ldv.q_head >= LD_VIDEO_QUEUE;
        ReleaseSRWLockExclusive(&g_ldv.lock);
        if (full) g_ldv.dropped++;
        else {
            u8* px = NULL; D3D12_RANGE rr = {0, (SIZE_T)sz};
            if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, (void**)&px))) {
                const u32 k = g_ldv.q_tail % LD_VIDEO_QUEUE;
                memcpy(g_ldv.q[k].px, px, sz); g_ldv.q[k].t_us = g_ldv.ring[best].t_us;
                D3D12_RANGE wr = {0, 0}; rb->lpVtbl->Unmap(rb, 0, &wr);
                AcquireSRWLockExclusive(&g_ldv.lock);
                g_ldv.q_tail++;
                ReleaseSRWLockExclusive(&g_ldv.lock);
                WakeConditionVariable(&g_ldv.cv);
            }
        }
        g_ldv.ring[best].busy = 0;
    }
    g_ldv.frames++;
    if (LD_HW(sf) != g_ldv.w || LD_HH(sf) != g_ldv.h || (u32)sf->fmt != g_ldv.fmt) { g_ldv.dropped++; return; }
    int slot = -1;
    for (int i = 0; i < LD_VIDEO_RING; i++) if (!g_ldv.ring[i].busy) { slot = i; break; }
    if (slot < 0) { g_ldv.dropped++; return; }
    if (!g_ldv.ring[slot].rb) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = sz;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&g_ldv.ring[slot].rb)))
            { g_ldv.ring[slot].rb = NULL; g_ldv.dropped++; return; }
    }
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = sf->tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION src = {0}, dst = {0};
    src.pResource = sf->tex; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = g_ldv.ring[slot].rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = sf->fmt;
    dst.PlacedFootprint.Footprint.Width = LD_HW(sf);
    dst.PlacedFootprint.Footprint.Height = LD_HH(sf);
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = g_ldv.src_pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dst, 0, 0, 0, &src, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    /* the list this copy sits in is submitted before the next Signal, which is fence_value + 1 */
    g_ldv.ring[slot].fence = g.fence_value + 1;
    g_ldv.ring[slot].t_us = ldv_now_us();
    g_ldv.ring[slot].busy = 1;
}

#if !defined(YZ_PERF_CLEAN)
static void ld_parity_capture_surface(
    const char* directory, const char* phase, u32 serial,
    u32 buffer_id, u32 target)
{
    if (!directory || !directory[0] || target >= g.n_surfaces)
        return;
    surface_t* surface = &g.surfaces[target];
    char path[MAX_PATH * 2];
    snprintf(
        path, sizeof(path),
        "%s\\%s_%03u_flip_%llu_buf_%u_surface_%u_write_%u_kind_%u.ppm",
        directory, phase, serial,
        (unsigned long long)g_ld_flip_requested,
        buffer_id, target, surface->last_write_generation,
        surface->last_write_kind);
    const u64 nonblack = ld_dump_surface_ppm(path, surface);
    fprintf(
        stderr,
        "[parity-capture] phase=%s serial=%u flip=%llu buffer=%u "
        "surface=%u resource=%u write=%u kind=%u draw=%u clear=%u "
        "copy=%u blit=%u resolve=%u other=%u guest_blit=%u "
        "present_copy=%u get=%08X put=%08X cb=%u vb=%u srv=%u "
        "groups=%llu drop_ring=%llu cb_recycles=%llu frame_cb_recycles=%u "
        "hash=%016llX nonblack=%s%llu path=%s\n",
        phase, serial, (unsigned long long)g_ld_flip_requested,
        buffer_id, target, surface->resource_serial,
        surface->last_write_generation, surface->last_write_kind,
        surface->last_draw_generation, surface->last_clear_generation,
        surface->last_copy_generation, surface->last_blit_generation,
        surface->last_resolve_generation, surface->last_other_generation,
        surface->last_guest_blit_generation,
        surface->last_present_copy_generation,
        g_ld_fifo_get, g_ld_fifo_put, g.cb_used, g.vb_used,
        g.srv_ring_used,
        (unsigned long long)g_ld_stats.groups_executed,
        (unsigned long long)g_ld_stats.group_drop_ring,
        (unsigned long long)g_ld_vertex_constant_ring_recycles,
        g_ld_frame_vertex_constant_ring_recycles,
        (unsigned long long)g_ld_last_dump_fingerprint,
        nonblack == UINT64_MAX ? "unknown:" : "",
        (unsigned long long)(nonblack == UINT64_MAX ? 0 : nonblack),
        path);
    fflush(stderr);
}
#endif

int rsx_live_draw_debug_dump_surface(
    u32 location, u32 offset, const char* path)
{
    if (!g.ready || !path || !path[0]) return -1;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        const surface_t* surface = &g.surfaces[i];
        if (surface->location != location || surface->offset != offset)
            continue;
        const u64 nonblack = ld_dump_surface_ppm(path, surface);
        if (nonblack == UINT64_MAX) return -1;
        fprintf(stderr,
                "[live-replay-boundary] surface=%u:%08X index=%u "
                "size=%ux%u fmt=%d nonblack=%llu path=%s\n",
                location, offset, i, surface->w, surface->h, (int)surface->fmt,
                (unsigned long long)nonblack, path);
        fflush(stderr);
        return 0;
    }
    fprintf(stderr,
            "[live-replay-boundary] missing surface=%u:%08X path=%s\n",
            location, offset, path);
    return 1;
}

static void ld_vertex_diag_emit(const char* reason, int dump_surface)
{
    if (!g.ready || !g.vertex_diag_dir[0])
        return;
    rsx_dsp_surface state_surface;
    rsx_dsp_get_surface(&g.rsx, &state_surface);
    u32 current = LD_INVALID_SURFACE;
    for (u32 i = 0; i < g.n_surfaces; i++) {
        if (g.surfaces[i].location == state_surface.color_location[0] &&
            g.surfaces[i].offset == state_surface.color_offset[0]) {
            current = i;
            break;
        }
    }
    const u32 presented = g_ld_last_present_target;
    const surface_t* presented_surface =
        presented < g.n_surfaces ? &g.surfaces[presented] : NULL;
    char attrs[80];
    size_t used = 0;
    attrs[0] = '\0';
    for (u32 attr = 0; attr < 16; attr++) {
        if (!(g_ld_current_pso.input_mask & (1u << attr)))
            continue;
        const int written = snprintf(
            attrs + used, sizeof(attrs) - used,
            "%s%u", used ? "," : "", attr);
        if (written < 0 || (size_t)written >= sizeof(attrs) - used)
            break;
        used += (size_t)written;
    }
    const UINT64 d3d_messages = g_ld_info_queue
        ? g_ld_info_queue->lpVtbl->GetNumStoredMessages(g_ld_info_queue)
        : 0;
#if defined(YZ_PERF_PROFILE)
    const u64 pso_lookups = g_ld_profile.total.pso_lookups;
    const u64 pso_hits = g_ld_profile.total.pso_hits;
    const u64 pso_misses = g_ld_profile.total.pso_misses;
    const u64 pso_full = g_ld_profile.total.pso_full;
#else
    const u64 pso_lookups = 0, pso_hits = 0, pso_misses = 0, pso_full = 0;
#endif
    fprintf(stderr,
            "[rsx-vertex-state] reason=%s mode=%s frame=%u "
            "flip{requested=%llu last_req=%u consumed=%llu last_cons=%u} "
            "surface{present=%u off=0x%08X size=%ux%u current=%u} "
            "draw{packets=%llu groups=%llu exec=%llu "
            "drop_fetch=%llu drop_pso=%llu drop_ring=%llu} "
            "pso{look=%llu hit=%llu miss=%llu full=%llu "
            "cached=%u capacity=%u} "
            "vp{hash=%016llX start=%u instrs=%u mask=0x%04X "
            "attrs=[%s] stride=%u packed=%u} "
            "d3d{debug=%d queued_messages=%llu}\n",
            reason ? reason : "unknown", ld_vertex_mode_name(), g_ld_frames,
            (unsigned long long)g_ld_flip_requested,
            g_ld_last_requested_buffer,
            (unsigned long long)g_ld_flip_consumed,
            g_ld_last_consumed_buffer,
            presented,
            presented_surface ? presented_surface->offset : 0,
            presented_surface ? presented_surface->w : 0,
            presented_surface ? presented_surface->h : 0,
            current,
            (unsigned long long)g_ld_stats.packets_seen,
            (unsigned long long)g_ld_stats.groups_seen,
            (unsigned long long)g_ld_stats.groups_executed,
            (unsigned long long)g_ld_stats.group_drop_fetch,
            (unsigned long long)g_ld_stats.group_drop_pso,
            (unsigned long long)g_ld_stats.group_drop_ring,
            (unsigned long long)pso_lookups,
            (unsigned long long)pso_hits,
            (unsigned long long)pso_misses,
            (unsigned long long)pso_full,
            g.n_psos, MAX_PSOS,
            (unsigned long long)g_ld_current_pso.vp_hash,
            g_ld_current_pso.vp_start,
            g_ld_current_pso.vp_instrs,
            g_ld_current_pso.input_mask,
            attrs,
            g_ld_current_pso.input_stride,
            g_ld_current_pso.packed_offsets,
            g_ld_debug_layer_enabled,
            (unsigned long long)d3d_messages);
    if (dump_surface && presented_surface && g.vertex_diag_dir[0]) {
        char path[MAX_PATH * 2];
        snprintf(
            path, sizeof(path), "%s\\last_present_surface.ppm",
            g.vertex_diag_dir);
        const u64 nonblack =
            ld_dump_surface_ppm(path, presented_surface);
        fprintf(stderr,
                "[rsx-vertex-surface] mode=%s target=%u "
                "pixels=%llu nonblack=%s%llu path=%s\n",
                ld_vertex_mode_name(), presented,
                (unsigned long long)presented_surface->w *
                    presented_surface->h,
                nonblack == UINT64_MAX ? "unknown:" : "",
                (unsigned long long)(
                    nonblack == UINT64_MAX ? 0 : nonblack),
                path);
    }
    fflush(stderr);
}

/* The swap chain follows the window (fix 74): before, it stayed at the game's 1280x720 and DXGI
 * stretched it to any window size or borderless fullscreen (also the aspect ratio), which also threw
 * a higher internal resolution away. A new client size, unchanged for 3 presents (a window being
 * dragged), waits for the GPU and resizes the buffers. LD_SWAP_RESIZE=0 = the old fixed size. */
static void ld_swap_follow_window(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("LD_SWAP_RESIZE"); on = !(e && e[0] == '0'); }
    if (!on || !g_ld_hwnd || !g.swap) return;
    RECT rc;
    if (!GetClientRect(g_ld_hwnd, &rc)) return;
    const u32 w = (u32)rc.right, h = (u32)rc.bottom;
    static u32 pend_w, pend_h, pend_n;
    if (!w || !h || (w == g_ld_out_w && h == g_ld_out_h)) { pend_n = 0; return; }   /* minimised / same */
    if (w != pend_w || h != pend_h) { pend_w = w; pend_h = h; pend_n = 0; }
    if (++pend_n < 3) return;
    pend_n = 0;
    ld_pipe_wait(g.fence_value);   /* every submitted frame done: nothing references the buffers */
    const u32 n = ld_swap_count();
    for (u32 i = 0; i < n; i++)
        if (g.backbuf[i]) { g.backbuf[i]->lpVtbl->Release(g.backbuf[i]); g.backbuf[i] = NULL; }
    const HRESULT hr = g.swap->lpVtbl->ResizeBuffers(g.swap, 0, w, h, DXGI_FORMAT_UNKNOWN,
                                                     (g_ld_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0) |
                                                     (ld_frame_latency() ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0));
    for (u32 i = 0; i < n; i++) {
        g.swap->lpVtbl->GetBuffer(g.swap, i, &IID_ID3D12Resource, (void**)&g.backbuf[i]);
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, g.backbuf[i], NULL, rtv_handle(i));
    }
    if (SUCCEEDED(hr)) { g_ld_out_w = w; g_ld_out_h = h; }
    fprintf(stderr, "[present] swap chain %ux%u%s\n", w, h, SUCCEEDED(hr) ? "" : " -- resize FAILED");
    if (FAILED(hr)) on = 0;
}

/* ---------------------------------------------------------------------------------------------
 * Picture options in the present (rsx_post_fx.h: PS3_AA=fxaa, PS3_SHARPEN, PS3_VIBRANCE, PS3_CONTRAST,
 * PS3_LUT / PS3_LUT_PRESET / PS3_LUT_STRENGTH, PS3_VIGNETTE, PS3_GRAIN, PS3_DISPLAY_GAMMA), the D3D12 port of
 * the Metal backend's eng_blit_to_display. The presented surface goes through FXAA into texture A and/or
 * through the filter pass into texture B, both of the surface's host size, before the usual copy / box /
 * bilinear into the swap chain buffer, which then reads A or B instead of the surface (g_ld_pres_src_*). The
 * overlays come after, unfiltered. Nothing on (and a gamma of 1): no pass, the present is what it was. Any
 * setup failure logs one line and turns the options off for the run.
 *
 * The title's own video-out gamma (cellVideoOutSetGamma) is applied only with LD_TITLE_GAMMA=1: this present
 * never applied it, and the Metal backend does; PS3_DISPLAY_GAMMA is always applied.
 * --------------------------------------------------------------------------------------------- */
#define LD_RTV_POST (LD_SWAP_BUFFERS + MAX_SURFACES)   /* + 0 = A, + 1 = B, + 2/3 = SMAA's (the RTV heap has 4 more) */
static int g_ld_post_state;                 /* 0 not read, 1 read, -1 off for good */
static rsx_post_opts g_ld_post;
static ID3D12RootSignature* g_ld_post_rs;
static ID3D12PipelineState* g_ld_post_pso;      /* the filter pass */
static ID3D12PipelineState* g_ld_post_fxaa_pso;
static ID3D12Resource* g_ld_post_tex[2];        /* A, B: PIXEL_SHADER_RESOURCE between passes */
static u32 g_ld_post_w, g_ld_post_h;
static ID3D12Resource* g_ld_post_lut;
static ID3D12Resource* g_ld_post_lut_upl;
static uint8_t* g_ld_post_lut_px;               /* until uploaded */
static int g_ld_post_lut_n;
static unsigned g_ld_post_frame;

static void ld_post_off(const char* why)
{
    fprintf(stderr, "[live-draw] picture options off: %s\n", why);
    g_ld_post_state = -1;
}

static float ld_post_gamma(void)
{
    extern float cellAvconfExt_display_gamma(void);
    static int title = -1;
    if (title < 0) { const char* e = getenv("LD_TITLE_GAMMA"); title = e && e[0] == '1'; }
    const char* e = getenv("PS3_DISPLAY_GAMMA");
    if (!title && !(e && *e)) return 1.0f;
    float gm = cellAvconfExt_display_gamma();
    if (!(gm > 0.0f)) gm = 1.0f;
    return gm < 0.5f ? 0.5f : gm > 1.5f ? 1.5f : gm;
}

static int ld_post_pipelines(void)
{
    D3D12_DESCRIPTOR_RANGE range = {0};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2;                              /* t0 the source, t1 the LUT */
    D3D12_ROOT_PARAMETER p[2] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 12;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable.NumDescriptorRanges = 1;
    p[1].DescriptorTable.pDescriptorRanges = &range;
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC smp[2] = {0};
    for (int i = 0; i < 2; i++) {
        smp[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        smp[i].AddressU = smp[i].AddressV = smp[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp[i].MaxLOD = D3D12_FLOAT32_MAX;
        smp[i].ShaderRegister = (UINT)i;
        smp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    rsd.NumParameters = 2; rsd.pParameters = p;
    rsd.NumStaticSamplers = 2; rsd.pStaticSamplers = smp;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        if (err) err->lpVtbl->Release(err);
        return 0;
    }
    HRESULT hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                     sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&g_ld_post_rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr)) { g_ld_post_rs = NULL; return 0; }
    static const char* const entry[3] = { "vs", "ps_post", "ps_fxaa" };
    ID3DBlob* b[3] = {0};
    for (int i = 0; i < 3; i++) {
        err = NULL;
        if (FAILED(D3DCompile(k_rsx_post_hlsl, sizeof(k_rsx_post_hlsl) - 1u, "rsx_post_fx", NULL, NULL, entry[i],
                              i ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b[i], &err))) {
            fprintf(stderr, "[live-draw] picture options: shader %s failed: %s\n", entry[i],
                    err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
            if (err) err->lpVtbl->Release(err);
            for (int k = 0; k < i; k++) b[k]->lpVtbl->Release(b[k]);
            return 0;
        }
        if (err) err->lpVtbl->Release(err);
    }
    for (int i = 1; i < 3; i++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
        pd.pRootSignature = g_ld_post_rs;
        pd.VS.pShaderBytecode = b[0]->lpVtbl->GetBufferPointer(b[0]); pd.VS.BytecodeLength = b[0]->lpVtbl->GetBufferSize(b[0]);
        pd.PS.pShaderBytecode = b[i]->lpVtbl->GetBufferPointer(b[i]); pd.PS.BytecodeLength = b[i]->lpVtbl->GetBufferSize(b[i]);
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        hr = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &pd, &IID_ID3D12PipelineState,
                 (void**)(i == 1 ? &g_ld_post_pso : &g_ld_post_fxaa_pso));
        if (FAILED(hr)) break;
    }
    for (int i = 0; i < 3; i++) b[i]->lpVtbl->Release(b[i]);
    return SUCCEEDED(hr) && g_ld_post_pso && g_ld_post_fxaa_pso;
}

/* The LUT texture (its pixels go up with the first frame that uses it). */
static int ld_post_lut_create(void)
{
    const u32 n = (u32)g_ld_post_lut_n, w = n * n, pitch = (w * 4u + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = n; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&g_ld_post_lut))) {
        g_ld_post_lut = NULL;
        return 0;
    }
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (u64)pitch * n; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    uint8_t* map = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&g_ld_post_lut_upl)) ||
        FAILED(g_ld_post_lut_upl->lpVtbl->Map(g_ld_post_lut_upl, 0, NULL, (void**)&map))) {
        if (g_ld_post_lut_upl) g_ld_post_lut_upl->lpVtbl->Release(g_ld_post_lut_upl);
        g_ld_post_lut->lpVtbl->Release(g_ld_post_lut);
        g_ld_post_lut = NULL; g_ld_post_lut_upl = NULL;
        return 0;
    }
    for (u32 y = 0; y < n; y++) memcpy(map + (size_t)y * pitch, g_ld_post_lut_px + (size_t)y * w * 4u, (size_t)w * 4u);
    g_ld_post_lut_upl->lpVtbl->Unmap(g_ld_post_lut_upl, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = g_ld_post_lut; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = g_ld_post_lut_upl; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width = w; sl.PlacedFootprint.Footprint.Height = n;
    sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dl, 0, 0, 0, &sl, NULL);
    D3D12_RESOURCE_BARRIER tb = {0};
    tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb.Transition.pResource = g_ld_post_lut;
    tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &tb);
    srv_write(SRV_POST_LUT, g_ld_post_lut);
    return 1;
}

/* Textures A and B at w x h (a new size waits for the GPU first: frames in flight read the old ones). */
static int ld_post_targets(u32 w, u32 h)
{
    if (g_ld_post_tex[0] && g_ld_post_w == w && g_ld_post_h == h) return 1;
    if (g_ld_post_tex[0]) ld_pipe_wait(g.fence_value);
    for (int i = 0; i < 2; i++)
        if (g_ld_post_tex[i]) { g_ld_post_tex[i]->lpVtbl->Release(g_ld_post_tex[i]); g_ld_post_tex[i] = NULL; }
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < 2; i++) {
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&g_ld_post_tex[i]))) {
            g_ld_post_tex[i] = NULL;
            return 0;
        }
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, g_ld_post_tex[i], NULL, rtv_handle(LD_RTV_POST + (u32)i));
        srv_write(i ? SRV_POST_B : SRV_POST_A, g_ld_post_tex[i]);
    }
    g_ld_post_w = w; g_ld_post_h = h;
    return 1;
}

/* One of the options' own descriptor tables, in turn, holding slots[0..n) (then white). */
static D3D12_GPU_DESCRIPTOR_HANDLE ld_post_table(const u32* slots, u32 n_slots)
{
    static u32 n;
    const u32 t = SRV_POST_TABLE0 + (n++ % LD_POST_TABLES);
    D3D12_CPU_DESCRIPTOR_HANDLE dst, src[SRV_TABLE_SIZE];
    const UINT dst_size = SRV_TABLE_SIZE;
    g.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(g.srv_heap, &dst);
    dst.ptr += (size_t)t * SRV_TABLE_SIZE * g.srv_step;
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++) src[i] = srv_cpu(i < n_slots ? slots[i] : SRV_WHITE);
    g.dev->lpVtbl->CopyDescriptors(g.dev, 1, &dst, &dst_size, SRV_TABLE_SIZE, src, NULL,
                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    g.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(g.srv_heap, &h);
    h.ptr += (u64)t * SRV_TABLE_SIZE * g.srv_step;
    return h;
}

/* One full-screen pass: src (a surface in RENDER_TARGET, or A / B in PIXEL_SHADER_RESOURCE) into A or B. */
static void ld_post_pass(ID3D12PipelineState* pso, ID3D12Resource* src, u32 src_slot, int src_is_surface,
                         int k, const rsx_post_consts* c)
{
    D3D12_RESOURCE_BARRIER b[2] = {0};
    u32 nb = 0;
    if (src_is_surface) {
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[nb].Transition.pResource = src;
        b[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        nb++;
    }
    b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[nb].Transition.pResource = g_ld_post_tex[k];
    b[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    nb++;
    g.list->lpVtbl->ResourceBarrier(g.list, nb, b);
    const u32 slots[2] = { src_slot, g_ld_post_lut ? SRV_POST_LUT : SRV_WHITE };   /* t0 the source, t1 the LUT */
    const D3D12_GPU_DESCRIPTOR_HANDLE table = ld_post_table(slots, 2);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(LD_RTV_POST + (u32)k);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, pso);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g_ld_post_rs);
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 12, c, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)g_ld_post_w, (float)g_ld_post_h, 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, (LONG)g_ld_post_w, (LONG)g_ld_post_h };
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    for (u32 i = 0; i < nb; i++) {
        const D3D12_RESOURCE_STATES t = b[i].Transition.StateBefore;
        b[i].Transition.StateBefore = b[i].Transition.StateAfter;
        b[i].Transition.StateAfter = t;
    }
    g.list->lpVtbl->ResourceBarrier(g.list, nb, b);
}

/* PS3_AA=smaa: SMAA 1x on the presented surface (third_party/smaa/smaa_hlsl.h, the same passes the Metal backend
 * runs): luma edges into an RG8 target, blending weights (AreaTex / SearchTex lookups) into an RGBA8 one, then the
 * neighbourhood blend into texture A. Anything that cannot be set up logs one line and falls back to FXAA. */
static ID3D12RootSignature* g_ld_smaa_rs;
static ID3D12PipelineState* g_ld_smaa_pso[3];   /* edges, weights, blend */
static ID3D12Resource* g_ld_smaa_tex[2];        /* edges RG8, weights RGBA8: PIXEL_SHADER_RESOURCE between passes */
static ID3D12Resource* g_ld_smaa_lookup[2];     /* AreaTex RG8, SearchTex R8 */
static ID3D12Resource* g_ld_smaa_upl[2];
static u32 g_ld_smaa_w, g_ld_smaa_h;
static int g_ld_smaa_bad;

/* A small texture with its pixels, recorded into g.list now (the upload buffer stays: it is small). */
static ID3D12Resource* ld_post_upload_tex(DXGI_FORMAT fmt, u32 w, u32 h, u32 bpp, const void* px, u32 src_pitch,
                                          ID3D12Resource** upl_out)
{
    const u32 pitch = (w * bpp + 255u) & ~255u;
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = fmt; td.SampleDesc.Count = 1;
    ID3D12Resource* t = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&t)))
        return NULL;
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (u64)pitch * h; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* upl = NULL;
    uint8_t* map = NULL;
    if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&upl)) ||
        FAILED(upl->lpVtbl->Map(upl, 0, NULL, (void**)&map))) {
        if (upl) upl->lpVtbl->Release(upl);
        t->lpVtbl->Release(t);
        return NULL;
    }
    for (u32 y = 0; y < h; y++) memcpy(map + (size_t)y * pitch, (const uint8_t*)px + (size_t)y * src_pitch, (size_t)w * bpp);
    upl->lpVtbl->Unmap(upl, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = t; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = upl; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Footprint.Format = fmt;
    sl.PlacedFootprint.Footprint.Width = w; sl.PlacedFootprint.Footprint.Height = h;
    sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = pitch;
    g.list->lpVtbl->CopyTextureRegion(g.list, &dl, 0, 0, 0, &sl, NULL);
    D3D12_RESOURCE_BARRIER tb = {0};
    tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tb.Transition.pResource = t;
    tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    tb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &tb);
    *upl_out = upl;
    return t;
}

static int ld_smaa_setup(void)
{
    if (g_ld_smaa_rs) return 1;
    D3D12_DESCRIPTOR_RANGE range = {0};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 5;                      /* colorTex, edgesTex, areaTex, searchTex, blendTex: t0-t4 */
    D3D12_ROOT_PARAMETER p[2] = {0};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants.Num32BitValues = 4;             /* rtMetrics */
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    p[1].DescriptorTable.NumDescriptorRanges = 1;
    p[1].DescriptorTable.pDescriptorRanges = &range;
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC smp[2] = {0};
    for (int i = 0; i < 2; i++) {
        smp[i].Filter = i ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
        smp[i].AddressU = smp[i].AddressV = smp[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp[i].MaxLOD = D3D12_FLOAT32_MAX;
        smp[i].ShaderRegister = (UINT)i;
        smp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    rsd.NumParameters = 2; rsd.pParameters = p;
    rsd.NumStaticSamplers = 2; rsd.pStaticSamplers = smp;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        if (err) err->lpVtbl->Release(err);
        return 0;
    }
    HRESULT hr = g.dev->lpVtbl->CreateRootSignature(g.dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                     sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&g_ld_smaa_rs);
    sig->lpVtbl->Release(sig);
    if (FAILED(hr)) { g_ld_smaa_rs = NULL; return 0; }
    ID3DBlob* b[6] = {0};
    for (int i = 0; i < 6; i++) {
        err = NULL;
        if (FAILED(D3DCompile(kSmaaHLSL, sizeof(kSmaaHLSL) - 1u, "smaa", NULL, NULL, k_rsx_smaa_entry[i],
                              (i & 1) ? "ps_5_0" : "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b[i], &err))) {
            fprintf(stderr, "[live-draw] SMAA shader %s failed (FXAA instead): %s\n", k_rsx_smaa_entry[i],
                    err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
            if (err) err->lpVtbl->Release(err);
            for (int k = 0; k < i; k++) b[k]->lpVtbl->Release(b[k]);
            return 0;
        }
        if (err) err->lpVtbl->Release(err);
    }
    static const DXGI_FORMAT fmt[3] = { DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM };
    for (int i = 0; i < 3 && SUCCEEDED(hr); i++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
        pd.pRootSignature = g_ld_smaa_rs;
        pd.VS.pShaderBytecode = b[2 * i]->lpVtbl->GetBufferPointer(b[2 * i]);
        pd.VS.BytecodeLength = b[2 * i]->lpVtbl->GetBufferSize(b[2 * i]);
        pd.PS.pShaderBytecode = b[2 * i + 1]->lpVtbl->GetBufferPointer(b[2 * i + 1]);
        pd.PS.BytecodeLength = b[2 * i + 1]->lpVtbl->GetBufferSize(b[2 * i + 1]);
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = fmt[i];
        pd.SampleDesc.Count = 1;
        hr = g.dev->lpVtbl->CreateGraphicsPipelineState(g.dev, &pd, &IID_ID3D12PipelineState, (void**)&g_ld_smaa_pso[i]);
    }
    for (int i = 0; i < 6; i++) b[i]->lpVtbl->Release(b[i]);
    if (FAILED(hr)) return 0;
    g_ld_smaa_lookup[0] = ld_post_upload_tex(DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, 2, areaTexBytes,
                                             AREATEX_PITCH, &g_ld_smaa_upl[0]);
    g_ld_smaa_lookup[1] = ld_post_upload_tex(DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, searchTexBytes,
                                             SEARCHTEX_PITCH, &g_ld_smaa_upl[1]);
    if (!g_ld_smaa_lookup[0] || !g_ld_smaa_lookup[1]) return 0;
    srv_write(SRV_POST_AREA, g_ld_smaa_lookup[0]);
    srv_write(SRV_POST_SEARCH, g_ld_smaa_lookup[1]);
    return 1;
}

static int ld_smaa_targets(u32 w, u32 h)
{
    if (g_ld_smaa_tex[0] && g_ld_smaa_w == w && g_ld_smaa_h == h) return 1;
    if (g_ld_smaa_tex[0]) ld_pipe_wait(g.fence_value);
    for (int i = 0; i < 2; i++)
        if (g_ld_smaa_tex[i]) { g_ld_smaa_tex[i]->lpVtbl->Release(g_ld_smaa_tex[i]); g_ld_smaa_tex[i] = NULL; }
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    for (int i = 0; i < 2; i++) {
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = i ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8_UNORM; td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(g.dev->lpVtbl->CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, &IID_ID3D12Resource, (void**)&g_ld_smaa_tex[i]))) {
            g_ld_smaa_tex[i] = NULL;
            return 0;
        }
        g.dev->lpVtbl->CreateRenderTargetView(g.dev, g_ld_smaa_tex[i], NULL, rtv_handle(LD_RTV_POST + 2u + (u32)i));
        srv_write(i ? SRV_POST_WEIGHTS : SRV_POST_EDGES, g_ld_smaa_tex[i]);
    }
    g_ld_smaa_w = w; g_ld_smaa_h = h;
    return 1;
}

/* One SMAA pass into target (RTV index rtv, resource dst in PIXEL_SHADER_RESOURCE), cleared first when clear. */
static void ld_smaa_pass(int pass, ID3D12Resource* dst, u32 rtv_i, int clear, const u32 slots[5], const float m[4])
{
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = dst;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(rtv_i);
    if (clear) { static const float z[4] = {0}; g.list->lpVtbl->ClearRenderTargetView(g.list, rtv, z, 0, NULL); }
    const D3D12_GPU_DESCRIPTOR_HANDLE table = ld_post_table(slots, 5);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, g_ld_smaa_pso[pass]);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g_ld_smaa_rs);
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 4, m, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)g_ld_smaa_w, (float)g_ld_smaa_h, 0.0f, 1.0f };
    const D3D12_RECT sc = { 0, 0, (LONG)g_ld_smaa_w, (LONG)g_ld_smaa_h };
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
}

/* Surface si (RENDER_TARGET) through SMAA into texture A. 0 = not possible (the caller runs FXAA instead). */
static int ld_smaa(u32 si, u32 w, u32 h)
{
    if (g_ld_smaa_bad) return 0;
    if (!ld_smaa_setup() || !ld_smaa_targets(w, h)) {
        fprintf(stderr, "[live-draw] SMAA could not be set up; FXAA instead\n");
        g_ld_smaa_bad = 1;
        return 0;
    }
    const float m[4] = { 1.0f / (float)w, 1.0f / (float)h, (float)w, (float)h };
    ID3D12Resource* surf = g.surfaces[si].tex;
    D3D12_RESOURCE_BARRIER sb = {0};
    sb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    sb.Transition.pResource = surf;
    sb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    sb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    sb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &sb);
    const u32 src = SRV_SURFACE_BASE + si;
    const u32 s_edge[5]   = { src, SRV_WHITE, SRV_WHITE, SRV_WHITE, SRV_WHITE };
    const u32 s_weight[5] = { SRV_WHITE, SRV_POST_EDGES, SRV_POST_AREA, SRV_POST_SEARCH, SRV_WHITE };
    const u32 s_blend[5]  = { src, SRV_WHITE, SRV_WHITE, SRV_WHITE, SRV_POST_WEIGHTS };
    ld_smaa_pass(0, g_ld_smaa_tex[0], LD_RTV_POST + 2u, 1, s_edge, m);
    ld_smaa_pass(1, g_ld_smaa_tex[1], LD_RTV_POST + 3u, 1, s_weight, m);
    ld_smaa_pass(2, g_ld_post_tex[0], LD_RTV_POST + 0u, 0, s_blend, m);
    sb.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    sb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g.list->lpVtbl->ResourceBarrier(g.list, 1, &sb);
    return 1;
}

/* At the present, surface si about to go into the swap chain buffer: run the options. 1 = the present reads
 * g_ld_pres_src_tex / g_ld_pres_src_srv (in PIXEL_SHADER_RESOURCE) instead of the surface. */
static int ld_post_apply(u32 si)
{
    if (g_ld_post_state < 0) return 0;
    if (g_ld_post_state == 0) {
        g_ld_post_state = 1;
        rsx_post_read(&g_ld_post, "live-draw");
        g_ld_post_lut_px = rsx_post_lut_pixels(&g_ld_post, "live-draw", &g_ld_post_lut_n);
        if (g_ld_post.fxaa || g_ld_post.smaa || g_ld_post.sharpen > 0.0f || g_ld_post.vibrance != 0.0f ||
            g_ld_post.contrast != 1.0f)
            fprintf(stderr, "[live-draw] present: AA %s, sharpen %.2f, vibrance %.2f, contrast %.2f\n",
                    g_ld_post.fxaa ? "FXAA" : g_ld_post.smaa ? "SMAA" : "off", (double)g_ld_post.sharpen,
                    (double)g_ld_post.vibrance, (double)g_ld_post.contrast);
        if (g_ld_post.vignette > 0.0f || g_ld_post.grain > 0.0f || g_ld_post_lut_px)
            fprintf(stderr, "[live-draw] present filters: vignette %.2f, grain %.2f, LUT %s\n",
                    (double)g_ld_post.vignette, (double)g_ld_post.grain, g_ld_post_lut_px ? "on" : "off");
    }
    const float gamma = ld_post_gamma();
    const int filters = rsx_post_filters_on(&g_ld_post, g_ld_post_lut_px || g_ld_post_lut, gamma);
    const int aa = g_ld_post.fxaa || g_ld_post.smaa;
    if (!aa && !filters) return 0;
    surface_t* s = &g.surfaces[si];
    const u32 w = LD_HW(s), h = LD_HH(s);
    if (!s->tex || !w || !h) return 0;
    if (!g_ld_post_rs && !ld_post_pipelines()) { ld_post_off("the shaders could not be set up"); return 0; }
    if (!ld_post_targets(w, h)) { ld_post_off("no memory for its textures"); return 0; }
    if (g_ld_post_lut_px) {
        if (!ld_post_lut_create()) fprintf(stderr, "[live-draw] colour LUT: no texture; no LUT\n");
        free(g_ld_post_lut_px);
        g_ld_post_lut_px = NULL;
    }
    g.gfx_epoch++;   /* fix 118: these passes set graphics state on g.list */
    rsx_post_consts c = {{ gamma, g_ld_post.sharpen, 1.0f / (float)w, 1.0f / (float)h },
                         { g_ld_post.vibrance, g_ld_post.contrast, g_ld_post.vignette, g_ld_post.grain },
                         { g_ld_post.grain > 0.0f ? (float)(++g_ld_post_frame & 1023u) : 0.0f,
                           (float)g_ld_post_lut_n, g_ld_post_lut ? g_ld_post.lut_strength : 0.0f, 0.0f }};
    ID3D12Resource* src = s->tex;
    u32 slot = SRV_SURFACE_BASE + si;
    int surf = 1;
    if (aa) {
        if (!(g_ld_post.smaa && ld_smaa(si, w, h)))   /* SMAA, or FXAA (also when SMAA cannot be set up) */
            ld_post_pass(g_ld_post_fxaa_pso, src, slot, surf, 0, &c);
        src = g_ld_post_tex[0]; slot = SRV_POST_A; surf = 0;
    }
    if (filters) {
        ld_post_pass(g_ld_post_pso, src, slot, surf, 1, &c);
        src = g_ld_post_tex[1]; slot = SRV_POST_B;
    }
    g_ld_pres_src_tex = src;
    g_ld_pres_src_srv = slot;
    return 1;
}

/* Bilinear draw of a whole surface into back buffer bbi at (dx,dy,dw,dh) (fix 74). */
static int ld_present_bilinear(u32 si, u32 bbi, u32 dx, u32 dy, u32 dw, u32 dh)
{
    surface_t* s = &g.surfaces[si];
    ID3D12PipelineState* pso = ld_scaled_blit_pso(DXGI_FORMAT_R8G8B8A8_UNORM);
    if (!pso || !s->tex) return 0;
    u32 slots[SRV_TABLE_SIZE];
    for (u32 i = 0; i < SRV_TABLE_SIZE; i++) slots[i] = SRV_WHITE;
    slots[0] = g_ld_pres_src_tex ? g_ld_pres_src_srv : SRV_SURFACE_BASE + si;
    const D3D12_GPU_DESCRIPTOR_HANDLE table = g_ld_pres_table.ptr ? g_ld_pres_table : srv_table(slots);
    if (!table.ptr) return 0;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = s->tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (!g_ld_pres_src_tex) g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_handle(bbi);
    g.list->lpVtbl->OMSetRenderTargets(g.list, 1, &rtv, FALSE, NULL);
    ID3D12DescriptorHeap* heaps[] = {g.srv_heap, g.smp_heap};
    g.list->lpVtbl->SetDescriptorHeaps(g.list, 2, heaps);
    g.list->lpVtbl->SetPipelineState(g.list, pso);
    g.list->lpVtbl->SetGraphicsRootSignature(g.list, g_sblit_rs);
    const float r[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    g.list->lpVtbl->SetGraphicsRoot32BitConstants(g.list, 0, 4, r, 0);
    g.list->lpVtbl->SetGraphicsRootDescriptorTable(g.list, 1, table);
    const D3D12_VIEWPORT vp = { (float)dx, (float)dy, (float)dw, (float)dh, 0.0f, 1.0f };
    const D3D12_RECT sc = { (LONG)dx, (LONG)dy, (LONG)(dx + dw), (LONG)(dy + dh) };
    g.list->lpVtbl->RSSetViewports(g.list, 1, &vp);
    g.list->lpVtbl->RSSetScissorRects(g.list, 1, &sc);
    g.list->lpVtbl->IASetPrimitiveTopology(g.list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.list->lpVtbl->DrawInstanced(g.list, 3, 1, 0, 0);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (!g_ld_pres_src_tex) g.list->lpVtbl->ResourceBarrier(g.list, 1, &b);
    return 1;
}

void rsx_live_draw_present(u32 buffer_id)
{
    if (!g.ready) return;

    /* LD_SURF_DUMP=<dir>: dump EVERY live surface once, with its non-black
     * count, at LD_SURF_DUMP_FRAME (default 1200).
     *
     * LD_FRAME_DUMP only reads back the presented surface, which answers "is
     * the screen black" (it is: nonblack=0 on every frame) but not WHERE the
     * pixels stop. ps1_netemu composites PS1 VRAM into a 720x512 surface and
     * then upscales into the presented 1280x720 one, so the interesting
     * question is which of those is already empty. */
    { static int done = 0; const char* sd = getenv("LD_SURF_DUMP");
      u32 at = 1200; { const char* fe = getenv("LD_SURF_DUMP_FRAME");
                       if (fe) at = (u32)strtoul(fe, 0, 0); }
      /* LD_SURF_DUMP_ON_VRAM=1 waits for PS1 VRAM to hold a drawn frame instead
       * of firing at a frame number. Needs PS1_PC=1, which is what samples it. */
      int gate;
      { static int onv = -1;
        if (onv < 0) onv = getenv("LD_SURF_DUMP_ON_VRAM") ? 1 : 0;
        gate = onv ? (g_ld_ps1_vram_ready != 0) : (g_ld_frames >= at);
        /* LD_SURF_DUMP_GATE=<file>: fire when <file> appears instead. */
        static const char* gf = (const char*)-1;
        if (gf == (const char*)-1) gf = getenv("LD_SURF_DUMP_GATE");
        /* Re-arms when the file goes away, so each appearance dumps once. */
        if (gf && sd) { FILE* f = fopen(gf, "rb"); gate = f != NULL; if (f) fclose(f);
                        if (!gate) done = 0; } }
      if (sd && sd[0] && !done && gate) {
          done = 1;
          for (u32 i = 0; i < g.n_surfaces; i++) {
              char path[MAX_PATH * 2];
              snprintf(path, sizeof(path), "%s\\f%06u_surf_%02u_%08X_%ux%u.ppm",
                       sd, g_ld_frames, i, g.surfaces[i].offset,
                       g.surfaces[i].w, g.surfaces[i].h);
              const u64 nb = ld_dump_surface_ppm(path, &g.surfaces[i]);
              fprintf(stderr, "[surf-dump] slot=%u %u:0x%08X %ux%u nonblack=%llu"
                              " draw_gen=%u clear_gen=%u\n",
                      i, g.surfaces[i].location, g.surfaces[i].offset,
                      g.surfaces[i].w, g.surfaces[i].h,
                      (unsigned long long)(nb == UINT64_MAX ? 0 : nb),
                      g.surfaces[i].last_draw_generation,
                      g.surfaces[i].last_clear_generation);
          }
      } }
    /* LD_FRAME_DUMP=<dir> [+ LD_FRAME_DUMP_EVERY=<n>, default 300]: write the
     * PRESENTED surface to a .ppm every n flips. The engine could already dump
     * a surface, but only at shutdown or behind the parity harness -- neither
     * reachable when a title is simply left running, which is exactly when you
     * want to see what is on screen. PrintWindow and CopyFromScreen both come
     * back white for a D3D12 swapchain, so a readback here is the only way to
     * answer "what is it actually drawing?". */
    /* The dump itself runs once the presented surface is known (below): a
     * title that scans out through cellResc never matches a registered display
     * buffer and presents the fallback surface, so matching here dumped nothing. */
    static int dump_every = -1; static const char* dump_dir; static unsigned dump_n;
    if (dump_every < 0) { dump_dir = getenv("LD_FRAME_DUMP");
                          const char* e = getenv("LD_FRAME_DUMP_EVERY");
                          dump_every = (dump_dir && dump_dir[0]) ? (e ? atoi(e) : 300) : 0;
                          if (dump_every <= 0 && dump_dir && dump_dir[0]) dump_every = 300; }
    /* LD_FRAME_DUMP_FROM=<frame>: start dumping there (dense captures of a
     * late scene, e.g. frames for a GIF, without thousands of early files). */
    static long dump_from = -1;
    if (dump_from < 0) { const char* e = getenv("LD_FRAME_DUMP_FROM"); dump_from = e ? atol(e) : 0; }
    const int dump_now = dump_every > 0 && (long)g_ld_frames >= dump_from &&
                         (dump_n++ % (unsigned)dump_every) == 0;
    /* A flip names a registered display buffer. The current color target may
     * be an offscreen shadow/postprocess surface at that instant; copying it
     * caused a010 to present black despite executing the scene's draws. */
    u32 target = LD_INVALID_SURFACE;
    if (buffer_id < 8 && g.display_buffers[buffer_id].valid) {
        const display_buffer_t* display = &g.display_buffers[buffer_id];
        for (u32 i = 0; i < g.n_surfaces; i++) {
            if (g.surfaces[i].location == display->location &&
                g.surfaces[i].offset == display->offset) {
                target = i;
                break;
            }
        }
    }
    if (target == LD_INVALID_SURFACE && buffer_id < 8 &&
        g.display_buffers[buffer_id].valid && g.display_buffers[buffer_id].resolve_src > 0 &&
        (u32)g.display_buffers[buffer_id].resolve_src <= g.n_surfaces)
        target = (u32)g.display_buffers[buffer_id].resolve_src - 1;   /* see note_resolve */
    if (target == LD_INVALID_SURFACE) {
        target = current_surface();
        static u32 fallback_logs = 0;
        if (PS3_LOG_FIRST(fallback_logs, 32))
            fprintf(stderr,
                    "[live-draw] flip %u has no registered/rendered scanout; "
                    "falling back to current surface %u\n",
                    buffer_id, target);
    }
    if (target == LD_INVALID_SURFACE) {
        fprintf(stderr, "[live-draw] frame present skipped: no color surface\n");
        return;
    }
    g_ld_last_present_target = target;
    if (dump_now) {
        char path[MAX_PATH * 2];
        snprintf(path, sizeof(path), "%s\\frame_%06u.ppm", dump_dir, dump_n - 1u);
        const u64 nb = ld_dump_surface_ppm(path, &g.surfaces[target]);
        fprintf(stderr, "[frame-dump] %s %ux%u nonblack=%llu ldf=%u\n", path,
                g.surfaces[target].w, g.surfaces[target].h,
                (unsigned long long)(nb == UINT64_MAX ? 0 : nb), (unsigned)g_ld_frames);
        fflush(stderr);
    }
    /* LD_RECORD=<out.mp4> (boot_main's --record): every presented frame, as
     * PPM, into an ffmpeg pipe -- ffmpeg's image2pipe reads concatenated PPMs
     * as a stream. Fragmented MP4 so a run that is killed rather than exiting
     * still leaves a playable file. Frames are stamped at a fixed 30 fps, so
     * playback speed is only right when the title presents at 30.
     * ponytail: one blocking GPU readback per frame; a ring of readback
     * buffers if recording ever has to run at full speed. */
    { static FILE* rec = (FILE*)-1;
      if (rec == (FILE*)-1) {
          const char* out = getenv("LD_RECORD");
          rec = NULL;
          if (out && out[0]) {
              char cmd[MAX_PATH * 2];
              snprintf(cmd, sizeof(cmd),
                       "ffmpeg -loglevel error -y -f image2pipe -framerate 30 -c:v ppm -i - "
                       "-vf \"scale=trunc(iw/2)*2:trunc(ih/2)*2\" -pix_fmt yuv420p "
                       "-movflags frag_keyframe+empty_moov \"%s\"", out);
              rec = _popen(cmd, "wb");
              fprintf(stderr, "[record] %s -> %s\n", rec ? "ffmpeg" : "FAILED to start ffmpeg", out);
          }
      }
      if (rec) {
          g_ld_record_to = rec;
          ld_dump_surface_ppm(NULL, &g.surfaces[target]);
          g_ld_record_to = NULL;
          fflush(rec);
      } }
    ldv_frame(&g.surfaces[target]);   /* LD_VIDEO, NOTES fix 51 */
    const u32 current = current_surface();
    surface_t* presented_surface = &g.surfaces[target];
    /* LD_PRESENT_DBG=1: is this surface actually finished? A surface whose last
     * clear is NEWER than its last draw has been wiped and not redrawn -- that
     * presents as a black frame. Counting them separates "we present the wrong
     * buffer" from "we present the right buffer too early". */
    { static int dbg = -1;
      if (dbg < 0) dbg = getenv("LD_PRESENT_DBG") ? 1 : 0;
      if (dbg) {
          static unsigned long long n = 0, blank = 0;
          n++;
          if (presented_surface->last_draw_generation <
              presented_surface->last_clear_generation) blank++;
          if ((n % 256) == 0)
              /* Also say WHICH surface. Surfaces are now keyed on size as well
               * as offset, so several exist at once and "we present the wrong
               * one" is a live possibility -- the PS1 composite is 720x512 and
               * the PS3 output 1280x720. */
              fprintf(stderr,
                      "[present] %llu/%llu presents showed a surface cleared "
                      "after its last draw (%.1f%%); target=%u %u:0x%X %ux%u"
                      " draw_gen=%u clear_gen=%u\n",
                      (unsigned long long)blank, (unsigned long long)n,
                      100.0 * (double)blank / (double)n,
                      target, presented_surface->location,
                      presented_surface->offset,
                      presented_surface->w, presented_surface->h,
                      presented_surface->last_draw_generation,
                      presented_surface->last_clear_generation);
      } }
#if !defined(YZ_PERF_CLEAN)
    presented_surface->last_present_copy_generation =
        ++g_ld_present_copy_generation;
    yz_frontier_trace_emit(
        YZ_FT_PARITY_FLIP, buffer_id, target,
        (u32)g_ld_flip_requested,
        presented_surface->last_draw_generation,
        presented_surface->last_clear_generation,
        g_ld_fifo_get, g_ld_fifo_put, current);
    yz_frontier_trace_emit(
        YZ_FT_PARITY_SURFACE, target, presented_surface->last_write_kind,
        presented_surface->last_write_generation,
        presented_surface->last_draw_generation,
        presented_surface->last_clear_generation,
        presented_surface->last_copy_generation,
        presented_surface->last_blit_generation,
        presented_surface->last_resolve_generation);
    yz_frontier_trace_emit(
        YZ_FT_PARITY_SURFACE_AUX, target,
        presented_surface->resource_serial,
        presented_surface->last_create_generation,
        presented_surface->last_other_generation,
        presented_surface->last_guest_blit_generation,
        presented_surface->offset, presented_surface->location,
        presented_surface->last_present_copy_generation);
    yz_frontier_trace_emit(
        YZ_FT_PARITY_RENDER, target, current,
        (u32)g_ld_stats.groups_executed,
        (u32)g_ld_stats.group_drop_ring,
        g.cb_used, g.vb_used, g.srv_ring_used,
        presented_surface->last_present_copy_generation);
#endif
    { static u32 last_present_target = LD_INVALID_SURFACE;
      if (target != last_present_target) {
          ld_trace_target("present", target, buffer_id);
          last_present_target = target;
      } }
    /* LD_PRESENT_DBG=1: which surface each present scans out (every 300th). */
    { static int pd = -1; if (pd < 0) pd = getenv("LD_PRESENT_DBG") ? 1 : 0;
      if (pd && (g_ld_frames % 300) == 0)
          fprintf(stderr, "[present] frame %u buffer %u -> surface %u (%u:0x%X %ux%u)\n", g_ld_frames, buffer_id,
                  target, presented_surface->location, presented_surface->offset, presented_surface->w, presented_surface->h); }
    /* LD_PRESENT_SPLIT (default on with LD_PIPELINE=1; 0 = old): submit the frame's own work
     * before the copy into the swap chain buffer and, after Present, wait only for that. The
     * copy waits on the GPU until the display gives a buffer back -- with sync interval 2 and
     * two flips a few ms apart (a title catching up) most of a refresh -- and waiting for it held
     * this thread, which also drains the guest FIFO, 7-9 ms: the next frame came out late too,
     * and Demon's Souls then alternated a full and an empty frame for seconds (NOTES fix 50). */
    static int split = -1;
    if (split < 0) { const char* e = getenv("LD_PRESENT_SPLIT"); split = !(e && e[0] == '0'); }
    int split_wb_late = -1;
    u64 split_fence = 0;
    if (split && ld_pipe_mode() == 1) {
        split_wb_late = ld_rt_writeback_record() || g_ld_wb_unkicked;
        if (ld_kick_now()) split_fence = g.fence_value;
    }
    ld_swap_follow_window();
    /* The picture options (rsx_post_fx.h): when on, the copy / scale below reads their output. */
    g_ld_pres_src_tex = NULL;
    const int post = ld_post_apply(target);
    ID3D12Resource* srcimg = post ? g_ld_pres_src_tex : presented_surface->tex;
    const D3D12_RESOURCE_STATES src_state = post ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                                                 : D3D12_RESOURCE_STATE_RENDER_TARGET;
    const u32 bbi = g.swap->lpVtbl->GetCurrentBackBufferIndex(g.swap);
    ID3D12Resource* bb = g.backbuf[bbi];

    /* A surface of another size than the back buffer (a higher internal resolution, a resized or
     * fullscreen window: fix 74) is drawn into it at the guest aspect ratio with black bars: a
     * box filter when the host size is an exact multiple (2x into the 1280x720 window), bilinear
     * otherwise. Same size: the plain copy below. */
    if (LD_HW(presented_surface) != g_ld_out_w || LD_HH(presented_surface) != g_ld_out_h) {
        const u32 hw = LD_HW(presented_surface), hh = LD_HH(presented_surface);
        const u32 ow = g_ld_out_w, oh = g_ld_out_h;
        u32 dw = ow, dh = (u32)((u64)ow * presented_surface->h / presented_surface->w);
        if (dh > oh) { dh = oh; dw = (u32)((u64)oh * presented_surface->w / presented_surface->h); }
        if (!dw) dw = 1;
        if (!dh) dh = 1;
        const u32 dx = (ow - dw) / 2u, dy = (oh - dh) / 2u;
        ld_pres_note(ow, oh, dx, dy, dw, dh);
        D3D12_RESOURCE_BARRIER pb = {0};
        pb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        pb.Transition.pResource = bb;
        pb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        pb.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        pb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &pb);
        if (dw < ow || dh < oh) {
            static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
            g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(bbi), black, 0, NULL);
        }
        int drawn = 0;
        g_ld_pres_hz_table = g.srv_ring_used;   /* LD_PRES_HAZARD: the ring table the old code takes next */
        if (ld_pres_own()) g_ld_pres_table = ld_present_table(target);
        if (hw % dw == 0 && hh % dh == 0 && hw / dw == hh / dh)
            drawn = ld_downsample_to(target, 0, 0, hw / dw, rtv_handle(bbi), DXGI_FORMAT_R8G8B8A8_UNORM,
                                     dx, dy, dw, dh);
        if (!drawn) drawn = ld_present_bilinear(target, bbi, dx, dy, dw, dh);
        g_ld_pres_table.ptr = 0;
        { static long at = -2;   /* TEST (fix 74): LD_BB_DUMP=<file.ppm> at LD_BB_DUMP_AT=<frame> */
          if (at == -2) { const char* e = getenv("LD_BB_DUMP_AT"); at = e && getenv("LD_BB_DUMP") ? atol(e) : -1; }
          if (at >= 0 && (long)g_ld_frames >= at) {
              at = -1;
              surface_t tmp; memset(&tmp, 0, sizeof tmp);
              tmp.tex = bb; tmp.w = ow; tmp.h = oh; tmp.sq = 4; tmp.fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
              const u64 nb = ld_dump_surface_ppm(getenv("LD_BB_DUMP"), &tmp);
              fprintf(stderr, "[bb-dump] %s %ux%u nonblack=%llu\n", getenv("LD_BB_DUMP"), ow, oh,
                      (unsigned long long)(nb == UINT64_MAX ? 0 : nb));
          } }
        if (!drawn) {
            static u32 n;
            if (PS3_LOG_FIRST(n, 4)) fprintf(stderr, "[present] scaled present failed\n");
        }
        { static u32 last_w, last_h;
          if (dw != last_w || dh != last_h) {
              last_w = dw; last_h = dh;
              fprintf(stderr, "[present] surface %ux%u -> %ux%u at (%u,%u) in %ux%u (%s)\n", hw, hh, dw, dh,
                      dx, dy, ow, oh, hw % dw == 0 && hh % dh == 0 && hw / dw == hh / dh ? "box" : "bilinear");
          } }
        pb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        pb.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &pb);
        goto ld_present_copied;
    }

    ld_pres_note(g_ld_out_w, g_ld_out_h, 0, 0, g_ld_out_w, g_ld_out_h);
    {
    D3D12_RESOURCE_BARRIER bar[2] = {0};
    bar[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar[0].Transition.pResource = srcimg;
    bar[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar[0].Transition.StateBefore = src_state;
    bar[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bar[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar[1].Transition.pResource = bb;
    bar[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    bar[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    bar[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, bar);

    g.list->lpVtbl->CopyResource(g.list, bb, srcimg);

    bar[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    bar[0].Transition.StateAfter = src_state;
    bar[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    bar[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    g.list->lpVtbl->ResourceBarrier(g.list, 2, bar);
    }
ld_present_copied:;
    g_ld_pres_src_tex = NULL;
    /* g_ps3_present_black: the title's port code wants the window black for now (Demon's Souls'
     * DES_SKIP_INTRO hides the boot logos while it fast-forwards them, NOTES fix 96). The frame was
     * drawn as usual; the swap chain buffer is cleared over it. */
    if (g_ps3_present_black) {
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        D3D12_RESOURCE_BARRIER kb = {0};
        kb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        kb.Transition.pResource = bb;
        kb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        kb.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        kb.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
        g.list->lpVtbl->ClearRenderTargetView(g.list, rtv_handle(bbi), black, 0, NULL);
        kb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        kb.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        g.list->lpVtbl->ResourceBarrier(g.list, 1, &kb);
    }
    ld_overlay_draw(bb, bbi);   /* text overlay (ps3_overlay_set), drawn over everything */
    ld_overlay_image_draw(bb, bbi);   /* image overlay (ps3_overlay_image): the boss rush timer */
    /* TEST: LD_PRESENT_DUMP=<prefix> LD_PRESENT_DUMP_AT=<frame>[,<frame>...]: the swap chain buffer as it goes
     * to the screen (picture options and overlays included) into <prefix>_<frame>.ppm, and the presented surface
     * as the game drew it into <prefix>_<frame>_src.ppm (the picture options' input, for a check against them). */
    { static const char* pre = (const char*)-1; static const char* at;
      if (pre == (const char*)-1) { pre = getenv("LD_PRESENT_DUMP"); at = getenv("LD_PRESENT_DUMP_AT"); }
      if (pre && *pre && at) {
          int hit = 0;
          for (const char* p = at; *p; ) {
              char* end; const long f = strtol(p, &end, 10);
              if (end == p) break;
              if (f == (long)g_ld_frames) hit = 1;
              p = *end == ',' ? end + 1 : end;
          }
          if (hit) {
              D3D12_RESOURCE_BARRIER db = {0};
              db.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
              db.Transition.pResource = bb;
              db.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
              db.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
              db.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
              g.list->lpVtbl->ResourceBarrier(g.list, 1, &db);
              surface_t tmp; memset(&tmp, 0, sizeof tmp);
              tmp.tex = bb; tmp.w = g_ld_out_w; tmp.h = g_ld_out_h; tmp.sq = 4; tmp.fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
              char path[MAX_PATH * 2];
              snprintf(path, sizeof path, "%s_%06u.ppm", pre, (unsigned)g_ld_frames);
              const u64 nb = ld_dump_surface_ppm(path, &tmp);
              fprintf(stderr, "[present-dump] %s %ux%u nonblack=%llu\n", path, g_ld_out_w, g_ld_out_h,
                      (unsigned long long)(nb == UINT64_MAX ? 0 : nb));
              snprintf(path, sizeof path, "%s_%06u_src.ppm", pre, (unsigned)g_ld_frames);
              ld_dump_surface_ppm(path, presented_surface);
              db.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
              db.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
              g.list->lpVtbl->ResourceBarrier(g.list, 1, &db);
          }
      } }
    const int wb_late = split_wb_late >= 0 ? split_wb_late : (ld_rt_writeback_record() || g_ld_wb_unkicked);
    ld_flush(LD_FLUSH_PRESENT);
    const u64 present_fence = g.fence_value;
    g_ld_pres_hz_fence = g_ld_pres_hz_table != 0xFFFFFFFFu ? present_fence : 0;   /* LD_PRES_HAZARD */
    if (ld_pipe_mode() == 2) {
        /* Late copies are in the list just submitted: wait for the frame. Early
         * ones were kicked: wait only for the last of those (usually done). */
        ld_pipe_wait(wb_late ? present_fence : g_ld_wb_early_v);
        g_ld_wb_unkicked = 0;
        ld_rt_writeback_commit();
    } else if (ld_pipe_mode() == 0)
        ld_rt_writeback_commit();
    {
        /* LD_PRESENT_INTERVAL=<n> (default 1): the swap chain's sync interval. With 1, Present waits
         * for the monitor's vsync on the same thread that drains the guest FIFO, so a frame whose
         * drain takes more than (16.7 ms - the wait) slips a whole vblank. The guest is paced by its
         * own vblank ticker anyway; 0 hands the frame to the flip-model queue without waiting. */
        static int pi = -1;
        if (pi < 0) { const char* e = getenv("LD_PRESENT_INTERVAL"); pi = e ? atoi(e) : 1; if (pi < 0 || pi > 4) pi = 1; }
        /* LD_PRESENT_PACE=<fraction> (e.g. 0.85; unset/0 = off): space presents out. A title
         * that falls behind its frame rate catches up by rendering two frames back to back, and
         * the walker reaches both flips within a millisecond or two -- then nothing for 30 ms.
         * Every frame is distinct, but on screen that is 30 fps with doubled motion (Demon's
         * Souls' Boletarian Palace at ~58 steps/s: 12% of presents under 4 ms apart; NOTES
         * fix 37). Hold a present that comes sooner than <fraction> of the recent average
         * interval (an average of 30-frame-ish weight, ignoring stalls) until then, at most
         * 20 ms; the commands behind it wait in the guest FIFO meanwhile. */
        extern unsigned long long ps3_qpc_us(void);
        unsigned long long pace_us = 0;
        { static double frac = -1.0, ema_us = 16667.0; static unsigned long long last_us;
          if (frac < 0.0) { const char* e = getenv("LD_PRESENT_PACE"); frac = e ? atof(e) : 0.0;
                            if (frac < 0.0 || frac > 1.0) frac = 0.0; }
          if (frac > 0.0) {
              unsigned long long now = ps3_qpc_us();
              if (last_us) {
                  const double due = (double)last_us + frac * ema_us;
                  if ((double)now < due) {
                      double left = due - (double)now; if (left > 20000.0) left = 20000.0;
                      const unsigned long long until = now + (unsigned long long)left;
                      if (left > 2000.0) Sleep((DWORD)((left - 1500.0) / 1000.0));
                      while (ps3_qpc_us() < until) YieldProcessor();
                      const unsigned long long woke = ps3_qpc_us();
                      pace_us = woke - now; now = woke;
                  }
                  const double iv = (double)(now - last_us);
                  if (iv < 50000.0) ema_us += 0.05 * (iv - ema_us);   /* stalls (loads) do not count */
              }
              last_us = now;
          } }
        /* fix 134: room in the frame queue before a vsync present (logged with the pacing hold) */
        if (g_ld_latency_wait && pi >= 1) {
            const unsigned long long w0 = ps3_qpc_us();
            WaitForSingleObjectEx(g_ld_latency_wait, 100, FALSE);
            pace_us += ps3_qpc_us() - w0;
        }
        const unsigned long long present_t0 = ps3_qpc_us();
        const HRESULT present_hr = g.swap->lpVtbl->Present(g.swap, (UINT)pi,
                                                           pi == 0 && g_ld_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        const unsigned long long present_t1 = ps3_qpc_us();
        g_ld_last_present_us = present_t1;   /* GPU power smoothing runs while frames are presented (fix 203) */
        /* fix 133: exact vblank samples for the guest clock lock -- not for tearing (VRR) presents, whose
         * statistics follow the game's own flips; those keep the WaitForVBlank source as before */
        if (SUCCEEDED(present_hr)) ld_pres_ring_note();   /* fix 134: present number -> time, for the latency notes */
        if (SUCCEEDED(present_hr) && !(pi == 0 && g_ld_tearing)) ldvb_from_stats();
        /* Present-first (LD_PIPELINE=1): now wait for the frame, as the old
         * present did before handing it over, and store the write-back. */
        if (ld_pipe_mode() == 1) { ld_pipe_wait(split_fence ? split_fence : present_fence); ld_rt_writeback_commit(); }
        ld_occ_complete();
        /* LD_PRESENT_LOG=<file>: "<us> <frame> <pace> <present> <gpu wait>" (us) for every
         * Present (window: ld_plog_begin) -- the first column is the time Present returned, on
         * the same clock as DES_STEP_LOG and the "# <us>" note lines.
         * + the swap chain's frame statistics: the last present that reached the screen (its
         * present count and the vblank it was shown on) and this present's count, so the log
         * shows how many refreshes each frame stayed up; then the CPU time this (render) thread
         * used since the previous logged present, and the draws recorded for this frame. */
        { static int perf_reg; if (!perf_reg && g_perf_started) { perf_reg = 1; perf_add_thread("rsx"); } }
        /* name this (render) thread, so a [CRASH] line and the perf "thr" lines say "rsx render" (NOTES fix 148) */
        { static int named; if (!named) { named = 1; ps3_thread_name("rsx render"); } }
        { FILE* f = ld_plog_begin(present_t1);
          if (f) {
              static unsigned long long cpu_last;
              const unsigned long long cpu = ps3_thread_cpu_us();
              DXGI_FRAME_STATISTICS fs; UINT last = 0;
              memset(&fs, 0, sizeof fs);
              if (FAILED(g.swap->lpVtbl->GetFrameStatistics(g.swap, &fs))) memset(&fs, 0, sizeof fs);
              g.swap->lpVtbl->GetLastPresentCount(g.swap, &last);
              fprintf(f, "%llu %u %llu %llu %llu %u %u %u %u %llu %u\n", present_t1, g_ld_frames, pace_us,
                      present_t1 - present_t0, ps3_qpc_us() - present_t1,
                      last, fs.PresentCount, fs.PresentRefreshCount, fs.SyncRefreshCount,
                      cpu_last ? cpu - cpu_last : 0ull, g_ld_frame_draws);
              cpu_last = cpu;
              ld_plog_end(present_t1);
          } }
        g_ld_frame_draws = 0;
        ld_flush_stats_frame();
        ld_vc_stats_frame();
        ld_rstats_frame();
        if (SUCCEEDED(present_hr))
            ld_present_measure_record(g_ld_frames + 1u);
        else {
            fprintf(stderr,
                    "[d3d-fail] Present hr=0x%08lX frame=%u "
                    "target=%u size=%ux%u window=%ux%u\n",
                    (unsigned long)present_hr, g_ld_frames,
                    target, g.surfaces[target].w, g.surfaces[target].h,
                    g.width, g.height);
            ld_dump_dred("Present", present_hr);
            g.ready = 0;
        }
    }
#if !defined(YZ_PERF_CLEAN)
    if (InterlockedCompareExchange(
            &g_ld_diag_post_movie_pending, 0, 0) != 0) {
        const LONG post_movie_present =
            InterlockedIncrement(&g_ld_diag_post_movie_presents);
        if (post_movie_present == 32 &&
            InterlockedCompareExchange(
                &g_ld_diag_post_movie_pending, 0, 1) == 1) {
            char path[MAX_PATH * 2];
            snprintf(
                path, sizeof(path),
                "%s\\semantic_checkpoint_surface.ppm",
                g.vertex_diag_dir);
            const u64 nonblack =
                ld_dump_surface_ppm(path, &g.surfaces[target]);
            fprintf(stderr,
                    "[rsx-vertex-surface] reason=post-movie-32 "
                    "mode=%s target=%u pixels=%llu "
                    "nonblack=%s%llu path=%s\n",
                    ld_vertex_mode_name(), target,
                    (unsigned long long)g.surfaces[target].w *
                        g.surfaces[target].h,
                    nonblack == UINT64_MAX ? "unknown:" : "",
                    (unsigned long long)(
                        nonblack == UINT64_MAX ? 0 : nonblack),
                    path);
            fflush(stderr);
        }
    }
#endif

    { static unsigned long long packets_at_last_frame = 0;
      g_ld_last_frame_draws = (u32)(g_ld_stats.packets_seen - packets_at_last_frame);
      packets_at_last_frame = g_ld_stats.packets_seen; }
    g_ld_frames++;
    if (g_ld_n_pso_pending) ld_pso_sweep();   /* fix 62 */
    g_ld_pso_wait_left_us = g_ld_pso_wait_budget_us;   /* fix 128 */
    /* "psof <pipelines built on the drain thread> <ms> <ms of it reading the disk cache>": all of
     * a frame's builds, also the many under 1 ms that get no "pso" line (fix 62). */
    if (g_ld_frame_pso_us >= 2000)
        ps3_perf_note("psof %u %.1f %.1f", g_ld_frame_pso_n, g_ld_frame_pso_us / 1000.0,
                      g_ld_frame_pso_disk_us / 1000.0);
    g_ld_frame_pso_n = 0; g_ld_frame_pso_us = g_ld_frame_pso_disk_us = 0;
    if (g_ld_frame_texc_us >= 2000)   /* "texc <textures created> <ms>" (fix 62) */
        ps3_perf_note("texc %u %.1f", g_ld_frame_texc_n, g_ld_frame_texc_us / 1000.0);
    g_ld_frame_texc_n = 0; g_ld_frame_texc_us = 0;
    ld_capture_poll();
#if defined(YZ_PERF_PROFILE)
    ld_profile_present(g_ld_frames);
#endif
#if !defined(YZ_PERF_CLEAN)
    /* Autonomous parity capture.  Scalar records remain circular and cheap.
     * Readback begins only after two alternating display surfaces stop
     * receiving writes while FIFO progress continues, and again for the first
     * 16 held-movement presentations.  The latter continues counting to 120
     * without readback so validation does not materially alter movement. */
    {
        static int parity_enabled = -1;
        static char parity_dir[MAX_PATH * 2];
        static u32 observed_write[MAX_SURFACES];
        static u8 observed_valid[MAX_SURFACES];
        static u32 prior_target = LD_INVALID_SURFACE;
        static u32 prior_get;
        static u32 prior_put;
        static u32 dialogue_stable;
        static u64 dialogue_targets;
        static int dialogue_armed;
        static u32 dialogue_captures;
        static u32 movement_frames;
        static u32 movement_captures;
        if (parity_enabled < 0) {
            const char* enabled = getenv("RSX_PARITY_DIAG");
            const char* directory = getenv("RSX_VALIDATION_DIR");
            parity_enabled = enabled && *enabled && directory && *directory;
            if (parity_enabled) {
                strncpy(parity_dir, directory, sizeof(parity_dir) - 1u);
                parity_dir[sizeof(parity_dir) - 1u] = '\0';
            }
        }
        if (parity_enabled) {
            const LONG movement_phase = InterlockedCompareExchange(
                &g_yz_movement_proof_phase, 0, 0);
            const u64 elapsed = g_yz_auto_start_tick
                ? GetTickCount64() - g_yz_auto_start_tick : 0;
            surface_t* surface = &g.surfaces[target];
            const int fifo_progress =
                g_ld_fifo_get != prior_get || g_ld_fifo_put != prior_put;
            const int alternating =
                prior_target != LD_INVALID_SURFACE && prior_target != target;
            const int unchanged = observed_valid[target] &&
                observed_write[target] == surface->last_write_generation;

            if (!dialogue_armed && !dialogue_captures &&
                movement_phase == 0 &&
                ((g_ld_frame_vertex_constant_ring_recycles != 0 &&
                  elapsed >= 300000ull) || elapsed >= 420000ull)) {
                if (g_ld_frame_vertex_constant_ring_recycles != 0) {
                    dialogue_armed = 1;
                    fprintf(
                        stderr,
                        "[parity-diag] DIALOGUE HIGH-DRAW TRIGGER "
                        "elapsed_ms=%llu frame_recycles=%u total_recycles=%llu "
                        "drop_ring=%llu frame=%u flip=%llu\n",
                        (unsigned long long)elapsed,
                        g_ld_frame_vertex_constant_ring_recycles,
                        (unsigned long long)
                            g_ld_vertex_constant_ring_recycles,
                        (unsigned long long)g_ld_stats.group_drop_ring,
                        g_ld_frames,
                        (unsigned long long)g_ld_flip_requested);
                    fflush(stderr);
                } else if (fifo_progress && alternating && unchanged) {
                    dialogue_stable++;
                    if (target < 64u)
                        dialogue_targets |= 1ull << target;
                } else if (fifo_progress) {
                    dialogue_stable = 0;
                    dialogue_targets = target < 64u ? 1ull << target : 0;
                }
                if (dialogue_stable >= 12u &&
                    dialogue_targets &&
                    (dialogue_targets & (dialogue_targets - 1u)) != 0) {
                    dialogue_armed = 1;
                    fprintf(
                        stderr,
                        "[parity-diag] DIALOGUE TRIGGER elapsed_ms=%llu "
                        "stable=%u targets=%016llX drop_ring=%llu "
                        "frame=%u flip=%llu\n",
                        (unsigned long long)elapsed, dialogue_stable,
                        (unsigned long long)dialogue_targets,
                        (unsigned long long)g_ld_stats.group_drop_ring,
                        g_ld_frames,
                        (unsigned long long)g_ld_flip_requested);
                    fflush(stderr);
                }
            }
            if (dialogue_armed && dialogue_captures < 16u) {
                const u32 capture = ++dialogue_captures;
                ld_parity_capture_surface(
                    parity_dir, "dialogue", capture, buffer_id, target);
                if (capture == 16u) {
                    dialogue_armed = 0;
                    yz_frontier_trace_dump(5u);
                    fprintf(
                        stderr,
                        "[parity-diag] DIALOGUE COMPLETE captures=16 "
                        "frame=%u flip=%llu\n",
                        g_ld_frames,
                        (unsigned long long)g_ld_flip_requested);
                    fflush(stderr);
                }
            }

            if (movement_phase == 4) {
                movement_frames++;
                if (movement_captures < 16u) {
                    const u32 capture = ++movement_captures;
                    ld_parity_capture_surface(
                        parity_dir, "movement", capture, buffer_id, target);
                    if (capture == 16u)
                        yz_frontier_trace_dump(6u);
                }
                if (movement_frames == 120u) {
                    yz_frontier_trace_dump(7u);
                    fprintf(
                        stderr,
                        "[parity-diag] MOVEMENT 120 COMPLETE "
                        "captures=16 frame=%u flip=%llu groups=%llu "
                        "drop_ring=%llu\n",
                        g_ld_frames,
                        (unsigned long long)g_ld_flip_requested,
                        (unsigned long long)g_ld_stats.groups_executed,
                        (unsigned long long)g_ld_stats.group_drop_ring);
                    fflush(stderr);
                }
            }

            observed_write[target] = surface->last_write_generation;
            observed_valid[target] = 1;
            prior_target = target;
            prior_get = g_ld_fifo_get;
            prior_put = g_ld_fifo_put;
        }
    }
    /* Capture the actual presented surface at acknowledged input boundaries.
     * This is independent of desktop visibility/focus and is inert unless the
     * promotion controller explicitly enables RSX_MOVEMENT_PROOF. */
    {
        static int movement_capture = -1;
        static char movement_dir[MAX_PATH * 2];
        if (movement_capture < 0) {
            const char* enabled = getenv("RSX_MOVEMENT_PROOF");
            const char* directory = getenv("RSX_VALIDATION_DIR");
            movement_capture = enabled && directory && *directory;
            if (movement_capture) {
                strncpy(movement_dir, directory,
                        sizeof(movement_dir) - 1u);
                movement_dir[sizeof(movement_dir) - 1u] = '\0';
            }
        }
        if (movement_capture) {
            const LONG phase = InterlockedCompareExchange(
                &g_yz_movement_proof_phase, 0, 0);
            static u64 next_probe_tick;
            static u32 probe_serial;
            static u64 probe_delay_ms;
            static u64 probe_interval_ms;
            static int probe_configured;

            if (!probe_configured) {
                const char* delay = getenv("RSX_MOVEMENT_PROOF_DELAY_MS");
                const char* interval = getenv("RSX_MOVEMENT_PROBE_INTERVAL_MS");
                probe_delay_ms = delay && *delay
                    ? _strtoui64(delay, NULL, 10) : 780000ull;
                probe_interval_ms = interval && *interval
                    ? _strtoui64(interval, NULL, 10) : 0ull;
                if (probe_interval_ms && probe_interval_ms < 30000ull)
                    probe_interval_ms = 30000ull;
                probe_configured = 1;
            }

            /* A time threshold alone cannot distinguish authored camera work
             * from playable Akiyama.  In visual-arm mode, retain occasional
             * renderer-surface probes while dialogue input continues.  The
             * proof is armed only after one of these images visibly shows the
             * gameplay HUD, avoiding timing-dependent false positives. */
            if (phase == 0 && probe_interval_ms && g_yz_auto_start_tick) {
                const u64 now = GetTickCount64();
                const u64 elapsed = now - g_yz_auto_start_tick;
                if (elapsed >= probe_delay_ms &&
                    (!next_probe_tick || now >= next_probe_tick)) {
                    char path[MAX_PATH * 2];
                    const u32 serial = ++probe_serial;
                    snprintf(path, sizeof(path),
                             "%s\\frontier_probe_%03u.ppm",
                             movement_dir, serial);
                    {
                        const u64 nonblack =
                            ld_dump_surface_ppm(path, &g.surfaces[target]);
                        fprintf(stderr,
                                "[movement-proof] frontier-probe serial=%u "
                                "elapsed_ms=%llu frame=%u nonblack=%s%llu "
                                "path=%s\n",
                                serial, (unsigned long long)elapsed,
                                g_ld_frames,
                                nonblack == UINT64_MAX ? "unknown:" : "",
                                (unsigned long long)(
                                    nonblack == UINT64_MAX ? 0 : nonblack),
                                path);
                        fflush(stderr);
                    }
                    next_probe_tick = now + probe_interval_ms;
                }
            }
            const char* name = NULL;
            LONG next_phase = phase;
            if (phase == 1) {
                name = "movement_before.ppm";
                next_phase = 2;
            } else if (phase == 3) {
                name = "camera_after.ppm";
                next_phase = 4;
            } else if (phase == 5) {
                name = "movement_after_60s.ppm";
                next_phase = 6;
            }
            if (name) {
                char path[MAX_PATH * 2];
                snprintf(path, sizeof(path), "%s\\%s", movement_dir, name);
                ld_movement_camera_snapshot(phase);
                {
                    const u64 nonblack =
                        ld_dump_surface_ppm(path, &g.surfaces[target]);
                    fprintf(stderr,
                            "[movement-proof] capture phase=%ld frame=%u "
                            "flip=%llu nonblack=%s%llu path=%s\n",
                            phase, g_ld_frames,
                            (unsigned long long)g_ld_flip_requested,
                            nonblack == UINT64_MAX ? "unknown:" : "",
                            (unsigned long long)(
                                nonblack == UINT64_MAX ? 0 : nonblack),
                            path);
                    fflush(stderr);
                }
                InterlockedCompareExchange(
                    &g_yz_movement_proof_phase, next_phase, phase);
                if (next_phase == 6) {
                    fprintf(stderr,
                            "[movement-proof] COMPLETE sustained_ms=60000 "
                            "camera_ms=5000 frame=%u\n", g_ld_frames);
                    fflush(stderr);
                }
            }
        }
    }
    /* Narrow validation readback for the four user-visible orphanage shots.
     * This captures the renderer's actual presented surface and therefore is
     * independent of desktop focus, window visibility, and screenshot APIs.
     * It is inert unless the validation controller supplies both variables. */
    {
        static int validation_capture = -1;
        static u32 validation_dumped = 0;
        static u64 validation_origin = UINT64_MAX;
        static char validation_dir[MAX_PATH * 2];
        if (validation_capture < 0) {
            const char* enabled = getenv("RSX_VALIDATION_CAPTURE");
            const char* directory = getenv("RSX_VALIDATION_DIR");
            validation_capture = enabled && directory && *directory;
            if (validation_capture) {
                strncpy(validation_dir, directory,
                        sizeof(validation_dir) - 1u);
                validation_dir[sizeof(validation_dir) - 1u] = '\0';
            }
        }
        /* The a010 file-lifetime gate is the authoritative scene boundary in
         * clean production builds.  The older exact-mesh gate was useful for
         * a geometry experiment but is not guaranteed to occur in every
         * authored camera block, so using it for validation can miss the
         * entire scene even while valid draws are being presented. */
        if (validation_capture && validation_origin == UINT64_MAX &&
            InterlockedCompareExchange(&g_yz_a010_root_active, 0, 0) != 0) {
            validation_origin = g_ld_flip_requested;
            fprintf(stderr,
                    "[validation-capture] a010 origin flip=%llu frame=%u\n",
                    (unsigned long long)validation_origin, g_ld_frames);
        }
        if (validation_capture && validation_origin != UINT64_MAX) {
            /* Scene-open itself is a 43-flip black/fade interval.  Preserve
             * the original four-shot spacing after that measured lead-in so
             * the promotion run lands on the outdoor ground, children,
             * over-shoulder hair, and face close-up rather than the fade,
             * sink, and pre-pickup phone shots. */
            static const u64 offsets[] = {43, 128, 302, 316};
            static const char* labels[] = {
                "background-ground", "children-eyes", "hair", "face-eyes"
            };
            for (u32 i = 0; i < sizeof(offsets) / sizeof(offsets[0]); ++i) {
                const u64 requested = validation_origin + offsets[i];
                if (!(validation_dumped & (1u << i)) &&
                    g_ld_flip_requested >= requested) {
                    char path[MAX_PATH * 2];
                    snprintf(path, sizeof(path),
                             "%s\\orphanage_gpu_%s_flip_%llu.ppm",
                             validation_dir, labels[i],
                             (unsigned long long)requested);
                    const u64 nonblack =
                        ld_dump_surface_ppm(path, &g.surfaces[target]);
                    fprintf(stderr,
                            "[validation-capture] label=%s requested_flip=%llu "
                            "actual_flip=%llu frame=%u target=%u "
                            "nonblack=%s%llu path=%s\n",
                            labels[i], (unsigned long long)requested,
                            (unsigned long long)g_ld_flip_requested,
                            g_ld_frames, target,
                            nonblack == UINT64_MAX ? "unknown:" : "",
                            (unsigned long long)(
                                nonblack == UINT64_MAX ? 0 : nonblack),
                            path);
                    validation_dumped |= 1u << i;
                }
            }
        }
    }
#endif
    /* First 32 frames verbatim, then every 32nd: keeps the log bounded while
     * making the TRUE frame count measurable from the log. (The old hard cap
     * at 32 made "stalls at frame ~32" unfalsifiable from the .err alone.) */
    if (g_ld_frames <= 32 || (g_ld_frames & 31) == 0)
        fprintf(stderr,
                "[live-draw] frame %u packets[seen=%llu queued=%llu movie=%llu qfull=%llu] "
                "groups[seen=%llu exec=%llu empty=%llu drop{fetch=%llu degen=%llu prim=%llu "
                "alloc=%llu pso=%llu ring=%llu surface=%llu}] clears[guest=%llu badsurf=%llu implicitZ=%llu] "
                "textures[cached=%u/%u full=%llu decodefail=%llu depthSRV=%llu rejectZ=%llu] "
                "vtex[cached=%u enabled=%llu binds=%llu uploads=%llu refresh=%llu "
                "unsupported=%llu missingTXL=%llu] divider=%llu "
                "balance[p=%s g=%s] binds[white=%llu real=%llu surf=%llu] (cumulative)\n",
                g_ld_frames,
                g_ld_stats.packets_seen, g_ld_stats.packets_queued,
                g_ld_stats.packets_movie, g_ld_stats.packets_queue_full,
                g_ld_stats.groups_seen, g_ld_stats.groups_executed,
                g_ld_stats.groups_empty, g_ld_stats.group_drop_fetch,
                g_ld_stats.group_drop_degenerate, g_ld_stats.group_drop_primitive,
                g_ld_stats.group_drop_alloc, g_ld_stats.group_drop_pso,
                g_ld_stats.group_drop_ring, g_ld_stats.group_drop_surface,
                g_ld_stats.clears, g_ld_stats.clear_drop_surface,
                g_ld_stats.implicit_depth_clears,
                g.n_textures, MAX_TEXTURES,
                (unsigned long long)g_ld_texture_cache_full,
                (unsigned long long)g_ld_texture_decode_fail,
                (unsigned long long)g_ld_zdepth_srv_binds,
                (unsigned long long)g_ld_zdepth_srv_reject_no_write,
                g.n_vtex,
                (unsigned long long)g_ld_vtex_enabled,
                (unsigned long long)g_ld_vtex_binds,
                (unsigned long long)g_ld_vtex_uploads,
                (unsigned long long)g_ld_vtex_refreshes,
                (unsigned long long)g_ld_vtex_unsupported,
                (unsigned long long)g_ld_vtex_missing_for_txl,
                (unsigned long long)g_ld_divider_fetches,
                g_ld_stats.packets_seen == g_ld_stats.packets_queued +
                    g_ld_stats.packets_movie + g_ld_stats.packets_queue_full ? "ok" : "BAD",
                g_ld_stats.groups_seen == ld_groups_accounted() ? "ok" : "BAD",
                g_ld_bind_white, g_ld_bind_real, g_ld_bind_surf);
    /* [fps] heartbeat: direct frame-rate logging, one line per ~5s wall.
     * Exists because pace repeatedly had to be inferred from frame-counter
     * arithmetic and log ordering, and two such inferences were wrong in one
     * night (s42). Volume-bounded per LESSONS #6c. */
    { static ULONGLONG fps_t0 = 0; static u32 fps_f0 = 0;
      ULONGLONG now = GetTickCount64();
      if (fps_t0 == 0) { fps_t0 = now; fps_f0 = g_ld_frames; }
      else if (now - fps_t0 >= 5000) {
          /* PS1_PC=1: the R3000 state block (0x76C080) on the same heartbeat.
           *
           * READ +0x124 (instructions retired), NOT +0x108. The interpreter
           * loads PC from +0x108 on entry (lwz r26, 0x108(r23) at 0x001066CC)
           * and writes it back only in its epilogue (stw r26, 0x108(r23) at
           * 0x00106964) -- and it has not returned, because it is entered once
           * and loops internally. So +0x108 is stale from boot: 280,000 reads
           * across 14 samples gave 0xBFC00000 every time while +0x124 climbed
           * past a billion. Reading that as "stuck at the reset vector" would
           * be wrong twice over -- the epilogue does `ori r26, r26, 0x80`
           * first, so a real exit there could not even write 0xBFC00000.
           *
           * +0x124 is updated from inside the loop and is the honest progress
           * signal. Finding the LIVE pc needs the interpreter's register, not
           * this field. */
          { static int pc_on = -1;
            if (pc_on < 0) pc_on = getenv("PS1_PC") ? 1 : 0;
            if (pc_on) {
                extern uint32_t vm_read32(uint64_t);
                /* One read of +0x108 cannot tell a reset loop from a field that
                 * is simply not live between interpreter entries -- both look
                 * like a constant 0xBFC00000. So sample it hard: 20000 reads,
                 * and report how many DISTINCT values appear plus the lowest
                 * and highest. A live PC sweeps; a dead field does not. */
                uint32_t lo = 0xFFFFFFFFu, hi = 0, prev = 0, chg = 0;
                for (int k = 0; k < 20000; k++) {
                    uint32_t v = vm_read32(0x76C080u + 0x108u);
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                    if (k && v != prev) chg++;
                    prev = v;
                }
                /* The PS1 GPU command ring. func_0010F658 pushes one 0x100-byte
                 * packet per GP0 batch (header 3 at +0, payload from +0x10) and
                 * advances a write offset; the four GPU SPUs consume it. If this
                 * offset never moves, the R3000 is not producing draw commands
                 * at all, and no amount of SPU-side work will help.
                 *
                 *   ring_off_ptr = *(TOC-0x794C)   (TOC = 0x1C3D30)
                 *   ring_base    = *(TOC-0x7918)
                 * from func_0010F658's first two instructions. */
                uint32_t roff_p = vm_read32(0x1BC3E4u);
                uint32_t rbase  = vm_read32(0x1BC418u);
                uint32_t roff   = roff_p ? vm_read32(roff_p) : 0xFFFFFFFFu;
                /* Each GPU SPU polls its OWN local store at 0x15010 for that
                 * offset (it reports that address to the PPU through its
                 * outbound mailbox during init), and a raw SPU's local store is
                 * aliased into guest memory at 0xE0000000 + n*0x100000 -- so
                 * these four reads see exactly what the SPU sees. If they match
                 * `off`, the kick landed and the SPUs are simply not reacting;
                 * if they do not, the kick is being lost. Opposite problems. */
                /* +0x15010 is the offset the PPU publishes to this SPU;
                 * +0x15020 is how far the SPU has actually CONSUMED (its work
                 * loop at 0x3158 advances it by 0x100 per packet under the same
                 * 0x007FFFFF mask the PPU uses, and stores it back). The pair
                 * separates "the SPUs are not being told" from "the SPUs are
                 * told and not working" from "both are fine and the problem is
                 * downstream in compositing". */
                uint32_t ls[4], cons[4];
                for (int n = 0; n < 4; n++) {
                    uint32_t w = 0xE0000000u + (uint32_t)n * 0x100000u;
                    ls[n]   = vm_read32(w + 0x15010u);
                    cons[n] = vm_read32(w + 0x15020u);
                }
                /* The scheduler's own state. func_00105FA8 hands the
                 * interpreter a budget at +0x120; when that is permanently zero
                 * the interpreter spins without executing. These are the fields
                 * it works from, so a frozen run says WHICH state it froze in
                 * rather than just that it froze. */
                fprintf(stderr, "[ps1] pc=0x%08X(chg=%u) exited=%u total=%u"
                                " cost=%u budget=%d reason=%d evhead=0x%08X"
                                " ring[off=0x%08X] pub[%06X %06X %06X %06X]"
                                " done[%06X %06X %06X %06X]\n",

                        lo, chg,
                        vm_read32(0x76C080u + 0x110u),
                        vm_read32(0x76C080u + 0x124u),
                        vm_read32(0x76C080u + 0x114u),
                        (int32_t)vm_read32(0x76C080u + 0x120u),
                        (int32_t)vm_read32(0x76C080u + 0x138u),
                        vm_read32(0x76C080u + 0x540u),
                        roff, ls[0], ls[1], ls[2], ls[3],
                        cons[0], cons[1], cons[2], cons[3]);
                /* Does PS1 VRAM actually have pixels in it?
                 *
                 * The texture the PS3 side binds for the PS1 framebuffer is
                 * location 1 (RSX local), offset 0x400000, 1024x512 fmt 0xE2 --
                 * exactly PS1 VRAM. Everything upstream of here is now known
                 * good (the four GPU SPUs consume every packet the R3000
                 * produces), so this is the first place the picture can go
                 * missing: either the SPUs are not writing pixels, or they are
                 * and our compositing drops them. Count non-zero words rather
                 * than guessing from a window capture -- PrintWindow on a D3D12
                 * swapchain cannot tell "black" from "capture failed". */
                { const u8* fb = guest_ptr(1u, 0x400000u, 1024u * 512u * 2u);
                  /* The guest EA of PS1 VRAM, once. Watching 0xC0400000 --
                   * derived from cellGcmSys's localAddress -- caught no writes
                   * at all from either the PPU store path or SPU DMA, which is
                   * either a real finding or a wrong address. This says which,
                   * instead of assuming. */
                  { static int shown = 0;
                    extern uint8_t* vm_base;
                    if (!shown && fb && vm_base) { shown = 1;
                        fprintf(stderr, "[ps1] VRAM guest EA = 0x%08X\n",
                                (u32)(size_t)(fb - vm_base)); } }
                  if (!fb) fprintf(stderr, "[ps1] vram: not mapped\n");
                  else {
                      u32 nz = 0, first = 0xFFFFFFFFu, n = 1024u * 512u / 2u;
                      const u32* w32 = (const u32*)fb;
                      for (u32 i = 0; i < n; i++)
                          if (w32[i]) { nz++; if (first == 0xFFFFFFFFu) first = i * 4u; }
                      fprintf(stderr, "[ps1] vram nonzero=%u/%u first=+0x%X\n",
                              nz, n, first == 0xFFFFFFFFu ? 0u : first);
                      /* PS1_EVENTS=1: the three kernel events the BIOS polls.
                       *
                       * The BIOS parks at 0xBFC53840 calling TestEvent
                       * (B-table 0x0B, trampoline 0xBFC58B60) on three
                       * descriptors loaded from PS1 kernel RAM 0x0000B21C,
                       * 0x0000B224 and 0x0000B228. Reading their event CLASS
                       * says what it is waiting for; the PS1 CD class is
                       * 0xF0000003.
                       *
                       * PS1 RAM base is *(TOC-0x79D4) = 0x00770780, and the
                       * interpreter reads PS1 memory with lwbrx -- PS1 RAM is
                       * stored LITTLE-endian in guest memory, so every read
                       * here has to be byte-swapped. Reading it big-endian
                       * would produce plausible-looking nonsense. */
                      { static int ev = -1; static int ev_done = 0;
                        if (ev < 0) ev = getenv("PS1_EVENTS") ? 1 : 0;
                        static int ev_beats = 0;
                        if (ev && !ev_done && ++ev_beats >= 3) {
                            ev_done = 1;
                            const u32 ram = vm_read32(0x001BC35Cu);
                            #define PS1LE(a) __builtin_bswap32(vm_read32((ram) + (u32)(a)))
                            const u32 tot_evcb = PS1LE(0x0120);
                            const u32 tot_size = PS1LE(0x0124);
                            fprintf(stderr, "[ps1ev] ram=0x%08X  EvCB tbl=0x%08X size=%u\n",
                                    ram, tot_evcb, tot_size);
                            /* All FIVE slots CdInit fills, not just the three
                             * the poll loop reads: -0x4de8/-0x4de4/-0x4de0/
                             * -0x4ddc/-0x4dd8 = 0xB218..0xB228. All zero means
                             * CdInit never ran; a mix means it ran partway. */
                            static const u32 slot[5] = { 0xB218u, 0xB21Cu, 0xB220u,
                                                         0xB224u, 0xB228u };
                            for (int k = 0; k < 5; k++) {
                                const u32 h = PS1LE(slot[k]);
                                fprintf(stderr, "[ps1ev]   slot 0x%04X handle=0x%08X",
                                        slot[k], h);
                                if ((h >> 24) == 0xF1u && tot_evcb) {
                                    const u32 idx = h & 0xFFFFu;
                                    const u32 cb  = (tot_evcb & 0x1FFFFFu) + idx * 0x1Cu;
                                    fprintf(stderr, "  idx=%u class=0x%08X status=0x%08X"
                                                    " spec=0x%08X mode=0x%08X",
                                            idx, PS1LE(cb + 0), PS1LE(cb + 4),
                                            PS1LE(cb + 8), PS1LE(cb + 12));
                                }
                                fprintf(stderr, "\n");
                            }
                            /* Dump the whole EvCB table. The table pointer
                             * itself is valid (0xA000E028, 448 bytes = 16
                             * entries of 0x1C), so the PS1 kernel IS up and
                             * events CAN be opened. Whether any ARE distinguishes
                             * "CdInit specifically never ran" from "nothing ever
                             * opens an event", which are very different faults.
                             * EvCB layout: class +0, status +4, spec +8,
                             * mode +0xC, func +0x10. */
                            { const u32 tb = tot_evcb & 0x1FFFFFu;
                              const u32 n = tot_size / 0x1Cu;
                              u32 live = 0;
                              for (u32 i = 0; i < n && i < 32; i++) {
                                  const u32 cb = tb + i * 0x1Cu;
                                  const u32 cls = PS1LE(cb + 0);
                                  const u32 st  = PS1LE(cb + 4);
                                  if (!cls && !st) continue;
                                  live++;
                                  fprintf(stderr, "[ps1ev]   EvCB[%2u] class=0x%08X"
                                                  " status=0x%08X spec=0x%08X"
                                                  " mode=0x%08X func=0x%08X\n",
                                          i, cls, st, PS1LE(cb + 8),
                                          PS1LE(cb + 12), PS1LE(cb + 16));
                              }
                              fprintf(stderr, "[ps1ev]   %u of %u EvCB entries in use\n",
                                      live, n); }
                            #undef PS1LE
                        } }
                      /* PS1_GP0HIST=1: which GP0 PRIMITIVES the ring actually
                       * carries, as a histogram over the last 64 packets.
                       *
                       * "The menu draws but nothing 3D does" is a statement
                       * about primitive TYPES, and no counter here reported
                       * those -- packets, groups and VRAM pixels all count the
                       * same whether the PS1 is drawing a textured rectangle or
                       * a gouraud triangle. GP0 opcodes: 0x20-0x3F polygons,
                       * 0x40-0x5F lines, 0x60-0x7F rectangles, 0x80+ transfers,
                       * 0x00-0x1F misc/state. If the 3D is missing because the
                       * polygons never reach the ring, that is upstream in the
                       * R3000; if they reach it, it is the rasteriser or the
                       * composite. Opposite halves of the pipeline. */
                      { static int gh = -1;
                        if (gh < 0) gh = getenv("PS1_GP0HIST") ? 1 : 0;
                        if (gh && rbase && roff >= 0x4000u) {
                            unsigned cls[8] = {0}; unsigned pk_types[8] = {0};
                            for (u32 k = 1; k <= 64u; k++) {
                                const u32 pk = rbase + ((roff - k * 0x100u) & 0x007FFFFFu);
                                pk_types[vm_read32(pk) & 7u]++;
                                for (u32 q = 0; q < 60u; q++) {
                                    const u32 w = vm_read32(pk + 0x10u + q * 4u);
                                    if (!w) continue;
                                    cls[(w >> 24) >> 5]++;   /* opcode/0x20 */
                                }
                            }
                            /* PS1 VRAM comes out solid 0x83E0 -- R=0, G=31,
                             * B=0, mask bit set -- across the full 640-pixel
                             * display width, fully written (207 DMA writes per
                             * 64-byte block). Something paints the screen
                             * green. GP0 0x02 is Fill Rectangle and its colour
                             * word is right here in the ring, so print the
                             * fills: if the guest asks for green, the bug is
                             * upstream in the R3000; if it asks for something
                             * else, our SPU rasteriser is packing the colour
                             * wrong. Opposite halves of the pipeline. */
                            for (u32 k = 1; k <= 64u; k++) {
                                const u32 pk = rbase + ((roff - k * 0x100u) & 0x007FFFFFu);
                                for (u32 q = 0; q < 58u; q++) {
                                    const u32 w = vm_read32(pk + 0x10u + q * 4u);
                                    if ((w >> 24) != 0x02u) continue;
                                    fprintf(stderr, "[gp0fill] pkt+0x%X"
                                                    " cmd=%08X xy=%08X wh=%08X\n",
                                            0x10u + q * 4u, w,
                                            vm_read32(pk + 0x14u + q * 4u),
                                            vm_read32(pk + 0x18u + q * 4u));
                                    break;
                                }
                            }
                            fprintf(stderr, "[gp0hist] last 64 pkts types[");
                            for (int q = 0; q < 8; q++) fprintf(stderr, "%u ", pk_types[q]);
                            fprintf(stderr, "] words: misc=%u POLY=%u line=%u"
                                            " rect=%u xfer=%u %u %u %u\n",
                                    cls[0], cls[1], cls[2], cls[3],
                                    cls[4], cls[5], cls[6], cls[7]);
                        } }
                      /* PS1_RINGDUMP=1: the last few GP0 command packets.
                       *
                       * func_0010F658 writes one 0x100-byte packet per batch:
                       * a type word at +0 (it writes 3 in one variant and 2 in
                       * another) and the payload from +0x10. The four GPU SPUs
                       * consume every packet and never DMA a pixel to VRAM, so
                       * the question is what these packets actually contain --
                       * PS1 GP0 drawing commands, or only state and sync. */
                      { static int rd2 = -1; static int shown = 0;
                        if (rd2 < 0) rd2 = getenv("PS1_RINGDUMP") ? 1 : 0;
                        if (rd2 && shown < 3 && rbase && roff >= 0x300u) {
                            shown++;
                            for (int k = 3; k >= 1; k--) {
                                const u32 pk = rbase + ((roff - (u32)k * 0x100u) & 0x007FFFFFu);
                                fprintf(stderr, "[ring] pkt@0x%08X type=%u:", pk,
                                        vm_read32(pk));
                                for (u32 q = 0; q < 12; q++)
                                    fprintf(stderr, " %08X", vm_read32(pk + 0x10u + q * 4u));
                                fprintf(stderr, "\n");
                            }
                        } }
                      { static u32 rdy = 0;
                        if (!rdy) { const char* re = getenv("PS1_VRAM_READY");
                                    rdy = re ? (u32)strtoul(re, 0, 0) : 20000u; }
                        if (nz >= rdy) g_ld_ps1_vram_ready = 1; }
                      /* PS1_FBDUMP=<path>: write PS1 VRAM out as a PPM.
                       *
                       * This exists because "the window is black" was an
                       * ASSUMPTION for a long stretch of this port: PrintWindow
                       * on a D3D12 swapchain returns black whether the page is
                       * black or the capture simply failed, so every screenshot
                       * was unfalsifiable. This reads the pixels the PS1 itself
                       * produced, straight out of guest memory, with no D3D and
                       * no window involved. 1024x512, 16-bit 1-5-5-5, pitch
                       * 2048 -- the format the [tex-refresh] line reports. */
                      /* ONE dump, taken once the framebuffer has at least
                       * PS1_FBDUMP_MIN non-zero words (default 20000).
                       *
                       * It used to write a 1.5 MB PPM on every heartbeat, and
                       * that instrumentation was itself most of the
                       * "nondeterminism" this port was chasing: runs carrying
                       * the periodic dump reached 0-7,127 non-zero words, while
                       * clean runs reach 75,527 every time. Measuring the thing
                       * was changing it. One dump, gated on content. */
                      { const char* dp = getenv("PS1_FBDUMP");
                        static int dumped = 0;
                        u32 want = 20000;
                        { const char* mn = getenv("PS1_FBDUMP_MIN");
                          if (mn) want = (u32)strtoul(mn, 0, 0); }
                        if (dp && !dumped && nz >= want) {
                            dumped = 1;
                            char path[512];
                            snprintf(path, sizeof path, "%s", dp);
                            FILE* f = fopen(path, "wb");
                            if (f) {
                                fprintf(f, "P6\n1024 512\n255\n");
                                for (u32 y = 0; y < 512; y++) {
                                    const u8* row = fb + (size_t)y * 2048u;
                                    for (u32 x = 0; x < 1024; x++) {
                                        u16 p = (u16)(row[x * 2] | (row[x * 2 + 1] << 8));
                                        u8 rgb[3];
                                        rgb[0] = (u8)(((p >> 10) & 0x1F) * 255 / 31);
                                        rgb[1] = (u8)(((p >> 5)  & 0x1F) * 255 / 31);
                                        rgb[2] = (u8)(( p        & 0x1F) * 255 / 31);
                                        fwrite(rgb, 1, 3, f);
                                    }
                                }
                                fclose(f);
                            }
                        } }
                  } }
                (void)hi; (void)rbase;
            } }
          fprintf(stderr, "[fps] %.1f (frames %u..%u over %.1fs)\n",
                  (g_ld_frames - fps_f0) * 1000.0 / (double)(now - fps_t0),
                  fps_f0, g_ld_frames, (now - fps_t0) / 1000.0);
          fps_t0 = now; fps_f0 = g_ld_frames;
      } }
    /* RSX_DUMP_EVERY=N: also dump every Nth frame, not just the first 8 --
     * a title whose content starts after the boot clears is invisible otherwise. */
    static int ld_dump_every = -1;
    if (ld_dump_every < 0) { const char* e = getenv("RSX_DUMP_EVERY"); ld_dump_every = e ? atoi(e) : 0; }
    if (LD_DIAG_ENABLED("RSX_DUMP") &&
        (g_ld_frames <= 8 || (ld_dump_every > 0 && (g_ld_frames % (u32)ld_dump_every) == 0))) {
        /* Dump the presented color surface (RENDER_TARGET state -> safe). */
        const u32 cur = current_surface();
        if (cur != LD_INVALID_SURFACE) {
            char path[256];
            snprintf(path, sizeof(path), "scratch\\ld_frame_%02u.ppm", g_ld_frames);
            ld_dump_surface_ppm(path, &g.surfaces[cur]);
        }
    }
#if !defined(YZ_PERF_CLEAN)
    if (rsx_live_draw_a010_probe_active()) {
        const u32 elapsed = g_ld_frames - g_ld_a010_probe_start_frame;
        const int targeted = getenv("RSX_A010_SURFACE_DUMP") != NULL;
        u32 sample_every = 16u;
        const char *sample_every_env = getenv("RSX_A010_SURFACE_EVERY");
        if (sample_every_env) {
            const int parsed = atoi(sample_every_env);
            if (parsed > 0 && parsed <= 64)
                sample_every = (u32)parsed;
        }
        /* Loading consumes roughly 150 fast flips before a010. Sampling every
         * 16 frames spans the load and complete AUTH window while keeping the
         * synchronous readbacks from becoming the scene's clock. */
        const int world_ready =
            InterlockedCompareExchange(&g_ld_a010_world_ready, 0, 0) != 0;
        /* Targeted readbacks are intentionally expensive: each surface dump
         * submits and fences the open D3D12 list.  Do not perturb the producer
         * while it is still assembling the first a010 world command chain;
         * begin targeted capture only after a real scene mesh was observed. */
        const int capture_once =
            targeted && getenv("RSX_A010_CAPTURE_ONCE") != NULL;
        const int explicit_probe_fallback =
            capture_once && getenv("RSX_A010_PROBE") != NULL &&
            elapsed >= 192u;
        /* The exact healthy-mesh tuple is the strongest capture gate, but a
         * broken natural scene may never produce it. An explicitly requested
         * one-shot probe therefore gets one bounded fallback after 192 scene
         * flips, late enough to be past a010's loading/transition frames. */
        if ((!targeted || world_ready || explicit_probe_fallback) &&
            (elapsed % sample_every) == 0 &&
            (!targeted || elapsed <= 208u ||
             (capture_once && g_ld_a010_probe_sample == 0u))) {
            u64 mask = g_ld_a010_probe_touched;
            const u32 cur = current_surface();
            if (targeted) {
                mask = 0;
                for (u32 i = 0; i < g.n_surfaces && i < 64; i++) {
                    const u32 off = g.surfaces[i].offset;
                    /* Working a010 replay: 0xE40000 and 0x1800000 carry
                     * 1,481/1,727 scene draws; 0x2D10000 and 0x2710000 are
                     * the two depth-derived color passes; 0x1440000 is the
                     * final seven-draw composite. */
                    if (off == 0x00E40000u || off == 0x01800000u ||
                        off == 0x02D10000u || off == 0x02710000u ||
                        off == 0x01440000u ||
                        i == target)
                        mask |= 1ull << i;
                }
            } else if (cur < 64) {
                mask |= 1ull << cur;
            }
            fprintf(stderr,
                    "[a010-probe] SAMPLE n=%u live_frame=%u elapsed=%u "
                    "present=%u current=%u buffer=%u touched=0x%016llX "
                    "surfaces=%u targeted=%d\n",
                    g_ld_a010_probe_sample, g_ld_frames, elapsed, target, cur,
                    buffer_id, (unsigned long long)mask, g.n_surfaces,
                    targeted);
            for (u32 i = 0; i < g.n_surfaces && i < 64; i++) {
                if (!(mask & (1ull << i))) continue;
                char path[256];
                snprintf(path, sizeof(path),
                         "scratch\\a010_probe\\sample_%03u_frame_%05u_"
                         "surface_%02u_off_%08X.ppm",
                         g_ld_a010_probe_sample, g_ld_frames, i,
                         g.surfaces[i].offset);
                ld_dump_surface_ppm(path, &g.surfaces[i]);
                fprintf(stderr,
                        "[a010-probe] SURFACE sample=%u index=%u location=%u "
                        "offset=0x%08X size=%ux%u role=%s\n",
                        g_ld_a010_probe_sample, i, g.surfaces[i].location,
                        g.surfaces[i].offset, g.surfaces[i].w,
                        g.surfaces[i].h,
                        i == target ? "present" : "offscreen");
            }
            g_ld_a010_probe_touched = 0;
            g_ld_a010_probe_sample++;
            fflush(stderr);
            if (capture_once) {
                FILE* acceptance =
                    fopen("scratch\\a010_acceptance.txt", "a");
                if (acceptance) {
                    fprintf(acceptance,
                            "surface-capture sample=%u frame=%u mask=%016llX\n",
                            g_ld_a010_probe_sample - 1u, g_ld_frames,
                            (unsigned long long)mask);
                    fclose(acceptance);
                }
                InterlockedExchange(&g_ld_a010_probe_active, 0);
            }
        }
        if (elapsed >= 640 &&
            (!capture_once || g_ld_a010_probe_sample != 0u)) {
            fprintf(stderr,
                    "[a010-probe] END frame-cap live_frame=%u samples=%u\n",
                    g_ld_frames, g_ld_a010_probe_sample);
            fflush(stderr);
            InterlockedExchange(&g_ld_a010_probe_active, 0);
        }
    }
#endif

    /* new frame: reset per-frame ring cursors */
    g.vb_used = 0; g.ib_used = 0; g.cb_used = 0; g.ps_cb_used = 0;
    g.srv_ring_used = 0; g.smp_ring_used = 0;
#if !defined(YZ_PERF_CLEAN)
    g_ld_frame_vertex_constant_ring_recycles = 0;
#endif
    g.depth_cleared = 0;
    /* Per-zeta resources model persistent RSX memory.  Do not mark them
     * uncleared at a host-frame boundary: the implicit-clear branch would
     * erase depth rendered in an earlier frame and demote had_write before a
     * later pass can sample that zeta.  Only an actual guest depth clear may
     * clear/demote a tracked zeta (sink_clear does that above). */
}

void rsx_live_draw_shutdown(void)
{
    if (!g.ready) return;
    ld_vertex_diag_emit("shutdown", 1);
    ld_present_measure_dump();
    /* let the GPU drain, then release. (Best-effort; process teardown also
     * reclaims.) */
    ld_flush(LD_FLUSH_SHUTDOWN);
#if defined(YZ_PERF_PROFILE)
    fprintf(stderr,
            "[rsx-perf-summary] frames=%u "
            "pso{look=%llu hit=%llu miss=%llu probes=%llu full=%llu "
            "cached=%u capacity=%u mem_kb=%.1f} "
            "reject{requests=%llu unique=%u "
            "world=%llu/%u character=%llu/%u "
            "ui=%llu/%u other=%llu/%u} "
            "hlsl{vs_lookup=%llu vs_hit=%llu vs_compile=%llu vs_unique=%u "
            "ps_lookup=%llu ps_hit=%llu ps_compile=%llu ps_unique=%u} "
            "time_ms{decompile=%.3f vs_compile=%.3f ps_compile=%.3f "
            "create_pso=%.3f flush=%.3f fence=%.3f draw_cpu=%.3f} "
            "vertex{path=%s used_avg=%.3f used_max=%u "
            "legacy_mb=%.3f actual_mb=%.3f fetch_pack_ms=%.3f} "
            "vb_sync{flushes=%llu flush_ms=%.3f wait_ms=%.3f} "
            "frame{count=%llu avg_ms=%.3f compile_free=%llu "
            "compile_free_avg_ms=%.3f} "
            "draw{input_v=%llu expanded_v=%llu vb_mb=%.3f} "
            "tex{cached=%u evictions=%llu upload_mb=%.3f "
            "decode=%llu decode_ms=%.3f} "
            "high{upload_mb=%.3f vb_mb=%.3f retired=%u}\n",
            g_ld_frames,
            (unsigned long long)g_ld_profile.total.pso_lookups,
            (unsigned long long)g_ld_profile.total.pso_hits,
            (unsigned long long)g_ld_profile.total.pso_misses,
            (unsigned long long)g_ld_profile.total.pso_probes,
            (unsigned long long)g_ld_profile.total.pso_full,
            g.n_psos,
            MAX_PSOS,
            (double)sizeof(g.psos) / 1024.0,
            (unsigned long long)g_ld_profile.total.pso_full,
            g_ld_profile.n_rejected_pso_keys,
            (unsigned long long)
                g_ld_profile.rejected_pso_requests[LD_REJECT_WORLD],
            g_ld_profile.rejected_pso_unique[LD_REJECT_WORLD],
            (unsigned long long)
                g_ld_profile.rejected_pso_requests[LD_REJECT_CHARACTER],
            g_ld_profile.rejected_pso_unique[LD_REJECT_CHARACTER],
            (unsigned long long)
                g_ld_profile.rejected_pso_requests[LD_REJECT_UI],
            g_ld_profile.rejected_pso_unique[LD_REJECT_UI],
            (unsigned long long)
                g_ld_profile.rejected_pso_requests[LD_REJECT_OTHER],
            g_ld_profile.rejected_pso_unique[LD_REJECT_OTHER],
            (unsigned long long)g_ld_profile.total.vs_blob_lookups,
            (unsigned long long)g_ld_profile.total.vs_blob_hits,
            (unsigned long long)g_ld_profile.total.vs_compile_calls,
            g_ld_profile.n_vs_hashes,
            (unsigned long long)g_ld_profile.total.ps_blob_lookups,
            (unsigned long long)g_ld_profile.total.ps_blob_hits,
            (unsigned long long)g_ld_profile.total.ps_compile_calls,
            g_ld_profile.n_ps_hashes,
            ld_profile_ticks_ms(g_ld_profile.total.decompile_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.vs_compile_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.ps_compile_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.create_pso_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.flush_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.fence_wait_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.sink_end_qpc),
            ld_vertex_mode_name(),
            g_ld_profile.total.used_attribute_draws
                ? (double)g_ld_profile.total.used_attribute_sum /
                      (double)g_ld_profile.total.used_attribute_draws
                : 0.0,
            g_ld_profile.total_used_attribute_max,
            (double)g_ld_profile.total.legacy_vertex_upload_bytes /
                (1024.0 * 1024.0),
            (double)g_ld_profile.total.vertex_upload_bytes /
                (1024.0 * 1024.0),
            ld_profile_ticks_ms(
                g_ld_profile.total.vertex_fetch_pack_qpc),
            (unsigned long long)
                g_ld_profile.total.flush_reason[LD_FLUSH_VERTEX_RING],
            ld_profile_ticks_ms(
                g_ld_profile.total
                    .flush_reason_qpc[LD_FLUSH_VERTEX_RING]),
            ld_profile_ticks_ms(
                g_ld_profile.total
                    .fence_reason_qpc[LD_FLUSH_VERTEX_RING]),
            (unsigned long long)g_ld_profile.measured_frames,
            g_ld_profile.measured_frames
                ? g_ld_profile.total_frame_ms /
                      (double)g_ld_profile.measured_frames
                : 0.0,
            (unsigned long long)g_ld_profile.compile_free_frames,
            g_ld_profile.compile_free_frames
                ? g_ld_profile.compile_free_frame_ms /
                      (double)g_ld_profile.compile_free_frames
                : 0.0,
            (unsigned long long)g_ld_profile.total.input_vertices,
            (unsigned long long)g_ld_profile.total.expanded_vertices,
            (double)g_ld_profile.total.vertex_upload_bytes /
                (1024.0 * 1024.0),
            g.n_textures,
            (unsigned long long)g_ld_texture_cache_evictions,
            (double)g_ld_profile.total.texture_upload_bytes /
                (1024.0 * 1024.0),
            (unsigned long long)
                g_ld_profile.total.texture_decode_calls,
            ld_profile_ticks_ms(
                g_ld_profile.total.texture_decode_qpc),
            (double)g_ld_profile.total_upload_high / (1024.0 * 1024.0),
            (double)g_ld_profile.total_vb_high / (1024.0 * 1024.0),
            g_ld_profile.total_retired_high);
    fprintf(stderr,
            "[shader-cache-summary] "
            "vs{count=%u capacity=%u lookups=%llu hits=%llu "
            "misses=%llu inserts=%llu full_rejects=%llu "
            "compile_calls=%llu lookup_ms=%.3f compile_ms=%.3f "
            "post2048_distinct=%llu post2048_repeats=%llu "
            "source_bytes=%llu blob_bytes=%llu} "
            "ps{count=%u capacity=%u lookups=%llu hits=%llu "
            "misses=%llu inserts=%llu full_rejects=%llu "
            "compile_calls=%llu lookup_ms=%.3f compile_ms=%.3f "
            "post2048_distinct=%llu post2048_repeats=%llu "
            "source_bytes=%llu blob_bytes=%llu}\n",
            g.vs_blobs.count, MAX_SHADER_BLOBS,
            (unsigned long long)g_ld_profile.total.vs_blob_lookups,
            (unsigned long long)g_ld_profile.total.vs_blob_hits,
            (unsigned long long)g_ld_profile.total.vs_blob_misses,
            (unsigned long long)g_ld_profile.total.vs_blob_inserts,
            (unsigned long long)g_ld_profile.total.vs_blob_full_rejects,
            (unsigned long long)g_ld_profile.total.vs_compile_calls,
            ld_profile_ticks_ms(g_ld_profile.total.vs_blob_lookup_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.vs_compile_qpc),
            (unsigned long long)
                g_ld_profile.total.vs_post_boundary_distinct,
            (unsigned long long)
                g_ld_profile.total.vs_post_boundary_repeats,
            (unsigned long long)g.vs_blobs.retained_source_bytes,
            (unsigned long long)g.vs_blobs.retained_blob_bytes,
            g.ps_blobs.count, MAX_SHADER_BLOBS,
            (unsigned long long)g_ld_profile.total.ps_blob_lookups,
            (unsigned long long)g_ld_profile.total.ps_blob_hits,
            (unsigned long long)g_ld_profile.total.ps_blob_misses,
            (unsigned long long)g_ld_profile.total.ps_blob_inserts,
            (unsigned long long)g_ld_profile.total.ps_blob_full_rejects,
            (unsigned long long)g_ld_profile.total.ps_compile_calls,
            ld_profile_ticks_ms(g_ld_profile.total.ps_blob_lookup_qpc),
            ld_profile_ticks_ms(g_ld_profile.total.ps_compile_qpc),
            (unsigned long long)
                g_ld_profile.total.ps_post_boundary_distinct,
            (unsigned long long)
                g_ld_profile.total.ps_post_boundary_repeats,
            (unsigned long long)g.ps_blobs.retained_source_bytes,
            (unsigned long long)g.ps_blobs.retained_blob_bytes);
    fprintf(
        stderr,
        "[fp-constant-summary] mode=%s "
        "variants{exact_source=%u constant_specialized=%u canonical=%u "
        "collapsed_constants=%u collapsed_alpha=%u "
        "tracking_overflow=%llu} "
        "cb{allocations=%llu upload_bytes=%llu upload_ms=%.3f "
        "ring_capacity=%u capacity_failures=%llu "
        "flushes=%llu flush_ms=%.3f wait_ms=%.3f}\n",
        ld_fp_constant_mode_name(),
        g_ld_profile.n_ps_exact_source_hashes,
        g_ld_profile.n_ps_constant_specialized_hashes,
        g_ld_profile.n_ps_canonical_hashes,
        g_ld_profile.n_ps_constant_specialized_hashes >=
                g_ld_profile.n_ps_canonical_hashes
            ? g_ld_profile.n_ps_constant_specialized_hashes -
                  g_ld_profile.n_ps_canonical_hashes
            : 0,
        g_ld_profile.n_ps_exact_source_hashes >=
                g_ld_profile.n_ps_constant_specialized_hashes
            ? g_ld_profile.n_ps_exact_source_hashes -
                  g_ld_profile.n_ps_constant_specialized_hashes
            : 0,
        (unsigned long long)
            g_ld_profile.ps_variant_tracking_overflow,
        (unsigned long long)
            g_ld_profile.total.ps_constant_allocations,
        (unsigned long long)
            g_ld_profile.total.ps_constant_upload_bytes,
        ld_profile_ticks_ms(
            g_ld_profile.total.ps_constant_upload_qpc),
        PS_CB_RING_BYTES,
        (unsigned long long)
            g_ld_profile.total.ps_constant_capacity_failures,
        (unsigned long long)g_ld_profile.total.flush_reason[
            LD_FLUSH_PIXEL_CONSTANT_RING],
        ld_profile_ticks_ms(g_ld_profile.total.flush_reason_qpc[
            LD_FLUSH_PIXEL_CONSTANT_RING]),
        ld_profile_ticks_ms(g_ld_profile.total.fence_reason_qpc[
            LD_FLUSH_PIXEL_CONSTANT_RING]));
    fflush(stderr);
#endif
    if (g_ld_shader_disk_ready > 0) {
        fprintf(stderr,
                "[shader-disk-cache-summary] hits{vs=%llu ps=%llu} "
                "misses{vs=%llu ps=%llu} writes{vs=%llu ps=%llu} "
                "rejects=%llu\n",
                (unsigned long long)g_ld_shader_disk_hits[0],
                (unsigned long long)g_ld_shader_disk_hits[1],
                (unsigned long long)g_ld_shader_disk_misses[0],
                (unsigned long long)g_ld_shader_disk_misses[1],
                (unsigned long long)g_ld_shader_disk_writes[0],
                (unsigned long long)g_ld_shader_disk_writes[1],
                (unsigned long long)g_ld_shader_disk_rejects);
    }
    ld_pso_async_shutdown();   /* fix 62: workers stop before the device goes */
    for (u32 i = 0; i < g.n_psos; i++) if (g.psos[i].pso) g.psos[i].pso->lpVtbl->Release(g.psos[i].pso);
    shader_blob_cache_release(&g.vs_blobs);
    shader_blob_cache_release(&g.ps_blobs);
    for (u32 i = 0; i < g.n_textures; i++) if (g.textures[i].tex) g.textures[i].tex->lpVtbl->Release(g.textures[i].tex);
    if (g_tp_res) {   /* texture pack replacements (NOTES fix 60) */
        for (int i = 0; i < texpack_count(); i++)
            if (g_tp_res[i]) { g_tp_res[i]->lpVtbl->Release(g_tp_res[i]); g_tp_res[i] = NULL;
                               texpack_set_state(i, TEXPACK_IDLE); }
        g_tp_bytes = 0;
    }
    for (u32 i = 0; i < g.n_vtex; i++) if (g.vtex[i].tex) g.vtex[i].tex->lpVtbl->Release(g.vtex[i].tex);
    for (u32 i = 0; i < g.n_surfaces; i++) if (g.surfaces[i].tex) g.surfaces[i].tex->lpVtbl->Release(g.surfaces[i].tex);
    for (u32 i = 0; i < g.n_zdepths; i++) {
        if (g.zdepths[i].tex)
            g.zdepths[i].tex->lpVtbl->Release(g.zdepths[i].tex);
        if (g.zdepths[i].snapshot)
            g.zdepths[i].snapshot->lpVtbl->Release(
                g.zdepths[i].snapshot);
        if (g.zdepths[i].argb)
            g.zdepths[i].argb->lpVtbl->Release(g.zdepths[i].argb);
    }
    if (g.movie_upload) g.movie_upload->lpVtbl->Release(g.movie_upload);
    if (g.movie_overlay_readback) g.movie_overlay_readback->lpVtbl->Release(g.movie_overlay_readback);
    if (g.movie_overlay_rgba) free(g.movie_overlay_rgba);
    if (g.movie_overlay_mask) free(g.movie_overlay_mask);
    if (g.white_tex) g.white_tex->lpVtbl->Release(g.white_tex);
    if (g.depth) g.depth->lpVtbl->Release(g.depth);
    if (g.ps_cb) g.ps_cb->lpVtbl->Release(g.ps_cb);
    if (g.depth_snapshot_pso)
        g.depth_snapshot_pso->lpVtbl->Release(g.depth_snapshot_pso);
    if (g.depth_argb_pso)
        g.depth_argb_pso->lpVtbl->Release(g.depth_argb_pso);
    for (u32 i = 0; i < 4; i++)
        if (g.downsample_pso[i]) g.downsample_pso[i]->lpVtbl->Release(g.downsample_pso[i]);
    if (g.downsample_rootsig)
        g.downsample_rootsig->lpVtbl->Release(g.downsample_rootsig);
    if (g.depth_snapshot_rootsig)
        g.depth_snapshot_rootsig->lpVtbl->Release(
            g.depth_snapshot_rootsig);
    if (g.rootsig_x) g.rootsig_x->lpVtbl->Release(g.rootsig_x);
    if (g.swap) g.swap->lpVtbl->Release(g.swap);
    if (g_ld_info_queue) {
        g_ld_info_queue->lpVtbl->Release(g_ld_info_queue);
        g_ld_info_queue = NULL;
    }
#if defined(YZ_PERF_PROFILE)
    if (g_ld_profile.adapter) {
        g_ld_profile.adapter->lpVtbl->Release(g_ld_profile.adapter);
        g_ld_profile.adapter = NULL;
    }
#endif
    if (g.dev) g.dev->lpVtbl->Release(g.dev);
    memset(&g, 0, sizeof(g));
    vpm.valid = 0;   /* fix 115: vp[] went with g */
    if (dc.verts) { free(dc.verts); dc.verts = NULL; dc.cap_verts = 0; }
    if (dc.refs) { free(dc.refs); dc.refs = NULL; dc.cap_refs = 0; }
    if (dc.compact_verts) {
        free(dc.compact_verts);
        dc.compact_verts = NULL;
        dc.compact_capacity = 0;
    }
    if (dc.cuts) { free(dc.cuts); dc.cuts = NULL; dc.cap_cuts = 0; }
}

#endif /* _WIN32 */
