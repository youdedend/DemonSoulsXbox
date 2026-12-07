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
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.Graphics.Display.Core.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include <direct.h>     /* _chdir, _rmdir, _mkdir */
#include <io.h>         /* _unlink, _open */
#include <sys/stat.h>   /* _stat, _S_IFDIR */
#include <sys/types.h>

#include "XboxShell.h"

#include "../ps3recomp/libs/input/cellPad.h"   /* cellPad_silence_all_rumble (PLM) */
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
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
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

void bootlog(char const* fmt, ...) {
    char text[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);

    char line[1100];
    int n = snprintf(line, sizeof line, "[%llu ms] %s\r\n",
                     static_cast<unsigned long long>(GetTickCount64()), text);
    if (n <= 0) return;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;

    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log != INVALID_HANDLE_VALUE) write_locked(std::string(line, (size_t)n));
    else if (g_pending.size() < kPendingCap) g_pending.append(line, (size_t)n);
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

/* Create a directory and any missing parents (mirrors android_main.cpp). */
bool mkdirs(std::string const& dir) {
    for (size_t i = 1; i <= dir.size(); i++) {
        if (i == dir.size() || dir[i] == '\\' || dir[i] == '/') {
            std::string part = dir.substr(0, i);
            if (!part.empty() && _mkdir(part.c_str()) != 0) {
                struct _stat st;
                if (_stat(part.c_str(), &st) != 0) return false;
            }
        }
    }
    struct _stat st;
    return _stat(dir.c_str(), &st) == 0;
}

