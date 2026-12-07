/*
 * xbox/XboxShell.h -- UWP (Xbox Series X|S Dev Mode) shell for Demon's Souls
 * Recomp (ps3recomp).
 *
 * This is the ONLY C++/WinRT translation unit in the port (locked decision:
 * C++/WinRT header-only C++17 for the UWP shell, NOT /ZW). It implements
 * Windows::ApplicationModel::Core::IFrameworkView + IFrameworkViewSource, the
 * view-provider pair the UWP app framework drives:
 *
 *   Initialize(CoreApplicationView) -- nothing but logging. The CoreWindow
 *                       does not exist yet here; it arrives through SetWindow.
 *   SetWindow(CoreWindow)          -- THE window arrives. This is where the
 *                       CoreWindow is captured and handed to the D3D12 backend
 *                       (rsx_d3d12_backend_set_core_window), because
 *                       CreateSwapChainForCoreWindow needs it. Also where the
 *                       pointer is hidden and the cursor is set.
 *   Load(hstring)                  -- set up the app-local filesystem and the
 *                       environment, then start the PC port's ds_boot_main on
 *                       a background thread.
 *   Run()                          -- activate the window and pump its
 *                       dispatcher on the UI thread while the guest runs on
 *                       the background thread and the frame clock (started
 *                       inside ds_boot_main) presents.
 *   Uninitialize()                 -- stop the frame clock, shut the D3D12
 *                       backend down, join the boot thread.
 *
 * THE NAMESPACE MATTERS. CoreApplication, CoreApplicationView,
 * IFrameworkViewSource and IFrameworkView live in
 * Windows::ApplicationModel::Core. Only CoreWindow and CoreDispatcher are in
 * Windows::UI::Core. Getting this wrong is a compile error, not a runtime one.
 *
 * THE SIGNATURES MATTER TOO, because they are virtual overrides of a WinRT
 * interface -- a wrong parameter or a missing method is silently "not an
 * override" for the ones with defaults, and the app never gets its window:
 *
 *   void Initialize(Windows::ApplicationModel::Core::CoreApplicationView const&)
 *   void SetWindow(Windows::UI::Core::CoreWindow const&)
 *   void Load(winrt::hstring const&)
 *   void Run()
 *   void Uninitialize()
 *
 * "Wrap, don't fork" (locked decision): main.cpp is compiled with
 * COMPILE_DEFINITIONS "main=ds_boot_main" and called here. The guest, the frame
 * clock, the backends, the filesystem and the environment are all the PC port's
 * own code; the shell only supplies the UWP window, lifecycle and filesystem root.
 */
#pragma once

#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.ApplicationModel.h>         /* SuspendingEventArgs, SuspendingOperation */
#include <winrt/Windows.ApplicationModel.Core.h>   /* CoreApplication, IFrameworkView(Source) */
#include <winrt/Windows.UI.Core.h>                 /* CoreWindow, CoreDispatcher */
#include <winrt/Windows.UI.Input.h>                /* CoreCursor, CoreCursorType */
#include <winrt/Windows.Storage.h>                 /* ApplicationData.LocalFolder */
#include <winrt/Windows.Graphics.Display.Core.h>   /* HdmiDisplayInformation: real output resolution */

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "xbox_hardware_tier.h"   /* ConsoleTier, DetectConsoleTier, presets */
#include "xbox_safe_mode.h"       /* recovery::BootGuard: crash-loop safe mode */


/* ---- the app's own WinRT types, under the names the docs use ---- */
using IFrameworkView = winrt::Windows::ApplicationModel::Core::IFrameworkView;
using IFrameworkViewSource = winrt::Windows::ApplicationModel::Core::IFrameworkViewSource;
using CoreApplication = winrt::Windows::ApplicationModel::Core::CoreApplication;
using CoreApplicationView = winrt::Windows::ApplicationModel::Core::CoreApplicationView;
using CoreWindow = winrt::Windows::UI::Core::CoreWindow;
using CoreDispatcher = winrt::Windows::UI::Core::CoreDispatcher;

/* The PC port's entry point: main.cpp's main(), renamed via
 * COMPILE_DEFINITIONS "main=ds_boot_main". Runs the guest to completion. */
