/*
 * ps3recomp - host window: one window across an executable swap (macOS)
 *
 *   host_window [--title T] [--size WxH] [--] <program> [args...]
 *
 * Opens the game window, then runs <program> with PS3RECOMP_HOST_SURFACES set
 * in its environment. The Metal backend in <program> sees it and, instead of
 * opening a window of its own, renders into IOSurfaces this process shares
 * with it (rsx_host_surface.h); this process blits the newest finished one
 * into the window. When the game replaces its executable (exitspawn is an
 * execv, same pid) the new image attaches again by the same name, and the
 * window never goes away.
 *
 *   window closed / Cmd-Q / SIGINT, SIGTERM, SIGHUP here
 *       -> `closed` in the control page, SIGTERM to the game, SIGKILL 15 s later
 *   game exits -> exit with its status (0 after a close asked for here)
 *
 * The game process has no window and never touches NSApplication, so it gets
 * no Dock icon; this process is the app the user sees.
 *
 * Keyboard and mouse: their events arrive here, so this process records them
 * in the control page's input block (libs/input/host_input_cocoa.h) and the
 * game's cellPad reads it. A left click in the game captures the cursor when
 * the game asks for that (its mouse camera, PS3_MOUSE / PS3_MOUSE_CAPTURE on
 * the game's side); Esc, Cmd or leaving the window releases it.
 *
 * Environment:
 *   PS3_TITLE              window title (default: HOST_WINDOW_TITLE, built in)
 *   PS3_WINDOW_MODE=windowed|fullscreen|borderless
 *                          how the window opens: fullscreen is macOS's own (a
 *                          Space of its own); borderless covers the screen in
 *                          place, menu bar and Dock hidden. Cmd+F leaves either
 *                          (or enters the kind asked for), Cmd+Ctrl+F is
 *                          always macOS's own
 *   PS3_WINDOW_SIZE=<w>x<h> the window's content size when --size is not given,
 *                          shrunk (keeping its shape) to fit the screen
 *   PS3_DISPLAY=<n>|<name> the screen: 1 = the one with the menu bar, or a name
 *                          as System Settings shows it (exact, any case, or a
 *                          part of one)
 *   PS3_VSYNC=0            present a frame as soon as it is copied instead of at
 *                          the next refresh (may tear); the game's pacing does
 *                          not change
 *   PS3_UPSCALE=metalfx    MetalFX spatial upscaling (macOS 13+) of the game's
 *                          frame to the window's pixel size, instead of the
 *                          layer's bilinear stretch. Loaded at run time; without
 *                          it, one log line and the plain copy
 *   PS3_WINDOW_ICON=<file>|none  the Dock icon (default: none, the generic one)
 * The picture keeps its shape in the window (black bars) whatever its size.
 *   PS3RECOMP_METAL_FPS=1  FPS in the title and [RSX FPS] lines, as the backend's
 *                          own window does; guest FPS comes from the game.
 *                          A line ends in hidden=1 while the window is off
 *                          screen (below)
 *   PS3RECOMP_HOST_STATS=1 once a second: publish->screen latency, frames
 *                          copied/dropped, and this process's CPU time
 *
 * Off screen: macOS shows nothing of a window that is not on screen: another
 * app or Space in front (a full-screen window has a Space of its own, so
 * bringing any other app to the front hides it), minimized, or fully covered.
 * Presents go on and are dropped unseen, so the display rate reads 0 while the
 * guest's goes on, which in a log looks like a frozen picture. The window logs
 * when it leaves the screen and when it is back, and shows the newest frame as
 * soon as it is back.
 *
 * If the bootstrap service cannot be registered the program is exec'd
 * directly and opens its own window, as it would without this launcher.
 */
#import <AppKit/AppKit.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <errno.h>
#include <math.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

/* PS3_UPSCALE=metalfx: headers only, the framework is opened at run time. */
#if __has_include(<MetalFX/MetalFX.h>)
#  import <MetalFX/MetalFX.h>
#  include <dlfcn.h>
#  define HW_HAVE_METALFX 1
#endif
#include <math.h>

#include "metal_frame_rate.h"
#include "rsx_host_surface.h"
#include "../../libs/input/host_input_cocoa.h"

#ifndef HOST_WINDOW_TITLE
#define HOST_WINDOW_TITLE "ps3recomp"
#endif

extern char** environ;

static struct {
    /* the shared side */
    char                 name[128];
    mach_port_t          service;          /* receive right, bootstrap-registered */
    rsx_host_control*    ctl;
    mach_port_t          ctl_entry;        /* memory entry for the control page */
    IOSurfaceRef         surface[RSX_HOST_SLOTS];
    id<MTLTexture>       tex[RSX_HOST_SLOTS];
    u_int32_t            width, height;
    /* the window */
    id<MTLDevice>        dev;
    id<MTLCommandQueue>  queue;
    CAMetalLayer*        layer;
    NSWindow*            window;
    NSString*            title;
    int                  present_busy;
    uint64_t             shown_seq;
    int                  off_screen;       /* see "Off screen" above */
    double               off_since;
    HostInputCocoa       input;            /* keys and mouse -> ctl->input */
    /* the window's options (see Environment above) */
    int                  fs_style;         /* what Cmd+F enters: 1 macOS, 2 borderless */
    int                  borderless;
    NSRect               saved_frame;
    NSWindowStyleMask    saved_style;
    int                  upscale;          /* PS3_UPSCALE=metalfx, still usable */
    id                   fx_scaler;        /* id<MTLFXSpatialScaler> */
    id<MTLTexture>       fx_out;
    /* the game */
    pid_t                child;
    int                  closing;
    int                  child_status;
    /* diagnostics */
    double               tick_to_s;
    int                  fps_on, stats_on;
    MetalFrameRate       fps;
    pthread_mutex_t      fps_lock;
    uint64_t             last_guest;
    double               lat_sum, lat_max, copy_sum;
    unsigned             lat_n, copy_n, copies;
    /* the display's vblank grid, from the presented times (fix 303) */
    double               last_shown, period_s;
    unsigned long long   shown_for[5];   /* frames up 1, 2, 3, 4 or more refreshes; [0] = off the grid */
    double               ph_cos, ph_sin;
    unsigned             ph_n;
    /* frame pacing (fix 303) */
    int                  pace_on;        /* HOST_WINDOW_PACE=0 turns it off */
    int                  pace_k;         /* refreshes per frame the game is running at, 1 = unpaced */
    double               pub_gap_s;      /* smoothed time between published frames */
    uint64_t             last_pub;
    double               last_target;    /* the vblank the last frame was scheduled for, or 0 */
} g = { .fps_lock = PTHREAD_MUTEX_INITIALIZER };

