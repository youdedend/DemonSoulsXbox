/* The polygon offset through the real draw engine and the Metal backend, on
 * the GPU: a full-screen triangle at a constant depth of 0.75, drawn into a
 * Z24S8 or a Z16 zeta, then the depth it left read back. No title data.
 *
 *   - no offset: 0.75;
 *   - SET_POLY_OFFSET_FILL_ENABLE with BIAS 256 on Z24S8, or BIAS 1 on Z16:
 *     0.75 + 2^-16 (256 steps of 2^-24, one of 2^-16);
 *   - SCALE_FACTOR alone on a primitive of constant depth: no change;
 *   - PS3RECOMP_ENG_POLY_OFFSET=0 (macos.yml's second run): 0.75 in every
 *     case.
 *
 * The guest programs go through the HLSL -> MSL translation, so CMake builds
 * it (build/test_metal_poly_offset) only where glslang and spirv-cross were
 * found, like test_shader_msl.
 */
#include <dispatch/dispatch.h>
#include <string.h>
static dispatch_queue_t test_build_queue;
static dispatch_queue_t test_capture_queue(const char* label, dispatch_queue_attr_t attr)
{
    dispatch_queue_t queue = dispatch_queue_create(label, attr);
    if (label && strcmp(label, "ps3recomp.metal.pipelines") == 0) test_build_queue = queue;
    return queue;
}
#define dispatch_queue_create test_capture_queue
#include "rsx_metal_backend.m"
#undef dispatch_queue_create
#define eng_texture_upload test_engine_texture_upload
#define eng_present test_engine_present
#include "rsx_draw_engine.c"
#undef eng_texture_upload
#undef eng_present
#include "rsx_test_programs.h"
#include <math.h>

u8* vm_base; u32 ppu_vm_size;
u32 cellGcmResolveLocated(int local, u32 offset) { (void)local; return offset; }
u32 cellGcmResolveIO(u32 offset) { return offset < ppu_vm_size ? offset : 0; }
void cellGcm_replay_display_buffers_to_engine(void) {}
/* This harness has no guest process or launcher to terminate. */
void ps3_host_quit(const char* why) { (void)why; }
float cellAvconfExt_display_gamma(void) { return 1.0f; }
/* The engine's keyboard / mouse button icons and the occlusion report store: no pad, no
 * icon files and no guest report area in this harness. */
int ps3_host_kbm_active(void) { return 0; }
void gcm_report_store_value(int main_mem, u32 off, u32 value) { (void)main_mem; (void)off; (void)value; }
unsigned char* stbi_load(const char* path, int* x, int* y, int* comp, int req)
{ (void)path; (void)x; (void)y; (void)comp; (void)req; return NULL; }
int stbi_info(const char* path, int* x, int* y, int* comp) { (void)path; (void)x; (void)y; (void)comp; return 0; }
void stbi_image_free(void* p) { (void)p; }
/* The backend's own (non-engine) draw path, which this test never takes. */
u32 cellGcmResolveOffset(u32 offset) { return offset; }
int cellGcmOffsetIsDisplay(u32 offset) { (void)offset; return 0; }
void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4])
{ (void)st; (void)idx; (void)vi; out[0] = out[1] = out[2] = 0.0f; out[3] = 1.0f; }

static unsigned checks, failures;
#define CHECK(x, ...) do { checks++; if (x) { printf("[PASS] " __VA_ARGS__); printf("\n"); } \
                           else { failures++; printf("[FAIL] " __VA_ARGS__); printf("\n"); } } while (0)

