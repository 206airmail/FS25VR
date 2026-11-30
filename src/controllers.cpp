// Hand controllers (#14): see controllers.h.
//
// Input: one action set, every action on both hands (subaction paths), bindings suggested for the
// core 1.0 controller profiles. Pointing: the aim pose's ray (-z) against the panels the compositor
// submits this frame, with the same poses and sizes; the topmost panel hit wins (layers composite in
// submit order). The hit's spot in the game window moves the OS cursor there (the bridge draws the
// cursor into the panel images, so it shows where the ray hits) and the trigger clicks there.
// Rendering: both eyes (located at the frame's display time) into one image of its own, drawn on
// the compositor queue: a shaded controller mesh at the grip (depth tested), the ray and a cursor
// where it hits (on top). Submitted last, as one quad layer per eye that shows exactly that eye's
// projection (pointerLayer=1: composited like the panels, so it stays over them on runtimes that
// put quad layers above extra projection layers), or as a projection layer (pointerLayer=0).

#include "controllers.h"
#include "config.h"
#include "log.h"
#include "rendermodels.h"
#include "window.h"
#include "xr.h"

#include <openxr/openxr_platform.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstring>
#include <iterator>
#include <mutex>
#include <vector>

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;

XrVector3f Add(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f Sub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f Mul(XrVector3f a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
XrVector3f Cross(XrVector3f a, XrVector3f b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float Len(XrVector3f a) { return sqrtf(Dot(a, a)); }

XrQuaternionf QMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrQuaternionf QConj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }
XrVector3f QRot(const XrQuaternionf& q, const XrVector3f& v)
{
    XrQuaternionf r = QMul(QMul(q, {v.x, v.y, v.z, 0}), QConj(q));
    return {r.x, r.y, r.z};
}
XrPosef PoseInverse(const XrPosef& p)
{
    XrPosef r;
    r.orientation = QConj(p.orientation);
    r.position = Mul(QRot(r.orientation, p.position), -1.0f);
    return r;
}
XrVector3f PoseApply(const XrPosef& p, XrVector3f v) { return Add(QRot(p.orientation, v), p.position); }

float WrapPi(float a)
{
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}

struct Hand {
    XrPath   path = XR_NULL_PATH;
    XrSpace  aimSpace = XR_NULL_HANDLE, gripSpace = XR_NULL_HANDLE;
    bool     aimValid = false, gripValid = false;
    // a controller is bound to this hand (its interaction profile is not none); an idle or switched
    // off controller can still report an "active" pose at a stale spot (seen: just above the eyes)
    bool     connected = false;
    XrPosef  aim{}, grip{};
    bool     select = false, squeeze = false, menu = false;      // held now
    bool     selectDown = false, squeezeDown = false, menuDown = false;  // pressed this frame
    // a button held while its action was inactive (no focus, the SteamVR dashboard) is not a press
    // when the action comes back: it must be seen released first
    bool     selectLock = true, squeezeLock = true, menuLock = true;
    bool     armed = false;    // the squeeze began on a HUD panel that can be grabbed
    float    holdT = 0;        // seconds the squeeze has been held while armed
    int      armPart = -1;     // the HUD part it began on
    XrVector2f stick{};
    // this frame's hit (Interact): the panel (index into the panels), the point, the window spot
    int      hit = -1;
    XrVector3f hitPoint{};
    float    fx = 0, fy = 0;
    XrVector3f end{};      // where the drawn ray ends
    bool     endHit = false;
};

struct Input {
    bool        enabled = false;  // attached and syncing
    bool        gazeOn = false;   // the eye gaze action (foveation=2) attached and syncing
    XrAction    gaze = XR_NULL_HANDLE;
    XrSpace     gazeSpace = XR_NULL_HANDLE;
    XrInstance  instance = XR_NULL_HANDLE;
    XrSession   session = XR_NULL_HANDLE;
    XrActionSet set = XR_NULL_HANDLE;
    XrAction    aim = XR_NULL_HANDLE, grip = XR_NULL_HANDLE, select = XR_NULL_HANDLE, squeeze = XR_NULL_HANDLE,
                stick = XR_NULL_HANDLE, menu = XR_NULL_HANDLE;
    Hand        hand[2];
    bool        headValid = false;
    XrPosef     head{};
    bool        viewsValid = false;
    XrView      views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    std::vector<ctl::Panel> panels;
    bool        hud = false;
    XrPosef     hudBase{{0, 0, 0, 1}, {0, 0, 0}};
    float       hudPivot = 0;
    int         active = 1;  // the hand that drives the cursor (the last to press its trigger)
    // The cursor belongs to the controller only after it moved (or clicked) since the mouse last
    // moved it; any mouse movement (the cursor is not where we put it) hands it back to the mouse.
    bool        owned = false;
    bool        haveRef = false;
    XrVector3f  ref{};        // active aim direction when the mouse took the cursor
    bool        weSet = false;    // the cursor is where we put it (lastSet), as far as we know
    POINT       lastSet{};
    bool        seen = false;     // lastSeen: the cursor position last frame
    POINT       lastSeen{};
    ULONGLONG   mouseTime = 0;    // when the cursor last moved other than by us (GetTickCount64)
    float       lastFx = -1, lastFy = -1;
    int         leftHand = -1, rightHand = -1;  // the hand holding a mouse button down (-1: none)
    // HUD part grab (squeeze on a HUD panel)
    int         grabHand = -1, grabPart = -1;
    float       gYaw = 0, gPitch = 0, gAz = 0, gEl = 0, gR = 1;  // at the grab: placement, spot (radians), distance
    float       yaw = 0, pitch = 0, scale = 1;                 // the placement now
    bool        grabMoved = false;
    bool        grabBroke = false;  // the ray left the dead zone around the grab spot
    unsigned    warps = 0;          // GameCursorWarps() last frame
} I;

// the latest gaze (head axes), for foveation on the game thread
std::mutex g_gazeMtx;
bool       g_gazeValid = false;
float      g_gazeDir[3] = {0, 0, -1};
ULONGLONG  g_gazeTick = 0;

void SetGaze(bool valid, const float* dir = nullptr)
{
    std::lock_guard<std::mutex> lock(g_gazeMtx);
    g_gazeValid = valid;
    if (!valid) return;
    memcpy(g_gazeDir, dir, sizeof(g_gazeDir));
    g_gazeTick = GetTickCount64();
}

// (atomics: the game thread's Watchdog reads them)
std::atomic<unsigned>  g_buttons{0};   // bit 0 left, bit 1 right: a mouse button a controller holds
std::atomic<ULONGLONG> g_tick{0};      // when Interact last ran
std::atomic<bool>      g_forceRelease{false};
std::atomic<ULONGLONG> g_pointerUntil{0};  // PointerActive() holds until this tick (the ray was on a panel)
#ifndef NDEBUG
DWORD g_owner = 0;                     // the thread that runs Sync (the compositor)
#endif

// pointer layer: its swapchain (both eyes side by side) and the GPU objects that draw into it
struct Gpu {
    ID3D12Device*              device = nullptr;
    ID3D12RootSignature*       root = nullptr;
    ID3D12PipelineState*       pso = nullptr;      // 2D shapes, no depth test
    ID3D12PipelineState*       rayPso = nullptr;   // rays and cursors: depth tested (LESS_EQUAL), no depth writes
    ID3D12PipelineState*       meshPso = nullptr;  // the controller mesh (lit, depth tested)
    ID3D12Resource*            mesh = nullptr;     // its vertices (upload heap, written once)
    D3D12_VERTEX_BUFFER_VIEW   meshView = {};
    UINT                       meshCount = 0;
    ID3D12CommandAllocator*    alloc[3] = {};
    UINT64                     allocFence[3] = {};
    int                        allocIndex = 0;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence*               fence = nullptr;
    UINT64                     fenceValue = 0;
    bool                       failed = false;  // could not be made: no drawing this run (logged)
    bool                       ready = false;   // every object above is made (for 'format')
    DXGI_FORMAT                format = DXGI_FORMAT_UNKNOWN;

    XrSwapchain                chain = XR_NULL_HANDLE;
    bool                       chainFailed = false;
    uint32_t                   w = 0, h = 0;    // one eye's rectangle
    std::vector<ID3D12Resource*> images;
    ID3D12DescriptorHeap*      rtvHeap = nullptr;
    UINT                       rtvInc = 0;
    ID3D12Resource*            depth = nullptr;    // the swapchain image's size (both eyes)
    ID3D12DescriptorHeap*      dsvHeap = nullptr;
    bool                       waitPending = false;  // acquired, wait timed out: wait on it again
    bool                       acquired = false;     // acquired and waited on: release this frame
    uint32_t                   index = 0;
    XrCompositionLayerQuad           quad[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    XrCompositionLayerProjection     layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
} G;

void ReleaseButtons()
{
    if (I.leftHand >= 0) PointerButton(0, false);
    if (I.rightHand >= 0) PointerButton(1, false);
    I.leftHand = I.rightHand = -1;
    g_buttons = 0;
}

// ends a HUD part grab; saved (on the game thread, later) if it moved the part
void EndGrab()
{
    if (I.grabHand >= 0) I.hand[I.grabHand].armed = false;  // (a new squeeze to grab again)
    if (I.grabHand >= 0 && I.grabMoved) vr::RequestHudSave();
    I.grabHand = I.grabPart = -1;
    I.grabMoved = I.grabBroke = false;
}

// any OpenXR input failure: logged once, no controllers for the rest of the session
void Fail(const char* what, XrResult r)
{
    char b[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (I.instance) xrResultToString(I.instance, r, b);
    Log("controllers: %s failed (%s); controllers off for this session, mouse and keyboard as before", what, b);
    I.enabled = false;
    ReleaseButtons();
    EndGrab();
    for (Hand& h : I.hand) h.aimValid = h.gripValid = false;
}

// an eye gaze failure: logged once, no gaze for the rest of the session (fixed foveation)
void GazeFail(const char* what, XrResult r)
{
    char b[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (I.instance) xrResultToString(I.instance, r, b);
    Log("eye gaze: %s failed (%s); eye-tracked foveation uses fixed foveation for this session", what, b);
    I.gazeOn = false;
    SetGaze(false);
}

// ---------------------------------------------------------------------------------------------
// Input

bool CreateAction(XrAction& a, const char* name, const char* label, XrActionType type, const XrPath hands[2])
{
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    strcpy(ci.actionName, name);
    strcpy(ci.localizedActionName, label);
    ci.actionType = type;
    ci.countSubactionPaths = 2;
    ci.subactionPaths = hands;
    XrResult r = xrCreateAction(I.set, &ci, &a);
    if (XR_FAILED(r)) {
        Fail("xrCreateAction", r);
        return false;
    }
    return true;
}

// One profile's suggested bindings: each entry an action and the path below /user/hand/<side>
// (hands: bit 0 left, bit 1 right). False if the runtime rejects them (another profile may work).
struct Bind { XrAction* action; const char* path; int hands; };
bool Suggest(const char* profile, const Bind* binds, int count)
{
    XrPath prof;
    if (XR_FAILED(xrStringToPath(I.instance, profile, &prof))) return false;
    std::vector<XrActionSuggestedBinding> list;
    static const char* const kSide[2] = {"/user/hand/left", "/user/hand/right"};
    for (int i = 0; i < count; i++)
        for (int h = 0; h < 2; h++) {
            if (!(binds[i].hands & (1 << h))) continue;
            char path[XR_MAX_PATH_LENGTH];
            snprintf(path, sizeof(path), "%s%s", kSide[h], binds[i].path);
            XrPath p;
            XrResult r = xrStringToPath(I.instance, path, &p);
            if (XR_FAILED(r)) {
                Log("controllers: path %s not accepted (%d)", path, (int)r);
                return false;
            }
            list.push_back({*binds[i].action, p});
        }
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = prof;
    sb.countSuggestedBindings = (uint32_t)list.size();
    sb.suggestedBindings = list.data();
    XrResult r = xrSuggestInteractionProfileBindings(I.instance, &sb);
    if (XR_FAILED(r)) {
        char b[XR_MAX_RESULT_STRING_SIZE] = "?";
        xrResultToString(I.instance, r, b);
        Log("controllers: bindings for %s not accepted (%s)", profile, b);
        return false;
    }
    return true;
}

bool LocateValid(XrSpace space, XrSpace base, XrTime t, XrPosef& out, bool needTracked = false)
{
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(space, base, t, &loc))) return false;
    if (!(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT))
        return false;
    // a controller: some tracking now (a pose only "valid" from an untracked device is a stale spot)
    if (needTracked && !(loc.locationFlags & (XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT |
                                              XR_SPACE_LOCATION_POSITION_TRACKED_BIT)))
        return false;
    out = loc.pose;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Pointing

// The ray (origin o, unit direction d) against one panel: distance, the spot in the panel's image
// (u, v: 0..1, origin top left) and so in the game window.
bool HitPanel(const ctl::Panel& p, XrVector3f o, XrVector3f d, float& t, float& fx, float& fy)
{
    const XrPosef inv = PoseInverse(p.pose);
    const XrVector3f lo = PoseApply(inv, o), ld = QRot(inv.orientation, d);
    float u, v;
    if (!p.cylinder) {
        if (ld.z > -1e-6f) return false;  // only from the front (+z, where its image faces)
        t = -lo.z / ld.z;
        if (t <= 0) return false;
        u = (lo.x + t * ld.x) / p.w + 0.5f;
        v = 0.5f - (lo.y + t * ld.y) / p.h;
        if (u < 0 || u > 1 || v < 0 || v > 1) return false;
    } else {
        // the cylinder x^2 + z^2 = r^2 around its axis (y); its image spans the central angle
        // centred on -z, left to right as seen from the axis, height r * angle / aspect
        const float r = p.radius, height = r * p.angle / std::max(p.aspect, 1e-4f);
        const float a = ld.x * ld.x + ld.z * ld.z, b = 2 * (lo.x * ld.x + lo.z * ld.z),
                    c = lo.x * lo.x + lo.z * lo.z - r * r;
        const float disc = b * b - 4 * a * c;
        if (a < 1e-9f || disc < 0 || p.angle <= 0) return false;
        const float sq = sqrtf(disc);
        bool found = false;
        for (float tc : {(-b - sq) / (2 * a), (-b + sq) / (2 * a)}) {
            if (tc <= 0) continue;
            const XrVector3f q = Add(lo, Mul(ld, tc));
            if (q.x * ld.x + q.z * ld.z <= 0) continue;  // only from inside (its image faces the axis)
            u = atan2f(q.x, -q.z) / p.angle + 0.5f;
            v = 0.5f - q.y / height;
            if (u < 0 || u > 1 || v < 0 || v > 1) continue;
            t = tc;
            found = true;
            break;
        }
        if (!found) return false;
    }
    fx = p.u0 + u * (p.u1 - p.u0);
    fy = p.v0 + v * (p.v1 - p.v0);
    return true;
}

// The topmost panel the ray hits (-1: none). The split HUD's centre panel has the part panels'
// rectangles cut out: a ray there passes through it.
int HitPanels(XrVector3f o, XrVector3f d, float& t, float& fx, float& fy)
{
    for (int i = (int)I.panels.size() - 1; i >= 0; i--) {
        const ctl::Panel& p = I.panels[i];
        if (!HitPanel(p, o, d, t, fx, fy)) continue;
        bool hole = false;
        if (p.centre)
            for (const ctl::Panel& q : I.panels)
                if (!q.centre && q.part >= 0 && fx >= q.u0 && fx <= q.u1 && fy >= q.v0 && fy <= q.v1) hole = true;
        if (!hole) return i;
    }
    return -1;
}

XrVector3f AimDir(const Hand& h) { return QRot(h.aim.orientation, {0, 0, -1}); }

// A point in the HUD's base frame, from the pivot: direction angles (right, up) and distance.
void HudAngles(XrVector3f localPoint, float& az, float& el, float& r)
{
    XrVector3f p = PoseApply(PoseInverse(I.hudBase), localPoint);
    p.y -= I.hudPivot;
    r = Len(p);
    az = atan2f(p.x, -p.z);
    el = atan2f(p.y, sqrtf(p.x * p.x + p.z * p.z));
}

// The ray against the sphere of radius r around the HUD pivot (the hand is inside it): the far hit.
bool HudSphere(XrVector3f o, XrVector3f d, float r, XrVector3f& out)
{
    const XrPosef inv = PoseInverse(I.hudBase);
    XrVector3f lo = PoseApply(inv, o);
    lo.y -= I.hudPivot;
    const XrVector3f ld = QRot(inv.orientation, d);
    const float b = Dot(lo, ld), c = Dot(lo, lo) - r * r, disc = b * b - c;
    if (disc < 0) return false;
    const float t = -b + sqrtf(disc);
    if (t <= 0) return false;
    out = Add(o, Mul(d, t));
    return true;
}

// Can a squeeze on this panel grab a HUD part? Not the split HUD's centre panel, and not the menu screen.
bool Grabbable(int hit) { return hit >= 0 && I.panels[hit].part >= 0 && !I.panels[hit].centre; }

void UpdateGrab(float dt)
{
    constexpr float kHoldSecs = 0.3f;  // the lone panel (hudSplit=0) is the whole HUD: grabbed only after this
    // a grab: squeeze on a HUD part's panel (any hand not already holding one). Accidental squeezes
    // (not begun on a panel, or the lone panel not held long enough) grab nothing.
    for (int h = 0; h < 2; h++) {
        Hand& hd = I.hand[h];
        if (!hd.squeeze) {
            hd.armed = false;
            hd.holdT = 0;
        } else if (hd.squeezeDown) {
            hd.armed = Grabbable(hd.hit);
            hd.armPart = hd.armed ? I.panels[hd.hit].part : -1;
            hd.holdT = 0;
        } else if (hd.armed) {
            hd.holdT += dt;
        }
    }
    if (I.grabHand < 0 && I.hud)
        for (int h = 0; h < 2; h++) {
            Hand& hd = I.hand[h];
            if (!hd.armed || !hd.squeeze || !Grabbable(hd.hit)) continue;
            const int part = I.panels[hd.hit].part;
            if (part != hd.armPart) continue;  // (a squeeze that slid onto another panel grabs nothing)
            if (part == 0 && hd.holdT < kHoldSecs) continue;
            float s = 1;
            if (!vr::HudPlacement(part, I.gYaw, I.gPitch, s)) continue;
            HudAngles(hd.hitPoint, I.gAz, I.gEl, I.gR);
            if (I.gR < 0.05f) continue;
            I.grabHand = h;
            I.grabPart = part;
            I.grabMoved = I.grabBroke = false;
            I.yaw = I.gYaw, I.pitch = I.gPitch, I.scale = s;
            Log("controllers: %s hand holds HUD part %d (yaw %.1f pitch %.1f scale %.2f)", h ? "right" : "left", part,
                I.gYaw, I.gPitch, s);
            break;
        }
    if (I.grabHand < 0) return;
    Hand& hd = I.hand[I.grabHand];
    if (!hd.squeeze || !hd.aimValid || !I.hud) {
        if (I.grabMoved)
            Log("controllers: HUD part %d placed at yaw %.1f pitch %.1f scale %.2f", I.grabPart, I.yaw, I.pitch, I.scale);
        EndGrab();  // (saved later on the game thread, only if it moved)
        return;
    }
    // the drag: the panel turns around the pivot by as much as the ray's spot on the sphere through
    // the grab point did since the grab (yaw right, pitch up, from the placement it had then)
    float yaw = I.yaw, pitch = I.pitch, scale = I.scale;
    XrVector3f p;
    if (HudSphere(hd.aim.position, AimDir(hd), I.gR, p)) {
        float az, el, r;
        HudAngles(p, az, el, r);
        // a dead zone of 2 degrees around the grab spot: hand jitter moves (and saves) nothing
        if (!I.grabBroke && hypotf(WrapPi(az - I.gAz), el - I.gEl) < 2.0f * kDeg) {
            yaw = I.gYaw;
            pitch = I.gPitch;
        } else {
            I.grabBroke = true;
            yaw = I.gYaw + WrapPi(az - I.gAz) / kDeg;
            yaw = WrapPi(yaw * kDeg) / kDeg;
            pitch = std::clamp(I.gPitch + (el - I.gEl) / kDeg, -90.0f, 90.0f);
        }
        hd.end = p;
        hd.endHit = true;
    }
    // the thumbstick up / down resizes it (about 2x per second at full tilt)
    const float sy = fabsf(hd.stick.y) > 0.2f ? hd.stick.y : 0.0f;
    if (sy != 0) scale = std::clamp(I.scale * expf(sy * 0.7f * dt), 0.2f, 5.0f);
    if ((yaw != I.yaw || pitch != I.pitch || scale != I.scale) && vr::SetHudPlacement(I.grabPart, yaw, pitch, scale)) {
        I.yaw = yaw, I.pitch = pitch, I.scale = scale;
        I.grabMoved = true;
    }
}

// ---------------------------------------------------------------------------------------------
// Rendering

const char* kShader = R"(
cbuffer C : register(b0) { float4 p0; float4 p1; float4 p2; float4 p3; float4 col; float4 prm; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID)
{
    V o;
    o.pos = id == 0 ? p0 : (id == 1 ? p1 : (id == 2 ? p2 : p3));
    o.uv = float2(id & 1, id >> 1);
    return o;
}
// prm.x: 0 = a bar (u across, v along it; prm.y fades it out along v), 1 = a disc, 2 = the cursor
// (a disc of col with a dark rim, readable on bright and dark windows alike)
float4 ps(V i) : SV_Target
{
    if (prm.x > 1.5) {
        float r = length(i.uv * 2 - 1), aa = max(fwidth(r), 1e-4);
        float outer = saturate((1 - r) / aa), core = saturate((0.62 - r) / aa);
        float a = outer * lerp(0.6, 1, core) * col.a;
        return float4(col.rgb * core * col.a, a);
    }
    float d = prm.x > 0.5 ? length(i.uv * 2 - 1) : abs(i.uv.x * 2 - 1);
    float a = saturate((1 - d) / max(fwidth(d), 1e-4));
    if (prm.x < 0.5) a *= lerp(1, 1 - i.uv.y, prm.y);
    a *= col.a;
    return float4(col.rgb * a, a);
}
)";

// The controller mesh. r0..r2: the rows of grip space -> eye view (rotation | translation); proj:
// 2/(R-L), (R+L)/(R-L), 2/(U-D), (U+D)/(U-D) (the tangents of the eye's fov); light.xyz: towards the
// light (eye view), light.w: the near plane. Opaque.
const char* kMeshShader = R"(
cbuffer C : register(b0) { float4 r0; float4 r1; float4 r2; float4 proj; float4 tint; float4 light; };
struct VI { float3 pos : POSITION; float3 nrm : NORMAL; float3 col : COLOR; };
struct VO { float4 pos : SV_Position; float3 nrm : NORMAL; float3 col : COLOR; float3 v : TEXCOORD0; };
VO vs(VI i)
{
    VO o;
    float4 p = float4(i.pos, 1);
    float3 v = float3(dot(r0, p), dot(r1, p), dot(r2, p));
    o.pos = float4(proj.x * v.x + proj.y * v.z, proj.z * v.y + proj.w * v.z, -v.z - light.w, -v.z);
    o.nrm = float3(dot(r0.xyz, i.nrm), dot(r1.xyz, i.nrm), dot(r2.xyz, i.nrm));
    o.col = i.col * tint.rgb;
    o.v = v;
    return o;
}
float4 ps(VO i) : SV_Target
{
    float3 n = normalize(i.nrm), e = normalize(-i.v), l = light.xyz;
    float diff = saturate(dot(n, l));
    float spec = pow(saturate(dot(n, normalize(l + e))), 24) * 0.3;
    float rim = pow(1 - saturate(dot(n, e)), 3) * 0.2;
    return float4(i.col * (0.3 + 0.7 * diff) + spec + rim, 1);
}
)";

struct DrawConsts {
    float p[4][4];
    float col[4];
    float prm[4];
};
struct MeshConsts {
    float row[3][4];
    float proj[4];
    float tint[4];
    float light[4];
};
static_assert(sizeof(MeshConsts) == sizeof(DrawConsts), "the two shaders share one root signature");
constexpr UINT kConsts = sizeof(DrawConsts) / 4;

// The controller: a low-poly model in grip space (OpenXR grip: z along the tube the closed fingers
// make, -z towards the thumb), symmetric in x so it serves both hands. A tapered handle, a head
// with a dark face and a thumbstick, and a tracking ring around the head.
struct MeshVertex { float p[3], n[3], c[3]; };

std::vector<MeshVertex> BuildControllerMesh()
{
    std::vector<MeshVertex> m;
    auto vert = [&](XrVector3f p, XrVector3f n, const float c[3]) {
        m.push_back({{p.x, p.y, p.z}, {n.x, n.y, n.z}, {c[0], c[1], c[2]}});
    };
    // a frustum around the z axis from (z0, radius r0) to (z1, r1), centre (cx, cy); caps optional
    constexpr int kSides = 20;
    auto frustum = [&](float cx, float cy, float z0, float r0, float z1, float r1, const float c[3], bool cap0, bool cap1) {
        float nr = z1 - z0, nz = -(r1 - r0);
        if (nr < 0) nr = -nr, nz = -nz;
        const float nl = sqrtf(nr * nr + nz * nz);
        nr /= nl, nz /= nl;
        for (int i = 0; i < kSides; i++) {
            const float a0 = 2 * kPi * i / kSides, a1 = 2 * kPi * (i + 1) / kSides;
            const float c0 = cosf(a0), s0 = sinf(a0), c1 = cosf(a1), s1 = sinf(a1);
            const XrVector3f p00{cx + r0 * c0, cy + r0 * s0, z0}, p01{cx + r0 * c1, cy + r0 * s1, z0},
                p10{cx + r1 * c0, cy + r1 * s0, z1}, p11{cx + r1 * c1, cy + r1 * s1, z1};
            const XrVector3f n0{nr * c0, nr * s0, nz}, n1{nr * c1, nr * s1, nz};
            vert(p00, n0, c), vert(p10, n0, c), vert(p11, n1, c);
            vert(p00, n0, c), vert(p11, n1, c), vert(p01, n1, c);
            if (cap0) {
                const XrVector3f n{0, 0, z0 > z1 ? 1.0f : -1.0f};
                vert({cx, cy, z0}, n, c), vert(p00, n, c), vert(p01, n, c);
            }
            if (cap1) {
                const XrVector3f n{0, 0, z1 > z0 ? 1.0f : -1.0f};
                vert({cx, cy, z1}, n, c), vert(p10, n, c), vert(p11, n, c);
            }
        }
    };
    // the swapchain is sRGB, so these are linear values (the grey they are meant to look, ^2.2)
    const float body[3] = {0.1483f, 0.1643f, 0.1989f}, face[3] = {0.0177f, 0.0203f, 0.0259f}, stick[3] = {0.0039f, 0.0039f, 0.0050f},
                ring[3] = {0.4854f, 0.5310f, 0.6121f};
    // handle (bottom +z) flaring into the head (top -z)
    frustum(0, 0, 0.062f, 0.013f, 0.052f, 0.017f, body, true, false);
    frustum(0, 0, 0.052f, 0.017f, -0.008f, 0.019f, body, false, false);
    frustum(0, 0, -0.008f, 0.019f, -0.026f, 0.025f, body, false, false);
    frustum(0, 0, -0.026f, 0.025f, -0.038f, 0.030f, body, false, false);
    frustum(0, 0, -0.038f, 0.030f, -0.044f, 0.027f, body, false, false);
    frustum(0, 0, -0.044f, 0.027f, -0.0445f, 0.027f, face, false, true);
    // thumbstick: a post and a cap
    frustum(0, 0.006f, -0.0445f, 0.0045f, -0.052f, 0.0045f, stick, false, false);
    frustum(0, 0.006f, -0.052f, 0.0085f, -0.057f, 0.0080f, stick, true, true);
    // tracking ring: a torus around the head, tilted 25 degrees about x
    constexpr int kAround = 28, kTube = 8;
    constexpr float kR = 0.047f, kr = 0.0055f, kTilt = 25.0f * kDeg;
    const float ct = cosf(kTilt), st = sinf(kTilt);
    auto tor = [&](int iu, int iv, XrVector3f& p, XrVector3f& n) {
        const float u = 2 * kPi * iu / kAround, v = 2 * kPi * iv / kTube;
        n = {cosf(v) * cosf(u), cosf(v) * sinf(u), sinf(v)};
        p = {(kR + kr * cosf(v)) * cosf(u), (kR + kr * cosf(v)) * sinf(u), kr * sinf(v)};
        auto tilt = [&](XrVector3f a) { return XrVector3f{a.x, a.y * ct - a.z * st, a.y * st + a.z * ct}; };
        p = tilt(p);
        n = tilt(n);
        p.y -= 0.004f;
        p.z -= 0.034f;
    };
    for (int iu = 0; iu < kAround; iu++)
        for (int iv = 0; iv < kTube; iv++) {
            XrVector3f p[4], n[4];
            tor(iu, iv, p[0], n[0]), tor(iu + 1, iv, p[1], n[1]), tor(iu, iv + 1, p[2], n[2]), tor(iu + 1, iv + 1, p[3], n[3]);
            vert(p[0], n[0], ring), vert(p[1], n[1], ring), vert(p[3], n[3], ring);
            vert(p[0], n[0], ring), vert(p[3], n[3], ring), vert(p[2], n[2], ring);
        }
    return m;
}

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

ID3DBlob* Compile(PFN_D3DCompile compile, const char* src, const char* entry, const char* target)
{
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = compile(src, strlen(src), "fs25vr_pointer", nullptr, nullptr, entry, target,
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) Log("controllers: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
    if (err) err->Release();
    return SUCCEEDED(hr) ? code : nullptr;
}

// The drawing objects (not the swapchain). Only once their GPU work is done (or the device is gone).
void DropGpuObjects()
{
    auto drop = [](auto*& p) {
        if (p) p->Release();
        p = nullptr;
    };
    for (auto*& a : G.alloc) drop(a);
    for (UINT64& f : G.allocFence) f = 0;
    drop(G.list);
    drop(G.fence);
    drop(G.pso);
    drop(G.rayPso);
    drop(G.meshPso);
    drop(G.mesh);
    G.meshView = {};
    G.meshCount = 0;
    drop(G.root);
    G.fenceValue = 0;
    G.ready = false;
}

// Waits (up to ~1 s) until the GPU has finished every pointer drawing submitted so far.
bool PointerGpuIdle()
{
    if (!G.fence || G.fence->GetCompletedValue() >= G.fenceValue) return true;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (ev && SUCCEEDED(G.fence->SetEventOnCompletion(G.fenceValue, ev))) WaitForSingleObject(ev, 1000);
    if (ev) CloseHandle(ev);
    const UINT64 c = G.fence->GetCompletedValue();
    return c != UINT64_MAX && c >= G.fenceValue;
}

bool InitGpu(ID3D12Device* device, DXGI_FORMAT format)
{
    if (G.ready && G.device == device && G.format == format) return true;
    if (G.failed) return false;
    if (G.ready) {  // another swapchain format (same device: the previous session's work is done)
        if (!PointerGpuIdle()) return false;
        DropGpuObjects();
    }
    G.failed = true;  // until everything below is made
    G.device = device;
    G.format = format;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) {
        Log("controllers: d3dcompiler_47.dll not available; controllers not drawn");
        return false;
    }
    ID3DBlob* vs = Compile(compile, kShader, "vs", "vs_5_0");
    ID3DBlob* ps = Compile(compile, kShader, "ps", "ps_5_0");
    ID3DBlob* mvs = Compile(compile, kMeshShader, "vs", "vs_5_0");
    ID3DBlob* mps = Compile(compile, kMeshShader, "ps", "ps_5_0");
    bool meshOk = false;
    bool ok = vs && ps;  // the mesh is optional: a failure there leaves the rays and cursors
    D3D12_ROOT_PARAMETER param = {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.Num32BitValues = kConsts;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 1;
    rsd.pParameters = &param;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;  // (the mesh's vertices)
    ID3DBlob* rs = nullptr;
    ID3DBlob* rsErr = nullptr;
    ok = ok && SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rsErr)) &&
         SUCCEEDED(device->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&G.root)));
    if (rs) rs->Release();
    if (rsErr) rsErr->Release();
    if (ok) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = G.root;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        D3D12_RENDER_TARGET_BLEND_DESC& b = pd.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;  // premultiplied alpha, as the layer is composited
        b.SrcBlend = D3D12_BLEND_ONE;
        b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        b.BlendOp = D3D12_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D12_BLEND_ONE;
        b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xffffffff;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = format;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;  // matches the D32 buffer that is bound
        pd.SampleDesc.Count = 1;
        // stencil is off, but keep its ops valid
        pd.DepthStencilState.DepthEnable = FALSE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        pd.DepthStencilState.StencilReadMask = pd.DepthStencilState.StencilWriteMask = 0xff;
        for (D3D12_DEPTH_STENCILOP_DESC* so : {&pd.DepthStencilState.FrontFace, &pd.DepthStencilState.BackFace}) {
            so->StencilFailOp = so->StencilDepthFailOp = so->StencilPassOp = D3D12_STENCIL_OP_KEEP;
            so->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        ok = SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&G.pso)));
        // rays and cursors: tested against the mesh's depth, never written
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        ok = ok && SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&G.rayPso)));
        // the mesh: opaque, depth tested, its vertices from a buffer
        if (mvs && mps) {
        static const D3D12_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        pd.VS = {mvs->GetBufferPointer(), mvs->GetBufferSize()};
        pd.PS = {mps->GetBufferPointer(), mps->GetBufferSize()};
        pd.InputLayout = {il, (UINT)std::size(il)};
        b.BlendEnable = FALSE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        meshOk = SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&G.meshPso)));
        }
    }
    if (ok && meshOk) {
        const std::vector<MeshVertex> mesh = BuildControllerMesh();
        const UINT bytes = (UINT)(mesh.size() * sizeof(MeshVertex));
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = bytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* p = nullptr;
        const D3D12_RANGE none = {0, 0};
        meshOk = SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                           nullptr, IID_PPV_ARGS(&G.mesh))) &&
                 SUCCEEDED(G.mesh->Map(0, &none, &p));
        if (meshOk) {
            memcpy(p, mesh.data(), bytes);
            G.mesh->Unmap(0, nullptr);
            G.meshView = {G.mesh->GetGPUVirtualAddress(), bytes, (UINT)sizeof(MeshVertex)};
            G.meshCount = (UINT)mesh.size();
        }
    }
    if (ok && !G.meshCount) {
        Log("controllers: the controller mesh could not be made; rays and cursors only");
        if (G.meshPso) G.meshPso->Release();
        G.meshPso = nullptr;
        if (G.mesh) G.mesh->Release();
        G.mesh = nullptr;
        G.meshView = {};
    }
    for (ID3DBlob* blob : {vs, ps, mvs, mps})
        if (blob) blob->Release();
    for (auto& a : G.alloc)
        ok = ok && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
    ok = ok && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, G.alloc[0], nullptr,
                                                   IID_PPV_ARGS(&G.list)));
    if (ok) G.list->Close();
    ok = ok && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&G.fence)));
    if (!ok) {
        Log("controllers: GPU objects could not be made; controllers not drawn");
        DropGpuObjects();  // (nothing of them was submitted)
        return false;
    }
    G.failed = false;
    G.ready = true;
    return true;
}

