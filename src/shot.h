#pragma once
#include <d3d12.h>
#include <cstdint>
#include <string>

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
namespace shot {

// One image kind's swapchain description (Width 0: none) and its colour format.
struct Target {
    D3D12_RESOURCE_DESC desc{};
    DXGI_FORMAT         format = DXGI_FORMAT_UNKNOWN;
};

// Any thread (xr.cpp calls it under the bridge's state lock). stereo: the eyes (and HUD) are
// captured, else the menu screen. false with the reason in 'msg' when a burst is still pending or
// the folder cannot be made; true: 'msg' is the folder.
bool Start(ID3D12Device* device, bool stereo, const Target eyes[2], const Target& hud, const Target& menu, int frames,
           std::string& msg);

// Compositor thread, while it records its copy list (under the state lock): whether a burst is
// recording, and the copies of this headset frame's written images. img: left eye, right eye,
// HUD, menu screen (null: not written this frame); warped: that eye was drawn by the spacewarp.
// The images are in RENDER_TARGET state before and after.
bool Recording();
void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* const img[4], const bool warped[2]);
// After the list was submitted (fence/value signalled after it), or fence null: it was not.
void Submitted(ID3D12Fence* fence, uint64_t value);

} // namespace shot
