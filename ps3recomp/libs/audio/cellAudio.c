#include "../../include/ps3emu/boot_log.h"
/*
 * ps3recomp - cellAudio HLE implementation
 *
 * Real audio mixing and output. A background mixing thread reads audio data
 * from each active port's buffer in guest memory, mixes them, and outputs
 * to the host audio device.
 *
 * Backend selection:
 *   - Windows default: WASAPI (via mmdeviceapi)
 *   - Everywhere else / if PS3RECOMP_AUDIO_USE_SDL2 defined: SDL2 audio
 *
 * Define PS3RECOMP_AUDIO_USE_SDL2 to force SDL2 backend on Windows.
 */

#include "../../runtime/memory/vm.h"   /* vm_commit */
#include "cellAudio.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base, vm_read64, vm_write32 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include "ps3emu/log_first.h"
#include "ps3emu/thread_name.h"

/* Event-queue push/lookup (runtime/syscalls/sys_event.c). Forward-declared
 * rather than including sys_event.h to avoid pulling PPU context/syscall
 * table types into the HLE audio module. */
extern int      sys_event_queue_push_by_id(uint32_t queue_id,
                                            uint64_t source, uint64_t data1,
                                            uint64_t data2,  uint64_t data3);
extern uint32_t sys_event_find_queue_by_key(uint64_t key);
extern uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size);

/* [audio-probe] notify-path counters, printed on the AUDIO_RATE line (they are
 * cumulative; delta two lines for the per-window rate): push ok / queue-full
 * drops / key-lookup misses, plus the number of consumed ring slots that held
 * guest PCM. A silent title splits cleanly on these three numbers:
 *   push ok ~187/s & recv ~187/s & ring_nz 0 -> cellSurMixer never writes
 *   (its own inputs or logic -- next probe goes inside the guest mixer);
 *   push ok but recv flat at 0              -> wake path broken;
 *   ring_nz > 0 but silent mix              -> our read/offset path.
 * Declared here, ABOVE audio_mix_one_block (the ring probe) and the notify
 * function: file-scope order matters to clang-cl. */
static unsigned long long g_an_push_ok, g_an_push_full, g_an_push_miss;
static unsigned long long g_an_ring_nz;
extern void sys_event_recv_stats(uint32_t queue_id, uint64_t* n, uint64_t* to);

/* env_flag: VALUE-aware flag read. The Xbox shell always putenv's these
 * names ("0" when the setting is off), so presence-only
 * `getenv(x) ? 1 : 0` read every UNMUTED console as muted: AUDIO_MUTE
 * zeroed s_mix_buffer right before submit (the "silent 100.0%" stat while
 * the ring held real PCM) and PS3_MUTE zeroed the XAudio2 stage (no sound
 * at the device at all). "0" and "" are off; anything else is on. */
static int env_flag(const char* name)
{
    const char* e = getenv(name);
    return e && e[0] && !(e[0] == '0' && !e[1]);
}

/* ---------------------------------------------------------------------------
 * Backend selection
 * -----------------------------------------------------------------------*/

#if defined(PS3RECOMP_AUDIO_USE_SDL2)
  #define AUDIO_BACKEND_SDL2    1
  #define AUDIO_BACKEND_WASAPI  0
  #define AUDIO_BACKEND_XAUDIO2 0
#elif defined(PS3RECOMP_UWP)
  /* WASAPI is not usable from an AppContainer: IMMDeviceEnumerator lives in
   * mmdeviceapi.h and is instantiated through CoCreateInstance, both
   * DESKTOP-family, and the audio session model it exposes does not exist in
   * UWP. SDK XAudio2 (xaudio2.lib) is the supported sink there,
   * and this port already links it for that purpose. */
  #define AUDIO_BACKEND_SDL2    0
  #define AUDIO_BACKEND_WASAPI  0
  #define AUDIO_BACKEND_XAUDIO2 1
#elif defined(_WIN32)
  #define AUDIO_BACKEND_SDL2    0
  #define AUDIO_BACKEND_WASAPI  1
  #define AUDIO_BACKEND_XAUDIO2 0
#else
  #define AUDIO_BACKEND_SDL2    1
  #define AUDIO_BACKEND_WASAPI  0
  #define AUDIO_BACKEND_XAUDIO2 0
#endif

#if AUDIO_BACKEND_WASAPI
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
  #include <mmdeviceapi.h>
  #include <audioclient.h>

  /* Define WASAPI COM GUIDs (avoids needing uuid.lib linkage for these) */
  #ifdef __cplusplus
    #define GUID_SECT
  #else
    #define GUID_SECT
  #endif
  #ifndef DEFINE_AUDIO_GUID
    #ifdef INITGUID
      #define DEFINE_AUDIO_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
              const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
    #else
      #define DEFINE_AUDIO_GUID(name, l, w1, w2, b1, b2, b3, b4, b5, b6, b7, b8) \
              const GUID name = { l, w1, w2, { b1, b2, b3, b4, b5, b6, b7, b8 } }
    #endif
  #endif
  DEFINE_AUDIO_GUID(ps3r_CLSID_MMDeviceEnumerator, 0xBCDE0395,0xE52F,0x467C,0x8E,0x3D,0xC4,0x57,0x92,0x91,0x69,0x2E);
  DEFINE_AUDIO_GUID(ps3r_IID_IMMDeviceEnumerator,  0xA95664D2,0x9614,0x4F35,0xA7,0x46,0xDE,0x8D,0xB6,0x36,0x17,0xE6);
  DEFINE_AUDIO_GUID(ps3r_IID_IAudioClient,         0x1CB9AD4C,0xDBFA,0x4c32,0xB1,0x78,0xC2,0xF5,0x68,0xA7,0x03,0xB2);
  DEFINE_AUDIO_GUID(ps3r_IID_IAudioRenderClient,   0xF294ACFC,0x3146,0x4483,0xA7,0xBF,0xAD,0xDC,0xA7,0xC2,0x60,0xE2);

  /* Map to the names used in the code */
  #define IID_IMMDeviceEnumerator  ps3r_IID_IMMDeviceEnumerator
  #define CLSID_MMDeviceEnumerator ps3r_CLSID_MMDeviceEnumerator
  #define IID_IAudioClient         ps3r_IID_IAudioClient
  #define IID_IAudioRenderClient   ps3r_IID_IAudioRenderClient
#endif

#if AUDIO_BACKEND_SDL2
  #include <SDL2/SDL.h>
#endif
#include "../input/ps3_sdl_lock.h"   /* SDL init vs the window thread's event pump */

/* Portable threading */
#ifdef _WIN32
  #include <windows.h>
  #include <process.h>   /* _beginthreadex: the mixing thread, on every Windows backend */
  typedef HANDLE thread_t;
  typedef CRITICAL_SECTION mutex_t;
  #define mutex_init(m)    InitializeCriticalSection(m)
  #define mutex_destroy(m) DeleteCriticalSection(m)
  #define mutex_lock(m)    EnterCriticalSection(m)
  #define mutex_unlock(m)  LeaveCriticalSection(m)
#else
  #include <pthread.h>
  #include <unistd.h>
  #include <time.h>
  typedef pthread_t thread_t;
  typedef pthread_mutex_t mutex_t;
  #define mutex_init(m)    pthread_mutex_init(m, NULL)
  #define mutex_destroy(m) pthread_mutex_destroy(m)
  #define mutex_lock(m)    pthread_mutex_lock(m)
  #define mutex_unlock(m)  pthread_mutex_unlock(m)
#endif

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

/* Per-port audio buffer allocated on the host side.
 * In a full emulator these would be in guest VM memory; here we allocate
 * host buffers and expose their addresses through portAddr/readIndexAddr. */
#define AUDIO_PORT_BUF_MAX  (CELL_AUDIO_BLOCK_32 * CELL_AUDIO_BLOCK_SAMPLES * CELL_AUDIO_PORT_8CH)

typedef struct {
    int                  in_use;
    int                  running;
    CellAudioPortParam   param;
    float*               buffer;        /* host audio buffer (float samples) */
    u32                  buf_size;       /* buffer size in bytes */
    u64                  read_index;     /* current read position (block index) */
    u64                  write_index;    /* where the game is writing */
    /* For address reporting to guest */
    u64                  port_addr;      /* guest-visible buffer address */
    u64                  read_idx_addr;  /* guest-visible read index address */
} AudioPortSlot;

static int            s_audio_initialized = 0;
static AudioPortSlot  s_ports[CELL_AUDIO_PORT_MAX];

/* Event queue notification */
typedef struct {
    int  in_use;
    u64  key;
} AudioNotifySlot;
static AudioNotifySlot s_notify_queues[CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES];

/* Timestamp anchor for cellAudioGetPortTimestamp (microseconds, set at init) */
static u64            s_audio_start_us = 0;

/* Mixing thread */
static unsigned long long g_audio_dropped;   /* frames the device had no room for */
static volatile int  s_mix_thread_running = 0;
static thread_t      s_mix_thread;
#ifndef _WIN32
/* Is s_mix_thread a thread that exists and has not been joined? The Win32
 * branch asks that of the HANDLE itself, which it nulls after closing;
 * pthread_t has no such value, so carry the flag. */
static int           s_mix_thread_live = 0;
#endif
static mutex_t       s_audio_mutex;

/* Output mix buffer (stereo, one block worth) */
static float s_mix_buffer[CELL_AUDIO_BLOCK_SAMPLES * 2];

/* ---------------------------------------------------------------------------
 * Host audio output backend
 * -----------------------------------------------------------------------*/

#if AUDIO_BACKEND_SDL2

static SDL_AudioDeviceID s_sdl_audio_dev = 0;

#if defined(__ANDROID__)
/* Android: SDL pauses the audio device while the app is in the background, and the mixer kept queueing
 * (14 s of sound queued after a minute away). The blocks made meanwhile are dropped, and what was queued
 * goes when the app is back, so the sound is not that far behind afterwards. The event watch runs on the
 * thread that sends the events (the vblank thread's event pump). */
static volatile int s_sdl_audio_bg = 0;
static int SDLCALL audio_android_event_watch(void* ud, SDL_Event* e)
{
    (void)ud;
    if (e->type == SDL_APP_WILLENTERBACKGROUND) {
        __atomic_store_n(&s_sdl_audio_bg, 1, __ATOMIC_RELEASE);
    } else if (e->type == SDL_APP_DIDENTERFOREGROUND) {
        if (s_sdl_audio_dev) SDL_ClearQueuedAudio(s_sdl_audio_dev);
        __atomic_store_n(&s_sdl_audio_bg, 0, __ATOMIC_RELEASE);
    }
    return 0;
}
#endif

static int audio_backend_init(void)
{
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) {
            printf("[cellAudio] SDL audio init failed: %s\n", SDL_GetError());
            return -1;
        }
    }

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq     = CELL_AUDIO_SAMPLE_RATE;
    want.format   = AUDIO_F32SYS;
    want.channels = 2;
    want.samples  = CELL_AUDIO_BLOCK_SAMPLES;
    want.callback = NULL; /* We'll use SDL_QueueAudio */

    s_sdl_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (s_sdl_audio_dev == 0) {
        printf("[cellAudio] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        return -1;
    }

    /* The path the sound takes, for a log a user sends (sound late at one person's and not another's). */
    fprintf(stderr, "[cellAudio] SDL audio driver '%s', %d Hz %d ch, device buffer %u frames%s%s%s%s\n",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?", have.freq, have.channels,
            (unsigned)have.samples, getenv("PULSE_SERVER") ? ", PULSE_SERVER=" : "",
            getenv("PULSE_SERVER") ? getenv("PULSE_SERVER") : "",
            getenv("PULSE_LATENCY_MSEC") ? ", PULSE_LATENCY_MSEC=" : "",
            getenv("PULSE_LATENCY_MSEC") ? getenv("PULSE_LATENCY_MSEC") : "");
#if defined(__ANDROID__)
    SDL_AddEventWatch(audio_android_event_watch, NULL);
#endif
    SDL_PauseAudioDevice(s_sdl_audio_dev, 0); /* Start playback */
    return 0;
}

