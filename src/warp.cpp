// App spacewarp warp passes (see warp.h, docs/spacewarp.md). Shaders are compiled at run time with
// d3dcompiler_47 like blit.cpp's.
#include "warp.h"
#include "log.h"

#include <windows.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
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
    float2 ext;      // warp: the field's extent in use (texels)
    float2 unused;
    float farRaw;    // field pass: the raw depth value of the far plane (sky, cleared depth)
    float camOk;     // field pass: 1 = c2p0..3 hold clipToPrevClip (row-vector form)
    float4 c2p0;     // field pass: clipToPrevClip rows (clip' = clip * M)
    float4 c2p1;
    float4 c2p2;
    float4 c2p3;
};
Texture2D<float4> t0 : register(t0);  // field pass: motion vectors; warp: the eye image
Texture2D<float4> t1 : register(t1);  // field pass: depth; splat, fill, warp: the field
Texture2D<uint> t2 : register(t2);    // warp: the splat
SamplerState lin : register(s0);
// warp: counters of every 16th pixel in x and y (cumulative, uint wrap; read back with the compositor's
// GPU timer): sampled, moving, holes (pixels filled from the background side: nothing clean
// landed there), edges (a surface blended with another or with the fill), own (nothing lands there and nothing to fill from: the pixel's own source)
RWByteAddressBuffer cnt : register(u1);
RWTexture2D<uint> splatRW : register(u2);  // splat, fill: see 'splat'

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

// The motion (uv per game frame, current -> previous) of the vector texel t, as the engine wrote it.
float2 Raw(int2 t, out bool ok)
{
    const float2 mv = t0.Load(int3(t, 0)).xy;
    const float2 m = mv * mvScale;
    ok = all(isfinite(mv)) && !(invalid != 0 && mv.x == invalid) && all(abs(m) <= 0.5);  // (absurd: a cut, a broken frame)
    return m;
}

// Field pass: forward motion per game frame relative to the head (uv) of each texel and its
// 1/distance (z: larger = nearer). Not dilated: a splat moves exactly the texels of a part. w: a rim
// texel, beside (3x3) a nearer one that moves differently: the image's antialiased edge of that part
// reaches into it, so its colour must not stay behind when the part moves away; stored as that part's
// speed away from it (texels per game frame, >= 0.75). w: 0.5 for an edge texel, beside one far
// behind it (its own antialiased edge): not to fill holes from.
float4 field(V i) : SV_Target
{
    float2 uv = i.pos.xy / mvRect.zw;  // (drawn over the extent's size from the field's origin)
    const int2 lo = int2(mvRect.xy), hi = int2(mvRect.xy + mvRect.zw) - 1;
    const int2 dlo = int2(dRect.xy), dhi = int2(dRect.xy + dRect.zw) - 1;
    const int2 t = clamp(int2(mvRect.xy + uv * mvRect.zw), lo, hi);
    const float raw = t1.Load(int3(clamp(int2(dRect.xy + uv * dRect.zw), dlo, dhi), 0)).r;
    const float iz = max(invZ0 + raw * (invZ1 - invZ0), 0);  // larger: nearer (either depth direction)
    const bool sky = camOk != 0 && raw == farRaw;
    bool mok;
    float2 m = Raw(t, mok);
    if (sky) {
        // sky / cleared depth: an infinitely far point moves with the camera's rotation alone; taken
        // from clipToPrevClip, not the vector texture (whatever the engine wrote there for the sky)
        float4 clip = float4(uv.x * 2 - 1, 1 - uv.y * 2, farRaw, 1);
        float4 pc = clip.x * c2p0 + clip.y * c2p1 + clip.z * c2p2 + clip.w * c2p3;
        m = float2(pc.x / pc.w * 0.5 + 0.5, 0.5 - pc.y / pc.w * 0.5) - uv;
        mok = abs(pc.w) > 1e-6 && all(isfinite(m)) && all(abs(m) <= 0.5);
    }
    if (!mok) m = 0;
    bool hok;
    const float2 hf = HeadFlow(uv, iz, hok);
    const float2 mr = mok || !hok ? m : hf;  // (for the rims: a texel without a vector stays put, v = 0)
    float rim = 0, edge = 0;
    [unroll] for (int k = 0; k < 9; k++) {
        if (k == 4) continue;
        const int2 o = int2(k % 3, k / 3) - 1;
        const float2 ouv = uv + o / mvRect.zw;
        const float oz = invZ0 + t1.Load(int3(clamp(int2(dRect.xy + ouv * dRect.zw), dlo, dhi), 0)).r * (invZ1 - invZ0);
        if (oz < iz * 0.9) edge = 0.5;
        if (oz <= iz * 1.002) continue;
        bool ook, hok2;
        // (relative to the head, as the warp moves them and the replay takes them: the part's speed
        // away from this texel)
        const float2 ho = HeadFlow(ouv, oz, hok2);
        float2 dm = Raw(clamp(t + o, lo, hi), ook) - mr;
        if (hok && hok2) dm -= ho - hf;
        dm *= mvRect.zw;
        // (not one surface's own gradient: a rotating part's rows are a little nearer each and move
        // a little differently; a part in front is further off or moves away faster)
        const float q = dot(dm, dm);
        if (ook && q > 0.75 * 0.75 && (q >= 2 * 2 || oz > iz * 1.03)) rim = max(rim, sqrt(q));
    }
    rim = max(rim, edge);
    if (!mok) return float4(0, 0, iz, rim);
    float2 v = hf - m;  // previous -> current, minus what the head did
    if (!hok || any(!isfinite(v))) return float4(0, 0, iz, rim);
    float l = length(v);
    if (l > maxShift) v *= maxShift / l;
    return float4(v, iz, rim);
}

// ---- splat and warp: positions are field texels, texel centres at integers

// A field texel: its displacement at f (texels), its 1/distance, and the field's w.
float4 Field(int2 t)
{
    float4 v = t1.Load(int3(clamp(t, 0, int2(ext) - 1), 0));
    if (!all(isfinite(v))) return 0;
    // a rim texel (w: how fast the nearer part beside it moves away from it, texels per game frame)
    // counts as one (1) only once that part has moved half a texel; before, it is a mixed texel (0.5)
    // that still shows what is there
    if (v.w >= 0.75) v.w = f * v.w > 0.5 ? 1 : 0.5;
    float2 d = f * v.xy;
    float l = length(d);
    if (l > maxShift) d *= maxShift / l;
    return float4(d * ext, v.z, v.w);
}

// Whether b moves with a: the same displacement within a texel, or on one surface (1/distance within
// 3%) within a few (a strong motion gradient: ground close by, a rotation).
bool Same(float4 a, float4 b)
{
    float2 d = a.xy - b.xy;
    float q = dot(d, d);
    return q < 0.75 * 0.75 || (q < 2 * 2 && abs(a.z - b.z) <= 0.03 * a.z);
}

// Whether b is a part of a's surface (for filling: what moves alike may still be something else).
bool Surface(float4 a, float4 b) { return Same(a, b) && abs(a.z - b.z) <= 0.1 * a.z; }

// The splat: per target texel (field resolution) the nearest field texel that lands on it at f.
// 14 bits nearness (0: nothing landed, a filled hole) | the source texel minus the target, 9 bits each,
// + 256 (enough for a field ~4250 texels wide at the 0.06 uv limit; a longer offset is dropped).
// Nearness: log2(1/distance), 0.14% steps over 2^-10..2^6, then 1 for a clean texel, 0 for a rim.
uint Pack(uint near, int2 off) { return near << 18 | uint(off.x + 256) << 9 | uint(off.y + 256); }
int2 Off(uint s) { return int2(s >> 9 & 511, s & 511) - 256; }
bool Solid(uint s) { return (s >> 18 & 1) != 0; }  // a clean texel landed
bool Fits(int2 off) { return all(off > -256) && all(off < 256); }

[numthreads(8, 8, 1)]
void clear(uint3 id : SV_DispatchThreadID)
{
    splatRW[id.xy] = 0;
}

