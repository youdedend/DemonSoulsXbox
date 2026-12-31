/*
 * xbox/XboxShell.cpp -- UWP (Xbox Series X|S Dev Mode) shell for Demon's Souls
 * Recomp (ps3recomp).
 *
 * See XboxShell.h for the interface contract. Two things in this file are load
 * bearing and easy to get wrong:
 *
 *   1. The CoreWindow only exists from SetWindow() on. Initialize() is called
 *      with a CoreApplicationView, before any window exists -- capturing the
 *      window there (as an earlier revision did) yields nullptr and the D3D12
 *      backend is never handed a swap-chain target.
 *
 *   2. CoreApplication::Run is given winrt::make<XboxShell>(), never a stack
 *      object. Run keeps its own reference to the view source for the life of
 *      the process; the final Release of a stack-allocated implements<> frees
 *      stack memory, which the Xbox fastfails as STATUS_HEAP_CORRUPTION.
 */
#include <windows.h>
#include <objbase.h>          /* CoInitializeEx, COINIT_MULTITHREADED, CoUninitialize */
#include <fileapifromapp.h>   /* CreateFile2FromAppW, CreateDirectoryFromAppW */
#include "log_rotation.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Core.Preview.h> /* SystemNavigationManager::BackRequested */
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/Windows.Gaming.Input.h>   /* Gamepad, GamepadReading: controller input */
#include <winrt/Windows.System.h>         /* VirtualKey: keyboard fallback */
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <exception>    /* std::set_terminate */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include <cwchar>

#include <direct.h>     /* _chdir, _rmdir, _mkdir */
#include <fcntl.h>      /* _O_WRONLY, _O_TEXT */
#include <io.h>         /* _dup2, _fileno, _open_osfhandle, _unlink */
#include <sys/stat.h>   /* _stat, _S_IFDIR */
#include <sys/types.h>

#include "XboxShell.h"
#include "xbox_paths.h"  /* game/storage root policy, host-tested */
#include "hdd1_cache_stamp.h"  /* Round 75: /dev_hdd1/cache stamp (pure, host-tested) */

#include "../ps3recomp/libs/audio/cellAudio.h" /* XAudio2 PLM lifecycle hooks */
#include "../ps3recomp/libs/input/cellPad.h"  /* cellPad_silence_all_rumble (PLM) */
#include "../ps3recomp/libs/video/rsx_d3d12_backend.h" /* Trim on PLM suspend */
#include "uwp_fs.h"     /* uwp_fs_probe_usb: AppContainer-legal USB probing */
#include "../ps3recomp/runtime/ppu/ppu_iso.h"  /* disc image reader: .iso scan, probe and EBOOT header */
#include "arabic_patcher.h"   /* built-in Arabic overlay (PS3_LANG=ar); after ppu_iso.h so MakeIsoSourceReader exists */

using namespace winrt::Windows::ApplicationModel::Core;
using namespace winrt::Windows::UI::Core;
using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Graphics::Display::Core;

/* ------------------------------------------------------------------ boot log */

/* Why this looks the way it does (see XboxShell.h, "Boot log"):
 *
 *  - Nothing here reads LOCALAPPDATA or uses buffered fopen. On Xbox the
 *    CRT path failed silently under AppContainer, which left zero logs. Files
 *    are opened with CreateFile2FromAppW (the API xbox_safe_mode.h and
 *    uwp_fs.h already use), with FILE_FLAG_WRITE_THROUGH, and every line is
 *    flushed, so a fault a few instructions later still leaves the trace.
 *  - Line 1 runs before the apartment, so it cannot ask ApplicationData for
 *    LocalState yet. It writes a fresh per-launch file in the package temp
 *    folder (GetTempPathW is plain Win32). After the apartment,
 *    bootlog_relocate_into_localfolder() copies that file into
 *    LocalState\ds_boot.log, the folder Device Portal exposes.
 *  - Lines written before any file is open are buffered and written in order
 *    when one opens, so nothing is dropped.
 *  - bootlog_open() is idempotent. Resuming calls it again, and the old
 *    fopen("w") truncated the log on every resume.
 */
namespace {

constexpr size_t kPendingCap = 64 * 1024;

HANDLE       g_log = INVALID_HANDLE_VALUE;
std::wstring g_log_path;    /* full path of the open file, empty when none */
std::string  g_pending;     /* lines written before any file was open */
std::mutex   g_log_mutex;

/* Leaf-first creation, as in the playbook's xbox_boot_log.h: recurse to the
 * parent only on ERROR_PATH_NOT_FOUND, never walk from the drive root. */
bool make_dirs_leaf_first(std::wstring const& dir) {
    if (dir.empty()) return false;
    if (CreateDirectoryFromAppW(dir.c_str(), nullptr)) return true;
    DWORD const err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) return true;
    if (err != ERROR_PATH_NOT_FOUND) return false;
    size_t const sep = dir.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep == 0) return false;
    if (!make_dirs_leaf_first(dir.substr(0, sep))) return false;
    return CreateDirectoryFromAppW(dir.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::wstring temp_dir_w() {
    wchar_t t[MAX_PATH];
    DWORD const n = GetTempPathW(MAX_PATH, t);
    if (n == 0 || n >= MAX_PATH) return std::wstring();
    return std::wstring(t, n) + L"DemonSoulsXbox";
}

std::string narrow(std::wstring const& w) {
    if (w.empty()) return std::string();
    int const n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

/* Caller holds g_log_mutex. */
void write_locked(std::string const& s) {
    if (g_log == INVALID_HANDLE_VALUE || s.empty()) return;
    LARGE_INTEGER zero{};
    SetFilePointerEx(g_log, zero, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(g_log, s.data(), (DWORD)s.size(), &written, nullptr);
    FlushFileBuffers(g_log);
}

/* Caller holds g_log_mutex. Opens dir\ds_boot.log and writes buffered lines.
 * `disposition` is CREATE_ALWAYS for the per-launch temp file and OPEN_ALWAYS
 * (append) for LocalState, after one startup rotation. Resume never rotates. */
bool open_locked(std::wstring const& dir, DWORD disposition) {
    if (dir.empty()) return false;
    make_dirs_leaf_first(dir);
    std::wstring path = dir;
    if (path.back() != L'\\' && path.back() != L'/') path += L'\\';
    path += L"ds_boot.log";

    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    params.dwFileFlags = FILE_FLAG_WRITE_THROUGH;
    HANDLE const h = CreateFile2FromAppW(path.c_str(),
                                         FILE_APPEND_DATA | FILE_GENERIC_WRITE,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         disposition, &params);
    if (h == INVALID_HANDLE_VALUE) return false;
    g_log = h;
    g_log_path = path;
    write_locked("=== BOOT SESSION START ===\r\n");
    if (!g_pending.empty()) {
        write_locked(g_pending);
        g_pending.clear();
    }
    return true;
}

/* Caller holds g_log_mutex. Empty when the file cannot be read. */
std::string read_all_locked(std::wstring const& path) {
    std::string out;
    if (path.empty()) return out;
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return out;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof buf, &got, nullptr) && got > 0)
        out.append(buf, got);
    CloseHandle(h);
    return out;
}

} // namespace

bool bootlog_open(void) {
    bool ok = false;
    std::wstring opened;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        if (g_log != INVALID_HANDLE_VALUE) return true;   /* already open: no-op */
        ok = open_locked(temp_dir_w(), CREATE_ALWAYS);
        opened = g_log_path;
    }
    if (ok) bootlog("ds_boot: log open (pre-apartment) -> %ls", opened.c_str());
    else    bootlog("ds_boot: temp log unavailable -- buffering until LocalState opens");
    return ok;
}

void bootlog_relocate_into_localfolder(void) {
    std::wstring local;
    try {
        local = std::wstring(ApplicationData::Current().LocalFolder().Path());
    } catch (winrt::hresult_error const& e) {
        winrt::hstring const m = e.message();
        bootlog("ds_boot: LocalFolder unavailable (%ls 0x%08X) -- staying in temp",
                m.c_str(), static_cast<unsigned>(e.code().value));
        return;
    } catch (...) {
        bootlog("ds_boot: LocalFolder unavailable -- staying in temp");
        return;
    }
    if (local.empty()) return;
    static std::once_flag rotateOnce;
    std::call_once(rotateOnce, [&] {
        unsigned long errors[2]{};
        xbox::logs::RotateStartupLogs(local, errors);
        for (int i = 0; i < 2; ++i)
            if (errors[i]) bootlog("ds_boot: log rotation failed index=%d win32=%lu; preserving append log", i, errors[i]);
    });

    HANDLE old_h = INVALID_HANDLE_VALUE;
    std::wstring old_path;
    std::string carried;
    bool moved = false;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        std::wstring const target = local + L"\\ds_boot.log";
        if (g_log != INVALID_HANDLE_VALUE && g_log_path == target) return;   /* already there */

        old_h = g_log;
        old_path = g_log_path;
        if (old_h != INVALID_HANDLE_VALUE) carried = read_all_locked(old_path);

        /* Keep the old handle until the new file is open, so a failure
         * leaves the log where it was. */
        g_log = INVALID_HANDLE_VALUE;
        g_log_path.clear();
        if (open_locked(local, OPEN_ALWAYS)) {
            moved = true;
            if (!carried.empty()) {
                std::string header = "---- carried from " + narrow(old_path) + " ----\r\n";
                write_locked(header);
                write_locked(carried);
                write_locked("---- end carried ----\r\n");
            }
            if (old_h != INVALID_HANDLE_VALUE) CloseHandle(old_h);
        } else {
            g_log = old_h;
            g_log_path = old_path;
        }
    }
    if (moved) bootlog("ds_boot: relocated to LocalState -> %ls", local.c_str());
    else       bootlog("ds_boot: LocalState open failed -- staying in temp");
}

static void bootlog_va(char const* fmt, va_list ap) {
    char text[1024];
    vsnprintf(text, sizeof text, fmt, ap);

    char line[1100];
    int n = snprintf(line, sizeof line, "[%llu ms] %s\r\n",
                     static_cast<unsigned long long>(GetTickCount64()), text);
    if (n <= 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;

    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log != INVALID_HANDLE_VALUE) write_locked(std::string(line, (size_t)n));
    else if (g_pending.size() < kPendingCap) g_pending.append(line, (size_t)n);
}

void bootlog(char const* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    bootlog_va(fmt, ap);
    va_end(ap);
}

/* In-game L3+R3 menu (owner request 2026-12-12): cellPad.c raises this when
 * the player confirms "turn direct boot off"; consumed once per frame below
 * (persisted with the shell's own writer so settings.ini stays authoritative). */
extern "C" { extern volatile int g_ds_menu_direct_boot_off_request; }

/* C entry point for the D3D12 backend (rsx_d3d12_backend.c, UWP build), so its
 * step-by-step init log lands in ds_boot.log instead of a stdout copy. */
static std::atomic<bool> g_runtimeLogReady{false};
// Written only when an existing milestone is logged; telemetry never polls UI.
static std::atomic<unsigned> g_bootMilestones{0};
extern "C" void ds_boot_log_c(char const* fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (strstr(text, "[boot] PPU entry dispatch")) g_bootMilestones.fetch_or(1);
    if (strstr(text, "[ppu] first RSX command buffer")) g_bootMilestones.fetch_or(2);
    if (strstr(text, "[boot] first RSX flip")) g_bootMilestones.fetch_or(4);
    if (strstr(text, "[boot] first lifted SPU workload dispatch")) g_bootMilestones.fetch_or(8);
    size_t n = strlen(text);
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = '\0';
    bootlog("%s", text);
    if (g_runtimeLogReady.load()) { fprintf(stdout, "%s\n", text); fflush(stdout); }
}

void bootlog_last_error(char const* what) {
    DWORD const e = GetLastError();
    bootlog("%s failed (GetLastError=%lu)", what, (unsigned long)e);
}

void bootlog_close(void) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_log);
        CloseHandle(g_log);
        g_log = INVALID_HANDLE_VALUE;
    }
}

char const* bootlog_path(void) {
    static std::string s;
    std::lock_guard<std::mutex> lock(g_log_mutex);
    s = narrow(g_log_path);
    return s.c_str();
}

