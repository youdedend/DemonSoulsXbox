/*
 * ps3recomp - cellPad HLE implementation
 *
 * Reads real gamepad input from the host and translates to PS3 pad format.
 *
 * Backend selection:
 *   - Windows default: XInput, loaded at run time from System32 (XInput1_4.dll,
 *     XInput1_3.dll, XInput9_1_0.dll); no XInput DLL means no pads
 *   - Everywhere else / if PS3RECOMP_PAD_USE_SDL2 is defined: SDL2 GameController
 *
 * Define PS3RECOMP_PAD_USE_SDL2 to force SDL2 backend on Windows.
 *
 * Off Windows the keyboard and mouse drive port 0 as well, together with any
 * controller on it: the window (tools/host_window, or the Metal backend's
 * own) records them in a ps3_host_input block (ps3emu/host_input.h) and
 * PS3_INPUT_MAP rebinds them (pad_input_map.h). Environment, all optional:
 *
 *   PS3_INPUT_MAP=<file>        bindings for keyboard, mouse buttons and
 *                               controller, and the [mouse] settings
 *   PS3_INPUT_MODE=both|controller|keyboard   what drives the game (both)
 *   PS3_MOUSE=0                 no mouse camera (and no mouse buttons)
 *   PS3_MOUSE_SENS=<f>          mouse camera speed (1.0)
 *   PS3_MOUSE_INVERT_X=1, PS3_MOUSE_INVERT_Y=1
 *   PS3_MOUSE_DEADZONE=<0-120>  first stick step past centre (30)
 *   PS3_MOUSE_CAPTURE=0         no cursor capture: motion counts whenever
 *                               the window is key
 *   PS3_PAD_SDL=0               ignore physical controllers
 *   PS3_RUMBLE=0, PS3_RUMBLE_STRENGTH=<0-200>, PS3_RUMBLE_LOG=1   vibration
 *   PAD_STICK_DEADZONE_PCT=<0-30>, PAD_CAMERA_SENSITIVITY=<50-150>
 *   PAD_CAMERA_INVERT_X=1, PAD_CAMERA_INVERT_Y=1   Xbox pad camera response
 */

#include <time.h>
#include "cellPad.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <ctype.h>   /* toupper: PAD_KEYS */
#include <math.h>
#include "../../runtime/platform/win32_compat.h"   /* GetTickCount64 on POSIX */
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host */
#include "ps3emu/log_first.h"
#include "ps3emu/host_input.h"            /* keyboard/mouse state from the window */
#include "ps3_sdl_lock.h"                  /* SDL is also pumped by the window thread */
#include "../video/rsx_menu.h"             /* L3+R3 menu state shared with rsx_hud.c */
#include "../video/des_live_visuals.h"     /* Round 75: live display state (defined below, read by the renderer) */
#include "pad_input_map.h"                /* PS3_INPUT_MAP: keyboard/mouse/controller bindings */
#include "modmenu_input.h"                /* Demon's Souls mod menu (DES_MODMENU): chord, stale buttons, menu edges */
extern unsigned long long ps3_qpc_us(void);   /* cellGcmSys.c: the shared log clock (us) */

/* L3+R3 in-game menu (owner request 2026-12-12): state lives here (the
 * XInput poll drives it); XboxShell's frame loop consumes the request.
 * Unconditional file scope on purpose -- the definitions below sit inside
 * the desktop-only keyboard block and vanish on UWP (link error in run
 * 48930228132), while rsx_hud.c and the shell reference them there too. */
rsx_menu_state g_rsx_menu = { 0, 0, 0 };
volatile int g_ds_menu_direct_boot_off_request = 0;

/* PAD_CLOCK=flips: PAD_SCRIPT and PAD_STICK times count guest flips instead of
 * wall-clock seconds. A loaded machine runs a title at a third of its usual
 * frame rate, and a wall-clock schedule then presses START on the logos; a
 * flip schedule replays the same screens however slow the run is. */
extern u32 cellGcm_flip_request_count(void);
static double pad_clock(unsigned long long t0_ms)
{
    static int flips = -1;
    if (flips < 0) { const char* e = getenv("PAD_CLOCK"); flips = e && !strcmp(e, "flips"); }
    return flips ? (double)cellGcm_flip_request_count()
                 : (double)(GetTickCount64() - t0_ms) / 1000.0;
}

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_PAD_USE_SDL2)
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_XINPUT 0
#elif defined(_WIN32)
  /* UWP links xinputuap.lib directly (see pad_xinput_load), so it takes the
   * same XInput backend as desktop Windows. */
  #define PAD_BACKEND_SDL2  0
  #define PAD_BACKEND_XINPUT 1
#else
  #define PAD_BACKEND_SDL2  1
  #define PAD_BACKEND_XINPUT 0
#endif

#if PAD_BACKEND_XINPUT
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  /* Types only. The exe must not import an XInput DLL: MinGW's libxinput is
   * xinput1_3.dll, which only the DirectX June 2010 redistributable installs,
   * so on a stock Windows 10/11 the exe did not start (0xC0000135). The DLL is
   * loaded at run time instead, see pad_xinput_load(). */
  #include <xinput.h>
#endif

#if !defined(_WIN32) || defined(PS3RECOMP_UWP)
/* The keyboard / mouse layer further down is Win32 (raw input, the game window's
 * HWND). Off Windows -- and under UWP, where there is no Win32 window or raw
 * input either -- the lifted code's hooks into that layer answer "no
 * hotkeys, no mouse look"; the menu mouse has its own form below (off Windows,
 * "Menus"). Under UWP the controller is XInput (xinputuap.lib); the shell
 * fills the ps3_host_input block from CoreWindow for any keyboard that is
 * attached, and there is no mouse. */
int  ps3_host_hotkey(int vk) { (void)vk; return 0; }
void ps3_host_title_suffix(const char* s) { (void)s; }
void ps3_host_mouse_look_frame(void) {}
int  ps3_host_mouse_look_take(int* dx, int* dy) { if (dx) *dx = 0; if (dy) *dy = 0; return 0; }
int  ps3_host_mouse_look_pending(void) { return 0; }
int  ps3_host_start_key_text(char* out, int cap) { if (!out || cap < 6) return 0; memcpy(out, "ENTER", 6); return 1; }   /* mac/input.toml: start = Return */
/* Buttons the title's own port code holds (DES_SKIP_INTRO, NOTES fix 96); defined in the Win32
 * keyboard block on Windows, read by the shared poll on every host. */
volatile unsigned g_ps3_pad_inject;
#endif

#if PAD_BACKEND_SDL2
  #include <SDL2/SDL.h>
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

#define PAD_MAX_HOST_PORTS  4  /* XInput supports max 4; SDL may support more */

/* ps3_host_pad_debug counters: the shared poll path still reads them when the
 * Windows keyboard block (which re-declares these inside its _WIN32 region) is
 * not built, so they must be visible on every backend. */
static int s_dbg_mdx, s_dbg_mdy, s_dbg_kb, s_dbg_polls;

typedef struct {
    int  connected;
    u16  buttons;           /* CELL_PAD_CTRL_* bitmask */
    u8   analog_lx;         /* 0-255, center=128 */
    u8   analog_ly;
    u8   analog_rx;
    u8   analog_ry;
    u8   trigger_l2;        /* 0-255 */
    u8   trigger_r2;        /* 0-255 */
    /* Pressure-sensitive face buttons (0-255) */
    u8   press_right;
    u8   press_left;
    u8   press_up;
    u8   press_down;
    u8   press_triangle;
    u8   press_circle;
    u8   press_cross;
    u8   press_square;
    u8   press_l1;
    u8   press_r1;
} PadHostState;

static int           s_pad_initialized = 0;
static u32           s_max_connect = 0;
static u32           s_port_setting[CELL_PAD_MAX_PORT_NUM];
static PadHostState  s_host_state[PAD_MAX_HOST_PORTS];
/* Per-port "a report has arrived since your last read" flag; see cellPadGetData. */
static int s_data_fresh[PAD_MAX_HOST_PORTS];

static unsigned long long pad_now_ms(void);

/* ASCII case-insensitive equality (no strcasecmp on Windows). */
static inline int pad_str_ieq(const char* a, const char* b)
{
    for (; *a && *b; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return *a == *b;
}

/* PS3_INPUT_MAP=<file>: which keys, mouse buttons and controller buttons
 * drive which PS3 controls, and the mouse camera's settings (the format is
 * in pad_input_map.h). Read once, at the first cellPadInit (or the first
 * poll); with no file, or for whatever it leaves out, the built-in layout in
 * pim_defaults applies. */
static PadInputMap s_map;
static volatile int s_map_state;   /* 0 not loaded, 1 loaded */

static void pad_map_load(void)
{
    if (s_map_state) return;
    const char* path = getenv("PS3_INPUT_MAP");
    if (path && *path) {
        if (pim_load_file(&s_map, path, stderr))
            fprintf(stderr, "[cellPad] input map %s: %d change(s) from the defaults, %d name(s) ignored\n",
                    path, s_map.n_set, s_map.n_warnings);
        else
            fprintf(stderr, "[cellPad] input map %s: cannot open, using the default layout\n", path);
    } else {
        pim_defaults(&s_map);
    }
    __atomic_store_n(&s_map_state, 1, __ATOMIC_RELEASE);
}

static inline const PadInputMap* pad_map(void)
{
    if (!__atomic_load_n(&s_map_state, __ATOMIC_ACQUIRE)) pad_map_load();
    return &s_map;
}

/* A stick axis from its two direction controls: `base` (centre, or the
 * physical stick) when neither is held, otherwise full deflection (both held
 * = 127, as two opposite keys always gave). */
static inline int pad_dir_axis(uint32_t ctl, int neg, int pos, int base)
{
    const int n = (ctl >> neg) & 1, p = (ctl >> pos) & 1;
    if (!n && !p) return base;
    return 128 + (p ? 127 : 0) - (n ? 128 : 0);
}

/* The window's keyboard/mouse block (ps3emu/host_input.h). A local one until
 * the Metal backend attaches the window host's shared one; the backend's own
 * window fills the local one. */
static ps3_host_input  s_input_local;
static ps3_host_input* s_input = &s_input_local;
ps3_host_input* ps3_pad_host_input(void) { return __atomic_load_n(&s_input, __ATOMIC_ACQUIRE); }
void ps3_pad_host_input_attach(ps3_host_input* in)
{
    __atomic_store_n(&s_input, in ? in : &s_input_local, __ATOMIC_RELEASE);
}

#if PAD_BACKEND_SDL2
/* PS3 port i's controller, by SDL instance id (-1 = none); the port keeps the
 * GUID of the last one it had so that pad gets the same port back. */
static SDL_GameController* s_sdl_controllers[PAD_MAX_HOST_PORTS];
static SDL_JoystickID      s_sdl_ids[PAD_MAX_HOST_PORTS] = { -1, -1, -1, -1 };
static SDL_JoystickGUID    s_sdl_last_guid[PAD_MAX_HOST_PORTS];
static int                 s_sdl_had[PAD_MAX_HOST_PORTS];
static unsigned long long  s_sdl_scan_ms;   /* last device-list scan (pad_now_ms) */
static int s_sdl_inited = 0;
#endif

/* A port with no device behind it: nothing pressed and both sticks CENTRED.
 * Zero is not neutral for a stick -- 0 is full deflection up / left. Port 0 is
 * served even with no device (see cellPadGetData), and with the SDL2 backend
 * and no controller plugged in its state was the zeroed array: every title
 * read both sticks pushed to the top-left corner. Twisted Metal's car drove
 * itself in circles and its chase camera pitched up at the sky, so the
 * player's own vehicle left the screen within seconds of a match starting.
 * A pad unplugged mid-game kept its last report the same way. */
static void pad_host_release(PadHostState* hs)
{
    memset(hs, 0, sizeof(*hs));
    hs->analog_lx = hs->analog_ly = 128;
    hs->analog_rx = hs->analog_ry = 128;
}

/* One poll at a time: the guest polls from several threads, and a poll that
 * opens or closes a controller must not race another one using it.
 * cellPadSetActDirect takes it too (it talks to the controller). */
#ifdef _WIN32
  #define pad_yield() Sleep(0)
#else
  #include <sched.h>
  #define pad_yield() sched_yield()
#endif
static volatile char s_poll_lock;
static int  pad_lock_try(void) { return !__atomic_test_and_set(&s_poll_lock, __ATOMIC_ACQUIRE); }
static void pad_lock(void)     { while (!pad_lock_try()) pad_yield(); }
static void pad_unlock(void)   { __atomic_clear(&s_poll_lock, __ATOMIC_RELEASE); }

/* CELL_PAD_STATUS_ASSIGN_CHANGES: a port whose reported connection changed
 * since the title last asked (cellPadGetInfo/GetInfo2/PeriphGetInfo), as
 * libpad reports a controller plugged in or taken away. */
static int s_port_reported[PAD_MAX_HOST_PORTS];
static int s_port_changed[PAD_MAX_HOST_PORTS];
static void pad_track_assign(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        const int on = s_host_state[i].connected || i == 0;   /* port 0: the virtual pad */
        if (on != s_port_reported[i]) { s_port_reported[i] = on; s_port_changed[i] = 1; }
    }
}
static u32 pad_status_take(u32 port)
{
    if (port >= PAD_MAX_HOST_PORTS) return 0;
    const int ch = __atomic_exchange_n(&s_port_changed[port], 0, __ATOMIC_RELAXED);
    return ch ? CELL_PAD_STATUS_ASSIGN_CHANGES : 0;
}

/* ---------------------------------------------------------------------------
 * Rumble (cellPadSetActDirect)
 *
 * A DualShock 3 has two motors: the small one (motor[0]) is on or off, the
 * large one (motor[1]) takes 0-255. A title sets them and they stay that way
 * until it sets them again; some titles only call when the value changes.
 * SDL's rumble runs for a duration instead, so the last request per port is
 * kept and renewed from the pad poll while it is non-zero. If the title stops
 * polling (a hang, a closed window), the motors stop within
 * PAD_RUMBLE_HOLD_MS. Large -> the host's low-frequency motor, small -> the
 * high-frequency one, which is how DualShock 4, DualSense and Xbox pads are
 * laid out too.
 *
 *   PS3_RUMBLE=0                 no vibration at all
 *   PS3_RUMBLE_STRENGTH=0..200   percent applied to both motors (100); above
 *                                100 boosts a weak large-motor value, capped
 *                                at the motor's maximum
 *   PS3_RUMBLE_LOG=1             print every request the title makes
 * -------------------------------------------------------------------------*/

#define PAD_RUMBLE_HOLD_MS     1000   /* one SDL request lasts this long ... */
#define PAD_RUMBLE_RENEW_MS     400   /* ... and is renewed this often */

typedef struct {
    u16 lo, hi;                 /* what the host motors were last asked for */
    unsigned long long sent_ms; /* when (pad_now_ms), 0 = nothing to renew */
    int dirty;                  /* changed while a poll held the lock: the poll sends it */
} PadRumble;
static PadRumble s_rumble[PAD_MAX_HOST_PORTS];

/* Strength in percent from PS3_RUMBLE / PS3_RUMBLE_STRENGTH: 0 = off. */
static int pad_rumble_strength_from(const char* on, const char* strength)
{
    if (on && on[0] == '0' && on[1] == 0) return 0;
    if (!strength || !*strength) return 100;
    char* end = NULL;
    long v = strtol(strength, &end, 10);
    if (end == strength) return 100;
    if (v < 0) v = 0;
    if (v > 200) v = 200;
    return (int)v;
}

static int s_rumble_pct = -1;
static int pad_rumble_strength(void)
{
    int s = s_rumble_pct;
    if (s < 0) {
        s = pad_rumble_strength_from(getenv("PS3_RUMBLE"), getenv("PS3_RUMBLE_STRENGTH"));
        if (s != 100) fprintf(stderr, "[cellPad] rumble %s%d%%\n", s ? "strength " : "off ", s);
        s_rumble_pct = s;
    }
    return s;
}

/* The two host motor levels (0-65535) for a PS3 actuator request, at `pct`
 * percent strength. */
static void pad_rumble_levels(u8 small_on, u8 large, int pct, u16* lo, u16* hi)
{
    unsigned long l = (unsigned long)large * 257ul * (unsigned long)pct / 100ul;
    unsigned long h = small_on ? 65535ul * (unsigned long)pct / 100ul : 0;
    *lo = (u16)(l > 65535ul ? 65535ul : l);
    *hi = (u16)(h > 65535ul ? 65535ul : h);
}

/* ---- Round 75: live visuals (the L3+Select Display page). One definition, here: see ../video/des_live_visuals.h.
 * A short lock guards the struct. Holders only copy a few ints, so a spin is enough. */
#if defined(_WIN32)
static volatile LONG s_dlv_lock;
#define DLV_LOCK()   while (InterlockedCompareExchange(&s_dlv_lock, 1, 0) != 0) YieldProcessor()
#define DLV_UNLOCK() InterlockedExchange(&s_dlv_lock, 0)
#else
#include <stdatomic.h>
static atomic_int s_dlv_lock;
#define DLV_LOCK()   while (atomic_exchange_explicit(&s_dlv_lock, 1, memory_order_acquire) != 0) ;
#define DLV_UNLOCK() atomic_store_explicit(&s_dlv_lock, 0, memory_order_release)
#endif
static DesLiveVisuals s_dlv;        /* guarded by s_dlv_lock */
static uint32_t       s_dlv_ver;    /* guarded by s_dlv_lock; bumped by every init and set */

static void dlv_defaults(DesLiveVisuals* d)
{
    memset(d, 0, sizeof *d);
    d->gamma_pct = 100;   /* 1.00 */
    d->hud = 2;           /* full slab, the stock default */
}

void des_live_visuals_init(int color, int aa, int sharpen, int gamma_pct, int fractured, int hud)
{
    DLV_LOCK();
    s_dlv.initialized = 1;
    s_dlv.color      = des_live_clamp(color, 0, 7);
    s_dlv.aa         = des_live_clamp(aa, 0, 1);
    s_dlv.sharpen    = des_live_clamp(sharpen, 0, 3);
    s_dlv.gamma_pct  = des_live_clamp(gamma_pct, 50, 200);
    s_dlv.fractured  = des_live_clamp(fractured, 0, 1);
    s_dlv.hud        = des_live_clamp(hud, 0, 2);
    s_dlv_ver++;
    DLV_UNLOCK();
}

int des_live_visuals_get(DesLiveVisuals* out, uint32_t* ver_out)
{
    int ok;
    DLV_LOCK();
    ok = s_dlv.initialized;
    if (out) {
        if (ok) *out = s_dlv;
        else dlv_defaults(out);
    }
    if (ver_out) *ver_out = s_dlv_ver;
    DLV_UNLOCK();
    return ok;
}

void des_live_visuals_set(const DesLiveVisuals* in)
{
    if (!in) return;
    DLV_LOCK();
    s_dlv.initialized = 1;
    s_dlv.color      = des_live_clamp(in->color, 0, 7);
    s_dlv.aa         = des_live_clamp(in->aa, 0, 1);
    s_dlv.sharpen    = des_live_clamp(in->sharpen, 0, 3);
    s_dlv.gamma_pct  = des_live_clamp(in->gamma_pct, 50, 200);
    s_dlv.fractured  = des_live_clamp(in->fractured, 0, 1);
    s_dlv.hud        = des_live_clamp(in->hud, 0, 2);
    s_dlv_ver++;
    DLV_UNLOCK();
}

int des_live_visuals_fractured(void)
{
    int f;
    DLV_LOCK();
    f = s_dlv.initialized ? s_dlv.fractured : -1;
    DLV_UNLOCK();
    return f;
}

/* ---------------------------------------------------------------------------
 * XInput backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_XINPUT

/* Every XInput pad has the Xbox layout (A B X Y, LB RB, LT RT): the renderer shows Xbox button icons for it
 * (rsx_tex_pack.c, Demon's Souls NOTES fix 163) while the pad is what was used last. A PlayStation pad reaches
 * XInput through DS4Windows or Steam Input, looking like an Xbox pad, but the real one is still on the HID list:
 * while a Sony game controller (USB vendor 054C) is connected, keep the PS3 icons. Checked every 2 s. */
int ps3_host_pad_is_xbox(void)
{
#ifdef PS3RECOMP_UWP
    /* UWP: raw input (GetRawInputDeviceList) is a desktop user32 API an
     * AppContainer process cannot import. On Xbox the connected controller is
     * always an Xbox pad, so the icon set is always the Xbox one. */
    return 1;
#else
    static ULONGLONG s_at;
    static int s_xbox = 1;
    const ULONGLONG now = GetTickCount64();
    if (s_at && now - s_at < 2000) return s_xbox;
    s_at = now;
    int sony = 0;
    UINT n = 0;
    if (GetRawInputDeviceList(NULL, &n, sizeof(RAWINPUTDEVICELIST)) == 0 && n && n < 512) {
        RAWINPUTDEVICELIST* l = (RAWINPUTDEVICELIST*)malloc(n * sizeof *l);
        if (l) {
            const UINT got = GetRawInputDeviceList(l, &n, sizeof(RAWINPUTDEVICELIST));
            for (UINT i = 0; i < got && got != (UINT)-1 && !sony; i++) {
                if (l[i].dwType != RIM_TYPEHID) continue;
                RID_DEVICE_INFO info;
                UINT sz = sizeof info;
                info.cbSize = sizeof info;
                if (GetRawInputDeviceInfoA(l[i].hDevice, RIDI_DEVICEINFO, &info, &sz) == (UINT)-1) continue;
                if (info.hid.dwVendorId == 0x054C && info.hid.usUsagePage == 1 &&
                    (info.hid.usUsage == 4 || info.hid.usUsage == 5))   /* joystick / game pad */
                    sony = 1;
            }
            free(l);
        }
    }
    if (s_xbox == sony)
        fprintf(stderr, "[pad] %s: %s button icons\n", sony ? "a PlayStation controller is connected" :
                "no PlayStation controller", sony ? "PS3" : "Xbox");
    s_xbox = !sony;
    return s_xbox;
#endif /* !PS3RECOMP_UWP */
}

/* Deadzone for analog sticks (same as XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) */
#define PAD_TRIGGER_THRESHOLD 30

/* XInput is resolved at run time. Only XInputGetState and XInputSetState are
 * called, and XInput9_1_0.dll exports both, so any of the three DLLs serves.
 * Loaded once, from System32 only (not the exe folder, the working directory
 * or PATH), and kept loaded until exit. No DLL, or one without the two entry
 * points, means every slot reads as unplugged. */
typedef DWORD (WINAPI *pad_xi_get_state_fn)(DWORD, XINPUT_STATE*);
typedef DWORD (WINAPI *pad_xi_set_state_fn)(DWORD, XINPUT_VIBRATION*);
static pad_xi_get_state_fn p_xi_get_state;
static pad_xi_set_state_fn p_xi_set_state;
static int s_xi_tried;

static int pad_xinput_load(void)
{
#ifdef PS3RECOMP_UWP
    /* UWP: XInput is provided by xinputuap.lib, linked at build time (the
     * xinputuap functions have the same names and signatures as the desktop
     * XInput ones). There is no DLL to LoadLibrary, and an AppContainer process
     * cannot import one dynamically. */
    if (s_xi_tried) return p_xi_get_state != NULL;
    s_xi_tried = 1;
    p_xi_get_state = XInputGetState;
    p_xi_set_state = XInputSetState;
    printf("[cellPad] XInput from xinputuap.lib\n");
    return 1;
#else
    static const wchar_t* const names[] = { L"XInput1_4.dll", L"XInput1_3.dll", L"XInput9_1_0.dll" };
    if (s_xi_tried) return p_xi_get_state != NULL;
    s_xi_tried = 1;
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++) {
        HMODULE m = LoadLibraryExW(names[k], NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        pad_xi_get_state_fn g;
        pad_xi_set_state_fn st;
        if (!m) continue;
        g  = (pad_xi_get_state_fn)(void (*)(void))GetProcAddress(m, "XInputGetState");
        st = (pad_xi_set_state_fn)(void (*)(void))GetProcAddress(m, "XInputSetState");
        if (!g || !st) { FreeLibrary(m); continue; }
        p_xi_get_state = g;
        p_xi_set_state = st;
        printf("[cellPad] XInput from %ls\n", names[k]);
        return 1;
    }
    printf("[cellPad] no XInput DLL (XInput1_4, XInput1_3, XInput9_1_0): no XInput pads\n");
    return 0;
#endif
}

