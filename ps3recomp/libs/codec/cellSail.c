/*
 * ps3recomp - cellSail HLE implementation
 *
 * The SDK's movie player. A title creates a player with a memory allocator and
 * two adapters (graphics: hands out decoded frames in buffers the title
 * allocates; sound: hands out PCM the title mixes), opens a stream through a
 * descriptor, and from then on everything is asynchronous: the player reports
 * each step through the title's event callback, and the title pulls frames and
 * samples from the adapters.
 *
 * PAMF movies (MPEG-2 video + LPCM, what Demon's Souls ships) really play
 * (Demon's Souls NOTES fix 71): sail_engine.c demuxes and decodes them on host
 * threads, and the adapter calls below hand the results over on the title's own
 * threads. Anything else -- another container, no allocator -- keeps the old
 * behaviour of a stream that opens and ends at once, which other titles depend
 * on (Midway's logo AVIs wait for exactly that). A PAMF with no MPEG-2 decoder
 * on this machine reports an error, and the title skips that movie.
 *
 * Switches: PS3_NO_SAIL=1 (player creation fails: the title skips its movies),
 * PS3_SAIL_DECODER=none (act as if there were no decoder: PAMF movies skipped),
 * PS3_SAIL_SKIP=<substr,...> (those movies report an error and are skipped),
 * PS3_SAIL_FORCE=<host .pam> (play this file for any movie -- tests),
 * PS3_SAIL_PCM=f32|s16 (sample format handed to the title; f32 = SDK LPCM float),
 * PS3_SAIL_AV_MS=<n> (shift video n ms later against the audio),
 * PS3_SAIL_LOG=1 (every call, plus a line a second while playing).
 */

#include "ps3emu/guest_call.h"
#include "cellSail.h"
#include "cellPamf.h"
#include "sail_engine.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_read32 / vm_write32 */
#include "../../runtime/syscalls/sys_fs.h"  /* sys_fs_translate_path */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>   /* getenv -- Clang errors on the implicit declaration MSVC allows */
#include "../guest_struct.h"   /* GUEST_EA, guest_struct_load/store */
#ifdef _WIN32
#include <windows.h>
#else
#include "../../runtime/platform/win32_compat.h"   /* the lock, the clock and the future wait below */
#endif

/* ppu_loader.cpp: run a guest function (by OPD) on this thread and return r3. */
extern uint64_t ppu_guest_call(uint32_t opd_addr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7);

/* ppu_fs.cpp: the cellFs layer's host root, and its PS3_GAME fallback. Movies
 * are opened the way the title's own cellFsOpen would find them. */
extern const char* ppu_vfs_root;
extern void ps3_vfs_ps3game_fallback(char* path, size_t cap);

static void sail_host_path(const char* guest, char* out, size_t cap)
{
    static const char* const mounts[] = { "/dev_bdvd/", "/app_home/" };
    const char* rel = NULL;
    for (size_t i = 0; i < sizeof mounts / sizeof mounts[0]; i++)
        if (!strncmp(guest, mounts[i], strlen(mounts[i]))) { rel = guest + strlen(mounts[i]); break; }
    if (rel && ppu_vfs_root) {
        snprintf(out, cap, "%s/%s", ppu_vfs_root, rel);
        for (char* q = out; *q; q++) if (*q == '\\') *q = '/';
        ps3_vfs_ps3game_fallback(out, cap);
        FILE* f = fopen(out, "rb");
        if (f) { fclose(f); return; }
    }
    sys_fs_translate_path(guest, out, (int)cap);   /* /dev_hdd0 etc. */
}

/* SDK return codes these paths use (cellSail.h's names predate them and differ). */
#define SAIL_ERR_INVALID_STATE  0x80610702u
#define SAIL_ERR_EMPTY          0x80610705u
#define SAIL_ERR_UNSUPPORTED    0x80610703u

static int sail_log_on(void)
{
    static int on = -1;
    if (on < 0) on = getenv("PS3_SAIL_LOG") ? 1 : 0;
    return on;
}
#define SAIL_LOG(...) do { if (sail_log_on()) { fprintf(stderr, __VA_ARGS__); } } while (0)

/* One lock for all of it: calls arrive on the title's main, render and sound
 * threads. A CRITICAL_SECTION is recursive, which matters because emitting an
 * event runs the title's handler, and a handler may call back in (FutureSet). */
#if 1   /* every host: win32_compat.h gives POSIX the same calls (the movie engine is threaded there too) */
static CRITICAL_SECTION s_lk;
static CONDITION_VARIABLE s_future_cv;
static INIT_ONCE s_lk_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK sail_lk_init(PINIT_ONCE o, PVOID p, PVOID* c)
{ (void)o; (void)p; (void)c; InitializeCriticalSection(&s_lk); InitializeConditionVariable(&s_future_cv); return TRUE; }
static void sail_lock(void)   { InitOnceExecuteOnce(&s_lk_once, sail_lk_init, NULL, NULL); EnterCriticalSection(&s_lk); }
static void sail_unlock(void) { LeaveCriticalSection(&s_lk); }
static uint64_t sail_now_us(void)
{
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000ull + (uint64_t)(c.QuadPart % f.QuadPart) * 1000000ull / (uint64_t)f.QuadPart;
}
#else
static void sail_lock(void) {}
static void sail_unlock(void) {}
static uint64_t sail_now_us(void) { return 0; }
#endif

/* Internal state */

static int s_initialized = 0;

typedef struct {
    int in_use;
    s32 state;
    CellSailPlayerCallback callback;
    void* callbackArg;
} SailPlayer;

static SailPlayer s_players[CELL_SAIL_PLAYER_MAX];

/* Players registered by cellSailPlayerInitialize2, keyed by the guest struct EA
 * the title passed as `pSelf`. Declared here because the adapter setters below
 * need it -- they take that same pointer, not an index into s_players[]. */
typedef struct {
    u32 self_ea, allocator_ea, callback_ea, arg_ea;
    int in_use;
    int state;                     /* this file's CELL_SAIL_PLAYER_STATE_* (legacy) */
    int sstate;                    /* the SDK state last reported (SAIL_ST_*) */
    u32 alloc_opd, free_opd, alloc_arg;   /* the title's CellSailMemAllocator */
    u32 snd_ea, gfx_ea;            /* adapters set on the player */
    u32 desc_ea;                   /* the descriptor added */
    u32 release_delay;
    int muted, paused, repeat;
    /* playback (fix 71) */
    sail_engine* eng;
    u32 session;
    int running, eos_sent, video_open, audio_open, started_once;
    int pamf_stream;               /* opened through the PAMF path (incl. its ERROR branch) */
    uint64_t t0_us, paused_at_us;  /* clock: start_pts + (now - t0) */
    int64_t start_pts;
    u32 fb_arr_ea, fb[8]; int nfb, fb_next; u32 vtag, gpu_tag;
    u32 last_buf; int64_t last_pts; unsigned repeats;  /* the frame handed out last (0 = none yet) */
    u32 pcm_ea, pcm_slot_bytes; int pcm_slots, pcm_next; u32 atag; int pcm_ch, pcm_alloc_ch;
    int16_t* pcm_tmp;
    unsigned snd_pulls, snd_real;   /* PS3_SAIL_LOG: sound GetFrame calls / sample frames of movie audio */
    u32 vfmt_ea, afmt_ea;
    uint64_t log_us;
} SailPlayer2;
static SailPlayer2 s_sail_players[CELL_SAIL_PLAYER_MAX];

/* A CellSailPlayer is a GUEST POINTER, not a small integer handle.
 *
 * Every player entry point below used to validate its first argument as an
 * index (`handle >= CELL_SAIL_PLAYER_MAX`) into the handle-keyed s_players[]
 * table, which rejects every real call: a guest pointer is always larger than
 * the table. cellSailPlayerInitialize2 has always registered the player by its
 * `pSelf` EA, so the two halves of this file disagreed about what a handle is.
 *
 * That is not a harmless error return. Tokyo Jungle sets its sound adapter
 * during audio init; on failure it abandons the path, closes a resource it
 * never opened ("sgxResClose unknown ID (0)"), terminates its SGX sound system
 * and then blocks forever joining an audio thread that will not exit.
 *
 * One lookup, used by all of them, so the disagreement cannot come back. */
