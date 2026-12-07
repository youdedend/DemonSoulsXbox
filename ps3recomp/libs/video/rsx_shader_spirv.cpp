/*
 * ps3recomp - HLSL -> SPIR-V through glslang, for the Vulkan backend
 *
 * See rsx_shader_spirv.h for the binding contract. The front end is driven
 * exactly as rsx_shader_msl.cpp drives it (C++ API for setEntryPoint, Vulkan
 * rules, auto-mapped bindings and locations, then mapIO), with four
 * differences, all because the output goes to a Vulkan driver rather than to
 * spirv-cross:
 *
 *   - Vulkan 1.0 client, SPIR-V 1.0: the backend creates a 1.0 instance and
 *     promises to run on 1.0-level drivers. (The MSL path targets 1.3 because
 *     that is spirv-cross's floor, not a driver's.)
 *   - Texture and sampler registers are shifted apart (setShiftBinding),
 *     because Vulkan has one binding namespace per set.
 *   - The vertex stage flips Y (setInvertY): D3D clip space is +y up.
 *   - The SPIR-V is not legalized by default (see below): the driver's
 *     compiler does that work anyway.
 *
 * Translations are cached. glslang takes 20-150 ms per shader, on the thread
 * that walks the FIFO, and the engine asks for the same HLSL again for every
 * pipeline that shares a program (Twisted Metal: 236 translations in its
 * first minute, 74 distinct). The cache key is the stage plus the whole HLSL
 * text, so a hit returns exactly the words that text translated to. With
 * PS3RECOMP_SPIRV_CACHE=<existing directory> the cache is also kept on disk,
 * one file per shader, and the next run starts warm. A file whose key,
 * glslang version or translator build differs from the request is a miss,
 * and is rewritten. Such a stale file still holds its whole key, which is
 * what the Vulkan backend's pipeline warm-up (vk-warm) uses after an update:
 * rsx_hlsl_to_spirv_from_cache_file translates it again from the file alone.
 *
 * No SPIR-V legalization by default (RSX_SPIRV_FAST, see fast_mode()).
 * glslang runs SPIRV-Tools' HLSL legalization passes after GlslangToSpv
 * unless SpvOptions.disableOptimizer is set. Measured on a Steam Deck over
 * 253 real Demon's Souls shaders (217 fragment, 36 vertex, glslang 16.6.0,
 * SPIRV-Tools vulkan-sdk-1.4.363), those passes are 83-85% of a translation:
 *   legalized (as before)   7.1 s in all, median 28 ms, max 78-93 ms
 *   unlegalized (now)       1.2 s in all, median 4.4 ms, max 38 ms (12 ms
 *                           after the first fragment shader, which builds
 *                           glslang's builtin symbol table once)
 * This is the stall a new area, enemy or debris brings in. Why it is safe:
 *   - Legalization exists to make HLSL that SPIR-V cannot express directly
 *     valid (textures and samplers passed to functions or held in locals,
 *     and the like). The decompilers declare every texture and sampler as a
 *     global and never pass them around, so glslang's direct output is
 *     already valid: spirv-val --target-env vulkan1.0 passes on all 253.
 *   - The passes only rewrite a program into an equivalent one, and the
 *     driver redoes the same work in its own compiler: RADV (Mesa 26.2,
 *     VANGOGH) produced byte-identical GPU ISA with identical register and
 *     instruction counts for 252 of 253 shaders, and the last one is the same
 *     computation scheduled differently (+2 scalar instructions).
 *   - Interface differences: an unlegalized fragment shader still declares
 *     the inputs and texture bindings it does not read. The vertex decompiler
 *     writes every varying, so the stages still match, and a declared but
 *     unused binding is legal.
 *   - Cost: about 1-2 ms more per RADV pipeline creation (+0.3-0.5 s over the
 *     253), against about 5.9 s saved.
 * RSX_SPIRV_FAST=0 restores the legalized output, word for word what earlier
 * builds produced. The two outputs differ, so the mode is part of the disk
 * cache header (the format word) and a file written in one mode is a miss in
 * the other. A build of glslang without SPIRV-Tools (ENABLE_OPT off) never
 * legalized, so the flag changes nothing there.
 */

