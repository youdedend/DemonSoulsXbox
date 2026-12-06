/*
 * xbox/XboxShell.cpp -- UWP (Xbox Series X|S Dev Mode) shell for Demon's Souls
 * Recomp (ps3recomp).
 *
 * C++/WinRT IFrameworkViewSource + IFrameworkView (the ONLY C++/WinRT TU in
 * the port). It wraps the PC port's ds_boot_main (main.cpp's main, renamed via
 * COMPILE_DEFINITIONS "main=ds_boot_main") instead of forking it, supplies the
 * UWP CoreWindow + D3D12 swap chain, sets up the app-local filesystem, and
 * drives the CoreWindow dispatcher on the UI thread while the guest and the
 * frame clock run on background threads.
 *
 * Threading (locked decision):
 *   - UI thread (this file, IFrameworkView::Run): pumps the CoreWindow
 *     dispatcher for input/resize/lifecycle events.
 *   - Boot thread (std::thread started in Load): runs ds_boot_main, which
 *     blocks in ppu_run until the guest exits.
 *   - Frame-clock thread (CreateThread inside ds_boot_main): ticks vblank/flip,
 *     drains the RSX FIFO and presents the swap chain. It binds the swap chain
 *     to the CoreWindow IUnknown handed to the backend in Initialize, so the
 *     swap chain is created on the UI thread's CoreWindow and presented from
 *     the frame-clock thread.
 */
#include <windows.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.Storage.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <direct.h>     /* _mkdir, _chdir, _rmdir */
#include <io.h>         /* _unlink, _stat via <sys/stat.h> */
#include <sys/stat.h>   /* _stat, _S_IFDIR */
#include <dirent.h>     /* UWP shim: DIR / opendir / readdir / closedir (xbox/uwp_fs.c) */

#include "XboxShell.h"
#include "uwp_fs.h"   /* uwp_fs_probe_usb: USB drive probing for game/saves */

/* ------------------------------------------------------------------ helpers */

/* Wide (hstring/wstring) -> narrow ANSI host path. */
static std::string ws2s(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

/* Create a directory and any missing parents (mirrors android_main.cpp's mkdirs). */
static bool mkdirs(const std::string& dir)
{
    for (size_t i = 1; i <= dir.size(); i++) {
        if (i == dir.size() || dir[i] == '\\' || dir[i] == '/') {
            std::string part = dir.substr(0, i);
            if (!part.empty() && _mkdir(part.c_str()) != 0) {
                struct _stat st;
                if (_stat(part.c_str(), &st) != 0) return false;   /* not created, but exists? */
            }
        }
    }
    struct _stat st;
    return _stat(dir.c_str(), &st) == 0;
}

static bool exists(const std::string& p)
{
    struct _stat st;
    return _stat(p.c_str(), &st) == 0;
}

/* A default: set only when the variable is not already set (mirrors android's def()). */
static void def(const char* k, const char* v)
{
    if (!getenv(k)) _putenv_s(k, v);
}

/* Recursively remove a directory tree (used to wipe the HDD1 cache, like android). */
static void remove_dir(const std::string& dir)
{
    DIR* d = opendir(dir.c_str());
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        std::string p = dir + "\\" + e->d_name;
        struct _stat st;
        if (_stat(p.c_str(), &st) == 0 && (st.st_mode & _S_IFDIR))
            remove_dir(p);
        else
            _unlink(p.c_str());
    }
    closedir(d);
    _rmdir(dir.c_str());
}

/* des.ini: KEY=VALUE per line, applied before the defaults (which never
 * overwrite what it set). Mirrors android_main.cpp's apply_ini. */
static void apply_ini(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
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
        const char* v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        _putenv_s(k, v);
        fprintf(stderr, "[xbox] des.ini: %s=%s\n", k, v);
    }
    fclose(f);
}

/* ------------------------------------------------------------------ IFrameworkViewSource */

winrt::Windows::UI::Core::IFrameworkView XboxShell::CreateView()
{
    return *this;
}

/* ------------------------------------------------------------------ IFrameworkView */

/* Query the real output resolution via HdmiDisplayInformation. CoreWindow
 * reports 1080p even on a 4K HDMI output, so it is NOT a reliable size. This
 * is the UWP way to get the active display mode's raw pixel dimensions. */
