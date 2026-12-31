/* [SPU-PROF] implementation. See spu_thread_prof.h. Windows only. */
#include "spu_thread_prof.h"
#ifdef _WIN32
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    volatile LONG used;               /* 0 free, 1 claimed */
    HANDLE        thread;             /* duplicated handle, closed on unregister */
    volatile LONG image_id;
    char          role[24];
    ULONGLONG     last_cpu_100ns;     /* kernel+user at the previous report */
} spu_prof_slot;

static spu_prof_slot s_slots[SPU_PROF_SLOTS];
static volatile LONG s_reporter_started = 0;
static volatile LONG s_reporter_on = -1;   /* -1 unknown, 0 off, 1 on */

static int spu_prof_enabled(void)
{
    if (s_reporter_on < 0) {
        const char* e = getenv("SPU_PROF");
        InterlockedCompareExchange(&s_reporter_on, (e && e[0] == '0') ? 0 : 1, -1);
    }
    return (int)s_reporter_on;
}

int spu_prof_register(const char* role, int image_id)
{
    if (!spu_prof_enabled()) return -1;
    HANDLE pseudo = GetCurrentThread();
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), pseudo, GetCurrentProcess(), &dup, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return -1;
    for (int i = 0; i < SPU_PROF_SLOTS; i++) {
        if (InterlockedCompareExchange(&s_slots[i].used, 1, 0) == 0) {
            s_slots[i].thread = dup;
            InterlockedExchange(&s_slots[i].image_id, image_id);
            strncpy(s_slots[i].role, role ? role : "spu", sizeof s_slots[i].role - 1);
            s_slots[i].role[sizeof s_slots[i].role - 1] = 0;
            s_slots[i].last_cpu_100ns = 0;
            return i;
        }
    }
    CloseHandle(dup);
    return -1;
}

void spu_prof_set_image(int slot, int image_id)
{
    if (slot >= 0 && slot < SPU_PROF_SLOTS) InterlockedExchange(&s_slots[slot].image_id, image_id);
}

void spu_prof_unregister(int slot)
{
    if (slot < 0 || slot >= SPU_PROF_SLOTS) return;
    HANDLE h = s_slots[slot].thread;
    s_slots[slot].thread = NULL;
    InterlockedExchange(&s_slots[slot].used, 0);
    if (h) CloseHandle(h);
}

static DWORD WINAPI spu_prof_reporter(LPVOID unused)
{
    (void)unused;
    ULONGLONG wall_prev = 0;
    for (;;) {
        Sleep(5000);
        const ULONGLONG wall_now = GetTickCount64();
        const double wall_s = wall_prev ? (wall_now - wall_prev) / 1000.0 : 5.0;
        wall_prev = wall_now;
        char buf[1536];
        int p = snprintf(buf, sizeof buf, "[SPU-PROF] 5 s:");
        for (int i = 0; i < SPU_PROF_SLOTS && p < (int)sizeof buf - 96; i++) {
            if (!InterlockedCompareExchange(&s_slots[i].used, 1, 1)) continue;
            HANDLE h = s_slots[i].thread;
            if (!h) continue;
            FILETIME c, e, k, u;
            if (!GetThreadTimes(h, &c, &e, &k, &u)) continue;
            ULONGLONG t = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) +
                          (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
            const ULONGLONG d = s_slots[i].last_cpu_100ns ? t - s_slots[i].last_cpu_100ns : 0;
            s_slots[i].last_cpu_100ns = t;
            const double pct = d * 100.0 / 1e7 / wall_s;
            p += snprintf(buf + p, sizeof buf - p, " %s[%d img%ld %.1f%%]",
                          s_slots[i].role, i, (long)s_slots[i].image_id, pct);
        }
        fprintf(stderr, "%s\n", buf);
    }
    return 0;
}

void spu_prof_start_reporter(void)
{
    if (!spu_prof_enabled()) return;
    if (InterlockedCompareExchange(&s_reporter_started, 1, 0) != 0) return;
    HANDLE h = CreateThread(NULL, 0, spu_prof_reporter, NULL, 0, NULL);
    if (h) CloseHandle(h);
    else InterlockedExchange(&s_reporter_started, 0);
}

#endif