#include "rsx_shader_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(PS3RECOMP_HAVE_SPIRV_TRANSLATION)

#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

void put_log(char* log, u32 log_size, const char* what, const char* detail)
{
    if (!log || log_size == 0) return;
    snprintf(log, log_size, "%s%s%s", what ? what : "",
             (what && detail && *detail) ? ": " : "", detail ? detail : "");
}

bool glslang_ready()
{
    static bool inited = false;
    if (!inited) {
        if (!glslang::InitializeProcess()) return false;
        inited = true;
    }
    return true;
}

int translate(const char* hlsl, int stage, bool legalize,
              std::vector<unsigned int>& spirv, char* log, u32 log_size)
{
    if (!glslang_ready()) {
        put_log(log, log_size, "glslang::InitializeProcess failed", nullptr);
        return -1;
    }

    const EShLanguage lang = (stage == RSX_SHADER_STAGE_VERTEX) ? EShLangVertex
                                                                : EShLangFragment;
    const EShMessages msgs =
        (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);

    glslang::TShader shader(lang);
    const char* strings[1] = { hlsl };
    shader.setStrings(strings, 1);
    shader.setEnvInput(glslang::EShSourceHlsl, lang, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    /* SPIR-V FragCoord.w is 1/w (FXC's SV_POSITION.w is w): tells the FP
     * decompiler's _rsx_inv_w helper which one it gets. */
    shader.setPreamble("#define RSX_FRAGCOORD_W_IS_RCP 1\n");
    shader.setEntryPoint("main");
    shader.setAutoMapBindings(true);
    shader.setAutoMapLocations(true);
    shader.setShiftBinding(glslang::EResTexture, RSX_SPIRV_TEXTURE_BINDING);
    shader.setShiftBinding(glslang::EResSampler, RSX_SPIRV_SAMPLER_BINDING);
    if (lang == EShLangVertex) shader.setInvertY(true);

    if (!shader.parse(GetDefaultResources(), 100, false, msgs)) {
        put_log(log, log_size, "HLSL parse", shader.getInfoLog());
        return -1;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(msgs)) {
        put_log(log, log_size, "HLSL link", program.getInfoLog());
        return -1;
    }
    if (!program.mapIO()) {
        put_log(log, log_size, "HLSL io map", program.getInfoLog());
        return -1;
    }

    spv::SpvBuildLogger logger;
    glslang::SpvOptions opts;
    /* false runs SPIRV-Tools' HLSL legalization passes (RSX_SPIRV_FAST=0);
     * see the comment at the top of the file for why they are skipped. */
    opts.disableOptimizer = !legalize;
    glslang::GlslangToSpv(*program.getIntermediate(lang), spirv, &logger, &opts);
    if (spirv.empty()) {
        put_log(log, log_size, "SPIR-V generation", logger.getAllMessages().c_str());
        return -1;
    }
    return 0;
}

/* ---- translation cache ------------------------------------------------- */

/* The format word also says which translate() mode wrote the file:
 * 1 legalized (RSX_SPIRV_FAST=0, the only format earlier builds wrote),
 * 2 unlegalized (the default). */
const u32 kCacheFormatLegalized = 1;
const u32 kCacheFormatFast = 2;
const u32 kCacheMagic = 0x56505352u;   /* "RSPV" */
/* This file's compile time stands for translate()'s options and the binding
 * contract in rsx_shader_spirv.h: when either changes, this file is rebuilt,
 * and the files an older build wrote become misses. */
const char kTranslatorBuild[24] = __DATE__ " " __TIME__;

/* Two locks, since the Vulkan backend translates on worker threads too
 * (RSX_VK_ASYNC_SHADERS). `lock` covers the map, the stats and the lazily
 * read settings, and is only ever held for a lookup or an insert -- never
 * across a file read or a glslang run, so a cached shader is never kept
 * waiting behind a translation.
 * `glslang_lock` serializes glslang itself (its process-wide state is not
 * documented as safe for concurrent compiles); it is taken first when both
 * are held, never while `lock` is. */
struct Cache {
    std::mutex lock;
    std::mutex glslang_lock;
    std::unordered_map<std::string, std::vector<unsigned int>> map;
    std::string dir;
    bool dir_read = false;
    int fast = -1;                      /* RSX_SPIRV_FAST, read once; -1 unread */
    u32 gen = 0;                        /* bumped by a reset: a translation begun
                                         * before one is not kept in the map */
    RsxSpirvCacheStats stats = {};
};

Cache& cache()
{
    static Cache c;
    return c;
}

const std::string& cache_dir(Cache& c)
{
    if (!c.dir_read) {
        const char* e = getenv("PS3RECOMP_SPIRV_CACHE");
        c.dir = (e && *e) ? e : "";
        c.dir_read = true;
    }
    return c.dir;
}

/* RSX_SPIRV_FAST: unset or anything but "0" skips legalization (the
 * default), "0" legalizes as earlier builds did. Read on the first request
 * and again after rsx_hlsl_to_spirv_cache_reset(), which also empties the
 * memory cache, so one map never holds both modes. */
bool fast_mode(Cache& c)
{
    if (c.fast < 0) {
        const char* e = getenv("RSX_SPIRV_FAST");
        c.fast = (e && strcmp(e, "0") == 0) ? 0 : 1;
    }
    return c.fast != 0;
}

/* The key is the stage, then the HLSL text. */
std::string cache_key(const char* hlsl, int stage)
{
    std::string key(1, (char)('0' + stage));
    key += hlsl;
    return key;
}

/* FNV-1a 64 of the key: the file's name. */
unsigned long long key_hash(const std::string& key)
{
    unsigned long long h = 0xcbf29ce484222325ull;
    for (unsigned char ch : key) { h ^= ch; h *= 0x100000001b3ull; }
    return h;
}

std::string cache_path_for(const std::string& dir, unsigned long long h)
{
    char name[40];
    snprintf(name, sizeof name, "/%016llx.spv", h);
    return dir + name;
}

std::string cache_path(const std::string& dir, const std::string& key)
{
    return cache_path_for(dir, key_hash(key));
}

/* Header: magic, format, glslang major/minor/patch, translator build (six
 * words), key bytes, word count; then the key and the words. */
const int kHeaderWords = 13;

void cache_header(u32 hdr[kHeaderWords], const std::string& key, size_t nwords,
                  bool fast)
{
    const glslang::Version v = glslang::GetVersion();
    hdr[0] = kCacheMagic; hdr[1] = fast ? kCacheFormatFast : kCacheFormatLegalized;
    hdr[2] = (u32)v.major; hdr[3] = (u32)v.minor; hdr[4] = (u32)v.patch;
    memcpy(&hdr[5], kTranslatorBuild, sizeof kTranslatorBuild);
    hdr[11] = (u32)key.size(); hdr[12] = (u32)nwords;
}

bool cache_load(const std::string& path, const std::string& key, bool fast,
                std::vector<unsigned int>& spirv)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    u32 want[kHeaderWords], hdr[kHeaderWords];
    cache_header(want, key, 0, fast);
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 &&
              memcmp(hdr, want, (kHeaderWords - 1) * sizeof(u32)) == 0 &&
              hdr[kHeaderWords - 1] != 0 && hdr[kHeaderWords - 1] <= (1u << 24);
    if (ok) {
        std::string stored(key.size(), '\0');
        ok = fread(&stored[0], 1, stored.size(), f) == stored.size() && stored == key;
    }
    if (ok) {
        spirv.resize(hdr[kHeaderWords - 1]);
        ok = fread(spirv.data(), sizeof(u32), spirv.size(), f) == spirv.size();
    }
    fclose(f);
    if (!ok) spirv.clear();
    return ok;
}

