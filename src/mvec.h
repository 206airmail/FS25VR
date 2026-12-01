#pragma once
#include <cstdint>

// Motion vectors for app spacewarp (#17 phase 2, fs25vr.ini spacewarp=1; see docs/spacewarp.md).
// Phase 1: capture and validation only; nothing is submitted or warped yet.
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

// Whether spacewarp=1 (the capture runs only then).
bool Wanted();
// Session teardown, after the GPU went idle: frees the capture textures replaced by size changes.
void ReleaseRetired();

// The Streamline wrappers in upscaler.cpp (render threads; the dispatches are serialized), with the
// plane being upscaled (-1: outside the dispatch hook: ignored). 'cmd' is the D3D12 command list.
void OnTags(int plane, const void* tags, uint32_t n, void* cmd);
void OnConstants(int plane, const void* constants);
void OnEvaluate(int plane, const void* const* inputs, uint32_t n, void* cmd);
void OnDispatchEnd(int plane);

} // namespace mvec
