/*
 * Image overlay for the D3D12 backend (UWP / Xbox). See rsx_ovl_image.h.
 *
 * Shape follows rsx_hud.c: its own descriptor heap, texture, root signature,
 * PSO and persistently mapped upload buffers, drawn into the frame's render
 * target while it is still RENDER_TARGET (rsx_d3d12_backend.c render_frame).
 *
 * Thread model: ps3_overlay_image may be called from any thread; it only
 * stores the picture under g_ovi_lock. rsx_ovl_image_pass runs on the render
 * thread and re-uploads only when the posted generation changed (the boss rush
 * timer posts when its text changes, about once a second at most).
 *
 * GPU safety: the texture, the staging buffer and the quad vertices are reused
 * across frames, so before any CPU write to them the pass drains the queue
 * (signal + wait on a private fence). Uploads and quad changes are rare, so the
 * drain is not on the per-frame path.
 */
#ifdef _WIN32

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include <initguid.h>   /* define the IID_* GUIDs this TU references (as rsx_hud.c does) */
#include <d3d12.h>
#include <d3dcompiler.h>
#include "rsx_ovl_image.h"

#define OVI_MAX_W 2048
#define OVI_MAX_H 512
#define OVI_PITCH_MAX (((OVI_MAX_W * 4) + 255) & ~255)   /* 8192: 256-byte row pitch */

/* ---- posted picture (any thread) ------------------------------------------ */
static SRWLOCK g_ovi_lock = SRWLOCK_INIT;
static uint8_t* g_ovi_px;          /* posted pixels, pw * ph * 4 */
static size_t g_ovi_cap;
static int g_ovi_pw, g_ovi_ph;     /* posted size; 0 = hidden */
static float g_ovi_pcx, g_ovi_pbottom, g_ovi_pheight;
static uint32_t g_ovi_pgen;        /* bumped by every post (under the lock) */

#if defined(PS3RECOMP_UWP)
/* On UWP the desktop live-draw path is stubbed out (rsx_live_draw.c), so this
 * is the only definition of ps3_overlay_image in the Xbox build. */
void ps3_overlay_image(const void* rgba, int w, int h, float cx, float bottom, float height)
{
    AcquireSRWLockExclusive(&g_ovi_lock);
    if (!rgba || w <= 0 || h <= 0 || w > OVI_MAX_W || h > OVI_MAX_H) {
        g_ovi_pw = g_ovi_ph = 0;
    } else {
        size_t need = (size_t)w * (size_t)h * 4u;
        if (need > g_ovi_cap) {
            uint8_t* np = (uint8_t*)realloc(g_ovi_px, need);
            if (np) { g_ovi_px = np; g_ovi_cap = need; }
        }
        if (need <= g_ovi_cap) {
            memcpy(g_ovi_px, rgba, need);
            g_ovi_pw = w; g_ovi_ph = h;
            g_ovi_pcx = cx; g_ovi_pbottom = bottom; g_ovi_pheight = height;
        } else {
            g_ovi_pw = g_ovi_ph = 0;
        }
    }
    g_ovi_pgen++;
    ReleaseSRWLockExclusive(&g_ovi_lock);
}
#endif /* PS3RECOMP_UWP */

/* ---- render-thread state ---------------------------------------------------- */
typedef struct {
    int init_done, failed;
    ID3D12DescriptorHeap* heap;
    ID3D12Resource* tex;           /* fixed 2048 x 512 RGBA8, the picture sits in its top-left */
    int tex_psr;                   /* 0 = still COMMON (never uploaded), 1 = PIXEL_SHADER_RESOURCE */
    ID3D12Resource* staging;       /* UPLOAD, persistently mapped */
    uint8_t* staging_ptr;
    ID3D12Resource* vb;            /* UPLOAD, 6 vertices, persistently mapped */
    float* vb_ptr;
    ID3D12RootSignature* sig;
    ID3D12PipelineState* pso;
    ID3D12Fence* fence;
    UINT64 fence_val;
    uint32_t gen;                  /* posted generation last handled */
    int have;                      /* a picture is on screen */
    int tw, th;                    /* picture size */
    float cx, bottom, height;      /* placement of the picture on screen */
    int q_valid;                   /* vb matches the fields below */
    unsigned q_w, q_h;
    float q_cx, q_bottom, q_height;
    int q_tw, q_th;
} ovi_state;

static ovi_state s_ovi;

static ID3DBlob* ovi_compile(const char* src, const char* entry, const char* target)
{
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), "rsx_ovl_image", NULL, NULL,
                            entry, target, 0, 0, &blob, &err);
    if (FAILED(hr))
        fprintf(stderr, "[OVI] D3DCompile(%s) failed 0x%08lX: %s\n", target,
                (unsigned long)hr, err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
    if (err) err->lpVtbl->Release(err);
    return FAILED(hr) ? NULL : blob;
}

