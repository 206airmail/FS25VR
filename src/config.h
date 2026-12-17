#pragma once

#include <string>
#include <utility>
#include <vector>

struct Config {
    bool  enabled         = true;   // master switch; when false the DLL is a pure dinput8 passthrough
    bool  forceNoVsync    = true;   // the HMD paces the game, the desktop mirror must not
    int   presentLag      = 0;      // frames between a Lua camera update and the Present that shows it
    float worldScale      = 1.0f;   // >1 makes the world feel smaller
    float menuDistance    = 2.0f;   // metres to the flat menu screen
    float menuSize        = 66.0f;  // degrees: how wide the menu screen looks (its width follows from the distance)
    float menuWidth       = 2.6f;   // metres: derived from menuSize and menuDistance (DeriveWidths); an old key read only to migrate
    // displayPlanes=4: the game HUD on its own panel in front of you instead of inside each eye image
    bool  hudLayer        = true;
    // HUD panel placement: 0 = fixed in front of the recentred position (like the menu), 1 = on the
    // head, 2 = fixed until the head turns more than hudFollowAngle away, then it turns after it
    int   hudFollow       = 0;
    float hudFollowAngle  = 40.0f;  // degrees (hudFollow=2)
    float hudDistance     = 1.2f;   // metres in front of the recentred head position
    float hudSize         = 60.5f;  // degrees: how wide the HUD panel looks
    float hudWidth        = 1.4f;   // metres, derived like menuWidth (the height follows the overlay's aspect: the game window's)
    float hudHeight       = -0.1f;  // metres up (negative: below eye level)
    // HUD split: the HUD parts the Lua mod finds (each HUD display, each mod's HUD) on their own
    // panels, everything else on the centre panel. Placements per part: hudLayout.xml (vr::HudPartId).
    bool  hudSplit        = true;
    // the menu screen and the HUD's centre panel (or single panel) curved around you, every point at
    // its distance (cylinder layers, when the runtime has them); off or unsupported: flat panels
    bool  curvedPanels    = true;
    bool  fitWindow       = true;   // shrink a window taller than the screen, keep rendering at full size
    bool  syncEyes        = true;   // freeze the simulation on second-eye frames
    int   syncPhase       = 0;      // 1 = freeze the other parity (if the engine pipelines physics)
    int   eyeOrder        = 0;      // 0 = left eye on even frames, 1 = right eye on even frames
    bool  symmetricFrustum = true;  // centred per-eye projection (screen-space effects assume it)
    bool  clipMouse       = true;   // keep the cursor inside the game window while it is focused
    bool  showCursor      = true;   // draw the mouse pointer into the headset image
    bool  asyncSubmit     = true;   // headset frame loop on its own thread; the game never waits for it
    bool  controllers     = true;   // hand controllers point at the menu and HUD panels and click (needs asyncSubmit)
    bool  showControllers = true;   // draw the controllers and their rays in the headset
    int   pointerLayer    = 1;      // the controllers' layer: 0 = a projection layer, 1 = one quad per eye (like the panels)
    bool  controllerModel = true;   // 1 = the runtime's controller models when it has them (XR_EXT_interaction_render_model), 0 = always the built-in mesh
    bool  runtimeCentre   = true;   // 1 = the centre is the runtime's (SteamVR seated position), no recentre to the head at start; 0 = recentre to the head at start
    bool  startInVr       = true;   // 0 = start on the flat screen (no OpenXR session until the VR mode key)
    // game window on the flat screen (VR off; VR on: a window at the headset's size, window.h): 0 = the game's own
    // display settings (its resolution; full screen / borderless: borderless on its monitor), 1 = borderless full
    // screen, 2 = a window filling the work area. (Replaces flatWindow, whose saved 1 meant borderless.)
    int   flatDisplay     = 0;
    bool  submitDepth     = false;  // each eye's scene depth (the DLSS depth input) goes to the runtime with the eyes (XR_KHR_composition_layer_depth, depth.h)
    int   turnReprojection = 1;     // headset smooths turns: 0 off, 1 on foot, 2 also vehicles/other cameras
    bool  profile         = false;  // GPU timestamps + per-frame CSV
    bool  passProfile     = false;  // expert: GPU time of each engine render pass, logged every 10 s (passprofile.h)
    bool  forceRender     = false;  // debug: do the full VR copy even when the headset is idle
    int   displayPlanes   = 0;      // experimental: 1 = IDisplay pass-through probe, 2 = two planes side by side, 3 = 2 + plane origin offset,
                                    // 4 = headset: both eyes in one frame (falls back to alternating eyes)
    int   dlssStereo      = 2;      // displayPlanes=4 with DLSS/DLAA: 0 = DLSS blocks two-plane mode (eyes alternate), 1 = test: allowed,
                                    // engine unchanged (eyes share one DLSS history), 2 = each eye its own DLSS viewport (see upscaler.h)
    // foveated rendering (foveation.h): 0 = off (nothing hooked), 1 = fixed (each eye's projection
    // centre), 2 = eye-tracked (XR_EXT_eye_gaze_interaction; fixed while the gaze is not tracked)
    int   foveation       = 0;
    float foveationInner  = 0.6f;   // full-rate radius, in half eye-image heights from the centre
    float foveationOuter  = 1.0f;   // the middle ring ends here; beyond it the outer rate
    int   foveationRate   = 1;      // 1 = middle 2x1, outer 2x2; 2 = middle 2x2, outer 4x4 (2x2 if the GPU lacks 4x4)
    bool  foveationDepthOnly = true;  // depth-only passes (a depth prepass) at a scene size get the same rates (0: full rate, as before)
    int   frameLock       = -1;     // displayPlanes=4: game frame every N headset frames, phase-locked (-1 = auto N, 0 = off, 1..6 = fixed N)
    int   dashboardFps    = 15;     // SteamVR dashboard open (session not focused): game frames capped to this many per second, so the
                                    // GPU has room for the dashboard (0 = no cap; async submission only)
    int   dashboardHold   = 0;      // experiment (fs25vr.ini only): dashboard open, the game thread is held after Present (no new
                                    // game GPU work) and one game frame (two with alternating eyes) passes every this many
                                    // seconds (1..3: under Windows' 5 s hung-window limit); 0 = off. Async submission only
    int   spacewarp       = 2;      // player setting (default on, restart; #17 phase 2, docs/spacewarp.md): 1 (test) captures the DLSS
                                    // motion vectors and logs summaries of them; 2 also warps the eye images with them
    int   spacewarpDebug  = 0;      // expert (fs25vr.ini only): with spacewarp=2, 1 shows the motion field as colour
                                    // in the eyes instead of the warped image (red / green: x / y motion; black: none)
    int   spacewarpIsolate = 0;     // expert test (fs25vr.ini only): with spacewarp=2, 1 records the field pass but the
                                    // headset gets plain copies (no warp draw); 2 records no field pass (nothing warped)
    bool  spacewarpInterp = true;   // expert (fs25vr.ini only, restart): with spacewarp=2, the headset frames between two game
                                    // frames are interpolated from both; false pushes the newest one on (less delay, more artefacts)
    int   screenshotFrames = 4;     // expert (fs25vr.ini only): headset frames saved per screenshot key press (1..16)
    bool  shadowPlaneFix  = true;   // expert (fs25vr.ini only): displayPlanes=4, right-eye sun shadows: every render pass uses
                                    // its own culling view's light data (0 = engine as is, mismatches are logged)
    int   dlssPreset      = 0;      // expert (fs25vr.ini only): DLSS model while the headset runs (needs dlssStereo 1 or 2): 0 = the game's
                                    // (NVIDIA's default), 5 = E, 6 = F (older, faster), 10 = J, 11 = K, 12 = L, 13 = M
    bool  aoProjectionFix = true;   // expert (fs25vr.ini only): XeGTAO uses the off-centre projection (symmetricFrustum=0), see engineview.cpp
    bool  depthOfField    = false;  // expert (fs25vr.ini only): the game's depth of field while the headset runs (0 = off in VR)
    bool  lensFlare       = false;  // expert (fs25vr.ini only): the game's lens flare while the headset runs (0 = off in VR)
    float debugEyeCant    = 0;      // debug (displayPlanes=4): turn each eye outward by this many degrees, rendered and submitted
    bool  deferPatches    = false;  // debug: skip the load-time engine scan (simulates a DRM-wrapped exe)
    bool  debugLog        = false;  // verbose per-frame logging
};