static int sail_player_slot(u32 self_ea)
{
    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++)
        if (s_sail_players[i].in_use && s_sail_players[i].self_ea == self_ea)
            return i;
    return -1;
}

/* Adapters, keyed by their guest struct: the callbacks the title registered.
 * Graphics funcs: makeup, cleanup, formatChanged, alloc, free.
 * Sound funcs:    makeup, cleanup, formatChanged. */
typedef struct {
    int in_use, kind;              /* 1 graphics, 2 sound */
    u32 ea, arg, fn[5];
    int pref_coding, pref_w, pref_h, pref_pitch;
} SailAdapter;
static SailAdapter s_adapters[8];

static SailAdapter* sail_adapter(u32 ea)
{
    for (int i = 0; i < 8; i++)
        if (s_adapters[i].in_use && s_adapters[i].ea == ea) return &s_adapters[i];
    return NULL;
}
static SailAdapter* sail_adapter_new(u32 ea, int kind)
{
    SailAdapter* a = sail_adapter(ea);
    for (int i = 0; !a && i < 8; i++) if (!s_adapters[i].in_use) a = &s_adapters[i];
    if (!a) return NULL;
    memset(a, 0, sizeof *a);
    a->in_use = 1; a->ea = ea; a->kind = kind;
    return a;
}
/* The player an adapter belongs to (set by SetGraphics/SoundAdapter). */
static SailPlayer2* sail_player_of_adapter(u32 ea, int kind)
{
    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++)
        if (s_sail_players[i].in_use && (kind == 1 ? s_sail_players[i].gfx_ea : s_sail_players[i].snd_ea) == ea)
            return &s_sail_players[i];
    return NULL;
}

/* Memory allocators (cellSailMemAllocatorInitialize), keyed by the guest struct. */
static struct { u32 ea, alloc, free, arg; } s_allocs[8];

/* Guest memory through the title's allocator, as libsail does: pAlloc(arg, boundary, size). */
static u32 sail_galloc(SailPlayer2* p, u32 size)
{
    if (!p->alloc_opd) return 0;
    const u32 ea = (u32)ppu_guest_call(p->alloc_opd, p->alloc_arg, 128, size, 0, 0, 0, 0, 0);
    if (ea) for (u32 i = 0; i < size; i += 4) vm_write32(ea + i, 0);
    return ea;
}
static void sail_gfree(SailPlayer2* p, u32 ea)
{
    if (p->free_opd && ea) ppu_guest_call(p->free_opd, p->alloc_arg, 128, ea, 0, 0, 0, 0, 0);
}

/* Lifecycle */

s32 cellSailInit(void)
{
    printf("[cellSail] Init()\n");
    if (s_initialized)
        return (s32)CELL_SAIL_ERROR_ALREADY_INITIALIZED;
    memset(s_players, 0, sizeof(s_players));
    s_initialized = 1;
    return CELL_OK;
}

s32 cellSailTerm(void)
{
    printf("[cellSail] Term()\n");
    s_initialized = 0;
    return CELL_OK;
}

/* Player management */

s32 cellSailPlayerCreate(const CellSailPlayerAttribute* attr,
                           const CellSailPlayerResource* resource,
                           CellSailPlayerCallback callback,
                           void* callbackArg,
                           CellSailPlayerHandle* handle)
{
    (void)attr; (void)resource;
    printf("[cellSail] PlayerCreate()\n");

    if (!s_initialized) return (s32)CELL_SAIL_ERROR_NOT_INITIALIZED;
    if (!handle) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++) {
        if (!s_players[i].in_use) {
            memset(&s_players[i], 0, sizeof(SailPlayer));
            s_players[i].in_use = 1;
            s_players[i].state = CELL_SAIL_PLAYER_STATE_INITIALIZED;
            s_players[i].callback = callback;
            s_players[i].callbackArg = callbackArg;
            vm_write32((u32)(uintptr_t)handle, (u32)i);   /* guest out-param */
            return CELL_OK;
        }
    }
    return (s32)CELL_SAIL_ERROR_OUT_OF_MEMORY;
}

s32 cellSailPlayerDestroy(CellSailPlayerHandle handle)
{
    printf("[cellSail] PlayerDestroy(%u)\n", handle);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].in_use = 0;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_CLOSED;
    return CELL_OK;
}

/* CellSailEvent is {be32 major; be32 minor} -- one 64-bit register, major in
 * the high half. Async player calls report completion as major=2
 * (CALL_COMPLETED) with minor = the CellSailPlayerCall id that finished; a
 * title that drives SAIL asynchronously blocks until its handler sees that.
 * We run every call synchronously, so notify right after each one. */
#define SAIL_EV_ERROR          1
#define SAIL_EV_CALL_COMPLETED 2
#define SAIL_EV_STREAM_OPENED  4
#define SAIL_EV_STREAM_CLOSED  5
#define SAIL_EV_SESSION_STARTED 6
#define SAIL_EV_SOURCE_EOS     8
#define SAIL_EV_ES_OPENED      9
enum { SAIL_CALL_BOOT = 1, SAIL_CALL_OPEN_STREAM = 2, SAIL_CALL_CLOSE_STREAM = 3,
       SAIL_CALL_OPEN_ES = 5, SAIL_CALL_START = 10, SAIL_CALL_STOP = 11 };

static void sail_notify(int slot, u32 major, u32 minor, u64 arg0, u64 arg1)
{
    if (slot < 0 || !g_ps3_guest_caller) return;
    const u32 cb = s_sail_players[slot].callback_ea;
    if (!cb) return;
    SAIL_LOG("[cellSail] event %u/%u a0=0x%llX a1=0x%llX\n", major, minor,
             (unsigned long long)arg0, (unsigned long long)arg1);
    g_ps3_guest_caller(cb, s_sail_players[slot].arg_ea,
                       ((u64)major << 32) | minor, arg0, arg1, 0, 0, 0, 0);
}

/* The player also reports every state it passes through: major=3
 * (PLAYER_STATE_CHANGED), minor 0, arg0 = the new state in the SDK's
 * numbering -- not the CELL_SAIL_PLAYER_STATE_* values in cellSail.h, which
 * are this file's own bookkeeping. Midway Arcade Origins maps arg0 through a
 * nine-entry table (CLOSED=2, OPENED=4, RUNNING=6, ...) and opens nothing until
 * boot has reported CLOSED; without these events it boots the player and then
 * waits on a black screen for good. */
#define SAIL_EV_STATE_CHANGED 3
enum { SAIL_ST_BOOT_TRANSITION = 1, SAIL_ST_CLOSED = 2, SAIL_ST_OPEN_TRANSITION = 3,
       SAIL_ST_OPENED = 4, SAIL_ST_START_TRANSITION = 5, SAIL_ST_RUNNING = 6,
       SAIL_ST_STOP_TRANSITION = 7, SAIL_ST_CLOSE_TRANSITION = 8 };

static void sail_state(int slot, int st)
{
    s_sail_players[slot].sstate = st;
    sail_notify(slot, SAIL_EV_STATE_CHANGED, 0, (u64)st, 0);
}

/* One synchronous call: transition state, completion, settled state.
 * The call token belongs to completion arg1, not either state notification. */
static void sail_call(int slot, u32 call, u32 via, u32 to, u64 userParam)
{
    sail_state(slot, (int)via);
    sail_notify(slot, SAIL_EV_CALL_COMPLETED, call, 0, userParam);
    sail_state(slot, (int)to);
}

/* ---------------------------------------------------------------------------
 * Descriptors (fix 71: guest memory, so the EA can come back in STREAM_OPENED)
 * -----------------------------------------------------------------------*/

#define MAX_DESCRIPTORS 16

typedef struct {
    int in_use;
    s32 streamType;
    CellSailPlayerHandle player;
    char uri[512];
    u32 ea;                        /* guest handle, or the table index (legacy) */
    int playable;                  /* PAMF this engine plays */
    sail_movie_info mi;
    uint8_t hdr[2048];
    u32 db_ea;
} SailDescriptor;

static SailDescriptor s_descs[MAX_DESCRIPTORS];

static SailDescriptor* sail_desc(u32 h)
{
    for (int i = 0; i < MAX_DESCRIPTORS; i++)
        if (s_descs[i].in_use && s_descs[i].ea == h) return &s_descs[i];
    return NULL;
}