void DestroyChain()
{
    // its images only once the drawing into them is done (the session's queue drain covers it too;
    // this wait does not depend on that one succeeding)
    if (G.chain && !PointerGpuIdle()) Log("controllers: pointer drawing still queued on the GPU at swapchain teardown");
    if (G.chain && !rm::LoaderStuck()) xrDestroySwapchain(G.chain);  // (stuck: leaked, see rm::LoaderStuck)
    G.chain = XR_NULL_HANDLE;
    G.images.clear();
    if (G.rtvHeap) G.rtvHeap->Release();
    G.rtvHeap = nullptr;
    if (G.depth) G.depth->Release();
    G.depth = nullptr;
    if (G.dsvHeap) G.dsvHeap->Release();
    G.dsvHeap = nullptr;
    G.waitPending = G.acquired = false;
    G.chainFailed = false;
}

bool EnsureChain(XrSession session, DXGI_FORMAT format, uint32_t recW, uint32_t recH)
{
    if (G.chain) return true;
    if (G.chainFailed) return false;
    G.chainFailed = true;
    // half the recommended size: the shapes are smooth-edged, so this is plenty
    G.w = std::clamp(recW / 2, 256u, 2048u);
    G.h = std::clamp(recH / 2, 256u, 2048u);
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = format;
    ci.sampleCount = 1;
    ci.width = G.w * 2;
    ci.height = G.h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XrResult r = xrCreateSwapchain(session, &ci, &G.chain);
    uint32_t n = 0;
    if (XR_SUCCEEDED(r)) r = xrEnumerateSwapchainImages(G.chain, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (XR_SUCCEEDED(r) && n) r = xrEnumerateSwapchainImages(G.chain, n, &n, (XrSwapchainImageBaseHeader*)imgs.data());
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = n;
    // the mesh's depth buffer, the image's size (cleared each frame; only the compositor queue uses it)
    D3D12_DESCRIPTOR_HEAP_DESC dh = {};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dh.NumDescriptors = 1;
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC dd = {};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = G.w * 2;
    dd.Height = G.h;
    dd.DepthOrArraySize = 1;
    dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.SampleDesc.Count = 1;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = DXGI_FORMAT_D32_FLOAT;
    cv.DepthStencil.Depth = 1.0f;
    HRESULT dhr = S_OK;
    if (XR_SUCCEEDED(r) && n) {
        dhr = G.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&G.rtvHeap));
        if (SUCCEEDED(dhr)) dhr = G.device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&G.dsvHeap));
        if (SUCCEEDED(dhr))
            dhr = G.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                    IID_PPV_ARGS(&G.depth));
    }
    if (XR_FAILED(r) || !n || FAILED(dhr)) {
        if (XR_FAILED(r) || !n)
            Log("controllers: pointer swapchain %ux%u could not be made (%d); controllers not drawn", G.w * 2, G.h, (int)r);
        else
            Log("controllers: pointer depth buffer/heaps %ux%u could not be made (hr 0x%08x); controllers not drawn", G.w * 2,
                G.h, (unsigned)dhr);
        if (G.chain) xrDestroySwapchain(G.chain);
        G.chain = XR_NULL_HANDLE;
        auto drop = [](auto*& p) {
            if (p) p->Release();
            p = nullptr;
        };
        drop(G.rtvHeap);
        drop(G.dsvHeap);
        drop(G.depth);
        return false;
    }
    G.device->CreateDepthStencilView(G.depth, nullptr, G.dsvHeap->GetCPUDescriptorHandleForHeapStart());
    G.rtvInc = G.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (uint32_t i = 0; i < n; i++) {
        G.images.push_back(imgs[i].texture);
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = format;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE h = G.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * G.rtvInc;
        G.device->CreateRenderTargetView(imgs[i].texture, &rd, h);
    }
    G.chainFailed = false;
    Log("controllers: pointer layer swapchain created %ux%u (%u images)", G.w * 2, G.h, n);
    return true;
}