// Each field texel goes to the (up to) four texels around its landing point, so a stretched surface
// (up to 1.8 times) has no cracks; the warp checks the exact coverage.
// A surface that goes on behind something nearer and narrow (a bar behind a tine), seen on both sides
// of it, goes to where its hidden part comes out too, as a rim texel: else what is far behind lands
// there and cuts it.
[numthreads(8, 8, 1)]
void splat(uint3 id : SV_DispatchThreadID)
{
    const int2 s = id.xy, n = int2(ext);
    if (any(s >= n)) return;
    const float4 a = Field(s);
    const float2 l = s + a.xy;
    const int2 b = floor(l);
    const float2 w = l - b;
    const uint near = 2 + uint(clamp((log2(max(a.z, 1e-6)) + 10) / 16, 0, 1) * 8190) * 2 + (a.w < 1);
    const int2 lo = int2(w > 0.9), hi = int2(w >= 0.1);
    [loop] for (int y = lo.y; y <= hi.y; y++) {
        [loop] for (int x = lo.x; x <= hi.x; x++) {
            const int2 t = b + int2(x, y), off = s - t;
            if (all(t >= 0) && all(t < n) && Fits(off)) InterlockedMax(splatRW[t], Pack(near, off));
        }
    }
    [branch] if (a.w == 1 && dot(a.xy, a.xy) > 1) {  // (one that stands still hides the same things as before)
        [loop] for (int e = 0; e < 4; e++) {
            const int2 dir = int2((e & 2) ? 0 : 1, (e & 2) ? 1 : 0) * ((e & 1) ? -1 : 1);
            int span = 0;
            [loop] for (int k = 1; k <= 14; k++) {
                const int2 o = s + dir * k;
                if (any(o < 0) || any(o >= n)) break;
                const float4 b = Field(o);
                if (b.z > a.z * 1.03 && b.z < a.z * 2) continue;
                if (k > 1 && Surface(a, b)) span = k;
                break;
            }
            [loop] for (int h = 1; 2 * h <= span; h++) {  // (the other half comes from the other side)
                const int2 t = int2(round(l + dir * h)), off = s - t;
                if (all(t >= 0) && all(t < n) && Fits(off)) InterlockedMax(splatRW[t], Pack(near, off));
            }
        }
    }
}

static const int2 kDir[8] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1}};
static const int kTurnStep[4] = {3, 6, 11, 18};  // (icurve)
static const int kStep[14] = {1, 2, 3, 4, 5, 6, 8, 10, 13, 17, 22, 29, 38, 50};
static const float kLen[8] = {1, 1, 1, 1, 1.4, 1.4, 1.4, 1.4};

// The closest unmixed texel of a's surface around t, in eight directions, at most 'steps' steps
// away: its source minus t. The target is searched past other surfaces (the part in front).
bool Clean(int2 t, float4 a, int steps, out int2 off)
{
    const int2 n = int2(ext);
    float best = 1e9;
    off = 0;
    [loop] for (int k = 0; k < 8; k++) {
        [loop] for (int i = 0; i < steps; i++) {
            const int2 c = t + kDir[k] * kStep[i];
            if (kStep[i] * kLen[k] >= best || any(c < 0) || any(c >= n)) break;
            const uint v = splatRW[c];
            const int2 o = c + Off(v) - t;
            if (!Solid(v) || !Fits(o)) continue;
            const float4 b = Field(t + o);
            if (b.w != 0 || !Surface(a, b)) continue;
            best = kStep[i] * kLen[k];
            off = o;
            break;
        }
    }
    return best < 1e9;
}

// Where only a rim texel landed: its own surface's clean texel from close by, else it stays.
[numthreads(8, 8, 1)]
void rims(uint3 id : SV_DispatchThreadID)
{
    const int2 t = id.xy;
    if (any(t >= int2(ext))) return;
    const uint v = splatRW[t];
    if (!(v >> 18) || Solid(v)) return;  // (fxc does not short-circuit a condition)
    int2 off;
    [branch] if (Clean(t, Field(t + Off(v)), 5, off)) splatRW[t] = Pack(v >> 18, off);
}

// Holes of the splat (disocclusions): the source texel at the boundary to fill from. In eight
// directions the first texel something landed on is a candidate. One whose surface goes on under the
// hole, hidden in the source behind something nearer (the part that moved away), is the background;
// one whose surface ends there (the part itself) is not. The closest of the former, else the closest;
// a surface far behind what hid it (1/distance under 70%) counts as 1.5 times as far away, so a part
// leaving a tube does not uncover the ground behind the tube. A mixed texel tells the
// surface, not the colour: that comes from the surface's unmixed texels, if there are any.
[numthreads(8, 8, 1)]
void fill(uint3 id : SV_DispatchThreadID)
{
    const int2 t = id.xy, n = int2(ext);
    if (any(t >= n) || splatRW[t] >> 18) return;
    float best = 1e9;
    int2 src = 0;
    [loop] for (int k = 0; k < 8; k++) {
        [loop] for (int i = 0; i < 14; i++) {
            const int2 c = t + kDir[k] * kStep[i];
            if (any(c < 0) || any(c >= n)) break;
            const uint v = splatRW[c];
            if (!(v >> 18)) continue;
            const int2 s = c + Off(v);
            const float4 a = Field(s);
            float score = kStep[i] * kLen[k];
            const int2 ot = int2(round(t - a.xy));
            const float4 o = Field(ot);  // what the source shows where it would come from
            const float ow = t1.Load(int3(clamp(ot, 0, n - 1), 0)).w;  // (its flag as stored: 0.5 = an edge)
            if (!Surface(a, o)) score = o.z > a.z * 1.001 ? score * (a.z < o.z * 0.7 ? 1.5 : 1) : score + 1000;
            else if (ow > 0 && ow < 0.75) score += 1000;  // (its own mixed edge: the part ends there)
            if (score < best && Fits(s - t)) { best = score; src = s - t; }
            break;
        }
    }
    if (best >= 1e9) return;
    const float4 sa = Field(t + src);
    int2 off;
    [branch] if (sa.w != 0) {
        if (Clean(t, sa, 14, off)) src = off;
    }
    splatRW[t] = Pack(0, src);
}

// How much of source point p belongs to a's surface (bilinear coverage by the texels that move with
// it, 0..1), and their displacement there.
float Cover(float2 p, float4 a, out float2 d, out float2 grad)
{
    const float2 b = floor(p), w = p - b;
    float sum = 0;
    float m[4];
    d = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        const int2 o = int2(k & 1, k >> 1);
        const float4 s = Field(int2(b) + o);
        const float wt = ((k & 1) ? w.x : 1 - w.x) * ((k >> 1) ? w.y : 1 - w.y);
        m[k] = (s.w == 1) == (a.w == 1) && Same(a, s);
        sum += m[k] * wt;
        d += m[k] * wt * s.xy;
    }
    d = sum > 1e-4 ? d / sum : a.xy;
    grad = float2((1 - w.y) * (m[1] - m[0]) + w.y * (m[3] - m[2]), (1 - w.x) * (m[2] - m[0]) + w.x * (m[3] - m[1]));
    return sum;
}
float Cover(float2 p, float4 a, out float2 d) { float2 g; return Cover(p, a, d, g); }

float3 Image(float2 p) { return t0.SampleLevel(lin, saturate((p + 0.5) / ext), 0).rgb; }

// The colour of the background at x in a hole, from source texel s of it at the hole's boundary
// (t: the hole's texel): where the surface is seen it is sampled where it comes from, else its
// boundary is stretched over the hole.
float3 FillColour(float2 x, int2 t, int2 s)
{
    const float4 a = Field(s);
    float2 d;
    if (Cover(x - a.xy, a, d) > 0.75) return Image(x - d);
    const float2 l = s + a.xy;
    float2 n = l - t;
    n = dot(n, n) > 1e-4 ? normalize(n) : 0;
    const float2 e = x - l;
    float2 q = s + e - n * dot(e, n);  // on the boundary
    // (only where its bilinear footprint is that surface and no rim texel: a slanted boundary
    // would take the colour of what hid it)
    const int2 qb = floor(q);
    [unroll] for (int k = 0; k < 4; k++) {
        const float4 c = Field(qb + int2(k & 1, k >> 1));
        if (c.w == 1 || !Surface(a, c)) q = s;
    }
    return Image(q);
}

