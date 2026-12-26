/*
 * ps3recomp - HLSL -> SPIR-V for the Vulkan backend
 *
 * The RSX decompilers emit HLSL. The Metal backend lowers it HLSL -> SPIR-V ->
 * MSL (rsx_shader_msl.cpp); Vulkan consumes SPIR-V directly, so this stops
 * one step earlier and needs glslang only, not spirv-cross. Without glslang
 * the module compiles to a stub that reports itself unavailable, and the
 * Vulkan backend stays on its fixed-function path.
 *
 * Binding contract, which the Vulkan backend relies on (all in set 0). Vulkan
 * has one binding namespace per set where MSL has three, so the register
 * classes are moved apart:
 *   register(bN)  ->  binding N                          (VPConst 0, PSConstants 1)
 *   register(tN)  ->  binding RSX_SPIRV_TEXTURE_BINDING + N
 *   register(sN)  ->  binding RSX_SPIRV_SAMPLER_BINDING + N
 * The fragment decompiler's `Texture2D rsx_tex[16] : register(t0)` is one
 * binding holding an array of 16, and `SamplerState rsx_samp[16]` likewise.
 * Vertex-texture units (t16..t19) land on TEXTURE_BINDING + 16..19.
 *
 * Locations are numbered in declaration order (TProgram::mapIO). The vertex
 * decompiler always declares ATTR0..ATTR15 in order, so vertex input
 * location n is RSX attribute n; both decompilers declare the varyings in the
 * same order, so the stages link.
 *
 * The vertex stage's position is flipped in Y: the decompiled HLSL writes
 * D3D clip space (+y up), and Vulkan's framebuffer has +y down. Depth needs
 * nothing -- the viewport epilogue already maps GL clip z to [0, 1].
 */

#ifndef PS3RECOMP_RSX_SHADER_SPIRV_H
#define PS3RECOMP_RSX_SHADER_SPIRV_H

#include "ps3emu/ps3types.h"
#include "rsx_shader_msl.h"   /* RSX_SHADER_STAGE_VERTEX / _FRAGMENT */

#ifdef __cplusplus
extern "C" {
#endif

#define RSX_SPIRV_VPCONST_BINDING  0u
#define RSX_SPIRV_PSCONST_BINDING  1u
#define RSX_SPIRV_TEXTURE_BINDING  16u
#define RSX_SPIRV_SAMPLER_BINDING  48u

/* 1 when built with glslang, 0 when the stub is in. */
int rsx_hlsl_to_spirv_available(void);

/* Translate one HLSL shader whose entry point is `main` into SPIR-V 1.0 for a
 * Vulkan 1.0 client.
 *   hlsl      : NUL-terminated HLSL, as the decompilers emit it.
 *   stage     : RSX_SHADER_STAGE_VERTEX or RSX_SHADER_STAGE_FRAGMENT.
 *   words     : receives the SPIR-V, max_words 32-bit words at most.
 *   out_words : receives the word count.
 *   log       : receives a diagnostic on failure (may be NULL).
 * Returns 0 on success, -1 on failure (bad input, a front-end error, an
 * output buffer too small, or the stub). */
int rsx_hlsl_to_spirv(const char* hlsl, int stage,
                      u32* words, u32 max_words, u32* out_words,
                      char* log, u32 log_size);

/* The translation cache (rsx_shader_spirv.cpp). A request is answered from
 * memory, else from PS3RECOMP_SPIRV_CACHE's directory, else by glslang. */
typedef struct RsxSpirvCacheStats {
    u32 memory_hits;
    u32 disk_hits;
    u32 translations;   /* glslang runs that succeeded */
} RsxSpirvCacheStats;

void rsx_hlsl_to_spirv_cache_stats(RsxSpirvCacheStats* out);

/* Thread safety: any thread may call these at any time. A lookup (memory or
 * disk) never waits behind another thread's glslang run; glslang itself runs
 * one translation at a time. Two threads asking for the same new shader at
 * once both get it, and the first one stored is the one kept.
 *
 * 1 when the shader is already translated: in memory, or a valid file in the
 * disk cache (which is then read into memory, so the next rsx_hlsl_to_spirv
 * for it is a memory hit). 0 when only glslang could make it -- or for bad
 * arguments, or the stub. Never translates. */
int rsx_hlsl_to_spirv_cached(const char* hlsl, int stage);

/* Builds glslang's builtin symbol tables (one vertex and one fragment
 * translation of a tiny shader, ~35 ms on a Steam Deck), which otherwise the
 * first real translation of each stage pays for. Caches nothing. Meant for a
 * worker thread at start-up. 0 when both translated, -1 otherwise. */
int rsx_hlsl_to_spirv_prewarm(void);

/* For the Vulkan backend's pipeline warm-up (rsx_vulkan_backend.c, vk-warm).
 *
 * The disk cache file name of a shader: FNV-1a 64 of the key (the stage as
 * one character, then the HLSL), the file being <dir>/<016llx>.spv. 0 for a
 * NULL hlsl or the stub. */
u64 rsx_hlsl_to_spirv_key_hash(const char* hlsl, int stage);

/* What every disk cache file this build writes is tied to, as one line:
 * the translator build (rsx_shader_spirv.cpp's compile time), the glslang
 * version and the output mode (RSX_SPIRV_FAST). When it changes every file
 * becomes a miss. 0, or -1 for the stub (empty string). */
int rsx_hlsl_to_spirv_stamp(char* out, u32 out_size);

/* SPIR-V for the shader whose disk cache file is <key_hash>.spv, by the HLSL
 * key stored in it -- also when the file was written by an older build and is
 * a miss for rsx_hlsl_to_spirv. Then it is translated (one glslang run) and
 * the file rewritten for this build. Never puts anything into the memory
 * cache. *how: 0 it was in memory, 1 the file was current, 2 translated.
 * 0 on success; -2 when no file could be opened (no such file, or no
 * PS3RECOMP_SPIRV_CACHE); -1 when it is not that shader's (key hash or stage
 * differ), the translation failed or `words` is too small. */
int rsx_hlsl_to_spirv_from_cache_file(u64 key_hash, int stage,
                                      u32* words, u32 max_words, u32* out_words,
                                      int* how, char* log, u32 log_size);

/* Empties the memory cache, zeroes the counters and reads
 * PS3RECOMP_SPIRV_CACHE again on the next request. Disk files stay. */
void rsx_hlsl_to_spirv_cache_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_RSX_SHADER_SPIRV_H */
