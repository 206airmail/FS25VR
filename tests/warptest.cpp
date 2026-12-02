// Offline test of the spacewarp passes (src/warp.cpp, compiled in as it is): renders analytic scenes
// at t = 0 (eye image, motion vectors, depth, as the game hands them over) and the true image at
// t = f, runs the field and warp passes on a D3D12 device and compares. Not part of the mod.
//
//   cmake --build build --target warptest
//   warptest <out dir>              all cases: <case>_source/_truth/_result.png, error numbers
//   warptest <out dir> -only <text> the cases whose name holds the text
//   warptest <out dir> -debug       the debug view instead of the warped image
//   warptest <out dir> -d3ddebug    with the D3D12 debug layer (its messages are printed)
//   warptest <out dir> -time        GPU time of both eyes at 2032x1696 -> 3048x2544
//
// -DWARPTEST_SRC=<file> (CMake) builds the same test around another version of warp.cpp.
#include "warp.h"
#include "log.h"

#include <windows.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

void Log(const char* fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    printf("\n");
}

namespace {

// ---------------------------------------------------------------- the scenes

struct V2 { float x, y; };
struct V3 { float r, g, b; };
V2 operator+(V2 a, V2 b) { return {a.x + b.x, a.y + b.y}; }
V2 operator-(V2 a, V2 b) { return {a.x - b.x, a.y - b.y}; }
V3 operator*(V3 a, float s) { return {a.r * s, a.g * s, a.b * s}; }

float Hash(int x, int y)
{
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xffff) / 65535.0f;
}

float Noise(float x, float y)
{
    const float fx = floorf(x), fy = floorf(y);
    const int ix = (int)fx, iy = (int)fy;
    float u = x - fx, v = y - fy;
    u = u * u * (3 - 2 * u), v = v * v * (3 - 2 * v);
    const float a = Hash(ix, iy) * (1 - u) + Hash(ix + 1, iy) * u;
    const float b = Hash(ix, iy + 1) * (1 - u) + Hash(ix + 1, iy + 1) * u;
    return a * (1 - v) + b * v;
}

V3 Ground(V2 p)
{
    const float n = 0.5f * Noise(p.x * 0.05f, p.y * 0.05f) + 0.3f * Noise(p.x * 0.2f, p.y * 0.2f) + 0.2f * Noise(p.x * 0.6f, p.y * 0.6f);
    return {0.25f + 0.35f * n, 0.30f + 0.30f * n, 0.12f + 0.2f * n};
}

// A rigid (plus scale) layer of the scene: local -> screen by scale(t), rotation(t) about the local
// origin, then position(t) (screen units: output pixels). Nearest (largest iz) wins per point.
struct Layer {
    std::function<bool(V2)>  inside;  // local
    std::function<V3(V2)>    colour;  // local
    std::function<float(V2)> iz;      // local: 1 / distance
    V2    pos0{}, vel{};              // at t = 0, per game frame
    float rot0 = 0, omega = 0;        // radians, per game frame
    float growth = 0;                 // scale(t) = 1 + growth * t

    V2 ToLocal(V2 p, float t) const
    {
        const float a = -(rot0 + omega * t), s = 1 + growth * t;
        const V2 q = p - V2{pos0.x + vel.x * t, pos0.y + vel.y * t};
        return {(cosf(a) * q.x - sinf(a) * q.y) / s, (sinf(a) * q.x + cosf(a) * q.y) / s};
    }
    V2 ToScreen(V2 l, float t) const
    {
        const float a = rot0 + omega * t, s = 1 + growth * t;
        return V2{pos0.x + vel.x * t, pos0.y + vel.y * t} + V2{(cosf(a) * l.x - sinf(a) * l.y) * s, (sinf(a) * l.x + cosf(a) * l.y) * s};
    }
};

struct Scene {
    std::string        name;
    float              f = 1.5f;
    std::vector<Layer> layers;
};

struct Hit { int layer = -1; V2 local{}; float iz = -1; };

