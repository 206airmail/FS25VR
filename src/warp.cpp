// App spacewarp warp passes (see warp.h, docs/spacewarp.md). Shaders are compiled at run time with
// d3dcompiler_47 like blit.cpp's.
#include "warp.h"
#include "log.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

using warp::Queue;
using warp::kGame;
using warp::kComp;

const char* kShader = R"(
cbuffer C : register(b0)
{
    float4 tanCur;   // the plane's projection tangents: left, right, bottom, top
    float4 tanPrev;  // the previous game frame's
    float4 rel0;     // current eye view -> previous eye view (rows; game units)
    float4 rel1;
    float4 rel2;
    float4 mvRect;   // motion vectors: x, y, w, h (texels)
    float4 dRect;    // depth: x, y, w, h (texels)
    float2 mvScale;  // raw -> uv
    float invZ0;     // 1 / view distance at depth 0
    float invZ1;     // ... at depth 1
    float invalid;   // motionVectorsInvalidValue
    float maxShift;  // largest displacement (uv)
    float2 size;     // the target's size (pixels)
    float f;         // warp: extrapolation in game frames
    float debugView; // warp: 1 = show the field instead of the warped image (spacewarpDebug=1)
    float2 fieldUse;  // warp: the part of the field texture in use (uv)
    float2 fieldHalf; // warp: half a field texel (uv)
    float farRaw;     // field pass: the raw depth value of the far plane (sky, cleared depth)
    float camOk;      // field pass: 1 = c2p0..3 hold clipToPrevClip (row-vector form)
    float4 c2p0;      // field pass: clipToPrevClip rows (clip' = clip * M)
    float4 c2p1;
    float4 c2p2;
    float4 c2p3;
};
Texture2D<float4> t0 : register(t0);  // field pass: motion vectors; warp: the eye image
Texture2D<float4> t1 : register(t1);  // field pass: depth; warp: the field
SamplerState lin : register(s0);
// warp: search counters of every 16th pixel in x and y (cumulative, uint wrap; read back with the
// compositor's GPU timer): sampled, moving, holes (filled from the background), nearest-depth picks
// that differ from the plain fixed point, holes that kept their own pixel, warp reduced (motion spread)
RWByteAddressBuffer cnt : register(u1);

struct V { float4 pos : SV_Position; };