// Warp: the eye image at the headset frame's time, f game frames after it was rendered for. The
// surfaces that may show at uv are those the splat has in the four texels around it; each one's
// source point is refined at display resolution (p = uv - its displacement there) and counts by
// how far that point belongs to the surface, nearest first. What is left uncovered is background:
// a surface one texel further out, or the hole fill.
float4 warp(V i) : SV_Target
{
    const float2 uv = i.pos.xy / size;
    const float2 x = uv * ext - 0.5;
    const int2 n = int2(ext);
    const int2 b = floor(x);
    int2 t[4];
    uint g[4];
    [unroll] for (int k = 0; k < 4; k++) {
        t[k] = clamp(b + int2(k & 1, k >> 1), 0, n - 1);
        g[k] = t2.Load(int3(t[k], 0));
    }
    float3 col = 0;
    float4 last = 0;
    float left = 1;      // what is not covered yet
    int layers = 0;
    float2 disp = 0;     // the first surface's displacement
    bool hole = false, own = false;
    float4 miss = 0;     // the nearest surface that lands here but does not cover uv: not the background
    bool missed = false;
    [loop] for (int it = 0; it < 4 && left > 0.02; it++) {
        uint m = 0;
        int mk = 0;
        [unroll] for (int j = 0; j < 4; j++)
            if (Solid(g[j]) && g[j] >> 18 > m) { m = g[j] >> 18; mk = j; }
        if (!m) break;
        const float4 a = Field(t[mk] + Off(g[mk]));
        g[mk] &= 0x3ffff;
        if (layers > 0 && Same(last, a)) continue;
        float2 d, gr;
        float c = Cover(x - a.xy, a, d, gr);
        // (once more from where its texels around say it comes from: one step towards p + d(p) = x)
        [branch] if (c > 0.02) c = Cover(x - d, a, d, gr);
        if (c <= 0.02) {
            if (!missed) { miss = a; missed = true; }
            continue;
        }
        // the edge: how much of the image's pixel is this surface, from its colour between the
        // surface's (inside) and what was behind it in the source (outside, across the edge of
        // the texels that move with it), so the image's antialiased edge goes with the surface and
        // what was behind it is replaced; with too little contrast, the coverage
        const float3 cs = Image(x - d);
        float alpha = smoothstep(0.02, 0.3, c);
        float3 pre = alpha * cs;
        const float gl = length(gr);
        [branch] if (c < 0.98 && gl > 0.05) {
            const float2 nn = gr / gl;  // into the surface
            const float3 fc = Image(x - d + nn), bc = Image(x - d - 1.5 * nn);
            const float3 fb = fc - bc;
            const float q = dot(fb, fb);
            if (q > 0.01) {
                alpha = max(saturate(dot(cs - bc, fb) / q), smoothstep(0.7, 1, c));
                pre = max(cs - (1 - alpha) * bc, 0);
            }
        }
        if (alpha <= 0.02) {
            if (!missed && layers == 0) { miss = a; missed = true; }  // (behind a drawn one: a background)
            continue;
        }
        col += left * pre;
        left *= 1 - alpha;
        if (layers == 0) disp = d;
        last = a;
        layers++;
    }
    if (left > 0.02) {
        // the background: the fill of a hole texel around uv, else the closest other surface in the
        // ring around the four texels
        float bd = 1e9;
        int2 bt = 0, bs = 0;
        bool found = false, isHole = false;
        float xd = 1e9;
        int2 xt = 0, xs = 0;
        [loop] for (int r = 0; r < 16; r++) {
            const int2 tt = clamp(b + int2(r & 3, r >> 2) - 1, 0, n - 1);
            const uint v = t2.Load(int3(tt, 0));
            if (!v) continue;
            const float2 e = x - tt;
            const float4 a = Field(tt + Off(v));
            float dist = dot(e, e);
            if (Solid(v)) {
                if (missed && Surface(miss, a)) {  // (only if nothing else is around)
                    if (dist < xd) { xd = dist; xt = tt; xs = tt + Off(v); }
                    continue;
                }
                if (layers > 0 && Same(last, a)) continue;
                if (layers > 0 && a.z > last.z) continue;
            }
            if (dist < bd) { bd = dist; bt = tt; bs = tt + Off(v); found = true; isHole = !Solid(v); }
        }
        if (!found && layers == 0 && xd < 1e9) { bt = xt; bs = xs; found = true; }
        if (found) {
            col += left * FillColour(x, bt, bs);
            hole = isHole;
        } else if (left < 0.9) {
            col /= 1 - left;
        } else {
            col = Image(x);
            own = true;
        }
    }
    if (all((uint2(i.pos.xy) & 15) == 0)) {
        cnt.InterlockedAdd(0, 1);
        if (dot(disp, disp) >= 1) cnt.InterlockedAdd(4, 1);
        if (hole) cnt.InterlockedAdd(8, 1);
        if (layers > 1 || (layers == 1 && left > 0.02)) cnt.InterlockedAdd(12, 1);
        if (own) cnt.InterlockedAdd(16, 1);
    }
    if (debugView != 0) {
        // the field itself: red = horizontal, green = vertical motion per game frame (full at 1/50 of
        // the image), blue = a hole filled from the background, over a dim grey copy of the image;
        // black = no motion relative to the head; magenta = nothing found (the pixel's own source)
        if (own) return float4(1, 0, 1, 1);
        const float2 v = abs(t1.Load(int3(clamp(int2(round(x)), 0, n - 1), 0)).xy);
        const float lum = 0.2 * dot(Image(x), float3(0.3, 0.6, 0.1));
        return float4(lum + saturate(v * 50), lum + (hole ? 0.6 : 0), 1);
    }
    return float4(col, 1);
}
)";

// ---- interpolation between two game frames (RecordInterp): n-1 (t3 its image, t4 its field) and n
// (t0, t1), seen from n's eye view, f of the way from n-1 to n. Positions are field texels.
const char* kInterpShader = R"(
Texture2D<float4> t3 : register(t3);       // the eye image of n-1
Texture2D<float4> t4 : register(t4);       // the field of n-1 (its motion n-2 -> n-1)
Texture2D<float4> t5 : register(t5);       // the motion n-1 -> n of n-1's texels (iflow)
RWTexture2D<uint> markRW : register(u3);   // per texel of n-1: n's texel that shows the same (as the splat)
Texture2D<uint> t6 : register(t6);         // how n's / n-1's texel turns from n-1 to n (icurve, iflow): see Back
RWTexture2D<uint> turnRW : register(u5);   // t6 while it is written: two halves (radians)
RWTexture2D<float4> flowRW : register(u4); // t5 while it is written: xy that; z, w: how far n's / n-1's texel here
                                           // keeps its shading in place (0..1, see Shading)

static const float kAlike = 0.06;  // 1/distance of one surface in the two frames, relative
// ... of one that moves by v (texels): it may come closer or go away too, by 0.3 of what it moves across the view
// (a tilted steering wheel's rim; all of it also pairs reel parts with what is behind them)
float AlikeZ(float2 v)
{
    const float2 t = v / ext * float2(tanCur.y - tanCur.x, tanCur.w - tanCur.z);
    return min(kAlike + 0.3 * length(t), 0.3);
}

// How far before its place in n a point is at f, when it moved by v from n-1 to n while its surroundings turned
// by -'turn' in the image (turn: from n back to n-1): back along the arc between its two ends, which stay exact (turn 0: the straight line).
// A steering wheel turns by tens of degrees a game frame: on the chords its rim would shrink.
float2 Back(float2 v, float turn)
{
    const float s = 1 - f;
    if (abs(turn) < 0.01) return s * v;
    const float a = 0.5 * (s - 1) * turn, k = sin(0.5 * s * turn) / sin(0.5 * turn);
    const float co = cos(a) * k, si = sin(a) * k;
    return float2(co * v.x - si * v.y, si * v.x + co * v.y);
}
float TurnCur(int2 s) { return f16tof32(t6.Load(int3(clamp(s, 0, int2(ext) - 1), 0)) & 0xffff); }
float TurnPrev(int2 s) { return f16tof32(t6.Load(int3(clamp(s, 0, int2(ext) - 1), 0)) >> 16); }

