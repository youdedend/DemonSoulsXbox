/*
 * [SPU-PROF] -- CPU% of every SPU worker host thread, printed once per 5 s.
 *
 * A worker registers once when it starts (spu_prof_register) and unregisters on exit.
 * Registration is the only cost on its path: a slot is claimed with an interlocked
 * compare-exchange into a fixed table, nothing is allocated, and the worker never
 * takes a lock or reads a clock for the profile. The reporter is a single thread
 * that wakes every 5 s, snapshots GetThreadTimes() for each live slot, and prints
 * one line. A pooled worker re-labels its slot with spu_prof_set_image() when it
 * picks up a job for a different SPU image.
 *
 * Only active on Windows; elsewhere every call compiles to nothing. Printed to
 * stderr unless SPU_PROF=0 (the reporter thread is then never started).
 */
#ifndef PS3EMU_SPU_THREAD_PROF_H
#define PS3EMU_SPU_THREAD_PROF_H

#ifdef _WIN32
#include <windows.h>

#define SPU_PROF_SLOTS 64

int  spu_prof_register(const char* role, int image_id);   /* returns slot or -1 */
void spu_prof_set_image(int slot, int image_id);
void spu_prof_unregister(int slot);
void spu_prof_start_reporter(void);                       /* idempotent */

#else
#define spu_prof_register(role, image_id) (-1)
#define spu_prof_set_image(slot, image_id) ((void)0)
#define spu_prof_unregister(slot) ((void)0)
#define spu_prof_start_reporter() ((void)0)
#endif

#endif