V vs(uint id : SV_VertexID)
{
    V o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

// Where (uv, y down) a point at 'uv' with 1/distance 'iz', static in the tracking space (moving
// only with the head, like the cab), was in the previous game frame's image, minus uv. ok: false
// for a point behind the previous camera.
float2 HeadFlow(float2 uv, float iz, out bool ok)
{
    float z = 1.0 / max(iz, 1e-6);
    float3 p = float3(lerp(tanCur.x, tanCur.y, uv.x) * z, lerp(tanCur.w, tanCur.z, uv.y) * z, -z);
    float3 q = float3(dot(rel0.xyz, p) + rel0.w, dot(rel1.xyz, p) + rel1.w, dot(rel2.xyz, p) + rel2.w);
    ok = q.z < -1e-4;
    float2 t = q.xy / max(-q.z, 1e-4);
    float2 prev = float2((t.x - tanPrev.x) / (tanPrev.y - tanPrev.x), (tanPrev.w - t.y) / (tanPrev.w - tanPrev.z));
    return prev - uv;
}

// Field pass: forward motion per game frame relative to the head (uv), of the nearest surface in
// the 3x3 neighbourhood (edges move with the object in front), and that surface's 1/distance (z:
// larger = nearer; the warp orders candidates by it). w: the motion spread within that surface: the
// largest difference (field texels per game frame) between the chosen texel's vector and those of
// the 3x3 texels within 3% of its 1/distance, per texel of distance (a tine against the tube behind it, a part moving
// against a static one at about one depth: where the linear vectors fold or tear the warped image).
// From the raw vectors: the head's part differs little between neighbours.
float4 field(V i) : SV_Target
{
    float2 uv = i.pos.xy / mvRect.zw;  // (drawn over the extent's size from the field's origin)
    int2 lo = int2(mvRect.xy), hi = int2(mvRect.xy + mvRect.zw) - 1;
    int2 dlo = int2(dRect.xy), dhi = int2(dRect.xy + dRect.zw) - 1;
    int2 c = int2(mvRect.xy + uv * mvRect.zw);
    float best = -1;
    int2 bt = clamp(c, lo, hi);
    float tz[9];   // the taps' 1/distance
    bool tsky[9];  // the taps on the sky / cleared depth
    [unroll] for (int dy = -1; dy <= 1; dy++) {
        [unroll] for (int dx = -1; dx <= 1; dx++) {
            int2 t = clamp(c + int2(dx, dy), lo, hi);
            float2 tuv = (float2(t) + 0.5 - mvRect.xy) / mvRect.zw;
            int2 dt = clamp(int2(dRect.xy + tuv * dRect.zw), dlo, dhi);
            float raw = t1.Load(int3(dt, 0)).r;
            float iz = invZ0 + raw * (invZ1 - invZ0);  // larger: nearer (either depth direction)
            tz[(dy + 1) * 3 + dx + 1] = iz;
            tsky[(dy + 1) * 3 + dx + 1] = raw == farRaw;
            if (iz > best) { best = iz; bt = t; }
        }
    }
    float2 buv = (float2(bt) + 0.5 - mvRect.xy) / mvRect.zw;
    const float iz = max(best, 0);
    float2 m;  // current -> previous (uv)
    int2 bdt = clamp(int2(dRect.xy + buv * dRect.zw), dlo, dhi);
    if (camOk != 0 && t1.Load(int3(bdt, 0)).r == farRaw) {
        // sky / cleared depth: an infinitely far point moves with the camera's rotation alone; taken
        // from clipToPrevClip, not the vector texture (whatever the engine wrote there for the sky)
        float4 clip = float4(buv.x * 2 - 1, 1 - buv.y * 2, farRaw, 1);
        float4 pc = clip.x * c2p0 + clip.y * c2p1 + clip.z * c2p2 + clip.w * c2p3;
        if (!(abs(pc.w) > 1e-6)) return float4(0, 0, iz, 0);
        m = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5) - buv;
    } else {
        float2 raw = t0.Load(int3(bt, 0)).xy;
        if (any(!isfinite(raw)) || (invalid != 0 && raw.x == invalid)) return float4(0, 0, iz, 0);
        m = raw * mvScale;
    }
    float sp = 0;  // the motion spread within the surface (field texels per game frame; 0 on the sky)
    if (!(camOk != 0 && t1.Load(int3(bdt, 0)).r == farRaw)) {
        [unroll] for (int ny = -1; ny <= 1; ny++) {
            [unroll] for (int nx = -1; nx <= 1; nx++) {
                const int n = (ny + 1) * 3 + nx + 1;
                if (tsky[n] || abs(tz[n] - iz) > 0.03 * iz) continue;
                const int2 tn = clamp(c + int2(nx, ny), lo, hi);
                float2 rn = t0.Load(int3(tn, 0)).xy;
                if (any(!isfinite(rn)) || (invalid != 0 && rn.x == invalid) || any(abs(rn * mvScale) > 0.5)) continue;
                // per texel of distance from the chosen texel (a smooth gradient reads the same from
                // any tap; the 3x3 is centred on c, not on bt)
                const float dist = length(float2(tn - bt));
                if (dist < 0.5) continue;
                float2 dm = (rn * mvScale - m) * mvRect.zw;
                if (all(isfinite(dm))) sp = max(sp, min(length(dm) / dist, 64));
            }
        }
    }
    if (any(!isfinite(m)) || any(abs(m) > 0.5)) return float4(0, 0, iz, 0);  // absurd (a cut, a broken frame): no motion
    bool ok;
    float2 v = HeadFlow(buv, iz, ok) - m;  // previous -> current, minus what the head did
    if (!ok || any(!isfinite(v))) return float4(0, 0, iz, 0);
    float l = length(v);
    if (l > maxShift) v *= maxShift / l;
    return float4(v, iz, sp);
}

// Warp: the eye image at the headset frame's time, f game frames after it was rendered for.
float4 FieldTexel(int2 t)
{
    float4 v = t1.Load(int3(t, 0));
    return all(isfinite(v)) ? v : float4(0, 0, 0, 0);
}