extern "C" int ds_boot_main(int argc, char** argv);

/* D3D12 backend UWP hand-off (ps3recomp/libs/video/rsx_d3d12_backend.h). */
extern "C" int rsx_d3d12_backend_init(uint32_t width, uint32_t height, const char* title);
extern "C" void rsx_d3d12_backend_set_core_window(void* core_window);
extern "C" void rsx_d3d12_backend_shutdown(void);
extern "C" void rsx_d3d12_backend_request_quit(void);

struct XboxShell : winrt::implements<XboxShell, IFrameworkViewSource, IFrameworkView>
{
    /* IFrameworkViewSource: CoreApplication::Run asks for a view to drive.
     *
     * Returns *this -- the object handed to CoreApplication::Run, which is a
     * refcounted winrt::make<XboxShell>() allocation, never a stack object.
     * (A stack winrt::implements passed to CoreApplication::Run is the
     * documented cause of the STATUS_HEAP_CORRUPTION fastfail on Xbox boot:
     * CoreApplication keeps its own reference past the caller's scope, and the
     * final Release then frees stack memory.) */
    IFrameworkView CreateView();

    /* IFrameworkView, in the order the framework calls them. */
    void Initialize(CoreApplicationView const& applicationView);
    void SetWindow(CoreWindow const& window);
    void Load(winrt::hstring const& entryPoint);
    void Run();
    void Uninitialize();

private:
    /* App-local filesystem + environment setup (mirrors android/android_main.cpp).
     * Returns 0 on success, nonzero if the game EBOOT is missing. */
    int  setup_filesystem_and_env(std::string& eboot_path);

    /* PLM: a UWP app gets a hard 5-second deadline to get its state on disk
     * before suspension, after which the process is killed. The deferral keeps
     * the app alive while that happens; without one, an Xbox "Quit" during a
     * save loses it. */
    void on_suspending(winrt::Windows::ApplicationModel::SuspendingEventArgs const& args);
    void on_resuming();
    void zero_rumble();

    /* Shows m_fatal as a message on screen (once). The window stays up. */
    void show_fatal_dialog();

    CoreWindow              m_window{ nullptr };
    winrt::event_token      m_sizeChangedToken{};
    winrt::event_token      m_suspendingToken{};
    winrt::event_token      m_resumingToken{};
    std::thread             m_bootThread;
    std::atomic<bool>       m_bootDone{ false };
    std::atomic<bool>       m_quit{ false };
    std::atomic<int>        m_bootRc{ 0 };
    std::string             m_fatal;   /* non-empty: setup failed; Run() keeps the window up and shows it */
    bool                    m_fatalShown{ false };

    /* Detected once at Initialize(), used for the preset and the OSD. */
    xbox::hw::ConsoleTier   m_tier{ xbox::hw::ConsoleTier::DesktopOrUnknown };
    std::unique_ptr<xbox::recovery::BootGuard> m_bootGuard;
    bool                    m_safeMode{ false };
};

/* ---------------------------------------------------------------------------
 * Boot log (LocalState\ds_boot.log)
 *
 * Xbox Dev Mode gives no console, so the first launch on a Series S is
 * diagnosed entirely from this file. It is opened as the first statement of
 * wWinMain, before the apartment and before any WinRT call, and every line is
 * written through and flushed: whatever happens next, the file holds the last
 * step that ran.
 *
 * Files go through CreateFile2FromAppW, not the CRT. The initial file is a
 * fresh per-launch ds_boot.log in GetTempPathW(). Lines written before any
 * file is open are buffered and written in order when one opens. Once the
 * apartment is up, bootlog_relocate_into_localfolder() copies the log to
 * ApplicationData::Current().LocalFolder() -- LocalState\ds_boot.log, the
 * folder Xbox Device Portal exposes -- and appends across launches. Never
 * depend on LOCALAPPDATA here.
 * ------------------------------------------------------------------------- */
bool   bootlog_open(void);                       /* line 1 of wWinMain */
void   bootlog_relocate_into_localfolder(void);  /* after init_apartment */
void   bootlog(char const* fmt, ...);
void   bootlog_last_error(char const* what);
void   bootlog_close(void);
char const* bootlog_path(void);
