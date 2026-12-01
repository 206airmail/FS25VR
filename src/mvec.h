#pragma once
#include <d3d12.h>
#include <cstdint>

// Motion vectors for app spacewarp (#17 phase 2, spacewarp=1 or 2; see docs/spacewarp.md).
// spacewarp=1: capture and validation only. spacewarp=2: the captures also feed the warp (warp.h),
// handed to the Present path by Take like the depth captures (depth.h).
//
// Where they come from: the motion vectors the engine hands to DLSS (Streamline slSetTagForFrame,
// buffer type motion vectors), per display plane, read exactly like the depth tag (depth.h, depth.cpp)
// and copied at the same point in the engine's command list into a texture of ours. slSetConstants
// gives what they mean (mvecScale, jitter, camera motion included, dilated, jittered, 3D,
// clipToPrevClip). Every ~10 s a few rows of the copy are read back to the CPU and summarized in
// "mvec:" log lines (mean / max motion in pixels, centre vs edge, the share that is near zero, and
// the motion the camera matrices alone predict for the far centre), so a run standing still and one
// turning in a vehicle tell whether the vectors are real and how they are scaled.

namespace mvec {

// Whether the capture runs: spacewarp 1 or 2 and SetWanted(true) (xr.cpp, at session start when the
// vectors can be used: spacewarp=1, or 2 with asyncSubmit and the two-plane DLSS hook; off at session end).
bool Wanted();
void SetWanted(bool on);

// What the newest copy of one plane's motion vectors holds, with what slSetConstants said about them
// for that dispatch (Booleans: 0 false, 1 true, 2 invalid / unknown).
struct Capture {
    ID3D12Resource* tex = nullptr;  // ours, resting in COPY_SOURCE; the engine's format
    D3D12_RESOURCE_DESC desc{};
    uint32_t x = 0, y = 0, w = 0, h = 0;  // the region in use (the tag's extent)
    bool  constsValid = false;
    float scale[2] = {};            // mvecScale: raw value -> image uv
    float invalidValue = 0;
    char  cameraMotion = 2, mv3D = 2, reset = 2, ortho = 2, jittered = 2, depthInverted = 2;
    float clipToPrev[4][4] = {};    // clipToPrevClip (row-major; row-vector form: clip' = clip * M)
    uint64_t seq = 0, since = 0;    // copies recorded so far / since the previous Take
};
// Present thread: the newest capture of 'plane' (0, 1) not taken before. False if none since.
bool Take(int plane, Capture& out);
// Session teardown, after the GPU went idle: frees the capture textures replaced by size changes.
void ReleaseRetired();

// The Streamline wrappers in upscaler.cpp (render threads; the dispatches are serialized), with the
// plane being upscaled (-1: outside the dispatch hook: ignored). 'cmd' is the D3D12 command list.
void OnTags(int plane, const void* tags, uint32_t n, void* cmd);
void OnConstants(int plane, const void* constants);
void OnEvaluate(int plane, const void* const* inputs, uint32_t n, void* cmd);
void OnDispatchEnd(int plane);

} // namespace mvec
