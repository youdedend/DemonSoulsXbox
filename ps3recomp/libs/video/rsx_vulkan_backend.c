/*
 * ps3recomp - Vulkan RSX Backend. See rsx_vulkan_backend.h.
 *
 * The file, in order:
 *   loader and device      libvulkan by dlopen, Vulkan 1.0 entry points only;
 *                          device choice, BC textures when the device has them
 *   memory, images, submit helpers
 *   vtable fallback path   the null backend's fixed-function contract:
 *                          position = attribute 0, flat colour = attribute 3
 *                          of each triangle's first vertex, texcoord0 =
 *                          attribute 8, fetched and expanded through the
 *                          shared rsx_fetch_attrib(); unit 0 decoded through
 *                          rsx_texture_decode(); depth test, no blend/stencil
 *   vtable guest programs  the same path running the decompilers' HLSL, with
 *                          whole mip chains and per-unit samplers
 *   optional window        SDL2 + swapchain; a present blits the frame into it
 *   draw engine backend    rsx_draw_backend: targets, clears, present and
 *                          readback (E1), pipelines and draws (E2), textures,
 *                          surface views and samplers (E3), depth snapshots
 *                          (E4) -- the stage names in the commit history
 *   public entry points    init picks the path, shutdown undoes everything
 *
 * Without VK_DRAW_BATCH, synchronous: every clear, draw and present is one
 * one-shot command buffer, submitted and waited on. Slow and trivially
 * correct. With it, the draw engine's work is recorded into batches that are
 * submitted without waiting, up to VK_INFLIGHT of them in flight (see
 * "Submission slots" and "Draw batching"); only readbacks wait, and objects
 * are destroyed once the submissions that may use them have completed.
 *
 * Images stay in VK_IMAGE_LAYOUT_GENERAL for their whole life: legal for
 * transfers, sampling and as attachments, so there is no layout bookkeeping.
 *
 * Shaders: libs/video/vulkan/rsx_vk_fallback.{vert,frag}, embedded as SPIR-V.
 * Regenerate after editing them with:
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_vert_spv \
 *       -o rsx_vk_fallback_vert.spv.h rsx_vk_fallback.vert
 *   glslangValidator -V --target-env vulkan1.0 --vn rsx_vk_fallback_frag_spv \
 *       -o rsx_vk_fallback_frag.spv.h rsx_vk_fallback.frag
 * then `expand -t 4` both outputs: glslang indents with tabs, the project
 * with spaces. rsx_vk_depth_color.{vert,frag} (depth_as_color) the same way,
 * as rsx_vk_depth_color_{vert,frag}_spv.
 */

#ifndef _WIN32

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "rsx_vulkan_backend.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_shader_spirv.h"
#include "rsx_draw_engine.h"
#include "vulkan/rsx_vk_fallback_vert.spv.h"
#include "vulkan/rsx_vk_fallback_frag.spv.h"
#include "vulkan/rsx_vk_depth_color_vert.spv.h"
#include "vulkan/rsx_vk_depth_color_frag.spv.h"

/* SDL2 is already required off Windows (cellPad, cellAudio); here it only
 * opens the optional window. Same include style as those two. */
#include <SDL2/SDL.h>
#include <SDL2/SDL_vulkan.h>
#if defined(__ANDROID__)
#include <SDL2/SDL_syswm.h>   /* the window's ANativeWindow (vk_android_frame_rate) */
#endif
#include "../input/host_input_sdl.h"   /* keys and mouse of the own window */
#include "../input/ps3_sdl_lock.h"     /* cellPad/cellAudio call SDL from a guest thread */
/* cellPad.c's block; weak so a build without the pad still links. */
__attribute__((weak)) ps3_host_input* ps3_pad_host_input(void)
{
    static ps3_host_input local;
    return &local;
}
static HostInputSdl s_hisdl;

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* ---------------------------------------------------------------------------
 * Run-time loaded entry points (Vulkan 1.0 core only)
 * -------------------------------------------------------------------------*/
#define VK_GLOBAL_FNS(X) X(vkCreateInstance)
#define VK_INSTANCE_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define VK_DEVICE_FNS(X) \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkQueueSubmit) \
    X(vkGetFenceStatus) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkResetDescriptorPool) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) X(vkGetPipelineCacheData) \
    X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCmdPipelineBarrier) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) \
    X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkCmdBindPipeline) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBounds) \
    X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkCmdBlitImage) \
    X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkGetQueryPoolResults) \
    X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery)
/* Window-system entry points, loaded only when a window was requested, so a
 * headless run never depends on a driver that can present. */
#define VK_WSI_INSTANCE_FNS(X) \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#define VK_WSI_DEVICE_FNS(X) \
    X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)

#define VK_DECLARE(name) static PFN_##name p##name;
static PFN_vkGetInstanceProcAddr pvkGetInstanceProcAddr;
VK_GLOBAL_FNS(VK_DECLARE)
VK_INSTANCE_FNS(VK_DECLARE)
VK_DEVICE_FNS(VK_DECLARE)
VK_WSI_INSTANCE_FNS(VK_DECLARE)
VK_WSI_DEVICE_FNS(VK_DECLARE)

/* ---------------------------------------------------------------------------
 * Backend state
 * -------------------------------------------------------------------------*/
typedef struct vk_vertex {
    float pos[4];
    float col[4];
    float uv[2];
} vk_vertex;

typedef struct vk_buffer {
    VkBuffer       buf;
    VkDeviceMemory mem;
    void*          ptr;
    VkDeviceSize   size;
    int            coherent;
} vk_buffer;

typedef struct vk_image {
    VkImage        img;
    VkDeviceMemory mem;
    VkImageView    view;
} vk_image;

#define VK_SAMPLER_CACHE 32
#define VK_PIPELINE_SLOTS (2 * 2 * 8)   /* ztest x zwrite x compare op */

typedef struct vk_state {
    void*            lib;
    VkInstance       instance;
    VkPhysicalDevice phys;
    VkDevice         device;
    VkQueue          queue;
    u32              queue_family;
    VkPhysicalDeviceMemoryProperties memprops;

    u32              width, height;
    vk_image         color;           /* R8G8B8A8_UNORM                 */
    vk_image         depth;           /* D32_SFLOAT or fallback         */
    VkFormat         depth_format;
    VkImageAspectFlags depth_aspect;  /* DEPTH, plus STENCIL if it has one  */

    VkRenderPass     render_pass;
    VkFramebuffer    framebuffer;
    VkShaderModule   vs, fs;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc_set;
    VkPipelineLayout pipe_layout;
    VkPipeline       pipelines[VK_PIPELINE_SLOTS];
    VkSampler        sampler;

    vk_image         dummy;           /* 1x1 magenta: "nothing bound"    */
    vk_image         tex[RSX_MAX_TEXTURES];   /* decoded guest textures  */
    int              tex_ready[RSX_MAX_TEXTURES];
    /* Guest path only: each unit's sampler, built from its wrap, filter and
     * LOD registers (the fallback path keeps `sampler`, the null backend's
     * nearest + repeat). Cached by register value; VK_NULL_HANDLE = use
     * `sampler`. */
    VkSampler        tex_sampler[RSX_MAX_TEXTURES];
    struct { u64 key; VkSampler s; } samp_cache[VK_SAMPLER_CACHE];
    u32              samp_count;

    vk_buffer        vertices;        /* expanded triangle list          */
    vk_vertex*       cpu_verts;
    size_t           cpu_cap, cpu_count;

    vk_buffer        readback;
    VkCommandPool    pool;
    VkCommandBuffer  cmd;
    VkFence          fence;

    /* A present records and submits on its own pool, command buffer and
     * fences, so its second half can run on a host thread of its own while
     * the FIFO walker records the next frame (rsx_vulkan_backend.h,
     * present_begin/_finish). The queue is shared, and Vulkan wants every
     * vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle on it externally
     * synchronised: queue_mu. present_mu keeps the present's own objects to
     * one present at a time, which matters when a flip in the command stream
     * presents on the walker's thread while a host thread finishes the last. */
    VkCommandPool    present_pool;
    VkCommandBuffer  present_cmd;
    VkFence          present_fence;   /* the copy out of the presented surface */
    VkFence          window_fence;    /* the blit into the swapchain image     */
    int              present_inflight;/* copy submitted, not yet finished      */
    int              present_split;   /* inside rsx_vulkan_backend_present_begin */
    int              present_order;   /* the walker's next command buffer waits */
    pthread_mutex_t  queue_mu;
    pthread_mutex_t  present_mu;

    /* Optional window (PS3RECOMP_VK_WINDOW=1). Rendering stays offscreen
     * either way -- readback and the tests are unchanged -- and a present
     * additionally blits the frame into the window's swapchain. */
    int              eng_active;      /* the register-file engine drives us */
    int              bc_ok;           /* textureCompressionBC enabled       */
    int              depth_bounds_ok; /* depthBounds enabled                */
    int              indep_blend_ok;  /* independentBlend: per-target MRT state */
    int              occ_precise_ok;  /* occlusionQueryPrecise: exact ZPASS sample counts */
    u32              features_hash;   /* FNV-1a of the enabled VkPhysicalDeviceFeatures (vk-warm's stamp) */
    float            aniso;           /* PS3_ANISO: anisotropic filtering on the guest's mipmapped linear samplers */
    u32              max_dim;         /* maxImageDimension2D of the device  */
    int              windowed;
    SDL_Window*      window;
    const char*      inst_exts[16];
    u32              inst_ext_count;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkExtent2D       sc_extent;
    u32              sc_count;
    VkImage          sc_images[8];
    VkSemaphore      sc_done[8];      /* per image: the present waits on it */
    VkSemaphore      sem_acquire;
    double           hold_seconds;

    const rsx_state* state;           /* live RSX state, for draws       */
    u32              clear_argb;
    u32              last_center;
    u32              presented;
    const char*      dump_path;
    u32              dump_every;       /* write every nth presented frame */
} vk_state;

static vk_state s_vk;

#define VK_LOG(...)  fprintf(stderr, "[RSX vulkan] " __VA_ARGS__)
#define VK_CHECK(call, what)                                               \
    do { VkResult r_ = (call);                                             \
         if (r_ != VK_SUCCESS) {                                           \
             VK_LOG("%s failed (VkResult %d)\n", (what), (int)r_);         \
             return -1; } } while (0)

/* ---------------------------------------------------------------------------
 * Loading
 * -------------------------------------------------------------------------*/
/* The instance's Vulkan version. 1.0 everywhere the backend has been tested; Android asks for 1.1 (every
 * API 29+ device's loader has it) so that vk_pick_device can read the driver's name and version string,
 * which a 1.0 instance may not ask for -- what a report from a phone needs most. */
#if defined(__ANDROID__)
#define VK_DES_INSTANCE_API VK_API_VERSION_1_1
#else
#define VK_DES_INSTANCE_API VK_API_VERSION_1_0
#endif

/* Android: the swapchain is made with preTransform IDENTITY on purpose (vk_create_swapchain), and every
 * present then returns VK_SUBOPTIMAL_KHR while the panel is turned; recreating it on that rebuilt the
 * swapchain on every frame. There only OUT_OF_DATE means the window really changed. */
#if defined(__ANDROID__)
#define VK_SUBOPTIMAL_IS_EXPECTED 1
#else
#define VK_SUBOPTIMAL_IS_EXPECTED 0
#endif

/* ---------------------------------------------------------------------------
 * The pipeline cache on disk (RSX_VK_PIPELINE_CACHE; default on Android, 1 elsewhere turns it on).
 *
 * Every pipeline this backend builds goes through one VkPipelineCache, which is read from
 * <PS3RECOMP_SPIRV_CACHE>/vkpipelines.<vendor>-<device>-<driverVersion>.bin at the device's creation
 * and written back (temporary file + rename) by a thread every 10 s while it grows, when the app leaves
 * the screen (Android, vk_android_suspend), at exit() and at the backend's shutdown. Desktop drivers keep
 * their own disk cache of compiled pipelines (Mesa's, NVIDIA's), which vk-warm relies on; PowerVR on
 * Android keeps none: every launch compiled every pipeline again (58 ms each on a Pixel 10, 129 ms the
 * worst), in play as hitches while walking, and vk-warm rebuilt its 245 for nothing each launch (8.4 s of
 * CPU) because nothing it built survived. A file whose header names another vendor, device or
 * pipelineCacheUUID is ignored (the driver would ignore it too); the driver validates the rest.
 * -------------------------------------------------------------------------*/
static struct {
    VkPipelineCache cache;
    char*           path;
    size_t          saved;        /* bytes in the file as last written */
    pthread_mutex_t mu;           /* one write at a time */
    pthread_t       thr;
    int             thr_on, quit, on;
} s_pc = { .mu = PTHREAD_MUTEX_INITIALIZER };

static void vk_pc_save(const char* why)
{
    if (!s_pc.cache || !s_pc.path || !s_vk.device) return;
    pthread_mutex_lock(&s_pc.mu);
    size_t n = 0;
    if (pvkGetPipelineCacheData(s_vk.device, s_pc.cache, &n, NULL) == VK_SUCCESS && n > s_pc.saved) {
        void* buf = malloc(n);
        if (buf && pvkGetPipelineCacheData(s_vk.device, s_pc.cache, &n, buf) == VK_SUCCESS) {
            char tmp[4200];
            snprintf(tmp, sizeof tmp, "%s.tmp", s_pc.path);
            FILE* f = fopen(tmp, "wb");
            int ok = f && fwrite(buf, 1, n, f) == n;
            if (f && fclose(f) != 0) ok = 0;
            if (ok && rename(tmp, s_pc.path) == 0) {
                VK_LOG("pipeline cache saved (%s): %zu KB\n", why, n / 1024);
                s_pc.saved = n;
            } else {
                remove(tmp);
                VK_LOG("pipeline cache not saved (%s): %s\n", why, s_pc.path);
            }
        }
        free(buf);
    }
    pthread_mutex_unlock(&s_pc.mu);
}

static void* vk_pc_thread(void* arg)
{
    (void)arg;
    while (!__atomic_load_n(&s_pc.quit, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 100 && !__atomic_load_n(&s_pc.quit, __ATOMIC_ACQUIRE); i++) usleep(100000);
        if (!__atomic_load_n(&s_pc.quit, __ATOMIC_ACQUIRE)) vk_pc_save("10 s");
    }
    return NULL;
}

static void vk_pc_stop(const char* why)
{
    if (s_pc.thr_on) {
        __atomic_store_n(&s_pc.quit, 1, __ATOMIC_RELEASE);
        pthread_join(s_pc.thr, NULL);
        s_pc.thr_on = 0;
    }
    vk_pc_save(why);
}

static void vk_pc_atexit(void) { vk_pc_stop("exit"); }

/* After the device and its functions; s_vk.phys picked. */
static void vk_pc_init(void)
{
    const char* e = getenv("RSX_VK_PIPELINE_CACHE");
#if defined(__ANDROID__)
    s_pc.on = !(e && e[0] == '0');
#else
    s_pc.on = e && e[0] == '1';
#endif
    const char* dir = getenv("PS3RECOMP_SPIRV_CACHE");
    if (!s_pc.on || !dir || !*dir) { s_pc.on = 0; return; }
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    const size_t n = strlen(dir) + 64u;
    s_pc.path = (char*)malloc(n);
    if (!s_pc.path) return;
    snprintf(s_pc.path, n, "%s/vkpipelines.%04x-%08x-%08x.bin", dir, p.vendorID, p.deviceID, p.driverVersion);
    void* data = NULL;
    size_t size = 0;
    FILE* f = fopen(s_pc.path, "rb");
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0) {
            const long len = ftell(f);
            if (len > 32 && len < (256L << 20) && fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)len)) &&
                fread(data, 1, (size_t)len, f) == (size_t)len)
                size = (size_t)len;
        }
        fclose(f);
    }
    if (size) {   /* VkPipelineCacheHeaderVersionOne: size, version, vendor, device, UUID */
        const u8* h = (const u8*)data;
        u32 hs, ver, ven, dev;
        memcpy(&hs, h, 4); memcpy(&ver, h + 4, 4); memcpy(&ven, h + 8, 4); memcpy(&dev, h + 12, 4);
        if (hs < 32 || ver != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || ven != p.vendorID || dev != p.deviceID ||
            memcmp(h + 16, p.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
            VK_LOG("pipeline cache %s is another driver's: starting anew\n", s_pc.path);
            size = 0;
        }
    }
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                     .initialDataSize = size, .pInitialData = size ? data : NULL };
    VkResult r = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_pc.cache);
    if (r != VK_SUCCESS && size) {   /* the driver refused the data: an empty one */
        ci.initialDataSize = 0; ci.pInitialData = NULL; size = 0;
        r = pvkCreatePipelineCache(s_vk.device, &ci, NULL, &s_pc.cache);
    }
    free(data);
    if (r != VK_SUCCESS) { s_pc.cache = VK_NULL_HANDLE; VK_LOG("no pipeline cache (VkResult %d)\n", (int)r); return; }
    s_pc.saved = size;
    VK_LOG("pipeline cache: %s (%zu KB read)\n", s_pc.path, size / 1024);
    static int atexit_on;
    if (!atexit_on) atexit_on = atexit(vk_pc_atexit) == 0;
    __atomic_store_n(&s_pc.quit, 0, __ATOMIC_RELEASE);
    if (pthread_create(&s_pc.thr, NULL, vk_pc_thread, NULL) == 0) {
        s_pc.thr_on = 1;
        pthread_setname_np(s_pc.thr, "rsx_vk_pcache");
    }
}

/* The backend's shutdown, before the device goes. */
static void vk_pc_shutdown(void)
{
    vk_pc_stop("shutdown");
    if (s_pc.cache) pvkDestroyPipelineCache(s_vk.device, s_pc.cache, NULL);
    s_pc.cache = VK_NULL_HANDLE;
    free(s_pc.path);
    s_pc.path = NULL;
    s_pc.saved = 0;
}

static int vk_load_library(void)
{
    static const char* names[] = { "libvulkan.so.1", "libvulkan.so" };
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !s_vk.lib; i++)
        s_vk.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!s_vk.lib) {
        VK_LOG("no Vulkan loader found (dlopen libvulkan.so.1: %s)\n", dlerror());
        return -1;
    }
    pvkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(s_vk.lib, "vkGetInstanceProcAddr");
    if (!pvkGetInstanceProcAddr) { VK_LOG("libvulkan has no vkGetInstanceProcAddr\n"); return -1; }
#define LOAD_G(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(VK_NULL_HANDLE, #name))) \
        { VK_LOG("missing global function " #name "\n"); return -1; }
    VK_GLOBAL_FNS(LOAD_G)
    return 0;
}

static int vk_load_instance_functions(void)
{
#define LOAD_I(name) \
    if (!(p##name = (PFN_##name)pvkGetInstanceProcAddr(s_vk.instance, #name))) \
        { VK_LOG("missing instance function " #name "\n"); return -1; }
    VK_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_wsi_instance_functions(void)
{
    VK_WSI_INSTANCE_FNS(LOAD_I)
    return 0;
}

static int vk_load_device_functions(void)
{
#define LOAD_D(name) \
    if (!(p##name = (PFN_##name)pvkGetDeviceProcAddr(s_vk.device, #name))) \
        { VK_LOG("missing device function " #name "\n"); return -1; }
    VK_DEVICE_FNS(LOAD_D)
    return 0;
}

static int vk_load_wsi_device_functions(void)
{
    VK_WSI_DEVICE_FNS(LOAD_D)
    return 0;
}

/* ---------------------------------------------------------------------------
 * Device selection: PS3RECOMP_VK_DEVICE if set, else the first discrete GPU,
 * else integrated, else anything that is not a CPU rasteriser, else whatever
 * is there (llvmpipe/lavapipe on a GPU-less CI runner).
 * -------------------------------------------------------------------------*/
static int vk_device_rank(VkPhysicalDeviceType t)
{
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 0;
    default:                                     return 1;
    }
}

static int vk_find_graphics_queue(VkPhysicalDevice pd, u32* family)
{
    u32 n = 0;
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, NULL);
    if (n == 0 || n > 64) return -1;
    VkQueueFamilyProperties props[64];
    pvkGetPhysicalDeviceQueueFamilyProperties(pd, &n, props);
    for (u32 i = 0; i < n; i++) {
        if (!(props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
        if (s_vk.windowed) {           /* the same queue must also present */
            VkBool32 ok = VK_FALSE;
            if (pvkGetPhysicalDeviceSurfaceSupportKHR(pd, i, s_vk.surface, &ok) != VK_SUCCESS || !ok)
                continue;
        }
        *family = i; return 0;
    }
    return -1;
}

static int vk_has_device_extension(VkPhysicalDevice pd, const char* name)
{
    u32 n = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL) != VK_SUCCESS || n == 0) return 0;
    VkExtensionProperties* e = (VkExtensionProperties*)malloc(n * sizeof *e);
    if (!e) return 0;
    int found = 0;
    if (pvkEnumerateDeviceExtensionProperties(pd, NULL, &n, e) == VK_SUCCESS)
        for (u32 i = 0; i < n && !found; i++) found = strcmp(e[i].extensionName, name) == 0;
    free(e);
    return found;
}

static int vk_pick_device(void)
{
    u32 n = 0;
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, NULL), "vkEnumeratePhysicalDevices");
    if (n == 0) { VK_LOG("no Vulkan physical devices\n"); return -1; }
    if (n > 16) n = 16;
    VkPhysicalDevice devs[16];
    VK_CHECK(pvkEnumeratePhysicalDevices(s_vk.instance, &n, devs), "vkEnumeratePhysicalDevices");

    int best = -1, best_rank = -1;
    const char* forced = getenv("PS3RECOMP_VK_DEVICE");
    for (u32 i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        pvkGetPhysicalDeviceProperties(devs[i], &p);
        u32 fam;
        int usable = vk_find_graphics_queue(devs[i], &fam) == 0 &&
                     (!s_vk.windowed ||
                      vk_has_device_extension(devs[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME));
        VK_LOG("device %u: %s (type %d, api %u.%u.%u)%s\n", i, p.deviceName,
               (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion),
               usable ? "" : (s_vk.windowed ? " -- cannot present to the window"
                                            : " -- no graphics queue"));
        if (!usable) continue;
        if (forced) {
            if ((u32)atoi(forced) == i) { best = (int)i; break; }
            continue;
        }
        int rank = vk_device_rank(p.deviceType);
        if (rank > best_rank) { best = (int)i; best_rank = rank; }
    }
    if (best < 0) {
        if (forced) VK_LOG("PS3RECOMP_VK_DEVICE=%s is not a usable device\n", forced);
        else        VK_LOG("no device with a graphics queue\n");
        return -1;
    }
    s_vk.phys = devs[best];
    vk_find_graphics_queue(s_vk.phys, &s_vk.queue_family);
    pvkGetPhysicalDeviceMemoryProperties(s_vk.phys, &s_vk.memprops);
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    /* Vulkan guarantees 4096; the engine's targets and textures may use what
     * the device really has (a title's 4608-wide target on RADV). */
    s_vk.max_dim = p.limits.maxImageDimension2D >= 4096u ? p.limits.maxImageDimension2D : 4096u;
    VK_LOG("using device %d: %s\n", best, p.deviceName);
    VK_LOG("vendor 0x%04x device 0x%04x driverVersion 0x%08x\n", p.vendorID, p.deviceID, p.driverVersion);
    /* The driver's own name and version string (VkPhysicalDeviceDriverProperties, Vulkan 1.2 devices) through
     * vkGetPhysicalDeviceProperties2, which needs a 1.1 instance (VK_DES_INSTANCE_API: Android). */
    if (VK_DES_INSTANCE_API >= VK_API_VERSION_1_1 &&
        (VK_API_VERSION_MINOR(p.apiVersion) >= 2 || VK_API_VERSION_MAJOR(p.apiVersion) > 1)) {
        PFN_vkGetPhysicalDeviceProperties2 gp2 = (PFN_vkGetPhysicalDeviceProperties2)
            pvkGetInstanceProcAddr(s_vk.instance, "vkGetPhysicalDeviceProperties2");
        if (gp2) {
            VkPhysicalDeviceDriverProperties dp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
            VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp };
            gp2(s_vk.phys, &p2);
            VK_LOG("driver: %s / %s (id %d, conformance %u.%u.%u.%u)\n", dp.driverName, dp.driverInfo,
                   (int)dp.driverID, dp.conformanceVersion.major, dp.conformanceVersion.minor,
                   dp.conformanceVersion.subminor, dp.conformanceVersion.patch);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Memory, images, buffers
 * -------------------------------------------------------------------------*/
static int vk_find_memory_type(u32 type_bits, VkMemoryPropertyFlags want, u32* out)
{
    for (u32 i = 0; i < s_vk.memprops.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) &&
            (s_vk.memprops.memoryTypes[i].propertyFlags & want) == want) {
            *out = i; return 0;
        }
    return -1;
}

static int vk_create_image_levels(vk_image* im, VkFormat fmt, u32 w, u32 h, u32 levels,
                                  VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    if (!levels) levels = 1;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = levels, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(pvkCreateImage(s_vk.device, &ici, NULL, &im->img), "vkCreateImage");
    VkMemoryRequirements req;
    pvkGetImageMemoryRequirements(s_vk.device, im->img, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) {
        VK_LOG("no memory type for an image\n"); return -1;
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &im->mem), "vkAllocateMemory(image)");
    VK_CHECK(pvkBindImageMemory(s_vk.device, im->img, im->mem, 0), "vkBindImageMemory");
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { aspect, 0, levels, 0, 1 },
    };
    VK_CHECK(pvkCreateImageView(s_vk.device, &vci, NULL, &im->view), "vkCreateImageView");
    return 0;
}

static int vk_create_image(vk_image* im, VkFormat fmt, u32 w, u32 h,
                           VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    return vk_create_image_levels(im, fmt, w, h, 1, usage, aspect);
}

static void vk_present_wait_gpu(void);

/* VK_DRAW_BATCH (vk_eng_draw): draws recorded into s_vk.cmd and not yet
 * submitted. Anything that records other work, destroys an object or reads
 * results flushes them first. A flush no longer waits (VK_INFLIGHT, the
 * submission slots below): what destroys an object or reads a result waits
 * for every submission still in flight first (vk_wait_all), and every command
 * buffer starts with a full barrier on what was submitted before it. */
static u32 s_eb_pending;
static void vk_eng_flush(void);
static void vk_wait_all(void);
static void vk_eb_reset(u32 slot);  /* a slot's rings and pool, once its submission completed */
/* An object a submission still in flight may use is destroyed once that
 * submission has completed (vk_gc); with nothing in flight, at once. */
enum { VK_GB_VIEW, VK_GB_IMAGE, VK_GB_MEMORY, VK_GB_BUFFER, VK_GB_FRAMEBUFFER, VK_GB_PIPELINE };
static void vk_defer_destroy(int type, u64 handle);
#define VK_H(h) ((u64)(uintptr_t)(h))
static int vk_eb_active(void);       /* batching decided on and on */
static u32 vk_eb_max(void);
static void vk_eb_recorded(void);   /* one more command in the open batch */
static void vk_eb_release(void);    /* engine shutdown: rings and pool */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes);   /* -2: not batched, do it the old way */

static void vk_destroy_image(vk_image* im)
{
    /* Never under a present's copy that may still read it, nor under a
     * submission still in flight (deferred). */
    if (im->img) vk_present_wait_gpu();
    if (im->view) vk_defer_destroy(VK_GB_VIEW, VK_H(im->view));
    if (im->img)  vk_defer_destroy(VK_GB_IMAGE, VK_H(im->img));
    if (im->mem)  vk_defer_destroy(VK_GB_MEMORY, VK_H(im->mem));
    memset(im, 0, sizeof *im);
}

static int vk_create_host_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    const VkMemoryPropertyFlags coh = vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    /* A buffer the GPU only copies into is one the CPU reads back, and the
     * first coherent type is usually write-combined and uncached (RADV's
     * GTT): there the readback memcpy was 82% of the FIFO thread's time in
     * Twisted Metal. Take a cached type for it when there is one; reads
     * invalidate, so a non-coherent one is fine. */
    const VkMemoryPropertyFlags cached = vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const int readback = usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (readback && vk_find_memory_type(req.memoryTypeBits, cached | coh, &type) == 0) b->coherent = 1;
    else if (readback && vk_find_memory_type(req.memoryTypeBits, cached, &type) == 0) b->coherent = 0;
    else if (vk_find_memory_type(req.memoryTypeBits, coh, &type) == 0) b->coherent = 1;
    else if (vk_find_memory_type(req.memoryTypeBits, vis, &type) == 0) b->coherent = 0;
    else { VK_LOG("no host-visible memory for a buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    VK_CHECK(pvkMapMemory(s_vk.device, b->mem, 0, VK_WHOLE_SIZE, 0, &b->ptr), "vkMapMemory");
    b->size = size;
    return 0;
}

/* A buffer only the GPU touches (copies through it stay in VRAM). */
static int vk_create_device_buffer(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VK_CHECK(pvkCreateBuffer(s_vk.device, &bci, NULL, &b->buf), "vkCreateBuffer");
    VkMemoryRequirements req;
    pvkGetBufferMemoryRequirements(s_vk.device, b->buf, &req);
    u32 type;
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) { VK_LOG("no memory for a device buffer\n"); return -1; }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    VK_CHECK(pvkAllocateMemory(s_vk.device, &mai, NULL, &b->mem), "vkAllocateMemory(device buffer)");
    VK_CHECK(pvkBindBufferMemory(s_vk.device, b->buf, b->mem, 0), "vkBindBufferMemory");
    b->ptr = NULL; b->coherent = 0; b->size = size;
    return 0;
}

static void vk_destroy_buffer(vk_buffer* b)
{
    if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);   /* host side only: safe now */
    if (b->buf) vk_defer_destroy(VK_GB_BUFFER, VK_H(b->buf));
    if (b->mem) vk_defer_destroy(VK_GB_MEMORY, VK_H(b->mem));
    memset(b, 0, sizeof *b);
}

/* Host writes to non-coherent memory need a flush; there is no
 * vkFlushMappedMemoryRanges loaded, so writes only ever go to coherent
 * buffers (every desktop/L4T driver exposes one). Reads invalidate. */
static void vk_invalidate(vk_buffer* b)
{
    if (b->coherent) return;
    VkMappedMemoryRange r = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                              .memory = b->mem, .offset = 0, .size = VK_WHOLE_SIZE };
    pvkInvalidateMappedMemoryRanges(s_vk.device, 1, &r);
}

/* ---------------------------------------------------------------------------
 * One-shot command submission
 *
 * The queue is shared with the present (see present_mu in vk_state), so every
 * operation on it goes through these.
 * -------------------------------------------------------------------------*/
static VkResult vk_queue_submit(const VkSubmitInfo* si, VkFence fence)
{
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueueSubmit(s_vk.queue, 1, si, fence);
    pthread_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static VkResult vk_queue_present(const VkPresentInfoKHR* pi)
{
    pthread_mutex_lock(&s_vk.queue_mu);
    const VkResult r = pvkQueuePresentKHR(s_vk.queue, pi);
    pthread_mutex_unlock(&s_vk.queue_mu);
    return r;
}

static void vk_device_idle(void)
{
    if (!s_vk.device || !pvkDeviceWaitIdle) return;
    pthread_mutex_lock(&s_vk.queue_mu);
    pvkDeviceWaitIdle(s_vk.device);
    pthread_mutex_unlock(&s_vk.queue_mu);
}

/* A full execution and memory dependency on everything submitted before
 * this command buffer, the present's copy included. */
/* VK_RP_MERGE (default on, with VK_DRAW_BATCH): consecutive batched draws into
 * the same framebuffer share one render pass instead of each beginning and
 * ending its own behind a full barrier -- rasterization order already orders
 * their blending and depth, and the barrier drained the GPU between every
 * draw. Any other command recorded into s_vk.cmd (a barrier, a copy, a clear,
 * the end of the buffer) ends the open pass first: vk_rp_close, called from
 * vk_cmd_after_everything, vk_barrier_image_on and vk_submit_slot, which
 * every such path goes through before it records. */
static struct { VkRenderPass rp; VkFramebuffer fb; u32 w, h; int open; } s_rp;
static int vk_rp_merge_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("VK_RP_MERGE"); v = !(e && e[0] == '0'); }
    return v;
}
static void vk_rp_close(VkCommandBuffer cb)
{
    if (s_rp.open && cb == s_vk.cmd) { pvkCmdEndRenderPass(cb); s_rp.open = 0; }
}

static void vk_cmd_after_everything(VkCommandBuffer cb)
{
    vk_rp_close(cb);
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                           .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                           .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
}

static void vk_occ_cmd_begun(void);   /* the ZPASS queries' resets (below) */

static int vk_begin(void)
{
    if (s_eb_pending) vk_eng_flush();
    s_rp.open = 0;                  /* never across command buffers */
    VK_CHECK(pvkResetCommandBuffer(s_vk.cmd, 0), "vkResetCommandBuffer");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK_CHECK(pvkBeginCommandBuffer(s_vk.cmd, &bi), "vkBeginCommandBuffer");
    /* A present's copy, or a submission still in flight (VK_INFLIGHT), may
     * still be reading or writing what this buffer is about to touch: order
     * everything here after it. One barrier per command buffer. */
    vk_cmd_after_everything(s_vk.cmd);
    s_vk.present_order = 0;
    vk_occ_cmd_begun();
    return 0;
}

/* VK_SYNC_STATS=1: every 5 s, how many submit-and-waits ran, how long they blocked, and from which
 * call sites (return addresses: resolve with addr2line / perf). Finds the waits a frame pays for. */
#include <time.h>
static int vk_sync_stats_on(void)
{ static int v = -1; if (v < 0) { const char* e = getenv("VK_SYNC_STATS"); v = e && e[0] == '1'; } return v; }
static u64 vk_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec; }
static void vk_pst_note(int blit, u64 ns);   /* the read-back present's two waits (vk_present_complete_locked) */
enum { VK_SS_SITES = 24 };
static struct { void* site[VK_SS_SITES]; u32 n[VK_SS_SITES]; u64 ns[VK_SS_SITES]; u64 t0; } s_ss;
static void vk_sync_note(void* site, u64 ns)
{
    u32 i = 0;
    while (i < VK_SS_SITES && s_ss.site[i] && s_ss.site[i] != site) i++;
    if (i == VK_SS_SITES) i = VK_SS_SITES - 1;
    s_ss.site[i] = site; s_ss.n[i]++; s_ss.ns[i] += ns;
    const u64 now = vk_now_ns();
    if (!s_ss.t0) s_ss.t0 = now;
    if (now - s_ss.t0 >= 5000000000ull) {
        u32 tn = 0; u64 tns = 0;
        for (u32 k = 0; k < VK_SS_SITES && s_ss.site[k]; k++) { tn += s_ss.n[k]; tns += s_ss.ns[k]; }
        fprintf(stderr, "[vk-sync] %u waits, %.1f ms blocked in %.1f s:", tn, tns / 1e6, (now - s_ss.t0) / 1e9);
        for (u32 k = 0; k < VK_SS_SITES && s_ss.site[k]; k++)
            if (s_ss.n[k]) fprintf(stderr, " +%lx=%u/%.1fms", (unsigned long)((char*)s_ss.site[k] - (char*)(void*)&vk_sync_note), s_ss.n[k], s_ss.ns[k] / 1e6);
        fprintf(stderr, "\n");
        memset(&s_ss, 0, sizeof s_ss); s_ss.t0 = now;
    }
}

/* The draw engine's converted-vertex cache (NOTES fix 136, as on Metal): decoded vertices and index
 * lists kept across frames in this host-visible buffer, which the GPU reads in place. The engine owns
 * the layout; this side lends the memory and says which submissions have completed (s_serial_done,
 * below: only a submission whose fence was seen signalled counts).
 * RSX_ENGINE_VCACHE=0 turns the cache off (the engine's own switch). */
#define VK_GEOM_BYTES (256u << 20)
static vk_buffer s_geom;

/* ---------------------------------------------------------------------------
 * Submission slots (VK_INFLIGHT)
 *
 * Every submission used to be waited on, so the GPU only ever worked while
 * the FIFO walker stood still: in Demon's Souls' Boletaria ~40% of the render
 * thread was spent in vkWaitForFences. Now s_vk.cmd is the command buffer of
 * the current slot, one of VK_INFLIGHT (default 4, 1..4) with a fence each
 * (Boletaria submits ~6 batches a frame; with 3 slots the walker still waited
 * ~70 ms a second for a slot, with 4 not at all).
 * A batch flush submits without waiting and moves on to the next slot,
 * waiting only when that slot's previous submission is still running; the
 * batch rings and descriptor pool are per slot (vk_eb_reset), so a slot's are
 * free again exactly when its fence has signalled. vk_submit_and_wait still
 * waits -- for readbacks and the remaining one-shot paths -- and a fence
 * signal covers every earlier submission on the queue, so that wait also
 * completes every slot. VK_INFLIGHT=1 is the old behaviour: the next batch
 * waits for the last one before it records.
 *
 * Serials: each submission takes the next one; s_serial_done is the newest
 * whose completion has been observed (the vertex cache's reuse rule).
 * -------------------------------------------------------------------------*/
#define VK_SLOTS_MAX 4
typedef struct vk_slot {
    VkCommandBuffer cmd;
    VkFence         fence;
    VkSemaphore     acquire;   /* direct present: the swapchain image the submission blits into */
    u64             serial;    /* of its last submission */
    int             pending;   /* submitted, fence not yet seen signalled */
    /* ZPASS queries (vk_occ_*): its pool's queries 0..occ_used-1 are the draws occ_g0.. of its last
     * command buffer; occ_live = recorded and not yet read; occ_dirty = queries to reset first;
     * occ_reset = queries whose reset is recorded in its open command buffer, kept until that
     * buffer is submitted (a buffer that never goes out drops its reset with it). */
    u32             occ_used, occ_g0, occ_dirty, occ_reset;
    int             occ_live;
} vk_slot;
static vk_slot s_slot[VK_SLOTS_MAX];
static u32 s_nslots = 1, s_cur;
static u64 s_serial_next = 1, s_serial_done;

static void vk_occ_completed(vk_slot* S);

static void vk_slot_completed(vk_slot* S)
{
    S->pending = 0;
    if (S->serial > s_serial_done) s_serial_done = S->serial;
    vk_occ_completed(S);
}

static int vk_in_flight(void)
{
    if (s_eb_pending) return 1;
    for (u32 k = 0; k < s_nslots; k++) if (s_slot[k].pending) return 1;
    return 0;
}

typedef struct { u64 serial; u64 handle; int type; } vk_garbage;
static vk_garbage* s_gb;
static u32 s_gb_n, s_gb_cap;

static void vk_destroy_now(int type, u64 h)
{
    switch (type) {
    case VK_GB_VIEW:        pvkDestroyImageView(s_vk.device, (VkImageView)(uintptr_t)h, NULL); break;
    case VK_GB_IMAGE:       pvkDestroyImage(s_vk.device, (VkImage)(uintptr_t)h, NULL); break;
    case VK_GB_MEMORY:      pvkFreeMemory(s_vk.device, (VkDeviceMemory)(uintptr_t)h, NULL); break;
    case VK_GB_BUFFER:      pvkDestroyBuffer(s_vk.device, (VkBuffer)(uintptr_t)h, NULL); break;
    case VK_GB_FRAMEBUFFER: pvkDestroyFramebuffer(s_vk.device, (VkFramebuffer)(uintptr_t)h, NULL); break;
    case VK_GB_PIPELINE:    pvkDestroyPipeline(s_vk.device, (VkPipeline)(uintptr_t)h, NULL); break;
    }
}

static void vk_defer_destroy(int type, u64 h)
{
    if (!h || !s_vk.device) return;
    if (!vk_in_flight()) { vk_destroy_now(type, h); return; }
    if (s_gb_n == s_gb_cap) {
        const u32 next = s_gb_cap ? s_gb_cap * 2u : 256u;
        vk_garbage* g = (vk_garbage*)realloc(s_gb, (size_t)next * sizeof *g);
        if (!g) { vk_wait_all(); vk_destroy_now(type, h); return; }
        s_gb = g; s_gb_cap = next;
    }
    /* The open batch goes out as s_serial_next; without one, the newest
     * submission is the last that can name it. */
    s_gb[s_gb_n].serial = s_eb_pending ? s_serial_next : s_serial_next - 1u;
    s_gb[s_gb_n].handle = h;
    s_gb[s_gb_n].type = type;
    s_gb_n++;
}

/* Destroy what no submission in flight can use any more (oldest first:
 * serials only grow along the list). */
static void vk_gc(void)
{
    u32 n = 0;
    while (n < s_gb_n && s_gb[n].serial <= s_serial_done) { vk_destroy_now(s_gb[n].type, s_gb[n].handle); n++; }
    if (!n) return;
    memmove(s_gb, s_gb + n, (size_t)(s_gb_n - n) * sizeof *s_gb);
    s_gb_n -= n;
}

/* Whichever in-flight submissions have finished by now (no waiting). */
static void vk_slots_poll(void)
{
    for (u32 k = 0; k < s_nslots; k++)
        if (s_slot[k].pending && pvkGetFenceStatus(s_vk.device, s_slot[k].fence) == VK_SUCCESS)
            vk_slot_completed(&s_slot[k]);
}

/* Make slot k the one recorded into, once its last submission is done. */
static void vk_slot_acquire(u32 k)
{
    vk_slot* S = &s_slot[k];
    if (S->pending) {
        const u64 ss_t = vk_sync_stats_on() ? vk_now_ns() : 0;
        pvkWaitForFences(s_vk.device, 1, &S->fence, VK_TRUE, UINT64_MAX);
        if (ss_t) vk_sync_note((void*)&vk_slot_acquire, vk_now_ns() - ss_t);
        vk_slot_completed(S);
    }
    vk_slots_poll();
    if (s_gb_n) vk_gc();
    vk_eb_reset(k);
    s_cur = k;
    s_vk.cmd = S->cmd;
    s_vk.fence = S->fence;
}

/* End and submit the current slot's command buffer. wait: block until it --
 * and with it everything submitted before -- has completed, and keep
 * recording into the same slot; else move on to the next slot. The semaphores
 * are the direct present's (VK_NULL_HANDLE otherwise). */
static int vk_submit_slot(int wait, VkSemaphore wait_sem, VkSemaphore signal_sem, void* site)
{
    vk_slot* S = &s_slot[s_cur];
    s_eb_pending = 0;               /* first: nothing below may re-enter a flush */
    vk_rp_close(S->cmd);
    VK_CHECK(pvkEndCommandBuffer(S->cmd), "vkEndCommandBuffer");
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .waitSemaphoreCount = wait_sem ? 1u : 0u, .pWaitSemaphores = &wait_sem,
                        .pWaitDstStageMask = &wait_stage,
                        .commandBufferCount = 1, .pCommandBuffers = &S->cmd,
                        .signalSemaphoreCount = signal_sem ? 1u : 0u, .pSignalSemaphores = &signal_sem };
    VK_CHECK(pvkResetFences(s_vk.device, 1, &S->fence), "vkResetFences");
    VK_CHECK(vk_queue_submit(&si, S->fence), "vkQueueSubmit");
    S->pending = 1;
    S->occ_reset = 0;               /* its ZPASS queries' reset is on the queue now */
    S->serial = s_serial_next++;
    if (!wait) {
        vk_slot_acquire((s_cur + 1u) % s_nslots);
        return 0;
    }
    const u64 ss_t = vk_sync_stats_on() ? vk_now_ns() : 0;
    VK_CHECK(pvkWaitForFences(s_vk.device, 1, &S->fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
    if (ss_t) vk_sync_note(site, vk_now_ns() - ss_t);
    for (u32 k = 0; k < s_nslots; k++)
        if (s_slot[k].pending) vk_slot_completed(&s_slot[k]);
    if (s_gb_n) vk_gc();
    vk_eb_reset(s_cur);
    return 0;
}

static __attribute__((noinline)) int vk_submit_and_wait(void)
{
    return vk_submit_slot(1, VK_NULL_HANDLE, VK_NULL_HANDLE, __builtin_return_address(0));
}

/* Everything recorded so far submitted and completed: before an object a
 * submission may still use is destroyed or rewritten from the host. */
static __attribute__((noinline)) void vk_wait_all(void)
{
    if (!s_vk.device) return;
    if (s_eb_pending) vk_eng_flush();
    vk_slot* last = NULL;
    for (u32 k = 0; k < s_nslots; k++)
        if (s_slot[k].pending && (!last || s_slot[k].serial > last->serial)) last = &s_slot[k];
    if (!last) return;
    const u64 ss_t = vk_sync_stats_on() ? vk_now_ns() : 0;
    pvkWaitForFences(s_vk.device, 1, &last->fence, VK_TRUE, UINT64_MAX);
    if (ss_t) vk_sync_note(__builtin_return_address(0), vk_now_ns() - ss_t);
    for (u32 k = 0; k < s_nslots; k++)
        if (s_slot[k].pending) vk_slot_completed(&s_slot[k]);
    if (s_gb_n) vk_gc();
}

/* ---------------------------------------------------------------------------
 * ZPASS occlusion counts (NOTES fixes 38 and 132: the D3D12 path is ld_occ_* in rsx_live_draw.c,
 * Metal's eng_occ_* in rsx_metal_backend.m; same switches, same reports).
 *
 * RSX counts the samples that pass the depth and stencil tests while SET_ZPASS_PIXEL_COUNT_ENABLE
 * (0x17CC) is set; CLEAR_REPORT_VALUE (0x17C8) type 1 zeroes the counter and GET_REPORT (0x1800)
 * type 1 stores it. Demon's Souls' lens flares divide the count of a 24x24 probe quad by its area:
 * with the walker's 0xFFFF every flare drew at ~114x full strength, through walls too.
 * Every engine draw made while counting is on is bracketed by an occlusion query, inside its render
 * pass. Queries live in one pool per submission slot (a command buffer holds at most VK_EB_MAX_SETS
 * draws, so VK_OCC_Q never runs out), and draws get free-running global indices: a slot's queries
 * 0..n-1 are its command buffer's draws g0..g0+n-1. A report is the sum over the indices since the
 * last clear. When a slot's fence is seen signalled (vk_slot_completed) its results are read into
 * the per-index ring, and every waiting report whose draws are all read is stored into guest memory
 * (gcm_report_store_value), oldest first -- a frame late at most; the title checks its own label for
 * the report and reads the previous value until the new one is in. A draw never recorded (pipeline
 * not built, say) has no index and counts 0; a command buffer that was never executed drops the
 * reports that reach into it, as Metal drops those of a failed command buffer. The pool is reset in
 * vk_begin, outside any render pass, for the queries the slot's last command buffer used (and again,
 * should the buffer carrying a reset fail to submit: occ_reset).
 * Precise counts need occlusionQueryPrecise (enabled at device creation where the device has it);
 * without it a visible draw may count any non-zero number, which the log says once.
 * RSX_ENGINE_OCCLUSION=0 = the old 0xFFFF (no observer either); RSX_ENGINE_OCC_DBG=1 logs the
 * first 64 reports (3 = all). All of it runs on the thread that records (the slots' thread).
 * -------------------------------------------------------------------------*/
#define VK_OCC_Q        1024u      /* queries per slot pool: VK_EB_MAX_SETS, asserted below */
#define VK_OCC_RING     65536u     /* per-draw counts by global index (a ring) */
#define VK_OCC_PENDING  4096u      /* reports waiting for their counts */
#define VK_OCC_LOST     (~(u64)0)  /* the draw's command buffer never ran */
typedef struct { u32 off, from, to; int main_mem; } vk_occ_report;
static int s_occ_on = -1;          /* -1 undecided, 0 off, 1 on (apart: s_occ stays in .bss) */
static struct {
    int           enabled;         /* 0x17CC: draws are counted (only ever set while on) */
    int           main_mem;        /* the report DMA names main memory */
    u32           next, clear;     /* global draw indices: the next one, the last clear's */
    u32           ph, pt;          /* report ring head (next free) / tail (oldest) */
    VkQueryPool   pool[VK_SLOTS_MAX];
    u64           val[VK_OCC_RING];
    u32           tag[VK_OCC_RING];   /* index + 1 whose count val holds */
    u64           res[VK_OCC_Q];      /* vkGetQueryPoolResults' output */
    vk_occ_report pend[VK_OCC_PENDING];
} s_occ;
extern int g_gcm_zpass_by_host;
void gcm_report_store_value(int main_mem, u32 off, u32 value);

/* Store every waiting report whose draws have all been read, oldest first. */
static void vk_occ_store(void)
{
    static int dbg = -1; static u32 shown;
    while (s_occ.pt != s_occ.ph) {
        const vk_occ_report* r = &s_occ.pend[s_occ.pt % VK_OCC_PENDING];
        u64 sum = 0;
        int lost = 0;
        u32 g = r->from;
        for (; g != r->to; g++) {
            if (s_occ.tag[g % VK_OCC_RING] != g + 1u) break;
            const u64 v = s_occ.val[g % VK_OCC_RING];
            if (v == VK_OCC_LOST) lost = 1; else sum += v;
        }
        if (g != r->to) return;          /* still in flight; later ones wait behind it */
        s_occ.pt++;
        if (lost) continue;              /* keeps its old value */
        gcm_report_store_value(r->main_mem, r->off, sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)sum);
        if (dbg < 0) dbg = getenv("RSX_ENGINE_OCC_DBG") ? atoi(getenv("RSX_ENGINE_OCC_DBG")) : 0;
        if (dbg && (dbg >= 3 || shown < 64u)) { shown++;
            fprintf(stderr, "[occlusion] report off=0x%X draws=%u samples=%llu\n", r->off,
                    r->to - r->from, (unsigned long long)sum); }
    }
}

/* A slot's recorded queries: read once its fence has signalled (ran), else lost. */
static void vk_occ_read(vk_slot* S, int ran)
{
    const u32 n = S->occ_used;
    const VkResult r = ran ? pvkGetQueryPoolResults(s_vk.device, s_occ.pool[S - s_slot], 0, n,
                                                    n * sizeof(u64), s_occ.res, sizeof(u64),
                                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT)
                           : VK_ERROR_DEVICE_LOST;
    for (u32 i = 0; i < n; i++) {
        const u32 g = S->occ_g0 + i;
        s_occ.val[g % VK_OCC_RING] = r == VK_SUCCESS ? s_occ.res[i] : VK_OCC_LOST;
        s_occ.tag[g % VK_OCC_RING] = g + 1u;
    }
    S->occ_live = 0;
}

static void vk_occ_completed(vk_slot* S)
{
    if (S->occ_live) vk_occ_read(S, 1);
    if (s_occ.pt != s_occ.ph) vk_occ_store();
}

/* vk_begin, outside any render pass: the queries this slot's pool used last time (read by now,
 * since the slot is only recorded again after its fence) are reset before they are used again.
 * A reset recorded into a command buffer that then failed to end or submit never ran: occ_reset
 * keeps its range until vk_submit_slot has queued it, so the re-recorded buffer resets it again. */
static void vk_occ_cmd_begun(void)
{
    vk_slot* S = &s_slot[s_cur];
    if (s_occ_on != 1 || !(S->occ_used | S->occ_dirty | S->occ_reset)) return;
    if (S->occ_live) { vk_occ_read(S, 0); vk_occ_store(); }   /* recorded, never submitted */
    u32 n = S->occ_dirty > S->occ_used ? S->occ_dirty : S->occ_used;
    if (S->occ_reset > n) n = S->occ_reset;
    pvkCmdResetQueryPool(s_vk.cmd, s_occ.pool[s_cur], 0, n);
    S->occ_used = S->occ_dirty = 0;
    S->occ_reset = n;
}

static void vk_occ_shutdown(void)
{
    for (u32 k = 0; k < VK_SLOTS_MAX; k++)
        if (s_occ.pool[k]) pvkDestroyQueryPool(s_vk.device, s_occ.pool[k], NULL);
    if (s_occ_on == 1) g_gcm_zpass_by_host = 0;
    memset(&s_occ, 0, sizeof s_occ);
    s_occ_on = -1;
}

static int vk_occ_ready(void)
{
    if (s_occ_on >= 0) return s_occ_on;
    s_occ_on = 0;
    if (!s_vk.device) return 0;
    VkQueryPoolCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                  .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = VK_OCC_Q };
    for (u32 k = 0; k < s_nslots; k++)
        if (pvkCreateQueryPool(s_vk.device, &qci, NULL, &s_occ.pool[k]) != VK_SUCCESS) {
            fprintf(stderr, "[occlusion] no Vulkan query pool; ZPASS reports stay 0xFFFF\n");
            vk_occ_shutdown();
            s_occ_on = 0;
            return 0;
        }
    /* New queries must be reset before their first use: at each slot's next vk_begin, or now for
     * an open batch (after ending its render pass: the next draw begins another). */
    for (u32 k = 0; k < s_nslots; k++) {
        s_slot[k].occ_dirty = VK_OCC_Q; s_slot[k].occ_used = 0; s_slot[k].occ_live = 0;
        s_slot[k].occ_reset = 0;
    }
    if (s_eb_pending) {
        vk_rp_close(s_vk.cmd);
        pvkCmdResetQueryPool(s_vk.cmd, s_occ.pool[s_cur], 0, VK_OCC_Q);
        s_slot[s_cur].occ_dirty = 0;
        s_slot[s_cur].occ_reset = VK_OCC_Q;   /* done once this batch is submitted */
    }
    s_occ_on = 1;
    g_gcm_zpass_by_host = 1;
    fprintf(stderr, "[occlusion] ZPASS reports measured with Vulkan occlusion queries (%u per submission)%s\n",
            VK_OCC_Q, s_vk.occ_precise_ok ? "" : "; no occlusionQueryPrecise: counts may be inexact");
    return 1;
}

/* g_rsx_engine_method_observer: the methods only, in stream order (rsx_draw_engine.c). */
static void vk_occ_method(u32 method, u32 arg)
{
    const u32 m = method & 0x1FFCu;
    if (m != 0x17CCu && m != 0x17C8u && m != 0x1800u && m != 0x01A8u) return;
    if (m == 0x01A8u) { s_occ.main_mem = arg == 0xFEED0001u || arg == 0xBAD68000u; return; }
    if (!vk_occ_ready()) return;
    if (m == 0x17CCu) s_occ.enabled = arg != 0;
    else if (m == 0x17C8u) { if (arg == 1u) s_occ.clear = s_occ.next; }
    else if ((arg >> 24) == 1u && s_occ.ph - s_occ.pt < VK_OCC_PENDING) {
        vk_occ_report* r = &s_occ.pend[s_occ.ph++ % VK_OCC_PENDING];
        r->off = arg & 0xFFFFFFu; r->from = s_occ.clear; r->to = s_occ.next;
        r->main_mem = s_occ.main_mem;
    }
}

/* Inside the draw's render pass, right before it: its query, or ~0u when not counting (one test
 * per draw then). */
static u32 vk_occ_begin_counted(void)
{
    vk_slot* S = &s_slot[s_cur];
    if (S->occ_dirty || S->occ_used >= VK_OCC_Q) return ~0u;     /* never: see vk_occ_ready */
    /* The ring keeps every index a waiting report, or the next one, may still sum. */
    const u32 low = s_occ.pt != s_occ.ph ? s_occ.pend[s_occ.pt % VK_OCC_PENDING].from : s_occ.clear;
    if (s_occ.next - low >= VK_OCC_RING - 1u) return ~0u;
    if (!S->occ_used) S->occ_g0 = s_occ.next;
    const u32 q = S->occ_used++;
    s_occ.next++;
    S->occ_live = 1;
    pvkCmdBeginQuery(s_vk.cmd, s_occ.pool[s_cur], q,
                     s_vk.occ_precise_ok ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    return q;
}
static inline u32 vk_occ_begin(void) { return s_occ.enabled ? vk_occ_begin_counted() : ~0u; }
static inline void vk_occ_end(u32 q)
{
    if (q != ~0u) pvkCmdEndQuery(s_vk.cmd, s_occ.pool[s_cur], q);
}

/* Order this command buffer's use of an image after everything submitted
 * before it; from UNDEFINED it is also the one-time move to GENERAL. */
static void vk_barrier_image_on(VkCommandBuffer cb, VkImage img, VkImageAspectFlags aspect,
                                VkImageLayout old_layout)
{
    vk_rp_close(cb);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = old_layout, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void vk_barrier_image(VkImage img, VkImageAspectFlags aspect, VkImageLayout old_layout)
{
    vk_barrier_image_on(s_vk.cmd, img, aspect, old_layout);
}

/* ---------------------------------------------------------------------------
 * Texture unit 0
 * -------------------------------------------------------------------------*/
static void vk_write_texture_descriptor(void)
{
    VkDescriptorImageInfo ii = { .sampler = s_vk.sampler,
                                 .imageView = s_vk.tex_ready[0] ? s_vk.tex[0].view
                                                                : s_vk.dummy.view,
                                 .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               .dstSet = s_vk.desc_set, .dstBinding = 0,
                               .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                               .pImageInfo = &ii };
    pvkUpdateDescriptorSets(s_vk.device, 1, &w, 0, NULL);
}

/* Replace *dst with an RGBA8 image of `nlv` levels: level m is lw[m] x lh[m]
 * texels, tightly packed, the levels one after another in `rgba`. */
static int vk_upload_texture_levels(vk_image* dst, const u8* rgba,
                                    const u32* lw, const u32* lh, u32 nlv)
{
    VkBufferImageCopy regions[RSX_MAX_TEXTURE_LEVELS];
    if (!nlv || nlv > RSX_MAX_TEXTURE_LEVELS) return -1;
    VkDeviceSize total = 0;
    for (u32 m = 0; m < nlv; m++) {
        regions[m] = (VkBufferImageCopy){
            .bufferOffset = total,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1 },
            .imageExtent = { lw[m], lh[m], 1 },
        };
        total += (VkDeviceSize)lw[m] * lh[m] * 4u;
    }
    vk_buffer staging = {0};
    if (vk_create_host_buffer(&staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !staging.coherent) {
        vk_destroy_buffer(&staging); return -1;
    }
    memcpy(staging.ptr, rgba, (size_t)total);

    vk_image fresh = {0};
    if (vk_create_image_levels(&fresh, VK_FORMAT_R8G8B8A8_UNORM, lw[0], lh[0], nlv,
                               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&fresh); vk_destroy_buffer(&staging); return -1;
    }
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(fresh.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        pvkCmdCopyBufferToImage(s_vk.cmd, staging.buf, fresh.img, VK_IMAGE_LAYOUT_GENERAL,
                                nlv, regions);
        rc = vk_submit_and_wait();
    }
    vk_destroy_buffer(&staging);
    if (rc) { vk_destroy_image(&fresh); return -1; }

    vk_destroy_image(dst);          /* idle: every submission is waited on */
    *dst = fresh;
    return 0;
}

static int vk_upload_texture(vk_image* dst, const u8* rgba, u32 w, u32 h)
{
    return vk_upload_texture_levels(dst, rgba, &w, &h, 1);
}

/* NV4097_SET_TEXTURE_ADDRESS wrap field, one per axis -- the table the Metal
 * backend and the live draw engine use: 1 WRAP, 2 MIRROR, 3 CLAMP_TO_EDGE,
 * 4 BORDER, 5 CLAMP, 6..8 MIRROR_ONCE. Vulkan 1.0 has MIRROR_CLAMP_TO_EDGE
 * only behind an extension, so the MIRROR_ONCE family clamps to edge here --
 * exact for texcoords in [0,1], the mirrored half is what is lost. */
static VkSamplerAddressMode vk_gcm_wrap(u32 w)
{
    switch (w & 0xFu) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;      /* 3, 5..8, unset */
    }
}

/* A unit's sampler from its registers, decoded as the Metal backend's
 * samp_slot_for does: SET_TEXTURE_FILTER min at [18:16] (1 NEAREST,
 * 2 LINEAR, 3..6 the four nearest/linear x nearest/linear-mip pairs), mag at
 * [26:24]; SET_TEXTURE_CONTROL0 max LOD at [18:7], min LOD at [30:19], 4.8
 * fixed point. The LOD bias (FILTER [12:0]) is not applied, as in Metal.
 * VK_NULL_HANDLE on failure: the caller falls back to `sampler`. */
static VkSampler vk_unit_sampler(const rsx_texture_state* t)
{
    const u32 minf = (t->filter >> 16) & 7u, magf = (t->filter >> 24) & 7u;
    const u32 lod  = (t->control0 >> 7) & 0xFFFFFFu;       /* max then min LOD */
    const u64 key  = (u64)minf | ((u64)magf << 3)
                   | ((u64)(t->address & 0x000F0F0Fu) << 6) | ((u64)lod << 26);
    for (u32 i = 0; i < s_vk.samp_count; i++)
        if (s_vk.samp_cache[i].key == key) return s_vk.samp_cache[i].s;
    if (s_vk.samp_count >= VK_SAMPLER_CACHE) return VK_NULL_HANDLE;

    const int mip_present = (minf >= 3);
    const int mip_linear  = (minf == 5 || minf == 6);
    /* A min filter with no mip term samples level 0 only: pin the range. */
    const float min_lod = (float)((t->control0 >> 19) & 0xFFFu) / 256.0f;
    float max_lod = mip_present ? (float)((t->control0 >> 7) & 0xFFFu) / 256.0f : 0.0f;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = (magf == 2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = (minf == 2 || minf == 4 || minf == 6) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(t->address),
        .addressModeV = vk_gcm_wrap(t->address >> 8),
        .addressModeW = vk_gcm_wrap(t->address >> 16),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
    };
    VkSampler smp = VK_NULL_HANDLE;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return VK_NULL_HANDLE;
    s_vk.samp_cache[s_vk.samp_count].key = key;
    s_vk.samp_cache[s_vk.samp_count].s   = smp;
    s_vk.samp_count++;
    return smp;
}

/* One level of a guest texture into tightly packed RGBA8, with the null
 * backend's decode (rsx_null_backend.c, nullsw_bind_texture): formats that
 * decode to fewer than four bytes are splayed, alpha forced opaque. */
static int vk_decode_level_rgba8(u8* dst, const u8* src, u32 w, u32 h,
                                 const rsx_tex_layout* tl)
{
    const u32 pitch = w * 4u;
    if (tl->fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(dst, pitch, src, w, h, tl, rsx_texture_argb_is_rgba());
        return 0;
    }
    const u32 srcp = tl->row_bytes;
    u8* tmp = (u8*)malloc((size_t)srcp * h);
    if (!tmp) return -1;
    rsx_texture_decode(tmp, srcp, src, w, h, tl, 0);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl->bytes_per_texel;
            u8* dp = dst + (size_t)y * pitch + (size_t)x * 4u;
            dp[0] = sp[0];
            dp[1] = tl->bytes_per_texel > 1 ? sp[1] : sp[0];
            dp[2] = tl->bytes_per_texel > 2 ? sp[2] : sp[0];
            dp[3] = 255;
        }
    free(tmp);
    return 0;
}

/* Unit `unit` has nothing usable bound. The fallback path's descriptor only
 * ever shows unit 0, so only that one needs rewriting. */
static void vk_tex_off(u32 unit)
{
    s_vk.tex_ready[unit] = 0;
    s_vk.tex_sampler[unit] = VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* Same decode as the headless null backend (rsx_null_backend.c,
 * nullsw_bind_texture), so both backends sample identical texels. */
static void vk_cb_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit >= RSX_MAX_TEXTURES || !t || !s_vk.device) return;
    if (!(t->control0 & 0x80000000u) || !t->offset) { vk_tex_off(unit); return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { vk_tex_off(unit); return; }

    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { vk_tex_off(unit); return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    /* The whole mip chain, as the Metal backend reads it: SET_TEXTURE_FORMAT's
     * level count above bit 15 and SET_TEXTURE_CONTROL3's row pitch, laid out
     * by the shared rsx_texture_mip_chain() (which clamps the count to what
     * the dimensions allow). Cube maps are not handled yet: face 0 only. */
    const u32 levels    = (t->format >> 16) & 0xFFFFu;
    const u32 row_pitch = t->control3 & 0xFFFFFu;
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const u32 nlv = rsx_texture_mip_chain(fmt, w, h, levels, row_pitch, lv);
    if (!nlv || lv[0].tl.compressed) { vk_tex_off(unit); return; }   /* no BC path yet */

    size_t total = 0, off[RSX_MAX_TEXTURE_LEVELS];
    u32 lw[RSX_MAX_TEXTURE_LEVELS], lh[RSX_MAX_TEXTURE_LEVELS];
    for (u32 m = 0; m < nlv; m++) {
        off[m] = total;
        lw[m] = lv[m].w; lh[m] = lv[m].h;
        total += (size_t)lv[m].w * lv[m].h * 4u;
    }
    u8* buf = (u8*)malloc(total);
    if (!buf) { vk_tex_off(unit); return; }
    for (u32 m = 0; m < nlv; m++)
        if (vk_decode_level_rgba8(buf + off[m], vm_base + ea + lv[m].offset,
                                  lv[m].w, lv[m].h, &lv[m].tl)) {
            free(buf); vk_tex_off(unit); return;
        }
    s_vk.tex_ready[unit] = vk_upload_texture_levels(&s_vk.tex[unit], buf, lw, lh, nlv) == 0;
    free(buf);
    s_vk.tex_sampler[unit] = s_vk.tex_ready[unit] ? vk_unit_sampler(t) : VK_NULL_HANDLE;
    if (unit == 0) vk_write_texture_descriptor();
}

/* ---------------------------------------------------------------------------
 * Render pass, framebuffer, pipelines
 * -------------------------------------------------------------------------*/
static int vk_pick_depth_format(void)
{
    /* With stencil first -- titles use it for shadows, reflections and UI
     * masks -- and D32 first within each group: a D32 depth aspect copies out
     * as 32-bit floats, which is what depth snapshots are built from. */
    static const VkFormat candidates[] = {
        VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
        VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM
    };
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if ((fp.optimalTilingFeatures & need) == need) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    /* TRANSFER_DST is a 1.1 format feature bit; 1.0 drivers may not report
     * it although clears work. Retry on the attachment bit alone. */
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, candidates[i], &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            s_vk.depth_format = candidates[i]; goto chosen;
        }
    }
    VK_LOG("no usable depth format\n");
    return -1;
chosen:
    s_vk.depth_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (s_vk.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
        s_vk.depth_format == VK_FORMAT_D24_UNORM_S8_UINT)
        s_vk.depth_aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return 0;
}

static int vk_create_render_pass(void)
{
    VkAttachmentDescription att[2] = {
        { .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
        { .format = s_vk.depth_format, .samples = VK_SAMPLE_COUNT_1_BIT,
          .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
          .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,     /* ignored without stencil */
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
          .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL },
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 2, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    VK_CHECK(pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_vk.render_pass), "vkCreateRenderPass");

    VkImageView views[2] = { s_vk.color.view, s_vk.depth.view };
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = s_vk.render_pass, .attachmentCount = 2,
                                    .pAttachments = views, .width = s_vk.width,
                                    .height = s_vk.height, .layers = 1 };
    VK_CHECK(pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_vk.framebuffer), "vkCreateFramebuffer");
    return 0;
}

static int vk_create_shader(const uint32_t* code, size_t bytes, VkShaderModule* out)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VK_CHECK(pvkCreateShaderModule(s_vk.device, &ci, NULL, out), "vkCreateShaderModule");
    return 0;
}

static int vk_create_pipeline_objects(void)
{
    if (vk_create_shader(rsx_vk_fallback_vert_spv, sizeof rsx_vk_fallback_vert_spv, &s_vk.vs) ||
        vk_create_shader(rsx_vk_fallback_frag_spv, sizeof rsx_vk_fallback_frag_spv, &s_vk.fs))
        return -1;

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_vk.set_layout),
             "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_vk.desc_pool), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_vk.desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &s_vk.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_vk.desc_set), "vkAllocateDescriptorSets");

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(int32_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_vk.set_layout,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_vk.pipe_layout),
             "vkCreatePipelineLayout");

    /* Nearest + repeat: the null backend's point sample with wrapping. */
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .maxLod = 0.0f };
    VK_CHECK(pvkCreateSampler(s_vk.device, &sci, NULL, &s_vk.sampler), "vkCreateSampler");

    /* A 1x1 magenta dummy keeps the descriptor valid before any bind --
     * the same "not bound" colour the null backend's sampler returns. */
    static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
    if (vk_upload_texture(&s_vk.dummy, magenta, 1, 1)) return -1;
    vk_write_texture_descriptor();
    return 0;
}

/* NV4097 depth function is the GL enum 0x200 NEVER .. 0x207 ALWAYS, which is
 * VkCompareOp 0..7 in the same order. Anything else passes, as in the null
 * and D3D12 backends (including the 1 rsx_state_init seeds). */
static u32 vk_compare_slot(u32 gl_func)
{
    return (gl_func >= 0x200u && gl_func <= 0x207u) ? gl_func - 0x200u
                                                    : (u32)VK_COMPARE_OP_ALWAYS;
}

static VkPipeline vk_get_pipeline(int ztest, int zwrite, u32 cmp)
{
    u32 slot = ((u32)ztest * 2u + (u32)zwrite) * 8u + cmp;
    if (s_vk.pipelines[slot]) return s_vk.pipelines[slot];

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_vk.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_vk.fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, sizeof(vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, pos) },
        { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(vk_vertex, col) },
        { 2, 0, VK_FORMAT_R32G32_SFLOAT,       offsetof(vk_vertex, uv)  },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* No culling: the null backend fills both windings. */
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_vk.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) { VK_LOG("vkCreateGraphicsPipelines failed (%d)\n", (int)r); return VK_NULL_HANDLE; }
    s_vk.pipelines[slot] = p;
    return p;
}

/* ---------------------------------------------------------------------------
 * Draw path
 * -------------------------------------------------------------------------*/
static void vk_cb_track_state(void* ud, const rsx_state* state)
{
    (void)ud; s_vk.state = state;
}

static int vk_push_vertex(const float pos[4], const float col[4], const float uv[4])
{
    if (s_vk.cpu_count == s_vk.cpu_cap) {
        size_t cap = s_vk.cpu_cap ? s_vk.cpu_cap * 2 : 1024;
        vk_vertex* n = (vk_vertex*)realloc(s_vk.cpu_verts, cap * sizeof *n);
        if (!n) return -1;
        s_vk.cpu_verts = n; s_vk.cpu_cap = cap;
    }
    vk_vertex* v = &s_vk.cpu_verts[s_vk.cpu_count++];
    memcpy(v->pos, pos, sizeof v->pos);
    memcpy(v->col, col, sizeof v->col);
    v->uv[0] = uv[0]; v->uv[1] = uv[1];
    return 0;
}

/* One triangle, colour from its first vertex (the null backend's flat shade). */
static void vk_emit_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    float p[3][4], uv[3][4], col[4];
    rsx_fetch_attrib(st, 0, i0, p[0]);
    rsx_fetch_attrib(st, 0, i1, p[1]);
    rsx_fetch_attrib(st, 0, i2, p[2]);
    rsx_fetch_attrib(st, 3, i0, col);
    rsx_fetch_attrib(st, 8, i0, uv[0]);
    rsx_fetch_attrib(st, 8, i1, uv[1]);
    rsx_fetch_attrib(st, 8, i2, uv[2]);
    for (int k = 0; k < 3; k++) vk_push_vertex(p[k], col, uv[k]);
}

/* Called once per expanded triangle: the fixed-function path records the
 * null backend's flat-shaded vertex, the guest path all sixteen attributes. */
typedef void (*vk_tri_fn)(const rsx_state* st, u32 i0, u32 i1, u32 i2);

/* Primitive expansion, identical to the null backend's draw_prim(). */
static void vk_expand(const rsx_state* st, u32 prim, u32 first, u32 count, vk_tri_fn emit)
{
    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3) emit(st, first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            emit(st, first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++) emit(st, first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            emit(st, first + i, first + i + 1, first + i + 2);
            emit(st, first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            emit(st, first + i, first + i + 1, first + i + 3);
            emit(st, first + i, first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines: no coverage, as in the null backend */
    }
}

static int vk_ensure_vertex_buffer(VkDeviceSize bytes)
{
    if (s_vk.vertices.buf && s_vk.vertices.size >= bytes) return 0;
    VkDeviceSize size = s_vk.vertices.size ? s_vk.vertices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_vk.vertices);   /* idle: every submission is waited on */
    if (vk_create_host_buffer(&s_vk.vertices, size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return -1;
    if (!s_vk.vertices.coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}

/* ---------------------------------------------------------------------------
 * Guest programs (stage V3)
 *
 * With the HLSL -> SPIR-V translator built and PS3RECOMP_VK_GUEST_PROGRAMS=1,
 * a draw runs the guest's own vertex and fragment programs, as the Metal
 * backend's guest path does and keyed the same way: decompiled to HLSL by the
 * shared decompilers, translated by rsx_shader_spirv.cpp, cached per program.
 * Constants use the Metal/D3D12 layout: VPConst is the 512 transform
 * constants plus the viewport epilogue, PSConstants the fragment program's
 * inline constants plus fp_alpha.
 *
 * Vertices are still fetched and expanded on the CPU through the shared
 * rsx_fetch_attrib(), now all sixteen attributes (a disabled one reads its
 * constant register, as on the hardware). Every RSX vertex format therefore
 * arrives as float4, and the pipeline has one fixed input layout: location n
 * is attribute n, which is what the vertex decompiler declares.
 *
 * A program that needs a cube map or a vertex texture falls back to the
 * fixed-function path, with a message. Not honoured on this path yet: the RSX
 * viewport and scissor (the whole target is used, as on the fallback path),
 * blending, stencil, culling, per-unit sampler state.
 * -------------------------------------------------------------------------*/
#define VK_VP_CACHE      256
#define VK_FP_CACHE      512
#define VK_GPIPE_CACHE   512
#define VK_FP_MAX_BYTES  4096u              /* bound on a fragment program, as Metal/D3D12 */
#define VK_HLSL_BYTES    (256u * 1024u)
#define VK_SPV_WORDS     (256u * 1024u)
#define VK_VPCONST_BYTES ((RSX_MAX_VERTEX_CONSTANTS + 2u) * 16u)
#define VK_GUEST_ATTRS   16u
#define VK_GUEST_FLOATS  (VK_GUEST_ATTRS * 4u)   /* per vertex */

typedef struct { u32 hash; VkShaderModule mod; } vk_vp_entry;
typedef struct { u64 key; VkShaderModule mod; u32 nconst; } vk_fp_entry;
typedef struct { int vs, fs; u32 depth_key; VkPipeline pipe; } vk_gpipe_entry;

static struct {
    int                   on;
    char*                 hlsl;
    u32*                  spv;
    char                  log[4096];
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      pipe_layout;
    VkDescriptorPool      pool;
    VkDescriptorSet       set;
    vk_buffer             ubo;              /* VPConst at 0, PSConstants at ps_off */
    VkDeviceSize          ps_off;
    VkDeviceSize          max_ubo_range;
    vk_buffer             vertices;
    float*                cpu;
    size_t                cpu_cap, cpu_count;   /* in vertices */
    vk_vp_entry           vp[VK_VP_CACHE];     u32 vp_count;
    vk_fp_entry           fp[VK_FP_CACHE];     u32 fp_count;
    vk_gpipe_entry        pipes[VK_GPIPE_CACHE]; u32 pipe_count;
    rsx_fp_constant_block consts;
    u32                   draws, last_draws;
    u32                   warned;
} s_g;

int rsx_vulkan_backend_guest_programs(void)
{
    const char* v = getenv("PS3RECOMP_VK_GUEST_PROGRAMS");
    return rsx_hlsl_to_spirv_available() && v && v[0] && v[0] != '0';
}

static u32 vk_fnv1a32(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

static u64 vk_fnv1a64(const void* d, size_t n, u64 h)
{
    const u8* p = (const u8*)d;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
    return h;
}

/* Built from the registers, as the Metal and D3D12 backends do. */
static u32 vk_cube_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const rsx_texture_state* t = &st->textures[u];
        const u32 w = (t->image_rect >> 16) & 0xFFFFu, h = t->image_rect & 0xFFFFu;
        if ((t->control0 & 0x80000000u) && (t->format & 4u) && w && w == h) m |= 1u << u;
    }
    return m;
}

static u32 vk_vtex_mask(const rsx_state* st)
{
    u32 m = 0;
    for (u32 u = 0; u < RSX_MAX_VERTEX_TEXTURES; u++)
        if (st->vertex_textures[u].control0 & 0x80000000u) m |= 1u << u;
    return m;
}

static VkShaderModule vk_guest_module(const char* what, int stage)
{
    u32 n = 0;
    if (rsx_hlsl_to_spirv(s_g.hlsl, stage, s_g.spv, VK_SPV_WORDS, &n,
                          s_g.log, sizeof s_g.log) != 0) {
        VK_LOG("%s: %s\n", what, s_g.log);
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)n * 4u, .pCode = s_g.spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        VK_LOG("%s: vkCreateShaderModule failed\n", what);
        return VK_NULL_HANDLE;
    }
    return m;
}

/* The vertex program, keyed on its own bytes to its end bit (as Metal). */
static int vk_vp_slot(const rsx_state* st)
{
    if (st->vp_ucode_bytes < 16) return -1;
    u32 vstart = st->transform_program_start * 16u;
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* uc = st->vp_ucode + vstart;
    const u32 avail = st->vp_ucode_bytes - vstart;
    const u32 instrs = rsx_vp_program_size_instrs(uc, avail);
    const u32 len = instrs ? instrs * 16u : avail;
    const u32 hash = vk_fnv1a32(uc, len);
    for (u32 i = 0; i < s_g.vp_count; i++)
        if (s_g.vp[i].hash == hash) return s_g.vp[i].mod ? (int)i : -1;
    if (s_g.vp_count >= VK_VP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "vertex program %08X", hash);
    VkShaderModule m = VK_NULL_HANDLE;
    const int ni = rsx_vp_decompile_ex(uc, len, 0, s_g.hlsl, VK_HLSL_BYTES);
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_VERTEX);
    if (s_g.vp_count < 32)
        VK_LOG("%s: %d instrs -> %s\n", what, ni, m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.vp_count++;
    s_g.vp[slot].hash = hash;
    s_g.vp[slot].mod  = m;
    return m ? slot : -1;
}

/* The fragment program, resolved and keyed as the Metal backend's
 * fp_slot_for: structure (inline constants live in PSConstants), export
 * width, and the alpha test patched into the source. No cube units here --
 * the caller has already sent those to the fixed-function path. */
static int vk_fp_slot(const rsx_state* st, const u8** uc)
{
    if (!vm_base || st->shader_program == 0) return -1;
    const u32 off = cellGcmResolveLocated((st->shader_program & 3u) == 1u,
                                          st->shader_program & ~3u);
    if (off == 0xFFFFFFFFu) return -1;
    *uc = vm_base + off;
    u64 key = rsx_fp_structural_hash(*uc, VK_FP_MAX_BYTES, 1469598103934665603ull);
    if (!key) return -1;                       /* malformed or unterminated */
    const u32 ctrl     = st->shader_control;
    const u32 ctrl_key = ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS;
    const u32 alpha_en = (st->alpha_test_enable && st->alpha_func != 0x0207u) ? 1u : 0u;
    const u32 alpha_fn = alpha_en ? st->alpha_func : 0u;
    key = vk_fnv1a64(&ctrl_key, sizeof ctrl_key, key);
    key = vk_fnv1a64(&alpha_en, sizeof alpha_en, key);
    key = vk_fnv1a64(&alpha_fn, sizeof alpha_fn, key);
    for (u32 i = 0; i < s_g.fp_count; i++)
        if (s_g.fp[i].key == key) return s_g.fp[i].mod ? (int)i : -1;
    if (s_g.fp_count >= VK_FP_CACHE) return -1;

    char what[64];
    snprintf(what, sizeof what, "fragment program %016llX", (unsigned long long)key);
    VkShaderModule m = VK_NULL_HANDLE;
    u32 nconst = 0;
    int ni = rsx_fp_decompile_buffered_ex(*uc, VK_FP_MAX_BYTES, ctrl, 0,
                                          s_g.hlsl, VK_HLSL_BYTES, &nconst);
    if (ni > 0 && alpha_en &&
        rsx_fp_apply_alpha_test_buffered(s_g.hlsl, VK_HLSL_BYTES, st->alpha_func) < 0)
        ni = -1;
    if (ni <= 0) VK_LOG("%s: decompile failed (%d)\n", what, ni);
    else         m = vk_guest_module(what, RSX_SHADER_STAGE_FRAGMENT);
    if (s_g.fp_count < 32)
        VK_LOG("%s: %d instrs, %u constants -> %s\n", what, ni, nconst,
               m ? "ok" : "FAILED (fixed-function instead)");
    const int slot = (int)s_g.fp_count++;
    s_g.fp[slot].key    = key;
    s_g.fp[slot].mod    = m;
    s_g.fp[slot].nconst = nconst;
    return m ? slot : -1;
}

static VkPipeline vk_guest_pipeline(int vs, int fs, int ztest, int zwrite, u32 cmp)
{
    const u32 dkey = (u32)ztest | ((u32)zwrite << 1) | (cmp << 2);
    for (u32 i = 0; i < s_g.pipe_count; i++)
        if (s_g.pipes[i].vs == vs && s_g.pipes[i].fs == fs && s_g.pipes[i].depth_key == dkey)
            return s_g.pipes[i].pipe;
    if (s_g.pipe_count >= VK_GPIPE_CACHE) return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_g.vp[vs].mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_g.fp[fs].mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, VK_GUEST_FLOATS * 4u, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) {
        va[a].location = a;
        va[a].binding  = 0;
        va[a].format   = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[a].offset   = a * 16u;
    }
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = VK_GUEST_ATTRS, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = ztest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = zwrite ? VK_TRUE : VK_FALSE,
        .depthCompareOp = (VkCompareOp)cmp };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pDepthStencilState = &ds, .pColorBlendState = &cb,
        .pDynamicState = &dy, .layout = s_g.pipe_layout, .renderPass = s_vk.render_pass,
        .subpass = 0 };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) {
        VK_LOG("guest pipeline: vkCreateGraphicsPipelines failed (%d)\n", (int)r);
        return VK_NULL_HANDLE;
    }
    vk_gpipe_entry* e = &s_g.pipes[s_g.pipe_count++];
    e->vs = vs; e->fs = fs; e->depth_key = dkey; e->pipe = p;
    return p;
}

/* One vertex: all sixteen attributes as float4, attribute n at float 4n. */
static int vk_guest_push(const rsx_state* st, u32 idx)
{
    if (s_g.cpu_count == s_g.cpu_cap) {
        size_t cap = s_g.cpu_cap ? s_g.cpu_cap * 2 : 1024;
        float* n = (float*)realloc(s_g.cpu, cap * VK_GUEST_FLOATS * sizeof(float));
        if (!n) return -1;
        s_g.cpu = n; s_g.cpu_cap = cap;
    }
    float* v = s_g.cpu + s_g.cpu_count * VK_GUEST_FLOATS;
    for (u32 a = 0; a < VK_GUEST_ATTRS; a++) rsx_fetch_attrib(st, (int)a, idx, v + a * 4u);
    s_g.cpu_count++;
    return 0;
}

static void vk_guest_tri(const rsx_state* st, u32 i0, u32 i1, u32 i2)
{
    vk_guest_push(st, i0);
    vk_guest_push(st, i1);
    vk_guest_push(st, i2);
}

/* The guest programs' set layout (rsx_shader_spirv.h's binding contract): the
 * engine's pipelines use it too, and the pipeline warm-up (vk-warm) makes an
 * identical one -- the driver's pipeline cache keys on the content. */
static void vk_guest_set_bindings(VkDescriptorSetLayoutBinding b[4])
{
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    b[0] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[2] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    b[3] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES,
                                           VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
}

static int vk_guest_init(void)
{
    if (!rsx_vulkan_backend_guest_programs()) return 0;
    s_g.hlsl = (char*)malloc(VK_HLSL_BYTES);
    s_g.spv  = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!s_g.hlsl || !s_g.spv) { VK_LOG("guest programs: out of memory\n"); return -1; }

    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_g.max_ubo_range = p.limits.maxUniformBufferRange;
    VkDeviceSize align = p.limits.minUniformBufferOffsetAlignment;
    if (align == 0) align = 256;
    s_g.ps_off = (VK_VPCONST_BYTES + align - 1u) / align * align;
    if (VK_VPCONST_BYTES > s_g.max_ubo_range) {
        VK_LOG("guest programs: maxUniformBufferRange %llu < VPConst\n",
               (unsigned long long)s_g.max_ubo_range);
        return -1;
    }

    VkDescriptorSetLayoutBinding b[4];
    vk_guest_set_bindings(b);
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = b };
    VK_CHECK(pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_g.set_layout),
             "vkCreateDescriptorSetLayout(guest)");
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    VK_CHECK(pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_g.pool),
             "vkCreateDescriptorPool(guest)");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_g.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkAllocateDescriptorSets(s_vk.device, &dai, &s_g.set), "vkAllocateDescriptorSets(guest)");
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_g.set_layout };
    VK_CHECK(pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_g.pipe_layout),
             "vkCreatePipelineLayout(guest)");
    if (vk_create_host_buffer(&s_g.ubo,
                              s_g.ps_off + (RSX_FP_MAX_INLINE_CONSTANTS + 1u) * 16u,
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !s_g.ubo.coherent) {
        VK_LOG("guest programs: no host-coherent uniform memory\n");
        return -1;
    }
    s_g.on = 1;
    VK_LOG("guest programs: on (HLSL -> SPIR-V through glslang)\n");
    return 0;
}

static void vk_guest_shutdown(void)
{
    if (s_vk.device) {
        for (u32 i = 0; i < s_g.pipe_count; i++)
            if (s_g.pipes[i].pipe) pvkDestroyPipeline(s_vk.device, s_g.pipes[i].pipe, NULL);
        for (u32 i = 0; i < s_g.vp_count; i++)
            if (s_g.vp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.vp[i].mod, NULL);
        for (u32 i = 0; i < s_g.fp_count; i++)
            if (s_g.fp[i].mod) pvkDestroyShaderModule(s_vk.device, s_g.fp[i].mod, NULL);
        if (s_g.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_g.pipe_layout, NULL);
        if (s_g.pool)        pvkDestroyDescriptorPool(s_vk.device, s_g.pool, NULL);
        if (s_g.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_g.set_layout, NULL);
        vk_destroy_buffer(&s_g.ubo);
        vk_destroy_buffer(&s_g.vertices);
    }
    free(s_g.hlsl);
    free(s_g.spv);
    free(s_g.cpu);
    memset(&s_g, 0, sizeof s_g);
}

static int vk_ensure_buffer(vk_buffer* b, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= bytes) return 0;
    VkDeviceSize size = b->size ? b->size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(b);                 /* idle: every submission is waited on */
    if (vk_create_host_buffer(b, size, usage)) return -1;
    if (!b->coherent) { VK_LOG("vertex memory is not host-coherent\n"); return -1; }
    return 0;
}


/* Returns 1 when the draw went through the guest programs (or had nothing to
 * draw), 0 when the caller must use the fixed-function path instead. */
static int vk_guest_draw(const rsx_state* st, u32 prim, u32 first, u32 count)
{
    if (!s_g.on) return 0;
    if (vk_cube_mask(st) || vk_vtex_mask(st)) {
        if (!(s_g.warned & 1u)) {
            VK_LOG("guest programs: cube maps and vertex textures are not supported "
                   "yet; those draws use the fixed-function path\n");
            s_g.warned |= 1u;
        }
        return 0;
    }
    const int vs = vk_vp_slot(st);
    if (vs < 0) return 0;
    const u8* fp_uc = NULL;
    const int fs = vk_fp_slot(st, &fp_uc);
    if (fs < 0) return 0;
    /* The constant count must be what the program was compiled against. */
    if (rsx_fp_collect_constants(fp_uc, VK_FP_MAX_BYTES, &s_g.consts) < 0 ||
        s_g.consts.count != s_g.fp[fs].nconst)
        return 0;
    const u32 nslots = s_g.consts.count ? s_g.consts.count : 1u;
    const u32 fp_len = (nslots + 1u) * 16u;
    if (fp_len > s_g.max_ubo_range) return 0;

    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_guest_pipeline(vs, fs, ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return 0;

    s_g.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_guest_tri);
    if (!s_g.cpu_count) return 1;
    const VkDeviceSize bytes = (VkDeviceSize)s_g.cpu_count * VK_GUEST_FLOATS * sizeof(float);
    if (vk_ensure_buffer(&s_g.vertices, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) return 0;
    memcpy(s_g.vertices.ptr, s_g.cpu, (size_t)bytes);

    /* VPConst: the 512 transform constants, then the viewport epilogue as the
     * Metal and D3D12 backends write it -- x/y identity, and z remapped from
     * GL clip space to [0, 1] when the guest programmed a z scale. */
    u8* vpc = (u8*)s_g.ubo.ptr;
    memcpy(vpc, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16u);
    float* vpx = (float*)(vpc + RSX_MAX_VERTEX_CONSTANTS * 16u);
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (st->viewport_scale[2] != 0.0f) { vpx[2] = st->viewport_scale[2]; vpx[6] = st->viewport_offset[2]; }
    else                                { vpx[2] = 1.0f;                  vpx[6] = 0.0f; }
    /* PSConstants: inline constants as host-order bit patterns, then fp_alpha. */
    u8* fpc = (u8*)s_g.ubo.ptr + s_g.ps_off;
    memset(fpc, 0, fp_len);
    if (s_g.consts.count) memcpy(fpc, s_g.consts.values, s_g.consts.count * 16u);
    float* alpha = (float*)(fpc + nslots * 16u);
    alpha[0] = rsx_fp_alpha_ref(st->alpha_ref, st->surface_format & 0x1Fu);

    /* Descriptors: rewritten per draw, which is safe because every submission
     * is waited on before the next one is recorded. */
    VkDescriptorBufferInfo bi[2] = {
        { s_g.ubo.buf, 0, VK_VPCONST_BYTES },
        { s_g.ubo.buf, s_g.ps_off, fp_len },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         s_vk.tex_ready[u] ? s_vk.tex[u].view : s_vk.dummy.view,
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ s_vk.tex_sampler[u] ? s_vk.tex_sampler[u] : s_vk.sampler,
                                         VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_g.set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 4, w, 0, NULL);

    if (vk_begin()) return 0;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vpt = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vpt);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_g.pipe_layout,
                             0, 1, &s_g.set, 0, NULL);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_g.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_g.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    if (vk_submit_and_wait()) return 0;
    s_g.draws++;
    return 1;
}

static void vk_draw(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_vk.state;
    if (!st || !s_vk.device || count < 3) return;
    if (vk_guest_draw(st, prim, first, count)) return;

    s_vk.cpu_count = 0;
    vk_expand(st, prim, first, count, vk_emit_tri);
    if (!s_vk.cpu_count) return;

    const VkDeviceSize bytes = (VkDeviceSize)s_vk.cpu_count * sizeof(vk_vertex);
    if (vk_ensure_vertex_buffer(bytes)) return;
    memcpy(s_vk.vertices.ptr, s_vk.cpu_verts, (size_t)bytes);

    /* Depth writes need the test enabled, as on the hardware and in both
     * reference backends. */
    const int ztest  = st->depth_test_enable ? 1 : 0;
    const int zwrite = ztest && st->depth_mask;
    VkPipeline pipe = vk_get_pipeline(ztest, zwrite, vk_compare_slot(st->depth_func));
    if (!pipe) return;
    const int32_t textured = (s_vk.tex_ready[0] && st->vertex_attribs[8].enabled) ? 1 : 0;

    if (vk_begin()) return;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_vk.render_pass, .framebuffer = s_vk.framebuffer,
                                  .renderArea = { { 0, 0 }, { s_vk.width, s_vk.height } } };
    pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* Whole target, as the null backend's ndc_to_px maps it. */
    VkViewport vp = { 0.0f, 0.0f, (float)s_vk.width, (float)s_vk.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { s_vk.width, s_vk.height } };
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_vk.pipe_layout,
                             0, 1, &s_vk.desc_set, 0, NULL);
    pvkCmdPushConstants(s_vk.cmd, s_vk.pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT,
                        0, sizeof textured, &textured);
    VkDeviceSize off = 0;
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &s_vk.vertices.buf, &off);
    pvkCmdDraw(s_vk.cmd, (u32)s_vk.cpu_count, 1, 0, 0);
    pvkCmdEndRenderPass(s_vk.cmd);
    vk_submit_and_wait();
}

static void vk_cb_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    vk_draw(primitive, first, count);
}

static void vk_cb_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* Not read yet, as in the null backend: the harness geometry is
     * non-indexed. Real titles need this; it lands with the index fetch. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

/* ---------------------------------------------------------------------------
 * Clear and present
 * -------------------------------------------------------------------------*/
static void vk_cb_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud; (void)stencil;                       /* no stencil buffer yet */
    s_vk.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the colour channels
     * (all or nothing, as in the null backend). */
    const int do_color = (flags & 0xF0u) != 0;
    const int do_depth = (flags & 0x01u) != 0;
    if (!s_vk.device || (!do_color && !do_depth)) return;

    if (vk_begin()) return;
    if (do_color) {
        VkClearColorValue v;
        v.float32[0] = (float)((color >> 16) & 0xFFu) / 255.0f;   /* R */
        v.float32[1] = (float)((color >>  8) & 0xFFu) / 255.0f;   /* G */
        v.float32[2] = (float)( color        & 0xFFu) / 255.0f;   /* B */
        v.float32[3] = (float)((color >> 24) & 0xFFu) / 255.0f;   /* A */
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    }
    if (do_depth) {
        VkClearDepthStencilValue d = { depth, 0 };
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    }
    vk_submit_and_wait();
}

/* ---------------------------------------------------------------------------
 * Overlays: ps3_overlay_image and ps3_overlay_set (Demon's Souls' boss rush
 * timer, NOTES fix 100). The Vulkan side of rsx_live_draw.c's D3D12
 * ld_overlay_image_draw / ld_overlay_draw and rsx_metal_backend.m's
 * eng_overlay_image_draw: with this backend these are the Linux definitions
 * (rsx_live_draw.c keeps no-op stubs for a Linux build without it, macOS
 * keeps Metal's ps3_overlay_image).
 *
 *   ps3_overlay_image(rgba, w, h, cx, bottom, height), any thread: a
 *     premultiplied RGBA8 picture of at most 2048 x 512, copied under
 *     s_ovl.mu, its generation bumped. rgba NULL (or w/h 0) hides it.
 *   ps3_overlay_set(line, text), any thread: lines 0..3 in the built-in 5x7
 *     font, D3D12's look: centred at the top, line 0 large, the others
 *     smaller, cream on near-black boxes. NULL or "" clears a line; setting
 *     a line to the text it already has changes nothing.
 *
 * At a present, whichever thread records it (the walker for the direct
 * present, vk_eng_present_direct; the present's own thread for
 * vk_present_window), after the frame's blit into the swapchain image and
 * before vkQueuePresentKHR (vk_ovl_record):
 *   - Only when a picture's generation changed, an upload: the picture into
 *     a host-visible staging buffer -- one of 3 per picture, reused only once
 *     the submission that read it has completed (direct: its serial against
 *     s_serial_done; the window present waits for its own submission), and
 *     with none free the upload waits for a later present -- then a copy
 *     into the picture's VkImage, UNDEFINED -> TRANSFER_DST -> SHADER_READ_ONLY
 *     (the barrier also orders it after earlier frames' reads). The image
 *     only grows (rounded up; the picture in its top-left corner); growing it
 *     waits for the device to go idle, a few times a run. The text is
 *     rasterized on the CPU into a picture at the swapchain's own pixel size
 *     whenever a line or the swapchain size changes and goes the same way:
 *     two pictures, the text's drawn first, as on D3D12.
 *   - A render pass over the swapchain image (LOAD; TRANSFER_DST_OPTIMAL ->
 *     PRESENT_SRC_KHR, so it replaces the present's own last barrier), one
 *     triangle per picture with the viewport on the picture's rectangle and
 *     the scissor cut to the image, premultiplied alpha (ONE,
 *     ONE_MINUS_SRC_ALPHA), in the swapchain's format (the UNORM one
 *     vk_create_swapchain picks: values blend as stored, as on D3D12).
 * With neither overlay set a present records exactly what it did before;
 * the test is one atomic load. The swapchain images carry COLOR_ATTACHMENT
 * usage for the render pass (every surface supports it).
 *
 * Placement. Every present here stretches the game's picture (gw x gh, the
 * presented surface or the offscreen target) over the whole swapchain image
 * (W x H): no letterbox, so on the Deck's 1280x800 a 16:9 frame is drawn 11%
 * taller than square. The image overlay's numbers are fractions of the game
 * picture, mapped through that same stretch, so it sits where it would on a
 * 16:9 screen and is stretched exactly like the game's own text:
 *   height  dh = height * H
 *   width   dw = (height * gh) * (w / h) * (W / gw)   (= dh * w / h when W/H = gw/gh)
 *   centred at x = cx * W, bottom edge at y = bottom * H
 * sampled between the picture's edge texels' centres, as on D3D12. The text
 * overlay is D3D12's in swapchain pixels: line 0 at px = H/200 pixels per
 * font pixel, the others H/320 (at least 1), 6*px per character, the first
 * line's top at H/30, each line centred in a box 2*px larger all round,
 * lines 3 boxes' padding apart; drawn 1:1.
 *
 * A swapchain recreation (resize, minimise, OUT_OF_DATE) drops the
 * per-image views and framebuffers, and the render pass and pipeline when
 * the format changes; losing the window drops all of them; shutdown destroys
 * everything (vk_ovl_shutdown, the device idle). A failed creation turns the
 * overlay off for the rest of the run with one message.
 *
 * Shaders (GLSL, built with
 *   glslangValidator -V --target-env vulkan1.0 --vn vk_ovl_{vert,frag}_spv
 * and `expand -t 4`):
 *   #version 450                                      // vertex
 *   layout(push_constant) uniform P { vec4 r; } pc;   // uv of the corners: r.xy top left, r.zw bottom right
 *   layout(location = 0) out vec2 uv;
 *   void main()
 *   {
 *       vec2 q = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
 *       gl_Position = vec4(q * 2.0 - 1.0, 0.0, 1.0);  // one triangle over the viewport
 *       uv = pc.r.xy + (pc.r.zw - pc.r.xy) * q;
 *   }
 *
 *   #version 450                                      // fragment
 *   layout(set = 0, binding = 0) uniform sampler2D t;
 *   layout(location = 0) in vec2 uv;
 *   layout(location = 0) out vec4 o;
 *   void main() { o = textureLod(t, uv, 0.0); }
 * -------------------------------------------------------------------------*/
static const uint32_t vk_ovl_vert_spv[] = {
    0x07230203,0x00010000,0x0008000b,0x0000003e,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000c,0x0000001d,0x0000002c,
    0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00030005,
    0x00000009,0x00000071,0x00060005,0x0000000c,0x565f6c67,0x65747265,0x646e4978,0x00007865,
    0x00060005,0x0000001b,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000001b,
    0x00000000,0x505f6c67,0x7469736f,0x006e6f69,0x00070006,0x0000001b,0x00000001,0x505f6c67,
    0x746e696f,0x657a6953,0x00000000,0x00070006,0x0000001b,0x00000002,0x435f6c67,0x4470696c,
    0x61747369,0x0065636e,0x00070006,0x0000001b,0x00000003,0x435f6c67,0x446c6c75,0x61747369,
    0x0065636e,0x00030005,0x0000001d,0x00000000,0x00030005,0x0000002c,0x00007675,0x00030005,
    0x0000002d,0x00000050,0x00040006,0x0000002d,0x00000000,0x00000072,0x00030005,0x0000002f,
    0x00006370,0x00040047,0x0000000c,0x0000000b,0x0000002a,0x00030047,0x0000001b,0x00000002,
    0x00050048,0x0000001b,0x00000000,0x0000000b,0x00000000,0x00050048,0x0000001b,0x00000001,
    0x0000000b,0x00000001,0x00050048,0x0000001b,0x00000002,0x0000000b,0x00000003,0x00050048,
    0x0000001b,0x00000003,0x0000000b,0x00000004,0x00040047,0x0000002c,0x0000001e,0x00000000,
    0x00030047,0x0000002d,0x00000002,0x00050048,0x0000002d,0x00000000,0x00000023,0x00000000,
    0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
    0x00040017,0x00000007,0x00000006,0x00000002,0x00040020,0x00000008,0x00000007,0x00000007,
    0x00040015,0x0000000a,0x00000020,0x00000001,0x00040020,0x0000000b,0x00000001,0x0000000a,
    0x0004003b,0x0000000b,0x0000000c,0x00000001,0x0004002b,0x0000000a,0x0000000e,0x00000001,
    0x0004002b,0x0000000a,0x00000010,0x00000002,0x00040017,0x00000017,0x00000006,0x00000004,
    0x00040015,0x00000018,0x00000020,0x00000000,0x0004002b,0x00000018,0x00000019,0x00000001,
    0x0004001c,0x0000001a,0x00000006,0x00000019,0x0006001e,0x0000001b,0x00000017,0x00000006,
    0x0000001a,0x0000001a,0x00040020,0x0000001c,0x00000003,0x0000001b,0x0004003b,0x0000001c,
    0x0000001d,0x00000003,0x0004002b,0x0000000a,0x0000001e,0x00000000,0x0004002b,0x00000006,
    0x00000020,0x40000000,0x0004002b,0x00000006,0x00000022,0x3f800000,0x0004002b,0x00000006,
    0x00000025,0x00000000,0x00040020,0x00000029,0x00000003,0x00000017,0x00040020,0x0000002b,
    0x00000003,0x00000007,0x0004003b,0x0000002b,0x0000002c,0x00000003,0x0003001e,0x0000002d,
    0x00000017,0x00040020,0x0000002e,0x00000009,0x0000002d,0x0004003b,0x0000002e,0x0000002f,
    0x00000009,0x00040020,0x00000030,0x00000009,0x00000017,0x00050036,0x00000002,0x00000004,
    0x00000000,0x00000003,0x000200f8,0x00000005,0x0004003b,0x00000008,0x00000009,0x00000007,
    0x0004003d,0x0000000a,0x0000000d,0x0000000c,0x000500c4,0x0000000a,0x0000000f,0x0000000d,
    0x0000000e,0x000500c7,0x0000000a,0x00000011,0x0000000f,0x00000010,0x0004006f,0x00000006,
    0x00000012,0x00000011,0x0004003d,0x0000000a,0x00000013,0x0000000c,0x000500c7,0x0000000a,
    0x00000014,0x00000013,0x00000010,0x0004006f,0x00000006,0x00000015,0x00000014,0x00050050,
    0x00000007,0x00000016,0x00000012,0x00000015,0x0003003e,0x00000009,0x00000016,0x0004003d,
    0x00000007,0x0000001f,0x00000009,0x0005008e,0x00000007,0x00000021,0x0000001f,0x00000020,
    0x00050050,0x00000007,0x00000023,0x00000022,0x00000022,0x00050083,0x00000007,0x00000024,
    0x00000021,0x00000023,0x00050051,0x00000006,0x00000026,0x00000024,0x00000000,0x00050051,
    0x00000006,0x00000027,0x00000024,0x00000001,0x00070050,0x00000017,0x00000028,0x00000026,
    0x00000027,0x00000025,0x00000022,0x00050041,0x00000029,0x0000002a,0x0000001d,0x0000001e,
    0x0003003e,0x0000002a,0x00000028,0x00050041,0x00000030,0x00000031,0x0000002f,0x0000001e,
    0x0004003d,0x00000017,0x00000032,0x00000031,0x0007004f,0x00000007,0x00000033,0x00000032,
    0x00000032,0x00000000,0x00000001,0x00050041,0x00000030,0x00000034,0x0000002f,0x0000001e,
    0x0004003d,0x00000017,0x00000035,0x00000034,0x0007004f,0x00000007,0x00000036,0x00000035,
    0x00000035,0x00000002,0x00000003,0x00050041,0x00000030,0x00000037,0x0000002f,0x0000001e,
    0x0004003d,0x00000017,0x00000038,0x00000037,0x0007004f,0x00000007,0x00000039,0x00000038,
    0x00000038,0x00000000,0x00000001,0x00050083,0x00000007,0x0000003a,0x00000036,0x00000039,
    0x0004003d,0x00000007,0x0000003b,0x00000009,0x00050085,0x00000007,0x0000003c,0x0000003a,
    0x0000003b,0x00050081,0x00000007,0x0000003d,0x00000033,0x0000003c,0x0003003e,0x0000002c,
    0x0000003d,0x000100fd,0x00010038
};
static const uint32_t vk_ovl_frag_spv[] = {
    0x07230203,0x00010000,0x0008000b,0x00000015,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x00000011,0x00030010,
    0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
    0x00000000,0x00030005,0x00000009,0x0000006f,0x00030005,0x0000000d,0x00000074,0x00030005,
    0x00000011,0x00007675,0x00040047,0x00000009,0x0000001e,0x00000000,0x00040047,0x0000000d,
    0x00000021,0x00000000,0x00040047,0x0000000d,0x00000022,0x00000000,0x00040047,0x00000011,
    0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,
    0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,
    0x00000003,0x00000007,0x0004003b,0x00000008,0x00000009,0x00000003,0x00090019,0x0000000a,
    0x00000006,0x00000001,0x00000000,0x00000000,0x00000000,0x00000001,0x00000000,0x0003001b,
    0x0000000b,0x0000000a,0x00040020,0x0000000c,0x00000000,0x0000000b,0x0004003b,0x0000000c,
    0x0000000d,0x00000000,0x00040017,0x0000000f,0x00000006,0x00000002,0x00040020,0x00000010,
    0x00000001,0x0000000f,0x0004003b,0x00000010,0x00000011,0x00000001,0x0004002b,0x00000006,
    0x00000013,0x00000000,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,
    0x00000005,0x0004003d,0x0000000b,0x0000000e,0x0000000d,0x0004003d,0x0000000f,0x00000012,
    0x00000011,0x00070058,0x00000007,0x00000014,0x0000000e,0x00000012,0x00000002,0x00000013,
    0x0003003e,0x00000009,0x00000014,0x000100fd,0x00010038
};

#define VK_OVL_LINES  4          /* D3D12's LD_OV_LINES / LD_OV_CHARS */
#define VK_OVL_CHARS  48
#define VK_OVL_IMG_W  2048       /* ps3_overlay_image's limit, as on D3D12 and Metal */
#define VK_OVL_IMG_H  512
#define VK_OVL_STAGES 3

/* The hand-off: written by any thread under mu, read by the present under mu. */
static struct {
    pthread_mutex_t mu;
    uint8_t* img_px;                 /* the image overlay, img_w x img_h; img_w 0 = hidden */
    int      img_w, img_h;
    float    img_cx, img_bottom, img_height;
    u32      img_gen;                /* bumped by every ps3_overlay_image */
    char     text[VK_OVL_LINES][VK_OVL_CHARS];
    u32      text_gen;               /* bumped when a line's text changes */
    int      text_any;
    int      any;                    /* atomic: an image or a line to draw */
} s_ovl = { .mu = PTHREAD_MUTEX_INITIALIZER };

/* One picture on the GPU. */
typedef struct vk_ovl_pic {
    vk_image        im;              /* RGBA8 iw x ih, sampled; the picture in its top-left corner */
    u32             iw, ih;
    VkDescriptorSet set;             /* im.view + the sampler */
    int             have;            /* up_* describe what the image holds */
    u32             up_gen;
    int             up_w, up_h;
    float           cx, bottom, height;   /* the image overlay's placement, as uploaded */
    int             x, y;                 /* the text picture's, in swapchain pixels */
    struct { vk_buffer b; u64 serial; } st[VK_OVL_STAGES];   /* serial: the direct submission that reads it, 0 none */
    u32             st_next;
} vk_ovl_pic;

/* The render side: the present that records the overlay, under rmu. */
static pthread_mutex_t s_ovr_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    vk_ovl_pic      pic[2];          /* 0 the text, 1 the image: drawn in that order */
    uint8_t*        tx_px;           /* the text rasterized: tx_w x tx_h at tx_x, tx_y */
    size_t          tx_cap;
    int             tx_w, tx_h, tx_x, tx_y;
    int             tx_valid;
    u32             tx_gen, tx_ow, tx_oh, tx_seq;
    int             bad;             /* a creation failed: off for the run */
    VkShaderModule  vs, fs;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkPipelineLayout pl;
    VkSampler       smp;
    VkRenderPass    rp;              /* for rp_fmt */
    VkPipeline      pipe;
    VkFormat        rp_fmt;
    VkFormat        sc_fmt;          /* the swapchain's (vk_create_swapchain) */
    int             sc_color_ok;     /* its images can be colour attachments */
    VkImageView     sc_view[8];
    VkFramebuffer   sc_fb[8];
} s_ovr;

static void vk_ovl_note_any_locked(void)
{
    __atomic_store_n(&s_ovl.any, (s_ovl.img_w > 0) || s_ovl.text_any, __ATOMIC_RELEASE);
}

void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{
    pthread_mutex_lock(&s_ovl.mu);
    if (!rgba || w <= 0 || h <= 0 || w > VK_OVL_IMG_W || h > VK_OVL_IMG_H) {
        s_ovl.img_w = s_ovl.img_h = 0;
    } else {
        uint8_t* np = (uint8_t*)realloc(s_ovl.img_px, (size_t)w * (size_t)h * 4u);
        if (np) {
            s_ovl.img_px = np;
            memcpy(np, rgba, (size_t)w * (size_t)h * 4u);
            s_ovl.img_w = w; s_ovl.img_h = h;
            s_ovl.img_cx = cx; s_ovl.img_bottom = bottom; s_ovl.img_height = height;
        }
    }
    s_ovl.img_gen++;
    vk_ovl_note_any_locked();
    pthread_mutex_unlock(&s_ovl.mu);
}

void ps3_overlay_set(int line, const char* text)
{
    if (line < 0 || line >= VK_OVL_LINES) return;
    char t[VK_OVL_CHARS];
    size_t k = 0;
    if (text) for (; text[k] && k < VK_OVL_CHARS - 1; k++) t[k] = text[k];
    t[k] = 0;
    pthread_mutex_lock(&s_ovl.mu);
    if (strcmp(s_ovl.text[line], t) != 0) {
        memcpy(s_ovl.text[line], t, k + 1);
        s_ovl.text_gen++;
        int any = 0;
        for (int i = 0; i < VK_OVL_LINES; i++) if (s_ovl.text[i][0]) any = 1;
        s_ovl.text_any = any;
        vk_ovl_note_any_locked();
    }
    pthread_mutex_unlock(&s_ovl.mu);
}

/* 5x7 glyphs, one byte per row, bit 4 = leftmost column (rsx_live_draw.c's ld_ov_glyph). */
static const unsigned char* vk_ovl_glyph(char c)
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

/* The text's layout, walked three times: pass 0 the bounds, 1 the boxes, 2 the lit runs. */
typedef struct { int ow, oh, pass, l, t, r, b; uint8_t* px; int pw; } vk_ovl_tctx;

static void vk_ovl_text_rect(vk_ovl_tctx* c, int l, int t, int r, int b, const uint8_t rgba[4])
{
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > c->ow) r = c->ow;
    if (b > c->oh) b = c->oh;
    if (l >= r || t >= b) return;
    if (c->pass == 0) {
        if (c->r <= c->l) { c->l = l; c->t = t; c->r = r; c->b = b; return; }
        if (l < c->l) c->l = l;
        if (t < c->t) c->t = t;
        if (r > c->r) c->r = r;
        if (b > c->b) c->b = b;
        return;
    }
    for (int y = t; y < b; y++) {
        uint8_t* d = c->px + ((size_t)(y - c->t) * (size_t)c->pw + (size_t)(l - c->l)) * 4u;
        for (int x = l; x < r; x++, d += 4) memcpy(d, rgba, 4);
    }
}

/* D3D12's ld_overlay_draw rectangles, same arithmetic. */
static void vk_ovl_text_walk(vk_ovl_tctx* c, const char text[][VK_OVL_CHARS])
{
    /* ld_overlay_draw's colours, 0.03 and (0.92, 0.86, 0.70), opaque */
    static const uint8_t bgc[4] = { 8, 8, 8, 255 }, fgc[4] = { 235, 219, 179, 255 };
    const int ow = c->ow, oh = c->oh;
    int y = oh / 30;
    for (int li = 0; li < VK_OVL_LINES; li++) {
        const int len = (int)strlen(text[li]);
        if (!len) continue;
        int px = li == 0 ? oh / 200 : oh / 320;
        if (px < 1) px = 1;
        const int cw = 6 * px, w = len * cw - px, h = 7 * px;
        const int x0 = (ow - w) / 2, pad = 2 * px;
        if (c->pass != 2) vk_ovl_text_rect(c, x0 - pad, y - pad, x0 + w + pad, y + h + pad, bgc);
        if (c->pass != 1)
            for (int ci = 0; ci < len; ci++) {
                const unsigned char* gl = vk_ovl_glyph(text[li][ci]);
                if (!gl) continue;
                const int gx = x0 + ci * cw;
                for (int row = 0; row < 7; row++)
                    for (int col = 0; col < 5; ) {
                        if (!(gl[row] & (0x10 >> col))) { col++; continue; }
                        int end = col;
                        while (end < 5 && (gl[row] & (0x10 >> end))) end++;
                        const int l = gx + col * px, r = gx + end * px, b = y + (row + 1) * px;
                        if (l >= 0 && r <= ow && b <= oh) vk_ovl_text_rect(c, l, y + row * px, r, b, fgc);
                        col = end;
                    }
            }
        y += h + 3 * pad;
    }
}

/* s_ovr_mu held: the lines into tx_px at the swapchain's size ow x oh (transparent between the
 * boxes). tx_w 0: nothing to draw. */
static void vk_ovl_text_build(const char text[][VK_OVL_CHARS], int ow, int oh)
{
    s_ovr.tx_w = s_ovr.tx_h = 0;
    if (ow < 64 || oh < 64) return;
    vk_ovl_tctx c = { .ow = ow, .oh = oh, .pass = 0 };
    vk_ovl_text_walk(&c, text);
    if (c.r <= c.l || c.b <= c.t) return;
    const int pw = c.r - c.l, ph = c.b - c.t;
    if ((u32)pw > s_vk.max_dim || (u32)ph > s_vk.max_dim) return;
    const size_t bytes = (size_t)pw * (size_t)ph * 4u;
    if (bytes > s_ovr.tx_cap) {
        uint8_t* np = (uint8_t*)realloc(s_ovr.tx_px, bytes);
        if (!np) return;
        s_ovr.tx_px = np; s_ovr.tx_cap = bytes;
    }
    memset(s_ovr.tx_px, 0, bytes);
    c.px = s_ovr.tx_px; c.pw = pw;
    c.pass = 1; vk_ovl_text_walk(&c, text);   /* every box first, then every glyph, as D3D12 clears them */
    c.pass = 2; vk_ovl_text_walk(&c, text);
    s_ovr.tx_w = pw; s_ovr.tx_h = ph; s_ovr.tx_x = c.l; s_ovr.tx_y = c.t;
}

static void vk_ovl_fail(const char* what)
{
    if (!s_ovr.bad) VK_LOG("overlay off for this run: %s\n", what);
    s_ovr.bad = 1;
}

/* Immediate destruction: callers know nothing in flight uses it (an idle device, or a staging
 * buffer whose submission completed). Not vk_destroy_*, whose deferral is the walker's. */
static void vk_ovl_buffer_free(vk_buffer* b)
{
    if (s_vk.device) {
        if (b->ptr) pvkUnmapMemory(s_vk.device, b->mem);
        if (b->buf) pvkDestroyBuffer(s_vk.device, b->buf, NULL);
        if (b->mem) pvkFreeMemory(s_vk.device, b->mem, NULL);
    }
    memset(b, 0, sizeof *b);
}

static void vk_ovl_image_free(vk_image* im)
{
    if (s_vk.device) {
        if (im->view) pvkDestroyImageView(s_vk.device, im->view, NULL);
        if (im->img)  pvkDestroyImage(s_vk.device, im->img, NULL);
        if (im->mem)  pvkFreeMemory(s_vk.device, im->mem, NULL);
    }
    memset(im, 0, sizeof *im);
}

/* s_ovr_mu held, nothing in flight that uses them: the swapchain's views and framebuffers, and
 * with all the render pass and pipeline too (a new format, or no window). */
static void vk_ovl_sc_release_locked(int all)
{
    for (u32 i = 0; i < 8; i++) {
        if (s_vk.device && s_ovr.sc_fb[i])   pvkDestroyFramebuffer(s_vk.device, s_ovr.sc_fb[i], NULL);
        if (s_vk.device && s_ovr.sc_view[i]) pvkDestroyImageView(s_vk.device, s_ovr.sc_view[i], NULL);
        s_ovr.sc_fb[i] = VK_NULL_HANDLE;
        s_ovr.sc_view[i] = VK_NULL_HANDLE;
    }
    if (!all) return;
    if (s_vk.device && s_ovr.pipe) pvkDestroyPipeline(s_vk.device, s_ovr.pipe, NULL);
    if (s_vk.device && s_ovr.rp)   pvkDestroyRenderPass(s_vk.device, s_ovr.rp, NULL);
    s_ovr.pipe = VK_NULL_HANDLE;
    s_ovr.rp = VK_NULL_HANDLE;
}

/* The device idle (a swapchain recreation, the window dropped). */
static void vk_ovl_sc_release(int all)
{
    pthread_mutex_lock(&s_ovr_mu);
    vk_ovl_sc_release_locked(all);
    s_ovr.sc_color_ok = 0;
    pthread_mutex_unlock(&s_ovr_mu);
}

/* vk_create_swapchain, after the new one exists (the device idle): a pass and pipeline made for
 * another format go. */
static void vk_ovl_sc_created(VkFormat fmt, int color_ok)
{
    pthread_mutex_lock(&s_ovr_mu);
    if (s_ovr.rp && s_ovr.rp_fmt != fmt) vk_ovl_sc_release_locked(1);
    s_ovr.sc_fmt = fmt;
    s_ovr.sc_color_ok = color_ok;
    pthread_mutex_unlock(&s_ovr_mu);
}

/* Shutdown, the device idle: everything; the hand-off (what the title last set) stays. */
static void vk_ovl_shutdown(void)
{
    pthread_mutex_lock(&s_ovr_mu);
    vk_ovl_sc_release_locked(1);
    for (int p = 0; p < 2; p++) {
        vk_ovl_image_free(&s_ovr.pic[p].im);
        for (int k = 0; k < VK_OVL_STAGES; k++) vk_ovl_buffer_free(&s_ovr.pic[p].st[k].b);
    }
    if (s_vk.device) {
        if (s_ovr.dpool) pvkDestroyDescriptorPool(s_vk.device, s_ovr.dpool, NULL);   /* frees the sets */
        if (s_ovr.pl)    pvkDestroyPipelineLayout(s_vk.device, s_ovr.pl, NULL);
        if (s_ovr.dsl)   pvkDestroyDescriptorSetLayout(s_vk.device, s_ovr.dsl, NULL);
        if (s_ovr.smp)   pvkDestroySampler(s_vk.device, s_ovr.smp, NULL);
        if (s_ovr.vs)    pvkDestroyShaderModule(s_vk.device, s_ovr.vs, NULL);
        if (s_ovr.fs)    pvkDestroyShaderModule(s_vk.device, s_ovr.fs, NULL);
    }
    free(s_ovr.tx_px);
    memset(&s_ovr, 0, sizeof s_ovr);
    pthread_mutex_unlock(&s_ovr_mu);
}

/* s_ovr_mu held: shaders, sampler, layouts and the two pictures' descriptor sets, once. */
static int vk_ovl_objects(void)
{
    if (s_ovr.pl) return 0;
    VkShaderModuleCreateInfo smi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                     .codeSize = sizeof vk_ovl_vert_spv, .pCode = vk_ovl_vert_spv };
    if (pvkCreateShaderModule(s_vk.device, &smi, NULL, &s_ovr.vs) != VK_SUCCESS) return -1;
    smi.codeSize = sizeof vk_ovl_frag_spv; smi.pCode = vk_ovl_frag_spv;
    if (pvkCreateShaderModule(s_vk.device, &smi, NULL, &s_ovr.fs) != VK_SUCCESS) return -1;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = 0.0f,
    };
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &s_ovr.smp) != VK_SUCCESS) return -1;
    VkDescriptorSetLayoutBinding bind = {
        .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 1, .pBindings = &bind };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dli, NULL, &s_ovr.dsl) != VK_SUCCESS) return -1;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 2, .poolSizeCount = 1, .pPoolSizes = &ps };
    if (pvkCreateDescriptorPool(s_vk.device, &dpi, NULL, &s_ovr.dpool) != VK_SUCCESS) return -1;
    const VkDescriptorSetLayout layouts[2] = { s_ovr.dsl, s_ovr.dsl };
    VkDescriptorSet sets[2];
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_ovr.dpool, .descriptorSetCount = 2,
                                        .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, sets) != VK_SUCCESS) return -1;
    s_ovr.pic[0].set = sets[0];
    s_ovr.pic[1].set = sets[1];
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 4 * sizeof(float) };
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_ovr.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (pvkCreatePipelineLayout(s_vk.device, &pli, NULL, &s_ovr.pl) != VK_SUCCESS) {
        s_ovr.pl = VK_NULL_HANDLE; return -1;
    }
    return 0;
}

/* s_ovr_mu held: the render pass and pipeline for the swapchain's format. The pass takes the
 * image as the blit left it (TRANSFER_DST_OPTIMAL) and hands it to the present. */
static int vk_ovl_pipeline(VkFormat fmt)
{
    if (s_ovr.pipe && s_ovr.rp_fmt == fmt) return 0;
    if (s_ovr.pipe || s_ovr.rp) return -1;   /* another format: vk_create_swapchain drops them first */
    VkAttachmentDescription att = {
        .format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &ref };
    const VkSubpassDependency deps[2] = {
        { VK_SUBPASS_EXTERNAL, 0,   /* after the blit's write */
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 },
        { 0, VK_SUBPASS_EXTERNAL,   /* the present waits on the submission's semaphore */
          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, 0 },
    };
    VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1, .pAttachments = &att,
                                   .subpassCount = 1, .pSubpasses = &sub,
                                   .dependencyCount = 2, .pDependencies = deps };
    if (pvkCreateRenderPass(s_vk.device, &rpi, NULL, &s_ovr.rp) != VK_SUCCESS) {
        s_ovr.rp = VK_NULL_HANDLE; return -1;
    }
    const VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_ovr.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_ovr.fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = {   /* premultiplied alpha */
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = 1, .pAttachments = &cba };
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gpi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dy, .layout = s_ovr.pl, .renderPass = s_ovr.rp,
    };
    if (pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gpi, NULL, &s_ovr.pipe) != VK_SUCCESS) {
        s_ovr.pipe = VK_NULL_HANDLE;
        pvkDestroyRenderPass(s_vk.device, s_ovr.rp, NULL);
        s_ovr.rp = VK_NULL_HANDLE;
        return -1;
    }
    s_ovr.rp_fmt = fmt;
    return 0;
}

static u32 vk_ovl_round_up(u32 v, u32 step) { return (v + step - 1u) / step * step; }

/* s_ovr_mu held (and s_ovl.mu for the image overlay, whose pixels are read in place): a picture
 * whose generation is not the one in p's image goes up, recorded into cb ahead of the render
 * pass. Waits for nothing but a growth of the image. direct: cb is the walker's slot buffer and
 * goes out as submission s_serial_next; else the window present's, waited on at once. */
static void vk_ovl_upload(VkCommandBuffer cb, vk_ovl_pic* p, const uint8_t* px, int w, int h,
                          u32 gen, int direct)
{
    if (p->have && p->up_gen == gen) return;
    if (!px || w <= 0 || h <= 0 || (u32)w > s_vk.max_dim || (u32)h > s_vk.max_dim) return;
    /* The oldest staging buffer, once the submission that read it has completed. */
    const u32 k = p->st_next % VK_OVL_STAGES;
    const u64 serial = p->st[k].serial;
    if (serial && direct && serial > s_serial_done) vk_slots_poll();
    if (serial && serial > __atomic_load_n(&s_serial_done, __ATOMIC_RELAXED)) return;   /* a later present */
    vk_buffer* sb = &p->st[k].b;
    const VkDeviceSize bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    if (sb->size < bytes) {
        vk_ovl_buffer_free(sb);
        if (vk_create_host_buffer(sb, bytes < 65536u ? 65536u : bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
            !sb->coherent) {   /* host writes need coherent memory: no vkFlushMappedMemoryRanges here */
            vk_ovl_buffer_free(sb);
            vk_ovl_fail("no host-visible coherent staging buffer");
            return;
        }
    }
    if (!p->im.img || p->iw < (u32)w || p->ih < (u32)h) {
        u32 nw = vk_ovl_round_up((u32)w, 256u), nh = vk_ovl_round_up((u32)h, 64u);
        if (nw < p->iw) nw = p->iw;
        if (nh < p->ih) nh = p->ih;
        if (nw > s_vk.max_dim) nw = (u32)w;
        if (nh > s_vk.max_dim) nh = (u32)h;
        if (p->im.img) {
            /* Submissions in flight may still sample it, and the set names it: rare (grow-only). */
            vk_device_idle();
            vk_ovl_image_free(&p->im);
        }
        p->have = 0;
        p->iw = p->ih = 0;
        if (vk_create_image(&p->im, VK_FORMAT_R8G8B8A8_UNORM, nw, nh,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_ovl_image_free(&p->im);
            vk_ovl_fail("the picture's image could not be created");
            return;
        }
        p->iw = nw; p->ih = nh;
        VkDescriptorImageInfo ii = { s_ovr.smp, p->im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = p->set,
                                    .dstBinding = 0, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                    .pImageInfo = &ii };
        pvkUpdateDescriptorSets(s_vk.device, 1, &wr, 0, NULL);
    }
    memcpy(sb->ptr, px, (size_t)bytes);   /* visible to the copy: coherent, and written before the submit */
    /* UNDEFINED: the old contents go; the barrier still waits for earlier frames' sampling. */
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = p->im.img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { (u32)w, (u32)h, 1 },
    };
    pvkCmdCopyBufferToImage(cb, sb->buf, p->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    p->st[k].serial = direct ? s_serial_next : 0;
    p->st_next++;
    p->have = 1;
    p->up_gen = gen;
    p->up_w = w; p->up_h = h;
}

/* One picture: viewport on its rectangle (x, y, w, h in swapchain pixels), scissor cut to the
 * image, uv r = the corners' texture coordinates. */
static void vk_ovl_draw_pic(VkCommandBuffer cb, const vk_ovl_pic* p, float x, float y, float w, float h,
                            const float r[4], int W, int H)
{
    if (w < 1.0f || h < 1.0f || w > 16384.0f || h > 16384.0f || x < -16384.0f || y < -16384.0f) return;
    float sx0 = x < 0.0f ? 0.0f : x, sy0 = y < 0.0f ? 0.0f : y;
    float sx1 = x + w > (float)W ? (float)W : x + w, sy1 = y + h > (float)H ? (float)H : y + h;
    const int ix0 = (int)sx0, iy0 = (int)sy0, ix1 = (int)(sx1 + 0.999f), iy1 = (int)(sy1 + 0.999f);
    if (ix1 <= ix0 || iy1 <= iy0) return;
    const VkViewport v = { x, y, w, h, 0.0f, 1.0f };
    const VkRect2D sc = { { ix0, iy0 }, { (u32)(ix1 - ix0), (u32)(iy1 - iy0) } };
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ovr.pl, 0, 1, &p->set, 0, NULL);
    pvkCmdPushConstants(cb, s_ovr.pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 4 * sizeof(float), r);
    pvkCmdSetViewport(cb, 0, 1, &v);
    pvkCmdSetScissor(cb, 0, 1, &sc);
    pvkCmdDraw(cb, 3, 1, 0, 0);
}

/* At a present, after the frame's blit into swapchain image idx (TRANSFER_DST_OPTIMAL), into cb.
 * Returns 1 when it drew: the image is then in PRESENT_SRC_KHR (the render pass's final layout);
 * 0: nothing drawn (uploads may have been recorded) and the caller moves the image to
 * PRESENT_SRC_KHR itself, as before. gw x gh: the game's picture, stretched over the image.
 * direct: cb is the walker's slot buffer (vk_eng_present_direct). */
static int vk_ovl_record(VkCommandBuffer cb, u32 idx, u32 gw, u32 gh, int direct)
{
    if (!__atomic_load_n(&s_ovl.any, __ATOMIC_ACQUIRE)) return 0;   /* the whole cost without an overlay */
    if (!s_vk.device || !gw || !gh) return 0;
    int drawn = 0;
    pthread_mutex_lock(&s_ovr_mu);
    const int W = (int)s_vk.sc_extent.width, H = (int)s_vk.sc_extent.height;
    if (s_ovr.bad || !s_ovr.sc_color_ok || idx >= s_vk.sc_count || idx >= 8 || W <= 0 || H <= 0) goto out;
    if (vk_ovl_objects()) { vk_ovl_fail("its shaders, sampler or layouts could not be created"); goto out; }
    if (vk_ovl_pipeline(s_ovr.sc_fmt)) { vk_ovl_fail("its render pass or pipeline could not be created"); goto out; }

    /* The text: rasterized again when a line or the swapchain's size changed. */
    char text[VK_OVL_LINES][VK_OVL_CHARS];
    pthread_mutex_lock(&s_ovl.mu);
    const int text_any = s_ovl.text_any;
    const u32 text_gen = s_ovl.text_gen;
    if (text_any) memcpy(text, s_ovl.text, sizeof text);
    pthread_mutex_unlock(&s_ovl.mu);
    vk_ovl_pic* const pt = &s_ovr.pic[0];
    if (text_any) {
        if (!s_ovr.tx_valid || s_ovr.tx_gen != text_gen || s_ovr.tx_ow != (u32)W || s_ovr.tx_oh != (u32)H) {
            vk_ovl_text_build((const char (*)[VK_OVL_CHARS])text, W, H);
            s_ovr.tx_valid = 1; s_ovr.tx_gen = text_gen; s_ovr.tx_ow = (u32)W; s_ovr.tx_oh = (u32)H;
            s_ovr.tx_seq++;
        }
        if (s_ovr.tx_w > 0) {
            const u32 before = pt->up_gen; const int had = pt->have;
            vk_ovl_upload(cb, pt, s_ovr.tx_px, s_ovr.tx_w, s_ovr.tx_h, s_ovr.tx_seq, direct);
            if (pt->have && (!had || pt->up_gen != before)) { pt->x = s_ovr.tx_x; pt->y = s_ovr.tx_y; }
        }
    }
    /* The image: copied straight from the hand-off's buffer, under its lock. */
    vk_ovl_pic* const pi = &s_ovr.pic[1];
    pthread_mutex_lock(&s_ovl.mu);
    const int img_on = s_ovl.img_w > 0;
    if (img_on && !s_ovr.bad) {
        const u32 before = pi->up_gen; const int had = pi->have;
        vk_ovl_upload(cb, pi, s_ovl.img_px, s_ovl.img_w, s_ovl.img_h, s_ovl.img_gen, direct);
        if (pi->have && (!had || pi->up_gen != before)) {
            pi->cx = s_ovl.img_cx; pi->bottom = s_ovl.img_bottom; pi->height = s_ovl.img_height;
        }
    }
    pthread_mutex_unlock(&s_ovl.mu);
    if (s_ovr.bad) goto out;
    const int draw_text = text_any && s_ovr.tx_w > 0 && pt->have;
    const int draw_img = img_on && pi->have && pi->height > 0.0f;
    if (!draw_text && !draw_img) goto out;

    /* The swapchain image's view and framebuffer, made on first use. */
    if (!s_ovr.sc_fb[idx]) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s_vk.sc_images[idx],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_ovr.sc_fmt,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        if (!s_ovr.sc_view[idx] &&
            pvkCreateImageView(s_vk.device, &vci, NULL, &s_ovr.sc_view[idx]) != VK_SUCCESS) {
            s_ovr.sc_view[idx] = VK_NULL_HANDLE;
            vk_ovl_fail("a swapchain image view could not be created");
            goto out;
        }
        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = s_ovr.rp, .attachmentCount = 1,
                                        .pAttachments = &s_ovr.sc_view[idx],
                                        .width = (u32)W, .height = (u32)H, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_ovr.sc_fb[idx]) != VK_SUCCESS) {
            s_ovr.sc_fb[idx] = VK_NULL_HANDLE;
            vk_ovl_fail("a swapchain framebuffer could not be created");
            goto out;
        }
    }
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_ovr.rp, .framebuffer = s_ovr.sc_fb[idx],
                                  .renderArea = { { 0, 0 }, { (u32)W, (u32)H } } };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ovr.pipe);
    if (draw_text) {   /* 1:1 in swapchain pixels: pixel centres land on texel centres */
        const float r[4] = { 0.0f, 0.0f, (float)pt->up_w / (float)pt->iw, (float)pt->up_h / (float)pt->ih };
        vk_ovl_draw_pic(cb, pt, (float)pt->x, (float)pt->y, (float)pt->up_w, (float)pt->up_h, r, W, H);
    }
    if (draw_img) {
        /* In the game picture's coordinates, through the present's stretch (see above). */
        const float dh = pi->height * (float)H;
        const float dw = pi->height * (float)gh * ((float)pi->up_w / (float)pi->up_h) * ((float)W / (float)gw);
        const float x = pi->cx * (float)W - dw * 0.5f, y = pi->bottom * (float)H - dh;
        /* the edge texels' centres: nothing past them (an older, larger picture) is ever blended in */
        const float r[4] = { 0.5f / (float)pi->iw, 0.5f / (float)pi->ih,
                             ((float)pi->up_w - 0.5f) / (float)pi->iw, ((float)pi->up_h - 0.5f) / (float)pi->ih };
        vk_ovl_draw_pic(cb, pi, x, y, dw, dh, r, W, H);
    }
    pvkCmdEndRenderPass(cb);
    drawn = 1;
out:
    pthread_mutex_unlock(&s_ovr_mu);
    return drawn;
}

/* ---------------------------------------------------------------------------
 * Optional window: PS3RECOMP_VK_WINDOW=1
 *
 * An SDL2 window with a Vulkan swapchain. Rendering still targets the
 * offscreen image, so readback and every test are unchanged; a present then
 * also blits that image into the next swapchain image. Any failure on this
 * path drops back to headless with a message instead of failing the run.
 * -------------------------------------------------------------------------*/
static int vk_env_on(const char* name)
{
    const char* v = getenv(name);
    return v && v[0] && v[0] != '0';
}

#if defined(__ANDROID__)
static int SDLCALL vk_android_event_watch(void* ud, SDL_Event* e);   /* below, with vk_swapchain_lost */
static void vk_android_frame_rate(void);   /* below: the window's frame rate hint */
#endif
static void vk_window_drop_unlocked(const char* why)
{
    if (why) VK_LOG("window disabled, continuing headless: %s\n", why);
    if (s_vk.device && pvkDeviceWaitIdle) {
        vk_device_idle();
        vk_ovl_sc_release(1);   /* the overlay's swapchain views, framebuffers, pass and pipeline */
        for (u32 i = 0; i < 8; i++)
            if (s_vk.sc_done[i]) {
                pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
                s_vk.sc_done[i] = VK_NULL_HANDLE;
            }
        if (s_vk.sem_acquire) pvkDestroySemaphore(s_vk.device, s_vk.sem_acquire, NULL);
        if (s_vk.swapchain && pvkDestroySwapchainKHR)
            pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
    }
    if (s_vk.surface && s_vk.instance && pvkDestroySurfaceKHR)
        pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
    if (s_vk.window) {
#if defined(__ANDROID__)
        SDL_DelEventWatch(vk_android_event_watch, NULL);
#endif
        SDL_DestroyWindow(s_vk.window);
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    s_vk.window = NULL;
    s_vk.surface = VK_NULL_HANDLE;
    s_vk.swapchain = VK_NULL_HANDLE;
    s_vk.sem_acquire = VK_NULL_HANDLE;
    s_vk.sc_count = 0;
    s_vk.windowed = 0;
}
static void vk_window_drop(const char* why)
{   /* SDL video init/quit: the guest PPU thread may be in SDL_InitSubSystem (cellPad, cellAudio) */
    ps3_sdl_lock(); vk_window_drop_unlocked(why); ps3_sdl_unlock();
}

static void vk_window_open_unlocked(const char* title)
{
    if (!vk_env_on("PS3RECOMP_VK_WINDOW")) return;
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        VK_LOG("window disabled, continuing headless: SDL video init failed: %s\n", SDL_GetError());
        return;
    }
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
    if (vk_env_on("PS3RECOMP_VK_FULLSCREEN")) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    s_vk.window = SDL_CreateWindow(title && title[0] ? title : "ps3recomp",
                                   SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   (int)s_vk.width, (int)s_vk.height, flags);
    s_vk.windowed = 1;          /* so vk_window_drop also shuts SDL video down */
    if (!s_vk.window) {
        char why[256];
        snprintf(why, sizeof why, "SDL_CreateWindow failed: %s", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    unsigned n = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, NULL) || n == 0 || n > 16 ||
        !SDL_Vulkan_GetInstanceExtensions(s_vk.window, &n, s_vk.inst_exts)) {
        char why[256];
        snprintf(why, sizeof why, "no Vulkan surface extensions (%s)", SDL_GetError());
        vk_window_drop(why);
        return;
    }
    s_vk.inst_ext_count = n;
#if defined(__ANDROID__)
    SDL_AddEventWatch(vk_android_event_watch, NULL);
#endif
    const char* hold = getenv("PS3RECOMP_VK_HOLD");
    s_vk.hold_seconds = hold ? atof(hold) : 0.0;
    VK_LOG("window: SDL video driver '%s', %u surface extension(s)\n",
           SDL_GetCurrentVideoDriver(), n);
}
static void vk_window_open(const char* title)
{   /* SDL video init/quit: the guest PPU thread may be in SDL_InitSubSystem (cellPad, cellAudio) */
    ps3_sdl_lock(); vk_window_open_unlocked(title); ps3_sdl_unlock();
}

static int vk_create_swapchain(void)
{
    /* Every caller has the device idle: the overlay's views of the old images go first. */
    vk_ovl_sc_release(0);
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_vk.phys, s_vk.surface, &caps),
             "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        VK_LOG("swapchain images cannot be blit destinations\n"); return -1;
    }

    u32 nf = 0;
    VK_CHECK(pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, NULL),
             "vkGetPhysicalDeviceSurfaceFormatsKHR");
    if (nf == 0) { VK_LOG("surface reports no formats\n"); return -1; }
    if (nf > 64) nf = 64;
    VkSurfaceFormatKHR fmts[64];
    /* VK_INCOMPLETE is fine: a Wayland surface on RADV lists more than 64 (every format in every HDR
     * colour space), and the plain 8-bit sRGB-space ones this needs come first. */
    {
        const VkResult rf = pvkGetPhysicalDeviceSurfaceFormatsKHR(s_vk.phys, s_vk.surface, &nf, fmts);
        if (rf != VK_SUCCESS && rf != VK_INCOMPLETE) {
            VK_LOG("vkGetPhysicalDeviceSurfaceFormatsKHR failed (VkResult %d)\n", (int)rf); return -1;
        }
    }
    /* UNORM, not SRGB: the offscreen target holds the guest's values as-is. */
    VkSurfaceFormatKHR fmt = fmts[0];
    if (nf == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        fmt.format = VK_FORMAT_B8G8R8A8_UNORM;
    } else {
        static const VkFormat pref[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
        int found = 0;
        for (size_t k = 0; k < 2 && !found; k++)
            for (u32 i = 0; i < nf; i++)
                if (fmts[i].format == pref[k]) { fmt = fmts[i]; found = 1; break; }
    }
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, fmt.format, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
        VK_LOG("swapchain format %d cannot be a blit destination\n", (int)fmt.format); return -1;
    }

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w = 0, hh = 0;
        SDL_Vulkan_GetDrawableSize(s_vk.window, &w, &hh);
        ext.width = (u32)w; ext.height = (u32)hh;
        if (ext.width  < caps.minImageExtent.width)  ext.width  = caps.minImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.width  > caps.maxImageExtent.width)  ext.width  = caps.maxImageExtent.width;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }
    if (!ext.width || !ext.height) { VK_LOG("window has no drawable area\n"); return -1; }

    u32 count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;

    static const VkCompositeAlphaFlagBitsKHR alphas[] = {
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
    };
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (size_t k = 0; k < 4; k++)
        if (caps.supportedCompositeAlpha & alphas[k]) { alpha = alphas[k]; break; }

    /* PS3RECOMP_VK_PRESENT_MODE=fifo|mailbox|immediate; unset = FIFO, the one
     * mode every driver has. A mode the surface does not offer falls back to
     * FIFO. */
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    { const char* e = getenv("PS3RECOMP_VK_PRESENT_MODE");
      VkPresentModeKHR want = VK_PRESENT_MODE_FIFO_KHR;
      if (e && !strcmp(e, "mailbox"))   want = VK_PRESENT_MODE_MAILBOX_KHR;
      if (e && !strcmp(e, "immediate")) want = VK_PRESENT_MODE_IMMEDIATE_KHR;
      u32 nm = 0;
      VkPresentModeKHR modes[16];
      if (want != mode && pvkGetPhysicalDeviceSurfacePresentModesKHR &&
          pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &nm, NULL) == VK_SUCCESS) {
          if (nm > 16) nm = 16;
          if (pvkGetPhysicalDeviceSurfacePresentModesKHR(s_vk.phys, s_vk.surface, &nm, modes) == VK_SUCCESS)
              for (u32 i = 0; i < nm; i++) if (modes[i] == want) mode = want;
          if (mode != want) VK_LOG("present mode %s not offered, FIFO\n", e);
      } }
    VkSwapchainKHR old = s_vk.swapchain;
    /* Android: a landscape window on a portrait panel reports currentTransform ROTATE_90/270, which means
     * "the app draws its frames pre-rotated". The backend draws them upright into a landscape-sized image,
     * so with currentTransform the picture came out turned 90 degrees (Pixel 10). IDENTITY (always
     * supported) has the compositor rotate it instead -- a little GPU time; pre-rotating is the faster way. */
    VkSurfaceTransformFlagBitsKHR pre = caps.currentTransform;
#if defined(__ANDROID__)
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) pre = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#endif
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = s_vk.surface, .minImageCount = count,
        .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = ext, .imageArrayLayers = 1,
        /* COLOR_ATTACHMENT for the overlays' render pass (vk_ovl_record); every surface has it */
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      (caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = pre, .compositeAlpha = alpha,
        .presentMode = mode,
        .clipped = VK_TRUE, .oldSwapchain = old,
    };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = pvkCreateSwapchainKHR(s_vk.device, &sci, NULL, &sc);
    if (old) pvkDestroySwapchainKHR(s_vk.device, old, NULL);
    s_vk.swapchain = VK_NULL_HANDLE;
    if (r != VK_SUCCESS) { VK_LOG("vkCreateSwapchainKHR failed (VkResult %d)\n", (int)r); return -1; }
    s_vk.swapchain = sc;

    u32 n = 0;
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, NULL), "vkGetSwapchainImagesKHR");
    if (n == 0 || n > 8) { VK_LOG("unsupported swapchain image count %u\n", n); return -1; }
    VK_CHECK(pvkGetSwapchainImagesKHR(s_vk.device, sc, &n, s_vk.sc_images), "vkGetSwapchainImagesKHR");

    for (u32 i = 0; i < 8; i++)
        if (s_vk.sc_done[i]) {
            pvkDestroySemaphore(s_vk.device, s_vk.sc_done[i], NULL);
            s_vk.sc_done[i] = VK_NULL_HANDLE;
        }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 i = 0; i < n; i++)
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sc_done[i]), "vkCreateSemaphore");

    s_vk.sc_extent = ext;
    s_vk.sc_count = n;
    vk_ovl_sc_created(fmt.format, (sci.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0);
    VK_LOG("window swapchain %ux%u, %u images, format %d, present mode %d\n", ext.width, ext.height, n,
           (int)fmt.format, (int)mode);
    return 0;
}

static void vk_swapchain_lost(void)
{
    vk_device_idle();
#if defined(__ANDROID__)
    /* The surface goes away whenever the app leaves the screen; the window stays, and the swapchain comes
     * back with the next one (vk_android_resume). Presents skip meanwhile (no swapchain). */
    if (vk_create_swapchain()) VK_LOG("swapchain lost; presents skipped until the app is back on screen\n");
#else
    if (vk_create_swapchain()) vk_window_drop("the swapchain could not be recreated");
#endif
}

#if defined(__ANDROID__)
/* Android: the app's surface is destroyed when it leaves the screen (home, recents, the screen locking)
 * and a new one made when it comes back. SDL sends SDL_APP_WILLENTERBACKGROUND from its event pump (here,
 * the vblank thread's rsx_vulkan_backend_pump_messages) before that pump blocks until the app is resumed,
 * and SDLActivity's surfaceDestroyed waits for that point, so an event watch -- called as the event is
 * sent -- releases the swapchain and the VkSurface while the old window is still valid. On
 * SDL_APP_DIDENTERFOREGROUND (sent once the new surface is there) both are made again. present_mu keeps
 * a present off them meanwhile (the direct present takes it too on Android, vk_eng_present). */
static int vk_android_suspended;

static void vk_android_suspend(void)
{
    pthread_mutex_lock(&s_vk.present_mu);
    if (s_vk.device && (s_vk.swapchain || s_vk.surface)) {
        vk_device_idle();
        vk_ovl_sc_release(0);   /* the overlay's views of the swapchain images */
        if (s_vk.swapchain) pvkDestroySwapchainKHR(s_vk.device, s_vk.swapchain, NULL);
        s_vk.swapchain = VK_NULL_HANDLE;
        s_vk.sc_count = 0;
        if (s_vk.surface) pvkDestroySurfaceKHR(s_vk.instance, s_vk.surface, NULL);
        s_vk.surface = VK_NULL_HANDLE;
        VK_LOG("app in the background: swapchain and surface released\n");
    }
    vk_android_suspended = 1;
    pthread_mutex_unlock(&s_vk.present_mu);
    vk_pc_save("background");   /* Android may end the process while it is away */
}

static void vk_android_resume(void)
{
    pthread_mutex_lock(&s_vk.present_mu);
    if (vk_android_suspended && s_vk.device && s_vk.window && !s_vk.surface) {
        VkBool32 ok = VK_FALSE;
        if (!SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface)) {
            VK_LOG("app back on screen, but no surface: %s\n", SDL_GetError());
            s_vk.surface = VK_NULL_HANDLE;
        } else if (pvkGetPhysicalDeviceSurfaceSupportKHR(s_vk.phys, s_vk.queue_family, s_vk.surface, &ok) != VK_SUCCESS || !ok) {
            VK_LOG("app back on screen, but the queue cannot present to the new surface\n");
        } else {
            vk_device_idle();
            if (vk_create_swapchain()) VK_LOG("app back on screen, but no swapchain\n");
            else VK_LOG("app back on screen: surface and swapchain made again\n");
            vk_android_frame_rate();
        }
    }
    vk_android_suspended = 0;
    pthread_mutex_unlock(&s_vk.present_mu);
}

/* DES_ANDROID_FRAME_RATE=<fps> (android_main.cpp sets it for 60 and a custom DES_FPS): tells Android the
 * window's frame rate (ANativeWindow_setFrameRate, API 30; looked up at run time, the APK's minimum is 29)
 * so the panel runs at a multiple of it -- 120 Hz for 40 fps, where Android otherwise kept the game at
 * 60 Hz and 40 fps would alternate 1 and 2 refreshes a frame. Again for every new surface. */
static void vk_android_frame_rate(void)
{
    const char* e = getenv("DES_ANDROID_FRAME_RATE");
    const float hz = e ? (float)atof(e) : 0.0f;
    if (!(hz > 0.0f) || !s_vk.window) return;
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(s_vk.window, &wm) || !wm.info.android.window) {
        VK_LOG("frame rate hint: no native window (%s)\n", SDL_GetError());
        return;
    }
    typedef int32_t (*set_rate_fn)(void* window, float rate, int8_t compatibility);
    static set_rate_fn set_rate;
    if (!set_rate) set_rate = (set_rate_fn)dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
    if (!set_rate) {
        void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_NOLOAD);
        if (lib) set_rate = (set_rate_fn)dlsym(lib, "ANativeWindow_setFrameRate");
    }
    if (!set_rate) { VK_LOG("frame rate hint: no ANativeWindow_setFrameRate\n"); return; }
    const int32_t r = set_rate(wm.info.android.window, hz, 1 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE */);
    VK_LOG("frame rate hint to Android: %.0f fps (%s)\n", hz, r == 0 ? "ok" : "refused");
}

static int SDLCALL vk_android_event_watch(void* ud, SDL_Event* e)
{
    (void)ud;
    if (e->type == SDL_APP_WILLENTERBACKGROUND) vk_android_suspend();
    else if (e->type == SDL_APP_DIDENTERFOREGROUND) vk_android_resume();
    return 0;
}
#endif

/* Letterbox (PS3RECOMP_VK_LETTERBOX=1; the default on Android, where a phone's 19.5:9-20:9 panel would
 * otherwise stretch the 16:9 picture by a quarter): the game's gw x gh picture is drawn as large as fits
 * in the swapchain image with its own shape kept, centred, the rest cleared to black. Off, the picture
 * covers the whole image as before (see "Placement" above). The image overlay (the boss rush timer) is
 * still placed over the whole image either way. */
static int vk_letterbox_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("PS3RECOMP_VK_LETTERBOX");
#if defined(__ANDROID__)
        on = !(e && e[0] == '0');
#else
        on = e && e[0] == '1';
#endif
    }
    return on;
}

/* The blit's destination for a gw x gh picture; returns 1 when it leaves bars to clear. */
static int vk_present_rect(u32 gw, u32 gh, VkOffset3D dst[2])
{
    const int32_t W = (int32_t)s_vk.sc_extent.width, H = (int32_t)s_vk.sc_extent.height;
    dst[0] = (VkOffset3D){ 0, 0, 0 };
    dst[1] = (VkOffset3D){ W, H, 1 };
    if (!vk_letterbox_on() || !gw || !gh || W <= 0 || H <= 0) return 0;
    const int64_t lhs = (int64_t)W * gh, rhs = (int64_t)H * gw;   /* W/H against gw/gh */
    if (lhs > rhs) {            /* wider than the picture: bars left and right */
        const int32_t w = (int32_t)(rhs / gh), x = (W - w) / 2;
        dst[0].x = x; dst[1].x = x + w;
    } else if (lhs < rhs) {     /* taller: bars above and below */
        const int32_t h = (int32_t)(lhs / gw), y = (H - h) / 2;
        dst[0].y = y; dst[1].y = y + h;
    } else return 0;
    return 1;
}

/* Clears swapchain image idx (in TRANSFER_DST) to black, for the letterbox bars. */
static void vk_present_clear(VkCommandBuffer cb, u32 idx)
{
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(cb, s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
    VkImageMemoryBarrier w = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = r,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &w);
}

/* Blit the offscreen target into the next swapchain image and present it. */
static void vk_present_window(void)
{
    if (!s_vk.windowed || !s_vk.swapchain) return;

    u32 idx = 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                        s_vk.sem_acquire, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }

    /* The present's own command buffer: free, since every caller has waited
     * for its copy (present_fence) first. */
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) { VK_LOG("vkResetCommandBuffer (window) failed\n"); return; }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) { VK_LOG("vkBeginCommandBuffer (window) failed\n"); return; }
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    };
    if (vk_present_rect(s_vk.width, s_vk.height, blit.dstOffsets)) vk_present_clear(cb, idx);
    pvkCmdBlitImage(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &blit, VK_FILTER_LINEAR);
    /* ps3_overlay_image / ps3_overlay_set over the frame; when drawn, its pass leaves the image
     * in PRESENT_SRC. This buffer is waited on below: no staging stays in flight. */
    if (!vk_ovl_record(cb, idx, s_vk.width, s_vk.height, 0)) {
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
    }
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer failed\n"); return; }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sem_acquire,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1, .pCommandBuffers = &cb,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s_vk.sc_done[idx],
    };
    pvkResetFences(s_vk.device, 1, &s_vk.window_fence);
    if (vk_queue_submit(&si, s_vk.window_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (window) failed\n"); return;
    }
    { const u64 t = vk_sync_stats_on() ? vk_now_ns() : 0;
      pvkWaitForFences(s_vk.device, 1, &s_vk.window_fence, VK_TRUE, UINT64_MAX);
      if (t) vk_pst_note(1, vk_now_ns() - t); }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !VK_SUBOPTIMAL_IS_EXPECTED)) vk_swapchain_lost();
    else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
}

static void vk_dump_ppm(const unsigned char* rgba)
{
    FILE* f = fopen(s_vk.dump_path, "wb");
    if (!f) { VK_LOG("cannot open %s for the frame dump\n", s_vk.dump_path); return; }
    fprintf(f, "P6\n%u %u\n255\n", s_vk.width, s_vk.height);
    for (size_t i = 0; i < (size_t)s_vk.width * s_vk.height; i++)
        fwrite(rgba + i * 4, 1, 3, f);
    fclose(f);
}

/* ---------------------------------------------------------------------------
 * Present
 *
 * In two halves. The first records, on the present's own command buffer,
 * whatever puts the frame into the offscreen target (the engine's blit of
 * the flipped surface) and the copy of that target into `readback`, and
 * submits it without waiting. The second waits for it, reads the centre
 * pixel and the frame dump back, and blits the target into the window.
 *
 * The first half reads the frame, so it must not run while the walker is
 * recording; the second touches only the target, `readback` and the
 * present's own objects, none of which the engine path draws into, so a host
 * can run it on a thread of its own beside the walker
 * (rsx_vulkan_backend_present_begin / _finish). On the fixed-function path
 * the walker draws into the target itself, so there the second half always
 * follows the first at once.
 * -------------------------------------------------------------------------*/

/* Wait until the GPU is done with a present's copy. Safe from any thread:
 * present_fence is reset only when a present starts, which never runs
 * alongside the walker. */
static void vk_present_wait_gpu(void)
{
    if (__atomic_load_n(&s_vk.present_inflight, __ATOMIC_ACQUIRE) && s_vk.present_fence)
        pvkWaitForFences(s_vk.device, 1, &s_vk.present_fence, VK_TRUE, UINT64_MAX);
}

static void vk_post_dump_write(const unsigned char* px);   /* TEST: VK_POST_DUMP, with the picture options */

/* present_mu held. */
/* VK_SYNC_STATS: the two waits of the read-back present (the frame copied out, then the blit to the
 * window), which vk_sync_note does not see: every 5 s their count, total and worst. */
static struct { u32 n; u64 copy_ns, blit_ns, copy_max, blit_max, t0; } s_pst;
static void vk_pst_note(int blit, u64 ns)
{
    if (blit) { s_pst.blit_ns += ns; if (ns > s_pst.blit_max) s_pst.blit_max = ns; }
    else { s_pst.n++; s_pst.copy_ns += ns; if (ns > s_pst.copy_max) s_pst.copy_max = ns; }
    const u64 now = vk_now_ns();
    if (!s_pst.t0) s_pst.t0 = now;
    if (now - s_pst.t0 >= 5000000000ull) {
        fprintf(stderr, "[vk-present] %u presents in %.1f s: copy-out wait %.1f ms (worst %.1f), window blit wait %.1f ms (worst %.1f)\n",
                s_pst.n, (now - s_pst.t0) / 1e9, s_pst.copy_ns / 1e6, s_pst.copy_max / 1e6,
                s_pst.blit_ns / 1e6, s_pst.blit_max / 1e6);
        memset(&s_pst, 0, sizeof s_pst); s_pst.t0 = now;
    }
}

static void vk_present_complete_locked(void)
{
    if (!s_vk.present_inflight) return;
    { const u64 t = vk_sync_stats_on() ? vk_now_ns() : 0;
      pvkWaitForFences(s_vk.device, 1, &s_vk.present_fence, VK_TRUE, UINT64_MAX);
      if (t) vk_pst_note(0, vk_now_ns() - t); }
    __atomic_store_n(&s_vk.present_inflight, 0, __ATOMIC_RELEASE);

    vk_invalidate(&s_vk.readback);
    const unsigned char* px = (const unsigned char*)s_vk.readback.ptr;
    size_t c = ((size_t)(s_vk.height / 2) * s_vk.width + s_vk.width / 2) * 4;
    s_vk.last_center = ((u32)px[c] << 16) | ((u32)px[c + 1] << 8) | (u32)px[c + 2];
    s_vk.presented++;
    if (s_vk.dump_path && (s_vk.presented % s_vk.dump_every) == 0) vk_dump_ppm(px);
    vk_post_dump_write(px);
    vk_present_window();
}

/* present_mu held: a previous present finished, the present's command
 * buffer begun and ordered after everything submitted so far. */
static VkCommandBuffer vk_present_record_begin(void)
{
    vk_present_complete_locked();
    VkCommandBuffer cb = s_vk.present_cmd;
    if (pvkResetCommandBuffer(cb, 0) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (pvkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_cmd_after_everything(cb);
    return cb;
}

/* present_mu held: copy the target out, submit, and finish at once unless a
 * host asked for the halves separately on the engine path. */
static void vk_present_record_end(VkCommandBuffer cb)
{
    vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { s_vk.width, s_vk.height, 1 },
    };
    pvkCmdCopyImageToBuffer(cb, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.readback.buf, 1, &region);
    VkBufferMemoryBarrier host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = s_vk.readback.buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &host, 0, NULL);
    if (pvkEndCommandBuffer(cb) != VK_SUCCESS) { VK_LOG("vkEndCommandBuffer (present) failed\n"); return; }
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1, .pCommandBuffers = &cb };
    pvkResetFences(s_vk.device, 1, &s_vk.present_fence);
    if (vk_queue_submit(&si, s_vk.present_fence) != VK_SUCCESS) {
        VK_LOG("vkQueueSubmit (present) failed\n"); return;
    }
    __atomic_store_n(&s_vk.present_inflight, 1, __ATOMIC_RELEASE);
    s_vk.present_order = 1;
    if (!(s_vk.present_split && s_vk.eng_active)) vk_present_complete_locked();
}

static void vk_cb_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) vk_present_record_end(cb);
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* ---------------------------------------------------------------------------
 * Register-file draw engine backend (rsx_draw_engine.h)
 *
 * The path the Metal backend takes: the shared engine walks the register
 * file, owns surfaces, texture caching, vertex compaction and pipeline keys,
 * and drives this backend through rsx_draw_backend. Selected with
 * PS3RECOMP_RSX_ENGINE=dispatch; only one of the two paths is registered at a
 * time, since the FIFO walker feeds both and would record every draw twice.
 *
 * Every operation is still one synchronous submission, so submit_and_wait has
 * nothing left to do by the time the engine calls it -- which is exactly the
 * contract it asks for (staging is free to reuse on return).
 *
 * Stage E1: colour and depth targets, clears, present and readback.
 * Pipelines, draws and textures are the next stages; until then
 * pipeline_create reports 0, which the engine caches as "cannot build".
 * -------------------------------------------------------------------------*/
#define VK_ENG_MAX_OBJ 2048          /* the engine's texture cache is 1024 */

enum { VK_ENG_FREE = 0, VK_ENG_COLOR, VK_ENG_DEPTH, VK_ENG_TEXTURE, VK_ENG_VIEW };

typedef struct vk_eng_obj {
    u8       kind;
    VkFormat fmt;
    u32      bpp;                    /* bytes per texel, 0 for depth     */
    u32      w, h;
    vk_image im;                     /* a VIEW owns only im.view            */
    u32      block;                  /* bytes per 4x4 block, 0 = not BC     */
    u32      surface, remap, rsx_fmt;/* VIEW: what it is a view of          */
    u8       cube;                   /* TEXTURE: six layers, a CUBE view    */
    u8       snapshot;               /* COLOR: a feedback copy, never a target */
    u32      mips;                   /* TEXTURE: levels the image was created with */
    u8       conv;                   /* COLOR: a depth_as_color result, never a target */
    VkFramebuffer fb;                /* COLOR conv: the conversion pass renders into it */
    VkImageView   dview;             /* DEPTH: the depth aspect alone, for sampling */
} vk_eng_obj;

static vk_eng_obj s_eobj[VK_ENG_MAX_OBJ];

/* Defined with the E2 pipeline state further down. */
static void vk_eng_drop_framebuffers(void);
static void vk_eng2_shutdown(void* user);

static struct {
    u32 rt[RSX_BE_MAX_COLOR_TARGETS], nrt, depth;
} s_eng_bound;

static VkFormat vk_eng_format(rsx_be_format f, u32* bpp)
{
    switch (f) {
    case RSX_BE_FMT_R8:            *bpp = 1;  return VK_FORMAT_R8_UNORM;
    case RSX_BE_FMT_R8G8:          *bpp = 2;  return VK_FORMAT_R8G8_UNORM;
    case RSX_BE_FMT_R8G8B8A8:      *bpp = 4;  return VK_FORMAT_R8G8B8A8_UNORM;
    case RSX_BE_FMT_R16:           *bpp = 2;  return VK_FORMAT_R16_UNORM;
    case RSX_BE_FMT_R16G16:        *bpp = 4;  return VK_FORMAT_R16G16_UNORM;
    case RSX_BE_FMT_R16G16F:       *bpp = 4;  return VK_FORMAT_R16G16_SFLOAT;
    case RSX_BE_FMT_R16G16B16A16F: *bpp = 8;  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case RSX_BE_FMT_R32F:          *bpp = 4;  return VK_FORMAT_R32_SFLOAT;
    case RSX_BE_FMT_R32G32B32A32F: *bpp = 16; return VK_FORMAT_R32G32B32A32_SFLOAT;
    case RSX_BE_FMT_BC1:           *bpp = 8;  return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  /* per block */
    case RSX_BE_FMT_BC2:           *bpp = 16; return VK_FORMAT_BC2_UNORM_BLOCK;
    case RSX_BE_FMT_BC3:           *bpp = 16; return VK_FORMAT_BC3_UNORM_BLOCK;
    default:                       *bpp = 0;  return VK_FORMAT_UNDEFINED;
    }
}

/* Colour formats the E2 passes render into: RGBA8 for ordinary and display
 * targets, RGBA16F for SET_SURFACE_FORMAT 0xB HDR targets. Both are required
 * colour attachment formats with blending in Vulkan 1.0. */
/* Demon's Souls also renders into R32F (its 64x64 / 16x16 luminance chain for the auto exposure) and
 * the other formats the engine can ask for, as the Metal backend does; all are colour attachment formats
 * on RADV (R32F / RGBA32F blending is not guaranteed by Vulkan 1.0, but the guest blends neither). */
#define VK_ENG_RT_FORMATS 7
static int vk_eng_rt_index(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM:      return 0;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 1;
    case VK_FORMAT_R32_SFLOAT:          return 2;
    case VK_FORMAT_R16G16_SFLOAT:       return 3;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 4;
    case VK_FORMAT_R8_UNORM:            return 5;
    case VK_FORMAT_R8G8_UNORM:          return 6;
    default:                            return -1;
    }
}

/* The largest image side the engine creates: the device's own limit once a
 * device is picked, the 4096 Vulkan guarantees before. */
static u32 vk_max_dim(void) { return s_vk.max_dim ? s_vk.max_dim : 4096u; }

static u32 vk_eng_alloc(void)
{
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_FREE) return i;
    VK_LOG("engine: object table full (%d)\n", VK_ENG_MAX_OBJ);
    return 0;
}

static vk_eng_obj* vk_eng_get(u32 handle, int kind)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return NULL;
    vk_eng_obj* o = &s_eobj[handle];
    return (o->kind == kind) ? o : NULL;
}

/* Host staging kept across readbacks and uploads. One buffer allocated,
 * mapped and freed per call is three driver round trips, and on Windows
 * those took from tens of milliseconds to seconds each under load. Each
 * grows to the largest request and is reused after its submission
 * completes; every user waits for that before returning. */
static vk_buffer s_rb_stage, s_up_stage;
static vk_buffer* vk_stage_get(vk_buffer* b, VkDeviceSize size, VkBufferUsageFlags usage)
{
    if (b->buf && b->size >= size) return b;
    if (b->buf) vk_destroy_buffer(b);
    VkDeviceSize cap = (VkDeviceSize)1 << 20;
    while (cap < size) cap *= 2u;
    if (vk_create_host_buffer(b, cap, usage)) { vk_destroy_buffer(b); return NULL; }
    return b;
}

/* GPU-only work (a clear, a layout change, an image copy): with batching on it
 * joins the open batch behind a full barrier and goes out with it, without a
 * wait of its own; otherwise it is a one-shot command buffer, submitted and
 * waited on. Returns 1 batched, 0 one-shot, -1 on failure; vk_rec_end takes
 * that value. */
static int vk_rec_begin(void)
{
    if (vk_eb_active()) {
        if (!s_eb_pending && vk_begin()) return -1;
        vk_cmd_after_everything(s_vk.cmd);
        return 1;
    }
    return vk_begin() ? -1 : 0;
}
static int vk_rec_end(int batched)
{
    if (batched) { vk_eb_recorded(); return 0; }
    return vk_submit_and_wait();
}

/* Copy `rows` rows of `w` texels from host memory into a w x h rectangle at
 * (x, y) of one level / layer of an image that is in GENERAL. */
static int vk_eng_upload_region(VkImage img, u32 layer, u32 mip, u32 x, u32 y,
                                u32 w, u32 h, size_t tight, u32 rows,
                                const void* src, u32 row_bytes)
{
    if (tight > row_bytes) tight = row_bytes;
    {   /* VK_DRAW_BATCH: staged in a ring and recorded into the open batch. */
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        const int b = vk_eb_upload(img, &region, src, tight, rows, row_bytes);
        if (b != -2) return b;
    }
    /* Unbatched: #552's reused upload staging rather than a buffer created and
     * destroyed per region. */
    vk_buffer* const st = vk_stage_get(&s_up_stage, (VkDeviceSize)tight * rows, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    if (!st || !st->coherent) return -1;
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)st->ptr + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    int rc = vk_begin();
    if (!rc) {
        vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 },
            .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyBufferToImage(s_vk.cmd, st->buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        rc = vk_submit_and_wait();
    }
    return rc;
}

/* The same into the whole of a level, from its origin. */
static int vk_eng_upload_rows(VkImage img, u32 layer, u32 mip, u32 w, u32 h,
                              size_t tight, u32 rows, const void* src, u32 row_bytes)
{
    return vk_eng_upload_region(img, layer, mip, 0, 0, w, h, tight, rows, src, row_bytes);
}

static int vk_eng_upload(VkImage img, u32 layer, u32 mip, u32 w, u32 h, u32 bpp,
                         const void* src, u32 row_bytes)
{
    return vk_eng_upload_rows(img, layer, mip, w, h, (size_t)w * bpp, h, src, row_bytes);
}

/* NV4097 TEXTURE_CONTROL1 crossbar as a Vulkan component mapping: the shared
 * rsx_texture_component_remap() gives, in A,R,G,B order, which uploaded
 * channel (0..3 = R,G,B,A) or constant each output takes -- the table the
 * Metal backend's swizzle_sel reads. */
static VkComponentSwizzle vk_remap_sel(u8 sel)
{
    switch (sel) {
    case 0: return VK_COMPONENT_SWIZZLE_R;
    case 1: return VK_COMPONENT_SWIZZLE_G;
    case 2: return VK_COMPONENT_SWIZZLE_B;
    case 3: return VK_COMPONENT_SWIZZLE_A;
    case RSX_REMAP_ONE: return VK_COMPONENT_SWIZZLE_ONE;
    default: return VK_COMPONENT_SWIZZLE_ZERO;
    }
}
static VkComponentMapping vk_remap(u32 remap, u32 rsx_fmt)
{
    u8 sel[4];
    rsx_texture_component_remap(remap, rsx_fmt & 0x9Fu, sel);
    VkComponentMapping m = { vk_remap_sel(sel[1]), vk_remap_sel(sel[2]),
                             vk_remap_sel(sel[3]), vk_remap_sel(sel[0]) };
    return m;
}
static int vk_eng_make_view(VkImage img, VkFormat fmt, u32 levels, VkComponentMapping map,
                            int cube, VkImageView* out)
{
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt, .components = map,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels ? levels : 1, 0, cube ? 6u : 1u },
    };
    return pvkCreateImageView(s_vk.device, &vci, NULL, out) == VK_SUCCESS ? 0 : -1;
}

static void vk_sa_start(void);       /* RSX_VK_ASYNC_SHADERS, with the pipelines below */
static void vk_sa_shutdown(void);
static void vk_sa_frame(void);
static void vk_pw_start(void);       /* RSX_VK_PIPELINE_WARM, after the pipelines below */
static void vk_pw_shutdown(void);
static int  vk_pw_recording(void);

static int vk_eng_init(void* user, u32 width, u32 height)
{
    (void)user; (void)width; (void)height;
    memset(s_eobj, 0, sizeof s_eobj);
    memset(&s_eng_bound, 0, sizeof s_eng_bound);
    if (s_vk.device) vk_sa_start();       /* RSX_VK_ASYNC_SHADERS: workers + glslang pre-warm */
    if (s_vk.device) vk_pw_start();       /* RSX_VK_PIPELINE_WARM: the list; a rebuild if the stamp changed */
    return s_vk.device ? 0 : -1;
}

static void vk_eng_snapshot_recycle(vk_eng_obj* o);
static void vk_dc_recycle(vk_eng_obj* o);

static void vk_eng_release(void* user, u32 handle)
{
    (void)user;
    if (!handle || handle >= VK_ENG_MAX_OBJ || s_eobj[handle].kind == VK_ENG_FREE) return;
    if (s_eobj[handle].kind == VK_ENG_COLOR)
        for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
            if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == handle) {
                vk_destroy_image(&s_eobj[i].im);
                memset(&s_eobj[i], 0, sizeof s_eobj[i]);
            }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].surface) {
        const u32 snap = s_eobj[handle].surface;
        s_eobj[handle].surface = 0;
        if (vk_eng_get(snap, VK_ENG_TEXTURE)) vk_eng_release(user, snap);
    }
    if (s_eobj[handle].kind == VK_ENG_DEPTH && s_eobj[handle].dview)
        vk_defer_destroy(VK_GB_VIEW, VK_H(s_eobj[handle].dview));
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].conv) {
        /* Never in the framebuffer cache: its own goes, the image back to
         * the pool for the next conversion. */
        vk_dc_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR && s_eobj[handle].snapshot) {
        /* Never an attachment, so no framebuffer names it; the image goes
         * back to the pool for the next feedback draw. */
        vk_eng_snapshot_recycle(&s_eobj[handle]);
        memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
        return;
    }
    if (s_eobj[handle].kind == VK_ENG_COLOR || s_eobj[handle].kind == VK_ENG_DEPTH)
        vk_eng_drop_framebuffers();
    vk_destroy_image(&s_eobj[handle].im);      /* idle: submissions are waited on */
    memset(&s_eobj[handle], 0, sizeof s_eobj[handle]);
}

static void vk_eng_snapshot_pool_drain(void);
static void vk_eng_readback_tickets_drain(void);
static void vk_dc_shutdown(void);

static void vk_eng_shutdown(void* user)
{
    vk_pw_shutdown();                     /* the warm-up joined first: it waits on s_sa */
    vk_sa_shutdown();                     /* workers joined before any slot or the device goes */
    vk_eng2_shutdown(user);
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++) vk_eng_release(user, i);
    vk_dc_shutdown();
    vk_eng_snapshot_pool_drain();
    vk_eb_release();
    vk_eng_readback_tickets_drain();
    vk_destroy_buffer(&s_rb_stage);
    vk_destroy_buffer(&s_up_stage);
}

/* What the engine hands over is copied into the rings at record time, and
 * the vertex cache has its own serials, so nothing the engine reuses on return
 * depends on the GPU having finished: the batch is submitted, not waited on.
 * The readbacks that follow a GUEST_REFERENCE flush wait themselves; a
 * shutdown waits for everything. */
static void vk_eng_submit_and_wait(void* user, u32 reason)
{
    (void)user;
    if (reason == RSX_BE_FLUSH_SHUTDOWN) vk_wait_all();
    else if (s_eb_pending) vk_eng_flush();
}

static u32 vk_eng_color_target_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                      const void* seed, u32 seed_row_bytes)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    /* Only formats the E2 passes are built for (vk_eng_rt_index). */
    if (vk_eng_rt_index(vf) < 0 || !w || !h || w > vk_max_dim() || h > vk_max_dim()) {
        VK_LOG("engine: colour target format %d %ux%u not supported yet\n", (int)fmt, w, h);
        return 0;
    }
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, vf, w, h,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_COLOR; o->fmt = vf; o->bpp = bpp; o->w = w; o->h = h;
    /* UNDEFINED -> GENERAL, then the guest's own bytes when the engine could
     * resolve them, else transparent black so the contents are defined. */
    const int rec = vk_rec_begin();
    if (rec < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue zero = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } };
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    if (vk_rec_end(rec)) { vk_eng_release(user, hd); return 0; }
    if (seed && seed_row_bytes)
        vk_eng_upload(o->im.img, 0, 0, w, h, bpp, seed, seed_row_bytes);
    return hd;
}

/* depth_as_color samples depth targets: only when the depth format can be. */
static int vk_depth_sampled_ok(void)
{
    VkFormatProperties fp;
    pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_vk.depth_format, &fp);
    return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
}

static u32 vk_eng_depth_target_create(void* user, u32 w, u32 h)
{
    (void)user;
    if (!w || !h || w > vk_max_dim() || h > vk_max_dim()) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_create_image(&o->im, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        (vk_depth_sampled_ok() ? VK_IMAGE_USAGE_SAMPLED_BIT : 0),
                        s_vk.depth_aspect)) {
        vk_destroy_image(&o->im); return 0;
    }
    o->kind = VK_ENG_DEPTH; o->fmt = s_vk.depth_format; o->w = w; o->h = h;
    /* Far plane, for the reason the display depth starts there. */
    const int rec = vk_rec_begin();
    if (rec < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_rec_end(rec)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

static void vk_eng_bind_targets(void* user, const u32* surfaces, u32 count, u32 depth)
{
    (void)user;
    if (count > RSX_BE_MAX_COLOR_TARGETS) count = RSX_BE_MAX_COLOR_TARGETS;
    for (u32 i = 0; i < RSX_BE_MAX_COLOR_TARGETS; i++)
        s_eng_bound.rt[i] = (i < count && surfaces) ? surfaces[i] : 0;
    s_eng_bound.nrt = count;
    s_eng_bound.depth = depth;
}

static void vk_eng_clear_color(void* user, u32 surface, const float rgba[4])
{
    (void)user;
    /* The debug hook reports the last colour asked for, as Metal's does. */
    s_vk.clear_argb = ((u32)(rgba[3] * 255.0f + 0.5f) << 24) |
                      ((u32)(rgba[0] * 255.0f + 0.5f) << 16) |
                      ((u32)(rgba[1] * 255.0f + 0.5f) <<  8) |
                       (u32)(rgba[2] * 255.0f + 0.5f);
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    VkClearColorValue v;
    memcpy(v.float32, rgba, sizeof v.float32);
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearColorImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &v, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

static void vk_eng_clear_depth_stencil(void* user, u32 depth, u32 flags,
                                       float depth_value, u8 stencil)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(depth, VK_ENG_DEPTH);
    VkImageAspectFlags aspect = 0;
    if (flags & RSX_BE_CLEAR_DEPTH) aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (flags & RSX_BE_CLEAR_STENCIL) aspect |= s_vk.depth_aspect & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!o || !aspect) return;
    const int batched = vk_eb_active();
    if (batched ? (!s_eb_pending && vk_begin()) : vk_begin()) return;
    VkClearDepthStencilValue d = { depth_value, stencil };
    VkImageSubresourceRange r = { aspect, 0, 1, 0, 1 };
    vk_barrier_image(o->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
    pvkCmdClearDepthStencilImage(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, &d, 1, &r);
    if (batched) vk_eb_recorded();
    else vk_submit_and_wait();
}

/* The window-only present (VK_PRESENT_DIRECT, default on): with a window, no
 * frame dump (PS3RECOMP_VK_DUMP), no hold and no split present, nothing reads
 * the frame back on the CPU, so the surface is blitted straight into the
 * acquired swapchain image at the end of the open batch, and that batch is
 * submitted -- waiting on the acquire, signalling the present -- without a
 * wait. The copy into the offscreen target and `readback`, the wait for it and
 * the second submission for the window are all gone; last_center is not
 * updated on this path (only the headless tests read it).
 * VK_PRESENT_DIRECT=0 keeps the old present. */
static int vk_present_direct_on(void)
{
    static int env = -1;
    if (env < 0) { const char* e = getenv("VK_PRESENT_DIRECT"); env = !(e && e[0] == '0'); }
    return env && s_vk.windowed && s_vk.swapchain && !s_vk.dump_path &&
           s_vk.hold_seconds <= 0.0 && !s_vk.present_split;
}

/* ---------------------------------------------------------------------------
 * Picture options in the present (rsx_post_fx.h: PS3_AA=fxaa, PS3_SHARPEN, PS3_VIBRANCE, PS3_CONTRAST,
 * PS3_LUT / PS3_LUT_PRESET / PS3_LUT_STRENGTH, PS3_VIGNETTE, PS3_GRAIN, PS3_DISPLAY_GAMMA), the Vulkan port of
 * the Metal backend's eng_blit_to_display (and of the D3D12 one, ld_post_apply). The flipped surface goes
 * through FXAA into image A and/or the filter pass into image B, both RGBA8 of the surface's size, and the
 * present's blit then reads A or B instead of the surface. The overlays come after, unfiltered. Nothing on
 * (and a gamma of 1): no pass, the present is what it was. A setup failure logs one line and turns the
 * options off for the run. The title's own video-out gamma only with LD_TITLE_GAMMA=1, as on D3D12.
 * -------------------------------------------------------------------------*/
#include "rsx_post_fx.h"
#include "../../third_party/smaa/smaa_hlsl.h"   /* PS3_AA=smaa (MIT, third_party/smaa/LICENSE.txt) */
#include "../../third_party/smaa/AreaTex.h"
#include "../../third_party/smaa/SearchTex.h"
static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out);
#define VK_POST_SETS 16
static struct {
    int state;                         /* 0 not read, 1 read, -1 off for good */
    rsx_post_opts o;
    VkShaderModule vs, fs_post, fs_fxaa;
    VkSampler smp[2];                  /* point, linear */
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set[VK_POST_SETS];
    u64 set_serial[VK_POST_SETS];      /* the submission that last read it (0: waited on at once) */
    u32 set_next;
    VkPipelineLayout pl;
    VkRenderPass rp;
    VkPipeline pipe_post, pipe_fxaa;
    vk_image tex[2];
    VkFramebuffer fb[2];
    u32 w, h;
    vk_image lut;
    vk_buffer lut_stage;
    uint8_t* lut_px;
    int lut_n, lut_up;
    unsigned frame;
} s_post;

static void vk_post_off(const char* why)
{
    VK_LOG("picture options off: %s\n", why);
    s_post.state = -1;
}

static float vk_post_gamma(void)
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

static int vk_post_shader(const char* main_src, int stage, VkShaderModule* out)
{
    const size_t n = strlen(k_rsx_post_hlsl) + strlen(main_src) + 64;
    char* s = (char*)malloc(n);
    if (!s) return -1;
    snprintf(s, n, "#define RSX_POST_VK 1\n%s%s", k_rsx_post_hlsl, main_src);
    const int r = vk_eng_translate(s, stage, out);
    free(s);
    return r;
}

static VkPipeline vk_post_pipeline(VkShaderModule fs)
{
    const VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_post.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = 1, .pAttachments = &cba };
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gpi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dy, .layout = s_post.pl, .renderPass = s_post.rp,
    };
    VkPipeline p = VK_NULL_HANDLE;
    if (pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gpi, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}

/* Shaders, samplers, layouts, the render pass and the two pipelines, once. */
static int vk_post_objects(void)
{
    if (s_post.pipe_post) return 0;
    if (!rsx_hlsl_to_spirv_available()) return -1;
    if (vk_post_shader(k_rsx_post_main_vs, RSX_SHADER_STAGE_VERTEX, &s_post.vs) ||
        vk_post_shader(k_rsx_post_main_post, RSX_SHADER_STAGE_FRAGMENT, &s_post.fs_post) ||
        vk_post_shader(k_rsx_post_main_fxaa, RSX_SHADER_STAGE_FRAGMENT, &s_post.fs_fxaa)) return -1;
    for (int i = 0; i < 2; i++) {
        VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = i ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, .minFilter = i ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
            .maxLod = 0.0f,
        };
        if (pvkCreateSampler(s_vk.device, &sci, NULL, &s_post.smp[i]) != VK_SUCCESS) return -1;
    }
    /* rsx_shader_spirv.h's contract: t0/t1 -> TEXTURE_BINDING + 0/1, s0/s1 -> SAMPLER_BINDING + 0/1. */
    const VkDescriptorSetLayoutBinding bind[4] = {
        { RSX_SPIRV_TEXTURE_BINDING + 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_TEXTURE_BINDING + 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { RSX_SPIRV_SAMPLER_BINDING + 0, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &s_post.smp[0] },
        { RSX_SPIRV_SAMPLER_BINDING + 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, &s_post.smp[1] },
    };
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 4, .pBindings = bind };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dli, NULL, &s_post.dsl) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2 * VK_POST_SETS },
                                         { VK_DESCRIPTOR_TYPE_SAMPLER, 2 * VK_POST_SETS } };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_POST_SETS, .poolSizeCount = 2, .pPoolSizes = ps };
    if (pvkCreateDescriptorPool(s_vk.device, &dpi, NULL, &s_post.pool) != VK_SUCCESS) return -1;
    VkDescriptorSetLayout layouts[VK_POST_SETS];
    for (int i = 0; i < VK_POST_SETS; i++) layouts[i] = s_post.dsl;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_post.pool, .descriptorSetCount = VK_POST_SETS,
                                        .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, s_post.set) != VK_SUCCESS) return -1;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(rsx_post_consts) };
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_post.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (pvkCreatePipelineLayout(s_vk.device, &pli, NULL, &s_post.pl) != VK_SUCCESS) return -1;
    /* GENERAL throughout, like the engine's images; the barriers around each pass order it. */
    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &ref };
    VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1, .pAttachments = &att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rpi, NULL, &s_post.rp) != VK_SUCCESS) return -1;
    s_post.pipe_fxaa = vk_post_pipeline(s_post.fs_fxaa);
    s_post.pipe_post = vk_post_pipeline(s_post.fs_post);
    return s_post.pipe_fxaa && s_post.pipe_post ? 0 : -1;
}

/* Images A and B (and their framebuffers) at w x h; a new size waits for the GPU first. */
static int vk_post_targets(VkCommandBuffer cb, u32 w, u32 h)
{
    if (s_post.tex[0].img && s_post.w == w && s_post.h == h) return 0;
    if (s_post.tex[0].img) {   /* destroyed once the submissions in flight are done (vk_defer_destroy) */
        for (int i = 0; i < 2; i++) {
            if (s_post.fb[i]) vk_defer_destroy(VK_GB_FRAMEBUFFER, VK_H(s_post.fb[i]));
            s_post.fb[i] = VK_NULL_HANDLE;
            vk_destroy_image(&s_post.tex[i]);
            memset(&s_post.tex[i], 0, sizeof s_post.tex[i]);
        }
    }
    for (int i = 0; i < 2; i++) {
        if (vk_create_image(&s_post.tex[i], VK_FORMAT_R8G8B8A8_UNORM, w, h,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
        vk_barrier_image_on(cb, s_post.tex[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = s_post.rp, .attachmentCount = 1,
                                        .pAttachments = &s_post.tex[i].view, .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_post.fb[i]) != VK_SUCCESS) {
            s_post.fb[i] = VK_NULL_HANDLE;
            return -1;
        }
    }
    s_post.w = w; s_post.h = h;
    return 0;
}

/* The LUT image, its pixels recorded into cb (the staging buffer stays: it is small and read once). */
static int vk_post_lut(VkCommandBuffer cb)
{
    const u32 n = (u32)s_post.lut_n, w = n * n;
    const VkDeviceSize bytes = (VkDeviceSize)w * n * 4u;
    if (vk_create_host_buffer(&s_post.lut_stage, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !s_post.lut_stage.coherent)
        return -1;
    memcpy(s_post.lut_stage.ptr, s_post.lut_px, (size_t)bytes);
    if (vk_create_image(&s_post.lut, VK_FORMAT_R8G8B8A8_UNORM, w, n,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
        return -1;
    vk_barrier_image_on(cb, s_post.lut.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, n, 1 } };
    pvkCmdCopyBufferToImage(cb, s_post.lut_stage.buf, s_post.lut.img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    vk_barrier_image_on(cb, s_post.lut.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    return 0;
}

/* The next descriptor set. At most two per present and VK_SLOTS_MAX (4) submissions in flight, so the one 16 sets
 * back was read by a submission that has completed; checked, and counted if ever not. */
static VkDescriptorSet vk_post_set(VkImageView src, int direct)
{
    const u32 k = s_post.set_next++ % VK_POST_SETS;
    const u64 serial = s_post.set_serial[k];
    if (serial && serial > s_serial_done) vk_slots_poll();
    if (serial && serial > __atomic_load_n(&s_serial_done, __ATOMIC_RELAXED)) {
        static u32 n;
        if (n++ < 4) VK_LOG("picture options: descriptor set %u reused while in flight\n", k);
    }
    s_post.set_serial[k] = direct ? s_serial_next : 0;
    VkDescriptorImageInfo ii[2] = {
        { VK_NULL_HANDLE, src, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, s_post.lut.view ? s_post.lut.view : src, VK_IMAGE_LAYOUT_GENERAL },
    };
    VkWriteDescriptorSet wr[2];
    for (int i = 0; i < 2; i++)
        wr[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_post.set[k],
                                        .dstBinding = RSX_SPIRV_TEXTURE_BINDING + (u32)i, .descriptorCount = 1,
                                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[i] };
    pvkUpdateDescriptorSets(s_vk.device, 2, wr, 0, NULL);
    return s_post.set[k];
}

static void vk_post_pass(VkCommandBuffer cb, VkPipeline pipe, VkImageView src, int k, const rsx_post_consts* c,
                         int direct)
{
    const VkDescriptorSet set = vk_post_set(src, direct);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_post.rp, .framebuffer = s_post.fb[k],
                                  .renderArea = { { 0, 0 }, { s_post.w, s_post.h } } };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_post.pl, 0, 1, &set, 0, NULL);
    pvkCmdPushConstants(cb, s_post.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof *c, c);
    const VkViewport vp = { 0.0f, 0.0f, (float)s_post.w, (float)s_post.h, 0.0f, 1.0f };
    const VkRect2D sc = { { 0, 0 }, { s_post.w, s_post.h } };
    pvkCmdSetViewport(cb, 0, 1, &vp);
    pvkCmdSetScissor(cb, 0, 1, &sc);
    pvkCmdDraw(cb, 3, 1, 0, 0);
    pvkCmdEndRenderPass(cb);
    vk_barrier_image_on(cb, s_post.tex[k].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
}

/* PS3_AA=smaa: SMAA 1x (third_party/smaa/smaa_hlsl.h, the passes the D3D12 and Metal presents run): luma edges into
 * an RG8 image, blending weights into an RGBA8 one, the neighbourhood blend into image A. Anything that cannot be
 * set up logs one line and falls back to FXAA. */
#define VK_SMAA_SETS 24
static struct {
    int bad;
    VkShaderModule mod[6];
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set[VK_SMAA_SETS];
    u32 set_next;
    VkPipelineLayout pl;
    VkRenderPass rp[2];          /* RG8 / RGBA8, cleared */
    VkPipeline pipe[3];          /* edges (rp[0]), weights (rp[1]), blend (s_post.rp) */
    vk_image tex[2];             /* edges, weights */
    VkFramebuffer fb[2];
    u32 w, h;
    vk_image lookup[2];          /* AreaTex RG8, SearchTex R8 */
    vk_buffer stage[2];
} s_smaa;

static VkRenderPass vk_smaa_rp(VkFormat fmt)
{
    VkAttachmentDescription att = {
        .format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = 1, .pColorAttachments = &ref };
    VkRenderPassCreateInfo rpi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (pvkCreateRenderPass(s_vk.device, &rpi, NULL, &rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    return rp;
}

static VkPipeline vk_smaa_pipeline(VkShaderModule vs, VkShaderModule fs, VkRenderPass rp)
{
    const VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               .attachmentCount = 1, .pAttachments = &cba };
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gpi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &dy, .layout = s_smaa.pl, .renderPass = rp,
    };
    VkPipeline p = VK_NULL_HANDLE;
    if (pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gpi, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}

/* A lookup texture, its pixels recorded into cb (the staging buffer stays). */
static int vk_smaa_lookup(VkCommandBuffer cb, int k, VkFormat fmt, u32 w, u32 h, u32 bpp, const void* px, u32 pitch)
{
    if (vk_create_host_buffer(&s_smaa.stage[k], (VkDeviceSize)w * h * bpp, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) ||
        !s_smaa.stage[k].coherent)
        return -1;
    for (u32 y = 0; y < h; y++)
        memcpy((uint8_t*)s_smaa.stage[k].ptr + (size_t)y * w * bpp, (const uint8_t*)px + (size_t)y * pitch, (size_t)w * bpp);
    if (vk_create_image(&s_smaa.lookup[k], fmt, w, h, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT))
        return -1;
    vk_barrier_image_on(cb, s_smaa.lookup[k].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { w, h, 1 } };
    pvkCmdCopyBufferToImage(cb, s_smaa.stage[k].buf, s_smaa.lookup[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    vk_barrier_image_on(cb, s_smaa.lookup[k].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    return 0;
}

static int vk_smaa_objects(VkCommandBuffer cb)
{
    if (s_smaa.pipe[2]) return 0;
    for (int i = 0; i < 6; i++) {
        const size_t n = sizeof kSmaaHLSL + strlen(k_rsx_smaa_main[i]) + 32;
        char* s = (char*)malloc(n);
        if (!s) return -1;
        snprintf(s, n, "#define RSX_POST_VK 1\n%s%s", kSmaaHLSL, k_rsx_smaa_main[i]);
        const int r = vk_eng_translate(s, (i & 1) ? RSX_SHADER_STAGE_FRAGMENT : RSX_SHADER_STAGE_VERTEX, &s_smaa.mod[i]);
        free(s);
        if (r) return -1;
    }
    VkDescriptorSetLayoutBinding bind[7];
    for (u32 i = 0; i < 5; i++)
        bind[i] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                  VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    bind[5] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING + 0, VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                              VK_SHADER_STAGE_FRAGMENT_BIT, &s_post.smp[0] };
    bind[6] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING + 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1,
                                              VK_SHADER_STAGE_FRAGMENT_BIT, &s_post.smp[1] };
    VkDescriptorSetLayoutCreateInfo dli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 7, .pBindings = bind };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &dli, NULL, &s_smaa.dsl) != VK_SUCCESS) return -1;
    const VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 5 * VK_SMAA_SETS },
                                         { VK_DESCRIPTOR_TYPE_SAMPLER, 2 * VK_SMAA_SETS } };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_SMAA_SETS, .poolSizeCount = 2, .pPoolSizes = ps };
    if (pvkCreateDescriptorPool(s_vk.device, &dpi, NULL, &s_smaa.pool) != VK_SUCCESS) return -1;
    VkDescriptorSetLayout layouts[VK_SMAA_SETS];
    for (int i = 0; i < VK_SMAA_SETS; i++) layouts[i] = s_smaa.dsl;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_smaa.pool, .descriptorSetCount = VK_SMAA_SETS,
                                        .pSetLayouts = layouts };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, s_smaa.set) != VK_SUCCESS) return -1;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(float) };
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_smaa.dsl,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (pvkCreatePipelineLayout(s_vk.device, &pli, NULL, &s_smaa.pl) != VK_SUCCESS) return -1;
    s_smaa.rp[0] = vk_smaa_rp(VK_FORMAT_R8G8_UNORM);
    s_smaa.rp[1] = vk_smaa_rp(VK_FORMAT_R8G8B8A8_UNORM);
    if (!s_smaa.rp[0] || !s_smaa.rp[1]) return -1;
    if (vk_smaa_lookup(cb, 0, VK_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, 2, areaTexBytes, AREATEX_PITCH) ||
        vk_smaa_lookup(cb, 1, VK_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1, searchTexBytes, SEARCHTEX_PITCH))
        return -1;
    s_smaa.pipe[0] = vk_smaa_pipeline(s_smaa.mod[0], s_smaa.mod[1], s_smaa.rp[0]);
    s_smaa.pipe[1] = vk_smaa_pipeline(s_smaa.mod[2], s_smaa.mod[3], s_smaa.rp[1]);
    s_smaa.pipe[2] = vk_smaa_pipeline(s_smaa.mod[4], s_smaa.mod[5], s_post.rp);
    return s_smaa.pipe[0] && s_smaa.pipe[1] && s_smaa.pipe[2] ? 0 : -1;
}

static int vk_smaa_targets(VkCommandBuffer cb, u32 w, u32 h)
{
    if (s_smaa.tex[0].img && s_smaa.w == w && s_smaa.h == h) return 0;
    for (int i = 0; i < 2; i++) {   /* destroyed once the submissions in flight are done (vk_defer_destroy) */
        if (s_smaa.fb[i]) vk_defer_destroy(VK_GB_FRAMEBUFFER, VK_H(s_smaa.fb[i]));
        s_smaa.fb[i] = VK_NULL_HANDLE;
        if (s_smaa.tex[i].img) vk_destroy_image(&s_smaa.tex[i]);
        memset(&s_smaa.tex[i], 0, sizeof s_smaa.tex[i]);
    }
    for (int i = 0; i < 2; i++) {
        if (vk_create_image(&s_smaa.tex[i], i ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8_UNORM, w, h,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
            return -1;
        vk_barrier_image_on(cb, s_smaa.tex[i].img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s_smaa.rp[i],
                                        .attachmentCount = 1, .pAttachments = &s_smaa.tex[i].view,
                                        .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &s_smaa.fb[i]) != VK_SUCCESS) { s_smaa.fb[i] = VK_NULL_HANDLE; return -1; }
    }
    s_smaa.w = w; s_smaa.h = h;
    return 0;
}

static void vk_smaa_pass(VkCommandBuffer cb, int pass, const VkImageView views[5], const float m[4])
{
    const u32 k = s_smaa.set_next++ % VK_SMAA_SETS;   /* 3 a present, VK_SLOTS_MAX in flight: free again */
    VkDescriptorImageInfo ii[5];
    VkWriteDescriptorSet wr[5];
    for (u32 i = 0; i < 5; i++) {
        ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, views[i], VK_IMAGE_LAYOUT_GENERAL };
        wr[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s_smaa.set[k],
                                        .dstBinding = RSX_SPIRV_TEXTURE_BINDING + i, .descriptorCount = 1,
                                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[i] };
    }
    pvkUpdateDescriptorSets(s_vk.device, 5, wr, 0, NULL);
    const VkClearValue zero = { .color = { .float32 = { 0, 0, 0, 0 } } };
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = pass < 2 ? s_smaa.rp[pass] : s_post.rp,
                                  .framebuffer = pass < 2 ? s_smaa.fb[pass] : s_post.fb[0],
                                  .renderArea = { { 0, 0 }, { s_smaa.w, s_smaa.h } },
                                  .clearValueCount = pass < 2 ? 1u : 0u, .pClearValues = &zero };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_smaa.pipe[pass]);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_smaa.pl, 0, 1, &s_smaa.set[k], 0, NULL);
    pvkCmdPushConstants(cb, s_smaa.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, m);
    const VkViewport vp = { 0.0f, 0.0f, (float)s_smaa.w, (float)s_smaa.h, 0.0f, 1.0f };
    const VkRect2D sc = { { 0, 0 }, { s_smaa.w, s_smaa.h } };
    pvkCmdSetViewport(cb, 0, 1, &vp);
    pvkCmdSetScissor(cb, 0, 1, &sc);
    pvkCmdDraw(cb, 3, 1, 0, 0);
    pvkCmdEndRenderPass(cb);
    vk_barrier_image_on(cb, pass < 2 ? s_smaa.tex[pass].img : s_post.tex[0].img, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_GENERAL);
}

/* o's image (GENERAL) through SMAA into image A. -1 = not possible (the caller runs FXAA instead). */
static int vk_smaa(VkCommandBuffer cb, const vk_eng_obj* o)
{
    if (s_smaa.bad) return -1;
    if (vk_smaa_objects(cb) || vk_smaa_targets(cb, o->w, o->h)) {
        VK_LOG("SMAA could not be set up; FXAA instead\n");
        s_smaa.bad = 1;
        return -1;
    }
    const float m[4] = { 1.0f / (float)o->w, 1.0f / (float)o->h, (float)o->w, (float)o->h };
    const VkImageView src = o->im.view;
    const VkImageView e[5] = { src, src, src, src, src };
    const VkImageView wgt[5] = { src, s_smaa.tex[0].view, s_smaa.lookup[0].view, s_smaa.lookup[1].view, src };
    const VkImageView bl[5] = { src, src, src, src, s_smaa.tex[1].view };
    vk_smaa_pass(cb, 0, e, m);
    vk_smaa_pass(cb, 1, wgt, m);
    vk_smaa_pass(cb, 2, bl, m);
    return 0;
}

/* At the present, colour object o about to be blitted out on cb (direct: cb goes out as s_serial_next): run
 * the options. Returns the image to blit instead of o's (GENERAL, o->w x o->h), or VK_NULL_HANDLE. */
static VkImage vk_post_apply(VkCommandBuffer cb, const vk_eng_obj* o, int direct)
{
    if (s_post.state < 0 || !o || !o->im.view) return VK_NULL_HANDLE;
    if (s_post.state == 0) {
        s_post.state = 1;
        rsx_post_read(&s_post.o, "RSX vulkan");
        s_post.lut_px = rsx_post_lut_pixels(&s_post.o, "RSX vulkan", &s_post.lut_n);
        if (s_post.o.fxaa || s_post.o.smaa || s_post.o.sharpen > 0.0f || s_post.o.vibrance != 0.0f ||
            s_post.o.contrast != 1.0f)
            VK_LOG("present: AA %s, sharpen %.2f, vibrance %.2f, contrast %.2f\n",
                   s_post.o.fxaa ? "FXAA" : s_post.o.smaa ? "SMAA" : "off",
                   (double)s_post.o.sharpen, (double)s_post.o.vibrance, (double)s_post.o.contrast);
        if (s_post.o.vignette > 0.0f || s_post.o.grain > 0.0f || s_post.lut_px)
            VK_LOG("present filters: vignette %.2f, grain %.2f, LUT %s\n", (double)s_post.o.vignette,
                   (double)s_post.o.grain, s_post.lut_px ? "on" : "off");
    }
    const float gamma = vk_post_gamma();
    const int filters = rsx_post_filters_on(&s_post.o, s_post.lut_px || s_post.lut.view, gamma);
    const int aa = s_post.o.fxaa || s_post.o.smaa;
    if (!aa && !filters) return VK_NULL_HANDLE;
    if (vk_post_objects()) { vk_post_off("the shaders could not be set up"); return VK_NULL_HANDLE; }
    if (vk_post_targets(cb, o->w, o->h)) { vk_post_off("no memory for its images"); return VK_NULL_HANDLE; }
    if (s_post.lut_px) {
        if (vk_post_lut(cb)) VK_LOG("colour LUT: no image; no LUT\n");
        free(s_post.lut_px);
        s_post.lut_px = NULL;
    }
    rsx_post_consts c = {{ gamma, s_post.o.sharpen, 1.0f / (float)o->w, 1.0f / (float)o->h },
                         { s_post.o.vibrance, s_post.o.contrast, s_post.o.vignette, s_post.o.grain },
                         { s_post.o.grain > 0.0f ? (float)(++s_post.frame & 1023u) : 0.0f,
                           (float)s_post.lut_n, s_post.lut.view ? s_post.o.lut_strength : 0.0f, 0.0f }};
    vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageView src = o->im.view;
    VkImage out = VK_NULL_HANDLE;
    if (aa) {
        if (!s_post.o.smaa || vk_smaa(cb, o))   /* SMAA, or FXAA (also when SMAA cannot be set up) */
            vk_post_pass(cb, s_post.pipe_fxaa, src, 0, &c, direct);
        src = s_post.tex[0].view; out = s_post.tex[0].img;
    }
    if (filters) {
        vk_post_pass(cb, s_post.pipe_post, src, 1, &c, direct);
        out = s_post.tex[1].img;
    }
    return out;
}

/* TEST: VK_POST_DUMP=<prefix> [VK_POST_DUMP_EVERY=<n>, 300]: on the offscreen present (no window), every n-th
 * frame as presented into <prefix>_<n>.ppm and the surface the picture options read into <prefix>_<n>_src.ppm,
 * for a check against them (the D3D12 side: LD_PRESENT_DUMP). */
static vk_buffer s_post_src_rb;
static int s_post_src_pending;
static u32 s_post_src_w, s_post_src_h, s_post_src_bgra;
static const char* vk_post_dump_prefix(u32* every)
{
    static const char* pre = (const char*)-1; static u32 n;
    if (pre == (const char*)-1) {
        pre = getenv("VK_POST_DUMP");
        const char* e = getenv("VK_POST_DUMP_EVERY");
        n = e && atoi(e) > 0 ? (u32)atoi(e) : 300u;
    }
    *every = n;
    return pre && *pre ? pre : NULL;
}
static void vk_post_src_copy(VkCommandBuffer cb, const vk_eng_obj* o)
{
    u32 every;
    if (!vk_post_dump_prefix(&every) || ((s_vk.presented + 1u) % every) != 0) return;
    if (o->fmt != VK_FORMAT_R8G8B8A8_UNORM && o->fmt != VK_FORMAT_B8G8R8A8_UNORM) return;
    const VkDeviceSize bytes = (VkDeviceSize)o->w * o->h * 4u;
    if (s_post_src_rb.size < bytes) {
        if (s_post_src_rb.buf) vk_destroy_buffer(&s_post_src_rb);
        if (vk_create_host_buffer(&s_post_src_rb, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return;
    }
    VkBufferImageCopy region = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { o->w, o->h, 1 } };
    pvkCmdCopyImageToBuffer(cb, o->im.img, VK_IMAGE_LAYOUT_GENERAL, s_post_src_rb.buf, 1, &region);
    s_post_src_w = o->w; s_post_src_h = o->h; s_post_src_bgra = o->fmt == VK_FORMAT_B8G8R8A8_UNORM;
    s_post_src_pending = 1;
}
static void vk_post_dump_write(const unsigned char* px)
{
    u32 every;
    const char* pre = vk_post_dump_prefix(&every);
    if (!pre || (s_vk.presented % every) != 0) return;
    char path[1024];
    for (int k = 0; k < 2; k++) {
        if (k && !s_post_src_pending) break;
        const unsigned char* p = k ? (const unsigned char*)s_post_src_rb.ptr : px;
        const u32 w = k ? s_post_src_w : s_vk.width, h = k ? s_post_src_h : s_vk.height;
        if (k) vk_invalidate(&s_post_src_rb);
        snprintf(path, sizeof path, k ? "%s_%06u_src.ppm" : "%s_%06u.ppm", pre, s_vk.presented);
        FILE* f = fopen(path, "wb");
        if (!f) continue;
        fprintf(f, "P6\n%u %u\n255\n", w, h);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const unsigned char* q = p + i * 4;
            const unsigned char rgb[3] = { (k && s_post_src_bgra) ? q[2] : q[0], q[1], (k && s_post_src_bgra) ? q[0] : q[2] };
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
        VK_LOG("post-dump %s %ux%u\n", path, w, h);
    }
    s_post_src_pending = 0;
}

static void vk_eng_present_direct(const vk_eng_obj* o)
{
    if (!o) return;
    /* The current slot is never in flight, so its acquire semaphore is free:
     * the submission that last waited on it has completed. */
    vk_slot* S = &s_slot[s_cur];
    u32 idx = 0;
    /* VK_SYNC_STATS: the acquire, the submission (which may wait for the
     * acquire to be signalled) and the present, as sites +1..+3 of this
     * function. */
    u64 ss_t = vk_sync_stats_on() ? vk_now_ns() : 0;
    VkResult r = pvkAcquireNextImageKHR(s_vk.device, s_vk.swapchain, UINT64_MAX,
                                        S->acquire, VK_NULL_HANDLE, &idx);
    if (ss_t) { const u64 t = vk_now_ns(); vk_sync_note((char*)(void*)&vk_eng_present_direct + 1, t - ss_t); ss_t = t; }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { vk_wait_all(); vk_swapchain_lost(); return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        VK_LOG("vkAcquireNextImageKHR failed (VkResult %d)\n", (int)r); return;
    }
    if (!s_eb_pending && vk_begin()) return;
    VkCommandBuffer cb = s_vk.cmd;
    vk_cmd_after_everything(cb);
    const VkImage post = vk_post_apply(cb, o, 1);   /* the picture options: blit their output instead */
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = s_vk.sc_images[idx], .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
    VkImageBlit blit = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { 0, 0, 0 }, { (int32_t)o->w, (int32_t)o->h, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    };
    if (vk_present_rect(o->w, o->h, blit.dstOffsets)) vk_present_clear(cb, idx);
    pvkCmdBlitImage(cb, post ? post : o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    s_vk.sc_images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                    (o->w == s_vk.sc_extent.width && o->h == s_vk.sc_extent.height)
                        ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    /* ps3_overlay_image / ps3_overlay_set over the frame (the boss rush timer); when drawn, its
     * pass leaves the image in PRESENT_SRC. Staging it uploads goes out as this submission. */
    if (!vk_ovl_record(cb, idx, o->w, o->h, 1)) {
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
    }
    if (vk_submit_slot(0, S->acquire, s_vk.sc_done[idx], NULL)) return;
    if (ss_t) { const u64 t = vk_now_ns(); vk_sync_note((char*)(void*)&vk_eng_present_direct + 2, t - ss_t); ss_t = t; }
    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s_vk.sc_done[idx],
        .swapchainCount = 1, .pSwapchains = &s_vk.swapchain, .pImageIndices = &idx,
    };
    r = vk_queue_present(&pi);
    if (ss_t) vk_sync_note((char*)(void*)&vk_eng_present_direct + 3, vk_now_ns() - ss_t);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !VK_SUBOPTIMAL_IS_EXPECTED)) { vk_wait_all(); vk_swapchain_lost(); }
    else if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) VK_LOG("vkQueuePresentKHR failed (VkResult %d)\n", (int)r);
    s_vk.presented++;
}

/* The named surface becomes the frame: blit it onto the display image, then
 * the existing present does the readback, the PPM dump and the window. */
static void vk_eng_present(void* user, u32 surface)
{
    (void)user;
    if (!s_vk.device) return;
    vk_sa_frame();
    if (vk_present_direct_on()) {
#if defined(__ANDROID__)
        /* Off the swapchain while vk_android_suspend releases it. */
        pthread_mutex_lock(&s_vk.present_mu);
        if (s_vk.swapchain) vk_eng_present_direct(vk_eng_get(surface, VK_ENG_COLOR));
        pthread_mutex_unlock(&s_vk.present_mu);
#else
        vk_eng_present_direct(vk_eng_get(surface, VK_ENG_COLOR));
#endif
        s_g.last_draws = s_g.draws;
        s_g.draws = 0;
        return;
    }
    if (s_eb_pending) vk_eng_flush();   /* the present records on its own buffer */
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    pthread_mutex_lock(&s_vk.present_mu);
    VkCommandBuffer cb = vk_present_record_begin();
    if (cb) {
        if (o) {
            vk_barrier_image_on(cb, o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            vk_post_src_copy(cb, o);                        /* TEST: VK_POST_DUMP */
            const VkImage post = vk_post_apply(cb, o, 0);   /* the picture options: blit their output instead */
            vk_barrier_image_on(cb, s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkImageBlit blit = {
                .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .srcOffsets = { { 0, 0, 0 }, { (int32_t)o->w, (int32_t)o->h, 1 } },
                .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                .dstOffsets = { { 0, 0, 0 }, { (int32_t)s_vk.width, (int32_t)s_vk.height, 1 } },
            };
            pvkCmdBlitImage(cb, post ? post : o->im.img, VK_IMAGE_LAYOUT_GENERAL,
                            s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit,
                            (o->w == s_vk.width && o->h == s_vk.height) ? VK_FILTER_NEAREST
                                                                        : VK_FILTER_LINEAR);
        }
        vk_present_record_end(cb);
    }
    pthread_mutex_unlock(&s_vk.present_mu);
    s_g.last_draws = s_g.draws;
    s_g.draws = 0;
}

/* Pixels a 2D transfer put into guest memory, pushed into the colour target
 * that rectangle belongs to. */
static void vk_eng_color_target_write(void* user, u32 surface, u32 x, u32 y,
                                      u32 w, u32 h, const void* rows, u32 row_bytes)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || o->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;   /* rows are R,G,B,A */
    if (!rows || !w || !h || x + w > o->w || y + h > o->h) return;
    vk_eng_upload_region(o->im.img, 0, 0, x, y, w, h, (size_t)w * o->bpp, h, rows, row_bytes);
}

static void vk_eng_readback(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h,
                            void* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!o || !out || !out_pitch || !w || !h || x + w > o->w || y + h > o->h) return;
    const size_t tight = (size_t)w * o->bpp;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)tight * h, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return;
    /* Into the open batch when there is one: one submission, one wait. */
    if (vk_rec_begin() >= 0) {
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        if (!vk_submit_and_wait()) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st->ptr + (size_t)row * tight, tight);
        }
    }
}

/* ---- deferred readbacks (rsx_draw_backend.readback_begin / _end) ---------
 * The copy joins the open batch with a host barrier behind it, into staging of
 * the ticket's own; collecting it waits only if that batch has not completed
 * yet. The engine collects its per-flip float write-back one flip later, by
 * when the batch has long since gone out with the present. */
#define VK_RB_TICKETS 16
static struct { vk_buffer st; u64 serial; u32 w, h, bpp; int used; } s_rbt[VK_RB_TICKETS];

/* Until submission `serial` (and so every earlier one) has completed. */
static __attribute__((noinline)) void vk_wait_serial(u64 serial)
{
    if (serial <= s_serial_done) return;
    vk_slots_poll();
    if (serial <= s_serial_done) return;
    if (serial >= s_serial_next && s_eb_pending) vk_eng_flush();   /* still in the open batch */
    for (u32 k = 0; k < s_nslots; k++) {
        vk_slot* S = &s_slot[k];
        if (!S->pending || S->serial != serial) continue;
        const u64 ss_t = vk_sync_stats_on() ? vk_now_ns() : 0;
        pvkWaitForFences(s_vk.device, 1, &S->fence, VK_TRUE, UINT64_MAX);
        if (ss_t) vk_sync_note(__builtin_return_address(0), vk_now_ns() - ss_t);
        for (u32 j = 0; j < s_nslots; j++)
            if (s_slot[j].pending && s_slot[j].serial <= serial) vk_slot_completed(&s_slot[j]);
        return;
    }
    vk_wait_all();   /* not found in flight: be safe */
}

static u32 vk_eng_readback_begin(void* user, u32 surface, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(surface, VK_ENG_COLOR);
    if (!vk_eb_active() || !o || !o->bpp || !w || !h || x + w > o->w || y + h > o->h) return 0;
    u32 t = 0;
    while (t < VK_RB_TICKETS && s_rbt[t].used) t++;
    if (t == VK_RB_TICKETS) return 0;
    const VkDeviceSize bytes = (VkDeviceSize)w * h * o->bpp;
    vk_buffer* st = &s_rbt[t].st;
    if (st->size < bytes) {          /* a free ticket's last copy has been collected */
        vk_destroy_buffer(st);
        if (vk_create_host_buffer(st, bytes < 65536u ? 65536u : bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(st); return 0;
        }
    }
    if (!s_eb_pending && vk_begin()) return 0;
    vk_cmd_after_everything(s_vk.cmd);
    VkBufferImageCopy region = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
    };
    pvkCmdCopyImageToBuffer(s_vk.cmd, o->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
    VkBufferMemoryBarrier hb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
    };
    pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, NULL, 1, &hb, 0, NULL);
    s_rbt[t].serial = s_serial_next;  /* the open batch's */
    s_rbt[t].w = w; s_rbt[t].h = h; s_rbt[t].bpp = o->bpp;
    s_rbt[t].used = 1;
    vk_eb_recorded();
    return t + 1u;
}

static int vk_eng_readback_end(void* user, u32 ticket, void* out, u32 out_pitch)
{
    (void)user;
    if (!ticket || ticket > VK_RB_TICKETS || !s_rbt[ticket - 1u].used) return -1;
    const u32 t = ticket - 1u;
    vk_wait_serial(s_rbt[t].serial);
    s_rbt[t].used = 0;
    if (!out) return 0;
    if (!out_pitch) return -1;
    vk_buffer* st = &s_rbt[t].st;
    vk_invalidate(st);
    const size_t tight = (size_t)s_rbt[t].w * s_rbt[t].bpp;
    for (u32 row = 0; row < s_rbt[t].h; row++)
        memcpy((u8*)out + (size_t)row * out_pitch, (const u8*)st->ptr + (size_t)row * tight, tight);
    return 0;
}

static void vk_eng_readback_tickets_drain(void)
{
    for (u32 t = 0; t < VK_RB_TICKETS; t++) { vk_destroy_buffer(&s_rbt[t].st); s_rbt[t].used = 0; }
}

/* ---- E3: textures ---------------------------------------------------------
 * The engine decodes every level to host rows (rsx_texture_decode) and hands
 * them over one upload each; the crossbar is a property of the view, so it
 * becomes the image view's component mapping. A cube map (faces == 6) is a
 * six-layer cube-compatible image, each face uploaded into its layer, sampled
 * through a CUBE view; the pipelines that sample one use the split set layout
 * (vk_eng_split_layout). */
static u32 vk_eng_texture_create(void* user, rsx_be_format fmt, u32 w, u32 h,
                                 u32 mips, u32 faces, u32 remap, u32 rsx_fmt)
{
    (void)user;
    u32 bpp;
    const VkFormat vf = vk_eng_format(fmt, &bpp);
    const int bc = (fmt == RSX_BE_FMT_BC1 || fmt == RSX_BE_FMT_BC2 || fmt == RSX_BE_FMT_BC3);
    if (vf == VK_FORMAT_UNDEFINED || !w || !h || w > vk_max_dim() || h > vk_max_dim() ||
        (bc && !s_vk.bc_ok))
        return 0;
    const int cube = (faces == 6);
    if ((faces != 1 && !cube) || (cube && w != h)) return 0;   /* cube faces are square */
    if (!mips) mips = 1;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, .imageType = VK_IMAGE_TYPE_2D,
        .format = vf, .extent = { w, h, 1 }, .mipLevels = mips, .arrayLayers = cube ? 6u : 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;
    u32 type;
    if (pvkCreateImage(s_vk.device, &ici, NULL, &o->im.img) != VK_SUCCESS) goto fail;
    pvkGetImageMemoryRequirements(s_vk.device, o->im.img, &req);
    if (vk_find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type) &&
        vk_find_memory_type(req.memoryTypeBits, 0, &type)) goto fail;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size, .memoryTypeIndex = type };
    if (pvkAllocateMemory(s_vk.device, &mai, NULL, &o->im.mem) != VK_SUCCESS ||
        pvkBindImageMemory(s_vk.device, o->im.img, o->im.mem, 0) != VK_SUCCESS ||
        vk_eng_make_view(o->im.img, vf, mips, vk_remap(remap, rsx_fmt), cube, &o->im.view))
        goto fail;
    o->kind = VK_ENG_TEXTURE; o->fmt = vf; o->w = w; o->h = h; o->cube = (u8)cube; o->mips = mips;
    o->bpp = bc ? 0 : bpp; o->block = bc ? bpp : 0;
    /* UNDEFINED -> GENERAL for every level and face before the uploads arrive. */
    {
        const int rec = vk_rec_begin();
        if (rec < 0) goto fail;
        vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_rec_end(rec)) goto fail;
    }
    return hd;
fail:
    vk_destroy_image(&o->im);
    memset(o, 0, sizeof *o);
    return 0;
}

static void vk_eng_texture_upload(void* user, u32 texture, u32 face, u32 mip, u32 w, u32 h,
                                  const void* src, u32 row_bytes, u32 rows)
{
    (void)user;
    vk_eng_obj* o = vk_eng_get(texture, VK_ENG_TEXTURE);
    if (!o || !src || !row_bytes || !rows || face >= (o->cube ? 6u : 1u) || mip >= o->mips) return;
    /* A BC row is a row of 4x4 blocks; the engine's `rows` already counts them. */
    const size_t tight = o->block ? (size_t)((w + 3u) / 4u) * o->block : (size_t)w * o->bpp;
    vk_eng_upload_rows(o->im.img, face, mip, w, h, tight, rows, src, row_bytes);
}

/* A colour target sampled with a unit's crossbar: an extra view of the same
 * image, cached by (surface, crossbar, format) and released with the target. */
static u32 vk_eng_surface_view(void* user, u32 surface, u32 remap, u32 rsx_format)
{
    (void)user;
    vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t) return 0;
    for (u32 i = 1; i < VK_ENG_MAX_OBJ; i++)
        if (s_eobj[i].kind == VK_ENG_VIEW && s_eobj[i].surface == surface &&
            s_eobj[i].remap == remap && s_eobj[i].rsx_fmt == rsx_format)
            return i;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    if (vk_eng_make_view(t->im.img, t->fmt, 1, vk_remap(remap, rsx_format), 0, &o->im.view)) {
        memset(o, 0, sizeof *o); return 0;
    }
    o->kind = VK_ENG_VIEW; o->fmt = t->fmt; o->w = t->w; o->h = t->h;
    o->surface = surface; o->remap = remap; o->rsx_fmt = rsx_format;
    return hd;
}
/* ---- colour feedback snapshots ---------------------------------------------
 * A draw that samples a colour target it is also writing (in-place deferred
 * lighting: read the albedo, write the lit colour over it) gets a copy of
 * that target taken just before it. The engine asks for one per such draw
 * (rsx_draw_backend.color_snapshot) and releases the previous one; without
 * this hook it falls back to the guest-memory bytes at the target's address,
 * which hold whatever was last stored there -- for Twisted Metal the previous
 * frame's UI, lit and composited into the next frame.
 *
 * Every operation here is one synchronous submission, so the copy is already
 * in command order: after the draws before it, before the draw that samples
 * it. The copy is a COLOR object marked `snapshot` so the engine can take a
 * crossbar view of it (vk_eng_surface_view); it is never an attachment.
 * Released copies keep their images in a small pool, since a lit frame asks
 * for one per light. */
#define VK_SNAP_POOL 8
static struct { vk_image im; VkFormat fmt; u32 w, h; } s_snap_pool[VK_SNAP_POOL];
static u32 s_snap_pool_n;
static vk_buffer s_snap_st;         /* depth snapshot bounce buffer (vk_eng_depth_snapshot) */

static void vk_eng_snapshot_recycle(vk_eng_obj* o)
{
    if (s_snap_pool_n < VK_SNAP_POOL && o->im.img) {
        s_snap_pool[s_snap_pool_n].im = o->im;
        s_snap_pool[s_snap_pool_n].fmt = o->fmt;
        s_snap_pool[s_snap_pool_n].w = o->w;
        s_snap_pool[s_snap_pool_n].h = o->h;
        s_snap_pool_n++;
    } else {
        vk_destroy_image(&o->im);
    }
}

static void vk_eng_snapshot_pool_drain(void)
{
    for (u32 i = 0; i < s_snap_pool_n; i++) vk_destroy_image(&s_snap_pool[i].im);
    s_snap_pool_n = 0;
    vk_destroy_buffer(&s_snap_st);
}

static u32 vk_eng_color_snapshot(void* user, u32 surface)
{
    (void)user;
    const vk_eng_obj* t = vk_eng_get(surface, VK_ENG_COLOR);
    if (!t || t->snapshot) return 0;
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int reused = 0;
    for (u32 i = 0; i < s_snap_pool_n; i++)
        if (s_snap_pool[i].fmt == t->fmt && s_snap_pool[i].w == t->w && s_snap_pool[i].h == t->h) {
            o->im = s_snap_pool[i].im;
            s_snap_pool[i] = s_snap_pool[--s_snap_pool_n];
            reused = 1;
            break;
        }
    if (!reused && vk_create_image(&o->im, t->fmt, t->w, t->h,
                                   VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT)) {
        vk_destroy_image(&o->im);
        memset(o, 0, sizeof *o);
        return 0;
    }
    o->kind = VK_ENG_COLOR; o->snapshot = 1;
    o->fmt = t->fmt; o->bpp = t->bpp; o->w = t->w; o->h = t->h;
    const int rec = vk_rec_begin();
    if (rec < 0) { vk_eng_release(user, hd); return 0; }
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT,
                     reused ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    VkImageCopy c = {
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .extent = { t->w, t->h, 1 },
    };
    pvkCmdCopyImage(s_vk.cmd, t->im.img, VK_IMAGE_LAYOUT_GENERAL,
                    o->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    /* The copy, made visible to whatever samples it next. */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (vk_rec_end(rec)) { vk_eng_release(user, hd); return 0; }
    return hd;
}

/* ---- E4: depth snapshots --------------------------------------------------
 * A depth target read as a texture, which the engine asks for only after a
 * depth-writing draw. Metal resolves it with a fullscreen pass into R32Float;
 * Vulkan can do it with two copies on the GPU, since a D32_SFLOAT depth
 * aspect copies out as 32-bit floats: depth -> buffer -> an R32_SFLOAT
 * texture. Other depth formats would need a conversion pass: they report 0.
 *
 * Each depth target keeps ONE snapshot texture (its handle in `surface`),
 * refilled on every request, so nothing accumulates however often the engine
 * invalidates and asks again; it goes when the depth target goes. */
static u32 vk_eng_depth_snapshot(void* user, u32 depth, u32 w, u32 h)
{
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z) return 0;
    if (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
        s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT) {
        static int warned_fmt;
        if (!warned_fmt) { VK_LOG("engine: depth snapshots need D32_SFLOAT, this device uses %d\n",
                                  (int)s_vk.depth_format); warned_fmt = 1; }
        return 0;
    }
    if (w > z->w) w = z->w;
    if (h > z->h) h = z->h;
    if (!w || !h) return 0;

    u32 snap = z->surface;
    vk_eng_obj* t = vk_eng_get(snap, VK_ENG_TEXTURE);
    if (!t || t->w != w || t->h != h) {
        if (t) vk_eng_release(user, snap);
        z->surface = 0;
        snap = vk_eng_alloc();
        if (!snap) return 0;
        t = &s_eobj[snap];
        if (vk_create_image(&t->im, VK_FORMAT_R32_SFLOAT, w, h,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&t->im); memset(t, 0, sizeof *t); return 0;
        }
        t->kind = VK_ENG_TEXTURE; t->fmt = VK_FORMAT_R32_SFLOAT; t->bpp = 4; t->w = w; t->h = h;
        z = vk_eng_get(depth, VK_ENG_DEPTH);          /* same slot; reload for clarity */
        z->surface = snap;
        const int rec = vk_rec_begin();
        if (rec < 0) return 0;
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
        if (vk_rec_end(rec)) return 0;
    }

    /* The bounce buffer stays (device-local when the device has it, grown as
     * needed): a fresh host buffer per snapshot cost ~4.8 ms each, 375 times
     * in 20 s of God of War: Ascension's first level. With draw batching the
     * copies join the open batch instead of a submission of their own; the
     * draws that sample the snapshot come after them in the same buffer, and
     * each batched draw starts with a full memory barrier. */
    const VkDeviceSize need = (VkDeviceSize)w * h * 4u;
    if (s_snap_st.size < need) {
        vk_destroy_buffer(&s_snap_st);                   /* flushes a pending batch first */
        if (vk_create_device_buffer(&s_snap_st, need,
                                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
            vk_destroy_buffer(&s_snap_st); return 0;
        }
    }
    vk_buffer st = s_snap_st;
    const int batch = vk_eb_active();
    int rc = (batch && s_eb_pending) ? 0 : vk_begin();
    if (!rc && batch) vk_cmd_after_everything(s_vk.cmd);
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy out = { .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                                  .imageExtent = { w, h, 1 } };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st.buf, 1, &out);
        VkBufferMemoryBarrier bb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st.buf, .offset = 0, .size = VK_WHOLE_SIZE };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 1, &bb, 0, NULL);
        VkBufferImageCopy in = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                 .imageExtent = { w, h, 1 } };
        pvkCmdCopyBufferToImage(s_vk.cmd, st.buf, t->im.img, VK_IMAGE_LAYOUT_GENERAL, 1, &in);
        if (batch) {
            vk_barrier_image(t->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
            if (++s_eb_pending >= vk_eb_max()) vk_eng_flush();
        } else
            rc = vk_submit_and_wait();
    }
    return rc ? 0 : snap;
}
/* The depth aspect of a D32_SFLOAT target copies out as 32-bit floats, which
 * is what the engine asks for; other depth formats report failure. */
static int vk_eng_depth_readback(void* user, u32 depth, u32 x, u32 y, u32 w, u32 h,
                                 float* out, u32 out_pitch)
{
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    if (!z || !out || !w || !h || x + w > z->w || y + h > z->h ||
        out_pitch < w * 4u || (s_vk.depth_format != VK_FORMAT_D32_SFLOAT &&
                                  s_vk.depth_format != VK_FORMAT_D32_SFLOAT_S8_UINT))
        return -1;
    vk_buffer* const st = vk_stage_get(&s_rb_stage, (VkDeviceSize)w * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    if (!st) return -1;
    int rc = vk_rec_begin() < 0 ? -1 : 0;
    if (!rc) {
        vk_barrier_image(z->im.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_GENERAL);
        VkBufferImageCopy region = {
            .imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
            .imageOffset = { (int32_t)x, (int32_t)y, 0 }, .imageExtent = { w, h, 1 },
        };
        pvkCmdCopyImageToBuffer(s_vk.cmd, z->im.img, VK_IMAGE_LAYOUT_GENERAL, st->buf, 1, &region);
        VkBufferMemoryBarrier hb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = st->buf, .offset = 0, .size = VK_WHOLE_SIZE,
        };
        pvkCmdPipelineBarrier(s_vk.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &hb, 0, NULL);
        rc = vk_submit_and_wait();
        if (!rc) {
            vk_invalidate(st);
            for (u32 row = 0; row < h; row++)
                memcpy((u8*)out + (size_t)row * out_pitch,
                       (const u8*)st->ptr + (size_t)row * w * 4u, (size_t)w * 4u);
        }
    }
    return rc ? -1 : 0;
}
/* ---- E2: pipelines and draws ---------------------------------------------
 * A pipeline handle carries the two translated modules and the render state
 * the engine keyed it on. Topology is not part of that key (Metal sets it on
 * the encoder), but Vulkan 1.0 bakes it into the pipeline, so each handle
 * builds its VkPipeline per topology on first use.
 *
 * Bindings are the translator's contract (rsx_shader_spirv.h), and the set
 * layout, pipeline layout, descriptor set and constant UBO are the ones the
 * vtable guest path already creates. Vertex inputs are the engine's compact
 * layout: slot n is a float4 at n*16, at location n, as Metal reads it.
 * Known gaps, stated rather than guessed: vertex-texture units (their
 * samplers s0..s3 would alias the pixel samplers' binding), colour targets
 * other than RGBA8 and RGBA16F, depth-only passes, and stencil (the depth format
 * has no stencil aspect yet, so the test is inert). */
/* As many as the engine keeps (ENG_MAX_PIPELINES in rsx_draw_engine.c). God of
 * War: Ascension selects ~740 distinct fragment programs in its first level on
 * top of the menu's; with 512 slots every later pipeline failed silently and the
 * level drew nothing but its clears. */
#define VK_ENG_MAX_PIPE   8192
#define VK_ENG_TOPOLOGIES 5
#define VK_ENG_FB_CACHE   64

struct vk_sa_job;

typedef struct vk_eng_pipe {
    int                 used;
    struct vk_sa_job*   job;             /* shaders still building (RSX_VK_ASYNC_SHADERS) */
    int                 failed;          /* that build failed: draws drop until released */
    VkShaderModule      vs, fs;
    rsx_be_render_state rs;
    u32                 nslots, stride, rt_count;
    VkFormat            rt_fmt;          /* picks the render pass it is built against */
    u32                 cube_mask;       /* TextureCube units: the split set layout */
    u64                 vs_key, fs_key;  /* the shaders' SPIR-V cache file names (vk-warm records) */
    VkPipeline          variant[VK_ENG_TOPOLOGIES];
} vk_eng_pipe;

static vk_eng_pipe s_epipe[VK_ENG_MAX_PIPE];

static struct {
    VkRenderPass rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1]; /* by format, colour count */
    struct { u32 key[RSX_BE_MAX_COLOR_TARGETS + 1]; VkFramebuffer fb; } fb[VK_ENG_FB_CACHE];
    u32          fb_count;
    vk_image     scratch_depth;                          /* when no zeta is bound */
    u32          scratch_w, scratch_h;
    u32          pipeline;
    u32          vs_bytes, ps_bytes;
    u8*          ucpu;                /* the constants, in the shared UBO's layout */
    u32          tex[RSX_BE_MAX_TEXTURES];
    rsx_be_sampler_desc samp[RSX_BE_MAX_TEXTURES];
    u32          tex_mask;
    float        vp[4];
    u32          sc[4];
    int          have_vp, have_sc;
    u32          stencil_ref;
    float        depth_bounds[2];     /* min, max for the next draw */
    vk_buffer    indices;
    u32          warned;
    /* The split set layout (vk_eng_split_layout) and its one set, made the
     * first time a pipeline samples a cube map; the 1x1 cube a cube unit
     * with nothing bound samples. */
    VkDescriptorSetLayout split_layout;
    VkDescriptorPool      split_pool;
    VkDescriptorSet       split_set;
    VkPipelineLayout      split_pipe_layout;
    u32                   dummy_cube;
} s_e2;

#define VK_ENG_SAMP_CACHE 64
static struct { u64 key; VkSampler s; } s_esamp[VK_ENG_SAMP_CACHE];
static u32 s_esamp_count;

static void vk_eng_drop_framebuffers(void)
{
    /* A submission in flight may name one: deferred. */
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (s_e2.fb[i].fb) vk_defer_destroy(VK_GB_FRAMEBUFFER, VK_H(s_e2.fb[i].fb));
    s_e2.fb_count = 0;
}

static int vk_eng_make_render_pass(VkFormat cf, u32 n, VkRenderPass* out);

/* The render pass for `n` colour attachments of format `cf` plus depth,
 * LOAD/STORE in GENERAL like the vtable path's: clears are separate
 * operations. An MRT set shares target A's format (engine contract). */
static VkRenderPass vk_eng_render_pass(VkFormat cf, u32 n)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    if (s_e2.rp[fi][n]) return s_e2.rp[fi][n];
    if (vk_eng_make_render_pass(cf, n, &s_e2.rp[fi][n])) s_e2.rp[fi][n] = VK_NULL_HANDLE;
    return s_e2.rp[fi][n];
}

/* Makes one (any thread: the pipeline warm-up makes its own, identical ones). */
static int vk_eng_make_render_pass(VkFormat cf, u32 n, VkRenderPass* out)
{
    *out = VK_NULL_HANDLE;
    if (n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return -1;
    VkAttachmentDescription att[RSX_BE_MAX_COLOR_TARGETS + 1];
    VkAttachmentReference   cref[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 i = 0; i <= n; i++) {
        att[i] = (VkAttachmentDescription){
            .format = (i < n) ? cf : s_vk.depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            /* Stencil lives across draws like depth does (a title writes it in
             * one pass and tests it in the next); ignored for colour and for
             * depth formats without stencil. */
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        if (i < n) cref[i] = (VkAttachmentReference){ i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dref = { n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 .colorAttachmentCount = n, .pColorAttachments = cref,
                                 .pDepthStencilAttachment = &dref };
    VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                   .attachmentCount = n + 1, .pAttachments = att,
                                   .subpassCount = 1, .pSubpasses = &sub };
    if (pvkCreateRenderPass(s_vk.device, &rci, NULL, out) != VK_SUCCESS) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

/* Tables carried from the Metal backend, itself copied from the D3D12 live
 * draw engine a title has shipped on. */
static VkBlendFactor vk_gcm_blend_factor(u32 f)
{
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp vk_gcm_blend_op(u32 e)
{
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default:     return VK_BLEND_OP_ADD;                  /* FUNC_ADD 0x8006 */
    }
}
static VkCompareOp vk_gcm_compare(u32 f)
{
    return (f >= 0x0200u && f <= 0x0206u) ? (VkCompareOp)(f - 0x0200u) : VK_COMPARE_OP_ALWAYS;
}
static VkStencilOp vk_gcm_stencil_op(u32 op)
{
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;               /* GL_KEEP 0x1E00 */
    }
}
static VkStencilOpState vk_gcm_stencil_face(u32 func, u32 fail, u32 zfail, u32 zpass,
                                            u32 cmp_mask, u32 write_mask)
{
    VkStencilOpState s = { .failOp = vk_gcm_stencil_op(fail), .passOp = vk_gcm_stencil_op(zpass),
                           .depthFailOp = vk_gcm_stencil_op(zfail),
                           .compareOp = vk_gcm_compare(func),
                           .compareMask = cmp_mask & 0xFFu, .writeMask = write_mask & 0xFFu,
                           .reference = 0 };                /* dynamic */
    return s;
}

/* Any thread (the async shader workers too): `spv` and `log` are the caller's. */
static int vk_eng_translate_to(const char* hlsl, int stage, u32* spv, char* log, u32 log_size,
                               VkShaderModule* out)
{
    u32 words = 0;
    *out = VK_NULL_HANDLE;
    if (rsx_hlsl_to_spirv(hlsl, stage, spv, VK_SPV_WORDS, &words, log, log_size) || !words) {
        VK_LOG("engine: %s translation failed: %s\n",
               stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", log);
        return -1;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = spv };
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, out) == VK_SUCCESS) return 0;
    *out = VK_NULL_HANDLE;
    return -1;
}

static int vk_eng_translate(const char* hlsl, int stage, VkShaderModule* out)
{
    return vk_eng_translate_to(hlsl, stage, s_g.spv, s_g.log, sizeof s_g.log, out);
}

/* ---------------------------------------------------------------------------
 * New shaders built off the render thread (RSX_VK_ASYNC_SHADERS): pop-in
 * instead of freezes. The Vulkan side of the D3D12 renderer's NOTES fixes 62
 * and 128 (rsx_live_draw.c ld_pso_*), for the user who chose pop-in there.
 *
 * A pipeline the engine has never built is decompiled on the render thread
 * (the thread that walks the FIFO and presents) and both programs go through
 * glslang: ~5 ms median, up to ~40 ms each the first time a shader is ever
 * seen, up to a dozen in one frame in a new area, at an enemy's first
 * appearance, or with breakable-object debris. Every millisecond of it held
 * the frame. Once the SPIR-V cache (memory, then PS3RECOMP_SPIRV_CACHE) has a
 * shader it is cheap.
 *
 * Now a pipeline whose two shaders are both cached (rsx_hlsl_to_spirv_cached:
 * memory or a valid disk file, no glslang) is made right here as before --
 * identical frames, so a warm session never pops in. Otherwise the slot is
 * reserved, the two HLSL texts copied and the translation plus
 * vkCreateShaderModule queued to RSX_VK_SHADER_WORKERS (default 2) threads;
 * the engine gets the handle at once. Its draws are skipped until the
 * modules are in (pipeline_ready, which the engine calls before each draw):
 * the object shows a frame or a few late. Before skipping, a draw waits up to
 * RSX_VK_SHADER_WAIT_US (default 3000) per frame in total, so a short
 * translation still shows at once. The VkPipeline variants are made at the
 * draw as before (Mesa's cache makes them cheap).
 *
 * Never skipped (finished here if no worker has started it, else waited for):
 * the draws eng_draw_must_draw names in rsx_draw_engine.c -- display buffers
 * and full-screen passes, depth-only passes (a skipped shadow map changes the
 * receivers' pipeline keys: the lit scene would blink), draws into a colour
 * target nothing drew into last frame (a one-shot render-to-texture would be
 * lost, not late) -- and, from here, every draw while ZPASS counting is on
 * (vk_occ_*: a skipped draw counts 0, and a lens flare would flicker).
 *
 * A failed build is cached as a failure the way a failed synchronous one is:
 * pipeline_ready says -1, and the engine releases the handle and keeps 0 for
 * the key, so the draws drop.
 *
 * Threads and lifetimes: a job belongs to its pipeline slot (P->job) and is
 * only ever freed by one party. Under s_sa.mu: state 0 queued, 1 building,
 * 2 done; a worker touches only its job (never s_epipe) and the device's
 * vkCreateShaderModule / vkDestroyShaderModule, which need no external
 * synchronization. The render thread harvests a done job (modules into the
 * slot, job freed). Releasing a slot whose job is queued unlinks and frees
 * it; one being built is marked orphan, and the worker destroys its modules
 * and frees it; a done one is freed with its modules. Shutdown (and a backend
 * shutdown without the engine) stops and joins the workers before the device
 * goes; a job never started fails then. glslang itself runs one translation
 * at a time (rsx_shader_spirv.cpp), but a lookup never waits behind it.
 * At start-up a worker pre-warms glslang (its builtin symbol tables, ~35-45
 * ms that the first real translation of each stage would pay).
 * RSX_VK_ASYNC_SHADERS=0 = the old path everywhere (the engine is then given
 * no pipeline_ready). Log: "[vk-async] ..." every 5 s while anything
 * happened; RSX_VK_SHADER_TIME=1 one line per pipeline built off-thread.
 * -------------------------------------------------------------------------*/
typedef struct vk_sa_job {
    struct vk_sa_job* next;           /* queue link, under s_sa.mu */
    int    state;                     /* 0 queued, 1 building, 2 done -- under s_sa.mu */
    int    orphan;                    /* its slot was released while building: the builder frees it */
    int    prewarm;                   /* rsx_hlsl_to_spirv_prewarm, no slot */
    u32    slot;                      /* s_epipe index */
    char  *vs_hlsl, *ps_hlsl;         /* freed once built */
    VkShaderModule vs, fs;            /* the result: both, or neither */
    u64    t_submit, t_done;          /* ns */
    u32    skipped;                   /* render thread only */
} vk_sa_job;

#define VK_SA_MAX_WORKERS 8
#define VK_SA_MAX_PENDING 1024
typedef struct { u32 queued, ready, skipped, waited, sync, forced, failed; u64 waited_ns, forced_ns; } vk_sa_counts;
static struct {
    int             on;              /* -1 undecided, 0 off, 1 on (RSX_VK_ASYNC_SHADERS) */
    int             inited;          /* the lock, the conditions and the workers exist */
    pthread_mutex_t mu;
    pthread_cond_t  work_cv;         /* a job queued, or quit */
    pthread_cond_t  done_cv;         /* a job reached state 2 (CLOCK_MONOTONIC) */
    vk_sa_job       *head, *tail;
    int             building;        /* jobs a thread is translating now (vk_sa_busy) */
    int             quit;
    pthread_t       thr[VK_SA_MAX_WORKERS];
    u32*            thr_spv[VK_SA_MAX_WORKERS];
    int             nthr;
    /* render thread only */
    u32             pending[VK_SA_MAX_PENDING];   /* s_epipe slots with a job */
    u32             npending;
    u64             wait_budget_ns, wait_left_ns;
    vk_sa_counts    n, total;
    u64             last_log_ns;
    u32             time_logs;
} s_sa = { .on = -1 };

static int vk_sa_wanted(void)
{
    if (s_sa.on >= 0) return s_sa.on;
    const char* e = getenv("RSX_VK_ASYNC_SHADERS");
    s_sa.on = !(e && *e == '0') && rsx_hlsl_to_spirv_available();
    return s_sa.on;
}

static int vk_sa_active(void) { return s_sa.inited && s_sa.nthr > 0; }

/* Anything queued or being translated: the pipeline warm-up (vk-warm) waits
 * while this is so, so a first-seen shader in the game always goes first.
 * Any thread; s_sa is up for the warm-up's whole life (vk_pw_start runs after
 * vk_sa_start, and vk_pw_shutdown joins it before vk_sa_shutdown). */
static int vk_sa_busy(void)
{
    if (!s_sa.inited) return 0;
    pthread_mutex_lock(&s_sa.mu);
    const int busy = s_sa.head != NULL || s_sa.building > 0;
    pthread_mutex_unlock(&s_sa.mu);
    return busy;
}

static void vk_sa_job_free(vk_sa_job* j)
{
    if (j->vs) pvkDestroyShaderModule(s_vk.device, j->vs, NULL);
    if (j->fs) pvkDestroyShaderModule(s_vk.device, j->fs, NULL);
    free(j->vs_hlsl); free(j->ps_hlsl);
    free(j);
}

/* Translate both and make the modules; any thread. */
static void vk_sa_build(vk_sa_job* j, u32* spv, char* log, u32 log_size)
{
    if (vk_eng_translate_to(j->vs_hlsl, RSX_SHADER_STAGE_VERTEX, spv, log, log_size, &j->vs) ||
        vk_eng_translate_to(j->ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, spv, log, log_size, &j->fs)) {
        if (j->vs) pvkDestroyShaderModule(s_vk.device, j->vs, NULL);
        if (j->fs) pvkDestroyShaderModule(s_vk.device, j->fs, NULL);
        j->vs = j->fs = VK_NULL_HANDLE;
    }
    free(j->vs_hlsl); free(j->ps_hlsl);
    j->vs_hlsl = j->ps_hlsl = NULL;
    j->t_done = vk_now_ns();
}

static void* vk_sa_worker(void* arg)
{
    u32* spv = (u32*)arg;
    char log[4096];
    pthread_mutex_lock(&s_sa.mu);
    for (;;) {
        while (!s_sa.head && !s_sa.quit) pthread_cond_wait(&s_sa.work_cv, &s_sa.mu);
        if (s_sa.quit) break;
        vk_sa_job* j = s_sa.head;
        s_sa.head = j->next;
        if (!s_sa.head) s_sa.tail = NULL;
        j->next = NULL;
        j->state = 1;
        s_sa.building++;
        pthread_mutex_unlock(&s_sa.mu);
        if (j->prewarm) {
            const u64 t0 = vk_now_ns();
            const int r = rsx_hlsl_to_spirv_prewarm();
            fprintf(stderr, "[vk-async] glslang pre-warmed in %.1f ms%s\n",
                    (vk_now_ns() - t0) / 1e6, r ? " (failed)" : "");
            free(j);
            pthread_mutex_lock(&s_sa.mu);
            s_sa.building--;
            continue;
        }
        vk_sa_build(j, spv, log, sizeof log);
        pthread_mutex_lock(&s_sa.mu);
        s_sa.building--;
        if (j->orphan) {
            pthread_mutex_unlock(&s_sa.mu);
            vk_sa_job_free(j);                 /* nobody else has it any more */
            pthread_mutex_lock(&s_sa.mu);
        } else {
            j->state = 2;                      /* the render thread may free it from now on */
            pthread_cond_broadcast(&s_sa.done_cv);
        }
    }
    pthread_mutex_unlock(&s_sa.mu);
    return NULL;
}

static void vk_sa_enqueue_locked(vk_sa_job* j)
{
    if (s_sa.tail) s_sa.tail->next = j; else s_sa.head = j;
    s_sa.tail = j;
    pthread_cond_signal(&s_sa.work_cv);
}

/* Take a still-queued job out of the queue. */
static void vk_sa_unlink_locked(vk_sa_job* j)
{
    vk_sa_job *prev = NULL, *q = s_sa.head;
    while (q && q != j) { prev = q; q = q->next; }
    if (!q) return;
    if (prev) prev->next = j->next; else s_sa.head = j->next;
    if (s_sa.tail == j) s_sa.tail = prev;
    j->next = NULL;
}

/* The engine's init: the workers, and the pre-warm as their first job. */
static void vk_sa_start(void)
{
    if (s_sa.inited || !vk_sa_wanted() || !s_g.on) return;
    int n = 2;
    { const char* e = getenv("RSX_VK_SHADER_WORKERS"); if (e && *e) n = atoi(e); }
    if (n < 1) n = 1;
    if (n > VK_SA_MAX_WORKERS) n = VK_SA_MAX_WORKERS;
    { const char* e = getenv("RSX_VK_SHADER_WAIT_US");
      s_sa.wait_budget_ns = (e && *e) ? strtoull(e, NULL, 0) * 1000ull : 3000000ull; }
    s_sa.wait_left_ns = s_sa.wait_budget_ns;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_mutex_init(&s_sa.mu, NULL);
    pthread_cond_init(&s_sa.work_cv, NULL);
    pthread_cond_init(&s_sa.done_cv, &ca);
    pthread_condattr_destroy(&ca);
    s_sa.head = s_sa.tail = NULL;
    s_sa.quit = 0;
    s_sa.npending = 0;
    s_sa.inited = 1;
    vk_sa_job* pw = (vk_sa_job*)calloc(1, sizeof *pw);
    if (pw) { pw->prewarm = 1; vk_sa_enqueue_locked(pw); }   /* no worker yet: no lock needed */
    for (int i = 0; i < n; i++) {
        u32* spv = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
        if (!spv) break;
        if (pthread_create(&s_sa.thr[s_sa.nthr], NULL, vk_sa_worker, spv) != 0) { free(spv); break; }
        pthread_setname_np(s_sa.thr[s_sa.nthr], "rsx_vk_shader");
        s_sa.thr_spv[s_sa.nthr++] = spv;
    }
    s_sa.last_log_ns = vk_now_ns();
    VK_LOG("engine: new shaders built %s (%d workers, RSX_VK_ASYNC_SHADERS=0 turns it off), "
           "draws wait up to %llu us a frame for them\n",
           s_sa.nthr ? "off the render thread, their draws skipped meanwhile" : "on the render thread (no worker)",
           s_sa.nthr, (unsigned long long)(s_sa.wait_budget_ns / 1000ull));
}

static void vk_sa_pending_remove(u32 slot)
{
    for (u32 i = 0; i < s_sa.npending; i++)
        if (s_sa.pending[i] == slot) { s_sa.pending[i] = s_sa.pending[--s_sa.npending]; return; }
}

/* Queue slot's shaders. 0 = could not (the caller builds them now). */
static int vk_sa_submit(u32 slot, const char* vs_hlsl, const char* ps_hlsl)
{
    if (s_sa.npending >= VK_SA_MAX_PENDING) return 0;
    vk_sa_job* j = (vk_sa_job*)calloc(1, sizeof *j);
    if (!j) return 0;
    j->vs_hlsl = strdup(vs_hlsl);
    j->ps_hlsl = strdup(ps_hlsl);
    if (!j->vs_hlsl || !j->ps_hlsl) { free(j->vs_hlsl); free(j->ps_hlsl); free(j); return 0; }
    j->slot = slot;
    j->t_submit = vk_now_ns();
    s_epipe[slot].job = j;
    s_sa.pending[s_sa.npending++] = slot;
    pthread_mutex_lock(&s_sa.mu);
    vk_sa_enqueue_locked(j);
    pthread_mutex_unlock(&s_sa.mu);
    s_sa.n.queued++;
    return 1;
}

/* A done job (state 2, or never to be built): its modules into the slot, the job freed.
 * Render thread. 1 = the slot can draw. */
static int vk_sa_harvest(u32 slot)
{
    vk_eng_pipe* P = &s_epipe[slot];
    vk_sa_job* j = P->job;
    P->vs = j->vs; P->fs = j->fs;
    j->vs = j->fs = VK_NULL_HANDLE;
    const int ok = P->vs && P->fs;
    if (!ok) { P->failed = 1; s_sa.n.failed++; } else s_sa.n.ready++;
    { static int on = -1;
      if (on < 0) { const char* e = getenv("RSX_VK_SHADER_TIME"); on = e && *e && *e != '0'; }
      if (on || (!ok && s_sa.time_logs < 8)) {
          s_sa.time_logs++;
          fprintf(stderr, "[vk-async] pipeline %u %s: %.1f ms from request to ready, %u draws skipped\n",
                  slot + 1u, ok ? "built" : "FAILED",
                  j->t_done > j->t_submit ? (j->t_done - j->t_submit) / 1e6 : 0.0, j->skipped);
      } }
    P->job = NULL;
    vk_sa_job_free(j);
    vk_sa_pending_remove(slot);
    return ok;
}

/* pipeline_release of a slot with a job; see the threading note above. */
static void vk_sa_release(vk_eng_pipe* P)
{
    vk_sa_job* j = P->job;
    int free_now = 1;
    pthread_mutex_lock(&s_sa.mu);
    if (j->state == 0) vk_sa_unlink_locked(j);
    else if (j->state == 1) { j->orphan = 1; free_now = 0; }
    pthread_mutex_unlock(&s_sa.mu);
    if (free_now) vk_sa_job_free(j);
    vk_sa_pending_remove((u32)(P - s_epipe));
    P->job = NULL;
}

static void vk_sa_log(const char* what, const vk_sa_counts* c)
{
    fprintf(stderr, "[vk-async] %s%u queued, %u ready, %u draws skipped, %u waited (%.1f ms), %u sync; "
                    "%u forced (%.1f ms), %u failed, %u building\n",
            what, c->queued, c->ready, c->skipped, c->waited, c->waited_ns / 1e6, c->sync,
            c->forced, c->forced_ns / 1e6, c->failed, s_sa.npending);
}

/* Once a frame (the present): the wait budget refills, finished jobs whose
 * pipeline was not drawn again are harvested, and the summary every 5 s. */
static void vk_sa_frame(void)
{
    if (!s_sa.inited) return;
    s_sa.wait_left_ns = s_sa.wait_budget_ns;
    for (u32 i = 0; i < s_sa.npending; ) {
        const u32 slot = s_sa.pending[i];
        pthread_mutex_lock(&s_sa.mu);
        const int done = s_epipe[slot].job->state == 2;
        pthread_mutex_unlock(&s_sa.mu);
        if (done) vk_sa_harvest(slot);         /* swaps the last one into i */
        else i++;
    }
    const u64 now = vk_now_ns();
    if (now - s_sa.last_log_ns < 5000000000ull) return;
    s_sa.last_log_ns = now;
    vk_sa_counts* c = &s_sa.n;
    if (!(c->queued | c->ready | c->skipped | c->waited | c->sync | c->forced | c->failed)) return;
    vk_sa_log("", c);
    s_sa.total.queued += c->queued; s_sa.total.ready += c->ready; s_sa.total.skipped += c->skipped;
    s_sa.total.waited += c->waited; s_sa.total.sync += c->sync; s_sa.total.forced += c->forced;
    s_sa.total.failed += c->failed;
    s_sa.total.waited_ns += c->waited_ns; s_sa.total.forced_ns += c->forced_ns;
    memset(c, 0, sizeof *c);
}

/* Workers stopped and joined; every job left is harvested (a never-started one
 * as failed), so no slot keeps a job and no module is lost. Idempotent. */
static void vk_sa_shutdown(void)
{
    if (!s_sa.inited) return;
    pthread_mutex_lock(&s_sa.mu);
    s_sa.quit = 1;
    pthread_cond_broadcast(&s_sa.work_cv);
    pthread_mutex_unlock(&s_sa.mu);
    for (int i = 0; i < s_sa.nthr; i++) { pthread_join(s_sa.thr[i], NULL); free(s_sa.thr_spv[i]); }
    s_sa.nthr = 0;
    /* No worker left: what is still queued never ran. Pre-warms go; slot jobs
     * are found through their slots. */
    for (vk_sa_job* q = s_sa.head; q; ) {
        vk_sa_job* nx = q->next;
        q->next = NULL;
        if (q->prewarm) free(q);
        q = nx;
    }
    s_sa.head = s_sa.tail = NULL;
    while (s_sa.npending) {
        const u32 slot = s_sa.pending[0];
        vk_sa_job* j = s_epipe[slot].job;
        if (j->state == 2) { vk_sa_harvest(slot); continue; }   /* modules into the slot */
        s_epipe[slot].job = NULL;              /* never built: the slot draws nothing */
        s_epipe[slot].failed = 1;
        vk_sa_job_free(j);
        vk_sa_pending_remove(slot);
    }
    vk_sa_counts* c = &s_sa.n;
    s_sa.total.queued += c->queued; s_sa.total.ready += c->ready; s_sa.total.skipped += c->skipped;
    s_sa.total.waited += c->waited; s_sa.total.sync += c->sync; s_sa.total.forced += c->forced;
    s_sa.total.failed += c->failed;
    s_sa.total.waited_ns += c->waited_ns; s_sa.total.forced_ns += c->forced_ns;
    vk_sa_log("session: ", &s_sa.total);
    pthread_cond_destroy(&s_sa.work_cv);
    pthread_cond_destroy(&s_sa.done_cv);
    pthread_mutex_destroy(&s_sa.mu);
    const int on = s_sa.on;
    memset(&s_sa, 0, sizeof s_sa);
    s_sa.on = on;
}

/* rsx_draw_backend.pipeline_ready: 1 draw, 0 skip (still building), -1 failed. */
static int vk_eng_pipeline_ready(void* user, u32 pipeline, int must_draw)
{
    (void)user;
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE) return 1;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    if (P->failed) return -1;
    vk_sa_job* j = P->job;
    if (!j) return 1;
    /* A draw inside a ZPASS count: skipped, it would count 0 (vk_occ_*). */
    if (s_occ_on == 1 && s_occ.enabled) must_draw = 1;
    pthread_mutex_lock(&s_sa.mu);
    if (!must_draw) {
        if (j->state != 2 && s_sa.wait_left_ns) {
            const u64 t0 = vk_now_ns(), end = t0 + s_sa.wait_left_ns;
            const struct timespec ts = { (time_t)(end / 1000000000ull), (long)(end % 1000000000ull) };
            while (j->state != 2)
                if (pthread_cond_timedwait(&s_sa.done_cv, &s_sa.mu, &ts) != 0) break;   /* ETIMEDOUT */
            const u64 e = vk_now_ns() - t0;
            s_sa.wait_left_ns = e < s_sa.wait_left_ns ? s_sa.wait_left_ns - e : 0;
            s_sa.n.waited++;
            s_sa.n.waited_ns += e;
        }
        const int done = j->state == 2;
        pthread_mutex_unlock(&s_sa.mu);
        if (!done) { j->skipped++; s_sa.n.skipped++; return 0; }
        return vk_sa_harvest(pipeline - 1) ? 1 : -1;
    }
    /* Must draw: built here if no worker has started it, else waited for. */
    const u64 t0 = vk_now_ns();
    int run_here = 0, waited = 0;
    if (j->state == 0) { vk_sa_unlink_locked(j); j->state = 1; run_here = 1; s_sa.building++; }
    else while (j->state != 2) { pthread_cond_wait(&s_sa.done_cv, &s_sa.mu); waited = 1; }
    pthread_mutex_unlock(&s_sa.mu);
    if (run_here) {
        vk_sa_build(j, s_g.spv, s_g.log, sizeof s_g.log);
        pthread_mutex_lock(&s_sa.mu);
        j->state = 2;
        s_sa.building--;
        pthread_mutex_unlock(&s_sa.mu);
    }
    if (run_here || waited) { s_sa.n.forced++; s_sa.n.forced_ns += vk_now_ns() - t0; }
    return vk_sa_harvest(pipeline - 1) ? 1 : -1;
}

/* A pixel program with a cube unit declares all sixteen units one by one
 * (TextureCube or Texture2D rsx_texN : register(tN)) instead of the
 * Texture2D array, and register(tN) is binding RSX_SPIRV_TEXTURE_BINDING + N
 * (rsx_shader_spirv.h): sixteen single bindings, where the shared layout has
 * one binding of sixteen. Those pipelines use this layout, made on first use
 * so a title without cube maps never builds it. */
#define VK_ENG_SPLIT_BINDINGS (3u + RSX_MAX_TEXTURES)
static void vk_eng_split_bindings(VkDescriptorSetLayoutBinding b[VK_ENG_SPLIT_BINDINGS])
{
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    b[0] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_VPCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[1] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_PSCONST_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, NULL };
    b[2] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_SAMPLER_BINDING, VK_DESCRIPTOR_TYPE_SAMPLER,
                                           RSX_MAX_TEXTURES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
        b[3 + u] = (VkDescriptorSetLayoutBinding){ RSX_SPIRV_TEXTURE_BINDING + u,
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
}

static VkPipelineLayout vk_eng_split_layout(void)
{
    if (s_e2.split_pipe_layout) return s_e2.split_pipe_layout;
    VkDescriptorSetLayoutBinding b[VK_ENG_SPLIT_BINDINGS];
    vk_eng_split_bindings(b);
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = VK_ENG_SPLIT_BINDINGS, .pBindings = b };
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_e2.split_layout) != VK_SUCCESS ||
        pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &s_e2.split_pool) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = s_e2.split_pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_e2.split_layout };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &s_e2.split_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &s_e2.split_set) != VK_SUCCESS ||
        pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &s_e2.split_pipe_layout) != VK_SUCCESS) {
        s_e2.split_pipe_layout = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    return s_e2.split_pipe_layout;
}

/* Which units a pixel program declares as TextureCube. */
static u32 vk_eng_cube_units(const char* ps_hlsl)
{
    u32 mask = 0;
    char decl[40];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(ps_hlsl, decl)) mask |= 1u << u;
    }
    return mask;
}

static u32 vk_eng_pipeline_create(void* user, const char* vs_hlsl, const char* ps_hlsl,
                                  const rsx_be_render_state* rs, const rsx_vertex_layout_plan* layout,
                                  u32 vertex_stride, rsx_be_format rt_fmt, u32 rt_count)
{
    (void)user;
    /* Same gate as Metal: no guest programs, no engine pipelines. */
    if (!s_g.on || !vs_hlsl || !ps_hlsl || !rs || !layout || !vertex_stride) return 0;
    u32 rt_bpp;
    const VkFormat cf = vk_eng_format(rt_fmt, &rt_bpp);
    if (vk_eng_rt_index(cf) < 0) {
        if (!(s_e2.warned & 1u)) { VK_LOG("engine: colour format %d not supported yet\n", (int)rt_fmt); s_e2.warned |= 1u; }
        return 0;
    }
    if (!rt_count) rt_count = 1;
    if (rt_count > RSX_BE_MAX_COLOR_TARGETS) rt_count = RSX_BE_MAX_COLOR_TARGETS;
    u32 slot = VK_ENG_MAX_PIPE;
    for (u32 i = 0; i < VK_ENG_MAX_PIPE; i++) if (!s_epipe[i].used) { slot = i; break; }
    if (slot == VK_ENG_MAX_PIPE) {
        if (!(s_e2.warned & 128u)) {
            VK_LOG("engine: pipeline table full (%u), draws will drop\n", (unsigned)VK_ENG_MAX_PIPE);
            s_e2.warned |= 128u;
        }
        return 0;
    }
    vk_eng_pipe* P = &s_epipe[slot];
    memset(P, 0, sizeof *P);
    /* RSX_VK_ASYNC_SHADERS: only a pipeline that needs glslang goes to the
     * workers; with both shaders cached it is made here, as before. */
    int queued = 0;
    if (vk_sa_active()) {
        if (!rsx_hlsl_to_spirv_cached(vs_hlsl, RSX_SHADER_STAGE_VERTEX) ||
            !rsx_hlsl_to_spirv_cached(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT))
            queued = vk_sa_submit(slot, vs_hlsl, ps_hlsl);
        if (!queued) s_sa.n.sync++;
    }
    if (!queued) {
        if (vk_eng_translate(vs_hlsl, RSX_SHADER_STAGE_VERTEX, &P->vs)) return 0;
        if (vk_eng_translate(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT, &P->fs)) {
            pvkDestroyShaderModule(s_vk.device, P->vs, NULL); memset(P, 0, sizeof *P); return 0;
        }
    }
    P->rs = *rs;
    P->nslots = layout->count;
    P->stride = vertex_stride;
    P->rt_count = rt_count;
    P->rt_fmt = cf;
    P->cube_mask = vk_eng_cube_units(ps_hlsl);
    if (vk_pw_recording()) {                /* RSX_VK_PIPELINE_WARM: what its variants record */
        P->vs_key = rsx_hlsl_to_spirv_key_hash(vs_hlsl, RSX_SHADER_STAGE_VERTEX);
        P->fs_key = rsx_hlsl_to_spirv_key_hash(ps_hlsl, RSX_SHADER_STAGE_FRAGMENT);
    }
    P->used = 1;
    return slot + 1u;
}

static void vk_eng_pipeline_release(void* user, u32 pipeline)
{
    (void)user;
    if (!pipeline || pipeline > VK_ENG_MAX_PIPE || !s_epipe[pipeline - 1].used) return;
    vk_eng_pipe* P = &s_epipe[pipeline - 1];
    if (P->job) vk_sa_release(P);         /* still building: never had modules or variants */
    /* A submission in flight may still bind it: deferred. The modules only
     * matter while a variant is built. */
    for (u32 t = 0; t < VK_ENG_TOPOLOGIES; t++)
        if (P->variant[t]) vk_defer_destroy(VK_GB_PIPELINE, VK_H(P->variant[t]));
    if (P->vs) pvkDestroyShaderModule(s_vk.device, P->vs, NULL);
    if (P->fs) pvkDestroyShaderModule(s_vk.device, P->fs, NULL);
    memset(P, 0, sizeof *P);
    if (s_e2.pipeline == pipeline) s_e2.pipeline = 0;
}

/* PS3RECOMP_VK_MRT_MASK (see the colour blend state below), read once. */
static int vk_eng_mrt_mode(void)
{
    static int mrt_mode = -1;
    if (mrt_mode < 0) { const char* e = getenv("PS3RECOMP_VK_MRT_MASK"); mrt_mode = e ? atoi(e) : 1; }
    return mrt_mode;
}

/* One engine pipeline: everything its VkGraphicsPipelineCreateInfo is made of
 * comes from these arguments plus device constants (depth format, depth
 * bounds and independent blend support, PS3RECOMP_VK_MRT_MASK). The engine's
 * variants (vk_eng_variant) and the pipeline warm-up (vk-warm, which records
 * exactly these arguments) both build through here, so a rebuilt pipeline is
 * the one the engine will ask the driver for. Any thread: it touches no
 * backend state except the one-time depth-bounds warning, skipped when quiet.
 * vk-warm's stamp has a builder line (this file's compile time, the depth
 * format, the enabled features, PS3RECOMP_VK_MRT_MASK), so any change here or
 * in the render passes / layouts it is given re-walks the listed records at
 * the next launch: nothing to bump for that. Only a new input the record does
 * not carry changes the record (vk_pw_rec, VK_PW_VERSION -- which drops every
 * listed record); a render-state field vk_pw_record zeroes that this starts
 * reading must stop being zeroed there (old records just rebuild with 0). */
static VkPipeline vk_eng_build_pipeline(VkShaderModule vsm, VkShaderModule fsm,
                                        const rsx_be_render_state* rs, u32 nslots, u32 stride,
                                        u32 rt_count, u32 topo_idx, VkRenderPass rp,
                                        VkPipelineLayout layout, int quiet)
{
    static const VkPrimitiveTopology topo[VK_ENG_TOPOLOGIES] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
        VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    if (!vsm || !fsm || !rp || !layout || topo_idx >= VK_ENG_TOPOLOGIES || nslots > VK_GUEST_ATTRS ||
        rt_count < 1 || rt_count > RSX_BE_MAX_COLOR_TARGETS)
        return VK_NULL_HANDLE;

    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsm, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsm, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[VK_GUEST_ATTRS];
    for (u32 s = 0; s < nslots; s++)
        va[s] = (VkVertexInputAttributeDescription){ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = nslots, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo[topo_idx] };
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    /* CULL_FACE FRONT 0x0404 / BACK 0x0405 / FRONT_AND_BACK 0x0408 (front, as
     * in D3D12 and Metal); FRONT_FACE CCW 0x0901 maps directly: both APIs
     * judge winding on screen, and the Y flip in the vertex stage makes this
     * screen the same one D3D's viewport produces. */
    VkPipelineRasterizationStateCreateInfo ras = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = !rs->cull_enable ? VK_CULL_MODE_NONE
                  : (rs->cull_face == 0x0404u || rs->cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT
                                                                           : VK_CULL_MODE_BACK_BIT,
        .frontFace = (rs->front_face == 0x0901u) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                 : VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkStencilOpState front = vk_gcm_stencil_face(rs->s_func, rs->s_fail, rs->s_zfail, rs->s_zpass,
                                                 rs->s_func_mask, rs->s_write_mask);
    VkStencilOpState back = rs->stencil_two_sided
        ? vk_gcm_stencil_face(rs->bs_func, rs->bs_fail, rs->bs_zfail, rs->bs_zpass,
                              rs->s_func_mask, rs->s_write_mask)
        : front;
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = rs->depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = (rs->depth_test && rs->depth_write) ? VK_TRUE : VK_FALSE,
        .depthCompareOp = vk_gcm_compare(rs->depth_func),
        .stencilTestEnable = rs->stencil_enable ? VK_TRUE : VK_FALSE,
        .front = front, .back = back,
        /* The bounds themselves are dynamic (vk_eng_set_depth_bounds). */
        .depthBoundsTestEnable = (rs->depth_bounds_test && s_vk.depth_bounds_ok) ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f, .maxDepthBounds = 1.0f };
    if (rs->depth_bounds_test && !s_vk.depth_bounds_ok && !quiet && !(s_e2.warned & 64u)) {
        VK_LOG("engine: the device has no depthBounds; the depth bounds test is ignored\n");
        s_e2.warned |= 64u;
    }
    /* nv40 COLOR_MASK: B [0:7], G [8:15], R [16:23], A [24:31], any bit set.
     * Target A takes COLOR_MASK and BLEND_ENABLE; targets B..D their own
     * nibble of COLOR_MASK_MRT (A,R,G,B at bits 0..3) and bit of
     * BLEND_ENABLE_MRT, the hardware rule the Metal backend follows. With A's
     * state on every target, a light pass that adds into A with B and C
     * masked off added every light into the G-buffer, and a material pass
     * that writes B and C's alpha with A's alpha masked left them stale.
     * PS3RECOMP_VK_MRT_MASK takes the same values as PS3RECOMP_METAL_MRT_MASK:
     * 1 (default) the hardware rule; 0 target A's state everywhere, the old
     * behaviour; 2 only a target masked off entirely is off, with per-target
     * blend. A device without independentBlend keeps A's state everywhere. */
    VkColorComponentFlags wm = 0;
    if ((rs->color_mask >> 16) & 0xFFu) wm |= VK_COLOR_COMPONENT_R_BIT;
    if ((rs->color_mask >>  8) & 0xFFu) wm |= VK_COLOR_COMPONENT_G_BIT;
    if ((rs->color_mask >>  0) & 0xFFu) wm |= VK_COLOR_COMPONENT_B_BIT;
    if ((rs->color_mask >> 24) & 0xFFu) wm |= VK_COLOR_COMPONENT_A_BIT;
    const int mrt_mode = vk_eng_mrt_mode();
    VkPipelineColorBlendAttachmentState cba[RSX_BE_MAX_COLOR_TARGETS];
    for (u32 r = 0; r < rt_count; r++) {
        VkColorComponentFlags twm = wm;
        int tblend = rs->blend_enable != 0;
        if (r > 0 && mrt_mode != 0 && s_vk.indep_blend_ok) {
            const u32 nib = (rs->color_mask_mrt >> (r * 4u)) & 0xFu;
            if (mrt_mode == 1 || nib == 0) {
                twm = 0;
                if (nib & 1u) twm |= VK_COLOR_COMPONENT_A_BIT;
                if (nib & 2u) twm |= VK_COLOR_COMPONENT_R_BIT;
                if (nib & 4u) twm |= VK_COLOR_COMPONENT_G_BIT;
                if (nib & 8u) twm |= VK_COLOR_COMPONENT_B_BIT;
            }
            tblend = (rs->blend_mrt >> r) & 1u;
        }
        cba[r] = (VkPipelineColorBlendAttachmentState){
            .blendEnable = tblend ? VK_TRUE : VK_FALSE,
            .srcColorBlendFactor = vk_gcm_blend_factor(rs->sf_rgb),
            .dstColorBlendFactor = vk_gcm_blend_factor(rs->df_rgb),
            .colorBlendOp = vk_gcm_blend_op(rs->eq_rgb),
            .srcAlphaBlendFactor = vk_gcm_blend_factor(rs->sf_a),
            .dstAlphaBlendFactor = vk_gcm_blend_factor(rs->df_a),
            .alphaBlendOp = vk_gcm_blend_op(rs->eq_a),
            .colorWriteMask = twm };
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = rt_count, .pAttachments = cba };
    VkDynamicState dyn[4] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BOUNDS };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = s_vk.depth_bounds_ok ? 4u : 3u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &ras, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = layout, .renderPass = rp, .subpass = 0 };
    VkPipeline pipe = VK_NULL_HANDLE;
    if (pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gci, NULL, &pipe) != VK_SUCCESS) {
        if (!quiet) VK_LOG("engine: vkCreateGraphicsPipelines failed\n");
        pipe = VK_NULL_HANDLE;
    }
    return pipe;
}

static void vk_pw_record(const vk_eng_pipe* P, u32 topo_idx);

static VkPipeline vk_eng_variant(vk_eng_pipe* P, u32 topo_idx)
{
    if (P->variant[topo_idx]) return P->variant[topo_idx];
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, P->rt_count);
    if (!rp || P->nslots > VK_GUEST_ATTRS) return VK_NULL_HANDLE;
    const VkPipelineLayout layout = P->cube_mask ? vk_eng_split_layout() : s_g.pipe_layout;
    if (!layout) return VK_NULL_HANDLE;
    P->variant[topo_idx] = vk_eng_build_pipeline(P->vs, P->fs, &P->rs, P->nslots, P->stride,
                                                 P->rt_count, topo_idx, rp, layout, 0);
    if (P->variant[topo_idx]) vk_pw_record(P, topo_idx);   /* RSX_VK_PIPELINE_WARM's list */
    return P->variant[topo_idx];
}

static void vk_eng_bind_pipeline(void* user, u32 pipeline) { (void)user; s_e2.pipeline = pipeline; }

static void vk_eng2_shutdown(void* user)
{
    for (u32 i = 1; i <= VK_ENG_MAX_PIPE; i++) vk_eng_pipeline_release(user, i);
    vk_eng_drop_framebuffers();
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            if (s_e2.rp[f][n]) pvkDestroyRenderPass(s_vk.device, s_e2.rp[f][n], NULL);
    vk_destroy_image(&s_e2.scratch_depth);
    vk_destroy_buffer(&s_e2.indices);
    if (s_e2.split_pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_e2.split_pipe_layout, NULL);
    if (s_e2.split_pool)        pvkDestroyDescriptorPool(s_vk.device, s_e2.split_pool, NULL);
    if (s_e2.split_layout)      pvkDestroyDescriptorSetLayout(s_vk.device, s_e2.split_layout, NULL);
    free(s_e2.ucpu);
    memset(&s_e2, 0, sizeof s_e2);
    for (u32 i = 0; i < s_esamp_count; i++) pvkDestroySampler(s_vk.device, s_esamp[i].s, NULL);
    s_esamp_count = 0;
}

/* ---------------------------------------------------------------------------
 * Known pipelines rebuilt at launch after an update (RSX_VK_PIPELINE_WARM).
 *
 * Two caches make a warm session smooth: the SPIR-V cache (rsx_shader_spirv.cpp,
 * PS3RECOMP_SPIRV_CACHE, fix 153) and the driver's own disk cache of compiled
 * pipelines (Mesa's, for RADV). Each is wiped at once by an update: every one
 * of our builds changes the translator stamp in the SPIR-V cache's file
 * headers (every file a miss), and a SteamOS driver update changes Mesa's
 * cache key (every pipeline compiled again). The first session after either
 * paid for everything in game: 9.8 s of stalls in one Boletaria scene (fix
 * 154). Games ship the same answer to this: rebuild the pipelines they know of
 * at launch.
 *
 * Record. Every engine pipeline variant this backend creates (vk_eng_variant:
 * the per-topology build, not just the shader modules) is appended to
 * <PS3RECOMP_SPIRV_CACHE>/pipelines.bin as one fixed-size record: the two
 * shaders' SPIR-V cache file names (rsx_hlsl_to_spirv_key_hash -- the file
 * holds the whole HLSL, so even a stale one can be translated again) and every
 * argument vk_eng_build_pipeline takes besides the device constants: topology,
 * vertex slots and stride, colour target count and format, the cube-map layout
 * choice and rsx_be_render_state word for word (with the fields the builder
 * never reads zeroed, so they cannot split one pipeline into several records).
 * Record format (vk_pw_encode): magic, version | payload size, the payload, an
 * FNV-1a 32 check of all that; little-endian, 4-byte words. Duplicates are
 * dropped against a hash set loaded with the list at start-up; each new one
 * is one write(2) on an O_APPEND descriptor under s_pw.mu, so two game
 * instances never interleave inside a record, and a run killed in the middle
 * of one leaves a torn record the reader skips (it resyncs byte by byte on the
 * magic and check). At 32768 records' worth of bytes recording stops.
 *
 * Stamp. One per Mesa disk cache: <dir>/pipelines.<fnv64 of its line>.stamp
 * (a Steam launch sets MESA_SHADER_CACHE_DIR / MESA_DISK_CACHE_SINGLE_FILE, a
 * terminal launch does not: two RADV caches, one SPIR-V cache, and walking one
 * says nothing about the other). It names everything the two caches depend on:
 * the record version, rsx_hlsl_to_spirv_stamp (translator build, glslang
 * version, output mode), the builder (this file's compile time -- an update
 * that changes only the backend leaves the translator's alone -- the depth
 * format, the enabled device features, PS3RECOMP_VK_MRT_MASK), the driver
 * version, vendor and device IDs, the pipelineCacheUUID (RADV's changes with
 * every driver build) and the Mesa cache (vk_pw_mesa_cache). At the engine's
 * init the list is read and the stamp compared. Same stamp: the thread builds
 * up to VK_PW_PROBES listed pipelines spread over the list and times each
 * build in thread CPU time (RADV from its cache ~0.4 ms, compiling ~7 ms and
 * up); if a quarter or more of them took over VK_PW_COLD_NS, Mesa's cache was
 * wiped or evicted them and it goes on to walk the whole list, otherwise it
 * stops (not with the Mesa cache off: nothing to find). Different, missing, or
 * RSX_VK_PIPELINE_WARM=force: one thread
 * (rsx_vk_warm, nice 19) walks the list in recorded order -- roughly the order
 * the game first needed them -- and for each record gets both shaders
 * (rsx_hlsl_to_spirv_from_cache_file: the current file, or the stale file's
 * HLSL translated and the file rewritten; never into the memory cache),
 * makes their modules (the last 256 are kept: pipelines share shaders), builds
 * the VkPipeline through vk_eng_build_pipeline with its own, identical render
 * passes and layouts (the driver's cache keys on content, not handles), and
 * destroys it. That only fills the two caches: the engine still builds its own
 * pipelines when drawing, but now both lookups hit. When the walk ends the new
 * stamp is written (temporary file + rename), so it runs once per update; a
 * session that quits first leaves the old stamp and the next one walks again
 * (what was already done is a cache hit then, about a millisecond each). Nor
 * is it written when a shader's cache file existed but could not be opened
 * (rsx_hlsl_to_spirv_from_cache_file -2 for a file stat finds): that is the
 * walk failing, not the shader.
 *
 * In-game work first: before every shader and every pipeline the thread waits
 * (2 ms sleeps) while fix 155's queue has a job queued or being translated
 * (vk_sa_busy), so a first-seen shader never waits behind the warm-up for more
 * than the one translation or pipeline already under way; glslang itself is
 * held for one translation at a time. A shader the warm-up has translated is
 * on disk, so the engine finds it cached and builds without pop-in.
 *
 * Threads: the render thread loads the list, starts the thread and is the
 * only one that records (s_pw.seen / fd / full under s_pw.mu). The thread reads
 * only its list, the stamp text and paths (fixed before it starts), device
 * constants and the Vulkan entry points, and touches only objects it made.
 * Shutdown sets s_pw.quit (checked before every item and in the waits) and
 * joins it before vk_sa_shutdown and before anything of the device goes; the
 * longest it can take is one translation plus one pipeline build. The game
 * quits with exit() and never shuts the backend down, so an atexit handler
 * (registered after rsx_shader_spirv's cache object and the device exist, so
 * it runs before their teardown) stops and joins it the same way; one lock
 * (s_pw_stop_mu) keeps the two from joining it twice.
 * RSX_VK_PIPELINE_WARM=0: neither recorded nor rebuilt. Without
 * PS3RECOMP_SPIRV_CACHE it is off too. Log: "[vk-warm] ...", a progress line
 * every 5 s while rebuilding.
 * -------------------------------------------------------------------------*/

/* vk-warm pure: begin -- libc and POSIX only (the scratch test compiles this block alone). */
#define VK_PW_MAGIC        0x57505652u     /* "RVPW" */
#define VK_PW_VERSION      1u
#define VK_PW_RS_WORDS     34u             /* rsx_be_render_state, word for word (asserted below) */
#define VK_PW_PAYLOAD      (4u + 6u + VK_PW_RS_WORDS)
#define VK_PW_REC_WORDS    (2u + VK_PW_PAYLOAD + 1u)
#define VK_PW_REC_BYTES    (VK_PW_REC_WORDS * 4u)
#define VK_PW_MAX_RECORDS  32768u
#define VK_PW_TOPOLOGIES   5u              /* VK_ENG_TOPOLOGIES */
#define VK_PW_MAX_SLOTS    16u             /* VK_GUEST_ATTRS */
#define VK_PW_MAX_TARGETS  4u              /* RSX_BE_MAX_COLOR_TARGETS */

typedef struct vk_pw_rec {
    u64 vs_key, fs_key;         /* rsx_hlsl_to_spirv_key_hash: <key>.spv in the SPIR-V cache */
    u32 topo;                   /* variant: 0 points, 1 lines, 2 line strip, 3 triangles, 4 strip */
    u32 nslots, stride;         /* vertex input: nslots RGBA32F at 16 * slot, one binding */
    u32 rt_count, rt_fmt;       /* colour targets, all one VkFormat; depth is the device's */
    u32 cube_mask;              /* != 0: the split set layout */
    u32 rs[VK_PW_RS_WORDS];     /* rsx_be_render_state */
} vk_pw_rec;

static u32 vk_pw_fnv32(const void* p, size_t n)
{
    const u8* b = (const u8*)p;
    u32 h = 0x811c9dc5u;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x01000193u; }
    return h;
}

static u64 vk_pw_fnv64(const void* p, size_t n)
{
    const u8* b = (const u8*)p;
    u64 h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

static void vk_pw_encode(const vk_pw_rec* r, u32 w[VK_PW_REC_WORDS])
{
    w[0] = VK_PW_MAGIC;
    w[1] = VK_PW_VERSION | (VK_PW_PAYLOAD << 16);
    u32* p = w + 2;
    p[0] = (u32)r->vs_key; p[1] = (u32)(r->vs_key >> 32);
    p[2] = (u32)r->fs_key; p[3] = (u32)(r->fs_key >> 32);
    p[4] = r->topo; p[5] = r->nslots; p[6] = r->stride;
    p[7] = r->rt_count; p[8] = r->rt_fmt; p[9] = r->cube_mask;
    memcpy(p + 10, r->rs, sizeof r->rs);
    w[VK_PW_REC_WORDS - 1] = vk_pw_fnv32(w, (VK_PW_REC_WORDS - 1u) * 4u);
}

/* A record's identity (the dedupe key): its payload. Never 0 (an empty set slot). */
static u64 vk_pw_id(const u32 w[VK_PW_REC_WORDS])
{
    const u64 h = vk_pw_fnv64(w + 2, VK_PW_PAYLOAD * 4u);
    return h ? h : 1u;
}

/* 1 when a whole, well-formed record of this version starts at b. */
static int vk_pw_decode(const u8* b, size_t avail, vk_pw_rec* r, u64* id)
{
    u32 w[VK_PW_REC_WORDS];
    if (avail < VK_PW_REC_BYTES) return 0;
    memcpy(w, b, 8);
    if (w[0] != VK_PW_MAGIC || w[1] != (VK_PW_VERSION | (VK_PW_PAYLOAD << 16))) return 0;
    memcpy(w, b, VK_PW_REC_BYTES);
    if (w[VK_PW_REC_WORDS - 1] != vk_pw_fnv32(w, (VK_PW_REC_WORDS - 1u) * 4u)) return 0;
    const u32* p = w + 2;
    r->vs_key = (u64)p[0] | ((u64)p[1] << 32);
    r->fs_key = (u64)p[2] | ((u64)p[3] << 32);
    r->topo = p[4]; r->nslots = p[5]; r->stride = p[6];
    r->rt_count = p[7]; r->rt_fmt = p[8]; r->cube_mask = p[9];
    memcpy(r->rs, p + 10, sizeof r->rs);
    if (!r->vs_key || !r->fs_key || r->topo >= VK_PW_TOPOLOGIES || r->nslots > VK_PW_MAX_SLOTS ||
        !r->stride || r->rt_count < 1 || r->rt_count > VK_PW_MAX_TARGETS)
        return 0;
    *id = vk_pw_id(w);
    return 1;
}

/* Open-addressed set of record (or shader) ids. */
typedef struct { u64* k; u32 cap, n; } vk_pw_set;

static int vk_pw_set_has(const vk_pw_set* s, u64 id)
{
    if (!s->cap) return 0;
    for (u32 i = (u32)(id ^ (id >> 32)) & (s->cap - 1u);; i = (i + 1u) & (s->cap - 1u)) {
        if (s->k[i] == id) return 1;
        if (!s->k[i]) return 0;
    }
}

/* 1 added, 0 already there, -1 out of memory. id != 0. */
static int vk_pw_set_add(vk_pw_set* s, u64 id)
{
    if ((s->n + 1u) * 2u > s->cap) {
        const u32 cap = s->cap ? s->cap * 2u : 1024u;
        u64* k = (u64*)calloc(cap, sizeof *k);
        if (!k) return -1;
        for (u32 j = 0; j < s->cap; j++) {
            if (!s->k[j]) continue;
            u32 i = (u32)(s->k[j] ^ (s->k[j] >> 32)) & (cap - 1u);
            while (k[i]) i = (i + 1u) & (cap - 1u);
            k[i] = s->k[j];
        }
        free(s->k);
        s->k = k;
        s->cap = cap;
    }
    u32 i = (u32)(id ^ (id >> 32)) & (s->cap - 1u);
    while (s->k[i]) {
        if (s->k[i] == id) return 0;
        i = (i + 1u) & (s->cap - 1u);
    }
    s->k[i] = id;
    s->n++;
    return 1;
}

static void vk_pw_set_free(vk_pw_set* s)
{
    free(s->k);
    s->k = NULL;
    s->cap = s->n = 0;
}

typedef struct { u32 valid, dups, skipped_bytes; } vk_pw_parse_stats;

/* A list file's bytes -> its distinct records, in file order (at most
 * max_out), each id also put into `seen`. Whole valid records are taken;
 * anything else (a record torn by a killed run, a foreign version, garbage) is
 * stepped over a byte at a time until a record lines up again. Duplicates --
 * two instances recording the same pipeline -- are counted, not returned. */
static vk_pw_rec* vk_pw_parse(const u8* b, size_t len, vk_pw_set* seen, u32 max_out,
                              u32* nout, vk_pw_parse_stats* st)
{
    vk_pw_rec* out = NULL;
    u32 n = 0, cap = 0;
    size_t o = 0;
    while (o + VK_PW_REC_BYTES <= len) {
        vk_pw_rec r;
        u64 id;
        if (!vk_pw_decode(b + o, len - o, &r, &id)) { o++; st->skipped_bytes++; continue; }
        o += VK_PW_REC_BYTES;
        st->valid++;
        const int added = vk_pw_set_add(seen, id);
        if (added == 0) { st->dups++; continue; }
        if (added < 0 || n >= max_out) continue;
        if (n == cap) {
            const u32 nc = cap ? cap * 2u : 256u;
            vk_pw_rec* g = (vk_pw_rec*)realloc(out, (size_t)nc * sizeof *g);
            if (!g) continue;
            out = g;
            cap = nc;
        }
        out[n++] = r;
    }
    st->skipped_bytes += (u32)(len - o);
    *nout = n;
    return out;
}

/* One record, one write(2) on an O_APPEND descriptor. */
static int vk_pw_append(int fd, const u32 w[VK_PW_REC_WORDS])
{
    const ssize_t n = write(fd, w, VK_PW_REC_BYTES);
    return n == (ssize_t)VK_PW_REC_BYTES ? 0 : -1;
}

/* The list rewritten with just these records, whole or not at all (a
 * temporary file renamed over it): what vk_pw_parse skipped -- an older
 * format's records, torn ones, duplicates -- would otherwise count against
 * the size bound for good. An instance appending at that moment keeps writing
 * to the old file, and those records are lost (recorded again when next seen). */
static int vk_pw_write_records(const char* path, const vk_pw_rec* list, u32 n)
{
    const size_t pl = strlen(path) + 32u;
    char* tmp = (char*)malloc(pl);
    if (!tmp) return -1;
    snprintf(tmp, pl, "%s.%ld.tmp", path, (long)getpid());
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int ok = fd >= 0;
    for (u32 i = 0; ok && i < n; i++) {
        u32 w[VK_PW_REC_WORDS];
        vk_pw_encode(&list[i], w);
        ok = vk_pw_append(fd, w) == 0;
    }
    if (fd >= 0) ok = (close(fd) == 0) && ok;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); ok = 0; }
    free(tmp);
    return ok ? 0 : -1;
}

/* At most `max` bytes of a file, NUL-terminated (for the stamp); NULL when absent. */
static u8* vk_pw_read_file(const char* path, size_t max, size_t* len)
{
    *len = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < 0) { close(fd); return NULL; }
    const size_t want = (size_t)sb.st_size < max ? (size_t)sb.st_size : max;
    u8* b = (u8*)malloc(want + 1u);
    if (!b) { close(fd); return NULL; }
    size_t got = 0;
    while (got < want) {
        const ssize_t r = read(fd, b + got, want - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    b[got] = 0;
    *len = got;
    return b;
}

/* Mesa's boolean environment variables (util/u_debug's rule): 1 / true / yes / y. */
static int vk_pw_env_true(const char* v)
{
    return v && (!strcmp(v, "1") || !strcasecmp(v, "true") || !strcasecmp(v, "yes") || !strcasecmp(v, "y"));
}

/* Which of Mesa's disk caches the driver reads and writes in this process, as
 * util/disk_cache_os.c picks it: "off", or the kind (MESA_DISK_CACHE_SINGLE_FILE
 * / _MULTI_FILE / _DATABASE, else the build's default) and the base directory
 * (MESA_SHADER_CACHE_DIR, the older MESA_GLSL_CACHE_DIR, XDG_CACHE_HOME or
 * HOME's .cache) -- Mesa adds its own subdirectories below that. */
static void vk_pw_mesa_cache(char* out, size_t size)
{
    const char* rd = getenv("RADV_DEBUG");
    if (vk_pw_env_true(getenv("MESA_SHADER_CACHE_DISABLE")) || vk_pw_env_true(getenv("MESA_GLSL_CACHE_DISABLE")) ||
        (rd && strstr(rd, "nocache"))) {
        snprintf(out, size, "off");
        return;
    }
    const char* kind = vk_pw_env_true(getenv("MESA_DISK_CACHE_SINGLE_FILE")) ? "single-file"
                     : vk_pw_env_true(getenv("MESA_DISK_CACHE_MULTI_FILE")) ? "multi-file"
                     : vk_pw_env_true(getenv("MESA_DISK_CACHE_DATABASE")) ? "database" : "default";
    const char* d = getenv("MESA_SHADER_CACHE_DIR");
    const char* how = "dir";
    if (!d || !*d) d = getenv("MESA_GLSL_CACHE_DIR");
    if (!d || !*d) { d = getenv("XDG_CACHE_HOME"); how = "xdg"; }
    if (!d || !*d) { d = getenv("HOME"); how = "home"; }
    if (!d) d = "";
    snprintf(out, size, "%s %s %.2000s", kind, how, d);
}

static void vk_pw_stamp_text(char* out, size_t size, const char* translator, const char* builder,
                             u32 driver, u32 vendor, u32 device, const u8 uuid[16], const char* mesa)
{
    char u[33];
    for (int i = 0; i < 16; i++) snprintf(u + 2 * i, 3, "%02x", uuid[i]);
    snprintf(out, size, "records %u\ntranslator %s\nbuilder %s\ndriver 0x%08x\ngpu 0x%04x:0x%04x\n"
                        "pipeline-cache %s\nmesa-cache %s\n",
             VK_PW_VERSION, translator, builder, driver, vendor, device, u, mesa);
}

/* NULL when the stamps match; otherwise why not: "no stamp yet", or the first
 * differing line's keyword ("translator changed", "driver changed", ...). */
static const char* vk_pw_stamp_diff(const char* old, const char* now, char* why, size_t why_size)
{
    if (!old || !*old) return "no stamp yet";
    if (strcmp(old, now) == 0) return NULL;
    const char *a = old, *b = now;
    while (*a || *b) {
        const size_t la = strcspn(a, "\n"), lb = strcspn(b, "\n");
        if (la != lb || memcmp(a, b, la) != 0) {
            const char* line = lb ? b : a;
            snprintf(why, why_size, "%.*s changed", (int)strcspn(line, " \n"), line);
            return why;
        }
        a += la + (a[la] == '\n');
        b += lb + (b[lb] == '\n');
    }
    return "stamp changed";
}

/* Whole or not at all: a temporary file renamed over the old one. */
static int vk_pw_write_text(const char* path, const char* text)
{
    const size_t n = strlen(path) + 32u;
    char* tmp = (char*)malloc(n);
    if (!tmp) return -1;
    snprintf(tmp, n, "%s.%ld.tmp", path, (long)getpid());
    FILE* f = fopen(tmp, "wb");
    int ok = f != NULL;
    if (f) {
        ok = fputs(text, f) >= 0;
        ok = (fclose(f) == 0) && ok;
    }
    if (!ok || rename(tmp, path) != 0) { remove(tmp); ok = 0; }
    free(tmp);
    return ok ? 0 : -1;
}
/* vk-warm pure: end */

_Static_assert(sizeof(rsx_be_render_state) == VK_PW_RS_WORDS * 4u,
               "vk-warm records rsx_be_render_state word for word: update VK_PW_RS_WORDS and VK_PW_VERSION");
_Static_assert(VK_PW_TOPOLOGIES == VK_ENG_TOPOLOGIES && VK_PW_MAX_SLOTS == VK_GUEST_ATTRS &&
               VK_PW_MAX_TARGETS == RSX_BE_MAX_COLOR_TARGETS, "vk-warm record limits");

static struct {
    int             on;           /* -1 undecided, 0 off, 1 recording (RSX_VK_PIPELINE_WARM) */
    pthread_mutex_t mu;           /* seen, fd, full, appended */
    vk_pw_set       seen;         /* ids of every record in the list */
    int             fd;           /* the list, O_APPEND; -1 none */
    int             full;         /* recording stopped (bound reached, or a write failed) */
    u32             appended;
    char*           list_path;
    char*           stamp_path;   /* this Mesa cache's stamp */
    char*           spv_dir;      /* PS3RECOMP_SPIRV_CACHE */
    char            mesa[2048];   /* vk_pw_mesa_cache */
    char            stamp_now[4096];
    char            why[64];
    /* the rebuild: fixed before the thread starts, until it is joined */
    int             thr_on;       /* under s_pw_stop_mu once the thread exists */
    pthread_t       thr;
    int             quit;         /* __atomic */
    int             probe;        /* stamp unchanged: probe Mesa's cache, walk only if it is cold */
    vk_pw_rec*      list;
    u32             nlist;
} s_pw = { .on = -1, .fd = -1 };

/* The thread's stop and join: vk_pw_shutdown and the exit() handler (vk_pw_atexit). */
static pthread_mutex_t s_pw_stop_mu = PTHREAD_MUTEX_INITIALIZER;
static void vk_pw_atexit(void);

static int vk_pw_recording(void) { return s_pw.on == 1; }

/* A variant the engine just built (render thread). */
static void vk_pw_record(const vk_eng_pipe* P, u32 topo_idx)
{
    if (s_pw.on != 1 || !P->vs_key || !P->fs_key) return;
    vk_pw_rec r;
    memset(&r, 0, sizeof r);
    r.vs_key = P->vs_key; r.fs_key = P->fs_key;
    r.topo = topo_idx; r.nslots = P->nslots; r.stride = P->stride;
    r.rt_count = P->rt_count; r.rt_fmt = (u32)P->rt_fmt; r.cube_mask = P->cube_mask;
    rsx_be_render_state rs = P->rs;
    /* Read by the shaders (alpha test) or nobody, never by vk_eng_build_pipeline. */
    rs.alpha_test_enable = rs.alpha_func = rs.alpha_ref_raw = rs.alpha_ref_format = 0;
    rs.rt_fp16 = 0;
    memcpy(r.rs, &rs, sizeof r.rs);
    u32 w[VK_PW_REC_WORDS];
    vk_pw_encode(&r, w);
    const u64 id = vk_pw_id(w);
    pthread_mutex_lock(&s_pw.mu);
    if (!s_pw.full && vk_pw_set_add(&s_pw.seen, id) == 1) {
        struct stat sb;
        if (fstat(s_pw.fd, &sb) == 0 && sb.st_size >= (off_t)VK_PW_MAX_RECORDS * VK_PW_REC_BYTES) {
            s_pw.full = 1;
            fprintf(stderr, "[vk-warm] the pipeline list is full (%u records): no more are recorded\n",
                    VK_PW_MAX_RECORDS);
        } else if (vk_pw_append(s_pw.fd, w)) {
            s_pw.full = 1;
            fprintf(stderr, "[vk-warm] could not append to %s (%s): recording stops\n",
                    s_pw.list_path, strerror(errno));
        } else
            s_pw.appended++;
    }
    pthread_mutex_unlock(&s_pw.mu);
}

#define VK_PW_MODULES 256

typedef struct {
    u32*      spv;
    char      log[1024];
    struct { u64 key; VkShaderModule mod; u64 used; } mod[VK_PW_MODULES];   /* the last ones made */
    u64       tick;
    vk_pw_set seen, failed;                  /* shaders made at least once / that cannot be */
    u32       shaders, translated, cached, bad;
    u32       unread;                        /* cache files that exist but could not be opened */
    VkRenderPass          rp[VK_ENG_RT_FORMATS][RSX_BE_MAX_COLOR_TARGETS + 1];
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout      layout[2];         /* 0 the guest programs' layout, 1 the split one */
} vk_pw_ctx;

static int vk_pw_quitting(void) { return __atomic_load_n(&s_pw.quit, __ATOMIC_ACQUIRE); }

/* Before every shader and every pipeline: in-game shader work first. 0 = quit. */
static int vk_pw_yield(void)
{
    while (!vk_pw_quitting() && vk_sa_busy()) {
        const struct timespec ts = { 0, 2000000 };
        nanosleep(&ts, NULL);
    }
    return !vk_pw_quitting();
}

static VkShaderModule vk_pw_module(vk_pw_ctx* c, u64 key, int stage)
{
    u32 victim = 0;
    u64 oldest = ~0ull;
    for (u32 i = 0; i < VK_PW_MODULES; i++) {
        if (!c->mod[i].mod) { if (oldest) { victim = i; oldest = 0; } continue; }
        if (c->mod[i].key == key) { c->mod[i].used = ++c->tick; return c->mod[i].mod; }
        if (c->mod[i].used < oldest) { oldest = c->mod[i].used; victim = i; }
    }
    if (vk_pw_set_has(&c->failed, key) || !vk_pw_yield()) return VK_NULL_HANDLE;
    u32 words = 0;
    int how = -1;
    const int rc = rsx_hlsl_to_spirv_from_cache_file(key, stage, c->spv, VK_SPV_WORDS, &words, &how,
                                                     c->log, sizeof c->log);
    if (rc || !words) {
        /* No file could be opened, yet it is there (the path as
         * rsx_shader_spirv.cpp's cache_path_for makes it): the walk is what
         * failed -- not this shader -- so no stamp at the end (and no entry in
         * `failed`: a later record may get it). */
        if (rc == -2) {
            char path[4200];
            struct stat sb;
            snprintf(path, sizeof path, "%s/%016llx.spv", s_pw.spv_dir, (unsigned long long)key);
            if (stat(path, &sb) == 0 && S_ISREG(sb.st_mode)) {
                if (c->unread++ < 8)
                    fprintf(stderr, "[vk-warm] %s exists but could not be opened\n", path);
                return VK_NULL_HANDLE;
            }
        }
        vk_pw_set_add(&c->failed, key);
        if (c->bad++ < 8)
            fprintf(stderr, "[vk-warm] %s shader %016llx: %s\n",
                    stage == RSX_SHADER_STAGE_VERTEX ? "vertex" : "fragment", (unsigned long long)key, c->log);
        return VK_NULL_HANDLE;
    }
    if (vk_pw_set_add(&c->seen, key) == 1) {
        c->shaders++;
        if (how == 2) c->translated++; else c->cached++;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = (size_t)words * 4u, .pCode = c->spv };
    VkShaderModule m = VK_NULL_HANDLE;
    if (pvkCreateShaderModule(s_vk.device, &ci, NULL, &m) != VK_SUCCESS) {
        vk_pw_set_add(&c->failed, key);
        c->bad++;
        return VK_NULL_HANDLE;
    }
    if (c->mod[victim].mod) pvkDestroyShaderModule(s_vk.device, c->mod[victim].mod, NULL);
    c->mod[victim].key = key;
    c->mod[victim].mod = m;
    c->mod[victim].used = ++c->tick;
    return m;
}

/* The thread's own render passes and layouts: identical create infos to the
 * engine's (vk_eng_make_render_pass, vk_guest_set_bindings,
 * vk_eng_split_bindings), so the engine's lazily made ones stay its own. */
static VkRenderPass vk_pw_render_pass(vk_pw_ctx* c, VkFormat cf, u32 n)
{
    const int fi = vk_eng_rt_index(cf);
    if (fi < 0 || n < 1 || n > RSX_BE_MAX_COLOR_TARGETS) return VK_NULL_HANDLE;
    if (!c->rp[fi][n]) vk_eng_make_render_pass(cf, n, &c->rp[fi][n]);
    return c->rp[fi][n];
}

static VkPipelineLayout vk_pw_layout(vk_pw_ctx* c, int split)
{
    if (c->layout[split]) return c->layout[split];
    VkDescriptorSetLayoutBinding b[VK_ENG_SPLIT_BINDINGS];
    u32 nb = 4;
    if (split) { vk_eng_split_bindings(b); nb = VK_ENG_SPLIT_BINDINGS; }
    else vk_guest_set_bindings(b);
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = nb, .pBindings = b };
    if (!c->set_layout[split] &&
        pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &c->set_layout[split]) != VK_SUCCESS) {
        c->set_layout[split] = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &c->set_layout[split] };
    if (pvkCreatePipelineLayout(s_vk.device, &plci, NULL, &c->layout[split]) != VK_SUCCESS)
        c->layout[split] = VK_NULL_HANDLE;
    return c->layout[split];
}

static void vk_pw_ctx_free(vk_pw_ctx* c)
{
    for (u32 i = 0; i < VK_PW_MODULES; i++)
        if (c->mod[i].mod) pvkDestroyShaderModule(s_vk.device, c->mod[i].mod, NULL);
    for (u32 f = 0; f < VK_ENG_RT_FORMATS; f++)
        for (u32 n = 0; n <= RSX_BE_MAX_COLOR_TARGETS; n++)
            if (c->rp[f][n]) pvkDestroyRenderPass(s_vk.device, c->rp[f][n], NULL);
    for (int k = 0; k < 2; k++) {
        if (c->layout[k]) pvkDestroyPipelineLayout(s_vk.device, c->layout[k], NULL);
        if (c->set_layout[k]) pvkDestroyDescriptorSetLayout(s_vk.device, c->set_layout[k], NULL);
    }
    vk_pw_set_free(&c->seen);
    vk_pw_set_free(&c->failed);
    free(c->spv);
    free(c);
}

/* One listed pipeline: its shaders, render pass and layout, then the build
 * (destroyed again: only the caches are the point). *cpu_ns: the build's
 * thread CPU time. VK_NULL_HANDLE when something failed or quit was asked. */
static u64 vk_pw_cpu_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}

static int vk_pw_build(vk_pw_ctx* c, const vk_pw_rec* r, u64* cpu_ns)
{
    *cpu_ns = 0;
    const VkShaderModule vs = vk_pw_module(c, r->vs_key, RSX_SHADER_STAGE_VERTEX);
    const VkShaderModule fs = vs ? vk_pw_module(c, r->fs_key, RSX_SHADER_STAGE_FRAGMENT) : VK_NULL_HANDLE;
    const VkRenderPass rp = vk_pw_render_pass(c, (VkFormat)r->rt_fmt, r->rt_count);
    const VkPipelineLayout lay = vk_pw_layout(c, r->cube_mask != 0);
    VkPipeline p = VK_NULL_HANDLE;
    if (vs && fs && rp && lay && vk_pw_yield()) {
        rsx_be_render_state rs;
        memcpy(&rs, r->rs, sizeof rs);
        const u64 t = vk_pw_cpu_ns();
        p = vk_eng_build_pipeline(vs, fs, &rs, r->nslots, r->stride, r->rt_count, r->topo,
                                  rp, lay, 1);
        *cpu_ns = vk_pw_cpu_ns() - t;
    }
    if (!p) return 0;
    pvkDestroyPipeline(s_vk.device, p, NULL);
    return 1;
}

/* Stamp unchanged: is Mesa's cache still warm for the list? Up to VK_PW_PROBES
 * records spread over it (from a ninth in: the first ones are what the game
 * builds itself right after start, and a pipeline it has built is in RADV's
 * memory cache), each build timed in thread CPU time, which a nice-19 thread
 * being preempted does not inflate. 1 cold (walk), 0 warm or undecided, -1 quit. */
#define VK_PW_PROBES  8u
#define VK_PW_COLD_NS 3000000ull

static int vk_pw_probe(vk_pw_ctx* c)
{
    const u32 n = s_pw.nlist < VK_PW_PROBES ? s_pw.nlist : VK_PW_PROBES;
    u32 built = 0, slow = 0;
    u64 worst = 0, sum = 0;
    for (u32 k = 0; k < n; k++) {
        if (vk_pw_quitting()) return -1;
        const u32 i = (u32)(((u64)s_pw.nlist * (k + 1u)) / (n + 1u));
        u64 ns = 0;
        const int ok = vk_pw_build(c, &s_pw.list[i], &ns);
        if (!ok) {
            if (vk_pw_quitting()) return -1;
            continue;
        }
        built++;
        sum += ns;
        if (ns > worst) worst = ns;
        if (ns > VK_PW_COLD_NS) slow++;
    }
    if (!built) {
        fprintf(stderr, "[vk-warm] stamp unchanged; none of the %u probed pipelines could be built\n", n);
        return 0;
    }
    /* A quarter or more (at least one): one slow outlier among warm ones is not eviction. */
    const int cold = slow > 0 && slow * 4u >= built;
    fprintf(stderr, "[vk-warm] stamp unchanged; %u of %u probed pipelines compiled (mean %.1f ms, worst %.1f ms "
                    "CPU)%s\n", slow, built, sum / 1e6 / built, worst / 1e6,
            cold ? ": Mesa's cache lost them, rebuilding the list" : ": Mesa's cache is warm");
    return cold;
}

static void* vk_pw_thread(void* arg)
{
    (void)arg;
    /* Below everything the game runs: on Linux a thread's id takes its own nice value. */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 19);
    vk_pw_ctx* c = (vk_pw_ctx*)calloc(1, sizeof *c);
    if (c) c->spv = (u32*)malloc(VK_SPV_WORDS * sizeof(u32));
    if (!c || !c->spv) {
        fprintf(stderr, "[vk-warm] out of memory: nothing rebuilt\n");
        if (c) free(c->spv);
        free(c);
        return NULL;
    }
    if (s_pw.probe && vk_pw_probe(c) != 1) {
        vk_pw_ctx_free(c);
        return NULL;
    }
    const u64 t0 = vk_now_ns();
    u64 last = t0;
    u32 done = 0, rebuilt = 0, failed = 0;
    for (u32 i = 0; i < s_pw.nlist && !vk_pw_quitting(); i++) {
        const u64 now = vk_now_ns();
        if (now - last >= 5000000000ull) {
            last = now;
            fprintf(stderr, "[vk-warm] %u of %u pipelines (%u shaders: %u translated, %u cached), "
                            "%u failed, %.0f s\n", done, s_pw.nlist, c->shaders, c->translated,
                    c->cached, failed, (now - t0) / 1e9);
        }
        u64 ns;
        const int ok = vk_pw_build(c, &s_pw.list[i], &ns);
        if (!ok && vk_pw_quitting()) break;      /* stopped in a wait: not a failure */
        done++;
        if (ok) rebuilt++;
        else failed++;
    }
    const double secs = (vk_now_ns() - t0) / 1e9;
    if (done == s_pw.nlist && !c->unread) {
        const int w = vk_pw_write_text(s_pw.stamp_path, s_pw.stamp_now);
        fprintf(stderr, "[vk-warm] rebuilt %u pipelines (%u shaders: %u translated, %u cached) in %.1f s, "
                        "%u failed%s\n", rebuilt, c->shaders, c->translated, c->cached, secs, failed,
                w ? "; the stamp could not be written" : "");
    } else if (done == s_pw.nlist)
        fprintf(stderr, "[vk-warm] rebuilt %u of %u pipelines in %.1f s, but %u shader cache files that exist "
                        "could not be opened: the stamp is left, the next launch walks again\n",
                rebuilt, s_pw.nlist, secs, c->unread);
    else
        fprintf(stderr, "[vk-warm] stopped after %u of %u pipelines (%u shaders: %u translated, %u cached) "
                        "in %.1f s; the rest next launch\n", done, s_pw.nlist, c->shaders, c->translated,
                c->cached, secs);
    vk_pw_ctx_free(c);
    return NULL;
}

/* The engine's init (render thread), after vk_sa_start. */
static void vk_pw_start(void)
{
    if (s_pw.on >= 0 || !s_g.on || !s_vk.device) return;
    s_pw.on = 0;
    const char* e = getenv("RSX_VK_PIPELINE_WARM");
    if (e && *e == '0') {
        fprintf(stderr, "[vk-warm] off (RSX_VK_PIPELINE_WARM=0): pipelines neither recorded nor rebuilt\n");
        return;
    }
    const int force = e && strcmp(e, "force") == 0;
    const char* dir = getenv("PS3RECOMP_SPIRV_CACHE");
    if (!dir || !*dir || !rsx_hlsl_to_spirv_available()) {
        fprintf(stderr, "[vk-warm] off: no PS3RECOMP_SPIRV_CACHE\n");
        return;
    }
    const size_t n = strlen(dir) + 48u;
    s_pw.list_path = (char*)malloc(n);
    s_pw.stamp_path = (char*)malloc(n);
    s_pw.spv_dir = strdup(dir);
    if (!s_pw.list_path || !s_pw.stamp_path || !s_pw.spv_dir) {
        free(s_pw.list_path); free(s_pw.stamp_path); free(s_pw.spv_dir);
        s_pw.list_path = s_pw.stamp_path = s_pw.spv_dir = NULL;
        return;
    }
    snprintf(s_pw.list_path, n, "%s/pipelines.bin", dir);
    /* One stamp per Mesa cache; the single one earlier builds wrote is gone. */
    vk_pw_mesa_cache(s_pw.mesa, sizeof s_pw.mesa);
    snprintf(s_pw.stamp_path, n, "%s/pipelines.%016llx.stamp", dir,
             (unsigned long long)vk_pw_fnv64(s_pw.mesa, strlen(s_pw.mesa)));
    {
        char legacy[4200];
        snprintf(legacy, sizeof legacy, "%s/pipelines.stamp", dir);
        (void)unlink(legacy);
    }
    pthread_mutex_init(&s_pw.mu, NULL);
    s_pw.on = 1;

    const u64 t0 = vk_now_ns();
    size_t len = 0;
    u8* buf = vk_pw_read_file(s_pw.list_path, (size_t)VK_PW_MAX_RECORDS * 2u * VK_PW_REC_BYTES, &len);
    vk_pw_parse_stats st;
    memset(&st, 0, sizeof st);
    u32 nrec = 0;
    vk_pw_rec* list = buf ? vk_pw_parse(buf, len, &s_pw.seen, VK_PW_MAX_RECORDS, &nrec, &st) : NULL;
    free(buf);
    if (st.skipped_bytes)
        fprintf(stderr, "[vk-warm] %u bytes of the list skipped (torn or older-format records)\n", st.skipped_bytes);
    /* Over a quarter of it unusable or repeated: compacted before anything is appended. */
    const size_t wasted = (size_t)st.skipped_bytes + (size_t)st.dups * VK_PW_REC_BYTES;
    if (wasted && wasted * 4u > len) {
        if (vk_pw_write_records(s_pw.list_path, list, nrec) == 0) {
            fprintf(stderr, "[vk-warm] list compacted: %zu -> %zu bytes\n", len, (size_t)nrec * VK_PW_REC_BYTES);
            len = (size_t)nrec * VK_PW_REC_BYTES;
        }
    }
    s_pw.fd = open(s_pw.list_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (s_pw.fd < 0) {
        s_pw.full = 1;
        fprintf(stderr, "[vk-warm] cannot open %s (%s): nothing recorded\n", s_pw.list_path, strerror(errno));
    } else if (len >= (size_t)VK_PW_MAX_RECORDS * VK_PW_REC_BYTES) {
        s_pw.full = 1;
        fprintf(stderr, "[vk-warm] the pipeline list is full: no more are recorded\n");
    }

    char tr[256];
    rsx_hlsl_to_spirv_stamp(tr, sizeof tr);   /* also makes rsx_shader_spirv's cache object (vk_pw_atexit) */
    /* What vk_eng_build_pipeline hands the driver besides a record: this
     * file's build (the translator's stamp does not move when only the
     * backend changed), the depth format, the enabled features, the MRT rule. */
    char builder[128];
    snprintf(builder, sizeof builder, "%s depth %d features %08x mrt %d", __DATE__ " " __TIME__,
             (int)s_vk.depth_format, s_vk.features_hash,
             vk_eng_mrt_mode());                 /* its static is set here, before the thread reads it */
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    vk_pw_stamp_text(s_pw.stamp_now, sizeof s_pw.stamp_now, tr, builder, p.driverVersion, p.vendorID,
                     p.deviceID, p.pipelineCacheUUID, s_pw.mesa);
    size_t sl = 0;
    char* old = (char*)vk_pw_read_file(s_pw.stamp_path, 2u * sizeof s_pw.stamp_now, &sl);
    const char* why = vk_pw_stamp_diff(old, s_pw.stamp_now, s_pw.why, sizeof s_pw.why);
    free(old);
    if (why && !strcmp(why, "no stamp yet")) why = "no stamp for this Mesa cache yet";
    if (!why && !force) {
        if (!nrec || !strcmp(s_pw.mesa, "off")) {
            fprintf(stderr, "[vk-warm] stamp unchanged, nothing to rebuild (%u pipelines listed, read in %.1f ms)\n",
                    nrec, (vk_now_ns() - t0) / 1e6);
            free(list);
            return;
        }
        s_pw.probe = 1;     /* the thread checks Mesa's cache, walks only if it lost them */
    }
    if (!why) why = force ? "RSX_VK_PIPELINE_WARM=force" : "";
    if (!nrec) {
        const int w = vk_pw_write_text(s_pw.stamp_path, s_pw.stamp_now);
        fprintf(stderr, "[vk-warm] stamp changed (%s), no pipelines listed yet%s\n", why,
                w ? "; the stamp could not be written" : "");
        free(list);
        return;
    }
    if (!s_pw.probe)
        fprintf(stderr, "[vk-warm] stamp changed (%s), rebuilding %u pipelines from the list\n", why, nrec);
    s_pw.list = list;
    s_pw.nlist = nrec;
    __atomic_store_n(&s_pw.quit, 0, __ATOMIC_RELEASE);
    /* exit() (how the game quits) must not leave the thread running while
     * static objects and the driver are torn down: registered now, after
     * rsx_shader_spirv's cache object and the device were made, the handler
     * runs before their destructors and atexit handlers. */
    static int atexit_on;
    if (!atexit_on) atexit_on = atexit(vk_pw_atexit) == 0;
    pthread_mutex_lock(&s_pw_stop_mu);
    const int started = pthread_create(&s_pw.thr, NULL, vk_pw_thread, NULL) == 0;
    if (started) {
        s_pw.thr_on = 1;
        pthread_setname_np(s_pw.thr, "rsx_vk_warm");
    }
    pthread_mutex_unlock(&s_pw_stop_mu);
    if (!started) {
        fprintf(stderr, "[vk-warm] no thread: nothing rebuilt\n");
        free(s_pw.list);
        s_pw.list = NULL;
        s_pw.nlist = 0;
    }
}

/* Under s_pw_stop_mu. */
static void vk_pw_stop_locked(void)
{
    if (s_pw.thr_on) {
        __atomic_store_n(&s_pw.quit, 1, __ATOMIC_RELEASE);
        pthread_join(s_pw.thr, NULL);
        s_pw.thr_on = 0;
    }
}

/* The engine's shutdown and the backend's (idempotent): before vk_sa_shutdown,
 * before anything of the device goes. */
static void vk_pw_shutdown(void)
{
    pthread_mutex_lock(&s_pw_stop_mu);
    vk_pw_stop_locked();
    free(s_pw.list);
    if (s_pw.on == 1) {
        if (s_pw.appended)
            fprintf(stderr, "[vk-warm] %u new pipelines recorded this session\n", s_pw.appended);
        if (s_pw.fd >= 0) close(s_pw.fd);
        vk_pw_set_free(&s_pw.seen);
        pthread_mutex_destroy(&s_pw.mu);
    }
    free(s_pw.list_path);
    free(s_pw.stamp_path);
    free(s_pw.spv_dir);
    memset(&s_pw, 0, sizeof s_pw);
    s_pw.on = -1;
    s_pw.fd = -1;
    pthread_mutex_unlock(&s_pw_stop_mu);
}

/* exit() without the backend's shutdown: stop the walk, nothing else (the
 * process is ending; the list and the device are left to it). */
static void vk_pw_atexit(void)
{
    pthread_mutex_lock(&s_pw_stop_mu);
    vk_pw_stop_locked();
    pthread_mutex_unlock(&s_pw_stop_mu);
}

/* Constants are kept in ordinary memory laid out like the shared UBO (vertex
 * at 0, pixel at ps_off) and copied to the GPU per draw: into the draw's ring
 * slice when batched, into the shared UBO otherwise (every such draw is waited
 * on, so overwriting it is safe). Writing them straight into the UBO meant a
 * batched draw read them back out of it, and that memory is host-coherent,
 * i.e. write-combined and uncached on most drivers. */
static u8* vk_eng_ucpu(void)
{
    if (!s_e2.ucpu && s_g.ubo.size) s_e2.ucpu = (u8*)calloc(1, (size_t)s_g.ubo.size);
    return s_e2.ucpu;
}
static void vk_eng_bind_vs_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.vs_bytes = 0; return; }
    const u32 cap = (u32)s_g.ps_off;
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 2u)) { VK_LOG("engine: VS constants truncated\n"); s_e2.warned |= 2u; } }
    memcpy(s_e2.ucpu, data, bytes);
    s_e2.vs_bytes = bytes;
}
static void vk_eng_bind_ps_constants(void* user, const void* data, u32 bytes)
{
    (void)user;
    if (!s_g.on || !data || !vk_eng_ucpu()) { s_e2.ps_bytes = 0; return; }
    const u32 cap = (u32)(s_g.ubo.size - s_g.ps_off);
    if (bytes > cap) { bytes = cap; if (!(s_e2.warned & 4u)) { VK_LOG("engine: PS constants truncated\n"); s_e2.warned |= 4u; } }
    memcpy(s_e2.ucpu + s_g.ps_off, data, bytes);
    s_e2.ps_bytes = bytes;
}
static void vk_eng_bind_textures(void* user, const u32* textures,
                                 const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user;
    for (u32 u = 0; u < RSX_BE_MAX_TEXTURES; u++) {
        const int on = (mask >> u) & 1u;
        s_e2.tex[u] = on ? textures[u] : 0;
        if (on && samplers) s_e2.samp[u] = samplers[u];
    }
    s_e2.tex_mask = mask;
}
static void vk_eng_bind_vertex_textures(void* user, const u32* textures,
                                        const rsx_be_sampler_desc* samplers, u32 mask)
{
    (void)user; (void)textures; (void)samplers;
    if (mask && !(s_e2.warned & 8u)) { VK_LOG("engine: vertex textures not supported yet\n"); s_e2.warned |= 8u; }
}
static void vk_eng_set_viewport(void* user, float x, float y, float w, float h)
{
    (void)user;
    s_e2.vp[0] = x; s_e2.vp[1] = y; s_e2.vp[2] = w; s_e2.vp[3] = h; s_e2.have_vp = 1;
}
static void vk_eng_set_scissor(void* user, u32 x, u32 y, u32 w, u32 h)
{
    (void)user;
    s_e2.sc[0] = x; s_e2.sc[1] = y; s_e2.sc[2] = w; s_e2.sc[3] = h; s_e2.have_sc = 1;
}
static void vk_eng_set_stencil_ref(void* user, u32 ref) { (void)user; s_e2.stencil_ref = ref; }

/* Vulkan wants the bounds inside [0, 1] without VK_EXT_depth_range_unrestricted;
 * a NaN clamps to the open end so a garbage register cannot reject a draw. */
static float vk_depth_bound(float v, float open)
{
    if (!(v == v)) return open;
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static void vk_eng_set_depth_bounds(void* user, float min, float max)
{
    (void)user;
    s_e2.depth_bounds[0] = vk_depth_bound(min, 0.0f);
    s_e2.depth_bounds[1] = vk_depth_bound(max, 1.0f);
}

static VkFramebuffer vk_eng_framebuffer(VkRenderPass rp, const u32* rt, u32 n, VkImageView dview,
                                        u32 dkey, u32 w, u32 h)
{
    u32 key[RSX_BE_MAX_COLOR_TARGETS + 1] = { 0 };
    for (u32 i = 0; i < n; i++) key[i] = rt[i];
    key[RSX_BE_MAX_COLOR_TARGETS] = dkey;
    for (u32 i = 0; i < s_e2.fb_count; i++)
        if (!memcmp(s_e2.fb[i].key, key, sizeof key)) return s_e2.fb[i].fb;
    if (s_e2.fb_count >= VK_ENG_FB_CACHE) vk_eng_drop_framebuffers();
    VkImageView views[RSX_BE_MAX_COLOR_TARGETS + 1];
    for (u32 i = 0; i < n; i++) views[i] = s_eobj[rt[i]].im.view;
    views[n] = dview;
    VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = rp, .attachmentCount = n + 1, .pAttachments = views,
                                    .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &fb) != VK_SUCCESS) return VK_NULL_HANDLE;
    memcpy(s_e2.fb[s_e2.fb_count].key, key, sizeof key);
    s_e2.fb[s_e2.fb_count++].fb = fb;
    return fb;
}

/* Depth when the draw names no zeta: one scratch image, grown as needed and
 * cleared to the far plane when (re)created. Key 0xFFFFFFFF in the cache. */
static VkImageView vk_eng_scratch_depth(u32 w, u32 h)
{
    if (s_e2.scratch_depth.view && s_e2.scratch_w >= w && s_e2.scratch_h >= h)
        return s_e2.scratch_depth.view;
    vk_eng_drop_framebuffers();
    vk_destroy_image(&s_e2.scratch_depth);
    if (vk_create_image(&s_e2.scratch_depth, s_vk.depth_format, w, h,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        s_vk.depth_aspect))
        return VK_NULL_HANDLE;
    const int rec = vk_rec_begin();
    if (rec < 0) return VK_NULL_HANDLE;
    vk_barrier_image(s_e2.scratch_depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange r = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_e2.scratch_depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &r);
    if (vk_rec_end(rec)) return VK_NULL_HANDLE;
    s_e2.scratch_w = w; s_e2.scratch_h = h;
    return s_e2.scratch_depth.view;
}

static int vk_eng_ensure_indices(VkDeviceSize bytes)
{
    if (s_e2.indices.buf && s_e2.indices.size >= bytes) return 0;
    VkDeviceSize size = s_e2.indices.size ? s_e2.indices.size : 64 * 1024;
    while (size < bytes) size *= 2;
    vk_destroy_buffer(&s_e2.indices);
    if (vk_create_host_buffer(&s_e2.indices, size, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return -1;
    return s_e2.indices.coherent ? 0 : -1;
}

/* rsx_be_sampler_desc is the registers decoded the D3D12 way; the wrap codes
 * stay the guest's 1..8, which vk_gcm_wrap already translates. */
static VkSampler vk_eng_sampler(const rsx_be_sampler_desc* d)
{
    u32 lo, hi;
    memcpy(&lo, &d->min_lod, 4); memcpy(&hi, &d->max_lod, 4);
    const u64 key = (u64)d->min_linear | ((u64)d->mag_linear << 1) | ((u64)d->mip_linear << 2)
                  | ((u64)d->mip_present << 3) | ((u64)(d->wrap_s & 0xF) << 4)
                  | ((u64)(d->wrap_t & 0xF) << 8) | ((u64)(d->wrap_r & 0xF) << 12)
                  | ((u64)(lo >> 16) << 16) | ((u64)(hi >> 16) << 32);
    for (u32 i = 0; i < s_esamp_count; i++) if (s_esamp[i].key == key) return s_esamp[i].s;
    if (s_esamp_count >= VK_ENG_SAMP_CACHE) return s_vk.sampler;
    float min_lod = d->min_lod, max_lod = d->mip_present ? d->max_lod : d->min_lod;
    if (max_lod < min_lod) max_lod = min_lod;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = d->mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = d->min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = d->mip_linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = vk_gcm_wrap(d->wrap_s), .addressModeV = vk_gcm_wrap(d->wrap_t),
        .addressModeW = vk_gcm_wrap(d->wrap_r),
        .minLod = min_lod, .maxLod = max_lod,
        .borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK };
    if (s_vk.aniso > 1.0f && d->min_linear && d->mip_present) {   /* PS3_ANISO, as Metal's rule */
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = s_vk.aniso;
    }
    VkSampler smp;
    if (pvkCreateSampler(s_vk.device, &sci, NULL, &smp) != VK_SUCCESS) return s_vk.sampler;
    s_esamp[s_esamp_count].key = key;
    s_esamp[s_esamp_count++].s = smp;
    return smp;
}

/* The view a bound engine handle samples through: an uploaded texture, a
 * colour target (bound directly when surface_view was not asked), or a view.
 * A unit gets a view of its own kind only -- a cube for a TextureCube unit, a
 * 2D one otherwise -- and NULL for anything else, which then samples the
 * dummy of the unit's kind. */
static VkImageView vk_eng_sample_view(u32 handle, int want_cube)
{
    if (!handle || handle >= VK_ENG_MAX_OBJ) return VK_NULL_HANDLE;
    const vk_eng_obj* o = &s_eobj[handle];
    if (o->kind != VK_ENG_TEXTURE && o->kind != VK_ENG_COLOR && o->kind != VK_ENG_VIEW)
        return VK_NULL_HANDLE;
    return ((int)o->cube == want_cube) ? o->im.view : VK_NULL_HANDLE;
}

/* What a cube unit with nothing bound samples: a 1x1 cube, magenta on every
 * face like the 2D dummy, made on first use. */
static VkImageView vk_eng_dummy_cube_view(void)
{
    if (!vk_eng_get(s_e2.dummy_cube, VK_ENG_TEXTURE)) {
        static const u8 magenta[4] = { 0xFF, 0x00, 0xFF, 0xFF };
        s_e2.dummy_cube = vk_eng_texture_create(NULL, RSX_BE_FMT_R8G8B8A8, 1, 1, 1, 6,
                                                0xAAE4u, 0x85u);
        if (!s_e2.dummy_cube) return VK_NULL_HANDLE;
        for (u32 f = 0; f < 6; f++)
            vk_eng_texture_upload(NULL, s_e2.dummy_cube, f, 0, 1, 1, magenta, 4, 1);
    }
    return s_eobj[s_e2.dummy_cube].im.view;
}

/* ---------------------------------------------------------------------------
 * Draw batching (VK_DRAW_BATCH=1)
 *
 * Every vk_eng_draw used to submit its own command buffer and wait on a
 * fence, because the vertex, index and uniform buffers and the descriptor set
 * are single objects rewritten per draw. In God of War: Ascension's first level
 * that was 54,759 draws in 20 s at ~168 us each: the FIFO walker spent 46% of
 * its time blocked on the GPU, the RSX ring drained one draw at a time and the
 * SPU geometry jobs waited for ring space. Batched, a draw takes slices of
 * three ring buffers and a descriptor set from a pool, records into the open
 * command buffer, and only s_eb_pending grows. vk_eng_flush() submits without
 * waiting; the rings and the pool belong to the submission slot
 * (VK_INFLIGHT, vk_submit_slot) and are reset when that slot's fence has
 * signalled. Clears, target and texture creation, snapshots and uploads join
 * the open batch too (vk_rec_begin); readbacks join it and then wait. Between
 * batched commands a full memory barrier keeps render-to-texture ordering,
 * and upload-after-sample ordering (texture_upload_ordered), without tracking.
 * VK_DRAW_BATCH_MAX (default 512) caps the draws per submission.
 * -------------------------------------------------------------------------*/
/* Per submission slot: with more than one slot each ring is half the old
 * single ring's size (a full one just flushes, which no longer waits). */
#define VK_EB_VB_BYTES   (s_nslots > 1 ? (32u << 20) : (64u << 20))
#define VK_EB_IB_BYTES   (s_nslots > 1 ? ( 8u << 20) : (16u << 20))
#define VK_EB_UB_BYTES   (s_nslots > 1 ? (16u << 20) : (32u << 20))
#define VK_EB_SB_BYTES   (s_nslots > 1 ? (32u << 20) : (64u << 20))   /* texture upload staging */
#define VK_EB_MAX_SETS   1024u
_Static_assert(VK_OCC_Q >= VK_EB_MAX_SETS, "a batch's draws must fit a slot's query pool");

typedef struct vk_eb_ring {
    vk_buffer        vb, ib, ub, sb;
    VkDeviceSize     vb_head, ib_head, ub_head, sb_head;
    VkDescriptorPool pool;
    u32              sets;
} vk_eb_ring;

static struct {
    int              on;            /* -1 undecided, 0 off, 1 on */
    u32              max_draws;
    vk_eb_ring       r[VK_SLOTS_MAX];   /* one per submission slot */
    VkDeviceSize     ub_align;
    unsigned long long draws, flushes;
} s_eb = { .on = -1 };
#define EB (s_eb.r[s_cur])              /* the rings the open batch takes slices of */

static int vk_eb_on(void)
{
    if (s_eb.on >= 0) return s_eb.on;
    const char* e = getenv("VK_DRAW_BATCH");
    s_eb.on = 0;
    if (!e || *e != '1' || !s_g.on) return 0;
    const char* m = getenv("VK_DRAW_BATCH_MAX");
    s_eb.max_draws = m && atoi(m) > 0 ? (u32)atoi(m) : 512u;
    if (s_eb.max_draws > VK_EB_MAX_SETS) s_eb.max_draws = VK_EB_MAX_SETS;
    VkPhysicalDeviceProperties p;
    pvkGetPhysicalDeviceProperties(s_vk.phys, &p);
    s_eb.ub_align = p.limits.minUniformBufferOffsetAlignment ? p.limits.minUniformBufferOffsetAlignment : 256;
    VkDescriptorPoolSize ps[3] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
        { VK_DESCRIPTOR_TYPE_SAMPLER, RSX_MAX_TEXTURES * VK_EB_MAX_SETS },
    };
    VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                       .maxSets = VK_EB_MAX_SETS, .poolSizeCount = 3, .pPoolSizes = ps };
    for (u32 k = 0; k < s_nslots; k++) {
        vk_eb_ring* R = &s_eb.r[k];
        if (vk_create_host_buffer(&R->vb, VK_EB_VB_BYTES, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) || !R->vb.coherent ||
            vk_create_host_buffer(&R->ib, VK_EB_IB_BYTES, VK_BUFFER_USAGE_INDEX_BUFFER_BIT) || !R->ib.coherent ||
            vk_create_host_buffer(&R->ub, VK_EB_UB_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) || !R->ub.coherent ||
            vk_create_host_buffer(&R->sb, VK_EB_SB_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT) || !R->sb.coherent ||
            pvkCreateDescriptorPool(s_vk.device, &pci, NULL, &R->pool) != VK_SUCCESS) {
            VK_LOG("draw batching: no host-coherent ring memory, staying off\n");
            return 0;
        }
    }
    VK_LOG("draw batching: on (up to %u draws per submission, %u in flight)\n", s_eb.max_draws, s_nslots);
    s_eb.on = 1;
    return 1;
}

/* The rings and the pool live until the engine shuts down; a later vk_eb_on
 * decides again. Also frees what a failed vk_eb_on had already created. */
static void vk_eb_release(void)
{
    if (s_eb_pending) vk_eng_flush();
    vk_wait_all();
    for (u32 k = 0; k < VK_SLOTS_MAX; k++) {
        vk_eb_ring* R = &s_eb.r[k];
        vk_destroy_buffer(&R->vb);
        vk_destroy_buffer(&R->ib);
        vk_destroy_buffer(&R->ub);
        vk_destroy_buffer(&R->sb);
        if (R->pool) pvkDestroyDescriptorPool(s_vk.device, R->pool, NULL);
    }
    memset(&s_eb, 0, sizeof s_eb);
    s_eb.on = -1;
}

static int vk_eb_active(void) { return s_eb.on == 1; }
static u32 vk_eb_max(void) { return s_eb.max_draws; }
static void vk_eb_recorded(void) { if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush(); }

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align);

/* A texture upload as one more batched operation: rows staged in the ring, the
 * copy recorded behind a full memory barrier (earlier draws of the batch may
 * still sample the old texels) and followed by one on the image (later draws
 * sample the new ones). Each used to allocate a host buffer and wait on its own
 * submission, ~3000 times in 20 s of God of War: Ascension's first level. */
static int vk_eb_upload(VkImage img, VkBufferImageCopy* region, const void* src, size_t tight,
                        u32 rows, u32 row_bytes)
{
    if (!vk_eb_active()) return -2;
    const VkDeviceSize bytes = (VkDeviceSize)tight * rows;
    if (!bytes || bytes > VK_EB_SB_BYTES) return -2;
    VkDeviceSize off = vk_eb_take(&EB.sb_head, VK_EB_SB_BYTES, bytes, 16u);
    if (off == (VkDeviceSize)-1) {
        vk_eng_flush();
        off = vk_eb_take(&EB.sb_head, VK_EB_SB_BYTES, bytes, 16u);
        if (off == (VkDeviceSize)-1) return -2;
    }
    for (u32 y = 0; y < rows; y++)
        memcpy((u8*)EB.sb.ptr + off + (size_t)y * tight, (const u8*)src + (size_t)y * row_bytes, tight);
    if (!s_eb_pending && vk_begin()) return -1;
    vk_cmd_after_everything(s_vk.cmd);
    region->bufferOffset = off;
    pvkCmdCopyBufferToImage(s_vk.cmd, EB.sb.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, region);
    vk_barrier_image(img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
    return 0;
}

/* Submit the open batch without waiting (vk_submit_slot); the slot's rings
 * and pool come back when its fence has signalled (vk_eb_reset). */
static void vk_eng_flush(void)
{
    if (!s_eb_pending) return;
    vk_submit_slot(0, VK_NULL_HANDLE, VK_NULL_HANDLE, NULL);
    if ((++s_eb.flushes & 0x3FFFu) == 0)
        VK_LOG("draw batching: %llu draws in %llu submissions\n", s_eb.draws, s_eb.flushes);
}

static void vk_eb_reset(u32 slot)
{
    vk_eb_ring* R = &s_eb.r[slot];
    R->vb_head = R->ib_head = R->ub_head = R->sb_head = 0;
    if (R->sets) { pvkResetDescriptorPool(s_vk.device, R->pool, 0); R->sets = 0; }
}

static VkDeviceSize vk_eb_take(VkDeviceSize* head, VkDeviceSize cap, VkDeviceSize bytes, VkDeviceSize align)
{
    const VkDeviceSize at = (*head + align - 1u) / align * align;
    if (at + bytes > cap) return (VkDeviceSize)-1;
    *head = at + bytes;
    return at;
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off);

/* Fill the set the bound pipeline uses: the shared one (sixteen textures in
 * one binding), or for a pipeline with cube units the split one (one binding
 * per unit). Returns the set, or VK_NULL_HANDLE. */
static VkDescriptorSet vk_eng_write_descriptors(const vk_eng_pipe* P)
{
    const VkDescriptorSet set = P->cube_mask ? s_e2.split_set : s_g.set;
    return vk_eng_write_descriptors_to(P, set, s_g.ubo.buf, 0, s_g.ps_off);
}

static VkDescriptorSet vk_eng_write_descriptors_to(const vk_eng_pipe* P, VkDescriptorSet set,
                                                   VkBuffer ubo, VkDeviceSize vs_off, VkDeviceSize ps_off)
{
    const int split = P->cube_mask != 0;
    if (!set) return VK_NULL_HANDLE;
    const VkImageView dummy_cube = split ? vk_eng_dummy_cube_view() : VK_NULL_HANDLE;
    if (split && !dummy_cube) return VK_NULL_HANDLE;
    VkDescriptorBufferInfo bi[2] = {
        { ubo, vs_off, s_e2.vs_bytes ? s_e2.vs_bytes : 16u },
        { ubo, ps_off, s_e2.ps_bytes ? s_e2.ps_bytes : 16u },
    };
    VkDescriptorImageInfo ii[RSX_MAX_TEXTURES], si[RSX_MAX_TEXTURES];
    for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) {
        const int cube = (P->cube_mask >> u) & 1u;
        VkImageView v = ((s_e2.tex_mask >> u) & 1u) ? vk_eng_sample_view(s_e2.tex[u], cube)
                                                     : VK_NULL_HANDLE;
        VkSampler smp = v ? vk_eng_sampler(&s_e2.samp[u]) : s_vk.sampler;
        ii[u] = (VkDescriptorImageInfo){ VK_NULL_HANDLE,
                                         v ? v : (cube ? dummy_cube : s_vk.dummy.view),
                                         VK_IMAGE_LAYOUT_GENERAL };
        si[u] = (VkDescriptorImageInfo){ smp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[3 + RSX_MAX_TEXTURES];
    u32 n = 0;
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_VPCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_PSCONST_BINDING, .descriptorCount = 1,
          .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[1] };
    w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
          .dstBinding = RSX_SPIRV_SAMPLER_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
          .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = si };
    if (split) {
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++)
            w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                  .dstSet = set, .dstBinding = RSX_SPIRV_TEXTURE_BINDING + u, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[u] };
    } else {
        w[n++] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
              .dstBinding = RSX_SPIRV_TEXTURE_BINDING, .descriptorCount = RSX_MAX_TEXTURES,
              .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii };
    }
    pvkUpdateDescriptorSets(s_vk.device, n, w, 0, NULL);
    return set;
}

/* ---- depth_as_color --------------------------------------------------------
 * A depth target read through a colour texture format (Demon's Souls samples
 * its 1280x720 Z24S8 zeta as A8R8G8B8 every frame): without this hook the
 * engine read the depth back -- a wait for the GPU in the middle of the frame
 * -- converted it on the CPU into guest memory and uploaded it again as a
 * texture. Here a full-screen pass (vulkan/rsx_vk_depth_color.frag, Metal's
 * eng_depth_argb_fs / eng_depth_d16_fs) writes the same bytes into an RGBA8 or
 * R16 image, recorded into the open batch: no wait, no CPU pass. Only with
 * batching on (the set comes from the batch's pool), and only when the depth
 * format can be sampled. PS3RECOMP_RSX_DEPTH_VIA_GUEST=1 (the engine's switch)
 * still forces the old way. */
#define VK_DC_POOL 4
static struct {
    int                   tried, ok;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout      layout;
    VkShaderModule        vs, fs;
    VkRenderPass          rp[2];          /* [0] RGBA8, [1] R16 */
    VkPipeline            pipe[2];
    struct { vk_image im; VkFramebuffer fb; VkFormat fmt; u32 w, h; } pool[VK_DC_POOL];
    u32                   pool_n;
} s_dc;
static const VkFormat s_dc_fmt[2] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16_UNORM };

static int vk_dc_init(void)
{
    if (s_dc.tried) return s_dc.ok ? 0 : -1;
    s_dc.tried = 1;
    if (!vk_depth_sampled_ok()) { VK_LOG("depth_as_color: the depth format cannot be sampled, off\n"); return -1; }
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER,       1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                            .bindingCount = 2, .pBindings = b };
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 };
    if (pvkCreateDescriptorSetLayout(s_vk.device, &lci, NULL, &s_dc.set_layout) != VK_SUCCESS) return -1;
    VkPipelineLayoutCreateInfo pli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                       .setLayoutCount = 1, .pSetLayouts = &s_dc.set_layout,
                                       .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    if (pvkCreatePipelineLayout(s_vk.device, &pli, NULL, &s_dc.layout) != VK_SUCCESS ||
        vk_create_shader(rsx_vk_depth_color_vert_spv, sizeof rsx_vk_depth_color_vert_spv, &s_dc.vs) ||
        vk_create_shader(rsx_vk_depth_color_frag_spv, sizeof rsx_vk_depth_color_frag_spv, &s_dc.fs))
        return -1;
    for (int k = 0; k < 2; k++) {
        VkFormatProperties fp;
        pvkGetPhysicalDeviceFormatProperties(s_vk.phys, s_dc_fmt[k], &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
            !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            continue;                                   /* that format reports 0 */
        VkAttachmentDescription att = {
            .format = s_dc_fmt[k], .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL };
        VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_GENERAL };
        VkSubpassDescription sub = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                                     .colorAttachmentCount = 1, .pColorAttachments = &cref };
        VkRenderPassCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                                       .attachmentCount = 1, .pAttachments = &att,
                                       .subpassCount = 1, .pSubpasses = &sub };
        if (pvkCreateRenderPass(s_vk.device, &rci, NULL, &s_dc.rp[k]) != VK_SUCCESS) { s_dc.rp[k] = VK_NULL_HANDLE; continue; }
        VkPipelineShaderStageCreateInfo st[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = s_dc.vs, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = s_dc.fs, .pName = "main" },
        };
        VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                 .viewportCount = 1, .scissorCount = 1 };
        VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
        VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                    .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xF };
        VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                   .attachmentCount = 1, .pAttachments = &cba };
        const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                .dynamicStateCount = 2, .pDynamicStates = dyn };
        VkGraphicsPipelineCreateInfo gci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
            .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
            .pDynamicState = &ds, .layout = s_dc.layout, .renderPass = s_dc.rp[k], .subpass = 0 };
        if (pvkCreateGraphicsPipelines(s_vk.device, s_pc.cache, 1, &gci, NULL, &s_dc.pipe[k]) != VK_SUCCESS)
            s_dc.pipe[k] = VK_NULL_HANDLE;
    }
    s_dc.ok = s_dc.pipe[0] || s_dc.pipe[1];
    VK_LOG("depth_as_color: %s\n", s_dc.ok ? "on" : "no pipeline, off");
    return s_dc.ok ? 0 : -1;
}

static void vk_dc_recycle(vk_eng_obj* o)
{
    if (s_dc.pool_n < VK_DC_POOL && o->im.img && o->fb) {
        s_dc.pool[s_dc.pool_n].im = o->im;
        s_dc.pool[s_dc.pool_n].fb = o->fb;
        s_dc.pool[s_dc.pool_n].fmt = o->fmt;
        s_dc.pool[s_dc.pool_n].w = o->w;
        s_dc.pool[s_dc.pool_n].h = o->h;
        s_dc.pool_n++;
        return;
    }
    if (o->fb) vk_defer_destroy(VK_GB_FRAMEBUFFER, VK_H(o->fb));
    vk_destroy_image(&o->im);
}

static void vk_dc_shutdown(void)
{
    for (u32 i = 0; i < s_dc.pool_n; i++) {
        vk_defer_destroy(VK_GB_FRAMEBUFFER, VK_H(s_dc.pool[i].fb));
        vk_destroy_image(&s_dc.pool[i].im);
    }
    for (int k = 0; k < 2; k++) {
        if (s_dc.pipe[k]) vk_defer_destroy(VK_GB_PIPELINE, VK_H(s_dc.pipe[k]));
        if (s_dc.rp[k]) pvkDestroyRenderPass(s_vk.device, s_dc.rp[k], NULL);
    }
    if (s_dc.vs) pvkDestroyShaderModule(s_vk.device, s_dc.vs, NULL);
    if (s_dc.fs) pvkDestroyShaderModule(s_vk.device, s_dc.fs, NULL);
    if (s_dc.layout) pvkDestroyPipelineLayout(s_vk.device, s_dc.layout, NULL);
    if (s_dc.set_layout) pvkDestroyDescriptorSetLayout(s_vk.device, s_dc.set_layout, NULL);
    memset(&s_dc, 0, sizeof s_dc);
}

static u32 vk_eng_depth_as_color(void* user, u32 depth, u32 w, u32 h, u32 rsx_fmt)
{
    (void)user;
    vk_eng_obj* z = vk_eng_get(depth, VK_ENG_DEPTH);
    const int k = rsx_fmt == RSX_TEX_FMT_A8R8G8B8 ? 0 : rsx_fmt == RSX_TEX_FMT_DEPTH16 ? 1 : -1;
    if (k < 0 || !z || !w || !h || w > z->w || h > z->h || !vk_eb_active() || vk_dc_init() || !s_dc.pipe[k])
        return 0;
    if (!z->dview) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = z->im.img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = s_vk.depth_format,
            .subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
        if (pvkCreateImageView(s_vk.device, &vci, NULL, &z->dview) != VK_SUCCESS) { z->dview = VK_NULL_HANDLE; return 0; }
    }
    const VkFormat f = s_dc_fmt[k];
    const u32 hd = vk_eng_alloc();
    if (!hd) return 0;
    vk_eng_obj* o = &s_eobj[hd];
    int fresh = 1;
    for (u32 i = 0; i < s_dc.pool_n; i++)
        if (s_dc.pool[i].fmt == f && s_dc.pool[i].w == w && s_dc.pool[i].h == h) {
            o->im = s_dc.pool[i].im; o->fb = s_dc.pool[i].fb;
            s_dc.pool[i] = s_dc.pool[--s_dc.pool_n];
            fresh = 0;
            break;
        }
    if (fresh) {
        if (vk_create_image(&o->im, f, w, h,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            vk_destroy_image(&o->im); memset(o, 0, sizeof *o); return 0;
        }
        VkFramebufferCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                        .renderPass = s_dc.rp[k], .attachmentCount = 1,
                                        .pAttachments = &o->im.view, .width = w, .height = h, .layers = 1 };
        if (pvkCreateFramebuffer(s_vk.device, &fci, NULL, &o->fb) != VK_SUCCESS) {
            vk_destroy_image(&o->im); memset(o, 0, sizeof *o); return 0;
        }
    }
    o->kind = VK_ENG_COLOR; o->conv = 1; o->fmt = f; o->bpp = k ? 2u : 4u; o->w = w; o->h = h;

    if (EB.sets >= VK_EB_MAX_SETS) vk_eng_flush();       /* before recording: a set of its own */
    if (vk_rec_begin() != 1) { vk_eng_release(NULL, hd); return 0; }
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = EB.pool, .descriptorSetCount = 1,
                                        .pSetLayouts = &s_dc.set_layout };
    if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) != VK_SUCCESS) {
        vk_eb_recorded(); vk_eng_release(NULL, hd); return 0;
    }
    EB.sets++;
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, z->dview, VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo si = { s_vk.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &si },
    };
    pvkUpdateDescriptorSets(s_vk.device, 2, wr, 0, NULL);
    VkCommandBuffer cb = s_vk.cmd;
    if (fresh) vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                  .renderPass = s_dc.rp[k], .framebuffer = o->fb,
                                  .renderArea = { { 0, 0 }, { w, h } } };
    pvkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    pvkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_dc.pipe[k]);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    pvkCmdSetViewport(cb, 0, 1, &vp);
    pvkCmdSetScissor(cb, 0, 1, &sc);
    pvkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_dc.layout, 0, 1, &set, 0, NULL);
    const u32 mode = (u32)k;
    pvkCmdPushConstants(cb, s_dc.layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &mode);
    pvkCmdDraw(cb, 3, 1, 0, 0);
    pvkCmdEndRenderPass(cb);
    /* The result, made visible to whatever samples it next. */
    vk_barrier_image(o->im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
    vk_rec_end(1);
    return hd;
}

/* geom: the vertices and indices are already in s_geom at g_vb / g_ib (the vertex cache). */
static void vk_eng_draw_x(rsx_topology topology, const void* vertices, u32 vertex_count,
                          u32 stride, const u32* indices, u32 index_count,
                          int geom, u32 g_vb, u32 g_ib)
{
    if (!s_e2.pipeline || (!geom && !vertices) || !vertex_count || !stride) return;
    if (topology < RSX_TOPOLOGY_POINTS || topology > RSX_TOPOLOGY_TRIANGLE_STRIP) return;
    vk_eng_pipe* P = &s_epipe[s_e2.pipeline - 1];
    if (!P->used || stride != P->stride) return;
    if (P->job || P->failed) return;      /* shaders not built (pipeline_ready decides first) */

    /* Targets: every member of a set is target A's size (engine contract). */
    const u32 n = s_eng_bound.nrt;
    if (n < 1 || n != P->rt_count) {
        if (!(s_e2.warned & 16u)) { VK_LOG("engine: draw with %u colour targets for a %u-target pipeline skipped\n", n, P->rt_count); s_e2.warned |= 16u; }
        return;
    }
    vk_eng_obj* rt0 = vk_eng_get(s_eng_bound.rt[0], VK_ENG_COLOR);
    if (!rt0) return;
    for (u32 i = 1; i < n; i++)
        if (!vk_eng_get(s_eng_bound.rt[i], VK_ENG_COLOR)) return;
    if (rt0->fmt != P->rt_fmt) {
        if (!(s_e2.warned & 32u)) { VK_LOG("engine: draw into colour format %d with a pipeline built for %d skipped\n", (int)rt0->fmt, (int)P->rt_fmt); s_e2.warned |= 32u; }
        return;
    }
    const u32 w = rt0->w, h = rt0->h;
    vk_eng_obj* zo = vk_eng_get(s_eng_bound.depth, VK_ENG_DEPTH);
    VkImageView dview = (zo && zo->w >= w && zo->h >= h) ? zo->im.view : vk_eng_scratch_depth(w, h);
    if (!dview) return;
    const u32 dkey = (zo && dview == zo->im.view) ? s_eng_bound.depth : 0xFFFFFFFFu;

    VkPipeline pipe = vk_eng_variant(P, (u32)topology - 1u);
    VkRenderPass rp = vk_eng_render_pass(P->rt_fmt, n);
    VkFramebuffer fb = vk_eng_framebuffer(rp, s_eng_bound.rt, n, dview, dkey, w, h);
    if (!pipe || !rp || !fb) return;

    const int has_idx = index_count && (geom || indices);
    /* What has to be copied into the rings: nothing for a geometry-buffer draw. */
    const VkDeviceSize vbytes = geom ? 0 : (VkDeviceSize)vertex_count * stride;
    const VkDeviceSize ibytes = (!geom && has_idx) ? (VkDeviceSize)index_count * 4u : 0;
    VkBuffer vbuf = s_vk.vertices.buf, ibuf = s_e2.indices.buf;
    VkDeviceSize voff = 0, ioff = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
    const u32 vsb = s_e2.vs_bytes ? s_e2.vs_bytes : 16u, psb = s_e2.ps_bytes ? s_e2.ps_bytes : 16u;
    int batched = vk_eb_on() && vbytes <= VK_EB_VB_BYTES && ibytes <= VK_EB_IB_BYTES;
    if (batched && P->cube_mask && !vk_eng_dummy_cube_view()) return;   /* may flush: before any slice */
    if (batched) {
        /* Slices of the rings and a set from the pool; a full one flushes the
         * batch (which empties them all) and the draw takes its slices again. */
        for (int tries = 0; tries < 2; tries++) {
            VkDeviceSize vh = EB.vb_head, ih = EB.ib_head, uh = EB.ub_head;
            voff = vbytes ? vk_eb_take(&vh, VK_EB_VB_BYTES, vbytes, 16u) : 0;
            ioff = ibytes ? vk_eb_take(&ih, VK_EB_IB_BYTES, ibytes, 16u) : 0;
            const VkDeviceSize uvs = vk_eb_take(&uh, VK_EB_UB_BYTES, vsb, s_eb.ub_align);
            const VkDeviceSize ups = uvs == (VkDeviceSize)-1 ? uvs : vk_eb_take(&uh, VK_EB_UB_BYTES, psb, s_eb.ub_align);
            if (voff != (VkDeviceSize)-1 && ioff != (VkDeviceSize)-1 && ups != (VkDeviceSize)-1 &&
                EB.sets < VK_EB_MAX_SETS) {
                VkDescriptorSetLayout lay = P->cube_mask ? s_e2.split_layout : s_g.set_layout;
                VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                    .descriptorPool = EB.pool, .descriptorSetCount = 1,
                                                    .pSetLayouts = &lay };
                if (pvkAllocateDescriptorSets(s_vk.device, &dai, &set) == VK_SUCCESS) {
                    EB.sets++;
                    EB.vb_head = vh; EB.ib_head = ih; EB.ub_head = uh;
                    memcpy((u8*)EB.ub.ptr + uvs, vk_eng_ucpu(), vsb);
                    memcpy((u8*)EB.ub.ptr + ups, vk_eng_ucpu() + s_g.ps_off, psb);
                    if (!vk_eng_write_descriptors_to(P, set, EB.ub.buf, uvs, ups)) return;
                    break;
                }
                set = VK_NULL_HANDLE;
            }
            if (tries || !s_eb_pending) { batched = 0; break; }
            vk_eng_flush();
        }
        if (batched && !set) batched = 0;
    }
    /* Still inside this framebuffer's pass from the last draw (VK_RP_MERGE):
     * nothing else has been recorded since, so it simply continues. */
    const int merge_on = batched && vk_rp_merge_on();
    const int merged = merge_on && s_eb_pending && s_rp.open && s_rp.rp == rp && s_rp.fb == fb &&
                       s_rp.w == w && s_rp.h == h;
    if (batched) {
        if (vbytes) memcpy((u8*)EB.vb.ptr + voff, vertices, (size_t)vbytes);
        if (ibytes) memcpy((u8*)EB.ib.ptr + ioff, indices, (size_t)ibytes);
        vbuf = EB.vb.buf; ibuf = EB.ib.buf;
        if (!s_eb_pending && vk_begin()) return;
        /* Earlier draws of this batch may have rendered what this one samples
         * or blends over: order it after all of them. */
        if (!merged) vk_cmd_after_everything(s_vk.cmd);
    } else {
        if (s_eb_pending) vk_eng_flush();
        if (vbytes) {
            if (vk_ensure_vertex_buffer(vbytes)) return;
            memcpy(s_vk.vertices.ptr, vertices, (size_t)vbytes);
        }
        if (ibytes) {
            if (vk_eng_ensure_indices(ibytes)) return;
            memcpy(s_e2.indices.ptr, indices, (size_t)ibytes);
        }
        vbuf = s_vk.vertices.buf; ibuf = s_e2.indices.buf; voff = ioff = 0;
        if (!vk_eng_ucpu()) return;
        memcpy(s_g.ubo.ptr, s_e2.ucpu, vsb);
        memcpy((u8*)s_g.ubo.ptr + s_g.ps_off, s_e2.ucpu + s_g.ps_off, psb);
        set = vk_eng_write_descriptors(P);
        if (!set) return;
        if (vk_begin()) return;
    }
    /* Everything submitted before is ordered before this (vk_begin's or the
     * batch's full barrier); this orders memory for the surfaces it touches. */
    if (!merged) {
        for (u32 i = 0; i < n; i++)
            vk_barrier_image(s_eobj[s_eng_bound.rt[i]].im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        VkRenderPassBeginInfo rbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                      .renderPass = rp, .framebuffer = fb,
                                      .renderArea = { { 0, 0 }, { w, h } } };
        pvkCmdBeginRenderPass(s_vk.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        if (merge_on) { s_rp.rp = rp; s_rp.fb = fb; s_rp.w = w; s_rp.h = h; s_rp.open = 1; }
    }
    pvkCmdBindPipeline(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    if (s_e2.have_vp && s_e2.vp[2] > 0.0f && s_e2.vp[3] > 0.0f) {
        vp.x = s_e2.vp[0]; vp.y = s_e2.vp[1]; vp.width = s_e2.vp[2]; vp.height = s_e2.vp[3];
    }
    VkRect2D sc = { { 0, 0 }, { w, h } };
    if (s_e2.have_sc) {                       /* clamped: Vulkan rejects negative or over-size */
        u32 x0 = s_e2.sc[0] < w ? s_e2.sc[0] : w, y0 = s_e2.sc[1] < h ? s_e2.sc[1] : h;
        u32 x1 = s_e2.sc[0] + s_e2.sc[2], y1 = s_e2.sc[1] + s_e2.sc[3];
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        sc.offset.x = (int32_t)x0; sc.offset.y = (int32_t)y0;
        sc.extent.width = x1 > x0 ? x1 - x0 : 0; sc.extent.height = y1 > y0 ? y1 - y0 : 0;
    }
    pvkCmdSetViewport(s_vk.cmd, 0, 1, &vp);
    pvkCmdSetScissor(s_vk.cmd, 0, 1, &sc);
    pvkCmdSetStencilReference(s_vk.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s_e2.stencil_ref & 0xFFu);
    if (s_vk.depth_bounds_ok)
        pvkCmdSetDepthBounds(s_vk.cmd, s_e2.depth_bounds[0], s_e2.depth_bounds[1]);
    pvkCmdBindDescriptorSets(s_vk.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                             P->cube_mask ? s_e2.split_pipe_layout : s_g.pipe_layout,
                             0, 1, &set, 0, NULL);
    if (geom) { vbuf = ibuf = s_geom.buf; voff = g_vb; ioff = g_ib; }
    pvkCmdBindVertexBuffers(s_vk.cmd, 0, 1, &vbuf, &voff);
    if (has_idx) pvkCmdBindIndexBuffer(s_vk.cmd, ibuf, ioff, VK_INDEX_TYPE_UINT32);
    const u32 occ_q = vk_occ_begin();                /* ZPASS counting: this draw's query */
    if (has_idx) pvkCmdDrawIndexed(s_vk.cmd, index_count, 1, 0, 0, 0);
    else         pvkCmdDraw(s_vk.cmd, vertex_count, 1, 0, 0);
    vk_occ_end(occ_q);
    if (!merge_on) pvkCmdEndRenderPass(s_vk.cmd);    /* else left open for the next draw */
    if (!batched) { vk_submit_and_wait(); return; }
    s_eb.draws++;
    if (++s_eb_pending >= s_eb.max_draws) vk_eng_flush();
}

static void vk_eng_draw(void* user, rsx_topology topology, const void* vertices, u32 vertex_count,
                        u32 stride, const u32* indices, u32 index_count)
{
    (void)user;
    vk_eng_draw_x(topology, vertices, vertex_count, stride, indices, index_count, 0, 0, 0);
}

/* The vertex cache's hooks (rsx_draw_engine.c, ENG_VCACHE). */
extern u8* g_rsx_engine_geom_base;
extern u64 g_rsx_engine_geom_bytes;
extern u64 (*g_rsx_engine_geom_serial)(u64* completed);
extern void (*g_rsx_engine_geom_draw)(void* user, rsx_topology topology, u32 vb_off,
                                      u32 vertex_count, u32 stride, u32 ib_off, u32 index_count);
/* The serial the open batch will be submitted as, and the newest one seen
 * complete -- polled, since submissions are no longer all waited on. */
static u64 vk_geom_serial(u64* completed)
{
    vk_slots_poll();
    *completed = s_serial_done;
    return s_serial_next;
}
static void vk_geom_draw(void* user, rsx_topology topology, u32 vb_off, u32 vertex_count,
                         u32 stride, u32 ib_off, u32 index_count)
{
    (void)user;
    vk_eng_draw_x(topology, NULL, vertex_count, stride, NULL, index_count, 1, vb_off, ib_off);
}

static const rsx_draw_backend s_vk_engine_backend = {
    .user                 = NULL,
    .init                 = vk_eng_init,
    .shutdown             = vk_eng_shutdown,
    .submit_and_wait      = vk_eng_submit_and_wait,
    .texture_create       = vk_eng_texture_create,
    .texture_upload       = vk_eng_texture_upload,
    .texture_release      = vk_eng_release,
    .color_target_create  = vk_eng_color_target_create,
    .color_target_release = vk_eng_release,
    .surface_view         = vk_eng_surface_view,
    .depth_target_create  = vk_eng_depth_target_create,
    .depth_target_release = vk_eng_release,
    .depth_snapshot       = vk_eng_depth_snapshot,
    .color_snapshot       = vk_eng_color_snapshot,
    .pipeline_create      = vk_eng_pipeline_create,
    .pipeline_release     = vk_eng_pipeline_release,
    .bind_targets         = vk_eng_bind_targets,
    .bind_pipeline        = vk_eng_bind_pipeline,
    .bind_vs_constants    = vk_eng_bind_vs_constants,
    .bind_ps_constants    = vk_eng_bind_ps_constants,
    .bind_textures        = vk_eng_bind_textures,
    .bind_vertex_textures = vk_eng_bind_vertex_textures,
    .set_viewport         = vk_eng_set_viewport,
    .set_scissor          = vk_eng_set_scissor,
    .set_stencil_ref      = vk_eng_set_stencil_ref,
    .set_depth_bounds     = vk_eng_set_depth_bounds,
    .draw                 = vk_eng_draw,
    .clear_color          = vk_eng_clear_color,
    .clear_depth_stencil  = vk_eng_clear_depth_stencil,
    .present              = vk_eng_present,
    .readback             = vk_eng_readback,
    .depth_readback       = vk_eng_depth_readback,
    .color_target_write   = vk_eng_color_target_write,
    .readback_begin       = vk_eng_readback_begin,
    .depth_as_color       = vk_eng_depth_as_color,
    .readback_end         = vk_eng_readback_end,
    .pipeline_ready       = vk_eng_pipeline_ready,
    /* Every upload starts with a full barrier on all earlier work, in this
     * submission and the ones before it, so it runs after each earlier draw
     * that sampled the old bytes has completed (in GPU order, no wait). */
    .texture_upload_ordered = 1,
};

static rsx_backend s_vulkan_backend = {
    .userdata           = &s_vk,
    .set_render_target  = vk_cb_track_state,
    .set_vertex_attribs = vk_cb_track_state,
    .set_depth_stencil  = vk_cb_track_state,
    .clear              = vk_cb_clear,
    .draw_arrays        = vk_cb_draw_arrays,
    .draw_indexed       = vk_cb_draw_indexed,
    .bind_texture       = vk_cb_bind_texture,
    .present            = vk_cb_present,
};

/* ---------------------------------------------------------------------------
 * Public entry points
 * -------------------------------------------------------------------------*/
static int vk_init_all(u32 width, u32 height, const char* title)
{
    pthread_mutex_init(&s_vk.queue_mu, NULL);
    pthread_mutex_init(&s_vk.present_mu, NULL);
    s_vk.width  = width  ? width  : 1280;
    s_vk.height = height ? height : 720;
    s_vk.dump_path = getenv("PS3RECOMP_VK_DUMP");
    /* Writing a full frame to disk on every present costs more than the
     * present itself and slows a title enough to change what it does; a
     * live title wants one now and then, not all of them. */
    { const char* e = getenv("PS3RECOMP_VK_DUMP_EVERY");
      s_vk.dump_every = (e && atoi(e) > 0) ? (u32)atoi(e) : 1; }

    vk_window_open(title);           /* no-op unless PS3RECOMP_VK_WINDOW is set */
    if (vk_load_library()) return -1;

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                              .pApplicationName = "ps3recomp", .pEngineName = "ps3recomp RSX",
                              .apiVersion = VK_DES_INSTANCE_API };
    VkInstanceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                .pApplicationInfo = &app };
    if (s_vk.windowed) {
        ci.enabledExtensionCount   = s_vk.inst_ext_count;
        ci.ppEnabledExtensionNames = s_vk.inst_exts;
    }
    VkResult ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    if (ir != VK_SUCCESS && s_vk.windowed) {
        vk_window_drop("vkCreateInstance with the surface extensions failed");
        ci.enabledExtensionCount = 0;
        ci.ppEnabledExtensionNames = NULL;
        ir = pvkCreateInstance(&ci, NULL, &s_vk.instance);
    }
    if (ir != VK_SUCCESS) { VK_LOG("vkCreateInstance failed (VkResult %d)\n", (int)ir); return -1; }
    if (vk_load_instance_functions()) return -1;
    if (s_vk.windowed) {
        if (vk_load_wsi_instance_functions()) {
            vk_window_drop("the driver has no surface functions");
        } else if (!SDL_Vulkan_CreateSurface(s_vk.window, s_vk.instance, &s_vk.surface)) {
            char why[256];
            snprintf(why, sizeof why, "SDL_Vulkan_CreateSurface failed: %s", SDL_GetError());
            vk_window_drop(why);
        }
#if defined(__ANDROID__)
        else vk_android_frame_rate();
#endif
    }
    if (vk_pick_device()) {
        if (!s_vk.windowed) return -1;
        vk_window_drop("no device can present to the window");
        if (vk_pick_device()) return -1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = s_vk.queue_family,
                                    .queueCount = 1, .pQueuePriorities = &prio };
    static const char* dev_exts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    /* DXT (BC1-3) is how PS3 titles ship most textures; Vulkan gates it
     * behind a feature, enabled only when the device reports it. */
    VkPhysicalDeviceFeatures have, want;
    memset(&want, 0, sizeof want);
    pvkGetPhysicalDeviceFeatures(s_vk.phys, &have);
    want.textureCompressionBC = have.textureCompressionBC;
    /* PS3_ANISO=2..16 (the launchers' name, as on Metal and D3D12): the feature only when asked for, so the
     * enabled set -- and vk-warm's stamp -- stay what they were without it. */
    { const char* e = getenv("PS3_ANISO");
      const int a = e ? atoi(e) : 0;
      if (a > 1 && have.samplerAnisotropy) {
          VkPhysicalDeviceProperties dp;
          pvkGetPhysicalDeviceProperties(s_vk.phys, &dp);
          float m = dp.limits.maxSamplerAnisotropy;
          s_vk.aniso = (float)(a > 16 ? 16 : a);
          if (s_vk.aniso > m) s_vk.aniso = m;
          want.samplerAnisotropy = VK_TRUE;
          VK_LOG("anisotropic filtering %.0fx (PS3_ANISO)\n", (double)s_vk.aniso);
      } else if (a > 1) {
          VK_LOG("PS3_ANISO=%s: this device has no anisotropic filtering; off\n", e);
      } }
    /* User clip planes (rsx_vp_apply_user_clip) write ClipDistance. */
    want.shaderClipDistance = have.shaderClipDistance;
    s_vk.bc_ok = have.textureCompressionBC ? 1 : 0;
    /* A mobile GPU (PowerVR in the Pixel 10) can report textureCompressionBC false -- the feature promises
     * every BC format, BC4-7 included -- and still sample BC1-3, which is all a PS3 title needs. Ask per
     * format: with all three sampleable in optimal tiling, the textures go up as BC (the feature bit stays
     * as reported; the format properties are what makes the use valid). */
    if (!s_vk.bc_ok) {
        static const VkFormat bcf[] = { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK,
                                        VK_FORMAT_BC3_UNORM_BLOCK };
        int all = 1;
        for (size_t i = 0; i < sizeof bcf / sizeof bcf[0]; i++) {
            VkFormatProperties fp;
            pvkGetPhysicalDeviceFormatProperties(s_vk.phys, bcf[i], &fp);
            if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) all = 0;
        }
        s_vk.bc_ok = all;
        VK_LOG("textureCompressionBC not reported; BC1-3 per format: %s\n",
               all ? "sampleable, used" : "not sampleable, DXT textures skipped");
    }
    /* The depth bounds test: a deferred renderer bounds its light pass to
     * the geometry and its sky to the far plane with it. Optional in
     * Vulkan; without it the test stays off, as before. */
    want.depthBounds = have.depthBounds;
    s_vk.depth_bounds_ok = have.depthBounds ? 1 : 0;
    /* Per-target colour mask and blend enable (an MRT set's targets B..D
     * have their own); without it every target takes target A's. */
    want.independentBlend = have.independentBlend;
    s_vk.indep_blend_ok = have.independentBlend ? 1 : 0;
    /* Exact ZPASS sample counts (vk_occ_*): without it a visible draw's count may be any non-zero. */
    want.occlusionQueryPrecise = have.occlusionQueryPrecise;
    s_vk.occ_precise_ok = have.occlusionQueryPrecise ? 1 : 0;
    s_vk.features_hash = vk_pw_fnv32(&want, sizeof want);
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
                               .enabledExtensionCount = s_vk.windowed ? 1u : 0u,
                               .ppEnabledExtensionNames = s_vk.windowed ? dev_exts : NULL,
                               .pEnabledFeatures = &want };
    VK_CHECK(pvkCreateDevice(s_vk.phys, &dci, NULL, &s_vk.device), "vkCreateDevice");
    if (vk_load_device_functions()) return -1;
    vk_pc_init();
    if (s_vk.windowed && vk_load_wsi_device_functions())
        vk_window_drop("the driver has no swapchain functions");
    pvkGetDeviceQueue(s_vk.device, s_vk.queue_family, 0, &s_vk.queue);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                    .queueFamilyIndex = s_vk.queue_family };
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = s_vk.pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    /* The submission slots (VK_INFLIGHT, see vk_submit_slot). */
    { const char* e = getenv("VK_INFLIGHT");
      s_nslots = (e && atoi(e) > 0) ? (u32)atoi(e) : 4u;
      if (s_nslots > VK_SLOTS_MAX) s_nslots = VK_SLOTS_MAX; }
    memset(s_slot, 0, sizeof s_slot);
    s_cur = 0; s_serial_next = 1; s_serial_done = 0;
    VkSemaphoreCreateInfo slot_semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (u32 k = 0; k < s_nslots; k++) {
        VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_slot[k].cmd), "vkAllocateCommandBuffers");
        VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_slot[k].fence), "vkCreateFence");
        VK_CHECK(pvkCreateSemaphore(s_vk.device, &slot_semi, NULL, &s_slot[k].acquire), "vkCreateSemaphore");
    }
    s_vk.cmd = s_slot[0].cmd;
    s_vk.fence = s_slot[0].fence;
    /* The present's own (see vk_state). */
    VK_CHECK(pvkCreateCommandPool(s_vk.device, &pci, NULL, &s_vk.present_pool), "vkCreateCommandPool");
    cai.commandPool = s_vk.present_pool;
    VK_CHECK(pvkAllocateCommandBuffers(s_vk.device, &cai, &s_vk.present_cmd), "vkAllocateCommandBuffers");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.present_fence), "vkCreateFence");
    VK_CHECK(pvkCreateFence(s_vk.device, &fci, NULL, &s_vk.window_fence), "vkCreateFence");

    if (vk_pick_depth_format()) return -1;
    if (vk_create_image(&s_vk.color, VK_FORMAT_R8G8B8A8_UNORM, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return -1;
    if (vk_create_image(&s_vk.depth, s_vk.depth_format, s_vk.width, s_vk.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, s_vk.depth_aspect)) return -1;
    if (vk_create_host_buffer(&s_vk.readback, (VkDeviceSize)s_vk.width * s_vk.height * 4u,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return -1;
    if (vk_create_render_pass()) return -1;
    if (vk_create_pipeline_objects()) return -1;
    if (vk_guest_init()) {
        VK_LOG("guest programs: setup failed, fixed-function path only\n");
        vk_guest_shutdown();
    }

    /* Both targets UNDEFINED -> GENERAL once. Colour starts opaque black so a
     * present before the first clear reads defined memory; depth starts at
     * the FAR plane, not zero -- zero is the near plane, and a guest that
     * enables LESS before its first depth clear would draw nothing (the
     * null backend makes the same choice). */
    if (vk_begin()) return -1;
    vk_barrier_image(s_vk.color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED);
    vk_barrier_image(s_vk.depth.img, s_vk.depth_aspect, VK_IMAGE_LAYOUT_UNDEFINED);
    VkClearColorValue black = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkClearDepthStencilValue far_plane = { 1.0f, 0 };
    VkImageSubresourceRange cr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange dr = { s_vk.depth_aspect, 0, 1, 0, 1 };
    pvkCmdClearColorImage(s_vk.cmd, s_vk.color.img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &cr);
    pvkCmdClearDepthStencilImage(s_vk.cmd, s_vk.depth.img, VK_IMAGE_LAYOUT_GENERAL, &far_plane, 1, &dr);
    if (vk_submit_and_wait()) return -1;

    if (s_vk.windowed) {
        VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (pvkCreateSemaphore(s_vk.device, &semi, NULL, &s_vk.sem_acquire) != VK_SUCCESS ||
            vk_create_swapchain())
            vk_window_drop("the swapchain could not be created");
    }
    return 0;
}

int rsx_vulkan_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_vk, 0, sizeof s_vk);
    if (vk_init_all(width, height, title)) {
        rsx_vulkan_backend_shutdown();
        return -1;
    }
    /* One path at a time: the FIFO walker feeds both the rsx_state vtable
     * and the register-file engine, so registering both would record every
     * draw twice (the rule the Metal backend's init follows).
     *
     * With guest programs on, the engine is the default -- as it became
     * Metal's once every host mode passed through it. It builds every
     * pipeline from the guest's programs, so without them it has nothing to
     * draw with, and the vtable's fixed-function path stays the default.
     * Either way PS3RECOMP_RSX_ENGINE=dispatch|vtable overrides. */
    /* RSX_VK_ASYNC_SHADERS=0 (or no glslang): no pipeline_ready, so the
     * engine runs exactly as before it existed. */
    static rsx_draw_backend sync_backend;
    if (s_g.on && vk_sa_wanted()) {
        rsx_draw_engine_set_backend(&s_vk_engine_backend);
    } else {
        sync_backend = s_vk_engine_backend;
        sync_backend.pipeline_ready = NULL;
        rsx_draw_engine_set_backend(&sync_backend);
    }
    rsx_draw_engine_set_default(s_g.on ? 1 : 0);
    if (s_g.on && !s_geom.buf &&
        vk_create_host_buffer(&s_geom, VK_GEOM_BYTES,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT) == 0) {
        g_rsx_engine_geom_base   = (u8*)s_geom.ptr;
        g_rsx_engine_geom_bytes  = VK_GEOM_BYTES;
        g_rsx_engine_geom_serial = vk_geom_serial;
        g_rsx_engine_geom_draw   = vk_geom_draw;
        VK_LOG("vertex cache: %u MB geometry buffer\n", (unsigned)(VK_GEOM_BYTES >> 20));
    }
    if (rsx_draw_engine_enabled() && rsx_draw_engine_init(s_vk.width, s_vk.height) == 0) {
        s_vk.eng_active = 1;
        /* The ZPASS counters follow the report methods (vk_occ_*); RSX_ENGINE_OCCLUSION=0 leaves
         * them to the walker's 0xFFFF and the engine's method runs without a split. */
        const char* e = getenv("RSX_ENGINE_OCCLUSION");
        if (!(e && *e == '0')) g_rsx_engine_method_observer = vk_occ_method;
    } else
        rsx_set_backend(&s_vulkan_backend);
    VK_LOG("%s path\n", s_vk.eng_active ? "register-file draw engine" : "vtable");
    VK_LOG("offscreen target %ux%u ready, depth format %d (%s)\n",
           s_vk.width, s_vk.height, (int)s_vk.depth_format, title ? title : "");
    return 0;
}

void rsx_vulkan_backend_shutdown(void)
{
    rsx_vulkan_backend_present_finish();   /* a host that began one and quit */
    if (rsx_get_backend() == &s_vulkan_backend) rsx_set_backend(NULL);
    if (g_rsx_engine_method_observer == vk_occ_method) g_rsx_engine_method_observer = NULL;
    if (s_vk.eng_active) { rsx_draw_engine_shutdown(); s_vk.eng_active = 0; }
    vk_pw_shutdown();                      /* both no-ops unless the engine never shut them down */
    vk_sa_shutdown();
    rsx_draw_engine_set_backend(NULL);
    g_rsx_engine_geom_base = NULL; g_rsx_engine_geom_bytes = 0;
    g_rsx_engine_geom_serial = NULL; g_rsx_engine_geom_draw = NULL;
    if (s_geom.buf) { vk_device_idle(); vk_destroy_buffer(&s_geom); }
    if (s_vk.windowed && s_vk.swapchain && s_vk.presented && s_vk.hold_seconds > 0.0) {
        VK_LOG("holding the last frame on screen for %.1f s "
               "(Esc or closing the window ends it early)\n", s_vk.hold_seconds);
        const Uint32 end = SDL_GetTicks() + (Uint32)(s_vk.hold_seconds * 1000.0);
        while (s_vk.windowed && !SDL_TICKS_PASSED(SDL_GetTicks(), end)) {
            if (rsx_vulkan_backend_pump_messages() != 0) break;
            vk_present_window();         /* FIFO: paced by the display */
        }
    }
    if (s_vk.windowed || s_vk.window) vk_window_drop(NULL);
    if (s_vk.device) {
        vk_device_idle();
        s_eb_pending = 0;
        for (u32 k = 0; k < VK_SLOTS_MAX; k++) s_slot[k].pending = 0;
        s_serial_done = ~(u64)0;          /* idle: whatever was deferred can go */
        vk_gc();
        vk_ovl_shutdown();                /* the overlays' images, staging, pipeline objects */
        vk_guest_shutdown();
        for (int i = 0; i < VK_PIPELINE_SLOTS; i++)
            if (s_vk.pipelines[i]) pvkDestroyPipeline(s_vk.device, s_vk.pipelines[i], NULL);
        if (s_vk.pipe_layout) pvkDestroyPipelineLayout(s_vk.device, s_vk.pipe_layout, NULL);
        if (s_vk.desc_pool)   pvkDestroyDescriptorPool(s_vk.device, s_vk.desc_pool, NULL);
        if (s_vk.set_layout)  pvkDestroyDescriptorSetLayout(s_vk.device, s_vk.set_layout, NULL);
        if (s_vk.sampler)     pvkDestroySampler(s_vk.device, s_vk.sampler, NULL);
        for (u32 i = 0; i < s_vk.samp_count; i++)
            pvkDestroySampler(s_vk.device, s_vk.samp_cache[i].s, NULL);
        if (s_vk.vs)          pvkDestroyShaderModule(s_vk.device, s_vk.vs, NULL);
        if (s_vk.fs)          pvkDestroyShaderModule(s_vk.device, s_vk.fs, NULL);
        if (s_vk.framebuffer) pvkDestroyFramebuffer(s_vk.device, s_vk.framebuffer, NULL);
        if (s_vk.render_pass) pvkDestroyRenderPass(s_vk.device, s_vk.render_pass, NULL);
        for (u32 u = 0; u < RSX_MAX_TEXTURES; u++) vk_destroy_image(&s_vk.tex[u]);
        vk_destroy_image(&s_vk.dummy);
        vk_destroy_image(&s_vk.depth);
        vk_destroy_image(&s_vk.color);
        vk_destroy_buffer(&s_vk.vertices);
        vk_destroy_buffer(&s_vk.readback);
        vk_occ_shutdown();
        for (u32 k = 0; k < VK_SLOTS_MAX; k++) {
            if (s_slot[k].fence)   pvkDestroyFence(s_vk.device, s_slot[k].fence, NULL);
            if (s_slot[k].acquire) pvkDestroySemaphore(s_vk.device, s_slot[k].acquire, NULL);
        }
        memset(s_slot, 0, sizeof s_slot);
        s_nslots = 1; s_cur = 0;
        s_serial_done = 0;
        free(s_gb); s_gb = NULL; s_gb_n = s_gb_cap = 0;
        if (s_vk.pool)  pvkDestroyCommandPool(s_vk.device, s_vk.pool, NULL);
        if (s_vk.present_fence) pvkDestroyFence(s_vk.device, s_vk.present_fence, NULL);
        if (s_vk.window_fence)  pvkDestroyFence(s_vk.device, s_vk.window_fence, NULL);
        if (s_vk.present_pool)  pvkDestroyCommandPool(s_vk.device, s_vk.present_pool, NULL);
        vk_pc_shutdown();
        pvkDestroyDevice(s_vk.device, NULL);
    }
    if (s_vk.instance && pvkDestroyInstance) pvkDestroyInstance(s_vk.instance, NULL);
    if (s_vk.lib) dlclose(s_vk.lib);
    free(s_vk.cpu_verts);
    pthread_mutex_destroy(&s_vk.queue_mu);
    pthread_mutex_destroy(&s_vk.present_mu);
    memset(&s_vk, 0, sizeof s_vk);
}

int rsx_vulkan_backend_pump_messages(void)
{
    if (!s_vk.windowed) return 0;
    int quit = 0;
    SDL_Event e;
    /* Keys and mouse go to the pad (host_input_sdl.h): Esc is the game's (START: pause), F11 and
     * Alt+Enter toggle full screen; closing the window quits. */
    ps3_sdl_lock();
    if (!s_hisdl.in) {
        s_hisdl.in = ps3_pad_host_input();
        s_hisdl.focused = s_vk.window && (SDL_GetWindowFlags(s_vk.window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    }
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) quit = 1;
        else hisdl_event(&s_hisdl, &e, s_vk.window);
    }
    hisdl_tick(&s_hisdl, s_vk.window);
    ps3_sdl_unlock();
    return quit ? -1 : 0;
}

void rsx_vulkan_backend_present(void)
{
#if defined(__ANDROID__)
    /* One call, both halves on this thread: nothing runs between them, so the present need not be the
     * split one, and the engine's direct present (vk_eng_present_direct: the surface blitted straight into
     * the swapchain image, no copy-out, no wait) can take it. As the split present every frame waited for
     * the GPU to finish it (the copy-out fence) before the game could go on: 14 ms a frame on a Pixel 10's
     * PowerVR (2 ms on an RTX 3070), which put a 30 fps frame past its 33 ms. VK_PRESENT_DIRECT=0 is the
     * read-back present as before. Not yet on Linux: measured there, not tried on the Deck. */
    if (!s_vk.device) return;
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    rsx_vulkan_backend_present_finish();
#else
    rsx_vulkan_backend_present_begin();
    rsx_vulkan_backend_present_finish();
#endif
}

void rsx_vulkan_backend_present_begin(void)
{
    if (!s_vk.device) return;
    s_vk.present_split = 1;
    if (s_vk.eng_active) rsx_draw_engine_present();
    else                 vk_cb_present(&s_vk, 0);
    s_vk.present_split = 0;
}

void rsx_vulkan_backend_present_finish(void)
{
    if (!s_vk.device) return;
    pthread_mutex_lock(&s_vk.present_mu);
    vk_present_complete_locked();
    pthread_mutex_unlock(&s_vk.present_mu);
}

u32 rsx_vulkan_backend_presented_center(void)
{
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_debug_color(void) { return s_vk.clear_argb; }

u32 rsx_vulkan_backend_readback_center(void)
{
    if (s_vk.eng_active) return rsx_draw_engine_readback_center();
    return s_vk.presented ? (0xFF000000u | s_vk.last_center) : 0u;
}

u32 rsx_vulkan_backend_guest_draws(void)
{
    return s_vk.eng_active ? rsx_draw_engine_guest_draws() : s_g.last_draws;
}

int rsx_vulkan_backend_depth_bounds(void)
{
    return s_vk.eng_active && s_vk.depth_bounds_ok;
}

#endif /* !_WIN32 */