// The field at uv, depth-aware bilinear: of the four texels around uv only those within 3% of the
// nearest texel's 1/distance (its layer) are blended, so within a surface the displacement is smooth
// (the field is at render resolution, the eyes ~1.5x larger: a nearest fetch stepped in blocks) and
// across a depth edge a thin part keeps its own motion, as with the nearest fetch.
// xy = motion per game frame (uv), z = the nearest texel's 1/distance (larger = nearer; the search's
// layers), w = the field pass's motion spread within the surface, blended the same way (continuous
// within a layer, so the warp's reduction by it makes no steps of its own).
float4 FieldAt(float2 uv)
{
    // (the field covers fieldUse of its texture: the extent in use; fieldHalf = half a texel)
    const float2 ext = fieldUse / (2 * fieldHalf);
    const int2 hi = max(int2(ext + 0.5) - 1, 0);
    const float2 tc = saturate(uv) * ext - 0.5;  // texel centres at integers
    const float2 b = floor(tc);
    const float2 w = tc - b;
    float4 s[4];
    [unroll] for (int j = 0; j < 4; j++) s[j] = FieldTexel(clamp(int2(b) + int2(j & 1, j >> 1), 0, hi));
    // the nearest texel is the corner with the larger weight on each axis (selects, not an index:
    // keeps s in registers)
    const float4 r0 = w.x >= 0.5 ? s[1] : s[0];
    const float4 r1 = w.x >= 0.5 ? s[3] : s[2];
    const float4 r = w.y >= 0.5 ? r1 : r0;
    float3 acc = 0;
    float wsum = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        float wt = ((k & 1) ? w.x : 1 - w.x) * ((k >> 1) ? w.y : 1 - w.y);
        if (abs(s[k].z - r.z) <= 0.03 * r.z) {
            acc += wt * s[k].xyw;
            wsum += wt;
        }
    }
    const float3 a = wsum > 1e-6 ? acc / wsum : r.xyw;
    return float4(a.xy, r.z, a.z);
}

// Backward search: the source point p with p + f * field(p) = uv. Candidates are the fixed-point
// steps p_k+1 = uv - f * field(p_k) from p_0 = uv. A candidate is a solution when it lands within
// about a field texel of uv. Depth decides only between layers clearly apart (1/distance more than
// 5% apart): a nearer layer's solution wins (a thin railing in front of the moving world keeps its
// place); within one layer the later, better converged solution wins. No solution: if the
// candidates span two layers, a disocclusion (the world revealed beside a thin part, where the plain
// fixed point flips between the part and the background and showed the part twice), filled from
// the background side: the farthest candidate's own source pixel, unless that lies far behind uv's
// own surface (then uv's own source is kept, see 'kept'); on one surface (strong gradients, large f)
// the last candidate, as the plain fixed point.
float4 warp(V i) : SV_Target
{
    float2 uv = i.pos.xy / size;
    const float2 ext = fieldUse / (2 * fieldHalf);  // the field's extent in use (texels)
    float2 p = uv;
    float2 hit = uv, back = uv, plain = uv, last = uv;
    float hitZ = -1, backZ = 1e30, frontZ = -1, uvZ = 0;
    float hitSp = 0, backSp = 0, lastSp = 0, uvSp = 0;  // the motion spread (FieldAt's w) there
    bool found = false;
    [unroll] for (int k = 0; k < 5; k++) {
        float4 s = FieldAt(p);
        float2 d = f * s.xy;
        float l = length(d);
        if (l > maxShift) d *= maxShift / l;
        // where this candidate's pixel goes, against uv (field texels); the tolerance grows with the
        // displacement (smooth fields converge to well under that in a few steps)
        float2 e = (p + d - uv) * ext;
        float tol = 0.75 + 0.15 * length(d * ext);
        if (dot(e, e) <= tol * tol && (!found || s.z > hitZ * 0.95)) { hitZ = s.z; hit = p; hitSp = s.w; found = true; }
        if (s.z < backZ) { backZ = s.z; back = p; backSp = s.w; }
        frontZ = max(frontZ, s.z);
        if (k == 0) { uvZ = s.z; uvSp = s.w; }
        last = p;
        lastSp = s.w;
        if (k == 3) plain = p;  // what three plain fixed-point steps fetched
        p = uv - d;
    }
    const bool hole = !found && backZ < frontZ * 0.95;
    float2 src = found ? hit : hole ? back : last;
    // A hole never fills from a surface far behind uv's own (1/distance under 70% of uv's: at least
    // ~43% farther, so a single receding surface, e.g. grazing ground, is not caught): where it is (uv on a fast thin part, e.g. a reel's tine rising in front of the reel's
    // tube, the farthest candidate the ground a tine displacement away), filling from it cut a
    // see-through box into the tine and the tube. Such a pixel keeps its own source (the part as
    // rendered: a lagging tine, or a wide moving part stretched by its disocclusion, never a hole). Beside a static railing the farthest
    // candidate is uv itself, so nothing changes there.
    const bool kept = hole && backZ < uvZ * 0.7;
    if (kept) src = uv;
    // Where the motion within one surface disagrees strongly between neighbouring texels (a tine and
    // the tube behind it at about one depth, a reel's arms against the static header frame; a rigid
    // rotation alone parts neighbours by only ~omega per game frame), the linear vectors fold or tear
    // the warped image into fragments: the displacement there is reduced toward the plain image (a
    // slightly lagging part, not broken pieces; in a filled hole the part may smear into it). g: how
    // far neighbouring texels' displacements part at this f (field texels), at uv and at the chosen
    // source, per texel; from 0.75 on the warp is reduced, from 2 on (neighbours cross: a fold) uv
    // shows its own pixel.
    const float g = f * max(uvSp, found ? hitSp : hole ? backSp : lastSp);
    const float keep = 1 - smoothstep(0.75, 2.0, g);
    const float2 picked = src;  // (the search's choice, for the picks counter)
    src = uv + (src - uv) * keep;
    float2 disp = (uv - src) * ext;
    if (all((uint2(i.pos.xy) & 15) == 0)) {
        cnt.InterlockedAdd(0, 1);
        if (dot(disp, disp) >= 1) cnt.InterlockedAdd(4, 1);
        if (keep < 0.99) cnt.InterlockedAdd(20, 1);
        if (hole) {
            cnt.InterlockedAdd(8, 1);
            if (kept) cnt.InterlockedAdd(16, 1);
        } else {
            float2 dp = (picked - plain) * ext;
            if (dot(dp, dp) > 1) cnt.InterlockedAdd(12, 1);
        }
    }
    if (debugView != 0) {
        // the field itself: red = horizontal, green = vertical motion per game frame (full at 1/50 of
        // the image), blue = a hole filled from the background, over a dim grey copy of the image;
        // black = no motion relative to the head; magenta = a hole that kept its own source (the
        // farthest candidate was far behind uv's surface: a moving part over a far background); cyan =
        // warp reduced for the motion spread within a surface (brighter: closer to the plain image)
        float2 v = FieldAt(uv).xy;
        float lum = 0.2 * dot(t0.SampleLevel(lin, uv, 0).rgb, float3(0.3, 0.6, 0.1));
        if (kept) return float4(1, 0, 1, 1);
        if (keep < 0.99) return float4(0, 1 - 0.5 * keep, 1 - 0.5 * keep, 1);
        return float4(lum + saturate(abs(v.x) * 50), lum + saturate(abs(v.y) * 50), lum + (hole ? 0.6 : 0), 1);
    }
    return float4(t0.SampleLevel(lin, saturate(src), 0).rgb, 1);
}
)";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