bool AnythingToDraw()
{
    if (!I.enabled || !g_config.showControllers || !I.viewsValid) return false;
    for (const Hand& h : I.hand)
        if (h.aimValid || h.gripValid) return true;
    return false;
}

// The controllers' actions and their suggested bindings; false (logged, controllers off) on failure.
bool CreateControllerActions(XrPath hands[2], int& ok)
{
    XrResult r = xrStringToPath(I.instance, "/user/hand/left", &hands[0]);
    if (XR_SUCCEEDED(r)) r = xrStringToPath(I.instance, "/user/hand/right", &hands[1]);
    if (XR_FAILED(r)) return Fail("xrStringToPath", r), false;
    I.hand[0].path = hands[0];
    I.hand[1].path = hands[1];
    if (!CreateAction(I.aim, "aim", "Aim", XR_ACTION_TYPE_POSE_INPUT, hands) ||
        !CreateAction(I.grip, "grip", "Grip", XR_ACTION_TYPE_POSE_INPUT, hands) ||
        !CreateAction(I.select, "select", "Click", XR_ACTION_TYPE_BOOLEAN_INPUT, hands) ||
        !CreateAction(I.squeeze, "squeeze", "Right click / move HUD", XR_ACTION_TYPE_BOOLEAN_INPUT, hands) ||
        !CreateAction(I.stick, "thumbstick", "Resize HUD", XR_ACTION_TYPE_VECTOR2F_INPUT, hands) ||
        !CreateAction(I.menu, "menu", "Back (Esc)", XR_ACTION_TYPE_BOOLEAN_INPUT, hands))
        return false;

    // core 1.0 profiles (paths as in the 1.0 spec's interaction profile list)
    constexpr int kBoth = 3, kLeft = 1, kRight = 2;
    const Bind simple[] = {{&I.aim, "/input/aim/pose", kBoth}, {&I.grip, "/input/grip/pose", kBoth},
                           {&I.select, "/input/select/click", kBoth}, {&I.menu, "/input/menu/click", kBoth}};
    const Bind wmr[] = {{&I.aim, "/input/aim/pose", kBoth},          {&I.grip, "/input/grip/pose", kBoth},
                        {&I.select, "/input/trigger/value", kBoth},  {&I.squeeze, "/input/squeeze/click", kBoth},
                        {&I.stick, "/input/thumbstick", kBoth},      {&I.menu, "/input/menu/click", kBoth}};
    const Bind index[] = {{&I.aim, "/input/aim/pose", kBoth},         {&I.grip, "/input/grip/pose", kBoth},
                          {&I.select, "/input/trigger/click", kBoth}, {&I.squeeze, "/input/squeeze/value", kBoth},
                          {&I.stick, "/input/thumbstick", kBoth},     {&I.menu, "/input/b/click", kBoth}};
    const Bind touch[] = {{&I.aim, "/input/aim/pose", kBoth},         {&I.grip, "/input/grip/pose", kBoth},
                          {&I.select, "/input/trigger/value", kBoth}, {&I.squeeze, "/input/squeeze/value", kBoth},
                          {&I.stick, "/input/thumbstick", kBoth},     {&I.menu, "/input/menu/click", kLeft},
                          {&I.menu, "/input/b/click", kRight}};
    const Bind vive[] = {{&I.aim, "/input/aim/pose", kBoth},         {&I.grip, "/input/grip/pose", kBoth},
                         {&I.select, "/input/trigger/click", kBoth}, {&I.squeeze, "/input/squeeze/click", kBoth},
                         {&I.stick, "/input/trackpad", kBoth},       {&I.menu, "/input/menu/click", kBoth}};
    ok = 0;
    ok += Suggest("/interaction_profiles/khr/simple_controller", simple, (int)std::size(simple));
    ok += Suggest("/interaction_profiles/microsoft/motion_controller", wmr, (int)std::size(wmr));
    ok += Suggest("/interaction_profiles/valve/index_controller", index, (int)std::size(index));
    ok += Suggest("/interaction_profiles/oculus/touch_controller", touch, (int)std::size(touch));
    ok += Suggest("/interaction_profiles/htc/vive_controller", vive, (int)std::size(vive));
    if (!ok) return Fail("xrSuggestInteractionProfileBindings (every profile)", XR_ERROR_PATH_UNSUPPORTED), false;
    return true;
}