// A field texel: motion per game frame (texels), 1/distance, flag (rim speed, 0.5 edge, 0).
float4 Cur(int2 t)
{
    const float4 v = t1.Load(int3(clamp(t, 0, int2(ext) - 1), 0));
    return all(isfinite(v)) ? float4(v.xy * ext, v.zw) : 0;
}
// The same of n-1: its motion to n (as iflow found it; texels), 1/distance in n-1's view, flag.
float4 Prev(int2 t)
{
    const int2 c = clamp(t, 0, int2(ext) - 1);
    return float4(t5.Load(int3(c, 0)).xy, t4.Load(int3(c, 0)).zw);
}
// As the field has it: the motion of the game frame before.
float4 PrevRaw(int2 t)
{
    const float4 v = t4.Load(int3(clamp(t, 0, int2(ext) - 1), 0));
    return all(isfinite(v)) ? float4(v.xy * ext, v.zw) : 0;
}
// Where a point that stands still relative to the head, at p in n's view, is in n-1's image.
float2 ToPrev(float2 p, float iz)
{
    bool ok;
    const float2 h = HeadFlow((p + 0.5) / ext, iz, ok);
    return ok ? p + h * ext : p;
}
// The other way: from n-1's image to n's view; iz becomes the 1/distance there.
float2 FromPrev(float2 p, inout float iz)
{
    const float2 uv = (p + 0.5) / ext;
    const float z = 1.0 / max(iz, 1e-6);
    const float3 q = float3(lerp(tanPrev.x, tanPrev.y, uv.x) * z, lerp(tanPrev.w, tanPrev.z, uv.y) * z, -z)
                     - float3(rel0.w, rel1.w, rel2.w);
    const float3 c = rel0.xyz * q.x + rel1.xyz * q.y + rel2.xyz * q.z;  // (a rotation: its transpose)
    if (c.z > -1e-4) return p;
    iz = -1 / c.z;
    const float2 t = c.xy * iz;
    return float2((t.x - tanCur.x) / (tanCur.y - tanCur.x), (tanCur.w - t.y) / (tanCur.w - tanCur.z)) * ext - 0.5;
}
uint Near(float iz) { return 1 + uint(clamp((log2(max(iz, 1e-6)) + 10) / 16, 0, 1) * 8190); }
// Offsets of up to 511 texels: the field's limit (kMaxFieldInterp) at 2044 texels, a wheel's rim (0.15 uv) at 3400.
int2 OffI(uint s) { return int2(s >> 10 & 1023, s & 1023) - 512; }
bool FitsI(int2 off) { return all(off > -512) && all(off < 512); }
uint PackO(int2 off) { return uint(off.x + 512) << 10 | uint(off.y + 512); }
// A mark: 12 bits nearness (0: none) | the offset to n's texel.
uint PackM(uint near, int2 off) { return max(near >> 1, 1) << 20 | PackO(off); }
bool AlikeM(uint m, uint near, float2 v)  // (Near has 512 steps to a doubling, a mark 256)
{
    return m && abs(int(m >> 20) - int(near >> 1)) <= int(ceil(log2(1 + AlikeZ(v)) * 256));
}

// The splat: 11 bits nearness (0: nothing landed) | 1: the source texel is n's, 0: n-1's | its offset.
uint PackI(uint near, bool cur, int2 off) { return (near ? max(near >> 2, 1) : 0) << 21 | (cur ? 1u << 20 : 0) | PackO(off); }
bool IsCur(uint s) { return (s >> 20 & 1) != 0; }

// A splatted texel: where it is at f (xy) and its 1/distance in n's view; v: its field texel.
float3 Land(int2 s, bool cur, out float4 v)
{
    if (cur) {
        v = Cur(s);
        return float3(s - Back(v.xy, TurnCur(s)), v.z);
    }
    v = Prev(s);
    float iz = v.z;
    const float2 p = FromPrev(s, iz);
    return float3(p + v.xy - Back(v.xy, TurnPrev(s)), iz);
}

void Put(float2 l, int2 s, uint near, bool cur)
{
    const int2 n = int2(ext), b = floor(l);
    const float2 w = l - b;
    const int2 lo = int2(w > 0.9), hi = int2(w >= 0.1);
    [loop] for (int y = lo.y; y <= hi.y; y++)
        [loop] for (int x = lo.x; x <= hi.x; x++) {
            const int2 t = b + int2(x, y), off = s - t;
            if (all(t >= 0) && all(t < n) && FitsI(off)) InterlockedMax(splatRW[t], PackI(near, cur, off));
        }
}

[numthreads(8, 8, 1)]
void iclear(uint3 id : SV_DispatchThreadID)
{
    splatRW[id.xy] = 0;
    markRW[id.xy] = 0;
}

// How n's texel s turns (radians, from n back to n-1): the turn that fits how the motion changes over the same
// surface around it; 0 unless the motion does change like that, and for what hardly moves.
[numthreads(8, 8, 1)]
void icurve(uint3 id : SV_DispatchThreadID)
{
    const int2 s = id.xy, n = int2(ext);
    if (any(s >= n)) return;
    const float4 a = Cur(s);
    float turn = 0;
    [branch] if (dot(a.xy, a.xy) > 9) {
        float2 z = 0;  // the sums of the motion's change over the offset, as complex numbers
        float oo = 0, ee = 0;
        int got = 0;
        [loop] for (int i = 0; i < 4; i++)
            [loop] for (int k = 0; k < 8; k++) {
                const int2 o = kDir[k] * int(kTurnStep[i]), c = s + o;
                if (any(c < 0) || any(c >= n)) continue;
                const float4 b = Cur(c);
                const float2 e = b.xy - a.xy;
                const float q = dot(o, o), d = dot(e, e);
                if (b.w >= 0.75 || abs(b.z - a.z) > kAlike * a.z || d > 1.5 * q + 1) continue;
                z += float2(dot(o, e), o.x * e.y - o.y * e.x);
                oo += q;
                ee += d;
                got++;
            }
        [branch] if (got >= 5) {
            z /= oo;
            // (the share of the change that this explains)
            const float fit = dot(z, z) * oo / max(ee, 1e-4);
            if (z.x < 0.9) turn = clamp(atan2(-z.y, 1 - z.x), -2, 2) * smoothstep(0.5, 0.8, fit) * smoothstep(0.5, 0.5 + 1, length(a.xy) * abs(z.y) / 8);
        }
    }
    turnRW[s] = f32tof16(turn);
}

// n's texels go back along their motion, and mark what they show in n-1.
[numthreads(8, 8, 1)]
void isplat(uint3 id : SV_DispatchThreadID)
{
    const int2 s = id.xy, n = int2(ext);
    if (any(s >= n)) return;
    const float4 a = Cur(s);
    const uint near = Near(a.z);
    Put(s - Back(a.xy, f16tof32(turnRW[s] & 0xffff)), s, near, true);
    const float2 q = ToPrev(s, a.z) - a.xy;
    const int2 b = floor(q);
    const float2 w = q - b;
    const int2 lo = int2(w > 0.9), hi = int2(w >= 0.1);
    [loop] for (int y = lo.y; y <= hi.y; y++)
        [loop] for (int x = lo.x; x <= hi.x; x++) {
            const int2 t = b + int2(x, y);
            if (all(t >= 0) && all(t < n) && FitsI(s - t)) InterlockedMax(markRW[t], PackM(near, s - t));
        }
}

// How the motion of n-1's texel c changes from the frame before to n, from n's texel that landed there;
// only if c moved like v at 1/distance iz (the same surface). z: how that texel turns.
bool Change(int2 c, float iz, float2 v, out float3 d)
{
    d = 0;
    if (any(c < 0) || any(c >= int2(ext))) return false;
    const uint m = markRW[c];
    const float4 r = PrevRaw(c);
    float zn = r.z;
    FromPrev(c, zn);
    if (!m || abs(r.z - iz) > kAlike * iz) return false;
    const int2 to = c + OffI(m);
    const float2 vn = Cur(to).xy;
    if (!AlikeM(m, Near(zn), vn)) return false;
    const float2 e = r.xy - v;
    if (dot(e, e) > max(4, 0.1 * dot(v, v))) return false;
    d = float3(vn - r.xy, f16tof32(turnRW[to] & 0xffff));
    return true;
}

float3 ImageP(float2 p) { return t3.SampleLevel(lin, saturate((p + 0.5) / ext), 0).rgb; }

// Whether the two images agree along the motion of n's texel c (e.x: the difference) or rather in place
// (e.y): a turning tube's highlight stays where it is. False: n-1 does not show it at both places.
bool Shading(int2 c, float iz, float2 v, inout float2 e)
{
    if (any(c < 0) || any(c >= int2(ext))) return false;
    const float4 a = Cur(c);
    const float2 d = a.xy - v;
    if (a.w != 0 || abs(a.z - iz) > kAlike * iz || dot(d, d) > max(4, 0.1 * dot(v, v))) return false;
    const float2 h = ToPrev(c, a.z), q = h - a.xy;
    if (any(min(h, q) < 0) || any(max(h, q) > ext - 1)) return false;
    const float4 m = PrevRaw(int2(round(q))), s = PrevRaw(int2(round(h)));
    if (m.w != 0 || s.w != 0 || abs(m.z - a.z) > AlikeZ(a.xy) * a.z || abs(s.z - a.z) > kAlike * a.z) return false;
    const float3 i = Image(c), x = abs(i - ImageP(q)), y = abs(i - ImageP(h));
    e += float2(x.r + x.g + x.b, y.r + y.g + y.b);
    return true;
}
// The same over the surface (1/distance iz, motion v) around s, in n's texels or through n-1's marks.
float Hold(int2 s, float iz, float2 v, bool cur)
{
    if (dot(v, v) < 1) return 0;
    float2 e = 0;
    int got = 0;
    [loop] for (int i = 0; i < 10 && got < 12; i++)
        [loop] for (int k = 0; k < 8; k++) {
            int2 c = s + kDir[k] * kStep[i];
            if (!cur) {
                if (any(c < 0) || any(c >= int2(ext))) continue;
                const uint m = markRW[c];
                if (!m) continue;
                c += OffI(m);
            }
            if (Shading(c, iz, v, e)) got++;
        }
    // (in place only if that is clearly better, and the motion clearly wrong)
    return got >= 4 ? smoothstep(0.3, 0.6, (e.x - e.y) / max(e.x, 1e-4)) * smoothstep(0.02, 0.05, e.x / got) : 0;
}