static void audio_backend_shutdown(void)
{
    if (s_sdl_audio_dev) {
#if defined(__ANDROID__)
        SDL_DelEventWatch(audio_android_event_watch, NULL);
#endif
        SDL_CloseAudioDevice(s_sdl_audio_dev);
        s_sdl_audio_dev = 0;
    }
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
#if defined(__ANDROID__)
    if (__atomic_load_n(&s_sdl_audio_bg, __ATOMIC_ACQUIRE)) return;   /* in the background: dropped */
#endif
    if (s_sdl_audio_dev) {
        SDL_QueueAudio(s_sdl_audio_dev, stereo_samples,
                       num_samples * 2 * sizeof(float));
    }
}

/* SDL queues without bound: keep about four blocks ahead of the device. */
static int audio_backend_room(void)
{
    if (!s_sdl_audio_dev) return -1;
    return SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float)) <
           CELL_AUDIO_BLOCK_SAMPLES * 4 ? CELL_AUDIO_BLOCK_SAMPLES : 0;
}

static void audio_backend_wait(void) { SDL_Delay(1); }

static u32 audio_backend_queued_samples(void)
{
    if (s_sdl_audio_dev) {
        return SDL_GetQueuedAudioSize(s_sdl_audio_dev) / (2 * sizeof(float));
    }
    return 0;
}

#endif /* AUDIO_BACKEND_SDL2 */

#if AUDIO_BACKEND_WASAPI

static IAudioClient*        s_wasapi_client = NULL;
static IAudioRenderClient*  s_wasapi_render = NULL;
static HANDLE               s_wasapi_event  = NULL;
static UINT32               s_wasapi_buf_frames = 0;

static int audio_backend_init(void)
{
    HRESULT hr;

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != S_FALSE && hr != RPC_E_CHANGED_MODE) {
        printf("[cellAudio] CoInitializeEx failed: 0x%08lX\n", hr);
        return -1;
    }

    IMMDeviceEnumerator* enumerator = NULL;
    hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &IID_IMMDeviceEnumerator, (void**)&enumerator);
    if (FAILED(hr)) {
        printf("[cellAudio] Failed to create device enumerator: 0x%08lX\n", hr);
        return -1;
    }

    IMMDevice* device = NULL;
    hr = enumerator->lpVtbl->GetDefaultAudioEndpoint(enumerator, eRender,
                                                      eConsole, &device);
    enumerator->lpVtbl->Release(enumerator);
    if (FAILED(hr)) {
        printf("[cellAudio] Failed to get default audio endpoint: 0x%08lX\n", hr);
        return -1;
    }

    hr = device->lpVtbl->Activate(device, &IID_IAudioClient, CLSCTX_ALL,
                                   NULL, (void**)&s_wasapi_client);
    device->lpVtbl->Release(device);
    if (FAILED(hr)) {
        printf("[cellAudio] Failed to activate audio client: 0x%08lX\n", hr);
        return -1;
    }

    WAVEFORMATEX wfx;
    wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = CELL_AUDIO_SAMPLE_RATE;
    wfx.wBitsPerSample  = 32;
    wfx.nBlockAlign     = wfx.nChannels * (wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize          = 0;

    /* Event-driven, 60 ms by default (PS3_AUDIO_BUF_MS). The old 20 ms ran
     * dry whenever the mixing thread lost the CPU for a moment -- with every
     * core busy running SPU/PPU code that was often, and each time is an
     * audible stutter (Bink cutscenes most of all). */
    REFERENCE_TIME buf_duration = 600000; /* 60 ms in 100 ns units */
    { const char* e = getenv("PS3_AUDIO_BUF_MS"); const int ms = e ? atoi(e) : 0;
      if (ms >= 10 && ms <= 500) buf_duration = (REFERENCE_TIME)ms * 10000; }
    s_wasapi_event = CreateEventW(NULL, FALSE, FALSE, NULL);

    /* Shared mode only takes the device's own mix format unless the stream
     * asks the audio engine to convert: on a device not running 48 kHz stereo
     * float (a 44.1 kHz or 5.1 output) Initialize failed with
     * AUDCLNT_E_UNSUPPORTED_FORMAT and every title ran silent. */
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM      0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif
    const DWORD convert = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = s_wasapi_client->lpVtbl->Initialize(
        s_wasapi_client,
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK | convert,
        buf_duration, 0, &wfx, NULL);

    if (FAILED(hr)) {
        /* Fallback: try without event callback */
        hr = s_wasapi_client->lpVtbl->Initialize(
            s_wasapi_client,
            AUDCLNT_SHAREMODE_SHARED,
            convert, buf_duration, 0, &wfx, NULL);
        if (FAILED(hr)) {
            printf("[cellAudio] WASAPI Initialize failed: 0x%08lX\n", hr);
            s_wasapi_client->lpVtbl->Release(s_wasapi_client);
            s_wasapi_client = NULL;
            CloseHandle(s_wasapi_event);
            s_wasapi_event = NULL;
            return -1;
        }
        CloseHandle(s_wasapi_event);
        s_wasapi_event = NULL;
    } else {
        s_wasapi_client->lpVtbl->SetEventHandle(s_wasapi_client, s_wasapi_event);
    }

    s_wasapi_client->lpVtbl->GetBufferSize(s_wasapi_client, &s_wasapi_buf_frames);

    hr = s_wasapi_client->lpVtbl->GetService(
        s_wasapi_client, &IID_IAudioRenderClient, (void**)&s_wasapi_render);
    if (FAILED(hr)) {
        printf("[cellAudio] Failed to get render client: 0x%08lX\n", hr);
        s_wasapi_client->lpVtbl->Release(s_wasapi_client);
        s_wasapi_client = NULL;
        return -1;
    }

    s_wasapi_client->lpVtbl->Start(s_wasapi_client);
    return 0;
}

static void audio_backend_shutdown(void)
{
    if (s_wasapi_client) {
        s_wasapi_client->lpVtbl->Stop(s_wasapi_client);
    }
    if (s_wasapi_render) {
        s_wasapi_render->lpVtbl->Release(s_wasapi_render);
        s_wasapi_render = NULL;
    }
    if (s_wasapi_client) {
        s_wasapi_client->lpVtbl->Release(s_wasapi_client);
        s_wasapi_client = NULL;
    }
    if (s_wasapi_event) {
        CloseHandle(s_wasapi_event);
        s_wasapi_event = NULL;
    }
}

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (!s_wasapi_render) return;

    UINT32 padding = 0;
    s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);

    UINT32 available = s_wasapi_buf_frames - padding;
    if (num_samples > available) {
        g_audio_dropped += num_samples - available;
        num_samples = available;
    }
    if (num_samples == 0) return;

    BYTE* buf = NULL;
    HRESULT hr = s_wasapi_render->lpVtbl->GetBuffer(s_wasapi_render, num_samples, &buf);
    if (SUCCEEDED(hr) && buf) {
        /* PS3_MUTE=1: silence at the device, nothing else changes -- the
         * title still gets a working cellAudio and the device still paces
         * it, unlike PS3_NO_AUDIO, which sends the title down its no-audio
         * path. For unattended runs. */
        static int mute = -1;
        if (mute < 0) mute = env_flag("PS3_MUTE");
        memcpy(buf, stereo_samples, num_samples * 2 * sizeof(float));
        s_wasapi_render->lpVtbl->ReleaseBuffer(s_wasapi_render, num_samples,
                                               mute ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
    }
}

/* Frames the device can take right now; -1 with no device open. */
static int audio_backend_room(void)
{
    if (!s_wasapi_client) return -1;
    UINT32 padding = 0;
    const HRESULT hr = s_wasapi_client->lpVtbl->GetCurrentPadding(s_wasapi_client, &padding);
    if (FAILED(hr)) {
        /* Device gone (AUDCLNT_E_DEVICE_INVALIDATED on a default-device
         * change, sleep, ...): pace on the clock rather than spin. */
        static int _n = 0; if (PS3_LOG_FIRST(_n, 4))
            fprintf(stderr, "[cellAudio] GetCurrentPadding failed 0x%08lX -- clock pacing%c", (unsigned long)hr, 10);
        return -1;
    }
    return (int)(s_wasapi_buf_frames - padding);
}

/* Block until the device has consumed some of its buffer. */
static void audio_backend_wait(void)
{
    if (s_wasapi_event) WaitForSingleObject(s_wasapi_event, 10);
    else Sleep(1);
}


#endif /* AUDIO_BACKEND_WASAPI */

#if AUDIO_BACKEND_XAUDIO2
/*
 * XAudio2 backend -- the UWP / Xbox sink.
 *
 * Same six-function contract as the WASAPI one above (init, shutdown, submit,
 * room, wait, queued_samples), over xaudio2.h's COM objects. XAudio2 is
 * AppContainer-legal and ships on the console; WASAPI's device enumeration is
 * not, which is the whole reason this branch exists.
 *
 * Pacing is source-voice buffers, not a device event: each submit hands
 * XAudio2 one buffer of CELL_AUDIO_BLOCK_SAMPLES stereo frames, OnBufferEnd
 * counts it back, and room() is "how many buffer slots are free". A small ring
 * of buffers means a submit never blocks the mixing thread on the audio device,
 * and the count of in-flight buffers is exactly what the device has not
 * consumed yet, which is what `room` and `queued_samples` are asked for.
 */
#include <xaudio2.h>
#if defined(PS3RECOMP_UWP) && WINAPI_FAMILY_PARTITION(WINAPI_PARTITION_DESKTOP)
#error "Xbox audio requires the SDK App-family XAudio2Create import, not the desktop loader"
#endif

/* Capture the returned HRESULT once; never replace it with GetLastError(). */
static void xa_log_result(const char* operation, HRESULT hr, const void* object)
{
#ifdef PS3RECOMP_UWP
    ds_boot_log_c("[cellAudio] %s hr=0x%08X object=%p", operation, (unsigned int)hr, object);
#else
    printf("[cellAudio] %s hr=0x%08X object=%p\n", operation, (unsigned int)hr, object);
#endif
}

#define XA_NUM_BUFFERS 16  /* 16 * 256 frames @ 48 kHz = ~85 ms of slack */

static IXAudio2*              s_xa           = NULL;
static IXAudio2MasteringVoice* s_xa_master   = NULL;
static IXAudio2SourceVoice*   s_xa_source   = NULL;
static volatile LONG          s_xa_busy      = 0;   /* buffers handed to XAudio2, not yet done */
static SRWLOCK                 s_xa_engine_lock = SRWLOCK_INIT;
static int                     s_xa_engine_stopped = 0;

/* One buffer per submit; the voice copies from a per-buffer staging area so the
 * audio thread's mix buffer can be reused immediately. */
static float s_xa_stage[XA_NUM_BUFFERS][CELL_AUDIO_BLOCK_SAMPLES * 2];
static int   s_xa_stage_next = 0;

/* THIS_ is (IXAudio2VoiceCallback*), so this is exactly the vtable slot's
 * shape; the buffer context is unused (the staging ring is indexed, not
 * carried through the buffer). */
static void __stdcall xa_on_buffer_end(IXAudio2VoiceCallback* cb, void* ctx)
{
    (void)cb; (void)ctx;
    InterlockedDecrement(&s_xa_busy);
}

/* Every callback slot must be callable. XAudio2 does not accept NULL slots.
 * Keep callbacks nonblocking; the dry-run reads the error on its own thread. */
static volatile LONG s_xa_voice_error = 0;
static void __stdcall xa_on_pass_start(IXAudio2VoiceCallback* cb, UINT32 bytes)
{ (void)cb; (void)bytes; }
static void __stdcall xa_on_pass_end(IXAudio2VoiceCallback* cb) { (void)cb; }
static void __stdcall xa_on_context(IXAudio2VoiceCallback* cb, void* ctx)
{ (void)cb; (void)ctx; }
static void __stdcall xa_on_voice_error(IXAudio2VoiceCallback* cb, void* ctx, HRESULT hr)
{ (void)cb; (void)ctx; InterlockedExchange(&s_xa_voice_error, (LONG)hr); }

