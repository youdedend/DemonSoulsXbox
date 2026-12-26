/* Host test for the GETLLAR spin backoff state machine (spu_llar_backoff.h). No guest, no threads: the step
 * function is driven directly. Build and run (not part of CMake; ci_check does not run it):
 *   gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -I ps3recomp/runtime/spu ps3recomp/runtime/spu/tests/test_llar_backoff.c -o /tmp/test_llar_backoff && /tmp/test_llar_backoff
 * Checks:
 *   - a different ea resets the counter and returns NONE;
 *   - the same ea with a changed line resets the counter and returns NONE;
 *   - the same ea with an unchanged line: NONE below 256, YIELD at 256 .. 1023, PAUSE from 1024;
 *   - the first changed byte after a long unchanged run resets straight to NONE;
 *   - disabled mode always returns NONE and leaves the state alone;
 *   - the state's first read (no previous ea) is a reset, never a backoff. */
#include <stdio.h>
#include <stdint.h>
#include "spu_llar_backoff.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#define EA_A 0x01B51080u
#define EA_B 0x01B51100u

/* Feeds n unchanged reads of ea and returns the action on the last one. */
static int run_unchanged(spu_llar_bo_state* s, uint32_t ea, unsigned n)
{
    int a = SPU_LLAR_BO_NONE;
    for (unsigned i = 0; i < n; i++) a = spu_llar_backoff_step(s, ea, 0, 1);
    return a;
}

