// ui_d3d12.h -- the setup screens' GPU path: Direct2D + DirectWrite drawn onto
// the backend's own swap chain.
//
// Before the guest starts, nothing else presents. The shell hands the backend's
// D3D12 device, command queue and swap chain to this overlay. It wraps each
// back buffer with D3D11On12, draws the UiModel with Direct2D and DirectWrite,
// and presents with vsync. Cinzel / Source Sans 3 and CC0 controller PNGs are
// loaded from packaged Assets after the first frame. Once the player launches,
// the shell calls Shutdown() and the guest owns the swap chain again. The guest's
// render path is untouched.
//
// Every failure says which step failed, with its HRESULT, so ds_boot.log shows
// it. Nothing here throws, and nothing here exits the process.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "ui_model.h"

namespace xbox::ui {

class D3D12Overlay {
public:
    D3D12Overlay();
    ~D3D12Overlay();
    D3D12Overlay(const D3D12Overlay&) = delete;
    D3D12Overlay& operator=(const D3D12Overlay&) = delete;

    /* The backend's objects, passed as void* so this header needs no D3D12
     * headers. Returns false and fills `error` with the failing step and its
     * HRESULT. The objects are referenced, not owned. */
    bool Init(void* d3d12Device, void* commandQueue, void* swapChain,
              std::wstring const& assetDirectory, std::string& error,
              void (*log)(const char*) = nullptr);

    bool Ready() const;

    /* Trim the live D3D11On12 DXGI device. False if unavailable. */
    bool Trim();

    /* Draws one frame of the model and presents it. Also refreshes the
     * model's scroll viewport. False on a GPU error, with the step in `error`. */
    bool DrawFrame(UiModel& model, uint64_t nowMs, std::string& error);

    /* Releases the wrapped back buffers so the swap chain can be resized or
     * presented by the guest. */
    void ReleaseTargets();

    /* Releases everything. After this, Init may be called again. */
    void Shutdown();

    /* The DXGI adapter the device runs on, e.g. "SraKmd_arden". Empty until
     * Init has succeeded. */
    const std::string& AdapterName() const;

    /* Implementation detail, public only so the drawing helpers in
     * ui_d3d12.cpp can name it. Not for use outside that file. */
    struct Impl;

private:
    std::unique_ptr<Impl> p_;
};

} // namespace xbox::ui
