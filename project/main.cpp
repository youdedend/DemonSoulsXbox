/*
 * ps3recomp game project -- entry point template.
 *
 * This is the runner. It boots a lifted title through the toolkit's PPU
 * scaffold: allocate the flat guest VM, load the PPU ELF named on the command
 * line, register the lifted function table and the HLE NID handlers, start a
 * frame clock, and dispatch the entry OPD.
 *
 * The scaffold does the work; nothing below reimplements it. ppu_load_elf,
 * ppu_recomp_register, ppu_hle_init, ppu_sysprx_register, ppu_fs_register,
 * lv2_init_syscalls and ppu_run all come from the toolkit, compiled into this
 * project from PS3RECOMP_DIR (see CMakeLists.txt). What is left here is the
 * part a port owns: which backend to present through, how the frame clock is
 * paced, and whatever diagnostics the title turns out to need.
 *
 * runtime/ppu/tests/boot_main.cpp in the toolkit is the same boot in its
 * fully-instrumented form -- crash filter, hang watchdog, guest-PC sampling
 * profiler. Read it when a boot goes wrong; copy from it what the title
 * needs. It is deliberately not what a fresh project starts with.
 *
 * The one part that IS duplicated from it is the frame clock below, because a
 * port is expected to change its pacing and a shared one would be the wrong
 * shape for that. It was copied faithfully, comments and all. If a pacing bug
 * is fixed in one of the two, look at the other.
 *
 * This builds on Windows, macOS and Linux. CI builds and runs it against the
 * boot smoke title on the last two, and compile-checks it against clang-cl on
 * the first (tools/check_ppu_scaffold.py).
 */

/* The lifter's generated header, which declares ppu_context and the function
 * table. It comes first: everything below is written against that struct. */
#include "ppu_recomp.h"
#include "ps3emu/boot_log.h"
#ifdef PS3RECOMP_UWP
#include "../ps3recomp/runtime/memory/vm.h"
#endif

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/mman.h>   /* mmap: the guest arena, see alloc_guest_vm */
#endif

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>   /* the main thread's run loop, see run_guest */
#include <pthread.h>
#endif

#ifdef _WIN32
/* timeBeginPeriod: <windows.h> arrives with WIN32_LEAN_AND_MEAN set, which
 * excludes the multimedia timer API, so it is asked for by name -- and after
 * windows.h, since timeapi.h uses UINT. No shim exists off Windows because
 * there is nothing to shim: the 15.6 ms default timer granularity this works
 * around is a Windows problem. Under UWP the header is not included at all:
 * winmm is a desktop-only DLL and the AppContainer import audit forbids it
 * (the timeBeginPeriod call in main() is skipped for the same reason). */
#if !defined(PS3RECOMP_UWP)
#include <timeapi.h>
#endif
/* VirtualAllocFromApp: the AppContainer form of VirtualAlloc (memoryapi.h).
 * Needed under UWP; harmless on desktop where the ordinary VirtualAlloc is
 * used instead. */
#include <memoryapi.h>
#ifdef PS3RECOMP_UWP
#include <Xinput.h>
#endif
#endif

/* ---------------------------------------------------------------------------
 * What the scaffold gives this file
 * -----------------------------------------------------------------------*/
extern "C" {
uint32_t ppu_load_elf(const char* path);      /* ELF -> guest RAM, returns entry OPD */
void     ppu_recomp_register(void);           /* generated: lifted table -> address map */
void     ppu_hle_init(void);                  /* firmware import NID -> HLE handler */
void     ppu_sysprx_register(void);           /* boot-critical CRT (sys_initialize_tls, ...) */
#ifdef PS3RECOMP_UWP
int      ppu_fs_hardware_dry_run(uint32_t scratch);
int      rsx_d3d12_backend_test_frames(unsigned count);
int      ds_boot_prepare_rsx_dry_run(void);
int      cellAudioHardwareDryRun(void);
#endif
void     ppu_fs_register(void);               /* cellFs over the real game directory */
void     lv2_init_syscalls(void);             /* the lv2 syscall table */
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);
#ifdef PS3RECOMP_UWP
int      ppu_critical_prio_wanted(const char* name, const char* env);   /* sys_ppu_thread.c */
#endif

/* This project's own: load whatever real system PRX modules the title needs
 * into guest RAM and register their exports. stubs.cpp has the empty version
 * a game with no lifted PRX wants. */
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;              /* host dir the PS3 mount points map into */
void     ps3_host_quit(const char* why);      /* cellSysutil.c: REQUEST_EXITGAME, then exit 0 */

