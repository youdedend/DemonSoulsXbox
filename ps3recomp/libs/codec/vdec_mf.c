/*
 * ps3recomp - MPEG-2 video decoder through Windows Media Foundation
 * (see vdec_mf.h; Demon's Souls NOTES fix 71)
 *
 * The decoder is whatever MFTEnumEx returns first for MPEG-2 video among the
 * synchronous, in-process, software MFTs -- on a stock Windows that is the
 * "Microsoft MPEG Video Decoder MFT" in msmpeg2vdec.dll. No D3D device
 * manager is given to it, so it decodes on the CPU into system memory,
 * which is what the guest copy wants anyway.
 *
 * Plain C: the libs/codec .c files are globbed into the runtime but .cpp
 * files are not, and
 * the MF headers' C++ conveniences (MFSetAttributeSize & co.) are replaced
 * by packing the UINT64 attributes by hand.
 */

#include "vdec_mf.h"

#ifdef _WIN32

#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Output layouts we can turn into I420 planes, best first. I420 and IYUV
 * are the same bytes under two FOURCCs; YV12 only swaps the chroma planes;
 * NV12 (what the Microsoft decoder offers first) needs a deinterleave. */
enum { OUT_NONE = 0, OUT_NV12 = 1, OUT_YV12 = 2, OUT_I420 = 3 };

/* Output samples kept for reuse (the Microsoft decoder needs one). Past
 * this many busy ones, extra samples are allocated per frame and released
 * after. */
#define MF_POOL_MAX 16

/* Sample time of a recycled output sample until the MFT stamps it. */
#define MF_NO_TIME ((LONGLONG)0x8000000000000001LL)

struct vdec_mf {
    IMFTransform* t;
    int           req_w, req_h;     /* what the caller opened with */
    UINT32        fr_num, fr_den;
    int64_t       frame_ticks;      /* one frame in 90 kHz ticks */
    LONGLONG      frame_100ns;      /* the same in MF's 100 ns units */

    /* Current output type (re-read on MF_E_TRANSFORM_STREAM_CHANGE). */
    int           out_kind;
    int           out_w, out_h;     /* MF_MT_FRAME_SIZE: the plane geometry */
    int           out_stride;       /* MF_MT_DEFAULT_STRIDE, for 1-D buffers */
    int           crop_x, crop_y;   /* MF_MT_MINIMUM_DISPLAY_APERTURE */
    int           disp_w, disp_h;   /* what the callback is told */
    int           provides_samples; /* MFT_OUTPUT_STREAM_PROVIDES_SAMPLES */
    DWORD         out_cb;           /* bytes per output sample */
    /* Our output samples, when the MFT does not provide its own. The
     * Microsoft decoder copies each picture out and keeps no reference, so
     * in practice the pool holds one sample; but an MFT may legally keep
     * the samples it fills (AddRef'd), so a sample is reused only once we
     * hold the last reference to it and its buffer. */
    IMFSample*    pool[MF_POOL_MAX];
    int           pool_n;

    uint8_t*      scratch;          /* NV12 -> I420 chroma planes */
    size_t        scratch_n;

    /* Per-stream timestamp state, reset by drain and flush. */
    int           streaming;        /* BEGIN_STREAMING / START_OF_STREAM sent */
    int           discont;          /* mark the next input sample */
    int           have_in_pts;
    int64_t       first_in_pts;
    int           have_last;
    int64_t       last_pts;

    int           warned_short;
    int           logged[8];        /* last output format printed */
    unsigned      frames, extra_allocs; /* for the PS3_SAIL_LOG close line */
};

/* ---------------------------------------------------------------------------
 * Process- and thread-wide setup
 * -----------------------------------------------------------------------*/

/* COM per calling thread. CoInitializeEx is reference counted per thread,
 * so doing it once per thread and never undoing it costs nothing; a thread
 * that is already an STA answers RPC_E_CHANGED_MODE, which is fine for a
 * free-threaded MFT called through raw pointers. */
static void mf_com_thread_init(void)
{
    static _Thread_local int s_done;
    if (!s_done) {
        (void)CoInitializeEx(NULL, COINIT_MULTITHREADED);
        s_done = 1;
    }
}

