/*
 * ps3recomp - PPU <-> SPU lock-line coherence
 *
 * See spu_coherency.h for what this is for. The state here is deliberately
 * plain: a bit per 128-byte line, a small table of the SPU contexts that have
 * ever reserved one, and the lock-line spinlock. Everything that WRITES it runs
 * with the lock-line lock held (the SPU's GETLLAR, the PPU's coherent store),
 * so the read-modify-write on a shared bitmap byte is serialized. Only
 * spu_coh_is_reserved reads without the lock, which is the entire point: it is
 * on every PPU store. The one other unlocked path is a GETLLAR that re-reserves
 * a marked line (spu_coh_reserve_fast); its ordering argument is there.
 */

#include <stdlib.h>
#include "spu_coherency.h"
#include "spu_coh_bitmap.h"

#include <stdint.h>
#include <stdio.h>
#include "ps3emu/log_first.h"
#include "../platform/win32_compat.h"   /* mac port: GetTickCount64 comes from the compat shim */

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * The lock-line lock
 *
 * Moved here from spu_channels.c, where it was a file-static and so could
 * serialize SPU against SPU but not SPU against PPU -- which left the PPU free
 * to write a line in the middle of a PUTLLC's compare-and-commit. Same
 * exclusion semantics, now shared. MSVC uses a bounded polite spin loop;
 * POSIX spins briefly and then parks on a mutex (see below).
 * ===========================================================================*/
#if defined(_MSC_VER)
#include <intrin.h>
#include <windows.h>   /* SwitchToThread */
static volatile long g_lockline = 0;
/* Test-and-test-and-set: spin on a plain read (no cache-line ping-pong) with a
 * pause, and yield after a long wait. The bare exchange loop let GH3's four
 * idle job-policy pollers saturate the line and delay every other SPU atomic
 * -- FMOD's mixer task among them, 25-40 ms at a time. */
volatile long long g_lockline_wait_ticks, g_lockline_acquires, g_lockline_contended;   /* SPU_JOB_STATS */
/* SPU_LOCK_SITES=<file>: acquisitions by caller (racy counts), written with the SPU_JOB_STATS line
 * in rip_sample.py's format ("<exe offset hex> <count>") so it can be symbolised offline. */
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
struct lockline_site { void* ra; long long n; };
static struct lockline_site s_ll_sites[4096];
static int s_ll_sites_on = -1;
void spu_lockline_sites_dump(void)
{
    const char* path = getenv("SPU_LOCK_SITES");
    if (!path) return;
    FILE* f = fopen(path, "w");
    if (!f) return;
    const uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    fprintf(f, "# tid 0 \"lockline sites\" cpu 0 base 0x%llx\n", (unsigned long long)base);
    for (int i = 0; i < 4096; i++)
        if (s_ll_sites[i].ra && s_ll_sites[i].n)
            fprintf(f, "%llx %lld\n", (unsigned long long)((uintptr_t)s_ll_sites[i].ra - base), s_ll_sites[i].n);
    fclose(f);
}
/* SPU_JOB_STATS, read on the first acquisition. The wait time and the contended count are read
 * only by that report (spu_workload.c), so the slow path takes QPC and does its two locked adds
 * only when it is on (fix 77). */
static int s_ll_stats = -1;
/* Contended acquisition, out of line so the uncontended path stays flag tests and one exchange
 * (fix 77). Spin, yield and retry are unchanged. */
static __declspec(noinline) void spu_lockline_lock_slow(void)
{
    unsigned spins = 0;
    LARGE_INTEGER a; a.QuadPart = 0;
    if (s_ll_stats) QueryPerformanceCounter(&a);
    do {
        do {
            _mm_pause();
            if (++spins >= 4096) { spins = 0; SwitchToThread(); }
        } while (g_lockline);
    } while (_InterlockedExchange(&g_lockline, 1));
    if (s_ll_stats) {
        LARGE_INTEGER b; QueryPerformanceCounter(&b);
        _InterlockedExchangeAdd64(&g_lockline_wait_ticks, b.QuadPart - a.QuadPart);
        _InterlockedIncrement64(&g_lockline_contended);
    }
}
void spu_lockline_lock(void)
{
    /* Statistics only, and only under SPU_JOB_STATS: a global counter written on
     * every acquisition is one more line every core keeps stealing (2.5 M/s in
     * Boletarian Palace; NOTES fix 36). */
    { if (s_ll_stats < 0) s_ll_stats = getenv("SPU_JOB_STATS") ? 1 : 0;
      if (s_ll_stats) g_lockline_acquires++; }
    if (s_ll_sites_on) {
        if (s_ll_sites_on < 0) s_ll_sites_on = getenv("SPU_LOCK_SITES") ? 1 : 0;
        if (s_ll_sites_on) {
            void* ra = _ReturnAddress();
            struct lockline_site* s = &s_ll_sites[((uintptr_t)ra >> 2) & 4095];
            s->ra = ra; s->n++;
        }
    }
    if (!_InterlockedExchange(&g_lockline, 1)) return;
    spu_lockline_lock_slow();
}
/* Round 63: release on x86 is a plain store (TSO); the xchg was a full barrier for nothing. Other targets keep the xchg. */
#if defined(_M_X64) || defined(_M_IX86)
#if defined(__clang__)
void spu_lockline_unlock(void) { __atomic_store_n(&g_lockline, 0, __ATOMIC_RELEASE); }
#else
void spu_lockline_unlock(void) { _ReadWriteBarrier(); g_lockline = 0; }
#endif
#else
void spu_lockline_unlock(void) { _InterlockedExchange(&g_lockline, 0); }
#endif
#elif defined(_WIN32)
/* Non-MSVC Windows keeps the plain spin, without a pthread dependency. */
#include <stdatomic.h>
static atomic_flag g_lockline = ATOMIC_FLAG_INIT;
void spu_lockline_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lockline, memory_order_acquire)) { } }
void spu_lockline_unlock(void) { atomic_flag_clear_explicit(&g_lockline, memory_order_release); }
#else
#include <pthread.h>
#include <time.h>
/* Every SPU reservation and every PPU coherent store takes this one lock, so
 * it is acquired very often and held very briefly (a line copy and a short
 * list walk). But its owner is an ordinary host thread: with more guest
 * threads than cores it can be preempted while holding the lock, and a bare
 * test-and-set loop then keeps every waiter spinning on a full core -- the
 * cores the owner needs to run again -- for the rest of its time slice.
 *
 * So: retry for up to 20 us, with exponentially spaced attempts so the
 * waiters do not keep pulling the lock's cache line away from its owner, and
 * then park on the mutex. A running owner releases well inside the spin; a
 * preempted one no longer costs the waiters their cores. The mutex keeps the
 * same non-recursive exclusion and acquire/release publication. */
