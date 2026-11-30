#pragma once

// Patches the game's dxgi imports so we see every factory, swap chain and Present.
bool InstallDxgiHooks();
// The real dxgi factory's swap chain hooks (a thread InstallDxgiHooks starts; since v1.20 the only
// way swap chains are seen, and with them FitWindow): 0 not yet, 1 hooked, -1 failed.
int RealFactoryHooked();

// gameQueuePriority=1: hooks the game's D3D12CreateDevice import so the game's HIGH-priority command
// queues are created NORMAL. Call after LoadConfig, before the game creates its device.
void InstallGameQueueHook();
// While one is alive on this thread, CreateCommandQueue calls are ours (or the OpenXR runtime's
// during xrCreateSession) and keep the priority they ask for.
struct OwnQueueScope {
    OwnQueueScope();
    ~OwnQueueScope();
    OwnQueueScope(const OwnQueueScope&) = delete;
    OwnQueueScope& operator=(const OwnQueueScope&) = delete;
};

// Writes an absolute jump at 'target' to 'detour' (target must have >= 12 patchable bytes).
bool WriteJump(void* target, void* detour);
