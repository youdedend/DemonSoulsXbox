/* Host test for the [PPU-SYNC] per-window accumulator (ps3emu/ppu_sync_prof.h). No guest, no threads.
 * Build and run (not part of CMake; ci_check does not run it):
 *   gcc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
 *       -I ps3recomp/include ps3recomp/runtime/syscalls/tests/test_ppu_sync_prof.c -o /tmp/test_ppu_sync_prof && /tmp/test_ppu_sync_prof
 * Checks:
 *   - insertion: a new (kind, obj) takes a free slot; the kind total and the slot total both count it;
 *   - accumulation: the same (kind, obj) adds into its slot, not a new one; the count goes up;
 *   - kinds are separate: the same obj id under mtx and sem is two entries;
 *   - table full: a 17th object does not fit, its time still counts toward the kind total, overflow_n goes up,
 *     and an object already in the table still accumulates;
 *   - top-3: sorted by time, descending; a bigger entry displaces the smallest of a full top list; ties keep order;
 *     zero-time slots are skipped; an empty table gives 0;
 *   - window reset: psp_take copies the window out and leaves the table empty (keys and totals), so the next
 *     window starts from zero, and a psp_clear does the same;
 *   - an invalid kind (0 or out of range) is ignored. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ps3emu/ppu_sync_prof.h"

static int checks = 0, fails = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static psp_table T, W;

static int used_slots(const psp_table* t)
{
    int n = 0;
    for (int i = 0; i < PSP_SLOTS; i++) if (t->s[i].sub != PSP_NONE) n++;
    return n;
}

static const psp_slot* find(const psp_table* t, uint32_t sub, uint32_t obj)
{
    for (int i = 0; i < PSP_SLOTS; i++)
        if (t->s[i].sub == sub && t->s[i].obj == obj) return &t->s[i];
    return NULL;
}

int main(void)
{
    /* 1. insertion */
    psp_clear(&T);
    psp_add(&T, PSP_MTX, 0x123, 500);
    CHECK(used_slots(&T) == 1);
    CHECK(find(&T, PSP_MTX, 0x123) && find(&T, PSP_MTX, 0x123)->us == 500 && find(&T, PSP_MTX, 0x123)->n == 1);
    CHECK(T.sub_us[PSP_MTX] == 500 && T.sub_n[PSP_MTX] == 1);
    CHECK(T.overflow_n == 0);

    /* 2. accumulation into the same slot */
    psp_add(&T, PSP_MTX, 0x123, 250);
    CHECK(used_slots(&T) == 1);
    CHECK(find(&T, PSP_MTX, 0x123)->us == 750 && find(&T, PSP_MTX, 0x123)->n == 2);
    CHECK(T.sub_us[PSP_MTX] == 750 && T.sub_n[PSP_MTX] == 2);

    /* 3. kinds are separate: the same id under sem is a second entry */
    psp_add(&T, PSP_SEM, 0x123, 100);
    CHECK(used_slots(&T) == 2);
    CHECK(find(&T, PSP_SEM, 0x123) && find(&T, PSP_SEM, 0x123)->us == 100);
    CHECK(T.sub_us[PSP_SEM] == 100 && T.sub_n[PSP_SEM] == 1);

    /* 4. table full: fill the 16 slots, then a 17th object overflows */
    psp_clear(&T);
    for (uint32_t i = 0; i < PSP_SLOTS; i++) psp_add(&T, PSP_CND, 0x1000 + i, 10);
    CHECK(used_slots(&T) == PSP_SLOTS);
    CHECK(T.overflow_n == 0);
    psp_add(&T, PSP_SEM, 0x9999, 40);                          /* does not fit */
    CHECK(used_slots(&T) == PSP_SLOTS);                        /* still 16 */
    CHECK(find(&T, PSP_SEM, 0x9999) == NULL);
    CHECK(T.overflow_n == 1);
    CHECK(T.sub_us[PSP_SEM] == 40 && T.sub_n[PSP_SEM] == 1);   /* the kind total still counts it */
    psp_add(&T, PSP_CND, 0x1003, 5);                           /* an object that is in the table still accumulates */
    CHECK(find(&T, PSP_CND, 0x1003)->us == 15 && find(&T, PSP_CND, 0x1003)->n == 2);
    CHECK(T.overflow_n == 1);

    /* 5. top-3 sorted descending, from more than three entries */
    psp_clear(&T);
    psp_add(&T, PSP_MTX, 1, 300);
    psp_add(&T, PSP_SEM, 2, 900);
    psp_add(&T, PSP_CND, 3, 100);
    psp_add(&T, PSP_MTX, 4, 500);
    psp_add(&T, PSP_SEM, 5, 50);
    {
        psp_entry top[PSP_TOP];
        int n = psp_top(&T, top);
        CHECK(n == 3);
        CHECK(n == 3 && top[0].obj == 2 && top[0].us == 900 && top[0].sub == PSP_SEM);
        CHECK(n == 3 && top[1].obj == 4 && top[1].us == 500);
        CHECK(n == 3 && top[2].obj == 1 && top[2].us == 300);
    }

    /* 6. a bigger entry displaces the smallest of a full top list; a smaller one does not */
    psp_add(&T, PSP_CND, 6, 1000);                             /* 1000 > 300: enters, 300 drops out */
    {
        psp_entry top[PSP_TOP];
        int n = psp_top(&T, top);
        CHECK(n == 3 && top[0].obj == 6 && top[1].obj == 2 && top[2].obj == 4);
    }
    psp_add(&T, PSP_CND, 7, 10);                               /* 10 is below the top three: not listed */
    {
        psp_entry top[PSP_TOP];
        int n = psp_top(&T, top);
        CHECK(n == 3 && top[2].obj == 4);
        for (int i = 0; i < n; i++) CHECK(top[i].obj != 7 && top[i].obj != 5 && top[i].obj != 3);
    }

    /* 7. ties keep table order (the earlier slot first) */
    psp_clear(&T);
    psp_add(&T, PSP_MTX, 11, 200);
    psp_add(&T, PSP_MTX, 12, 200);
    {
        psp_entry top[PSP_TOP];
        int n = psp_top(&T, top);
        CHECK(n == 2 && top[0].obj == 11 && top[1].obj == 12);
    }

    /* 8. empty table: no entries */
    psp_clear(&T);
    {
        psp_entry top[PSP_TOP];
        CHECK(psp_top(&T, top) == 0);
    }

    /* 9. window reset: psp_take copies the window out and leaves the table empty */
    psp_clear(&T);
    psp_add(&T, PSP_SEM, 0x123, 5200);
    psp_add(&T, PSP_MTX, 0x456, 2100);
    psp_add(&T, PSP_CND, 0x789, 0);                            /* zero time: counted, not listed */
    psp_take(&T, &W);
    CHECK(W.sub_us[PSP_SEM] == 5200 && W.sub_us[PSP_MTX] == 2100 && W.sub_n[PSP_CND] == 1);
    {
        psp_entry top[PSP_TOP];
        int n = psp_top(&W, top);
        CHECK(n == 2 && top[0].obj == 0x123 && top[0].us == 5200 && top[0].n == 1);
        CHECK(n == 2 && top[1].obj == 0x456);
    }
    CHECK(used_slots(&T) == 0);
    CHECK(T.sub_us[PSP_SEM] == 0 && T.sub_us[PSP_MTX] == 0 && T.sub_n[PSP_CND] == 0 && T.overflow_n == 0);
    {
        psp_entry top[PSP_TOP];
        CHECK(psp_top(&T, top) == 0);
    }
    /* the next window starts from zero: a new object fits and only its own time shows */
    psp_add(&T, PSP_SEM, 0x123, 30);
    CHECK(find(&T, PSP_SEM, 0x123) && find(&T, PSP_SEM, 0x123)->us == 30 && find(&T, PSP_SEM, 0x123)->n == 1);
    CHECK(T.sub_us[PSP_SEM] == 30);

    /* 10. a full table is freed by psp_take, so a later window can use all slots again */
    psp_clear(&T);
    for (uint32_t i = 0; i < PSP_SLOTS; i++) psp_add(&T, PSP_MTX, 0x2000 + i, 1);
    psp_take(&T, &W);
    CHECK(used_slots(&T) == 0);
    for (uint32_t i = 0; i < PSP_SLOTS; i++) psp_add(&T, PSP_MTX, 0x3000 + i, 1);
    CHECK(used_slots(&T) == PSP_SLOTS && T.overflow_n == 0);

    /* 11. invalid kinds are ignored */
    psp_clear(&T);
    psp_add(&T, PSP_NONE, 1, 999);
    psp_add(&T, PSP_SUBS, 1, 999);
    psp_add(&T, 99, 1, 999);
    CHECK(used_slots(&T) == 0 && T.overflow_n == 0);
    for (int k = 0; k < PSP_SUBS; k++) CHECK(T.sub_us[k] == 0);

    printf("test_ppu_sync_prof: %d checks, %d failures\n", checks, fails);
    printf(fails ? "FAILED\n" : "ok all ppu sync prof checks\n");
    return fails ? 1 : 0;
}