static pthread_mutex_t g_lockline = PTHREAD_MUTEX_INITIALIZER;
static inline uint64_t spu_lockline_now_ns(void)
{
#if defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}
static inline void spu_lockline_relax(void)
{
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
void spu_lockline_lock(void)
{
    if (!pthread_mutex_trylock(&g_lockline)) return;
    const uint64_t give_up = spu_lockline_now_ns() + 20000u;
    for (unsigned backoff = 16;; backoff = backoff < 1024u ? backoff * 2u : backoff) {
        for (unsigned i = 0; i < backoff; ++i) spu_lockline_relax();
        if (!pthread_mutex_trylock(&g_lockline)) return;
        if (spu_lockline_now_ns() >= give_up) break;
    }
    if (pthread_mutex_lock(&g_lockline)) abort();
}
void spu_lockline_unlock(void) { if (pthread_mutex_unlock(&g_lockline)) abort(); }
#endif

/* ===========================================================================
 * The reserved-line bitmap
 *
 * One bit per 128-byte line over the whole 32-bit guest address space: 4 MiB of
 * zero-initialized BSS, of which only the pages around addresses an SPU has
 * actually reserved are ever touched. The reference implementation scopes its
 * bitmap to the one window a single title's SPURS structures live in; this
 * runtime hands out guest memory from several disjoint regions (the ELF image,
 * the sys_memory window at 0x40000000, the raw-SPU local-store windows), and a
 * line outside a hardcoded window would be silently non-coherent, which is the
 * failure this whole file exists to remove.
 * ===========================================================================*/
#define SPU_COH_LINES       (1u << (32 - SPU_COH_LINE_SHIFT))   /* 2^25 lines */
#define SPU_COH_BITMAP_SZ   (SPU_COH_LINES / 8)                 /* 4 MiB */

static unsigned char s_coh_bitmap[SPU_COH_BITMAP_SZ];

/* g_spu_coh_bits (spu_coh_bitmap.h) stays NULL until the first GETLLAR
 * anywhere. That keeps the PPU fast path off the bitmap entirely for a title
 * that runs no SPU code, and keeps every existing test that stores through
 * vm_write* paying one compare against a hot global. Written under the lock;
 * read unlocked, where a stale NULL costs at most one missed event on the very
 * first reservation of the run. */

/* Every live virtual context may retain a reservation between scheduling
 * quanta; physical SPU count is not a bound on this set. All access is under
 * the lock-line lock. Nodes are removed before their context's lifetime ends. */
typedef struct spu_coh_entry {
    spu_context* ctx;
    struct spu_coh_entry* next;
    int slot;                  /* 1 + held-line slot, 0 = none (fix 67) */
} spu_coh_entry;
static spu_coh_entry* s_coh_ctxs;

/* Held-line table (Demon's Souls NOTES fix 67). HighGraphics stores ~2 M times a second into lines
 * SPU kernels have reserved, and each store walked every listed context (~9), reading resv_valid /
 * resv_ea from cache lines their SPU threads write all the time -- a cross-core miss each -- to find
 * a holder 6% of the time. Each listed context now also publishes the line it may hold in one small
 * table: line|1, or 0. A store reads that table (after its seq_cst fence) and walks only on a match.
 *  - Publishing: the locked GETLLAR path writes the slot under the lock-line lock (every notifier
 *    holds it); the lock-free path (spu_coh_reserve_fast) writes it before its seq_cst fence, the
 *    same store-buffering argument as resv_valid below: a writer that reads 0 fenced first, so the
 *    holder's copy already has the write.
 *  - Clearing: only by the owning thread, after it dropped its own reservation (spu_coh_release),
 *    or under the lock when the context leaves the list. Notifiers never clear a slot (they could
 *    erase a fresh publication); a stale slot only costs a walk.
 *  - A listed context without a slot (more than SPU_COH_SLOTS) makes every store walk.
 * SPU_COH_HELD=0 = always walk, as before. */
#define SPU_COH_SLOTS 64
static volatile uint32_t s_coh_held[SPU_COH_SLOTS] __attribute__((aligned(64)));
static unsigned char s_coh_slot_used[SPU_COH_SLOTS];       /* under the lock */
static spu_context* s_coh_slot_ctx[SPU_COH_SLOTS];         /* under the lock: the slot's context */
static volatile int s_coh_nslot;                           /* high-water, under the lock */
static volatile int s_coh_unslotted;                       /* listed contexts with no slot */
static int s_coh_held_on = -1, s_coh_ppu_break = -1;
static unsigned long long s_coh_walks, s_coh_skips;        /* SPU_COH_STATS */

static SPU_NOINLINE_COLD void spu_coh_cfg_init(void)
{
    const char* e = getenv("SPU_COH_HELD");
    s_coh_held_on = !(e && *e == '0');
    s_coh_ppu_break = getenv("SPU_COH_PPU_BREAK") ? 1 : 0;
}
/* Round 63: both flags are set by the one cold init, so the hot callers test only s_coh_held_on. */
static inline void spu_coh_cfg(void)
{
    if (__builtin_expect(s_coh_held_on < 0, 0)) spu_coh_cfg_init();
}

#if defined(__AVX2__)
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
/* Round 63: 8 slots per compare. s_coh_held is 64-byte aligned with SPU_COH_SLOTS entries, so the loads at
 * i = 0, 8, ... are 32-byte aligned and stay inside the array. Lanes at or past n are masked off.
 * Returns the bit mask of matching lanes (bit b = slot i + b). */
static inline unsigned spu_coh_eq8(int i, int n, uint32_t want)
{
    const __m256i v = _mm256_load_si256((const __m256i*)(const void*)&s_coh_held[i]);
    const __m256i eq = _mm256_cmpeq_epi32(v, _mm256_set1_epi32((int)want));
    unsigned m = (unsigned)_mm256_movemask_ps(_mm256_castsi256_ps(eq));
    if (n - i < 8) m &= (1u << (n - i)) - 1u;
    return m;
}
static inline int spu_coh_lowbit(unsigned m)
{
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long b; _BitScanForward(&b, m); return (int)b;
#else
    return __builtin_ctz(m);
#endif
}
#endif

/* Could any listed context hold `line`? Called after the writer's fence. */
static int spu_coh_line_maybe_held(uint32_t line)
{
    spu_coh_cfg();
    if (!s_coh_held_on || __atomic_load_n(&s_coh_unslotted, __ATOMIC_RELAXED)) return 1;
    const uint32_t want = line | 1u;
    const int n = __atomic_load_n(&s_coh_nslot, __ATOMIC_RELAXED);
#if defined(__AVX2__)
    for (int i = 0; i < n; i += 8)
        if (spu_coh_eq8(i, n, want)) return 1;
#else
    for (int i = 0; i < n; i++)
        if (__atomic_load_n(&s_coh_held[i], __ATOMIC_RELAXED) == want) return 1;
#endif
    return 0;
}

/* The contexts to visit for a write to `line` (lock held, after the writer's fence): with every
 * listed context slotted, only those whose slot shows the line -- a context holding the line has
 * published it (see above) -- instead of the whole list. Returns -1 when the whole list must be
 * walked (table off, or unslotted contexts), else the count written to out[]. */
static int spu_coh_holders(uint32_t line, spu_context** out)
{
    spu_coh_cfg();
    if (!s_coh_held_on || __atomic_load_n(&s_coh_unslotted, __ATOMIC_RELAXED)) return -1;
    const uint32_t want = line | 1u;
    const int n = __atomic_load_n(&s_coh_nslot, __ATOMIC_RELAXED);
    int k = 0;
#if defined(__AVX2__)
    for (int i = 0; i < n; i += 8) {
        unsigned m = spu_coh_eq8(i, n, want);
        if (!m) continue;
        for (; m; m &= m - 1) {
            const int idx = i + spu_coh_lowbit(m);
            if (idx < n && s_coh_slot_ctx[idx]) out[k++] = s_coh_slot_ctx[idx];
        }
    }
#else
    for (int i = 0; i < n; i++)
        if (__atomic_load_n(&s_coh_held[i], __ATOMIC_RELAXED) == want && s_coh_slot_ctx[i])
            out[k++] = s_coh_slot_ctx[i];
#endif
    return k;
}

static void spu_coh_publish(spu_context* ctx, uint32_t ea)
{
    const int s = ctx->coh_slot;
    if (!s) return;
    const uint32_t v = (ea & ~127u) | 1u;
    if (__atomic_load_n(&s_coh_held[s - 1], __ATOMIC_RELAXED) != v)   /* keep the line shared when unchanged */
        __atomic_store_n(&s_coh_held[s - 1], v, __ATOMIC_RELAXED);
}

void spu_coh_release(spu_context* ctx)
{
    if (!ctx) return;
    const int s = ctx->coh_slot;
    if (s && __atomic_load_n(&s_coh_held[s - 1], __ATOMIC_RELAXED))
        __atomic_store_n(&s_coh_held[s - 1], 0, __ATOMIC_RELAXED);
}

/* Under the lock: give a newly listed context a slot (or count it as unslotted). */
static void spu_coh_slot_take(spu_coh_entry* entry, spu_context* ctx)
{
    entry->slot = 0;
    for (int i = 0; i < SPU_COH_SLOTS; i++) {
        if (s_coh_slot_used[i]) continue;
        s_coh_slot_used[i] = 1;
        s_coh_slot_ctx[i] = ctx;
        __atomic_store_n(&s_coh_held[i], 0, __ATOMIC_RELAXED);
        entry->slot = i + 1;
        if (i + 1 > s_coh_nslot) __atomic_store_n(&s_coh_nslot, i + 1, __ATOMIC_RELAXED);
        break;
    }
    if (!entry->slot) __atomic_add_fetch(&s_coh_unslotted, 1, __ATOMIC_RELAXED);
    ctx->coh_slot = entry->slot;
}

/* Under the lock: the entry leaves the list (its context may already be gone -- no ctx access). */
static void spu_coh_slot_drop(spu_coh_entry* entry)
{
    if (entry->slot) {
        __atomic_store_n(&s_coh_held[entry->slot - 1], 0, __ATOMIC_RELAXED);
        s_coh_slot_used[entry->slot - 1] = 0;
        s_coh_slot_ctx[entry->slot - 1] = NULL;
    } else {
        __atomic_sub_fetch(&s_coh_unslotted, 1, __ATOMIC_RELAXED);
    }
}
static spu_coh_watch* s_coh_watches;
/* fix 90: one bit per watched line hash, on a cache line of its own. Every
 * coherent store calls spu_coh_wake_watches, and walking the list there meant
 * a dependent load into each waiting task's stack (6 nodes at Latria 4-2, 1.7M
 * stores/s from HighGraphics alone), and the list head shares a cache line
 * with the lock-contention counters. A clear bit means no watch has the line.
 * Written by add/remove, read by the notifiers: all under the lock-line lock. */
static struct { uint64_t bits; char pad[56]; } __attribute__((aligned(64))) s_coh_watch_mask;
static inline uint64_t spu_coh_watch_bit(uint32_t line) { return 1ull << ((line >> 7) & 63); }


/* ppu_loader.cpp defines ppu_pgcls_mark_line strongly. Where the loader is not linked the weak default is used
 * and does nothing: the page table then keeps its conservative fill (every access out of line), which is correct.
 * COFF has no weak symbols, so there the same default is bound through /alternatename (the pattern used for
 * ppu_resv_break_line below). */
#if defined(_MSC_VER)
void ppu_pgcls_mark_line(uint32_t ea);
void ppu_pgcls_mark_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_pgcls_mark_line=ppu_pgcls_mark_line_absent")
#else
__attribute__((weak)) void ppu_pgcls_mark_line(uint32_t ea) { (void)ea; }
#endif

SPU_ALIGN64 unsigned long g_spu_lr_raise = 0;   /* Round 37: hot shared writer, own cache line */

void spu_coh_reserve(spu_context* ctx, uint32_t ea)
{
    /* Read before writing. The kernel reserves the same few lines over and
     * over, and a store of the same value still takes the cache line away
     * from every other core: each PPU store then missed on the pointer and on
     * the bitmap byte. */
    uint32_t line = ea >> SPU_COH_LINE_SHIFT;
    const unsigned char bit = (unsigned char)(1u << (line & 7));
    if (!(s_coh_bitmap[line >> 3] & bit)) {
        s_coh_bitmap[line >> 3] |= bit;
        ppu_pgcls_mark_line(ea);   /* the PPU page table: this page's stores now go out of line */
    }
    if (!g_spu_coh_bits)
        g_spu_coh_bits = s_coh_bitmap;

    if (!ctx) return;
    for (spu_coh_entry* entry = s_coh_ctxs; entry; entry = entry->next)
        if (entry->ctx == ctx) {
            /* The node is the slot's owner of record: a context re-initialised while listed
             * (spu_context_init memsets it -- a raw SPU's stop/restart) lost its copy of it. */
            ctx->coh_slot = entry->slot;
            if (entry->slot) s_coh_slot_ctx[entry->slot - 1] = ctx;
            __atomic_store_n(&ctx->coh_listed, 1, __ATOMIC_RELAXED);
            spu_coh_publish(ctx, ea);
            return;
        }
    spu_coh_entry* entry = (spu_coh_entry*)malloc(sizeof(*entry));
    if (!entry) {
        fprintf(stderr, "[spu-coh] cannot register reservation holder %p\n", (void*)ctx);
        fflush(stderr);
        abort(); /* A missed holder loses invalidation events, including ABA. */
    }
    entry->ctx = ctx;
    entry->next = s_coh_ctxs;
    spu_coh_slot_take(entry, ctx);
    s_coh_ctxs = entry;
    __atomic_store_n(&ctx->coh_listed, 1, __ATOMIC_RELAXED);
    spu_coh_publish(ctx, ea);
}

void spu_coh_watch_add(spu_coh_watch* watch, uint32_t ea,
                       void (*wake)(void*), void* opaque)
{
    /* Arming the existing bitmap makes PPU stores/CAS and MFC writes use
     * the same serialized commit/notify path as SPU reservations. */
    spu_coh_reserve(NULL, ea);
    watch->line = ea & ~127u;
    watch->wake = wake;
    watch->opaque = opaque;
    watch->next = s_coh_watches;
    s_coh_watches = watch;
    /* Round 56: the mask is read without the lock (spu_coh_line_needs_notify), so the store is a release. */
    __atomic_store_n(&s_coh_watch_mask.bits, __atomic_load_n(&s_coh_watch_mask.bits, __ATOMIC_RELAXED) | spu_coh_watch_bit(watch->line),
                     __ATOMIC_RELEASE);   /* fix 90 */
}

void spu_coh_watch_remove(spu_coh_watch* watch)
{
    for (spu_coh_watch** link = &s_coh_watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        watch->next = NULL;
        { uint64_t m = 0;   /* fix 90: rebuild from the watches left */
          for (spu_coh_watch* w = s_coh_watches; w; w = w->next) m |= spu_coh_watch_bit(w->line);
          __atomic_store_n(&s_coh_watch_mask.bits, m, __ATOMIC_RELEASE); }
        return;
    }
}

static void spu_coh_wake_watches(uint32_t line)
{
    if (!(__atomic_load_n(&s_coh_watch_mask.bits, __ATOMIC_ACQUIRE) & spu_coh_watch_bit(line))) return;   /* fix 90; Round 56: acquire, read unlocked */
    for (spu_coh_watch* w = s_coh_watches; w; w = w->next)
        if (w->line == line) w->wake(w->opaque);
}

/* Drop a context from the reserving set.
 *
 * There was no way to do this, and the contexts that most need it are
 * TRANSIENT: spu_run_lifted_job_abi runs each job on a STACK-LOCAL
 * spu_context, which registered itself here on its first reservation and then
 * returned. The entry outlived the object, so spu_coh_notify_write walked a
 * dangling pointer -- reading resv_valid, writing event_status and calling
 * spu_ch_wake on reclaimed stack. Undefined behaviour, and observable: Guitar
 * Hero III showed THREE live-looking contexts for one dispatch, stealing each
 * other`s reservations, with every PUTLLC failing "no reservation". */
void spu_coh_unregister(spu_context* ctx)
{
    if (!ctx) return;
    /* Under the lock-line lock, which every walker of s_coh_ctxs holds: a
     * notifier that loaded this pointer just before removal would
     * otherwise go on dereferencing it after the job returned and its stack
     * (or its whole async thread) was gone. GH3 at -O2 crashed that way in
     * spu_coh_notify_write, reading a freed thread stack. */
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link; link = &(*link)->next) {
        if ((*link)->ctx != ctx) continue;
        spu_coh_entry* entry = *link;
        *link = entry->next;
        spu_coh_slot_drop(entry);
        free(entry);
        break;
    }
    ctx->coh_slot = 0;
    __atomic_store_n(&ctx->coh_listed, 0, __ATOMIC_RELAXED);
    spu_lockline_unlock();
}

/* Drop every registered context that lies in [lo, hi) -- a host thread's
 * stack, called as that thread exits. A stack-local context still registered
 * then has leaked past its unregister; the next walker would read an unmapped
 * stack (GH3 at the end of a Havok task: spu_coh_notify_write faulting).
 * ponytail: safety net that also names the leak; find the path that skips
 * spu_coh_unregister if it keeps firing. */
void spu_coh_forget_range(uintptr_t lo, uintptr_t hi)
{
    spu_lockline_lock();
    for (spu_coh_entry** link = &s_coh_ctxs; *link;) {
        spu_coh_entry* entry = *link;
        uintptr_t c = (uintptr_t)entry->ctx;
        if (c >= lo && c < hi) {
            static int _n = 0;
            if (PS3_LOG_FIRST(_n, 16))
                fprintf(stderr, "[spu-coh] leaked ctx %p (img=%d) dropped at thread exit\n",
                        (void*)c, entry->ctx->image_id);
            *link = entry->next;
            spu_coh_slot_drop(entry);
            free(entry);
        } else {
            link = &entry->next;
        }
    }
    spu_lockline_unlock();
}

int spu_coh_is_reserved(uint32_t addr)
{
    return spu_coh_line_reserved(addr);
}

/* Round 37: does any SPU reservation fall in the 128-byte lines covering [a0, a1] (inclusive)? A notifier or a DMA
 * path asks this before it takes the lock-line lock or wakes a waiter: 0 means no line in the range is reserved,
 * so the locked walk has nothing to do. One bitmap pass (up to 8 lines per byte) instead of one test per line. */
int spu_coh_range_reserved(uint32_t a0, uint32_t a1)
{
    return spu_coh_range_bits(__atomic_load_n(&g_spu_coh_bits, __ATOMIC_RELAXED), a0, a1);
}

/* A DMA PUT is issued BY an SPU, and hardware does not take that SPU's own
 * reservation away for its own MFC write -- the MFC is part of the same SPE.
 * Our notify had no way to say "everyone but me", so an SPU that reserved a
 * line and then DMA'd a buffer overlapping it killed its own reservation and
 * its next PUTLLC could never succeed. Guitar Hero III's job policy module
 * livelocks exactly there: 16 million atomic ops on one line, every PUTLLC
 * failing for "no reservation", 600k of them self-inflicted.
 *
 * The PUTLLC path already guards this case by dropping its own reservation
 * before notifying; this gives the DMA path the same ability. */
/* ppu_loader.cpp, when linked. The loader is compiled per game, so the host,
 * the fixtures and any build without it have no PPU reservations to break.
 * POSIX: a weak no-op definition the loader's overrides (a weak undefined
 * reference is not enough: ld64 only lets those stay unresolved for dylib
 * symbols). link.exe/lld-link: the linker's own default (see ppu_gcm_pump in
 * ppu_loader.cpp). */
/* fix 88: lines a PPU thread has reserved (ppu_context.h, PPU_RESV_FILTER_WORDS). */
uint64_t g_ppu_resv_filter[1024];

#if defined(_MSC_VER)
void ppu_resv_break_line(uint32_t ea);
void ppu_resv_break_line_absent(uint32_t ea) { (void)ea; }
#pragma comment(linker, "/alternatename:ppu_resv_break_line=ppu_resv_break_line_absent")
#else
__attribute__((weak)) void ppu_resv_break_line(uint32_t ea) { (void)ea; }
#endif

/* Round 54 (TASK 3B): 1 once ppu_loader.cpp has confirmed that the ppu_recomp.h in this build marks g_ppu_resv_filter
 * (PPU_RESV_ADDR_T). Only then may a clear filter bit skip ppu_resv_break_line: the lifted lwarx/ldarx stores mark
 * through the injected operator=. Defined here once; ppu_loader.cpp declares it extern "C". */
int g_ppu_resv_filter_active = 0;

/* Round 54 (TASK 1): 1 once a waiter may be parked on a lockline generation slot (spu_channels.c). Only then does a
 * lockline write need to bump the slot. Defined here once; spu_channels.c declares it extern. */
int g_spu_llar_wait_active = 0;

/* Round 54 (TASK 3B): ppu_resv_break_line with the fix 88 filter read inline. Same hash as ppu_resv_filter_test
 * (ppu_context.h): a clear bit means no PPU thread has reserved this line, which is exactly what the loader's own
 * filter would conclude, so the cross-TU call is skipped. The bit is read with acquire, as the loader reads it. */
/* SPU_COH_BREAK_PPU is the call the fast path makes. The default is ppu_resv_break_line; the host test redefines it to
 * count calls (a second definition of the weak function in the same TU is not possible). Production is unchanged. */
#ifndef SPU_COH_BREAK_PPU
#define SPU_COH_BREAK_PPU(ea) ppu_resv_break_line(ea)
#endif

/* 1 when the fix 88 filter is armed and its bit for `ea` is clear: no PPU thread has reserved the line, so the
 * loader's own filter would return at once. 0 when the call must be made (filter off, or bit set). */
static inline __attribute__((always_inline)) int spu_coh_ppu_filter_clear(uint32_t ea)
{
    if (__atomic_load_n(&g_ppu_resv_filter_active, __ATOMIC_RELAXED) == 0) return 0;
    const uint32_t h = (ea >> 7) & (1024u * 64u - 1u);
    return !((__atomic_load_n(&g_ppu_resv_filter[h >> 6], __ATOMIC_ACQUIRE) >> (h & 63u)) & 1u);
}

static inline __attribute__((always_inline)) void spu_coh_break_ppu_fast(uint32_t ea)
{
    if (spu_coh_ppu_filter_clear(ea)) return;
    SPU_COH_BREAK_PPU(ea);
}

/* ===========================================================================
 * GETLLAR without the lock-line lock
 *
 * Every SPURS policy module polls its workload lines with GETLLAR, so taking
 * the one global lock for each poll serialized every SPU on a 128-byte copy.
 * A poll is almost always a context that already holds a node in s_coh_ctxs
 * re-reading a line that is already marked, and for that case the lock buys
 * nothing the reservation itself does not:
 *
 *   reader (spu_coh_reserve_fast + caller)    writer (any notifier caller)
 *     resv_valid = 0, resv_ea = ea,             store the new line data
 *     resv_valid = 1                            spu_coh_writer_fence()
 *     seq_cst fence                             load resv_valid / resv_ea
 *     copy the line                             if they cover the line:
 *                                                 LR, resv_valid = 0
 *
 * This is the store-buffering (Dekker) shape: with a seq_cst fence between the
 * store and the load on both sides, the two fences are ordered, so at least
 * one side sees the other. Either the reader's copy already holds the write
 * (an ordinary GETLLAR after the store), or the writer sees the reservation
 * and ends it -- the reader may then hold a stale or torn copy, but its
 * PUTLLC fails and it has SPU_EVENT_LR, exactly as for a write landing just
 * after a locked GETLLAR. A writer that loads stale resv_valid/resv_ea is one
 * whose fence came first, so the copy already holds its data; at worst it
 * ends the new reservation spuriously. What the reader gives up is a copy
 * atomic against a writer's multi-store critical section, but such a copy is
 * always followed by that writer's notify, so the reservation is ended.
 *
 * Two preconditions keep every writer of the line on that right-hand side:
 *  - the line is already marked. Marks are never cleared, so every store path
 *    that checks spu_coh_is_reserved takes the notifier for this line.
 *  - ctx is already in s_coh_ctxs (coh_listed). The node was linked under the
 *    lock by an earlier GETLLAR of this same thread, so any writer whose
 *    critical section could overlap this read walks past it.
 * Anything else takes the lock and spu_coh_reserve as before.
 *
 * Writers still hold the lock-line lock, so they stay serialized with each
 * other and with PUTLLC's compare-and-commit; only the reader stopped
 * waiting. resv_valid and resv_ea are accessed atomically on both sides of
 * the race; everything else about a reservation is still only touched by the
 * owning thread or under the lock.
 * ===========================================================================*/
static inline void spu_coh_writer_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

static inline int spu_coh_holds(const spu_context* c, uint32_t line)
{
    return __atomic_load_n(&c->resv_valid, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&c->resv_ea, __ATOMIC_RELAXED) & ~127u) == line;
}

