/* One lock for SDL calls made from more than one host thread.
 *
 * On Linux the Vulkan window's events are pumped by the vblank ticker thread
 * (SDL_PollEvent), while cellPadInit / cellAudioInit run on a guest PPU thread
 * and call SDL_InitSubSystem, which SDL does not make thread-safe: the two met
 * once as heap corruption ("malloc(): unaligned tcache chunk detected") inside
 * cellPadInit at boot. Every such SDL call is made under this lock. Windows
 * pumps Win32 messages and macOS pumps on the main queue, so neither runs SDL
 * on two threads; there it is a no-op.
 *
 * Recursive, and taken last: nothing is locked while it is held, so it cannot
 * order against cellPad's pad_lock (always taken before it). */
#ifndef PS3_SDL_LOCK_H
#define PS3_SDL_LOCK_H
#if defined(__linux__)
#include <pthread.h>
__attribute__((weak)) pthread_mutex_t g_ps3_sdl_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static inline void ps3_sdl_lock(void)   { pthread_mutex_lock(&g_ps3_sdl_mutex); }
static inline void ps3_sdl_unlock(void) { pthread_mutex_unlock(&g_ps3_sdl_mutex); }
#else
static inline void ps3_sdl_lock(void)   {}
static inline void ps3_sdl_unlock(void) {}
#endif
#endif
