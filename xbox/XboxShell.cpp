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
#include <fileapifromapp.h>   /* CreateFile2FromAppW, CreateDirectoryFromAppW */

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Core.Preview.h> /* SystemNavigationManager::BackRequested */
#include <winrt/Windows.UI.ViewManagement.h> /* ApplicationViewScaling */
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/Windows.Gaming.Input.h>   /* Gamepad, GamepadReading: controller input */
#include <winrt/Windows.System.h>         /* VirtualKey: keyboard fallback */
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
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

#include "../ps3recomp/libs/audio/cellAudio.h" /* XAudio2 PLM lifecycle hooks */
#include "../ps3recomp/libs/input/cellPad.h"  /* cellPad_silence_all_rumble (PLM) */
#include "../ps3recomp/libs/video/rsx_d3d12_backend.h" /* Trim on PLM suspend */
#include "uwp_fs.h"     /* uwp_fs_probe_usb: AppContainer-legal USB probing */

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
 * (append) for LocalState, which keeps history across launches. */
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

/* C entry point for the D3D12 backend (rsx_d3d12_backend.c, UWP build), so its
 * step-by-step init log lands in ds_boot.log instead of a stdout copy. */
extern "C" void ds_boot_log_c(char const* fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    size_t n = strlen(text);
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) text[--n] = '\0';
    bootlog("%s", text);
}