Hit Trace(const Scene& s, V2 p, float t)
{
    Hit h;
    for (int i = 0; i < (int)s.layers.size(); i++) {
        const Layer& l = s.layers[i];
        const V2 q = l.ToLocal(p, t);
        if (!l.inside(q)) continue;
        const float z = l.iz(q);
        if (z > h.iz) h = {i, q, z};
    }
    return h;
}

template <class F> void ParallelRows(int h, F fn)
{
    const int n = std::max(1u, std::thread::hardware_concurrency() / 2);
    std::vector<std::thread> th;
    for (int k = 0; k < n; k++)
        th.emplace_back([=] { for (int y = k; y < h; y += n) fn(y); });
    for (auto& x : th) x.join();
}

constexpr int kW = 1200, kH = 900, kCropW = 600, kCropH = 450;  // (the crop: the case itself)
const V2 kOrigin{(kW - kCropW) / 2.0f, (kH - kCropH) / 2.0f};

// The antialiased image (4 x 4 samples), 8-bit values.
std::vector<uint32_t> Render(const Scene& s, int w, int h, float t)
{
    std::vector<uint32_t> px((size_t)w * h);
    uint32_t* out = px.data();
    ParallelRows(h, [&s, out, w, t](int y) {
        for (int x = 0; x < w; x++) {
            float c[3] = {};
            for (int j = 0; j < 16; j++) {
                const Hit hit = Trace(s, V2{x + ((j & 3) + 0.5f) / 4, y + ((j >> 2) + 0.5f) / 4} - kOrigin, t);
                if (hit.layer < 0) continue;
                const V3 v = s.layers[hit.layer].colour(hit.local);
                c[0] += v.r, c[1] += v.g, c[2] += v.b;
            }
            uint32_t p = 0xff000000u;
            for (int k = 0; k < 3; k++) p |= (uint32_t)(std::min(std::max(c[k] / 16, 0.0f), 1.0f) * 255 + 0.5f) << (8 * k);
            out[(size_t)y * w + x] = p;
        }
    });
    return px;
}

auto Const(float v) { return [v](V2) { return v; }; }

Layer GroundLayer(float iz, V2 vel = {}, float growth = 0)
{
    Layer l;
    l.inside = [](V2) { return true; };
    l.colour = Ground;
    l.iz = Const(iz);
    l.pos0 = {300, 225};
    l.vel = vel;
    l.growth = growth;
    return l;
}

// a static tube across the image, slightly tilted, shaded like a cylinder
Layer Tube(float y, float half, float iz, float rot = 0.12f)
{
    Layer l;
    l.inside = [half](V2 p) { return fabsf(p.y) < half; };
    l.colour = [half](V2 p) {
        const float k = p.y / half, s = sqrtf(std::max(0.0f, 1 - (k + 0.3f) * (k + 0.3f) * 0.6f));
        return V3{0.85f, 0.85f, 0.84f} * (0.35f + 0.65f * s + 0.04f * Noise(p.x * 0.1f, p.y * 0.1f));
    };
    l.iz = [half, iz](V2 p) { const float k = p.y / half; return iz * (1 + 0.02f * sqrtf(std::max(0.0f, 1 - k * k))); };
    l.pos0 = {300, y};
    l.rot0 = rot;
    return l;
}

// a reel bar with clamps and curved tapering tines
Layer Bar(V2 pos, V2 vel, float iz, float rot = 0.12f)
{
    Layer l;
    l.inside = [](V2 p) {
        if (fabsf(p.y) < 7) return true;
        const float m = p.x - 60 * floorf(p.x / 60);
        if (m >= 24 && m < 36 && p.y > -10 && p.y < 12) return true;
        if (p.y >= 0 && p.y < 46) {
            const float cx = 30 - 0.008f * p.y * p.y, hw = 3.5f - 0.055f * p.y;
            return fabsf(m - cx) < hw;
        }
        return false;
    };
    l.colour = [](V2 p) {
        const float m = p.x - 60 * floorf(p.x / 60);
        if (m >= 24 && m < 36 && p.y > -10 && p.y < 12)
            return V3{0.75f, 0.74f, 0.70f} * (0.75f + 0.25f * cosf((p.y - 1) * 0.14f)) * (m < 25.5f || m > 34.5f ? 0.6f : 1.0f);
        if (fabsf(p.y) < 7) return V3{0.62f, 0.62f, 0.60f} * (0.65f + 0.35f * cosf((p.y + 2) * 0.22f)) * (0.9f + 0.1f * Noise(p.x * 0.15f, 3));
        return V3{0.36f, 0.36f, 0.35f};
    };
    l.iz = Const(iz);
    l.pos0 = pos;
    l.vel = vel;
    l.rot0 = rot;
    return l;
}