/* Written under a temporary name and renamed, so a reader never sees half a file. */
void cache_store(const std::string& path, const std::string& key, bool fast,
                 const std::vector<unsigned int>& spirv)
{
    char suffix[48];
    snprintf(suffix, sizeof suffix, ".%zx.tmp", std::hash<std::thread::id>{}(std::this_thread::get_id()));
    const std::string tmp = path + suffix;
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    u32 hdr[kHeaderWords];
    cache_header(hdr, key, spirv.size(), fast);
    bool ok = fwrite(hdr, sizeof hdr, 1, f) == 1 &&
              fwrite(key.data(), 1, key.size(), f) == key.size() &&
              fwrite(spirv.data(), sizeof(u32), spirv.size(), f) == spirv.size();
    ok = (fclose(f) == 0) && ok;
#ifdef _WIN32
    if (ok) remove(path.c_str());      /* rename does not replace on Windows */
#endif
    if (!ok || rename(tmp.c_str(), path.c_str()) != 0) remove(tmp.c_str());
}

/* The words for the caller's buffer. */
int copy_out(const std::vector<unsigned int>& spirv, u32* words, u32 max_words,
             u32* out_words, char* log, u32 log_size)
{
    if (spirv.size() > max_words) {
        char n[64];
        snprintf(n, sizeof n, "%zu words, room for %u", spirv.size(), max_words);
        put_log(log, log_size, "SPIR-V output too large", n);
        return -1;
    }
    memcpy(words, spirv.data(), spirv.size() * sizeof(u32));
    *out_words = (u32)spirv.size();
    return 0;
}