int spu_coh_reserve_fast(spu_context* ctx, uint32_t ea)
{
    if (!ctx || !__atomic_load_n(&ctx->coh_listed, __ATOMIC_RELAXED) ||
        !spu_coh_is_reserved(ea))
        return 0;
    /* Retire any older reservation before retargeting it. The fence is what
     * the argument above rests on. */
    __atomic_store_n(&ctx->resv_valid, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_ea, ea, __ATOMIC_RELAXED);
    __atomic_store_n(&ctx->resv_valid, 1, __ATOMIC_RELAXED);
    spu_coh_publish(ctx, ea);   /* fix 67: before the fence, like resv_valid */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return 1;
}

void spu_coh_notify_write_except(uint32_t ea, const void* self)
{
    uint32_t line = ea & ~127u;
    spu_coh_break_ppu_fast(ea);
    spu_coh_writer_fence();
    spu_coh_wake_watches(line);
    spu_context* hs[SPU_COH_SLOTS];
    const int nh = spu_coh_holders(line, hs);   /* fix 67 */
    if (nh == 0) return;
    spu_coh_entry* entry = s_coh_ctxs; int hi = 0;
    for (;;) {
        spu_context* c;
        if (nh > 0) { if (hi >= nh) break; c = hs[hi++]; }
        else { if (!entry) break; c = entry->ctx; entry = entry->next; }
        if (!c || (const void*)c == self) continue;
        if (spu_coh_holds(c, line)) {
            /* fix 145: resv_valid = 0 before the locked OR, so it is visible before spu_ch_wake reads lr_waiting */
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            g_spu_lr_raise++;
            spu_ch_wake(c);
        }
    }
}

