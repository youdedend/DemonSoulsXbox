/*
 * ps3recomp - host playback engine behind cellSail (Demon's Souls NOTES fix 71)
 *
 * Two threads per playing movie:
 *   reader  -- reads the PAMF in 64 KB chunks from the first pack, demuxes it
 *              (sail_mpegps) into a queue of coded pictures and a PCM ring;
 *   decoder -- runs the pictures through vdec_mf (Media Foundation MPEG-2) and
 *              converts each displayed picture to RGBA into a ring of frames.
 * The title's threads only copy: a due frame into its graphics buffer
 * (sail_engine_take_frame) and samples into its sound buffer (sail_engine_pull_pcm).
 * Every queue is bounded, so a stalled title stalls the threads, not memory.
 *
 * Display timestamps: an MPEG-2 PAMF carries one PTS per GOP and the video is
 * constant-rate, so frame n is shown at start_pts + n * frame_ticks (the
 * sequence header's rate: 3003 ticks at 29.97 fps), the same grid the LPCM
 * (sample k at start_pts + k * 90000 / 48000) is on.
 */
#include "sail_engine.h"
#include "sail_mpegps.h"
#include "vdec_mf.h"
#include "../guest_struct.h"   /* vm_memcpy_to */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The engine runs on every host: on Windows over Win32 and Media Foundation,
 * elsewhere over the POSIX forms of the same calls (runtime/platform/
 * win32_compat.h) and libavcodec (vdec_mf.c's non-Windows half). Without a
 * decoder, sail_engine_decoder_available() is 0 and cellSail keeps its
 * no-playback path. */
#if 1
#ifdef _WIN32
#include <windows.h>
#include <objbase.h>   /* CoInitializeEx */
#else
#include "../../runtime/platform/win32_compat.h"
#define COINIT_MULTITHREADED 0
#define CoInitializeEx(r, f) ((void)(r), (void)(f))   /* COM is Media Foundation's alone */
#define CoUninitialize()     ((void)0)
#define _fseeki64(f, o, w)   fseeko((f), (off_t)(o), (w))   /* 64-bit seek */
#endif

#define SAIL_FRAMES      6                 /* decoded RGBA frames held (3.6 MB each at 720p) */
#define SAIL_AU_MAX      240               /* coded pictures queued (8 s) */
#define SAIL_AU_BYTES    (24u << 20)
#define SAIL_PCM_SECONDS 4

typedef struct { uint8_t* data; size_t n; } sail_au;

struct sail_engine {
    sail_movie_info mi;
    CRITICAL_SECTION lk;
    CONDITION_VARIABLE cv;          /* any queue changed / abort */
    HANDLE th_read, th_dec;
    volatile LONG abort;

    /* reader -> decoder */
    sail_au au[SAIL_AU_MAX];
    int au_head, au_count;
    size_t au_bytes;
    int read_eof;

    /* decoder -> title */
    uint8_t* frame[SAIL_FRAMES];
    int64_t frame_pts[SAIL_FRAMES];
    int fr_head, fr_count;
    int64_t next_pts;               /* display PTS of the next decoded frame */
    int dec_done;
    int dec_failed;   /* the decoder would not open: the movie ends at once */
    int frame_ticks;
    int w, h;

    /* reader -> title (LPCM, big-endian s16 bytes as stored) */
    uint8_t* pcm;
    size_t pcm_cap, pcm_head, pcm_count;

    sail_ps* ps;
    unsigned shown, dropped, underruns;
};

/* ---------------------------------------------------------------------------
 * Header
 * -----------------------------------------------------------------------*/
static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }

int sail_movie_probe(const char* host_path, sail_movie_info* out, uint8_t* hdr2048)
{
    memset(out, 0, sizeof *out);
    uint8_t h[2048];
    FILE* f = fopen(host_path, "rb");
    if (!f) return 0;
    const size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (hdr2048) memcpy(hdr2048, h, got < sizeof h ? got : sizeof h);
    if (got < sizeof h || memcmp(h, "PAMF", 4)) return 0;
    snprintf(out->path, sizeof out->path, "%s", host_path);
    out->data_off  = (uint64_t)be32(h + 0x08) * 2048u;
    out->data_size = (uint64_t)be32(h + 0x0C) * 2048u;
    out->start_pts = ((int64_t)be16(h + 0x56) << 32) | be32(h + 0x58);
    out->end_pts   = ((int64_t)be16(h + 0x5C) << 32) | be32(h + 0x5E);
    out->width = 1280; out->height = 720;
    int video = 0;
    const int n = h[0x6D];
    for (int i = 0; i < n && 0x88 + i * 0x30 + 0x30 <= 2048; i++) {
        const uint8_t* e = h + 0x88 + i * 0x30;
        if (e[0] == 0x02 && !video) {                        /* MPEG-2 video */
            video = 1;
            const int w = (int)be16(e + 0x1C), hh = (int)be16(e + 0x1E);   /* 0x19/0x1B: macroblocks */
            if (w > 0 && w <= 1920 && hh > 0 && hh <= 1080) { out->width = w; out->height = hh; }
        } else if (e[0] == 0x80 && !out->audio_channels) {   /* LPCM */
            out->audio_channels = e[0x12];
            out->audio_subid = e[5];
        }
    }
    if (out->audio_channels < 0 || out->audio_channels > 8) out->audio_channels = 0;
    return video && out->data_off >= 2048;
}