int main(void)
{
    spu_llar_bo_state s = SPU_LLAR_BO_STATE_INIT;

    /* The first read on a fresh thread: no previous ea, so it is a reset, not a backoff. */
    CHECK(spu_llar_backoff_step(&s, EA_A, 0, 1) == SPU_LLAR_BO_NONE);
    CHECK(s.unchanged == 0 && s.last_ea == EA_A);

    /* A different ea resets the counter and returns NONE, even after a long run on another line. */
    CHECK(run_unchanged(&s, EA_A, 2000) == SPU_LLAR_BO_PAUSE);
    CHECK(spu_llar_backoff_step(&s, EA_B, 0, 1) == SPU_LLAR_BO_NONE);
    CHECK(s.unchanged == 0 && s.last_ea == EA_B);

    /* Same ea, changed line: reset to NONE. */
    CHECK(run_unchanged(&s, EA_B, 300) == SPU_LLAR_BO_YIELD);
    CHECK(spu_llar_backoff_step(&s, EA_B, 1, 1) == SPU_LLAR_BO_NONE);
    CHECK(s.unchanged == 0 && s.last_ea == EA_B);

    /* Same ea, unchanged line: the transitions are 0 -> 1 at 256 -> 2 at 1024. */
    spu_llar_bo_state t = SPU_LLAR_BO_STATE_INIT;
    spu_llar_backoff_step(&t, EA_A, 0, 1);            /* the reset read; the next 255 are below 256 */
    CHECK(run_unchanged(&t, EA_A, 254) == SPU_LLAR_BO_NONE);   /* counter 254 */
    CHECK(spu_llar_backoff_step(&t, EA_A, 0, 1) == SPU_LLAR_BO_NONE);   /* counter 255: still NONE */
    CHECK(t.unchanged == 255);
    CHECK(spu_llar_backoff_step(&t, EA_A, 0, 1) == SPU_LLAR_BO_YIELD);  /* counter 256: YIELD */
    CHECK(t.unchanged == 256);
    CHECK(run_unchanged(&t, EA_A, 1023 - 256) == SPU_LLAR_BO_YIELD);    /* counter 1023: still YIELD */
    CHECK(t.unchanged == 1023);
    CHECK(spu_llar_backoff_step(&t, EA_A, 0, 1) == SPU_LLAR_BO_PAUSE);  /* counter 1024: PAUSE */
    CHECK(t.unchanged == 1024);
    CHECK(run_unchanged(&t, EA_A, 5000) == SPU_LLAR_BO_PAUSE);          /* stays PAUSE */

    /* The first byte that changes after a long unchanged run drops straight back to NONE. */
    CHECK(spu_llar_backoff_step(&t, EA_A, 1, 1) == SPU_LLAR_BO_NONE);
    CHECK(t.unchanged == 0);
    CHECK(spu_llar_backoff_step(&t, EA_A, 0, 1) == SPU_LLAR_BO_NONE);   /* the next unchanged read starts over */
    CHECK(t.unchanged == 1);

    /* Disabled mode: NONE on every read, whatever the run length, and the state is left alone. */
    spu_llar_bo_state d = SPU_LLAR_BO_STATE_INIT;
    spu_llar_backoff_step(&d, EA_A, 0, 1);
    run_unchanged(&d, EA_A, 300);
    const uint32_t kept = d.unchanged;
    int bad = 0;
    for (unsigned i = 0; i < 5000; i++)
        if (spu_llar_backoff_step(&d, EA_A, 0, 0) != SPU_LLAR_BO_NONE) bad++;
    CHECK(bad == 0);
    CHECK(d.unchanged == kept && d.last_ea == EA_A);

    /* The threshold constants are the ones the spec names. */
    CHECK(SPU_LLAR_BO_YIELD_AT == 256u && SPU_LLAR_BO_PAUSE_AT == 1024u);

    /* ---- Yield-only relief (spu_llar_yield_step) ---- */
    CHECK(SPU_LLAR_YI_START == 4096u && SPU_LLAR_YI_SWITCH_EVERY == 1024u);

    /* Fewer than 4096 unchanged reads: NONE every time (fast locks and short polls are untouched). */
    spu_llar_bo_state y = SPU_LLAR_BO_STATE_INIT;
    CHECK(spu_llar_yield_step(&y, EA_A, 0) == SPU_LLAR_YI_NONE);   /* first read: a reset */
    int early = 0;
    for (unsigned i = 1; i < 4096; i++)                            /* reads 1..4095 */
        if (spu_llar_yield_step(&y, EA_A, 0) != SPU_LLAR_YI_NONE) early++;
    CHECK(early == 0 && y.unchanged == 4095u);

    /* Read 4096 is the first SWITCH; 4097..5119 are PAUSE; 5120 is SWITCH again (every 1024th). */
    CHECK(spu_llar_yield_step(&y, EA_A, 0) == SPU_LLAR_YI_SWITCH);        /* 4096 */
    CHECK(spu_llar_yield_step(&y, EA_A, 0) == SPU_LLAR_YI_PAUSE);         /* 4097 */
    int pauses = 0, switches = 0;
    for (unsigned i = 4098; i <= 5120; i++) {                              /* reads 4098..5120 */
        const int a = spu_llar_yield_step(&y, EA_A, 0);
        if (a == SPU_LLAR_YI_PAUSE) pauses++;
        if (a == SPU_LLAR_YI_SWITCH) switches++;
    }
    CHECK(switches == 1 && pauses == 1022 && y.unchanged == 5120u);      /* only 5120 switches */

    /* Over a long run, the switch count is exactly one per 1024 reads. */
    int sw = 0;
    for (unsigned i = 0; i < 1024 * 16; i++)
        if (spu_llar_yield_step(&y, EA_A, 0) == SPU_LLAR_YI_SWITCH) sw++;
    CHECK(sw == 16);

    /* Any changed byte resets straight to NONE, and so does a different ea. */
    CHECK(spu_llar_yield_step(&y, EA_A, 1) == SPU_LLAR_YI_NONE && y.unchanged == 0);
    run_unchanged(&y, EA_A, 1);
    CHECK(spu_llar_yield_step(&y, EA_B, 0) == SPU_LLAR_YI_NONE && y.unchanged == 0 && y.last_ea == EA_B);

    /* The yield state is its own object: the opt-in backoff state is not touched by it. */
    spu_llar_bo_state o = SPU_LLAR_BO_STATE_INIT;
    spu_llar_yield_step(&o, EA_A, 0);
    CHECK(o.unchanged == 0 && o.last_ea == EA_A);

    /* Round 33: WAIT relief. Below SPU_LLAR_YI_WAIT_AT the step is the yield-only step (SWITCH every 4096); from the
     * threshold on, with wait_on set, it returns WAIT. With wait_on 0 it never does. */
    {
        spu_llar_bo_state w = SPU_LLAR_BO_STATE_INIT;
        CHECK(spu_llar_yield_step_w(&w, EA_A, 0, 1) == SPU_LLAR_YI_NONE);    /* first read: a reset */
        int first_wait = -1, waits = 0, sw = 0, bad = 0;
        for (unsigned i = 1; i <= 9000; i++) {
            int r = spu_llar_yield_step_w(&w, EA_A, 0, 1);
            if (r == SPU_LLAR_YI_WAIT) { waits++; if (first_wait < 0) first_wait = (int)i; }
            if (r == SPU_LLAR_YI_SWITCH) sw++;
            if (r == SPU_LLAR_YI_PAUSE && w.unchanged >= SPU_LLAR_YI_WAIT_AT) bad++;
        }
        CHECK(first_wait == (int)SPU_LLAR_YI_WAIT_AT);   /* the read that reaches 8192 is the first WAIT */
        CHECK(waits == 9000 - (int)SPU_LLAR_YI_WAIT_AT + 1);
        CHECK(sw == 4 && bad == 0);                       /* SWITCH at 4096, 5120, 6144, 7168; WAIT from 8192 */
        spu_llar_bo_state off = SPU_LLAR_BO_STATE_INIT;
        spu_llar_yield_step_w(&off, EA_A, 0, 0);
        int any = 0;
        for (unsigned i = 0; i < 9000; i++) if (spu_llar_yield_step_w(&off, EA_A, 0, 0) == SPU_LLAR_YI_WAIT) any = 1;
        CHECK(!any);                                      /* DES_SPU_LLAR_WAIT=0 path: never WAIT */
        CHECK(spu_llar_yield_step(&o, EA_A, 1) == SPU_LLAR_YI_NONE);      /* the plain step is unchanged */
    }

    /* Generation slots: 64 slots over the 128 B line index, so a line and the one 8 KB later share a slot. */
    CHECK(spu_llar_gen_slot(0x01B51080u) == ((0x01B51080u >> 7) & 63u));
    CHECK(spu_llar_gen_slot(0x0u) == 0u && spu_llar_gen_slot(0x80u) == 1u);
    CHECK(spu_llar_gen_slot(0x80u) == spu_llar_gen_slot(0x80u + 64u * 128u));
    CHECK(spu_llar_gen_slot(0xFFFFFFFFu) < SPU_LLAR_GEN_SLOTS);

    /* Recheck rule: wait only when the line is unchanged and the slot did not move. */
    CHECK(spu_llar_gen_wait_needed(0, 5u, 5u) == 1);
    CHECK(spu_llar_gen_wait_needed(0, 5u, 6u) == 0);  /* a bump landed after the snapshot: no wait */
    CHECK(spu_llar_gen_wait_needed(1, 5u, 5u) == 0);  /* the line changed: no wait */
    CHECK(spu_llar_gen_wait_needed(1, 5u, 6u) == 0);

    printf("test_llar_backoff: %d checks, %d failures\n", checks, fails);
    printf(fails ? "FAILED\n" : "ok all llar backoff checks\n");
    return fails ? 1 : 0;
}
