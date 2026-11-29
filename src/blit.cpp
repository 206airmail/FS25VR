#include "blit.h"
#include "log.h"
#include <d3dcompiler.h>

static const char* kShader = R"(
cbuffer C : register(b0)
{
    float2 scale; float decode; float srcX;              // srcX: first source column (side-by-side halves)
    float2 cursorPos; float cursorUnit; float cursorOn;   // cursor tip in source pixels, size of one arrow unit
    float hud; float dstY; float maskCount; float pad;    // hud 1: the engine's UI overlay (see ps); dstY: first target row
    float4 masks[12];                                     // hud: source rectangles left transparent (x0, y0, x1, y1)
};
Texture2D<float4> src : register(t0);

struct V { float4 pos : SV_Position; };

V vs(uint id : SV_VertexID)
{
    V o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float3 SrgbToLinear(float3 c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

// Classic arrow pointer, tip at the origin, in 12x19 "arrow units".
static const float2 kArrow[7] = {
    float2(0, 0), float2(0, 16), float2(4, 12.5), float2(7, 19), float2(9.5, 18), float2(6.5, 11.5), float2(11.5, 11.5)
};

bool InArrow(float2 q)
{
    bool inside = false;
    [unroll] for (int a = 0, b = 6; a < 7; b = a++) {
        float2 pa = kArrow[a], pb = kArrow[b];
        if (((pa.y > q.y) != (pb.y > q.y)) && (q.x < (pb.x - pa.x) * (q.y - pa.y) / (pb.y - pa.y + 1e-6) + pa.x))
            inside = !inside;
    }
    return inside;
}

float4 ps(V i) : SV_Target
{
    float2 sp = (i.pos.xy - float2(0, dstY)) * scale;
    if (hud > 0.5) {
        // a part shown on its own panel: not on this copy (the pointer over it neither). Unrolled:
        // root constants must not be indexed dynamically.
        [unroll] for (int m = 0; m < 12; m++)
            if (m < (int)maskCount && all(sp >= masks[m].xy) && all(sp < masks[m].zw)) return float4(0, 0, 0, 0);
    }
    float4 c = src.Load(int3(sp + float2(srcX, 0), 0));
    if (hud > 0.5) {
        // The engine's overlay (read through its sRGB view, so linear) is composited as
        // scene * a + rgb: alpha is the scene's transmittance and rgb is premultiplied. OpenXR
        // wants coverage with premultiplied colour, linear in every swapchain format (an sRGB
        // target encodes in hardware; a UNORM one is read as linear by the runtime).
        float a = saturate(1 - c.a);
        float4 o = float4(min(saturate(c.rgb), a), a);
        if (cursorOn > 0.5) {
            // the mouse pointer, opaque on top (0 and 1 are the same linear and encoded)
            float2 q = (sp - cursorPos) / cursorUnit;
            if (q.x > -2 && q.y > -2 && q.x < 14 && q.y < 21) {
                if (InArrow(q)) {
                    o = float4(1, 1, 1, 1);
                } else if (InArrow(q + float2(1.2, 0)) || InArrow(q - float2(1.2, 0)) ||
                           InArrow(q + float2(0, 1.2)) || InArrow(q - float2(0, 1.2))) {
                    o = float4(0, 0, 0, 1);
                }
            }
        }
        return o;
    }
    c.rgb = saturate(c.rgb);
    if (cursorOn > 0.5) {
        float2 q = (sp - cursorPos) / cursorUnit;
        if (q.x > -2 && q.y > -2 && q.x < 14 && q.y < 21) {
            if (InArrow(q)) {
                c.rgb = 1;  // white body (display-referred, so 1 stays 1 after decoding)
            } else if (InArrow(q + float2(1.2, 0)) || InArrow(q - float2(1.2, 0)) ||
                       InArrow(q + float2(0, 1.2)) || InArrow(q - float2(0, 1.2))) {
                c.rgb = 0;  // black outline
            }
        }
    }
    if (decode > 0.5) c.rgb = SrgbToLinear(c.rgb);
    return float4(c.rgb, 1);
}
)";

bool IsSrgbFormat(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

// the cbuffer: 12 values, then the HUD mask rectangles (60 of the root signature's 64 DWORDs)
constexpr UINT kConsts = 12 + 4 * kHudMaskSlots;
// descriptor ring: a HUD copy records two blits, so up to twice as many as command lists in flight
constexpr UINT kSrvSlots = 32;

static ID3DBlob* Compile(PFN_D3DCompile compile, const char* entry, const char* target)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = compile(kShader, strlen(kShader), "fs25vr_blit", nullptr, nullptr, entry, target,
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        Log("blit: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

bool Blitter::Init(ID3D12Device* device, DXGI_FORMAT dstFormat)
{
    Shutdown();
    m_device = device;
    m_decodeSrgb = IsSrgbFormat(dstFormat);

    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) {
        Log("blit: d3dcompiler_47.dll not available");
        return false;
    }
    ID3DBlob* vs = Compile(compile, "vs", "vs_5_0");
    ID3DBlob* ps = Compile(compile, "ps", "ps_5_0");
    if (!vs || !ps) return false;

    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = kConsts;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    ID3DBlob* rsBlob = nullptr;
    ID3DBlob* rsErr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr))) {
        Log("blit: root signature serialize failed");
        return false;
    }
    HRESULT hr = device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                             IID_PPV_ARGS(&m_root));
    rsBlob->Release();
    if (FAILED(hr)) {
        Log("blit: CreateRootSignature failed 0x%08x", hr);
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = m_root;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffff;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = dstFormat;
    pd.SampleDesc.Count = 1;
    hr = device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&m_pso));
    vs->Release();
    ps->Release();
    if (FAILED(hr)) {
        Log("blit: CreateGraphicsPipelineState failed 0x%08x", hr);
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSrvSlots;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_srvHeap)))) {
        Log("blit: CreateDescriptorHeap failed");
        return false;
    }
    m_srvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    Log("blit: ready (dst format %d, decode sRGB %d)", dstFormat, m_decodeSrgb);
    return true;
}

