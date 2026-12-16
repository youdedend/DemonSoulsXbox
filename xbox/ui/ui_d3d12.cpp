// ui_d3d12.cpp -- draws the setup screens (ui_model.h) onto the D3D12 swap chain.
//
// Pipeline, per frame:
//   D3D11On12 wraps the back buffer  ->  Direct2D draws it  ->  flush  ->  Present(vsync)
//
// Coordinates are authored on a 1920x1080 canvas (the 10-foot baseline) and
// scaled uniformly to the output, so 4K gets proportionally larger type and the
// 5% safe area stays a 96/54 px margin in canvas units. Cinzel and Source Sans 3
// are bundled; Consolas is reserved for ds_boot.log and filesystem paths.
//
// Each failing step returns its HRESULT, so the caller can write it to
// ds_boot.log. Nothing in this file throws or exits the process.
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

#include <cmath>
#include <cstdio>
#include <map>
#include <new>
#include <utility>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "windowscodecs.lib")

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
        *time = 0; return S_OK; /* package fonts are immutable for this process */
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

/* DirectWrite's custom collection loader lets the package use its bundled
 * fonts without installing them into the user's profile. */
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
    std::wstring assetDirectory;
    Com<IWICImagingFactory> wic;
    std::map<std::string, Com<ID2D1Bitmap1>> icons;
    bool fontLoaderRegistered = false;
    bool assetsLoaded = false;

    Com<ID2D1SolidColorBrush>        brush;
    Com<ID2D1RadialGradientBrush>    fog;
    Com<ID2D1RadialGradientBrush>    vignette;

    Com<ID3D12Fence> frameFence;
    HANDLE frameEvent = nullptr;
    UINT64 submitted = 0;
    std::vector<UINT64> retired;
    std::vector<Com<ID3D12Resource>> backbuffers;
    std::vector<Com<ID3D12CommandAllocator>> allocators;
    std::vector<Com<ID3D12GraphicsCommandList>> transitions;
    std::vector<Com<ID3D11Resource>> wrapped;   /* one per back buffer */
    std::vector<Com<ID2D1Bitmap1>>   bitmaps;   /* D2D targets over the wrapped buffers */
    UINT targetW = 0;
    UINT targetH = 0;

    std::map<std::string, Com<IDWriteTextFormat>> formats;

    std::string adapter;
    bool ready = false;
    bool failureLogged = false;

    /* Focus ring: eased from its previous rectangle to the focused one. */
    Rect ringRect{ 0, 0, 0, 0 };
    Rect ringFrom{ 0, 0, 0, 0 };
    uint64_t ringStart = 0;
    uint32_t ringRev = 0;
    bool ringSeeded = false;

    /* Text format for (size, weight, font, alignment), created on first use. */
    IDWriteTextFormat* Fmt(float size, DWRITE_FONT_WEIGHT weight, bool mono, bool centre, bool display) {
        char key[96];
        std::snprintf(key, sizeof key, "%.1f|%d|%d|%d|%d", size, (int)weight, mono ? 1 : 0, centre ? 1 : 0, display ? 1 : 0);
        auto it = formats.find(key);
        if (it != formats.end()) return it->second.get();

        Com<IDWriteTextFormat> f;
        /* Never resolve a system family, even on Frame 1 or font-load failure. */
        IDWriteFontCollection* collection = display && !mono ? displayFonts.get() : bodyFonts.get();
        if (!collection || !localOnlyFallback) return nullptr;
        const wchar_t* family = display && !mono ? L"Cinzel" : L"Source Sans 3";
        HRESULT hr = dwrite->CreateTextFormat(family, collection, weight, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", f.put());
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
        f->SetTextAlignment(centre ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        formats[key] = f;
        return f.get();
    }
};

namespace {

/* A per-buffer fence protects allocator reuse and all D2D work on that buffer.
 * UINT64_MAX is device loss, never successful retirement. */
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
    // InState is an ownership contract, not a request for an implicit barrier.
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

/* Gate A requires a text-free presented frame before package assets are read.
 * DrawFrame then loads FromApp memory-stream fonts before any text is drawn. */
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
                /* Fail closed: never fall back to a partition-external font. */
                I.displayFonts.Reset();
                I.bodyFonts.Reset();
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
            Com<IWICBitmapDecoder> decoder; Com<IWICBitmapFrameDecode> frame; Com<IWICFormatConverter> converter;
            hr = I.wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, decoder.put());
            if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, frame.put());
            if (SUCCEEDED(hr)) hr = I.wic->CreateFormatConverter(converter.put());
            if (SUCCEEDED(hr)) hr = converter->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
            Com<ID2D1Bitmap1> bitmap;
            if (SUCCEEDED(hr)) hr = I.d2d->CreateBitmapFromWicBitmap(converter.get(), nullptr, bitmap.put());
            if (SUCCEEDED(hr)) I.icons[name] = bitmap;
        }
    }
    I.formats.clear();
}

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