/* What a miss needs from the cache, read under its lock. */
struct MissInfo {
    bool fast;
    std::string dir;
    u32 gen;
};

} // namespace

extern "C" int rsx_hlsl_to_spirv_available(void) { return 1; }

extern "C" int rsx_hlsl_to_spirv(const char* hlsl, int stage,
                                 u32* words, u32 max_words, u32* out_words,
                                 char* log, u32 log_size)
{
    if (out_words) *out_words = 0;
    if (!hlsl || !words || !out_words || max_words == 0) {
        put_log(log, log_size, "bad arguments", nullptr);
        return -1;
    }
    if (stage != RSX_SHADER_STAGE_VERTEX && stage != RSX_SHADER_STAGE_FRAGMENT) {
        put_log(log, log_size, "unknown shader stage", nullptr);
        return -1;
    }

    /* Memory, then disk, then glslang; see Cache for the two locks. */
    Cache& c = cache();
    const std::string key = cache_key(hlsl, stage);
    MissInfo mi;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        auto it = c.map.find(key);
        if (it != c.map.end()) {
            c.stats.memory_hits++;
            return copy_out(it->second, words, max_words, out_words, log, log_size);
        }
        mi.fast = fast_mode(c);
        mi.dir = cache_dir(c);
        mi.gen = c.gen;
    }
    const std::string path = mi.dir.empty() ? std::string() : cache_path(mi.dir, key);
    std::vector<unsigned int> spirv;
    if (!mi.dir.empty() && cache_load(path, key, mi.fast, spirv)) {
        std::lock_guard<std::mutex> guard(c.lock);
        c.stats.disk_hits++;
        if (c.gen != mi.gen)
            return copy_out(spirv, words, max_words, out_words, log, log_size);
        /* emplace keeps an entry another thread stored meanwhile: first one wins. */
        auto it = c.map.emplace(key, std::move(spirv)).first;
        return copy_out(it->second, words, max_words, out_words, log, log_size);
    }
    {
        std::lock_guard<std::mutex> gl(c.glslang_lock);
        {
            /* Another thread may have translated it while this one waited for glslang. */
            std::lock_guard<std::mutex> guard(c.lock);
            auto it = c.map.find(key);
            if (it != c.map.end()) {
                c.stats.memory_hits++;
                return copy_out(it->second, words, max_words, out_words, log, log_size);
            }
        }
        /* Or the pipeline warm-up (rsx_hlsl_to_spirv_from_cache_file) may have
         * written its file meanwhile: that one never goes into the map. */
        if (!mi.dir.empty() && cache_load(path, key, mi.fast, spirv)) {
            std::lock_guard<std::mutex> guard(c.lock);
            c.stats.disk_hits++;
            if (c.gen != mi.gen)
                return copy_out(spirv, words, max_words, out_words, log, log_size);
            auto it = c.map.emplace(key, std::move(spirv)).first;
            return copy_out(it->second, words, max_words, out_words, log, log_size);
        }
        if (translate(hlsl, stage, !mi.fast, spirv, log, log_size)) return -1;
        /* Into the map before glslang is free again, so a thread waiting for the
         * same shader finds it there instead of translating it a second time. */
        std::lock_guard<std::mutex> guard(c.lock);
        c.stats.translations++;
        if (c.gen == mi.gen) c.map.emplace(key, spirv);
    }
    /* The file outside both locks; a reader sees the old file or the whole new one. */
    if (!mi.dir.empty()) cache_store(path, key, mi.fast, spirv);
    return copy_out(spirv, words, max_words, out_words, log, log_size);
}