static struct IXAudio2VoiceCallbackVtbl s_xa_cb_vtbl;
static IXAudio2VoiceCallback s_xa_cb;

static void xa_init_callback(void)
{
    s_xa_cb_vtbl.OnVoiceProcessingPassStart = xa_on_pass_start;
    s_xa_cb_vtbl.OnVoiceProcessingPassEnd   = xa_on_pass_end;
    s_xa_cb_vtbl.OnStreamEnd                = xa_on_pass_end;
    s_xa_cb_vtbl.OnBufferStart              = xa_on_context;
    s_xa_cb_vtbl.OnBufferEnd                = xa_on_buffer_end;
    s_xa_cb_vtbl.OnLoopEnd                  = xa_on_context;
    s_xa_cb_vtbl.OnVoiceError               = xa_on_voice_error;
    s_xa_cb.lpVtbl = &s_xa_cb_vtbl;
}

/* Caller holds the engine lock, including on every partial-init failure. */
static void xa_release_locked(void)
{
    if (s_xa_source) {
        IXAudio2SourceVoice_Stop(s_xa_source, 0, XAUDIO2_COMMIT_NOW);
        IXAudio2SourceVoice_DestroyVoice(s_xa_source);
        s_xa_source = NULL;
    }
    if (s_xa_master) { IXAudio2MasteringVoice_DestroyVoice(s_xa_master); s_xa_master = NULL; }
    if (s_xa) { IXAudio2_Release(s_xa); s_xa = NULL; }
    InterlockedExchange(&s_xa_busy, 0);
    s_xa_stage_next = 0;
    s_xa_engine_stopped = 0;
}