/* One stick, both axes together: a RADIAL deadzone, then the rest of the throw
 * rescaled along the stick's direction, so a full push reads full in every
 * direction. Demon's Souls takes the magnitude sqrt(x^2 + y^2) through its own
 * 0.37 radial deadzone (func_001C3000); the old per-axis deadzone cut a full
 * diagonal to 0.86 of that and the knight walked instead of jogging
 * (demons-souls-recomp issues #42, #43, #22). The keyboard's diagonal (90, 90)
 * was already full. PAD_STICK_OUTER=<0.5-1> (0.95): a push this far out counts
 * as full, for round gates that stop short of 32767 on a diagonal. The shell's
 * Options profile supplies the deadzone and right-stick camera controls below.
 * PS3 Y is inverted vs XInput (up = 0). Reflect about 128 (256 - v), NOT
 * 255 - v: the latter turns a centered stick into 127, whose bits (0x7F)
 * alias SELECT+START and can make the guest self-exit. (via sagemono, PR #42) */
static short pad_xinput_deadzone(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char* e = getenv("PAD_STICK_DEADZONE_PCT");
        int pct = e && *e ? atoi(e) : 24;
        if (pct < 0 || pct > 30) pct = 24;
        cached = (32767 * pct) / 100;
    }
    return (short)cached;
}
static double pad_camera_sensitivity(void)
{
    static double cached = -1.0;
    if (cached < 0.0) {
        const char* e = getenv("PAD_CAMERA_SENSITIVITY");
        int pct = e && *e ? atoi(e) : 100;
        if (pct < 50 || pct > 150) pct = 100;
        cached = (double)pct / 100.0;
    }
    return cached;
}
static int pad_camera_invert(const char* name)
{
    static int invert_x = -1, invert_y = -1;
    int* cached = strcmp(name, "PAD_CAMERA_INVERT_X") == 0 ? &invert_x : &invert_y;
    if (*cached < 0) {
        const char* e = getenv(name);
        *cached = e && e[0] == '1' && e[1] == 0;
    }
    return *cached;
}
/* DES_FRACTURED=1: the left stick is inverted on X, and the right stick's X
 * inversion is toggled. Same parsing as pad_camera_invert(). Round 75: once the live visuals are initialised
 * (rsx_d3d12_on_game_launch), the Display page's Fractured Mode decides, so the sticks mirror at once. */
static int pad_fractured_mode(void)
{
    static int fractured = -1;
    const int live = des_live_visuals_fractured();
    if (live >= 0) return live;
    if (fractured < 0) {
        const char* e = getenv("DES_FRACTURED");
        /* Same rule as rsx_post_parse_fractured(): "1" or a case-insensitive "on". */
        fractured = e && ((e[0] == '1' && e[1] == 0) ||
                          ((e[0] == 'o' || e[0] == 'O') && (e[1] == 'n' || e[1] == 'N') && e[2] == 0));
    }
    return fractured;
}
static void pad_xinput_stick(short sx, short sy, short deadzone, double sensitivity,
                             int invert_x, int invert_y, u8* out_x, u8* out_y)
{
    static double outer = -1.0;
    if (outer < 0.0) {
        const char* e = getenv("PAD_STICK_OUTER");
        double o = e ? atof(e) : 0.95;
        outer = (o >= 0.5 && o <= 1.0) ? o : 0.95;
    }
    const double dz = (double)deadzone / 32767.0;
    const double x = (invert_x ? -(double)sx : (double)sx) / 32767.0;
    const double y = (invert_y ? -(double)sy : (double)sy) / 32767.0;
    const double r = sqrt(x * x + y * y);
    double s = 0.0;
    if (r > dz) {
        double m = ((r - dz) / (outer - dz)) * sensitivity;
        if (m > 1.0) m = 1.0;
        s = m / r;
    }
    int vx = 128 + (int)lround(x * s * 127.0);
    int vy = 128 + (int)lround(y * s * 127.0);
    if (vx < 1) vx = 1;
    if (vx > 255) vx = 255;
    if (vy < 1) vy = 1;
    if (vy > 255) vy = 255;
    *out_x = (u8)vx;
    *out_y = (u8)(256 - vy);
}

/* Keyboard fallback for port 0.
 *
 * The only backend here is XInput, so on a machine with no controller plugged
 * in a title gets a pad that is reported present and never presses anything --
 * it can be watched but not played. That is what The Simpsons Arcade Game hit:
 * it reached its attract loop and no input existed to start a game.
 *
 * Port 0 only. With no XInput pad there it is the whole pad; beside one its
 * keys are merged into the pad's state (pad_poll_keyboard). Keys are
 * read only while a window of THIS process is in the foreground, so typing in
 * another application does not drive the game. Set PAD_NO_KEYBOARD=1 to
 * disable it entirely.
 *
 * Arrows = d-pad, Z/X/A/S = cross/circle/square/triangle, Q/W = L1/R1,
 * 1/2 = L2/R2, Enter = START, Tab = SELECT. The left stick mirrors the d-pad
 * so a title that reads the stick instead is playable too. */
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
extern volatile long g_osk_host_window_open;   /* cellOskDialog.c: its text box is up */
static int pad_host_window_focused(void)
{
    /* The on-screen keyboard's text box belongs to this process too, but what is
     * typed there is a name, not WASD / E / Enter for the game. */
    if (g_osk_host_window_open) return 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return 0;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

/* PAD_KEY_SCRIPT="<sec>:<key>:<dur>,..." -- TEST input for the keyboard layouts: holds <key> (a
 * letter/digit or SPACE SHIFT CTRL TAB ENTER BACK UP DOWN LEFT RIGHT LMB RMB MMB F1) for <dur>
 * seconds from <sec> (PAD_CLOCK applies). It goes through the same mapping as real keys, and
 * while it is set the focus check is skipped, so a layout can be verified without sending
 * keystrokes to the desktop. */
static struct { double t, dur; int vk; } s_key_ev[64];
static int s_key_ev_n = -1;
static unsigned long long s_key_t0;
static int pad_vk_from_name(const char* s, size_t n)
{
    static const struct { const char* name; int vk; } names[] = {
        {"SPACE", VK_SPACE}, {"SHIFT", VK_LSHIFT}, {"CTRL", VK_LCONTROL}, {"TAB", VK_TAB},
        {"ENTER", VK_RETURN}, {"BACK", VK_BACK}, {"UP", VK_UP}, {"DOWN", VK_DOWN},
        {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT}, {"LMB", VK_LBUTTON}, {"RMB", VK_RBUTTON},
        {"MMB", VK_MBUTTON}, {"F1", VK_F1}, {"F8", VK_F8}, {"F9", VK_F9},
        /* the rest for PAD_KEYS (fix 103) */
        {"RSHIFT", VK_RSHIFT}, {"RCTRL", VK_RCONTROL}, {"ALT", VK_LMENU}, {"RALT", VK_RMENU}, {"CAPS", VK_CAPITAL},
        {"INS", VK_INSERT}, {"DEL", VK_DELETE}, {"HOME", VK_HOME}, {"END", VK_END}, {"PGUP", VK_PRIOR},
        {"PGDN", VK_NEXT}, {"MB4", VK_XBUTTON1}, {"MB5", VK_XBUTTON2}, {"F2", VK_F2}, {"F3", VK_F3}, {"F4", VK_F4},
        {"F5", VK_F5}, {"F6", VK_F6}, {"F7", VK_F7}, {"F10", VK_F10}, {"NUM0", VK_NUMPAD0}, {"NUM1", VK_NUMPAD1},
        {"NUM2", VK_NUMPAD2}, {"NUM3", VK_NUMPAD3}, {"NUM4", VK_NUMPAD4}, {"NUM5", VK_NUMPAD5}, {"NUM6", VK_NUMPAD6},
        {"NUM7", VK_NUMPAD7}, {"NUM8", VK_NUMPAD8}, {"NUM9", VK_NUMPAD9}, {"MINUS", VK_OEM_MINUS},
        {"EQUALS", VK_OEM_PLUS}, {"LBRACKET", VK_OEM_4}, {"RBRACKET", VK_OEM_6}, {"BACKSLASH", VK_OEM_5},
        {"SEMICOLON", VK_OEM_1}, {"QUOTE", VK_OEM_7}, {"COMMA", VK_OEM_COMMA}, {"PERIOD", VK_OEM_PERIOD},
        {"SLASH", VK_OEM_2}, {"GRAVE", VK_OEM_3} };
    if (n == 1 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= '0' && s[0] <= '9'))) return s[0];
    if (n == 1 && s[0] >= 'a' && s[0] <= 'z') return s[0] - 32;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strlen(names[i].name) == n && !strncmp(names[i].name, s, n)) return names[i].vk;
    return 0;
}
static int pad_key_script_active(void)
{
    if (s_key_ev_n < 0) {
        s_key_ev_n = 0;
        s_key_t0 = GetTickCount64();
        const char* e = getenv("PAD_KEY_SCRIPT");
        while (e && *e && s_key_ev_n < 64) {
            const char* c1 = strchr(e, ':'); if (!c1) break;
            const char* c2 = strchr(c1 + 1, ':'); if (!c2) break;
            const int vk = pad_vk_from_name(c1 + 1, (size_t)(c2 - c1 - 1));
            if (vk) { s_key_ev[s_key_ev_n].t = atof(e); s_key_ev[s_key_ev_n].dur = atof(c2 + 1);
                      s_key_ev[s_key_ev_n].vk = vk; s_key_ev_n++; }
            e = strchr(c2, ','); if (e) e++;
        }
        if (s_key_ev_n) { printf("[cellPad] PAD_KEY_SCRIPT: %d key event(s)\n", s_key_ev_n); fflush(stdout); }
    }
    return s_key_ev_n > 0;
}
volatile unsigned g_ps3_pad_inject;   /* see the PAD_SCRIPT block: buttons the port presses */
static int pad_key_down(int vk)
{
    if (pad_key_script_active()) {
        const double t = pad_clock(s_key_t0);
        for (int i = 0; i < s_key_ev_n; i++)
            if (s_key_ev[i].vk == vk && t >= s_key_ev[i].t && t < s_key_ev[i].t + s_key_ev[i].dur) return 1;
        return 0;
    }
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

/* Letter keys by POSITION (Demon's Souls NOTES fix 69): the layouts below name keys by their US
 * QWERTY letter, which put WASD in the wrong place on AZERTY / QWERTZ keyboards. A letter is turned
 * into the US key's scan code and back into whatever virtual key that physical key is on the game
 * window's layout (Z on AZERTY for W). Scripted keys (PAD_KEY_SCRIPT) stay by letter.
 * PAD_KEYS_BY_LETTER=1 = by letter, as before. */
static int pad_pos_key(int us_letter)
{
    static const unsigned char sc[26] = { 0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24,
        0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };
    static int by_letter = -1;
    if (by_letter < 0) by_letter = getenv("PAD_KEYS_BY_LETTER") ? 1 : 0;
    if (by_letter || pad_key_script_active() || us_letter < 'A' || us_letter > 'Z') return us_letter;
    static HKL hkl; static int vk_of[26]; static unsigned long long at;
    const unsigned long long now = GetTickCount64();
    if (!at || now - at > 1000) {   /* the layout can be switched while playing */
        at = now;
        HWND fg = GetForegroundWindow();
        const HKL h = GetKeyboardLayout(fg ? GetWindowThreadProcessId(fg, NULL) : 0);
        if (h != hkl || !vk_of[0]) {
            hkl = h;
            for (int i = 0; i < 26; i++) {
                const UINT v = MapVirtualKeyExA(sc[i], MAPVK_VSC_TO_VK, h);
                vk_of[i] = v ? (int)v : 'A' + i;
            }
        }
    }
    return vk_of[us_letter - 'A'];
}
/* Keys for the game layouts (fix 73 review): a key or mouse button that is already down when the
 * window gets focus (the click that focuses it, Alt+Tab's Tab) or that is down while Alt or a
 * Windows key is held (Alt+Enter = fullscreen, Alt+Tab) counts only after it was released --
 * before, those reached the game as attacks / START. s_key_gate is set per poll by
 * pad_poll_keyboard; scripted keys (PAD_KEY_SCRIPT) are never gated. */
static unsigned char s_key_stale[256];
static int s_key_gate;
static int pad_game_down(int us_letter)
{
    const int vk = pad_pos_key(us_letter);
    const int down = pad_key_down(vk);
    if (vk <= 0 || vk > 255) return down;
    if (!down) { s_key_stale[vk] = 0; return 0; }
    if (s_key_gate) s_key_stale[vk] = 1;
    return !s_key_stale[vk];
}

/* Key bindings of the souls layout (Demon's Souls NOTES fix 103). The defaults are the layout below;
 * PAD_KEYS="<action>=<key>[+<key>];..." (the launcher's Controls window writes it) replaces an action's keys,
 * "<action>=" unbinds it. Keys: a letter or digit (by position like the defaults, fix 69, unless
 * PAD_KEYS_BY_LETTER), or a pad_vk_from_name name (SPACE, SHIFT, LMB, MB4, NUM5, ...). Up to two keys an action.
 * The menu mouse (fix 89 / 93: left click confirm, right click back, the wheel) stays on the mouse buttons
 * whatever attack / block are bound to. */
enum { KB_MOVE_F, KB_MOVE_B, KB_MOVE_L, KB_MOVE_R, KB_CAM_U, KB_CAM_D, KB_CAM_L, KB_CAM_R, KB_BUTTONS };
static struct { const char* name; u16 btn; int vk[2]; } s_kb[] = {
    {"move_forward", 0, {'W', 0}}, {"move_back", 0, {'S', 0}}, {"move_left", 0, {'A', 0}},
    {"move_right", 0, {'D', 0}}, {"camera_up", 0, {'I', 0}}, {"camera_down", 0, {'K', 0}},
    {"camera_left", 0, {'J', 0}}, {"camera_right", 0, {'L', 0}},
    {"attack", CELL_PAD_CTRL_R1, {VK_LBUTTON, 0}}, {"strong_attack", CELL_PAD_CTRL_R2, {VK_LSHIFT, 0}},
    {"block", CELL_PAD_CTRL_L1, {VK_RBUTTON, 0}}, {"parry", CELL_PAD_CTRL_L2, {VK_LCONTROL, 0}},
    {"roll", CELL_PAD_CTRL_CIRCLE, {VK_SPACE, 0}}, {"interact", CELL_PAD_CTRL_CROSS, {'E', 0}},
    {"two_hand", CELL_PAD_CTRL_TRIANGLE, {'F', 0}}, {"use_item", CELL_PAD_CTRL_SQUARE, {'R', 0}},
    {"lock_on", CELL_PAD_CTRL_R3, {VK_TAB, VK_MBUTTON}}, {"l3", CELL_PAD_CTRL_L3, {'C', 0}},
    {"dpad_up", CELL_PAD_CTRL_UP, {VK_UP, 0}}, {"dpad_down", CELL_PAD_CTRL_DOWN, {VK_DOWN, 0}},
    {"dpad_left", CELL_PAD_CTRL_LEFT, {VK_LEFT, 0}}, {"dpad_right", CELL_PAD_CTRL_RIGHT, {VK_RIGHT, 0}},
    {"start", CELL_PAD_CTRL_START, {VK_RETURN, 0}}, {"select", CELL_PAD_CTRL_SELECT, {VK_BACK, 0}},
};
#define KB_N ((int)(sizeof s_kb / sizeof s_kb[0]))
static void pad_kb_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* e = getenv("PAD_KEYS");
    int changed = 0;
    while (e && *e) {
        const char* end = strchr(e, ';');
        const size_t len = end ? (size_t)(end - e) : strlen(e);
        const char* eq = (const char*)memchr(e, '=', len);
        if (eq) {
            const size_t nlen = (size_t)(eq - e);
            for (int i = 0; i < KB_N; i++) {
                if (strlen(s_kb[i].name) != nlen || _strnicmp(s_kb[i].name, e, nlen)) continue;
                int vk[2] = { 0, 0 }, k = 0;
                const char* v = eq + 1;
                const char* vend = e + len;
                while (v < vend && k < 2) {
                    const char* plus = (const char*)memchr(v, '+', (size_t)(vend - v));
                    const size_t kl = plus ? (size_t)(plus - v) : (size_t)(vend - v);
                    char nm[16];
                    if (kl && kl < sizeof nm) {
                        for (size_t c = 0; c < kl; c++) nm[c] = (char)toupper((unsigned char)v[c]);
                        const int code = pad_vk_from_name(nm, kl);
                        if (code) vk[k++] = code;
                        else fprintf(stderr, "[cellPad] PAD_KEYS: unknown key '%.*s' for %s\n", (int)kl, v, s_kb[i].name);
                    }
                    if (!plus) break;
                    v = plus + 1;
                }
                s_kb[i].vk[0] = vk[0]; s_kb[i].vk[1] = vk[1];
                changed++;
            }
        }
        if (!end) break;
        e = end + 1;
    }
    if (changed) { printf("[cellPad] key bindings: %d action(s) from PAD_KEYS\n", changed); fflush(stdout); }
}
static int pad_kb_down(int i)
{
    return (s_kb[i].vk[0] && pad_game_down(s_kb[i].vk[0])) || (s_kb[i].vk[1] && pad_game_down(s_kb[i].vk[1]));
}
/* The title's "PRESS ... KEY" (lifted-code 011, NOTES fix 92 / 103): what the start action's first key is called,
 * a letter as it is printed on this keyboard (by position: W on QWERTY is Z on AZERTY). -> 1 a key (out "ENTER",
 * "Q", "NUM 5", ...), 2 a mouse button (out "LEFT CLICK", "MOUSE 4", ...), 0 unbound or nameless. */
int ps3_host_start_key_text(char* out, int cap)
{
    static const struct { int vk; const char* t; int mouse; } names[] = {
        {VK_RETURN, "ENTER", 0}, {VK_SPACE, "SPACE", 0}, {VK_LSHIFT, "SHIFT", 0}, {VK_RSHIFT, "RIGHT SHIFT", 0},
        {VK_LCONTROL, "CTRL", 0}, {VK_RCONTROL, "RIGHT CTRL", 0}, {VK_LMENU, "ALT", 0}, {VK_RMENU, "RIGHT ALT", 0},
        {VK_TAB, "TAB", 0}, {VK_BACK, "BACKSPACE", 0}, {VK_CAPITAL, "CAPS LOCK", 0}, {VK_UP, "UP", 0},
        {VK_DOWN, "DOWN", 0}, {VK_LEFT, "LEFT", 0}, {VK_RIGHT, "RIGHT", 0}, {VK_INSERT, "INSERT", 0},
        {VK_DELETE, "DELETE", 0}, {VK_HOME, "HOME", 0}, {VK_END, "END", 0}, {VK_PRIOR, "PAGE UP", 0},
        {VK_NEXT, "PAGE DOWN", 0}, {VK_F2, "F2", 0}, {VK_F3, "F3", 0}, {VK_F4, "F4", 0}, {VK_F5, "F5", 0},
        {VK_F6, "F6", 0}, {VK_F7, "F7", 0}, {VK_F10, "F10", 0},
        {VK_LBUTTON, "LEFT CLICK", 1}, {VK_RBUTTON, "RIGHT CLICK", 1}, {VK_MBUTTON, "MIDDLE CLICK", 1},
        {VK_XBUTTON1, "MOUSE 4", 1}, {VK_XBUTTON2, "MOUSE 5", 1} };
    if (!out || cap < 2) return 0;
    out[0] = 0;
    pad_kb_init();
    int vk = 0;
    for (int i = KB_BUTTONS; i < KB_N; i++)
        if (!strcmp(s_kb[i].name, "start")) vk = s_kb[i].vk[0] ? s_kb[i].vk[0] : s_kb[i].vk[1];
    if (!vk) return 0;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].vk == vk) { snprintf(out, (size_t)cap, "%s", names[i].t); return names[i].mouse ? 2 : 1; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { snprintf(out, (size_t)cap, "NUM %d", vk - VK_NUMPAD0); return 1; }
    int c = 0;
    if (vk >= 'A' && vk <= 'Z') { const int v = pad_pos_key(vk); c = (v >= 'A' && v <= 'Z') ? v : vk; }
    else if (vk >= '0' && vk <= '9') c = vk;
    else { c = (int)(MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_CHAR) & 0x7FFF); if (c < 33 || c > 126) c = 0; }
    if (!c) return 0;
    out[0] = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
    out[1] = 0;
    return 1;
}
static u16 pad_kb_bits_of(int vk)   /* the pad buttons a key / mouse button is bound to */
{
    u16 b = 0;
    for (int i = KB_BUTTONS; i < KB_N; i++)
        if (s_kb[i].vk[0] == vk || s_kb[i].vk[1] == vk) b |= s_kb[i].btn;
    return b;
}

/* Port hotkeys (Demon's Souls god mode, NOTES fix 44): ps3_host_hotkey(vk) is 1 once per press of
 * vk while the game window is in front (or from PAD_KEY_SCRIPT). Call it from one thread only.
 * ps3_host_title_suffix(s) shows s after the game window's title ("" = the plain title again); a
 * helper thread sets it, since SetWindowText waits for the window's own thread to take it. */
int ps3_host_hotkey(int vk)
{
    static unsigned char was[256];
    if (vk <= 0 || vk > 255) return 0;
    const int down = (pad_key_script_active() || pad_host_window_focused()) && pad_key_down(vk);
    const int edge = down && !was[vk];
    was[vk] = (unsigned char)down;
    return edge;
}
static BOOL CALLBACK pad_find_game_window(HWND w, LPARAM out)
{
    DWORD pid = 0; char cls[32];
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    if (GetClassNameA(w, cls, sizeof cls) && !strcmp(cls, "ps3recomp_osk")) return TRUE;
    *(HWND*)out = w;
    return FALSE;
}
static DWORD WINAPI pad_title_thread(LPVOID p)
{
    static HWND w; static wchar_t base[256];
    static SRWLOCK lock = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&lock);   /* two quick toggles: apply in order */
    if (!w) { EnumWindows(pad_find_game_window, (LPARAM)&w); if (w) GetWindowTextW(w, base, 256); }
    if (w) {
        wchar_t t[400];
        _snwprintf(t, 400, L"%ls%hs", base, (const char*)p);
        t[399] = 0;
        SetWindowTextW(w, t);
    }
    ReleaseSRWLockExclusive(&lock);
    free(p);
    return 0;
}
void ps3_host_title_suffix(const char* s)
{
    char* copy = _strdup(s ? s : "");
    if (!copy) return;
    HANDLE h = CreateThread(NULL, 0, pad_title_thread, copy, 0, NULL);
    if (h) CloseHandle(h); else free(copy);
}

/* PAD_KEYMAP=souls: a keyboard + mouse layout for third-person action games (Demon's Souls).
 *   WASD = left stick (move)            mouse / IJKL = right stick (camera)
 *   LMB = R1 (attack)  SHIFT = R2 (strong attack)  RMB = L1 (block)  CTRL = L2 (parry)
 *   SPACE = CIRCLE (roll / dash / cancel)   E = CROSS (interact / confirm)
 *   F = TRIANGLE (two-hand)   R = SQUARE (use item)   TAB or MMB = R3 (lock on)   C = L3
 *   arrows = d-pad (switch items / spells)   ENTER = START   BACK = SELECT
 *   F1 = capture / release the mouse (captured while the window has focus; PAD_MOUSE=0 = never).
 * Those are the defaults: PAD_KEYS rebinds them (s_kb, fix 103).
 * PAD_MOUSE_SENS=<f> (default 6): stick deflection per pixel of mouse movement per poll. */
/* (file scope is still inside _WIN32 here on Windows; these counters are re-declared
 * unconditionally further up, before PAD_MAX_HOST_PORTS ends the shared region) */

/* Mouse camera (Demon's Souls NOTES fix 78). The mouse used to be read every 4 ms poll (cursor delta from the
 * window centre, recentred) and turned into right-stick deflection for that poll alone -- the game takes one
 * report a frame, so it saw only the last poll's slice of movement (jittery, most movement lost), fast moves
 * pinned the stick and Windows pointer acceleration came along. Now raw mouse counts (WM_INPUT, from the
 * window thread: rsx_null_backend.c) add up in s_mouse_acc_* and are turned into deflection when the game takes
 * a fresh report (cellPadGetData), deflection beyond full turning carried into the next reports. And the cursor
 * is only captured after a click into the game window (that click is not an attack), released by F1, by leaving
 * the window and when the pad is used last; captured = hidden and kept inside the window (ClipCursor). */
static volatile LONG s_mouse_acc_x, s_mouse_acc_y;   /* raw counts not yet reported */
static volatile LONG s_mouse_cap;                    /* captured: counts accumulate, cursor hidden */
static volatile LONG s_mouse_raw;                    /* WM_INPUT seen (else the old cursor-delta fallback) */
static int s_mouse_claim;                            /* a capturing click: the keyboard + mouse were used last */
void ps3_host_mouse_raw(long dx, long dy)
{
    if (dx || dy) s_mouse_raw = 1;   /* button-only packets (absolute pointers) keep the fallback */
    if (!s_mouse_cap) return;
    InterlockedAdd(&s_mouse_acc_x, dx);
    InterlockedAdd(&s_mouse_acc_y, dy);
}
int ps3_host_mouse_captured(void) { return s_mouse_cap != 0; }

