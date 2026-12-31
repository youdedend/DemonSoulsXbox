/* The mod menu's input logic (deps/ps3recomp/libs/input/modmenu_input.h): the chord, the debounce, the stale
 * buttons and the menu's edges, without the game. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "modmenu_input.h"

static modmenu_in S;
static uint32_t T;
static unsigned EV;
static unsigned step(unsigned b, int key, uint32_t dt) { T += dt; return modmenu_in_step(&S, b, key, T, &EV); }

int main(void)
{
    /* closed: everything goes through, no events */
    modmenu_in_init(&S); T = 1000;
    assert(step(MM_BTN_CROSS, 0, 16) == MM_BTN_CROSS && !S.open && !EV);
    assert(step(0, 0, 16) == 0);

    /* SELECT + L3 brushed for less than the hold time: nothing */
    assert(step(MM_PAD_CHORD, 0, 16) == 0 && !S.open);              /* the game never sees SELECT + L3 pending the hold */
    assert(step(MM_PAD_CHORD | MM_BTN_CROSS, 0, 100) == MM_BTN_CROSS && !S.open);   /* other buttons pass */
    assert(step(0, 0, 16) == 0 && !S.open);

    /* held for the hold time: opens, the chord itself is stale for the game and the menu */
    assert(step(MM_PAD_CHORD, 0, 16) == 0);
    assert(step(MM_PAD_CHORD, 0, MM_PAD_HOLD_MS) == 0 && S.open);
    assert(step(MM_PAD_CHORD, 0, 16) == 0 && S.open && EV == 0);   /* still held: no repeat toggle */
    assert(step(MM_PAD_CHORD, 0, 2000) == 0 && S.open);            /* nor after a long time */
    /* released: still open, still nothing to the game; menu edges now count */
    assert(step(0, 0, 16) == 0 && S.open && EV == 0);
    assert(step(MM_BTN_DOWN, 0, 16) == 0 && (EV & MM_EV_DOWN));
    assert(step(MM_BTN_DOWN, 0, 16) == 0 && EV == 0);              /* held: edge once */
    assert(step(0, 0, 16) == 0);
    assert(step(MM_BTN_UP, 0, 16) == 0 && (EV & MM_EV_UP));
    assert(step(0, 0, 16) == 0);
    assert(step(MM_BTN_CROSS, 0, 16) == 0 && (EV & MM_EV_CROSS));
    assert(step(0, 0, 16) == 0);

    /* a button held when the menu is open (attack) is stale after it closes until released */
    assert(step(MM_BTN_CROSS, 0, 16) == 0);
    assert(step(MM_BTN_CROSS | MM_BTN_CIRCLE, 0, 16) == 0 && !S.open && (EV & MM_EV_CLOSED));
    assert(step(MM_BTN_CROSS | MM_BTN_CIRCLE, 0, 16) == 0);         /* both stale */
    assert(step(MM_BTN_CROSS, 0, 16) == 0);
    assert(step(0, 0, 16) == 0);
    assert(step(MM_BTN_CROSS, 0, 16) == MM_BTN_CROSS);              /* alive again after the release */
    assert(step(0, 0, 16) == 0);

    /* a button held when the menu OPENS is stale for the menu: no phantom Cross event */
    assert(step(MM_BTN_CROSS, 0, 16) == MM_BTN_CROSS);
    assert(step(MM_BTN_CROSS | MM_PAD_CHORD, 0, 16) == MM_BTN_CROSS);
    assert(step(MM_BTN_CROSS | MM_PAD_CHORD, 0, MM_PAD_HOLD_MS) == 0 && S.open && EV == 0);
    assert(step(MM_BTN_CROSS, 0, 16) == 0 && EV == 0 && S.open);    /* chord let go, Cross still held: still stale */
    assert(step(0, 0, 16) == 0 && EV == 0);
    assert(step(MM_BTN_CROSS, 0, 16) == 0 && (EV & MM_EV_CROSS));   /* a fresh press counts */
    assert(step(0, 0, 16) == 0);

    /* closing with the chord: whatever is held then is stale for the game */
    assert(step(MM_BTN_DOWN | MM_PAD_CHORD, 0, 16) == 0);
    assert(step(MM_BTN_DOWN | MM_PAD_CHORD, 0, MM_PAD_HOLD_MS) == 0 && !S.open);
    assert(step(MM_BTN_DOWN | MM_PAD_CHORD, 0, 16) == 0);
    assert(step(MM_BTN_DOWN, 0, 16) == 0);                          /* chord let go, Down still held */
    assert(step(0, 0, 16) == 0);
    assert(step(MM_BTN_DOWN, 0, 16) == MM_BTN_DOWN);

    /* F10: at once, on the press; held does not repeat; a second press closes */
    assert(step(0, 1, 16) == 0 && S.open);
    assert(step(0, 1, 16) == 0 && S.open);
    assert(step(0, 0, 16) == 0 && S.open);
    assert(step(0, 1, 16) == 0 && !S.open);
    assert(step(0, 0, 16) == 0 && !S.open);
    assert(step(MM_BTN_CROSS, 0, 16) == MM_BTN_CROSS);

    /* the pad chord does not toggle twice in a row without a release */
    modmenu_in_init(&S); T = 5000;
    step(MM_PAD_CHORD, 0, 16); step(MM_PAD_CHORD, 0, 300);
    assert(S.open);
    step(MM_PAD_CHORD, 0, 300); step(MM_PAD_CHORD, 0, 300);
    assert(S.open);

    /* millisecond clock wrap-around */
    modmenu_in_init(&S); T = 0xFFFFFFF0u;
    step(MM_PAD_CHORD, 0, 0); step(MM_PAD_CHORD, 0, MM_PAD_HOLD_MS + 20);
    assert(S.open);

    /* the extra edges: left / right / triangle / square / L1 / R1 each fire once per press, only while open */
    modmenu_in_init(&S); T = 20000;
    assert(step(MM_BTN_LEFT | MM_BTN_L1, 0, 16) == (MM_BTN_LEFT | MM_BTN_L1) && !EV);   /* closed: pass through */
    step(0, 1, 16); assert(S.open);                                  /* F10 */
    step(0, 0, 16);
    assert(step(MM_BTN_LEFT, 0, 16) == 0 && EV == MM_EV_LEFT);
    assert(step(0, 0, 16) == 0 && EV == 0);
    assert(step(MM_BTN_RIGHT | MM_BTN_TRIANGLE, 0, 16) == 0 && EV == (MM_EV_RIGHT | MM_EV_TRIANGLE));
    assert(step(0, 0, 16) == 0);
    assert(step(MM_BTN_SQUARE | MM_BTN_L1 | MM_BTN_R1, 0, 16) == 0 && EV == (MM_EV_SQUARE | MM_EV_L1 | MM_EV_R1));
    assert(step(MM_BTN_SQUARE | MM_BTN_L1 | MM_BTN_R1, 0, 16) == 0 && EV == 0);   /* L1 / R1 / Square do not repeat */
    assert(step(MM_BTN_SQUARE | MM_BTN_L1 | MM_BTN_R1, 0, 2000) == 0 && EV == 0);
    assert(step(0, 0, 16) == 0);

    /* auto-repeat of a held direction: nothing before the delay, then one event per rate, no burst after a stall */
    assert(step(MM_BTN_DOWN, 0, 16) == 0 && EV == MM_EV_DOWN);       /* the press */
    unsigned n = 0;
    for (uint32_t t = 16; t < MM_REPEAT_DELAY_MS - 20; t += 16) { step(MM_BTN_DOWN, 0, 16); n += (EV & MM_EV_DOWN) != 0; }
    assert(n == 0);                                                  /* inside the delay */
    for (int i = 0; i < 6; i++) step(MM_BTN_DOWN, 0, 16);            /* cross the delay */
    for (int i = 0; i < 200; i++) { step(MM_BTN_DOWN, 0, 10); n += (EV & MM_EV_DOWN) != 0; }   /* 2000 ms */
    assert(n >= 2000 / MM_REPEAT_RATE_MS - 3 && n <= 2000 / MM_REPEAT_RATE_MS + 3);
    assert(step(MM_BTN_DOWN, 0, 3000) == 0 && (EV & MM_EV_DOWN));    /* a stalled poll: one event, ... */
    assert(step(MM_BTN_DOWN, 0, 1) == 0 && !EV);                     /* ... not a burst */
    assert(step(0, 0, 16) == 0 && !EV);                              /* released: stops */
    assert(step(0, 0, 500) == 0 && !EV);
    assert(step(MM_BTN_UP, 0, 16) == 0 && EV == MM_EV_UP);           /* a new press repeats from the delay again */
    n = 0; for (int i = 0; i < 20; i++) { step(MM_BTN_UP, 0, 16); n += EV != 0; }
    assert(n == 0);                                                  /* 320 ms: still inside the 380 ms delay */
    step(MM_BTN_UP, 0, 100); assert(EV == MM_EV_UP);
    step(0, 0, 16);
    /* left + right held together repeat independently */
    step(MM_BTN_LEFT | MM_BTN_RIGHT, 0, 16); assert(EV == (MM_EV_LEFT | MM_EV_RIGHT));
    step(MM_BTN_LEFT | MM_BTN_RIGHT, 0, MM_REPEAT_DELAY_MS); assert(EV == (MM_EV_LEFT | MM_EV_RIGHT));
    step(0, 0, 16);
    /* the repeat clock survives the millisecond wrap */
    T = 0xFFFFFF00u; step(MM_BTN_DOWN, 0, 0); assert(EV == MM_EV_DOWN);
    step(MM_BTN_DOWN, 0, MM_REPEAT_DELAY_MS + 5); assert(EV == MM_EV_DOWN);
    step(0, 0, 16);
    /* Circle still closes (and the held D-pad stays dead for the game afterwards) */
    step(MM_BTN_DOWN | MM_BTN_CIRCLE, 0, 16); assert(!S.open && (EV & MM_EV_CLOSED));
    assert(step(MM_BTN_DOWN, 0, 16) == 0);
    assert(step(0, 0, 16) == 0);

    /* a sub-page: circle_closes = 0 turns Circle into an event, the menu stays open and the game still sees nothing */
    modmenu_in_init(&S); T = 90000; step(0, 1, 16); step(0, 0, 16); assert(S.open);
    S.circle_closes = 0;
    assert(step(MM_BTN_CIRCLE, 0, 16) == 0 && S.open && EV == MM_EV_CIRCLE);
    assert(step(MM_BTN_CIRCLE, 0, 16) == 0 && S.open && EV == 0);
    assert(step(0, 0, 16) == 0);
    S.circle_closes = 1;
    assert(step(MM_BTN_CIRCLE, 0, 16) == 0 && !S.open && (EV & MM_EV_CLOSED));
    assert(step(0, 0, 16) == 0);

    puts("test_modmenu_input: ok");
    return 0;
}
