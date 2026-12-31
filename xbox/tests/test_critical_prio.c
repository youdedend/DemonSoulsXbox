/* Host test for the critical-thread priority policy in sys_ppu_thread.c (PS3RECOMP_UWP only).
 * The policy is pure, so this file compiles it alone with the same definition, and nothing else. */
#include <stdio.h>
#include <string.h>

/* The real render-pipe header: rp_render_prio_wanted is the DES_RENDER_PRIO policy (round 73). */
#include "../../ps3recomp/libs/video/rsx_render_pipe.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } else checks++; } while (0)

/* Mirror of ps3recomp/runtime/syscalls/sys_ppu_thread.c ppu_critical_prio_wanted (kept in step by hand; the
 * ci_check.py run builds this file on its own). */
static int ppu_critical_prio_wanted(const char* name, const char* env)
{
    if (!name) return 0;
    if (env && env[0] == '0' && env[1] == '\0') return 0;
    return strcmp(name, "main") == 0 || strstr(name, "ChrInsManThread") != NULL || strstr(name, "ChrProxyThreadMan") != NULL;
}

int main(void)
{
    int checks = 0, fails = 0;
    /* Raised (1): main, and the ChrInsManThread / ChrProxyThreadMan threads by substring (the guest names carry
     * a suffix, e.g. "ChrInsManThread::Thread"). */
    CHECK(ppu_critical_prio_wanted("main", NULL) == 1);
    CHECK(ppu_critical_prio_wanted("ChrInsManThread", NULL) == 1);
    CHECK(ppu_critical_prio_wanted("ChrInsManThread::Thread", NULL) == 1);
    CHECK(ppu_critical_prio_wanted("ChrProxyThreadMan", NULL) == 1);
    CHECK(ppu_critical_prio_wanted("ChrProxyThreadMan::Thread", NULL) == 1);
    /* DES_PPU_CRITICAL_PRIO=0 turns the policy off for every thread (exactly "0"). */
    CHECK(ppu_critical_prio_wanted("main", "0") == 0);
    CHECK(ppu_critical_prio_wanted("ChrInsManThread::Thread", "0") == 0);
    CHECK(ppu_critical_prio_wanted("ChrProxyThreadMan::Thread", "0") == 0);
    CHECK(ppu_critical_prio_wanted("ChrInsManThread", "00") == 1);
    /* Not raised (0): Havok PPU busy-spins and starved its NORMAL SPU workers when boosted (priority inversion). */
    CHECK(ppu_critical_prio_wanted("Havok PPU Thread", NULL) == 0);
    CHECK(ppu_critical_prio_wanted("HighGraphics", NULL) == 0);
    CHECK(ppu_critical_prio_wanted("ppu spu job", NULL) == 0);
    CHECK(ppu_critical_prio_wanted("dispq img1", NULL) == 0);
    CHECK(ppu_critical_prio_wanted("cellAudio", NULL) == 0);
    CHECK(ppu_critical_prio_wanted(NULL, NULL) == 0);

    /* DES_RENDER_PRIO (render thread, Xbox only): default on, exactly "0" keeps NORMAL. */
    CHECK(rp_render_prio_wanted(NULL) == 1);
    CHECK(rp_render_prio_wanted("1") == 1);
    CHECK(rp_render_prio_wanted("") == 1);
    CHECK(rp_render_prio_wanted("0") == 0);
    CHECK(rp_render_prio_wanted("00") == 1);
    if (fails) { printf("test_critical_prio: FAIL (%d checks, %d failures)\n", checks, fails); return 1; }
    printf("test_critical_prio: PASS (%d checks, 0 failures)\n", checks);
    return 0;
}
