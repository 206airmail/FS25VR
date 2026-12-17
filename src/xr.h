#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <cstdint>
#include <functional>
#include <string>

// What the Lua camera code needs to render one eye.
struct EyeView {
    int   eye;           // 0 = left, 1 = right
    float pos[3];        // eye position in recentred tracking space (metres * worldScale), camera axes
    float quat[4];       // eye orientation x,y,z,w in recentred tracking space
    // Two-plane frames (StereoPlanesWanted): pos/quat are the head pose (centre between the eyes),
    // fovY encloses both eyes, offX/offY are 0; the eyes' own views come from BeginStereoFrame.
    float fovY;          // radians, for setFovY
    float offX, offY;    // for setProjectionOffset
    uint64_t frame;      // present index this view will be shown on
    bool  second;        // second frame of a stereo pair (the simulation is frozen on it)
};

// Two-plane stereo (displayPlanes=4): one game frame renders both eyes through the engine's display
// planes. The mod places the camera at the head pose (centre between the eyes); each plane's view is
// that camera times the eye's pose relative to the head.
struct StereoPlane {
    float    pos[3];     // eye position relative to the head, camera axes (+X right, +Y up, -Z forward), metres * worldScale
    float    quat[4];    // eye orientation relative to the head, x,y,z,w
    float    tan[4];     // projection tangents at unit distance: left, right, bottom, top (left/bottom negative)
    uint32_t x, w, h;    // the plane's rectangle in the backbuffer (x, 0, w, h)
};
struct StereoFrame {
    StereoPlane plane[2];
    // One frustum enclosing both eyes' frusta, for the engine's single scene-wide culling pass:
    // head orientation, apex moved back along +Z so it contains both eye positions.
    float cullPos[3];
    float cullTan[4];
    // the culling far distance must reach every eye's far corners: far * cullFarScale + cullFarAdd
    float cullFarScale = 1, cullFarAdd = 0;
    float cullNearScale = 1;    // and the near distance must be nearer than every eye's near corners
    bool  cullClipped = false;  // an eye view reaches past 90 degrees off the head axis (not fully held)
};

namespace vr {

// Main thread, once per engine frame before the scene is updated (the display hook): true when this
// frame renders both eyes (two-plane mode, the mod placed the camera at the head pose for it). Plane
// rectangles split a backbuffer of bbW x bbH side by side.
bool BeginStereoFrame(uint32_t bbW, uint32_t bbH, StereoFrame& out);
// Lua thread: the mod placed the camera for the view GetView returned for 'frame'.
void CommitView(uint64_t frame);
// Lua thread: two-plane stereo is not possible right now (e.g. an upscaler is on); eyes alternate.
void SetStereoBlocked(bool blocked);
// True while GetView hands out head poses for two-plane frames (not alternating eyes).
bool StereoPlanesWanted();
// Main thread, in the engine's overlay composite of a two-plane frame: the engine's UI overlay
// texture and its current D3D12 state. True: the bridge copies it at this frame's Present and shows
// it on its own layer, so the engine must composite no overlay into the eye images.
bool CaptureHud(ID3D12Resource* overlay, uint32_t state);
// Whether CaptureHud can take the HUD at all now (ini, async, presentLag 0, no latency calibration).
bool HudCaptureAllowed();
// HUD split (hudSplit=1): HUD parts found by the Lua mod (each HUD display, each mod's draw) get
// their own panels; everything else stays on the centre panel. A part is known by a stable key
// (class or mod name) and an id for this run. Part 0 is the centre panel ("centre").
// Main thread (Lua). Each part's placement: yaw / pitch (degrees right / up, turned around you at
// hudDistance from where it is on the flat HUD) and scale (1 = as on the flat HUD); saved per key
// in modSettings\FS25_VR\hudLayout.xml. This is the move / resize API (controllers, #14, drive it).
constexpr int kHudCentrePart = 0;
constexpr int kMaxHudPartKeys = 64;  // ids for this run (more keys: no own panel)
// the id of the part with this key (registered on first use, its saved placement loaded); -1 if full
int HudPartId(const std::string& key);
// Main thread (the Lua mod, while a part draws): where part 'id' (> 0) drew this frame, in the
// game's screen coordinates (0..1, origin bottom left); several calls in a frame add up. CaptureHud
// turns the reports into this frame's panels (padded, held, merged where they overlap, limited to
// the layers the runtime allows); a part not reported for a while has no panel then.
void SetHudElementRect(int id, float x, float y, float w, float h);
bool HudPlacement(int id, float& yaw, float& pitch, float& scale);
// live (clamped: yaw -180..180, pitch -90..90, scale 0.2..5); saved by SaveHudLayout
bool SetHudPlacement(int id, float yaw, float pitch, float scale);
bool SaveHudLayout();
// Any thread, no locks: a save is due (a controller let go of a HUD part); FlushHudSave does it on the
// game thread (OnPresentImpl), outside the headset frame.
void RequestHudSave();
void FlushHudSave();
// every part back to its spot on the flat HUD (and saved)
bool ResetHudLayout();

// Render thread (called from the swap chain hooks).
void OnSwapChainCreated(ID3D12CommandQueue* queue, IDXGISwapChain* swap);
void OnPresent(IDXGISwapChain* swap);
void OnPostPresent();
void OnResizeBuffers();

// Lua thread.
bool IsRunning();
// VR mode (#10), any thread (the mod's VR mode key): false = flat screen play, the OpenXR session is
// ended (the instance kept) and none is created; true = VR again (a new session). Applied at the
// next Present; false: VR cannot run again in this run (it failed, see the log). VrWanted: the mode
// asked for last (false when VR cannot run again).
bool SetVrWanted(bool on);
bool VrWanted();
bool GetView(EyeView& out);
void RequestRecenter(bool automatic = false);
// The camera anchor's heading in the game world (radians): the one this frame's image is rendered
// with, and the live one (they differ while the mod holds the anchor for the second eye). 'key'
// identifies the camera; a new key starts a new turn history. 'context': 1 = on foot (first
// person), 2 = vehicle cab, 3 = any other camera.
void SetTurn(double renderYaw, double liveYaw, double key, int context);
void SetSymmetricFrustum(bool on);
// A live settings change (config.cpp ApplySetting): runs 'store' (writes g_config, returns whether
// the value changed) under the state lock, then, if it changed, resets the state that depends on it.
enum LiveEffect { kLiveView = 2, kLiveHud = 4, kLiveLock = 8 };  // view: cached view; HUD: lazy-follow heading; lock: frame lock controller
void ApplyLiveConfig(const std::function<bool()>& store, int effects);
// The screenshot key (any thread): the next screenshotFrames headset frames as submitted, saved as PNG files
// (shot.h). false (logged) when VR is not running or a screenshot is still pending; msg: the folder or why not.
bool RequestScreenshot(std::string& msg);
bool IsCalibrating();
bool NextFrameIsSecondEye();  // main thread, before the frame runs  // the mod should draw the latency marker this frame
const char* Status();

} // namespace vr
