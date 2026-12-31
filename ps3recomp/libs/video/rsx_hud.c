/* In-game performance HUD: fps / PSO misses / guest% drawn straight into the
 * frame's render target at present time. rsx_d3d12_backend.c calls
 * rsx_hud_pass() after guest_fb_present()/composite_present(), while the
 * target is still in RENDER_TARGET state and before the end-of-frame
 * PRESENT barrier.
 *
 * Own device objects (heap, root signature, PSO, atlas, vertex buffer),
 * created lazily on the first pass with the device the backend passes in --
 * the backend's s_d3d is file-static, so nothing is reached from here.
 * A failed init disables the HUD permanently instead of retrying every
 * frame. Text is baked into rsx_hud_font.h by tools/gen_hud_font.c from
 * SourceSans3-VF.ttf: no TTF loading, no packaging, no runtime IO.
 *
 * Env: HUD=0 disables (default on -- user ask: "show performance on screen"). */
#ifdef _WIN32 /* whole file: D3D12-only, like rsx_d3d12_backend.c (host builds
               * compile an empty TU -- the Linux smoke job globs every
               * libs/video C file) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <initguid.h>   /* define the IID_* GUIDs this TU references (as the
                         * backend does at rsx_d3d12_backend.c:41) */
#include <d3d12.h>
#include <d3dcompiler.h>
#include "rsx_hud.h"
#include "rsx_hud_font.h"
#include "rsx_menu.h"   /* L3+R3 overlay state (owned by cellPad.c) */
#include "des_live_visuals.h"   /* Round 75: the Display page sets the HUD mode live */

#define HUD_MAX_VERTS 1536                 /* 6 verts/quad: glass slabs + glyphs */
/* Round 44: triple-buffered vertex slots. A pass writes slot N while the GPU may still read slot N-1 or N-2;
 * the slot is reused 3 passes later, after the frame that used it has retired (NBANK=3). */
#define HUD_VB_SLOTS 3
#define HUD_LINE_H    26.0f                /* baked glyph height + padding       */
#define HUD_X0        36.0f                /* TV-friendly inset from corner      */
#define HUD_Y0        28.0f

rsx_hud_stats g_rsx_hud = {0};

static struct {
    int init_done, failed;
    ID3D12DescriptorHeap*        heap;     /* 2 SRV slots, only slot 0 used   */
    ID3D12RootSignature*         sig;
    ID3D12PipelineState*         pso;
    ID3D12Resource*              atlas;    /* DEFAULT, R8_UNORM glyph coverage */
    ID3D12Resource*              vb;       /* UPLOAD, persistently mapped     */
    void*                        vb_ptr;
    UINT                         vb_slot;  /* advanced once per rsx_hud_pass() */
    UINT                         srv_inc;
} hud;

static ID3DBlob* hud_compile(const char* src, const char* entry, const char* target)
{
    ID3DBlob* blob = NULL; ID3DBlob* err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), "rsx_hud", NULL, NULL,
                            entry, target, 0, 0, &blob, &err);
    if (FAILED(hr))
        fprintf(stderr, "[HUD] D3DCompile(%s) failed 0x%08lX: %s\n", target,
                hr, err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "?");
    if (err) err->lpVtbl->Release(err);
    return FAILED(hr) ? NULL : blob;
}

/* Language-less shader bodies: the HUD draws pixel-space quads (the CPU
 * converts to NDC when it builds the vertices), so there is no constant
 * buffer and no transform at all. */
static const char* hud_vs_src =
    "struct VSIn  { float2 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "VSOut main(VSIn i) { VSOut o; o.pos = float4(i.pos, 0.0, 1.0); o.uv = i.uv; o.col = i.col; return o; }\n";

static const char* hud_ps_src =
    "Texture2D ftex : register(t0);\n"
    "SamplerState smp : register(s0);\n"
    "struct PSIn { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n"
    "float4 main(PSIn i) : SV_Target { float a = ftex.Sample(smp, i.uv).r; return float4(i.col.rgb, i.col.a * a); }\n";

