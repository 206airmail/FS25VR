#pragma once
#include <d3d12.h>
#include <cstdint>

// Expert (fs25vr.ini passProfile, default 0 = nothing installed, no per-pass work): GPU time of each of
// the engine's render passes, logged every 10 s. How it works: see passprofile.cpp.
namespace passprof {

// Two-phase install as InstallDisplayPlanes; nothing is changed unless every pattern matches.
void Install();

// Game queue / device known. Binds to the first one only.
void Init(ID3D12Device* device, ID3D12CommandQueue* queue);
void Disable();  // for good: the game moved to another queue or device

// The render pass setup hook (display.cpp): 'elem' is the pooled pass element the pass now uses.
void NotePass(const void* elem, uint32_t id, const char* name);

// From the Present path, before any VR work is queued: ends the frame.
void EndFrame();

} // namespace passprof