static void method(u32 a, u32 v) { rsx_draw_engine_method(a, v); }
static void be_float(u8* p, float f) { u32 v; memcpy(&v, &f, 4); p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static u32 fbits(float f) { u32 u; memcpy(&u, &f, 4); return u; }

/* The depth the draw left at the centre of a 64x64 target. `zfmt` is the
 * SURFACE_FORMAT depth field (1 Z16, 2 Z24S8). */
static float draw_depth(u32 zfmt, int fill, float factor, float bias)
{
    if (rsx_draw_engine_init(64, 64) != 0) { CHECK(0, "engine init"); return -1.0f; }
    method(0x0194, 0xFEED0000);                 /* CONTEXT_DMA_COLOR_A: local */
    method(0x0198, 0xFEED0000);                 /* CONTEXT_DMA_ZETA: local */
    method(0x0210, 0x40000);                    /* COLOR_A_OFFSET */
    method(0x020C, 64 * 4);                     /* COLOR_A_PITCH */
    method(0x0214, 0x80000);                    /* ZETA_OFFSET */
    method(0x022C, 64 * 4);                     /* ZETA_PITCH */
    method(0x0200, 64u << 16);
    method(0x0204, 64u << 16);
    method(0x0208, 8u | (zfmt << 5) | (1u << 8));   /* A8R8G8B8, linear */
    /* position, colour, texcoord: float32 x4, stride 48, in main memory */
    method(0x1740, 2u | (4u << 4) | (48u << 8)); method(0x1680, 0x80010000);
    method(0x1744, 2u | (4u << 4) | (48u << 8)); method(0x1684, 0x80010010);
    method(0x1760, 2u | (4u << 4) | (48u << 8)); method(0x16A0, 0x80010020);
    const float v[36] = { -1, -1, .75f, 1,  .25f, .5f, .75f, 1,  0, 0, 0, 1,
                           3, -1, .75f, 1,  .25f, .5f, .75f, 1,  0, 0, 0, 1,
                          -1,  3, .75f, 1,  .25f, .5f, .75f, 1,  0, 0, 0, 1 };
    for (u32 i = 0; i < 36; i++) be_float(vm_base + 0x10000 + i * 4, v[i]);
    u8 vp[48];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);
    rsx_test_vp_mov_out(vp + 16, 1, RSX_TEST_VP_SWZ_IDENT, 1, 0);
    rsx_test_vp_mov_out(vp + 32, 8, RSX_TEST_VP_SWZ_IDENT, 7, 1);
    method(0x1E9C, 0);
    for (u32 i = 0; i < 12; i++) { u32 w; memcpy(&w, vp + i * 4, 4); method(0x0B80 + i * 4, w); }
    method(0x1EA0, 0);
    rsx_test_fp_mov_r0_col0(vm_base + 0x60000, RSX_TEST_FP_SWZ_IDENT);
    method(0x08E4, 0x60002);
    method(0x1D60, 64);
    method(0x0A6C, 0x207);                      /* DEPTH_FUNC ALWAYS */
    method(0x0A70, 1);                          /* DEPTH_MASK */
    method(0x0A74, 1);                          /* DEPTH_TEST_ENABLE */
    method(0x1D8C, zfmt == 1u ? 0xFFFFu : 0xFFFFFF00u);
    method(0x1D94, 0x03);                       /* clear depth and stencil */
    method(0x0A68, fill ? 1u : 0u);             /* POLY_OFFSET_FILL_ENABLE */
    method(0x0A78, fbits(factor));
    method(0x0A7C, fbits(bias));
    method(0x1808, RSX_PRIMITIVE_TRIANGLES); method(0x1814, 2u << 24); method(0x1808, 0);

    s_engine_backend.submit_and_wait(NULL, 0);
    float z[64 * 64];
    const u32 ds = eng_depth_snapshot(NULL, g.zdepths[0].handle, 64, 64);
    s_engine_backend.submit_and_wait(NULL, 0);
    float out = -1.0f;
    if (ds) {
        [eng_obj(ds) getBytes:z bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
        out = z[32 * 64 + 32];
        eng_obj_release(NULL, ds);
    }
    CHECK(ds != 0, "depth snapshot of the zeta");
    rsx_draw_engine_shutdown();
    return out;
}

static void test_sampler_cache(void)
{
    rsx_be_sampler_desc desc[ENG_MAX_SAMPLERS];
    for (u32 i = 0; i < ENG_MAX_SAMPLERS; i++) {
        desc[i] = (rsx_be_sampler_desc){0};
        desc[i].min_linear = i & 1u; desc[i].mag_linear = (i >> 1) & 1u;
        desc[i].mip_linear = (i >> 2) & 1u; desc[i].mip_present = 1;
        desc[i].wrap_s = 1 + i % 8; desc[i].wrap_t = 1 + (i / 8) % 8; desc[i].wrap_r = 1;
        desc[i].border = (i >> 6) & 3u; desc[i].max_lod = (float)i / 16.0f;
        CHECK(eng_sampler_slot(&desc[i]) == (int)i, "sampler %u retains first-use slot", i);
    }
    int stable = 1;
    for (u32 i = 0; i < 10000; i++) {
        const u32 index = (i * 73u) % ENG_MAX_SAMPLERS;
        if (eng_sampler_slot(&desc[index]) != (int)index) stable = 0;
    }
    CHECK(stable && s_eng_samp_count == ENG_MAX_SAMPLERS, "sampler hits reuse all 256 states");
    rsx_be_sampler_desc extra = desc[0]; extra.max_lod = 31.0f;
    CHECK(eng_sampler_slot(&extra) == -1, "full sampler cache preserves fallback");
    volatile u64 sink = 0;
    const u32 iterations = 1000000;
    const double before = CACurrentMediaTime();
    for (u32 i = 0; i < iterations; i++) {
        const u64 key = eng_sampler_key(&desc[(i * 73u) % ENG_MAX_SAMPLERS]);
        for (u32 slot = 0; slot < s_eng_samp_count; slot++)
            if (s_eng_samp[slot].key == key) { sink += slot; break; }
    }
    const double middle = CACurrentMediaTime();
    for (u32 i = 0; i < iterations; i++) sink += eng_sampler_slot(&desc[(i * 73u) % ENG_MAX_SAMPLERS]);
    const double after = CACurrentMediaTime();
    printf("sampler lookup microbenchmark: linear %.3f ms, indexed %.3f ms (%u hits, checksum %llu)\n",
           (middle - before) * 1000, (after - middle) * 1000, iterations, (unsigned long long)sink);
    eng_shutdown(NULL);
    CHECK(eng_sampler_slot(&desc[200]) == 0, "sampler cache resets with backend lifetime");
    CHECK(eng_sampler_slot(&desc[0]) == 1, "no stale bucket survives a backend reset");
    eng_shutdown(NULL);
}

static void test_pipeline_lifetime(void)
{
    setenv("PS3RECOMP_METAL_ASYNC_PIPELINES", "1", 1);
    setenv("PS3RECOMP_METAL_PIPELINE_WAIT_MS", "50", 1);
    const char* vs = "float4 main(float4 p : POSITION) : SV_Position { return p; }";
    const char* fs = "float4 main() : SV_Target0 { return float4(1,0,0,1); }";
    rsx_be_render_state rs = {0}; rs.color_mask = 0xFFFFFFFFu;
    rsx_vertex_layout_plan layout; rsx_vertex_layout_plan_init(&layout, 1);
    u32 primer = eng_pipeline_create(NULL, vs, fs, &rs, &layout, 16, RSX_BE_FMT_R8G8B8A8, 1);
    CHECK(primer && test_build_queue, "async compiler queue starts");
    if (!primer || !test_build_queue) return;
    dispatch_sync(test_build_queue, ^{});
    CHECK(atomic_load(&s_eng_pipe[primer - 1].state) == ENG_PIPE_READY && s_eng_pipe[primer - 1].pso,
          "manufactured guest programs build a real Metal pipeline");
    eng_pipeline_release(NULL, primer);

    dispatch_semaphore_t gate = dispatch_semaphore_create(0);
    dispatch_async(test_build_queue, ^{ dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER); });
    u32 victim = eng_pipeline_create(NULL, vs, fs, &rs, &layout, 16, RSX_BE_FMT_R8G8B8A8, 1);
    CHECK(victim && atomic_load(&s_eng_pipe[victim - 1].state) == ENG_PIPE_BUILDING,
          "compiler job deliberately remains queued");
    eng_pipeline_release(NULL, victim);
    dispatch_semaphore_signal(gate);
    dispatch_sync(test_build_queue, ^{});
    CHECK(atomic_load(&s_eng_pipe[victim - 1].state) == ENG_PIPE_FAILED &&
          !s_eng_pipe[victim - 1].pso && !s_eng_pipe[victim - 1].ds,
          "late compilation cannot resurrect a released pipeline");

    dispatch_semaphore_t shutdown_gate = dispatch_semaphore_create(0);
    dispatch_semaphore_t started = dispatch_semaphore_create(0), finished = dispatch_semaphore_create(0);
    dispatch_async(test_build_queue, ^{ dispatch_semaphore_wait(shutdown_gate, DISPATCH_TIME_FOREVER); });
    u32 pending = eng_pipeline_create(NULL, vs, fs, &rs, &layout, 16, RSX_BE_FMT_R8G8B8A8, 1);
    CHECK(pending != 0, "shutdown has a pending compiler job");
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        dispatch_semaphore_signal(started);
        eng_shutdown(NULL);
        dispatch_semaphore_signal(finished);
    });
    dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
    CHECK(dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC)) != 0,
          "shutdown waits before destroying compiler-owned resources");
    dispatch_semaphore_signal(shutdown_gate);
    CHECK(dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
          "shutdown completes after compiler work drains");
    dispatch_sync(test_build_queue, ^{});
    CHECK(s_eng_pipe_count == 0 && s_eng_func_count == 0 && !s_eng_pipe[pending - 1].pso,
          "no late publication survives into the next backend lifetime");
}

