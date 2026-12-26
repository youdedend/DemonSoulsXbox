#!/usr/bin/env python3
"""Execute production resync/reset/preflight and overlay barrier/fence/latch code.

Host COM mocks test sequencing and bounded failure behavior, not Xbox driver ABI.
"""
from pathlib import Path
from test_guest_boot_guards import run_fixture

ROOT = Path(__file__).resolve().parents[2]
backend = (ROOT / "ps3recomp/libs/video/rsx_d3d12_backend.c").read_text()
overlay = (ROOT / "xbox/ui/ui_d3d12.cpp").read_text()


def function(text, marker):
    start = text.index(marker)
    brace = text.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        if text[end] == "{": depth += 1
        if text[end] == "}": depth -= 1
        end += 1
    return text[start:end] + "\n"


prefix = r'''
#include <cstdint>
#include <cassert>
#include <cstdio>
#include <cstdarg>
#include <vector>
#include <limits>
using HRESULT=int32_t; using UINT=unsigned; using u32=unsigned; using UINT64=uint64_t;
constexpr HRESULT S_OK=0, E_POINTER=-1, E_FAIL=-2, DXGI_ERROR_DEVICE_RESET=-3, DXGI_ERROR_DEVICE_REMOVED=-4;
constexpr unsigned FRAME_COUNT=2, WAIT_OBJECT_0=0, WAIT_TIMEOUT=258;
#define FAILED(x) ((x)<0)
#define SUCCEEDED(x) ((x)>=0)
#define HRESULT_FROM_WIN32(x) (-(HRESULT)(x))
#define PS3RECOMP_UWP 1
static HRESULT removal=0;
static long InterlockedCompareExchange(volatile long* p,long exchange,long compare) { long old=*p; if(old==compare)*p=exchange; return old; }
'''
backend_mock = prefix + r'''
static unsigned actual_index=0, presents=0, queries=0, shutdowns=0, inits=0, refs=1;
static bool fail_init=false, lose_during_present=false;
struct Device; struct Swap; struct IUnknown;
struct DV { HRESULT (*GetDeviceRemovedReason)(Device*); };
struct SV { UINT (*GetCurrentBackBufferIndex)(Swap*); };
struct WV { void (*AddRef)(IUnknown*); void (*Release)(IUnknown*); };
struct Device { DV* lpVtbl; }; struct Swap { SV* lpVtbl; }; struct IUnknown { WV* lpVtbl; };
static HRESULT reason(Device*) { return removal; }
static UINT current(Swap*) { ++queries; return actual_index; }
static void add(IUnknown*) { ++refs; } static void release(IUnknown*) { --refs; }
static DV dv{reason}; static SV sv{current}; static WV wv{add,release};
static Device device{&dv}; static Swap swap{&sv}; static IUnknown window{&wv};
static struct { Device* device; Swap* swap_chain; UINT frame_index; UINT width,height; IUnknown* core_window; volatile long fence_device_lost; }
    s_d3d{&device,&swap,0,1920,1080,&window,0};
static void D3D_LOG(const char*,...) {}
static void rsx_d3d12_backend_shutdown() { ++shutdowns; s_d3d.device=nullptr; s_d3d.core_window=nullptr; --refs; }
static void rsx_d3d12_backend_set_core_window(IUnknown* w) { s_d3d.core_window=w; ++refs; }
static int rsx_d3d12_backend_init(u32 w,u32 h,const char*) {
    ++inits; assert(w==1920 && h==1080); if(fail_init)return -1;
    removal=0; s_d3d.device=&device; s_d3d.swap_chain=&swap; return 0;
}
'''
core = function(backend, "int rsx_d3d12_backend_device_status(void)") + function(backend, "int rsx_d3d12_resync_swapchain(void)")
recover = function(backend, "int rsx_d3d12_backend_recover(void)")
test_frames = function(backend, "int rsx_d3d12_backend_test_frames(unsigned count)")
run_fixture("d3d12_resync_reset", backend_mock + core + recover + r'''
static HRESULT s_test_present_result=0;
static unsigned s_test_present_count=0;
static void rsx_d3d12_backend_present() {
    assert(s_d3d.frame_index==actual_index && removal==0);
    ++presents; ++s_test_present_count; actual_index^=1;
    if(lose_during_present)removal=DXGI_ERROR_DEVICE_RESET;
}
''' + test_frames + r'''
int main() {
    for(unsigned n=0;n<10000;++n) { actual_index=n%2; s_d3d.frame_index=1-actual_index;
        assert(rsx_d3d12_resync_swapchain()==0 && s_d3d.frame_index==actual_index); }
    assert(rsx_d3d12_backend_test_frames(3)==0 && presents==3);
    removal=DXGI_ERROR_DEVICE_RESET; unsigned before=presents, q=queries;
    assert(rsx_d3d12_backend_test_frames(3)==-1 && presents==before && queries==q);
    removal=DXGI_ERROR_DEVICE_REMOVED; assert(rsx_d3d12_backend_recover()==-1 && !shutdowns);
    removal=DXGI_ERROR_DEVICE_RESET; assert(rsx_d3d12_backend_recover()==0 && shutdowns==1 && inits==1 && refs==1);
    assert(rsx_d3d12_backend_test_frames(3)==0);
    lose_during_present=true; before=presents;
    assert(rsx_d3d12_backend_test_frames(3)==-1 && presents==before+1);
    assert(rsx_d3d12_backend_recover()==-1 && shutdowns==1); // cap second reset
    removal=0; actual_index=2; assert(rsx_d3d12_resync_swapchain()==-1);
    s_d3d.device=nullptr; assert(rsx_d3d12_resync_swapchain()==-1);
    puts("PASS actual D3D12 resync: odd/even indices, loss preflight, mid-test loss, UI RESET once, removal refusal");
}
''')
run_fixture("d3d12_reset_failure_cap", backend_mock + core + recover + r'''
int main() {
    removal=DXGI_ERROR_DEVICE_RESET; fail_init=true;
    assert(rsx_d3d12_backend_recover()==-1 && inits==1 && shutdowns==1);
    s_d3d.device=&device;
    assert(rsx_d3d12_backend_recover()==-1 && inits==1);
    puts("PASS actual D3D12 reset failure consumes retry budget");
}
''')