// The eye gaze action (XR_EXT_eye_gaze_interaction) and its binding; false (logged) on failure.
bool CreateGazeAction()
{
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    strcpy(ci.actionName, "eye_gaze");
    strcpy(ci.localizedActionName, "Eye gaze (foveated rendering)");
    ci.actionType = XR_ACTION_TYPE_POSE_INPUT;
    XrResult r = xrCreateAction(I.set, &ci, &I.gaze);
    if (XR_FAILED(r)) {
        I.gaze = XR_NULL_HANDLE;
        return GazeFail("xrCreateAction (eye gaze)", r), false;
    }
    XrPath prof, path;
    r = xrStringToPath(I.instance, "/interaction_profiles/ext/eye_gaze_interaction", &prof);
    if (XR_SUCCEEDED(r)) r = xrStringToPath(I.instance, "/user/eyes_ext/input/gaze_ext/pose", &path);
    if (XR_FAILED(r)) return GazeFail("xrStringToPath (eye gaze)", r), false;
    XrActionSuggestedBinding bind{I.gaze, path};
    XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    sb.interactionProfile = prof;
    sb.countSuggestedBindings = 1;
    sb.suggestedBindings = &bind;
    r = xrSuggestInteractionProfileBindings(I.instance, &sb);
    if (XR_FAILED(r)) return GazeFail("xrSuggestInteractionProfileBindings (eye gaze)", r), false;
    return true;
}

