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
//   warptest -replay <dir> -interp -time  GPU time of the interpolation on a warp dump, for each eye, pass by pass
//   warptest <out dir> -wheel       the interpolation of a fast turning steering wheel against the exact picture
//   warptest <out dir> -head        the interpolation while only the head moves, past things close by
//   warptest - -timeline            which step between which frames the headset shows (warp::InterpAt), with checks
//   warptest <out dir> -dumptest    the screenshot key's warp dump, written by src/shot.cpp from synthetic
//                                   frames, replayed: must be bit-equal
//   warptest -replay <dir> [-out <dir>] [-crop x y w h] [-f x] [-debug] [-d3ddebug]
//                                   the real passes on the warp dump in a screenshot folder (docs/spacewarp.md)
//
// -DWARPTEST_SRC=<file> (CMake) builds the same test around another version of warp.cpp.
#include "warp.h"
#include "config.h"
#include "log.h"
#include "shot.h"

#include <windows.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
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

std::wstring g_shotDir;  // where the screenshot code under test puts its folder
const std::wstring& ProfileFolder() { return g_shotDir; }
const std::wstring& ModuleDir() { return g_shotDir; }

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
    float before = 1;                 // the rotation before t = 0: this much of omega (starts, stops)
    float squash = 1;                 // seen at a slant: y on the screen by this much

    float Angle(float t) const { return rot0 + omega * (t < 0 ? before : 1) * t; }

    V2 ToLocal(V2 p, float t) const
    {
        const float a = -Angle(t), s = 1 + growth * t;
        V2 q = p - V2{pos0.x + vel.x * t, pos0.y + vel.y * t};
        q.y /= squash;
        return {(cosf(a) * q.x - sinf(a) * q.y) / s, (sinf(a) * q.x + cosf(a) * q.y) / s};
    }
    V2 ToScreen(V2 l, float t) const
    {
        const float a = Angle(t), s = 1 + growth * t;
        return V2{pos0.x + vel.x * t, pos0.y + vel.y * t} + V2{(cosf(a) * l.x - sinf(a) * l.y) * s, (sinf(a) * l.x + cosf(a) * l.y) * s * squash};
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

Inputs MakeInputs(const Scene& s, int w, int h, int fw, int fh, int seed, float t = 0)
{
    Inputs in{w, h, fw, fh};
    in.image = Render(s, w, h, t);
    in.mv.resize((size_t)fw * fh * 2);
    in.depth.resize((size_t)fw * fh);
    // the depth and vectors are rasterised with the frame's jitter (the image, DLSS's output, is not)
    const float jx = Hash(seed, 1) - 0.5f, jy = Hash(seed, 2) - 0.5f;
    ParallelRows(fh, [&](int y) {
        for (int x = 0; x < fw; x++) {
            const V2 p = V2{(x + 0.5f + jx) * w / fw, (y + 0.5f + jy) * h / fh} - kOrigin;
            const Hit hit = Trace(s, p, t);
            V2 d{};
            if (hit.layer >= 0) d = s.layers[hit.layer].ToScreen(hit.local, t - 1) - p;  // current -> previous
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

Textures MakeTextures(const Inputs& in, DXGI_FORMAT format = kColour, int slot = 0)
{
    Textures t;
    t.image = MakeTex(in.w, in.h, format, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    t.out = MakeTex(in.w, in.h, format, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    t.mv = MakeTex(in.fw, in.fh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COPY_DEST);
    t.depth = MakeTex(in.fw, in.fh, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_STATE_COPY_DEST);
    Upload(t.image, in.image.data(), in.w, in.h, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Upload(t.mv, in.mv.data(), in.fw, in.fh, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Upload(t.depth, in.depth.data(), in.fw, in.fh, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    t.rtv = g_rtv->GetCPUDescriptorHandleForHeapStart();
    t.rtv.ptr += (SIZE_T)slot * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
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

// GPU time of RecordInterp, pass by pass (the fastest of 300 runs each, so the sum can be under the whole's fastest).
struct PassTimes {
    static constexpr UINT kMax = 64;
    ID3D12QueryHeap* heap = nullptr;
    ID3D12Resource*  rb = nullptr;
    double msPerTick = 0;
    UINT n = 0;
    std::vector<const char*> names;  // of the marks of one list
    std::vector<double> best;
    double all = 0;                  // the fastest whole
} g_pass;

void TimeInterp(const char* what, const std::function<void()>& record)
{
    PassTimes& p = g_pass;
    if (!p.heap) {
        D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, PassTimes::kMax, 0};
        g_dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&p.heap));
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, PassTimes::kMax * 8, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p.rb));
        UINT64 hz = 1;
        g_q->GetTimestampFrequency(&hz);
        p.msPerTick = 1000.0 / hz;
    }
    p.best.clear();
    std::vector<double> whole;
    warp::g_onPass = [](ID3D12GraphicsCommandList* cl, const char* name) {
        if (g_pass.n < PassTimes::kMax) cl->EndQuery(g_pass.heap, D3D12_QUERY_TYPE_TIMESTAMP, g_pass.n++), g_pass.names.push_back(name);
    };
    for (int i = 0; i < 300; i++) {
        p.n = 0, p.names.clear();
        record();
        g_cl->ResolveQueryData(p.heap, D3D12_QUERY_TYPE_TIMESTAMP, 0, p.n, p.rb, 0);
        Submit();
        const UINT64* t = nullptr;
        p.rb->Map(0, nullptr, (void**)&t);
        p.best.resize(p.n, 1e9);
        for (UINT k = 0; k + 1 < p.n; k++) p.best[k] = std::min(p.best[k], (t[k + 1] - t[k]) * p.msPerTick);
        whole.push_back((t[p.n - 1] - t[0]) * p.msPerTick);
        p.rb->Unmap(0, nullptr);
    }
    warp::g_onPass = nullptr;
    std::sort(whole.begin(), whole.end());
    printf("%s: min %.3f ms, median %.3f ms (", what, whole[0], whole[whole.size() / 2]);
    for (size_t k = 0; k < p.names.size(); k++) {  // (a pass that runs for each eye: the sum)
        if (!p.names[k]) continue;
        double sum = 0;
        bool first = true;
        for (size_t j = 0; j < p.names.size(); j++)
            if (p.names[j] && !strcmp(p.names[j], p.names[k])) sum += p.best[j], first = first && j >= k;
        if (first) printf("%s%s %.3f", k ? ", " : "", p.names[k], sum);
    }
    printf(")\n");
    fflush(stdout);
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
    // the interpolation, between two sets with the same frame and motion
    ID3D12Resource* image2 = MakeTex(in.w, in.h, kColour, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    Upload(image2, in.image.data(), in.w, in.h, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    for (int set = 0; set < 2; set++)
        for (int e = 0; e < 2; e++) warp::RecordField(g_cl, set, e, FieldIn(in, t));
    Submit();
    for (float f : {1 / 3.0f, 2 / 3.0f}) {
        char what[80];
        snprintf(what, sizeof(what), "interpolation, f = %.2f, both eyes", f);
        TimeInterp(what, [&] {
            for (int e = 0; e < 2; e++)
                if (!warp::RecordInterp(g_cl, 0, 1, e, image2, t.image, kColour, t.rtv, in.w, in.h, f, false)) printf("RecordInterp failed\n"), exit(2);
        });
    }
    image2->Release();
    Free(t);
    return 0;
}

// ---------------------------------------------------------------- the replay of a warp dump

std::wstring Wide(const std::string& s, UINT page = CP_ACP)
{
    std::wstring w(MultiByteToWideChar(page, 0, s.c_str(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(page, 0, s.c_str(), (int)s.size(), &w[0], (int)w.size());
    return w;
}

// 24-bit BGR, sRGB-encoded. mask (empty: all): 0 where there is no picture.
struct Img {
    uint32_t             w = 0, h = 0, stride = 0;
    std::vector<uint8_t> px, mask;
};

bool LoadPng(const std::wstring& path, Img& i)
{
    return SUCCEEDED(warpdump::ReadPng(g_wic, path, i.w, i.h, i.stride, i.px));
}

Img Show(const std::vector<uint32_t>& px, uint32_t w, uint32_t h, DXGI_FORMAT format)
{
    Img i;
    i.w = w, i.h = h;
    warpdump::ToBgr24((const uint8_t*)px.data(), (size_t)w * 4, w, h, warpdump::IsBgra(format), !warpdump::IsSrgb(format), i.px, i.stride);
    return i;
}

struct Quat { float x, y, z, w; };

Quat Mul(Quat a, Quat b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

// 'img' (seen from pose/tangents 'from') as seen from 'to's orientation and frustum: the head rotation
// between the two taken out (its translation is not: near surfaces keep that parallax).
Img Reproject(const Img& img, const warpdump::Eye& from, const warpdump::Eye& to)
{
    if (!memcmp(from.pose, to.pose, 16) && !memcmp(from.tan, to.tan, 16)) return img;
    const float *a = to.pose, *b = from.pose;
    const Quat q = Mul({-b[0], -b[1], -b[2], b[3]}, {a[0], a[1], a[2], a[3]});  // view 'to' -> view 'from'
    const Quat qi{-q.x, -q.y, -q.z, q.w};
    Img o;
    o.w = img.w, o.h = img.h, o.stride = img.stride;
    o.px.assign(img.px.size(), 0);
    o.mask.assign((size_t)o.w * o.h, 0);
    const float *t = to.tan, *f = from.tan;
    ParallelRows((int)o.h, [&](int y) {
        for (uint32_t x = 0; x < o.w; x++) {
            const Quat d{t[0] + (x + 0.5f) / o.w * (t[1] - t[0]), t[3] - (y + 0.5f) / o.h * (t[3] - t[2]), -1, 0};
            const Quat v = Mul(Mul(q, d), qi);
            if (v.z > -1e-4f) continue;
            const float sx = (v.x / -v.z - f[0]) / (f[1] - f[0]) * o.w - 0.5f, sy = (f[3] - v.y / -v.z) / (f[3] - f[2]) * o.h - 0.5f;
            if (!(sx >= 0 && sy >= 0 && sx <= o.w - 1.0f && sy <= o.h - 1.0f)) continue;
            const uint32_t x0 = std::min((uint32_t)sx, o.w - 2), y0 = std::min((uint32_t)sy, o.h - 2);
            const float wx = sx - x0, wy = sy - y0;
            const uint8_t* s = img.px.data() + (size_t)y0 * img.stride + x0 * 3;
            for (int k = 0; k < 3; k++)
                o.px[(size_t)y * o.stride + x * 3 + k] =
                    (uint8_t)((s[k] * (1 - wx) + s[k + 3] * wx) * (1 - wy) + (s[k + img.stride] * (1 - wx) + s[k + img.stride + 3] * wx) * wy + 0.5f);
            o.mask[(size_t)y * o.w + x] = 1;
        }
    });
    return o;
}

struct ReplayOpts {
    std::string dir, out;
    uint32_t    crop[4] = {};  // x y w h (w 0: all)
    float       f = -1;        // >= 0: instead of the captured one
    bool        debug = false;
    bool        interp = false;    // Interpolate instead of Replay
    bool        time = false;      // Interpolate: only the GPU time of each eye
    std::string score;             // Interpolate: another method's images (see there)
    float       worldScale = 1;    // the game's setting then (game units per metre)
};

struct Box { uint32_t x, y, w, h; };

Box CropBox(const ReplayOpts& o, uint32_t w, uint32_t h)
{
    if (!o.crop[2] || !o.crop[3] || o.crop[0] >= w || o.crop[1] >= h) return {0, 0, w, h};
    return {o.crop[0], o.crop[1], std::min(o.crop[2], w - o.crop[0]), std::min(o.crop[3], h - o.crop[1])};
}

// Within the crop (and b's mask): mean absolute difference (0..255), share (%) of pixels more than 30
// off on average, the largest difference of a channel.
struct Err { double mean = 0, bad = 0; int max = 0; size_t count = 0; };  // (count: bad in pixels)

Err Diff(const Img& a, const Img& b, const ReplayOpts& o)
{
    Err e;
    if (a.w != b.w || a.h != b.h) return {255, 100, 255};
    const Box c = CropBox(o, a.w, a.h);
    size_t n = 0;
    for (uint32_t y = c.y; y < c.y + c.h; y++)
        for (uint32_t x = c.x; x < c.x + c.w; x++) {
            if (!b.mask.empty() && !b.mask[(size_t)y * b.w + x]) continue;
            int d = 0;
            for (int k = 0; k < 3; k++) {
                const int v = abs((int)a.px[(size_t)y * a.stride + x * 3 + k] - (int)b.px[(size_t)y * b.stride + x * 3 + k]);
                d += v;
                e.max = std::max(e.max, v);
            }
            e.mean += d / 3.0;
            if (d > 90) e.bad++, e.count++;
            n++;
        }
    if (n) e.mean /= n, e.bad *= 100.0 / n;
    return e;
}

// The images' crops side by side.
void SaveSideBySide(const std::string& path, const std::vector<const Img*>& v, const ReplayOpts& o)
{
    const uint32_t gap = 8;
    const Box c = CropBox(o, v[0]->w, v[0]->h);
    const uint32_t w = (uint32_t)v.size() * (c.w + gap) - gap, stride = (w * 3 + 3) & ~3u;
    std::vector<uint8_t> px((size_t)stride * c.h, 255);
    for (size_t i = 0; i < v.size(); i++)
        if (v[i]->w == v[0]->w && v[i]->h == v[0]->h)
            for (uint32_t y = 0; y < c.h; y++)
                memcpy(px.data() + (size_t)y * stride + i * (c.w + gap) * 3, v[i]->px.data() + (size_t)(c.y + y) * v[i]->stride + c.x * 3, (size_t)c.w * 3);
    CHECK(warpdump::WritePng(g_wic, Wide(path), w, c.h, stride, px));
}

// One dumped pair and eye on the GPU (its field in the staging set given to LoadPair).
struct Replayed {
    ID3D12Resource *src = nullptr, *out = nullptr;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    std::vector<uint32_t> image;
    std::vector<uint8_t> field;  // as uploaded (4 halves a texel), fieldW texels a row
    uint32_t fieldW = 0;
};

bool LoadSource(const std::wstring& dir, const warpdump::Pair& p, int e, DXGI_FORMAT format, std::vector<uint32_t>& px)
{
    const warpdump::Eye& y = p.eye[e];
    Img i;
    if (!LoadPng(dir + warpdump::SrcName(p.index, e), i) || i.w != y.w || i.h != y.h) return false;
    px.resize((size_t)i.w * i.h);
    const bool bgra = warpdump::IsBgra(format);
    for (uint32_t r = 0; r < i.h; r++)
        for (uint32_t x = 0; x < i.w; x++) {
            const uint8_t* s = i.px.data() + (size_t)r * i.stride + x * 3;
            px[(size_t)r * i.w + x] = 0xff000000u | s[bgra ? 2 : 0] << 16 | s[1] << 8 | s[bgra ? 0 : 2];
        }
    return true;
}

float FromHalf(uint16_t h)
{
    const uint32_t s = (uint32_t)(h & 0x8000) << 16, e = h >> 10 & 31, m = h & 0x3ff;
    uint32_t x;
    if (e == 31) x = s | 0x7f800000 | m << 13;
    else if (e) x = s | (e + 112) << 23 | m << 13;
    else {
        float v = m / 16777216.0f;  // denormal: m * 2^-24
        return s ? -v : v;
    }
    float v;
    memcpy(&v, &x, 4);
    return v;
}

// Dumps made before the field held the rim speed have w = 1 for a rim: the speed (texels per game
// frame, at least 0.75) is put in from the field's own (head-relative) motion of the nearer texels
// around it, as the field pass takes it; a texel that is no rim by the field pass's present
// test (a surface's own gradient) gets its edge flag back. The dump's flag does not say which neighbour
// made it, so a rim is kept for any gated nearer neighbour: a few more rims than the live gate makes.
void RimSpeeds(uint8_t* px, uint32_t pitch, uint32_t w, uint32_t h)
{
    auto at = [&](int x, int y, int c) { uint16_t v; memcpy(&v, px + ((size_t)y * pitch + x) * 8 + c * 2, 2); return FromHalf(v); };
    std::vector<std::pair<size_t, float>> set;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            if (at(x, y, 3) != 1.0f) continue;
            const float vx = at(x, y, 0), vy = at(x, y, 1), iz = at(x, y, 2);
            float best = 0, edge = 0;
            for (int k = 0; k < 9; k++) {
                if (k == 4) continue;
                const int ox = std::clamp((int)x + k % 3 - 1, 0, (int)w - 1), oy = std::clamp((int)y + k / 3 - 1, 0, (int)h - 1);
                const float oz = at(ox, oy, 2);
                if (oz < iz * 0.9f) edge = 0.5f;
                if (oz <= iz * 1.002f) continue;
                const float dx = (at(ox, oy, 0) - vx) * w, dy = (at(ox, oy, 1) - vy) * h, q = dx * dx + dy * dy;
                // as the field pass: not the surface's own gradient (the 0.75 texel test is the dump's
                // own flag, from the engine's vectors, which this motion is not)
                if (q >= 2 * 2 || oz > iz * 1.03f) best = std::max(best, std::max(sqrtf(q), 0.75f));
            }
            set.push_back({((size_t)y * pitch + x) * 8 + 6, best > 0 ? best : edge});
        }
    for (const auto& s : set) {
        const uint16_t v = Half(s.second);
        memcpy(px + s.first, &v, 2);
    }
}

// views: the field pass's tanCur, tanPrev, rel (the interpolation reads them), else none.
bool LoadPair(const std::wstring& dir, const warpdump::Pair& p, int e, DXGI_FORMAT format, Replayed& r, int set = 0,
              const warp::FieldInputs* views = nullptr)
{
    const warpdump::Eye& y = p.eye[e];
    std::vector<uint8_t> field;
    if (!LoadSource(dir, p, e, format, r.image)) return printf("pair %d eye %d: no source image\n", p.index, e), false;
    if (!warpdump::ReadField(dir + warpdump::FieldName(p.index, e), y.useW, y.useH, field)) return printf("pair %d eye %d: no field\n", p.index, e), false;
    r.src = MakeTex(y.w, y.h, format, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    r.out = MakeTex(y.w, y.h, format, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    Upload(r.src, r.image.data(), y.w, y.h, 4, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    r.rtv = g_rtv->GetCPUDescriptorHandleForHeapStart();
    r.rtv.ptr += (SIZE_T)set * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_dev->CreateRenderTargetView(r.out, nullptr, r.rtv);
    // the field pass on dummies makes the field texture; then the dumped field goes into it
    Inputs in{};
    in.fw = y.texW, in.fh = y.texH;
    Textures t{};
    t.mv = MakeTex(in.fw, in.fh, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    t.depth = MakeTex(in.fw, in.fh, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    warp::FieldInputs fi = FieldIn(in, t);
    fi.mvRect[2] = fi.depthRect[2] = y.useW, fi.mvRect[3] = fi.depthRect[3] = y.useH;
    if (views) {
        memcpy(fi.tanCur, views->tanCur, 16);
        memcpy(fi.tanPrev, views->tanPrev, 16);
        memcpy(fi.rel, views->rel, 48);
    }
    const bool ok = warp::RecordField(g_cl, set, e, fi);
    Submit();
    t.mv->Release(), t.depth->Release();
    warp::FieldView v;
    if (!ok || !warp::GetField(set, e, v) || v.w != y.texW || v.h != y.texH) return printf("pair %d eye %d: no field texture\n", p.index, e), false;
    std::vector<uint8_t> all((size_t)v.w * v.h * 8);
    for (uint32_t k = 0; k < y.useH; k++) memcpy(all.data() + (size_t)k * v.w * 8, field.data() + (size_t)k * y.useW * 8, (size_t)y.useW * 8);
    RimSpeeds(all.data(), v.w, y.useW, y.useH);
    const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Upload(v.tex, all.data(), v.w, v.h, 8, rest, rest);
    r.field = std::move(all), r.fieldW = v.w;
    return true;
}

// Eye 'cur's view -> eye 'prev's (warp::FieldInputs tanCur, tanPrev, rel), as xr.cpp makes it.
warp::FieldInputs Views(const warpdump::Eye& prev, const warpdump::Eye& cur, float worldScale)
{
    warp::FieldInputs f;
    const Quat qi{-prev.pose[0], -prev.pose[1], -prev.pose[2], prev.pose[3]}, qp{prev.pose[0], prev.pose[1], prev.pose[2], prev.pose[3]};
    const Quat q = Mul(qi, {cur.pose[0], cur.pose[1], cur.pose[2], cur.pose[3]}), c{-q.x, -q.y, -q.z, q.w};
    const Quat axis[3] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    for (int j = 0; j < 3; j++) {
        const Quat v = Mul(Mul(q, axis[j]), c);
        f.rel[0][j] = v.x, f.rel[1][j] = v.y, f.rel[2][j] = v.z;
    }
    const Quat t = Mul(Mul(qi, {cur.pose[4] - prev.pose[4], cur.pose[5] - prev.pose[5], cur.pose[6] - prev.pose[6], 0}), qp);
    f.rel[0][3] = t.x * worldScale, f.rel[1][3] = t.y * worldScale, f.rel[2][3] = t.z * worldScale;
    memcpy(f.tanCur, cur.tan, 16);
    memcpy(f.tanPrev, prev.tan, 16);
    return f;
}

// Pair 2's field made the motion from pair 0 to pair 2, as seen from pair 2 ('two': 0 -> 2's views, 'v':
// 1 -> 2's): its own motion plus that of pair 1's field where the point was then (the texel of the four
// there whose distance fits best; none fits, hidden there, or not 'middle': its own motion again). What
// is continued is scaled by the measured intervals: k2 = the gap / pair 2's, k0 = the gap / pair 0's.
// Returns the share (%) of pair 2's texels without one in pair 1's field.
double TwoFrames(std::vector<uint8_t>& f2, const std::vector<uint8_t>& f1, std::vector<uint8_t>& f0, uint32_t pitch,
               uint32_t w, uint32_t h, const warp::FieldInputs& v, bool middle, float k2, float k0)
{
    std::atomic<size_t> alone{0};
    auto get = [&](const std::vector<uint8_t>& f, int x, int y, float o[4]) {
        uint16_t u[4];
        memcpy(u, f.data() + ((size_t)y * pitch + x) * 8, 8);
        for (int k = 0; k < 4; k++) o[k] = FromHalf(u[k]);
    };
    auto put = [&](std::vector<uint8_t>& f, int x, int y, const float o[4]) {
        uint16_t u[4];
        for (int k = 0; k < 4; k++) u[k] = Half(o[k]);
        memcpy(f.data() + ((size_t)y * pitch + x) * 8, u, 8);
    };
    ParallelRows((int)h, [&](int y) {
        for (int x = 0; x < (int)w; x++) {
            float a[4], b[4];
            get(f0, x, y, b);
            b[0] *= k0, b[1] *= k0;
            if (b[3] >= 0.75f) b[3] *= k0;
            put(f0, x, y, b);
            get(f2, x, y, a);
            const float ux = (x + 0.5f) / w, uy = (y + 0.5f) / h, z = 1 / std::max(a[2], 1e-6f);
            const float p[4] = {(v.tanCur[0] + (v.tanCur[1] - v.tanCur[0]) * ux) * z, (v.tanCur[3] + (v.tanCur[2] - v.tanCur[3]) * uy) * z, -z, 1};
            float q[3] = {}, m[2] = {a[0] * (k2 - 1), a[1] * (k2 - 1)};
            // (what moves fast across the view may as fast come closer: a turning wheel's rim)
            const float most = std::min(0.06f + hypotf(a[0] * (v.tanCur[1] - v.tanCur[0]), a[1] * (v.tanCur[3] - v.tanCur[2])), 0.3f);
            float best = most;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) q[i] += v.rel[i][j] * p[j];
            if (middle && q[2] < -1e-4f) {
                const float px = ((q[0] / -q[2] - v.tanPrev[0]) / (v.tanPrev[1] - v.tanPrev[0]) - a[0]) * w - 0.5f;
                const float py = ((v.tanPrev[3] - q[1] / -q[2]) / (v.tanPrev[3] - v.tanPrev[2]) - a[1]) * h - 0.5f;
                for (int k = 0; k < 4; k++) {
                    const int sx = (int)floorf(px) + (k & 1), sy = (int)floorf(py) + (k >> 1);
                    if (sx < 0 || sy < 0 || sx >= (int)w || sy >= (int)h) continue;
                    get(f1, sx, sy, b);
                    const float d = fabsf(b[2] * -q[2] - 1);
                    if (d >= 0.06f && hypotf(b[0] - a[0], b[1] - a[1]) > 0.6f * hypotf(a[0], a[1])) continue;
                    if (d < best) best = d, m[0] = b[0], m[1] = b[1];
                }
            }
            if (best == most) alone++;
            a[0] += m[0], a[1] += m[1];
            if (a[3] >= 0.75f) a[3] *= k2;
            put(f2, x, y, a);
        }
    });
    return 100.0 * alone / ((double)w * h);
}

// Every captured frame and pair of the dump. worst: the largest difference between a captured image and
// its replay (-1: a frame could not be replayed). Returns main's exit code.
int Replay(const ReplayOpts& o, int* worst)
{
    const std::wstring dir = Wide(o.dir) + L"\\";
    warpdump::Dump d;
    *worst = 0;
    int compared = 0, wanted = 0;  // captured eye images
    if (!warpdump::ReadHeader(dir, d)) return printf("no readable warp.txt in %s\n", o.dir.c_str()), 2;
    for (const warpdump::Frame& fr : d.frames)
        if (fr.interp) warp::WantInterp(true);
    if (!warp::Init(g_dev, d.format, g_q, g_q)) return 2;
    CreateDirectoryA(o.out.c_str(), nullptr);
    printf("%d pairs, %d frames, format %d\n", (int)d.pairs.size(), (int)d.frames.size(), (int)d.format);
    printf("errors: mean (0..255), %% of pixels more than 30 off, largest\n");
    auto pr = [](const char* what, const Err& e) { printf("    %-34s %8.3f %7.3f%% %4d\n", what, e.mean, e.bad, e.max); };
    for (const warpdump::Frame& fr : d.frames) {
        wanted += 2;
        if (fr.pair < 0) printf("frame %d: its pair is not in the dump, not replayed\n", fr.number);
    }
    for (const warpdump::Pair& p : d.pairs) {
        const warpdump::Pair* next = nullptr;
        for (const warpdump::Pair& n : d.pairs)
            if (n.frame == p.frame + 1) next = &n;
        printf("pair %d: game frame %llu, interval %.2f ms (measured %.2f)", p.index, (unsigned long long)p.frame, p.dtGame * 1000, p.dtRaw * 1000);
        if (next && p.dtRaw > 0) printf(", the next frame's measured %.2f ms: f = %.3f of this field", next->dtRaw * 1000, next->dtRaw / p.dtRaw);
        printf(next ? "\n" : ", no next pair\n");
        for (int e = 0; e < 2; e++) {
            const char* eye = e ? "right" : "left";
            const warpdump::Eye& y = p.eye[e];
            Replayed r;
            if (!LoadPair(dir, p, e, d.format, r)) {
                if (r.src) r.src->Release();
                if (r.out) r.out->Release();
                *worst = -1;
                continue;
            }
            auto run = [&](float f, bool debug) {
                if (!warp::RecordWarp(g_cl, 0, e, r.src, d.format, r.rtv, y.w, y.h, f, debug)) printf("RecordWarp failed\n"), exit(2);
                Submit();
                return Show(Download(r.out, y.w, y.h), y.w, y.h, d.format);
            };
            const Img src = Show(r.image, y.w, y.h, d.format);
            Img truth;
            std::vector<uint32_t> npx;
            if (next && next->eye[e].w == y.w && next->eye[e].h == y.h && LoadSource(dir, *next, e, d.format, npx)) {
                const warpdump::Eye& ny = next->eye[e];
                float dot = 0, mm = 0;
                for (int k = 0; k < 4; k++) dot += y.pose[k] * ny.pose[k];
                for (int k = 4; k < 7; k++) mm += (y.pose[k] - ny.pose[k]) * (y.pose[k] - ny.pose[k]);
                printf("  %s: head to the next pair %.3f deg (taken out of the truth), %.1f mm (not)\n", eye,
                       2 * acosf(std::min(1.0f, fabsf(dot))) * 57.29578f, sqrtf(mm) * 1000);
                truth = Reproject(Show(npx, y.w, y.h, d.format), ny, y);
            } else {
                printf("  %s:\n", eye);
            }
            // f = 0 against the pair's own image; f = 1 (or -f) against the next pair's
            pr("f = 0 / its own image", Diff(run(0, false), src, o));
            const float tf = o.f >= 0 ? o.f : 1.0f;
            const Img w = run(tf, o.debug);
            std::vector<const Img*> panels = {&src, &w};
            if (truth.w) {
                char t[64];
                snprintf(t, sizeof(t), "f = %.3f / the next pair's image", tf);
                if (!o.debug) pr(t, Diff(w, truth, o));
                pr("  (not warped / the next pair's)", Diff(src, truth, o));
                panels.push_back(&truth);
            }
            SaveSideBySide(o.out + "\\pair" + std::to_string(p.index) + "_" + eye + "_source_warped_truth.png", panels, o);
            for (const warpdump::Frame& fr : d.frames) {
                if (fr.pair != p.index) continue;
                Img game;
                if (!LoadPng(dir + warpdump::FrameName(fr.number, e, fr.warped[e]), game)) {
                    printf("    frame %d: no captured image\n", fr.number);
                    *worst = -1;
                    continue;
                }
                const bool same = o.f < 0 && (!o.debug || fr.debug);  // the captured frame itself
                const float f = o.f >= 0 ? o.f : fr.f[e];
                Img re;
                if (fr.warped[e] && fr.interp && o.f < 0 && !o.debug) {
                    // between its two pairs, as in the game (sets 1 and 2)
                    const warpdump::Pair* q = nullptr;
                    for (const warpdump::Pair& x : d.pairs)
                        if (x.index == fr.prev) q = &x;
                    const warp::FieldInputs v = q ? Views(q->eye[e], y, d.worldScale > 0 ? d.worldScale : o.worldScale) : warp::FieldInputs{};
                    Replayed a, b;
                    if (q && LoadPair(dir, *q, e, d.format, a, 1) && LoadPair(dir, p, e, d.format, b, 2, &v)) {
                        if (!warp::RecordInterp(g_cl, 1, 2, e, a.src, b.src, d.format, r.rtv, y.w, y.h, f, false)) printf("RecordInterp failed\n"), exit(2);
                        Submit();
                        re = Show(Download(r.out, y.w, y.h), y.w, y.h, d.format);
                    }
                    for (Replayed* x : {&a, &b}) {
                        if (x->src) x->src->Release();
                        if (x->out) x->out->Release();
                    }
                    if (!re.w) {
                        printf("    frame %d: the pair before its own is not in the dump, not replayed\n", fr.number);
                        continue;
                    }
                } else {
                    re = fr.warped[e] || o.f >= 0 ? run(f, o.debug || fr.debug) : src;
                }
                const Err g = Diff(re, game, o);
                char t[64];
                snprintf(t, sizeof(t), "frame %d (%s, f = %.3f) / in game", fr.number, !fr.warped[e] ? "plain" : fr.interp ? "interpolated" : "warped", f);
                pr(t, g);
                if (same) compared++;
                if (same && *worst >= 0) *worst = std::max(*worst, g.max);
                panels = {&src, &game, &re};
                if (truth.w) {
                    panels.push_back(&truth);
                    if (!o.debug && !fr.debug) pr("  / the next pair's image", Diff(re, truth, o));
                }
                SaveSideBySide(o.out + "\\frame" + std::to_string(fr.number) + "_" + eye + "_source_game_replay" + (truth.w ? "_truth" : "") + ".png", panels, o);
            }
            r.src->Release(), r.out->Release();
        }
    }
    if (o.f < 0 && !o.debug) {
        printf("%d of %d captured eye images compared: ", compared, wanted);
        if (*worst < 0) printf("parts of the dump are missing\n");
        else if (!compared) printf("nothing to reproduce\n");
        else if (*worst == 0) printf("reproduced exactly\n");
        else printf("reproduced up to %d / 255\n", *worst);
    }
    return *worst < 0 ? 2 : 0;
}

// -interp: the interpolation between two game frames, left out of the game so far, on the dump.
// 1. Pair 1 is the truth ("middle"): what pairs 0 and 2 give at its time, and pair 0 extrapolated to it, are
//    turned to pair 1's orientation (its image is not resampled) and compared with it. The gap is twice
//    the one in play: the hard case. Another method is scored the same way: its images in
//    <score>\\middle_<left|right>.png, the size of the source images, as seen from pair 1's eye.
// 2. As in play: between pairs n-1 and n at the headset frames' steps, next to the present warp of n-1
//    by as much. There is no truth for these; f = 0 and 1 must be the two images exactly.
int Interpolate(const ReplayOpts& o)
{
    const std::wstring dir = Wide(o.dir) + L"\\";
    warpdump::Dump d;
    if (!warpdump::ReadHeader(dir, d)) return printf("no readable warp.txt in %s\n", o.dir.c_str()), 2;
    if (d.pairs.size() < 3 || d.pairs[1].frame != d.pairs[0].frame + 1 || d.pairs[2].frame != d.pairs[1].frame + 1)
        return printf("needs three successive pairs\n"), 2;
    warp::WantInterp(true);
    if (!warp::Init(g_dev, d.format, g_q, g_q)) return 2;
    CreateDirectoryA(o.out.c_str(), nullptr);
    auto pr = [](const char* what, const Err& e) { printf("    %-34s %8.3f %7.3f%% %4d\n", what, e.mean, e.bad, e.max); };
    printf("worldScale %.3f (not in the dump: -worldscale)\n", o.worldScale);
    bool exact = true;
    for (int e = 0; e < 2; e++) {
        const std::string eye = e ? "right" : "left";
        const warpdump::Eye& y = d.pairs[1].eye[e];
        Replayed r[3];
        bool ok = true;
        for (int i = 0; i < 3 && ok; i++) {
            const warp::FieldInputs v = Views(d.pairs[i ? i - 1 : 0].eye[e], d.pairs[i].eye[e], o.worldScale);
            ok = LoadPair(dir, d.pairs[i], e, d.format, r[i], i, &v) && d.pairs[i].eye[e].w == y.w && d.pairs[i].eye[e].h == y.h;
        }
        auto done = [&] {
            for (Replayed& x : r) {
                if (x.src) x.src->Release();
                if (x.out) x.out->Release();
            }
        };
        if (!ok) return done(), printf("%s: pairs missing or of different sizes\n", eye.c_str()), 2;
        Img src[3];
        for (int i = 0; i < 3; i++) src[i] = Show(r[i].image, y.w, y.h, d.format);
        auto show = [&] { return Submit(), Show(Download(r[0].out, y.w, y.h), y.w, y.h, d.format); };
        auto extra = [&](int i, float f) {
            if (!warp::RecordWarp(g_cl, i, e, r[i].src, d.format, r[0].rtv, y.w, y.h, f, false)) printf("RecordWarp failed\n"), exit(2);
            return show();
        };
        auto inter = [&](int a, int b, float f) {
            if (!warp::RecordInterp(g_cl, a, b, e, r[a].src, r[b].src, d.format, r[0].rtv, y.w, y.h, f, o.debug)) printf("RecordInterp failed\n"), exit(2);
            return show();
        };
        if (o.time) {  // this eye alone (the two eyes' times add up)
            for (int n = 1; n < 3; n++)
                for (float f : {1 / 3.0f, 2 / 3.0f}) {
                    char what[80];
                    snprintf(what, sizeof(what), "%s eye, pairs %d-%d, f = %.2f", eye.c_str(), n - 1, n, f);
                    TimeInterp(what, [&] {
                        if (!warp::RecordInterp(g_cl, n - 1, n, e, r[n - 1].src, r[n].src, d.format, r[0].rtv, y.w, y.h, f, false)) printf("RecordInterp failed\n"), exit(2);
                    });
                }
            done();
            continue;
        }
        printf("%s: errors: mean (0..255), %% of pixels more than 30 off, largest\n", eye.c_str());
        for (int n = 1; n < 3; n++) {
            const Err e0 = Diff(inter(n - 1, n, 0), src[n - 1], o), e1 = Diff(inter(n - 1, n, 1), src[n], o);
            if (!o.debug && (e0.max || e1.max)) exact = false;
            pr(("pairs " + std::to_string(n - 1) + ", " + std::to_string(n) + ": f = 0 / the first").c_str(), e0);
            pr("              f = 1 / the second", e1);
            const int steps = d.pairs[n].dtRaw > 0.0275f ? 3 : 2;
            std::vector<Img> im;
            for (int k = 1; k < steps; k++) {
                const float f = o.f >= 0 ? o.f : (float)k / steps;
                im.push_back(extra(n - 1, f));
                im.push_back(inter(n - 1, n, f));
            }
            std::vector<const Img*> panels = {&src[n - 1]};
            for (size_t k = 0; k < im.size(); k += 2) panels.push_back(&im[k]);
            for (size_t k = 1; k < im.size(); k += 2) panels.push_back(&im[k]);
            panels.push_back(&src[n]);
            SaveSideBySide(o.out + "\\play" + std::to_string(n - 1) + std::to_string(n) + "_" + eye + "_first_extrapolated_interpolated_second.png", panels, o);
        }
        // the middle: pair 1's image is the truth
        const float t1 = (float)d.pairs[1].dtRaw, t2 = (float)d.pairs[2].dtRaw, f = t1 / (t1 + t2);
        const Img ex = Reproject(extra(0, t1 / (float)d.pairs[0].dtRaw), d.pairs[0].eye[e], y);
        const warp::FieldInputs v12 = Views(y, d.pairs[2].eye[e], o.worldScale), v02 = Views(d.pairs[0].eye[e], d.pairs[2].eye[e], o.worldScale);
        // The first run has the whole motion 0 -> 2, as the engine would give it for a gap this long: the chord,
        // as in play. The second has only pair 2's field, continued: it reads nothing of pair 1, but half of
        // it is where pair 2's texels truly were then, so it has no chord error: an optimistic bound.
        const std::vector<uint8_t> f0 = r[0].field, f2 = r[2].field;
        Img in[2];
        for (int k = 0; k < 2; k++) {
            r[0].field = f0, r[2].field = f2;
            const double alone = TwoFrames(r[2].field, r[1].field, r[0].field, r[0].fieldW, y.useW, y.useH, v12, k == 0, (t1 + t2) / t2, (t1 + t2) / (float)d.pairs[0].dtRaw);
            if (k == 0) printf("  fields 2 + 1: %.1f%% of the texels have no match in pair 1's field (hidden there): pair 2's continued\n", alone);
            Replayed two;
            if (!LoadPair(dir, d.pairs[2], e, d.format, two, 2, &v02)) return done(), 2;  // (the field again, with these views)
            two.src->Release(), two.out->Release();
            for (int i : {0, 2}) {
                warp::FieldView v;
                warp::GetField(i, e, v);
                const D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                Upload(v.tex, r[i].field.data(), v.w, v.h, 8, rest, rest);
            }
            in[k] = Reproject(inter(0, 2, f), d.pairs[2].eye[e], y);
        }
        Img blend = Reproject(src[0], d.pairs[0].eye[e], y);
        Img last = Reproject(src[2], d.pairs[2].eye[e], y);
        for (size_t k = 0; k < blend.px.size() && k < last.px.size(); k++) blend.px[k] = (uint8_t)((blend.px[k] + last.px[k] + 1) / 2);
        // every method is scored over the pixels that pairs 0 and 2 both see
        std::vector<uint8_t> both((size_t)y.w * y.h, 1);
        for (const auto* m : {&blend.mask, &last.mask})
            for (size_t k = 0; k < m->size(); k++) both[k] &= (*m)[k];
        auto score = [&](Img i) { return i.mask = both, Diff(src[1], i, o); };
        printf("  middle (pair 1 from pairs 0 and 2, f = %.3f):\n", f);
        auto prc = [&](const char* what, const Err& e) { printf("    %-34s %8.3f %7.3f%% %4d  (%zu pixels)\n", what, e.mean, e.bad, e.max, e.count); };
        prc("pair 0 not warped", score(Reproject(src[0], d.pairs[0].eye[e], y)));
        prc("pairs 0 and 2 blended 50/50", score(blend));
        prc("extrapolated from pair 0", score(ex));
        prc("interpolated, fields 2 + 1", score(in[0]));
        prc("interpolated, field 2 continued", score(in[1]));
        std::vector<const Img*> panels = {&src[1], &blend, &ex, &in[0], &in[1]};
        Img other;
        if (!o.score.empty()) {
            if (LoadPng(Wide(o.score) + L"\\middle_" + Wide(eye) + L".png", other) && other.w == y.w && other.h == y.h) {
                prc("the other method", score(other));
                panels.push_back(&other);
            } else {
                printf("    no middle_%s.png of %u x %u in %s\n", eye.c_str(), y.w, y.h, o.score.c_str());
            }
        }
        SaveSideBySide(o.out + "\\middle_" + eye + "_truth_blended_extrapolated_interpolated_continued" + (other.w ? "_other" : "") + ".png", panels, o);
        done();
    }
    if (!o.debug && !o.time) printf(exact ? "f = 0 and f = 1 are the two images exactly\n" : "f = 0 or f = 1 is NOT its image\n");
    warp::Shutdown();
    return exact ? 0 : 1;
}

// Head rotation in Reproject: turned left by 10 degrees, what is straight ahead is at tan 10 deg right.
bool ReprojectTest()
{
    Img i;
    i.w = 400, i.h = 300, i.stride = 1200;
    i.px.resize((size_t)i.stride * i.h);
    for (uint32_t y = 0; y < i.h; y++)
        for (uint32_t x = 0; x < i.w; x++) i.px[(size_t)y * i.stride + x * 3] = (uint8_t)(x / 2), i.px[(size_t)y * i.stride + x * 3 + 1] = (uint8_t)(y / 2);
    warpdump::Eye a, b;
    const float tan[4] = {-1, 1, -0.75f, 0.75f}, ang = 10 / 57.29578f;
    memcpy(a.tan, tan, 16);
    memcpy(b.tan, tan, 16);
    a.pose[3] = 1;
    b.pose[1] = sinf(ang / 2), b.pose[3] = cosf(ang / 2);
    const Img r = Reproject(i, b, a);
    const size_t c = (size_t)150 * r.stride + 200 * 3;
    const float want = (tanf(ang) + 1) / 2 * 400 / 2;
    // pitched up: what is straight ahead is below the middle
    b.pose[0] = sinf(ang / 2), b.pose[1] = 0;
    const Img u = Reproject(i, b, a);
    const float wantY = (0.75f + tanf(ang)) / 1.5f * 300 / 2;
    return fabsf(r.px[c] - want) < 2 && fabsf(r.px[c + 1] - 75.0f) < 2 && fabsf(u.px[c] - 100.0f) < 2 && fabsf(u.px[c + 1] - wantY) < 2;
}

// The dump as src/shot.cpp writes it, from synthetic frames (3 game pairs, 5 headset frames, lists that
// are not submitted), then its replay: bit-equal.
int DumpTest(const std::string& dir)
{
    if (!ReprojectTest()) return printf("FAILED: the reprojection of the truth\n"), 1;
    g_shotDir = Wide(dir) + L"\\";
    int bad = 0;
    for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB}) {
        printf("--- format %d\n", (int)format);
        warp::WantInterp(true);
        if (!warp::Init(g_dev, format, g_q, g_q)) return 2;
        Textures t[3][2];
        ID3D12Resource* out[2];
        D3D12_CPU_DESCRIPTOR_HANDLE rtv[2];
        const std::vector<Scene> scenes = Scenes();
        for (int p = 0; p < 3; p++)
            for (int e = 0; e < 2; e++) {
                const Inputs in = MakeInputs(scenes[e ? 2 : 0], kW, kH, kW * 2 / 3, kH * 2 / 3, 1 + p, (float)p);
                t[p][e] = MakeTextures(in, format, e);
                warp::FieldInputs fi = FieldIn(in, t[p][e]);
                // (the views as the dump's poses and tangents below: the interpolated frame's replay makes them from those)
                fi.mvTexW += 37, fi.mvTexH += 11;  // (an extent smaller than the texture)
                if (!warp::RecordField(g_cl, p, e, fi)) return printf("RecordField failed\n"), 2;
            }
        Submit();
        shot::Target eyes[2], none;
        shot::WarpTargets wt;
        wt.format = format;
        wt.fieldW = kW * 2 / 3, wt.fieldH = kH * 2 / 3;
        for (int e = 0; e < 2; e++) {
            out[e] = t[0][e].out;
            rtv[e] = g_rtv->GetCPUDescriptorHandleForHeapStart();
            rtv[e].ptr += (SIZE_T)e * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            g_dev->CreateRenderTargetView(out[e], nullptr, rtv[e]);
            eyes[e].desc = out[e]->GetDesc();
            eyes[e].format = format;
            warp::FieldView v;
            if (!warp::GetField(0, e, v)) return 2;
            wt.src[e] = t[0][e].image->GetDesc();
            wt.field[e] = v.tex->GetDesc();
            wt.maxWarp = v.maxWarp;
        }
        std::string where;
        if (!shot::Start(g_dev, true, eyes, none, none, 4, &wt, where)) return printf("shot::Start: %s\n", where.c_str()), 2;
        for (int i = 0; i < 1000 && !shot::Recording(); i++) Sleep(10);
        std::vector<shot::WarpFrame> given;
        for (int h = 0; h < 5; h++) {
            for (int attempt = h == 0 || h == 1 || h == 4 ? 0 : 1; attempt < 2; attempt++) {
                const bool two = h == 0 && attempt == 0;  // (not submitted, with two new pairs)
                const int p = two ? 1 : h / 2;
                const float f = two ? 0.5f : h & 1 ? (h == 1 ? 0.4567f : 0.3333f) : 0;
                const bool interp = two || h == 3;  // between pairs 0 and 1 (spacewarpInterp), the others pushed on
                const bool warped[2] = {f > 0, f > 0};
                shot::WarpFrame w;
                w.pair.frame = 1000 + p, w.pair.seq = 5 + p, w.pair.displayTime = 123456789012345 + p * 22222222ll;
                w.pair.dtGame = 0.0222f, w.pair.dtRaw = 0.0221234567;
                w.displayTime = 123456789012345 + h * 11111111ll;
                w.interp = interp;
                if (interp) w.prev = w.pair, w.prev.frame--, w.prev.seq--;
                for (int e = 0; e < 2; e++) {
                    warp::FieldView v;
                    if (!warp::GetField(p, e, v)) return 2;
                    w.f[e] = f;
                    w.src[e] = t[p][e].image;
                    w.field[e] = v.tex;
                    warpdump::Eye& y = w.pair.eye[e];
                    y.useW = v.useW, y.useH = v.useH, y.texW = v.w, y.texH = v.h;
                    y.pose[3] = 1, y.pose[4] = 0.0321f;
                    const float tan[4] = {-1, 1, -1, 1};
                    memcpy(y.tan, tan, 16);
                    if (interp) {
                        warp::FieldView pv;
                        if (!warp::GetField(p - 1, e, pv)) return 2;
                        w.prevSrc[e] = t[p - 1][e].image;
                        w.prevField[e] = pv.tex;
                        w.prev.eye[e] = w.pair.eye[e];
                        if (!warp::RecordInterp(g_cl, p - 1, p, e, w.prevSrc[e], w.src[e], format, rtv[e], kW, kH, f, false))
                            return printf("RecordInterp failed\n"), 2;
                    } else if (f > 0) {
                        if (!warp::RecordWarp(g_cl, p, e, w.src[e], format, rtv[e], kW, kH, f, false)) return printf("RecordWarp failed\n"), 2;
                    } else {
                        Barrier(w.src[e], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        Barrier(out[e], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
                        g_cl->CopyResource(out[e], w.src[e]);
                        Barrier(w.src[e], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        Barrier(out[e], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    }
                }
                ID3D12Resource* const img[4] = {out[0], out[1], nullptr, nullptr};
                shot::Record(g_cl, img, warped, &w);
                if (attempt == 0) {  // not submitted: taken again
                    CHECK(g_cl->Close());
                    CHECK(g_alloc->Reset());
                    CHECK(g_cl->Reset(g_alloc, nullptr));
                    shot::Submitted(nullptr, 0);
                } else {
                    Submit();
                    shot::Submitted(g_fence, g_val);
                    given.push_back(w);
                }
            }
        }
        for (int i = 0; i < 6000 && shot::Busy(); i++) Sleep(10);
        if (shot::Busy()) return printf("FAILED: the burst does not end\n"), 1;
        Sleep(200);  // (the worker's last steps)
        while (!where.empty() && where.back() == '\\') where.pop_back();
        {  // (UTF-8; the replay's paths are in the code page, as from the command line)
            const std::wstring w = Wide(where, CP_UTF8);
            where.assign(WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr), '\0');
            WideCharToMultiByte(CP_ACP, 0, w.c_str(), (int)w.size(), &where[0], (int)where.size(), nullptr, nullptr);
        }
        ReplayOpts o;
        o.dir = where;
        o.out = where + "\\replay";
        int worst = -1;
        if (Replay(o, &worst) || worst != 0) printf("FAILED: the replay is not bit-equal (%d)\n", worst), bad++;
        warpdump::Dump d;
        warpdump::ReadHeader(Wide(where) + L"\\", d);
        bool same = d.pairs.size() == 3 && d.frames.size() == 4 && d.format == format && d.maxWarp == wt.maxWarp;
        for (size_t i = 0; same && i < 3; i++) {
            const warpdump::Pair &a = d.pairs[i], &b = given[2 * i].pair;
            same = a.index == (int)i && a.frame == b.frame && a.seq == b.seq && a.displayTime == b.displayTime &&
                   fabs(a.dtGame - b.dtGame) < 1e-9 && fabs(a.dtRaw - b.dtRaw) < 1e-9;
            for (int e = 0; same && e < 2; e++)
                same = !memcmp(a.eye[e].pose, b.eye[e].pose, 28) && !memcmp(a.eye[e].tan, b.eye[e].tan, 16) && a.eye[e].useW == b.eye[e].useW &&
                       a.eye[e].useH == b.eye[e].useH && a.eye[e].texW == b.eye[e].texW && a.eye[e].texH == b.eye[e].texH && a.eye[e].w == kW && a.eye[e].h == kH;
        }
        for (size_t i = 0; same && i < 4; i++)
            same = d.frames[i].number == (int)i + 1 && d.frames[i].pair == (int)i / 2 && d.frames[i].displayTime == given[i].displayTime &&
                   d.frames[i].warped[0] == (given[i].f[0] > 0) && d.frames[i].f[0] == given[i].f[0] && d.frames[i].f[1] == given[i].f[1] &&
                   d.frames[i].interp == (i == 3) && d.frames[i].prev == (i == 3 ? 0 : -1);
        if (!same) printf("FAILED: the header differs from what was recorded\n"), bad++;
        for (auto& x : t)
            for (Textures& y : x) Free(y);
    }
    printf(bad ? "dump test: FAILED\n" : "dump test: OK (bit-equal in every format)\n");
    return bad ? 1 : 0;
}

} // namespace

// The frame lock's clock without a game: frames start at slots, are shown D headset frames later (or when ready),
// and the content time shown (frame n is made at its slot) must move on one headset frame per headset frame, hold
// where the next frame is late, never go back, never pass the newest frame, and lag by no more than planned.
int Timeline()
{
    struct Game { const char* name; std::vector<int> slots, late; std::vector<int> n; int d; };
    auto steady = [](int n, int frames) { std::vector<int> s; for (int i = 0; i < frames; i++) s.push_back(i * n); return s; };
    const Game games[] = {
        {"30 fps", steady(3, 6), {}, {3}, 4},
        {"45 fps", steady(2, 8), {}, {2}, 4},
        {"90 fps", steady(1, 8), {}, {1}, 2},
        {"22.5 fps", steady(4, 5), {}, {4}, 8},
        {"30, frame 3 ready 2 late", steady(3, 6), {0, 0, 0, 2}, {3}, 4},
        {"30, a slot overrun", {0, 3, 6, 10, 13, 16}, {}, {3}, 4},
        {"30 -> 45", {0, 3, 6, 8, 10, 12, 14}, {}, {3, 3, 3, 2, 2, 2, 2}, 4},
        {"45 -> 30", {0, 2, 4, 7, 10, 13}, {}, {2, 2, 2, 3, 3, 3}, 4},
    };
    const double period = 1e9 / 90;
    int bad = 0;
    for (const Game& g : games) {
        const int count = (int)g.slots.size();
        auto nOf = [&](int k) { return g.n[std::min<size_t>(k, g.n.size() - 1)]; };
        printf("%-26s", g.name);
        double last = -1;
        std::string why;
        for (int tick = g.slots[1] + g.d; tick < g.slots[count - 1] + g.d + nOf(count - 1); tick++) {
            int k = 1;
            for (int i = 1; i < count; i++)
                if (tick >= g.slots[i] + g.d + (i < (int)g.late.size() ? g.late[i] : 0)) k = i;
            const double jitter = (tick % 3 - 1) * 0.02 * period;  // (the predicted times wander a little)
            const warp::InterpStep s = warp::InterpAt((tick - g.slots[k] - g.d) * period + jitter, (g.slots[k] - g.slots[k - 1]) * period,
                                                      nOf(k) * period, period);
            const double shown = g.slots[k - 1] + (g.slots[k] - g.slots[k - 1]) * (double)s.f;  // (headset frames)
            printf(" %.2f%s", shown, s.own ? "*" : "");
            if (shown > g.slots[k] + 1e-6) why = "past the newest frame";
            if (shown < last - 0.05) why = "goes back";
            if (s.f <= 0 || s.f > 1 || s.own != (s.f == 1)) why = "f out of range";
            const bool rateHeld = g.n.size() == 1 && g.late.empty() && strcmp(g.name, "30, a slot overrun");
            if (rateHeld && last >= 0 && fabs(shown - last - 1) > 0.06) why = "uneven";
            if (rateHeld && fabs(tick - g.d - shown - (nOf(k) - 1)) > 0.06) why = "not the planned delay";
            last = shown;
        }
        printf(why.empty() ? "  ok\n" : "  FAILED: %s\n", why.c_str());
        bad += !why.empty();
    }
    printf("(content time in headset frames; *: the game frame's own image)\ntimeline: %s\n", bad ? "FAILED" : "OK");
    return bad ? 1 : 0;
}

// A steering wheel (rim, three spokes, a hub with a mark) over moving ground, interpolated against the exact
// picture: turning steadily, starting and stopping within one game frame, as at the steering stops.
int Wheel(const std::string& dir)
{
    warp::WantInterp(true);
    if (!warp::Init(g_dev, kColour, g_q, g_q)) return 2;
    CreateDirectoryA(dir.c_str(), nullptr);
    printf("error (0..255) and %% of pixels more than 30 off, over the case: interpolated | 50/50 blend\n");
    int bad = 0;
    const struct { const char* name; float before, now; } kinds[] = {{"steady", 1, 1}, {"starts", 0, 1}, {"stops", 1, 0}};
    for (float deg : {20.0f, 40.0f, 60.0f})
        for (const auto& kind : kinds) {
            Layer w;
            w.inside = [](V2 p) {
                const float r = hypotf(p.x, p.y);
                if (r < 42 || (r > 148 && r < 168)) return true;
                if (r >= 168) return false;
                for (int k = 0; k < 3; k++) {
                    const float a = 0.5f + k * 2.0944f;
                    if (p.x * cosf(a) + p.y * sinf(a) > 0 && fabsf(-p.x * sinf(a) + p.y * cosf(a)) < 8) return true;
                }
                return false;
            };
            w.colour = [](V2 p) {
                const float r = hypotf(p.x, p.y);
                if (r < 34) return p.x > 4 && fabsf(p.y) < 9 ? V3{0.05f, 0.05f, 0.05f} : V3{0.65f, 0.7f, 0.75f};
                return V3{0.04f, 0.04f, 0.05f};
            };
            w.iz = [](V2) { return 1.6f; };
            w.pos0 = {300, 225};
            w.rot0 = 0.3f;
            w.squash = 0.88f;
            // omega: the motion n-1 -> n (t 0 -> 1); before: that of the game frame before, in parts of it
            const float turn = deg / 57.29578f;
            w.omega = kind.now ? turn : 1e-6f;
            w.before = kind.now ? kind.before : turn / 1e-6f;
            const Scene s{"wheel", 1, {GroundLayer(0.2f, {9, 3}), w}};
            Textures t[2];
            for (int i = 0; i < 2; i++) {
                const Inputs in = MakeInputs(s, kW, kH, kW * 2 / 3, kH * 2 / 3, 1 + i, (float)i);
                t[i] = MakeTextures(in, kColour, i);
                if (!warp::RecordField(g_cl, i, 0, FieldIn(in, t[i]))) return printf("RecordField failed\n"), 2;
                Submit();
            }
            const auto a = Render(s, kW, kH, 0), b = Render(s, kW, kH, 1);
            auto blend = a;
            for (size_t i = 0; i < blend.size(); i++) blend[i] = ((a[i] >> 1) & 0x7f7f7f7f) + ((b[i] >> 1) & 0x7f7f7f7f);
            printf("%2.0f degrees, %s:", deg, kind.name);
            for (float f : {1 / 3.0f, 0.5f, 2 / 3.0f}) {
                if (!warp::RecordInterp(g_cl, 0, 1, 0, t[0].image, t[1].image, kColour, t[1].rtv, kW, kH, f, false)) return printf("RecordInterp failed\n"), 2;
                Submit();
                const auto res = Crop(Download(t[1].out, kW, kH)), truth = Crop(Render(s, kW, kH, f));
                double e[3], m[3];
                Compare(res, truth, truth, e);
                Compare(Crop(blend), truth, truth, m);
                printf("   f %.2f: %5.2f %5.2f%% | %5.2f %5.2f%%", f, e[0], e[2], m[0], m[2]);
                if (e[0] > 2 || e[2] > 1.5) bad++;
                const std::string name = dir + "\\wheel" + std::to_string((int)deg) + "_" + kind.name + "_" + std::to_string((int)(f * 100));
                SavePng(name + "_truth.png", truth, kCropW, kCropH);
                SavePng(name + "_interpolated.png", res, kCropW, kCropH);
            }
            printf("\n");
            for (Textures& x : t) Free(x);
        }
    printf(bad ? "wheel: FAILED (%d pictures too far off)\n" : "wheel: OK\n", bad);
    return bad ? 1 : 0;
}

// Nothing moves but the head, sideways, past bars close by: every image is n's, as it is seen from there. What the bars
// hid in n-1 must come from n alone.
int Head(const std::string& dir)
{
    warp::WantInterp(true);
    if (!warp::Init(g_dev, kColour, g_q, g_q)) return 2;
    CreateDirectoryA(dir.c_str(), nullptr);
    printf("error (0..255) and %% of pixels more than 30 off, over the case: interpolated | 50/50 blend\n");
    int bad = 0;
    for (float step : {0.005f, 0.02f}) {  // (m per game frame)
        auto vel = [&](float iz) { return V2{-step * iz * kW / 2, 0}; };
        Layer w;
        w.inside = [](V2 p) { return fabsf(fmodf(p.x + 1000, 160) - 80) < 24; };
        w.colour = [](V2) { return V3{0.9f, 0.1f, 0.1f}; };
        w.iz = [](V2) { return 2.0f; };
        w.pos0 = {300, 225};
        w.vel = vel(2);
        const Scene s{"head", 1, {GroundLayer(0.2f, vel(0.2f)), w}};
        Textures t[2];
        for (int i = 0; i < 2; i++) {
            const Inputs in = MakeInputs(s, kW, kH, kW * 2 / 3, kH * 2 / 3, 1 + i, (float)i);
            t[i] = MakeTextures(in, kColour, i);
            warp::FieldInputs v = FieldIn(in, t[i]);
            v.rel[0][3] = step;
            if (!warp::RecordField(g_cl, i, 0, v)) return printf("RecordField failed\n"), 2;
            Submit();
        }
        const auto a = Render(s, kW, kH, 0), b = Render(s, kW, kH, 1);
        auto blend = a;
        for (size_t i = 0; i < blend.size(); i++) blend[i] = ((a[i] >> 1) & 0x7f7f7f7f) + ((b[i] >> 1) & 0x7f7f7f7f);
        printf("%2.0f mm:", step * 1000);
        for (float f : {1 / 3.0f, 0.5f, 2 / 3.0f}) {
            if (!warp::RecordInterp(g_cl, 0, 1, 0, t[0].image, t[1].image, kColour, t[1].rtv, kW, kH, f, false)) return printf("RecordInterp failed\n"), 2;
            Submit();
            const auto res = Crop(Download(t[1].out, kW, kH)), truth = Crop(b);
            double e[3], m[3];
            Compare(res, truth, truth, e);
            Compare(Crop(blend), truth, truth, m);
            printf("   f %.2f: %5.2f %5.2f%% | %5.2f %5.2f%%", f, e[0], e[2], m[0], m[2]);
            if (e[0] > 2 || e[2] > 1) bad++;
            SavePng(dir + "\\head" + std::to_string((int)(step * 1000)) + "_" + std::to_string((int)(f * 100)) + ".png", res, kCropW, kCropH);
        }
        printf("\n");
        for (Textures& x : t) Free(x);
    }
    printf(bad ? "head: FAILED (%d pictures too far off)\n" : "head: OK\n", bad);
    return bad ? 1 : 0;
}

int main(int argc, char** argv)
{
    if (argc > 2 && !strcmp(argv[2], "-timeline")) return Timeline();
    if (argc < 2) return printf("warptest <out dir> [-only <text>] [-debug] [-d3ddebug] [-time | -dumptest | -wheel | -head]\nwarptest -replay <dir> [-out <dir>] [-crop x y w h] [-f x] [-debug] [-d3ddebug]\nwarptest -replay <dir> -interp [-score <dir>] [-worldscale x] [-out <dir>] [-crop x y w h] [-f x] [-debug]\n"), 1;
    const bool replay = !strcmp(argv[1], "-replay");
    if (replay && argc < 3) return printf("-replay <dir>\n"), 1;
    const std::string dir = argv[replay ? 2 : 1];
    ReplayOpts ro;
    ro.dir = dir;
    ro.out = dir + "\\replay";
    std::string only;
    bool debugView = false, d3dDebug = false, time = false, dumpTest = false, wheel = false, head = false;
    for (int i = replay ? 3 : 2; i < argc; i++) {
        const std::string a = argv[i];
        if (a == "-only" && i + 1 < argc) only = argv[++i];
        else if (a == "-debug") debugView = true;
        else if (a == "-d3ddebug") d3dDebug = true;
        else if (a == "-time") time = ro.time = true;
        else if (a == "-dumptest") dumpTest = true;
        else if (a == "-wheel") wheel = true;
        else if (a == "-head") head = true;
        else if (a == "-interp") ro.interp = true;
        else if (a == "-score" && i + 1 < argc) ro.score = argv[++i];
        else if (a == "-worldscale" && i + 1 < argc) ro.worldScale = (float)atof(argv[++i]);
        else if (a == "-out" && i + 1 < argc) ro.out = argv[++i];
        else if (a == "-f" && i + 1 < argc) ro.f = (float)atof(argv[++i]);
        else if (a == "-crop" && i + 4 < argc) {
            for (uint32_t& c : ro.crop) c = (uint32_t)atoi(argv[++i]);
        }
    }
    if (!replay) CreateDirectoryA(dir.c_str(), nullptr);
    CHECK(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    CHECK(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic)));
    InitDevice(d3dDebug);
    if (replay) {
        int worst = 0;
        ro.debug = debugView;
        return ro.interp ? Interpolate(ro) : Replay(ro, &worst);
    }
    if (dumpTest) return DumpTest(dir);
    if (wheel) return Wheel(dir);
    if (head) return Head(dir);
    warp::WantInterp(time);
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