static void sail_free_playback(SailPlayer2* p)
{
    if (p->eng) { sail_engine_destroy(p->eng); p->eng = NULL; }
    p->running = 0; p->video_open = p->audio_open = 0;
}

/* ---------------------------------------------------------------------------
 * Boot / open / start / stop / close
 * -----------------------------------------------------------------------*/

s32 cellSailPlayerBoot(CellSailPlayerHandle handle, u64 userParam)
{
    printf("[cellSail] PlayerBoot(%u)\n", handle);
    sail_lock();
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[_sp];
    /* The adapters' makeup callbacks run first, as libsail's boot does. */
    for (int k = 1; k <= 2; k++) {
        SailAdapter* a = sail_adapter(k == 1 ? p->gfx_ea : p->snd_ea);
        if (a && a->fn[0]) ppu_guest_call(a->fn[0], a->arg, 0, 0, 0, 0, 0, 0, 0);
    }
    p->state = CELL_SAIL_PLAYER_STATE_RUNNING;
    sail_call(_sp, SAIL_CALL_BOOT, SAIL_ST_BOOT_TRANSITION, SAIL_ST_CLOSED, userParam);
    sail_unlock();
    return CELL_OK;
}

/* A decoder for PAMF video on this machine (PS3_SAIL_DECODER=none = pretend not).
 * Without one a PAMF movie reports an error and the title skips it; the player
 * itself is always created, so titles on the legacy path are unaffected. */
static int sail_decoder_ok(void)
{
    const char* dec = getenv("PS3_SAIL_DECODER");
    if (dec && !strcmp(dec, "none")) return 0;
    return sail_engine_decoder_available();
}

static int sail_skip_listed(const char* path)
{
    const char* e = getenv("PS3_SAIL_SKIP");
    if (!e || !*e) return 0;
    char buf[512]; snprintf(buf, sizeof buf, "%s", e);
    for (char* t = strtok(buf, ","); t; t = strtok(NULL, ","))
        if (*t && strstr(path, t)) return 1;
    return 0;
}

s32 cellSailPlayerOpenStream(CellSailPlayerHandle handle, const char* path)
{
    /* path is a GUEST address; printing it as a host char* faulted here the
     * same way it did in CreateDescriptor. Copy it out of guest memory. */
    char path_host[512];
    path_host[0] = '\0';
    if (path) {
        u32 ea = (u32)(uintptr_t)path;
        size_t n = 0;
        while (n < sizeof(path_host) - 1) {
            char c = (char)vm_read8(ea + (u32)n);
            if (!c) break;
            path_host[n++] = c;
        }
        path_host[n] = '\0';
    }
    printf("[cellSail] PlayerOpenStream(%u, \"%s\")\n", handle, path ? path_host : "null");
    if (sail_log_on()) {
        extern void ppu_guest_callers(char* out, size_t n);
        char who[400]; ppu_guest_callers(who, sizeof who);
        fprintf(stderr, "[cellSail] OpenStream from %s\n", who);
    }
    sail_lock();
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[_sp];
    SailDescriptor* d = sail_desc(p->desc_ea);
    if (d && d->playable && p->alloc_opd && sail_decoder_ok() && !sail_skip_listed(d->mi.path)) {
        /* A real stream: the title opens its elementary streams from STREAM_OPENED. */
        sail_free_playback(p);
        p->eng = sail_engine_create(&d->mi);
        if (p->eng) {
            p->pamf_stream = 1;
            p->start_pts = d->mi.start_pts;
            p->pcm_ch = d->mi.audio_channels;
            sail_state(_sp, SAIL_ST_OPEN_TRANSITION);
            sail_notify(_sp, SAIL_EV_STREAM_OPENED, 0, p->desc_ea, 0);
            sail_unlock();
            return CELL_OK;
        }
    }
    if (d && d->playable && p->alloc_opd) {
        /* A movie we will not play (PS3_SAIL_SKIP, no engine): the title abandons it. */
        printf("[cellSail] OpenStream: not playing \"%s\" -- error event\n", d->mi.path);
        p->pamf_stream = 1;   /* its close must still send STREAM_CLOSED (the title waits for it) */
        sail_state(_sp, SAIL_ST_OPEN_TRANSITION);
        sail_notify(_sp, SAIL_EV_ERROR, 0, SAIL_ERR_UNSUPPORTED, 0);
        sail_state(_sp, SAIL_ST_CLOSED);
        sail_unlock();
        return CELL_OK;
    }
    /* Legacy: open at once, nothing plays. */
    p->pamf_stream = 0;
    sail_call(_sp, SAIL_CALL_OPEN_STREAM, SAIL_ST_OPEN_TRANSITION, SAIL_ST_OPENED, 0);
    sail_unlock();
    return CELL_OK;
}

/* Both elementary streams open -> the stream is open: the engine starts
 * demuxing and decoding now, so the first frame is ready when Start comes. */
static void sail_open_done(int slot)
{
    SailPlayer2* p = &s_sail_players[slot];
    sail_notify(slot, SAIL_EV_CALL_COMPLETED, SAIL_CALL_OPEN_STREAM, 0, 0);
    sail_state(slot, SAIL_ST_OPENED);
    if (p->eng) sail_engine_start(p->eng);
    p->eos_sent = 0;
}