/* The mouse in the game's menus (Demon's Souls NOTES fix 89). The game thread publishes the game's own "a menu is
 * open" bitmask every step (ppu_recomp_011.cpp: func_00720F80, the mask the game uses to keep the player's action
 * buttons off while (mask & 0x7FFF777F) -- so taking the mouse buttons under the same condition cannot steal an
 * attack). While a menu is open (souls layout): LMB = CROSS (confirm), RMB = CIRCLE (back), the wheel = d-pad
 * up / down, mouse side buttons X1 / X2 and PageUp / PageDown = L1 / R1 (Shift / Ctrl stay R2 / L2, the top tabs);
 * uncaptured clicks count
 * only inside the game window, and need no capturing click first. PAD_MENU_MOUSE=0 = off. DES_MENU_LOG=1 logs the
 * mask. Wheel counts come from WM_INPUT (rsx_null_backend.c); PAD_TEST_WHEEL="<sec>:<notches>[;...]" (TEST). */
#define DES_MENU_GATE 0x7FFF777Fu
static volatile LONG s_menu_mask;     /* the game's menu bitmask (game thread) */
static volatile LONG s_wheel_acc;     /* wheel delta not yet used (WHEEL_DELTA = 120 per notch) */
static volatile LONG s_pad_reports;   /* fresh reports handed to the game on port 0 (wheel pulse timing) */
/* A game menu is open (the same gate as the menu mouse above); the window's idle-cursor hiding stays off in menus
 * (rsx_null_backend.c, Demon's Souls NOTES fix 161). */
int ps3_host_menu_open(void) { return ((unsigned)s_menu_mask & DES_MENU_GATE) != 0; }
void ps3_host_menu_state(unsigned mask)
{
    static int log = -1;
    if (log < 0) { const char* e = getenv("DES_MENU_LOG"); log = (e && *e == '1') ? 1 : 0; }
    const unsigned old = (unsigned)InterlockedExchange(&s_menu_mask, (LONG)mask);
    if (log && old != mask) {
        fprintf(stderr, "[menu] t=%.1fs mask %08X -> %08X%s\n", s_key_t0 ? pad_clock(s_key_t0) : 0.0, old, mask, (mask & DES_MENU_GATE) ? "  (menu open: mouse = menu controls)" : "");
        fflush(stderr);
    }
}
/* Menu pointing (Demon's Souls NOTES fix 93; on by default, DES_POINT=0 turns it off). While a menu is open the mouse is
 * released and the Windows arrow shows; a mouse that was captured before the menu opened is captured again when
 * it closes. The arrow's place in menu layout units (1280 x 720, ps3_host_client_to_guest in rsx_live_draw.c) is
 * published with "pointer authority": set when the mouse moves 2+ units, cleared by any key or pad direction --
 * so a mouse resting on the screen never fights the keyboard or pad. ps3_host_pointer() -> 1 with x / y while the
 * pointer has authority. PAD_TEST_CLIENT="<sec>:<cx>,<cy>[;...]" (TEST) puts the arrow at client pixel cx,cy;
 * PAD_TEST_POINT=1 (TEST) lets the release / recapture run under PAD_KEY_SCRIPT. */
extern int ps3_host_client_to_guest(int cx, int cy, int cw, int ch, float* gx, float* gy);   /* rsx_live_draw.c */
static int s_point_on = -1;
static volatile LONG s_ptr_auth, s_ptr_seq;          /* authority; bumped on every move that counts */
static volatile LONG64 s_ptr_pos;                    /* position, layout units * 10: x in the high, y in the low half */
static volatile LONG s_point_norecap;                /* Esc released the mouse during this menu: no recapture */
static volatile LONG s_ptr_inside;                   /* the arrow is over the game picture (position valid) */
/* What the arrow is over in the focused menu, from the game thread once per step (ppu_recomp_086.cpp des_pt_step):
 * -1 = no pointing-aware dialog has focus (clicks behave as before: confirm anywhere), 0 = no item (a click is
 * dropped), 1 = the selected item (a click confirms), 2 = another item (a click selects it, then confirms). */
static volatile LONG s_hit_state = -1;
void ps3_host_point_hit(int state) { InterlockedExchange(&s_hit_state, state); }
int ps3_host_pointer_pos(float* x, float* y)
{
    const LONG64 p = s_ptr_pos;
    if (!s_ptr_inside) return 0;
    *x = (float)(LONG)(p >> 32) / 10.0f; *y = (float)(LONG)(p & 0xFFFFFFFF) / 10.0f;
    return 1;
}
static volatile LONG s_menu_epoch;                   /* menu openings: each starts without authority */
static int pad_point_on(void)
{
    if (s_point_on < 0) { const char* e = getenv("DES_POINT"); s_point_on = (e && *e == '0') ? 0 : 1; }   /* on; DES_POINT=0 off */
    return s_point_on;
}
int ps3_host_pointer(float* x, float* y, unsigned* seq)
{
    for (int tries = 0; tries < 4; tries++) {   /* the position and its move counter as one pair */
        const LONG s1 = s_ptr_seq;
        const LONG64 p = s_ptr_pos;
        if (!s_ptr_auth) return 0;
        if (s_ptr_seq != s1) continue;
        *x = (float)(LONG)(p >> 32) / 10.0f; *y = (float)(LONG)(p & 0xFFFFFFFF) / 10.0f;
        if (seq) *seq = (unsigned)s1;
        return 1;
    }
    return 0;
}
static HWND pad_game_hwnd(void)
{
    static HWND w;
    if (!w || !IsWindow(w)) { w = NULL; EnumWindows(pad_find_game_window, (LPARAM)&w); }
    return w;
}
void ps3_host_mouse_wheel(int delta)   /* window thread; only while a menu is open (none saved up for later) */
{ if (delta && ((unsigned)s_menu_mask & DES_MENU_GATE)) InterlockedAdd(&s_wheel_acc, delta); }
static void pad_mouse_capture(int on);
void ps3_host_mouse_release(void) { s_point_norecap = 1; pad_mouse_capture(0); }   /* Esc in the game window */
/* Real mouse look (ppu_recomp_016.cpp, the game's free camera): the camera update calls look_frame() each
 * frame and, in the free camera, look_take() -- which hands it the counts and keeps them out of the stick for
 * 100 ms. In lock-on, aiming, menus and cutscenes take() is not called and the stick path below gets them
 * (lock-on target switching by flicking still works). PAD_MOUSE_LOOK=0 = stick only. */
static volatile LONG s_mlook_free;
static volatile LONG s_mlook_reports;   /* fresh pad reports since the camera last took the counts */
void ps3_host_mouse_look_frame(void) { s_mlook_free = 0; }
int ps3_host_mouse_look_take(int* dx, int* dy)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PAD_MOUSE_LOOK"); on = !(e && e[0] == '0'); }
    *dx = *dy = 0;
    if (!on || !s_mouse_cap) return 0;
    s_mlook_free = 1; s_mlook_reports = 0;
    *dx = (int)InterlockedExchange(&s_mouse_acc_x, 0);
    *dy = (int)InterlockedExchange(&s_mouse_acc_y, 0);
    return 1;
}
/* fix 110: counts waiting for the camera's take() this frame. The camera update asks before its own input test,
 * so a mouse turn counts as camera input there the way a pushed stick does (ppu_recomp_016.cpp). */
int ps3_host_mouse_look_pending(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PAD_MOUSE_LOOK"); on = !(e && e[0] == '0'); }
    return on && s_mouse_cap && (s_mouse_acc_x || s_mouse_acc_y);
}
/* The camera took the counts this frame: one fresh report per frame, so a slow frame keeps them in the camera and
 * a camera that stops calling hands them to the stick on the next report. */
static int pad_mouse_look_owns(void) { return s_mlook_free && s_mlook_reports == 0; }
static void pad_mouse_capture(int on)
{
    if ((s_mouse_cap != 0) == (on != 0)) return;
    InterlockedExchange(&s_mouse_cap, on ? 1 : 0);
    InterlockedExchange(&s_mouse_acc_x, 0);
    InterlockedExchange(&s_mouse_acc_y, 0);
    if (!on) ClipCursor(NULL);
    printf("[cellPad] mouse %s\n", on ? "captured (Esc, F1 or leaving the window releases it)" : "released");
    fflush(stdout);
}
/* Accumulated counts -> right-stick deflection for one report (when the camera does not take them itself: lock-on,
 * aiming). The game reads the stick through a 0.37 RADIAL deadzone, (m - 0.37) / 0.58 (func_001C3000): the wanted
 * output v = counts * PAD_MOUSE_SENS (default 0.04 per count) is emitted as magnitude 0.37 + 0.58 |v| in its
 * direction, |v| capped at 0.97 (byte rounding stays below the camera's 0.998 hi-speed threshold), the rest carried (at most two reports'
 * worth, so a flick does not keep turning). PAD_MOUSE_DEADZONE=<0..0.9> for other titles (default 0.37). */
static void pad_mouse_take(int* rx, int* ry)
{
    static double sens = -1, dz = 0.37, span = 0.58;
    if (sens < 0) {
        const char* s = getenv("PAD_MOUSE_SENS"); sens = s ? atof(s) : 0.04; if (sens <= 0) sens = 0.04;
        const char* d = getenv("PAD_MOUSE_DEADZONE"); if (d) { dz = atof(d); if (dz < 0 || dz > 0.9) dz = 0.37; }
    }
    const LONG cx = InterlockedExchange(&s_mouse_acc_x, 0), cy = InterlockedExchange(&s_mouse_acc_y, 0);
    *rx = *ry = 0;
    if (!cx && !cy) return;
    const double vx = cx * sens, vy = cy * sens, len = sqrt(vx * vx + vy * vy), cap = 0.97;   /* byte rounding margin */
    const double use = len > cap ? cap / len : 1.0;   /* fraction of the counts reported now */
    if (use < 1.0) {
        const double keep = 1.0 - use, lim = 2.0 * cap / sens;
        double kx = cx * keep, ky = cy * keep;
        if (kx > lim) kx = lim; if (kx < -lim) kx = -lim;
        if (ky > lim) ky = lim; if (ky < -lim) ky = -lim;
        InterlockedAdd(&s_mouse_acc_x, (LONG)kx);
        InterlockedAdd(&s_mouse_acc_y, (LONG)ky);
    }
    const double m = dz + span * (len * use), dirx = vx / len, diry = vy / len;   /* (m - 0.37) / 0.58 = |v| */
    *rx = (int)(dirx * m * 127.0 + (dirx < 0 ? -0.5 : 0.5));
    *ry = (int)(diry * m * 127.0 + (diry < 0 ? -0.5 : 0.5));
}

static int pad_stick_moved(u8 v);
static void pad_poll_keyboard_souls(PadHostState* hs, int mouse_ok)
{
    pad_kb_init();   /* the button keys: s_kb (fix 103) */
    /* Menus (fix 89). A mouse button held when a menu opens stays dead in the menu (a held block does not become
     * "back"); one pressed in the menu and still held when it closes stays dead in the game until released (the
     * click that closes a menu does not then attack). One held right through a short prompt (block held while
     * picking something up) works again when it closes, as a pad's L1 does. */
    static int menu_on = -1, menu_was = 0, carry = 0;   /* carry: mouse buttons held since before the menu opened */
    static unsigned char mb_was[5];                       /* mouse buttons down last poll (press edges) */
    static int lr_was = 0;                                /* LMB / RMB as confirm / back last poll */
    static const int mb[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
    if (menu_on < 0) { const char* e = getenv("PAD_MENU_MOUSE"); menu_on = !(e && e[0] == '0'); }
    const unsigned mask_now = (unsigned)s_menu_mask;
    /* pointing (local): the title / profile select run with menu mask 0; a pointing-aware dialog with focus (the game
     * publishes a hit state >= 0 for it every step) counts as a menu too */
    const int menu = menu_on && ((mask_now & DES_MENU_GATE) != 0 || (pad_point_on() && s_hit_state >= 0));
    const int scr = pad_key_script_active();
    if (menu && !menu_was) {
        carry = 0;
        for (unsigned i = 0; i < sizeof mb / sizeof mb[0]; i++)
            if (pad_key_down(mb[i])) { s_key_stale[mb[i]] = 1; carry |= 1 << i; }
    } else if (!menu && menu_was) {
        for (unsigned i = 0; i < sizeof mb / sizeof mb[0]; i++)
            if (pad_key_down(mb[i])) s_key_stale[mb[i]] = (carry >> i & 1) ? 0 : 1;
        carry = 0;
    } else if (menu) {
        for (unsigned i = 0; i < sizeof mb / sizeof mb[0]; i++)
            if (!pad_key_down(mb[i])) carry &= ~(1 << i);   /* let go in the menu: no longer carried */
    }
    /* pointing: free the arrow while a menu is open, give the mouse back to the camera when it closes */
    {
        static int recap = 0;
        static int test = -1;
        if (test < 0) { const char* e = getenv("PAD_TEST_POINT"); test = (e && *e == '1') ? 1 : 0; }
        if (menu && !menu_was) InterlockedIncrement(&s_menu_epoch);
        if (pad_point_on() && (!scr || test)) {
            if (menu && !menu_was) { s_point_norecap = 0; if (s_mouse_cap) { recap = 1; pad_mouse_capture(0); } }
            else if (!menu && menu_was && recap) {
                recap = 0;
                HWND g = pad_game_hwnd();
                if (!s_point_norecap && (test || (g && GetForegroundWindow() == g && mouse_ok))) pad_mouse_capture(1);
            }
        }
        if (!menu) { InterlockedExchange(&s_ptr_auth, 0); InterlockedExchange(&s_ptr_inside, 0); }
    }
    menu_was = menu;
    /* uncaptured in a menu, a click counts only if it starts over the game's client area (not the title bar, a
     * border or another window): one pressed elsewhere is dead until released */
    int in_client = 1;
    if (menu && !s_mouse_cap && !scr) {
        HWND w = GetForegroundWindow(); RECT r; POINT q;
        in_client = w && GetClientRect(w, &r) && GetCursorPos(&q) && ScreenToClient(w, &q) &&
                    q.x >= 0 && q.y >= 0 && q.x < r.right && q.y < r.bottom;
        if (!in_client)
            for (unsigned i = 0; i < sizeof mb / sizeof mb[0]; i++)
                if (pad_key_down(mb[i]) && !mb_was[i]) s_key_stale[mb[i]] = 1;   /* pressed out here */
    }
    for (unsigned i = 0; i < sizeof mb / sizeof mb[0]; i++) mb_was[i] = (unsigned char)pad_key_down(mb[i]);
    u16 btns = 0;
    for (int i = KB_BUTTONS; i < KB_N; i++)
        if (pad_kb_down(i)) btns |= s_kb[i].btn;
    int menu_click = 0;   /* a confirm / back press edge: cancels queued wheel notches */
    if (!menu) lr_was = 0;
    if (menu) {
        const int lmb = pad_game_down(VK_LBUTTON), rmb = pad_game_down(VK_RBUTTON);   /* whatever they are bound to */
        btns &= (u16)~(pad_kb_bits_of(VK_LBUTTON) | pad_kb_bits_of(VK_RBUTTON));
        int cross = lmb;
        if (pad_point_on() && !s_mouse_cap && s_ptr_inside) {
            /* Pointing (local): in a pointing-aware menu a left click confirms only on an item. On the selected item it
             * confirms; on another item it selects it (the click counts as pointing) and confirms once the game has
             * moved there (within 30 polls); on no item it does nothing. Elsewhere it confirms as before. */
            static int mode = 0, wait = 0, lmb_prev = 0;   /* 0 idle, 1 confirm while held, 2 dropped, 3 waiting for the
                                                            * selection, 4 deciding (the hit state lags the arrow by a step
                                                            * or two: a fast move + click must not be dropped) */
            static LONG decide_mark;
            static LONG pulse_mark; static int pulse = 0;
            const int st = (int)s_hit_state;
            if (lmb && !lmb_prev) {
                static int lg = -1;
                if (lg < 0) { const char* e = getenv("DES_POINT_LOG"); lg = (e && *e && *e != '0') ? 1 : 0; }
                if (lg) fprintf(stderr, "[pt-click] t=%.2f hit=%d (%s)\n", s_key_t0 ? pad_clock(s_key_t0) : 0.0, st,
                                st == 2 ? "other item: select, then confirm" : st == 0 ? "no item (yet): deciding" :
                                st == 1 ? "selected item: confirm" : "not a pointing menu: confirm");
                if (st == 2) { InterlockedIncrement(&s_ptr_seq); InterlockedExchange(&s_ptr_auth, 1); mode = 3; wait = 30; }
                else if (st == 0) { mode = 4; decide_mark = s_pad_reports; }
                else mode = 1;
            }
            lmb_prev = lmb;
            if (mode == 4) {   /* no item under the click yet: look again for up to 3 fresh reports */
                if (st == 2) { InterlockedIncrement(&s_ptr_seq); InterlockedExchange(&s_ptr_auth, 1); mode = 3; wait = 30; }
                else if (st == 1 || st < 0) { mode = lmb ? 1 : 0; if (!lmb) { pulse = 1; pulse_mark = s_pad_reports; } }
                else if ((unsigned)(s_pad_reports - decide_mark) >= 3u) mode = lmb ? 2 : 0;
            }
            if (mode == 3) {
                if (st == 1) { mode = lmb ? 1 : 0; if (!lmb) { pulse = 1; pulse_mark = s_pad_reports; } }
                else if (--wait <= 0) mode = 0;
            } else if (!lmb && mode != 4) mode = 0;
            cross = mode == 1 && lmb;
            if (pulse) { if ((unsigned)(s_pad_reports - pulse_mark) < 2u) cross = 1; else pulse = 0; }   /* 2 fresh reports */
        }
        if (cross) btns |= CELL_PAD_CTRL_CROSS;
        if (rmb) btns |= CELL_PAD_CTRL_CIRCLE;
        menu_click = (lmb || rmb) && !lr_was;
        lr_was = lmb || rmb;
        /* L1 / R1: mouse side buttons back / forward, PageUp / PageDown (Shift / Ctrl stay R2 / L2: the top tabs) */
        if (pad_game_down(VK_XBUTTON1) || pad_game_down(VK_PRIOR)) btns |= CELL_PAD_CTRL_L1;
        if (pad_game_down(VK_XBUTTON2) || pad_game_down(VK_NEXT)) btns |= CELL_PAD_CTRL_R1;
    }
    /* The wheel: each notch one d-pad press, held for HOLD fresh reports and released for as many (the game's
     * repeat detector needs a release between presses). Notches queue (at most 8); the queue is dropped when the
     * menu changes (another mask: a submenu
     * opened, backed out, closed) and on a confirm / back click, so leftover notches never move another menu's
     * cursor. Outside menus the wheel is dropped. */
    {
        static int hold = -1, rem = 0, phase = 0, dir = 0, qn = 0, qh = 0;
        static signed char q[8];   /* ring of queued notches: +1 = d-pad up, -1 = down */
        static unsigned last_mask;
        static LONG mark;
        if (hold < 0) { const char* e = getenv("PAD_WHEEL_HOLD"); hold = e ? atoi(e) : 2; if (hold < 1 || hold > 30) hold = 2; }
        static struct { double t; int n; } tw[16]; static int ntw = -1;
        if (ntw < 0) { ntw = 0; const char* e = getenv("PAD_TEST_WHEEL");
            while (e && *e && ntw < 16) { double t; int n;
                if (sscanf(e, "%lf:%d", &t, &n) == 2) { tw[ntw].t = t; tw[ntw].n = n; ntw++; }
                e = strchr(e, ';'); if (e) e++; } }
        for (int i = 0; i < ntw; i++)
            if (tw[i].n && pad_clock(s_key_t0) >= tw[i].t) { InterlockedAdd(&s_wheel_acc, tw[i].n * 120); tw[i].n = 0; }
        rem += (int)InterlockedExchange(&s_wheel_acc, 0);
        int notches = rem / 120;
        rem -= notches * 120;
        if (!menu || mask_now != last_mask || menu_click) { qn = 0; rem = 0; notches = 0; }
        if (!menu) phase = 0;
        last_mask = mask_now;
        if (menu) {
            for (; notches && qn < 8; notches += notches > 0 ? -1 : 1, qn++)
                q[(qh + qn) & 7] = (signed char)(notches > 0 ? 1 : -1);
            const LONG now = s_pad_reports;
            if (phase == 1 && (unsigned)(now - mark) >= (unsigned)hold) { phase = 2; mark = now; }
            else if (phase == 2 && (unsigned)(now - mark) >= (unsigned)hold) phase = 0;
            if (phase == 0 && qn) {
                const int e = q[qh]; qh = (qh + 1) & 7; qn--;
                dir = e > 0 ? 1 : -1; phase = 1; mark = now;
            }
            if (phase == 1) btns |= dir > 0 ? CELL_PAD_CTRL_UP : CELL_PAD_CTRL_DOWN;   /* wheel forward = up */
        }
    }
    hs->buttons = btns;
    hs->connected = 1;

    if (pad_point_on() && menu && !s_mouse_cap) {   /* pointing: where the arrow is in menu units */
        static struct { double t; int x, y; } tc[16]; static int ntc = -1;
        if (ntc < 0) { ntc = 0; const char* e = getenv("PAD_TEST_CLIENT");
            while (e && *e && ntc < 16) { double t; int x, y;
                if (sscanf(e, "%lf:%d,%d", &t, &x, &y) == 3) { tc[ntc].t = t; tc[ntc].x = x; tc[ntc].y = y; ntc++; }
                e = strchr(e, ';'); if (e) e++; } }
        HWND g = pad_game_hwnd();
        RECT cr; POINT q; int have = 0;
        if (g && GetClientRect(g, &cr) && cr.right > 0 && cr.bottom > 0) {
            if (ntc) {   /* TEST: the last scripted point that has started */
                const double t = pad_clock(s_key_t0);
                for (int i = 0; i < ntc; i++) if (t >= tc[i].t) { q.x = tc[i].x; q.y = tc[i].y; have = 1; }
            } else if ((scr || GetForegroundWindow() == g) && GetCursorPos(&q) && ScreenToClient(g, &q))
                have = 1;
        }
        float gx = 0, gy = 0;
        const int inside = have && ps3_host_client_to_guest(q.x, q.y, cr.right, cr.bottom, &gx, &gy);
        /* A move = the arrow moved 3+ client pixels in the same client area (a resize, Alt+Enter or a letterbox
         * change moves the picture under a resting arrow: that is not the player pointing). The published position
         * always follows the current mapping. */
        static LONG last_cx = -100000, last_cy = -100000, last_cw, last_ch, epoch = -1;
        if (epoch != s_menu_epoch) { epoch = s_menu_epoch; last_cx = last_cy = -100000; }   /* a menu opened / refocus */
        if (cr.right != last_cw || cr.bottom != last_ch) { last_cw = cr.right; last_ch = cr.bottom; last_cx = last_cy = -100000; }
        const LONG x10 = (LONG)(gx * 10.0f), y10 = (LONG)(gy * 10.0f);
        if (inside) InterlockedExchange64(&s_ptr_pos, ((LONG64)x10 << 32) | (LONG64)(ULONG)y10);
        InterlockedExchange(&s_ptr_inside, inside);
        if (inside && (labs(q.x - last_cx) >= 3 || labs(q.y - last_cy) >= 3)) {
            const int first = last_cx == -100000;
            last_cx = q.x; last_cy = q.y;
            if (!first || ntc) { InterlockedIncrement(&s_ptr_seq); InterlockedExchange(&s_ptr_auth, 1); }
            static int log = -1;
            if (log < 0) { const char* e = getenv("DES_POINT_LOG"); log = (e && *e && *e != '0') ? 1 : 0; }
            if (log) fprintf(stderr, "[pt-ptr] t=%.2f client=(%ld,%ld) of %ldx%ld -> menu (%.1f,%.1f)%s\n",
                             s_key_t0 ? pad_clock(s_key_t0) : 0.0, (long)q.x, (long)q.y, (long)cr.right,
                             (long)cr.bottom, gx, gy, first && !ntc ? " (first sample: no authority)" : "");
        }
        if (!inside) InterlockedExchange(&s_ptr_auth, 0);   /* in a black bar / outside the window */
        const u16 dirs = CELL_PAD_CTRL_UP | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT | CELL_PAD_CTRL_RIGHT;
        const PadHostState* ps = &s_host_state[0];   /* the pad's own state (merged with the keys after this poll) */
        if ((btns & dirs) || pad_kb_down(KB_MOVE_F) || pad_kb_down(KB_MOVE_L) || pad_kb_down(KB_MOVE_B) ||
            pad_kb_down(KB_MOVE_R) ||
            (ps->connected && ((ps->buttons & dirs) || pad_stick_moved(ps->analog_lx) || pad_stick_moved(ps->analog_ly) ||
                               pad_stick_moved(ps->analog_rx) || pad_stick_moved(ps->analog_ry))))
            InterlockedExchange(&s_ptr_auth, 0);   /* keys, WASD, the pad (or the wheel's d-pad pulses) take over */
    }

    /* Left stick from the move keys (WASD); a diagonal is scaled so it is not faster than a straight line. */
    int lx = (pad_kb_down(KB_MOVE_R) ? 1 : 0) - (pad_kb_down(KB_MOVE_L) ? 1 : 0);
    int ly = (pad_kb_down(KB_MOVE_B) ? 1 : 0) - (pad_kb_down(KB_MOVE_F) ? 1 : 0);
    const int lmag = (lx && ly) ? 90 : 127;
    hs->analog_lx = (u8)(128 + lx * lmag);
    hs->analog_ly = (u8)(128 + ly * lmag);

    /* Right stick from the camera keys (IJKL), plus the mouse while it is captured. */
    double rx = (pad_kb_down(KB_CAM_R) ? 127 : 0) - (pad_kb_down(KB_CAM_L) ? 127 : 0);
    double ry = (pad_kb_down(KB_CAM_D) ? 127 : 0) - (pad_kb_down(KB_CAM_U) ? 127 : 0);
    static int mouse_on = -1, f1_was = 0, lmb_was = 1;
    if (mouse_on < 0) { const char* e = getenv("PAD_MOUSE"); mouse_on = (e && e[0] == '0') ? 0 : 1;
                        printf("[cellPad] keyboard layout: souls (WASD move, click to capture the mouse, F1 releases it)\n");
                        fflush(stdout); }
    const int script = pad_key_script_active();
    const int f1 = pad_key_down(VK_F1);
    if (f1 && !f1_was) {   /* F1: capture / release */
        if (s_mouse_cap) pad_mouse_capture(0); else if (mouse_on && mouse_ok && !script) pad_mouse_capture(1);
    }
    f1_was = f1;
    HWND fg = GetForegroundWindow();
    RECT rc; POINT p;
    const int have_rc = fg && GetClientRect(fg, &rc) && rc.right > 0 && rc.bottom > 0;
    /* A click into the client area captures; the click itself is swallowed (stale until released). */
    const int lmb = !script && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    if (lmb && !lmb_was && !s_mouse_cap && mouse_on && !menu && have_rc && GetCursorPos(&p) &&   /* menus: a click is a click */
        ScreenToClient(fg, &p) && p.x >= 0 && p.y >= 0 && p.x < rc.right && p.y < rc.bottom) {
        pad_mouse_capture(1);
        s_key_stale[VK_LBUTTON] = 1;
        btns &= (u16)~pad_kb_bits_of(VK_LBUTTON); hs->buttons = btns;   /* the map loop above already saw it */
        s_mouse_claim = 1;
    }
    lmb_was = lmb;
    /* PAD_TEST_MOUSE="<sec>:<dx>,<dy>:<dur>[;...]" (TEST): raw counts added every poll for <dur> s from <sec>
     * (PAD_CLOCK), the mouse captured meanwhile -- the mouse camera without a real mouse. */
    static struct { double t, dur; int dx, dy; } tm[16]; static int ntm = -1;
    if (ntm < 0) { ntm = 0; const char* e = getenv("PAD_TEST_MOUSE");
        while (e && *e && ntm < 16) { double t, d; int x, y;
            if (sscanf(e, "%lf:%d,%d:%lf", &t, &x, &y, &d) == 4) { tm[ntm].t = t; tm[ntm].dx = x; tm[ntm].dy = y; tm[ntm].dur = d; ntm++; }
            e = strchr(e, ';'); if (e) e++; } }
    int test_mouse = 0;
    if (ntm) { const double t = pad_clock(s_key_t0);
        for (int i = 0; i < ntm; i++) if (t >= tm[i].t && t < tm[i].t + tm[i].dur) {
            if (!s_mouse_cap) pad_mouse_capture(1);
            InterlockedAdd(&s_mouse_acc_x, tm[i].dx); InterlockedAdd(&s_mouse_acc_y, tm[i].dy); test_mouse = 1; } }
    if (s_mouse_cap && !test_mouse && ((!mouse_ok && !s_mouse_claim) || script)) pad_mouse_capture(0);   /* the pad took over */
    static int cap_prev = 0;
    if (s_mouse_cap && have_rc && !script && !test_mouse) {   /* the real cursor only for a real capture */
        POINT tl = { 0, 0 }, br = { rc.right, rc.bottom };
        ClientToScreen(fg, &tl); ClientToScreen(fg, &br);
        const RECT clip = { tl.x, tl.y, br.x, br.y };
        ClipCursor(&clip);   /* the window can move: every poll, cheap */
        if (!s_mouse_cap) ClipCursor(NULL);   /* Esc released it (window thread) since the check above */
        if (!s_mouse_raw && GetCursorPos(&p)) {   /* no WM_INPUT (old systems, absolute pointers): cursor delta */
            POINT c = { (tl.x + br.x) / 2, (tl.y + br.y) / 2 };
            if (cap_prev) {   /* not the capturing poll: the cursor was recentred last poll */
                InterlockedAdd(&s_mouse_acc_x, p.x - c.x);
                InterlockedAdd(&s_mouse_acc_y, p.y - c.y);
            }
            SetCursorPos(c.x, c.y);
        }
    }
    cap_prev = s_mouse_cap != 0;
    if (rx > 127) rx = 127; if (rx < -127) rx = -127;
    if (ry > 127) ry = 127; if (ry < -127) ry = -127;
    hs->analog_rx = (u8)(128 + (int)rx);
    hs->analog_ry = (u8)(128 + (int)ry);
    hs->trigger_l2 = (u8)((btns & CELL_PAD_CTRL_L2) ? 255 : 0);
    hs->trigger_r2 = (u8)((btns & CELL_PAD_CTRL_R2) ? 255 : 0);
}

static void pad_poll_keyboard_basic(PadHostState* hs)
{
    static const struct { int vk; u16 btn; } map[] = {
        { VK_UP,     CELL_PAD_CTRL_UP },      { VK_DOWN,  CELL_PAD_CTRL_DOWN },
        { VK_LEFT,   CELL_PAD_CTRL_LEFT },    { VK_RIGHT, CELL_PAD_CTRL_RIGHT },
        { 'Z',       CELL_PAD_CTRL_CROSS },   { 'X',      CELL_PAD_CTRL_CIRCLE },
        { 'A',       CELL_PAD_CTRL_SQUARE },  { 'S',      CELL_PAD_CTRL_TRIANGLE },
        { 'Q',       CELL_PAD_CTRL_L1 },      { 'W',      CELL_PAD_CTRL_R1 },
        { '1',       CELL_PAD_CTRL_L2 },      { '2',      CELL_PAD_CTRL_R2 },
        { VK_RETURN, CELL_PAD_CTRL_START },   { VK_TAB,   CELL_PAD_CTRL_SELECT },
    };

    u16 btns = 0;
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++)
        if (pad_game_down(map[i].vk)) btns |= map[i].btn;

    hs->buttons   = btns;
    hs->connected = 1;
    hs->analog_lx = (u8)((btns & CELL_PAD_CTRL_LEFT) ? 0 :
                         (btns & CELL_PAD_CTRL_RIGHT) ? 255 : 128);
    hs->analog_ly = (u8)((btns & CELL_PAD_CTRL_UP) ? 0 :
                         (btns & CELL_PAD_CTRL_DOWN) ? 255 : 128);
    hs->analog_rx = hs->analog_ry = 128;
    hs->trigger_l2 = (u8)((btns & CELL_PAD_CTRL_L2) ? 255 : 0);
    hs->trigger_r2 = (u8)((btns & CELL_PAD_CTRL_R2) ? 255 : 0);
}

