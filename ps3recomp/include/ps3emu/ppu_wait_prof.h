/* [PPU-PROF] guest PPU wait accounting. Default on under PS3RECOMP_UWP, off on desktop; DES_PPU_PROF=1 forces on, DES_PPU_PROF=0 opts out. Diagnostic only: no guest-visible
 * behaviour changes. Each wait point wraps its existing body:
 *     PpuWaitTok k = ppu_wait_begin();  body;  ppu_wait_end(k, PPUW_*);
 * Only the OUTERMOST wait on a thread is recorded (depth is thread-local), so a pump that runs
 * inside a semaphore wait is counted once, under the semaphore. Disabled: one load and a branch. */
#ifndef PS3EMU_PPU_WAIT_PROF_H
#define PS3EMU_PPU_WAIT_PROF_H

#include <stdint.h>
#include "ps3emu/ppu_sync_prof.h"   /* PSP_* kinds for ppu_wait_end_sync */

#ifdef __cplusplus
extern "C" {
#endif

enum { PPUW_USLEEP = 0, PPUW_FLIP, PPUW_EVQ, PPUW_SYNC, PPUW_SPURS, PPUW_PUMP, PPUW_N };

extern int ppu_wait_prof_on;                        /* set once, by ppu_thread_register_main */
extern unsigned (*ppu_wait_prof_frames_fn)(void);   /* guest flip count (frames for per-frame ms) */

unsigned long long ps3_qpc_us(void);                /* cellGcmSys.c: QPC microseconds */

typedef struct { unsigned long long t0; int outer; int on; } PpuWaitTok;
void ppu_wait_begin_slow(PpuWaitTok* k);
void ppu_wait_end_slow(PpuWaitTok k, int kind);
void ppu_wait_end_sync_slow(PpuWaitTok k, uint32_t sub, uint32_t obj); /* PPUW_SYNC + the [PPU-SYNC] breakdown */
void ppu_wait_prof_init_main(void);                 /* sys_ppu_thread.c: boot thread, DES_PPU_PROF=1 */
void ppu_wait_prof_set_role(const char* guest_name); /* guest thread entry: tags "HighGraphics" for its own [PPU-PROF] line */

static inline PpuWaitTok ppu_wait_begin(void)
{
    PpuWaitTok k = {0, 0, 0};
    if (ppu_wait_prof_on) ppu_wait_begin_slow(&k);
    return k;
}
static inline void ppu_wait_end(PpuWaitTok k, int kind)
{
    if (k.on) ppu_wait_end_slow(k, kind);
}
/* A PPUW_SYNC wait that also names its primitive and object for [PPU-SYNC]. sub is a PSP_* kind from
 * ps3emu/ppu_sync_prof.h (PSP_MTX, PSP_CND, PSP_SEM, PSP_OTHER); obj is the guest object id. Same single branch
 * when the profiler is off. */
static inline void ppu_wait_end_sync(PpuWaitTok k, uint32_t sub, uint32_t obj)
{
    if (k.on) ppu_wait_end_sync_slow(k, sub, obj);
}

#ifdef __cplusplus
}
#endif
#endif
