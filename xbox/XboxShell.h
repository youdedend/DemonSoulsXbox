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
 *   Load(hstring)                  -- remember LocalState, no scan or guest start.
 *                       Run presents Frame 1 before preferences/scanning.
 *   Run()                          -- draws the in-app setup UI (D3D12 overlay,
 *                       tabs, controller and keyboard input) until the player
 *                       picks Launch. Launch releases the overlay and starts the
 *                       PC port's ds_boot_main on a background thread; the
 *                       frame clock (started inside ds_boot_main) then presents.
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

#include "xbox_hardware_tier.h"   /* ConsoleTier, DetectConsoleTier, presets */
#include "xbox_safe_mode.h"       /* recovery::BootGuard: crash-loop safe mode */
#include "ui/ui_model.h"          /* the setup screens' state and input (no WinRT) */
#include "ui/ui_d3d12.h"          /* D3D12 overlay drawn on the backend's swap chain */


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
extern "C" uint64_t ds_boot_lifted_function_count(void);

/* D3D12 backend UWP hand-off (ps3recomp/libs/video/rsx_d3d12_backend.h). */
extern "C" int rsx_d3d12_backend_init(uint32_t width, uint32_t height, const char* title);
extern "C" void rsx_d3d12_backend_set_core_window(void* core_window);
extern "C" void rsx_d3d12_backend_shutdown(void);
extern "C" void rsx_d3d12_backend_request_quit(void);
extern "C" void rsx_d3d12_backend_ui_handles(void** device, void** cmd_queue, void** swap_chain);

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
    /* App-local filesystem + environment setup (mirrors android/android_main.cpp)
     * for the image the player chose. Returns 0 on success. Runs once, at launch. */
    int  setup_filesystem_and_env(std::string const& eboot_path);

    /* The setup UI. refresh_scan probes the storage roots and game images
     * (after Frame 1, and each X press); refresh_hardware publishes the facts the System
     * tab shows; start_overlay brings up the D3D12 overlay on the backend's
     * swap chain; begin_launch is the only place the guest starts. */
    void refresh_scan();
    void refresh_browser(std::string path);
    void refresh_hardware();
    void load_persisted_preferences();
    void load_des_ini();   /* LocalState\des.ini -> Options > Game settings */
    void save_des_ini();   /* the page's changes, merged into des.ini atomically */
    void persist_preferences();
    void apply_quality_settings();
    void persist_game_path(std::string const& path);
    void clear_saved_game_path();
    void export_boot_log();
    /* Round 64 Diagnostic Controls maintenance. Never throws; results go to the row's status text. */
    void clear_shader_cache();   /* LocalState\shader_cache: delete the cached DXBC/PSO files */
    void backup_saves();         /* savedata -> USB\savedata_backup, else LocalState\savedata_backup */
    void restore_saves();        /* USB\savedata_backup, else LocalState\savedata_backup -> savedata (two-press, Round 67) */
    void start_overlay();
    bool recover_graphics();
    void stop_graphics(std::string const& error);
    void begin_launch(std::string const& eboot, bool diagnostic = false);
    static DWORD WINAPI guest_thread_entry(void* self);
    DWORD run_boot_thread();

    /* PLM: a UWP app gets a hard 5-second deadline to get its state on disk
     * before suspension, after which the process is killed. The deferral keeps
     * the app alive while that happens; without one, an Xbox "Quit" during a
     * save loses it. */
    void on_suspending(winrt::Windows::ApplicationModel::SuspendingEventArgs const& args);
    void on_resuming();
    void zero_rumble();

    CoreWindow              m_window{ nullptr };
    winrt::event_token      m_sizeChangedToken{};
    winrt::event_token      m_suspendingToken{};
    winrt::event_token      m_resumingToken{};
    winrt::event_token      m_backRequestedToken{};
    HANDLE                  m_bootThread = nullptr;
    HANDLE                  m_telemetryStop = nullptr;
    HANDLE                  m_telemetryThread = nullptr;
    std::string             m_bootPath;
    std::atomic<bool>       m_bootDone{ false };
    std::atomic<bool>       m_quit{ false };
    std::atomic<int>        m_bootRc{ 0 };
    /* Setup UI state. Only the UI thread touches these. */
    xbox::ui::UiModel       m_ui;
    xbox::ui::InputRouter   m_input;
    std::unique_ptr<xbox::ui::D3D12Overlay> m_overlay;
    std::string             m_lastOverlayErr;
    std::string             m_adapter;      /* DXGI adapter the overlay runs on */
    std::string             m_localRoot;    /* LocalState path, for the scan */
    std::string             m_customGameFolder;
    std::string             m_settingsFilePath;
    std::string             m_forceSafeFilePath;
    uint32_t                m_safeModeCrashCount = 0;
    uint32_t                m_outW = 1920;  /* HDMI output, for the System tab */
    uint32_t                m_outH = 1080;
    uint32_t                m_outHz = 0;
    bool                    m_dryRun = false;
    bool                    m_dryRunAttempted = false;
    bool                    m_firstFramePresented = false;
    bool                    m_graphicsRecoveryUsed = false;
    bool                    m_graphicsStopped = false;
    bool                    m_launched{ false };   /* the guest has been started */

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
