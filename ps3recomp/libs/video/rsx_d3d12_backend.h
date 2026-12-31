/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU commands to Direct3D 12 rendering.
 * Implements the rsx_backend callback interface.
 *
 * Architecture:
 *   rsx_commands.c (state tracking) → rsx_backend callbacks → this file
 *                                                               ↓
 *                                                         D3D12 device
 *                                                         swap chain
 *                                                         command lists
 *                                                         pipeline states
 *
 * Current scope (Phase 1):
 *   - Device/swap chain creation
 *   - Clear to RSX clear color
 *   - Present with vsync
 *   - Basic triangle rendering (vertex position + color)
 *
 * Future phases:
 *   - Texture upload and sampling
 *   - RSX vertex/fragment program → HLSL translation
 *   - Framebuffer resolve and display buffer management
 *   - Depth/stencil buffer creation
 */

#ifndef PS3RECOMP_RSX_D3D12_BACKEND_H
#define PS3RECOMP_RSX_D3D12_BACKEND_H

#include "rsx_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Set before init; callback receives preformatted diagnostics, including failures. */
void rsx_d3d12_backend_set_log_callback(void (*cb)(const char*));

/* Initialize the D3D12 backend.
 * Creates a Win32 window, D3D12 device, swap chain, and registers
 * as the active rsx_backend.
 * Returns 0 on success, -1 on failure. */
int rsx_d3d12_backend_init(u32 width, u32 height, const char* title);

/* Call once after des.ini has been applied and before the guest runs. Re-reads DES_RES, DES_RES_SCALE, LD_RES_SCALE,
 * DES_TEXPACK, DES_TEXPACK_DIR and DES_TEXPACK_MB (the backend init runs before des.ini, so it must not latch them). */
void rsx_d3d12_on_game_launch(void);

/* UWP only: hand the backend the CoreWindow (as IUnknown*) the swap chain
 * should bind to with CreateSwapChainForCoreWindow. The IFrameworkView shell
 * calls this on the UI thread after CoreWindow is up, before the frame clock
 * / guest boot starts on a background thread. Passing NULL is a no-op.
 * (Declared with void* so this header does not pull in <windows.h>.) */
void rsx_d3d12_backend_set_core_window(void* core_window);

/* UWP only: the backend's D3D12 device, command queue and swap chain, for the
 * setup overlay (xbox/ui/ui_d3d12.cpp). The overlay presents only before the
 * guest starts; the shell calls its Shutdown() before ds_boot_main, so the
 * guest owns the swap chain from then on. Each out-parameter may be NULL.
 * Returns the objects as void* (ID3D12Device*, ID3D12CommandQueue*,
 * IDXGISwapChain3*), not owned. */
void rsx_d3d12_backend_ui_handles(void** device, void** cmd_queue, void** swap_chain);

/* UWP only: ask the frame-clock thread to stop presenting and go idle, so a
 * subsequent rsx_d3d12_backend_shutdown cannot race a present. The frame clock
 * observes it through rsx_d3d12_backend_pump_messages, which then returns -1.
 * No-op on desktop. */
void rsx_d3d12_backend_request_quit(void);

/* UWP only: trim DXGI-managed allocations before the PLM suspension deadline.
 * No-op on desktop; the backend retains ownership of the D3D12 device. */
void rsx_d3d12_backend_trim(void);

/* Query/resync before frame recording and after external overlay presentation.
 * Recovery is UI-thread-only, once per process, RESET only (never HUNG). */
int rsx_d3d12_backend_device_status(void);
int rsx_d3d12_resync_swapchain(void);
int rsx_d3d12_backend_recover(void);

/* Shut down the D3D12 backend and release all resources. */
void rsx_d3d12_backend_shutdown(void);

/* Process Win32 messages. Returns 0 normally, -1 if window closed. */
int rsx_d3d12_backend_pump_messages(void);

/* Force a present (useful for debugging). */
void rsx_d3d12_backend_present(void);

#ifdef __cplusplus
}
#endif
#endif