static void begin_close(const char* why);
static void hw_toggle(int style);

/* ---- surfaces ------------------------------------------------------------ */

static IOSurfaceRef make_surface(u_int32_t w, u_int32_t h)
{
    const size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)w * 4);
    NSDictionary* props = @{
        (id)kIOSurfaceWidth:           @(w),
        (id)kIOSurfaceHeight:          @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow:     @(bpr),
        (id)kIOSurfaceAllocSize:       @(bpr * h),
        (id)kIOSurfacePixelFormat:     @((u_int32_t)'BGRA'),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

/* (Re)create every surface at w x h. A surface the window is still copying
 * from stays READING and is freed by that copy's completion; the copy holds
 * its own reference to the old texture. */
static int make_surfaces(u_int32_t w, u_int32_t h)
{
    IOSurfaceRef sf[RSX_HOST_SLOTS] = { 0 };
    id<MTLTexture> tex[RSX_HOST_SLOTS] = { nil };
    MTLTextureDescriptor* td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w height:h mipmapped:NO];
    td.usage       = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    td.storageMode = g.dev.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
    for (int i = 0; i < RSX_HOST_SLOTS; i++) {
        sf[i] = make_surface(w, h);
        if (sf[i]) tex[i] = [g.dev newTextureWithDescriptor:td iosurface:sf[i] plane:0];
        if (!tex[i]) {
            for (int j = 0; j <= i; j++) if (sf[j]) CFRelease(sf[j]);
            return -1;
        }
    }
    for (int i = 0; i < RSX_HOST_SLOTS; i++) {
        if (g.surface[i]) CFRelease(g.surface[i]);
        g.surface[i] = sf[i];
        g.tex[i] = tex[i];
        uint32_t s = atomic_load(&g.ctl->state[i]);
        if (s != RSX_HOST_READING) atomic_store(&g.ctl->state[i], RSX_HOST_FREE);
        atomic_store(&g.ctl->seq[i], 0);
    }
    g.width = w; g.height = h;
    g.ctl->width = w; g.ctl->height = h;
    g.ctl->generation++;
    g.shown_seq = atomic_load(&g.ctl->next_seq);
    g.layer.drawableSize = CGSizeMake(w, h);
    return 0;
}

static int make_control(void)
{
    vm_address_t addr = 0;
    if (vm_allocate(mach_task_self(), &addr, RSX_HOST_CONTROL_BYTES, VM_FLAGS_ANYWHERE) != KERN_SUCCESS)
        return -1;
    memory_object_size_t size = RSX_HOST_CONTROL_BYTES;
    if (mach_make_memory_entry_64(mach_task_self(), &size, addr, VM_PROT_READ | VM_PROT_WRITE,
                                  &g.ctl_entry, MACH_PORT_NULL) != KERN_SUCCESS ||
        size < RSX_HOST_CONTROL_BYTES)
        return -1;
    g.ctl = (rsx_host_control*)addr;
    g.ctl->magic        = RSX_HOST_MAGIC;
    g.ctl->version      = RSX_HOST_VERSION;
    g.ctl->launcher_pid = getpid();
    g.input.in          = &g.ctl->input;
    return 0;
}

/* ---- the game's messages ------------------------------------------------- */

static void reply_surfaces(mach_port_t reply)
{
    rsx_host_surfaces_msg m;
    memset(&m, 0, sizeof m);
    m.header.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX;
    m.header.msgh_size        = sizeof m;
    m.header.msgh_remote_port = reply;
    m.header.msgh_id          = RSX_HOST_MSG_SURFACES;
    m.body.msgh_descriptor_count = 1 + RSX_HOST_SLOTS;
    m.control.name        = g.ctl_entry;
    m.control.disposition = MACH_MSG_TYPE_COPY_SEND;
    m.control.type        = MACH_MSG_PORT_DESCRIPTOR;
    for (int i = 0; i < RSX_HOST_SLOTS; i++) {
        m.surface[i].name        = IOSurfaceCreateMachPort(g.surface[i]);
        m.surface[i].disposition = MACH_MSG_TYPE_MOVE_SEND;
        m.surface[i].type        = MACH_MSG_PORT_DESCRIPTOR;
    }
    m.width = g.width; m.height = g.height;
    m.generation   = g.ctl->generation;
    m.launcher_pid = getpid();
    kern_return_t kr = mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0,
                                MACH_PORT_NULL, 1000, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[host window] reply failed: %s\n", mach_error_string(kr));
        for (int i = 0; i < RSX_HOST_SLOTS; i++)
            mach_port_deallocate(mach_task_self(), m.surface[i].name);
        mach_port_deallocate(mach_task_self(), reply);
    }
}

static void on_attach(const rsx_host_attach_msg* a)
{
    const u_int32_t w = a->width, h = a->height;
    if (w && h && w <= RSX_HOST_MAX_DIM && h <= RSX_HOST_MAX_DIM && (w != g.width || h != g.height)) {
        if (make_surfaces(w, h) != 0)
            fprintf(stderr, "[host window] could not make %ux%u surfaces; keeping %ux%u\n",
                    w, h, g.width, g.height);
    } else {
        rsx_host_reset_rendering(g.ctl);       /* a new image: the old one's frames are gone */
    }
    fprintf(stderr, "[host window] pid %d attached: %ux%u, generation %u\n",
            a->pid, g.width, g.height, g.ctl->generation);
    reply_surfaces(a->header.msgh_remote_port);
}

static void try_present(void);

