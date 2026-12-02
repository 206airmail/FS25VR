// Scene depth capture for XR_KHR_composition_layer_depth (see depth.h).
//
// Streamline structures read here (NVIDIA Streamline include/sl_struct.h, sl_core_types.h,
// sl_consts.h; the ABI is kept stable across SL 2.x, the game ships 2.7.32). Every structure starts
// with sl::BaseStructure {next (8), structType (a 16-byte GUID), structVersion (8)} = 32 bytes, and
// is used only when its GUID matches:
//   ResourceTag (64): +32 Resource* resource, +40 uint32 type (0 = kBufferTypeDepth),
//                     +44 ResourceLifecycle (0 eOnlyValidNow, 1 eValidUntilPresent, 2 eValidUntilEvaluate),
//                     +48 Extent {top, left, width, height}
//   Resource:         +32 ResourceType (char, 0 = eTex2d), +40 void* native (ID3D12Resource*),
//                     +64 uint32 state (D3D12_RESOURCE_STATES)
//   Constants:        +32 float4x4 cameraViewToClip (rows), ..., +424 cameraNear, +428 cameraFar,
//                     +444 Boolean depthInverted (char: 0 false, 1 true, 2 invalid)
#include "depth.h"
#include "log.h"

#include <windows.h>
#include <d3d12.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace {

struct Guid {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t  d4[8];
};
constexpr Guid kResourceTagType = {0x4c6a5aad, 0xb445, 0x496c, {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53}};
constexpr Guid kResourceType = {0x3a9d70cf, 0x2418, 0x4b72, {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61}};
constexpr Guid kConstantsType = {0xdcd35ad7, 0x4e4a, 0x4bad, {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe}};
constexpr size_t kTagSize = 64;
constexpr uint32_t kBufferTypeDepth = 0;
constexpr uint32_t kOnlyValidNow = 0;

bool IsType(const void* s, const Guid& g)
{
    return s && !memcmp((const BYTE*)s + 8, &g, sizeof(g));
}

// One-time log lines by key.
bool Once(int key)
{
    static std::atomic<uint64_t> seen{0};
    const uint64_t bit = 1ull << key;
    return !(seen.fetch_or(bit) & bit);
}

// A depth tag as read from Streamline (copied out: the engine's structures are gone later).
struct Tag {
    ID3D12Resource* res = nullptr;
    uint32_t        state = 0;
    uint32_t        lifecycle = 0;
    uint32_t        x = 0, y = 0, w = 0, h = 0;
};

// The depth mapping of one plane (from its constants), game units.
struct Mapping {
    bool  valid = false;
    float nearZ = 0, farZ = 0;
};

struct Plane {
    // render thread (dispatches are serialized by the upscaler hook)
    Tag     pending;           // a tag to copy at the evaluate (res null: none)
    bool    hasPending = false;
    Mapping map;
    // shared with Take (under g_mtx)
    ID3D12Resource* tex = nullptr;
    const void*     dev = nullptr;  // the device it was made on (compared only)
    D3D12_RESOURCE_DESC desc{};
    ID3D12Resource* spare = nullptr;  // the previous copy texture, taken back when its size returns
    const void*     spareDev = nullptr;
    D3D12_RESOURCE_DESC spareDesc{};
    depth::Capture cap;        // the newest recorded copy
    uint64_t seq = 0, taken = 0;
};

std::mutex g_mtx;
Plane g_plane[2];
std::vector<ID3D12Resource*> g_retired;  // replaced textures (queued GPU work may still use them): kept
constexpr size_t kMaxRetired = 16;  // (sizes beyond the two each plane alternates between)
std::atomic<bool> g_wanted{false};
std::atomic<void*> g_lastList{nullptr};  // the engine list the newest copy went into (compared only)
std::atomic<bool> g_failed{false};

void Fail(const char* why, HRESULT hr = S_OK)
{
    if (g_failed.exchange(true)) return;
    Log("depth: %s (0x%08lx); no depth is submitted for the rest of the run", why, (unsigned long)hr);
}