namespace {

/* ------------------------------------------------------------------ helpers */

/* Wide (hstring/wstring) -> narrow ANSI host path. */
std::string ws2s(std::wstring const& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring s2w(std::string const& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

/* Creates a directory and its missing parents, leaf first, through
 * CreateDirectoryFromAppW (make_dirs_leaf_first, Landmine Rule #6). The old
 * _mkdir walk began at the drive root, which the AppContainer denies, so every
 * LocalState subfolder failed. */
bool mkdirs(std::string const& dir) {
    return make_dirs_leaf_first(s2w(dir));
}

bool exists(std::string const& p) {
    struct _stat st;
    return _stat(p.c_str(), &st) == 0;
}

static void boot_abort_signal(int) {
    static const char message[] = "[crash] CRT abort/SIGABRT requested; see ds_runtime.log for the assertion or missing symbol\r\n";
    if (g_log != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(g_log, message, sizeof message - 1, &written, nullptr);
        FlushFileBuffers(g_log);
    }
}

/* Emergency path: no g_log_mutex, std::string, guest memory, stack scan, or
 * CRT stream flush (the fault may hold any of those locks). A 64 KiB stack
 * guarantee on the guest thread leaves room even after stack overflow. */
/* Round 55 (Task 1B): helpers for the crash log. Stack buffers only: no heap, no locks, no CRT stream calls. */
extern "C" int ppu_crash_diag_line(char* out, size_t cap);   /* ps3recomp/runtime/ppu/ppu_loader.cpp */

static const char* crash_op_name(const EXCEPTION_RECORD* rec) {
    if (rec->NumberParameters < 1) return "other";
    switch (rec->ExceptionInformation[0]) {
    case 0: return "read";
    case 1: return "write";
    case 8: return "exec";
    default: return "other";
    }
}

/* Up to 16 bytes at rip as "XX XX ...", only when VirtualQuery says the page is committed, readable and not guarded and
 * at least 16 bytes remain in its region. Anything else, and a fault while reading, writes "unreadable". */
static void crash_code_at_rip(uintptr_t rip, char* out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    if (cap < 4) return;
    out[0] = 0;
    MEMORY_BASIC_INFORMATION mbi{};
    /* No RWX in the mask (W^X): a RIP on a read-write-execute page reports "unreadable". */
    const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                           PAGE_EXECUTE_WRITECOPY;
    if (VirtualQuery(reinterpret_cast<void*>(rip), &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        !(mbi.Protect & readable) || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        rip < reinterpret_cast<uintptr_t>(mbi.BaseAddress)) {
        strcpy_s(out, cap, "unreadable"); return;
    }
    const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (rip >= region_end || region_end - rip < 16) { strcpy_s(out, cap, "unreadable"); return; }
    __try {
        const volatile uint8_t* p = reinterpret_cast<const volatile uint8_t*>(rip);
        size_t o = 0;
        for (int i = 0; i < 16 && o + 3 <= cap - 1; i++) {
            const uint8_t b = p[i];
            if (i) out[o++] = ' ';
            out[o++] = hex[b >> 4];
            out[o++] = hex[b & 15];
        }
        out[o] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        strcpy_s(out, cap, "unreadable");
    }
}

static volatile LONG g_crashLogging;
static LONG boot_seh_filter(EXCEPTION_POINTERS* ep) {
    if (InterlockedCompareExchange(&g_crashLogging, 1, 0) != 0)
        return EXCEPTION_EXECUTE_HANDLER;
    __try {
        const CONTEXT* ctx = ep->ContextRecord;
        const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
        const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
        const uintptr_t rsp = static_cast<uintptr_t>(ctx->Rsp);
        const bool inStack = rsp >= reinterpret_cast<uintptr_t>(tib->StackLimit) &&
                             rsp < reinterpret_cast<uintptr_t>(tib->StackBase);
        MEMORY_BASIC_INFORMATION mbi{};
        const bool queried = VirtualQuery(reinterpret_cast<void*>(ctx->Rip), &mbi, sizeof mbi) != 0;
        const uintptr_t base = queried ? reinterpret_cast<uintptr_t>(mbi.AllocationBase) : 0;
        wchar_t module[MAX_PATH]{};
        if (base && mbi.Type == MEM_IMAGE)
            GetModuleFileNameW(reinterpret_cast<HMODULE>(base), module, MAX_PATH);
        char line[1536];
        const int n = snprintf(line, sizeof line,
            "[crash] SEH code=0x%08lX fault=%p access=%p RIP=0x%llX RSP=0x%llX "
            "stack=[%p,%p) rsp_in_bounds=%d module=%ls base=0x%llX offset=0x%llX\r\n",
            rec->ExceptionCode, rec->ExceptionAddress,
            rec->NumberParameters >= 2 ? reinterpret_cast<void*>(rec->ExceptionInformation[1]) : nullptr,
            (unsigned long long)ctx->Rip, (unsigned long long)ctx->Rsp,
            tib->StackLimit, tib->StackBase, inStack, module,
            (unsigned long long)base, (unsigned long long)(base ? ctx->Rip - base : 0));
        if (n > 0 && g_log != INVALID_HANDLE_VALUE) {
            DWORD written;
            WriteFile(g_log, line, (DWORD)std::min<int>(n, sizeof line - 1), &written, nullptr);
            FlushFileBuffers(g_log);
        }
        /* Round 55 (Task 1B): the registers and the function that faulted, then the code bytes at RIP and the guest
         * context. Each is written and flushed on its own, so a fault in a later part keeps the earlier lines. */
        if (g_log != INVALID_HANDLE_VALUE) {
            DWORD64 imgBase = 0;
            const PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx->Rip, &imgBase, nullptr);
            const unsigned long fnBegin = rf ? (unsigned long)rf->BeginAddress : 0ul;
            const unsigned long fnEnd = rf ? (unsigned long)rf->EndAddress : 0ul;
            char regs[896];
            const int rn = snprintf(regs, sizeof regs,
                "[crash] op=%s tid=%lu fn_rva=[0x%lX,0x%lX) regs RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX "
                "RSI=0x%llX RDI=0x%llX RBP=0x%llX R8=0x%llX R9=0x%llX R10=0x%llX R11=0x%llX R12=0x%llX "
                "R13=0x%llX R14=0x%llX R15=0x%llX\r\n",
                crash_op_name(rec), (unsigned long)GetCurrentThreadId(), fnBegin, fnEnd,
                (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx, (unsigned long long)ctx->Rcx,
                (unsigned long long)ctx->Rdx, (unsigned long long)ctx->Rsi, (unsigned long long)ctx->Rdi,
                (unsigned long long)ctx->Rbp, (unsigned long long)ctx->R8, (unsigned long long)ctx->R9,
                (unsigned long long)ctx->R10, (unsigned long long)ctx->R11, (unsigned long long)ctx->R12,
                (unsigned long long)ctx->R13, (unsigned long long)ctx->R14, (unsigned long long)ctx->R15);
            if (rn > 0) {
                DWORD written;
                WriteFile(g_log, regs, (DWORD)std::min<int>(rn, sizeof regs - 1), &written, nullptr);
                FlushFileBuffers(g_log);
            }
            char code[96] = "unreadable";
            crash_code_at_rip(static_cast<uintptr_t>(ctx->Rip), code, sizeof code);
            char guest[640];
            guest[0] = 0;
            __try {
                ppu_crash_diag_line(guest, sizeof guest);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                /* a corrupt guest context must not stop the log */
            }
            guest[sizeof guest - 1] = 0;
            if (!guest[0]) strcpy_s(guest, sizeof guest, "guest=unavailable");
            code[sizeof code - 1] = 0;
            char rip_line[800];
            const int cn = snprintf(rip_line, sizeof rip_line, "[crash] code_at_rip=%s | %s\r\n", code, guest);
            if (cn > 0) {
                DWORD written;
                WriteFile(g_log, rip_line, (DWORD)std::min<int>(cn, sizeof rip_line - 1), &written, nullptr);
                FlushFileBuffers(g_log);
            }
        }
        /* No stack dereference, even if rsp_in_bounds is true. */
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        /* A fault in the logger must not recurse or erase the existing log. */
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

/* std::terminate and the CRT fail-fast defaults are deaths the SEH filter
 * never sees: terminate only from a throw no one catches, a bad CRT parameter
 * or pure virtual call fail-fasts (0xC0000409) past any SEH filter. Each logs
 * through bootlog (sink 2 of the playbook logging contract) and then abort()s,
 * which runs the SIGABRT path above. Installed in wWinMain -- not at the first
 * Launch press -- so the window before it is not silent. */
static void boot_terminate_handler() {
    bootlog("ds_boot: FATAL std::terminate (uncaught C++ exception)");
    abort();
}

static void boot_purecall_handler() {
    bootlog("ds_boot: FATAL CRT purecall (pure virtual function call)");
    abort();
}

static void boot_invalid_parameter_handler(
    const wchar_t* /*expression*/, const wchar_t* function,
    const wchar_t* file, unsigned int line, uintptr_t /*reserved*/) {
    if (file && function)
        bootlog("ds_boot: FATAL CRT invalid parameter %ls:%u in %ls", file, line, function);
    else
        bootlog("ds_boot: FATAL CRT invalid parameter (no location)");
    abort();
}

/* Bootstrap GUI FILE objects against NUL, NEVER against the runtime path:
 * freopen's exclusive sharing would collide with our own FromApp handle.
 * _dup2 duplicates the single CRT-owned file handle for both streams. */
bool redirect_runtime_log(std::string const& path) {
    if (path.empty()) return false;
    const std::wstring wide = s2w(path);
    if (wide.empty()) return false;
    FILE* streams[] = { stdout, stderr };
    for (FILE* stream : streams) {
        if (_fileno(stream) < 0) {
            FILE* reopened = nullptr;
            const errno_t rc = _wfreopen_s(&reopened, L"NUL", L"w", stream);
            if (rc || !reopened || _fileno(stream) < 0) {
                unsigned long dos = 0; _get_doserrno(&dos);
                bootlog("ds_boot: runtime NUL bootstrap failed errno=%d doserrno=%lu", (int)rc, dos);
                return false;
            }
        }
    }
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    /* No FILE_FLAG_WRITE_THROUGH on ds_runtime.log: 10k+ boot lines under
     * write-through cost ~1 minute of synchronous disk stalls (measured
     * boot→flip +1:30). The OS page cache still buffers; crash durability
     * stays on ds_boot.log (open_locked keeps WRITE_THROUGH) and the
     * FlushFileBuffers crash path. */
    params.dwFileFlags = 0;
    HANDLE h = CreateFile2FromAppW(wide.c_str(), FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_ALWAYS, &params);
    if (h == INVALID_HANDLE_VALUE) {
        bootlog("ds_boot: runtime CreateFile2FromAppW failed win32=%lu", (unsigned long)GetLastError());
        return false;
    }
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_WRONLY | _O_APPEND | _O_TEXT);
    if (fd < 0) {
        const int error = errno;
        unsigned long dos = 0; _get_doserrno(&dos);
        CloseHandle(h);
        bootlog("ds_boot: runtime _open_osfhandle failed errno=%d doserrno=%lu", error, dos);
        return false;
    }
    bool ok = true;
    for (FILE* stream : streams) {
        int target = _fileno(stream);
        (void)fflush(stream);
        if (fd != target && _dup2(fd, target) != 0) {
            bootlog("ds_boot: runtime _dup2(%d,%d) failed errno=%d", fd, target, errno);
            ok = false;
            break;
        }
        clearerr(stream);
        if (setvbuf(stream, nullptr, _IONBF, 0) != 0 ||
            fprintf(stream, "[runtime] shared log stream fd=%d attached\n", target) < 0 || fflush(stream) != 0) {
            bootlog("ds_boot: runtime stream write/flush failed errno=%d", errno);
            ok = false;
            break;
        }
    }
    if (fd != _fileno(stdout) && fd != _fileno(stderr)) _close(fd);
    if (ok) bootlog("ds_boot: stdout + stderr attached to ONE shared FromApp runtime log");
    return ok;
}

/* A default: set only when the variable is not already set. */
void def(char const* k, char const* v) {
    if (!getenv(k)) _putenv_s(k, v);
}

/* des.ini: KEY=VALUE per line, applied before the defaults (which never
 * overwrite what it set). Mirrors android_main.cpp's apply_ini. */
void apply_ini(std::string const& path) {
    FILE* f = fopen(path.c_str(), "r");
    if (!f) { bootlog("ds_boot: no des.ini at %s", path.c_str()); return; }
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == ';' || *s == '\n' || *s == '\r' || !*s) continue;
        s[strcspn(s, "\r\n")] = 0;
        char* eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char* k = s;
        while (*k == ' ' || *k == '\t') k++;
        char* e = eq - 1;
        while (e > k && (*e == ' ' || *e == '\t')) *e-- = 0;
        char const* v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        _putenv_s(k, v);
        bootlog("ds_boot: des.ini: %s=%s", k, v);
    }
    fclose(f);
}

/* Exports DES_MODMENU_FONT = <package root>\fonts\modmenu\Oswald-Variable.ttf.
 * The package root is the folder of the exe (InstalledLocation): the working
 * directory is the game folder, so the relative lookup in ds_modmenu.cpp misses.
 * Win32 only (GetModuleFileNameW), so no WinRT. Applied before des.ini, so a
 * des.ini DES_MODMENU_FONT still wins. */
void export_install_font_path() {
    wchar_t exe[MAX_PATH * 4] = {0};
    const DWORD cap = (DWORD)(sizeof exe / sizeof exe[0]);
    const DWORD n = GetModuleFileNameW(nullptr, exe, cap);
    if (n == 0 || n >= cap) { bootlog("ds_boot: modmenu font: exe path unavailable"); return; }
    const std::wstring dir(exe, n);
    const size_t cut = dir.find_last_of(L"\\/");
    if (cut == std::wstring::npos) return;
    const std::string font = narrow(dir.substr(0, cut) + L"\\fonts\\modmenu\\Oswald-Variable.ttf");
    if (!font.empty()) _putenv_s("DES_MODMENU_FONT", font.c_str());
}

/* Query the real output resolution via HdmiDisplayInformation. CoreWindow
 * reports 1080p even on a 4K HDMI output. Wrapped because the WinRT call can
 * throw (no display bound yet, or the API absent on the SKU). */
void query_hdmi_resolution(uint32_t& w, uint32_t& h, uint32_t& refresh) {
    w = 1920; h = 1080; refresh = 0;
    try {
        auto hdmi = HdmiDisplayInformation::GetForCurrentView();
        if (hdmi) {
            auto mode = hdmi.GetCurrentDisplayMode();
            if (mode) {
                uint32_t rw = mode.ResolutionWidthInRawPixels();
                uint32_t rh = mode.ResolutionHeightInRawPixels();
                if (rw > 0 && rh > 0) { w = rw; h = rh; }
                const double hz = mode.RefreshRate();
                if (hz > 0.0) refresh = (uint32_t)(hz + 0.5);
            }
        }
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: HdmiDisplayInformation threw 0x%08X; using %ux%u",
                static_cast<unsigned>(e.code().value), w, h);
    } catch (...) {
        bootlog("ds_boot: HdmiDisplayInformation threw; using %ux%u", w, h);
    }
    bootlog("ds_boot: HDMI output %ux%u @ %u Hz", w, h, refresh);
}

/* ----------------------------------------------------- EBOOT discovery */

/* Image names relative to a game root. Retail dumps ship PS3_GAME\USRDIR\
 * EBOOT.BIN; EBOOT.elf is still accepted. The game\ prefix is the LocalState
 * layout the port has always used. */
wchar_t const* const kEbootRel[] = {
    L"PS3_GAME\\USRDIR\\EBOOT.BIN",
    L"PS3_GAME\\USRDIR\\EBOOT.elf",
    L"USRDIR\\EBOOT.BIN",
    L"USRDIR\\EBOOT.elf",
    L"EBOOT.BIN",
    L"EBOOT.elf",
    L"game\\PS3_GAME\\USRDIR\\EBOOT.BIN",
    L"game\\PS3_GAME\\USRDIR\\EBOOT.elf",
};
constexpr int kEbootMaxDepth = 3;      /* a root is depth 0 */
constexpr int kEbootDirCap   = 1500;   /* bounds the walk over a large USB drive */

struct EbootHit {
    std::wstring path;
    uint64_t size = 0;
    unsigned char magic[20] = {};
    bool elf  = false;   /* validated PS3 PPC64 big-endian ELF */
    bool self = false;   /* 'S' 'C' 'E' 00 (53 43 45 00): encrypted SELF, not loadable here */
};

struct EbootScan {
    int dirsVisited = 0;
    std::vector<EbootHit> hits;
};

/* The AppContainer token blocks the CRT stat on USB paths; these are the
 * FromApp variants that reach them. */
bool app_path_info(std::wstring const& p, bool& isDir, uint64_t* size = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExFromAppW(p.c_str(), GetFileExInfoStandard, &d)) return false;
    isDir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (size) *size = ((uint64_t)d.nFileSizeHigh << 32) | (uint64_t)d.nFileSizeLow;
    return true;
}

/* Reads up to `cap` bytes through CreateFile2FromAppW. False if it cannot be opened. */
bool app_read_bytes(std::wstring const& p, std::vector<uint8_t>& out, size_t cap) {
    out.clear();
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(p.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint8_t buf[4096];
    while (out.size() < cap) {
        DWORD got = 0;
        DWORD const want = (DWORD)std::min<size_t>(sizeof buf, cap - out.size());
        if (!ReadFile(h, buf, want, &got, nullptr) || got == 0) break;
        out.insert(out.end(), buf, buf + got);
    }
    CloseHandle(h);
    return true;
}

bool app_write_text_atomic(std::wstring const& path, std::string const& text) {
    std::wstring const temp = path + L".tmp";
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    params.dwFileFlags = FILE_FLAG_WRITE_THROUGH;
    HANDLE const h = CreateFile2FromAppW(temp.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, &params);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const DWORD bytes = static_cast<DWORD>(text.size());
    const BOOL ok = WriteFile(h, text.data(), bytes, &written, nullptr) && written == bytes && FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileFromAppW(temp.c_str());
        return false;
    }
    return true;
}

bool app_file_exists(std::wstring const& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    return GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &d) != FALSE;
}

std::string bytes_to_string(std::vector<uint8_t> const& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

bool app_read_elf_header(std::wstring const& p, unsigned char (&out)[20]) {
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(p.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    BOOL const ok = ReadFile(h, out, sizeof out, &got, nullptr);
    CloseHandle(h);
    return ok && (got == sizeof out ||
        xbox::ui::ClassifyMagic(out, got) == xbox::ui::EbootVerdict::EncryptedSelf);
}

void eboot_scan_dir(std::wstring const& dir, int depth, EbootScan& s) {
    if (s.dirsVisited >= kEbootDirCap) return;
    ++s.dirsVisited;

    for (wchar_t const* rel : kEbootRel) {
        std::wstring const p = dir + L"\\" + rel;
        bool isDir = false;
        uint64_t sz = 0;
        if (!app_path_info(p, isDir, &sz) || isDir) continue;

        unsigned char m[20] = {};
        if (!app_read_elf_header(p, m)) {
            bootlog("ds_boot: EBOOT candidate %ls exists but cannot be read (GetLastError=%lu)",
                    p.c_str(), (unsigned long)GetLastError());
            continue;
        }
        EbootHit h;
        h.path = p;
        h.size = sz;
        for (int k = 0; k < 20; k++) h.magic[k] = m[k];
        h.elf = xbox::ui::ClassifyMagic(m) == xbox::ui::EbootVerdict::ValidElf;
        /* Encrypted SELF: the magic is 'SCE' + NUL (53 43 45 00). Reported, never launched. */
        h.self = (m[0] == 'S' && m[1] == 'C' && m[2] == 'E' && m[3] == 0x00);
        bootlog("ds_boot: EBOOT candidate %ls magic %02X %02X %02X %02X (%s)",
                p.c_str(), m[0], m[1], m[2], m[3],
                h.elf ? "PS3 PPC64 big-endian ELF" : (h.self ? "SELF, encrypted" : "rejected: not a PS3 PPC64 big-endian ELF"));
        s.hits.push_back(h);
    }

    if (depth >= kEbootMaxDepth) return;

    WIN32_FIND_DATAW fd{};
    HANDLE const hf = FindFirstFileExFromAppW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
                                              FindExSearchLimitToDirectories, nullptr, 0);
    if (hf == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        eboot_scan_dir(dir + L"\\" + fd.cFileName, depth + 1, s);
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
}

/* Walks every root and returns all game images found, in scan order. The
 * decision (ELF beats SELF) is made by the model, not here. */
EbootScan scan_roots(std::vector<std::wstring> const& roots) {
    EbootScan s;
    for (auto const& r : roots) {
        bootlog("ds_boot: EBOOT search root %ls", r.c_str());
        eboot_scan_dir(r, 0, s);
    }
    bootlog("ds_boot: EBOOT search done -- %d folder(s) visited, %zu candidate(s)",
            s.dirsVisited, s.hits.size());
    return s;
}

/* One root's reachability. Access Denied (5) is kept apart from Not Found,
 * because it is the one the Install Guide's ACL step fixes. */
xbox::ui::RootVerdict probe_root(std::wstring const& path, uint32_t& err) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &d)) {
        err = 0;
        return (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            ? xbox::ui::RootVerdict::Accessible : xbox::ui::RootVerdict::Unknown;
    }
    err = GetLastError();
    return xbox::ui::RootVerdictFromError(err);
}

std::vector<xbox::ui::BrowserEntry> enumerate_browser_folders(std::string const& current,
                                                               std::string const& localRoot) {
    using xbox::ui::BrowserEntry;
    std::vector<BrowserEntry> entries;
    if (current.empty()) {
        const BrowserEntry roots[] = {
            { "E:\\  USB / removable storage", "E:\\", false },
            { "D:\\  Development storage", "D:\\", false },
            { "D:\\DevelopmentFiles", "D:\\DevelopmentFiles", false },
            { "LocalState  App storage", localRoot, false },
        };
        for (BrowserEntry e : roots) {
            if (e.path.empty()) continue;
            uint32_t err = 0;
            e.accessible = probe_root(s2w(e.path), err) == xbox::ui::RootVerdict::Accessible;
            entries.push_back(std::move(e));
        }
        return entries;
    }
    std::wstring const base = s2w(current);
    std::wstring const pattern = base + (base.back() == L'\\' ? L"*" : L"\\*");
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW(pattern.c_str(), FindExInfoBasic, &fd,
        FindExSearchLimitToDirectories, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return entries;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        BrowserEntry e;
        e.name = ws2s(fd.cFileName);
        e.path = current + (current.back() == '\\' ? "" : "\\") + e.name;
        e.accessible = true;
        entries.push_back(std::move(e));
        if (entries.size() >= 120) break;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    std::sort(entries.begin(), entries.end(), [](BrowserEntry const& a, BrowserEntry const& b) {
        return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
    });
    return entries;
}
/* Boot-log tail for the System & Logs tab: the last `maxLines` complete lines
 * of the open log, reading at most the final 32 KB. Shares delete with the
 * writer, so the log keeps growing while it is read. */
std::vector<std::string> bootlog_tail(size_t maxLines) {
    std::vector<std::string> out;
    std::wstring path;
    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        path = g_log_path;
    }
    if (path.empty()) return out;

    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return out;

    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    const LONGLONG cap = 32 * 1024;
    const LONGLONG start = size.QuadPart > cap ? size.QuadPart - cap : 0;
    LARGE_INTEGER pos{};
    pos.QuadPart = start;
    SetFilePointerEx(h, pos, nullptr, FILE_BEGIN);

    std::string text;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof buf, &got, nullptr) && got > 0) text.append(buf, got);
    CloseHandle(h);

    std::vector<std::string> lines;
    size_t a = 0;
    while (a < text.size()) {
        size_t b = text.find('\n', a);
        if (b == std::string::npos) b = text.size();
        std::string ln = text.substr(a, b - a);
        while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
        if (!ln.empty()) lines.push_back(ln);
        a = b + 1;
    }
    /* A tail read starts mid-line: drop that partial first line. */
    if (start > 0 && !lines.empty()) lines.erase(lines.begin());
    if (lines.size() > maxLines) lines.erase(lines.begin(), lines.begin() + (long)(lines.size() - maxLines));
    return lines;
}