static void query_hdmi_resolution(uint32_t& w, uint32_t& h)
{
    w = 1920; h = 1080;   /* safe fallback */
    try {
        auto hdmi = winrt::Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
        if (hdmi) {
            auto mode = hdmi.GetCurrentDisplayMode();
            if (mode) {
                uint32_t rw = mode.ResolutionWidthInRawPixels();
                uint32_t rh = mode.ResolutionHeightInRawPixels();
                if (rw > 0 && rh > 0) {
                    w = rw;
                    h = rh;
                }
            }
        }
    } catch (...) {
        /* HdmiDisplayInformation can throw if no display is bound yet; keep
         * the 1080p fallback. */
    }
    fprintf(stderr, "[xbox] HDMI output: %ux%u\n", w, h);
}

void XboxShell::Initialize(winrt::Windows::UI::Core::CoreApplication const&)
{
    /* Capture the CoreWindow on the UI thread and hand it to the D3D12
     * backend. The backend stores it (as IUnknown, AddRef'd). */
    m_coreWindow = winrt::Windows::UI::Core::CoreWindow::GetForCurrentThread();
    if (!m_coreWindow) {
        fprintf(stderr, "[xbox] ERROR: no CoreWindow on the UI thread\n");
        return;
    }
    rsx_d3d12_backend_set_core_window(winrt::get_abi(m_coreWindow));
    fprintf(stderr, "[xbox] CoreWindow handed to the D3D12 backend\n");

    /* Create the D3D12 device + swap chain ON THE UI THREAD. CreateSwapChainForCoreWindow
     * binds to the CoreWindow's dispatcher, so it must be created here; doing it
     * on the frame-clock thread risks the ~250 ms Xbox activation watchdog
     * firing before the swap chain is up. Query the real HDMI resolution first
     * (CoreWindow reports 1080p at 4K). The frame clock's later rsx_d3d12_backend_init
     * call is a no-op (idempotent guard in rsx_d3d12_backend_init), so the swap
     * chain is created exactly once, on the UI thread, and presented from the
     * frame-clock thread. */
    uint32_t w = 0, h = 0;
    query_hdmi_resolution(w, h);
    if (rsx_d3d12_backend_init(w, h, "Demon's Souls Recomp (ps3recomp)") != 0) {
        fprintf(stderr, "[xbox] ERROR: D3D12 backend init on the UI thread failed\n");
    }
}

int XboxShell::setup_filesystem_and_env(std::string& eboot_path)
{
    /* The app's local folder (no capability needed for the app's own data).
     * Everything the game reads/writes lives under here, mirroring the
     * Android layout: <local>/game/PS3_GAME/USRDIR/EBOOT.elf, <local>/hdd0,
     * <local>/hdd1, <local>/no_flash, <local>/gamedata, <local>/logs. */
    auto local = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
    const std::string F = ws2s(std::wstring(local));
    if (F.empty()) {
        fprintf(stderr, "[xbox] ERROR: no local folder path\n");
        return 1;
    }

    if (_chdir(F.c_str()) != 0)
        fprintf(stderr, "[xbox] chdir %s failed (continuing)\n", F.c_str());

    /* Logs first, unbuffered, so a crash loses nothing. */
    const std::string logs = F + "\\logs";
    mkdirs(logs);
    for (const char* n : {"out", "err"}) {
        const std::string cur = logs + "\\last_run_" + n + ".txt";
        if (exists(cur)) _rename(cur.c_str(), (logs + "\\last_run_" + n + "_prev.txt").c_str());
    }
    if (!freopen((logs + "\\last_run_out.txt").c_str(), "w", stdout))
        fprintf(stderr, "[xbox] stdout log freopen failed\n");
    if (!freopen((logs + "\\last_run_err.txt").c_str(), "w", stderr))
        fprintf(stderr, "[xbox] stderr log freopen failed\n");
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    apply_ini(F + "\\des.ini");

    /* USB root probing. The game's disc (EBOOT.elf) and saves may live on a
     * USB drive mounted by the Xbox Dev Mode host (e.g. E:\DemonsSouls). The
     * AppContainer token blocks the standard CRT fopen/open on USB paths, so
     * uwp_fs_probe_usb() uses CreateFile2FromAppW to find a reachable USB
     * folder. If found, the PS3_* env vars and the EBOOT path point there,
     * with the LocalFolder as fallback. */
    char usb_root[512] = "";
    uwp_fs_probe_usb("DemonsSouls", usb_root, sizeof usb_root);
    if (usb_root[0]) {
        fprintf(stderr, "[xbox] USB game folder found: %s\n", usb_root);
        _putenv_s("PS3_USB_ROOT", usb_root);
    } else {
        fprintf(stderr, "[xbox] no USB game folder; using local folder\n");
    }

    /* Drives and saves (mirror android_main.cpp). The HDD1 cache is wiped
     * before every run: a killed run leaves truncated files there.
     * Prefer USB root if found; LocalFolder is the fallback. */
    std::string root_base = usb_root[0] ? std::string(usb_root) : F;
    def("PS3_HDD0_ROOT", (root_base + "\\hdd0").c_str());
    def("PS3_HDD1_ROOT", (root_base + "\\hdd1").c_str());
    def("PS3_DEV_FLASH", (root_base + "\\no_flash").c_str());
    def("PS3_GAMEDATA_ROOT", (root_base + "\\gamedata").c_str());
    for (const char* k : {"PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_DEV_FLASH", "PS3_GAMEDATA_ROOT"}) {
        const char* d = getenv(k);
        if (!d || !*d) continue;
        if (!strcmp(k, "PS3_HDD1_ROOT")) remove_dir(std::string(d) + "\\cache");
        mkdirs(d);
    }

    def("PS3_VFS_ROOT", root_base.c_str());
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
        fprintf(stderr,
                "[xbox] no %s\n"
                "[xbox] copy your game there first (USB: E:\\DemonsSouls\\game\\PS3_GAME\\USRDIR\\EBOOT.elf, "
                "or local: %s\\game\\PS3_GAME\\USRDIR\\EBOOT.elf)\n",
                eboot_path.c_str(), F.c_str());
        return 1;
    }
    return 0;
}

