// Motion vector capture and validation for app spacewarp (see mvec.h, docs/spacewarp.md).
//
// Streamline structures read here (NVIDIA Streamline include/sl_struct.h, sl_core_types.h,
// sl_consts.h, SL 2.x; the tag and resource layouts are the ones depth.cpp reads, checked there by
// the same type GUIDs):
//   ResourceTag (64): +32 Resource*, +40 uint32 type (1 = kBufferTypeMotionVectors), +44 lifecycle,
//                     +48 Extent {top, left, width, height}
//   Resource:         +32 ResourceType (char, 0 = eTex2d), +40 ID3D12Resource*, +64 uint32 state
//   Constants:        +32 cameraViewToClip, +96 clipToCameraView, +160 clipToLensClip,
//                     +224 clipToPrevClip, +288 prevClipToClip (float4x4 each, row-major),
//                     +352 float2 jitterOffset, +360 float2 mvecScale, +368 float2 cameraPinholeOffset,
//                     +376 float3 cameraPos, +388 cameraUp, +400 cameraRight, +412 cameraFwd,
//                     +424 cameraNear, +428 cameraFar, +432 cameraFOV, +436 cameraAspectRatio,
//                     +440 motionVectorsInvalidValue, then Booleans (char: 0 false, 1 true, 2 invalid):
//                     +444 depthInverted, +445 cameraMotionIncluded, +446 motionVectors3D, +447 reset,
//                     +448 orthographicProjection, +449 motionVectorsDilated, +450 motionVectorsJittered
// The offsets up to +444 are the ones depth.cpp already relies on (cameraNear / cameraFar /
// depthInverted read sane values in the users' logs); the Booleans after it are checked to hold
// 0, 1 or 2 before they are trusted (logged as "layout suspect" otherwise).
#include "mvec.h"
#include "config.h"
#include "log.h"

#include <windows.h>
#include <d3d12.h>
#include <algorithm>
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
constexpr uint32_t kBufferTypeMotionVectors = 1;
constexpr uint32_t kOnlyValidNow = 0;

constexpr ULONGLONG kStatFirstMs = 5000;   // first readback this long after the first copy
constexpr ULONGLONG kStatEveryMs = 10000;  // then one per plane every this long
constexpr ULONGLONG kStatWaitMs = 1000;    // a readback is read this long after it was recorded (the GPU is long done)
constexpr uint32_t kRows = 9;              // rows of the extent read back (evenly spaced)
constexpr uint32_t kColStep = 8;           // every this many pixels along a row is summarized

bool IsType(const void* s, const Guid& g)
{
    return s && !memcmp((const BYTE*)s + 8, &g, sizeof(g));
}

bool Once(int key)
{
    static std::atomic<uint64_t> seen{0};
    const uint64_t bit = 1ull << key;
    return !(seen.fetch_or(bit) & bit);
}

struct Tag {
    ID3D12Resource* res = nullptr;
    uint32_t        state = 0;
    uint32_t        lifecycle = 0;
    uint32_t        x = 0, y = 0, w = 0, h = 0;
};

// What slSetConstants says about the motion vectors (and the camera) of one plane.
struct Consts {
    bool  valid = false;
    float clipToPrev[4][4] = {};
    float jitter[2] = {}, scale[2] = {};
    float invalidValue = 0;
    char  depthInverted = 2, cameraMotion = 2, mv3D = 2, reset = 2, ortho = 2, dilated = 2, jittered = 2;
};