/* cellSailPlayerOpenEsVideo(pSelf, index, pDatabase, ...) */
s32 cellSailPlayerOpenEsVideo(u32 pSelf, u32 index, u32 pDatabase, u32 a3, u32 a4)
{
    (void)pDatabase; (void)a3; (void)a4;
    SAIL_LOG("[cellSail] OpenEsVideo(0x%08X, %u)\n", pSelf, index);
    sail_lock();
    const int slot = sail_player_slot(pSelf);
    if (slot < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[slot];
    p->video_open = 1;
    /* No audio in the movie: the open completes with the video alone. OPENED
     * is reported BEFORE the last ES_OPENED -- see cellSailPlayerOpenEsAudio. */
    if (!p->pcm_ch) sail_open_done(slot);
    sail_notify(slot, SAIL_EV_ES_OPENED, 0, 1, index);
    sail_unlock();
    return CELL_OK;
}

/* cellSailPlayerOpenEsAudio(pSelf, index, pDatabase, ...) */
s32 cellSailPlayerOpenEsAudio(u32 pSelf, u32 index, u32 pDatabase, u32 a3, u32 a4)
{
    (void)pDatabase; (void)a3; (void)a4;
    SAIL_LOG("[cellSail] OpenEsAudio(0x%08X, %u)\n", pSelf, index);
    sail_lock();
    const int slot = sail_player_slot(pSelf);
    if (slot < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[slot];
    p->audio_open = 1;
    if (p->pcm_ch > p->pcm_alloc_ch) {   /* 8 slots of 2048 sample frames, f32 */
        sail_gfree(p, p->pcm_ea);
        p->pcm_alloc_ch = p->pcm_ch;
        p->pcm_slots = 8;
        p->pcm_slot_bytes = 2048u * (u32)p->pcm_ch * 4u;
        p->pcm_ea = sail_galloc(p, p->pcm_slot_bytes * (u32)p->pcm_slots);
        free(p->pcm_tmp);
        p->pcm_tmp = (int16_t*)malloc((size_t)2048 * p->pcm_ch * 2);
    }
    /* OPENED first, ES_OPENED(audio) last. The title reads one event per poll:
     * ES_OPENED(audio) marks the movie ready, and its start routine
     * (Demon's Souls func_00FD8FB8) only calls cellSailPlayerStart once the
     * state it has recorded is OPENED. With ES_OPENED first it tried to start
     * in OPEN_TRANSITION, skipped Start, judged the movie over and closed it. */
    sail_open_done(slot);
    sail_notify(slot, SAIL_EV_ES_OPENED, 0, 0, index);
    sail_unlock();
    return CELL_OK;
}

extern void ppu_guest_callers(char* out, size_t n);  /* ppu_loader.cpp */

s32 cellSailPlayerCloseStream(CellSailPlayerHandle handle)
{
    if (sail_log_on()) {
        char who[400]; ppu_guest_callers(who, sizeof who);
        fprintf(stderr, "[cellSail] CloseStream(0x%08X) from %s\n", (u32)handle, who);
    }
    sail_lock();
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[_sp];
    /* Demon's Souls' close (func_00FDBEC8) polls until STREAM_CLOSED has set its
     * closed flag, with no timeout -- so every PAMF-path stream, including one
     * that only reported an error (PS3_SAIL_SKIP, no decoder), closes this way.
     * Its STREAM_CLOSED handler also destroys the descriptor. */
    if (p->eng || p->pamf_stream) {
        sail_free_playback(p);
        p->pamf_stream = 0;
        sail_state(_sp, SAIL_ST_CLOSE_TRANSITION);
        sail_notify(_sp, SAIL_EV_STREAM_CLOSED, 0, p->desc_ea, 0);
        sail_notify(_sp, SAIL_EV_CALL_COMPLETED, SAIL_CALL_CLOSE_STREAM, 0, 0);
        sail_state(_sp, SAIL_ST_CLOSED);
        sail_unlock();
        return CELL_OK;
    }
    sail_call(_sp, SAIL_CALL_CLOSE_STREAM, SAIL_ST_CLOSE_TRANSITION, SAIL_ST_CLOSED, 0);
    sail_unlock();
    return CELL_OK;
}

/* Video format the graphics adapter reports (CellSailVideoFormat, 32 bytes):
 * coding 1 = RGBA interleaved, 8 bits, 29.97 Hz, width/height at +4/+6 (what
 * the title reads to size its texture), pitch, alpha, BT.709, square pixels. */
static void sail_write_vfmt(SailPlayer2* p, u32 ea)
{
    SailDescriptor* d = sail_desc(p->desc_ea);
    const int w = d ? d->mi.width : 1280, h = d ? d->mi.height : 720;
    for (u32 i = 0; i < 32; i += 4) vm_write32(ea + i, 0xFFFFFFFFu);
    vm_write8(ea + 0, 1); vm_write8(ea + 1, 0); vm_write8(ea + 2, 8); vm_write8(ea + 3, 3);
    vm_write16(ea + 4, (u16)w); vm_write16(ea + 6, (u16)h);
    vm_write32(ea + 8, (u32)w * 4); vm_write32(ea + 12, 0xFF);
    vm_write8(ea + 16, 1); vm_write8(ea + 17, 1); vm_write8(ea + 18, 0);
}
/* CellSailAudioFormat: coding 1 = LPCM float32 (0 when PS3_SAIL_PCM=s16), channels, 48 kHz. */
static int sail_pcm_s16(void)
{
    static int s = -1;
    if (s < 0) { const char* e = getenv("PS3_SAIL_PCM"); s = (e && !strcmp(e, "s16")) ? 1 : 0; }
    return s;
}
static void sail_write_afmt(SailPlayer2* p, u32 ea)
{
    for (u32 i = 0; i < 32; i += 4) vm_write32(ea + i, 0xFFFFFFFFu);
    vm_write8(ea + 0, sail_pcm_s16() ? 0 : 1);
    vm_write8(ea + 1, (u8)(p->pcm_ch > 0 ? p->pcm_ch : 2));
    vm_write16(ea + 2, 256);
    vm_write32(ea + 4, 48000);
    vm_write32(ea + 8, p->pcm_ch == 6 ? 0x3Fu : 0x3u);
}

s32 cellSailPlayerStart(CellSailPlayerHandle handle)
{
    printf("[cellSail] PlayerStart(%u)\n", handle);
    sail_lock();
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[_sp];
    if (p->eng) {
        if (p->sstate != SAIL_ST_OPENED) { sail_unlock(); return (s32)SAIL_ERR_INVALID_STATE; }
        SailAdapter* g = sail_adapter(p->gfx_ea);
        SailAdapter* s = sail_adapter(p->snd_ea);
        p->session++;
        /* Formats, then the frame buffers, from the title's own callbacks. */
        if (!p->vfmt_ea) p->vfmt_ea = sail_galloc(p, 64);
        if (!p->afmt_ea) p->afmt_ea = sail_galloc(p, 64);
        if (g && p->vfmt_ea) { sail_write_vfmt(p, p->vfmt_ea);
            if (g->fn[2]) ppu_guest_call(g->fn[2], g->arg, p->vfmt_ea, p->session, 0, 0, 0, 0, 0); }
        if (s && p->afmt_ea) { sail_write_afmt(p, p->afmt_ea);
            if (s->fn[2]) ppu_guest_call(s->fn[2], s->arg, p->afmt_ea, p->session, 0, 0, 0, 0, 0); }
        if (g && g->fn[3] && !p->nfb) {
            SailDescriptor* d = sail_desc(p->desc_ea);
            const u32 size = (u32)(d ? d->mi.width : 1280) * (u32)(d ? d->mi.height : 720) * 4u;
            p->fb_arr_ea = sail_galloc(p, 32);
            if (p->fb_arr_ea) {
                const int n = (int)(s32)ppu_guest_call(g->fn[3], g->arg, size, 4, p->fb_arr_ea, 0, 0, 0, 0);
                p->nfb = n < 0 ? 0 : n > 8 ? 8 : n;
                for (int i = 0; i < p->nfb; i++) p->fb[i] = vm_read32(p->fb_arr_ea + 4u * (u32)i);
                printf("[cellSail] %d frame buffers of %u bytes from the title\n", p->nfb, size);
            }
        }
        /* Again after the end, or after a Stop: from the first frame. */
        if (p->started_once || p->eos_sent) sail_engine_start(p->eng);
        p->started_once = 1;
        p->eos_sent = 0;
        p->last_buf = 0;
        sail_state(_sp, SAIL_ST_START_TRANSITION);
        sail_notify(_sp, SAIL_EV_SESSION_STARTED, 0, p->session, 0);
        sail_notify(_sp, SAIL_EV_CALL_COMPLETED, SAIL_CALL_START, 0, 0);
        sail_state(_sp, SAIL_ST_RUNNING);
        p->t0_us = sail_now_us();
        p->paused_at_us = 0;
        p->running = 1;
        p->log_us = p->t0_us;
        sail_unlock();
        return CELL_OK;
    }
    p->state = CELL_SAIL_PLAYER_STATE_RUNNING;
    /* Immediately signal finished since we don't play anything */
    p->state = CELL_SAIL_PLAYER_STATE_FINISHED;
    sail_call(_sp, SAIL_CALL_START, SAIL_ST_START_TRANSITION, SAIL_ST_RUNNING, 0);
    /* Nothing decodes the stream, so it has already ended: a finished stream
     * drops the player back to OPENED, which is what a title waiting out a
     * movie (Midway's logo AVIs) watches for. */
    sail_state(_sp, SAIL_ST_STOP_TRANSITION);
    sail_state(_sp, SAIL_ST_OPENED);
    sail_unlock();
    return CELL_OK;
}

s32 cellSailPlayerStop(CellSailPlayerHandle handle)
{
    printf("[cellSail] PlayerStop(%u)\n", handle);
    sail_lock();
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[_sp];
    if (p->eng) {
        p->running = 0;
        sail_engine_stop(p->eng);
        sail_call(_sp, SAIL_CALL_STOP, SAIL_ST_STOP_TRANSITION, SAIL_ST_OPENED, 0);
        sail_unlock();
        return CELL_OK;
    }
    p->state = CELL_SAIL_PLAYER_STATE_FINISHED;
    sail_call(_sp, SAIL_CALL_STOP, SAIL_ST_STOP_TRANSITION, SAIL_ST_OPENED, 0);
    sail_unlock();
    return CELL_OK;
}

s32 cellSailPlayerPause(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_PAUSE;
    return CELL_OK;
}

s32 cellSailPlayerGetState(CellSailPlayerHandle handle, s32* state)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!state) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)state, (u32)s_sail_players[_sp].state);
    return CELL_OK;
}

s32 cellSailPlayerGetStreamNum(CellSailPlayerHandle handle, u32* streamNum)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!streamNum) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    vm_write32((u32)(uintptr_t)streamNum, 0);   /* no streams in stub */
    return CELL_OK;
}

s32 cellSailPlayerGetStreamInfo(CellSailPlayerHandle handle, u32 streamIndex,
                                  CellSailStreamInfo* info)
{
    (void)streamIndex;
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!info) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return (s32)CELL_SAIL_ERROR_NOT_FOUND;
}