constexpr UINT kConsts = 60;      // the cbuffer, in DWORDs (root constants: 64 DWORDs at most with the table and the UAV)
constexpr UINT kSrvSlots = 64;    // per heap, two per pass (a few lists in flight use at most ~24)
constexpr int kSets = warp::kSets;
constexpr UINT kTimerSlots = 8;
constexpr UINT kCnt = 8;              // the warp's search counters (uint; 6 in use)
constexpr UINT kCntBytes = 4 * kCnt;
constexpr size_t kMaxRetired = 12;
// largest displacement (uv): per game frame in the field (an absurd vector is cut down, not
// extrapolated), in all in the warp (a held pair is never pulled a large part of the view across)
constexpr float kMaxField = 0.08f;
constexpr float kMaxWarp = 0.06f;
constexpr DXGI_FORMAT kFieldFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // motion (uv), 1/distance, motion spread

struct Timer {
    ID3D12QueryHeap* heap = nullptr;
    ID3D12Resource*  rb = nullptr;
    double           msPerTick = 0;
    UINT             next = 0;
    int              state[kTimerSlots] = {};  // 0 free, 1 recorded (not executed: reusable), 2 submitted
    ID3D12Fence*     fence[kTimerSlots] = {};
    uint64_t         value[kTimerSlots] = {};
    double           sum = 0;
    uint64_t         n = 0;
    // compositor timer only: the warp's search counters (cumulative, copied after the timestamps)
    bool             cntIn[kTimerSlots] = {};  // the slot's list copied them
    uint32_t         cntNow[kCnt] = {};           // newest snapshot read back
    uint32_t         cntBase[kCnt] = {};          // the snapshot at the previous TakeStats
    uint64_t         cntValue = 0;             // the fence value of cntNow
    bool             cntHave = false, cntBaseSet = false;
};

struct Field {
    ID3D12Resource* tex = nullptr;  // rests in PIXEL_SHADER_RESOURCE; the motion vector texture's size
    uint32_t w = 0, h = 0;          // its size
    uint32_t useW = 0, useH = 0;    // the part the newest field pass wrote (the extent's size)
};

