/* Bounded 1-frame-in-flight producer/consumer pipe for the RSX render thread.
 *
 * Producer (FIFO / frame_clock thread): records frame K into bank (K & 1), then
 * rp_submit(K) hands it to the consumer. Consumer (render thread): runs jobs in
 * sequence order, job K on bank (K & 1). Only one job is ever executing.
 *
 * Invariants (checked by rp_acquire, and stressed by render_thread_harness.c):
 *   I1  rp_submit(K) returns only after job K-1 is complete (done >= K-1).
 *   I2  rp_acquire(K) (called before recording K into bank K&1) requires
 *       done >= K-2, so bank K&1 was last used by a job that has finished.
 *   I3  jobs run in order, each exactly once; published == done after drain.
 *
 * Timeline (two banks; B(K) = K & 1):
 *
 *   producer: rec K [B(K)] | submit K | rec K+1 [B(K+1)] | submit K+1 (waits for K) | ...
 *   consumer:                run K [B(K)]  .......        | run K+1 [B(K+1)]
 *
 *   rec K+1 overlaps run K. Before rec K+1 the producer checks I2: job K-1
 *   (last user of B(K+1)) is complete, because submit K waited for it (I1).
 *   So a bank is never written while the consumer still reads it.
 *
 * The consumer's run() must not return until the GPU has finished the frame's
 * uploads before the producer reuses that bank; that GPU-side fence lives in
 * the backend (wait_for_gpu) and is owned by the job, not by this file.
 *
 * DES_RENDER_THREAD=0 is the synchronous path: rp_submit runs the job inline.
 */
#ifndef PS3RECOMP_RSX_RENDER_PIPE_H
#define PS3RECOMP_RSX_RENDER_PIPE_H

#include <stdint.h>
#include <stdlib.h>   /* getenv: DES_RENDER_PRIO */
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

typedef void (*rp_run_fn)(void* ctx, unsigned bank, uint64_t seq);

typedef struct RenderPipe {
#ifdef _WIN32
    CRITICAL_SECTION  mu;
    CONDITION_VARIABLE cv_job, cv_done;
    HANDLE            th;
#else
    pthread_mutex_t   mu;
    pthread_cond_t    cv_job, cv_done;
    pthread_t         th;
#endif
    int               threaded;      /* 0 = synchronous: run inline in rp_submit */
    int               started;
    int               quit;
    uint64_t          published;     /* last submitted sequence number */
    uint64_t          done;          /* last completed sequence number */
    rp_run_fn         run;
    void*             ctx;
    /* telemetry, guarded by mu; [RTHREAD] reads and resets these per window */
    uint64_t          submit_wait_ns;
    uint64_t          busy_ns;
    uint64_t          jobs;
    uint64_t          acquire_violations;
    /* harness-only negative control: skip the I1 wait. The backend never sets it. */
    int               test_skip_wait;
} RenderPipe;