// D3D12 copies need the same format family; our texture takes the depth buffer's typeless family.
DXGI_FORMAT Typeless(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24G8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool ReadTag(const BYTE* t, Tag& out)
{
    if (!IsType(t, kResourceTagType)) return false;
    if (*(const uint32_t*)(t + 40) != kBufferTypeDepth) return false;
    const BYTE* r = *(const BYTE* const*)(t + 32);
    if (!r) return false;
    if (!IsType(r, kResourceType)) {
        if (Once(1)) Log("depth: the DLSS depth tag's resource is not a Streamline Resource (layout changed?); no depth");
        return false;
    }
    if (*(const char*)(r + 32) != 0) return false;  // not a 2D texture
    out.res = *(ID3D12Resource* const*)(r + 40);
    out.state = *(const uint32_t*)(r + 64);
    out.lifecycle = *(const uint32_t*)(t + 44);
    out.y = *(const uint32_t*)(t + 48);
    out.x = *(const uint32_t*)(t + 52);
    out.w = *(const uint32_t*)(t + 56);
    out.h = *(const uint32_t*)(t + 60);
    return out.res != nullptr;
}

// The states a depth buffer can be read from by a copy (after a transition to COPY_SOURCE).
bool StateOk(uint32_t s)
{
    const uint32_t reads = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
    return s == D3D12_RESOURCE_STATE_COMMON || s == D3D12_RESOURCE_STATE_DEPTH_WRITE || (s & ~reads) == 0;
}

// Records the copy of 'tag' into this plane's texture in the engine's list.
void Record(int plane, const Tag& tag, void* cmdPtr)
{
    Plane& p = g_plane[plane];
    if (!cmdPtr || g_failed.load()) return;
    if (!p.map.valid) {
        if (Once(2)) Log("depth: DLSS depth seen but no usable projection from slSetConstants yet; no depth until there is");
        return;
    }
    if (!StateOk(tag.state)) {
        if (Once(3)) Log("depth: the DLSS depth tag gives resource state 0x%x; not copied (unexpected state)", tag.state);
        return;
    }
    auto* cmd = (ID3D12GraphicsCommandList*)cmdPtr;
    if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (Once(4)) Log("depth: DLSS records on a non-direct command list (type %d); no depth", (int)cmd->GetType());
        return;
    }
    const D3D12_RESOURCE_DESC d = tag.res->GetDesc();
    const DXGI_FORMAT fam = Typeless(d.Format);
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || fam == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1 ||
        d.MipLevels != 1 || d.DepthOrArraySize != 1 || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        if (Once(5))
            Log("depth: the DLSS depth input is not a plain depth buffer (format %d, %llux%u, mips %u, array %u, samples %u, "
                "flags 0x%x); no depth", (int)d.Format, (unsigned long long)d.Width, d.Height, d.MipLevels,
                d.DepthOrArraySize, d.SampleDesc.Count, (unsigned)d.Flags);
        return;
    }
    // our texture: a depth buffer like the engine's (its typeless family, depth-stencil like it), so
    // every copy is depth buffer to depth buffer of one format family
    std::lock_guard<std::mutex> lock(g_mtx);
    ID3D12Device* dev = nullptr;
    HRESULT hr = cmd->GetDevice(IID_PPV_ARGS(&dev));
    if (FAILED(hr) || !dev) return Fail("getting the device of the DLSS command list", hr);
    // (a new device, e.g. after a device loss: a texture of its own)
    if (!p.tex || p.dev != dev || p.desc.Width != d.Width || p.desc.Height != d.Height || p.desc.Format != fam) {
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = d.Width;
        td.Height = d.Height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fam;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
        ID3D12Resource* t = nullptr;
        // (the size goes back and forth between the flat view and VR: the previous copy is taken back; it is
        // only used in game queue order, like the current one)
        if (p.spare && p.spareDev == dev && p.spareDesc.Width == td.Width && p.spareDesc.Height == td.Height &&
            p.spareDesc.Format == td.Format) {
            t = p.spare;
            p.spare = nullptr;
        } else {
            if (p.spare && g_retired.size() >= kMaxRetired) {
                dev->Release();
                return Fail("the depth size changed too often");
            }
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                              IID_PPV_ARGS(&t));
            if (FAILED(hr) || !t) {
                dev->Release();
                return Fail("creating the depth copy texture", hr);
            }
        }
        if (p.spare) g_retired.push_back(p.spare);
        p.spare = p.tex;
        p.spareDev = p.dev;
        p.spareDesc = p.desc;
        p.tex = t;
        p.dev = dev;
        p.desc = td;
        Log("depth: plane %d: copying the DLSS depth input %llux%u (format %d, state 0x%x, %s) into a format %d texture", plane,
            (unsigned long long)d.Width, d.Height, (int)d.Format, tag.state,
            tag.lifecycle == kOnlyValidNow ? "at the tag" : "at the evaluate", (int)fam);
    }
    dev->Release();  // (the engine's device outlives its lists; p.dev is only compared)
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (auto& x : b) {
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    UINT nb = 0;
    if (tag.state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b[nb].Transition.pResource = tag.res;
        b[nb].Transition.StateBefore = (D3D12_RESOURCE_STATES)tag.state;
        b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        nb++;
    }
    b[nb].Transition.pResource = p.tex;
    b[nb].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    nb++;
    cmd->ResourceBarrier(nb, b);
    cmd->CopyResource(p.tex, tag.res);
    for (UINT i = 0; i < nb; i++) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    cmd->ResourceBarrier(nb, b);

    depth::Capture& c = p.cap;
    c.tex = p.tex;
    c.desc = p.desc;
    // the region in use: the tag's extent when it fits the texture, else all of it
    const bool ext = tag.w && tag.h && (uint64_t)tag.x + tag.w <= d.Width && (uint64_t)tag.y + tag.h <= d.Height;
    c.x = ext ? tag.x : 0;
    c.y = ext ? tag.y : 0;
    c.w = ext ? tag.w : (uint32_t)d.Width;
    c.h = ext ? tag.h : d.Height;
    c.nearZ = p.map.nearZ;
    c.farZ = p.map.farZ;
    c.valid = p.map.valid;
    p.seq++;
    c.seq = p.seq;
    g_lastList.store(cmdPtr, std::memory_order_relaxed);
}

