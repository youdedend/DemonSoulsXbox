/*
 * ps3recomp - the pure input logic of Demon's Souls' in-game mod menu (project/ds_modmenu.cpp, DES_MODMENU=1)
 *
 * No host calls, no globals: cellPad.c feeds modmenu_in_step() the buttons of the packet it is about to hand to
 * the game (port 0, AFTER the host pad, the keyboard and every injector -- PAD_SCRIPT, PAD_FILE,
 * g_ps3_pad_inject -- were merged in, so scripted tests press the chord too), and gets back
 *   - whether the menu is open,
 *   - the buttons the game may see (0 while the menu is open),
 *   - the menu's own edges (D-pad up / down / left / right with auto-repeat while held, Cross, Triangle, Square,
 *     L1, R1; Circle closes the menu here).
 * tests/test_modmenu_input.c (mac/tests) drives it without the game.
 *
 * Buttons are the PAD_SCRIPT / g_ps3_pad_inject encoding: (DIGITAL2 << 8) | DIGITAL1.
 *
 * Rules:
 *   - The chord is F10 on the keyboard (acts at once) or SELECT + L3 held on the pad for MM_PAD_HOLD_MS. Both
 *     toggle; the chord must be let go of before it can toggle again.
 *   - Buttons held when the menu opens or closes (the chord itself, a held attack, ...) are "stale": hidden from
 *     whoever gets the input next until they are released, so nothing sticks on either side of the toggle.
 *   - While the pad chord is pending (the hold time running) SELECT + L3 are hidden from the game, so L3 does nothing
 *     in the world on the way in; other buttons pass.
 *   - While open the game sees nothing (the caller also centres the sticks and zeroes the pressure bytes).
 *   - Circle while open closes the menu (unless circle_closes is 0: then it is the event MM_EV_CIRCLE and the menu
 *     decides, e.g. back out of a sub-page).
 *   - Holding a D-pad direction repeats its edge: first after MM_REPEAT_DELAY_MS, then every MM_REPEAT_RATE_MS
 *     (the poll rate is the floor: at most one event per direction per poll). Other buttons fire once per press.
 */
#ifndef PS3EMU_MODMENU_INPUT_H
#define PS3EMU_MODMENU_INPUT_H

#include <stdint.h>

/* The chord, easy to change (one table). */
#define MM_BTN_SELECT   0x0001u
#define MM_BTN_L3       0x0002u
#define MM_BTN_UP       0x0010u
#define MM_BTN_RIGHT    0x0020u
#define MM_BTN_DOWN     0x0040u
#define MM_BTN_LEFT     0x0080u
#define MM_BTN_L1       0x0400u
#define MM_BTN_R1       0x0800u
#define MM_BTN_TRIANGLE 0x1000u
#define MM_BTN_CIRCLE   0x2000u
#define MM_BTN_CROSS    0x4000u
#define MM_BTN_SQUARE   0x8000u
#define MM_PAD_CHORD    (MM_BTN_SELECT | MM_BTN_L3)
#define MM_PAD_HOLD_MS  150u    /* SELECT + L3 must be held this long: a brush against L3 does not open it */
#define MM_KEY_HOLD_MS  0u      /* F10 (the keyboard): at once, on the press */
#define MM_REPEAT_DELAY_MS 380u /* a held D-pad direction: first repeat after this ... */
#define MM_REPEAT_RATE_MS  70u  /* ... then one every this */

/* menu edges returned by modmenu_in_step */
#define MM_EV_UP        0x1u
#define MM_EV_DOWN      0x2u
#define MM_EV_CROSS     0x4u
#define MM_EV_CLOSED    0x8u    /* Circle closed it (also reported through `open`) */
#define MM_EV_LEFT      0x10u
#define MM_EV_RIGHT     0x20u
#define MM_EV_TRIANGLE  0x40u
#define MM_EV_SQUARE    0x80u
#define MM_EV_L1        0x100u
#define MM_EV_R1        0x200u
#define MM_EV_CIRCLE    0x400u  /* Circle pressed while circle_closes == 0 (a sub-page: the menu goes back instead) */
#define MM_EV_COUNT     11      /* number of event bits (cellPad.c keeps one counter per bit) */