// The motion n-1 -> n of n-1's texels: that of the frame before, corrected by what n says about the
// same surface around (n's texels are sparse where it got smaller); hidden in n, from further out.
[numthreads(8, 8, 1)]
void iflow(uint3 id : SV_DispatchThreadID)
{
    const int2 s = id.xy;
    if (any(s >= int2(ext))) return;
    const float4 a = PrevRaw(s);
    float3 d, sum = 0;
    float w = 0;
    [loop] for (int k = 0; k < 25; k++) {
        const int2 o = int2(k % 5, k / 5) - 2;
        if (!Change(s + o, a.z, a.xy, d)) continue;
        const float wt = exp2(-dot(o, o));
        sum += wt * d;
        w += wt;
    }
    if (w <= 0) {
        [loop] for (int j = 0; j < 8; j++)
            [loop] for (int i = 2; i < 12; i++)
                if (Change(s + kDir[j] * kStep[i], a.z, a.xy, d)) {
                    const float wt = 1.0 / (kStep[i] * kStep[i]);
                    sum += wt * d;
                    w += wt;
                    break;
                }
    }
    if (w > 0) sum /= w;
    const float2 v = a.xy + sum.xy;
    InterlockedOr(turnRW[s], f32tof16(sum.z) << 16);
    const float4 b = Cur(s);
    flowRW[s] = float4(v, Hold(s, b.z, b.xy, true), Hold(s, a.z, v, false));
}

// n-1's texels go on to n: they cover what n does not show, or shows smaller.
[numthreads(8, 8, 1)]
void isplatp(uint3 id : SV_DispatchThreadID)
{
    const int2 s = id.xy;
    if (any(s >= int2(ext))) return;
    float4 v;
    const float3 l = Land(s, false, v);
    if (v.w >= 0.75) return;  // (mixed with what is in front of it)
    // where it would be in n, n must show it or something nearer: else its motion is not known well enough
    // (n placed the surface elsewhere), and it would be drawn twice
    float iz = v.z;
    const int2 e = int2(round(FromPrev(s, iz) + v.xy));
    if (all(e >= 0) && all(e < int2(ext))) {
        const float least = iz * (1 - AlikeZ(v.xy));
        bool there = false;
        [loop] for (int k = 0; k < 9 && !there; k++) there = Cur(e + int2(k % 3, k / 3) - 1).z >= least;
        if (!there) return;
    }
    Put(l.xy, s, Near(l.z), false);
}

// What neither frame shows: from the closest texel around that is the background (in its own frame
// something nearer is where the hole would come from), else the closest. Nearness 0 marks a fill.
[numthreads(8, 8, 1)]
void ifill(uint3 id : SV_DispatchThreadID)
{
    const int2 t = id.xy, n = int2(ext);
    if (any(t >= n) || splatRW[t] >> 21) return;
    float best = 1e9;
    uint src = 0;
    [loop] for (int k = 0; k < 8; k++) {
        [loop] for (int i = 0; i < 14; i++) {
            const int2 c = t + kDir[k] * kStep[i];
            if (any(c < 0) || any(c >= n)) break;
            const uint v = splatRW[c];
            if (!(v >> 21)) continue;
            const int2 s = c + OffI(v);
            const bool cur = IsCur(v);
            float4 a;
            const float3 l = Land(s, cur, a);
            if (a.w >= 0.75) continue;  // (a mixed colour: the next one out)
            const int2 o = int2(round(s + (t - l.xy)));
            const float oz = cur ? Cur(o).z : Prev(o).z;
            float score = kStep[i] * kLen[k];
            if (oz > a.z * 1.03) score *= a.z < oz * 0.7 ? 1.5 : 1;
            else score += 1000;
            if (score < best && FitsI(s - t)) { best = score; src = PackI(0, cur, s - t); }
            break;
        }
    }
    splatRW[t] = src;
}

float3 Pic(bool cur, float2 p) { return cur ? Image(p) : ImageP(p); }

bool Alike(float4 a, float4 b)
{
    const float2 d = a.xy - b.xy;
    const float q = dot(d, d);
    return q < 0.75 * 0.75 || (q < 2 * 2 && abs(a.z - b.z) <= 0.03 * a.z);
}
// One surface in the two frames: its motion may turn and change by a part of itself.
bool AlikeP(float4 a, float4 b)
{
    const float2 d = a.xy - b.xy;
    return abs(a.z - b.z) <= AlikeZ(a.xy) * a.z && dot(d, d) <= max(4, 0.1 * dot(a.xy, a.xy));
}

// Coverage of point p of a frame by a's surface (bilinear), its motion there, the gradient of the
// coverage, and how much of the rest is nearer than it or mixed with something nearer (dirt).
struct Cov { float c, dirt; float2 v, g; };
Cov CoverI(bool cur, float2 p, float4 a, uniform bool other)
{
    const float2 b = floor(p), w = p - b;
    float m[4];
    Cov r;
    r.c = r.dirt = 0;
    r.v = 0;
    [unroll] for (int k = 0; k < 4; k++) {
        const int2 o = int2(k & 1, k >> 1);
        const float4 s = cur ? Cur(int2(b) + o) : Prev(int2(b) + o);
        const float wt = ((k & 1) ? w.x : 1 - w.x) * ((k >> 1) ? w.y : 1 - w.y);
        m[k] = other ? AlikeP(a, s) : Alike(a, s);
        r.c += m[k] * wt;
        r.v += m[k] * wt * s.xy;
        if (m[k] ? s.w >= 0.75 : s.z > a.z) r.dirt += wt;
    }
    r.v = r.c > 1e-4 ? r.v / r.c : a.xy;
    r.g = float2((1 - w.y) * (m[1] - m[0]) + w.y * (m[3] - m[2]), (1 - w.x) * (m[2] - m[0]) + w.x * (m[3] - m[1]));
    return r;
}

// The surface's share of the image's pixel at p (w) and its colour times that share: at an edge from
// the colour between the surface's (inside) and what is beside it in that frame (see 'warp').
float4 Edge(bool cur, float2 p, float c, float2 g)
{
    const float3 cs = Pic(cur, p);
    float alpha = smoothstep(0.02, 0.3, c);
    float3 pre = alpha * cs;
    const float gl = length(g);
    [branch] if (c < 0.98 && gl > 0.05) {
        const float2 nn = g / gl;
        const float3 fc = Pic(cur, p + nn), bc = Pic(cur, p - 1.5 * nn), fb = fc - bc;
        const float q = dot(fb, fb);
        if (q > 0.01) {
            alpha = max(saturate(dot(cs - bc, fb) / q), smoothstep(0.7, 1, c));
            pre = max(cs - (1 - alpha) * bc, 0);
        }
    }
    return float4(pre, alpha);
}

// The same surface's colour at x itself, where it keeps its shading in place: from the frames that show
// it there. r: colour times share, share (which stay the moving surface's).
float4 InPlace(float4 r, float2 x, float4 a, float hold)
{
    [branch] if (hold > 0.01 && r.w > 0.02) {
        const float2 h = ToPrev(x, a.z);
        const Cov c = CoverI(true, x, a, true), o = CoverI(false, h, a, true);
        const float w1 = f * saturate(1 - 4 * (1 - c.c + c.dirt)), w0 = (1 - f) * saturate(1 - 4 * (1 - o.c + o.dirt));
        if (w0 + w1 > 0.01) r.rgb = lerp(r.rgb, r.w * (w1 * Image(x) + w0 * ImageP(h)) / (w0 + w1), hold);
    }
    return r;
}