// The hands' aim and grip spaces (after the attach); false (logged, controllers off) on failure.
bool CreateHandSpaces(XrSession session)
{
    XrResult r;
    for (Hand& h : I.hand) {
        XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sc.subactionPath = h.path;
        sc.poseInActionSpace.orientation.w = 1;
        sc.action = I.aim;
        r = xrCreateActionSpace(session, &sc, &h.aimSpace);
        if (XR_FAILED(r)) {
            h.aimSpace = XR_NULL_HANDLE;
            return Fail("xrCreateActionSpace (aim)", r), false;
        }
        sc.action = I.grip;
        r = xrCreateActionSpace(session, &sc, &h.gripSpace);
        if (XR_FAILED(r)) {
            h.gripSpace = XR_NULL_HANDLE;
            return Fail("xrCreateActionSpace (grip)", r), false;
        }
    }
    return true;
}

} // namespace

namespace ctl {

void InitSession(XrInstance instance, XrSession session, bool async, bool eyeGaze, bool renderModels)
{
    ShutdownSession();
    I.instance = instance;
    I.session = session;
    const bool wantCtl = g_config.controllers && async, wantGaze = eyeGaze && async;
    if (!g_config.controllers) Log("controllers: off (controllers=0)");
    else if (!async) Log("controllers: off (they need asyncSubmit=1)");
    if (eyeGaze && !async) Log("eye gaze: off (it needs asyncSubmit=1); eye-tracked foveation uses fixed foveation");
    if (!wantCtl && !wantGaze) return;

    // one action set for everything (controllers, eye gaze), attached once per session
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    strcpy(si.actionSetName, "fs25vr");
    strcpy(si.localizedActionSetName, "FS25 VR");
    si.priority = 0;
    XrResult r = xrCreateActionSet(instance, &si, &I.set);
    if (XR_FAILED(r)) {
        I.set = XR_NULL_HANDLE;
        if (wantGaze) GazeFail("xrCreateActionSet", r);
        if (wantCtl) Fail("xrCreateActionSet", r);
        return;
    }
    XrPath hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
    int ok = 0;
    const bool ctlOk = wantCtl && CreateControllerActions(hands, ok);
    const bool gazeOk = wantGaze && CreateGazeAction();
    if (!ctlOk && !gazeOk) return;

    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &I.set;
    r = xrAttachSessionActionSets(session, &ai);
    if (XR_FAILED(r)) {
        if (gazeOk) GazeFail("xrAttachSessionActionSets", r);
        if (ctlOk) Fail("xrAttachSessionActionSets", r);
        return;
    }

    if (gazeOk) {
        XrActionSpaceCreateInfo sc{XR_TYPE_ACTION_SPACE_CREATE_INFO};
        sc.action = I.gaze;
        sc.poseInActionSpace.orientation.w = 1;
        r = xrCreateActionSpace(session, &sc, &I.gazeSpace);
        if (XR_FAILED(r)) {
            I.gazeSpace = XR_NULL_HANDLE;
            GazeFail("xrCreateActionSpace (eye gaze)", r);
        } else {
            I.gazeOn = true;
            Log("eye gaze: action attached (/user/eyes_ext/input/gaze_ext/pose)");
        }
    }
    if (ctlOk && CreateHandSpaces(session)) {
        I.enabled = true;
        Log("controllers: action set 'fs25vr' created and attached (aim, grip, select, squeeze, thumbstick, menu; "
            "bindings for %d of 5 controller types); drawn: %s",
            ok, g_config.showControllers ? "yes" : "no (showControllers=0)");
        // the runtime's controller models (#40), drawn in place of the built-in mesh once loaded
        if (g_config.showControllers) rm::InitSession(instance, session, renderModels, hands);
    }
}

void CancelInput()
{
    ReleaseButtons();
    EndGrab();
    for (Hand& h : I.hand) h.selectLock = h.squeezeLock = h.menuLock = true;  // (a release must be seen first)
    // (the buttons' held states stay: one still held when frames resume is not a new press)
    for (Hand& h : I.hand) h.aimValid = h.gripValid = false;
}

void ShutdownSession()
{
    rm::ShutdownSession();  // (its loaders use the session: stopped first)
    CancelInput();
    DestroyChain();
    // a loader stuck in the runtime (rm::LoaderStuck): the session's objects are leaked, not destroyed
    const bool destroy = !rm::LoaderStuck();
    for (Hand& h : I.hand) {
        if (h.aimSpace && destroy) xrDestroySpace(h.aimSpace);
        if (h.gripSpace && destroy) xrDestroySpace(h.gripSpace);
    }
    if (I.gazeSpace && destroy) xrDestroySpace(I.gazeSpace);
    if (I.set && destroy) xrDestroyActionSet(I.set);  // its actions with it
    I = Input{};
    SetGaze(false);
}

void ReleaseGpu()
{
    DestroyChain();
    DropGpuObjects();
    rm::ReleaseGpu();
    G = Gpu{};
}

void OnProfileChanged(XrSession session)
{
    if (!I.enabled || session != I.session) return;
    rm::Refresh();  // (the interaction render models follow the devices in use)
    for (int h = 0; h < 2; h++) {
        XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
        XrResult r = xrGetCurrentInteractionProfile(session, I.hand[h].path, &st);
        char name[XR_MAX_PATH_LENGTH] = "none";
        uint32_t n = 0;
        if (XR_SUCCEEDED(r) && st.interactionProfile != XR_NULL_PATH)
            xrPathToString(I.instance, st.interactionProfile, sizeof(name), &n, name);
        // (a failed query: assume connected, as before, rather than hide a working controller)
        I.hand[h].connected = XR_FAILED(r) || st.interactionProfile != XR_NULL_PATH;
        Log("controllers: %s hand interaction profile: %s", h ? "right" : "left", XR_SUCCEEDED(r) ? name : "(query failed)");
    }
}

// (only with room for the eyes, the HUD's centre panel and a part panel besides; OpenXR
// guarantees 16 layers). pointerLayer=1: a quad per eye, so two (one, a projection layer, if only
// that fits).
static int g_reserved = 0;  // what LayersReserved last said: the quad branch of Render only runs when it was 2
int LayersReserved(uint32_t maxLayers)
{
    if (!g_config.controllers || !g_config.showControllers || maxLayers < 4) return g_reserved = 0;
    return g_reserved = (g_config.pointerLayer == 1 && maxLayers >= 5 ? 2 : 1);
}

void Sync(XrSession session, XrSpace local, XrSpace view, XrTime t)
{
#ifndef NDEBUG
    g_owner = GetCurrentThreadId();
#endif
    I.headValid = view && LocateValid(view, local, t, I.head);
    if ((!I.enabled && !I.gazeOn) || session != I.session) return;
    XrActiveActionSet as{I.set, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &as;
    XrResult r = xrSyncActions(session, &si);
    if (XR_FAILED(r)) {
        if (I.gazeOn) GazeFail("xrSyncActions", r);
        if (I.enabled) Fail("xrSyncActions", r);
        return;
    }
    // eye gaze (head axes): only a tracked orientation counts (an untracked one is a guess)
    if (I.gazeOn) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = I.gaze;
        XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
        r = xrGetActionStatePose(session, &gi, &ps);
        if (XR_FAILED(r)) {
            GazeFail("xrGetActionStatePose (eye gaze)", r);
        } else {
            XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
            const XrSpaceLocationFlags need = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
            if (ps.isActive && view && XR_SUCCEEDED(xrLocateSpace(I.gazeSpace, view, t, &loc)) &&
                (loc.locationFlags & need) == need) {
                const XrQuaternionf& q = loc.pose.orientation;  // its -z axis
                const float dir[3] = {-2 * (q.x * q.z + q.w * q.y), -2 * (q.y * q.z - q.w * q.x),
                                      -(1 - 2 * (q.x * q.x + q.y * q.y))};
                SetGaze(true, dir);
            } else {
                SetGaze(false);
            }
        }
    }
    if (!I.enabled) return;
    // (XR_SESSION_NOT_FOCUSED: every action is inactive, read as released / not tracked)
    // a hand with no controller bound yet: ask again about once a second, in case no profile-changed
    // event came for a controller that was already on (cheap; the event sets it otherwise)
    static uint32_t profilePoll = 0;
    if (++profilePoll % 90 == 0) {
        for (Hand& h : I.hand) {
            if (h.connected) continue;
            XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
            if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(session, h.path, &st)) &&
                st.interactionProfile != XR_NULL_PATH)
                h.connected = true;
        }
    }
    for (Hand& h : I.hand) {
        XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
        gi.subactionPath = h.path;
        auto boolean = [&](XrAction a, bool& held, bool& down, bool& lock) {
            gi.action = a;
            XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
            XrResult br = xrGetActionStateBoolean(session, &gi, &st);
            if (XR_FAILED(br)) {
                Fail("xrGetActionStateBoolean", br);
                return false;
            }
            const bool now = st.isActive && st.currentState;
            if (!st.isActive) lock = true;  // (no focus, dashboard...)
            else if (!now) lock = false;
            down = now && !held && !lock;
            held = now;
            return true;
        };
        if (!boolean(I.select, h.select, h.selectDown, h.selectLock) ||
            !boolean(I.squeeze, h.squeeze, h.squeezeDown, h.squeezeLock) || !boolean(I.menu, h.menu, h.menuDown, h.menuLock))
            return;
        gi.action = I.stick;
        XrActionStateVector2f sv{XR_TYPE_ACTION_STATE_VECTOR2F};
        r = xrGetActionStateVector2f(session, &gi, &sv);
        if (XR_FAILED(r)) return Fail("xrGetActionStateVector2f", r);
        h.stick = sv.isActive ? sv.currentState : XrVector2f{0, 0};
        XrActionStatePose ps{XR_TYPE_ACTION_STATE_POSE};
        gi.action = I.aim;
        r = xrGetActionStatePose(session, &gi, &ps);
        if (XR_FAILED(r)) return Fail("xrGetActionStatePose", r);
        h.aimValid = ps.isActive && h.connected && LocateValid(h.aimSpace, local, t, h.aim, true);
        ps = {XR_TYPE_ACTION_STATE_POSE};
        gi.action = I.grip;
        r = xrGetActionStatePose(session, &gi, &ps);
        if (XR_FAILED(r)) return Fail("xrGetActionStatePose", r);
        h.gripValid = ps.isActive && h.connected && LocateValid(h.gripSpace, local, t, h.grip, true);
    }
    // the eyes, for the pointer layer
    I.viewsValid = false;
    if (g_config.showControllers) {
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = t;
        li.space = local;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 0;
        I.views[0] = I.views[1] = {XR_TYPE_VIEW};
        if (XR_SUCCEEDED(xrLocateViews(session, &li, &vs, 2, &n, I.views)) && n == 2 &&
            (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) && (vs.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT))
            I.viewsValid = true;
        rm::Sync(local, t);  // the runtime's controller models: enumerated, located, posed
    }
}