wait = function(overlay, "HRESULT WaitOverlayFrame(")
begin = function(overlay, "HRESULT BeginOverlayBuffer(")
outcome_start = overlay.index("    struct FrameOutcome {")
outcome_end = overlay.index("    } outcome{I};", outcome_start) + len("    } outcome{I};")
outcome = overlay[outcome_start:outcome_end]
run_fixture("overlay_barrier_fence_latch", prefix + r'''
static int fail_at=0, step=0, executes=0, logs=0, waits=0;
static bool timeout=false;
static UINT64 completed=0, wanted=0;
static HRESULT next() { return ++step==fail_at ? E_FAIL : S_OK; }
struct Fence { UINT64 GetCompletedValue(){return completed;}
    HRESULT SetEventOnCompletion(UINT64 n,void*){wanted=n; return next();} } fence;
static unsigned WaitForSingleObject(void*,unsigned ms) {
    ++waits; assert(ms==2000); if(timeout)return WAIT_TIMEOUT; completed=wanted; return WAIT_OBJECT_0;
}
struct Alloc { HRESULT Reset(){return next();} } alloc;
struct Resource {} resource;
constexpr int D3D12_RESOURCE_BARRIER_TYPE_TRANSITION=1, D3D12_RESOURCE_STATE_PRESENT=0,
    D3D12_RESOURCE_STATE_RENDER_TARGET=4;
constexpr unsigned D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES=~0u;
struct D3D12_RESOURCE_BARRIER { int Type{}; struct { Resource* pResource{}; unsigned Subresource{}; int StateBefore{}, StateAfter{}; } Transition; };
struct ID3D12CommandList {};
struct List:ID3D12CommandList {
    HRESULT Reset(Alloc* a,void*){assert(a==&alloc);return next();}
    void ResourceBarrier(int n,D3D12_RESOURCE_BARRIER* b) {
        assert(n==1 && b->Type==D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
        assert(b->Transition.pResource==&resource && b->Transition.Subresource==~0u);
        assert(b->Transition.StateBefore==D3D12_RESOURCE_STATE_PRESENT && b->Transition.StateAfter==D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    HRESULT Close(){return next();}
} list;
struct Queue { void ExecuteCommandLists(int n,ID3D12CommandList** p){ assert(n==1 && *p==&list); ++executes; } } queue;
struct Device { HRESULT GetDeviceRemovedReason(){return removal;} } device;
template<class T> struct Com { T* p; T* get(){return p;} T* operator->(){return p;} };
class D3D12Overlay { public: struct Impl; };
struct D3D12Overlay::Impl {
    Fence* frameFence=&fence; void* frameEvent=(void*)1;
    std::vector<UINT64> retired{0};
    std::vector<Com<Alloc>> allocators{{&alloc}};
    std::vector<Com<List>> transitions{{&list}};
    std::vector<Com<Resource>> backbuffers{{&resource}};
    Queue* queue=&::queue;
    Device* device=&::device;
    bool ready=true, failureLogged=false;
    void (*log)(const char*)=nullptr;
};
''' + wait + begin + '''
static void failed_frame(D3D12Overlay::Impl& I, bool pass) {
    using Impl=D3D12Overlay::Impl;
''' + outcome + r'''
    outcome.presented=pass;
}
int main() {
    D3D12Overlay::Impl I;
    assert(BeginOverlayBuffer(I,0)==0 && executes==1 && waits==0);
    for(int failure=1;failure<=3;++failure) {
        fail_at=failure;step=0;executes=0;
        assert(FAILED(BeginOverlayBuffer(I,0)) && executes==0);
    }
    fail_at=step=0; completed=UINT64_MAX;
    assert(FAILED(BeginOverlayBuffer(I,0)) && executes==0 && step==0);
    completed=0; I.retired[0]=10; timeout=true;
    assert(FAILED(BeginOverlayBuffer(I,0)) && executes==0 && waits==1);
    timeout=false; step=0; completed=0;
    assert(BeginOverlayBuffer(I,0)==0 && executes==1 && completed==10);
    I.log=[](const char*){++logs;};
    failed_frame(I,true); assert(I.ready && !logs);
    removal=DXGI_ERROR_DEVICE_RESET;
    for(int n=0;n<10000;++n)if(I.ready)failed_frame(I,false);
    assert(!I.ready && logs==1);
    puts("PASS actual overlay barrier/fence/latch: PRESENT->RT, retirement, Reset/Close failures, MAX, timeout, 10000 retries halted");
}
''')