/* SPU_COH_STATS=1: every 5 s, the lines written under the lock-line lock
 * most often (every store to an SPU-reserved line comes through here),
 * how many contexts the walk below visits, and how many held the line.
 * Out of line so the notifier keeps a small frame (fix 77); the caller
 * holds the lock-line lock, so plain counters are safe. */
static int s_coh_stats = -1;
/* fix 111: would a commit to `line` have anyone to tell? A listed context whose slot shows the line
 * (or any context, while some are unslotted or SPU_COH_HELD=0), or a WAIT_SIGNAL watch on it. Read
 * without the lock: the light PUTLLC in spu_channels.c asks after its compare, and a holder that
 * publishes later took its copy later, so it is ordered after that commit anyway. */
int spu_coh_line_needs_notify(uint32_t line)
{
    line &= ~127u;
    if (s_coh_stats < 0) s_coh_stats = getenv("SPU_COH_STATS") ? 1 : 0;
    return s_coh_stats || spu_coh_line_maybe_held(line) ||   /* SPU_COH_STATS counts every commit */
           (__atomic_load_n(&s_coh_watch_mask.bits, __ATOMIC_ACQUIRE) & spu_coh_watch_bit(line)) != 0;
}

/* fix 111: end the PPU reservations on `ea`'s line, as a commit's notify does (for spu_channels.c,
 * which then needs no declaration of the weak ppu_resv_break_line of its own). */
