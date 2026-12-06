/*
 * ps3recomp - Null RSX Backend (Win32 window + color clear)
 *
 * Implements rsx_backend callbacks using a simple Win32 GDI window.
 * No GPU rendering — just clears to the RSX clear color and presents.
 * Used for debugging command buffer flow before a real backend exists.
 */

#include "rsx_null_backend.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../../runtime/ps3_log.h"

/* UWP builds the D3D12 backend, never this one, but the null backend still has
 * to compile. Its Win32 window/GDI path uses desktop-only APIs (CreateWindowExA,
 * GDI, the message loop) that an AppContainer process cannot import, so under
 * PS3RECOMP_UWP the file takes its headless software path instead -- the same
 * one POSIX uses. That path is pure host-memory framebuffer math with no
 * platform calls, so it compiles cleanly under AppContainer. */
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* Closing the window is switching the console off. The orderly shutdown after it
 * never finished (guest and SPU threads keep spinning), so a closed game sat
 * "Not Responding" on four cores until killed. 3 s after the close the process
 * ends itself; the title saves as it plays, like a PS3. Both window procedures
 * (this one, used by live draw, and the D3D12 backend's) arm it. */
static DWORD WINAPI rsx_exit_flush(LPVOID arg) { (void)arg; fflush(NULL); return 0; }
static DWORD WINAPI rsx_exit_guard(LPVOID arg)
{
    (void)arg;
    Sleep(3000);
    /* fflush(NULL) locks every stream, and a thread stuck mid-print would hold
     * one forever: flush on the side, give it a second, then go regardless. */
    HANDLE f = CreateThread(NULL, 0, rsx_exit_flush, NULL, 0, NULL);
    if (f) { WaitForSingleObject(f, 1000); CloseHandle(f); }
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
void rsx_window_closing(void)
{
    static LONG armed = 0;
    if (InterlockedExchange(&armed, 1) == 0) {
        HANDLE t = CreateThread(NULL, 0, rsx_exit_guard, NULL, 0, NULL);   /* first: nothing can hold it back */
        if (t) { SetThreadPriority(t, THREAD_PRIORITY_HIGHEST); CloseHandle(t); }
        fprintf(stderr, "[exit] window closed: the process ends in 3 s\n");
    }
}

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    HWND     hwnd;
    HDC      hdc;
    u32      width;
    u32      height;

    /* Current clear color (ARGB -> COLORREF) */
    COLORREF clear_color;

    /* Frame counter */
    u64      frame_count;
    u64      last_fps_time;
    u32      fps;

    int      window_closed;

    /* Title-bar stats: base caption, and frames/time at the last refresh. */
    char     title[128];
    u64      title_frames;
    ULONGLONG title_time;
} NullBackendState;

static NullBackendState s_state;

/* ---------------------------------------------------------------------------
 * Win32 window procedure
 * -----------------------------------------------------------------------*/

static int s_present_suppressed = 0;

static void null_toggle_fullscreen(HWND h);   /* fix 69, below */
static int  s_fs;                              /* fix 69: borderless fullscreen on (defined below) */
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
/* Idle cursor (Demon's Souls NOTES fix 161): during play -- the mouse not captured, no game menu open, the game
 * window in front -- the cursor over the game hides after DES_CURSOR_IDLE_MS (default 2000, 0 = never) without
 * moving, so it no longer sits in the middle of the picture when playing on a pad. Any movement shows it again,
 * and so does a menu opening (menus use the pointer, fix 93). A 250 ms window timer does the check. */
#define NULL_CURSOR_TIMER 0x4443u
static ULONGLONG s_cur_moved;        /* last real mouse movement over the window */
static LPARAM    s_cur_last = -1;    /* its client position (WM_MOUSEMOVE also comes without a move) */
static int       s_cur_hidden;
static int null_cursor_idle_ms(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("DES_CURSOR_IDLE_MS"); v = (e && *e) ? atoi(e) : 2000; if (v < 0) v = 0; }
    return v;
}
static void null_cursor_show(void)
{
    if (!s_cur_hidden) return;
    s_cur_hidden = 0;
    SetCursor(LoadCursor(NULL, IDC_ARROW));
}
static void null_cursor_tick(HWND hwnd)
{
    extern int ps3_host_mouse_captured(void);
    extern int ps3_host_menu_open(void);
    const int ms = null_cursor_idle_ms();
    if (s_cur_hidden) {
        if (ps3_host_menu_open()) null_cursor_show();
        return;
    }
    if (!ms || ps3_host_mouse_captured() || ps3_host_menu_open() || GetForegroundWindow() != hwnd) return;
    if (GetTickCount64() - s_cur_moved < (ULONGLONG)ms) return;
    POINT p; RECT rc;
    if (!GetCursorPos(&p) || WindowFromPoint(p) != hwnd) return;
    ScreenToClient(hwnd, &p);
    GetClientRect(hwnd, &rc);
    if (!PtInRect(&rc, p)) return;
    s_cur_hidden = 1;
    SetCursor(NULL);
}