static INIT_ONCE s_mf_once = INIT_ONCE_STATIC_INIT;
static HRESULT   s_mf_startup_hr = E_FAIL;

static BOOL CALLBACK mf_startup_once(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    (void)once; (void)param; (void)ctx;
    /* NOSOCKET: we never touch network sources. Never paired with
     * MFShutdown -- other decoders may be open until the process exits. */
    s_mf_startup_hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(s_mf_startup_hr))
        printf("[vdec_mf] MFStartup failed: 0x%08lX\n", (unsigned long)s_mf_startup_hr);
    return TRUE;
}

static int mf_ready(void)
{
    mf_com_thread_init();
    InitOnceExecuteOnce(&s_mf_once, mf_startup_once, NULL, NULL);
    return SUCCEEDED(s_mf_startup_hr);
}

/* ---------------------------------------------------------------------------
 * Helpers
 * -----------------------------------------------------------------------*/

/* The sequence header's frame_rate_code (ISO 13818-2 table 6-4). */
static void mf_frame_rate(int code, UINT32* num, UINT32* den)
{
    static const UINT32 t[9][2] = {
        { 30000, 1001 },                 /* 0: forbidden -> assume 29.97 */
        { 24000, 1001 }, { 24, 1 }, { 25, 1 }, { 30000, 1001 },
        { 30, 1 }, { 50, 1 }, { 60000, 1001 }, { 60, 1 },
    };
    if (code < 0 || code > 8) code = 0;
    *num = t[code][0];
    *den = t[code][1];
}

/* MAKEFOURCC is wingdi.h's, and that header is DESKTOP-family (and excluded
 * altogether by WIN32_LEAN_AND_MEAN), so an AppContainer build has no such
 * macro. It is just the little-endian packing of four characters -- define it
 * here rather than pull a desktop header in for one constant. */
#ifndef MAKEFOURCC
#  define MAKEFOURCC(ch0, ch1, ch2, ch3)                     \
     ((DWORD)(BYTE)(ch0) | ((DWORD)(BYTE)(ch1) << 8) |        \
      ((DWORD)(BYTE)(ch2) << 16) | ((DWORD)(BYTE)(ch3) << 24))
#endif

/* Video subtypes are MFVideoFormat_Base with the FOURCC in Data1. Compared
 * this way so we need no extern GUID for I420/IYUV/YV12/NV12. */
static int mf_out_kind(const GUID* sub)
{
    if (memcmp(&sub->Data2, &MFVideoFormat_NV12.Data2,
               sizeof(GUID) - sizeof(sub->Data1)) != 0)
        return OUT_NONE;
    switch (sub->Data1) {
    case MAKEFOURCC('I', '4', '2', '0'):
    case MAKEFOURCC('I', 'Y', 'U', 'V'): return OUT_I420;
    case MAKEFOURCC('Y', 'V', '1', '2'): return OUT_YV12;
    case MAKEFOURCC('N', 'V', '1', '2'): return OUT_NV12;
    default:                             return OUT_NONE;
    }
}

static const char* mf_kind_name(int k)
{
    return k == OUT_I420 ? "I420" : k == OUT_YV12 ? "YV12" :
           k == OUT_NV12 ? "NV12" : "?";
}

static int64_t mf_to_100ns(int64_t pts90k) { return (pts90k * 1000 + 4) / 9; }
static int64_t mf_to_90k(int64_t t100ns)
{
    return t100ns >= 0 ? (t100ns * 9 + 500) / 1000 : -((-t100ns * 9 + 500) / 1000);
}

/* ---------------------------------------------------------------------------
 * Output sample pool
 * -----------------------------------------------------------------------*/

static void mf_pool_clear(vdec_mf* d)
{
    for (int i = 0; i < d->pool_n; i++) IMFSample_Release(d->pool[i]);
    d->pool_n = 0;
}

/* Nobody but the pool holds this sample or its buffer. Release's return
 * value is the only refcount COM exposes; it is exact for these in-process
 * MF objects, and a wrong "busy" answer only costs an allocation. */
static int mf_sample_idle(IMFSample* s)
{
    IMFSample_AddRef(s);
    if (IMFSample_Release(s) != 1) return 0;
    IMFMediaBuffer* b = NULL;
    if (FAILED(IMFSample_GetBufferByIndex(s, 0, &b))) return 0;
    return IMFMediaBuffer_Release(b) == 1;     /* the sample's own reference */
}