void spu_coh_break_ppu_line(uint32_t ea) { spu_coh_break_ppu_fast(ea); }
static SPU_NOINLINE_COLD void spu_coh_stats_note(uint32_t line)
{
    static uint32_t key[1024]; static uint64_t cnt[1024], calls, walked, held, t0;
    uint32_t h = (line >> 7) * 2654435761u >> 22;
    for (int p = 0; p < 1024; p++, h = (h + 1) & 1023)
        if (key[h] == line || !cnt[h]) { key[h] = line; cnt[h]++; break; }
    calls++;
    for (spu_coh_entry* e = s_coh_ctxs; e; e = e->next) {
        walked++; if (e->ctx && spu_coh_holds(e->ctx, line)) held++; }
    const uint64_t now = GetTickCount64();
    if (!t0) t0 = now;
    if (now - t0 >= 5000) {
        const double s = (now - t0) / 1000.0;
        fprintf(stderr, "[coh] %.0f notified stores/s, %.1f contexts walked each, %.2f held; "
                "held-table: %llu walks, %llu skipped (fix 67)\n",
                calls / s, calls ? (double)walked / calls : 0.0, calls ? (double)held / calls : 0.0,
                s_coh_walks, s_coh_skips);
        s_coh_walks = s_coh_skips = 0;
        for (int t = 0; t < 8; t++) {
            int b = -1;
            for (int i = 0; i < 1024; i++) if (cnt[i] && (b < 0 || cnt[i] > cnt[b])) b = i;
            if (b < 0) break;
            fprintf(stderr, "[coh]   line 0x%08X %.0f/s\n", key[b], cnt[b] / s);
            cnt[b] = 0;
        }
        memset(cnt, 0, sizeof cnt); memset(key, 0, sizeof key);
        calls = walked = held = 0; t0 = now;
    }
}