static LRESULT CALLBACK null_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        if (wp == NULL_CURSOR_TIMER) { null_cursor_tick(hwnd); return 0; }
        break;
    case WM_MOUSEMOVE:
        if (lp != s_cur_last) { s_cur_last = lp; s_cur_moved = GetTickCount64(); null_cursor_show(); }
        break;
    case WM_CLOSE:
        s_state.window_closed = 1;
        rsx_window_closing();
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:   /* however the window goes, the console goes off with it */
        s_state.window_closed = 1;
        rsx_window_closing();
        PostQuitMessage(0);
        return 0;

    case WM_DPICHANGED:   /* DPI aware (fix 135): moved to a monitor with other scaling */
        if (!s_fs) {      /* windowed: take the size Windows suggests; borderless keeps its monitor rect */
            const RECT* r = (const RECT*)lp;
            SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        /* Fill with current clear color */
        HBRUSH brush = CreateSolidBrush(s_state.clear_color);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, brush);
        DeleteObject(brush);

        /* Draw debug overlay text */
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(255, 255, 255));
        char buf[128];
        snprintf(buf, sizeof(buf), "ps3recomp null backend | %u FPS | frame %llu",
                 s_state.fps, (unsigned long long)s_state.frame_count);
        TextOutA(hdc, 10, 10, buf, (int)strlen(buf));

        char buf2[64];
        snprintf(buf2, sizeof(buf2), "Clear: #%06X",
                 (unsigned)(s_state.clear_color & 0xFFFFFF));
        TextOutA(hdc, 10, 30, buf2, (int)strlen(buf2));

        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_INPUT: {   /* raw mouse counts for the mouse camera (cellPad.c, Demon's Souls NOTES fix 78) */
        RAWINPUT ri; UINT sz = sizeof ri;
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != (UINT)-1 &&
            ri.header.dwType == RIM_TYPEMOUSE) {
            if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                extern void ps3_host_mouse_raw(long dx, long dy);
                ps3_host_mouse_raw(ri.data.mouse.lLastX, ri.data.mouse.lLastY);
            }
            if (ri.data.mouse.usButtonFlags & RI_MOUSE_WHEEL) {   /* menus: the wheel moves the cursor (fix 89) */
                extern void ps3_host_mouse_wheel(int delta);
                ps3_host_mouse_wheel((SHORT)ri.data.mouse.usButtonData);
            }
        }
        break;   /* DefWindowProc does the cleanup */
    }
    case WM_SETCURSOR: {   /* captured, or idle during play (fix 161): no cursor over the game */
        extern int ps3_host_mouse_captured(void);
        if (LOWORD(lp) == HTCLIENT && (ps3_host_mouse_captured() || s_cur_hidden)) { SetCursor(NULL); return TRUE; }
        break;
    }
    case WM_SYSKEYDOWN:   /* Alt+Enter: borderless fullscreen on/off (Demon's Souls NOTES fix 69) */
        if (wp == VK_RETURN && (lp & (1 << 29))) {   /* bit 30: auto-repeat of a held key */
            if (!(lp & (1 << 30))) null_toggle_fullscreen(hwnd);
            return 0;
        }
        break;
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0;   /* no "ding" for Alt+Enter */
        break;
    case WM_KEYDOWN:
        if (wp == VK_F11) { if (!(lp & (1 << 30))) null_toggle_fullscreen(hwnd); return 0; }
        /* Esc used to destroy the window -- without the exit above, so the game ran on with no window (sound
         * still playing) when Esc was pressed to free the mouse (Demon's Souls NOTES fix 78). It frees the
         * mouse now; the X / Alt+F4 quit. */
        if (wp == VK_ESCAPE) {
            extern void ps3_host_mouse_release(void);
            ps3_host_mouse_release();
        }
        return 0;
    }

    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ---------------------------------------------------------------------------
 * Borderless fullscreen (Demon's Souls NOTES fix 69): the window loses its frame and covers its
 * monitor. Since fix 74 the live renderer's swap chain follows the client size and the picture is
 * drawn into it at its own aspect ratio with black bars (LD_SWAP_RESIZE=0: fixed size, stretched).
 * No display-mode change, which would also upset the vblank lock.
 * Alt+Enter or F11 toggles it; DES_FULLSCREEN=1 starts in it.
 * -----------------------------------------------------------------------*/
static int  s_fs;
static RECT s_fs_rc;
static LONG s_fs_style;
static void null_toggle_fullscreen(HWND h)
{
    if (!s_fs) {
        MONITORINFO mi; mi.cbSize = sizeof mi;
        if (!GetWindowRect(h, &s_fs_rc) ||
            !GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
        s_fs_style = GetWindowLongA(h, GWL_STYLE);
        SetWindowLongA(h, GWL_STYLE, (s_fs_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP | WS_VISIBLE);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        s_fs = 1;
    } else {
        SetWindowLongA(h, GWL_STYLE, s_fs_style);
        SetWindowPos(h, NULL, s_fs_rc.left, s_fs_rc.top, s_fs_rc.right - s_fs_rc.left,
                     s_fs_rc.bottom - s_fs_rc.top, SWP_FRAMECHANGED | SWP_NOZORDER | SWP_SHOWWINDOW);
        s_fs = 0;
    }
    printf("[RSX null] %s\n", s_fs ? "borderless fullscreen" : "windowed");
    fflush(stdout);
}

/* ---------------------------------------------------------------------------
 * Backend callbacks
 * -----------------------------------------------------------------------*/

static int null_init(void* ud, u32 width, u32 height)
{
    (void)ud;
    printf("[RSX null] init(%ux%u)\n", width, height);
    return 0;
}

static void null_shutdown(void* ud)
{
    (void)ud;
    printf("[RSX null] shutdown\n");
}

static void null_begin_frame(void* ud)
{
    (void)ud;
}

static void null_end_frame(void* ud)
{
    (void)ud;
    s_state.frame_count++;

    /* Compute FPS every second */
    ULONGLONG now = GetTickCount64();
    if (now - s_state.last_fps_time >= 1000) {
        /* Simple: just use frame_count delta. For first second, estimate. */
        s_state.fps = (u32)(s_state.frame_count -
                           (s_state.frame_count > 60 ? s_state.frame_count - 60 : 0));
        s_state.last_fps_time = now;
    }
}

static void null_present(void* ud, u32 buffer_id)
{
    /* The live draw engine presents through its own swap chain on this HWND;
     * leaving the GDI blit running underneath would fight it for the window. */
    if (s_present_suppressed) return;
    (void)ud;
    (void)buffer_id;

    /* Trigger a repaint */
    if (s_state.hwnd)
        InvalidateRect(s_state.hwnd, NULL, FALSE);
}

static void null_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;
    (void)flags;
    (void)depth;
    (void)stencil;

    /* Convert RSX ARGB to Win32 COLORREF (BGR) */
    u8 r = (color >> 16) & 0xFF;
    u8 g = (color >> 8) & 0xFF;
    u8 b = color & 0xFF;
    s_state.clear_color = RGB(r, g, b);
}

static void null_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    if (ps3_log_verbose()) printf("[RSX null] set_render_target(format=0x%X, %ux%u)\n",
           state->surface_format, state->surface_clip_w, state->surface_clip_h);
}

static void null_set_viewport(void* ud, const rsx_state* state)
{
    (void)ud;
    if (ps3_log_verbose()) printf("[RSX null] set_viewport(%u,%u %ux%u)\n",
           state->viewport_x, state->viewport_y,
           state->viewport_w, state->viewport_h);
}

static void null_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    static int s_draw_log_count = 0;
    if (s_draw_log_count < 20) {
        printf("[RSX null] draw_arrays(prim=%u, first=%u, count=%u)\n",
               primitive, first, count);
        s_draw_log_count++;
    }
}