struct Plane {
    // render thread (dispatches are serialized by the upscaler hook)
    Tag    pending;
    bool   hasPending = false;
    Consts consts;
    // the copy (g_mtx: ReleaseRetired runs on another thread)
    ID3D12Resource* tex = nullptr;
    const void*     dev = nullptr;
    D3D12_RESOURCE_DESC desc{};
    ID3D12Resource* spare = nullptr;  // the previous copy texture, taken back when its size returns
    const void*     spareDev = nullptr;
    D3D12_RESOURCE_DESC spareDesc{};
    uint64_t seq = 0;
    // the readback (render thread)
    ID3D12Resource* rb = nullptr;
    uint64_t  rbSize = 0;
    bool      rbPending = false;
    ULONGLONG rbTick = 0, nextStat = 0, nextLog = 0;  // nextLog: the next regular summary line (spacewarpDebug: guard samples between)
    uint32_t  rbStride = 0, rbW = 0, rbH = 0;
    DXGI_FORMAT rbFormat = DXGI_FORMAT_UNKNOWN;
    Consts    rbConsts;
    bool      rbConstsDue = false;  // rbConsts are taken at the end of the dispatch that recorded it (constants may follow the tag)
    uint64_t  rbSeq = 0;
    // the newest copy for the warp (spacewarp=2, Take; g_mtx), its constants completed at the dispatch end
    mvec::Capture cap;
    bool      capConstsDue = false;
    uint64_t  taken = 0;
    // guards (render thread): the engine's vector resource and its tagged state as first copied
    ID3D12Resource* engineRes = nullptr;
    uint32_t  firstState = 0;
    bool      stateSeen = false;
};

std::mutex g_mtx;
Plane g_plane[2];
std::vector<ID3D12Resource*> g_retired;
constexpr size_t kMaxRetired = 24;  // (sizes beyond the two each plane alternates between)
std::atomic<bool> g_failed{false};
std::atomic<bool> g_wanted{false};  // SetWanted (xr.cpp: an OpenXR session that can use the vectors)

void FillConsts(mvec::Capture& c, const Consts& k)
{
    c.constsValid = k.valid;
    c.scale[0] = k.scale[0], c.scale[1] = k.scale[1];
    c.invalidValue = k.invalidValue;
    c.cameraMotion = k.cameraMotion, c.mv3D = k.mv3D, c.reset = k.reset, c.ortho = k.ortho, c.jittered = k.jittered;
    c.depthInverted = k.depthInverted;
    memcpy(c.clipToPrev, k.clipToPrev, sizeof(c.clipToPrev));
}

void Fail(const char* why, HRESULT hr = S_OK)
{
    if (g_failed.exchange(true)) return;
    Log("mvec: %s (0x%08lx); motion vector capture off for the rest of the run", why, (unsigned long)hr);
}