static void drain_messages(void)
{
    for (;;) {
        union { rsx_host_attach_msg attach; rsx_host_frame_msg frame; } u;
        struct { char buf[sizeof u]; mach_msg_trailer_t t; } in;
        memset(&in, 0, sizeof in);
        mach_msg_header_t* h = (mach_msg_header_t*)in.buf;
        kern_return_t kr = mach_msg(h, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0,
                                    sizeof in, g.service, 0, MACH_PORT_NULL);
        if (kr == MACH_RCV_TOO_LARGE) {             /* not ours: drop it */
            mach_msg(h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, 0, g.service, 0, MACH_PORT_NULL);
            continue;
        }
        if (kr != KERN_SUCCESS) break;
        if (h->msgh_id == RSX_HOST_MSG_ATTACH && h->msgh_size >= sizeof(rsx_host_attach_msg) &&
            !(h->msgh_bits & MACH_MSGH_BITS_COMPLEX))
            on_attach((const rsx_host_attach_msg*)h);
        else if (h->msgh_id != RSX_HOST_MSG_FRAME)
            mach_msg_destroy(h);
    }
    try_present();
}

/* ---- presenting ---------------------------------------------------------- */

static void note_presented(double shown, uint64_t published)
{
    if (!(shown > 0)) return;
    pthread_mutex_lock(&g.fps_lock);
    metal_frame_rate_presented(&g.fps, shown);
    /* A presented time is a vblank's. The gap to the last one is a whole number of refreshes;
     * from it comes the display's own period (smoothed) and how long the last frame was up.
     * The game's vblank clock locks onto this grid through the control page. */
    {
        /* against the screen's stated rate, never the estimate itself (that would follow its own
         * rounding); the estimate only refines it */
        const NSInteger hz = g.window.screen ? g.window.screen.maximumFramesPerSecond : 60;
        const double nominal = 1.0 / (double)(hz > 0 ? hz : 60);
        const double gap = shown - g.last_shown;
        if (g.last_shown > 0 && gap > 0) {
            const double k = floor(gap / nominal + 0.5);
            if (k >= 1 && k <= 8 && fabs(gap - k * nominal) < 0.12 * nominal) {
                const double per = gap / k;
                g.period_s = g.period_s > 0 ? g.period_s + 0.02 * (per - g.period_s) : per;
                g.shown_for[k > 4 ? 4 : (int)k]++;
            } else {
                g.shown_for[0]++;
                if (gap > 0.5) g.period_s = 0;          /* a pause, maybe another screen since */
            }
        }
        g.last_shown = shown;
        /* where in its refresh interval this frame was published */
        if (published) {
            const double per = g.period_s > 0 ? g.period_s : nominal;
            double f = fmod((double)published * g.tick_to_s - shown, per) / per;
            if (f < 0) f += 1.0;
            g.ph_cos += cos(f * 2.0 * M_PI); g.ph_sin += sin(f * 2.0 * M_PI);
            if (++g.ph_n >= (unsigned)(0.5 / nominal / 2.0 + 16.0) && g.ctl) {
                double a = atan2(g.ph_sin, g.ph_cos) / (2.0 * M_PI);
                if (a < 0) a += 1.0;
                atomic_store(&g.ctl->publish_phase_milli, (uint32_t)(a * 1000.0) % 1000u);
                atomic_fetch_add(&g.ctl->publish_phase_seq, 1);
                g.ph_cos = g.ph_sin = 0; g.ph_n = 0;
            }
        }
        if (g.ctl) {
            atomic_store(&g.ctl->vblank_period_ns, (uint32_t)((g.period_s > 0 ? g.period_s : nominal) * 1e9));
            atomic_store(&g.ctl->vblank_time, (uint64_t)(shown / g.tick_to_s));
        }
    }
    const double lat = shown - (double)published * g.tick_to_s;
    if (published && lat >= 0 && lat < 10) {
        g.lat_sum += lat; g.lat_n++;
        if (lat > g.lat_max) g.lat_max = lat;
    }
    pthread_mutex_unlock(&g.fps_lock);
}

/* PS3_UPSCALE: the size the drawable takes for a w x h frame -- the view's
 * backing pixel size fitted to the frame's shape, when that is larger, else
 * the frame's own size (the layer letterboxes what rounding is left). */
static CGSize upscale_size(u_int32_t w, u_int32_t h)
{
    CGSize want = CGSizeMake(w, h);
    if (!g.upscale || !g.window) return want;
    NSView* v = g.window.contentView;
    const NSSize px = v ? [v convertSizeToBacking:v.bounds.size] : NSZeroSize;
    double fw = floor(px.width), fh = floor(px.height);
    if (fw * h > fh * w) fw = floor(fh * w / h + 0.5);
    else                 fh = floor(fw * h / w + 0.5);
    if (fw > w && fh > h) want = CGSizeMake(fw, fh);
    return want;
}

static void upscale_fail(const char* why)
{
    if (!g.upscale) return;
    g.upscale = 0;
    g.fx_scaler = nil; g.fx_out = nil;
    fprintf(stderr, "[host window] MetalFX upscaling unavailable (%s); the plain copy\n", why);
}

/* src through a MetalFX spatial scaler into a private ow x oh texture, or nil
 * (and the option off when that will not change). */
