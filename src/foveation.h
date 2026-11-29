#pragma once
#include <d3d12.h>
#include <dxgi.h>
#include <cstdint>
// Foveated rendering (#12, settings.xml / fs25vr.ini foveation): the game's own 3D scene passes are
// shaded at a coarser rate away from where the eye looks, with D3D12 Variable Rate Shading Tier 2
// (a shading-rate image per scene target size). The bridge copies finished game frames into the
// headset's images, so runtime foveation of those images would save nothing; the saving has to be
// in the game's scene rendering.
//
// Scene passes: the hooked OMSetRenderTargets / BeginRenderPass of the game's direct command lists
// bind a colour target AND a depth buffer of the same size, shaped like one eye image (the eye's
// aspect, 25 % to 205 % of its width: DLSS input or the full render size), plain 2D views (no array,
// mip chain or cube), not a swap chain buffer and not an sRGB view. When two such sizes are in use
// (DLSS input and output), only the smaller is foveated. Depth-only binds of a scene size (a depth
// prepass) get the same rates (foveationDepthOnly), so alpha-tested foliage matches between the
// prepass and the colour pass. A pass is foveated only while its viewport covers the whole target
// (the rate image is laid out for the target). Everything else (the UI overlay, post-processing,
// upscaler output, the bridge's own copies, which never bind a depth buffer) is left at full rate;
// a list that had a rate image gets it reset at its next other pass.
//
// The full-rate region covers both eyes' foveation centres: the projection centre of each eye's
// rendered frustum, moved to the gaze with eye tracking. Engine render targets are per plane in
// two-plane mode and recorded on render-graph worker threads, so which eye a pass belongs to is not
// known when it is recorded; with the default centred frustum both centres coincide anyway.
//
// Any failure, the game using variable rate shading itself, or a foveated list running on another
// queue than the swap chain's turns foveation off for the run with one log line; rendering is then
// unchanged.

// What the bridge knows about the frame just presented (xr.cpp fills it at each Present).
struct FovFrame {
    bool     eyes = false;         // an eye image (headset running, not the flat menu screen)
    bool     planes = false;       // a two-plane frame
    uint32_t eyeW = 0, eyeH = 0;   // one eye image at output size
    float    tan[2][4] = {};       // each eye's rendered projection tangents: left, right, bottom, top
    float    rel[2][4] = {{0, 0, 0, 1}, {0, 0, 0, 1}};  // each eye's orientation relative to the head (x, y, z, w)
    bool     gazeValid = false;    // gaze below is tracked and recent
    float    gaze[3] = {0, 0, -1}; // gaze direction in head (view space) axes, unit length
    const char* gazeNote = nullptr;  // why there is no eye gaze this session (nullptr: there is)
};

namespace fov {
// Swap chain creation hook (render thread): checks VRS support and, if foveation is on in the
// settings at that point, hooks descriptor creation and render-target binding. Once per run.
void OnSwapChainCreated(ID3D12Device* device, ID3D12CommandQueue* queue);
// Render thread, at each Present, after the bridge's copy, without the bridge's state lock:
// refreshes the shading-rate images for the next frame on the game queue.
void OnPresent(IDXGISwapChain* swap, const FovFrame& frame);
// ResizeBuffers (any thread, before the resize): the swap chain buffers are looked up again.
void OnResizeBuffers();
// Game thread (settings screen): true if switching to foveation=value now takes a game restart
// (turning it on from 0 at start, or eye-tracked when the game started without it).
bool NeedsRestart(int value);
} // namespace fov