bool Gaze(float dir[3])
{
    std::lock_guard<std::mutex> lock(g_gazeMtx);
    if (!g_gazeValid || GetTickCount64() - g_gazeTick > 100) return false;
    memcpy(dir, g_gazeDir, sizeof(g_gazeDir));
    return true;
}

bool HeadPose(XrPosef& out)
{
    if (!I.headValid) return false;
    out = I.head;
    return true;
}

void BeginPanels()
{
    I.panels.clear();
    I.hud = false;
}

void AddPanel(const Panel& p)
{
    if (I.enabled) I.panels.push_back(p);
}

void SetHudFrame(bool hud, const XrPosef& base, float pivotHeight)
{
    I.hud = hud;
    I.hudBase = base;
    I.hudPivot = pivotHeight;
}

void Interact(float dt)
{
#ifndef NDEBUG
    assert(g_owner == GetCurrentThreadId());  // see the threading rule in controllers.h
#endif
    g_tick = GetTickCount64();
    if (g_forceRelease.exchange(false)) I.leftHand = I.rightHand = -1;  // (the watchdog let them go)
    if (!I.enabled) return;
    for (int h = 0; h < 2; h++) {
        Hand& hd = I.hand[h];
        hd.hit = -1;
        hd.endHit = false;
        if (!hd.aimValid) continue;
        const XrVector3f o = hd.aim.position, d = AimDir(hd);
        float t = 0;
        hd.hit = HitPanels(o, d, t, hd.fx, hd.fy);
        hd.hitPoint = Add(o, Mul(d, hd.hit >= 0 ? t : 1.5f));
        hd.end = hd.hitPoint;
        hd.endHit = hd.hit >= 0;
        if (hd.selectDown) I.active = h;  // the trigger picks the hand that drives the cursor
    }

    UpdateGrab(dt);

    // Who has the cursor: any cursor movement that is not ours (the mouse, or the game warping it)
    // gives it to the mouse. The controller takes it again only once the mouse has been still for a
    // second and the controller then turns 5 degrees from where it pointed, or at once when its
    // trigger is pressed.
    Hand& a = I.hand[I.active];
    POINT cur;
    const ULONGLONG now = GetTickCount64();
    if (GetCursorPos(&cur)) {
        const POINT expect = I.weSet ? I.lastSet : I.lastSeen;
        // (we put it on exact pixels inside the client area: any other spot is not ours)
        const unsigned warps = GameCursorWarps();
        const bool warped = warps != I.warps;  // the game itself called SetCursorPos since last frame
        I.warps = warps;
        if (I.seen && warped && (labs(cur.x - expect.x) > 1 || labs(cur.y - expect.y) > 1)) {
            // the game moved the cursor (not the mouse): keep the pointer, put the cursor back next frame
            I.weSet = false;
            I.lastFx = I.lastFy = -1;
            if (g_config.debugLog) Log("controllers: the game moved the cursor (SetCursorPos)");
        } else if (I.seen && (labs(cur.x - expect.x) > 1 || labs(cur.y - expect.y) > 1)) {
            if (I.owned && g_config.debugLog) Log("controllers: the mouse moved the cursor, pointer paused");
            I.owned = false;
            g_pointerUntil = 0;  // the mouse cursor shows again at once
            I.weSet = false;
            I.haveRef = false;
            I.mouseTime = now;
        }
        I.lastSeen = cur;
        I.seen = true;
    }
    if (!I.owned && a.aimValid) {
        const XrVector3f d = AimDir(a);
        if (!I.haveRef || now - I.mouseTime < 1000) {
            I.ref = d;  // (while the mouse is in use: from where the controller points now)
            I.haveRef = true;
        }
        if (a.selectDown || Dot(d, I.ref) < cosf(5.0f * kDeg)) {
            I.owned = true;
            I.lastFx = I.lastFy = -1;
            if (g_config.debugLog) Log("controllers: %s hand has the cursor", I.active ? "right" : "left");
        }
    }

    const bool usable = PointerUsable(true);
    // the cursor follows the ray on a panel (not while a hand holds a HUD part)
    const bool point = I.owned && usable && a.aimValid && a.hit >= 0 && I.grabHand < 0;
    bool there = false;  // the cursor is at the ray's spot
    if (point) {
        there = fabsf(a.fx - I.lastFx) <= 1e-5f && fabsf(a.fy - I.lastFy) <= 1e-5f && I.weSet;
        POINT s;
        if (!there && PointerMove(a.fx, a.fy, s)) {
            I.lastSet = s;
            I.weSet = true;
            I.lastFx = a.fx, I.lastFy = a.fy;
            there = true;
        }
        // hold a few frames, so the mouse cursor does not flicker at panel edges (only if the disc can show)
        if (there && I.viewsValid) g_pointerUntil = now + 150;
    }
    // trigger: left button; squeeze on the menu screen: right button (on a HUD panel it moves it).
    // Only with the cursor at the ray's spot; a button is let go when its hand lets go, loses
    // tracking, the game window loses focus, or the mouse takes the cursor.
    if (there && a.selectDown && I.leftHand < 0 && PointerButton(0, true)) I.leftHand = I.active;
    if (there && a.squeezeDown && I.rightHand < 0 && I.panels[a.hit].part < 0 && PointerButton(1, true))
        I.rightHand = I.active;
    const bool focused = PointerUsable(false);
    if (I.leftHand >= 0) {
        const Hand& hd = I.hand[I.leftHand];
        if ((!hd.select || !hd.aimValid || !focused || !I.owned) && PointerButton(0, false)) I.leftHand = -1;
    }
    if (I.rightHand >= 0) {
        const Hand& hd = I.hand[I.rightHand];
        if ((!hd.squeeze || !hd.aimValid || !focused || !I.owned) && PointerButton(1, false)) I.rightHand = -1;
    }
    // menu button: Esc (back in menus, the pause menu in the game)
    for (const Hand& hd : I.hand)
        if (hd.menuDown && PointerUsable(false)) PointerKey(0x01);
    g_buttons = (I.leftHand >= 0 ? 1u : 0u) | (I.rightHand >= 0 ? 2u : 0u);
}