/* Controller and keyboard, merged into one held-button mask. Every pad counts.
 * Keyboard fallback: Enter/Space = A, Esc/Backspace = B, X or F5 = X,
 * PageUp/Q = LB, PageDown/E = RB, arrow keys = D-Pad. Each source is wrapped:
 * a missing device or API must never end the input loop. */
// Enumerate once; hot-plug events update the cache off the per-frame ASTA path.
using CachedGamepad = winrt::Windows::Gaming::Input::Gamepad;
std::mutex g_padMutex;
std::vector<CachedGamepad> g_pads;
winrt::event_token g_padAdded{}, g_padRemoved{};
void cache_gamepads() {
    try {
        g_padAdded = CachedGamepad::GamepadAdded([](winrt::Windows::Foundation::IInspectable const&, CachedGamepad const& pad) {
            std::lock_guard<std::mutex> lock(g_padMutex);
            if (std::find(g_pads.begin(), g_pads.end(), pad) == g_pads.end()) g_pads.push_back(pad);
        });
        g_padRemoved = CachedGamepad::GamepadRemoved([](winrt::Windows::Foundation::IInspectable const&, CachedGamepad const& pad) {
            std::lock_guard<std::mutex> lock(g_padMutex);
            g_pads.erase(std::remove(g_pads.begin(), g_pads.end(), pad), g_pads.end());
        });
        std::vector<CachedGamepad> initial;
        for (auto const& pad : CachedGamepad::Gamepads()) initial.push_back(pad);
        std::lock_guard<std::mutex> lock(g_padMutex);
        for (auto const& pad : initial)
            if (std::find(g_pads.begin(), g_pads.end(), pad) == g_pads.end()) g_pads.push_back(pad);
    } catch (...) { /* keyboard-only remains available */ }
}
std::vector<CachedGamepad> cached_gamepads() {
    std::lock_guard<std::mutex> lock(g_padMutex);
    return g_pads;
}
void uncache_gamepads() {
    try {
        if (g_padAdded) CachedGamepad::GamepadAdded(g_padAdded);
        if (g_padRemoved) CachedGamepad::GamepadRemoved(g_padRemoved);
    } catch (...) {}
    g_padAdded = {}; g_padRemoved = {};
    std::lock_guard<std::mutex> lock(g_padMutex);
    g_pads.clear();
}

uint32_t read_input(CoreWindow const& window) {
    uint32_t m = 0;
    try {
        using winrt::Windows::Gaming::Input::Gamepad;
        using winrt::Windows::Gaming::Input::GamepadButtons;
        for (auto const& pad : cached_gamepads()) {
            auto const r = pad.GetCurrentReading();
            const uint32_t b = static_cast<uint32_t>(r.Buttons);
            auto has = [b](GamepadButtons x) { return (b & static_cast<uint32_t>(x)) != 0; };
            if (has(GamepadButtons::A))             m |= xbox::ui::kBtnA;
            if (has(GamepadButtons::B))             m |= xbox::ui::kBtnB;
            if (has(GamepadButtons::X))             m |= xbox::ui::kBtnX;
            if (has(GamepadButtons::Y))             m |= xbox::ui::kBtnY;
            if (has(GamepadButtons::View))            m |= xbox::ui::kBtnView;
            if (has(GamepadButtons::Menu))            m |= xbox::ui::kBtnMenu;
            if (has(GamepadButtons::LeftShoulder))  m |= xbox::ui::kBtnLB;
            if (has(GamepadButtons::RightShoulder)) m |= xbox::ui::kBtnRB;
            if (has(GamepadButtons::DPadUp))        m |= xbox::ui::kBtnUp;
            if (has(GamepadButtons::DPadDown))      m |= xbox::ui::kBtnDown;
            if (has(GamepadButtons::DPadLeft))      m |= xbox::ui::kBtnLeft;
            if (has(GamepadButtons::DPadRight))     m |= xbox::ui::kBtnRight;
            m |= xbox::ui::StickToMask(static_cast<float>(r.LeftThumbstickX),
                                       static_cast<float>(r.LeftThumbstickY));
        }
    } catch (...) { /* no gamepad API on this build: keyboard only */ }
    try {
        using winrt::Windows::System::VirtualKey;
        using winrt::Windows::UI::Core::CoreVirtualKeyStates;
        auto down = [&window](VirtualKey k) {
            return (static_cast<uint32_t>(window.GetKeyState(k)) &
                    static_cast<uint32_t>(CoreVirtualKeyStates::Down)) != 0;
        };
        if (down(VirtualKey::Enter) || down(VirtualKey::Space))  m |= xbox::ui::kBtnA;
        if (down(VirtualKey::Escape) || down(VirtualKey::Back))  m |= xbox::ui::kBtnB;
        if (down(VirtualKey::X) || down(VirtualKey::F5))         m |= xbox::ui::kBtnX;
        if (down(VirtualKey::Y))                                m |= xbox::ui::kBtnY;
        if (down(VirtualKey::V))                                m |= xbox::ui::kBtnView;
        if (down(VirtualKey::M))                                m |= xbox::ui::kBtnMenu;
        if (down(VirtualKey::PageUp) || down(VirtualKey::Q))     m |= xbox::ui::kBtnLB;
        if (down(VirtualKey::PageDown) || down(VirtualKey::E))   m |= xbox::ui::kBtnRB;
        if (down(VirtualKey::Up))    m |= xbox::ui::kBtnUp;
        if (down(VirtualKey::Down))  m |= xbox::ui::kBtnDown;
        if (down(VirtualKey::Left))  m |= xbox::ui::kBtnLeft;
        if (down(VirtualKey::Right)) m |= xbox::ui::kBtnRight;
    } catch (...) { /* keyboard state unavailable: pad only */ }
    return m;
}

// 0 idle, 1 requested, 2 processing, 3 ready, 4 failed, 5 timed out.
std::atomic<int> g_rsxPrepare{0};

} // namespace

extern "C" int ds_boot_prepare_rsx_dry_run(void) {
    int idle = 0;
    if (!g_rsxPrepare.compare_exchange_strong(idle, 1)) return -1;
    const ULONGLONG deadline = GetTickCount64() + 2000;
    while (GetTickCount64() < deadline) {
        const int state = g_rsxPrepare.load();
        if (state == 3) return 0;
        if (state == 4) return -1;
        Sleep(1);
    }
    g_rsxPrepare.store(5); // no worker-side GPU API call after timeout
    bootlog("[dry-run] UI graphics preparation timed out; continuing audio without RSX submission");
    return -1;
}

/* ---------------------------------------------------- IFrameworkViewSource */

IFrameworkView XboxShell::CreateView() {
    /* *this is the object CoreApplication::Run owns (a make<> allocation). */
    bootlog("ds_boot: CreateView");
    return *this;
}

/* -------------------------------------------------------- IFrameworkView */

void XboxShell::Initialize(CoreApplicationView const& applicationView) {
    /* The window does not exist yet -- it arrives in SetWindow(). All this
     * does is log, and keep a reference to the view so its Activated event can
     * activate the window on first launch. */
    (void)applicationView;
    bootlog("ds_boot: Initialize (no CoreWindow yet)");
    cache_gamepads();

    /* Which console is this? Decides the internal-resolution preset before the
     * first frame, and labels every later log line / support report. */
    uint32_t vendorId = 0, deviceId = 0;
    long hr = 0;
    m_tier = xbox::hw::DetectConsoleTier(&vendorId, &deviceId, &hr);
    bootlog("ds_boot: GetGamingDeviceModelInformation hr=0x%08lX vendorId=0x%08X deviceId=0x%08X",
            (unsigned long)hr, vendorId, deviceId);
    bootlog("ds_boot: hardware tier = %s", xbox::hw::TierName(m_tier));

    /* Crash-loop safe mode. LocalState is known here (the apartment is up), so
     * this is the first point where the guard file can live in the folder
     * Device Portal exposes. */
    try {
        std::wstring local;
        std::wstring const p(ApplicationData::Current().LocalFolder().Path());
        local.assign(p);
        m_localRoot = ws2s(local);
        load_persisted_preferences();
        m_bootGuard = std::make_unique<xbox::recovery::BootGuard>(local);
        const xbox::recovery::BootGuardState st = m_bootGuard->LoadState();
        if (st.crashedLastRun) {
            bootlog("ds_boot: previous launch did not reach a healthy state "
                    "(attempt %d, last stage '%s')",
                    st.consecutive, st.stage.empty() ? "unknown" : st.stage.c_str());
        }
        m_safeModeCrashCount = static_cast<uint32_t>(st.consecutive);
        m_ui.SetSafeModeCrashCount(m_safeModeCrashCount);
        m_safeMode = m_bootGuard->ShouldEnterSafeMode(2) || m_safeMode;
        if (m_safeMode) {
            bootlog("ds_boot: SAFE MODE -- %d launches in a row failed to get healthy",
                    st.consecutive);
        }
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: boot guard unavailable (0x%08X); continuing without safe mode",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: boot guard unavailable; continuing without safe mode");
    }

    /* Suspending/Resuming: CoreApplication exposes them as process-wide
     * handlers. They are registered here because Initialize is the first
     * callback with a live apartment. */
    try {
        /* Both are static events; the delegate is EventHandler<T>, whose
         * signature is (IInspectable const& sender, T const& args). */
        /* SuspendingEventArgs is in Windows::ApplicationModel, not ...::Core,
         * so it needs its full name here. */
        using SuspendingEventArgs = winrt::Windows::ApplicationModel::SuspendingEventArgs;
        m_suspendingToken = CoreApplication::Suspending(
            [this](winrt::Windows::Foundation::IInspectable const&, SuspendingEventArgs const& a) {
                on_suspending(a);
            });
        m_resumingToken = CoreApplication::Resuming(
            [this](winrt::Windows::Foundation::IInspectable const&,
                   winrt::Windows::Foundation::IInspectable const&) { on_resuming(); });
        bootlog("ds_boot: PLM handlers registered");
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: PLM handlers unavailable (0x%08X)", static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: PLM handlers unavailable");
    }
}

void XboxShell::SetWindow(CoreWindow const& window) {
    m_window = window;
    bootlog("ds_boot: SetWindow(%p)", winrt::get_abi(m_window));

    /* Xbox treats the physical B button as system Back unless the app claims
     * it. The in-app model handles B; this event only suppresses app teardown. */
    try {
        m_backRequestedToken = ::SystemNavigationManager::GetForCurrentView().BackRequested(
            [](winrt::Windows::Foundation::IInspectable const&,
               winrt::Windows::UI::Core::BackRequestedEventArgs const& args) {
                args.Handled(true);
            });
        bootlog("ds_boot: SystemNavigationManager BackRequested handled");
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: BackRequested registration failed (0x%08X)",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: BackRequested registration failed");
    }

    rsx_d3d12_backend_set_log_callback([](const char* message) { ds_boot_log_c("%s", message); });
    try {
        bool disabled = winrt::Windows::UI::ViewManagement::ApplicationViewScaling::TrySetDisableLayoutScaling(true);
        bootlog("ds_boot: TrySetDisableLayoutScaling(true) = %d", disabled);
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: TrySetDisableLayoutScaling failed (0x%08X)", static_cast<unsigned>(e.code().value));
    }
    try {
        m_window.Activate();
        bootlog("ds_boot: CoreWindow.Activate succeeded (0x00000000)");
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: CoreWindow.Activate failed (0x%08X); staying in Launcher Home", static_cast<unsigned>(e.code().value));
        return;
    }

    /* The D3D12 backend binds its swap chain with CreateSwapChainForCoreWindow,
     * so it needs the window -- and it has to happen here, on the UI thread,
     * before the ~250 ms Xbox activation watchdog looks for a first frame. */
    rsx_d3d12_backend_set_core_window(winrt::get_abi(m_window));

    /* A UWP game has no mouse cursor: hide the pointer and the on-screen
     * cursor the Dev Mode shell would otherwise draw. Both calls throw on
     * versions of the platform that do not support them (and on Xbox there is
     * no pointer device at all), so neither may escape into the framework. */
    try { m_window.PointerCursor(nullptr); }
    catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: PointerCursor threw 0x%08X (ignored)", static_cast<unsigned>(e.code().value));
    } catch (...) { bootlog("ds_boot: PointerCursor threw (ignored)"); }

    uint32_t w = 0, h = 0, hz = 0;
    query_hdmi_resolution(w, h, hz);
    m_outW = w; m_outH = h; m_outHz = hz;

    apply_quality_settings();

    if (rsx_d3d12_backend_init(w, h, "Demon's Souls Recomp (ps3recomp)") != 0) {
        bootlog("ds_boot: ERROR D3D12 backend init failed");
    } else {
        bootlog("ds_boot: D3D12 backend up at %ux%u", w, h);
        /* The setup screens draw on the backend's swap chain until the guest
         * starts. Failure leaves the window up with the reason in the log. */
        start_overlay();
    }
    refresh_hardware();

    /* Follow window resizes. */
    try {
        m_sizeChangedToken = m_window.SizeChanged([this](CoreWindow const&, WindowSizeChangedEventArgs const&) {
            /* The backend's Present handles the actual resize; nothing to do
             * here beyond keeping the token so Uninitialize can revoke it. */
        });
    } catch (...) { bootlog("ds_boot: SizeChanged subscription failed (ignored)"); }

}

void XboxShell::Load(winrt::hstring const& entryPoint) {
    (void)entryPoint;
    bootlog("ds_boot: Load");

    /* No scan/preferences I/O here: Frame 1 must Present first in Run(). */
    try {
        m_localRoot = ws2s(std::wstring(ApplicationData::Current().LocalFolder().Path()));
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: LocalFolder threw 0x%08X (scan continues without LocalState)",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: LocalFolder threw (scan continues without LocalState)");
    }
}

void XboxShell::load_persisted_preferences() {
    if (m_localRoot.empty()) return;
    m_settingsFilePath = m_localRoot + "\\settings.ini";
    m_forceSafeFilePath = m_localRoot + "\\force_safe_mode.flag";
    xbox::ui::PortSettings settings;
    std::vector<uint8_t> bytes;
    if (app_read_bytes(s2w(m_settingsFilePath), bytes, 4096))
        settings = xbox::ui::ParseSettings(bytes_to_string(bytes), std::move(settings));
    const std::string pathFile = m_localRoot + "\\game_path.txt";
    bytes.clear();
    if (app_read_bytes(s2w(pathFile), bytes, 4096))
        m_customGameFolder = xbox::ui::ParseSavedGamePath(bytes_to_string(bytes));
    settings.customGameFolder = m_customGameFolder;
    const bool forceOnce = app_file_exists(s2w(m_forceSafeFilePath)) || settings.forceSafeMode;
    if (forceOnce) {
        m_safeMode = true;
        settings.forceSafeMode = false;
        DeleteFileFromAppW(s2w(m_forceSafeFilePath).c_str());
        bootlog("ds_boot: forced safe-mode launch requested by saved preferences");
    }
    m_ui.SetSettings(std::move(settings));
    m_ui.SetCustomGameFolder(m_customGameFolder);
    load_des_ini();
    load_des_ini();
    persist_preferences(); /* normalize values and consume one-shot safe-mode flag */
}

/* LocalState\des.ini is what apply_ini reads at launch. The page only shows it;
 * nothing is written until the user presses B (save_des_ini). */
void XboxShell::load_des_ini() {
    if (m_localRoot.empty()) return;
    const std::string path = m_localRoot + "\\des.ini";
    std::vector<uint8_t> bytes;
    if (!app_file_exists(s2w(path))) { m_ui.SetDesFile({}); return; }
    if (!app_read_bytes(s2w(path), bytes, 1u << 20)) {
        bootlog("ds_boot: des.ini unreadable (GetLastError=%lu); Game settings show defaults", (unsigned long)GetLastError());
        m_ui.SetDesFile({});
        return;
    }
    m_ui.SetDesFile(xbox::ui::DesIniValues(bytes_to_string(bytes)));
}

/* Merges the page's changes into des.ini: unknown keys, comments and the order
 * of the other lines are kept. An existing file that cannot be read is not
 * overwritten, so no user line is lost. */
void XboxShell::save_des_ini() {
    if (m_localRoot.empty() || m_ui.DesDirty().empty()) return;
    const std::string path = m_localRoot + "\\des.ini";
    std::string existing;
    if (app_file_exists(s2w(path))) {
        std::vector<uint8_t> bytes;
        if (!app_read_bytes(s2w(path), bytes, 1u << 20)) {
            bootlog("ds_boot: des.ini save aborted: existing file unreadable (GetLastError=%lu)", (unsigned long)GetLastError());
            return;
        }
        existing = bytes_to_string(bytes);
    }
    const size_t changed = m_ui.DesDirty().size();
    if (!app_write_text_atomic(s2w(path), xbox::ui::DesIniMerge(existing, m_ui.DesDirty()))) {
        bootlog("ds_boot: des.ini save failed (GetLastError=%lu)", (unsigned long)GetLastError());
        return;
    }
    m_ui.MarkDesSaved();
    bootlog("ds_boot: des.ini saved (%u key(s) changed)", (unsigned)changed);
}