// a thin dark bar with many thin tines (the second header); 'half': the bar's half thickness
Layer ThinBar(V2 pos, V2 vel, float iz, float half, float rot = -0.15f, float length = 40)
{
    Layer l;
    l.inside = [half, length](V2 p) {
        if (fabsf(p.y) < half) return true;
        const float m = p.x - 22 * floorf(p.x / 22);
        if (p.y >= 0 && p.y < length) return fabsf(m - 11 + 0.004f * p.y * p.y) < 1.7f - p.y / length;
        return false;
    };
    l.colour = [half](V2 p) {
        if (fabsf(p.y) < half) return V3{0.16f, 0.16f, 0.17f} * (1.2f - 0.5f * p.y / half);
        return V3{0.10f, 0.10f, 0.11f};
    };
    l.iz = Const(iz);
    l.pos0 = pos;
    l.vel = vel;
    l.rot0 = rot;
    return l;
}

// the reel's end cap: a hexagonal plate with six big holes and thin spokes over part of them
Layer Cap(V2 pos, float omega, float iz)
{
    Layer l;
    l.inside = [](V2 p) {
        const float r = sqrtf(p.x * p.x + p.y * p.y), a = atan2f(p.y, p.x);
        const float sec = 3.14159265f / 3, m = a - sec * floorf(a / sec) - sec / 2;
        if (r * cosf(m) > 185) return false;
        if (r < 40) return true;
        const float hx = r * cosf(m) - 115, hy = r * sinf(m);
        const bool hole = hx * hx / (52 * 52) + hy * hy / (38 * 38) < 1;
        if (!hole) return true;
        const int k = (int)floorf(a / sec);
        return (k & 1) == 0 && fabsf(hy) < 3;  // a thin spoke in every other hole
    };
    l.colour = [](V2 p) {
        const float r = sqrtf(p.x * p.x + p.y * p.y);
        return V3{0.55f, 0.56f, 0.55f} * (0.8f + 0.15f * Noise(p.x * 0.05f, p.y * 0.05f) + (r < 40 && r > 34 ? -0.25f : 0.0f));
    };
    l.iz = Const(iz);
    l.pos0 = pos;
    l.omega = omega;
    return l;
}

Layer Rect(V2 pos, float hw, float hh, float rot, V3 c, float iz)
{
    Layer l;
    l.inside = [=](V2 p) { return fabsf(p.x) < hw && fabsf(p.y) < hh; };
    l.colour = [=](V2 p) { return c * (0.85f + 0.15f * Noise(p.x * 0.08f, p.y * 0.08f)); };
    l.iz = Const(iz);
    l.pos0 = pos;
    l.rot0 = rot;
    return l;
}

