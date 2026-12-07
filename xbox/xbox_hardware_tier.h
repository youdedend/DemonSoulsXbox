// xbox/xbox_hardware_tier.h -- Series S / Series X detection + render presets.
//
// `GetGamingDeviceModelInformation` (gamingdeviceinformation.h, OneCore) tells
// us which console we are on, so the port can pick a sane internal resolution
// and frame target before the first frame instead of shipping one compromise
// setting to a 4 TFLOPS Series S and a 12 TFLOPS Series X alike.
//
// SDK note: only the Xbox One device ids are in the base
// `gamingdeviceinformation.h` through SDK 10.0.16299. The Series S/X ids are
// declared by newer SDK revisions, and this project builds against whatever
// SDK the machine has, so the two constants are defined here when the header
// does not provide them. The values are the documented
// GAMING_DEVICE_DEVICE_ID hardware ids; a definition only takes effect when
// the header left the name undeclared, so there is no conflict on a new SDK.
//
// Derived from templates/xbox_hardware_tier.h in youdedend/xbox-uwp-playbook,
// extended for header-version portability and wired into XboxShell.
#pragma once

#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <gamingdeviceinformation.h>
#endif

#ifndef GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S
#define GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S 0x26D3A3F0
#endif
#ifndef GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S_DEVKIT
#define GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S_DEVKIT 0x1BCCB2F0
#endif
#ifndef GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X
#define GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X 0x61D682F0
#endif
#ifndef GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT
#define GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT 0x21B2F1F0
#endif

namespace xbox::hw {

enum class ConsoleTier {
    DesktopOrUnknown,
    XboxOne,
    SeriesS,
    SeriesX
};

enum class QualityPreset {
    Performance,
    Balanced,
    Quality
};

struct RenderPresetConfig {
    uint32_t internalWidth  = 1280;
    uint32_t internalHeight = 720;
    uint32_t targetFps      = 30;
    bool     enableFsr1     = true;
    bool     lighterTextures = false;
};

// Name for the boot log / OSD, so a support report says which console it was.
inline const char* TierName(ConsoleTier t) noexcept {
    switch (t) {
    case ConsoleTier::SeriesS: return "Xbox Series S";
    case ConsoleTier::SeriesX: return "Xbox Series X";
    case ConsoleTier::XboxOne: return "Xbox One";
    default:                   return "Desktop/Unknown";
    }
}

inline ConsoleTier DetectConsoleTier() noexcept {
#if defined(_WIN32)
    GAMING_DEVICE_MODEL_INFORMATION info{};
    if (FAILED(GetGamingDeviceModelInformation(&info)) ||
        info.vendorId != GAMING_DEVICE_VENDOR_ID_MICROSOFT) {
        return ConsoleTier::DesktopOrUnknown;
    }
    switch (info.deviceId) {
    case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S:
    case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_S_DEVKIT:
        return ConsoleTier::SeriesS;
    case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X:
    case GAMING_DEVICE_DEVICE_ID_XBOX_SERIES_X_DEVKIT:
        return ConsoleTier::SeriesX;
    default:
        return ConsoleTier::XboxOne;
    }
#else
    return ConsoleTier::DesktopOrUnknown;
#endif
}

inline RenderPresetConfig GetDefaultPreset(ConsoleTier tier, QualityPreset preset) noexcept {
    if (tier == ConsoleTier::SeriesX) {
        switch (preset) {
        case QualityPreset::Performance: return {1920, 1080, 60, true,  false};
        case QualityPreset::Quality:     return {2560, 1440, 30, true,  false};
        case QualityPreset::Balanced:
        default:                         return {1920, 1080, 30, true,  false};
        }
    }
    // Series S (4 TFLOPS, 5,120 MiB UWP ceiling) and the unknown-hardware
    // fallback: 720p internal is the safe default, the title itself is a 720p
    // PS3 game and the backend upscales to the HDMI mode.
    switch (preset) {
    case QualityPreset::Performance: return {1280, 720,  60, true,  true};
    case QualityPreset::Quality:     return {1920, 1080, 30, false, false};
    case QualityPreset::Balanced:
    default:                         return {1280, 720,  30, true,  false};
    }
}

} // namespace xbox::hw