static int hud_init(ID3D12Device* dev)
{
    HRESULT hr;

    /* Shader-visible SRV heap: the font atlas in slot 0. */
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.NumDescriptors = 2;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = dev->lpVtbl->CreateDescriptorHeap(dev, &hd, &IID_ID3D12DescriptorHeap,
                                           (void**)&hud.heap);
    if (FAILED(hr)) { fprintf(stderr, "[HUD] heap fail 0x%08lX\n", hr); return -1; }
    hud.srv_inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(
        dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    /* Font atlas: baked coverage, R8_UNORM (one byte per pixel). */
    {
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = RSX_HUD_ATLAS_W; rd.Height = RSX_HUD_ATLAS_H;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_NONE;
        hr = dev->lpVtbl->CreateCommittedResource(
            dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&hud.atlas);
        if (FAILED(hr)) { fprintf(stderr, "[HUD] atlas fail 0x%08lX\n", hr); return -1; }

        /* Upload through a staging buffer in one copy. */
        D3D12_HEAP_PROPERTIES up = {0};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (UINT64)RSX_HUD_ATLAS_W * RSX_HUD_ATLAS_H;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* staging = NULL;
        hr = dev->lpVtbl->CreateCommittedResource(
            dev, &up, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&staging);
        if (FAILED(hr)) { fprintf(stderr, "[HUD] staging fail 0x%08lX\n", hr); return -1; }
        void* p = NULL;
        D3D12_RANGE no_read = {0, 0};
        staging->lpVtbl->Map(staging, 0, &no_read, &p);
        memcpy(p, rsx_hud_atlas, sizeof rsx_hud_atlas);
        staging->lpVtbl->Unmap(staging, 0, NULL);

        /* A tiny command list for the upload + transition, executed and
         * waited on synchronously during init (once per run). */
        ID3D12CommandQueue* q = NULL;
        D3D12_COMMAND_QUEUE_DESC qd = {0};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = dev->lpVtbl->CreateCommandQueue(dev, &qd, &IID_ID3D12CommandQueue,
                                             (void**)&q);
        ID3D12CommandAllocator* alloc = NULL;
        dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            &IID_ID3D12CommandAllocator,
                                            (void**)&alloc);
        ID3D12GraphicsCommandList* cl = NULL;
        dev->lpVtbl->CreateCommandList(dev, 0 /* node mask */,
                                       D3D12_COMMAND_LIST_TYPE_DIRECT,
                                       alloc, NULL,
                                       &IID_ID3D12GraphicsCommandList, (void**)&cl);
        if (!q || !alloc || !cl) { fprintf(stderr, "[HUD] cmd objects fail\n"); return -1; }

        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = hud.atlas;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        src.pResource = staging;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = 0;
        src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8_UNORM;
        src.PlacedFootprint.Footprint.Width = RSX_HUD_ATLAS_W;
        src.PlacedFootprint.Footprint.Height = RSX_HUD_ATLAS_H;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch = RSX_HUD_ATLAS_W;
        cl->lpVtbl->CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);

        D3D12_RESOURCE_BARRIER bar = {0};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Transition.pResource = hud.atlas;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cl->lpVtbl->ResourceBarrier(cl, 1, &bar);
        cl->lpVtbl->Close(cl);
        { ID3D12CommandList* lists[1]; lists[0] = (ID3D12CommandList*)cl;
          q->lpVtbl->ExecuteCommandLists(q, 1, lists); }
        /* Wait for completion by polling the fence (no event handle: keeps
         * the UWP API surface to Sleep, which every UWP build allows). */
        {
            ID3D12Fence* fence = NULL;
            dev->lpVtbl->CreateFence(dev, 0, D3D12_FENCE_FLAG_NONE,
                                     &IID_ID3D12Fence, (void**)&fence);
            if (fence) {
                q->lpVtbl->Signal(q, fence, 1);
                for (int spins = 0;
                     fence->lpVtbl->GetCompletedValue(fence) < 1 && spins < 5000;
                     spins++)
                    Sleep(1);
                fence->lpVtbl->Release(fence);
            }
        }
        cl->lpVtbl->Release(cl);
        alloc->lpVtbl->Release(alloc);
        q->lpVtbl->Release(q);
        staging->lpVtbl->Release(staging);
    }

    /* SRV for the atlas into slot 0. */
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = {0};
        hud.heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(hud.heap, &h);
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {0};
        sd.Format = DXGI_FORMAT_R8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        dev->lpVtbl->CreateShaderResourceView(dev, hud.atlas, &sd, h);
    }

    /* Root signature: one SRV table (t0) + one static sampler (s0, linear,
     * clamp -- the atlas is baked with coverage in .r). */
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
                &IID_ID3D12RootSignature, (void**)&hud.sig);
        else if (err)
            fprintf(stderr, "[HUD] root sig serialize 0x%08lX: %s\n", hr,
                    (const char*)err->lpVtbl->GetBufferPointer(err));
        if (sig) sig->lpVtbl->Release(sig);
        if (err) err->lpVtbl->Release(err);
        if (FAILED(hr)) { fprintf(stderr, "[HUD] root sig fail 0x%08lX\n", hr); return -1; }
    }

    /* PSO: alpha-blended quads into the swapchain's RGBA8 format (sc_desc
     * Format at rsx_d3d12_backend.c:957), no depth, no cull. */
    {
        ID3DBlob* vs = hud_compile(hud_vs_src, "main", "vs_5_0");
        ID3DBlob* ps = hud_compile(hud_ps_src, "main", "ps_5_0");
        if (!vs || !ps) { if (vs) vs->lpVtbl->Release(vs);
                          if (ps) ps->lpVtbl->Release(ps); return -1; }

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
        pd.pRootSignature = hud.sig;
        pd.VS.pShaderBytecode = vs->lpVtbl->GetBufferPointer(vs);
        pd.VS.BytecodeLength = vs->lpVtbl->GetBufferSize(vs);
        pd.PS.pShaderBytecode = ps->lpVtbl->GetBufferPointer(ps);
        pd.PS.BytecodeLength = ps->lpVtbl->GetBufferSize(ps);
        pd.BlendState.AlphaToCoverageEnable = FALSE;
        pd.BlendState.IndependentBlendEnable = FALSE;
        pd.BlendState.RenderTarget[0].BlendEnable = TRUE;
        pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_SRC_ALPHA;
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
        /* D3D12 has no ScissorEnable (D3D11-only): scissors are always
         * active once RSSetScissorRects is called. */
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.StencilEnable = FALSE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        pd.InputLayout.NumElements = 3;
        pd.InputLayout.pInputElementDescs = il;

        HRESULT h2 = dev->lpVtbl->CreateGraphicsPipelineState(
            dev, &pd, &IID_ID3D12PipelineState, (void**)&hud.pso);
        vs->lpVtbl->Release(vs); ps->lpVtbl->Release(ps);
        if (FAILED(h2)) { fprintf(stderr, "[HUD] PSO fail 0x%08lX\n", h2); return -1; }
    }

    /* Persistent vertex buffer (UPLOAD, mapped once). */
    {
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (UINT64)HUD_MAX_VERTS * 32 * HUD_VB_SLOTS;
        bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->lpVtbl->CreateCommittedResource(
            dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&hud.vb);
        if (FAILED(hr)) { fprintf(stderr, "[HUD] vb fail 0x%08lX\n", hr); return -1; }
        D3D12_RANGE rr = {0, 0};
        hud.vb->lpVtbl->Map(hud.vb, 0, &rr, &hud.vb_ptr);
    }

    fprintf(stderr, "[HUD] initialized (%dx%d atlas)\n",
            RSX_HUD_ATLAS_W, RSX_HUD_ATLAS_H);
    return 0;
}