void XboxShell::persist_preferences() {
    xbox::ui::PortSettings const& s = m_ui.settings();
    if (!m_settingsFilePath.empty() && !app_write_text_atomic(s2w(m_settingsFilePath), xbox::ui::SerializeSettings(s)))
        bootlog("ds_boot: settings save failed (GetLastError=%lu)", (unsigned long)GetLastError());
    else if (!m_settingsFilePath.empty())
        bootlog("ds_boot: settings saved (ui_lang=%s)", s.arabicUi ? "ar" : "en");
    if (!m_forceSafeFilePath.empty()) {
        if (s.forceSafeMode) {
            if (!app_write_text_atomic(s2w(m_forceSafeFilePath), "force_safe=1\n"))
                bootlog("ds_boot: force-safe flag save failed (GetLastError=%lu)", (unsigned long)GetLastError());
        } else {
            DeleteFileFromAppW(s2w(m_forceSafeFilePath).c_str());
        }
    }
    /* D3D12_VSYNC is deliberately NOT set here. It takes precedence over
     * des.ini DES_VSYNC in d3d12_vsync_off(), so forcing it to "1" silently
     * ignored DES_VSYNC=0. Unset, DES_VSYNC (des.ini, default 1) decides. */
    _putenv_s("PS3_MUTE", s.mute ? "1" : "0");
    _putenv_s("AUDIO_MUTE", s.mute ? "1" : "0");
    _putenv_s("PS3_RUMBLE", s.rumble == 0 ? "0" : "1");
    _putenv_s("PS3_RUMBLE_STRENGTH", std::to_string(s.rumble).c_str());
    _putenv_s("PAD_STICK_DEADZONE_PCT", std::to_string(s.deadzone).c_str());
    _putenv_s("PAD_CAMERA_SENSITIVITY", std::to_string(s.cameraSensitivity).c_str());
    _putenv_s("PAD_CAMERA_INVERT_X", s.invertX ? "1" : "0");
    _putenv_s("PAD_CAMERA_INVERT_Y", s.invertY ? "1" : "0");
    _putenv_s("PS3_VERBOSE", s.verboseLogging ? "1" : "0");
    apply_quality_settings();
}

void XboxShell::apply_quality_settings() {
    // Internal resolution is the Resolution row (DES_RES, read by the D3D12 backend: 720p = 1x,
    // 1080p = 1.5x, 1440p = 2x, 4k = 3x). The quality preset does not pick it any more: the
    // preset's internal height used to set DES_RES_SCALE here (Series X Balanced -> 1.50x by
    // default), which broke the 1.0x default. auto / unset keeps native 1.0x.
    if (m_safeMode) {
        _putenv_s("DES_RES", "auto");     // safe mode ignores the row
        _putenv_s("DES_RES_SCALE", "1.00");
        _putenv_s("LD_RES_SCALE", "1.00");
    } else {
        _putenv_s("DES_RES_SCALE", "1.00");
    }
}

void XboxShell::persist_game_path(std::string const& path) {
    m_customGameFolder = xbox::ui::NormalizeFolderPath(path);
    m_ui.SetCustomGameFolder(m_customGameFolder);
    const std::string file = m_localRoot + "\\game_path.txt";
    if (m_customGameFolder.empty()) DeleteFileFromAppW(s2w(file).c_str());
    else if (!app_write_text_atomic(s2w(file), xbox::ui::SerializeSavedGamePath(m_customGameFolder)))
        bootlog("ds_boot: game_path.txt atomic save failed (GetLastError=%lu)", (unsigned long)GetLastError());
    persist_preferences();
}

void XboxShell::clear_saved_game_path() {
    persist_game_path(std::string());
    bootlog("ds_boot: custom game folder cleared; auto-scan fallback restored");
    refresh_scan();
}

void XboxShell::export_boot_log() {
    std::wstring const source = s2w(bootlog_path());
    std::wstring const target = s2w(m_localRoot + "\\ds_boot_export.log");
    if (source.empty() || target.empty()) return;
    CREATEFILE2_EXTENDED_PARAMETERS rp{}; rp.dwSize = sizeof(rp);
    HANDLE const in = CreateFile2FromAppW(source.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &rp);
    if (in == INVALID_HANDLE_VALUE) { bootlog("ds_boot: export log open failed (GetLastError=%lu)", (unsigned long)GetLastError()); return; }
    CREATEFILE2_EXTENDED_PARAMETERS wp{}; wp.dwSize = sizeof(wp); wp.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    wp.dwFileFlags = FILE_FLAG_WRITE_THROUGH;
    HANDLE const out = CreateFile2FromAppW(target.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, CREATE_ALWAYS, &wp);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); bootlog("ds_boot: export target open failed (GetLastError=%lu)", (unsigned long)GetLastError()); return; }
    char buf[8192]; DWORD got = 0; bool ok = true;
    while (ReadFile(in, buf, sizeof(buf), &got, nullptr) && got) {
        DWORD written = 0;
        if (!WriteFile(out, buf, got, &written, nullptr) || written != got) { ok = false; break; }
    }
    ok = ok && FlushFileBuffers(out);
    CloseHandle(out); CloseHandle(in);
    bootlog("ds_boot: log export %s -> LocalState\\ds_boot_export.log", ok ? "complete" : "failed");
}

/* ---- Round 64: Diagnostic Controls maintenance -----------------------------
 * Only AppContainer-legal calls: FindFirstFileExFromAppW, FindNextFileW,
 * CreateFile2FromAppW, DeleteFileFromAppW, CreateDirectoryFromAppW (through
 * make_dirs_leaf_first). No desktop shell file-copy or legacy attribute calls. */