ID3D12Device*         g_dev = nullptr;
bool                  g_failed = false;  // Init failed for this device: not retried
ID3D12RootSignature*  g_root = nullptr;
ID3D12PipelineState*  g_fieldPso = nullptr;
ID3D12PipelineState*  g_warpPso = nullptr;
DXGI_FORMAT           g_warpFormat = DXGI_FORMAT_UNKNOWN;
ID3D12DescriptorHeap* g_srv[2] = {};  // per queue (each thread's own ring)
UINT                  g_srvNext[2] = {};
UINT                  g_srvInc = 0;
ID3D12DescriptorHeap* g_rtv = nullptr;  // one per field texture
UINT                  g_rtvInc = 0;
Field                 g_field[kSets][2];
ID3D12Resource*       g_cnt = nullptr;  // the warp's search counters (UAV, u1); rests in COMMON
std::vector<ID3D12Resource*> g_retired;  // replaced field textures (freed at Shutdown, the GPU idle)
Timer                 g_timer[2];

bool g_onceBits[16] = {};
bool Once(int k)
{
    if (g_onceBits[k]) return false;
    g_onceBits[k] = true;
    return true;
}

ID3DBlob* Compile(PFN_D3DCompile compile, const char* entry, const char* target)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = compile(kShader, strlen(kShader), "fs25vr_warp", nullptr, nullptr, entry, target,
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        Log("spacewarp: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        if (err) err->Release();
        return nullptr;
    }
    if (err) err->Release();
    return code;
}

ID3D12PipelineState* MakePso(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rt)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_root;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffff;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = rt;
    pd.SampleDesc.Count = 1;
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        Log("spacewarp: CreateGraphicsPipelineState (target format %d) failed 0x%08lx", (int)rt, (unsigned long)hr);
        return nullptr;
    }
    return pso;
}

bool MakeTimer(Timer& t, ID3D12CommandQueue* q)
{
    UINT64 freq = 0;
    if (!q || FAILED(q->GetTimestampFrequency(&freq)) || !freq) return false;
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * kTimerSlots, 0};
    if (FAILED(g_dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&t.heap)))) return t.heap = nullptr, false;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 48 * kTimerSlots;  // timestamps (16 per slot), then (compositor) the search counters (32 per slot)
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&t.rb)))) {
        t.heap->Release();
        t.heap = nullptr;
        return t.rb = nullptr, false;
    }
    t.msPerTick = 1000.0 / (double)freq;
    return true;
}

// Reads the submitted slots whose lists are done.
void Poll(Timer& t)
{
    for (UINT s = 0; s < kTimerSlots; s++) {
        if (t.state[s] != 2) continue;
        const UINT64 c = t.fence[s]->GetCompletedValue();
        if (c == UINT64_MAX || c < t.value[s]) continue;  // (UINT64_MAX: device lost)
        t.state[s] = 0;
        void* data = nullptr;
        const D3D12_RANGE rr = {(SIZE_T)s * 16, (SIZE_T)s * 16 + 16};
        if (FAILED(t.rb->Map(0, &rr, &data)) || !data) continue;
        uint64_t ts[2];
        memcpy(ts, (const BYTE*)data + s * 16, sizeof(ts));
        const D3D12_RANGE none = {0, 0};
        t.rb->Unmap(0, &none);
        if (ts[1] >= ts[0] && ts[1] - ts[0] < (uint64_t)(1000.0 / t.msPerTick)) {  // (under a second: plausible)
            t.sum += (double)(ts[1] - ts[0]) * t.msPerTick;
            t.n++;
        }
        if (t.cntIn[s]) {
            t.cntIn[s] = false;
            const SIZE_T off = (SIZE_T)kTimerSlots * 16 + (SIZE_T)s * kCntBytes;
            const D3D12_RANGE cr = {off, off + kCntBytes};
            if (t.value[s] >= t.cntValue && SUCCEEDED(t.rb->Map(0, &cr, &data)) && data) {
                memcpy(t.cntNow, (const BYTE*)data + off, kCntBytes);
                t.rb->Unmap(0, &none);
                t.cntValue = t.value[s];
                t.cntHave = true;
            }
        }
    }
}