/* The keyboard (and in the souls layout the mouse) drives port 0 whether or not an XInput pad is
 * there (Demon's Souls NOTES fix 73). Before, it was only read with no pad on port 0, so a pad that
 * was merely switched on -- or a virtual one (Steam, DS4Windows, ViGEm) -- made Enter / START and
 * every key do nothing, e.g. stuck at PRESS START BUTTON. With a pad present the keys are ORed into
 * its buttons and a stick that the keys / mouse move replaces the pad's; the mouse is only captured
 * after a key or mouse button was used last (the pad's own input hands it back), so a pad player's
 * cursor stays free. Called right after the XInput poll. */
static int pad_stick_moved(u8 v) { return v < 128 - 40 || v > 128 + 40; }
/* Which button icons the game should show (Demon's Souls NOTES fix 91, rsx_tex_pack.c <dir>\kbm):
 * 1 = the keyboard / mouse (no pad, or a key / mouse button / captured mouse used after the pad),
 * 0 = the pad. Kept as it is while the window is in the background. */
static volatile LONG s_kbm_active = 1;
int ps3_host_kbm_active(void) { return s_kbm_active != 0; }
static void pad_poll_keyboard(void)
{
    static int off = -1;
    if (off < 0) off = getenv("PAD_NO_KEYBOARD") ? 1 : 0;
    s_dbg_kb = 0;
    if (off) { s_kbm_active = 0; return; }   /* no keyboard: the pad's icons */

    PadHostState* hs = &s_host_state[0];
    const int pad = hs->connected;
    static int kb_last = 0;   /* the keyboard / mouse was used more recently than the pad */
    static int was_focused = 0;
    if (pad && (hs->buttons || pad_stick_moved(hs->analog_lx) || pad_stick_moved(hs->analog_ly) ||
                pad_stick_moved(hs->analog_rx) || pad_stick_moved(hs->analog_ry) ||
                hs->trigger_l2 > 30 || hs->trigger_r2 > 30))
        kb_last = 0;
    const int script = pad_key_script_active();
    if (!script && !pad_host_window_focused()) {
        /* Release everything on focus loss, or a key held while alt-tabbing
         * would stay down forever. A pad keeps its own state. */
        if (!pad) {
            pad_host_release(hs);
            hs->connected = 1;
            s_dbg_kb = 1;
        }
        was_focused = 0;
        pad_mouse_capture(0);
        InterlockedExchange(&s_wheel_acc, 0);   /* fix 89 */
        InterlockedIncrement(&s_menu_epoch);    /* pointing: back in the window = a fresh start, no authority */
        InterlockedExchange(&s_ptr_auth, 0);
        return;
    }
    s_key_gate = !script && (!was_focused || (GetAsyncKeyState(VK_MENU) & 0x8000) ||
                             (GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000));
    was_focused = 1;

    PadHostState kb;
    pad_host_release(&kb);
    static int souls = -1;
    if (souls < 0) { const char* e = getenv("PAD_KEYMAP"); souls = (e && !strcmp(e, "souls")) ? 1 : 0; }
    if (souls) pad_poll_keyboard_souls(&kb, !pad || kb_last);
    else       pad_poll_keyboard_basic(&kb);
    const int kb_input = kb.buttons || kb.analog_lx != 128 || kb.analog_ly != 128 ||
                         kb.analog_rx != 128 || kb.analog_ry != 128;
    if (s_mouse_claim) { kb_last = 1; s_mouse_claim = 0; }   /* clicked into the window to capture (fix 78) */
    if (kb_input) kb_last = 1;   /* a key or mouse button (mouse movement alone cannot set kb input
                                   * here: without capture the right stick is IJKL only) */

    if (!pad) {
        hs->buttons = kb.buttons;
        hs->analog_lx = kb.analog_lx; hs->analog_ly = kb.analog_ly;
        hs->analog_rx = kb.analog_rx; hs->analog_ry = kb.analog_ry;
        hs->trigger_l2 = kb.trigger_l2; hs->trigger_r2 = kb.trigger_r2;
        hs->connected = 1;
    } else {
        hs->buttons |= kb.buttons;
        if (kb.analog_lx != 128 || kb.analog_ly != 128) { hs->analog_lx = kb.analog_lx; hs->analog_ly = kb.analog_ly; }
        if (kb.analog_rx != 128 || kb.analog_ry != 128) { hs->analog_rx = kb.analog_rx; hs->analog_ry = kb.analog_ry; }
        if (kb.trigger_l2 > hs->trigger_l2) hs->trigger_l2 = kb.trigger_l2;
        if (kb.trigger_r2 > hs->trigger_r2) hs->trigger_r2 = kb.trigger_r2;
        /* XInput gives digital buttons pressure 255; keyboard buttons the same */
        static const struct { u16 b; size_t off; } pr[] = {
            { CELL_PAD_CTRL_UP, offsetof(PadHostState, press_up) },
            { CELL_PAD_CTRL_DOWN, offsetof(PadHostState, press_down) },
            { CELL_PAD_CTRL_LEFT, offsetof(PadHostState, press_left) },
            { CELL_PAD_CTRL_RIGHT, offsetof(PadHostState, press_right) },
            { CELL_PAD_CTRL_TRIANGLE, offsetof(PadHostState, press_triangle) },
            { CELL_PAD_CTRL_CIRCLE, offsetof(PadHostState, press_circle) },
            { CELL_PAD_CTRL_CROSS, offsetof(PadHostState, press_cross) },
            { CELL_PAD_CTRL_SQUARE, offsetof(PadHostState, press_square) },
            { CELL_PAD_CTRL_L1, offsetof(PadHostState, press_l1) },
            { CELL_PAD_CTRL_R1, offsetof(PadHostState, press_r1) } };
        for (unsigned i = 0; i < sizeof pr / sizeof pr[0]; i++)
            if (kb.buttons & pr[i].b) ((u8*)hs)[pr[i].off] = 255;
    }
    s_dbg_kb = !pad || kb_last;
    if ((LONG)s_dbg_kb != s_kbm_active) InterlockedExchange(&s_kbm_active, s_dbg_kb);
    { static int said = 0;
      if (!said && kb_input) { said = 1;
          printf("[cellPad] keyboard input on port 0 (%s)\n", pad ? "merged with the XInput pad" : "no XInput pad");
          fflush(stdout); } }
}
#endif

/* XInputGetState on a slot with nothing plugged in costs about 140 us (2 us on
 * a connected one), and the backend is polled at least once a frame: three
 * empty slots beside one pad were 0.6 ms of every frame on God of War HD's
 * main thread. An empty slot is looked at again once a second, which is how
 * soon a pad plugged in there is seen; the slots are staggered so one poll
 * never pays for all of them. */
#define PAD_EMPTY_RECHECK_MS 1000
static unsigned long long s_pad_empty_until[PAD_MAX_HOST_PORTS];

/* Which XInput slot plays as PS3 port 0 (NOTES fix 204, GitHub #47). XInput numbers pads in the order
 * Windows found them and keeps the numbers when one goes away, so a pad can sit in slot 1-3 with slot 0
 * empty, or with slot 0 held by a receiver, Steam Input or another virtual pad. Slot i used to be port i,
 * and a single-player game reads port 0 only: such a pad did nothing. Port 0 now follows the pad last
 * used (a button, a trigger or a stick pushed past halfway), else the one it had, else the lowest
 * connected slot; the slot it takes from swaps with port 0, so every pad keeps exactly one port.
 * PAD_PORT0_FOLLOW=0: slot i = port i, as before. Rumble goes to the slot behind the port. */
static int s_xi_slot_of_port[PAD_MAX_HOST_PORTS] = {0, 1, 2, 3};
static int s_xi_port0_slot = -1;
static int s_xi_follow = -1;   /* PAD_PORT0_FOLLOW, read on the first poll */

#include "pad_xi_route.h"

static void pad_poll_xinput(void)
{
    if (s_xi_follow < 0) { const char* e = getenv("PAD_PORT0_FOLLOW"); s_xi_follow = !(e && *e == '0'); }
    const int follow = s_xi_follow;
    const unsigned long long now = pad_now_ms();
    PadHostState t[PAD_MAX_HOST_PORTS];
    int ok[PAD_MAX_HOST_PORTS], act[PAD_MAX_HOST_PORTS];
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        pad_host_release(&t[i]);
        ok[i] = act[i] = 0;
        if (s_pad_empty_until[i] && now < s_pad_empty_until[i])
            continue;
        XINPUT_STATE state;
        memset(&state, 0, sizeof(state));

        DWORD result = p_xi_get_state ? p_xi_get_state((DWORD)i, &state)
                                      : ERROR_DEVICE_NOT_CONNECTED;
        if (result != ERROR_SUCCESS) {
            s_pad_empty_until[i] = now + PAD_EMPTY_RECHECK_MS
                                 + (unsigned long long)i * (PAD_EMPTY_RECHECK_MS / PAD_MAX_HOST_PORTS);
            continue;
        }
        s_pad_empty_until[i] = 0;
        ok[i] = 1;
        t[i].connected = 1;
        XINPUT_GAMEPAD* gp = &state.Gamepad;

        /* Map XInput buttons to PS3 CELL_PAD_CTRL_* */
        u16 btns = 0;
        if (gp->wButtons & XINPUT_GAMEPAD_BACK)           btns |= CELL_PAD_CTRL_SELECT;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_THUMB)     btns |= CELL_PAD_CTRL_L3;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_THUMB)    btns |= CELL_PAD_CTRL_R3;
        if (gp->wButtons & XINPUT_GAMEPAD_START)          btns |= CELL_PAD_CTRL_START;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_UP)        btns |= CELL_PAD_CTRL_UP;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT)     btns |= CELL_PAD_CTRL_RIGHT;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_DOWN)      btns |= CELL_PAD_CTRL_DOWN;
        if (gp->wButtons & XINPUT_GAMEPAD_DPAD_LEFT)      btns |= CELL_PAD_CTRL_LEFT;
        if (gp->bLeftTrigger > PAD_TRIGGER_THRESHOLD)     btns |= CELL_PAD_CTRL_L2;
        if (gp->bRightTrigger > PAD_TRIGGER_THRESHOLD)    btns |= CELL_PAD_CTRL_R2;
        if (gp->wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER)  btns |= CELL_PAD_CTRL_L1;
        if (gp->wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) btns |= CELL_PAD_CTRL_R1;
        if (gp->wButtons & XINPUT_GAMEPAD_Y)              btns |= CELL_PAD_CTRL_TRIANGLE;
        if (gp->wButtons & XINPUT_GAMEPAD_B)              btns |= CELL_PAD_CTRL_CIRCLE;
        if (gp->wButtons & XINPUT_GAMEPAD_A)              btns |= CELL_PAD_CTRL_CROSS;
        if (gp->wButtons & XINPUT_GAMEPAD_X)              btns |= CELL_PAD_CTRL_SQUARE;

        /* L3+R3 in-game menu (owner request 2026-12-12): hold both sticks
         * 600 ms on the pad behind port 0 to open it. While the menu is
         * open the buttons leave this port neutral (sticks/triggers are
         * neutralized below too) so menu presses never reach the game, and
         * the D-pad / A / B edges drive the two rows. Confirming row 0
         * raises g_ds_menu_direct_boot_off_request; the shell's frame loop
         * applies + persists it (no file IO in this TU). */
        {
            static unsigned long long chord_ms = 0;
            static int nav_was = 0;
            const int menu_pad = (i == s_xi_slot_of_port[0]);
            const unsigned raw = gp->wButtons;
            const int chord = (raw & XINPUT_GAMEPAD_LEFT_THUMB) != 0 &&
                              (raw & XINPUT_GAMEPAD_RIGHT_THUMB) != 0;
            if (menu_pad) {
                if (g_rsx_menu.open) {
                    const int up = (raw & XINPUT_GAMEPAD_DPAD_UP) != 0;
                    const int dn = (raw & XINPUT_GAMEPAD_DPAD_DOWN) != 0;
                    const int a  = (raw & XINPUT_GAMEPAD_A) != 0;
                    const int b  = (raw & XINPUT_GAMEPAD_B) != 0;
                    const int was = nav_was;
                    nav_was = (up ? 1 : 0) | (dn ? 2 : 0) | (a ? 4 : 0) | (b ? 8 : 0);
                    if (up && !(was & 1)) g_rsx_menu.sel = (g_rsx_menu.sel + 1) & 1;
                    if (dn && !(was & 2)) g_rsx_menu.sel = (g_rsx_menu.sel + 1) & 1;
                    if (a && !(was & 4)) {
                        if (g_rsx_menu.sel == 0) {
                            g_ds_menu_direct_boot_off_request = 1;
                            g_rsx_menu.off_done = 1;
                        } else {
                            g_rsx_menu.open = 0;
                        }
                    }
                    if (b && !(was & 8)) g_rsx_menu.open = 0;
                    chord_ms = 0;
                } else if (chord) {
                    if (!chord_ms) chord_ms = now ? now : 1;
                    else if (now - chord_ms >= 600) {
                        g_rsx_menu.open = 1;
                        g_rsx_menu.sel = 0;
                        nav_was = 0;
                        chord_ms = 0;
                    }
                } else {
                    chord_ms = 0;
                }
                /* The chord itself must not reach the game either. */
                if (chord) btns &= ~(CELL_PAD_CTRL_L3 | CELL_PAD_CTRL_R3);
                if (g_rsx_menu.open) btns = 0;
            }
        }

        t[i].buttons = btns;

        /* Analog sticks, each as one 2-D vector (radial deadzone, Y flipped). */
        const short deadzone = pad_xinput_deadzone();
        pad_xinput_stick(gp->sThumbLX, gp->sThumbLY, deadzone, 1.0, pad_fractured_mode(), 0,
                         &t[i].analog_lx, &t[i].analog_ly);
        pad_xinput_stick(gp->sThumbRX, gp->sThumbRY, deadzone, pad_camera_sensitivity(),
                         pad_camera_invert("PAD_CAMERA_INVERT_X") ^ pad_fractured_mode(),
                         pad_camera_invert("PAD_CAMERA_INVERT_Y"),
                         &t[i].analog_rx, &t[i].analog_ry);

        /* Triggers */
        t[i].trigger_l2 = gp->bLeftTrigger;
        t[i].trigger_r2 = gp->bRightTrigger;

        /* Pressure-sensitive buttons: XInput has digital only, so 0 or 255 */
        t[i].press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        t[i].press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        t[i].press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        t[i].press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        t[i].press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        t[i].press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        t[i].press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        t[i].press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        t[i].press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        t[i].press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
        /* Menu open: neutralize everything the block above just built
         * (buttons were already zeroed before the copy above). */
        if (g_rsx_menu.open) {
            t[i].buttons = 0;
            t[i].analog_lx = t[i].analog_ly = 0;
            t[i].analog_rx = t[i].analog_ry = 0;
            t[i].trigger_l2 = t[i].trigger_r2 = 0;
            t[i].press_up = t[i].press_down = t[i].press_left = t[i].press_right = 0;
            t[i].press_triangle = t[i].press_circle = t[i].press_cross = t[i].press_square = 0;
            t[i].press_l1 = t[i].press_r1 = 0;
        }
        act[i] = pad_xi_state_active(&t[i]);
    }

    const int p0 = follow ? pad_xi_pick_port0(s_xi_port0_slot, ok, act) : (ok[0] ? 0 : -1);
    if (p0 >= 0 && p0 != s_xi_port0_slot) {
        printf("[cellPad] port 0 <- XInput slot %d%s\n", p0,
               follow ? " (follows the pad in use)" : "");
        fflush(stdout);
    }
    if (p0 >= 0) s_xi_port0_slot = p0;
    /* The new map is built aside and each entry stored once, so cellPadSetActDirect on another thread never
     * reads a half-built one. XInput holds the motors at what they were last set to and SetActDirect sends
     * only changes: a slot that moves to another port gets that port's current level, so the pad that gave
     * up port 0 stops a rumble still running and the pad that took it gets it. */
    int map[PAD_MAX_HOST_PORTS];
    pad_xi_port_map(follow ? s_xi_port0_slot : 0, map);
    for (int port = 0; port < PAD_MAX_HOST_PORTS; port++) {
        if (map[port] == s_xi_slot_of_port[port]) continue;
        s_xi_slot_of_port[port] = map[port];
        if (p_xi_set_state && ok[map[port]]) {
            XINPUT_VIBRATION vib;
            vib.wLeftMotorSpeed  = (WORD)s_rumble[port].lo;
            vib.wRightMotorSpeed = (WORD)s_rumble[port].hi;
            p_xi_set_state((DWORD)map[port], &vib);
        }
    }
    for (int port = 0; port < PAD_MAX_HOST_PORTS; port++)
        s_host_state[port] = t[s_xi_slot_of_port[port]];
}

static void pad_init_backend(void)
{
    /* XInput needs no explicit init, only the run-time load of the DLL */
    pad_xinput_load();
}

static void pad_shutdown_backend(void)
{
    /* XInput needs no explicit shutdown */
}


void cellPad_silence_all_rumble(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_rumble[i].lo = 0;
        s_rumble[i].hi = 0;
        s_rumble[i].dirty = 0;
        s_rumble[i].sent_ms = 0;
    }
    for (int port = 0; port < PAD_MAX_HOST_PORTS; port++) {
        if (!p_xi_set_state || s_xi_slot_of_port[port] < 0) continue;
        XINPUT_VIBRATION vib;
        vib.wLeftMotorSpeed = 0;
        vib.wRightMotorSpeed = 0;
        p_xi_set_state((DWORD)s_xi_slot_of_port[port], &vib);
    }
}

