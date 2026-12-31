/* test_perf_detail_policy.c -- Round 76: the per-draw profiling policy (ps3recomp/libs/video/rsx_perf_policy.h).
 *
 * Built and run by xbox/ci_check.py under ASan+UBSan with -Wall -Wextra -Werror. The policy is pure, so this needs
 * no Windows or SDL headers. The full renderer compiles the same header in rsx_d3d12_backend.c. */
#include "ps3recomp/libs/video/rsx_perf_policy.h"

#include <stdio.h>

static int g_checks, g_fails;

#define CHECK(c, ...)                                                \
    do {                                                             \
        g_checks++;                                                  \
        if (!(c)) {                                                  \
            g_fails++;                                               \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);     \
            fprintf(stderr, __VA_ARGS__);                            \
            fputc('\n', stderr);                                     \
        }                                                            \
    } while (0)

int main(void)
{
    enum { UWP = 1, DESKTOP = 0 };

    /* Default (no DES_PERF_DETAIL): UWP off, desktop on. */
    CHECK(rsx_perf_detail_wanted(NULL, UWP) == 0, "UWP, unset: per-draw timers off");
    CHECK(rsx_perf_detail_wanted(NULL, DESKTOP) == 1, "desktop, unset: per-draw timers on (unchanged profiling)");

    /* Explicit values override the default on both platforms. */
    CHECK(rsx_perf_detail_wanted("1", UWP) == 1, "UWP, DES_PERF_DETAIL=1: on (deep profiling)");
    CHECK(rsx_perf_detail_wanted("0", DESKTOP) == 0, "desktop, DES_PERF_DETAIL=0: off");
    CHECK(rsx_perf_detail_wanted("0", UWP) == 0, "UWP, DES_PERF_DETAIL=0: off");
    CHECK(rsx_perf_detail_wanted("1", DESKTOP) == 1, "desktop, DES_PERF_DETAIL=1: on");

    /* Edge inputs: "" is the same as unset; "00" is off (atoi reads 0); a number that starts with 1 is on. */
    CHECK(rsx_perf_detail_wanted("", UWP) == 0, "UWP, empty string: the UWP default (off)");
    CHECK(rsx_perf_detail_wanted("", DESKTOP) == 1, "desktop, empty string: the desktop default (on)");
    CHECK(rsx_perf_detail_wanted("00", UWP) == 0, "UWP, \"00\": off");
    CHECK(rsx_perf_detail_wanted("00", DESKTOP) == 0, "desktop, \"00\": off");
    CHECK(rsx_perf_detail_wanted("2", UWP) == 1, "UWP, \"2\": on (any nonzero value)");
    CHECK(rsx_perf_detail_wanted("10", DESKTOP) == 1, "desktop, \"10\": on");
    CHECK(rsx_perf_detail_wanted("x", UWP) == 0, "UWP, non-numeric \"x\": off (reads as 0, like PERF)");

    /* Determinism: the same input always gives the same answer. */
    int same = 1;
    for (int i = 0; i < 4; i++) same = same && rsx_perf_detail_wanted("1", UWP) == 1;
    CHECK(same, "repeated calls agree");

    printf("\nResults: %s (%d checks, %d failure(s))\n", g_fails ? "FAIL" : "OK", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