extern "C" u64 rsx_hlsl_to_spirv_key_hash(const char* hlsl, int stage)
{
    if (!hlsl) return 0;
    return (u64)key_hash(cache_key(hlsl, stage));
}

extern "C" int rsx_hlsl_to_spirv_stamp(char* out, u32 out_size)
{
    if (!out || !out_size) return -1;
    Cache& c = cache();
    bool fast;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        fast = fast_mode(c);
    }
    const glslang::Version v = glslang::GetVersion();
    char build[sizeof kTranslatorBuild + 1];
    memcpy(build, kTranslatorBuild, sizeof kTranslatorBuild);
    build[sizeof kTranslatorBuild] = '\0';
    snprintf(out, out_size, "build %s glslang %d.%d.%d format %u", build, v.major, v.minor, v.patch,
             fast ? kCacheFormatFast : kCacheFormatLegalized);
    return 0;
}

/* The pipeline warm-up's request (rsx_vulkan_backend.c, vk-warm): the shader
 * whose disk file is <dir>/<key_hash>.spv. The file holds the whole key, so
 * even a file an older translator wrote (a header this build calls a miss)
 * still says what to translate. One read: the header and key, then the words
 * when the header is this build's. A stale file is translated (one glslang run
 * under glslang_lock, never more) and rewritten before that lock is free, so a
 * thread that waited for glslang finds it on disk (rsx_hlsl_to_spirv looks).
 * Nothing goes into the memory map: the warm-up walks every shader ever
 * listed, and the map is never trimmed -- a later request reads the file. */