#endif /* PAD_BACKEND_XINPUT */

/* ---------------------------------------------------------------------------
 * SDL2 backend
 * -----------------------------------------------------------------------*/

#if PAD_BACKEND_SDL2

static u8 pad_sdl_axis_to_u8(int raw)
{
    /* SDL axis: -32768..32767 -> 0..255 with center at 128 */
    int val = ((raw + 32768) * 255) / 65535;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

static u8 pad_sdl_trigger_to_u8(int raw)
{
    /* SDL trigger: 0..32767 -> 0..255 */
    int val = (raw * 255) / 32767;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    return (u8)val;
}

/* PS3_PAD_SDL=0: ignore physical controllers (a headless capture running
 * beside a windowed game would otherwise take the player's presses too). */
static int pad_sdl_off(void)
{
    static int off = -1;
    if (off < 0) { const char* e = getenv("PS3_PAD_SDL"); off = (e && e[0] == '0') ? 1 : 0; }
    return off;
}

/* The analog value of a PS3 trigger from the SDL inputs bound to it: the
 * trigger bound to it (the stronger, if both), full for a bound button that
 * is down. */
static u8 pad_sdl_analog(uint32_t bound, uint32_t in, u8 lt, u8 rt)
{
    u8 v = 0;
    if (bound & (1u << PIM_PAD_TRIGGER_LEFT)) v = lt;
    if ((bound & (1u << PIM_PAD_TRIGGER_RIGHT)) && rt > v) v = rt;
    if (bound & in & ((1u << PIM_PAD_TRIGGER_LEFT) - 1u)) v = 255;
    return v;
}

/* Send port i's rumble state to its controller, with a fresh duration. */
static void pad_sdl_rumble_send(int i)
{
    SDL_GameController* gc = s_sdl_controllers[i];
    PadRumble* r = &s_rumble[i];
    r->dirty = 0;
    if (!gc) return;
    const int on = r->lo || r->hi;
    SDL_GameControllerRumble(gc, r->lo, r->hi, on ? PAD_RUMBLE_HOLD_MS : 0);
    r->sent_ms = on ? pad_now_ms() : 0;
}

/* ---- hot-plug ------------------------------------------------------------
 * A DualSense over Bluetooth drops off when it is switched off or idles, and
 * comes back as a NEW SDL device (a new instance id, maybe another index).
 * This used to open controllers by device index == PS3 port and ask
 * SDL_IsGameController(port) again on every poll. With Homebrew's SDL2, which
 * is sdl2-compat over SDL3, a device index is resolved through a list that is
 * refreshed only by SDL_NumJoysticks() or by the SDL2 event filter (installed
 * with an SDL window, which the Metal build never makes): the list kept the
 * switched-off pad's instance id, SDL_IsGameController(0) stayed false, and
 * the pad that came back was never opened until the game was restarted.
 *
 * Now each poll drains SDL's joystick/controller events (nothing else here
 * reads them, and without a window nothing else does either, so they piled up
 * in the queue), closes a controller SDL says is gone, by its own handle, and
 * on a device event -- or every PAD_SDL_RESCAN_MS while a port is free, in
 * case a window's event loop ate the event -- walks the device list from
 * SDL_NumJoysticks() and opens every game controller that is not open yet:
 * into the port its GUID had last (the same pad reconnecting gets its port
 * back), else the lowest free one. A new controller starts with its motors
 * off and no rumble left over. The port reads connected again on the next
 * poll, and cellPadGetInfo/GetInfo2/PeriphGetInfo flag the change once with
 * CELL_PAD_STATUS_ASSIGN_CHANGES (port 0 is the virtual pad and never reads
 * disconnected). */
#define PAD_SDL_RESCAN_MS 1000

static int pad_sdl_port_of(SDL_JoystickID id)
{
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++)
        if (s_sdl_controllers[p] && s_sdl_ids[p] == id) return p;
    return -1;
}

/* Close port p's controller (gone, or shutting down). */
static void pad_sdl_close(int p, int gone)
{
    SDL_GameController* gc = s_sdl_controllers[p];
    if (!gc) return;
    if (gone) fprintf(stderr, "[cellPad] SDL controller on port %d disconnected (instance %d)\n", p, (int)s_sdl_ids[p]);
    else      SDL_GameControllerRumble(gc, 0, 0, 0);
    SDL_GameControllerClose(gc);
    s_sdl_controllers[p] = NULL;
    s_sdl_ids[p] = -1;
    memset(&s_rumble[p], 0, sizeof s_rumble[p]);
    pad_host_release(&s_host_state[p]);
}

/* Open every game controller SDL lists that no port has yet. */
static void pad_sdl_scan(void)
{
    const int n = SDL_NumJoysticks();   /* also refreshes sdl2-compat's index list */
    for (int idx = 0; idx < n; idx++) {
        if (!SDL_IsGameController(idx)) continue;
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(idx);
        if (id < 0 || pad_sdl_port_of(id) >= 0) continue;
        const SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(idx);
        int port = -1, back = 0;
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!s_sdl_controllers[p] && s_sdl_had[p] && !memcmp(&s_sdl_last_guid[p], &guid, sizeof guid)) { port = p; back = 1; }
        for (int p = 0; p < PAD_MAX_HOST_PORTS && port < 0; p++)
            if (!s_sdl_controllers[p]) port = p;
        if (port < 0) return;                 /* every port has a controller */
        SDL_GameController* gc = SDL_GameControllerOpen(idx);
        if (!gc) {
            fprintf(stderr, "[cellPad] SDL controller %d: open failed: %s\n", idx, SDL_GetError());
            continue;
        }
        s_sdl_controllers[port] = gc;
        s_sdl_ids[port] = id;
        s_sdl_last_guid[port] = guid;
        s_sdl_had[port] = 1;
        memset(&s_rumble[port], 0, sizeof s_rumble[port]);   /* nothing left over from before */
        SDL_GameControllerRumble(gc, 0, 0, 0);
        const char* name = SDL_GameControllerName(gc);
        fprintf(stderr, "[cellPad] SDL controller %s on port %d: %s (instance %d)%s\n",
                back ? "reconnected" : "connected", port, name ? name : "?", (int)id,
                SDL_GameControllerHasRumble(gc) ? "" : " (no rumble)");
    }
}

/* Device changes since the last poll; force = scan now (init). */
static void pad_sdl_hotplug(int force)
{
    int changed = force;
    SDL_Event ev[32];
    int got;
    /* SDL_JOYAXISMOTION (0x600) up to the touch events (0x700): every
     * joystick and game controller event, which only this file uses. */
    /* SDL installs SIGINT / SIGTERM handlers that only queue SDL_QUIT, so those signals ended
     * nothing: a launcher closing its window sent SIGTERM, the game ran on and was SIGKILLed,
     * whatever it was saving. Nothing else here reads SDL's queue: end the game the way the
     * console's Quit Game does (ps3_host_quit: REQUEST_EXITGAME, let a save finish, exit 0). */
    if (SDL_PeepEvents(ev, 1, SDL_GETEVENT, SDL_QUIT, SDL_QUIT) > 0) {
        extern void ps3_host_quit(const char* why);   /* cellSysutil.c */
        ps3_host_quit("SIGTERM / SIGINT");
    }
    while ((got = SDL_PeepEvents(ev, 32, SDL_GETEVENT, SDL_JOYAXISMOTION, SDL_JOYAXISMOTION + 0xFF)) > 0)
        for (int i = 0; i < got; i++)
            if (ev[i].type == SDL_JOYDEVICEADDED || ev[i].type == SDL_JOYDEVICEREMOVED ||
                ev[i].type == SDL_CONTROLLERDEVICEADDED || ev[i].type == SDL_CONTROLLERDEVICEREMOVED)
                changed = 1;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++)
        if (s_sdl_controllers[p] && !SDL_GameControllerGetAttached(s_sdl_controllers[p])) {
            pad_sdl_close(p, 1);
            changed = 1;
        }
    int free_port = 0;
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) if (!s_sdl_controllers[p]) free_port = 1;
    if (!free_port) return;
    const unsigned long long now = pad_now_ms();
    if (!changed && s_sdl_scan_ms && now - s_sdl_scan_ms < PAD_SDL_RESCAN_MS) return;
    s_sdl_scan_ms = now;
    pad_sdl_scan();
}

static void pad_poll_sdl2(void)
{
    if (pad_sdl_off()) {
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) s_host_state[i].connected = 0;
        return;
    }
    SDL_GameControllerUpdate();
    pad_sdl_hotplug(0);

    const PadInputMap* map = pad_map();
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        SDL_GameController* gc = s_sdl_controllers[i];
        if (!gc) {
            pad_host_release(&s_host_state[i]);
            memset(&s_rumble[i], 0, sizeof s_rumble[i]);
            continue;
        }

        s_host_state[i].connected = 1;

        /* Keep a rumble the title set going (see PAD_RUMBLE_HOLD_MS), and send
         * one cellPadSetActDirect left to this poll. */
        if (s_rumble[i].dirty ||
            (s_rumble[i].sent_ms && pad_now_ms() - s_rumble[i].sent_ms >= PAD_RUMBLE_RENEW_MS))
            pad_sdl_rumble_send(i);

        /* Every SDL input, then the PS3 controls bound to them ([controller]
         * in PS3_INPUT_MAP; by default each button is its PS3 namesake and
         * the triggers are L2/R2, pressed past 3000). */
        int lt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int rt = SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        uint32_t in = 0;
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX && b < PIM_PAD_TRIGGER_LEFT; b++)
            if (SDL_GameControllerGetButton(gc, (SDL_GameControllerButton)b)) in |= 1u << b;
        if (lt > 3000) in |= 1u << PIM_PAD_TRIGGER_LEFT;
        if (rt > 3000) in |= 1u << PIM_PAD_TRIGGER_RIGHT;
        uint32_t ctl = 0;
        for (int c = 0; c < PIM_N_CONTROLS; c++)
            if (map->pad[c] & in) ctl |= 1u << c;
        u16 btns = (u16)(ctl & 0xFFFFu);

        s_host_state[i].buttons = btns;

        /* Opt-in physical-input trace, independent of scripted input. This
         * runs under the backend poll lock and logs transitions only. */
        {
            static int trace = -1;
            static u16 previous[PAD_MAX_HOST_PORTS];
            if (trace < 0) {
                const char* e = getenv("PS3_PAD_LOG");
                trace = e && *e && *e != '0';
            }
            if (trace && btns != previous[i]) {
                /* t= is the same clock as [AUDIO-REP]/[STALL] (us -> ms); r1 = RB (attack). */
                fprintf(stderr, "[cellPad] physical t=%.1f port=%d buttons=0x%04X cross=%d r1=%d raw=0x%08X\n",
                        (double)ps3_qpc_us() / 1000.0, i, (unsigned)btns, !!(btns & CELL_PAD_CTRL_CROSS),
                        !!(btns & CELL_PAD_CTRL_R1), (unsigned)in);
            }
            previous[i] = btns;
        }

        /* Analog sticks; a stick direction bound to a button pushes its axis
         * to the end while held. */
        s_host_state[i].analog_lx = (u8)pad_dir_axis(ctl, PIM_LS_LEFT, PIM_LS_RIGHT,
                                        pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTX)));
        s_host_state[i].analog_ly = (u8)pad_dir_axis(ctl, PIM_LS_UP, PIM_LS_DOWN,
                                        pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_LEFTY)));
        s_host_state[i].analog_rx = (u8)pad_dir_axis(ctl, PIM_RS_LEFT, PIM_RS_RIGHT,
                                        pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTX)));
        s_host_state[i].analog_ry = (u8)pad_dir_axis(ctl, PIM_RS_UP, PIM_RS_DOWN,
                                        pad_sdl_axis_to_u8(SDL_GameControllerGetAxis(gc, SDL_CONTROLLER_AXIS_RIGHTY)));

        /* Analog L2/R2 from whatever is bound to them. */
        s_host_state[i].trigger_l2 = pad_sdl_analog(map->pad[PIM_L2], in, pad_sdl_trigger_to_u8(lt), pad_sdl_trigger_to_u8(rt));
        s_host_state[i].trigger_r2 = pad_sdl_analog(map->pad[PIM_R2], in, pad_sdl_trigger_to_u8(lt), pad_sdl_trigger_to_u8(rt));

        /* Pressure: SDL has digital buttons, so 0 or 255 */
        s_host_state[i].press_up       = (btns & CELL_PAD_CTRL_UP)       ? 255 : 0;
        s_host_state[i].press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? 255 : 0;
        s_host_state[i].press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? 255 : 0;
        s_host_state[i].press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? 255 : 0;
        s_host_state[i].press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        s_host_state[i].press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? 255 : 0;
        s_host_state[i].press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? 255 : 0;
        s_host_state[i].press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? 255 : 0;
        s_host_state[i].press_l1       = (btns & CELL_PAD_CTRL_L1)       ? 255 : 0;
        s_host_state[i].press_r1       = (btns & CELL_PAD_CTRL_R1)       ? 255 : 0;
    }
}

static void pad_init_backend(void)
{
    if (pad_sdl_off()) return;
    if (!s_sdl_inited) {
        if (SDL_WasInit(SDL_INIT_GAMECONTROLLER) == 0) {
            /* The game is not always the focused app: on macOS its window
             * can belong to another process (the launcher in
             * tools/host_window), and then this process is never in the
             * foreground. Controller input must not depend on focus. The
             * hint stops SDL dropping joystick events while it has no
             * focused window and lets Apple's GameController framework
             * deliver them to a background process
             * (GCController.shouldMonitorBackgroundEvents). The HIDAPI
             * drivers (DualShock 4, DualSense) read IOKit directly and never
             * cared. SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=0 in the
             * environment still wins over this. */
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef __APPLE__
            /* The hint is not enough for Xbox pads: SDL reads them through
             * GameController (MFi), whose input only arrives through a Cocoa
             * run loop this process does not run, so an Xbox Series pad was
             * listed as connected and never sent a button (a background
             * process does not even see it there). Without MFi SDL reads it
             * through IOKit like any HID pad, focus or not; DualShock 4 and
             * DualSense keep their HIDAPI drivers. SDL_JOYSTICK_MFI=1 in the
             * environment brings MFi back. */
            SDL_SetHint(SDL_HINT_JOYSTICK_MFI, "0");
#endif
            SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
        }
        s_sdl_inited = 1;
    }
    memset(s_sdl_controllers, 0, sizeof(s_sdl_controllers));
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) s_sdl_ids[p] = -1;

    const int num = SDL_NumJoysticks();
    for (int i = 0; i < num; i++)
        fprintf(stderr, "[cellPad] SDL joystick %d: %s (game controller: %s)\n", i,
                SDL_JoystickNameForIndex(i) ? SDL_JoystickNameForIndex(i) : "?",
                SDL_IsGameController(i) ? "yes" : "no");
    /* Open any controllers already connected */
    pad_sdl_hotplug(1);
}

static void pad_shutdown_backend(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) pad_sdl_close(i, 0);
    memset(s_rumble, 0, sizeof s_rumble);
}


void cellPad_silence_all_rumble(void)
{
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_rumble[i].lo = 0;
        s_rumble[i].hi = 0;
        s_rumble[i].dirty = 0;
        s_rumble[i].sent_ms = 0;
        pad_sdl_rumble_send(i);
    }
}

#endif /* PAD_BACKEND_SDL2 */

/* ---------------------------------------------------------------------------
 * Poll dispatcher
 * -----------------------------------------------------------------------*/

/* Re-poll the host at most every PAD_POLL_INTERVAL_MS; serve cached state in
 * between.
 *
 * XInputGetState is a driver call, and on a slot with nothing plugged in it is
 * an expensive one: measured at 97.6 us for a sweep of the 7 host ports on a
 * machine with no controller attached. cellPadGetData ran that sweep on EVERY
 * call, and a guest that polls the pad from a spin loop -- The Simpsons Arcade
 * Game does, in its input stage -- therefore spends its whole main thread
 * inside the input driver.
 *
 * 4 ms is 250 Hz, well above the 60 Hz a title can actually observe (and above
 * a real DualShock 3's own report rate), so no game can tell the difference,
 * including one sampling for button-press edges. */
#define PAD_POLL_INTERVAL_MS 4

static unsigned long long pad_now_ms(void)
{
#ifdef _WIN32
    /* QPC, not GetTickCount64: that only moves every ~15.6 ms, so the 4 ms gate gave ~64 sweeps a
     * second and above 60 fps every other game frame read no new report. */
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (unsigned long long)(c.QuadPart / (f.QuadPart / 1000));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull +
           (unsigned long long)ts.tv_nsec / 1000000ull;
#endif
}

#if !defined(_WIN32) || defined(PS3RECOMP_UWP)
/* ---------------------------------------------------------------------------
 * Keyboard and mouse (off Windows, and under UWP)
 *
 * The window records key state by macOS virtual key code, mouse motion,
 * wheel and buttons in a ps3_host_input block (ps3emu/host_input.h): the
 * window host in the launcher process through the shared control page, or
 * the Metal backend's own window in this one. Each poll turns that into port
 * 0's state through the bindings in PS3_INPUT_MAP (pad_input_map.h; the
 * built-in layout is in pim_defaults), together with a controller on port 0
 * if there is one.
 *
 * Mouse camera: a stick is a rate and a mouse a displacement, so the right
 * stick deflects in proportion to the mouse's speed since the last poll,
 * with a light smoothing so a frame without motion events does not snap it
 * home, and starts past the title's own dead zone so slow moves still turn.
 * Settings, the variable first, then [mouse] in PS3_INPUT_MAP:
 *   PS3_MOUSE=0              camera = false: off (keys I/J/K/L only; the
 *                            mouse buttons do nothing either)
 *   PS3_MOUSE_SENS=<f>       sensitivity: speed multiplier (default 1.0)
 *   PS3_MOUSE_INVERT_Y=1     invert_y: moving the mouse up looks down
 *   PS3_MOUSE_INVERT_X=1     invert_x: moving it right looks left
 *   PS3_MOUSE_DEADZONE=<n>   deadzone: first stick step past centre, 0-120 (30)
 *   PS3_MOUSE_CAPTURE=0      capture = false: no cursor capture, motion
 *                            counts whenever the window is key (by default a
 *                            click in the game captures the mouse, and Esc,
 *                            Cmd or leaving the app releases it)
 *   PS3_MOUSE_LOG=1          print what the mouse does to the stick
 * -------------------------------------------------------------------------*/

/* Port-0 state from a button mask and stick positions (0-255, centre 128). */
static void pad_apply(PadHostState* hs, u16 btns, int lx, int ly, int rx, int ry)
{
    hs->buttons = btns;
    hs->connected = 1;
    hs->analog_lx = (u8)lx; hs->analog_ly = (u8)ly;
    hs->analog_rx = (u8)rx; hs->analog_ry = (u8)ry;
    hs->trigger_l2 = (btns & CELL_PAD_CTRL_L2) ? 255 : 0;
    hs->trigger_r2 = (btns & CELL_PAD_CTRL_R2) ? 255 : 0;
    const u8 full = 255;
    hs->press_up       = (btns & CELL_PAD_CTRL_UP)       ? full : 0;
    hs->press_down     = (btns & CELL_PAD_CTRL_DOWN)     ? full : 0;
    hs->press_left     = (btns & CELL_PAD_CTRL_LEFT)     ? full : 0;
    hs->press_right    = (btns & CELL_PAD_CTRL_RIGHT)    ? full : 0;
    hs->press_cross    = (btns & CELL_PAD_CTRL_CROSS)    ? full : 0;
    hs->press_circle   = (btns & CELL_PAD_CTRL_CIRCLE)   ? full : 0;
    hs->press_square   = (btns & CELL_PAD_CTRL_SQUARE)   ? full : 0;
    hs->press_triangle = (btns & CELL_PAD_CTRL_TRIANGLE) ? full : 0;
    hs->press_l1       = (btns & CELL_PAD_CTRL_L1)       ? full : 0;
    hs->press_r1       = (btns & CELL_PAD_CTRL_R1)       ? full : 0;
}

/* A stick value from a mouse speed (stick units, + = right/down) past a
 * dead zone of `dz`. */
static int pad_mouse_axis(float v, int dz)
{
    if (v > -0.5f && v < 0.5f) return 128;
    float m = (v < 0 ? -v : v) + (float)dz;
    if (m > 127.0f) m = 127.0f;
    return v < 0 ? 128 - (int)(m + 0.5f) - (m >= 127.0f ? 1 : 0) : 128 + (int)(m + 0.5f);
}

/* A wheel notch is a press: down for 70 ms, then up for 50 ms so the next
 * notch is a press of its own; up to 3 queued. */
typedef struct { int pending; unsigned long long down_until, up_until; } PadPulse;
static int pad_pulse(PadPulse* p, unsigned long long now)
{
    if (now < p->down_until) return 1;
    if (now < p->up_until) return 0;
    if (p->pending > 0) { p->pending--; p->down_until = now + 70; p->up_until = now + 120; return 1; }
    return 0;
}

/* An int setting: the variable, else the file's value (-1 = not there), else `def`. */
static int pad_env_int(const char* var, int file, int def)
{
    const char* e = getenv(var);
    return e && *e ? atoi(e) : file >= 0 ? file : def;
}

static int s_mouse_on = -1, s_mouse_invert_x, s_mouse_invert_y, s_mouse_dz, s_mouse_capture, s_mouse_log;
static float s_mouse_sens;
static void pad_mouse_settings_load(void)
{
    if (s_mouse_on >= 0) return;
    const PadInputMap* map = pad_map();
    const char* e = getenv("PS3_MOUSE_SENS");
    s_mouse_sens     = e && *e ? (float)atof(e) : map->mouse_sens > 0.0f ? map->mouse_sens : 1.0f;
    if (!(s_mouse_sens > 0.0f)) s_mouse_sens = 1.0f;
    s_mouse_invert_x = pad_env_int("PS3_MOUSE_INVERT_X", map->mouse_invert_x, 0) != 0;
    s_mouse_invert_y = pad_env_int("PS3_MOUSE_INVERT_Y", map->mouse_invert_y, 0) != 0;
    s_mouse_dz       = pad_env_int("PS3_MOUSE_DEADZONE", map->mouse_deadzone, 30);
    if (s_mouse_dz < 0) s_mouse_dz = 0;
    if (s_mouse_dz > 120) s_mouse_dz = 120;
    s_mouse_capture  = pad_env_int("PS3_MOUSE_CAPTURE", map->mouse_capture, 1) != 0;
    s_mouse_log      = getenv("PS3_MOUSE_LOG") ? 1 : 0;
    s_mouse_on       = pad_env_int("PS3_MOUSE", map->mouse_camera, 1) != 0;
}

/* PS3_INPUT_MODE: what drives the game.
 *   both (default)   controllers, keyboard and mouse together
 *   controller       controllers only: keys and the mouse do nothing
 *   keyboard         keyboard and mouse only: controllers are ignored */
enum { PAD_MODE_BOTH, PAD_MODE_CONTROLLER, PAD_MODE_KEYBOARD };
static int s_input_mode = -1;
static int pad_input_mode_from(const char* e)
{
    if (!e || !*e) return PAD_MODE_BOTH;
    if (pad_str_ieq(e, "controller") || pad_str_ieq(e, "pad") || pad_str_ieq(e, "gamepad")) return PAD_MODE_CONTROLLER;
    if (pad_str_ieq(e, "keyboard") || pad_str_ieq(e, "kbm") || pad_str_ieq(e, "keyboard_mouse") ||
        pad_str_ieq(e, "mouse")) return PAD_MODE_KEYBOARD;
    if (!pad_str_ieq(e, "both") && !pad_str_ieq(e, "all"))
        fprintf(stderr, "[cellPad] PS3_INPUT_MODE=%s: expected both, controller or keyboard; both\n", e);
    return PAD_MODE_BOTH;
}
static int pad_input_mode(void)
{
    int m = s_input_mode;
    if (m < 0) { m = pad_input_mode_from(getenv("PS3_INPUT_MODE")); s_input_mode = m; }
    return m;
}

/* ---- Menus (Demon's Souls NOTES fixes 89, 93, on macOS 133) ----------------
 * While a menu is open the mouse is the menu's: the window frees the cursor
 * (PS3_HOST_INPUT_MENU), left click = confirm, right click = back, the wheel =
 * d-pad up / down, the side buttons and PageUp / PageDown = L1 / R1. The arrow
 * selects what it is over and a click confirms it, through the game's own
 * pointing code (ppu_recomp_086.cpp), which reads ps3_host_pointer. Windows
 * rules, same meaning: a button held when a menu opens stays dead in it, one
 * pressed in the menu and held when it closes stays dead until released, and a
 * resting mouse never fights the keys or a pad (pointer authority).
 * PAD_MENU_MOUSE=0 or DES_POINT=0 as on Windows; DES_MENU_LOG=1, DES_POINT_LOG=1.
 * TEST (the real mouse and keys are then ignored; times as PAD_CLOCK):
 *   PAD_TEST_GUEST="<sec>:<x>,<y>;..."       the arrow at menu units x, y
 *   PAD_TEST_MBTN="<sec>:<mask>:<dur>;..."   mouse buttons (1 left, 2 right, 8 / 16 side)
 *   PAD_TEST_WHEEL="<sec>:<notches>;..."     wheel notches (+ = up) */