static void null_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    (void)ud;
    static int s_draw_log_count = 0;
    if (s_draw_log_count < 20) {
        printf("[RSX null] draw_indexed(prim=%u, offset=%u, count=%u)\n",
               primitive, offset, count);
        s_draw_log_count++;
    }
}

/* ---------------------------------------------------------------------------
 * Backend registration
 * -----------------------------------------------------------------------*/

static rsx_backend s_null_backend = {
    .userdata          = &s_state,
    .init              = null_init,
    .shutdown          = null_shutdown,
    .begin_frame       = null_begin_frame,
    .end_frame         = null_end_frame,
    .present           = null_present,
    .set_render_target = null_set_render_target,
    .set_viewport      = null_set_viewport,
    .set_blend         = NULL,
    .set_depth_stencil = NULL,
    .clear             = null_clear,
    .draw_arrays       = null_draw_arrays,
    .draw_indexed      = null_draw_indexed,
    .bind_texture      = NULL,
};

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

int rsx_null_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_state, 0, sizeof(s_state));
    s_state.width = width;
    s_state.height = height;
    s_state.clear_color = RGB(0, 0, 64); /* dark blue default */

    /* DPI aware (fix 135, on by default since fix 137; LD_DPI_AWARE=0 = off): with Windows display scaling
     * (200% on a 4K TV) its borderless fullscreen window is the monitor's real size and the swap chain
     * (which follows the client size, fix 74) is e.g. 3840x2160 instead of 1920x1080. Without it DWM
     * stretches the small swap chain to the screen, which puts the game on a scaling overlay plane
     * (PresentMon: "Hardware Composed: Independent Flip") instead of a plain flip of the whole screen.
     * The windowed size is scaled by the DPI so the window looks the same size as before. */
    { const char* e = getenv("LD_DPI_AWARE");
      if (!(e && e[0] == '0')) {
          typedef BOOL (WINAPI *set_ctx_fn)(HANDLE);
          typedef UINT (WINAPI *dpi_sys_fn)(void);
          HMODULE user = GetModuleHandleA("user32.dll");
          set_ctx_fn set_ctx = user ? (set_ctx_fn)(void*)GetProcAddress(user, "SetProcessDpiAwarenessContext") : NULL;
          dpi_sys_fn dpi_sys = user ? (dpi_sys_fn)(void*)GetProcAddress(user, "GetDpiForSystem") : NULL;
          const BOOL ok = set_ctx && set_ctx((HANDLE)(INT_PTR)-4);   /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
          const UINT dpi = (ok && dpi_sys) ? dpi_sys() : 96;
          if (ok && dpi > 96) { width = width * dpi / 96; height = height * dpi / 96; }
          printf("[RSX null] DPI aware: %s (system DPI %u, window client %ux%u)\n",
                 ok ? "on" : "FAILED, off", dpi, width, height);
          fflush(stdout);
      } }

    /* Register window class */
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = null_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = "ps3recomp_null";
    RegisterClassExA(&wc);

    /* Compute window size from client area */
    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    s_state.hwnd = CreateWindowExA(
        0, "ps3recomp_null",
        title ? title : "ps3recomp",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, GetModuleHandle(NULL), NULL);

    if (!s_state.hwnd) {
        printf("[RSX null] ERROR: CreateWindow failed (%lu)\n", GetLastError());
        return -1;
    }

    { const char* e = getenv("DES_FULLSCREEN");   /* fix 69 */
      if (e && *e == '1') null_toggle_fullscreen(s_state.hwnd); }
    { RAWINPUTDEVICE rid = { 0x01, 0x02, 0, s_state.hwnd };   /* mouse, while the window has focus (fix 78) */
      if (!RegisterRawInputDevices(&rid, 1, sizeof rid))
          printf("[RSX null] raw mouse input unavailable (%lu): cursor-delta fallback\n", GetLastError()); }
    s_cur_moved = GetTickCount64();
    SetTimer(s_state.hwnd, NULL_CURSOR_TIMER, 250, NULL);   /* idle cursor (fix 161) */
    s_state.hdc = GetDC(s_state.hwnd);
    s_state.last_fps_time = GetTickCount64();
    snprintf(s_state.title, sizeof(s_state.title), "%s", title ? title : "ps3recomp");
    s_state.title_time = s_state.last_fps_time;

    /* Keep the display awake, as any PC game does. With the monitor asleep a
     * vsync'd Present crawls (~4 fps); guest frames stretch to 250 ms and GH3's
     * Havok step takes huge timesteps, which is how an unattended run stalled
     * in the intro movie while an attended one did not. */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);

    /* Register as the active RSX backend */
    rsx_set_backend(&s_null_backend);

    printf("[RSX null] Window created: %ux%u\n", width, height);
    return 0;
}

