#pragma once

// DLSS in two-plane mode (fs25vr.ini dlssStereo, displayPlanes=4).
//
// The engine already runs DLSS per display plane (each plane's post-processing chain calls the
// upscaler dispatcher with its own color, depth, motion vectors, exposure and output), but every
// call goes through NVIDIA Streamline with the same viewport handle (0): both eyes would feed one
// DLSS history. dlssStereo:
//   0 = off: the Lua mod keeps blocking two-plane mode while DLSS/DLAA is on (eyes alternate);
//   1 = test: two-plane mode allowed with DLSS, engine unchanged (shared viewport), calls logged;
//   2 = per-eye (default): plane 1 runs DLSS on Streamline viewport 1 (own feature and history), logged.
// Same two-phase install as InstallDisplayPlanes. Safe to call repeatedly.
bool InstallUpscalerHooks(bool final);

// The upscaler dispatcher (hooked with two-plane DLSS) ran in the last second: DLSS is upscaling.
bool UpscalerDispatchedRecently();
// The dlssStereo mode in effect (0 when off or when the engine code was not found).
int DlssStereoActive();

// Any temporal upscaler: after a run-time window size change (flat <-> VR, the headset's resolution)
// the engine keeps its motion vector target at the old size; this asks it to rebuild the upscaler
// once the size holds (see upscaler.cpp). Same two-phase install; WatchUpscalerTargets every Present.
bool InstallUpscalerTargetWatch(bool final);
void WatchUpscalerTargets();