static IMFSample* mf_new_sample(DWORD cb)
{
    IMFSample* s = NULL;
    IMFMediaBuffer* buf = NULL;
    HRESULT hr = MFCreateSample(&s);
    if (SUCCEEDED(hr)) hr = MFCreateMemoryBuffer(cb, &buf);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, buf);
    if (buf) IMFMediaBuffer_Release(buf);
    if (FAILED(hr) && s) { IMFSample_Release(s); s = NULL; }
    return s;
}

/* A sample for ProcessOutput, returned with one reference the caller
 * releases after the call (pooled samples keep the pool's own). */
static IMFSample* mf_out_sample(vdec_mf* d)
{
    for (int i = 0; i < d->pool_n; i++) {
        if (mf_sample_idle(d->pool[i])) {
            /* The buffer must look empty again: the Microsoft decoder fails
             * ProcessOutput with E_FAIL when handed a buffer whose current
             * length is still the last frame's 1382400 bytes (that, not a
             * held reference, is why one naively reused sample died at the
             * second output frame). Stale attributes go too; a sample time
             * cannot be removed, so it gets a marker mf_emit reads as "no
             * time". */
            IMFMediaBuffer* b = NULL;
            if (SUCCEEDED(IMFSample_GetBufferByIndex(d->pool[i], 0, &b))) {
                IMFMediaBuffer_SetCurrentLength(b, 0);
                IMFMediaBuffer_Release(b);
            }
            IMFSample_DeleteAllItems(d->pool[i]);
            IMFSample_SetSampleTime(d->pool[i], MF_NO_TIME);
            IMFSample_AddRef(d->pool[i]);
            return d->pool[i];
        }
    }
    IMFSample* s = mf_new_sample(d->out_cb);
    if (s && d->pool_n < MF_POOL_MAX) {
        IMFSample_AddRef(s);
        d->pool[d->pool_n++] = s;
    } else if (s) {
        d->extra_allocs++;
    }
    return s;
}

/* ---------------------------------------------------------------------------
 * Media types
 * -----------------------------------------------------------------------*/

static HRESULT mf_set_input_type(IMFTransform* t, int w, int h, UINT32 num,
                                 UINT32 den, const uint8_t* seq, size_t seq_n)
{
    IMFMediaType* mt = NULL;
    HRESULT hr = MFCreateMediaType(&mt);
    if (FAILED(hr)) return hr;
    IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_MPEG2);
    IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_SIZE, ((UINT64)(UINT32)w << 32) | (UINT32)h);
    IMFMediaType_SetUINT64(mt, &MF_MT_FRAME_RATE, ((UINT64)num << 32) | den);
    IMFMediaType_SetUINT64(mt, &MF_MT_PIXEL_ASPECT_RATIO, ((UINT64)1 << 32) | 1);
    if (seq && seq_n)
        IMFMediaType_SetBlob(mt, &MF_MT_MPEG_SEQUENCE_HEADER, seq, (UINT32)seq_n);
    hr = IMFTransform_SetInputType(t, 0, mt, 0);
    IMFMediaType_Release(mt);
    return hr;
}

/* Pick and set the best output type the MFT offers now, then size our own
 * output sample to it. Called at open and on every stream change. */