void rsx_null_backend_shutdown(void)
{
    if (s_state.hwnd) {
        ReleaseDC(s_state.hwnd, s_state.hdc);
        DestroyWindow(s_state.hwnd);
        s_state.hwnd = NULL;
    }
    rsx_set_backend(NULL);
    printf("[RSX null] Backend shut down after %llu frames\n",
           (unsigned long long)s_state.frame_count);
}

int rsx_null_backend_pump_messages(void)
{
    MSG msg;
    /* LD_PUMP_STATS=1 (debug): time spent here, calls and messages, every 5 s. */
    static int pst = -1; static LARGE_INTEGER pf, p0; static double pacc; static unsigned pcalls, pmsgs; static ULONGLONG plast;
    if (pst < 0) { pst = getenv("LD_PUMP_STATS") ? 1 : 0; QueryPerformanceFrequency(&pf); }
    if (pst) QueryPerformanceCounter(&p0);
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT)
            return -1;
        if (pst) pmsgs++;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    if (pst) { LARGE_INTEGER p1; QueryPerformanceCounter(&p1); pacc += (double)(p1.QuadPart - p0.QuadPart) * 1e3 / (double)pf.QuadPart; pcalls++;
               ULONGLONG nw = GetTickCount64(); if (!plast) plast = nw;
               if (nw - plast >= 5000) { fprintf(stderr, "[pump] %.1f calls/s, %.1f msgs/s, %.3f ms/s in PeekMessage loop\n",
                   pcalls * 1000.0 / (nw - plast), pmsgs * 1000.0 / (nw - plast), pacc * 1000.0 / (nw - plast)); pacc = 0; pcalls = pmsgs = 0; plast = nw; } }
    /* RPCS3-style caption, once a second: guest FPS (flips), draws in the last
     * live-draw frame, window size. Here on the window's own thread, so the
     * WM_SETTEXT never blocks the renderer. */
    ULONGLONG now = GetTickCount64();
    if (s_state.hwnd && now - s_state.title_time >= 1000) {
        extern u32 rsx_live_draw_get_last_draws(void);
        extern double rsx_live_draw_get_present_fps(void);
        extern u32 rsx_live_draw_get_res_scale_q(void);
        /* Live draw owns presentation (and end_frame never runs) when enabled. */
        double fps = rsx_live_draw_get_present_fps();
        if (fps <= 0.0)
            fps = (s_state.frame_count - s_state.title_frames) * 1000.0 /
                  (double)(now - s_state.title_time);
        char tb[256];
        snprintf(tb, sizeof(tb), "%s | FPS: %.2f | draws: %u | %ux%u", s_state.title, fps,
                 rsx_live_draw_get_last_draws(), s_state.width, s_state.height);
        /* The size above is the game's own framebuffer; with a higher internal resolution (fix 74)
         * say what is really rendered (GitHub #19: a 4x run read "1280x720"). */
        const u32 rq = rsx_live_draw_get_res_scale_q();   /* quarters (fix 108) */
        if (rq > 4)
            snprintf(tb + strlen(tb), sizeof(tb) - strlen(tb), " x%g = %ux%u", rq / 4.0,
                     (s_state.width * rq + 2u) / 4u, (s_state.height * rq + 2u) / 4u);
#ifndef PS3RECOMP_UWP
        SetWindowTextA(s_state.hwnd, tb);   /* DESKTOP-family; see rsx_d3d12_backend.c */
#else
        (void)tb;
#endif
        s_state.title_frames = s_state.frame_count;
        s_state.title_time = now;
    }
    return s_state.window_closed ? -1 : 0;
}

