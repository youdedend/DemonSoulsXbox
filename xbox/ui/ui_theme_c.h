/* ui_theme_c.h -- GENERATED mirror of xbox/ui/ui_theme.h for the C sources.
 *
 * The D3D12 overlay is C (rsx_live_draw.c), and C cannot include the C++
 * ThemeTokens. Rather than let the overlay drift back to hardcoded colours,
 * this header is generated from the one source of truth:
 *
 *     python3 xbox/ui/gen_theme_c.py        (run by xbox/ci_check.py)
 *
 * Do not edit: edit ui_theme.h and regenerate. The values are the ones the
 * contrast test (xbox/ui/tests/test_theme_contrast.cpp) verifies -- 5.77:1 for
 * body text on bg, and so on. Checked identical by ci_check.py.
 */
#ifndef XBOX_UI_THEME_C_H
#define XBOX_UI_THEME_C_H

/* Colours, straight sRGB 0..1 for ClearRenderTargetView. */
static const float LD_THEME_BG[4] = { 0.0627f, 0.0745f, 0.0941f, 1.0f };  /* #101318 */
static const float LD_THEME_SURFACE[4] = { 0.1020f, 0.1255f, 0.1569f, 1.0f };  /* #1A2028 */
static const float LD_THEME_TEXT[4] = { 0.9490f, 0.9373f, 0.9020f, 1.0f };  /* #F2EFE6 */
static const float LD_THEME_MUTED[4] = { 0.6902f, 0.7294f, 0.7765f, 1.0f };  /* #B0BAC6 */
static const float LD_THEME_ACCENT[4] = { 0.4902f, 0.6627f, 0.8118f, 1.0f };  /* #7DA9CF */
static const float LD_THEME_BORDER[4] = { 0.3529f, 0.3961f, 0.4510f, 1.0f };  /* #5A6573 */

/* 5% TV safe area at 1080p. */
#define LD_THEME_SAFE_X 96
#define LD_THEME_SAFE_Y 54

/* Type scale at 1080p. */
#define LD_THEME_BODY_PX    26
#define LD_THEME_HINTBAR_PX 22

#endif /* XBOX_UI_THEME_C_H */