typedef struct { float x, y, u, v, r, g, b, a; } hud_vert;

static int hud_push(hud_vert* out, int n, float x0, float y0, float x1, float y1,
                    float u0, float v0, float u1, float v1,
                    float r, float g, float b, float a,
                    float w, float h)
{
    if (n + 6 > HUD_MAX_VERTS) return n;
    /* Pixel coords -> NDC here so the shaders stay transform-free. */
    float X0 = x0 / w * 2.0f - 1.0f, X1 = x1 / w * 2.0f - 1.0f;
    float Y0 = 1.0f - y0 / h * 2.0f, Y1 = 1.0f - y1 / h * 2.0f;
    hud_vert q[6] = {
        {X0, Y0, u0, v0, r, g, b, a}, {X1, Y0, u1, v0, r, g, b, a},
        {X1, Y1, u1, v1, r, g, b, a}, {X0, Y0, u0, v0, r, g, b, a},
        {X1, Y1, u1, v1, r, g, b, a}, {X0, Y1, u0, v1, r, g, b, a},
    };
    memcpy(out + n, q, sizeof q);
    return n + 6;
}

static float hud_measure(const char* s)
{
    float cx = 0.0f;
    for (const char* p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < RSX_HUD_GLYPH_FIRST || c >= RSX_HUD_GLYPH_FIRST + RSX_HUD_GLYPH_COUNT)
            continue;
        cx += rsx_hud_glyphs[c - RSX_HUD_GLYPH_FIRST].xadvance;
    }
    return cx;
}