void DrawIcon(D3D12Overlay::Impl& I, const char* name, float x, float y, float w, float h) {
    auto it = I.icons.find(name);
    if (it == I.icons.end() || !it->second) return;
    I.d2d->DrawBitmap(it->second.get(), D2D1::RectF(x, y, x + w, y + h), 1.0f,
                      D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

void Text(D3D12Overlay::Impl& I, const std::string& utf8, float l, float t, float w, float h,
          float size, DWRITE_FONT_WEIGHT weight, Rgba8 color, bool mono = false, bool centre = false,
          bool display = false) {
    const std::wstring ws = ToWide(utf8);
    IDWriteTextFormat* f = I.Fmt(size, weight, mono, centre, display);
    if (!f || ws.empty()) return;
    I.brush->SetColor(Col(color));
    if (!(w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h))) return;
    Com<IDWriteTextLayout> layout;
    HRESULT hr = I.dwrite->CreateTextLayout(ws.c_str(), (UINT32)ws.size(), f, w, h, layout.put());
    DWRITE_TEXT_METRICS metrics{};
    if (SUCCEEDED(hr)) hr = layout->GetMetrics(&metrics); /* force shaping now, outside the D2D batch */
    if (FAILED(hr)) {
        if (I.log) {
            char message[256];
            std::snprintf(message, sizeof message, "[overlay] text layout/metrics failed (0x%08lX), text=%.96s",
                          (unsigned long)hr, utf8.c_str());
            I.log(message);
        }
        return; /* do not enqueue an invalid DirectWrite layout into D2D */
    }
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
    Text(I, AppTitle(), kSafeX, 40, 1200, 48, 30.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);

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
             active ? th.textPrimary : th.textMuted, false, false, true);
        if (active) Fill(I, l, 160.0f, l + 300.0f, 163.0f, th.accent);
    }
    Fill(I, kSafeX, 178.0f, kRightX, 179.0f, th.border);
}

void ButtonIcon(D3D12Overlay::Impl& I, const char* icon, float x, float y, float size = 38.0f) {
    DrawIcon(I, icon, x, y, size, size);
}

void ButtonPill(D3D12Overlay::Impl& I, float x, float y, float w, const char* icon, ThemeTokens const& th) {
    const Rect rc = { x, y, x + w, y + 44.0f };
    FillRound(I, rc, 10.0f, th.surfaceElevated);
    Outline(I, rc, 10.0f, th.textMuted, 1.5f);
    const float iconSize = 38.0f;
    ButtonIcon(I, icon, x + (w - iconSize) * 0.5f, y + 3.0f, iconSize);
}

void DpadGlyph(D3D12Overlay::Impl& I, float x, float y, ThemeTokens const&) {
    DrawIcon(I, "xbox_dpad", x, y + 1.0f, 38.0f, 38.0f);
}