/* from_ppu: a plain PPU store (spu_coh_notify_write_ppu). A parameter rather than a global set
 * around the call, so the notifier touches no shared flag (fix 77). */
void spu_llar_gen_bump(uint32_t ea);   /* spu_channels.c: Round 33 WAIT relief generation slot */
extern int g_spu_llar_wait_active;     /* defined above; set by spu_channels.c before any waiter parks */

static inline __attribute__((always_inline)) void spu_coh_notify_write_impl(uint32_t ea, int from_ppu)
{
    uint32_t line = ea & ~127u;
    if (s_coh_stats < 0) s_coh_stats = getenv("SPU_COH_STATS") ? 1 : 0;
    if (s_coh_stats) spu_coh_stats_note(line);
    if (!from_ppu || s_coh_ppu_break) spu_coh_break_ppu_fast(ea);   /* fix 67: not for PPU plain stores */
    spu_coh_writer_fence();
    spu_coh_wake_watches(line);
    spu_context* hs[SPU_COH_SLOTS];
    const int nh = spu_coh_holders(line, hs);   /* fix 67 */
    /* Round 33: every lockline write bumps its generation slot (after the store and the writer fence above), so a
     * GETLLAR parked on the line wakes at once. Before the holder early-out: a line nobody holds still wakes waiters. */
    /* Round 54 (TASK 1): the bump is only needed while a waiter may be parked. The waiter sets the flag before its own
     * re-check (spu_channels.c, spu_llar_gen_wait), with a seq_cst fence between the set and the re-check, and this
     * load follows the writer fence above: either the writer sees the flag, or the waiter's re-check sees the write. */
    if (__builtin_expect(__atomic_load_n(&g_spu_llar_wait_active, __ATOMIC_RELAXED) != 0, 0)) spu_llar_gen_bump(ea);
    if (nh == 0) { if (s_coh_stats) s_coh_skips++; return; }   /* fix 77: read only by the stats line */
    if (s_coh_stats) s_coh_walks++;
    spu_coh_entry* entry = s_coh_ctxs; int hi = 0;
    for (;;) {
        spu_context* c;
        if (nh > 0) { if (hi >= nh) break; c = hs[hi++]; }
        else { if (!entry) break; c = entry->ctx; entry = entry->next; }
        if (!c) continue;
        if (spu_coh_holds(c, line)) {
            /* fix 145: resv_valid = 0 before the locked OR, so it is visible before spu_ch_wake reads lr_waiting */
            __atomic_store_n(&c->resv_valid, 0, __ATOMIC_RELAXED);   /* reservation lost, PUTLLC must fail */
            SPU_EVENT_SET(c, SPU_EVENT_LR);
            /* SPU_PUTLLC_WHY=1: name the agent that killed it. A PUTLLC that
             * always fails for "no reservation" is useless without knowing who
             * took it away -- a peer SPU, or the PPU committing to the line. */
            { static int s_w = -1;
              if (s_w < 0) s_w = getenv("SPU_PUTLLC_WHY") ? 1 : 0;
              if (s_w) { static unsigned long long n;
                  if ((++n % 200000) == 1)
                      fprintf(stderr, "[resv-lost] %llu: line 0x%08X taken from img=%d ctx=%p\n",
                              n, line, c->image_id, (void*)c); } }
            g_spu_lr_raise++;
            /* The event_status store has to be visible before the wake. The
             * waiter re-polls its predicate on a timeout as well, so a
             * straggling store costs latency and not the wakeup itself. */
            spu_ch_wake(c);
        }
    }
}

void spu_coh_notify_write(uint32_t ea)
{
    spu_coh_notify_write_impl(ea, 0);
}

void spu_coh_notify_write_ppu(uint32_t ea)
{
    spu_coh_cfg();
    spu_coh_notify_write_impl(ea, 1);
}

#ifdef __cplusplus
}
#endif
