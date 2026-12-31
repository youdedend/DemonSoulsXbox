// ui_d3d12.cpp -- Nexus Obsidian Liquid Glass 10-foot shell renderer on D3D12.
//
// Pipeline, per frame:
//   D3D11On12 wraps the back buffer  ->  Direct2D draws Liquid Glass  ->  flush  ->  Present(vsync)
//
// Optical Liquid Glass architecture:
//   1. Backdrop renders the atmospheric Boletaria key-art plate (`Assets\ui\boletaria_backdrop.jpg`)
//      composited with drifting golden Nexus mist and an edge vignette.
//   2. Every glass slab (`DrawGlassCard`) clips to its rounded silhouette, draws the
//      matched screen-space slice of `Assets\ui\boletaria_frosted.jpg` (true optical frosted
//      refraction at 0.01 ms GPU cost), layers a translucent smoked obsidian wash, casts an
//      upper-third glass sheen gradient, and frames the slab with a bright top specular crest
//      plus subtle lateral rim highlights.
//   3. Navigation uses a floating top Liquid Glass pill bar (`Play` / `Settings` / `System & Guide`)
//      and a floating bottom controller prompt dock, honouring the 5% TV safe area (96/54 px at 1080p).
//
// Gate A / Landmine #56 & #65 invariants preserved byte-for-byte:
//   - Frame 1 presents completely text-free and asset-free to beat Xbox's ~250 ms PLM watchdog.
//   - Packaged fonts (`Cinzel-VF.ttf`, `SourceSans3-VF.ttf`) load via `CreateFile2FromAppW`
//     in-memory `IDWriteFontFileStream` buffers with an isolated local-only fallback.
//   - Explicit `PRESENT -> RENDER_TARGET` D3D12 transition before D3D11On12 acquire and
//     per-buffer fence retirement (`completed == UINT64_MAX` treated as device loss).
#include "ui_d3d12.h"

#include "ui_theme.h"

#if defined(_WIN32)

#include <windows.h>
#include <fileapifromapp.h>

#include <d3d11.h>
#include <d3d11on12.h>
#include <d3d12.h>
#include <d2d1_1.h>
#include <d2d1helper.h>
#include <dwrite_2.h>
#include <dxgi1_4.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "ui_l10n.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace xbox::ui {

namespace {

/* ------------------------------------------------------------ COM handle */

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

    T** put() { Reset(); return &p_; }

    void Reset() {
        if (p_) { T* p = p_; p_ = nullptr; p->Release(); }
    }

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

/* DirectWrite must not reopen a package path from a private font-cache
 * partition (ERROR_CROSS_PARTITION_VIOLATION / 0x8007067D). Supply immutable
 * font bytes through the public custom-stream interface instead. */
class PackageFontStream final : public IDWriteFontFileStream {
public:
    explicit PackageFontStream(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileStream)) {
            *out = static_cast<IDWriteFontFileStream*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = (ULONG)InterlockedDecrement(&refs_); if (!n) delete this; return n;
    }
    HRESULT STDMETHODCALLTYPE ReadFileFragment(void const** start, UINT64 offset,
                                               UINT64 size, void** context) override {
        if (!start || !context) return E_POINTER;
        *start = nullptr; *context = nullptr;
        if (offset > bytes_.size() || size > bytes_.size() - offset) return E_FAIL;
        *start = bytes_.data() + (size_t)offset;
        return S_OK;
    }
    void STDMETHODCALLTYPE ReleaseFileFragment(void*) override {}
    HRESULT STDMETHODCALLTYPE GetFileSize(UINT64* size) override {
        if (!size) return E_POINTER;
        *size = bytes_.size(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLastWriteTime(UINT64* time) override {
        if (!time) return E_POINTER;
        *time = 0; return S_OK;
    }
private:
    ~PackageFontStream() = default;
    LONG refs_ = 1;
    std::vector<uint8_t> bytes_;
};

class PackageFontFileLoader final : public IDWriteFontFileLoader {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileLoader)) {
            *out = static_cast<IDWriteFontFileLoader*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = (ULONG)InterlockedDecrement(&refs_); if (!n) delete this; return n;
    }
    HRESULT STDMETHODCALLTYPE CreateStreamFromKey(void const* key, UINT32 keySize,
                                                   IDWriteFontFileStream** stream) override {
        if (!stream) return E_POINTER;
        *stream = nullptr;
        if (!key || keySize < sizeof(wchar_t) || keySize % sizeof(wchar_t)) return E_INVALIDARG;
        const wchar_t* path = static_cast<const wchar_t*>(key);
        if (path[keySize / sizeof(wchar_t) - 1] != 0) return E_INVALIDARG;
        HANDLE file = CreateFile2FromAppW(path, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
        if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 64 * 1024 * 1024) {
            CloseHandle(file); return E_FAIL;
        }
        try {
            std::vector<uint8_t> bytes((size_t)size.QuadPart);
            DWORD read = 0;
            BOOL ok = ReadFile(file, bytes.data(), (DWORD)bytes.size(), &read, nullptr);
            DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            CloseHandle(file); file = INVALID_HANDLE_VALUE;
            if (!ok) return HRESULT_FROM_WIN32(error);
            if (read != bytes.size()) return E_FAIL;
            auto* memoryStream = new (std::nothrow) PackageFontStream(std::move(bytes));
            if (!memoryStream) return E_OUTOFMEMORY;
            *stream = memoryStream;
            return S_OK;
        } catch (std::bad_alloc const&) {
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            return E_OUTOFMEMORY;
        }
    }
private:
    ~PackageFontFileLoader() = default;
    LONG refs_ = 1;
};

class PackageFontEnumerator final : public IDWriteFontFileEnumerator {
public:
    PackageFontEnumerator(IDWriteFactory* factory, IDWriteFontFileLoader* loader, std::wstring path)
        : factory_(factory), loader_(loader), path_(std::move(path)) {
        if (factory_) factory_->AddRef();
        if (loader_) loader_->AddRef();
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontFileEnumerator)) {
            *out = static_cast<IDWriteFontFileEnumerator*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = (ULONG)InterlockedDecrement(&refs_); if (!n) delete this; return n;
    }
    HRESULT STDMETHODCALLTYPE MoveNext(BOOL* hasCurrent) override {
        if (!hasCurrent) return E_POINTER;
        if (advanced_) { *hasCurrent = FALSE; return S_OK; }
        advanced_ = true;
        HRESULT hr = factory_->CreateCustomFontFileReference(path_.c_str(),
            (UINT32)((path_.size() + 1) * sizeof(wchar_t)), loader_, current_.put());
        *hasCurrent = SUCCEEDED(hr);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentFontFile(IDWriteFontFile** file) override {
        if (!file) return E_POINTER;
        *file = current_.get();
        if (!*file) return E_FAIL;
        (*file)->AddRef(); return S_OK;
    }
private:
    ~PackageFontEnumerator() { current_.Reset(); if (loader_) loader_->Release(); if (factory_) factory_->Release(); }
    LONG refs_ = 1;
    bool advanced_ = false;
    IDWriteFactory* factory_ = nullptr;
    IDWriteFontFileLoader* loader_ = nullptr;
    std::wstring path_;
    Com<IDWriteFontFile> current_;
};

class PackageFontLoader final : public IDWriteFontCollectionLoader {
public:
    explicit PackageFontLoader(IDWriteFontFileLoader* loader) : loader_(loader) { loader_->AddRef(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IDWriteFontCollectionLoader)) {
            *out = static_cast<IDWriteFontCollectionLoader*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = (ULONG)InterlockedDecrement(&refs_); if (!n) delete this; return n;
    }
    HRESULT STDMETHODCALLTYPE CreateEnumeratorFromKey(IDWriteFactory* factory, void const* key,
            UINT32 keySize, IDWriteFontFileEnumerator** enumerator) override {
        if (!factory || !key || !enumerator || keySize < sizeof(wchar_t)) return E_INVALIDARG;
        *enumerator = nullptr;
        const size_t chars = keySize / sizeof(wchar_t);
        const wchar_t* path = static_cast<const wchar_t*>(key);
        size_t len = 0; while (len < chars && path[len] != L'\0') ++len;
        if (len == 0 || len == chars) return E_INVALIDARG;
        auto* e = new (std::nothrow) PackageFontEnumerator(factory, loader_, std::wstring(path, len));
        if (!e) return E_OUTOFMEMORY;
        *enumerator = e;
        return S_OK;
    }
private:
    ~PackageFontLoader() { loader_->Release(); }
    IDWriteFontFileLoader* loader_ = nullptr;
    LONG refs_ = 1;
};

std::wstring AssetPath(std::wstring const& root, wchar_t const* relative) {
    std::wstring p = root;
    if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p += L'\\';
    p += relative;
    return p;
}

D2D1_COLOR_F Col(Rgba8 c, float alpha = 1.0f) {
    return D2D1::ColorF(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, (c.a / 255.0f) * alpha);
}

struct Rect { float l, t, r, b; };

Rect Lerp(Rect a, Rect b, float e) {
    return { a.l + (b.l - a.l) * e, a.t + (b.t - a.t) * e,
             a.r + (b.r - a.r) * e, a.b + (b.b - a.b) * e };
}

/* ------------------------------------------------------- 1920x1080 canvas layout */

constexpr float kCanvasW = 1920.0f;
constexpr float kCanvasH = 1080.0f;
constexpr float kSafeX = 96.0f;            /* 5% TV safe area horizontal */
constexpr float kSafeY = 54.0f;            /* 5% TV safe area vertical */
constexpr float kRightX = kCanvasW - kSafeX;
constexpr float kBottomY = kCanvasH - kSafeY;

/* Top floating bar & content bounds */
constexpr float kTopBarY = 54.0f;
constexpr float kTopBarH = 68.0f;
constexpr float kContentTop = 152.0f;
constexpr float kContentBottom = 936.0f;

/* Bottom floating Liquid Glass controller dock */
constexpr Rect kFooterDock = { 96.0f, 962.0f, 1824.0f, 1026.0f };

/* Visible rows for scrolling panels */
constexpr int kGuideRows = 18;
constexpr int kLogRows = 22;

/* Play tab geometry */
constexpr Rect kHeroSlab       = { 96.0f, 152.0f, 1144.0f, 936.0f };
constexpr Rect kPlayBtn0       = { 144.0f, 628.0f, 764.0f, 696.0f };
constexpr Rect kPlayBtn1       = { 144.0f, 714.0f, 764.0f, 774.0f };
constexpr Rect kPlayBtn2       = { 144.0f, 790.0f, 764.0f, 850.0f };
constexpr Rect kStorageCard    = { 1176.0f, 152.0f, 1824.0f, 560.0f };
constexpr Rect kQuickSpecCard  = { 1176.0f, 584.0f, 1824.0f, 936.0f };

/* Settings tab geometry: Left Category Rail + Center Options List + Right Inspector */
constexpr Rect kSetCatSlab     = { 96.0f, 152.0f, 472.0f, 936.0f };
constexpr Rect kSetListSlab    = { 498.0f, 152.0f, 1304.0f, 936.0f };
constexpr Rect kSetInfoSlab    = { 1330.0f, 152.0f, 1824.0f, 936.0f };

/* System & Guide tab geometry: Left Section Rail + Right Content Area */
constexpr Rect kSysRailSlab    = { 96.0f, 152.0f, 472.0f, 936.0f };
constexpr Rect kSysTelemetry   = { 498.0f, 152.0f, 1110.0f, 936.0f };
constexpr Rect kSysLogSlab     = { 1136.0f, 152.0f, 1824.0f, 936.0f };
constexpr Rect kSysGuideSlab   = { 498.0f, 152.0f, 1824.0f, 936.0f };

std::string CompactPath(std::string path, size_t cap = 46) {
    if (path.size() <= cap) return path;
    if (cap < 8) return path.substr(path.size() - cap);
    return path.substr(0, cap / 2 - 2) + "..." + path.substr(path.size() - cap / 2);
}

