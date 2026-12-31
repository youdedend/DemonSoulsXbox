/*
 * ps3recomp - SDL window events -> the keyboard/mouse pad's ps3_host_input block
 *
 * The Vulkan backend's own window (rsx_vulkan_backend.c, Linux) turns its key
 * and mouse events into the block cellPad.c reads (ps3emu/host_input.h), as
 * host_input_cocoa.h does for the Mac windows. The block speaks macOS virtual
 * key codes (pad_input_map.h names them), so SDL scancodes are mapped to
 * those by physical position (US layout): the same keys as on the Mac.
 *
 *   keys            recorded by key code. F11 and Alt+Enter toggle borderless
 *                   full screen and never reach the pad.
 *   mouse camera    when the game asks for it (game_flags): with capture on,
 *                   a left click in the game captures the cursor (relative
 *                   mouse mode; that click presses nothing) and motion,
 *                   buttons and the wheel count only while captured; Esc and
 *                   losing focus release it. Esc still reaches the pad
 *                   (START by default: pause). With capture off, motion counts
 *                   whenever the window has focus.
 *   menus           a menu frees the cursor; its position goes to the pad in
 *                   menu layout units, and a captured mouse is captured again
 *                   when the menu closes.
 *
 * Main thread only (the thread that pumps the window's events): hisdl_event
 * for every event, hisdl_tick once per pump.
 */
#ifndef PS3RECOMP_HOST_INPUT_SDL_H
#define PS3RECOMP_HOST_INPUT_SDL_H

#include <SDL2/SDL.h>
#include <math.h>
#include "../../include/ps3emu/host_input.h"

typedef struct {
    ps3_host_input* in;
    int             captured;
    Uint32          cap_since;   /* motion from before the capture is not the game's */
    int             recapture;   /* a menu freed the cursor: capture it again when it closes */
    int             focused;
} HostInputSdl;

/* SDL scancode -> macOS virtual key code; 0xFF = none. */
static inline unsigned hisdl_vk(SDL_Scancode sc)
{
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        static const unsigned char az[26] = {
            0x00, 0x0B, 0x08, 0x02, 0x0E, 0x03, 0x05, 0x04, 0x22, 0x26, 0x28, 0x25, 0x2E,   /* A-M */
            0x2D, 0x1F, 0x23, 0x0C, 0x0F, 0x01, 0x11, 0x20, 0x09, 0x0D, 0x07, 0x10, 0x06,   /* N-Z */
        };
        return az[sc - SDL_SCANCODE_A];
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        static const unsigned char n[10] = { 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C, 0x19, 0x1D };
        return n[sc - SDL_SCANCODE_1];
    }
    switch (sc) {
    case SDL_SCANCODE_RETURN:       return 0x24;
    case SDL_SCANCODE_ESCAPE:       return 0x35;
    case SDL_SCANCODE_BACKSPACE:    return 0x33;
    case SDL_SCANCODE_TAB:          return 0x30;
    case SDL_SCANCODE_SPACE:        return 0x31;
    case SDL_SCANCODE_MINUS:        return 0x1B;
    case SDL_SCANCODE_EQUALS:       return 0x18;
    case SDL_SCANCODE_LEFTBRACKET:  return 0x21;
    case SDL_SCANCODE_RIGHTBRACKET: return 0x1E;
    case SDL_SCANCODE_BACKSLASH:    return 0x2A;
    case SDL_SCANCODE_NONUSHASH:    return 0x2A;
    case SDL_SCANCODE_SEMICOLON:    return 0x29;
    case SDL_SCANCODE_APOSTROPHE:   return 0x27;
    case SDL_SCANCODE_GRAVE:        return 0x32;
    case SDL_SCANCODE_COMMA:        return 0x2B;
    case SDL_SCANCODE_PERIOD:       return 0x2F;
    case SDL_SCANCODE_SLASH:        return 0x2C;
    case SDL_SCANCODE_NONUSBACKSLASH: return 0x0A;   /* Section: the key left of Z on ISO boards */
    case SDL_SCANCODE_F1:  return 0x7A; case SDL_SCANCODE_F2:  return 0x78;
    case SDL_SCANCODE_F3:  return 0x63; case SDL_SCANCODE_F4:  return 0x76;
    case SDL_SCANCODE_F5:  return 0x60; case SDL_SCANCODE_F6:  return 0x61;
    case SDL_SCANCODE_F7:  return 0x62; case SDL_SCANCODE_F8:  return 0x64;
    case SDL_SCANCODE_F9:  return 0x65; case SDL_SCANCODE_F10: return 0x6D;
    case SDL_SCANCODE_F12: return 0x6F;
    case SDL_SCANCODE_F13: return 0x69; case SDL_SCANCODE_F14: return 0x6B;
    case SDL_SCANCODE_F15: return 0x71; case SDL_SCANCODE_F16: return 0x6A;
    case SDL_SCANCODE_F17: return 0x40; case SDL_SCANCODE_F18: return 0x4F;
    case SDL_SCANCODE_F19: return 0x50; case SDL_SCANCODE_F20: return 0x5A;
    case SDL_SCANCODE_INSERT:   return 0x72;   /* Help sits there on a Mac keyboard */
    case SDL_SCANCODE_HOME:     return 0x73;
    case SDL_SCANCODE_PAGEUP:   return 0x74;
    case SDL_SCANCODE_DELETE:   return 0x75;
    case SDL_SCANCODE_END:      return 0x77;
    case SDL_SCANCODE_PAGEDOWN: return 0x79;
    case SDL_SCANCODE_LEFT:     return 0x7B;
    case SDL_SCANCODE_RIGHT:    return 0x7C;
    case SDL_SCANCODE_DOWN:     return 0x7D;
    case SDL_SCANCODE_UP:       return 0x7E;
    case SDL_SCANCODE_KP_DIVIDE:   return 0x4B;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x43;
    case SDL_SCANCODE_KP_MINUS:    return 0x4E;
    case SDL_SCANCODE_KP_PLUS:     return 0x45;
    case SDL_SCANCODE_KP_ENTER:    return 0x4C;
    case SDL_SCANCODE_KP_PERIOD:   return 0x41;
    case SDL_SCANCODE_KP_EQUALS:   return 0x51;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 0x47;   /* KeypadClear's place */
    case SDL_SCANCODE_KP_0: return 0x52; case SDL_SCANCODE_KP_1: return 0x53;
    case SDL_SCANCODE_KP_2: return 0x54; case SDL_SCANCODE_KP_3: return 0x55;
    case SDL_SCANCODE_KP_4: return 0x56; case SDL_SCANCODE_KP_5: return 0x57;
    case SDL_SCANCODE_KP_6: return 0x58; case SDL_SCANCODE_KP_7: return 0x59;
    case SDL_SCANCODE_KP_8: return 0x5B; case SDL_SCANCODE_KP_9: return 0x5C;
    case SDL_SCANCODE_LSHIFT: return 0x38; case SDL_SCANCODE_RSHIFT: return 0x3C;
    case SDL_SCANCODE_LCTRL:  return 0x3B; case SDL_SCANCODE_RCTRL:  return 0x3E;
    case SDL_SCANCODE_LALT:   return 0x3A; case SDL_SCANCODE_RALT:   return 0x3D;   /* Option */
    default: return 0xFF;
    }
}