static const char* ovi_vs_src =
    "struct VSIn  { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.uv = i.uv; o.col = i.col; return o; }\n";

/* Premultiplied picture: the colour is already multiplied by its alpha. */
static const char* ovi_ps_src =
    "Texture2D itex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "float4 main(PSIn i) : SV_Target { return itex.Sample(smp, i.uv) * i.col; }\n";

static int ovi_init(ID3D12Device* dev)
{
    HRESULT hr;

    /* Shader-visible SRV heap: the picture texture in slot 0. */
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
        hd.NumDescriptors = 1;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                               (void**)&s_ovi.heap);
        if (FAILED(hr)) { fprintf(stderr, "[OVI] heap fail 0x%08lX\n", (unsigned long)hr); return -1; }
    }

    /* Picture texture, default heap, starts COMMON (first upload moves it). */
    {
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = OVI_MAX_W; rd.Height = OVI_MAX_H;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                  D3D12_RESOURCE_STATE_COMMON, NULL,
                                                  &IID_ID3D12Resource, (void**)&s_ovi.tex);
        if (FAILED(hr)) { fprintf(stderr, "[OVI] texture fail 0x%08lX\n", (unsigned long)hr); return -1; }

        D3D12_CPU_DESCRIPTOR_HANDLE h = {0};
        s_ovi.heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_ovi.heap, &h);
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev->lpVtbl->CreateShaderResourceView(dev, s_ovi.tex, &sd, h);
    }

    /* Staging buffer for one full-size picture (pitch-aligned rows), mapped once. */
    {
        D3D12_HEAP_PROPERTIES up = {0};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (UINT64)OVI_PITCH_MAX * OVI_MAX_H;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->lpVtbl->CreateCommittedResource(dev, &up, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                  &IID_ID3D12Resource, (void**)&s_ovi.staging);
        if (FAILED(hr)) { fprintf(stderr, "[OVI] staging fail 0x%08lX\n", (unsigned long)hr); return -1; }
        D3D12_RANGE no_read = {0, 0};
        hr = s_ovi.staging->lpVtbl->Map(s_ovi.staging, 0, &no_read, (void**)&s_ovi.staging_ptr);
        if (FAILED(hr) || !s_ovi.staging_ptr) { fprintf(stderr, "[OVI] staging map fail\n"); return -1; }
    }

    /* Quad vertices: x, y, u, v, r, g, b, a (32 bytes), six of them. */
    {
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 6 * 32;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                  D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                                                  &IID_ID3D12Resource, (void**)&s_ovi.vb);
        if (FAILED(hr)) { fprintf(stderr, "[OVI] vb fail 0x%08lX\n", (unsigned long)hr); return -1; }
        D3D12_RANGE rr = {0, 0};
        s_ovi.vb->lpVtbl->Map(s_ovi.vb, 0, &rr, (void**)&s_ovi.vb_ptr);
        if (!s_ovi.vb_ptr) { fprintf(stderr, "[OVI] vb map fail\n"); return -1; }
    }

    /* Private fence for the drain. */
    hr = dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                  (void**)&s_ovi.fence);
    if (FAILED(hr)) { fprintf(stderr, "[OVI] fence fail 0x%08lX\n", (unsigned long)hr); return -1; }

    /* Root signature: one SRV table (t0) and one static sampler (s0, linear, clamp). */
    {
        D3D12_DESCRIPTOR_RANGE rg = {0};
        rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rg.NumDescriptors = 1;
        rg.BaseShaderRegister = 0;
        rg.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_STATIC_SAMPLER_DESC ss = {0};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.ShaderRegister = 0;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_PARAMETER rp = {0};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp.DescriptorTable.NumDescriptorRanges = 1;
        rp.DescriptorTable.pDescriptorRanges = &rg;
        rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rd = {0};
        rd.NumParameters = 1; rd.pParameters = &rp;
        rd.NumStaticSamplers = 1; rd.pStaticSamplers = &ss;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr))
            hr = dev->lpVtbl->CreateRootSignature(dev, 0,
                sig->lpVtbl->GetBufferPointer(sig),
                sig->lpVtbl->GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void**)&s_ovi.sig);
        else if (err)
            fprintf(stderr, "[OVI] root sig serialize 0x%08lX: %s\n", (unsigned long)hr,
                    (const char*)err->lpVtbl->GetBufferPointer(err));
        if (sig) sig->lpVtbl->Release(sig);
        if (err) err->lpVtbl->Release(err);
        if (FAILED(hr)) { fprintf(stderr, "[OVI] root sig fail 0x%08lX\n", (unsigned long)hr); return -1; }
    }

    /* PSO: premultiplied alpha blend into the swapchain's RGBA8 format, no depth, no cull. */
    {
        ID3DBlob* vs = ovi_compile(ovi_vs_src, "main", "vs_5_0");
        ID3DBlob* ps = ovi_compile(ovi_ps_src, "main", "ps_5_0");
        if (!vs || !ps) {
            if (vs) vs->lpVtbl->Release(vs);
            if (ps) ps->lpVtbl->Release(ps);
            return -1;
        }

        D3D12_INPUT_ELEMENT_DESC il[3] = {0};
        il[0].SemanticName = "POSITION"; il[0].SemanticIndex = 0;
        il[0].Format = DXGI_FORMAT_R32G32_FLOAT; il[0].InputSlot = 0;
        il[0].AlignedByteOffset = 0; il[0].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[1].SemanticName = "TEXCOORD"; il[1].SemanticIndex = 0;
        il[1].Format = DXGI_FORMAT_R32G32_FLOAT; il[1].InputSlot = 0;
        il[1].AlignedByteOffset = 8; il[1].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[2].SemanticName = "COLOR"; il[2].SemanticIndex = 0;
        il[2].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; il[2].InputSlot = 0;
        il[2].AlignedByteOffset = 16; il[2].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
        pd.pRootSignature = s_ovi.sig;
        pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
        pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
        pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
        pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
        pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
        pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;          /* premultiplied */
        pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
        pd.BlendState.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
        pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        pd.BlendState.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.StencilEnable = FALSE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        pd.InputLayout.NumElements = 3;
        pd.InputLayout.pInputElementDescs = il;

        HRESULT h2 = dev->lpVtbl->CreateGraphicsPipelineState(
            dev, &pd, &IID_ID3D12PipelineState, (void**)&s_ovi.pso);
        vs->lpVtbl->Release(vs);
        ps->lpVtbl->Release(ps);
        if (FAILED(h2)) { fprintf(stderr, "[OVI] PSO fail 0x%08lX\n", (unsigned long)h2); return -1; }
    }

    fprintf(stderr, "[OVI] initialized (%dx%d texture)\n", OVI_MAX_W, OVI_MAX_H);
    return 0;
}