static HRESULT mf_select_output(vdec_mf* d)
{
    IMFMediaType* best = NULL;
    int best_kind = OUT_NONE;
    for (DWORD i = 0;; i++) {
        IMFMediaType* mt = NULL;
        HRESULT hr = IMFTransform_GetOutputAvailableType(d->t, 0, i, &mt);
        if (FAILED(hr)) break;                 /* MF_E_NO_MORE_TYPES */
        GUID sub;
        int kind = SUCCEEDED(IMFMediaType_GetGUID(mt, &MF_MT_SUBTYPE, &sub))
                 ? mf_out_kind(&sub) : OUT_NONE;
        if (kind > best_kind) {
            if (best) IMFMediaType_Release(best);
            best = mt;
            best_kind = kind;
        } else {
            IMFMediaType_Release(mt);
        }
    }
    if (!best) return MF_E_INVALIDMEDIATYPE;

    HRESULT hr = IMFTransform_SetOutputType(d->t, 0, best, 0);
    if (FAILED(hr)) { IMFMediaType_Release(best); return hr; }

    UINT64 fs = 0;
    UINT32 stride = 0;
    if (FAILED(IMFMediaType_GetUINT64(best, &MF_MT_FRAME_SIZE, &fs)))
        fs = ((UINT64)(UINT32)d->req_w << 32) | (UINT32)d->req_h;
    d->out_w = (int)(fs >> 32);
    d->out_h = (int)(fs & 0xFFFFFFFFu);
    /* DEFAULT_STRIDE is a signed value stored as UINT32; YUV is top-down,
     * so a negative one would be nonsense -- fall back to the width. */
    d->out_stride = SUCCEEDED(IMFMediaType_GetUINT32(best, &MF_MT_DEFAULT_STRIDE, &stride))
                  && (INT32)stride >= d->out_w ? (int)(INT32)stride : d->out_w;

    /* The visible picture: the aperture when given (a padded surface),
     * else what the caller asked for, never more than the surface. */
    MFVideoArea area;
    UINT32 got = 0;
    d->crop_x = d->crop_y = 0;
    d->disp_w = d->req_w < d->out_w ? d->req_w : d->out_w;
    d->disp_h = d->req_h < d->out_h ? d->req_h : d->out_h;
    if (SUCCEEDED(IMFMediaType_GetBlob(best, &MF_MT_MINIMUM_DISPLAY_APERTURE,
                                       (UINT8*)&area, sizeof(area), &got)) &&
        got == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0 &&
        area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
        area.OffsetX.value + area.Area.cx <= d->out_w &&
        area.OffsetY.value + area.Area.cy <= d->out_h) {
        d->crop_x = area.OffsetX.value & ~1;   /* keep chroma aligned */
        d->crop_y = area.OffsetY.value & ~1;
        d->disp_w = area.Area.cx;
        d->disp_h = area.Area.cy;
    }
    IMFMediaType_Release(best);
    d->out_kind = best_kind;

    MFT_OUTPUT_STREAM_INFO si;
    memset(&si, 0, sizeof(si));
    hr = IMFTransform_GetOutputStreamInfo(d->t, 0, &si);
    if (FAILED(hr)) return hr;
    d->provides_samples = (si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    DWORD need = (DWORD)((size_t)d->out_stride * d->out_h * 3 / 2);
    d->out_cb = si.cbSize > need ? si.cbSize : need;

    /* Old-size samples go; the decoder keeps its own references to any it
     * still uses. New ones are made on demand by mf_out_sample. */
    mf_pool_clear(d);

    size_t cw = (size_t)(d->disp_w + 1) / 2, ch = (size_t)(d->disp_h + 1) / 2;
    if (d->out_kind == OUT_NV12 && d->scratch_n < cw * ch * 2) {
        free(d->scratch);
        d->scratch = (uint8_t*)malloc(cw * ch * 2);
        d->scratch_n = d->scratch ? cw * ch * 2 : 0;
        if (!d->scratch) return E_OUTOFMEMORY;
    }

    /* Logged once per decoder and again only if the format really changes:
     * the Microsoft decoder raises a stream change at its first picture
     * even when the type it then offers is identical. */
    const int fmt[8] = { d->out_kind, d->out_w, d->out_h, d->out_stride,
                         d->crop_x, d->crop_y, d->disp_w, d->disp_h };
    if (memcmp(d->logged, fmt, sizeof(fmt)) != 0) {
        memcpy(d->logged, fmt, sizeof(fmt));
        printf("[vdec_mf] output %s %dx%d stride %d, visible %dx%d at %d,%d, %s samples\n",
               mf_kind_name(d->out_kind), d->out_w, d->out_h, d->out_stride,
               d->disp_w, d->disp_h, d->crop_x, d->crop_y,
               d->provides_samples ? "MFT" : "our");
    }
    return S_OK;
}

/* ---------------------------------------------------------------------------
 * Output
 * -----------------------------------------------------------------------*/

static void mf_emit(vdec_mf* d, IMFSample* s, vdec_mf_frame_fn fn, void* user)
{
    /* Presentation time. The MFT's sample time is only trusted when the
     * caller gave timestamps for this stream; otherwise (and for a sample
     * with no time) the frames are numbered at the stream's frame rate. */
    LONGLONG t100 = 0;
    int64_t pts;
    if (d->have_in_pts && SUCCEEDED(IMFSample_GetSampleTime(s, &t100)) &&
        t100 != MF_NO_TIME)
        pts = mf_to_90k(t100);
    else if (d->have_last)
        pts = d->last_pts + d->frame_ticks;
    else
        pts = d->have_in_pts ? d->first_in_pts : 0;
    d->last_pts = pts;
    d->have_last = 1;

    IMFMediaBuffer* buf = NULL;
    if (FAILED(IMFSample_ConvertToContiguousBuffer(s, &buf))) return;

    BYTE* base = NULL;
    LONG pitch = 0;
    IMF2DBuffer* b2 = NULL;
    int locked2d = 0, locked1d = 0;
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMF2DBuffer, (void**)&b2)) &&
        SUCCEEDED(IMF2DBuffer_Lock2D(b2, &base, &pitch))) {
        locked2d = 1;
    } else {
        DWORD maxlen = 0, cur = 0;
        if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &base, &maxlen, &cur))) {
            locked1d = 1;
            pitch = d->out_stride;
            if ((size_t)cur < (size_t)pitch * d->out_h * 3 / 2) {
                if (!d->warned_short++)
                    printf("[vdec_mf] short output buffer (%lu bytes), frame dropped\n",
                           (unsigned long)cur);
                base = NULL;
            }
        }
    }

    if (base && pitch > 0) {
        const int cw = (d->disp_w + 1) / 2, ch = (d->disp_h + 1) / 2;
        const uint8_t* y = base + (size_t)d->crop_y * pitch + d->crop_x;
        const uint8_t* c0 = base + (size_t)pitch * d->out_h;   /* first chroma plane */
        if (d->out_kind == OUT_NV12) {
            /* Interleaved UV at full pitch: split the visible part. */
            uint8_t* u = d->scratch;
            uint8_t* v = d->scratch + (size_t)cw * ch;
            const uint8_t* uv = c0 + (size_t)(d->crop_y / 2) * pitch + d->crop_x;
            for (int r = 0; r < ch; r++) {
                const uint8_t* src = uv + (size_t)r * pitch;
                uint8_t* du = u + (size_t)r * cw;
                uint8_t* dv = v + (size_t)r * cw;
                for (int x = 0; x < cw; x++) {
                    du[x] = src[2 * x];
                    dv[x] = src[2 * x + 1];
                }
            }
            fn(user, y, u, v, (int)pitch, cw, d->disp_w, d->disp_h, pts);
        } else {
            /* Planar 4:2:0 at half pitch; YV12 stores V before U. */
            const int cp = (int)pitch / 2;
            const uint8_t* c1 = c0 + (size_t)cp * (d->out_h / 2);
            size_t off = (size_t)(d->crop_y / 2) * cp + d->crop_x / 2;
            const uint8_t* u = (d->out_kind == OUT_YV12 ? c1 : c0) + off;
            const uint8_t* v = (d->out_kind == OUT_YV12 ? c0 : c1) + off;
            fn(user, y, u, v, (int)pitch, cp, d->disp_w, d->disp_h, pts);
        }
    }

    if (locked2d) IMF2DBuffer_Unlock2D(b2);
    if (locked1d) IMFMediaBuffer_Unlock(buf);
    if (b2) IMF2DBuffer_Release(b2);
    IMFMediaBuffer_Release(buf);
}

