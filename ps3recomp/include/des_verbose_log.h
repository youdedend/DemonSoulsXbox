/* Opt-in verbose logging (DES_VERBOSE_LOG=1). Off by default.
 *
 * Per-event lines ([fs], [spu], [spu_workload], [cellSpurs], [D3D12] draw_arrays) go through these
 * macros, so a normal run does not print them. Failures, errors and warnings are not gated. The
 * env var is read once per process. Keep the summary tags ([PERF], [GUEST-PROF], [RTHREAD],
 * [VCACHE], [SPU-PROF], [SYNTH2-PROF], [STALL]) on plain fprintf/printf: they are not gated. */
#ifndef PS3RECOMP_DES_VERBOSE_LOG_H
#define PS3RECOMP_DES_VERBOSE_LOG_H

#include <stdio.h>
#include <stdlib.h>

static inline int des_verbose_log(void)
{
    static int v = -1;
    if (v < 0) {
        const char* e = getenv("DES_VERBOSE_LOG");
        v = (e && e[0] == '1') ? 1 : 0;
    }
    return v;
}

/* DES_VLOG(fmt, ...) -> fprintf(stderr, ...) when DES_VERBOSE_LOG=1.
 * DES_VLOGP(fmt, ...) -> printf(...) when DES_VERBOSE_LOG=1. */
#define DES_VLOG(...)  do { if (des_verbose_log()) fprintf(stderr, __VA_ARGS__); } while (0)
#define DES_VLOGP(...) do { if (des_verbose_log()) printf(__VA_ARGS__); } while (0)

#endif