/* r3 is a CellSailPlayer* -- a GUEST POINTER, the same `pSelf` that
 * cellSailPlayerInitialize2 registered -- not a small integer handle. Validating
 * it as an index (`handle >= CELL_SAIL_PLAYER_MAX`) rejects every real call,
 * because a guest pointer is always larger than the table size.
 *
 * That is not a harmless error return: Tokyo Jungle sets its sound adapter
 * during audio init, and on failure abandons the whole path -- it closes a
 * resource it never opened ("sgxResClose unknown ID (0)"), terminates its SGX
 * sound system, and then blocks forever joining an audio thread that is not
 * going to exit. Look the player up the way Initialize2 stored it.
 * The adapter is kept (fix 71): frames and samples are handed out through it. */
s32 cellSailPlayerSetSoundAdapter(CellSailPlayerHandle handle, u32 index, void* adapter)
{
    (void)index;
    const int i = sail_player_slot((u32)handle);
    if (i < 0) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[i].snd_ea = (u32)(uintptr_t)adapter;
    return CELL_OK;
}

/* Same as the sound adapter above (Tokyo Jungle note), for the graphics side. */
s32 cellSailPlayerSetGraphicsAdapter(CellSailPlayerHandle handle, u32 index, void* adapter)
{
    (void)index;
    const int i = sail_player_slot((u32)handle);
    if (i < 0) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[i].gfx_ea = (u32)(uintptr_t)adapter;
    return CELL_OK;
}

s32 cellSailPlayerCancel(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].state = CELL_SAIL_PLAYER_STATE_FINISHED;
    return CELL_OK;
}

s32 cellSailPlayerIsPaused(CellSailPlayerHandle handle)
{
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return 0;
    return (s_sail_players[_sp].state == CELL_SAIL_PLAYER_STATE_PAUSE) ? 1 : 0;
}

s32 cellSailPlayerSetRepeatMode(CellSailPlayerHandle handle, s32 repeatMode, void* command)
{
    (void)command;
    printf("[cellSail] SetRepeatMode(%u, %d)\n", handle, repeatMode);
    const int _sp = sail_player_slot((u32)handle);
    if (_sp < 0)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    s_sail_players[_sp].repeat = repeatMode;
    /* Real ABI returns the (now-set) repeat mode in r3, not an error code. */
    return repeatMode;
}

/* cellSailPlayerFinalize(pSelf): the player goes; its guest buffers go back. */
s32 cellSailPlayerFinalize(u32 pSelf)
{
    printf("[cellSail] PlayerFinalize(0x%08X)\n", pSelf);
    sail_lock();
    const int i = sail_player_slot(pSelf);
    if (i < 0) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    SailPlayer2* p = &s_sail_players[i];
    sail_free_playback(p);
    sail_gfree(p, p->pcm_ea); sail_gfree(p, p->vfmt_ea); sail_gfree(p, p->afmt_ea);
    sail_gfree(p, p->fb_arr_ea);
    free(p->pcm_tmp);
    memset(p, 0, sizeof *p);
    sail_unlock();
    return CELL_OK;
}

/* cellSailPlayerSetParameter(pSelf, id, a0, a1): 0x19 = graphics-adapter buffer
 * release delay (Demon's Souls passes 2). Everything else is accepted. */
s32 cellSailPlayerSetParameter(u32 pSelf, u32 id, u64 a0, u64 a1)
{
    (void)a0;
    const int i = sail_player_slot(pSelf);
    if (i < 0) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (id == 0x19) s_sail_players[i].release_delay = (u32)a1;
    return CELL_OK;
}

/* cellSailPlayerReplaceEventHandler(pSelf, cb, arg, ppOldCb, ppOldArg) */
s32 cellSailPlayerReplaceEventHandler(u32 pSelf, u32 cb, u32 arg, u32 ppOldCb, u32 ppOldArg)
{
    const int i = sail_player_slot(pSelf);
    if (i < 0) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (ppOldCb) vm_write32(ppOldCb, s_sail_players[i].callback_ea);
    if (ppOldArg) vm_write32(ppOldArg, s_sail_players[i].arg_ea);
    s_sail_players[i].callback_ea = cb;
    s_sail_players[i].arg_ea = arg;
    return CELL_OK;
}

s32 cellSailPlayerUnsubscribeEvent(u32 pSelf, u32 a1, u32 a2) { (void)pSelf; (void)a1; (void)a2; return CELL_OK; }

s32 cellSailPlayerSetEsAudioMuted(u32 pSelf, u32 index, u32 muted)
{
    (void)index;
    const int i = sail_player_slot(pSelf);
    if (i >= 0) s_sail_players[i].muted = muted != 0;
    return CELL_OK;
}