DXGI_FORMAT MvReadFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16_TYPELESS: return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS: return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT DepthReadFormat(DXGI_FORMAT family)
{
    switch (family) {
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// Two SRVs (t0, t1) in the next slots of queue q's ring; returns the table's GPU handle.
D3D12_GPU_DESCRIPTOR_HANDLE Srvs(Queue q, ID3D12Resource* r0, DXGI_FORMAT f0, ID3D12Resource* r1, DXGI_FORMAT f1)
{
    const UINT slot = (g_srvNext[q] += 2, g_srvNext[q] - 2) % kSrvSlots;  // (kSrvSlots even: never wraps mid-pair)
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_srv[q]->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_srv[q]->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot * g_srvInc;
    gpu.ptr += (UINT64)slot * g_srvInc;
    ID3D12Resource* r[2] = {r0, r1};
    const DXGI_FORMAT f[2] = {f0, f1};
    for (int i = 0; i < 2; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = f[i];
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu;
        h.ptr += (SIZE_T)i * g_srvInc;
        g_dev->CreateShaderResourceView(r[i], &sd, h);
    }
    return gpu;
}

void Draw(ID3D12GraphicsCommandList* cl, Queue q, ID3D12PipelineState* pso, const float* consts,
          D3D12_GPU_DESCRIPTOR_HANDLE table, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h,
          D3D12_GPU_VIRTUAL_ADDRESS uav = 0)
{
    cl->SetGraphicsRootSignature(g_root);
    cl->SetPipelineState(pso);
    cl->SetDescriptorHeaps(1, &g_srv[q]);
    cl->SetGraphicsRoot32BitConstants(0, kConsts, consts, 0);
    cl->SetGraphicsRootDescriptorTable(1, table);
    if (uav) cl->SetGraphicsRootUnorderedAccessView(2, uav);
    D3D12_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)w, (LONG)h};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);
}

D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    return b;
}

D3D12_CPU_DESCRIPTOR_HANDLE FieldRtv(int set, int eye)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtv->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)(set * 2 + eye) * g_rtvInc;
    return h;
}

// The field texture of set/eye at w x h (made or replaced as needed).
bool EnsureField(int set, int eye, uint32_t w, uint32_t h)
{
    Field& fl = g_field[set][eye];
    if (fl.tex && fl.w == w && fl.h == h) return true;
    fl.useW = fl.useH = 0;
    if (fl.tex && g_retired.size() >= kMaxRetired) {
        if (Once(3)) Log("spacewarp: the motion vector size changed too often; no warp until the next session");
        return false;
    }
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = kFieldFormat;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource* t = nullptr;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                nullptr, IID_PPV_ARGS(&t));
    if (FAILED(hr) || !t) {
        if (Once(4)) Log("spacewarp: creating the field texture %ux%u failed (0x%08lx)", w, h, (unsigned long)hr);
        return false;
    }
    // (the compositor may still have a warp with the old one queued: kept until the GPU is idle)
    if (fl.tex) g_retired.push_back(fl.tex);
    fl.tex = t;
    fl.w = w;
    fl.h = h;
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = kFieldFormat;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(t, &rd, FieldRtv(set, eye));
    if (set == 0 && eye == 0) Log("spacewarp: field textures %ux%u (format %d)", w, h, (int)kFieldFormat);
    return true;
}

} // namespace

namespace warp {

bool Init(ID3D12Device* device, DXGI_FORMAT chainFormat, ID3D12CommandQueue* gameQueue, ID3D12CommandQueue* compQueue)
{
    if (g_dev == device && !g_failed && g_warpPso && g_warpFormat == chainFormat) return true;
    if (g_failed && g_dev == device) return false;
    Shutdown();
    g_dev = device;
    g_failed = true;  // until everything below is made
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) {
        Log("spacewarp: d3dcompiler_47.dll not available; no warp");
        return false;
    }
    ID3DBlob* vs = Compile(compile, "vs", "vs_5_0");
    ID3DBlob* fps = Compile(compile, "field", "ps_5_0");
    ID3DBlob* wps = Compile(compile, "warp", "ps_5_0");
    auto drop = [&] {
        if (vs) vs->Release();
        if (fps) fps->Release();
        if (wps) wps->Release();
    };
    if (!vs || !fps || !wps) return drop(), false;