#define PAD_MENU_GATE 0x7FFF777Fu
#define PAD_MK_PAGEUP   116u
#define PAD_MK_PAGEDOWN 121u
static _Atomic unsigned  s_menu_mask;
static _Atomic int       s_hit_state = -1;   /* -1 no pointing dialog, 0 no item, 1 selected, 2 another item */
static _Atomic int       s_ptr_auth, s_ptr_inside;
static _Atomic unsigned  s_ptr_seq, s_menu_epoch;
static _Atomic long long s_ptr_pos;          /* layout units * 10: x in the high half, y in the low */
static _Atomic unsigned  s_pad_reports;      /* fresh port-0 reports handed to the game */
static uint32_t          s_mouse_stale;      /* buttons dead until released */
static int s_point_on = -1;

static int pad_point_on(void)
{
    if (s_point_on < 0) { const char* e = getenv("DES_POINT"); s_point_on = (e && *e == '0') ? 0 : 1; }
    return s_point_on;
}
void ps3_host_menu_state(unsigned mask)
{
    static int log = -1;
    if (log < 0) { const char* e = getenv("DES_MENU_LOG"); log = (e && *e == '1') ? 1 : 0; }
    const unsigned old = atomic_exchange(&s_menu_mask, mask);
    if (log && old != mask)
        fprintf(stderr, "[menu] mask %08X -> %08X%s\n", old, mask,
                (mask & PAD_MENU_GATE) ? "  (menu open: mouse = menu controls)" : "");
}
void ps3_host_point_hit(int state) { atomic_store(&s_hit_state, state); }
int ps3_host_pointer_pos(float* x, float* y)
{
    if (!atomic_load(&s_ptr_inside)) return 0;
    const long long p = atomic_load(&s_ptr_pos);
    *x = (float)(int)(p >> 32) / 10.0f; *y = (float)(int)(p & 0xFFFFFFFF) / 10.0f;
    return 1;
}
int ps3_host_pointer(float* x, float* y, unsigned* seq)
{
    for (int tries = 0; tries < 4; tries++) {   /* the position and its move counter as one pair */
        const unsigned s1 = atomic_load(&s_ptr_seq);
        const long long p = atomic_load(&s_ptr_pos);
        if (!atomic_load(&s_ptr_auth)) return 0;
        if (atomic_load(&s_ptr_seq) != s1) continue;
        *x = (float)(int)(p >> 32) / 10.0f; *y = (float)(int)(p & 0xFFFFFFFF) / 10.0f;
        if (seq) *seq = s1;
        return 1;
    }
    return 0;
}
static int pad_menu_active(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("PAD_MENU_MOUSE"); on = !(e && e[0] == '0'); }
    if (!on) return 0;
    /* the title and profile select run with mask 0: a pointing-aware dialog with focus is a menu too */
    return (atomic_load(&s_menu_mask) & PAD_MENU_GATE) != 0 ||
           (pad_point_on() && atomic_load(&s_hit_state) >= 0);
}

/* The scripted mouse; 1 = a script is set, and it replaces the real mouse. */
static int pad_test_mouse(uint32_t* b, int* px, int* py, int* valid, int32_t* wheel)
{
    enum { MAX = 32 };
    static struct { double t; int x, y; } pt[MAX];
    static struct { double t, dur; uint32_t m; } mb[MAX];
    static struct { double t; int n; } wh[MAX];
    static int np = -1, nb, nw;
    static unsigned long long t0;
    if (np < 0) {
        np = 0; t0 = pad_now_ms();
        const char* e = getenv("PAD_TEST_GUEST");
        while (e && *e && np < MAX) { double t; int x, y;
            if (sscanf(e, "%lf:%d,%d", &t, &x, &y) == 3) { pt[np].t = t; pt[np].x = x; pt[np].y = y; np++; }
            e = strchr(e, ';'); if (e) e++; }
        e = getenv("PAD_TEST_MBTN");
        while (e && *e && nb < MAX) { double t, d; unsigned m;
            if (sscanf(e, "%lf:%u:%lf", &t, &m, &d) == 3) { mb[nb].t = t; mb[nb].m = m; mb[nb].dur = d; nb++; }
            e = strchr(e, ';'); if (e) e++; }
        e = getenv("PAD_TEST_WHEEL");
        while (e && *e && nw < MAX) { double t; int n;
            if (sscanf(e, "%lf:%d", &t, &n) == 2) { wh[nw].t = t; wh[nw].n = n; nw++; }
            e = strchr(e, ';'); if (e) e++; }
    }
    if (!np && !nb && !nw) return 0;
    if (!b) return 1;
    const double t = pad_clock(t0);
    *b = 0; *wheel = 0; *valid = 0;
    for (int i = 0; i < np; i++) if (t >= pt[i].t) { *px = pt[i].x * 10; *py = pt[i].y * 10; *valid = 1; }
    for (int i = 0; i < nb; i++) if (t >= mb[i].t && t < mb[i].t + mb[i].dur) *b |= mb[i].m;
    for (int i = 0; i < nw; i++) if (wh[i].n && t >= wh[i].t) { *wheel += wh[i].n * 16; wh[i].n = 0; }
    return 1;
}

static int pad_mac_stick_moved(u8 v) { return v < 128 - 40 || v > 128 + 40; }
static _Atomic int s_kbm_active = 1;
static int s_kbm_last = 1;              /* the keyboard / mouse was used more recently than the pad */
int ps3_host_kbm_active(void) { return atomic_load(&s_kbm_active); }

/* One poll of the mouse as menu controls. 1 = a menu is open and this poll is done. */
static int pad_menu_mouse(ps3_host_input* in, int32_t wheel, uint32_t* ctl)
{
    static int menu_was, lr_was;
    static uint32_t carry;
    uint32_t b = atomic_load(&in->mouse_buttons);
    int px = atomic_load(&in->pointer_x), py = atomic_load(&in->pointer_y);
    int valid = (int)atomic_load(&in->pointer_valid);
    int cap = (int)atomic_load(&in->captured);
    if (pad_test_mouse(&b, &px, &py, &valid, &wheel)) cap = 0;
    const unsigned mask_now = atomic_load(&s_menu_mask);
    const int menu = pad_menu_active();

    if (menu && !menu_was) {
        carry = b; s_mouse_stale |= b;
        atomic_fetch_add(&s_menu_epoch, 1u);
    } else if (!menu && menu_was) {
        s_mouse_stale = (s_mouse_stale & ~b) | (b & ~carry);
        carry = 0;
    } else if (menu) {
        carry &= b;
    }
    s_mouse_stale &= b;
    menu_was = menu;
    if (!menu) {
        lr_was = 0;
        atomic_store(&s_ptr_auth, 0); atomic_store(&s_ptr_inside, 0);
        return 0;
    }

    const uint32_t live = b & ~s_mouse_stale;
    const int lmb = (live & 1u) != 0, rmb = (live & 2u) != 0;
    int cross = lmb;
    if (pad_point_on() && !cap && atomic_load(&s_ptr_inside)) {
        /* A left click confirms only on an item: on the selected one it confirms; on another
         * it selects it, then confirms once the game has moved there; on none it does nothing.
         * Modes: 0 idle, 1 confirm while held, 2 dropped, 3 waiting for the selection,
         * 4 deciding (the hit state lags the arrow by a step or two). */
        static int mode, wait, lmb_prev, pulse;
        static unsigned decide_mark, pulse_mark;
        const int st = atomic_load(&s_hit_state);
        const unsigned reports = atomic_load(&s_pad_reports);
        if (lmb && !lmb_prev) {
            static int lg = -1;
            if (lg < 0) { const char* e = getenv("DES_POINT_LOG"); lg = (e && *e && *e != '0') ? 1 : 0; }
            if (lg) fprintf(stderr, "[pt-click] hit=%d\n", st);
            if (st == 2) { atomic_fetch_add(&s_ptr_seq, 1u); atomic_store(&s_ptr_auth, 1); mode = 3; wait = 30; }
            else if (st == 0) { mode = 4; decide_mark = reports; }
            else mode = 1;
        }
        lmb_prev = lmb;
        if (mode == 4) {
            if (st == 2) { atomic_fetch_add(&s_ptr_seq, 1u); atomic_store(&s_ptr_auth, 1); mode = 3; wait = 30; }
            else if (st == 1 || st < 0) { mode = lmb ? 1 : 0; if (!lmb) { pulse = 1; pulse_mark = reports; } }
            else if (reports - decide_mark >= 3u) mode = lmb ? 2 : 0;
        }
        if (mode == 3) {
            if (st == 1) { mode = lmb ? 1 : 0; if (!lmb) { pulse = 1; pulse_mark = reports; } }
            else if (--wait <= 0) mode = 0;
        } else if (!lmb && mode != 4) mode = 0;
        cross = mode == 1 && lmb;
        if (pulse) { if (reports - pulse_mark < 2u) cross = 1; else pulse = 0; }   /* 2 fresh reports */
    }
    if (cross) *ctl |= CELL_PAD_CTRL_CROSS;
    if (rmb)   *ctl |= CELL_PAD_CTRL_CIRCLE;
    const int menu_click = (lmb || rmb) && !lr_was;
    lr_was = lmb || rmb;
    const uint32_t k3 = atomic_load(&in->keys[PAD_MK_PAGEUP >> 5]);
    if ((live & 8u)  || (k3 >> (PAD_MK_PAGEUP & 31) & 1u))   *ctl |= CELL_PAD_CTRL_L1;
    if ((live & 16u) || (k3 >> (PAD_MK_PAGEDOWN & 31) & 1u)) *ctl |= CELL_PAD_CTRL_R1;

    /* The wheel: each notch one d-pad press, held then released for PAD_WHEEL_HOLD fresh reports
     * (the game's repeat detector needs a release). At most 8 queued; dropped when the menu changes
     * or on a click, so leftover notches never move another menu's cursor. */
    {
        static int hold = -1, rem, phase, dir, qn, qh;
        static signed char q[8];
        static unsigned last_mask, mark;
        if (hold < 0) { const char* e = getenv("PAD_WHEEL_HOLD"); hold = e ? atoi(e) : 2; if (hold < 1 || hold > 30) hold = 2; }
        rem += wheel;
        int notches = rem / 16;
        rem -= notches * 16;
        if (mask_now != last_mask || menu_click) { qn = 0; rem = 0; notches = 0; }
        last_mask = mask_now;
        for (; notches && qn < 8; notches += notches > 0 ? -1 : 1, qn++)
            q[(qh + qn) & 7] = (signed char)(notches > 0 ? 1 : -1);
        const unsigned now = atomic_load(&s_pad_reports);
        if (phase == 1 && now - mark >= (unsigned)hold) { phase = 2; mark = now; }
        else if (phase == 2 && now - mark >= (unsigned)hold) phase = 0;
        if (phase == 0 && qn) { dir = q[qh]; qh = (qh + 1) & 7; qn--; phase = 1; mark = now; }
        if (phase == 1) *ctl |= dir > 0 ? CELL_PAD_CTRL_UP : CELL_PAD_CTRL_DOWN;
    }

    if (pad_point_on() && !cap) {
        /* A move = 2+ menu units; the first sample after a menu opens grants no authority. */
        static int last_x = -100000, last_y = -100000;
        static unsigned epoch = ~0u;
        const unsigned now_epoch = atomic_load(&s_menu_epoch);
        if (epoch != now_epoch) { epoch = now_epoch; last_x = last_y = -100000; }
        if (valid) atomic_store(&s_ptr_pos, ((long long)px << 32) | (long long)(unsigned)py);
        atomic_store(&s_ptr_inside, valid);
        if (valid && (abs(px - last_x) >= 20 || abs(py - last_y) >= 20)) {
            const int first = last_x == -100000;
            last_x = px; last_y = py;
            if (!first || getenv("PAD_TEST_GUEST")) { atomic_fetch_add(&s_ptr_seq, 1u); atomic_store(&s_ptr_auth, 1); }
            static int log = -1;
            if (log < 0) { const char* e = getenv("DES_POINT_LOG"); log = (e && *e && *e != '0') ? 1 : 0; }
            if (log) fprintf(stderr, "[pt-ptr] menu (%.1f,%.1f)%s\n", px / 10.0, py / 10.0, first ? " (first sample)" : "");
        }
        if (!valid) atomic_store(&s_ptr_auth, 0);
        const uint32_t dirs = CELL_PAD_CTRL_UP | CELL_PAD_CTRL_DOWN | CELL_PAD_CTRL_LEFT | CELL_PAD_CTRL_RIGHT;
        const uint32_t wasd = (1u << PIM_LS_UP) | (1u << PIM_LS_DOWN) | (1u << PIM_LS_LEFT) | (1u << PIM_LS_RIGHT);
        const PadHostState* ps = &s_host_state[0];
        if ((*ctl & (dirs | wasd)) ||
            (ps->connected && ((ps->buttons & dirs) || pad_mac_stick_moved(ps->analog_lx) || pad_mac_stick_moved(ps->analog_ly) ||
                               pad_mac_stick_moved(ps->analog_rx) || pad_mac_stick_moved(ps->analog_ry))))
            atomic_store(&s_ptr_auth, 0);
    }
    return 1;
}

/* What the window should do with the mouse (ps3_host_input.game_flags). */
static uint32_t pad_mouse_flags(void)
{
    pad_mouse_settings_load();
    uint32_t f = PS3_HOST_INPUT_ACTIVE;
    if (s_mouse_on && pad_input_mode() != PAD_MODE_CONTROLLER) {
        f |= PS3_HOST_INPUT_MOUSE_CAMERA;
        if (s_mouse_capture) f |= PS3_HOST_INPUT_CAPTURE;
        if (pad_menu_active()) f |= PS3_HOST_INPUT_MENU;
    }
    return f;
}

/* Mouse buttons and wheel -> controls in *ctl; motion -> *mrx and *mry (-1
 * when the mouse is not moving, so the keys keep the right stick). */
static void pad_poll_mouse(ps3_host_input* in, uint32_t* ctl, int* mrx, int* mry)
{
    static float sx, sy; static unsigned long long last;
    static int32_t wheel_acc; static PadPulse wheel_up, wheel_down;
    const PadInputMap* map = pad_map();
    *mrx = *mry = -1;
    pad_mouse_settings_load();
    /* Drained whatever the setting, so nothing is left to jump the camera
     * when the mouse comes back. */
    const int32_t dx = atomic_exchange(&in->mouse_dx, 0);
    const int32_t dy = atomic_exchange(&in->mouse_dy, 0);
    const int32_t w  = atomic_exchange(&in->wheel, 0);
    if (!s_mouse_on) return;
    if (pad_menu_mouse(in, w, ctl)) return;   /* a menu is open: the mouse is its controls */
    const unsigned long long now = pad_now_ms();
    uint32_t b = atomic_load(&in->mouse_buttons) & ~s_mouse_stale;
    if ((w > 0 && wheel_acc < 0) || (w < 0 && wheel_acc > 0)) wheel_acc = 0;   /* turned back */
    wheel_acc += w;
    while (wheel_acc >= 16)  { wheel_acc -= 16; if (wheel_up.pending < 3)   wheel_up.pending++; }
    while (wheel_acc <= -16) { wheel_acc += 16; if (wheel_down.pending < 3) wheel_down.pending++; }
    if (pad_pulse(&wheel_up, now))   b |= PIM_MOUSE_WHEEL_UP;
    if (pad_pulse(&wheel_down, now)) b |= PIM_MOUSE_WHEEL_DOWN;
    if (b)
        for (int c = 0; c < PIM_N_CONTROLS; c++)
            if (map->mouse[c] & b) *ctl |= 1u << c;
    unsigned long long dt = last ? now - last : 16;
    last = now;
    if (dt < 1) dt = 1;
    if (dt > 100) dt = 100;                 /* a long gap is not one slow move */
    /* px per ms; 1.5 px/ms (a brisk flick) reaches full deflection at SENS 1. */
    const float k = 127.0f / 1.5f * s_mouse_sens;
    const float vx = (float)dx / 16.0f / (float)dt * k * (s_mouse_invert_x ? -1.0f : 1.0f);
    const float vy = (float)dy / 16.0f / (float)dt * k * (s_mouse_invert_y ? -1.0f : 1.0f);
    sx = sx * 0.35f + vx * 0.65f;
    sy = sy * 0.35f + vy * 0.65f;
    if (sx > -0.5f && sx < 0.5f) sx = 0.0f;
    if (sy > -0.5f && sy < 0.5f) sy = 0.0f;
    if (sx != 0.0f) *mrx = pad_mouse_axis(sx, s_mouse_dz);
    if (sy != 0.0f) *mry = pad_mouse_axis(sy, s_mouse_dz);   /* deltaY > 0 = down, as the stick */
    if (s_mouse_log) {
        static int logged; static int lrx = -1, lry = -1; static uint32_t lb;
        if (logged < 400 && (*mrx != lrx || *mry != lry || b != lb)) {
            logged++; lrx = *mrx; lry = *mry; lb = b;
            printf("[cellPad] mouse: d=(%d,%d)/16 px in %llu ms -> rx=%d ry=%d buttons=0x%X\n",
                   dx, dy, dt, *mrx, *mry, b); fflush(stdout);
        }
    }
}

#if defined(__ANDROID__)
/* Android: the on-screen controls (android/.../TouchControls.java, through android_main.cpp) as one more
 * source on port 0, merged after the keyboard as the keyboard is merged with a pad: buttons OR-ed, a
 * stick the touch moves wins over the others. buttons: CELL_PAD_CTRL_* (DIGITAL1 | DIGITAL2 << 8);
 * sticks: lx | ly << 8 | rx << 16 | ry << 24, 0 = left/up, 128 centre, 255 = right/down. Written by the
 * UI thread, read here: one atomic word each. */
static uint32_t s_touch_btns;
static uint32_t s_touch_sticks = 0x80808080u;
void ps3_pad_touch_set(uint32_t buttons, uint32_t sticks)
{
    __atomic_store_n(&s_touch_btns, buttons & 0xFFFFu, __ATOMIC_RELEASE);
    __atomic_store_n(&s_touch_sticks, sticks, __ATOMIC_RELEASE);
}
static void pad_merge_touch(void)
{
    const uint32_t tb = __atomic_load_n(&s_touch_btns, __ATOMIC_ACQUIRE);
    const uint32_t ts = __atomic_load_n(&s_touch_sticks, __ATOMIC_ACQUIRE);
    if (!tb && ts == 0x80808080u) return;   /* nothing touched: port 0 as the others left it */
    PadHostState* hs = &s_host_state[0];
    int lx = (int)(ts & 255), ly = (int)(ts >> 8 & 255), rx = (int)(ts >> 16 & 255), ry = (int)(ts >> 24);
    if (!hs->connected) { hs->analog_lx = hs->analog_ly = hs->analog_rx = hs->analog_ry = 128; hs->buttons = 0;
                          hs->trigger_l2 = hs->trigger_r2 = 0; }
    if (lx == 128) lx = hs->analog_lx;
    if (ly == 128) ly = hs->analog_ly;
    if (rx == 128) rx = hs->analog_rx;
    if (ry == 128) ry = hs->analog_ry;
    const u8 l2 = hs->trigger_l2, r2 = hs->trigger_r2;
    pad_apply(hs, (u16)(hs->buttons | tb), lx, ly, rx, ry);
    if (l2 > hs->trigger_l2) hs->trigger_l2 = l2;   /* keep a real trigger's analog value */
    if (r2 > hs->trigger_r2) hs->trigger_r2 = r2;
}
#endif

/* Port 0 from the keyboard and mouse. With a real pad on port 0 (`merge`:
 * the SDL poll filled it), they add to it instead: buttons are OR-ed, and an
 * axis the keys or mouse move wins over the pad's, so an idle paired
 * controller does not switch the keyboard off. */
static void pad_poll_keys(int merge)
{
    ps3_host_input* in = ps3_pad_host_input();
    const PadInputMap* map = pad_map();
    const uint32_t flags = pad_mouse_flags();
    if (atomic_load(&in->game_flags) != flags) atomic_store(&in->game_flags, flags);
    uint32_t keys[4];
    for (int i = 0; i < 4; i++) keys[i] = pad_test_mouse(NULL, NULL, NULL, NULL, NULL) ? 0 : atomic_load(&in->keys[i]);
    uint32_t ctl = 0;
    if (keys[0] | keys[1] | keys[2] | keys[3])
        for (int c = 0; c < PIM_N_CONTROLS; c++)
            if (pim_keys_hit(map, c, keys)) ctl |= 1u << c;
    int mrx, mry;
    pad_poll_mouse(in, &ctl, &mrx, &mry);
    {   /* which icons the game shows (fix 91): whatever was used last, the keyboard / mouse without a pad */
        const PadHostState* p0 = &s_host_state[0];
        const int test = pad_test_mouse(NULL, NULL, NULL, NULL, NULL);
        const uint32_t any_key = keys[0] | keys[1] | keys[2] | keys[3];
        if (merge && (p0->buttons || pad_mac_stick_moved(p0->analog_lx) || pad_mac_stick_moved(p0->analog_ly) ||
                      pad_mac_stick_moved(p0->analog_rx) || pad_mac_stick_moved(p0->analog_ry) ||
                      p0->trigger_l2 > 30 || p0->trigger_r2 > 30)) s_kbm_last = 0;
        if (test || any_key || atomic_load(&in->mouse_buttons) || atomic_load(&in->captured)) s_kbm_last = 1;
        s_kbm_active = pad_input_mode() != PAD_MODE_CONTROLLER && (!merge || s_kbm_last);
    }
    if (pad_input_mode() == PAD_MODE_CONTROLLER) { ctl = 0; mrx = mry = -1; }
    u16 btns = (u16)(ctl & 0xFFFFu);
    /* Stick axes: 0 = left/up, 255 = right/down. */
    int lx = pad_dir_axis(ctl, PIM_LS_LEFT, PIM_LS_RIGHT, 128);
    int ly = pad_dir_axis(ctl, PIM_LS_UP, PIM_LS_DOWN, 128);
    int rx = pad_dir_axis(ctl, PIM_RS_LEFT, PIM_RS_RIGHT, 128);
    int ry = pad_dir_axis(ctl, PIM_RS_UP, PIM_RS_DOWN, 128);
    if (mrx >= 0) rx = mrx;   /* mouse motion wins over I/J/K/L while it moves */
    if (mry >= 0) ry = mry;
    PadHostState* hs = &s_host_state[0];
    if (merge) {
        btns |= hs->buttons;
        if (lx == 128) lx = hs->analog_lx;
        if (ly == 128) ly = hs->analog_ly;
        if (rx == 128) rx = hs->analog_rx;
        if (ry == 128) ry = hs->analog_ry;
        const u8 l2 = hs->trigger_l2, r2 = hs->trigger_r2;
        pad_apply(hs, btns, lx, ly, rx, ry);
        if (l2 > hs->trigger_l2) hs->trigger_l2 = l2;   /* keep an analog trigger's own value */
        if (r2 > hs->trigger_r2) hs->trigger_r2 = r2;
        return;
    }
    { static u16 said = 0;
      if (btns != said) {
          static int n = 0;
          if (PS3_LOG_FIRST(n, 4)) { printf("[cellPad] keyboard/mouse on port 0 (buttons 0x%04X)\n", btns); fflush(stdout); }
          said = btns;
      } }
    pad_apply(hs, btns, lx, ly, rx, ry);
}
#endif /* !_WIN32 */

