// ui_theme.h -- the port's single source of colour, Liquid Glass materials,
// type scale and 10-foot TV spacing.
//
// Every screen, hint bar and OSD colour in this build comes from here; there
// are no raw hex literals in widget code. The palette is the Demon's Souls
// Nexus Obsidian Liquid Glass theme: deep Boletaria fog backdrop, smoked
// translucent glass slabs with top specular rim highlights, muted antique-gold
// refraction accents, and warm bone text.
//
//   bg            #0E1014   full-bleed backdrop, Boletaria art and fog sit on it
//   accent        #D4A44A   focus ring, ENCRYPTED state, active pill, specular warm tint
//   textPrimary   #F2EFE9   headings, values
//   textMuted     #B4B0A8   secondary text, hints
//
// The other tokens (glass surfaces, specular rims, border, status colours) are
// derived from those four and verified against WCAG AA in
// xbox/ui/tests/test_theme_contrast.cpp.
//
// Sizes are authored at a 1920x1080 baseline and scaled by the caller with
// `ScaleFor(height)`, so a 4K output gets proportionally larger type instead
// of microscopic text.
//
// Reference: references/xbox-console-ui-design.md (youdedend/xbox-uwp-playbook)
//   TV safe area ......... 5% -> 96 px L/R, 54 px T/B at 1080p
//   body text ............ 22-26 px (26 px used below)
//   section heading ...... 28-34 px (32 px used below)
//   hero title ........... 48-64 px (56 px used below)
//   footer hint bar ...... 20-22 px (22 px used below)
//   contrast ............. text >= 4.5:1, headings and status >= 3:1
#pragma once

#include <cmath>
#include <cstdint>

namespace xbox::ui {

struct Rgba8 { uint8_t r, g, b, a; };

// WCAG 2.x relative luminance: sRGB is linearised first.
inline double RelativeLuminance(Rgba8 c) noexcept {
    auto lin = [](uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : std::pow((s + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
}

inline double ContrastRatio(Rgba8 a, Rgba8 b) noexcept {
    const double la = RelativeLuminance(a), lb = RelativeLuminance(b);
    const double hi = la > lb ? la : lb, lo = la > lb ? lb : la;
    return (hi + 0.05) / (lo + 0.05);
}

// The theme. One instance; mirrored in DESIGN.md and ui_theme_c.h.
struct ThemeTokens {
    // Surfaces, darkest to lightest.
    Rgba8 bg              { 0x0E, 0x10, 0x14, 0xFF };  // #0E1014 fog-dark backdrop
    Rgba8 surface         { 0x17, 0x1A, 0x20, 0xFF };  // #171A20 smoked glass body tint
    Rgba8 surfaceElevated { 0x1E, 0x22, 0x29, 0xFF };  // #1E2229 elevated glass capsule / pill
    Rgba8 border          { 0x3A, 0x40, 0x4A, 0xFF };  // #3A404A outer glass edge hairline
    Rgba8 accentSoft      { 0x3A, 0x30, 0x20, 0xFF };  // #3A3020 warm gold refraction behind focus

    // Liquid Glass optical highlights & shadows (composited over frosted plate + surface tint).
    Rgba8 glassRimTop     { 0xFF, 0xF8, 0xEA, 0x38 };  // top specular crest (warm ivory sheen)
    Rgba8 glassRimSide    { 0xD8, 0xE2, 0xF0, 0x1A };  // cool lateral edge refraction
    Rgba8 glassSheen      { 0xFF, 0xFD, 0xF8, 0x12 };  // upper-third inner glass reflection wash
    Rgba8 glassShadow     { 0x04, 0x06, 0x09, 0x90 };  // deep ambient contact shadow beneath slabs
    Rgba8 glassPill       { 0x12, 0x15, 0x1B, 0xD8 };  // floating nav & footer capsule glass base

    // Type.
    Rgba8 textPrimary     { 0xF2, 0xEF, 0xE9, 0xFF };  // #F2EFE9 warm bone primary text
    Rgba8 textMuted       { 0xB4, 0xB0, 0xA8, 0xFF };  // #B4B0A8 secondary labels & hints

    // Accent and status. READY uses success, ENCRYPTED uses accent, NOT FOUND
    // uses danger (a crimson lifted until it clears 3:1 on surface).
    Rgba8 accent          { 0xD4, 0xA4, 0x4A, 0xFF };  // #D4A44A antique Boletaria gold
    Rgba8 focusRing       { 0xD4, 0xA4, 0x4A, 0xFF };  // #D4A44A focus border & active capsule
    Rgba8 danger          { 0xE8, 0x70, 0x5F, 0xFF };  // #E8705F
    Rgba8 success         { 0x7F, 0xBF, 0x7A, 0xFF };  // #7FBF7A
    Rgba8 buttonA         { 0x10, 0x7C, 0x10, 0xFF };  // Xbox A green
    Rgba8 buttonB         { 0xA4, 0x26, 0x2C, 0xFF };  // Xbox B crimson
    Rgba8 buttonX         { 0x00, 0x63, 0xB1, 0xFF };  // Xbox X blue
    Rgba8 buttonY         { 0xD4, 0xA4, 0x4A, 0xFF };  // Xbox Y antique gold
    Rgba8 buttonText      { 0xF2, 0xEF, 0xE9, 0xFF };  // glyph labels on A/B/X

    // 10-foot type scale, px at 1080p.
    int bodyPx     = 26;
    int headingPx  = 32;
    int heroPx     = 56;
    int hintBarPx  = 22;

    // 5% TV overscan safe area at 1080p.
    int safeX      = 96;
    int safeY      = 54;

    // Liquid Glass corner radii (px at 1080p).
    int glassRadiusLg = 22;
    int glassRadiusMd = 14;
    int glassRadiusPill = 26;

    // Focus/animation timing: one cohesive exponential ease-out.
    int focusMs    = 160;
};

inline const ThemeTokens& Tokens() noexcept {
    static const ThemeTokens t;
    return t;
}

// Everything scales off the real output height so 4K is not 1080p type.
inline float ScaleFor(uint32_t outputHeight) noexcept {
    const float s = (float)outputHeight / 1080.0f;
    return s < 0.5f ? 0.5f : (s > 4.0f ? 4.0f : s);
}

// Pack a token into the 0xAARRGGBB form the D3D12 overlay clears with.
inline uint32_t Argb(Rgba8 c) noexcept {
    return ((uint32_t)c.a << 24) | ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | (uint32_t)c.b;
}

} // namespace xbox::ui
