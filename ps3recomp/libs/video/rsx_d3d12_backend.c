#include "rsx_fence_status.h"
#include "des_verbose_log.h"   /* DES_VLOGP: draw_arrays trace, opt-in */
/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU state to D3D12 rendering commands.
 *
 * Phase 1 implementation:
 *   - Win32 window + D3D12 device + swap chain
 *   - Clear render target to RSX clear color
 *   - Present with vsync
 *   - Basic vertex-colored triangle rendering
 *
 * This file is C with COM calls (D3D12 is a COM API).
 * We use the C interface (__uuidof not available in C, so we
 * define GUIDs manually).
 */

#ifdef _WIN32

#include <time.h>
#include <stdarg.h>
#include "ps3emu/log_first.h"
#include "rsx_d3d12_backend.h"
#include "rsx_prep_reuse.h"
#include "rsx_render_pipe.h"
#include "rsx_res_scale.h"
#include "rsx_zpass_ring.h"   /* ZPASS occlusion bookkeeping (DES_OCCLUSION) */
#include "rsx_retire_queue.h"   /* Round 44: fence-tracked deferred COM release */
#include "rsx_vc_slab.h"      /* VCACHE slab decisions (Round 26) */
#include "rsx_post.h"
#include "des_live_visuals.h"   /* Round 75: the L3+Select Display page (cellPad.c owns the state) */
#include "rsx_samp_table.h"   /* Round 29B: batched 16-sampler tables (slot bookkeeping) */
#include "rsx_vtx_stride.h"    /* Round 30: compact VP vertex strides */
#include "rsx_vc_hash.h"
#include "rsx_vc_policy.h"   /* Round 38: VCACHE_ADMIT2 sighting ring, VC_SKIPHASH epoch */
#include "rsx_vc_tag.h"      /* Round 52: 32-byte hot tags for the VCACHE table (L3-resident probe) */
#include "rsx_vf_cache.h"    /* Round 52: vertex-fetch context (VFActiveAttr) and its generation-keyed fast path */
#include "rsx_vp_const_range.h"   /* Round 39: VP constant slots a program reads (VP_CONST_RUNS) */
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#define RSX_PF_T0(p) _mm_prefetch((const char*)(p), _MM_HINT_T0)   /* Round 39: lookahead prefetch */
#else
#define RSX_PF_T0(p) ((void)0)
#endif
#include "rsx_raw_strip.h"   /* Round 32: raw-byte strip key, span contiguity */      /* Round 30: VCACHE byte hash */        /* DES_AA / DES_SHARPEN / DES_GAMMA / DES_COLOR: shaders, parsers, plan */
#include "rsx_sampler_policy.h"
#include "rsx_dds.h"
#include "rsx_texpack.h"
#include "rsx_present_policy.h"
#include "rsx_primitives.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "vp_index.h"
#include "rsx_strip_restart.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* We need these GUIDs — define them here to avoid uuid.lib dependency.
 * initguid.h only turns DEFINE_GUID into a definition for headers included
 * after it, so it has to come first. */
#include <initguid.h>

/* D3D12 headers */
#include <d3d12.h>
#include <d3d12sdklayers.h>   /* ID3D12Debug / ID3D12InfoQueue */
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include "rsx_hud.h"
#include "rsx_perf_policy.h"   /* Round 76: rsx_perf_detail_wanted, the per-draw timer policy */
#include "rsx_menu.h"
#include "rsx_ovl_image.h"   /* ps3_overlay_image picture (UWP: boss rush timer) */

/* Link libraries */
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

#define FRAME_COUNT         3   /* triple buffering: 3 banks / frames in flight (Round 26) */
#define NBANK               FRAME_COUNT   /* frame banks, job slots, parity fences */
_Static_assert(ZP_BANKS == FRAME_COUNT, "zpass query slices must match the frame banks");
#define MAX_VERTICES   1048576  /* per-frame vertex buffer. The Tutorial's
                                 * foliage filled the old 393,216 ([VBFULL]
                                 * wanted 6 verts, room 0 -- grass/vines/tail
                                 * dropped at some camera angles). x2 parity at
                                 * 256 B/vert = 512 MB vp_vb (+36 MB legacy vb,
                                 * +5 MB strip arrays): Series S commit
                                 * ~1.2 GiB -> ~1.5 GiB, under the 2 GiB
                                 * budget. [VBPEAK] reports the high-water. */
#define VP_MAX_INDICES  (1u << 21)  /* per-frame index buffer of indexed VP draws, per bank */
/* Round 26: VP vertex buffer per bank = 96 MB (393216 verts at 256 B), not MAX_VERTICES.
 * p95 use was 4.22% of the old 256 MB bank. The per-frame caps (maxv) clamp any frame that
 * exceeds the bank; the [BUDGET] line reports it. */
#define VP_BANK_VERTS ((96u << 20) / 256u)
#define VP_BANK_BYTES ((u64)VP_BANK_VERTS * 256u)
#define MAX_DRAWS         8192  /* per-frame draw records (was 4096: a castle/town frame hit the cap every frame and dropped its tail; see [DRAWPEAK]). Cost 4096->8192: vp_cb +69.2 MB, vp_fpcb +69.2 MB, SRV heap +65536 descriptors. Per-draw record. Raised from 2048: the
                                 * [SHADCLR] batch in ea10bca reported draws=2048
                                 * (cap hit, records dropped). Cost at 4096: vp_cb
                                 * +34.6 MB, vp_fpcb +9.4 MB, SRV heap and srv_cache
                                 * ~+1 MB each. 16384 asked for a 264 MB upload. */
/* Per-draw VP constant-buffer slot: vp_c[512] + posscale + posoffset
 * (514 vec4 = 8224 B) rounded up to D3D12's 256-byte CBV alignment.
 * Constants are snapshotted at RECORD time -- wave's passes each set their
 * own texScale/offset uniforms, so one per-frame snapshot ran every pass
 * with the LAST pass's constants. */
#define VP_CB_STRIDE      8448
/* b1 per-draw FP slot: fp_constants[N] + fp_alpha, N = the program's inline
 * constant count (min 1). Walk cap raised from 4096 B (128 consts) to 16384 B
 * (512 consts): Demon's Souls tunnel/camera-fade character shaders
 * (fp=0x014A5881, fp=0x01474C01) exceeded 4096 B, failed decompile, and fell
 * back to vpso (wrong VS -> giant unskinned black silhouette). Worst-case b1
 * size is (512+1) float4 = 8208 B, rounded up to 256-byte CBV alignment. */
#define D3D12_FP_MAX_BYTES  16384u
#define D3D12_FP_MAX_CONSTS 512u
#define VP_FPCB_STRIDE      8448
/* DES_VCACHE arena (Task 1): persistent UPLOAD buffers holding cached converted
 * runs. A cache hit draws straight from here (no copy). Caps are in VP verts
 * (256 B) and indices. The arena is cut into VC_SLABS slabs with fence ageing (Round 26):
 * see vc_arena_reserve(). */
static ID3D12Resource* vc_vb_arena;
static ID3D12Resource* vc_ib_arena;
static void* vc_vb_arena_mapped;
static void* vc_ib_arena_mapped;
#define VC_SLABS 32u   /* Round 27: 32 slabs (8 MiB VB + 512 KiB IB each at the 256 MiB default) */
static u32 vc_vb_cap, vc_ib_cap;               /* whole arena, in VP verts and indices */
static u32 vc_slab_vb_cap, vc_slab_ib_cap;     /* per slab: VP verts and indices */
static u32 s_vc_wraps;                         /* slab recycles (name kept for the [VCACHE] line) */
static volatile LONG64 s_vc_slab_waits;        /* recycles that had to wait on the GPU */
static int vc_slab_full_pending;               /* a reserve found no slab free this frame (Round 27) */
static u32 vc_slab_cur, vc_slab_vb_used, vc_slab_ib_used;
static u64 vc_slab_seq[VC_SLABS];              /* job seq that last used the slab; 0 = never */
static int vc_slab_advance(void);
static void vc_touch_slab(u32 vb_off);       /* stamps the slab of an arena offset */
static u32 s_arena_draw, s_arena_vb, s_arena_ib;   /* set by an upload on a hit */
#define VERTEX_STRIDE       36  /* bytes per host vertex: pos3 + col4 + uv2 */

/* Round 35: one texture-unit record type for D3D12DrawRecord::tex and s_d3d.cur_texs, so the per-draw capture is
 * one memcpy. Field order is the draw record's (both sides use this type). */
typedef struct D3D12TexUnit {
    u32 off;        /* resolved vm offset (guest upload source), 0 = none */
    u32 raw;        /* raw RSX offset (offscreen-RT matching) */
    u32 w, h, fmt;  /* dims + RSX base format */
    u32 dim;        /* SET_TEXTURE_FORMAT bits 7..4: texture dimension
                     * (2 = 2D); rsx_fp_shadow_desc_from_texture rejects
                     * anything else, so the shadow desc needs it. */
    u32 ctrl1;      /* NV4097 TEXTURE_CONTROL1: component remap crossbar */
    u32 mips;       /* SET_TEXTURE_FORMAT bits 16..31: mipmap level count.
                     * Cube faces sit one whole mip pyramid apart, so this
                     * is what sets the face stride. */
    int cube;       /* SET_TEXTURE_FORMAT bit 2: a cube texture. Sampled
                     * with a 3-component direction, not a 2D uv -- treating
                     * one as 2D is what makes an environment-mapped chrome
                     * surface come out with black patches and banding. */
    int set;
    u32 addr, filter, ctrl0, border;   /* TEXTURE_ADDRESS/FILTER/CONTROL0/BORDER_COLOR */
} D3D12TexUnit;

typedef struct {
    u32 vb_byte_offset; /* offset into vb_mapped where this draw's verts live */
    u32 vertex_count;
    u32 topology;       /* rsx_topology (NOT a D3D value; see topo_to_d3d) */
    int textured;       /* 1 = sample the bound font/atlas texture (dbgfont) */
    int is_vp;          /* 1 = real VP path: vb_byte_offset indexes vp_vb (float4) */
    u32 vtx_bkt;        /* Round 30: rsx_vtx_stride bucket of the VP vertices (2 = 256 B; arena draws are always 2) */
    /* VP path per-draw shader/texture state, captured at draw_arrays time. */
    u32 fp_addr;        /* SET_SHADER_PROGRAM value (guest FP ucode location)   */
    u32 fp_ctrl;        /* SET_SHADER_CONTROL export bits at draw time (FP_CTRL_BITS) */
    u32 alpha_ctl;      /* alpha test: enable<<16 | (func&0xFF)<<8 | ref */
    u32 po_factor, po_bias; /* polygon offset float bits at draw time (0 = off:
                             * the enable is selected by topology when the
                             * record is filled, like rsx_draw_engine.c:4844) */
    u32 begin_epoch;    /* SET_BEGIN_END generation, for batch concatenation */
    u32 cull;           /* packed face culling: bit0 enable, bit1 cull FRONT
                         * (else BACK), bit2 front face is CCW. RSX culls back
                         * faces on most solid geometry; rendering everything
                         * double-sided lets a shell's interior faces show
                         * through and shade unlit (black). */
    u64 zs_key;         /* packed guest depth/stencil state (rsx_zs_key), PSO key */
    u32 stencil_ref;    /* guest stencil reference at draw time (dynamic state) */
    u32 cmask;          /* D3D write mask from SET_COLOR_MASK at draw time
                         * (wave's sim passes write single lanes of the height
                         * maps; ignoring the mask stomped persistent state) */
    /* Per-unit textures (t0-t3): decompiled FPs sample up to 4 units
     * (demosaic's interpolation passes read 3). Captured at draw time. */
    D3D12TexUnit tex[16];
    int tex_rt[16];     /* pre-pass: OffRT index sampled by unit, -1 = none */
    int tex_slot;       /* legacy single-slot path (atlas); -1 = none */
    int vs_idx;         /* VPVSEntry slot for this draw's vertex program (-1 = primary) */
    int blend;          /* guest blend enable at draw time */
    u32 blend_key;      /* packed guest blend state (factors+equation), PSO key */
    /* Render-to-texture: which colour surface this op targets. 0 = a display
     * buffer (the swap-chain backbuffer); else the resolved vm offset of an
     * offscreen surface (demosaic chains its effect passes through local-
     * memory buffers and composites from them). */
    u32 rt_off;
    /* Guest row pitch of that target (surface_color_pitch, primary sel) --
     * captured at record time for the float-RT readback store, which must
     * land rows exactly where the PPU reads them. */
    u32 rt_pitch;
    /* Which per-draw constant slot this record's constants were written to.
     * vp_record_cb writes them keyed by the RECORD index, so any pass that
     * reorders or compacts s_d3d.draws (DRAW_KEEP_TEX, DRAW_LAST_TEX,
     * DRAW_LIMIT) would otherwise make every surviving draw read some other
     * object's MVP -- silently transforming it somewhere else entirely. */
    u32 cb_slot;
    u32 fpcb_slot;      /* DES_CB_DEDUP: FP constant slot (may alias an earlier record) */
    u32 from_vc_arena;  /* DES_VCACHE hit: vb_byte_offset/ib_first index the arena */
    u32 rt_mrt[3];      /* colour targets B,C,D (MRT1/2/3), 0 = none. Deferred
                         * shading G-buffers write 3-4 targets in one pass. */
    u32 rt_w, rt_h;     /* surface clip dims at record time (offscreen RT size) */
    u32 rt_fmt;         /* RSX surface colour format (SET_SURFACE_FORMAT [4:0]) */
    u32 zeta_off;       /* depth surface (SET_SURFACE_ZETA_OFFSET) when the surface has one */
    int no_color;       /* colour target NONE with a depth surface: a depth-only pass */
    int tex_ds[16];     /* pre-pass: OffDS read through unit u (its colour copy is tex_rt), -1 = none */
    /* Task 3: bit u mirrors the per-unit test named in the field. Set in the
     * prepass (see "unit masks" there), read by the execute loops. */
    u16 tex_set_mask;   /* dr->tex[u].set */
    u16 tex_ds_mask;    /* tex_ds[u] >= 0 */
    u16 tex_depth_mask; /* tex[u].set && (fmt & 0x9F) == 0x90 */
    u16 tex_rt_mask;    /* tex_rt[u] >= 0 */
    /* Guest viewport rect at draw time (target pixels). Sub-viewport layouts
     * (wave's debug tiles) position quads with this, not with constants --
     * forcing full-target viewports drew every tile window-sized. */
    u32 vp_x, vp_y, vp_w, vp_h;
    /* Ordered clear op (offscreen surfaces only; display clears stay the
     * frame-start backbuffer clear). is_clear records also set is_vp so the
     * legacy replay pass skips them. */
    int   is_clear;
    float cc[4];
    u32   clear_mask;   /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 colour */
    float clear_z;
    u8    clear_s;
    /* Indexed VP draw (upload_tris_vp_ix): ib_first/index_count are u32
     * indices into vp_ib, relative to the vertex at vb_byte_offset. */
    int   indexed;
    u32   ib_first, index_count;
    /* Source stream of this record (0/0/0 when not a strip/fan): feeds
     * strip_split_check's contiguous-strip parity-loss detection. */
    u32   src_prim, src_first, src_count;
    /* ZPASS (DES_OCCLUSION): global draw index + 1 when this draw is counted; 0 = not counted. */
    u32 occ_tag;
    /* 1 when this record is a quad (HUD / UI) draw: its 2D sampler may need CLAMP (rsx_sampler_quad2d_clamp). */
    u32 quad2d;
} D3D12DrawRecord;

/* ---------------------------------------------------------------------------
 * Frame banks (render-thread split, Round 5).
 *
 * The producer (FIFO / frame_clock thread) records frame K into bank K&1; the
 * render job for frame K runs from the same bank on the render thread while the
 * producer records frame K+1 into the other bank. Per-frame recording state
 * therefore lives in a bank, never in s_d3d:
 *   draws[], draw_count, vb_offset, vp_vb_offset, vp_ib_offset, vp_parity
 *   (the VP upload half this bank records into = bank index), present flag.
 *
 * BK names "this thread's bank": the render job's bank while a job runs on this
 * thread (s_cons_bk), otherwise the producer's bank (s_prod_bk). CUR_RST is the
 * same idea for current_rsx_state: the job's snapshot on the render side.
 * ------------------------------------------------------------------------- */
typedef struct FrameBank {
    u32 draw_count;
    u32 vb_offset, vp_vb_offset, vp_ib_offset;
    int vp_parity;              /* == bank index */
    int present_this_frame;     /* set by the presenting path before the hand-off */
    unsigned bnd_flip, pres_flip; /* flip ids for the FLIPDBG log, set at hand-off */
    /* ZPASS: reports recorded into this bank (producer), and its sample scale (a16 = s*s*16). */
    u32 occ_nrep, occ_a16;
    zp_report occ_rep[ZP_REP];
    D3D12DrawRecord draws[MAX_DRAWS];
} FrameBank;
static FrameBank s_banks[NBANK];
static FrameBank* s_prod_bk = &s_banks[0];
static _Thread_local FrameBank* s_cons_bk = NULL;
static _Thread_local const rsx_state* s_cons_rst = NULL;
static _Thread_local int s_cons_active = 0;
static inline FrameBank* bk_cur(void) { return s_cons_active ? s_cons_bk : s_prod_bk; }
static const rsx_state* s_cur_rst_live = NULL;   /* producer's live current_rsx_state */
static inline const rsx_state** rst_slot(void)
{
    return s_cons_active ? &s_cons_rst : &s_cur_rst_live;
}
#define BK        (bk_cur())

/* ---- ZPASS producer side (DES_OCCLUSION, fallback LD_OCCLUSION; see rsx_zpass_ring.h) ----
 * Runs on the thread that feeds the engine: it counts the 0x17CC/0x17C8/0x1800 methods and queues
 * reports in the bank being recorded. It makes no D3D12 calls. zp_stamp() gives each recorded
 * draw its global index (tag = index + 1), so the render thread can match counts to draws. */
extern int g_gcm_zpass_by_host;
extern void (*g_rsx_engine_method_observer)(u32 method, u32 arg);
void gcm_report_store_value(int main_mem, u32 off, u32 value);
static int s_zp_armed = 0;                       /* DES_OCCLUSION on for this launch */
static struct { int enabled, main_mem; u32 next, clear; } s_zp_prod;
static u32 s_quad2d_pending;                     /* set by a quad upload, consumed by the record it makes */

static void zp_method(u32 method, u32 arg)
{
    const u32 m = method & 0x1FFCu;
    if (m != 0x17CCu && m != 0x17C8u && m != 0x1800u && m != 0x01A8u) return;
    if (m == 0x01A8u) { s_zp_prod.main_mem = arg == 0xFEED0001u || arg == 0xBAD68000u; return; }
    if (m == 0x17CCu) { s_zp_prod.enabled = arg != 0; return; }
    if (m == 0x17C8u) { if (arg == 1u) s_zp_prod.clear = s_zp_prod.next; return; }
    if ((arg >> 24) == 1u) {
        FrameBank* fb = s_prod_bk;
        if (fb->occ_nrep >= ZP_REP) return;          /* bank full: the report is dropped */
        zp_report* r = &fb->occ_rep[fb->occ_nrep++];
        r->off = arg & 0xFFFFFFu;
        r->from = s_zp_prod.clear;
        r->to = s_zp_prod.next;
        r->main_mem = s_zp_prod.main_mem;
    }
}

/* Index for the draw being recorded: 0 when it is not counted (not enabled, or the ring would wrap
 * past the oldest index a report may still need). */
static u32 zp_stamp(void)
{
    if (!s_zp_armed || !s_zp_prod.enabled) return 0;
    if (s_zp_prod.next - s_zp_prod.clear >= ZP_RING - 1u) return 0;
    return ++s_zp_prod.next;                         /* index = old next, tag = index + 1 */
}
#define CUR_RST   (*rst_slot())

/* ---- Render job (Round 5 render-thread split) ----------------------------
 * Job k (k = 1,2,...) renders bank (k-1)&1. The producer fills job slot (k-1)&1
 * only after job k-1 is complete (rt_wait_slot), so a slot is never rewritten
 * while the consumer reads it. The consumer never reads live s_d3d state for
 * the draw: it gets a full copy of current_rsx_state and a texture snapshot. */
typedef struct TexSnap { int bound; u32 src_offset, w, h; u32 gen; } TexSnap;
typedef struct RenderJob {
    rsx_state rst; int has_rst;     /* snapshot of current_rsx_state (full copy) */
    TexSnap   tex;                  /* texture bind snapshot                    */
    int present, mark_flip;         /* in: producer                             */
    unsigned fc;                    /* in: guest flip count at submit (not live at mark time) */
    int presented, device_lost;     /* out: consumer, read by producer after done */
} RenderJob;
static RenderJob   s_jobs[NBANK];
static RenderPipe  s_rp;
static uint64_t    s_rt_seq = 0;      /* last submitted job                     */
static uint64_t    s_rt_applied = 0;  /* last job whose flow-back was applied   */
static u32         s_rt_dropped = 0;  /* jobs that lost the device (frame dropped) */
static int         s_rt_legacy_guard = 0; /* legacy vb drained this frame      */
static unsigned    s_last_submitted_flip = 0; /* producer: flip of the last mark!=0 submit (in flight or done) */
static _Thread_local TexSnap s_cons_tex;
/* An indexed run (upload_tris_vp_ix) may take the next batch; cleared with the records. */
static int s_ix_run_valid;

/* Offscreen render target (render-to-texture). Persistent across frames --
 * pass N's output is sampled by pass N+1 and possibly by later frames. */
typedef struct {
    ID3D12Resource*       res;
    ID3D12Resource*       up;          /* init-upload staging (kept alive) */
    u32                   off;         /* raw RSX offset */
    u32                   w, h;        /* HOST texture dims (== guest unless scaled) */
    u32                   guest_w, guest_h; /* guest surface dims: the lookup key */
    int                   scaled;      /* host = guest * DES_RES_SCALE (rsx_res_scale.h) */
    u32                   dxgi;        /* DXGI_FORMAT of the resource */
    D3D12_RESOURCE_STATES st;          /* tracked resource state */
    int                   used;        /* referenced this frame */
    int                   dirty;       /* drawn-to/cleared since its last
                                        * guest store (float-RT readback,
                                        * NOTES fixes 20/21) */
    u32                   gpitch;      /* guest row pitch, captured from the
                                        * surface pitch register at record */
} OffRT;
#define MAX_OFF_RTS  16  /* demosaic double-buffers its 6-surface pass chain */
/* Host-size rules (defined with the rest of the internal-resolution code below). */
float d3d12_res_scale(void);
int   d3d12_scale_target(u32 w, u32 h, int float_readback, u32* out_w, u32* out_h);
/* Float-RT CPU readback budget in texels (RSX_ENGINE_FLOAT_WRITEBACK, default 4096, 0 = off). */
static int float_rb_max_texels(void)
{
    static int max_texels = -1;
    if (max_texels < 0) {
        const char* e = getenv("RSX_ENGINE_FLOAT_WRITEBACK");
        max_texels = e ? atoi(e) : 4096;
    }
    return max_texels;
}
/* A float32 target small enough to be read back to guest memory (float_rb_record_copies). Such a
 * target is never scaled: the readback copies its texels to guest pitch 1:1. */
static int float_rb_eligible(u32 dxgi, u32 w, u32 h)
{
    const int max_texels = float_rb_max_texels();
    if (max_texels <= 0) return 0;
    const int f32 = (dxgi == DXGI_FORMAT_R32_FLOAT) || (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT);
    return f32 && (u64)w * h <= (u64)max_texels;
}

/* Depth surface, one per guest zeta offset. The pass chain keeps several
 * (God of War HD: the scene's 2x-AA depth at 0x17F0000 and the resolved depth
 * at 0x2240000) and reads one back as a texture, so they cannot share the one
 * depth buffer that is reset whenever a pass changes targets. */
typedef struct {
    ID3D12Resource*       res;         /* R24G8_TYPELESS: a D24S8 DSV and two SRVs */
    u32                   off;
    u32                   w, h;        /* HOST dims (== guest unless scaled) */
    u32                   guest_w, guest_h; /* guest dims: the lookup / grow key */
    int                   scaled;
    D3D12_RESOURCE_STATES st;
    int                   cleared;     /* initialised to 1.0/0 on first use */
    u32                   gen;         /* bumped by every draw or clear that writes it */
    u32                   conv_gen;    /* gen its colour copy was made from */
    u64                   last_frame;  /* frame_count of the last pass that bound it */
} OffDS;
#define MAX_OFF_DS   6
#define DS_SRV_BASE  21  /* SRV heap slots 21..32 hold depth + stencil SRVs (2 per OffDS) */
#define RT_SRV_BASE  5   /* SRV heap slots 5..20 hold offscreen-RT SRVs */
/* Per-draw SRV windows: each VP draw gets 4 consecutive descriptors (t0-t3)
 * so multi-unit fragment programs see all their textures (demosaic's
 * interpolation passes sample 3 units). */
#define DRAW_SRV_BASE 40
/* Spare 16-slot windows past the per-draw ones: a TEX_DEPTH blank in the execute
 * pass moves its draw onto a private copy of its table first (SRV dedup shares
 * windows between draws, so a blank must never reach a shared window). One spare
 * per draw at most, so MAX_DRAWS spares can never run out in a frame. */
#define SRV_SPARE_WINS MAX_DRAWS
/* Two disjoint banks of windows, one per render job parity (s_frame_bank in {0,1}). Bank b is
 * GPU-fenced by s_parity_fence[b] before job b is recorded, so a frame never rewrites a window the
 * GPU still reads for the previous frame (the other bank). See srv_win_base(). */
#define SRV_BANK_WINS (MAX_DRAWS + SRV_SPARE_WINS)
#define SRV_HEAP_SIZE (DRAW_SRV_BASE + NBANK * SRV_BANK_WINS * 16)
/* Round 29B: unique guest sampler states (the CPU descriptor array) and the sampler heap (128 x 16 entries). */
#define RSX_SAMP_DESC_MAX 256
/* Window currently bound in root table 1 (~0u = unknown: rebound next draw).
 * Reset wherever the heap or a root table is set outside the per-draw bind. */
static u32 s_srv_bound_win = ~0u;
static void srv_cache_reset(void);   /* defined with srv_write_ex; called by heap creation */

/* Per-frame VP texture slot: a guest texture uploaded for this frame's VP
 * draws (re-uploaded every frame -- gcm/cube's plasma animates in guest
 * memory). Each draw that samples it writes its own SRV into its window at
 * DRAW_SRV_BASE. */
typedef struct {
    ID3D12Resource* res;
    ID3D12Resource* up;
    u32 off, w, h, fmt; /* current contents (resource reused when dims match) */
    u32 csum;           /* sparse checksum of the source bytes last uploaded */
    int cube;           /* resource is a 6-face cube, sampled as TextureCube */
    u32 key;            /* the ORIGINAL bound offset -- the cache lookup key.
                         * off is the RESOLVED source after TEX_OFF_BIAS/TEX_REMAP
                         * shift it, so keying on off never matches the raw offset
                         * a later draw arrives with, and every draw re-uploads. */
    int used;           /* referenced this frame */
    u32 last_frame;     /* frame_count when last referenced: the slot least
                         * recently used is the one given to a new texture */
    /* HD texture pack (DES_TEXPACK). rw/rh/rfmt: the RESOURCE's size and format, which
     * differ from w/h/fmt (the guest key) when a replacement is resident. tpfmt/tpmap: the SRV
     * format and mapping a replacement needs (tpfmt 0 = guest texture, use the guest path).
     * tpbytes: VRAM charged to the pack budget for this slot. */
    u32 rw, rh;
    DXGI_FORMAT rfmt;
    DXGI_FORMAT tpfmt;
    int tpmap;
    u64 tpbytes;
} VPTexSlot;
/* Distinct textures uploadable per frame. Four was enough for a UI/atlas-style
 * frame but not for a scene: this title binds ~20 distinct textures per frame,
 * so every draw past the fourth got slot -1 from vp_upload_tex_slot ("out of
 * slots") and drew UNTEXTURED. That reads as a correctly-lit but solid black
 * object, which is indistinguishable from a missing texture upload. */
#define VP_TEX_SLOTS 320   /* was 192. At 192 a full frame returned no slot and the draw bound a NULL SRV, silently; check [HUDDIAG] tex_full */
/* Guest texture uploads are staged in one persistently mapped upload buffer,
 * a part per frame in flight, reset when that frame's command allocator is
 * (the GPU has finished its copies by then). A committed upload buffer per
 * texture cost about two thirds of a texture burst in God of War HD: 50 new
 * textures in one report interval spent 41 ms creating their upload buffers.
 * A texture that does not fit in what is left of the part uses its own buffer,
 * as before. */
#define TEX_RING_PART (32u << 20)

/* Decompiled-VS cache: one entry per distinct vertex-program ucode seen at
 * draw time (hashed). Apps switch VPs between draws (gcm/cube: its MVP cube VP
 * vs dbgfont-gcm's text VP); compiling only the first left later draws
 * transformed by the wrong program (text offscreen). */
typedef struct {
    u32 hash;               /* FNV-1a of the ucode */
    ID3DBlob* vs;
    int uses_c03;
    int const_n;            /* Round 39 VP_CONST_RUNS: constant slots the VS reads (0 = unknown, copy all) */
    u64 vs_dxbc_key;        /* Round 42: sc_key_of("vs_5_0", hlsl): names this VS in a PSO recipe */
} VPVSEntry;
#define VP_VS_CACHE 256   /* was 128: an eviction memmoves every index, see [HUDDIAG] vs_evict */ /* wave uses 5+ distinct VPs; at 4 the cache
                         * thrashed every frame and eviction shifted slots
                         * under recorded vs_idx values -- the display mesh
                         * drew with the WRONG vertex program (sub-rect +
                         * edge slivers instead of fullscreen). A fight in
                         * SoulCalibur II HD uses more than 16. */

/* Compiled guest-FP pipeline cache: decompiled VS (by cache slot) + decompiled
 * PS (fragment ucode at fp_addr). */
typedef struct {
    u32 fp_addr;
    int vs_idx;             /* VPVSEntry slot this PSO's VS came from */
    u32 vs_hash;            /* validates the slot hasn't been evicted */
    u32 gen;
    u32 last;               /* LRU stamp: s_d3d.frame_count at insert/last hit */
    u32 blend;              /* packed guest blend key (enable+factors+eq, PSO key) */
    int nrt;                /* bound colour target count (PSO key)       */
    u32 rtfmt;              /* DXGI format of the colour targets (PSO key) */
    u32 ctrl;               /* SHADER_CONTROL export bits (PSO key)       */
    u32 ucode_hash;         /* FNV-1a of the FP ucode: apps re-patch inline
                             * constants per frame (wave's stamp position/
                             * amplitude) -- address-only keying served the
                             * stale compile forever. */
    u32 cmask;              /* colour write mask (PSO key) */
    u32 cull;               /* packed face culling (PSO key) */
    u32 cube_mask;          /* which units are cube textures (PSO key): the HLSL
                             * declares those samplers as TextureCube, so a cube
                             * and a 2D variant of the same program are different
                             * pipelines and must not share a cache entry. */
    u32 gamma;              /* effective per-unit sRGB-decode mask (PSO key):
                             * gamma is baked into the HLSL, so two draws of the
                             * same program whose bound textures differ in
                             * TEXTURE_ADDRESS gamma flags are different
                             * pipelines (rsx_fp_texture_gamma_units filters the
                             * mask to the units the program actually fetches). */
    u32 alpha;              /* alpha-test enable+func, effective only when the
                             * patch actually rewrites the HLSL (PSO key): the
                             * compare is baked in, the ref is fp_alpha.x per
                             * draw (vp_record_cb). */
    u64 po;                 /* polygon offset factor<<32 | bias (float bits),
                             * 0 = offset off (PSO key): DepthBias and
                             * SlopeScaledDepthBias live in the rasterizer
                             * state, so a bias change is a new pipeline. */
    u8  shp[16];            /* packed shadow descriptors, one byte per unit:
                             * enabled<<6 | func<<2 | linear<<1 | unnorm (PSO
                             * key): func/linear bake into the HLSL, so a u7
                             * comparison change must not share the entry. */
    u64 zs;                 /* depth/stencil state, rsx_zs_key (PSO key) */
    u8  force;              /* FP_FORCE variant of this pipeline (PSO key):
                             * 0 = real colours, 1 = magenta output. Menus and
                             * world draws of the same program key apart, so
                             * forcing the world does not flood the UI. */
    u32 vbkt;               /* Round 30: VP vertex bucket = input layout width (PSO key) */
    ID3D12PipelineState* pso;
    u32 job;                /* DES_ASYNC_PSO: nonzero = PSO still compiling on the worker */
} VPFPEntry;
/* Guest-FP PSO cache. 16 entries thrashed badly: this title needs far more
 * distinct (fp, vs, blend, rt, cmask, ucode-hash) combinations than that in a
 * single frame, so the FIFO evicted entries that were needed again immediately
 * and ~17 shaders were recompiled EVERY frame -- about half the frame's CPU
 * time. Entries are small (a PSO pointer plus key fields). */
#define VP_FP_CACHE 1024 /* Demon's Souls gameplay log-6: pso 50-63s/20f with
                          * 1654-2160 MISS per 20 frames (~83 recompiles per
                          * frame) at 256 -- menus miss nothing, gameplay misses
                          * constantly: capacity plus FIFO (a working set just
                          * over the cap recompiles everything every pass).
                          * LRU eviction + 4x the entries. */

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    /* Window */
    HWND hwnd;
    /* UWP: the CoreWindow the swap chain binds to (CreateSwapChainForCoreWindow).
     * Captured on the UI thread by the shell and handed to the backend via
     * rsx_d3d12_backend_set_core_window; the backend then creates the device and
     * swap chain on the UI thread and presents from the frame-clock thread. */
    IUnknown* core_window;
    u32  width;
    u32  height;
    int  window_closed;

    /* D3D12 core */
    ID3D12Device*              device;
    ID3D12CommandQueue*        cmd_queue;
    IDXGISwapChain3*           swap_chain;
    int                        tearing;     /* D3D12_VSYNC=0 and the swap chain allows tearing */
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_descriptor_size;
    ID3D12Resource*            render_targets[FRAME_COUNT];
    ID3D12CommandAllocator*    cmd_allocators[FRAME_COUNT];
    ID3D12GraphicsCommandList* cmd_list;

    /* Synchronization */
    ID3D12Fence* fence;
    HANDLE       fence_event;
    u64          fence_values[FRAME_COUNT];
    u32          frame_index;

    /* Pipeline */
    ID3D12RootSignature*  root_signature;
    ID3D12PipelineState*  pipeline_state;         /* triangle class — default */
    ID3D12PipelineState*  pipeline_state_lines;   /* line class */
    ID3D12PipelineState*  pipeline_state_points;  /* point class */

    /* Depth/stencil */
    ID3D12DescriptorHeap* dsv_heap;
    ID3D12Resource*       depth_buffer;

    /* Dynamic vertex buffer (upload heap) */
    ID3D12Resource*       vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vb_view;
    void*                 vb_mapped;      /* persistently mapped */

    int                   pipeline_ready; /* 1 if root sig + PSO created */

    /* Debug: copy the presented backbuffer to disk as BMP for the first N
     * frames (enabled by env CELLMARK_DUMP). Lets us verify what actually
     * rendered without racing the window/process lifetime. */
    ID3D12Resource*       readback_buf;
    u32                   readback_pitch;
    int                   dump_frames_left;
    int                   dump_skip_left;   /* CELLMARK_DUMP_SKIP: presents to ignore first */

    /* Textured pipeline (dbgfont / 2D atlas quads). The font atlas is an 8-bit
     * coverage texture uploaded as R8_UNORM and sampled in the pixel shader. */
    ID3D12PipelineState*  pipeline_state_tex;   /* triangle + texture + blend */
    ID3D12DescriptorHeap* srv_heap;             /* shader-visible, 1 SRV slot  */
    ID3D12Resource*       tex_resource;         /* current atlas texture       */
    ID3D12Resource*       tex_upload;           /* staging buffer for uploads  */
    u32                   tex_w, tex_h;         /* dims of tex_resource         */
    int                   tex_ready;            /* 1 once an atlas is uploaded  */
    u32                   tex_src_offset;       /* guest RSX offset of atlas    */
    int                   tex_bound;            /* a texture is bound for draws */
    u32                   tex_gen;              /* producer: bumped per B8 bind */
    u32                   tex_done_gen;         /* consumer: gen last uploaded  */
    u32                   tex_res_w, tex_res_h; /* consumer: dims of tex_resource */

    /* Real RSX vertex-program path: the captured VP is decompiled to HLSL and
     * used as the vertex shader, fed the raw float4 attrib0 + the vp_c[]
     * constant bank. This produces exact position + texcoord (vs. the frac
     * approximation). Used for the 2D/dbgfont quad draws. */
    ID3D12RootSignature*  vp_root_sig;          /* CBV(b0) + SRV table + sampler */
    ID3D12PipelineState*  pipeline_state_vp;    /* decompiled VS + atlas PS      */
    ID3D12PipelineState*  pipeline_state_vp_color; /* decompiled VS + colour PS (untextured 3D) */
    ID3D12PipelineState*  vp_fb_var[2][2];   /* Round 30: [0 = atlas PS, 1 = colour PS][bucket 0, 1] fallback layouts */
    ID3D12Resource*       vp_vb;                /* raw float4 attrib0, per-frame */
    void*                 vp_vb_mapped;
    ID3D12Resource*       vp_ib;                /* u32 indices of indexed VP draws, per-frame */
    void*                 vp_ib_mapped;
    ID3D12Resource*       vp_cb;                /* per-draw VP constant slots    */
    void*                 vp_cb_mapped;
    ID3D12Resource*       vp_fpcb;              /* per-draw FP texscale (b1)     */
    void*                 vp_fpcb_mapped;
    int                   vp_ready;             /* VS+PSO compiled ok            */
    u32                   vp_compiled_bytes;    /* ucode size when last compiled */
    ID3DBlob*             vp_vs_blob;           /* kept for guest-FP PSO builds  */
    u32                   vp_gen;               /* bumped per VP recompile       */
    int                   vp_uses_c03;          /* VS references vp_c[0..3]      */
    VPTexSlot             vp_tex[VP_TEX_SLOTS]; /* per-frame VP texture slots    */
    ID3D12Resource*       tex_ring;             /* texture upload ring, FRAME_COUNT parts */
    u8*                   tex_ring_ptr;         /* persistently mapped           */
    u64                   tex_ring_used[FRAME_COUNT];
    VPVSEntry             vp_vs[VP_VS_CACHE];   /* per-draw decompiled VS cache  */
    int                   vp_vs_n;
    VPFPEntry             vp_fp[VP_FP_CACHE];   /* guest-FP PSO cache            */
    int                   vp_fp_n;
    u32                   srv_inc;              /* CBV_SRV_UAV descriptor size   */
    /* VP path: latest texture bound per unit (t0-t15; the game's character
     * maker samples unit 4 -- log-7 tex-units=0x1B). */
    D3D12TexUnit cur_texs[16];
    /* Guest sampler states, one shader-visible descriptor each (samp_key[i]
     * describes descriptor i; 0 and 1 are the defaults for units with none). */
    ID3D12DescriptorHeap* samp_heap;
    u32                   samp_inc, samp_n;
    u32                   samp_key[RSX_SAMP_DESC_MAX][4];   /* Round 29B: 256 unique guest sampler states */
    D3D12_SAMPLER_DESC    samp_descs[RSX_SAMP_DESC_MAX];    /* the CPU copies the table slots are written from */

    /* Render-to-texture: offscreen RT pool + their RTV heap. */
    OffRT                 off_rt[MAX_OFF_RTS];
    OffDS                 off_ds[MAX_OFF_DS];
    ID3D12DescriptorHeap* ds_heap;              /* one DSV per OffDS              */
    ID3D12RootSignature*  dsconv_rs;            /* depth -> guest colour bytes    */
    ID3D12PipelineState*  dsconv_pso;
    /* DES_AA / DES_SHARPEN / DES_GAMMA / DES_COLOR (rsx_post.h): created on first use, all NULL/0 when off. */
    ID3D12RootSignature*  post_rs;
    ID3D12PipelineState*  post_pso[8];          /* by RSX_POST_V_* variant bits */
    ID3D12DescriptorHeap* post_srv;             /* 2 shader-visible SRVs: 0 = src copy, 1 = mid */
    ID3D12Resource*       post_src;             /* swapchain-sized copy of the frame */
    ID3D12Resource*       post_mid;             /* FXAA output, only when FXAA and CAS both run */
    ID3D12DescriptorHeap* post_mid_rtv;         /* 1 RTV for post_mid */
    u32                   post_w, post_h;
    u32                   post_srv_inc;         /* CBV_SRV_UAV descriptor increment */
    /* DRAW_ARRAYS batch merging (see d3d12_draw_arrays): the vertex index one
     * past the last batch, and whether the current BEGIN/END may still be
     * extended. */
    u32                   merge_first_end;
    int                   merge_prev_draw;
    ID3D12DescriptorHeap* rt_rtv_heap;          /* MAX_OFF_RTS RTVs (CPU only)   */

    /* Frame-parity double buffering for the per-draw upload streams (vp_vb
     * vertices, vp_cb constants, vp_fpcb texscales): records for frame N+1
     * are written while frame N's GPU work may still be reading -- writes go
     * to the other half. Toggled at the end of render_frame. */

    /* Per-frame draw recording */
    int                   frame_recording; /* 1 if cmd list is open for recording */

    /* Pointer to current RSX state (set before draw calls) */
    /* Producer-side live pointer. The render side never reads it: CUR_RST
     * gives the render job its own snapshot (see rt_run_job). */

    /* Current frame state */
    float clear_color[4];  /* RGBA float */

    /* Stats */
    u64 frame_count;
    u64 last_fps_time;
    u32 fps;

    int initialized;
    volatile LONG fence_device_lost;
} D3D12State;

static D3D12State s_d3d;
char g_rsx_title_base[128] = "ps3recomp";
static u32 s_dbg_last_draws = 0;
static u32 s_shc_implicit = 0;   /* implicit first-clear of an off_ds ([SHADCLR]) */
/* Flip anchors for the clear-boundary present policy (rsx_present_policy.h).
 * Defined here (not next to their uses) so render_frame's [FLIP1] flash
 * diagnostic can read them: s_last_clear_boundary_flip = flip count at the
 * last clear-boundary present; s_last_clear_presented_flip = the flip that
 * present most recently considered already rendered. */
static unsigned s_last_clear_boundary_flip = 0;
static unsigned s_last_clear_presented_flip = 0;

/* Flip-present coordination across ALL THREE present paths (d3d12_present at
 * the flip, the display-clear boundary in d3d12_clear, and
 * rsx_d3d12_backend_present from the main loop): [FLIP1] showed last_b=0 /
 * last_p=0 on every event -- neither anchor was ever written by the flip or
 * submit paths, so nothing stopped the same guest flip reaching the
 * swapchain twice, and a post-flip tail batch (1-2 records) presented as its
 * own frame = the draws:1 flash. */
static u32 s_frame_draws_max = 0;     /* running max batch size (typical frame) */
static u32 s_any_presents = 0;        /* lifetime presents from every path */
static int s_seen_content = 0;        /* a batch with records has rendered */

/* fc is the guest flip the presented job was submitted for. It must NOT be read
 * from cellGcm_flip_request_count() here: the guest may already be on flip N+1. */
static void mark_flip_presented(unsigned fc)
{
    s_last_clear_boundary_flip = fc;
    s_last_clear_presented_flip = fc;
    s_any_presents++;
}
static void rt_sync_flow(void);
static void rt_submit(int present, int mark);

#include "rsx_pso_recipe.h"   /* Round 42: pure PSO recipe record codec (host-tested) */

/* ---- Persistent DXBC cache for the guest VP/FP compiles -------------------------
 * DES_SHADER_CACHE_DIR (XboxShell sets LocalState\shader_cache) holds <key16>.dxbc:
 * header {u32 'DSSC', u32 version, u64 key, u32 size, u64 check (FNV-1a of the DXBC)}
 * then the DXBC. key = FNV-1a 64 over version, target profile, NUL, HLSL source.
 * A hit skips D3DCompile. A miss compiles, writes <file>.tmp and renames it over
 * the final name (MoveFileEx). Any read, check or write error falls back to
 * D3DCompile; the cache is off when the variable is unset. */
#define SC_MAGIC   0x43535344u
#define SC_VERSION 1u
static LONG s_sc_hits = 0, s_sc_misses = 0;
/* [VTXDEC] per-window counters (read_vp_vertex). */
static u64 s_vtx_fills = 0, s_vtx_fetch = 0, s_vc_look = 0, s_vc_hit = 0;
/* [VTXDUP] (diagnostic, no behaviour change): counts uncached vertex
 * conversions whose (attribute-state hash, vertex index) was already converted
 * earlier in the SAME frame. A repeat is what cross-pass vertex reuse would
 * save. The attribute state is hashed per draw in vf_begin_draw; the hash is an
 * estimate (guest memory written between two draws of one frame is not seen).
 * OFF by default. Enable with des.ini line VTX_DUP_DIAG=1 (des.ini keys become
 * environment variables). The table (16 MB) and the per-draw hash cost nothing
 * unless enabled. */
#define VDUP_N (1u << 20)
typedef struct { u64 id; u32 vi; u32 gen; } VDupSlot;
static VDupSlot* s_vdup = NULL;
static u32 s_vdup_cur = 1;
static u64 s_vdup_look = 0, s_vdup_rep = 0, s_vdup_full = 0;
static u64 s_vf_state_id = 0;
/* DES_VCACHE (see the cache block above upload_tris_vp). Default ON under
 * PS3RECOMP_UWP; DES_VCACHE=0 turns it off. */
static int vcache_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DES_VCACHE");
        if (e && e[0]) on = !(e[0] == '0' && !e[1]);
        else {
#ifdef PS3RECOMP_UWP
            on = 1;
#else
            on = 0;
#endif
        }
    }
    return on;
}
static u32 s_vc_frame = 0;
/* Round 38 VC_SKIPHASH: the sync epoch. Advances on every frame flip and when the guest invalidates the
 * vertex cache (g_rsx_vtx_invalidate_seq, rsx_dispatch.c, moves). An entry whose content hash passed in
 * the current epoch is not hashed again in that epoch. Starts at 1: a zeroed entry is never verified. */
static u32 s_vc_sync_epoch = 1;
static u32 s_vc_inval_seen = 0;
extern volatile u32 g_rsx_vtx_invalidate_seq;
static rsx_vc_sight_ring* s_vc_sight;   /* VCACHE_ADMIT2 ring, calloc'd on the first new-key store */
static u64 s_dvc_rej_sight = 0;         /* first sightings rejected by VCACHE_ADMIT2 (window) */
/* DES_VCACHE_ADMIT2 (Round 39: default OFF; opt-in =1 stores a new key only on its second sighting).
 * DES_VCACHE_SKIPHASH (default 1; =0 hashes every hit). */
static int vc_admit2_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_VCACHE_ADMIT2"); v = (e && e[0] == '1'); }
    return v;
}
static int vc_skiphash_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_VCACHE_SKIPHASH"); v = !(e && e[0] == '0'); }
    return v;
}
/* Round 38 RSX_BARRIER_BATCH (DES_BARRIER_BATCH, default 1; =0 submits each transition alone, as before). */
static int barrier_batch_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_BARRIER_BATCH"); v = !(e && e[0] == '0'); }
    return v;
}

static u64 s_dvc_bytes = 0, s_dvc_hit = 0, s_dvc_miss = 0, s_dvc_reused = 0;
static u64 s_dvc_stored = 0, s_dvc_rej_span = 0, s_dvc_rej_big = 0, s_dvc_rej_mem = 0;
static u64 s_dvc_cont = 0;   /* standalone-only cache: continuation batches skipped */
static u64 s_dvc_evict = 0;  /* valid entries replaced (set full) or swept (budget) */
static u64 s_dvc_zc = 0, s_dvc_k0 = 0, s_dvc_k2 = 0, s_dvc_k3 = 0;  /* zero-copy arena hits (window) */
static u64 s_dvc_dyn = 0, s_dvc_dynskip = 0;   /* dynamic tombstones made / stores skipped (window) */

/* [VCACHE] one line per GUEST-PROF window (kept out of render_frame). The
 * stored/rej/evict/cont counts are window totals; hit/miss/reused are per frame. */
static void vcache_window_line(double nfr)
{
    if (!vcache_enabled()) return;
    const u64 tot = s_dvc_hit + s_dvc_miss;
    fprintf(stderr, "[VCACHE] draws hit=%.0f/frame miss=%.0f/frame (%.1f%%) | verts reused=%.0f/frame | mem=%.1f MB | stored=%llu evict=%llu rej_span=%llu rej_big=%llu rej_mem=%llu cont_skip=%llu wraps=%u zcopy=%.0f/frame k0=%.0f k2=%.0f k3=%.0f dyn=%llu dyn_skip=%llu sight_rej=%llu%c",
            (double)s_dvc_hit / nfr, (double)s_dvc_miss / nfr,
            tot ? 100.0 * (double)s_dvc_hit / (double)tot : 0.0,
            (double)s_dvc_reused / nfr, (double)s_dvc_bytes / 1048576.0,
            (unsigned long long)s_dvc_stored, (unsigned long long)s_dvc_evict,
            (unsigned long long)s_dvc_rej_span, (unsigned long long)s_dvc_rej_big,
            (unsigned long long)s_dvc_rej_mem, (unsigned long long)s_dvc_cont, s_vc_wraps,
            (double)s_dvc_zc / nfr, (double)s_dvc_k0 / nfr, (double)s_dvc_k2 / nfr, (double)s_dvc_k3 / nfr,
            (unsigned long long)s_dvc_dyn, (unsigned long long)s_dvc_dynskip, (unsigned long long)s_dvc_rej_sight, 10);
    s_dvc_hit = s_dvc_miss = s_dvc_reused = 0;
    s_dvc_zc = s_dvc_k0 = s_dvc_k2 = s_dvc_k3 = s_dvc_dyn = s_dvc_dynskip = 0;
    s_dvc_stored = s_dvc_evict = s_dvc_rej_span = s_dvc_rej_big = s_dvc_rej_mem = s_dvc_cont = 0;
    s_dvc_rej_sight = 0;
}
static int vdup_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VTX_DUP_DIAG");
        on = (e && e[0] && !(e[0] == '0' && !e[1])) ? 1 : 0; }
    return on;
}
static void vdup_note(u32 vi)
{
    if (!s_vdup) { s_vdup = (VDupSlot*)calloc(VDUP_N, sizeof(VDupSlot)); if (!s_vdup) return; }
    s_vdup_look++;
    u32 h = (vi * 0x9E3779B1u) ^ (u32)(s_vf_state_id >> 32) ^ (u32)s_vf_state_id;
    for (u32 probe = 0; probe < 64; probe++) {
        VDupSlot* sl = &s_vdup[(h + probe) & (VDUP_N - 1)];
        if (sl->gen != s_vdup_cur) { sl->gen = s_vdup_cur; sl->id = s_vf_state_id; sl->vi = vi; return; }
        if (sl->id == s_vf_state_id && sl->vi == vi) { s_vdup_rep++; return; }
    }
    s_vdup_full++;
}
static void vdup_frame_end(void)
{
    if (++s_vdup_cur == 0) {
        if (s_vdup) memset(s_vdup, 0, VDUP_N * sizeof(VDupSlot));
        s_vdup_cur = 1;
    }
}
/* [SHADDIAG] (diagnostic, no behaviour change): the shadow surface is the
 * zeta of the first depth-only pass ([SHADPASS]). Counts, per GUEST-PROF
 * window: depth-only binds, colour binds onto that same zeta (a colour draw
 * writing the shadow map), and draws that sample it as a texture. */
static u32 s_shd_zeta = 0xFFFFFFFFu;
static u32 s_shd_depth_binds = 0, s_shd_col_binds = 0, s_shd_samples = 0;

static u64 sc_fnv(const void* p, size_t n, u64 h)
{
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}

/* Round 42: the cache key of a compile, without a path. Taken whether or not the cache dir is set: a PSO
 * recipe names its shaders by this key. */
static u64 sc_key_of(const char* target, const char* src, size_t len)
{
    const u32 ver = SC_VERSION;
    u64 h = 14695981039346656037ull;
    h = sc_fnv(&ver, sizeof ver, h);
    h = sc_fnv(target, strlen(target) + 1, h);
    h = sc_fnv(src, len, h);
    return h;
}

static int sc_make_path(char* out, size_t cap, const char* dir, const char* target,
                        const char* src, size_t len, u64* key)
{
    const u64 h = sc_key_of(target, src, len);
    *key = h;
    const int n = snprintf(out, cap, "%s\\%016llx.dxbc", dir, (unsigned long long)h);
    return n > 0 && (size_t)n < cap;
}

/* Round 42: the file of a known key (the recipe prewarm loads by key). */
static int sc_path_for_key(char* out, size_t cap, const char* dir, u64 key)
{
    const int n = snprintf(out, cap, "%s\\%016llx.dxbc", dir, (unsigned long long)key);
    return n > 0 && (size_t)n < cap;
}

static ID3DBlob* sc_load(const char* path, u64 key)
{
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    u32 magic = 0, ver = 0, size = 0;
    u64 k = 0, check = 0;
    ID3DBlob* blob = NULL;
    int ok = fread(&magic, 4, 1, f) == 1 && fread(&ver, 4, 1, f) == 1 &&
             fread(&k, 8, 1, f) == 1 && fread(&size, 4, 1, f) == 1 &&
             fread(&check, 8, 1, f) == 1 &&
             magic == SC_MAGIC && ver == SC_VERSION && k == key &&
             size > 0 && size < (64u << 20);
    if (ok && SUCCEEDED(D3DCreateBlob((SIZE_T)size, &blob)) && blob) {
        void* data = blob->lpVtbl->GetBufferPointer(blob);
        if (fread(data, 1, size, f) == size &&
            sc_fnv(data, size, 14695981039346656037ull) == check) {
            fclose(f);
            return blob;
        }
    }
    if (blob) blob->lpVtbl->Release(blob);
    fclose(f);
    return NULL;
}

static void sc_save(const char* path, u64 key, ID3DBlob* blob)
{
    /* Round 28: the render thread and apso_worker both compile (and save) through here. The temp
     * name carries the thread id, so two threads saving the same key never share one .tmp file. */
    char tmp[600];
    const int tn = snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentThreadId());
    if (tn <= 0 || (size_t)tn >= sizeof tmp) return;
    const SIZE_T sz = blob->lpVtbl->GetBufferSize(blob);
    if (sz == 0 || sz >= (SIZE_T)(64u << 20)) return;
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    const void* data = blob->lpVtbl->GetBufferPointer(blob);
    const u32 magic = SC_MAGIC, ver = SC_VERSION, size = (u32)sz;
    const u64 check = sc_fnv(data, sz, 14695981039346656037ull);
    int ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(&ver, 4, 1, f) == 1 &&
             fwrite(&key, 8, 1, f) == 1 && fwrite(&size, 4, 1, f) == 1 &&
             fwrite(&check, 8, 1, f) == 1 && fwrite(data, 1, sz, f) == sz;
    if (fclose(f) != 0) ok = 0;
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        remove(tmp);
}

/* D3DCompile with the disk cache in front. Same contract as D3DCompile for the
 * caller: S_OK with *out, or the failing HRESULT with *err. */
static HRESULT sc_compile(const char* src, size_t len, const char* name, const char* target,
                          ID3DBlob** out, ID3DBlob** err)
{
    const char* dir = getenv("DES_SHADER_CACHE_DIR");
    char path[512];
    u64 key = 0;
    const int cached = dir && *dir && sc_make_path(path, sizeof path, dir, target, src, len, &key);
    if (cached) {
        ID3DBlob* hit = sc_load(path, key);
        if (hit) {
            InterlockedIncrement(&s_sc_hits);
            *out = hit;
            if (err) *err = NULL;
            return S_OK;
        }
    }
    const HRESULT hr = D3DCompile(src, len, name, NULL, NULL, "main", target, 0, 0, out, err);
    if (cached) {
        InterlockedIncrement(&s_sc_misses);
        if (SUCCEEDED(hr) && out && *out) sc_save(path, key, *out);
    }
    return hr;
}

/* May the accumulated batch go to the swapchain now?
 *  - the same guest flip never twice,
 *  - an empty batch never after content (flip/drain race wipes a frame),
 *  - fc==0 (a title that never flips, or before the first flip): present,
 *  - a batch of FLIP_TAIL_MAX+1 draws or more is never held (real frames, and
 *    the first slice of one, present at once),
 *  - only the 1-2 draw post-flip tail is absorbed: it waits for the next flip
 *    so it merges into that flip's full frame instead of showing alone (the
 *    white flash). A tail still held after FLIP_SMALL_STREAK_N distinct flips
 *    means the title's frames are small (menu, loading): adopt that size and
 *    present. Holds count one per flip, not one per call (three present paths
 *    ask). */
#define FLIP_TAIL_MAX 2
/* Default streak. UWP (Xbox): 1. Device A/B on Series S, build d749d75 with
 * FLIP_SMALL_STREAK_N=1: pres_fps rose from 75% to 100% of fc_fps (57-60 FPS in
 * Nexus), 0 holds per 286 frames, and no white or black flashes. Desktop keeps 2
 * (device A/B 2026-12-15: 2 = dfc 1, 4 = dfc 2, half rate). */
#ifdef PS3RECOMP_UWP
#define FLIP_SMALL_STREAK 1
#else
#define FLIP_SMALL_STREAK 2
#endif
/* FLIP_SMALL_STREAK_N=<n> overrides the streak for device A/B (cadence vs the
 * white-flash guard) without a rebuild. Unset or invalid keeps the default
 * (1 on UWP, 2 elsewhere); 2 can still be tested on the device. */
static unsigned flip_small_streak_n(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("FLIP_SMALL_STREAK_N");
        int n = e ? atoi(e) : 0;
        v = (n >= 1 && n <= 16) ? n : FLIP_SMALL_STREAK;
    }
    return (unsigned)v;
}
static unsigned s_flip_holds = 0;     /* [GUEST-PROF]: small-batch holds this window */
/* [FLIP-DIAG] (diagnostic only; zero behaviour change). Reset each [GUEST-PROF]
 * window. The rej_* counters are per flip_batch_ready() CALL, and the clear path
 * calls it too, so they are not per guest flip. */
static unsigned s_fd_pres_calls = 0, s_fd_pres_nodisp = 0, s_fd_submits = 0;
static unsigned s_fd_rej_dup = 0, s_fd_rej_inflight = 0, s_fd_rej_empty = 0, s_fd_rej_tail = 0;
/* VP_INMASK audit counters (reset per [GUEST-PROF] window): calls, memo hits,
 * analyses run (memo miss), analyses that came back inexact. */
static u32 s_vim_calls = 0, s_vim_hit = 0, s_vim_analyze = 0, s_vim_inexact = 0;
static unsigned s_small_streak = 0;   /* consecutive flips with a small batch */
static unsigned s_small_last_fc = 0;  /* flip id the streak last counted */
static int flip_batch_ready(void)
{
    rt_sync_flow();   /* producer: apply the flow-back of completed render jobs first */
    extern unsigned cellGcm_flip_request_count(void);
    const unsigned fc = cellGcm_flip_request_count();
    if (BK->draw_count > s_frame_draws_max)
        s_frame_draws_max = BK->draw_count;
    if (BK->draw_count > 0)
        s_seen_content = 1;
    if (fc != 0 && s_any_presents && s_last_clear_presented_flip == fc) {
        s_fd_rej_dup++;
        return 0;                       /* this flip is already on screen */
    }
    if (fc != 0 && s_last_submitted_flip == fc) {
        s_fd_rej_inflight++;
        return 0;                       /* this flip is already in flight on the render thread */
    }
    if (BK->draw_count == 0) {
        if (s_seen_content) s_fd_rej_empty++;
        return !s_seen_content;         /* boot/idle empty OK; never re-present */
    }
    if (fc == 0)
        return 1;
    if (s_frame_draws_max <= 16) return 1;   /* title never had a frame to merge into */
    if (BK->draw_count > FLIP_TAIL_MAX) {
        /* A full frame (>= FLIP_TAIL_MAX+1 draws) presents at once and ends any
         * tail streak; a gameplay frame is never held. */
        s_small_streak = 0;
        return 1;
    }
    if (fc != s_small_last_fc) {
        s_small_last_fc = fc;
        s_small_streak++;
        if (s_small_streak < flip_small_streak_n())
            s_flip_holds++;             /* one hold per flip */
    }
    if (s_small_streak < flip_small_streak_n()) {
        s_fd_rej_tail++;
        return 0;                       /* keep the tail for the next flip */
    }
    s_frame_draws_max = BK->draw_count;   /* small across N flips: frames are small */
    s_small_streak = 0;
    return 1;
}
static u64 s_req_verts = 0, s_req_draws = 0, s_drop_draws = 0;
/* Raw bind offset of the duck's texture, identified by CONTENT (duck.tga is
 * overwhelmingly yellow, avg 243,191,23). VRAM offsets move between runs, so a
 * hard-coded offset in a filter silently matches nothing and the run looks like
 * "renders nothing" -- which cost real time. DRAW_KEEP_TEX=duck resolves here. */
/* Copy of the last completed frame, bound wherever a draw samples a
 * DISPLAY-SIZED texture. On RSX this title renders its reflection into a corner
 * of the render surface and then samples that surface as a texture; our backend
 * renders into a D3D backbuffer, so the guest memory behind that sampler is
 * never written and it reads empty -- which is why the water had no reflection.
 * Feeding it the previous frame costs one frame of latency, which for a water
 * reflection is not visible. */
static ID3D12Resource* s_screen_copy = NULL;
/* Sub-viewport render-to-texture. This title renders its reflection/refraction
 * pre-pass into a REGION of the same surface (vp 0,208 512x512 and 0,208
 * 1024x512, cmask=F) and then samples a texture of exactly that size. On
 * hardware the pass lands in the buffer that texture points at; our backend
 * renders into D3D resources, so that guest buffer is never written and every
 * fluid sampler reads zero. Capture each region into a matching resource and
 * bind it for samplers whose guest source is empty and whose size matches.
 *
 * SUBVP_RTT=1 to enable. OFF by default because it cannot be validated on this
 * title yet: the fluid draws that would consume these captures never rasterize
 * (see below), so binding them changes nothing observable. The capture and
 * binding themselves are confirmed working -- SUBVP_DBG shows the 512x512 and
 * 256x256 regions captured and handed to fp 0x5DB81/0x5EA81/0x5EF81/0x5E381. */
#define SUBVP_SLOTS 4
static struct { ID3D12Resource* res; u32 x, y, w, h; } s_subvp[SUBVP_SLOTS];
static int s_subvp_n = 0;

static void subvp_note(u32 x, u32 y, u32 w, u32 h)
{
    if (!w || !h || w > s_d3d.width || h > s_d3d.height) return;
    if (w == s_d3d.width && h == s_d3d.height) return;      /* full-screen pass */
    for (int i = 0; i < s_subvp_n; i++)
        if (s_subvp[i].w == w && s_subvp[i].h == h) { s_subvp[i].x = x; s_subvp[i].y = y; return; }
    if (s_subvp_n >= SUBVP_SLOTS) return;
    s_subvp[s_subvp_n].x = x; s_subvp[s_subvp_n].y = y;
    s_subvp[s_subvp_n].w = w; s_subvp[s_subvp_n].h = h;
    s_subvp[s_subvp_n].res = NULL;
    s_subvp_n++;
}

/* Copy each noted region out of the backbuffer. Called at the same moment as
 * screen_copy_capture -- after the reduced-viewport passes and before the
 * full-screen scene overwrites them. */
static void subvp_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SUBVP_RTT"); en = e ? atoi(e) : 0; }
    if (!en || !s_d3d.device || !s_subvp_n) return;
    for (int i = 0; i < s_subvp_n; i++) {
        if (!s_subvp[i].res) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = s_subvp[i].w; td.Height = s_subvp[i].h;
            td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                    &IID_ID3D12Resource, (void**)&s_subvp[i].res)))
                { s_subvp[i].res = NULL; continue; }
        }
        D3D12_RESOURCE_BARRIER bb[2] = {0};
        bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bb[0].Transition.pResource   = s_d3d.render_targets[fi];
        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bb[1] = bb[0];
        bb[1].Transition.pResource   = s_subvp[i].res;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

        D3D12_TEXTURE_COPY_LOCATION dstl = {0}, srcl = {0};
        dstl.pResource = s_subvp[i].res;
        dstl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstl.SubresourceIndex = 0;
        srcl.pResource = s_d3d.render_targets[fi];
        srcl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcl.SubresourceIndex = 0;
        D3D12_BOX box; box.left = s_subvp[i].x; box.top = s_subvp[i].y;
        box.front = 0; box.right = s_subvp[i].x + s_subvp[i].w;
        box.bottom = s_subvp[i].y + s_subvp[i].h; box.back = 1;
        if (box.right > s_d3d.width)  box.right  = s_d3d.width;
        if (box.bottom > s_d3d.height) box.bottom = s_d3d.height;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dstl, 0, 0, 0, &srcl, &box);

        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);
        { static int _n = 0; if (getenv("SUBVP_DBG") && PS3_LOG_FIRST(_n, 8))
            fprintf(stderr, "[SUBVP] captured %ux%u from (%u,%u)%c",
                    s_subvp[i].w, s_subvp[i].h, s_subvp[i].x, s_subvp[i].y, 10); }
    }
}
static void screen_copy_capture(u32 fi);   /* fwd */
static int  s_sc_dump_pending = 0;
static u32 s_duck_raw = 0;   /* as BOUND (what draw records carry) */
static u32 s_duck_off = 0;   /* as RESOLVED (what the uploader sees)   */
/* PERF=1: where a frame's CPU time actually goes. Guessing at this is how you
 * spend an afternoon optimising the wrong loop. */
static double s_perf_tex = 0.0, s_perf_frame = 0.0, s_perf_vtx = 0.0, s_perf_rf = 0.0;
/* Round 30: [VTX-SPLIT] accumulators, TSC ticks, counted only under perf_on(). Converted to ms at the
 * 5 s print from that window's own TSC-to-wall ratio (no separate calibration). */
static u64    s_vt_dec_tsc, s_vt_hash_tsc, s_vt_check_tsc, s_vt_quad_tsc;
/* Round 31: the four parts are disjoint. dec: read_vp_vertex. hash: every hash timed here (index key,
 * span hash, bulk hash). check: vc_lookup minus the hashing inside it. quad: quad producers minus the
 * three above. [GUEST-PROF] vertex-expand (g_gp_vtx) is the total; the residual is "other". */
static u64    s_vt_win_tsc0;
static double s_vt_win_q0;
static double s_vt_ms_per_tick;
#if defined(_MSC_VER)
#include <intrin.h>
#endif
static inline u64 vt_tsc(void)
{
#if defined(_MSC_VER)
    return (u64)__rdtsc();
#elif defined(__x86_64__) || defined(__i386__)
    return (u64)__builtin_ia32_rdtsc();
#else
    return 0;
#endif
}
static double vt_ms(u64 ticks) { return (double)ticks * s_vt_ms_per_tick * 1000.0; }
typedef struct { u64 t, d, h, c; } VtSnap;
static VtSnap vt_snap(void) { VtSnap r = { vt_tsc(), s_vt_dec_tsc, s_vt_hash_tsc, s_vt_check_tsc }; return r; }
/* Adds this window's wall time minus the decode, hash and check time that happened inside it. */
static void vt_quad_end(VtSnap a)
{
    const u64 w = vt_tsc() - a.t;
    const u64 inner = (s_vt_dec_tsc - a.d) + (s_vt_hash_tsc - a.h) + (s_vt_check_tsc - a.c);
    s_vt_quad_tsc += w > inner ? w - inner : 0;
}
/* [GUEST-PROF] window (5 s wall clock, never reset by the 20-frame [PERF]). */
static double g_gp_vtx = 0.0, g_gp_rf = 0.0, g_gp_t0 = 0.0;
/* [GUEST-PROF] split (cellGcmSys.c): nested leaf adds, the FIFO walker's own
 * time, flip-wait time; g_gp_fence = GPU fence waits outside render_frame;
 * s_gp_in_rf is set while render_frame runs (its fence waits are already in rf). */
extern void cellGcm_gpx_nested_add(double s);
extern void cellGcm_gpx_read(double* nested, double* fifo, double* flipw);
static double g_gp_fence = 0.0, s_gpx_l_fifo = 0.0, s_gpx_l_flipw = 0.0;
extern void cellGcm_gpx_loop_read(double* sleep_s, double* pump_s);
static double s_gpx_l_lsleep = 0.0, s_gpx_l_lpump = 0.0;
static int s_gp_in_rf = 0;
static u32 g_gp_frames = 0;
static double s_perf_gpu = 0.0, s_perf_pre = 0.0, s_perf_srv = 0.0, s_perf_pso = 0.0;
/* Round 35: [FIFO-TIME] window state. Ticks are TSC; the rate is taken per window in the print.
 * Round 39: fifo_walk (cellGcm_gpx_read) is the walk MINUS every nested_add: vertex expand (gp_vtx_add),
 * fence waits (g_gp_fence) and flip waits. The draw shell and tex_bind must therefore drop the same nested
 * time, not only the vertex-expand delta, or a fence inside a draw is removed twice and other_walk goes
 * negative. s_ft_draw_nest / s_ft_tex_nest hold that nested time (seconds) measured over each window:
 *   draw_rec = draw_wall - tex_wall - (draw_nest - tex_nest),  tex_bind = tex_wall - tex_nest. */
extern uint64_t cellGcm_fifo_vp_tsc_take(void);
static uint64_t s_ft_draw_tsc = 0, s_ft_tex_tsc = 0, s_ft_tsc0 = 0;
static double   s_ft_draw_nest = 0.0, s_ft_tex_nest = 0.0, s_ft_q0 = 0.0;
static double ft_nested_now(void)
{
    double n = 0.0, f = 0.0, w = 0.0;
    cellGcm_gpx_read(&n, &f, &w);
    return n;
}
/* [FIFO-SPLIT] window: ms accumulated in vp_record_cb (all of it, and its FP-constant part). */
static double s_fs_vpcb = 0.0, s_fs_fpcb = 0.0;
static int s_perf_pso_calls = 0, s_perf_pso_miss = 0, s_perf_pso_hashbytes = 0;
static u64    s_perf_nverts = 0;
static u64    s_perf_texbytes = 0;
static int    s_perf_ntex = 0;
static double perf_now(void)
{
    /* Round 76: the frequency is fixed for the session, so it is read once. The old body read it on every call. */
    static double s_inv_freq = 0.0;
    LARGE_INTEGER c;
    if (s_inv_freq == 0.0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); s_inv_freq = 1.0 / (double)f.QuadPart; }
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * s_inv_freq;
}
static int perf_on(void)
{
    static int v = -1;
    /* Default ON: the console runs need the [PERF] breakdown in the log to
     * find where frames go (the on-screen HUD reads the same counters).
     * PERF=0 restores the old always-off behaviour. */
    if (v < 0) { const char* e = getenv("PERF"); v = e ? atoi(e) : 1; }
    return v;
}
/* Round 76: per-draw profiling timers. Each perf_now() is a QueryPerformanceCounter read, and the draw path ran
 * thousands per frame, so the per-draw timers run only when rsx_perf_policy.h says so (DES_PERF_DETAIL: off by default
 * on UWP, on for desktop). The per-frame timers stay on perf_on(). */
#ifdef PS3RECOMP_UWP
#define RSX_PERF_IS_UWP 1
#else
#define RSX_PERF_IS_UWP 0
#endif
static int perf_detail_on(void)
{
    static int v = -1;
    if (v < 0) v = perf_on() && rsx_perf_detail_wanted(getenv("DES_PERF_DETAIL"), RSX_PERF_IS_UWP);
    return v;
}
/* Round 76: a bucket that was not measured prints "n/a" rather than a fake 0.00. Writes into buf and returns it. */
static const char* pd_val(char* buf, size_t n, double v, int on, int prec, const char* suffix)
{
    if (on) snprintf(buf, n, "%.*f%s", prec, v, suffix);
    else    snprintf(buf, n, "n/a");
    return buf;
}
/* Debug switches read on every draw, quad or bind go through this: getenv
 * takes the CRT environment lock and scans every variable, and a dozen of
 * them per draw was a quarter of God of War HD's drain-thread time (ucrtbase
 * in PS3_SAMPLE_DRAIN). Read once, like the switches that already cache. */
static int env_on(const char* name, int* cache)
{
    if (*cache < 0) *cache = getenv(name) ? 1 : 0;
    return *cache;
}

/* TEX_DEPTH: accept DEPTH24_D8 (0x90) textures and bind their depth surface's
 * R24_UNORM_X8 SRV directly -- the u7 shadow map needs this to sample at all.
 * ON by default since the combined graphics pass; TEX_DEPTH=0 is the des.ini
 * A/B opt-out (it used to be presence-based, so "TEX_DEPTH=0" read as on). */
static int tex_depth_on(void)
{
    static int v = -1;
    if (v < 0) {
        /* ON by default: the game's2048^2 shadow map lives in a depth format
         * (u7, base 0x90) that only samples correctly through the direct depth
         * SRV path. TEX_DEPTH=0 is the des.ini A/B opt-out (presence no longer
         * means on -- "TEX_DEPTH=0" used to read as enabled). */
        const char* e = getenv("TEX_DEPTH");
        v = e ? atoi(e) : 1;
    }
    return v;
}

/* One-shot visibility for the two silent geometry caps: MAX_DRAWS records and
 * the per-frame vertex buffer. A frame that hits either drops its tail --
 * meshes pop out when the view fills -- so the first events print with no env
 * switch; FRAME_BUDGET=1 still exists for running totals. */
static u64 s_maxdr_drops = 0;      /* records dropped at MAX_DRAWS, per GUEST-PROF window */
static u32 s_draw_peak_win = 0;    /* peak draw_count of the window */
/* [HUDDIAG] per-window counters. Plain increments on paths that already
 * branch, printed once per GUEST-PROF window: no hot-path cost beyond the add.
 * quad_*: RSX QUADS (the 2D HUD / dbgfont path) recorded vs lost. *_peak:
 * frame high-water of the per-frame VP vertex and index arenas. *_full: a
 * per-frame or fixed-size cache that returned "no slot" silently before. */
static u32 s_hud_quad_draws = 0, s_hud_quad_dropped = 0;
static u32 s_hud_vb_peak = 0, s_hud_ib_peak = 0;
static u32 s_hud_tex_full = 0, s_hud_vs_evict = 0, s_hud_ib_full = 0, s_hud_samp_full = 0;
static void maxdraws_warn(void)
{
    static unsigned n = 0; n++;
    s_maxdr_drops++;
    if (n <= 4)
        fprintf(stderr, "[MAXDR] draw record dropped at MAX_DRAWS=%u (event %u)%c",
                (unsigned)MAX_DRAWS, n, 10);
}
static void vbfull_warn(unsigned want, unsigned room)
{
    static unsigned n = 0; n++;
    if (n <= 4)
        fprintf(stderr, "[VBFULL] vertex buffer full: dropped tail (event %u, wanted %u verts, room %u)%c",
                n, want, room, 10);
}

/* Per-frame vp_vb high-water, sampled right before the offset resets. One
 * line each time the peak crosses a new 100k-vert bucket: [VBFULL] prints
 * only its first four events, so a Tutorial frame that merely FILLS the
 * (now larger) buffer without dropping still shows its true demand here. */
static void vb_peak_sample(void)
{
    static u32 peak = 0;
    const u32 used = (u32)(BK->vp_vb_offset / 256u);   /* VP_VERT_STRIDE */
    if (used > s_hud_vb_peak) s_hud_vb_peak = used;
    if ((u32)BK->vp_ib_offset > s_hud_ib_peak) s_hud_ib_peak = (u32)BK->vp_ib_offset;
    if (used <= peak) return;
    const u32 ob = peak / 100000u, nb = used / 100000u;
    peak = used;
    if (nb > ob)
        fprintf(stderr, "[VBPEAK] %u verts used this frame (bucket %uk, cap %u)%c",
                used, nb * 100u, (unsigned)VP_BANK_VERTS, 10);
}
static int s_env_noalphatest = -1, s_env_vp_nofixproj = -1, s_env_vp_fixproj = -1,
           s_env_vp_attrs = -1, s_env_vtx_dump = -1, s_env_movie_bind = -1;
/* Fragment programs whose constants the projection replacement rewrote:
 * rsx_vtx_pos_dbg prints their fetched positions (first 12 each) past the
 * general 16-fp cap, so the heuristic's victims are always visible. */
static u32 g_vpproj_apply_fps[8];
static int g_vpproj_apply_n, g_vpproj_apply_pos[8];
/* The switches whose VALUE is read, not just their presence, need the string
 * back rather than a flag. The cache starts at (char*)1, which getenv never
 * returns, so a switch that is genuinely unset is still only looked up once. */
static const char* env_str(const char* name, const char** cache)
{
    if (*cache == (const char*)1) *cache = getenv(name);
    return *cache;
}
static const char *s_env_rtt_dump = (const char*)1, *s_env_rtt_pass = (const char*)1,
                  *s_env_rtt_savert = (const char*)1, *s_env_mempeek = (const char*)1,
                  *s_env_rsx_cap = (const char*)1, *s_env_texfmtdbg = (const char*)1;
/* RSX_CAP=auto[:count[:stride]]: the capture start is fixed by the first
 * [RST-CUT] (restart cuts fire on world strips, never on the title/loading
 * screens a fixed frame number lands on), so captures reach an actual level.
 * rst_cut_log() arms it; the rsxcap block in render_frame() consumes it. */
static int s_cap_auto = 0, s_cap_auto_set = 0;
static u32 s_cap_auto_start = 0;
/* RSX_CAP=game[:count[:stride]]: arm only once a frame looks like actual 3D
 * gameplay -- the FP cache holds >= 50 compiled programs AND the frame drew
 * >= 1000 draws. Character Creation sits at fp~16; the 3D Tutorial at
 * fp~89-95 with ~19k draws, so this threshold separates them. */
static int s_cap_game = 0, s_cap_game_set = 0;
static u32 s_cap_game_start = 0;
static void vp_sampler_defaults(void);
/* RENDERDOC_DLL=<path to renderdoc.dll>: load RenderDoc's capture layer before
 * the device exists, and after each CELLMARK_DUMP capture the next frame that
 * carries at least CELLMARK_DUMP_MINDRAWS draws, up to RENDERDOC_MAX captures
 * (default 2), as RENDERDOC_DIR/gcm_*.rdc (default directory "rdoc"). The
 * in-application API is a table of function pointers (renderdoc_app.h,
 * RENDERDOC_API_1_6_0); only the slots used here are named. */
typedef int (__cdecl* rdoc_get_api_fn)(int version, void** out);
static void** s_rdoc;
static int    s_rdoc_pending, s_rdoc_active, s_rdoc_done, s_rdoc_max;
enum { RDOC_SET_CAPTURE_PATH = 11, RDOC_START_FRAME = 19, RDOC_END_FRAME = 21 };

static void rdoc_load(void)
{
#ifdef PS3RECOMP_UWP
    /* RenderDoc's capture layer is loaded with LoadLibrary/GetProcAddress,
     * which is not available to an AppContainer process on Xbox. RenderDoc is
     * a desktop-only diagnostic; the capture paths below stay compiled but
     * s_rdoc is left NULL, so rdoc_frame_begin/end no-op exactly as when the
     * env var is unset on desktop. */
    (void)0;
    return;
#else
    const char* dll = getenv("RENDERDOC_DLL");
    if (!dll || !*dll) return;
    HMODULE m = LoadLibraryA(dll);
    rdoc_get_api_fn get = m ? (rdoc_get_api_fn)(void*)GetProcAddress(m, "RENDERDOC_GetAPI") : NULL;
    void* api = NULL;
    if (!get || !get(10600, &api) || !api) {
        printf("[rdoc] cannot load RenderDoc from %s%c", dll, 10);
        return;
    }
    s_rdoc = (void**)api;
    const char* dir = getenv("RENDERDOC_DIR");
    char tmpl[512];
    snprintf(tmpl, sizeof tmpl, "%s/gcm", dir && *dir ? dir : "rdoc");
    ((void (__cdecl*)(const char*))s_rdoc[RDOC_SET_CAPTURE_PATH])(tmpl);
    const char* mx = getenv("RENDERDOC_MAX");
    s_rdoc_max = mx ? atoi(mx) : 2;
    printf("[rdoc] RenderDoc loaded; up to %d captures as %s_*.rdc%c", s_rdoc_max, tmpl, 10);
#endif /* !PS3RECOMP_UWP */
}

static void rdoc_frame_begin(u32 draws)
{
    static int mind = -1;
    if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS"); mind = e ? atoi(e) : 0; }
    if (!s_rdoc || !s_rdoc_pending || draws < (u32)mind) return;
    ((void (__cdecl*)(void*, void*))s_rdoc[RDOC_START_FRAME])(NULL, NULL);
    s_rdoc_pending = 0;
    s_rdoc_active = 1;
}

static void rdoc_frame_end(void)
{
    if (!s_rdoc_active) return;
    const u32 ok = ((u32 (__cdecl*)(void*, void*))s_rdoc[RDOC_END_FRAME])(NULL, NULL);
    s_rdoc_active = 0;
    s_rdoc_done++;
    printf("[rdoc] capture %d %s%c", s_rdoc_done, ok ? "written" : "FAILED", 10);
}

/* While RenderDoc is loaded, name a D3D12 object after the guest data it holds
 * (texture offset and format, render-target offset, fragment program), so a
 * capture reads in guest terms. */
static void rdoc_name(ID3D12Object* o, const char* fmt, ...)
{
    if (!s_rdoc || !o) return;
    char s[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    WCHAR w[160];
    MultiByteToWideChar(CP_ACP, 0, s, -1, w, 160);
    o->lpVtbl->SetName(o, w);
}

static void rdoc_request(void)
{
    if (s_rdoc && !s_rdoc_pending && !s_rdoc_active && s_rdoc_done < s_rdoc_max) s_rdoc_pending = 1;
}


/* DBG_LOCK: running clip-space centroid of the tracked mesh (RSX_DBG_VTX's
 * texture), so the debug camera can follow it. The ducks are driven by the
 * physics sim and drift every frame, so a fixed DBG_CENTER loses them as soon
 * as the magnification is high enough to make one recognisable. */
static float s_lock_x = 0.0f, s_lock_y = 0.0f;
static int   s_lock_valid = 0;
/* Accumulated over one frame, published at the frame boundary. Averaging as the
 * frame is recorded makes the aim wander while it is being used, which at high
 * magnification walks the target off-screen entirely. */
static double s_lock_sx = 0.0, s_lock_sy = 0.0;
static u32    s_lock_n  = 0;

/* ---------------------------------------------------------------------------
 * Win32 window
 * -----------------------------------------------------------------------*/

/* Closing the window is switching the console off. The orderly shutdown after it
 * never finished (guest and SPU threads keep spinning), so a closed game sat
 * "Not Responding" on four cores until killed. 3 s after the close the process
 * flushes its logs and ends itself; the title saves as it plays, like a PS3. */
extern void rsx_window_closing(void);   /* rsx_null_backend.c: ends the process 3 s after a close */
#define d3d12_window_closing rsx_window_closing

#ifdef PS3RECOMP_UWP
/* UWP has no Win32 window and no message pump: the CoreWindow is created and
 * owned by the IFrameworkView shell, which captures it on the UI thread and
 * hands it to the backend through rsx_d3d12_backend_set_core_window. The swap
 * chain binds to it with CreateSwapChainForCoreWindow (see init_d3d12); there
 * is no HWND, no wndproc and no PeekMessage loop. The display is kept awake
 * here, on whatever thread initializes the backend. */
static HWND create_window(u32 width, u32 height, const char* title)
{
    (void)width; (void)height; (void)title;
    /* Keep the display awake. SetThreadExecutionState is a desktop power API
     * and is not supported in UWP; the UWP equivalent is a DisplayRequest
     * (C++/WinRT, owned by the shell). The game runs full-screen in the foreground,
     * so the display stays awake without it; the shell owns the real request. */
#ifndef PS3RECOMP_UWP
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
#endif
    /* A non-null sentinel so the caller's `if (!s_d3d.hwnd)` gate passes; the
     * swap chain uses s_d3d.core_window, never this value. */
    return s_d3d.core_window ? (HWND)s_d3d.core_window : NULL;
}
#else
static LRESULT CALLBACK d3d12_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CLOSE:
        s_d3d.window_closed = 1;
        d3d12_window_closing();
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:   /* however the window goes, the console goes off with it */
        s_d3d.window_closed = 1;
        d3d12_window_closing();
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        /* Esc frees the mouse, as in rsx_null_backend.c; the X / Alt+F4 quit */
        if (wp == VK_ESCAPE) {
            extern void ps3_host_mouse_release(void);
            ps3_host_mouse_release();
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = d3d12_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ps3recomp_d3d12";
    RegisterClassExA(&wc);

    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    /* Keep the display awake (see rsx_null_backend.c). */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    return CreateWindowExA(
        0, "ps3recomp_d3d12",
        title ? title : "ps3recomp (D3D12)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, GetModuleHandle(NULL), NULL);
}
#endif /* PS3RECOMP_UWP */

/* ---------------------------------------------------------------------------
 * CoreWindow hand-off (UWP)
 * -----------------------------------------------------------------------*/
/* The IFrameworkView shell calls this on the UI thread, once CoreWindow is up,
 * before starting the frame clock / guest boot on a background thread. It
 * stores the CoreWindow (as IUnknown) so init_d3d12 can bind the swap chain to
 * it. No-op on desktop, where create_window makes its own HWND. */
void rsx_d3d12_backend_set_core_window(void* core_window)
{
#ifdef PS3RECOMP_UWP
    s_d3d.core_window = (IUnknown*)core_window;
    if (s_d3d.core_window) s_d3d.core_window->lpVtbl->AddRef(s_d3d.core_window);
#else
    (void)core_window;
#endif
}

/* UWP-only: the shell asks the frame clock to stop presenting and go idle so
 * rsx_d3d12_backend_shutdown can release the device/swap chain without racing a
 * present on the frame-clock thread. The frame clock's pump_messages returns
 * nonzero once this is set, which makes it clear rsx_ok and idle out (the same
 * path a "window closed" would take on desktop). Desktop builds ignore it. */
#ifdef PS3RECOMP_UWP
static volatile int s_quit_requested = 0;
void rsx_d3d12_backend_request_quit(void)
{
    s_quit_requested = 1;
}
#else
void rsx_d3d12_backend_request_quit(void) {}
#endif

/* D3D12 does not expose IDXGIDevice3. The shell first tries its D3D11On12
 * overlay; after overlay shutdown there is no DXGI device to trim. */
void rsx_d3d12_backend_trim(void)
{
#ifdef PS3RECOMP_UWP
    static int reported = 0;
    if (!reported) {
        reported = 1;
        fprintf(stderr, "[D3D12] suspend Trim unsupported: no live D3D11On12 DXGI device; D3D12 has no IDXGIDevice3\n");
    }
#endif
}

/* ---------------------------------------------------------------------------
 * D3D12 initialization
 * -----------------------------------------------------------------------*/

/* D3D12_VSYNC=0 / DES_VSYNC=0: present without waiting for the vblank, for
 * measuring a title past the display's rate. The flag is re-evaluated by
 * d3d12_vsync_refresh(), called from rsx_d3d12_on_game_launch() after des.ini
 * has been applied. Before that, an early read of the environment (before
 * des.ini loads) must not latch a stale value, so no once-only cache here. */
static int s_vsync_off = 0;
static int s_vsync_seeded = 0;   /* first use seeds from the env; launch refreshes it */
static void d3d12_vsync_refresh(void)
{
    const char* e = getenv("D3D12_VSYNC");
    if (!e || !*e) e = getenv("DES_VSYNC");   /* des.ini; D3D12_VSYNC wins */
    s_vsync_off = e && *e == '0';
    s_vsync_seeded = 1;
}
static int d3d12_vsync_off(void)
{
    if (!s_vsync_seeded) d3d12_vsync_refresh();
    return s_vsync_off;
}

/* Registered before init by the shell; kept outside s_d3d so resetting
 * backend state cannot erase the write-through boot-log destination. */
static void (*s_log_callback)(const char*);
void rsx_d3d12_backend_set_log_callback(void (*cb)(const char*))
{
    s_log_callback = cb;
}

static void d3d_log(const char* fmt, ...)
{
    char message[4096];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof message, fmt, args);
    va_end(args);
    if (s_log_callback) s_log_callback(message);
    else fputs(message, stderr);
}
#define D3D_LOG(...)    d3d_log(__VA_ARGS__)
#define D3D_ERRLOG(...) d3d_log(__VA_ARGS__)

static void pso_prewarm_start(void);   /* Round 42: defined with the PSO worker pool */
static void apso_wait_frame(void);

static int init_d3d12(u32 width, u32 height)
{
    HRESULT hr;

    /* Enable debug layer in debug builds */
    /* Debug layer: on in debug builds, or in any build when D3D12_DBG is set
     * (so a Release run can capture exact PSO/validation errors). */
    if (
#ifdef NDEBUG
        getenv("D3D12_DBG")
#else
        1
#endif
    ) {
        ID3D12Debug* debug_controller = NULL;
        hr = D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&debug_controller);
        if (SUCCEEDED(hr) && debug_controller) {
            debug_controller->lpVtbl->EnableDebugLayer(debug_controller);
            debug_controller->lpVtbl->Release(debug_controller);
            D3D_LOG("[D3D12] Debug layer enabled\n");
        } else {
            D3D_LOG("[D3D12] Debug layer requested but unavailable (0x%08lX) -- "
                   "install 'Graphics Tools' optional feature\n", hr);
        }
    }

    rdoc_load();   /* before the factory and device: RenderDoc hooks their creation */

    /* Create DXGI factory */
    IDXGIFactory4* factory = NULL;
#ifdef PS3RECOMP_UWP
    hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void**)&factory);
    D3D_LOG("[D3D12] CreateDXGIFactory2: 0x%08lX\n", (unsigned long)hr);
#else
    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory);
    D3D_LOG("[D3D12] CreateDXGIFactory1: 0x%08lX\n", (unsigned long)hr);
#endif
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: DXGI factory creation failed (0x%08lX)\n", hr);
        return -1;
    }

    D3D_LOG("[D3D12] ok: DXGI factory creation\n");

    /* Create D3D12 device. On a dual-GPU laptop a NULL adapter usually lands on
     * the integrated GPU; explicitly pick the high-performance (discrete)
     * adapter via IDXGIFactory6. Set CELLMARK_IGPU to force the low-power one
     * (for A/B testing a suspected iGPU-driver stall). */
    {
        IDXGIFactory6* factory6 = NULL;
        HRESULT const qhr6 = factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory6, (void**)&factory6);
        if (FAILED(qhr6))
            D3D_LOG("[D3D12] IDXGIFactory6 not available (0x%08lX): default adapter\n", qhr6);
        if (SUCCEEDED(qhr6)) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU")
                ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* adapter = NULL;
            for (UINT ai = 0; ; ai++) {
                hr = factory6->lpVtbl->EnumAdapterByGpuPreference(
                    factory6, ai, pref, &IID_IDXGIAdapter1, (void**)&adapter);
                if (hr == DXGI_ERROR_NOT_FOUND) break;
                if (FAILED(hr)) {
                    D3D_LOG("[D3D12] EnumAdapterByGpuPreference(%u) failed (0x%08lX)\n", ai, (unsigned long)hr);
                    break; /* default-adapter fallback below */
                }
                DXGI_ADAPTER_DESC1 ad;
                hr = adapter->lpVtbl->GetDesc1(adapter, &ad);
                if (FAILED(hr)) {
                    D3D_LOG("[D3D12] GetDesc1(adapter %u) failed (0x%08lX)\n", ai, (unsigned long)hr);
                    adapter->lpVtbl->Release(adapter);
                    adapter = NULL;
                    continue;
                }
                HRESULT const dhr = (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                    ? E_FAIL
                    : D3D12CreateDevice((IUnknown*)adapter,
                        D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                        (void**)&s_d3d.device);
                if (SUCCEEDED(dhr)) {
                    D3D_LOG("[D3D12] adapter %u: %ls (VRAM %llu MB), FL 11_0 device\n", ai,
                            ad.Description, (unsigned long long)(ad.DedicatedVideoMemory >> 20));
                    adapter->lpVtbl->Release(adapter);
                    break;
                }
                if (!(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                    D3D_LOG("[D3D12] adapter %u: %ls -- D3D12CreateDevice FL 11_0 failed (0x%08lX)\n",
                            ai, ad.Description, (unsigned long)dhr);
                adapter->lpVtbl->Release(adapter);
                adapter = NULL;
            }
            factory6->lpVtbl->Release(factory6);
        }
    }
    if (!s_d3d.device) {
        hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0,
                               &IID_ID3D12Device, (void**)&s_d3d.device);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] ERROR: D3D12CreateDevice failed (0x%08lX)\n", hr);
            factory->lpVtbl->Release(factory);
            return -1;
        }
        D3D_LOG("[D3D12] Device created on default adapter (feature level 11.0)\n");
    }

    /* Create command queue */
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s_d3d.device->lpVtbl->CreateCommandQueue(
        s_d3d.device, &queue_desc, &IID_ID3D12CommandQueue, (void**)&s_d3d.cmd_queue);
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: CreateCommandQueue failed (0x%08lX)\n", hr);
        factory->lpVtbl->Release(factory);
        return -1;
    }

    D3D_LOG("[D3D12] ok: CreateCommandQueue\n");

    /* Create swap chain */
    DXGI_SWAP_CHAIN_DESC1 sc_desc = {0};
    sc_desc.Width = width;
    sc_desc.Height = height;
    sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = FRAME_COUNT;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    /* D3D12_VSYNC=0 presents with a sync interval of 0. Xbox CoreWindow
     * chains must not negotiate tearing; desktop windowed chains may use it. */
    if (d3d12_vsync_off()) {
#ifdef PS3RECOMP_UWP
        /* Toggling ALLOW_TEARING on Xbox can reset SraKmd_arden. VSync-off
         * still uses Present(0, 0), without tearing flags or chain recreation. */
        s_d3d.tearing = 0;
        D3D_LOG("[D3D12] D3D12_VSYNC=0: CoreWindow tearing disabled; sync interval 0\n");
#else
        IDXGIFactory5* factory5 = NULL;
        BOOL tear = FALSE;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory5, (void**)&factory5))) {
            if (FAILED(factory5->lpVtbl->CheckFeatureSupport(
                    factory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof tear)))
                tear = FALSE;
            factory5->lpVtbl->Release(factory5);
        }
        s_d3d.tearing = tear ? 1 : 0;
        if (tear) sc_desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        D3D_LOG("[D3D12] D3D12_VSYNC=0: tearing %s\n", tear ? "allowed" : "not supported");
#endif
    }

    IDXGISwapChain1* swap_chain1 = NULL;
#ifdef PS3RECOMP_UWP
    /* UWP: bind the swap chain to the CoreWindow the shell handed us. The
     * CoreWindow is created and activated on the UI thread; the device and
     * swap chain are created here, on that same UI thread (fast -- well within
     * the activation watchdog), and Present runs from the frame-clock thread. */
    /* Five parameters, not the Hwnd form's six: CreateSwapChainForCoreWindow
     * takes (pDevice, pWindow, pDesc, pRestrictToOutput, ppSwapChain) -- there
     * is no fullscreen description, because the CoreWindow is always
     * fullscreen. */
    D3D_LOG("[D3D12] swap chain desc: %ux%u fmt=%u buffers=%u effect=%u flags=0x%X scaling=%u "
            "vsync_off=%d core_window=%p\n",
            (unsigned)sc_desc.Width, (unsigned)sc_desc.Height, (unsigned)sc_desc.Format,
            (unsigned)sc_desc.BufferCount, (unsigned)sc_desc.SwapEffect,
            (unsigned)sc_desc.Flags, (unsigned)sc_desc.Scaling,
            (int)s_d3d.tearing, (void*)s_d3d.core_window);
    if (!s_d3d.core_window)
        D3D_LOG("[D3D12] ERROR: CoreWindow hand-off missing (0x%08lX)\n", (unsigned long)E_POINTER);
    hr = factory->lpVtbl->CreateSwapChainForCoreWindow(
        factory, (IUnknown*)s_d3d.cmd_queue,
        s_d3d.core_window, &sc_desc, NULL, &swap_chain1);
#else
    hr = factory->lpVtbl->CreateSwapChainForHwnd(
        factory, (IUnknown*)s_d3d.cmd_queue,
        s_d3d.hwnd, &sc_desc, NULL, NULL, &swap_chain1);
#endif
    if (FAILED(hr)) {
#ifdef PS3RECOMP_UWP
        D3D_LOG("[D3D12] ERROR: CreateSwapChainForCoreWindow failed (0x%08lX)\n", (unsigned long)hr);
#else
        D3D_LOG("[D3D12] ERROR: CreateSwapChainForHwnd failed (0x%08lX)\n", (unsigned long)hr);
#endif
        factory->lpVtbl->Release(factory);
        return -1;
    }

#ifndef PS3RECOMP_UWP
    /* Disable Alt+Enter fullscreen toggle (desktop only; N/A on Xbox). */
    factory->lpVtbl->MakeWindowAssociation(factory, s_d3d.hwnd, DXGI_MWA_NO_ALT_ENTER);
#endif
    factory->lpVtbl->Release(factory);

    /* Query SwapChain3 interface */
    hr = swap_chain1->lpVtbl->QueryInterface(
        swap_chain1, &IID_IDXGISwapChain3, (void**)&s_d3d.swap_chain);
    swap_chain1->lpVtbl->Release(swap_chain1);
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: QueryInterface for SwapChain3 failed (0x%08lX)\n", hr);
        return -1;
    }

    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    D3D_LOG("[D3D12] ok: swap chain + IDXGISwapChain3\n");

    /* Create RTV descriptor heap */
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {0};
    rtv_heap_desc.NumDescriptors = FRAME_COUNT;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
        s_d3d.device, &rtv_heap_desc, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rtv_heap);
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: RTV descriptor heap failed (0x%08lX)\n", hr);
        return -1;
    }

    s_d3d.rtv_descriptor_size = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    /* Create RTVs for each frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);

    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.swap_chain->lpVtbl->GetBuffer(
            s_d3d.swap_chain, i, &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] ERROR: GetBuffer(%u) failed (0x%08lX)\n", i, hr);
            return -1;
        }

        s_d3d.device->lpVtbl->CreateRenderTargetView(
            s_d3d.device, s_d3d.render_targets[i], NULL, rtv_handle);
        rtv_handle.ptr += s_d3d.rtv_descriptor_size;
    }

    /* ---------------------------------------------------------------
     * Depth/stencil buffer
     * 24-bit depth + 8-bit stencil (DXGI_FORMAT_D24_UNORM_S8_UINT).
     * One shared depth texture across both frames — RSX games on PS3
     * typically use a single zeta surface.
     * ---------------------------------------------------------------*/
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {0};
        dsv_heap_desc.NumDescriptors = 1;
        dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
            s_d3d.device, &dsv_heap_desc, &IID_ID3D12DescriptorHeap,
            (void**)&s_d3d.dsv_heap);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] DSV heap creation failed (0x%08lX)\n", hr);
            return -1;
        }

        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depth_desc = {0};
        depth_desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        /* Sized to cover the LARGEST render target, not just the window:
         * D3D12 clips rasterization to the smallest bound attachment, and
         * this DSV is shared by every pass -- with a window-sized depth
         * buffer, draws into larger offscreen RTs (wave's 1920x1080 input
         * image) were silently cropped to the window rect.
         * Floor 4096x2160: the 2048^2 shadow map still fits, and the internal
         * resolution scale (DES_RES, up to 4K = 3.0x of 1280x720) renders
         * offscreen targets up to 3840x2160 through this same DSV. Without the
         * floor, a 1440p / 4K pass was clipped at 2048x2048 (the seam at 80%
         * of the screen width at 1440p). */
        depth_desc.Width              = width  > 4096u ? width  : 4096u;
        depth_desc.Height             = height > 2160u ? height : 2160u;
        depth_desc.DepthOrArraySize   = 1;
        depth_desc.MipLevels          = 1;
        depth_desc.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count   = 1;
        depth_desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depth_desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depth_clear = {0};
        depth_clear.Format                       = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_clear.DepthStencil.Depth           = 1.0f;
        depth_clear.DepthStencil.Stencil         = 0;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear,
            &IID_ID3D12Resource, (void**)&s_d3d.depth_buffer);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] Depth buffer creation failed (0x%08lX)\n", hr);
            return -1;
        }

        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
        dsv_desc.Format         = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv_desc.ViewDimension  = D3D12_DSV_DIMENSION_TEXTURE2D;

        D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
        s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);
        s_d3d.device->lpVtbl->CreateDepthStencilView(
            s_d3d.device, s_d3d.depth_buffer, &dsv_desc, dsv_handle);

        D3D_LOG("[D3D12] Depth buffer created (%ux%u D24S8)\n",
                (unsigned)depth_desc.Width, (unsigned)depth_desc.Height);
    }

    /* Create command allocators and command list */
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.device->lpVtbl->CreateCommandAllocator(
            s_d3d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&s_d3d.cmd_allocators[i]);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] ERROR: CreateCommandAllocator(%u) failed (0x%08lX)\n", i, hr);
            return -1;
        }
    }

    hr = s_d3d.device->lpVtbl->CreateCommandList(
        s_d3d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        s_d3d.cmd_allocators[0], NULL,
        &IID_ID3D12GraphicsCommandList, (void**)&s_d3d.cmd_list);
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: CreateCommandList failed (0x%08lX)\n", hr);
        return -1;
    }

    /* Close the command list (it starts in recording state) */
    hr = s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    D3D_LOG("[D3D12] Close(initial command list): 0x%08lX\n", (unsigned long)hr);
    if (FAILED(hr)) return -1;

    /* Create fence */
    hr = s_d3d.device->lpVtbl->CreateFence(
        s_d3d.device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void**)&s_d3d.fence);
    if (FAILED(hr)) {
        D3D_LOG("[D3D12] ERROR: CreateFence failed (0x%08lX)\n", hr);
        return -1;
    }

    s_d3d.fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    hr = s_d3d.fence_event ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    D3D_LOG("[D3D12] CreateEvent(fence): 0x%08lX\n", (unsigned long)hr);
    if (!s_d3d.fence_event) return -1;
    memset(s_d3d.fence_values, 0, sizeof(s_d3d.fence_values));

    /* ---------------------------------------------------------------
     * Create root signature with 16 root constants (one mat4 MVP at b0).
     * Visible only to the vertex shader — pixel shader doesn't need it.
     * ---------------------------------------------------------------*/
    {
        /* param 0: mat4 MVP as 16 root constants at b0 (vertex shader).
         * param 1: one SRV (t0) descriptor table for the atlas texture (pixel).
         * static sampler s0: linear clamp. The plain (untextured) PSO simply
         * never references t0/s0, so it ignores them. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors     = 1;
        srv_range.BaseShaderRegister = 0;   /* t0 */
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER root_params[2] = {0};
        root_params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root_params[0].Constants.ShaderRegister = 0;   /* b0 */
        root_params[0].Constants.RegisterSpace  = 0;
        root_params[0].Constants.Num32BitValues = 16;  /* mat4 */
        root_params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;
        root_params[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[1].DescriptorTable.NumDescriptorRanges = 1;
        root_params[1].DescriptorTable.pDescriptorRanges   = &srv_range;
        root_params[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp = {0};
        samp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister   = 0;   /* s0 */
        samp.MaxLOD           = D3D12_FLOAT32_MAX;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
        rs_desc.NumParameters     = 2;
        rs_desc.pParameters       = root_params;
        rs_desc.NumStaticSamplers = 1;
        rs_desc.pStaticSamplers   = &samp;
        rs_desc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        D3D_LOG("[D3D12] root signature: serialize + create\n");
        ID3DBlob* signature_blob = NULL;
        ID3DBlob* error_blob = NULL;
        hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &signature_blob, &error_blob);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] Root signature serialization failed (0x%08lX): %s\n", hr,
                   error_blob ? (const char*)error_blob->lpVtbl->GetBufferPointer(error_blob) : "?");
            if (error_blob) error_blob->lpVtbl->Release(error_blob);
#ifdef PS3RECOMP_UWP
            goto guest_init_unavailable;
#else
            return -1;
#endif
        }

        if (error_blob) error_blob->lpVtbl->Release(error_blob);
        hr = s_d3d.device->lpVtbl->CreateRootSignature(
            s_d3d.device, 0,
            signature_blob->lpVtbl->GetBufferPointer(signature_blob),
            signature_blob->lpVtbl->GetBufferSize(signature_blob),
            &IID_ID3D12RootSignature, (void**)&s_d3d.root_signature);
        signature_blob->lpVtbl->Release(signature_blob);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] Root signature creation failed (0x%08lX)\n", hr);
#ifdef PS3RECOMP_UWP
            goto guest_init_unavailable;
#else
            return -1;
#endif
        }
    }

    /* ---------------------------------------------------------------
     * Compile shaders and create PSO
     * ---------------------------------------------------------------*/
    {
        /* Basic vertex-colored shader.
         * The MVP matrix arrives via root constants as 4 vec4 columns
         * (PS3/OpenGL column-major convention). We multiply explicitly so
         * we don't depend on HLSL's matrix packing — matches PS3 semantics
         * `gl_Position = MVP * vec4(pos, 1.0)`. */
        static const char vs_hlsl[] =
            "cbuffer cb0 : register(b0) {\n"
            "    float4 mvp_col0;\n"
            "    float4 mvp_col1;\n"
            "    float4 mvp_col2;\n"
            "    float4 mvp_col3;\n"
            "};\n"
            "struct VSInput  { float3 pos : POSITION; float4 col : COLOR; };\n"
            "struct VSOutput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "VSOutput main(VSInput i) {\n"
            "    VSOutput o;\n"
            "    float4 p = float4(i.pos, 1.0);\n"
            "    o.pos = mvp_col0 * p.x + mvp_col1 * p.y + mvp_col2 * p.z + mvp_col3 * p.w;\n"
            "    o.col = i.col;\n"
            "    return o;\n"
            "}\n";
        static const char ps_hlsl[] =
            "struct PSInput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "float4 main(PSInput i) : SV_TARGET { return i.col; }\n";

        D3D_LOG("[D3D12] shaders: D3DCompile vs_5_0 / ps_5_0\n");
        ID3DBlob* vs_blob = NULL;
        ID3DBlob* ps_blob = NULL;
        ID3DBlob* err = NULL;

        hr = D3DCompile(vs_hlsl, sizeof(vs_hlsl) - 1, "vs_basic", NULL, NULL,
                        "main", "vs_5_0", 0, 0, &vs_blob, &err);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] VS compile failed (0x%08lX): %s\n", hr,
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
        }
        if (err) { err->lpVtbl->Release(err); err = NULL; }

        hr = D3DCompile(ps_hlsl, sizeof(ps_hlsl) - 1, "ps_basic", NULL, NULL,
                        "main", "ps_5_0", 0, 0, &ps_blob, &err);
        if (FAILED(hr)) {
            D3D_LOG("[D3D12] PS compile failed (0x%08lX): %s\n", hr,
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
        }
        if (err) { err->lpVtbl->Release(err); err = NULL; }

        if (vs_blob && ps_blob) {
            D3D12_INPUT_ELEMENT_DESC input_layout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };

            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
            pso_desc.pRootSignature = s_d3d.root_signature;
            pso_desc.VS.pShaderBytecode = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
            pso_desc.VS.BytecodeLength = vs_blob->lpVtbl->GetBufferSize(vs_blob);
            pso_desc.PS.pShaderBytecode = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
            pso_desc.PS.BytecodeLength = ps_blob->lpVtbl->GetBufferSize(ps_blob);
            pso_desc.InputLayout.pInputElementDescs = input_layout;
            pso_desc.InputLayout.NumElements = 3;
            pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
                D3D12_COLOR_WRITE_ENABLE_ALL;
            pso_desc.SampleMask = UINT_MAX;
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso_desc.NumRenderTargets = 1;
            pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pso_desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
            /* Depth test enabled, write enabled, LESS func.
             * Games with depth_test_enable=0 in RSX state can still render —
             * LESS just means new-z must be less than existing — but future
             * work should mirror RSX depth state into a PSO cache. */
            pso_desc.DepthStencilState.DepthEnable    = TRUE;
            pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pso_desc.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pso_desc.DepthStencilState.StencilEnable  = FALSE;
            pso_desc.SampleDesc.Count = 1;

            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state);
            if (SUCCEEDED(hr)) {
                s_d3d.pipeline_ready = 1;
                D3D_LOG("[D3D12] Pipeline state created (triangle class)\n");
            } else {
                D3D_LOG("[D3D12] PSO TRIANGLE creation failed (0x%08lX)\n", hr);
            }

            /* Line-class PSO — same shader, LINE topology type. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_lines);
            if (SUCCEEDED(hr)) D3D_LOG("[D3D12] Pipeline state created (line class)\n");
            else D3D_LOG("[D3D12] PSO LINE creation failed (0x%08lX)\n", hr);

            /* Point-class PSO. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_points);
            if (SUCCEEDED(hr)) D3D_LOG("[D3D12] Pipeline state created (point class)\n");
            else D3D_LOG("[D3D12] PSO POINT creation failed (0x%08lX)\n", hr);

            vs_blob->lpVtbl->Release(vs_blob);
            ps_blob->lpVtbl->Release(ps_blob);
        }

        /* -----------------------------------------------------------------
         * Textured triangle PSO (dbgfont / 2D atlas quads). Same MVP VS but
         * carrying UV; the PS samples the single-channel atlas as coverage
         * and modulates the vertex color, with straight alpha blending so
         * glyph edges composite over the framebuffer. Depth off (2D overlay).
         * ----------------------------------------------------------------*/
        {
            static const char vs_tex[] =
                "cbuffer cb0 : register(b0){float4 c0;float4 c1;float4 c2;float4 c3;};\n"
                "struct VSIn { float3 pos:POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "struct VSOut{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "VSOut main(VSIn i){ VSOut o; float4 p=float4(i.pos,1.0);\n"
                "  o.pos=c0*p.x+c1*p.y+c2*p.z+c3*p.w; o.col=i.col; o.uv=i.uv; return o; }\n";
            static const char ps_tex[] =
                "Texture2D tex : register(t0);\n"
                "SamplerState smp : register(s0);\n"
                "struct PSIn{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "float4 main(PSIn i):SV_TARGET{\n"
                /* dbgfont texcoords are compressed ~10x (U) / ~8x (V) vs. the
                 * atlas; scale to recover glyph cells. Exact per-glyph offset
                 * still being calibrated. */
                "  float2 uv2 = float2(i.uv.x*10.0, i.uv.y*8.0 + 0.59);\n"
                "  float cov = tex.Sample(smp, uv2).r;\n"
                "  return float4(i.col.rgb, i.col.a * cov); }\n";

            ID3DBlob *vtb = NULL, *ptb = NULL, *e2 = NULL;
            hr = D3DCompile(vs_tex, sizeof(vs_tex) - 1, "vs_tex", NULL, NULL, "main", "vs_5_0", 0, 0, &vtb, &e2);
            if (FAILED(hr)) D3D_LOG("[D3D12] VS(tex) compile failed (0x%08lX): %s\n", (unsigned long)hr, e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");
            if (e2) { e2->lpVtbl->Release(e2); e2 = NULL; }
            hr = D3DCompile(ps_tex, sizeof(ps_tex) - 1, "ps_tex", NULL, NULL, "main", "ps_5_0", 0, 0, &ptb, &e2);
            if (FAILED(hr)) D3D_LOG("[D3D12] PS(tex) compile failed (0x%08lX): %s\n", (unsigned long)hr, e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");

            if (vtb && ptb) {
                D3D12_INPUT_ELEMENT_DESC il[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                };
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
                pd.pRootSignature = s_d3d.root_signature;
                pd.VS.pShaderBytecode = vtb->lpVtbl->GetBufferPointer(vtb);
                pd.VS.BytecodeLength  = vtb->lpVtbl->GetBufferSize(vtb);
                pd.PS.pShaderBytecode = ptb->lpVtbl->GetBufferPointer(ptb);
                pd.PS.BytecodeLength  = ptb->lpVtbl->GetBufferSize(ptb);
                pd.InputLayout.pInputElementDescs = il;
                pd.InputLayout.NumElements = 3;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.BlendState.RenderTarget[0].BlendEnable    = TRUE;
                pd.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.SampleMask = UINT_MAX;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                pd.DepthStencilState.DepthEnable = FALSE;
                pd.DepthStencilState.StencilEnable = FALSE;
                pd.SampleDesc.Count = 1;
                hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                    s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_tex);
                if (SUCCEEDED(hr)) D3D_LOG("[D3D12] Pipeline state created (textured class)\n");
                else D3D_LOG("[D3D12] PSO TEX creation failed (0x%08lX)\n", hr);
            }
            if (vtb) vtb->lpVtbl->Release(vtb);
            if (ptb) ptb->lpVtbl->Release(ptb);
            if (e2) e2->lpVtbl->Release(e2);
        }

        /* SRV descriptor heap (shader-visible). Layout: slot 0 = legacy atlas
         * (dbgfont / textured 2D path), slots 1-4 = per-draw VP textures,
         * 5-20 = offscreen render targets (render-to-texture), rest spare.
         * All slots start as null SRVs so any 4-wide table window (the
         * root signature binds t0-t3) is valid on tier-1 hardware. */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            {
                D3D12_DESCRIPTOR_HEAP_DESC sh = {0};
                sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
                sh.NumDescriptors = RSX_SAMP_TBL_SLOTS * RSX_SAMP_TBL_UNITS;   /* Round 29B: 128 x 16 = 2048 */
                sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
                hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                        s_d3d.device, &sh, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.samp_heap);
                if (FAILED(hr))
                    D3D_LOG("[D3D12] CreateDescriptorHeap(sampler) failed (0x%08lX)\n", (unsigned long)hr);
                else {
                    s_d3d.samp_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                    vp_sampler_defaults();
                }
            }
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = SRV_HEAP_SIZE;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.srv_heap);
            srv_cache_reset();
            if (FAILED(hr)) D3D_LOG("[D3D12] SRV heap creation failed (0x%08lX)\n", hr);
            else {
                s_d3d.srv_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                    s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_SHADER_RESOURCE_VIEW_DESC nv = {0};
                nv.Format = DXGI_FORMAT_R8_UNORM;
                nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE hh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &hh);
                for (int _i = 0; _i < SRV_HEAP_SIZE; _i++) {
                    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, NULL, &nv, hh);
                    hh.ptr += s_d3d.srv_inc;
                }
            }
        }

        /* RTV heap for offscreen render targets (CPU-visible only). */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = MAX_OFF_RTS;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rt_rtv_heap);
            if (FAILED(hr)) D3D_LOG("[D3D12] offscreen RTV heap creation failed (0x%08lX)\n", hr);
        }
    }

    /* ---------------------------------------------------------------
     * Create dynamic vertex buffer (upload heap, 4MB)
     * ---------------------------------------------------------------*/
    {
        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buf_desc = {0};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = MAX_VERTICES * VERTEX_STRIDE;
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &buf_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.vertex_buffer);
        D3D_LOG("[D3D12] CreateCommittedResource(vertex_buffer): 0x%08lX\n", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            D3D12_RANGE read_range = {0, 0};
            hr = s_d3d.vertex_buffer->lpVtbl->Map(
                s_d3d.vertex_buffer, 0, &read_range, &s_d3d.vb_mapped);
            D3D_LOG("[D3D12] Map(vertex_buffer): 0x%08lX\n", (unsigned long)hr);
            s_d3d.vb_view.BufferLocation =
                s_d3d.vertex_buffer->lpVtbl->GetGPUVirtualAddress(s_d3d.vertex_buffer);
            s_d3d.vb_view.StrideInBytes = VERTEX_STRIDE;
            s_d3d.vb_view.SizeInBytes = MAX_VERTICES * VERTEX_STRIDE;
            D3D_LOG("[D3D12] Vertex buffer created (%u KB)\n",
                   (MAX_VERTICES * VERTEX_STRIDE) / 1024);
        }
    }

    /* ---------------------------------------------------------------
     * Real vertex-program path resources: root signature (CBV b0 for the
     * vp_c[] bank + SRV t0 + static sampler s0), a raw-float4 vertex buffer,
     * and the constant-bank buffer. The PSO itself is built lazily once the
     * game uploads its VP microcode (render_frame).
     * ---------------------------------------------------------------*/
    {
        /* 16-descriptor SRV table (t0-t15): the guest's character-maker
         * fragment program samples unit 4 (log-7 tex-units=0x1B) and the old
         * t0-s3 table made CreateGraphicsPipelineState fail with
         * E_INVALIDARG on every draw of that shader (4601 fails/run = the
         * wrong-shader fallback = the visible glitch, and a per-frame
         * recompile storm). Matching sampler tables s0-s15. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = 16;
        srv_range.BaseShaderRegister = 0;
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        /* Round 29B: four root parameters. The 16 sampler bindings are one table (s0-s15) at root 3, written per
         * draw from the slot table (rsx_samp_table.h). Root 2 is the FP texscale CBV on b1, the register the FP
         * HLSL declares (rsx_fp_decompiler.c PSConstants). */
        D3D12_ROOT_PARAMETER rp[4] = {0};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b0 = vp_c bank */
        rp[0].Descriptor.ShaderRegister = 0;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &srv_range;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b1 = FP texscale */
        rp[2].Descriptor.ShaderRegister = 1;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_DESCRIPTOR_RANGE samp_range = {0};               /* s0-s15: one 16-wide table */
        samp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        samp_range.NumDescriptors = RSX_SAMP_TBL_UNITS;
        samp_range.BaseShaderRegister = 0;
        samp_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[3].DescriptorTable.NumDescriptorRanges = 1;
        rp[3].DescriptorTable.pDescriptorRanges = &samp_range;
        rp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rd = {0};
        rd.NumParameters = 4; rd.pParameters = rp;
        rd.NumStaticSamplers = 0; rd.pStaticSamplers = NULL;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr)) {
            hr = s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0,
                sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void**)&s_d3d.vp_root_sig);
            D3D_LOG("[D3D12] CreateRootSignature(VP): 0x%08lX\n", (unsigned long)hr);
            sig->lpVtbl->Release(sig);
        } else {
            D3D_LOG("[D3D12] D3D12SerializeRootSignature(VP) failed (0x%08lX): %s\n",
                    (unsigned long)hr, err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
        }
        if (err) err->lpVtbl->Release(err);

        /* raw float4 vertex buffer + constant bank (both UPLOAD, persistently mapped) */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE nr = {0,0};

        bd.Width = VP_BANK_BYTES * NBANK;  /* generic VP vertex: 16 float4 slots,
                                          * DOUBLE-buffered by frame parity so a
                                          * new frame's upload never overwrites
                                          * vertices the in-flight GPU frame is
                                          * still reading (was: torn/missing
                                          * triangles mixing stale+new verts) */
        /* Failure here leaves vp_vb_mapped NULL and every VP draw silently
         * declines to upload -- the scene just does not render, with no error
         * anywhere. Report the size too: this buffer is
         * VP_BANK_BYTES * NBANK bytes (96 MB per bank) and grows fast. */
        D3D_ERRLOG("[VPVB] per-frame vertex buffer: %llu MB (%u verts, x%u banks)%c",
                (unsigned long long)(bd.Width >> 20), (unsigned)VP_BANK_VERTS, (unsigned)NBANK, 10);
        hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_vb);
        D3D_LOG("[D3D12] CreateCommittedResource(vp_vb): 0x%08lX\n", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            hr = s_d3d.vp_vb->lpVtbl->Map(s_d3d.vp_vb, 0, &nr, &s_d3d.vp_vb_mapped);
            D3D_LOG("[D3D12] Map(vp_vb): 0x%08lX\n", (unsigned long)hr);
        }

        bd.Width = (u64)VP_MAX_INDICES * 4 * NBANK;   /* u32 indices, one slice per bank */
        hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_ib);
        D3D_LOG("[D3D12] CreateCommittedResource(vp_ib): 0x%08lX\n", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            hr = s_d3d.vp_ib->lpVtbl->Map(s_d3d.vp_ib, 0, &nr, &s_d3d.vp_ib_mapped);
            D3D_LOG("[D3D12] Map(vp_ib): 0x%08lX\n", (unsigned long)hr);
        }

        bd.Width = (u64)VP_CB_STRIDE * MAX_DRAWS * NBANK;   /* per-draw constant slots, one slice per bank */
        /* A failure here is silent and catastrophic: vp_record_cb returns early,
         * every draw loses its constants, and the whole scene transforms by
         * zeros -- indistinguishable from a broken vertex program. Say so. */
        D3D_ERRLOG("[VPCB] per-draw constant buffer: %llu MB (%d draws)%c",
                (unsigned long long)(bd.Width >> 20), MAX_DRAWS, 10);
        hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_cb);
        D3D_LOG("[D3D12] CreateCommittedResource(vp_cb): 0x%08lX\n", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            hr = s_d3d.vp_cb->lpVtbl->Map(s_d3d.vp_cb, 0, &nr, &s_d3d.vp_cb_mapped);
            D3D_LOG("[D3D12] Map(vp_cb): 0x%08lX\n", (unsigned long)hr);
        }

        bd.Width = (u64)VP_FPCB_STRIDE * MAX_DRAWS * NBANK;  /* per-draw FP slots (b1), one slice per bank */
        hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_fpcb);
        D3D_LOG("[D3D12] CreateCommittedResource(vp_fpcb): 0x%08lX\n", (unsigned long)hr);
        if (SUCCEEDED(hr)) {
            hr = s_d3d.vp_fpcb->lpVtbl->Map(s_d3d.vp_fpcb, 0, &nr, &s_d3d.vp_fpcb_mapped);
            D3D_LOG("[D3D12] Map(vp_fpcb): 0x%08lX\n", (unsigned long)hr);
        }

        /* DES_VCACHE arena (Task 1). A failure here only disables the cache
         * (vc_vb_cap stays 0, so nothing is ever stored). */
        if (vcache_enabled()) {
            const char* ve = getenv("DES_VCACHE_MB");
            long vmb = (ve && ve[0]) ? atol(ve) : 256;
            if (vmb < 8) vmb = 8;
            if (vmb > 512) vmb = 512;
            bd.Width = (u64)vmb << 20;
            hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                    D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&vc_vb_arena);
            if (SUCCEEDED(hr)) hr = vc_vb_arena->lpVtbl->Map(vc_vb_arena, 0, &nr, &vc_vb_arena_mapped);
            bd.Width = (u64)16 << 20;
            if (SUCCEEDED(hr))
                hr = s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                        D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                        &IID_ID3D12Resource, (void**)&vc_ib_arena);
            if (SUCCEEDED(hr)) hr = vc_ib_arena->lpVtbl->Map(vc_ib_arena, 0, &nr, &vc_ib_arena_mapped);
            if (SUCCEEDED(hr) && vc_vb_arena_mapped && vc_ib_arena_mapped) {
                vc_vb_cap = (u32)(((u64)vmb << 20) / 256u);
                vc_ib_cap = (u32)((16u << 20) / 4u);
                vc_slab_vb_cap = vc_vb_cap / VC_SLABS;
                vc_slab_ib_cap = vc_ib_cap / VC_SLABS;
            }
            D3D_LOG("[D3D12] VCACHE arena: vb=%ld MB ib=16 MB ok=%d\n", vmb, vc_vb_cap ? 1 : 0);
        }
        D3D_LOG("[D3D12] VP path resources: rootsig=%p vb=%p cb=%p\n",
               (void*)s_d3d.vp_root_sig, (void*)s_d3d.vp_vb, (void*)s_d3d.vp_cb);
    }
    /* Round 42: recreate the guest-FP PSOs of the previous run from <cache>/pso_recipes.bin. Needs vp_root_sig. */
    if (s_d3d.vp_root_sig) pso_prewarm_start();

#ifdef PS3RECOMP_UWP
guest_init_unavailable:
    if (!s_d3d.pipeline_ready)
        D3D_LOG("[D3D12] Guest pipeline unavailable; launcher device/swapchain/RTVs retained\n");
#endif
    D3D_LOG("[D3D12] Initialization complete (%ux%u, %u buffers, pipeline=%s)\n",
           width, height, FRAME_COUNT,
           s_d3d.pipeline_ready ? "ready" : "NOT ready");
    return 0;
}

/* ---------------------------------------------------------------------------
 * Frame sync helpers
 * -----------------------------------------------------------------------*/

/* The sentinel must be handled before any ordering comparison. The latch
 * prevents repeated waits/logging and is reset with the rest of s_d3d on init. */
/* One monotonic GPU fence sequence for every Signal on cmd_queue. The fence's completed
 * value only moves forward if signals are issued in increasing order, so every signal
 * (frame end, wait_for_gpu, per-bank job end) takes its value from this counter. */
static volatile LONG64 s_gpu_fence_seq = 0;
/* GPU completion value of the last job on each recording bank (bank = (job-1)&1). Written
 * by the render thread after the job's ExecuteCommandLists and before the pipe marks the
 * job done; read by the producer after rt_wait_slot (which takes the pipe lock). */
static u64 s_parity_fence[NBANK];
/* Bank of the job render_frame_body() is running. The parity fence is signalled right
 * after the frame's ExecuteCommandLists (before Present), so the producer's wait on the
 * bank ends when the GPU finishes reading it, not after the present/vblank. */
static unsigned s_frame_bank = 0;
static int s_parity_fence_done = 0;   /* set when render_frame_body() signalled the bank */
static HANDLE s_prod_fence_event = NULL;   /* producer-owned: never shared with fence_event */
static volatile LONG64 s_gpu_par_wait_ns = 0, s_gpu_par_waits = 0, s_gpu_legacy_waits = 0;

static u64 gpu_fence_signal(void)
{
    const u64 v = (u64)InterlockedIncrement64(&s_gpu_fence_seq);
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, v);
    return v;
}

static int fence_completed(u64 *completed)
{
    if (InterlockedCompareExchange(&s_d3d.fence_device_lost, 0, 0)) return 0;
    *completed = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    if (rsx_fence_device_removed(*completed)) {
        if (InterlockedCompareExchange(&s_d3d.fence_device_lost, 1, 0) == 0) {
            HRESULT reason = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            D3D_LOG("[D3D12] fence reports device loss, removed=0x%08lX\n", (unsigned long)reason);
        }
        return 0;
    }
    return 1;
}

static void wait_for_gpu_body(void);
static void wait_for_gpu(void)
{
    if (!perf_on()) { wait_for_gpu_body(); return; }
    const double _t0 = perf_now();
    wait_for_gpu_body();
    if (!s_gp_in_rf) { const double _d = perf_now() - _t0; g_gp_fence += _d; cellGcm_gpx_nested_add(_d); }
}
static void wait_for_gpu_body(void)
{
    u64 completed;
    u32 fi = s_d3d.frame_index;
    if (!fence_completed(&completed)) return;
    s_d3d.fence_values[fi] = gpu_fence_signal();
    if (!fence_completed(&completed)) return;
    if (completed < s_d3d.fence_values[fi]) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[fi], s_d3d.fence_event);
        for (int tries = 0; tries < 3; tries++) {
            DWORD result = WaitForSingleObject(s_d3d.fence_event, 2000);
            if (!fence_completed(&completed)) return;
            if (result != WAIT_TIMEOUT) return;
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] wait_for_gpu STUCK %ds: want %llu got %llu removed=0x%08lX\n",
                   2 * (tries + 1), (unsigned long long)s_d3d.fence_values[fi],
                   (unsigned long long)completed, (unsigned long)rr);
            fflush(stdout);
            if (rr != 0) break;
        }
    }
}

static void move_to_next_frame(void)
{
    u64 completed;
    if (!fence_completed(&completed)) return;
    /* The buffer this frame rendered to is marked with a fresh value that is signalled after
     * all of the frame's work. Then wait for the NEW buffer's previous value (equal to the
     * same value when the index did not change, i.e. no Present this frame). */
    const u32 old = s_d3d.frame_index;
    const u64 mine = gpu_fence_signal();
    /* Round 44: stamp the old buffer BEFORE reading the new one's value. With no Present this frame (old == new)
     * the wait then covers this frame's own work, not the stale value of the previous frame. */
    s_d3d.fence_values[old] = mine;
    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    const u64 want = s_d3d.fence_values[s_d3d.frame_index];
    if (!fence_completed(&completed)) return;
    if (completed < want) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, want, s_d3d.fence_event);
        DWORD result = WaitForSingleObject(s_d3d.fence_event, 2000);
        if (!fence_completed(&completed)) return;
        if (result == WAIT_TIMEOUT) {
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] FENCE STUCK 2s: want %llu got %llu removed=0x%08lX\n",
                   (unsigned long long)want, (unsigned long long)completed, (unsigned long)rr);
        }
    }
}

/* ---------------------------------------------------------------------------
 * Round 44: GPU pipelining. DES_GPU_PIPELINE (default 1). With it on, render_frame_body() does not drain the whole GPU
 * every frame. It waits only for the fences of what it reuses, and any COM object the GPU may still read is retired
 * through the fence-tracked queue below instead of released at once. DES_GPU_PIPELINE=0 keeps the full drain (A/B).
 * -----------------------------------------------------------------------*/
static int gpu_pipeline_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_GPU_PIPELINE"); v = e ? (atoi(e) != 0) : 1; }
    return v;
}

/* Waits until the fence reaches `want`. Same pattern as move_to_next_frame(): no new Signal(), 2 s per try. */
static void gpu_wait_fence(u64 want)
{
    u64 completed;
    if (!want) return;
    if (!fence_completed(&completed)) return;
    if (completed >= want) return;
    for (int tries = 0; tries < 3; tries++) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, want, s_d3d.fence_event);
        DWORD result = WaitForSingleObject(s_d3d.fence_event, 2000);
        if (!fence_completed(&completed)) return;   /* device lost */
        if (completed >= want) return;
        if (result != WAIT_TIMEOUT) return;
        HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
        printf("[D3D12] gpu_wait_fence STUCK %ds: want %llu got %llu removed=0x%08lX\n",
               2 * (tries + 1), (unsigned long long)want, (unsigned long long)completed, (unsigned long)rr);
        fflush(stdout);
        if (rr != 0) return;
    }
}

/* Retired COM objects. Entries stay pending until the command list that may use them is stamped with the fence of
 * its execute signal (retire_stamp); a pending entry is never released early. s_retire_lock guards the queue: the
 * producer thread and the render thread both reach it. */
static SRWLOCK s_retire_lock;
static RsxRetireQueue s_retire_q;
static u32 s_rf_retired_win;   /* entries released by drains in the current [RF-SPLIT] window */

static void retire_release_cb(void* obj)
{
    ((IUnknown*)obj)->lpVtbl->Release((IUnknown*)obj);
}

/* Releases every retired object whose fence has completed. */
static void retire_drain_completed(void)
{
    u64 completed;
    if (!fence_completed(&completed)) return;
    AcquireSRWLockExclusive(&s_retire_lock);
    s_rf_retired_win += rsx_retire_drain(&s_retire_q, completed, retire_release_cb);
    ReleaseSRWLockExclusive(&s_retire_lock);
}

/* Stamps the pending entries with the value of the signal that covers their command list. */
static void retire_stamp(u64 fence)
{
    AcquireSRWLockExclusive(&s_retire_lock);
    rsx_retire_stamp_pending(&s_retire_q, fence);
    ReleaseSRWLockExclusive(&s_retire_lock);
}

/* Releases a COM object once the GPU can no longer use it. Pipeline off: released at once (the frame-start drain
 * already made that safe). Pipeline on: queued pending, released after the frame's execute signal completes. */
static void retire_com(void* com)
{
    if (!com) return;
    if (!gpu_pipeline_on()) { retire_release_cb(com); return; }
    AcquireSRWLockExclusive(&s_retire_lock);
    int ok = rsx_retire_push(&s_retire_q, com, RSX_RETIRE_PENDING);
    ReleaseSRWLockExclusive(&s_retire_lock);
    if (ok) return;
    /* Ring full: wait for everything submitted so far, then release what completed. Pending entries belong to
     * the open command list and are never released here. If the ring is still full after that, keep this one
     * reference alive (a leak, but never an early release) and log it. */
    wait_for_gpu();
    retire_drain_completed();
    AcquireSRWLockExclusive(&s_retire_lock);
    ok = rsx_retire_push(&s_retire_q, com, RSX_RETIRE_PENDING);
    ReleaseSRWLockExclusive(&s_retire_lock);
    if (!ok) {
        static int s_logged;
        if (PS3_LOG_FIRST(s_logged, 8))
            printf("[RETIRE] ring full of open-frame objects: one COM reference kept alive (no unsafe release)\n");
    }
}

/* Shutdown: release everything (the caller has idled the GPU, or the device is gone). */
static void retire_drain_all_now(void)
{
    AcquireSRWLockExclusive(&s_retire_lock);
    rsx_retire_drain_all(&s_retire_q, retire_release_cb);
    ReleaseSRWLockExclusive(&s_retire_lock);
}

/* [RF-SPLIT]: per-stage ms/frame over one 5 s window (denominator: frames completed in the window). */
static struct { double gpu, pre, exe, post, pres, total; u32 frames; double t_win; } s_rfsplit;

static void rf_split_account(double gpu, double pre, double exe, double post, double pres, double total)
{
    s_rfsplit.gpu += gpu; s_rfsplit.pre += pre; s_rfsplit.exe += exe;
    s_rfsplit.post += post; s_rfsplit.pres += pres; s_rfsplit.total += total;
    s_rfsplit.frames++;
    const double now = perf_now();
    if (s_rfsplit.t_win == 0.0) s_rfsplit.t_win = now;
    if (now - s_rfsplit.t_win < 5.0) return;
    const double n = (double)s_rfsplit.frames;
    fprintf(stderr, "[RF-SPLIT] 5s frames=%u gpu_wait=%.2f prepass=%.2f execute=%.2f post_hud_ovi=%.2f "
            "present=%.2f total=%.2f ms/frame retired=%u\n",
            (unsigned)s_rfsplit.frames, 1000.0 * s_rfsplit.gpu / n, 1000.0 * s_rfsplit.pre / n,
            1000.0 * s_rfsplit.exe / n, 1000.0 * s_rfsplit.post / n, 1000.0 * s_rfsplit.pres / n,
            1000.0 * s_rfsplit.total / n, (unsigned)s_rf_retired_win);
    fflush(stderr);
    memset(&s_rfsplit, 0, sizeof s_rfsplit);
    s_rfsplit.t_win = now;
    s_rf_retired_win = 0;
}

/* ---------------------------------------------------------------------------
 * Render a frame (clear + present)
 * -----------------------------------------------------------------------*/

/* Write the mapped readback buffer (R8G8B8A8, row pitch = readback_pitch) out
 * as a 24-bit bottom-up BMP. Debug-only. */
/* Name prefix for the next readback dump: lets the same writer emit the
 * backbuffer and the screen-copy texture under different filenames. */
static const char* s_dump_name = NULL;

static void dump_backbuffer_bmp(void)
{
    if (!s_d3d.readback_buf) return;
    void* mapped = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)s_d3d.readback_pitch * s_d3d.height};
    if (FAILED(s_d3d.readback_buf->lpVtbl->Map(s_d3d.readback_buf, 0, &rr, &mapped)) || !mapped)
        return;

    static int idx = 0;
    char path[512];
    const char* dir = getenv("CELLMARK_DUMP_DIR");   /* default: current dir */
    snprintf(path, sizeof(path), "%s%s%s_%03d.bmp",
             dir ? dir : "", dir ? "/" : "", s_dump_name ? s_dump_name : "frame", idx++);
    FILE* f = fopen(path, "wb");
    if (f) {
        u32 w = s_d3d.width, h = s_d3d.height;
        u32 padded = (w * 3 + 3) & ~3u;
        u32 imgsz  = padded * h;
        u32 filesz = 54 + imgsz;
        unsigned char hdr[54] = {0};
        hdr[0] = 'B'; hdr[1] = 'M';
        hdr[2]=filesz&0xFF; hdr[3]=(filesz>>8)&0xFF; hdr[4]=(filesz>>16)&0xFF; hdr[5]=(filesz>>24)&0xFF;
        hdr[10]=54; hdr[14]=40;
        hdr[18]=w&0xFF; hdr[19]=(w>>8)&0xFF; hdr[20]=(w>>16)&0xFF; hdr[21]=(w>>24)&0xFF;
        hdr[22]=h&0xFF; hdr[23]=(h>>8)&0xFF; hdr[24]=(h>>16)&0xFF; hdr[25]=(h>>24)&0xFF;
        hdr[26]=1; hdr[28]=24;
        hdr[34]=imgsz&0xFF; hdr[35]=(imgsz>>8)&0xFF; hdr[36]=(imgsz>>16)&0xFF; hdr[37]=(imgsz>>24)&0xFF;
        fwrite(hdr, 1, 54, f);
        unsigned char* row = (unsigned char*)malloc(padded);
        if (row) {
            memset(row, 0, padded);
            for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
                unsigned char* src = (unsigned char*)mapped + (u32)y * s_d3d.readback_pitch;
                for (u32 x = 0; x < w; x++) {
                    row[x*3+0] = src[x*4+2]; /* B */
                    row[x*3+1] = src[x*4+1]; /* G */
                    row[x*3+2] = src[x*4+0]; /* R */
                }
                fwrite(row, 1, padded, f);
            }
            free(row);
        }
        fclose(f);
        printf("[D3D12] dumped %s (%ux%u)\n", path, s_d3d.width, s_d3d.height);
    }
    D3D12_RANGE wr = {0, 0};
    s_d3d.readback_buf->lpVtbl->Unmap(s_d3d.readback_buf, 0, &wr);
}

/* ---------------------------------------------------------------------------
 * RSX frame capture ("rsxcap") -- a purpose-built GPU debugger. RSX_CAP=start
 * [:count[:stride]] snapshots whole frames to <RSX_CAP_DIR>/frame_NN/: a text
 * manifest of every op (in submission order, with full surface/shader/texture
 * state) plus a BMP of the backbuffer and every offscreen colour RT used that
 * frame. One frame, captured atomically -- no cross-frame guessing.
 * -----------------------------------------------------------------------*/

/* Shared 24-bit BMP writer for readbacks. R8G8B8A8_UNORM straight; the half/
 * float RT formats are |v|-tonemapped so signed/HDR data is visible. */
/* The numbers [RTSTAT] printed for the last BMP written, kept so
 * rsx_capture_frame can build the RT-chain summary (surface -> format ->
 * values -> which fragment programs sample it) right after each readback. */
typedef struct {
    u32 fmt, w, h, nz, total;
    float maxc[3], avgc[3];
} CapStat;
static CapStat s_cap_last;

static void cap_write_bmp(const char* path, const void* mapped, u32 w, u32 h,
                          u32 pitch, u32 dxgi)
{
    FILE* f = fopen(path, "wb");
    if (!f) return;
    u32 rowb = (w * 3 + 3) & ~3u, datasz = rowb * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54; *(u32*)(hdr+14) = 40;
    *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
    *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
    fwrite(hdr, 1, 54, f);
    u8* line = (u8*)malloc(rowb);
    /* [RTSTAT] accumulators: one line per BMP answers "is this frame black?"
     * max = peak |channel|, avg = signed mean (HDR signs can cancel), nz =
     * pixels with any channel above 1e-7. */
    double sr = 0, sg = 0, sb = 0;
    u32 nz = 0;
    float mxr = 0, mxg = 0, mxb = 0;
    if (line) for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
        const u8* srow = (const u8*)mapped + (u64)y * pitch;
        memset(line, 0, rowb);
        for (u32 x = 0; x < w; x++) {
            float rv, gv, bv;
            if (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const u16* hp = (const u16*)(srow + (u64)x * 8);
                float v[3];
                for (int c = 0; c < 3; c++) {
                    u16 hv = hp[c]; u32 s = (hv>>15)&1, e = (hv>>10)&0x1F, m = hv&0x3FF; float fv;
                    if (e == 0) fv = (float)m / 16777216.0f;
                    else { u32 fb = (s<<31)|((e-15+127)<<23)|(m<<13); memcpy(&fv,&fb,4); }
                    v[c] = fv;
                }
                rv = v[0]; gv = v[1]; bv = v[2];
            } else if (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float* fp = (const float*)(srow + (u64)x * 16);
                rv = fp[0]; gv = fp[1]; bv = fp[2];
            } else {
                const u8* p = srow + (u64)x * 4;
                rv = p[0]/255.0f; gv = p[1]/255.0f; bv = p[2]/255.0f;
            }
            { float pr = rv<0?-rv:rv, pg = gv<0?-gv:gv, pb = bv<0?-bv:bv;
              if (pr > mxr) mxr = pr; if (pg > mxg) mxg = pg; if (pb > mxb) mxb = pb; }
            sr += rv; sg += gv; sb += bv;
            if (rv > 1e-7f || gv > 1e-7f || bv > 1e-7f) nz++;
            float ar = rv<0?-rv:rv, ag = gv<0?-gv:gv, ab = bv<0?-bv:bv;
            if (ar>1) ar=1; if (ag>1) ag=1; if (ab>1) ab=1;
            line[x*3+0] = (u8)(ab*255.0f);
            line[x*3+1] = (u8)(ag*255.0f);
            line[x*3+2] = (u8)(ar*255.0f);
        }
        fwrite(line, 1, rowb, f);
    }
    { u32 total = w * h;
      fprintf(stderr, "[RTSTAT] %s fmt=%u %ux%u max=(%g,%g,%g) avg=(%g,%g,%g) nz=%u/%u%c",
              path, dxgi, w, h, mxr, mxg, mxb,
              total ? sr/total : 0.0, total ? sg/total : 0.0, total ? sb/total : 0.0,
              nz, total, 10);
      s_cap_last.fmt = dxgi; s_cap_last.w = w; s_cap_last.h = h;
      s_cap_last.nz = nz; s_cap_last.total = total;
      s_cap_last.maxc[0] = mxr; s_cap_last.maxc[1] = mxg; s_cap_last.maxc[2] = mxb;
      s_cap_last.avgc[0] = (float)(total ? sr/total : 0.0);
      s_cap_last.avgc[1] = (float)(total ? sg/total : 0.0);
      s_cap_last.avgc[2] = (float)(total ? sb/total : 0.0); }
    free(line);
    fclose(f);
}

/* Copy one GPU resource into a fresh readback buffer and write it as a BMP.
 * Self-contained: waits, resets the frame command list, copies, executes,
 * waits, maps. `prior` is the resource's current tracked state (restored after
 * the copy so the caller's state tracking stays valid). */
/* Task 2b: per-command-list bind tracking for the main draw loop. The loop
 * skips SetPipelineState / OMSetStencilRef / root CBV binds whose value is
 * already bound. Every other raw bind of these states, every root-signature
 * change, descriptor-heap change, RT switch, command-list Reset and HUD pass
 * calls dl_reset() first, so the tracker never outlives a state change it did
 * not see. DL_STATE_DEDUP=0 disables the skips (raw calls every draw). */
static ID3D12PipelineState* s_dl_pso;  static int s_dl_pso_ok;
static u32 s_dl_stencil;               static int s_dl_stencil_ok;
static D3D12_GPU_VIRTUAL_ADDRESS s_dl_cb[4]; static int s_dl_cb_ok[4];
static int dl_dedup_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("DL_STATE_DEDUP"); on = (e && e[0] == '0') ? 0 : 1; }
    return on;
}
static D3D12_VIEWPORT s_dl_vp; static D3D12_RECT s_dl_sc; static int s_dl_vp_ok;
/* Round 29B: the sampler table slots (rsx_samp_table.h). Slot s is entries [s*16, s*16+16) of the sampler heap. */
static rsx_samp_tbl s_samp_tbl;
/* Round 29B: [EXEC-DEDUP] counters, printed every 5 s by dedup_stats_tick(). */
static struct { u64 cb_sets, cb_skips, tbl_binds, tbl_skips, tbl_writes, draws; } s_dd;
static double s_dd_t0 = 0.0;
static void dedup_stats_tick(void)
{
    const double now = perf_now();
    if (s_dd_t0 == 0.0) { s_dd_t0 = now; return; }
    if (now - s_dd_t0 < 5.0) return;
    fprintf(stderr, "[EXEC-DEDUP] draws=%llu cb_sets=%llu cb_skips=%llu tbl_binds=%llu tbl_skips=%llu tbl_writes=%llu full=%u\n",
            (unsigned long long)s_dd.draws, (unsigned long long)s_dd.cb_sets, (unsigned long long)s_dd.cb_skips,
            (unsigned long long)s_dd.tbl_binds, (unsigned long long)s_dd.tbl_skips,
            (unsigned long long)s_dd.tbl_writes, (unsigned)s_samp_tbl.full);
    memset(&s_dd, 0, sizeof s_dd);
    s_dd_t0 = now;
}
/* Round 29B: the CBV cache covers roots 0..3 (dl_set_cb). The root-3 sampler table is tracked per execute. */
static void dl_reset(void)
{
    s_dl_pso = NULL; s_dl_pso_ok = 0;
    s_dl_stencil_ok = 0;
    s_dl_cb_ok[0] = s_dl_cb_ok[1] = s_dl_cb_ok[2] = s_dl_cb_ok[3] = 0;
    s_dl_vp_ok = 0;
}
/* Task 2b: RSSetViewports + RSSetScissorRects, skipped when both equal the
 * values already set. Every other raw viewport/scissor call clears s_dl_vp_ok. */
static void dl_set_viewport(const D3D12_VIEWPORT* vp, const D3D12_RECT* sc)
{
    if (dl_dedup_on() && s_dl_vp_ok && memcmp(&s_dl_vp, vp, sizeof *vp) == 0 &&
        memcmp(&s_dl_sc, sc, sizeof *sc) == 0) return;
    s_dl_vp_ok = 0;
    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, vp);
    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, sc);
    s_dl_vp = *vp; s_dl_sc = *sc; s_dl_vp_ok = 1;
}
static void dl_set_pso(ID3D12PipelineState* pso)
{
    if (dl_dedup_on() && s_dl_pso_ok && s_dl_pso == pso) return;
    dl_reset();
    s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, pso);
    s_dl_pso = pso; s_dl_pso_ok = 1;
}
static void dl_set_stencil(u32 ref)
{
    if (dl_dedup_on() && s_dl_stencil_ok && s_dl_stencil == ref) return;
    s_d3d.cmd_list->lpVtbl->OMSetStencilRef(s_d3d.cmd_list, ref);
    s_dl_stencil = ref; s_dl_stencil_ok = 1;
}
/* Round 29B: a root CBV bind changes no PSO, stencil or viewport state, so it no longer clears the others
 * (the old dl_reset() here dropped the per-root cache on every call). The cache entry is skipped when the address
 * is already bound. dl_reset() still clears it, and so does every raw root-signature or heap change. */
static void dl_set_cb(UINT root, D3D12_GPU_VIRTUAL_ADDRESS addr)
{
    if (dl_dedup_on() && s_dl_cb_ok[root] && s_dl_cb[root] == addr) { s_dd.cb_skips++; return; }
    s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, root, addr);
    s_dd.cb_sets++;
    s_dl_cb[root] = addr; s_dl_cb_ok[root] = 1;
}

static void cap_readback_write(ID3D12Resource* res, u32 w, u32 h, u32 dxgi,
                               D3D12_RESOURCE_STATES prior, u32 fi, const char* path)
{
    if (!res || !w || !h) return;
    memset(&s_cap_last, 0, sizeof s_cap_last);   /* failed write -> no stale stats */
    u32 bpp = (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
              (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
    u32 pitch = (w * bpp + 255) & ~255u;

    ID3D12Resource* rb = NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (u64)pitch * h; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&rb)) || !rb)
        return;

    wait_for_gpu();
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    dl_reset(); s_srv_bound_win = ~0u; s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = prior;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)dxgi;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        /* TEXUP_DBG=1: texture uploads per second. A cache that misses every
         * draw re-uploads megabytes per frame, which is the kind of GPU work
         * that trips a 2-second TDR while looking like nothing in a draw count. */
        { static int td = -1; if (td < 0) td = getenv("TEXUP_DBG") ? 1 : 0;
          if (td) { static long long n = 0, bytes = 0; static clock_t t0 = 0;
              n++; bytes += (long long)pitch * h;
              const clock_t now = clock();
              if (!t0) t0 = now;
              if (now - t0 >= CLOCKS_PER_SEC) {
                  fprintf(stderr, "[TEXUP] %lld uploads/s, %.1f MB/s\n",
                          n, bytes / 1048576.0);
                  n = 0; bytes = 0; t0 = now; } } }

    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter  = prior;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cl[] = { (ID3D12CommandList*)s_d3d.cmd_list };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cl);
    wait_for_gpu();

    void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, &mp)) && mp) {
        cap_write_bmp(path, mp, w, h, pitch, dxgi);
        D3D12_RANGE wr = {0, 0};
        rb->lpVtbl->Unmap(rb, 0, &wr);
    }
    rb->lpVtbl->Release(rb);
}

static int off_rt_find(u32 off);   /* RT-chain summary resolves tex offsets */
static u32 fp_sample_mask(u32 fp_addr);   /* texture units a program fetches (memo) */

static void rsx_capture_frame(u32 fi, u32 ndraws, u32 capidx)
{
    char dir[300]; const char* base = getenv("RSX_CAP_DIR");
    if (!base || !*base) base = "rsxcap";
    CreateDirectoryA(base, NULL);
    snprintf(dir, sizeof dir, "%s/frame_%02u", base, capidx);
    CreateDirectoryA(dir, NULL);
    char path[512];

    /* Manifest: every op in submission order with full state. */
    snprintf(path, sizeof path, "%s/manifest.txt", dir);
    FILE* mf = fopen(path, "w");
    if (mf) {
        fprintf(mf, "frame_count=%llu draws=%u backbuffer=%ux%u\n",
                (unsigned long long)s_d3d.frame_count, ndraws, s_d3d.width, s_d3d.height);
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].used)
                fprintf(mf, "offrt[%d] off=0x%08X %ux%u dxgi=%u\n", i, s_d3d.off_rt[i].off,
                        s_d3d.off_rt[i].w, s_d3d.off_rt[i].h, s_d3d.off_rt[i].dxgi);
        fprintf(mf, "--- ops ---\n");
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &BK->draws[d];
            if (r->is_clear)
                fprintf(mf, "op%03u CLEAR rt=0x%08X mrt=0x%X/0x%X/0x%X cc=(%.3f,%.3f,%.3f,%.3f) z=%g mask=%X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->cc[0], r->cc[1], r->cc[2], r->cc[3],
                        r->clear_z, r->clear_mask);
            else {
                fprintf(mf, "op%03u DRAW  rt=0x%08X mrt=0x%X/0x%X/0x%X vp=%u,%u,%ux%u fp=0x%08X vs=%d "
                            "n=%u cmask=%X blend=%d bk=0x%X zs=%llX t0=0x%08X t1=0x%08X t2=0x%08X t3=0x%08X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->vp_x, r->vp_y, r->vp_w, r->vp_h,
                        r->fp_addr, r->vs_idx, r->vertex_count, r->cmask, r->blend, r->blend_key,
                        (unsigned long long)r->zs_key,
                        r->tex[0].raw, r->tex[1].raw, r->tex[2].raw, r->tex[3].raw);
                for (int u = 0; u < 4; u++)
                    if (r->tex[u].set)
                        fprintf(mf, "      t%d off=0x%08X fmt=0x%02X (%s%s) %ux%u remap=0x%04X\n", u,
                                r->tex[u].off, r->tex[u].fmt,
                                (r->tex[u].fmt & 0x20) ? "LN" : "SZ",
                                (r->tex[u].fmt & 0x40) ? ",NR" : "",
                                r->tex[u].w, r->tex[u].h, r->tex[u].ctrl1 & 0xFFFF);
            }
        }
        /* Per-draw VP constant banks for the first few offscreen-RT geometry
         * draws: c[0..3] is the projection row-major for most CG VPs; also scan
         * for the largest non-zero slot so a mis-placed MVP is obvious. Records
         * live at slot==draw-index; parity is post-^1 here (capture is after the
         * frame's vp_parity flip), so read the other half. */
        if (s_d3d.vp_cb_mapped) {
            u32 par = (u32)((BK->vp_parity + NBANK - 1) % NBANK);
            fprintf(mf, "--- vp constants (first offscreen geometry draws) ---\n");
            int shown = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && shown < 4; d++) {
                const D3D12DrawRecord* r = &BK->draws[d];
                if (r->is_clear || !r->rt_off) continue;
                const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                    + ((u64)par * MAX_DRAWS + d) * VP_CB_STRIDE);
                int last_nz = -1; float maxabs = 0.0f;
                for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++) {
                    float a = c[i] < 0 ? -c[i] : c[i];
                    if (a > 1e-9f) last_nz = i;
                    if (a > maxabs) maxabs = a;
                }
                fprintf(mf, "op%03u vs=%d lastNZslot=%d maxabs=%.3f\n",
                        d, r->vs_idx, last_nz / 4, maxabs);
                if (shown == 0) {   /* full non-zero slot dump for the 1st draw */
                    for (int s = 0; s <= last_nz / 4; s++) {
                        const float* v = c + s * 4;
                        if ((v[0]||v[1]||v[2]||v[3]))
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n",
                                    s, v[0], v[1], v[2], v[3]);
                    }
                }
                shown++;
            }
        }
        fclose(mf);
    }

    /* Backbuffer (in PRESENT state at capture time) + every used offscreen RT. */
    CapStat cst[MAX_OFF_RTS + 1];              /* [MAX_OFF_RTS] = backbuffer */
    memset(cst, 0, sizeof cst);
    snprintf(path, sizeof path, "%s/backbuffer.bmp", dir);
    cap_readback_write(s_d3d.render_targets[fi], s_d3d.width, s_d3d.height,
                       DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, fi, path);
    cst[MAX_OFF_RTS] = s_cap_last;
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || !r->used) continue;
        snprintf(path, sizeof path, "%s/rt_%08X.bmp", dir, r->off);
        cap_readback_write(r->res, r->w, r->h, r->dxgi, r->st, fi, path);
        cst[i] = s_cap_last;
    }

    /* RT chain: one line per surface -- format, the [RTSTAT] values, and the
     * fragment programs that SAMPLE it. A scene that renders fine but reaches
     * the screen black shows as a live RT whose consumer fp is named here. */
    for (int i = 0; i <= MAX_OFF_RTS; i++) {
        const CapStat* s = &cst[i];
        if (!s->total) continue;
        char rname[32];
        if (i == MAX_OFF_RTS) snprintf(rname, sizeof rname, "backbuffer");
        else snprintf(rname, sizeof rname, "rt=0x%08X", s_d3d.off_rt[i].off);
        char by[192]; size_t bl = 0; int nf = 0;
        by[0] = '\0';
        u32 key = (i == MAX_OFF_RTS) ? 0 : s_d3d.off_rt[i].off;
        if (i != MAX_OFF_RTS) {
            u32 seen[8]; int ns = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && ns < 8; d++) {
                const D3D12DrawRecord* r = &BK->draws[d];
                if (r->is_clear) continue;
                int hit = 0;
                for (int u = 0; u < 16 && !hit; u++)
                    if (r->tex[u].set && r->tex[u].raw == key) hit = 1;
                if (!hit) continue;
                int dup = 0;
                for (int q = 0; q < ns; q++) if (seen[q] == r->fp_addr) dup = 1;
                if (dup || !r->fp_addr) continue;
                seen[ns++] = r->fp_addr;
                bl += (size_t)snprintf(by + bl, sizeof by - bl, "%s0x%08X",
                                       bl ? "," : "", r->fp_addr);
                nf++;
            }
        }
        if (!nf) snprintf(by, sizeof by, "-");
        fprintf(stderr, "[RTCHAIN] %s fmt=%u %ux%u max=(%g,%g,%g) avg=(%g,%g,%g) "
                        "nz=%u/%u sampled_by=%s%c",
                rname, s->fmt, s->w, s->h,
                s->maxc[0], s->maxc[1], s->maxc[2],
                s->avgc[0], s->avgc[1], s->avgc[2],
                s->nz, s->total, by, 10);
    }

    /* Fragment-program HLSL into the capture folder: the five most-used fps of
     * this frame plus every chain/pass candidate (draws that sample an
     * offscreen RT, or write one), re-decompiled from guest ucode -- the exact
     * source of the black pass next to the pixels it produced. */
    {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        extern int rsx_fp_decompile(const u8* ucode, u32 max_bytes, u32 ctrl,
                                    char* out, u32 out_size);
        u32 cand[16]; u32 ccnt[16]; int nc = 0;
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &BK->draws[d];
            if (r->is_clear || !r->fp_addr) continue;
            int idx = -1;
            for (int j = 0; j < nc; j++)
                if (cand[j] == r->fp_addr) { idx = j; break; }
            if (idx < 0) {
                if (nc >= 16) continue;
                idx = nc++; cand[idx] = r->fp_addr; ccnt[idx] = 0;
            }
            ccnt[idx]++;
        }
        u32 sel[16]; int ns = 0;
        for (int pick = 0; pick < 5 && ns < 16; pick++) {   /* top 5 by usage */
            int bi = -1;
            for (int j = 0; j < nc; j++) {
                int used = 0;
                for (int q = 0; q < ns; q++) if (sel[q] == cand[j]) used = 1;
                if (used) continue;
                if (bi < 0 || ccnt[j] > ccnt[bi]) bi = j;
            }
            if (bi < 0) break;
            sel[ns++] = cand[bi];
        }
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS && ns < 16; d++) {
            const D3D12DrawRecord* r = &BK->draws[d];
            if (r->is_clear || !r->fp_addr) continue;
            int chain = 0;
            for (int u = 0; u < 16 && !chain; u++)
                if (r->tex[u].set && r->tex[u].raw &&
                    off_rt_find(r->tex[u].raw) >= 0) chain = 1;
            if (r->rt_off && off_rt_find(r->rt_off) >= 0) chain = 1;
            if (!chain) continue;
            int dup = 0;
            for (int q = 0; q < ns; q++) if (sel[q] == r->fp_addr) dup = 1;
            if (!dup) sel[ns++] = r->fp_addr;
        }
        static char hbuf[256 * 1024];   /* RSX_FP_HLSL_BUFFER_SIZE (header is
                                         * included further down the file) */
        for (int j = 0; j < ns; j++) {
            u32 f = sel[j], ctrl = 0, usage = 0, foff;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
                const D3D12DrawRecord* r = &BK->draws[d];
                if (r->fp_addr != f || r->is_clear) continue;
                if (!ctrl) ctrl = r->fp_ctrl;
                usage++;
            }
            foff = vm_base ? cellGcmResolveLocated((f & 0x3u) == 1, f & ~0x3u)
                           : 0xFFFFFFFFu;
            if (foff == 0xFFFFFFFFu || !vm_base) {
                fprintf(stderr, "[FPHLSL] fp=0x%08X ucode not resolvable -- skipped%c",
                        f, 10);
                continue;
            }
            int n = rsx_fp_decompile(vm_base + foff, 4096, ctrl, hbuf, sizeof hbuf);
            if (n <= 0) {
                fprintf(stderr, "[FPHLSL] fp=0x%08X decompile failed (%d)%c", f, n, 10);
                continue;
            }
            snprintf(path, sizeof path, "%s/fp_%08X.hlsl", dir, f);
            FILE* hf = fopen(path, "w");
            if (hf) { fwrite(hbuf, 1, strlen(hbuf), hf); fclose(hf); }
            fprintf(stderr, "[FPHLSL] fp=0x%08X draws=%u ctrl=0x%X -> %s%c",
                    f, usage, ctrl, path, 10);
        }
    }

    printf("[RSXCAP] frame %llu -> %s (%u ops)\n",
           (unsigned long long)s_d3d.frame_count, dir, ndraws);
}

/* [VSTEST-V] one line per compiled vertex program: ARL usage (microcode
 * vec op 0x0D), relative constant indexing (vp_c[(base + aN)], and the
 * first indexed base -- the data that separates a bone-matrix addressing
 * bug from a translation bug, without RenderDoc. Bounded: first 16 fps. */
static void vstest_v_line(const char* tag, const uint8_t* uc, u32 nbytes,
                          const char* hlsl, u32 fp)
{
    extern u32 rsx_vp_program_size_instrs(const uint8_t*, u32);
    static u32 seen[16];
    static int ns = 0;
    int i;
    for (i = 0; i < ns; i++) if (seen[i] == fp) return;
    if (ns >= 16) return;
    seen[ns++] = fp;
    u32 ins = rsx_vp_program_size_instrs(uc, nbytes);
    if (ins && ins * 16 <= nbytes) nbytes = ins * 16;
    int arl = 0;
    for (u32 q = 0; q + 16 <= nbytes; q += 16) {
        u32 d1;
        memcpy(&d1, uc + q + 4, 4);
        if (((d1 >> 22) & 0x1Fu) == 0x0Du) { arl = 1; break; }
    }
    unsigned base = 0;
    int idxc = 0;
    const char* ip = strstr(hlsl, "vp_c[(");
    if (ip) { idxc = 1; if (sscanf(ip, "vp_c[(%u", &base) != 1) base = 0; }
    fprintf(stderr, "[VSTEST-V] %s fp=0x%08X arl=%d idxc=%d base=%u%c",
            tag, fp, arl, idxc, base, 10);
}

/* Decompile the captured RSX vertex program to HLSL and build the VP PSO
 * (decompiled VS + atlas alpha-test PS). One-shot per program. */
/* Round 30: fallback pipelines for compact buckets 0 and 1 (no guest FP). Same shaders as the
 * 16-slot pipeline, a narrower input layout. A null entry makes the draw skip, never read a wrong layout. */
static void vp_fb_make_variants(ID3D12PipelineState** out, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* base,
                                const D3D12_INPUT_ELEMENT_DESC* il)
{
    for (unsigned b = 0; b < 2; b++) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC v = *base;
        v.InputLayout.pInputElementDescs = il;
        v.InputLayout.NumElements = rsx_vtx_slots(b);
        out[b] = NULL;
        if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &v, &IID_ID3D12PipelineState,
                                                                    (void**)&out[b])))
            out[b] = NULL;
    }
}

static u64 s_vp_primary_vs_key;   /* Round 42: DXBC key of vp_vs_blob (the primary VS) */
static int s_recipe_dir_set;   /* Round 43: tentative; defined with the recipe table below */
static void compile_vp(void)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    const rsx_state* st = CUR_RST;
    if (!s_recipe_dir_set) pso_prewarm_start();   /* Round 43: lazy, no-op once latched */
    if (!st || st->vp_ucode_bytes < 16 || !s_d3d.vp_root_sig) return;

    static char hlsl[64 * 1024];
    int ni = rsx_vp_decompile(st->vp_ucode, st->vp_ucode_bytes, hlsl, sizeof hlsl);
    /* Does this VP read vp_c[0..3]? Gates the garbage-projection fallback:
     * programs keeping their MVP elsewhere (gcm/cube: c[256..259]) must not
     * have c[0..3] stomped nor the viewport z-lane overridden. */
    s_d3d.vp_uses_c03 = (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
                         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    if (ni <= 0) { printf("[VP] decompile failed (%d)\n", ni); s_d3d.vp_compiled_bytes = st->vp_ucode_bytes; return; }
    vstest_v_line("base", st->vp_ucode, st->vp_ucode_bytes, hlsl, st->shader_program);
    if (getenv("VP_DUMP")) {
        FILE* vf = fopen("vp_dump.hlsl", "w");
        if (vf) { fwrite(hlsl, 1, strlen(hlsl), vf); fclose(vf);
                  printf("[VP] dumped vp_dump.hlsl (%d instrs)\n", ni); }
        printf("[VPRAW] first 3 instrs (%u ucode bytes):\n", st->vp_ucode_bytes);
        for (u32 _q = 0; _q < 48 && _q < st->vp_ucode_bytes; _q += 16)
            printf("[VPRAW]  d0=%02X%02X%02X%02X d1=%02X%02X%02X%02X d2=%02X%02X%02X%02X d3=%02X%02X%02X%02X\n",
                st->vp_ucode[_q+0],st->vp_ucode[_q+1],st->vp_ucode[_q+2],st->vp_ucode[_q+3],
                st->vp_ucode[_q+4],st->vp_ucode[_q+5],st->vp_ucode[_q+6],st->vp_ucode[_q+7],
                st->vp_ucode[_q+8],st->vp_ucode[_q+9],st->vp_ucode[_q+10],st->vp_ucode[_q+11],
                st->vp_ucode[_q+12],st->vp_ucode[_q+13],st->vp_ucode[_q+14],st->vp_ucode[_q+15]);
    }

    /* Pixel shader mirrors dbgfont's FP: sample the atlas coverage at TEXCOORD0
     * (VP output o[7]), alpha-test at 0.5, output the vertex color (o[1]). */
    static const char ps[] =
        "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
        "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
        "float4 main(PSIn i):SV_TARGET{ float cov = tex.Sample(smp, i.t0.xy).r;\n"
        "  if (cov <= 0.5) discard; return float4(i.col0.rgb, 1); }\n";

    /* VS_PASSTHROUGH=1 (env or des.ini): position source = raw ATTR0 while
     * the epilogue mapping stays. All VS math (constants, ARL, translation)
     * is removed; input decode/index/restart stay -- the Input-vs-Output
     * isolation of Part 2, zero behavior change when the flag is off. */
    if (getenv("VS_PASSTHROUGH")) {
        char* rp = strstr(hlsl, "float4 _p = o[0];");
        if (rp) { memcpy(rp, "float4 _p = v[0];", 17);
                  { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                      fprintf(stderr, "[VSTPASS] base fp=0x%08X%c", st->shader_program, 10); } }
    }
    ID3DBlob *vb=NULL,*pb=NULL,*e=NULL;
    HRESULT hr = sc_compile(hlsl, strlen(hlsl), "vp", "vs_5_0", &vb, &e);
    if (SUCCEEDED(hr)) s_vp_primary_vs_key = sc_key_of("vs_5_0", hlsl, strlen(hlsl));   /* Round 42 */
    if (FAILED(hr)) { printf("[VP] VS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }
    hr = sc_compile(ps, sizeof(ps)-1, "vpps", "ps_5_0", &pb, &e);
    if (FAILED(hr)) { printf("[VP] PS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); if(vb)vb->lpVtbl->Release(vb); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }

    /* The decompiled VS declares inputs a0:ATTR0 .. a15:ATTR15 and the HLSL
     * compiler keeps whichever the program body reads. D3D12 requires EVERY VS
     * input to have a matching input-layout element (by semantic name+index),
     * so declare all 16 ATTR slots. (The old single "POSITION" element matched
     * NO VS input once the decompiler switched to ATTR semantics -> PSO failed
     * with E_INVALIDARG for every VP, blanking cellmark's text and vkcube.)
     * The VP path uploads only attrib0 to vp_vb (one float4/vertex), so every
     * slot reads that same float4 at offset 0; attributes other than position
     * therefore alias attrib0 for now (colours/uv wrong until the VP path
     * uploads multiple attributes), but geometry is correct and the PSO is
     * valid. */
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (int _e = 0; _e < 16; _e++) {
        il[_e].SemanticName = "ATTR";
        il[_e].SemanticIndex = _e;
        il[_e].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        il[_e].InputSlot = 0;
        /* 256-byte generic VP vertex: every ATTRi is a float4 slot at i*16
         * (read_vp_vertex converts each enabled RSX attrib by type; disabled
         * slots hold (0,0,0,1)). Covers tiny3d (a0/a3/a8), SDK gcm samples
         * (a0/a1/a2), dbgfont -- no aliasing. */
        il[_e].AlignedByteOffset = (UINT)(_e * 16);
        il[_e].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_e].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Depth test ON (LESS_EQUAL, matching the guest's rsxtiny_DepthTestFunc 515 /
     * CELL_GCM_LEQUAL). Without it the cube's faces drew in submission order and
     * back faces overwrote the front -> you saw through the near face to the
     * darker interior. The depth buffer is bound + cleared to 1.0 each frame. */
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.SampleDesc.Count = 1;
    hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_vp);
    if (SUCCEEDED(hr)) vp_fb_make_variants(s_d3d.vp_fb_var[0], &pd, il);   /* Round 30 */

    /* Second PSO: same VS but a COLOUR-only PS (no texture sample, no alpha
     * discard) for untextured 3D geometry (vkcube's cube). The atlas PS above
     * samples a texture and discards where coverage<=0.5, which blanks any draw
     * with no atlas bound. */
    {
        static const char ps_col[] =
            "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
            "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
            "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
            "float4 main(PSIn i):SV_TARGET{ return float4(i.col0.rgb, 1); }\n";
        ID3DBlob *pcb=NULL,*ec=NULL;
        if (SUCCEEDED(sc_compile(ps_col, sizeof(ps_col)-1, "vppsc", "ps_5_0", &pcb, &ec)) && pcb) {
            pd.PS.pShaderBytecode = pcb->lpVtbl->GetBufferPointer(pcb);
            pd.PS.BytecodeLength  = pcb->lpVtbl->GetBufferSize(pcb);
            HRESULT hr2 = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pd, &IID_ID3D12PipelineState,
                (void**)&s_d3d.pipeline_state_vp_color);
            if (SUCCEEDED(hr2)) vp_fb_make_variants(s_d3d.vp_fb_var[1], &pd, il);   /* Round 30 */
            printf(SUCCEEDED(hr2) ? "[VP] colour pipeline ready\n"
                                  : "[VP] colour PSO FAIL (0x%08lX)\n", hr2);
            pcb->lpVtbl->Release(pcb);
        }
        if (ec) ec->lpVtbl->Release(ec);
    }
    /* Keep the VS bytecode for guest-FP PSO builds (vp_get_fp_pso); bump the
     * generation so cached FP PSOs built against the old VS are rebuilt. */
    if (s_d3d.vp_vs_blob) s_d3d.vp_vs_blob->lpVtbl->Release(s_d3d.vp_vs_blob);
    s_d3d.vp_vs_blob = vb;
    s_d3d.vp_gen++;
    pb->lpVtbl->Release(pb);
    s_d3d.vp_compiled_bytes = st->vp_ucode_bytes;
    if (SUCCEEDED(hr)) { s_d3d.vp_ready = 1; printf("[VP] pipeline ready (%d instrs)\n", ni); }
    else {
        printf("[VP] PSO creation FAIL (0x%08lX)\n", hr);
        /* Drain the debug layer's message queue to get the EXACT validation
         * reason (E_INVALIDARG is otherwise opaque). One-shot. */
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            for (UINT64 mi = 0; mi < n; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                    printf("[VP][DBG] %s\n", m->pDescription);
                free(m);
            }
            iq->lpVtbl->Release(iq);
        }
    }
}

/* Build (or fetch) a PSO pairing the current decompiled VS with the guest's
 * FRAGMENT program at fp_addr: read the FP ucode from guest memory, decompile
 * to HLSL (rsx_fp_decompiler), compile, and cache. This replaces the two
 * hardcoded pixel shaders for draws whose FP we can translate -- e.g.
 * gcm/cube's plasma FP `c = tex2D(t0, uv).x; out = (c, 0, c, 1)`. */
#include "rsx_fp_decompiler.h"
#include "rsx_vp_decompiler.h"

/* Hash + compile the CURRENT rsx_state vertex program into the VS cache;
 * returns the cache slot (or -1). Called at draw-record time so each draw
 * carries the VP that was loaded when it was submitted. */
static u32 vp_hash_ucode(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h ? h : 1u;
}

/* Round 35: one-entry cache in front of vp_get_vs_uncached. A hit needs the same state, the same program start,
 * the same byte extent and no microcode byte changed since the last answer (vp_ucode_gen). Those four fix the program
 * the uncached path would hash, so the answer is the same index without the hash and the scan. vp_dirty is not used:
 * nothing clears it, so it would never be false again. Any failed lookup clears the entry. */
static int vp_get_vs_uncached(const rsx_state* st);
static int vp_get_vs(const rsx_state* st)
{
    static const rsx_state* s_last_st = NULL;
    static u32 s_last_gen = 0, s_last_start = 0, s_last_bytes = 0;
    static int s_last_vs_idx = -1;
    if (s_last_vs_idx >= 0 && st == s_last_st && st && st->vp_ucode_gen == s_last_gen &&
        st->transform_program_start == s_last_start && st->vp_ucode_bytes == s_last_bytes)
        return s_last_vs_idx;
    const int idx = vp_get_vs_uncached(st);
    s_last_vs_idx = idx;
    if (idx >= 0 && st) {
        s_last_st = st; s_last_gen = st->vp_ucode_gen;
        s_last_start = st->transform_program_start; s_last_bytes = st->vp_ucode_bytes;
    }
    return idx;
}

static int vp_get_vs_uncached(const rsx_state* st)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    if (!st || st->vp_ucode_bytes < 16) return -1;
    /* Start at the instruction SET_TRANSFORM_PROGRAM_START selects, not at 0.
     * The microcode store holds every resident program -- this title keeps its
     * scene, fluid, caustics and droplet programs in it at once -- so
     * decompiling from 0 ran the scene's transform for every draw. That is why
     * the fluid's 114300 vertices rasterized nothing: they were being pushed
     * through the wrong program.
     * VP_START_OFF=1 restores the old always-from-zero behaviour. */
    u32 vstart = 0;
    { static int off = -1; if (off < 0) off = getenv("VP_START_OFF") ? 1 : 0;
      if (!off) vstart = st->transform_program_start * 16u; }
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* vuc = st->vp_ucode + vstart;
    u32 vlen = st->vp_ucode_bytes - vstart;
    /* Hash the program's own bytes, up to its end bit, not everything behind it in the store (as the Metal
     * backend does). A title that keeps several programs resident and uploads another one behind the program it
     * draws with changed that hash on every upload, so nearly every draw missed the cache and ran D3DCompile. */
    { extern u32 rsx_vp_program_size_instrs(const u8*, u32);
      const u32 instrs = rsx_vp_program_size_instrs(vuc, vlen);
      if (instrs) vlen = instrs * 16u; }
    u32 hash = vp_hash_ucode(vuc, vlen);
    for (int i = 0; i < s_d3d.vp_vs_n; i++)
        if (s_d3d.vp_vs[i].hash == hash) return i;

    static char hlsl[262144];
    int ni = rsx_vp_decompile(vuc, vlen, hlsl, sizeof hlsl);
    if (ni <= 0) {
        /* Was silent: a failed decompile made vp_get_vs return -1 and the
         * draw fell back to the primary (2-instruction) vertex program --
         * the model then renders with the wrong transform, which looks like
         * exploded geometry. */
        fprintf(stderr, "[VP] decompile FAIL (hash=0x%08X vlen=%u ni=%d)%c",
                hash, vlen, ni, 10);
        return -1;
    }
    vstest_v_line("vp2", vuc, vlen, hlsl, st->shader_program);
    if (getenv("VP_DUMP")) { static int _d=0; if (PS3_LOG_FIRST(_d, 4)) {
        FILE* f = fopen("vp2_dump.hlsl", _d==1 ? "w" : "a");
        if (f) { fprintf(f, "/* per-draw VS hash pending, %d instrs */%s%s", ni, hlsl, "\n"); fclose(f); } } }
    /* RSX_DBG_VP=<hex tex0 offset>: write the vertex program belonging to the draws
     * that bind that texture. vp2_dump.hlsl holds whichever four programs were
     * compiled first, which need not include the one under investigation -- and
     * reading the wrong program sends you chasing the wrong constants. */
    { static const char* dp = (const char*)1; static u32 wantp = 0; static int done = 0;
      if (dp == (const char*)1) { dp = getenv("RSX_DBG_VP");
                                  wantp = dp ? (u32)strtoul(dp, NULL, 16) : 0; }
      if (wantp && !done && s_d3d.cur_texs[0].raw == wantp) {
          done = 1;
          FILE* f = fopen("duck_vp.hlsl", "w");
          if (f) { fprintf(f, "/* duck VP, %d instrs, tex0=0x%X */%s", ni, wantp, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKVP] wrote duck_vp.hlsl (%d instrs)%c", ni, 10);
      } }
    /* VP_BYPASS=1: replace the guest transform with a direct map of attribute 0
     * into clip space. If geometry appears with this on, everything from the
     * input layout through raster/depth/present is sound and the fault is the
     * transform (constants or the decompiled program); if it stays blank, the
     * fault is upstream of the shader -- the attribute binding itself. Patched
     * in place, space-padded to the original length so offsets stay valid. */
    /* VP_W_ONE=1: keep the guest transform but force the clip-space w to 1.
     * Different from VP_BYPASS, which replaces the whole position: this tests
     * only the hypothesis that w is wrong. This title's VP ends
     *   { float4 _v = (float4)((vp_c[467]).xxxx); o[0].w = _v.w; }
     * with c467 = (-1, 1, 0, 0), so w = -1 and the clipper discards every
     * vertex. Patched in place, space-padded so offsets stay valid. */
    if (getenv("VP_W_ONE")) {
        static const char anchor[] = "o[0].w = _v.w;";
        static const char repl[]   = "o[0].w = 1.0;";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (getenv("VP_BYPASS")) {
        static const char anchor[] =
            "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
        static const char repl[] = "Out.pos = float4(v[0].xy * 0.5, 0.5, 1.0);";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    /* VS_PASSTHROUGH=1: same-length patch as the base pipeline above, on
     * the per-draw program (zero behavior change when the flag is off). */
    if (getenv("VS_PASSTHROUGH")) {
        char* rp = strstr(hlsl, "float4 _p = o[0];");
        if (rp) { memcpy(rp, "float4 _p = v[0];", 17);
                  { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                      fprintf(stderr, "[VSTPASS] vp2 fp=0x%08X hash=0x%08X%c",
                              st->shader_program, hash, 10); } }
    }
    ID3DBlob* vb = NULL; ID3DBlob* e = NULL;
    HRESULT hr = sc_compile(hlsl, strlen(hlsl), "guest_vp2", "vs_5_0", &vb, &e);
    if (e) e->lpVtbl->Release(e);
    if (FAILED(hr) || !vb) {
        static int _e=0; if (PS3_LOG_FIRST(_e, 4)) printf("[VP] per-draw VS compile FAIL (hash=0x%08X)\n", hash);
        return -1;
    }
    rp_drain(&s_rp);   /* VP cache insert/evict: the consumer reads vp_vs[] (Round 5 drain point) */
    int slot;
    if (s_d3d.vp_vs_n < VP_VS_CACHE) slot = s_d3d.vp_vs_n++;
    else {  /* evict slot 0 (shifts every index: see VP_VS_CACHE) */
        s_hud_vs_evict++;
        if (s_d3d.vp_vs[0].vs) s_d3d.vp_vs[0].vs->lpVtbl->Release(s_d3d.vp_vs[0].vs);
        memmove(&s_d3d.vp_vs[0], &s_d3d.vp_vs[1], sizeof(VPVSEntry)*(VP_VS_CACHE-1));
        slot = VP_VS_CACHE - 1;
    }
    s_d3d.vp_vs[slot].hash = hash;
    s_d3d.vp_vs[slot].vs   = vb;
    s_d3d.vp_vs[slot].uses_c03 =
        (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    s_d3d.vp_vs[slot].const_n = rsx_vp_const_slots_needed(hlsl);   /* Round 39 VP_CONST_RUNS */
    s_d3d.vp_vs[slot].vs_dxbc_key = sc_key_of("vs_5_0", hlsl, strlen(hlsl));   /* Round 42 */
    { static int _n=0; if (PS3_LOG_FIRST(_n, 6)) printf("[VP] per-draw VS cached (hash=0x%08X, %d instrs, slot %d)\n", hash, ni, slot); }
    /* Build the base VP pipeline here if it does not exist yet. render_frame's
     * trigger reads CUR_RST, which by frame end no longer has
     * the microcode -- so for a title that only ever compiles per-draw VS the
     * base pipeline was never built, s_d3d.vp_ready stayed 0, and the VP draw
     * pass it gates dropped every recorded is_vp draw. Here we are at RECORD
     * time with a live state that definitely has microcode. */
    if (!s_d3d.vp_ready && st && st->vp_ucode_bytes >= 16) {
        const rsx_state* prev = CUR_RST;
        CUR_RST = st;
        rp_drain(&s_rp);   /* compile_vp writes vp_ready/vp_root_sig the consumer reads */
        compile_vp();
        CUR_RST = prev;
    }
    return slot;
}

/* --- Guest blend state -> packed PSO key ----------------------------------
 * RSX blend factors/equation carry GL enums; each SFACTOR/DFACTOR/EQUATION
 * word packs (alpha<<16)|colour. The key packs D3D12 enums so the PSO cache
 * distinguishes real blend modes: bit0 enable, [5:1] srcC, [10:6] dstC,
 * [15:11] srcA, [20:16] dstA, [23:21] opC, [26:24] opA. DeferredShading's
 * light accumulation is additive (ONE,ONE) -- the old hardcoded straight-
 * alpha PSO turned each light pass into a screen-blanking flash. */
static u8 gl_blend_factor_d3d(u32 f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return is_alpha ? D3D12_BLEND_SRC_ALPHA     : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? D3D12_BLEND_DEST_ALPHA     : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_COLOR   */
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_ALPHA ~ */
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static u8 gl_blend_op_d3d(u32 e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;   /* 0x8006 FUNC_ADD / unset */
    }
}
/* Pack the guest's face-culling state for the PSO key.
 * bit0 = cull enabled, bit1 = cull FRONT (else BACK), bit2 = front face is CCW.
 * RSX/GL enums: CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408;
 * FRONT_FACE CW=0x0900 CCW=0x0901. rsx_commands seeds cull_face/front_face with
 * plain 1/0 before any register arrives, so treat those defaults as BACK/CW. */
static u32 rsx_cull_key(const rsx_state* st)
{
    if (!st) return 0;
    /* The front face counts with culling off too: two-sided stencil picks its
     * front and back state by it (shadow volumes are drawn unculled). */
    u32 k = st->front_face == 0x0901u ? 4u : 0u;                        /* CCW */
    if (!st->cull_face_enable) return k;
    k |= 1u;
    if (st->cull_face == 0x0404u || st->cull_face == 0x0408u) k |= 2u;  /* FRONT */
    return k;
}

/* NV4097 texture wrap mode -> D3D12. */
static D3D12_TEXTURE_ADDRESS_MODE rsx_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;    /* CLAMP_TO_EDGE, CLAMP */
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;            /* 1 = WRAP */
    }
}

/* Sampler from the guest's TEXTURE_ADDRESS (wrap S [3:0], T [11:8], R [19:16]),
 * TEXTURE_FILTER (LOD bias [12:0] signed x/256, min [18:16], mag [26:24]) and
 * TEXTURE_CONTROL0 (max anisotropy [6:4]) and BORDER_COLOR (ARGB). */
/* des.ini DES_ANISO: 1, 4, 8 or 16 overrides the guest's TEXTURE_CONTROL0
 * anisotropy on MIPMAPPED samplers only (rsx_sampler_policy.h). Single-level 2D
 * samplers keep the guest's request: aniso there draws 1-px seams at quad borders.
 * Refreshed by rsx_d3d12_on_game_launch() after des.ini; seeded from the env on first use. */
static int s_des_aniso = 0;
static int s_des_aniso_seeded = 0;
static void des_aniso_refresh(void)
{
    const char* e = getenv("DES_ANISO");
    const int n = e ? atoi(e) : 0;
    s_des_aniso = (n == 1 || n == 4 || n == 8 || n == 16) ? n : 0;
    s_des_aniso_seeded = 1;
}
static int des_aniso_override(void)
{
    if (!s_des_aniso_seeded) des_aniso_refresh();
    return s_des_aniso;
}
static void rsx_sampler_desc(const u32 k[4], D3D12_SAMPLER_DESC* s)
{
    const u32 addr = k[0], filter = k[1], ctrl0 = k[2], border = k[3];
    const RsxSamplerPlan pl = rsx_sampler_plan(filter, ctrl0,
                                               rsx_sampler_des_aniso_for(k[0], (unsigned)des_aniso_override()));
    memset(s, 0, sizeof *s);
    if (pl.use_aniso) {
        s->Filter = D3D12_FILTER_ANISOTROPIC;
        s->MaxAnisotropy = pl.max_aniso;
    } else {
        s->Filter = (D3D12_FILTER)((pl.min_lin << 4) | (pl.mag_lin << 2) | pl.mip_lin);
        s->MaxAnisotropy = 1;
    }
    s->AddressU = rsx_wrap(addr);
    s->AddressV = rsx_wrap(addr >> 8);
    s->AddressW = rsx_wrap(addr >> 16);
    if (k[0] & RSX_SAMPLER_KEY_CLAMP2D) {   /* 2D quad, single level, magnified: no far-edge texels */
        if (s->AddressU == D3D12_TEXTURE_ADDRESS_MODE_WRAP) s->AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        if (s->AddressV == D3D12_TEXTURE_ADDRESS_MODE_WRAP) s->AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
    int bias = (int)(filter & 0x1FFFu);
    if (bias & 0x1000) bias -= 0x2000;
    s->MipLODBias = (float)bias / 256.0f;
    s->ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s->BorderColor[0] = (float)((border >> 16) & 0xFFu) / 255.0f;
    s->BorderColor[1] = (float)((border >> 8) & 0xFFu) / 255.0f;
    s->BorderColor[2] = (float)(border & 0xFFu) / 255.0f;
    s->BorderColor[3] = (float)(border >> 24) / 255.0f;
    s->MinLOD = 0.0f;
    s->MaxLOD = D3D12_FLOAT32_MAX;
}

/* Round 29B: write one slot (16 heap entries) from the CPU sampler array. Entry u gets samp_descs[sid[u]]. */
static void samp_slot_write(u32 slot, const uint16_t sid[RSX_SAMP_TBL_UNITS])
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.samp_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &h);
    for (u32 u = 0; u < RSX_SAMP_TBL_UNITS; u++) {
        D3D12_CPU_DESCRIPTOR_HANDLE e = h;
        e.ptr += (SIZE_T)(slot * RSX_SAMP_TBL_UNITS + u) * s_d3d.samp_inc;
        s_d3d.device->lpVtbl->CreateSampler(s_d3d.device, &s_d3d.samp_descs[sid[u]], e);
    }
}

/* Descriptors 0 and 1 of the CPU array: what the four static samplers were, for units the
 * guest gave no state (s0 point/clamp for the dbgfont atlas, else linear/wrap). Slot 0 of the table is
 * the default table, so it is written here too. */
static void vp_sampler_defaults(void)
{
    D3D12_SAMPLER_DESC s = {0};
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxAnisotropy = 1; s.MaxLOD = D3D12_FLOAT32_MAX;
    s_d3d.samp_descs[0] = s;
    s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    s_d3d.samp_descs[1] = s;
    s_d3d.samp_n = 2;
    rsx_samp_tbl_init(&s_samp_tbl);
    samp_slot_write(0, s_samp_tbl.slot[0].sid);
}

/* The descriptor index for a draw's unit: one per distinct guest state, made
 * on first use. A full heap falls back to the defaults. */
static int vp_sampler(const D3D12DrawRecord* dr, int u)
{
    if (!dr->tex[u].set) return u == 0 ? 0 : 1;
    u32 k0 = dr->tex[u].addr & 0x000F0F0Fu;
    /* 2D screen-space draw (see rsx_sprite2d_draw): quads, plus small backbuffer draws without a depth test. */
    const unsigned multi_rt = (dr->rt_mrt[0] | dr->rt_mrt[1] | dr->rt_mrt[2]) != 0u || dr->no_color;
    const unsigned spr2d = rsx_sprite2d_draw(dr->quad2d, dr->vertex_count, dr->zs_key, multi_rt);
    if (spr2d && dr->tex[u].dim == 2u && !dr->tex[u].cube) k0 |= RSX_SAMPLER_KEY_SPRITE2D;
    if (rsx_sampler_quad2d_clamp(spr2d, dr->tex[u].dim, dr->tex[u].cube, d3d12_res_scale()))
        k0 |= RSX_SAMPLER_KEY_CLAMP2D;
    const u32 k[4] = { k0, dr->tex[u].filter & 0x07071FFFu,
                       dr->tex[u].ctrl0 & 0x70u, dr->tex[u].border };
    for (u32 i = 2; i < s_d3d.samp_n; i++)
        if (!memcmp(s_d3d.samp_key[i], k, sizeof k)) return (int)i;
    if (s_d3d.samp_n >= RSX_SAMP_DESC_MAX) { s_hud_samp_full++; return u == 0 ? 0 : 1; }
    const u32 i = s_d3d.samp_n++;
    memcpy(s_d3d.samp_key[i], k, sizeof k);
    rsx_sampler_desc(k, &s_d3d.samp_descs[i]);
    return (int)i;
}

/* NV4097 stencil op (GL enum) -> D3D12_STENCIL_OP - 1. */
static u32 rsx_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return 1;   /* ZERO      */
    case 0x1E01: return 2;   /* REPLACE   */
    case 0x1E02: return 3;   /* INCR (saturating) */
    case 0x1E03: return 4;   /* DECR (saturating) */
    case 0x150A: return 5;   /* INVERT    */
    case 0x8507: return 6;   /* INCR_WRAP */
    case 0x8508: return 7;   /* DECR_WRAP */
    default:     return 0;   /* KEEP      */
    }
}

/* Guest depth/stencil state, packed as a PSO key. Comparison functions are
 * GL enums 0x200 NEVER .. 0x207 ALWAYS, so the low three bits are D3D12's
 * D3D12_COMPARISON_FUNC - 1. Fields that cannot matter are left zero (no
 * depth state with the test off, no stencil state with the test off), so the
 * same pipeline is not built twice.
 *   bit 0 depth test, 1 depth write, 2-4 depth func,
 *   5 stencil test, 6-8 front func, 9-17 front fail/zfail/zpass,
 *   18-20 back func, 21-29 back fail/zfail/zpass, 32-39 read mask, 40-47 write mask */
static u64 rsx_zs_key(const rsx_state* st)
{
    if (!st) return 0;
    u64 k = 0;
    if (st->depth_test_enable) {
        k |= 1u;
        if (st->depth_mask) k |= 2u;
        k |= (u64)(st->depth_func & 7u) << 2;
    }
    if (st->stencil_test_enable) {
        const int two = st->two_sided_stencil;
        k |= 1u << 5;
        k |= (u64)(st->stencil_func & 7u) << 6;
        k |= (u64)rsx_stencil_op(st->stencil_op_fail) << 9;
        k |= (u64)rsx_stencil_op(st->stencil_op_zfail) << 12;
        k |= (u64)rsx_stencil_op(st->stencil_op_zpass) << 15;
        k |= (u64)((two ? st->back_stencil_func : st->stencil_func) & 7u) << 18;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_fail : st->stencil_op_fail) << 21;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_zfail : st->stencil_op_zfail) << 24;
        k |= (u64)rsx_stencil_op(two ? st->back_stencil_op_zpass : st->stencil_op_zpass) << 27;
        k |= (u64)(st->stencil_mask & 0xFFu) << 32;
        k |= (u64)(st->stencil_write_mask & 0xFFu) << 40;
    }
    return k;
}

static u32 rsx_blend_key(const rsx_state* st, int enable)
{
    { static int _bd = -1; if (_bd < 0) _bd = getenv("BLENDDBG") ? 1 : 0;
      if (_bd) { static u32 seen[32]; static int ns=0;
        u32 sk = (enable?0x80000000u:0u) | (st ? (st->blend_sfactor & 0xFFFFu) : 0u);
        int f=0; for (int k2=0;k2<ns;k2++) if (seen[k2]==sk) f=1;
        if (!f && ns<32) { seen[ns++]=sk;
            fprintf(stderr, "[BLEND] enable=%d sfactor=0x%X dfactor=0x%X%c", enable,
                    st?st->blend_sfactor:0, st?st->blend_dfactor:0, 10); } } }
    if (!enable) return 0;
    /* Factors never programmed: keep the legacy straight-alpha behaviour
     * (dbgfont-style text enables blending without setting factors). */
    if (!st || (st->blend_sfactor == 0 && st->blend_dfactor == 0))
        return 1u
             | ((u32)D3D12_BLEND_SRC_ALPHA     << 1)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 6)
             | ((u32)D3D12_BLEND_ONE           << 11)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 16)
             | ((u32)D3D12_BLEND_OP_ADD << 21) | ((u32)D3D12_BLEND_OP_ADD << 24);
    return 1u
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor,       0) << 1)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor,       0) << 6)
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor >> 16, 1) << 11)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor >> 16, 1) << 16)
         | ((u32)gl_blend_op_d3d(st->blend_equation)       << 21)
         | ((u32)gl_blend_op_d3d(st->blend_equation >> 16) << 24);
}

/* Bound colour target count for a draw record: 1 (target A) + the contiguous
 * prefix of MRT B/C/D offsets. */
static int dr_num_rts(const D3D12DrawRecord* dr)
{
    if (dr->no_color) return 0;
    int n = 1;
    while (n < 4 && dr->rt_mrt[n - 1]) n++;
    return n;
}

/* Replace every occurrence of `find` with `repl` inside a NUL-terminated buffer,
 * shifting the tail. Used to retarget generated HLSL (2D sampler -> cube). */
static void hlsl_replace_all(char* buf, size_t cap, const char* find, const char* repl)
{
    size_t fl = strlen(find), rl = strlen(repl);
    if (!fl) return;
    char* at = buf;
    while ((at = strstr(at, find)) != NULL) {
        size_t used = strlen(buf) + 1;
        if (used + rl - fl > cap) return;
        memmove(at + rl, at + fl, used - (size_t)(at - buf) - fl);
        memcpy(at, repl, rl);
        at += rl;
    }
}

/* Which of a draw's texture units are cube textures, as a 4-bit mask. */
static u32 dr_cube_mask(const D3D12DrawRecord* dr)
{
    /* ON by default (RSX_CUBE_TEX=0 to disable). This was off while the cube path
     * cost 2262 PSO misses per 20 frames and 0.38 fps -- both caused by inline
     * fragment-program constants baking into the shader source. With those
     * constants hoisted into b1 the cube path costs 0 PSO misses, and with the
     * per-face stride fixed (each face is a whole mip pyramid, not one mip-0
     * image) all six faces decode as clean environment art. */
    static int en = -1;
    if (en < 0) { const char* e = getenv("RSX_CUBE_TEX"); en = e ? atoi(e) : 1; }
    if (!en) return 0;
    u32 m = 0;
    for (int u = 0; u < 16; u++) if (dr->tex[u].set && dr->tex[u].cube) m |= 1u << u;
    return m;
}

/* FP_FORCE, value-aware (0/off = none; "all" = every guest fragment program;
 * anything else -- "1", "3d" -- = 3D world draws only). The forced pipeline is
 * a separate PSO-cache entry keyed by `force`, so one program can paint menus
 * with its real colours while its world draws come out magenta: quad/line and
 * depth-test-off draws never request the forced variant, so title, menus and
 * HUD stay navigable while the 3D world turns magenta. */
static int fp_force_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("FP_FORCE");
        if (!e || !*e || (e[0] == '0' && !e[1])) m = 0;
        else m = (strcmp(e, "all") == 0) ? 2 : 1;
    }
    return m;
}
static int fp_force_want(const D3D12DrawRecord* dr)
{
    int m = fp_force_mode();
    if (!m || !dr || dr->is_clear || !dr->fp_addr) return 0;
    if (m == 2) return 1;
    /* 3D only: triangle-family primitive AND depth testing on. */
    if (dr->src_prim != RSX_PRIMITIVE_TRIANGLES &&
        dr->src_prim != RSX_PRIMITIVE_TRIANGLE_STRIP &&
        dr->src_prim != RSX_PRIMITIVE_TRIANGLE_FAN) return 0;
    if (!(dr->zs_key & 1u)) return 0;
    return 1;
}

/* DES_ASYNC_PSO: a MISS hands CreateGraphicsPipelineState to a worker thread.
 * The entry is stored at once with pso == NULL and job == ticket, so the draw
 * that missed (and any draw with the same key before the worker finishes)
 * gets NULL -- the same "skip this draw" the callers already take for a
 * failed program. The worker fills in pso when it is ready. Default ON under
 * PS3RECOMP_UWP; DES_ASYNC_PSO=0 restores the synchronous create.
 * Shared state (vp_fp[], the job list) is touched only under s_vpfp_lock. */
typedef enum { APSO_JOB_FP = 0, APSO_JOB_PREWARM = 1 } ApsoJobKind;   /* Round 42 */

typedef struct AsyncPsoJob {
    u32 ticket;
    u32 fp_addr;
    int kind;            /* ApsoJobKind */
    int recipe_on;       /* FP job: record the recipe once the PSO exists */
    RsxPsoRecipe rec;    /* FP: the recipe; PREWARM: what to recreate (the blobs are loaded by key on the worker) */
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;   /* PS is filled in by the worker after sc_compile */
    D3D12_INPUT_ELEMENT_DESC il[16];
    ID3DBlob* vsb;      /* AddRef'd: the VP vertex-shader cache may drop it (FP jobs) */
    char* hlsl;         /* owned: the finished guest FP source (Round 28: sc_compile runs on the worker) */
    size_t hlsl_len;
    struct AsyncPsoJob* next;
} AsyncPsoJob;

/* Counters for the [APSO] summary line (interlocked: render thread and worker both touch them). */
static LONG s_apso_submitted = 0, s_apso_done = 0, s_apso_compile_fail = 0;

static SRWLOCK s_vpfp_lock;
static CONDITION_VARIABLE s_apso_cv;
static CONDITION_VARIABLE s_apso_done_cv;   /* Round 42: woken whenever a guest-FP job completes */
static AsyncPsoJob* s_apso_head;
static AsyncPsoJob* s_apso_tail;
static u32 s_apso_ticket_next = 1;
static int s_apso_on = -1;          /* -1 unread, 0 sync, 1 async */
static int s_apso_started;
static int s_apso_quit;
static int s_apso_inflight;         /* Round 42: guest-FP jobs queued or compiling (under s_vpfp_lock) */
#define APSO_MAX_WORKERS 4
static HANDLE s_apso_threads[APSO_MAX_WORKERS];
static int s_apso_nthreads;

static int apso_enabled(void)
{
    if (s_apso_on < 0) {
        const char* e = getenv("DES_ASYNC_PSO");
#ifdef PS3RECOMP_UWP
        s_apso_on = e ? (atoi(e) != 0) : 1;
#else
        s_apso_on = e ? (atoi(e) != 0) : 0;
#endif
    }
    return s_apso_on;
}

static u32 s_vpfp_mut;   /* defined with its initialiser below; the worker bumps it on publish */

/* Round 42: DES_APSO_WORKERS, worker threads for guest-FP compiles and recipe prewarm (default 3, clamp 1..4). */
static int apso_worker_count(void)
{
    static int n = -1;
    if (n < 0) {
        const char* e = getenv("DES_APSO_WORKERS");
        int v = e ? atoi(e) : 3;
        n = v < 1 ? 1 : (v > APSO_MAX_WORKERS ? APSO_MAX_WORKERS : v);
    }
    return n;
}

/* Round 42: DES_APSO_WAIT_MS, how long a frame waits for guest-FP PSOs still compiling before execute (default 8, clamp 0..50). */
static u32 apso_wait_budget_ms(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("DES_APSO_WAIT_MS");
        int x = e ? atoi(e) : 8;
        v = x < 0 ? 0 : (x > 50 ? 50 : x);
    }
    return (u32)v;
}

/* ---- Round 42: guest-FP recipes ----------------------------------------------------------------------------
 * A recipe is what a guest-FP PSO depends on: the two shader keys plus the descriptor fields. The table maps it to
 * the PSO (the table holds its own reference). New recipes are appended to <cache>/pso_recipes.bin so the next run
 * can recreate them before the first frame. Everything here is under s_vpfp_lock. */
#define RPSO_SLOTS 4096u   /* open addressing; the cap on recipes is RSX_PSO_RECIPE_CAP (2048) */
typedef struct { RsxPsoRecipe r; ID3D12PipelineState* pso; int used; } RecipeSlot;
static RecipeSlot s_recipes[RPSO_SLOTS];
static u32 s_recipe_n;
static char s_recipe_dir[512];
static int s_recipe_dir_set;
static u32 s_pw_total, s_pw_created, s_pw_done;   /* prewarm progress (under s_vpfp_lock) */
static double s_pw_t0;

static RecipeSlot* recipe_slot_locked(const RsxPsoRecipe* r)
{
    const u32 h = (u32)(rsx_pso_recipe_hash(r) & (RPSO_SLOTS - 1u));
    for (u32 i = 0; i < RPSO_SLOTS; i++) {
        RecipeSlot* sl = &s_recipes[(h + i) & (RPSO_SLOTS - 1u)];
        if (!sl->used || rsx_pso_recipe_eq(&sl->r, r)) return sl;
    }
    return NULL;
}

static void recipe_file_path(char* out, size_t cap)
{
    snprintf(out, cap, "%s\\pso_recipes.bin", s_recipe_dir);
}

static void recipe_file_append_locked(const RsxPsoRecipe* r)
{
    if (!s_recipe_dir_set) return;
    char path[640];
    recipe_file_path(path, sizeof path);
    FILE* f = fopen(path, "ab");
    if (!f) return;
    uint8_t rec[RSX_PSO_RECIPE_BYTES];
    rsx_pso_recipe_encode(r, rec);
    fwrite(rec, 1, sizeof rec, f);
    fclose(f);
}

/* Startup only, when the file held corrupt or truncated records: rewrite it from the valid recipes (temp file and
 * MoveFileEx, as sc_save does) so later appends start on a record boundary. */
static void recipe_file_rewrite(const RsxPsoRecipe* list, u32 n)
{
    char path[640], tmp[660];
    recipe_file_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    int ok = 1;
    for (u32 i = 0; i < n && ok; i++) {
        uint8_t rec[RSX_PSO_RECIPE_BYTES];
        rsx_pso_recipe_encode(&list[i], rec);
        ok = fwrite(rec, 1, sizeof rec, f) == sizeof rec;
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) remove(tmp);
}

/* A recipe read from the file: known, but not appended again. */
static void recipe_known_locked(const RsxPsoRecipe* r)
{
    RecipeSlot* sl = recipe_slot_locked(r);
    if (!sl || sl->used || s_recipe_n >= RSX_PSO_RECIPE_CAP) return;
    sl->used = 1; sl->r = *r; sl->pso = NULL; s_recipe_n++;
}

/* A recipe the render thread or a worker just built. First sight appends it to the file. The table takes its own
 * reference on pso (when the slot has none yet); the caller keeps the reference it already owns. */
static void recipe_record_locked(const RsxPsoRecipe* r, ID3D12PipelineState* pso)
{
    RecipeSlot* sl = recipe_slot_locked(r);
    if (!sl) return;
    if (!sl->used) {
        if (s_recipe_n >= RSX_PSO_RECIPE_CAP) return;
        sl->used = 1; sl->r = *r; sl->pso = NULL; s_recipe_n++;
        recipe_file_append_locked(r);
    }
    if (pso && !sl->pso) { pso->lpVtbl->AddRef(pso); sl->pso = pso; }
}

/* Returns the recipe's PSO with a new reference, or NULL. Works under either lock mode. */
static ID3D12PipelineState* recipe_lookup_addref_locked(const RsxPsoRecipe* r)
{
    RecipeSlot* sl = recipe_slot_locked(r);
    if (!sl || !sl->used || !sl->pso) return NULL;
    sl->pso->lpVtbl->AddRef(sl->pso);
    return sl->pso;
}

static void recipe_table_release_locked(void)
{
    for (u32 i = 0; i < RPSO_SLOTS; i++) {
        if (s_recipes[i].pso) s_recipes[i].pso->lpVtbl->Release(s_recipes[i].pso);
        s_recipes[i].pso = NULL;
        s_recipes[i].used = 0;
    }
    s_recipe_n = 0;
}

/* The descriptor of a guest-FP PSO, from the recipe fields alone. The draw path and the prewarm both build their
 * PSOs here, so a recreated pipeline is the one a draw would have built. Called with pdp->VS/PS already set. */
static void vp_fp_fill_pd(D3D12_GRAPHICS_PIPELINE_STATE_DESC* pdp, D3D12_INPUT_ELEMENT_DESC* il,
                          const RsxPsoRecipe* rp)
{
    const u32 vbkt = rp->vbkt, blend = rp->blend, cull = rp->cull, cmask = rp->cmask;
    const int nrt = rp->nrt;
    const DXGI_FORMAT rtfmt = (DXGI_FORMAT)rp->rtfmt;
    const u64 zs = rp->zs, po_key = rp->po;
    for (int _i = 0; _i < 16; _i++) {
        il[_i].SemanticName = "ATTR"; il[_i].SemanticIndex = _i;
        il[_i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; il[_i].InputSlot = 0;
        il[_i].AlignedByteOffset = (UINT)(_i * 16);
        il[_i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_i].InstanceDataStepRate = 0;
    }
    pdp->InputLayout.pInputElementDescs = il; pdp->InputLayout.NumElements = rsx_vtx_slots(vbkt);   /* Round 30 */
    pdp->RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    /* Guest face culling. CULL_OFF=1 forces double-sided, the old
     * unconditional behaviour -- geometry that vanishes under culling is a
     * winding/front-face problem, not a missing draw. */
    { static int _co = -1; if (_co < 0) _co = getenv("CULL_OFF") ? 1 : 0;
      pdp->RasterizerState.CullMode = (!_co && (cull & 1u))
          ? ((cull & 2u) ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK)
          : D3D12_CULL_MODE_NONE;
      /* Front-face sense, proven on Xbox (6bb058c: without CULL_OFF the
       * corridor's side walls AND floor vanish together; CULL_OFF restores
       * them -- a global winding mirror, not per-primitive damage). The VP
       * epilogue hands D3D an UNFLIPPED NDC (vp_posscale y = +1, positive
       * viewport height: NDC +1 = screen top), so screen-space winding is
       * the MIRROR of the guest's y-up authored winding: a face the game
       * winds CCW arrives CW on screen, so D3D must be told front = CW
       * (FrontCounterClockwise = FALSE) for a guest front_face of CCW.
       * rsx_live_draw.c:1680 takes the sense STRAIGHT only because its
       * epilogue Y-negates ("mirrors winding" -- same result, other sign);
       * RPCS3 evaluates facing in its y-up window behind a y-negating
       * viewport, likewise equivalent. CULL_FLIP=1 restores the old
       * inverted sense for A/B. */
      static int _cfl = -1; if (_cfl < 0) _cfl = getenv("CULL_FLIP") ? 1 : 0;
      pdp->RasterizerState.FrontCounterClockwise =
          (((cull & 4u) ? 1 : 0) ^ _cfl) ? FALSE : TRUE; }
    /* Polygon offset -> rasterizer (shadow acne / coplanar decal z-fight).
     * D3D12's integer DepthBias counts the depth format's own smallest
     * resolvable step -- the same unit RSX/GCM bias is written in (Z24), so
     * the guest's units cast straight across; the factor becomes
     * SlopeScaledDepthBias as a full float (no quantisation, unlike packing
     * into a narrow key). po_key==0 = the topology's enable was off: both
     * fields keep their zero-init = offset disabled, byte-identical PSO.
     * NaN terms read0, matching the draw engine (rsx_draw_engine.c:4853). */
    if (po_key) {
        u32 _fw = (u32)(po_key >> 32), _bw = (u32)po_key;
        float _f, _b;
        memcpy(&_f, &_fw, sizeof _f);
        memcpy(&_b, &_bw, sizeof _b);
        if (_f != _f) _f = 0.0f;
        if (_b != _b) _b = 0.0f;
        pdp->RasterizerState.DepthBias = (INT)_b;
        pdp->RasterizerState.SlopeScaledDepthBias = _f;
    }
    /* Blend per the guest's packed key (see rsx_blend_key): dbgfont text needs
     * straight alpha; demosaic's effect passes blend OFF; DeferredShading's
     * light accumulation is additive ONE,ONE. */
    pdp->BlendState.RenderTarget[0].BlendEnable    = (blend & 1) ? TRUE : FALSE;
    pdp->BlendState.RenderTarget[0].SrcBlend       = (blend & 1) ? (D3D12_BLEND)((blend >> 1)  & 0x1F) : D3D12_BLEND_ONE;
    pdp->BlendState.RenderTarget[0].DestBlend      = (blend & 1) ? (D3D12_BLEND)((blend >> 6)  & 0x1F) : D3D12_BLEND_ZERO;
    pdp->BlendState.RenderTarget[0].BlendOp        = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 21) & 0x7) : D3D12_BLEND_OP_ADD;
    pdp->BlendState.RenderTarget[0].SrcBlendAlpha  = (blend & 1) ? (D3D12_BLEND)((blend >> 11) & 0x1F) : D3D12_BLEND_ONE;
    pdp->BlendState.RenderTarget[0].DestBlendAlpha = (blend & 1) ? (D3D12_BLEND)((blend >> 16) & 0x1F) : D3D12_BLEND_ZERO;
    pdp->BlendState.RenderTarget[0].BlendOpAlpha   = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 24) & 0x7) : D3D12_BLEND_OP_ADD;
    pdp->BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pdp->SampleMask = UINT_MAX;
    pdp->PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pdp->NumRenderTargets = (UINT)nrt;
    for (int _r = 0; _r < nrt; _r++) {
        pdp->RTVFormats[_r] = rtfmt;
        /* Zero-init leaves RenderTargetWriteMask 0 on secondary targets --
         * every MRT-B write would be masked off. Mirror RT0's blend state. */
        pdp->BlendState.RenderTarget[_r] = pdp->BlendState.RenderTarget[0];
    }
    for (int _r = 0; _r < nrt; _r++)
        pdp->BlendState.RenderTarget[_r].RenderTargetWriteMask = (UINT8)(cmask & 0xF);
    pdp->DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Guest depth/stencil state (rsx_zs_key). This was a fixed LESS_EQUAL
     * depth test with writes and no stencil, whatever the title set: God of
     * War HD's stencil shadow volumes then marked nothing and its shadow pass,
     * a full-screen reverse-subtract quad meant only for the marked pixels,
     * darkened the whole frame. */
    {
        D3D12_DEPTH_STENCIL_DESC* ds = &pdp->DepthStencilState;
        ds->DepthEnable    = (zs & 1u) ? TRUE : FALSE;
        ds->DepthWriteMask = (zs & 2u) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        ds->DepthFunc      = (D3D12_COMPARISON_FUNC)(((zs >> 2) & 7u) + 1u);
        ds->StencilEnable  = (zs & (1u << 5)) ? TRUE : FALSE;
        ds->StencilReadMask  = (UINT8)(zs >> 32);
        ds->StencilWriteMask = (UINT8)(zs >> 40);
        ds->FrontFace.StencilFunc        = (D3D12_COMPARISON_FUNC)(((zs >> 6) & 7u) + 1u);
        ds->FrontFace.StencilFailOp      = (D3D12_STENCIL_OP)(((zs >> 9) & 7u) + 1u);
        ds->FrontFace.StencilDepthFailOp = (D3D12_STENCIL_OP)(((zs >> 12) & 7u) + 1u);
        ds->FrontFace.StencilPassOp      = (D3D12_STENCIL_OP)(((zs >> 15) & 7u) + 1u);
        ds->BackFace.StencilFunc         = (D3D12_COMPARISON_FUNC)(((zs >> 18) & 7u) + 1u);
        ds->BackFace.StencilFailOp       = (D3D12_STENCIL_OP)(((zs >> 21) & 7u) + 1u);
        ds->BackFace.StencilDepthFailOp  = (D3D12_STENCIL_OP)(((zs >> 24) & 7u) + 1u);
        ds->BackFace.StencilPassOp       = (D3D12_STENCIL_OP)(((zs >> 27) & 7u) + 1u);
    }
    /* DEPTH_OFF=1: drop the depth test for guest-FP draws, so submission order
     * alone decides what is on top. Paired with DRAW_LAST_TEX this puts one
     * object in front of everything and answers "is it merely occluded?" --
     * which reordering alone cannot, because a relocated draw still fails the
     * depth test against whatever is already in the buffer. Diagnostic. */
    { static int doff = -1;
      if (doff < 0) { const char* e = getenv("DEPTH_OFF"); doff = e ? atoi(e) : 0; }
      if (doff) { pdp->DepthStencilState.DepthEnable = FALSE;
                  pdp->DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } }
    pdp->SampleDesc.Count = 1;
}


/* One prewarm job: load both DXBC blobs by key, build the descriptor, create the PSO. The table takes the PSO;
 * a failed load or create leaves the recipe known but without a PSO (the draw path then compiles as before). */
static void apso_run_prewarm(AsyncPsoJob* j)
{
    char path[640];
    ID3DBlob* vsb = NULL; ID3DBlob* psb = NULL;
    if (sc_path_for_key(path, sizeof path, s_recipe_dir, j->rec.vs_key))
        vsb = sc_load(path, j->rec.vs_key);
    if (sc_path_for_key(path, sizeof path, s_recipe_dir, j->rec.ps_key))
        psb = sc_load(path, j->rec.ps_key);
    ID3D12PipelineState* p = NULL;
    if (vsb && psb) {
        D3D12_INPUT_ELEMENT_DESC il[16];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
        memset(&pd, 0, sizeof pd);
        pd.pRootSignature = s_d3d.vp_root_sig;
        pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
        pd.VS.BytecodeLength  = vsb->lpVtbl->GetBufferSize(vsb);
        pd.PS.pShaderBytecode = psb->lpVtbl->GetBufferPointer(psb);
        pd.PS.BytecodeLength  = psb->lpVtbl->GetBufferSize(psb);
        vp_fp_fill_pd(&pd, il, &j->rec);
        if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&p)))
            p = NULL;
    }
    if (vsb) vsb->lpVtbl->Release(vsb);
    if (psb) psb->lpVtbl->Release(psb);
    AcquireSRWLockExclusive(&s_vpfp_lock);
    if (p) { recipe_record_locked(&j->rec, p); p->lpVtbl->Release(p); }   /* the table keeps its own reference */
    s_pw_done++;
    if (p) s_pw_created++;
    if (s_pw_done == s_pw_total)
        fprintf(stderr, "[PSO-PREWARM] recipes=%u created=%u ms=%.1f\n",
                (unsigned)s_pw_total, (unsigned)s_pw_created, (perf_now() - s_pw_t0) * 1000.0);
    ReleaseSRWLockExclusive(&s_vpfp_lock);
    free(j);
}

static DWORD WINAPI apso_worker(LPVOID arg)
{
    static LONG logged = 0, cfail = 0;
    (void)arg;
    for (;;) {
        AsyncPsoJob* j;
        AcquireSRWLockExclusive(&s_vpfp_lock);
        while (!s_apso_head && !s_apso_quit)
            SleepConditionVariableSRW(&s_apso_cv, &s_vpfp_lock, INFINITE, 0);
        if (s_apso_quit) { ReleaseSRWLockExclusive(&s_vpfp_lock); break; }
        j = s_apso_head;
        s_apso_head = j->next;
        if (!s_apso_head) s_apso_tail = NULL;
        ReleaseSRWLockExclusive(&s_vpfp_lock);

        if (j->kind == APSO_JOB_PREWARM) { apso_run_prewarm(j); continue; }

        ID3D12PipelineState* p = NULL;
        HRESULT hr = S_OK;
        int compile_ok = 1;
        if (j->hlsl) {
            /* sc_compile (disk cache, then D3DCompile) runs here, off the render thread. */
            ID3DBlob* pb = NULL; ID3DBlob* e = NULL;
            hr = sc_compile(j->hlsl, j->hlsl_len, "guest_fp", "ps_5_0", &pb, &e);
            free(j->hlsl);
            j->hlsl = NULL;
            if (FAILED(hr) || !pb) {
                compile_ok = 0;
                InterlockedIncrement(&s_apso_compile_fail);
                if (InterlockedIncrement(&cfail) <= 16) {
                    const char* msg = "?";
                    int ml = 0;
                    if (e) { msg = (const char*)e->lpVtbl->GetBufferPointer(e); ml = (int)e->lpVtbl->GetBufferSize(e); }
                    if (ml > 160) ml = 160;
                    fprintf(stderr, "[APSO] PS compile FAIL fp=0x%08X hr=0x%08lX: %.*s\n",
                            j->fp_addr, (unsigned long)hr, ml > 0 ? ml : 1, ml > 0 ? msg : "?");
                }
            } else {
                j->pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
                j->pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
            }
            if (e) e->lpVtbl->Release(e);
            if (compile_ok) {
                /* the blob must outlive CreateGraphicsPipelineState: released below */
                const double t0 = perf_now();
                hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                    s_d3d.device, &j->pd, &IID_ID3D12PipelineState, (void**)&p);
                const double ms = (perf_now() - t0) * 1000.0;
                if (FAILED(hr)) p = NULL;
                if ((FAILED(hr) || ms >= 20.0) && InterlockedIncrement(&logged) <= 64)
                    fprintf(stderr, "[PSO-ASYNC] fp=0x%08X create_ms=%.1f hr=0x%08lX\n",
                            j->fp_addr, ms, (unsigned long)hr);
            }
            if (pb) pb->lpVtbl->Release(pb);
        }
        j->vsb->lpVtbl->Release(j->vsb);
        InterlockedIncrement(&s_apso_done);

        AcquireSRWLockExclusive(&s_vpfp_lock);
        {   /* the entry may have been evicted meanwhile: then nobody wants p */
            int found = 0;
            if (p && j->recipe_on) recipe_record_locked(&j->rec, p);   /* Round 42: the table's own reference */
            for (int i = 0; i < s_d3d.vp_fp_n; i++) {
                if (s_d3d.vp_fp[i].job != j->ticket) continue;
                s_vpfp_mut++;            /* a pending NULL became a PSO: prepass results and memos must re-resolve */
                s_d3d.vp_fp[i].pso = p;
                s_d3d.vp_fp[i].job = 0;
                found = 1;
                break;
            }
            if (!found && p) p->lpVtbl->Release(p);
        }
        if (s_apso_inflight > 0) s_apso_inflight--;
        WakeAllConditionVariable(&s_apso_done_cv);   /* Round 42: apso_wait_frame may be waiting for this job */
        ReleaseSRWLockExclusive(&s_vpfp_lock);
        free(j);
    }
    return 0;
}

/* Called on the render thread before every lookup. Starts the worker pool once. */
/* Round 43: INIT_ONCE, not a flag. The shell thread (rsx_d3d12_start_pso_prewarm) and the render thread can both reach
 * here; the second caller waits until the lock and condition variables exist. */
static INIT_ONCE s_apso_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK apso_init_cb(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    s_apso_started = 1;
    InitializeSRWLock(&s_vpfp_lock);
    InitializeConditionVariable(&s_apso_cv);
    InitializeConditionVariable(&s_apso_done_cv);
    if (apso_enabled()) {
        /* Round 42: the workers run at NORMAL priority. The Round 29 BELOW_NORMAL demotion let a worker hold a lock
         * a NORMAL thread waited on (priority inversion); with three workers the compiles finish inside a frame. */
        const int want = apso_worker_count();
        for (int i = 0; i < want && s_apso_nthreads < APSO_MAX_WORKERS; i++) {
            HANDLE th = CreateThread(NULL, 0, apso_worker, NULL, 0, NULL);
            if (!th) break;
            s_apso_threads[s_apso_nthreads++] = th;
        }
        if (!s_apso_nthreads) s_apso_on = 0;   /* no thread: stay synchronous */
        fprintf(stderr, "[PSO-ASYNC] %d worker(s) %s\n", s_apso_nthreads,
                s_apso_nthreads ? "started" : "failed");
    }
    return TRUE;
}

static void apso_init_once(void)
{
    InitOnceExecuteOnce(&s_apso_once, apso_init_cb, NULL, NULL);
}

/* Enqueue under s_vpfp_lock. */
static void apso_enqueue_locked(AsyncPsoJob* j)
{
    j->next = NULL;
    if (s_apso_tail) s_apso_tail->next = j; else s_apso_head = j;
    s_apso_tail = j;
    if (j->kind == APSO_JOB_FP) s_apso_inflight++;
    WakeConditionVariable(&s_apso_cv);
}

/* Backend shutdown: stop the workers and wait for in-flight creates. Queued jobs are dropped (their blobs leak at
 * process exit, which is acceptable). Round 42: all workers are joined, and the recipe table lets go of its PSOs. */
static void apso_shutdown(void)
{
    if (s_apso_nthreads) {
        AcquireSRWLockExclusive(&s_vpfp_lock);
        s_apso_quit = 1;
        WakeAllConditionVariable(&s_apso_cv);
        ReleaseSRWLockExclusive(&s_vpfp_lock);
        for (int i = 0; i < s_apso_nthreads; i++) {
            WaitForSingleObject(s_apso_threads[i], INFINITE);
            CloseHandle(s_apso_threads[i]);
            s_apso_threads[i] = NULL;
        }
        s_apso_nthreads = 0;
    }
    /* The workers have stopped: jobs still queued were never compiled. Release what they own. */
    AcquireSRWLockExclusive(&s_vpfp_lock);
    AsyncPsoJob* j = s_apso_head;
    s_apso_head = NULL; s_apso_tail = NULL;
    s_apso_inflight = 0;
    recipe_table_release_locked();
    ReleaseSRWLockExclusive(&s_vpfp_lock);
    while (j) {
        AsyncPsoJob* next = j->next;
        if (j->vsb) j->vsb->lpVtbl->Release(j->vsb);
        free(j->hlsl);
        free(j);
        j = next;
    }
}

/* Round 42: at backend init, once vp_root_sig exists. Reads <DES_SHADER_CACHE_DIR>/pso_recipes.bin (at most
 * RSX_PSO_RECIPE_CAP recipes) and queues one prewarm job per recipe on the worker pool. The file is written from
 * now on, whether or not the prewarm runs. DES_PSO_PREWARM=0 turns the prewarm off (default on with a cache dir). */
static void pso_prewarm_body(const char* dir)
{
    snprintf(s_recipe_dir, sizeof s_recipe_dir, "%s", dir);
    s_recipe_dir_set = 1;
    const char* pe = getenv("DES_PSO_PREWARM");
    if (pe ? (atoi(pe) == 0) : 0) return;
    apso_init_once();
    if (!apso_enabled()) {
        fprintf(stderr, "[PSO-PREWARM] off: needs the worker pool (DES_ASYNC_PSO=0)\n");
        return;
    }
    char path[640];
    recipe_file_path(path, sizeof path);
    RsxPsoRecipe* list = (RsxPsoRecipe*)malloc(sizeof(RsxPsoRecipe) * RSX_PSO_RECIPE_CAP);
    uint8_t* buf = NULL;
    size_t len = 0, rej = 0;
    u32 n = 0;
    FILE* f = fopen(path, "rb");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
            const long sz = ftell(f);
            if (sz > 0 && fseek(f, 0, SEEK_SET) == 0) {
                buf = (uint8_t*)malloc((size_t)sz);
                if (buf && fread(buf, 1, (size_t)sz, f) == (size_t)sz) len = (size_t)sz;
                else { free(buf); buf = NULL; }
            }
        }
        fclose(f);
    }
    if (list && buf) n = (u32)rsx_pso_recipe_stream_load(buf, len, list, RSX_PSO_RECIPE_CAP, &rej);
    if (!list) { free(buf); return; }
    fprintf(stderr, "[PSO-PREWARM] file: %u recipe(s), %u rejected record(s)\n", (unsigned)n, (unsigned)rej);

    AcquireSRWLockExclusive(&s_vpfp_lock);
    if (rej) recipe_file_rewrite(list, n);
    u32 queued = 0;
    for (u32 i = 0; i < n; i++) {
        recipe_known_locked(&list[i]);
        AsyncPsoJob* j = (AsyncPsoJob*)calloc(1, sizeof *j);
        if (!j) continue;
        j->kind = APSO_JOB_PREWARM;
        j->rec = list[i];
        apso_enqueue_locked(j);
        queued++;
    }
    s_pw_total = queued; s_pw_created = 0; s_pw_done = 0; s_pw_t0 = perf_now();
    if (!queued)
        fprintf(stderr, "[PSO-PREWARM] recipes=0 created=0 ms=0.0\n");
    ReleaseSRWLockExclusive(&s_vpfp_lock);
    free(buf);
    free(list);
}

/* Round 43: latched entry. The body runs once, and only once BOTH vp_root_sig exists AND DES_SHADER_CACHE_DIR is set.
 * On UWP init_d3d12() runs before the shell sets the cache dir, so that early call is a no-op and stays unlatched
 * (the real call comes from rsx_d3d12_start_pso_prewarm() at launch, or lazily from compile_vp/vp_get_fp_pso_slow). */
static volatile LONG s_prewarm_latch;   /* 0 idle, 1 running, 2 done */
static void pso_prewarm_start(void)
{
    const char* dir = getenv("DES_SHADER_CACHE_DIR");
    if (!dir || !*dir || !s_d3d.vp_root_sig) return;
    if (InterlockedCompareExchange(&s_prewarm_latch, 1, 0) != 0) return;
    pso_prewarm_body(dir);
    InterlockedExchange(&s_prewarm_latch, 2);
}

/* C entry for the UWP shell: call once the cache dir is set (XboxShell::setup_filesystem_and_env). */
void rsx_d3d12_start_pso_prewarm(void);
void rsx_d3d12_start_pso_prewarm(void)
{
    pso_prewarm_start();
}

/* Round 42: before execute, a frame gives the guest-FP PSOs still compiling a bounded wait (DES_APSO_WAIT_MS,
 * default 8 ms), so a draw whose shader was requested this frame is drawn with it, not skipped. The wait ends as
 * soon as no guest-FP job is in flight. */
static void apso_wait_frame(void)
{
    const u32 budget = apso_wait_budget_ms();
    if (!budget || !s_apso_started || !apso_enabled()) return;
    AcquireSRWLockExclusive(&s_vpfp_lock);
    if (s_apso_inflight > 0) {
        /* Round 43: a few jobs in flight (a small gameplay trickle) get up to 2x the budget, capped at 25 ms, so they
         * finish on this frame; a long queue (> 6) waits the plain budget. */
        const int few = (s_apso_inflight >= 1 && s_apso_inflight <= 6);
        u32 wait_ms = few ? 2u * budget : budget;
        if (few && wait_ms > 25u) wait_ms = 25u;
        const double end = perf_now() + (double)wait_ms / 1000.0;
        for (;;) {
            const double left = end - perf_now();
            if (s_apso_inflight <= 0 || left <= 0.0) break;
            SleepConditionVariableSRW(&s_apso_done_cv, &s_vpfp_lock, (DWORD)(left * 1000.0) + 1u, 0);
        }
    }
    ReleaseSRWLockExclusive(&s_vpfp_lock);
}

/* Field-for-field key equality of the PSO cache (everything that selects a
 * pipeline; fp_addr is not part of the key). */
static int vpfp_key_eq(const VPFPEntry* a, const VPFPEntry* b)
{
    return a->vs_idx == b->vs_idx && a->vs_hash == b->vs_hash && a->gen == b->gen &&
           a->blend == b->blend && a->nrt == b->nrt && a->rtfmt == b->rtfmt &&
           a->ctrl == b->ctrl && a->ucode_hash == b->ucode_hash && a->cmask == b->cmask &&
           a->cull == b->cull && a->cube_mask == b->cube_mask && a->zs == b->zs &&
           a->gamma == b->gamma && a->alpha == b->alpha && a->po == b->po && a->vbkt == b->vbkt &&
           memcmp(a->shp, b->shp, sizeof a->shp) == 0 && a->force == b->force;
}

/* O(1) candidate index over s_d3d.vp_fp, keyed by ucode_hash (chains ascending,
 * verified on use -- see vp_index.h). s_vpfp_mut counts membership changes
 * (insert / evict); s_vpfi_dirty forces a rebuild. Both change only under
 * s_vpfp_lock. */
static vpidx_link s_vpfi_head[4096];
static vpidx_link s_vpfi_next[VP_FP_CACHE];
static unsigned   s_vpfi_bucket[VP_FP_CACHE];
static int        s_vpfi_dirty = 1;
static int        s_vpfi_n = -1;          /* vp_fp_n the chains were built for */
static u32        s_vpfp_mut = 0;
/* 1-entry last-hit memo: the entry index, the membership counter and the full
 * key it was recorded under. */
static _Thread_local int        s_vpfp_last_idx = -1;   /* Round 29: set on EVERY hit and insert (was lost on shared hits) */
static _Thread_local u32        s_vpfp_last_mut = 0;
static _Thread_local VPFPEntry  s_vpfp_last_key;
static unsigned vpfi_bucket(u32 h)
{
    return (h ^ (h >> 12)) & 4095u;
}
/* Persistent FP code-hash memo entry (see vp_get_fp_pso). */
#define FP_HM_N 1024u
/* Round 29B: what the slow path needs from a guest program, all derived from one walk of its code. The memo
 * keeps the instruction blocks the hash reads (rsx_fp_instr_copy), not the whole span: inline constants change
 * every frame and are not in the snapshot, so a memo hit survives them. */
typedef struct { u32 hash, tex_units, gamma_cand; } FpProgAux;
typedef struct { u32 off, nb, hash, tex_units, gamma_cand; u8* code; } FpHashMemo;   /* nb = 0: empty */
static u8 s_fp_snap_scratch[D3D12_FP_MAX_BYTES];
static void fp_hm_store(FpHashMemo* e, u32 off, const FpProgAux* a, u32 nb)
{
    if (nb == 0 || nb == RSX_FP_INSTR_OVERFLOW) { e->nb = 0; return; }   /* not memoised */
    if (e->nb != nb || !e->code) {
        u8* nc = (u8*)realloc(e->code, (size_t)nb * 16u);
        if (!nc) { e->nb = 0; return; }
        e->code = nc;
    }
    memcpy(e->code, s_fp_snap_scratch, (size_t)nb * 16u);
    e->off = off; e->nb = nb; e->hash = a->hash;
    e->tex_units = a->tex_units; e->gamma_cand = a->gamma_cand;
}

/* LRU touch from a shared-lock reader: an interlocked store, so readers may run together. */
static void vpfp_touch(int i)
{
    InterlockedExchange((volatile LONG*)&s_d3d.vp_fp[i].last, (LONG)(u32)s_d3d.frame_count);
}

static void vpfi_ensure(void)   /* caller holds s_vpfp_lock (exclusive) */
{
    if (!s_vpfi_dirty && s_vpfi_n == s_d3d.vp_fp_n) return;
    for (int i = 0; i < s_d3d.vp_fp_n; i++) s_vpfi_bucket[i] = vpfi_bucket(s_d3d.vp_fp[i].ucode_hash);
    vpidx_rebuild(s_vpfi_head, s_vpfi_next, 4096u, s_vpfi_bucket, s_d3d.vp_fp_n);
    s_vpfi_n = s_d3d.vp_fp_n;
    s_vpfi_dirty = 0;
}

extern u32 cellGcmMapGeneration(void);
/* Task 2a: 1-entry last-hit check at the top of vp_get_fp_pso. Runs before the
 * uhash and FP_HASHMEMO work. It is keyed on every argument, on the draw-record
 * fields the body reads (alpha_ctl, po_*, and per-unit fmt/dim/cube/mips/ctrl/
 * filter/addr/set), on the vertex-program identity, on the DMA map generation,
 * on fp_addr and frame_count (the same per-frame code assumption FP_HASHMEMO
 * already makes), and on the pipeline-set membership counter s_vpfp_mut. The
 * stored PSO is returned only while every one of these matches. FP_TOPMEMO=0
 * disables it. */
typedef struct { u32 fmt, ctrl1, filter, addr, set, dim, cube, mips, ctrl0; } VPFPTexIn;
typedef struct {
    int vs_idx; u32 vs_hash; const void* vsb; u32 gen;
    u32 fp_addr, blend, nrt, rtfmt, ctrl, cmask, cull, cube_mask, force;
    u64 zs; u64 frame; u32 map_gen, mut, vbkt;
    int has_dr; u32 alpha_ctl, po_factor, po_bias;
    VPFPTexIn tin[16];
    int idx; ID3D12PipelineState* pso; int valid;
} VPFPTopMemo;
static VPFPTopMemo s_vpfp_top;

static ID3D12PipelineState* vp_get_fp_pso_slow(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                               DXGI_FORMAT rtfmt, u32 ctrl, u32 cmask, u32 cull,
                                               u32 cube_mask, u64 zs, int force,
                                               const D3D12DrawRecord* dr);

static ID3D12PipelineState* vp_get_fp_pso(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                          DXGI_FORMAT rtfmt, u32 ctrl, u32 cmask, u32 cull,
                                          u32 cube_mask, u64 zs, int force,
                                          const D3D12DrawRecord* dr)
{
    static int top_on = -1;
    if (top_on < 0) { const char* e = getenv("FP_TOPMEMO"); top_on = (e && e[0] == '0') ? 0 : 1; }
    int nrt_c = nrt < 0 ? 0 : (nrt > 4 ? 4 : nrt);
    DXGI_FORMAT rtf_c = rtfmt ? rtfmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    const void* vsb_now = NULL;
    if (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) vsb_now = s_d3d.vp_vs[vs_idx].vs;
    if (!vsb_now) vsb_now = s_d3d.vp_vs_blob;
    const u32 gen_now = cellGcmMapGeneration();
    VPFPTopMemo want;
    memset(&want, 0, sizeof want);
    if (top_on && fp_addr && vm_base && vsb_now) {
        want.vs_idx = vs_idx;
        want.vs_hash = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) ? s_d3d.vp_vs[vs_idx].hash : 0u;
        want.vsb = vsb_now; want.gen = s_d3d.vp_gen;
        want.fp_addr = fp_addr; want.blend = (u32)blend; want.nrt = (u32)nrt_c;
        want.rtfmt = (u32)rtf_c; want.ctrl = ctrl; want.cmask = cmask; want.cull = cull;
        want.cube_mask = cube_mask; want.zs = zs; want.force = (u32)force;
        want.frame = s_d3d.frame_count; want.map_gen = gen_now;
        want.vbkt = dr ? dr->vtx_bkt : 2u;   /* Round 30 */
        if (dr) {
            want.has_dr = 1; want.alpha_ctl = dr->alpha_ctl;
            want.po_factor = dr->po_factor; want.po_bias = dr->po_bias;
            for (int u = 0; u < 16; u++) {
                want.tin[u].fmt = dr->tex[u].fmt; want.tin[u].ctrl1 = dr->tex[u].ctrl1;
                want.tin[u].filter = dr->tex[u].filter; want.tin[u].addr = dr->tex[u].addr;
                want.tin[u].set = (u32)dr->tex[u].set; want.tin[u].dim = dr->tex[u].dim;
                want.tin[u].cube = (u32)dr->tex[u].cube; want.tin[u].mips = dr->tex[u].mips;
                want.tin[u].ctrl0 = dr->tex[u].ctrl0;
            }
        }
        AcquireSRWLockShared(&s_vpfp_lock);   /* read-only: writers take the exclusive lock */
        want.mut = s_vpfp_mut;
        VPFPTopMemo* m = &s_vpfp_top;
        if (m->valid && m->mut == want.mut && m->idx >= 0 && m->idx < s_d3d.vp_fp_n &&
            memcmp(m, &want, offsetof(VPFPTopMemo, idx)) == 0 &&
            s_d3d.vp_fp[m->idx].pso == m->pso) {
            vpfp_touch(m->idx);                               /* LRU touch */
            ID3D12PipelineState* hit = m->pso;
            ReleaseSRWLockShared(&s_vpfp_lock);
            return hit;
        }
        ReleaseSRWLockShared(&s_vpfp_lock);
    }
    ID3D12PipelineState* r = vp_get_fp_pso_slow(vs_idx, fp_addr, blend, nrt, rtfmt, ctrl, cmask,
                                                cull, cube_mask, zs, force, dr);
    if (top_on && r && want.fp_addr) {
        AcquireSRWLockExclusive(&s_vpfp_lock);
        /* Record only when the slow path's entry is the one now in the table. */
        int idx = -1;
        if (s_vpfp_last_idx >= 0 && s_vpfp_last_idx < s_d3d.vp_fp_n &&
            s_d3d.vp_fp[s_vpfp_last_idx].pso == r) idx = s_vpfp_last_idx;
        if (idx >= 0) {
            want.mut = s_vpfp_mut;
            want.idx = idx; want.pso = r; want.valid = 1;
            s_vpfp_top = want;
        }
        ReleaseSRWLockExclusive(&s_vpfp_lock);
    }
    return r;
}

static ID3D12PipelineState* vp_get_fp_pso_slow(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                               DXGI_FORMAT rtfmt, u32 ctrl, u32 cmask, u32 cull,
                                               u32 cube_mask, u64 zs, int force,
                                               const D3D12DrawRecord* dr)
{
    if (!s_recipe_dir_set) pso_prewarm_start();   /* Round 43: lazy, no-op once latched */
    const double pso_t0 = perf_now();   /* [PSO-TIME] (diagnostic): MISS compile vs create split */
    if (nrt < 0) nrt = 0; if (nrt > 4) nrt = 4;   /* 0: a depth-only pass */
    if (rtfmt == 0) rtfmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);
    if (!fp_addr || !vm_base) return NULL;
    { static int _off=-1; if(_off<0)_off=getenv("FP_OFF")?1:0; if(_off) return NULL; }
    /* Resolve the VS: the draw's cached per-VP blob, else the primary. */
    ID3DBlob* vsb = NULL; u32 vs_hash = 0;
    if (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) {
        vsb = s_d3d.vp_vs[vs_idx].vs; vs_hash = s_d3d.vp_vs[vs_idx].hash;
    }
    if (!vsb) { vsb = s_d3d.vp_vs_blob; vs_idx = -1; }
    if (!vsb) return NULL;

    /* SET_SHADER_PROGRAM low bits = location+1 (same as textures): 1 = LOCAL
     * (VRAM), 2 = MAIN (gcm/cube emits 0x00B90001 for its VRAM-resident FP). */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 off = cellGcmResolveLocated((fp_addr & 0x3u) == 1, fp_addr & ~0x3u);
    if (off == 0xFFFFFFFFu) return NULL;

    /* sRGB texture decode (TEXTURE_ADDRESS gamma bits): RSX decodes flagged
     * lanes on sample; the draw engine and the decompiler's gamma helper do
     * the same, but this path called the gamma-less entry, so flagged textures
     * arrived still-encoded and lighting ran on them -- mid-tones darker than
     * PS3 while shader-added highlights stayed bright. Masks come from the
     * draw's recorded texture state; only units this program fetches with
     * gamma matter (rsx_fp_texture_gamma_units, EXP_TEX override included).
     * All-zero => gamma_key 0 and the byte-identical legacy entry below, so
     * gamma-free programs keep their exact HLSL and cache behaviour. */
    /* Round 29B: the program's hash, sampled-unit mask and gamma candidates, from one walk per program. A memo
     * hit is proven by rsx_fp_instr_equal, which compares only the instruction blocks the hash reads, so the
     * per-frame inline-constant rewrites do not defeat it. Content hash: inline constants are patched in place
     * per frame, so identity is the BYTES that the hash reads, not the address. */
    FpProgAux pa;
    {
        static int consts_inline = -1;
        if (consts_inline < 0) { const char* e = getenv("FP_CONSTBUF");
                                 consts_inline = (e && e[0] == '0') ? 1 : 0; }
        /* [PERF] "KB hashed" counts bytes that actually go through a hash, not memo hits. */
        if (consts_inline) {
            u32 usz = rsx_fp_program_size(vm_base + off, D3D12_FP_MAX_BYTES);
            if (usz == 0) usz = 64;
            s_perf_pso_hashbytes += (int)usz;
            pa.hash = 2166136261u;
            const u8* up = vm_base + off;
            for (u32 i = 0; i < usz; i++) { pa.hash ^= up[i]; pa.hash *= 16777619u; }
            pa.tex_units = rsx_fp_texture_units(vm_base + off, D3D12_FP_MAX_BYTES);
            pa.gamma_cand = rsx_fp_texture_gamma_candidates(vm_base + off, D3D12_FP_MAX_BYTES);
        } else {
            /* Persistent memo, direct-mapped by guest offset (FP_HM_N entries). FP_HASHMEMO=0 disables it. */
            static FpHashMemo fhm[FP_HM_N];
            static int hm_on = -1;
            if (hm_on < 0) { const char* e = getenv("FP_HASHMEMO"); hm_on = (e && e[0] == '0') ? 0 : 1; }
            const u32 hs = ((off >> 4) ^ (off >> 16)) & (FP_HM_N - 1u);
            FpHashMemo* me = &fhm[hs];
            if (hm_on && me->code && me->off == off && me->nb &&
                rsx_fp_instr_equal(vm_base + off, D3D12_FP_MAX_BYTES, me->code, me->nb)) {
                pa.hash = me->hash; pa.tex_units = me->tex_units; pa.gamma_cand = me->gamma_cand;
            } else {
                u32 psz = 0;
                pa.hash = rsx_fp_code_hash_sized(vm_base + off, D3D12_FP_MAX_BYTES, &psz);
                pa.tex_units = rsx_fp_texture_units(vm_base + off, D3D12_FP_MAX_BYTES);
                pa.gamma_cand = rsx_fp_texture_gamma_candidates(vm_base + off, D3D12_FP_MAX_BYTES);
                s_perf_pso_hashbytes += (int)(psz ? psz : 64u);   /* bytes actually hashed */
                if (hm_on) {
                    const u32 nb = rsx_fp_instr_copy(vm_base + off, D3D12_FP_MAX_BYTES,
                                                     s_fp_snap_scratch, D3D12_FP_MAX_BYTES / 16u);
                    fp_hm_store(me, off, &pa, nb);
                }
            }
        }
    }
    const u32 uhash = pa.hash;

    u8 gamma_masks[16] = {0};
    u32 gamma_key = 0;
    if (dr) {
        for (u32 gu = 0; gu < 16; gu++)
            if (dr->tex[gu].set)
                gamma_masks[gu] = rsx_texture_gamma_mask(dr->tex[gu].fmt,
                    dr->tex[gu].ctrl1, dr->tex[gu].filter, dr->tex[gu].addr);
        /* Round 29B: rsx_fp_texture_gamma_units(masks) == candidates & nonzero(masks) (test_fp_hash_fold). The walk is
         * cached with the program; a draw with no gamma mask skips it entirely. */
        u32 nzbits = 0;
        for (u32 gu = 0; gu < 16; gu++) if (gamma_masks[gu]) nzbits |= 1u << gu;
        const u32 fetched = nzbits ? (pa.gamma_cand & nzbits) : 0u;
        for (u32 gu = 0; gu < 16; gu++) {
            if (!(fetched & (1u << gu))) gamma_masks[gu] = 0;
            gamma_key = gamma_key * 31u + gamma_masks[gu];
        }
    }

    /* Shadow-comparison descriptors (real2048^2 PCF on u7): built from the
     * draw's recorded sampler state with the same inputs the draw engine uses
     * (rsx_draw_engine.c:2920), for the units THIS program fetches
     * (rsx_fp_texture_units). from_texture returns enabled=0 for a plain
     * fetch,1 for a supported comparison,2 for a rejected one -- both1 and2
     * stay in the mask so the decompiler sees the rejection and keeps the
     * plain fetch (header rsx_fp_decompiler.h:237-243). shp[] packs the
     * descriptor bits the HLSL bakes (func/linear/unorm) into the PSO key:
     * a u7 comparison change is a different pipeline, not a stale hit. */
    rsx_fp_shadow_desc shadow[16];
    u8 shp[16] = {0};
    u32 shadow_mask = 0;
    memset(shadow, 0, sizeof(shadow));
    if (dr) {
        const u32 sactive = pa.tex_units;   /* Round 29B: cached with the program */
        for (u32 su = 0; su < 16; su++) {
            if (!(sactive & (1u << su)) || !dr->tex[su].set) continue;
            rsx_fp_shadow_desc_from_texture(&shadow[su], dr->tex[su].fmt, dr->tex[su].dim,
                (u32)dr->tex[su].cube, dr->tex[su].mips, dr->tex[su].filter,
                dr->tex[su].addr, dr->tex[su].ctrl0);
            if (shadow[su].enabled) shadow_mask |= 1u << su;
            shp[su] = (u8)(((u32)shadow[su].enabled << 6) | ((shadow[su].func & 15u) << 2) |
                           ((u32)shadow[su].linear << 1) | (u32)shadow[su].unnormalized);
        }
    }
    /* Alpha-test key: enable+func only when the patch would actually rewrite
     * the HLSL (rsx_fp_apply_alpha_test_buffered no-ops cmp7/ALWAYS and any
     * out-of-range func, so those draws share the unpatched entry). The ref
     * stays out: fp_alpha.x is written per draw in vp_record_cb. */
    const u32 alpha_key =
        (dr && (dr->alpha_ctl >> 16 & 1u) && ((dr->alpha_ctl >> 8) & 0xFFu) <= 6u)
        ? (dr->alpha_ctl & 0x00FF00u) : 0u;
    /* Polygon-offset key: float bits packed factor<<32|bias; both zero while
     * the topology's enable is off (recorded as0), which shares the entry with
     * draws that never asked for an offset. */
    const u64 po_key = (dr && (dr->po_factor | dr->po_bias))
                     ? (((u64)dr->po_factor << 32) | (u64)dr->po_bias) : 0u;

    s_perf_pso_calls++;
    /* Keyed on the code, not on where it lives. The compiled shader reads its
     * inline constants from the draw's own fp_addr (fp_k[], refilled per draw),
     * so a program's pipeline is the same wherever the title puts it. God of
     * War HD uploads its fragment programs into a ring every frame: keyed on the
     * address, every draw of every frame missed and went through a full
     * decompile + D3DCompile (179 draws -> seconds per frame on its menu). */
    apso_init_once();
    const u32 vbkt = dr ? dr->vtx_bkt : 2u;   /* Round 30: input layout of this draw's vertices */
    int hit = 0; ID3D12PipelineState* hit_pso = NULL;
    VPFPEntry want;
    memset(&want, 0, sizeof want);
    want.vs_idx = vs_idx; want.vs_hash = vs_hash; want.gen = s_d3d.vp_gen;
    want.blend = blend; want.nrt = nrt; want.rtfmt = (u32)rtfmt; want.ctrl = ctrl;
    want.ucode_hash = uhash; want.cmask = cmask; want.cull = cull;
    want.cube_mask = cube_mask; want.zs = zs; want.gamma = gamma_key;
    want.alpha = alpha_key; want.po = po_key; memcpy(want.shp, shp, sizeof(shp));
    want.force = (u8)force;
    want.vbkt = vbkt;
    /* Read-only probe under the shared lock: the last-hit memo, then the bucket chain while the
     * index is current. A stale index, or a miss, goes to the exclusive section below. */
    AcquireSRWLockShared(&s_vpfp_lock);
    if (s_vpfp_last_idx >= 0 && s_vpfp_last_idx < s_d3d.vp_fp_n &&
        s_vpfp_last_mut == s_vpfp_mut && vpfp_key_eq(&s_vpfp_last_key, &want)) {
        /* Same key, same entry set: the probe below would return this entry. */
        vpfp_touch(s_vpfp_last_idx);
        hit_pso = s_d3d.vp_fp[s_vpfp_last_idx].pso; hit = 1;
    } else if (!s_vpfi_dirty && s_vpfi_n == s_d3d.vp_fp_n) {
        for (vpidx_link _c = s_vpfi_head[vpfi_bucket(uhash)]; _c; _c = s_vpfi_next[_c - 1]) {
            const int i = (int)_c - 1;
            if (s_d3d.vp_fp[i].ucode_hash != uhash || !vpfp_key_eq(&s_d3d.vp_fp[i], &want))
                continue;
            vpfp_touch(i);
            hit_pso = s_d3d.vp_fp[i].pso; hit = 1;
            s_vpfp_last_idx = i; s_vpfp_last_mut = s_vpfp_mut; s_vpfp_last_key = want;
            break;
        }
    }
    ReleaseSRWLockShared(&s_vpfp_lock);
    if (!hit) {
        /* Miss, or a stale index: the index rebuild and the last-hit memo write need the
         * exclusive lock. */
        AcquireSRWLockExclusive(&s_vpfp_lock);
        if (s_vpfp_last_idx >= 0 && s_vpfp_last_idx < s_d3d.vp_fp_n &&
            s_vpfp_last_mut == s_vpfp_mut && vpfp_key_eq(&s_vpfp_last_key, &want)) {
            vpfp_touch(s_vpfp_last_idx);
            hit_pso = s_d3d.vp_fp[s_vpfp_last_idx].pso; hit = 1;
        } else {
            vpfi_ensure();
            for (vpidx_link _c = s_vpfi_head[vpfi_bucket(uhash)]; _c; _c = s_vpfi_next[_c - 1]) {
                const int i = (int)_c - 1;
                if (s_d3d.vp_fp[i].ucode_hash != uhash || !vpfp_key_eq(&s_d3d.vp_fp[i], &want))
                    continue;
                vpfp_touch(i);
                hit_pso = s_d3d.vp_fp[i].pso; hit = 1;
                s_vpfp_last_idx = i; s_vpfp_last_mut = s_vpfp_mut; s_vpfp_last_key = want;
                break;
            }
        }
        ReleaseSRWLockExclusive(&s_vpfp_lock);
    }
    if (hit) return hit_pso;
    s_perf_pso_miss++;      /* falls through to a full decompile + D3DCompile */
    /* PSOMISSDBG=1: on a miss, name the key field that differs from an existing
     * entry for the same program. "the cache misses" is not actionable; "it
     * misses on ucode_hash" is. */
    /* HASHDBG=1: how many DISTINCT ucode hashes each program produces. Inline
     * constants are patched into the shader bytes, so a program whose constants
     * animate yields a new hash -- and a new pipeline -- every time. */
    { static int hd = -1;
      if (hd < 0) { const char* e = getenv("HASHDBG"); hd = e ? atoi(e) : 0; }
      if (hd) { static u32 fps[32]; static u32 cnt[32]; static int nf = 0;
        int idx = -1;
        for (int i = 0; i < nf; i++) if (fps[i] == fp_addr) idx = i;
        if (idx < 0 && nf < 32) { idx = nf++; fps[idx] = fp_addr; cnt[idx] = 0; }
        if (idx >= 0) { cnt[idx]++;
          if ((cnt[idx] % 200) == 0)
            fprintf(stderr, "[HASHDBG] fp=0x%X has produced %u distinct compiles%c",
                    fp_addr, cnt[idx], 10); } } }
    { static int md = -1;
      if (md < 0) { const char* e = getenv("PSOMISSDBG"); md = e ? atoi(e) : 0; }
      if (md) { static int n = 0;
        for (int i = 0; i < s_d3d.vp_fp_n && n < 12; i++) {
            VPFPEntry* q = &s_d3d.vp_fp[i];
            if (q->fp_addr != fp_addr) continue;
            n++;
            fprintf(stderr, "[PSOMISS] fp=0x%X differs:%s%s%s%s%s%s%s%s%s%c", fp_addr,
                    q->vs_idx != vs_idx        ? " vs_idx"     : "",
                    q->vs_hash != vs_hash      ? " vs_hash"    : "",
                    q->gen != s_d3d.vp_gen     ? " gen"        : "",
                    q->blend != blend          ? " blend"      : "",
                    q->nrt != nrt              ? " nrt"        : "",
                    q->rtfmt != (u32)rtfmt     ? " rtfmt"      : "",
                    q->ucode_hash != uhash     ? " ucode_hash" : "",
                    q->cube_mask != cube_mask  ? " cube_mask"  : "",
                    q->force != (u8)force      ? " force"      : "", 10);
            break;
        } } }
    /* CUBEKEYDBG=1: which (program, cube mask) pairs are being compiled. If one
     * program shows several masks, the mask is unstable and is the reason the
     * pipeline cache thrashes with cube support on. */
    { static int ck = -1;
      if (ck < 0) { const char* e = getenv("CUBEKEYDBG"); ck = e ? atoi(e) : 0; }
      if (ck) { static u32 seen[64][2]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++)
            if (seen[i][0] == fp_addr && seen[i][1] == cube_mask) known = 1;
        if (!known && ns < 64) { seen[ns][0] = fp_addr; seen[ns][1] = cube_mask; ns++;
            fprintf(stderr, "[CUBEKEY] fp=0x%X cube_mask=0x%X (distinct pairs=%d)%c",
                    fp_addr, cube_mask, ns, 10); } } }
    static char hlsl[RSX_FP_HLSL_BUFFER_SIZE];
    /* Negative-cache vessel: every fail path below jumps to `store:` with
     * pso == NULL so the failed key occupies a cache entry. Without it each
     * draw re-ran decompile + D3DCompile on the same broken program (fp
     * 0x014A3C81: 1048 misses, 15.25 s of pso time in one Tutorial run). */
    ID3D12PipelineState* pso = NULL;
    AsyncPsoJob* async_job = NULL;   /* DES_ASYNC_PSO: set when the create goes to the worker */
    /* The third parameter is the SET_SHADER_CONTROL word; its 0x40 bit picks
     * the export registers (r0/r2/r3/r4 for 32-bit, h0/h4/h6/h8 for 16-bit).
     * Each draw records that bit (fp_ctrl, also part of the pipeline key), so
     * pass it rather than letting the decompiler guess from "was r0 written".
     * The guess fails on a program that uses r0 as a temp and exports through
     * h0: God of War HD's 2x-AA resolve computes (B-A)/2 in r0 and the average
     * in h0, and with r0 exported every 3D frame came out black. The depth
     * export bits come with it: the same resolve writes the scene depth it
     * reads from the AA depth surface into the resolved one, and without them
     * it wrote the quad's own depth there, so every depth-tested pass after it
     * (shadows, fog, rain, glows) was rejected.
     * RSX_FP_CTRL_AUTO=1 restores the guess. */
    static int ctrl_auto = -1;
    if (ctrl_auto < 0) ctrl_auto = getenv("RSX_FP_CTRL_AUTO") ? 1 : 0;
    u32 fp_ctrl = ctrl_auto ? RSX_FP_CTRL_AUTO : ctrl;
    /* Buffered compile: embedded constants become fp_constants[i] reads from
     * the per-draw b1 slot (vp_record_cb refills it from guest ucode on every
     * draw) instead of float4() literals. The game patches exposure/lighting
     * in the ucode AFTER this compile -- Tutorial's final mul ships with
     * exposure=0 in the dumped bytes -- and a baked literal keeps that value
     * in the cached PSO forever (black world). ucode_hash skips constant
     * slots, so a patch updates the bound value with no recompile. */
    u32 fp_const_n = 0;
    /* cube_mask (was the literal 0): the header contract
     * (rsx_fp_decompiler.h, "Same as rsx_fp_decompile, plus per-texture-unit
     * dimensionality") says the mask must match what the backend binds --
     * cube-flagged units are bound as TEXTURECUBE SRVs (srv_write_ex via
     * _cube at the t0-t15 fill), so the decompiler must declare them
     * TextureCube and sample with the 3-component direction. Passing 0 made
     * it emit the legacy "Texture2D rsx_tex[16]" array while the retarget
     * block's "Texture2D    rsx_tex%d" find cannot match that array form, so
     * cube units compiled as Texture2D against TEXTURECUBE descriptors
     * (undefined sampling: black/garbage environment maps). The PSO key
     * already carries cube_mask, so cache behavior is unchanged. */
    int n;
    if (shadow_mask)
        /* Shadow compare + gamma in one pass (priority: shadow > gamma >
         * plain); with no active comparison this branch is not taken and the
         * two branches below are byte-identical to the pre-shadow build. */
        n = rsx_fp_decompile_buffered_shadow_color_ex(vm_base + off, D3D12_FP_MAX_BYTES, fp_ctrl, cube_mask,
                                                      shadow, gamma_masks, hlsl, sizeof(hlsl),
                                                      &fp_const_n);
    else if (gamma_key)
        n = rsx_fp_decompile_buffered_color_ex(vm_base + off, D3D12_FP_MAX_BYTES, fp_ctrl, cube_mask,
                                               gamma_masks, hlsl, sizeof(hlsl), &fp_const_n);
    else
        n = rsx_fp_decompile_buffered_ex(vm_base + off, D3D12_FP_MAX_BYTES, fp_ctrl, cube_mask,
                                         hlsl, sizeof(hlsl), &fp_const_n);
    if (n <= 0) { static int _e=0; if(PS3_LOG_FIRST(_e, 16)) printf("[FP] decompile fail (fp=0x%08X n=%d sz=%u)\n", fp_addr, n, (unsigned)rsx_fp_program_size(vm_base + off, 65536u)); goto store; }
    /* FP_LIST=1: every program the title actually compiles, with its size. A
     * fragment program that hangs the GPU shows up here as an implausible
     * instruction count long before it shows up as a TDR. */
    { static int fl = -1; if (fl < 0) fl = getenv("FP_LIST") ? 1 : 0;
      if (fl) fprintf(stderr, "[FPLIST] fp=0x%08X instrs=%d hlsl=%u bytes%c",
                      fp_addr, n, (unsigned)strlen(hlsl), 10); }
    /* FP_DUMP=<n>: the first n compiled programs (1 = the old default of 4). */
    if (getenv("FP_DUMP")) { static int _d=0, _cap=-1;
      if (_cap < 0) { _cap = atoi(getenv("FP_DUMP")); if (_cap <= 1) _cap = 4; }
      if (PS3_LOG_FIRST(_d, _cap)) {
        FILE* f = fopen("fp_dump.hlsl", _d==1 ? "w" : "a");
        if (f) {
            const u8* uc = vm_base + off;
            fprintf(f, "/* fp_addr=0x%08X vmoff=0x%08X raw:", fp_addr, off);
            for (int _b = 0; _b < 32; _b++) fprintf(f, " %02X", uc[_b]);
            fprintf(f, " */\n%s\n", hlsl); fclose(f);
        } } }

    /* FP_PICK=<hex fp_addr>: write just that program, whatever order it compiles
     * in. fp_dump.hlsl keeps only the first four, same trap as vp2_dump.hlsl. */
    { static const char* fpk = (const char*)1; static u32 wantf = 0; static int done = 0;
      if (fpk == (const char*)1) { fpk = getenv("FP_PICK");
                                   wantf = fpk ? (u32)strtoul(fpk, NULL, 16) : 0; }
      if (wantf && !done && fp_addr == wantf) { done = 1;
          FILE* f = fopen("duck_fp.hlsl", "w");
          if (f) { fprintf(f, "/* fp_addr=0x%08X, %d instrs */%s", fp_addr, n, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKFP] wrote duck_fp.hlsl (fp=0x%08X, %d instrs)%c",
                  fp_addr, n, 10);
      } }

    /* Debug FP_ONE=<hex fp_addr>: force that program's colour output to
     * all-ones (e.g. wave's colour-detect -> full mask -> island borders
     * everywhere -> the water sim must visibly radiate if it works). */
    { const char* f1 = getenv("FP_ONE");
      if (f1 && (u32)strtoul(f1, NULL, 16) == fp_addr) {
          /* Match the assignment, not one exact spelling of it: the final
           * register is r[N] for some programs and h[N] for others, and the old
           * fixed "= r[0];" anchor silently did nothing for every h[] shader --
           * so this switch appeared to have no effect and was useless for
           * identifying which program draws what. Rewrite the expression with a
           * proper length-changing splice. */
          char* rp = strstr(hlsl, "_po.c0 = ");
          if (rp) {
              char* semi = strchr(rp, ';');
              if (semi) {
                  static const char rep[] = "_po.c0 = (1.0).xxxx";
                  size_t oldlen = (size_t)(semi - rp), newlen = sizeof(rep) - 1;
                  size_t tail = strlen(semi) + 1;
                  if ((rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                      memmove(rp + newlen, semi, tail);
                      memcpy(rp, rep, newlen);
                  }
                  (void)oldlen;
              }
          }
      } }
    /* FP_TEX=1: make every program output its unit-0 texture sample verbatim.
     * Separates "the texture is wrong" from "the shading tints it" in one run,
     * without having to identify which program draws which surface first. */
    /* FP_SHOW=<hlsl expr>: replace a program's colour output with an arbitrary
     * expression (e.g. FP_SHOW=h[1]) so an intermediate register can be looked
     * at directly. Restrict with FP_TEX_FP=<hex>. Reading a 69-instruction
     * shader to guess which term carries a bad value is slower and less certain
     * than displaying the terms. */
    /* FP_KILL=<hex fp_addr>: make that program discard every fragment, so what
     * it covers becomes visible. Distinguishes "this surface shades black" from
     * "this surface is correct and something else is missing behind it". */
    { const char* kf = getenv("FP_KILL");
      if (kf && (u32)strtoul(kf, NULL, 16) == fp_addr) {
          char* rp = strstr(hlsl, "PSOut _po;");
          if (rp) {
              const char* ins = "discard; ";
              size_t nl = strlen(ins), tail = strlen(rp) + 1;
              if ((size_t)(rp - hlsl) + nl + tail < sizeof(hlsl)) {
                  memmove(rp + nl, rp, tail);
                  memcpy(rp, ins, nl);
                  fprintf(stderr, "[FPKILL] fp=0x%X discards%c", fp_addr, 10);
              }
          }
      } }
    { const char* sh = getenv("FP_SHOW");
      const char* only = getenv("FP_TEX_FP");
      if (sh && (!only || (u32)strtoul(only, NULL, 16) == fp_addr)) {
          char* rp = strstr(hlsl, "_po.c0 = ");
          if (rp) { char* semi = strchr(rp, ';');
            if (semi) {
                char rep[256];
                snprintf(rep, sizeof rep, "_po.c0 = float4((%s).xyz, 1.0)", sh);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                    fprintf(stderr, "[FPSHOW] fp=0x%X output replaced with %s%c",
                            fp_addr, sh, 10);
                }
            } }
      } }
    /* Retarget the samplers the guest bound as CUBE textures. The decompiler
     * always emits 2D samplers; a cube is sampled with a 3-component direction
     * and no texel-scale, and the emitted coordinate always ends in the fixed
     * tail ".xy * rsx_texscale[N].xy", so both edits are exact replacements. */
    if (cube_mask) {
        for (int _u = 0; _u < 16; _u++) {
            if (!(cube_mask & (1u << _u))) continue;
            char f1[64], r1[64], f2[64], r2[64];
            snprintf(f1, sizeof f1, "Texture2D    rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube  rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f1, sizeof f1, "Texture2D rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f2, sizeof f2, ".xy * rsx_texscale[%d].xy", _u);
            snprintf(r2, sizeof r2, ".xyz");
            hlsl_replace_all(hlsl, sizeof hlsl, f2, r2);
        }
        { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[CUBE] fp=0x%X compiled with cube units mask 0x%X%c",
                    fp_addr, cube_mask, 10); }
    }
    /* FP_IDCOLOR=1: give every fragment program a distinct flat colour derived
     * from its address. One frame then shows which program paints which surface,
     * instead of one run per candidate to test them by elimination. */
    if (getenv("FP_IDCOLOR")) {
        char* rp = strstr(hlsl, "_po.c0 = ");
        if (rp) {
            char* semi = strchr(rp, ';');
            if (semi) {
                /* Mix properly: every fp address in a title tends to share low
                 * bits (they all end 0x01/0x81 here), so a single multiply left
                 * one channel constant across all programs and made distinct
                 * shaders look like the same colour. */
                u32 hsh = fp_addr * 2654435761u;
                hsh ^= hsh >> 13; hsh *= 0x5BD1E995u; hsh ^= hsh >> 15;
                /* Force the top bit on in each channel: a hash that happens to
                 * land near black is indistinguishable from "this surface was
                 * never painted", which is the exact question the mode exists
                 * to answer. */
                float cr = (float)(((hsh >> 16) & 0x7F) | 0x80) / 255.0f;
                float cg = (float)(((hsh >>  8) & 0x7F) | 0x80) / 255.0f;
                float cb = (float)(((hsh      ) & 0x7F) | 0x80) / 255.0f;
                char rep[128];
                snprintf(rep, sizeof rep, "_po.c0 = float4(%.3f,%.3f,%.3f,1.0)", cr, cg, cb);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                    fprintf(stderr, "[FPID] fp=0x%X -> rgb(%.0f,%.0f,%.0f)%c",
                            fp_addr, cr*255, cg*255, cb*255, 10);
                }
            }
        }
    }
    /* FP_TEX=<unit>: output that unit's sample verbatim. FP_TEX_FP=<hex> limits
     * it to one program, so one surface can be inspected without repainting the
     * whole scene. FP_TEX_UV=1 samples with the same texcoord the program uses
     * for that unit rather than tc0. */
    if (getenv("FP_TEX") && (!getenv("FP_TEX_FP") ||
        (u32)strtoul(getenv("FP_TEX_FP"), NULL, 16) == fp_addr)) {
        int _un = atoi(getenv("FP_TEX"));
        if (_un < 0 || _un > 3) _un = 0;
        char* rp = strstr(hlsl, "_po.c0 = ");
        if (rp) {
            char* semi = strchr(rp, ';');
            if (semi) {
                char rep[160];
                /* FP_TEX_UV=1: sample at a fixed centre UV instead of the
                 * interpolated texcoord. If the texture is populated but the
                 * texcoords never arrive, the normal path samples texel (0,0)
                 * -- usually black -- and looks exactly like an empty texture.
                 * This tells the two apart. */
                if (getenv("FP_TEX_UV"))
                    snprintf(rep, sizeof rep,
                             "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, float2(0.5, 0.5))",
                             _un, _un);
                else
                snprintf(rep, sizeof rep,
                         "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, input.tc0.xy * rsx_texscale[%d].xy)",
                         _un, _un, _un);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                fprintf(stderr, "[FP_TEX] program 0x%X rewritten to sample unit %d%c",
                        fp_addr, _un, 10);
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                }
            }
        }
    }
    /* FP_FORCE forced variant: replace the program's colour output with solid
     * magenta -- isolates geometry/transform problems from texture/blend
     * problems. Only the force=1 PSO variant gets this (fp_force_want decides
     * per draw: "all" = everything, "1"/"3d" = triangle-family + depth-test
     * draws, so menus keep their colours). Matches the decompiler's REAL
     * epilogue shapes: the single target's NaN-guarded return, the per-target
     * _out.tN lines of an MRT (including a depth-export program), and the
     * legacy `return r[0];` text (which current decompiler output no longer
     * contains -- a search on that alone matched nothing). */
    if (force) {
        int patched = 0;
        char* rp = strstr(hlsl, "return (_o == _o) ? _o : (float4)0;");
        if (rp) {
            char* semi = strchr(rp, ';');
            const char* rep = "return float4(1,0,1,1)";
            size_t newlen = strlen(rep), tail = semi ? strlen(semi) + 1 : 0;
            if (semi && (size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                memmove(rp + newlen, semi, tail);
                memcpy(rp, rep, newlen);
                patched = 1;
            }
        }
        for (int t = 0; t < 4; t++) {
            char pat[96], rep[64];
            snprintf(pat, sizeof pat,
                     "_out.t%d = (_o%d == _o%d) ? _o%d : (float4)0;",
                     t, t, t, t);
            char* q = strstr(hlsl, pat);
            if (!q) continue;
            char* semi = strchr(q, ';');
            snprintf(rep, sizeof rep, "_out.t%d = float4(1,0,1,1)", t);
            size_t newlen = strlen(rep), tail = semi ? strlen(semi) + 1 : 0;
            if (semi && (size_t)(q - hlsl) + newlen + tail < sizeof(hlsl)) {
                memmove(q + newlen, semi, tail);
                memcpy(q, rep, newlen);
                patched = 1;
            }
        }
        char* rp2 = strstr(hlsl, "return r[0];");
        if (rp2) {
            memcpy(rp2, "return float4(1,0,1,1)", 23);
            patched = 1;
        }
        if (patched) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 8))
                fprintf(stderr, "[FPFORCE] fp=0x%X colour output forced to magenta%c",
                        fp_addr, 10);
        } else {
            static int _m = 0;
            if (PS3_LOG_FIRST(_m, 8))
                fprintf(stderr, "[FPFORCE] fp=0x%X has no known output line -- NOT patched%c",
                        fp_addr, 10);
        }
    }
    /* Alpha test (foliage/grass punch-through): patch the guest's compare into
     * the HLSL as the LAST transform, right before compile, so it wraps the
     * final return whatever FP_FORCE/FP_DBG did to it -- both the single-RT
     * (float4) and MRT (PSOutput, tests on _rsx_out.t0) forms are handled by
     * rsx_fp_apply_alpha_test_buffered. The ref is fp_alpha.x, written per
     * draw in vp_record_cb; enable+func ride the PSO key (alpha_key).
     * NO_ALPHATEST present (any value, same switch as the [ALPHATEST] log)
     * keeps the byte-identical unpatched shader (A/B). */
    if (dr && (dr->alpha_ctl >> 16 & 1u) && !env_on("NO_ALPHATEST", &s_env_noalphatest)) {
        const u32 af = 0x0200u | ((dr->alpha_ctl >> 8) & 0xFFu);
        if (rsx_fp_apply_alpha_test_buffered(hlsl, sizeof(hlsl), af) == 1) {
            static int _ae = 0;
            if (PS3_LOG_FIRST(_ae, 1))
                printf("[ATEST] fp=0x%08X func=0x%03X patched (ref=fp_alpha.x)%c",
                       fp_addr, af, 10);
        }
    }
    /* [SHADOW]: once per compiled shadow-sampling program (cache misses only),
     * naming every unit whose comparison the HLSL now bakes. */
    if (shadow_mask)
        for (u32 su = 0; su < 16; su++)
            if (shadow_mask & (1u << su))
                fprintf(stderr, "[SHADOW] fp=0x%08X u%u func=%u linear=%u unorm=%u%c",
                        fp_addr, su, shadow[su].func, shadow[su].linear,
                        shadow[su].unnormalized, 10);
    ID3DBlob* pb = NULL; ID3DBlob* e = NULL;
    /* Round 42: the pipeline's recipe -- every input the descriptor reads, plus the two shader keys. CMASK_FORCE
     * is applied before the recipe is taken, so the recipe holds exactly what was built. */
    /* Guest colour write mask (RGBA nibble, already D3D-ordered). cmask is 0xF
     * by default (unset colour_mask register decodes to all-on); a literal 0
     * therefore means the guest EXPLICITLY masked every channel -- a depth-only
     * pass (e.g. DeferredShading's shadow-map generation). Honour it: forcing 0
     * back to 0xF splatters the depth pass's fragment colour onto the target. */
    /* CMASK_FORCE=1: ignore the guest colour mask (write RGBA on every draw).
     * A mis-decoded mask makes geometry rasterize correctly and write nothing,
     * which is indistinguishable from "the draw never happened". */
    { static int _cf = -1; if (_cf < 0) _cf = getenv("CMASK_FORCE") ? 1 : 0;
      if (_cf) cmask = 0xF; }
    RsxPsoRecipe rec;
    memset(&rec, 0, sizeof rec);
    rec.vs_key = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) ? s_d3d.vp_vs[vs_idx].vs_dxbc_key : s_vp_primary_vs_key;
    rec.ps_key = sc_key_of("ps_5_0", hlsl, strlen(hlsl));
    rec.zs = zs; rec.po = po_key; rec.blend = blend; rec.rtfmt = (u32)rtfmt;
    rec.nrt = (uint8_t)nrt; rec.cmask = (uint8_t)(cmask & 0xFu); rec.cull = (uint8_t)(cull & 7u);
    rec.vbkt = (uint8_t)vbkt;
    const int recipe_on = (force == 0 && rec.vs_key != 0);
    if (recipe_on) {
        /* A recipe the prewarm (or an earlier compile) already built: hand back its PSO, no compile. */
        ID3D12PipelineState* known = NULL;
        AcquireSRWLockShared(&s_vpfp_lock);
        known = recipe_lookup_addref_locked(&rec);
        ReleaseSRWLockShared(&s_vpfp_lock);
        if (known) { pso = known; goto store; }
    }
    /* DES_ASYNC_PSO: the compile moves to apso_worker (job->hlsl). The render thread keeps the
     * HLSL generation above and the descriptions below, and does no D3DCompile and no disk I/O. */
    const int async_fp = apso_enabled();
    HRESULT hr = S_OK;
    const double pso_t_compile0 = perf_now();
    if (!async_fp) {
        hr = sc_compile(hlsl, strlen(hlsl), "guest_fp", "ps_5_0", &pb, &e);
    }
    const double pso_t_compile1 = perf_now();   /* sc_compile alone (exact compile_ms) */
    if (!async_fp) {
        if (FAILED(hr) || !pb) {
            static int _e2=0; if (PS3_LOG_FIRST(_e2, 16))
                printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", fp_addr,
                       e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
            if (e) e->lpVtbl->Release(e);
            goto store;   /* negative cache: pso == NULL */
        }
        if (e) e->lpVtbl->Release(e);
    }

    D3D12_INPUT_ELEMENT_DESC il[16];
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
    pd.VS.BytecodeLength  = vsb->lpVtbl->GetBufferSize(vsb);
    if (pb) {   /* sync path: the PS bytecode; the async worker sets it after its own compile */
        pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
        pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    }
    vp_fp_fill_pd(&pd, il, &rec);   /* Round 42: the descriptor, shared with the recipe prewarm */

    if (async_fp) {
        /* The job owns a copy of the finished HLSL. On OOM the key is negative-cached (pso == NULL):
         * the draw is skipped, the same as a failed compile, instead of a synchronous compile here. */
        AsyncPsoJob* aj = (AsyncPsoJob*)malloc(sizeof(*aj));
        const size_t hl = strlen(hlsl);
        char* hcopy = aj ? (char*)malloc(hl + 1) : NULL;
        if (aj && hcopy) {
            memcpy(hcopy, hlsl, hl + 1);
            aj->ticket = s_apso_ticket_next++;
            if (!aj->ticket) aj->ticket = s_apso_ticket_next++;
            aj->fp_addr = fp_addr;
            aj->pd = pd;
            aj->pd.PS.pShaderBytecode = NULL;
            aj->pd.PS.BytecodeLength = 0;
            memcpy(aj->il, il, sizeof(il));
            aj->pd.InputLayout.pInputElementDescs = aj->il;
            aj->vsb = vsb; vsb->lpVtbl->AddRef(vsb);
            aj->hlsl = hcopy;
            aj->hlsl_len = hl;
            aj->next = NULL;
            aj->kind = APSO_JOB_FP;
            aj->recipe_on = recipe_on;
            aj->rec = rec;
            async_job = aj;
            InterlockedIncrement(&s_apso_submitted);
            goto store;
        }
        free(hcopy);
        free(aj);
        static int _oom = 0; if (PS3_LOG_FIRST(_oom, 4))
            fprintf(stderr, "[APSO] job allocation failed fp=0x%08X: negative-cached%c", fp_addr, 10);
        goto store;
    }

    const double pso_t_create0 = perf_now();
    hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
        s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&pso);
    const double pso_t_create1 = perf_now();
    {   /* [PSO-TIME] (diagnostic, cap 200): a MISS whose compile or create took >= 20 ms.
         * compile_ms = sc_compile of the guest FP; create_ms = CreateGraphicsPipelineState. */
        static int pso_time_lines = 0;
        const double comp_ms = (pso_t_compile1 - pso_t_compile0) * 1000.0;   /* sc_compile only */
        const double setup_ms = (pso_t_create0 - pso_t_compile1) * 1000.0;   /* desc + blobs */
        const double create_ms = (pso_t_create1 - pso_t_create0) * 1000.0;   /* CreateGraphicsPipelineState */
        if ((comp_ms + setup_ms + create_ms) >= 20.0 && pso_time_lines++ < 200)
            fprintf(stderr, "[PSO-TIME] fp=0x%08X compile_ms=%.1f setup_ms=%.2f create_ms=%.1f total_ms=%.1f"
                    " key: vs=%d blend=0x%X nrt=%d rtfmt=%u ctrl=0x%X cmask=0x%X cull=0x%X zs=0x%llX hr=0x%08lX\n",
                    fp_addr, comp_ms, setup_ms, create_ms, (pso_t_create1 - pso_t0) * 1000.0,
                    vs_idx, blend, nrt, (unsigned)rtfmt, ctrl, cmask, cull, (unsigned long long)zs, hr);
    }
    if (pb) pb->lpVtbl->Release(pb);
    if (FAILED(hr)) {
        /* The failing recipe, for offline root-cause: which state this
         * combination of guest keys produced (Demon's Souls' character-maker
         * glitch draws hit this with E_INVALIDARG). The translated HLSL goes
         * with it so the shader side can be inspected without a console. */
        static int _e3=0; if (PS3_LOG_FIRST(_e3, 64))
            printf("[FP] PSO FAIL (fp=0x%08X hr=0x%08lX) nrt=%d rtfmt=%u blend=0x%X"
                   " zs=0x%llX cull=%u cmask=%u ctrl=0x%X cube=0x%X vs=%d uhash=%08X\n",
                   fp_addr, hr, (int)nrt, (unsigned)rtfmt, (unsigned)blend,
                   (unsigned long long)zs, (unsigned)cull, (unsigned)cmask,
                   (unsigned)ctrl, (unsigned)cube_mask, vs_idx, uhash);
        /* Which texture units the translated program actually SAMPLES (the
         * source declares all 16 either way, so only the sample sites matter;
         * rsx_texscale is skipped by the digit/'[' check). The VP root sig
         * covers t0-s3 only: a mask with bits >=4 is the E_INVALIDARG
         * signature (the failing character-maker draws, log-6). */
        { u32 units = 0; const char* s = hlsl;
          while ((s = strstr(s, "rsx_tex")) != NULL) {
              const char* p = s + 7; u32 u = 0; int ok = 0;
              if (*p == '[') p++;
              if (*p >= '0' && *p <= '9') { u = (u32)strtoul(p, NULL, 10); ok = 1; }
              if (ok && u < 16) units |= 1u << u;
              s = (p > s + 7) ? p : s + 7; }
          { static int _tu = 0;
            if (PS3_LOG_FIRST(_tu, 16))
                fprintf(stderr, "[FP] PSO FAIL tex-units=0x%X%s%c", units,
                        (units & ~0xFu) ? " (samples unit >=4)" : "", 10); } }
        { static int _fd=0; if (_fd < 8) {
            char p[64];
            snprintf(p, sizeof p, "fp_fail_%02d.hlsl", _fd++);
            FILE* f = fopen(p, "w");
            if (f) { fprintf(f, "/* fp=0x%08X hr=0x%08lX nrt=%d rtfmt=%u blend=0x%X"
                           " zs=0x%llX cull=%u cmask=%u vs=%d uhash=%08X */\n%s\n",
                           fp_addr, hr, (int)nrt, (unsigned)rtfmt, (unsigned)blend,
                           (unsigned long long)zs, (unsigned)cull, (unsigned)cmask,
                           vs_idx, uhash, hlsl);
                  fclose(f);
                  printf("[FP] dumped %s (fp=0x%08X)\n", p, fp_addr); } } }
        goto store;   /* negative cache: pso == NULL */
    }
    { static int _ok=0; if (PS3_LOG_FIRST(_ok, 32)) printf("[FP] guest FP pipeline ready (fp=0x%08X)\n", fp_addr); }
    rdoc_name((ID3D12Object*)pso, "pso fp 0x%08X ucode %08X vs %d", fp_addr, uhash, vs_idx);
    if (recipe_on) {   /* Round 42: the table takes its own reference; the entry below keeps this one */
        AcquireSRWLockExclusive(&s_vpfp_lock);
        recipe_record_locked(&rec, pso);
        ReleaseSRWLockExclusive(&s_vpfp_lock);
    }

store:   /* fail paths arrive with pso == NULL; the entry below still gets
          * stored, so the next draw with this key hits and returns NULL
          * instead of re-running decompile + D3DCompile. */
    /* insert (evict the least-recently-hit entry when full -- LRU; log-6
     * gameplay at cap 256 recompiled ~83 pipelines EVERY frame because FIFO
     * rotated out entries that were still drawing) */
    AcquireSRWLockExclusive(&s_vpfp_lock);
    s_vpfp_mut++;            /* membership changes below (insert, maybe evict) */
    s_vpfi_dirty = 1;
    if (s_d3d.vp_fp_n >= VP_FP_CACHE) {
        u32 oldest = s_d3d.vp_fp[0].last; int oi = 0;
        for (int i = 1; i < VP_FP_CACHE; i++)
            if (s_d3d.vp_fp[i].last < oldest) { oldest = s_d3d.vp_fp[i].last; oi = i; }
        if (s_d3d.vp_fp[oi].pso) retire_com(s_d3d.vp_fp[oi].pso);
        if (oi) memmove(&s_d3d.vp_fp[0], &s_d3d.vp_fp[1], sizeof(VPFPEntry) * oi);
        s_d3d.vp_fp_n = VP_FP_CACHE - 1;
    }
    s_d3d.vp_fp[s_d3d.vp_fp_n].fp_addr = fp_addr;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_idx  = vs_idx;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_hash = vs_hash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].gen     = s_d3d.vp_gen;
    s_d3d.vp_fp[s_d3d.vp_fp_n].last    = (u32)s_d3d.frame_count;
    s_d3d.vp_fp[s_d3d.vp_fp_n].blend   = blend;
    s_d3d.vp_fp[s_d3d.vp_fp_n].nrt     = nrt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].rtfmt   = (u32)rtfmt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].ctrl    = ctrl;
    s_d3d.vp_fp[s_d3d.vp_fp_n].ucode_hash = uhash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cmask   = cmask;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cull    = cull;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cube_mask = cube_mask;
    s_d3d.vp_fp[s_d3d.vp_fp_n].gamma  = gamma_key;
    s_d3d.vp_fp[s_d3d.vp_fp_n].alpha  = alpha_key;
    s_d3d.vp_fp[s_d3d.vp_fp_n].po     = po_key;
    memcpy(s_d3d.vp_fp[s_d3d.vp_fp_n].shp, shp, sizeof(shp));
    s_d3d.vp_fp[s_d3d.vp_fp_n].zs      = zs;
    s_d3d.vp_fp[s_d3d.vp_fp_n].force   = (u8)force;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vbkt    = vbkt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].pso     = pso;
    s_d3d.vp_fp[s_d3d.vp_fp_n].job     = async_job ? async_job->ticket : 0;
    s_d3d.vp_fp_n++;
    s_vpfp_last_idx = s_d3d.vp_fp_n - 1; s_vpfp_last_mut = s_vpfp_mut; s_vpfp_last_key = want;
    if (async_job) apso_enqueue_locked(async_job);
    ReleaseSRWLockExclusive(&s_vpfp_lock);
    return pso;
}

/* Upload the guest texture for a VP draw into a per-frame texture slot
 * (re-uploaded every frame: gcm/cube's plasma animates in guest memory).
 * Returns the slot index or -1. Must run while the command list is open,
 * before the draw passes. */
/* NV4097 TEXTURE_CONTROL1 component remap -> D3D12 Shader4ComponentMapping.
 * The crossbar decode itself is RSX semantics and lives in
 * rsx_texture_layout.c; all that is left here is packing the four selectors
 * into D3D12's word. Its force-zero/force-one encodings are 4 and 5, which is
 * what RSX_REMAP_ZERO/ONE already are, so the selectors pass straight through.
 *
 * out[] arrives in the crossbar's field order A,R,G,B; D3D12 wants
 * destR | destG<<3 | destB<<6 | destA<<9 | valid<<12. */
static u32 rsx_remap_to_d3d(u32 c1, u32 basef)
{
    u8 out[4];
    rsx_texture_component_remap(c1, basef, out);
    /* TEX_REMAP_ID=<n>: override the derived crossbar with a fixed mapping, to
     * test channel order directly. The resource holds the guest's A8R8G8B8
     * bytes straight through, so its components are (R=A, G=R, B=G, A=B) and
     * the shader needs destR=1, destG=2, destB=3, destA=0 to see real RGBA.
     *   1 = identity   2 = rotate (the ARGB fix)   3 = BGRA swap */
    { static int fixed = -1;
      if (fixed < 0) { const char* e = getenv("TEX_REMAP_ID"); fixed = e ? atoi(e) : 0; }
      if (fixed == 1) return 0u | (1u<<3) | (2u<<6) | (3u<<9) | (1u<<12);
      if (fixed == 2) return 1u | (2u<<3) | (3u<<6) | (0u<<9) | (1u<<12);
      if (fixed == 3) return 2u | (1u<<3) | (0u<<6) | (3u<<9) | (1u<<12); }
    /* D3D12 mapping: destR | destG<<3 | destB<<6 | destA<<9 | valid bit */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("REMAPDBG") ? 1 : 0;
      if (_rd) { static u32 seen[32]; static int ns=0;
        u32 k = (basef << 16) | (c1 & 0xFFFFu); int f=0;
        for (int i2=0;i2<ns;i2++) if (seen[i2]==k) f=1;
        if (!f && ns<32) { seen[ns++]=k;
            fprintf(stderr, "[REMAP] basef=0x%02X c1=0x%04X -> destR=%u destG=%u destB=%u destA=%u%c",
                    basef, c1 & 0xFFFFu, out[1], out[2], out[3], out[0], 10); } } }
    return out[1] | (out[2] << 3) | (out[3] << 6) | (out[0] << 9) | (1u << 12);
}

/* Morton/Z-order texel offset for RSX swizzled textures (LN bit clear).
 * Interleaves x (even bit positions) and y (odd) until the smaller dimension's
 * bits run out, then the larger dimension's remaining bits ride above -- the
 * NV40 layout (matches RPCS3 convert_linear_swizzle). POT dims only, which is
 * what the hardware requires for swizzled textures. */

/* Sparse FNV-1a over a texture's source bytes -- enough to notice an animated
 * surface changing, cheap enough to run on every bind. Kept a function rather
 * than a statement-expression macro so the file still compiles under MSVC;
 * ps3recomp builds with clang-cl, but titles like Tokyo Jungle drive the build
 * through the Visual Studio generator. */
static u32 tex_csum(const u8* base, u32 nbytes)
{
    u32 h = 2166136261u;
    u32 step = nbytes > 4096u ? nbytes / 1024u : 4u;
    for (u32 i = 0; i + 3 < nbytes; i += step) {
        u32 w32; memcpy(&w32, base + i, sizeof w32);
        h ^= w32; h *= 16777619u;
    }
    return h;
}

/* O(1) candidate index over s_d3d.vp_tex, keyed by the bound offset (vp_index.h
 * explains the chain contract). Membership-changing writes set s_vti_dirty;
 * vti_ensure() rebuilds before the next lookup. */
static vpidx_link s_vti_head[1024];
static vpidx_link s_vti_next[VP_TEX_SLOTS];
static unsigned   s_vti_bucket[VP_TEX_SLOTS];
static int        s_vti_dirty = 1;
static unsigned vti_bucket(u32 key)
{
    u32 h = key * 2654435761u;
    return (h ^ (h >> 15)) & 1023u;
}
static void vti_ensure(void)
{
    if (!s_vti_dirty) return;
    for (int i = 0; i < VP_TEX_SLOTS; i++) s_vti_bucket[i] = vti_bucket(s_d3d.vp_tex[i].key);
    vpidx_rebuild(s_vti_head, s_vti_next, 1024u, s_vti_bucket, VP_TEX_SLOTS);
    s_vti_dirty = 0;
}

static int vp_upload_tex_slot_body(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips);
/* Task 2b: 1-entry last-lookup memo for vp_upload_tex_slot. Records the last
 * slot returned from an already-bound-this-frame hit. A repeat call with the
 * same (off, w, h, fmt, cube, mips) is answered from the slot only after the
 * slot is re-checked: still used this frame, still holding that key/size/format/
 * cube, and the frame sequence and the slot's own fields unchanged. A stale
 * memo (different frame, or the slot was re-keyed or evicted) falls through
 * to the full lookup, which is the reference path. */
static struct { int valid; u32 off, w, h, fmt, mips; int cube; int slot; u64 frame; } s_tex_memo;
static u32 s_tex_memo_hits = 0;   /* [FIFO-SPLIT] window */

/* ---------------------------------------------------------------------------
 * HD texture packs (DES_TEXPACK). A pack is DES_TEXPACK_DIR holding <hash16>.dds files, where
 * hash16 = rsx_texpack_hash() of a guest texture's level-0 bytes (its key in the bind path).
 * Zero overhead when empty: texpack_init() indexes the folder once, and with no files and no
 * DES_TEXDUMP the bind path takes one branch on s_texpack_count and does no hashing or I/O.
 * A replacement uses its own resource (the DDS format and size), uploaded from the DDS level 0
 * (mips are not uploaded: guest textures are single-level here too). When it does not fit the
 * budget (DES_TEXPACK_MB, default 1024), or the file fails validation, the guest texture is used.
 * sRGB is ignored (BC7_UNORM_SRGB loads as BC7_UNORM) so brightness matches the guest. */
static rsx_texpack_index s_texpack_ix;
static u32 s_texpack_count;          /* indexed pack files; 0 = no replacements */
static int s_texdump_on;             /* DES_TEXDUMP=1: write <hash16>.dds for guest textures */
static char s_texpack_dir[MAX_PATH];
static u64 s_texpack_cap, s_texpack_bytes;
static u32 s_texpack_hits, s_texpack_loaded;
static u8* s_texpack_buf;            /* scratch: one DDS file at a time, grown on demand */
static size_t s_texpack_buf_cap;
#define TEXPACK_MAX_FILE (128u * 1024u * 1024u)

static int s_texpack_ready;          /* texpack_init has run for this game launch (see rsx_d3d12_on_game_launch) */

static void texpack_init(void)
{
    /* Re-runnable: the index is rebuilt from the folder, so a second run (after des.ini) never duplicates entries. */
    s_texpack_ix.n = 0;
    s_texpack_ready = 1;
    const char* on = getenv("DES_TEXPACK");
    const char* d  = getenv("DES_TEXPACK_DIR");
    const char* td = getenv("DES_TEXDUMP");
    s_texpack_cap = rsx_texpack_cap_bytes(getenv("DES_TEXPACK_MB"));
    s_texpack_count = 0; s_texdump_on = 0; s_texpack_dir[0] = 0;
    if (on && on[0] == '0') { printf("[TEXPACK] off (DES_TEXPACK=0)\n"); return; }
    if (d && *d) snprintf(s_texpack_dir, sizeof s_texpack_dir, "%s", d);
    s_texdump_on = (td && td[0] == '1');
    if (s_texpack_dir[0]) {
        char pat[MAX_PATH + 8];
        WIN32_FIND_DATAA fd;
        snprintf(pat, sizeof pat, "%s\\*.dds", s_texpack_dir);
        HANDLE hf = FindFirstFileA(pat, &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                uint64_t hv;
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    rsx_texpack_name_hash(fd.cFileName, &hv))
                    rsx_texpack_index_add(&s_texpack_ix, hv);
            } while (FindNextFileA(hf, &fd));
            FindClose(hf);
        }
        rsx_texpack_index_sort(&s_texpack_ix);
        s_texpack_count = s_texpack_ix.n;
    }
    printf("[TEXPACK] dir=%s files=%u cap=%.0f MB dump=%d\n",
           s_texpack_dir[0] ? s_texpack_dir : "(none)", s_texpack_count,
           (double)s_texpack_cap / 1048576.0, s_texdump_on);
}

/* Lazy first use (a bind before rsx_d3d12_on_game_launch): index the folder once, after des.ini if it is set. */
static void texpack_ensure(void)
{
    if (!s_texpack_ready) texpack_init();
}

/* Read one whole file into the scratch buffer. Returns 1 and sets out and outlen, or 0. */
static int texpack_read(const char* path, u8** out, size_t* outlen)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (LONGLONG)TEXPACK_MAX_FILE) {
        CloseHandle(f); return 0;
    }
    size_t n = (size_t)sz.QuadPart;
    if (n > s_texpack_buf_cap) {
        u8* nb = (u8*)realloc(s_texpack_buf, n);
        if (!nb) { CloseHandle(f); return 0; }   /* old buffer still valid */
        s_texpack_buf = nb; s_texpack_buf_cap = n;
    }
    DWORD got = 0;
    BOOL ok = ReadFile(f, s_texpack_buf, (DWORD)n, &got, NULL);
    CloseHandle(f);
    if (!ok || got != (DWORD)n) return 0;
    *out = s_texpack_buf; *outlen = n;
    return 1;
}

static void put32le_tp(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static DXGI_FORMAT texpack_dxgi(rsx_dds_format f)
{
    switch (f) {
    case RSX_DDS_FMT_BC1:   return DXGI_FORMAT_BC1_UNORM;
    case RSX_DDS_FMT_BC2:   return DXGI_FORMAT_BC2_UNORM;
    case RSX_DDS_FMT_BC3:   return DXGI_FORMAT_BC3_UNORM;
    case RSX_DDS_FMT_BC7:   return DXGI_FORMAT_BC7_UNORM;
    case RSX_DDS_FMT_RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case RSX_DDS_FMT_BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:                return DXGI_FORMAT_UNKNOWN;
    }
}

/* Write a DDS (legacy header) for a guest texture: kind 1..3 = BC1..BC3 blocks copied as they are,
 * 4 = RGBA8 rows. rowbytes/nrows describe the tight source rows. */
static int texpack_write_dds(const char* path, u32 w, u32 h, int kind, const u8* rows,
                             u32 rowbytes, u32 nrows)
{
    uint8_t hd[128];
    memset(hd, 0, sizeof hd);
    memcpy(hd, "DDS ", 4);
    put32le_tp(hd + 4, 124);
    put32le_tp(hd + 8, kind == 4 ? 0x100Fu : 0x81007u);   /* caps|h|w|pixfmt (+linear size for BC) */
    put32le_tp(hd + 12, h); put32le_tp(hd + 16, w);
    put32le_tp(hd + 20, kind == 4 ? w * 4u : rowbytes * nrows);
    put32le_tp(hd + 28, 1);
    put32le_tp(hd + 76, 32);
    if (kind == 4) {
        put32le_tp(hd + 80, 0x41); put32le_tp(hd + 88, 32);
        put32le_tp(hd + 92, 0xFFu); put32le_tp(hd + 96, 0xFF00u);
        put32le_tp(hd + 100, 0xFF0000u); put32le_tp(hd + 104, 0xFF000000u);
    } else {
        static const u32 cc[4] = {0, 0x31545844u, 0x33545844u, 0x35545844u};   /* DXT1/3/5 */
        put32le_tp(hd + 80, 4); put32le_tp(hd + 84, cc[kind]);
    }
    put32le_tp(hd + 108, 0x1000);
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(hd, 1, sizeof hd, f) == sizeof hd;
    for (u32 y = 0; ok && y < nrows; y++)
        ok = fwrite(rows + (size_t)y * rowbytes, 1, rowbytes, f) == rowbytes;
    fclose(f);
    return ok;
}

/* Bind-path helper: pick a replacement for this guest texture. Returns 1 when t uses a pack
 * resource (tpi holds its validated DDS info; the file bytes stay in s_texpack_buf until the
 * caller has copied them), 0 for the guest path. Uncharges the slot's previous budget first. */
static int texpack_resolve(VPTexSlot* t, u32 off, u32 w, u32 h, u32 fmt, int cube,
                           const rsx_tex_layout* tl, u32 nb, rsx_dds_info* tpi)
{
    extern uint8_t* vm_base;
    texpack_ensure();
    if (t->tpbytes) { s_texpack_bytes -= t->tpbytes; t->tpbytes = 0; }
    if (cube || !s_d3d.device) return 0;
    const u8* src = vm_base + off;
    const uint64_t hv = rsx_texpack_hash(src, nb, w, h, fmt);
    char path[MAX_PATH + 32];
    snprintf(path, sizeof path, "%s\\%016llx.dds", s_texpack_dir, (unsigned long long)hv);
    if (s_texdump_on && s_texpack_dir[0] && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        int ok = 0;
        if (tl->compressed && (tl->fmt == RSX_TEXFMT_BC1 || tl->fmt == RSX_TEXFMT_BC2 || tl->fmt == RSX_TEXFMT_BC3)) {
            int kind = tl->fmt == RSX_TEXFMT_BC1 ? 1 : tl->fmt == RSX_TEXFMT_BC2 ? 2 : 3;
            ok = texpack_write_dds(path, w, h, kind, src, tl->row_bytes, tl->rows);
        } else if (!tl->compressed && tl->fmt == RSX_TEXFMT_R8G8B8A8) {
            u8* tmp = (u8*)malloc((size_t)w * h * 4u);
            if (tmp) {
                rsx_texture_decode(tmp, w * 4u, src, w, h, tl, rsx_texture_argb_is_rgba());
                ok = texpack_write_dds(path, w, h, 4, tmp, w * 4u, h);
                free(tmp);
            }
        }
        printf("[TEXDUMP] %016llx %ux%u fmt=0x%02X %s\n", (unsigned long long)hv, w, h, fmt,
               ok ? "written" : "not written (format not dumpable)");
    }
    if (!s_texpack_count || !rsx_texpack_index_find(&s_texpack_ix, hv)) return 0;
    u8* buf = NULL; size_t n = 0;
    if (!texpack_read(path, &buf, &n)) return 0;
    s_texpack_loaded++;
    if (rsx_dds_parse(buf, n, tpi) != RSX_DDS_OK) {
        printf("[TEXPACK] rejected %016llx.dds (invalid DDS)\n", (unsigned long long)hv);
        return 0;
    }
    const uint64_t need = (uint64_t)tpi->row_pitch0 * tpi->rows0;
    if (!rsx_texpack_budget_fits(s_texpack_bytes, need, s_texpack_cap)) {   /* over budget: guest */
        static int _nb = 0;
        if (PS3_LOG_FIRST(_nb, 4))
            printf("[TEXPACK] budget full (%.1f of %.1f MB): %016llx stays on the guest texture\n",
                   (double)s_texpack_bytes / 1048576.0, (double)s_texpack_cap / 1048576.0,
                   (unsigned long long)hv);
        return 0;
    }
    s_texpack_bytes += need;
    t->tpbytes = need;
    s_texpack_hits++;
    if (s_texpack_loaded < 32u || (s_texpack_hits % 256u) == 0u)
        printf("[TEXPACK] loaded=%u hits=%u mb=%.1f\n", s_texpack_loaded, s_texpack_hits,
               (double)s_texpack_bytes / 1048576.0);
    return 1;
}

static int vp_upload_tex_slot(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips)
{
    /* The debug remaps (TEX_OFF_BIAS, TEX_REMAP, TEX_NOCACHE, TEX_BUDGET) change what the
     * full lookup answers, so the memo is off whenever one of them is set. */
    static int memo_ok = -1;
    if (memo_ok < 0) {
        memo_ok = !(getenv("TEX_OFF_BIAS") || getenv("TEX_REMAP") || getenv("TEX_NOCACHE") || getenv("TEX_BUDGET"));
    }
    if (!memo_ok) return vp_upload_tex_slot_body(off, w, h, fmt, cube, mips);
    if (s_tex_memo.valid && s_tex_memo.off == off && s_tex_memo.w == w && s_tex_memo.h == h
        && s_tex_memo.fmt == fmt && s_tex_memo.cube == cube && s_tex_memo.mips == mips
        && s_tex_memo.frame == (u64)s_d3d.frame_count) {
        const int i = s_tex_memo.slot;
        const VPTexSlot* c = &s_d3d.vp_tex[i];
        if (c->res && c->used && c->key == off && c->w == w && c->h == h && c->fmt == fmt && c->cube == cube) {
            s_tex_memo_hits++;
            return i;   /* same answer the full lookup gives for a bound-this-frame slot */
        }
    }
    s_tex_memo.valid = 0;
    const int r = vp_upload_tex_slot_body(off, w, h, fmt, cube, mips);
    if (r >= 0 && s_d3d.vp_tex[r].used) {
        s_tex_memo.valid = 1; s_tex_memo.off = off; s_tex_memo.w = w; s_tex_memo.h = h;
        s_tex_memo.fmt = fmt; s_tex_memo.cube = cube; s_tex_memo.mips = mips;
        s_tex_memo.slot = r; s_tex_memo.frame = (u64)s_d3d.frame_count;
    }
    return r;
}

static int vp_upload_tex_slot_body(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips)
{
    /* TEX_BUDGET=<n>: cap texture uploads per frame. Off by default -- it was
     * tried against the TDR and does not help, because PERF shows the upload
     * path costing 0.01s for 775 calls. Kept because it is the right lever if a
     * title ever does hit an upload-bound frame. */
    { static int budget = -1;
      if (budget < 0) { const char* e = getenv("TEX_BUDGET"); budget = e ? atoi(e) : 0; }
      if (budget > 0) {
          static u64 last_frame = ~0ull; static int used = 0;
          if (last_frame != (u64)s_d3d.frame_count) { last_frame = (u64)s_d3d.frame_count; used = 0; }
          if (++used > budget) return -1;   /* try again next frame */
      } }
    extern uint8_t* vm_base;

    if (!off || !w || !h || !vm_base || !s_d3d.srv_heap) return -1;
    /* Format classes (base = fmt & 0x9F). The LBP loading screen uses:
     * 0x85 A8R8G8B8 (swizzled UI art), 0x8B G8B8 (the 1024x2048 linear FONT
     * atlas -- without it no text renders at all), 0x86/87/88 DXT1/23/45
     * (512x512 detail/LUT layers bound at t1/t3 on every draw). */
    /* Format class, row sizes and swizzling are RSX semantics: rsx_texture_
     * layout.c owns them so the Metal backend can read a guest texture without
     * re-deriving any of it. Only the DXGI mapping below is ours. */
    rsx_tex_layout tl;
    rsx_texture_layout(fmt, w, h, &tl);
    int argb = (tl.fmt == RSX_TEXFMT_R8G8B8A8);
    int dxt  = tl.compressed;
    /* Compressed rows are counted in blocks, so keep bpp at 1 for the byte
     * arithmetic the diagnostics below do. */
    u32 bpp = tl.compressed ? 1u : tl.bytes_per_texel;
    /* The DECODED image's format, which is not always the guest's: the packed
     * 16-bit colour formats arrive here unpacked to RGBA8, and DEPTH24_D8 as a
     * float. rsx_texture_layout.h says which class each format byte lands in. */
    DXGI_FORMAT dxfmt = (tl.fmt == RSX_TEXFMT_R8G8B8A8) ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : (tl.fmt == RSX_TEXFMT_R8G8)     ? DXGI_FORMAT_R8G8_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC1)      ? DXGI_FORMAT_BC1_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC2)      ? DXGI_FORMAT_BC2_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC3)      ? DXGI_FORMAT_BC3_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16)      ? DXGI_FORMAT_R16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16)   ? DXGI_FORMAT_R16G16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16F)  ? DXGI_FORMAT_R16G16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R16G16B16A16F) ? DXGI_FORMAT_R16G16B16A16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32F)     ? DXGI_FORMAT_R32_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32G32B32A32F) ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R8_UNORM;
    /* DXT data is stored as linear 4x4 block rows (compressed formats are
     * never Morton-swizzled on RSX). Row of blocks = (w/4)*blocksize. */
    u32 blkrow  = dxt ? tl.row_bytes : 0;
    u32 blkrows = dxt ? tl.rows      : 0;
    const u32 key_off = off;         /* lookup key: the offset as bound */
    /* Sparse checksum of a texture's source bytes -- enough to notice an
     * animated surface changing, cheap enough to run on every bind. */
    /* (portable helper tex_csum() -- see above; a statement-expression macro
     * here was a GCC/Clang extension MSVC rejects.) */
    #define TEX_CSUM(base, nbytes) tex_csum((base), (nbytes))
    int slot = -1, freeslot = -1;
    vti_ensure();
    /* Candidates in ascending slot order: the first verified match is the one
     * a front-to-back scan would have found. */
    for (vpidx_link _c = s_vti_head[vti_bucket(key_off)]; _c; _c = s_vti_next[_c - 1]) {
        const int i = (int)_c - 1;
        VPTexSlot* c = &s_d3d.vp_tex[i];
        if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
            && c->cube == cube) {
            c->last_frame = s_d3d.frame_count;
            if (c->used) return i;                /* already bound this frame */
            { static int nocache = -1;            /* TEX_NOCACHE=1: always re-upload */
              if (nocache < 0) { const char* e = getenv("TEX_NOCACHE");
                                 nocache = e ? atoi(e) : 0; }
              if (nocache) { slot = i; break; } }
            /* Held from an earlier frame: re-upload only if the guest bytes
             * changed. Most of this scene's textures are static, and converting
             * every one of them every frame was ~70% of the frame's CPU time. */
            u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
            u32 cs = TEX_CSUM(vm_base + c->off, nb);
            if (cs == c->csum) { c->used = 1; return i; }
            slot = i; break;                      /* stale: fall through and redo */
        }
    }
    /* No match: pick the slot to (re)use. Only reached on a miss. */
    if (slot < 0) {
        for (int i = 0; i < VP_TEX_SLOTS; i++) {
            VPTexSlot* c = &s_d3d.vp_tex[i];
            if (!c->used && (freeslot < 0 ||
                             (s_d3d.vp_tex[freeslot].res &&
                              (!c->res || c->last_frame < s_d3d.vp_tex[freeslot].last_frame))))
                freeslot = i;
        }
    }
    /* TEX_OFF_BIAS=1: sample the image one whole level-0 BELOW the bound offset.
     * Measured on the Rubber Ducky demo: at the bind offset every texture reads
     * as all-zero, while [off - w*h*bpp, off) holds the image (3800-4160 of 4298
     * sampled bytes non-zero, for four different textures at three sizes). So
     * the offset the guest programs points PAST level 0 rather than at it. */
    /* TEX_OFF_BIAS: 1 = one level-0 below the bound offset, 2 = one full MIP
     * CHAIN above it. The measured upload-to-bind deltas on the Rubber Ducky
     * demo are 0x2AAB00 for a 2MB level 0 and 0x555580 for a 4MB one -- both
     * exactly the mipmap pyramid total (L0 * 4/3), which is what the guest
     * reserves per texture. */
    { static int bias = -1;
      if (bias < 0) { const char* e = getenv("TEX_OFF_BIAS"); bias = e ? atoi(e) : 0; }
      if (bias == 1) { u32 sz = w * h * bpp; if (off > sz) off -= sz; }
      else if (bias >= 2) {
          u32 chain = 0;
          for (u32 mw = w, mh = h; mw && mh; mw >>= 1, mh >>= 1) {
              chain += mw * mh * bpp;
              if (mw == 1 && mh == 1) break;
          }
          /* bias 3: only shift when the bound offset really is empty, so a
           * texture that IS bound correctly keeps its own data. Applying the
           * chain unconditionally fixes the mis-bound majority but breaks any
           * correctly-bound minority, which shows up as objects going black. */
          int shift = 1;
          if (bias >= 3) {
              u32 nz = 0, sz = w * h * bpp;
              for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
              shift = (nz == 0);
          }
          if (shift) off += chain;
      } }
    /* TEX_REMAP=1: if the bound offset holds nothing, look the image up by size
     * in the VRAM upload registry (cellGcmSys). For a title whose upload address
     * and SET_TEXTURE_OFFSET disagree this puts the real bytes under the sampler
     * without guessing a delta. */
    { static int remap = -1;
      if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
      if (remap) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
        if (!nz) {
            extern u32 rsx_find_vram_upload(u32);
            u32 alt = rsx_find_vram_upload(sz);
            if (alt) {
                static int _n = 0;
                if (PS3_LOG_FIRST(_n, 8)) fprintf(stderr, "[TEXREMAP] 0x%08X (%ux%u, %u bytes) -> 0x%08X%c",
                                      off, w, h, sz, alt, 10);
                off = alt;
            }
        } } }
    /* A stale cache entry (slot >= 0) re-uses its own slot; otherwise take a
     * free one. Without this the stale path fell through to freeslot and either
     * duplicated the texture into a second slot or bailed when none was free. */
    if (slot < 0 && freeslot < 0) { s_hud_tex_full++; return -1; }   /* out of slots this frame */
    /* TEX_SRCDBG=<N>: is the guest memory this slot uploads FROM actually
     * populated? An empty source and a broken sampler both render flat. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("TEX_SRCDBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap) { n++;
        u32 nz = 0, tot = 0;
        for (u32 i = 0; i < w * h * bpp && i < 0x40000u; i += 61) { tot++; if (vm_base[off + i]) nz++; }
        /* Several of this title's textures are bound at EXACTLY the end address
         * of an upload, so also sample the block immediately BELOW the bind
         * offset: if that holds the image, the bind is one whole texture high. */
        u32 nzb = 0, totb = 0;
        { u32 sz = w * h * bpp; u32 base = (off > sz) ? off - sz : 0;
          for (u32 i = 0; i < sz && i < 0x40000u; i += 61) { totb++; if (vm_base[base + i]) nzb++; } }
        long nearest = 0; u32 found = 0;
        if (!nz) {   /* empty: where IS the data? scan out from the bind offset */
            for (long d = 0x1000; d <= 0x1000000 && !found; d += 0x1000) {
                for (int s = 0; s < 2 && !found; s++) {
                    long a = (long)off + (s ? -d : d);
                    if (a < 0x1000) continue;
                    u32 c = 0;
                    for (u32 i = 0; i < 0x1000u; i += 61) if (vm_base[a + i]) c++;
                    if (c > 8) { nearest = (s ? -d : d); found = c; }
                }
            }
        }
        fprintf(stderr, "[TEXSRC] off=0x%08X %ux%u fmt=0x%02X bpp=%u nonzero=%u/%u"
                        "%s%+ld (page nonzero=%u)\n",
                off, w, h, fmt, bpp, nz, tot,
                nz ? "" : "  nearest data at ", nz ? 0L : nearest, found);
        fprintf(stderr, "[TEXSRC]    block BELOW bind (off-%u): nonzero=%u/%u%c",
                w * h * bpp, nzb, totb, 10);
        /* Walk DOWN in 4KB steps to the first populated page whose predecessor
         * is empty: that is where this texture's data actually begins, and the
         * delta from the bound offset is the rule we are missing. */
        { u32 step = 0x1000, prev_pop = 0; long start_delta = 0;
          for (long d = 0; d >= -(long)(w * h * bpp) * 2; d -= step) {
              u32 a = (u32)((long)off + d); u32 pop = 0;
              if (a < 0x1000) break;
              for (u32 i = 0; i < step; i += 53) if (vm_base[a + i]) pop++;
              if (!pop && prev_pop) { start_delta = d + step; break; }
              prev_pop = pop;
          }
          fprintf(stderr, "[TEXSRC]    data starts at off%+ld (level0=%u bytes)%c",
                  start_delta, w * h * bpp, 10); } } }
    if (slot < 0) slot = freeslot;
    if (slot < 0) return -1;
    VPTexSlot* t = &s_d3d.vp_tex[slot];
    s_vti_dirty = 1;   /* res/key may change below: rebuild before the next lookup */
    t->last_frame = s_d3d.frame_count;
    /* HD texture pack: ONE branch. With no pack indexed and no DES_TEXDUMP, nothing below
     * hashes, reads a file, or changes the guest path. */
    rsx_dds_info tpi = {0};
    int tp = 0;
    if (s_texpack_count | (u32)s_texdump_on)
        tp = texpack_resolve(t, off, w, h, fmt, cube, &tl, dxt ? (blkrow * blkrows) : (w * h * bpp), &tpi);
    /* Resource size and format: the replacement's when tp, else the guest's (unchanged). */
    const u32 rw = tp ? tpi.width : w;
    const u32 rh = tp ? tpi.height : h;
    if (tp) dxfmt = texpack_dxgi(tpi.format);
    t->tpfmt = tp ? dxfmt : (DXGI_FORMAT)0;
    t->tpmap = tp;
    /* The upload buffer's rows hold the DECODED image, so they are sized from
     * dst_row_bytes -- w * bpp is the source row, which is narrower for any
     * format rsx_texture_decode unpacks. */
    u32 pitch = tp ? ((tpi.row_pitch0 + 255u) & ~255u) : ((tl.dst_row_bytes + 255) & ~255u);
    int fresh = 0;

    /* Also recreate when the CUBE-ness changes: a slot holding a 2D texture of
     * the same dimensions would otherwise be reused with 1 array slice while the
     * cube path copies 6 subresources and writes a 6x upload buffer -- which
     * crashes. */
    if (t->res && (t->w != w || t->h != h || t->fmt != fmt || t->cube != cube
                   || t->rw != rw || t->rh != rh || t->rfmt != dxfmt)) {
        retire_com(t->res); t->res = NULL;
        if (t->up) { retire_com(t->up); t->up = NULL; }
    }
    if (!t->res) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = rw; td.Height = rh;
        td.DepthOrArraySize = cube ? 6 : 1;   /* cube = 6 array slices */
        td.MipLevels = 1;
        td.Format = dxfmt; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&t->res)))
            return -1;
        t->rw = rw; t->rh = rh; t->rfmt = dxfmt;
        fresh = 1;
    }
    /* Stage the decoded image in the ring, or in the slot's own upload
     * buffer when the ring is full or could not be made. */
    const u32 up_rows = tp ? tpi.rows0 : (dxt ? blkrows : h);
    const u64 up_bytes = (u64)pitch * up_rows * (cube ? 6 : 1);
    const u32 fi = s_d3d.frame_index;
    if (!s_d3d.tex_ring) {
        D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (u64)TEX_RING_PART * FRAME_COUNT;
        bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* rp = NULL; D3D12_RANGE nr0 = {0, 0};
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_ring))) {
            if (SUCCEEDED(s_d3d.tex_ring->lpVtbl->Map(s_d3d.tex_ring, 0, &nr0, &rp)) && rp)
                s_d3d.tex_ring_ptr = (u8*)rp;
            else { s_d3d.tex_ring->lpVtbl->Release(s_d3d.tex_ring); s_d3d.tex_ring = NULL; }
        }
    }
    ID3D12Resource* up_res = NULL;
    u64 up_base = 0;
    const u64 ring_at = (s_d3d.tex_ring_used[fi] + 511u) & ~(u64)511u;   /* placement alignment */
    if (s_d3d.tex_ring_ptr && ring_at + up_bytes <= TEX_RING_PART) {
        up_res = s_d3d.tex_ring;
        up_base = (u64)fi * TEX_RING_PART + ring_at;
        s_d3d.tex_ring_used[fi] = ring_at + up_bytes;
    } else {
        if (t->up && gpu_pipeline_on()) { retire_com(t->up); t->up = NULL; }   /* Round 44: never Map over an in-flight copy */
        if (!t->up) {
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = up_bytes;
            bd.Height = 1; bd.DepthOrArraySize = 1;
            bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&t->up)))
                return -1;
        }
        up_res = t->up;
    }
    rdoc_name((ID3D12Object*)t->res, "gtex 0x%08X fmt %02X %ux%u%s", off, fmt, w, h, cube ? " cube" : "");

    void* mapped = NULL; D3D12_RANGE nr = {0,0};
    if (up_res == s_d3d.tex_ring) mapped = s_d3d.tex_ring_ptr + up_base;
    else if (FAILED(t->up->lpVtbl->Map(t->up, 0, &nr, &mapped)) || !mapped) return -1;
    if (tp) {   /* replacement: DDS level 0, row by row, into the pitch-aligned upload rows */
        for (u32 y = 0; y < up_rows; y++)
            memcpy((u8*)mapped + (size_t)y * pitch,
                   s_texpack_buf + tpi.data_offset + (size_t)y * tpi.row_pitch0, tpi.row_pitch0);
    }
    { static int _tp=0; if (env_str("RTT_DUMP", &s_env_rtt_dump) && PS3_LOG_FIRST(_tp, 6)) {
        const u8* sp = vm_base + off;
        fprintf(stderr, "[TEXUP] off=0x%X fmt=0x%X row0:", off, fmt);
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[_b]);
        fprintf(stderr, "  row240:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+_b]);
        fprintf(stderr, "  mid:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+320*bpp+_b]);
        fprintf(stderr, "%s", "\n");
    } }
    /* Swizzled (LN bit 0x20 clear): texels live in Morton/Z-order, not rows.
     * Uploading them as linear rows produced the diagonal-stripe garbage on
     * LBP's loading screen (every texture there is 0x85 swizzled). POT dims
     * only -- the hardware requires that for swizzled textures anyway. */
    int swz = tl.swizzled;
    /* Cube textures store their 6 faces consecutively. Convert each into its own
     * slice of the upload buffer; the conversion below is unchanged and simply
     * runs once per face with off/mapped rebased. */
    const u32 _face_rows  = dxt ? blkrows : h;
    /* The face stride is NOT one mip-0 image: RSX stores each cube face as its
     * own complete mip pyramid, so face f starts a whole pyramid (128-byte
     * aligned) in. Assuming mip-0-sized strides made face 1 land inside face 0's
     * mip chain -- which is exactly what the dumps showed, every face after the
     * first a progressively smaller copy of the first. */
    u32 _face_bytes = dxt ? (blkrow * blkrows) : (w * h * bpp);
    if (cube) {
        u32 total = 0;
        for (u32 lw = w, lh = h, l = 0; l < (mips ? mips : 1u); l++) {
            total += dxt ? (((lw + 3) / 4) * (bpp == 8 ? 16u : 8u) * ((lh + 3) / 4))
                         : (lw * lh * bpp);
            /* No level below 1x1: RPCS3 fragment_texture::get_exact_mipmap_count
             * clamps the chain the same way, so an over-declared mip count
             * cannot shift cube faces 1..5 off their 128-byte stride. */
            if (lw == 1 && lh == 1) break;
            if (lw > 1) lw >>= 1;
            if (lh > 1) lh >>= 1;
        }
        _face_bytes = (total + 127u) & ~127u;
    }
    const u32 _nfaces     = cube ? 6u : 1u;
    const u32 _ndec       = tp ? 0u : _nfaces;   /* a replacement is already decoded above */
    const u32 _off0 = off; u8* const _map0 = (u8*)mapped;
    for (u32 _f = 0; _f < _ndec; _f++) {
    off    = _off0 + _f * _face_bytes;
    if (cube && getenv("CUBEDBG")) { u32 _s=0; const u8* _p = vm_base + off;
        for (u32 _i = 0; _i < _face_bytes; _i += 97) _s = _s*131 + _p[_i];
        fprintf(stderr, "[CUBEFACE] f=%u off=0x%X bytes=%u bpp=%u swz=%d csum=%08X%c",
                _f, off, _face_bytes, bpp, swz, _s, 10); }
    mapped = _map0 + (u64)_f * pitch * _face_rows;
    /* Pixel conversion -- deswizzle, channel order, block copy -- is RSX
     * semantics and lives in rsx_texture_layout.c, so a second backend gets
     * it by calling this rather than porting the loops again. */
    rsx_texture_decode(mapped, pitch, vm_base + off, w, h, &tl,
                       rsx_texture_argb_is_rgba());

    /* The diagnostics below only apply to the linear 8-bit case (Bink video
     * planes); they used to sit inside that branch of the conversion. */
    if (!tl.compressed && tl.bytes_per_texel == 1 && !tl.swizzled) {
        /* MOVIE_FIND=1: when a 640x360 movie plane uploads ZERO, scan a wide
         * guest window for the REAL frame (a 640-wide region with content) so
         * we learn where the video decode actually wrote vs where the texture
         * points -- ends the frame-buffer-address guessing. */
        if (getenv("MOVIE_FIND") && w == 640 && h == 360) {
            extern uint8_t* vm_base;
            const u8* here = vm_base + off;
            u32 hz = 0; for (u32 i=0;i<w*h;i+=137) if (here[i]) { hz=1; break; }
            static int _mf = 0;
            if (!hz && PS3_LOG_FIRST(_mf, 3)) {
                fprintf(stderr, "[movie-find] bound plane ea=0x%X is ZERO; full scan...\n", off);
                /* Scan FULL VRAM + main heap in 0x8000 steps for a 640x360
                 * content block -- NO early cap (the previous found<6 stopped in
                 * the low-VRAM display buffers before ever reaching the movie
                 * region ~0x40E80000). Report the near-plane hits explicitly so
                 * ring-desync (frame present at a DIFFERENT slot) is separable
                 * from decode-never-ran (region entirely zero). */
                struct { u32 lo, hi; const char* tag; } rng[] = {
                    {0x40000000u, 0x41000000u, "VRAM"}, {0x00100000u, 0x10000000u, "MAIN"},
                    {0x48000000u, 0x4A000000u, "BINK"} };  /* Bink working set (handle ~0x4849E760, SPU I/O 0x4847/0x4945) */
                u32 plane_lo = (off > 0x400000u) ? off - 0x400000u : 0;
                u32 plane_hi = off + 0x400000u;
                int found = 0, nearc = 0;
                for (int r = 0; r < (int)(sizeof(rng)/sizeof(rng[0])); r++) {
                    u32 best_a = 0, best_nz = 0; u32 best_span = 0;
                    for (u32 a = rng[r].lo; a + w*h < rng[r].hi; a += 0x8000) {
                        const u8* p = vm_base + a;
                        u32 nz = 0; u8 mn2 = 255, mx2 = 0;
                        for (u32 i = 0; i < w*h; i += 257) { u8 v = p[i]; if (v) nz++; if (v<mn2) mn2=v; if (v>mx2) mx2=v; }
                        u32 span = mx2 - mn2;
                        if (nz > best_nz) { best_nz = nz; best_a = a; best_span = span; }
                        if (nz > 400 && span > 60) {  /* looks like image content */
                            int isnear = (a >= plane_lo && a <= plane_hi);
                            if (isnear) nearc++;
                            if (found < 40)
                                fprintf(stderr, "[movie-find]   CONTENT @0x%08X (%s) nz=%u span=%u%s\n",
                                        a, rng[r].tag, nz, span, isnear ? " <== NEAR bound plane" : "");
                            found++;
                        }
                    }
                    /* Always report the densest block in this range even below the
                     * content threshold -- the MM intro fades in from black, so the
                     * real first frames are low-span and would otherwise be invisible. */
                    fprintf(stderr, "[movie-find]   %s best @0x%08X nz=%u span=%u%s\n",
                            rng[r].tag, best_a, best_nz, best_span,
                            (best_a >= plane_lo && best_a <= plane_hi) ? " <== NEAR bound plane" : "");
                    /* Dump the densest block as a 640x360 grayscale BMP so the
                     * "is this the decoded movie frame" question is answered by
                     * eye. One dump per range per process. */
                    if (best_nz > 400 && best_span > 40) {
                        static int _bd[4] = {0,0,0,0};
                        if (r < 4 && !_bd[r]) { _bd[r] = 1;
                            const u8* sp = vm_base + best_a;
                            char pn[128];
                            snprintf(pn, sizeof(pn), "binkscan_%s_%08X.bmp", rng[r].tag, best_a);
                            FILE* f = fopen(pn, "wb");
                            if (f) {
                                u32 rowb = w*3, rowp = (rowb+3)&~3u, fsz = 54 + rowp*h;
                                u8 hd[54] = {'B','M'};
                                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                                hd[10]=54; hd[14]=40;
                                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                                hd[26]=1; hd[28]=24;
                                fwrite(hd,1,54,f);
                                for (int y=(int)h-1; y>=0; y--) {
                                    const u8* srow = sp + (u64)y*w;
                                    for (u32 x=0;x<w;x++){ u8 px[3]; px[0]=px[1]=px[2]=srow[x]; fwrite(px,1,3,f); }
                                    { u8 z[3]={0,0,0}; fwrite(z,1,rowp-rowb,f); }
                                }
                                fclose(f);
                                fprintf(stderr, "[movie-find]   dumped %s\n", pn);
                            }
                        }
                    }
                }
                fprintf(stderr, "[movie-find]   total=%d near-plane=%d (window 0x%X..0x%X)\n",
                        found, nearc, plane_lo, plane_hi);
                if (!found) fprintf(stderr, "[movie-find]   no 640x360 content block (>thresh) found anywhere\n");
            }
        }
        /* TEX_SAVE=1: also dump wide B8 uploads (Bink video planes are B8 --
         * the Y plane IS the movie frame in grayscale) + a content stat, so
         * "is the decoder producing pixels" is answerable by looking at a BMP. */
        if (getenv("TEX_SAVE") && w >= 256) {
            static int _bs = 0;
            const u8* sp = vm_base + off;
            u32 nz = 0; u8 mn = 255, mx = 0;
            for (u32 i = 0; i < w * h; i += 17) {
                u8 v = sp[i]; if (v) nz++; if (v < mn) mn = v; if (v > mx) mx = v;
            }
            fprintf(stderr, "[TEXB8] off=0x%X %ux%u nz=%u/%u min=%u max=%u\n",
                    off, w, h, nz, (w * h) / 17, mn, mx);
            if (_bs < 8 && mx > mn) { _bs++;
                char pn[128];
                snprintf(pn, sizeof(pn), "texb8_%08X_%ux%u_%d.bmp", off, w, h, _bs);
                FILE* f = fopen(pn, "wb");
                if (f) {
                    u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                    u32 fsz = 54 + rowp * h;
                    u8 hd[54] = {'B','M'};
                    hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                    hd[10]=54; hd[14]=40;
                    hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                    hd[26]=1; hd[28]=24;
                    fwrite(hd, 1, 54, f);
                    for (int y = (int)h - 1; y >= 0; y--) {
                        const u8* srow = sp + (u64)y * w;
                        for (u32 x = 0; x < w; x++) {
                            u8 px[3]; px[0]=px[1]=px[2]=srow[x];
                            fwrite(px, 1, 3, f);
                        }
                        { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                    }
                    fclose(f);
                    fprintf(stderr, "[TEX_SAVE] %s\n", pn);
                }
            }
        }
    }
    /* TEX_SAVE=1: dump the first few converted ARGB uploads as BMPs (rgb +
     * alpha channel separately) -- ground-truth for "is the guest texture
     * wrong or is the sampling wrong" questions (wave's hue palette). */
    if (argb && _f + 1 == _nfaces && getenv("TEX_SAVE")) { static int _ts = 0; if (_ts < 8) { _ts++;
        /* For a cube, write every face: the point of the dump is to check the
         * assumed 6-face layout against the game's cubemap art. */
        for (u32 _face = 0; _face < _nfaces; _face++)
        for (int pass = 0; pass < 2; pass++) {
            char pn[128];
            if (_nfaces > 1)
                snprintf(pn, sizeof(pn), "cube_%08X_%ux%u_f%u_%s.bmp", _off0, w, h,
                         _face, pass ? "a" : "rgb");
            else
                snprintf(pn, sizeof(pn), "tex_%08X_%ux%u_%s.bmp", off, w, h,
                     pass ? "a" : "rgb");
            FILE* f = fopen(pn, "wb");
            if (f) {
                u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                u32 fsz = 54 + rowp * h;
                u8 hd[54] = {'B','M'};
                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                hd[10]=54; hd[14]=40;
                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                hd[26]=1; hd[28]=24;
                fwrite(hd, 1, 54, f);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = _map0 + (u64)_face * pitch * _face_rows
                                     + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        u8 px[3];
                        if (pass) { px[0]=px[1]=px[2]=srow[x*4+3]; }
                        else { px[0]=srow[x*4+2]; px[1]=srow[x*4+1]; px[2]=srow[x*4+0]; }
                        fwrite(px, 1, 3, f);
                    }
                    { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                }
                fclose(f);
                fprintf(stderr, "[TEX_SAVE] %s\n", pn);
            }
        }
    } }
    /* TEX_AVGDBG=1: one line per distinct bound texture offset with its average
     * source colour. duck.tga is overwhelmingly yellow (avg ~243,191,23), so this
     * says whether the duck's image is bound at all -- and if it is, the duck is
     * being drawn somewhere and the question is where, not whether. */
    { static int avgd = -1;
      if (avgd < 0) { const char* e = getenv("TEX_AVGDBG"); avgd = e ? atoi(e) : 0; }
      if (avgd && !dxt && bpp == 4) {
        static u32 seen[64]; static int nseen = 0;
        int known = 0;
        for (int i2 = 0; i2 < nseen; i2++) if (seen[i2] == off) { known = 1; break; }
        if (!known && nseen < 64) {
            seen[nseen++] = off;
            /* Report the source as R,G,B,A -- the layout TEX_RGBA uploads (PSGL
             * writes GL_RGBA/UNSIGNED_INT_8_8_8_8, so bytes land R,G,B,A). Alpha
             * matters as much as colour here: a blended surface whose alpha is a
             * flat 255 renders opaque no matter how correct the blend state is. */
            u64 sr = 0, sg = 0, sb = 0, sa = 0; u32 cnt = 0, amin = 255, amax = 0;
            for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
                const u8* q = vm_base + off + i2;
                sr += q[0]; sg += q[1]; sb += q[2]; sa += q[3]; cnt++;
                if (q[3] < amin) amin = q[3];
                if (q[3] > amax) amax = q[3];
            }
            if (cnt) fprintf(stderr, "[TEXAVG] raw=0x%08X %4ux%-4u fmt=0x%02X"
                                     " avgRGBA=(%3u,%3u,%3u,%3u) alpha[%u..%u]%c",
                             key_off, w, h, fmt, (u32)(sr/cnt), (u32)(sg/cnt),
                             (u32)(sb/cnt), (u32)(sa/cnt), amin, amax, 10);
        }
      } }
    /* Content-identify the duck's texture so filters can say "duck". */
    if (!dxt && bpp == 4 && w == 512 && h == 512 && s_duck_raw != key_off) {
        u64 ar = 0, ag = 0, ab = 0; u32 n = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 211) {
            const u8* q = vm_base + off + i2;
            ar += q[0]; ag += q[1]; ab += q[2]; n++;
        }
        if (n && ar/n > 200 && ag/n > 140 && ab/n < 90) {
            s_duck_off = key_off;
            { static u32 last = 0; if (last != key_off) { last = key_off;
                fprintf(stderr, "[DUCKTEX] resolved=0x%08X identified by content%c", key_off, 10); } }
        }
    }
    /* TEX_HILITE=1: paint the duck's texture pure red. duck.tga is overwhelmingly
     * yellow (avg 243,191,23); with the R,G,B,A source order that is bytes
     * s[0] high, s[1] mid, s[2] low. Flooding it with an unmistakable colour
     * answers "where on screen is the duck drawn" directly, which neither the
     * vertex data nor a pixel count can. Diagnostic only. */
    { static int hil = -1;
      if (hil < 0) { const char* e = getenv("TEX_HILITE"); hil = e ? atoi(e) : 0; }
      if (hil && !dxt && bpp == 4 && w == 512 && h == 512) {
        u64 sr = 0, sg = 0, sb = 0; u32 cnt = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
            const u8* q = vm_base + off + i2;
            sr += q[0]; sg += q[1]; sb += q[2]; cnt++;
        }
        if (cnt) {
            u32 ar = (u32)(sr/cnt), ag = (u32)(sg/cnt), ab = (u32)(sb/cnt);
            if (ar > 200 && ag > 140 && ab < 90) {
                for (u32 y = 0; y < h; y++) {
                    u8* drow = (u8*)mapped + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                        drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                    }
                }
                { static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
                    fprintf(stderr, "[TEXHILITE] duck texture off=0x%08X avg=(%u,%u,%u) -> red%c",
                            off, ar, ag, ab, 10); }
            }
        }
      } }
    /* TEX_MARKEMPTY=1: paint any texture whose guest source is entirely zero a
     * flat magenta instead of uploading the empty bytes. An unresolved texture
     * and a legitimately black surface are indistinguishable on screen, so this
     * says WHICH geometry is missing its image -- diagnostic only. */
    { static int mark = -1;
      if (mark < 0) { const char* e = getenv("TEX_MARKEMPTY"); mark = e ? atoi(e) : 0; }
      if (mark && !dxt) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i2 = 0; i2 < sz && i2 < 0x40000u; i2 += 61) if (vm_base[off + i2]) nz++;
        if (!nz) {
            for (u32 y = 0; y < h; y++) {
                u8* drow = (u8*)mapped + (u64)y * pitch;
                for (u32 x = 0; x < w; x++) {
                    /* Pure RED. Magenta collided with this title's wall tint,
                     * so the marker was indistinguishable from real geometry. */
                    drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                    drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                }
            }
            { static int _n = 0; if (PS3_LOG_FIRST(_n, 8))
                fprintf(stderr, "[TEXEMPTY] off=0x%08X %ux%u fmt=0x%02X -> magenta%c",
                        off, w, h, fmt, 10); }
        }
      } }
    }   /* end per-face conversion */
    off = _off0; mapped = _map0;
    if (up_res != s_d3d.tex_ring) t->up->lpVtbl->Unmap(t->up, 0, NULL);

    if (!fresh) {   /* reused resource: PSR -> COPY_DEST first */
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = t->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = up_res; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format   = dxfmt;
    src.PlacedFootprint.Footprint.Width    = rw;
    src.PlacedFootprint.Footprint.Height   = rh;
    src.PlacedFootprint.Footprint.Depth    = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    for (u32 _f = 0; _f < _nfaces; _f++) {
        dst.SubresourceIndex        = _f;      /* cube face = array slice */
        src.PlacedFootprint.Offset  = up_base + (u64)_f * pitch * _face_rows;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    }
    {
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    t->off = off; t->key = key_off; t->w = w; t->h = h; t->fmt = fmt;
    t->cube = cube; t->used = 1;
    { u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
      t->csum = TEX_CSUM(vm_base + off, nb); }
    #undef TEX_CSUM
    return slot;
}

/* ---------------------------------------------------------------------------
 * Render-to-texture: offscreen RT pool.
 *
 * Draws/clears targeting a non-display surface (SET_SURFACE_COLOR_xOFFSET
 * not registered via cellGcmSetDisplayBuffer) render into a pooled RGBA8
 * texture keyed by the surface's resolved vm offset; a later draw binding a
 * texture at that offset samples the RT directly instead of guest memory.
 * RGBA8 for every RT (even half-float guest surfaces) keeps the existing
 * PSO/RTV formats -- values clamp to [0,1], which demosaic's RGB data fits.
 * -----------------------------------------------------------------------*/

/* Snapshot the VP constant bank + viewport epilogue for one draw into its
 * vp_cb slot. Runs at record time so every draw keeps the constants that
 * were live when the guest issued it. */
/* DES_CB_DEDUP (default OFF; DES_CB_DEDUP=1 = on, original path otherwise).
 * vp_record_cb builds each per-draw slot into a static staging buffer. If the
 * bytes equal the last slot written THIS frame (exact memcmp against a 8448 B
 * copy held in CPU memory), the draw reuses that earlier slot and the
 * write-combined memcpy is skipped. Any mismatch writes the slot as before.
 * Per frame: the last-slot indices are invalidated in render_frame. Total
 * extra RAM: 4 x 8448 B (two stages, two last-copies). */
static int s_cbd_on = -1;
static u32 s_cbd_vp_skip = 0, s_cbd_fp_skip = 0;   /* [CBDEDUP] window */
static u32 s_cbd_vp_slot = 0xFFFFFFFFu, s_cbd_fp_slot = 0xFFFFFFFFu;
static unsigned char s_cbd_vp_stage[VP_CB_STRIDE], s_cbd_vp_last[VP_CB_STRIDE];
static unsigned char s_cbd_fp_stage[VP_FPCB_STRIDE], s_cbd_fp_last[VP_FPCB_STRIDE];
static int cbd_enabled(void)
{
    if (s_cbd_on < 0) {
        const char* e = getenv("DES_CB_DEDUP");
        s_cbd_on = (e && e[0] == '1');
    }
    return s_cbd_on;
}
/* Task 2.1: the VP-bank memo (see VPGenMemo). Its frame key is s_vp_frame_seq,
 * a monotonic counter bumped here, NOT s_d3d.frame_count: frame_count is reset
 * to 0 by the once-a-second FPS tick in d3d12_present, so two different frames
 * could carry the same value and a stale memo could alias across them. The memo
 * is also invalidated here, so no slot is reused from a previous frame. */
typedef struct {
    const rsx_state* st; u32 gen; u32 frame; u32 parity; u32 slot;
    int vs_idx; u32 vp_gen; int uses_c03; int valid;
} VPGenMemo;
static VPGenMemo s_vpg;
static u32 s_vp_frame_seq = 0;

/* Task 1: FP inline-constant layout cache. rsx_fp_const_layout walks a program's
 * ucode once per frame and keeps where each constant block sits; later draws of
 * the same program in that frame re-read only those blocks (live values, so an
 * in-place patch still reaches the shader). The layout is keyed by the program's
 * guest offset and by s_vp_frame_seq. That is the one approximation: the
 * instruction words are re-validated once per program per frame, not on every
 * draw. Ucode rewritten in place within a single frame at the same offset would
 * be seen next frame, not on the draw that follows the write. */
#define FPK_LAYOUT_N 256u
typedef struct { u32 foff, seq, n; int valid; u32 offs[D3D12_FP_MAX_CONSTS]; } FpkLayout;
static FpkLayout s_fpk_layout[FPK_LAYOUT_N];
static u32 s_fpk_walks = 0, s_fpk_hits = 0;   /* [FIFO-SPLIT] window */
static int fpk_extract(const u8* ucode, u32 foff, float* ts, u32 seq)
{
    FpkLayout* L = &s_fpk_layout[(foff >> 4) & (FPK_LAYOUT_N - 1u)];
    if (!L->valid || L->foff != foff || L->seq != seq) {
        L->n = (u32)rsx_fp_const_layout(ucode, D3D12_FP_MAX_BYTES, L->offs, (int)D3D12_FP_MAX_CONSTS);
        L->foff = foff; L->seq = seq; L->valid = 1;
        s_fpk_walks++;
    } else {
        s_fpk_hits++;
    }
    rsx_fp_read_consts_at(ucode, L->offs, (int)L->n, ts);
    return (int)L->n;
}

static void cbd_frame_begin(void)
{
    s_cbd_vp_slot = s_cbd_fp_slot = 0xFFFFFFFFu;
    s_vpg.valid = 0;
    s_vp_frame_seq++;
}

/* Task 1a: O(1) VP-bank reuse. The VP bank is a pure function of
 * st->vertex_constants, the viewport arrays, the VP program identity (vs_idx,
 * vp_gen, uses_c03) and the DES_* debug toggles. rsx_commands.c bumps
 * st->vp_cb_gen at every write to those inputs, so within one frame a draw whose
 * (state, generation, program) matches the previous VP write reuses that slot
 * with no staging, no memcmp and no write-combined copy. DES_VP_CB_GEN=0 turns
 * this off. DBG_ZOOM (debug camera) reads live lock state, so it disables it. */
static u32 s_vpg_skips = 0, s_vpg_writes = 0;   /* [VPCBGEN] window */

static int vp_cb_gen_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DES_VP_CB_GEN");
        const char* z = getenv("DBG_ZOOM");
        on = (e && e[0] == '0') ? 0 : 1;
        if (z && z[0]) on = 0;
    }
    return on;
}

/* Round 39 VP_CONST_RUNS (DES_VP_CONST_RUNS, default 1; =0 copies all 512 slots, as before). Returns how many
 * constant slots this draw copies into vp_cb. Anything unknown copies the whole bank: no VS entry (vs_idx out of
 * range), an entry without a count, or a debug dump that reads the bank (VP_MVP, RSX_DBG_CB). */
static int vp_copy_slots(int vs_idx)
{
    static int on = -1, dbg = -1;
    if (on < 0)  { const char* e = getenv("DES_VP_CONST_RUNS"); on = !(e && e[0] == '0'); }
    if (dbg < 0) { dbg = (getenv("VP_MVP") || getenv("RSX_DBG_CB")) ? 1 : 0; }
    if (!on || dbg) return RSX_MAX_VERTEX_CONSTANTS;
    if (vs_idx < 0 || vs_idx >= s_d3d.vp_vs_n) return RSX_MAX_VERTEX_CONSTANTS;
    const int n = s_d3d.vp_vs[vs_idx].const_n;
    return (n > 0 && n <= RSX_MAX_VERTEX_CONSTANTS) ? n : RSX_MAX_VERTEX_CONSTANTS;
}

static void vp_record_cb_body(u32 slot, int vs_idx, D3D12DrawRecord* dr);
static void vp_record_cb(u32 slot, int vs_idx, D3D12DrawRecord* dr)
{
    const double t0 = perf_detail_on() ? perf_now() : 0.0;
    vp_record_cb_body(slot, vs_idx, dr);
    if (perf_detail_on()) s_fs_vpcb += perf_now() - t0;
}
static void vp_record_cb_body(u32 slot, int vs_idx, D3D12DrawRecord* dr)
{
    const rsx_state* st = CUR_RST;
    if (!s_d3d.vp_cb_mapped || !st || slot >= MAX_DRAWS) return;
    /* b1 per-draw FP slot -- exactly the layout rsx_fp_decompile_buffered_ex
     * compiles the shader against (rsx_fp_decompiler.c, buffered preamble):
     *   float4 fp_constants[N];  N = inline-constant count (min 1, <=128)
     *   float4 fp_alpha;        x = alpha ref, y = WPOS window height (0 =
     *                           host position -> identity), z = pixel-center
     *                           bias (0 = HALF), w = 0
     * fp_constants[] is re-read from guest ucode on every draw, so a title
     * that patches exposure/lighting in place (Demon's Souls' Tutorial final
     * mul: exposure=0 in the dumped bytes, live value at render time) updates
     * the bound constant with NO recompile -- ucode_hash skips constant slots.
     * The old texscale[4] + alphatest fill sat at these offsets, but no
     * generated shader ever declared or read them (the UNNORM texscale
     * rewrite fails to compile with or without the fill), so it is gone
     * rather than shadowing fp_k. */
    const int cbd_on = cbd_enabled();
    if (dr) dr->fpcb_slot = slot;
    if (s_d3d.vp_fpcb_mapped) {
        float* ts = cbd_on ? (float*)s_cbd_fp_stage
            : (float*)((char*)s_d3d.vp_fpcb_mapped
                + ((u64)BK->vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE);
        u32 fp_n = 0;
        /* Informational only: D3D12 has no fixed alpha test; guest FPs
         * discard on it dynamically (wave's colour wheel is a disc). */
        if (dr && !env_on("NO_ALPHATEST", &s_env_noalphatest)) {
            static int _at = 0;
            if (((dr->alpha_ctl >> 16) & 1u) && PS3_LOG_FIRST(_at, 4))
                printf("[ALPHATEST] enable func=%u ref=%u\n",
                       (dr->alpha_ctl >> 8) & 0xFFu, dr->alpha_ctl & 0xFFu);
        }

        /* fp_constants[]: the program's inline fragment constants, re-read
         * from the guest ucode every draw. The walk order is emit_src's
         * constant_slot order, so index i names the same slot in both. */
        if (dr && dr->fp_addr) {
            extern uint8_t* vm_base;
            extern u32 cellGcmResolveLocated(int, u32);
            u32 foff = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1,
                                             dr->fp_addr & ~0x3u);
            /* D3D12_FP_MAX_CONSTS = walk maximum (16384/32 = 512), matching
             * the declared fp_constants[] length so fp_alpha lands at 4*N. */
            if (vm_base && foff != 0xFFFFFFFFu)
                { const double tf0 = perf_detail_on() ? perf_now() : 0.0;
                  fp_n = (u32)fpk_extract(vm_base + foff, foff, ts, s_vp_frame_seq);
                  if (perf_detail_on()) s_fs_fpcb += perf_now() - tf0; }
            /* FPK_DBG=1: the fragment constants as the shader will see them.
             * A program whose only output is fp_k[0].xxxx renders black if
             * those constants never arrive, which looks identical from the
             * outside to geometry that never rasterised. */
            { static int fk = -1; if (fk < 0) fk = getenv("FPK_DBG") ? 1 : 0;
              static int n = 0;
              if (fk && n < 12 && dr->fp_addr != 0x00EC2B02u) { n++;
                  fprintf(stderr, "[FPK] tex0=0x%08X fp=0x%08X k0=(%g %g %g %g)"
                                  " k1=(%g %g %g %g)%c",
                          dr->tex[0].raw, dr->fp_addr,
                          ts[0], ts[1], ts[2], ts[3],
                          ts[4], ts[5], ts[6], ts[7], 10);
                  const u32 raw = dr->fp_addr & ~0x3u;
                  const u32 ea_main  = cellGcmResolveLocated(0, raw);
                  const u32 ea_local = cellGcmResolveLocated(1, raw);
                  fprintf(stderr, "[FPK]   ucode main@0x%08X:", ea_main);
                  for (int b = 0; b < 48; b++) fprintf(stderr, "%s%02X", (b%16)?" ":"  |", vm_base[ea_main + b]);
                  fputc(10, stderr); }
              /* distinct fragment programs seen -- if every draw shares one,
               * SET_SHADER_PROGRAM is not being tracked per draw. */
              if (fk) { static u32 seen[16]; static int ns = 0; int f = 0;
                  for (int q = 0; q < ns; q++) if (seen[q] == dr->fp_addr) f = 1;
                  if (!f && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[FPK] distinct fp #%d = 0x%08X%c", ns, dr->fp_addr, 10); } } }
            /* [FPCONST] live inline constants for the Tutorial final-mul
             * program: the LAST constant in walk order is the one the final
             * MUL multiplies by (.xxxx reads the x lane = exposure). Logged
             * ONLY when requested -- FPCONST_FP=<hex fp> in des.ini (e.g.
             * FPCONST_FP=01569101) -- because release logs are write-through
             * and this fired per matching draw. Capped: first 20 matching
             * draws, then every 500th. ea= is the local-memory EA the ucode
             * lives at: pair it with GCM2D_WATCH=<ea>,1000 to trace the
             * game's constant patches (cellGcmSetFragmentProgramParameter ->
             * NV3062+NV308A inline writes land here or nowhere; NV0039 is
             * unimplemented -> [GCM2D-UNH]). */
            { static int init = 0; static u32 want = 0;
              static u32 seen_c = 0;
              if (!init) {
                  const char* e = getenv("FPCONST_FP");
                  if (e) want = (u32)strtoul(e, NULL, 16);
                  init = 1;
              }
              if (want && dr->fp_addr == want) {
                  if (seen_c < 20u || (seen_c % 500u) == 0u) {
                      const float* lc = &ts[4u * (fp_n ? fp_n : 1u) - 4u];
                      fprintf(stderr,
                              "[FPCONST] fp=0x%08X ea=0x%08X n=%u last=(%g, %g, %g, %g)%c",
                              dr->fp_addr, foff, fp_n,
                              lc[0], lc[1], lc[2], lc[3], 10);
                  }
                  seen_c++;
              } }
            /* FP_EXP_TEST=1 (des.ini, OFF by default): A/B substitute
             * x = 1.5 wherever a constant looks like the Tutorial exposure
             * sentinel -- |y-2| < 0.01 && |w-1| < 0.01, whatever x and z
             * are. [FPCONST] shows the live pair at fp_constants[n-2] is
             * (0.173901, 2, 0.173901, 1); the old exact (0,2,0,1) match
             * therefore never fired (zero [FPEXP] on Xbox capture 0b83497b).
             * Applied at CB upload time only -- guest memory is untouched,
             * so the next draw re-evaluates. */
            { static int xet = -1;
              if (xet < 0) { const char* e = getenv("FP_EXP_TEST"); xet = e ? atoi(e) : 0; }
              if (xet && fp_n >= 1u) {
                  /* The sentinel sits at BOTH fp_constants[n-2] (the MUL's
                   * .xxxx) and fp_constants[n-1] (the DIV's .yyyy) of the
                   * exposure chain (fp_01569101.hlsl:59-60) -- scan ALL
                   * count slots, not only the final one. Log the first hit
                   * per program once as [FPEXP], with the x it replaced. */
                  for (u32 xi = 0; xi < fp_n; xi++) {
                      float* lk = &ts[4u * xi];
                      if (fabsf(lk[1] - 2.0f) < 0.01f &&
                          fabsf(lk[3] - 1.0f) < 0.01f) {
                          float was_x = lk[0];
                          lk[0] = 1.5f;
                          { static u32 seen_fp[16]; static int ns;
                            u32 fpa_ = dr ? dr->fp_addr : 0;
                            int dup = 0;
                            for (int j = 0; j < ns; j++)
                                if (seen_fp[j] == fpa_) dup = 1;
                            if (!dup && ns < 16) {
                                seen_fp[ns++] = fpa_;
                                fprintf(stderr, "[FPEXP] fp=0x%08X i=%u was_x=%g -> 1.5%c",
                                        fpa_, (unsigned)xi, (double)was_x, 10);
                            } }
                          break;
                      }
                  }
              } }
            /* [FPEXP-VAL] ON by default: first 5 draws of the two Tutorial
             * programs -- the exact float4s uploaded to vp_fpcb for
             * fp_constants[n-2] (exposure MUL .xxxx) and [n-1] (DIV .yyyy).
             * Printed after FP_EXP_TEST, so this is byte-for-byte what the
             * GPU receives. */
            { static u32 _nv11;
              if ((dr->fp_addr == 0x01569101u || dr->fp_addr == 0x01579B01u) &&
                  fp_n >= 2u && _nv11 < 5u) {
                  const float* c2 = &ts[4u * (fp_n - 2u)];
                  const float* c1 = &ts[4u * (fp_n - 1u)];
                  _nv11++;
                  fprintf(stderr,
                          "[FPEXP-VAL] fp=0x%08X n=%u c[n-2]=(%g, %g, %g, %g)"
                          " c[n-1]=(%g, %g, %g, %g)%c",
                          dr->fp_addr, fp_n,
                          (double)c2[0], (double)c2[1], (double)c2[2], (double)c2[3],
                          (double)c1[0], (double)c1[1], (double)c1[2], (double)c1[3],
                          10);
              } }
        }
        /* fp_alpha sits at float 4*N (N = declared fp_constants size, min 1)
         * -- the preamble's byte layout, matched by the fill above. */
        { u32 nslots = fp_n ? fp_n : 1u;
          if (!fp_n) { for (u32 i = 0; i < 8u; i++) ts[i] = 0.0f; }
          float* fpa = &ts[4u * nslots];
          fpa[0] = dr ? (float)(dr->alpha_ctl & 0xFFu) / 255.0f : 0.0f;
          fpa[1] = 0.0f;   /* WPOS window height: 0 = host position (identity) */
          fpa[2] = 0.0f;   /* pixel-center bias: 0 = HALF centers */
          fpa[3] = 0.0f; }
    }
    /* Task 1a: reuse the VP slot written earlier this frame when no VP input
     * has changed since (see VPGenMemo). Only on the direct path: DES_CB_DEDUP
     * stages and compares its own copy. */
    const int uses_c03_now = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                                 ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    const int vpg_on = dr && !cbd_on && vp_cb_gen_on();
    int vpg_hit = 0;
    if (vpg_on && st->vp_cb_gen != 0 && s_vpg.valid && s_vpg.st == st &&
        s_vpg.gen == st->vp_cb_gen && s_vpg.frame == s_vp_frame_seq &&
        s_vpg.parity == (u32)BK->vp_parity && s_vpg.vs_idx == vs_idx &&
        s_vpg.vp_gen == s_d3d.vp_gen && s_vpg.uses_c03 == uses_c03_now) {
        dr->cb_slot = s_vpg.slot;
        s_vpg_skips++;
        vpg_hit = 1;
    }
    if (!vpg_hit) {
    char* dst = cbd_on ? (char*)s_cbd_vp_stage
        : (char*)s_d3d.vp_cb_mapped + ((u64)BK->vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE;
    /* Round 39 VP_CONST_RUNS: copy only the slots this program reads. The viewport tail below is at fixed
     * slots 512..515 and is written regardless, so a trimmed bank never leaves it stale. */
    memcpy(dst, st->vertex_constants, (size_t)vp_copy_slots(vs_idx) * 16);
    /* VP_MVP=<N>: the constant bank as the shader will see it, for the first N
     * draws. A snapshot taken from a stale rsx_state looks exactly like a broken
     * vertex program from the outside -- both give zero fragments. */
    { static int cap = -1, seen = 0;
      if (cap < 0) { const char* e = getenv("VP_MVP"); cap = e ? atoi(e) : 0; }
      if (cap && seen < cap) { seen++;
        const float* c = (const float*)dst;
        int last_nz = -1;
        for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++)
            if (c[i] > 1e-9f || c[i] < -1e-9f) last_nz = i / 4;
        fprintf(stderr, "[VPMVP] slot=%u lastNZ=c%d  c260=(%g %g %g %g) c467=(%g %g %g %g)\n",
                slot, last_nz,
                c[260*4+0], c[260*4+1], c[260*4+2], c[260*4+3],
                c[467*4+0], c[467*4+1], c[467*4+2], c[467*4+3]); } }
    /* RSX_DBG_CB=<hex tex0 offset>: the constants as they land in the per-draw
     * constant buffer for that texture's draws -- i.e. exactly what the shader
     * samples, not what the CPU-side rsx_state holds. Those two agreeing is an
     * assumption worth checking directly when a draw transforms to nothing. */
    const float* vpx_dbg = (const float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
    { static const char* dc = (const char*)1; static u32 wantc = 0; static int n = 0;
      if (dc == (const char*)1) { dc = getenv("RSX_DBG_CB");
                                  wantc = dc ? (u32)strtoul(dc, NULL, 16) : 0; }
      if (wantc && dr && dr->tex[0].raw == wantc && n < 4) { n++;
          const float* c = (const float*)dst;
          fprintf(stderr, "[DUCKCB] slot=%u vs_idx=%d posscale=(%g %g %g) posoffset=(%g %g %g)%c",
                  slot, vs_idx, vpx_dbg[0], vpx_dbg[1], vpx_dbg[2],
                  vpx_dbg[4], vpx_dbg[5], vpx_dbg[6], 10);
          for (int r = 256; r <= 259; r++)
              fprintf(stderr, "[DUCKCB]   c%d=(%g %g %g %g)%c", r,
                      c[r*4+0], c[r*4+1], c[r*4+2], c[r*4+3], 10);
      } }

    /* Viewport epilogue (see the render_frame notes this logic came from):
     * x/y identity, z lane remaps GL clip z when the guest programs one. */
    float* vpx = (float*)(dst + RSX_MAX_VERTEX_CONSTANTS * 16);
    const float* vs_ = st->viewport_scale;
    const float* vo_ = st->viewport_offset;
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (vs_[2] != 0.0f) { vpx[2] = vs_[2]; vpx[6] = vo_[2]; }
    else                { vpx[2] = 1.0f;   vpx[6] = 0.0f;   }
    /* DBG_ZOOM=<k> with DBG_CENTER="cx,cy": a debug camera applied in CLIP space,
     * not a framebuffer crop -- the geometry is re-rasterized at full resolution.
     * The shader epilogue already computes
     *     pos.xyz = _p.xyz * vp_posscale + _p.w * vp_posoffset
     * so recentring NDC point c and magnifying by k is exactly
     *     pos.xy = _p.xy * k + _p.w * (-c * k).
     * Rubber Ducky frames its ducks near the bottom edge of the viewport and its
     * camera only moves from the analog sticks, so without this there is no way
     * to look at the subject of the demo. It changes the view, nothing else:
     * same draws, same transform, same textures. */
    { static int z = -1; static float k = 1.0f, cx = 0.0f, cy = 0.0f;
      if (z < 0) { const char* e = getenv("DBG_ZOOM");
                   k = e ? (float)atof(e) : 1.0f;
                   z = (e && k > 0.0f) ? 1 : 0;
                   const char* ce = getenv("DBG_CENTER");
                   if (ce) { double a = 0, b = 0; sscanf(ce, "%lf,%lf", &a, &b);
                             cx = (float)a; cy = (float)b; } }
      if (z) { float ux = cx, uy = cy;
               static int lock = -1;
               if (lock < 0) { const char* le = getenv("DBG_LOCK"); lock = le ? atoi(le) : 0; }
               if (lock && s_lock_valid) { ux = s_lock_x; uy = s_lock_y; }
               vpx[0] = k; vpx[1] = k; vpx[4] = -ux * k; vpx[5] = -uy * k; } }

    /* Garbage-projection replacement -- NaN/Inf ONLY since 2026-12-14
     * (Xbox capture 0e7eb1d5): [VPFB] was corrupting VALID matrices --
     * c00=-0.000926705 from a camera rotated near 90 degrees (c00 crosses
     * 0 naturally as the camera turns), c00=-0.0188326 on the 1024x1024
     * viewport / 2048x2048 shadow-map pass. Every draw the fallback
     * rewrote flashed and the shadow map broke. Now only a genuinely
     * unusable matrix may be replaced: NaN fails both bounds, +/-Inf fails
     * one; every FINITE c00 -- tiny, negative, 300, huge -- is the guest's
     * real projection and is left untouched (the earlier "c00=300 flashing
     * suspect" was the rewrite itself, not the value). The old OFF-era
     * evidence (log-10 black frames) predates primitive-restart/strip
     * coalescing, so it no longer proves the fallback is needed; the net
     * stays only because it is inert while no NaN/Inf ever appears.
     * VP_FIXPROJ forces the old behavior for A/B, VP_NOFIXPROJ disables;
     * [VPFB] logs only what IS rewritten -- with NaN/Inf-only that should
     * be nothing, and if black frames ever return the log names the real
     * garbage value. */
    int uses_c03 = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                       ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    float* c = (float*)dst;
    float c00 = c[0];
    int garbage = !(c00 > -1e30f && c00 < 1e30f);   /* NaN/Inf only */
    if (env_on("VP_NOFIXPROJ", &s_env_vp_nofixproj)) garbage = 0;
    int apply = (garbage && uses_c03) || env_on("VP_FIXPROJ", &s_env_vp_fixproj);
    if (apply) {
        { static int _fb = 0; if (PS3_LOG_FIRST(_fb, 6))
            printf("[VPFB] fallback proj on draw slot %u (c00=%g vs_idx=%d)\n",
                   slot, c00, vs_idx); }
        /* Which draws actually carry the replacement: viewport rect + RT size
         * + index count of the applying record. Giant-triangle glitches show
         * as a screen-size vp (rt=1280x720) with a huge index_count on the
         * one shader whose c00=300 gets rewritten. */
        { static int _gd = 0; if (PS3_LOG_FIRST(_gd, 8))
            fprintf(stderr, "[VPPROJ-DRAW] fp=0x%08X vp=(%u,%u %ux%u) rt=%ux%u idx=%d n=%u\n",
                    dr ? dr->fp_addr : 0u, dr ? dr->vp_x : 0u, dr ? dr->vp_y : 0u,
                    dr ? dr->vp_w : 0u, dr ? dr->vp_h : 0u,
                    dr ? dr->rt_w : 0u, dr ? dr->rt_h : 0u,
                    dr ? dr->indexed : 0, dr ? dr->index_count : 0u); }
        /* The ORIGINAL 4x4 before the rewrite: c00 alone cannot tell a stale
         * upload from game data from a real projection -- c1..c3 can (a
         * projection has perspective rows; data does not). Printed before the
         * zeroing below overwrites it. */
        { static int _go = 0; if (PS3_LOG_FIRST(_go, 6))
            fprintf(stderr, "[VPPROJ-ORIG] fp=0x%08X c00=%g orig=(%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g)%c",
                    dr ? dr->fp_addr : 0u, c00,
                    c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
                    c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15], 10); }
        /* Register this fp for the forced VTXPOS prints. */
        { u32 _af = dr ? dr->fp_addr : 0; int _i;
          for (_i = 0; _i < g_vpproj_apply_n; _i++) if (g_vpproj_apply_fps[_i] == _af) break;
          if (_i == g_vpproj_apply_n && g_vpproj_apply_n < 8)
              g_vpproj_apply_fps[g_vpproj_apply_n++] = _af; }
        for (int _i = 0; _i < 16; _i++) c[_i] = 0.0f;
        c[0]=1.358f; c[5]=2.414f; c[11]=1.0f;
        c[10]=1.0f/99.0f; c[14]=-1.0f/99.0f;
        vpx[2] = 1.0f; vpx[6] = 0.0f;
    }

    /* [VSTEST-V] what the shader epilogue will actually use (after any
     * projection rewrite): posscale/posoffset come from the guest viewport,
     * so log once per distinct viewport -- that covers every pass (title,
     * menu, char maker, gameplay) without per-draw spam. Bounded: 12. */
    { static u32 seen_vp[12]; static int nv = 0;
      u32 key = dr ? ((dr->vp_w << 16) ^ dr->vp_h) : 0;
      int fresh = 1, vi2;
      for (vi2 = 0; vi2 < nv; vi2++) if (seen_vp[vi2] == key) { fresh = 0; break; }
      if (fresh && nv < 12) { seen_vp[nv++] = key;
        fprintf(stderr, "[VSTEST-V] rec slot=%u vs=%d fp=0x%08X vp=%u,%u posscale=(%g %g %g %g) posoffset=(%g %g %g %g)%c",
                slot, vs_idx, dr ? dr->fp_addr : 0u,
                dr ? dr->vp_w : 0u, dr ? dr->vp_h : 0u,
                vpx[0], vpx[1], vpx[2], vpx[3],
                vpx[4], vpx[5], vpx[6], vpx[7], 10); } }

    /* [VPPROJ] one line per fragment program (cap 32; VPPROJ=<N> overrides,
     * VPPROJ=0 disables): the projection constants the shader reads and the
     * viewport transform they ship with, at the moment of upload. This is
     * the split that decides black scenes vs exploded geometry -- log-11
     * shows a black gameplay scene at fp=105, giant black triangles at the
     * same fp, and a garbled character preview, and none of those can be
     * told apart without c0/c1 vs scale/offset side by side. The console
     * cannot set env vars, so ON ships (same rule as VTXPOS/VP_ATTRS);
     * `apply` says the vkcube replacement rewrote c0..c3 after `c00`. */
    { static u32 seen[32]; static int ns = 0, cap = -1;
      if (cap < 0) { const char* e = getenv("VPPROJ"); cap = e ? atoi(e) : 32; }
      u32 fp = dr ? dr->fp_addr : 0;
      int dup = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == fp) dup = 1;
      if (cap > 0 && !dup && ns < cap) {
          seen[ns++] = fp;
          fprintf(stderr,
                  "[VPPROJ] fp=0x%08X vs=%d apply=%d c00=%g uses_c03=%d "
                  "c0=(%g %g %g %g) c1=(%g %g %g %g) "
                  "scale=(%g %g %g) off=(%g %g %g) "
                  "vscale=(%g %g %g) voff=(%g %g %g) vp=%ux%u%c",
                  fp, vs_idx, apply, c00, uses_c03,
                  c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
                  vpx[0], vpx[1], vpx[2], vpx[4], vpx[5], vpx[6],
                  st ? st->viewport_scale[0] : 0.0f,
                  st ? st->viewport_scale[1] : 0.0f,
                  st ? st->viewport_scale[2] : 0.0f,
                  st ? st->viewport_offset[0] : 0.0f,
                  st ? st->viewport_offset[1] : 0.0f,
                  st ? st->viewport_offset[2] : 0.0f,
                  st ? st->viewport_w : 0u, st ? st->viewport_h : 0u, 10);
      } }

    if (vpg_on) {   /* this slot now holds the VP bank for (st, gen, program) */
        s_vpg.st = st; s_vpg.gen = st->vp_cb_gen; s_vpg.frame = s_vp_frame_seq;
        s_vpg.parity = (u32)BK->vp_parity; s_vpg.slot = slot; s_vpg.vs_idx = vs_idx;
        s_vpg.vp_gen = s_d3d.vp_gen; s_vpg.uses_c03 = uses_c03_now;
        s_vpg.valid = (st->vp_cb_gen != 0);
        s_vpg_writes++;
    }
    }   /* !vpg_hit */

    /* DES_CB_DEDUP commit: exact byte compare against the last slot written
     * this frame. Equal -> reuse that slot, no write-combined copy. */
    if (cbd_on) {
        char* vp_wc = (char*)s_d3d.vp_cb_mapped
            + ((u64)BK->vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE;
        if (dr && s_cbd_vp_slot != 0xFFFFFFFFu &&
            memcmp(s_cbd_vp_stage, s_cbd_vp_last, VP_CB_STRIDE) == 0) {
            dr->cb_slot = s_cbd_vp_slot;
            s_cbd_vp_skip++;
        } else {
            memcpy(vp_wc, s_cbd_vp_stage, VP_CB_STRIDE);
            memcpy(s_cbd_vp_last, s_cbd_vp_stage, VP_CB_STRIDE);
            s_cbd_vp_slot = slot;
            if (dr) dr->cb_slot = slot;
        }
        if (s_d3d.vp_fpcb_mapped) {
            char* fp_wc = (char*)s_d3d.vp_fpcb_mapped
                + ((u64)BK->vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE;
            if (dr && s_cbd_fp_slot != 0xFFFFFFFFu &&
                memcmp(s_cbd_fp_stage, s_cbd_fp_last, VP_FPCB_STRIDE) == 0) {
                dr->fpcb_slot = s_cbd_fp_slot;
                s_cbd_fp_skip++;
            } else {
                memcpy(fp_wc, s_cbd_fp_stage, VP_FPCB_STRIDE);
                memcpy(s_cbd_fp_last, s_cbd_fp_stage, VP_FPCB_STRIDE);
                s_cbd_fp_slot = slot;
                if (dr) dr->fpcb_slot = slot;
            }
        }
    }
}

/* The SET_SHADER_CONTROL bits a guest FP's translation depends on. */
#define FP_CTRL_BITS (CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS | CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT)
static u32 rec_fp_ctrl(void)
{
    const rsx_state* st = CUR_RST;
    return st ? (st->shader_control & FP_CTRL_BITS) : CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
}

/* The draw's depth surface (none when the surface format has no depth), and
 * whether it is a depth-only pass: colour target NONE with a depth surface. */
static void rec_zeta(D3D12DrawRecord* dr)
{
    const rsx_state* st = CUR_RST;
    dr->zeta_off = 0;
    dr->no_color = 0;
    if (!st || !((st->surface_format >> 5) & 7u)) return;
    dr->zeta_off = st->surface_zeta_offset;
    dr->no_color = st->color_target == 0 && dr->zeta_off != 0;
}

/* Which offscreen surface (if any) does the current RSX state render to?
 * Returns 0 for a display buffer (backbuffer), else the surface's RAW RSX
 * offset. RTs are keyed by raw offset -- a texture bound at the same raw
 * offset is the same buffer (surface and texture registers share the offset
 * space; location bits differ but one title doesn't alias local vs main at
 * one offset), which sidesteps guessing the surface's context DMA location. */
/* Guest row pitch of the primary colour target current_rt_off() resolves
 * (same sel rule). Recorded per draw so the float-RT readback knows the
 * pitch the PPU reads at -- rsx_state changes between record and store. */
static u32 current_rt_pitch(void)
{
    const rsx_state* st = CUR_RST;
    if (!st) return 0;
    return st->surface_color_pitch[(st->color_target == 2) ? 1 : 0];
}

static u32 current_rt_off(u32* out_w, u32* out_h, u32 out_mrt[3])
{
    extern int cellGcmOffsetIsDisplay(u32 offset);
    const rsx_state* st = CUR_RST;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_mrt) out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
    if (!st) return 0;
    /* SET_SURFACE_COLOR_TARGET: 1 = A, 2 = B, 0x13 = MRT1 (A+B),
     * 0x17 = MRT2 (A+B+C), 0x1F = MRT3 (A+B+C+D). */
    int sel = (st->color_target == 2) ? 1 : 0;
    u32 raw = st->surface_color_offset[sel];
    if (out_mrt) {
        if (st->color_target >= 0x13) out_mrt[0] = st->surface_color_offset[1];
        if (st->color_target >= 0x17) out_mrt[1] = st->surface_color_offset[2];
        if (st->color_target >= 0x1F) out_mrt[2] = st->surface_color_offset[3];
    }
    { static int _rs = -1; if (_rs < 0) _rs = getenv("RT_SEQDBG") ? 1 : 0;
      static u32 _last = 0; static int _n2 = 0;
      if (_rs && st->surface_color_offset[0] != _last && _n2 < 400000) {
          _last = st->surface_color_offset[0]; _n2++;
          fprintf(stderr, "[RTSEQ] #%d -> 0x%X%c", _n2, _last, 10); } }
    { static int _ro = -1; if (_ro < 0) _ro = getenv("RT_OFFDBG") ? 1 : 0;
      static u32 _seen[32]; static int _ns = 0;
      if (_ro) { u32 _k = st->surface_color_offset[0] ^ (st->color_target << 24)
                        ^ (st->surface_clip_w << 8) ^ st->surface_format;
        int _f = 0; for (int _i = 0; _i < _ns; _i++) if (_seen[_i] == _k) _f = 1;
        if (!_f && _ns < 32) { _seen[_ns++] = _k;
        fprintf(stderr, "[RTOFF] fmt=0x%X tgt=0x%X off[0]=0x%X off[1]=0x%X zeta=0x%X clip=%ux%u disp=%d -> 0x%X\n",
                st->surface_format, st->color_target, st->surface_color_offset[0], st->surface_color_offset[1],
                st->surface_zeta_offset, st->surface_clip_w, st->surface_clip_h,
                cellGcmOffsetIsDisplay(raw), cellGcmOffsetIsDisplay(raw) ? 0 : raw); } } }
    if (cellGcmOffsetIsDisplay(raw)) return 0;
    /* RT_DISPLAY_BY_SIZE=1: also treat a single-target surface whose clip
     * exactly matches the display resolution as the backbuffer.
     *
     * cellGcmSetDisplayBuffer only registers the buffers the FLIP may point at;
     * a guest is free to render into a different surface of the same size and
     * flip to it later (PSGL does). Matching offsets alone then classifies every
     * draw as offscreen, has_display stays 0, and render_frame() -- which is
     * what draws ALL recorded geometry -- is never called. The backbuffer shows
     * only the clear, which looks exactly like "nothing rasterizes". */
    { static int _bs = -1; if (_bs < 0) _bs = getenv("RT_DISPLAY_BY_SIZE") ? 1 : 0;
      if (_bs && st->color_target < 0x13 &&
          st->surface_clip_w == s_d3d.width && st->surface_clip_h == s_d3d.height)
          return 0; }
    /* Surface clip dims when sane; else the window size. Any size works --
     * passes draw normalized full-surface quads -- this only picks resolution. */
    u32 w = st->surface_clip_w, h = st->surface_clip_h;
    if (w < 16 || w > 2048 || h < 16 || h > 2048) { w = 0; h = 0; }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return raw;
}

/* RSX surface colour format (SET_SURFACE_FORMAT bits [4:0]) -> DXGI. Float
 * targets matter: wave's water height maps store SIGNED values (F_W16..),
 * demosaic's differential planes likewise -- RGBA8 clamps them to zero. */
static DXGI_FORMAT rsx_surface_dxgi(u32 fmt)
{
    switch (fmt & 0x1F) {
    case 0x0B: return DXGI_FORMAT_R16G16B16A16_FLOAT; /* F_W16Z16Y16X16 */
    case 0x0C: return DXGI_FORMAT_R32G32B32A32_FLOAT; /* F_W32Z32Y32X32 */
    case 0x0D: return DXGI_FORMAT_R32_FLOAT;          /* F_X32          */
    default:   return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

static int off_rt_find(u32 off)
{
    if (!off) return -1;
    for (int i = 0; i < MAX_OFF_RTS; i++)
        if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].off == off) return i;
    return -1;
}

/* Ensure an RT resource exists for this surface; (re)creates the RTV at
 * rt_rtv_heap[i] and the SRV at srv_heap[RT_SRV_BASE+i]. */
static int off_rt_get(u32 off, u32 w, u32 h, u32 rsx_fmt)
{
    if (!off || !s_d3d.rt_rtv_heap || !s_d3d.srv_heap) return -1;
    if (!w) w = s_d3d.width;
    if (!h) h = s_d3d.height;
    DXGI_FORMAT want_fmt = rsx_surface_dxgi(rsx_fmt);
    /* RT_FORCE_RGBA8=1: allocate every offscreen target as R8G8B8A8 rather than
     * its native format. A title whose final composite reads a half-float
     * surface cannot be shown with a plain CopyTextureRegion, and giving it an
     * 8-bit target costs HDR precision but makes the composite a same-format
     * copy. A stopgap for looking at the frame, not a rendering fix. */
    { static int f8 = -1;
      if (f8 < 0) { const char* e = getenv("RT_FORCE_RGBA8"); f8 = e ? atoi(e) : 0; }
      if (f8) want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; }
    /* Host texture size: w,h are the guest surface. The lookup below keys on the guest size, so a
     * scaled target (host > guest) never misses and is never recreated just for its size. */
    u32 hw = w, hh = h;
    const int scaled = d3d12_scale_target(w, h, float_rb_eligible((u32)want_fmt, w, h), &hw, &hh);
    int slot = off_rt_find(off);
    if (slot >= 0) {
        OffRT* r = &s_d3d.off_rt[slot];
        if (r->guest_w == w && r->guest_h == h && r->dxgi == (u32)want_fmt) { r->used = 1; return slot; }
        /* The frame in flight still references this resource -- releasing it here
         * is "was deleted prior to closing the command list" (D3D12 message 921),
         * and every draw recorded against it silently lands nowhere while the
         * replacement reads back empty. Let the GPU finish first. Recreations are
         * rare (a surface changing size), so the stall costs nothing. */
        wait_for_gpu();
        r->res->lpVtbl->Release(r->res); r->res = NULL;   /* dims/format changed */
        if (r->up) { r->up->lpVtbl->Release(r->up); r->up = NULL; }
    } else {
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (!s_d3d.off_rt[i].res) { slot = i; break; }
        if (slot < 0) {   /* evict an entry not used this frame */
            for (int i = 0; i < MAX_OFF_RTS; i++)
                if (!s_d3d.off_rt[i].used) { slot = i; break; }
            if (slot < 0) return -1;
            wait_for_gpu();   /* same hazard as above: the frame may still use it */
            s_d3d.off_rt[slot].res->lpVtbl->Release(s_d3d.off_rt[slot].res);
            s_d3d.off_rt[slot].res = NULL;
            if (s_d3d.off_rt[slot].up) {
                s_d3d.off_rt[slot].up->lpVtbl->Release(s_d3d.off_rt[slot].up);
                s_d3d.off_rt[slot].up = NULL;
            }
        }
    }
    OffRT* r = &s_d3d.off_rt[slot];
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = hw; td.Height = hh; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = want_fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = td.Format;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, &cv,
            &IID_ID3D12Resource, (void**)&r->res)))
        return -1;
    r->off = off; r->w = hw; r->h = hh; r->guest_w = w; r->guest_h = h; r->scaled = scaled;
    r->dxgi = (u32)want_fmt;
    r->st = D3D12_RESOURCE_STATE_COPY_DEST;
    r->used = 1;
    rdoc_name((ID3D12Object*)r->res, "rt 0x%08X %ux%u rsxfmt %02X", off, w, h, rsx_fmt);

    /* Populate the new RT from guest memory: titles CPU-initialise their
     * render-target buffers (wave fills the height fields with texels of
     * (0,0,0, 1.0f) -- the .w is 'inverse of mass'; from an all-zero GPU
     * resource the water simulation can never boot). Guest data is
     * big-endian and tightly packed. */
    {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveOffset(u32);
        u32 bpp = (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u :
                  (want_fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16u :
                  (want_fmt == DXGI_FORMAT_R32_FLOAT) ? 4u : 4u;
        u32 pitch = (hw * bpp + 255) & ~255u;
        u32 src = cellGcmResolveOffset(off);
        /* One host row of guest texels, resampled nearest-neighbour when scaled. */
        u8* rowbuf = scaled ? (u8*)malloc((size_t)hw * bpp) : NULL;
        if (vm_base && src != 0xFFFFFFFFu && (!scaled || rowbuf)) {
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = (u64)pitch * hh; bd.Height = 1; bd.DepthOrArraySize = 1;
            bd.MipLevels = 1; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&r->up))) {
                void* mp = NULL; D3D12_RANGE nr = {0,0};
                if (SUCCEEDED(r->up->lpVtbl->Map(r->up, 0, &nr, &mp)) && mp) {
                    const u8* sp = vm_base + src;
                    for (u32 y = 0; y < hh; y++) {
                        const u32 gy = scaled ? (u32)(((u64)y * h) / hh) : y;
                        const u8* srow = sp + (u64)gy * w * bpp;
                        if (scaled) {
                            for (u32 x = 0; x < hw; x++)
                                memcpy(rowbuf + (size_t)x * bpp, srow + (size_t)(((u64)x * w) / hw) * bpp, bpp);
                            srow = rowbuf;
                        }
                        u8* drow = (u8*)mp + (u64)y * pitch;
                        if (want_fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
                            /* guest A8R8G8B8 (bytes A,R,G,B) -> R,G,B,A */
                            for (u32 x = 0; x < hw; x++) {
                                drow[x*4+0] = srow[x*4+1];
                                drow[x*4+1] = srow[x*4+2];
                                drow[x*4+2] = srow[x*4+3];
                                drow[x*4+3] = srow[x*4+0];
                            }
                        } else if (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            for (u32 x = 0; x < hw * 4; x++) {   /* u16 halves, BE */
                                drow[x*2+0] = srow[x*2+1];
                                drow[x*2+1] = srow[x*2+0];
                            }
                        } else {                                 /* u32 floats, BE */
                            u32 nw = (hw * bpp) / 4;
                            for (u32 x = 0; x < nw; x++) {
                                drow[x*4+0] = srow[x*4+3];
                                drow[x*4+1] = srow[x*4+2];
                                drow[x*4+2] = srow[x*4+1];
                                drow[x*4+3] = srow[x*4+0];
                            }
                        }
                    }
                    r->up->lpVtbl->Unmap(r->up, 0, NULL);
                    D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                    cdst.pResource = r->res;
                    cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    csrc.pResource = r->up;
                    csrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    csrc.PlacedFootprint.Footprint.Format   = want_fmt;
                    csrc.PlacedFootprint.Footprint.Width    = hw;
                    csrc.PlacedFootprint.Footprint.Height   = hh;
                    csrc.PlacedFootprint.Footprint.Depth    = 1;
                    csrc.PlacedFootprint.Footprint.RowPitch = pitch;
                    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                }
            }
        }
        free(rowbuf);
        {
            D3D12_RESOURCE_BARRIER b = {0};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = r->res;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
            r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, r->res, NULL, rh);

    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = td.Format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(RT_SRV_BASE + slot) * s_d3d.srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, r->res, &sv, sh);

    static int _log = 0;
    if (PS3_LOG_FIRST(_log, 8))
        printf("[D3D12] offscreen RT %d: off=0x%X %ux%u (render-to-texture)\n",
               slot, off, w, h);
    return slot;
}

static D3D12_CPU_DESCRIPTOR_HANDLE off_rt_rtv(int slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return rh;
}

/* Write a texture SRV (or a null SRV when res == NULL) at an absolute SRV
 * heap slot. Used to fill per-draw t0-t3 descriptor windows. */
/* Last descriptor written to each draw-window SRV slot (>= DRAW_SRV_BASE).
 * Most of the ~30k CreateShaderResourceView calls a frame re-wrote identical
 * NULL descriptors for the unbound units. An identical rewrite is skipped; the
 * cache holds a reference on its resource, so the pointer compared cannot be a
 * freed object's address reused by a new one. Only the draw window is cached:
 * RT / DS / slot 0 writers go straight to the heap. */
typedef struct { ID3D12Resource* res; DXGI_FORMAT fmt; UINT mapping; int cube; int valid; } SrvCacheEnt;
static SrvCacheEnt s_srv_cache[SRV_HEAP_SIZE];
/* Absolute heap slot of descriptor 0 of draw window `win` in the current render job's bank. Every
 * draw-window write and bind goes through this, so frame N (bank b) never touches bank 1-b. */
static inline u32 srv_win_base(u32 win)
{
    return DRAW_SRV_BASE + ((u32)s_frame_bank * SRV_BANK_WINS + win) * 16u;
}
static u32 s_srv_writes = 0, s_srv_skips = 0;   /* [GUEST-PROF] window */
/* Task 2a: the previous VP draw of this prepass (see rsx_prep_reuse.h). */
static int s_pp_prev_ok = 0; static u32 s_pp_prev_d = 0; static PrepKey s_pp_prev_key;
static u32 s_srv_reuse = 0;                       /* [FIFO-SPLIT] window */
/* SRV dedup, per prepass (s_srv_pend_gen). s_srv_win_of[d] is the window draw d
 * binds in the execute pass: its own (_d) or an earlier identical draw's. */
static u32 s_srv_win_of[MAX_DRAWS];
/* Round 29: the prepass PSO lookup of draw d, reused by execute (no second lookup). s_draw_pso_ok[d] is set
 * by the prepass and cleared at each frame start. execute reuses the pointer only while s_vpfp_mut is unchanged
 * (an insert or eviction would Release it, and a publish changes a pending NULL). Otherwise execute looks up. */
static ID3D12PipelineState* s_draw_pso[MAX_DRAWS];
static u32 s_draw_pso_mut[MAX_DRAWS];
static unsigned char s_draw_pso_ok[MAX_DRAWS];
/* Task 2a: per draw, the TEX_DEPTH units whose window slot was blanked in the
 * prepass (they are part of the dedup key, so every draw with the same blank
 * pattern shares one table). The execute pass skips its private copy for them. */
static u32 s_srv_blank_bits[MAX_DRAWS];
static u32 s_srv_pend_gen = 0;
static int s_srv_spare_next = 0;
static u32 s_srv_dedup_hits = 0, s_srv_dedup_draws = 0;
static u32 s_srv_private = 0, s_srv_spare_over = 0;   /* [GUEST-PROF] window */
#define SRV_DEDUP_N 2048
typedef struct { u32 gen, owner; } SrvDedupEnt;
static SrvDedupEnt s_srv_dedup[SRV_DEDUP_N];
static SrvCacheEnt s_srv_pend[16];      /* the draw's table as it is being built */
static u32 s_srv_pend_base = 0;
static int s_srv_pend_on = 0;

static void srv_cache_reset(void)
{
    /* Heap (re)created: its descriptors are gone, so the cache must be too.
     * References are dropped without Release -- the old device may already be
     * torn down, and a leaked reference per slot is bounded and harmless. */
    memset(s_srv_cache, 0, sizeof s_srv_cache);
}

static void srv_write_ex(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt,
                         UINT mapping, int cube)
{
    /* Prepass table build: record the unit, write nothing (see srv_pend_flush). */
    if (s_srv_pend_on && heap_slot >= s_srv_pend_base && heap_slot < s_srv_pend_base + 16u) {
        SrvCacheEnt* p = &s_srv_pend[heap_slot - s_srv_pend_base];
        p->res = res; p->fmt = fmt; p->mapping = mapping; p->cube = cube; p->valid = 1;
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = mapping;
    sv.Texture2D.MipLevels = 1;
    if (cube) {   /* must match the TextureCube declaration in the HLSL */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = 1;
        sv.TextureCube.MostDetailedMip = 0;
        sv.TextureCube.ResourceMinLODClamp = 0.0f;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &h);
    h.ptr += (u64)heap_slot * s_d3d.srv_inc;
    if (heap_slot >= DRAW_SRV_BASE && heap_slot < SRV_HEAP_SIZE) {
        SrvCacheEnt* c = &s_srv_cache[heap_slot];
        if (c->valid && c->res == res && c->fmt == fmt && c->mapping == mapping && c->cube == cube) {
            s_srv_skips++;
            return;
        }
        s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, res, &sv, h);
        s_srv_writes++;
        if (res) res->lpVtbl->AddRef(res);
        if (c->valid && c->res) retire_com(c->res);
        c->res = res; c->fmt = fmt; c->mapping = mapping; c->cube = cube; c->valid = 1;
        return;
    }
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, res, &sv, h);
}

static void srv_write(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping)
{
    srv_write_ex(heap_slot, res, fmt, mapping, 0);
}

static u32 srv_pend_hash(void)
{
    u64 h = 1469598103934665603ull;
    for (int k = 0; k < 16; k++) {
        const SrvCacheEnt* p = &s_srv_pend[k];
        h ^= (u64)(size_t)p->res; h *= 1099511628211ull;
        h ^= ((u64)p->fmt << 40) ^ ((u64)p->mapping << 8) ^ (u64)(u32)p->cube;
        h *= 1099511628211ull;
    }
    return (u32)(h ^ (h >> 32));
}

/* Does window w already hold exactly the pending table? The cache mirrors the
 * heap for every window written this frame (srv_write_ex keeps it current). */
static int srv_pend_equals_win(u32 w)
{
    for (int k = 0; k < 16; k++) {
        const SrvCacheEnt* c = &s_srv_cache[srv_win_base(w) + (u32)k];
        const SrvCacheEnt* p = &s_srv_pend[k];
        if (!c->valid || c->res != p->res || c->fmt != p->fmt ||
            c->mapping != p->mapping || c->cube != p->cube)
            return 0;
    }
    return 1;
}

/* Commit the pending table to draw window w (cache-compared writes). */
static void srv_pend_flush(u32 w)
{
    for (int k = 0; k < 16; k++) {
        const SrvCacheEnt* p = &s_srv_pend[k];
        srv_write_ex(srv_win_base(w) + (u32)k, p->res, p->fmt, p->mapping, p->cube);
    }
}

/* Window that draw d binds, made private before a TEX_DEPTH blank: a copy of
 * its current table goes to a spare window and the draw moves there. Returns
 * the window to blank. */
static u32 srv_private_win(u32 d)
{
    const u32 src = s_srv_win_of[d];
    if (src >= MAX_DRAWS) return src;               /* already private */
    if (s_srv_spare_next >= SRV_SPARE_WINS) {       /* unreachable: one spare per draw */
        s_srv_spare_over++;
        return src;
    }
    const u32 w = MAX_DRAWS + (u32)s_srv_spare_next++;
    for (int k = 0; k < 16; k++) {
        const SrvCacheEnt* c = &s_srv_cache[srv_win_base(src) + (u32)k];
        if (c->valid)
            srv_write_ex(srv_win_base(w) + (u32)k, c->res, c->fmt, c->mapping, c->cube);
        else
            srv_write_ex(srv_win_base(w) + (u32)k, NULL,
                         DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, 0);
    }
    s_srv_win_of[d] = w;
    s_srv_private++;
    return w;
}

static void off_rt_transition(int slot, D3D12_RESOURCE_STATES to)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->st == to) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r->res;
    b.Transition.StateBefore = r->st;
    b.Transition.StateAfter  = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    r->st = to;
}

/* Round 38 RSX_BARRIER_BATCH: the state change of off_rt_transition / off_ds_transition, written into the
 * caller's array instead of submitted. Same state update, so the same transitions happen in the same order. */
static unsigned off_rt_collect(int slot, D3D12_RESOURCE_STATES to, D3D12_RESOURCE_BARRIER* b)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->st == to) return 0;
    memset(b, 0, sizeof *b);
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Transition.pResource   = r->res;
    b->Transition.StateBefore = r->st;
    b->Transition.StateAfter  = to;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    r->st = to;
    return 1;
}
static unsigned off_ds_collect(int i, D3D12_RESOURCE_STATES to, D3D12_RESOURCE_BARRIER* b)
{
    OffDS* z = &s_d3d.off_ds[i];
    if (z->st == to) return 0;
    memset(b, 0, sizeof *b);
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Transition.pResource   = z->res;
    b->Transition.StateBefore = z->st;
    b->Transition.StateAfter  = to;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    z->st = to;
    return 1;
}
/* Submits the collected transitions: one ResourceBarrier, or one call each when DES_BARRIER_BATCH=0. */
static void rsx_barrier_flush(ID3D12GraphicsCommandList* cl, const D3D12_RESOURCE_BARRIER* b, unsigned n)
{
    if (!n) return;
    if (barrier_batch_on()) { cl->lpVtbl->ResourceBarrier(cl, n, b); return; }
    for (unsigned i = 0; i < n; i++) cl->lpVtbl->ResourceBarrier(cl, 1, &b[i]);
}

static int off_ds_find(u32 off)
{
    if (!off) return -1;
    for (int i = 0; i < MAX_OFF_DS; i++)
        if (s_d3d.off_ds[i].res && s_d3d.off_ds[i].off == off) return i;
    return -1;
}

static D3D12_CPU_DESCRIPTOR_HANDLE off_ds_dsv(int i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.ds_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.ds_heap, &h);
    h.ptr += (u64)i * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    return h;
}

static void off_ds_transition(int i, D3D12_RESOURCE_STATES to)
{
    OffDS* z = &s_d3d.off_ds[i];
    if (z->st == to) return;
    D3D12_RESOURCE_BARRIER br = {0};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource   = z->res;
    br.Transition.StateBefore = z->st;
    br.Transition.StateAfter  = to;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &br);
    z->st = to;
}

/* The depth surface at this zeta offset, made on first use at the size of the
 * pass that binds it. A larger pass on the same offset grows it (contents
 * lost); a smaller one uses it as it is, so passes of two sizes sharing one
 * depth surface do not recreate it every frame. With the pool full, an entry
 * no pass bound this frame makes way. */
static int off_ds_get(u32 off, u32 w, u32 h)
{
    if (!off || !w || !h) return off_ds_find(off);
    int i = off_ds_find(off);
    if (i >= 0) {
        OffDS* z = &s_d3d.off_ds[i];
        z->last_frame = s_d3d.frame_count;
        if (w <= z->guest_w && h <= z->guest_h) return i;   /* guest sizes: host is derived */
        if (z->guest_w > w) w = z->guest_w;
        if (z->guest_h > h) h = z->guest_h;
    } else {
        for (i = 0; i < MAX_OFF_DS && s_d3d.off_ds[i].res; i++) {}
        if (i >= MAX_OFF_DS) {
            for (i = 0; i < MAX_OFF_DS && s_d3d.off_ds[i].last_frame == s_d3d.frame_count; i++) {}
            if (i >= MAX_OFF_DS) return -1;
        }
    }
    if (s_d3d.off_ds[i].res) {
        /* An earlier frame may still reference it (see off_rt_get). */
        wait_for_gpu();
        s_d3d.off_ds[i].res->lpVtbl->Release(s_d3d.off_ds[i].res);
        s_d3d.off_ds[i].res = NULL;
    }
    if (!s_d3d.ds_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = MAX_OFF_DS;
        if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.ds_heap)))
            return -1;
    }
    /* Depth is never float readback, so the scale rule is the plain one (shadow maps > 1280 stay 1x). */
    u32 hw = w, hh = h;
    const int scaled = d3d12_scale_target(w, h, 0, &hw, &hh);
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = hw; td.Height = hh; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R24G8_TYPELESS; td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    cv.DepthStencil.Depth = 1.0f;
    OffDS* z = &s_d3d.off_ds[i];
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
            &IID_ID3D12Resource, (void**)&z->res)))
        return -1;
    z->off = off; z->w = hw; z->h = hh; z->guest_w = w; z->guest_h = h; z->scaled = scaled;
    z->st = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    z->cleared = 0; z->gen = 0; z->conv_gen = 0xFFFFFFFFu;
    z->last_frame = s_d3d.frame_count;
    D3D12_DEPTH_STENCIL_VIEW_DESC dv = {0};
    dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    s_d3d.device->lpVtbl->CreateDepthStencilView(s_d3d.device, z->res, &dv, off_ds_dsv(i));
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(DS_SRV_BASE + i * 2) * s_d3d.srv_inc;
    sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, z->res, &sv, sh);
    sh.ptr += s_d3d.srv_inc;
    sv.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT;
    sv.Texture2D.PlaneSlice = 1;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, z->res, &sv, sh);
    return i;
}

/* Pipeline for the colour copy of a depth surface: what a guest sampling the
 * surface as A8R8G8B8 reads. The D24S8 word sits big-endian in memory, depth in
 * the top 24 bits, so the bytes are A = depth[23:16], R = depth[15:8],
 * G = depth[7:0], B = stencil. */
static int dsconv_init(void)
{
    if (s_d3d.dsconv_pso) return 1;
    static int failed = 0;
    if (failed) return 0;
    failed = 1;
    static const char vs[] =
        "float4 main(uint id : SV_VertexID) : SV_Position {\n"
        "    float2 p = float2((id << 1) & 2, id & 2);\n"
        "    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
        "}\n";
    static const char ps[] =
        "Texture2D<float> dz : register(t0);\n"
        "Texture2D<uint2> dst : register(t1);\n"
        "float4 main(float4 pos : SV_Position) : SV_Target {\n"
        "    int3 p = int3(pos.xy, 0);\n"
        "    uint d = (uint)round(saturate(dz.Load(p)) * 16777215.0);\n"
        "    uint s = dst.Load(p).y;\n"
        "    return float4((d >> 8) & 255u, d & 255u, s & 255u, d >> 16) / 255.0;\n"
        "}\n";
    ID3DBlob *vb = NULL, *pb = NULL, *err = NULL;
    if (FAILED(D3DCompile(vs, sizeof vs - 1, "dsconv_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &err)) ||
        FAILED(D3DCompile(ps, sizeof ps - 1, "dsconv_ps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &err))) {
        printf("[D3D12] depth copy shader: %s%c", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?", 10);
        return 0;
    }
    D3D12_DESCRIPTOR_RANGE rg = {0};
    rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rg.NumDescriptors = 2;
    D3D12_ROOT_PARAMETER rp = {0};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable.NumDescriptorRanges = 1;
    rp.DescriptorTable.pDescriptorRanges = &rg;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd = {0};
    rd.NumParameters = 1; rd.pParameters = &rp;
    ID3DBlob* sig = NULL;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0, sig->lpVtbl->GetBufferPointer(sig),
               sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&s_d3d.dsconv_rs)))
        return 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.dsconv_rs;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb);
    pd.VS.BytecodeLength  = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
            s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.dsconv_pso)))
        return 0;
    failed = 0;
    return 1;
}

/* Refresh the colour copy (offscreen RT `rt`) of depth surface `i`. Leaves
 * the guest path's root signature, heaps and targets unbound. */
static void ds_convert(int i, int rt)
{
    if (rt < 0 || !dsconv_init()) return;
    ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
    OffRT* r = &s_d3d.off_rt[rt];
    /* The convert draw covers the whole colour target and samples the DS, so the two must share
     * one HOST size. A pair that differs (a float colour RT stays at guest size while its DS is
     * scaled) is skipped and logged once. Unscaled pairs are untouched. */
    if ((r->scaled || s_d3d.off_ds[i].scaled) && (r->w != s_d3d.off_ds[i].w || r->h != s_d3d.off_ds[i].h)) {
        static int _nsk = 0;
        if (PS3_LOG_FIRST(_nsk, 4))
            fprintf(stderr, "[DSCONV] skip: colour RT %ux%u (scaled=%d) != DS %ux%u (scaled=%d)%c",
                    r->w, r->h, r->scaled, s_d3d.off_ds[i].w, s_d3d.off_ds[i].h,
                    s_d3d.off_ds[i].scaled, 10);
        return;
    }
    off_ds_transition(i, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    off_rt_transition(rt, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = off_rt_rtv(rt);
    dl_reset();
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rh, FALSE, NULL);
    D3D12_VIEWPORT vp = {0, 0, (float)r->w, (float)r->h, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)r->w, (LONG)r->h};
    s_dl_vp_ok = 0;
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    dl_reset();
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_d3d.dsconv_rs);
    dl_reset();
    cl->lpVtbl->SetPipelineState(cl, s_d3d.dsconv_pso);
    ID3D12DescriptorHeap* hp[] = { s_d3d.srv_heap };
    dl_reset();
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, hp);
    D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
    gh.ptr += (u64)(DS_SRV_BASE + i * 2) * s_d3d.srv_inc;
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
    off_ds_transition(i, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    s_d3d.off_ds[i].conv_gen = s_d3d.off_ds[i].gen;
}

/* ---- Post-process suite (rsx_post.h, Round 28): DES_AA, DES_SHARPEN, DES_GAMMA, DES_COLOR.
 * One or two fullscreen passes on the composed frame, after the guest frame is presented and
 * before the HUD and Mod Menu: FXAA -> CAS sharpening -> colour -> gamma. Nothing here runs
 * unless rsx_post_active() (s_post_on). The plan is in rsx_post_plan():
 *   FXAA alone, or FXAA + colour/gamma:  backbuffer -> copy -> FXAA+grade -> backbuffer      (1 pass)
 *   CAS and/or colour/gamma, no FXAA:    backbuffer -> copy -> CAS+grade -> backbuffer        (1 pass)
 *   FXAA + CAS:  backbuffer -> copy -> FXAA -> post_mid -> CAS+grade -> backbuffer           (2 passes)
 * post_mid exists only while FXAA and CAS both run. */
static int s_post_on = 0;                 /* the post-process config is active for this launch */
static RsxPostCfg s_post_cfg;             /* read in rsx_d3d12_on_game_launch from des.ini */
/* Round 75: the live display settings (des_live_visuals.h), applied on the render thread. A version change applies the
 * whole set to s_post_cfg, s_post_on and the HUD mode. The post resources are made lazily by post_pass, so turning a
 * filter on from Off, or switching between the filters, needs no setup here. Turning all of them off leaves the
 * resources allocated but unused: post_pass is not called. */
static int s_live_hud = -1;               /* the HUD mode the present path uses; -1 = not read yet */
static uint32_t s_live_ver_seen = 0;      /* the des_live_visuals version last applied */
static void live_visuals_poll(void)
{
    if (s_live_hud < 0) s_live_hud = des_live_hud_from_env(getenv("DES_HUD"), getenv("HUD"));
    DesLiveVisuals lv;
    uint32_t ver = 0;
    if (!des_live_visuals_get(&lv, &ver) || ver == s_live_ver_seen) return;
    s_live_ver_seen = ver;
    s_post_cfg.color     = lv.color;
    s_post_cfg.aa        = lv.aa;
    s_post_cfg.sharpen   = lv.sharpen;
    s_post_cfg.gamma     = (float)lv.gamma_pct / 100.0f;
    s_post_cfg.fractured = lv.fractured;
    s_post_on = rsx_post_active(&s_post_cfg);
    s_live_hud = lv.hud;
}
static int s_post_fail[8];                /* a variant whose shader failed to compile: never retried */
static char s_post_ps_src[16384];         /* composed pixel shader text, reused per compile */

static void post_release_mid(void)
{
    if (s_d3d.post_mid) retire_com(s_d3d.post_mid);
    if (s_d3d.post_mid_rtv) retire_com(s_d3d.post_mid_rtv);
    s_d3d.post_mid = NULL; s_d3d.post_mid_rtv = NULL;
}

static void post_release(void)
{
    post_release_mid();
    for (int i = 0; i < 8; i++)
        if (s_d3d.post_pso[i]) { s_d3d.post_pso[i]->lpVtbl->Release(s_d3d.post_pso[i]); s_d3d.post_pso[i] = NULL; }
    if (s_d3d.post_src) retire_com(s_d3d.post_src);
    if (s_d3d.post_srv) s_d3d.post_srv->lpVtbl->Release(s_d3d.post_srv);
    if (s_d3d.post_rs)  s_d3d.post_rs->lpVtbl->Release(s_d3d.post_rs);
    s_d3d.post_src = NULL; s_d3d.post_srv = NULL; s_d3d.post_rs = NULL;
    s_d3d.post_w = s_d3d.post_h = 0;
}

/* Root signature (32-bit constants at b0, one SRV table at t0, static linear clamp at s0) and the
 * 2-slot SRV heap. Built once; a failure is logged and the suite stays off for this process. */
static int post_init(void)
{
    if (s_d3d.post_rs && s_d3d.post_srv) return 1;
    static int failed = 0;
    if (failed) return 0;
    failed = 1;
    ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
    D3D12_ROOT_PARAMETER rp[2];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.ShaderRegister = 0;
    rp[0].Constants.RegisterSpace = 0;
    rp[0].Constants.Num32BitValues = 4;                   /* sharpen, 1/gamma, mode, reserved */
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_DESCRIPTOR_RANGE rg;
    memset(&rg, 0, sizeof rg);
    rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    rg.NumDescriptors = 1;
    rg.BaseShaderRegister = 0;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &rg;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss;
    memset(&ss, 0, sizeof ss);
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.NumParameters = 2; rd.pParameters = rp;
    rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) ||
        FAILED(s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0, sig->lpVtbl->GetBufferPointer(sig),
               sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&s_d3d.post_rs)))
        goto out;
    D3D12_DESCRIPTOR_HEAP_DESC hd;
    memset(&hd, 0, sizeof hd);
    hd.NumDescriptors = 2;                                /* 0 = src, 1 = mid */
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(s_d3d.device, &hd, &IID_ID3D12DescriptorHeap,
               (void**)&s_d3d.post_srv)))
        goto out;
    s_d3d.post_srv_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(s_d3d.device,
                                                                               D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    failed = 0;
out:
    if (sig) sig->lpVtbl->Release(sig);
    if (err) err->lpVtbl->Release(err);
    if (failed) post_release();
    return !failed;
}

/* The pixel shader for variant v (RSX_POST_V_*) and its PSO. Compiled on first use; a compile
 * failure is logged once and that variant is never retried (the frame then goes out unfiltered). */
static int post_pso_for(unsigned v)
{
    if (v == 0 || v > 7 || ((v & RSX_POST_V_FXAA) && (v & RSX_POST_V_CAS))) return 0;
    if (s_d3d.post_pso[v]) return 1;
    if (s_post_fail[v]) return 0;
    if (!post_init()) return 0;
    ID3DBlob* vb = NULL; ID3DBlob* pb = NULL; ID3DBlob* err = NULL;
    ID3D12PipelineState* pso = NULL;
    int ok = 0;
    const size_t n = rsx_post_compose_ps(s_post_ps_src, sizeof s_post_ps_src, v);
    if (n == 0) goto out;
    if (FAILED(D3DCompile(RSX_POST_VS, sizeof RSX_POST_VS - 1, "post_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &err))) {
        printf("[D3D12] post VS: %s%c", err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?", 10);
        goto out;
    }
    if (FAILED(D3DCompile(s_post_ps_src, n, "post_ps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &err))) {
        printf("[D3D12] post PS (variant %u): %s%c", v, err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?", 10);
        goto out;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = s_d3d.post_rs;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb);
    pd.VS.BytecodeLength  = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState,
               (void**)&pso)))
        goto out;
    s_d3d.post_pso[v] = pso;
    ok = 1;
out:
    if (vb) vb->lpVtbl->Release(vb);
    if (pb) pb->lpVtbl->Release(pb);
    if (err) err->lpVtbl->Release(err);
    if (!ok) s_post_fail[v] = 1;
    return ok;
}

/* Round 37: CREATE_NOT_ZEROED for a DEFAULT-heap texture that the next pass overwrites in full (the
 * screen copy and the post-process source, both CopyResource'd from the backbuffer right after creation).
 * The driver zeroes a fresh heap otherwise, which is pure wasted bandwidth for these. If the device refuses
 * the flag, retry once with D3D12_HEAP_FLAG_NONE; every other heap creation keeps its flags. */
#ifndef D3D12_HEAP_FLAG_CREATE_NOT_ZEROED
#define D3D12_HEAP_FLAG_CREATE_NOT_ZEROED ((D3D12_HEAP_FLAGS)0x1000)
#endif
static HRESULT rsx_create_overwritten_tex(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* hp,
                                          const D3D12_RESOURCE_DESC* rd, D3D12_RESOURCE_STATES state,
                                          void** out)
{
    static int s_nz_logged = 0;
    HRESULT hr = dev->lpVtbl->CreateCommittedResource(dev, hp, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, rd,
                                                      state, NULL, &IID_ID3D12Resource, out);
    if (FAILED(hr)) {
        if (!s_nz_logged) { s_nz_logged = 1;
            D3D_LOG("[D3D12] CREATE_NOT_ZEROED refused (0x%08lX); retrying with HEAP_FLAG_NONE\n", (unsigned long)hr); }
        hr = dev->lpVtbl->CreateCommittedResource(dev, hp, D3D12_HEAP_FLAG_NONE, rd,
                                                  state, NULL, &IID_ID3D12Resource, out);
    }
    return hr;
}

/* The swapchain-sized copy (slot 0) and, when two passes run, the mid target (slot 1, RTV).
 * Recreated when the swapchain size changes; mid is released whenever it is not needed. */
static int post_ensure(u32 w, u32 h, int two)
{
    if (!post_init()) return 0;
    if (s_d3d.post_src && (s_d3d.post_w != w || s_d3d.post_h != h)) {
        post_release_mid();
        retire_com(s_d3d.post_src);
        s_d3d.post_src = NULL;
    }
    if (!s_d3d.post_src) {
        D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(rsx_create_overwritten_tex(s_d3d.device, &hp, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                (void**)&s_d3d.post_src))) {
            s_d3d.post_src = NULL;
            return 0;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE sh;
        s_d3d.post_srv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.post_srv, &sh);
        s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.post_src, &sv, sh);
        s_d3d.post_w = w; s_d3d.post_h = h;
    }
    if (!two) { post_release_mid(); return 1; }
    if (s_d3d.post_mid) return 1;
    D3D12_HEAP_PROPERTIES hp; memset(&hp, 0, sizeof hp); hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd; memset(&rd, 0, sizeof rd);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.post_mid))) {
        s_d3d.post_mid = NULL;
        return 0;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd; memset(&hd, 0, sizeof hd);
    hd.NumDescriptors = 1; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (FAILED(s_d3d.device->lpVtbl->CreateDescriptorHeap(s_d3d.device, &hd, &IID_ID3D12DescriptorHeap,
               (void**)&s_d3d.post_mid_rtv))) {
        s_d3d.post_mid_rtv = NULL;
        post_release_mid();
        return 0;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    s_d3d.post_mid_rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.post_mid_rtv, &rtv);
    s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, s_d3d.post_mid, NULL, rtv);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
    sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.post_srv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.post_srv, &sh);
    sh.ptr += (SIZE_T)s_d3d.post_srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.post_mid, &sv, sh);
    return 1;
}

/* One fullscreen draw into rtv, reading SRV slot `slot`, with the four root constants. */
static void post_draw(ID3D12GraphicsCommandList* cl, unsigned v, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                      u32 slot, const float rc[4])
{
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    D3D12_VIEWPORT vp = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height};
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_d3d.post_rs);
    cl->lpVtbl->SetPipelineState(cl, s_d3d.post_pso[v]);
    ID3D12DescriptorHeap* hp[] = { s_d3d.post_srv };
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, hp);
    cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 0, 4, rc, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE gh;
    s_d3d.post_srv->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.post_srv, &gh);
    gh.ptr += (UINT64)slot * (UINT64)s_d3d.post_srv_inc;
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 1, gh);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->lpVtbl->DrawInstanced(cl, 3, 1, 0, 0);
}

/* Backbuffer (RENDER_TARGET) -> copy -> pass(es) -> backbuffer (RENDER_TARGET). The HUD and the
 * present barrier that follow expect RENDER_TARGET. Every PSO is built before the first barrier,
 * so a failed compile leaves the frame untouched. */
static void post_pass(u32 fi)
{
    if (!s_post_on || !s_d3d.cmd_list || !s_d3d.render_targets[fi] || !s_d3d.rtv_heap) return;
    RsxPostPlan pl;
    rsx_post_plan(&s_post_cfg, &pl);
    if (pl.passes == 0) return;
    const int two = pl.passes == 2;
    if (!post_pso_for(pl.v1) || (two && !post_pso_for(pl.v2))) return;
    if (!post_ensure(s_d3d.width, s_d3d.height, two)) return;
    ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
    ID3D12Resource* bb = s_d3d.render_targets[fi];
    float rc[4];
    rsx_post_consts(&s_post_cfg, rc);
    D3D12_RESOURCE_BARRIER b[3];
    unsigned nb = 0;
    memset(b, 0, sizeof b);
#define POST_TRANS(res, before, after) do {                                  \
        b[nb].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;                 \
        b[nb].Transition.pResource = (res);                                  \
        b[nb].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; \
        b[nb].Transition.StateBefore = (before);                             \
        b[nb].Transition.StateAfter = (after);                               \
        nb++; } while (0)
    /* 1. backbuffer -> COPY_SOURCE, post_src -> COPY_DEST, and mid -> RENDER_TARGET for pass 1 */
    POST_TRANS(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    POST_TRANS(s_d3d.post_src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (two) POST_TRANS(s_d3d.post_mid, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->lpVtbl->ResourceBarrier(cl, nb, b);
    cl->lpVtbl->CopyResource(cl, s_d3d.post_src, bb);
    /* 2. backbuffer -> RENDER_TARGET again, post_src -> PIXEL_SHADER_RESOURCE */
    nb = 0;
    POST_TRANS(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    POST_TRANS(s_d3d.post_src, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    cl->lpVtbl->ResourceBarrier(cl, nb, b);
#undef POST_TRANS
    D3D12_CPU_DESCRIPTOR_HANDLE bbrtv;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &bbrtv);
    bbrtv.ptr += (SIZE_T)fi * (SIZE_T)s_d3d.rtv_descriptor_size;
    dl_reset();
    if (two) {
        /* 3. pass 1: FXAA from post_src (slot 0) into post_mid */
        D3D12_CPU_DESCRIPTOR_HANDLE midrtv;
        s_d3d.post_mid_rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.post_mid_rtv, &midrtv);
        post_draw(cl, pl.v1, midrtv, 0, rc);
        /* 4. post_mid -> PIXEL_SHADER_RESOURCE; 5. pass 2: CAS + grade from post_mid (slot 1) into the backbuffer */
        D3D12_RESOURCE_BARRIER mb;
        memset(&mb, 0, sizeof mb);
        mb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        mb.Transition.pResource = s_d3d.post_mid;
        mb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        mb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        mb.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cl->lpVtbl->ResourceBarrier(cl, 1, &mb);
        post_draw(cl, pl.v2, bbrtv, 1, rc);
    } else {
        post_draw(cl, pl.v1, bbrtv, 0, rc);
    }
    /* The heaps, root signature and viewport changed: the rest of this list rebinds. */
    dl_reset();
    s_dl_vp_ok = 0;
    s_srv_bound_win = ~0u;
}

/* Set by the present entry point: 1 = this batch ends with a swapchain
 * Present, 0 = execute the recorded draws only. An OFFSCREEN-only batch (a
 * render-to-texture pass) must still run -- it is what fills the texture a
 * later batch samples -- but presenting it would show a half-built frame. */
static HRESULT s_test_present_result = E_PENDING;
static unsigned s_test_present_count = 0;

/* Resolve a DRAW_*_TEX value: a hex raw offset, or the literal "duck" for the
 * content-identified duck texture. */
static u32 draw_filter_tex(const char* e)
{
    if (!e) return 0;
    if (e[0] == 'd' && e[1] == 'u') return s_duck_raw;
    return (u32)strtoul(e, NULL, 16);
}

/* Copy the current backbuffer into s_screen_copy. Called mid-frame the moment
 * the reduced-viewport passes finish -- this title renders its reflection into
 * the TOP-LEFT REGION of the render target and the main scene then overwrites
 * it, so a snapshot taken at end of frame contains the scene, not the
 * reflection. Also called at end of frame as a fallback for frames with no
 * reduced-viewport pass. */
static void screen_copy_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
    if (!en || !s_d3d.device) return;
            if (!s_screen_copy) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td = {0};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = s_d3d.width; td.Height = s_d3d.height;
                td.DepthOrArraySize = 1; td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                if (FAILED(rsx_create_overwritten_tex(s_d3d.device, &hp, &td,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, (void**)&s_screen_copy)))
                    s_screen_copy = NULL;
            }
            if (s_screen_copy) {
                D3D12_RESOURCE_BARRIER bb[2] = {0};
                bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bb[0].Transition.pResource   = s_d3d.render_targets[fi];
                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bb[1] = bb[0];
                bb[1].Transition.pResource   = s_screen_copy;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list,
                    s_screen_copy, s_d3d.render_targets[fi]);

                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                /* SCREENCOPY_DUMP=1: stage the captured image into the readback
                 * buffer so it can be written out and LOOKED AT. Claiming a
                 * capture happened is not the same as showing what is in it. */
                { static int sd = -1;
                  if (sd < 0) { const char* e = getenv("SCREENCOPY_DUMP"); sd = e ? atoi(e) : 0; }
                  if (sd && s_d3d.readback_buf) {
                      D3D12_RESOURCE_BARRIER t = {0};
                      t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                      t.Transition.pResource   = s_screen_copy;
                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);

                      D3D12_TEXTURE_COPY_LOCATION cd = {0}, cs = {0};
                      cd.pResource = s_d3d.readback_buf;
                      cd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                      cd.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
                      cd.PlacedFootprint.Footprint.Width    = s_d3d.width;
                      cd.PlacedFootprint.Footprint.Height   = s_d3d.height;
                      cd.PlacedFootprint.Footprint.Depth    = 1;
                      cd.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
                      cs.pResource = s_screen_copy;
                      cs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                      s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cd, 0, 0, 0, &cs, NULL);

                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);
                      s_sc_dump_pending = 1;
                  } }
            }

}

/* rsx_topology -> D3D_PRIMITIVE_TOPOLOGY. Spelled out rather than relying on
 * the two enums happening to agree: the draw record carries the neutral value
 * so a second backend can read it, and this is the one place it becomes a D3D
 * one. */
static D3D12_PRIMITIVE_TOPOLOGY topo_to_d3d(u32 t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case RSX_TOPOLOGY_TRIANGLES:      return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
}

/* GCM_GUEST_FB=<off>,<w>,<h>,<pitch> -- present the guest display buffer.
 *
 * A title that composites its final image with the RSX 2D engine assembles it
 * in GUEST memory: nv3089_blit is a CPU copy and never touches D3D12, and the
 * draw pass below only runs when a recorded draw targets the display surface,
 * which for such a title never happens. The frame is finished, in the wrong
 * memory, and the swapchain shows only the clear. Copy it across.
 *
 * Off unless the offset and geometry are given, so nothing else changes. */
/* GPU-side composite of an offscreen RT onto the backbuffer.
 *
 * A title that finishes its frame with the RSX 2D engine blits a rendered
 * surface into the display buffer. That surface lives in guest RAM, which the
 * D3D12 path never writes -- the scene is on the GPU -- so the CPU copy in
 * nv3089_blit faithfully moves zeros. The backend already holds the same
 * surface as a texture, so do the composite here instead. Triggered from
 * cellGcmSys under GCM_COMPOSITE_RT. */
static u32 s_composite_src = 0;
static int s_last_drawn_slot = -1;
static u32 s_last_drawn_off  = 0;

void rsx_d3d12_composite_from_offscreen(u32 raw_off) { s_composite_src = raw_off; }

static void composite_present(u32 fi)
{
    u32 want = s_composite_src;
    s_composite_src = 0;
    if (!want) return;
    /* want == 2 means "whatever this frame's draws targeted" -- the one thing
     * guaranteed to hold geometry, and immune to the offset collision above. */
    int i;
    if (want == 2u) { i = s_last_drawn_slot; want = s_last_drawn_off; }
    else            { i = off_rt_find(want); }
    if (i < 0 || !s_d3d.off_rt[i].res) return;
    OffRT* r = &s_d3d.off_rt[i];
    /* Same-format copy only; a half-float source would need a converting draw. */
    if (r->dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int w1 = 0;
        if (PS3_LOG_FIRST(w1, 2))
            fprintf(stderr, "[COMPOSITE] RT 0x%08X is dxgi=%u, not R8G8B8A8 -- needs a draw%c",
                    want, r->dxgi, 10);
        return;
    }
    u32 cw = r->w < s_d3d.width  ? r->w : s_d3d.width;
    u32 ch = r->h < s_d3d.height ? r->h : s_d3d.height;
    if (!cw || !ch) return;
    /* A scaled RT is host-sized: a box copy would show only its top-left corner of the frame, and
     * CopyTextureRegion cannot resample. Skip the fallback composite and say so once. */
    if (r->scaled) {
        static int ws = 0;
        if (PS3_LOG_FIRST(ws, 2))
            fprintf(stderr, "[COMPOSITE] RT 0x%08X is scaled (%ux%u host) -- box composite skipped%c",
                    want, r->w, r->h, 10);
        return;
    }
    { static int n = 0;
      if (PS3_LOG_FIRST(n, 3)) fprintf(stderr, "[COMPOSITE] RT 0x%08X %ux%u -> backbuffer%c",
                           want, cw, ch, 10); }

    D3D12_RESOURCE_BARRIER b[2] = {0};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = r->res;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = r->st;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource   = s_d3d.render_targets[fi];
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = r->res;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    D3D12_BOX box = {0};
    box.left = 0; box.top = 0; box.front = 0;
    box.right = cw; box.bottom = ch; box.back = 1;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, &box);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter  = r->st;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);
}


static void guest_fb_present(u32 fi)
{
    static int inited = 0;
    static u32 off, gw, gh, gpitch, up_pitch;
    static ID3D12Resource* up = NULL;
    if (!inited) {
        inited = 1;
        const char* e = getenv("GCM_GUEST_FB");
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!e || sscanf(e, "%i,%u,%u,%u", &a, &b, &c, &d) != 4 || !b || !c) return;
        off = a; gw = b; gh = c; gpitch = d;
        up_pitch = (gw * 4u + 255u) & ~255u;      /* D3D12 wants 256-byte rows */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width  = (u64)up_pitch * gh; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&up)))
            up = NULL;
        fprintf(stderr, "[GUESTFB] presenting guest 0x%08X %ux%u pitch %u -> backbuffer%c",
                off, gw, gh, gpitch, 10);
    }
    if (!up) return;
    { extern u8* vm_base;
      if (!vm_base) return;
      /* RSX local memory is mapped at guest 0xC0000000. */
      const u8* srow = vm_base + 0xC0000000u + off;
      void* m = NULL; D3D12_RANGE nr = {0, 0};
      if (FAILED(up->lpVtbl->Map(up, 0, &nr, &m)) || !m) return;
      for (u32 y = 0; y < gh; y++) {
          const u8* s = srow + (size_t)y * gpitch;
          u8* dp = (u8*)m + (size_t)y * up_pitch;
          for (u32 x = 0; x < gw; x++) {   /* guest B,G,R,A -> backbuffer R,G,B,A */
              dp[x*4+0] = s[x*4+2]; dp[x*4+1] = s[x*4+1];
              dp[x*4+2] = s[x*4+0]; dp[x*4+3] = 0xFF;
          }
      }
      D3D12_RANGE wr = {0, (SIZE_T)up_pitch * gh};
      up->lpVtbl->Unmap(up, 0, &wr); }

    D3D12_RESOURCE_BARRIER gb = {0};
    gb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    gb.Transition.pResource   = s_d3d.render_targets[fi];
    gb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = 0;
    sl.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width    = gw;
    sl.PlacedFootprint.Footprint.Height   = gh;
    sl.PlacedFootprint.Footprint.Depth    = 1;
    sl.PlacedFootprint.Footprint.RowPitch = up_pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, NULL);

    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);
}


int rsx_d3d12_backend_device_status(void)
{
    if (!s_d3d.device) return (int)E_POINTER;
    HRESULT reason = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
    if (InterlockedCompareExchange(&s_d3d.fence_device_lost, 0, 0) && SUCCEEDED(reason))
        return (int)DXGI_ERROR_DEVICE_REMOVED;
    return (int)reason;
}

int rsx_d3d12_resync_swapchain(void)
{
    if (!s_d3d.swap_chain || FAILED((HRESULT)rsx_d3d12_backend_device_status())) return -1;
    const UINT index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    if (index >= FRAME_COUNT) return -1;
    s_d3d.frame_index = index;
    return 0;
}

/* -----------------------------------------------------------------------
 * Small float render-target readback -- Demon's Souls auto-exposure.
 *
 * upstream timboat/demons-souls-recomp docs/MACOS.md (NOTES fixes 20/21,
 * 301): "Small float render targets go back to guest memory every frame
 * ... The game's auto-exposure is a GPU result its PPU reads from local
 * memory." rsx_draw_engine.c's eng_float_targets_to_guest does this on the
 * Metal/Vulkan path, but that engine is dead code on Xbox -- so without a
 * port here the PPU reads 0.0 forever and patches exposure = 0 into every
 * 3D shader (black world, live-proven x==0 at 0x01569100).
 *
 * Port semantics (match the reference): only R32F / R32G32B32A32F targets
 * with w*h <= RSX_ENGINE_FLOAT_WRITEBACK texels (default 4096, 0 = off)
 * whose guest copy is dirty; store writes each row at the surface's guest
 * pitch with 4-byte little->big-endian swap. Deferred ring (NOTES fix 301):
 * copies are RECORDED at the end of flip N, stored at the start of flip N+1
 * after render_frame's existing wait_for_gpu() has drained the GPU -- one
 * flip of latency, zero added waiting, no stall. */
#define FLOATRB_MAX 8
static struct {
    ID3D12Resource* buf;
    u64  size;
    int  pending;        /* 0 free, 2 recorded in the open command list, 1 stamped with `fence` (store when complete) */
    u64  fence;
    u32  off, dxgi, w, h, bpp, gpitch, fpitch;
} s_floatrb[FLOATRB_MAX];

/* Phase 1 (render_frame start, right after wait_for_gpu): the previous
 * frame's recorded copies have finished -- byte-swap and store to guest. */
static void float_rb_store_done(void)
{
    int any = 0;
    for (int i = 0; i < FLOATRB_MAX; i++)
        if (s_floatrb[i].pending) { any = 1; break; }
    if (!any) return;
    u64 completed;
    if (!fence_completed(&completed)) return;   /* device trouble: retry */
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);
    static int s_logged;
    for (int i = 0; i < FLOATRB_MAX; i++) {
        if (s_floatrb[i].pending != 1 || completed < s_floatrb[i].fence) continue;   /* newer slots wait for the next flip */
        D3D12_RANGE rr = {0, (SIZE_T)s_floatrb[i].size};
        void* mp = NULL;
        if (FAILED(s_floatrb[i].buf->lpVtbl->Map(s_floatrb[i].buf, 0, &rr, &mp)) || !mp) {
            s_floatrb[i].pending = 0;
            continue;
        }
        const u32 row = s_floatrb[i].w * s_floatrb[i].bpp;
        u32 gp = s_floatrb[i].gpitch ? s_floatrb[i].gpitch : s_floatrb[i].fpitch;
        if (gp < row) gp = row;                 /* never overrun guest */
        const u32 ea = cellGcmResolveOffset(s_floatrb[i].off);
        float first = 0.0f, nz = 0.0f;
        u32 raw0 = 0;                            /* first texel, guest-BE bits */
        int have_first = 0, have_nz = 0;
        for (u32 r = 0; r < s_floatrb[i].h; r++) {
            u8* p = (u8*)mp + (u64)r * s_floatrb[i].fpitch;
            for (u32 c = 0; c + 3 < row; c += 4) {   /* host LE -> guest BE */
                u8 t = p[c]; p[c] = p[c+3]; p[c+3] = t;
                t = p[c+1]; p[c+1] = p[c+2]; p[c+2] = t;
            }
            if (r == 0 && row >= 4) {
                u32 v = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
                memcpy(&first, &v, 4); have_first = 1;
                raw0 = v;                        /* post-swap = what the PPU reads */
            }
            if (!have_nz) {
                for (u32 c = 0; c + 3 < row; c += 4) {
                    u32 v = (u32)p[c] << 24 | (u32)p[c+1] << 16 |
                            (u32)p[c+2] << 8 | p[c+3];
                    float f; memcpy(&f, &v, 4);
                    if (f != 0.0f && f == f) { nz = f; have_nz = 1; break; }
                }
            }
            if (vm_base && ea != 0xFFFFFFFFu)
                memcpy(vm_base + ea + (u64)r * gp, p, row);
        }
        if (s_logged < 8) {                     /* capped: first stores only */
            s_logged++;
            /* fmt printed twice: the DXGI enum (41 = R32_FLOAT, 2 = RGBA32F)
             * and the RSX surface code (0x0D/0x0C). The pre-2026-12-14 line
             * printed only the RSX code under the "dxgi=" label, which read
             * as "13" and looked like a format mismatch. raw0 = first texel
             * as the PPU sees it: for 0.173901 expect 0x3E2E147B -- a
             * byte-reversed raw0 (0x7B142E3E) would mean the LE->BE swap is
             * wrong. */
            fprintf(stderr, "[FLOATRB] rt=0x%08X %ux%u dxgi=%u rsxfmt=0x%02X gpitch=%u first=%g raw0=0x%08X nz=%g%c",
                    s_floatrb[i].off, s_floatrb[i].w, s_floatrb[i].h,
                    (unsigned)s_floatrb[i].dxgi,
                    (unsigned)(s_floatrb[i].bpp == 4 ? 0x0Du : 0x0Cu), gp,
                    have_first ? (double)first : 0.0, raw0, (double)nz, 10);
        }
        D3D12_RANGE wr = {0, (SIZE_T)s_floatrb[i].size};
        s_floatrb[i].buf->lpVtbl->Unmap(s_floatrb[i].buf, 0, &wr);
        s_floatrb[i].pending = 0;
    }
}

/* Phase 2 (render_frame end, before Close): record this flip's copies into
 * the command list. Stores happen next flip -- never a GPU wait here. */
static void float_rb_record_copies(void)
{
    const int max_texels = float_rb_max_texels();
    if (max_texels <= 0 || !s_d3d.device) return;
    for (int s = 0; s < MAX_OFF_RTS; s++) {
        OffRT* r = &s_d3d.off_rt[s];
        if (!r->res || !r->dirty) continue;
        const u32 bpp = (r->dxgi == DXGI_FORMAT_R32_FLOAT) ? 4u
                      : (r->dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16u : 0u;
        if (!bpp) { r->dirty = 0; continue; }        /* never storeable */
        /* A scaled target is never readback-eligible (float_rb_eligible), so this is a guard only:
         * its host footprint would not match the guest pitch. */
        if (r->scaled) { r->dirty = 0; continue; }
        if ((u64)r->w * r->h > (u64)max_texels) continue;  /* retry later */
        int slot = -1;
        for (int i = 0; i < FLOATRB_MAX; i++)
            if (!s_floatrb[i].pending) { slot = i; break; }
        if (slot < 0) continue;                     /* full: retry next flip */
        const u32 fpitch = (r->w * bpp + 255) & ~255u;
        const u64 need = (u64)fpitch * r->h;
        if (!s_floatrb[slot].buf || s_floatrb[slot].size < need) {
            if (s_floatrb[slot].buf) {
                retire_com(s_floatrb[slot].buf);
                s_floatrb[slot].buf = NULL;
            }
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd = {0};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = need; rd.Height = 1; rd.DepthOrArraySize = 1;
            rd.MipLevels = 1; rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_floatrb[slot].buf)))
                continue;
            s_floatrb[slot].size = need;
        }
        const D3D12_RESOURCE_STATES before = r->st;
        off_rt_transition(s, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s_floatrb[slot].buf;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
        dst.PlacedFootprint.Footprint.Width    = r->w;
        dst.PlacedFootprint.Footprint.Height   = r->h;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = fpitch;
        src.pResource = r->res;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        off_rt_transition(s, before);
        s_floatrb[slot].off = r->off;
        s_floatrb[slot].dxgi = r->dxgi;
        s_floatrb[slot].w = r->w;
        s_floatrb[slot].h = r->h;
        s_floatrb[slot].bpp = bpp;
        s_floatrb[slot].gpitch = r->gpitch;
        s_floatrb[slot].fpitch = fpitch;
        s_floatrb[slot].pending = 2;   /* recorded now; stamped with the frame's execute fence */
        r->dirty = 0;
    }
}

/* ---- ZPASS render side (DES_OCCLUSION) ----
 * Render thread only. Per bank b: its draws are bracketed by occlusion queries (query slot
 * zp_query_index(b, d)), resolved into a readback buffer before Close. The bank's parity fence
 * (s_parity_fence[b]) is the only gate: its readback is read after fence_completed() reports the
 * fence passed. Nothing waits for the GPU here. Reports are queued in the order their banks ran.
 *   state 0 idle, 1 recording (queries may be issued), 2 in flight (waiting for the fence). */
static zp_ring  s_zp_ring;
static zp_queue s_zp_q;
static u32      s_zp_btag[NBANK][MAX_DRAWS];       /* draw tags of the bank's last recording */
static unsigned char s_zp_qbeg[NBANK][MAX_DRAWS];  /* query began (nonzero) this frame */
static u32      s_zp_bn[NBANK], s_zp_a16[NBANK];
static int      s_zp_state[NBANK];
static u64      s_zp_fence[NBANK];
static ID3D12QueryHeap* s_zp_heap = NULL;
static ID3D12Resource*  s_zp_rb = NULL;
static int      s_zp_gpu = -1;                 /* -1 not tried, 0 unavailable, 1 ready */

static void zp_store_cb(int main_mem, u32 off, u32 value, void* ctx)
{
    (void)ctx;
    gcm_report_store_value(main_mem, off, value);
}

static void zp_release(void)
{
    if (s_zp_rb) { s_zp_rb->lpVtbl->Release(s_zp_rb); s_zp_rb = NULL; }
    if (s_zp_heap) { s_zp_heap->lpVtbl->Release(s_zp_heap); s_zp_heap = NULL; }
    s_zp_gpu = -1;
    memset(s_zp_state, 0, sizeof s_zp_state);
    memset(s_zp_bn, 0, sizeof s_zp_bn);
    zp_queue_reset(&s_zp_q);
    memset(&s_zp_ring, 0, sizeof s_zp_ring);
}

static int zp_gpu_ready(void)
{
    if (s_zp_gpu >= 0) return s_zp_gpu;
    s_zp_gpu = 0;
    if (!s_d3d.device) return 0;
    D3D12_QUERY_HEAP_DESC qd = {0};
    qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
    qd.Count = (UINT)NBANK * ZP_QPER;
    if (FAILED(s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &qd, &IID_ID3D12QueryHeap,
                                                     (void**)&s_zp_heap)) || !s_zp_heap) {
        s_zp_heap = NULL;
        fprintf(stderr, "[D3D12] ZPASS: no occlusion query heap; ZPASS reports are not stored\n");
        return 0;
    }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (u64)NBANK * ZP_QPER * sizeof(u64);
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_zp_rb)) || !s_zp_rb) {
        s_zp_rb = NULL;
        if (s_zp_heap) { s_zp_heap->lpVtbl->Release(s_zp_heap); s_zp_heap = NULL; }
        fprintf(stderr, "[D3D12] ZPASS: no readback buffer; ZPASS reports are not stored\n");
        return 0;
    }
    s_zp_gpu = 1;
    return 1;
}

/* Every draw of bank b that was counted reads 0 (never drawn) or its query. */
static void zp_lose_bank(u32 b)
{
    for (u32 d = 0; d < s_zp_bn[b]; d++)
        if (s_zp_btag[b][d]) zp_ring_put(&s_zp_ring, s_zp_btag[b][d] - 1u, ZP_LOST);
    s_zp_bn[b] = 0;
    s_zp_state[b] = 0;
}

/* Readback of bank b, once its parity fence has completed (fence_completed, no wait). */
static void zp_harvest(u32 b)
{
    if (s_zp_state[b] != 2) return;
    u64 done = 0;
    if (!fence_completed(&done) || done < s_zp_fence[b]) return;
    const u32 n = s_zp_bn[b];
    void* p = NULL;
    const SIZE_T base = (SIZE_T)b * ZP_QPER * sizeof(u64);
    D3D12_RANGE rr = { base, base + (SIZE_T)n * sizeof(u64) };
    const int mapped = n && s_zp_rb && SUCCEEDED(s_zp_rb->lpVtbl->Map(s_zp_rb, 0, &rr, &p)) && p;
    const u64* src = mapped ? (const u64*)p : NULL;      /* the range starts at this bank's slice */
    for (u32 d = 0; d < n; d++) {
        const u32 tag = s_zp_btag[b][d];
        if (!tag) continue;
        u64 v = 0;                                       /* never drawn: 0 */
        if (s_zp_qbeg[b][d]) v = mapped ? zp_norm(src[d], s_zp_a16[b]) : ZP_LOST;
        zp_ring_put(&s_zp_ring, tag - 1u, v);
    }
    if (mapped) { D3D12_RANGE wr = {0, 0}; s_zp_rb->lpVtbl->Unmap(s_zp_rb, 0, &wr); }
    s_zp_bn[b] = 0;
    s_zp_state[b] = 0;
}

/* Top of render_frame_body: harvest what the GPU has finished, queue this bank's reports, drain. */
static void zp_frame_begin(void)
{
    if (!s_zp_armed) return;
    const u32 b = s_frame_bank % NBANK;
    for (u32 k = 0; k < NBANK; k++) zp_harvest(k);
    if (s_zp_state[b]) zp_lose_bank(b);           /* abandoned, or still in flight: never reuse */
    memset(s_zp_qbeg[b], 0, sizeof s_zp_qbeg[b]);
    FrameBank* fb = &s_banks[b];
    if (!zp_gpu_ready()) return;                  /* reports of a bank without queries are dropped */
    for (u32 i = 0; i < fb->occ_nrep; i++) zp_queue_push(&s_zp_q, &fb->occ_rep[i]);
    zp_queue_drain(&s_zp_q, &s_zp_ring, zp_store_cb, NULL);
    s_zp_state[b] = 1;
}

static inline void zp_draw_begin(u32 d, u32 tag)
{
    const u32 b = s_frame_bank % NBANK;
    if (!tag || s_zp_state[b] != 1 || d >= ZP_QPER) return;
    s_d3d.cmd_list->lpVtbl->BeginQuery(s_d3d.cmd_list, s_zp_heap, D3D12_QUERY_TYPE_OCCLUSION,
                                       zp_query_index(b, d));
    s_zp_qbeg[b][d] = 1;
}

static inline void zp_draw_end(u32 d, u32 tag)
{
    const u32 b = s_frame_bank % NBANK;
    if (!tag || s_zp_state[b] != 1 || d >= ZP_QPER || !s_zp_qbeg[b][d]) return;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_zp_heap, D3D12_QUERY_TYPE_OCCLUSION,
                                     zp_query_index(b, d));
}

/* Before Close: this bank's tags, and the resolve of its queries into the readback. */
static void zp_frame_snapshot(void)
{
    if (!s_zp_armed) return;
    const u32 b = s_frame_bank % NBANK;
    if (s_zp_state[b] != 1) return;
    u32 n = BK->draw_count;
    if (n > MAX_DRAWS) n = MAX_DRAWS;
    for (u32 d = 0; d < n; d++) s_zp_btag[b][d] = BK->draws[d].occ_tag;
    s_zp_bn[b] = n;
    s_zp_a16[b] = BK->occ_a16;
    if (n && s_zp_heap && s_zp_rb)
        s_d3d.cmd_list->lpVtbl->ResolveQueryData(s_d3d.cmd_list, s_zp_heap, D3D12_QUERY_TYPE_OCCLUSION,
                                                 b * ZP_QPER, n, s_zp_rb, (UINT64)b * ZP_QPER * sizeof(u64));
}

/* After the bank's parity fence has been signalled (its ExecuteCommandLists is done). */
static void zp_frame_submitted(u64 fence_value)
{
    const u32 b = s_frame_bank % NBANK;
    if (s_zp_state[b] != 1) return;
    if (s_zp_bn[b]) { s_zp_state[b] = 2; s_zp_fence[b] = fence_value; }
    else s_zp_state[b] = 0;
}

static int render_frame_body(void)
{
    extern int cellGcmOffsetIsDisplay(u32 offset);   /* Round 45: display-buffer match for SCREEN_AS_TEX */
    memset(s_draw_pso_ok, 0, sizeof s_draw_pso_ok);   /* Round 29: no prepass result carries into this frame */
    /* Overlay Present may have advanced the chain an odd number of times.
     * Resync BEFORE choosing the allocator, fence or transition resource. */
    if (rsx_d3d12_resync_swapchain() != 0) return 0;   /* device lost: batch stays pending */
    zp_frame_begin();

    /* [FLIP1] flash forensics (task 1): a render pass carrying at most two
     * records is the signature both dual-presenter paths leave -- the clear
     * boundary presenting mid-frame, or a display batch of one (HUD) presented
     * right after a clear present. Log the first 60 events always (counting
     * repeats), then every 100th so the stream survives into gameplay; all
     * events with FLIPDBG=1. rec0 = the frame's first record (kind/rt/fp)
     * tells WHICH of the two presented. */
    if (BK->draw_count <= 2) {
        static unsigned s_flip1_n = 0;
        s_flip1_n++;
        if (s_flip1_n <= 60 || (s_flip1_n % 100) == 0 || getenv("FLIPDBG")) {
            extern unsigned cellGcm_flip_request_count(void);
            u32 disp = 0, fp0 = 0, rt0 = 0; int kind = -1;
            for (u32 i = 0; i < BK->draw_count && i < MAX_DRAWS; i++) {
                const D3D12DrawRecord* r = &BK->draws[i];
                if (kind < 0) {
                    kind  = r->is_clear ? 0 : 1;
                    rt0   = r->rt_off;
                    fp0   = r->is_clear ? 0 : r->fp_addr;
                }
                if (!r->is_clear && r->rt_off == 0) disp++;
            }
            fprintf(stderr,
                "[FLIP1] #%u draws=%u present=%d disp=%u fc=%u last_b=%u last_p=%u "
                "rec0=%s rt=0x%08X fp=0x%08X%c",
                s_flip1_n, BK->draw_count, BK->present_this_frame, disp,
                cellGcm_flip_request_count(), s_last_clear_boundary_flip,
                s_last_clear_presented_flip,
                kind < 0 ? "empty" : (kind == 0 ? "clear" : "draw"),
                rt0, fp0, 10);
        }
    }

    /* [SHADCLR] + [BATCH]: once per executed batch, bounded (the first 12, then
     * every 600th). SHADCLR answers the shadow question directly: how many depth
     * clears land on the shadow zeta in this batch, how many implicit first
     * clears have happened in the process, where the shadow-pass draws sit
     * relative to the main pass (order), and the batch's flip gap. BATCH is the
     * same line's dfc: flips since the previous batch. */
    {
        static unsigned s_shc_n = 0;
        static unsigned s_shc_last_fc = 0;
        extern unsigned cellGcm_flip_request_count(void);
        const unsigned fcn = cellGcm_flip_request_count();
        s_shc_n++;
        if (s_shc_n <= 12 || (s_shc_n % 600) == 0) {
            u32 zcl = 0, zcl_first = 0, zcl_zeta = 0;
            u32 shd = 0, shd_first = 0, shd_last = 0, shd_zeta = 0;
            u32 mn = 0, mn_first = 0, mn_last = 0;
            for (u32 i = 0; i < BK->draw_count && i < MAX_DRAWS; i++) {
                const D3D12DrawRecord* r = &BK->draws[i];
                if (r->is_clear) {
                    if ((r->clear_mask & 0x3u) && r->zeta_off) {
                        if (!zcl) zcl_first = i;
                        zcl++; zcl_zeta = r->zeta_off;
                    }
                } else if (r->is_vp && r->no_color && r->zeta_off) {
                    if (!shd) shd_first = i;
                    shd++; shd_last = i; shd_zeta = r->zeta_off;
                } else if (r->is_vp && !r->no_color && r->rt_off == 0) {
                    if (!mn) mn_first = i;
                    mn++; mn_last = i;
                }
            }
            const char* order = (!shd || !mn) ? "n/a"
                : (shd_last < mn_first ? "shadow-before-main"
                   : (shd_first > mn_last ? "shadow-after-main" : "interleaved"));
            fprintf(stderr,
                "[SHADCLR] batch#%u fc=%u dfc=%u draws=%u | depth-clears=%u (zeta=0x%X @%u) "
                "implicit-total=%u | shadow-draws=%u (zeta=0x%X @%u..%u) | main=%u (@%u..%u) | order=%s%c",
                s_shc_n, fcn, fcn - s_shc_last_fc, BK->draw_count,
                zcl, zcl_zeta, zcl_first, s_shc_implicit,
                shd, shd_zeta, shd_first, shd_last, mn, mn_first, mn_last, order, 10);
        }
        s_shc_last_fc = fcn;
    }

    double _rf0 = perf_on() ? perf_now() : 0.0;
    s_gp_in_rf = 1;
    u32 fi = s_d3d.frame_index;

    /* Drain the GPU before touching shared upload resources (vp_vb vertices,
     * vp_cb constants, per-frame texture staging): the previous frame's draws
     * may still be reading them, and overwriting mid-flight tears geometry
     * (gcm/cube: triangles mixing stale and new vertices -> missing/sliver
     * polygons). These workloads are a few draws/frame, so full serialisation
     * costs little. */
    double _rf_g0 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] gpu_wait starts */
    if (gpu_pipeline_on()) {
        /* Round 44: no full drain. cmd_allocators[fi] and tex_ring[fi] are idle once the fence of the frame that last
         * used this buffer has completed; the bank's parity fence covers srv_heap bank s_frame_bank and vp_* bank. */
        gpu_wait_fence(s_d3d.fence_values[fi]);
        gpu_wait_fence(s_parity_fence[s_frame_bank % NBANK]);
        retire_drain_completed();
    } else {
        wait_for_gpu();
        retire_drain_all_now();   /* legacy A/B: everything is idle after the full drain */
    }
    double _rf_t1 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] gpu_wait ends */
    /* Float-RT readback store phase (NOTES fix 301): the stamped copies whose fence completed are stored. */
    float_rb_store_done();
    rdoc_frame_begin(BK->draw_count);

    /* Compile the real vertex program once its microcode is captured, and keep
     * the constant bank uploaded for the VS. */
    /* The base VP pipeline gates the ENTIRE vertex-program draw pass below
     * (`if (s_d3d.vp_ready ...)`). The old trigger also required the microcode
     * size to differ from the last compile, so a title whose first captured
     * program has the same byte count as vp_compiled_bytes never built the base
     * pipeline -- and then every is_vp draw record was silently dropped: draws
     * recorded, constants uploaded, per-draw VS compiled and cached, and not one
     * of them submitted. While !vp_ready there is nothing to be stale against,
     * so only the "have microcode" test belongs here. */
    /* Per-draw VP constants are snapshotted at record time (vp_record_cb). */

    /* Lazily create the readback buffer the first time a dump is requested. */
    if (s_d3d.dump_frames_left > 0 && !s_d3d.readback_buf) {
        s_d3d.readback_pitch = (s_d3d.width * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (u64)s_d3d.readback_pitch * s_d3d.height;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.readback_buf);
    }

    /* Reset command allocator and list */
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    dl_reset(); s_srv_bound_win = ~0u; s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);
    s_d3d.tex_ring_used[fi] = 0;   /* this frame index's copies are done */

    /* Upload the bound font atlas into an R8_UNORM texture and create its SRV.
     * The atlas is a linear 8-bit coverage map, so a straight row copy (no
     * deswizzle) suffices. It is a DYNAMIC glyph cache -- the game rasterizes
     * new glyphs into it over time -- so re-upload whenever it is dirty (set on
     * every bind), not just once. Uploading only on first bind left every glyph
     * added after frame 1 sampling stale texels -> torn text. The backend is
     * synchronous (wait_for_gpu each frame), so recreating the resource per
     * dirty frame is safe. */
    /* Dims changed -> the resource is recreated below (the producer no longer touches tex_ready). */
    if (s_cons_tex.bound && (s_cons_tex.w != s_d3d.tex_res_w || s_cons_tex.h != s_d3d.tex_res_h))
        s_d3d.tex_ready = 0;
    if (s_cons_tex.bound && (!s_d3d.tex_ready || s_cons_tex.gen != s_d3d.tex_done_gen) && s_d3d.srv_heap && s_d3d.pipeline_state_tex) {
        extern uint8_t* vm_base;
        u32 w = s_cons_tex.w, h = s_cons_tex.h;
        u32 pitch = (w + 255) & ~255u;   /* D3D12 requires 256-byte row pitch */

        if (s_d3d.tex_resource) { retire_com(s_d3d.tex_resource); s_d3d.tex_resource = NULL; }
        if (s_d3d.tex_upload)   { retire_com(s_d3d.tex_upload);   s_d3d.tex_upload = NULL; }

        D3D12_HEAP_PROPERTIES hp_def = {0}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        HRESULT thr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp_def, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.tex_resource);

        D3D12_HEAP_PROPERTIES hp_up = {0}; hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC ud = {0};
        ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ud.Width = (u64)pitch * h; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
        ud.SampleDesc.Count = 1; ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(thr))
            thr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp_up, D3D12_HEAP_FLAG_NONE, &ud,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_upload);

        if (SUCCEEDED(thr) && vm_base) {
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(s_d3d.tex_upload->lpVtbl->Map(s_d3d.tex_upload, 0, &nr, &mapped)) && mapped) {
                const u8* srcbase = vm_base + s_cons_tex.src_offset;
                for (u32 y = 0; y < h; y++)
                    memcpy((u8*)mapped + (u64)y * pitch, srcbase + (u64)y * w, w);
                s_d3d.tex_upload->lpVtbl->Unmap(s_d3d.tex_upload, 0, NULL);

                D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
                dst.pResource = s_d3d.tex_resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = 0;
                src.pResource = s_d3d.tex_upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = 0;
                src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
                src.PlacedFootprint.Footprint.Width    = w;
                src.PlacedFootprint.Footprint.Height   = h;
                src.PlacedFootprint.Footprint.Depth    = 1;
                src.PlacedFootprint.Footprint.RowPitch = pitch;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

                D3D12_RESOURCE_BARRIER tb = {0};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource   = s_d3d.tex_resource;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);

                D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
                sv.Format = DXGI_FORMAT_R8_UNORM;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE sh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
                s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.tex_resource, &sv, sh);

                s_d3d.tex_ready = 1;
                s_d3d.tex_done_gen = s_cons_tex.gen;   /* content now in sync with guest atlas */
                s_d3d.tex_res_w = w; s_d3d.tex_res_h = h;
                { static int _au = 0; if (PS3_LOG_FIRST(_au, 3))
                    printf("[D3D12] atlas uploaded (%ux%u R8) -> textured\n", w, h); }
            }
        }
    }

    /* Frames with no ops (init/boot presents) don't count against the cap --
     * PNG-decode-heavy titles burn hundreds of empty presents before the first
     * real draw. */
    if (env_str("RTT_DUMP", &s_env_rtt_dump) && BK->draw_count > 0) { static int _f=0; int _cap = atoi(s_env_rtt_dump); if (_cap < 2) _cap = 14; if (PS3_LOG_FIRST(_f, _cap)) {
        fprintf(stderr, "[RTT] frame %d: %u ops\n", _f, BK->draw_count);
        for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &BK->draws[_d];
            fprintf(stderr, "[RTT]  op%02u %s rt=0x%X mrt=0x%X/0x%X/0x%X t0=0x%X fp=0x%X n=%u cmask=%X vp=%u,%u %ux%u blend=%d\n",
                _d, r->is_clear?"CLR ":(r->is_vp?"draw":"leg "), r->rt_off,
                r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                r->tex[0].raw, r->fp_addr, r->vertex_count,
                r->cmask, r->vp_x, r->vp_y, r->vp_w, r->vp_h, r->blend);
        }
    } }

    /* Debug: RTT_PASS=N shows pass N's output directly on screen (drops later
     * ops, retargets pass N to the backbuffer). */
    { const char* rp = env_str("RTT_PASS", &s_env_rtt_pass);
      if (rp) {
        int keep = atoi(rp), seen = 0; u32 cut = BK->draw_count;
        int viewrt = getenv("RTT_VIEWRT") != NULL;
        for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &BK->draws[_d];
            if (r->is_clear || !r->is_vp) continue;
            if (seen == keep) {
                /* Alone: retarget op N to the backbuffer. With RTT_VIEWRT:
                 * keep op N intact and pull the display composite forward so
                 * the chosen RT is shown as of this point in the chain. */
                if (!viewrt) { r->rt_off = 0; r->rt_mrt[0] = r->rt_mrt[1] = r->rt_mrt[2] = 0; }
                cut = _d + 1;
                break;
            }
            seen++;
        }
        if (viewrt) {
            for (u32 _j = cut; _j < BK->draw_count && _j < MAX_DRAWS; _j++) {
                D3D12DrawRecord* r = &BK->draws[_j];
                if (r->is_vp && !r->is_clear && r->rt_off == 0) {
                    if (cut < MAX_DRAWS) BK->draws[cut++] = *r;
                    break;
                }
            }
        }
        BK->draw_count = (cut < BK->draw_count) ? cut : BK->draw_count;
      } }

    /* DRAW_LIMIT=<N>: keep only the first N recorded ops this frame. The duck's
     * draws are ops 00..~03 of every frame, so a small limit shows the ducks
     * alone -- separating "the ducks never rasterize" from "later geometry is
     * painted over them". Diagnostic only. */
    { static int lim = -1;
      if (lim < 0) { const char* e = getenv("DRAW_LIMIT"); lim = e ? atoi(e) : 0; }
      if (lim > 0 && BK->draw_count > (u32)lim) BK->draw_count = (u32)lim; }

    /* DRAW_SKIP_TEX=<hex raw offset>: drop every op binding that texture on
     * unit 0. The ducks sit behind the water's slab geometry, so removing the
     * occluder is the way to see whether the duck itself renders. Diagnostic. */
    { static const char* sk = (const char*)1; static u32 want = 0;
      if (sk == (const char*)1) sk = getenv("DRAW_SKIP_TEX");
      want = draw_filter_tex(sk);
      if (want) {
        u32 keep = 0;
        for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
            if (!BK->draws[_d].is_clear && BK->draws[_d].tex[0].raw == want) continue;
            if (keep != _d) BK->draws[keep] = BK->draws[_d];
            keep++;
        }
        BK->draw_count = keep;
      } }

    /* DRAW_KEEP_TEX=<hex raw offset>: the inverse -- keep only the ops binding
     * that texture (plus clears). Isolates one object from everything drawn over
     * it, which is what finally shows the duck on its own. Diagnostic. */
    { static const char* kp = (const char*)1; static u32 want = 0;
      if (kp == (const char*)1) kp = getenv("DRAW_KEEP_TEX");
      want = draw_filter_tex(kp);
      /* DRAW_KEEP_NOCLEAR=1: also drop the clears. Keeping them preserves their
       * ORIGINAL position in the batch, so a clear that originally ran after the
       * kept draws still runs after them -- and wipes the very geometry being
       * isolated. That makes an object that renders fine look like it renders
       * nothing. */
      static int noclr = -1;
      if (noclr < 0) { const char* e = getenv("DRAW_KEEP_NOCLEAR"); noclr = e ? atoi(e) : 0; }
      /* DRAW_KEEP_BLEND=0|1: further restrict DRAW_KEEP_TEX to draws with that
       * blend flag. A mesh drawn twice -- once opaque, once blended -- is two
       * different passes (body vs reflection shell) that a texture filter alone
       * cannot separate. */
      static int kblend = -2;
      if (kblend == -2) { const char* e = getenv("DRAW_KEEP_BLEND");
                          kblend = e ? atoi(e) : -1; }
      if (want) {
        /* Emit the CLEARS FIRST, then the kept draws. Preserving the original
         * order means a clear that ran after them still runs after them and
         * wipes the isolated geometry; dropping the clears entirely (noclr)
         * leaves stale DEPTH that rejects most of its fragments. Neither shows
         * the object properly -- clear, then draw, does. */
        static D3D12DrawRecord kept[MAX_DRAWS];
        u32 nk = 0;
        if (!noclr)
            for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++)
                if (BK->draws[_d].is_clear && nk < MAX_DRAWS) kept[nk++] = BK->draws[_d];
        for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++)
            if (!BK->draws[_d].is_clear && BK->draws[_d].tex[0].raw == want
                && (kblend < 0 || BK->draws[_d].blend == kblend)
                && nk < MAX_DRAWS)
                kept[nk++] = BK->draws[_d];
        for (u32 _k = 0; _k < nk; _k++) BK->draws[_k] = kept[_k];
        BK->draw_count = nk;
      } }

    /* DRAW_LAST_TEX=<hex raw offset>: move the ops binding that texture to the
     * END of the batch so nothing is drawn over them. The duck's draws are ops
     * 00..03 of every frame and the tub wall is drawn afterwards across the same
     * screen area, so anything that defeats the depth sort hides the duck
     * completely. Reordering separates "occluded" from "not rendered". */
    { static const char* lt = (const char*)1; static u32 want = 0;
      if (lt == (const char*)1) lt = getenv("DRAW_LAST_TEX");
      want = draw_filter_tex(lt);
      if (want && BK->draw_count > 1) {
        static D3D12DrawRecord moved[MAX_DRAWS];
        u32 nm = 0, keep = 0;
        for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
            if (!BK->draws[_d].is_clear && BK->draws[_d].tex[0].raw == want) {
                if (nm < MAX_DRAWS) moved[nm++] = BK->draws[_d];
                continue;
            }
            if (keep != _d) BK->draws[keep] = BK->draws[_d];
            keep++;
        }
        for (u32 _m = 0; _m < nm && keep < MAX_DRAWS; _m++)
            BK->draws[keep++] = moved[_m];
        BK->draw_count = keep;
      } }

    /* Render-to-texture pre-pass: make sure an offscreen RT resource exists for
     * every non-display surface targeted this frame (so draws binding it as a
     * texture can resolve to it below, whatever the op order). Depth surfaces
     * too, and the colour copy of each one a draw samples: both settle their
     * size here, before any draw's SRV window points at them. */
    for (int _i = 0; _i < MAX_OFF_RTS; _i++) s_d3d.off_rt[_i].used = 0;
    for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &BK->draws[_d];
        if (dr->is_vp && dr->rt_off) {
            int _fslot = off_rt_get(dr->rt_off, dr->rt_w, dr->rt_h, dr->rt_fmt);
            /* Float-RT readback (NOTES fixes 20/21): this op wrote the
             * surface, so the guest copy is stale until we store it. */
            if (_fslot >= 0) {
                s_d3d.off_rt[_fslot].dirty = 1;
                if (dr->rt_pitch) s_d3d.off_rt[_fslot].gpitch = dr->rt_pitch;
            }
        }
        for (int _m = 0; _m < 3; _m++)
            if (dr->is_vp && dr->rt_mrt[_m])
                off_rt_get(dr->rt_mrt[_m], dr->rt_w, dr->rt_h, dr->rt_fmt);
        if (dr->is_vp && dr->zeta_off && (dr->rt_off || dr->no_color))
            off_ds_get(dr->zeta_off, dr->rt_w, dr->rt_h);
        for (int _u = 0; _u < 16; _u++) dr->tex_ds[_u] = -1;  /* set below for draws */
    }
    for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
        const D3D12DrawRecord* dr = &BK->draws[_d];
        for (int _u = 0; _u < 16 && dr->is_vp && !dr->is_clear; _u++) {
            const int ds = dr->tex[_u].set ? off_ds_find(dr->tex[_u].raw) : -1;
            if (ds < 0) continue;
            if (tex_depth_on() && (dr->tex[_u].fmt & 0x9F) == 0x90)
                continue;   /* TEX_DEPTH: u7 binds the surface directly as its
                             * R24_UNORM_X8 SRV -- a colour copy (0x08) of depth
                             * pixels is exactly what we are bypassing, and a
                             * stale copy is worse than none. */
            s_d3d.off_ds[ds].last_frame = s_d3d.frame_count;
            if (dr->tex[_u].raw == s_shd_zeta) s_shd_samples++;
            off_rt_get(dr->tex[_u].raw, s_d3d.off_ds[ds].guest_w, s_d3d.off_ds[ds].guest_h, 0x08u);
        }
    }

    /* Per-frame VP textures + guest-FP pipelines: for each VP draw, upload the
     * texture it had bound at submit time into a slot (plasma animates, so
     * contents re-upload every frame) and pre-build its FP PSO.
     * A texture whose offset matches an offscreen RT samples the RT directly
     * (tex_slot 1000+idx) -- no guest-memory upload. */
    double _pre0 = perf_on() ? perf_now() : 0.0;
    for (int _i = 0; _i < VP_TEX_SLOTS; _i++) s_d3d.vp_tex[_i].used = 0;
    s_srv_pend_gen++;                 /* new dedup generation: no sharing across prepasses */
    s_pp_prev_ok = 0;                 /* Task 2a: no consecutive-draw reuse across prepasses */
    s_srv_spare_next = 0;
    s_srv_bound_win = ~0u;
    for (u32 _d = 0; _d < BK->draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &BK->draws[_d];
        s_srv_win_of[_d] = _d;        /* default: this draw's own window */
        if (!dr->is_vp || dr->is_clear) s_pp_prev_ok = 0;   /* a non-VP draw breaks the run */
        s_srv_blank_bits[_d] = 0;     /* (unit masks: see below) */     /* Task 2.3: before the early continue, so a skipped draw never keeps last frame's bits */
        if (!dr->is_vp || dr->is_clear) continue;
        /* Debug: RTT_VIEWRT=<hex raw offset> makes display draws sample that
         * offscreen RT at t0 (the composite blit then shows it fullscreen). */
        { static const char* vr = (const char*)1;     /* hoisted: this runs per DRAW */
          if (vr == (const char*)1) vr = getenv("RTT_VIEWRT");
          if (vr && dr->rt_off == 0) {
              dr->tex[0].raw = (u32)strtoul(vr, NULL, 16);
              dr->tex[0].off = 0;
              dr->tex[0].set = 1;
          } }
        /* SCREENTEX=1: report draws that sample a DISPLAY-SIZED texture. On RSX
         * a title renders a reflection/refraction into a surface and then
         * samples it; our backend renders into a D3D backbuffer, so the guest
         * memory that sampler reads is never written and the texture comes back
         * empty. Finding which geometry does it is the first step to feeding it
         * the rendered image instead. */
        /* EMPTYTEX=1: which geometry binds a texture whose source is all zero.
         * An unresolved texture renders untextured, so this names the surfaces
         * affected instead of leaving it to guesswork. */
        { static int ed = -1;
          if (ed < 0) { const char* e = getenv("EMPTYTEX"); ed = e ? atoi(e) : 0; }
          extern uint8_t* vm_base;
          if (ed && vm_base) for (int _u = 0; _u < 4; _u++) {
              if (!dr->tex[_u].set || !dr->tex[_u].off) continue;
              u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
              for (u32 i2 = 0; i2 < sz && i2 < 0x20000u; i2 += 997)
                  if (vm_base[dr->tex[_u].off + i2]) { nz = 1; break; }
              if (!nz) {
                  static u32 seen[24]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 24) { seen[ns++] = dr->fp_addr;
                      /* Scan a window around the resolved address: if the pass
                       * that fills this surface ran but landed elsewhere, the
                       * data is nearby; if the whole window is zero it was never
                       * produced. */
                      /* Same offset through BOTH context DMAs: a texture the
                       * guest put in main memory but that we resolve as LOCAL
                       * reads as untouched VRAM, i.e. all zeros. */
                      { extern u32 cellGcmResolveLocated(int, u32);
                        u32 la = cellGcmResolveLocated(1, dr->tex[_u].raw);
                        u32 ma = cellGcmResolveLocated(0, dr->tex[_u].raw);
                        u32 ln = 0, mn = 0;
                        for (u32 i4 = 0; i4 < 0x20000u; i4 += 997) {
                            if (vm_base[la + i4]) ln++;
                            if (vm_base[ma + i4]) mn++;
                        }
                        fprintf(stderr, "[TEXLOC] raw=0x%08X LOCAL@0x%08X nz=%u  MAIN@0x%08X nz=%u%c",
                                dr->tex[_u].raw, la, ln, ma, mn, 10); }
                      { u32 base = dr->tex[_u].off & ~0xFFFFFu;
                        for (u32 w = 0; w < 0x400000u; w += 0x100000u) {
                            u32 nzc = 0;
                            for (u32 i3 = 0; i3 < 0x100000u; i3 += 1021)
                                if (vm_base[base + w + i3]) nzc++;
                            fprintf(stderr, "[EMPTYSCAN] 0x%08X..+1MB nonzero %u/1027%c",
                                    base + w, nzc, 10);
                        } }
                      fprintf(stderr, "[EMPTYTEX] fp=0x%X unit=%d raw=0x%08X res=0x%08X %ux%u"
                                      " fmt=0x%02X verts=%u vp=%u,%u %ux%u%c",
                              dr->fp_addr, _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                              dr->tex[_u].h, dr->tex[_u].fmt, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              }
          } }
        { static int sd = -1;
          if (sd < 0) { const char* e = getenv("SCREENTEX"); sd = e ? atoi(e) : 0; }
          if (sd) for (int _u = 0; _u < 4; _u++)
              if (dr->tex[_u].set && dr->tex[_u].w == s_d3d.width &&
                  dr->tex[_u].h == s_d3d.height) {
                  static u32 seen[16]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[SCREENTEX] unit=%d raw=0x%08X %ux%u fmt=0x%02X"
                                      " fp=0x%X verts=%u vp=%u,%u %ux%u%c",
                              _u, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h,
                              dr->tex[_u].fmt, dr->fp_addr, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              } }
        /* Fill this draw's t0-t15 SRV window (DRAW_SRV_BASE + d*16): each
         * unit resolves to an offscreen RT (sampled directly), an uploaded
         * guest texture, or a null SRV. Units 4-15 exist because the
         * character-maker shader samples unit 4 (log-7 tex-units=0x1B). */
        double _sv0 = perf_detail_on() ? perf_now() : 0.0;
        /* Units this program fetches; the rest get no descriptor, upload or
         * colour copy (nothing reads them). Non-VP draws keep all 16. */
        const u32 samp_mask = dr->is_vp ? fp_sample_mask(dr->fp_addr) : 0xFFFFu;
        int srv_null[16] = {0};   /* set below when a unit binds a NULL SRV */
        /* Build this draw's table in s_srv_pend: every unit starts as a NULL SRV
         * (what the loop writes for unbound units); bound units overwrite it. */
        for (int _k = 0; _k < 16; _k++) {
            s_srv_pend[_k].res = NULL; s_srv_pend[_k].fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            s_srv_pend[_k].mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s_srv_pend[_k].cube = 0; s_srv_pend[_k].valid = 1;
        }
        /* Task 2a: same inputs as the previous VP draw -> copy its outputs. */
        {   PrepKey pk;
            memset(&pk, 0, sizeof pk);
            pk.fp_addr = dr->fp_addr; pk.zeta_off = dr->zeta_off;
            pk.samp_mask = samp_mask; pk.is_vp = dr->is_vp ? 1u : 0u;
            for (int _u = 0; _u < 16; _u++) {
                pk.t[_u].raw = dr->tex[_u].raw; pk.t[_u].off = dr->tex[_u].off; pk.t[_u].w = dr->tex[_u].w; pk.t[_u].h = dr->tex[_u].h;
                pk.t[_u].fmt = dr->tex[_u].fmt; pk.t[_u].dim = dr->tex[_u].dim; pk.t[_u].ctrl1 = dr->tex[_u].ctrl1;
                pk.t[_u].cube = dr->tex[_u].cube; pk.t[_u].mips = dr->tex[_u].mips; pk.t[_u].addr = dr->tex[_u].addr;
                pk.t[_u].filter = dr->tex[_u].filter; pk.t[_u].ctrl0 = dr->tex[_u].ctrl0; pk.t[_u].border = dr->tex[_u].border;
                pk.t[_u].set = dr->tex[_u].set;
            }
            if (s_pp_prev_ok && prep_key_equal(&pk, &s_pp_prev_key)) {
                const D3D12DrawRecord* pv = &BK->draws[s_pp_prev_d];
                s_srv_win_of[_d] = s_srv_win_of[s_pp_prev_d];
                s_srv_blank_bits[_d] = s_srv_blank_bits[s_pp_prev_d];
                memcpy(dr->tex_rt, pv->tex_rt, sizeof dr->tex_rt);
                memcpy(dr->tex_ds, pv->tex_ds, sizeof dr->tex_ds);
                dr->tex_set_mask = pv->tex_set_mask; dr->tex_ds_mask = pv->tex_ds_mask;
                dr->tex_depth_mask = pv->tex_depth_mask; dr->tex_rt_mask = pv->tex_rt_mask;
                s_srv_reuse++;
                goto prep_reuse_done;
            }
            s_pp_prev_key = pk;
        }
        s_srv_pend_base = srv_win_base(_d);
        s_srv_pend_on = 1;
        for (int _u = 0; _u < 16; _u++) {
            u32 wslot = srv_win_base(_d) + (u32)_u;
            dr->tex_rt[_u] = -1;
            if (!(samp_mask & (1u << _u))) continue;
            /* TEX_DEPTH=1: a DEPTH24_D8 (0x90) sample whose guest offset is a
             * live off_ds surface (u7's shadow map): bind the surface's own
             * R24_UNORM_X8 SRV directly, remapped through the sampler's
             * control1 (same semantics the colour-copy path applies via
             * rsx_remap_to_d3d), and skip the colour copy below. off_ds_get
             * already transitions it to shader-read; the execute pass moves
             * it again per-draw if a later draw rebinds it as DSV. When the
             * offset is not a live surface (TEX_DEPTH off would never get
             * here; on = stale), fall through to the legacy vp_upload path. */
            if (tex_depth_on() && dr->tex[_u].set && (dr->tex[_u].fmt & 0x9F) == 0x90) {
                const int _dsd = off_ds_find(dr->tex[_u].raw);
                if (_dsd >= 0) {
                    if (dr->tex[_u].raw == s_shd_zeta) s_shd_samples++;
                    off_ds_transition(_dsd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    /* srv_write(slot, res, FORMAT, mapping): the off_ds view is
                     * R24_UNORM_X8_TYPELESS (created in off_ds_get); the
                     * component crossbar is the mapping argument. wslot is this
                     * unit's slot in the draw's own t0-t15 window. */
                    srv_write(wslot, s_d3d.off_ds[_dsd].res,
                              DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
                              rsx_remap_to_d3d(dr->tex[_u].ctrl1, 0x90));
                    continue;
                }
            }

            /* A depth surface read as a texture: its colour copy (made in the
             * RT pre-pass), refreshed from the depth buffer just before this
             * draw (ds_convert). */
            if (dr->tex[_u].set) {
                const int ds = off_ds_find(dr->tex[_u].raw);
                const int crt = ds >= 0 ? off_rt_find(dr->tex[_u].raw) : -1;
                if (crt >= 0) {
                    dr->tex_rt[_u] = crt;
                    dr->tex_ds[_u] = ds;
                    srv_write(wslot, s_d3d.off_rt[crt].res, (DXGI_FORMAT)s_d3d.off_rt[crt].dxgi,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            /* Display-sized sampler source -> the rendered frame. */
            /* Round 45: a display buffer is matched by its offset (cellGcmOffsetIsDisplay), so this works at any output
             * resolution. The host-size test is kept for the 720p-native case. A 1280x720 UI texture at 1080p fails both. */
            if (dr->tex[_u].set && s_screen_copy &&
                (cellGcmOffsetIsDisplay(dr->tex[_u].raw) ||
                 (dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height))) {
                static int en = -1;
                if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
                if (en) {
                    { static int _n = 0; if (PS3_LOG_FIRST(_n, 3))
                        fprintf(stderr, "[SCREENTEX] bound frame copy at unit %d for"
                                        " fp=0x%X (%ux%u)%c", _u, dr->fp_addr,
                                dr->tex[_u].w, dr->tex[_u].h, 10); }
                    srv_write(wslot, s_screen_copy, DXGI_FORMAT_R8G8B8A8_UNORM,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            /* A sampler whose guest buffer was never written, at the size of a
             * reduced-viewport pass we captured: that pass IS its producer. */
            if (dr->tex[_u].set && dr->tex[_u].off && s_subvp_n) {
                int hit = -1;
                for (int i = 0; i < s_subvp_n; i++)
                    if (s_subvp[i].res && s_subvp[i].w == dr->tex[_u].w &&
                        s_subvp[i].h == dr->tex[_u].h) { hit = i; break; }
                if (hit >= 0) {
                    extern uint8_t* vm_base;
                    u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
                    for (u32 i5 = 0; i5 < sz && i5 < 0x20000u; i5 += 997)
                        if (vm_base[dr->tex[_u].off + i5]) { nz = 1; break; }
                    if (!nz) {
                        { static int _n = 0; if (getenv("SUBVP_DBG") && PS3_LOG_FIRST(_n, 8))
                            fprintf(stderr, "[SUBVP] unit %d fp=0x%X <- captured %ux%u%c",
                                    _u, dr->fp_addr, dr->tex[_u].w, dr->tex[_u].h, 10); }
                        srv_write(wslot, s_subvp[hit].res, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                        continue;
                    }
                }
            }
            if (dr->tex[_u].set) {
                int rt = off_rt_find(dr->tex[_u].raw);
                if (rt >= 0) {
                    dr->tex_rt[_u] = rt;
                    /* The HDR luminance chain samples its live R32_FLOAT /
                     * RGBA32_FLOAT targets here (barrier: the per-draw
                     * tex_rt loop moves them to PS_RESOURCE). The new float
                     * formats honour the sampler's RSX component remap
                     * (identity by default -> .xxxx reads the float channel);
                     * every existing format keeps the default mapping it has
                     * always rendered with. */
                    const u32 _rbf = dr->tex[_u].fmt & 0x9F;
                    srv_write(wslot, s_d3d.off_rt[rt].res, (DXGI_FORMAT)s_d3d.off_rt[rt].dxgi,
                              (_rbf == 0x9C || _rbf == 0x9B)
                                  ? rsx_remap_to_d3d(dr->tex[_u].ctrl1, _rbf)
                                  : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
                u32 _bf = dr->tex[_u].fmt & 0x9F;
                if (dr->tex[_u].off &&
                    (_bf == 0x81 || _bf == 0x85 || _bf == 0x8B ||
                     (_bf >= 0x86 && _bf <= 0x88) || _bf == 0x9E ||
                     _bf == 0x9A || _bf == 0x90 ||
                     _bf == 0x9C || _bf == 0x9B)) {
                    const u64 _ttk = perf_on() ? vt_tsc() : 0;
                    int _cube = dr->tex[_u].cube && (dr_cube_mask(dr) & (1u << _u));
                    int ts = vp_upload_tex_slot(dr->tex[_u].off, dr->tex[_u].w,
                                                dr->tex[_u].h, dr->tex[_u].fmt,
                                                _cube, dr->tex[_u].mips);
                    if (perf_on()) s_perf_tex += (double)(vt_tsc() - _ttk) * s_vt_ms_per_tick;
                    s_perf_ntex++;   /* counts are kept whatever the timer policy */
                    s_perf_texbytes += (u64)dr->tex[_u].w * dr->tex[_u].h * 4u;
                    /* Both forms of the offset are in hand here; the filters
                     * compare the BOUND one. */
                    if (s_duck_off && dr->tex[_u].off == s_duck_off)
                        s_duck_raw = dr->tex[_u].raw;
                    if (ts >= 0) {
                        DXGI_FORMAT sf =
                            (_bf == 0x85 || _bf == 0x9E) ? DXGI_FORMAT_R8G8B8A8_UNORM :
                            (_bf == 0x8B) ? DXGI_FORMAT_R8G8_UNORM :
                            (_bf == 0x86) ? DXGI_FORMAT_BC1_UNORM :
                            (_bf == 0x87) ? DXGI_FORMAT_BC2_UNORM :
                            (_bf == 0x88) ? DXGI_FORMAT_BC3_UNORM :
                            (_bf == 0x9A) ? DXGI_FORMAT_R16G16B16A16_FLOAT :
                            (_bf == 0x90) ? DXGI_FORMAT_R32_FLOAT :
                            (_bf == 0x9C) ? DXGI_FORMAT_R32_FLOAT :
                            (_bf == 0x9B) ? DXGI_FORMAT_R32G32B32A32_FLOAT :
                                            DXGI_FORMAT_R8_UNORM;
                        if (s_d3d.vp_tex[ts].tpfmt) sf = s_d3d.vp_tex[ts].tpfmt;   /* HD texture pack */
                        srv_write_ex(wslot, s_d3d.vp_tex[ts].res, sf,
                                  s_d3d.vp_tex[ts].tpmap ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
                                  : (_bf == 0x81) ? 0x1000
                                                  : rsx_remap_to_d3d(dr->tex[_u].ctrl1, _bf),
                                  _cube);
                        continue;
                    }
                }
            }
            /* TEX_BINDDBG=<N>: a unit that ends up with a NULL SRV. The draw is
             * still recorded, lit and transformed -- it just samples nothing,
             * which renders as a solid black object. */
            { static int cap = -1, n = 0;
              if (cap < 0) { const char* e = getenv("TEX_BINDDBG"); cap = e ? atoi(e) : 0; }
              if (cap && n < cap && dr->tex[_u].set) { n++;
                fprintf(stderr, "[TEXBIND] null SRV unit=%d raw=0x%X off=0x%X %ux%u fmt=0x%02X%c",
                        _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                        dr->tex[_u].h, dr->tex[_u].fmt, 10); } }
            srv_null[_u] = 1;
            srv_write(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        }
        /* Task 2a: TEX_DEPTH blank BEFORE dedup. A unit that samples the surface
         * the draw writes as its depth target reads NULL (the same predicate the
         * execute pass applies). Writing that NULL into the pending table puts it
         * in the dedup key, so every draw with this blank pattern shares a table
         * instead of taking a private copy in the execute pass. */
        if (tex_depth_on()) {
            for (int _u = 0; _u < 16; _u++) {
                if (!dr->tex[_u].set || (dr->tex[_u].fmt & 0x9F) != 0x90) continue;
                const int _dsd = off_ds_find(dr->tex[_u].raw);
                if (_dsd < 0 || off_ds_find(dr->zeta_off) != _dsd) continue;
                s_srv_blank_bits[_d] |= 1u << _u;
                srv_write(srv_win_base(_d) + (u32)_u, NULL,
                          DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
            }
        }
        /* Task 3: unit masks for the execute loops. Bit u is set iff the loop
         * that tests it would act on unit u, so skipping a zero mask skips
         * nothing: tex_set (sampler), tex_ds (ds_convert), tex_depth (blank
         * predicate), tex_rt (off_rt_transition). Built from the entries the
         * prepass just wrote; no entry changes after this point. */
        dr->tex_set_mask = dr->tex_ds_mask = dr->tex_depth_mask = dr->tex_rt_mask = 0;
        for (int _u = 0; _u < 16; _u++) {
            const u16 bit = (u16)(1u << _u);
            if (dr->tex[_u].set) {
                dr->tex_set_mask |= bit;
                if ((dr->tex[_u].fmt & 0x9F) == 0x90) dr->tex_depth_mask |= bit;
            }
            if (dr->tex_ds[_u] >= 0) dr->tex_ds_mask |= bit;
            if (dr->tex_rt[_u] >= 0) dr->tex_rt_mask |= bit;
        }
        s_srv_pend_on = 0;
        {
            const u32 hb = srv_pend_hash() & (SRV_DEDUP_N - 1u);
            s_srv_dedup_draws++;
            if (s_srv_dedup[hb].gen == s_srv_pend_gen &&
                srv_pend_equals_win(s_srv_dedup[hb].owner)) {
                s_srv_win_of[_d] = s_srv_dedup[hb].owner;   /* shared: zero writes */
                s_srv_dedup_hits++;
            } else {
                srv_pend_flush(_d);
                s_srv_dedup[hb].gen = s_srv_pend_gen;
                s_srv_dedup[hb].owner = _d;
            }
        }
        if (perf_detail_on()) s_perf_srv += perf_now() - _sv0;
prep_reuse_done:
        s_pp_prev_ok = 1; s_pp_prev_d = _d;
        /* [TEX11] ON by default: the first 5 draws of the two Tutorial scene
         * programs (fp_01569101 / fp_01579B01), units 11 (world irradiance)
         * plus 6 and 7. One glance answers whether the sampler was enabled,
         * where it points, what the guest declared, whether the SRV that
         * actually got bound is real (a NULL SRV renders solid black -- see
         * TEX_BINDDBG), and what the first texel in guest memory contains
         * (raw0, big-endian as the PPU reads it). */
        { static u32 _n11;
          u32 _f11 = dr->fp_addr;
          if ((_f11 == 0x01569101u || _f11 == 0x01579B01u) && _n11 < 5u) {
              extern uint8_t* vm_base;
              u32 _cm = dr_cube_mask(dr);
              _n11++;
              for (int k = 0; k < 3; k++) {
                  static const int us[3] = { 11, 6, 7 };
                  int u = us[k];
                  u32 o = dr->tex[u].off;
                  u32 raw0 = 0;
                  if (vm_base && o)
                      raw0 = ((u32)vm_base[o] << 24) | ((u32)vm_base[o + 1] << 16)
                           | ((u32)vm_base[o + 2] << 8) | (u32)vm_base[o + 3];
                  fprintf(stderr,
                          "[TEX11]%s fp=0x%08X en=%d off=0x%08X fmt=0x%08X %ux%u"
                          " cube=%d cube_mask=0x%08X srv_ok=%d raw0=0x%08X%c",
                          k == 0 ? "" : k == 1 ? "  u6" : "  u7",
                          _f11, dr->tex[u].set, o, dr->tex[u].fmt,
                          dr->tex[u].w, dr->tex[u].h, dr->tex[u].cube, _cm,
                          !srv_null[u], raw0, 10);
              }
          } }
        /* [TEXALL] spec: ONE-TIME full texture dump at the first draw of
         * fp=0x01569101 -- 16 lines u=0..15 with en, off, fmt, WxH, cube,
         * srv_ok, raw0. fmt/WxH are what the guest DECLARED (bind records
         * declared state for every format before the whitelist), so
         *   en=0, fmt=0        -> the unit was never written;
         *   en=0, fmt!=0, w=0  -> written without image_rect (early return);
         *   en=0, fmt!=0, w>0  -> the format whitelist rejected it;
         *   en=1, srv_ok=0     -> whitelisted but the draw-side bind failed. */
        { static int _texall_done = 0;
          if (!_texall_done && dr->fp_addr == 0x01569101u) {
              extern uint8_t* vm_base;
              _texall_done = 1;
              for (int u = 0; u < 16; u++) {
                  u32 o = dr->tex[u].off;
                  u32 raw0 = 0;
                  if (vm_base && o)
                      raw0 = ((u32)vm_base[o] << 24) | ((u32)vm_base[o + 1] << 16)
                           | ((u32)vm_base[o + 2] << 8) | (u32)vm_base[o + 3];
                  fprintf(stderr,
                          "[TEXALL] u=%d en=%d off=0x%08X fmt=0x%08X %ux%u"
                          " cube=%d srv_ok=%d raw0=0x%08X%c",
                          u, dr->tex[u].set, o, dr->tex[u].fmt,
                          dr->tex[u].w, dr->tex[u].h, dr->tex[u].cube,
                          srv_null[u] ? 0 : 1, raw0, 10);
              }
          }
        }
        const u64 _ps0k = perf_on() ? vt_tsc() : 0;
        if (dr->fp_addr) {
            /* Round 29: keep the result for execute instead of discarding it (the second lookup per draw). */
            s_draw_pso[_d] = vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                           dr_num_rts(dr),
                                           dr->rt_off ? rsx_surface_dxgi(dr->rt_fmt)
                                                      : DXGI_FORMAT_R8G8B8A8_UNORM,
                                           dr->fp_ctrl, dr->cmask, dr->cull, dr_cube_mask(dr),
                                           dr->zs_key, fp_force_want(dr), dr);
            s_draw_pso_mut[_d] = __atomic_load_n(&s_vpfp_mut, __ATOMIC_RELAXED);
            s_draw_pso_ok[_d] = 1;
        }
        if (perf_on()) s_perf_pso += (double)(vt_tsc() - _ps0k) * s_vt_ms_per_tick;
    }

    /* Round 42: guest-FP PSOs still compiling get a bounded wait (DES_APSO_WAIT_MS) so their draws are not skipped. */
    apso_wait_frame();

    /* Transition render target to RENDER_TARGET state */
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = s_d3d.render_targets[fi];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

    /* Get RTV handle for current frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);
    rtv_handle.ptr += fi * s_d3d.rtv_descriptor_size;

    /* Get DSV handle (single depth buffer shared across frames) */
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
    s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);

    if (perf_on()) s_perf_pre += perf_now() - _pre0;
    double _rf_t2 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] prepass ends */
    /* Set render target + depth */
    dl_reset();
    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);

    /* Clear color and depth */
    s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
        s_d3d.cmd_list, rtv_handle, s_d3d.clear_color, 0, NULL);
    s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(
        s_d3d.cmd_list, dsv_handle,
        D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        1.0f, 0, 0, NULL);

    /* Set viewport and scissor */
    D3D12_VIEWPORT viewport = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height};
    s_dl_vp_ok = 0;
    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &viewport);
    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &scissor);

    /* Bind pipeline state and push MVP if anything to draw */
    if (s_d3d.pipeline_ready && BK->draw_count > 0) {
        dl_reset();
        s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.root_signature);
        s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &s_d3d.vb_view);

        /* Make the atlas SRV heap current and bind its table (t0) for textured
         * draws. Safe to set even if no draw is textured. */
        if (s_d3d.tex_ready && s_d3d.srv_heap) {
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap };
            s_srv_bound_win = ~0u; s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_srv_bound_win = ~0u;
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
        }

        /* Push the MVP matrix from RSX vertex constants slots 0..3.
         * If the game hasn't written any constants (e.g. placeholder data
         * already in clip space), fall back to identity. */
        float mvp[16];
        const rsx_state* st = CUR_RST;
        int have_mvp = 0;
        if (st) {
            for (u32 r = 0; r < 4; r++) {
                for (u32 c = 0; c < 4; c++) {
                    float v = st->vertex_constants[r][c];
                    mvp[r * 4 + c] = v;
                    if (v != 0.0f) have_mvp = 1;
                }
            }
        }
        if (!have_mvp) {
            memset(mvp, 0, sizeof(mvp));
            mvp[0] = mvp[5] = mvp[10] = mvp[15] = 1.0f; /* identity */
        }
        s_d3d.cmd_list->lpVtbl->SetGraphicsRoot32BitConstants(
            s_d3d.cmd_list, 0 /*root param 0*/, 16, mvp, 0);

        /* D3D12_IQ=1: dump exactly what the GPU is about to see -- the MVP root
         * constants and the first uploaded host vertices. The legacy path draws
         * with no validation errors yet produces zero pixels, so the geometry
         * must be degenerate/off-screen post-VS. */
        { static int _vd = -1;
          if (_vd < 0) { const char* e = getenv("D3D12_IQ"); _vd = e ? 1 : 0; }
          static int _n = 0;
          if (_vd && _n < 3) {
            _n++;
            fprintf(stderr, "[D3D12-DBG] have_mvp=%d draw_count=%u vb_offset=%u\n",
                    have_mvp, BK->draw_count, BK->vb_offset);
            fprintf(stderr, "[D3D12-DBG] mvp rows: [%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]"
                            "[%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]\n",
                    mvp[0],mvp[1],mvp[2],mvp[3], mvp[4],mvp[5],mvp[6],mvp[7],
                    mvp[8],mvp[9],mvp[10],mvp[11], mvp[12],mvp[13],mvp[14],mvp[15]);
            if (s_d3d.vb_mapped) {
                /* host vertex = 9 floats (pos3 + col4 + uv2), VERTEX_STRIDE=36 */
                const float* bv = (const float*)s_d3d.vb_mapped;
                for (int k = 0; k < 3; k++) {
                    const float* v = bv + k * 9;
                    fprintf(stderr, "[D3D12-DBG]  hostvert[%d] pos=(%.3f,%.3f,%.3f) col=(%.2f,%.2f,%.2f,%.2f)\n",
                            k, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
                }
            }
            for (u32 d = 0; d < BK->draw_count && d < 3; d++) {
                const D3D12DrawRecord* dr = &BK->draws[d];
                fprintf(stderr, "[D3D12-DBG]  draw[%u] is_vp=%d is_clear=%d topo=%u cnt=%u vbofs=%u startv=%u rt=%u\n",
                        d, dr->is_vp, dr->is_clear, dr->topology, dr->vertex_count,
                        dr->vb_byte_offset, dr->vb_byte_offset / VERTEX_STRIDE, dr->rt_off);
            }
            fflush(stderr);
          } }

        /* Replay each recorded draw with its own primitive topology and
         * the matching PSO class (triangle / line / point). The PSO class
         * must match the topology or D3D12 rejects the draw. */
        u32 last_topo = 0xFFFFFFFFu;
        ID3D12PipelineState* last_pso = NULL;
        u32 draws = BK->draw_count;
        if (draws > MAX_DRAWS) draws = MAX_DRAWS;
        for (u32 d = 0; d < draws; d++) {
            const D3D12DrawRecord* dr = &BK->draws[d];
            if (dr->is_vp) continue; /* drawn by the VP pass below */

            /* Select PSO: textured triangles (dbgfont) use the atlas PSO;
             * otherwise pick by topology class. */
            ID3D12PipelineState* target_pso = s_d3d.pipeline_state; /* default triangle */
            if (dr->textured && s_d3d.tex_ready && s_d3d.pipeline_state_tex) {
                target_pso = s_d3d.pipeline_state_tex;
            } else if (dr->topology == RSX_TOPOLOGY_POINTS) {
                target_pso = s_d3d.pipeline_state_points
                             ? s_d3d.pipeline_state_points : s_d3d.pipeline_state;
            } else if (dr->topology == RSX_TOPOLOGY_LINES ||
                       dr->topology == RSX_TOPOLOGY_LINE_STRIP) {
                target_pso = s_d3d.pipeline_state_lines
                             ? s_d3d.pipeline_state_lines : s_d3d.pipeline_state;
            }
            if (target_pso != last_pso) {
                dl_reset();
                s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, target_pso);
                last_pso = target_pso;
            }
            if (dr->topology != last_topo) {
                s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, topo_to_d3d(dr->topology));
                last_topo = dr->topology;
            }
            u32 start_vert = dr->vb_byte_offset / VERTEX_STRIDE;
            zp_draw_begin(d, dr->occ_tag);
            s_d3d.cmd_list->lpVtbl->DrawInstanced(
                s_d3d.cmd_list, dr->vertex_count, 1, start_vert, 0);
            zp_draw_end(d, dr->occ_tag);
        }
    }

    /* VP pass: real decompiled vertex program + atlas alpha-test PS. Feeds raw
     * float4 attrib0 from vp_vb and the vp_c[] constant bank. */
    if (s_d3d.vp_ready && BK->draw_count > 0) {
        int any = 0;
        for (u32 d = 0; d < BK->draw_count && d < MAX_DRAWS; d++)
            if (BK->draws[d].is_vp) { any = 1; break; }
        /* Textured geometry (dbgfont atlas) uses the sampling PS; untextured 3D
         * (vkcube) uses the colour-only PS. Fall back to whichever exists. */
        ID3D12PipelineState* vpso =
            (s_d3d.tex_ready && s_d3d.pipeline_state_vp) ? s_d3d.pipeline_state_vp
                                                         : s_d3d.pipeline_state_vp_color;
        if (!vpso) vpso = s_d3d.pipeline_state_vp;
        { static int cap = -1, n = 0;
          if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
          if (cap && n < cap) { n++;
            u32 nvp = 0, nclr = 0;
            for (u32 d2 = 0; d2 < BK->draw_count && d2 < MAX_DRAWS; d2++) {
                if (BK->draws[d2].is_vp)    nvp++;
                if (BK->draws[d2].is_clear) nclr++;
            }
            fprintf(stderr, "[VPPASS] records=%u is_vp=%u clears=%u any=%d vpso=%p rootsig=%p\n",
                    BK->draw_count, nvp, nclr, any,
                    (void*)vpso, (void*)s_d3d.vp_root_sig); } }
        if (any && vpso) {
            dl_reset();
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
            dl_reset();
            s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, vpso);
            s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            dl_reset();
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb));
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap, s_d3d.samp_heap };
            s_srv_bound_win = ~0u; s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_srv_bound_win = ~0u;
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
            int samp_tbl_bound = -1;   /* Round 29B: slot bound at root 3 (reset with every root-signature bind) */
            D3D12_VERTEX_BUFFER_VIEW vbv;
            vbv.BufferLocation = s_d3d.vp_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_vb)
                               + (u64)BK->vp_parity * VP_BANK_BYTES;
            vbv.SizeInBytes    = VP_BANK_BYTES;
            vbv.StrideInBytes  = 256;   /* 16 float4 attrib slots */
            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
            /* DES_VCACHE arena views (Task 1): cache hits draw from these. */
            D3D12_VERTEX_BUFFER_VIEW vbv_arena = {0};
            D3D12_INDEX_BUFFER_VIEW ibv_arena = {0};
            if (vc_vb_arena && vc_ib_arena) {
                vbv_arena.BufferLocation = vc_vb_arena->lpVtbl->GetGPUVirtualAddress(vc_vb_arena);
                vbv_arena.SizeInBytes    = vc_vb_cap * 256u;
                vbv_arena.StrideInBytes  = 256;
                ibv_arena.BufferLocation = vc_ib_arena->lpVtbl->GetGPUVirtualAddress(vc_ib_arena);
                ibv_arena.SizeInBytes    = vc_ib_cap * 4u;
                ibv_arena.Format         = DXGI_FORMAT_R32_UINT;
            }
            int cur_vb_arena = 0;   /* 0 = parity vp_vb bound, 1 = arena bound */
            unsigned cur_vb_stride = RSX_VTX_BASE_STRIDE;   /* Round 30: stride of the bound view (arena: 256) */
            D3D12_GPU_DESCRIPTOR_HANDLE gh_base;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh_base);
            int cur_rt = -1;                       /* target A: -1 = backbuffer */
            int ib_bound = 0;                      /* vp_ib bound for indexed records */
            float vp_last_w = 0, vp_last_h = 0;    /* for DRAWARGS */
            float dvp_x = 0, dvp_y = 0, dvp_w = 0, dvp_h = 0;  /* per-draw, for DRAWARGS */
            int cur_m[3] = {-1, -1, -1};           /* MRT B/C/D: -1 = unbound   */
            int cur_z = -1, cur_nc = 0, force_rebind = 0;   /* OffDS bound (-1 = shared buffer) */
            D3D12_CPU_DESCRIPTOR_HANDLE cur_dsv = dsv_handle;
            double _rec0 = perf_on() ? perf_now() : 0.0;
            int seen_small_vp = 0, captured = 0;
            /* Round 45: dr->vp_w/vp_h are guest pixels (CUR_RST->viewport_w). Compare them with the guest display
             * width, not the host back buffer, which is larger at DES_RES>1. Equal to s_d3d.width at 720p-native. */
            const u32 gdw = (CUR_RST && CUR_RST->surface_clip_w) ? CUR_RST->surface_clip_w : s_d3d.width;
            /* Task 2b: GPU virtual addresses of the fixed per-frame buffers, read
             * once here instead of per draw (these resources are not replaced
             * inside the draw loop). */
            const u64 va_vp_cb   = s_d3d.vp_cb   ? s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb)     : 0;
            const u64 va_vp_fpcb = s_d3d.vp_fpcb ? s_d3d.vp_fpcb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_fpcb) : 0;
            const u64 va_vp_ib   = s_d3d.vp_ib   ? s_d3d.vp_ib->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_ib)     : 0;
            /* Task 3.2: sampler heap start, read once (was once per draw). */
            D3D12_GPU_DESCRIPTOR_HANDLE samp_gh = {0};
            if (s_d3d.samp_heap)
                s_d3d.samp_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &samp_gh);
            dedup_stats_tick();
            for (u32 d = 0; d < BK->draw_count && d < MAX_DRAWS; d++) {
                const D3D12DrawRecord* dr = &BK->draws[d];
                if (!dr->is_vp) continue;
                s_dd.draws++;
                for (int _u = 0; dr->tex_ds_mask && _u < 16; _u++) {   /* Task 3.3: O(1) when no unit reads a DS */
                    if (!(dr->tex_ds_mask & (1u << _u))) continue;
                    const int ds = dr->tex_ds[_u];
                    if (ds < 0 || ds == cur_z || s_d3d.off_ds[ds].conv_gen == s_d3d.off_ds[ds].gen)
                        continue;
                    ds_convert(ds, dr->tex_rt[_u]);
                    dl_reset();
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
                    { ID3D12DescriptorHeap* hp2[] = { s_d3d.srv_heap, s_d3d.samp_heap };
                      s_srv_bound_win = ~0u; s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, hp2); }
                    samp_tbl_bound = -1;
                    force_rebind = 1;
                }
                /* TEX_DEPTH=1: setup bound off_ds's R24_UNORM_X8 SRV for
                 * depth-format units; this draw executes after other draws may
                 * have written those surfaces (transition back to shader-read).
                 * If THIS draw writes the surface (it is the pass's DSV), blank
                 * the slot instead -- a resource bound as DSV cannot also be
                 * sampled (off_ds_transition handles the state change either
                 * way; it is a no-op when the state already matches). */
                if (tex_depth_on() && dr->tex_depth_mask) {
                    for (int _u = 0; _u < 16; _u++) {
                        if (!(dr->tex_depth_mask & (1u << _u)))   /* == set && fmt == 0x90 */
                            continue;
                        const int _dsd = off_ds_find(dr->tex[_u].raw);
                        if (_dsd < 0) continue;
                        off_ds_transition(_dsd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        if (off_ds_find(dr->zeta_off) == _dsd &&
                            !(s_srv_blank_bits[d] & (1u << _u)))
                            srv_write(srv_win_base(srv_private_win(d)) + _u, NULL,
                                      DXGI_FORMAT_R8G8B8A8_UNORM,
                                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    }
                }
                /* The reduced-viewport passes (this title's reflection, drawn
                 * into a region of the same target) finish here -- snapshot
                 * before the full-screen scene overwrites them. */
                if (!dr->is_clear) {
                    if (dr->vp_w && dr->vp_w < gdw) {
                        seen_small_vp = 1;
                        subvp_note(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h);
                    }
                    else if (seen_small_vp && !captured &&
                             dr->vp_w == gdw && dr->rt_off == 0) {
                        captured = 1;
                        screen_copy_capture(fi);
                        subvp_capture(fi);
                        dl_reset();
                        s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                            s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);
                    }
                }
                /* Render-to-texture: retarget when this op's surfaces differ.
                 * A pass with a depth surface binds its OffDS; one without
                 * shares a single depth buffer, cleared per switch. */
                int want  = (dr->rt_off && !dr->no_color) ? off_rt_find(dr->rt_off) : -1;
                /* Remember where geometry actually went: off_rt_find() matches
                 * on offset alone and slots share offsets at different sizes,
                 * so the composite cannot just look the source up by address. */
                if (want >= 0) { s_last_drawn_slot = want; s_last_drawn_off = dr->rt_off; }
                int wantm[3];
                for (int _m = 0; _m < 3; _m++)
                    wantm[_m] = (dr->rt_mrt[_m] && !dr->no_color) ? off_rt_find(dr->rt_mrt[_m]) : -1;
                /* The draw's own depth surface, or the shared buffer for a pass
                 * without one (and for display targets, as before). */
                const int wantz = (dr->zeta_off && (want >= 0 || dr->no_color))
                                ? off_ds_find(dr->zeta_off) : -1;
                if (want != cur_rt || wantm[0] != cur_m[0] ||
                    wantm[1] != cur_m[1] || wantm[2] != cur_m[2] ||
                    wantz != cur_z || dr->no_color != cur_nc || force_rebind) {
                    D3D12_CPU_DESCRIPTOR_HANDLE rh[4];
                    UINT nrt = 1;
                    D3D12_RESOURCE_BARRIER rbt[6];   /* RT, up to 3 MRT, depth: at most 5 */
                    unsigned rbt_n = 0;
                    rh[0] = rtv_handle;
                    D3D12_VIEWPORT vp = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
                    if (want >= 0) {
                        rbt_n += off_rt_collect(want, D3D12_RESOURCE_STATE_RENDER_TARGET, &rbt[rbt_n]);
                        rh[0] = off_rt_rtv(want);
                        vp.Width  = (float)s_d3d.off_rt[want].w;
                        vp.Height = (float)s_d3d.off_rt[want].h;
                    }
                    for (int _m = 0; _m < 3 && wantm[_m] >= 0; _m++) {
                        rbt_n += off_rt_collect(wantm[_m], D3D12_RESOURCE_STATE_RENDER_TARGET, &rbt[rbt_n]);
                        rh[nrt++] = off_rt_rtv(wantm[_m]);
                    }
                    cur_dsv = dsv_handle;
                    if (wantz >= 0) {
                        rbt_n += off_ds_collect(wantz, D3D12_RESOURCE_STATE_DEPTH_WRITE, &rbt[rbt_n]);
                        cur_dsv = off_ds_dsv(wantz);
                        if (dr->no_color) {
                            vp.Width  = (float)s_d3d.off_ds[wantz].w;
                            vp.Height = (float)s_d3d.off_ds[wantz].h;
                        }
                    }
                    rsx_barrier_flush(s_d3d.cmd_list, rbt, rbt_n);   /* before the bind */
                    D3D12_RECT sc = {0, 0, (LONG)vp.Width, (LONG)vp.Height};
                    vp_last_w = vp.Width; vp_last_h = vp.Height;
                    dl_reset();
                    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, dr->no_color ? 0 : nrt,
                                                               dr->no_color ? NULL : rh, FALSE, &cur_dsv);
                    s_dl_vp_ok = 0;
                    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
                    if (wantz >= 0) {
                        /* A depth surface keeps its contents across passes; the
                         * guest clears it when it wants it cleared. */
                        if (!s_d3d.off_ds[wantz].cleared) {
                            s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, cur_dsv,
                                D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
                            s_d3d.off_ds[wantz].cleared = 1; s_shc_implicit++;
                            s_d3d.off_ds[wantz].gen++;
                        }
                    } else if (!force_rebind) {
                        s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, dsv_handle,
                            D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL);
                    }
                    cur_z = wantz; cur_nc = dr->no_color; force_rebind = 0;
                    if (cur_z >= 0 && dr->zeta_off == s_shd_zeta) {
                        if (dr->no_color) s_shd_depth_binds++;
                        else              s_shd_col_binds++;
                    }
                    /* RT_CLEARDBG=2: magenta-clear the surface the DRAWS bind,
                     * at the moment they bind it. The guest's own clears may go
                     * to a different surface entirely (they do here: clears to
                     * 0xAB0000, draws to 0x1BE0000), so clearing on the clear
                     * path tests the wrong target. Anything not magenta
                     * afterwards was rasterised. */
                    { static int cd2 = -1;
                      if (cd2 < 0) { const char* e = getenv("RT_CLEARDBG"); cd2 = e ? atoi(e) : 0; }
                      if (cd2 >= 2 && want >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), mag, 0, NULL);
                      } }
                    /* VP_TESTTRI=1: our own triangle, through the game's exact
                     * pipeline -- same vpso, same root signature, same vertex
                     * buffer, same RTV just bound. Written at vertex 1000 so it
                     * cannot collide with the guest's data. Pair with
                     * VP_BYPASS=1 so the shader is a trivial passthrough.
                     *
                     * If this renders, the GPU does read vp_vb and the fault is
                     * in the guest draws' own state. If it does not, nothing
                     * this backend draws reaches a render target at all. */
                    { static int tt = -1;
                      if (tt < 0) { const char* e = getenv("VP_TESTTRI"); tt = e ? atoi(e) : 0; }
                      if (tt && want >= 0 && s_d3d.vp_vb_mapped) {
                          float* vtx = (float*)((char*)s_d3d.vp_vb_mapped
                              + (u64)BK->vp_parity * VP_BANK_BYTES
                              + (u64)1000 * 256u);
                          static const float tri[3][4] = {
                              {-2.0f, -2.0f, 0.0f, 1.0f},
                              { 2.0f, -2.0f, 0.0f, 1.0f},
                              { 0.0f,  2.0f, 0.0f, 1.0f} };
                          for (int _v = 0; _v < 3; _v++) {
                              float* dstv = vtx + (size_t)_v * (256u / 4u);
                              dstv[0] = tri[_v][0]; dstv[1] = tri[_v][1];
                              dstv[2] = tri[_v][2]; dstv[3] = tri[_v][3];
                          }
                          s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list, 3, 1, 1000, 0);
                          { static int _n = 0;
                            if (PS3_LOG_FIRST(_n, 3)) fprintf(stderr, "[TESTTRI] issued on rt=%d off=0x%08X%c",
                                                  want, s_d3d.off_rt[want].off, 10); }
                      } }
                    cur_rt = want;
                    for (int _m = 0; _m < 3; _m++) cur_m[_m] = wantm[_m];
                }
                if (dr->is_clear) {
                    D3D12_CPU_DESCRIPTOR_HANDLE rh =
                        (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                    /* RT_CLEARDBG=1: clear offscreen targets to magenta rather
                     * than the guest colour. "0.000% nonzero" cannot tell an
                     * untouched surface from one written black, and that
                     * ambiguity invalidates every read of an offscreen target.
                     * If the surface comes back magenta the clears land and the
                     * draws are writing black; if it stays black, nothing
                     * reaches it at all. */
                    /* Depth/stencil part: one depth buffer serves every
                     * target, and it is reset whenever the pass switches
                     * targets; a clear inside a pass has to land here. */
                    if (dr->clear_mask & 0x3u) {
                        D3D12_CLEAR_FLAGS zf = (D3D12_CLEAR_FLAGS)
                            (((dr->clear_mask & 0x1u) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                             ((dr->clear_mask & 0x2u) ? D3D12_CLEAR_FLAG_STENCIL : 0));
                        s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, cur_dsv,
                            zf, dr->clear_z, dr->clear_s, 0, NULL);
                        if (cur_z >= 0) { s_d3d.off_ds[cur_z].cleared = 1; s_d3d.off_ds[cur_z].gen++; }
                    }
                    if (!(dr->clear_mask & 0xF0u) || dr->no_color)
                        continue;
                    { static int cd = -1;
                      if (cd < 0) { const char* e = getenv("RT_CLEARDBG"); cd = e ? atoi(e) : 0; }
                      if (cd && cur_rt >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, mag, 0, NULL);
                      } else
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, dr->cc, 0, NULL); }
                    for (int _m = 0; _m < 3; _m++)
                        if (cur_m[_m] >= 0) {
                            D3D12_CPU_DESCRIPTOR_HANDLE rhm = off_rt_rtv(cur_m[_m]);
                            s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rhm, dr->cc, 0, NULL);
                        }
                    continue;
                }
                /* Per-draw pipeline: prefer the guest's own compiled FP; fall
                 * back to the hardcoded atlas/colour PS pair. */
                ID3D12PipelineState* dpso = NULL;
                if (dr->fp_addr) {
                    if (s_draw_pso_ok[d] &&
                        s_draw_pso_mut[d] == __atomic_load_n(&s_vpfp_mut, __ATOMIC_RELAXED))
                        dpso = s_draw_pso[d];   /* the prepass result: no membership change since it was taken */
                    else
                        dpso = vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                             dr_num_rts(dr),
                                             dr->rt_off ? rsx_surface_dxgi(dr->rt_fmt)
                                                        : DXGI_FORMAT_R8G8B8A8_UNORM,
                                             dr->fp_ctrl, dr->cmask, dr->cull,
                                             dr_cube_mask(dr), dr->zs_key,
                                             fp_force_want(dr), dr);
                }
                if (dr->fp_addr && !dpso) continue;
                ID3D12PipelineState* use_pso = dpso;
                if (!use_pso) {   /* no guest FP: the fallback of this draw's layout (Round 30) */
                    if (dr->vtx_bkt == 2u) use_pso = vpso;
                    else {
                        const int ci = (vpso == s_d3d.pipeline_state_vp_color) ? 1 : 0;
                        use_pso = s_d3d.vp_fb_var[ci][dr->vtx_bkt];
                        if (!use_pso) continue;   /* no matching layout: skip the draw, never read compact data as 256 B */
                    }
                }
                dl_set_pso(use_pso);
                dl_set_stencil(dr->stencil_ref & 0xFFu);
                if (cur_z >= 0 && (dr->zs_key & (2u | (1u << 5)))) s_d3d.off_ds[cur_z].gen++;
                /* Per-draw viewport: the guest rect when sane, else the
                 * full target. Scissor tracks the same rect. */
                {
                    /* The target this draw renders into. gtw/gth: its GUEST extent, which the
                     * guest rect is written against. tw/th: its HOST extent (equal unless the
                     * target is scaled, DES_RES_SCALE). The depth surface wins when it is bound. */
                    const int on_ds = (cur_nc && cur_z >= 0);
                    const int on_rt = !on_ds && cur_rt >= 0;
                    const int scaled = (on_rt && s_d3d.off_rt[cur_rt].scaled) ||
                                       (on_ds && s_d3d.off_ds[cur_z].scaled);
                    float gtw = (float)s_d3d.width, gth = (float)s_d3d.height;
                    float tw = gtw, th = gth;
                    if (on_rt) {
                        gtw = (float)s_d3d.off_rt[cur_rt].guest_w; gth = (float)s_d3d.off_rt[cur_rt].guest_h;
                        tw  = (float)s_d3d.off_rt[cur_rt].w;       th  = (float)s_d3d.off_rt[cur_rt].h;
                    }
                    if (on_ds) {
                        gtw = (float)s_d3d.off_ds[cur_z].guest_w; gth = (float)s_d3d.off_ds[cur_z].guest_h;
                        tw  = (float)s_d3d.off_ds[cur_z].w;       th  = (float)s_d3d.off_ds[cur_z].h;
                    }
                    D3D12_VIEWPORT dvp = {0, 0, tw, th, 0.0f, 1.0f};
                    if (dr->vp_w >= 2 && dr->vp_h >= 2 &&
                        (float)(dr->vp_x + dr->vp_w) <= gtw + 0.5f &&
                        (float)(dr->vp_y + dr->vp_h) <= gth + 0.5f) {
                        dvp.TopLeftX = (float)dr->vp_x;
                        dvp.TopLeftY = (float)dr->vp_y;
                        dvp.Width    = (float)dr->vp_w;
                        dvp.Height   = (float)dr->vp_h;
                        /* Scaled offscreen target: the guest rect in host pixels, proportional to
                         * host/guest and clamped to the host target. The scissor below is this same
                         * rect, so it scales with it. Unscaled targets are untouched (host == guest). */
                        if (scaled) {
                            rsx_res_scale_rect(dvp.TopLeftX, dvp.TopLeftY, dvp.Width, dvp.Height,
                                               gtw, gth, tw, th,
                                               &dvp.TopLeftX, &dvp.TopLeftY, &dvp.Width, &dvp.Height);
                        }
                        /* Fullscreen (display target only): the guest draws its
                         * display surface at its own surface clip (Demon's
                         * Souls: 1280x720), so the frame lands in the
                         * swapchain's top-left corner at two-thirds size.
                         * Scale the guest rect by swapchain/surface so the
                         * image fills the screen (both are 16:9 on Xbox -- no
                         * distortion); a sub-viewport pass (this title's
                         * reflections) scales proportionally and keeps its
                         * place. Offscreen targets keep guest pixels: their
                         * surfaces ARE the guest's size. */
                        /* Display only: !cur_nc. A depth-only pass (u7's shadow
                         * map, cur_nc=1) has cur_rt<0 too, but its target is the
                         * zeta surface at its own size, and its guest viewport is
                         * already in that surface's pixels. Scaling it by the
                         * display clip sent the 1024x1024 quadrants to x~1638 /
                         * y~0..2912 -- off the 2048 map, so casters never landed. */
                        if (cur_rt < 0 && !cur_nc) {
                            const rsx_state* gst = CUR_RST;
                            float gw = (gst && gst->surface_clip_w)
                                    ? (float)gst->surface_clip_w : tw;
                            float gh = (gst && gst->surface_clip_h)
                                    ? (float)gst->surface_clip_h : th;
                            if (gw > 0.0f && gh > 0.0f && (gw < tw || gh < th)) {
                                const float sx = tw / gw, sy = th / gh;
                                dvp.TopLeftX *= sx;
                                dvp.TopLeftY *= sy;
                                dvp.Width    *= sx;
                                dvp.Height   *= sy;
                            }
                        }
                    }
                    D3D12_RECT dsc = {(LONG)dvp.TopLeftX, (LONG)dvp.TopLeftY,
                                      (LONG)(dvp.TopLeftX + dvp.Width),
                                      (LONG)(dvp.TopLeftY + dvp.Height)};
                    dvp_x = dvp.TopLeftX; dvp_y = dvp.TopLeftY;
                    dvp_w = dvp.Width;    dvp_h = dvp.Height;
                    /* [SHADPASS] once per process: the first depth-only pass
                     * (rt=0 / cmask=0 into a zeta surface). Proves the shadow map
                     * is populated: the depth-only draw count this frame, the
                     * surface and its size, the viewport the draw really got,
                     * and the polygon offset it rasterised with (units = the
                     * integer DepthBias, slope = SlopeScaledDepthBias). */
                    if (cur_nc && cur_z >= 0) {
                        static int _shp_done = 0;
                        if (s_shd_zeta == 0xFFFFFFFFu) s_shd_zeta = dr->zeta_off;
                        if (!_shp_done) {
                            _shp_done = 1;
                            u32 _nd = 0;
                            for (u32 _k = 0; _k < BK->draw_count && _k < MAX_DRAWS; _k++)
                                if (BK->draws[_k].is_vp && BK->draws[_k].no_color) _nd++;
                            float _sf = 0.0f, _sb = 0.0f;
                            { u32 _fw = dr->po_factor, _bw = dr->po_bias;
                              memcpy(&_sf, &_fw, sizeof _sf); memcpy(&_sb, &_bw, sizeof _sb); }
                            fprintf(stderr, "[SHADPASS] zeta=0x%X draws=%u w=%u h=%u vp=%.0f,%.0f,%.0f,%.0f bias=%d slope=%g\n",
                                    dr->zeta_off, (unsigned)_nd,
                                    (unsigned)s_d3d.off_ds[cur_z].w, (unsigned)s_d3d.off_ds[cur_z].h,
                                    dvp_x, dvp_y, dvp_w, dvp_h,
                                    (int)_sb, (double)_sf);
                        }
                    }
                    dl_set_viewport(&dvp, &dsc);
                }
                /* Per-draw textures: bind this draw's t0-t3 SRV window.
                 * Any sampled offscreen RT transitions to PSR first (never
                 * one of the currently-bound colour targets). */
                for (int _u = 0; dr->tex_rt_mask && _u < 16; _u++) {   /* Task 3.3 */
                    if (!(dr->tex_rt_mask & (1u << _u))) continue;
                    int rt = dr->tex_rt[_u];
                    if (rt >= 0 && rt != cur_rt &&
                        rt != cur_m[0] && rt != cur_m[1] && rt != cur_m[2])
                        off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
                D3D12_GPU_DESCRIPTOR_HANDLE gh = gh_base;
                gh.ptr += (u64)srv_win_base(s_srv_win_of[d]) * s_d3d.srv_inc;
                if (s_srv_win_of[d] != s_srv_bound_win) {   /* identical table: already bound */
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
                    s_srv_bound_win = s_srv_win_of[d];
                }
                if (s_d3d.samp_heap) {
                    /* Round 29B: the draw's 16 units are one table at root 3. Unset units take the default
                     * sampler id (rsx_samp_default_sid), so the slot is the default table when no unit is set. */
                    uint16_t sid_in[RSX_SAMP_TBL_UNITS];
                    for (int _u = 0; _u < 16; _u++)
                        sid_in[_u] = (dr->tex_set_mask & (1u << _u)) ? (uint16_t)vp_sampler(dr, _u)
                                                                     : rsx_samp_default_sid((unsigned)_u);
                    int need_w = 0;
                    const unsigned st = rsx_samp_tbl_pick(&s_samp_tbl, dr->tex_set_mask, sid_in,
                                                          (uint64_t)s_rt_seq, NBANK, &need_w);
                    if (need_w) {
                        samp_slot_write(st, s_samp_tbl.slot[st].sid);
                        s_dd.tbl_writes++;
                    }
                    if ((int)st != samp_tbl_bound) {
                        D3D12_GPU_DESCRIPTOR_HANDLE sh = samp_gh;
                        sh.ptr += (u64)st * RSX_SAMP_TBL_UNITS * s_d3d.samp_inc;
                        s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 3, sh);
                        samp_tbl_bound = (int)st;
                        s_dd.tbl_binds++;
                    } else {
                        s_dd.tbl_skips++;
                    }
                }
                /* Per-draw constants: this draw's vp_cb + FP texscale slots. */
                dl_set_cb(0, va_vp_cb + ((u64)BK->vp_parity * MAX_DRAWS + dr->cb_slot) * VP_CB_STRIDE);
                if (s_d3d.vp_fpcb)
                    dl_set_cb(2, va_vp_fpcb + ((u64)BK->vp_parity * MAX_DRAWS + dr->fpcb_slot) * VP_FPCB_STRIDE);
                /* DRAWARGS=<N>: the arguments actually handed to the GPU, plus
                 * the target they are aimed at. A zero vertex count, or a start
                 * vertex past the buffer, rasterises nothing while every other
                 * check upstream still says the draw is fine. */
                { static int dcap = -1, dn = 0;
                  if (dcap < 0) { const char* e = getenv("DRAWARGS"); dcap = e ? atoi(e) : 0; }
                  if (dcap && dn < dcap) { dn++;
                      D3D12_CPU_DESCRIPTOR_HANDLE _rh =
                          (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      fprintf(stderr, "[DRAWARGS] verts=%u start=%u rt=%d rec=0x%08X bound=0x%08X"
                              " tex0=0x%08X texrt=%d dvp=%.0f,%.0f %.0fx%.0f%c",
                              dr->vertex_count, dr->vb_byte_offset / 256, cur_rt,
                              dr->rt_off,
                              (cur_rt >= 0) ? s_d3d.off_rt[cur_rt].off : 0u,
                              dr->tex[0].raw, dr->tex_rt[0],
                              (double)dvp_x, (double)dvp_y,
                              (double)dvp_w, (double)dvp_h, 10); } }
                /* RT_REBIND=1: re-issue OMSetRenderTargets immediately before
                 * every draw instead of only when the target changes. A clear
                 * proves the RTV descriptor is good but not that the binding is
                 * still live at draw time -- ClearRenderTargetView writes
                 * through the descriptor and never consults the OM. If anything
                 * between the retarget and here drops the binding, this restores
                 * it. */
                { static int rb = -1;
                  if (rb < 0) { const char* e = getenv("RT_REBIND"); rb = e ? atoi(e) : 0; }
                  if (rb) {
                      D3D12_CPU_DESCRIPTOR_HANDLE brh[4];
                      UINT bn = 1;
                      brh[0] = (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      for (int _m = 0; _m < 3; _m++)
                          if (cur_m[_m] >= 0) brh[bn++] = off_rt_rtv(cur_m[_m]);
                      dl_reset();
                      s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                          s_d3d.cmd_list, bn, brh, FALSE, &cur_dsv);
                  } }
                /* Bind on switch only: arena draws use the arena VB/IB views. */
                {   /* Round 30: a compact draw rebinds the parity VB at its bucket's stride. */
                    const unsigned want_arena = dr->from_vc_arena ? 1u : 0u;
                    const unsigned want_stride = want_arena ? RSX_VTX_BASE_STRIDE : rsx_vtx_stride(dr->vtx_bkt);
                    if (want_arena != (unsigned)cur_vb_arena || (!want_arena && want_stride != cur_vb_stride)) {
                        if (!want_arena || vc_vb_arena) {
                            cur_vb_arena = (int)want_arena;
                            cur_vb_stride = want_stride;
                            if (!want_arena) vbv.StrideInBytes = want_stride;
                            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1,
                                cur_vb_arena ? &vbv_arena : &vbv);
                        }
                    }
                }
                zp_draw_begin(d, dr->occ_tag);
                if (dr->indexed) {
                    const int want_ib = dr->from_vc_arena ? 2 : 1;
                    if (ib_bound != want_ib) {
                        D3D12_INDEX_BUFFER_VIEW ibv;
                        if (want_ib == 2) ibv = ibv_arena;
                        else {
                            ibv.BufferLocation = va_vp_ib + (u64)BK->vp_parity * VP_MAX_INDICES * 4;
                            ibv.SizeInBytes = VP_MAX_INDICES * 4;
                            ibv.Format = DXGI_FORMAT_R32_UINT;
                        }
                        s_d3d.cmd_list->lpVtbl->IASetIndexBuffer(s_d3d.cmd_list, &ibv);
                        ib_bound = want_ib;
                    }
                    s_d3d.cmd_list->lpVtbl->DrawIndexedInstanced(s_d3d.cmd_list,
                        dr->index_count, 1, dr->ib_first,
                        (INT)rsx_vtx_base_vertex(dr->vb_byte_offset, rsx_vtx_stride(dr->vtx_bkt)), 0);
                } else
                s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list,
                    dr->vertex_count, 1, (INT)rsx_vtx_base_vertex(dr->vb_byte_offset, rsx_vtx_stride(dr->vtx_bkt)), 0);
                zp_draw_end(d, dr->occ_tag);
                /* VP_SUBMIT=<N>: prove the VP pass actually reaches the GPU.
                 * "records exist" and "draws were submitted" are different
                 * claims, and every blank-output investigation conflates them. */
                { static int cap = -1, n = 0;
                  if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
                  if (cap && n < cap) { n++;
                    fprintf(stderr, "[VPSUBMIT] draw[%u] verts=%u pso=%s vp=%ux%u tex0=0x%X(set=%d) tex1=0x%X slot=%d fp=0x%X%c",
                            d, dr->vertex_count, dpso ? "guest-fp" : "fallback",
                            dr->vp_w, dr->vp_h, dr->tex[0].raw, dr->tex[0].set,
                            dr->tex[1].raw, dr->tex_slot, dr->fp_addr, 10);
                    fprintf(stderr, "            vs_idx=%d cb_slot=%u vbofs=%u cull=%u blend=%d%c",
                            dr->vs_idx, dr->cb_slot, dr->vb_byte_offset / 256,
                            dr->cull, dr->blend, 10); } }
            }
            if (perf_on()) s_perf_gpu += perf_now() - _rec0;   /* reuse: record time */
            /* Leave the backbuffer bound for the dump/present epilogue. */
            if (cur_rt >= 0) {
                dl_reset();
                s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);
                D3D12_VIEWPORT vp = {0, 0, (float)s_d3d.width, (float)s_d3d.height, 0.0f, 1.0f};
                D3D12_RECT sc = {0, 0, (LONG)s_d3d.width, (LONG)s_d3d.height};
                s_dl_vp_ok = 0;
                s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
            }
        }
    }

    if (perf_on()) { double _drf = perf_now() - _rf0; s_perf_rf += _drf; g_gp_rf += _drf; cellGcm_gpx_nested_add(_drf); }
    s_gp_in_rf = 0;
    /* MEMPEEK=<hex addr>:<n>: n big-endian floats at a guest address each frame,
     * with a min/max so a buffer of constants is distinguishable from real data. */
    { const char* mp = env_str("MEMPEEK", &s_env_mempeek);
      if (mp) { extern uint8_t* vm_base; static int _n = 0;
        u32 addr = 0; int cnt = 8; sscanf(mp, "%x:%d", &addr, &cnt);
        if (vm_base && addr && PS3_LOG_FIRST(_n, 6)) {
            float lo = 1e30f, hi = -1e30f; u32 nz = 0;
            for (int i = 0; i < cnt; i++) {
                const u8* q = vm_base + addr + i * 4;
                u32 bits = ((u32)q[0]<<24)|((u32)q[1]<<16)|((u32)q[2]<<8)|q[3];
                float f; memcpy(&f, &bits, 4);
                if (f == f && f < 1e30f && f > -1e30f) { if (f < lo) lo = f; if (f > hi) hi = f; }
                if (bits) nz++;
            }
            fprintf(stderr, "[MEMPEEK] 0x%08X n=%d nonzero=%u range[%g..%g]%c",
                    addr, cnt, nz, lo, hi, 10);
        } } }
    /* VRAMSCAN=1: which 64 KB blocks of guest memory change between frames.
     * "nothing writes the buffer we read" is only half an answer -- this says
     * where the producer IS writing, so the two can be matched up. */
    { static int vs = -1; if (vs < 0) vs = getenv("VRAMSCAN") ? 1 : 0;
      if (vs) { extern uint8_t* vm_base;
        static u32 prev[512]; static int have = 0; static int reported = 0;
        u32 base = 0xC6000000u; u32 nblk = 512;          /* 32 MB window */
        const char* bs = getenv("VRAMSCAN_BASE");
        if (bs) base = (u32)strtoul(bs, NULL, 0);
        if (vm_base && reported < 6) {
            u32 changed = 0; char list[512]; int ln = 0;
            for (u32 b = 0; b < nblk; b++) {
                const u8* p = vm_base + base + b * 0x10000u;
                u32 h = 2166136261u;
                for (u32 i = 0; i < 0x10000u; i += 61) h = (h ^ p[i]) * 16777619u;
                if (have && h != prev[b]) { changed++;
                    if (ln < 400) ln += snprintf(list + ln, sizeof(list) - ln,
                                                 " +0x%X", b * 0x10000u); }
                prev[b] = h;
            }
            if (have && changed) { reported++;
                fprintf(stderr, "[VRAMSCAN] base=0x%08X %u/512 blocks changed:%s%c",
                        base, changed, list, 10); }
            have = 1;
        } } }
    /* FRAME_BUDGET=1: geometry a frame asked for vs what the batch can hold.
     * Reported from render_frame so it works under RSX_ACCUM_FRAME too -- it
     * used to live in the clear-boundary present path, which accum bypasses, so
     * it silently produced nothing in exactly the configuration being used. */
    { static int fb = -1;
      if (fb < 0) { const char* e = getenv("FRAME_BUDGET"); fb = e ? atoi(e) : 0; }
      if (fb && s_req_draws) { static int n = 0; if (PS3_LOG_FIRST(n, 40))
        fprintf(stderr, "[BUDGET] frame: requested %llu verts / %llu draws, "
                        "buffer holds %u verts, %llu draws truncated%c",
                (unsigned long long)s_req_verts, (unsigned long long)s_req_draws,
                VP_BANK_VERTS, (unsigned long long)s_drop_draws, 10); }
      s_req_verts = 0; s_req_draws = 0; s_drop_draws = 0; }
    if (perf_on()) {
        static double s_t_prev = 0.0; static int s_n = 0;
        double now = perf_now();
        if (s_t_prev > 0.0) s_perf_frame += now - s_t_prev;
        s_t_prev = now;
        /* [GUEST-PROF] once per 5 s of wall clock. Per frame: vertex expansion
         * (record time, upload_*_vp*), render_frame (execute), and the rest of
         * the frame = guest CPU outside those two: RSX FIFO decode + PPU/SPU
         * waits (not split further -- the remainder is the honest number). */
        g_gp_frames++;
        if (g_gp_t0 == 0.0) g_gp_t0 = now;
        if (now - g_gp_t0 >= 5.0) {
            const double win = now - g_gp_t0, nfr = g_gp_frames ? (double)g_gp_frames : 1.0;
            const double rest = win - g_gp_vtx - g_gp_rf;
            double _gn = 0.0, _gf = 0.0, _gw = 0.0; cellGcm_gpx_read(&_gn, &_gf, &_gw); (void)_gn;
            const double fifo_w = _gf - s_gpx_l_fifo, flipw_w = _gw - s_gpx_l_flipw;
            s_gpx_l_fifo = _gf; s_gpx_l_flipw = _gw;
            double _ls = 0.0, _lp = 0.0; cellGcm_gpx_loop_read(&_ls, &_lp);
            const double lsleep_w = _ls - s_gpx_l_lsleep, lpump_w = _lp - s_gpx_l_lpump;
            s_gpx_l_lsleep = _ls; s_gpx_l_lpump = _lp;
            double ppu_w = rest - fifo_w - flipw_w - g_gp_fence - lsleep_w - lpump_w;
            /* Round 76: rest, fifo_w and ppu_w all need the per-draw timers (vertex expand is in them when it is not
             * timed). They print n/a when DES_PERF_DETAIL is off, so no bucket reads as a measured 0.00. */
            const int gdt = perf_detail_on();
            if (gdt && ppu_w < 0.0) { fprintf(stderr, "[GUEST-PROF] split residual %.2f ms (overlap, not clamped away)%c", 1000.0 * ppu_w / nfr, 10); }
            {   char bv[40], bvp[40], brest[40], brestp[40];
                fprintf(stderr, "[GUEST-PROF] %.1f fps | per frame: vertex-expand %s (%s) | "
                                "render_frame %.2f ms (%.0f%%) | fifo+ppu/spu-wait %s (%s)%c",
                        g_gp_frames / win,
                        pd_val(bv, sizeof bv, 1000.0 * g_gp_vtx / nfr, gdt, 2, " ms"),
                        pd_val(bvp, sizeof bvp, 100.0 * g_gp_vtx / win, gdt, 0, "%"),
                        1000.0 * g_gp_rf / nfr, 100.0 * g_gp_rf / win,
                        pd_val(brest, sizeof brest, 1000.0 * rest / nfr, gdt, 2, " ms"),
                        pd_val(brestp, sizeof brestp, 100.0 * rest / win, gdt, 0, "%"), 10); }
            {   char bf[40], bp[40];
                fprintf(stderr, "[GUEST-PROF] split per frame: rsx-fifo-work %s | vblank/flip-wait %.2f ms | gpu-fence-wait %.2f ms | ppu/spu %s%c",
                        pd_val(bf, sizeof bf, 1000.0 * fifo_w / nfr, gdt, 2, " ms"),
                        1000.0 * flipw_w / nfr, 1000.0 * g_gp_fence / nfr,
                        pd_val(bp, sizeof bp, 1000.0 * ppu_w / nfr, gdt, 2, " ms"), 10); }
            { uint64_t rt_sw = 0, rt_busy = 0, rt_jobs = 0;
              rp_take_stats(&s_rp, &rt_sw, &rt_busy, &rt_jobs);
              const u64 gpw_ns = (u64)InterlockedExchange64(&s_gpu_par_wait_ns, 0);
              const u64 gpw_n  = (u64)InterlockedExchange64(&s_gpu_par_waits, 0);
              const u64 leg_n  = (u64)InterlockedExchange64(&s_gpu_legacy_waits, 0);
              fprintf(stderr, "[RTHREAD] on=%d submit_wait=%.2f/frame ren_busy=%.2f/frame gpu_par_wait=%.2f/frame (%llu blocked, legacy_vb %llu)%c",
                      s_rp.threaded, (double)rt_sw / 1e6 / nfr, (double)rt_busy / 1e6 / nfr,
                      (double)gpw_ns / 1e6 / nfr, (unsigned long long)gpw_n, (unsigned long long)leg_n, 10); }
            /* [FIFO-SPLIT] ms per frame. fifo_walk is the whole rsx-fifo-work
             * (it contains vp_cb); execute is render_frame minus the prepass,
             * so it includes flip/present work too. */
            {   /* Round 76: n/a for the buckets the per-draw policy does not time (see the GUEST-PROF note). */
                const int fdt = perf_detail_on();
                char bfw[40], bvp[40], bfp[40], bsrv[40], bpso[40];
                fprintf(stderr, "[FIFO-SPLIT] per frame: fifo_walk %s | vp_cb %s (fp_cb %s, fp walks %.0f hits %.0f) | "
                                "render_frame %.2f = prepass %.2f (srv %s, pso %s; consecutive-draw reuse %.0f/frame) + execute %.2f%c",
                        pd_val(bfw, sizeof bfw, 1000.0 * fifo_w / nfr, fdt, 2, ""),
                        pd_val(bvp, sizeof bvp, 1000.0 * s_fs_vpcb / nfr, fdt, 2, ""),
                        pd_val(bfp, sizeof bfp, 1000.0 * s_fs_fpcb / nfr, fdt, 2, ""),
                        (double)s_fpk_walks / nfr, (double)s_fpk_hits / nfr,
                        1000.0 * s_perf_rf / nfr, 1000.0 * s_perf_pre / nfr,
                        pd_val(bsrv, sizeof bsrv, 1000.0 * s_perf_srv / nfr, fdt, 2, ""),
                        pd_val(bpso, sizeof bpso, 1000.0 * s_perf_pso / nfr, 1, 2, ""),
                        (double)s_srv_reuse / nfr,
                        1000.0 * (s_perf_rf - s_perf_pre) / nfr, 10); }
            {   /* Round 35: [FIFO-TIME] where the rsx-fifo-work of [FIFO-SPLIT] goes, ms/frame. Disjoint:
                 * vp_run (rsx_process_vp_run calls), draw_rec (draw calls minus vertex-expand and tex_bind),
                 * tex_bind (per-draw texture capture), other_walk (the rest of fifo_walk). */
                const uint64_t _ftn = vt_tsc();
                const uint64_t _vp = cellGcm_fifo_vp_tsc_take();   /* always taken: keeps the window aligned */
                if (s_ft_tsc0 && _ftn > s_ft_tsc0 && now > s_ft_q0 && perf_detail_on()) {
                    const double rate = (now - s_ft_q0) / (double)(_ftn - s_ft_tsc0);   /* s per tick */
                    const double vp_s  = (double)_vp * rate;
                    const double tex_s = (double)s_ft_tex_tsc * rate - s_ft_tex_nest;
                    const double draw_s = (double)s_ft_draw_tsc * rate - (double)s_ft_tex_tsc * rate
                                        - (s_ft_draw_nest - s_ft_tex_nest);
                    const double other_s = fifo_w - vp_s - draw_s - tex_s;
                    fprintf(stderr, "[FIFO-TIME] per frame: vp_run %.2f | draw_rec %.2f | tex_bind %.2f | other_walk %.2f ms%c",
                            1000.0 * vp_s / nfr, 1000.0 * draw_s / nfr, 1000.0 * tex_s / nfr, 1000.0 * other_s / nfr, 10);
                }
                s_ft_draw_tsc = s_ft_tex_tsc = 0; s_ft_draw_nest = s_ft_tex_nest = 0.0;
                s_ft_tsc0 = _ftn; s_ft_q0 = now;
            }
            fprintf(stderr, "[GUEST-PROF] loop split per frame: main-loop-sleep %.2f ms | window-pump %.2f ms%c",
                    1000.0 * lsleep_w / nfr, 1000.0 * lpump_w / nfr, 10);
            fprintf(stderr, "[VTXDEC] vertex fills %.0f/frame, attribute fetches %.0f/frame | cache lookups %.0f/frame hits %.0f (%.1f%%) | avg_active %.2f%c",
                    (double)s_vtx_fills / nfr, (double)s_vtx_fetch / nfr,
                    (double)s_vc_look / nfr, (double)s_vc_hit / nfr,
                    s_vc_look ? 100.0 * (double)s_vc_hit / (double)s_vc_look : 0.0,
                    s_vtx_fills ? (double)s_vtx_fetch / (double)s_vtx_fills : 0.0, 10);
            {   /* Round 31: [VTX-SPLIT] parts of [GUEST-PROF] vertex-expand (g_gp_vtx), ms/frame.
                 * Disjoint: vtx_decode (all paths), vc_hash (every hash timed here), vc_check (lookup minus
                 * its hashing), quad (quad producers minus those three), other (the residual to g_gp_vtx). */
                const u64 _tn = vt_tsc();
                if (s_vt_win_tsc0 && _tn > s_vt_win_tsc0 && now > s_vt_win_q0)
                    s_vt_ms_per_tick = (now - s_vt_win_q0) / (double)(_tn - s_vt_win_tsc0);
                const double total = 1000.0 * g_gp_vtx / nfr;
                const double dec   = vt_ms(s_vt_dec_tsc) / nfr;
                const double hash  = vt_ms(s_vt_hash_tsc) / nfr;
                const double chk   = vt_ms(s_vt_check_tsc) / nfr;
                const double quad  = vt_ms(s_vt_quad_tsc) / nfr;
                double other = total - dec - hash - chk - quad;
                if (other < 0.0) other = 0.0;
                if (perf_detail_on()) fprintf(stderr, "[VTX-SPLIT] vertex expand %.2f ms/frame (= GUEST-PROF): vc_hash %.2f | vc_check %.2f | vtx_decode %.2f | quad %.2f | other %.2f%c",
                        total, hash, chk, dec, quad, other, 10);
                s_vt_dec_tsc = s_vt_hash_tsc = s_vt_check_tsc = s_vt_quad_tsc = 0;
                s_vt_win_tsc0 = _tn; s_vt_win_q0 = now;
            }
            if (vdup_enabled()) fprintf(stderr, "[VTXDUP] conversions %.0f/frame, repeats of an earlier (attr-state,vertex) in the same frame %.0f/frame (%.1f%%), probe-full %llu%c",
                    (double)s_vdup_look / nfr, (double)s_vdup_rep / nfr,
                    s_vdup_look ? 100.0 * (double)s_vdup_rep / (double)s_vdup_look : 0.0,
                    (unsigned long long)s_vdup_full, 10);
            s_vdup_look = s_vdup_rep = s_vdup_full = 0;
            if (s_draw_peak_win > 4096 || s_maxdr_drops)
                fprintf(stderr, "[DRAWPEAK] peak draw records %u/%u in window, dropped at cap %llu%c",
                        (unsigned)s_draw_peak_win, (unsigned)MAX_DRAWS,
                        (unsigned long long)s_maxdr_drops, 10);
            s_draw_peak_win = 0; s_maxdr_drops = 0;
            fprintf(stderr, "[HUDDIAG] quad_draws=%u quad_dropped=%u vp_vb_peak_pct=%.1f vp_ib_peak_pct=%.1f "
                            "tex_full=%u vs_evict=%u ib_full=%u samp_full=%u%c",
                    (unsigned)s_hud_quad_draws, (unsigned)s_hud_quad_dropped,
                    100.0 * (double)s_hud_vb_peak / (double)VP_BANK_VERTS,
                    100.0 * (double)s_hud_ib_peak / (double)VP_MAX_INDICES,
                    (unsigned)s_hud_tex_full, (unsigned)s_hud_vs_evict,
                    (unsigned)s_hud_ib_full, (unsigned)s_hud_samp_full, 10);
            s_hud_quad_draws = s_hud_quad_dropped = 0; s_hud_vb_peak = s_hud_ib_peak = 0;
            s_hud_tex_full = s_hud_vs_evict = s_hud_ib_full = s_hud_samp_full = 0;
            vcache_window_line(nfr);
            fprintf(stderr, "[SCACHE] hits=%ld misses=%ld cache=%s%c", (long)s_sc_hits, (long)s_sc_misses,
                    getenv("DES_SHADER_CACHE_DIR") ? "on" : "off", 10);
            if (apso_enabled())
                fprintf(stderr, "[APSO] submitted=%ld done=%ld compile_fail=%ld%c", (long)s_apso_submitted,
                        (long)s_apso_done, (long)s_apso_compile_fail, 10);
            fprintf(stderr, "[GUEST-PROF] srv descriptors per frame: written %.0f, skipped %.0f (identical)%c",
                    (double)s_srv_writes / nfr, (double)s_srv_skips / nfr, 10);
            fprintf(stderr, "[GUEST-PROF] srv dedup per frame: shared %.0f of %.0f draws, private blanks %.0f, spare overflow %u%c",
                    (double)s_srv_dedup_hits / nfr, (double)s_srv_dedup_draws / nfr,
                    (double)s_srv_private / nfr, (unsigned)s_srv_spare_over, 10);
            fprintf(stderr, "[GUEST-PROF] VP_INMASK calls %u hit %u analyze %u inexact %u | flip holds %u per %.1f frames%c",
                    s_vim_calls, s_vim_hit, s_vim_analyze, s_vim_inexact, s_flip_holds, nfr, 10);
            fprintf(stderr, "[FLIP-DIAG] pres_calls %u nodisp %u submits %u | rej dup %u inflight %u empty %u tail %u (per flip_batch_ready call)%c",
                    s_fd_pres_calls, s_fd_pres_nodisp, s_fd_submits,
                    s_fd_rej_dup, s_fd_rej_inflight, s_fd_rej_empty, s_fd_rej_tail, 10);
            s_fd_pres_calls = s_fd_pres_nodisp = s_fd_submits = 0;
            s_fd_rej_dup = s_fd_rej_inflight = s_fd_rej_empty = s_fd_rej_tail = 0;
            s_vim_calls = s_vim_hit = s_vim_analyze = s_vim_inexact = 0; s_flip_holds = 0;
            s_srv_writes = s_srv_skips = 0;
            s_srv_dedup_hits = s_srv_dedup_draws = s_srv_private = 0;
            fprintf(stderr, "[CBDEDUP] vp_skip %.0f/frame fp_skip %.0f/frame on=%d%c",
                    (double)s_cbd_vp_skip / nfr, (double)s_cbd_fp_skip / nfr, cbd_enabled(), 10);
            s_cbd_vp_skip = s_cbd_fp_skip = 0;
            fprintf(stderr, "[VPCBGEN] skip %.0f/frame direct-write %.0f/frame on=%d%c",
                    (double)s_vpg_skips / nfr, (double)s_vpg_writes / nfr, vp_cb_gen_on(), 10);
            s_vpg_skips = s_vpg_writes = 0;
            s_vtx_fills = s_vtx_fetch = s_vc_look = s_vc_hit = 0;
            fprintf(stderr, "[SHADDIAG] shadow zeta=0x%X depth-only binds %u, colour binds onto it %u, texture samples of it %u%c",
                    s_shd_zeta, s_shd_depth_binds, s_shd_col_binds, s_shd_samples, 10);
            s_shd_depth_binds = s_shd_col_binds = s_shd_samples = 0;
            g_gp_vtx = g_gp_rf = g_gp_fence = 0.0; g_gp_frames = 0; g_gp_t0 = now;
        }
        if (++s_n % 20 == 0) {
            double fr = s_perf_frame > 0 ? s_perf_frame : 1;
            {   /* Round 76: vtx and srv need the per-draw timers (DES_PERF_DETAIL); they print n/a when off. */
                const int pdt = perf_detail_on();
                char bt[40], btp[40], bvx[40], bvxp[40], bsr[40], bsrp[40], bps[40], bpsp[40];
                fprintf(stderr, "[PERF] %.2f fps | tex %s (%s, %d calls) | vtx %s"
                                " (%s, %.0fk verts) | render_frame %.2fs (%.0f%%)"
                                " | prepass %.2fs (%.0f%%) [srv %s %s | pso %s %s %d calls %d MISS %dKB hashed] | guest %.2fs (%.0f%%) fp=%d%c",
                        20.0 / fr,
                        pd_val(bt, sizeof bt, s_perf_tex, 1, 2, "s"), pd_val(btp, sizeof btp, 100.0 * s_perf_tex / fr, 1, 0, "%"),
                        s_perf_ntex,
                        pd_val(bvx, sizeof bvx, s_perf_vtx, pdt, 2, "s"), pd_val(bvxp, sizeof bvxp, 100.0 * s_perf_vtx / fr, pdt, 0, "%"),
                        (double)s_perf_nverts / 1000.0,
                        s_perf_rf, 100.0 * s_perf_rf / fr,
                        s_perf_pre, 100.0 * s_perf_pre / fr,
                        pd_val(bsr, sizeof bsr, s_perf_srv, pdt, 2, "s"), pd_val(bsrp, sizeof bsrp, 100.0 * s_perf_srv / fr, pdt, 0, "%"),
                        pd_val(bps, sizeof bps, s_perf_pso, 1, 2, "s"), pd_val(bpsp, sizeof bpsp, 100.0 * s_perf_pso / fr, 1, 0, "%"),
                        s_perf_pso_calls, s_perf_pso_miss, s_perf_pso_hashbytes / 1024,
                        fr - s_perf_rf, 100.0 * (fr - s_perf_rf) / fr,
                        s_d3d.vp_fp_n, 10); }
            /* Mirror the window into the HUD's stats block (rsx_hud.c reads it
             * at present time; it refreshes with this print, every 20 frames). */
            g_rsx_hud.fps = 20.0 / fr;
            g_rsx_hud.miss = s_perf_pso_miss;
            g_rsx_hud.pso_s = s_perf_pso;
            g_rsx_hud.guest_pct = 100.0 * (fr - s_perf_rf) / fr;
            g_rsx_hud.tex_s = s_perf_tex;
            g_rsx_hud.rf_s = s_perf_rf;
            g_rsx_hud.ntex = s_perf_ntex;
            g_rsx_hud.nverts = s_perf_nverts;
            g_rsx_hud.pso_calls = s_perf_pso_calls;
            g_rsx_hud.fp_n = s_d3d.vp_fp_n;
            s_perf_frame = 0.0; s_perf_tex = 0.0; s_perf_vtx = 0.0; s_perf_rf = 0.0;
            s_perf_gpu = 0.0; s_perf_pre = 0.0; s_perf_srv = 0.0; s_perf_pso = 0.0;
            s_fs_vpcb = 0.0; s_fs_fpcb = 0.0; s_fpk_walks = 0; s_fpk_hits = 0; s_srv_reuse = 0;
            s_perf_pso_calls = 0; s_perf_pso_miss = 0; s_perf_pso_hashbytes = 0;
            s_perf_ntex = 0; s_perf_texbytes = 0; s_perf_nverts = 0;
        }
    }

    /* Debug: RTT_SAVERT=<hex raw offset>[:frame] copies that offscreen RT
     * into a readback buffer this frame and writes rt_save.bmp (half-float
     * RTs are tonemapped |v| -> byte). */
    static ID3D12Resource* s_rtsave_buf = NULL;
    static u32 s_rtsave_state = 0;   /* 1 = copy queued this frame */
    static u32 s_rtsave_w, s_rtsave_h, s_rtsave_pitch, s_rtsave_dxgi;
    { const char* sv = env_str("RTT_SAVERT", &s_env_rtt_savert);
      static int _done = 0;
      static u32 _skip = 0xFFFFFFFFu;
      if (_skip == 0xFFFFFFFFu) { const char* sk = getenv("RTT_SAVERT_SKIP");
          _skip = sk ? (u32)strtoul(sk, NULL, 0) : 0; }   /* frame 60 is far too
          early for a title that takes a minute to reach its menu */
      /* RTT_SAVERT_AFTER=<seconds> triggers on wall time instead of a frame
       * count. This title runs its menu at a few frames a second, so a frame
       * number is not a usable way to say "once it has settled". */
      static u32 _after = 0xFFFFFFFFu;
      if (_after == 0xFFFFFFFFu) { const char* sa = getenv("RTT_SAVERT_AFTER");
          _after = sa ? (u32)strtoul(sa, NULL, 0) : 0; }
      static clock_t _t0 = 0;
      if (!_t0) _t0 = clock();
      const int _due = _after
          ? ((u32)((clock() - _t0) / CLOCKS_PER_SEC) >= _after)
          : (s_d3d.frame_count > 60 + _skip);
      { static int _p1 = 0;
        if (sv && _due && !_p1) { _p1 = 1;
            printf("[RTT_SAVERT] due: want=0x%lX found_rt=%d frame=%u\n",
                   strtoul(sv, NULL, 16), off_rt_find((u32)strtoul(sv, NULL, 16)),
                   (unsigned)s_d3d.frame_count); fflush(stdout); } }
      if (sv && !_done && _due) {
        int rt = off_rt_find((u32)strtoul(sv, NULL, 16));
        fprintf(stderr, "[RTT_SAVERT] rt=%d res=%p\n", rt, rt >= 0 ? (void*)s_d3d.off_rt[rt].res : NULL);
        if (rt >= 0 && s_d3d.off_rt[rt].res) {
            OffRT* r = &s_d3d.off_rt[rt];
            u32 bpp = (r->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
                      (r->dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
            u32 pitch = (r->w * bpp + 255) & ~255u;
            fprintf(stderr, "[RTT_SAVERT] rt=%d w=%u h=%u bpp=%u pitch=%u dxgi=%d bytes=%llu\n",
                    rt, r->w, r->h, bpp, pitch, (int)r->dxgi,
                    (unsigned long long)((u64)pitch * r->h));
            if (!s_rtsave_buf) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd = {0};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = (u64)pitch * r->h; rd.Height = 1; rd.DepthOrArraySize = 1;
                rd.MipLevels = 1; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_rtsave_buf);
            }
            if (!s_rtsave_buf) fprintf(stderr, "[RTT_SAVERT] readback buffer alloc FAILED\n");
            if (s_rtsave_buf) {
                off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                cdst.pResource = s_rtsave_buf;
                cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                cdst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
                cdst.PlacedFootprint.Footprint.Width    = r->w;
                cdst.PlacedFootprint.Footprint.Height   = r->h;
                cdst.PlacedFootprint.Footprint.Depth    = 1;
                cdst.PlacedFootprint.Footprint.RowPitch = pitch;
                csrc.pResource = r->res;
                csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s_rtsave_state = 1;
                s_rtsave_w = r->w; s_rtsave_h = r->h;
                s_rtsave_pitch = pitch; s_rtsave_dxgi = r->dxgi;
                fprintf(stderr, "[RTT_SAVERT] copy queued: rt=%d %ux%u pitch=%u\n",
                        rt, r->w, r->h, pitch);
                _done = 1;
            }
        }
      } }

    /* CELLMARK_DUMP_MINDRAWS=<N>: only consider frames carrying at least N draw
     * records. Most render_frame calls come from the guest flip with a batch the
     * clear boundary already drained, so they present an empty backbuffer -- and
     * sampling those wastes every dump on a black image while the frames that do
     * hold the scene go uncaptured. */
    { static int mind = -1;
      if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                      mind = e ? atoi(e) : 0; }
      /* draw_count is already reset by here; s_dbg_last_draws holds the
       * count this frame actually rendered. */
      if (mind > 0 && s_dbg_last_draws < (u32)mind) goto skip_dump_consider; }
    if (s_d3d.dump_skip_left > 0 && s_d3d.dump_frames_left > 0) s_d3d.dump_skip_left--;
skip_dump_consider: ;
    guest_fb_present(fi);
    composite_present(fi);
    /* Post-process suite (FXAA -> CAS -> colour -> gamma): before the HUD (text stays sharp). Only on a
     * presenting batch; an offscreen-only batch is never processed. Nothing runs when all DES_ are off. */
    live_visuals_poll();   /* Round 75: the Display page's changes take effect from this frame */
    if (s_post_on && BK->present_this_frame) post_pass(fi);
    /* In-game performance HUD (rsx_hud.c): drawn here while the target is
     * still RENDER_TARGET, before the end-of-frame PRESENT barrier. HUD=0
     * disables it; default is on (user ask: "show performance on screen").
     * Round 75: the mode is live (Display page); s_live_hud starts from des.ini, DES_HUD / HUD. */
    {
      if ((s_live_hud || g_rsx_menu.open) && s_d3d.rtv_heap && s_d3d.cmd_list) {
          dl_reset();
          D3D12_CPU_DESCRIPTOR_HANDLE hrtv = {0};
          s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &hrtv);
          hrtv.ptr += (unsigned long long)fi * s_d3d.rtv_descriptor_size;
          rsx_hud_pass(s_d3d.device, s_d3d.cmd_list, hrtv, s_d3d.width, s_d3d.height);
      } }
    double _rf_t3 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] execute ends, post/hud/ovi starts */
    /* Image overlay (ps3_overlay_image): drawn after the HUD, same target. Does nothing
     * until a picture has been posted. */
    if (s_d3d.rtv_heap && s_d3d.cmd_list && s_d3d.cmd_queue) {
        D3D12_CPU_DESCRIPTOR_HANDLE ortv = {0};
        s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &ortv);
        ortv.ptr += (unsigned long long)fi * s_d3d.rtv_descriptor_size;
        rsx_ovl_image_pass(s_d3d.device, s_d3d.cmd_queue, s_d3d.cmd_list, ortv,
                           s_d3d.width, s_d3d.height);
    }
    int dumping = (s_d3d.dump_frames_left > 0 && s_d3d.readback_buf
                   && s_d3d.dump_skip_left == 0);
    { static int mind2 = -1;
      if (mind2 < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                       mind2 = e ? atoi(e) : 0; }
      if (mind2 > 0 && s_dbg_last_draws < (u32)mind2) dumping = 0; }
    /* CELLMARK_DUMP_EVERY=N: after each dump, skip N-1 frames -- samples the whole
     * run instead of one contiguous window, so a short burst of real content
     * can't fall between the dumped frames. */
    if (dumping) {
        static int s_every = -1;
        if (s_every < 0) { const char* e = getenv("CELLMARK_DUMP_EVERY");
                           s_every = e ? atoi(e) : 0; }
        if (s_every > 1) s_d3d.dump_skip_left = s_every - 1;
        rdoc_request();
    }
    if (dumping) {
        /* RT -> COPY_SOURCE, copy into the readback buffer, then -> PRESENT. */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s_d3d.readback_buf;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width    = s_d3d.width;
        dst.PlacedFootprint.Footprint.Height   = s_d3d.height;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
        src.pResource = s_d3d.render_targets[fi];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    } else {
        /* End-of-frame fallback snapshot: used when the frame never contained a
         * reduced-viewport pass to capture mid-frame. */
        screen_copy_capture(fi);
        /* Transition render target to PRESENT state */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    }

    /* Float-RT readback: record this flip's small-float-RT copies while the
     * command list is open (stored next flip, after wait_for_gpu). */
    float_rb_record_copies();

    /* Close and execute */
    zp_frame_snapshot();
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cmd_lists[] = {(ID3D12CommandList*)s_d3d.cmd_list};
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cmd_lists);
    /* Per-bank GPU fence, right after this job's last ExecuteCommandLists and before
     * Present: the value completes once the GPU has finished reading bank s_frame_bank.
     * Nothing that reads the bank is recorded after this point (readbacks wait_for_gpu
     * on their own). */
    s_parity_fence[s_frame_bank % NBANK] = gpu_fence_signal();
    zp_frame_submitted(s_parity_fence[s_frame_bank % NBANK]);
    /* Round 44: the command list just executed is covered by this signal. Stamp what it may use. */
    {
        const u64 pfv = s_parity_fence[s_frame_bank % NBANK];
        for (int i = 0; i < FLOATRB_MAX; i++)
            if (s_floatrb[i].pending == 2) { s_floatrb[i].fence = pfv; s_floatrb[i].pending = 1; }
        retire_stamp(pfv);
    }
    s_parity_fence_done = 1;

    /* D3D12_IQ=1: drain the debug layer's message queue after submitting the
     * frame. The legacy (is_vp=0) DrawInstanced path silently produced ZERO
     * pixels in flOw's render injection while ClearRenderTargetView worked, and
     * every input (verts, offsets, layout, MVP, PSO, root sig, depth, cull) was
     * verified correct -- so the only remaining explanation is a validation
     * error the debug layer is swallowing. Off unless the env var is set. */
    { static int _iq = -1;
      if (_iq < 0) { const char* e = getenv("D3D12_IQ"); _iq = e ? 1 : 0; }
      if (_iq && s_d3d.device) {
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            static int _printed = 0;
            for (UINT64 mi = 0; mi < n && _printed < 80; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len))) {
                    fprintf(stderr, "[D3D12-IQ][sev=%d id=%d] %s\n",
                            (int)m->Severity, (int)m->ID, m->pDescription);
                    _printed++;
                }
                free(m);
            }
            if (n) iq->lpVtbl->ClearStoredMessages(iq);
            iq->lpVtbl->Release(iq);
            fflush(stderr);
        }
      } }

    if (s_sc_dump_pending) {
        s_sc_dump_pending = 0;
        wait_for_gpu();
        s_dump_name = "screencopy";
        dump_backbuffer_bmp();
        s_dump_name = NULL;
    }
    if (dumping) {
        wait_for_gpu();            /* ensure the copy finished before mapping */
        dump_backbuffer_bmp();
        s_d3d.dump_frames_left--;
    }

    if (s_rtsave_state) {
        fprintf(stderr, "[RTT_SAVERT] writing rt_save.bmp %ux%u\n", s_rtsave_w, s_rtsave_h);
        if (!dumping) { double _g = perf_on() ? perf_now() : 0.0;
                        wait_for_gpu();
                        if (perf_on()) s_perf_gpu += perf_now() - _g; }
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)s_rtsave_pitch * s_rtsave_h};
        if (SUCCEEDED(s_rtsave_buf->lpVtbl->Map(s_rtsave_buf, 0, &rr, &mp)) && mp) {
            FILE* f = fopen("rt_save.bmp", "wb");
            if (f) {
                u32 w = s_rtsave_w, h = s_rtsave_h;
                u32 rowb = (w * 3 + 3) & ~3u;
                u32 datasz = rowb * h;
                u8 hdr[54] = {0};
                hdr[0]='B'; hdr[1]='M';
                *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54;
                *(u32*)(hdr+14) = 40; *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
                *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
                fwrite(hdr, 1, 54, f);
                u8* line = (u8*)malloc(rowb);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = (const u8*)mp + (u64)y * s_rtsave_pitch;
                    memset(line, 0, rowb);
                    for (u32 x = 0; x < w; x++) {
                        float rv, gv, bv;
                        if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                            /* crude half->float: sign|exp|mant */
                            float v[3];
                            for (int c2 = 0; c2 < 3; c2++) {
                                u16 hv = hp16[c2];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                float fv;
                                if (exp == 0) fv = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&fv, &fb, 4); }
                                v[c2] = fv;
                            }
                            rv = v[0]; gv = v[1]; bv = v[2];
                        } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                            const float* fp32 = (const float*)(srow + (u64)x * 16);
                            rv = fp32[0]; gv = fp32[1]; bv = fp32[2];
                        } else {
                            const u8* p8 = srow + (u64)x * 4;
                            rv = p8[0] / 255.0f; gv = p8[1] / 255.0f; bv = p8[2] / 255.0f;
                        }
                        /* RTT_SAVEA=1: show the alpha lane in RED (gates
                         * like wave's mask.w live there). */
                        if (getenv("RTT_SAVEA")) {
                            float av;
                            if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                                u16 hv = hp16[3];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                if (exp == 0) av = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&av, &fb, 4); }
                            } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                                av = ((const float*)(srow + (u64)x * 16))[3];
                            } else {
                                av = (srow + (u64)x * 4)[3] / 255.0f;
                            }
                            rv = av;
                        }
                        /* |v| tonemap so signed heights are visible */
                        float ar = rv < 0 ? -rv : rv, ag = gv < 0 ? -gv : gv, ab = bv < 0 ? -bv : bv;
                        if (ar > 1) ar = 1; if (ag > 1) ag = 1; if (ab > 1) ab = 1;
                        line[x*3+0] = (u8)(ab * 255.0f);
                        line[x*3+1] = (u8)(ag * 255.0f);
                        line[x*3+2] = (u8)(ar * 255.0f);
                    }
                    fwrite(line, 1, rowb, f);
                }
                free(line);
                fclose(f);
                printf("[D3D12] wrote rt_save.bmp (%ux%u dxgi=%u)\n", w, h, s_rtsave_dxgi);
            }
            s_rtsave_buf->lpVtbl->Unmap(s_rtsave_buf, 0, NULL);
        }
        s_rtsave_state = 0;
    }

    /* rsxcap: snapshot whole frames (backbuffer + every offscreen RT + a draw
     * manifest + [RTCHAIN] + the frame's fp HLSL) at RSX_CAP=start[:count[:stride]]
     * frame counts, or RSX_CAP=auto[:count[:stride]] (first restart cut) or
     * RSX_CAP=game[:count[:stride]] (first frame with fp cache >= 50 AND
     * >= 1000 draws -- an actual 3D level, not menus). Runs before the present
     * transition would matter -- the backbuffer is in PRESENT here and is
     * restored to PRESENT after each readback. */
    { const char* cap = env_str("RSX_CAP", &s_env_rsx_cap);
      if (cap) {
        static int s_cap_parsed = 0;
        static u32 s_cap_start = 0, s_cap_count = 1, s_cap_stride = 1, s_cap_done = 0;
        if (!s_cap_parsed) {
            s_cap_parsed = 1;
            if (!strncmp(cap, "game", 4)) {
                /* game: arm on the first real-3D frame (fp cache >= 50 AND
                 * >= 1000 draws); default 2 captures, 30 frames apart. */
                s_cap_game = 1;
                s_cap_count = 2; s_cap_stride = 30;
                { u32 b = 0, c = 0;
                  int n2 = sscanf(cap + 4, ":%u:%u", &b, &c);
                  if (n2 >= 1 && b) s_cap_count = b;
                  if (n2 >= 2 && c) s_cap_stride = c; }
            } else if (!strncmp(cap, "auto", 4)) {
                /* auto: burst of captures around the first gameplay frame
                 * (default 6 captures, 10 frames apart). */
                s_cap_auto = 1;
                s_cap_count = 6; s_cap_stride = 10;
                { u32 b = 0, c = 0;
                  int n2 = sscanf(cap + 4, ":%u:%u", &b, &c);
                  if (n2 >= 1 && b) s_cap_count = b;
                  if (n2 >= 2 && c) s_cap_stride = c; }
            } else {
                u32 a = 0, b = 1, c = 1;
                int n = sscanf(cap, "%u:%u:%u", &a, &b, &c);
                s_cap_start  = (n >= 1 && a) ? a : 200;
                s_cap_count  = (n >= 2 && b) ? b : 1;
                s_cap_stride = (n >= 3 && c) ? c : 1;
            }
        }
        if (s_cap_done < s_cap_count) {
            u32 target;
            if (s_cap_game) {
                if (!s_cap_game_set &&
                    s_d3d.vp_fp_n >= 50 && s_dbg_last_draws >= 1000) {
                    s_cap_game_set = 1;
                    s_cap_game_start = s_d3d.frame_count;
                    { static int _g = 0; if (PS3_LOG_FIRST(_g, 3))
                      fprintf(stderr,
                              "[RSCAP] game-armed at frame %llu (fp_cache=%d draws=%u)%c",
                              (unsigned long long)s_d3d.frame_count,
                              s_d3d.vp_fp_n, s_dbg_last_draws, 10); }
                }
                target = s_cap_game_set
                    ? s_cap_game_start + s_cap_done * s_cap_stride
                    : 0xFFFFFFFFu;
            } else if (s_cap_auto) {
                target = s_cap_auto_set
                    ? s_cap_auto_start + s_cap_done * s_cap_stride
                    : 0xFFFFFFFFu;
            } else {
                target = s_cap_start + s_cap_done * s_cap_stride;
            }
            if (target != 0xFFFFFFFFu && s_d3d.frame_count >= target &&
                s_dbg_last_draws > 0) {
                rsx_capture_frame(fi, s_dbg_last_draws, s_cap_done);
                s_cap_done++;
            }
        }
      } }

    /* Present, on the vblank unless D3D12_VSYNC=0: that one is for measuring a
     * title past the display's rate. Skipped for an offscreen-only batch. */
    double _rf_t4 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] submit done, present starts */
    if (BK->present_this_frame) {
        if (!d3d12_vsync_off())
            s_test_present_result = s_d3d.swap_chain->lpVtbl->Present(s_d3d.swap_chain, 1, 0);
        else
            s_test_present_result = s_d3d.swap_chain->lpVtbl->Present(s_d3d.swap_chain, 0,
                                              s_d3d.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
        ++s_test_present_count;
        /* Presented-frame count and [STALL] check (the DES60 step is guest-flip driven). */
        { extern void cellGcm_des60_on_present(void);
          cellGcm_des60_on_present(); }
    }
    rdoc_frame_end();
    double _rf_t5 = perf_on() ? perf_now() : 0.0;   /* [RF-SPLIT] present ends */

    move_to_next_frame();

    s_d3d.frame_count++;

    /* RPCS3-style titlebar stats, refreshed once a second: presented FPS,
     * draw count of the last frame, and the backbuffer size. */
    {
        static ULONGLONG s_tt0 = 0;
        static u64 s_tframes = 0;
        s_tframes++;
        ULONGLONG tnow = GetTickCount64();
        if (s_tt0 == 0) s_tt0 = tnow;
        if (tnow - s_tt0 >= 1000 && s_d3d.hwnd) {
            extern char g_rsx_title_base[128];
            char tb[256];
            snprintf(tb, sizeof(tb), "%s | FPS: %.2f | draws: %u | %ux%u",
                     g_rsx_title_base,
                     s_tframes * 1000.0 / (double)(tnow - s_tt0),
                     s_dbg_last_draws, s_d3d.width, s_d3d.height);
            /* SetWindowTextA is DESKTOP-family (windowstext.h is not part of
             * the APP surface) and a UWP CoreWindow has no title bar to put a
             * string in, so the FPS counter stays on the log there. */
#ifndef PS3RECOMP_UWP
            SetWindowTextA(s_d3d.hwnd, tb);
#else
            /* UWP has no title bar: this line IS the slow-start probe
             * (log-13: first flip at +16.5s, then the load phase runs minutes
             * with ~1.4 MB of file I/O total -- compute-bound, stage unknown).
             * One line per second for the first 180 s: the fps + draws/frame
             * curve says whether the guest is issuing draws at all while it
             * crawls (draws=0 => guest not rendering; draws>0 + low fps =>
             * host render path). */
            { static ULONGLONG g0 = 0; if (!g0) g0 = tnow;
              if (tnow - g0 <= 180000)
                  fprintf(stderr, "[gload] +%us %s\n",
                          (unsigned)((tnow - g0) / 1000), tb); }
#endif
            s_tframes = 0;
            s_tt0 = tnow;
        }
    }
    if (perf_on()) {
        const double _rf_end = perf_now();
        rf_split_account(_rf_t1 - _rf_g0, _rf_t2 - _rf_t1, _rf_t3 - _rf_t2, _rf_t4 - _rf_t3,
                         _rf_t5 - _rf_t4, _rf_end - _rf0);
    }
    return 1;   /* batch completed: the producer may retire the bank */
}

/* Consumer: run one render job from its slot. Runs on the render thread (or inline
 * in sync mode, where the same code path is used so DES_RENDER_THREAD=0 is the
 * same work in the same order). */
static void rt_run_job(void* ctx, unsigned bank, uint64_t seq)
{
    (void)ctx; (void)bank;
    const unsigned b = (unsigned)((seq - 1) % NBANK);
    RenderJob* j = &s_jobs[b];
    s_cons_bk  = &s_banks[b];
    s_cons_rst = j->has_rst ? &j->rst : NULL;
    s_cons_tex = j->tex;
    s_cons_active = 1;
    j->device_lost = 0; j->presented = 0;
    s_frame_bank = b;
    /* render_frame_body() signals s_parity_fence[b] right after its ExecuteCommandLists.
     * Every job path must reach that signal: a job that returns before submitting still
     * needs a value, so it is signalled here as well (a no-op GPU-side barrier). */
    s_parity_fence_done = 0;
    const int ok = render_frame_body();
    if (!s_parity_fence_done) s_parity_fence[b] = gpu_fence_signal();
    j->device_lost = !ok;
    j->presented   = ok && j->mark_flip;
    if (ok) {
    { static int dt = -1;
      if (dt < 0) { const char* e = getenv("RSX_DBG_TRACK"); dt = e ? atoi(e) : 0; }
      if (dt) { static int fr = 0; fr++;
        if (s_lock_n)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: %u duck draws, ndc=(%.3f,%.3f)%c",
                    fr, s_lock_n, (float)(s_lock_sx/s_lock_n), (float)(s_lock_sy/s_lock_n), 10);
        else if (fr % 20 == 0)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: NO duck draws%c", fr, 10);
      } }
    if (s_lock_n) {                       /* publish this frame's centroid */
        s_lock_x = (float)(s_lock_sx / s_lock_n);
        s_lock_y = (float)(s_lock_sy / s_lock_n);
        s_lock_valid = 1;
        s_lock_sx = s_lock_sy = 0.0; s_lock_n = 0;
    }
    s_dbg_last_draws = BK->draw_count;
    if (BK->draw_count > s_draw_peak_win) s_draw_peak_win = BK->draw_count;
    vb_peak_sample();
    vdup_frame_end();
    s_vc_frame++;
    s_vc_sync_epoch = rsx_vc_epoch_next(s_vc_sync_epoch);   /* Round 38: VC_SKIPHASH epoch */
    }
    s_cons_active = 0; s_cons_bk = NULL; s_cons_rst = NULL;
}

/* Producer: apply the flow-back of every job that has completed (in order). */
static void rt_apply(uint64_t k)
{
    const RenderJob* j = &s_jobs[(k - 1) % NBANK];
    if (j->device_lost) {   /* device lost: the batch is not presented */
        if (s_last_submitted_flip == j->fc) s_last_submitted_flip = 0;   /* allow the flip to be retried */
        s_rt_dropped++;
        { static int n = 0; if (PS3_LOG_FIRST(n, 4))
          fprintf(stderr, "[RTHREAD] render job %llu lost the device: frame dropped%c",
                  (unsigned long long)k, 10); }
    } else if (j->presented) mark_flip_presented(j->fc);
}

static void rt_sync_flow(void)
{
    if (!s_rp.started) return;
    rp_lock(&s_rp);
    const uint64_t done = s_rp.done;
    rp_unlock(&s_rp);
    while (s_rt_applied < done) { s_rt_applied++; rt_apply(s_rt_applied); }
}

static int rt_threaded_default(void)
{
#ifdef PS3RECOMP_UWP
    int d = 1;
#else
    int d = 0;
#endif
    const char* e = getenv("DES_RENDER_THREAD");
    if (e && *e) d = atoi(e) != 0;
    return d;
}

/* Producer: block until the GPU has finished the last job that used bank b. Steady state
 * returns at once (the job is 2 frames old); a stall shows up in gpu_par_wait on [RTHREAD]. */
static void gpu_wait_parity(unsigned b, volatile LONG64* counter)
{
    const u64 want = s_parity_fence[b % NBANK];
    if (!want || !s_d3d.fence) return;
    u64 completed;
    if (!fence_completed(&completed)) return;      /* device lost: nothing to wait for */
    if (completed >= want) return;
    if (!s_prod_fence_event) s_prod_fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!s_prod_fence_event) return;
    const uint64_t t0 = rp_now_ns();
    for (int tries = 0; tries < 3; tries++) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, want, s_prod_fence_event);
        DWORD r = WaitForSingleObject(s_prod_fence_event, 2000);
        if (!fence_completed(&completed)) break;
        if (completed >= want) break;
        if (r == WAIT_TIMEOUT) {
            printf("[RTHREAD] gpu bank %u wait STUCK %ds: want %llu got %llu\n", b % NBANK, 2 * (tries + 1),
                   (unsigned long long)want, (unsigned long long)completed);
            fflush(stdout);
        }
    }
    InterlockedIncrement64(&s_gpu_par_waits);
    if (counter) InterlockedIncrement64(counter);
    InterlockedAdd64(&s_gpu_par_wait_ns, (LONG64)(rp_now_ns() - t0));
}

/* Producer: block until job seq-1 is complete. Job seq reuses the slot of seq-NBANK; the
 * producer waits for job seq-1 first, which keeps the CPU lead at one job (I1). The bank
 * reuse is GPU-side: gpu_wait_parity() waits for job seq-(NBANK-1), one job older than before. */
static void rt_wait_slot(uint64_t seq)
{
    if (!s_rp.threaded) return;
    rp_lock(&s_rp);
    while (s_rp.done + 1 < seq) rp_wait(&s_rp, 1);
    rp_unlock(&s_rp);
}

/* Producer: hand the recorded frame to the render side, then reset the NEXT
 * recording bank (the other bank, already complete by rt_wait_slot). */
extern unsigned cellGcm_flip_request_count(void);
static void rt_submit(int present, int mark)
{
    if (present && mark) s_fd_submits++;   /* [FLIP-DIAG] */
    if (!s_rp.started) {
        if (!rp_init(&s_rp, rt_threaded_default(), rt_run_job, NULL)) { s_rp.threaded = 0; s_rp.started = 1; }
    }
    const uint64_t seq = s_rt_seq + 1;
    const unsigned b = (unsigned)((seq - 1) % NBANK);
    rt_wait_slot(seq);
    rt_sync_flow();
    RenderJob* j = &s_jobs[b];
    j->has_rst = (CUR_RST != NULL);
    if (j->has_rst) j->rst = *CUR_RST;
    j->tex.bound      = s_d3d.tex_bound;
    j->tex.src_offset = s_d3d.tex_src_offset;
    j->tex.w          = s_d3d.tex_w;
    j->tex.h          = s_d3d.tex_h;
    j->tex.gen        = s_d3d.tex_gen;
    j->present = present; j->mark_flip = mark;
    j->fc = cellGcm_flip_request_count();   /* the flip this job presents */
    if (mark) s_last_submitted_flip = j->fc;
    j->presented = 0; j->device_lost = 0;
    s_prod_bk->present_this_frame = present;
    s_rt_seq = seq;
    rp_submit(&s_rp, seq);
    /* Round 27: frame boundary. s_rt_seq is now seq, so vc_cur_job() is the new frame, which
     * has touched no slab. Advance here when the last frame ran out of slabs, or when the
     * current slab is 15/16 full, so the new frame starts on the least recently used slab. */
    if (vc_slab_full_pending || (vc_slab_vb_cap && vc_slab_vb_used > (vc_slab_vb_cap * 15u) / 16u)) {
        vc_slab_full_pending = 0;
        (void)vc_slab_advance();
    }
    rt_sync_flow();
    /* Recording now goes to the other bank. Its previous job (seq-1) is complete on the CPU,
     * but the GPU may still read it: wait for that job's GPU fence before any write. */
    gpu_wait_parity(seq % NBANK, NULL);
    /* Recording now goes to the other bank: reset it (its job is complete). */
    s_prod_bk = &s_banks[seq % NBANK];
    FrameBank* nb = s_prod_bk;
    for (u32 i = 0; i < nb->draw_count && i < MAX_DRAWS; i++) nb->draws[i].indexed = 0;
    s_ix_run_valid = 0;
    nb->draw_count   = 0;
    nb->occ_nrep     = 0;
    nb->occ_a16      = zp_a16_from_scale(d3d12_res_scale());
    nb->vb_offset    = 0;
    nb->vp_vb_offset = 0;
    nb->vp_ib_offset = 0;
    nb->vp_parity    = (int)(seq % NBANK);
    cbd_frame_begin();
    s_rt_legacy_guard = 0;
}

/* ---------------------------------------------------------------------------
 * RSX backend callbacks
 * -----------------------------------------------------------------------*/

static int d3d12_init(void* ud, u32 width, u32 height)
{
    (void)ud;
    rsx_retire_init(&s_retire_q);   /* Round 44 */
    printf("[D3D12] Backend init(%ux%u)\n", width, height);
    /* No env reads here: DES_RES / DES_TEXPACK* come from des.ini, which loads after this (rsx_d3d12_on_game_launch). */
    return 0;
}

static void d3d12_shutdown(void* ud)
{
    (void)ud;
    printf("[D3D12] Backend shutdown\n");
}

static void d3d12_begin_frame(void* ud)
{
    (void)ud;
    rsx_d3d12_resync_swapchain();
}

static void d3d12_end_frame(void* ud)
{
    (void)ud;
}

static u32 s_dbg_clears_since_present = 0;   /* CELLMARK_BLINKDBG */
static u32 s_clear_presents = 0;   /* presents issued at clear (frame boundary) */

/* FRAME_BUDGET=1: how much geometry a guest frame actually asks for, versus
 * what the per-frame vertex buffer can hold. A frame that overflows is silently
 * truncated -- the tail of the scene never renders -- which reads as "the object
 * is missing" rather than "the batch is too small". */

static int blink_dbg(void)
{
    static int v = -1;
    if (v < 0) v = getenv("CELLMARK_BLINKDBG") ? 1 : 0;
    return v;
}

static void d3d12_present(void* ud, u32 buffer_id)
{
    (void)ud;
    (void)buffer_id;
    if (s_d3d.initialized) s_fd_pres_calls++;   /* [FLIP-DIAG] */

    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u\n",
               BK->draw_count, s_dbg_clears_since_present);
    s_dbg_clears_since_present = 0;

    /* An accumulated batch with draws but NONE targeting a display buffer is
     * offscreen pass work only (demosaic flips once per effect pass): showing
     * it would strobe the bare backbuffer clear. Keep accumulating -- the
     * composite draw that targets the display presents the whole chain, in
     * order, in one command list. Empty batches still present (boot/idle). */
    int flip_has_display = (BK->draw_count == 0);
    for (u32 _i = 0; _i < BK->draw_count && _i < MAX_DRAWS; _i++)
        if (!BK->draws[_i].is_clear && BK->draws[_i].rt_off == 0) {
            flip_has_display = 1;
            break;
        }
    if (s_d3d.initialized && !flip_has_display) s_fd_pres_nodisp++;   /* [FLIP-DIAG] */

    if (s_d3d.initialized && flip_has_display && flip_batch_ready()) {
        /* Render job: the flip is marked presented by rt_sync_flow() once the job completes. */
        rt_submit(1, 1);
    }

    /* FPS tracking */
    ULONGLONG now = GetTickCount64();
    if (now - s_d3d.last_fps_time >= 1000) {
        s_d3d.fps = (u32)s_d3d.frame_count; /* rough estimate */
        s_d3d.last_fps_time = now;
        s_d3d.frame_count = 0;
    }
}

static void d3d12_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;
    if (BK->draw_count >= MAX_DRAWS) maxdraws_warn();   /* frame drops from here */
    /* [CLRDBG]: which branch each guest clear takes. Bounded: one line per
     * distinct (mask, rt?, color_target, zeta) combination, first 48 only. */
    { static unsigned nlog = 0, seen_k[64]; static unsigned ns = 0;
      const rsx_state* cst = CUR_RST;
      unsigned ct = cst ? cst->color_target : 0xFFFFu;
      unsigned zo = cst ? cst->surface_zeta_offset : 0;
      u32 pw = 0, ph = 0, pm[3] = {0, 0, 0};
      u32 prt = current_rt_off(&pw, &ph, pm);
      unsigned key = (flags & 0xFFu) | ((ct & 0xFFu) << 8) | ((zo != 0) << 16)
                   | ((prt != 0) << 17);
      unsigned k = 0; while (k < ns && seen_k[k] != key) k++;
      if (k == ns && ns < 64) {
          seen_k[ns++] = key;
          if (nlog++ < 48)
              fprintf(stderr, "[CLRDBG] mask=0x%X color_target=0x%X zeta=0x%X rt_off=0x%X "
                      "draws=%u branch=%s%c", flags, ct, zo, prt, BK->draw_count,
                      (prt != 0 || !(flags & 0xF0u)) ? "record" : "display", 10);
      } }

    /* Convert RSX ARGB u32 to float[4] RGBA */
    float cc[4];
    cc[0] = ((color >> 16) & 0xFF) / 255.0f; /* R */
    cc[1] = ((color >> 8) & 0xFF) / 255.0f;  /* G */
    cc[2] = (color & 0xFF) / 255.0f;          /* B */
    cc[3] = ((color >> 24) & 0xFF) / 255.0f;  /* A */
    /* CLEAR_RGB=r,g,b: override the guest clear colour. Black holes (geometry
     * that never rasterized) and black pixels a shader really wrote look
     * identical against a black clear; this separates them in one run. */
    { static int _cinit = 0; static float _co[3]; static int _con = 0;
      if (!_cinit) { _cinit = 1; const char* e = getenv("CLEAR_RGB");
          if (e && sscanf(e, "%f,%f,%f", &_co[0], &_co[1], &_co[2]) == 3) _con = 1; }
      if (_con) { cc[0] = _co[0]; cc[1] = _co[1]; cc[2] = _co[2]; } }

    u32 rt_w = 0, rt_h = 0, mrt[3] = {0, 0, 0};
    u32 rt = current_rt_off(&rt_w, &rt_h, mrt);

    /* An OFFSCREEN clear is just an ordered op in the current frame's pass
     * chain (demosaic clears each effect pass's surface) -- record it, don't
     * touch the frame boundary. So is a clear with no colour bits, wherever
     * it lands: God of War HD clears depth (mask 0x1/0x3) between compositing
     * its scene into the final surface and drawing the HUD over it, and
     * clearing colour there wiped the scene -- the menu came out black. It is
     * not a frame boundary either. */
    if (rt != 0 || !(flags & 0xF0u)) {
        if (BK->draw_count < MAX_DRAWS) {
            D3D12DrawRecord* dr = &BK->draws[BK->draw_count++];
            memset(dr, 0, sizeof(*dr));
            dr->is_vp = 1; dr->is_clear = 1; dr->tex_slot = -1; dr->vtx_bkt = 2;
            dr->rt_off = rt; memcpy(dr->rt_mrt, mrt, sizeof(mrt));
            rec_zeta(dr);
            dr->rt_w = rt_w; dr->rt_h = rt_h;
            dr->rt_pitch = current_rt_pitch();
            dr->rt_fmt = CUR_RST ? CUR_RST->surface_format : 0;
            memcpy(dr->cc, cc, sizeof(cc));
            dr->clear_mask = flags;
            dr->clear_z = depth;
            dr->clear_s = stencil;
        }
        return;
    }

    memcpy(s_d3d.clear_color, cc, sizeof(cc));

    /* A DISPLAY clear marks the start of a new visible frame. If a completed
     * frame is still accumulated (the drain gulped across a frame boundary --
     * guaranteed at the FIFO ring wrap, where rest-of-frame-N + clear-N+1
     * arrive in one batch), PRESENT it now instead of discarding it. Only a
     * batch that actually contains DISPLAY draws is a completed frame: a
     * batch of offscreen pass work (render-to-texture) must keep accumulating
     * until its composite draw arrives, or the screen strobes intermediates. */
    int have_display_draws = 0;
    for (u32 i = 0; i < BK->draw_count && i < MAX_DRAWS; i++)
        if (!BK->draws[i].is_clear && BK->draws[i].rt_off == 0) {
            have_display_draws = 1;
            break;
        }
    if (!have_display_draws)
        return;   /* keep accumulating the in-progress frame */

    /* A title that DOUBLE-BUFFERS the display (DeferredShading clears both
     * 0x0 and 0x440000 per frame, plus a HUD pass) issues several display
     * clears per real frame -- treating each as a boundary presented the
     * 1-2-draw intermediates, strobing black between the full 146-draw
     * frames. Anchor the boundary to the FLIP instead: only present once a
     * cellGcmSetFlip has landed since the last present. Titles that flip once
     * per frame (wave/cellmark/gcmcube) are unaffected -- their single
     * display clear still follows their single flip. Fall back to the old
     * clear-only heuristic for titles that never flip (fc stays 0). */
    { extern unsigned cellGcm_flip_request_count(void);
      unsigned fc = cellGcm_flip_request_count();
      /* One rule set for every present path (flip_batch_ready, defined with
       * the flip anchors): never send the same guest flip to the swapchain
       * twice, never present an incomplete mid-frame slice, and let
       * s_frame_draws_max adopt a title whose frames stay small across two
       * flips -- the God of War movie rule this block used to carry alone,
       * now shared with d3d12_present and rsx_d3d12_backend_present, which
       * [FLIP1] showed never updating the anchors (last_b=0 / last_p=0 on
       * every event). */
      if (!flip_batch_ready())
          return;
      if (fc != 0)
          s_last_clear_boundary_flip = fc; }

    /* RSX_ACCUM_FRAME=1: never present at a clear boundary, so every draw in a
     * guest frame accumulates into one image. A title that clears several times
     * per frame (render-to-texture passes) otherwise gets presented mid-scene,
     * and each captured frame holds only a slice of the geometry -- the floor in
     * one, a wall in the next -- which makes a single model impossible to see. */
    { static int accum = -1;
      if (accum < 0) { const char* e = getenv("RSX_ACCUM_FRAME"); accum = e ? atoi(e) : 0; }
      if (accum) return; }
    if (s_d3d.initialized) {
        if (blink_dbg())
            printf("[CLEAR] presenting %u accumulated draws at frame boundary\n",
                   BK->draw_count);
        rt_submit(1, 1);
        s_clear_presents++;
    }
    s_dbg_clears_since_present++;
}

static void d3d12_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    CUR_RST = state;
    /* Log only the first few; set_render_target is called every frame and
     * floods the log otherwise. */
    static int s_count = 0;
    if (s_count < 5) {
        printf("[D3D12] set_render_target(%ux%u)\n",
               state->surface_clip_w, state->surface_clip_h);
        s_count++;
    }
}

static void d3d12_set_viewport(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: update D3D12 viewport from RSX state */
    (void)state;
}

/* Our host vertex layout for the fallback path: position (xyz) + color (rgba)
 * + texcoord (uv), 36 bytes. (The real VP path feeds raw float4 attrib0.) */
typedef struct { float x, y, z; float r, g, b, a; float u, v; } BasicVertex;


/* Read one RSX vertex (by absolute vertex index) from guest memory into our
 * host layout. Position is attrib 0 (float3+), color is attrib 3 (ubyte4 or
 * float4); missing attribs default to opaque white. RSX stores each 32-bit
 * component big-endian, so every lane is byte-swapped. */
static void read_rsx_vertex(const rsx_state* state, u32 vindex, BasicVertex* out)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    out->x = out->y = out->z = 0.0f;
    out->r = out->g = out->b = out->a = 1.0f;
    out->u = out->v = 0.0f;
    if (!state || !vm_base) return;

    const rsx_vertex_attrib* pos = &state->vertex_attribs[0];
    if (pos->enabled && pos->type == 2 /* float */ && pos->size >= 2) {
        u8* src = vm_base + cellGcmResolveOffset(pos->offset + vindex * pos->stride);
        out->x = rsx_rd_bef(src);
        out->y = rsx_rd_bef(src + 4);
        if (pos->size >= 3) out->z = rsx_rd_bef(src + 8);

        /* dbgfont (and similar 2D overlays) store screen positions biased far
         * outside clip space; their vertex program folds them back to clip
         * space using transform constants we don't execute. When a position is
         * well outside NDC, recover the fractional part as a normalized [0,1]
         * screen coord and map it to NDC (screen Y-down -> clip Y-up). In this
         * layout the attribute is [posX, posY, U, V] (size 4), so the last two
         * components are the atlas texcoords, not depth.
         * TODO: execute the real vertex-program / RSX viewport transform so
         * this is not needed. */
        if (out->x > 2.0f || out->x < -2.0f || out->y > 2.0f || out->y < -2.0f) {
            float sx = out->x - floorf(out->x);
            float sy = out->y - floorf(out->y);
            out->x = sx * 2.0f - 1.0f;
            out->y = 1.0f - sy * 2.0f;
            out->z = 0.0f;
            if (pos->size >= 4) {
                out->u = rsx_rd_bef(src + 8);   /* U */
                out->v = rsx_rd_bef(src + 12);  /* V */
            }
        }
    }

    const rsx_vertex_attrib* col = &state->vertex_attribs[3];
    if (col->enabled && col->size >= 3) {
        u8* src = vm_base + cellGcmResolveOffset(col->offset + vindex * col->stride);
        if (col->type == 4 /* ubyte */) {
            out->r = src[0] / 255.0f;
            out->g = src[1] / 255.0f;
            out->b = src[2] / 255.0f;
            out->a = (col->size >= 4) ? src[3] / 255.0f : 1.0f;
        } else if (col->type == 2 /* float */) {
            u32 fr, fg, fb, fa;
            memcpy(&fr, src,     4); fr = ((fr>>24)&0xFF)|((fr>>8)&0xFF00)|((fr<<8)&0xFF0000)|((fr<<24)&0xFF000000);
            memcpy(&fg, src + 4, 4); fg = ((fg>>24)&0xFF)|((fg>>8)&0xFF00)|((fg<<8)&0xFF0000)|((fg<<24)&0xFF000000);
            memcpy(&fb, src + 8, 4); fb = ((fb>>24)&0xFF)|((fb>>8)&0xFF00)|((fb<<8)&0xFF0000)|((fb<<24)&0xFF000000);
            memcpy(&out->r, &fr, 4); memcpy(&out->g, &fg, 4); memcpy(&out->b, &fb, 4);
            if (col->size >= 4) {
                memcpy(&fa, src + 12, 4); fa = ((fa>>24)&0xFF)|((fa>>8)&0xFF00)|((fa<<8)&0xFF0000)|((fa<<24)&0xFF000000);
                memcpy(&out->a, &fa, 4);
            }
        }
    }
}

/* Upload `count` sequential vertices [first, first+count). Returns the count
 * actually written (clamped to the remaining per-frame buffer). */
static u32 upload_vertices_from_rsx(u32 first, u32 count)
{
    if (!s_rt_legacy_guard) { rp_drain(&s_rp); gpu_wait_parity((unsigned)((s_rt_seq - 1) % NBANK), &s_gpu_legacy_waits); s_rt_legacy_guard = 1; }   /* legacy vb is not banked: CPU and GPU must both be done with it */
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + BK->vb_offset);
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - BK->vb_offset) / sizeof(BasicVertex);
    if (count > max_verts) count = max_verts;
    const rsx_state* state = CUR_RST;
    for (u32 i = 0; i < count; i++)
        read_rsx_vertex(state, first + i, &verts[i]);
    BK->vb_offset += count * sizeof(BasicVertex);
    return count;
}

/* Upload RSX QUADS (prim 8) as a triangle list: each 4-vertex quad v0..v3
 * (perimeter winding) splits into triangles (v0,v1,v2) and (v0,v2,v3).
 * D3D12 has no quad topology, so this expansion is how quads render at all.
 * Returns the number of triangle-list vertices emitted (6 per quad). */
static u32 upload_quads_from_rsx(u32 first, u32 count)
{
    const rsx_state* state = CUR_RST;
    u32 quads = count / 4;
    if (!s_rt_legacy_guard) { rp_drain(&s_rp); gpu_wait_parity((unsigned)((s_rt_seq - 1) % NBANK), &s_gpu_legacy_waits); s_rt_legacy_guard = 1; }   /* legacy vb is not banked: CPU and GPU must both be done with it */
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - BK->vb_offset) / sizeof(BasicVertex);
    if (quads * 6 > max_verts) { s_drop_draws++; vbfull_warn(quads * 6, max_verts); quads = max_verts / 6; }
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + BK->vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        BasicVertex c[4];
        for (u32 k = 0; k < 4; k++)
            read_rsx_vertex(state, first + q * 4 + k, &c[k]);
        verts[o++] = c[0]; verts[o++] = c[1]; verts[o++] = c[2];
        verts[o++] = c[0]; verts[o++] = c[2]; verts[o++] = c[3];
    }
    BK->vb_offset += o * sizeof(BasicVertex);
    return o;
}

/* Upload RSX QUADS as raw float4 attrib0 (byte-swapped) into vp_vb, expanded
 * to a triangle list (6 verts/quad). The decompiled vertex shader does the
 * transform. Returns emitted vertex count. */
/* Generic VP vertex: all 16 RSX vertex attributes, each converted to a float4
 * slot -- 256 bytes/vertex, input layout ATTRi @ i*16. Apps place attributes at
 * arbitrary indices (tiny3d: pos=a0 colour=a3 tex=a8; SDK gcm samples: pos=a0
 * colour=a1 tex=a2; dbgfont: a0..a2), so a hardcoded pos+colour pair can't
 * cover them: every enabled attrib is fetched from guest memory and converted
 * by its RSX type; disabled slots read (0,0,0,1). */
typedef struct { float v[4]; } VPSlot;
#define VP_VERT_STRIDE (16 * sizeof(VPSlot))   /* 256 */


void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n);

/* Fill all 16 attribute slots for one vertex. The per-attribute work lives in
 * rsx_vertex_fetch.c so the Metal and null backends read guest vertices the
 * same way this one does, rather than each porting the logic again. */
/* VTX_STATS=1: every 5 s, what the vertex path is given and what it does with
 * it -- draws by primitive, index references against distinct vertices, the
 * conversions actually run, vertices written, attribute formats, and the time
 * the indexed uploads take. */
static int s_vs_on = -1;
static struct {
    unsigned long long draws_idx[11], draws_arr[11], refs_idx, refs_arr, uniq, range, conv, out;
    unsigned long long attr[8][5], nattr[17], freq, wide;
    long long t_up, t0;
} s_vs;
static u32* s_vs_stamp;
static u32 s_vs_gen;
static int vs_on(void) { if (s_vs_on < 0) s_vs_on = getenv("VTX_STATS") ? 1 : 0; return s_vs_on; }
static long long vs_now(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
static u32 read_guest_index(const rsx_state* st, u32 k);
static void vs_attrs(const rsx_state* st)
{
    int n = 0;
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        if (!a->enabled || !a->stride) continue;
        n++;
        u32 sz = a->size ? a->size : 4; if (sz > 4) sz = 4;
        s_vs.attr[a->type & 7][sz]++;
        if (a->frequency > 1) s_vs.freq++;
    }
    s_vs.nattr[n]++;
}
static void vs_report(void)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const long long now = vs_now();
    if (!s_vs.t0) { s_vs.t0 = now; return; }
    if (now - s_vs.t0 < 5 * f.QuadPart) return;
    const double sec = (double)(now - s_vs.t0) / (double)f.QuadPart;
    fprintf(stderr, "[vtx-stats] %.1f s; indexed draws/s:", sec);
    for (int p = 0; p < 11; p++) if (s_vs.draws_idx[p]) fprintf(stderr, " prim%d=%.0f", p, s_vs.draws_idx[p] / sec);
    fprintf(stderr, "; array draws/s:");
    for (int p = 0; p < 11; p++) if (s_vs.draws_arr[p]) fprintf(stderr, " prim%d=%.0f", p, s_vs.draws_arr[p] / sec);
    fprintf(stderr, "%c", 10);
    fprintf(stderr, "[vtx-stats]   per s: index refs %.0f, distinct %.0f, index range %.0f, array verts %.0f,"
                    " conversions %.0f, vertices written %.0f; indexed upload %.1f ms/s%c",
            s_vs.refs_idx / sec, s_vs.uniq / sec, s_vs.range / sec, s_vs.refs_arr / sec,
            s_vs.conv / sec, s_vs.out / sec, 1000.0 * (double)s_vs.t_up / (double)f.QuadPart / sec, 10);
    fprintf(stderr, "[vtx-stats]   attributes (type x size, per s):");
    for (int t = 0; t < 8; t++) for (int z = 0; z < 5; z++)
        if (s_vs.attr[t][z]) fprintf(stderr, " t%dx%d=%.0f", t, z, s_vs.attr[t][z] / sec);
    fprintf(stderr, "; draws by enabled count:");
    for (int k = 0; k < 17; k++) if (s_vs.nattr[k]) fprintf(stderr, " %d:%.0f", k, s_vs.nattr[k] / sec);
    fprintf(stderr, "; freq-divided %.0f, indices >= 2^20 %.0f%c", s_vs.freq / sec, s_vs.wide / sec, 10);
    memset(&s_vs, 0, sizeof s_vs);
    s_vs.t0 = now;
}
static long long vs_begin_indexed(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!vs_on() || !st) return 0;
    vs_report();
    if (prim < 11) s_vs.draws_idx[prim]++;
    s_vs.refs_idx += count;
    vs_attrs(st);
    if (!s_vs_stamp) s_vs_stamp = (u32*)calloc(1u << 20, sizeof(u32));
    if (!s_vs_stamp) return 0;
    if (++s_vs_gen == 0) { memset(s_vs_stamp, 0, (1u << 20) * sizeof(u32)); s_vs_gen = 1; }
    u32 lo = 0xFFFFFFFFu, hi = 0, uq = 0;
    for (u32 k = 0; k < count; k++) {
        const u32 ix = read_guest_index(st, first + k);
        if (ix < lo) lo = ix;
        if (ix > hi) hi = ix;
        if (ix < (1u << 20)) { if (s_vs_stamp[ix] != s_vs_gen) { s_vs_stamp[ix] = s_vs_gen; uq++; } }
        else s_vs.wide++;
    }
    s_vs.uniq += uq;
    if (count) s_vs.range += hi - lo + 1;
    return vs_now();
}
static void vs_end(long long t0, u32 emitted)
{
    if (!t0) return;
    s_vs.t_up += vs_now() - t0;
    s_vs.out += emitted;
}
static void vs_arrays(const rsx_state* st, u32 prim, u32 count)
{
    if (!vs_on() || !st) return;
    vs_report();
    if (prim < 11) s_vs.draws_arr[prim]++;
    s_vs.refs_arr += count;
    vs_attrs(st);
}

/* Per-draw vertex-fetch context, set by vf_begin_draw at every draw entry:
 *  attr_mask -- ATTRn inputs the vertex program statically reads
 *               (rsx_vp_analyze_inputs, exact only); others take the constant
 *               register, which the program never reads.
 *  page[n]   -- attribute n's memo of its last resolved 1 MB guest page
 *               (rsx_fetch_attrib_pc). Reset per draw: the IO map may change
 *               between draws. */
/* VFActiveAttr is in rsx_vf_cache.h. s_vfc owns the draw's active list, the page memos, the vertex_data4f copy
 * (s_vfc.base) and the fast-path key (Round 52, Task 2). */
static struct {
    u32 attr_mask;
    int pos_dbg_pending;
} s_vf = { 0xFFFFu, 0 };
static RsxVfCache s_vfc;

static float s_vf_half_lut[65536];
static float s_vf_s1_lut[65536];
static float s_vf_ub_lut[256];
static int   s_vf_luts_ready = 0;

static void vf_init_luts(void)
{
    if (s_vf_luts_ready) return;
    const int s1_d3d = getenv("PS3_S1_D3D") ? 1 : 0;
    for (u32 h = 0; h < 65536u; h++) {
        u32 sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, f;
        if (exp == 0)        f = sgn << 31;
        else if (exp == 31)  f = (sgn << 31) | 0x7F800000u | (man << 13);
        else                 f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
        memcpy(&s_vf_half_lut[h], &f, 4);
        const int c = (int)(s16)(u16)h;
        s_vf_s1_lut[h] = s1_d3d ? (float)c / 32767.0f : ((float)c * 2.0f + 1.0f) / 65535.0f;
    }
    for (u32 b = 0; b < 256u; b++)
        s_vf_ub_lut[b] = (float)b / 255.0f;
    s_vf_luts_ready = 1;
}

static inline float vf_rd_bef(const u8* p)
{
    u32 w;
    memcpy(&w, p, 4);
#ifdef _MSC_VER
    w = (u32)_byteswap_ulong((unsigned long)w);
#else
    w = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
        ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
#endif
    float f;
    memcpy(&f, &w, 4);
    return f;
}

/* Input mask of the current vertex program. Memoised on the ucode bytes
 * (memcmp against the last analysed copy). VP_INMASK=0 disables. Any doubt
 * (not exact, no instructions, oversize) returns 0xFFFF: every attribute. */
static u32 vp_input_mask(const rsx_state* st)
{
    /* 4-way set-associative memo of analysed vertex programs, 1024 entries. The old single
     * entry missed whenever two programs alternated (22k-26k analyses per 5 s). Each way holds a
     * full copy of the ucode and is compared with memcmp, so a hit is exact. LRU
     * by a per-way stamp within the set. */
    enum { VIM_SETS = 256, VIM_WAYS = 4, VIM_MAX = 1024 * 16 };   /* 1024 entries */
    static int on = -1;
    /* Each way keeps a copy of up to VIM_KEEP bytes of ucode (4 MB total). Larger programs are
     * analysed on every call, as before the memo. */
    enum { VIM_KEEP = 1024 * 4 };
    static struct { u32 len, mask, stamp; } way[VIM_SETS][VIM_WAYS];
    static u8 store[VIM_SETS][VIM_WAYS][VIM_KEEP];
    static u32 clock_tick = 0;
    if (on < 0) { const char* e = getenv("VP_INMASK"); on = !(e && e[0] == '0'); }
    if (!on || !st || st->vp_ucode_bytes < 16 || st->vp_ucode_bytes > VIM_MAX)
        return 0xFFFFu;
    s_vim_calls++;
    const u32 len = st->vp_ucode_bytes;
    /* Round 45: 1-entry fast path in front of the set memo (same key contract as vp_get_vs: the same state object,
     * an unchanged vp_ucode_gen and the same byte extent). The mask does not depend on transform_program_start:
     * the analysis reads the ucode from offset 0 (as before), so no start field is needed. */
    static const rsx_state* s_vim_last_st = NULL;
    static u32 s_vim_last_gen = 0, s_vim_last_bytes = 0, s_vim_last_mask = 0;
    static int s_vim_last_valid = 0;
    if (s_vim_last_valid && st == s_vim_last_st && st->vp_ucode_gen == s_vim_last_gen && len == s_vim_last_bytes) {
        s_vim_hit++;
        return s_vim_last_mask;
    }
    u32 mask;
    if (len > VIM_KEEP) {   /* too big to memoise: analyse every time, as before the memo */
        s_vim_analyze++;
        rsx_vp_input_analysis a = {0xFFFFu, 0};
        const int ni = rsx_vp_analyze_inputs(st->vp_ucode, len, &a);
        if (ni <= 0 || !a.exact) s_vim_inexact++;
        mask = (ni > 0 && a.exact && a.input_mask) ? a.input_mask : 0xFFFFu;
    } else {
        /* Round 45: rsx_vc_hash_bytes (four-lane) replaces the byte-serial FNV loop; the murmur finaliser stays.
         * The hash only picks the set, so the returned mask is unaffected. */
        u64 h = rsx_vc_hash_bytes(st->vp_ucode, len, 1469598103934665603ull);
        h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
        const u32 set = (u32)(h & (VIM_SETS - 1));
        clock_tick++;
        int hit = -1;
        for (int w = 0; w < VIM_WAYS; w++) {
            if (way[set][w].len == len && memcmp(store[set][w], st->vp_ucode, len) == 0) { hit = w; break; }
        }
        if (hit >= 0) {
            s_vim_hit++;
            way[set][hit].stamp = clock_tick;
            mask = way[set][hit].mask;
        } else {
            s_vim_analyze++;
            rsx_vp_input_analysis a = {0xFFFFu, 0};
            const int ni = rsx_vp_analyze_inputs(st->vp_ucode, len, &a);
            if (ni <= 0 || !a.exact) s_vim_inexact++;
            mask = (ni > 0 && a.exact && a.input_mask) ? a.input_mask : 0xFFFFu;
            /* Replace the least-recently-used way of the set. */
            int victim = 0;
            for (int w = 1; w < VIM_WAYS; w++)
                if (way[set][w].stamp < way[set][victim].stamp) victim = w;
            memcpy(store[set][victim], st->vp_ucode, len);
            way[set][victim].len = len;
            way[set][victim].mask = mask;
            way[set][victim].stamp = clock_tick;
        }
    }
    s_vim_last_st = st; s_vim_last_gen = st->vp_ucode_gen;
    s_vim_last_bytes = len; s_vim_last_mask = mask; s_vim_last_valid = 1;
    return mask;
}

/* Round 30: vertex stride bucket of the current draw (from its vertex-program input mask). */
static unsigned s_vf_bkt = 2;
static void vf_begin_draw(const rsx_state* st)
{
    if (!s_vf_luts_ready) vf_init_luts();
    s_vf.attr_mask = vp_input_mask(st);
    s_vf_bkt = rsx_vtx_bucket(s_vf.attr_mask);
    s_vf.pos_dbg_pending = 1;
    if (!st) { s_vfc.nactive = 0; s_vfc.has_freq = 0; return; }
    static int nofreq = -1;
    if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
    /* Round 52: the active list, the page memos (reset per DMA map generation) and the attribute hash come from
     * the fast path when the state stamps are unchanged; see rsx_vf_cache.h. */
    const int want_hash = vdup_enabled() || vcache_enabled();
    rsx_vf_begin(&s_vfc, st, s_vf.attr_mask, nofreq, want_hash, cellGcmMapGeneration());
    if (want_hash) s_vf_state_id = s_vfc.state_hash;
}

/* Texture units the fragment program at fp_addr fetches (rsx_fp_texture_units),
 * memoised per frame like the code hash. 0xFFFF (every unit, the old loop)
 * when the mask is empty or FP_SAMPLEMASK=0. */
static u32 fp_sample_mask(u32 fp_addr)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("FP_SAMPLEMASK"); on = !(e && e[0] == '0'); }
    if (!on) return 0xFFFFu;
    extern uint8_t* vm_base;
    const u32 off = cellGcmResolveLocated((fp_addr & 3u) == 1, fp_addr & ~3u);
    static struct { u32 off, stamp, mask; } m[256];
    const u32 stamp = (u32)s_d3d.frame_count + 1u;
    const u32 hs = (off >> 4) & 255u;
    if (m[hs].stamp == stamp && m[hs].off == off) return m[hs].mask;
    u32 mk = rsx_fp_texture_units(vm_base + off, D3D12_FP_MAX_BYTES);
    if (!mk) mk = 0xFFFFu;
    m[hs].off = off; m[hs].stamp = stamp; m[hs].mask = mk;
    return mk;
}

/* Round 39: prefetch the attribute-0 vertex of index vi, when its page is already resolved in the active-attr
 * cache (so no cellGcmResolveLocated call and no fault is possible: a prefetch never faults). x86_64 only. */
static void vf_prefetch_vertex(u32 vi)
{
#if defined(__x86_64__) || defined(_M_X64)
    extern uint8_t* vm_base;
    if (!vm_base || s_vfc.nactive == 0) return;
    const VFActiveAttr* e = &s_vfc.active[0];
    if (s_vfc.has_freq && e->freq_mode != 0) return;
    const u32 off = e->off_base + vi * e->stride;
    const u32 key = ((u32)e->dma_main << 12) | (off >> 20);
    if (e->page_key != key) return;
    RSX_PF_T0((uintptr_t)vm_base + e->page_base + (off & 0xFFFFFu));
#else
    (void)vi;
#endif
}

static void read_vp_vertex(const rsx_state* state, u32 vi, VPSlot* out16)
{
    extern uint8_t* vm_base;
    const u64 _dt0 = perf_detail_on() ? vt_tsc() : 0;
    s_vtx_fills++;
    if (vdup_enabled()) vdup_note(vi);
    if (s_vs_on > 0) s_vs.conv++;
    /* Built in a local and copied out once: out16 is write-combined upload
     * memory (vp_vb). Pre-copied constant template + compact active-attribute
     * list + inlined LUT/bswap decoders eliminate ~560k cross-TU calls/frame. */
    VPSlot tmp[16];
    memcpy(tmp, s_vfc.base, sizeof(tmp));
    if (vm_base) {
        const u32 na = s_vfc.nactive;
        s_vtx_fetch += na;
        for (u32 ai = 0; ai < na; ai++) {
            VFActiveAttr* e = &s_vfc.active[ai];
            u32 ei = vi;
            if (s_vfc.has_freq && e->freq_mode != 0)   /* has_freq == 0: every freq_mode is 0 */
                ei = (e->freq_mode == 2u) ? (vi % e->freq) : (vi / e->freq);
            const u32 off = e->off_base + ei * e->stride;
            const u32 key = ((u32)e->dma_main << 12) | (off >> 20);
            u32 ea;
            if (e->page_key == key) {
                ea = e->page_base + (off & 0xFFFFFu);
            } else {
                ea = e->dma_main ? cellGcmResolveLocated(0, off)
                                 : cellGcmResolveLocated(1, off);
                e->page_key  = key;
                e->page_base = ea - (off & 0xFFFFFu);
            }
            const u8* p = vm_base + ea;
            float* dst = tmp[e->idx].v;
            const u32 n = e->size;
            switch (e->type) {
            case 2: /* CELL_GCM_VERTEX_F: float32 BE */
                for (u32 k = 0; k < n; k++) dst[k] = vf_rd_bef(p + k * 4);
                break;
            case 3: /* SF: half float BE */
                for (u32 k = 0; k < n; k++)
                    dst[k] = s_vf_half_lut[((u32)p[k * 2] << 8) | (u32)p[k * 2 + 1]];
                break;
            case 4: /* UB: u8 normalized [0,1] */
                for (u32 k = 0; k < n; k++) dst[k] = s_vf_ub_lut[p[k]];
                break;
            case 1: /* S1: s16 normalized [-1,1] */
                for (u32 k = 0; k < n; k++)
                    dst[k] = s_vf_s1_lut[((u32)p[k * 2] << 8) | (u32)p[k * 2 + 1]];
                break;
            case 5: /* S32K: s16 integer */
                for (u32 k = 0; k < n; k++)
                    dst[k] = (float)(s16)(((u32)p[k * 2] << 8) | (u32)p[k * 2 + 1]);
                break;
            case 6: /* CMP: 11-11-10 packed signed normalized BE */
                {
                    const u32 w = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
                    s32 x = (s32)(w & 0x7FFu);          if (x & 0x400) x -= 0x800;
                    s32 y = (s32)((w >> 11) & 0x7FFu); if (y & 0x400) y -= 0x800;
                    s32 z = (s32)((w >> 22) & 0x3FFu); if (z & 0x200) z -= 0x400;
                    dst[0] = (float)x * (1.0f / 1023.0f);
                    dst[1] = (float)y * (1.0f / 1023.0f);
                    dst[2] = (float)z * (1.0f / 511.0f);
                    dst[3] = 1.0f;
                }
                break;
            case 7: /* UB256: u8 unnormalized */
                for (u32 k = 0; k < n; k++) dst[k] = (float)p[k];
                break;
            default:
                for (u32 k = 0; k < n; k++) dst[k] = vf_rd_bef(p + k * 4);
                break;
            }
        }
    }
    if (s_vf.pos_dbg_pending) {
        s_vf.pos_dbg_pending = 0;
        const rsx_vertex_attrib* a = &state->vertex_attribs[0];
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        rsx_vtx_pos_dbg(state, tmp[0].v, n);
    }
    memcpy(out16, tmp, sizeof(tmp));
    if (perf_detail_on()) s_vt_dec_tsc += vt_tsc() - _dt0;
}

/* Per-draw vertex cache for the paths that expand one guest vertex into
 * several output vertices: indexed lists (shared vertices), strips and fans
 * (each vertex in up to three triangles) and indexed quads. Fetching all 16
 * attributes of a vertex costs far more than copying its 256 converted bytes,
 * and God of War HD's gameplay frames expand ~370k vertices through these
 * paths; converting each one every time it was referenced was a third of the
 * frame. Direct-mapped on the low index bits (meshes reference nearby
 * indices), and dropped at every draw because attribute state and the guest
 * arrays may change between draws. VTX_NOCACHE=1 disables it. */
#define VC_BITS 13
#define VC_N (1u << VC_BITS)
static VPSlot (*s_vc)[16];
static u32 s_vc_tag[VC_N], s_vc_gen[VC_N], s_vc_cur;

static void vc_begin_draw(void)
{
    static int on = -1;
    if (on < 0) on = getenv("VTX_NOCACHE") ? 0 : 1;
    if (!on) return;
    if (!s_vc) s_vc = malloc(sizeof(*s_vc) * VC_N);
    if (++s_vc_cur == 0) { memset(s_vc_gen, 0, sizeof s_vc_gen); s_vc_cur = 1; }
}

static void read_vp_vertex_cached(const rsx_state* state, u32 vi, VPSlot* out16)
{
    if (!s_vc || !s_vc_cur) { read_vp_vertex(state, vi, out16); return; }
    u32 h = vi & (VC_N - 1);
    s_vc_look++;
    if (s_vc_gen[h] == s_vc_cur && s_vc_tag[h] == vi) s_vc_hit++;
    else {
        read_vp_vertex(state, vi, s_vc[h]);
        s_vc_gen[h] = s_vc_cur;
        s_vc_tag[h] = vi;
    }
    memcpy(out16, s_vc[h], sizeof(VPSlot) * 16);
    /* VTX_CACHE_CHECK=1: also refetch on every lookup and count differences
     * (validation for a new title; the refetch costs what the cache saves). */
    { static int chk = -1; if (chk < 0) chk = getenv("VTX_CACHE_CHECK") ? 1 : 0;
      if (chk) { static unsigned long long hits, bad; VPSlot fresh[16];
        read_vp_vertex(state, vi, fresh); hits++;
        if (memcmp(fresh, s_vc[h], sizeof fresh)) bad++;
        if ((hits & 0xFFFFF) == 0)
            fprintf(stderr, "[vtx-cache-check] %llu lookups, %llu mismatches\n", hits, bad); } }
}

/* VTX_POS=<N>: print the first fetched position of the first N draws. A guest
 * vertex array that resolves to the wrong memory reads as garbage/denormals, and
 * that is indistinguishable from "the shader is wrong" without seeing the input. */
void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n)
{
    /* Default ON, once per fragment program (log-10): the first fetched
     * position separates a bad vertex fetch / constant load from a bad VS.
     * VTX_POS=<N> caps the programs printed; VTX_POS=0 disables (the
     * console cannot set env vars, so ON ships -- same rule as VP_ATTRS). */
    static int cap = -1;
    if (cap < 0) { const char* e = getenv("VTX_POS"); cap = e ? atoi(e) : 16; }
    if (!cap) return;
    static u32 seen_fp[32];
    static int nfp = 0, full = 0;
    static u32 last_fp = 0xFFFFFFFFu;
    const u32 fp = state->shader_program;
    /* Heuristic victims (projection replacement applied): print their first
     * positions past the general cap -- what the rewritten draws are fed. */
    { for (int i = 0; i < g_vpproj_apply_n; i++)
          if (g_vpproj_apply_fps[i] == fp) {
              if (g_vpproj_apply_pos[i] < 12) {
                  const rsx_vertex_attrib* aa = &state->vertex_attribs[0];
                  g_vpproj_apply_pos[i]++;
                  fprintf(stderr, "[VTXPOS-A] fp=0x%X a0 off=0x%X stride=%u size=%u type=%u -> (%g, %g, %g, %g)%c",
                          fp, aa->offset, aa->stride, aa->size, aa->type,
                          v[0], v[1], v[2], v[3], 10);
              }
              return;
          } }
    if (fp == last_fp || full) return;   /* hot path: one compare per vertex */
    for (int i = 0; i < nfp; i++)
        if (seen_fp[i] == fp) { last_fp = fp; return; }
    if (nfp >= 32 || nfp >= cap) { full = 1; return; }
    seen_fp[nfp++] = fp;
    last_fp = fp;
    const rsx_vertex_attrib* a = &state->vertex_attribs[0];
    fprintf(stderr, "[VTXPOS] fp=0x%X a0 off=0x%X stride=%u size=%u type=%u -> (%g, %g, %g, %g)\n",
            fp, a->offset, a->stride, a->size, a->type,
            v[0], v[1], v[2], v[3]);   /* all four: masking by `size` hid whether w survived */
}

static void vp_attrs_dbg(const rsx_state* state)
{
    /* Default ON (the PERF lesson): the console cannot set env vars, and the
     * vertex layouts the real draws use are the first thing a broken mesh
     * needs -- the fixed first-five printf at set_vertex_attribs is consumed
     * by boot-time setup. VP_ATTRS=0 restores the old behaviour. Deduped by
     * layout signature below, so the cost is a handful of lines per run. */
    { static int on = -1;
      if (on < 0) { const char* e = getenv("VP_ATTRS"); on = e ? atoi(e) : 1; }
      if (!on) return; }
    /* VP_ATTRS_FP=<hex shader_program>: dump only the draws that use one
     * fragment program. Without it the first six draws are whatever the frame
     * happens to start with, which is never the mesh being investigated. */
    { static const char* e = (const char*)1; static u32 want = 0;
      if (e == (const char*)1) { e = getenv("VP_ATTRS_FP");
          want = e ? (u32)strtoul(e, NULL, 0) : 0; }
      if (want && (!state || state->shader_program != want)) return; }
    /* Dedupe by the set of enabled attributes rather than printing the first
     * few draws: one fragment program can be used by meshes with different
     * vertex layouts, and a mesh missing an attribute takes the constant
     * register instead -- which is exactly the case worth seeing. */
    { u32 mask = 0;
      for (int i = 0; i < 16; i++) if (state->vertex_attribs[i].enabled) mask |= 1u << i;
      /* Signature, not just the mask: two meshes can enable the same slots
       * with different strides/offsets, and a wrong stride is exactly what
       * explodes a mesh. */
      mask ^= state->vertex_attribs[0].stride * 0x9E3779B1u;
      mask ^= (u32)state->vertex_attribs[0].offset << 16;
      /* Per-fp too: the vertex arena reuses addresses across scenes, so an
       * offset-only key deduped away every layout after the menus (log-9:
       * nothing printed for the character maker or gameplay). */
      mask ^= state->shader_program * 0x85EBCA6Bu;
      static u32 seen[24]; static int ns = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == mask) return;
      if (ns >= 24) return;
      seen[ns++] = mask; }
    fprintf(stderr, "[VPATTR] --- fp=0x%X ---%c", state->shader_program, 10);
    fprintf(stderr, "[VPATTR] divider_op=0x%08X\n", state->frequency_divider_op);
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &state->vertex_attribs[i];
        if (a->enabled) fprintf(stderr, "[VPATTR] a%d off=0x%X stride=%u size=%u type=%u freq=%u fmt=0x%08X\n",
                                i, a->offset, a->stride, a->size, a->type, a->frequency, a->format);
    }
    /* VP_ATTRS_DUMP=<attr>:<n>: read n entries of that attribute straight out of
     * guest memory. Answers "did the guest write these values, or did our fetch
     * mangle them" without inferring it from the rendered image. */
    { const char* e = getenv("VP_ATTRS_DUMP"); if (!e) return;
      int ai = 0, cnt = 8; sscanf(e, "%d:%d", &ai, &cnt);
      const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
      if (!a->enabled || !a->stride) return;
      extern uint8_t* vm_base;
      extern u32 cellGcmResolveLocated(int, u32);
      u32 nbad = 0, nzero = 0;
      for (int v = 0; v < cnt; v++) {
          u32 aoff = (a->offset & 0x7FFFFFFFu) + (u32)v * a->stride;
          const u8* q = vm_base + ((a->offset & 0x80000000u)
                        ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
          /* Also read the same offset through the OTHER context-DMA. An array
           * the guest put in main memory but whose offset we resolve as LOCAL
           * reads as untouched VRAM, i.e. all zeros -- indistinguishable from
           * "the producer never ran". */
          if (v == 0) {
              u32 la = cellGcmResolveLocated(1, aoff), ma = cellGcmResolveLocated(0, aoff);
              const u8* lp = vm_base + la; const u8* mp = vm_base + ma;
              const u8* rp = vm_base + (a->offset & 0x7FFFFFFFu);   /* raw, unresolved */
              fprintf(stderr, "[VPDUMP] a%d off=0x%X  LOCAL@0x%X=(%g,%g,%g)  MAIN@0x%X=(%g,%g,%g)"
                              "  RAW@0x%X=(%g,%g,%g)%c",
                      ai, aoff, la, rsx_rd_bef(lp), rsx_rd_bef(lp+4), rsx_rd_bef(lp+8),
                      ma, rsx_rd_bef(mp), rsx_rd_bef(mp+4), rsx_rd_bef(mp+8),
                      (a->offset & 0x7FFFFFFFu), rsx_rd_bef(rp), rsx_rd_bef(rp+4), rsx_rd_bef(rp+8), 10);
          }
          u32 nc = a->size ? a->size : 3; if (nc > 3) nc = 3;
          float f[3] = {0,0,0};
          for (u32 k = 0; k < nc; k++) f[k] = rsx_rd_bef(q + k * 4);
          if (v < 12)
              fprintf(stderr, "[VPDUMP] a%d[%d] = (%g, %g, %g)%c", ai, v, f[0], f[1], f[2], 10);
          int allz = 1; for (u32 k = 0; k < nc; k++) if (f[k] != 0.f) allz = 0;
          if (allz) nzero++;
          else if (f[2] < -0.9f && f[0] > -0.1f && f[0] < 0.1f) nbad++;
      }
      fprintf(stderr, "[VPDUMP] a%d over %d verts: %u zero, %u near (0,0,-1)%c",
              ai, cnt, nzero, nbad, 10);
      /* How many entries differ from the first? An all-identical position array
       * is a degenerate mesh: it rasterizes nothing, which looks the same as
       * "the draw never happened". */
      { float f0[3]; u32 o0 = (a->offset & 0x7FFFFFFFu);
        const u8* q0 = vm_base + ((a->offset & 0x80000000u)
                       ? cellGcmResolveLocated(0, o0) : cellGcmResolveLocated(1, o0));
        for (int k = 0; k < 3; k++) f0[k] = rsx_rd_bef(q0 + k * 4);
        u32 diff = 0;
        for (int v = 1; v < cnt; v++) {
            u32 ao = o0 + (u32)v * a->stride;
            const u8* q = vm_base + ((a->offset & 0x80000000u)
                          ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
            for (int k = 0; k < 3; k++)
                if (rsx_rd_bef(q + k * 4) != f0[k]) { diff++; break; }
        }
        fprintf(stderr, "[VPDUMP] a%d: %u/%d entries differ from entry 0 (%g,%g,%g)%c",
                ai, diff, cnt, f0[0], f0[1], f0[2], 10);
        /* Extent: an isosurface with little fluid is a speck, and a speck that
         * rasterizes nothing is correct, not a bug. */
        { float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (f < lo[k]) lo[k] = f; if (f > hi[k]) hi[k] = f; } }
          u32 nnan = 0, nfin = 0;
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              int bad = 0;
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (!(f == f) || f > 1e30f || f < -1e30f) bad = 1; }
              if (bad) nnan++; else nfin++;
          }
          fprintf(stderr, "[VPDUMP] a%d extent x[%g..%g] y[%g..%g] z[%g..%g]"
                          "  finite=%u nan/inf=%u%c",
                  ai, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], nfin, nnan, 10); } } }
}

/* [GUEST-PROF] vertex expansion, measured where every upload_* is dispatched
 * (record time, guest thread). Covers all primitive paths, indexed and not. */
static double gp_now(void) { return perf_detail_on() ? perf_now() : 0.0; }
static void gp_vtx_add(double t0) { if (t0 > 0.0) { const double _d = perf_now() - t0; g_gp_vtx += _d; cellGcm_gpx_nested_add(_d); } }

/* Round 30: bucket of the last quad upload that emitted vertices (the record reads it). */
static unsigned s_quad_bkt = 2;
static u32 upload_quads_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 quads = count / 4;
    s_quad_bkt = 2;
    const u32 S = rsx_vtx_stride(s_vf_bkt);   /* Round 30: compact stride */
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / S;
    if (quads * 6 > maxv) { s_drop_draws++; vbfull_warn(quads * 6, maxv); quads = maxv / 6; }
    u8* out = (u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset;
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, first + q*4 + k, c[k]);
        /* quad -> two triangles (perimeter winding) */
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { memcpy(out + (size_t)o * S, c[idx[t]], S); o++; }
        if (env_on("VTX_DUMP", &s_env_vtx_dump)) { static int _n=0; if (PS3_LOG_FIRST(_n, 4)) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) { for (u32 k = 0; k < 4; k++)
                fprintf(f, "q%02d v%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", _n, k,
                    c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                    c[k][8].v[0],c[k][8].v[1]);
              fclose(f); } } }
    }
    /* Round 30: the offset stays a multiple of 256 (every stride divides it), so the next draw starts aligned. */
    BK->vp_vb_offset = (u32)rsx_vtx_align_up(BK->vp_vb_offset + (u64)o * S, RSX_VTX_BASE_STRIDE);
    s_quad_bkt = s_vf_bkt;
    return o;
}

/* Straight triangle-list upload through the VP path (gcm/cube's cube draws
 * TRIANGLES, prim 5 -- no expansion needed). */
/* ---------------------------------------------------------------------------
 * DES_VCACHE: converted-draw vertex cache (default ON under PS3RECOMP_UWP,
 * DES_VCACHE=0 = off, DES_VCACHE_MB = CPU budget, default 96).
 *
 * A draw's converted output is a pure function of: the attribute setup
 * (s_vf_state_id), the vertex indices it reads (first/count, or the restart-
 * aware index sequence for indexed draws) and the guest bytes those vertices
 * occupy. A hit re-resolves each attribute's base address, checks the guest
 * bytes and then copies the stored VPSlot run straight into vp_vb.
 *
 * Verification: sampled only. Every hit (and every store) hashes 8 sampled
 * vertices of each attribute, nb bytes each, and nothing else: a draw's span
 * is never hashed end to end, so a large static mesh costs ~8 windows per
 * attribute. A guest write that changes only unsampled bytes is NOT seen
 * (the accepted cost of sampling, approved). Sampled verification is what
 * catches animated/skinned vertices that moved. Table: VC_TABLE slots in
 * sets of VC_WAYS (4-way associative). Frequency-divided attributes and runs
 * over VC_MAX_VERTS are never cached.
 * -----------------------------------------------------------------------*/
extern uint8_t* vm_base;
#define VC_MAX_VERTS  16384u
#define VC_MAX_SPAN   (1u << 20)
#define VC_TABLE      32768u
#define VC_SAMPLES    4u   /* Round 31: vmin, 1/3, 2/3, vmax (was 8): half the span-hash guest reads */
#define VC_WAYS       4u
/* Indexed-list runs (kind 1) are not cached: their hit would have to copy out of
 * the write-combined arena. Zero-copy binding is only wired for kinds 0, 2, 3. */
#define VC_KIND1_CACHE 0
#define VC_VERT_BYTES ((u64)sizeof(VPSlot) * 16u)

typedef struct {
    int     used;
    u64     st, ix;                 /* attribute-state hash, index-sequence hash */
    u32     kind, first, count;     /* kind 0 = non-indexed, 1 = indexed */
    u32     kept, cuts;             /* vertices stored, restart cuts */
    u32     vmin, vmax;
    u32     n_attr;
    u64     a_ea[16];               /* guest base of each active attribute at vmin */
    u32     a_stride[16], a_bytes[16];
    u32     samp_v[VC_SAMPLES];
    u64     sample_hash;
    u32     hits, last_frame;
    u64     bytes;
    u32     vb_off;                 /* arena: first VP vertex (256 B) of the kept run */
    u32     ib_off;                 /* arena: first index of the icount slot indices */
    u32     icount;
    u32     dynamic;                /* 1 = guest bytes changed in place: tombstone, 0 arena bytes */
    /* Task 1b: the DMA mapping generation the resolved a_ea[] were computed
     * under, and the attribute inputs that feed the resolve. */
    u32     map_gen;
    u32     a_off[16], a_loc[16];
    /* Raw-key strips (kind 3): the rsx_strip_run carried OUT of this chunk, so a
     * hit can continue the next chunk exactly as the expansion would have. */
    u32     run_open, run_seg, run_last0, run_last1, run_apex;
    /* Task 3: staggered verification. stable counts the distinct frames a full
     * check has passed; from 4 on, the sampled hash runs on 1 frame in 8. Reset
     * to 0 by vc_store (the entry is rebuilt). chk_frame = last frame counted. */
    u8      stable;
    u32     chk_frame;
    u32     verified_epoch;   /* Round 38 VC_SKIPHASH: sync epoch of the last content-hash pass */
} VCEntry;

static VCEntry* s_vct;
/* Round 52: one 32-byte tag per s_vct entry. Allocated, updated and cleared with s_vct: only the helpers in
 * rsx_vc_tag.h change it (vc_store, vc_free_entry, the tombstone in vc_lookup_impl). The probe reads tags. */
static VCTag*  s_vct_tags;
/* Round 55 (Task 3): one 32-byte hot record per s_vct entry (rsx_vc_tag.h). Allocated, updated and cleared with
 * s_vct at every mutation site: vc_store, vc_free_entry, the dynamic tombstone, and the full hit in vc_lookup_impl. */
static VCHitHot* s_vct_hot;
typedef char vctag_ways_match[(VCTAG_WAYS == VC_WAYS) ? 1 : -1];
static VPSlot*  s_vc_stage;         /* miss path converts here, then copies out */
static u32*     s_vc_istage;        /* indexed miss: slot indices, copied to vp_ib after */

/* Round 30: four-lane hash (rsx_vc_hash.h). Calls of 1 KB and more (index bytes) are timed for
 * [VTX-SPLIT] under perf_on(); the small attribute spans are timed as a whole by vc_span_hash. */
static u64 vc_hash_bytes(const u8* p, u64 n, u64 h)
{
    if (n < 1024 || !perf_detail_on()) return rsx_vc_hash_bytes(p, n, h);
    const u64 t0 = vt_tsc();
    const u64 r = rsx_vc_hash_bytes(p, n, h);
    s_vt_hash_tsc += vt_tsc() - t0;
    return r;
}

static u32 vc_attr_bytes(const VFActiveAttr* A)
{
    switch (A->type) {
    case 2: return 4u * A->size;     /* float32 */
    case 3: case 1: case 5: return 2u * A->size;  /* half, s1, s32k */
    case 4: return A->size;          /* ub */
    case 6: return 4u;               /* cmp 11-11-10 */
    default: return 16u;
    }
}

/* Base guest address of an attribute at vertex vmin, or 0 when the span
 * [vmin, vmax] is not one linear guest range. Every 1 MB page boundary the
 * span crosses must continue linearly. (The earlier check rejected any span
 * that crossed a page, even a contiguous one, which is common for vertex
 * buffers.) */
static int vc_resolve_span(const VFActiveAttr* A, u32 vmin, u32 vmax, u64* ea_out)
{
    const u32 off_lo = A->off_base + vmin * A->stride;
    const u32 off_hi = A->off_base + vmax * A->stride;
    const u32 loc = A->dma_main ? 0u : 1u;
    const u32 ea_lo = cellGcmResolveLocated((int)loc, off_lo);
    if (vmax != vmin) {
        const u32 ea_hi = cellGcmResolveLocated((int)loc, off_hi);
        if (ea_hi - ea_lo != off_hi - off_lo) return 0;
        for (u32 pg = (off_lo >> 20) + 1u; pg <= (off_hi >> 20); pg++) {
            const u32 b = pg << 20;
            if (cellGcmResolveLocated((int)loc, b) - ea_lo != b - off_lo) return 0;
        }
    }
    *ea_out = (u64)ea_lo;
    return 1;
}

/* Sampled attribute windows only (VC_SAMPLES vertices x nb bytes per
 * attribute). The span itself is never hashed. */
static u64 vc_span_hash(const VCEntry* e)
{
    const u64 _sh0 = perf_detail_on() ? vt_tsc() : 0;
    u64 h = 1469598103934665603ull;
    for (u32 a = 0; a < e->n_attr; a++) {
        const u64 ea = e->a_ea[a];
        const u32 stride = e->a_stride[a], nb = e->a_bytes[a];
        for (u32 j = 0; j < VC_SAMPLES; j++) {
            const u64 p = ea + (u64)(e->samp_v[j] - e->vmin) * stride;
            /* Raw: the span is timed as a whole. Round 33: 4/8/12/16-byte windows take the inline path (same value). */
            h = (nb == 4u || nb == 8u || nb == 12u || nb == 16u)
                ? rsx_vc_hash_small(vm_base + p, nb, h)
                : rsx_vc_hash_bytes(vm_base + p, nb, h);
        }
    }
    if (perf_detail_on()) s_vt_hash_tsc += vt_tsc() - _sh0;
    return h;
}

/* DES_VCACHE_STAGGER=1 opts in on desktop (OFF by default there). Round 55: ON by default on
 * PS3RECOMP_UWP; DES_VCACHE_STAGGER=0 turns it off. Staggering skipped the content hash on 7 of 8 frames for meshes
 * that had sat still for 4 frames; a mesh that moved after that stood still for
 * up to 7 frames -- visible as multi-frame stutter on characters and NPCs.
 * Non-indexed draws (kind 0) are never staggered, even when this is on. */
static int vc_stagger_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DES_VCACHE_STAGGER");
        /* Round 55 (Task 2): on by default on PS3RECOMP_UWP (Series S: vc_hash -62% at 3,104 draws, zero visual glitches,
         * min active FPS 46.4). DES_VCACHE_STAGGER=0 turns it off. Desktop stays opt-in (DES_VCACHE_STAGGER=1). */
#ifdef PS3RECOMP_UWP
        on = (e && e[0] == '0') ? 0 : 1;
#else
        on = (e && e[0] == '1') ? 1 : 0;
#endif
    }
    return on;
}

/* Round 54 (TASK 4A): the stagger mask for stable entries (rsx_vc_stagger_skip). Default 15: one full check in 16
 * frames from stable 8 on. DES_VC_STAGGER_MASK=7 restores one in 8; 0 disables staggering. Read once and cached. */
static u32 vc_stagger_mask(void)
{
    static long long m = -1;
    if (m < 0) {
        const char* e = getenv("DES_VC_STAGGER_MASK");
        unsigned long v = (e && *e) ? strtoul(e, NULL, 0) : 15ul;
        m = v > 0xFFFFul ? 0xFFFFll : (long long)v;
    }
    return (u32)m;
}

/* Round 55 (Task 3): DES_VC_HOT_SKIP (default 1). 0 forces every hit through the full VCEntry path (A/B). The hot
 * records are kept in sync either way; only the fast hit is switched. Read once and cached. */
static int vc_hot_skip_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("DES_VC_HOT_SKIP");
        on = (e && e[0] == '0') ? 0 : 1;
    }
    return on;
}

/* Round 38 VC_SKIPHASH: fold any vertex-cache invalidate since the last lookup into the sync epoch. Polled,
 * not hooked, so the dispatch path is unchanged: a lookup after an invalidate sees the new epoch before it
 * compares anything. */
static void vc_sync_poll(void)
{
    const u32 seq = g_rsx_vtx_invalidate_seq;
    if (seq != s_vc_inval_seen) {
        s_vc_inval_seen = seq;
        s_vc_sync_epoch = rsx_vc_epoch_next(s_vc_sync_epoch);
    }
}

/* skip_hash: the map-generation and attribute checks run as usual; only the
 * sample content hash is left out (staggered frames of a stable entry). */
static int vc_check(VCEntry* e, int skip_hash)
{
    if (e->n_attr != s_vfc.nactive) return 0;
    /* The resolve is a pure function of (loc, off_base, stride, vmin, vmax) and
     * the DMA tables. When the table generation is unchanged and the attribute
     * inputs match the ones stored, the stored a_ea[] is still the answer. */
    /* Round 54 (TASK 4B): vf_begin_draw has read the generation for this draw (s_vfc.map_gen, set by rsx_vf_begin).
     * Nothing between that call and this one changes the GCM IO map on the draw thread (the backend makes no GCM
     * mutator calls, and vs_arrays only reads the attribute state), so the stored value is the current one. */
    const u32 gen = s_vfc.map_ok ? s_vfc.map_gen : cellGcmMapGeneration();
    const int same_map = (e->map_gen == gen);
    for (u32 a = 0; a < e->n_attr; a++) {
        const VFActiveAttr* A = &s_vfc.active[a];
        const u32 loc = A->dma_main ? 0u : 1u;
        if (same_map && A->stride == e->a_stride[a] && A->off_base == e->a_off[a]
            && loc == e->a_loc[a])
            continue;
        u64 ea = 0;
        if (A->stride != e->a_stride[a] || !vc_resolve_span(A, e->vmin, e->vmax, &ea)
            || ea != e->a_ea[a])
            return 0;
    }
    if (!same_map) e->map_gen = gen;   /* every attribute re-resolved to the stored address */
    if (!skip_hash && !(vc_skiphash_on() && rsx_vc_epoch_verified(e->verified_epoch, s_vc_sync_epoch))) {
        if (vc_span_hash(e) != e->sample_hash) return 0;
        e->verified_epoch = s_vc_sync_epoch;
    }
    return 1;
}

static void vc_free_entry(VCEntry* e)
{
    if (e->used) s_dvc_bytes -= e->bytes;
    memset(e, 0, sizeof *e);
    if (s_vct_tags) vc_tag_clear(&s_vct_tags[e - s_vct]);
    if (s_vct_hot) vc_hot_clear(&s_vct_hot[e - s_vct]);
}

/* First way of the VC_WAYS-entry set this key maps to. */
static u32 vc_slot(int kind, u64 st, u64 ix, u32 first, u32 count)
{
    u64 h = st ^ (ix * 0x9E3779B97F4A7C15ull) ^ (((u64)first << 32) | count) ^ (u64)kind;
    h ^= h >> 29; h *= 0xBF58476D1CE4E5B9ull; h ^= h >> 32;
    return (u32)(h & (VC_TABLE - 1)) & ~(VC_WAYS - 1u);
}

/* Eligibility for this draw. */
static int vc_eligible(u32 n)
{
    return vcache_enabled() && vm_base && !s_vfc.has_freq && s_vfc.nactive > 0
        && n > 0 && n <= VC_MAX_VERTS;
}

/* Restart-aware index-sequence key for an indexed draw. */
static u64 vc_mix(u64 h, u64 v)
{
    h ^= v; h *= 1099511628211ull;
    return h;
}

static u64 vc_index_key(const u32* seq, int rst, u32 restart_index, u32 in_count)
{
    u64 h = 1469598103934665603ull;
    h = vc_mix(h, (u64)(rst ? 1u : 0u));
    h = vc_mix(h, restart_index);
    h = vc_mix(h, in_count);
    for (u32 k = 0; k < in_count; k++) h = vc_mix(h, seq[k]);
    return h;
}

/* Kind-3 key for an indexed strip/fan, taken BEFORE expansion: the materialized
 * index sequence plus everything the expansion reads (restart config, the output
 * cap, fan/strip, and the carry-in run). Same inputs give the same corners. */
#define VC_RAW_ST_XOR 0x5A17C0DE00000000ull   /* raw-key domain: never aliases expanded keys */
static u64 vc_raw_strip_key(const u32* seq, u32 n, int rst, u32 restart_index,
                            int fan, const rsx_strip_run* run)
{
    /* No output cap in the key: vp_vb's remaining space changes every draw.
     * A stored entry is only ever the untruncated expansion (see the store
     * gate in strip_ix_emit), and a hit is taken only when its corner count fits
     * the current cap, so the replay equals a fresh expansion under any cap. */
    u64 h = 1469598103934665603ull;
    h = vc_mix(h, (u64)(rst ? 1u : 0u));
    h = vc_mix(h, restart_index);
    h = vc_mix(h, (u64)(fan ? 1u : 0u));
    h = vc_mix(h, (u64)(run->open ? 1u : 0u));
    h = vc_mix(h, run->seg_len);
    h = vc_mix(h, run->last0);
    h = vc_mix(h, run->last1);
    h = vc_mix(h, run->apex);
    h = vc_mix(h, n);
    /* Task 3: the index words go through the 8-byte FNV loop used for vertex
     * spans (vc_hash_bytes), not one vc_mix per index. Same fields in, same key
     * out for a given input; the key is still a 64-bit hash of the same bytes. */
    h = vc_hash_bytes((const u8*)seq, (u64)n * sizeof(u32), h);
    return h;
}

/* Heap staging for a miss. Upload memory is write-combined: it is written
 * once from here, never read back. */
static int vc_stage_ready(void)
{
    if (!s_vc_stage) s_vc_stage = (VPSlot*)malloc((size_t)VC_MAX_VERTS * VC_VERT_BYTES);
    if (!s_vc_istage) s_vc_istage = (u32*)malloc((size_t)VC_MAX_VERTS * sizeof(u32));
    return s_vc_stage && s_vc_istage;
}

/* The entry vc_store just wrote for this key (no verification: the bytes were
 * written moments ago). */
static VCEntry* vc_find_fresh(int kind, u64 st, u64 ix, u32 first, u32 count)
{
    if (!s_vct_tags) return NULL;
    const u32 base = vc_slot(kind, st, ix, first, count);
    const int w = vc_tag_probe(&s_vct_tags[base], (u32)kind, st, ix, first, count);
    return w < 0 ? NULL : &s_vct[base + (u32)w];
}

/* Verified entry for (kind, st, ix, first, count), or NULL: any way of the set
 * may hold the key. A stale entry is freed here. */
/* Round 31: DES_VCACHE_FULL_HASH=1 keys index buffers with the full byte loop (default: sampled). */
static int vc_full_hash_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_VCACHE_FULL_HASH"); v = (e && e[0] == '1') ? 1 : 0; }
    return v;
}

static VCEntry* vc_lookup_impl(int kind, u64 st, u64 ix, u32 first, u32 count);
/* Round 56: vc_lookup (the VCEntry* wrapper) had no callers left once the k3 lookups moved to vc_lookup_hit. */

static VCEntry* vc_lookup_impl(int kind, u64 st, u64 ix, u32 first, u32 count)
{
    vc_sync_poll();
    if (!s_vct_tags) return NULL;
    /* Round 52: the probe reads the 32-byte tags only. The 528-byte entry is dereferenced on a tag match. */
    const u32 base = vc_slot(kind, st, ix, first, count);
    const int w = vc_tag_probe(&s_vct_tags[base], (u32)kind, st, ix, first, count);
    if (w < 0) return NULL;
    const u32 idx = base + (u32)w;
    VCTag* tag = &s_vct_tags[idx];
    /* Tombstone (known mutable): no hash, no arena lookup. */
    if (tag->dynamic) return NULL;
    {
        VCEntry* e = &s_vct[idx];
        /* Task 3: a stable entry (passed 4+ full checks) is content-verified on
         * 1 frame in 8, staggered by slot index. The map-generation and
         * attribute checks still run on every hit. */
        const int stag = vc_stagger_on() &&
                         rsx_vc_stagger_skip((u32)kind, e->stable, (u32)(e - s_vct), s_vc_frame, vc_stagger_mask());
        if (!vc_check(e, stag)) {
            /* Guest bytes changed in place: dynamic/skinned. Keep the key as a
             * 0-byte tombstone so vc_store does not re-reserve arena space. */
            if (e->used) s_dvc_bytes -= e->bytes;
            e->bytes = 0;
            e->dynamic = 1;
            vc_tag_mark_dynamic(tag);
            vc_hot_clear(&s_vct_hot[idx]);
            s_dvc_dyn++;
            return NULL;
        }
        if (!stag && e->chk_frame != s_vc_frame) {   /* a full check, once per frame */
            e->chk_frame = s_vc_frame;
            if (e->stable < 255) e->stable++;
        }
        e->hits++;
        e->last_frame = s_vc_frame;
        /* Round 55: the hot record mirrors the fields a fast hit reads; the full path refreshes them here. */
        s_vct_hot[idx].map_gen = e->map_gen;
        s_vct_hot[idx].stable = (uint8_t)e->stable;
        s_vct_hot[idx].last_frame = s_vc_frame;
        if (e->bytes) vc_touch_slab(e->vb_off);   /* this frame reads the slab (Round 26) */
        return e;
    }
}

/* ---- VCACHE arena slabs (Round 26) -------------------------------------------------------
 * The arena is VC_SLABS equal slabs. An entry lives wholly inside one slab (its VB and its
 * IB), so a slab is the unit of reuse. Each slab keeps the job seq that last referenced it
 * (a store or a hit). A full slab advances to the next one; that slab is reused only after
 * its last job has completed on the CPU and the GPU (bounded wait, gpu_wait_parity), and only
 * the entries inside it are evicted. Nothing else is drained or cleared. A slab that the frame
 * being recorded already uses is never recycled: the store is refused instead, so the producer
 * can never wait on itself. */

/* The job being recorded: the producer's next seq (rt_submit increments s_rt_seq). */
static inline u64 vc_cur_job(void) { return s_rt_seq + 1u; }

static void vc_touch_slab(u32 vb_off)
{
    if (vc_slab_vb_cap) vc_slab_seq[vb_off / vc_slab_vb_cap] = vc_cur_job();
}

/* Make slab `nxt` safe to rewrite: its last job is complete on the CPU (rp_submit keeps the
 * render thread at most one job behind) and on the GPU (its bank fence). 1 = safe. */
static int vc_slab_wait(u64 job)
{
    if (s_rp.threaded) {
        rp_lock(&s_rp);
        while (s_rp.done < job) rp_wait(&s_rp, 1);
        rp_unlock(&s_rp);
    } else if (s_rp.done < job) {
        return 0;
    }
    /* The fence of that job's bank (bank of job j is (j-1) % NBANK). gpu_wait_parity is the
     * bounded wait the producer already uses for bank reuse. */
    const u64 before = (u64)s_gpu_par_waits;
    gpu_wait_parity((unsigned)((job - 1u) % NBANK), NULL);
    if ((u64)s_gpu_par_waits != before) InterlockedIncrement64(&s_vc_slab_waits);
    return 1;
}

/* Advance to the next slab and evict only its entries. 0 = refused (the frame uses it). */
static int vc_slab_advance(void)
{
    u64 last = 0;
    const int nxt = vc_slab_next(vc_slab_seq, VC_SLABS, vc_slab_cur, vc_cur_job(), &last);
    if (nxt < 0) return 0;                     /* this frame already reads the slab */
    if (last && !vc_slab_wait(last)) return 0;
    if (s_vct) {
        for (u32 i = 0; i < VC_TABLE; i++) {
            if (!s_vct_tags[i].used) continue;   /* Round 52: the tag says whether the entry is live */
            VCEntry* e = &s_vct[i];
            if (vc_slab_owns(e->vb_off, vc_slab_vb_cap, (u32)nxt)) vc_free_entry(e);
        }
    }
    vc_slab_cur = (u32)nxt; vc_slab_vb_used = 0; vc_slab_ib_used = 0;
    s_vc_wraps++;
    return 1;
}

/* Bump-allocate in the current slab. An entry larger than a slab is refused. */
static int vc_arena_reserve(u32 nv, u32 ni, u32* vb_off, u32* ib_off)
{
    if (!vc_vb_arena_mapped || !vc_ib_arena_mapped || !vc_slab_vb_cap) return 0;
    if (!vc_slab_fits(nv, ni, vc_slab_vb_cap, vc_slab_ib_cap, vc_slab_vb_used, vc_slab_ib_used)) {
        if (nv > vc_slab_vb_cap || ni > vc_slab_ib_cap) return 0;   /* never fits a slab */
        if (!vc_slab_advance()) { vc_slab_full_pending = 1; return 0; }   /* every slab read this frame */
    }
    *vb_off = vc_slab_cur * vc_slab_vb_cap + vc_slab_vb_used;
    *ib_off = vc_slab_cur * vc_slab_ib_cap + vc_slab_ib_used;
    vc_slab_vb_used += nv; vc_slab_ib_used += ni;
    vc_touch_slab(*vb_off);
    return 1;
}

/* Store a freshly converted run. src and idx are heap memory. The table is
 * allocated on the first store. Way choice: the same key, else an empty way,
 * else the way with the oldest last_frame (counted as an eviction). */
/* Round 55 (Task 3): what a hit consumer needs from an entry: the arena offsets and the counts. */
static int vc_lookup_hit_impl(int kind, u64 st, u64 ix, u32 first, u32 count, VCHit* out)
{
    vc_sync_poll();
    if (!s_vct_tags) return 0;
    const u32 base = vc_slot(kind, st, ix, first, count);
    const int w = vc_tag_probe(&s_vct_tags[base], (u32)kind, st, ix, first, count);
    if (w < 0) return 0;
    const u32 idx = base + (u32)w;
    if (s_vct_tags[idx].dynamic) return 0;
    /* The hot record is the L3-resident copy of what a staggered hit reads. Same stagger and generation decisions as
     * vc_check, so a fast hit gives the answer the full path would. The cold entry is not touched. */
    const VCHitHot* hot = &s_vct_hot[idx];
    const int stag = vc_stagger_on() &&
                     rsx_vc_stagger_skip((u32)kind, hot->stable, idx, s_vc_frame, vc_stagger_mask());
    const u32 gen = s_vfc.map_ok ? s_vfc.map_gen : cellGcmMapGeneration();
    if (vc_hot_skip_on() && vc_hot_can_fast_hit(hot, stag, gen, s_vfc.nactive)) {
        s_vct_hot[idx].last_frame = s_vc_frame;
        if (hot->has_bytes) vc_touch_slab(hot->vb_off);   /* this frame reads the slab (Round 26) */
        out->vb_off = hot->vb_off; out->ib_off = hot->ib_off;
        out->icount = hot->icount; out->kept = hot->kept;
        out->run_open = hot->run_open; out->run_seg = hot->run_seg;
        out->run_last0 = hot->run_last0; out->run_last1 = hot->run_last1; out->run_apex = hot->run_apex;
        return 1;
    }
    /* Exact path: the full check, with the hot record refreshed by vc_lookup_impl. */
    const VCEntry* e = vc_lookup_impl(kind, st, ix, first, count);
    if (!e) return 0;
    out->vb_off = e->vb_off; out->ib_off = e->ib_off;
    out->icount = e->icount; out->kept = e->kept;
    out->run_open = e->run_open; out->run_seg = e->run_seg;
    out->run_last0 = e->run_last0; out->run_last1 = e->run_last1; out->run_apex = e->run_apex;
    return 1;
}

static int vc_lookup_hit(int kind, u64 st, u64 ix, u32 first, u32 count, VCHit* out)
{
    if (!perf_detail_on()) return vc_lookup_hit_impl(kind, st, ix, first, count, out);
    const u64 t0 = vt_tsc(), h0 = s_vt_hash_tsc;
    const int r = vc_lookup_hit_impl(kind, st, ix, first, count, out);
    const u64 w = vt_tsc() - t0, hh = s_vt_hash_tsc - h0;
    s_vt_check_tsc += w > hh ? w - hh : 0;
    return r;
}

static void vc_store(int kind, u64 st, u64 ix, u32 first, u32 count,
                     u32 vmin, u32 vmax, const VPSlot* src, u32 kept, u32 cuts,
                     const u32* idx, u32 icount)
{
    if (!s_vct) {
        s_vct = (VCEntry*)calloc(VC_TABLE, sizeof(VCEntry));
        if (!s_vct) { s_dvc_rej_mem++; return; }
        s_vct_tags = (VCTag*)calloc(VC_TABLE, sizeof(VCTag));
        if (!s_vct_tags) { free(s_vct); s_vct = NULL; s_dvc_rej_mem++; return; }
        s_vct_hot = (VCHitHot*)calloc(VC_TABLE, sizeof(VCHitHot));
        if (!s_vct_hot) { free(s_vct_tags); s_vct_tags = NULL; free(s_vct); s_vct = NULL; s_dvc_rej_mem++; return; }
    }
    if (kept == 0 || kept > VC_MAX_VERTS || vmax < vmin) return;
    if (vmax - vmin + 1u > VC_MAX_SPAN) { s_dvc_rej_span++; return; }
    VCEntry tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.n_attr = s_vfc.nactive;
    tmp.map_gen = cellGcmMapGeneration();   /* read before the resolve below */
    for (u32 a = 0; a < tmp.n_attr; a++) {
        const VFActiveAttr* A = &s_vfc.active[a];
        if (!vc_resolve_span(A, vmin, vmax, &tmp.a_ea[a])) { s_dvc_rej_span++; return; }
        tmp.a_stride[a] = A->stride;
        tmp.a_bytes[a] = vc_attr_bytes(A);
        tmp.a_off[a] = A->off_base;
        tmp.a_loc[a] = A->dma_main ? 0u : 1u;
    }
    for (u32 j = 0; j < VC_SAMPLES; j++)
        tmp.samp_v[j] = vmin + (u32)(((u64)(vmax - vmin) * j) / (VC_SAMPLES - 1));
    tmp.vmin = vmin; tmp.vmax = vmax;
    tmp.sample_hash = vc_span_hash(&tmp);

    const u64 bytes = (u64)kept * VC_VERT_BYTES + (u64)icount * sizeof(u32);
    const u32 base = vc_slot(kind, st, ix, first, count);
    VCEntry* e = NULL;
    const int hw = vc_tag_probe(&s_vct_tags[base], (u32)kind, st, ix, first, count);
    if (hw >= 0) e = &s_vct[base + (u32)hw];
    /* Round 38 VCACHE_ADMIT2 (opt-in since Round 39): a key with no entry is stored on its second sighting only. A key that
     * already has an entry (a rebuild after a content change) is always stored. */
    if (!e && vc_admit2_on()) {
        if (!s_vc_sight) s_vc_sight = (rsx_vc_sight_ring*)calloc(1, sizeof *s_vc_sight);
        if (s_vc_sight && !rsx_vc_sight_admit(s_vc_sight, rsx_vc_sight_sig(st, ix, (u32)kind, first, count, vmin, vmax))) {
            s_dvc_rej_sight++;
            return;
        }
    }
    if (hw >= 0 && s_vct_tags[base + (u32)hw].dynamic) { s_dvc_dynskip++; return; }
    if (!e) {
        const int fw = vc_tag_free_way(&s_vct_tags[base]);
        if (fw >= 0) e = &s_vct[base + (u32)fw];
    }
    if (!e) {
        /* Round 55: the LRU way comes from the hot records, so the cold entries are not touched. */
        e = &s_vct[base + vc_hot_lru_way(&s_vct_hot[base])];
        s_dvc_evict++;
    }
    if (e->used) vc_free_entry(e);
    u32 vb_off = 0, ib_off = 0;
    if (!vc_arena_reserve(kept, icount, &vb_off, &ib_off)) { s_dvc_rej_mem++; return; }
    memcpy((VPSlot*)vc_vb_arena_mapped + (u64)vb_off * 16, src, (size_t)kept * VC_VERT_BYTES);
    if (icount) memcpy((u32*)vc_ib_arena_mapped + ib_off, idx, (size_t)icount * sizeof(u32));
    tmp.verified_epoch = s_vc_sync_epoch;   /* the hash above read the bytes in this epoch */
    tmp.used = 1; tmp.st = st; tmp.ix = ix; tmp.kind = (u32)kind;
    tmp.first = first; tmp.count = count; tmp.kept = kept; tmp.cuts = cuts;
    tmp.last_frame = s_vc_frame; tmp.bytes = bytes;
    tmp.vb_off = vb_off; tmp.ib_off = ib_off; tmp.icount = icount;
    *e = tmp;
    vc_tag_set(&s_vct_tags[e - s_vct], (u32)kind, st, ix, first, count);
    vc_hot_set(&s_vct_hot[e - s_vct], tmp.vb_off, tmp.ib_off, tmp.icount, tmp.kept, tmp.map_gen, tmp.last_frame,
               (uint8_t)tmp.n_attr, 0, tmp.bytes != 0);
    s_dvc_bytes += bytes;
    s_dvc_stored++;
}

/* Non-indexed fill. Returns 1 on an arena hit: the draw reads the stored run
 * in place and out is not written. Returns 0 when out holds the run. */
static int vc_fill_nonindexed(const rsx_state* state, u32 first, u32 count, VPSlot* out)
{
    if (vcache_enabled() && count > VC_MAX_VERTS) s_dvc_rej_big++;
    const int vc_ok = vc_eligible(count) && vc_stage_ready();
    if (vc_ok) {
        VCHit h;
        if (vc_lookup_hit(0, s_vf_state_id, 0, first, count, &h)) {
            s_arena_draw = 1; s_arena_vb = h.vb_off;
            s_dvc_hit++; s_dvc_zc++; s_dvc_k0++;
            s_dvc_reused += h.kept;
            return 1;
        }
    }
    VPSlot* dst = vc_ok ? s_vc_stage : out;
    for (u32 k = 0; k < count; k++)
        read_vp_vertex(state, first + k, &dst[k*16]);
    if (vc_ok) {
        s_dvc_miss++;
        vc_store(0, s_vf_state_id, 0, first, count, first, first + count - 1,
                 dst, count, 0, NULL, 0);
        memcpy(out, dst, (size_t)count * VC_VERT_BYTES);
    }
    return 0;
}

static u32 upload_tris_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    int arena_nd = 0;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / VP_VERT_STRIDE;
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && PS3_LOG_FIRST(_n, 12))
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset);
    { double _tv = perf_detail_on() ? perf_now() : 0.0;
      arena_nd = vc_fill_nonindexed(state, first, count, out);
      if (perf_detail_on()) s_perf_vtx += perf_now() - _tv;
      s_perf_nverts += count; }
    if (arena_nd) return count;   /* arena hit: nothing written to vp_vb */
    /* IDXDBG=<hex shader_program>: vertex range for that program's draws. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12))
          fprintf(stderr, "[IDXDBG] tris first=%u count=%u a0off=0x%X stride=%u%c",
                  first, count, state->vertex_attribs[0].offset,
                  state->vertex_attribs[0].stride, 10); } }
    /* RSX_DBG_VTX=<hex tex0 offset>: dump attribute-0 positions for the draws that
     * bind that texture. The duck's texture resolves and its 9960 draws all
     * target the backbuffer, yet none of its texels reach the screen -- so the
     * question is whether its vertices are where they should be. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 6) { n++;
        fprintf(stderr, "[DUCKVTX] first=%u count=%u", first, count);
        for (u32 k = 0; k < count && k < 4; k++)
            fprintf(stderr, "  v%u=(%.2f,%.2f,%.2f)", k,
                    out[k*16].v[0], out[k*16].v[1], out[k*16].v[2]);
        { int lo = -1, hi = -1, nz = 0;
          for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
              const float* m = state->vertex_constants[r];
              if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
          }
          fprintf(stderr, "  | constants: %d non-zero, slots %d..%d", nz, lo, hi); }
        fprintf(stderr, "%c", 10);
      } }
    if (env_on("VTX_DUMP", &s_env_vtx_dump) && state->surface_color_offset[0] == 0xCC0000) {
        static int _n=0; if (PS3_LOG_FIRST(_n, 1)) {
        FILE* f = fopen("vtx_dump.txt", "w");
        if (f) { fprintf(f, "G-buffer draw surf0=0x%X count=%u first=%u\n",
                         state->surface_color_offset[0], count, first);
          for (u32 k = 0; k < count && k < 30; k++)
            fprintf(f, "v%02u a0=(%.3f,%.3f,%.3f) a2=(%.3f,%.3f,%.3f) a9=(%.4f,%.4f,%.4f,%.4f)\n", k,
                out[k*16].v[0],out[k*16].v[1],out[k*16].v[2],
                out[k*16+2].v[0],out[k*16+2].v[1],out[k*16+2].v[2],
                out[k*16+9].v[0],out[k*16+9].v[1],out[k*16+9].v[2],out[k*16+9].v[3]);
          fclose(f); } } }
    BK->vp_vb_offset += count * VP_VERT_STRIDE;
    return count;
}

/* Non-indexed TRIANGLE_STRIP (fan=0) / TRIANGLE_FAN (fan=1) through the VP
 * path, expanded to a triangle list. LBP's Bink movie draws its YUV quad as a
 * non-indexed 4-vertex strip (prim 6); without this it fell to the fixed-
 * function fallback with is_vp=0 (no vertex-program transform -> the quad
 * collapsed to a line) and textured=0 (the Y/U/V planes never sampled). */
static u32 upload_strip_vp(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    if (count < 3) return 0;
    u32 tris = count - 2;
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / VP_VERT_STRIDE;
    if (tris * 3 > maxv) tris = maxv / 3;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset);
    u32 o = 0;
    vc_begin_draw();
    for (u32 t = 0; t < tris; t++) {
        u32 i0 = fan ? 0 : t;
        /* strip winding alternates per triangle to keep facing consistent */
        u32 i1 = t + 1, i2 = t + 2;
        if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
        read_vp_vertex_cached(state, first + i0, &out[o*16]); o++;
        read_vp_vertex_cached(state, first + i1, &out[o*16]); o++;
        read_vp_vertex_cached(state, first + i2, &out[o*16]); o++;
    }
    BK->vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

/* Fetch index k from the guest index array (SET_INDEX_ARRAY_ADDRESS/_DMA:
 * dma [3:0] = location (0 local, 1 main), [7:4] = type (0 u32, 1 u16)).
 * Indices are big-endian in guest memory. */
static u32 read_guest_index(const rsx_state* st, u32 k)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    int local = ((st->index_array_dma & 0xF) == 0);
    u32 base = cellGcmResolveLocated(local, st->index_array_offset);
    const u8* p = vm_base + base;
    if (((st->index_array_dma >> 4) & 0xF) == 1) {
        p += (u64)k * 2;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (u64)k * 4;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* ---- Primitive restart on the live D3D12 upload paths --------------------
 * rsx_draw_engine.c already tests a restart expansion, but that engine is
 * never registered here (Vulkan-only set_default), so these paths segment
 * their own streams via rsx_strip_restart.h -- the exact code the host
 * test runs. */

/* Grow-once scratch: guest indices materialized once per draw (BE reads),
 * and the expanded corner values. Draw entry bounds count by MAX_VERTICES,
 * so both buffers are that size. */
static u32* s_rst_ix;
static u32* s_rst_out;
/* 1 if the last indexed strip/fan upload continued an open run across a
 * chunk seam (feeds [STRIPDBG]'s carry= field at record time). */
static int s_rst_last_carry;

/* Read the index array once, apply the enable rule (rsx_dispatch.c:702-716)
 * and count sentinel occurrences. Returns 0 only on scratch alloc failure. */
static int rst_materialize(const rsx_state* state, u32 first, u32 count,
                           int* rst_out, u32* cuts_out)
{
    if (!s_rst_ix)  s_rst_ix  = (u32*)malloc((size_t)MAX_VERTICES * 4);
    if (!s_rst_out) s_rst_out = (u32*)malloc((size_t)MAX_VERTICES * 4);
    if (!s_rst_ix || !s_rst_out || count > MAX_VERTICES) return 0;
    int sixteen = ((state->index_array_dma >> 4) & 0xF) == 1;
    int rst = rsx_restart_active(state->restart_index_enable,
                                 state->restart_index, sixteen);
    u32 cuts = 0;
    for (u32 k = 0; k < count; k++) {
        u32 v = read_guest_index(state, first + k);
        s_rst_ix[k] = v;
        if (rst && v == state->restart_index) cuts++;
    }
    *rst_out = rst;
    *cuts_out = cuts;
    return 1;
}

/* [RST-CUT] first 20 draws that cut (the console-side counter of sentinel
 * splits). The old "every 1000th draw-with-cuts" arm was removed: release
 * runs log to a write-through file (PS3_STDIO_UNBUFFERED + FILE_FLAG_
 * WRITE_THROUGH), so an every-1000 line paid a synchronous disk write for
 * the whole session and added nothing the first 20 did not already show. */
static void rst_cut_log(u32 prim, u32 first, u32 count, u32 cuts)
{
    static int n = 0;
    static unsigned long long total = 0;
    /* RSX_CAP=auto: the first restart cut on a STRIP/FAN (world geometry --
     * loading screens draw quads, which this excludes) marks gameplay -- fix
     * the capture start here, once, so the burst lands in an actual level. */
    if (prim != RSX_PRIMITIVE_QUADS && s_cap_auto && !s_cap_auto_set) {
        rp_drain(&s_rp);   /* RSX_CAP arms producer-side: drain before the capture flag changes */
        s_cap_auto_set = 1;
        s_cap_auto_start = s_d3d.frame_count;
        { static int _a = 0; if (PS3_LOG_FIRST(_a, 3))
          fprintf(stderr, "[RSCAP] auto-armed at frame %u (first restart cuts)%c",
                  s_cap_auto_start, 10); }
    }
    total += cuts;
    if (PS3_LOG_FIRST(n, 20))
        fprintf(stderr, "[RST-CUT] prim=%u first=%u count=%u cuts=%u total=%llu%c",
                prim, first, count, cuts, total, 10);
}

/* Part 1.3 (detect, do not fix): consecutive strip/fan draws whose index
 * ranges are contiguous inside one BEGIN/END are a single primitive stream
 * on the hardware, but every upload call re-pairs its triangles from t=0 --
 * so winding parity is lost at the seam and the mesh explodes there. Log
 * the seam; the caller decides if it is real. */
static void strip_split_check(u32 primitive, u32 first, u32 count,
                              int carry, const char* where)
{
    if (primitive != RSX_PRIMITIVE_TRIANGLE_STRIP &&
        primitive != RSX_PRIMITIVE_TRIANGLE_FAN) return;
    if (!BK->draw_count || !CUR_RST) return;
    const D3D12DrawRecord* pv = &BK->draws[BK->draw_count - 1];
    if (pv->src_prim != primitive) return;
    if (pv->src_first + pv->src_count != first) return;
    if (pv->begin_epoch != CUR_RST->begin_epoch) return;
    if (pv->fp_addr != CUR_RST->shader_program) return;
    { static int _n = 0; if (PS3_LOG_FIRST(_n, 20))
        fprintf(stderr, "[STRIPDBG] %s strip seam: prev first=%u count=%u next first=%u count=%u same BEGIN/END, same fp -- carry=%d (%s)%c",
                where, pv->src_first, pv->src_count, first, count, carry,
                carry ? "coalesced across the seam"
                      : "fresh start (restart cut or state boundary)",
                10); }
}

/* Indexed variants of the VP-path uploads. */
static u32 upload_quads_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    u32 quads = count / 4;
    s_quad_bkt = 2;
    const u32 S = rsx_vtx_stride(s_vf_bkt);   /* Round 30: compact stride */
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / S;
    if (quads * 6 > maxv) { s_drop_draws++; vbfull_warn(quads * 6, maxv); quads = maxv / 6; }
    u8* out = (u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset;
    /* Restart: a sentinel inside the corner stream ends the run -- drop the
     * whole partial quad (the phantom vertex is never fetched) and keep the
     * next complete quad. */
    int rst = rsx_restart_active(state->restart_index_enable, state->restart_index,
                                 ((state->index_array_dma >> 4) & 0xF) == 1);
    u32 rst_cuts = 0;
    u32 o = 0;
    vc_begin_draw();
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        u32 i4[4];
        int cutq = 0;
        for (u32 k = 0; k < 4; k++) {
            i4[k] = read_guest_index(state, first + q*4 + k);
            if (rst && i4[k] == state->restart_index) cutq = 1;
        }
        if (cutq) { rst_cuts++; continue; }
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex_cached(state, i4[k], c[k]);
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { memcpy(out + (size_t)o * S, c[idx[t]], S); o++; }
        if (env_on("VTX_DUMP", &s_env_vtx_dump)) { static int _n=0; if (PS3_LOG_FIRST(_n, 6)) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) {
                const float* vs_ = state->viewport_scale;
                const float* vo_ = state->viewport_offset;
                fprintf(f, "iq%02d vp_scale=(%.1f,%.1f,%.3f) vp_off=(%.1f,%.1f,%.3f)\n", _n,
                        vs_[0], vs_[1], vs_[2], vo_[0], vo_[1], vo_[2]);
                for (int _c = 464; _c <= 467; _c++)
                    fprintf(f, "  c[%d]=(%.3f,%.3f,%.3f,%.3f)\n", _c,
                            state->vertex_constants[_c][0], state->vertex_constants[_c][1],
                            state->vertex_constants[_c][2], state->vertex_constants[_c][3]);
                for (u32 k = 0; k < 4; k++)
                    fprintf(f, "  v%u i%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", k,
                        read_guest_index(state, first + q*4 + k),
                        c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                        c[k][8].v[0],c[k][8].v[1]);
                fclose(f);
            } } }
    }
    if (rst_cuts)
        rst_cut_log(RSX_PRIMITIVE_QUADS, first, count, rst_cuts);
    /* Round 30: the offset stays a multiple of 256 (every stride divides it), so the next draw starts aligned. */
    BK->vp_vb_offset = (u32)rsx_vtx_align_up(BK->vp_vb_offset + (u64)o * S, RSX_VTX_BASE_STRIDE);
    s_quad_bkt = s_vf_bkt;
    return o;
}

/* Indexed TRIANGLES without the list expansion: each distinct vertex of the
 * draw is converted once, straight into the vertex buffer, and the draw keeps
 * its indices (DrawIndexedInstanced). The expansion wrote 256 bytes per index
 * reference; God of War HD gameplay makes 6.4M references a second to 2.0M
 * distinct vertices, and that copy was most of the drain. A run continues
 * across the BEGIN/END batches the list path merges (count need not be a
 * multiple of 3): the batches share the run's vertices and append indices.
 * VTX_LIST=1 goes back to the expansion. */
static u32* s_ix_stamp;   /* guest index -> generation that converted it */
static u32* s_ix_slot;    /* guest index -> vertex within the run        */
static u32  s_ix_gen, s_ix_vbase, s_ix_nverts;

static int ix_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("VTX_LIST") ? 0 : 1;
    return on;
}

/* May this batch extend the indexed run of the previous record? Mirrors the
 * list path's merge test, plus the run's own buffers lining up. */
static int ix_can_continue(u32 first)
{
    if (!s_ix_run_valid || !s_d3d.merge_prev_draw || BK->draw_count == 0) return 0;
    const D3D12DrawRecord* pv = &BK->draws[BK->draw_count - 1];
    const rsx_state* st = CUR_RST;
    return pv->indexed && s_d3d.merge_first_end == first &&
           pv->fp_addr == (st ? st->shader_program : 0) &&
           pv->begin_epoch == (st ? st->begin_epoch : 0) &&
           pv->ib_first + pv->index_count == BK->vp_ib_offset &&
           pv->vb_byte_offset == s_ix_vbase * VP_VERT_STRIDE &&
           BK->vp_vb_offset == (s_ix_vbase + s_ix_nverts) * VP_VERT_STRIDE;
}

/* Returns the number of indices written; 0 means "use the list path".
 * DES_VCACHE covers standalone runs only (cont == 0). A hit replays the stored
 * vertices and indices; a miss converts into heap staging, copies once into
 * vp_vb / vp_ib, then stores from the heap. Every cache-handled draw closes
 * its run (s_ix_run_valid = 0), so no later batch merges into it. Continuation
 * batches always convert as before (their vertices depend on the run). */
static u32 upload_tris_vp_ix(const rsx_state* state, u32 first, u32 count, int cont)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (!state || !vm_base || !s_d3d.vp_vb_mapped || !s_d3d.vp_ib_mapped) return 0;
    if (!state->vertex_attribs[0].enabled || !count) return 0;
    /* Primitive restart cannot ride the 1:1 indexed run: a skipped sentinel
     * would shift every ib[] slot. Return 0 so d3d12_draw_indexed routes to
     * upload_tris_vp_indexed, which packs the stream -- the same skip
     * semantics rsx_draw_engine.c uses for TRIANGLES. */
    if (rsx_restart_active(state->restart_index_enable, state->restart_index,
                           ((state->index_array_dma >> 4) & 0xF) == 1))
        return 0;
    if (BK->vp_ib_offset + count > VP_MAX_INDICES) { s_hud_ib_full++; return 0; }
    if (!s_ix_stamp) {
        s_ix_stamp = (u32*)calloc(1u << 20, sizeof(u32));
        s_ix_slot  = (u32*)malloc((1u << 20) * sizeof(u32));
        if (!s_ix_stamp || !s_ix_slot) return 0;
    }
    VPSlot* vb = (VPSlot*)((u8*)s_d3d.vp_vb_mapped + (u64)BK->vp_parity * VP_BANK_BYTES);
    u32* ib = (u32*)s_d3d.vp_ib_mapped + (u64)BK->vp_parity * VP_MAX_INDICES + BK->vp_ib_offset;
    const int local = ((state->index_array_dma & 0xF) == 0);
    const u8* ip = vm_base + cellGcmResolveLocated(local, state->index_array_offset);
    const int sixteen = (((state->index_array_dma >> 4) & 0xF) == 1);
    const u32 esz = sixteen ? 2u : 4u;
    if (cont && vcache_enabled()) s_dvc_cont++;
    if (!cont && vcache_enabled() && count > VC_MAX_VERTS) s_dvc_rej_big++;
    const int vc_ix = !cont && vc_eligible(count) && vc_stage_ready();
    u64 key = 0;
    if (vc_ix) {
        /* Key: the raw guest index bytes. Those bytes are what the run is
         * built from, so equal bytes give equal vertices and indices. */
        /* Round 31: sampled key (rsx_vc_hash_sampled): at most 320 B read per draw. The guest address
         * of the index bytes is mixed into the seed, so equal samples at two addresses do not share a key. */
        const u64 _ixt0 = perf_detail_on() ? vt_tsc() : 0;
        {
            const u8* ixp = ip + (u64)first * esz;
            const u64 ixn = (u64)count * esz;
            const u64 seed = vc_mix(1469598103934665603ull, (u64)(ixp - vm_base));
            key = vc_full_hash_on() ? rsx_vc_hash_bytes(ixp, ixn, seed)
                                    : rsx_vc_hash_sampled(ixp, ixn, seed);
        }
        if (perf_detail_on()) s_vt_hash_tsc += vt_tsc() - _ixt0;
        VCHit h;
        if (vc_lookup_hit(2, s_vf_state_id, key, first, count, &h)) {
            /* Arena hit: the draw reads the stored run in place (no copy). */
            s_ix_run_valid = 0;
            s_ix_nverts = h.kept;
            s_arena_draw = 1; s_arena_vb = h.vb_off; s_arena_ib = h.ib_off;
            s_dvc_hit++; s_dvc_zc++; s_dvc_k2++;
            s_dvc_reused += h.kept;
            return count;
        }
    }
    if (!cont) {
        if (++s_ix_gen == 0) { memset(s_ix_stamp, 0, (1u << 20) * sizeof(u32)); s_ix_gen = 1; }
        s_ix_vbase  = BK->vp_vb_offset / VP_VERT_STRIDE;
        s_ix_nverts = 0;
    }
    VPSlot* dv = vc_ix ? s_vc_stage : &vb[(u64)s_ix_vbase * 16];
    u32* di = vc_ix ? s_vc_istage : ib;
    u32 vmin = 0xFFFFFFFFu, vmax = 0;
    u32 n = s_ix_nverts;
    /* Perf accounting (the HUD's vtx line): the cont path is the main
     * gameplay vertex route and never counted, so the HUD showed 0k. */
    { double _tv = perf_detail_on() ? perf_now() : 0.0;
    for (u32 k = 0; k < count; k++) {
        const u32 kk = first + k;
        /* Round 39: lookahead k+4. The index four slots ahead is read here (the array is sequential), and its
         * stamp, slot and attribute-0 vertex are prefetched. A prefetch never changes a result. */
        if (k + 4 < count) {
            const u32 kf = kk + 4;
            const u32 ia = sixteen ? (((u32)ip[kf * 2] << 8) | ip[kf * 2 + 1])
                                   : (((u32)ip[kf * 4] << 24) | ((u32)ip[kf * 4 + 1] << 16) |
                                      ((u32)ip[kf * 4 + 2] << 8) | ip[kf * 4 + 3]);
            if (ia < (1u << 20)) {
                RSX_PF_T0(&s_ix_stamp[ia]);
                RSX_PF_T0(&s_ix_slot[ia]);
                vf_prefetch_vertex(ia);
            }
        }
        const u32 ix = sixteen ? (((u32)ip[kk * 2] << 8) | ip[kk * 2 + 1])
                               : (((u32)ip[kk * 4] << 24) | ((u32)ip[kk * 4 + 1] << 16) |
                                  ((u32)ip[kk * 4 + 2] << 8) | ip[kk * 4 + 3]);
        if (ix >= (1u << 20) || s_ix_vbase + n >= VP_BANK_VERTS) {
            /* Out of range for the tables, or the buffer is full: abandon the
             * run; nothing of it is published, the list path takes the draw. */
            s_ix_run_valid = 0;
            if (++s_ix_gen == 0) { memset(s_ix_stamp, 0, (1u << 20) * sizeof(u32)); s_ix_gen = 1; }
            return 0;
        }
        if (vc_ix) { if (ix < vmin) vmin = ix; if (ix > vmax) vmax = ix; }
        if (s_ix_stamp[ix] != s_ix_gen) {
            s_ix_stamp[ix] = s_ix_gen;
            s_ix_slot[ix] = n;
            read_vp_vertex(state, ix, &dv[(u64)n * 16]);
            n++;
        }
        di[k] = s_ix_slot[ix];
    }
    if (perf_detail_on()) s_perf_vtx += perf_now() - _tv;
    s_perf_nverts += count; }
    if (vc_ix) {
        memcpy(&vb[(u64)s_ix_vbase * 16], s_vc_stage, (size_t)n * VC_VERT_BYTES);
        memcpy(ib, s_vc_istage, (size_t)count * sizeof(u32));
        s_dvc_miss++;
        vc_store(2, s_vf_state_id, key, first, count, vmin, vmax,
                 s_vc_stage, n, 0, s_vc_istage, count);
    }
    BK->vp_vb_offset += (n - s_ix_nverts) * VP_VERT_STRIDE;
    s_ix_nverts = n;
    BK->vp_ib_offset += count;
    s_ix_run_valid = vc_ix ? 0 : 1;
    return count;
}

/* Indexed fill (restart-aware, list path): cache hit, or convert the index
 * sequence and store it. Returns the kept vertex count; *cuts_io is set on a
 * hit. */
static u32 vc_fill_indexed(const rsx_state* state, u32 first, u32 in_count, int rst,
                           u32* cuts_io, VPSlot* out)
{
    if (vcache_enabled() && in_count > VC_MAX_VERTS) s_dvc_rej_big++;
    const int vc_on = VC_KIND1_CACHE && vc_eligible(in_count) && vc_stage_ready();
    u64 ixh = 0;
    if (vc_on) ixh = vc_index_key(s_rst_ix, rst, state->restart_index, in_count);
    VPSlot* dst = vc_on ? s_vc_stage : out;
    u32 kept = 0, vmin = 0xFFFFFFFFu, vmax = 0;
    for (u32 k = 0; k < in_count; k++) {
        u32 ix = s_rst_ix[k];
        if (k + 4 < in_count && s_rst_ix[k + 4] < (1u << 20)) vf_prefetch_vertex(s_rst_ix[k + 4]);   /* Round 39 */
        if (rst && ix == state->restart_index) continue;
        read_vp_vertex_cached(state, ix, &dst[kept*16]);
        if (ix < vmin) vmin = ix;
        if (ix > vmax) vmax = ix;
        kept++;
    }
    if (vc_on) {
        s_dvc_miss++;
        if (kept) vc_store(1, s_vf_state_id, ixh, first, in_count, vmin, vmax,
                           dst, kept, *cuts_io, NULL, 0);
        memcpy(out, dst, (size_t)kept * VC_VERT_BYTES);
    }
    return kept;
}

static u32 upload_tris_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / VP_VERT_STRIDE;
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && PS3_LOG_FIRST(_n, 12))
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset);
    { double _tv = perf_detail_on() ? perf_now() : 0.0;
      vc_begin_draw();
      /* Restart-aware fetch: materialize the index array once (BE reads,
       * enable rule, cut count), then pack the stream -- a live sentinel is
       * NEVER fetched as a vertex; the stream re-triples after the cut
       * (plain skip = rsx_draw_engine.c's list semantics). With restart
       * off this reads the same indices in the same order as before. */
      int rst = 0;
      u32 cuts = 0, in_count = count;
      if (!rst_materialize(state, first, count, &rst, &cuts)) return 0;
      const u32 kept = vc_fill_indexed(state, first, in_count, rst, &cuts, out);
      if (cuts) {
          count = kept;
          rst_cut_log(RSX_PRIMITIVE_TRIANGLES, first, in_count, cuts);
      }
      if (perf_detail_on()) s_perf_vtx += perf_now() - _tv;
      s_perf_nverts += count; }
    /* IDXDBG=<hex shader_program>: index range for that program's draws. An
     * index past the vertex array reads unmapped guest memory as zero, which
     * shows up as a spike triangle with a zero texcoord, not as a missing draw. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (PS3_LOG_FIRST(_n, 12)) {
          u32 lo = 0xFFFFFFFFu, hi = 0;
          for (u32 k = 0; k < count; k++) { u32 ix = read_guest_index(state, first + k);
              if (ix < lo) lo = ix; if (ix > hi) hi = ix; }
          fprintf(stderr, "[IDXDBG] first=%u count=%u idx=[%u..%u] dma=0x%X a0off=0x%X stride=%u%c",
                  first, count, lo, hi, state->index_array_dma,
                  state->vertex_attribs[0].offset, state->vertex_attribs[0].stride, 10); } } }
    /* DBG_LOCK tracking: projected centroid of this mesh, updated every draw. */
    { static const char* dl = (const char*)1; static u32 wantl = 0; static int mvpb = 256;
      if (dl == (const char*)1) { dl = getenv("RSX_DBG_VTX");
                                  wantl = dl ? (u32)strtoul(dl, NULL, 16) : 0;
                                  const char* mb = getenv("MVP_BASE");
                                  if (mb) mvpb = atoi(mb); }
      /* RSX_DBG_TRACK=1 tracks the content-identified duck without needing its
       * offset passed in (VRAM offsets move between runs). Re-read every call:
       * s_duck_raw is filled by the texture upload, which happens AFTER the
       * first draws, so caching it once left the tracker watching offset 0. */
      { static int dtrk = -1;
        if (dtrk < 0) { const char* e = getenv("RSX_DBG_TRACK"); dtrk = e ? atoi(e) : 0; }
        if (dtrk && s_duck_raw) wantl = s_duck_raw; }
      /* RSX_DBG_PICK=<first>: track ONLY the draw with that starting index. The
       * mesh is one big vertex buffer sliced into 256-index chunks, so averaging
       * across all of them converges on the centre of the whole field -- which is
       * where there is nothing in particular. A single slice is a stable target
       * and can be magnified without drifting off it. */
      static int pick = -1, pick_read = 0;
      if (!pick_read) { const char* e = getenv("RSX_DBG_PICK"); pick = e ? atoi(e) : -2; pick_read = 1; }
      if (wantl && s_d3d.cur_texs[0].raw == wantl && count
          && (pick == -2 || (int)first == pick)) {
          double sx = 0, sy = 0, sz = 0;
          for (u32 k = 0; k < count; k++) {
              sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
          }
          float v[4] = { (float)(sx/count), (float)(sy/count), (float)(sz/count), 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[mvpb + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          if (clip[3] > 1e-6f) {
              float nx = clip[0]/clip[3], ny = clip[1]/clip[3];
              if (nx > -2.0f && nx < 2.0f && ny > -2.0f && ny < 2.0f) {
                  s_lock_sx += nx; s_lock_sy += ny; s_lock_n++;
                  if (!s_lock_valid) {        /* seed so frame 1 is usable */
                      s_lock_x = nx; s_lock_y = ny; s_lock_valid = 1;
                  }
              }
          }
      } }
    /* RSX_DBG_SCALE=<f>: multiply attribute-0 positions for the draws binding
     * RSX_DBG_VTX's texture. The duck's object-space bbox is ~0.2 units and its
     * draws rasterize only a few dozen pixels per frame -- sub-pixel. Growing it
     * about its own origin tests the rest of the chain (index buffer, texture,
     * per-draw transform): if a duck-shaped, duck-coloured object appears, only
     * the scale is wrong. Diagnostic. */
    { static const char* ds = (const char*)1; static float sc = 0.0f;
      if (ds == (const char*)1) { ds = getenv("RSX_DBG_SCALE");
                                  sc = ds ? (float)atof(ds) : 0.0f; }
      static const char* dv2 = (const char*)1; static u32 want2 = 0;
      if (dv2 == (const char*)1) { dv2 = getenv("RSX_DBG_VTX");
                                   want2 = dv2 ? (u32)strtoul(dv2, NULL, 16) : 0; }
      if (sc > 0.0f && want2 && s_d3d.cur_texs[0].raw == want2 && count) {
        /* Magnify about a FIXED point captured from the first tracked draw, not
         * about each chunk's own centre -- recentring per chunk would stack every
         * chunk of the mesh on top of the others. Combined with VP_BYPASS (which
         * maps attribute 0 straight to clip space) this renders the mesh's real
         * geometry and texture at a readable size. */
        /* RSX_DBG_RECENTER=1: recentre EVERY chunk on its own centroid, overlaying
         * them. If each chunk is one instance of the same mesh they align into a
         * single silhouette; if they are arbitrary slices of one big mesh they
         * smear. Either way the answer is visible at a glance. */
        static int recen = -1;
        if (recen < 0) { const char* e = getenv("RSX_DBG_RECENTER"); recen = e ? atoi(e) : 0; }
        static int have_c = 0; static float ox = 0, oy = 0, oz = 0;
        if (!have_c || recen) {
            double sx = 0, sy = 0, sz = 0;
            for (u32 k = 0; k < count; k++) {
                sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
            }
            ox = (float)(sx/count); oy = (float)(sy/count); oz = (float)(sz/count);
            have_c = 1;
        }
        for (u32 k = 0; k < count; k++) {
            /* RSX_DBG_SHIFT="dx,dy": nudge after scaling. VP_BYPASS applies the
             * guest's posoffset, so a recentred mesh does not land at screen
             * centre -- without this the magnified geometry sits clipped against
             * the top edge. */
            static int shf = -1; static float dx = 0.0f, dy = 0.0f;
            if (shf < 0) { const char* e = getenv("RSX_DBG_SHIFT");
                           if (e) { double a=0,b=0; sscanf(e, "%lf,%lf", &a, &b);
                                    dx = (float)a; dy = (float)b; }
                           shf = 1; }
            out[k*16].v[0] = (out[k*16].v[0] - ox) * sc + dx;
            out[k*16].v[1] = (out[k*16].v[1] - oy) * sc + dy;
            /* Leave z alone: under VP_BYPASS the object z maps straight to clip
             * z, so scaling it walks the geometry out of the depth range and
             * everything clips away. */
            (void)oz;
        }
      } }
    /* RSX_DBG_VTX=<hex tex0 offset>: attribute-0 positions for the draws binding
     * that texture (see upload_tris_vp). The duck's meshes are indexed, so this
     * is the copy that actually fires for it. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 8) { n++;
        float mnx=1e30f,mny=1e30f,mnz=1e30f,mxx=-1e30f,mxy=-1e30f,mxz=-1e30f;
        for (u32 k = 0; k < count; k++) {
            float x=out[k*16].v[0], y=out[k*16].v[1], z=out[k*16].v[2];
            if (x<mnx)mnx=x; if (y<mny)mny=y; if (z<mnz)mnz=z;
            if (x>mxx)mxx=x; if (y>mxy)mxy=y; if (z>mxz)mxz=z;
        }
        const rsx_vertex_attrib* _a3 = &state->vertex_attribs[3];
        fprintf(stderr, "[DUCKVTX] a3(en=%d type=%u size=%u stride=%u off=0x%08X freq=%u)"
                        " -> col0 v0=(%.3f %.3f %.3f %.3f)%c",
                _a3->enabled, _a3->type, _a3->size, _a3->stride, _a3->offset,
                _a3->frequency,
                out[3].v[0], out[3].v[1], out[3].v[2], out[3].v[3], 10);
        const rsx_vertex_attrib* _a0 = &state->vertex_attribs[0];
        fprintf(stderr, "[DUCKVTX] first=%u count=%u a0(type=%u size=%u stride=%u off=0x%08X)"
                        " obj-bbox x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f]%c",
                first, count, _a0->type, _a0->size, _a0->stride, _a0->offset,
                mnx,mxx, mny,mxy, mnz,mxz, 10);
        /* Project the object-space bbox corners through the first four transform
         * constants (the conventional MVP rows) and report NDC. Sub-pixel output
         * with correct vertices means the placement transform is the problem, and
         * the NDC extent says by how much. */
        { float cx=(mnx+mxx)*0.5f, cy=(mny+mxy)*0.5f, cz=(mnz+mxz)*0.5f;
          /* This title's Cg programs keep their MVP at c[256..259], not c[0..3]
           * (see the vp_uses_c03 note); projecting through c0 reported zeros. */
          static int MVP = -1;
          if (MVP < 0) { const char* e = getenv("MVP_BASE"); MVP = e ? atoi(e) : 256; }
          float v[4] = { cx, cy, cz, 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[MVP + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          float ex[4];
          { float e[4] = { mxx-cx, mxy-cy, mxz-cz, 0.0f };
            for (int r = 0; r < 4; r++) {
                const float* m = state->vertex_constants[MVP + r];
                ex[r] = m[0]*e[0] + m[1]*e[1] + m[2]*e[2];
            } }
          { int lo = -1, hi = -1, nz = 0;
            for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
                const float* m = state->vertex_constants[r];
                if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
            }
            fprintf(stderr, "[DUCKVTX]   constants: %d non-zero, slots %d..%d;", nz, lo, hi);
            for (int r = (lo < 0 ? 0 : lo); r < (lo < 0 ? 0 : lo) + 4 && r < RSX_MAX_VERTEX_CONSTANTS; r++)
                fprintf(stderr, " c%d=(%.3f %.3f %.3f %.3f)", r,
                        state->vertex_constants[r][0], state->vertex_constants[r][1],
                        state->vertex_constants[r][2], state->vertex_constants[r][3]);
            fprintf(stderr, "%c", 10); }
          fprintf(stderr, "[DUCKVTX]   mvp0=(%.3f %.3f %.3f %.3f) clip=(%.3f %.3f %.3f w=%.3f)",
                  state->vertex_constants[MVP][0], state->vertex_constants[MVP][1],
                  state->vertex_constants[MVP][2], state->vertex_constants[MVP][3],
                  clip[0], clip[1], clip[2], clip[3]);
          if (clip[3] > 1e-6f)
              fprintf(stderr, " ndc=(%.4f %.4f) half-extent-px=(%.2f %.2f)",
                      clip[0]/clip[3], clip[1]/clip[3],
                      ex[0]/clip[3]*640.0f, ex[1]/clip[3]*360.0f);
          fprintf(stderr, "%c", 10); }
      } }
    /* IDX_DBG=<N>: the first indices and the position they resolve to. An index
     * buffer read with the wrong element size or base yields huge indices and
     * degenerate triangles -- an INDEXED mesh vanishes while non-indexed
     * geometry in the same scene renders fine. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("IDX_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && count >= 3) { n++;
        extern u32 cellGcmResolveOffset(u32);
        const rsx_vertex_attrib* a0 = &state->vertex_attribs[0];
        u32 vbase = cellGcmResolveOffset(a0->offset & 0x7FFFFFFFu);
        u32 nz = 0; for (u32 q = 0; q < 0x1000u; q += 29) if (vm_base[vbase + q]) nz++;
        fprintf(stderr, "[IDX] idxoff=0x%X idx: %u %u %u | a0 off=0x%08X(->0x%08X nz=%u/142)"
                        " stride=%u size=%u type=%u  pos0=(%g %g %g)%c",
                state->index_array_offset,
                read_guest_index(state, first), read_guest_index(state, first+1),
                read_guest_index(state, first+2),
                a0->offset, vbase, nz, a0->stride, a0->size, a0->type,
                out[0].v[0], out[0].v[1], out[0].v[2], 10); } }
    BK->vp_vb_offset += count * VP_VERT_STRIDE;
    return count;
}

/* Set by upload_strip_vp_indexed: 1 when the batch went out as an indexed
 * run (vp_ib), 0 when it took the unindexed expansion. */
static int s_strip_ix_ok;

/* Indexed strip/fan emit over the corners already in s_rst_out: each distinct
 * guest vertex is converted ONCE into vp_vb and every corner becomes a 32-bit
 * index into vp_ib -- the same dedup as upload_tris_vp_ix. The unindexed
 * expansion wrote 256 bytes per corner, about 3-6 per shared vertex. Returns 0
 * with nothing written when the batch does not fit the indexed form (index out
 * of the stamp table, vp_ib full, no corners); the caller then expands. A strip
 * run never continues into a later batch, so s_ix_run_valid stays 0. */
static int strip_ix_emit(const rsx_state* state, u32 ncorners,
                         int rkeyed, int rstore, u64 rkey, u32 rfirst, u32 rcount,
                         const rsx_strip_run* run_out)
{
    if (!ncorners || !s_d3d.vp_vb_mapped || !s_d3d.vp_ib_mapped) return 0;
    if (BK->vp_ib_offset + ncorners > VP_MAX_INDICES) { s_hud_ib_full++; return 0; }
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / VP_VERT_STRIDE;
    if (ncorners > maxv) return 0;   /* unique count <= corners <= maxv */
    for (u32 k = 0; k < ncorners; k++)
        if (s_rst_out[k] >= (1u << 20)) return 0;
    if (!s_ix_stamp) {
        s_ix_stamp = (u32*)calloc(1u << 20, sizeof(u32));
        s_ix_slot  = (u32*)malloc((1u << 20) * sizeof(u32));
        if (!s_ix_stamp || !s_ix_slot) return 0;
    }
    VPSlot* vb = (VPSlot*)((u8*)s_d3d.vp_vb_mapped + (u64)BK->vp_parity * VP_BANK_BYTES);
    u32* ib = (u32*)s_d3d.vp_ib_mapped + (u64)BK->vp_parity * VP_MAX_INDICES + BK->vp_ib_offset;
    /* Key: a raw-keyed strip was already looked up by the caller (and missed).
     * Otherwise the key is the expanded corners. */
    if (vcache_enabled() && ncorners > VC_MAX_VERTS) s_dvc_rej_big++;
    const int vc_ix = vc_eligible(ncorners) && vc_stage_ready();
    u64 key = rkey;
    u32 kfirst = rfirst, kcount = rcount;
    if (vc_ix && !rkeyed) {
        key = vc_hash_bytes((const u8*)s_rst_out, (u64)ncorners * sizeof(u32),
                            1469598103934665603ull);
        kfirst = 0; kcount = ncorners;
        VCHit h;
        if (vc_lookup_hit(3, s_vf_state_id, key, 0, ncorners, &h)) {
            /* Zero-copy arena hit: the draw reads the stored run in place. No
             * write to vp_vb/vp_ib and no read from the arena. */
            s_ix_run_valid = 0;
            s_ix_nverts = h.kept;
            s_arena_draw = 1; s_arena_vb = h.vb_off; s_arena_ib = h.ib_off;
            s_dvc_hit++; s_dvc_zc++; s_dvc_k3++;
            s_dvc_reused += h.kept;
            return 1;
        }
    }
    if (++s_ix_gen == 0) { memset(s_ix_stamp, 0, (1u << 20) * sizeof(u32)); s_ix_gen = 1; }
    s_ix_vbase  = BK->vp_vb_offset / VP_VERT_STRIDE;
    VPSlot* dv = vc_ix ? s_vc_stage : &vb[(u64)s_ix_vbase * 16];
    u32* di = vc_ix ? s_vc_istage : ib;
    u32 n = 0, vmin = 0xFFFFFFFFu, vmax = 0;
    for (u32 k = 0; k < ncorners; k++) {
        const u32 ix = s_rst_out[k];
        if (vc_ix) { if (ix < vmin) vmin = ix; if (ix > vmax) vmax = ix; }
        if (s_ix_stamp[ix] != s_ix_gen) {
            s_ix_stamp[ix] = s_ix_gen;
            s_ix_slot[ix] = n;
            read_vp_vertex(state, ix, &dv[(u64)n * 16]);
            n++;
        }
        di[k] = s_ix_slot[ix];
    }
    if (vc_ix) {
        memcpy(&vb[(u64)s_ix_vbase * 16], s_vc_stage, (size_t)n * VC_VERT_BYTES);
        memcpy(ib, s_vc_istage, (size_t)ncorners * sizeof(u32));
        s_dvc_miss++;
        const u64 st_use = rkeyed ? (s_vf_state_id ^ VC_RAW_ST_XOR) : s_vf_state_id;
        if (!rkeyed || rstore)
            vc_store(3, st_use, key, kfirst, kcount, vmin, vmax,
                     s_vc_stage, n, 0, s_vc_istage, ncorners);
        if (rkeyed && rstore && run_out) {
            VCEntry* ne = vc_find_fresh(3, st_use, key, kfirst, kcount);
            if (ne) {
                ne->run_open = (u32)(run_out->open ? 1u : 0u); ne->run_seg = run_out->seg_len;
                ne->run_last0 = run_out->last0; ne->run_last1 = run_out->last1;
                ne->run_apex = run_out->apex;
                /* Round 56: mirror the run into the hot record, the copy vc_lookup_hit reads. */
                vc_hot_set_run(&s_vct_hot[(u32)(ne - s_vct)], run_out->open ? 1u : 0u, ne->run_seg,
                               ne->run_last0, ne->run_last1, ne->run_apex);
            }
        }
    }
    s_ix_nverts = n;
    BK->vp_vb_offset += n * VP_VERT_STRIDE;
    BK->vp_ib_offset += ncorners;
    s_ix_run_valid = 0;
    return 1;
}

/* Indexed TRIANGLE_STRIP / TRIANGLE_FAN, expanded CPU-side into a triangle
 * list (the whole VP path draws lists). DeferredShading's spline tube meshes
 * -- the octopus tentacles -- are indexed strips. Odd strip triangles swap
 * two vertices, as in upload_strip_vp: guest culling is honoured now, and
 * without the swap every second triangle comes out back-facing (God of War
 * HD's fullscreen 4-index quads lost their lower-right half). */
static u32 upload_strip_vp_indexed(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    s_strip_ix_ok = 0;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    if (!count || count > MAX_VERTICES) return 0;
    u32 maxv = (VP_BANK_BYTES - BK->vp_vb_offset) / VP_VERT_STRIDE;
    /* Round 32: restart mode and index width come from register state, so the raw-byte
     * lookup below runs before the index array is read. rst_materialize derives the same
     * two values from the same registers. Expansion: the single-segment form when restart
     * is off; with restart on, sentinels close segments. */
    const int sixteen = (((state->index_array_dma >> 4) & 0xF) == 1);
    const int rst = rsx_restart_active(state->restart_index_enable, state->restart_index, sixteen);
    const u32 esz = sixteen ? 2u : 4u;
    /* Coalesce 256-index chunks of ONE strip inside a single BEGIN/END: the
     * hardware concatenates them into one primitive stream, so when the
     * previous chunk left a segment open and every continuity key matches,
     * carry the last two vertices + winding parity across the seam instead
     * of restarting at t=0 ([STRIPDBG] seam evidence in ds_runtime.log). */
    static struct {
        int  valid;
        u32  end_first, epoch, fp, prim, rst_on, rst_val, idx_off, idx_dma;
        rsx_strip_run run;
    } cont;
    u32 prim = fan ? RSX_PRIMITIVE_TRIANGLE_FAN : RSX_PRIMITIVE_TRIANGLE_STRIP;
    int carry = cont.valid && cont.run.open
             && cont.end_first == first
             && cont.epoch == state->begin_epoch
             && cont.fp == state->shader_program
             && cont.prim == prim
             && cont.rst_on == (rst ? 1u : 0u)
             && cont.rst_val == state->restart_index
             && cont.idx_off == state->index_array_offset
             && cont.idx_dma == state->index_array_dma;
    rsx_strip_run run = {0, 0, 0, 0, 0};
    if (carry) run = cont.run;
    /* Lookup key, two ways. (a) Raw guest bytes, BEFORE any materialize: when the index
     * span is linear in guest memory, the key is hashed straight from those bytes together
     * with every input the expansion reads (rsx_raw_strip.h). A hit then skips the index
     * read, the byte swap, and the expansion. (b) Otherwise the materialized sequence
     * (vc_raw_strip_key) after rst_materialize, as before. The output cap is not in the key:
     * a stored entry is only the untruncated expansion, and a hit needs its corner count to
     * fit this draw's cap. */
    const u32 cap = (maxv / 3) * 3;
    const int rkeyed = vc_eligible(count) && vc_stage_ready();
    u64 rkey = 0;
    VCHit rhit_v;                       /* Round 56: the k3 raw-strip hit, read through vc_lookup_hit */
    VCHit* rhit = NULL;
    int pre = 0;   /* 1: the key came from the raw bytes, before materialize */
    if (rkeyed) {
        const int local = ((state->index_array_dma & 0xF) == 0);
        /* The bytes this draw reads: base + k*esz for k in [first, first+count). The span
         * [off_lo, off_hi] runs from the index array base to the last byte read. */
        const u64 off_lo = state->index_array_offset;
        const u64 off_hi = off_lo + ((u64)first + count) * esz - 1u;
        if (off_hi <= 0xFFFFFFFFull) {
            const u32 ea_lo = cellGcmResolveLocated(local, (u32)off_lo);
            const u32 ea_hi = cellGcmResolveLocated(local, (u32)off_hi);
            if (rsx_idx_span_contiguous(ea_lo, ea_hi, off_lo, off_hi)) {
                const u32 ea_first = ea_lo + first * esz;
                const rsx_raw_strip_fields kf = {
                    ea_first, (u32)sixteen, (u32)rst, state->restart_index, (u32)(fan ? 1 : 0),
                    (u32)(run.open ? 1 : 0), run.seg_len, run.last0, run.last1, run.apex, count
                };
                const u64 _rkt0 = perf_detail_on() ? vt_tsc() : 0;
                rkey = rsx_raw_strip_key(vm_base + ea_first, (u64)count * esz, &kf, vc_full_hash_on());
                if (perf_detail_on()) s_vt_hash_tsc += vt_tsc() - _rkt0;
                rhit = vc_lookup_hit(3, s_vf_state_id ^ VC_RAW_ST_XOR, rkey, first, count, &rhit_v) ? &rhit_v : NULL;
                if (rhit && rhit->icount > cap) rhit = NULL;
                pre = 1;
            }
        }
    }
    /* Materialize when the raw-byte lookup missed or was not possible. */
    u32 cuts = 0;
    int cuts_known = 0;
    if (!pre || !rhit) {
        int rst_m = 0;
        if (!rst_materialize(state, first, count, &rst_m, &cuts)) return 0;
        cuts_known = 1;
        if (!pre && rkeyed) {
            /* Fallback: the materialized-sequence key, as before this round. */
            rkey = vc_raw_strip_key(s_rst_ix, count, rst, state->restart_index, fan, &run);
            rhit = vc_lookup_hit(3, s_vf_state_id ^ VC_RAW_ST_XOR, rkey, first, count, &rhit_v) ? &rhit_v : NULL;
            if (rhit && rhit->icount > cap) rhit = NULL;
        }
    }
    u32 ncorners;
    if (rhit) {
        run.open = (int)rhit->run_open; run.seg_len = rhit->run_seg;
        run.last0 = rhit->run_last0; run.last1 = rhit->run_last1; run.apex = rhit->run_apex;
        ncorners = rhit->icount;
    } else {
        ncorners = rsx_expand_strip_chunk(s_rst_ix, count, rst, state->restart_index,
                                          fan, &run, s_rst_out, cap);
    }
    s_rst_last_carry = carry;
    if (cuts_known && cuts)   /* a raw-byte hit skips the scan, so its cuts are not counted */
        rst_cut_log(fan ? RSX_PRIMITIVE_TRIANGLE_FAN : RSX_PRIMITIVE_TRIANGLE_STRIP,
                    first, count, cuts);
    cont.valid = 1;
    cont.end_first = first + count;
    cont.epoch = state->begin_epoch;
    cont.fp = state->shader_program;
    cont.prim = prim;
    cont.rst_on = rst ? 1u : 0u;
    cont.rst_val = state->restart_index;
    cont.idx_off = state->index_array_offset;
    cont.idx_dma = state->index_array_dma;
    cont.run = run;

    if (rhit) {
        /* Zero-copy arena hit: the strip was never expanded. */
        s_ix_run_valid = 0;
        s_ix_nverts = rhit->kept;
        s_arena_draw = 1; s_arena_vb = rhit->vb_off; s_arena_ib = rhit->ib_off;
        s_dvc_hit++; s_dvc_zc++; s_dvc_k3++;
        s_dvc_reused += rhit->kept;
        s_strip_ix_ok = 1;
        return ncorners;
    }
    /* Indexed form first (vp_ib); otherwise the unindexed expansion below. */
    /* Store the key only for an untruncated expansion (ncorners below the
     * cap): a truncated run would replay wrong under a larger cap. */
    if (strip_ix_emit(state, ncorners, rkeyed, rkeyed && ncorners < cap, rkey, first, count, &run)) {
        s_strip_ix_ok = 1; return ncorners;
    }

    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)BK->vp_parity * VP_BANK_BYTES + BK->vp_vb_offset);
    u32 o = 0;
    vc_begin_draw();
    for (u32 k = 0; k < ncorners; k++) {
        read_vp_vertex_cached(state, s_rst_out[k], &out[o*16]);
        o++;
    }
    BK->vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

static void d3d12_draw_arrays_body(void* ud, u32 primitive, u32 first, u32 count);
/* Round 35: [FIFO-TIME] timed shell. Only the body's early returns are involved, so the shell times the whole call. */
static void d3d12_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    if (!perf_detail_on()) { d3d12_draw_arrays_body(ud, primitive, first, count); return; }
    const uint64_t _t0 = vt_tsc();
    const double _n0 = ft_nested_now();
    d3d12_draw_arrays_body(ud, primitive, first, count);
    s_ft_draw_tsc += vt_tsc() - _t0;
    s_ft_draw_nest += ft_nested_now() - _n0;
}
static void d3d12_draw_arrays_body(void* ud, u32 primitive, u32 first, u32 count)
{
    s_quad2d_pending = 0;
    vf_begin_draw(CUR_RST);
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] arrays callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    if (BK->draw_count >= MAX_DRAWS) maxdraws_warn();   /* frame drops from here */
    /* Log the first 20 calls in detail, then every 1000th to show liveness
     * without flooding. */
    static u64 s_total = 0;
    if (s_total < 20 || (s_total % 1000) == 0) {
        DES_VLOGP("[D3D12] draw_arrays #%llu prim=%u first=%u count=%u\n",
               (unsigned long long)s_total, primitive, first, count);
    }
    s_total++;

    if (!s_d3d.pipeline_ready || !s_d3d.vb_mapped) return;
    if (count == 0 || count > MAX_VERTICES) return;
    vs_arrays(CUR_RST, primitive, count);

    /* QUADS (prim 8) have no D3D12 topology; expand to a triangle list.
     * dbgfont draws all text as quads. Prefer the real vertex-program path
     * (exact position + texcoord): upload raw float4 attrib0 into vp_vb and
     * mark the draw is_vp; render_frame compiles the VP and draws it. Fall
     * back to the frac-approximation textured path if VP resources are absent. */
    if (primitive == RSX_PRIMITIVE_QUADS) {
        s_hud_quad_draws++;
        /* Prefer the real vertex-program path whenever VP resources exist --
         * NOT only when a texture is bound. Requiring tex_bound routed vkcube's
         * UNtextured cube to the fixed-function fallback, which never applies the
         * VP's MVP transform, so the cube was drawn in object space and clipped
         * off-screen. Untextured VP draws now render via the colour PSO. */
        if (s_d3d.vp_vb_mapped && s_d3d.vp_root_sig) {
            u32 rec = BK->vp_vb_offset;
            double _gvt = gp_now();
            const VtSnap _qs = perf_detail_on() ? vt_snap() : (VtSnap){ 0, 0, 0, 0 };
            u32 emitted = upload_quads_vp(CUR_RST, first, count);
            if (perf_detail_on()) vt_quad_end(_qs);
            s_quad2d_pending = emitted != 0;
            gp_vtx_add(_gvt);
            if (!emitted || BK->draw_count >= MAX_DRAWS) s_hud_quad_dropped++;
            if (emitted && BK->draw_count < MAX_DRAWS) {
                D3D12DrawRecord* dr = &BK->draws[BK->draw_count];
                dr->vb_byte_offset = rec;
                dr->from_vc_arena  = 0;
                dr->vertex_count   = emitted;
                dr->topology       = RSX_TOPOLOGY_TRIANGLES;
                dr->textured       = s_d3d.tex_bound;
                dr->is_vp          = 1;
                dr->vtx_bkt        = s_quad_bkt;   /* Round 30 */
                dr->src_prim = primitive; dr->src_first = first; dr->src_count = count;
                dr->fp_addr = CUR_RST ? CUR_RST->shader_program : 0;
                dr->fp_ctrl = rec_fp_ctrl();
                dr->cull = rsx_cull_key(CUR_RST); dr->zs_key = rsx_zs_key(CUR_RST); dr->stencil_ref = CUR_RST ? CUR_RST->stencil_ref : 0;
        dr->begin_epoch = CUR_RST ? CUR_RST->begin_epoch : 0;
            dr->begin_epoch = CUR_RST ? CUR_RST->begin_epoch : 0;
                dr->cmask = 0xF;
                if (CUR_RST) {
                    u32 _cm = CUR_RST->color_mask;
                    dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                              | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                              | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                              | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
                }
                dr->alpha_ctl = 0;
                if (CUR_RST)
                    dr->alpha_ctl = ((CUR_RST->alpha_test_enable ? 1u : 0u) << 16)
                                  | ((CUR_RST->alpha_func & 0xFFu) << 8)
                                  | (CUR_RST->alpha_ref & 0xFFu);
                dr->po_factor = 0; dr->po_bias = 0;
                if (CUR_RST) {
                    const rsx_state* _st = CUR_RST;
                    const u32 _poen =
                        (dr->topology == RSX_TOPOLOGY_POINTS) ? (u32)_st->po_point_en :
                        (dr->topology == RSX_TOPOLOGY_LINES ||
                         dr->topology == RSX_TOPOLOGY_LINE_STRIP) ? (u32)_st->po_line_en
                                                                 : (u32)_st->po_fill_en;
                    if (_poen) { dr->po_factor = _st->po_factor; dr->po_bias = _st->po_bias; }
                }
                { const uint64_t _tt0 = perf_detail_on() ? vt_tsc() : 0; const double _tn0 = _tt0 ? ft_nested_now() : 0.0;   /* Round 35: tex_bind timer */
                  memcpy(dr->tex, s_d3d.cur_texs, sizeof dr->tex);   /* one copy, same type */
                  memset(dr->tex_rt, 0xFF, sizeof dr->tex_rt);       /* -1 = none */
                  if (_tt0) { s_ft_tex_tsc += vt_tsc() - _tt0; s_ft_tex_nest += ft_nested_now() - _tn0; } }
                dr->tex_slot = -1;
                dr->vs_idx = vp_get_vs(CUR_RST);
                dr->is_clear = 0;
                dr->blend = CUR_RST ? CUR_RST->blend_enable : 1;
                dr->blend_key = rsx_blend_key(CUR_RST, dr->blend);
                if (getenv("BLENDDBG")) { static u32 seen[32]; static int ns=0;
                    u32 k = (dr->blend ? 0x80000000u : 0u) | dr->blend_key;
                    int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
                    if (!f && ns<32) { seen[ns++]=k;
                        fprintf(stderr, "[BLEND] enable=%d key=0x%X%c",
                                dr->blend, dr->blend_key, 10); } }
                dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
                dr->rt_pitch = current_rt_pitch();
                dr->rt_fmt = CUR_RST ? CUR_RST->surface_format : 0;
                if (CUR_RST) {
                    dr->vp_x = CUR_RST->viewport_x;
                    dr->vp_y = CUR_RST->viewport_y;
                    dr->vp_w = CUR_RST->viewport_w;
                    dr->vp_h = CUR_RST->viewport_h;
                } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
                dr->cb_slot = BK->draw_count;
                vp_record_cb(BK->draw_count, dr->vs_idx, dr);
                BK->draws[BK->draw_count].occ_tag = zp_stamp();
                BK->draws[BK->draw_count].quad2d = s_quad2d_pending;
                s_quad2d_pending = 0;
                BK->draw_count++;
            }
            return;
        }
        u32 record_offset = BK->vb_offset;
        u32 emitted = upload_quads_from_rsx(first, count);
        s_quad2d_pending = emitted != 0;
        if (emitted == 0) return;
        if (BK->draw_count < MAX_DRAWS) {
            BK->draws[BK->draw_count].vb_byte_offset = record_offset;
            BK->draws[BK->draw_count].vertex_count   = emitted;
            BK->draws[BK->draw_count].topology       = RSX_TOPOLOGY_TRIANGLES;
            BK->draws[BK->draw_count].textured       = s_d3d.tex_bound;
            BK->draws[BK->draw_count].is_vp          = 0;
        BK->draws[BK->draw_count].vtx_bkt = 2;
            BK->draws[BK->draw_count].is_clear       = 0;
            BK->draws[BK->draw_count].rt_off         = 0;
            BK->draws[BK->draw_count].src_prim = 0;
            BK->draws[BK->draw_count].src_first = 0;
            BK->draws[BK->draw_count].src_count = 0;
            BK->draws[BK->draw_count].occ_tag = zp_stamp();
            BK->draws[BK->draw_count].quad2d = s_quad2d_pending;
            s_quad2d_pending = 0;
            BK->draw_count++;
        }
        return;
    }

    /* TRIANGLES (prim 5): same VP-path preference as quads -- the guest's
     * vertex program does the MVP transform (gcm/cube draws its cube this way);
     * the fixed-function fallback below applies no transform, so 3D geometry
     * ends up in object space (invisible/garbage). */
    /* Route TRIANGLES/STRIP/FAN through the VP path (sagemono: LBP draws
     * non-indexed strips/fans), but ONLY when the guest ACTUALLY HAS a vertex
     * program (flOw). The VP path transforms via the guest's VP microcode; with
     * no microcode loaded it transforms nothing and the draw silently produces
     * zero pixels (it also uploads to vp_vb, leaving the fixed-function vb empty).
     * Geometry already in clip space with no VP -- flOw's injected scene -- must
     * go down the fixed-function passthrough below instead. */
    if ((primitive == RSX_PRIMITIVE_TRIANGLES || primitive == RSX_PRIMITIVE_TRIANGLE_STRIP
         || primitive == RSX_PRIMITIVE_TRIANGLE_FAN) &&
        s_d3d.vp_vb_mapped && s_d3d.vp_root_sig &&
        CUR_RST && CUR_RST->vp_ucode_bytes >= 16) {
        u32 rec = BK->vp_vb_offset;
        double _gvt = gp_now();
        u32 emitted = (primitive == RSX_PRIMITIVE_TRIANGLES)
            ? upload_tris_vp(CUR_RST, first, count)
            : upload_strip_vp(CUR_RST, first, count, primitive == RSX_PRIMITIVE_TRIANGLE_FAN);
        gp_vtx_add(_gvt);
        const int arena_nd = s_arena_draw; const u32 arena_nd_vb = s_arena_vb; s_arena_draw = 0;
        /* RSX splits one primitive stream across several DRAW_ARRAYS entries
         * inside a single BEGIN/END (each carries at most 256 vertices), and the
         * hardware concatenates them before assembling primitives. Recording a
         * draw per batch instead regroups the triangles: this title's tub mesh
         * arrives as 128 then 256,256,..., neither a multiple of 3, so every
         * batch after the first was assembled one vertex out of phase -- which
         * rendered as spike triangles with a zero texcoord along the tub rim.
         * The batches land contiguously in the vertex buffer, so extending the
         * previous record is all that is needed to restore the stream. */
        if (emitted && !arena_nd && s_d3d.merge_prev_draw && BK->draw_count > 0 &&
            s_d3d.merge_first_end == first) {
            D3D12DrawRecord* pv = &BK->draws[BK->draw_count - 1];
            u32 fpnow = CUR_RST
                        ? CUR_RST->shader_program : 0;
            if (pv->is_vp && !pv->indexed && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
                pv->fp_addr == fpnow && primitive == RSX_PRIMITIVE_TRIANGLES &&
                pv->begin_epoch == (CUR_RST
                                    ? CUR_RST->begin_epoch : 0) &&
                !pv->from_vc_arena &&
                pv->vb_byte_offset + pv->vertex_count * rsx_vtx_stride(pv->vtx_bkt) == rec && pv->vtx_bkt == 2u) {
                pv->vertex_count += emitted;
                s_d3d.merge_first_end = first + count;
                return;
            }
        }
        if (emitted && BK->draw_count < MAX_DRAWS) {
            /* Parity-loss detection: a contiguous strip/fan split across
             * draw calls re-pairs its triangles from t=0 (strip_split_check). */
            strip_split_check(primitive, first, count, 0, "arrays");
            D3D12DrawRecord* dr = &BK->draws[BK->draw_count];
            dr->vb_byte_offset = arena_nd ? arena_nd_vb * 256u : rec;
            dr->from_vc_arena  = arena_nd ? 1 : 0;
            dr->vertex_count   = emitted;
            dr->topology       = RSX_TOPOLOGY_TRIANGLES;
            dr->textured       = s_d3d.tex_bound;
            dr->is_vp          = 1;
            dr->vtx_bkt        = 2;   /* triangle path: always 256 B */
            dr->src_prim = primitive; dr->src_first = first; dr->src_count = count;
            dr->fp_addr = CUR_RST ? CUR_RST->shader_program : 0;
            dr->fp_ctrl = rec_fp_ctrl();
            dr->cull = rsx_cull_key(CUR_RST); dr->zs_key = rsx_zs_key(CUR_RST); dr->stencil_ref = CUR_RST ? CUR_RST->stencil_ref : 0;
        dr->begin_epoch = CUR_RST ? CUR_RST->begin_epoch : 0;
            dr->begin_epoch = CUR_RST ? CUR_RST->begin_epoch : 0;
            dr->cmask = 0xF;
            if (CUR_RST) {
                u32 _cm = CUR_RST->color_mask;
                dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                          | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                          | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                          | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
            }
            dr->alpha_ctl = 0;
            if (CUR_RST)
                dr->alpha_ctl = ((CUR_RST->alpha_test_enable ? 1u : 0u) << 16)
                              | ((CUR_RST->alpha_func & 0xFFu) << 8)
                              | (CUR_RST->alpha_ref & 0xFFu);
            dr->po_factor = 0; dr->po_bias = 0;
            if (CUR_RST) {
                const rsx_state* _st = CUR_RST;
                const u32 _poen =
                    (dr->topology == RSX_TOPOLOGY_POINTS) ? (u32)_st->po_point_en :
                    (dr->topology == RSX_TOPOLOGY_LINES ||
                     dr->topology == RSX_TOPOLOGY_LINE_STRIP) ? (u32)_st->po_line_en
                                                             : (u32)_st->po_fill_en;
                if (_poen) { dr->po_factor = _st->po_factor; dr->po_bias = _st->po_bias; }
            }
            { const uint64_t _tt0 = perf_detail_on() ? vt_tsc() : 0; const double _tn0 = _tt0 ? ft_nested_now() : 0.0;   /* Round 35: tex_bind timer */
              memcpy(dr->tex, s_d3d.cur_texs, sizeof dr->tex);   /* one copy, same type */
              memset(dr->tex_rt, 0xFF, sizeof dr->tex_rt);       /* -1 = none */
              if (_tt0) { s_ft_tex_tsc += vt_tsc() - _tt0; s_ft_tex_nest += ft_nested_now() - _tn0; } }
            dr->tex_slot = -1;
            dr->vs_idx = vp_get_vs(CUR_RST);
            dr->is_clear = 0;
            dr->blend = CUR_RST ? CUR_RST->blend_enable : 1;
            dr->blend_key = rsx_blend_key(CUR_RST, dr->blend);
            dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
            dr->rt_pitch = current_rt_pitch();
            dr->rt_fmt = CUR_RST ? CUR_RST->surface_format : 0;
            if (CUR_RST) {
                dr->vp_x = CUR_RST->viewport_x;
                dr->vp_y = CUR_RST->viewport_y;
                dr->vp_w = CUR_RST->viewport_w;
                dr->vp_h = CUR_RST->viewport_h;
            } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
            dr->cb_slot = BK->draw_count;
                vp_record_cb(BK->draw_count, dr->vs_idx, dr);
            BK->draws[BK->draw_count].occ_tag = zp_stamp();
            BK->draws[BK->draw_count].quad2d = s_quad2d_pending;
            s_quad2d_pending = 0;
            BK->draw_count++;
            /* Anchor for merging the next DRAW_ARRAYS batch of this stream. */
            s_d3d.merge_prev_draw  = (primitive == RSX_PRIMITIVE_TRIANGLES);
            s_d3d.merge_first_end  = first + count;
        }
        return;
    }
    s_d3d.merge_prev_draw = 0;   /* any other primitive breaks the stream */

    u32 topo = (u32)rsx_primitive_topology(primitive);
    if (topo == RSX_TOPOLOGY_UNSUPPORTED) {
        /* Other primitives still needing index-buffer conversion
         * (line loops, triangle fans) — skip rather than draw wrong. */
        static int s_skipped_nontri = 0;
        if (s_skipped_nontri < 3) {
            printf("[D3D12] draw_arrays: skipping prim=%u (needs index conversion)\n",
                   primitive);
            s_skipped_nontri++;
        }
        return;
    }

    u32 record_offset = BK->vb_offset;
    u32 actual_count  = upload_vertices_from_rsx(first, count);
    if (actual_count == 0) return;

    if (BK->draw_count < MAX_DRAWS) {
        BK->draws[BK->draw_count].vb_byte_offset = record_offset;
        BK->draws[BK->draw_count].vertex_count   = actual_count;
        BK->draws[BK->draw_count].topology       = topo;
        BK->draws[BK->draw_count].textured       = 0;
        BK->draws[BK->draw_count].is_vp          = 0;
        BK->draws[BK->draw_count].vtx_bkt = 2;
        BK->draws[BK->draw_count].is_clear       = 0;
        BK->draws[BK->draw_count].rt_off         = 0;
        BK->draws[BK->draw_count].src_prim = 0;
        BK->draws[BK->draw_count].src_first = 0;
        BK->draws[BK->draw_count].src_count = 0;
        BK->draws[BK->draw_count].occ_tag = zp_stamp();
        BK->draws[BK->draw_count].quad2d = s_quad2d_pending;
        s_quad2d_pending = 0;
        BK->draw_count++;
    }
}

static void d3d12_draw_indexed_body(void* ud, u32 primitive, u32 first, u32 count);
/* Round 35: [FIFO-TIME] timed shell. Only the body's early returns are involved, so the shell times the whole call. */
static void d3d12_draw_indexed(void* ud, u32 primitive, u32 first, u32 count)
{
    if (!perf_detail_on()) { d3d12_draw_indexed_body(ud, primitive, first, count); return; }
    const uint64_t _t0 = vt_tsc();
    const double _n0 = ft_nested_now();
    d3d12_draw_indexed_body(ud, primitive, first, count);
    s_ft_draw_tsc += vt_tsc() - _t0;
    s_ft_draw_nest += ft_nested_now() - _n0;
}
static void d3d12_draw_indexed_body(void* ud, u32 primitive, u32 first, u32 count)
{
    s_quad2d_pending = 0;
    vf_begin_draw(CUR_RST);
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] indexed callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    if (BK->draw_count >= MAX_DRAWS) maxdraws_warn();   /* frame drops from here */
    static int log_count = 0;
    if (log_count < 8) {
        printf("[D3D12] draw_indexed(prim=%u, first=%u, count=%u)\n",
               primitive, first, count);
        log_count++;
    }
    if (!s_d3d.pipeline_ready) return;
    if (count == 0 || count > MAX_VERTICES) return;
    if (!s_d3d.vp_vb_mapped || !s_d3d.vp_root_sig) return;

    /* Expand through the VP path (indices resolved CPU-side): QUADS -> two
     * triangles per quad, TRIANGLES straight through, STRIP/FAN -> triangle
     * list. Other primitives are skipped rather than drawn wrong. */
    u32 emitted = 0;
    u32 rec = BK->vp_vb_offset;
    const long long vs_t0 = vs_begin_indexed(CUR_RST, primitive, first, count);
    const double _gvt = gp_now();
    int ix_used = 0, ix_cont = 0;
    const u32 ib0 = BK->vp_ib_offset;
    if (primitive == RSX_PRIMITIVE_TRIANGLES && ix_on()) {
        ix_cont = ix_can_continue(first);
        emitted = upload_tris_vp_ix(CUR_RST, first, count, ix_cont);
        ix_used = emitted != 0;
    }
    if (ix_used) { /* the indexed run took it */ }
    else if (primitive == RSX_PRIMITIVE_QUADS) {
        const VtSnap _qs = perf_detail_on() ? vt_snap() : (VtSnap){ 0, 0, 0, 0 };
        emitted = upload_quads_vp_indexed(CUR_RST, first, count);
        if (perf_detail_on()) vt_quad_end(_qs);
    }
    else if (primitive == RSX_PRIMITIVE_TRIANGLES)    emitted = upload_tris_vp_indexed(CUR_RST, first, count);
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_STRIP) {
        emitted = upload_strip_vp_indexed(CUR_RST, first, count, 0);
        ix_used = s_strip_ix_ok;
    }
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_FAN) {
        emitted = upload_strip_vp_indexed(CUR_RST, first, count, 1);
        ix_used = s_strip_ix_ok;
    }
    else {
        static int _skip = 0;
        if (PS3_LOG_FIRST(_skip, 3))
            printf("[D3D12] draw_indexed: skipping prim=%u (not wired)\n", primitive);
        return;
    }
    const int arena_ix = s_arena_draw; const u32 arena_ix_vb = s_arena_vb, arena_ix_ib = s_arena_ib; s_arena_draw = 0;
    gp_vtx_add(_gvt);
    vs_end(vs_t0, emitted);
    if (ix_used && ix_cont) {          /* a batch of the previous record's run */
        D3D12DrawRecord* pv = &BK->draws[BK->draw_count - 1];
        pv->index_count += emitted;
        pv->vertex_count = s_ix_nverts;
        s_d3d.merge_first_end = first + count;
        return;
    }
    /* Same BEGIN/END batch concatenation as the non-indexed path: this title's
     * fluid arrives as ~3000 DRAW_INDEX_ARRAY batches of 256, and 256 is not a
     * multiple of 3, so every batch after the first assembled out of phase. */
    if (emitted && !ix_used && s_d3d.merge_prev_draw && BK->draw_count > 0 &&
        s_d3d.merge_first_end == first && primitive == RSX_PRIMITIVE_TRIANGLES &&
        !BK->draws[BK->draw_count - 1].indexed) {
        D3D12DrawRecord* pv = &BK->draws[BK->draw_count - 1];
        u32 fpnow = CUR_RST
                    ? CUR_RST->shader_program : 0;
        if (pv->is_vp && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
            pv->fp_addr == fpnow &&
            pv->begin_epoch == (CUR_RST
                                ? CUR_RST->begin_epoch : 0) &&
            !pv->from_vc_arena &&
            pv->vb_byte_offset + pv->vertex_count * rsx_vtx_stride(pv->vtx_bkt) == rec &&
            pv->vtx_bkt == ((primitive == RSX_PRIMITIVE_QUADS && !ix_used && !arena_ix) ? s_quad_bkt : 2u)) {
            pv->vertex_count += emitted;
            s_d3d.merge_first_end = first + count;
            return;
        }
    }
    if (emitted && BK->draw_count < MAX_DRAWS) {
        /* Parity-loss detection for indexed strips/fans (strip_split_check). */
        strip_split_check(primitive, first, count, s_rst_last_carry, "indexed");
        D3D12DrawRecord* dr = &BK->draws[BK->draw_count];
        dr->vb_byte_offset = rec;
        dr->from_vc_arena  = 0;
        dr->vertex_count   = emitted;
        dr->src_prim = primitive; dr->src_first = first; dr->src_count = count;
        dr->indexed        = ix_used;
        if (ix_used) {
            dr->vb_byte_offset = s_ix_vbase * VP_VERT_STRIDE;
            dr->vertex_count   = s_ix_nverts;
            dr->ib_first       = ib0;
            dr->index_count    = emitted;
        }
        if (arena_ix) { dr->from_vc_arena = 1; dr->vb_byte_offset = arena_ix_vb * 256u; dr->ib_first = arena_ix_ib; }
        dr->topology       = RSX_TOPOLOGY_TRIANGLES;
        dr->textured       = s_d3d.tex_bound;
        dr->is_vp          = 1;
        dr->vtx_bkt        = (primitive == RSX_PRIMITIVE_QUADS && !ix_used && !arena_ix) ? s_quad_bkt : 2u;
        dr->fp_addr = CUR_RST ? CUR_RST->shader_program : 0;
        dr->fp_ctrl = rec_fp_ctrl();
        dr->cull = rsx_cull_key(CUR_RST); dr->zs_key = rsx_zs_key(CUR_RST); dr->stencil_ref = CUR_RST ? CUR_RST->stencil_ref : 0;
        dr->begin_epoch = CUR_RST ? CUR_RST->begin_epoch : 0;
        dr->cmask = 0xF;
        if (CUR_RST) {
            u32 _cm = CUR_RST->color_mask;
            dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                      | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                      | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                      | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
        }
        dr->alpha_ctl = 0;
        if (CUR_RST)
            dr->alpha_ctl = ((CUR_RST->alpha_test_enable ? 1u : 0u) << 16)
                          | ((CUR_RST->alpha_func & 0xFFu) << 8)
                          | (CUR_RST->alpha_ref & 0xFFu);
        dr->po_factor = 0; dr->po_bias = 0;
        if (CUR_RST) {
            const rsx_state* _st = CUR_RST;
            const u32 _poen =
                (dr->topology == RSX_TOPOLOGY_POINTS) ? (u32)_st->po_point_en :
                (dr->topology == RSX_TOPOLOGY_LINES ||
                 dr->topology == RSX_TOPOLOGY_LINE_STRIP) ? (u32)_st->po_line_en
                                                         : (u32)_st->po_fill_en;
            if (_poen) { dr->po_factor = _st->po_factor; dr->po_bias = _st->po_bias; }
        }
        { const uint64_t _tt0 = perf_detail_on() ? vt_tsc() : 0; const double _tn0 = _tt0 ? ft_nested_now() : 0.0;   /* Round 35: tex_bind timer */
          memcpy(dr->tex, s_d3d.cur_texs, sizeof dr->tex);   /* one copy, same type */
          memset(dr->tex_rt, 0xFF, sizeof dr->tex_rt);       /* -1 = none */
          if (_tt0) { s_ft_tex_tsc += vt_tsc() - _tt0; s_ft_tex_nest += ft_nested_now() - _tn0; } }
        dr->tex_slot = -1;
        dr->vs_idx = vp_get_vs(CUR_RST);
        dr->is_clear = 0;
        dr->blend = CUR_RST ? CUR_RST->blend_enable : 1;
        dr->blend_key = rsx_blend_key(CUR_RST, dr->blend);
        dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt); rec_zeta(dr);
        dr->rt_pitch = current_rt_pitch();
        dr->rt_fmt = CUR_RST ? CUR_RST->surface_format : 0;
        if (CUR_RST) {
            dr->vp_x = CUR_RST->viewport_x;
            dr->vp_y = CUR_RST->viewport_y;
            dr->vp_w = CUR_RST->viewport_w;
            dr->vp_h = CUR_RST->viewport_h;
        } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; }
        dr->cb_slot = BK->draw_count;
                vp_record_cb(BK->draw_count, dr->vs_idx, dr);
        BK->draws[BK->draw_count].occ_tag = zp_stamp();
        BK->draws[BK->draw_count].quad2d = s_quad2d_pending;
        s_quad2d_pending = 0;
        BK->draw_count++;
        /* Anchor for merging the next batch of this indexed stream. */
        s_d3d.merge_prev_draw = (primitive == RSX_PRIMITIVE_TRIANGLES);
        s_d3d.merge_first_end = first + count;
    }
}

static void d3d12_bind_texture(void* ud, u32 unit, const rsx_texture_state* tex)
{
    (void)ud;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    u32 width  = (tex->image_rect >> 16) & 0xFFFF;
    u32 height = tex->image_rect & 0xFFFF;
    u32 format = (tex->format >> 8) & 0xFF;
    u32 offset = tex->offset;
    /* CUBEDBG=1: NV4097_SET_TEXTURE_FORMAT bit 2 is the cubemap flag, and the
     * line above throws it away with the rest of the low byte. Nothing in this
     * backend handles cube textures, so a cubemap bound for an environment
     * reflection is sampled as a plain 2D image -- which is what the chrome
     * faucet's black patches and banded escutcheons look like. */
    { static int cd = -1;
      if (cd < 0) { const char* e = getenv("CUBEDBG"); cd = e ? atoi(e) : 0; }
      if (cd && (tex->format & 4)) {
          static u32 seen[8]; static int ns = 0; int known = 0;
          for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
          if (!known && ns < 8) { seen[ns++] = offset;
              fprintf(stderr, "[CUBE] unit=%u offset=0x%08X %ux%u fmt=0x%02X"
                              " raw_format=0x%08X (cubemap bit SET)%c",
                      unit, offset, width, height, format, tex->format, 10); }
      } }

    static int log_count = 0;
    if (log_count < 10) {
        printf("[D3D12] bind_texture(unit=%u, offset=0x%X, fmt=0x%02X, %ux%u)\n",
               unit, offset, format, width, height);
        log_count++;
    }
    /* MOVIE_BIND=1: trace movie-plane binds (640x360 Y / 320x180 U/V) with the
     * resolved EA + a content probe -- used to diagnose the Bink frame-buffer
     * ring mismatch (the draw binds a cleared buffer 0x4D80 before the one the
     * decoder actually fills). */
    if (env_on("MOVIE_BIND", &s_env_movie_bind) &&
        ((width == 640 && height == 360) || (width == 320 && height == 180))) {
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        static int _mv = 0; if (PS3_LOG_FIRST(_mv, 24)) {
            /* Resolve the SAME raw offset both ways -- as LOCAL (VRAM) and as MAIN
             * (IO-mapped) -- and count nonzero bytes over the whole plane for each.
             * If the plane the game declares (loc bits fmt&3) is zero but the OTHER
             * pool has content, the decoder wrote to a different memory space than
             * our texture resolve picked (the local-vs-main mismatch). */
            u32 loc = tex->format & 3;               /* 1=LOCAL, 2=MAIN */
            u32 ea_loc  = cellGcmResolveLocated(1, offset);
            u32 ea_main = cellGcmResolveLocated(0, offset);
            u32 plane = width * height;
            u32 nz_loc = 0, nz_main = 0;
            if (vm_base) for (u32 i = 0; i < plane; i += 137) {
                if (vm_base[ea_loc  + i]) nz_loc++;
                if (vm_base[ea_main + i]) nz_main++;
            }
            fprintf(stderr, "[mv-bind] unit=%u fmt=0x%02X loc=%u %ux%u off=0x%X | LOCAL ea=0x%08X nz=%u | MAIN ea=0x%08X nz=%u\n",
                    unit, format, loc, width, height, offset,
                    ea_loc, nz_loc, ea_main, nz_main);
        }
    }

    /* Declared state for EVERY bind attempt, whatever the format (recorded
     * before the early return below): [TEXALL]/[TEX11] then tell "guest
     * never wrote this unit" (fmt=0) from "declared, but the format
     * whitelist rejected it" (fmt!=0, set=0) and "declared without
     * image_rect" (fmt!=0, w=0, set=0). The draw path is unchanged -- set
     * and off are still written only inside the whitelist below. */
    if (unit < 16) {
        s_d3d.cur_texs[unit].raw = offset;
        s_d3d.cur_texs[unit].w = width; s_d3d.cur_texs[unit].h = height;
        s_d3d.cur_texs[unit].fmt = format;
        s_d3d.cur_texs[unit].cube  = (tex->format & 4) ? 1 : 0;
        s_d3d.cur_texs[unit].mips  = (tex->format >> 16) & 0xFFFFu;
        s_d3d.cur_texs[unit].dim   = (tex->format >> 4) & 0xFu;
    }

    if (!vm_base || width == 0 || height == 0) return;

    /* Record the currently-bound atlas so subsequent quad draws sample it. The
     * actual GPU upload happens in render_frame (we have no open command list
     * here). Only the 8-bit single-channel font atlas (B8, RSX fmt base 0x81 /
     * as-seen 0xA1 with the LN flag) is wired up so far; other formats fall
     * back to untextured. */
    u32 base_fmt = format & 0x9F;   /* strip LN(0x20)/UN(0x40) flags */
    /* VP path: record the latest bound texture (any supported format) so draws
     * can carry it per-draw. Location bits (format[1:0]): 1 = LOCAL, 2 = MAIN. */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (unit < 16 &&
        (base_fmt == 0x81 /* B8 */ || base_fmt == 0x85 /* A8R8G8B8 */ ||
         base_fmt == 0x8B /* G8B8: LBP's font atlas */ ||
         (base_fmt >= 0x86 && base_fmt <= 0x88) /* DXT1/23/45 */ ||
         base_fmt == 0x9A /* W16Z16Y16X16 half-float: RTT intermediates */ ||
         base_fmt == 0x9E /* D8R8G8B8: same 4-bpp image as 0x85, alpha opaque
                           * (u11..u14 world irradiance cubemaps; the layout
                           * module already classifies 0x9E with 0x85 and forces
                           * alpha to 0xFF in rsx_texture_decode) */ ||
         base_fmt == 0x90 && tex_depth_on() ||  /* TEX_DEPTH=1 u7 follow-up */
         base_fmt == 0x9C || base_fmt == 0x9B))  /* X32_FLOAT / W32Z32Y32X32:
                                                  * HDR luminance chain targets */ {
        /* TEX_RESOLVE_AUTO=1: resolve through the page tables (local-page map
         * then IO table) instead of trusting the format's location bits. A
         * texture the guest built in main memory but tagged local resolves to
         * untouched VRAM and samples as all-zero -- geometry renders, flat. */
        { static int _ra = -1; if (_ra < 0) _ra = getenv("TEX_RESOLVE_AUTO") ? 1 : 0;
          extern u32 cellGcmResolveIO(u32);
          u32 _r = 0;
          if (_ra) _r = cellGcmResolveIO(offset);          /* IO table first */
          if (!_r) _r = cellGcmResolveLocated((tex->format & 3) == 1, offset);
          /* TEX_PROBE=1: the location bits are not always right. This title
           * binds its menu textures with a location that resolves into main
           * memory, where the bytes are all zero, while the same raw offset
           * resolved as LOCAL lands on real data -- so 100k menu draws sample
           * black and the menu never appears. When the chosen resolution is
           * empty over a sample and the other one is not, take the other. */
          { static int _tp = -1;
            if (_tp < 0) _tp = getenv("TEX_PROBE") ? 1 : 0;
            if (_tp && vm_base && _r) {
                u32 alt = cellGcmResolveLocated((tex->format & 3) != 1, offset);
                if (alt && alt != _r && alt < 0xE0000000u && _r < 0xE0000000u) {
                    u32 span = width * height / 2;
                    if (span > 4096) span = 4096;
                    u32 nz_r = 0, nz_a = 0;
                    for (u32 i = 0; i < span; i += 7) {
                        if (vm_base[_r  + i]) nz_r++;
                        if (vm_base[alt + i]) nz_a++;
                    }
                    if (nz_r == 0 && nz_a > 0) {
                        static u32 seen[32]; static int ns = 0; int known = 0;
                        for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
                        if (!known && ns < 32) { seen[ns++] = offset;
                            fprintf(stderr, "[TEX_PROBE] 0x%08X: %s empty, using %s"
                                            " (%u non-zero)%c", offset,
                                    ((tex->format & 3) == 1) ? "local" : "main",
                                    ((tex->format & 3) == 1) ? "main" : "local",
                                    nz_a, 10); }
                        _r = alt;
                    }
                }
            } }
          s_d3d.cur_texs[unit].off = _r; }
        s_d3d.cur_texs[unit].raw = offset;
        s_d3d.cur_texs[unit].w = width; s_d3d.cur_texs[unit].h = height;
        s_d3d.cur_texs[unit].fmt = format;   /* full byte: LN(0x20)/UN(0x40) kept */
        s_d3d.cur_texs[unit].ctrl1 = tex->control1;
        s_d3d.cur_texs[unit].cube  = (tex->format & 4) ? 1 : 0;
        s_d3d.cur_texs[unit].mips  = (tex->format >> 16) & 0xFFFFu;
        s_d3d.cur_texs[unit].dim   = (tex->format >> 4) & 0xFu;
        s_d3d.cur_texs[unit].addr   = tex->address;
        s_d3d.cur_texs[unit].filter = tex->filter;
        s_d3d.cur_texs[unit].ctrl0  = tex->control0;
        s_d3d.cur_texs[unit].border = tex->border_color;
        if (env_str("TEXFMTDBG", &s_env_texfmtdbg)) { static u32 seen[64]; static int ns=0;
            u32 k = (unit<<24) | (((tex->format>>8) & 0xFFu)<<16) | (width & 0xFFFFu);
            int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
            if (!f && ns < 64) { seen[ns++]=k;
                fprintf(stderr, "[TEXFMT] unit=%u fmt=0x%02X %ux%u mips=%u cube=%d off=0x%X%c",
                        unit, (tex->format >> 8) & 0xFFu, width, height,
                        (tex->format>>16)&0xFFFFu, (tex->format&4)?1:0, offset, 10); } }
        if (base_fmt == 0x90) { static int _tdl = 0;
            if (PS3_LOG_FIRST(_tdl, 3))
                fprintf(stderr, "[TEX-DEPTH] unit=%u DEPTH24_D8 %ux%u off=0x%X bound via TEX_DEPTH=1%c",
                        unit, width, height, offset, 10); }
        s_d3d.cur_texs[unit].set = 1;
    } else if (unit < 16 && width && height) {
        /* [TEX-REJ] one-time per (format,unit): anything the accept list above
         * refuses -- the remaining shader/reflection formats still show up here
         * on the first draw that offers them, across all 108 fragment programs.
         * base = fmt & 0x9F is the format the backend's decode/descriptors
         * branch on (remap bits 6-7 stay in fmt; cube is separate in ctrl1). */
        static u32 s_rej_seen[16][256];
        if (!s_rej_seen[unit][base_fmt]) {
            s_rej_seen[unit][base_fmt] = 1;
            fprintf(stderr, "[TEX-REJ] fmt=0x%02X base=0x%02X %ux%u cube=%d unit=%u off=0x%X%c",
                    format, base_fmt, width, height,
                    (tex->format & 4) ? 1 : 0, unit, offset, 10);
        }
    }
    if (base_fmt == 0x81 /* B8 */) {
        s_d3d.tex_src_offset = cellGcmResolveLocated((tex->format & 3) == 1, offset);
        s_d3d.tex_w     = width;     /* consumer compares against tex_res_w */
        s_d3d.tex_h     = height;
        s_d3d.tex_bound = 1;
        s_d3d.tex_gen++;             /* consumer re-uploads when gen != tex_done_gen */
    } else {
        s_d3d.tex_bound = 0;
    }
}

static void d3d12_set_vertex_attribs(void* ud, const rsx_state* state)
{
    (void)ud;
    CUR_RST = state;

    /* Every layout this title draws with, deduped and on by default (see
     * vp_attrs_dbg) -- called here so indexed/list/strip paths all report. */
    vp_attrs_dbg(state);

    /* Log enabled vertex attributes for debugging. RSX_VTXDBG=<N> raises the
     * cap: the fixed 5 were all consumed by boot-time setup, so the layouts the
     * real draws use were never printed. */
    static int log_count = 0, log_cap = -1;
    if (log_cap < 0) { const char* e = getenv("RSX_VTXDBG"); log_cap = e ? atoi(e) : 5; }
    if (log_count < log_cap) {
        printf("[D3D12] set_vertex_attribs:\n");
        for (int i = 0; i < 16; i++) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[i];
            if (a->enabled) {
                const char* type_name = "?";
                switch (a->type) {
                case 1: type_name = "snorm16"; break;
                case 2: type_name = "float32"; break;
                case 3: type_name = "float16"; break;
                case 4: type_name = "ubyte"; break;
                case 5: type_name = "s16"; break;
                case 7: type_name = "ubyte256"; break;
                }
                printf("  attrib[%d]: %s x%u, stride=%u, offset=0x%X\n",
                       i, type_name, a->size, a->stride, a->offset);
            }
        }
        log_count++;
    }
}

static void d3d12_set_shader(void* ud, const rsx_state* state)
{
    (void)ud;
    CUR_RST = state;

    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_shader: fp_addr=0x%08X, vp_load=%u, output_mask=0x%08X\n",
               state->fragment_program_addr, state->transform_program_load,
               state->vertex_attrib_output_mask);
        log_count++;
    }

    /* TODO: Look up or compile a PSO matching this shader combination.
     * For now we use the basic vertex-colored PSO for everything. */
}

static void d3d12_set_blend(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: modify PSO blend state or use dynamic state.
     * D3D12 requires PSO recreation for blend state changes,
     * so we'd need a PSO cache keyed by blend configuration. */
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_blend(enable=%d, sfactor=0x%X, dfactor=0x%X)\n",
               state->blend_enable, state->blend_sfactor, state->blend_dfactor);
        log_count++;
    }
}

static void d3d12_set_depth_stencil(void* ud, const rsx_state* state)
{
    (void)ud;
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_depth_stencil(depth=%d, stencil=%d, func=0x%X)\n",
               state->depth_test_enable, state->stencil_test_enable,
               state->depth_func);
        log_count++;
    }
}

/* ---------------------------------------------------------------------------
 * Backend registration
 * -----------------------------------------------------------------------*/

static rsx_backend s_d3d12_backend = {0};

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

#ifdef PS3RECOMP_UWP
void rsx_d3d12_backend_ui_handles(void** device, void** cmd_queue, void** swap_chain)
{
    if (device)     *device = (void*)s_d3d.device;
    if (cmd_queue)  *cmd_queue = (void*)s_d3d.cmd_queue;
    if (swap_chain) *swap_chain = (void*)s_d3d.swap_chain;
}
#endif

/* Internal resolution scale (DES_RES_SCALE, fallback LD_RES_SCALE; 1.0 = off). Read once, logged
 * once. Applied to offscreen colour and depth targets that pass the rules in rsx_res_scale.h:
 * off_rt_get / off_ds_get allocate them at host size, the draw viewport and scissor scale with
 * them, and the display surfaces are never scaled. At 1.0 nothing changes. */
static int   s_res_scale_latched;    /* 0 until the first d3d12_res_scale() after a game launch */
static float s_res_scale = 1.0f;

float d3d12_res_scale(void)
{
    if (!s_res_scale_latched) {
        /* DES_RES (named) wins, then DES_RES_SCALE, then LD_RES_SCALE; unset / auto -> 1.0x. Read on the first
         * use, after des.ini (see rsx_res_scale_from_env in rsx_res_scale.h). */
        s_res_scale = rsx_res_scale_from_env();
        s_res_scale_latched = 1;
        printf("[D3D12] internal resolution scale: %.2fx\n", s_res_scale);
    }
    return s_res_scale;
}

/* Called once, right after des.ini has been applied: re-resolves DES_RES / DES_RES_SCALE / LD_RES_SCALE and the
 * DES_TEXPACK* knobs from the now-final environment. Safe to call before the backend exists. */
void rsx_d3d12_on_game_launch(void)
{
    /* DES_VSYNC / D3D12_VSYNC from the post-des.ini environment (see d3d12_vsync_off). */
    d3d12_vsync_refresh();
    printf("[D3D12] vsync: %s\n", s_vsync_off ? "off" : "on");
    des_aniso_refresh();   /* DES_ANISO: mipmapped samplers only (see rsx_sampler_desc) */
    s_res_scale_latched = 0;
    (void)d3d12_res_scale();
    /* DES_AA / DES_SHARPEN / DES_GAMMA / DES_COLOR (des.ini, read after the file loads): all off by
     * default. Re-read on every launch; when none is active, the post resources are released. */
    { static int s_aa_logged = 0;
      rsx_post_cfg_from_env_ex(&s_post_cfg, getenv("DES_AA"), getenv("DES_SHARPEN"), getenv("DES_GAMMA"),
                               getenv("DES_COLOR"), getenv("DES_FRACTURED"));
      s_post_on = rsx_post_active(&s_post_cfg);
      /* Round 75: the Display page starts from these values. The stored gamma is in percent (50..200). */
      des_live_visuals_init(s_post_cfg.color, s_post_cfg.aa, s_post_cfg.sharpen,
                            (int)(s_post_cfg.gamma * 100.0f + 0.5f), s_post_cfg.fractured,
                            des_live_hud_from_env(getenv("DES_HUD"), getenv("HUD")));
      if (!s_aa_logged) {
          s_aa_logged = 1;
          printf("[D3D12] anti-aliasing: %s\n", rsx_post_aa_name(s_post_cfg.aa));
      }
      printf("[D3D12] post-process: aa=%s sharpen=%s gamma=%.2f color=%s fractured=%d (active=%d)\n",
             rsx_post_aa_name(s_post_cfg.aa), rsx_post_sharpen_name(s_post_cfg.sharpen), s_post_cfg.gamma,
             rsx_post_color_name(s_post_cfg.color), s_post_cfg.fractured, s_post_on);
      if (!s_post_on) post_release(); }
    /* DES_OCCLUSION (fallback LD_OCCLUSION), default on; =0 keeps the old 0xFFFF ZPASS report. */
    { const char* e = getenv("DES_OCCLUSION");
      if (!e) e = getenv("LD_OCCLUSION");
      s_zp_armed = !(e && *e == '0');
      g_gcm_zpass_by_host = s_zp_armed;
      g_rsx_engine_method_observer = s_zp_armed ? zp_method : NULL;
      static int s_zp_logged = 0;
      if (!s_zp_logged) {
          s_zp_logged = 1;
          printf("[D3D12] GPU occlusion queries (ZPASS): %s\n", s_zp_armed ? "on" : "off");
      } }
    s_texpack_ready = 0;
    texpack_init();
}

/* Host size of a guest offscreen target at the current scale (see rsx_res_scale.h). */
int d3d12_scale_target(u32 w, u32 h, int float_readback, u32* out_w, u32* out_h)
{
    return rsx_res_scale_target(w, h, float_readback, d3d12_res_scale(), out_w, out_h);
}

int rsx_d3d12_backend_init(u32 width, u32 height, const char* title)
{
#ifdef PS3RECOMP_UWP
    /* UWP: the IFrameworkView shell creates the D3D12 device + swap chain on
     * the UI thread (CreateSwapChainForCoreWindow binds to the CoreWindow's
     * dispatcher, so it must run there; the ~250 ms Xbox activation watchdog
     * makes a UI-thread swap chain mandatory). frame_clock then calls this on
     * the frame-clock thread -- make it a no-op so the swap chain is not
     * recreated off the UI thread. width/height here are the frame clock's
     * defaults; the shell passes the real HDMI resolution to its own init. */
    if (s_d3d.initialized) return FAILED((HRESULT)rsx_d3d12_backend_device_status()) ? -1 : 0;
#endif
#ifdef PS3RECOMP_UWP
    IUnknown* core_window = s_d3d.core_window;
#endif
    memset(&s_d3d, 0, sizeof(s_d3d));
#ifdef PS3RECOMP_UWP
    s_d3d.core_window = core_window; /* preserve the shell's owned hand-off */
#endif
    D3D_LOG("[D3D12] rsx_d3d12_backend_init: %ux%u\n", width, height);
    s_d3d.width = width;
    s_d3d.height = height;
    s_d3d.clear_color[0] = 0.0f;
    s_d3d.clear_color[1] = 0.0f;
    s_d3d.clear_color[2] = 0.1f;
    s_d3d.clear_color[3] = 1.0f;

    /* Debug: dump the first N presented frames to BMP if CELLMARK_DUMP is set
     * (its numeric value when > 1, else 24). */
    {
        const char* dv = getenv("CELLMARK_DUMP");
        int n = dv ? atoi(dv) : 0;
        s_d3d.dump_frames_left = dv ? (n > 1 ? n : 24) : 0;
        /* CELLMARK_DUMP_SKIP=N: ignore the first N presents before dumping.
         * The opening frames are the loading screen; the interesting content
         * only appears once the sim SPUs have advanced the scene. */
        { const char* sv = getenv("CELLMARK_DUMP_SKIP");
          s_d3d.dump_skip_left = sv ? atoi(sv) : 0; }
    }

    /* Create window */
    {
        extern char g_rsx_title_base[128];
        snprintf(g_rsx_title_base, sizeof(g_rsx_title_base), "%s",
                 title ? title : "ps3recomp");
    }
    s_d3d.hwnd = create_window(width, height, title);
    if (!s_d3d.hwnd) {
        D3D_LOG("[D3D12] ERROR: create_window/CoreWindow hand-off failed (0x%08lX)\n",
                (unsigned long)E_HANDLE);
        return -1;
    }

    /* Initialize D3D12 */
    if (init_d3d12(width, height) != 0) {
        D3D_LOG("[D3D12] ERROR: D3D12 initialization failed (see exact step above)\n");
        return -1;
    }

    /* Set up backend callbacks */
    s_d3d12_backend.userdata          = &s_d3d;
    s_d3d12_backend.init              = d3d12_init;
    s_d3d12_backend.shutdown          = d3d12_shutdown;
    s_d3d12_backend.begin_frame       = d3d12_begin_frame;
    s_d3d12_backend.end_frame         = d3d12_end_frame;
    s_d3d12_backend.present           = d3d12_present;
    s_d3d12_backend.clear             = d3d12_clear;
    s_d3d12_backend.set_render_target = d3d12_set_render_target;
    s_d3d12_backend.set_viewport      = d3d12_set_viewport;
    s_d3d12_backend.set_blend         = d3d12_set_blend;
    s_d3d12_backend.set_depth_stencil = d3d12_set_depth_stencil;
    s_d3d12_backend.set_shader        = d3d12_set_shader;
    s_d3d12_backend.set_vertex_attribs = d3d12_set_vertex_attribs;
    s_d3d12_backend.draw_arrays       = d3d12_draw_arrays;
    s_d3d12_backend.draw_indexed      = d3d12_draw_indexed;
    s_d3d12_backend.bind_texture      = d3d12_bind_texture;

    rsx_set_backend(&s_d3d12_backend);

    s_d3d.initialized = 1;
    s_d3d.last_fps_time = GetTickCount64();

    printf("[D3D12] Backend ready: %ux%u\n", width, height);
    return 0;
}

void rsx_d3d12_backend_shutdown(void)
{
    zp_release();   /* ZPASS query heap + readback (render side, after the frame has drained) */
    apso_shutdown();   /* DES_ASYNC_PSO: join the PSO worker before the device goes */
    if (!s_d3d.initialized) return;

    int drain_before_release = 1;
#ifdef PS3RECOMP_UWP
    HRESULT removal = (HRESULT)rsx_d3d12_backend_device_status();
    /* Never run normal teardown after a hang/unknown removal. RESET recovery
     * below is an explicit UI-thread path: no GPU wait, Flush or Unmap. */
    if (FAILED(removal) && removal != DXGI_ERROR_DEVICE_RESET) return;
    drain_before_release = SUCCEEDED(removal);
#endif
    /* Render thread: join it (drains the in-flight job) before the device goes. */
    rp_shutdown(&s_rp);
    s_rt_seq = 0; s_rt_applied = 0; s_prod_bk = &s_banks[0]; s_rt_legacy_guard = 0;
    s_last_submitted_flip = 0;
    if (drain_before_release) wait_for_gpu();
    retire_drain_all_now();   /* Round 44: the GPU is idle (or the device is gone): release every retired object */

    /* Release D3D12 resources */
    if (s_d3d.vertex_buffer) {
        if (drain_before_release) s_d3d.vertex_buffer->lpVtbl->Unmap(s_d3d.vertex_buffer, 0, NULL);
        s_d3d.vertex_buffer->lpVtbl->Release(s_d3d.vertex_buffer);
    }
#ifdef PS3RECOMP_UWP
    /* These large upload resources are allocated during launcher init too.
     * Release them before a RESET rebuild rather than retaining another ~250
     * MiB generation. Releasing a persistently mapped resource needs no Unmap. */
    ID3D12Resource* startup_uploads[] = { s_d3d.vp_vb, s_d3d.vp_ib, s_d3d.vp_cb, s_d3d.vp_fpcb };
    for (u32 i = 0; i < sizeof(startup_uploads) / sizeof(startup_uploads[0]); ++i)
        if (startup_uploads[i]) startup_uploads[i]->lpVtbl->Release(startup_uploads[i]);
    post_release();   /* post-process resources (no-op when they were never made) */
    if (s_d3d.vp_root_sig) s_d3d.vp_root_sig->lpVtbl->Release(s_d3d.vp_root_sig);
    for (int _c = 0; _c < 2; _c++) for (int _b = 0; _b < 2; _b++)   /* Round 30 */
        if (s_d3d.vp_fb_var[_c][_b]) { s_d3d.vp_fb_var[_c][_b]->lpVtbl->Release(s_d3d.vp_fb_var[_c][_b]); s_d3d.vp_fb_var[_c][_b] = NULL; }
    if (s_d3d.pipeline_state_tex) s_d3d.pipeline_state_tex->lpVtbl->Release(s_d3d.pipeline_state_tex);
    if (s_d3d.srv_heap) s_d3d.srv_heap->lpVtbl->Release(s_d3d.srv_heap);
    if (s_d3d.samp_heap) s_d3d.samp_heap->lpVtbl->Release(s_d3d.samp_heap);
#endif
    if (s_d3d.pipeline_state)        s_d3d.pipeline_state->lpVtbl->Release(s_d3d.pipeline_state);
    if (s_d3d.pipeline_state_lines)  s_d3d.pipeline_state_lines->lpVtbl->Release(s_d3d.pipeline_state_lines);
    if (s_d3d.pipeline_state_points) s_d3d.pipeline_state_points->lpVtbl->Release(s_d3d.pipeline_state_points);
    if (s_d3d.depth_buffer) s_d3d.depth_buffer->lpVtbl->Release(s_d3d.depth_buffer);
    if (s_d3d.dsv_heap)     s_d3d.dsv_heap->lpVtbl->Release(s_d3d.dsv_heap);
    if (s_d3d.root_signature) s_d3d.root_signature->lpVtbl->Release(s_d3d.root_signature);
    if (s_d3d.fence) s_d3d.fence->lpVtbl->Release(s_d3d.fence);
    if (s_d3d.fence_event) CloseHandle(s_d3d.fence_event);
    if (s_prod_fence_event) { CloseHandle(s_prod_fence_event); s_prod_fence_event = NULL; }
    if (s_d3d.cmd_list) s_d3d.cmd_list->lpVtbl->Release(s_d3d.cmd_list);
    if (s_d3d.tex_ring) s_d3d.tex_ring->lpVtbl->Release(s_d3d.tex_ring);
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (s_d3d.cmd_allocators[i]) s_d3d.cmd_allocators[i]->lpVtbl->Release(s_d3d.cmd_allocators[i]);
        if (s_d3d.render_targets[i]) s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]);
    }
    if (s_d3d.rtv_heap) s_d3d.rtv_heap->lpVtbl->Release(s_d3d.rtv_heap);
    if (s_d3d.swap_chain) s_d3d.swap_chain->lpVtbl->Release(s_d3d.swap_chain);
    if (s_d3d.cmd_queue) s_d3d.cmd_queue->lpVtbl->Release(s_d3d.cmd_queue);
    if (s_d3d.device) s_d3d.device->lpVtbl->Release(s_d3d.device);

#ifdef PS3RECOMP_UWP
    /* The CoreWindow is owned by the shell; release our reference, do not
     * destroy it. */
    if (s_d3d.core_window) {
        s_d3d.core_window->lpVtbl->Release(s_d3d.core_window);
        s_d3d.core_window = NULL;
    }
    s_d3d.hwnd = NULL;
#else
    if (s_d3d.hwnd) DestroyWindow(s_d3d.hwnd);
#endif

    retire_drain_all_now();   /* objects retired during the teardown above */
    rsx_set_backend(NULL);
    s_d3d.initialized = 0;

    printf("[D3D12] Backend shut down\n");
}

int rsx_d3d12_backend_recover(void)
{
#ifdef PS3RECOMP_UWP
    static int reset_attempted = 0;
    const HRESULT removal = (HRESULT)rsx_d3d12_backend_device_status();
    if (SUCCEEDED(removal)) return rsx_d3d12_resync_swapchain();
    if (removal != DXGI_ERROR_DEVICE_RESET || reset_attempted) return -1;
    reset_attempted = 1; /* cap failures as well as successes */
    const u32 width = s_d3d.width, height = s_d3d.height;
    IUnknown* window = s_d3d.core_window;
    if (!window) return -1;
    window->lpVtbl->AddRef(window);
    D3D_LOG("[D3D12] UI-thread DEVICE_RESET recovery attempt 1/1; no GPU wait/unmap\n");
    rsx_d3d12_backend_shutdown();
    rsx_d3d12_backend_set_core_window(window);
    window->lpVtbl->Release(window);
    return rsx_d3d12_backend_init(width, height, "Demon's Souls");
#else
    return -1;
#endif
}

int rsx_d3d12_backend_pump_messages(void)
{
#ifdef PS3RECOMP_UWP
    /* UWP: there is no Win32 message queue on this thread. The CoreWindow's
     * dispatcher runs on the UI thread, owned by the IFrameworkView shell, and
     * window close is a CoreApplication lifecycle event the shell handles. The
     * frame clock only asks whether the window closed; report "open" unless the
     * shell has asked it to quit (rsx_d3d12_backend_request_quit), in which case
     * the frame clock goes idle and the shell can safely shut the backend down. */
    return s_quit_requested ? -1 : 0;
#else
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_d3d.window_closed ? -1 : 0;
#endif
}

#ifdef PS3RECOMP_UWP
int rsx_d3d12_backend_test_frames(unsigned count)
{
    if (!s_d3d.device || !s_d3d.swap_chain || !count || count > 60) return -1;
    const HRESULT before_test = (HRESULT)rsx_d3d12_backend_device_status();
    if (FAILED(before_test) || rsx_d3d12_resync_swapchain() != 0) {
        D3D_LOG("[dry-run] RSX preflight failed device=0x%08lX; no commands submitted\n", (unsigned long)before_test);
        return -1; /* recovery belongs to the CoreWindow UI thread, never here */
    }
    for (unsigned i = 0; i < count; ++i) {
        if (rsx_d3d12_resync_swapchain() != 0) return -1;
        unsigned before = s_test_present_count;
        rsx_d3d12_backend_present();
        HRESULT device = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
        D3D_LOG("[dry-run] RSX test frame=%u Present=0x%08lX device=0x%08lX submitted=%u",
            i + 1, (unsigned long)s_test_present_result, (unsigned long)device, s_test_present_count - before);
        if (s_test_present_count == before || s_test_present_result != S_OK || FAILED(device)) return -1;
    }
    return 0;
}
#endif

void rsx_d3d12_backend_present(void)
{
    if (InterlockedCompareExchange(&s_d3d.fence_device_lost, 0, 0)) return;
    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u clear_presents=%u\n",
               BK->draw_count, s_dbg_clears_since_present, s_clear_presents);
    s_dbg_clears_since_present = 0;

    /* A clear boundary may have already rendered this exact guest flip. Skip
     * only that duplicate. A lifetime `s_clear_presents > 0` gate permanently
     * disabled flip presentation when a later title phase stopped issuing
     * display clears, so records accumulated to MAX_DRAWS and were truncated. */
    {
        extern unsigned cellGcm_flip_request_count(void);
        if (rsx_present_flip_already_rendered(
                s_any_presents, s_last_clear_presented_flip,
                cellGcm_flip_request_count()))
            return;
    }

    /* Same display gate as d3d12_present: a batch of offscreen pass work only
     * (render-to-texture) keeps accumulating until its composite arrives.
     * Empty batches present only until the first real frame -- after that an
     * empty present is a flip/drain race and wipes the screen for a frame
     * (wave: black flashes and layout flicker between frames). */
    int has_display = (BK->draw_count == 0 && !s_seen_content);
    for (u32 _i = 0; _i < BK->draw_count && _i < MAX_DRAWS; _i++)
        if (!BK->draws[_i].is_clear && BK->draws[_i].rt_off == 0) {
            has_display = 1;
            break;
        }
    /* The guest-framebuffer present needs the pass to run at all. */
    { static int gfb = -1;
      if (gfb < 0) { const char* e = getenv("GCM_GUEST_FB"); gfb = e ? 1 : 0; }
      if (gfb) has_display = 1; }
    if (s_composite_src) has_display = 1;
    if (has_display && BK->draw_count > 0) s_seen_content = 1;

    /* VP_SUBMIT=<N>: has_display gates render_frame() entirely, so a batch whose
     * records all target an OFFSCREEN rt (rt_off != 0) presents without ever
     * running the draw pass -- the backbuffer then shows only the clear, which
     * reads as "nothing rasterizes" from every downstream check. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && BK->draw_count) { n++;
        u32 onscreen = 0, offscreen = 0, clears = 0;
        for (u32 _i = 0; _i < BK->draw_count && _i < MAX_DRAWS; _i++) {
            if (BK->draws[_i].is_clear) { clears++; continue; }
            if (BK->draws[_i].rt_off) offscreen++; else onscreen++;
        }
        { /* Which surfaces the batch's draws actually target -- "offscreen=57"
           * does not say whether they all go to one RT or scatter. */
          u32 offs[8]; u32 cnt[8]; int nd = 0;
          for (u32 _i = 0; _i < BK->draw_count && _i < MAX_DRAWS; _i++) {
              if (BK->draws[_i].is_clear) continue;
              u32 o = BK->draws[_i].rt_off; int f = -1;
              for (int _j = 0; _j < nd; _j++) if (offs[_j] == o) { f = _j; break; }
              if (f < 0) { if (nd < 8) { offs[nd] = o; cnt[nd] = 1; nd++; } }
              else cnt[f]++;
          }
          { u32 vp = 0, novp = 0;
            for (u32 _i = 0; _i < BK->draw_count && _i < MAX_DRAWS; _i++) {
                if (BK->draws[_i].is_clear) continue;
                if (BK->draws[_i].is_vp) vp++; else novp++;
            }
            /* The execution loop skips anything without is_vp, so a batch full
             * of !is_vp records is counted, gated and then never drawn. */
            fprintf(stderr, "[PRESENTGATE] is_vp=%u not_vp=%u%c", vp, novp, 10); }
          fprintf(stderr, "[PRESENTGATE] targets:");
          for (int _j = 0; _j < nd; _j++)
              fprintf(stderr, " 0x%08X x%u", offs[_j], cnt[_j]);
          fprintf(stderr, "%c", 10); }
        fprintf(stderr, "[PRESENTGATE] records=%u onscreen=%u offscreen=%u clears=%u"
                        " has_display=%d seen_content=%d -> render_frame=%s\n",
                BK->draw_count, onscreen, offscreen, clears, has_display,
                s_seen_content, (s_d3d.initialized && has_display) ? "YES" : "SKIPPED"); } }

    /* Execute the batch whenever it has draws. Gating the whole call on
     * has_display meant a render-to-texture pass -- every draw targeting an
     * offscreen surface -- was DISCARDED rather than deferred, so the texture
     * it produces was never written and whatever sampled it later read an
     * empty resource. Only the Present needs onscreen content. */
    if (s_d3d.initialized && (has_display || BK->draw_count > 0)) {
        { extern void rsx_reset_upload_claims(void);
          static int remap = -1;
          if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
          if (remap) rsx_reset_upload_claims(); }
        if (has_display && !flip_batch_ready())
            return;   /* incomplete mid-frame slice: keep accumulating */
        rt_submit(has_display, has_display);
    }
}

#else /* !_WIN32 */

#include <ps3emu/ps3types.h>   /* u32 (header includes above are inside the _WIN32 guard) */
#include <stdio.h>

/* Stub for non-Windows — D3D12 is Windows-only */
void rsx_d3d12_backend_set_log_callback(void (*cb)(const char*)) { (void)cb; }
int rsx_d3d12_backend_init(u32 w, u32 h, const char* t)
{
    (void)w; (void)h; (void)t;
    printf("[D3D12] Not available on this platform (use Vulkan backend)\n");
    return -1;
}
int rsx_d3d12_backend_device_status(void) { return -1; }
int rsx_d3d12_resync_swapchain(void) { return -1; }
int rsx_d3d12_backend_recover(void) { return -1; }
void rsx_d3d12_backend_shutdown(void) {}
int rsx_d3d12_backend_pump_messages(void) { return 0; }
void rsx_d3d12_backend_present(void) {}

#endif /* _WIN32 */