/* Ported from caner (canersaka) Yakuza-Dead-Souls-EX: the live NV4097->D3D12
 * engine binds its swap chain to this window and then owns presentation, so it
 * needs the HWND and a way to silence the GDI present underneath it. */
void* rsx_null_backend_get_hwnd(void)
{
    return (void*)s_state.hwnd;
}

void rsx_null_backend_suppress_present(int on)
{
    s_present_suppressed = on;
}

#else /* !_WIN32 */

/* ---------------------------------------------------------------------------
 * Headless software backend
 *
 * No window and no GPU: the RSX target is a plain u32 framebuffer in host
 * memory, and triangles are filled on the CPU. That is enough to answer the
 * one question this backend exists to answer -- did the guest's command
 * stream actually reach a backend and produce the pixels it asked for -- on
 * any platform, including a CI runner with no display and no GPU driver.
 *
 * Linux has no real backend yet (Metal is Apple-only, D3D12 Windows-only), so
 * without this ps3recomp_host cannot be built or run there at all and the
 * whole cellGcm -> RSX -> backend bridge goes unexercised on the platform.
 *
 * ponytail: flat-shaded triangles from the first vertex's colour, no blending,
 * no stencil, no clipping beyond the framebuffer bounds, and the viewport is
 * the whole target. It is a correctness probe, not a renderer. Anything more
 * belongs in a real backend.
 *
 * It does keep a depth buffer, because draw ORDER is one of the things the
 * probe has to be able to answer: without one it draws in submission order and
 * cannot tell a working depth test from a missing one.
 * -----------------------------------------------------------------------*/

#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include <stdlib.h>

typedef struct {
    u32* fb;                /* width * height, 0x00RRGGBB          */
    float* depth;           /* width * height, window z in [0,1]   */
    u32  width, height;
    u32  clear_argb;        /* last NV4097_SET_COLOR_CLEAR_VALUE   */
    u32  last_present;      /* centre pixel of the last presented frame */
    int  presented;
    const rsx_state* state; /* live state, for the draw path       */

    /* One decoded texture unit. The point is not to be a sampler but to
     * prove the shared RSX texture path end to end -- layout, deswizzle,
     * channel order -- on a platform with no GPU at all. */
    u8*  tex;               /* decoded RGBA rows, tex_pitch * tex_h  */
    u32  tex_w, tex_h, tex_pitch;
    int  tex_ready;
} NullSoftState;

static NullSoftState s_soft;

/* RSX_NULL_NO_RASTER=1: no software rasterizing, clearing or texture decoding, so a headless
 * run measures the game, not this backend (at Boletaria they were ~60% of the CPU time). */
static int null_no_raster(void)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("RSX_NULL_NO_RASTER"); off = e && e[0] == '1'; }
    return off;
}

static void nullsw_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    if (null_no_raster()) return;
    (void)ud; (void)stencil;                      /* no stencil buffer here */
    s_soft.clear_argb = color;
    /* CLEAR_SURFACE bits: 0x01 depth, 0x02 stencil, 0xF0 the four colour
     * channels. rsx_commands.c decoded `depth` out of ZSTENCIL_CLEAR_VALUE's
     * top 24 bits, so it is already the [0,1] value to store. */
    if (s_soft.depth && (flags & 0x01u))
        for (u32 i = 0; i < s_soft.width * s_soft.height; i++) s_soft.depth[i] = depth;
    if (!s_soft.fb || !(flags & 0xF0u)) return;   /* colour bits only */
    u32 rgb = color & 0x00FFFFFFu;
    for (u32 i = 0; i < s_soft.width * s_soft.height; i++) s_soft.fb[i] = rgb;
}

static void nullsw_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud; s_soft.state = state;
}

static void nullsw_set_vertex_attribs(void* ud, const rsx_state* state)
{
    (void)ud; s_soft.state = state;
}