void XboxShell::Load(winrt::Windows::UI::Core::CoreApplication const&,
                     winrt::Windows::Foundation::Collections::IVectorPair<winrt::IStringValue, winrt::IStringValue> const&)
{
    m_running = true;

    std::string eboot;
    if (setup_filesystem_and_env(eboot) != 0) {
        m_bootRc = 1;
        m_bootDone = true;
        return;
    }

    fprintf(stderr, "[xbox] starting ds_boot_main on a background thread\n");

    /* Run the PC port's main on a background thread. It blocks in ppu_run
     * until the guest exits; while it does, the UI thread (Run) pumps the
     * CoreWindow dispatcher and the frame-clock thread (started inside
     * ds_boot_main) presents. */
    m_bootThread = std::thread([this, eboot]() {
        char arg0[] = "DemonsSoulsRecomp";
        std::string a1 = eboot;
        char* argv[] = { arg0, a1.data(), nullptr };
        m_bootRc = ds_boot_main(2, argv);
        m_bootDone = true;
    });
}

void XboxShell::Run()
{
    if (!m_coreWindow) {
        /* No window to pump (shouldn't happen for a UWP game): just wait for
         * the boot to finish. */
        while (m_running && !m_bootDone) Sleep(10);
        return;
    }

    /* Pump the CoreWindow dispatcher on the UI thread for input / resize /
     * lifecycle events while the guest and frame clock run elsewhere. */
    while (m_running && !m_bootDone) {
        m_coreWindow.Dispatcher().ProcessEvents(winrt::Windows::UI::Core::CoreDispatcherPriority::High);
        Sleep(1);
    }

    if (m_bootDone)
        fprintf(stderr, "[xbox] ds_boot_main returned %d\n", m_bootRc);
}

void XboxShell::Uninitialize()
{
    m_running = false;

    /* Ask the frame-clock thread to stop presenting and go idle, then give it
     * a moment (its loop sleeps ~4 ms) to observe the quit before the backend
     * releases the device/swap chain. */
    if (m_coreWindow) {
        rsx_d3d12_backend_request_quit();
        Sleep(30);
    }
    rsx_d3d12_backend_shutdown();

    if (m_bootThread.joinable())
        m_bootThread.join();

    fprintf(stderr, "[xbox] shell uninitialized (boot rc %d)\n", m_bootRc);
}

/* ------------------------------------------------------------------ entry */

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    XboxShell shell;
    winrt::Windows::UI::Core::CoreApplication app;
    app.Run(shell);

    winrt::uninit_apartment();
    return 0;
}
