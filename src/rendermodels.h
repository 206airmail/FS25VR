#pragma once
#include <d3d12.h>
#include <openxr/openxr.h>

// Runtime controller models (#40): XR_EXT_render_model + XR_EXT_interaction_render_model. The
// runtime enumerates a render model per device in use (after the action set is attached and the
// first xrSyncActions), hands out its glTF 2.0 binary asset and, each frame, a space that locates
// the model and the poses of its animatable nodes (buttons, triggers, thumbsticks). The assets load
// and parse on a thread of their own (WIC decodes the textures) and upload once on the compositor
// queue; the pointer pass draws them textured and lit, depth tested, in place of the hand-made mesh
// (controllers.cpp). Any hand without a ready model keeps that mesh.
//
// THREADING: everything here runs on the compositor thread (or with it stopped), as in
// controllers.h, except the loader threads, which touch only their own job and the asset they fill,
// and the shader compile thread (once per process, started with the first session).
namespace rm {

// Instance creation: the extensions to enable (both listed by the runtime, controllerModel=1 and the
// controllers drawn). Fills names (up to 3: XR_EXT_uuid too when listed) and returns how many.
uint32_t InstanceExtensions(bool (*listed)(const char*), const char* names[3]);

// Session lifetime (controllers.cpp, after the action set is attached; Shutdown before the session
// is destroyed). enabled: the instance has the extensions. hands: /user/hand/left, /user/hand/right.
void InitSession(XrInstance instance, XrSession session, bool enabled, const XrPath hands[2]);
void ShutdownSession();
// After a ShutdownSession: true if a loader thread was still inside an OpenXR call (it waits ~2 s).
// The session (and, on instance loss, the instance) must then not be destroyed: they are leaked and
// VR stays off for the rest of the process. Sticky.
bool LoaderStuck();
// XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT or an interaction profile change: enumerate
// the models again at the next Sync. Any thread.
void Refresh();

// Compositor thread, after xrSyncActions: (re)enumerates if asked, starts asset loads, locates the
// models and reads their node states at the frame's display time.
void Sync(XrSpace local, XrTime displayTime);
// Whether this hand (0 left, 1 right) has a runtime model that is loaded: it then replaces the
// fallback mesh for that hand (drawn while the runtime locates it; ~0.5 s without that and the
// hand shows the mesh again).
bool HandHasModel(int hand);

// Compositor thread, while the pointer pass is recorded. Prepare (once per frame, before Draw):
// the pipeline for this device/format and any pending upload (its data copied a few MB per frame,
// then recorded and submitted on 'queue' ahead of the drawing). False: nothing can be drawn this
// frame. Draw: every visible model into one eye. eye: local space -> eye view (rotation quaternion, translation); proj as the mesh shader's
// (2/(R-L), (R+L)/(R-L), 2/(U-D), (U+D)/(U-D)); eyeMid: between the eyes (local), for the light.
// The command list's root signature and pipeline are changed (the caller sets its own again).
bool Prepare(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format);
// handOk[h]: the hand's controller is connected and tracked (controllers.cpp); a model in a hand that is not is skipped.
void Draw(ID3D12GraphicsCommandList* cl, const XrPosef& eye, const float proj[4], XrVector3f eyeMid, float nearZ,
          const bool handOk[2]);
// Device change (compositor stopped, GPU drained): every GPU object and cached asset.
void ReleaseGpu();

} // namespace rm