int sail_engine_decoder_available(void) { return vdec_mf_probe(); }

/* ---------------------------------------------------------------------------
 * Reader thread
 * -----------------------------------------------------------------------*/
static void sail_on_au(void* user, const uint8_t* au, size_t n, int64_t pts90k)
{
    (void)pts90k;   /* one PTS per GOP: display times come from the frame count */
    sail_engine* e = (sail_engine*)user;
    uint8_t* copy = (uint8_t*)malloc(n);
    if (!copy) return;
    memcpy(copy, au, n);
    EnterCriticalSection(&e->lk);
    while (!e->abort && !e->dec_failed && (e->au_count == SAIL_AU_MAX || e->au_bytes + n > SAIL_AU_BYTES))
        SleepConditionVariableCS(&e->cv, &e->lk, INFINITE);
    if (e->abort || e->dec_failed) { LeaveCriticalSection(&e->lk); free(copy); return; }
    const int slot = (e->au_head + e->au_count) % SAIL_AU_MAX;
    e->au[slot].data = copy; e->au[slot].n = n;
    e->au_count++; e->au_bytes += n;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
}

static void sail_on_pcm(void* user, const uint8_t* pcm, size_t n)
{
    sail_engine* e = (sail_engine*)user;
    if (!e->pcm) return;
    while (n) {
        EnterCriticalSection(&e->lk);
        while (!e->abort && e->pcm_count == e->pcm_cap)
            SleepConditionVariableCS(&e->cv, &e->lk, INFINITE);
        if (e->abort) { LeaveCriticalSection(&e->lk); return; }
        size_t room = e->pcm_cap - e->pcm_count, take = n < room ? n : room;
        for (size_t i = 0; i < take; i++)
            e->pcm[(e->pcm_head + e->pcm_count + i) % e->pcm_cap] = pcm[i];
        e->pcm_count += take; pcm += take; n -= take;
        WakeAllConditionVariable(&e->cv);
        LeaveCriticalSection(&e->lk);
    }
}

static DWORD WINAPI sail_reader(LPVOID arg)
{
    sail_engine* e = (sail_engine*)arg;
    FILE* f = fopen(e->mi.path, "rb");
    if (f && _fseeki64(f, (long long)e->mi.data_off, SEEK_SET) == 0) {
        enum { CHUNK = 64 * 1024 };
        uint8_t* buf = (uint8_t*)malloc(CHUNK);
        uint64_t left = e->mi.data_size ? e->mi.data_size : ~0ull;
        while (buf && !e->abort && left) {
            const size_t want = left < CHUNK ? (size_t)left : CHUNK;
            const size_t got = fread(buf, 1, want, f);
            if (got < 2048) break;
            if (sail_ps_feed(e->ps, buf, got - got % 2048) < 0) break;
            left -= got;
        }
        if (!e->abort) sail_ps_flush(e->ps);
        free(buf);
    }
    if (f) fclose(f);
    EnterCriticalSection(&e->lk);
    e->read_eof = 1;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Decoder thread
 * -----------------------------------------------------------------------*/
static inline uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* I420 (limited range, BT.709) -> R,G,B,A bytes, the layout the title reads with
 * texture remap 0xA993 (alpha forced). Same coefficients as vdec_store_picture. */
static void sail_i420_to_rgba(uint8_t* dst, int w, int h, const uint8_t* py, const uint8_t* pu,
                              const uint8_t* pv, int ys, int cs)
{
    const int cy = 76309, rv = 117489, gu = 13954, gv = 34925, bu = 138438;
    for (int y = 0; y < h; y++) {
        const uint8_t* ly = py + (size_t)y * ys;
        const uint8_t* lu = pu + (size_t)(y / 2) * cs;
        const uint8_t* lv = pv + (size_t)(y / 2) * cs;
        uint8_t* o = dst + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            const int yy = (ly[x] - 16) * cy + 32768, u = lu[x >> 1] - 128, v = lv[x >> 1] - 128;
            o[0] = clamp8((yy + rv * v) >> 16);
            o[1] = clamp8((yy - gu * u - gv * v) >> 16);
            o[2] = clamp8((yy + bu * u) >> 16);
            o[3] = 0xFF;
            o += 4;
        }
    }
}