bool ReadTag(const BYTE* t, Tag& out)
{
    if (!IsType(t, kResourceTagType)) return false;
    if (*(const uint32_t*)(t + 40) != kBufferTypeMotionVectors) return false;
    const BYTE* r = *(const BYTE* const*)(t + 32);
    if (!r) return false;
    if (!IsType(r, kResourceType)) {
        if (Once(1)) Log("mvec: the DLSS motion vector tag's resource is not a Streamline Resource (layout changed?)");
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

// Bytes per pixel of the formats the summary can decode (0: not decoded; the copy still runs).
uint32_t PixelBytes(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_TYPELESS: return 4;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
    default: return 0;
    }
}

bool Half(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16_FLOAT || f == DXGI_FORMAT_R16G16_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           f == DXGI_FORMAT_R16G16B16A16_TYPELESS;
}

float HalfToFloat(uint16_t h)
{
    const uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    uint32_t bits;
    if (e == 0) {
        if (!m) bits = s;
        else {  // subnormal
            float v = ldexpf((float)m, -24);
            return s ? -v : v;
        }
    } else if (e == 31) bits = s | 0x7f800000 | (m << 13);
    else bits = s | ((e + 112) << 23) | (m << 13);
    float v;
    memcpy(&v, &bits, 4);
    return v;
}

// The states a copy can leave the motion vectors in and come back from: COMMON, one writable state
// (render target, unordered access) or any mix of read states.
bool StateOk(uint32_t s)
{
    const uint32_t reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                           D3D12_RESOURCE_STATE_COPY_SOURCE;
    return s == D3D12_RESOURCE_STATE_COMMON || s == D3D12_RESOURCE_STATE_RENDER_TARGET ||
           s == D3D12_RESOURCE_STATE_UNORDERED_ACCESS || (s & ~reads) == 0;
}

// Where the far centre of the current image was in the previous one, by clipToPrevClip alone, in
// pixels of the extent (y down): what a camera-motion-included vector there should read.
void FarCentre(const Consts& c, uint32_t w, uint32_t h, float& rx, float& ry, float& cx, float& cy)
{
    const float z = c.depthInverted == 1 ? 0.0f : 1.0f;  // depth at infinity
    const float(*m)[4] = c.clipToPrev;
    // row vectors (clip' = clip * M)
    float x = z * m[2][0] + m[3][0], y = z * m[2][1] + m[3][1], wv = z * m[2][3] + m[3][3];
    rx = fabsf(wv) > 1e-6f ? x / wv * 0.5f * w : NAN;
    ry = fabsf(wv) > 1e-6f ? -y / wv * 0.5f * h : NAN;
    // column vectors (clip' = M * clip)
    x = z * m[0][2] + m[0][3], y = z * m[1][2] + m[1][3], wv = z * m[3][2] + m[3][3];
    cx = fabsf(wv) > 1e-6f ? x / wv * 0.5f * w : NAN;
    cy = fabsf(wv) > 1e-6f ? -y / wv * 0.5f * h : NAN;
}

// Reads a finished readback and logs its summary.
void Summarize(int plane, Plane& p)
{
    p.rbPending = false;
    void* data = nullptr;
    const D3D12_RANGE rr = {0, (SIZE_T)p.rbSize};
    HRESULT hr = p.rb->Map(0, &rr, &data);
    if (FAILED(hr) || !data) {
        if (Once(20)) Log("mvec: mapping the readback failed (0x%08lx)", (unsigned long)hr);
        return;
    }
    const Consts& c = p.rbConsts;
    const uint32_t bpp = PixelBytes(p.rbFormat);
    const bool half = Half(p.rbFormat);
    // pixels of the extent per raw unit: mvecScale normalizes to [-1, 1] of the extent (1/w, 1/h for
    // vectors in pixels); without a usable scale the raw values are reported as pixels
    const bool scaled = c.valid && c.scale[0] != 0 && c.scale[1] != 0 && std::isfinite(c.scale[0]) && std::isfinite(c.scale[1]);
    const float kx = scaled ? c.scale[0] * p.rbW : 1.0f, ky = scaled ? c.scale[1] * p.rbH : 1.0f;
    double sum = 0, sumC = 0, sumE = 0, sx = 0, sy = 0, sxC = 0, syC = 0, rawSum = 0;
    float mx = 0;
    uint32_t n = 0, nC = 0, nE = 0, still = 0, bad = 0, inval = 0;
    for (uint32_t r = 0; r < kRows; r++) {
        const BYTE* row = (const BYTE*)data + (size_t)r * p.rbStride;
        // rows by index (evenly spaced): the outer two at each side are edge, the middle three centre
        const bool rowEdge = r <= 1 || r >= kRows - 2, rowCentre = r >= 3 && r <= kRows - 4;
        for (uint32_t i = 0; i < p.rbW; i += kColStep) {
            const BYTE* px = row + (size_t)i * bpp;
            float vx, vy;
            if (half) vx = HalfToFloat(((const uint16_t*)px)[0]), vy = HalfToFloat(((const uint16_t*)px)[1]);
            else memcpy(&vx, px, 4), memcpy(&vy, px + 4, 4);
            if (!std::isfinite(vx) || !std::isfinite(vy)) { bad++; continue; }
            if (c.valid && c.invalidValue != 0 && vx == c.invalidValue) { inval++; continue; }
            const float dx = vx * kx, dy = vy * ky, len = sqrtf(dx * dx + dy * dy);
            rawSum += sqrt((double)vx * vx + (double)vy * vy);
            sum += len, sx += dx, sy += dy, n++;
            mx = std::max(mx, len);
            if (len < 0.5f) still++;
            const float nx = (i + 0.5f) / p.rbW * 2.0f - 1.0f;
            if (rowCentre && fabsf(nx) < 1.0f / 3) sumC += len, sxC += dx, syC += dy, nC++;
            else if (rowEdge || fabsf(nx) > 2.0f / 3) sumE += len, nE++;
        }
    }
    const D3D12_RANGE none = {0, 0};
    p.rb->Unmap(0, &none);
    float rx = NAN, ry = NAN, cx = NAN, cy = NAN;
    if (c.valid) FarCentre(c, p.rbW, p.rbH, rx, ry, cx, cy);
    float dev = 0;  // how far clipToPrevClip is from identity (0: the camera did not move)
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) dev = std::max(dev, fabsf(c.clipToPrev[i][j] - (i == j ? 1.0f : 0.0f)));
    auto avg = [](double s, uint32_t k) { return k ? s / k : 0.0; };
    // implausible: non-finite samples, or a vector over a quarter of the extent (driving: under ~1/8)
    const bool implausible = bad || mx > 0.25f * (float)std::max(p.rbW, p.rbH);
    const ULONGLONG now = GetTickCount64();
    static int guardLogs = 0;
    const bool due = now >= p.nextLog;
    if (!due && !(implausible && guardLogs < 60)) return;  // a guard sample that found nothing
    if (due) p.nextLog = now + kStatEveryMs - kStatWaitMs;
    else guardLogs++;
    Log("mvec: %splane %d copy %llu: %u samples (%s): mean |mv| %.2f px (raw %.5f), max %.1f px, centre %.2f px (mean %+.2f %+.2f), "
        "edge %.2f px, mean %+.2f %+.2f px, %.0f%% under 0.5 px%s%s; camera: clipToPrevClip off identity by %.5f, far centre "
        "moves %+.2f %+.2f px (row-vector form) / %+.2f %+.2f (column form); jitter %+.3f %+.3f",
        implausible ? "GUARD implausible vectors: " : "", plane, (unsigned long long)p.rbSeq, n, scaled ? "pixels by mvecScale" : "raw, no mvecScale", avg(sum, n), avg(rawSum, n), mx,
        avg(sumC, nC), avg(sxC, nC), avg(syC, nC), avg(sumE, nE), avg(sx, n), avg(sy, n), n ? 100.0 * still / n : 0.0,
        bad ? ", non-finite samples" : "", inval ? ", invalid-value samples" : "", dev, rx, ry, cx, cy, c.jitter[0], c.jitter[1]);
}