/* ProcessOutput until the MFT wants more input. Returns frames emitted or
 * a negative HRESULT. */
static int mf_pump(vdec_mf* d, vdec_mf_frame_fn fn, void* user)
{
    int count = 0;
    /* Bounded: a decoder holds a handful of frames, and two stream changes
     * in a row would already be odd. */
    for (int guard = 0; guard < 64; guard++) {
        MFT_OUTPUT_DATA_BUFFER odb;
        DWORD status = 0;
        memset(&odb, 0, sizeof(odb));
        odb.dwStreamID = 0;
        if (!d->provides_samples) {
            odb.pSample = mf_out_sample(d);
            if (!odb.pSample) return (int)E_OUTOFMEMORY;
        }
        HRESULT hr = IMFTransform_ProcessOutput(d->t, 0, 1, &odb, &status);
        if (odb.pEvents) IMFCollection_Release(odb.pEvents);
        /* Either our reference from mf_out_sample, or the one an MFT that
         * provides samples hands us: released once the frame is out. */
        IMFSample* got = odb.pSample;
        if (SUCCEEDED(hr) && got && !(odb.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)) {
            mf_emit(d, got, fn, user);
            d->frames++;
            count++;
        }
        if (got) IMFSample_Release(got);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return count;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            hr = mf_select_output(d);
            if (FAILED(hr)) return (int)hr;
            continue;
        }
        if (FAILED(hr)) return (int)hr;
    }
    return count;
}

