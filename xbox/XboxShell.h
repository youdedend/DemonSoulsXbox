/*
 * xbox/XboxShell.h -- UWP (Xbox Series X|S Dev Mode) shell for Demon's Souls
 * Recomp (ps3recomp).
 *
 * This is the ONLY C++/WinRT translation unit in the port (locked decision:
 * C++/WinRT header-only C++17 for the UWP shell, NOT /ZW). It implements
 * Windows::UI::Core::IFrameworkView, which the UWP app framework drives:
 *
 *   Initialize  -- capture the CoreWindow and hand it to the D3D12 backend
 *                       (rsx_d3d12_backend_set_core_window) so the frame clock
 *                       can bind a swap chain to it via CreateSwapChainForCoreWindow.
 *   Load        -- set up the app-local filesystem and environment, then start
 *                       the PC port's ds_boot_main on a background thread.
 *   Run         -- pump the CoreWindow dispatcher on the UI thread while the
 *                       guest runs on the background thread; the frame-clock
 *                       thread (started inside ds_boot_main) presents from there.
 *   Uninitialize -- stop the frame clock, shut the D3D12 backend down, join the
 *                       boot thread.
 *
 * "Wrap, don't fork" (locked decision): main.cpp is compiled with
 * COMPILE_DEFINITIONS "main=ds_boot_main" and called here. The guest, the frame
 * clock, the backends, the filesystem and the environment are all the PC port's
 * own code; the shell only supplies the UWP window, lifecycle and filesystem root.
 */
#pragma once

#include <windows.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.Foundation.Collections.h>   /* IVectorPair, used by IFrameworkView::Load */
#include <winrt/Windows.Graphics.Display.Core.h>     /* HdmiDisplayInformation: real output resolution (CoreWindow reports 1080p at 4K) */

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

/* The PC port's entry point: main.cpp's main(), renamed via
 * COMPILE_DEFINITIONS "main=ds_boot_main". Runs the guest to completion. */
extern "C" int ds_boot_main(int argc, char** argv);

/* D3D12 backend UWP hand-off (ps3recomp/libs/video/rsx_d3d12_backend.h). */
extern "C" int rsx_d3d12_backend_init(uint32_t width, uint32_t height, const char* title);
extern "C" void rsx_d3d12_backend_set_core_window(void* core_window);
extern "C" void rsx_d3d12_backend_shutdown(void);
extern "C" void rsx_d3d12_backend_request_quit(void);

struct XboxShell : winrt::implements<winrt::Windows::UI::Core::IFrameworkViewSource,
                                      winrt::Windows::UI::Core::IFrameworkView>
{
    /* IFrameworkViewSource: CoreApplication::Run asks for a view to drive. */
    winrt::Windows::UI::Core::IFrameworkView CreateView() override;

    void Initialize(winrt::Windows::UI::Core::CoreApplication const& application) override;
    void Load(winrt::Windows::UI::Core::CoreApplication const& application,
              winrt::Windows::Foundation::Collections::IVectorPair<winrt::IStringValue, winrt::IStringValue> const& arguments) override;
    void Run() override;
    void Uninitialize() override;

private:
    /* App-local filesystem + environment setup (mirrors android/android_main.cpp).
     * Returns 0 on success, nonzero if the game EBOOT is missing. */
    int  setup_filesystem_and_env(std::string& eboot_path);

    winrt::Windows::UI::Core::CoreWindow m_coreWindow{ nullptr };
    std::thread                         m_bootThread;
    std::atomic<bool>                   m_bootDone{ false };
    int                                m_bootRc = 0;
    bool                               m_running = false;
};