// Records, right after the copy, the copy of a few rows of it into the plane's readback buffer.
void RecordReadback(Plane& p, ID3D12GraphicsCommandList* cmd, ID3D12Device* dev, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    const uint32_t bpp = PixelBytes(p.desc.Format);
    if (!bpp) {
        if (Once(21)) Log("mvec: motion vector format %d is not summarized (no readback)", (int)p.desc.Format);
        return;
    }
    if (h < kRows) {
        if (Once(23)) Log("mvec: motion vector extent %ux%u too small to summarize (no readback)", w, h);
        return;
    }
    const uint32_t pitch = (w * bpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    const uint32_t stride = (pitch + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    const uint64_t size = (uint64_t)stride * kRows;
    if (!p.rb || p.rbSize < size) {
        // (retired: the GPU may still write it)
        if (p.rb) g_retired.push_back(p.rb), p.rb = nullptr;
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = size;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&p.rb));
        if (FAILED(hr) || !p.rb) {
            p.rb = nullptr;
            if (Once(22)) Log("mvec: creating the readback buffer failed (0x%08lx); no summaries", (unsigned long)hr);
            return;
        }
        p.rbSize = size;
    }
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {};
    src.pResource = p.tex;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = p.rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {p.desc.Format, w, 1, 1, pitch};
    for (uint32_t r = 0; r < kRows; r++) {
        const uint32_t ry = y + (uint32_t)(((uint64_t)h * (2 * r + 1)) / (2 * kRows));
        dst.PlacedFootprint.Offset = (uint64_t)r * stride;
        const D3D12_BOX box = {x, ry, 0, x + w, ry + 1, 1};
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);  // (our texture rests in COPY_SOURCE)
    }
    p.rbPending = true;
    p.rbTick = GetTickCount64();
    p.rbStride = stride;
    p.rbW = w, p.rbH = h;
    p.rbFormat = p.desc.Format;
    p.rbConsts = p.consts;
    p.rbConstsDue = true;
    p.rbSeq = p.seq;
}