static inline uint64_t rp_now_ns(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static inline void rp_lock(RenderPipe* p)
{
#ifdef _WIN32
    EnterCriticalSection(&p->mu);
#else
    pthread_mutex_lock(&p->mu);
#endif
}
static inline void rp_unlock(RenderPipe* p)
{
#ifdef _WIN32
    LeaveCriticalSection(&p->mu);
#else
    pthread_mutex_unlock(&p->mu);
#endif
}
/* cv: 0 = job ready (consumer waits), 1 = done advanced (producer waits) */
static inline void rp_wait(RenderPipe* p, int cv)
{
#ifdef _WIN32
    SleepConditionVariableCS(cv ? &p->cv_done : &p->cv_job, &p->mu, INFINITE);
#else
    pthread_cond_wait(cv ? &p->cv_done : &p->cv_job, &p->mu);
#endif
}
static inline void rp_notify(RenderPipe* p, int cv)
{
#ifdef _WIN32
    WakeAllConditionVariable(cv ? &p->cv_done : &p->cv_job);
#else
    pthread_cond_broadcast(cv ? &p->cv_done : &p->cv_job);
#endif
}

/* Consumer: run jobs in order until quit and nothing is left. */
static inline void rp_consumer_loop(RenderPipe* p)
{
    for (;;) {
        rp_lock(p);
        while (!p->quit && p->done >= p->published) rp_wait(p, 0);
        if (p->quit && p->done >= p->published) { rp_unlock(p); return; }
        const uint64_t seq = p->done + 1;
        rp_unlock(p);
        const uint64_t t0 = rp_now_ns();
        p->run(p->ctx, (unsigned)(seq & 1u), seq);
        const uint64_t dt = rp_now_ns() - t0;
        rp_lock(p);
        p->done = seq;
        p->busy_ns += dt;
        p->jobs++;
        rp_notify(p, 1);
        rp_unlock(p);
    }
}

#ifdef _WIN32
static DWORD WINAPI rp_thread_entry(LPVOID arg) { rp_consumer_loop((RenderPipe*)arg); return 0; }
#else
static void* rp_thread_entry(void* arg) { rp_consumer_loop((RenderPipe*)arg); return NULL; }
#endif

/* DES_RENDER_PRIO policy (pure, so the host tests can check it): 1 unless the variable is exactly "0". */
static inline int rp_render_prio_wanted(const char* env)
{
    return !(env && env[0] == '0' && env[1] == '\0');
}

/* threaded=0 gives the synchronous path (no thread, rp_submit runs inline). */
static inline int rp_init(RenderPipe* p, int threaded, rp_run_fn run, void* ctx)
{
    memset(p, 0, sizeof *p);
    p->threaded = threaded ? 1 : 0;
    p->run = run; p->ctx = ctx;
#ifdef _WIN32
    InitializeCriticalSection(&p->mu);
    InitializeConditionVariable(&p->cv_job);
    InitializeConditionVariable(&p->cv_done);
#else
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv_job, NULL);
    pthread_cond_init(&p->cv_done, NULL);
#endif
    if (!p->threaded) { p->started = 1; return 1; }
#ifdef _WIN32
    p->th = CreateThread(NULL, 1u << 20, rp_thread_entry, p, 0, NULL);
    if (!p->th) return 0;
#if defined(PS3RECOMP_UWP)
    /* Xbox only: render_frame runs 6-7 ms a frame in the heaviest scenes, so the render thread goes one step up,
     * as gcm_pump_thread does. Zero inversion risk: rp_consumer_loop waits only on cv_job, never on an SPU ticket
     * lock or in a spin, and runs each job with the mutex released. DES_RENDER_PRIO=0 keeps NORMAL. */
    if (rp_render_prio_wanted(getenv("DES_RENDER_PRIO")))
        SetThreadPriority(p->th, THREAD_PRIORITY_ABOVE_NORMAL);
#endif
#else
    if (pthread_create(&p->th, NULL, rp_thread_entry, p) != 0) return 0;
#endif
    p->started = 1;
    return 1;
}

/* Producer: block until no more than one job is in flight (I1), then publish
 * job seq (must be published+1). Returns 0 on a sequencing error. */
static inline int rp_submit(RenderPipe* p, uint64_t seq)
{
    rp_lock(p);
    if (seq != p->published + 1) { rp_unlock(p); return 0; }
    if (!p->threaded) {
        rp_unlock(p);
        p->run(p->ctx, (unsigned)(seq & 1u), seq);
        rp_lock(p);
        p->published = seq; p->done = seq; p->jobs++;
        rp_unlock(p);
        return 1;
    }
    const uint64_t t0 = rp_now_ns();
    while (!p->test_skip_wait && p->done + 1 < seq) rp_wait(p, 1);   /* I1 */
    p->submit_wait_ns += rp_now_ns() - t0;
    p->published = seq;
    rp_notify(p, 0);
    rp_unlock(p);
    return 1;
}

/* Producer, before recording frame seq into bank seq&1 (I2). Returns 0 on violation. */
static inline int rp_acquire(RenderPipe* p, uint64_t seq)
{
    rp_lock(p);
    int ok = (p->done + 2 >= seq);
    if (!ok) p->acquire_violations++;
    rp_unlock(p);
    return ok;
}

/* Producer: block until every published job is complete (flip-hold is not a drain;
 * it is simply not calling rp_submit). Used before arena wraps, vp_vs eviction,
 * legacy vb reuse, device reset, RSX_CAP, RTT_SAVERT and shutdown. */
static inline void rp_drain(RenderPipe* p)
{
    rp_lock(p);
    while (p->done < p->published) rp_wait(p, 1);
    rp_unlock(p);
}

/* Telemetry for the [RTHREAD] line: read and reset under the lock. */
static inline void rp_take_stats(RenderPipe* p, uint64_t* submit_wait_ns, uint64_t* busy_ns, uint64_t* jobs)
{
    rp_lock(p);
    *submit_wait_ns = p->submit_wait_ns; *busy_ns = p->busy_ns; *jobs = p->jobs;
    p->submit_wait_ns = 0; p->busy_ns = 0; p->jobs = 0;
    rp_unlock(p);
}

/* Drain, stop and join. Safe to call on a synchronous pipe. */
static inline void rp_shutdown(RenderPipe* p)
{
    if (!p->started) return;
    rp_drain(p);
    if (p->threaded) {
        rp_lock(p);
        p->quit = 1;
        rp_notify(p, 0);
        rp_unlock(p);
#ifdef _WIN32
        WaitForSingleObject(p->th, INFINITE);
        CloseHandle(p->th);
#else
        pthread_join(p->th, NULL);
#endif
    }
    p->started = 0;
#ifdef _WIN32
    DeleteCriticalSection(&p->mu);
#else
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv_job);
    pthread_cond_destroy(&p->cv_done);
#endif
}

#endif
