#pragma once
#include <d3d12.h>
#include <cstdint>
#include <string>
#include "warpdump.h"

// VR screenshots (the screenshot key): a burst of the next N headset frames exactly as handed to
// xrEndFrame, i.e. the projection layer's swapchain images after the copy or the spacewarp draw
// (both eyes, full swapchain resolution), plus the HUD layer's image once; in a menu, the menu
// screen's image. PNG files in <profile>\fs25vr_shots\<yyyyMMdd-HHmmss>\.
//
// Cost: the readback buffers are made on a worker thread before recording starts; the compositor
// thread only appends a copy of each submitted image to its own command list (one GPU copy into
// system memory per image: a few ms of GPU time on the compositor's queue per captured headset
// frame, so a frame or two may be late during the burst). The worker waits for the copies' fence,
// converts to 8-bit sRGB and encodes the PNGs (WIC), then frees the buffers.
//
// With spacewarp running, the burst also dumps what the warp read (warpdump.h), for the offline replay
// (tests/warptest.cpp): the motion field and the source image of both eyes of the first 3 game pairs
// shown (2 when the fields are very large), each copied once, with the first headset frame that comes
// from it; a pair still missing after the burst's last frame is taken from the next headset frames.
// Both eyes' source and field of a pair: some 115 MB at 3048x2544 with fields of 2032x1696.
namespace shot {

// One image kind's swapchain description (Width 0: none) and its colour format.
struct Target {
    D3D12_RESOURCE_DESC desc{};
    DXGI_FORMAT         format = DXGI_FORMAT_UNKNOWN;
};

// What the warp dump copies: the images' descriptions, and the extent of the fields in use.
struct WarpTargets {
    DXGI_FORMAT         format = DXGI_FORMAT_UNKNOWN;  // the images' colour format
    D3D12_RESOURCE_DESC src[2]{}, field[2]{};
    uint32_t            fieldW = 0, fieldH = 0;  // (a pair with a larger extent is not dumped)
    float               maxWarp = 0;
    float               worldScale = 0;
};

// A headset frame whose eyes come from a pair with a motion field (or, with spacewarpInterp=1, from any: pair.seq 0
// when it has none, then only the frame is noted).
struct WarpFrame {
    warpdump::Pair  pair;  // (index and the eyes' w, h are filled in by Record)
    int64_t         displayTime = 0;
    bool            debug = false;
    float           f[2]{};
    ID3D12Resource* src[2]{};    // the staging images: RENDER_TARGET before and after
    ID3D12Resource* field[2]{};  // PIXEL | NON_PIXEL_SHADER_RESOURCE before and after
    // spacewarpInterp=1: f of the way from 'prev' (seq 0: none, the plain copy of 'pair') to 'pair'
    bool            interp = false;
    warpdump::Pair  prev;
    ID3D12Resource *prevSrc[2]{}, *prevField[2]{};
};

// Any thread (xr.cpp calls it under the bridge's state lock). stereo: the eyes (and HUD) are
// captured, else the menu screen. warp (null: none): what the warp dump copies. false with the reason in 'msg' when a burst is still pending or
// the folder cannot be made; true: 'msg' is the folder.
bool Start(ID3D12Device* device, bool stereo, const Target eyes[2], const Target& hud, const Target& menu, int frames,
           const WarpTargets* warp, std::string& msg);
bool Busy();  // any thread: a burst is pending or being written

// Compositor thread, while it records its copy list (under the state lock): whether a burst is
// recording, and the copies of this headset frame's written images. img: left eye, right eye,
// HUD, menu screen (null: not written this frame); warped: that eye was drawn by the spacewarp.
// The images are in RENDER_TARGET state before and after. warp (null: none): the pair they come from.
bool Recording();
void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* const img[4], const bool warped[2], const WarpFrame* warp = nullptr);
// After the list was submitted (fence/value signalled after it), or fence null: it was not.
void Submitted(ID3D12Fence* fence, uint64_t value);

} // namespace shot