static id<MTLTexture> upscale_encode(id<MTLCommandBuffer> cb, id<MTLTexture> src,
                                     NSUInteger ow, NSUInteger oh)
{
#if HW_HAVE_METALFX
    if (@available(macOS 13.0, *)) {
        static Class desc_class;
        static int opened;
        if (!opened) {
            opened = 1;
            dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY | RTLD_LOCAL);
            desc_class = NSClassFromString(@"MTLFXSpatialScalerDescriptor");
        }
        if (!desc_class) { upscale_fail("MetalFX is not on this system"); return nil; }
        id<MTLFXSpatialScaler> sc = (id<MTLFXSpatialScaler>)g.fx_scaler;
        if (!sc || sc.inputWidth != src.width || sc.inputHeight != src.height ||
            sc.outputWidth != ow || sc.outputHeight != oh) {
            g.fx_scaler = nil; g.fx_out = nil;
            if (![desc_class supportsDevice:g.dev]) { upscale_fail("not supported on this GPU"); return nil; }
            MTLFXSpatialScalerDescriptor* d = [desc_class new];
            d.inputWidth  = src.width;  d.inputHeight  = src.height;
            d.outputWidth = ow;         d.outputHeight = oh;
            d.colorTextureFormat  = src.pixelFormat;
            d.outputTextureFormat = src.pixelFormat;
            d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;   /* sRGB-encoded */
            sc = [d newSpatialScalerWithDevice:g.dev];
            if (!sc) { upscale_fail("could not create the spatial scaler"); return nil; }
            MTLTextureDescriptor* td =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:src.pixelFormat width:ow
                                                                  height:oh mipmapped:NO];
            td.usage       = sc.outputTextureUsage | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> out = [g.dev newTextureWithDescriptor:td];
            if (!out) { upscale_fail("no memory for its output"); return nil; }
            fprintf(stderr, "[host window] MetalFX spatial upscaling %lux%lu -> %lux%lu\n",
                    (unsigned long)src.width, (unsigned long)src.height,
                    (unsigned long)ow, (unsigned long)oh);
            g.fx_scaler = sc;
            g.fx_out    = out;
        }
        if ((src.usage & sc.colorTextureUsage) != sc.colorTextureUsage) {
            upscale_fail("the shared surface's usage does not allow it");
            return nil;
        }
        sc.colorTexture       = src;
        sc.outputTexture      = g.fx_out;
        sc.inputContentWidth  = src.width;
        sc.inputContentHeight = src.height;
        [sc encodeToCommandBuffer:cb];
        return g.fx_out;
    }
    upscale_fail("needs macOS 13");
    return nil;
#else
    (void)cb; (void)src; (void)ow; (void)oh;
    upscale_fail("built without the MetalFX headers");
    return nil;
#endif
}

/* The newest frame the game has finished, onto the window: one GPU copy from
 * its surface into a drawable of the same size, which the layer scales to the
 * window as the backend's own layer does (PS3_UPSCALE: MetalFX to the
 * window's pixel size first). At most one copy is in flight; its completion
 * looks for a newer frame. */
static void try_present(void)
{
    if (g.present_busy || !g.ctl) return;
    uint64_t seq = 0;
    const int slot = rsx_host_begin_read(g.ctl, g.shown_seq, &seq);
    if (slot < 0) return;
    @autoreleasepool {
        id<MTLTexture> src = g.tex[slot];
        id<CAMetalDrawable> drawable = nil;
        if (g.upscale) {                        /* follows the window's size */
            const CGSize want = upscale_size((u_int32_t)src.width, (u_int32_t)src.height);
            if (!CGSizeEqualToSize(g.layer.drawableSize, want)) g.layer.drawableSize = want;
        } else if (src.width != (NSUInteger)g.layer.drawableSize.width ||
                   src.height != (NSUInteger)g.layer.drawableSize.height) {
            g.layer.drawableSize = CGSizeMake(src.width, src.height);   /* MetalFX gave up */
        }
        const NSUInteger dw = (NSUInteger)g.layer.drawableSize.width, dh = (NSUInteger)g.layer.drawableSize.height;
        const int scaled = dw > src.width && dh > src.height;
        if ((src.width == dw && src.height == dh) || (g.upscale && scaled))
            drawable = [g.layer nextDrawable];
        id<MTLCommandBuffer> cb = drawable ? [g.queue commandBuffer] : nil;
        if (!cb) {                              /* no drawable now: show it next time */
            uint32_t s = RSX_HOST_READING;
            atomic_compare_exchange_strong(&g.ctl->state[slot], &s, RSX_HOST_READY);
            return;
        }
        id<MTLTexture> from = src;
        if (scaled && drawable.texture.width == dw && drawable.texture.height == dh) {
            id<MTLTexture> up = upscale_encode(cb, src, dw, dh);
            if (up) from = up;
        }
        if (from.width != drawable.texture.width || from.height != drawable.texture.height) {
            uint32_t s = RSX_HOST_READING;      /* sizes changed under it: next time */
            atomic_compare_exchange_strong(&g.ctl->state[slot], &s, RSX_HOST_READY);
            return;
        }
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:from toTexture:drawable.texture];
        [blit endEncoding];
        const uint64_t published = atomic_load(&g.ctl->publish_time[slot]);
        [drawable addPresentedHandler:^(id<MTLDrawable> d) { note_presented(d.presentedTime, published); }];
        /* Frame pacing. A game running at a whole number K >= 2 of refreshes per frame (60 fps on a
         * 120 Hz screen: 2) should have every frame up exactly K refreshes, but shown as they come,
         * a frame a few milliseconds early or late lands one refresh off and the pair reads 1 + 3
         * (measured: a third of all frames at 60 fps). So each frame is given the vblank K refreshes
         * after the last one's and held for it; one that arrives too late for that goes out at
         * once and the cadence starts again from where it lands. At K = 1 there is nothing to hold
         * for: the game's own clock is steered instead (publish_phase). */
        double at = 0;
        {
            pthread_mutex_lock(&g.fps_lock);
            const NSInteger hz = g.window.screen ? g.window.screen.maximumFramesPerSecond : 60;
            const double per = g.period_s > 0 ? g.period_s : 1.0 / (double)(hz > 0 ? hz : 60);
            if (published && g.last_pub && published > g.last_pub) {
                const double gap = (double)(published - g.last_pub) * g.tick_to_s;
                if (gap < 0.25) g.pub_gap_s = g.pub_gap_s > 0 ? g.pub_gap_s + 0.05 * (gap - g.pub_gap_s) : gap;
            }
            g.last_pub = published;
            const double r = g.pub_gap_s / per, k = floor(r + 0.5);
            g.pace_k = (g.pace_on && k >= 2 && k <= 4 && fabs(r - k) < 0.08 * k) ? (int)k : 1;
            atomic_store(&g.ctl->pace_refreshes, (uint32_t)g.pace_k);
            const double now = CACurrentMediaTime();
            if (g.pace_k >= 2 && g.last_shown > 0) {
                const double base = g.last_target > g.last_shown ? g.last_target : g.last_shown;
                const double target = base + g.pace_k * per;
                if (target - 0.5 * per > now && target < now + 0.1) { at = target - 0.5 * per; g.last_target = target; }
                else g.last_target = 0;                    /* late (or a pause): now */
            } else g.last_target = 0;
            pthread_mutex_unlock(&g.fps_lock);
        }
        if (at > 0) [cb presentDrawable:drawable atTime:at];
        else        [cb presentDrawable:drawable];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)done;
            const double copied = (double)mach_absolute_time() * g.tick_to_s - (double)published * g.tick_to_s;
            dispatch_async(dispatch_get_main_queue(), ^{
                rsx_host_end_read(g.ctl, slot);
                g.present_busy = 0;
                g.copies++;
                if (published) { g.copy_sum += copied; g.copy_n++; }
                try_present();
            });
        }];
        g.present_busy = 1;
        g.shown_seq = seq;
        [cb commit];
    }
}