namespace {

constexpr int kSaveBackupMaxDepth = 4;   /* directory levels entered below the savedata root */

struct MaintTally {
    unsigned           files  = 0;
    unsigned           failed = 0;
    unsigned long long bytes  = 0;
};

bool maint_dir_exists(std::wstring const& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
        FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return false;
    FindClose(find);
    return true;
}

/* One file, 8 KiB at a time. The destination is flushed before it counts as saved;
 * a failed copy removes its partial output. */
bool maint_copy_file(std::wstring const& src, std::wstring const& dst) {
    CREATEFILE2_EXTENDED_PARAMETERS rp{}; rp.dwSize = sizeof(rp);
    HANDLE const in = CreateFile2FromAppW(src.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &rp);
    if (in == INVALID_HANDLE_VALUE) return false;
    CREATEFILE2_EXTENDED_PARAMETERS wp{}; wp.dwSize = sizeof(wp); wp.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const out = CreateFile2FromAppW(dst.c_str(), GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS, &wp);
    if (out == INVALID_HANDLE_VALUE) { CloseHandle(in); return false; }
    char buf[8192];
    DWORD got = 0;
    bool ok = true;
    for (;;) {
        if (!ReadFile(in, buf, sizeof buf, &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        DWORD written = 0;
        if (!WriteFile(out, buf, got, &written, nullptr) || written != got) { ok = false; break; }
    }
    if (ok) ok = FlushFileBuffers(out) != FALSE;
    CloseHandle(out);
    CloseHandle(in);
    if (!ok) DeleteFileFromAppW(dst.c_str());
    return ok;
}

/* Recursive copy. depth 0 is the savedata root; a directory is entered only while
 * depth < kSaveBackupMaxDepth, so nothing deeper than the cap is copied. */
void maint_copy_tree(std::wstring const& src, std::wstring const& dst, int depth, MaintTally& t) {
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW((src + L"\\*").c_str(), FindExInfoBasic, &fd,
        FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        std::wstring const from = src + L"\\" + fd.cFileName;
        std::wstring const to = dst + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth >= kSaveBackupMaxDepth) continue;
            if (!make_dirs_leaf_first(to)) { t.failed++; continue; }
            maint_copy_tree(from, to, depth + 1, t);
        } else if (maint_copy_file(from, to)) {
            t.files++;
            t.bytes += ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        } else {
            t.failed++;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

} // namespace

void XboxShell::clear_shader_cache() {
    try {
        std::wstring const dir = s2w(m_localRoot + "\\shader_cache");
        WIN32_FIND_DATAW fd{};
        HANDLE const find = FindFirstFileExFromAppW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
            FindExSearchNameMatch, nullptr, 0);
        if (find == INVALID_HANDLE_VALUE) {
            m_ui.SetShaderCacheStatus("No shader cache yet");
            bootlog("ds_boot: shader cache clear: no cache folder");
            return;
        }
        unsigned removed = 0, failed = 0;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (DeleteFileFromAppW((dir + L"\\" + fd.cFileName).c_str())) removed++; else failed++;
        } while (FindNextFileW(find, &fd));
        FindClose(find);
        std::string text;
        if (removed == 0 && failed == 0) text = "Shader cache is already empty";
        else if (failed == 0)            text = "Cleared " + std::to_string(removed) + " cached shader file(s)";
        else                             text = "Cleared " + std::to_string(removed) + ", " + std::to_string(failed) + " locked";
        m_ui.SetShaderCacheStatus(text);
        bootlog("ds_boot: shader cache clear: removed=%u failed=%u", removed, failed);
    } catch (...) {
        m_ui.SetShaderCacheStatus("Shader cache clear failed");
        bootlog("ds_boot: shader cache clear threw (ignored)");
    }
}

void XboxShell::backup_saves() {
    try {
        /* An image-backed launch names the .iso itself; its folder decides the storage root, as for a folder EBOOT. */
        std::string const eboot = m_ui.scan().readyPath;
        if (eboot.empty()) {
            m_ui.SetSaveBackupStatus("Select a game first");
            bootlog("ds_boot: save backup skipped: no ready EBOOT");
            return;
        }
        /* The same storage root the launch uses: PS3_GAMEDATA_ROOT = <root>\gamedata. */
        char usb_root[512] = "";
        uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
        std::string const storageEboot = !m_ui.scan().isoPath.empty() ? m_ui.scan().isoPath : eboot;
        std::string const root = xbox::paths::SelectStorageRootForEboot(
            m_customGameFolder, usb_root, m_localRoot, storageEboot);
        std::wstring const src = s2w(root + "\\gamedata\\dev_hdd0\\home\\00000001\\savedata");
        if (!maint_dir_exists(src)) {
            m_ui.SetSaveBackupStatus("No save data found");
            bootlog("ds_boot: save backup: no savedata folder");
            return;
        }

        /* USB first when a drive is present; any failure falls back to LocalState. */
        MaintTally t;
        std::string where;
        if (usb_root[0]) {
            std::wstring const usbDst = s2w(std::string(usb_root) + "\\savedata_backup");
            if (make_dirs_leaf_first(usbDst)) {
                maint_copy_tree(src, usbDst, 0, t);
                if (t.files > 0 && t.failed == 0) where = "USB";
            }
            if (where.empty()) bootlog("ds_boot: save backup to USB incomplete; falling back to LocalState");
        }
        if (where.empty()) {
            t = MaintTally{};
            std::wstring const localDst = s2w(m_localRoot + "\\savedata_backup");
            if (make_dirs_leaf_first(localDst)) maint_copy_tree(src, localDst, 0, t);
            where = "LocalState";
        }

        std::string text;
        if (t.files == 0 && t.failed == 0) text = "No save files to back up";
        else if (t.failed == 0)            text = "Backed up " + std::to_string(t.files) + " file(s) to " + where;
        else                               text = "Backup incomplete: " + std::to_string(t.failed) + " file(s) failed";
        m_ui.SetSaveBackupStatus(text);
        bootlog("ds_boot: save backup -> %s files=%u failed=%u bytes=%llu",
                where.c_str(), t.files, t.failed, t.bytes);
    } catch (...) {
        m_ui.SetSaveBackupStatus("Save backup failed");
        bootlog("ds_boot: save backup threw (ignored)");
    }
}

/* Round 67: the inverse of backup_saves(). Only runs after the two-press confirmation in UiModel.
 * Source: USB\DemonsSouls\savedata_backup first, then LocalState\savedata_backup. If neither folder
 * exists nothing is touched. Otherwise the backup is copied over the savedata folder (CREATE_ALWAYS).
 * Existing saves are never deleted. */
void XboxShell::restore_saves() {
    try {
        std::string const eboot = m_ui.scan().readyPath;
        if (eboot.empty()) {
            m_ui.SetRestoreSaveStatus("Select a game first");
            bootlog("ds_boot: save restore skipped: no ready EBOOT");
            return;
        }
        /* The same storage root backup_saves() and the launch use: PS3_GAMEDATA_ROOT = <root>\gamedata. */
        char usb_root[512] = "";
        uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
        std::string const storageEboot = !m_ui.scan().isoPath.empty() ? m_ui.scan().isoPath : eboot;
        std::string const root = xbox::paths::SelectStorageRootForEboot(
            m_customGameFolder, usb_root, m_localRoot, storageEboot);
        std::wstring const dst = s2w(root + "\\gamedata\\dev_hdd0\\home\\00000001\\savedata");

        /* USB first, then LocalState. The first folder that exists is the backup. */
        std::wstring src;
        std::string where;
        if (usb_root[0]) {
            std::wstring const cand = s2w(std::string(usb_root) + "\\savedata_backup");
            if (maint_dir_exists(cand)) { src = cand; where = "USB"; }
        }
        if (where.empty()) {
            std::wstring const cand = s2w(m_localRoot + "\\savedata_backup");
            if (maint_dir_exists(cand)) { src = cand; where = "LocalState"; }
        }
        if (where.empty()) {
            m_ui.SetRestoreSaveStatus("No save backup found");
            bootlog("ds_boot: save restore: no backup folder on USB or LocalState; saves untouched");
            return;
        }
        if (!make_dirs_leaf_first(dst)) {
            m_ui.SetRestoreSaveStatus("Restore failed: cannot open the save folder");
            bootlog("ds_boot: save restore: cannot create savedata folder (GetLastError=%lu)", (unsigned long)GetLastError());
            return;
        }

        MaintTally t;
        maint_copy_tree(src, dst, 0, t);

        std::string text;
        if (t.files == 0 && t.failed == 0) text = "No save files in " + where + " backup";
        else if (t.failed == 0)            text = "Restored " + std::to_string(t.files) + " file(s) from " + where;
        else                               text = "Restore incomplete: " + std::to_string(t.failed) + " file(s) failed";
        m_ui.SetRestoreSaveStatus(text);
        bootlog("ds_boot: save restore <- %s files=%u failed=%u bytes=%llu",
                where.c_str(), t.files, t.failed, t.bytes);
    } catch (...) {
        m_ui.SetRestoreSaveStatus("Save restore failed");
        bootlog("ds_boot: save restore threw (ignored)");
    }
}

xbox::ui::FolderStatus inspect_game_folder(std::string const& folder, std::string const& localRoot);

void XboxShell::refresh_browser(std::string path) {
    path = xbox::ui::NormalizeFolderPath(std::move(path));
    std::vector<xbox::ui::BrowserEntry> entries = enumerate_browser_folders(path, m_localRoot);
    xbox::ui::FolderStatus status = path.empty() ? xbox::ui::FolderStatus() : inspect_game_folder(path, m_localRoot);
    m_ui.SetBrowserState(std::move(path), std::move(entries), std::move(status));
}

/* ---- disc images (*.iso, launched through PS3_ISO_PATH) ----
 * The reader is ppu_iso.h: it opens through CreateFile2FromAppW and reads with ReadFile, the same calls the rest
 * of the shell's UWP-legal file access uses. Nothing here reads the whole image into memory. */

/* The game ELF inside an open image: EBOOT.elf first, then EBOOT.BIN, as ppu_load_elf reads them. */
static const ppu_iso_entry* iso_find_eboot(ppu_iso const* iso) {
    const ppu_iso_entry* e = ppu_iso_find(iso, "/PS3_GAME/USRDIR/EBOOT.elf");
    if (!e || e->is_dir) e = ppu_iso_find(iso, "/PS3_GAME/USRDIR/EBOOT.BIN");
    return (e && !e->is_dir) ? e : nullptr;
}

/* The first 20 bytes of an image's game ELF, for the launch-time ELF check (begin_launch). */
static bool iso_eboot_header(std::string const& isoPath, unsigned char (&out)[20]) {
    ppu_iso iso;
    bool ok = false;
    ppu_iso_open_file(&iso, isoPath.c_str(), nullptr);
    const ppu_iso_entry* e = iso_find_eboot(&iso);
    if (e && e->size >= 20 && ppu_iso_read(&iso, e, 0, out, 20) == 20) ok = true;
    ppu_iso_close(&iso);
    return ok;
}

/* Top-level *.iso files in one folder, as (path, size). FindFirstFileExFromAppW keeps the AppContainer token legal. */
static void find_iso_images(std::string const& root, std::vector<std::pair<std::string, uint64_t>>& out) {
    std::wstring const base = s2w(root);
    if (base.empty()) return;
    std::wstring const pattern = base + (base.back() == L'\\' ? L"*.iso" : L"\\*.iso");
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW(pattern.c_str(), FindExInfoBasic, &fd,
        FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string const name = ws2s(fd.cFileName);
        if (!xbox::ui::IsIsoFilename(name)) continue;
        uint64_t const size = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
        out.push_back({ root + (root.back() == '\\' ? "" : "\\") + name, size });
        if (out.size() >= 16) break;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

/* One probed image: the scan candidate, the title ID from its PARAM.SFO, and whether the image is encrypted with
 * no .dkey beside it (NEED_KEY). */
struct IsoProbe {
    xbox::ui::EbootCandidate cand;
    std::string titleId;
    bool needKey = false;
};

/* The title ID from an open image's PARAM.SFO. Retail discs keep it at /PS3_GAME/PARAM.SFO; /PARAM.SFO is the fallback. */
static std::string iso_title_id(ppu_iso* iso) {
    const char* const paths[] = { "/PS3_GAME/PARAM.SFO", "/PARAM.SFO" };
    for (const char* path : paths) {
        const ppu_iso_entry* sfo = ppu_iso_find(iso, path);
        if (!sfo || sfo->is_dir || sfo->size == 0 || sfo->size > 64 * 1024) continue;
        std::vector<uint8_t> b((size_t)sfo->size);
        if (ppu_iso_read(iso, sfo, 0, b.data(), b.size()) != (int64_t)b.size()) continue;
        std::string id = xbox::ui::ParseSfoTitleId(b);
        if (!id.empty()) return id;
    }
    return std::string();
}

/* A decrypted companion EBOOT.elf for an encrypted SELF inside an image: <image folder>\EBOOT.elf first, then
 * <LocalState>\EBOOT.elf. Only a file whose header is a valid PS3 ELF counts. */
static bool companion_elf_for_iso(std::string const& isoPath, std::string const& localRoot, std::string& outPath,
                                  unsigned char (&outMagic)[20]) {
    std::vector<std::string> dirs;
    const std::string dir = xbox::paths::ParentPath(isoPath);
    if (!dir.empty()) dirs.push_back(dir);
    if (!localRoot.empty()) dirs.push_back(localRoot);
    for (std::string const& d : dirs) {
        std::string const cand = d + (d.back() == '\\' ? "" : "\\") + "EBOOT.elf";
        unsigned char magic[20] = {};
        if (app_read_elf_header(s2w(cand), magic) && xbox::ui::ClassifyMagic(magic) == xbox::ui::EbootVerdict::ValidElf) {
            outPath = cand;
            std::memcpy(outMagic, magic, sizeof magic);
            return true;
        }
    }
    return false;
}

/* Probes one image. path is the .iso itself (what launch opens) unless a companion EBOOT.elf pairs with an
 * encrypted SELF, in which case path is that companion and isoPath stays the image. isoNote is the Play card line. */
static IsoProbe probe_iso_image(std::string const& isoPath, uint64_t isoSize, std::string const& localRoot) {
    IsoProbe out;
    xbox::ui::EbootCandidate& c = out.cand;
    c.path = isoPath;
    c.isoPath = isoPath;
    c.size = isoSize;
    ppu_iso iso;
    const int st = ppu_iso_open_file(&iso, isoPath.c_str(), nullptr);
    const ppu_iso_entry* e = (st == PPU_ISO_OK || st == PPU_ISO_ERR_NEED_KEY) ? iso_find_eboot(&iso) : nullptr;
    if (e && ppu_iso_read(&iso, e, 0, c.magic, 20) == 20) {
        c.verdict = xbox::ui::ClassifyMagic(c.magic);
    }
    out.needKey = st == PPU_ISO_ERR_NEED_KEY;
    if (c.verdict == xbox::ui::EbootVerdict::EncryptedSelf && st == PPU_ISO_OK) {
        /* A retail disc carries an encrypted SELF EBOOT.BIN. A decrypted EBOOT.elf beside the image or in LocalState
         * supplies the code; the image still supplies the data through PS3_ISO_PATH. */
        std::string companion;
        unsigned char magic[20] = {};
        if (companion_elf_for_iso(isoPath, localRoot, companion, magic)) {
            c.path = companion;
            std::memcpy(c.magic, magic, sizeof magic);
            c.verdict = xbox::ui::EbootVerdict::ValidElf;
            c.isoNote = "ISO + companion EBOOT.elf";
        } else {
            c.isoNote = "encrypted SELF in ISO: place decrypted EBOOT.elf next to .iso or in LocalState";
        }
    } else if (c.verdict == xbox::ui::EbootVerdict::ValidElf) {
        c.isoNote = "game ELF inside the image";
    } else if (c.verdict == xbox::ui::EbootVerdict::EncryptedSelf) {
        c.isoNote = "encrypted SELF inside the image: decrypt it first";
    } else if (st == PPU_ISO_ERR_NEED_KEY) {
        c.isoNote = "encrypted image: place a .dkey beside it";
    } else if (st != PPU_ISO_OK) {
        c.isoNote = "image could not be opened (status " + std::to_string(st) + ")";
    } else {
        c.isoNote = "no EBOOT.elf or EBOOT.BIN in the image";
    }
    if (c.verdict == xbox::ui::EbootVerdict::ValidElf) out.titleId = iso_title_id(&iso);
    ppu_iso_close(&iso);
    bootlog("ds_boot: image probe %s -> %s (%s)", isoPath.c_str(),
            c.verdict == xbox::ui::EbootVerdict::ValidElf ? "ELF" :
            c.verdict == xbox::ui::EbootVerdict::EncryptedSelf ? "ENCRYPTED" : "not launchable",
            c.isoNote.c_str());
    return out;
}

/* Every image under the given roots, probed. An image is skipped when a folder copy of it is already in the
 * folder hits (its extracted EBOOT sits beside it), so the folder copy is the one used. */
static std::vector<IsoProbe> probe_iso_images(std::vector<std::string> const& roots, EbootScan const& folderHits,
                                              std::string const& localRoot) {
    std::vector<std::pair<std::string, uint64_t>> images;
    for (auto const& r : roots) find_iso_images(r, images);
    std::vector<std::string> seen;
    std::vector<IsoProbe> out;
    for (auto const& img : images) {
        const std::string key = xbox::paths::LowerAscii(img.first);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
        seen.push_back(key);
        bool folderCopy = false;
        for (auto const& comp : xbox::ui::CompanionEbootPathsForIso(img.first))
            for (auto const& h : folderHits.hits)
                if (_stricmp(ws2s(h.path).c_str(), comp.c_str()) == 0) folderCopy = true;
        if (folderCopy) {
            bootlog("ds_boot: image %s skipped: a folder copy of its EBOOT was found", img.first.c_str());
            continue;
        }
        out.push_back(probe_iso_image(img.first, img.second, localRoot));
    }
    return out;
}

/* The folder's verdict for the Y browser. Loose EBOOTs first; with no loose game ELF, the folder's top-level images.
 * A launchable image (plain, or an encrypted SELF paired with a companion EBOOT.elf) is ValidElf; an encrypted SELF
 * or an image that needs a .dkey is EncryptedSelf. */
xbox::ui::FolderStatus inspect_game_folder(std::string const& folder, std::string const& localRoot) {
    xbox::ui::FolderStatus result;
    bool foundSelf = false;
    for (std::string const& candidate : xbox::ui::ResolveEbootPathsForFolder(folder)) {
        unsigned char magic[20] = {};
        if (!app_read_elf_header(s2w(candidate), magic)) continue;
        if (xbox::ui::ClassifyMagic(magic) == xbox::ui::EbootVerdict::ValidElf) {
            result.verdict = xbox::ui::FolderVerdict::ValidElf;
            result.imagePath = candidate;
            return result;
        }
        if (!foundSelf && magic[0] == 'S' && magic[1] == 'C' && magic[2] == 'E' && magic[3] == 0) {
            result.verdict = xbox::ui::FolderVerdict::EncryptedSelf;
            result.imagePath = candidate;
            foundSelf = true;
        }
    }
    std::vector<std::pair<std::string, uint64_t>> images;
    find_iso_images(folder, images);
    for (auto const& img : images) {
        IsoProbe p = probe_iso_image(img.first, img.second, localRoot);
        if (p.cand.verdict == xbox::ui::EbootVerdict::ValidElf) {
            result.verdict = xbox::ui::FolderVerdict::ValidElf;
            result.imagePath = p.cand.path;
            return result;
        }
        if (!foundSelf && (p.cand.verdict == xbox::ui::EbootVerdict::EncryptedSelf || p.needKey)) {
            result.verdict = xbox::ui::FolderVerdict::EncryptedSelf;
            result.imagePath = img.first;
            foundSelf = true;
        }
    }
    return result;
}

/* A folder hit that is the bare companion EBOOT.elf of an image the probe paired (ISO + companion EBOOT.elf) is the
 * same game. It must not shadow the paired candidate, which carries isoPath, the note and the title. */
static bool shadowed_by_iso_pair(std::vector<IsoProbe> const& isos, std::string const& hitPath) {
    for (auto const& p : isos)
        if (!p.cand.isoPath.empty() && _stricmp(p.cand.path.c_str(), hitPath.c_str()) == 0) return true;
    return false;
}

/* Re-probes the storage roots and game images. Runs at Load and on every X
 * press, so a USB drive plugged in mid-session is found without a restart. */
void XboxShell::refresh_scan() {
    using xbox::ui::ScanResult;
    using xbox::ui::RootProbe;
    using xbox::ui::EbootCandidate;
    using Named = std::pair<std::string, std::string>;
    ScanResult s;

    /* Always keep the auto-discovery roots available: a saved custom folder
     * gets first refusal, but if it has disappeared or contains no recognized
     * ELF/SELF, the usual USB / Dev Mode / LocalState scan remains a fallback. */
    char usb_root[512] = "";
    uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
    auto autoRoots = [&]() {
        std::vector<Named> roots;
        if (usb_root[0]) roots.push_back({ "USB auto-discovery", usb_root });
        roots.push_back({ "E:\\", "E:\\" });
        roots.push_back({ "D:\\", "D:\\" });
        roots.push_back({ "D:\\DevelopmentFiles", "D:\\DevelopmentFiles" });
        if (!m_localRoot.empty()) roots.push_back({ "LocalState", m_localRoot });
        return roots;
    };
    std::vector<Named> activeRoots;
    if (!m_customGameFolder.empty()) activeRoots.push_back({ "Custom game folder", m_customGameFolder });
    else activeRoots = autoRoots();

    auto probeRoots = [&](std::vector<Named> const& roots) {
        for (auto const& n : roots) {
            RootProbe r;
            r.label = n.first;
            r.path = n.second;
            r.verdict = probe_root(s2w(n.second), r.error);
            s.roots.push_back(std::move(r));
        }
    };
    auto wideRoots = [](std::vector<Named> const& roots) {
        std::vector<std::wstring> out;
        for (auto const& n : roots) out.push_back(s2w(n.second));
        return out;
    };
    probeRoots(activeRoots);
    EbootScan found = scan_roots(wideRoots(activeRoots));
    /* Disc images (*.iso) in the same roots. A custom folder holding only an image still counts as a hit. */
    std::vector<std::string> activePaths;
    for (auto const& n : activeRoots) activePaths.push_back(n.second);
    std::vector<IsoProbe> isoFound = probe_iso_images(activePaths, found, m_localRoot);

    if (!m_customGameFolder.empty()) {
        ScanResult customOnly;
        for (auto const& h : found.hits) {
            if (shadowed_by_iso_pair(isoFound, ws2s(h.path))) continue;
            EbootCandidate c;
            c.path = ws2s(h.path); c.size = h.size;
            for (int k = 0; k < 20; k++) c.magic[k] = h.magic[k];
            c.verdict = xbox::ui::ClassifyMagic(c.magic);
            customOnly.candidates.push_back(std::move(c));
        }
        for (auto const& p : isoFound) customOnly.candidates.push_back(p.cand);
        xbox::ui::ClassifyScan(customOnly);
        if (customOnly.status == xbox::ui::GameStatus::NotFound) {
            std::vector<Named> fallback = autoRoots();
            bootlog("ds_boot: custom folder has no recognized ELF/SELF; trying auto-scan fallback");
            probeRoots(fallback);
            EbootScan autoFound = scan_roots(wideRoots(fallback));
            found.hits.insert(found.hits.end(), autoFound.hits.begin(), autoFound.hits.end());
            std::vector<std::string> fallbackPaths;
            for (auto const& n : fallback) fallbackPaths.push_back(n.second);
            std::vector<IsoProbe> autoIso = probe_iso_images(fallbackPaths, found, m_localRoot);
            isoFound.insert(isoFound.end(), autoIso.begin(), autoIso.end());
        }
    }

    for (auto const& h : found.hits) {
        if (shadowed_by_iso_pair(isoFound, ws2s(h.path))) continue;
        EbootCandidate c;
        c.path = ws2s(h.path);
        c.size = h.size;
        for (int k = 0; k < 20; k++) c.magic[k] = h.magic[k];
        c.verdict = xbox::ui::ClassifyMagic(c.magic);
        s.candidates.push_back(c);
    }
    for (auto const& p : isoFound) s.candidates.push_back(p.cand);
    xbox::ui::ClassifyScan(s);
    xbox::ui::AttachIsoToScan(s);
    if (!s.readyPath.empty()) {
        /* An image-backed ready candidate takes its title from the image's PARAM.SFO. */
        const IsoProbe* isoReady = nullptr;
        for (auto const& p : isoFound) if (p.cand.path == s.readyPath) isoReady = &p;
        std::vector<uint8_t> sfo;
        if (isoReady)
            s.titleId = isoReady->titleId;
        else if (app_read_bytes(s2w(xbox::ui::ParamSfoPathFor(s.readyPath)), sfo, 64 * 1024))
            s.titleId = xbox::ui::ParseSfoTitleId(sfo);
    }
    const char* status = s.status == xbox::ui::GameStatus::Ready ? "READY" :
        s.status == xbox::ui::GameStatus::Encrypted ? "ENCRYPTED" : "NOT FOUND";
    bootlog("ds_boot: scan -- %s, %zu root(s), %zu game image(s)%s",
        status, s.roots.size(), s.candidates.size(),
        m_customGameFolder.empty() ? " (auto-discovery)" : " (custom path first, auto fallback)");
    m_ui.SetScan(std::move(s));
    refresh_hardware();
}

void XboxShell::refresh_hardware() {
    xbox::ui::HardwareInfo h;
    h.tier = xbox::hw::TierName(m_tier);
    h.adapter = m_adapter.empty() ? std::string("unavailable") : m_adapter;
    h.width = m_outW;
    h.height = m_outH;
    h.refreshHz = m_outHz;
    h.ramBudgetMiB = xbox::hw::RamBudgetMiB(m_tier);
    h.safeModeCrashCount = m_safeModeCrashCount;
    h.logPath = bootlog_path();
    h.safeMode = m_safeMode;
    m_ui.SetHardware(std::move(h));
}

/* Brings up the D3D12 overlay on the backend's swap chain. The swap chain is
 * the same one the guest will present on later, so Shutdown() must run before
 * the guest starts (begin_launch). */
void XboxShell::start_overlay() {
    bootlog("ds_boot: start_overlay begin (D3D11On12 / Direct2D / DirectWrite)");
    void* dev = nullptr;
    void* q = nullptr;
    void* sc = nullptr;
    rsx_d3d12_backend_ui_handles(&dev, &q, &sc);
    bootlog("ds_boot: overlay backend handles device=%p queue=%p swapchain=%p (0x%08lX)",
            dev, q, sc, (unsigned long)((dev && q && sc) ? S_OK : E_POINTER));
    if (!dev || !q || !sc) {
        bootlog("ds_boot: UI overlay unavailable (backend has no device or swap chain)");
        return;
    }
    wchar_t modulePath[MAX_PATH]{};
    const DWORD moduleLength = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    const HRESULT moduleHr = moduleLength == 0 ? HRESULT_FROM_WIN32(GetLastError()) :
        (moduleLength >= MAX_PATH ? HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) : S_OK);
    bootlog("ds_boot: overlay GetModuleFileNameW: 0x%08lX", (unsigned long)moduleHr);
    if (FAILED(moduleHr)) {
        bootlog("ds_boot: cannot locate packaged UI assets (GetModuleFileNameW=%lu)", moduleLength);
        return;
    }
    std::wstring assetDirectory(modulePath, moduleLength);
    const size_t slash = assetDirectory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        bootlog("ds_boot: overlay package directory failed (0x%08lX)", (unsigned long)E_INVALIDARG);
        return;
    }
    assetDirectory.resize(slash);
    assetDirectory += L"\\Assets";
    auto ov = std::make_unique<xbox::ui::D3D12Overlay>();
    std::string err;
    if (!ov->Init(dev, q, sc, assetDirectory, err,
                  [](const char* message) { bootlog("%s", message); })) {
        bootlog("ds_boot: UI overlay init failed: %s", err.c_str());
        return;
    }
    m_adapter = ov->AdapterName();
    m_overlay = std::move(ov);
    bootlog("ds_boot: UI overlay up on %s", m_adapter.c_str());
}

void XboxShell::stop_graphics(std::string const& error) {
    if (m_graphicsStopped) return;
    m_graphicsStopped = true;
    bootlog("ds_boot: graphics stopped; launch blocked: %s", error.c_str());
    m_ui.SetLaunchError("Graphics unavailable. Restart the app; see ds_boot_export.log.");
    export_boot_log(); /* automatic: a dead overlay must not hide diagnostics */
}

bool XboxShell::recover_graphics() {
    if (m_graphicsStopped || m_graphicsRecoveryUsed) {
        stop_graphics("graphics recovery retry cap reached");
        return false;
    }
    m_graphicsRecoveryUsed = true;
    const int reason = rsx_d3d12_backend_device_status();
    bootlog("ds_boot: graphics recovery 1/1 on UI thread, device=0x%08X", static_cast<unsigned>(reason));
    if (m_overlay) {
        if (!m_overlay->Shutdown() && reason >= 0) {
            stop_graphics("overlay GPU drain failed; refusing unsafe handoff");
            return false;
        }
        m_overlay.reset();
    }
    /* RESET is recreated without GPU waits. Unknown removal/HUNG is never
     * destructed; fail closed and keep the dispatcher/log export available. */
    if (rsx_d3d12_backend_recover() != 0) {
        stop_graphics("D3D12 recovery failed or removal is not safely recoverable RESET");
        return false;
    }
    start_overlay();
    if (!(m_overlay && m_overlay->Ready())) {
        stop_graphics("overlay reinitialization failed");
        return false;
    }
    return true;
}

/* The one place the guest starts. Called only from Run, on a player's Launch
 * press, so nothing presents before it. */
void XboxShell::begin_launch(std::string const& eboot, bool diagnostic) {
    if (m_launched || m_graphicsStopped) return;
    if (rsx_d3d12_backend_device_status() < 0 && !recover_graphics()) return;
    if (!m_overlay || !m_overlay->Ready()) {
        bootlog("ds_boot: ERROR launch blocked: UI overlay unavailable; staying in Launcher Home");
        return;
    }
    unsigned char header[20] = {};
    const bool headerRead = xbox::ui::IsIsoFilename(eboot) ? iso_eboot_header(eboot, header)
                                                           : app_read_elf_header(s2w(eboot), header);
    if (!headerRead ||
        xbox::ui::ClassifyMagic(header) != xbox::ui::EbootVerdict::ValidElf) {
        bootlog("ds_boot: ERROR launch blocked: image is not a PS3 PPC64 big-endian ELF");
        return;
    }
    bootlog("ds_boot: launch requested -> %s", eboot.c_str());

    m_dryRun = diagnostic || ds_boot_lifted_function_count() == 0;
    if (m_dryRunAttempted) {
        /* bootlog is write-through (FlushFileBuffers per line): without this
         * line a deliberately blocked repeat launch leaves the log ending at
         * "launch requested" -- byte-for-byte the signature of a crash at
         * launch (Series S session 2026-12-10 ended on exactly that line). */
        bootlog("ds_boot: launch blocked -- one-shot dry-run already attempted "
                "(lifted_functions=%llu); restart the app to test again",
                (unsigned long long)ds_boot_lifted_function_count());
        m_ui.SetLaunchError("Dry-run already attempted. Restart the app before another launch.");
        return;
    }
    _putenv_s("PS3_HARDWARE_DRY_RUN", m_dryRun ? "1" : "0");
    if (setup_filesystem_and_env(eboot) != 0) {
        bootlog("ds_boot: launch cancelled -- setup failed (see the lines above)");
        m_ui.SetLaunchError("Guest setup failed. See ds_boot.log in LocalState for the exact step.");
        return;
    }
    if (m_dryRun) bootlog("ds_boot: Full Hardware Dry-Run selected (no PPU dispatch)");
    else bootlog("ds_boot: static PPU execution selected lifted_functions=%llu", ds_boot_lifted_function_count());

    /* Finish overlay work, then resync the actual current backbuffer BEFORE
     * creating/resuming the worker. A dead device is never handed to RSX. */
    if (!m_overlay->Shutdown()) { stop_graphics("overlay drain failed before handoff"); return; }
    if (rsx_d3d12_resync_swapchain() != 0) {
        if (!recover_graphics()) return;
        if (!m_overlay->Shutdown()) { stop_graphics("recovered overlay drain failed"); return; }
        if (rsx_d3d12_resync_swapchain() != 0) {
            stop_graphics("swapchain unhealthy after capped recovery");
            return;
        }
    }
    bootlog("ds_boot: UI overlay released; swapchain resynced and device healthy");
    SetUnhandledExceptionFilter(boot_seh_filter);
    m_bootPath = eboot;
    m_bootDone = false;
    m_bootThread = CreateThread(nullptr, 8 * 1024 * 1024, guest_thread_entry, this,
                                STACK_SIZE_PARAM_IS_A_RESERVATION | CREATE_SUSPENDED, nullptr);
    if (!m_bootThread) {
        bootlog("ds_boot: ERROR CreateThread(8 MiB reserve) failed win32=%lu", (unsigned long)GetLastError());
        start_overlay();
        m_ui.SetLaunchError("Could not create the guest thread. See ds_boot.log.");
        return;
    }

    /* Arm the crash-loop guard BEFORE guest code runs: if the process dies
     * from here on, the next launch finds the marker and knows this launch
     * never got healthy. */
    if (m_bootGuard) {
        m_bootGuard->Arm("guest_entry");
        bootlog("ds_boot: boot guard armed (safe mode if the next launch finds it)");
    }

    if (m_dryRun) m_dryRunAttempted = true;
    m_launched = true;
    bootlog("ds_boot: starting ds_boot_main on an 8 MiB reserved-stack thread");
    if (ResumeThread(m_bootThread) == (DWORD)-1) {
        bootlog("ds_boot: FATAL ResumeThread failed win32=%lu", (unsigned long)GetLastError());
        TerminateProcess(GetCurrentProcess(), 1);
    }
}

DWORD XboxShell::run_boot_thread() {
    signal(SIGABRT, boot_abort_signal);
    ULONG guarantee = 64 * 1024;
    if (!SetThreadStackGuarantee(&guarantee))
        bootlog("ds_boot: SetThreadStackGuarantee failed win32=%lu", (unsigned long)GetLastError());
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bootlog("ds_boot: boot worker CoInitializeEx(MTA) hr=0x%08X", static_cast<unsigned>(apartment));
    if (FAILED(apartment)) {
        m_bootRc = -1;
        m_bootDone = true;
        return static_cast<DWORD>(-1);
    }
    // S_OK and S_FALSE each own one matching CoUninitialize, including throws.
    struct BootApartment { ~BootApartment() { CoUninitialize(); } } bootApartment;
    try {
        char arg0[] = "DemonsSoulsRecomp";
        std::string a1 = m_bootPath;
        char* argv[] = { arg0, a1.data(), nullptr };
        m_bootRc = ds_boot_main(2, argv);
        bootlog("ds_boot: ds_boot_main returned %d", m_bootRc.load());
    } catch (winrt::hresult_error const& e) {
        char msg[512];
        WideCharToMultiByte(CP_ACP, 0, e.message().c_str(), -1, msg, sizeof msg, nullptr, nullptr);
        bootlog("ds_boot: ds_boot_main threw hresult 0x%08X: %s",
                static_cast<unsigned>(e.code().value), msg);
        m_bootRc = -1;
    } catch (std::exception const& e) {
        bootlog("ds_boot: ds_boot_main threw: %s", e.what());
        m_bootRc = -1;
    } catch (...) {
        bootlog("ds_boot: ds_boot_main threw an unknown exception");
        m_bootRc = -1;
    }
    m_bootDone = true;
    return static_cast<DWORD>(m_bootRc.load());
}

DWORD WINAPI XboxShell::guest_thread_entry(void* self) {
    __try {
        return static_cast<XboxShell*>(self)->run_boot_thread();
    } __except (boot_seh_filter(GetExceptionInformation())) {
        /* Do not unwind corrupted emulator/GPU state after a fatal fault. */
        TerminateProcess(GetCurrentProcess(), GetExceptionCode());
        return GetExceptionCode();
    }
}

/* Round 77: the telemetry worker publishes the App Mode limit (MiB, 0 = not known yet); the UI thread applies it. */
static std::atomic<uint64_t> g_appMemoryLimitMiB{0};

/* This worker owns no XboxShell pointer: teardown may time out without leaving
 * it dereferencing a destroyed view. MemoryManager can block, so never invoke
 * it from the CoreWindow/present thread. No affinity API is assumed available
 * in AppContainer; the OS schedules this below-normal worker. */
static DWORD WINAPI memory_telemetry_thread(void* stop_handle) {
    HANDLE stop = static_cast<HANDLE>(stop_handle);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(apartment)) {
        bootlog("[telemetry] MTA init failed hr=0x%08X", static_cast<unsigned>(apartment));
        return 1;
    }
    unsigned samples = 0, threshold = 0;
    uint64_t peak = 0;
    for (;;) {
        try {
            uint64_t usage = winrt::Windows::System::MemoryManager::AppMemoryUsage();
            uint64_t limit = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
            g_appMemoryLimitMiB.store(limit >> 20, std::memory_order_relaxed);
            if (usage > peak) peak = usage;
            unsigned level = peak >= 4608ull * 1024 * 1024 ? 2 :
                             peak >= 4096ull * 1024 * 1024 ? 1 : 0;
            if (samples++ % 5 == 0 || level > threshold) {
                bootlog("[telemetry] commit=%llu MiB peak=%llu MiB limit=%llu MiB SeriesS_ceiling=5120 MiB milestones=0x%X lifted_functions=%llu",
                        static_cast<unsigned long long>(usage / (1024 * 1024)),
                        static_cast<unsigned long long>(peak / (1024 * 1024)),
                        static_cast<unsigned long long>(limit / (1024 * 1024)),
                        g_bootMilestones.load(),
                        static_cast<unsigned long long>(ds_boot_lifted_function_count()));
                threshold = level;
            }
        } catch (winrt::hresult_error const& e) {
            bootlog("[telemetry] memory query failed hr=0x%08X", static_cast<unsigned>(e.code().value));
            break;
        } catch (...) {
            bootlog("[telemetry] memory query failed");
            break;
        }
        if (WaitForSingleObject(stop, 2000) != WAIT_TIMEOUT) break;
    }
    CoUninitialize();
    return 0;
}