/* NDC -> framebuffer pixels, plus the window z the depth test compares. The
 * guest's clip-space position is divided by w (1.0 for the identity-transform
 * case) and mapped over the whole target; see the ponytail note above about
 * the viewport. z/w is already the [0,1] depth on this hardware, as it is in
 * D3D and Metal, so it needs no remapping. */
static void ndc_to_px(const float p[4], float* sx, float* sy, float* sz)
{
    float w = (p[3] != 0.0f) ? p[3] : 1.0f;
    *sx = ( p[0] / w * 0.5f + 0.5f) * (float)s_soft.width;
    *sy = (-p[1] / w * 0.5f + 0.5f) * (float)s_soft.height;
    *sz = p[2] / w;
}

/* The NV4097 depth function is the GL enum, 0x200 NEVER .. 0x207 ALWAYS.
 * Anything unrecognised passes, as it does in the D3D12 backend's gcm_cmp --
 * including the 1 rsx_state_init seeds the register with. */
static int depth_passes(u32 func, float src, float dst)
{
    switch (func) {
    case 0x0200: return 0;              /* NEVER    */
    case 0x0201: return src <  dst;     /* LESS     */
    case 0x0202: return src == dst;     /* EQUAL    */
    case 0x0203: return src <= dst;     /* LEQUAL   */
    case 0x0204: return src >  dst;     /* GREATER  */
    case 0x0205: return src != dst;     /* NOTEQUAL */
    case 0x0206: return src >= dst;     /* GEQUAL   */
    default:     return 1;              /* ALWAYS   */
    }
}

static u32 colour_of(const float c[4])
{
    float r = c[0] < 0 ? 0 : (c[0] > 1 ? 1 : c[0]);
    float g = c[1] < 0 ? 0 : (c[1] > 1 ? 1 : c[1]);
    float b = c[2] < 0 ? 0 : (c[2] > 1 ? 1 : c[2]);
    return ((u32)(r * 255.0f + 0.5f) << 16) |
           ((u32)(g * 255.0f + 0.5f) <<  8) |
            (u32)(b * 255.0f + 0.5f);
}

/* Decode the bound guest texture once, through the same rsx_texture_layout /
 * rsx_texture_decode the D3D12 backend uses. Only unit 0 is kept: this exists
 * to check that path produces the right pixels, not to be a texture cache. */
static void nullsw_bind_texture(void* ud, u32 unit, const rsx_texture_state* t)
{
    (void)ud;
    if (unit != 0 || !t || null_no_raster()) return;

    /* CONTROL0 bit 31 is the unit enable. A disabled unit unbinds. */
    if (!(t->control0 & 0x80000000u) || !t->offset) { s_soft.tex_ready = 0; return; }

    u32 w = (t->image_rect >> 16) & 0xFFFFu;
    u32 h =  t->image_rect        & 0xFFFFu;
    if (!w || !h || w > 4096u || h > 4096u) { s_soft.tex_ready = 0; return; }

    /* SET_TEXTURE_FORMAT as a title writes it: bits [1:0] are the location
     * (1 = local, 2 = main), [15:8] the format byte with its LN/UN flags.
     * The offset is a plain RSX offset. This used to read the format byte
     * from the low bits and a location flag from bit 31 of the offset --
     * a convention only this backend and the host harness shared; the
     * D3D12 backend, which has met real titles, decodes the register. */
    u32 ea = cellGcmResolveLocated((t->format & 3u) == 1u, t->offset);
    if (!vm_base || ea == 0xFFFFFFFFu) { s_soft.tex_ready = 0; return; }
    const u32 fmt = (t->format >> 8) & 0xFFu;

    rsx_tex_layout tl;
    rsx_texture_layout(fmt, w, h, &tl);
    if (tl.compressed) { s_soft.tex_ready = 0; return; }   /* no BC decode here */

    u32 pitch = w * 4u;
    u8* buf = (u8*)realloc(s_soft.tex, (size_t)pitch * h);
    if (!buf) { s_soft.tex_ready = 0; return; }
    s_soft.tex = buf;

    if (tl.fmt == RSX_TEXFMT_R8G8B8A8) {
        rsx_texture_decode(buf, pitch, vm_base + ea, w, h, &tl,
                           rsx_texture_argb_is_rgba());
    } else {
        /* Narrower formats decode to their own width; splay them to RGBA so
         * sampling below has one layout to read. */
        u32 srcp = tl.row_bytes;
        u8* tmp = (u8*)malloc((size_t)srcp * h);
        if (!tmp) { s_soft.tex_ready = 0; return; }
        rsx_texture_decode(tmp, srcp, vm_base + ea, w, h, &tl, 0);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                const u8* sp = tmp + (size_t)y * srcp + (size_t)x * tl.bytes_per_texel;
                u8* dp = buf + (size_t)y * pitch + (size_t)x * 4u;
                dp[0] = sp[0];
                dp[1] = tl.bytes_per_texel > 1 ? sp[1] : sp[0];
                dp[2] = tl.bytes_per_texel > 2 ? sp[2] : sp[0];
                dp[3] = 255;
            }
        free(tmp);
    }

    s_soft.tex_w = w; s_soft.tex_h = h; s_soft.tex_pitch = pitch;
    s_soft.tex_ready = 1;
}