/* ---------------------------------------------------------------------------
 * Creation
 * -----------------------------------------------------------------------*/

static void mf_reset_stream(vdec_mf* d)
{
    d->streaming = 0;
    d->have_in_pts = 0;
    d->have_last = 0;
}

/* Activate the enumerated decoders in merit order until one takes our
 * input type and offers an output type we can use. */
static vdec_mf* mf_create(int w, int h, const uint8_t* seq, size_t seq_n, int frc,
                          int quiet)
{
    if (!mf_ready() || w <= 0 || h <= 0) return NULL;

    MFT_REGISTER_TYPE_INFO in = { MFMediaType_Video, MFVideoFormat_MPEG2 };
    IMFActivate** acts = NULL;
    UINT32 n = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,
                           MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT |
                           MFT_ENUM_FLAG_SORTANDFILTER,
                           &in, NULL, &acts, &n);
    if (FAILED(hr) || n == 0) {
        if (!quiet) printf("[vdec_mf] no MPEG-2 decoder MFT (0x%08lX)\n", (unsigned long)hr);
        if (acts) CoTaskMemFree(acts);
        return NULL;
    }

    vdec_mf* d = NULL;
    for (UINT32 i = 0; i < n && !d; i++) {
        IMFTransform* t = NULL;
        if (FAILED(IMFActivate_ActivateObject(acts[i], &IID_IMFTransform, (void**)&t)))
            continue;
        vdec_mf* c = (vdec_mf*)calloc(1, sizeof(*c));
        if (!c) { IMFTransform_Release(t); break; }
        c->t = t;
        c->req_w = w;
        c->req_h = h;
        mf_frame_rate(frc, &c->fr_num, &c->fr_den);
        c->frame_ticks = (int64_t)90000 * c->fr_den / c->fr_num;
        c->frame_100ns = (LONGLONG)10000000 * c->fr_den / c->fr_num;
        /* MF_LOW_LATENCY: on ds_title.pam the Microsoft decoder then holds
         * 6-9 frames at end of stream instead of 13-17 (it is multithreaded,
         * so the count varies run to run). Optional; ignore a refusal. */
        IMFAttributes* attrs = NULL;
        if (SUCCEEDED(IMFTransform_GetAttributes(t, &attrs)) && attrs) {
            IMFAttributes_SetUINT32(attrs, &MF_LOW_LATENCY, TRUE);
            IMFAttributes_Release(attrs);
        }
        hr = mf_set_input_type(t, w, h, c->fr_num, c->fr_den, seq, seq_n);
        if (SUCCEEDED(hr)) hr = mf_select_output(c);
        if (SUCCEEDED(hr)) {
            d = c;
        } else {
            if (!quiet) printf("[vdec_mf] decoder %u rejected the stream (0x%08lX)\n",
                               i, (unsigned long)hr);
            vdec_mf_close(c);
        }
    }
    for (UINT32 i = 0; i < n; i++) IMFActivate_Release(acts[i]);
    CoTaskMemFree(acts);
    return d;
}

int vdec_mf_probe(void)
{
    /* 0 unknown, 1 yes, 2 no. A race only means two threads probe once
     * each; both store the same answer. */
    static volatile LONG s_probe;
    LONG v = s_probe;
    if (v == 0) {
        vdec_mf* d = mf_create(1280, 720, NULL, 0, 4, 1);
        v = d ? 1 : 2;
        if (d) vdec_mf_close(d);
        InterlockedExchange(&s_probe, v);
    }
    return v == 1;
}