/* The window's occlusion changed: on screen or not (see "Off screen" at the
 * top). Logged both ways, so a run of display=0 reads as what it is. */
static void note_on_screen(int on, double now)
{
    const int off = !on;
    if (off == g.off_screen) return;
    g.off_screen = off;
    if (!on) {
        g.off_since = now;
        fprintf(stderr, "[host window] window off screen (another app or Space in front, minimized or "
                        "covered): its frames are not shown until it is back\n");
        return;
    }
    fprintf(stderr, "[host window] window on screen again after %.1f s\n", now - g.off_since);
    try_present();
}

/* Black until the game's first frame, rather than whatever the drawable held. */
static void present_black(void)
{
    @autoreleasepool {
        id<CAMetalDrawable> d = [g.layer nextDrawable];
        if (!d) return;
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture     = d.texture;
        rp.colorAttachments[0].loadAction  = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 1);
        id<MTLCommandBuffer> cb = [g.queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        [cb presentDrawable:d];
        [cb commit];
    }
}

/* ---- diagnostics --------------------------------------------------------- */

static void stats_tick(void)
{
    const uint64_t guest = atomic_load(&g.ctl->guest_frames);
    pthread_mutex_lock(&g.fps_lock);
    g.fps.guest += guest - g.last_guest;
    g.last_guest = guest;
    const MetalFrameRateSample r = metal_frame_rate_sample(&g.fps, CACurrentMediaTime());
    const double lat_avg = g.lat_n ? g.lat_sum / g.lat_n : 0, lat_max = g.lat_max;
    const unsigned lat_n = g.lat_n;
    g.lat_sum = g.lat_max = 0; g.lat_n = 0;
    pthread_mutex_unlock(&g.fps_lock);
    if (g.fps_on) {
        g.window.title = [NSString stringWithFormat:
            @"%@ | display %.1f FPS | guest %.1f FPS | %.1f ms avg / %.1f p95 / %.1f max | age %.1f s",
            g.title, r.display_fps, r.guest_fps, r.average_ms, r.p95_ms, r.worst_ms, r.age_seconds];
        fprintf(stderr, "[RSX FPS] display=%.2f guest=%.2f avg_ms=%.2f p95_ms=%.2f max_ms=%.2f age_s=%.2f%s\n",
                r.display_fps, r.guest_fps, r.average_ms, r.p95_ms, r.worst_ms, r.age_seconds,
                g.off_screen ? " hidden=1" : "");
    }
    if (g.stats_on) {
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        const double cpu = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 +
                           ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
        fprintf(stderr, "[host window] copies=%u published=%llu reclaimed=%llu skipped=%llu "
                        "publish->copied avg %.2f ms, publish->on-screen avg %.2f max %.2f ms (%u), cpu %.2f s, "
                        "refreshes up 1/2/3/4+/odd %llu/%llu/%llu/%llu/%llu at %.3f Hz\n",
                g.copies, (unsigned long long)atomic_load(&g.ctl->published),
                (unsigned long long)atomic_load(&g.ctl->reclaimed),
                (unsigned long long)atomic_load(&g.ctl->skipped),
                g.copy_n ? g.copy_sum / g.copy_n * 1e3 : 0.0, lat_avg * 1e3, lat_max * 1e3, lat_n, cpu,
                g.shown_for[1], g.shown_for[2], g.shown_for[3], g.shown_for[4], g.shown_for[0],
                g.period_s > 0 ? 1.0 / g.period_s : 0.0);
        g.copy_sum = 0; g.copy_n = 0;
    }
}

/* ---- the game process ---------------------------------------------------- */

static void child_exited(void)
{
    /* DISPATCH_PROC_EXIT can fire a moment before the child becomes
     * reapable, so a WNOHANG reap may see nothing and this handler never
     * runs again: the host then stayed up with its window open after the
     * game had gone. The child has exited (an exec does not raise EXIT),
     * so a blocking reap returns at once. */
    int st = 0;
    pid_t r;
    do r = waitpid(g.child, &st, 0); while (r < 0 && errno == EINTR);
    if (r != g.child) {                     /* already reaped elsewhere: still done */
        fprintf(stderr, "[host window] pid %d gone (%s)\n", g.child, strerror(errno));
        exit(g.closing ? 0 : 1);
    }
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    fprintf(stderr, "[host window] pid %d %s %d\n", g.child,
            WIFSIGNALED(st) ? "killed by signal" : "exited with", WIFSIGNALED(st) ? WTERMSIG(st) : code);
    if (g.closing) code = 0;                /* the close was asked for here */
    g.child = 0;
    if (g.stats_on) stats_tick();
    exit(code);
}

static void begin_close(const char* why)
{
    if (g.closing) return;
    g.closing = 1;
    fprintf(stderr, "[host window] closing (%s)\n", why);
    if (g.input.in) hic_focus_lost(&g.input);
    if (g.ctl) atomic_store(&g.ctl->closed, 1);
    if (g.child <= 0) exit(0);
    kill(g.child, SIGTERM);
    const pid_t pid = g.child;
    /* The game quits as the console's Quit Game does (cellSysutil.c ps3_host_quit): up to
     * PS3_QUIT_GRACE_MS (3 s) for the title, then up to 10 s for a save being written. A 3 s
     * SIGKILL cut both short. */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (g.child == pid) {
            fprintf(stderr, "[host window] pid %d still running; SIGKILL\n", pid);
            kill(pid, SIGKILL);
            /* Last resort if the exit notification never reaps it. */
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                if (g.child == pid) child_exited();
            });
        }
    });
}