void XboxShell::Run() {
    bootlog("ds_boot: Run");
    m_ui.SetDryRunMode(ds_boot_lifted_function_count() == 0);

    if (!m_window) {
        bootlog("ds_boot: ERROR no CoreWindow; guest launch blocked");
        bootlog("ds_boot: Run returning with no window");
        return;
    }

    if (!(m_overlay && m_overlay->Ready())) {
        bootlog("ds_boot: ERROR UI overlay unavailable -- staying in Launcher Home; guest launch blocked");
    }

    /* Pump the CoreWindow dispatcher and read input on the UI thread. Before
     * launch, this loop draws the setup UI. After launch, it only pumps and
     * runs the guard's healthy-frame timer until the guest returns. */
    try {
        uint64_t lastLogMs = 0;
        bool appModeApplied = false;   /* Round 77: App Mode warning, applied once on the UI thread */
        while (!m_quit) {
            if (!appModeApplied) {
                if (uint64_t const mib = g_appMemoryLimitMiB.load(std::memory_order_relaxed)) {
                    appModeApplied = true;
                    m_ui.SetAppMemoryLimitMiB(mib);
                    if (xbox::ui::IsAppModeMemoryLimit(mib))
                        bootlog("ds_boot: App Mode memory limit %llu MiB (under 2048 MiB); Home shows the warning", static_cast<unsigned long long>(mib));
                }
            }
            m_window.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);

            if (m_launched) {
                int requested = 1;
                if (m_dryRun && g_rsxPrepare.compare_exchange_strong(requested, 2)) {
                    bool healthy = rsx_d3d12_backend_device_status() >= 0;
                    if (!healthy) healthy = recover_graphics();
                    if (healthy && m_overlay && m_overlay->Ready()) healthy = m_overlay->Shutdown();
                    healthy = healthy && rsx_d3d12_resync_swapchain() == 0;
                    int processing = 2;
                    g_rsxPrepare.compare_exchange_strong(processing, healthy ? 3 : 4);
                }
                if (m_bootDone) {
                    if (!m_dryRun) break;
                    if (WaitForSingleObject(m_bootThread, 0) != WAIT_OBJECT_0) { Sleep(1); continue; }
                    CloseHandle(m_bootThread); m_bootThread = nullptr;
                    m_launched = false;
                    if (m_bootGuard) m_bootGuard->Clear();
                    export_boot_log();
                    if (rsx_d3d12_backend_device_status() < 0) recover_graphics();
                    else start_overlay();
                    m_ui.SetDryRunResult(m_bootRc == 0);
                    continue;
                }

                /* Disarm the crash-loop guard once the title has survived long
                 * enough to be considered healthy. This has to happen on a timer
                 * rather than on ds_boot_main returning: the guest runs for the
                 * whole session and only returns when the player quits, so a
                 * returning main is not the healthy signal -- a session that
                 * simply kept running is. */
                if (m_bootGuard && m_bootGuard->Armed()) {
                    m_bootGuard->TickHealthyFrame(15000);
                    if (!m_bootGuard->Armed()) {
                        bootlog("ds_boot: healthy for 15 s -- crash-loop guard disarmed");
                        if (m_safeMode) {
                            m_safeMode = false;
                            bootlog("ds_boot: leaving safe mode on the next launch");
                        }
                    }
                }
                Sleep(1);
                continue;
            }

            if (m_graphicsStopped || !m_overlay || !m_overlay->Ready()) {
                /* Inert fallback: never launch through an invisible/dead UI.
                 * Auto-export already ran; View can refresh the export. */
                const uint32_t presses = m_input.Update(read_input(m_window), GetTickCount64());
                if (presses & xbox::ui::kBtnView) export_boot_log();
                Sleep(16);
                continue;
            }
            if (!m_firstFramePresented) {
                std::string error;
                if (!m_overlay->DrawFrame(m_ui, GetTickCount64(), error)) {
                    bootlog("ds_boot: bootstrap frame failed: %s", error.c_str());
                    recover_graphics();
                    continue;
                }
                m_firstFramePresented = true;
                bootlog("ds_boot: Frame 1 presented; now loading preferences and scanning EBOOT roots");
                m_telemetryStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (m_telemetryStop) {
                    m_telemetryThread = CreateThread(nullptr, 0, memory_telemetry_thread, m_telemetryStop, 0, nullptr);
                    if (!m_telemetryThread) { CloseHandle(m_telemetryStop); m_telemetryStop = nullptr; }
                }
                if (!m_telemetryThread) bootlog("[telemetry] worker start failed win32=%lu", (unsigned long)GetLastError());
                load_persisted_preferences();
                refresh_scan();
                m_input.Reset(read_input(m_window));
                /* Direct boot (owner request 2026-12-12): with the persisted
                 * option on and a valid image ready, start the guest right
                 * after the first frame -- the launcher never shows. The
                 * in-game L3+R3 menu turns the option off (applied + persisted
                 * from the frame loop; effective on the next launch). */
                if (m_ui.settings().directBoot &&
                    m_ui.scan().status == xbox::ui::GameStatus::Ready &&
                    !m_ui.scan().readyPath.empty()) {
                    bootlog("ds_boot: direct boot -> %s", m_ui.scan().readyPath.c_str());
                    begin_launch(m_ui.scan().readyPath, false);
                }
                continue;
            }
            const uint64_t now = GetTickCount64();
            const uint32_t held = read_input(m_window);
            const uint32_t presses = m_input.Update(held, now);
            for (int i = 0; i < xbox::ui::kBtnCount; i++) {
                const uint32_t bit = 1u << i;
                if (!(presses & bit)) continue;
                const uint32_t screenBefore = m_ui.screenRevision();
                const auto effect = m_ui.Apply(xbox::ui::ActionForBit(bit));
                using Effect = xbox::ui::UiModel::Effect;
                if (effect == Effect::Launch || effect == Effect::HardwareDryRun) {
                    begin_launch(m_ui.scan().readyPath, effect == Effect::HardwareDryRun);
                    break;
                }
                if (effect == Effect::Rescan) refresh_scan();
                else if (effect == Effect::BrowserOpen) refresh_browser(m_ui.browserPath());
                else if (effect == Effect::BrowserEnter) {
                    const std::string selected = m_ui.BrowserEntryPath();
                    auto const& entries = m_ui.browserEntries();
                    if (!entries.empty() && m_ui.browserFocus() < (int)entries.size() &&
                        entries[(size_t)m_ui.browserFocus()].accessible && !selected.empty()) {
                        refresh_browser(selected);
                    } else {
                        bootlog("ds_boot: browser cannot enter selected folder");
                    }
                } else if (effect == Effect::BrowserUp) {
                    refresh_browser(xbox::ui::ParentFolderPath(m_ui.browserPath()));
                } else if (effect == Effect::ChooseFolder) {
                    const std::string selected = m_ui.BrowserSelectionPath();
                    if (!selected.empty()) {
                        persist_game_path(selected);
                        m_ui.CompleteBrowserSelection();
                        refresh_scan();
                    }
                } else if (effect == Effect::ClearSavedPath) {
                    clear_saved_game_path();
                } else if (effect == Effect::ExportLogs) {
                    export_boot_log();
                } else if (effect == Effect::ClearShaderCache) {
                    clear_shader_cache();
                } else if (effect == Effect::BackupSaves) {
                    backup_saves();
                } else if (effect == Effect::RestoreSaves) {
                    restore_saves();
                } else if (effect == Effect::SettingsChanged) {
                    persist_preferences();
                } else if (effect == Effect::SaveDesIni) {
                    save_des_ini();
                }
                if (m_ui.screenRevision() != screenBefore) {
                    /* Do not replay another held edge from this frame on the
                     * destination view, and require release before it can fire
                     * there again. */
                    m_input.Reset(held);
                    break;
                }
            }
            /* In-game L3+R3 menu action: apply + persist "direct boot off"
             * here (the shell owns settings.ini; cellPad only raises the
             * request flag). */
            if (g_ds_menu_direct_boot_off_request) {
                g_ds_menu_direct_boot_off_request = 0;
                if (m_ui.DisableDirectBoot()) {
                    persist_preferences();
                    bootlog("ds_boot: in-game menu disabled direct boot (effective next launch)");
                }
            }
            if (m_launched) continue;

            if (m_ui.tab() == xbox::ui::Tab::System && now - lastLogMs >= 1000) {
                m_ui.SetLogTail(bootlog_tail(40));
                lastLogMs = now;
            }

            if (m_overlay && m_overlay->Ready()) {
                std::string err;
                if (!m_overlay->DrawFrame(m_ui, now, err)) {
                    bootlog("ds_boot: overlay frame failed: %s", err.c_str());
                    m_lastOverlayErr = err;
                    recover_graphics();
                }
            } else {
                Sleep(16);
            }
        }
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: dispatcher threw 0x%08X; leaving Run",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: dispatcher threw; leaving Run");
    }

    bootlog("ds_boot: Run leaving (bootDone=%d rc=%d quit=%d)",
            (int)m_bootDone.load(), m_bootRc.load(), (int)m_quit.load());
}

/* ---- PLM ---------------------------------------------------------------- */
//
// UWP gives five seconds from the Suspending event before the process is
// frozen. Keep this path bounded: silence rumble/audio, ask DXGI to trim its
// allocations, record the event, and complete the deferral. Save writes use
// the atomic/flush-through writer in cellSaveData; this callback does not start
// new blocking USB I/O or pretend that the guest thread is a save barrier.
void XboxShell::on_suspending(winrt::Windows::ApplicationModel::SuspendingEventArgs const& args) {
    auto deferral = args.SuspendingOperation().GetDeferral();
    bootlog("ds_boot: Suspending -- deferral taken");

    zero_rumble();
    cellAudio_host_suspend();
    if (!(m_overlay && m_overlay->Trim())) rsx_d3d12_backend_trim();
    if (m_window) m_input.Reset(read_input(m_window));
    else m_input.Reset();

    /* The boot guard disarms on a healthy frame counter, not on suspend: a
     * suspend during boot must still count as "did not get healthy" so a
     * crash loop is detected. All bootlog lines are flushed as they are written. */
    bootlog("ds_boot: audio stopped, DXGI Trim attempted; completing Suspending deferral");
    deferral.Complete();
}