// The surface of splat texel g (at t) at pixel x: colour times share, share.
float4 Layer(float2 x, int2 t, uint g, out float4 a)
{
    const int2 s = t + OffI(g);
    const bool cur = IsCur(g);
    const float3 l = Land(s, cur, a);
    const float turn = cur ? TurnCur(s) : TurnPrev(s);
    [branch] if (!cur) {
        const float4 ap = a;
        a.z = l.z;
        float2 q = s + (x - l.xy);
        Cov k = CoverI(false, q, ap, false);
        if (k.c <= 0.02) return 0;
        q += ap.xy - k.v - Back(ap.xy - k.v, turn);
        k = CoverI(false, q, ap, false);
        if (k.c <= 0.02) return 0;
        const float2 qn = x + Back(k.v, turn);
        const Cov m = CoverI(true, qn, float4(k.v, a.zw), true);
        float u0 = (1 - f) * saturate(1 - 4 * k.dirt);
        const float u1 = m.c <= 0.02 || any(qn < 0) || any(qn > ext - 1) ? 0 : f * saturate(1 - 4 * m.dirt);
        if (u0 + u1 <= 0.01) u0 = 1;
        float4 e = 0;
        [branch] if (u0 > 0) e += u0 * Edge(false, q, k.c, k.g);
        [branch] if (u1 > 0) e += u1 * Edge(true, qn, m.c, m.g);
        return InPlace(e / (u0 + u1), x, float4(k.v, a.zw), t5.Load(int3(s, 0)).w);
    }
    float2 p = x + Back(a.xy, turn);
    Cov c = CoverI(true, p, a, false);
    if (c.c <= 0.02) return 0;
    p = x + Back(c.v, turn);
    c = CoverI(true, p, a, false);
    if (c.c <= 0.02) return 0;
    const float2 pp = ToPrev(p, a.z) - c.v;
    const Cov o = CoverI(false, pp, float4(c.v, a.zw), true);
    // a frame counts by how close it is in time, and not where something nearer covers the surface or
    // is mixed into it (the other frame shows it clean, usually)
    float w1 = f * saturate(1 - 4 * c.dirt);
    float w0 = (1 - f) * saturate(1 - 4 * o.dirt);
    const bool seen = o.c > 0.02 || dot(c.g, c.g) > 0.0025;
    if (!seen || any(pp < 0) || any(pp > ext - 1)) w0 = 0;
    if (w0 + w1 <= 0.01) w1 = 1;
    float4 r = 0;
    [branch] if (w1 > 0) r += w1 * Edge(true, p, c.c, c.g);
    [branch] if (w0 > 0) r += w0 * Edge(false, pp, o.c, o.g);
    return InPlace(r / (w0 + w1), x, float4(c.v, a.zw), t5.Load(int3(s, 0)).z);
}

float4 iwarp(V i) : SV_Target
{
    const float2 uv = i.pos.xy / size;
    const float2 x = uv * ext - 0.5;
    if (f >= 1) return float4(t0.SampleLevel(lin, uv, 0).rgb, 1);
    if (f <= 0) return float4(t3.SampleLevel(lin, uv, 0).rgb, 1);
    const int2 n = int2(ext), b = floor(x);
    int2 t[4];
    uint g[4];
    [unroll] for (int k = 0; k < 4; k++) {
        t[k] = clamp(b + int2(k & 1, k >> 1), 0, n - 1);
        g[k] = t2.Load(int3(t[k], 0));
    }
    float3 col = 0;
    float left = 1;
    float4 last = 0, a = 0;
    bool lastCur = false;
    int layers = 0;
    float2 disp = 0;
    bool hole = false, own = false;
    [loop] for (int it = 0; it < 4 && left > 0.02; it++) {
        uint m = 0;
        int mk = 0;
        [unroll] for (int j = 0; j < 4; j++)
            if (g[j] >> 21 && g[j] >> 20 > m) { m = g[j] >> 20; mk = j; }
        if (!m) break;
        const uint v = g[mk];
        g[mk] = 0;
        const float4 r = Layer(x, t[mk], v, a);
        if (r.w <= 0.02 || (layers > 0 && (lastCur == IsCur(v) ? Alike(last, a) : AlikeP(last, a)))) continue;
        col += left * r.rgb;
        left *= 1 - r.w;
        if (layers == 0) disp = a.xy;
        last = a;
        lastCur = IsCur(v);
        layers++;
    }
    if (left > 0.02) {
        // the background: a surface or a hole's fill in the 4x4 around, not the one just drawn
        float bd = 1e9;
        int2 bs = 0;
        bool cur = true, found = false;
        [loop] for (int r = 0; r < 16; r++) {
            const int2 tt = clamp(b + int2(r & 3, r >> 2) - 1, 0, n - 1);
            const uint v = t2.Load(int3(tt, 0));
            if (!v) continue;
            float4 c;
            const float3 l = Land(tt + OffI(v), IsCur(v), c);
            if (v >> 21 && layers > 0 && (l.z > last.z || Alike(last, float4(c.xy, l.z, 0)))) continue;
            const float2 e = x - tt;
            const float dist = dot(e, e) + (c.w >= 0.75 ? 4 : 0);
            if (dist < bd) { bd = dist; bs = tt + OffI(v); cur = IsCur(v); found = true; hole = !(v >> 21); }
        }
        if (found) col += left * Pic(cur, bs);
        else if (left < 0.9) col /= 1 - left;
        else { col = Image(x); own = true; }
    }
    if (all((uint2(i.pos.xy) & 15) == 0)) {
        cnt.InterlockedAdd(0, 1);
        if (dot(disp, disp) >= 1) cnt.InterlockedAdd(4, 1);
        if (hole) cnt.InterlockedAdd(8, 1);
        if (layers > 1 || (layers == 1 && left > 0.02)) cnt.InterlockedAdd(12, 1);
        if (own) cnt.InterlockedAdd(16, 1);
    }
    if (debugView != 0) {
        // red: n-1's texels, green: n's, blue: filled
        const uint v = t2.Load(int3(clamp(int2(round(x)), 0, n - 1), 0));
        const float lum = 0.5 * dot(col, float3(0.3, 0.6, 0.1));
        return float4(lum + (v >> 21 && !IsCur(v) ? 0.5 : 0), lum, lum + (v >> 21 ? 0 : 0.5), 1);
    }
    return float4(col, 1);
}
)";

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

constexpr UINT kConsts = 60;      // the cbuffer, in DWORDs (root constants: 64 DWORDs at most with the table and the UAV)
constexpr UINT kTable = 16;       // descriptors per pass: t0..t6, u2..u5, the rest unused
constexpr UINT kSrvSlots = 512;   // per heap (a few lists in flight use at most ~192)
constexpr int kSets = warp::kSets;
constexpr UINT kTimerSlots = 8;
constexpr UINT kCnt = 8;              // the warp's counters (uint; 5 in use)
constexpr UINT kCntBytes = 4 * kCnt;
constexpr size_t kMaxRetired = 36;
// largest displacement (uv): per game frame in the field (an absurd vector is cut down, not
// extrapolated), in all in the warp (a held pair is never pulled a large part of the view across)
constexpr float kMaxField = 0.08f;
constexpr float kMaxFieldInterp = 0.25f;  // with the interpolation: both ends are known (a steering wheel's rim: 0.15)
constexpr float kMaxWarp = 0.06f;
constexpr DXGI_FORMAT kFieldFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // motion (uv), 1/distance, rim / edge flag
constexpr DXGI_FORMAT kSplatFormat = DXGI_FORMAT_R32_UINT;
// the field is read by the splat's compute passes and the warp's pixel shader
constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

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
    // compositor timer only: the warp's counters (cumulative, copied after the timestamps)
    bool             cntIn[kTimerSlots] = {};  // the slot's list copied them
    uint32_t         cntNow[kCnt] = {};           // newest snapshot read back
    uint32_t         cntBase[kCnt] = {};          // the snapshot at the previous TakeStats
    uint64_t         cntValue = 0;             // the fence value of cntNow
    bool             cntHave = false, cntBaseSet = false;
};

struct Field {
    ID3D12Resource* tex = nullptr;  // rests in kRead; the motion vector texture's size
    uint32_t w = 0, h = 0;          // its size
    uint32_t useW = 0, useH = 0;    // the part the newest field pass wrote (the extent's size)
    float    view[20] = {};         // FieldInputs tanCur, tanPrev, rel: the eye views of its frame and the one before
};

ID3D12Device*         g_dev = nullptr;
bool                  g_failed = false;  // Init failed for this device: not retried
ID3D12RootSignature*  g_root = nullptr;
ID3D12PipelineState*  g_fieldPso = nullptr;
ID3D12PipelineState*  g_warpPso = nullptr;
ID3D12PipelineState*  g_clearPso = nullptr;  // the splat's compute passes
ID3D12PipelineState*  g_splatPso = nullptr;
ID3D12PipelineState*  g_rimsPso = nullptr;
ID3D12PipelineState*  g_fillPso = nullptr;
enum { kIClear, kICurve, kISplat, kIFlow, kISplatPrev, kIFill, kICompute };
ID3D12PipelineState*  g_interpCs[kICompute] = {};  // the interpolation's compute passes, in order
ID3D12PipelineState*  g_interpPso = nullptr;
bool                  g_wantInterp = false;    // WantInterp: its passes and mark textures are made
DXGI_FORMAT           g_warpFormat = DXGI_FORMAT_UNKNOWN;
ID3D12DescriptorHeap* g_srv[2] = {};  // per queue (each thread's own ring)
UINT                  g_srvNext[2] = {};
UINT                  g_srvInc = 0;
ID3D12DescriptorHeap* g_rtv = nullptr;  // one per field texture
UINT                  g_rtvInc = 0;
Field                 g_field[kSets][2];
// per eye, the size of the field: only used within one warp's list (written, then read; the
// compositor's lists run one after another), so one for all staging sets; rests in kRead
ID3D12Resource*       g_splat[2] = {};
ID3D12Resource*       g_flow[2] = {};    // the interpolation's: the motion n-1 -> n of n-1's texels (kFieldFormat)
ID3D12Resource*       g_turn[2] = {};    // the interpolation's: how the texels of both turn on the way
ID3D12Resource*       g_mark[2] = {};    // the interpolation's: what n shows of n-1 (as g_splat)
ID3D12Resource*       g_cnt = nullptr;  // the warp's counters (UAV, u1); rests in COMMON
std::vector<ID3D12Resource*> g_retired;  // replaced field and splat textures (freed at Shutdown, the GPU idle)
Timer                 g_timer[2];