/* Nearest-neighbour point sample, wrapping. No filtering, no mip levels, no
 * addressing modes: the guest UVs in the harness land inside [0,1). */
static u32 sample_tex(float u, float v)
{
    if (!s_soft.tex_ready) return 0xFF00FFu;         /* magenta = not bound */
    long sx = (long)(u * (float)s_soft.tex_w);
    long sy = (long)(v * (float)s_soft.tex_h);
    sx %= (long)s_soft.tex_w; if (sx < 0) sx += (long)s_soft.tex_w;
    sy %= (long)s_soft.tex_h; if (sy < 0) sy += (long)s_soft.tex_h;
    const u8* px = s_soft.tex + (size_t)sy * s_soft.tex_pitch + (size_t)sx * 4u;
    return ((u32)px[0] << 16) | ((u32)px[1] << 8) | (u32)px[2];
}

/* Bounding-box scan with the three edge functions; fills when a pixel centre
 * is on the same side of all three edges, so winding does not matter. */
static void fill_triangle(const float a[4], const float b[4], const float c[4],
                          u32 rgb, const float uv[3][4], int textured)
{
    float ax, ay, az, bx, by, bz, cx, cy, cz;
    ndc_to_px(a, &ax, &ay, &az);
    ndc_to_px(b, &bx, &by, &bz);
    ndc_to_px(c, &cx, &cy, &cz);

    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (area == 0.0f) return;                       /* degenerate */
    const float inv = 1.0f / area;                  /* barycentric scale */

    /* Depth writes need the test enabled, exactly as on the hardware: with
     * SET_DEPTH_TEST_ENABLE off the RSX writes no depth whatever the mask
     * says, and both real backends express that the same way. */
    const rsx_state* dst = s_soft.state;
    const int ztest  = s_soft.depth && dst && dst->depth_test_enable;
    const int zwrite = ztest && dst->depth_mask;
    const u32 zfunc  = dst ? dst->depth_func : 0u;

    /* Bounding box. Plain casts truncate toward zero rather than flooring,
     * which only differs for negative coordinates -- and those clamp to 0 on
     * the next line anyway. +1 on the max side covers the truncation. Keeps
     * this file off libm. */
    float lox = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx);
    float hix = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
    float loy = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy);
    float hiy = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);

    long x0 = (long)lox,       y0 = (long)loy;
    long x1 = (long)hix + 1,   y1 = (long)hiy + 1;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > (long)s_soft.width)  x1 = (long)s_soft.width;
    if (y1 > (long)s_soft.height) y1 = (long)s_soft.height;

    for (long y = y0; y < y1; y++) {
        for (long x = x0; x < x1; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
            float w1 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
            float w2 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
            int neg = (w0 < 0) || (w1 < 0) || (w2 < 0);
            int pos = (w0 > 0) || (w1 > 0) || (w2 > 0);
            if (neg && pos) continue;               /* outside */

            /* Barycentric weights fall out of the same edge functions, so
             * interpolating costs nothing extra. Screen-space rather than
             * perspective-correct: the probe's geometry is drawn in a plane,
             * where the two agree. */
            float la = w1 * inv, lb = w2 * inv, lc = w0 * inv;

            if (ztest) {
                float z = la * az + lb * bz + lc * cz;
                float* zp = &s_soft.depth[(u32)y * s_soft.width + (u32)x];
                if (!depth_passes(zfunc, z, *zp)) continue;
                if (zwrite) *zp = z;
            }

            u32 out = rgb;
            if (textured) {
                float u = la * uv[0][0] + lb * uv[1][0] + lc * uv[2][0];
                float v = la * uv[0][1] + lb * uv[1][1] + lc * uv[2][1];
                out = sample_tex(u, v);
            }
            s_soft.fb[(u32)y * s_soft.width + (u32)x] = out;
        }
    }
}

/* Map sequence position -> guest vertex index, expanding the primitives the
 * hardware has and a triangle list does not. Returns the triangle count and
 * writes 3 indices per triangle through `emit`. */