void XboxShell::on_resuming() {
    bootlog_open();
    bootlog("ds_boot: Resuming");
    cellAudio_host_resume();
    /* Suppress buttons held through the Guide/suspend until they are released;
     * the next new press is then a clean rising edge. */
    if (m_window) m_input.Reset(read_input(m_window));
    else m_input.Reset();
}

void XboxShell::zero_rumble() {
    /* The input layer owns the pad handles; this is its public entry point for
     * "drop all vibration now" (libs/input/cellPad.{c,h}). */
    cellPad_silence_all_rumble();
}

void XboxShell::Uninitialize() {
    bootlog("ds_boot: Uninitialize");
    if (m_telemetryThread) {
        SetEvent(m_telemetryStop);
        if (WaitForSingleObject(m_telemetryThread, 2000) == WAIT_OBJECT_0) {
            CloseHandle(m_telemetryStop);
        } else {
            // Keep the stop event alive for a worker blocked inside WinRT.
            bootlog("[telemetry] worker still blocked during teardown");
        }
        CloseHandle(m_telemetryThread);
        m_telemetryThread = nullptr;
        m_telemetryStop = nullptr;
    }

    uncache_gamepads();
    /* Revoke lifecycle callbacks before device teardown: a late Suspending
     * event must not call Trim on a device being released. */
    try {
        if (m_suspendingToken) { CoreApplication::Suspending(m_suspendingToken); m_suspendingToken = {}; }
        if (m_resumingToken)   { CoreApplication::Resuming(m_resumingToken);     m_resumingToken = {}; }
        if (m_backRequestedToken) {
            ::SystemNavigationManager::GetForCurrentView().BackRequested(m_backRequestedToken);
            m_backRequestedToken = {};
        }
    } catch (...) { /* the framework is going away; nothing to report to */ }

    /* Ask the frame clock to stop presenting and go idle, then give its ~4 ms
     * loop a moment to see the quit before the backend releases the device. */
    if (m_overlay) m_overlay->Shutdown();   /* no-op after launch */
    rsx_d3d12_backend_request_quit();
    Sleep(30);
    rsx_d3d12_backend_shutdown();

    if (m_window) {
        try { if (m_sizeChangedToken) m_window.SizeChanged(m_sizeChangedToken); } catch (...) {}
        m_window = nullptr;
    }

    /* If the guest never exits, do not block the shell teardown forever: the
     * app is going away either way. */
    if (m_bootThread) {
        const DWORD result = WaitForSingleObject(m_bootThread, 2000);
        if (result != WAIT_OBJECT_0) bootlog("ds_boot: boot thread did not finish before teardown (wait=%lu)", result);
        CloseHandle(m_bootThread);
        m_bootThread = nullptr;
    }

    bootlog("ds_boot: uninitialized (boot rc %d)", m_bootRc.load());
}

/* ------------------------------------------------------ filesystem + env */

/* USB side folders for mods and HD texture packs. These are read-only inputs: the game files stay untouched.
 * The game root is checked first. A root that is PS3_GAME\ or USRDIR\ also checks the folder beside PS3_GAME. */
static std::string side_last_component_lower(std::string const& p) {
    size_t const k = p.find_last_of("\\/");
    std::string s = (k == std::string::npos) ? p : p.substr(k + 1);
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
static std::string side_parent(std::string const& p) {
    size_t const k = p.find_last_of("\\/");
    return (k == std::string::npos) ? std::string() : p.substr(0, k);
}
static bool side_is_dir(std::string const& p) {
    bool isDir = false;
    return !p.empty() && app_path_info(s2w(p), isDir) && isDir;
}
static std::string find_side_folder(std::string const& gameRoot, char const* sub) {
    if (gameRoot.empty()) return {};
    std::string const first = gameRoot + "\\" + sub;
    if (side_is_dir(first)) return first;
    std::string r = gameRoot;
    while (!r.empty() && (r.back() == '\\' || r.back() == '/')) r.pop_back();
    if (side_last_component_lower(r) == "usrdir") r = side_parent(r);       /* -> PS3_GAME */
    if (side_last_component_lower(r) == "ps3_game") {
        std::string const beside = side_parent(r) + "\\" + sub;             /* folder beside PS3_GAME */
        if (side_parent(r).size() && side_is_dir(beside)) return beside;
    }
    return {};
}

extern "C" void rsx_d3d12_start_pso_prewarm(void);   /* rsx_d3d12_backend.c, Round 43 */

/* ---------------------------------------------------- built-in Arabic overlay (PS3_LANG=ar)
 * The overlay is built once into LocalState\lang_ar and read by ppu_fs.cpp as DES_LANG_DIR. Nothing is written to the
 * USB game folder or the .iso. Every file access here is AppContainer-legal: CreateFile2FromAppW,
 * CreateDirectoryFromAppW and GetFileAttributesExFromAppW. A failure logs once and the launch stays English. */

namespace {

constexpr size_t kArabicPackMaxBytes   = size_t(2) << 20;     /* the pack is about 226 KB; anything larger is refused */
constexpr size_t kArabicSourceMaxBytes = size_t(512) << 20;   /* one USRDIR file (a msgbnd is a few MB) */
constexpr char const* kLangDirName     = "lang_ar";

/* Folder of the running exe: the package root that holds Assets\ (the same root export_install_font_path uses). */
std::wstring package_root_w() {
    wchar_t exe[MAX_PATH * 4] = {0};
    const DWORD cap = (DWORD)(sizeof exe / sizeof exe[0]);
    const DWORD n = GetModuleFileNameW(nullptr, exe, cap);
    if (n == 0 || n >= cap) return std::wstring();
    const std::wstring dir(exe, n);
    const size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : dir.substr(0, cut);
}

/* A USRDIR-relative path ("MSG/NA_ENGLISH/menu.msgbnd") under a Windows folder, with '\' separators. */
std::wstring join_rel_w(std::wstring base, std::string const& rel) {
    if (!base.empty() && base.back() != L'\\' && base.back() != L'/') base.push_back(L'\\');
    for (char c : rel) base.push_back(c == '/' ? L'\\' : static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return base;
}

/* Reads a whole file through CreateFile2FromAppW. False when it cannot be opened or is larger than cap. */
bool app_read_capped(std::wstring const& p, std::vector<uint8_t>& out, size_t cap) {
    if (!app_read_bytes(p, out, cap + 1)) { out.clear(); return false; }
    if (out.size() > cap) { out.clear(); return false; }
    return true;
}

/* Writes a whole file through CreateFile2FromAppW(CREATE_ALWAYS). */
bool app_write_bytes(std::wstring const& p, std::vector<uint8_t> const& data) {
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(p.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, &params);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    size_t done = 0;
    while (ok && done < data.size()) {
        DWORD const want = static_cast<DWORD>(std::min<size_t>(data.size() - done, size_t(1) << 20));
        DWORD wrote = 0;
        ok = WriteFile(h, data.data() + done, want, &wrote, nullptr) != FALSE && wrote == want;
        done += wrote;
    }
    ok = (CloseHandle(h) != FALSE) && ok;
    return ok;
}

/* The pack's CRC32 (header bytes 12..15, little-endian), after ArabicPack::Load has checked it. */
bool load_arabic_pack(xbox::arabic::ArabicPack& pack, uint32_t& packCrc) {
    std::wstring const path = package_root_w() + L"\\Assets\\arabic\\arabic_pack.bin";
    std::vector<uint8_t> bytes;
    if (!app_read_capped(path, bytes, kArabicPackMaxBytes) || bytes.size() < 16) {
        bootlog("ds_boot: Arabic pack missing or unreadable: %s", narrow(path).c_str());
        return false;
    }
    std::string err;
    if (!xbox::arabic::ArabicPack::Load(bytes.data(), bytes.size(), pack, &err)) {
        bootlog("ds_boot: Arabic pack rejected: %s", err.c_str());
        return false;
    }
    packCrc = uint32_t(bytes[12]) | uint32_t(bytes[13]) << 8 | uint32_t(bytes[14]) << 16 | uint32_t(bytes[15]) << 24;
    return true;
}

/* Source files: the loose USRDIR under the disc root (PS3_GAME\USRDIR\<rel>), else the root itself (<rel>). */
xbox::arabic::SourceReader folder_source(std::wstring const& usrdir, std::wstring const& root) {
    xbox::arabic::SourceReader src;
    src.read = [usrdir, root](std::string const& rel, xbox::arabic::Bytes& out) {
        if (app_read_capped(join_rel_w(usrdir, rel), out, kArabicSourceMaxBytes)) return true;
        return app_read_capped(join_rel_w(root, rel), out, kArabicSourceMaxBytes);
    };
    src.exists = [usrdir, root](std::string const& rel) {
        return app_file_exists(join_rel_w(usrdir, rel)) || app_file_exists(join_rel_w(root, rel));
    };
    return src;
}

/* Output files go under LocalState\lang_ar only. Parent folders are created leaf-first. */
xbox::arabic::OverlayWriter overlay_writer(std::wstring const& base) {
    return [base](std::string const& rel, xbox::arabic::Bytes const& data) {
        std::wstring const full = join_rel_w(base, rel);
        size_t const cut = full.find_last_of(L'\\');
        if (cut != std::wstring::npos && !make_dirs_leaf_first(full.substr(0, cut))) return false;
        return app_write_bytes(full, data);
    };
}

/* Size of the source the overlay was built from: the .iso itself, or the USRDIR menu.drb of a loose folder (0 if none). */
uint64_t arabic_source_size(std::string const& isoPath, std::wstring const& usrdir, std::wstring const& root) {
    bool isDir = false;
    uint64_t size = 0;
    if (!isoPath.empty()) return app_path_info(s2w(isoPath), isDir, &size) ? size : 0;
    if (app_path_info(join_rel_w(usrdir, "MENU/menu.drb"), isDir, &size) && !isDir) return size;
    if (app_path_info(join_rel_w(root, "MENU/menu.drb"), isDir, &size) && !isDir) return size;
    return 0;
}

/* Builds, or reuses, LocalState\lang_ar: the Arabic text (wantArabic) and / or the Xbox pad's button sprites
 * (wantXboxButtons). outLangDir is set only on success. Returns false (no overlay: the launch stays on the disc) otherwise. */
bool prepare_arabic_overlay(std::string const& isoPath, std::string const& vfsRoot, std::string const& localRoot,
                            bool wantArabic, bool wantXboxButtons, std::string& outLangDir) {
    outLangDir.clear();
    if (localRoot.empty()) {
        bootlog("ds_boot: Arabic overlay FAILED: no LocalState folder");
        return false;
    }
    xbox::arabic::ArabicPack pack;
    uint32_t packCrc = 0;
    if (!load_arabic_pack(pack, packCrc)) {
        bootlog("ds_boot: Arabic overlay FAILED: pack not loaded; launching English");
        return false;
    }

    std::string const langDir = localRoot + "\\" + kLangDirName;
    std::wstring const langW = s2w(langDir);
    std::wstring const usrdir = s2w(vfsRoot) + L"\\PS3_GAME\\USRDIR";
    std::wstring const root = s2w(vfsRoot);
    std::string const sourceId = isoPath.empty() ? vfsRoot : isoPath;
    char crcHex[16];
    snprintf(crcHex, sizeof crcHex, "%08x", static_cast<unsigned>(packCrc));
    /* ar=<0|1>|pad=<xbox|ps3> keeps the four combinations (en/ar) x (xbox/ps3) apart: a switch rebuilds or hits cache. */
    /* The stamp names the build that was actually written, so a fallback build (Xbox buttons dropped) is keyed as pad=ps3. */
    auto stampFor = [&](bool xbox) {
        return std::string(crcHex) + "|" + sourceId + "|" + std::to_string(arabic_source_size(isoPath, usrdir, root)) +
               (wantArabic ? "|ar=1" : "|ar=0") + (xbox ? "|pad=xbox" : "|pad=ps3");
    };
    std::string stamp = stampFor(wantXboxButtons);

    /* Cache hit: the stamp matches, and the file this mode writes (menu.drb with Arabic, else menu.tpf) is there. */
    std::vector<uint8_t> have;
    wchar_t const* const sentinel = wantArabic ? L"\\MENU\\menu.drb" : L"\\MENU\\menu.tpf";
    bool const drbPresent = app_file_exists(langW + sentinel) || app_file_exists(langW + sentinel + std::wstring(L".dcx"));
    if (drbPresent && app_read_capped(langW + L"\\PACK_STAMP.txt", have, 4096)) {
        std::string got(have.begin(), have.end());
        while (!got.empty() && (got.back() == '\r' || got.back() == '\n')) got.pop_back();
        if (got == stamp) {
            outLangDir = langDir;
            bootlog("ds_boot: overlay cache hit -> %s (ar=%d pad=%s)", langDir.c_str(), wantArabic ? 1 : 0,
                    wantXboxButtons ? "xbox" : "ps3");
            return true;
        }
    }

    if (!make_dirs_leaf_first(langW)) {
        bootlog("ds_boot: Arabic overlay FAILED: cannot create %s", langDir.c_str());
        return false;
    }
    /* A stale stamp is emptied first, so an interrupted build never matches on the next launch (an empty stamp never does). */
    app_write_bytes(langW + L"\\PACK_STAMP.txt", std::vector<uint8_t>());

    auto build = [&](xbox::arabic::PatchOptions const& o, xbox::arabic::PatchResult& r, std::string& e) -> bool {
        if (isoPath.empty())
            return xbox::arabic::BuildArabicOverlay(pack, folder_source(usrdir, root), overlay_writer(langW), o, r, &e);
        ppu_iso iso;
        std::memset(&iso, 0, sizeof iso);
        char const* dkey = getenv("PS3_ISO_DKEY");
        const int st = ppu_iso_open_file(&iso, isoPath.c_str(), (dkey && *dkey) ? dkey : nullptr);
        bool built = false;
        if (st != PPU_ISO_OK) {
            e = "image open status " + std::to_string(st);
        } else {
            built = xbox::arabic::BuildArabicOverlay(pack, xbox::arabic::MakeIsoSourceReader(&iso),
                                                     overlay_writer(langW), o, r, &e);
        }
        ppu_iso_close(&iso);   /* always, also after a failed open */
        return built;
    };

    xbox::arabic::PatchOptions opt;
    opt.applyArabic = wantArabic;
    opt.xboxButtons = wantXboxButtons;
    xbox::arabic::PatchResult res;
    std::string err;
    bool ok = build(opt, res, err);
    if (!ok && wantArabic && wantXboxButtons) {
        /* A texture the Xbox button patch does not understand must never take the Arabic translation down with it:
         * retry the text alone. The stamp then reads pad=ps3, and the next launch tries the buttons again. */
        bootlog("ds_boot: Xbox button patch failed (%s); retrying Arabic text only",
                err.empty() ? "build failed" : err.c_str());
        opt.xboxButtons = false;
        res = xbox::arabic::PatchResult{};
        err.clear();
        stamp = stampFor(false);
        ok = build(opt, res, err);
    }
    if (!ok) {
        bootlog("ds_boot: Arabic overlay FAILED: %s; launching English", err.empty() ? "build failed" : err.c_str());
        return false;
    }
    if (!app_write_bytes(langW + L"\\PACK_STAMP.txt", std::vector<uint8_t>(stamp.begin(), stamp.end()))) {
        bootlog("ds_boot: Arabic overlay FAILED: stamp not written; launching English");
        return false;
    }
    outLangDir = langDir;
    bootlog("ds_boot: overlay built -> %s (ar=%d pad=%s, %zu files, %zu strings)", langDir.c_str(), wantArabic ? 1 : 0,
            opt.xboxButtons ? "xbox" : "ps3", res.written.size(), res.strChanged[0] + res.strChanged[1]);
    return true;
}

} // namespace

namespace {

/* ---- Round 75: /dev_hdd1/cache reuse (xbox/hdd1_cache_stamp.h holds the pure stamp) ----
 * The stamp file sits beside the cache. Only AppContainer-legal calls: FindFirstFileExFromAppW, FindNextFileW,
 * FindClose, DeleteFileFromAppW, and the CreateFile2FromAppW helpers (app_read_capped / app_write_bytes). */
constexpr wchar_t kHdd1StampName[] = L"DES_OVERLAY_STAMP.txt";
constexpr int kHdd1ModsMaxDepth = 8;
constexpr size_t kHdd1ModsMaxFiles = 4096;

/* Lists every regular file under root\rel into out. A missing folder is an empty tree. False when a folder cannot be
 * listed or a limit is hit: the stamp is then untrusted, and the cache is treated as stale. */
bool hdd1_walk_mods(std::wstring const& root, std::wstring const& rel, int depth,
                    std::vector<xbox::hdd1::ModFileEntry>& out) {
    if (depth > kHdd1ModsMaxDepth) return false;
    std::wstring const dir = rel.empty() ? root : root + L"\\" + rel;
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
        FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        DWORD const err = GetLastError();
        return depth == 0 && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND);
    }
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        std::wstring const sub = rel.empty() ? std::wstring(fd.cFileName) : rel + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!hdd1_walk_mods(root, sub, depth + 1, out)) { ok = false; break; }
            continue;
        }
        if (out.size() >= kHdd1ModsMaxFiles) { ok = false; break; }
        xbox::hdd1::ModFileEntry e;
        e.rel = ws2s(sub);
        e.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        e.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        out.push_back(std::move(e));
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return ok;
}

/* Deletes every regular file directly inside cacheDir (index.dat, 00, 01, the stamp, ...). Subfolders are kept.
 * True when no delete failed. A file that is already gone counts as deleted. */
