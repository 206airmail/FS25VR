#pragma once
#include <d3d12.h>
#include <openxr/openxr.h>

// Hand controllers (#14): OpenXR actions (aim / grip pose, select, squeeze, thumbstick, menu per
// hand), a laser from the aim pose that hits the panels the compositor shows (the menu screen, the
// HUD panels) and drives the game's mouse cursor there, and the controllers and rays drawn on a
// layer of their own above every panel (a quad per eye, or a projection layer: pointerLayer).
//
// THREADING RULE: the compositor thread (the one that runs the OpenXR frame loop) makes every call to
// Sync, BeginPanels/AddPanel/SetHudFrame, Interact, Acquire, Render and Release, and owns all the
// state behind them (no lock; debug builds assert it). InitSession/ShutdownSession/CancelInput/
// ReleaseGpu run with the compositor stopped (or on it). Only Watchdog may be called from the game
// thread, and it touches nothing but two atomics and SendInput.
// Threads: async mode only (asyncSubmit=1). The compositor thread owns the OpenXR frame loop and
// makes every per-frame call here. Init/Shutdown run under the state lock with the compositor not
// inside a frame (session creation and teardown). Any OpenXR input failure is logged once and turns
// the controllers off for the session; the mouse and keyboard work as before.
namespace ctl {

// Session lifetime. Init after the session and its reference spaces exist; Shutdown before the
// session is destroyed (after the GPU drained: it destroys the pointer swapchain). eyeGaze: the
// instance has XR_EXT_eye_gaze_interaction and the system supports it (foveation=2): the action set
// gets an eye gaze action too (the set exists then even with the controllers off). renderModels:
// the instance has XR_EXT_render_model + XR_EXT_interaction_render_model (rendermodels.h).
void InitSession(XrInstance instance, XrSession session, bool async, bool eyeGaze, bool renderModels);
void ShutdownSession();
// The session stops running frames (XR_SESSION_STATE_STOPPING): lets go of any mouse button a
// controller holds down and ends a HUD part grab (saved). Under the state lock.
void CancelInput();
// Game thread, each Present: lets go of a mouse button a controller holds if the frame loop has not
// run Interact for about 0.5 s (a failing or stuck xrWaitFrame / xrBeginFrame).
void Watchdog();
// Any thread: true while a hand controller owns the pointer and its ray is on a panel (held ~150 ms
// after it leaves). The bridge then skips drawing the mouse cursor into the panel images.
bool PointerActive();
// Device change (compositor stopped, GPU drained): the GPU objects made on the old device.
void ReleaseGpu();
// XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: logs the profile now bound to each hand.
void OnProfileChanged(XrSession session);
// Whether a layer may be used for the controllers (the HUD leaves room for it).
int LayersReserved(uint32_t maxLayers);

// Compositor thread, each headset frame, after xrBeginFrame, without the state lock: syncs the
// actions and locates the hands and the eyes at the frame's display time.
void Sync(XrSession session, XrSpace local, XrSpace view, XrTime displayTime);
// Any thread: the latest tracked gaze direction (unit, head / view space axes) if Sync saw one in the
// last 100 ms; false otherwise (no eye gaze this session, not tracked, blinking).
bool Gaze(float dir[3]);
// The head pose Sync located (local space); false if it is not valid this frame.
bool HeadPose(XrPosef& out);

// Under the state lock, while the compositor builds this frame's layers: the panels it submits, in
// local space, topmost last. (u0, v0) - (u1, v1): the part of the game window the panel shows
// (fractions, origin top left). part: the HUD part whose placement the panel uses (-1: the menu
// screen). Cylinders: pose is the axis, the image centred along -z (as XrCompositionLayerCylinderKHR).
struct Panel {
    XrPosef pose{{0, 0, 0, 1}, {0, 0, 0}};
    float   w = 0, h = 0;  // quad: metres
    float   radius = 0, angle = 0, aspect = 1;
    bool    cylinder = false;
    int     part = -1;
    bool    centre = false;  // the split HUD's centre panel: the part panels' rectangles are holes in it
    float   u0 = 0, v0 = 0, u1 = 1, v1 = 1;
};
void BeginPanels();
void AddPanel(const Panel& p);
// The HUD's base (local space) and pivot height, for moving HUD parts; hud false: no HUD panels.
void SetHudFrame(bool hud, const XrPosef& base, float pivotHeight);

// Compositor thread, without the state lock, after the panels were added: hit tests, the cursor,
// clicks, keys and HUD part grabs (SetHudPlacement / SaveHudLayout take the state lock themselves).
void Interact(float dt);

// Compositor thread. Acquire (without the lock, before the layers are built): a pointer swapchain
// image for this frame, if anything is to be drawn. Render (under the state lock, after Interact):
// records and submits the drawing on 'queue', writes the layers to submit last into out (at most
// room of them: a quad per eye with pointerLayer=1 and room for two, else one projection layer)
// and returns how many (0: none). Release (before xrEndFrame): hands the image back.
void Acquire(ID3D12Device* device, XrSession session, DXGI_FORMAT format, uint32_t recW, uint32_t recH);
uint32_t Render(ID3D12CommandQueue* queue, XrSpace local, XrCompositionLayerBaseHeader** out, uint32_t room);
void Release();

} // namespace ctl