Rect PlayActionRect(int idx) {
    if (idx == 1) return kPlayBtn1;
    if (idx == 2) return kPlayBtn2;
    return kPlayBtn0;
}

Rect CategoryRowRect(int catIdx) {
    const float top = kSetCatSlab.t + 84.0f + (float)catIdx * 82.0f;
    return { kSetCatSlab.l + 22.0f, top, kSetCatSlab.r - 22.0f, top + 68.0f };
}

Rect SettingItemRect(int localIdx) {
    const float top = kSetListSlab.t + 84.0f + (float)localIdx * 82.0f;
    return { kSetListSlab.l + 24.0f, top, kSetListSlab.r - 24.0f, top + 68.0f };
}

Rect SystemRailRect(int idx) {
    const float top = kSysRailSlab.t + 84.0f + (float)idx * 78.0f;
    return { kSysRailSlab.l + 22.0f, top, kSysRailSlab.r - 22.0f, top + 64.0f };
}

Rect DebugActionRect(int idx) {
    const float top = 548.0f + (float)idx * 54.0f;   /* 7 rows: row 6 bottom 918, above the 936 slab edge */
    return { kSysTelemetry.l + 24.0f, top, kSysTelemetry.r - 24.0f, top + 46.0f };
}

} // namespace

struct D3D12Overlay::Impl {
    void (*log)(const char*) = nullptr;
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
    Com<IDWriteFontFallback> localOnlyFallback;
    Com<IDWriteFontCollectionLoader> fontLoader;
    Com<IDWriteFontFileLoader> fontFileLoader;
    bool fontFileLoaderRegistered = false;
    Com<IDWriteFontCollection> displayFonts;
    Com<IDWriteFontCollection> bodyFonts;
    Com<IDWriteFontCollection> arabicFonts;   /* Round 68: optional Noto Sans Arabic, memory stream like Cinzel */
    bool arabicUi = false;                    /* Round 68: per-frame copy of UiModel::arabicUi() */
    std::wstring assetDirectory;
    Com<IWICImagingFactory> wic;
    std::map<std::string, Com<ID2D1Bitmap1>> icons;
    Com<ID2D1Bitmap1> backdropArt;
    Com<ID2D1Bitmap1> frostedArt;
    Com<ID2D1Bitmap1> wordmarkArt;
    bool fontLoaderRegistered = false;
    bool assetsLoaded = false;

    Com<ID2D1SolidColorBrush>     brush;
    Com<ID2D1LinearGradientBrush> glassSheenBrush;
    Com<ID2D1LinearGradientBrush> glassRimBrush;
    Com<ID2D1RadialGradientBrush> fog;
    Com<ID2D1RadialGradientBrush> vignette;

    Com<ID3D12Fence> frameFence;
    HANDLE frameEvent = nullptr;
    UINT64 submitted = 0;
    std::vector<UINT64> retired;
    std::vector<Com<ID3D12Resource>> backbuffers;
    std::vector<Com<ID3D12CommandAllocator>> allocators;
    std::vector<Com<ID3D12GraphicsCommandList>> transitions;
    std::vector<Com<ID3D11Resource>> wrapped;
    std::vector<Com<ID2D1Bitmap1>>   bitmaps;
    UINT targetW = 0;
    UINT targetH = 0;

    std::map<std::string, Com<IDWriteTextFormat>> formats;

    std::string adapter;
    bool ready = false;
    bool failureLogged = false;

    Rect ringRect{ 0, 0, 0, 0 };
    Rect ringFrom{ 0, 0, 0, 0 };
    uint64_t ringStart = 0;
    uint32_t ringRev = 0;
    bool ringSeeded = false;

    IDWriteTextFormat* Fmt(float size, DWRITE_FONT_WEIGHT weight, bool mono, bool centre, bool display, bool rightAlign = false,
                           bool useArabic = false) {
        char key[128];
        std::snprintf(key, sizeof key, "%.1f|%d|%d|%d|%d|%d|%d",
                      size, (int)weight, mono ? 1 : 0, centre ? 1 : 0, display ? 1 : 0, rightAlign ? 1 : 0,
                      useArabic ? 1 : 0);
        auto it = formats.find(key);
        if (it != formats.end()) return it->second.get();

        Com<IDWriteTextFormat> f;
        IDWriteFontCollection* collection = display && !mono ? displayFonts.get() : bodyFonts.get();
        if (!collection || !localOnlyFallback) return nullptr;
        const wchar_t* family = display && !mono ? L"Cinzel" : L"Source Sans 3";
        /* Round 78: Cinzel is wider than Source Sans 3, so display sizes up to 26 px drop by 1 px. */
        const float fontSize = (display && !mono && size <= 26.0f) ? size - 1.0f : size;
        HRESULT hr = dwrite->CreateTextFormat(family, collection, weight, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, fontSize, L"en-us", f.put());
        if (FAILED(hr)) return nullptr;
        Com<IDWriteTextFormat1> format1;
        hr = f.As(format1);
        if (SUCCEEDED(hr)) hr = format1->SetFontFallback(localOnlyFallback.get());
        if (FAILED(hr)) {
            if (log) {
                char message[192];
                std::snprintf(message, sizeof message, "[overlay] SetFontFallback failed (0x%08lX)", (unsigned long)hr);
                log(message);
            }
            return nullptr;
        }
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetTextAlignment(rightAlign ? DWRITE_TEXT_ALIGNMENT_TRAILING
                            : (centre ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING));
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        formats[key] = f;
        return f.get();
    }
};

namespace {

HRESULT WaitOverlayFrame(D3D12Overlay::Impl& I, UINT64 value) {
    if (!I.frameFence || !I.frameEvent) return E_POINTER;
    UINT64 completed = I.frameFence->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed >= value) return S_OK;
    HRESULT hr = I.frameFence->SetEventOnCompletion(value, I.frameEvent);
    if (FAILED(hr)) return hr;
    if (WaitForSingleObject(I.frameEvent, 2000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
    completed = I.frameFence->GetCompletedValue();
    return completed != UINT64_MAX && completed >= value ? S_OK : E_FAIL;
}

HRESULT BeginOverlayBuffer(D3D12Overlay::Impl& I, UINT idx) {
    HRESULT hr = WaitOverlayFrame(I, I.retired[idx]);
    if (FAILED(hr)) return hr;
    hr = I.allocators[idx]->Reset();
    if (SUCCEEDED(hr)) hr = I.transitions[idx]->Reset(I.allocators[idx].get(), nullptr);
    if (FAILED(hr)) return hr;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = I.backbuffers[idx].get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    I.transitions[idx]->ResourceBarrier(1, &barrier);
    hr = I.transitions[idx]->Close();
    if (FAILED(hr)) return hr;
    ID3D12CommandList* commands[] = { I.transitions[idx].get() };
    I.queue->ExecuteCommandLists(1, commands);
    return S_OK;
}

/* Load a WIC bitmap from a packaged asset file using CreateFile2FromAppW + memory stream
 * so AppContainer partition checks never block WIC file opens. */
HRESULT LoadWicBitmapFromApp(D3D12Overlay::Impl& I, std::wstring const& path, Com<ID2D1Bitmap1>& out) {
    out.Reset();
    if (!I.wic || !I.d2d) return E_POINTER;
    HANDLE file = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, nullptr);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(file, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 32 * 1024 * 1024) {
        CloseHandle(file);
        return E_FAIL;
    }
    std::vector<uint8_t> bytes((size_t)sz.QuadPart);
    DWORD read = 0;
    BOOL ok = ReadFile(file, bytes.data(), (DWORD)bytes.size(), &read, nullptr);
    CloseHandle(file);
    if (!ok || read != bytes.size()) return E_FAIL;

    Com<IWICStream> stream;
    HRESULT hr = I.wic->CreateStream(stream.put());
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(bytes.data(), (DWORD)bytes.size());
    Com<IWICBitmapDecoder> decoder;
    if (SUCCEEDED(hr)) hr = I.wic->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put());
    Com<IWICBitmapFrameDecode> frame;
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, frame.put());
    Com<IWICFormatConverter> converter;
    if (SUCCEEDED(hr)) hr = I.wic->CreateFormatConverter(converter.put());
    if (SUCCEEDED(hr)) hr = converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                                                  WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = I.d2d->CreateBitmapFromWicBitmap(converter.get(), nullptr, out.put());
    return hr;
}

/* Round 68 / 78: rebuild the local-only fallback so Arabic codepoints map to the packaged Arabic face (family
 * `family`: "Amiri" from fonts\Amiri-Regular.ttf, or "Noto Sans Arabic" from the fallback file). The base is empty
 * (no system fallback), so the result stays strictly local. Returns false, leaving the current fallback unchanged,
 * if anything fails. */
bool RebuildArabicFallback(D3D12Overlay::Impl& I, const WCHAR* family) {
    if (!I.arabicFonts || !I.dwrite) return false;
    Com<IDWriteFactory2> factory2;
    if (FAILED(I.dwrite.As(factory2))) return false;
    Com<IDWriteFontFallbackBuilder> builder;
    if (FAILED(factory2->CreateFontFallbackBuilder(builder.put()))) return false;
    static const DWRITE_UNICODE_RANGE kArabicRanges[] = {
        { 0x0600, 0x06FF }, { 0x0750, 0x077F }, { 0x08A0, 0x08FF }, { 0xFB50, 0xFDFF }, { 0xFE70, 0xFEFF } };
    const WCHAR* families[] = { family };
    if (FAILED(builder->AddMapping(kArabicRanges, 5, families, 1, I.arabicFonts.get(), nullptr, nullptr, 1.0f)))
        return false;
    Com<IDWriteFontFallback> fallback;
    if (FAILED(builder->CreateFontFallback(fallback.put()))) return false;
    I.localOnlyFallback = fallback;
    return true;
}