extern "C" int rsx_hlsl_to_spirv_from_cache_file(u64 key_hash_wanted, int stage,
                                                 u32* words, u32 max_words, u32* out_words,
                                                 int* how, char* log, u32 log_size)
{
    if (out_words) *out_words = 0;
    if (how) *how = -1;
    if (!words || !out_words || !max_words ||
        (stage != RSX_SHADER_STAGE_VERTEX && stage != RSX_SHADER_STAGE_FRAGMENT)) {
        put_log(log, log_size, "bad arguments", nullptr);
        return -1;
    }
    Cache& c = cache();
    MissInfo mi;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        mi.fast = fast_mode(c);
        mi.dir = cache_dir(c);
        mi.gen = c.gen;
    }
    if (mi.dir.empty()) {
        put_log(log, log_size, "no PS3RECOMP_SPIRV_CACHE", nullptr);
        return -2;
    }
    const std::string path = cache_path_for(mi.dir, (unsigned long long)key_hash_wanted);
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        put_log(log, log_size, "no cache file", path.c_str());
        return -2;
    }
    u32 hdr[kHeaderWords];
    std::string key;
    bool ok = fread(hdr, sizeof hdr, 1, f) == 1 && hdr[0] == kCacheMagic &&
              hdr[kHeaderWords - 2] >= 2 && hdr[kHeaderWords - 2] <= (1u << 24);
    if (ok) {
        key.resize(hdr[kHeaderWords - 2]);
        ok = fread(&key[0], 1, key.size(), f) == key.size() &&
             key[0] == (char)('0' + stage) && key_hash(key) == (unsigned long long)key_hash_wanted &&
             memchr(key.data(), '\0', key.size()) == nullptr;
    }
    if (!ok) {
        fclose(f);
        put_log(log, log_size, "unreadable or foreign cache file", path.c_str());
        return -1;
    }
    std::vector<unsigned int> spirv;
    {
        u32 want[kHeaderWords];
        cache_header(want, key, 0, mi.fast);
        if (memcmp(hdr, want, (kHeaderWords - 1) * sizeof(u32)) == 0 &&
            hdr[kHeaderWords - 1] != 0 && hdr[kHeaderWords - 1] <= (1u << 24)) {
            spirv.resize(hdr[kHeaderWords - 1]);
            if (fread(spirv.data(), sizeof(u32), spirv.size(), f) != spirv.size()) spirv.clear();
        }
    }
    fclose(f);
    if (!spirv.empty()) {
        if (how) *how = 1;
        return copy_out(spirv, words, max_words, out_words, log, log_size);
    }
    {
        std::lock_guard<std::mutex> guard(c.lock);
        auto it = c.map.find(key);
        if (it != c.map.end()) {
            if (how) *how = 0;
            return copy_out(it->second, words, max_words, out_words, log, log_size);
        }
    }
    {
        std::lock_guard<std::mutex> gl(c.glslang_lock);
        {
            std::lock_guard<std::mutex> guard(c.lock);
            auto it = c.map.find(key);
            if (it != c.map.end()) {
                if (how) *how = 0;
                return copy_out(it->second, words, max_words, out_words, log, log_size);
            }
        }
        if (cache_load(path, key, mi.fast, spirv)) {       /* written meanwhile */
            if (how) *how = 1;
            return copy_out(spirv, words, max_words, out_words, log, log_size);
        }
        if (translate(key.c_str() + 1, stage, !mi.fast, spirv, log, log_size)) return -1;
        cache_store(path, key, mi.fast, spirv);
    }
    if (how) *how = 2;
    return copy_out(spirv, words, max_words, out_words, log, log_size);
}

extern "C" int rsx_hlsl_to_spirv_cached(const char* hlsl, int stage)
{
    if (!hlsl) return 0;
    if (stage != RSX_SHADER_STAGE_VERTEX && stage != RSX_SHADER_STAGE_FRAGMENT) return 0;
    Cache& c = cache();
    const std::string key = cache_key(hlsl, stage);
    MissInfo mi;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        if (c.map.find(key) != c.map.end()) return 1;
        mi.fast = fast_mode(c);
        mi.dir = cache_dir(c);
        mi.gen = c.gen;
    }
    if (mi.dir.empty()) return 0;
    std::vector<unsigned int> spirv;
    if (!cache_load(cache_path(mi.dir, key), key, mi.fast, spirv)) return 0;
    std::lock_guard<std::mutex> guard(c.lock);
    c.stats.disk_hits++;
    if (c.gen != mi.gen) return 0;      /* reset meanwhile: let the caller ask again */
    c.map.emplace(key, std::move(spirv));
    return 1;
}