static int audio_backend_init(void)
{
    HRESULT hr;

    /* The PLM callback can arrive while the guest is starting audio. Keep the
     * engine pointer stable while voices are constructed or torn down. */
    AcquireSRWLockExclusive(&s_xa_engine_lock);
    if (s_xa && s_xa_master && s_xa_source) {
        ReleaseSRWLockExclusive(&s_xa_engine_lock);
        return 0;
    }
    xa_release_locked();
    xa_init_callback();
    InterlockedExchange(&s_xa_voice_error, 0);
    hr = XAudio2Create(&s_xa, 0, XAUDIO2_DEFAULT_PROCESSOR);
    xa_log_result("XAudio2Create [SDK import]", hr, s_xa);
    if (FAILED(hr) || !s_xa) goto fail;
    hr = IXAudio2_CreateMasteringVoice(s_xa, &s_xa_master, 2, CELL_AUDIO_SAMPLE_RATE,
                                       0, NULL, NULL, AudioCategory_GameEffects);
    xa_log_result("CreateMasteringVoice", hr, s_xa_master);
    if (FAILED(hr) || !s_xa_master) goto fail;

    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = CELL_AUDIO_SAMPLE_RATE;
    wfx.wBitsPerSample  = 32;
    wfx.nBlockAlign     = (WORD)(wfx.nChannels * wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    hr = IXAudio2_CreateSourceVoice(s_xa, &s_xa_source, &wfx, 0,
                                    XAUDIO2_DEFAULT_FREQ_RATIO, &s_xa_cb,
                                    NULL, NULL);
    xa_log_result("CreateSourceVoice", hr, s_xa_source);
    if (FAILED(hr) || !s_xa_source) goto fail;
    hr = IXAudio2SourceVoice_Start(s_xa_source, 0, XAUDIO2_COMMIT_NOW);
    xa_log_result("SourceVoice Start", hr, s_xa_source);
    if (FAILED(hr)) goto fail;
    s_xa_engine_stopped = 0;
    ReleaseSRWLockExclusive(&s_xa_engine_lock);
    printf("[cellAudio] XAudio2: 2ch %d Hz float32, %d buffers\n",
           CELL_AUDIO_SAMPLE_RATE, XA_NUM_BUFFERS);
    return 0;
fail:
    xa_release_locked();
    ReleaseSRWLockExclusive(&s_xa_engine_lock);
    return -1;
}

static void audio_backend_shutdown(void)
{
    AcquireSRWLockExclusive(&s_xa_engine_lock);
    xa_release_locked();
    ReleaseSRWLockExclusive(&s_xa_engine_lock);
}

#ifdef PS3RECOMP_UWP
int cellAudioHardwareDryRun(void)
{
    HRESULT apartment = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int result = -1;
    xa_log_result("CoInitializeEx dry-run MTA", apartment, NULL);
    if (FAILED(apartment)) {
        ds_boot_log_c("[dry-run] CoInitializeEx(XAudio2) failed hr=0x%08lX", (unsigned long)apartment);
        return -1;
    }
    if (audio_backend_init() == 0) {
        static const float silence[CELL_AUDIO_BLOCK_SAMPLES * 2] = {0};
        XAUDIO2_BUFFER buffer;
        memset(&buffer, 0, sizeof buffer);
        buffer.AudioBytes = sizeof silence;
        buffer.pAudioData = (const BYTE*)silence;
        InterlockedIncrement(&s_xa_busy);
        HRESULT submit = IXAudio2SourceVoice_SubmitSourceBuffer(s_xa_source, &buffer, NULL);
        xa_log_result("SubmitSourceBuffer dry-run", submit, s_xa_source);
        if (FAILED(submit)) InterlockedDecrement(&s_xa_busy);
        ULONGLONG deadline = GetTickCount64() + 2000;
        while (SUCCEEDED(submit) &&
               InterlockedCompareExchange(&s_xa_busy, 0, 0) != 0 && GetTickCount64() < deadline) Sleep(1);
        HRESULT voice_error = (HRESULT)InterlockedCompareExchange(&s_xa_voice_error, 0, 0);
        xa_log_result("OnVoiceError dry-run", voice_error, s_xa_source);
        result = SUCCEEDED(voice_error) && SUCCEEDED(submit) &&
                 InterlockedCompareExchange(&s_xa_busy, 0, 0) == 0 ? 0 : -1;
        ds_boot_log_c("[dry-run] XAudio2 submit=0x%08X voice_error=0x%08X completed=%d",
            (unsigned int)submit, (unsigned int)voice_error, result == 0);
    }
    audio_backend_shutdown(); /* also clean partial initialization on failure */
    CoUninitialize();
    return result;
}
#endif

static void audio_backend_submit(const float* stereo_samples, u32 num_samples)
{
    if (!s_xa_source) return;
    if (num_samples > CELL_AUDIO_BLOCK_SAMPLES) num_samples = CELL_AUDIO_BLOCK_SAMPLES;
    if (num_samples == 0) return;

    /* The mixing thread paces itself on room(); if there is none, drop the
     * block rather than block the guest's frame. */
    if (s_xa_busy >= XA_NUM_BUFFERS) {
        g_audio_dropped += num_samples;
        return;
    }

    float* stage = s_xa_stage[s_xa_stage_next];

    static int mute = -1;
    /* Inline (NOT env_flag): xbox/tests/test_xaudio2_backend.py extracts the
     * XAudio2 backend region (from its xaudio2.h include to the closing
     * AUDIO_BACKEND_XAUDIO2 endif) into a standalone TU where the file-scope
     * helper above does not exist, and compiles it with -Werror. Value-aware:
     * the shell writes "0" when unmuted, presence is not "on". */
    if (mute < 0) {
        const char* _me = getenv("PS3_MUTE");
        mute = _me && _me[0] && !(_me[0] == '0' && !_me[1]);
    }
    if (mute) memset(stage, 0, num_samples * 2 * sizeof(float));
    else      memcpy(stage, stereo_samples, num_samples * 2 * sizeof(float));

    XAUDIO2_BUFFER buf;
    memset(&buf, 0, sizeof buf);
    buf.AudioBytes = num_samples * 2 * (UINT32)sizeof(float);
    buf.pAudioData = (const BYTE*)stage;

    InterlockedIncrement(&s_xa_busy);
    const HRESULT submit_hr = IXAudio2SourceVoice_SubmitSourceBuffer(s_xa_source, &buf, NULL);
    if (FAILED(submit_hr)) {
        static int logged = 0;
        if (!logged) { xa_log_result("SubmitSourceBuffer mixer", submit_hr, s_xa_source); logged = 1; }
        InterlockedDecrement(&s_xa_busy);
        g_audio_dropped += num_samples;
        return;
    }
    /* Only accepted buffers occupy a FIFO slot. */
    s_xa_stage_next = (s_xa_stage_next + 1) % XA_NUM_BUFFERS;
}

/* Frames the device can take right now; -1 with no device open. */
static int audio_backend_room(void)
{
    if (!s_xa_source) return -1;
    const LONG busy = InterlockedCompareExchange(&s_xa_busy, 0, 0);
    return (int)((XA_NUM_BUFFERS - busy) * CELL_AUDIO_BLOCK_SAMPLES);
}

static void audio_backend_wait(void)
{
    if (!s_xa_source) { Sleep(1); return; }
    /* Wait for one buffer to drain, but never longer than a couple of blocks;
     * the mixing thread has other work to do. */
    for (int i = 0; i < 500 && s_xa_busy >= XA_NUM_BUFFERS; i++) Sleep(1);
}

static u32 audio_backend_queued_samples(void)
{
    if (!s_xa_source) return 0;
    return (u32)InterlockedCompareExchange(&s_xa_busy, 0, 0) * CELL_AUDIO_BLOCK_SAMPLES;
}

#endif /* AUDIO_BACKEND_XAUDIO2 */

/* Platform-lifecycle hooks called by the Xbox shell inside its PLM events.
 * XAudio2 keeps its engine object across suspension, so resume is a StartEngine
 * rather than a voice rebuild (which would discard queued state). */
void cellAudio_host_suspend(void)
{
#if AUDIO_BACKEND_XAUDIO2
    AcquireSRWLockExclusive(&s_xa_engine_lock);
    if (s_xa && !s_xa_engine_stopped) {
        IXAudio2_StopEngine(s_xa);
        s_xa_engine_stopped = 1;
    }
    ReleaseSRWLockExclusive(&s_xa_engine_lock);
#endif
}

void cellAudio_host_resume(void)
{
#if AUDIO_BACKEND_XAUDIO2
    AcquireSRWLockExclusive(&s_xa_engine_lock);
    if (s_xa && s_xa_engine_stopped) {
        const HRESULT hr = IXAudio2_StartEngine(s_xa);
        if (SUCCEEDED(hr)) s_xa_engine_stopped = 0;
        else printf("[cellAudio] XAudio2 StartEngine on resume failed: 0x%08lX\n",
                    (unsigned long)hr);
    }
    ReleaseSRWLockExclusive(&s_xa_engine_lock);
#endif
}

/* ---------------------------------------------------------------------------
 * Mixing
 * -----------------------------------------------------------------------*/

/* Guest PCM is BIG-ENDIAN float32; the port buffer is a raw vm_base view, so
 * every sample must be byte-swapped before use. Reading it as a host float
 * turned the whole mix into denormal noise -- silence after clipping (LBP
 * had a verified end-to-end pipeline with no audible output). */
static inline float ld_be_f32(const float* p)
{
    u32 v;
    memcpy(&v, p, 4);
    v = (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

/* [AUDIO-REP] (diagnostic, no behaviour change). Each consumed non-silent
 * block is hashed (FNV-1a 64 over its raw bytes) before the firmware-style
 * clear. A 64-entry history per port finds blocks whose hash equals an
 * earlier one: a repeat. Counts per 2 s window; a line only when repeats > 0.
 *   repeats   blocks whose hash matched a block in the history
 *   nonsilent consumed blocks with any non-zero byte
 *   maxrun    longest run of consecutive blocks equal to the one before
 *   lag_blocks read-index distance to the last match
 * Reading: repeats right after a [STALL] line mean the guest ring was
 * replayed while the producer stalled; repeats with no stall nearby point at
 * the decoder or the read position. */
#define AREP_HIST 64
#define AREP_MAX_LINES 300
typedef struct {
    unsigned long long h[AREP_HIST], ridx[AREP_HIST];
    unsigned n, i;
    unsigned long long last_h;
    int have_last;
    unsigned run, maxrun, repeats, nonsilent, lag_last;
    unsigned lag_min, lag_max;
    unsigned slot_mask, ch_mask;
    unsigned long long ridx_last;
    unsigned long long win_t0;
} AudioRepState;
static AudioRepState s_arep[CELL_AUDIO_PORT_MAX];
static int s_arep_lines = 0;
extern unsigned long long ps3_qpc_us(void);
/* Window summaries are snapshotted while s_audio_mutex is held and printed by
 * audio_rep_flush() after the mutex is released (a fprintf under the lock can
 * stall the PPU threads that take it). */
typedef struct {
    int pending, port;
    unsigned long long t_us;
    unsigned repeats, nonsilent, maxrun, lag_last, lag_min, lag_max, slot_mask, ch_mask;
    unsigned long long ridx;
    int dump;                 /* first repeat window of the run: sample dump */
    unsigned nonfinite;       /* NaN/Inf lanes in the dumped block */
    float pairs[16];          /* first 8 stereo (L,R) pairs of the matching block */
    float maxabs;
} AudioRepSnap;
static AudioRepSnap s_arep_snap[CELL_AUDIO_PORT_MAX];
static int s_arep_dumped = 0;
static void audio_rep_flush(void)
{
    for (int p = 0; p < CELL_AUDIO_PORT_MAX; p++) {
        AudioRepSnap* sn = &s_arep_snap[p];
        if (!sn->pending) continue;
        sn->pending = 0;
        s_arep_lines++;
        fprintf(stderr, "[AUDIO-REP] t=%.1f port=%d repeats=%u nonsilent=%u maxrun=%u lag_blocks=%u"
                " lag_min=%u lag_max=%u ridx=%llu slot16_mask=0x%04X ch_mask=0x%02X\n",
                (double)sn->t_us / 1000.0, sn->port, sn->repeats, sn->nonsilent, sn->maxrun, sn->lag_last,
                sn->lag_min, sn->lag_max, sn->ridx, sn->slot_mask & 0xFFFFu, sn->ch_mask & 0xFFu);
        if (sn->dump) {
            fprintf(stderr, "[AUDIO-REP-DUMP] t=%.1f port=%d maxabs=%.4f nonfinite=%u pairs(L,R):",
                    (double)sn->t_us / 1000.0, sn->port, sn->maxabs, sn->nonfinite);
            for (int k = 0; k + 1 < 16; k += 2) fprintf(stderr, " (%.4f,%.4f)", sn->pairs[k], sn->pairs[k + 1]);
            fprintf(stderr, "\n");
        }
    }
}

static void audio_rep_note(int p, const float* src, u32 nfloats, u32 nch, unsigned long long ridx)
{
    const unsigned char* b = (const unsigned char*)src;
    const u32 nbytes = nfloats * 4u;
    unsigned long long h = 1469598103934665603ULL;
    int nz = 0;
    for (u32 k = 0; k < nbytes; k++) {
        if (b[k]) nz = 1;
        h ^= b[k];
        h *= 1099511628211ULL;
    }
    AudioRepState* st = &s_arep[p];
    const unsigned long long now = ps3_qpc_us();
    if (!st->win_t0) { st->win_t0 = now; st->lag_min = 0xFFFFFFFFu; }
    st->ridx_last = ridx;
    if (!nz) {
        st->have_last = 0;
        st->run = 0;
    } else {
        int hit = -1;
        st->nonsilent++;
        for (unsigned k = 0; k < st->n; k++)
            if (st->h[k] == h) { hit = (int)k; break; }
        if (hit >= 0) {
            const unsigned lag = (unsigned)(ridx - st->ridx[hit]);
            st->repeats++;
            st->lag_last = lag;
            if (lag < st->lag_min) st->lag_min = lag;
            if (lag > st->lag_max) st->lag_max = lag;
            st->slot_mask |= 1u << (unsigned)(ridx % 16u);
            /* which channels carried signal in the matching block (channels 0..7) */
            for (u32 c = 0; c < nch && c < 8u; c++)
                for (u32 sm = 0; sm < CELL_AUDIO_BLOCK_SAMPLES; sm++)
                    if (src[sm * nch + c] != 0.0f) { st->ch_mask |= 1u << c; break; }
        }
        if (st->have_last && st->last_h == h) st->run++;
        else st->run = 0;
        if (st->run > st->maxrun) st->maxrun = st->run;
        st->h[st->i] = h;
        st->ridx[st->i] = ridx;
        st->i = (st->i + 1) % AREP_HIST;
        if (st->n < AREP_HIST) st->n++;
        st->last_h = h;
        st->have_last = 1;
    }
    if (now - st->win_t0 >= 2000000ull) {
        if (st->repeats > 0 && s_arep_lines < AREP_MAX_LINES) {
            AudioRepSnap* sn = &s_arep_snap[p];
            sn->pending = 1; sn->port = p; sn->t_us = now;
            sn->repeats = st->repeats; sn->nonsilent = st->nonsilent; sn->maxrun = st->maxrun;
            sn->lag_last = st->lag_last; sn->lag_min = st->lag_min; sn->lag_max = st->lag_max;
            sn->slot_mask = st->slot_mask; sn->ch_mask = st->ch_mask; sn->ridx = st->ridx_last;
            /* Task 2.4: once per run, the first 8 stereo pairs of the block that just
             * repeated, and its max abs amplitude (stuck waveform, DC, or decay tail). */
            sn->dump = !s_arep_dumped;
            if (sn->dump) {
                s_arep_dumped = 1;
                /* src is guest memory: big-endian floats, so read through ld_be_f32. */
                for (u32 k = 0; k < 16u && k < nfloats; k++) sn->pairs[k] = ld_be_f32(&src[k]);
            }
            { float m = 0.0f; unsigned nf = 0;
              for (u32 k = 0; k < nfloats; k++) {
                  const float v = ld_be_f32(&src[k]);
                  if (!(v >= -3.4e38f && v <= 3.4e38f)) { nf++; continue; }   /* NaN or Inf */
                  const float a = v < 0 ? -v : v;
                  if (a > m) m = a;
              }
              sn->maxabs = m; sn->nonfinite = nf; }
        }
        st->repeats = st->nonsilent = st->maxrun = 0;
        st->lag_min = 0xFFFFFFFFu; st->lag_max = 0;
        st->slot_mask = st->ch_mask = 0;
        st->win_t0 = now;
    }
}

/* Mix one block from all active ports into s_mix_buffer (stereo float) */
static void audio_mix_one_block(void)
{
    memset(s_mix_buffer, 0, sizeof(s_mix_buffer));
    u32 mixed_mask = 0;   /* [AUDIO-CLIP]: which ports fed this block */

    mutex_lock(&s_audio_mutex);

    for (int p = 0; p < CELL_AUDIO_PORT_MAX; p++) {
        AudioPortSlot* port = &s_ports[p];
        /* Diagnostic: a port that HOLDS PCM but was never started is inaudible
         * by design -- flag it once so "no PortStart" vs "no data" is decidable
         * from the log (LBP's Bink movie audio port sat exactly there). */
        if (port->in_use && !port->running && port->buffer) {
            static u8 warned[CELL_AUDIO_PORT_MAX];
            if (!warned[p]) {
                u32 probe = (u32)(port->param.nBlock * CELL_AUDIO_BLOCK_SAMPLES *
                                  port->param.nChannel);
                int nz = 0;
                for (u32 s = 0; s < probe; s += 64) if (port->buffer[s] != 0.0f) { nz = 1; break; }
                if (nz) {
                    warned[p] = 1;
                    fprintf(stderr, "[cellAudio] port %d HAS DATA but never started"
                            " -- game withheld PortStart\n", p);
                }
            }
        }
        if (!port->in_use || !port->running || !port->buffer)
            continue;
        mixed_mask |= 1u << p;

        u32 nch    = (u32)port->param.nChannel;
        u32 nblock = (u32)port->param.nBlock;
        float level = port->param.level;
        if (level <= 0.0f) level = 1.0f;
        if (level > 1.0f) level = 1.0f;

        /* Read one block at the current read_index */
        u32 block_idx = (u32)(port->read_index % nblock);
        u32 block_offset = block_idx * CELL_AUDIO_BLOCK_SAMPLES * nch;
        float* src = port->buffer + block_offset;
        /* [audio-probe] the firmware clears every consumed block, so ANY
         * non-zero float here is guest PCM that cellSurMixer wrote. */
        { int nz = 0;
          for (u32 zi = 0; zi < CELL_AUDIO_BLOCK_SAMPLES * nch; zi++)
              if (src[zi] != 0.0f) { nz = 1; break; }
          if (nz) { g_an_ring_nz++;
                    static unsigned lg = 0;
                    if (PS3_LOG_FIRST(lg, 4))
                        fprintf(stderr, "[cellAudio] guest PCM in ring block=%u (writes happen)\n",
                                (unsigned)block_idx); } }

        /* AUDIO_PEAK diag: which blocks of this port's WHOLE ring hold data,
         * vs which block the read cursor is on -- distinguishes "writer never
         * writes" from "writer and reader cycle out of phase". */
        { static int s_pk = -1; if (s_pk < 0) s_pk = getenv("AUDIO_PEAK") ? 1 : 0;
          if (s_pk) { static _Thread_local unsigned _cp[CELL_AUDIO_PORT_MAX];   /* per port: one shared
                                                    counter only ever landed on the same port */
            if ((++_cp[p] % 400) == 0) {
                char map[36]; u32 b;
                for (b = 0; b < nblock && b < 32; b++) {
                    const float* bp = port->buffer + b * CELL_AUDIO_BLOCK_SAMPLES * nch;
                    int nz = 0;
                    for (u32 s2 = 0; s2 < CELL_AUDIO_BLOCK_SAMPLES * nch; s2 += 16)
                        if (bp[s2] != 0.0f) { nz = 1; break; }
                    map[b] = nz ? '#' : '.';
                }
                map[b] = 0;
                float bpk = 0.0f;   /* the block about to be mixed, before level and clear */
                for (u32 s2 = 0; s2 < CELL_AUDIO_BLOCK_SAMPLES * nch; s2++) {
                    float a = ld_be_f32(&src[s2]); if (a < 0) a = -a; if (a > bpk) bpk = a; }
                fprintf(stderr, "[audio-ring] port %d ridx=%llu blk=%u ring=[%s] blockpeak=%.4f level=%.3f\n",
                        p, (unsigned long long)port->read_index, block_idx, map, bpk, port->param.level);
            } } }

        for (u32 s = 0; s < CELL_AUDIO_BLOCK_SAMPLES; s++) {
            float left, right;
            if (nch >= 2) {
                left  = ld_be_f32(&src[s * nch + 0]) * level;
                right = ld_be_f32(&src[s * nch + 1]) * level;
            } else {
                /* Mono: duplicate to both channels */
                left = right = ld_be_f32(&src[s]) * level;
            }

            /* If 7.1, mix center and other channels into stereo */
            if (nch == 8) {
                float center = ld_be_f32(&src[s * 8 + 2]) * level * 0.707f;
                float lfe    = ld_be_f32(&src[s * 8 + 3]) * level * 0.5f;
                float rl     = ld_be_f32(&src[s * 8 + 4]) * level * 0.5f;
                float rr     = ld_be_f32(&src[s * 8 + 5]) * level * 0.5f;
                float sl     = ld_be_f32(&src[s * 8 + 6]) * level * 0.3f;
                float sr     = ld_be_f32(&src[s * 8 + 7]) * level * 0.3f;
                left  += center + lfe + rl + sl;
                right += center + lfe + rr + sr;
            }

            s_mix_buffer[s * 2 + 0] += left;
            s_mix_buffer[s * 2 + 1] += right;
        }

        /* Firmware clears a ring-buffer block after consuming it. Besides
         * preventing stale PCM from replaying when a producer stalls, the
         * cleared block is an observable consumption signal for producers. */
        audio_rep_note(p, src, CELL_AUDIO_BLOCK_SAMPLES * nch, nch, port->read_index);
        memset(src, 0, CELL_AUDIO_BLOCK_SAMPLES * nch * sizeof(float));

        /* Keep the monotonic counter for tags/timestamps, but publish the
         * ring slot to the guest. SurMixer multiplies this value by the block
         * size directly; an unbounded counter walks beyond the audio buffer. */
        port->read_index++;
        if (port->read_idx_addr)
            vm_write64((u32)port->read_idx_addr, port->read_index % nblock);
    }

    mutex_unlock(&s_audio_mutex);
    audio_rep_flush();   /* [AUDIO-REP] prints happen outside the lock */

    /* [AUDIO-CLIP] (diagnostic): the pre-clip peak of this block. A block that
     * reaches full scale is logged on entering a clipping run and every 2 s
     * while it lasts (cap 50 lines). port_mask = ports that fed the block. */
    {
        static int clip_run = 0;
        static unsigned long long clip_last_us = 0;
        static int clip_lines = 0;
        float pk = 0.0f;
        for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
            const float a = s_mix_buffer[i] < 0.0f ? -s_mix_buffer[i] : s_mix_buffer[i];
            if (a > pk) pk = a;
        }
        if (pk >= 0.999f) {
            const unsigned long long now = ps3_qpc_us();
            if (!clip_run || now - clip_last_us >= 2000000ull) {
                if (clip_lines++ < 50)
                    fprintf(stderr, "[AUDIO-CLIP] t=%.1f peak=%.3f port_mask=0x%02X\n",
                            (double)now / 1000.0, pk, mixed_mask & 0xFFu);
                clip_last_us = now;
            }
            clip_run = 1;
        } else {
            clip_run = 0;
        }
    }

    /* Clip to [-1.0, 1.0] */
    for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
        /* NaN or Inf from the SPU mixer must never reach XAudio2: NaN -> silence. */
        const float v = s_mix_buffer[i];
        if (!(v >= -1.0f)) s_mix_buffer[i] = (v != v) ? 0.0f : -1.0f;
        else if (v > 1.0f) s_mix_buffer[i] = 1.0f;
    }
}

/* ---------------------------------------------------------------------------
 * Mixing thread
 * -----------------------------------------------------------------------*/

static void audio_notify_event_queues(void)
{
    /* Push the audio-period event (data1 = CELL_AUDIO_EVENT_MIX = 0) to each
     * registered notify queue, so the game's audio loop (blocked on
     * sys_event_queue_receive) wakes once per block and writes the next one.
     * Resolve the queue by its ipc_key (set via cellAudioSetNotifyEventQueue). */
    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) continue;
        uint32_t qid = sys_event_find_queue_by_key(s_notify_queues[i].key);
        if (!qid) { g_an_push_miss++; continue; }
        int rc = sys_event_queue_push_by_id(qid, s_notify_queues[i].key,
                                       0 /*CELL_AUDIO_EVENT_MIX*/, 0, 0);
        if (rc == 0) g_an_push_ok++;
        else {
            g_an_push_full++;
            /* [AUDIO-HITCH] (diagnostic): a period event the game's queue refused. */
            static int hitch_lines = 0;
            if (hitch_lines++ < 200)
                fprintf(stderr, "[AUDIO-HITCH] t=%.1f push_full qid=%u push_full=%llu port1_ridx=%llu\n",
                        (double)ps3_qpc_us() / 1000.0, qid, (unsigned long long)g_an_push_full,
                        (unsigned long long)s_ports[1].read_index);
        }
    }
}