    D3D12_DESCRIPTOR_RANGE range = {};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2;
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = kConsts;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // the warp's counters (u1: ps_5_0 shares u0 with the render target)
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 1;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 3;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &ss;
    ID3DBlob* rsBlob = nullptr;
    ID3DBlob* rsErr = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &rsErr))) {
        Log("spacewarp: root signature serialize failed");
        if (rsErr) rsErr->Release();
        return drop(), false;
    }
    HRESULT hr = device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&g_root));
    rsBlob->Release();
    if (FAILED(hr)) {
        g_root = nullptr;
        Log("spacewarp: CreateRootSignature failed 0x%08lx", (unsigned long)hr);
        return drop(), false;
    }
    g_fieldPso = MakePso(vs, fps, kFieldFormat);
    g_warpPso = MakePso(vs, wps, chainFormat);
    drop();
    if (!g_fieldPso || !g_warpPso) return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kSrvSlots;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    for (auto*& h : g_srv)
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&h)))) {
            h = nullptr;
            Log("spacewarp: CreateDescriptorHeap failed");
            return false;
        }
    g_srvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC rh = {};
    rh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rh.NumDescriptors = kSets * 2;
    if (FAILED(device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&g_rtv)))) {
        g_rtv = nullptr;
        Log("spacewarp: CreateDescriptorHeap (RTV) failed");
        return false;
    }
    g_rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    {
        D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kCntBytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                   IID_PPV_ARGS(&g_cnt)))) {
            g_cnt = nullptr;
            Log("spacewarp: creating the counter buffer failed");
            return false;
        }
    }
    // GPU timing is optional
    if (!MakeTimer(g_timer[kGame], gameQueue) || !MakeTimer(g_timer[kComp], compQueue)) Log("spacewarp: no GPU timing");
    g_warpFormat = chainFormat;
    g_failed = false;
    Log("spacewarp: warp passes ready (target format %d)", (int)chainFormat);
    return true;
}

void Shutdown()
{
    auto drop = [](auto*& p) {
        if (p) p->Release();
        p = nullptr;
    };
    for (auto& s : g_field)
        for (Field& f : s) drop(f.tex), f = Field{};
    for (ID3D12Resource* t : g_retired) t->Release();
    g_retired.clear();
    for (Timer& t : g_timer) {
        drop(t.heap);
        drop(t.rb);
        t = Timer{};
    }
    drop(g_rtv);
    drop(g_cnt);
    for (auto*& h : g_srv) drop(h);
    drop(g_fieldPso);
    drop(g_warpPso);
    drop(g_root);
    g_warpFormat = DXGI_FORMAT_UNKNOWN;
    g_dev = nullptr;
    g_failed = false;
}