static void sail_on_frame(void* user, const uint8_t* y, const uint8_t* u, const uint8_t* v,
                          int ystride, int cstride, int w, int h, int64_t pts90k)
{
    (void)pts90k;
    sail_engine* e = (sail_engine*)user;
    if (w != e->w || h != e->h) {   /* the frames are sized for the header's picture */
        static int said;
        if (!said) { said = 1; fprintf(stderr, "[sail] decoded %dx%d, expected %dx%d -- frame skipped\n",
                                       w, h, e->w, e->h); }
        return;
    }
    EnterCriticalSection(&e->lk);
    while (!e->abort && e->fr_count == SAIL_FRAMES)
        SleepConditionVariableCS(&e->cv, &e->lk, INFINITE);
    if (e->abort) { LeaveCriticalSection(&e->lk); return; }
    const int slot = (e->fr_head + e->fr_count) % SAIL_FRAMES;
    LeaveCriticalSection(&e->lk);
    /* The slot is past the readers' end and only this thread fills slots. */
    sail_i420_to_rgba(e->frame[slot], w, h, y, u, v, ystride, cstride);
    EnterCriticalSection(&e->lk);
    e->frame_pts[slot] = e->next_pts;
    e->next_pts += e->frame_ticks;
    e->fr_count++;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
}

static DWORD WINAPI sail_decoder(LPVOID arg)
{
    sail_engine* e = (sail_engine*)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);   /* Media Foundation needs COM on this thread */
    vdec_mf* d = NULL;
    for (;;) {
        sail_au au = { NULL, 0 };
        EnterCriticalSection(&e->lk);
        while (!e->abort && !e->au_count && !e->read_eof)
            SleepConditionVariableCS(&e->cv, &e->lk, INFINITE);
        if (!e->abort && e->au_count) {
            au = e->au[e->au_head];
            e->au_head = (e->au_head + 1) % SAIL_AU_MAX;
            e->au_count--; e->au_bytes -= au.n;
            WakeAllConditionVariable(&e->cv);
        }
        const int stop = e->abort || (!au.data && e->read_eof);
        LeaveCriticalSection(&e->lk);
        if (au.data) {
            if (!d) {   /* the sequence header is known once the first picture is demuxed */
                size_t sn = 0;
                const uint8_t* sh = sail_ps_seq_header(e->ps, &sn);
                const int frc = sail_ps_frame_rate_code(e->ps);
                static const int ticks[9] = { 3003, 3754, 3750, 3600, 3003, 3000, 1800, 1502, 1500 };
                EnterCriticalSection(&e->lk);
                e->frame_ticks = (frc >= 1 && frc <= 8) ? ticks[frc] : 3003;
                LeaveCriticalSection(&e->lk);
                d = vdec_mf_open(e->w, e->h, sh, sn, frc);
                if (!d) {
                    fprintf(stderr, "[sail] MPEG-2 decoder open failed -- movie ends\n");
                    free(au.data);
                    EnterCriticalSection(&e->lk);
                    e->dec_failed = 1;
                    WakeAllConditionVariable(&e->cv);
                    LeaveCriticalSection(&e->lk);
                    break;
                }
            }
            vdec_mf_decode(d, au.data, au.n, -1, sail_on_frame, e);
            free(au.data);
        }
        if (stop) break;
    }
    if (d) {
        if (!e->abort) vdec_mf_drain(d, sail_on_frame, e);
        vdec_mf_close(d);
    }
    EnterCriticalSection(&e->lk);
    e->dec_done = 1;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
    CoUninitialize();
    return 0;
}

/* ---------------------------------------------------------------------------
 * Lifetime
 * -----------------------------------------------------------------------*/