#ifdef _WIN32
static unsigned long long g_audio_underruns;
static unsigned long long g_audio_q_sum, g_audio_q_n;   /* AUDIO_RATE: device queue level */
static UINT32 g_audio_q_min = 0xFFFFFFFFu;
static unsigned __stdcall audio_mix_thread_func(void* arg)
{
    (void)arg;
    ps3_thread_name("audio mix");
    printf("[cellAudio] Mixing thread started\n");
    /* Which build + which parsed gate: one line proves the value-aware fix is
     * live (old packages read presence and force-muted every console). */
    { const char* _a = getenv("AUDIO_MUTE"), *_p = getenv("PS3_MUTE");
      fprintf(stderr, "[cellAudio] mute gates: PS3_MUTE=%s AUDIO_MUTE=%s (value-aware env_flag)%c",
              _p ? _p : "(unset)", _a ? _a : "(unset)", 10); }

    /* The device deadline is every few ms and the guest threads keep every
     * core busy: run this one ahead of them (MMCSS "Pro Audio" when the
     * service is there, the highest normal priority anyway). avrt.dll is
     * loaded by hand so the runtime does not need avrt.lib to link. */
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#ifndef PS3RECOMP_UWP
    /* MMCSS "Pro Audio" via avrt.dll: a desktop-only multimedia thread
     * characteristic. avrt.dll is loaded by hand so the runtime does not need
     * avrt.lib to link. On Xbox the platform schedules the audio thread
     * itself, so this block is skipped. */
    { HMODULE avrt = LoadLibraryW(L"avrt.dll");
      typedef HANDLE (WINAPI *set_mm_fn)(LPCWSTR, LPDWORD);
      set_mm_fn set_mm = avrt ? (set_mm_fn)(void*)GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW") : NULL;
      DWORD task = 0;
      if (set_mm && !set_mm(L"Pro Audio", &task))
          fprintf(stderr, "[cellAudio] MMCSS Pro Audio unavailable (%lu)%c", (unsigned long)GetLastError(), 10); }
#endif

    /* Pace to the device clock. The PS3 consumes one block every 5.33 ms;
     * the old Sleep(2)/Sleep(5) loop keyed on a queue depth the 1056-frame
     * WASAPI buffer can never reach, so it mixed ~225 blocks/s and the device
     * dropped the surplus: 20% of the audio thrown away, and a guest mixer
     * (GH3's FMOD) that could not keep ahead of the read index played gaps.
     * With no device, pace on the performance counter instead. */
    /* Blocks are mixed on an even 5.33 ms clock, like the PS3's audio unit,
     * never in bursts. Pacing on the device instead (mix whenever WASAPI had
     * room) mixed in bursts at its 10 ms engine period: two blocks and two
     * notify events microseconds apart. A guest mixer that writes the block at
     * the current read index (Demon's Souls' cellSurMixer) then got 100 wakes
     * a second for 187.5 blocks -- every other block played as silence.
     * The device buffer only absorbs jitter: kept about half full, and the
     * period stretches or shrinks by 1/16 when the device clock drifts from
     * QPC. AUDIO_DEVICE_PACED=1 brings the old loop back. */
    LARGE_INTEGER qf, q0; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
    const double period = (double)CELL_AUDIO_BLOCK_SAMPLES * (double)qf.QuadPart / CELL_AUDIO_SAMPLE_RATE;
    double due = (double)q0.QuadPart;
    const int device_paced = getenv("AUDIO_DEVICE_PACED") ? 1 : 0;
    /* High-resolution waitable timer: on Xbox UWP timeBeginPeriod(1) is
     * unavailable, so Sleep(1) sleeps ~15.6 ms (3 audio blocks) and wakes in
     * 3-block bursts that starve/desync Demon's Souls' cellSurMixer. */
    HANDLE mix_timer = CreateWaitableTimerExW(
        NULL, NULL, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
        TIMER_ALL_ACCESS);
#if AUDIO_BACKEND_WASAPI
    /* The queue level the clock steers to. Every frame queued is that much later at the speaker:
     * the old half-full 60 ms buffer (~30 ms, drifting to its 3/4 edge = 45 ms within minutes -- the
     * device clock runs slower than QPC here) made sound land behind the picture (Demon's Souls NOTES
     * fix 58). Now the queue is held at 15 ms +/- 1 block (5.3 ms); sandbox Latria with walking +
     * pans: no underruns even at a 12 ms target. Each underrun raises the target one block (to at
     * most half the buffer), so a machine that cannot keep up settles where it can.
     * PS3_AUDIO_TARGET_MS=<ms> sets the target; 0 = the old half-full band (1/4..3/4). */
    UINT32 q_target = s_wasapi_buf_frames / 2, q_lo = s_wasapi_buf_frames / 4, q_hi = s_wasapi_buf_frames * 3 / 4;
    int q_held = 0;
    { const char* e = getenv("PS3_AUDIO_TARGET_MS"); const int ms = e ? atoi(e) : 15;
      const UINT32 t = (UINT32)ms * (CELL_AUDIO_SAMPLE_RATE / 1000);
      if (ms >= 5 && t + 2 * CELL_AUDIO_BLOCK_SAMPLES <= s_wasapi_buf_frames) {
          q_held = 1; q_target = t; q_hi = t + CELL_AUDIO_BLOCK_SAMPLES; q_lo = t - CELL_AUDIO_BLOCK_SAMPLES;
          fprintf(stderr, "[cellAudio] device queue held at %d ms (%u frames +/- %u of %u)\n",
                  ms, t, (unsigned)CELL_AUDIO_BLOCK_SAMPLES, (unsigned)s_wasapi_buf_frames); } }
    unsigned long long q_underruns = 0;
    if (!device_paced && s_wasapi_buf_frames >= 2 * CELL_AUDIO_BLOCK_SAMPLES) {
        /* start at the target, so the first jitter does not run the device dry */
        static float silence[CELL_AUDIO_BLOCK_SAMPLES * 2];
        for (UINT32 f = 0; f + CELL_AUDIO_BLOCK_SAMPLES <= q_target; f += CELL_AUDIO_BLOCK_SAMPLES)
            audio_backend_submit(silence, CELL_AUDIO_BLOCK_SAMPLES);
    }
#elif AUDIO_BACKEND_XAUDIO2
    /* Hold XAudio2 around 3 blocks (16 ms) +/- 1 block inside its 8-block ring:
     * prefill at startup so initial jitter does not run the voice dry, and steer
     * the QPC period by +/- 1/16 if the audio DAC drifts against QPC. */
    UINT32 xa_target = 5u * CELL_AUDIO_BLOCK_SAMPLES;   /* 26.7 ms */
    UINT32 xa_lo     = 4u * CELL_AUDIO_BLOCK_SAMPLES;
    UINT32 xa_hi     = 6u * CELL_AUDIO_BLOCK_SAMPLES;
    unsigned long long xa_underruns = 0;
    if (!device_paced && s_xa_source) {
        static float silence[CELL_AUDIO_BLOCK_SAMPLES * 2];
        for (UINT32 f = 0; f + CELL_AUDIO_BLOCK_SAMPLES <= xa_target; f += CELL_AUDIO_BLOCK_SAMPLES)
            audio_backend_submit(silence, CELL_AUDIO_BLOCK_SAMPLES);
    }
#endif
    unsigned long long blocks = 0;
    while (s_mix_thread_running) {
        const int room = audio_backend_room();
        if (device_paced && room >= 0 && room < CELL_AUDIO_BLOCK_SAMPLES) { audio_backend_wait(); continue; }
#if AUDIO_BACKEND_WASAPI
        /* Device queue under half a block: it is about to play silence (an
         * audible click/stutter). AUDIO_RATE reports how often. */
        if (room >= 0 && blocks > 64 &&
            (UINT32)room + CELL_AUDIO_BLOCK_SAMPLES / 2 >= s_wasapi_buf_frames) g_audio_underruns++;
        if (q_held && g_audio_underruns != q_underruns) {   /* ran dry: hold one block more */
            q_underruns = g_audio_underruns;
            if (q_target + CELL_AUDIO_BLOCK_SAMPLES <= s_wasapi_buf_frames / 2) {
                q_target += CELL_AUDIO_BLOCK_SAMPLES; q_hi += CELL_AUDIO_BLOCK_SAMPLES; q_lo += CELL_AUDIO_BLOCK_SAMPLES;
                fprintf(stderr, "[cellAudio] device ran dry: queue now held at %.1f ms\n", q_target / 48.0);
            }
        }
#elif AUDIO_BACKEND_XAUDIO2
        if (s_xa_source && blocks > 64 &&
            InterlockedCompareExchange(&s_xa_busy, 0, 0) == 0) {
            g_audio_underruns++;
            if (g_audio_underruns != xa_underruns) {
                xa_underruns = g_audio_underruns;
                if (xa_target + CELL_AUDIO_BLOCK_SAMPLES <= (XA_NUM_BUFFERS - 2u) * CELL_AUDIO_BLOCK_SAMPLES) {
                    xa_target += CELL_AUDIO_BLOCK_SAMPLES;
                    xa_hi += CELL_AUDIO_BLOCK_SAMPLES;
                    xa_lo += CELL_AUDIO_BLOCK_SAMPLES;
                    fprintf(stderr, "[cellAudio] XAudio2 ran dry: queue now held at %.1f ms\n", xa_target / 48.0);
                }
            }
        }
#endif
        if (!device_paced || room < 0) {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            const double left = due - (double)now.QuadPart;
            /* [AUDIO-HITCH] (diagnostic): the mixer is more than 1.5 periods late. */
            if (-left > 1.5 * period) {
                static int hitch_lines = 0;
                if (hitch_lines++ < 200) {
#if AUDIO_BACKEND_XAUDIO2
                    const long xb = (long)InterlockedCompareExchange(&s_xa_busy, 0, 0);
#else
                    const long xb = -1;
#endif
                    fprintf(stderr, "[AUDIO-HITCH] t=%.1f late_ms=%.2f xa_busy=%ld push_full=%llu\n",
                            (double)ps3_qpc_us() / 1000.0, -left * 1000.0 / (double)qf.QuadPart, xb,
                            (unsigned long long)g_an_push_full);
                }
            }
            if (left > 0) {
                if (mix_timer && left > (double)qf.QuadPart / 2000.0) {
                    /* Sleep until ~0.4 ms before due using hi-res timer, then yield. */
                    LONGLONG wait_100ns = (LONGLONG)((left * 1e7 / (double)qf.QuadPart) - 4000.0);
                    if (wait_100ns < 1000) wait_100ns = 1000;
                    LARGE_INTEGER dt; dt.QuadPart = -wait_100ns;
                    if (SetWaitableTimer(mix_timer, &dt, 0, NULL, NULL, FALSE))
                        WaitForSingleObject(mix_timer, 20);
                    else
                        SwitchToThread();
                } else if (!mix_timer && left > (double)qf.QuadPart / 667) {
                    Sleep(1);
                } else {
                    SwitchToThread();
                }
                continue;
            }
            /* More than 1.5 periods (~8 ms) behind: drop the backlog instead of
             * mixing it in a burst. A burst of 8 blocks in 2 ms overflowed the
             * guest queue (q16, capacity 2) in the device log at t=8245466.9. */
            if (-left > 1.5 * period) due = (double)now.QuadPart;
            double step = period;
#if AUDIO_BACKEND_WASAPI
            if (room >= 0) {
                const UINT32 queued = s_wasapi_buf_frames - (UINT32)room;
                if (queued > q_hi) step += period / 16;       /* device slower than QPC */
                else if (queued < q_lo) step -= period / 16;  /* device faster */
                g_audio_q_sum += queued; g_audio_q_n++; if (queued < g_audio_q_min) g_audio_q_min = queued;
            }
#elif AUDIO_BACKEND_XAUDIO2
            if (s_xa_source) {
                const UINT32 queued = (UINT32)InterlockedCompareExchange(&s_xa_busy, 0, 0) * CELL_AUDIO_BLOCK_SAMPLES;
                if (queued > xa_hi) step += period / 16;
                else if (queued < xa_lo) step -= period / 16;
                g_audio_q_sum += queued; g_audio_q_n++; if (queued < g_audio_q_min) g_audio_q_min = queued;
            }
#endif
            due += step;
        }
        blocks++;
        /* Mix and submit one block */
        audio_mix_one_block();
        /* AUDIO_PEAK=1: report the mixed block's peak amplitude periodically so
         * "is any port producing sound" is answerable (LBP Bink movie audio). */
        { static int _ap = -1; if (_ap < 0) _ap = getenv("AUDIO_PEAK") ? 1 : 0;
          if (_ap) { static unsigned _n = 0; float pk = 0.0f;
            for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
                float a = s_mix_buffer[i]; if (a < 0) a = -a; if (a > pk) pk = a; }
            if ((++_n % 200) == 0 || (pk > 0.001f && _n < 40))
                fprintf(stderr, "[audio-peak] block#%u peak=%.4f\n", _n, pk); } }
        /* AUDIO_WAV=<file>: append the final mix as raw f32le stereo 48 kHz
         * (ffmpeg -f f32le -ar 48000 -ac 2 -i <file>). */
        { static FILE* _wf = (FILE*)-1;
          if (_wf == (FILE*)-1) { const char* e = getenv("AUDIO_WAV"); _wf = e ? fopen(e, "wb") : NULL;
            /* first block's time on the QPC microsecond clock LD_VIDEO also logs, so a muxer can line
             * the two up (Demon's Souls PLAY_DEMONS_SOULS_VIDEO.bat, NOTES fix 52) */
            if (_wf) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
                       fprintf(stderr, "[audio-wav] first block qpc_us=%llu\n",
                               (unsigned long long)((double)c.QuadPart * 1e6 / (double)f.QuadPart)); } }
          if (_wf) fwrite(s_mix_buffer, sizeof(float), CELL_AUDIO_BLOCK_SAMPLES * 2, _wf); }
        /* AUDIO_MUTE=1: the device gets silence (the mix, AUDIO_WAV and AUDIO_PEAK are unchanged) --
         * for background test runs on a machine someone is using. Value-aware (env_flag): the
         * shell writes "0" when unmuted and presence-only reads made that "on". */
        { static int mute = -1; if (mute < 0) mute = env_flag("AUDIO_MUTE");
          if (mute) memset(s_mix_buffer, 0, sizeof(float) * CELL_AUDIO_BLOCK_SAMPLES * 2); }
        audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
        /* AUDIO_RATE=1: blocks mixed vs real time, and frames dropped. */
        { static int on = -1; if (on < 0) on = getenv("AUDIO_RATE") ? 1 : 0;
          if (on) { static ULONGLONG t0; static unsigned n, z; static unsigned long long d0, u0;
            static float pk;   /* mixpeak: max |sample| in the window */
            ULONGLONG now = GetTickCount64(); if (!t0) t0 = now; n++;
            { int nz = 0; for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) if (s_mix_buffer[i] != 0.0f) { nz = 1; break; }
              if (!nz) z++; }
            { for (u32 i = 0; i < CELL_AUDIO_BLOCK_SAMPLES * 2; i++) {
                  float a = s_mix_buffer[i]; if (a < 0) a = -a; if (a > pk) pk = a; } }
            if (now - t0 >= 5000) {
                /* [audio-probe] notify + guest-write + receive counters (cumulative;
                 * delta two lines for the per-window rate). */
                uint64_t rn = 0, rto = 0; uint32_t nqid = 0;
                { for (int qi = 0; qi < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; qi++)
                      if (s_notify_queues[qi].in_use) { nqid = sys_event_find_queue_by_key(s_notify_queues[qi].key); break; } }
                if (nqid) sys_event_recv_stats(nqid, &rn, &rto);
                fprintf(stderr, "[audio-rate] %.1f blocks/s (real time 187.5), silent %.1f%%, dropped %.0f frames/s, underruns %llu, queue mean %.1f min %.1f ms, device buf %u push(ok/full/miss)=%llu/%llu/%llu ring_nz=%llu recv(n/to)=%llu/%llu mixpeak=%g%c",
                        n * 1000.0 / (now - t0), n ? 100.0 * z / n : 0.0, (g_audio_dropped - d0) * 1000.0 / (now - t0),
                        g_audio_underruns - u0,
                        g_audio_q_n ? g_audio_q_sum / (double)g_audio_q_n / 48.0 : -1.0,
                        g_audio_q_n ? g_audio_q_min / 48.0 : -1.0,
                #if AUDIO_BACKEND_WASAPI
                        (unsigned)s_wasapi_buf_frames,
                        g_an_push_ok, g_an_push_full, g_an_push_miss, g_an_ring_nz,
                        (unsigned long long)rn, (unsigned long long)rto, (double)pk, 10);
                #elif AUDIO_BACKEND_XAUDIO2
                        (unsigned)(XA_NUM_BUFFERS * CELL_AUDIO_BLOCK_SAMPLES),
                        g_an_push_ok, g_an_push_full, g_an_push_miss, g_an_ring_nz,
                        (unsigned long long)rn, (unsigned long long)rto, (double)pk, 10);
                #else
                        0u,
                        g_an_push_ok, g_an_push_full, g_an_push_miss, g_an_ring_nz,
                        (unsigned long long)rn, (unsigned long long)rto, (double)pk, 10);
                #endif
                n = z = 0; pk = 0.0f; d0 = g_audio_dropped; u0 = g_audio_underruns; t0 = now;
                g_audio_q_sum = g_audio_q_n = 0; g_audio_q_min = 0xFFFFFFFFu; } } }

        /* Notify event queues */
        audio_notify_event_queues();
    }

    if (mix_timer) CloseHandle(mix_timer);

    printf("[cellAudio] Mixing thread stopped\n");
    return 0;
}
#else
#include <time.h>
#include <sched.h>
#include <dirent.h>
#include <unistd.h>   /* access */

