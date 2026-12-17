#pragma once
#include <d3d12.h>
#include <cstdint>

// App spacewarp, phase 2 (spacewarp=2; docs/spacewarp.md): every headset frame, each eye
// image of a two-plane pair is extrapolated per pixel from the time it was rendered for to the
// headset frame's display time, using the game's DLSS motion vectors with the head's own motion
// taken out, and is submitted with its plain render pose: the runtime corrects head motion only, the
// cab (no motion relative to the head) stays put and the world moves with the vehicle.
//
// 1. Field (game thread, game queue, at Present, once per pair and eye, render resolution): from the
//    plane's motion vectors and depth (mvec.h, depth.h captures), each texel's forward motion per
//    game frame relative to the head, in image uv, and its 1/distance, into a texture of the pair's
//    staging set (so a held pair is warped with its own field).
// 2. Warp (compositor thread, its queue, every headset frame; with spacewarpInterp=1 RecordInterp below instead):
//    a) splat (compute, render resolution): every field texel is scattered to where it is f game
//       frames later (f = time since the render / game frame interval), the nearest one wins; texels
//       nothing lands on (disocclusions) get a source texel of the background beside them.
//    b) resolve (a full-screen draw into the swapchain image, display resolution): the surfaces the
//       splat has around the pixel are sampled from the staging image at their refined source point,
//       nearest first, blended by how far that point belongs to them; the rest is the background.
//       (RecordInterp: compute passes at render resolution decide where every texel's surface is in the two
//       images and which of them shows it; the draw only blends the colours of the four texels around a pixel.)
// All calls are made under the bridge's state lock (xr.cpp), which serializes the two threads.
namespace warp {

constexpr int kSets = 4;  // staging sets per eye chain (xr.cpp's kSets; static_assert there)

// What the field pass of one eye reads (rectangles: x, y, w, h in texels).
struct FieldInputs {
    ID3D12Resource* mv = nullptr;     // the plane's motion vector copy (mvec.h), resting in COPY_SOURCE
    DXGI_FORMAT     mvFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t        mvRect[4] = {};
    uint32_t        mvTexW = 0, mvTexH = 0;  // the motion vector texture's size (the field texture's)
    float           mvScale[2] = {};  // raw value -> image uv (Streamline mvecScale)
    float           invalidValue = 0; // Streamline motionVectorsInvalidValue
    ID3D12Resource* depth = nullptr;  // the plane's depth copy (depth.h), resting in COPY_SOURCE, typeless family
    DXGI_FORMAT     depthFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t        depthRect[4] = {};
    float           invZ0 = 0, invZ1 = 0;  // 1 / view distance (game units) at depth 0 and at depth 1
    float           tanCur[4] = {};   // the plane's projection tangents: left, right, bottom, top
    float           tanPrev[4] = {};  // the same plane's in the previous game frame
    float           rel[3][4] = {};   // current eye view -> previous eye view (rows, game units; OpenXR axes)
    // the sky / cleared depth (raw depth == farRaw) moves with the camera alone: by clipToPrevClip
    // (Streamline, row-vector form: clip' = clip * M) when camOk, not by the vector texture
    float           farRaw = 0;
    bool            camOk = false;
    float           clipToPrev[4][4] = {};
};

enum Queue { kGame = 0, kComp = 1 };

// Builds the shaders and pipelines on first use (false: not available; logged once, never retried
// for this device). 'chainFormat': the eye swapchains' (warp target) format.
bool Init(ID3D12Device* device, DXGI_FORMAT chainFormat, ID3D12CommandQueue* gameQueue, ID3D12CommandQueue* compQueue);
// Session teardown or device change, with the GPU idle: frees everything (Init builds it again).
void Shutdown();
// Textures replaced after a change of the motion vector size are kept, as queued work may still read them.
// RetiredFull: another size change might not fit, and RecordField would then fail. ReleaseRetired: frees them; only with
// both queues idle and under the state lock (so nothing recorded is still to be submitted).
bool RetiredFull();
void ReleaseRetired();

// Game thread: the field pass of eye 'eye' into staging set 'set'. False: nothing usable was
// recorded (the pair must not be warped).
bool RecordField(ID3D12GraphicsCommandList* cl, int set, int eye, const FieldInputs& in);
// Compositor thread: whether RecordWarp of eye 'eye' from staging set 'set' can record (checked for
// both eyes first: a pair is warped in both eyes or in neither).
bool CanWarp(int set, int eye, DXGI_FORMAT srcFormat);
// Compositor thread: the warp of eye 'eye' from 'src' (the staging image, resting in RENDER_TARGET)
// into the swapchain image behind 'rtv' (RENDER_TARGET), w x h, with the field of 'set'. f: the
// extrapolation in game frames. debugView (spacewarpDebug=1): the field drawn as colour instead of
// the warped image. False: nothing recorded (copy instead).
bool RecordWarp(ID3D12GraphicsCommandList* cl, int set, int eye, ID3D12Resource* src, DXGI_FORMAT srcFormat,
                D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, float f, bool debugView);

// Compositor thread: the same between two successive game frames: set 'prev' holds frame n-1, 'cur'
// frame n (whose field's views (FieldInputs rel, tanPrev) name n-1's). The result is seen from n's eye
// pose, f (0..1) of the way from n-1 to n; f = 1 is n's image, f = 0 n-1's (from its own pose) exactly.
// (spacewarpInterp=1; docs/spacewarp.md, "Interpolation".) Only after WantInterp(true) before Init: else neither
// its passes nor its textures are made. InterpReady: Init made the passes (and no texture failed since).
void WantInterp(bool on);
bool InterpReady();
bool CanInterp(int prev, int cur, int eye, DXGI_FORMAT srcFormat);
bool RecordInterp(ID3D12GraphicsCommandList* cl, int prev, int cur, int eye, ID3D12Resource* srcPrev, ID3D12Resource* srcCur,
                  DXGI_FORMAT srcFormat, D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h, float f, bool debugView);

// For warptest -time: called before every pass of RecordInterp with its name, and at the end with null.
extern void (*g_onPass)(ID3D12GraphicsCommandList* cl, const char* pass);

// When the interpolation shows what (xr.cpp PlanInterp; warptest -timeline). The world runs 'delay' behind the
// display: frame n is due (f = 1) one headset frame before the frame after it. Times in ns: since: the
// headset frame's display time - the one n is first shown at; span: from n-1 to n; nominal: the pace the next
// one is expected at (0: as n's span); period: a headset frame. f is never over 1 (n is held) nor 0 (n-1's own
// image was up before); own: n's own image (within a quarter headset frame of it, or a clock that restarted).
struct InterpStep {
    float  f = 1;
    bool   own = true;
    double delay = 0;
};
inline InterpStep InterpAt(double since, double span, double nominal, double period)
{
    InterpStep o;
    if (!(span > 1) || !(period > 1)) return o;
    o.delay = span > period ? span - period : 0;
    if (nominal > 0 && o.delay > nominal - period) o.delay = nominal > period ? nominal - period : 0;
    const double left = o.delay - since;  // until f = 1
    o.own = left < 0.25 * period || left > span + o.delay;
    if (o.own) return o;
    const double f = 1 - left / span, least = 0.25 * period / span;
    o.f = (float)(f > least ? f : least);
    return o;
}

// For the warp dump (shot.h): the field of 'set' as RecordWarp reads it. tex rests in PIXEL |
// NON_PIXEL_SHADER_RESOURCE (R16G16B16A16_FLOAT, w x h, the pass wrote useW x useH of it); maxWarp:
// the warp's largest displacement (uv). False: no field.
struct FieldView {
    ID3D12Resource* tex = nullptr;
    uint32_t        w = 0, h = 0, useW = 0, useH = 0;
    float           maxWarp = 0;
};
bool GetField(int set, int eye, FieldView& v);

// GPU timing of the passes: Begin before the first pass of a list (-1: no slot free, not timed),
// End after the last, Submitted once the list is executed with the fence value that marks it done.
int  TimerBegin(Queue q, ID3D12GraphicsCommandList* cl);
void TimerEnd(Queue q, ID3D12GraphicsCommandList* cl, int slot);
void TimerSubmitted(Queue q, int slot, ID3D12Fence* fence, uint64_t value);

// GPU milliseconds measured since the previous call (per timed list: a pair's field passes, a
// headset frame's warps).
struct Stats {
    double fieldMs = 0, warpMs = 0;
    uint64_t fields = 0, warps = 0;
    // the warp, over every 256th display pixel (16 x 16) of the warped eyes: sampled, moved by a field
    // texel or more, holes (nothing clean lands there: filled from the background side), edges (a surface
    // blended with another or with the fill), nothing found (the pixel's own source: should be ~0)
    uint64_t px = 0, moving = 0, holes = 0, edges = 0, own = 0;
};
Stats TakeStats();

} // namespace warp