sail_engine* sail_engine_create(const sail_movie_info* mi)
{
    sail_engine* e = (sail_engine*)calloc(1, sizeof *e);
    if (!e) return NULL;
    e->mi = *mi;
    e->w = mi->width; e->h = mi->height;
    e->frame_ticks = 3003;
    InitializeCriticalSection(&e->lk);
    InitializeConditionVariable(&e->cv);
    for (int i = 0; i < SAIL_FRAMES; i++) {
        e->frame[i] = (uint8_t*)malloc((size_t)e->w * e->h * 4);
        if (!e->frame[i]) { sail_engine_destroy(e); return NULL; }
    }
    if (mi->audio_channels > 0) {
        e->pcm_cap = (size_t)48000 * SAIL_PCM_SECONDS * mi->audio_channels * 2;
        e->pcm = (uint8_t*)malloc(e->pcm_cap);
    }
    return e;
}

static void sail_join(sail_engine* e)
{
    if (!e->th_read && !e->th_dec) return;
    EnterCriticalSection(&e->lk);
    InterlockedExchange(&e->abort, 1);
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
    HANDLE hs[2]; DWORD n = 0;
    if (e->th_read) hs[n++] = e->th_read;
    if (e->th_dec) hs[n++] = e->th_dec;
    if (WaitForMultipleObjects(n, hs, TRUE, 3000) == WAIT_TIMEOUT)
        fprintf(stderr, "[sail] playback threads did not stop within 3 s\n");
    for (DWORD i = 0; i < n; i++) CloseHandle(hs[i]);
    e->th_read = e->th_dec = NULL;
    for (int i = 0; i < e->au_count; i++) free(e->au[(e->au_head + i) % SAIL_AU_MAX].data);
    e->au_head = e->au_count = 0; e->au_bytes = 0;
    if (e->ps) { sail_ps_destroy(e->ps); e->ps = NULL; }
}

void sail_engine_start(sail_engine* e)
{
    if (!e) return;
    sail_join(e);
    e->abort = 0;
    e->read_eof = 0; e->dec_done = 0; e->dec_failed = 0;
    e->fr_head = e->fr_count = 0;
    e->next_pts = e->mi.start_pts;
    e->pcm_head = e->pcm_count = 0;
    sail_ps_cb cb = { sail_on_au, sail_on_pcm, e };
    e->ps = sail_ps_create(&cb, e->mi.audio_subid ? e->mi.audio_subid : 0x40);
    if (!e->ps) { e->read_eof = e->dec_done = 1; return; }
    e->th_read = CreateThread(NULL, 0, sail_reader, e, 0, NULL);
    e->th_dec = CreateThread(NULL, 0, sail_decoder, e, 0, NULL);
    if (e->th_read) SetThreadDescription(e->th_read, L"sail_reader");
    if (e->th_dec) SetThreadDescription(e->th_dec, L"sail_decoder");
}

void sail_engine_stop(sail_engine* e)
{
    if (!e) return;
    sail_join(e);
    e->fr_head = e->fr_count = 0;
    e->pcm_head = e->pcm_count = 0;
    e->read_eof = e->dec_done = 1;
}

void sail_engine_destroy(sail_engine* e)
{
    if (!e) return;
    sail_join(e);
    for (int i = 0; i < SAIL_FRAMES; i++) free(e->frame[i]);
    free(e->pcm);
    DeleteCriticalSection(&e->lk);
    free(e);
}

/* ---------------------------------------------------------------------------
 * Title side
 * -----------------------------------------------------------------------*/
int sail_engine_take_frame(sail_engine* e, int64_t clock90k, uint32_t dst_ea, uint32_t pitch,
                           int64_t* pts_out)
{
    if (!e) return 0;
    EnterCriticalSection(&e->lk);
    /* Late frames go when a newer one is already decoded. */
    while (e->fr_count >= 2 && e->frame_pts[(e->fr_head + 1) % SAIL_FRAMES] <= clock90k) {
        e->fr_head = (e->fr_head + 1) % SAIL_FRAMES;
        e->fr_count--; e->dropped++;
        WakeAllConditionVariable(&e->cv);
    }
    if (!e->fr_count || e->frame_pts[e->fr_head] > clock90k + e->frame_ticks / 2) {
        LeaveCriticalSection(&e->lk);
        return 0;
    }
    const int slot = e->fr_head;
    const int64_t pts = e->frame_pts[slot];
    LeaveCriticalSection(&e->lk);
    /* The decoder never writes the head slot, so the copy needs no lock. */
    const uint8_t* src = e->frame[slot];
    const uint32_t row = (uint32_t)e->w * 4;
    if (pitch == row) vm_memcpy_to(dst_ea, src, (size_t)row * e->h);
    else for (int y = 0; y < e->h; y++) vm_memcpy_to(dst_ea + (uint32_t)y * pitch, src + (size_t)y * row, row);
    EnterCriticalSection(&e->lk);
    e->fr_head = (e->fr_head + 1) % SAIL_FRAMES;
    e->fr_count--; e->shown++;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
    if (pts_out) *pts_out = pts;
    return 1;
}