void Record(int plane, const Tag& tag, void* cmdPtr)
{
    Plane& p = g_plane[plane];
    if (!cmdPtr || g_failed.load()) return;
    const ULONGLONG now = GetTickCount64();
    if (p.rbPending && now - p.rbTick >= kStatWaitMs) Summarize(plane, p);
    if (!StateOk(tag.state)) {
        if (Once(3)) Log("mvec: the DLSS motion vector tag gives resource state 0x%x; not copied (unexpected state)", tag.state);
        return;
    }
    auto* cmd = (ID3D12GraphicsCommandList*)cmdPtr;
    if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        if (Once(4)) Log("mvec: DLSS records on a non-direct command list (type %d); no motion vectors", (int)cmd->GetType());
        return;
    }
    const D3D12_RESOURCE_DESC d = tag.res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.MipLevels != 1 ||
        d.DepthOrArraySize != 1 || (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        if (Once(5))
            Log("mvec: the DLSS motion vector input is not a plain 2D texture (format %d, %llux%u, mips %u, array %u, samples %u, "
                "flags 0x%x); not copied", (int)d.Format, (unsigned long long)d.Width, d.Height, d.MipLevels, d.DepthOrArraySize,
                d.SampleDesc.Count, (unsigned)d.Flags);
        return;
    }
    // (held to the end of Record: covers the g_retired pushes below, which ReleaseRetired clears on
    // another thread)
    std::lock_guard<std::mutex> lock(g_mtx);
    // guards: never a transition of one of our own copies as if it were the engine's; the engine's
    // resource and state as tagged (a change is logged: the barriers below use the tag's state)
    if (tag.res == g_plane[0].tex || tag.res == g_plane[1].tex) {
        if (Once(9)) Log("mvec: GUARD: plane %d's motion vector tag names one of our copies; not copied", plane);
        return;
    }
    if (!p.stateSeen) {
        p.stateSeen = true;
        p.firstState = tag.state;
    } else if (tag.state != p.firstState && Once(10 + plane)) {
        Log("mvec: GUARD: plane %d's motion vector state changed 0x%x -> 0x%x (the copy's barriers follow the tag)", plane,
            p.firstState, tag.state);
    }
    if (tag.res != p.engineRes) {
        static int resLogs = 0;
        if (resLogs < 8) {
            resLogs++;
            Log("mvec: plane %d: engine motion vector resource %p (state 0x%x); other plane's %p; copies (ours) %p / %p", plane,
                (void*)tag.res, tag.state, (void*)g_plane[plane ^ 1].engineRes, (void*)g_plane[0].tex, (void*)g_plane[1].tex);
        }
        p.engineRes = tag.res;
    }
    ID3D12Device* dev = nullptr;
    HRESULT hr = cmd->GetDevice(IID_PPV_ARGS(&dev));
    if (FAILED(hr) || !dev) return Fail("getting the device of the DLSS command list", hr);
    if (!p.tex || p.dev != dev || p.desc.Width != d.Width || p.desc.Height != d.Height || p.desc.Format != d.Format) {
        D3D12_RESOURCE_DESC td = {};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = d.Width;
        td.Height = d.Height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = d.Format;
        td.SampleDesc.Count = 1;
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
                return Fail("the motion vector size changed too often");
            }
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                              IID_PPV_ARGS(&t));
            if (FAILED(hr) || !t) {
                dev->Release();
                return Fail("creating the motion vector copy texture", hr);
            }
        }
        if (p.spare) g_retired.push_back(p.spare);
        p.spare = p.tex;
        p.spareDev = p.dev;
        p.spareDesc = p.desc;
        // the readback buffer stays (its pending copy keeps its own layout); not on another device
        if (p.rb && p.dev != dev) g_retired.push_back(p.rb), p.rb = nullptr, p.rbSize = 0, p.rbPending = false;
        p.tex = t;
        p.dev = dev;
        p.desc = td;
        Log("mvec: plane %d: copying the DLSS motion vectors %llux%u (format %d, flags 0x%x, state 0x%x, %s), tag extent %u,%u %ux%u",
            plane, (unsigned long long)d.Width, d.Height, (int)d.Format, (unsigned)d.Flags, tag.state,
            tag.lifecycle == kOnlyValidNow ? "at the tag" : "at the evaluate", tag.x, tag.y, tag.w, tag.h);
        if (!p.nextStat) p.nextStat = now + kStatFirstMs;
    }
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
    p.seq++;
    const bool ext = tag.w && tag.h && (uint64_t)tag.x + tag.w <= d.Width && (uint64_t)tag.y + tag.h <= d.Height;
    p.cap.tex = p.tex;
    p.cap.desc = p.desc;
    p.cap.x = ext ? tag.x : 0;
    p.cap.y = ext ? tag.y : 0;
    p.cap.w = ext ? tag.w : (uint32_t)d.Width;
    p.cap.h = ext ? tag.h : d.Height;
    p.cap.seq = p.seq;
    FillConsts(p.cap, p.consts);
    p.capConstsDue = true;  // (the constants may follow the tag: taken again at the dispatch end)

    // the regular line about every kStatEveryMs; with spacewarpDebug=1 also a guard sample every second
    // (9 rows), logged only when implausible (Summarize)
    if (!p.rbPending && now >= p.nextStat && (g_config.spacewarpDebug == 1 || now >= p.nextLog)) {
        p.nextStat = now + kStatWaitMs;
        RecordReadback(p, cmd, dev, ext ? tag.x : 0, ext ? tag.y : 0, ext ? tag.w : (uint32_t)d.Width, ext ? tag.h : d.Height);
    }
    dev->Release();  // (the engine's device outlives its lists; p.dev is only compared)
}