extern "C" int rsx_hlsl_to_spirv_prewarm(void)
{
    /* The decompilers' shape in miniature: a texture array, a sampler array,
     * a constant buffer, varyings. glslang builds a builtin symbol table per
     * stage the first time it parses one; the tables live for the process. */
    static const char* const kVS =
        "cbuffer VPConst : register(b0) { float4 c[4]; };\n"
        "struct VOut { float4 pos : SV_Position; float4 tc0 : TEXCOORD0; };\n"
        "VOut main(float4 a0 : ATTR0, float4 a8 : ATTR8) {\n"
        "  VOut o; o.pos = a0 * c[0]; o.tc0 = a8; return o; }\n";
    static const char* const kPS =
        "Texture2D rsx_tex[16] : register(t0);\n"
        "SamplerState rsx_samp[16] : register(s0);\n"
        "cbuffer PSConstants : register(b1) { float4 k[2]; };\n"
        "float4 main(float4 pos : SV_Position, float4 tc0 : TEXCOORD0) : SV_Target {\n"
        "  return rsx_tex[0].Sample(rsx_samp[0], tc0.xy) * k[0]; }\n";
    Cache& c = cache();
    bool fast;
    {
        std::lock_guard<std::mutex> guard(c.lock);
        fast = fast_mode(c);
    }
    std::lock_guard<std::mutex> gl(c.glslang_lock);
    std::vector<unsigned int> spirv;
    char log[512];
    if (translate(kVS, RSX_SHADER_STAGE_VERTEX, !fast, spirv, log, sizeof log)) return -1;
    spirv.clear();
    if (translate(kPS, RSX_SHADER_STAGE_FRAGMENT, !fast, spirv, log, sizeof log)) return -1;
    return 0;
}

extern "C" void rsx_hlsl_to_spirv_cache_stats(RsxSpirvCacheStats* out)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    if (out) *out = c.stats;
}

extern "C" void rsx_hlsl_to_spirv_cache_reset(void)
{
    Cache& c = cache();
    std::lock_guard<std::mutex> guard(c.lock);
    c.map.clear();
    c.gen++;
    c.dir_read = false;
    c.fast = -1;
    c.stats = {};
}

#else /* !PS3RECOMP_HAVE_SPIRV_TRANSLATION */

extern "C" int rsx_hlsl_to_spirv_available(void) { return 0; }

extern "C" int rsx_hlsl_to_spirv(const char* hlsl, int stage,
                                 u32* words, u32 max_words, u32* out_words,
                                 char* log, u32 log_size)
{
    (void)hlsl; (void)stage; (void)words; (void)max_words;
    if (out_words) *out_words = 0;
    if (log && log_size)
        snprintf(log, log_size, "HLSL -> SPIR-V translation not built (glslang not found)");
    return -1;
}

extern "C" void rsx_hlsl_to_spirv_cache_stats(RsxSpirvCacheStats* out)
{
    if (out) memset(out, 0, sizeof *out);
}

extern "C" void rsx_hlsl_to_spirv_cache_reset(void) {}

extern "C" int rsx_hlsl_to_spirv_cached(const char* hlsl, int stage)
{
    (void)hlsl; (void)stage;
    return 0;
}

extern "C" int rsx_hlsl_to_spirv_prewarm(void) { return -1; }

extern "C" u64 rsx_hlsl_to_spirv_key_hash(const char* hlsl, int stage)
{
    (void)hlsl; (void)stage;
    return 0;
}

extern "C" int rsx_hlsl_to_spirv_stamp(char* out, u32 out_size)
{
    if (out && out_size) out[0] = '\0';
    return -1;
}

extern "C" int rsx_hlsl_to_spirv_from_cache_file(u64 key_hash_wanted, int stage,
                                                 u32* words, u32 max_words, u32* out_words,
                                                 int* how, char* log, u32 log_size)
{
    (void)key_hash_wanted; (void)stage; (void)words; (void)max_words;
    if (out_words) *out_words = 0;
    if (how) *how = -1;
    if (log && log_size) snprintf(log, log_size, "HLSL -> SPIR-V translation not built");
    return -1;
}

#endif