int main(void)
{
    @autoreleasepool {
        s_dev = MTLCreateSystemDefaultDevice();
        if (!s_dev) { puts("no Metal device: skipped"); return 0; }
        s_queue = [s_dev newCommandQueue];
        test_sampler_cache();
        s_headless = 1; s_guest_shaders = 1;
        test_pipeline_lifetime();
        vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
        rsx_draw_engine_set_backend(&s_engine_backend);

        const char* e = getenv("PS3RECOMP_ENG_POLY_OFFSET");
        const int on = !(e && *e && atoi(e) == 0);
        const float base = 0.75f, step = 1.0f / 65536.0f;
        const float none = draw_depth(2, 0, 0.0f, 0.0f);
        const float z24  = draw_depth(2, 1, 0.0f, 256.0f);
        const float z16  = draw_depth(1, 1, 0.0f, 1.0f);
        const float flat = draw_depth(2, 1, 4.0f, 0.0f);
        CHECK(none == base, "no offset: depth %.9f", none);
        CHECK(fabsf(z24 - (on ? base + step : base)) < 1e-7f,
              "BIAS 256 on Z24S8: depth %.9f, want %.9f", z24, on ? base + step : base);
        CHECK(fabsf(z16 - (on ? base + step : base)) < 1e-7f,
              "BIAS 1 on Z16: depth %.9f, want %.9f", z16, on ? base + step : base);
        CHECK(flat == base, "SCALE_FACTOR alone on a constant-depth triangle: depth %.9f", flat);

        rsx_draw_engine_set_backend(NULL);
        free(vm_base);
    }
    printf("%u checks, %u failed (polygon offset %s)\n", checks, failures, getenv("PS3RECOMP_ENG_POLY_OFFSET") ? "off" : "on");
    return failures ? 1 : 0;
}