vdec_mf* vdec_mf_open(int w, int h, const uint8_t* seq_hdr, size_t seq_n,
                      int frame_rate_code)
{
    return mf_create(w, h, seq_hdr, seq_n, frame_rate_code, 0);
}

/* ---------------------------------------------------------------------------
 * Streaming
 * -----------------------------------------------------------------------*/

static void mf_begin(vdec_mf* d)
{
    if (d->streaming) return;
    IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    d->streaming = 1;
}

int vdec_mf_decode(vdec_mf* d, const uint8_t* au, size_t n, int64_t pts90k,
                   vdec_mf_frame_fn fn, void* user)
{
    if (!d || !au || !n) return 0;
    mf_com_thread_init();
    mf_begin(d);

    /* A fresh sample per AU: ProcessInput may keep a reference to it until
     * the picture is decoded, so the memory cannot be reused blindly. */
    IMFSample* s = NULL;
    IMFMediaBuffer* buf = NULL;
    BYTE* p = NULL;
    HRESULT hr = MFCreateMemoryBuffer((DWORD)n, &buf);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buf, &p, NULL, NULL);
    if (SUCCEEDED(hr)) {
        memcpy(p, au, n);
        IMFMediaBuffer_Unlock(buf);
        hr = IMFMediaBuffer_SetCurrentLength(buf, (DWORD)n);
    }
    if (SUCCEEDED(hr)) hr = MFCreateSample(&s);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(s, buf);
    if (buf) IMFMediaBuffer_Release(buf);
    if (FAILED(hr)) {
        if (s) IMFSample_Release(s);
        return (int)hr;
    }
    if (pts90k >= 0) {
        if (!d->have_in_pts) { d->have_in_pts = 1; d->first_in_pts = pts90k; }
        IMFSample_SetSampleTime(s, mf_to_100ns(pts90k));
        IMFSample_SetSampleDuration(s, d->frame_100ns);
    }
    if (d->discont) {
        IMFSample_SetUINT32(s, &MFSampleExtension_Discontinuity, TRUE);
        d->discont = 0;
    }

    int count = 0;
    hr = IMFTransform_ProcessInput(d->t, 0, s, 0);
    if (hr == MF_E_NOTACCEPTING) {
        /* Output is pending: take it, then the input goes in. */
        int r = mf_pump(d, fn, user);
        if (r < 0) { IMFSample_Release(s); return r; }
        count += r;
        hr = IMFTransform_ProcessInput(d->t, 0, s, 0);
    }
    IMFSample_Release(s);
    if (FAILED(hr)) return (int)hr;

    int r = mf_pump(d, fn, user);
    if (r < 0) return r;
    return count + r;
}

int vdec_mf_drain(vdec_mf* d, vdec_mf_frame_fn fn, void* user)
{
    if (!d) return 0;
    mf_com_thread_init();
    int r = 0;
    if (d->streaming) {
        IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_COMMAND_DRAIN, 0);
        r = mf_pump(d, fn, user);
    }
    /* A synchronous MFT takes input again once drained; the next AU starts
     * a new stream with its own timestamps (the title loop's rewind). */
    mf_reset_stream(d);
    return r;
}

void vdec_mf_flush(vdec_mf* d)
{
    if (!d) return;
    mf_com_thread_init();
    IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_COMMAND_FLUSH, 0);
    mf_reset_stream(d);
    d->discont = 1;
}

