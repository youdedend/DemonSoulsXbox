// ui_d3d12.cpp -- draws the setup screens (ui_model.h) onto the D3D12 swap chain.
//
// Pipeline, per frame:
//   D3D11On12 wraps the back buffer  ->  Direct2D draws it  ->  flush  ->  Present(vsync)
//
// Coordinates are authored on a 1920x1080 canvas (the 10-foot baseline) and
// scaled uniformly to the output, so 4K gets proportionally larger type and the
// 5% safe area stays a 96/54 px margin in canvas units. Fonts are the system's
// (Segoe UI, Consolas), so the UI ships no font files and no glyph atlas.
//
// Each failing step returns its HRESULT, so the caller can write it to
// ds_boot.log. Nothing in this file throws or exits the process.
#include "ui_d3d12.h"

#include "ui_theme.h"

#if defined(_WIN32)

#include <windows.h>

#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <dxgi1_4.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d12.lib")

namespace xbox::ui {

namespace {

/* ------------------------------------------------------------ COM handle */

/* A small smart pointer for COM objects. Adding it here keeps the file free of
 * WRL and WinRT, so it builds with the same headers on every toolchain. */
template <class T>
class Com {
public:
    Com() = default;
    Com(const Com& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    Com& operator=(const Com& o) {
        if (this != &o) { Reset(); p_ = o.p_; if (p_) p_->AddRef(); }
        return *this;
    }
    ~Com() { Reset(); }

    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }

    /* For out-parameters: releases the current value first. */
    T** put() { Reset(); return &p_; }

    void Reset() {
        if (p_) { T* p = p_; p_ = nullptr; p->Release(); }
    }

    /* Takes a reference to a pointer owned by someone else (the backend). */
    static Com Borrow(T* p) {
        Com c;
        c.p_ = p;
        if (p) p->AddRef();
        return c;
    }

    template <class U>
    HRESULT As(Com<U>& out) const {
        out.Reset();
        return p_->QueryInterface(__uuidof(U), reinterpret_cast<void**>(out.put()));
    }

private:
    T* p_ = nullptr;
};

std::wstring ToWide(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 1) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
    w.resize((size_t)n - 1);
    return w;
}

std::string ToUtf8(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize((size_t)n - 1);
    return s;
}

D2D1_COLOR_F Col(Rgba8 c, float alpha = 1.0f) {
    return D2D1::ColorF(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, (c.a / 255.0f) * alpha);
}

struct Rect { float l, t, r, b; };

Rect Lerp(Rect a, Rect b, float e) {
    return { a.l + (b.l - a.l) * e, a.t + (b.t - a.t) * e,
             a.r + (b.r - a.r) * e, a.b + (b.b - a.b) * e };
}

/* ------------------------------------------------------- canvas layout
 * All values are in 1920x1080 canvas units. */

constexpr float kCanvasW = 1920.0f;
constexpr float kCanvasH = 1080.0f;
constexpr float kSafeX = 96.0f;            /* 5% of 1920 */
constexpr float kRightX = kCanvasW - kSafeX;

constexpr float kBodyY = 220.0f;           /* first content row */
constexpr float kPanelBottom = 940.0f;

constexpr float kHintTop = 974.0f;

/* Visible rows, so the model clamps scrolling to what fits on screen. */
constexpr int kGuideRows = 20;
constexpr int kScannerRows = 19;
constexpr int kLogRows = 25;

constexpr Rect kStatusCard   = { 96.0f, 220.0f, 1100.0f, 600.0f };
constexpr Rect kPrimaryBtn   = { 136.0f, 486.0f, 756.0f, 546.0f };
constexpr float kCardX = 1140.0f, kCardW = 684.0f, kCardH = 116.0f, kCardGap = 16.0f;

constexpr float kChapterX = 96.0f, kChapterW = 424.0f, kChapterH = 72.0f, kChapterStep = 84.0f;
constexpr Rect kGuidePanel   = { 560.0f, 220.0f, 1824.0f, 940.0f };

constexpr Rect kScanPanel    = { 96.0f, 220.0f, 1824.0f, 940.0f };
constexpr Rect kLogsLeft     = { 96.0f, 220.0f, 1000.0f, 940.0f };
constexpr Rect kLogsPanel    = { 1040.0f, 220.0f, 1824.0f, 940.0f };

Rect FocusRectFor(Tab tab, int idx) {
    if (tab == Tab::Home) {
        if (idx == 0) return kPrimaryBtn;
        const float top = kBodyY + (float)(idx - 1) * (kCardH + kCardGap);
        return { kCardX, top, kCardX + kCardW, top + kCardH };
    }
    /* Install Guide chapter list. */
    const float top = kBodyY + (float)idx * kChapterStep;
    return { kChapterX, top, kChapterX + kChapterW, top + kChapterH };
}

/* ----------------------------------------------------------- the Impl */

} // namespace

struct D3D12Overlay::Impl {
    Com<ID3D12Device>        device;
    Com<ID3D12CommandQueue>  queue;
    Com<IDXGISwapChain3>     swap;

    Com<ID3D11Device>        d3d11;
    Com<ID3D11DeviceContext> ctx11;
    Com<ID3D11On12Device>    d3d11on12;

    Com<ID2D1Factory1>       d2dFactory;
    Com<ID2D1Device>         d2dDevice;
    Com<ID2D1DeviceContext>  d2d;
    Com<IDWriteFactory>      dwrite;