// The cases: 600 x 450 output pixels in the middle of a 1200 x 900 image (the displacement limits are
// relative to the image's size), field 800 x 600; each at two extrapolations (motion per game frame in pixels).
std::vector<Scene> Scenes()
{
    std::vector<Scene> v;
    auto add = [&](const std::string& n, float f, std::vector<Layer> l) { v.push_back({n, f, std::move(l)}); };
    const V3 red{0.7f, 0.1f, 0.1f};
    for (float f : {1.0f, 1.7f}) {
        const std::string t = f < 1.5f ? "1" : "2";
        // a) bars over a static tube of nearly the same depth, over far ground (slowly moving world)
        add("a" + t + "_bar_over_tube", f,
            {GroundLayer(0.05f, {1, 0.6f}), Tube(220, 40, 0.20f), Bar({300, 190}, {1, 13}, 0.206f), Bar({300, 50}, {1, 11}, 0.206f),
             Bar({300, 370}, {0, 9}, 0.206f)});
        // b) both ways, and out from behind the tube
        add("b" + t + "_both_ways", f,
            {GroundLayer(0.05f), Tube(220, 45, 0.20f), Bar({300, 262}, {1, -13}, 0.206f), Bar({300, 130}, {-2, 12}, 0.206f, 0.2f),
             Bar({330, 245}, {0, 14}, 0.195f), Bar({300, 60}, {0, -8}, 0.195f)});
        // c) a rotating end cap with holes and thin spokes over far ground and a red arm
        add("c" + t + "_end_cap", f,
            {GroundLayer(0.05f), Rect({180, 350}, 260, 26, -0.5f, red, 0.15f), Cap({300, 225}, 0.14f, 0.22f), Tube(225, 22, 0.21f, 0.1f)});
        // d) static thin railing over a moving world
        add("d" + t + "_railing", f,
            {GroundLayer(0.03f, {-12, 1}), Rect({150, 225}, 1.6f, 400, 0.05f, {0.15f, 0.15f, 0.15f}, 0.6f),
             Rect({300, 225}, 3, 400, -0.3f, {0.8f, 0.8f, 0.75f}, 0.6f), Rect({450, 225}, 8, 400, 0, {0.2f, 0.2f, 0.22f}, 0.6f),
             Rect({300, 330}, 400, 2, 0.03f, {0.7f, 0.65f, 0.1f}, 0.5f)});
        // e) thin parts rising fast in front of a tube, over far bright ground that grows
        {
            Layer g = GroundLayer(0.02f, {}, 0.03f);
            g.colour = [](V2 p) { const V3 c = Ground(p); return V3{c.r + 0.35f, c.g + 0.45f, c.b + 0.3f}; };
            add("e" + t + "_cutout", f,
                {g, Tube(250, 30, 0.20f), Bar({300, 240}, {3, -15}, 0.207f), Bar({300, 420}, {3, -14}, 0.205f), Bar({280, 120}, {-3, -10}, 0.205f)});
        }
        // f) a rotating wide plate
        {
            Layer p = Rect({300, 225}, 230, 150, 0.2f, {0.6f, 0.6f, 0.62f}, 0.25f);
            p.omega = 0.1f;
            p.iz = [](V2 q) { return 0.25f * (1 + 0.0005f * q.x); };
            p.colour = [](V2 q) { return V3{0.6f, 0.6f, 0.65f} * ((((int)floorf(q.x / 24) + (int)floorf(q.y / 24)) & 1) ? 0.7f : 1.0f); };
            add("f" + t + "_plate", f, {GroundLayer(0.05f), p});
        }
        // g) thin dark bars with many tines, thinner than they move, at several depths and in both
        // directions, over far bright moving ground and a dark tube (one bar crosses behind it)
        {
            Layer g = GroundLayer(0.03f, {-3, 2});
            g.colour = [](V2 p) { const V3 c = Ground(p); return V3{c.r + 0.25f, c.g + 0.3f, c.b + 0.15f}; };
            Layer tube = Tube(240, 22, 0.20f, -0.15f);
            auto tc = tube.colour;
            tube.colour = [tc](V2 p) { return tc(p) * 0.3f; };
            add("g" + t + "_thin_bars", f,
                {g, tube, ThinBar({300, 70}, {0, 12}, 0.21f, 4), ThinBar({300, 215}, {1, 14}, 0.207f, 3.5f),
                 ThinBar({300, 290}, {0, -13}, 0.19f, 3), ThinBar({300, 330}, {0, 13}, 0.215f, 4.5f), ThinBar({300, 400}, {0, -12}, 0.185f, 2.5f)});
        }
    }
    return v;
}