static unsigned long long s_posix_underruns;   /* device ran dry (AUDIO_RATE) */
static double audio_now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* audio_rt_thread.c: a real-time (time-constraint) thread on macOS. */
int ps3_audio_thread_realtime(void);
static void audio_thread_realtime(void)
{
    if (ps3_audio_thread_realtime() != 0)
        fprintf(stderr, "[cellAudio] real-time mixing thread unavailable\n");
}

/* macOS / Linux mixing thread, on the Windows loop's design (see above): one
 * block every 5.33 ms on the monotonic clock, never in bursts. The old loop
 * mixed a block, slept 2 ms (5 ms once SDL held four blocks) and mixed again:
 * ~2.6 blocks per period until the queue filled, then a pause -- the burst
 * pattern that makes Demon's Souls' cellSurMixer (it writes the block at the
 * current read index) play every other block as silence, heard as choppy,
 * sped-up sound. SDL's queue only absorbs jitter: it is held at
 * PS3_AUDIO_TARGET_MS (default 20) +/- one block by stretching or shrinking
 * the period by 1/16 when the device clock drifts, each underrun raises the
 * target one block (to at most 60 ms), and more than 50 ms behind drops the
 * backlog instead of mixing it in a burst. AUDIO_DEVICE_PACED=1 brings the old
 * loop back; AUDIO_RATE=1 reports the rate, the queue and the underruns. */