    Com<ID2D1SolidColorBrush>        brush;
    Com<ID2D1RadialGradientBrush>    fog;
    Com<ID2D1RadialGradientBrush>    vignette;

    std::vector<Com<ID3D11Resource>> wrapped;   /* one per back buffer */
    std::vector<Com<ID2D1Bitmap1>>   bitmaps;   /* D2D targets over the wrapped buffers */
    UINT targetW = 0;
    UINT targetH = 0;

    std::map<std::string, Com<IDWriteTextFormat>> formats;

    std::string adapter;
    bool ready = false;

    /* Focus ring: eased from its previous rectangle to the focused one. */
    Rect ringRect{ 0, 0, 0, 0 };
    Rect ringFrom{ 0, 0, 0, 0 };
    uint64_t ringStart = 0;
    uint32_t ringRev = 0;
    bool ringSeeded = false;

    /* Text format for (size, weight, font, alignment), created on first use. */
    IDWriteTextFormat* Fmt(float size, DWRITE_FONT_WEIGHT weight, bool mono, bool centre) {
        char key[96];
        std::snprintf(key, sizeof key, "%.1f|%d|%d|%d", size, (int)weight, mono ? 1 : 0, centre ? 1 : 0);
        auto it = formats.find(key);
        if (it != formats.end()) return it->second.get();

        Com<IDWriteTextFormat> f;
        const wchar_t* family = mono ? L"Consolas" : L"Segoe UI";
        HRESULT hr = dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", f.put());
        if (FAILED(hr)) return nullptr;
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetTextAlignment(centre ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        formats[key] = f;
        return f.get();
    }
};

namespace {

/* ----------------------------------------------------------- drawing */

void Fill(D3D12Overlay::Impl& I, float l, float t, float r, float b, Rgba8 c, float alpha = 1.0f) {
    I.brush->SetColor(Col(c, alpha));
    I.d2d->FillRectangle(D2D1::RectF(l, t, r, b), I.brush.get());
}

void FillRound(D3D12Overlay::Impl& I, Rect rc, float radius, Rgba8 c, float alpha = 1.0f) {
    I.brush->SetColor(Col(c, alpha));
    I.d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), radius, radius),
                                I.brush.get());
}

void Outline(D3D12Overlay::Impl& I, Rect rc, float radius, Rgba8 c, float width) {
    I.brush->SetColor(Col(c));
    const float h = width / 2.0f;
    D2D1_RECT_F r = D2D1::RectF(rc.l + h, rc.t + h, rc.r - h, rc.b - h);
    if (radius > 0.0f)
        I.d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), I.brush.get(), width);
    else
        I.d2d->DrawRectangle(r, I.brush.get(), width);
}

void Text(D3D12Overlay::Impl& I, const std::string& utf8, float l, float t, float w, float h,
          float size, DWRITE_FONT_WEIGHT weight, Rgba8 color, bool mono = false, bool centre = false) {
    const std::wstring ws = ToWide(utf8);
    IDWriteTextFormat* f = I.Fmt(size, weight, mono, centre);
    if (!f || ws.empty()) return;
    I.brush->SetColor(Col(color));
    I.d2d->DrawText(ws.c_str(), (UINT32)ws.size(), f, D2D1::RectF(l, t, l + w, t + h),
                     I.brush.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP, DWRITE_MEASURING_MODE_NATURAL);
}

Rgba8 ToneColor(Tone t, ThemeTokens const& th) {
    switch (t) {
    case Tone::Heading: return th.accent;
    case Tone::Body:    return th.textPrimary;
    case Tone::Muted:   return th.textMuted;
    case Tone::Good:    return th.success;
    case Tone::Warn:    return th.accent;
    case Tone::Bad:     return th.danger;
    case Tone::Accent:  return th.accent;
    }
    return th.textPrimary;
}

/* Log lines that matter get a colour; the rest stay muted. */
Rgba8 LogColor(std::string const& s, ThemeTokens const& th) {
    if (s.find("FATAL") != std::string::npos || s.find("ERROR") != std::string::npos ||
        s.find("failed") != std::string::npos)
        return th.danger;
    if (s.find("WARN") != std::string::npos || s.find("SAFE MODE") != std::string::npos)
        return th.accent;
    return th.textMuted;
}

/* A plain scrollbar on the right edge of a panel, when there is anything to scroll. */
void ScrollBar(D3D12Overlay::Impl& I, Rect panel, int total, int visible, int offset, ThemeTokens const& th) {
    if (total <= visible || visible <= 0) return;
    const float trackT = panel.t + 16.0f, trackB = panel.b - 16.0f;
    const float track = trackB - trackT;
    const float thumb = track * (float)visible / (float)total;
    const float maxOff = (float)(total - visible);
    const float y = trackT + (track - thumb) * ((float)offset / maxOff);
    Fill(I, panel.r - 14.0f, trackT, panel.r - 8.0f, trackB, th.border, 0.5f);
    Fill(I, panel.r - 14.0f, y, panel.r - 8.0f, y + thumb, th.accent, 0.85f);
}

void DrawBackdrop(D3D12Overlay::Impl& I, uint64_t now, ThemeTokens const& th) {
    Fill(I, 0, 0, kCanvasW, kCanvasH, th.bg);

    /* Fog: a faint gold haze that drifts slowly across the upper right. */
    const float tt = (float)(now % 600000ull) / 1000.0f;
    I.fog->SetCenter(D2D1::Point2F(1300.0f + 120.0f * std::sin(tt * 0.25f),
                                   360.0f + 40.0f * std::cos(tt * 0.20f)));
    I.d2d->FillRectangle(D2D1::RectF(0, 0, kCanvasW, kCanvasH), I.fog.get());

    /* Vignette: darkens the corners so the TV edge reads as a frame. */
    I.d2d->FillRectangle(D2D1::RectF(0, 0, kCanvasW, kCanvasH), I.vignette.get());
}