shell = (ROOT / "xbox/XboxShell.cpp").read_text()
bridge = function(shell, 'extern "C" int ds_boot_prepare_rsx_dry_run(void)')
request_start = shell.index('                int requested = 1;')
request_end = shell.index('                if (m_bootDone)', request_start)
request = shell[request_start:request_end]
run_fixture("ui_thread_rsx_preflight", prefix + r'''
#include <atomic>
using ULONGLONG=uint64_t;
static std::atomic<int> g_rsxPrepare{0};
static bool m_dryRun=true, device_ok=true, recovery_ok=true, process_ui=true;
static int recoveries=0, shutdowns=0, resyncs=0;
static ULONGLONG ticks=0;
struct Overlay {
    bool ready=false;
    bool Ready(){return ready;}
    bool Shutdown(){++shutdowns;ready=false;return true;}
} overlay;
static Overlay* m_overlay=&overlay;
static int rsx_d3d12_backend_device_status(){return device_ok ? 0 : -1;}
static bool recover_graphics(){++recoveries; device_ok=recovery_ok;overlay.ready=recovery_ok;return recovery_ok;}
static int rsx_d3d12_resync_swapchain(){++resyncs;return device_ok?0:-1;}
static void ui_loop_step() {
''' + request + r'''
}
static void bootlog(const char*,...) {}
static ULONGLONG GetTickCount64(){return ticks;}
static void Sleep(unsigned ms){ticks+=ms;if(process_ui)ui_loop_step();}
''' + bridge + r'''
int main() {
    assert(ds_boot_prepare_rsx_dry_run()==0 && resyncs==1 && !recoveries);
    g_rsxPrepare=0; device_ok=false;
    assert(ds_boot_prepare_rsx_dry_run()==0 && recoveries==1 && shutdowns==1 && resyncs==2);
    g_rsxPrepare=0; device_ok=false;recovery_ok=false;
    assert(ds_boot_prepare_rsx_dry_run()==-1 && recoveries==2 && resyncs==2);
    g_rsxPrepare=0;process_ui=false;ticks=0;
    assert(ds_boot_prepare_rsx_dry_run()==-1 && ticks==2000 && g_rsxPrepare==5);
    assert(ds_boot_prepare_rsx_dry_run()==-1);
    puts("PASS actual worker/UI preflight: UI recovery+resync before acknowledgment, failed recovery, timeout, duplicate request");
}
''')
