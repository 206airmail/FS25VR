#pragma once
#include <d3d12.h>
#include <cstdint>

// Scene depth for the headset runtime (#17 phase 1, fs25vr.ini submitDepth): each eye's depth goes
// to the runtime with the projection layer (XR_KHR_composition_layer_depth), so it can reproject
// positionally (SteamVR Motion Smoothing, the runtime's own reprojection) instead of rotation only.
//
// Where the depth comes from: the depth buffer the engine hands to DLSS (Streamline
// slSetTagForFrame, buffer type depth), per display plane (the upscaler hook knows which plane
// is being upscaled). That tag names the D3D12 resource, the state it is in and the region in use;
// slSetConstants gives the view-to-clip matrix that wrote it, from which the depth mapping
// (reversed or not, near and far) is read. The tag's own structures are checked by their Streamline
// type ids before anything in them is used, the matrix by its shape. So depth is only submitted with
// DLSS / DLAA running through the two-plane DLSS hook (displayPlanes=4, dlssStereo 1 or 2); with
// TAA, FSR or XeSS there is no depth (logged once).
//
// The copy: inside the engine's command list, right where Streamline is told about the depth (tag
// time for a tag valid only then, else at the evaluate), the depth buffer is copied into a texture
// of ours (barriers from and back to the state the tag gives; copies change no pipeline state). The
// bridge copies that texture into the eye's depth staging at Present on the same queue.

namespace depth {

// What the newest copy of one plane's depth holds.
struct Capture {
    ID3D12Resource* tex = nullptr;   // ours, resting in COPY_SOURCE; the engine's depth format family
    D3D12_RESOURCE_DESC desc{};      // its desc (the staging textures are made the same)
    uint32_t x = 0, y = 0, w = 0, h = 0;  // the region the engine rendered (the tag's extent)
    // OpenXR XrCompositionLayerDepthInfoKHR semantics, in game units (xr.cpp divides by worldScale):
    // nearZ is the distance at depth value 0, farZ at 1 (nearZ > farZ: reversed-Z); may be infinite
    float nearZ = 0, farZ = 0;
    bool  valid = false; // the projection (nearZ / farZ) was usable when the copy was recorded
    uint64_t seq = 0;    // the plane's copies recorded so far (this one included)
    uint64_t since = 0;  // copies recorded since the previous Take (1 expected: one per frame)
};

// xr.cpp: whether copies are wanted (a session with the depth extension, asyncSubmit, submitDepth=1).
void SetWanted(bool on);
// Session teardown, after the GPU went idle: frees the capture textures replaced by size changes.
void ReleaseRetired();
// The profiler's ExecuteCommandLists hook (profile=1): which queue runs the list with the newest
// copy ('swapQueue': the swap chain's), logged once (the copy must be ordered with the Present copy).
void OnExecute(bool swapQueue, uint32_t n, ID3D12CommandList* const* lists);
// Present thread: the newest capture of 'plane' (0, 1) not taken before. False if none since.
bool Take(int plane, Capture& out);

// The Streamline wrappers in upscaler.cpp (render threads; the dispatches are serialized), with the
// plane being upscaled (-1: outside the dispatch hook: ignored). 'cmd' is the D3D12 command list
// (may be null for tags).
void OnTags(int plane, const void* tags, uint32_t n, void* cmd);
void OnConstants(int plane, const void* constants);
void OnEvaluate(int plane, const void* const* inputs, uint32_t n, void* cmd);
// The dispatch hook returns: a tag not used by an evaluate is dropped (its resource may go away).
void OnDispatchEnd(int plane);

} // namespace depth