static void xbox_graphics_log_callback(char const* message) {
    bootlog("ds_boot: %s", message ? message : "(empty graphics diagnostic)");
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

/* Redirect a CRT stream to a FromApp handle that remains readable while the
 * title is running. CRT freopen() opens with implementation-defined sharing;
 * Device Portal needs read/write/delete sharing to tail or download the log. */
bool redirect_runtime_log(std::string const& path, FILE* stream) {
    if (!stream || path.empty()) return false;
    const std::wstring wide = s2w(path);
    if (wide.empty()) return false;

    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE h = CreateFile2FromAppW(wide.c_str(), GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   CREATE_ALWAYS, &params);
    if (h == INVALID_HANDLE_VALUE) return false;

    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_WRONLY | _O_TEXT);
    if (fd < 0) {
        CloseHandle(h);  /* ownership transfers only when _open_osfhandle succeeds */
        return false;
    }
    (void)fflush(stream);
    const int target = _fileno(stream);
    const bool ok = target >= 0 && _dup2(fd, target) == 0;
    _close(fd);          /* target has its own duplicate after a successful _dup2 */
    if (!ok) return false;
    clearerr(stream);
    return setvbuf(stream, nullptr, _IONBF, 0) == 0;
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
    xbox::ui::EbootHeader header{};
    size_t headerBytes = 0;
    xbox::ui::EbootVerdict verdict = xbox::ui::EbootVerdict::Unknown;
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

bool app_read_eboot_header(std::wstring const& p, xbox::ui::EbootHeader& out,
                           size_t& bytesRead) {
    out.fill(0);
    bytesRead = 0;
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE const h = CreateFile2FromAppW(p.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return false;

    while (bytesRead < out.size()) {
        DWORD got = 0;
        const DWORD requested = static_cast<DWORD>(out.size() - bytesRead);
        if (!ReadFile(h, out.data() + bytesRead, requested, &got, nullptr)) {
            CloseHandle(h);
            return false;
        }
        if (got == 0) break;
        bytesRead += got;
    }
    CloseHandle(h);
    return true;
}

void eboot_scan_dir(std::wstring const& dir, int depth, EbootScan& s) {
    if (s.dirsVisited >= kEbootDirCap) return;
    ++s.dirsVisited;

    for (wchar_t const* rel : kEbootRel) {
        std::wstring const p = dir + L"\\" + rel;
        bool isDir = false;
        uint64_t sz = 0;
        if (!app_path_info(p, isDir, &sz) || isDir) continue;

        EbootHit h;
        h.path = p;
        h.size = sz;
        if (!app_read_eboot_header(p, h.header, h.headerBytes)) {
            bootlog("ds_boot: EBOOT candidate %ls exists but ELF header read failed "
                    "(GetLastError=%lu)", p.c_str(), (unsigned long)GetLastError());
            continue;
        }
        h.verdict = xbox::ui::ClassifyEbootHeader(h.header, h.headerBytes);
        switch (h.verdict) {
        case xbox::ui::EbootVerdict::ValidElf:
            bootlog("ds_boot: EBOOT candidate %ls accepted: complete ELF64 big-endian EM_PPC64 header",
                    p.c_str());
            break;
        case xbox::ui::EbootVerdict::EncryptedSelf:
            bootlog("ds_boot: EBOOT candidate %ls is encrypted SELF (not launchable)", p.c_str());
            break;
        case xbox::ui::EbootVerdict::NonPs3Elf:
            if (xbox::ui::IsNonPs3X8664Elf(h.header, h.headerBytes))
                bootlog("ds_boot: IGNORED candidate %ls: non-PS3 x86_64 little-endian ELF "
                        "(requires ELF64 big-endian EM_PPC64)", p.c_str());
            else
                bootlog("ds_boot: IGNORED candidate %ls: non-PS3 ELF header "
                        "(requires complete ELF64 big-endian EM_PPC64)", p.c_str());
            break;
        case xbox::ui::EbootVerdict::Unknown:
            bootlog("ds_boot: EBOOT candidate %ls has unknown format (header bytes=%zu)",
                    p.c_str(), h.headerBytes);
            break;
        }
        s.hits.push_back(std::move(h));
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

xbox::ui::FolderStatus inspect_game_folder(std::string const& folder) {
    xbox::ui::FolderStatus result;
    bool foundSelf = false;
    for (std::string const& candidate : xbox::ui::ResolveEbootPathsForFolder(folder)) {
        xbox::ui::EbootHeader header{};
        size_t headerBytes = 0;
        if (!app_read_eboot_header(s2w(candidate), header, headerBytes)) continue;
        const xbox::ui::EbootVerdict verdict =
            xbox::ui::ClassifyEbootHeader(header, headerBytes);
        if (verdict == xbox::ui::EbootVerdict::ValidElf) {
            result.verdict = xbox::ui::FolderVerdict::ValidElf;
            result.imagePath = candidate;
            return result;
        }
        if (verdict == xbox::ui::EbootVerdict::EncryptedSelf && !foundSelf) {
            result.verdict = xbox::ui::FolderVerdict::EncryptedSelf;
            result.imagePath = candidate;
            foundSelf = true;
        } else if (verdict == xbox::ui::EbootVerdict::NonPs3Elf &&
                   xbox::ui::IsNonPs3X8664Elf(header, headerBytes)) {
            bootlog("ds_boot: IGNORED candidate %s: non-PS3 x86_64 little-endian ELF "
                    "(requires ELF64 big-endian EM_PPC64)", candidate.c_str());
        }
    }
    return result;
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
uint32_t read_input(CoreWindow const& window) {
    uint32_t m = 0;
    try {
        using winrt::Windows::Gaming::Input::Gamepad;
        using winrt::Windows::Gaming::Input::GamepadButtons;
        for (auto const& pad : Gamepad::Gamepads()) {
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

} // namespace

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

    /* Install this before any backend call. D3D12 init must bypass the broken
     * Xbox stdout/stderr redirects and write each HRESULT straight to the boot log. */
    rsx_d3d12_backend_set_log_callback(xbox_graphics_log_callback);
    bootlog("ds_boot: D3D12 ds_boot.log callback installed");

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

    /* Xbox defaults UWP layout to 150%. Disable it on this UI thread so the
     * CoreWindow/D2D canvas uses the real 1080p/4K output dimensions. */
    try {
        const bool scalingDisabled =
            winrt::Windows::UI::ViewManagement::ApplicationViewScaling::TrySetDisableLayoutScaling(true);
        bootlog("ds_boot: ApplicationViewScaling::TrySetDisableLayoutScaling(true) -> %s",
                scalingDisabled ? "true" : "false");
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: TrySetDisableLayoutScaling failed (0x%08X)",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: TrySetDisableLayoutScaling failed (unknown error)");
    }

    /* Hide the Dev Mode cursor before activation. These calls may be absent on
     * a SKU without a pointer device, so failures remain diagnostic-only. */
    try { m_window.PointerCursor(nullptr); }
    catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: PointerCursor threw 0x%08X (ignored)", static_cast<unsigned>(e.code().value));
    } catch (...) { bootlog("ds_boot: PointerCursor threw (ignored)"); }

    /* Activate the CoreWindow before CreateSwapChainForCoreWindow. On Series S
     * this must precede factory/device/swap-chain initialization. */
    HRESULT activationHr = S_OK;
    try {
        m_window.Activate();
        bootlog("ds_boot: CoreWindow.Activate succeeded (0x%08lX)", (unsigned long)activationHr);
    } catch (winrt::hresult_error const& e) {
        activationHr = static_cast<HRESULT>(e.code().value);
        bootlog("ds_boot: CoreWindow.Activate failed (0x%08lX)", (unsigned long)activationHr);
    } catch (...) {
        activationHr = E_FAIL;
        bootlog("ds_boot: CoreWindow.Activate failed (0x%08lX, unknown error)",
                (unsigned long)activationHr);
    }

    /* Keep an owned CoreWindow reference across the backend's state reset. */
    rsx_d3d12_backend_set_core_window(winrt::get_abi(m_window));
    bootlog("ds_boot: CoreWindow handed to D3D12 backend");

    uint32_t w = 0, h = 0, hz = 0;
    query_hdmi_resolution(w, h, hz);
    m_outW = w; m_outH = h; m_outHz = hz;

    apply_quality_settings();

    if (SUCCEEDED(activationHr)) {
        m_backendReady = rsx_d3d12_backend_init(w, h, "Demon's Souls Recomp (ps3recomp)") == 0;
        if (m_backendReady)
            bootlog("ds_boot: D3D12 backend up at %ux%u", w, h);
        else
            bootlog("ds_boot: ERROR D3D12 backend init failed; Launcher Home remains active");
    } else {
        m_backendReady = false;
        bootlog("ds_boot: ERROR D3D12 backend init skipped after CoreWindow.Activate "
                "failed (HRESULT 0x%08lX); Launcher Home remains active",
                (unsigned long)activationHr);
    }

    /* Try the D2D overlay even if optional guest-renderer setup failed: the
     * device/queue/swap chain may still be sufficient for the Launcher UI. */
    start_overlay();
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

    /* Load only scans. The guest does not start here: the Home screen shows
     * what was found, and the player picks Launch. */
    try {
        m_localRoot = ws2s(std::wstring(ApplicationData::Current().LocalFolder().Path()));
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: LocalFolder threw 0x%08X (scan continues without LocalState)",
                static_cast<unsigned>(e.code().value));
    } catch (...) {
        bootlog("ds_boot: LocalFolder threw (scan continues without LocalState)");
    }
    load_persisted_preferences();
    refresh_scan();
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
    persist_preferences(); /* normalize values and consume one-shot safe-mode flag */
}

void XboxShell::persist_preferences() {
    xbox::ui::PortSettings const& s = m_ui.settings();
    if (!m_settingsFilePath.empty() && !app_write_text_atomic(s2w(m_settingsFilePath), xbox::ui::SerializeSettings(s)))
        bootlog("ds_boot: settings save failed (GetLastError=%lu)", (unsigned long)GetLastError());
    if (!m_forceSafeFilePath.empty()) {
        if (s.forceSafeMode) {
            if (!app_write_text_atomic(s2w(m_forceSafeFilePath), "force_safe=1\n"))
                bootlog("ds_boot: force-safe flag save failed (GetLastError=%lu)", (unsigned long)GetLastError());
        } else {
            DeleteFileFromAppW(s2w(m_forceSafeFilePath).c_str());
        }
    }
    _putenv_s("D3D12_VSYNC", "1"); /* UWP flip-model presentation is fixed on. */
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
    using namespace xbox::hw;
    const int selectedPreset = m_ui.settings().performancePreset;
    const QualityPreset requested = selectedPreset == 0 ? QualityPreset::Quality
        : selectedPreset == 2 ? QualityPreset::Performance : QualityPreset::Balanced;
    const auto preset = GetDefaultPreset(m_tier, m_safeMode ? QualityPreset::Performance : requested);
    const unsigned nativeH = 720;
    unsigned quarters = preset.internalHeight * 4u / nativeH;
    if (quarters < 4) quarters = 4;
    if (quarters > 16) quarters = 16;
    char scale[8];
    std::snprintf(scale, sizeof scale, "%u.%02u", quarters / 4u, (quarters % 4u) * 25u);
    if (!m_safeMode) {
        _putenv_s("DES_RES_SCALE", scale);
    } else {
        _putenv_s("DES_RES_SCALE", "1.00");
        _putenv_s("LD_RES_SCALE", "1.00");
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

void XboxShell::refresh_browser(std::string path) {
    path = xbox::ui::NormalizeFolderPath(std::move(path));
    std::vector<xbox::ui::BrowserEntry> entries = enumerate_browser_folders(path, m_localRoot);
    xbox::ui::FolderStatus status = path.empty() ? xbox::ui::FolderStatus() : inspect_game_folder(path);
    m_ui.SetBrowserState(std::move(path), std::move(entries), std::move(status));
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

    if (!m_customGameFolder.empty()) {
        ScanResult customOnly;
        for (auto const& h : found.hits) {
            EbootCandidate c;
            c.path = ws2s(h.path);
            c.size = h.size;
            c.header = h.header;
            c.headerBytes = h.headerBytes;
            c.verdict = h.verdict;
            customOnly.candidates.push_back(std::move(c));
        }
        xbox::ui::ClassifyScan(customOnly);
        if (customOnly.status == xbox::ui::GameStatus::NotFound) {
            std::vector<Named> fallback = autoRoots();
            bootlog("ds_boot: custom folder has no recognized ELF/SELF; trying auto-scan fallback");
            probeRoots(fallback);
            EbootScan autoFound = scan_roots(wideRoots(fallback));
            found.hits.insert(found.hits.end(), autoFound.hits.begin(), autoFound.hits.end());
        }
    }

    for (auto const& h : found.hits) {
        EbootCandidate c;
        c.path = ws2s(h.path);
        c.size = h.size;
        c.header = h.header;
        c.headerBytes = h.headerBytes;
        c.verdict = h.verdict;
        s.candidates.push_back(std::move(c));
    }
    xbox::ui::ClassifyScan(s);
    if (!s.readyPath.empty()) {
        std::vector<uint8_t> sfo;
        if (app_read_bytes(s2w(xbox::ui::ParamSfoPathFor(s.readyPath)), sfo, 64 * 1024))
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
    bootlog("ds_boot: start_overlay entered (D3D12 backend init=%s)",
            m_backendReady ? "succeeded" : "failed");
    void* dev = nullptr;
    void* q = nullptr;
    void* sc = nullptr;
    rsx_d3d12_backend_ui_handles(&dev, &q, &sc);
    bootlog("ds_boot: UI overlay handles device=%p queue=%p swap_chain=%p", dev, q, sc);
    if (!dev || !q || !sc) {
        bootlog("ds_boot: ERROR start_overlay(backend UI handles) failed "
                "(HRESULT 0x%08lX, device=%s queue=%s swap_chain=%s)",
                (unsigned long)E_POINTER, dev ? "present" : "missing",
                q ? "present" : "missing", sc ? "present" : "missing");
        return;
    }
    wchar_t modulePath[MAX_PATH]{};
    const DWORD moduleLength = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (moduleLength == 0 || moduleLength >= MAX_PATH) {
        DWORD error = moduleLength == 0 ? GetLastError() : ERROR_INSUFFICIENT_BUFFER;
        if (error == ERROR_SUCCESS) error = ERROR_GEN_FAILURE;
        bootlog("ds_boot: ERROR start_overlay(GetModuleFileNameW) failed "
                "(HRESULT 0x%08lX, length=%lu)",
                (unsigned long)HRESULT_FROM_WIN32(error), (unsigned long)moduleLength);
        return;
    }
    std::wstring assetDirectory(modulePath, moduleLength);
    const size_t slash = assetDirectory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        bootlog("ds_boot: ERROR start_overlay(asset directory) failed "
                "(HRESULT 0x%08lX: executable path has no package directory)",
                (unsigned long)E_FAIL);
        return;
    }
    assetDirectory.resize(slash);
    assetDirectory += L"\\Assets";
    auto ov = std::make_unique<xbox::ui::D3D12Overlay>();
    std::string err;
    if (!ov->Init(dev, q, sc, assetDirectory, err, xbox_graphics_log_callback)) {
        m_lastOverlayErr = err;
        bootlog("ds_boot: ERROR D3D12Overlay::Init failed: %s", err.c_str());
        ov.reset();
        return;
    }
    m_adapter = ov->AdapterName();
    m_overlay = std::move(ov);
    bootlog("ds_boot: D3D12Overlay::Init succeeded on %s", m_adapter.c_str());
}

/* The one place the guest starts. Called only from Run after a player's Launch
 * press; the backend and visible launcher must both be ready. */
void XboxShell::begin_launch(std::string const& eboot) {
    if (m_launched) return;
    if (!m_backendReady || !(m_overlay && m_overlay->Ready())) {
        bootlog("ds_boot: ERROR begin_launch rejected: backend or UI overlay unavailable "
                "(HRESULT 0x%08lX); remain on Launcher Home", (unsigned long)E_UNEXPECTED);
        return;
    }
    bootlog("ds_boot: launch requested -> %s", eboot.c_str());

    if (setup_filesystem_and_env(eboot) != 0) {
        bootlog("ds_boot: launch cancelled -- setup failed (see the lines above)");
        return;
    }

    /* The guest owns the swap chain from here. The overlay lets go first. */
    if (m_overlay) {
        m_overlay->Shutdown();
        bootlog("ds_boot: UI overlay released; the guest owns the swap chain");
    }

    /* Arm the crash-loop guard BEFORE guest code runs: if the process dies
     * from here on, the next launch finds the marker and knows this launch
     * never got healthy. */
    if (m_bootGuard) {
        m_bootGuard->Arm("guest_entry");
        bootlog("ds_boot: boot guard armed (safe mode if the next launch finds it)");
    }

    m_launched = true;
    bootlog("ds_boot: starting ds_boot_main on a background thread");

    /* Run the PC port's main on a background thread. It blocks in ppu_run
     * until the guest exits; the UI thread (Run) pumps the CoreWindow
     * dispatcher and the frame-clock thread (started inside ds_boot_main)
     * presents. Exceptions are caught here: an unhandled one unwinds through
     * the thread's entry point and terminates the process with no diagnosis,
     * which on a Series S is a black screen and nothing else. */
    m_bootThread = std::thread([this, eboot]() {
        try {
            char arg0[] = "DemonsSoulsRecomp";
            std::string a1 = eboot;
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
    });
}

void XboxShell::Run() {
    bootlog("ds_boot: Run");

    if (!m_window) {
        bootlog("ds_boot: ERROR CoreWindow unavailable (HRESULT 0x%08lX); "
                "no game auto-launch, Launcher Home state retained", (unsigned long)E_POINTER);
        return;
    }

    /* Never bypass Launcher Home. If D3D12/D2D failed, keep the CoreWindow
     * dispatcher alive and leave the discovered title unlaunched for recovery. */
    if (!(m_overlay && m_overlay->Ready())) {
        bootlog("ds_boot: ERROR UI overlay unavailable; remaining in Launcher Home, no game auto-launch");
    }

    /* Pump the CoreWindow dispatcher and read input on the UI thread. Before
     * launch, this loop draws the setup UI. After launch, it only pumps and
     * runs the guard's healthy-frame timer until the guest returns. */
    try {
        uint64_t lastLogMs = 0;
        while (!m_quit) {
            m_window.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);

            /* With no renderer there is no visible or actionable launcher.
             * Keep the CoreWindow alive on Home; never turn an invisible A
             * press into an implicit game launch. */
            if (!(m_overlay && m_overlay->Ready())) {
                Sleep(16);
                continue;
            }

            if (m_launched) {
                if (m_bootDone) break;   /* the guest returned: leave Run */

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

            const uint64_t now = GetTickCount64();
            const uint32_t held = read_input(m_window);
            const uint32_t presses = m_input.Update(held, now);
            for (int i = 0; i < xbox::ui::kBtnCount; i++) {
                const uint32_t bit = 1u << i;
                if (!(presses & bit)) continue;
                const uint32_t screenBefore = m_ui.screenRevision();
                const auto effect = m_ui.Apply(xbox::ui::ActionForBit(bit));
                using Effect = xbox::ui::UiModel::Effect;
                if (effect == Effect::Launch) {
                    begin_launch(m_ui.scan().readyPath);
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
                } else if (effect == Effect::SettingsChanged) {
                    persist_preferences();
                }
                if (m_ui.screenRevision() != screenBefore) {
                    /* Do not replay another held edge from this frame on the
                     * destination view, and require release before it can fire
                     * there again. */
                    m_input.Reset(held);
                    break;
                }
            }
            if (m_launched) continue;

            if (m_ui.tab() == xbox::ui::Tab::Logs && now - lastLogMs >= 1000) {
                m_ui.SetLogTail(bootlog_tail(40));
                lastLogMs = now;
            }

            if (m_overlay && m_overlay->Ready()) {
                std::string err;
                if (!m_overlay->DrawFrame(m_ui, now, err) && err != m_lastOverlayErr) {
                    bootlog("ds_boot: overlay frame failed: %s", err.c_str());
                    m_lastOverlayErr = err;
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
    rsx_d3d12_backend_trim();
    if (m_window) m_input.Reset(read_input(m_window));
    else m_input.Reset();

    /* The boot guard disarms on a healthy frame counter, not on suspend: a
     * suspend during boot must still count as "did not get healthy" so a
     * crash loop is detected. All bootlog lines are flushed as they are written. */
    bootlog("ds_boot: audio stopped, DXGI trimmed; completing Suspending deferral");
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
    if (m_bootThread.joinable()) {
        for (int i = 0; i < 200 && !m_bootDone; i++) Sleep(10);
        if (m_bootDone) m_bootThread.join();
        else { bootlog("ds_boot: boot thread still running; detaching"); m_bootThread.detach(); }
    }

    bootlog("ds_boot: uninitialized (boot rc %d)", m_bootRc.load());
}

/* ------------------------------------------------------ filesystem + env */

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

    /* Logs first, unbuffered, so a crash loses nothing. The boot log itself is
     * already in LocalState; these are the port's own stdout/stderr copies. */
    std::string const logs = F + "\\logs";
    if (!mkdirs(logs)) bootlog("ds_boot: could not create %s", logs.c_str());
    for (char const* n : { "out", "err" }) {
        std::string const cur = logs + "\\last_run_" + n + ".txt";
        if (exists(cur)) remove((logs + "\\last_run_" + n + "_prev.txt").c_str());
        rename(cur.c_str(), (logs + "\\last_run_" + n + "_prev.txt").c_str());
    }
    if (!redirect_runtime_log(logs + "\\last_run_out.txt", stdout))
        bootlog("ds_boot: stdout log open/redirect failed (GetLastError=%lu)",
                (unsigned long)GetLastError());
    if (!redirect_runtime_log(logs + "\\last_run_err.txt", stderr))
        bootlog("ds_boot: stderr log open/redirect failed (GetLastError=%lu)",
                (unsigned long)GetLastError());

    apply_ini(F + "\\des.ini");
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
    std::string root_base = xbox::paths::SelectStorageRootForEboot(
        m_customGameFolder, usb_root, F, eboot_path);
    std::string const vfs_root = xbox::paths::VfsRootForEboot(eboot_path);
    bootlog("ds_boot: storage root = %s; EBOOT VFS root = %s",
            root_base.c_str(), vfs_root.c_str());
    def("PS3_HDD0_ROOT", (root_base + "\\hdd0").c_str());
    def("PS3_HDD1_ROOT", (root_base + "\\hdd1").c_str());
    def("PS3_DEV_FLASH", (root_base + "\\no_flash").c_str());
    def("PS3_GAMEDATA_ROOT", (root_base + "\\gamedata").c_str());
    def("PS3_VFS_ROOT", vfs_root.c_str());

    for (char const* k : { "PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_DEV_FLASH", "PS3_GAMEDATA_ROOT" }) {
        char const* d = getenv(k);
        if (!d || !*d) continue;
        if (!strcmp(k, "PS3_HDD1_ROOT")) {
            /* No recursive delete through the shim: the cache is recreated lazily. */
            std::string cache = std::string(d) + "\\cache";
            remove((cache + "\\index.dat").c_str());
        }
        if (!mkdirs(d)) bootlog("ds_boot: could not create %s", d);
    }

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
    def("DES_SKIP_INTRO", "1");
    def("DES_STEP_STATS", "1");
    def("EVT_BACKLOG", "1");
    def("HITCH_MS", "100");
    def("AUDIO_RATE", "1");
    def("DES_DISPQ_BATCH", "1");
    def("SPU_DISPQ_WAIT", "1");
    def("PS3_VERBOSE", m_ui.settings().verboseLogging ? "1" : "0");

    if (eboot_path.empty()) {
        bootlog("ds_boot: launch with no game image");
        return 1;
    }
    bootlog("ds_boot: game image -> %s", eboot_path.c_str());
    return 0;
}

/* ------------------------------------------------------------------ entry */

/* The log has to be open before anything can fault, so it is the first
 * statement here. Everything after it is wrapped: a throw out of wWinMain is
 * an immediate process death with no diagnosis. */
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    bootlog_open();
    bootlog("ds_boot: wWinMain");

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