/* Wait until the queue has finished everything submitted so far. Called before
 * any CPU write to memory the GPU may still read. The command list being
 * recorded is not submitted yet, so this cannot wait on itself. */
static int ovi_drain(ID3D12CommandQueue* q)
{
    s_ovi.fence_val++;
    q->lpVtbl->Signal(q, s_ovi.fence, s_ovi.fence_val);
    for (int spins = 0;
         s_ovi.fence->lpVtbl->GetCompletedValue(s_ovi.fence) < s_ovi.fence_val; spins++) {
        if (spins >= 5000) {
            fprintf(stderr, "[OVI] GPU drain timed out; picture skipped\n");
            return -1;
        }
        Sleep(1);
    }
    return 0;
}

/* Copy the posted picture into the texture (lock held). Returns 0 on success. */
static int ovi_upload(ID3D12CommandQueue* q, ID3D12GraphicsCommandList* cl,
                      const uint8_t* px, int w, int h)
{
    if (ovi_drain(q) != 0) return -1;

    const unsigned pitch = (unsigned)((w * 4 + 255) & ~255);
    for (int y = 0; y < h; y++)
        memcpy(s_ovi.staging_ptr + (size_t)y * pitch, px + (size_t)y * w * 4u, (size_t)w * 4u);

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = s_ovi.tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = s_ovi.tex_psr ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
                                             : D3D12_RESOURCE_STATE_COMMON;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = s_ovi.tex;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    src.pResource = s_ovi.staging;
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = 0;
    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    src.PlacedFootprint.Footprint.Width = (UINT)w;
    src.PlacedFootprint.Footprint.Height = (UINT)h;
    src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    cl->lpVtbl->CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);

    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
    s_ovi.tex_psr = 1;
    return 0;
}

/* Build the two triangles for the current placement (after a drain). */
static void ovi_build_quad(unsigned W, unsigned H)
{
    const float dh = s_ovi.height * (float)H;
    const float dw = dh * (float)s_ovi.tw / (float)s_ovi.th;
    const float cxp = s_ovi.cx * (float)W, bp = s_ovi.bottom * (float)H;
    const float l = cxp - dw * 0.5f, r = cxp + dw * 0.5f;
    const float t = bp - dh, bo = bp;
    const float x0 = l / (float)W * 2.0f - 1.0f, x1 = r / (float)W * 2.0f - 1.0f;
    const float y0 = 1.0f - t / (float)H * 2.0f, y1 = 1.0f - bo / (float)H * 2.0f;
    const float u1 = (float)s_ovi.tw / (float)OVI_MAX_W;
    const float v1 = (float)s_ovi.th / (float)OVI_MAX_H;

    /* A(x0,y0) B(x1,y0) C(x0,y1) D(x1,y1); triangles ABC, BDC. Colour white. */
    const float v[6][8] = {
        { x0, y0, 0.0f, 0.0f, 1, 1, 1, 1 },
        { x1, y0, u1,   0.0f, 1, 1, 1, 1 },
        { x0, y1, 0.0f, v1,   1, 1, 1, 1 },
        { x1, y0, u1,   0.0f, 1, 1, 1, 1 },
        { x1, y1, u1,   v1,   1, 1, 1, 1 },
        { x0, y1, 0.0f, v1,   1, 1, 1, 1 },
    };
    memcpy(s_ovi.vb_ptr, v, sizeof v);
}