bool g_onceBits[16] = {};
bool Once(int k)
{
    if (g_onceBits[k]) return false;
    g_onceBits[k] = true;
    return true;
}

ID3DBlob* Compile(PFN_D3DCompile compile, const char* entry, const char* target, const std::string& src = kShader)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = compile(src.data(), src.size(), "fs25vr_warp", nullptr, nullptr, entry, target,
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

ID3D12PipelineState* MakeCompute(ID3DBlob* cs)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_root;
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    ID3D12PipelineState* pso = nullptr;
    HRESULT hr = g_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        Log("spacewarp: CreateComputePipelineState failed 0x%08lx", (unsigned long)hr);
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
    bd.Width = 48 * kTimerSlots;  // timestamps (16 per slot), then (compositor) the counters (32 per slot)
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

// The descriptor table in the next slots of queue q's ring; returns its GPU handle. Null resources
// get null descriptors (the field pass uses t0 and t1 only).
D3D12_GPU_DESCRIPTOR_HANDLE Srvs(Queue q, ID3D12Resource* r0, DXGI_FORMAT f0, ID3D12Resource* r1, DXGI_FORMAT f1,
                                 ID3D12Resource* splat = nullptr, ID3D12Resource* prev = nullptr,
                                 ID3D12Resource* prevField = nullptr, ID3D12Resource* mark = nullptr,
                                 ID3D12Resource* flow = nullptr, ID3D12Resource* turn = nullptr)
{
    const UINT slot = (g_srvNext[q] += kTable, g_srvNext[q] - kTable) % kSrvSlots;  // (a multiple of kTable: never wraps inside a table)
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = g_srv[q]->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = g_srv[q]->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot * g_srvInc;
    gpu.ptr += (UINT64)slot * g_srvInc;
    ID3D12Resource* r[7] = {r0, r1, splat, prev, prevField, flow, turn};
    const DXGI_FORMAT f[7] = {f0, f1, kSplatFormat, f0, kFieldFormat, kFieldFormat, kSplatFormat};
    for (int i = 0; i < 7; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = f[i];
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_dev->CreateShaderResourceView(r[i], &sd, cpu);
        cpu.ptr += g_srvInc;
    }
    for (ID3D12Resource* u : {splat, mark, flow, turn}) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = u && u == flow ? kFieldFormat : kSplatFormat;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_dev->CreateUnorderedAccessView(u, nullptr, &ud, cpu);
        cpu.ptr += g_srvInc;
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

D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = r;
    return b;
}

D3D12_CPU_DESCRIPTOR_HANDLE FieldRtv(int set, int eye)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtv->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)(set * 2 + eye) * g_rtvInc;
    return h;
}

ID3D12Resource* MakeTexture(uint32_t w, uint32_t h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Flags = flags;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    ID3D12Resource* t = nullptr;
    HRESULT hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, kRead, nullptr, IID_PPV_ARGS(&t));
    if (FAILED(hr) || !t) {
        if (Once(4)) Log("spacewarp: creating a %ux%u texture (format %d) failed (0x%08lx)", w, h, (int)format, (unsigned long)hr);
        return nullptr;
    }
    return t;
}