bool PointerActive()
{
    return g_config.controllers && g_config.showControllers && GetTickCount64() < g_pointerUntil.load();
}

void Watchdog()
{
    unsigned m = g_buttons;
    if (!m || GetTickCount64() - g_tick < 500) return;
    if (!g_buttons.compare_exchange_strong(m, 0u)) return;
    unsigned failed = 0;
    if ((m & 1) && !PointerButton(0, false)) failed |= 1;
    if ((m & 2) && !PointerButton(1, false)) failed |= 2;
    if (failed) g_buttons |= failed;  // (tried again at the next Present)
    m &= ~failed;
    if (!m) return;
    g_forceRelease = true;
    Log("controllers: the headset frame loop stopped for 0.5 s with a mouse button held: let go");
}

void Acquire(ID3D12Device* device, XrSession session, DXGI_FORMAT format, uint32_t recW, uint32_t recH)
{
    G.acquired = false;
    if (!AnythingToDraw() || session != I.session || !device || !InitGpu(device, format) ||
        !EnsureChain(session, format, recW, recH))
        return;
    if (!G.waitPending) {
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(xrAcquireSwapchainImage(G.chain, &ai, &G.index))) return;
        G.waitPending = true;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 2000000;  // 2 ms: never worth delaying the eyes for (tried again next frame)
    XrResult r = xrWaitSwapchainImage(G.chain, &wi);
    if (XR_FAILED(r) || r == XR_TIMEOUT_EXPIRED) return;
    G.waitPending = false;
    G.acquired = G.index < G.images.size();
}