/* Draws a Liquid Glass slab (smoked obsidian fill + upper sheen + top specular crest + hairline rim + left gold accent bar). */
static int hud_glass_slab(hud_vert* v, int n, float x0, float y0, float x1, float y1,
                          float w, float h, int gold_bar)
{
    /* Ambient drop shadow */
    n = hud_push(v, n, x0 + 2.0f, y0 + 4.0f, x1 + 2.0f, y1 + 5.0f,
                 0, 0, 0, 0, 0.02f, 0.03f, 0.05f, 0.42f, w, h);
    /* Smoked obsidian glass body (#101319) */
    n = hud_push(v, n, x0, y0, x1, y1,
                 0, 0, 0, 0, 0.063f, 0.075f, 0.098f, 0.78f, w, h);
    /* Upper-third glass reflection sheen */
    n = hud_push(v, n, x0 + 1.0f, y0 + 1.0f, x1 - 1.0f, y0 + (y1 - y0) * 0.36f,
                 0, 0, 0, 0, 1.0f, 0.98f, 0.94f, 0.055f, w, h);
    /* Top specular ivory crest + outer glass hairlines */
    n = hud_push(v, n, x0, y0, x1, y0 + 1.5f,
                 0, 0, 0, 0, 1.0f, 0.97f, 0.90f, 0.30f, w, h);
    n = hud_push(v, n, x0, y1 - 1.0f, x1, y1,
                 0, 0, 0, 0, 0.23f, 0.25f, 0.29f, 0.55f, w, h);
    n = hud_push(v, n, x0, y0 + 1.5f, x0 + 1.0f, y1 - 1.0f,
                 0, 0, 0, 0, 0.55f, 0.60f, 0.68f, 0.22f, w, h);
    n = hud_push(v, n, x1 - 1.0f, y0 + 1.5f, x1, y1 - 1.0f,
                 0, 0, 0, 0, 0.23f, 0.25f, 0.29f, 0.45f, w, h);
    /* Antique Boletaria gold left accent spine (#D4A44A) */
    if (gold_bar) {
        n = hud_push(v, n, x0, y0, x0 + 3.0f, y1,
                     0, 0, 0, 0, 0.831f, 0.643f, 0.290f, 0.95f, w, h);
    }
    return n;
}

/* Draws text glyphs in custom RGBA without individual dark line boxes. */
static int hud_text(hud_vert* v, int n, const char* s, float x, float y,
                    float r, float g_col, float b, float a, float w, float h)
{
    float cx = x;
    for (const char* p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < RSX_HUD_GLYPH_FIRST || c >= RSX_HUD_GLYPH_FIRST + RSX_HUD_GLYPH_COUNT)
            continue;
        const rsx_hud_glyph* g = &rsx_hud_glyphs[c - RSX_HUD_GLYPH_FIRST];
        float gx0 = cx + g->xoff, gy0 = y + g->yoff;
        float gx1 = gx0 + (g->x1 - g->x0), gy1 = gy0 + (g->y1 - g->y0);
        float u0 = g->x0 / RSX_HUD_ATLAS_W, v0 = g->y0 / RSX_HUD_ATLAS_H;
        float u1 = g->x1 / RSX_HUD_ATLAS_W, v1 = g->y1 / RSX_HUD_ATLAS_H;
        if (gx1 > gx0 && gy1 > gy0)
            n = hud_push(v, n, gx0, gy0, gx1, gy1, u0, v0, u1, v1,
                         r, g_col, b, a, w, h);
        cx += g->xadvance;
    }
    return n;
}