static void draw_prim(u32 prim, u32 first, u32 count)
{
    const rsx_state* st = s_soft.state;
    if (!st || !s_soft.fb || count < 3) return;
    if (null_no_raster()) return;

    /* Position is attribute 0 and diffuse colour attribute 3 -- the same slots
     * the D3D12 and Metal fallback paths assume. */
    /* Texture coordinates are attribute 8 (texcoord0), the slot the D3D12 and
     * Metal fetch paths also read. A draw is textured when a texture is bound
     * AND that attribute is actually supplied. */
    const int textured = s_soft.tex_ready && st->vertex_attribs[8].enabled;

    #define TRI(i0, i1, i2) do {                                        \
        float p0[4], p1[4], p2[4], col[4], uv[3][4];                    \
        rsx_fetch_attrib(st, 0, (i0), p0);                              \
        rsx_fetch_attrib(st, 0, (i1), p1);                              \
        rsx_fetch_attrib(st, 0, (i2), p2);                              \
        rsx_fetch_attrib(st, 3, (i0), col);                             \
        rsx_fetch_attrib(st, 8, (i0), uv[0]);                           \
        rsx_fetch_attrib(st, 8, (i1), uv[1]);                           \
        rsx_fetch_attrib(st, 8, (i2), uv[2]);                           \
        fill_triangle(p0, p1, p2, colour_of(col), uv, textured);        \
    } while (0)

    switch (prim) {
    case RSX_PRIMITIVE_TRIANGLES:
        for (u32 i = 0; i + 2 < count; i += 3)
            TRI(first + i, first + i + 1, first + i + 2);
        break;
    case RSX_PRIMITIVE_TRIANGLE_STRIP:
        for (u32 i = 0; i + 2 < count; i++)
            TRI(first + i, first + i + 1 + (i & 1), first + i + 2 - (i & 1));
        break;
    case RSX_PRIMITIVE_TRIANGLE_FAN:
    case RSX_PRIMITIVE_POLYGON:
        for (u32 i = 1; i + 1 < count; i++)
            TRI(first, first + i, first + i + 1);
        break;
    case RSX_PRIMITIVE_QUADS:
        for (u32 i = 0; i + 3 < count; i += 4) {
            TRI(first + i, first + i + 1, first + i + 2);
            TRI(first + i, first + i + 2, first + i + 3);
        }
        break;
    case RSX_PRIMITIVE_QUAD_STRIP:
        for (u32 i = 0; i + 3 < count; i += 2) {
            TRI(first + i,     first + i + 1, first + i + 3);
            TRI(first + i,     first + i + 3, first + i + 2);
        }
        break;
    default:
        break;   /* points and lines contribute no coverage here */
    }
    #undef TRI
}

static void nullsw_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    (void)ud;
    draw_prim(primitive, first, count);
}

static void nullsw_draw_indexed(void* ud, u32 primitive, u32 offset, u32 count)
{
    /* ponytail: index buffers are not read; the probe's geometry is
     * non-indexed. A backend that needs them reads them for real. */
    (void)ud; (void)primitive; (void)offset; (void)count;
}

static void nullsw_present(void* ud, u32 buffer_id)
{
    (void)ud; (void)buffer_id;
    if (!s_soft.fb) return;
    s_soft.last_present =
        s_soft.fb[(s_soft.height / 2) * s_soft.width + s_soft.width / 2];
    s_soft.presented++;
}

static rsx_backend s_nullsw_backend = {
    .userdata          = &s_soft,
    .set_render_target = nullsw_set_render_target,
    .set_vertex_attribs= nullsw_set_vertex_attribs,
    .clear             = nullsw_clear,
    .bind_texture      = nullsw_bind_texture,
    .draw_arrays       = nullsw_draw_arrays,
    .draw_indexed      = nullsw_draw_indexed,
    .present           = nullsw_present,
};

int rsx_null_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_soft, 0, sizeof(s_soft));
    s_soft.width  = width  ? width  : 1280;
    s_soft.height = height ? height : 720;
    s_soft.fb = (u32*)calloc((size_t)s_soft.width * s_soft.height, sizeof(u32));
    if (!s_soft.fb) return -1;
    /* The far plane, not calloc's zero: zero is the NEAR plane, so a guest
     * that enables the depth test before its first depth clear would draw
     * nothing at all under LESS. */
    s_soft.depth = (float*)malloc((size_t)s_soft.width * s_soft.height * sizeof(float));
    if (!s_soft.depth) { free(s_soft.fb); s_soft.fb = NULL; return -1; }
    for (u32 i = 0; i < s_soft.width * s_soft.height; i++) s_soft.depth[i] = 1.0f;
    rsx_set_backend(&s_nullsw_backend);
    printf("[RSX null] headless software backend %ux%u (%s)\n",
           s_soft.width, s_soft.height, title ? title : "");
    return 0;
}

void rsx_null_backend_shutdown(void)
{
    rsx_set_backend(NULL);
    free(s_soft.fb);    s_soft.fb    = NULL;
    free(s_soft.depth); s_soft.depth = NULL;
    free(s_soft.tex);   s_soft.tex   = NULL;
    s_soft.tex_ready = 0;
}

/* Headless has no event queue and no window to close. */
int rsx_null_backend_pump_messages(void) { return 0; }

void rsx_null_backend_present(void) { nullsw_present(NULL, 0); }
void* rsx_null_backend_get_hwnd(void) { return 0; }
void  rsx_null_backend_suppress_present(int on) { (void)on; }

u32 rsx_null_backend_debug_color(void) { return s_soft.clear_argb; }

u32 rsx_null_backend_readback_center(void)
{
    /* 0 means "nothing presented yet", so give a presented black pixel a
     * non-zero alpha the way a real drawable readback would. */
    return s_soft.presented ? (0xFF000000u | s_soft.last_present) : 0u;
}

u32 rsx_null_backend_guest_draws(void) { return 0; }

#endif /* _WIN32 */
