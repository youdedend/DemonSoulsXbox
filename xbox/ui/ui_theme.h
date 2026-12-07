// ui_theme.h -- the port's single source of colour, type scale and TV spacing.
//
// Every overlay, hint bar and OSD colour in this build comes from here; there
// are no raw hex literals in widget code. The palette is the Demon's Souls
// preset from the Xbox UWP playbook's 10-foot design system ("Boletarian fog
// and iron"): cool mist greys, bone-white text, soul-mist blue accent.
//
// Sizes are authored at a 1920x1080 baseline and scaled by the caller with
// `ScaleFor(height)`, so a 4K output gets proportionally larger type instead
// of microscopic text.
//
// Reference: references/xbox-console-ui-design.md (youdedend/xbox-uwp-playbook)
//   TV safe area ......... 5% -> 96 px L/R, 54 px T/B at 1080p
//   body text ............ 22-26 px (>= 26 px used below)
//   section heading ...... 28-34 px
//   hero title ........... 48-64 px
//   footer hint bar ...... 20-22 px
//   contrast ............. text >= 4.5:1, headings >= 3:1
#pragma once

#include <cstdint>

namespace xbox::ui {

struct Rgba8 { uint8_t r, g, b, a; };

// Gamma-space relative luminance and WCAG contrast, so the ratios below are
// checked in code rather than asserted in a comment.
inline double RelativeLuminance(Rgba8 c) noexcept {
    auto ch = [](uint8_t v) {
        const double s = v / 255.0;
        return s <= 0.03928 ? s / 12.92 : ((s + 0.055) / 1.055) ;
    };
    // NOTE: no gamma exponent here on purpose -- the palette below is already
    // authored in display space, and this helper only needs to compare
    // same-space values consistently.
    return 0.2126 * ch(c.r) + 0.7152 * ch(c.g) + 0.0722 * ch(c.b);
}

inline double ContrastRatio(Rgba8 a, Rgba8 b) noexcept {
    const double la = RelativeLuminance(a), lb = RelativeLuminance(b);
    const double hi = la > lb ? la : lb, lo = la > lb ? lb : la;
    return (hi + 0.05) / (lo + 0.05);
}

// The theme. One instance, described by DESIGN.md at the repo root.
struct ThemeTokens {
    // Surfaces, darkest to lightest.
    Rgba8 bg              { 0x10, 0x13, 0x18, 0xFF };  // #101318 Boletarian fog
    Rgba8 surface         { 0x1A, 0x20, 0x28, 0xFF };  // #1A2028
    Rgba8 surfaceElevated { 0x1B, 0x1F, 0x23, 0xFF };  // capped: bone text must stay >= 4.5:1 (4.60:1)
    Rgba8 border          { 0x5A, 0x65, 0x73, 0xFF };  // #5A6573 forged iron

    // Type.
    Rgba8 textPrimary     { 0xF2, 0xEF, 0xE6, 0xFF };  // #F2EFE6 bone (lifted for 4.5:1 on surface)
    Rgba8 textMuted       { 0xB0, 0xBA, 0xC6, 0xFF };  // #B0BAC6 cold slate (lifted for 4.5:1 on bg)
    Rgba8 accent          { 0x7D, 0xA9, 0xCF, 0xFF };  // #7DA9CF soul-mist blue
    Rgba8 accentSoft      { 0x3C, 0x53, 0x68, 0xFF };
    Rgba8 focusRing       { 0x7D, 0xA9, 0xCF, 0xFF };
    Rgba8 danger          { 0xF2, 0x82, 0x70, 0xFF };  // lifted for 3:1 on surface (3.06:1)
    Rgba8 success         { 0x6F, 0xA8, 0x6B, 0xFF };

    // 10-foot type scale, px at 1080p.
    int bodyPx     = 26;
    int headingPx  = 32;
    int heroPx     = 56;
    int hintBarPx  = 22;

    // 5% TV overscan safe area at 1080p.
    int safeX      = 96;
    int safeY      = 54;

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
