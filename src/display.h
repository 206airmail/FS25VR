#pragma once

#include <cstddef>

// Experimental (fs25vr.ini displayPlanes, default 0 = off, nothing installed).
// Wraps the IDisplay object the engine renders each frame through (the leftover HMD/stereo path):
//   1 = pass-through probe: every IDisplay call is forwarded unchanged and logged;
//   2 = two display planes side by side in the backbuffer, one per eye, in a single frame;
//   3 = as 2, and plane 1 also reports viewport origin (w/2, 0);
//   4 = headset: on VR frames (vr::BeginStereoFrame) two planes side by side, each with its eye's
//       pose relative to the camera and its eye's frustum; one plane otherwise.
// Same two-phase install as InstallGamePatches (see game.h). Safe to call repeatedly.
bool InstallDisplayPlanes(bool final);

// The displayPlanes mode in effect once the engine has rendered through the wrapper (0 = off).
int DisplayPlanesActive();

// Mode 4 with hudLayer=1 and the engine's overlay code found: two-plane frames show the HUD on its
// own layer (not inside the eye images).
bool HudLayerAvailable();
// The same without this frame's overlay: the engine's HUD overlay code was found (mode 4, hudLayer=1).
bool HudSitesFound();

// Helpers shared with upscaler.cpp: the one match of a byte pattern ("48 8B ?? ...") in the exe's
// .text (null if none or ambiguous); a copy of fn's first n bytes (whole instructions, no
// rip-relative operands) followed by a jump back to fn + n.
unsigned char* FindTextPattern(const char* pattern);
void* MakeTrampoline(unsigned char* fn, size_t n);