// The depth value of a perspective view-to-clip matrix at view distance 'dist' is A + B / dist
// (D3D clip depth z/w). Accepts the row-vector form (clip = v * M: w from column 3) and the column
// form (clip = M * v: w from row 3), view space looking down +z or -z; anything else is rejected.
bool ReadMapping(const float m[4][4], float& A, float& B)
{
    auto zero = [](float v) { return fabsf(v) < 1e-4f; };
    auto unit = [](float v) { return fabsf(fabsf(v) - 1.0f) < 1e-4f; };
    if (!(m[0][0] > 0.05f && m[0][0] < 20.0f) || !(fabsf(m[1][1]) > 0.05f && fabsf(m[1][1]) < 20.0f) ||
        !zero(m[0][1]) || !zero(m[1][0]) || !zero(m[3][3]))
        return false;
    if (unit(m[2][3]) && zero(m[0][3]) && zero(m[1][3])) {  // row vectors
        const float s = m[2][3] > 0 ? 1.0f : -1.0f;
        A = s * m[2][2];
        B = m[3][2];
        return true;
    }
    if (unit(m[3][2]) && zero(m[3][0]) && zero(m[3][1])) {  // column vectors
        const float s = m[3][2] > 0 ? 1.0f : -1.0f;
        A = s * m[2][2];
        B = m[2][3];
        return true;
    }
    return false;
}

} // namespace