static void pad_poll_backend(void)
{
    static unsigned long long s_last_ms = 0;
    unsigned long long now = pad_now_ms();
    if (s_last_ms && now - s_last_ms < PAD_POLL_INTERVAL_MS) return;
    if (!pad_lock_try()) return;   /* another thread is polling: its result serves this read */
    s_last_ms = now;
    /* A real pad streams reports at roughly this rate whether or not anything
     * changed, and libpad buffers them; a fresh sweep is a fresh report for
     * every port. cellPadGetData hands each one out exactly once. */
    for (int _i = 0; _i < PAD_MAX_HOST_PORTS; _i++) s_data_fresh[_i] = 1;

#if PAD_BACKEND_XINPUT
    /* PAD_NO_XINPUT=1: ignore Xbox pads (test runs: a connected controller would otherwise
     * drive the test window and hide the keyboard layout, which is only polled without one). */
    { static int no_x = -1; if (no_x < 0) no_x = getenv("PAD_NO_XINPUT") ? 1 : 0;
      if (!no_x) pad_poll_xinput();
      else s_host_state[0].connected = 0; }   /* the XInput poll resets this; the keyboard sets it */
#elif PAD_BACKEND_SDL2
    ps3_sdl_lock();
    pad_poll_sdl2();
    ps3_sdl_unlock();
#endif
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    /* PAD_TEST_FAKE_PAD=1 (TEST): port 0 acts as a connected, idle XInput pad, to check the
     * keyboard still works beside one (pad_poll_keyboard). "<sec>:<hex mask>:<dur>,..." instead of 1
     * also holds those buttons on it from <sec> for <dur> s (pad vs keyboard icons, fix 91). */
    { static int fake = -1; static int fn = 0; static struct { double t, dur; unsigned m; } fe[16];
      static unsigned long long ft0;
      if (fake < 0) {
          const char* e = getenv("PAD_TEST_FAKE_PAD"); fake = e ? 1 : 0; ft0 = GetTickCount64();
          while (e && strchr(e, ':') && fn < 16) {
              const char* c1 = strchr(e, ':'); const char* c2 = strchr(c1 + 1, ':'); if (!c2) break;
              fe[fn].t = atof(e); fe[fn].m = (unsigned)strtoul(c1 + 1, NULL, 16); fe[fn].dur = atof(c2 + 1); fn++;
              e = strchr(c2, ','); if (e) e++;
          }
      }
      if (fake && !s_host_state[0].connected) {
          pad_host_release(&s_host_state[0]); s_host_state[0].connected = 1;
          const double t = pad_clock(ft0);
          for (int i = 0; i < fn; i++)
              if (t >= fe[i].t && t < fe[i].t + fe[i].dur) s_host_state[0].buttons |= (u16)fe[i].m;
      } }
    pad_poll_keyboard();
#else
    /* PS3_INPUT_MODE=keyboard: the game does not see the controllers. */
    if (pad_input_mode() == PAD_MODE_KEYBOARD)
        for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
            memset(&s_host_state[i], 0, sizeof s_host_state[i]);
            s_host_state[i].analog_lx = s_host_state[i].analog_ly = 128;
            s_host_state[i].analog_rx = s_host_state[i].analog_ry = 128;
        }
    /* The keyboard and mouse always count; with a real pad on port 0 they
     * are merged into it. */
    pad_poll_keys(s_host_state[0].connected);
#if defined(__ANDROID__)
    pad_merge_touch();
#endif
#endif
    s_dbg_polls++;
    pad_track_assign();
    pad_unlock();
}

/* Perf log (Demon's Souls DES_PERF): port 0's right stick as the title last read it, where it
 * came from (1 = XInput pad, 2 = keyboard + mouse), and since the previous call the host polls
 * and the mouse movement in pixels. Racy reads of plain ints: diagnostics only. */
int ps3_host_pad_debug(int* rx, int* ry, int* polls, int* mdx, int* mdy)
{
    *rx = (int)s_host_state[0].analog_rx - 128; *ry = (int)s_host_state[0].analog_ry - 128;
    *polls = s_dbg_polls; s_dbg_polls = 0;
    *mdx = s_dbg_mdx; *mdy = s_dbg_mdy; s_dbg_mdx = s_dbg_mdy = 0;
    return s_host_state[0].connected ? (s_dbg_kb ? 2 : 1) : 0;
}

/* Per-flip mod-menu tick (project/ds_modmenu.cpp dsmod_step_here). NULL while the menu is off. Project sets it, so
 * this file never links project code. */
void (*volatile g_ps3_modmenu_tick)(void);
/* Arms the menu from DES_MODMENU. Project registers it at static init; cellPadInit calls it once, which is after
 * des.ini has been applied. */
void (*g_ps3_modmenu_arm)(void);
static u32 s_modmenu_tick_flip;
static int s_modmenu_tick_seen;
/* The tick runs once per guest flip (cellGcm_flip_request_count), however often the game polls the pad. */
static void pad_modmenu_tick_once(void)
{
    const u32 f = cellGcm_flip_request_count();
    if (s_modmenu_tick_seen && f == s_modmenu_tick_flip) return;
    s_modmenu_tick_seen = 1;
    s_modmenu_tick_flip = f;
    void (*t)(void) = g_ps3_modmenu_tick;
    if (t) t();
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellPadInit(u32 max_connect)
{
    printf("[cellPad] Init(max_connect=%u)\n", max_connect);
    if (g_ps3_modmenu_arm) g_ps3_modmenu_arm();   /* DES_MODMENU, read now that des.ini is applied (no-op when off) */
    /* Startup-stall audit (ps3recomp #405: ~40 s black start from SDL gamepad
     * init under InitOnceExecuteOnce -- that path does not exist here: Windows
     * incl. UWP takes the XInput backend, xinputuap linked, no DLL load, no
     * SDL subsystem, no enumeration wait). This line PROVES it on every boot:
     * expect ~0 ms. */
    const unsigned long long _t0 = pad_now_ms();

    if (s_pad_initialized)
        return CELL_PAD_ERROR_ALREADY_OPENED;

    /* The bound is the 127-slot pad table, not the 7 ports: larger requests
     * are accepted and clamped. Resistance: Fall of Man asks for 8; rejected,
     * the library stayed closed, every GetInfo failed and the title never
     * polled the pad -- stuck on "Press the START button". */
    if (max_connect == 0 || max_connect > 127)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_map_load();   /* PS3_INPUT_MAP, before any poll can read it */
    s_pad_initialized = 1;
    s_max_connect = max_connect > CELL_PAD_MAX_PORT_NUM ? CELL_PAD_MAX_PORT_NUM : max_connect;
    memset(s_port_setting, 0, sizeof(s_port_setting));
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
        pad_host_release(&s_host_state[i]);

    pad_lock();
    ps3_sdl_lock();
    pad_init_backend();
    ps3_sdl_unlock();
    pad_unlock();

    /* Do an initial poll to detect connected controllers */
    pad_poll_backend();
    /* What is there at start is the baseline; only later changes are
     * flagged CELL_PAD_STATUS_ASSIGN_CHANGES. */
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) {
        s_port_reported[i] = s_host_state[i].connected || i == 0;
        s_port_changed[i] = 0;
    }

    printf("[CELLPAD-INIT] backend=%s took=%llu ms\n",
           PAD_BACKEND_XINPUT ? "xinput" : "sdl2",
           pad_now_ms() - _t0);
    return CELL_OK;
}

s32 cellPadEnd(void)
{
    printf("[cellPad] End()\n");

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    pad_lock();
    ps3_sdl_lock();
    pad_shutdown_backend();
    ps3_sdl_unlock();
    pad_unlock();

    s_pad_initialized = 0;
    s_max_connect = 0;
    return CELL_OK;
}

void cellPad_poll(void)
{
    if (s_pad_initialized) {
        pad_poll_backend();
    }
}

/* HLE args are GUEST effective addresses; guest structs are BIG-ENDIAN. The
 * vm_write helpers from ppu_memory.h translate + byte-swap. (cellPad was
 * written for host pointers and was never actually invoked until its NIDs
 * were fixed.) These used to be redeclared here with a 64-bit address
 * parameter, which conflicts with the header now that it is included. */

/* ---------------------------------------------------------------------------
 * Mod menu input (Demon's Souls, project/ds_modmenu.cpp; opt-in with DES_MODMENU=1)
 *
 * g_ps3_modmenu_allow is set by the port when the menu is on (it stays 0 otherwise: then this is one load and a
 * not-taken branch per poll, nothing else changes). The chord and the stale / edge logic are modmenu_input.h's.
 * UWP is controller-only: the chord is SELECT + L3 on the packet itself, so no keyboard or desktop key-state API is
 * read there (F10 is a desktop-only convenience; it is compiled out of PS3RECOMP_UWP builds).
 * ------------------------------------------------------------------------- */
volatile int      g_ps3_modmenu_allow;
volatile int      g_ps3_modmenu_open;
volatile int      g_ps3_modmenu_circle_back;   /* set by the menu while a sub-page is open: Circle then goes back instead of closing */
volatile unsigned g_ps3_modmenu_ev[MM_EV_COUNT];   /* one counter per menu edge bit (MM_EV_*) */
volatile unsigned g_ps3_modmenu_raw;     /* the last packet's buttons before the menu masked them (for tests / logs) */
volatile unsigned g_ps3_modmenu_seen;    /* the buttons the game was handed after the menu's mask */
static modmenu_in s_mm;
#if defined(_WIN32)
static volatile char s_mm_lock;
#define MM_LOCK()   while (__atomic_test_and_set(&s_mm_lock, __ATOMIC_ACQUIRE)) { }
#define MM_UNLOCK() __atomic_clear(&s_mm_lock, __ATOMIC_RELEASE)
#else
static atomic_flag s_mm_lock = ATOMIC_FLAG_INIT;
#define MM_LOCK()   while (atomic_flag_test_and_set_explicit(&s_mm_lock, memory_order_acquire)) { }
#define MM_UNLOCK() atomic_flag_clear_explicit(&s_mm_lock, memory_order_release)
#endif
/* digital bit -> pressure word, for the buttons the menu hides when PRESS_ON is set */
static const struct { unsigned bit; u8 off; } s_mm_press[] = {
    { 0x0020, CELL_PAD_BTN_OFFSET_PRESS_RIGHT }, { 0x0080, CELL_PAD_BTN_OFFSET_PRESS_LEFT },
    { 0x0010, CELL_PAD_BTN_OFFSET_PRESS_UP },    { 0x0040, CELL_PAD_BTN_OFFSET_PRESS_DOWN },
    { 0x1000, CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE }, { 0x2000, CELL_PAD_BTN_OFFSET_PRESS_CIRCLE },
    { 0x4000, CELL_PAD_BTN_OFFSET_PRESS_CROSS }, { 0x8000, CELL_PAD_BTN_OFFSET_PRESS_SQUARE },
    { 0x0400, CELL_PAD_BTN_OFFSET_PRESS_L1 },    { 0x0800, CELL_PAD_BTN_OFFSET_PRESS_R1 },
    { 0x0100, CELL_PAD_BTN_OFFSET_PRESS_L2 },    { 0x0200, CELL_PAD_BTN_OFFSET_PRESS_R2 } };
static void pad_modmenu_apply(CellPadData* data, u32 setting)
{
    static int log = -1;
    if (log < 0) { const char* e = getenv("DES_MODMENU_LOG"); log = (e && *e == '1') ? 1 : 0; }
    const unsigned raw = (unsigned)data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |
                         ((unsigned)data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] << 8);
#if defined(PS3RECOMP_UWP)
    const int key = 0;   /* controller-only on Xbox: no keyboard state is read */
#elif defined(_WIN32)
    const int key = ((pad_key_script_active() || pad_host_window_focused()) && pad_key_down(VK_F10)) ? 1 : 0;   /* F10 */
#else
    const ps3_host_input* in = ps3_pad_host_input();
    const int key = in ? (int)((atomic_load(&in->keys[3]) >> (0x6D & 31)) & 1u) : 0;   /* F10 */
#endif
    unsigned ev = 0, out;
    int open, was_open;
    MM_LOCK()
    was_open = s_mm.open;
    s_mm.circle_closes = !g_ps3_modmenu_circle_back;
    out = modmenu_in_step(&s_mm, raw, key, (uint32_t)pad_now_ms(), &ev);
    open = s_mm.open;
    MM_UNLOCK();
    if (ev) for (int b = 0; b < MM_EV_COUNT; b++)
        if (ev & (1u << b)) __atomic_fetch_add(&g_ps3_modmenu_ev[b], 1u, __ATOMIC_RELAXED);
    g_ps3_modmenu_open = open;
    g_ps3_modmenu_raw = raw;
    if (log && (open != was_open || ev))
        fprintf(stderr, "[modmenu] pad: %s raw=0x%04X key=%d events=0x%X\n", open ? "OPEN" : "closed", raw, key, ev);
    if (out != raw) {   /* the menu hides some or all of it */
        data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = (u16)(out & 0xFF);
        data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = (u16)((out >> 8) & 0xFF);
        if (setting & CELL_PAD_SETTING_PRESS_ON)
            for (unsigned k = 0; k < sizeof s_mm_press / sizeof s_mm_press[0]; k++)
                if ((raw & ~out) & s_mm_press[k].bit) data->button[s_mm_press[k].off] = 0;
    }
    if (open) {         /* the game sees a pad at rest */
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = 128; data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = 128;
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = 128; data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = 128;
        if (setting & CELL_PAD_SETTING_PRESS_ON)
            for (int o = CELL_PAD_BTN_OFFSET_PRESS_RIGHT; o <= CELL_PAD_BTN_OFFSET_PRESS_R2; o++) data->button[o] = 0;
    }
    g_ps3_modmenu_seen = (unsigned)data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |
                         ((unsigned)data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] << 8);
}

s32 cellPadGetData(u32 port_no, CellPadData* data_guest)
{
    { static int _once = 0;
      if (!_once++) printf("[cellPad] GetData polling begins (port %u)\n", port_no); }
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= s_max_connect || !data_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadData _d; CellPadData* data = &_d;
    memset(data, 0, sizeof(CellPadData));

    /* Poll fresh state */
    pad_poll_backend();

    /* YDKJ_INJECT_PAD: the game's wait loop polls the pad (cellPadSetActDirect /
     * GetData) -- if it's parked on a "press button" prompt after loading, no
     * host input means it waits forever. Inject a real button PULSE (CROSS+START+
     * CIRCLE) so it advances. Legit input simulation, not forged pixels. */
    /* NOTE: cache getenv() -- this runs on every poll from multiple threads, and the
     * uncached version crashed deterministically (varying fault address = race). Every
     * other probe in this tree uses the cached `static int x=-1` pattern; match it. */
    static int  s_inj   = -1;
    static u16  s_btn   = 0x0008u;   /* default START */
    static long s_delay = 3000;
    if (s_inj < 0) {
        s_inj = getenv("YDKJ_INJECT_PAD") ? 1 : 0;
        const char* be = getenv("YDKJ_PAD_BTN");   if (be) s_btn   = (u16)strtoul(be,0,0);
        const char* de = getenv("YDKJ_PAD_DELAY"); if (de) s_delay = strtol(de,0,0);
    }
    /* Gate on WALL-CLOCK, not poll count: the game polls the pad hundreds of thousands
     * of times inside an early wait loop, so any count-based delay fires during init
     * (crash: guest ctr=0x0005F8A0 r3=0 -- button handler on an unconstructed object).
     * YDKJ_PAD_DELAY is now SECONDS to wait before the first injected press. */
    if (s_inj && port_no < PAD_MAX_HOST_PORTS) {
        static long _pc = 0; _pc++;
        /* Cheap counter gate FIRST: clock() is a slow call and this poll loop is hammered
         * by the guest from multiple threads; sampling it every poll perturbs timing. Only
         * consult the clock once every 256 polls, and never after arming. */
        static int     s_armed = 0;
        static clock_t s_t0    = 0;
        if (!s_armed) {
            if ((_pc & 0xFF) == 0) {
                if (!s_t0) s_t0 = clock();
                else if ((double)(clock() - s_t0) / (double)CLOCKS_PER_SEC >= (double)s_delay) s_armed = 1;
            }
            goto skip_inject;
        }
        u16 btn = s_btn; long delay = 0;
        /* Delay past init, then a single clean pulse every ~180 calls (press 15, release 165). */
        if (_pc > delay) {
            long ph = (_pc - delay) % 180;
            if (ph < 15) s_host_state[port_no].buttons |= btn;
            else         s_host_state[port_no].buttons &= ~btn;
            s_host_state[port_no].connected = 1;
        }
    }
skip_inject: ;

    if (port_no >= PAD_MAX_HOST_PORTS || (!s_host_state[port_no].connected && port_no != 0)) {
        goto emit;   /* data stays zeroed -> len=0 */
    }
    /* port 0 is always a valid (virtual) pad; s_host_state[0] is neutral if no
     * physical device, which yields no-buttons-pressed data below. */

    {
    PadHostState* hs = &s_host_state[port_no];
    u32 setting = s_port_setting[port_no];

    /* Determine data length based on port settings */
    s32 len = CELL_PAD_LEN_CHANGE_DEFAULT;
    if (setting & CELL_PAD_SETTING_SENSOR_ON)
        len = CELL_PAD_LEN_CHANGE_SENSOR_ON;
    else if (setting & CELL_PAD_SETTING_PRESS_ON)
        len = CELL_PAD_LEN_CHANGE_PRESS_ON;

    data->len = len;
    int mouse_rx = 0, mouse_ry = 0;   /* fix 78: the mouse's right-stick share of this packet */
    /* Finalize this call's packet freshness before any injected hold budget
     * advances. len=0 drain reads still build the ordinary payload, but do
     * not consume a PAD_FILE report. See the emission contract below. */
    {
        static int always = -1;
        if (always < 0) always = getenv("PAD_ALWAYS_CHANGE") ? 1 : 0;
        if (!always && port_no < PAD_MAX_HOST_PORTS && data->len) {
            if (!s_data_fresh[port_no]) data->len = 0;   /* nothing new: end the drain */
            else                        s_data_fresh[port_no] = 0;
        }
#if !defined(_WIN32) || defined(PS3RECOMP_UWP)
        if (data->len && port_no == 0) atomic_fetch_add(&s_pad_reports, 1u);   /* the menu mouse's timing */
#endif
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
        if (data->len && port_no == 0) InterlockedIncrement(&s_pad_reports);   /* fix 89: wheel pulse timing */
        if (data->len && port_no == 0 && s_mouse_cap) {   /* fix 78: the mouse since the last report */
            const int owned = pad_mouse_look_owns();
            InterlockedIncrement(&s_mlook_reports);
            if (!owned) {
                pad_mouse_take(&mouse_rx, &mouse_ry);
                s_dbg_mdx += mouse_rx; s_dbg_mdy += mouse_ry;
            }
        }
#endif
    }
    /* button[0] is reserved and 0 on hardware; button[1] carries the pad mode
     * in its high nibble (0x7) and len/2 in its low one. GH3 drops any packet
     * whose button[0] is non-zero -- with len (8) there, every press was
     * received and thrown away, and "Press any button" never advanced. */
    data->button[0] = 0;
    data->button[1] = (u16)(0x70 | ((len / 2) & 0xF));

    /* Digital buttons. hs->buttons packs both halves into one 16-bit mask
     * (SELECT=bit0..LEFT=bit7 = DIGITAL1; L2=bit8..SQUARE=bit15 = DIGITAL2).
     * Split correctly — writing the whole value into DIGITAL1 with DIGITAL2=0
     * left every face button (cross/circle/triangle/square, L1/L2/R1/R2) dead.
     * (via sagemono, PR #42) */
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] = (u16)(hs->buttons & 0xFF);
    data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] = (u16)((hs->buttons >> 8) & 0xFF);

    /* PAD_AUTOPRESS: headless bring-up input -- pulse CROSS then START every few
     * seconds of polling so boot screens that wait for input advance without a
     * human at the pad. Env-gated test scaffolding, off by default. */
    { static int s_ap = -1; static unsigned s_apn = 0;
      if (s_ap < 0) s_ap = getenv("PAD_AUTOPRESS") ? 1 : 0;
      if (s_ap && port_no == 0) {
          unsigned ph = s_apn++ % 240;
          if (ph < 12)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= 0x40;   /* CROSS */
          else if (ph >= 120 && ph < 132)
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= 0x08;   /* START */
      } }

    /* PAD_SCRIPT="<sec>:<mask>,<sec>:<mask>,..." -- press a NAMED button at a
     * given wall-clock second (or flip, under PAD_CLOCK=flips), each held ~250 ms. PAD_AUTOPRESS only pulses
     * CROSS and START, which is enough to clear a "press start" screen but not
     * to navigate a menu: You Don't Know Jack needs DOWN to move off its name
     * field before CROSS means anything. Masks are CELL_PAD_CTRL_* packed as
     * (DIGITAL2 << 8) | DIGITAL1: START 0x0008, UP 0x0010, DOWN 0x0040,
     * LEFT 0x0080, RIGHT 0x0020, CROSS 0x4000, CIRCLE 0x2000, TRIANGLE 0x1000.
     * Legit input simulation on the same footing as PAD_AUTOPRESS/PAD_STICK. */
    { static int s_sc = -1;
      static struct { double t; unsigned mask; } ev[256]; static int n_ev = 0;
      static unsigned long long t0 = 0;   /* not ULONGLONG: this builds on POSIX too */
      if (s_sc < 0) {
          s_sc = 0;
          const char* e = getenv("PAD_SCRIPT");
          if (e && *e) {
              s_sc = 1; t0 = GetTickCount64();
              const char* p = e;
              while (*p && n_ev < 256) {
                  double t = strtod(p, (char**)&p);
                  if (*p == ':') p++;
                  unsigned m = (unsigned)strtoul(p, (char**)&p, 0);
                  ev[n_ev].t = t; ev[n_ev].mask = m; n_ev++;
                  while (*p == ',' || *p == ' ') p++;
              }
              printf("[cellPad] PAD_SCRIPT: %d event(s)%s\n", n_ev,
                     *p ? " -- TRUNCATED at 256, the rest are ignored" : "");
          }
      }
      if (s_sc && port_no == 0) {
          double now = pad_clock(t0);
          /* Latch, do not window. A fixed time window is missed whenever the
           * title stops polling the pad for longer than the window (it does
           * exactly that on a loading screen), so the press silently never
           * happens. Fire on the first poll at or after the event time and
           * hold it for a fixed number of polls, which is what a real press
           * looks like regardless of poll rate. */
          static int fired[256], held[256];
          for (int i = 0; i < n_ev; i++) {
              if (!fired[i] && now >= ev[i].t) { fired[i] = 1; held[i] = 40; }
              if (held[i] > 0) {
                  held[i]--;
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(ev[i].mask & 0xFF);
                  data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((ev[i].mask >> 8) & 0xFF);
                  static int said[256], mid_said[256];
                  if (!said[i]) { said[i] = 1;
                      /* + the press on the QPC microsecond clock LD_VIDEO / AUDIO_WAV log (press-to-sound timing) */
                      unsigned long long q = 0;
#ifdef _WIN32
                      { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
                        q = (unsigned long long)((double)c.QuadPart * 1e6 / (double)f.QuadPart); }
                      printf("[cellPad] PAD_SCRIPT t=%.1fs press 0x%04X qpc_us=%llu\n", ev[i].t, ev[i].mask, q);
#else   /* the monotonic clock cellAudio's AUDIO_WAV logs */
                      { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
                        q = (unsigned long long)ts.tv_sec * 1000000ull + (unsigned long long)ts.tv_nsec / 1000u; }
                      fprintf(stderr, "[cellPad] PAD_SCRIPT t=%.1fs press 0x%04X mono_us=%llu\n", ev[i].t, ev[i].mask, q);
#endif
                  }
              }
          }
      } }

    /* g_ps3_pad_inject: buttons the title's own port code holds down right now (PAD_SCRIPT encoding,
     * (DIGITAL2 << 8) | DIGITAL1), e.g. Demon's Souls' DES_SKIP_INTRO confirming the boot notices and skipping
     * the opening movie (NOTES fix 96). 0 = nothing. */
    { const unsigned m = g_ps3_pad_inject;
      if (m && port_no == 0) {
          data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(m & 0xFF);
          data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((m >> 8) & 0xFF);
      } }

    /* PAD_FILE=<path> -- closed-loop input. Each poll, if the file holds a
     * button mask (same encoding as PAD_SCRIPT), press it for a fixed number
     * of positive guest reports and empty the file on admission. A driver
     * outside the process can look at the log or a frame dump, decide which
     * screen the title is on, and
     * write the next button -- which a fixed time schedule cannot do, because
     * a menu system with several screens wanders when driven blind.
     *
     *   echo 0x0008 > pad.txt    # START
     *   echo 0x4000 > pad.txt    # CROSS
     *   echo 0x0040 4 > pad.txt  # DOWN for 4 reports (menus auto-repeat a
     *                            # long hold; the default is 40)
     */
    static u8 s_pf_stick[4]; static int s_pf_stick_n = 0;   /* PAD_FILE "S ..." */
    { static int s_pf = -1; static char pf_path[512];
      static unsigned held_mask = 0; static int held_n = 0;
      if (s_pf < 0) { const char* e = getenv("PAD_FILE");
                      s_pf = (e && *e) ? 1 : 0;
                      if (s_pf) { strncpy(pf_path, e, sizeof pf_path - 1); pf_path[sizeof pf_path - 1] = 0; } }
      if (s_pf && port_no == 0) {
          if (held_n <= 0) {
              FILE* f = fopen(pf_path, "rb");
              if (f) {
                  char buf[64]; buf[0] = 0;
                  if (fgets(buf, sizeof buf, f)) {
                      int lx, ly, rx, ry, sn;
                      if (buf[0] == 'S' &&
                          sscanf(buf + 1, "%d %d %d %d %d", &lx, &ly, &rx, &ry, &sn) == 5) {
                          /* "S lx ly rx ry polls": hold the sticks (0-255, 128 =
                           * centre) for that many polls -- turn the camera or walk
                           * from a driver script, as a mask does for buttons. */
                          s_pf_stick[0] = (u8)lx; s_pf_stick[1] = (u8)ly;
                          s_pf_stick[2] = (u8)rx; s_pf_stick[3] = (u8)ry;
                          s_pf_stick_n = sn > 0 ? sn : 40;
                          held_mask = 0; held_n = 1;   /* consume the file below */
                          printf("[cellPad] PAD_FILE sticks %d,%d,%d,%d for %d polls\n",
                                 lx, ly, rx, ry, s_pf_stick_n); fflush(stdout);
                      } else {
                          char* rest;
                          unsigned m = (unsigned)strtoul(buf, &rest, 0);
                          int n = (int)strtol(rest, 0, 0);
                          if (m) { held_mask = m; held_n = n > 0 ? n : 40;
                                   printf("[cellPad] PAD_FILE press 0x%04X\n", m); fflush(stdout); }
                      }
                  }
                  fclose(f);
                  if (held_n > 0) { FILE* w = fopen(pf_path, "wb"); if (w) fclose(w); }
              }
          }
          if (held_n > 0) {
              if (data->len > 0) held_n--;
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |= (u16)(held_mask & 0xFF);
              data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] |= (u16)((held_mask >> 8) & 0xFF); }
      } }

    /* Analog sticks */
    /* PAD_STICK="lx,ly,rx,ry" (0-255, 128 = centred): hold the analog sticks at
     * fixed positions. Rubber Ducky drives its camera from the sticks and never
     * moves on its own, so with no host pad the view is frozen wherever it
     * started -- which can leave the subject of the demo off-screen or too far
     * away to make out. Legit input simulation, same footing as YDKJ_INJECT_PAD. */
    { static int s_st = -1;
      static unsigned char s_v[4] = {128,128,128,128};
      /* Optional 5th/6th fields: the seconds the hold starts and ends, so the menus
       * before gameplay are not driven by it (PAD_STICK="128,0,128,128,300,320"). */
      static double s_from = 0, s_until = 1e30; static unsigned long long s_t0 = 0;
      if (!s_t0) s_t0 = GetTickCount64();
      if (s_st < 0) { const char* e = getenv("PAD_STICK");
        s_st = e ? 1 : 0;
        if (e) { int a=128,b=128,c=128,d=128;
                 sscanf(e, "%d,%d,%d,%d,%lf,%lf", &a,&b,&c,&d,&s_from,&s_until);
                 s_v[0]=(unsigned char)a; s_v[1]=(unsigned char)b;
                 s_v[2]=(unsigned char)c; s_v[3]=(unsigned char)d; } }
      if (s_st && pad_clock(s_t0) >= s_from && pad_clock(s_t0) < s_until) { hs->analog_lx = s_v[0]; hs->analog_ly = s_v[1];
                  hs->analog_rx = s_v[2]; hs->analog_ry = s_v[3];
                  hs->connected = 1; }
      /* PAD_STICK_SEQ="<from>:<until>:lx,ly,rx,ry;..." (up to 32 holds): PAD_STICK with several timed
       * windows -- scripted camera pans at chosen deflections for a showcase capture (Demon's Souls
       * NOTES fix 51), where one hold cannot cover several areas. Same clock as PAD_STICK. */
      { static int sq_n = -1; static double sq_a[32], sq_b[32]; static unsigned char sq_v[32][4];
        if (sq_n < 0) { const char* e = getenv("PAD_STICK_SEQ"); sq_n = 0;
          while (e && *e && sq_n < 32) { double a, b; int v0, v1, v2, v3;
            if (sscanf(e, "%lf:%lf:%d,%d,%d,%d", &a, &b, &v0, &v1, &v2, &v3) != 6) break;
            sq_a[sq_n] = a; sq_b[sq_n] = b; sq_v[sq_n][0] = (unsigned char)v0; sq_v[sq_n][1] = (unsigned char)v1;
            sq_v[sq_n][2] = (unsigned char)v2; sq_v[sq_n][3] = (unsigned char)v3; sq_n++;
            e = strchr(e, ';'); if (e) e++; } }
        static int sq_in;            /* the stick values stick: centre them when a hold ends */
        int in = 0;
        for (int i = 0; i < sq_n; i++)
          if (pad_clock(s_t0) >= sq_a[i] && pad_clock(s_t0) < sq_b[i]) {
              hs->analog_lx = sq_v[i][0]; hs->analog_ly = sq_v[i][1];
              hs->analog_rx = sq_v[i][2]; hs->analog_ry = sq_v[i][3]; hs->connected = 1; in = 1; break; }
        if (!in && sq_in) { hs->analog_lx = hs->analog_ly = hs->analog_rx = hs->analog_ry = 128; }
        sq_in = in; }
      if (s_pf_stick_n > 0 && port_no == 0) {     /* PAD_FILE "S ..." */
          s_pf_stick_n--;
          hs->analog_lx = s_pf_stick[0]; hs->analog_ly = s_pf_stick[1];
          hs->analog_rx = s_pf_stick[2]; hs->analog_ry = s_pf_stick[3];
          hs->connected = 1;
      }
      /* PAD_SWEEP=<seconds per step>: walk the sticks through a fixed set of
       * deflections instead of holding one. Guessing a single stick position and
       * re-running costs ~5 minutes a try; a sweep answers "can input move the
       * camera anywhere useful" in one run, and the frame dumps say which step
       * paid off. Steps: centre, each left-stick direction, then each right. */
      { static int sw = -1; static clock_t t0 = 0;
        if (sw < 0) { const char* e = getenv("PAD_SWEEP");
                      sw = e ? atoi(e) : 0; if (sw < 0) sw = 0; }
        if (sw) {
            static const unsigned char steps[9][4] = {
                {128,128,128,128},
                {128,  0,128,128}, {128,255,128,128},
                {  0,128,128,128}, {255,128,128,128},
                {128,128,128,  0}, {128,128,128,255},
                {128,128,  0,128}, {128,128,255,128},
            };
            if (!t0) t0 = clock();
            long el = (long)((double)(clock() - t0) / (double)CLOCKS_PER_SEC);
            int k = (int)((el / (sw > 0 ? sw : 1)) % 9);
            hs->analog_lx = steps[k][0]; hs->analog_ly = steps[k][1];
            hs->analog_rx = steps[k][2]; hs->analog_ry = steps[k][3];
            hs->connected = 1;
            { static int lastk = -1;
              if (k != lastk) { lastk = k;
                fprintf(stderr, "[PADSWEEP] step %d: l=(%u,%u) r=(%u,%u)%c", k,
                        steps[k][0], steps[k][1], steps[k][2], steps[k][3], 10); } }
        } } }
    if (mouse_rx || mouse_ry) {
        int x = (int)hs->analog_rx - 128 + mouse_rx, y = (int)hs->analog_ry - 128 + mouse_ry;
        x = x < -127 ? -127 : x > 127 ? 127 : x;
        y = y < -127 ? -127 : y > 127 ? 127 : y;
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = (u16)(128 + x);
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = (u16)(128 + y);
    } else {
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = hs->analog_rx;
        data->button[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = hs->analog_ry;
    }
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X]  = hs->analog_lx;
    data->button[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y]  = hs->analog_ly;

    /* Pressure-sensitive buttons (only meaningful if PRESS_ON) */
    if (setting & CELL_PAD_SETTING_PRESS_ON) {
        data->button[CELL_PAD_BTN_OFFSET_PRESS_RIGHT]    = hs->press_right;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_LEFT]     = hs->press_left;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_UP]       = hs->press_up;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_DOWN]     = hs->press_down;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE] = hs->press_triangle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CIRCLE]   = hs->press_circle;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_CROSS]    = hs->press_cross;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_SQUARE]   = hs->press_square;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L1]       = hs->press_l1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R1]       = hs->press_r1;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_L2]       = hs->trigger_l2;
        data->button[CELL_PAD_BTN_OFFSET_PRESS_R2]       = hs->trigger_r2;
        /* A button whose digital bit is set reads full pressure. Injected
         * input (PAD_FILE/PAD_SCRIPT/PAD_AUTOPRESS, keyboard) only sets the
         * digital bits, and the host values above zeroed any pressure it had
         * written -- so a title keying its menus off the pressure words (GH3,
         * Tornado Outbreak's title screen) never saw the press. */
        static const struct { u8 word; u8 bit; u8 off; } pm[] = {
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x20, CELL_PAD_BTN_OFFSET_PRESS_RIGHT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x80, CELL_PAD_BTN_OFFSET_PRESS_LEFT },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x10, CELL_PAD_BTN_OFFSET_PRESS_UP },
            { CELL_PAD_BTN_OFFSET_DIGITAL1, 0x40, CELL_PAD_BTN_OFFSET_PRESS_DOWN },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x10, CELL_PAD_BTN_OFFSET_PRESS_TRIANGLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x20, CELL_PAD_BTN_OFFSET_PRESS_CIRCLE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x40, CELL_PAD_BTN_OFFSET_PRESS_CROSS },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x80, CELL_PAD_BTN_OFFSET_PRESS_SQUARE },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x04, CELL_PAD_BTN_OFFSET_PRESS_L1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x08, CELL_PAD_BTN_OFFSET_PRESS_R1 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x01, CELL_PAD_BTN_OFFSET_PRESS_L2 },
            { CELL_PAD_BTN_OFFSET_DIGITAL2, 0x02, CELL_PAD_BTN_OFFSET_PRESS_R2 } };
        for (unsigned k = 0; k < sizeof pm / sizeof pm[0]; k++)
            if ((data->button[pm[k].word] & pm[k].bit) && data->button[pm[k].off] < 255)
                data->button[pm[k].off] = 255;
    }

    /* Sensor data (only meaningful if SENSOR_ON) */
    if (setting & CELL_PAD_SETTING_SENSOR_ON) {
        /* Default sensor values: accelerometer at rest (512 = 1g center) */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_X] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Y] = 399; /* gravity */
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_Z] = 512;
        data->button[CELL_PAD_BTN_OFFSET_SENSOR_G] = 512;
    }
    /* the mod menu (DES_MODMENU=1): chord, masking while open; one load when it is off */
    if (port_no == 0 && __builtin_expect(g_ps3_modmenu_allow, 0)) {
        pad_modmenu_apply(data, setting);
        pad_modmenu_tick_once();
    }
    }  /* end connected block */