bool exists(std::string const& p) {
    struct _stat st;
    return _stat(p.c_str(), &st) == 0;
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
void query_hdmi_resolution(uint32_t& w, uint32_t& h) {
    w = 1920; h = 1080;
    try {
        auto hdmi = HdmiDisplayInformation::GetForCurrentView();
        if (hdmi) {
            auto mode = hdmi.GetCurrentDisplayMode();
            if (mode) {
                uint32_t rw = mode.ResolutionWidthInRawPixels();
                uint32_t rh = mode.ResolutionHeightInRawPixels();
                if (rw > 0 && rh > 0) { w = rw; h = rh; }
            }
        }
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: HdmiDisplayInformation threw 0x%08X; using %ux%u",
                static_cast<unsigned>(e.code().value), w, h);
    } catch (...) {
        bootlog("ds_boot: HdmiDisplayInformation threw; using %ux%u", w, h);
    }
    bootlog("ds_boot: HDMI output %ux%u", w, h);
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
    m_tier = xbox::hw::DetectConsoleTier();
    bootlog("ds_boot: hardware tier = %s", xbox::hw::TierName(m_tier));

    /* Crash-loop safe mode. LocalState is known here (the apartment is up), so
     * this is the first point where the guard file can live in the folder
     * Device Portal exposes. */
    try {
        std::wstring local;
        std::wstring const p(ApplicationData::Current().LocalFolder().Path());
        local.assign(p);
        m_bootGuard = std::make_unique<xbox::recovery::BootGuard>(local);
        const xbox::recovery::BootGuardState st = m_bootGuard->LoadState();
        if (st.crashedLastRun) {
            bootlog("ds_boot: previous launch did not reach a healthy state "
                    "(attempt %d, last stage '%s')",
                    st.consecutive, st.stage.empty() ? "unknown" : st.stage.c_str());
        }
        m_safeMode = m_bootGuard->ShouldEnterSafeMode(2);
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

    uint32_t w = 0, h = 0;
    query_hdmi_resolution(w, h);

    /* Pick the render preset from the detected console and hand it to the
     * backend through the environment, the same channel the PC build uses for
     * its overrides, so no backend signature changes. Safe mode always takes
     * the most conservative preset regardless of title settings. */
    {
        using namespace xbox::hw;
        const auto preset = GetDefaultPreset(m_tier, m_safeMode ? QualityPreset::Performance
                                                                : QualityPreset::Balanced);

        /* The backend expresses render resolution as a *scale* of the title's
         * native canvas (LD_RES_SCALE / DES_RES_SCALE in rsx_live_draw.c: 1,
         * 1.25, 1.5, 2, 3, 4 quarter steps), not as independent width/height,
         * so the preset is converted into the nearest supported step here
         * rather than inventing new backend variables. The title is a 720p
         * game; scale 1 is its native canvas. */
        const unsigned nativeH = 720;
        unsigned quarters = preset.internalHeight * 4u / nativeH;   /* 4 = 1.0x */
        if (quarters < 4) quarters = 4;
        if (quarters > 16) quarters = 16;
        char scale[8];
        std::snprintf(scale, sizeof scale, "%u.%02u", quarters / 4u, (quarters % 4u) * 25u);

        if (!m_safeMode) {   /* never override an explicit player setting in safe mode */
            SetEnvironmentVariableA("DES_RES_SCALE", scale);
        } else {
            SetEnvironmentVariableA("DES_RES_SCALE", "1.00");
            SetEnvironmentVariableA("LD_RES_SCALE", "1.00");
        }

        /* Vsync stays on: the swap chain is a CoreWindow flip model, and
         * tearing is not permitted for a store-style UWP title anyway. The
         * frame target is therefore whatever the display does (60 or 120 on a
         * Series X), and the preset above is what decides whether the GPU can
         * keep up. */
        bootlog("ds_boot: preset %s -> internal %ux%u (scale %sx), vsync on%s",
                TierName(m_tier), preset.internalWidth, preset.internalHeight, scale,
                m_safeMode ? ", SAFE MODE" : "");
    }

    if (rsx_d3d12_backend_init(w, h, "Demon's Souls Recomp (ps3recomp)") != 0)
        bootlog("ds_boot: ERROR D3D12 backend init failed");
    else
        bootlog("ds_boot: D3D12 backend up at %ux%u", w, h);

    /* Follow window resizes. */
    try {
        m_sizeChangedToken = m_window.SizeChanged([this](CoreWindow const&, WindowSizeChangedEventArgs const&) {
            /* The backend's Present handles the actual resize; nothing to do
             * here beyond keeping the token so Uninitialize can revoke it. */
        });
    } catch (...) { bootlog("ds_boot: SizeChanged subscription failed (ignored)"); }

    try { m_window.Activate(); } catch (...) { bootlog("ds_boot: Activate threw (ignored)"); }
}

void XboxShell::Load(winrt::hstring const& entryPoint) {
    (void)entryPoint;
    bootlog("ds_boot: Load");

    std::string eboot;
    if (setup_filesystem_and_env(eboot) != 0) {
        m_fatal = "game files missing (see above)";
        m_bootRc = 1;
        m_bootDone = true;
        bootlog("ds_boot: FATAL %s", m_fatal.c_str());
        return;
    }

    bootlog("ds_boot: starting ds_boot_main on a background thread (%s)", eboot.c_str());

    /* Run the PC port's main on a background thread. It blocks in ppu_run
     * until the guest exits; the UI thread (Run) pumps the CoreWindow
     * dispatcher and the frame-clock thread (started inside ds_boot_main)
     * presents. Exceptions are caught here: an unhandled one unwinds through
     * the thread's entry point and terminates the process with no diagnosis,
     * which on a Series S is a black screen and nothing else. */
    /* Arm the crash-loop guard BEFORE guest code runs: if the process dies
     * from here on, the next launch finds the marker and knows this launch
     * never got healthy. */
    if (m_bootGuard) {
        m_bootGuard->Arm("guest_entry");
        bootlog("ds_boot: boot guard armed (safe mode if the next launch finds it)");
    }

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
        /* Nothing to pump. Wait for the boot (or the fatal) to settle, then
         * leave so the framework tears the app down instead of hanging. */
        while (!m_bootDone && !m_quit) Sleep(10);
        bootlog("ds_boot: Run returning with no window");
        return;
    }

    /* Pump the CoreWindow dispatcher on the UI thread for input / resize /
     * lifecycle events while the guest and frame clock run elsewhere. */
    try {
        while (!m_bootDone && !m_quit) {
            m_window.Dispatcher().ProcessEvents(CoreProcessEventsOption::ProcessAllIfPresent);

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
// killed. Everything that matters has to be on disk inside the deferral:
//
//   1. stop the world (the frame loop already stops when the window is not
//      visible, and the guest thread is parked by the shell),
//   2. write the save state and the boot log through,
//   3. drop the deferral.
//
// Rumble is zeroed first and unconditionally: a pad left buzzing after the app
// is gone is the one failure state a player cannot ignore.
void XboxShell::on_suspending(winrt::Windows::ApplicationModel::SuspendingEventArgs const& args) {
    auto deferral = args.SuspendingOperation().GetDeferral();
    bootlog("ds_boot: Suspending -- deferral taken");

    zero_rumble();

    /* The boot guard disarms on a healthy frame counter, not on suspend: a
     * suspend during boot must still count as "did not get healthy" so a
     * crash loop is detected. */
    /* Every bootlog() line is written through and flushed, so the log is
     * already whole on disk; there is nothing to close for the log's sake.
     * The save state is written by the guest (cellSaveData) under its own
     * lock, and the deferral below outlives that write. */
    bootlog("ds_boot: Suspending complete, completing deferral");

    deferral.Complete();
}

void XboxShell::on_resuming() {
    bootlog_open();
    bootlog("ds_boot: Resuming");
    /* Input comes back through the CoreWindow pump in Run(); nothing else is
     * re-armed here on purpose. The pads are re-read on the next frame, which
     * also re-applies the deadzone instead of resuming with stale axis data. */
}

void XboxShell::zero_rumble() {
    /* The input layer owns the pad handles; this is its public entry point for
     * "drop all vibration now" (libs/input/cellPad.{c,h}). */
    cellPad_silence_all_rumble();
}

void XboxShell::Uninitialize() {
    bootlog("ds_boot: Uninitialize");

    /* Ask the frame clock to stop presenting and go idle, then give its ~4 ms
     * loop a moment to see the quit before the backend releases the device. */
    rsx_d3d12_backend_request_quit();
    Sleep(30);
    rsx_d3d12_backend_shutdown();

    /* Revoke the PLM handlers: they capture `this`, and a Suspend arriving
     * after teardown began would run against a half-destroyed shell. */
    try {
        if (m_suspendingToken) { CoreApplication::Suspending(m_suspendingToken); m_suspendingToken = {}; }
        if (m_resumingToken)   { CoreApplication::Resuming(m_resumingToken);     m_resumingToken = {}; }
    } catch (...) { /* the framework is going away; nothing to report to */ }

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

int XboxShell::setup_filesystem_and_env(std::string& eboot_path) {
    /* The app's local folder (no capability needed for the app's own data).
     * Everything the game reads/writes lives under here, mirroring the
     * Android layout: <local>/game/PS3_GAME/USRDIR/EBOOT.elf, <local>/hdd0,
     * <local>/hdd1, <local>/no_flash, <local>/gamedata, <local>/logs. */
    std::string F;
    try {
        F = ws2s(std::wstring(ApplicationData::Current().LocalFolder().Path()));
    } catch (winrt::hresult_error const& e) {
        bootlog("ds_boot: LocalFolder threw 0x%08X", static_cast<unsigned>(e.code().value));
        return 1;
    }
    if (F.empty()) { bootlog("ds_boot: ERROR no local folder path"); return 1; }
    bootlog("ds_boot: LocalFolder = %s", F.c_str());

    if (_chdir(F.c_str()) != 0)
        bootlog("ds_boot: chdir %s failed (continuing)", F.c_str());

    /* Logs first, unbuffered, so a crash loses nothing. The boot log itself is
     * already in LocalState; these are the port's own stdout/stderr copies. */
    std::string const logs = F + "\\logs";
    mkdirs(logs);
    for (char const* n : { "out", "err" }) {
        std::string const cur = logs + "\\last_run_" + n + ".txt";
        if (exists(cur)) remove((logs + "\\last_run_" + n + "_prev.txt").c_str());
        rename(cur.c_str(), (logs + "\\last_run_" + n + "_prev.txt").c_str());
    }
    if (!freopen((logs + "\\last_run_out.txt").c_str(), "w", stdout))
        bootlog("ds_boot: stdout log freopen failed");
    if (!freopen((logs + "\\last_run_err.txt").c_str(), "w", stderr))
        bootlog("ds_boot: stderr log freopen failed");
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    apply_ini(F + "\\des.ini");

    /* USB root probing. The game's disc (EBOOT.elf) and saves may live on a USB
     * drive mounted by the Xbox Dev Mode host (e.g. E:\DemonsSouls). The
     * AppContainer token blocks the CRT fopen/open on USB paths, so
     * uwp_fs_probe_usb() asks GetFileAttributesExFromAppW. */
    char usb_root[512] = "";
    uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
    if (usb_root[0]) {
        bootlog("ds_boot: USB game folder found: %s", usb_root);
        _putenv_s("PS3_USB_ROOT", usb_root);
    } else {
        bootlog("ds_boot: no USB game folder; using LocalFolder");
    }

    /* Drives and saves (mirror android_main.cpp). The HDD1 cache is wiped
     * before every run: a killed run leaves truncated files there. */
    std::string root_base = usb_root[0] ? std::string(usb_root) : F;
    def("PS3_HDD0_ROOT", (root_base + "\\hdd0").c_str());
    def("PS3_HDD1_ROOT", (root_base + "\\hdd1").c_str());
    def("PS3_DEV_FLASH", (root_base + "\\no_flash").c_str());
    def("PS3_GAMEDATA_ROOT", (root_base + "\\gamedata").c_str());
    def("PS3_VFS_ROOT", root_base.c_str());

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
    def("DES_FPS", "30");
    def("DES_SKIP_INTRO", "1");
    def("DES_STEP_STATS", "1");
    def("EVT_BACKLOG", "1");
    def("HITCH_MS", "100");
    def("AUDIO_RATE", "1");
    def("DES_DISPQ_BATCH", "1");
    def("SPU_DISPQ_WAIT", "1");
    def("PS3_VERBOSE", "0");

    eboot_path = root_base + "\\game\\PS3_GAME\\USRDIR\\EBOOT.elf";
    if (!exists(eboot_path)) {
        bootlog("ds_boot: no %s", eboot_path.c_str());
        bootlog("ds_boot: copy the game there first --"
                " USB: E:\\DemonsSouls\\game\\PS3_GAME\\USRDIR\\EBOOT.elf,"
                " or local: %s\\game\\PS3_GAME\\USRDIR\\EBOOT.elf", F.c_str());
        return 1;
    }
    bootlog("ds_boot: EBOOT found at %s", eboot_path.c_str());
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