void DrawHint(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    Fill(I, 0, kHintTop, kCanvasW, kCanvasH, th.surface);
    Fill(I, 0, kHintTop, kCanvasW, kHintTop + 1.0f, th.border);
    const float y = kHintTop + 8.0f;
    ButtonPill(I, 96.0f, y, 42.0f, "xbox_lb", th);
    ButtonPill(I, 144.0f, y, 42.0f, "xbox_rb", th);
    Text(I, "Tabs", 194.0f, y + 8.0f, 58.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    DpadGlyph(I, 264.0f, y, th);
    Text(I, "Navigate / scroll", 308.0f, y + 8.0f, 168.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonIcon(I, "xbox_a", 488.0f, y + 1.0f);
    Text(I, m.browserMode() ? "Enter / Select" : "Select", 530.0f, y + 8.0f, 116.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonIcon(I, "xbox_b", 658.0f, y + 1.0f);
    Text(I, m.browserMode() ? "Up / Back" : "Back", 700.0f, y + 8.0f, 104.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonIcon(I, "xbox_x", 816.0f, y + 1.0f);
    Text(I, "Rescan", 858.0f, y + 8.0f, 82.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonIcon(I, "xbox_y", 952.0f, y + 1.0f);
    const char* yHint = m.browserMode() ? "Choose folder" : m.tab() == Tab::Logs ? "Flush / export"
        : m.tab() == Tab::Settings ? "Game settings" : "Open browser";
    Text(I, yHint, 994.0f, y + 8.0f, 164.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonPill(I, 1174.0f, y, 54.0f, "xbox_view", th);
    Text(I, "Browser", 1234.0f, y + 8.0f, 86.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    ButtonPill(I, 1332.0f, y, 54.0f, "xbox_menu", th);
    Text(I, "Options", 1392.0f, y + 8.0f, 96.0f, 28.0f, 20.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawHome(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    const GameStatus st = m.status();
    const Rgba8 stateColor = st == GameStatus::Ready ? th.success
                           : st == GameStatus::Encrypted ? th.accent : th.danger;

    /* Status card. */
    FillRound(I, kStatusCard, 6.0f, th.surface);
    Outline(I, kStatusCard, 6.0f, th.border, 1.0f);
    Text(I, m.StatusHeadline(), 136.0f, 244.0f, 900.0f, 56.0f, 44.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, stateColor, false, false, true);

    float y = 312.0f;
    for (Row const& r : m.HomeDetail()) {
        const bool path = r.text.compare(0, 4, "Path") == 0;
        Text(I, r.text, 136.0f, y, 924.0f, 34.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL,
             ToneColor(r.tone, th), path);
        y += 36.0f;
    }

    /* Primary button: filled gold for READY, outlined otherwise. */
    if (st == GameStatus::Ready) {
        FillRound(I, kPrimaryBtn, 6.0f, th.accent);
        ButtonIcon(I, "xbox_a", kPrimaryBtn.l + 92.0f, kPrimaryBtn.t + 11.0f, 38.0f);
        Text(I, m.PrimaryLabel(), kPrimaryBtn.l + 140.0f, kPrimaryBtn.t + 12.0f,
             kPrimaryBtn.r - kPrimaryBtn.l - 164.0f, 40.0f, 25.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.bg);
    } else {
        FillRound(I, kPrimaryBtn, 6.0f, th.surfaceElevated);
        Outline(I, kPrimaryBtn, 6.0f, th.accent, 2.0f);
        Text(I, m.PrimaryLabel(), kPrimaryBtn.l + 24.0f, kPrimaryBtn.t + 12.0f,
             kPrimaryBtn.r - kPrimaryBtn.l - 48.0f, 40.0f, 26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, true);
    }
    if (st != GameStatus::Ready) {
        ButtonIcon(I, "xbox_x", 136.0f, 558.0f, 34.0f);
        Text(I, "Rescan USB", 176.0f, 562.0f, 600.0f, 30.0f, 22.0f,
             DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    }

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
        Text(I, cards[i].title, rc.l + 28.0f, rc.t + 22.0f, kCardW - 56.0f, 40.0f, 28.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);
        Text(I, cards[i].desc, rc.l + 28.0f, rc.t + 66.0f, kCardW - 56.0f, 30.0f, 22.0f,
             DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    }

    /* Hero, below the status card. */
    Text(I, "Demon's Souls", kSafeX, 648.0f, 1100.0f, 72.0f, 56.0f,
         DWRITE_FONT_WEIGHT_BOLD, th.textPrimary, false, false, true);
    Text(I, "Xbox Series X|S Dev Mode port", kSafeX, 728.0f, 1100.0f, 36.0f, 26.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawGuide(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    const auto& chapters = GuideChapters();
    const int sel = m.chapter();

    for (int i = 0; i < (int)chapters.size(); i++) {
        const Rect rc = FocusRectFor(Tab::Guide, i);
        if (i == sel) FillRound(I, rc, 6.0f, th.surfaceElevated);
        Text(I, chapters[(size_t)i].title, rc.l + 24.0f, rc.t + 22.0f, kChapterW - 48.0f, 34.0f, 25.0f,
             i == sel ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             i == sel ? th.textPrimary : th.textMuted, false, false, true);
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
            Text(I, ln.text, x, y, w, 34.0f, 28.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
            break;
        case LineKind::Body:
            Text(I, ln.text, x, y, w, 34.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            break;
        case LineKind::Code:
            if (sel == 4) break; /* chapter five uses the bundled Series X|S prompt PNGs below */
            Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary, true);
            break;
        case LineKind::Bullet:
            Text(I, std::string("\xE2\x80\xA2  ") + ln.text, x, y, w, 34.0f, 24.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            break;
        case LineKind::Muted:
            if (sel != 4) Text(I, ln.text, x, y, w, 34.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
            break;
        case LineKind::Gap:
            break;
        }
        y += 34.0f;
    }
    if (sel == 4 && scroll == 0) {
        const float mapX = kGuidePanel.l + 36.0f;
        const float mapW = kGuidePanel.r - mapX - 60.0f;
        struct MapRow { const char* source; const char* icon; const char* label; };
        const MapRow map[] = {
            { "Cross (X)", "xbox_a", "A" }, { "Circle", "xbox_b", "B" },
            { "Square", "xbox_x", "X" }, { "Triangle", "xbox_y", "Y" },
            { "L1", "xbox_lb", "LB" }, { "R1", "xbox_rb", "RB" },
            { "L2 / R2", nullptr, "LT / RT" }, { "D-Pad", "xbox_dpad", "D-Pad" },
            { "Start", "xbox_menu", "Menu" }, { "Select", "xbox_view", "View" },
        };
        float rowY = kGuidePanel.t + 166.0f;
        Text(I, "PlayStation input", mapX, kGuidePanel.t + 126.0f, 470.0f, 32.0f, 20.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
        Text(I, "Xbox Series X|S", mapX + 560.0f, kGuidePanel.t + 126.0f, 480.0f, 32.0f, 20.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textMuted);
        for (const MapRow& row : map) {
            FillRound(I, { mapX, rowY, mapX + mapW - 12.0f, rowY + 48.0f }, 5.0f, th.surfaceElevated);
            Text(I, row.source, mapX + 22.0f, rowY + 8.0f, 430.0f, 32.0f, 22.0f,
                 DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
            if (row.icon) DrawIcon(I, row.icon, mapX + 574.0f, rowY + 6.0f, 36.0f, 36.0f);
            Text(I, row.label, mapX + 620.0f, rowY + 8.0f, 300.0f, 32.0f, 22.0f,
                 DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent);
            rowY += 50.0f;
        }
        Text(I, "Menus follow the same mapping: LB/RB switch tabs; B goes back.", mapX, kPanelBottom - 34.0f,
             mapW - 8.0f, 26.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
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
             ToneColor(r.tone, th));
        y += 34.0f;
    }
    ScrollBar(I, kScanPanel, (int)rows.size(), kScannerRows, scroll, th);
    ButtonIcon(I, "xbox_x", kScanPanel.l + 30.0f, kPanelBottom - 48.0f, 34.0f);
    Text(I, "Rescan Storage Now", kScanPanel.l + 72.0f, kPanelBottom - 44.0f, 600.0f, 34.0f,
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

/* Options > Game settings: the des.ini page. Same panels and row geometry as
 * Options; the right panel explains the focused setting. */
void DrawGameSettingsPage(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    Text(I, "GAME SETTINGS  /  des.ini", 124.0f, 236.0f, 760.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    Text(I, "Saved when you press B. Shadows and Cutscenes apply at the next launch.", 124.0f, 264.0f, 800.0f, 22.0f, 17.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    Text(I, "FOCUSED SETTING", 988.0f, 236.0f, 780.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    const auto& fields = DesFields();
    const int focus = m.settingsFocus();
    if (focus >= 0 && focus < (int)fields.size()) {
        const DesField& fd = fields[(size_t)focus];
        Text(I, fd.note, 988.0f, 286.0f, 790.0f, 64.0f, 22.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
        Text(I, fd.live ? "Read by this build." : "Stored now. Read by the next build.",
             988.0f, 366.0f, 790.0f, 26.0f, 18.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    }
    const auto rows = m.SettingsRows();
    for (int i = 0; i < (int)rows.size(); ++i) {
        const Rect rc = SettingRect(i);
        if (i == m.settingsFocus()) {
            FillRound(I, rc, 7.0f, th.accentSoft, 0.65f);
            Outline(I, rc, 7.0f, th.focusRing, 2.0f);
        }
        Text(I, rows[(size_t)i].label, rc.l + 22.0f, rc.t + 7.0f, 340.0f, 42.0f, 24.0f,
             i == m.settingsFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             th.textPrimary);
        const std::string value = CompactPath(rows[(size_t)i].value, 52);
        Text(I, value, rc.l + 368.0f, rc.t + 8.0f, rc.r - rc.l - 390.0f, 42.0f, 23.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, i == m.settingsFocus() ? th.accent : th.textPrimary, false, true);
    }
}

void DrawSettings(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    const Rect left = { 96.0f, 220.0f, 940.0f, 940.0f };
    const Rect right = { 960.0f, 220.0f, 1824.0f, 940.0f };
    FillRound(I, left, 8.0f, th.surface); Outline(I, left, 8.0f, th.border, 1.0f);
    FillRound(I, right, 8.0f, th.surface); Outline(I, right, 8.0f, th.border, 1.0f);
    if (m.desPage()) { DrawGameSettingsPage(I, m, th); return; }
    Text(I, "DISPLAY  /  AUDIO", 124.0f, 236.0f, 760.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    Text(I, "Demon's Souls start point: Balanced  /  30 FPS  /  VSync on", 124.0f, 264.0f, 780.0f, 22.0f, 17.0f,
         DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    Text(I, "CONTROLLER  /  STORAGE", 988.0f, 236.0f, 780.0f, 34.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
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
        Text(I, rows[(size_t)i].label, rc.l + 22.0f, rc.t + 7.0f, 340.0f, 42.0f, labelSize,
             i == m.settingsFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             rows[(size_t)i].readOnly ? th.textMuted : th.textPrimary);
        const std::string value = CompactPath(rows[(size_t)i].value, i == 14 ? 38 : 52);
        Text(I, value, rc.l + 368.0f, rc.t + 8.0f, rc.r - rc.l - 390.0f, 42.0f, valueSize,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, i == m.settingsFocus() ? th.accent : th.textPrimary, false, true);
    }
}

void DrawBrowser(D3D12Overlay::Impl& I, UiModel const& m, ThemeTokens const& th) {
    const Rect panel = { 96.0f, 220.0f, 1824.0f, 940.0f };
    FillRound(I, panel, 8.0f, th.surface); Outline(I, panel, 8.0f, th.border, 1.0f);
    Text(I, "USB & STORAGE FOLDER BROWSER", panel.l + 30.0f, panel.t + 20.0f, 1100.0f, 40.0f,
         30.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);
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
    Text(I, badge, badgeRect.l + 20.0f, badgeRect.t + 9.0f, badgeRect.r - badgeRect.l - 40.0f, 32.0f,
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
        Text(I, label, row.l + 24.0f, row.t + 8.0f, 1064.0f, 34.0f, 24.0f,
             i == m.browserFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
             e.accessible ? th.textPrimary : th.textMuted);
        if (e.accessible) {
            const bool parent = e.name == "..";
            DrawIcon(I, parent ? "xbox_b" : "xbox_a", row.r - 238.0f, row.t + 7.0f, 34.0f, 34.0f);
            Text(I, parent ? "UP" : "ENTER", row.r - 196.0f, row.t + 10.0f, 160.0f, 30.0f, 19.0f,
                 DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, true);
        } else {
            Text(I, "UNAVAILABLE", row.r - 250.0f, row.t + 9.0f, 220.0f, 32.0f,
                 19.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.danger, false, true);
        }
    }
    ScrollBar(I, panel, (int)entries.size(), visible, first, th);
    if (entries.empty())
        Text(I, "No folders found here. Use B to go up, or Y to choose this folder.", 132.0f, y0 + 18.0f,
             1500.0f, 38.0f, 24.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
    Text(I, "Any selected folder is accepted; validation is informational, not a folder-name requirement.",
         128.0f, 914.0f, 1600.0f, 28.0f, 19.0f, DWRITE_FONT_WEIGHT_NORMAL, th.textMuted);
}

void DrawLogs(D3D12Overlay::Impl& I, UiModel& m, ThemeTokens const& th) {
    /* Left: the hardware and output facts. */
    FillRound(I, kLogsLeft, 6.0f, th.surface);
    Outline(I, kLogsLeft, 6.0f, th.border, 1.0f);
    Text(I, "System", kLogsLeft.l + 28.0f, kLogsLeft.t + 20.0f, 400.0f, 40.0f, 30.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);
    float y = kLogsLeft.t + 76.0f;
    for (Row const& r : m.SystemRows()) {
        const bool path = r.text.find("Boot log") != std::string::npos;
        Text(I, r.text, kLogsLeft.l + 28.0f, y, kLogsLeft.r - kLogsLeft.l - 56.0f, 36.0f, 21.0f,
             DWRITE_FONT_WEIGHT_NORMAL, ToneColor(r.tone, th), path);
        y += 40.0f;
    }
    Text(I, "Debug Controls", kLogsLeft.l + 28.0f, 570.0f, 440.0f, 36.0f, 28.0f,
         DWRITE_FONT_WEIGHT_SEMI_BOLD, th.accent, false, false, true);
    const char* labels[4] = { "Verbose Logging", "Force Safe Mode on next boot", "Flush / Export Logs", "Hardware Dry-Run" };
    const char* values[4] = {
        m.verboseLogging() ? "ON" : "OFF",
        m.forceSafeModeNextBoot() ? "ON" : "OFF",
        "Y  EXPORT TO LocalState\\ds_boot_export.log",
        "A  DIAGNOSTIC / NO PPU DISPATCH"
    };
    for (int i = 0; i < 4; ++i) {
        const Rect rc = { kLogsLeft.l + 24.0f, 612.0f + i * 78.0f, kLogsLeft.r - 24.0f, 672.0f + i * 78.0f };
        if (m.debugColumn() == 0 && i == m.debugFocus()) {
            FillRound(I, rc, 7.0f, th.accentSoft, 0.65f);
            Outline(I, rc, 7.0f, th.focusRing, 2.0f);
        }
        Text(I, labels[i], rc.l + 22.0f, rc.t + 12.0f, 420.0f, 36.0f, 23.0f,
             m.debugColumn() == 0 && i == m.debugFocus() ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL, th.textPrimary);
        Text(I, values[i], rc.l + 445.0f, rc.t + 14.0f, rc.r - rc.l - 460.0f, 34.0f, 17.0f,
             DWRITE_FONT_WEIGHT_SEMI_BOLD, i == 2 ? th.accent : th.textMuted, i == 2, true);
    }

    /* Right: the tail of ds_boot.log, scrollable. */
    FillRound(I, kLogsPanel, 6.0f, th.surface);
    Outline(I, kLogsPanel, 6.0f, m.debugColumn() == 1 ? th.focusRing : th.border,
            m.debugColumn() == 1 ? 2.0f : 1.0f);
    Text(I, "ds_boot.log, last 40 lines", kLogsPanel.l + 28.0f, kLogsPanel.t + 22.0f, 700.0f, 36.0f,
         26.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, th.textPrimary, false, false, true);
    const auto& log = m.logTail();
    const int scroll = m.scroll(Tab::Logs);
    float ly = kLogsPanel.t + 68.0f;
    for (int i = scroll; i < (int)log.size() && i < scroll + kLogRows; i++) {
        Text(I, log[(size_t)i], kLogsPanel.l + 28.0f, ly, kLogsPanel.r - kLogsPanel.l - 64.0f, 26.0f,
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

    /* 3. DirectWrite with packaged display/body font collections. */
    hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory),
                             reinterpret_cast<IUnknown**>(I.dwrite.put()));
    trace("DWriteCreateFactory", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "DWriteCreateFactory failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }
    /* 0x8007067D is ERROR_CROSS_PARTITION_VIOLATION, not a D2D
     * wrong-state code. Avoid shared font-cache/broker fallback under Xbox's
     * AppContainer. An empty fallback is deliberately local-only; missing
     * glyphs render as missing glyphs, never as a deferred EndDraw failure. */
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
    /* 4. Brushes and gradients, created once. */
    hr = I.d2d->CreateSolidColorBrush(Col(Rgba8{ 255, 255, 255, 255 }), I.brush.put());
    trace("CreateSolidColorBrush", hr);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "CreateSolidColorBrush failed (0x%08lX)", (unsigned long)hr); error = b; Shutdown(); return false; }

    const ThemeTokens& th = Tokens();
    {
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, Col(th.accent, 0.11f) },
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
            { 0.62f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f) },
            { 1.0f,  D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.68f) },   /* edges: vignette */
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

    /* 5. The adapter name, for the System & Logs tab. Non-fatal if it fails. */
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
    /* Targets are built on the first frame, once the swap chain size is known. */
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
        /* Unknown removal/HUNG: leave driver-owned objects for process teardown.
         * Never call Flush, wait, Unmap or normal COM destructors on that path. */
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
    I.fog.Reset();
    I.vignette.Reset();
    I.d2d.Reset();
    I.d2dDevice.Reset();
    I.d2dFactory.Reset();
    I.localOnlyFallback.Reset();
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

    /* Any failed frame latches Ready=false. No wrapped-buffer recreation loop.
     * The shell owns the single recovery attempt and log export. */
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

    /* Viewport rows, so the model clamps scrolling to what is on screen. */
    m.SetViewport(Tab::Guide, kGuideRows);
    m.SetViewport(Tab::Scanner, kScannerRows);
    m.SetViewport(Tab::Logs, kLogRows);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    HRESULT hr = I.swap->GetDesc1(&sd);
    if (FAILED(hr)) { char b[128]; std::snprintf(b, sizeof b, "GetDesc1 failed (0x%08lX)", (unsigned long)hr); error = b; return false; }

    /* Build or rebuild the wrapped back buffers when the size changes. */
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

    /* Canvas to output: uniform scale, centred horizontally when the output
     * is not 16:9. */
    const float W = (float)sd.Width, H = (float)sd.Height;
    const float s = H / kCanvasH;
    const float ox = (W - kCanvasW * s) / 2.0f;
    I.d2d->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(ox, 0.0f));

    const ThemeTokens& th = Tokens();
    DrawBackdrop(I, nowMs, th);
    /* The bootstrap frame draws no text at all. FromApp memory-stream
     * collections are loaded only after its successful Present. */
    if (I.assetsLoaded) {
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
    }

    D2D1_TAG tag1 = 0, tag2 = 0;
    const HRESULT draw_hr = I.d2d->EndDraw(&tag1, &tag2);
    I.d2d->SetTarget(nullptr);
    I.d3d11on12->ReleaseWrappedResources(&res, 1);
    I.ctx11->Flush();
    // Even failed EndDraw can have submitted work. Fence it before returning,
    // so a healthy-device target recreation drains THIS frame, not frame N-1.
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

#else  /* !_WIN32: the overlay is Windows-only; the desktop build never uses it */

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