// ---------------------------------------------------------------- D3D12

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { printf("%s failed 0x%08lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); exit(2); } } while (0)

ID3D12Device*              g_dev;
ID3D12CommandQueue*        g_q;
ID3D12CommandAllocator*    g_alloc;
ID3D12GraphicsCommandList* g_cl;
ID3D12Fence*               g_fence;
UINT64                     g_val = 0;
ID3D12InfoQueue*           g_info = nullptr;
IWICImagingFactory*        g_wic = nullptr;
ID3D12DescriptorHeap*      g_rtv;

constexpr DXGI_FORMAT kColour = DXGI_FORMAT_R8G8B8A8_UNORM;

void Messages()
{
    if (!g_info) return;
    for (UINT64 i = 0; i < g_info->GetNumStoredMessages(); i++) {
        SIZE_T n = 0;
        g_info->GetMessage(i, nullptr, &n);
        std::vector<char> b(n);
        auto* m = (D3D12_MESSAGE*)b.data();
        if (SUCCEEDED(g_info->GetMessage(i, m, &n)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) printf("D3D12: %s\n", m->pDescription);
    }
    g_info->ClearStoredMessages();
}

void InitDevice(bool debug)
{
    if (debug) {
        ID3D12Debug1* d = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
            d->EnableDebugLayer();
            d->SetEnableGPUBasedValidation(TRUE);
            d->Release();
        } else {
            printf("no D3D12 debug layer on this machine\n");
        }
    }
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)));
    if (debug) g_dev->QueryInterface(IID_PPV_ARGS(&g_info));
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_q)));
    CHECK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc)));
    CHECK(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, IID_PPV_ARGS(&g_cl)));
    CHECK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
    CHECK(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_rtv)));
}

void Submit(int timerComp = -1, int timerGame = -1)
{
    CHECK(g_cl->Close());
    ID3D12CommandList* l[] = {g_cl};
    g_q->ExecuteCommandLists(1, l);
    g_q->Signal(g_fence, ++g_val);
    if (timerComp >= 0) warp::TimerSubmitted(warp::kComp, timerComp, g_fence, g_val);
    if (timerGame >= 0) warp::TimerSubmitted(warp::kGame, timerGame, g_fence, g_val);
    while (g_fence->GetCompletedValue() < g_val) Sleep(0);
    CHECK(g_dev->GetDeviceRemovedReason());
    CHECK(g_alloc->Reset());
    CHECK(g_cl->Reset(g_alloc, nullptr));
    Messages();
}

ID3D12Resource* MakeTex(int w, int h, DXGI_FORMAT f, D3D12_RESOURCE_STATES st, D3D12_RESOURCE_FLAGS fl = D3D12_RESOURCE_FLAG_NONE)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w, d.Height = h, d.DepthOrArraySize = 1, d.MipLevels = 1, d.Format = f, d.SampleDesc.Count = 1, d.Flags = fl;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource* r = nullptr;
    CHECK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)));
    return r;
}

ID3D12Resource* MakeBuf(UINT64 n, D3D12_HEAP_TYPE t)
{
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = n, d.Height = 1, d.DepthOrArraySize = 1, d.MipLevels = 1, d.SampleDesc.Count = 1, d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp = {t};
    ID3D12Resource* r = nullptr;
    CHECK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                         t == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                         IID_PPV_ARGS(&r)));
    return r;
}

void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    if (a == b) return;
    D3D12_RESOURCE_BARRIER x = {};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, a, b};
    g_cl->ResourceBarrier(1, &x);
}

// Fills the texture from tightly packed rows of bpp-byte texels.
void Upload(ID3D12Resource* tex, const void* data, int w, int h, int bpp, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    const D3D12_RESOURCE_DESC d = tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total;
    g_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ID3D12Resource* up = MakeBuf(total, D3D12_HEAP_TYPE_UPLOAD);
    BYTE* p;
    CHECK(up->Map(0, nullptr, (void**)&p));
    for (int y = 0; y < h; y++) memcpy(p + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (const BYTE*)data + (size_t)y * w * bpp, (size_t)w * bpp);
    up->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src = {up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = fp;
    Barrier(tex, before, D3D12_RESOURCE_STATE_COPY_DEST);
    g_cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, after);
    Submit();
    up->Release();
}