/* The cursor in menu layout units: the picture is 16:9, centred in the window. */
static inline void hisdl_pointer(HostInputSdl* s, SDL_Window* w, int x, int y)
{
    ps3_host_input* in = s->in;
    int ww = 0, wh = 0;
    if (w) SDL_GetWindowSize(w, &ww, &wh);
    const double sc = fmin(ww / 1280.0, wh / 720.0);
    if (!w || !(sc > 0.0) || !s->focused) { atomic_store(&in->pointer_valid, 0); return; }
    const double gx = (x - (ww - 1280.0 * sc) * 0.5) / sc;
    const double gy = (y - (wh - 720.0 * sc) * 0.5) / sc;
    const int ok = gx >= 0.0 && gy >= 0.0 && gx < 1280.0 && gy < 720.0;
    if (ok) {
        atomic_store(&in->pointer_x, (int32_t)lround(gx * 10.0));
        atomic_store(&in->pointer_y, (int32_t)lround(gy * 10.0));
    }
    atomic_store(&in->pointer_valid, ok ? 1u : 0u);
}

static inline void hisdl_release(HostInputSdl* s)
{
    if (!s->captured) return;
    s->captured = 0;
    SDL_SetRelativeMouseMode(SDL_FALSE);
    atomic_store(&s->in->mouse_buttons, 0);
    atomic_store(&s->in->captured, 0);
}

static inline void hisdl_capture(HostInputSdl* s, SDL_Window* w)
{
    if (s->captured || !w) return;
    int ww = 0, wh = 0;
    SDL_GetWindowSize(w, &ww, &wh);
    SDL_WarpMouseInWindow(w, ww / 2, wh / 2);   /* the cursor comes back in the middle of the game */
    if (SDL_SetRelativeMouseMode(SDL_TRUE) != 0) return;
    s->captured  = 1;
    s->cap_since = SDL_GetTicks() + 50;
    atomic_store(&s->in->mouse_dx, 0);
    atomic_store(&s->in->mouse_dy, 0);
    atomic_store(&s->in->captured, 1);
}

/* Focus went elsewhere: no key-up or mouse-up will arrive. */
static inline void hisdl_focus_lost(HostInputSdl* s)
{
    ps3_host_input_release_all(s->in);
    atomic_store(&s->in->mouse_buttons, 0);
    atomic_store(&s->in->pointer_valid, 0);
    hisdl_release(s);
}