void rsx_ovl_image_pass(ID3D12Device* dev, ID3D12CommandQueue* q,
                        ID3D12GraphicsCommandList* cl,
                        D3D12_CPU_DESCRIPTOR_HANDLE rtv, unsigned w, unsigned h)
{
    if (!dev || !q || !cl || !w || !h) return;

    AcquireSRWLockExclusive(&g_ovi_lock);

    if (!s_ovi.init_done) {
        if (s_ovi.failed) goto out;
        if (!g_ovi_pgen) goto out;   /* lazy: no overlay posted yet, so no 8 MB of upload buffers */
        if (ovi_init(dev) != 0) { s_ovi.failed = 1; goto out; }
        s_ovi.init_done = 1;
    }

    /* A new post (or a hide): upload it, or stop showing the old one. */
    if (g_ovi_pgen != s_ovi.gen) {
        s_ovi.gen = g_ovi_pgen;
        if (g_ovi_pw > 0 && g_ovi_ph > 0) {
            if (ovi_upload(q, cl, g_ovi_px, g_ovi_pw, g_ovi_ph) == 0) {
                s_ovi.tw = g_ovi_pw; s_ovi.th = g_ovi_ph;
                s_ovi.cx = g_ovi_pcx; s_ovi.bottom = g_ovi_pbottom; s_ovi.height = g_ovi_pheight;
                s_ovi.have = 1;
                s_ovi.q_valid = 0;
                {   static int logged = 0;
                    if (logged < 20) { logged++;
                        fprintf(stderr, "[OVI] picture %dx%d uploaded\n", s_ovi.tw, s_ovi.th); } }
            } else {
                s_ovi.have = 0;
            }
        } else {
            s_ovi.have = 0;
        }
    }
    if (!s_ovi.have || !s_ovi.tex_psr) goto out;

    /* The vertices depend on the window size and the placement: rebuild on change. */
    if (!s_ovi.q_valid || s_ovi.q_w != w || s_ovi.q_h != h ||
        s_ovi.q_cx != s_ovi.cx || s_ovi.q_bottom != s_ovi.bottom ||
        s_ovi.q_height != s_ovi.height || s_ovi.q_tw != s_ovi.tw || s_ovi.q_th != s_ovi.th) {
        if (ovi_drain(q) != 0) goto out;
        ovi_build_quad(w, h);
        s_ovi.q_valid = 1;
        s_ovi.q_w = w; s_ovi.q_h = h;
        s_ovi.q_cx = s_ovi.cx; s_ovi.q_bottom = s_ovi.bottom; s_ovi.q_height = s_ovi.height;
        s_ovi.q_tw = s_ovi.tw; s_ovi.q_th = s_ovi.th;
    }

    /* Bind and draw. The command list is open and the target is RENDER_TARGET. */
    {
        D3D12_VIEWPORT vp = {0};
        vp.Width = (float)w; vp.Height = (float)h; vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        D3D12_RECT sc = {0, 0, (LONG)w, (LONG)h};
        cl->lpVtbl->RSSetViewports(cl, 1, &vp);
        cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
        cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
        cl->lpVtbl->SetPipelineState(cl, s_ovi.pso);
        ID3D12DescriptorHeap* heaps[1] = { s_ovi.heap };
        cl->lpVtbl->SetDescriptorHeaps(cl, 1, heaps);
        cl->lpVtbl->SetGraphicsRootSignature(cl, s_ovi.sig);
        D3D12_GPU_DESCRIPTOR_HANDLE gh = {0};
        s_ovi.heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_ovi.heap, &gh);
        cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, gh);
        cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        D3D12_VERTEX_BUFFER_VIEW vbv = {0};
        vbv.BufferLocation = s_ovi.vb->lpVtbl->GetGPUVirtualAddress(s_ovi.vb);
        vbv.SizeInBytes = 6 * 32;
        vbv.StrideInBytes = 32;
        cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
        cl->lpVtbl->DrawInstanced(cl, 6, 1, 0, 0);
    }

out:
    ReleaseSRWLockExclusive(&g_ovi_lock);
}

#endif /* _WIN32 */