extern Config g_config;
void LoadConfig();
// The player settings file LoadConfig used, UTF-8 with forward slashes (as the game's XML functions
// take paths); empty if the profile folder was not found.
const std::string& SettingsPath();
// The game's profile folder (<Documents>\My Games\FarmingSimulator2025\, with the trailing backslash);
// empty if it was not found.
const std::wstring& ProfileFolder();
// Every player key with its value after LoadConfig (fs25vr.ini, then settings.xml), formatted as in
// settings.xml; in settings.xml order. Fixed at load: runtime changes (projection key) do not show.
const std::vector<std::pair<std::string, std::string>>& StartSettings();
// Live apply (the settings screen's Save; main thread). Ids index the config keys, fixed for the run;
// only player keys have a name. PlayerKeyLive: ApplySetting can change the key while the game runs
// (else it needs a restart). ApplySetting(id, value): value as the settings screen holds it (bools
// 1/0, frameLock exactly -1 = auto), converted and clamped as in settings.xml; false if the key needs a
// restart or the id is not a player key.
int SettingIdCount();
const char* PlayerKeyName(int id);  // nullptr: not a player key
bool PlayerKeyLive(int id);
bool ApplySetting(int id, double value);
// menuWidth / hudWidth from the angular sizes and distances (width = 2 * distance * tan(size / 2)).
// LoadConfig calls it; a live change of a size or distance too (under the state lock, see xr.h).
void DeriveWidths();
// HUD part placements (vr::HudPartId), one per part key: <profile>\modSettings\FS25_VR\hudLayout.xml,
// written by the bridge (vr::SaveHudLayout). Load: false if there is none (or no profile folder).
struct HudLayoutEntry {
    std::string key;
    float yaw = 0, pitch = 0, scale = 1;
};
bool LoadHudLayout(std::vector<HudLayoutEntry>& out);
bool WriteHudLayout(const std::vector<HudLayoutEntry>& entries);
// Outside DllMain, once: logs whether the shell agrees with the profile folder LoadConfig used.
void CheckProfileDir();