// The field texture of set/eye and the eye's splat texture at w x h (made or replaced as needed).
bool EnsureField(int set, int eye, uint32_t w, uint32_t h)
{
    Field& fl = g_field[set][eye];
    ID3D12Resource*& sp = g_splat[eye];
    ID3D12Resource*& mk = g_mark[eye];
    const bool splatOk = sp && (mk || !g_wantInterp) && sp->GetDesc().Width == w && sp->GetDesc().Height == h;
    if (fl.tex && fl.w == w && fl.h == h && splatOk) return true;
    fl.useW = fl.useH = 0;
    if (g_retired.size() + 5 > kMaxRetired && (fl.tex || sp)) {
        if (Once(3)) Log("spacewarp: the motion vector size changed too often; no warp until the next session");
        return false;
    }
    // (the compositor may still have a warp with the old ones queued: kept until the GPU is idle)
    if (!splatOk) {
        ID3D12Resource* t = MakeTexture(w, h, kSplatFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        ID3D12Resource* m = t && g_wantInterp ? MakeTexture(w, h, kSplatFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : nullptr;
        ID3D12Resource* tn = m ? MakeTexture(w, h, kSplatFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : nullptr;
        ID3D12Resource* fw = tn ? MakeTexture(w, h, kFieldFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) : nullptr;
        if (!t) return false;
        if (g_wantInterp && !fw) {  // (InterpReady is false from here on: the bridge extrapolates)
            if (m) m->Release(), m = nullptr;
            if (tn) tn->Release(), tn = nullptr;
            g_wantInterp = false;
        }
        if (sp) g_retired.push_back(sp);
        if (mk) g_retired.push_back(mk);
        if (g_flow[eye]) g_retired.push_back(g_flow[eye]);
        if (g_turn[eye]) g_retired.push_back(g_turn[eye]);
        sp = t, mk = m, g_flow[eye] = fw, g_turn[eye] = tn;
    }
    if (fl.tex && fl.w == w && fl.h == h) return true;
    ID3D12Resource* t = MakeTexture(w, h, kFieldFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (!t) return false;
    if (fl.tex) g_retired.push_back(fl.tex);
    fl.tex = t;
    fl.w = w;
    fl.h = h;
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = kFieldFormat;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_dev->CreateRenderTargetView(t, &rd, FieldRtv(set, eye));
    if (set == 0 && eye == 0) Log("spacewarp: field and splat textures %ux%u", w, h);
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
    ID3DBlob* ccs = Compile(compile, "clear", "cs_5_0");
    ID3DBlob* scs = Compile(compile, "splat", "cs_5_0");
    ID3DBlob* rcs = Compile(compile, "rims", "cs_5_0");
    ID3DBlob* lcs = Compile(compile, "fill", "cs_5_0");
    auto drop = [&] {
        for (ID3DBlob* b : {vs, fps, wps, ccs, scs, rcs, lcs})
            if (b) b->Release();
    };
    if (!vs || !fps || !wps || !ccs || !scs || !rcs || !lcs) return drop(), false;

    D3D12_DESCRIPTOR_RANGE range[2] = {};
    range[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;  // t0..t6
    range[0].NumDescriptors = 7;
    range[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;  // u2..u5
    range[1].NumDescriptors = 4;
    range[1].BaseShaderRegister = 2;
    range[1].OffsetInDescriptorsFromTableStart = 7;
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = kConsts;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;  // (the pixel and the compute passes)
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // the warp's counters (u1: ps_5_0 shares u0 with the render target)
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor.ShaderRegister = 1;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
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
    g_clearPso = MakeCompute(ccs);
    g_splatPso = MakeCompute(scs);
    g_rimsPso = MakeCompute(rcs);
    g_fillPso = MakeCompute(lcs);
    if (!g_fieldPso || !g_warpPso || !g_clearPso || !g_splatPso || !g_rimsPso || !g_fillPso) return drop(), false;
    // the interpolation's passes; without them the warp still extrapolates
    if (g_wantInterp) {
        const std::string src = std::string(kShader) + kInterpShader;
        const char* entry[kICompute] = {"iclear", "icurve", "isplat", "iflow", "isplatp", "ifill"};
        for (int i = 0; i < kICompute; i++)
            if (ID3DBlob* b = Compile(compile, entry[i], "cs_5_0", src)) g_interpCs[i] = MakeCompute(b), b->Release();
        if (ID3DBlob* b = Compile(compile, "iwarp", "ps_5_0", src)) g_interpPso = MakePso(vs, b, chainFormat), b->Release();
    }
    drop();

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
    for (ID3D12Resource*& t : g_splat) drop(t);
    for (ID3D12Resource*& t : g_mark) drop(t);
    for (ID3D12Resource*& t : g_flow) drop(t);
    for (ID3D12Resource*& t : g_turn) drop(t);
    for (auto*& p : g_interpCs) drop(p);
    drop(g_interpPso);
    drop(g_rtv);
    drop(g_cnt);
    for (auto*& h : g_srv) drop(h);
    drop(g_fieldPso);
    drop(g_warpPso);
    drop(g_clearPso);
    drop(g_splatPso);
    drop(g_rimsPso);
    drop(g_fillPso);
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
    memcpy(fl.view, in.tanCur, 16);
    memcpy(fl.view + 4, in.tanPrev, 16);
    memcpy(fl.view + 8, in.rel, 48);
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
    c[33] = g_wantInterp ? kMaxFieldInterp : kMaxField;
    c[34] = (float)w;
    c[35] = (float)h;
    c[42] = in.farRaw;
    c[43] = in.camOk ? 1.0f : 0.0f;
    memcpy(c + 44, in.clipToPrev, 64);
    D3D12_RESOURCE_BARRIER b[3] = {
        Transition(in.mv, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(in.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(fieldTex, kRead, D3D12_RESOURCE_STATE_RENDER_TARGET)};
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
    if (!fl.tex || !fl.useW || !fl.useH || !g_splat[eye] || srcFormat != g_warpFormat) return false;
    const D3D12_RESOURCE_DESC sd = g_splat[eye]->GetDesc();  // (another size: replaced for a newer set)
    return sd.Width >= fl.useW && sd.Height >= fl.useH;
}

bool RecordWarp(ID3D12GraphicsCommandList* cl, int set, int eye, ID3D12Resource* src, DXGI_FORMAT srcFormat,
                D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, float f, bool debugView)
{
    if (!CanWarp(set, eye, srcFormat) || !src || !w || !h) return false;
    const Field& fl = g_field[set][eye];
    float c[kConsts] = {};
    c[33] = kMaxWarp;
    c[34] = (float)w;
    c[35] = (float)h;
    c[36] = f;
    c[37] = debugView ? 1.0f : 0.0f;
    c[38] = (float)fl.useW;
    c[39] = (float)fl.useH;
    ID3D12Resource* splat = g_splat[eye];
    const D3D12_GPU_DESCRIPTOR_HANDLE table = Srvs(kComp, src, srcFormat, fl.tex, kFieldFormat, splat);
    // the splat: cleared, written by the field's texels, its holes filled (the list is a direct one
    // on both queues: compute is legal between the draws)
    D3D12_RESOURCE_BARRIER u = Transition(splat, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cl->ResourceBarrier(1, &u);
    cl->SetComputeRootSignature(g_root);
    cl->SetDescriptorHeaps(1, &g_srv[kComp]);
    cl->SetComputeRoot32BitConstants(0, kConsts, c, 0);
    cl->SetComputeRootDescriptorTable(1, table);
    const D3D12_RESOURCE_BARRIER ub = UavBarrier(splat);
    for (ID3D12PipelineState* pso : {g_clearPso, g_splatPso, g_rimsPso, g_fillPso}) {
        cl->SetPipelineState(pso);
        cl->Dispatch((fl.useW + 7) / 8, (fl.useH + 7) / 8, 1);
        if (pso != g_fillPso) cl->ResourceBarrier(1, &ub);
    }
    // (the counters rest in COMMON between draws: TimerEnd's copy promotes them implicitly)
    D3D12_RESOURCE_BARRIER b[3] = {
        Transition(src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
        Transition(g_cnt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Transition(splat, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead)};
    cl->ResourceBarrier(3, b);
    Draw(cl, kComp, g_warpPso, c, table, rtv, w, h, g_cnt->GetGPUVirtualAddress());
    for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    cl->ResourceBarrier(2, b);
    return true;
}

void WantInterp(bool on) { g_wantInterp = on; }

bool InterpReady()
{
    for (ID3D12PipelineState* p : g_interpCs)
        if (!p) return false;
    return !g_failed && g_wantInterp && g_interpPso;
}

bool CanInterp(int prev, int cur, int eye, DXGI_FORMAT srcFormat)
{
    if (!CanWarp(prev, eye, srcFormat) || !CanWarp(cur, eye, srcFormat) || prev == cur || !g_mark[eye] || !g_flow[eye] || !InterpReady()) return false;
    const Field &a = g_field[prev][eye], &b = g_field[cur][eye];
    return a.useW == b.useW && a.useH == b.useH;
}

bool RecordInterp(ID3D12GraphicsCommandList* cl, int prev, int cur, int eye, ID3D12Resource* srcPrev, ID3D12Resource* srcCur,
                  DXGI_FORMAT srcFormat, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, float f, bool debugView)
{
    if (!CanInterp(prev, cur, eye, srcFormat) || !srcPrev || !srcCur || !w || !h) return false;
    const Field& fl = g_field[cur][eye];
    float c[kConsts] = {};
    memcpy(c, fl.view, sizeof(fl.view));
    c[34] = (float)w;
    c[35] = (float)h;
    c[36] = f;
    c[37] = debugView ? 1.0f : 0.0f;
    c[38] = (float)fl.useW;
    c[39] = (float)fl.useH;
    ID3D12Resource *splat = g_splat[eye], *mark = g_mark[eye], *turn = g_turn[eye];
    const D3D12_GPU_DESCRIPTOR_HANDLE table =
        Srvs(kComp, srcCur, srcFormat, fl.tex, kFieldFormat, splat, srcPrev, g_field[prev][eye].tex, mark, g_flow[eye], turn);
    D3D12_RESOURCE_BARRIER u[5] = {Transition(turn, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                   Transition(splat, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                   Transition(mark, kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                   Transition(srcCur, D3D12_RESOURCE_STATE_RENDER_TARGET, kRead),  // (iflow reads them too)
                                   Transition(srcPrev, D3D12_RESOURCE_STATE_RENDER_TARGET, kRead)};
    cl->ResourceBarrier(5, u);
    cl->SetComputeRootSignature(g_root);
    cl->SetDescriptorHeaps(1, &g_srv[kComp]);
    cl->SetComputeRoot32BitConstants(0, kConsts, c, 0);
    cl->SetComputeRootDescriptorTable(1, table);
    const D3D12_RESOURCE_BARRIER ub[3] = {UavBarrier(splat), UavBarrier(mark), UavBarrier(turn)};
    for (int i = 0; i < kICompute; i++) {
        D3D12_RESOURCE_BARRIER fb = Transition(g_flow[eye], kRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (i == kIFlow) cl->ResourceBarrier(1, &fb);
        cl->SetPipelineState(g_interpCs[i]);
        cl->Dispatch((fl.useW + 7) / 8, (fl.useH + 7) / 8, 1);
        std::swap(fb.Transition.StateBefore, fb.Transition.StateAfter);
        if (i == kIFlow) {
            cl->ResourceBarrier(1, &fb);
            const D3D12_RESOURCE_BARRIER tb = Transition(turn, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead);  // (done)
            cl->ResourceBarrier(1, &tb);
        }
        if (i + 1 < kICompute) cl->ResourceBarrier(i < kIFlow ? 3 : 2, ub);
    }
    D3D12_RESOURCE_BARRIER b[3] = {
        Transition(g_cnt, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        Transition(splat, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead),
        Transition(mark, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead)};
    cl->ResourceBarrier(3, b);
    Draw(cl, kComp, g_interpPso, c, table, rtv, w, h, g_cnt->GetGPUVirtualAddress());
    const D3D12_RESOURCE_BARRIER back[3] = {
        Transition(g_cnt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
        Transition(srcCur, kRead, D3D12_RESOURCE_STATE_RENDER_TARGET),
        Transition(srcPrev, kRead, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    cl->ResourceBarrier(3, back);
    return true;
}

bool GetField(int set, int eye, FieldView& v)
{
    if (g_failed || set < 0 || set >= kSets || eye < 0 || eye > 1) return false;
    const Field& fl = g_field[set][eye];
    if (!fl.tex || !fl.useW || !fl.useH) return false;
    v.tex = fl.tex;
    v.w = fl.w, v.h = fl.h;
    v.useW = fl.useW, v.useH = fl.useH;
    v.maxWarp = kMaxWarp;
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
        // the counters (resting in COMMON: the copy promotes them, they decay after the list)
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
            s.edges = t.cntNow[3] - t.cntBase[3];
            s.own = t.cntNow[4] - t.cntBase[4];
            memcpy(t.cntBase, t.cntNow, kCntBytes);
        }
    }
    return s;
}

} // namespace warp