void Blitter::Shutdown()
{
    if (m_pso) m_pso->Release(), m_pso = nullptr;
    if (m_root) m_root->Release(), m_root = nullptr;
    if (m_srvHeap) m_srvHeap->Release(), m_srvHeap = nullptr;
}

void Blitter::Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT srcFormat,
                     D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT dstW, UINT dstH, const CursorDraw* cursor, UINT srcX,
                     UINT srcW, bool hud, UINT dstY, const HudMask* mask)
{
    // Ring of descriptors; at most a few blits are in flight at once.
    UINT slot = m_srvNext++ % kSrvSlots;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_srvHeap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot * m_srvInc;
    gpu.ptr += (UINT64)slot * m_srvInc;

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = srcFormat;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    m_device->CreateShaderResourceView(src, &sd, cpu);

    D3D12_RESOURCE_DESC srcDesc = src->GetDesc();
    if (srcW == 0 || srcX + srcW > (UINT)srcDesc.Width) srcX = 0, srcW = (UINT)srcDesc.Width;
    float consts[kConsts] = {(float)srcW / (float)dstW, (float)srcDesc.Height / (float)dstH,
                             m_decodeSrgb ? 1.0f : 0.0f, (float)srcX, 0, 0, 1, 0, hud ? 1.0f : 0.0f, (float)dstY, 0, 0};
    if (cursor && cursor->visible) {
        consts[4] = cursor->x;
        consts[5] = cursor->y;
        consts[6] = cursor->unit;
        consts[7] = 1.0f;
    }
    if (hud && mask) {
        const int n = mask->count < 0 ? 0 : mask->count > kHudMaskSlots ? kHudMaskSlots : mask->count;
        consts[10] = (float)n;
        for (int m = 0; m < n; m++)
            for (int k = 0; k < 4; k++) consts[12 + m * 4 + k] = mask->rect[m][k];
    }

    cl->SetGraphicsRootSignature(m_root);
    cl->SetPipelineState(m_pso);
    cl->SetDescriptorHeaps(1, &m_srvHeap);
    cl->SetGraphicsRoot32BitConstants(0, kConsts, consts, 0);
    cl->SetGraphicsRootDescriptorTable(1, gpu);
    D3D12_VIEWPORT vp = {0, (float)dstY, (float)dstW, (float)dstH, 0, 1};
    D3D12_RECT sc = {0, (LONG)dstY, (LONG)dstW, (LONG)(dstY + dstH)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
}