namespace depth {

void SetWanted(bool on)
{
    {
        // a copy from before (another session, a gap) is never handed out
        std::lock_guard<std::mutex> lock(g_mtx);
        for (Plane& p : g_plane) p.taken = p.seq;
    }
    if (g_wanted.exchange(on) != on)
        Log("depth: copies of the DLSS depth input %s", on ? "on (submitDepth=1: the runtime takes depth; spacewarp=2: the warp uses it)" : "off");
}

void ReleaseRetired()
{
    std::lock_guard<std::mutex> lock(g_mtx);
    for (ID3D12Resource* t : g_retired) t->Release();
    g_retired.clear();
    for (Plane& p : g_plane)
        if (p.spare) p.spare->Release(), p.spare = nullptr;
}

void OnExecute(bool swapQueue, uint32_t n, ID3D12CommandList* const* lists)
{
    void* want = g_lastList.load(std::memory_order_relaxed);
    if (!want || !lists || !g_wanted.load(std::memory_order_relaxed)) return;
    for (uint32_t i = 0; i < n; i++)
        if ((void*)lists[i] == want) {
            if (Once(9))
                Log(swapQueue ? "depth: the DLSS command list runs on the swap chain's queue (the depth copies are ordered)"
                              : "depth: the DLSS command list runs on ANOTHER queue than the swap chain's: depth may not match its image");
            return;
        }
}

void OnDispatchEnd(int plane)
{
    if (plane >= 0 && plane <= 1) g_plane[plane].hasPending = false;
}

bool Take(int plane, Capture& out)
{
    if (plane < 0 || plane > 1 || g_failed.load()) return false;
    std::lock_guard<std::mutex> lock(g_mtx);
    Plane& p = g_plane[plane];
    if (p.seq == p.taken || !p.cap.tex) return false;
    out = p.cap;
    out.since = p.seq - p.taken;
    p.taken = p.seq;
    return true;
}

void OnConstants(int plane, const void* values)
{
    if (plane < 0 || plane > 1 || !g_wanted.load(std::memory_order_relaxed) || g_failed.load()) return;
    Plane& p = g_plane[plane];
    if (!IsType(values, kConstantsType)) {
        if (Once(6)) Log("depth: slSetConstants values are not Streamline Constants (layout changed?); no depth");
        p.map.valid = false;
        return;
    }
    const BYTE* c = (const BYTE*)values;
    float m[4][4];
    memcpy(m, c + 32, sizeof(m));
    const float camNear = *(const float*)(c + 424), camFar = *(const float*)(c + 428);
    const int inverted = *(const char*)(c + 444);
    float A = 0, B = 0;
    Mapping map;
    if (ReadMapping(m, A, B) && B != 0) {
        // an infinite far plane is given as a large finite distance (runtimes that linearize
        // depth with near * far / (far - d * (far - near)) would get NaN from infinity)
        const float inf = 1.0e5f;
        // depth 0 at -B/A, depth 1 at B/(1-A) (infinite when the term vanishes)
        const float z0 = fabsf(A) < 1e-7f ? inf : -B / A;
        const float z1 = fabsf(1.0f - A) < 1e-7f ? inf : B / (1.0f - A);
        const float lo = std::min(z0, z1), hi = std::max(z0, z1);
        map.valid = z0 > 0 && z1 > 0 && lo > 0.001f && lo < 100.0f && hi > lo * 10.0f;
        map.nearZ = z0;
        map.farZ = z1;
    }
    // log the first mapping per plane, and again whenever it changes noticeably (another camera)
    static float loggedNear[2] = {-1, -1}, loggedFar[2] = {-1, -1};
    static int logs = 0;
    auto differs = [](float a, float b) { return !(fabsf(a - b) <= 0.01f * std::max(fabsf(a), fabsf(b))); };
    if ((differs(map.nearZ, loggedNear[plane]) || differs(map.farZ, loggedFar[plane])) && logs < 20) {
        logs++;
        loggedNear[plane] = map.nearZ, loggedFar[plane] = map.farZ;
        Log("depth: plane %d projection: %s; depth 0 at %.3f, depth 1 at %.3f (%s); Streamline cameraNear %.3f cameraFar %.1f "
            "depthInverted %d; matrix diag %.4f %.4f %.6f, z terms %.6f %.6f / %.6f %.6f",
            plane, map.valid ? "usable" : "NOT usable (no depth while so)", map.nearZ, map.farZ,
            map.nearZ > map.farZ ? "reversed-Z" : "standard Z", camNear, camFar, inverted, m[0][0], m[1][1], m[2][2],
            m[2][3], m[3][2], m[3][3], A);
    }
    p.map = map;
}

void OnTags(int plane, const void* tags, uint32_t n, void* cmd)
{
    if (!tags || !g_wanted.load(std::memory_order_relaxed) || g_failed.load()) return;
    if (plane < 0 || plane > 1) {
        Tag t;
        for (uint32_t i = 0; i < n; i++)
            if (ReadTag((const BYTE*)tags + (size_t)i * kTagSize, t)) {
                if (Once(8)) Log("depth: the DLSS depth is tagged outside the upscaler dispatch (plane unknown); not used");
                break;
            }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        Tag t;
        if (!ReadTag((const BYTE*)tags + (size_t)i * kTagSize, t)) continue;
        Plane& p = g_plane[plane];
        if (t.lifecycle == kOnlyValidNow) {
            // valid (and in that state) only now: copied right here, in the tag's command list
            p.hasPending = false;
            if (cmd) Record(plane, t, cmd);
            else if (Once(7)) Log("depth: the DLSS depth tag is valid only at tagging but comes without a command list; no depth");
        } else {
            p.pending = t;
            p.hasPending = true;
        }
    }
}

void OnEvaluate(int plane, const void* const* inputs, uint32_t n, void* cmd)
{
    if (plane < 0 || plane > 1 || !g_wanted.load(std::memory_order_relaxed) || g_failed.load()) return;
    Plane& p = g_plane[plane];
    // a depth tag passed with the evaluate itself
    for (uint32_t i = 0; inputs && i < n; i++) {
        Tag t;
        if (inputs[i] && ReadTag((const BYTE*)inputs[i], t)) p.pending = t, p.hasPending = true;
    }
    if (!p.hasPending) return;
    p.hasPending = false;
    Record(plane, p.pending, cmd);
}

} // namespace depth