/* sys_ppu_thread.c: the main thread's stack, as sys_ppu_thread_get_stack_information
 * reports it. Left at 0 it names VM_STACK_BASE, the first created thread's stack. */
extern uint32_t g_ppu_main_stack_addr;
extern uint32_t g_ppu_main_stack_size;

/* The status the guest handed to sys_process_exit. A title that exits that way
 * never returns through ppu_run, so this is only read on the path where the
 * entry function unwound instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;

/* Host-provided symbols the runtime and the HLE libraries link against. */
uint8_t* vm_base = nullptr;
extern uint32_t ppu_vm_size;                  /* ppu_loader.cpp: the OOB guard */

/* Guest-callback dispatch. g_ps3_guest_caller is the hook the HLE runtime
 * calls back into recompiled code through -- cellSysutil events and the GCM
 * vblank/flip handlers. ppu_guest_call does the OPD -> dispatch. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

/* The GCM half of the frame clock. */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
unsigned long long ps3_qpc_us(void);                 /* cellGcmSys.c */
void     cellGcm_gpx_loop_add(double sleep_s, double pump_s);   /* [GUEST-PROF] split */
void     cellGcm_present_loop_wait(int rsx_ok);                  /* cellGcmSys.c: event + 0.5 ms wait */
void     cellGcm_des60_on_present(void);                         /* cellGcmSys.c: [STALL] + presented count */
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
unsigned cellGcm_flip_request_count(void);
}

/* ---------------------------------------------------------------------------
 * RSX present backend
 * -----------------------------------------------------------------------*/
/* D3D12 on Windows, Metal on Apple, and the null backend's headless software
 * path anywhere else -- the same selection runtime/host/host_posix.c and the
 * toolkit's boot harness make. All three expose the same three entry points,
 * so the frame clock below is backend-agnostic. */
#if defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define RSX_BACKEND_NAME    "D3D12"
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define RSX_BACKEND_NAME    "Metal"
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define RSX_BACKEND_NAME    "null (headless software)"
#endif

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
/* The flat VM must span every region the PS3 memory map uses, not just the
 * game image: sys_ppu_thread_create puts thread stacks at 0xD0000000, so a
 * smaller arena makes every spawned thread's stack access out of bounds. */
#define VM_SIZE       0x100010000ull   /* the full 32-bit guest space + a 64K guard */
#define STACK_TOP     0x0FF00000u      /* main-thread stack, below the 0x10000000 segment */
#define STACK_SIZE    0x00100000u      /* what the main thread is told it has */
#define WINDOW_WIDTH  1280
#define WINDOW_HEIGHT 720

/* ---------------------------------------------------------------------------
 * Frame clock
 * -----------------------------------------------------------------------*/
/* On real hardware the RSX raises a vblank interrupt about 60 times a second
 * and that is what drives the game's frame loop. With no RSX it is synthesized
 * here: a host thread calls cellGcmTickVBlank/TickFlip, which invoke the
 * handlers the guest registered, and drains the GCM FIFO. Without this the
 * title initialises, registers its handlers and then waits forever.
 *
 * The ticks are driven off real elapsed time rather than off how long present()
 * took. A hidden or occluded window makes present block hard, and pacing the
 * ticks behind it paces the whole game behind it. */
static volatile LONG g_frames_presented = 0;

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished. The presents made before the guest's first flip, so
 * a fresh window is not left blank through a long boot, carry no guest frame
 * and are deliberately not counted. */
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

static int g_des60 = 0;   /* DES_60FPS=1: set by frame_clock before the first flip */

static void present_guest_frame(void)
{
    if (!g_frames_presented) ds_boot_log_c("[boot] first RSX flip -> present");
    rsx_backend_present();
    /* DES_60FPS step: called from the D3D12 backend's render_frame, once per
     * Present (cellGcmSys.c). Not here, or each present counts twice. */
    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
}