uint32_t Render(ID3D12CommandQueue* queue, XrSpace local, XrCompositionLayerBaseHeader** out, uint32_t room)
{
#ifndef NDEBUG
    assert(g_owner == GetCurrentThreadId());
#endif
    if (!G.acquired || !queue || !out || room == 0 || !AnythingToDraw()) return 0;
    const int a = G.allocIndex;
    if (G.fence->GetCompletedValue() < G.allocFence[a]) return 0;  // (normally long done)
    G.allocIndex = (a + 1) % 3;
    // the runtime's controller models: any upload is submitted ahead of this frame's drawing
    const bool models = rm::Prepare(G.device, queue, G.format);
    if (FAILED(G.alloc[a]->Reset()) || FAILED(G.list->Reset(G.alloc[a], G.pso))) return 0;
    ID3D12GraphicsCommandList* cl = G.list;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = G.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += (SIZE_T)G.index * G.rtvInc;
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = G.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    const float clear[4] = {0, 0, 0, 0};
    cl->ClearRenderTargetView(rtv, clear, 0, nullptr);
    cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    cl->SetGraphicsRootSignature(G.root);
    constexpr float kNear = 0.02f;
    const XrVector3f eyeMid = Mul(Add(I.views[0].pose.position, I.views[1].pose.position), 0.5f);  // one light for both eyes
    for (int e = 0; e < 2; e++) {
        D3D12_VIEWPORT vp = {(float)(e * G.w), 0, (float)G.w, (float)G.h, 0, 1};
        D3D12_RECT sc = {(LONG)(e * G.w), 0, (LONG)((e + 1) * G.w), (LONG)G.h};
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        const XrPosef inv = PoseInverse(I.views[e].pose);
        const XrFovf& f = I.views[e].fov;
        const float L = tanf(f.angleLeft), R = tanf(f.angleRight), U = tanf(f.angleUp), D = tanf(f.angleDown);
        const float px = (R - L) / (float)G.w;  // tangent per pixel
        auto clip = [&](XrVector3f v, float* o) {
            o[0] = (2 * v.x + (R + L) * v.z) / (R - L);
            o[1] = (2 * v.y + (U + D) * v.z) / (U - D);
            o[2] = -v.z - kNear;
            o[3] = -v.z;
        };
        auto draw = [&](const XrVector3f c[4], const float col[4], float kind, float fade) {
            DrawConsts k{};
            for (int i = 0; i < 4; i++) clip(c[i], k.p[i]);
            std::copy(col, col + 4, k.col);
            k.prm[0] = kind;
            k.prm[1] = fade;
            cl->SetGraphicsRoot32BitConstants(0, kConsts, &k, 0);
            cl->DrawInstanced(4, 1, 0, 0);
        };
        // a bar from a to b (local space), at least ~1.5 px wide
        auto bar = [&](XrVector3f a0, XrVector3f b0, float width, const float col[4], float fade) {
            const XrVector3f va = PoseApply(inv, a0), vb = PoseApply(inv, b0);
            if (va.z > -kNear && vb.z > -kNear) return;
            XrVector3f side = Cross(Sub(vb, va), Mul(Add(va, vb), 0.5f));
            const float sl = Len(side);
            if (sl < 1e-9f) return;
            side = Mul(side, 1.0f / sl);
            const float wa = std::max(width, -va.z * px * 1.5f) * 0.5f, wb = std::max(width, -vb.z * px * 1.5f) * 0.5f;
            const XrVector3f c[4] = {Sub(va, Mul(side, wa)), Add(va, Mul(side, wa)), Sub(vb, Mul(side, wb)),
                                     Add(vb, Mul(side, wb))};
            draw(c, col, 0, fade);
        };
        // a disc facing the eye (kind 1: plain, 2: the cursor), at least minPx pixels in radius
        auto dot = [&](XrVector3f p0, float radius, float minPx, const float col[4], float kind) {
            const XrVector3f v = PoseApply(inv, p0);
            if (v.z > -kNear) return;
            const float r = std::max(radius, -v.z * px * minPx);
            const XrVector3f c[4] = {{v.x - r, v.y + r, v.z}, {v.x + r, v.y + r, v.z}, {v.x - r, v.y - r, v.z},
                                     {v.x + r, v.y - r, v.z}};
            draw(c, col, kind, 0);
        };
        // the controllers first (depth tested against each other), lit from above and the eye's side
        if (G.meshCount) {
            cl->SetPipelineState(G.meshPso);
            cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            cl->IASetVertexBuffers(0, 1, &G.meshView);
            for (int h = 0; h < 2; h++) {
                const Hand& hd = I.hand[h];
                if (!hd.gripValid || (models && rm::HandHasModel(h))) continue;
                const XrQuaternionf q = QMul(inv.orientation, hd.grip.orientation);
                const XrVector3f t = PoseApply(inv, hd.grip.position);
                if (t.z > 0.2f) continue;  // well behind the eye
                const XrVector3f ax = QRot(q, {1, 0, 0}), ay = QRot(q, {0, 1, 0}), az = QRot(q, {0, 0, 1});
                MeshConsts k{};
                const float rows[3][4] = {{ax.x, ay.x, az.x, t.x}, {ax.y, ay.y, az.y, t.y}, {ax.z, ay.z, az.z, t.z}};
                std::copy(&rows[0][0], &rows[0][0] + 12, &k.row[0][0]);
                k.proj[0] = 2 / (R - L), k.proj[1] = (R + L) / (R - L), k.proj[2] = 2 / (U - D), k.proj[3] = (U + D) / (U - D);
                k.tint[0] = k.tint[1] = k.tint[2] = k.tint[3] = 1;
                XrVector3f toEye = Sub(eyeMid, hd.grip.position);
                const float te = Len(toEye);
                toEye = te > 1e-4f ? Mul(toEye, 1.0f / te) : XrVector3f{0, 0, 1};
                XrVector3f l = Add(XrVector3f{0, 0.75f, 0}, Mul(toEye, 0.65f));
                l = QRot(inv.orientation, Mul(l, 1.0f / std::max(Len(l), 1e-4f)));
                k.light[0] = l.x, k.light[1] = l.y, k.light[2] = l.z, k.light[3] = kNear;
                cl->SetGraphicsRoot32BitConstants(0, kConsts, &k, 0);
                cl->DrawInstanced(G.meshCount, 1, 0, 0);
            }
        }
        if (models) {
            const float proj[4] = {2 / (R - L), (R + L) / (R - L), 2 / (U - D), (U + D) / (U - D)};
            const bool handOk[2] = {I.hand[0].gripValid, I.hand[1].gripValid};
            rm::Draw(cl, inv, proj, eyeMid, kNear, handOk);
            cl->SetGraphicsRootSignature(G.root);  // (the rays' again)
        }
        // then the rays and cursors over them. The ray ends at the hit (nothing beyond it), the
        // cursor sits on that point.
        cl->SetPipelineState(G.rayPso);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        for (int h = 0; h < 2; h++) {
            const Hand& hd = I.hand[h];
            const bool active = h == I.active || I.grabHand == h;
            if (!hd.aimValid) continue;
            const float ray[4] = {0.35f, 0.78f, 1.0f, active ? 0.85f : 0.35f};
            bar(hd.aim.position, hd.end, 0.003f, ray, hd.endHit ? 0.0f : 1.0f);
            if (hd.endHit) {
                const float spot[4] = {1.0f, 1.0f, 1.0f, active ? 1.0f : 0.55f};
                dot(hd.end, 0.007f, 4.0f, spot, 2);
            }
        }
    }
    if (FAILED(cl->Close())) return 0;
    ID3D12CommandList* lists[] = {cl};
    queue->ExecuteCommandLists(1, lists);
    G.allocFence[a] = ++G.fenceValue;
    queue->Signal(G.fence, G.allocFence[a]);

    if (g_config.pointerLayer == 1 && g_reserved == 2 && room >= 2) {
        // one quad per eye, seen only by that eye: the plane 1 m ahead of the eye that its fov
        // spans, so the quad shows exactly what a projection view with that pose and fov would
        for (int e = 0; e < 2; e++) {
            const XrFovf& f = I.views[e].fov;
            const float L = tanf(f.angleLeft), R = tanf(f.angleRight), U = tanf(f.angleUp), D = tanf(f.angleDown);
            const XrPosef& ep = I.views[e].pose;
            XrCompositionLayerQuad& q = G.quad[e];
            q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            q.space = local;
            q.eyeVisibility = e == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
            q.subImage.swapchain = G.chain;
            q.subImage.imageRect = {{(int32_t)(e * G.w), 0}, {(int32_t)G.w, (int32_t)G.h}};
            q.pose.orientation = ep.orientation;
            q.pose.position = PoseApply(ep, {(L + R) * 0.5f, (U + D) * 0.5f, -1.0f});
            q.size = {R - L, U - D};
            out[e] = (XrCompositionLayerBaseHeader*)&q;
        }
        return 2;
    }
    for (int e = 0; e < 2; e++) {
        G.pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        G.pv[e].pose = I.views[e].pose;
        G.pv[e].fov = I.views[e].fov;
        G.pv[e].subImage.swapchain = G.chain;
        G.pv[e].subImage.imageRect = {{(int32_t)(e * G.w), 0}, {(int32_t)G.w, (int32_t)G.h}};
    }
    G.layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    G.layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    G.layer.space = local;
    G.layer.viewCount = 2;
    G.layer.views = G.pv;
    out[0] = (XrCompositionLayerBaseHeader*)&G.layer;
    return 1;
}

void Release()
{
    if (!G.acquired) return;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(G.chain, &ri);
    G.acquired = false;
}

} // namespace ctl