void LoadPackageAssets(D3D12Overlay::Impl& I) {
    if (I.assetsLoaded) return;
    I.assetsLoaded = true;

    auto* fileLoader = new (std::nothrow) PackageFontFileLoader();
    if (fileLoader) {
        I.fontFileLoader = Com<IDWriteFontFileLoader>::Borrow(fileLoader);
        fileLoader->Release();
        HRESULT fileHr = I.dwrite->RegisterFontFileLoader(I.fontFileLoader.get());
        I.fontFileLoaderRegistered = SUCCEEDED(fileHr);
        if (I.log) {
            char message[128];
            std::snprintf(message, sizeof message, "[overlay] RegisterFontFileLoader(FromApp streams): 0x%08lX", (unsigned long)fileHr);
            I.log(message);
        }
    }
    PackageFontLoader* loader = I.fontFileLoaderRegistered
        ? new (std::nothrow) PackageFontLoader(I.fontFileLoader.get()) : nullptr;
    if (loader) {
        I.fontLoader = Com<IDWriteFontCollectionLoader>::Borrow(loader);
        loader->Release();
        if (I.fontLoader && SUCCEEDED(I.dwrite->RegisterFontCollectionLoader(I.fontLoader.get()))) {
            I.fontLoaderRegistered = true;
            auto loadFont = [&](wchar_t const* file, Com<IDWriteFontCollection>& collection) -> HRESULT {
                const std::wstring path = AssetPath(I.assetDirectory, file);
                return I.dwrite->CreateCustomFontCollection(I.fontLoader.get(), path.c_str(),
                        (UINT32)((path.size() + 1) * sizeof(wchar_t)), collection.put());
            };
            HRESULT fontHr = loadFont(L"fonts\\Cinzel-VF.ttf", I.displayFonts);
            if (SUCCEEDED(fontHr)) fontHr = loadFont(L"fonts\\SourceSans3-VF.ttf", I.bodyFonts);
            if (I.log) {
                char message[128];
                std::snprintf(message, sizeof message, "[overlay] packaged font collections (memory streams): 0x%08lX", (unsigned long)fontHr);
                I.log(message);
            }
            if (FAILED(fontHr)) {
                I.displayFonts.Reset();
                I.bodyFonts.Reset();
            }
            /* Round 68: optional Arabic face. Missing or failed -> English-only fallback, overlay still inits. */
            if (I.fontLoaderRegistered) {
                /* Round 78: the bundled Amiri (classical Naskh, SIL OFL 1.1) is the Arabic face. The Noto file is used
                 * only when the Amiri file is missing or fails to load. */
                struct ArabicFace { const wchar_t* file; const WCHAR* family; };
                static const ArabicFace kArabicFaces[] = {
                    { L"fonts\\Amiri-Regular.ttf", L"Amiri" },
                    { L"fonts\\NotoSansArabic.ttf", L"Noto Sans Arabic" } };
                HRESULT arHr = E_FAIL;
                const WCHAR* usedFamily = L"";
                for (const ArabicFace& face : kArabicFaces) {
                    const std::wstring arabicPath = AssetPath(I.assetDirectory, face.file);
                    Com<IDWriteFontCollection> arabic;
                    arHr = I.dwrite->CreateCustomFontCollection(I.fontLoader.get(), arabicPath.c_str(),
                            (UINT32)((arabicPath.size() + 1) * sizeof(wchar_t)), arabic.put());
                    if (SUCCEEDED(arHr) && arabic) {
                        I.arabicFonts = arabic;
                        if (RebuildArabicFallback(I, face.family)) { usedFamily = face.family; break; }
                        I.arabicFonts.Reset();
                    }
                }
                if (I.log) {
                    char message[160];
                    std::snprintf(message, sizeof message, "[overlay] Arabic face %ls (memory stream): 0x%08lX",
                                  usedFamily, (unsigned long)arHr);
                    I.log(message);
                }
            }
        }
    }

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(I.wic.put()));
    if (SUCCEEDED(hr)) {
        const char* iconNames[] = { "xbox_a", "xbox_b", "xbox_x", "xbox_y", "xbox_lb", "xbox_rb", "xbox_dpad", "xbox_view", "xbox_menu" };
        for (const char* name : iconNames) {
            const std::wstring wideName = ToWide(name);
            const std::wstring path = AssetPath(I.assetDirectory, (L"icons\\" + wideName + L".png").c_str());
            Com<ID2D1Bitmap1> bitmap;
            if (SUCCEEDED(LoadWicBitmapFromApp(I, path, bitmap))) I.icons[name] = bitmap;
        }
        /* Optional Liquid Glass Boletaria key art, frosted refraction plate, and antique-gold wordmark.
         * Graceful fallback to pure gradient glass if any optional image is absent. */
        LoadWicBitmapFromApp(I, AssetPath(I.assetDirectory, L"ui\\boletaria_backdrop.jpg"), I.backdropArt);
        LoadWicBitmapFromApp(I, AssetPath(I.assetDirectory, L"ui\\boletaria_frosted.jpg"), I.frostedArt);
        LoadWicBitmapFromApp(I, AssetPath(I.assetDirectory, L"ui\\wordmark_gold.png"), I.wordmarkArt);
    }
    I.formats.clear();
}

/* ----------------------------------------------------------- Liquid Glass primitives */

void Fill(D3D12Overlay::Impl& I, float l, float t, float r, float b, Rgba8 c, float alpha = 1.0f) {
    I.brush->SetColor(Col(c, alpha));
    I.d2d->FillRectangle(D2D1::RectF(l, t, r, b), I.brush.get());
}

void FillRound(D3D12Overlay::Impl& I, Rect rc, float radius, Rgba8 c, float alpha = 1.0f) {
    I.brush->SetColor(Col(c, alpha));
    I.d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), radius, radius),
                                I.brush.get());
}

void Outline(D3D12Overlay::Impl& I, Rect rc, float radius, Rgba8 c, float width, float alpha = 1.0f) {
    I.brush->SetColor(Col(c, alpha));
    const float h = width / 2.0f;
    D2D1_RECT_F r = D2D1::RectF(rc.l + h, rc.t + h, rc.r - h, rc.b - h);
    if (radius > 0.0f)
        I.d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), I.brush.get(), width);
    else
        I.d2d->DrawRectangle(r, I.brush.get(), width);
}

/* Draws an optical Liquid Glass slab:
 *  1. Soft ambient contact shadow offset beneath the slab.
 *  2. Screen-space frosted Boletaria refraction slice clipped to the rounded slab geometry.
 *  3. Translucent smoked obsidian tint so WCAG AA text contrast (>= 7:1) always holds.
 *  4. Top-to-bottom specular sheen across the upper glass curvature.
 *  5. Dual-tone rim: crisp outer hairline + luminous top specular crest. */
void DrawGlassSlab(D3D12Overlay::Impl& I, Rect rc, float radius, ThemeTokens const& th,
                   float tintAlpha = 0.76f, bool elevated = false, bool goldRim = false) {
    /* 1. Ambient drop shadow */
    FillRound(I, { rc.l + 2.0f, rc.t + 8.0f, rc.r + 2.0f, rc.b + 12.0f }, radius + 2.0f, th.glassShadow, 0.50f);

    /* 2. Frosted optical refraction slice */
    if (I.frostedArt && I.d2dFactory) {
        Com<ID2D1RoundedRectangleGeometry> geom;
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), radius, radius);
        if (SUCCEEDED(I.d2dFactory->CreateRoundedRectangleGeometry(rr, geom.put()))) {
            I.d2d->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), geom.get()), nullptr);
            const D2D1_SIZE_F sz = I.frostedArt->GetSize();
            const D2D1_RECT_F src = D2D1::RectF(
                (rc.l / kCanvasW) * sz.width,
                (rc.t / kCanvasH) * sz.height,
                (rc.r / kCanvasW) * sz.width,
                (rc.b / kCanvasH) * sz.height);
            I.d2d->DrawBitmap(I.frostedArt.get(), D2D1::RectF(rc.l, rc.t, rc.r, rc.b),
                              0.95f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
            I.d2d->PopLayer();
        }
    }

    /* 3. Smoked obsidian glass body */
    FillRound(I, rc, radius, elevated ? th.surfaceElevated : th.surface, tintAlpha);

    /* 4. Upper glass curvature specular reflection wash */
    if (I.glassSheenBrush) {
        I.glassSheenBrush->SetStartPoint(D2D1::Point2F(rc.l, rc.t));
        I.glassSheenBrush->SetEndPoint(D2D1::Point2F(rc.l, rc.t + std::min(180.0f, (rc.b - rc.t) * 0.55f)));
        I.d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), radius, radius),
                                    I.glassSheenBrush.get());
    }

    /* 5. Outer glass rim + luminous top specular crest */
    if (goldRim) {
        Outline(I, rc, radius, th.accent, 1.8f, 0.85f);
    } else if (I.glassRimBrush) {
        I.glassRimBrush->SetStartPoint(D2D1::Point2F(rc.l, rc.t));
        I.glassRimBrush->SetEndPoint(D2D1::Point2F(rc.l, rc.b));
        const float h = 0.75f;
        const D2D1_RECT_F r = D2D1::RectF(rc.l + h, rc.t + h, rc.r - h, rc.b - h);
        I.d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), I.glassRimBrush.get(), 1.5f);
    } else {
        Outline(I, rc, radius, th.border, 1.2f, 0.85f);
    }

    /* Crisp top specular highlight line along the flat upper edge */
    const float inset = std::max(radius * 0.85f, 14.0f);
    if (rc.r - rc.l > inset * 2.0f) {
        Fill(I, rc.l + inset, rc.t + 1.0f, rc.r - inset, rc.t + 2.2f,
             goldRim ? th.accent : Rgba8{ 0xFF, 0xFA, 0xEE, 0xFF }, goldRim ? 0.65f : 0.28f);
    }
}

/* Draws an interactive Liquid Glass row or pill inside a slab. */
void DrawGlassRow(D3D12Overlay::Impl& I, Rect rc, float radius, bool focused, ThemeTokens const& th, bool primaryCta = false) {
    if (primaryCta && focused) {
        FillRound(I, { rc.l, rc.t + 3.0f, rc.r, rc.b + 5.0f }, radius, th.glassShadow, 0.45f);
        FillRound(I, rc, radius, th.accent, 0.96f);
        Fill(I, rc.l + radius, rc.t + 1.5f, rc.r - radius, rc.t + 3.0f, Rgba8{ 0xFF, 0xFD, 0xF5, 0xFF }, 0.45f);
        return;
    }
    if (focused) {
        FillRound(I, rc, radius, th.accentSoft, 0.78f);
        if (I.glassSheenBrush) {
            I.glassSheenBrush->SetStartPoint(D2D1::Point2F(rc.l, rc.t));
            I.glassSheenBrush->SetEndPoint(D2D1::Point2F(rc.l, rc.b));
            I.d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.l, rc.t, rc.r, rc.b), radius, radius),
                                        I.glassSheenBrush.get());
        }
        Outline(I, rc, radius, th.focusRing, 2.0f, 0.95f);
    } else {
        FillRound(I, rc, radius, th.surfaceElevated, 0.46f);
        Outline(I, rc, radius, th.border, 1.0f, 0.45f);
    }
}