/* cellSailPlayerSetPaused(pSelf, paused): freezes the movie clock. */
s32 cellSailPlayerSetPaused(u32 pSelf, u32 paused)
{
    sail_lock();
    const int i = sail_player_slot(pSelf);
    if (i >= 0) {
        SailPlayer2* p = &s_sail_players[i];
        const uint64_t now = sail_now_us();
        if (paused && !p->paused) p->paused_at_us = now;
        if (!paused && p->paused && p->paused_at_us) p->t0_us += now - p->paused_at_us;
        p->paused = paused != 0;
    }
    sail_unlock();
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Futures: Boot hands one to the title's handler, which sets it; Open waits.
 * -----------------------------------------------------------------------*/
static struct { u32 ea; int set; s32 value; } s_futures[8];

static int sail_future(u32 ea, int create)
{
    for (int i = 0; i < 8; i++) if (s_futures[i].ea == ea) return i;
    if (!create) return -1;
    for (int i = 0; i < 8; i++) if (!s_futures[i].ea) { s_futures[i].ea = ea; return i; }
    return -1;
}

s32 cellSailFutureInitialize(u32 pSelf)
{
    sail_lock();
    const int i = sail_future(pSelf, 1);
    if (i >= 0) { s_futures[i].set = 0; s_futures[i].value = 0; }
    sail_unlock();
    return i >= 0 ? CELL_OK : (s32)CELL_SAIL_ERROR_OUT_OF_MEMORY;
}

s32 cellSailFutureFinalize(u32 pSelf)
{
    sail_lock();
    const int i = sail_future(pSelf, 0);
    if (i >= 0) s_futures[i].ea = 0;
    sail_unlock();
    return CELL_OK;
}

s32 cellSailFutureSet(u32 pSelf, s32 value)
{
    sail_lock();
    const int i = sail_future(pSelf, 1);
    if (i >= 0) { s_futures[i].value = value; s_futures[i].set = 1; }
#if 1   /* every host: win32_compat.h gives POSIX the same calls (the movie engine is threaded there too) */
    WakeAllConditionVariable(&s_future_cv);
#endif
    sail_unlock();
    return CELL_OK;
}

/* cellSailFutureGet(pSelf, timeout_us, pResult): 0 = wait for ever. */
s32 cellSailFutureGet(u32 pSelf, u64 timeout, u32 pResult)
{
    sail_lock();
    int i = sail_future(pSelf, 1);
#if 1   /* every host: win32_compat.h gives POSIX the same calls (the movie engine is threaded there too) */
    const uint64_t t0 = sail_now_us();
    while (i >= 0 && !s_futures[i].set) {
        const uint64_t waited = sail_now_us() - t0;
        if (timeout && waited >= timeout) break;
        SleepConditionVariableCS(&s_future_cv, &s_lk, 100);
        if (!timeout && waited > 5000000ull && waited < 5100000ull)
            fprintf(stderr, "[cellSail] FutureGet(0x%08X) still waiting after 5 s\n", pSelf);
        i = sail_future(pSelf, 1);
    }
#endif
    const int ok = i >= 0 && s_futures[i].set;
    if (ok && pResult) vm_write32(pResult, (u32)s_futures[i].value);
    sail_unlock();
    return ok ? CELL_OK : (s32)0x8061070Bu;   /* TIMEOUT */
}

/* ---------------------------------------------------------------------------
 * Descriptor management
 * -----------------------------------------------------------------------*/

s32 cellSailPlayerCreateDescriptor(CellSailPlayerHandle handle,
                                     s32 streamType, void* mediaInfo,
                                     char* uri,
                                     CellSailDescriptorHandle* desc)
{
    (void)mediaInfo;

    /* uri is a GUEST address. Printing it as a host char* faulted the moment
     * the title opened a movie -- the log line stopped mid-token at
     * 'uri="' and the process died with 0xC0000005. Copy it out of guest
     * memory first. The descriptor has always had a uri[512] field; nothing
     * ever filled it, so the URI was discarded even when it did not crash. */
    char uri_host[512];
    uri_host[0] = '\0';
    if (uri) {
        u32 ea = (u32)(uintptr_t)uri;
        size_t n = 0;
        while (n < sizeof(uri_host) - 1) {
            char c = (char)vm_read8(ea + (u32)n);
            if (!c) break;
            uri_host[n++] = c;
        }
        uri_host[n] = '\0';
    }

    printf("[cellSail] CreateDescriptor(player=%u, type=%d, uri=\"%s\")\n", handle,
           streamType, uri ? uri_host : "null");
    if (!desc) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    sail_lock();
    const int ps = sail_player_slot((u32)handle);
    SailPlayer2* p = ps >= 0 ? &s_sail_players[ps] : NULL;
    for (int i = 0; i < MAX_DESCRIPTORS; i++) {
        if (!s_descs[i].in_use) {
            SailDescriptor* d = &s_descs[i];
            memset(d, 0, sizeof(SailDescriptor));
            d->in_use = 1;
            d->streamType = streamType;
            d->player = handle;
            snprintf(d->uri, sizeof(d->uri), "%s", uri_host);
            d->ea = (u32)i;
            /* A PAMF this engine plays gets a real guest handle (fix 71): the
             * title gets the same EA back as STREAM_OPENED's argument. */
            if (p && p->alloc_opd && streamType == 0) {
                const char* gp = uri_host;
                if (!strncmp(gp, "x-cell-fs://", 12)) gp += 12;
                char host[512]; host[0] = 0;
                const char* force = getenv("PS3_SAIL_FORCE");
                if (force && *force) snprintf(host, sizeof host, "%s", force);
                else sail_host_path(gp, host, sizeof host);
                if (host[0] && sail_movie_probe(host, &d->mi, d->hdr)) {
                    const u32 ea = sail_galloc(p, 0x40);
                    if (ea) { d->ea = ea; d->playable = 1; }
                }
                SAIL_LOG("[cellSail] descriptor \"%s\" -> %s (%s)\n", gp, host,
                         d->playable ? "playable" : "not playable");
            }
            vm_write32((u32)(uintptr_t)desc, d->ea);   /* guest out-param */
            sail_unlock();
            return CELL_OK;
        }
    }
    sail_unlock();
    return (s32)CELL_SAIL_ERROR_OUT_OF_MEMORY;
}

s32 cellSailPlayerDestroyDescriptor(CellSailPlayerHandle handle,
                                      CellSailDescriptorHandle desc)
{
    sail_lock();
    SailDescriptor* d = sail_desc(desc);
    if (!d) { sail_unlock(); return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT; }
    const int ps = sail_player_slot((u32)handle);
    if (ps >= 0) {
        if (d->playable) sail_gfree(&s_sail_players[ps], d->ea);
        if (s_sail_players[ps].desc_ea == desc) s_sail_players[ps].desc_ea = 0;
    }
    d->in_use = 0;
    sail_unlock();
    return CELL_OK;
}

s32 cellSailPlayerAddDescriptor(CellSailPlayerHandle handle,
                                  CellSailDescriptorHandle desc)
{
    printf("[cellSail] AddDescriptor(player=%u, desc=0x%X)\n", handle, desc);
    if (!sail_desc(desc))
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    const int ps = sail_player_slot((u32)handle);
    if (ps >= 0) s_sail_players[ps].desc_ea = desc;
    return CELL_OK;
}

s32 cellSailPlayerRemoveDescriptor(CellSailPlayerHandle handle,
                                     CellSailDescriptorHandle desc)
{
    if (!sail_desc(desc))
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    const int ps = sail_player_slot((u32)handle);
    if (ps >= 0 && s_sail_players[ps].desc_ea == desc) s_sail_players[ps].desc_ea = 0;
    return CELL_OK;
}

/* For a PAMF the database IS a CellPamfReader: the title reads the stream table
 * through cellPamfReader* calls keyed by this address. */
s32 cellSailDescriptorCreateDatabase(CellSailDescriptorHandle desc,
                                       void* dbAddr, u32 dbSize, u64 arg)
{
    (void)arg;
    SAIL_LOG("[cellSail] DescriptorCreateDatabase(desc=0x%X db=0x%08X size=%u)\n", desc,
             (u32)(uintptr_t)dbAddr, dbSize);
    SailDescriptor* d = sail_desc(desc);
    if (!d) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    const u32 db = (u32)(uintptr_t)dbAddr;
    if (d->playable && db) {
        for (u32 i = 0; i + 4 <= dbSize; i += 4) vm_write32(db + i, 0);
        pamf_reader_bind_host(db, d->hdr, sizeof d->hdr);
        d->db_ea = db;
    }
    return CELL_OK;
}

s32 cellSailDescriptorDestroyDatabase(CellSailDescriptorHandle desc)
{
    SailDescriptor* d = sail_desc(desc);
    if (!d) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (d->db_ea) pamf_reader_unbind_host(d->db_ea);
    d->db_ea = 0;
    return CELL_OK;
}

/* The stream type is the RETURN value (Demon's Souls switches on r3 and passes
 * no second argument). */
s32 cellSailDescriptorGetStreamType(CellSailDescriptorHandle desc, s32* type)
{
    (void)type;
    SailDescriptor* d = sail_desc(desc);
    if (!d) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return d->streamType;
}

s32 cellSailDescriptorSetAutoSelection(CellSailDescriptorHandle desc, s32 enable)
{
    (void)enable;
    if (!sail_desc(desc))
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    return CELL_OK;
}

s32 cellSailDescriptorGetUri(CellSailDescriptorHandle desc, char* uri, u32 maxLen)
{
    SailDescriptor* d = sail_desc(desc);
    if (!d || !uri)
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (!maxLen) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    const u32 ea = (u32)(uintptr_t)uri;   /* a guest address: write through vm_write8 */
    u32 i = 0;
    for (; i + 1 < maxLen && d->uri[i]; i++) vm_write8(ea + i, (u8)d->uri[i]);
    vm_write8(ea + i, 0);
    return CELL_OK;
}

/* Memory allocator */

/* cellSailPlayerInitialize2(pSelf, pAllocator, pCallback, pUserParam,
 *                          pAttribute, pResource)  -- NID 0x23654375
 *
 * This was unimplemented, so it took the generic "return success and touch
 * nothing" path. That is the worst answer for an initialiser: the guest
 * believes its player struct is set up and reads whatever happened to be in
 * that memory. Tokyo Jungle then dereferenced one of those stale words and
 * faulted reading guest 0x10F000B4, well past the end of main memory.
 *
 * The struct fields are not documented here, and guessing offsets to write
 * would just trade one wrong value for another. What IS safe and sufficient is
 * to ZERO it: every pointer the guest reads out is then NULL, which callers
 * check, instead of a garbage address that faults. The handles we were given
 * are kept on our side, keyed by the struct EA, so no guest layout is assumed.
 */
#define SAIL_PLAYER_CLEAR   0x200u   /* well clear of the caller's next object */
#define SAIL_ADAPTER_CLEAR  0x100u


static void sail_zero_guest(u32 ea, u32 n)
{
    for (u32 i = 0; i < n; i += 4) vm_write32(ea + i, 0);
}

s32 cellSailPlayerInitialize2(u32 pSelf, u32 pAllocator, u32 pCallback,
                              u32 pUserParam, u32 pAttribute, u32 pResource)
{
    (void)pAttribute; (void)pResource;
    printf("[cellSail] PlayerInitialize2(self=0x%08X alloc=0x%08X cb=0x%08X)\n",
           pSelf, pAllocator, pCallback);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;

    /* PS3_NO_SAIL=1: report that the player cannot be created. On hardware
     * this call spawns the SAIL player's own worker threads, and a title that
     * then waits for one of them to signal readiness will wait forever against
     * a stub that spawns nothing. Failing cleanly lets a title take its
     * "no video" path instead of deadlocking during setup. No decoder on this
     * machine (PS3_SAIL_DECODER=none, or no MPEG-2 decoder in Windows) is the
     * same answer when the title supplies an allocator, i.e. means to play. */
    /* Read by value, not presence: des.ini's Cutscenes=Enable writes
     * PS3_NO_SAIL=0, and that must not skip the movies. */
    { const char* _ns = getenv("PS3_NO_SAIL"); if (_ns && _ns[0] != '0') {
        printf("[cellSail] PS3_NO_SAIL -- reporting player creation failure\n");
        return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    } }

    sail_zero_guest(pSelf, SAIL_PLAYER_CLEAR);

    sail_lock();
    for (int i = 0; i < CELL_SAIL_PLAYER_MAX; i++) {
        if (!s_sail_players[i].in_use) {
            SailPlayer2* p = &s_sail_players[i];
            memset(p, 0, sizeof *p);
            p->in_use       = 1;
            p->self_ea      = pSelf;
            p->allocator_ea = pAllocator;
            p->callback_ea  = pCallback;
            p->arg_ea       = pUserParam;
            for (int k = 0; k < 8; k++)
                if (pAllocator && s_allocs[k].ea == pAllocator) {
                    p->alloc_opd = s_allocs[k].alloc; p->free_opd = s_allocs[k].free;
                    p->alloc_arg = s_allocs[k].arg;
                }
            break;
        }
    }
    sail_unlock();
    return CELL_OK;
}

/* cellSailSoundAdapterInitialize(pSelf, pCallbacks, pArg) -- NID 0x3D0D3B72.
 * Same reasoning: zero it rather than leave the guest reading stale memory.
 * The callbacks (makeup, cleanup, formatChanged) and pArg are kept (fix 71). */
s32 cellSailSoundAdapterInitialize(u32 pSelf, u32 pCallbacks, u32 pArg)
{
    printf("[cellSail] SoundAdapterInitialize(self=0x%08X funcs=0x%08X)\n",
           pSelf, pCallbacks);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_zero_guest(pSelf, SAIL_ADAPTER_CLEAR);
    sail_lock();
    SailAdapter* a = sail_adapter_new(pSelf, 2);
    if (a) {
        a->arg = pArg;
        for (int i = 0; i < 3 && pCallbacks; i++) a->fn[i] = vm_read32(pCallbacks + 4u * (u32)i);
    }
    sail_unlock();
    return CELL_OK;
}

/* cellSailGraphicsAdapterInitialize(pSelf, pCallbacks, pArg)
 *
 * The video-side twin of cellSailSoundAdapterInitialize, and it was missing --
 * so the import returned whatever was in r3 and the guest read an adapter it
 * believed was initialised. Same treatment as the sound adapter: zero the guest
 * struct so every pointer the title reads back is NULL (which callers check)
 * rather than a stale address that faults or is silently followed. The five
 * callbacks (makeup, cleanup, formatChanged, alloc, free) are kept (fix 71). */
s32 cellSailGraphicsAdapterInitialize(u32 pSelf, u32 pCallbacks, u32 pArg)
{
    printf("[cellSail] GraphicsAdapterInitialize(self=0x%08X funcs=0x%08X)\n",
           pSelf, pCallbacks);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    sail_zero_guest(pSelf, SAIL_ADAPTER_CLEAR);
    sail_lock();
    SailAdapter* a = sail_adapter_new(pSelf, 1);
    if (a) {
        a->arg = pArg;
        for (int i = 0; i < 5 && pCallbacks; i++) a->fn[i] = vm_read32(pCallbacks + 4u * (u32)i);
    }
    sail_unlock();
    return CELL_OK;
}

/* cellSailGraphicsAdapterSetPreferredFormat(pSelf, pFormat)
 *
 * It must answer CELL_OK for a valid adapter, because a title that reads an
 * error here concludes its graphics adapter is unusable. The format is noted;
 * frames are always the stream's size in tightly packed RGBA. */
s32 cellSailGraphicsAdapterSetPreferredFormat(u32 pSelf, u32 pFormat)
{
    printf("[cellSail] GraphicsAdapterSetPreferredFormat(self=0x%08X fmt=0x%08X)\n",
           pSelf, pFormat);
    if (!pSelf) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    SailAdapter* a = sail_adapter(pSelf);
    if (a && pFormat) {
        a->pref_coding = (s8)vm_read8(pFormat);
        a->pref_w = (s16)vm_read16(pFormat + 4); a->pref_h = (s16)vm_read16(pFormat + 6);
        a->pref_pitch = (s32)vm_read32(pFormat + 8);
    }
    return CELL_OK;
}

/* Movie clock in 90 kHz ticks: host time since Start (frozen while paused),
 * shifted by PS3_SAIL_AV_MS. Never guest time -- the guest clock runs scaled in
 * the 60 fps modes. */
static int64_t sail_clock(SailPlayer2* p)
{
    static int av_ms = 0x7FFFFFFF;
    if (av_ms == 0x7FFFFFFF) { const char* e = getenv("PS3_SAIL_AV_MS"); av_ms = e ? atoi(e) : 0; }
    const uint64_t now = p->paused && p->paused_at_us ? p->paused_at_us : sail_now_us();
    return p->start_pts + (int64_t)((now - p->t0_us) * 9 / 100) - (int64_t)av_ms * 90;
}

/* End of the movie: SOURCE_EOS, then back to OPENED (the title then closes it,
 * or starts it again -- Demon's Souls loops its title movie that way). */
static void sail_check_eos(int slot)
{
    SailPlayer2* p = &s_sail_players[slot];
    if (!p->running || p->eos_sent || !p->eng) return;
    if (!sail_engine_finished(p->eng)) {
        /* Audio still buffered: wait for the sound adapter to drain it, unless the
         * pictures are done and the clock is a second past the movie's end (a
         * title that stopped pulling sound must still see the end). */
        SailDescriptor* d = sail_desc(p->desc_ea);
        const int64_t end = d ? d->mi.end_pts : 0;
        if (!end || !sail_engine_video_done(p->eng) || sail_clock(p) < end + 90000) return;
    }
    p->eos_sent = 1;
    p->running = 0;
    SAIL_LOG("[cellSail] end of stream\n");
    sail_notify(slot, SAIL_EV_SOURCE_EOS, 0, 0, 0);
    sail_state(slot, SAIL_ST_STOP_TRANSITION);
    sail_state(slot, SAIL_ST_OPENED);
}

/* cellSailGraphicsAdapterGetFrame(pSelf, pInfo): the next due frame, copied
 * into the next of the title's buffers. FrameInfo {be32 buffer, be32 session,
 * be32 tag, be32 status, be64 pts}. No new frame due yet = the last one again:
 * Demon's Souls draws the movie only on game frames where this succeeds (+0x7B4
 * in its player), so at 50/60 fps an "empty" here was a black frame 2 times in 5. */
s32 cellSailGraphicsAdapterGetFrame(u32 pSelf, u32 pInfo)
{
    sail_lock();
    SailPlayer2* p = sail_player_of_adapter(pSelf, 1);
    if (!p || !p->eng || !p->running || !p->nfb || !pInfo) {
        if (p) sail_check_eos((int)(p - s_sail_players));
        sail_unlock();
        return (s32)SAIL_ERR_EMPTY;
    }
    const int slot = (int)(p - s_sail_players);
    const int64_t clock = sail_clock(p);
    const u32 buf = p->fb[p->fb_next % p->nfb];
    SailDescriptor* d = sail_desc(p->desc_ea);
    int64_t pts = 0;
    s32 r = (s32)SAIL_ERR_EMPTY;
    if (!p->paused && sail_engine_take_frame(p->eng, clock, buf, (u32)(d ? d->mi.width : 1280) * 4u, &pts)) {
        p->fb_next++;
        vm_write32(pInfo + 0, buf);
        vm_write32(pInfo + 4, p->session);
        vm_write32(pInfo + 8, ++p->vtag);
        vm_write32(pInfo + 12, 0);
        vm_write32(pInfo + 16, (u32)((u64)pts >> 32));
        vm_write32(pInfo + 20, (u32)pts);
        p->last_buf = buf; p->last_pts = pts;
        r = CELL_OK;
    } else {
        sail_check_eos(slot);
        if (p->running && p->last_buf) {
            vm_write32(pInfo + 0, p->last_buf);
            vm_write32(pInfo + 4, p->session);
            vm_write32(pInfo + 8, ++p->vtag);
            vm_write32(pInfo + 12, 0);
            vm_write32(pInfo + 16, (u32)((u64)p->last_pts >> 32));
            vm_write32(pInfo + 20, (u32)p->last_pts);
            p->repeats++;
            r = CELL_OK;
        }
    }
    if (sail_log_on() && sail_now_us() - p->log_us >= 1000000ull && p->eng) {
        unsigned shown, dropped, queued, pcm_ms, under;
        sail_engine_stats(p->eng, &shown, &dropped, &queued, &pcm_ms, &under);
        fprintf(stderr, "[cellSail] clock %.2f s: shown %u dropped %u queued %u pcm %u ms underruns %u gpu tag %u/%u "
                "sound pulls %u (%.2f s real) repeats %u\n",
                (double)(clock - p->start_pts) / 90000.0, shown, dropped, queued, pcm_ms, under,
                p->gpu_tag, p->vtag, p->snd_pulls, (double)p->snd_real / 48000.0, p->repeats);
        p->log_us = sail_now_us();
    }
    sail_unlock();
    return r;
}

/* cellSailGraphicsAdapterGetFormat(pSelf, pFormat) */
s32 cellSailGraphicsAdapterGetFormat(u32 pSelf, u32 pFormat)
{
    sail_lock();
    SailPlayer2* p = sail_player_of_adapter(pSelf, 1);
    if (p && pFormat) sail_write_vfmt(p, pFormat);
    sail_unlock();
    return p ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
}

/* cellSailGraphicsAdapterUpdateAvSync(pSelf, tag, flipTime): how far the GPU got. */
s32 cellSailGraphicsAdapterUpdateAvSync(u32 pSelf, u32 tag, u64 flipTime)
{
    (void)flipTime;
    SailPlayer2* p = sail_player_of_adapter(pSelf, 1);
    if (p && tag > p->gpu_tag) p->gpu_tag = tag;
    return CELL_OK;
}

/* cellSailGraphicsAdapterPtsToTimePosition(pSelf, pts, pPosition): microseconds. */
s32 cellSailGraphicsAdapterPtsToTimePosition(u32 pSelf, u64 pts, u32 pPos)
{
    SailPlayer2* p = sail_player_of_adapter(pSelf, 1);
    const int64_t base = p ? p->start_pts : 90000;
    const u64 us = (s64)pts > base ? ((u64)((s64)pts - base)) * 100 / 9 : 0;
    if (pPos) { vm_write32(pPos, (u32)(us >> 32)); vm_write32(pPos + 4, (u32)us); }
    return CELL_OK;
}

/* cellSailGraphicsAdapterFinalize(pSelf): frame buffers back, then cleanup. */
s32 cellSailGraphicsAdapterFinalize(u32 pSelf)
{
    sail_lock();
    SailAdapter* a = sail_adapter(pSelf);
    SailPlayer2* p = sail_player_of_adapter(pSelf, 1);
    if (a && p && p->nfb && a->fn[4] && p->fb_arr_ea)
        ppu_guest_call(a->fn[4], a->arg, (u64)p->nfb, p->fb_arr_ea, 0, 0, 0, 0, 0);
    if (p) p->nfb = 0;
    if (a && a->fn[1]) ppu_guest_call(a->fn[1], a->arg, 0, 0, 0, 0, 0, 0, 0);
    if (a) a->in_use = 0;
    sail_unlock();
    return CELL_OK;
}

/* cellSailSoundAdapterGetFrame(pSelf, samples, pInfo): the next `samples` sample
 * frames (at most 2048) in the next PCM slot. Always hands a buffer back --
 * silence while not playing -- because the title's voice treats a null buffer as
 * the end of its data. */
s32 cellSailSoundAdapterGetFrame(u32 pSelf, u32 samples, u32 pInfo)
{
    sail_lock();
    SailPlayer2* p = sail_player_of_adapter(pSelf, 2);
    if (!p || !p->pcm_ea || !p->pcm_tmp || !pInfo || p->pcm_ch <= 0) {
        sail_unlock();
        return (s32)SAIL_ERR_EMPTY;
    }
    if (samples > 2048) samples = 2048;
    const int ch = p->pcm_ch;
    const int live = p->running && !p->paused && p->eng;
    p->snd_pulls++;
    if (live) p->snd_real += (unsigned)sail_engine_pull_pcm(p->eng, p->pcm_tmp, (int)samples);
    else memset(p->pcm_tmp, 0, (size_t)samples * ch * 2);
    if (p->muted) memset(p->pcm_tmp, 0, (size_t)samples * ch * 2);
    const u32 dst = p->pcm_ea + (u32)(p->pcm_next % p->pcm_slots) * p->pcm_slot_bytes;
    p->pcm_next++;
    const int n = (int)samples * ch;
    if (sail_pcm_s16()) {
        for (int i = 0; i < n; i++) vm_write16(dst + 2u * (u32)i, (u16)p->pcm_tmp[i]);
    } else {
        for (int i = 0; i < n; i++) {
            const float f = (float)p->pcm_tmp[i] / 32768.0f;
            u32 bits; memcpy(&bits, &f, 4);
            vm_write32(dst + 4u * (u32)i, bits);
        }
    }
    const int64_t pts = p->eng ? sail_clock(p) : 0;
    vm_write32(pInfo + 0, dst);
    vm_write32(pInfo + 4, p->session);
    vm_write32(pInfo + 8, ++p->atag);
    vm_write32(pInfo + 12, 0);
    vm_write32(pInfo + 16, (u32)((u64)pts >> 32));
    vm_write32(pInfo + 20, (u32)pts);
    if (live) sail_check_eos((int)(p - s_sail_players));
    sail_unlock();
    return CELL_OK;
}

/* cellSailSoundAdapterGetFormat(pSelf, pFormat) */
s32 cellSailSoundAdapterGetFormat(u32 pSelf, u32 pFormat)
{
    sail_lock();
    SailPlayer2* p = sail_player_of_adapter(pSelf, 2);
    if (p && pFormat) sail_write_afmt(p, pFormat);
    sail_unlock();
    return p ? CELL_OK : (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
}

s32 cellSailSoundAdapterUpdateAvSync(u32 pSelf, u32 tag, u64 time) { (void)pSelf; (void)tag; (void)time; return CELL_OK; }

/* cellSailSoundAdapterFinalize(pSelf): cleanup callback. */
s32 cellSailSoundAdapterFinalize(u32 pSelf)
{
    sail_lock();
    SailAdapter* a = sail_adapter(pSelf);
    if (a && a->fn[1]) ppu_guest_call(a->fn[1], a->arg, 0, 0, 0, 0, 0, 0, 0);
    if (a) a->in_use = 0;
    sail_unlock();
    return CELL_OK;
}

s32 cellSailMemAllocatorInitialize(CellSailMemAllocator* allocator,
                                     CellSailMemAllocatorFuncs* pFuncs, u32 pArg)
{
    /* Both parameters are GUEST addresses, and both structs live in GUEST
     * memory with 32-bit big-endian pointers. Dereferencing them as host
     * structs was wrong twice over: the address was never translated, and the
     * host struct has 64-bit fields, so even the offsets did not line up. The
     * values stored here are guest OPD addresses that SAIL calls back into.
     * The funcs table is often a stack temporary, so the OPDs are copied, and
     * kept with pArg (fix 71: the player allocates its guest memory with them). */
    u32 alloc_ea = (u32)(uintptr_t)allocator;
    u32 funcs_ea = (u32)(uintptr_t)pFuncs;
    printf("[cellSail] MemAllocatorInitialize(allocator=0x%08X funcs=0x%08X arg=0x%08X)\n",
           alloc_ea, funcs_ea, pArg);
    if (!alloc_ea) return (s32)CELL_SAIL_ERROR_INVALID_ARGUMENT;
    if (funcs_ea) {
        const u32 fa = vm_read32(funcs_ea + 0), ff = vm_read32(funcs_ea + 4);
        vm_write32(alloc_ea + 0, fa);   /* pAlloc */
        vm_write32(alloc_ea + 4, ff);   /* pFree  */
        sail_lock();
        int k = 0;
        while (k < 8 && s_allocs[k].ea && s_allocs[k].ea != alloc_ea) k++;
        if (k < 8) { s_allocs[k].ea = alloc_ea; s_allocs[k].alloc = fa; s_allocs[k].free = ff; s_allocs[k].arg = pArg; }
        sail_unlock();
    }
    return CELL_OK;
}