emit:
    /* A non-zero len means "here is a CHANGE packet" -- the constant is literally
     * named CELL_PAD_LEN_CHANGE_DEFAULT. Hardware reports len = 0 once the port
     * has nothing new, and titles DRAIN on that: The Simpsons Arcade Game's
     * input stage is
     *
     *     while (cellPadGetData(port, &d) == CELL_OK && d.len > 0) { ... }
     *
     * (func_0013CFA8, loop 0x13D648 -> 0x13D040). Reporting a change on every
     * call made that loop infinite: the main thread pegged one core inside
     * libpad and the title never got past its first rendered screen.
     *
     * Freshness was finalized before input injection above. Hand out one
     * packet per host report and report len = 0 for any read
     * after that until the next one arrives (pad_poll_backend sets the flag when
     * it actually re-polls, every PAD_POLL_INTERVAL_MS). That is what the
     * hardware does: a pad streams reports at a fixed rate whether or not
     * anything changed, and libpad buffers them.
     *
     * Reporting only on CHANGE instead is wrong and was tried: a HELD button
     * produces exactly one packet, so a title that reads button[] only when
     * len > 0 sees the press for a single frame and then sees nothing. In this
     * game that came out as jump being the only control that seemed to work and
     * attack firing once.
     *
     * PAD_ALWAYS_CHANGE=1 restores the old always-a-packet behaviour. */
    {
        unsigned int ea = (unsigned int)(uintptr_t)data_guest;
        {
            static int trace = -1;
            static u16 last[PAD_MAX_HOST_PORTS];
            if (trace < 0) {
                const char* e = getenv("PS3_PAD_LOG");
                trace = e && *e && *e != '0';
            }
            u16 buttons = data->button[CELL_PAD_BTN_OFFSET_DIGITAL1] |
                          (data->button[CELL_PAD_BTN_OFFSET_DIGITAL2] << 8);
            if (trace && port_no < PAD_MAX_HOST_PORTS && buttons != last[port_no]) {
                fprintf(stderr, "[cellPad] packet t=%.1f port=%u len=%d buttons=0x%04X r1=%d addr=0x%08X\n",
                        (double)ps3_qpc_us() / 1000.0, port_no, data->len, (unsigned)buttons,
                        !!(buttons & CELL_PAD_CTRL_R1), ea);
                last[port_no] = buttons;
            }
        }
        vm_write32((unsigned long long)ea + 0, (unsigned int)data->len);   /* len (s32) */
        for (int _i = 0; _i < CELL_PAD_MAX_CODES; _i++)                    /* button[] u16 */
            vm_write16((unsigned long long)ea + 4 + (unsigned int)_i * 2, data->button[_i]);
    }
    return CELL_OK;
}

/* cellPadGetInfo (v1 API, NID 0x3AAAD464) — used by PSL1GHT's ioPadGetInfo.
 * Layout (RPCS3 cellPad.h CellPadInfo, all big-endian):
 *   +0x00 u32 max_connect        +0x04 u32 now_connect   +0x08 u32 system_info
 *   +0x0C u16 vendor_id[127]     +0x10A u16 product_id[127] +0x208 u8 status[127]
 *   (CELL_MAX_PADS / PSL1GHT MAX_PADS = 127 -- NOT 7; see below)
 * Leaving this unimplemented let the guest read stack garbage as pad state and
 * run off into the weeds before ever reaching gcm init. */
s32 cellPadGetInfo(CellPadInfo2* info)
{
    uint32_t gaddr = (uint32_t)(uintptr_t)info;
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!gaddr)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    /* Present a virtual pad on port 0 when nothing physical is attached, the
     * same as cellPadGetInfo2 does.
     *
     * The two entry points disagreed: GetInfo2 carried the fallback and GetInfo
     * did not, so which one a title imports decided whether it believed a
     * controller existed. The Orange Box's chooser imports GetInfo (v1) and
     * never GetInfo2, so it saw zero pads, opened "SIXAXIS wireless controller
     * not detected", took the auto-OK, and opened it again -- forever, before
     * it ever finished booting. Both entry points describe the same hardware
     * and have to answer the same way. */
    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++)
        if (s_host_state[i].connected || i == 0) connected++;

    vm_write32(gaddr + 0x00, s_max_connect);
    vm_write32(gaddr + 0x04, connected);
    vm_write32(gaddr + 0x08, 0);                       /* system_info */
    /* CellPadInfo (v1) sizes its arrays by CELL_MAX_PADS = 127, not by the 7
     * ports: vendor_id[127] @0x0C, product_id[127] @0x10A, status[127] @0x208.
     * Packed for 7 ports, status landed at 0x28 and GH3 -- which reads
     * info+0x208+port -- saw port 0 disconnected and never polled the pad. */
    for (u32 i = 0; i < CELL_PAD_MAX_PORT_NUM; i++) {
        int on = (i < s_max_connect && i < PAD_MAX_HOST_PORTS &&
                  (s_host_state[i].connected || i == 0));
        vm_write16(gaddr + 0x00C + i * 2, on ? 0x054C : 0);   /* vendor: Sony  */
        vm_write16(gaddr + 0x10A + i * 2, on ? 0x0268 : 0);   /* product: DS3  */
        vm_write8(gaddr + 0x208 + i, (u8)((on ? CELL_PAD_STATUS_CONNECTED : 0) | pad_status_take(i)));
    }
    return CELL_OK;
}

s32 cellPadGetInfo2(CellPadInfo2* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Poll to get latest connection state */
    pad_poll_backend();

    /* Build in a local host struct, then copy to guest memory big-endian. */
    CellPadInfo2 _in; CellPadInfo2* info = &_in;
    memset(info, 0, sizeof(CellPadInfo2));
    info->max_connect = s_max_connect;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < PAD_MAX_HOST_PORTS; i++) {
        /* Always present a virtual pad on port 0 (standard emulator behavior) so
         * boot flows that block until a controller is connected can proceed even
         * with no physical device attached. */
        if (s_host_state[i].connected || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    /* copy to guest big-endian (CellPadInfo2 is all u32 fields) */
    {
        unsigned int ea = (unsigned int)(uintptr_t)info_guest;
        for (unsigned int _o = 0; _o < sizeof(CellPadInfo2); _o += 4)
            vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o));
    }
    return CELL_OK;
}

/* cellPadPeriphGetInfo -- the peripheral-class view of the pad ports (NID
 * 0x4CC9B68D). LBP polls this during boot; leaving it unresolved returned
 * CELL_OK with the caller's CellPadPeriphInfo left as uninitialised stack
 * garbage, so the game read junk port_status/pclass_type for all 7 ports.
 *
 * Layout (SDK cell/pad/pad_codes.h) -- all u32, so the whole struct marshals
 * big-endian in one sweep like cellPadGetInfo2:
 *   max_connect, now_connect, system_info,
 *   port_status[7], port_setting[7], device_capability[7],
 *   device_type[7], pclass_type[7], pclass_profile[7]
 * We report a standard DUALSHOCK-class pad (pclass_type STANDARD = 0, no
 * profile bits) mirroring the ports cellPadGetInfo2 already reports. */
s32 cellPadPeriphGetInfo(CellPadPeriphInfo* info_guest)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (!info_guest)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    pad_poll_backend();

    CellPadPeriphInfo _in; CellPadPeriphInfo* info = &_in;
    memset(info, 0, sizeof(CellPadPeriphInfo));
    info->max_connect = s_max_connect;
    info->system_info = 0;

    u32 connected = 0;
    for (u32 i = 0; i < s_max_connect && i < CELL_PAD_MAX_PORT_NUM; i++) {
        /* Same virtual-pad-on-port-0 rule as cellPadGetInfo2, so both views of
         * the ports agree (a game that cross-checks them must see one truth). */
        if ((i < PAD_MAX_HOST_PORTS && s_host_state[i].connected) || i == 0) {
            info->port_status[i]       = CELL_PAD_STATUS_CONNECTED | pad_status_take(i);
            info->port_setting[i]      = s_port_setting[i];
            info->device_capability[i] = CELL_PAD_CAPABILITY_PS3_CONFORMITY
                                       | CELL_PAD_CAPABILITY_PRESS_MODE
                                       | CELL_PAD_CAPABILITY_SENSOR_MODE
                                       | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                                       | CELL_PAD_CAPABILITY_ACTUATOR;
            info->device_type[i]       = CELL_PAD_DEV_TYPE_STANDARD;
            info->pclass_type[i]       = CELL_PAD_PCLASS_TYPE_STANDARD;
            info->pclass_profile[i]    = 0;
            connected++;
        } else {
            info->port_status[i] = CELL_PAD_STATUS_DISCONNECTED | pad_status_take(i);
        }
    }
    info->now_connect = connected;

    { unsigned int ea = (unsigned int)(uintptr_t)info_guest;
      for (unsigned int _o = 0; _o < sizeof(CellPadPeriphInfo); _o += 4)
          vm_write32((unsigned long long)ea + _o, *(u32*)((char*)info + _o)); }

    { static int _n = 0;
      if (PS3_LOG_FIRST(_n, 2))
          printf("[cellPad] PeriphGetInfo(max=%u now=%u) -> STANDARD class\n",
                 info->max_connect, connected); }
    return CELL_OK;
}

s32 cellPadSetPortSetting(u32 port_no, u32 port_setting)
{
    printf("[cellPad] SetPortSetting(port=%u, setting=0x%X)\n",
           port_no, port_setting);

    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    s_port_setting[port_no] = port_setting;
    return CELL_OK;
}

/* cellPadInfoPressMode (NID 0x0E2DFAAD) / cellPadSetPressMode (NID 0xF83F8182)
 *
 * Press mode makes the digital buttons report an analog 0..255 pressure in the
 * extended part of CellPadData. A DS3 supports it, and the virtual pad reported
 * by cellPadGetInfo/GetInfo2 already advertises CELL_PAD_CAPABILITY_PRESS_MODE,
 * so these have to agree with that claim rather than fall through to the
 * unresolved-NID path.
 *
 * Info returns 1 when the port supports press mode; Set toggles it, recorded in
 * the same s_port_setting word cellPadSetPortSetting uses so a title that reads
 * the setting back sees what it asked for. */
s32 cellPadInfoPressMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetPressMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_PRESS_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_PRESS_ON;
    return CELL_OK;
}

/* cellPadInfoSensorMode (NID 0x78200559) / cellPadSetSensorMode (NID 0xBE5BE3BA)
 *
 * The same pair for the SIXAXIS sensors, which the virtual pad also advertises
 * (CELL_PAD_CAPABILITY_SENSOR_MODE). Unresolved, Info answered 0 -- "no
 * sensors" from a pad whose capability word says otherwise -- and Set never
 * turned the sensor block of CellPadData on. With SENSOR_ON the packet grows to
 * CELL_PAD_LEN_CHANGE_SENSOR_ON and carries the at-rest readings (see
 * cellPadGetData), which is what a DS3 lying still reports. */
s32 cellPadInfoSensorMode(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    return 1;                                  /* supported */
}

s32 cellPadSetSensorMode(u32 port_no, u32 mode)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;
    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;
    const u32 was = s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON;
    if (mode)
        s_port_setting[port_no] |= CELL_PAD_SETTING_SENSOR_ON;
    else
        s_port_setting[port_no] &= ~(u32)CELL_PAD_SETTING_SENSOR_ON;
    if (was != (s_port_setting[port_no] & CELL_PAD_SETTING_SENSOR_ON))
        printf("[cellPad] SetSensorMode(port %u) -> %s\n", port_no, mode ? "on" : "off");
    return CELL_OK;
}

s32 cellPadGetCapabilityInfo(u32 port_no, CellPadCapabilityInfo* info)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !info)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    u32 info_ea = (u32)(uintptr_t)info;
    for (u32 i = 0; i < CELL_PAD_MAX_CODES; i++)
        vm_write32(info_ea + i * 4, 0);

    /* Report standard DualShock 3 capabilities */
    vm_write32(info_ea, CELL_PAD_CAPABILITY_PS3_CONFORMITY
                        | CELL_PAD_CAPABILITY_PRESS_MODE
                        | CELL_PAD_CAPABILITY_SENSOR_MODE
                        | CELL_PAD_CAPABILITY_HP_ANALOG_STICK
                        | CELL_PAD_CAPABILITY_ACTUATOR);

    return CELL_OK;
}

s32 cellPadSetActDirect(u32 port_no, CellPadActParam* param)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM || !param)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    param = GUEST_PTR(param, CellPadActParam*);

    const u8 small_on = param->motor[CELL_PAD_ACTUATOR_PARAM_SMALL];
    const u8 large    = param->motor[CELL_PAD_ACTUATOR_PARAM_LARGE];
    { static int log = -1; if (log < 0) log = getenv("PS3_RUMBLE_LOG") ? 1 : 0;
      if (log) fprintf(stderr, "[cellPad] SetActDirect port %u: small %u, large %u\n",
                       port_no, small_on, large); }
    if (port_no >= PAD_MAX_HOST_PORTS)
        return CELL_OK;

    /* A title may call this every frame with the same values: only a change
     * goes out, the poll renews what is already running. */
    u16 lo, hi;
    pad_rumble_levels(small_on, large, pad_rumble_strength(), &lo, &hi);
    PadRumble* r = &s_rumble[port_no];
    const int changed = r->lo != lo || r->hi != hi;
    r->lo = lo;
    r->hi = hi;

#if PAD_BACKEND_XINPUT
    /* XInput keeps the motors at what they were last set to: no renewal. */
    if (changed && s_host_state[port_no].connected) {
        XINPUT_VIBRATION vib;
        vib.wLeftMotorSpeed  = (WORD)lo;
        vib.wRightMotorSpeed = (WORD)hi;
        const int slot = port_no < PAD_MAX_HOST_PORTS ? s_xi_slot_of_port[port_no] : (int)port_no;
        if (p_xi_set_state) p_xi_set_state((DWORD)slot, &vib);
    }
#endif

#if PAD_BACKEND_SDL2
    pad_lock();
    ps3_sdl_lock();
    pad_sdl_rumble_send((int)port_no);
    ps3_sdl_unlock();
    pad_unlock();
#endif
    (void)changed;
    return CELL_OK;
}

s32 cellPadClearBuf(u32 port_no)
{
    if (!s_pad_initialized)
        return CELL_PAD_ERROR_NOT_OPENED;

    if (port_no >= CELL_PAD_MAX_PORT_NUM)
        return CELL_PAD_ERROR_INVALID_PARAMETER;

    /* Nothing to clear in our implementation -- state is polled fresh */
    return CELL_OK;
}
