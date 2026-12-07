// xbox/xbox_hardware_tier.h -- Series S / Series X detection + render presets.
//
// `GetGamingDeviceModelInformation` (gamingdeviceinformation.h, OneCore) tells
// us which console we are on, so the port can pick a sane internal resolution
// and frame target before the first frame instead of shipping one compromise
// setting to a 4 TFLOPS Series S and a 12 TFLOPS Series X alike.
//
// The device ids below are the documented GAMING_DEVICE_DEVICE_ID values:
//   Xbox One / One S / One X / One X dev kit: 0x768BAE26 / 0x2A7361D9 /
//     0x5AD617C7 / 0x10F7CDE3 (Microsoft Learn, gamingdeviceinformation.h).
//   Series S 0x1D27FABB, Series X 0x2F7A3DFF, Series X dev kit 0xDE8A5661
//     (Microsoft DirectX-on-Xbox blog, April 2022 Xbox recovery; the same
//     values are used by microsoft/Xbox-ATG-Samples SystemInfo.cpp).
// No documented Series S dev-kit id was found, so a Series S dev kit reports
// as an unrecognised Microsoft device and gets the safe Series S preset.
//
// The ids are compared as uint32_t, not as the SDK enum, so the header does
// not depend on which SDK revision is installed. An id that is not in the
// table is reported as XboxUnknown, never as XboxOne.
#pragma once

#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <gamingdeviceinformation.h>
#endif

/* Documented GAMING_DEVICE_DEVICE_ID values (see the header comment). */
constexpr uint32_t kDeviceIdXboxOne           = 0x768BAE26u;
constexpr uint32_t kDeviceIdXboxOneS          = 0x2A7361D9u;
constexpr uint32_t kDeviceIdXboxOneX          = 0x5AD617C7u;
constexpr uint32_t kDeviceIdXboxOneXDevkit    = 0x10F7CDE3u;
constexpr uint32_t kDeviceIdXboxSeriesS       = 0x1D27FABBu;
constexpr uint32_t kDeviceIdXboxSeriesX       = 0x2F7A3DFFu;
constexpr uint32_t kDeviceIdXboxSeriesXDevkit = 0xDE8A5661u;

namespace xbox::hw {

enum class ConsoleTier {
    DesktopOrUnknown,   /* not a Microsoft console, or the query failed */
    XboxOne,
    SeriesS,
    SeriesX,
    XboxUnknown         /* Microsoft console with a device id not in the table */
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
    case ConsoleTier::XboxUnknown: return "Xbox (unrecognised device id)";
    default:                   return "Desktop/Unknown";
    }
}

/* Detects the console. The optional out-parameters carry the raw query result
 * for the boot log: the HRESULT, and the vendor and device ids as returned. */
inline ConsoleTier DetectConsoleTier(uint32_t* vendorOut = nullptr,
                                     uint32_t* deviceOut = nullptr,
                                     long* hrOut = nullptr) noexcept {
#if defined(_WIN32)
    GAMING_DEVICE_MODEL_INFORMATION info{};
    HRESULT const hr = GetGamingDeviceModelInformation(&info);
    if (hrOut) *hrOut = static_cast<long>(hr);
    if (FAILED(hr)) return ConsoleTier::DesktopOrUnknown;

    uint32_t const vendor = static_cast<uint32_t>(info.vendorId);
    uint32_t const device = static_cast<uint32_t>(info.deviceId);
    if (vendorOut) *vendorOut = vendor;
    if (deviceOut) *deviceOut = device;
    if (vendor != static_cast<uint32_t>(GAMING_DEVICE_VENDOR_ID_MICROSOFT))
        return ConsoleTier::DesktopOrUnknown;

    switch (device) {
    case kDeviceIdXboxSeriesS:
        return ConsoleTier::SeriesS;
    case kDeviceIdXboxSeriesX:
    case kDeviceIdXboxSeriesXDevkit:
        return ConsoleTier::SeriesX;
    case kDeviceIdXboxOne:
    case kDeviceIdXboxOneS:
    case kDeviceIdXboxOneX:
    case kDeviceIdXboxOneXDevkit:
        return ConsoleTier::XboxOne;
    default:
        return ConsoleTier::XboxUnknown;
    }
#else
    (void)vendorOut; (void)deviceOut; (void)hrOut;
    return ConsoleTier::DesktopOrUnknown;
#endif
}

/* The UWP memory ceiling for the tier, in MiB, for the System & Logs tab. 0
 * means this build has no measured figure for the tier, and the screen says
 * "not reported" rather than showing a guess. */
inline uint32_t RamBudgetMiB(ConsoleTier tier) noexcept {
    return tier == ConsoleTier::SeriesS || tier == ConsoleTier::SeriesX ? 5120u : 0u;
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