bool RecordField(ID3D12GraphicsCommandList* cl, int set, int eye, const FieldInputs& in)
{
    if (g_failed || !g_fieldPso || !g_srv[kGame] || !g_rtv || set < 0 || set >= kSets || eye < 0 || eye > 1 || !in.mv ||
        !in.depth)
        return false;
    const DXGI_FORMAT mf = MvReadFormat(in.mvFormat), df = DepthReadFormat(in.depthFormat);
    if (mf == DXGI_FORMAT_UNKNOWN || df == DXGI_FORMAT_UNKNOWN) {
        if (Once(5)) Log("spacewarp: motion vector format %d / depth format %d not readable; no warp", (int)in.mvFormat, (int)in.depthFormat);
        return false;
    }
    const uint32_t w = in.mvRect[2], h = in.mvRect[3];
    if (!w || !h || !in.depthRect[2] || !in.depthRect[3] || w > in.mvTexW || h > in.mvTexH) return false;
    // the field texture has the vector texture's size (fixed: the engine's max render size), so an
    // extent change (dynamic resolution, another DLSS mode) does not replace it
    if (!EnsureField(set, eye, in.mvTexW, in.mvTexH)) return false;
    Field& fl = g_field[set][eye];
    fl.useW = w, fl.useH = h;
    ID3D12Resource* fieldTex = fl.tex;
    float c[kConsts] = {};
    memcpy(c + 0, in.tanCur, 16);
    memcpy(c + 4, in.tanPrev, 16);
    memcpy(c + 8, in.rel, 48);
    for (int i = 0; i < 4; i++) c[20 + i] = (float)in.mvRect[i], c[24 + i] = (float)in.depthRect[i];
    c[28] = in.mvScale[0];
    c[29] = in.mvScale[1];
    c[30] = in.invZ0;
    c[31] = in.invZ1;
    c[32] = in.invalidValue;
    c[33] = kMaxField;
    c[34] = (float)w;
    c[35] = (float)h;
    c[42] = in.farRaw;
    c[43] = in.camOk ? 1.0f : 0.0f;
    memcpy(c + 44, in.clipToPrev, 64);
    D3D12_RESOURCE_BARRIER b[3] = {
        Transition(in.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(in.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(fieldTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    cl->ResourceBarrier(3, b);
    Draw(cl, kGame, g_fieldPso, c, Srvs(kGame, in.mv, mf, in.depth, df), FieldRtv(set, eye), w, h);
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    cl->ResourceBarrier(3, b);
    return true;
}

bool CanWarp(int set, int eye, DXGI_FORMAT srcFormat)
{
    if (g_failed || !g_warpPso || !g_srv[kComp] || !g_rtv || !g_cnt || set < 0 || set >= kSets || eye < 0 || eye > 1) return false;
    const Field& fl = g_field[set][eye];
    return fl.tex && fl.useW && fl.useH && srcFormat == g_warpFormat;
}

bool RecordWarp(ID3D12GraphicsCommandList* cl, int set, int eye, ID3D12Resource* src, DXGI_FORMAT srcFormat,
                D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, float f, bool debugView)
{
    if (!CanWarp(set, eye, srcFormat) || !src || !w || !h) return false;
    const Field& fl = g_field[set][eye];
    ID3D12Resource* fieldTex = fl.tex;
    float c[kConsts] = {};
    c[33] = kMaxWarp;
    c[34] = (float)w;
    c[35] = (float)h;
    c[36] = f;
    c[37] = debugView ? 1.0f : 0.0f;
    c[38] = (float)fl.useW / (float)fl.w;
    c[39] = (float)fl.useH / (float)fl.h;
    c[40] = 0.5f / (float)fl.w;
    c[41] = 0.5f / (float)fl.h;
    // (the counters rest in COMMON between draws: TimerEnd's copy promotes them implicitly)
    D3D12_RESOURCE_BARRIER b[2] = {
        Transition(src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(g_cnt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
    cl->ResourceBarrier(2, b);
    Draw(cl, kComp, g_warpPso, c, Srvs(kComp, src, srcFormat, fieldTex, kFieldFormat), rtv, w, h,
         g_cnt->GetGPUVirtualAddress());
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    cl->ResourceBarrier(2, b);
    return true;
}

int TimerBegin(Queue q, ID3D12GraphicsCommandList* cl)
{
    Timer& t = g_timer[q];
    if (!t.heap) return -1;
    Poll(t);
    const UINT s = t.next % kTimerSlots;
    if (t.state[s] == 2) return -1;  // still in flight: not timed
    t.next++;
    t.state[s] = 1;
    cl->EndQuery(t.heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * s);
    return (int)s;
}

void TimerEnd(Queue q, ID3D12GraphicsCommandList* cl, int slot)
{
    Timer& t = g_timer[q];
    if (!t.heap || slot < 0) return;
    cl->EndQuery(t.heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * slot + 1);
    cl->ResolveQueryData(t.heap, D3D12_QUERY_TYPE_TIMESTAMP, 2 * slot, 2, t.rb, (UINT64)slot * 16);
    t.cntIn[slot] = false;
    if (q == kComp && g_cnt) {
        // the search counters (resting in COMMON: the copy promotes them, they decay after the list)
        cl->CopyBufferRegion(t.rb, (UINT64)kTimerSlots * 16 + (UINT64)slot * kCntBytes, g_cnt, 0, kCntBytes);
        t.cntIn[slot] = true;
    }
}

void TimerSubmitted(Queue q, int slot, ID3D12Fence* fence, uint64_t value)
{
    Timer& t = g_timer[q];
    if (!t.heap || slot < 0 || !fence) return;
    t.state[slot] = 2;
    t.fence[slot] = fence;
    t.value[slot] = value;
}

Stats TakeStats()
{
    Stats s;
    for (int q = 0; q < 2; q++) {
        Timer& t = g_timer[q];
        if (t.heap) Poll(t);
        (q == kGame ? s.fieldMs : s.warpMs) = t.sum;
        (q == kGame ? s.fields : s.warps) = t.n;
        t.sum = 0;
        t.n = 0;
        if (q == kComp && t.cntHave) {
            if (!t.cntBaseSet) memcpy(t.cntBase, t.cntNow, kCntBytes), t.cntBaseSet = true;  // (first window: from here)
            s.px = t.cntNow[0] - t.cntBase[0];  // (uint32 wrap)
            s.moving = t.cntNow[1] - t.cntBase[1];
            s.holes = t.cntNow[2] - t.cntBase[2];
            s.picks = t.cntNow[3] - t.cntBase[3];
            s.kept = t.cntNow[4] - t.cntBase[4];
            s.reduced = t.cntNow[5] - t.cntBase[5];
            memcpy(t.cntBase, t.cntNow, kCntBytes);
        }
    }
    return s;
}

} // namespace warp