void LogConsts(int plane, const Consts& c, bool layoutOk)
{
    const float(*m)[4] = c.clipToPrev;
    Log("mvec: plane %d constants%s: mvecScale %.7f %.7f (1/%.1f, 1/%.1f), jitter %+.3f %+.3f, cameraMotionIncluded %d, "
        "motionVectorsJittered %d, motionVectorsDilated %d, motionVectors3D %d, depthInverted %d, orthographic %d, reset %d, "
        "invalidValue %g; clipToPrevClip rows [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f]",
        plane, layoutOk ? "" : " (layout suspect: Booleans outside 0..2)", c.scale[0], c.scale[1],
        c.scale[0] != 0 ? 1.0f / c.scale[0] : 0.0f, c.scale[1] != 0 ? 1.0f / c.scale[1] : 0.0f, c.jitter[0], c.jitter[1],
        c.cameraMotion, c.jittered, c.dilated, c.mv3D, c.depthInverted, c.ortho, c.reset, c.invalidValue, m[0][0], m[0][1], m[0][2],
        m[0][3], m[1][0], m[1][1], m[1][2], m[1][3], m[2][0], m[2][1], m[2][2], m[2][3], m[3][0], m[3][1], m[3][2], m[3][3]);
}

} // namespace

namespace mvec {

bool Wanted()
{
    return g_config.spacewarp && g_wanted.load(std::memory_order_relaxed) && !g_failed.load(std::memory_order_relaxed);
}

void SetWanted(bool on)
{
    if (g_wanted.exchange(on) != on) Log("mvec: motion vector copies %s", on ? "on" : "off");
}

void ReleaseRetired()
{
    std::lock_guard<std::mutex> lock(g_mtx);
    for (ID3D12Resource* t : g_retired) t->Release();
    g_retired.clear();
    for (Plane& p : g_plane)
        if (p.spare) p.spare->Release(), p.spare = nullptr;
}

void OnDispatchEnd(int plane)
{
    if (plane < 0 || plane > 1) return;
    Plane& p = g_plane[plane];
    p.hasPending = false;
    if (p.rbConstsDue) p.rbConsts = p.consts, p.rbConstsDue = false;  // the constants of the frame read back
    if (p.capConstsDue) {
        std::lock_guard<std::mutex> lock(g_mtx);
        FillConsts(p.cap, p.consts);
        p.capConstsDue = false;
    }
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
    if (plane < 0 || plane > 1 || !Wanted()) return;
    Plane& p = g_plane[plane];
    if (!IsType(values, kConstantsType)) {
        if (Once(6)) Log("mvec: slSetConstants values are not Streamline Constants (layout changed?)");
        p.consts.valid = false;
        return;
    }
    const BYTE* v = (const BYTE*)values;
    Consts c;
    memcpy(c.clipToPrev, v + 224, sizeof(c.clipToPrev));
    memcpy(c.jitter, v + 352, sizeof(c.jitter));
    memcpy(c.scale, v + 360, sizeof(c.scale));
    memcpy(&c.invalidValue, v + 440, 4);
    c.depthInverted = (char)v[444];
    c.cameraMotion = (char)v[445];
    c.mv3D = (char)v[446];
    c.reset = (char)v[447];
    c.ortho = (char)v[448];
    c.dilated = (char)v[449];
    c.jittered = (char)v[450];
    bool layoutOk = true;
    for (int i = 444; i <= 450; i++) layoutOk = layoutOk && v[i] <= 2;
    c.valid = layoutOk;
    // logged the first time per plane and when a flag or the scale changes (20 lines at most)
    static int logs = 0;
    const Consts& o = p.consts;
    const bool changed = !o.valid || o.cameraMotion != c.cameraMotion || o.jittered != c.jittered || o.dilated != c.dilated ||
                         o.mv3D != c.mv3D || o.depthInverted != c.depthInverted || o.ortho != c.ortho || o.scale[0] != c.scale[0] ||
                         o.scale[1] != c.scale[1];
    if (changed && logs < 20) {
        logs++;
        LogConsts(plane, c, layoutOk);
    }
    p.consts = c;
}

void OnTags(int plane, const void* tags, uint32_t n, void* cmd)
{
    if (!tags || !Wanted()) return;
    if (plane < 0 || plane > 1) {
        Tag t;
        for (uint32_t i = 0; i < n; i++)
            if (ReadTag((const BYTE*)tags + (size_t)i * kTagSize, t)) {
                if (Once(8)) Log("mvec: the DLSS motion vectors are tagged outside the upscaler dispatch (plane unknown); not used");
                break;
            }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        Tag t;
        if (!ReadTag((const BYTE*)tags + (size_t)i * kTagSize, t)) continue;
        Plane& p = g_plane[plane];
        if (t.lifecycle == kOnlyValidNow) {
            p.hasPending = false;
            if (cmd) Record(plane, t, cmd);
            else if (Once(7)) Log("mvec: the DLSS motion vector tag is valid only at tagging but comes without a command list");
        } else {
            p.pending = t;
            p.hasPending = true;
        }
    }
}

void OnEvaluate(int plane, const void* const* inputs, uint32_t n, void* cmd)
{
    if (plane < 0 || plane > 1 || !Wanted()) return;
    Plane& p = g_plane[plane];
    for (uint32_t i = 0; inputs && i < n; i++) {
        Tag t;
        if (inputs[i] && ReadTag((const BYTE*)inputs[i], t)) p.pending = t, p.hasPending = true;
    }
    if (!p.hasPending) return;
    p.hasPending = false;
    Record(plane, p.pending, cmd);
}

} // namespace mvec