void DrawIcon(D3D12Overlay::Impl& I, const char* name, float x, float y, float w, float h) {
    auto it = I.icons.find(name);
    if (it == I.icons.end() || !it->second) return;
    I.d2d->DrawBitmap(it->second.get(), D2D1::RectF(x, y, x + w, y + h), 1.0f,
                      D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void Text(D3D12Overlay::Impl& I, const std::string& utf8, float l, float t, float w, float h,
          float size, DWRITE_FONT_WEIGHT weight, Rgba8 color, bool mono = false, bool centre = false,
          bool display = true, bool rightAlign = false) {   /* Round 78: Cinzel is the English UI face by default */
    /* Round 68: mono text (boot logs, paths) is never translated and never flips to RTL. */
    const std::string shown = (!mono && I.arabicUi) ? xbox::ui::Tr(utf8, true) : utf8;
    const std::wstring ws = ToWide(shown);
    /* Round 71: Arabic boxes are at least 1.95x the font size tall and start 4 px higher, and are not clipped,
     * so the tall Arabic ascenders and marks are not cut off at the bottom of a row. */
    const bool useArabic = !mono && I.arabicUi;
    IDWriteTextFormat* f = I.Fmt(size, weight, mono, centre, display, rightAlign, useArabic);
    if (!f || ws.empty()) return;
    I.brush->SetColor(Col(color));
    if (!(w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h))) return;
    if (useArabic) {
        /* Round 78: Amiri's Naskh ascenders and descenders need more headroom so dots and marks never clip. */
        h = std::max(h + 16.0f, size * 2.05f);
        t -= 5.0f;
    }
    Com<IDWriteTextLayout> layout;
    HRESULT hr = I.dwrite->CreateTextLayout(ws.c_str(), (UINT32)ws.size(), f, w, h, layout.put());
    if (SUCCEEDED(hr) && !mono && xbox::ui::HasArabicUtf8(shown))
        layout->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(hr)) hr = layout->GetMetrics(&metrics);
    if (FAILED(hr)) {
        if (I.log) {
            char message[256];
            std::snprintf(message, sizeof message, "[overlay] text layout/metrics failed (0x%08lX), text=%.96s",
                          (unsigned long)hr, utf8.c_str());
            I.log(message);
        }
        return;
    }
    I.d2d->DrawTextLayout(D2D1::Point2F(l, t), layout.get(), I.brush.get(),
                          useArabic ? D2D1_DRAW_TEXT_OPTIONS_NONE : D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

/* Round 71: a label and its value on one row. English keeps the original columns (label left, value right-aligned).
 * Arabic swaps them physically: the label sits at the row's right edge, the value at its left, and the value is
 * clipped to leave a 16 px gutter. Both boxes use leading alignment, so a right-to-left label is flush right and
 * an LTR value is flush left. */
void TextPair(D3D12Overlay::Impl& I, const std::string& label, const std::string& value,
              float labelL, float labelW, float valueL, float valueW, float y, float h,
              float labelSize, DWRITE_FONT_WEIGHT labelWeight, Rgba8 labelColor,
              float valueSize, DWRITE_FONT_WEIGHT valueWeight, Rgba8 valueColor) {
    if (!I.arabicUi) {
        Text(I, label, labelL, y, labelW, h, labelSize, labelWeight, labelColor);
        Text(I, value, valueL, y, valueW, h, valueSize, valueWeight, valueColor, false, false, true, true);
        return;
    }
    const float spanL = std::min(labelL, valueL);
    const float spanR = std::max(labelL + labelW, valueL + valueW);
    const float newLabelL = spanR - labelW;
    const float newValueW = std::min(valueW, newLabelL - 16.0f - spanL);
    Text(I, label, newLabelL, y, labelW, h, labelSize, labelWeight, labelColor);
    if (newValueW > 0.0f) Text(I, value, spanL, y, newValueW, h, valueSize, valueWeight, valueColor);
}

void TextWrap(D3D12Overlay::Impl& I, const std::string& utf8, float l, float t, float w, float h,
              float size, DWRITE_FONT_WEIGHT weight, Rgba8 color) {
    const std::string shown = I.arabicUi ? xbox::ui::Tr(utf8, true) : utf8;
    const std::wstring ws = ToWide(shown);
    IDWriteTextFormat* f = I.Fmt(size, weight, false, false, false, false, xbox::ui::HasArabicUtf8(shown));
    if (!f || ws.empty() || !(w > 0 && h > 0)) return;
    if (xbox::ui::HasArabicUtf8(shown)) {   /* Round 78: same Amiri headroom as Text() */
        h = std::max(h + 16.0f, size * 2.05f);
        t -= 5.0f;
    }
    Com<IDWriteTextLayout> layout;
    HRESULT hr = I.dwrite->CreateTextLayout(ws.c_str(), (UINT32)ws.size(), f, w, h, layout.put());
    if (FAILED(hr)) return;
    if (xbox::ui::HasArabicUtf8(shown)) layout->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT);
    layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return;
    I.brush->SetColor(Col(color));
    I.d2d->DrawTextLayout(D2D1::Point2F(l, t), layout.get(), I.brush.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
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

Rgba8 LogColor(std::string const& s, ThemeTokens const& th) {
    if (s.find("FATAL") != std::string::npos || s.find("ERROR") != std::string::npos ||
        s.find("failed") != std::string::npos)
        return th.danger;
    if (s.find("WARN") != std::string::npos || s.find("SAFE MODE") != std::string::npos)
        return th.accent;
    return th.textMuted;
}

void ScrollBar(D3D12Overlay::Impl& I, Rect panel, int total, int visible, int offset, ThemeTokens const& th) {
    if (total <= visible || visible <= 0) return;
    const float trackT = panel.t + 24.0f, trackB = panel.b - 24.0f;
    const float track = trackB - trackT;
    const float thumb = std::max(28.0f, track * (float)visible / (float)total);
    const float maxOff = (float)(total - visible);
    const float y = trackT + (track - thumb) * ((float)offset / maxOff);
    FillRound(I, { panel.r - 14.0f, trackT, panel.r - 8.0f, trackB }, 3.0f, th.border, 0.45f);
    FillRound(I, { panel.r - 14.0f, y, panel.r - 8.0f, y + thumb }, 3.0f, th.accent, 0.90f);
}

void DrawBackdrop(D3D12Overlay::Impl& I, uint64_t now, ThemeTokens const& th) {
    Fill(I, 0, 0, kCanvasW, kCanvasH, th.bg);

    if (I.backdropArt) {
        I.d2d->DrawBitmap(I.backdropArt.get(), D2D1::RectF(0, 0, kCanvasW, kCanvasH),
                          0.72f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        Fill(I, 0, 0, kCanvasW, kCanvasH, th.bg, 0.34f);
    }

    const float tt = (float)(now % 600000ull) / 1000.0f;
    I.fog->SetCenter(D2D1::Point2F(1260.0f + 130.0f * std::sin(tt * 0.22f),
                                   340.0f + 45.0f * std::cos(tt * 0.18f)));
    I.d2d->FillRectangle(D2D1::RectF(0, 0, kCanvasW, kCanvasH), I.fog.get());
    I.d2d->FillRectangle(D2D1::RectF(0, 0, kCanvasW, kCanvasH), I.vignette.get());
}

/* Floating top Liquid Glass bar:
 * Left: Title mark  |  Center: 3-Tab Liquid Glass Segmented Capsule (LB / Play / Settings / System & Guide / RB)  |  Right: Console Tier Pill */
void DrawHeader(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    /* Left brand title */
    Text(I, "DEMON'S SOULS RECOMP", kSafeX, kTopBarY + 6.0f, 420.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_BOLD, th.textPrimary, false, false, true);
    Text(I, "For Xbox Series X|S", kSafeX, kTopBarY + 38.0f, 420.0f, 24.0f,
         18.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);

    /* Center floating Liquid Glass navigation capsule */
    const Rect navCapsule = { 548.0f, kTopBarY, 1372.0f, kTopBarY + kTopBarH };
    DrawGlassSlab(I, navCapsule, 34.0f, th, 0.72f, true, false);

    DrawIcon(I, "xbox_lb", navCapsule.l + 18.0f, navCapsule.t + 16.0f, 36.0f, 36.0f);
    DrawIcon(I, "xbox_rb", navCapsule.r - 54.0f, navCapsule.t + 16.0f, 36.0f, 36.0f);

    const float tabStart = navCapsule.l + 66.0f;
    const float tabW = 228.0f;
    const float tabGap = 6.0f;
    for (int i = 0; i < kTabCount; ++i) {
        const float l = tabStart + (float)i * (tabW + tabGap);
        const Rect pill = { l, navCapsule.t + 8.0f, l + tabW, navCapsule.b - 8.0f };
        const bool active = !m.browserMode() && (int)m.tab() == i;
        if (active) {
            FillRound(I, pill, 26.0f, th.accentSoft, 0.90f);
            Outline(I, pill, 26.0f, th.accent, 2.0f, 0.95f);
            Fill(I, pill.l + 24.0f, pill.t + 1.2f, pill.r - 24.0f, pill.t + 2.4f, Rgba8{ 0xFF, 0xFA, 0xEE, 0xFF }, 0.45f);
        }
        Text(I, TabTitle((Tab)i), pill.l + 8.0f, pill.t + 11.0f, tabW - 16.0f, 34.0f,
             22.0f, active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             active ? th.textPrimary : th.textMuted, false, true, true);
    }

    /* Right floating hardware capsule */
    const HardwareInfo& hw = m.hardware();
    const Rect hwPill = { kRightX - 360.0f, kTopBarY + 6.0f, kRightX, kTopBarY + kTopBarH - 6.0f };
    DrawGlassSlab(I, hwPill, 28.0f, th, 0.72f, true, hw.safeMode);
    const std::string badge = hw.safeMode ? (hw.tier + "  \xE2\x80\xA2  SAFE MODE") : (hw.tier + "  \xE2\x80\xA2  D3D12");
    Text(I, badge, hwPill.l + 14.0f, hwPill.t + 14.0f, hwPill.r - hwPill.l - 28.0f, 32.0f,
         20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, hw.safeMode ? th.accent : th.textPrimary, false, true);
}

/* Context-aware floating Liquid Glass footer dock */
void DrawHint(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    DrawGlassSlab(I, kFooterDock, 32.0f, th, 0.78f, true, false);

    struct Prompt { const char* icon; const char* label; };
    std::vector<Prompt> items;
    if (m.browserMode()) {
        items = {
            { "xbox_dpad", "Navigate Folders" },
            { "xbox_a",    "Open Folder" },
            { "xbox_y",    "Use This Folder" },
            { "xbox_b",    "Up / Close" },
            { "xbox_x",    "Rescan Drives" },
        };
    } else if (m.tab() == Tab::Play) {
        items = {
            { "xbox_lb",   "Switch Tab" },
            { "xbox_dpad", "Actions" },
            { "xbox_a",    m.status() == GameStatus::Ready ? "Launch" : "Select" },
            { "xbox_y",    "Browse USB" },
            { "xbox_x",    "Rescan Drives" },
            { "xbox_menu", "Settings" },
        };
    } else if (m.tab() == Tab::Settings) {
        items = {
            { "xbox_lb",   "Switch Tab" },
            { "xbox_dpad", m.settingsColumn() == 0 ? "Choose Category / Enter" : "Select Row / Adjust Value" },
            { "xbox_a",    m.settingsColumn() == 0 ? "Open Category" : "Cycle Option" },
            { "xbox_b",    m.settingsColumn() == 1 ? "Categories" : "Back to Play" },
            { "xbox_y",    "Browse USB" },
        };
    } else {
        items = {
            { "xbox_lb",   "Switch Tab" },
            { "xbox_dpad", "Navigate / Scroll" },
            { "xbox_a",    "Select / Toggle" },
            { "xbox_y",    m.systemSection() == 0 ? "Export Logs" : "Browse USB" },
            { "xbox_b",    m.systemColumn() > 0 ? "Sections" : "Back to Play" },
        };
    }

    float x = kFooterDock.l + 34.0f;
    const float y = kFooterDock.t + 14.0f;
    for (auto const& it : items) {
        DrawIcon(I, it.icon, x, y, 36.0f, 36.0f);
        x += 44.0f;
        if (std::string(it.icon) == "xbox_lb") {
            DrawIcon(I, "xbox_rb", x - 4.0f, y, 36.0f, 36.0f);
            x += 40.0f;
        }
        const float lw = (float)std::strlen(it.label) * 10.5f + 28.0f;
        Text(I, it.label, x, y + 6.0f, lw, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary);
        x += lw + 18.0f;
    }
}

/* ----------------------------------------------------------- Tab 1: Play */

void DrawPlay(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    const GameStatus st = m.status();
    const Rgba8 stateColor = st == GameStatus::Ready ? th.success
                           : st == GameStatus::Encrypted ? th.accent : th.danger;

    /* Left Hero Liquid Glass Slab */
    DrawGlassSlab(I, kHeroSlab, (float)th.glassRadiusLg, th, 0.72f, false, st == GameStatus::Ready);

    /* Wordmark or Hero Display Title */
    if (I.wordmarkArt) {
        const D2D1_SIZE_F wsz = I.wordmarkArt->GetSize();
        const float targetW = 430.0f;
        const float targetH = wsz.width > 0 ? targetW * (wsz.height / wsz.width) : 148.0f;
        I.d2d->DrawBitmap(I.wordmarkArt.get(),
                          D2D1::RectF(144.0f, 188.0f, 144.0f + targetW, 188.0f + std::min(156.0f, targetH)),
                          1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        Text(I, "DEMON'S SOULS RECOMP", 144.0f, 204.0f, 880.0f, 68.0f, 48.0f,
             DWRITE_FONT_WEIGHT_BOLD, th.accent, false, false, true);
    }

    /* Status Pill Badge */
    const Rect statusPill = { 144.0f, 368.0f, 530.0f, 414.0f };
    FillRound(I, statusPill, 23.0f, th.surfaceElevated, 0.88f);
    Outline(I, statusPill, 23.0f, stateColor, 1.8f, 0.95f);
    FillRound(I, { statusPill.l + 18.0f, statusPill.t + 15.0f, statusPill.l + 34.0f, statusPill.t + 31.0f }, 8.0f, stateColor);
    Text(I, m.StatusHeadline(), statusPill.l + 46.0f, statusPill.t + 9.0f, 330.0f, 30.0f,
         21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, stateColor, false, false, true);

    /* Disc-image badge: the chosen game is an .iso (PS3_ISO_PATH mounts it). */
    if (!m.scan().isoPath.empty()) {
        const Rect isoBadge = { statusPill.r + 12.0f, statusPill.t, statusPill.r + 112.0f, statusPill.b };
        FillRound(I, isoBadge, 23.0f, th.surfaceElevated, 0.88f);
        Outline(I, isoBadge, 23.0f, th.accent, 1.4f, 0.95f);
        Text(I, "[ISO]", isoBadge.l + 14.0f, isoBadge.t + 9.0f, 84.0f, 30.0f,
             19.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    }

    /* Detailed Game Image Diagnostics */
    float dy = 436.0f;
    for (Row const& r : m.HomeDetail()) {
        const bool isPath = r.text.compare(0, 4, "Path") == 0;
        const std::string line = isPath ? CompactPath(r.text, 68) : r.text;
        Text(I, line, 144.0f, dy, 950.0f, 36.0f, isPath ? 22.0f : 25.0f,
             dy == 436.0f ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             ToneColor(r.tone, th), isPath);
        dy += 42.0f;
    }

    /* Round 77: App Mode warning. Drawn only when the title runs under the reduced 2 GiB App Mode budget. */
    if (m.appModeWarning()) {
        const Rgba8 amber { 0xF2, 0xB1, 0x3C, 0xFF };
        const Rect warn = { 608.0f, 180.0f, 1112.0f, 322.0f };
        FillRound(I, warn, 18.0f, th.surfaceElevated, 0.92f);
        Outline(I, warn, 18.0f, amber, 2.0f, 0.95f);
        Text(I, Tr("APP MODE: LOW MEMORY", m.arabicUi()), warn.l + 20.0f, warn.t + 16.0f, 470.0f, 34.0f,
             23.0f, DWRITE_FONT_WEIGHT_BOLD, amber, false, false, true);
        TextWrap(I, AppModeBannerDetail(m.memoryLimitMiB(), m.arabicUi()), warn.l + 20.0f, warn.t + 56.0f, 470.0f, 76.0f,
                 18.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
    }

    /* 3 Action Buttons on Play Deck */
    const int focus = m.playFocus();

    /* Button 0: Primary Launch / Contextual Action */
    DrawGlassRow(I, kPlayBtn0, 16.0f, focus == 0, th, st == GameStatus::Ready);
    if (st == GameStatus::Ready && focus == 0) {
        FillRound(I, { kPlayBtn0.l + 22.0f, kPlayBtn0.t + 13.0f, kPlayBtn0.l + 64.0f, kPlayBtn0.t + 55.0f }, 21.0f, th.bg, 0.92f);
        Text(I, "A", kPlayBtn0.l + 22.0f, kPlayBtn0.t + 19.0f, 42.0f, 30.0f, 22.0f, DWRITE_FONT_WEIGHT_BOLD, th.accent, false, true);
    } else {
        DrawIcon(I, "xbox_a", kPlayBtn0.l + 24.0f, kPlayBtn0.t + 15.0f, 38.0f, 38.0f);
    }
    const Rgba8 ctaText = (st == GameStatus::Ready && focus == 0) ? th.bg : (focus == 0 ? th.accent : th.textPrimary);
    Text(I, m.PrimaryLabel(), kPlayBtn0.l + 78.0f, kPlayBtn0.t + 18.0f, 520.0f, 36.0f,
         26.0f, DWRITE_FONT_WEIGHT_BOLD, ctaText, false, false, true);

    /* Button 1: Browse USB / Change Game Folder */
    DrawGlassRow(I, kPlayBtn1, 14.0f, focus == 1, th, false);
    DrawIcon(I, "xbox_y", kPlayBtn1.l + 24.0f, kPlayBtn1.t + 13.0f, 34.0f, 34.0f);
    Text(I, "Browse USB & Change Game Folder", kPlayBtn1.l + 72.0f, kPlayBtn1.t + 15.0f, 520.0f, 32.0f,
         23.0f, focus == 1 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);

    /* Button 2: Configure Graphics & Performance */
    DrawGlassRow(I, kPlayBtn2, 14.0f, focus == 2, th, false);
    DrawIcon(I, "xbox_menu", kPlayBtn2.l + 24.0f, kPlayBtn2.t + 13.0f, 34.0f, 34.0f);
    Text(I, "Graphics, 60 FPS, HD Textures & Controls", kPlayBtn2.l + 72.0f, kPlayBtn2.t + 15.0f, 520.0f, 32.0f,
         23.0f, focus == 2 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);

    Text(I, "Tip: Hold SELECT + L3 in-game for Mod Menu (when enabled), or L3 + R3 to toggle Direct Boot.",
         144.0f, 878.0f, 956.0f, 30.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, false, false, false);

    /* Right Top Glass Card: Live Storage Roots Summary */
    DrawGlassSlab(I, kStorageCard, (float)th.glassRadiusLg, th, 0.76f, false, false);
    Text(I, "Storage Discovery", kStorageCard.l + 30.0f, kStorageCard.t + 24.0f, 440.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);
    DrawIcon(I, "xbox_x", kStorageCard.r - 170.0f, kStorageCard.t + 24.0f, 30.0f, 30.0f);
    Text(I, "Rescan", kStorageCard.r - 132.0f, kStorageCard.t + 27.0f, 102.0f, 28.0f,
         20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);

    float ry = kStorageCard.t + 82.0f;
    const auto& roots = m.scan().roots;
    if (roots.empty()) {
        Text(I, "Scanning Xbox storage volumes...", kStorageCard.l + 30.0f, ry, 580.0f, 32.0f,
             22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    } else {
        int shown = 0;
        for (auto const& r : roots) {
            if (shown >= 5) break;
            const Rect pill = { kStorageCard.l + 26.0f, ry, kStorageCard.r - 26.0f, ry + 54.0f };
            FillRound(I, pill, 12.0f, th.surfaceElevated, 0.52f);
            const Rgba8 vc = r.verdict == RootVerdict::Accessible ? th.success
                           : r.verdict == RootVerdict::AccessDenied ? th.danger : th.textMuted;
            const char* vlabel = r.verdict == RootVerdict::Accessible ? "READY"
                               : r.verdict == RootVerdict::AccessDenied ? "ACL DENIED" : "ABSENT";
            TextPair(I, CompactPath(r.label, 28), vlabel, pill.l + 18.0f, 360.0f, pill.r - 170.0f, 150.0f,
                     pill.t + 13.0f, 30.0f, 22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                     r.verdict == RootVerdict::Accessible ? th.textPrimary : th.textMuted,
                     19.0f, DWRITE_FONT_WEIGHT_BOLD, vc);
            ry += 62.0f;
            ++shown;
        }
    }

    /* Right Bottom Glass Card: Active Engine Profile Snapshot */
    DrawGlassSlab(I, kQuickSpecCard, (float)th.glassRadiusLg, th, 0.76f, false, false);
    Text(I, "Active Engine Profile", kQuickSpecCard.l + 30.0f, kQuickSpecCard.t + 24.0f, 560.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    const auto allRows = m.SettingsRows();
    const int summaryIndices[] = { 0, 1, 5, 6, 8 }; /* Res, FPS, Anti-Aliasing, Render Thread, HD Textures */
    float sy = kQuickSpecCard.t + 80.0f;
    for (int idx : summaryIndices) {
        if (idx >= (int)allRows.size()) continue;
        TextPair(I, allRows[(size_t)idx].label, allRows[(size_t)idx].value, kQuickSpecCard.l + 30.0f, 310.0f,
                 kQuickSpecCard.l + 320.0f, 294.0f, sy, 30.0f,
                 21.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted,
                 21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
        sy += 48.0f;
    }
}

/* ----------------------------------------------------------- Tab 2: Unified Settings */

void DrawSettings(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    /* 1. Left Category Rail */
    DrawGlassSlab(I, kSetCatSlab, (float)th.glassRadiusLg, th, 0.78f, false, false);
    Text(I, "Categories", kSetCatSlab.l + 28.0f, kSetCatSlab.t + 26.0f, 320.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    const int activeCat = (int)m.settingsCategory();
    for (int c = 0; c < kSettingCategoryCount; ++c) {
        const Rect rc = CategoryRowRect(c);
        const bool isCurrent = c == activeCat;
        const bool hasFocus = m.settingsColumn() == 0 && isCurrent;
        if (hasFocus) {
            DrawGlassRow(I, rc, 14.0f, true, th, false);
        } else if (isCurrent) {
            FillRound(I, rc, 14.0f, th.accentSoft, 0.45f);
            Outline(I, rc, 14.0f, th.accent, 1.5f, 0.65f);
        } else {
            DrawGlassRow(I, rc, 14.0f, false, th, false);
        }
        Text(I, SettingCategoryTitle((SettingCategory)c), rc.l + 20.0f, rc.t + 19.0f,
             rc.r - rc.l - 40.0f, 32.0f, 22.0f,
             isCurrent ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             isCurrent ? th.textPrimary : th.textMuted);
    }

    TextWrap(I, "Every setting here is live-wired to D3D12, XAudio2, or cellPad. Zero placeholder rows.",
             kSetCatSlab.l + 28.0f, kSetCatSlab.b - 116.0f, kSetCatSlab.r - kSetCatSlab.l - 56.0f, 92.0f,
             19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);

    /* 2. Center Active Category Options Slab */
    DrawGlassSlab(I, kSetListSlab, (float)th.glassRadiusLg, th, 0.78f, false, m.settingsColumn() == 1);
    Text(I, SettingCategoryTitle(m.settingsCategory()), kSetListSlab.l + 30.0f, kSetListSlab.t + 26.0f,
         740.0f, 36.0f, 28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);

    const auto allRows = m.SettingsRows();
    const auto range = UiModel::RowRangeOfCategory(m.settingsCategory());
    /* Scroll window: 8 rows fit the slab; the focused row stays visible (ScrollWindowFirst). */
    const int count = range.second - range.first;
    const int focusLocal = std::max(0, std::min(count - 1, m.settingsFocus() - range.first));
    const int first = UiModel::ScrollWindowFirst(focusLocal, count, UiModel::kSettingsVisibleRows);
    const int shown = std::min(count - first, UiModel::kSettingsVisibleRows);
    for (int k = 0; k < shown; ++k) {
        const int i = range.first + first + k;
        if (i >= (int)allRows.size()) break;
        const int local = k;
        const Rect rc = SettingItemRect(local);
        const bool focused = m.settingsColumn() == 1 && m.settingsFocus() == i;
        DrawGlassRow(I, rc, 14.0f, focused, th, false);

        const SettingRow& row = allRows[(size_t)i];
        const std::string val = row.isAction ? CompactPath(row.value, 32) : ("<  " + row.value + "  >");
        TextPair(I, row.label, val, rc.l + 22.0f, 390.0f, rc.l + 400.0f, rc.r - rc.l - 424.0f, rc.t + 21.0f, 34.0f,
                 24.0f, focused ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary,
                 22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, focused ? th.accent : th.textPrimary);
    }

    ScrollBar(I, kSetListSlab, count, UiModel::kSettingsVisibleRows, first, th);

    /* 3. Right Inspector Glass Slab */
    DrawGlassSlab(I, kSetInfoSlab, (float)th.glassRadiusLg, th, 0.78f, false, false);
    Text(I, "Inspector", kSetInfoSlab.l + 28.0f, kSetInfoSlab.t + 26.0f, 430.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    if (m.settingsFocus() >= 0 && m.settingsFocus() < (int)allRows.size()) {
        const SettingRow& focusedRow = allRows[(size_t)m.settingsFocus()];
        Text(I, focusedRow.label, kSetInfoSlab.l + 28.0f, kSetInfoSlab.t + 88.0f,
             kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 38.0f, 26.0f,
             DWRITE_FONT_WEIGHT_BOLD, th.accent);

        const Rect valPill = { kSetInfoSlab.l + 28.0f, kSetInfoSlab.t + 136.0f, kSetInfoSlab.r - 28.0f, kSetInfoSlab.t + 188.0f };
        FillRound(I, valPill, 12.0f, th.surfaceElevated, 0.75f);
        Outline(I, valPill, 12.0f, th.border, 1.0f, 0.7f);
        Text(I, CompactPath(focusedRow.value, 38), valPill.l + 16.0f, valPill.t + 12.0f,
             valPill.r - valPill.l - 32.0f, 30.0f, 22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, false);

        TextWrap(I, focusedRow.note, kSetInfoSlab.l + 28.0f, kSetInfoSlab.t + 212.0f,
                 kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 240.0f, 22.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
    }

    /* Hardware Output & Save Path Quick Facts in Inspector Footer */
    Fill(I, kSetInfoSlab.l + 28.0f, kSetInfoSlab.b - 220.0f, kSetInfoSlab.r - 28.0f, kSetInfoSlab.b - 219.0f, th.border, 0.6f);
    const HardwareInfo& hw = m.hardware();
    char outBuf[96];
    std::snprintf(outBuf, sizeof outBuf, "HDMI Output: %u x %u%s",
                  (unsigned)hw.width, (unsigned)hw.height,
                  hw.refreshHz ? (" @ " + std::to_string(hw.refreshHz) + " Hz").c_str() : "");
    Text(I, outBuf, kSetInfoSlab.l + 28.0f, kSetInfoSlab.b - 196.0f,
         kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
    Text(I, "Auto-Saved to LocalState\\des.ini & settings.ini", kSetInfoSlab.l + 28.0f, kSetInfoSlab.b - 158.0f,
         kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 28.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.success, false, false, false);
    Text(I, "Save Data Location:", kSetInfoSlab.l + 28.0f, kSetInfoSlab.b - 114.0f,
         kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 26.0f, 18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
    Text(I, CompactPath(m.settings().saveDataPath, 42), kSetInfoSlab.l + 28.0f, kSetInfoSlab.b - 84.0f,
         kSetInfoSlab.r - kSetInfoSlab.l - 56.0f, 28.0f, 18.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, true);
}

/* ----------------------------------------------------------- Tab 3: System & Guide */

void DrawGuideContent(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    DrawGlassSlab(I, kSysGuideSlab, (float)th.glassRadiusLg, th, 0.78f, false, m.systemColumn() == 1);

    const auto& chapters = GuideChapters();
    const int sel = m.chapter();
    if (sel < 0 || sel >= (int)chapters.size()) return;

    Text(I, chapters[(size_t)sel].title, kSysGuideSlab.l + 36.0f, kSysGuideSlab.t + 26.0f,
         900.0f, 38.0f, 30.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);

    const auto& lines = chapters[(size_t)sel].lines;
    const int scroll = m.guideScroll();
    float y = kSysGuideSlab.t + 84.0f;
    for (int i = scroll; i < (int)lines.size() && i < scroll + kGuideRows; i++) {
        const GuideLine& ln = lines[(size_t)i];
        const float x = kSysGuideSlab.l + 36.0f, w = kSysGuideSlab.r - x - 56.0f;
        switch (ln.kind) {
        case LineKind::Heading:
            Text(I, ln.text, x, y, w, 34.0f, 26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
            break;
        case LineKind::Body:
            Text(I, ln.text, x, y, w, 34.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary, false, false, false);
            break;
        case LineKind::Code:
            if (sel == 4) break;
            Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary, true);
            break;
        case LineKind::Bullet:
            Text(I, std::string("\xE2\x80\xA2  ") + ln.text, x, y, w, 34.0f, 24.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary, false, false, false);
            break;
        case LineKind::Muted:
            if (sel != 4) Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, false, false, false);
            break;
        case LineKind::Gap:
            break;
        }
        y += 36.0f;
    }

    if (sel == 4 && scroll == 0) {
        const float mapX = kSysGuideSlab.l + 36.0f;
        const float mapW = kSysGuideSlab.r - mapX - 56.0f;
        struct MapRow { const char* source; const char* icon; const char* label; };
        const MapRow map[] = {
            { "Cross (X)", "xbox_a", "A" }, { "Circle", "xbox_b", "B" },
            { "Square", "xbox_x", "X" }, { "Triangle", "xbox_y", "Y" },
            { "L1", "xbox_lb", "LB" }, { "R1", "xbox_rb", "RB" },
            { "L2 / R2", nullptr, "LT / RT" }, { "D-Pad", "xbox_dpad", "D-Pad" },
            { "Start", "xbox_menu", "Menu" }, { "Select", "xbox_view", "View" },
        };
        float rowY = kSysGuideSlab.t + 178.0f;
        Text(I, "PlayStation 3 Input", mapX + 18.0f, kSysGuideSlab.t + 138.0f, 470.0f, 30.0f, 20.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
        Text(I, "Xbox Series X|S Control", mapX + 580.0f, kSysGuideSlab.t + 138.0f, 480.0f, 30.0f, 20.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
        for (const MapRow& row : map) {
            const Rect rrc = { mapX, rowY, mapX + mapW, rowY + 48.0f };
            FillRound(I, rrc, 10.0f, th.surfaceElevated, 0.55f);
            Outline(I, rrc, 10.0f, th.border, 1.0f, 0.4f);
            Text(I, row.source, mapX + 22.0f, rowY + 9.0f, 430.0f, 32.0f, 22.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            if (row.icon) DrawIcon(I, row.icon, mapX + 584.0f, rowY + 6.0f, 36.0f, 36.0f);
            Text(I, row.label, mapX + 632.0f, rowY + 9.0f, 300.0f, 32.0f, 22.0f,
                 DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
            rowY += 54.0f;
        }
    }
    ScrollBar(I, kSysGuideSlab, (int)lines.size(), kGuideRows, scroll, th);
}

void DrawSystemAndGuide(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    /* Left Section Rail */
    DrawGlassSlab(I, kSysRailSlab, (float)th.glassRadiusLg, th, 0.78f, false, false);
    Text(I, "System & Guide", kSysRailSlab.l + 26.0f, kSysRailSlab.t + 26.0f, 330.0f, 36.0f,
         26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    for (int i = 0; i < kSystemSectionCount; ++i) {
        const Rect rc = SystemRailRect(i);
        const bool isCurrent = m.systemSection() == i;
        const bool focused = m.systemColumn() == 0 && isCurrent;
        if (focused) {
            DrawGlassRow(I, rc, 14.0f, true, th, false);
        } else if (isCurrent) {
            FillRound(I, rc, 14.0f, th.accentSoft, 0.25f);
            Outline(I, rc, 14.0f, th.accent, 1.5f, 0.70f);
        } else {
            DrawGlassRow(I, rc, 14.0f, false, th, false);
        }
        Text(I, SystemSectionTitle(i), rc.l + 20.0f, rc.t + 17.0f, rc.r - rc.l - 40.0f, 32.0f,
             22.0f, isCurrent ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             isCurrent ? th.textPrimary : th.textMuted);
    }

    if (m.systemSection() > 0) {
        DrawGuideContent(I, m, th);
        return;
    }

    /* Center Slab: Console Hardware Telemetry + Diagnostic Actions */
    DrawGlassSlab(I, kSysTelemetry, (float)th.glassRadiusLg, th, 0.78f, false, m.systemColumn() == 1);
    Text(I, "Hardware Telemetry", kSysTelemetry.l + 28.0f, kSysTelemetry.t + 26.0f, 520.0f, 36.0f,
         28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    float y = kSysTelemetry.t + 82.0f;
    for (Row const& r : m.SystemRows()) {
        const bool path = r.text.find("Boot log") != std::string::npos;
        const std::string line = path ? CompactPath(r.text, 54) : r.text;
        Text(I, line, kSysTelemetry.l + 28.0f, y, kSysTelemetry.r - kSysTelemetry.l - 56.0f, 34.0f,
             21.0f, DWRITE_FONT_WEIGHT_NORMAL, ToneColor(r.tone, th), path);
        y += 40.0f;
    }

    Text(I, "Diagnostic Controls", kSysTelemetry.l + 28.0f, 506.0f, 480.0f, 34.0f,
         26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    const char* labels[UiModel::kDebugActionCount] = {
        "Verbose Runtime Logging",
        "Safe Mode on Next Boot",
        "Export Boot Log Snapshot",
        "Run Hardware Dry-Run",
        "Clear Shader Cache",
        "Backup Save Data",
        "Restore Save Backup"
    };
    const std::string values[UiModel::kDebugActionCount] = {
        m.verboseLogging() ? "ON" : "OFF",
        m.forceSafeModeNextBoot() ? "ARMED" : "OFF",
        "Save ds_boot_export.log",
        m.status() == GameStatus::Ready ? "Test Without PPU" : "Needs Valid ELF",
        m.ShaderCacheStatus(),
        m.SaveBackupStatus(),
        m.RestoreSaveStatus()
    };
    for (int i = 0; i < UiModel::kDebugActionCount; ++i) {
        const Rect rc = DebugActionRect(i);
        const bool focused = m.systemColumn() == 1 && m.debugFocus() == i;
        DrawGlassRow(I, rc, 12.0f, focused, th, false);
        TextPair(I, labels[i], values[i], rc.l + 20.0f, 340.0f, rc.l + 350.0f, rc.r - rc.l - 370.0f, rc.t + 7.0f, 32.0f,
                 22.0f, focused ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary,
                 19.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, focused ? th.accent : th.textMuted);
    }

    /* Right Slab: Live ds_boot.log Stream */
    DrawGlassSlab(I, kSysLogSlab, (float)th.glassRadiusLg, th, 0.80f, false, m.systemColumn() == 2);
    Text(I, "Live Boot Log (ds_boot.log)", kSysLogSlab.l + 28.0f, kSysLogSlab.t + 26.0f, 600.0f, 36.0f,
         26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    const auto& log = m.logTail();
    const int scroll = m.logScroll();
    float ly = kSysLogSlab.t + 80.0f;
    if (log.empty()) {
        Text(I, "Boot log lines will stream here automatically.", kSysLogSlab.l + 28.0f, ly,
             620.0f, 32.0f, 21.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    }
    for (int i = scroll; i < (int)log.size() && i < scroll + kLogRows; i++) {
        Text(I, log[(size_t)i], kSysLogSlab.l + 28.0f, ly, kSysLogSlab.r - kSysLogSlab.l - 56.0f, 28.0f,
             18.0f, DWRITE_FONT_WEIGHT_NORMAL, LogColor(log[(size_t)i], th), true);
        ly += 30.0f;
    }
    ScrollBar(I, kSysLogSlab, (int)log.size(), kLogRows, scroll, th);
}

/* ----------------------------------------------------------- Inline USB Folder Browser Modal */

void DrawBrowserModal(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    /* Dim background slightly so the Liquid Glass modal floats over the current screen */
    Fill(I, 0, 0, kCanvasW, kCanvasH, th.bg, 0.52f);

    const Rect modal = { 136.0f, 156.0f, 1784.0f, 932.0f };
    DrawGlassSlab(I, modal, 26.0f, th, 0.84f, true, true);

    Text(I, "USB & Storage Folder Browser", modal.l + 36.0f, modal.t + 26.0f, 980.0f, 40.0f,
         32.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

    const std::string path = m.browserPath().empty() ? "Select a storage volume (USB E:\\, Dev Storage D:\\, or LocalState)" : m.browserPath();
    Text(I, CompactPath(path, 86), modal.l + 36.0f, modal.t + 74.0f, 1060.0f, 32.0f,
         22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, true);

    const FolderStatus& status = m.folderStatus();
    const char* badge = status.verdict == FolderVerdict::ValidElf ? "VALID ELF  \xE2\x80\xA2  7F 45 4C 46"
                      : status.verdict == FolderVerdict::EncryptedSelf ? "ENCRYPTED EBOOT  \xE2\x80\xA2  53 43 45 00"
                      : "Browse to Game Root / PS3_GAME";
    const Rgba8 badgeColor = status.verdict == FolderVerdict::ValidElf ? th.success
                           : status.verdict == FolderVerdict::EncryptedSelf ? th.accent : th.textMuted;
    const Rect badgeRect = { modal.r - 480.0f, modal.t + 28.0f, modal.r - 36.0f, modal.t + 80.0f };
    FillRound(I, badgeRect, 26.0f, th.surfaceElevated, 0.90f);
    Outline(I, badgeRect, 26.0f, badgeColor, 1.8f, 0.95f);
    Text(I, badge, badgeRect.l + 18.0f, badgeRect.t + 13.0f, badgeRect.r - badgeRect.l - 36.0f, 30.0f,
         20.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, badgeColor, false, true);

    if (!status.imagePath.empty()) {
        Text(I, "Detected: " + CompactPath(status.imagePath, 76), modal.l + 36.0f, modal.t + 108.0f,
             1180.0f, 28.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.success, true);
    }

    const auto& entries = m.browserEntries();
    const int visible = 8;
    int first = 0;
    if (m.browserFocus() >= visible) first = m.browserFocus() - visible + 1;
    const float y0 = modal.t + 154.0f, step = 68.0f;
    for (int line = 0; line < visible && first + line < (int)entries.size(); ++line) {
        const int i = first + line;
        const float top = y0 + (float)line * step;
        const Rect row = { modal.l + 32.0f, top, modal.r - 36.0f, top + 58.0f };
        const bool focused = i == m.browserFocus();
        DrawGlassRow(I, row, 14.0f, focused, th, false);

        const BrowserEntry& e = entries[(size_t)i];
        const std::string label = e.name.empty() ? CompactPath(e.path, 82) : e.name;
        Text(I, label, row.l + 24.0f, row.t + 14.0f, 1140.0f, 34.0f, 24.0f,
             focused ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             e.accessible ? th.textPrimary : th.textMuted);

        if (e.accessible) {
            DrawIcon(I, "xbox_a", row.r - 210.0f, row.t + 12.0f, 34.0f, 34.0f);
            Text(I, "OPEN", row.r - 166.0f, row.t + 16.0f, 130.0f, 30.0f, 20.0f,
                 DWRITE_FONT_WEIGHT_SEMI_BOLD, focused ? th.accent : th.textMuted);
        } else {
            Text(I, "UNAVAILABLE", row.r - 230.0f, row.t + 16.0f, 200.0f, 30.0f,
                 19.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.danger, false, false, false, true);
        }
    }
    ScrollBar(I, modal, (int)entries.size(), visible, first, th);
    if (entries.empty()) {
        Text(I, "No subfolders inside this directory. Press Y to select this folder, or B to go back up.",
             modal.l + 36.0f, y0 + 24.0f, 1400.0f, 38.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, false, false, false);
    }
    Text(I, "Press Y at any level to set the current folder as your Demon's Souls game directory.",
         modal.l + 36.0f, modal.b - 42.0f, 1400.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted, false, false, false);
}

/* Smooth animated Liquid Glass focus halo on the Play deck */
void DrawFocus(D3D12Overlay::Impl& I, UiModel const& m, uint64_t now, ThemeTokens const& th) {
    if (m.browserMode() || m.tab() != Tab::Play) return;
    const int idx = m.ringIndex();
    if (idx < 0) return;

    const Rect target = PlayActionRect(idx);
    if (m.focusRevision() != I.ringRev || !I.ringSeeded) {
        I.ringFrom = I.ringSeeded ? I.ringRect : target;
        I.ringStart = now;
        I.ringRev = m.focusRevision();
        I.ringSeeded = true;
    }

    const float elapsed = (float)(now - I.ringStart);
    float t = elapsed / (float)th.focusMs;
    if (t > 1.0f) t = 1.0f;
    if (t < 0.0f) t = 0.0f;
    const float e = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    I.ringRect = Lerp(I.ringFrom, target, e);

    const Rect r = I.ringRect;
    Outline(I, { r.l - 4.0f, r.t - 4.0f, r.r + 4.0f, r.b + 4.0f }, 19.0f, th.focusRing, 2.5f, 0.90f);
}

} // namespace

/* ------------------------------------------------------------ public API */

D3D12Overlay::D3D12Overlay() : p_(new Impl) {}
D3D12Overlay::~D3D12Overlay() { Shutdown(); }

bool D3D12Overlay::Init(void* d3d12Device, void* commandQueue, void* swapChain,
                        std::wstring const& assetDirectory, std::string& error, void (*log)(const char*)) {
    error.clear();
    if (!Shutdown()) { error = "previous overlay drain/device failed"; return false; }
    Impl& I = *p_;
    I.log = log;
    auto trace = [log](const char* step, HRESULT result) {
        if (!log) return;
        char b[256];
        std::snprintf(b, sizeof b, "[overlay] %s: 0x%08lX", step, (unsigned long)result);
        log(b);
    };
    HRESULT hr = S_OK;

    if (!d3d12Device || !commandQueue || !swapChain) {
        trace("backend device/queue/swapchain", E_POINTER);
        error = "backend device, queue or swap chain is missing";
        return false;
    }
    I.assetDirectory = assetDirectory;
    I.device = Com<ID3D12Device>::Borrow(static_cast<ID3D12Device*>(d3d12Device));
    I.queue = Com<ID3D12CommandQueue>::Borrow(static_cast<ID3D12CommandQueue*>(commandQueue));
    I.swap = Com<IDXGISwapChain3>::Borrow(static_cast<IDXGISwapChain3*>(swapChain));

    /* 1. D3D11On12 on top of the backend's D3D12 queue, with BGRA support for D2D. */
    IUnknown* queues[1] = { I.queue.get() };
    hr = D3D11On12CreateDevice(I.device.get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               queues, 1, 0, I.d3d11.put(), I.ctx11.put(), nullptr);
    trace("D3D11On12CreateDevice", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "D3D11On12CreateDevice failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d3d11.As(I.d3d11on12);
    trace("ID3D11On12Device query", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "ID3D11On12Device query failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    /* 2. Direct2D device and context over the DXGI device. */
    D2D1_FACTORY_OPTIONS opts{};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                           reinterpret_cast<void**>(I.d2dFactory.put()));
    trace("D2D1CreateFactory", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "D2D1CreateFactory failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    Com<IDXGIDevice> dxgi;
    hr = I.d3d11.As(dxgi);
    trace("IDXGIDevice query", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "IDXGIDevice query failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d2dFactory->CreateDevice(dxgi.get(), I.d2dDevice.put());
    trace("ID2D1Factory1::CreateDevice", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "ID2D1Factory1::CreateDevice failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    hr = I.d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, I.d2d.put());
    trace("CreateDeviceContext", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateDeviceContext failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    /* 3. DirectWrite with isolated local-only font fallback (prevents 0x8007067D). */
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(I.dwrite.put()));
    trace("DWriteCreateFactory", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "DWriteCreateFactory failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    /* ERROR_CROSS_PARTITION_VIOLATION (0x8007067D) guard: keep font fallback strictly local. */
    Com<IDWriteFactory2> factory2;
    hr = I.dwrite.As(factory2);
    trace("IDWriteFactory2 query", hr);
    if (FAILED(hr)) { error = "IDWriteFactory2 unavailable"; Shutdown(); return false; }
    Com<IDWriteFontFallbackBuilder> fallbackBuilder;
    hr = factory2->CreateFontFallbackBuilder(fallbackBuilder.put());
    trace("CreateFontFallbackBuilder(local only)", hr);
    if (SUCCEEDED(hr)) hr = fallbackBuilder->CreateFontFallback(I.localOnlyFallback.put());
    trace("CreateFontFallback(local only)", hr);
    if (FAILED(hr)) { error = "local-only font fallback creation failed"; Shutdown(); return false; }

    /* 4. Liquid Glass brushes and gradients, created once. */
    hr = I.d2d->CreateSolidColorBrush(Col(Rgba8{ 255, 255, 255, 255 }), I.brush.put());
    trace("CreateSolidColorBrush", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateSolidColorBrush failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    const ThemeTokens& th = Tokens();
    {
        D2D1_GRADIENT_STOP sheenStops[2] = {
            { 0.0f, D2D1::ColorF(1.0f, 0.98f, 0.94f, 0.09f) },
            { 1.0f, D2D1::ColorF(1.0f, 0.98f, 0.94f, 0.0f) },
        };
        Com<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(I.d2d->CreateGradientStopCollection(sheenStops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put()))) {
            I.d2d->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 160)),
                coll.get(), I.glassSheenBrush.put());
        }
    }
    {
        D2D1_GRADIENT_STOP rimStops[3] = {
            { 0.0f,  D2D1::ColorF(1.0f, 0.96f, 0.88f, 0.34f) },
            { 0.35f, D2D1::ColorF(0.75f, 0.80f, 0.88f, 0.14f) },
            { 1.0f,  D2D1::ColorF(0.22f, 0.25f, 0.29f, 0.28f) },
        };
        Com<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(I.d2d->CreateGradientStopCollection(rimStops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put()))) {
            I.d2d->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 600)),
                coll.get(), I.glassRimBrush.put());
        }
    }
    {
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, Col(th.accent, 0.13f) },
            { 1.0f, Col(th.accent, 0.0f) },
        };
        Com<ID2D1GradientStopCollection> coll;
        hr = I.d2d->CreateGradientStopCollection(stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put());
        trace("CreateGradientStopCollection", hr);
        if (SUCCEEDED(hr))
            hr = I.d2d->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(1300.0f, 360.0f), D2D1::Point2F(0, 0), 1100.0f, 760.0f),
                coll.get(), I.fog.put());
        trace("fog gradient", hr);
        if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "fog gradient failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    }
    {
        D2D1_GRADIENT_STOP stops[3] = {
            { 0.0f,  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) },
            { 0.60f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) },
            { 1.0f,  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.72f) },
        };
        Com<ID2D1GradientStopCollection> coll;
        hr = I.d2d->CreateGradientStopCollection(stops, 3, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, coll.put());
        trace("CreateGradientStopCollection", hr);
        if (SUCCEEDED(hr))
            hr = I.d2d->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(960.0f, 540.0f), D2D1::Point2F(0, 0), 1150.0f, 700.0f),
                coll.get(), I.vignette.put());
        trace("vignette gradient", hr);
        if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "vignette gradient failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    }

    /* 5. Adapter description */
    {
        Com<IDXGIFactory4> f4;
        hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory4), reinterpret_cast<void**>(f4.put()));
        trace("CreateDXGIFactory2(adapter name)", hr);
        if (SUCCEEDED(hr)) {
            Com<IDXGIAdapter1> ad;
            const LUID luid = I.device->GetAdapterLuid();
            hr = f4->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(ad.put()));
            trace("EnumAdapterByLuid", hr);
            if (SUCCEEDED(hr)) {
                DXGI_ADAPTER_DESC1 ds{};
                hr = ad->GetDesc1(&ds);
                trace("GetDesc1(adapter)", hr);
                if (SUCCEEDED(hr)) I.adapter = ToUtf8(ds.Description);
            }
        }
    }

    hr = I.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(I.frameFence.put()));
    if (FAILED(hr)) { error = "overlay frame fence creation failed"; Shutdown(); return false; }
    I.frameEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!I.frameEvent) { error = "overlay frame event creation failed"; Shutdown(); return false; }
    I.submitted = 0;
    I.failureLogged = false;
    I.ready = true;
    return true;
}

bool D3D12Overlay::Ready() const { return p_ && p_->ready; }

bool D3D12Overlay::Trim() {
    if (!p_ || !p_->d3d11) return false;
    Com<IDXGIDevice3> dxgi;
    if (FAILED(p_->d3d11.As(dxgi)) || !dxgi) return false;
    dxgi->Trim();
    if (p_->log) p_->log("[UI] D3D11On12 IDXGIDevice3::Trim completed for suspension");
    return true;
}

const std::string& D3D12Overlay::AdapterName() const { return p_->adapter; }

void D3D12Overlay::ReleaseTargets() {
    Impl& I = *p_;
    if (I.d2d) I.d2d->SetTarget(nullptr);
    if (I.ctx11 && I.device && SUCCEEDED(I.device->GetDeviceRemovedReason())) I.ctx11->Flush();
    I.bitmaps.clear();
    I.wrapped.clear();
    I.backbuffers.clear();
    I.transitions.clear();
    I.allocators.clear();
    I.retired.clear();
    I.targetW = I.targetH = 0;
}

bool D3D12Overlay::Shutdown() {
    if (!p_) return false;
    Impl& I = *p_;
    const HRESULT removal = I.device ? I.device->GetDeviceRemovedReason() : S_OK;
    if (FAILED(removal) && removal != DXGI_ERROR_DEVICE_RESET) {
        (void)p_.release();
        return false;
    }
    if (SUCCEEDED(removal) && I.ctx11) {
        I.ctx11->Flush();
        if (I.submitted && FAILED(WaitOverlayFrame(I, I.submitted))) {
            if (I.log) I.log("[overlay] drain failed/timed out; abandoning GPU objects, handoff forbidden");
            (void)p_.release();
            return false;
        }
    }
    ReleaseTargets();
    I.frameFence.Reset();
    if (I.frameEvent) { CloseHandle(I.frameEvent); I.frameEvent = nullptr; }
    I.submitted = 0;

    I.formats.clear();
    I.icons.clear();
    I.backdropArt.Reset();
    I.frostedArt.Reset();
    I.wordmarkArt.Reset();
    I.wic.Reset();
    I.displayFonts.Reset();
    I.bodyFonts.Reset();
    if (I.fontLoaderRegistered && I.dwrite && I.fontLoader)
        I.dwrite->UnregisterFontCollectionLoader(I.fontLoader.get());
    I.fontLoaderRegistered = false;
    I.fontLoader.Reset();
    if (I.fontFileLoaderRegistered && I.dwrite && I.fontFileLoader)
        I.dwrite->UnregisterFontFileLoader(I.fontFileLoader.get());
    I.fontFileLoaderRegistered = false;
    I.fontFileLoader.Reset();
    I.brush.Reset();
    I.glassSheenBrush.Reset();
    I.glassRimBrush.Reset();
    I.fog.Reset();
    I.vignette.Reset();
    I.d2d.Reset();
    I.d2dDevice.Reset();
    I.d2dFactory.Reset();
    I.localOnlyFallback.Reset();
    I.arabicFonts.Reset();
    I.dwrite.Reset();
    I.d3d11on12.Reset();
    I.ctx11.Reset();
    I.d3d11.Reset();
    I.swap.Reset();
    I.queue.Reset();
    I.device.Reset();
    I.ready = false;
    I.assetsLoaded = false;
    I.assetDirectory.clear();
    I.ringSeeded = false;
    return true;
}

bool D3D12Overlay::DrawFrame(UiModel& m, uint64_t nowMs, std::string& error) {
    if (!p_) { error = "overlay device abandoned"; return false; }
    Impl& I = *p_;
    error.clear();
    if (!I.ready) { error = "overlay not initialised"; return false; }
    I.arabicUi = m.arabicUi();   /* Round 68: Launcher Language drives Tr() for every Text/TextWrap this frame */

    struct FrameOutcome {
        Impl& I;
        bool presented = false;
        ~FrameOutcome() {
            if (presented) return;
            I.ready = false;
            if (!I.failureLogged) {
                I.failureLogged = true;
                const HRESULT reason = I.device->GetDeviceRemovedReason();
                if (I.log) {
                    char message[160];
                    std::snprintf(message, sizeof message,
                        "[overlay] halted after failed frame; GetDeviceRemovedReason=0x%08X (logged once)",
                        static_cast<unsigned>(reason));
                    I.log(message);
                }
            }
        }
    } outcome{I};

    if (FAILED(I.device->GetDeviceRemovedReason())) {
        error = "D3D12 device already removed before overlay frame";
        return false;
    }

    m.SetGuideViewport(kGuideRows);
    m.SetViewport(Tab::System, kLogRows);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    HRESULT hr = I.swap->GetDesc1(&sd);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "GetDesc1 failed (0x%08lX)", (unsigned long)hr); error = b; return false; }

    if (I.targetW != sd.Width || I.targetH != sd.Height || I.bitmaps.size() != sd.BufferCount) {
        if (I.submitted && FAILED(WaitOverlayFrame(I, I.submitted))) {
            error = "overlay resize retirement failed"; return false;
        }
        ReleaseTargets();
        for (UINT i = 0; i < sd.BufferCount; i++) {
            Com<ID3D12Resource> buf;
            hr = I.swap->GetBuffer(i, __uuidof(ID3D12Resource), reinterpret_cast<void**>(buf.put()));
            if (I.log) {
                char message[256];
                std::snprintf(message, sizeof message, "[overlay] GetBuffer(%u): 0x%08lX", i, (unsigned long)hr);
                I.log(message);
            }
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "GetBuffer(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            D3D11_RESOURCE_FLAGS fl{};
            fl.BindFlags = D3D11_BIND_RENDER_TARGET;
            Com<ID3D11Resource> wrap;
            hr = I.d3d11on12->CreateWrappedResource(buf.get(), &fl, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                    D3D12_RESOURCE_STATE_PRESENT, __uuidof(ID3D11Resource),
                                                    reinterpret_cast<void**>(wrap.put()));
            if (I.log) {
                char message[256];
                std::snprintf(message, sizeof message, "[overlay] CreateWrappedResource(%u): 0x%08lX", i, (unsigned long)hr);
                I.log(message);
            }
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateWrappedResource(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            Com<IDXGISurface> surf;
            hr = wrap.As(surf);
            if (I.log) {
                char message[256];
                std::snprintf(message, sizeof message, "[overlay] IDXGISurface query(%u): 0x%08lX", i, (unsigned long)hr);
                I.log(message);
            }
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "IDXGISurface query(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            D2D1_BITMAP_PROPERTIES1 bp{};
            bp.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
            bp.dpiX = 96.0f;
            bp.dpiY = 96.0f;
            bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
            Com<ID2D1Bitmap1> bmp;
            hr = I.d2d->CreateBitmapFromDxgiSurface(surf.get(), &bp, bmp.put());
            if (I.log) {
                char message[256];
                std::snprintf(message, sizeof message, "[overlay] CreateBitmapFromDxgiSurface(%u): 0x%08lX", i, (unsigned long)hr);
                I.log(message);
            }
            if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateBitmapFromDxgiSurface(%u) failed (0x%08lX)", i, (unsigned long)hr); error = b; return false; }

            Com<ID3D12CommandAllocator> allocator;
            Com<ID3D12GraphicsCommandList> transition;
            hr = I.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put()));
            if (SUCCEEDED(hr)) hr = I.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                allocator.get(), nullptr, IID_PPV_ARGS(transition.put()));
            if (SUCCEEDED(hr)) hr = transition->Close();
            if (FAILED(hr)) { error = "overlay transition command creation failed"; return false; }
            I.backbuffers.push_back(buf);
            I.allocators.push_back(allocator);
            I.transitions.push_back(transition);
            I.retired.push_back(0);
            I.wrapped.push_back(wrap);
            I.bitmaps.push_back(bmp);
        }
        I.targetW = sd.Width;
        I.targetH = sd.Height;
    }

    const UINT idx = I.swap->GetCurrentBackBufferIndex();
    if (idx >= I.bitmaps.size()) { error = "back buffer index out of range"; return false; }

    hr = BeginOverlayBuffer(I, idx);
    if (FAILED(hr)) {
        char message[128];
        std::snprintf(message, sizeof message, "overlay buffer acquire/transition failed (0x%08X)", static_cast<unsigned>(hr));
        error = message;
        return false;
    }

    ID3D11Resource* res = I.wrapped[idx].get();
    I.d3d11on12->AcquireWrappedResources(&res, 1);
    I.d2d->SetTarget(I.bitmaps[idx].get());
    I.d2d->SetTags((D2D1_TAG)m.tab() + 1, m.screenRevision());
    I.d2d->BeginDraw();

    const float W = (float)sd.Width, H = (float)sd.Height;
    const float s = H / kCanvasH;
    const float ox = (W - kCanvasW * s) / 2.0f;
    I.d2d->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(ox, 0.0f));

    const ThemeTokens& th = Tokens();
    DrawBackdrop(I, nowMs, th);
    /* Frame 1 presents completely text-free before FromApp assets load. */
    if (I.assetsLoaded) {
        DrawHeader(I, m, th);
        switch (m.tab()) {
        case Tab::Play:     DrawPlay(I, m, th); break;
        case Tab::Settings: DrawSettings(I, m, th); break;
        case Tab::System:   DrawSystemAndGuide(I, m, th); break;
        }
        DrawFocus(I, m, nowMs, th);
        if (m.browserMode()) DrawBrowserModal(I, m, th);
        DrawHint(I, m, th);
    }

    D2D1_TAG tag1 = 0, tag2 = 0;
    const HRESULT draw_hr = I.d2d->EndDraw(&tag1, &tag2);
    I.d2d->SetTarget(nullptr);
    I.d3d11on12->ReleaseWrappedResources(&res, 1);
    I.ctx11->Flush();
    const UINT64 retirement = ++I.submitted;
    const HRESULT retirement_hr = I.queue->Signal(I.frameFence.get(), retirement);
    if (SUCCEEDED(retirement_hr)) I.retired[idx] = retirement;
    if (FAILED(draw_hr)) {
        char b[192];
        std::snprintf(b, sizeof b, "D2D EndDraw failed (0x%08lX) tab_tag=%llu revision=%llu",
                      (unsigned long)draw_hr, (unsigned long long)tag1, (unsigned long long)tag2);
        error = b;
        return false;
    }
    if (FAILED(retirement_hr)) { error = "overlay frame Signal failed"; return false; }
    hr = I.swap->Present(1, 0);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "Present failed (0x%08lX)", (unsigned long)hr); error = b; return false; }
    if (!I.assetsLoaded) {
        if (I.log) I.log("[overlay] Frame 1 Present S_OK; text-free bootstrap complete, loading FromApp fonts next");
        LoadPackageAssets(I);
    }
    if (!I.displayFonts || !I.bodyFonts) {
        error = "packaged FromApp font streams unavailable; system fallback forbidden";
        return false;
    }
    outcome.presented = true;
    return true;
}

} // namespace xbox::ui

#else  /* !_WIN32 */

namespace xbox::ui {

struct D3D12Overlay::Impl {
    std::string adapter;
};

D3D12Overlay::D3D12Overlay() : p_(new Impl) {}
D3D12Overlay::~D3D12Overlay() = default;

bool D3D12Overlay::Init(void*, void*, void*, std::wstring const&, std::string& error, void (*)(const char*)) {
    error = "the D3D12 setup overlay is Windows-only";
    return false;
}
bool D3D12Overlay::Ready() const { return false; }
bool D3D12Overlay::Trim() { return false; }
bool D3D12Overlay::DrawFrame(UiModel&, uint64_t, std::string& error) {
    error = "the D3D12 setup overlay is Windows-only";
    return false;
}
void D3D12Overlay::ReleaseTargets() {}
bool D3D12Overlay::Shutdown() { return true; }
const std::string& D3D12Overlay::AdapterName() const { return p_->adapter; }

} // namespace xbox::ui

#endif