void rsx_hud_pass(ID3D12Device* dev, ID3D12GraphicsCommandList* cl,
                  D3D12_CPU_DESCRIPTOR_HANDLE rtv, unsigned w, unsigned h)
{
    if (!dev || !cl || !w || !h) return;
    if (!hud.init_done) {
        if (hud.failed) return;
        if (hud_init(dev) != 0) { hud.failed = 1; return; }
        hud.init_done = 1;
    }
    if (!hud.vb_ptr) return;

    hud.vb_slot = (hud.vb_slot + 1) % HUD_VB_SLOTS;
    const UINT vb_off = hud.vb_slot * HUD_MAX_VERTS * (UINT)sizeof(hud_vert);
    hud_vert* v = (hud_vert*)((char*)hud.vb_ptr + vb_off);
    int n = 0;
    char l0[64], l1[64], l2[64], l3[64];
    if (g_rsx_hud.fps > 0.0)
        snprintf(l0, sizeof l0, "FPS  %.1f   (%.1f ms)", g_rsx_hud.fps,
                 1000.0 / g_rsx_hud.fps);
    else
        snprintf(l0, sizeof l0, "FPS  --.-");

    /* HUD mode: 0 = stats hidden (only L3+R3 quick menu if open), 1 = FPS pill, 2 (default) = full slab.
     * Round 75: the live value (the L3+Select Display page) once the launch has set it, read on every pass, so a
     * change shows on the next frame. Before that, the des.ini DES_HUD rule, as before. */
    static int hud_env = -1;
    DesLiveVisuals lv;
    int hud_mode;
    if (des_live_visuals_get(&lv, NULL)) {
        hud_mode = lv.hud;
    } else {
        if (hud_env < 0) {
            const char* e = getenv("DES_HUD");
            if (e && *e == '0') hud_env = 0;
            else if (e && *e == '1') hud_env = 1;
            else hud_env = 2;
        }
        hud_mode = hud_env;
    }
    if (hud_mode == 0 && !g_rsx_menu.open) return;

    /* Baseline offset inside each HUD_LINE_H row (yoff in rsx_hud_font.h is negative from baseline). */
    const float base_off = 19.0f;

    if (hud_mode == 1) {
        const float lw = hud_measure(l0);
        const float padX = 14.0f, padY = 8.0f;
        n = hud_glass_slab(v, n, HUD_X0 - padX, HUD_Y0 - padY,
                           HUD_X0 + lw + padX, HUD_Y0 + HUD_LINE_H + 2.0f,
                           (float)w, (float)h, 1);
        n = hud_text(v, n, l0, HUD_X0, HUD_Y0 + base_off,
                     0.949f, 0.937f, 0.914f, 1.0f, (float)w, (float)h);
    } else if (hud_mode >= 2) {
        snprintf(l1, sizeof l1, "CPU %.0f%%   PSO %.2fs   Miss %d   FP %d",
                 g_rsx_hud.guest_pct, g_rsx_hud.pso_s, g_rsx_hud.miss,
                 g_rsx_hud.fp_n);
        snprintf(l2, sizeof l2, "Tex %d (%.2fs)   Draws %d   Vtx %.0fk",
                 g_rsx_hud.ntex, g_rsx_hud.tex_s, g_rsx_hud.pso_calls,
                 g_rsx_hud.nverts / 1000.0);
        snprintf(l3, sizeof l3, "GPU %.2fs   %ux%u", g_rsx_hud.rf_s, w, h);

        float max_w = hud_measure(l0);
        float w1 = hud_measure(l1), w2 = hud_measure(l2), w3 = hud_measure(l3);
        if (w1 > max_w) max_w = w1;
        if (w2 > max_w) max_w = w2;
        if (w3 > max_w) max_w = w3;

        const float padX = 16.0f, padY = 10.0f;
        const float slabB = HUD_Y0 + 4.0f * HUD_LINE_H + 6.0f;
        n = hud_glass_slab(v, n, HUD_X0 - padX, HUD_Y0 - padY,
                           HUD_X0 + max_w + padX, slabB,
                           (float)w, (float)h, 1);
        /* FPS headline in antique gold (#D4A44A), telemetry lines in warm bone / muted */
        n = hud_text(v, n, l0, HUD_X0, HUD_Y0 + base_off,
                     0.831f, 0.643f, 0.290f, 1.0f, (float)w, (float)h);
        n = hud_text(v, n, l1, HUD_X0, HUD_Y0 + HUD_LINE_H + base_off,
                     0.949f, 0.937f, 0.914f, 0.95f, (float)w, (float)h);
        n = hud_text(v, n, l2, HUD_X0, HUD_Y0 + 2.0f * HUD_LINE_H + base_off,
                     0.949f, 0.937f, 0.914f, 0.95f, (float)w, (float)h);
        n = hud_text(v, n, l3, HUD_X0, HUD_Y0 + 3.0f * HUD_LINE_H + base_off,
                     0.706f, 0.690f, 0.659f, 0.95f, (float)w, (float)h);
    }

    /* L3+R3 Quick Menu: rendered in its own floating Liquid Glass card (works in OFF, FPS-only, and Full HUD!). */
    if (g_rsx_menu.open) {
        char m0[64], m1[80], m2[48];
        snprintf(m0, sizeof m0, "QUICK MENU   (L3 + R3)");
        snprintf(m1, sizeof m1, "Return to Launcher on Next Boot%s",
                 g_rsx_menu.off_done ? "  [SAVED]" : "");
        snprintf(m2, sizeof m2, "Resume Game");

        float mw = hud_measure(m0);
        float mw1 = hud_measure(m1) + 18.0f, mw2 = hud_measure(m2) + 18.0f;
        if (mw1 > mw) mw = mw1;
        if (mw2 > mw) mw = mw2;

        const float my0 = hud_mode == 0 ? HUD_Y0
                        : (hud_mode == 1 ? (HUD_Y0 + HUD_LINE_H + 18.0f) : (HUD_Y0 + 4.0f * HUD_LINE_H + 22.0f));
        const float padX = 16.0f;
        const float cardL = HUD_X0 - padX, cardR = HUD_X0 + mw + padX;
        const float cardB = my0 + 3.0f * HUD_LINE_H + 16.0f;

        n = hud_glass_slab(v, n, cardL, my0 - 10.0f, cardR, cardB, (float)w, (float)h, 1);
        n = hud_text(v, n, m0, HUD_X0, my0 + base_off,
                     0.831f, 0.643f, 0.290f, 1.0f, (float)w, (float)h);

        /* Highlight capsule behind focused quick-menu action */
        const float selY = my0 + (g_rsx_menu.sel == 0 ? 1.0f : 2.0f) * HUD_LINE_H + 2.0f;
        n = hud_push(v, n, HUD_X0 - 8.0f, selY, cardR - 8.0f, selY + HUD_LINE_H,
                     0, 0, 0, 0, 0.227f, 0.188f, 0.125f, 0.85f, (float)w, (float)h);
        n = hud_push(v, n, HUD_X0 - 8.0f, selY, HUD_X0 - 5.0f, selY + HUD_LINE_H,
                     0, 0, 0, 0, 0.831f, 0.643f, 0.290f, 1.0f, (float)w, (float)h);

        n = hud_text(v, n, m1, HUD_X0 + 4.0f, my0 + HUD_LINE_H + base_off,
                     g_rsx_menu.sel == 0 ? 0.98f : 0.72f,
                     g_rsx_menu.sel == 0 ? 0.96f : 0.70f,
                     g_rsx_menu.sel == 0 ? 0.92f : 0.67f, 1.0f, (float)w, (float)h);
        n = hud_text(v, n, m2, HUD_X0 + 4.0f, my0 + 2.0f * HUD_LINE_H + base_off,
                     g_rsx_menu.sel == 1 ? 0.98f : 0.72f,
                     g_rsx_menu.sel == 1 ? 0.96f : 0.70f,
                     g_rsx_menu.sel == 1 ? 0.92f : 0.67f, 1.0f, (float)w, (float)h);
    }
    if (n <= 0) return;
    /* The vertex buffer stays persistently mapped (UPLOAD heap): the GPU
     * reads it when the backend executes this command list. */

    /* Bind and draw. The command list is open (the backend closes it right
     * after present); no barriers: the target is already RENDER_TARGET. */
    D3D12_VIEWPORT vp; vp.TopLeftX = 0; vp.TopLeftY = 0;
    vp.Width = (float)w; vp.Height = (float)h; vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
    D3D12_RECT sc; sc.left = 0; sc.top = 0; sc.right = (LONG)w; sc.bottom = (LONG)h;
    cl->lpVtbl->RSSetViewports(cl, 1, &vp);
    cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    cl->lpVtbl->SetPipelineState(cl, hud.pso);
    /* The table below points into OUR heap: bind it first. The backend
     * rebinds its own heaps on every draw pass (5292/5421/5453), so leaving
     * ours bound here cannot outlive the frame. */
    { ID3D12DescriptorHeap* heaps[1] = { hud.heap };
      cl->lpVtbl->SetDescriptorHeaps(cl, 1, heaps); }
    cl->lpVtbl->SetGraphicsRootSignature(cl, hud.sig);

    /* Root tables bind GPU handles (the heap is shader-visible, so the GPU
     * base mirrors the CPU base at the same offset). */
    D3D12_GPU_DESCRIPTOR_HANDLE heap_gpu = {0};
    hud.heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(hud.heap, &heap_gpu);
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 0, heap_gpu);

    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbv = {0};
    vbv.BufferLocation = hud.vb->lpVtbl->GetGPUVirtualAddress(hud.vb) + vb_off;
    vbv.SizeInBytes = (UINT)(n * sizeof(hud_vert));
    vbv.StrideInBytes = sizeof(hud_vert);
    cl->lpVtbl->IASetVertexBuffers(cl, 0, 1, &vbv);
    cl->lpVtbl->DrawInstanced(cl, (UINT)n, 1, 0, 0);
}

#endif /* _WIN32 */