bool hdd1_clear_cache_files(std::wstring const& cacheDir) {
    WIN32_FIND_DATAW fd{};
    HANDLE const find = FindFirstFileExFromAppW((cacheDir + L"\\*").c_str(), FindExInfoBasic, &fd,
        FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!DeleteFileFromAppW((cacheDir + L"\\" + fd.cFileName).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
            ok = false;
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return ok;
}

/* Decides whether /dev_hdd1/cache may be reused, and sets DES_MODS_CACHE_SYNCED for ppu_fs.cpp:
 *   "1"  the cache is valid for the current language overlay and mods (kept, or cleared and re-stamped);
 *   "0"  it is not known to be valid. ppu_fs.cpp keeps refusing /dev_hdd1/cache reads (the old behaviour). */
void hdd1_cache_sync(std::string const& hdd1Root, std::string const& gameId) {
    _putenv_s("DES_MODS_CACHE_SYNCED", "0");   /* fail-safe until the check below has passed */
    if (hdd1Root.empty()) {
        bootlog("ds_boot: hdd1 cache sync skipped (no PS3_HDD1_ROOT)");
        return;
    }
    std::string const cacheDir = hdd1Root + "\\cache";
    if (!mkdirs(cacheDir)) {
        bootlog("ds_boot: hdd1 cache sync FAILED: cannot create %s; overlay cache reads stay refused", cacheDir.c_str());
        return;
    }
    std::wstring const cacheW = s2w(cacheDir);
    std::wstring const stampPath = cacheW + L"\\" + kHdd1StampName;

    /* The inputs: the language overlay's PACK_STAMP.txt, and every file under DES_MODS_DIR. */
    bool langSet = false;
    std::string langStamp;
    char const* const ld = getenv("DES_LANG_DIR");
    if (ld && *ld) {
        langSet = true;
        std::vector<uint8_t> b;
        if (app_read_capped(s2w(ld) + L"\\PACK_STAMP.txt", b, 4096)) langStamp.assign(b.begin(), b.end());
    }
    std::vector<xbox::hdd1::ModFileEntry> mods;
    bool modsOk = true;
    char const* const md = getenv("DES_MODS_DIR");
    if (md && *md) modsOk = hdd1_walk_mods(s2w(md), std::wstring(), 0, mods);
    std::string const expected = xbox::hdd1::BuildHdd1CacheStamp(langSet, langStamp, mods, gameId);

    std::vector<uint8_t> have;
    bool const matched = modsOk && app_read_capped(stampPath, have, 65536) &&
                         xbox::hdd1::Hdd1CacheStampMatches(expected, std::string(have.begin(), have.end()));
    if (matched) {
        _putenv_s("DES_MODS_CACHE_SYNCED", "1");
        bootlog("ds_boot: hdd1 cache synced (fast boot)");
        return;
    }

    /* First launch, or a mod, language or game change: clear the cache, then write the new stamp. The stamp is written
     * only after the clear succeeded, so a half-cleared cache never carries a valid stamp. */
    bool const cleared = modsOk && hdd1_clear_cache_files(cacheW);
    bool const wrote = cleared && app_write_bytes(stampPath, std::vector<uint8_t>(expected.begin(), expected.end()));
    if (cleared && wrote) {
        _putenv_s("DES_MODS_CACHE_SYNCED", "1");
        bootlog("ds_boot: hdd1 cache invalidated for overlay change (one-time rebuild)");
    } else {
        bootlog("ds_boot: hdd1 cache sync FAILED (mods %s, clear %s, stamp %s); overlay cache reads stay refused",
                modsOk ? "ok" : "unreadable", cleared ? "ok" : "failed", wrote ? "ok" : "not written");
    }
}

} // namespace

int XboxShell::setup_filesystem_and_env(std::string const& eboot_path) {
    persist_preferences();
    /* LocalState is always available and is the final storage fallback. The
     * selected game folder or discovered USB folder can hold durable data when
     * it contains the chosen EBOOT; the disc VFS root is derived separately. */
    std::string F;
    try {
        F = ws2s(std::wstring(ApplicationData::Current().LocalFolder().Path()));
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: LocalFolder threw 0x%08X", static_cast<unsigned>(e.code().value));
        return 1;
    }
    if (F.empty()) {
        bootlog("ds_boot: ERROR no local folder path");
        return 1;
    }
    bootlog("ds_boot: LocalFolder = %s", F.c_str());

    if (_chdir(F.c_str()) != 0)
        bootlog("ds_boot: chdir %s failed (continuing)", F.c_str());

    /* One append-only shared runtime log, visible from Device Portal while
     * running. Boot milestones never depend on the CRT stream succeeding. */
    const std::string runtimeLog = F + "\\ds_runtime.log";
    if (!redirect_runtime_log(runtimeLog)) {
        bootlog("ds_boot: ERROR runtime diagnostics unavailable; cancelling launch before releasing UI");
        return 1;
    }

    g_runtimeLogReady.store(true);
    export_install_font_path();   /* DES_MODMENU_FONT from the package root; des.ini below may override */
    apply_ini(F + "\\des.ini");
    /* First-launch defaults (Round 77). def() only fills keys des.ini left unset, so a user value always wins. */
    def("DES_RES", "1080p");
    def("DES_60FPS", "1");
    def("DES_HUD", "1");
    def("DES_MODMENU", "1");
    _putenv_s("DES_INI_PATH", (F + "\\des.ini").c_str());   /* Display page Save target */
    rsx_d3d12_on_game_launch();   /* DES_RES / DES_TEXPACK* now see the des.ini values */
    /* The runtime's default 64-KiB stdio buffers would hide the latest guest
     * lines from Device Portal until its timer fires. These shared log handles
     * are unbuffered; preserve that contract when ppu_run() initializes stdio. */
    _putenv_s("PS3_STDIO_UNBUFFERED", "1");

    /* USB root probing. The game's disc (EBOOT.elf) and saves may live on a USB
     * drive mounted by the Xbox Dev Mode host (e.g. E:\DemonsSouls). The
     * AppContainer token blocks the CRT fopen/open on USB paths, so
     * uwp_fs_probe_usb() asks GetFileAttributesExFromAppW. */
    char usb_root[512] = "";
    uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
    if (!m_customGameFolder.empty()) {
        bootlog("ds_boot: custom game folder selected: %s", m_customGameFolder.c_str());
    } else if (usb_root[0]) {
        bootlog("ds_boot: USB auto-discovery fallback found: %s", usb_root);
    } else {
        bootlog("ds_boot: no custom folder or USB fallback; using LocalFolder");
    }

    /* Durable data follows the custom selection only when it contains this
     * exact EBOOT; otherwise a matching discovered USB root wins, then
     * LocalState. The VFS is the disc root implied by this EBOOT, not whichever
     * directory happened to be probed earlier (selection may be PS3_GAME or
     * USRDIR, and custom scans can fall back to a different game). */
    /* The disc image behind this launch: the scan's image when the chosen EBOOT is paired with one (ISO + companion
     * EBOOT.elf), else the EBOOT itself when it is an image. Empty for a folder launch. */
    std::string const isoPath = !m_ui.scan().isoPath.empty() ? m_ui.scan().isoPath
                              : (xbox::ui::IsIsoFilename(eboot_path) ? eboot_path : std::string());
    /* With an image, saves, mods and textures follow the image, so they stay beside the .iso on USB even when the
     * companion EBOOT.elf lives in LocalState. */
    std::string root_base = xbox::paths::SelectStorageRootForEboot(
        m_customGameFolder, usb_root, F, isoPath.empty() ? eboot_path : isoPath);
    /* An image is the disc: its VFS root is the folder that holds it. A folder EBOOT keeps the old rule. */
    std::string const vfs_root = !isoPath.empty() ? xbox::paths::ParentPath(isoPath)
                                                  : xbox::paths::VfsRootForEboot(eboot_path);
    /* Round 75: the game identity for the hdd1 cache stamp (the same rule as the Arabic overlay stamp). */
    std::string const sourceIdForCache = isoPath.empty() ? vfs_root : isoPath;
    bootlog("ds_boot: storage root = %s; EBOOT VFS root = %s",
            root_base.c_str(), vfs_root.c_str());
    def("PS3_HDD0_ROOT", (root_base + "\\hdd0").c_str());
    def("PS3_HDD1_ROOT", (root_base + "\\hdd1").c_str());
    def("PS3_DEV_FLASH", (root_base + "\\no_flash").c_str());
    def("PS3_GAMEDATA_ROOT", (root_base + "\\gamedata").c_str());
    def("PS3_VFS_ROOT", vfs_root.c_str());
    /* PS3_ISO_PATH mounts the image (ppu_fs.cpp) and ppu_load_elf reads its EBOOT. Set it for an image launch and
     * clear it for a folder launch, so a stale image from an earlier pick never shadows this game's disc. An empty
     * value counts as unset. Written directly rather than with def(), so an old value is replaced. */
    _putenv_s("PS3_ISO_PATH", isoPath.c_str());
    bootlog("ds_boot: disc image = %s", isoPath.empty() ? "(none, folder launch)" : isoPath.c_str());

    /* PS3_LANG=ar: the built Arabic overlay (LocalState\lang_ar) is DES_LANG_DIR, read by ppu_fs.cpp ahead of the disc.
     * The guest then runs as PS3_LANG=en: cellSysutil (cellSysutil.c) does not know "ar" and would log "not recognised".
     * Any other value clears DES_LANG_DIR at once, so the game returns to the original English with no overlay. */
    char const* const langEnv = getenv("PS3_LANG");
    std::string const requestedLang = langEnv ? langEnv : "";
    /* LD_TEX_PAD=ps3 keeps the PS3 button art; auto and xbox (the default) draw the Xbox pad's sprites (Round 71). */
    char const* const padEnv = getenv("LD_TEX_PAD");
    bool const wantArabic = _stricmp(requestedLang.c_str(), "ar") == 0;
    bool const wantXboxButtons = !(padEnv && _stricmp(padEnv, "ps3") == 0);
    if (wantArabic) {
        _putenv_s("PS3_LANG", "en");   /* cellSysutil does not know "ar" (it would log "not recognised") */
    } else if (_stricmp(requestedLang.c_str(), "auto") == 0) {
        _putenv_s("PS3_LANG", "");
    }
    if (wantArabic || wantXboxButtons) {
        std::string langDir;
        if (prepare_arabic_overlay(isoPath, vfs_root, m_localRoot, wantArabic, wantXboxButtons, langDir)) {
            _putenv_s("DES_LANG_DIR", langDir.c_str());
        } else {
            _putenv_s("DES_LANG_DIR", "");   /* no overlay: the English launch continues on the disc */
        }
    } else {
        _putenv_s("DES_LANG_DIR", "");
    }

    for (char const* k : { "PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_DEV_FLASH", "PS3_GAMEDATA_ROOT" }) {
        char const* d = getenv(k);
        if (!d || !*d) continue;
        /* Round 75: the hdd1 cache is no longer deleted on every launch. hdd1_cache_sync (after the mods folder is
         * known) keeps it when its stamp still matches, and clears it only when the overlay inputs changed. */
        if (!mkdirs(d)) bootlog("ds_boot: could not create %s", d);
    }

    def("DES_FPS", "30");
    def("PS3_TITLE", "Demon's Souls (ps3recomp)");
    def("GCM_NO_TITLE_RECYCLE", "1");
    def("PS3_NP_STRICT_OFFLINE", "1");
    def("SPU_INTERP_UNLIFTED", "1");
    def("SPURS_JC_EVENTS", "0");
    def("PAD_KEYMAP", "souls");
    def("OSK_TEXT", "Slayer");
    def("PS3_PRIO_START", "1");

    /* No FFmpeg/SAIL in this UWP build; the console's 30 fps; skip the intro. */
    def("PS3_NO_SAIL", "1");
    /* DES_60FPS=1 (des.ini): guest time at 2x, paired with the 120 Hz vblank in
     * project/main.cpp and the step check in cellGcmSys.c. Set at boot only: the
     * scale is cached on first use. */
    { const char* d60 = getenv("DES_60FPS"); if (d60 && d60[0] == '1') def("PS3_CLOCK_SCALE", "200"); }
    /* Persistent DXBC cache (rsx_d3d12_backend.c sc_compile). Unset = no cache. */
    if (!m_localRoot.empty()) {
        const std::string scDir = m_localRoot + "\\shader_cache";
        CreateDirectoryW(s2w(scDir).c_str(), NULL);
        def("DES_SHADER_CACHE_DIR", scDir.c_str());
    }
    /* USB side folders, used only when des.ini did not set them: <game>\textures for HD texture packs and
     * <game>\mods for file overrides (ppu_fs.cpp). Otherwise LocalState\textures and LocalState\mods. */
    {
        std::string const gameRoot = !m_customGameFolder.empty() ? m_customGameFolder : std::string(usb_root);
        char const* tp = getenv("DES_TEXPACK_DIR");
        if (!tp || !*tp) {
            std::string const d = find_side_folder(gameRoot, "textures");
            if (!d.empty()) _putenv_s("DES_TEXPACK_DIR", d.c_str());
        }
        char const* mo = getenv("DES_MODS_DIR");
        if (!mo || !*mo) {
            std::string d = find_side_folder(gameRoot, "mods");
            if (d.empty() && !m_localRoot.empty()) {
                std::string const local = m_localRoot + "\\mods";
                if (side_is_dir(local)) d = local;
            }
            if (!d.empty()) _putenv_s("DES_MODS_DIR", d.c_str());
        }
    }
    /* HD texture packs (rsx_d3d12_backend.c texpack_init): <LocalState>\textures/<hash16>.dds.
     * Empty folder = no replacements, zero overhead. Fallback only: a USB folder set above wins. */
    if (!m_localRoot.empty()) {
        const std::string tpDir = m_localRoot + "\\textures";
        CreateDirectoryW(s2w(tpDir).c_str(), NULL);
        def("DES_TEXPACK_DIR", tpDir.c_str());
    }
    /* Round 75: decide whether the hdd1 cache survives this launch. It needs DES_LANG_DIR (set above) and
     * DES_MODS_DIR (resolved just above), so it runs here, before any cellFs call. */
    {
        char const* hdd1 = getenv("PS3_HDD1_ROOT");
        hdd1_cache_sync(hdd1 ? hdd1 : "", sourceIdForCache);
    }
    {
        char const* tp = getenv("DES_TEXPACK_DIR");
        char const* mo = getenv("DES_MODS_DIR");
        bootlog("[boot] DES_TEXPACK_DIR=%s", (tp && *tp) ? tp : "(unset)");
        bootlog("[boot] DES_MODS_DIR=%s", (mo && *mo) ? mo : "(unset)");
    }
    def("DES_SKIP_INTRO", "1");
    def("DES_STEP_STATS", "1");
    def("EVT_BACKLOG", "1");
    def("HITCH_MS", "100");
    def("AUDIO_RATE", "1");
    def("DES_DISPQ_BATCH", "1");
    def("SPU_DISPQ_WAIT", "1");   // Round 43: "1" again. 3 physical Zen 2 cores (6 SMT): adaptive "2" spun spu-job[6] flat-out
    def("SPU_DISPQ_SPIN_US", "80");   // Round 43: spin 80 us before sleeping (the 3-core Series S optimum)
    def("PS3_VERBOSE", m_ui.settings().verboseLogging ? "1" : "0");

    if (eboot_path.empty()) {
        bootlog("ds_boot: launch with no game image");
        return 1;
    }
    bootlog("ds_boot: game image -> %s", eboot_path.c_str());
    /* Round 43: the cache dir is set above, so the PSO recipe prewarm can start now (across the apso workers, in
     * parallel with the ELF boot). Before this, init_d3d12 ran with no dir and the prewarm never started. */
    rsx_d3d12_start_pso_prewarm();
    return 0;
}

/* ------------------------------------------------------------------ entry */

/* The log has to be open before anything can fault, so it is the first
 * statement here. Everything after it is wrapped: a throw out of wWinMain is
 * an immediate process death with no diagnosis. */
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    bootlog_open();
    bootlog("ds_boot: wWinMain");

    /* Sink 2 from the first statement. Until now these installed only at the
     * first Launch press (begin_launch / run_boot_thread): any SEH fault,
     * abort, or CRT fail-fast before that press ended the process with zero
     * boot-log lines, which then reads as an unexplained crash. */
    SetUnhandledExceptionFilter(boot_seh_filter);
    signal(SIGABRT, boot_abort_signal);
    std::set_terminate(boot_terminate_handler);
    _set_purecall_handler(boot_purecall_handler);
    _set_invalid_parameter_handler(boot_invalid_parameter_handler);

    int rc = 0;
    try {
        /* Multi-threaded, as in Microsoft's C++/WinRT samples (BasicHologram
         * AppView.cpp: winrt::init_apartment() before CoreApplication::Run).
         * CoreApplication runs its own ASTA; the view source must not block
         * the UI apartment with a single-threaded init here. */
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        bootlog("ds_boot: apartment up");

        bootlog_relocate_into_localfolder();

        /* winrt::make<>: the view source is heap-allocated and refcounted.
         * CoreApplication::Run holds it for the process lifetime; a stack
         * object here is the documented STATUS_HEAP_CORRUPTION fastfail. */
        CoreApplication::Run(winrt::make<XboxShell>());
        bootlog("ds_boot: CoreApplication::Run returned");

        winrt::uninit_apartment();
    } catch (winrt::hresult_error const& e) {
        /* message() returns an hstring by value: keep it alive for the
         * duration of the two log lines (a bare .c_str() on the temporary
         * dangles at the semicolon). */
        winrt::hstring const m = e.message();
        bootlog("ds_boot: FATAL hresult 0x%08X", static_cast<unsigned>(e.code().value));
        bootlog("ds_boot: message: %ls", m.size() ? m.c_str() : L"(null)");
        rc = 1;
    } catch (std::exception const& e) {
        bootlog("ds_boot: FATAL exception: %s", e.what());
        rc = 1;
    } catch (...) {
        bootlog("ds_boot: FATAL unknown exception");
        rc = 1;
    }

    /* Normally already in LocalState; if the apartment threw, this is the
     * first chance to move the temp log, and it is a no-op when already there. */
    bootlog_relocate_into_localfolder();
    bootlog("ds_boot: exiting rc=%d", rc);
    bootlog_close();
    return rc;
}