void DrawHeader(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    Text(I, AppTitle(), kSafeX, 40, 1200, 48, 30.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);

    /* Hardware pill: "Xbox Series S . D3D12". */
    const HardwareInfo& hw = m.hardware();
    const Rect pill = { kRightX - 420.0f, 40.0f, kRightX, 84.0f };
    FillRound(I, pill, 22.0f, th.surface);
    Outline(I, pill, 22.0f, th.accent, 2.0f);
    Text(I, hw.tier + "  \xE2\x80\xA2  D3D12", pill.l, pill.t + 8.0f, pill.r - pill.l, 36.0f,
         22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, true);

    /* Tabs with the active one underlined in gold. */
    for (int i = 0; i < kTabCount; i++) {
        const float l = kSafeX + (float)i * 330.0f;
        const bool active = (int)m.tab() == i;
        Text(I, TabTitle((Tab)i), l, 116.0f, 320.0f, 44.0f, 26.0f,
             active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             active ? th.textPrimary : th.textMuted);
        if (active) Fill(I, l, 160.0f, l + 300.0f, 163.0f, th.accent);
    }
    Fill(I, kSafeX, 178.0f, kRightX, 179.0f, th.border);
}

void ButtonCircle(D3D12Overlay::Impl& I, float x, float y, const char* label, Rgba8 fill, Rgba8 ink) {
    I.brush->SetColor(Col(fill));
    I.d2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 19.0f, y + 19.0f), 19.0f, 19.0f), I.brush.get());
    I.brush->SetColor(Col(ink));
    Text(I, label, x, y + 2.0f, 38.0f, 34.0f, 20.0f, DWRITE_FONT_WEIGHT_BOLD, ink, false, true);
}

void ButtonPill(D3D12Overlay::Impl& I, float x, float y, float w, const char* label, ThemeTokens const& th) {
    const Rect rc = { x, y + 3.0f, x + w, y + 35.0f };
    FillRound(I, rc, 10.0f, th.surfaceElevated);
    Outline(I, rc, 10.0f, th.textMuted, 1.5f);
    Text(I, label, rc.l, rc.t + 4.0f, w, 26.0f, 17.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, true);
}

void DpadGlyph(D3D12Overlay::Impl& I, float x, float y, ThemeTokens const& th) {
    const Rect rc = { x, y + 3.0f, x + 36.0f, y + 39.0f };
    FillRound(I, rc, 7.0f, th.surfaceElevated);
    Outline(I, rc, 7.0f, th.border, 1.0f);
    I.brush->SetColor(Col(th.textMuted));
    const D2D1_POINT_2F c = D2D1::Point2F(x + 18.0f, y + 21.0f);
    I.d2d->DrawLine(D2D1::Point2F(c.x, y + 8.0f), D2D1::Point2F(c.x, y + 34.0f), I.brush.get(), 2.0f);
    I.d2d->DrawLine(D2D1::Point2F(x + 5.0f, c.y), D2D1::Point2F(x + 31.0f, c.y), I.brush.get(), 2.0f);
    I.d2d->DrawLine(D2D1::Point2F(c.x, y + 8.0f), D2D1::Point2F(x + 13.0f, y + 13.0f), I.brush.get(), 2.0f);
    I.d2d->DrawLine(D2D1::Point2F(c.x, y + 8.0f), D2D1::Point2F(x + 23.0f, y + 13.0f), I.brush.get(), 2.0f);
}

