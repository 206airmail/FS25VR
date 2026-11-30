#pragma once

// Patches the game's dxgi imports so we see every factory, swap chain and Present.
bool InstallDxgiHooks();
// The real dxgi factory's swap chain hooks (a thread InstallDxgiHooks starts; since v1.20 the only
// way swap chains are seen, and with them FitWindow): 0 not yet, 1 hooked, -1 failed.
int RealFactoryHooked();

// Writes an absolute jump at 'target' to 'detour' (target must have >= 12 patchable bytes).
bool WriteJump(void* target, void* detour);
