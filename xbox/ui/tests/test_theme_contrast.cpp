// Verifies the DESIGN.md contrast floor in code: body text >= 4.5:1, large
// accents >= 3:1. Run by xbox/ci_check.py and by hand:
//   g++ -std=c++17 -I<repo> xbox/ui/tests/test_theme_contrast.cpp -o t && ./t
#include "xbox/ui/ui_theme.h"
#include <cstdio>

using namespace xbox::ui;

static int failures = 0;
static void AtLeast(const char* what, double got, double need) {
    const bool ok = got + 1e-9 >= need;
    std::printf("  [%s] %-26s %.2f:1 (need %.1f:1)\n", ok ? "PASS" : "FAIL", what, got, need);
    if (!ok) failures++;
}

int main() {
    const ThemeTokens& t = Tokens();
    std::printf("theme contrast floor (WCAG):\n");
    AtLeast("textPrimary on bg",      ContrastRatio(t.textPrimary, t.bg),      4.5);
    AtLeast("textPrimary on surface", ContrastRatio(t.textPrimary, t.surface), 4.5);
    AtLeast("textPrimary on elevated",ContrastRatio(t.textPrimary, t.surfaceElevated), 4.5);
    AtLeast("textMuted on bg",        ContrastRatio(t.textMuted, t.bg),        4.5);
    AtLeast("accent on bg",           ContrastRatio(t.accent, t.bg),           3.0);
    AtLeast("danger on surface",      ContrastRatio(t.danger, t.surface),      3.0);
    AtLeast("success on surface",     ContrastRatio(t.success, t.surface),     3.0);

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