void DrawHint(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    Fill(I, 0, kHintTop, kCanvasW, kCanvasH, th.surface);
    Fill(I, 0, kHintTop, kCanvasW, kHintTop + 1.0f, th.border);
    const float y = kHintTop + 9.0f;
    ButtonPill(I, 96.0f, y, 40.0f, "LB", th);
    ButtonPill(I, 142.0f, y, 40.0f, "RB", th);
    Text(I, "Tabs", 190.0f, y + 7.0f, 66.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    DpadGlyph(I, 278.0f, y, th);
    Text(I, "Navigate / scroll", 322.0f, y + 7.0f, 168.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonCircle(I, 504.0f, y, "A", th.buttonA, th.buttonText);
    Text(I, m.browserMode() ? "Enter" : "Select", 548.0f, y + 7.0f, 82.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonCircle(I, 638.0f, y, "B", th.buttonB, th.buttonText);
    Text(I, m.browserMode() ? "Up / Back" : "Back", 682.0f, y + 7.0f, 102.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonCircle(I, 792.0f, y, "X", th.buttonX, th.buttonText);
    Text(I, "Rescan", 836.0f, y + 7.0f, 88.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonCircle(I, 934.0f, y, "Y", th.buttonY, th.bg);
    const char* yHint = m.browserMode() ? "Choose folder" : m.tab() == Tab::Logs ? "Flush / export" : "Open browser";
    Text(I, yHint, 978.0f, y + 7.0f, 176.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonPill(I, 1168.0f, y, 58.0f, "VIEW", th);
    Text(I, "Browser", 1232.0f, y + 7.0f, 90.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonPill(I, 1336.0f, y, 64.0f, "MENU", th);
    Text(I, "Options", 1407.0f, y + 7.0f, 105.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawHome(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    const GameStatus st = m.status();
    const Rgba8 stateColor = st == GameStatus::Ready ? th.success
                           : st == GameStatus::Encrypted ? th.accent : th.danger;

    /* Status card. */
    FillRound(I, kStatusCard, 6.0f, th.surface);
    Outline(I, kStatusCard, 6.0f, th.border, 1.0f);
    Text(I, m.StatusHeadline(), 136.0f, 244.0f, 900.0f, 56.0f, 44.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, stateColor);

    float y = 312.0f;
    for (Row const& r : m.HomeDetail()) {
        Text(I, r.text, 136.0f, y, 924.0f, 34.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL,
             ToneColor(r.tone, th));
        y += 36.0f;
    }

    /* Primary button: filled gold for READY, outlined otherwise. */
    if (st == GameStatus::Ready) {
        FillRound(I, kPrimaryBtn, 6.0f, th.accent);
        Text(I, m.PrimaryLabel(), kPrimaryBtn.l, kPrimaryBtn.t + 12.0f,
             kPrimaryBtn.r - kPrimaryBtn.l, 40.0f, 26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.bg, false, true);
    } else {
        FillRound(I, kPrimaryBtn, 6.0f, th.surfaceElevated);
        Outline(I, kPrimaryBtn, 6.0f, th.accent, 2.0f);
        Text(I, m.PrimaryLabel(), kPrimaryBtn.l, kPrimaryBtn.t + 12.0f,
             kPrimaryBtn.r - kPrimaryBtn.l, 40.0f, 26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, true);
    }
    if (st != GameStatus::Ready)
        Text(I, "[X] Rescan USB", 136.0f, 560.0f, 600.0f, 30.0f, 22.0f,
             DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);

    /* Quick-nav cards, stacked on the right. */
    struct Card { const char* title; const char* desc; };
    const Card cards[4] = {
        { "Install Guide",   "Files, decrypt, USB, Dev Mode, controls" },
        { "USB Browser",     "Choose any game folder; validate EBOOT live" },
        { "Options / Settings", "Display, audio, controller, storage profile" },
        { "Debug & Logs",    "Hardware, safe mode, live ds_boot.log" },
    };
    for (int i = 0; i < 4; i++) {
        const Rect rc = FocusRectFor(Tab::Home, i + 1);
        FillRound(I, rc, 6.0f, th.surface);
        Outline(I, rc, 6.0f, th.border, 1.0f);
        Text(I, cards[i].title, rc.l + 28.0f, rc.t + 20.0f, kCardW - 56.0f, 40.0f, 28.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);
        Text(I, cards[i].desc, rc.l + 28.0f, rc.t + 64.0f, kCardW - 56.0f, 34.0f, 22.0f,
             DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    }

    /* Hero, below the status card. */
    Text(I, "Demon's Souls", kSafeX, 648.0f, 1100.0f, 72.0f, 56.0f,
         DWRITE_FONT_WEIGHT_BOLD, th.textPrimary);
    Text(I, "Xbox Series X|S Dev Mode port", kSafeX, 728.0f, 1100.0f, 36.0f, 26.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawGuide(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    const auto& chapters = GuideChapters();
    const int sel = m.chapter();

    for (int i = 0; i < (int)chapters.size(); i++) {
        const Rect rc = FocusRectFor(Tab::Guide, i);
        if (i == sel) FillRound(I, rc, 6.0f, th.surfaceElevated);
        Text(I, chapters[(size_t)i].title, rc.l + 24.0f, rc.t + 20.0f, kChapterW - 40.0f, 36.0f, 26.0f,
             i == sel ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             i == sel ? th.textPrimary : th.textMuted);
    }

    FillRound(I, kGuidePanel, 6.0f, th.surface);
    Outline(I, kGuidePanel, 6.0f, th.border, 1.0f);

    const auto& lines = chapters[(size_t)sel].lines;
    const int scroll = m.scroll(Tab::Guide);
    float y = kGuidePanel.t + 24.0f;
    for (int i = scroll; i < (int)lines.size() && i < scroll + kGuideRows; i++) {
        const GuideLine& ln = lines[(size_t)i];
        const float x = kGuidePanel.l + 36.0f, w = kGuidePanel.r - x - 60.0f;
        switch (ln.kind) {
        case LineKind::Heading:
            Text(I, ln.text, x, y, w, 34.0f, 28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
            break;
        case LineKind::Body:
            Text(I, ln.text, x, y, w, 34.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            break;
        case LineKind::Code:
            Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary, true);
            break;
        case LineKind::Bullet:
            Text(I, std::string("\xE2\x80\xA2  ") + ln.text, x, y, w, 34.0f, 24.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            break;
        case LineKind::Muted:
            Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
            break;
        case LineKind::Gap:
            break;
        }
        y += 34.0f;
    }
    ScrollBar(I, kGuidePanel, (int)lines.size(), kGuideRows, scroll, th);
}

void DrawScanner(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    FillRound(I, kScanPanel, 6.0f, th.surface);
    Outline(I, kScanPanel, 6.0f, th.border, 1.0f);

    const std::vector<Row> rows = m.ScannerRows();
    const int scroll = m.scroll(Tab::Scanner);
    float y = kScanPanel.t + 20.0f;
    for (int i = scroll; i < (int)rows.size() && i < scroll + kScannerRows; i++) {
        const Row& r = rows[(size_t)i];
        const bool heading = r.tone == Tone::Heading;
        Text(I, r.text, kScanPanel.l + 32.0f, y, kScanPanel.r - kScanPanel.l - 96.0f, 34.0f,
             heading ? 26.0f : 22.0f,
             heading ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             ToneColor(r.tone, th), !heading);
        y += 34.0f;
    }
    ScrollBar(I, kScanPanel, (int)rows.size(), kScannerRows, scroll, th);
    Text(I, "[X] Rescan Storage Now", kScanPanel.l + 32.0f, kPanelBottom - 44.0f, 600.0f, 34.0f,
         24.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
}

Rect SettingRect(int index) {
    if (index < 9) {
        const float top = 286.0f + (float)index * 70.0f;
        return { 112.0f, top, 924.0f, top + 58.0f };
    }
    const float top = 286.0f + (float)(index - 9) * 78.0f;
    return { 976.0f, top, 1808.0f, top + 64.0f };
}

std::string CompactPath(std::string path, size_t cap = 46) {
    if (path.size() <= cap) return path;
    if (cap < 8) return path.substr(path.size() - cap);
    return path.substr(0, cap / 2 - 2) + "..." + path.substr(path.size() - cap / 2);
}

void DrawSettings(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    const Rect left = { 96.0f, 220.0f, 940.0f, 940.0f };
    const Rect right = { 960.0f, 220.0f, 1824.0f, 940.0f };
    FillRound(I, left, 8.0f, th.surface); Outline(I, left, 8.0f, th.border, 1.0f);
    FillRound(I, right, 8.0f, th.surface); Outline(I, right, 8.0f, th.border, 1.0f);
    Text(I, "DISPLAY  /  AUDIO", 124.0f, 236.0f, 760.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
    Text(I, "Demon's Souls start point: Balanced  /  30 FPS  /  VSync on", 124.0f, 264.0f, 780.0f, 22.0f, 17.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    Text(I, "CONTROLLER  /  STORAGE", 988.0f, 236.0f, 780.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
    Text(I, "Suggested start: 24% deadzone  /  100% camera  /  rumble on", 988.0f, 264.0f, 790.0f, 22.0f, 17.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    const auto rows = m.SettingsRows();
    for (int i = 0; i < (int)rows.size(); ++i) {
        const Rect rc = SettingRect(i);
        if (i == m.settingsFocus()) {
            FillRound(I, rc, 7.0f, th.accentSoft, 0.65f);
            Outline(I, rc, 7.0f, th.focusRing, 2.0f);
        } else if (i == 7 || i == 9 || i == 14) {
            Fill(I, rc.l, rc.t - 8.0f, rc.r, rc.t - 7.0f, th.border, 0.8f);
        }
        const bool pathRow = i == 14 || i == 16;
        const float labelSize = pathRow ? 21.0f : 24.0f;
        const float valueSize = pathRow ? 19.0f : 23.0f;
        Text(I, rows[(size_t)i].label, rc.l + 16.0f, rc.t + 7.0f, 340.0f, 42.0f, labelSize,
             i == m.settingsFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             rows[(size_t)i].readOnly ? th.textMuted : th.textPrimary);
        const std::string value = CompactPath(rows[(size_t)i].value, i == 14 ? 38 : 52);
        Text(I, value, rc.l + 356.0f, rc.t + 8.0f, rc.r - rc.l - 370.0f, 42.0f, valueSize,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, i == m.settingsFocus() ? th.accent : th.textPrimary, false, true);
    }
}

void DrawBrowser(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    const Rect panel = { 96.0f, 220.0f, 1824.0f, 940.0f };
    FillRound(I, panel, 8.0f, th.surface); Outline(I, panel, 8.0f, th.border, 1.0f);
    Text(I, "USB & STORAGE FOLDER BROWSER", panel.l + 30.0f, panel.t + 20.0f, 1100.0f, 40.0f,
         30.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);
    const std::string path = m.browserPath().empty() ? "Choose a drive or LocalState" : m.browserPath();
    Text(I, path, panel.l + 30.0f, panel.t + 70.0f, 1120.0f, 34.0f, 23.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, true);
    const FolderStatus& status = m.folderStatus();
    const char* badge = status.verdict == FolderVerdict::ValidElf ? "VALID ELF  •  7F 45 4C 46" :
        status.verdict == FolderVerdict::EncryptedSelf ? "ENCRYPTED EBOOT.BIN  •  53 43 45 00" : "No EBOOT here";
    const Rgba8 badgeColor = status.verdict == FolderVerdict::ValidElf ? th.success :
        status.verdict == FolderVerdict::EncryptedSelf ? th.accent : th.textMuted;
    const Rect badgeRect = { 1252.0f, 244.0f, 1788.0f, 294.0f };
    FillRound(I, badgeRect, 18.0f, th.surfaceElevated);
    Outline(I, badgeRect, 18.0f, badgeColor, 1.5f);
    Text(I, badge, badgeRect.l + 12.0f, badgeRect.t + 9.0f, badgeRect.r - badgeRect.l - 24.0f, 32.0f,
         21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, badgeColor, false, true);
    if (!status.imagePath.empty())
        Text(I, CompactPath(status.imagePath, 66), panel.l + 30.0f, panel.t + 112.0f, 1180.0f, 30.0f,
             19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, true);
    const auto& entries = m.browserEntries();
    const int visible = 9;
    int first = 0;
    if (m.browserFocus() >= visible) first = m.browserFocus() - visible + 1;
    const float y0 = 360.0f, step = 60.0f;
    for (int line = 0; line < visible && first + line < (int)entries.size(); ++line) {
        const int i = first + line;
        const float top = y0 + line * step;
        const Rect row = { 124.0f, top, 1788.0f, top + 50.0f };
        if (i == m.browserFocus()) {
            FillRound(I, row, 6.0f, th.accentSoft, 0.65f);
            Outline(I, row, 6.0f, th.focusRing, 2.0f);
        }
        const BrowserEntry& e = entries[(size_t)i];
        const std::string label = e.name.empty() ? CompactPath(e.path, 88) : e.name;
        Text(I, label, row.l + 18.0f, row.t + 8.0f, 1070.0f, 34.0f, 24.0f,
             i == m.browserFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             e.accessible ? th.textPrimary : th.textMuted);
        Text(I, e.accessible ? "A  ENTER" : "UNAVAILABLE", row.r - 250.0f, row.t + 9.0f, 220.0f, 32.0f,
             19.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, e.accessible ? th.accent : th.danger, false, true);
    }
    ScrollBar(I, panel, (int)entries.size(), visible, first, th);
    if (entries.empty())
        Text(I, "No folders found here. Press B to go up, or Y to choose this folder.", 132.0f, y0 + 18.0f,
             1500.0f, 38.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    Text(I, "Any selected folder is accepted; validation is informational, not a folder-name requirement.",
         128.0f, 914.0f, 1600.0f, 28.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawLogs(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    /* Left: the hardware and output facts. */
    Text(I, "System", kLogsLeft.l, kLogsLeft.t, 400.0f, 40.0f, 30.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);
    float y = kLogsLeft.t + 56.0f;
    for (Row const& r : m.SystemRows()) {
        Text(I, r.text, kLogsLeft.l, y, kLogsLeft.r - kLogsLeft.l, 36.0f, 22.0f,
             DWRITE_FONT_WEIGHT_NORMAL, ToneColor(r.tone, th), true);
        y += 40.0f;
    }
    Text(I, "Debug Controls", kLogsLeft.l, 570.0f, 440.0f, 36.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
    const char* labels[3] = { "Verbose Logging", "Force Safe Mode on next boot", "Flush / Export Logs" };
    const char* values[3] = {
        m.verboseLogging() ? "ON" : "OFF",
        m.forceSafeModeNextBoot() ? "ON" : "OFF",
        "Y  EXPORT TO LocalState\\ds_boot_export.log"
    };
    for (int i = 0; i < 3; ++i) {
        const Rect rc = { kLogsLeft.l, 612.0f + i * 78.0f, kLogsLeft.r - 24.0f, 672.0f + i * 78.0f };
        if (m.debugColumn() == 0 && i == m.debugFocus()) {
            FillRound(I, rc, 7.0f, th.accentSoft, 0.65f);
            Outline(I, rc, 7.0f, th.focusRing, 2.0f);
        }
        Text(I, labels[i], rc.l + 18.0f, rc.t + 12.0f, 420.0f, 36.0f, 23.0f,
             m.debugColumn() == 0 && i == m.debugFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
        Text(I, values[i], rc.l + 445.0f, rc.t + 14.0f, rc.r - rc.l - 460.0f, 34.0f, 17.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, i == 2 ? th.accent : th.textMuted, true, true);
    }

    /* Right: the tail of ds_boot.log, scrollable. */
    FillRound(I, kLogsPanel, 6.0f, th.surface);
    Outline(I, kLogsPanel, 6.0f, m.debugColumn() == 1 ? th.focusRing : th.border,
            m.debugColumn() == 1 ? 2.0f : 1.0f);
    Text(I, "ds_boot.log, last 40 lines", kLogsPanel.l + 24.0f, kLogsPanel.t + 16.0f, 700.0f, 36.0f,
         26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);
    const auto& log = m.logTail();
    const int scroll = m.scroll(Tab::Logs);
    float ly = kLogsPanel.t + 64.0f;
    for (int i = scroll; i < (int)log.size() && i < scroll + kLogRows; i++) {
        Text(I, log[(size_t)i], kLogsPanel.l + 24.0f, ly, kLogsPanel.r - kLogsPanel.l - 56.0f, 26.0f,
             18.0f, DWRITE_FONT_WEIGHT_NORMAL, LogColor(log[(size_t)i], th), true);
        ly += 26.0f;
    }
    ScrollBar(I, kLogsPanel, (int)log.size(), kLogRows, scroll, th);
}

/* Focus ring: eased from the previous rectangle, and restarted whenever the
 * model's focus revision changes. Nothing is drawn when no item has focus. */
void DrawFocus(D3D12Overlay::Impl& I, UiModel const& m, uint64_t now, ThemeTokens const& th) {
    if (m.tab() != Tab::Home && m.tab() != Tab::Guide) return;
    const int idx = m.ringIndex();
    if (m.focusRevision() != I.ringRev || !I.ringSeeded) {
        I.ringFrom = I.ringRect;
        I.ringStart = now;
        I.ringRev = m.focusRevision();
        I.ringSeeded = true;
    }
    if (idx < 0) return;

    const Rect target = FocusRectFor(m.tab(), idx);
    const float elapsed = (float)(now - I.ringStart);
    float t = elapsed / (float)th.focusMs;
    if (t > 1.0f) t = 1.0f;
    if (t < 0.0f) t = 0.0f;
    const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);   /* ease-out cubic */
    I.ringRect = Lerp(I.ringFrom, target, e);

    /* A soft gold wash behind the focused item, then the 3 px ring. */
    const Rect r = I.ringRect;
    FillRound(I, r, 8.0f, th.accentSoft, 0.55f);
    Outline(I, { r.l - 4.0f, r.t - 4.0f, r.r + 4.0f, r.b + 4.0f }, 12.0f, th.focusRing, 3.0f);
}

} // namespace

/* ------------------------------------------------------------ public API */

D3D12Overlay::D3D12Overlay() : p_(new Impl) {}
D3D12Overlay::~D3D12Overlay() { Shutdown(); }

bool D3D12Overlay::Init(void* d3d12Device, void* commandQueue, void* swapChain, std::string& error) {
    Impl& I = *p_;
    Shutdown();
    error.clear();
    HRESULT hr = S_OK;

    if (!d3d12Device || !commandQueue || !swapChain) {
        error = "backend device, queue or swap chain is missing";
        return false;
    }
    I.device = Com<ID3D12Device>::Borrow(static_cast<ID3D12Device*>(d3d12Device));
    I.queue = Com<ID3D12CommandQueue>::Borrow(static_cast<ID3D12CommandQueue*>(commandQueue));
    I.swap = Com<IDXGISwapChain3>::Borrow(static_cast<IDXGISwapChain3*>(swapChain));

    /* 1. D3D11On12 on top of the backend's D3D12 queue, with BGRA support for D2D. */
    IUnknown* queues[1] = { I.queue.get() };
    hr = D3D11On12CreateDevice(I.device.get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               queues, 1, 0, I.d3d11.put(), I.ctx11.put(), nullptr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "D3D11On12CreateDevice failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d3d11.As(I.d3d11on12);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "ID3D11On12Device query failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    /* 2. Direct2D device and context over the DXGI device. */
    D2D1_FACTORY_OPTIONS opts{};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                           reinterpret_cast<void**>(I.d2dFactory.put()));
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "D2D1CreateFactory failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    Com<IDXGIDevice> dxgi;
    hr = I.d3d11.As(dxgi);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "IDXGIDevice query failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d2dFactory->CreateDevice(dxgi.get(), I.d2dDevice.put());
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "ID2D1Factory1::CreateDevice failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, I.d2d.put());
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateDeviceContext failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    /* 3. DirectWrite, system fonts only. */
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(I.dwrite.put()));
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "DWriteCreateFactory failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    /* 4. Brushes and gradients, created once. */
    hr = I.d2d->CreateSolidColorBrush(Col(Rgba8{ 255, 255, 255, 255 }), I.brush.put());
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateSolidColorBrush failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    const ThemeTokens& th = Tokens();
    {
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, Col(th.accent, 0.11f) },
            { 1.0f, Col(th.accent, 0.0f) },
        };
        Com<ID2D1GradientStopCollection> coll;
        hr = I.d2d->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put());
        if (SUCCEEDED(hr))
            hr = I.d2d->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(1300.0f, 360.0f), D2D1::Point2F(0, 0), 1100.0f, 760.0f),
                coll.get(), I.fog.put());
        if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "fog gradient failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    }
    {
        D2D1_GRADIENT_STOP stops[3] = {
            { 0.0f,  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) },
            { 0.62f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) },
            { 1.0f,  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.68f) },   /* edges: vignette */
        };
        Com<ID2D1GradientStopCollection> coll;
        hr = I.d2d->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put());
        if (SUCCEEDED(hr))
            hr = I.d2d->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(960.0f, 540.0f), D2D1::Point2F(0, 0), 1150.0f, 700.0f),
                coll.get(), I.vignette.put());
        if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "vignette gradient failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    }

    /* 5. The adapter name, for the System & Logs tab. Non-fatal if it fails. */
    {
        Com<IDXGIFactory4> f4;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(f4.put())))) {
            Com<IDXGIAdapter1> ad;
            const LUID luid = I.device->GetAdapterLuid();
            if (SUCCEEDED(f4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(ad.put())))) {
                DXGI_ADAPTER_DESC1 ds{};
                if (SUCCEEDED(ad->GetDesc1(&ds))) I.adapter = ToUtf8(ds.Description);
            }
        }
    }

    I.ready = true;
    /* Targets are built on the first frame, once the swap chain size is known. */
    return true;
}

bool D3D12Overlay::Ready() const { return p_ && p_->ready; }

const std::string& D3D12Overlay::AdapterName() const { return p_->adapter; }

void D3D12Overlay::ReleaseTargets() {
    Impl& I = *p_;
    if (I.ctx11) I.ctx11->Flush();
    I.bitmaps.clear();
    I.wrapped.clear();
    I.targetW = I.targetH = 0;
}

void D3D12Overlay::Shutdown() {
    Impl& I = *p_;
    ReleaseTargets();

    /* Drain the overlay's GPU work before the guest takes the queue and the
     * swap chain. Flush only submits; a fence signalled on the same queue says
     * the work finished. Bounded, so a wedged GPU cannot hang the shell. */
    if (I.device && I.queue) {
        Com<ID3D12Fence> fence;
        if (SUCCEEDED(I.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put())))) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev) {
                if (SUCCEEDED(I.queue->Signal(fence.get(), 1)) && fence->GetCompletedValue() < 1) {
                    fence->SetEventOnCompletion(1, ev);
                    WaitForSingleObject(ev, 2000);
                }
                CloseHandle(ev);
            }
        }
    }

    I.formats.clear();
    I.brush.Reset();
    I.fog.Reset();
    I.vignette.Reset();
    I.d2d.Reset();
    I.d2dDevice.Reset();
    I.d2dFactory.Reset();
    I.dwrite.Reset();
    I.d3d11on12.Reset();
    I.ctx11.Reset();
    I.d3d11.Reset();
    I.swap.Reset();
    I.queue.Reset();
    I.device.Reset();
    I.ready = false;
    I.ringSeeded = false;
}

bool D3D12Overlay::DrawFrame(UiModel& m, uint64_t nowMs, std::string& error) {
    Impl& I = *p_;
    error.clear();
    if (!I.ready) { error = "overlay not initialised"; return false; }

    /* Viewport rows, so the model clamps scrolling to what is on screen. */
    m.SetViewport(Tab::Guide, kGuideRows);
    m.SetViewport(Tab::Scanner, kScannerRows);
    m.SetViewport(Tab::Logs, kLogRows);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    HRESULT hr = I.swap->GetDesc1(&sd);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "GetDesc1 failed (0x%08lX)", (unsigned long)hr); error = b; return false; }

    /* Build or rebuild the wrapped back buffers when the size changes. */
    if (I.targetW != sd.Width || I.targetH != sd.Height || I.bitmaps.size() != sd.BufferCount) {
        ReleaseTargets();
        for (UINT i = 0; i < sd.BufferCount; i++) {
            Com<ID3D12Resource> buf;
            hr = I.swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(buf.put()));
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "GetBuffer(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            D3D11_RESOURCE_FLAGS fl{};
            fl.BindFlags = D3D11_BIND_RENDER_TARGET;
            Com<ID3D11Resource> wrap;
            hr = I.d3d11on12->CreateWrappedResource(buf.get(), &fl, D3D12_RESOURCE_STATE_PRESENT,
                                                    D3D12_RESOURCE_STATE_PRESENT, __uuidof(ID3D11Resource),
                                                    reinterpret_cast<void**>(wrap.put()));
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateWrappedResource(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            Com<IDXGISurface> surf;
            hr = wrap.As(surf);
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "IDXGISurface query(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            D2D1_BITMAP_PROPERTIES1 bp{};
            bp.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
            bp.dpiX = 96.0f;
            bp.dpiY = 96.0f;
            bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
            Com<ID2D1Bitmap1> bmp;
            hr = I.d2d->CreateBitmapFromDxgiSurface(surf.get(), &bp, bmp.put());
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateBitmapFromDxgiSurface(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            I.wrapped.push_back(wrap);
            I.bitmaps.push_back(bmp);
        }
        I.targetW = sd.Width;
        I.targetH = sd.Height;
    }

    const UINT idx = I.swap->GetCurrentBackBufferIndex();
    if (idx >= I.bitmaps.size()) { error = "back buffer index out of range"; return false; }

    ID3D11Resource* res = I.wrapped[idx].get();
    I.d3d11on12->AcquireWrappedResources(&res, 1);
    I.d2d->SetTarget(I.bitmaps[idx].get());
    I.d2d->BeginDraw();

    /* Canvas to output: uniform scale, centred horizontally when the output
     * is not 16:9. */
    const float W = (float)sd.Width, H = (float)sd.Height;
    const float s = H / kCanvasH;
    const float ox = (W - kCanvasW * s) / 2.0f;
    I.d2d->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(ox, 0.0f));

    const ThemeTokens& th = Tokens();
    DrawBackdrop(I, nowMs, th);
    DrawHeader(I, m, th);
    switch (m.tab()) {
    case Tab::Home:    DrawHome(I, m, th);    break;
    case Tab::Guide:   DrawGuide(I, m, th);   break;
    case Tab::Scanner:
        if (m.browserMode()) DrawBrowser(I, m, th); else DrawScanner(I, m, th);
        break;
    case Tab::Settings: DrawSettings(I, m, th); break;
    case Tab::Logs:    DrawLogs(I, m, th);    break;
    }
    DrawFocus(I, m, nowMs, th);
    DrawHint(I, m, th);

    hr = I.d2d->EndDraw(nullptr, nullptr);
    I.d2d->SetTarget(nullptr);
    I.d3d11on12->ReleaseWrappedResources(&res, 1);
    I.ctx11->Flush();
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "D2D EndDraw failed (0x%08lX)", (unsigned long)hr); error = b; return false; }

    hr = I.swap->Present(1, 0);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "Present failed (0x%08lX)", (unsigned long)hr); error = b; return false; }
    return true;
}

} // namespace xbox::ui

#else  /* !_WIN32: the overlay is Windows-only; the desktop build never uses it */

namespace xbox::ui {

struct D3D12Overlay::Impl {
    std::string adapter;
};

D3D12Overlay::D3D12Overlay() : p_(new Impl) {}
D3D12Overlay::~D3D12Overlay() = default;

bool D3D12Overlay::Init(void*, void*, void*, std::string& error) {
    error = "the D3D12 setup overlay is Windows-only";
    return false;
}
bool D3D12Overlay::Ready() const { return false; }
bool D3D12Overlay::DrawFrame(UiModel&, uint64_t, std::string& error) {
    error = "the D3D12 setup overlay is Windows-only";
    return false;
}
void D3D12Overlay::ReleaseTargets() {}
void D3D12Overlay::Shutdown() {}
const std::string& D3D12Overlay::AdapterName() const { return p_->adapter; }

} // namespace xbox::ui

#endif
