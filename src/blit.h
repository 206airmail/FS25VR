#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>

// Mouse pointer drawn into the copied image (the game uses the OS cursor, which is not in it).
struct CursorDraw {
    bool  visible = false;
    float x = 0, y = 0;   // tip position in source pixels
    float unit = 1;       // pixels per arrow unit (the arrow is ~12x19 units)
};

// Rectangles left transparent in a HUD copy (the centre panel's image: the parts shown on their own
// panels are cut out of it), in source pixels: x0, y0, x1, y1 (origin top left).
constexpr int kHudMaskSlots = 12;
struct HudMask {
    int   count = 0;
    float rect[kHudMaskSlots][4] = {};
};

// Draws a game backbuffer into an OpenXR swapchain image with a fullscreen triangle.
// The source holds display-referred (gamma encoded) values; when the target RTV is an
// *_SRGB format the shader decodes them first so the hardware re-encode is lossless.
class Blitter {
public:
    bool Init(ID3D12Device* device, DXGI_FORMAT dstFormat);
    void Shutdown();

    // Records the draw. 'src' must be in PIXEL_SHADER_RESOURCE state, the RTV in RENDER_TARGET.
    // srcX/srcW: the source columns to copy (0, 0 = the whole width); pixels are read 1:1 when
    // srcW == dstW, never filtered, so nothing bleeds in from beyond the rectangle.
    // hud: src is the engine's UI overlay (transmittance alpha, premultiplied linear colour through
    // its sRGB view); written as coverage alpha with premultiplied colour for a blended layer.
    // dstY: the first target row (dstW x dstH from there; the target may hold several copies one
    // below the other). mask (hud only): rectangles written fully transparent, the pointer too.
    void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, DXGI_FORMAT srcFormat,
                D3D12_CPU_DESCRIPTOR_HANDLE rtv, UINT dstW, UINT dstH, const CursorDraw* cursor = nullptr,
                UINT srcX = 0, UINT srcW = 0, bool hud = false, UINT dstY = 0, const HudMask* mask = nullptr);

    bool Ready() const { return m_pso != nullptr; }

private:
    ID3D12Device*         m_device = nullptr;
    ID3D12RootSignature*  m_root = nullptr;
    ID3D12PipelineState*  m_pso = nullptr;
    ID3D12DescriptorHeap* m_srvHeap = nullptr;
    UINT                  m_srvInc = 0;
    UINT                  m_srvNext = 0;
    bool                  m_decodeSrgb = false;
};

bool IsSrgbFormat(DXGI_FORMAT f);