static void* audio_mix_thread_func(void* arg)
{
    (void)arg;
    printf("[cellAudio] Mixing thread started\n");

    if (getenv("AUDIO_DEVICE_PACED")) {
        while (s_mix_thread_running) {
            audio_mix_one_block();
            audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
            audio_notify_event_queues();
            usleep(audio_backend_queued_samples() > CELL_AUDIO_BLOCK_SAMPLES * 4 ? 5000 : 2000);
        }
        printf("[cellAudio] Mixing thread stopped\n");
        return NULL;
    }

    audio_thread_realtime();
    const double period = (double)CELL_AUDIO_BLOCK_SAMPLES * 1e9 / CELL_AUDIO_SAMPLE_RATE;
    const int have_dev = audio_backend_room() >= 0;
    u32 target = 20u * (CELL_AUDIO_SAMPLE_RATE / 1000);
    { const char* e = getenv("PS3_AUDIO_TARGET_MS"); const int ms = e ? atoi(e) : 20;
      if (ms >= 5 && ms <= 200) target = (u32)ms * (CELL_AUDIO_SAMPLE_RATE / 1000); }
    const u32 target_max = 60u * (CELL_AUDIO_SAMPLE_RATE / 1000);
    if (have_dev) {   /* start at the target, so the first jitter does not run the device dry */
        static float silence[CELL_AUDIO_BLOCK_SAMPLES * 2];
        for (u32 f = 0; f + CELL_AUDIO_BLOCK_SAMPLES <= target; f += CELL_AUDIO_BLOCK_SAMPLES)
            audio_backend_submit(silence, CELL_AUDIO_BLOCK_SAMPLES);
        fprintf(stderr, "[cellAudio] mixing on a 5.33 ms clock, device queue held at %.1f ms\n",
                target / 48.0);
    }
    const int rate_log = getenv("AUDIO_RATE") ? 1 : 0;
    double due = audio_now_ns(), last_mix = 0, worst_gap = 0, t_log = due;
    unsigned long long blocks = 0, n_log = 0, under_log = 0, late_drops = 0;
    double q_sum = 0; u32 q_min = 0xFFFFFFFFu; unsigned q_n = 0;

    while (s_mix_thread_running) {
        double now = audio_now_ns();
        const double left = due - now;
        if (left > 0) {
            if (left > 1.5e6) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL); }
            else if (left > 2e5) sched_yield();
            continue;
        }
        if (-left > 1.5 * period) {   /* [AUDIO-HITCH] (diagnostic), late by more than 1.5 periods */
            static int hitch_lines = 0;
            if (hitch_lines++ < 200)
                fprintf(stderr, "[AUDIO-HITCH] t=%.1f late_ms=%.2f xa_busy=-1 push_full=%llu\n",
                        (double)ps3_qpc_us() / 1000.0, -left / 1e6,
                        (unsigned long long)g_an_push_full);
        }
        if (-left > 50e6) { due = now; late_drops++; }   /* a hitch: no burst to catch up */
        double step = period;
        if (have_dev) {
            const u32 queued = audio_backend_queued_samples();
            if (blocks > 64 && queued < CELL_AUDIO_BLOCK_SAMPLES / 2) {
                s_posix_underruns++;
                if (target + CELL_AUDIO_BLOCK_SAMPLES <= target_max) {
                    target += CELL_AUDIO_BLOCK_SAMPLES;
                    fprintf(stderr, "[cellAudio] device ran dry: queue now held at %.1f ms\n", target / 48.0);
                }
            }
            if (queued > target + CELL_AUDIO_BLOCK_SAMPLES) step += period / 16;       /* device slower */
            else if (queued + CELL_AUDIO_BLOCK_SAMPLES < target) step -= period / 16;  /* device faster */
            q_sum += queued; q_n++; if (queued < q_min) q_min = queued;
        }
        due += step;
        if (last_mix > 0 && now - last_mix > worst_gap) worst_gap = now - last_mix;
        last_mix = now;
        blocks++; n_log++;

        audio_mix_one_block();
        /* AUDIO_WAV=<file>: the final mix as raw f32le stereo 48 kHz, as on Windows; each second (and the
         * first block) logs the block number on the monotonic clock cellPad's PAD_SCRIPT presses are
         * logged on (mono_us), for press-to-sound timing. */
        { static FILE* wf = (FILE*)-1; static unsigned long long wn;
          if (wf == (FILE*)-1) { const char* e = getenv("AUDIO_WAV"); wf = e ? fopen(e, "wb") : NULL; }
          if (wf) {
              if (wn % 187 == 0)
                  fprintf(stderr, "[audio-wav] block %llu mono_us=%llu\n", wn, (unsigned long long)(now / 1000.0));
              fwrite(s_mix_buffer, sizeof(float), CELL_AUDIO_BLOCK_SAMPLES * 2, wf);
              wn++;
          } }
        { static int mute = -1; if (mute < 0) mute = env_flag("AUDIO_MUTE");
          if (mute) memset(s_mix_buffer, 0, sizeof(float) * CELL_AUDIO_BLOCK_SAMPLES * 2); }
        audio_backend_submit(s_mix_buffer, CELL_AUDIO_BLOCK_SAMPLES);
        audio_notify_event_queues();

        if (rate_log && now - t_log >= 5e9) {
            /* + the CPU share of the thread that renders the voices (Demon's Souls' synth2 SPU thread):
             * near 100% of a core it falls behind and sounds come late (NOTES fixes 59, 143). */
            double voice_cpu = -1.0;
#if defined(__linux__)
            { static char path[64]; static unsigned long long run0; static double t0v;
              if (!path[0] || access(path, R_OK) != 0) {
                  path[0] = 0;
                  DIR* d = opendir("/proc/self/task"); struct dirent* de;
                  while (d && (de = readdir(d))) {
                      char cp[64], nm[32] = {0}; snprintf(cp, sizeof cp, "/proc/self/task/%s/comm", de->d_name);
                      FILE* f = fopen(cp, "r");
                      if (f) { if (fgets(nm, sizeof nm, f) && strstr(nm, "synth"))
                                   snprintf(path, sizeof path, "/proc/self/task/%s/schedstat", de->d_name);
                               fclose(f); }
                  }
                  if (d) closedir(d);
                  run0 = 0;
              }
              if (path[0]) {
                  FILE* f = fopen(path, "r"); unsigned long long run = 0;
                  if (f) { if (fscanf(f, "%llu", &run) != 1) run = 0; fclose(f); }
                  if (run0 && run >= run0) voice_cpu = (double)(run - run0) / (now - t0v) * 100.0;
                  run0 = run; t0v = now;
              } }
#endif
            fprintf(stderr, "[audio-rate] %.1f blocks/s (real time 187.5), underruns %llu, late drops %llu,"
                            " queue mean %.1f min %.1f ms (target %.1f), worst gap %.1f ms, voice thread %.0f%%\n",
                    n_log * 1e9 / (now - t_log), s_posix_underruns - under_log, late_drops,
                    q_n ? q_sum / q_n / 48.0 : -1.0, q_n ? q_min / 48.0 : -1.0, target / 48.0,
                    worst_gap / 1e6, voice_cpu);
            t_log = now; n_log = 0; under_log = s_posix_underruns; late_drops = 0;
            q_sum = 0; q_n = 0; q_min = 0xFFFFFFFFu; worst_gap = 0;
        }
    }

    printf("[cellAudio] Mixing thread stopped\n");
    return NULL;
}
#endif

static int audio_start_mix_thread(void)
{
    s_mix_thread_running = 1;

#ifdef _WIN32
    s_mix_thread = (HANDLE)_beginthreadex(NULL, 0, audio_mix_thread_func,
                                           NULL, 0, NULL);
    if (!s_mix_thread) {
        s_mix_thread_running = 0;
        return -1;
    }
#else
    if (pthread_create(&s_mix_thread, NULL, audio_mix_thread_func, NULL) != 0) {
        s_mix_thread_running = 0;
        return -1;
    }
    s_mix_thread_live = 1;
#endif
    return 0;
}

static void audio_stop_mix_thread(void)
{
    s_mix_thread_running = 0;
#ifdef _WIN32
    if (s_mix_thread) {
        WaitForSingleObject(s_mix_thread, 2000);
        CloseHandle(s_mix_thread);
        s_mix_thread = NULL;
    }
#else
    /* Same guard. Init leaves s_audio_initialized set even when the mixing
     * thread failed to start ("continuing silently" -- a title without audio
     * still runs), so Quit reaches here with s_mix_thread never assigned.
     * pthread_t has no null value to test, and joining an unset one, or
     * joining the same one twice, is undefined rather than an error the way
     * WaitForSingleObject on a null HANDLE is. */
    if (s_mix_thread_live) {
        pthread_join(s_mix_thread, NULL);
        s_mix_thread_live = 0;
    }
#endif
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellAudioInit(void)
{
    ds_boot_log_c("[boot] cellAudioInit begin (native XAudio2 on Xbox)");
    /* PS3_NO_AUDIO=1: report that the audio library is unavailable. Middleware
     * that drives its mixer through SPU jobs will otherwise block the whole boot
     * waiting on work we cannot yet complete; failing here lets a title take its
     * silent path and keep going. Diagnostic first, workaround second. */
    if (getenv("PS3_NO_AUDIO")) {
        printf("[cellAudio] PS3_NO_AUDIO -- reporting audio unavailable\n");
        return (s32)CELL_AUDIO_ERROR_NOT_INIT;
    }
    printf("[cellAudio] Init()\n");

    if (s_audio_initialized)
        return CELL_AUDIO_ERROR_ALREADY_INIT;

    memset(s_ports, 0, sizeof(s_ports));
    memset(s_notify_queues, 0, sizeof(s_notify_queues));
    mutex_init(&s_audio_mutex);

    ps3_sdl_lock();
    const int audio_rc = audio_backend_init();
    ds_boot_log_c("[boot] audio backend init result=%d", audio_rc);
    ps3_sdl_unlock();
    if (audio_rc < 0) {
        printf("[cellAudio] WARNING: Audio backend init failed, continuing silently\n");
        /* Don't fail -- games should still run without audio */
    }


#ifdef _WIN32
    { LARGE_INTEGER f, c;
      QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
      s_audio_start_us = (u64)(c.QuadPart / f.QuadPart) * 1000000ULL +
          (u64)(c.QuadPart % f.QuadPart) * 1000000ULL / (u64)f.QuadPart; }
#else
    { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
      s_audio_start_us = (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL; }
#endif
    if (audio_start_mix_thread() < 0) {
        printf("[cellAudio] WARNING: Could not start mixing thread\n");
    }

    s_audio_initialized = 1;
    return CELL_OK;
}

s32 cellAudioQuit(void)
{
    printf("[cellAudio] Quit()\n");

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    audio_stop_mix_thread();
    audio_backend_shutdown();

    /* Port buffers live in the guest vm_base arena (bump-allocated, not host
     * malloc) -- just drop the references; never free() them. */
    for (int i = 0; i < CELL_AUDIO_PORT_MAX; i++) {
        s_ports[i].buffer = NULL;
        s_ports[i].in_use = 0;
        s_ports[i].running = 0;
    }

    mutex_destroy(&s_audio_mutex);
    s_audio_initialized = 0;
    return CELL_OK;
}

s32 cellAudioPortOpen(const CellAudioPortParam* param, u32* portNum)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    /* param / portNum are GUEST addresses; translate, and read the BE u64 param
     * fields via vm_read64 (a raw param->nChannel faults / is host-endian). */
    uint32_t param_ea   = (uint32_t)(uintptr_t)param;
    uint32_t portNum_ea = (uint32_t)(uintptr_t)portNum;
    if (!param_ea || !portNum_ea)
        return CELL_AUDIO_ERROR_PARAM;

    u64 nch  = vm_read64(param_ea + 0);   /* nChannel */
    u64 nblk = vm_read64(param_ea + 8);   /* nBlock   */
    printf("[cellAudio] PortOpen(nChannel=%llu, nBlock=%llu)\n",
           (unsigned long long)nch, (unsigned long long)nblk);

    if (nch != CELL_AUDIO_PORT_2CH && nch != CELL_AUDIO_PORT_8CH)
        return CELL_AUDIO_ERROR_PARAM;
    if (nblk != CELL_AUDIO_BLOCK_8 && nblk != CELL_AUDIO_BLOCK_16 && nblk != CELL_AUDIO_BLOCK_32)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);

    /* Find a free port slot */
    s32 found = -1;
    for (u32 i = 0; i < CELL_AUDIO_PORT_MAX; i++) {
        if (!s_ports[i].in_use) {
            found = (s32)i;
            break;
        }
    }

    if (found < 0) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PORT_FULL;
    }

    AudioPortSlot* port = &s_ports[found];
    port->in_use  = 1;
    port->running = 0;
    /* Store the decoded (host-endian) param values, not the raw BE guest bytes. */
    memset(&port->param, 0, sizeof(port->param));
    port->param.nChannel = nch;
    port->param.nBlock   = nblk;
    port->read_index  = 0;
    port->write_index = 0;

    /* Allocate the audio buffer in GUEST memory so portAddr/readIndexAddr are
     * real guest addresses (the game's mixer -- FMOD here -- writes PCM there
     * and validates them as 1 MB-aligned guest pointers; a host pointer trips
     * its "invalid parameter" check). Bump from a free main-memory window; the
     * host-side `buffer` is just the vm_base view of the same bytes. */
    u32 buf_samples = (u32)(nblk * CELL_AUDIO_BLOCK_SAMPLES * nch);
    port->buf_size = buf_samples * (u32)sizeof(float);

    /* Each port reuses its own two pages in the runtime-owned audio window. */
    _Static_assert(CELL_AUDIO_PORT_MAX * VM_AUDIO_PORT_SIZE <= VM_AUDIO_SIZE,
                   "Audio port storage exceeds its reserved VM window");
    u32 guest_buf = VM_AUDIO_BASE + (u32)found * VM_AUDIO_PORT_SIZE;
    u32 guest_ridx = guest_buf + 0x100000u;
    if (vm_commit(guest_buf, VM_AUDIO_PORT_SIZE) != CELL_OK) {
        port->in_use = 0;
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_AUDIOSYSTEM;
    }

    port->buffer = (float*)(vm_base + guest_buf);     /* host view of guest buffer */
    memset(port->buffer, 0, port->buf_size);
    vm_write64(guest_ridx, 0);                        /* read index counter (u64, see below) */

    port->port_addr     = guest_buf;
    port->read_idx_addr = guest_ridx;

    vm_write32(portNum_ea, (u32)found);   /* guest out-param */

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortClose(u32 portNum)
{
    printf("[cellAudio] PortClose(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    mutex_lock(&s_audio_mutex);

    if (!s_ports[portNum].in_use) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    }

    /* buffer points INTO the guest vm_base arena (reserved per port in PortOpen),
     * not a host malloc -- do NOT free() it (that corrupts the host heap).
     * The guest window is reclaimed wholesale when vm_base is released. */
    s_ports[portNum].buffer = NULL;

    s_ports[portNum].in_use  = 0;
    s_ports[portNum].running = 0;

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortStart(u32 portNum)
{
    printf("[cellAudio] PortStart(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (s_ports[portNum].running)
        return CELL_AUDIO_ERROR_PORT_ALREADY_RUN;

    mutex_lock(&s_audio_mutex);
    s_ports[portNum].running = 1;
    mutex_unlock(&s_audio_mutex);

    return CELL_OK;
}

s32 cellAudioPortStop(u32 portNum)
{
    printf("[cellAudio] PortStop(port=%u)\n", portNum);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (!s_ports[portNum].running)
        return CELL_AUDIO_ERROR_PORT_NOT_RUN;

    mutex_lock(&s_audio_mutex);
    s_ports[portNum].running = 0;
    mutex_unlock(&s_audio_mutex);

    return CELL_OK;
}

/* cellAudioSetPortLevel(portNum, level) -- NID 0x56DFE179. Unimplemented, the call returned with r3
 * untouched, so the caller read its own port number back as a status (MultiStream calls it 17
 * times during Demon's Souls' boot). The level is a float: f1, hence the context handler. */
s32 cellAudioSetPortLevel(u32 portNum, float level)
{
    static int n = 0;
    if (PS3_LOG_FIRST(n, 8)) printf("[cellAudio] SetPortLevel(port=%u, level=%.3f)\n", portNum, level);
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    if (!(level >= 0.0f)) return CELL_AUDIO_ERROR_PARAM;
    mutex_lock(&s_audio_mutex);
    s_ports[portNum].param.level = level;
    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}
static void hle_audio_set_port_level(ppu_context* ctx)
{
    ctx->gpr[3] = (u64)(s64)cellAudioSetPortLevel((u32)ctx->gpr[3], (float)ctx->fpr[1]);
}
void audio_register_ctx(void)
{
    extern void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*));
    ps3_hle_register_ctx(0x56DFE179u, "cellAudioSetPortLevel", hle_audio_set_port_level);
}