static pid_t spawn_child(char** argv)
{
    posix_spawnattr_t attr;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_init(&attr);
    posix_spawn_file_actions_init(&fa);
    sigset_t def, none;
    sigemptyset(&def);
    sigaddset(&def, SIGINT); sigaddset(&def, SIGTERM); sigaddset(&def, SIGHUP); sigaddset(&def, SIGPIPE);
    sigemptyset(&none);
    posix_spawnattr_setsigdefault(&attr, &def);
    posix_spawnattr_setsigmask(&attr, &none);
    /* stdin/stdout/stderr and nothing else of ours. */
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT);
    for (int fd = 0; fd < 3; fd++) posix_spawn_file_actions_addinherit_np(&fa, fd);
    pid_t pid = 0;
    int rc = strchr(argv[0], '/') ? posix_spawn(&pid, argv[0], &fa, &attr, argv, environ)
                                  : posix_spawnp(&pid, argv[0], &fa, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    if (rc != 0) {
        fprintf(stderr, "[host window] cannot run %s: %s\n", argv[0], strerror(rc));
        return -1;
    }
    return pid;
}

/* ---- AppKit -------------------------------------------------------------- */

@interface HostWindowDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end
@implementation HostWindowDelegate
- (void)windowDidChangeOcclusionState:(NSNotification*)note
{
    (void)note;
    note_on_screen((g.window.occlusionState & NSWindowOcclusionStateVisible) != 0, CACurrentMediaTime());
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app
{
    (void)app;
    begin_close("quit");
    return NSTerminateCancel;               /* exit follows the game's */
}
- (void)windowWillClose:(NSNotification*)note
{
    (void)note;
    if (g.borderless) NSApp.presentationOptions = NSApplicationPresentationDefault;
    g.borderless = 0;
    begin_close("window closed");
}
- (void)toggleGameFullScreen:(id)sender { (void)sender; hw_toggle(g.fs_style); }
/* No key-up or mouse-up arrives once focus is elsewhere. */
- (void)windowDidResignKey:(NSNotification*)note { (void)note; hic_focus_lost(&g.input); }
- (void)applicationDidResignActive:(NSNotification*)note { (void)note; hic_focus_lost(&g.input); }
@end

/* ---- the window's options ------------------------------------------------ */

enum { HW_WINDOWED, HW_FULLSCREEN, HW_BORDERLESS };

/* A window without a title bar cannot become key unless it says it can, and
 * then no key would reach the game in borderless fullscreen. */
@interface HostGameWindow : NSWindow
@end
@implementation HostGameWindow
- (BOOL)canBecomeKeyWindow  { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

static int hw_native_fullscreen(void)
{
    return g.window && (g.window.styleMask & NSWindowStyleMaskFullScreen) != 0;
}

static void hw_enter_borderless(void)
{
    if (!g.window || g.borderless || hw_native_fullscreen()) return;
    NSScreen* scr = g.window.screen ? g.window.screen : [NSScreen mainScreen];
    if (!scr) return;
    g.saved_frame = g.window.frame;
    g.saved_style = g.window.styleMask;
    g.borderless  = 1;
    NSApp.presentationOptions = NSApplicationPresentationHideDock | NSApplicationPresentationHideMenuBar;
    g.window.styleMask = NSWindowStyleMaskBorderless;
    [g.window setFrame:scr.frame display:YES];
    [g.window makeKeyAndOrderFront:nil];
}

static void hw_leave_borderless(void)
{
    if (!g.window || !g.borderless) return;
    g.borderless = 0;
    g.window.styleMask = g.saved_style;
    [g.window setFrame:g.saved_frame display:YES];
    NSApp.presentationOptions = NSApplicationPresentationDefault;
    [g.window makeKeyAndOrderFront:nil];
}

/* Leave fullscreen if any is on, else enter the kind asked for. */
static void hw_toggle(int style)
{
    if (!g.window) return;
    if (g.borderless)           { hw_leave_borderless(); return; }
    if (hw_native_fullscreen()) { [g.window toggleFullScreen:nil]; return; }
    if (style == HW_BORDERLESS) hw_enter_borderless();
    else                        [g.window toggleFullScreen:nil];
}

static const char* hw_screen_name(NSScreen* scr)
{
    if (@available(macOS 10.15, *)) {
        if (scr && scr.localizedName) return scr.localizedName.UTF8String;
    }
    return "?";
}

/* PS3_DISPLAY: the screen the window opens on (and fullscreen covers). */
static NSScreen* hw_pick_screen(const char** why)
{
    NSArray<NSScreen*>* screens = [NSScreen screens];
    NSScreen* fallback = [NSScreen mainScreen];
    const char* e = getenv("PS3_DISPLAY");
    *why = "main screen";
    if (!e || !*e || !screens.count) return fallback;
    char* end = NULL;
    const long k = strtol(e, &end, 10);
    if (end != e && *end == 0) {
        if (k >= 1 && k <= (long)screens.count) { *why = "PS3_DISPLAY"; return screens[(NSUInteger)(k - 1)]; }
        fprintf(stderr, "[host window] PS3_DISPLAY=%s: there are %lu screen(s), using the main one\n",
                e, (unsigned long)screens.count);
        return fallback;
    }
    if (@available(macOS 10.15, *)) {
        NSString* want = [NSString stringWithUTF8String:e];
        for (int pass = 0; want && pass < 3; pass++)
            for (NSScreen* sc in screens) {
                NSString* n = sc.localizedName;
                if (!n) continue;
                if ((pass == 0 && [n isEqualToString:want]) ||
                    (pass == 1 && [n caseInsensitiveCompare:want] == NSOrderedSame) ||
                    (pass == 2 && [n rangeOfString:want options:NSCaseInsensitiveSearch].location != NSNotFound)) {
                    *why = "PS3_DISPLAY";
                    return sc;
                }
            }
        fprintf(stderr, "[host window] PS3_DISPLAY=%s: no such screen, using the main one. Screens:\n", e);
        int i = 1;
        for (NSScreen* sc in screens) fprintf(stderr, "[host window]   %d: %s\n", i++, hw_screen_name(sc));
    }
    return fallback;
}

/* PS3_WINDOW_ICON=<file>: the Dock icon; a wide image (a PS3 ICON0 is
 * 320x176) is centred on a transparent square rather than stretched. */
static void hw_apply_icon(void)
{
    const char* e = getenv("PS3_WINDOW_ICON");
    if (!e || !*e || !strcmp(e, "none") || !strcmp(e, "0")) return;
    char path[2048];
    if (!strcmp(e, "game")) {
        const char* root = getenv("PS3_VFS_ROOT");
        snprintf(path, sizeof path, "%s/PS3_GAME/ICON0.PNG", root && *root ? root : ".");
    } else {
        snprintf(path, sizeof path, "%s", e);
    }
    NSImage* img = [[NSImage alloc] initWithContentsOfFile:[NSString stringWithUTF8String:path]];
    if (!img) { fprintf(stderr, "[host window] PS3_WINDOW_ICON: %s is not an image AppKit reads\n", path); return; }
    const NSSize sz = img.size;
    if (sz.width > 0 && sz.height > 0 && sz.width != sz.height) {
        const CGFloat d = sz.width > sz.height ? sz.width : sz.height;
        NSImage* src = img;
        img = [NSImage imageWithSize:NSMakeSize(d, d) flipped:NO drawingHandler:^BOOL(NSRect dst) {
            (void)dst;
            [src drawInRect:NSMakeRect((d - sz.width) / 2, (d - sz.height) / 2, sz.width, sz.height)];
            return YES;
        }];
    }
    NSApp.applicationIconImage = img;
}

static void build_menu(NSString* title)
{
    NSMenu* bar = [NSMenu new];
    NSMenuItem* app_item = [NSMenuItem new];
    [bar addItem:app_item];
    NSMenu* app_menu = [NSMenu new];
    [app_menu addItemWithTitle:[@"Quit " stringByAppendingString:title]
                        action:@selector(terminate:) keyEquivalent:@"q"];
    app_item.submenu = app_menu;
    NSMenuItem* view_item = [NSMenuItem new];
    [bar addItem:view_item];
    NSMenu* view_menu = [[NSMenu alloc] initWithTitle:@"View"];
    NSMenuItem* fs = [view_menu addItemWithTitle:@"Enter Full Screen"
                                          action:@selector(toggleFullScreen:) keyEquivalent:@"f"];
    fs.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagControl;
    /* Cmd+F: fullscreen on and off, the PS3_WINDOW_MODE kind (borderless or
     * macOS's own); sent to the app delegate. */
    NSMenuItem* gfs = [view_menu addItemWithTitle:@"Toggle Full Screen"
                                           action:@selector(toggleGameFullScreen:) keyEquivalent:@"f"];
    gfs.keyEquivalentModifierMask = NSEventModifierFlagCommand;
    view_item.submenu = view_menu;
    NSApp.mainMenu = bar;
}

static void make_window(u_int32_t w, u_int32_t h)
{
    int mode = HW_WINDOWED;
    { const char* e = getenv("PS3_WINDOW_MODE");
      if (e && (!strcmp(e, "fullscreen") || !strcmp(e, "native"))) mode = HW_FULLSCREEN;
      else if (e && !strcmp(e, "borderless"))                      mode = HW_BORDERLESS;
      else if (e && *e && strcmp(e, "windowed") && strcmp(e, "window"))
          fprintf(stderr, "[host window] PS3_WINDOW_MODE=%s: expected windowed, fullscreen or borderless\n", e);
      g.fs_style = mode == HW_BORDERLESS ? HW_BORDERLESS : HW_FULLSCREEN; }
    const char* scr_why = "main screen";
    NSScreen* scr = hw_pick_screen(&scr_why);
    CGFloat cw = w, ch = h;
    if (scr) {      /* shrunk, keeping its shape, to what the screen has room for */
        const NSRect vis = [NSWindow contentRectForFrameRect:scr.visibleFrame styleMask:NSWindowStyleMaskTitled];
        const CGFloat k = fmin(1.0, fmin(vis.size.width / cw, vis.size.height / ch));
        if (k < 1.0) { cw = floor(cw * k); ch = floor(ch * k); }
    }
    g.window = [[HostGameWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, cw, ch)
                  styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                             NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
                    backing:NSBackingStoreBuffered
                      defer:NO];
    g.window.releasedWhenClosed = NO;
    g.window.title = g.title;
    g.window.collectionBehavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    g.window.backgroundColor = [NSColor blackColor];
    [g.window center];
    if (scr && scr != g.window.screen) {      /* center goes by the main screen */
        const NSRect vf = scr.visibleFrame, wf = g.window.frame;
        [g.window setFrameOrigin:NSMakePoint(floor(NSMidX(vf) - wf.size.width / 2),
                                             floor(NSMidY(vf) - wf.size.height / 2))];
    }
    g.layer = [CAMetalLayer layer];
    g.layer.device          = g.dev;
    g.layer.pixelFormat     = MTLPixelFormatBGRA8Unorm;
    g.layer.framebufferOnly = NO;           /* a blit destination */
    g.layer.drawableSize    = CGSizeMake(w, h);
    /* The picture keeps its shape, with black bars, in a window of another. */
    g.layer.contentsGravity = kCAGravityResizeAspect;
    g.layer.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    int vsync = 1;
    { const char* e = getenv("PS3_VSYNC");
      if (e && *e) vsync = !(e[0] == '0' && e[1] == 0); }
    if (!vsync) g.layer.displaySyncEnabled = NO;
    { const char* e = getenv("PS3_UPSCALE");
      g.upscale = e && !strcasecmp(e, "metalfx");
      if (e && *e && !g.upscale && strcasecmp(e, "off") && strcmp(e, "0"))
          fprintf(stderr, "[host window] PS3_UPSCALE=%s unknown (metalfx); off\n", e); }
    NSView* view = g.window.contentView;
    view.wantsLayer = YES;
    view.layer = g.layer;
    view.layerContentsPlacement = NSViewLayerContentsPlacementScaleProportionallyToFit;
    hw_apply_icon();
    fprintf(stderr, "[host window] window %.0fx%.0f, %s on \"%s\" (%s), vsync %s, upscale %s; "
                    "Cmd+F: fullscreen on/off, Cmd+Ctrl+F: macOS fullscreen\n", cw, ch,
            mode == HW_FULLSCREEN ? "fullscreen" : mode == HW_BORDERLESS ? "borderless" : "windowed",
            hw_screen_name(scr ? scr : g.window.screen), scr_why, vsync ? "on" : "off",
            g.upscale ? "MetalFX spatial" : "off");
    g.borderless = 0;
    if (mode != HW_WINDOWED) {
        const int m = mode;
        /* After the window is on screen: macOS fullscreen animates from it. */
        dispatch_async(dispatch_get_main_queue(), ^{
            if (m == HW_BORDERLESS) hw_enter_borderless();
            else if (!hw_native_fullscreen()) [g.window toggleFullScreen:nil];
        });
    }
}

static int usage(const char* self)
{
    fprintf(stderr, "usage: %s [--title T] [--size WxH] [--] <program> [args...]\n", self);
    return 2;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        const char* title = getenv("PS3_TITLE");
        if (!title || !*title) title = HOST_WINDOW_TITLE;
        u_int32_t w = 1280, h = 720;
        { const char* e = getenv("PS3_WINDOW_SIZE");
          u_int32_t ew = 0, eh = 0;
          if (e && *e) {
              if (sscanf(e, "%ux%u", &ew, &eh) == 2 && ew >= 160 && eh >= 90 &&
                  ew <= RSX_HOST_MAX_DIM && eh <= RSX_HOST_MAX_DIM) { w = ew; h = eh; }
              else fprintf(stderr, "[host window] PS3_WINDOW_SIZE=%s: expected <width>x<height>\n", e);
          } }
        int i = 1;
        for (; i < argc; i++) {
            if (!strcmp(argv[i], "--")) { i++; break; }
            if (!strcmp(argv[i], "--title") && i + 1 < argc) { title = argv[++i]; continue; }
            if (!strcmp(argv[i], "--size") && i + 1 < argc) {
                if (sscanf(argv[++i], "%ux%u", &w, &h) != 2 || !w || !h ||
                    w > RSX_HOST_MAX_DIM || h > RSX_HOST_MAX_DIM) return usage(argv[0]);
                continue;
            }
            if (argv[i][0] == '-' && argv[i][1] == '-') return usage(argv[0]);
            break;
        }
        if (i >= argc) return usage(argv[0]);
        char** child_argv = argv + i;

        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        g.tick_to_s = (double)tb.numer / tb.denom / 1e9;
        const char* e = getenv("PS3RECOMP_METAL_FPS");
        g.fps_on = e && !strcmp(e, "1");
        e = getenv("HOST_WINDOW_PACE");
        g.pace_on = !(e && e[0] == '0');
        e = getenv("PS3RECOMP_HOST_STATS");
        g.stats_on = e && *e && *e != '0';
        g.title = [NSString stringWithUTF8String:title];

        snprintf(g.name, sizeof g.name, "org.ps3recomp.host-window.%d", getpid());
        kern_return_t kr = bootstrap_check_in(bootstrap_port, g.name, &g.service);
        g.dev = MTLCreateSystemDefaultDevice();
        g.queue = [g.dev newCommandQueue];
        if (kr != KERN_SUCCESS || !g.queue || make_control() != 0) {
            fprintf(stderr, "[host window] cannot share a window (%s); running %s on its own\n",
                    kr != KERN_SUCCESS ? bootstrap_strerror(kr) : "no Metal device or memory", child_argv[0]);
            execvp(child_argv[0], child_argv);
            fprintf(stderr, "[host window] cannot run %s: %s\n", child_argv[0], strerror(errno));
            return 127;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        HostWindowDelegate* delegate = [HostWindowDelegate new];
        NSApp.delegate = delegate;
        build_menu(g.title);
        make_window(w, h);
        g.window.delegate = delegate;
        if (make_surfaces(w, h) != 0) {
            fprintf(stderr, "[host window] cannot make %ux%u surfaces\n", w, h);
            return 1;
        }
        /* Presenting is the whole job of this process: keep App Nap off it
         * even while the window is covered. */
        id activity = [[NSProcessInfo processInfo]
            beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical
                              reason:@"presenting the game"];
        (void)activity;

        dispatch_queue_t mq = dispatch_get_main_queue();
        dispatch_source_t rx = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, g.service, 0, mq);
        dispatch_source_set_event_handler(rx, ^{ drain_messages(); });
        dispatch_resume(rx);

        static dispatch_source_t sigs[3];
        const int signals[3] = { SIGINT, SIGTERM, SIGHUP };
        for (int s = 0; s < 3; s++) {
            signal(signals[s], SIG_IGN);
            sigs[s] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)signals[s], 0, mq);
            const int sig = signals[s];
            dispatch_source_set_event_handler(sigs[s], ^{ begin_close(strsignal(sig)); });
            dispatch_resume(sigs[s]);
        }

        setenv(RSX_HOST_SURFACE_ENV, g.name, 1);
        g.child = spawn_child(child_argv);
        if (g.child <= 0) return 127;
        dispatch_source_t proc = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)g.child,
                                                        DISPATCH_PROC_EXIT, mq);
        dispatch_source_set_event_handler(proc, ^{ child_exited(); });
        dispatch_resume(proc);

        /* Keys and mouse to the game (ctl->input); a key is swallowed, or
         * AppKit beeps at every press. */
        [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskAny handler:^NSEvent*(NSEvent* ev) {
            return hic_event(&g.input, ev, g.window) ? nil : ev;
        }];
        dispatch_source_t input_tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, mq);
        dispatch_source_set_timer(input_tick, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC),
                                  100 * NSEC_PER_MSEC, 20 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(input_tick, ^{ hic_tick(&g.input, g.window); });
        dispatch_resume(input_tick);

        metal_frame_rate_reset(&g.fps, CACurrentMediaTime());
        dispatch_source_t timer = nil;
        if (g.fps_on || g.stats_on) {
            timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, mq);
            dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                      NSEC_PER_SEC, 50 * NSEC_PER_MSEC);
            dispatch_source_set_event_handler(timer, ^{ stats_tick(); });
            dispatch_resume(timer);
        }

        [g.window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        present_black();
        fprintf(stderr, "[host window] '%s' pid %d window %ld, game pid %d (%s)\n",
                title, getpid(), (long)g.window.windowNumber, g.child, g.name);
        [NSApp run];
    }
    return 0;
}