typedef struct {
    int      open;
    int      latched;       /* the chord has toggled and has not been released since */
    int      chord_seen;
    uint32_t chord_t0;      /* now_ms when the chord was first seen */
    unsigned stale;         /* buttons hidden until they are released */
    unsigned prev_menu;     /* buttons the menu saw at the last step (edge detection) */
    int      circle_closes; /* 1 (default): Circle closes the menu; 0: it only reports MM_EV_CIRCLE (the caller is in a sub-page) */
    uint32_t rep_next[4];   /* auto-repeat: when the held UP / DOWN / LEFT / RIGHT fires next */
} modmenu_in;

static inline void modmenu_in_init(modmenu_in* s)
{
    s->open = s->latched = s->chord_seen = 0; s->chord_t0 = 0; s->stale = s->prev_menu = 0;
    s->circle_closes = 1;
    for (int i = 0; i < 4; i++) s->rep_next[i] = 0;
}

/* One poll. `buttons`: the packet's buttons. `key_chord`: F10 is down. `now_ms`: any monotonic millisecond clock.
 * Returns the buttons the game may see; *events gets the menu's edges for this poll (may be NULL). */
static inline unsigned modmenu_in_step(modmenu_in* s, unsigned buttons, int key_chord, uint32_t now_ms,
                                       unsigned* events)
{
    unsigned ev = 0;
    const int pad_chord = (buttons & MM_PAD_CHORD) == MM_PAD_CHORD;
    const int chord = key_chord || pad_chord;
    if (chord) {
        if (!s->chord_seen) { s->chord_seen = 1; s->chord_t0 = now_ms; }
        const uint32_t need = key_chord ? MM_KEY_HOLD_MS : MM_PAD_HOLD_MS;
        if (!s->latched && (uint32_t)(now_ms - s->chord_t0) >= need) {
            s->latched = 1;
            s->open = !s->open;
            s->stale |= buttons;            /* whatever is down right now is dead until let go */
            s->prev_menu = 0;
        }
    } else {
        s->chord_seen = 0; s->latched = 0;
    }
    s->stale &= buttons;                    /* let go: alive again */
    unsigned live = buttons & ~s->stale;
    /* A pad chord that has not latched yet (the hold time is running) is hidden from the game: SELECT + L3 must not
     * crouch / run in the world for 150 ms before the menu opens. Once latched it is stale anyway. */
    if (pad_chord && !s->latched && !s->open) live &= ~MM_PAD_CHORD;
    if (s->open) {
        const unsigned edges = live & ~s->prev_menu;
        static const unsigned dir_btn[4] = { MM_BTN_UP, MM_BTN_DOWN, MM_BTN_LEFT, MM_BTN_RIGHT };
        static const unsigned dir_ev[4]  = { MM_EV_UP, MM_EV_DOWN, MM_EV_LEFT, MM_EV_RIGHT };
        for (int i = 0; i < 4; i++) {
            if (edges & dir_btn[i]) { ev |= dir_ev[i]; s->rep_next[i] = now_ms + MM_REPEAT_DELAY_MS; }
            else if (live & dir_btn[i]) {                       /* held: repeat */
                if ((int32_t)(now_ms - s->rep_next[i]) >= 0) {
                    ev |= dir_ev[i];
                    s->rep_next[i] += MM_REPEAT_RATE_MS;
                    if ((int32_t)(now_ms - s->rep_next[i]) >= 0) s->rep_next[i] = now_ms + MM_REPEAT_RATE_MS;   /* fell behind: no burst */
                }
            }
        }
        if (edges & MM_BTN_CROSS) ev |= MM_EV_CROSS;
        if (edges & MM_BTN_TRIANGLE) ev |= MM_EV_TRIANGLE;
        if (edges & MM_BTN_SQUARE) ev |= MM_EV_SQUARE;
        if (edges & MM_BTN_L1) ev |= MM_EV_L1;
        if (edges & MM_BTN_R1) ev |= MM_EV_R1;
        if ((edges & MM_BTN_CIRCLE) && !s->circle_closes) { ev |= MM_EV_CIRCLE; s->prev_menu = live; }
        else if (edges & MM_BTN_CIRCLE) {   /* Circle closes: what is held now stays dead for the game */
            s->open = 0; s->stale |= buttons; ev |= MM_EV_CLOSED; s->prev_menu = 0;
        } else s->prev_menu = live;
        if (events) *events = ev;
        return 0;
    }
    s->prev_menu = 0;
    if (events) *events = ev;
    return live;
}

#endif /* PS3EMU_MODMENU_INPUT_H */
