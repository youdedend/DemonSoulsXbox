#!/usr/bin/env python3
"""Execute the actual Xbox audio backend with fault-injectable C SDK mocks.

This tests control flow/ownership/callbacks, not console audio or SDK ABI.
The Windows build separately requires a real XAudio2Create PE import.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    text = (ROOT / "ps3recomp/libs/audio/cellAudio.c").read_text()
    start = text.index("#include <xaudio2.h>")
    end = text.index("#endif /* AUDIO_BACKEND_XAUDIO2 */", start)
    backend = text[start:end]
    header = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#define __stdcall
#define WINAPI_FAMILY_PARTITION(x) 0
#define PS3RECOMP_UWP 1
#define CELL_AUDIO_BLOCK_SAMPLES 256
#define CELL_AUDIO_SAMPLE_RATE 48000
#define XAUDIO2_DEFAULT_PROCESSOR 1
#define XAUDIO2_DEFAULT_FREQ_RATIO 2.0f
#define XAUDIO2_COMMIT_NOW 0
#define COINIT_MULTITHREADED 0
#define WAVE_FORMAT_IEEE_FLOAT 3
#define AudioCategory_GameEffects 6
#define SRWLOCK_INIT 0
#define S_OK 0
#define FAILED(x) ((int32_t)(x) < 0)
#define SUCCEEDED(x) (!FAILED(x))
typedef int32_t HRESULT;
typedef int32_t LONG;
typedef int SRWLOCK;
typedef uint32_t UINT32, u32;
typedef uint16_t WORD;
typedef unsigned char BYTE;
typedef uint64_t ULONGLONG;
typedef struct { int live; } IXAudio2, IXAudio2MasteringVoice, IXAudio2SourceVoice;
typedef struct IXAudio2VoiceCallback IXAudio2VoiceCallback;
struct IXAudio2VoiceCallbackVtbl {
    void (*OnVoiceProcessingPassStart)(IXAudio2VoiceCallback*, UINT32);
    void (*OnVoiceProcessingPassEnd)(IXAudio2VoiceCallback*);
    void (*OnStreamEnd)(IXAudio2VoiceCallback*);
    void (*OnBufferStart)(IXAudio2VoiceCallback*, void*);
    void (*OnBufferEnd)(IXAudio2VoiceCallback*, void*);
    void (*OnLoopEnd)(IXAudio2VoiceCallback*, void*);
    void (*OnVoiceError)(IXAudio2VoiceCallback*, void*, HRESULT);
};
struct IXAudio2VoiceCallback { const struct IXAudio2VoiceCallbackVtbl* lpVtbl; };
typedef struct { WORD wFormatTag, nChannels; UINT32 nSamplesPerSec, nAvgBytesPerSec; WORD nBlockAlign, wBitsPerSample; } WAVEFORMATEX;
typedef struct { UINT32 AudioBytes; const BYTE* pAudioData; } XAUDIO2_BUFFER;
static IXAudio2 engine, master, source;
static IXAudio2VoiceCallback* callback;
static int fail_at, null_at, call_index, lock_depth, com_balance, pending, timeout, voice_fail;
static HRESULT com_hr;
static ULONGLONG ticks;
static u32 g_audio_dropped;
static char logs[16384];
static void ds_boot_log_c(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    size_t n = strlen(logs);
    vsnprintf(logs+n, sizeof logs-n, fmt, ap); va_end(ap);
}
static LONG InterlockedIncrement(volatile LONG* p) { return ++*p; }
static LONG InterlockedDecrement(volatile LONG* p) { return --*p; }
static LONG InterlockedExchange(volatile LONG* p, LONG v) { LONG old=*p; *p=v; return old; }
static LONG InterlockedCompareExchange(volatile LONG* p, LONG v, LONG cmp) { LONG old=*p; if(old==cmp)*p=v; return old; }
static void AcquireSRWLockExclusive(SRWLOCK* p) { (void)p; assert(!lock_depth); ++lock_depth; }
static void ReleaseSRWLockExclusive(SRWLOCK* p) { (void)p; assert(lock_depth==1); --lock_depth; }
static HRESULT CoInitializeEx(void* p, int flags) { (void)p; assert(flags==COINIT_MULTITHREADED); if(SUCCEEDED(com_hr))++com_balance; return com_hr; }
static void CoUninitialize(void) { assert(com_balance>0); --com_balance; }
static HRESULT step(void) { ++call_index; return call_index==fail_at ? (HRESULT)0x88960001 : S_OK; }
static HRESULT create(void** out, IXAudio2* object) {
    HRESULT hr=step();
    assert(!object->live);
    if(SUCCEEDED(hr) && call_index!=null_at) { object->live=1; *out=object; }
    return hr;
}
static HRESULT XAudio2Create(IXAudio2** out, UINT32 flags, UINT32 processor) {
    assert(lock_depth && com_balance && !flags && processor==XAUDIO2_DEFAULT_PROCESSOR);
    return create((void**)out, &engine);
}
static HRESULT IXAudio2_CreateMasteringVoice(IXAudio2* e, IXAudio2MasteringVoice** out,
        int channels, int rate, int flags, void* device, void* chain, int category) {
    assert(e==&engine && engine.live && channels==2 && rate==48000);
    (void)flags; (void)device; (void)chain; (void)category;
    return create((void**)out, &master);
}
static HRESULT IXAudio2_CreateSourceVoice(IXAudio2* e, IXAudio2SourceVoice** out,
        WAVEFORMATEX* fmt, int flags, float ratio, IXAudio2VoiceCallback* cb, void* sends, void* chain) {
    assert(e==&engine && master.live && fmt->wBitsPerSample==32 && fmt->nChannels==2);
    (void)flags; (void)ratio; (void)sends; (void)chain;
    callback=cb;
    /* Exercise EVERY slot, just as the real engine is entitled to do. */
    cb->lpVtbl->OnVoiceProcessingPassStart(cb, 2048);
    cb->lpVtbl->OnVoiceProcessingPassEnd(cb);
    cb->lpVtbl->OnStreamEnd(cb);
    cb->lpVtbl->OnBufferStart(cb, NULL);
    cb->lpVtbl->OnLoopEnd(cb, NULL);
    cb->lpVtbl->OnVoiceError(cb, NULL, S_OK);
    return create((void**)out, &source);
}
static HRESULT IXAudio2SourceVoice_Start(IXAudio2SourceVoice* s, int flags, int op) {
    assert(s==&source && source.live); (void)flags; (void)op; return step();
}
static HRESULT IXAudio2SourceVoice_Stop(IXAudio2SourceVoice* s, int flags, int op) {
    assert(s->live); (void)flags; (void)op; return S_OK;
}
static void IXAudio2SourceVoice_DestroyVoice(IXAudio2SourceVoice* s) { assert(s->live); s->live=0; pending=0; }
static void IXAudio2MasteringVoice_DestroyVoice(IXAudio2MasteringVoice* m) { assert(m->live && !source.live); m->live=0; }
static void IXAudio2_Release(IXAudio2* e) { assert(e->live && !source.live && !master.live); e->live=0; }
static HRESULT IXAudio2SourceVoice_SubmitSourceBuffer(IXAudio2SourceVoice* s, XAUDIO2_BUFFER* b, void* list) {
    assert(s->live && b->AudioBytes && b->pAudioData); (void)list;
    HRESULT hr=step(); if(SUCCEEDED(hr))++pending; return hr;
}
static ULONGLONG GetTickCount64(void) { return ticks; }
static void Sleep(int ms) {
    ticks+=ms;
    if(pending && !timeout) {
        --pending;
        if(voice_fail)callback->lpVtbl->OnVoiceError(callback, NULL, (HRESULT)0x88960001);
        callback->lpVtbl->OnBufferEnd(callback, NULL);
    }
}
'''
    tests = r'''
static void reset(void) {
    assert(!engine.live && !master.live && !source.live && !lock_depth && !com_balance);
    assert(!s_xa && !s_xa_master && !s_xa_source && !s_xa_busy);
    fail_at=null_at=call_index=pending=timeout=voice_fail=0;
    com_hr=S_OK; ticks=0; logs[0]=0;
}
static void cleaned(void) {
    assert(!engine.live && !master.live && !source.live && !lock_depth && !com_balance);
    assert(!s_xa && !s_xa_master && !s_xa_source && !s_xa_busy);
}
int main(void) {
    reset(); assert(cellAudioHardwareDryRun()==0); cleaned();
    assert(strstr(logs, "XAudio2Create [SDK import] hr=0x00000000"));
    assert(strstr(logs, "SubmitSourceBuffer dry-run hr=0x00000000"));
    for(int stage=1;stage<=5;++stage) {
        reset(); fail_at=stage; assert(cellAudioHardwareDryRun()==-1); cleaned();
        assert(strstr(logs, "hr=0x88960001"));
        /* A failed attempt must not poison the next initialization. */
        reset(); assert(cellAudioHardwareDryRun()==0); cleaned();
    }
    for(int stage=1;stage<=3;++stage) {
        reset(); null_at=stage; assert(cellAudioHardwareDryRun()==-1); cleaned();
        assert(call_index==stage); /* S_OK + NULL is not a usable object. */
    }
    reset(); timeout=1; assert(cellAudioHardwareDryRun()==-1); assert(ticks==2000); cleaned();
    reset(); voice_fail=1; assert(cellAudioHardwareDryRun()==-1); cleaned();
    reset(); com_hr=(HRESULT)0x80010106; assert(cellAudioHardwareDryRun()==-1); assert(!call_index); cleaned();
    reset(); com_hr=1; assert(cellAudioHardwareDryRun()==0); cleaned(); /* S_FALSE balances */
    reset(); CoInitializeEx(NULL, COINIT_MULTITHREADED);
    assert(audio_backend_init()==0);
    int calls=call_index; assert(audio_backend_init()==0 && call_index==calls);
    float silence[CELL_AUDIO_BLOCK_SAMPLES*2]={0};
    fail_at=call_index+1; audio_backend_submit(silence, CELL_AUDIO_BLOCK_SAMPLES);
    assert(!s_xa_busy && g_audio_dropped==CELL_AUDIO_BLOCK_SAMPLES);
    assert(strstr(logs, "SubmitSourceBuffer mixer hr=0x88960001"));
    assert(audio_backend_room()>0 && audio_backend_queued_samples()==0); audio_backend_wait();
    audio_backend_shutdown(); audio_backend_shutdown(); CoUninitialize(); cleaned();
    puts("XAudio2 backend: success, 5 failures/retries, 3 NULL results, callbacks, timeout, voice error, COM and cleanup PASS");
}
'''
    compiler = os.environ.get("CC") or shutil.which("cc")
    if not compiler:
        raise RuntimeError("C compiler required for XAudio2 backend regressions")
    with tempfile.TemporaryDirectory(prefix="ds-xaudio2-") as temp:
        directory = Path(temp)
        (directory / "xaudio2.h").write_text(header)
        (directory / "audio.c").write_text(backend + tests)
        subprocess.run([compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-I", temp,
                        str(directory / "audio.c"), "-o", str(directory / "audio")], check=True, timeout=30)
        subprocess.run([str(directory / "audio")], check=True, timeout=10)


if __name__ == "__main__":
    main()