static DWORD WINAPI frame_clock(LPVOID)
{
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "ps3recomp";

    ds_boot_log_c("[boot] RSX backend init begin");
    int rsx_ok = (rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, title) == 0);
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME,
            rsx_ok ? "OK -- window open" : "FAILED");

    ds_boot_log_c("[boot] RSX backend init result=%d", rsx_ok);
    unsigned  last_flip = 0;
    /* DES_60FPS=1: 120 Hz vblank ticks on the QPC clock; otherwise the 60 Hz
     * GetTickCount64 clock, unchanged. */
    const char* _d60 = getenv("DES_60FPS");
    const bool des60 = _d60 && _d60[0] == '1';
    g_des60 = des60 ? 1 : 0;
    auto clk = [des60]() -> ULONGLONG { return des60 ? (ULONGLONG)ps3_qpc_us() : GetTickCount64(); };
    const ULONGLONG tick_step = des60 ? 8333ull : 16ull;
    ULONGLONG next_tick = clk();

    for (;;) {
        { const unsigned long long _s0 = ps3_qpc_us();
          cellGcm_present_loop_wait(rsx_ok);
          cellGcm_gpx_loop_add((double)(ps3_qpc_us() - _s0) * 1e-6, 0.0); }
        ULONGLONG now = clk();

        int fired = 0;
        while ((long long)(now - next_tick) >= 0 && fired < 240) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
            /* Present a pending flip BEFORE draining any further. The flip
             * fires at a get==put frame boundary on the guest thread, so the
             * batch held right now is exactly the completed frame; presenting
             * after the drain races the guest's next-frame writes and shows a
             * mixed one. */
            if (rsx_ok && cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            /* Drain the FIFO every tick. This is what writes the RSX sync-fence
             * labels the game's per-frame logic blocks on, so it has to keep
             * advancing at 60 Hz even while present() throttles. */
            if (rsx_ok) cellGcm_rsx_process_fifo();
            next_tick += tick_step;      /* 60 Hz, 120 with DES_60FPS */
            fired++;
        }
        if (fired >= 240) next_tick = now;   /* fell too far behind -- resync */

        /* Drain at the outer cadence too, not only on the 16 ms tick: titles
         * fence every render pass on a label the drain writes, and one wave of
         * those at 16 ms apiece paces the guest into single-figure frame rates.
         * The real RSX writes them in microseconds. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();

            const unsigned long long _pu0 = ps3_qpc_us();
            const int _pr = rsx_backend_pump();
            cellGcm_gpx_loop_add(0.0, (double)(ps3_qpc_us() - _pu0) * 1e-6);
            if (_pr != 0) {
                rsx_ok = 0;              /* window closed */
                /* ...so quit, as the console's Quit Game does, instead of
                 * leaving the game running with no window. */
                ps3_host_quit("window closed");
                continue;
            }
            /* Present on a guest flip. A present on a fixed clock can catch the
             * drain mid-frame and flash a partial one. Before the first flip
             * present freely, so the window is not blank during boot. */
            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                present_guest_frame();
                last_flip = fc;
            } else if (fc == 0) {
                rsx_backend_present();
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * VFS root
 * -----------------------------------------------------------------------*/
/* Derive the directory holding PS3_GAME from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];

static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }

    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip EBOOT.elf, USRDIR and PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* ---------------------------------------------------------------------------
 * Guest VM
 * -----------------------------------------------------------------------*/
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
/* Desktop-only demand paging. Xbox uses explicit commits, never VEH. */
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

extern "C" void ppu_pgcls_rebuild(void);   /* ppu_loader.cpp */
static bool alloc_guest_vm(void)
{
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#elif defined(PS3RECOMP_UWP)
    /* Reserve virtual address space, NOT 4 GiB of physical commit. Align to
     * 4 GiB for host-pointer -> guest truncation used by the HLE. The extra
     * 64 KiB stays an inaccessible guard. Fixed boot windows are explicitly
     * committed below; faults never allocate guest RAM on Xbox. */
    for (int attempt = 0; attempt < 8 && !vm_base; ++attempt) {
        void* probe = VirtualAllocFromApp(nullptr, VM_SIZE + 0x100000000ull,
                                         MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) {
            ds_boot_log_c("[boot] ERROR VM address reservation probe win32=%lu", (unsigned long)GetLastError());
            return false;
        }
        uintptr_t aligned = ((uintptr_t)probe + 0xFFFFFFFFull) & ~uintptr_t(0xFFFFFFFFull);
        VirtualFree(probe, 0, MEM_RELEASE);
        vm_base = (uint8_t*)VirtualAllocFromApp((void*)aligned, VM_SIZE, MEM_RESERVE, PAGE_NOACCESS);
    }
    if (!vm_base) {
        ds_boot_log_c("[boot] ERROR aligned VM reservation win32=%lu", (unsigned long)GetLastError());
        return false;
    }
    ppu_vm_size = 0;
    if (vm_uwp_commit_boot_regions() != CELL_OK) {
        ds_boot_log_c("[boot] ERROR explicit startup RAM commitment failed; releasing reservation");
        VirtualFree(vm_base, 0, MEM_RELEASE); vm_base = nullptr;
        return false;
    }
    ds_boot_log_c("[boot] VM reserved base=%p virtual=%llu MiB + guard; explicit startup commitment complete",
                  vm_base, (unsigned long long)(VM_TOTAL_SIZE >> 20));

#else
    /* No vectored exception handlers off Windows, so the arena is mapped up
     * front and lazily backed by the OS: only pages the title touches cost
     * anything. It spans the whole 32-bit space plus the guard, as on Windows.
     * It used to stop below 0xE0000000, but the raw SPU windows (local store
     * and problem-state registers, runtime/spu/spu_raw.c) live from there up.
     * Every load and store a title made into one was reported as an
     * out-of-bounds access and dropped, so a raw SPU was never loaded or
     * started, and sys_raw_spu_create, which clears the registers through
     * vm_base directly, wrote past the end of the mapping. With the whole
     * space backed, ppu_vm_size 0 also gives the loader's bounds check the
     * one-compare fast path Windows already has.
     *
     * mmap, not calloc: vm_commit() hands vm_base + addr to mprotect, which
     * takes page-aligned addresses only. glibc serves an allocation this big
     * from its own mmap chunk and returns a pointer 16 bytes past the page
     * start, so every commit failed with EINVAL and sys_memory_allocate
     * answered ENOMEM to every call. mmap's base is page-aligned and zeroed. */
    void* p = mmap(NULL, VM_SIZE, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    vm_base = (p == MAP_FAILED) ? nullptr : (uint8_t*)p;
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#endif
    if (vm_base) ppu_pgcls_rebuild();   /* classify the page table now that the VM is laid out */
    return vm_base != nullptr;
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

/* ---------------------------------------------------------------------------
 * Running the guest
 * -----------------------------------------------------------------------*/
#if defined(__APPLE__)
/* AppKit only runs on the process's main thread. The Metal backend creates
 * its window and pumps its events with dispatch_sync onto the main queue
 * when it is called from any other thread, as it is from the frame clock.
 * With the guest on the main thread nothing ever serviced that queue: the
 * frame clock blocked in its first rsx_backend_init, no vblank or flip was
 * ever delivered and the FIFO never drained. A title that waits for a flip
 * hangs there. So the guest runs on a thread of its own, with the same
 * 256 MB host stack every guest thread gets (sys_ppu_thread.c), and the
 * main thread turns the run loop until ppu_run returns. Headless runs never
 * touch the main queue, which is why CI does not see the difference. */
struct guest_run { uint32_t entry, stack_top; int rc; volatile int done; };

static void* guest_thread(void* arg)
{
    guest_run* g = (guest_run*)arg;
    g->rc = ppu_run(g->entry, g->stack_top);
    __atomic_store_n(&g->done, 1, __ATOMIC_RELEASE);
    CFRunLoopStop(CFRunLoopGetMain());
    return nullptr;
}

static int run_guest(uint32_t entry, uint32_t stack_top)
{
    static guest_run g;
    g.entry = entry; g.stack_top = stack_top; g.rc = 0; g.done = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u * 1024u);
    pthread_t th;
    int err = pthread_create(&th, &attr, guest_thread, &g);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        fprintf(stderr, "[boot] could not start the guest thread (%d)\n", err);
        return -1;
    }
    /* Short slices: CFRunLoopStop only ends a run that is already going. */
    while (!__atomic_load_n(&g.done, __ATOMIC_ACQUIRE))
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    pthread_join(th, nullptr);
    return g.rc;
}
#else
static int run_guest(uint32_t entry, uint32_t stack_top) { return ppu_run(entry, stack_top); }
#endif

/* Under UWP this is the entry the C++/WinRT shell calls on a background
 * thread, not the process entry: XboxShell.cpp's wmain is the only one.
 *
 * Two things have to hold for the link, and both were wrong:
 *   1. the name is ds_boot_main, not main (the build passes
 *      -Dmain=ds_boot_main for this file, which depends on a directory-scoped
 *      source property actually applying -- spelling it out here is free);
 *   2. the linkage is C. XboxShell.h declares ds_boot_main inside extern "C"
 *      and this file is C++, so a plain definition is a different symbol and
 *      lld-link reports it undefined.
 * The #ifndef keeps the -Dmain=ds_boot_main path (desktop, Android) working: a
 * macro would rewrite this name too.
 */
/* A disc image given as argv[1] (name ends in .iso) becomes PS3_ISO_PATH, unless the caller already set it
 * (non-empty). ppu_fs.cpp mounts that disc and ppu_load_elf reads the EBOOT from it. */
static void ps3_iso_path_from_argv(const char* arg)
{
    if (!arg) return;
    const size_t n = strlen(arg);
    if (n < 4) return;
    const char* e = arg + n - 4;
    const bool is_iso = e[0] == '.' && (((unsigned char)e[1] | 0x20) == 'i') && (((unsigned char)e[2] | 0x20) == 's')
                     && (((unsigned char)e[3] | 0x20) == 'o');
    if (!is_iso) return;
    const char* cur = getenv("PS3_ISO_PATH");
    if (cur && *cur) return;
#ifdef _WIN32
    _putenv_s("PS3_ISO_PATH", arg);
#else
    setenv("PS3_ISO_PATH", arg, 1);
#endif
    ds_boot_log_c("[boot] PS3_ISO_PATH set from argv: %s", arg);
}

#if defined(PS3RECOMP_UWP) && !defined(main)
#  define main ds_boot_main
#endif
#ifdef PS3RECOMP_UWP
extern "C"
#endif
int main(int argc, char** argv)
{
    ds_boot_log_c("[boot] ds_boot_main entry argc=%d lifted_functions=%llu", argc,
                  (unsigned long long)function_table_count);
    if (argc < 2 || !argv || !argv[1]) {
        ds_boot_log_c("[boot] ERROR missing PPU ELF argument; returning 2");
        printf("usage: runner <PPU ELF>\n");
        return 2;
    }

#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#pragma comment(lib, "winmm.lib")
    /* 1 ms timer resolution. The default granularity is about 15.6 ms, which
     * inflates every shorter wait the title makes and throttles the whole
     * thing. POSIX timers are already fine-grained. */
    timeBeginPeriod(1);
#elif defined(PS3RECOMP_UWP)
    /* UWP: winmm/timeBeginPeriod is a desktop multimedia API. XAudio2 (the
     * UWP audio backend) paces its own buffers, and the frame clock's
     * GetTickCount64-based pacing needs no finer granularity, so the timer
     * call is skipped. */
#endif
#ifdef _WIN32
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: do not lose prints on a kill */
#endif

    printf("=== ps3recomp game runner ===\n");
    ps3_iso_path_from_argv(argv[1]);
    derive_vfs_root(argv[1]);
    ds_boot_log_c("[boot] args EBOOT=%s VFS root=%s", argv[1], ppu_vfs_root);
#ifdef PS3RECOMP_UWP
    const char* diagnostic = getenv("PS3_HARDWARE_DRY_RUN");
    const bool dry_run = function_table_count == 0 || (diagnostic && !strcmp(diagnostic, "1"));
    if (dry_run) ds_boot_log_c("[dry-run] BEGIN real ELF / VFS / RSX / XAudio2 / XInput; NO PPU dispatch");
#endif
    ds_boot_log_c("[boot] VM/memory init begin");

    if (!alloc_guest_vm()) {
        ds_boot_log_c("[boot] ERROR guest address space allocation failed; returning 1");
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }

    ds_boot_log_c("[boot] VM init complete; ELF/EBOOT load begin");
    uint32_t entry = ppu_load_elf(argv[1]);
    if (!entry) {
        ds_boot_log_c("[boot] ERROR ELF load failed path=%s; returning 1", argv[1]);
        fprintf(stderr, "ERROR: could not load %s\n", argv[1]);
        return 1;
    }

    derive_vfs_root(argv[1]);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);

#ifdef PS3RECOMP_UWP
    if (dry_run) {
        /* Use a bounded stack scratch page for real cellFs guest ABI calls.
         * Single-shot until app restart: don't register HLE/frame threads or
         * execute PRX/PPU callbacks in a zero-code diagnostic package. */
        const uint32_t scratch = STACK_TOP - 0x10000;
        if (!VirtualAllocFromApp(vm_base + scratch, 0x10000, MEM_COMMIT, PAGE_READWRITE)) {
            ds_boot_log_c("[dry-run] FAIL cellFs scratch commit win32=%lu", (unsigned long)GetLastError());
            return 1;
        }
        ds_boot_log_c("[dry-run] ELF segments verified/loaded entry=0x%08X; VFS root=%s", entry, ppu_vfs_root);
        if (ppu_fs_hardware_dry_run(scratch) != 0) {
            ds_boot_log_c("[dry-run] FAIL cellFsOpen/Read/Close EBOOT header round-trip");
            return 1;
        }
        ds_boot_log_c("[dry-run] PASS cellFsOpen/Read/Close /dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf (ELF64 BE PPC64)");
        ds_boot_log_c("[dry-run] RSX D3D12 init and 3 checked test frames begin");
        bool devices_ok = true;
        if (ds_boot_prepare_rsx_dry_run() != 0 ||
            rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, "Hardware Dry-Run") != 0 ||
            rsx_d3d12_backend_test_frames(3) != 0) {
            ds_boot_log_c("[dry-run] FAIL RSX initialization / test presentation; continuing independent audio check");
            devices_ok = false;
        } else {
            ds_boot_log_c("[dry-run] PASS RSX D3D12 test frames presented, device healthy");
        }
        ds_boot_log_c("[dry-run] XAudio2 engine/master/source voice + silent buffer begin");
        if (cellAudioHardwareDryRun() != 0) {
            ds_boot_log_c("[dry-run] FAIL XAudio2 initialization / buffer completion");
            devices_ok = false;
        } else {
            ds_boot_log_c("[dry-run] PASS XAudio2 silent buffer completed (not an audible-output test)");
        }
        bool pad = false;
        for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
            XINPUT_STATE state{};
            DWORD result = XInputGetState(i, &state);
            ds_boot_log_c("[dry-run] XInputGetState slot=%lu result=%lu packet=%lu", i, result, state.dwPacketNumber);
            if (result == ERROR_SUCCESS) pad = true;
        }
        if (!pad) {
            ds_boot_log_c("[dry-run] FAIL no XInput controller connected; connect a pad and restart to retry");
            return 1;
        }
        if (!devices_ok) {
            ds_boot_log_c("[dry-run] Hardware Dry-Run FAILED; independent graphics/audio results above");
            return 1;
        }
        ds_boot_log_c("[dry-run] Hardware Dry-Run PASSED - Ready for Full Static Recomp Build");
        ds_boot_log_c("[dry-run] Scope: loader/I-O/device readiness only; lifted code, gameplay and HLE completeness NOT tested");
        return 0;
    }