s32 cellAudioGetPortBlockTag(u32 portNum, u64 blockNo, u64* tag)
{
    uint32_t tag_ea = (uint32_t)(uintptr_t)tag;
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PARAM;
    if (!s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    if (!tag_ea)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    AudioPortSlot* port = &s_ports[portNum];
    u64 nblk = port->param.nBlock ? port->param.nBlock : 1;
    if (blockNo >= nblk) {
        mutex_unlock(&s_audio_mutex);
        return CELL_AUDIO_ERROR_PARAM;
    }
    u64 t = port->read_index + blockNo - (port->read_index % nblk);
    if (blockNo < port->read_index % nblk) t += nblk;
    mutex_unlock(&s_audio_mutex);

    vm_write64(tag_ea, t);
    return CELL_OK;
}

s32 cellAudioGetPortTimestamp(u32 portNum, u64 tag, u64* stamp)
{
    uint32_t stamp_ea = (uint32_t)(uintptr_t)stamp;
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (portNum >= CELL_AUDIO_PORT_MAX)
        return CELL_AUDIO_ERROR_PARAM;
    if (!s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;
    if (!stamp_ea)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    u64 global_counter = s_ports[portNum].read_index;
    mutex_unlock(&s_audio_mutex);
    if (tag > global_counter)
        return CELL_AUDIO_ERROR_TAG_NOT_FOUND;

    u64 t = s_audio_start_us + tag * 256000000ULL / 48000ULL;
    vm_write64(stamp_ea, t);
    return CELL_OK;
}

/* cellAudioCreateNotifyEventQueue(sys_event_queue_t* id, u64* key)
 *
 * Creates the queue the game will block on for audio-period events, and
 * registers it for notification in one step -- the game never calls
 * SetNotifyEventQueue for this one.
 *
 * This was missing entirely. YDKJ imports it, got the unimplemented-NID path,
 * and then blocked on an id nothing had created: sys_event_queue_receive
 * answered CELL_ESRCH every time and the title logged 1.7 MILLION
 * "ERROR - LIBAUDIO DROPOUT" lines in a 60 s run.
 *
 * Both params are GUEST addresses and both are big-endian out-values; the id
 * is 32-bit and the key 64-bit, so they cannot be written with a plain store. */
s32 cellAudioCreateNotifyEventQueue(u32* id, u64* key)
{
    uint32_t id_ea  = (uint32_t)(uintptr_t)id;
    uint32_t key_ea = (uint32_t)(uintptr_t)key;

    printf("[cellAudio] CreateNotifyEventQueue(id_ea=0x%08X key_ea=0x%08X)\n",
           id_ea, key_ea);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;
    if (!id_ea || !key_ea)
        return CELL_AUDIO_ERROR_PARAM;

    /* A distinct key per queue: the notify path resolves queues BY KEY, and the
     * game creates its other queues with key 0, so reusing 0 here would make
     * find_queue_by_key ambiguous and post audio events to whichever matched. */
    static uint64_t s_next_key = 0x8000000000000001ull;
    uint64_t k = s_next_key++;

    uint32_t qid = sys_event_queue_create_direct(k, 8);
    if (!qid)
        return CELL_AUDIO_ERROR_EVENT_QUEUE;

    mutex_lock(&s_audio_mutex);
    int slot = -1;
    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) { slot = i; break; }
    }
    if (slot < 0) { mutex_unlock(&s_audio_mutex); return CELL_AUDIO_ERROR_PARAM; }
    s_notify_queues[slot].in_use = 1;
    s_notify_queues[slot].key    = k;
    mutex_unlock(&s_audio_mutex);

    vm_write32(id_ea, qid);
    vm_write64(key_ea, k);
    printf("[cellAudio] CreateNotifyEventQueue -> id=%u key=0x%llX\n",
           qid, (unsigned long long)k);
    return CELL_OK;
}

s32 cellAudioSetNotifyEventQueue(u64 key)
{
    printf("[cellAudio] SetNotifyEventQueue(key=0x%llX)\n",
           (unsigned long long)key);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    mutex_lock(&s_audio_mutex);

    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (!s_notify_queues[i].in_use) {
            s_notify_queues[i].in_use = 1;
            s_notify_queues[i].key = key;
            mutex_unlock(&s_audio_mutex);
            return CELL_OK;
        }
    }

    mutex_unlock(&s_audio_mutex);
    return CELL_AUDIO_ERROR_PARAM; /* no free slots */
}

s32 cellAudioRemoveNotifyEventQueue(u64 key)
{
    printf("[cellAudio] RemoveNotifyEventQueue(key=0x%llX)\n",
           (unsigned long long)key);

    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    mutex_lock(&s_audio_mutex);

    for (int i = 0; i < CELL_AUDIO_MAX_NOTIFY_EVENT_QUEUES; i++) {
        if (s_notify_queues[i].in_use && s_notify_queues[i].key == key) {
            s_notify_queues[i].in_use = 0;
            mutex_unlock(&s_audio_mutex);
            return CELL_OK;
        }
    }

    mutex_unlock(&s_audio_mutex);
    return CELL_AUDIO_ERROR_PARAM;
}

s32 cellAudioGetPortConfig(u32 portNum, CellAudioPortConfig* config)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !s_ports[portNum].in_use)
        return CELL_AUDIO_ERROR_PORT_NOT_OPEN;

    if (!config)
        return CELL_AUDIO_ERROR_PARAM;

    /* `config` is a GUEST address; write the BE struct field-by-field at its
     * guest offsets (8-byte aligned u64s). */
    uint32_t cfg = (uint32_t)(uintptr_t)config;
    if (!cfg)
        return CELL_AUDIO_ERROR_PARAM;

    mutex_lock(&s_audio_mutex);
    AudioPortSlot* port = &s_ports[portNum];

    /* CellAudioPortConfig (cell/audio.h). sys_addr_t is uintptr_t, which on the
     * 32-bit PPU ABI is FOUR bytes -- not eight. Writing the two sys_addr_t
     * fields as u64 shifted every field past it and left the game reading the
     * high (zero) half of readIndexAddr as its pointer:
     *   sys_addr_t readIndexAddr;  u32 @  0
     *   uint32_t   status;         u32 @  4
     *   uint64_t   nChannel;       u64 @  8
     *   uint64_t   nBlock;         u64 @ 16
     *   uint32_t   portSize;       u32 @ 24
     *   sys_addr_t portAddr;       u32 @ 28      -> 32 bytes */
    vm_write32(cfg +  0, (u32)port->read_idx_addr);                          /* readIndexAddr */
    vm_write32(cfg +  4, port->running ? CELL_AUDIO_STATUS_RUN
                                       : CELL_AUDIO_STATUS_READY);           /* status */
    vm_write64(cfg +  8, port->param.nChannel);                             /* nChannel */
    vm_write64(cfg + 16, port->param.nBlock);                               /* nBlock */
    vm_write32(cfg + 24, port->buf_size);                                   /* portSize */
    vm_write32(cfg + 28, (u32)port->port_addr);                             /* portAddr */

    { static int _n = 0; if (PS3_LOG_FIRST(_n, 24))
        fprintf(stderr, "[cellAudio] GetPortConfig(port=%u) status=%s bufEA=0x%08X ridxEA=0x%08X\n",
                portNum, port->running ? "RUN" : "READY",
                (u32)port->port_addr, (u32)port->read_idx_addr); }

    mutex_unlock(&s_audio_mutex);
    return CELL_OK;
}

s32 cellAudioPortGetStatus(u32 portNum, u32* status)
{
    if (!s_audio_initialized)
        return CELL_AUDIO_ERROR_NOT_INIT;

    if (portNum >= CELL_AUDIO_PORT_MAX || !status)
        return CELL_AUDIO_ERROR_PARAM;

    if (!s_ports[portNum].in_use) {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_CLOSE);
    } else if (s_ports[portNum].running) {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_RUN);
    } else {
        vm_write32((u32)(uintptr_t)status, CELL_AUDIO_STATUS_READY);
    }

    return CELL_OK;
}

s32 cellAudioSetPersonalDevice(s32 iPersonalStream, s32 iDevice)
{
    (void)iPersonalStream;
    (void)iDevice;
    printf("[cellAudio] SetPersonalDevice(stream=%d, device=%d) - stub\n",
           iPersonalStream, iDevice);
    return CELL_OK;
}

s32 cellAudioUnsetPersonalDevice(s32 iPersonalStream)
{
    (void)iPersonalStream;
    printf("[cellAudio] UnsetPersonalDevice(stream=%d) - stub\n", iPersonalStream);
    return CELL_OK;
}