static inline void hisdl_toggle_fullscreen(SDL_Window* w)
{
    if (!w) return;
    const Uint32 fs = SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN_DESKTOP;
    SDL_SetWindowFullscreen(w, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

static inline void hisdl_tick(HostInputSdl* s, SDL_Window* w)
{
    const uint32_t f = atomic_load(&s->in->game_flags);
    const uint32_t want = PS3_HOST_INPUT_MOUSE_CAMERA | PS3_HOST_INPUT_CAPTURE;
    if (s->captured && (f & want) != want) hisdl_release(s);
    if (f & PS3_HOST_INPUT_MENU) {
        if (s->captured) { hisdl_release(s); s->recapture = 1; }
        int x = 0, y = 0;
        SDL_GetMouseState(&x, &y);   /* a cursor resting in place when the menu opened */
        hisdl_pointer(s, w, x, y);
    } else {
        atomic_store(&s->in->pointer_valid, 0);
        if (s->recapture) {
            s->recapture = 0;
            if ((f & want) == want && s->focused) hisdl_capture(s, w);
        }
    }
}

/* Every event of the window's pump goes through here first. */
static inline void hisdl_event(HostInputSdl* s, const SDL_Event* e, SDL_Window* w)
{
    ps3_host_input* in = s->in;
    const uint32_t f = atomic_load(&in->game_flags);
    const int camera = (f & PS3_HOST_INPUT_MOUSE_CAMERA) != 0;
    const int cap_on = (f & PS3_HOST_INPUT_CAPTURE) != 0;
    const int menu = (f & PS3_HOST_INPUT_MENU) != 0;

    switch (e->type) {
    case SDL_WINDOWEVENT:
        if (e->window.event == SDL_WINDOWEVENT_FOCUS_GAINED) s->focused = 1;
        else if (e->window.event == SDL_WINDOWEVENT_FOCUS_LOST) { s->focused = 0; hisdl_focus_lost(s); }
        else if (e->window.event == SDL_WINDOWEVENT_LEAVE) atomic_store(&in->pointer_valid, 0);
        return;
    case SDL_MOUSEMOTION: {
        if (menu) { hisdl_pointer(s, w, e->motion.x, e->motion.y); return; }
        const int take = camera && (cap_on ? (s->captured && SDL_TICKS_PASSED(e->motion.timestamp, s->cap_since))
                                           : s->focused);
        if (take) {
            atomic_fetch_add(&in->mouse_dx, (int32_t)e->motion.xrel * 16);
            atomic_fetch_add(&in->mouse_dy, (int32_t)e->motion.yrel * 16);
        }
        return;
    }
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
        uint32_t bit;
        switch (e->button.button) {
        case SDL_BUTTON_LEFT:   bit = 1u; break;
        case SDL_BUTTON_RIGHT:  bit = 2u; break;
        case SDL_BUTTON_MIDDLE: bit = 4u; break;
        default: { const int n = e->button.button - 1;   /* X1 = button 4 = 8, X2 = 16, ... */
                   bit = 1u << (n < 3 ? 3 : n > 7 ? 7 : n); }
        }
        if (e->type == SDL_MOUSEBUTTONUP) { atomic_fetch_and(&in->mouse_buttons, ~bit); return; }
        if (!camera || !w) return;
        if (menu) {          /* a click in a menu is the menu's; it never captures */
            hisdl_pointer(s, w, e->button.x, e->button.y);
            atomic_fetch_or(&in->mouse_buttons, bit);
        } else if (!cap_on || s->captured) {
            atomic_fetch_or(&in->mouse_buttons, bit);
        } else if (bit == 1u) {
            hisdl_capture(s, w);
        }
        return;
    }
    case SDL_MOUSEWHEEL:
        if (camera && (cap_on && !menu ? s->captured : s->focused)) {
            int dy = e->wheel.y;
            if (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;
            atomic_fetch_add(&in->wheel, (int32_t)dy * 16);
        }
        return;
    case SDL_KEYDOWN: case SDL_KEYUP: {
        const SDL_Scancode sc = e->key.keysym.scancode;
        const int down = e->type == SDL_KEYDOWN;
        if (sc == SDL_SCANCODE_F11 || (sc == SDL_SCANCODE_RETURN && (e->key.keysym.mod & KMOD_ALT))) {
            if (down && !e->key.repeat) hisdl_toggle_fullscreen(w);
            return;
        }
        const unsigned vk = hisdl_vk(sc);
        if (vk == 0xFF) return;
        if (down && vk == 0x35) { hisdl_release(s); s->recapture = 0; }   /* Esc */
        ps3_host_input_key(in, vk, down);
        return;
    }
    default:
        return;
    }
}

#endif /* PS3RECOMP_HOST_INPUT_SDL_H */