#endif

    ds_boot_log_c("[boot] ELF loaded entry=0x%08X; HLE registration begin", entry);
    ppu_recomp_register();   /* lifted function table -> address map */
    ds_boot_log_c("[boot] PRX modules init begin");
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ds_boot_log_c("[boot] HLE NID table init begin");
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ds_boot_log_c("[boot] sysPrx init begin");
    ppu_sysprx_register();   /* boot-critical CRT */
    ds_boot_log_c("[boot] cellFs VFS init begin");
    ppu_fs_register();       /* cellFs over the game directory */
    ds_boot_log_c("[boot] LV2 syscall table init begin");
    lv2_init_syscalls();     /* the lv2 syscall table */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
    ds_boot_log_c("[boot] HLE init complete; starting RSX/frame clock (audio is guest-initialized)");
    HANDLE frame_thread = CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL,
#ifdef PS3RECOMP_UWP
                                      STACK_SIZE_PARAM_IS_A_RESERVATION,
#else
                                      0,
#endif
                                      NULL);
    if (!frame_thread) {
        ds_boot_log_c("[boot] ERROR frame clock CreateThread failed; returning 1");
        return 1;
    }
    CloseHandle(frame_thread);

    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n",
           entry, STACK_TOP);

    /* A title that reads its own stack bounds (to find data its parent left
     * below the top, say) gets the stack it really runs on. */
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;

    ds_boot_log_c("[boot] PPU entry dispatch OPD=0x%08X stack_top=0x%08X", entry, STACK_TOP);
#ifdef PS3RECOMP_UWP
    /* Main thread: the critical-thread policy (DES_PPU_CRITICAL_PRIO, default on) covers "main" too. */
    if (ppu_critical_prio_wanted("main", getenv("DES_PPU_CRITICAL_PRIO")) &&
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)) {
        printf("[THREAD] critical priority ABOVE_NORMAL: main\n");
    }
#endif
    int rc = run_guest(entry, STACK_TOP);
    ds_boot_log_c("[boot] PPU returned rc=%d process_exit_called=%d code=%d", rc, g_sys_process_exit_called, g_sys_process_exit_code);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);

    /* A title that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published
     * one. Returning a hardcoded 0 would report success for a run that never
     * got anywhere. */
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : rc;
}

#ifdef PS3RECOMP_UWP
extern "C" uint64_t ds_boot_lifted_function_count(void) { return function_table_count; }
#endif