void vdec_mf_close(vdec_mf* d)
{
    if (!d) return;
    mf_com_thread_init();
    if (d->frames && getenv("PS3_SAIL_LOG"))
        printf("[vdec_mf] closed after %u frames: %d pooled output samples, %u extra allocations\n",
               d->frames, d->pool_n, d->extra_allocs);
    if (d->t) {
        if (d->streaming)
            IMFTransform_ProcessMessage(d->t, MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        IMFTransform_Release(d->t);
    }
    mf_pool_clear(d);
    free(d->scratch);
    free(d);
}

#else /* !_WIN32 */

/* macOS / Linux: the same interface over the toolkit's libavcodec back end
 * (vdec_ffmpeg.c, FFmpeg loaded at run time; build with
 * PS3RECOMP_FFMPEG_RUNTIME=ON). Without FFmpeg, probe is 0 and the movie
 * engine keeps its no-playback path, as before. Output frames are numbered
 * the way the header says the MFT path numbers frames that come out without
 * a time: from the first input pts (or 0), one frame at frame_rate_code
 * apart (libavcodec's own frame duration when it knows one). */
#include "vdec_ffmpeg.h"
#include "cellVdec.h"   /* CELL_VDEC_CODEC_TYPE_MPEG2 */
#include <stdlib.h>

struct vdec_mf {
    VdecFf* ff;
    vdec_mf_frame_fn fn;
    void* user;
    int64_t next_pts;   /* pts of the next frame out, or -1 before the first */
    int64_t step;       /* one frame, 90 kHz ticks */
    int emitted;        /* frames handed out by the current call */
};

static int64_t vdec_mf_frame_step(int code)
{
    switch (code) {
    case 1: return 3754;   /* 24000/1001 */
    case 2: return 3750;   /* 24 */
    case 3: return 3600;   /* 25 */
    case 5: return 3000;   /* 30 */
    case 6: return 1800;   /* 50 */
    case 7: return 1502;   /* 60000/1001 */
    case 8: return 1500;   /* 60 */
    default: return 3003;  /* 4 = 30000/1001, and unknown */
    }
}

int vdec_mf_probe(void)
{
    static int s_ok = -1;
    if (s_ok < 0) {
        VdecFf* ff = vdec_ff_open(CELL_VDEC_CODEC_TYPE_MPEG2);
        s_ok = ff != NULL;
        if (ff) vdec_ff_close(ff);
    }
    return s_ok;
}

vdec_mf* vdec_mf_open(int w, int h, const uint8_t* seq_hdr, size_t seq_n,
                      int frame_rate_code)
{
    (void)w; (void)h; (void)seq_hdr; (void)seq_n;   /* the headers are in-band */
    vdec_mf* d = (vdec_mf*)calloc(1, sizeof *d);
    if (!d) return NULL;
    d->ff = vdec_ff_open(CELL_VDEC_CODEC_TYPE_MPEG2);
    if (!d->ff) { free(d); return NULL; }
    d->next_pts = -1;
    d->step = vdec_mf_frame_step(frame_rate_code);
    return d;
}

static void vdec_mf_emit(void* ctx, const VdecFfPicture* p)
{
    vdec_mf* d = (vdec_mf*)ctx;
    const int w = (int)p->width, h = (int)p->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
    const uint8_t* y = p->yuv;
    const uint8_t* u = y + (size_t)w * h;
    const uint8_t* v = u + (size_t)cw * ch;
    if (d->next_pts < 0) d->next_pts = 0;
    if (d->fn) d->fn(d->user, y, u, v, w, cw, w, h, d->next_pts);
    d->next_pts += p->frame_ticks ? (int64_t)p->frame_ticks : d->step;
    d->emitted++;
    free(p->yuv);   /* the receiver owns it (vdec_ffmpeg.h) */
}

int vdec_mf_decode(vdec_mf* d, const uint8_t* au, size_t n, int64_t pts90k,
                   vdec_mf_frame_fn fn, void* user)
{
    if (!d || !au || !n) return 0;
    if (d->next_pts < 0 && pts90k >= 0) d->next_pts = pts90k;
    d->fn = fn; d->user = user; d->emitted = 0;
    const int rc = vdec_ff_decode(d->ff, au, (u32)n, 0, vdec_mf_emit, d);
    return rc < 0 && !d->emitted ? rc : d->emitted;
}

int vdec_mf_drain(vdec_mf* d, vdec_mf_frame_fn fn, void* user)
{
    if (!d) return 0;
    d->fn = fn; d->user = user; d->emitted = 0;
    vdec_ff_drain(d->ff, vdec_mf_emit, d);   /* resets the decoder for a new stream */
    return d->emitted;
}

void vdec_mf_flush(vdec_mf* d)
{
    if (!d) return;
    vdec_ff_reset(d->ff);
    d->next_pts = -1;
}

void vdec_mf_close(vdec_mf* d)
{
    if (!d) return;
    vdec_ff_close(d->ff);
    free(d);
}

#endif /* _WIN32 */