std::vector<uint32_t> Download(ID3D12Resource* tex, int w, int h)
{
    const D3D12_RESOURCE_DESC d = tex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total;
    g_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ID3D12Resource* rb = MakeBuf(total, D3D12_HEAP_TYPE_READBACK);
    D3D12_TEXTURE_COPY_LOCATION src = {tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, dst = {rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = fp;
    Barrier(tex, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Submit();
    std::vector<uint32_t> px((size_t)w * h);
    BYTE* p;
    CHECK(rb->Map(0, nullptr, (void**)&p));
    for (int y = 0; y < h; y++) memcpy(px.data() + (size_t)y * w, p + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)w * 4);
    rb->Unmap(0, nullptr);
    rb->Release();
    return px;
}

void SavePng(const std::string& path, const std::vector<uint32_t>& px, int w, int h)
{
    std::vector<BYTE> b((size_t)w * h * 3);
    for (size_t i = 0; i < px.size(); i++) b[3 * i] = (BYTE)(px[i] >> 16), b[3 * i + 1] = (BYTE)(px[i] >> 8), b[3 * i + 2] = (BYTE)px[i];
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* f = nullptr;
    IPropertyBag2* props = nullptr;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    CHECK(g_wic->CreateStream(&s));
    CHECK(s->InitializeFromFilename(std::wstring(path.begin(), path.end()).c_str(), GENERIC_WRITE));
    CHECK(g_wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e));
    CHECK(e->Initialize(s, WICBitmapEncoderNoCache));
    CHECK(e->CreateNewFrame(&f, &props));
    CHECK(f->Initialize(props));
    CHECK(f->SetSize(w, h));
    CHECK(f->SetPixelFormat(&fmt));
    CHECK(f->WritePixels(h, w * 3, (UINT)b.size(), b.data()));
    CHECK(f->Commit());
    CHECK(e->Commit());
    if (props) props->Release();
    f->Release(), e->Release(), s->Release();
}

uint16_t Half(float v)
{
    uint32_t x;
    memcpy(&x, &v, 4);
    const uint32_t s = (x >> 16) & 0x8000;
    int e = (int)((x >> 23) & 255) - 112;
    uint32_t m = (x & 0x7fffff) + 0x1000;
    if (m & 0x800000) m = 0, e++;
    if (e <= 0) return (uint16_t)s;
    return (uint16_t)(s | std::min(e, 30) << 10 | m >> 13);
}

// What the game hands over for one eye.
struct Inputs {
    int w, h, fw, fh;
    std::vector<uint32_t> image;
    std::vector<uint16_t> mv;  // 2 halves per texel
    std::vector<float>    depth;
};

Inputs MakeInputs(const Scene& s, int w, int h, int fw, int fh, int seed)
{
    Inputs in{w, h, fw, fh};
    in.image = Render(s, w, h, 0);
    in.mv.resize((size_t)fw * fh * 2);
    in.depth.resize((size_t)fw * fh);
    // the depth and vectors are rasterised with the frame's jitter (the image, DLSS's output, is not)
    const float jx = Hash(seed, 1) - 0.5f, jy = Hash(seed, 2) - 0.5f;
    ParallelRows(fh, [&](int y) {
        for (int x = 0; x < fw; x++) {
            const V2 p = V2{(x + 0.5f + jx) * w / fw, (y + 0.5f + jy) * h / fh} - kOrigin;
            const Hit hit = Trace(s, p, 0);
            V2 d{};
            if (hit.layer >= 0) d = s.layers[hit.layer].ToScreen(hit.local, -1) - p;  // current -> previous
            in.depth[(size_t)y * fw + x] = std::max(hit.iz, 0.0f);
            in.mv[2 * ((size_t)y * fw + x)] = Half(d.x * fw / w);
            in.mv[2 * ((size_t)y * fw + x) + 1] = Half(d.y * fh / h);
        }
    });
    return in;
}

struct Textures {
    ID3D12Resource *image, *mv, *depth, *out;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
};

Textures MakeTextures(const Inputs& in)
{
    Textures t;
    t.image = MakeTex(in.w, in.h, kColour, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    t.out = MakeTex(in.w, in.h, kColour, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    t.mv = MakeTex(in.fw, in.fh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST);
    t.depth = MakeTex(in.fw, in.fh, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_STATE_COPY_DEST);
    Upload(t.image, in.image.data(), in.w, in.h, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Upload(t.mv, in.mv.data(), in.fw, in.fh, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Upload(t.depth, in.depth.data(), in.fw, in.fh, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    t.rtv = g_rtv->GetCPUDescriptorHandleForHeapStart();
    g_dev->CreateRenderTargetView(t.out, nullptr, t.rtv);
    return t;
}

void Free(Textures& t)
{
    t.image->Release(), t.out->Release(), t.mv->Release(), t.depth->Release();
}

warp::FieldInputs FieldIn(const Inputs& in, const Textures& t)
{
    warp::FieldInputs f;
    f.mv = t.mv;
    f.mvFormat = DXGI_FORMAT_R16G16_FLOAT;
    f.mvRect[2] = f.depthRect[2] = f.mvTexW = in.fw;
    f.mvRect[3] = f.depthRect[3] = f.mvTexH = in.fh;
    f.mvScale[0] = 1.0f / in.fw, f.mvScale[1] = 1.0f / in.fh;
    f.depth = t.depth;
    f.depthFormat = DXGI_FORMAT_R32_TYPELESS;
    f.invZ0 = 0, f.invZ1 = 1;  // the raw depth is 1 / distance
    const float tan[4] = {-1, 1, -1, 1};
    memcpy(f.tanCur, tan, 16);
    memcpy(f.tanPrev, tan, 16);
    for (int i = 0; i < 3; i++) f.rel[i][i] = 1;  // no head motion
    return f;
}

std::vector<uint32_t> Warp(const Inputs& in, float f, bool debugView)
{
    Textures t = MakeTextures(in);
    if (!warp::RecordField(g_cl, 0, 0, FieldIn(in, t))) printf("RecordField failed\n"), exit(2);
    Submit();
    if (!warp::RecordWarp(g_cl, 0, 0, t.image, kColour, t.rtv, in.w, in.h, f, debugView)) printf("RecordWarp failed\n"), exit(2);
    Submit();
    auto px = Download(t.out, in.w, in.h);
    Free(t);
    return px;
}

std::vector<uint32_t> Crop(const std::vector<uint32_t>& px)
{
    std::vector<uint32_t> c((size_t)kCropW * kCropH);
    for (int y = 0; y < kCropH; y++) memcpy(c.data() + (size_t)y * kCropW, px.data() + (size_t)(y + (kH - kCropH) / 2) * kW + (kW - kCropW) / 2, (size_t)kCropW * 4);
    return c;
}

// Mean absolute difference (0..255) over the image and over the pixels where the truth differs
// visibly from the plain image; share (%) of pixels more than 30 off.
void Compare(const std::vector<uint32_t>& a, const std::vector<uint32_t>& truth, const std::vector<uint32_t>& plain, double out[3])
{
    double s = 0, sm = 0, nm = 0, nb = 0;
    for (size_t i = 0; i < a.size(); i++) {
        int d = 0, dp = 0;
        for (int k = 0; k < 24; k += 8) {
            d += abs((int)(a[i] >> k & 255) - (int)(truth[i] >> k & 255));
            dp += abs((int)(plain[i] >> k & 255) - (int)(truth[i] >> k & 255));
        }
        s += d / 3.0;
        if (dp > 24) sm += d / 3.0, nm++;
        if (d > 90) nb++;
    }
    out[0] = s / a.size(), out[1] = nm ? sm / nm : 0, out[2] = 100.0 * nb / a.size();
}

// Case 'only' (default a1) tiled to the real sizes, both eyes per headset frame. The tiles' seams
// are invalid motion borders, harmless for timing.
int Time(const std::string& only)
{
    Scene s;
    for (Scene& x : Scenes())
        if (s.layers.empty() && x.name.find(only.empty() ? "a1" : only) != std::string::npos) s = x;
    if (s.layers.empty()) return printf("no such case\n"), 1;
    const Inputs tile = MakeInputs(s, kW, kH, kW * 2 / 3, kH * 2 / 3, 1);
    Inputs in{3048, 2544, 2032, 1696};
    in.image.resize((size_t)in.w * in.h);
    in.mv.resize((size_t)in.fw * in.fh * 2);
    in.depth.resize((size_t)in.fw * in.fh);
    for (int y = 0; y < in.h; y++)
        for (int x = 0; x < in.w; x++) in.image[(size_t)y * in.w + x] = tile.image[(size_t)(y % kH) * kW + x % kW];
    for (int y = 0; y < in.fh; y++)
        for (int x = 0; x < in.fw; x++) {
            const size_t a = (size_t)y * in.fw + x, b = (size_t)(y % tile.fh) * tile.fw + x % tile.fw;
            in.mv[2 * a] = tile.mv[2 * b], in.mv[2 * a + 1] = tile.mv[2 * b + 1], in.depth[a] = tile.depth[b];
        }
    Textures t = MakeTextures(in);
    for (float f : {1.0f, 1.7f}) {
        std::vector<double> field, wms;
        for (int i = 0; i < 300; i++) {
            const int tg = warp::TimerBegin(warp::kGame, g_cl);
            for (int e = 0; e < 2; e++) warp::RecordField(g_cl, 0, e, FieldIn(in, t));
            warp::TimerEnd(warp::kGame, g_cl, tg);
            const int tc = warp::TimerBegin(warp::kComp, g_cl);
            for (int e = 0; e < 2; e++) warp::RecordWarp(g_cl, 0, e, t.image, kColour, t.rtv, in.w, in.h, f, false);
            warp::TimerEnd(warp::kComp, g_cl, tc);
            Submit(tc, tg);
            const warp::Stats st = warp::TakeStats();
            if (st.warps) wms.push_back(st.warpMs / st.warps);
            if (st.fields) field.push_back(st.fieldMs / st.fields);
        }
        auto pr = [](const char* n, std::vector<double> v) {
            std::sort(v.begin(), v.end());
            if (!v.empty()) printf("  %s: min %.3f ms, median %.3f ms (%zu samples)\n", n, v[0], v[v.size() / 2], v.size());
        };
        printf("%s, f = %.1f, both eyes:\n", s.name.c_str(), f);
        pr("field pass per pair", field);
        pr("warp per headset frame", wms);
    }
    Free(t);
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) return printf("warptest <out dir> [-only <text>] [-debug] [-d3ddebug] [-time]\n"), 1;
    const std::string dir = argv[1];
    std::string only;
    bool debugView = false, d3dDebug = false, time = false;
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-only" && i + 1 < argc) only = argv[++i];
        else if (a == "-debug") debugView = true;
        else if (a == "-d3ddebug") d3dDebug = true;
        else if (a == "-time") time = true;
    }
    CreateDirectoryA(dir.c_str(), nullptr);
    CHECK(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    CHECK(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic)));
    InitDevice(d3dDebug);
    if (!warp::Init(g_dev, kColour, g_q, g_q)) return 2;
    if (time) return Time(only);
    printf("%-18s %8s %8s %8s   (error 0..255: whole image; where the truth differs from the plain image; %% of pixels\n"
           "%-18s %8s %8s %8s    more than 30 off. In brackets: the plain, unwarped image)\n",
           "case", "all", "moving", "bad%", "", "", "", "");
    int n = 0;
    for (const Scene& s : Scenes()) {
        n++;
        if (!only.empty() && s.name.find(only) == std::string::npos) continue;
        const Inputs in = MakeInputs(s, kW, kH, kW * 2 / 3, kH * 2 / 3, n);
        const auto plain = Crop(in.image), truth = Crop(Render(s, kW, kH, s.f)), res = Crop(Warp(in, s.f, debugView));
        double e[3], p[3];
        Compare(res, truth, plain, e);
        Compare(plain, truth, plain, p);
        printf("%-18s %8.2f %8.2f %8.2f   [%.2f %.2f %.2f]\n", s.name.c_str(), e[0], e[1], e[2], p[0], p[1], p[2]);
        SavePng(dir + "\\" + s.name + "_source.png", plain, kCropW, kCropH);
        SavePng(dir + "\\" + s.name + "_truth.png", truth, kCropW, kCropH);
        SavePng(dir + "\\" + s.name + "_result.png", res, kCropW, kCropH);
    }
    warp::Shutdown();
    return 0;
}
