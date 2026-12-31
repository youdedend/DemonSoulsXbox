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
static const float LD_THEME_BG[4] = { 0.0549f, 0.0627f, 0.0784f, 1.0f };  /* #0E1014 */
static const float LD_THEME_SURFACE[4] = { 0.0902f, 0.1020f, 0.1255f, 1.0f };  /* #171A20 */
static const float LD_THEME_TEXT[4] = { 0.9490f, 0.9373f, 0.9137f, 1.0f };  /* #F2EFE9 */
static const float LD_THEME_MUTED[4] = { 0.7059f, 0.6902f, 0.6588f, 1.0f };  /* #B4B0A8 */
static const float LD_THEME_ACCENT[4] = { 0.8314f, 0.6431f, 0.2902f, 1.0f };  /* #D4A44A */
static const float LD_THEME_ACCENT_SOFT[4] = { 0.2275f, 0.1882f, 0.1255f, 1.0f };  /* #3A3020 */
static const float LD_THEME_SURFACE_ELEVATED[4] = { 0.1176f, 0.1333f, 0.1608f, 1.0f };  /* #1E2229 */
static const float LD_THEME_FOCUS[4] = { 0.8314f, 0.6431f, 0.2902f, 1.0f };  /* #D4A44A */
static const float LD_THEME_DANGER[4] = { 0.9098f, 0.4392f, 0.3725f, 1.0f };  /* #E8705F */
static const float LD_THEME_SUCCESS[4] = { 0.4980f, 0.7490f, 0.4784f, 1.0f };  /* #7FBF7A */
static const float LD_THEME_BORDER[4] = { 0.2275f, 0.2510f, 0.2902f, 1.0f };  /* #3A404A */

/* 5% TV safe area at 1080p. */
#define LD_THEME_SAFE_X 96
#define LD_THEME_SAFE_Y 54

/* Type scale at 1080p. */
#define LD_THEME_BODY_PX    26
#define LD_THEME_HINTBAR_PX 22

#endif /* XBOX_UI_THEME_C_H */
