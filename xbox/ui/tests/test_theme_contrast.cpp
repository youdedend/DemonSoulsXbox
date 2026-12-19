// Verifies the DESIGN.md contrast floor in code: body text >= 4.5:1, large
// accents and status colours >= 3:1, and the four requested palette colours
// exactly. Run by xbox/ci_check.py and by hand:
//   g++ -std=c++17 -I<repo> xbox/ui/tests/test_theme_contrast.cpp -o t && ./t
#include "xbox/ui/ui_theme.h"
#include <cstdio>

using namespace xbox::ui;

static int failures = 0;

static bool SameHex(Rgba8 c, unsigned r, unsigned g, unsigned b) {
    return c.r == r && c.g == g && c.b == b;
}

static void ExactHex(const char* what, Rgba8 c, unsigned r, unsigned g, unsigned b) {
    const bool ok = SameHex(c, r, g, b);
    std::printf("  [%s] %-26s #%02X%02X%02X\n", ok ? "PASS" : "FAIL", what, c.r, c.g, c.b);
    if (!ok) failures++;
}
static void AtLeast(const char* what, double got, double need) {
    const bool ok = got + 1e-9 >= need;
    std::printf("  [%s] %-26s %.2f:1 (need %.1f:1)\n", ok ? "PASS" : "FAIL", what, got, need);
    if (!ok) failures++;
}

int main() {
    const ThemeTokens& t = Tokens();
    std::printf("requested palette (exact):\n");
    ExactHex("bg", t.bg, 0x0E, 0x10, 0x14);
    ExactHex("accent", t.accent, 0xD4, 0xA4, 0x4A);
    ExactHex("textPrimary", t.textPrimary, 0xF2, 0xEF, 0xE9);
    ExactHex("textMuted", t.textMuted, 0xB4, 0xB0, 0xA8);

    std::printf("theme contrast floor (WCAG):\n");
    AtLeast("textPrimary on bg",      ContrastRatio(t.textPrimary, t.bg),      4.5);
    AtLeast("textPrimary on surface", ContrastRatio(t.textPrimary, t.surface), 4.5);
    AtLeast("textPrimary on elevated",ContrastRatio(t.textPrimary, t.surfaceElevated), 4.5);
    AtLeast("textMuted on bg",        ContrastRatio(t.textMuted, t.bg),        4.5);
    AtLeast("accent on bg",           ContrastRatio(t.accent, t.bg),           3.0);
    AtLeast("danger on surface",      ContrastRatio(t.danger, t.surface),      3.0);
    AtLeast("success on surface",     ContrastRatio(t.success, t.surface),     3.0);
    AtLeast("textMuted on surface",   ContrastRatio(t.textMuted, t.surface),   4.5);
    AtLeast("textMuted on elevated",  ContrastRatio(t.textMuted, t.surfaceElevated), 4.5);
    AtLeast("accent on surface",      ContrastRatio(t.accent, t.surface),      3.0);
    AtLeast("focusRing on bg",        ContrastRatio(t.focusRing, t.bg),        3.0);
    AtLeast("bg text on accent (A)",  ContrastRatio(t.bg, t.accent),           4.5);
    AtLeast("A glyph label",          ContrastRatio(t.buttonText, t.buttonA),   4.5);
    AtLeast("B glyph label",          ContrastRatio(t.buttonText, t.buttonB),   4.5);
    AtLeast("X glyph label",          ContrastRatio(t.buttonText, t.buttonX),   4.5);
    AtLeast("Y glyph label",          ContrastRatio(t.bg, t.buttonY),           4.5);

    // The 10-foot type scale is part of the contract too.
    const bool bodyOk = t.bodyPx >= 26 && t.headingPx >= 28 && t.heroPx >= 48 && t.hintBarPx >= 20;
    std::printf("  [%s] type scale >= 10-foot minimums\n", bodyOk ? "PASS" : "FAIL");
    if (!bodyOk) failures++;

    // 5% safe area at 1080p: 96 px horizontally, 54 px vertically.
    const bool marginOk = t.safeX >= 96 && t.safeY >= 54;
    std::printf("  [%s] 5%% TV safe margins (96/54 at 1080p)\n", marginOk ? "PASS" : "FAIL");
    if (!marginOk) failures++;

    if (failures) { std::printf("\nTHEME TEST FAILED (%d)\n", failures); return 1; }
    std::printf("\nTHEME TEST PASSED\n");
    return 0;
}
