#pragma once
#include <d3d12.h>
#include <cstdint>

// App spacewarp, phase 2 (spacewarp=2; docs/spacewarp.md): every headset frame, each eye
// image of a two-plane pair is extrapolated per pixel from the time it was rendered for to the
// headset frame's display time, using the game's DLSS motion vectors with the head's own motion
// taken out, and is submitted with its plain render pose: the runtime corrects head motion only, the
// cab (no motion relative to the head) stays put and the world moves with the vehicle.
//
// Two passes (this first version is the "gather" warp of the doc):
// 1. Field (game thread, game queue, at Present, once per pair and eye, render resolution): from the
//    plane's motion vectors and depth (mvec.h, depth.h captures), the forward motion per game frame
//    relative to the head, in image uv, of the nearest surface in each 3x3 neighbourhood (dilated),
//    into a texture of the pair's staging set (so a held pair is warped with its own field).
// 2. Warp (compositor thread, its queue, every headset frame, display resolution): a full-screen
//    draw into the swapchain image that fetches the staging image at the source point p with
//    p + f * field(p) = uv (f = time since the render / game frame interval), searched by fixed-point
//    steps; of the candidates that land on uv the nearest surface wins, and where none does (a
//    disocclusion) the farthest candidate's pixel fills it.
// All calls are made under the bridge's state lock (xr.cpp), which serializes the two threads.
namespace warp {

constexpr int kSets = 3;  // staging sets per eye chain (xr.cpp's kSets; static_assert there)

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
    // the warp's backward search, over every 256th display pixel (16 x 16) of the warped eyes: sampled,
    // moved by a field texel or more, holes (no source lands there: filled from the background side),
    // nearest-depth picks (the chosen source differs from what three plain fixed-point steps fetch),
    // holes that kept their own source (the farthest candidate far behind uv's surface: a moving part),
    // pixels whose warp was reduced toward the plain image (motion spread within a surface)
    uint64_t px = 0, moving = 0, holes = 0, picks = 0, kept = 0, reduced = 0;
};
Stats TakeStats();

} // namespace warp