int sail_engine_pull_pcm(sail_engine* e, int16_t* out, int frames)
{
    const int ch = e ? e->mi.audio_channels : 0;
    if (!e || ch <= 0 || !e->pcm) { if (out && ch > 0) memset(out, 0, (size_t)frames * ch * 2); return 0; }
    const size_t want = (size_t)frames * ch * 2;
    EnterCriticalSection(&e->lk);
    size_t take = e->pcm_count < want ? e->pcm_count : want;
    take -= take % ((size_t)ch * 2);
    for (size_t i = 0; i < take; i += 2) {
        const uint8_t hi = e->pcm[(e->pcm_head + i) % e->pcm_cap];
        const uint8_t lo = e->pcm[(e->pcm_head + i + 1) % e->pcm_cap];
        out[i / 2] = (int16_t)(uint16_t)(hi << 8 | lo);   /* LPCM is big-endian */
    }
    e->pcm_head = (e->pcm_head + take) % e->pcm_cap;
    e->pcm_count -= take;
    if (take < want && !(e->read_eof && !e->pcm_count)) e->underruns++;
    WakeAllConditionVariable(&e->cv);
    LeaveCriticalSection(&e->lk);
    if (take < want) memset((uint8_t*)out + take, 0, want - take);
    return (int)(take / ((size_t)ch * 2));
}

int sail_engine_finished(sail_engine* e)
{
    if (!e) return 1;
    EnterCriticalSection(&e->lk);
    /* The audio tail matters: the title closes the stream on EOS, and an LPCM
     * track a little longer than the pictures was cut off. Less than one sample
     * frame left counts as drained. */
    const size_t fb = (size_t)(e->mi.audio_channels > 0 ? e->mi.audio_channels : 1) * 2;
    const int done = e->dec_failed ||
                     (e->read_eof && e->dec_done && !e->fr_count && (!e->pcm || e->pcm_count < fb));
    LeaveCriticalSection(&e->lk);
    return done;
}

int sail_engine_video_done(sail_engine* e)
{
    if (!e) return 1;
    EnterCriticalSection(&e->lk);
    const int done = e->dec_failed || (e->read_eof && e->dec_done && !e->fr_count);
    LeaveCriticalSection(&e->lk);
    return done;
}

int sail_engine_frame_ticks(const sail_engine* e) { return e ? e->frame_ticks : 3003; }

void sail_engine_stats(sail_engine* e, unsigned* shown, unsigned* dropped, unsigned* queued,
                       unsigned* pcm_ms, unsigned* underruns)
{
    EnterCriticalSection(&e->lk);
    *shown = e->shown; *dropped = e->dropped; *queued = (unsigned)e->fr_count;
    *pcm_ms = e->mi.audio_channels ? (unsigned)(e->pcm_count / ((size_t)e->mi.audio_channels * 2) / 48) : 0;
    *underruns = e->underruns;
    LeaveCriticalSection(&e->lk);
}

#else   /* unused: kept for a build that leaves the engine out */

int sail_movie_probe(const char* p, sail_movie_info* o, uint8_t* h) { (void)p; (void)h; memset(o, 0, sizeof *o); return 0; }
int sail_engine_decoder_available(void) { return 0; }
sail_engine* sail_engine_create(const sail_movie_info* mi) { (void)mi; return NULL; }
void sail_engine_start(sail_engine* e) { (void)e; }
void sail_engine_stop(sail_engine* e) { (void)e; }
void sail_engine_destroy(sail_engine* e) { (void)e; }
int sail_engine_take_frame(sail_engine* e, int64_t c, uint32_t d, uint32_t p, int64_t* o) { (void)e; (void)c; (void)d; (void)p; (void)o; return 0; }
int sail_engine_pull_pcm(sail_engine* e, int16_t* o, int f) { (void)e; (void)o; (void)f; return 0; }
int sail_engine_finished(sail_engine* e) { (void)e; return 1; }
int sail_engine_video_done(sail_engine* e) { (void)e; return 1; }
int sail_engine_frame_ticks(const sail_engine* e) { (void)e; return 3003; }
void sail_engine_stats(sail_engine* e, unsigned* a, unsigned* b, unsigned* c, unsigned* d, unsigned* f) { (void)e; *a = *b = *c = *d = *f = 0; }

#endif
