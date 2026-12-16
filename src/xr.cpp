// OpenXR compositor for FS25.
//
// Stereo scheme: alternate-eye rendering with true per-eye geometry. Every game frame the Lua
// mod asks GetView() for the eye to draw; it places the game camera at that eye's predicted pose
// with that eye's asymmetric frustum. When the frame is presented we copy the backbuffer into that
// eye's OpenXR swapchain and submit a projection layer holding the newest image of each eye, each
// tagged with the exact pose it was rendered from, so the runtime reprojects both correctly.
// Frames rendered without a VR view (menus, loading screens) are shown on a flat quad instead.

#include "xr.h"
#include "blit.h"
#include "config.h"
#include "controllers.h"
#include "depth.h"
#include "mvec.h"
#include "warp.h"
#include "display.h"
#include "foveation.h"
#include "log.h"
#include "profile.h"
#include "rendermodels.h"
#include "shot.h"
#include "window.h"

#include <dxgi1_4.h>
#include <tlhelp32.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int kRing = 16;
// Game-thread command allocators in flight: three frames of five copies (two-plane frames copy each
// eye half separately, the HUD, and each eye's depth), so reusing one never waits for the GPU to
// finish the previous frame.
constexpr int kAllocs = 15;
// Largest presentLag: a frame record (ring slot target % kRing) must survive from GetView until its
// Present, with room for the frames in between.
constexpr int kMaxLag = kRing / 2;

// The HUD parts on their own panels in an overlay image (CaptureHud): each one's part id (its
// placement) and rectangle, x0, y0, x1, y1 as fractions of the image, origin top left. split: the
// HUD swapchain holds the image twice, one below the other: as it is (the parts' panels show their
// rectangles of it), and with these rectangles cut out (the centre panel shows all of that one).
// Not split: once, on one panel.
constexpr int kMaxHudParts = kHudMaskSlots;
struct HudRects {
    int   n = 0;
    bool  split = false;
    int   id[kMaxHudParts] = {};
    float r[kMaxHudParts][4] = {};
};

// A HUD part (vr::HudPartId; [0] is the centre panel): its placement, and what CaptureHud keeps of
// the rectangles the Lua mod reports for it (fractions, origin top left: x0, y0, x1, y1).
struct HudPart {
    std::string key;
    float    yaw = 0, pitch = 0, scale = 1;
    uint64_t rawFrame = ~0ull;  // the frame (presentCount) 'raw' was reported in
    float    raw[4] = {};
    bool     shown = false;     // has a panel: 'rect', grown at once, shrunk to 'acc' once per window
    bool     tooLarge = false;  // on the centre panel for its size (until it is under kHudLeaveArea)
    LARGE_INTEGER tooLargeLogged{};
    bool     groupLarge = false; // its merged group was left on the centre panel for its size (kHudLeaveArea to leave)
    float    rect[4] = {};
    bool     accValid = false;  // the union of the reports since accStart
    float    acc[4] = {};
    LARGE_INTEGER lastSeen{}, accStart{};
};

struct FrameRecord {
    uint64_t frame = ~0ull;
    int      eye = 0;
    XrPosef  pose{};   // raw LOCAL-space pose the image is rendered from
    XrFovf   fov{};    // frustum actually rendered (may be wider than the eye's)
    float    yaw = 0;  // game heading of the camera anchor the image was rendered with (radians)
    bool     hasYaw = false;
    uint32_t turnGen = 0;  // turn history it belongs to (see State::turnGen)
    // Two-plane frame: both eyes in this one image. 'pose' is then the head pose the camera is placed
    // at; the eyes' raw LOCAL poses and rendered frusta are here (from one xrLocateViews).
    bool     both = false;
    bool     committed = false;  // the mod placed the camera for it (CommitView)
    bool     latched = false;    // the engine renders it with two planes (BeginStereoFrame)
    bool     rejected = false;   // a render of it was mono after all: never shown as a pair
    // Alternating eyes: decided when GetView handed it out (a live syncPhase change must not move an
    // already rendered frame to the other half of its pair), and the live view settings it used.
    bool     second = false;     // second frame of its pair
    uint32_t liveGen = 0;        // S.liveGen at GetView
    XrPosef  eyePose[2]{};
    XrFovf   eyeFov[2]{};
    StereoFrame planes{};        // what the display planes were given (backbuffer rectangles)
    EyeView  headView{};         // what GetView handed out for it
    int64_t  slot = -1;          // frame lock: headset frame the game frame placing its camera started at
    int64_t  target = -1;        // frame lock: headset frame its display time was predicted for
    XrTime   displayTime = 0;    // two-plane frame: the display time its views were located for
    XrPosef  recenter{};         // two-plane frame: S.recenter when its camera was placed (GetHeadView)
    LARGE_INTEGER placed{};      // two-plane frame: when its camera was placed (GetHeadView; spacewarp's frame interval)
    ID3D12Resource* hud = nullptr;  // two-plane frame: the engine's UI overlay, not composited into the eyes (CaptureHud)
    HudRects hudRects{};            // where the HUD elements are in that overlay (SetHudElementRect)
};

// Async mode: a stereo pair published to the compositor, one per staging set (the staging textures
// both its eye images are in). The game invalidates a set before it draws into it again, so the
// compositor can hold a pair back (frame lock) without ever copying a half-overwritten one.
struct Published {
    bool     valid = false;
    uint64_t seq = 0;            // publication order (S.pubSeq)
    int64_t  slot = -1;          // frame lock: headset frame its game frame started at (-1: not paced)
    int64_t  target = -1;        // frame lock: headset frame it is shown at (its camera was predicted for)
    int64_t  firstDone = -1;     // frame lock: first headset frame that found its GPU work complete
    XrPosef  pose[2]{};
    XrFovf   fov[2]{};
    float    yaw[2]{};
    bool     hasYaw[2]{};
    uint32_t gen[2]{};
    bool     hud = false;        // its HUD is not in the eye images (shown on the HUD layer)
    // submitDepth: both eyes' depth is in the depth chains' staging textures of this set
    bool     depth = false;
    float    depthNear[2]{}, depthFar[2]{};  // XrCompositionLayerDepthInfoKHR nearZ / farZ (metres)
    XrRect2Di depthRect[2]{};
    // spacewarp=2 (warp.h): its motion field is in the warp's textures of this set (game-queue fence
    // value 'warpWritten'), it was rendered for 'displayTime', 'dtGame' (s) after the previous frame.
    // plain: submitted like a warped pair (plain render pose, no depth), also when not warped itself
    // shortly after warped ones (no switching of pose and depth for a single pair that is not)
    bool     warp = false;
    bool     plain = false;
    XrTime   displayTime = 0;
    float    dtGame = 0;
    UINT64   warpWritten = 0;
    // spacewarpInterp (PlanInterp): headset frames from the previous game frame's slot to its own and
    // between game frames then (0: not paced), what it was shown late by (ns, not paced; -1: not shown yet),
    // and why it has no motion field
    int      slotSpan = 0, slotN = 0;
    double   showLag = -1;
    const char* noField = nullptr;
    // for the screenshot key's warp dump (shot.h): its game frame, the interval as measured, the tangents
    uint64_t frame = 0;
    double   dtRaw = 0;
    float    tan[2][4]{};
};
constexpr int kMaxAge = 64;   // frame lock: largest image age tracked (headset frames)
// Staging sets per eye chain (async mode): the compositor can hold a pair back while the game draws
// the next two, so a pair may wait up to three game frames (a slow frame is shown late, not dropped).
constexpr int kLockSets = 3;
// spacewarpInterp needs the pair before the shown one too, for N - 2 more headset frames after the next
// pair is due: a set is last read D + 2N - 2 headset frames after its game frame started (a game frame every
// N, shown D after its start) and drawn over K N after it at the earliest, so K = 4 sets do for D <= 2N + 1
// (docs/spacewarp.md). Past that the game draws over the older pair and the newer is shown plain.
constexpr int kSets = 4;      // (S.sets of them are in use)
constexpr UINT kHudRtv = 24 + 2 * kSets + 1;  // RTV heap: 3 x 8 images, the eyes' staging textures, the menu's, then the HUD's
static_assert(warp::kSets == kSets, "warp.h keeps a motion field per staging set");

// Turning by mouse, stick or vehicle (the camera anchor's heading in the game world) is invisible
// to the OpenXR compositor, which only re-aligns images for head motion. Each eye image changes
// at half the game's frame rate, so such turns would advance in visible steps. Instead, every
// headset frame submits each image with its render pose rotated by the heading change since it was
// rendered: the compositor then turns the image smoothly at the headset's rate, like head motion.
struct TurnSample { LARGE_INTEGER t; double yaw; };  // unwrapped heading (radians)

// spacewarp=2: the previous two-plane frame's cameras (the motion vectors' previous frame), against
// which the head's own motion is taken out of them
struct SwPrev {
    bool     valid = false;
    uint64_t frame = 0;
    XrPosef  pose[2]{};
    float    tan[2][4]{};
    XrTime   time = 0;
    XrPosef  recenter{};
    LARGE_INTEGER placed{};
    int64_t  slot = -1;
};
constexpr int kTurnSamples = 16;

// One calibration-marker sample per slot: placed-footprint offsets must be 512-byte aligned
// (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT).
constexpr UINT kReadbackSlot = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

struct Chain {
    XrSwapchain                              handle = XR_NULL_HANDLE;
    std::vector<ID3D12Resource*>             images;
    D3D12_CPU_DESCRIPTOR_HANDLE              rtvBase{};
    uint32_t                                 w = 0, h = 0;

    // Async mode: the game thread draws into a staging texture (never touching the OpenXR
    // swapchain); the compositor thread copies it into a swapchain image. Eye chains have S.sets, so
    // the game can draw the next stereo pairs while the compositor still holds an earlier one.
    ID3D12Resource*                          staging[kSets] = {};  // rest in RENDER_TARGET (S.sets)
    D3D12_CPU_DESCRIPTOR_HANDLE              stagingRtv[kSets]{};
    int                                      writeSet = 0;        // staging texture the game draws into
    // Async mode, per staging texture: S.fence value of the game-queue draw into it, and S.cFence
    // value of the last compositor copy out of it (the two queues GPU-wait on each other's values)
    UINT64                                   stagingWritten[kSets] = {};
    UINT64                                   stagingRead[kSets] = {};
    bool                                    staged = false;      // menu screen: new image not yet copied
    // Swapchain image checked out across calls: acquired but not yet waited on (the wait timed
    // out or failed: wait on the same image again, never release it or acquire another), or
    // waited on but not written (kept until written: releasing it would make the runtime show it)
    bool                                     waitPending = false;
    bool                                     held = false;
    uint32_t                                 pendingIndex = 0;
    // a depth chain (submitDepth): staging textures rest in COPY_SOURCE (no RTVs), images are
    // handed out in DEPTH_WRITE; 'format' is the swapchain's, 'stagingFormat' the staging textures'
    bool                                     isDepth = false;
    DXGI_FORMAT                              format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT                              stagingFormat = DXGI_FORMAT_UNKNOWN;
};

struct State {
    std::recursive_mutex mtx;
    std::mutex           chainMtx;  // swapchain acquire/release (game thread) vs xrEndFrame (compositor)
    uint64_t             chainGen = 0;  // bumped (under chainMtx) whenever swapchains are destroyed
    bool                 compUsingChains = false;  // compositor is between acquire and xrEndFrame
    UINT                 chainFailW = 0, chainFailH = 0, chainFailEyeW = 0;  // size whose swapchain build failed

    // compositor thread GPU objects (staging -> swapchain copies)
    ID3D12CommandAllocator*    cAlloc[3] = {};
    UINT64                     cAllocFence[3] = {};
    ID3D12GraphicsCommandList* cList = nullptr;
    ID3D12Fence*               cFence = nullptr;
    UINT64                     cFenceValue = 0;
    HANDLE                     cEvent = nullptr;
    int                        cIndex = 0;
    // Async mode: the compositor's own high-priority queue (the session is bound to it), so a
    // headset frame never waits behind the game's GPU backlog. Game-thread drain of that queue uses
    // its own fence: cFenceValue belongs to the compositor thread.
    ID3D12CommandQueue*        cQueue = nullptr;
    ID3D12Fence*               cIdleFence = nullptr;
    UINT64                     cIdleValue = 0;

    // compositor timing (seconds, summed over the stats window)
    double               cWait = 0, cBegin = 0, cAcquire = 0, cEnd = 0;
    uint64_t             cEyeImages = 0;
    uint64_t             compTotal = 0;
    FILE*                compCsv = nullptr;

    ID3D12Device*        device = nullptr;
    ID3D12CommandQueue*  queue = nullptr;

    XrInstance     instance = XR_NULL_HANDLE;
    XrVersion      apiVersion = 0;  // OpenXR core version the instance was created with
    bool           hasCylinder = false;  // XR_KHR_composition_layer_cylinder enabled (curvedPanels)
    bool           hasEyeGaze = false;   // XR_EXT_eye_gaze_interaction enabled (foveation=2 at start)
    bool           hasRenderModels = false;  // XR_EXT_render_model + XR_EXT_interaction_render_model enabled (controllerModel)
    bool           hasDepth = false;     // XR_KHR_composition_layer_depth enabled (submitDepth=1 at start)
    bool           hasViewsChange = false;  // XR_EXT_view_configuration_views_change enabled (its event: SteamVR's resolution changed)
    std::vector<int64_t> swapFormats;    // the session's swapchain formats
    const char*    gazeNote = nullptr;   // why eye-tracked foveation has no gaze (nullptr: it has)
    FovFrame       fovFrame;             // the frame CopyFrame just routed, for fov::OnPresent
    XrSystemId     system = XR_NULL_SYSTEM_ID;
    XrSession      session = XR_NULL_HANDLE;
    XrSpace        local = XR_NULL_HANDLE;
    XrSpace        view = XR_NULL_HANDLE;
    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    bool           running = false;
    bool           frameBegun = false;
    bool           shouldRender = false;
    XrTime         predictedTime = 0;
    XrDuration     predictedPeriod = 11111111;
    bool           fatal = false;
    uint64_t       nextInitAttempt = 0;
    // VR mode (#10): flat screen play without a session. vrWant: the mod's pending request (-1 none,
    // 0 flat, 1 VR; any thread), applied at the next Present (ApplyVrMode). vrOff: flat, no session
    // is created (startInVr=0 starts so). exitAt: when our xrRequestExitSession went out (0: none).
    std::atomic<int> vrWant{-1};
    std::atomic<bool> vrOff{false};  // atomic: the compositor reads it (no Interact while flat)
    bool           vrOffInit = false;
    LARGE_INTEGER  exitAt{};

    DXGI_FORMAT    chainFormat = DXGI_FORMAT_UNKNOWN;
    Chain          eyes[2];
    // submitDepth (async): each eye's depth swapchain, at the scene depth's own size (the DLSS input)
    Chain          depthChain[2];
    UINT           depthFailW = 0, depthFailH = 0;  // size whose depth swapchain build failed
    DXGI_FORMAT    depthFailFormat = DXGI_FORMAT_UNKNOWN;
    bool           depthValid = false;   // the depth chains hold the shown pair's depth (compositor)
    float          depthNear[2]{}, depthFar[2]{};
    XrRect2Di      depthRect[2]{};
    bool           depthSubmitLogged = false;
    // alternating eyes: the depth of the pair being drawn, per eye
    bool           pairDepth[2]{};
    float          pairDepthNear[2]{}, pairDepthFar[2]{};
    XrRect2Di      pairDepthRect[2]{};
    Chain          quad;
    // HUD layer (async two-plane mode): the engine's UI overlay on its own quad in front of the view
    Chain          hud;
    bool           hudValid = false;     // the HUD swapchain holds an image (compositor)
    bool           eyeHud = false;       // the shown pair's HUD is not in its eye images (compositor)
    // Our reference to the overlay texture last captured, and the game-queue fence of the last copy
    // out of it; replaced ones are kept until their copies have executed.
    ID3D12Resource* hudRef = nullptr;
    UINT64         hudRefFence = 0;
    std::vector<std::pair<ID3D12Resource*, UINT64>> hudRetired;
    UINT           hudWantW = 0, hudWantH = 0, hudWantCopies = 1;  // overlay size (and copies, split HUD) the HUD swapchain must have before a capture
    UINT           hudImageH = 0, hudCopies = 1;  // the HUD swapchain holds 'copies' overlay images of this height, one below the other
    // Two HUD staging textures: the game draws into one while the compositor can still copy the
    // newest completed one (a game queue running a frame behind never starves the HUD). Per texture:
    // the order it was drawn in (0: being drawn / empty); the compositor copies the newest completed.
    uint64_t       hudSeq[2] = {0, 0};
    uint64_t       hudSeqNext = 0;
    uint64_t       hudShownSeq = 0;
    std::vector<HudPart> hudParts;      // the HUD parts (index = id), main thread under the lock
    std::vector<HudLayoutEntry> hudLayout;  // the saved placements (every key ever placed, also of parts not seen this run)
    bool           hudLayoutLoaded = false;
    uint64_t       hudPartsFrame = ~0ull;  // the frame hudPartsNow was made for (CaptureHud)
    HudRects       hudPartsNow{};
    LARGE_INTEGER  hudPartsLogged{};
    HudRects       hudSetRects[2]{};    // the HUD parts of the image in each HUD staging texture
    HudRects       hudShownRects{};     // those of the HUD image the compositor shows
    uint32_t       maxLayers = 16;          // the runtime's maxLayerCount (OpenXR guarantees at least 16)
    bool           hudUnsupported = false;  // the overlay texture failed validation: HUD stays in the eyes
    // hudFollow=2 (compositor): the panel's heading around the recentred position, and whether it
    // is turning after the head (until it is nearly in front again)
    float          hudYaw = 0;
    bool           centreLogged = false;
    bool           hudYawSet = false;
    bool           hudTurning = false;
    UINT           hudFailW = 0, hudFailH = 0, hudFailMask = 0;  // size whose HUD swapchain build failed, and which copy counts (bit 1: one, bit 2: two) failed
    ID3D12DescriptorHeap* rtvHeap = nullptr;
    UINT           rtvInc = 0;

    bool           eyeValid[2] = {false, false};
    XrPosef        eyePose[2]{};
    XrFovf         eyeFov[2]{};
    bool           lastWasStereo = false;
    bool           showStereo = false;   // newest game frame was a 3D view (else flat menu screen)
    bool           quadValid = false;

    // Async mode hands eyes to the compositor in complete stereo pairs (the two frames between
    // which the simulation is frozen), so both eyes always change on the same headset refresh.
    // Latching each eye on its own lets one eye's updates land irregularly on the refreshes
    // whenever the game runs close to the headset's rate: that eye stutters while the other doesn't.
    int            pairMask = 0;         // eyes of the pair being drawn (bit per eye)
    uint32_t       pairLiveGen = 0;      // liveGen of the pair's first frame
    uint32_t       liveGen = 0;          // bumped by a live change of a view setting (ApplyLiveConfig)
    XrPosef        pairPose[2]{};
    XrFovf         pairFov[2]{};
    XrView         pairViews[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};  // the pair's view query
    XrTime         pairTime = 0;         // display time it was made for
    uint64_t       pairViewFrame = ~0ull;
    Published      pub[kSets];           // complete pairs waiting for the compositor, by staging set
    uint64_t       pubSeq = 0;           // pairs published so far
    uint64_t       shownSeq = 0;         // newest pair the compositor has taken (older ones are obsolete)

    // heading each submitted image was rendered with (see TurnSample)
    float          pairYaw[2]{}, eyeYaw[2]{};
    bool           pairHasYaw[2]{}, eyeHasYaw[2]{};
    uint32_t       pairGen[2]{}, eyeGen[2]{};

    // spacewarp=2 (warp.h): whether the shown pair is warped (submitted with its plain render pose,
    // without depth) and its staging set; why the newest pair is not warped (logged when it changes)
    // (eyeWarp: the shown pair is 'plain', Published)
    SwPrev         swPrev;
    bool           eyeWarp = false;
    int            swShownSet = -1;
    const char*    swWhy = "";
    const char*    swLastWhy = nullptr;
    int            swLogs = 0;
    bool           swCan = false;  // spacewarp=2 can warp in this session (InitSession: async, displayPlanes=4, dlssStereo 1/2)
    uint64_t       swPairs = 0, swPairsNo = 0, swFrames = 0, swRewarps = 0;
    // the game frame interval: smoothed (s); pairs still submitted plain after a warped one; the 10 s
    // line's sums (measured interval, display-time spacing), unwarped plain pairs, warps not possible
    double         swDtSmooth = 0;
    int            swPlainLeft = 0;
    bool           swWhyPassing = false;  // the newest pair's reason is a passing one (head jump, cut, interval)
    double         swDtSum = 0, swDispSum = 0;
    uint64_t       swDtN = 0, swPlainOnly = 0, swCannot = 0;
    // spacewarpInterp (PlanInterp): this session interpolates (else swCan extrapolates); staging sets in
    // use; the shown pair's own image is up (nothing more to draw from it), and why without interpolation
    // (null: its turn came); what unpaced pairs are shown late by (ns, smoothed); the 10 s line's headset
    // frames: interpolated, the real frame, held, plain with the last reason; the planned delays (ns)
    bool           interp = false;
    int            sets = kLockSets;
    bool           swFull = false;
    const char*    swPlainWhy = nullptr;
    double         swShowLag = 0;
    uint64_t       inInterp = 0, inReal = 0, inHeld = 0, inPlain = 0;
    const char*    inWhy = nullptr;
    double         inDelaySum = 0;

    // Frame lock (displayPlanes=4, see OnPostPresent): the game starts a frame just after every Nth
    // headset frame begins, and each pair is shown exactly D headset frames after its game frame
    // started, so every image has the same age and the predicted display time is the real one.
    int64_t        tick = -1;            // headset frames so far (skipped refreshes counted), compositor
    LARGE_INTEGER  tickQpc{};            // when the newest one's xrWaitFrame returned
    XrTime         tickPdt = 0;          // its predicted display time
    double         tickPeriod = 0;       // measured headset frame interval (ns, smoothed)
    int            periodOdd = 0;        // consecutive intervals far from it (a new rate after enough)
    bool           lockOn = false;       // the current game frame is paced
    int64_t        slot = -1;            // headset frame the current game frame started at
    int            slotN = 1;            // headset frames between game frames it was chosen with (the dashboard's cap included)
    int            lockN = 1;            // a game frame every N headset frames
    int            lockD = 2;            // image age: shown D headset frames after its frame started
    int64_t        winStart = -1;        // controller window (headset frames)
    int            winAge[kMaxAge + 1]{};  // pairs by the earliest age they could have been shown at
    int            winPairs = 0, winDropped = 0, winFrames = 0, winOverruns = 0;
    int            nDownStreak = 0, dDownStreak = 0;
    int64_t        nHold[7] = {-1, -1, -1, -1, -1, -1, -1};  // per N: no try of it before this headset frame
    double         nBackoff[7] = {30, 30, 30, 30, 30, 30, 30};  // per N: seconds to wait after its next failed try
    bool           probing = false;      // trying a faster N
    int            probeGood = 0;        // full windows the try has held
    bool           probeGrace = false;   // window right after N changed: not evidence (pairs from before it)
    uint64_t       statOnTime = 0, statLate = 0, statDropped = 0, statOverrun = 0, statLockFrames = 0;
    double         tLockSleep = 0;       // game thread time paced away (seconds, stats window)
    int            dashFps = 0;          // game frames capped to this while the SteamVR dashboard is open (0: not)
    // diagnostics (DiagUpdate, compositor thread): a summary of each dashboard open and of each
    // session's first 30 s, from running totals that are never reset
    LARGE_INTEGER  visibleAt{};          // the session went VISIBLE (event read)
    LARGE_INTEGER  dashEngagedAt{};      // DashboardFps last turned its cap on
    LARGE_INTEGER  sessionRunAt{};       // xrBeginSession succeeded (0: its period was summarised)
    LARGE_INTEGER  lastPostPresent{};    // game thread, after the game's last Present
    uint64_t       gameFramesTot = 0;    // game Presents
    double         cWaitTot = 0, cEndTot = 0;  // compositor xrWaitFrame / xrEndFrame seconds
    double         tHeldTot = 0;         // seconds the game thread was held (dashboardHold), finished holds
    LARGE_INTEGER  holdSince{};          // the hold in progress began (0: none)
    bool           schedLogPending = false;  // LogGpuScheduling at the session-start summary (outside the lock)
    bool           holdLogged = false;   // "held" logged for this open
    int            holdPass = 0;         // game frames still let through after a hold timed out
    // live heading reported by the mod every game frame, newest last
    TurnSample     turn[kTurnSamples]{};
    int            turnCount = 0;
    double         turnKey = 0;          // camera the samples belong to (a change resets them)
    double         turnLastRaw = 0;      // newest heading as reported (before unwrapping)
    uint32_t       turnGen = 1;          // bumped when the history restarts (new camera or a cut):
                                         // images from an older history are never turned
    double         statTurnMax = 0;      // largest correction applied in the stats window (radians)
    uint64_t       statTurnWarped = 0;   // headset frames submitted with the plain pose (spacewarp) in the window

    // async submission: a compositor thread owns the OpenXR frame loop
    bool           async = true;
    std::atomic<bool> compRun{false};
    bool           compAlive = false;
    std::condition_variable_any compStopped;  // notified (under mtx) when compAlive turns false
    uint64_t       compFrames = 0;

    uint64_t       presentCount = 0;
    FrameRecord    ring[kRing];
    EyeView        cached{};
    uint64_t       cachedFrame = ~0ull;

    // Latency calibration: the Lua mod stamps (frame & 3) into a corner pixel; we read it back to
    // learn how many Presents pass between a Lua camera update and the image that shows it.
    int            lag = 0;
    bool           calibrating = true;
    int            votes[4] = {};
    int            calibSamples = 0;
    int            calibRounds = 0;
    ID3D12Resource* readback = nullptr;
    struct Sample_t { uint64_t present; UINT64 fence; int slot; DXGI_FORMAT fmt; };
    Sample_t       samples[8];
    int            sampleCount = 0;
    int            nextSlot = 0;

    XrPosef        recenter{{0, 0, 0, 1}, {0, 0, 0}};
    bool           recenterPending = false;  // true: recentre to the head at the next frame (the runtime's centre is the identity)

    UINT           bbW = 0, bbH = 0;
    UINT           recW = 0, recH = 0;   // runtime's recommended per-eye resolution
    UINT           maxW = 0, maxH = 0;   // and its largest (0: not known)
    // The game window's VR size (window.h SetVrSize) from the recommended size and the eye's field of
    // view (the frustum the game renders, centred with symmetricFrustum, spans more than the eye's
    // own): recScale, known once a view was located (the same headset keeps it for the run).
    float          recScale[2] = {1, 1};
    bool           recScaleKnown = false;
    std::atomic<bool> viewsChanged{false};  // the runtime's views-changed event (compositor thread)
    ULONGLONG      viewsQueryAt = 0;     // GetTickCount64 of the last recommended size query
    UINT           vrSizeW = 0, vrSizeH = 0;   // the size published to the window
    bool           vrSizeExact = false;  // published with the located field of view (else an estimate)
    UINT           vrCandW = 0, vrCandH = 0;   // a changed size waiting to be stable (1 s)
    ULONGLONG      vrCandSince = 0;

    // Desktop mirror: alternate-eye frames would flicker between the eyes on the monitor, so the
    // last left-eye image is kept and copied back over right-eye frames before they are shown.
    ID3D12Resource* mirror = nullptr;
    bool           mirrorValid = false;

    // frame rate statistics
    uint64_t       statPresents = 0, statStereo = 0;
    uint64_t       statBoth = 0;          // stereo frames that held both eyes (two-plane mode)
    bool           curBoth = false;       // the frame being presented holds both eyes
    double         statWorstFrame = 0;    // longest frame-to-frame interval in the window (seconds)
    LARGE_INTEGER  statLastPresent{};
    uint64_t       statPairsAligned = 0;  // pairs that straddled a headset frame (shared view query)
    ULONGLONG      statStart = 0;
    // where frame time goes (seconds, summed over the stats window)
    double         tGame = 0, tWait = 0, tSubmit = 0, tPresent = 0;
    double         tLockWait = 0;   // game thread time spent waiting for this state lock
    double         tChainWait = 0;  // game thread time waiting for a free swapchain image
    LARGE_INTEGER  tFrameStart{}, tPresentStart{};
    prof::CpuFrame cur;            // this frame's numbers for the profiler
    uint64_t       curFrame = 0;

    // frame-pair dump (debug): create x64\fs25vr_dump.txt to save the next stereo frames as BMPs
    int            dumpRemaining = 0;

    ID3D12CommandAllocator*    alloc[kAllocs] = {};
    UINT64                     allocFence[kAllocs] = {};
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12Fence*               fence = nullptr;
    UINT64                     fenceValue = 0;
    HANDLE                     fenceEvent = nullptr;
    int                        allocIndex = 0;
    Blitter                    blit;

    // two-plane stereo (displayPlanes=4): the mod reports when it cannot be used (upscaler on)
    bool           stereoBlocked = false;
    // the headset's views cannot share one culling frustum (a view edge 90 degrees or more off the
    // head axis): eyes alternate for the rest of the session
    bool           planesUnfit = false;

    char status[256] = "not started";
};

State S;

// Frames alternate between the eyes, and the simulation is frozen on the second frame of each pair.
int  EyeOfFrame(uint64_t f) { return (int)((f + (uint64_t)g_config.eyeOrder) & 1); }
bool IsSecondOfPair(uint64_t f) { return ((f + (uint64_t)g_config.syncPhase) & 1) == 1; }

// Two-plane stereo: every game frame renders both eyes (no pairs of frames, no simulation freeze).
// Needs displayPlanes=4 with the display hook live, and nothing blocking it. Caller holds S.mtx.
// Needs asynchronous submission: only the staging textures let a pair be published at once
// (synchronous mode writes the swapchain images directly, one eye at a time).
bool PlanesMode()
{
    return g_config.displayPlanes == 4 && DisplayPlanesActive() == 4 && !S.stereoBlocked && !S.planesUnfit && S.async;
}

double Seconds(const LARGE_INTEGER& a, const LARGE_INTEGER& b)
{
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
}

LARGE_INTEGER Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t;
}

// ---------------------------------------------------------------------------------------------
// frame lock and pair publication (callers hold S.mtx)

double QpcPerNs()
{
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return (double)f.QuadPart / 1e9;
}

// expected QPC time at which headset frame t's xrWaitFrame returns, and its predicted display time
LONGLONG TickQpc(int64_t t) { return S.tickQpc.QuadPart + (LONGLONG)((double)(t - S.tick) * S.tickPeriod * QpcPerNs()); }
XrTime   TickPdt(int64_t t) { return S.tickPdt + (XrTime)((double)(t - S.tick) * S.tickPeriod); }

bool FrameLockWanted(bool stereo)
{
    return g_config.frameLock != 0 && stereo && PlanesMode() && S.tick >= 0 && S.tickPeriod > 0 &&
           Seconds(S.tickQpc, Now()) < 0.25;  // the compositor is ticking
}

// the pair's eye images (both chains' staging textures of this set) are complete on the GPU
bool PairDone(int set)
{
    if (!S.fence) return false;
    UINT64 c = S.fence->GetCompletedValue();  // UINT64_MAX: device lost, not completion
    UINT64 w = std::max(S.eyes[0].stagingWritten[set], S.eyes[1].stagingWritten[set]);
    if (S.pub[set].depth)  // (and its depth, copied right after: the compositor's copy waits for it too)
        w = std::max(w, std::max(S.depthChain[0].stagingWritten[set], S.depthChain[1].stagingWritten[set]));
    if (S.pub[set].warp) w = std::max(w, S.pub[set].warpWritten);  // (its motion field too)
    return c != UINT64_MAX && c >= w;
}

// the game draws into a staging set again: a paced pair still in it that was never shown is dropped
void InvalidateSet(int set)
{
    Published& p = S.pub[set];
    if (p.valid && p.slot >= 0 && p.seq > S.shownSeq) {
        S.winDropped++;
        S.statDropped++;
    }
    p.valid = false;
}

void PublishPair(int set, const XrPosef pose[2], const XrFovf fov[2], const float yaw[2], const bool hasYaw[2],
                 const uint32_t gen[2], int64_t slot, int64_t target, bool hud)
{
    Published& p = S.pub[set];
    p.valid = true;
    p.hud = hud;
    p.seq = ++S.pubSeq;
    p.slot = slot;
    p.target = target;
    p.firstDone = -1;
    p.warp = p.plain = false;  // (spacewarp=2: set by the caller)
    p.warpWritten = 0;
    p.frame = 0;
    p.slotSpan = p.slotN = 0;
    p.showLag = -1;
    p.noField = nullptr;
    for (int e = 0; e < 2; e++) {
        p.pose[e] = pose[e];
        p.fov[e] = fov[e];
        p.yaw[e] = yaw[e];
        p.hasYaw[e] = hasYaw[e];
        p.gen[e] = gen[e];
    }
}

// The pair the compositor shows at headset frame 'tick' (-1: keep the current one): the newest not
// yet shown. A paced pair waits until it is complete on the GPU (the copy never waits for the
// game's GPU work, so the headset frame is never late) and until its target headset frame.
int PickPair(int64_t tick)
{
    int best = -1;
    for (int s = 0; s < kSets; s++) {
        Published& p = S.pub[s];
        if (!p.valid || p.seq <= S.shownSeq) continue;
        if (p.slot >= 0 && (p.target > tick + kMaxAge || p.target < p.slot)) p.slot = p.target = -1;  // clock restarted
        if (p.slot >= 0) {
            if (p.firstDone < 0 && PairDone(s)) p.firstDone = tick;
            if (p.firstDone < 0 || tick < p.target) continue;
        }
        if (best < 0 || p.seq > S.pub[best].seq) best = s;
    }
    return best;
}

// A paced pair was shown at headset frame 'tick' (skipped: pairs published since the last shown one)
void LockSample(const Published& p, int64_t tick)
{
    int age = (int)std::clamp<int64_t>(p.firstDone - p.slot, 0, kMaxAge);
    S.winAge[age]++;
    S.winPairs++;
    if (tick == p.target) S.statOnTime++;
    else S.statLate++;
}

// largest image age (headset frames) at frame interval n before the game draws over a held pair
// (exclusive: on the reuse tick itself the game may already be drawing over it)
int StagingCap(int n) { return std::min(kMaxAge, (kLockSets + S.lag) * n - 1); }

// What spacewarpInterp adds to the image age (headset frames): the world is shown that much later.
int InterpDelayTicks() { return S.interp && S.swShownSet >= 0 && !S.swPlainWhy ? std::max(0, S.lockN - 1) : 0; }

// "image age 4 headset frames (44.4 ms)", with the interpolation's planned delay in it
std::string AgeText()
{
    const int d = InterpDelayTicks(), all = S.lockD + d;
    char b[160];
    if (d)
        snprintf(b, sizeof(b), "image age %d headset frames (%.1f ms: %d to the first image made from a pair, %d planned for the interpolation)",
                 all, all * S.tickPeriod / 1e6, S.lockD, d);
    else
        snprintf(b, sizeof(b), "image age %d headset frames (%.1f ms)", all, all * S.tickPeriod / 1e6);
    return b;
}

void ResetWindow(int64_t tick)
{
    S.winStart = tick;
    std::fill(std::begin(S.winAge), std::end(S.winAge), 0);
    S.winPairs = S.winDropped = S.winFrames = S.winOverruns = 0;
}

// Every ~2 s: the image age D that ~97% of pairs were ready for, and (frameLock=auto) the frame
// interval N: up when the game overruns its slots or its pairs need more frames in flight than the
// staging sets hold. Down by trying: after ~10 s without an overrun it tries N-1 (only if the pairs'
// age fits that rate's staging sets). A try that overruns ends at once (a short stutter) and that
// rate waits 30 s before the next try, doubling to 10 min; a climb back to another rate does not
// reset it. A try that holds for ~10 s is kept. The window right after any change is not evidence.
void LockControl(int64_t tick)
{
    if (S.dashFps) {  // dashboard pacing (DashboardFps): nothing is learnt from the throttled frames
        ResetWindow(tick);
        return;
    }
    if (S.winStart < 0) S.winStart = tick;
    const bool abort = S.probing && S.winOverruns >= 4 && g_config.frameLock < 0;  // the try is failing
    if (!abort && (double)(tick - S.winStart) * S.tickPeriod < 2e9) return;
    if (S.probeGrace && !abort) {
        S.probeGrace = false;
        ResetWindow(tick);
        return;
    }
    S.probeGrace = false;
    const int n = S.winPairs + S.winDropped;
    const int cap = StagingCap(S.lockN);
    if (n < 10 && S.winFrames < 10) S.nDownStreak = 0;  // too little to judge (paused, loading): start over
    if (abort || n >= 10 || S.winFrames >= 10) {
        int need = n >= 10 ? kMaxAge + 1 : 0, sum = 0;  // dropped pairs count as never ready
        for (int a = 0; a <= kMaxAge; a++) {
            sum += S.winAge[a];
            if (n < 10) break;  // too few pairs: game overruns alone decide
            if (sum >= 0.97 * n) {
                need = a;
                break;
            }
        }
        const double overrun = (double)S.winOverruns / std::max(1, S.winFrames);
        const double hz = 1e9 / S.tickPeriod;
        bool stepped = false;  // N went up: this window's ages belong to the rate it left
        if (g_config.frameLock < 0) {
            const bool bad = abort || (overrun > 0.05 && S.winOverruns > 1) || need > cap;  // one hitch is not a verdict
            if (bad) S.nDownStreak = 0;
            if (bad && S.lockN < 6) {
                if (S.probing) {  // the faster rate did not hold: it waits longer before its next try
                    const int t = S.lockN;
                    S.nHold[t] = tick + (int64_t)(S.nBackoff[t] * 1e9 / S.tickPeriod);
                    S.nBackoff[t] = std::min(600.0, S.nBackoff[t] * 2);
                }
                S.lockN++;
                S.probing = false;
                S.probeGrace = true;
                stepped = true;
                Log("frame lock: %.1f fps (every %d headset frames at %.1f Hz): game overran %d of %d slots, "
                    "%.0f%% of pairs needed more than %d headset frames",
                    hz / S.lockN, S.lockN, hz, S.winOverruns, S.winFrames,
                    n ? 100.0 * (n - std::min(sum, n)) / n : 0.0, cap);
            } else if (!bad) {
                if (S.probing && n >= 10 && ++S.probeGood >= 5) {  // ~10 s of full windows
                    S.probing = false;
                    S.nBackoff[S.lockN] = 30;
                    Log("frame lock: %.1f fps holds", hz / S.lockN);
                }
                const int t = S.lockN - 1;
                if (!S.probing && n >= 10 && t >= 1 && S.winOverruns <= 1 && tick >= S.nHold[t] &&
                    need <= StagingCap(t)) {
                    if (++S.nDownStreak >= 5) {
                        S.lockN = t;
                        S.probing = true;
                        S.probeGood = 0;
                        S.probeGrace = true;
                        S.nDownStreak = 0;
                        Log("frame lock: trying %.1f fps (every %d headset frames at %.1f Hz)", hz / S.lockN, S.lockN,
                            hz);
                    }
                } else {
                    S.nDownStreak = 0;
                }
            }
        }
        const int capNow = StagingCap(S.lockN);
        need = n >= 10 && !stepped ? std::clamp(need, 1, capNow) : S.lockD;
        if (need > S.lockD) {
            S.lockD = need;
            S.dDownStreak = 0;
            Log("frame lock: %s", AgeText().c_str());
        } else if (need < S.lockD && ++S.dDownStreak >= 5) {
            S.lockD = need;
            S.dDownStreak = 0;
            Log("frame lock: %s", AgeText().c_str());
        } else if (need >= S.lockD) {
            S.dDownStreak = 0;
        }
        S.lockD = std::min(S.lockD, capNow);
    }
    ResetWindow(tick);
}

// a new headset rate (SteamVR throttling on or off): the controller starts over
void LockReset()
{
    S.lockN = g_config.frameLock > 0 ? g_config.frameLock : 1;
    S.lockD = 2 * S.lockN;
    S.winStart = -1;
    std::fill(std::begin(S.winAge), std::end(S.winAge), 0);
    S.winPairs = S.winDropped = S.winFrames = S.winOverruns = 0;
    S.nDownStreak = S.dDownStreak = 0;
    for (int i = 0; i < 7; i++) {
        S.nHold[i] = -1;
        S.nBackoff[i] = 30;
    }
    S.probing = false;
    S.probeGood = 0;
    S.probeGrace = false;
}

// Compositor, right after xrWaitFrame: advance the headset frame clock (refreshes the runtime
// skipped count too, so tick numbers stay proportional to time). Returns the new tick.
int64_t AdvanceTick(XrTime pdt, LARGE_INTEGER woke)
{
    if (S.tick < 0) {
        S.tick = 0;
        LockReset();
    } else {
        double d = (double)(pdt - S.tickPdt);
        if (S.tickPeriod <= 0) {
            if (d > 0) S.tickPeriod = d;
        } else if (std::fabs(d - S.tickPeriod) < 0.25 * S.tickPeriod) {
            S.tickPeriod += 0.05 * (d - S.tickPeriod);
            S.periodOdd = 0;
        } else {
            S.periodOdd++;  // refreshes skipped (or a new rate, if it keeps up)
        }
        if (S.periodOdd >= 45 && d > 0) {
            Log("headset frame interval now %.2f ms (was %.2f)", d / 1e6, S.tickPeriod / 1e6);
            S.tickPeriod = d;
            S.periodOdd = 0;
            LockReset();
        }
        S.tick += S.tickPeriod > 0 ? std::max<int64_t>(1, std::llround(d / S.tickPeriod)) : 1;
    }
    S.tickQpc = woke;
    S.tickPdt = pdt;
    return S.tick;
}

// ---------------------------------------------------------------------------------------------
// math

XrQuaternionf QMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrQuaternionf QConj(const XrQuaternionf& q) { return {-q.x, -q.y, -q.z, q.w}; }

XrVector3f QRot(const XrQuaternionf& q, const XrVector3f& v)
{
    XrQuaternionf p{v.x, v.y, v.z, 0};
    XrQuaternionf r = QMul(QMul(q, p), QConj(q));
    return {r.x, r.y, r.z};
}

XrPosef PoseCompose(const XrPosef& a, const XrPosef& b)  // a * b
{
    XrPosef r;
    r.orientation = QMul(a.orientation, b.orientation);
    XrVector3f t = QRot(a.orientation, b.position);
    r.position = {a.position.x + t.x, a.position.y + t.y, a.position.z + t.z};
    return r;
}

XrPosef PoseInverse(const XrPosef& p)
{
    XrPosef r;
    r.orientation = QConj(p.orientation);
    XrVector3f t = QRot(r.orientation, p.position);
    r.position = {-t.x, -t.y, -t.z};
    return r;
}

// Keeps only the heading of a head pose so recentring never tilts the world.
XrPosef YawOnly(const XrPosef& p)
{
    XrVector3f f = QRot(p.orientation, {0, 0, -1});
    float yaw = atan2f(-f.x, -f.z);
    XrPosef r;
    r.orientation = {0, sinf(yaw * 0.5f), 0, cosf(yaw * 0.5f)};
    r.position = p.position;
    return r;
}

double WrapAngle(double a)
{
    const double kPi = 3.14159265358979323846;
    a = fmod(a + kPi, 2.0 * kPi);
    if (a < 0) a += 2.0 * kPi;
    return a - kPi;
}

// Heading at time 'at', from a straight-line fit through the last ~80 ms of samples. On frames
// where the simulation is frozen a vehicle's heading repeats, so the samples advance in steps; the
// fit follows the average turn rate instead. Extrapolates at most 50 ms past the newest sample.
// Caller holds S.mtx.
bool PredictYaw(LARGE_INTEGER at, double& out)
{
    if (S.turnCount == 0) return false;
    const TurnSample& last = S.turn[S.turnCount - 1];
    double age = Seconds(last.t, at);
    if (age > 0.15) return false;  // the mod stopped reporting (menu, other camera)
    double st = 0, sy = 0, stt = 0, sty = 0;
    int n = 0;
    double span = 0;
    for (int i = S.turnCount - 1; i >= 0; i--) {
        double t = -Seconds(S.turn[i].t, last.t);  // <= 0, relative to the newest sample
        if (t < -0.08) break;
        st += t, sy += S.turn[i].yaw, stt += t * t, sty += t * S.turn[i].yaw;
        n++;
        span = -t;
    }
    if (n < 2 || span < 0.01) {
        out = last.yaw;
        return true;
    }
    double tm = st / n, ym = sy / n;
    double var = stt / n - tm * tm;
    double rate = var > 1e-9 ? (sty / n - tm * ym) / var : 0.0;
    out = ym + rate * (std::min(age, 0.05) - tm);
    return true;
}

// Render pose of eye image 'e' rotated by the heading change since it was rendered, about the
// vertical axis through the recentre point (the origin of the mod's camera anchor). The numpad
// head offset moves that pivot slightly; the error is negligible for the small angles involved.
// Caller holds S.mtx.
XrPosef TurnCorrectedPose(int e, LARGE_INTEGER at)
{
    // Both eyes or neither: turning only one would split the eyes horizontally.
    double live;
    if (!g_config.turnReprojection || !S.eyeHasYaw[0] || !S.eyeHasYaw[1] || S.eyeGen[0] != S.turnGen ||
        S.eyeGen[1] != S.turnGen || !PredictYaw(at, live))
        return S.eyePose[e];
    // Clamped, never dropped: a very fast turn then lags a little instead of snapping back.
    float theta = (float)std::clamp(WrapAngle((double)S.eyeYaw[e] - live), -0.6, 0.6);
    if (fabsf(theta) > S.statTurnMax) S.statTurnMax = fabsf(theta);
    XrPosef rot{{0, sinf(theta * 0.5f), 0, cosf(theta * 0.5f)}, {0, 0, 0}};
    return PoseCompose(PoseCompose(S.recenter, rot), PoseCompose(PoseInverse(S.recenter), S.eyePose[e]));
}

// ---------------------------------------------------------------------------------------------

#define XR_CHECK(call)                                                                    \
    do {                                                                                  \
        XrResult _r = (call);                                                             \
        if (XR_FAILED(_r)) {                                                              \
            char _b[64];                                                                  \
            if (S.instance) xrResultToString(S.instance, _r, _b); else sprintf(_b, "%d", _r); \
            Log("OpenXR: %s failed: %s", #call, _b);                                      \
            snprintf(S.status, sizeof(S.status), "%s failed: %s", #call, _b);             \
            return false;                                                                 \
        }                                                                                 \
    } while (0)

// Keep a writable image (from AcquireWritable) checked out unwritten; the next AcquireWritable
// returns it again.
void HoldImage(Chain& c, uint32_t idx)
{
    c.held = true;
    c.pendingIndex = idx;
}

// Acquire (unless a previous wait timed out) and wait for a writable swapchain image. False on a
// timeout, which leaves the image acquired for the next call, or on an error.
bool AcquireWritable(Chain& c, uint32_t& idx, XrDuration timeout = 100000000 /* 100 ms */)
{
    if (c.held) {
        c.held = false;
        idx = c.pendingIndex;
        return true;
    }
    if (!c.waitPending) {
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(xrAcquireSwapchainImage(c.handle, &ai, &c.pendingIndex))) return false;
        c.waitPending = true;
    }
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = timeout;
    XrResult r = xrWaitSwapchainImage(c.handle, &wi);
    if (XR_FAILED(r) || r == XR_TIMEOUT_EXPIRED) {
        // XR_TIMEOUT_EXPIRED is a success code: the image is not writable yet. On an error the
        // session is going away; the next call waits on the same image until the chain is destroyed.
        // (XR_SESSION_LOSS_PENDING is a success code too, and the image is writable.)
        return false;
    }
    c.waitPending = false;
    idx = c.pendingIndex;
    return true;
}

// 'gpuIdle' false: the GPU may still copy from the staging textures (the idle wait failed), so they
// are dropped without Release; a leak is better than freeing memory queued work still uses.
// Resetting the chain also clears its held / waitPending image (the swapchain is destroyed with it).
void DestroyChain(Chain& c, bool gpuIdle)
{
    if (c.handle && !rm::LoaderStuck()) xrDestroySwapchain(c.handle);  // (stuck: leaked, see DestroySession)
    for (auto* t : c.staging)
        if (t && gpuIdle) t->Release();
    c = Chain{};
}

// Waits until the fence reaches v. Keeps waiting past a slow GPU; gives up (false) only when the
// device is lost or after ~10 s, so a command allocator is never reset while the GPU still uses it.
bool WaitFence(ID3D12Fence* fence, UINT64 v, HANDLE ev)
{
    // A lost device reports UINT64_MAX as the completed value: that is not completion.
    auto done = [&] {
        UINT64 c = fence->GetCompletedValue();
        return c != UINT64_MAX && c >= v;
    };
    if (done()) return true;
    fence->SetEventOnCompletion(v, ev);
    // the event is only a wakeup: a late signal from an earlier timed-out wait can set it too
    for (int i = 0; i < 10; i++) {
        WaitForSingleObject(ev, 1000);
        if (done()) return true;
        // the fence's own device, not S.device: this can run without the state lock
        ID3D12Device* dev = nullptr;
        bool removed = SUCCEEDED(fence->GetDevice(IID_PPV_ARGS(&dev))) && FAILED(dev->GetDeviceRemovedReason());
        if (dev) dev->Release();
        if (removed) break;
    }
    Log("GPU fence wait gave up (fence %llu, waiting for %llu)", fence->GetCompletedValue(), v);
    return false;
}

// Waits until the game queue and the compositor's queue have executed everything submitted so far
// (the compositor submits only under the state lock, which the caller holds). False if the GPU did
// not get there (device lost or hung): the caller must not read results or free resources the
// queued work may still use.
bool WaitGpuIdle()
{
    if (!S.fence || !S.queue) return true;  // nothing was ever submitted
    UINT64 v = ++S.fenceValue;
    S.queue->Signal(S.fence, v);
    bool idle = WaitFence(S.fence, v, S.fenceEvent);
    if (idle && S.cQueue && S.cIdleFence) {
        UINT64 c = ++S.cIdleValue;
        S.cQueue->Signal(S.cIdleFence, c);
        idle = WaitFence(S.cIdleFence, c, S.fenceEvent);
    }
    if (idle) return true;
    Log("GPU did not go idle (device removed reason 0x%08lx)", (unsigned long)S.device->GetDeviceRemovedReason());
    return false;
}

// The game queue has executed up to v (0: nothing to wait for). A lost device is not completion.
bool GameFenceDone(UINT64 v)
{
    if (!v || !S.fence) return true;
    UINT64 c = S.fence->GetCompletedValue();
    return c != UINT64_MAX && c >= v;
}

// HUD layer diagnostics: logs why the HUD stays in the eye images whenever the reason changes
// (at most 40 lines a session)
void HudNote(const char* why)
{
    static const char* last = nullptr;
    static int lines = 0;
    if (why == last || lines >= 40) return;
    last = why;
    lines++;
    Log("HUD layer: %s", why);
}

// Drops replaced overlay references whose last copy has executed; 'all' also the current one (a
// reference the GPU may still read from after a failed drain is leaked, never released early).
void ReleaseHudRefs(bool all)
{
    if (all && S.hudRef) {
        S.hudRetired.push_back({S.hudRef, S.hudRefFence});
        S.hudRef = nullptr;
        S.hudRefFence = 0;
    }
    for (size_t i = 0; i < S.hudRetired.size();) {
        if (GameFenceDone(S.hudRetired[i].second)) {
            S.hudRetired[i].first->Release();
            S.hudRetired.erase(S.hudRetired.begin() + i);
        } else {
            i++;
        }
    }
    if (all && !S.hudRetired.empty()) {
        Log("HUD layer: %zu overlay reference(s) still in use by the GPU, not released", S.hudRetired.size());
        S.hudRetired.clear();
    }
}

// Under the state lock: the HUD staging texture the compositor copies next (the newest completed
// one not yet copied), or -1. The HUD never holds up the eyes: a draw still queued on the game GPU is
// skipped. The game never draws over this one.
int PickHudSet()
{
    int best = -1;
    for (int s = 0; s < 2; s++)
        if (S.hudSeq[s] > S.hudShownSeq && GameFenceDone(S.hud.stagingWritten[s]) &&
            (best < 0 || S.hudSeq[s] > S.hudSeq[best]))
            best = s;
    return best;
}

// The eye chains and/or the menu quad chain. Their RTV heap stays (DestroySwapchains releases it).
// drained: the caller has just drained the GPU (no second wait)
void DestroyChains(bool eyes, bool quad, bool drained = false, bool hud = false)
{
    bool idle = drained || WaitGpuIdle();
    std::lock_guard<std::mutex> chains(S.chainMtx);  // never while the compositor submits them
    S.chainGen++;
    if (eyes) {
        DestroyChain(S.eyes[0], idle);
        DestroyChain(S.eyes[1], idle);
        DestroyChain(S.depthChain[0], idle);  // (their pairs go with the eyes' pairs)
        DestroyChain(S.depthChain[1], idle);
        S.depthValid = false;
        S.eyeValid[0] = S.eyeValid[1] = false;
        for (Published& p : S.pub) p.valid = false;
        S.shownSeq = S.pubSeq;  // nothing published so far is ever shown (or counted as dropped)
        S.pairMask = 0;
        S.eyeWarp = false;
        S.swShownSet = -1;
        S.swFull = false;
        S.swPlainWhy = nullptr;
        S.swShowLag = 0;
        S.swPrev.valid = false;
        S.swPlainLeft = 0;
        S.swDtSmooth = 0;
    }
    if (quad) {
        DestroyChain(S.quad, idle);
        S.quadValid = false;
    }
    if (hud) {
        DestroyChain(S.hud, idle);
        S.hudValid = false;
        S.hudSeq[0] = S.hudSeq[1] = 0;
        S.hudShownSeq = S.hudSeqNext;
    }
}

void DestroySwapchains()
{
    DestroyChains(true, true, false, true);
    ReleaseHudRefs(true);
    S.hudWantW = S.hudWantH = 0;
    S.hudWantCopies = 1;
    S.hudFailW = S.hudFailH = S.hudFailMask = 0;
    if (S.rtvHeap) S.rtvHeap->Release(), S.rtvHeap = nullptr;
}

void DestroySession()
{
    // the controller model loaders first (bounded wait): if one is stuck in the runtime, no OpenXR
    // object of this session is destroyed below (each is leaked), as the runtime may not answer
    rm::ShutdownSession();
    DestroySwapchains();
    ctl::ShutdownSession();  // its swapchain, action spaces and action set (the GPU drained above)
    if (rm::LoaderStuck()) {
        // a controller model loader is still inside an OpenXR call on this session (the runtime
        // stopped answering): the session is not destroyed under it but kept (leaked), with its
        // spaces, and VR stays off (the instance too is never destroyed, see the instance loss)
        if (!S.fatal) Log("VR is off for this session: the OpenXR session is kept (leaked), a controller model loader is stuck in the runtime");
        S.fatal = true;
        S.local = S.view = XR_NULL_HANDLE;
        S.session = XR_NULL_HANDLE;
    }
    if (S.local) xrDestroySpace(S.local), S.local = XR_NULL_HANDLE;
    if (S.view) xrDestroySpace(S.view), S.view = XR_NULL_HANDLE;
    if (S.session) xrDestroySession(S.session), S.session = XR_NULL_HANDLE;
    S.chainFailW = S.chainFailH = 0;
    S.depthFailW = S.depthFailH = 0;
    S.depthFailFormat = DXGI_FORMAT_UNKNOWN;
    depth::SetWanted(false);
    mvec::SetWanted(false);
    S.swCan = S.interp = false;
    S.sets = kLockSets;
    depth::ReleaseRetired();  // (DestroySwapchains waited for the GPU)
    mvec::ReleaseRetired();
    warp::Shutdown();  // (the GPU drained above)
    S.running = false;
    S.frameBegun = false;
    S.tick = -1;  // the frame lock's headset clock restarts with the next session
    S.slot = -1;
    S.lockOn = false;
    S.tickPeriod = 0;
    S.periodOdd = 0;
    S.sessionState = XR_SESSION_STATE_UNKNOWN;
    S.exitAt.QuadPart = 0;
    S.sessionRunAt.QuadPart = 0;
}

bool InitGpu()
{
    if (S.cl) return true;
    for (int i = 0; i < kAllocs; i++)
        if (FAILED(S.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&S.alloc[i]))))
            return false;
    if (FAILED(S.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, S.alloc[0], nullptr,
                                           IID_PPV_ARGS(&S.cl))))
        return false;
    S.cl->Close();
    if (FAILED(S.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&S.fence)))) return false;
    S.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = kReadbackSlot * 8;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&S.readback))))
        S.readback = nullptr;
    S.lag = std::clamp(g_config.presentLag, 0, kMaxLag);
    S.async = g_config.asyncSubmit;
    if (S.async) {
        D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
        if (FAILED(S.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&S.cQueue)))) {
            S.cQueue = nullptr;
            qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
            if (FAILED(S.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&S.cQueue)))) {
                S.cQueue = nullptr;
                return false;
            }
        }
        Log("compositor queue created (%s priority)", qd.Priority == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ? "high" : "normal");
        // made here, not lazily by the compositor: the game thread reads cFence under the lock
        if (!S.cFence && FAILED(S.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&S.cFence)))) return false;
        if (FAILED(S.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&S.cIdleFence)))) return false;
    }
    return true;
}

// The game moved to a new D3D12 device: releases every object made on the old one, so the next
// TryInit / RecordStagingCopies builds them on the new device. Only with the compositor thread
// stopped, the session destroyed and the old queue drained (WaitGpuIdle succeeded): after a failed
// drain the caller keeps (leaks) all of them instead.
void ReleaseGpuObjects()
{
    auto drop = [](auto*& p) {
        if (p) p->Release();
        p = nullptr;
    };
    ctl::ReleaseGpu();
    for (auto*& a : S.alloc) drop(a);
    drop(S.cl);
    drop(S.fence);
    drop(S.readback);
    drop(S.mirror);
    for (auto*& a : S.cAlloc) drop(a);
    drop(S.cList);
    warp::Shutdown();
    drop(S.cFence);
    drop(S.cQueue);
    drop(S.cIdleFence);
    S.blit.Shutdown();
    for (HANDLE* ev : {&S.fenceEvent, &S.cEvent}) {
        if (*ev) CloseHandle(*ev);
        *ev = nullptr;
    }
    for (auto& v : S.allocFence) v = 0;
    for (auto& v : S.cAllocFence) v = 0;
    S.fenceValue = S.cFenceValue = S.cIdleValue = 0;
    S.allocIndex = S.cIndex = 0;
    S.sampleCount = 0;  // their fence values belong to the old fence
    S.nextSlot = 0;
    S.mirrorValid = false;
}

// Stops the compositor thread and waits until it has left CompositorFrame (it finishes the
// headset frame it is in, which can take a few hundred ms). 'lock' holds S.mtx exactly once; it is
// released while the thread drains, since the thread needs it to finish. False if the thread did
// not stop in time: it may still be using the session, swapchains and GPU objects.
bool StopCompositor(std::unique_lock<std::recursive_mutex>& lock)
{
    S.compRun = false;
    if (S.compStopped.wait_for(lock, std::chrono::seconds(15), [] { return !S.compAlive; })) return true;
    Log("compositor thread did not stop");
    return false;
}

bool IsCalibFormat(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM;
}

void FinishCalibration(const char* why)
{
    S.calibrating = false;
    Log("latency calibration: %s; presentLag = %d", why, S.lag);
}

// Reads back finished marker samples and votes on the Lua-to-Present offset.
void ProcessSamples()
{
    if (!S.calibrating || !S.readback) return;
    UINT64 done = S.fence->GetCompletedValue();
    int keep = 0;
    for (int i = 0; i < S.sampleCount; i++) {
        auto& sm = S.samples[i];
        if (sm.fence > done) {
            S.samples[keep++] = sm;
            continue;
        }
        D3D12_RANGE range = {(SIZE_T)sm.slot * kReadbackSlot, (SIZE_T)sm.slot * kReadbackSlot + 4};
        BYTE* p = nullptr;
        if (FAILED(S.readback->Map(0, &range, (void**)&p))) continue;
        BYTE px[4];
        memcpy(px, p + sm.slot * kReadbackSlot, 4);
        D3D12_RANGE none = {0, 0};
        S.readback->Unmap(0, &none);
        BYTE r = px[0], g = px[1], b = px[2];
        if (sm.fmt == DXGI_FORMAT_B8G8R8A8_UNORM) std::swap(r, b);
        S.calibSamples++;
        if (b > 128) {
            int frameMod = (r > 128 ? 1 : 0) | (g > 128 ? 2 : 0);
            S.votes[(int)((sm.present - frameMod) & 3)]++;
        }
    }
    S.sampleCount = keep;

    int total = S.votes[0] + S.votes[1] + S.votes[2] + S.votes[3];
    if (total >= 40) {
        int best = 0;
        for (int d = 1; d < 4; d++)
            if (S.votes[d] > S.votes[best]) best = d;
        Log("latency calibration votes (offset 0..3): %d %d %d %d", S.votes[0], S.votes[1], S.votes[2], S.votes[3]);
        bool clear = S.votes[best] * 10 >= total * 8;
        memset(S.votes, 0, sizeof(S.votes));
        S.calibSamples = 0;
        if (clear && best == 0) {
            FinishCalibration("confirmed");
        } else if (++S.calibRounds > 4) {
            FinishCalibration("did not converge, keeping current value");
        } else if (clear && S.lag + best > kMaxLag) {
            FinishCalibration("measured latency out of range, keeping current value");
        } else if (clear) {
            S.lag += best;
            Log("latency calibration: adjusting presentLag by %d", best);
        }
    } else if (S.calibSamples > 600 && total < 10) {
        FinishCalibration("marker not visible, keeping configured value");
    }
}

// The runtime's instance extensions, logged once (without the XR_ prefix); true if `want` is one.
bool LogInstanceExtensions(const char* want)
{
    static bool logged = false;
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr)) || !n) return false;
    std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
    if (XR_FAILED(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data()))) return false;
    props.resize(n);
    bool found = false;
    std::string line;
    for (const XrExtensionProperties& p : props) {
        if (!strcmp(p.extensionName, want)) found = true;
        if (logged) continue;
        const char* name = strncmp(p.extensionName, "XR_", 3) ? p.extensionName : p.extensionName + 3;
        if (line.size() + strlen(name) > 1800) {  // (the log's line buffer is 2 KB)
            Log("OpenXR extensions:%s ...", line.c_str());
            line.clear();
        }
        line += ' ';
        line += name;
    }
    if (!logged) Log("OpenXR extensions (%u):%s", n, line.c_str());
    logged = true;
    return found;
}

bool InitInstance()
{
    // the cylinder layer (curvedPanels) only when the runtime has it; quads otherwise
    bool cylinder = LogInstanceExtensions(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    // eye gaze (eye-tracked foveation, foveation=2) only when the runtime lists it
    const bool gazeListed = LogInstanceExtensions(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
    // depth with the eye images (submitDepth=1) only when the runtime lists it
    const bool depthListed = LogInstanceExtensions(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
    bool depthExt = depthListed && g_config.submitDepth;
    // the event telling that the recommended view sizes changed (SteamVR's resolution setting while
    // the game runs); without it they are still queried every 2 s (UpdateVrSize)
    bool viewsChange = LogInstanceExtensions(XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME);
    static bool depthLogged = false;
    if (!depthLogged)
        Log("OpenXR: depth layers (XR_KHR_composition_layer_depth): %s",
            !depthListed ? "not offered by the runtime" : depthExt ? "offered, enabled" : "offered, not enabled (submitDepth=0)");
    depthLogged = true;
    bool gaze = gazeListed && g_config.foveation == 2;
    static bool gazeLogged = false;  // (InitInstance runs again while no headset runtime answers)
    if (!gazeLogged)
        Log("OpenXR: eye gaze (XR_EXT_eye_gaze_interaction): %s",
            !gazeListed ? "not offered by the runtime" : gaze ? "offered, enabled" : "offered, not enabled (foveation is not 2)");
    gazeLogged = true;
    // the runtime's controller models (#40: XR_EXT_render_model, XR_EXT_interaction_render_model and
    // XR_EXT_uuid) only when the runtime lists them and controllerModel=1
    const char* rmExts[3] = {};
    uint32_t rmCount = rm::InstanceExtensions(LogInstanceExtensions, rmExts);
    // XR_EXT_render_model needs XrUuid: core in 1.1, XR_EXT_uuid under 1.0 (the third name, when listed)
    const bool rmUuid = rmCount == 3;
    bool rmOn = false;  // the controller model extensions are in this attempt
    const char* exts[8] = {};
    uint32_t extCount = 0;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    auto buildExts = [&](XrVersion version) {
        extCount = 0;
        exts[extCount++] = XR_KHR_D3D12_ENABLE_EXTENSION_NAME;
        if (cylinder) exts[extCount++] = XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME;
        rmOn = rmCount && (version != XR_API_VERSION_1_0 || rmUuid);
        static bool uuidLogged = false;
        if (rmCount && !rmOn && !uuidLogged) {
            Log("OpenXR: a 1.0 instance without XR_EXT_uuid: the controller models are left out (the built-in mesh is drawn)");
            uuidLogged = true;
        }
        if (rmOn)
            for (uint32_t i = 0; i < rmCount; i++) exts[extCount++] = rmExts[i];
        if (gaze) exts[extCount++] = XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME;
        if (depthExt) exts[extCount++] = XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME;
        if (viewsChange) exts[extCount++] = XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME;
        ci.enabledExtensionCount = extCount;
    };
    buildExts(XR_API_VERSION_1_1);
    strcpy(ci.applicationInfo.applicationName, "Farming Simulator 25 VR");
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "GIANTS Engine 10 + fs25vr");
    ci.enabledExtensionNames = exts;
    // Ask for OpenXR 1.1; runtimes that only implement 1.0 reject it, so fall back to 1.0. Some
    // runtimes report that with another error than XR_ERROR_API_VERSION_UNSUPPORTED, so any
    // failure except a missing runtime gets the 1.0 retry.
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_1;
    // The handle is only taken on success: a failed call leaves its output undefined.
    XrInstance inst = XR_NULL_HANDLE;
    XrResult r = xrCreateInstance(&ci, &inst);
    if (XR_FAILED(r) && r != XR_ERROR_RUNTIME_UNAVAILABLE) {
        Log("OpenXR: creating a 1.1 instance failed (%d), retrying with 1.0", (int)r);
        ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        buildExts(XR_API_VERSION_1_0);
        inst = XR_NULL_HANDLE;
        r = xrCreateInstance(&ci, &inst);
    }
    // a runtime that lists an optional extension but refuses it: first the same without the views
    // change event (the 2 s queries remain), then without depth (images only), then without eye gaze
    // too (fixed foveation), then without the controller models too (the built-in mesh), then without
    // the cylinder too (flat panels)
    for (int drop = 0; drop < 5 && XR_FAILED(r) && r != XR_ERROR_RUNTIME_UNAVAILABLE; drop++) {
        if (drop == 0 && !viewsChange) continue;
        if (drop == 1 && !depthExt) continue;
        if (drop == 2 && !gaze) continue;
        if (drop == 3 && !rmCount) continue;
        if (drop == 4 && !cylinder) break;
        Log("OpenXR: creating the instance failed (%d), retrying without %s", (int)r,
            drop == 0   ? "XR_EXT_view_configuration_views_change (the headset resolution is still checked every 2 s)"
            : drop == 1 ? "XR_KHR_composition_layer_depth (no depth with the eye images)"
            : drop == 2 ? "XR_EXT_eye_gaze_interaction"
            : drop == 3 ? "XR_EXT_render_model / XR_EXT_interaction_render_model (the built-in controller mesh is drawn)"
                        : "XR_KHR_composition_layer_cylinder");
        if (drop == 0) viewsChange = false;
        else if (drop == 1) depthExt = false;
        else if (drop == 2) gaze = false;
        else if (drop == 3) rmCount = 0;
        else cylinder = false;
        for (XrVersion v : {XR_API_VERSION_1_1, XR_API_VERSION_1_0}) {
            ci.applicationInfo.apiVersion = v;
            buildExts(v);
            inst = XR_NULL_HANDLE;
            r = xrCreateInstance(&ci, &inst);
            if (XR_SUCCEEDED(r) || r == XR_ERROR_RUNTIME_UNAVAILABLE) break;
        }
    }
    XR_CHECK(r);
    S.instance = inst;
    S.apiVersion = ci.applicationInfo.apiVersion;
    S.hasCylinder = cylinder;
    S.hasEyeGaze = gaze;
    S.hasRenderModels = rmOn;
    S.hasDepth = depthExt;
    S.hasViewsChange = viewsChange;
    S.gazeNote = gaze                         ? nullptr
                 : !gazeListed                ? "the headset runtime has no XR_EXT_eye_gaze_interaction"
                 : g_config.foveation != 2    ? "eye gaze is enabled only when foveation is 2 at game start"
                                              : "the runtime refused XR_EXT_eye_gaze_interaction";
    if (!cylinder) Log("OpenXR: no cylinder layers (XR_KHR_composition_layer_cylinder), curvedPanels uses flat panels");

    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(S.instance, &ip);
    Log("OpenXR runtime: %s %u.%u.%u, API %u.%u", ip.runtimeName,
        (unsigned)XR_VERSION_MAJOR(ip.runtimeVersion), (unsigned)XR_VERSION_MINOR(ip.runtimeVersion),
        (unsigned)XR_VERSION_PATCH(ip.runtimeVersion), (unsigned)XR_VERSION_MAJOR(S.apiVersion),
        (unsigned)XR_VERSION_MINOR(S.apiVersion));
    return true;
}

bool InitSession()
{
    S.planesUnfit = false;  // another headset may fit one culling frustum
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrResult r = xrGetSystem(S.instance, &sgi, &S.system);
    if (r == XR_ERROR_FORM_FACTOR_UNAVAILABLE) {
        snprintf(S.status, sizeof(S.status), "headset not available");
        return false;
    }
    XR_CHECK(r);

    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemEyeGazeInteractionPropertiesEXT gazeProps{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
    if (S.hasEyeGaze) sp.next = &gazeProps;
    const bool spOk = XR_SUCCEEDED(xrGetSystemProperties(S.instance, S.system, &sp));
    S.maxLayers = std::max<uint32_t>(sp.graphicsProperties.maxLayerCount, 2);
    Log("OpenXR system: %s (up to %u layers)", sp.systemName, sp.graphicsProperties.maxLayerCount);
    bool eyeGaze = false;
    if (S.hasEyeGaze) {
        eyeGaze = spOk && gazeProps.supportsEyeGazeInteraction;
        Log("OpenXR system eye tracking (supportsEyeGazeInteraction): %s", eyeGaze ? "yes" : "no");
        if (!eyeGaze) S.gazeNote = "the headset reports no eye tracking";
        else if (!S.async) S.gazeNote = "eye gaze needs asyncSubmit=1";
        else S.gazeNote = nullptr;
    }

    PFN_xrGetD3D12GraphicsRequirementsKHR getReq = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(S.instance, "xrGetD3D12GraphicsRequirementsKHR",
                                   (PFN_xrVoidFunction*)&getReq));
    XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    XR_CHECK(getReq(S.instance, S.system, &req));
    LUID devLuid = S.device->GetAdapterLuid();
    if (memcmp(&devLuid, &req.adapterLuid, sizeof(LUID)) != 0)
        Log("WARNING: the game renders on a different GPU than the headset is attached to");

    uint32_t n = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(S.instance, S.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               0, &n, nullptr));
    std::vector<XrViewConfigurationView> views(n, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(S.instance, S.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                               n, &n, views.data()));
    if (n >= 1) {
        S.recW = views[0].recommendedImageRectWidth;
        S.recH = views[0].recommendedImageRectHeight;
        Log("OpenXR recommended eye resolution: %ux%u", S.recW, S.recH);
        S.viewsQueryAt = GetTickCount64();
    }

    XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    binding.device = S.device;
    binding.queue = S.async ? S.cQueue : S.queue;  // the queue that writes the swapchain images
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = S.system;
    XR_CHECK(xrCreateSession(S.instance, &sci, &S.session));

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.poseInReferenceSpace.orientation.w = 1;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    XR_CHECK(xrCreateReferenceSpace(S.session, &rs, &S.local));
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(S.session, &rs, &S.view));

    uint32_t fc = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(S.session, 0, &fc, nullptr));
    std::vector<int64_t> formats(fc);
    XR_CHECK(xrEnumerateSwapchainFormats(S.session, fc, &fc, formats.data()));
    formats.resize(fc);
    S.swapFormats = formats;
    const DXGI_FORMAT preferred[] = {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                     DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM};
    S.chainFormat = DXGI_FORMAT_UNKNOWN;
    for (DXGI_FORMAT p : preferred) {
        for (int64_t f : formats)
            if (f == p) { S.chainFormat = p; break; }
        if (S.chainFormat != DXGI_FORMAT_UNKNOWN) break;
    }
    if (S.chainFormat == DXGI_FORMAT_UNKNOWN) {
        Log("OpenXR: no usable swapchain format");
        snprintf(S.status, sizeof(S.status), "no usable swapchain format");
        return false;
    }
    if (!S.blit.Init(S.device, S.chainFormat)) {
        snprintf(S.status, sizeof(S.status), "blit init failed");
        return false;
    }
    snprintf(S.status, sizeof(S.status), "session created, waiting for headset");
    Log("OpenXR session created (swapchain format %d)", S.chainFormat);
    if (S.hasDepth) {
        const bool on = S.async;
        Log("depth: %s", on ? "each eye's depth goes with its image while the game renders with DLSS / DLAA through the "
                              "displayPlanes=4 DLSS hook (the DLSS depth input; \"depth:\" lines follow once it is seen)"
                            : "not submitted: needs asyncSubmit=1");
        depth::SetWanted(on);
    }
    // spacewarp=2 can warp only with async submission and the two-plane DLSS hook (upscaler.cpp's
    // InstallUpscalerHooks; both restart-only): otherwise no captures and no shaders, the eyes go plain
    const bool swCan = g_config.spacewarp == 2 && S.async && g_config.displayPlanes == 4 && g_config.dlssStereo > 0;
    S.swCan = swCan;
    S.interp = false;
    warp::WantInterp(swCan && g_config.spacewarpInterp);
    mvec::SetWanted(g_config.spacewarp == 1 || swCan);
    if (g_config.spacewarp == 2) {
        if (swCan && !S.hasDepth) depth::SetWanted(true);  // the warp needs the depth copies, submitDepth or not
        // the shaders now, not at the first warped pair (that would hold the state lock in game play)
        if (swCan) S.interp = warp::Init(S.device, S.chainFormat, S.queue, S.cQueue) && warp::InterpReady();
        warp::WantInterp(S.interp);  // (passes that failed: no textures for them either)
        Log(swCan    ? "spacewarp: 2: each two-plane pair is warped to every headset frame while DLSS / DLAA motion vectors "
                       "and depth come with it (\"spacewarp:\" lines follow)"
            : S.async ? "spacewarp: 2 needs displayPlanes=4 with dlssStereo 1 or 2; not warping (the eyes go plain)"
                      : "spacewarp: 2 needs asyncSubmit=1; not warping");
        if (swCan)
            Log(S.interp ? "spacewarp: spacewarpInterp=1: the headset frames between two game frames are made from both (the world is shown "
                           "up to one game frame less one headset frame later; nothing is pushed on past the newest game frame)"
                : g_config.spacewarpInterp ? "spacewarp: the interpolation is not available: extrapolating, as with spacewarpInterp=0"
                                           : "spacewarp: spacewarpInterp=0: each game frame is pushed on until the next one");
        if (g_config.spacewarpIsolate == 1)
            Log("spacewarp: spacewarpIsolate=1 (test): the field pass runs at Present, the headset gets plain copies (no warp draw)");
        else if (g_config.spacewarpIsolate == 2)
            Log("spacewarp: spacewarpIsolate=2 (test): no field pass, nothing warped (only the captures are taken)");
    }
    S.sets = S.interp ? kSets : kLockSets;  // (before the chains are made; they go with the session)
    // (a failure is logged: no controllers / gaze / controller models then)
    ctl::InitSession(S.instance, S.session, S.async, eyeGaze, S.hasRenderModels);
    return true;
}

bool CreateChain(Chain& c, uint32_t w, uint32_t h, UINT rtvOffset, UINT stagingRtvIndex, int stagingCount)
{
    // staging textures for async submission (same format and size as the swapchain images)
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = S.chainFormat;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    for (int i = 0; i < stagingCount; i++) {
        if (FAILED(S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&c.staging[i])))) {
            Log("could not create staging texture %ux%u", w, h);
            return false;
        }
        c.stagingRtv[i] = S.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        c.stagingRtv[i].ptr += (SIZE_T)(stagingRtvIndex + i) * S.rtvInc;
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = S.chainFormat;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        S.device->CreateRenderTargetView(c.staging[i], &rd, c.stagingRtv[i]);
    }

    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = S.chainFormat;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(S.session, &ci, &c.handle));
    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainImages(c.handle, 0, &n, nullptr));
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(c.handle, n, &n, (XrSwapchainImageBaseHeader*)imgs.data()));
    if (n > 8) {
        // only 8 render target views per chain; an image index past them would be out of range
        Log("OpenXR swapchain has %u images, at most 8 are supported", n);
        return false;
    }
    c.w = w;
    c.h = h;
    c.rtvBase = S.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    c.rtvBase.ptr += (SIZE_T)rtvOffset * S.rtvInc;
    for (uint32_t i = 0; i < n; i++) {
        c.images.push_back(imgs[i].texture);
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = S.chainFormat;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE h2 = c.rtvBase;
        h2.ptr += (SIZE_T)i * S.rtvInc;
        S.device->CreateRenderTargetView(imgs[i].texture, &rd, h2);
    }
    return true;
}

// Eye chains are eyeW x h (half the backbuffer in two-plane mode), the menu quad is the whole w x h.
// Only the chains whose size changed are rebuilt: switching between two-plane (half-width eyes) and
// alternating (full-width eyes) frames keeps the menu quad and its last image.
bool EnsureSwapchains(UINT w, UINT h, UINT eyeW)
{
    const bool eyesOk = S.eyes[0].handle && S.eyes[1].handle && S.eyes[0].w == eyeW && S.eyes[1].w == eyeW &&
                        S.eyes[0].h == h && S.eyes[1].h == h;
    const bool quadOk = S.quad.handle && S.quad.w == w && S.quad.h == h;
    if (eyesOk && quadOk) return true;
    // a failed build is not retried every frame for the same size (only after a new session)
    if (w == S.chainFailW && h == S.chainFailH && eyeW == S.chainFailEyeW) return false;
    if (S.compUsingChains) return false;  // compositor is submitting them; rebuild on a later frame
    if (!S.rtvHeap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = kHudRtv + 10;  // 4 chains x 8 swapchain images + the staging textures (eyes, menu, HUD: 2)
        if (FAILED(S.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&S.rtvHeap)))) return false;
        S.rtvInc = S.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    }
    // Queued copies may still use the old images: nothing is changed unless the GPU drains (else a
    // later frame tries again), and both sets are judged by that one drain.
    const bool destroyEyes = !eyesOk && (S.eyes[0].handle || S.eyes[1].handle);
    const bool destroyQuad = !quadOk && S.quad.handle;
    if ((destroyEyes || destroyQuad) && !WaitGpuIdle()) return false;
    int sets = S.async ? S.sets : 0;
    bool ok = true;
    if (!eyesOk) {
        if (destroyEyes) DestroyChains(true, false, true);
        ok = CreateChain(S.eyes[0], eyeW, h, 0, 24, sets) && CreateChain(S.eyes[1], eyeW, h, 8, 24 + kSets, sets);
    }
    if (ok && !quadOk) {
        if (destroyQuad) DestroyChains(false, true, true);
        ok = CreateChain(S.quad, w, h, 16, kHudRtv - 1, S.async ? 1 : 0);
    }
    if (!ok) {
        Log("could not create the OpenXR swapchains %ux%u (eyes %ux%u)", w, h, eyeW, h);
        DestroySwapchains();  // no half-built set (the size check above looks at every chain)
        S.chainFailW = w, S.chainFailH = h, S.chainFailEyeW = eyeW;
        return false;
    }
    S.chainFailW = S.chainFailH = S.chainFailEyeW = 0;
    if (!eyesOk) Log("OpenXR eye swapchains created %ux%u", eyeW, h);
    if (!quadOk) Log("OpenXR menu swapchain created %ux%u", w, h);
    return true;
}

// HUD layer (async only, after EnsureSwapchains made the RTV heap): the overlay texture's size,
// 'copies' times its height (2: the split HUD, see HudRects).
bool EnsureHudChain(UINT w, UINT h, UINT copies)
{
    if (S.hud.handle && S.hud.w == w && S.hudImageH == h && S.hudCopies == copies) return true;
    if ((w == S.hudFailW && h == S.hudFailH && (S.hudFailMask & copies)) || !S.rtvHeap || !S.async) {
        HudNote("HUD swapchain not built (failed before, no RTV heap or sync mode)");
        return false;
    }
    // A first HUD chain can be built while the compositor is mid-frame (the frame lock puts Present
    // there): it uses the HUD chain only if it had a handle when it took its snapshot (step 1), and
    // submits it only once hudValid. Only replacing one must wait until the compositor is not using it.
    if (S.hud.handle) {
        if (S.compUsingChains) return false;
        if (!WaitGpuIdle()) return false;
        DestroyChains(false, false, true, true);
    }
    if (!CreateChain(S.hud, w, h * copies, kHudRtv, kHudRtv + 8, 2)) {
        Log("could not create the OpenXR HUD swapchain %ux%u; HUD stays in the eye images", w, h * copies);
        // Never used and never seen by the compositor (built and dropped under this one lock hold):
        // dropped without bumping chainGen, which would blank the compositor's current frame.
        DestroyChain(S.hud, true);
        S.hudValid = false;
        if (w != S.hudFailW || h != S.hudFailH) S.hudFailMask = 0;  // (another size: tried afresh)
        S.hudFailW = w, S.hudFailH = h;
        S.hudFailMask |= copies;
        return false;
    }
    S.hudImageH = h;
    S.hudCopies = copies;
    Log("OpenXR HUD swapchain created %ux%u (%u HUD image%s)", w, h * copies, copies, copies > 1 ? "s: as drawn, and the centre panel's" : "");
    return true;
}

// --- submitDepth (async): each eye's depth (depth.h) -------------------------------------------

// The depth swapchain format for a depth texture's format family (copies keep the family).
DXGI_FORMAT DepthSwapFormat(DXGI_FORMAT staging)
{
    switch (staging) {
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
    case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// A depth chain: the swapchain (written by copies) and S.sets staging textures like 'sd' (in COPY_SOURCE).
bool CreateDepthChain(Chain& c, DXGI_FORMAT swapFormat, const D3D12_RESOURCE_DESC& sd)
{
    c.isDepth = true;
    c.format = swapFormat;
    c.stagingFormat = sd.Format;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    for (int i = 0; i < S.sets; i++)
        if (FAILED(S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                     IID_PPV_ARGS(&c.staging[i]))))
            return false;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = swapFormat;
    ci.sampleCount = 1;
    ci.width = (uint32_t)sd.Width;
    ci.height = sd.Height;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(S.session, &ci, &c.handle));
    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainImages(c.handle, 0, &n, nullptr));
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(c.handle, n, &n, (XrSwapchainImageBaseHeader*)imgs.data()));
    for (uint32_t i = 0; i < n; i++) c.images.push_back(imgs[i].texture);
    c.w = (uint32_t)sd.Width;
    c.h = sd.Height;
    return !c.images.empty();
}

// Game thread: eye e's depth chain at the capture's size and format. Rebuilding one waits for the
// GPU (queued copies may use the old images) and never happens while the compositor uses the chains.
bool EnsureDepthChain(int e, const depth::Capture& cap)
{
    Chain& c = S.depthChain[e];
    const UINT w = (UINT)cap.desc.Width, h = cap.desc.Height;
    if (c.handle && c.w == w && c.h == h && c.stagingFormat == cap.desc.Format) return true;
    if (w == S.depthFailW && h == S.depthFailH && cap.desc.Format == S.depthFailFormat) return false;
    const DXGI_FORMAT want = DepthSwapFormat(cap.desc.Format);
    bool offered = false;
    for (int64_t f : S.swapFormats) offered |= want != DXGI_FORMAT_UNKNOWN && f == (int64_t)want;
    if (!offered) {
        Log("depth: the runtime offers no depth swapchain format %d (for the game's depth format family %d); no depth",
            (int)want, (int)cap.desc.Format);
        S.depthFailW = w, S.depthFailH = h, S.depthFailFormat = cap.desc.Format;
        return false;
    }
    // A first depth chain can be built while the compositor is mid-frame (the frame lock puts Present
    // there): it uses chains 4/5 only if they had a handle at its snapshot (step 1), and submits depth
    // only once both were written. Only replacing one must wait until the compositor is not using it.
    if (c.handle) {
        if (S.compUsingChains) return false;
        if (!WaitGpuIdle()) return false;
        std::lock_guard<std::mutex> chains(S.chainMtx);  // never while the compositor submits it
        S.chainGen++;
        DestroyChain(c, true);
        S.depthValid = false;
        for (Published& p : S.pub) p.depth = false;
        S.pairDepth[0] = S.pairDepth[1] = false;
    }
    if (!CreateDepthChain(c, want, cap.desc)) {
        // never seen by the compositor (built and dropped under this one lock hold)
        Log("depth: could not create the depth swapchain %ux%u (format %d); no depth at this size", w, h, (int)want);
        DestroyChain(c, true);
        S.depthFailW = w, S.depthFailH = h, S.depthFailFormat = cap.desc.Format;
        return false;
    }
    Log("OpenXR depth swapchain %d created %ux%u (format %d, %u images; the game's depth family %d)", e, w, h, (int)want,
        (unsigned)c.images.size(), (int)cap.desc.Format);
    return true;
}

// Game thread: the capture into eye e's depth staging texture of 'set' (on the game queue, after the
// engine's copy into the capture texture), and its depth info for the layer. False: no depth.
bool CopyDepth(int e, int set, const depth::Capture& cap, float& nearZ, float& farZ, XrRect2Di& rect)
{
    {
        // a copy texture of another device (the game changed devices) is never copied from
        ID3D12Device* dev = nullptr;
        const bool same = SUCCEEDED(cap.tex->GetDevice(IID_PPV_ARGS(&dev))) && dev == S.device;
        if (dev) dev->Release();
        if (!same) {
            static bool logged = false;
            if (!logged) Log("depth: the DLSS depth copy is on another D3D12 device than the bridge's; not submitted");
            logged = true;
            return false;
        }
    }
    if (!EnsureDepthChain(e, cap)) return false;
    Chain& c = S.depthChain[e];
    if (!c.staging[set]) return false;
    int a = S.allocIndex;
    S.allocIndex = (S.allocIndex + 1) % kAllocs;
    if (!WaitFence(S.fence, S.allocFence[a], S.fenceEvent)) return false;
    S.alloc[a]->Reset();
    S.cl->Reset(S.alloc[a], nullptr);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = c.staging[set];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    S.cl->ResourceBarrier(1, &b);
    S.cl->CopyResource(c.staging[set], cap.tex);  // (the capture texture rests in COPY_SOURCE)
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    S.cl->ResourceBarrier(1, &b);
    if (FAILED(S.cl->Close())) return false;
    // the compositor's copy out of this staging texture first (as for the eye images)
    if (S.cFence && c.stagingRead[set]) S.queue->Wait(S.cFence, c.stagingRead[set]);
    ID3D12CommandList* lists[] = {S.cl};
    S.queue->ExecuteCommandLists(1, lists);
    S.allocFence[a] = ++S.fenceValue;
    S.queue->Signal(S.fence, S.allocFence[a]);
    c.stagingWritten[set] = S.allocFence[a];
    // game units -> tracking-space metres (the eyes are worldScale game units per metre apart)
    const float ws = g_config.worldScale > 0 ? g_config.worldScale : 1.0f;
    nearZ = cap.nearZ / ws;
    farZ = cap.farZ / ws;
    rect = {{(int32_t)cap.x, (int32_t)cap.y}, {(int32_t)cap.w, (int32_t)cap.h}};
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("depth: eye depth %ux%u region (%u,%u) %ux%u, nearZ %.3f m, farZ %.3f m (%s, worldScale %.2f), minDepth 0, maxDepth 1",
            c.w, c.h, cap.x, cap.y, cap.w, cap.h, nearZ, farZ, nearZ > farZ ? "reversed-Z" : "standard Z", ws);
    }
    return true;
}

// --- spacewarp=2 (warp.h, docs/spacewarp.md) ---------------------------------------------------

constexpr double kSwMaxExtrap = 0.060;  // largest extrapolation (s): a longer hold shows as a hitch
constexpr float kSwMaxF = 3.0f;         // ... and in game frames
constexpr int kSwPlainHold = 90;        // pairs submitted plain after the last warped one (~2-3 s)

bool SameDevice(ID3D12Resource* r)
{
    ID3D12Device* dev = nullptr;
    const bool same = r && SUCCEEDED(r->GetDevice(IID_PPV_ARGS(&dev))) && dev == S.device;
    if (dev) dev->Release();
    return same;
}

// Game thread, a two-plane pair just drawn into staging set 'set': records on the game queue each
// eye's field pass (the plane's DLSS motion vectors minus the motion the head alone caused, from the
// plane's depth and this and the previous frame's eye poses). False (the pair is shown as without
// spacewarp: turnReprojection, depth) when an input is missing or implausible; why is logged when
// it changes. dtGame: the game frame interval (s), dtRaw: the same as measured; written: the field pass's game-queue fence value.
bool SpacewarpField(int set, const FrameRecord& rec, const mvec::Capture mc[2], const bool mhave[2],
                    const depth::Capture dc[2], const bool dhave[2], float& dtGame, double& dtRaw, UINT64& written)
{
    const SwPrev prev = S.swPrev;
    SwPrev& cur = S.swPrev;  // this frame is the next one's previous camera
    cur.valid = true;
    cur.frame = rec.frame;
    cur.time = rec.displayTime;
    cur.recenter = rec.recenter;  // (the one its camera was placed with: S.recenter may have changed since)
    cur.placed = rec.placed;
    cur.slot = rec.slot;
    for (int e = 0; e < 2; e++) {
        cur.pose[e] = rec.eyePose[e];
        memcpy(cur.tan[e], rec.planes.plane[e].tan, sizeof(cur.tan[e]));
    }
    dtGame = 0;
    dtRaw = 0;
    written = 0;
    auto scaleOk = [](const mvec::Capture& c) {
        return std::isfinite(c.scale[0]) && std::isfinite(c.scale[1]) && c.scale[0] != 0 && c.scale[1] != 0;
    };
    auto mapOk = [](const depth::Capture& c) {
        return c.valid && c.nearZ > 0 && c.farZ > 0 && std::isfinite(c.nearZ) && std::isfinite(c.farZ);
    };
    auto tanOk = [](const float t[4]) { return t[1] > t[0] && t[3] > t[2]; };
    const char* why = nullptr;
    if (!S.cQueue) why = "no compositor queue";
    else if (g_config.spacewarpIsolate == 2) why = "spacewarpIsolate=2 (test: no field pass)";
    else if (!mhave[0] || !mhave[1])
        why = "no new DLSS motion vectors for both planes (DLSS / DLAA through the displayPlanes=4 DLSS hook needed)";
    else if (!dhave[0] || !dhave[1]) why = "no new DLSS depth for both planes";
    else if (!mc[0].constsValid || !mc[1].constsValid) why = "the motion vector constants are not readable";
    else if (mc[0].reset == 1 || mc[1].reset == 1) why = "the engine reset its history (camera cut)";
    else if (mc[0].cameraMotion != 1 || mc[1].cameraMotion != 1) why = "the motion vectors do not include camera motion";
    else if (mc[0].mv3D == 1 || mc[1].mv3D == 1 || mc[0].ortho == 1 || mc[1].ortho == 1) why = "3D or orthographic motion vectors";
    else if (!scaleOk(mc[0]) || !scaleOk(mc[1])) why = "no usable mvecScale";
    else if (!mapOk(dc[0]) || !mapOk(dc[1])) why = "no usable depth mapping";
    else if (!SameDevice(mc[0].tex) || !SameDevice(mc[1].tex) || !SameDevice(dc[0].tex) || !SameDevice(dc[1].tex))
        why = "the captures are on another D3D12 device";
    else if (!prev.valid || prev.frame + 1 != rec.frame) why = "no previous two-plane frame to take the head motion out against";
    else if (memcmp(&prev.recenter, &rec.recenter, sizeof(XrPosef)) != 0) why = "recentred";
    else if (!tanOk(cur.tan[0]) || !tanOk(cur.tan[1]) || !tanOk(prev.tan[0]) || !tanOk(prev.tan[1])) why = "no plane projection";
    else {
        // the time the vectors span: measured between the two frames' camera placements (QPC), not
        // from their predicted display times (headset-frame steps: off after an overrun or a hitch);
        // lightly smoothed against scheduling jitter
        const double raw = Seconds(prev.placed, rec.placed);
        if (!(raw >= 0.004 && raw <= 0.15)) {
            why = "game frame interval outside 4..150 ms";
            S.swDtSmooth = 0;
        } else {
            const double sm = S.swDtSmooth > 0 ? S.swDtSmooth : raw;
            dtGame = (float)(0.75 * raw + 0.25 * sm);
            dtRaw = raw;
            S.swDtSmooth = 0.8 * sm + 0.2 * raw;
            S.swDtSum += raw;
            S.swDispSum += (double)(rec.displayTime - prev.time) * 1e-9;
            S.swDtN++;
        }
    }
    warp::FieldInputs in[2];
    const float ws = g_config.worldScale > 0 ? g_config.worldScale : 1.0f;
    auto comp = [](const XrVector3f& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : v.z; };
    for (int e = 0; e < 2 && !why; e++) {
        // current eye view -> previous eye view: rotation conj(qp) qc, translation conj(qp) (pc - pp),
        // in game units (worldScale game units per metre); OpenXR view axes (+x right, +y up, -z ahead)
        const XrQuaternionf qpInv = QConj(prev.pose[e].orientation);
        const XrQuaternionf r = QMul(qpInv, rec.eyePose[e].orientation);
        const XrVector3f& pc = rec.eyePose[e].position;
        const XrVector3f& pp = prev.pose[e].position;
        const XrVector3f t = QRot(qpInv, {pc.x - pp.x, pc.y - pp.y, pc.z - pp.z});
        const float angle = 2.0f * acosf(std::min(1.0f, fabsf(r.w)));
        if (angle > 0.35f || t.x * t.x + t.y * t.y + t.z * t.z > 0.25f * 0.25f) {
            why = "the head pose jumped between frames";
            break;
        }
        const XrVector3f col[3] = {QRot(r, {1, 0, 0}), QRot(r, {0, 1, 0}), QRot(r, {0, 0, 1})};
        warp::FieldInputs& f = in[e];
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) f.rel[i][j] = comp(col[j], i);
            f.rel[i][3] = comp(t, i) * ws;
        }
        f.mv = mc[e].tex;
        f.mvFormat = mc[e].desc.Format;
        f.mvRect[0] = mc[e].x, f.mvRect[1] = mc[e].y, f.mvRect[2] = mc[e].w, f.mvRect[3] = mc[e].h;
        f.mvTexW = (uint32_t)mc[e].desc.Width, f.mvTexH = mc[e].desc.Height;
        f.mvScale[0] = mc[e].scale[0], f.mvScale[1] = mc[e].scale[1];
        f.invalidValue = mc[e].invalidValue;
        f.depth = dc[e].tex;
        f.depthFormat = dc[e].desc.Format;
        f.depthRect[0] = dc[e].x, f.depthRect[1] = dc[e].y, f.depthRect[2] = dc[e].w, f.depthRect[3] = dc[e].h;
        f.invZ0 = 1.0f / dc[e].nearZ;  // (game units: depth.h's nearZ / farZ, before CopyDepth's metres)
        f.invZ1 = 1.0f / dc[e].farZ;
        f.farRaw = dc[e].nearZ > dc[e].farZ ? 0.0f : 1.0f;  // (reversed-Z: the far plane is depth 0)
        // (the far-plane value from the depth mapping must agree with Streamline's depthInverted)
        bool camOk = mc[e].depthInverted == 2 || ((mc[e].depthInverted == 1) == (dc[e].nearZ > dc[e].farZ));
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) camOk = camOk && std::isfinite(mc[e].clipToPrev[i][j]);
        f.camOk = camOk;
        memcpy(f.clipToPrev, mc[e].clipToPrev, sizeof(f.clipToPrev));
        memcpy(f.tanCur, cur.tan[e], sizeof(f.tanCur));
        memcpy(f.tanPrev, prev.tan[e], sizeof(f.tanPrev));
    }
    if (!why && !warp::Init(S.device, S.chainFormat, S.queue, S.cQueue)) why = "the warp passes are not available";
    if (!why) {
        int a = S.allocIndex;
        S.allocIndex = (S.allocIndex + 1) % kAllocs;
        if (!WaitFence(S.fence, S.allocFence[a], S.fenceEvent)) {
            why = "no free command allocator";
        } else {
            S.alloc[a]->Reset();
            S.cl->Reset(S.alloc[a], nullptr);
            const int slot = warp::TimerBegin(warp::kGame, S.cl);
            const bool recorded = warp::RecordField(S.cl, set, 0, in[0]) && warp::RecordField(S.cl, set, 1, in[1]);
            warp::TimerEnd(warp::kGame, S.cl, slot);
            if (FAILED(S.cl->Close()) || !recorded) {
                why = "recording the field pass failed";  // (a closed list never executed changes nothing)
            } else {
                // after the compositor's last warp out of this set (it reads the field with the images;
                // CopyToChain already made this queue wait for that: kept explicit here)
                const UINT64 read = std::max(S.eyes[0].stagingRead[set], S.eyes[1].stagingRead[set]);
                if (S.cFence && read) S.queue->Wait(S.cFence, read);
                ID3D12CommandList* lists[] = {S.cl};
                S.queue->ExecuteCommandLists(1, lists);
                S.allocFence[a] = ++S.fenceValue;
                S.queue->Signal(S.fence, S.allocFence[a]);
                written = S.allocFence[a];
                warp::TimerSubmitted(warp::kGame, slot, S.fence, written);
                static bool fieldLogged = false;
                if (!fieldLogged) {
                    fieldLogged = true;
                    // what this list touches: only our copies (rest in COPY_SOURCE, read as PIXEL_SHADER_RESOURCE
                    // and put back) and our field textures (shader read -> RENDER_TARGET -> back);
                    // no engine resource, recorded on our own list after the eye copies at Present
                    Log("spacewarp: field pass (game queue, own list at Present after the eye copies, set %d): plane 0 reads "
                        "vectors %p + depth %p, plane 1 vectors %p + depth %p (our copies: COPY_SOURCE -> PIXEL_SHADER_RESOURCE "
                        "-> COPY_SOURCE), writes our field textures; waits for compositor fence %llu",
                        set, (void*)mc[0].tex, (void*)dc[0].tex, (void*)mc[1].tex, (void*)dc[1].tex, (unsigned long long)read);
                }
                // guard: the four inputs are four distinct textures (a shared one would be overwritten by the other plane)
                static bool sharedLogged = false;
                if ((mc[0].tex == mc[1].tex || dc[0].tex == dc[1].tex || mc[0].tex == dc[0].tex || mc[1].tex == dc[1].tex ||
                     mc[0].tex == dc[1].tex || mc[1].tex == dc[0].tex) &&
                    !sharedLogged) {
                    sharedLogged = true;
                    Log("spacewarp: GUARD: the planes' vector / depth copies are not four distinct textures");
                }
            }
        }
    }
    // passing reasons keep the plain submission (kSwPlainHold); lasting ones (no vectors, no depth,
    // ...) end it at once, so turnReprojection and depth come back
    S.swWhyPassing = why && (strstr(why, "reset its history") || strstr(why, "head pose jumped") ||
                             strstr(why, "frame interval") || strstr(why, "previous two-plane") || !strcmp(why, "recentred"));
    const bool same = why == S.swWhy || (why && S.swWhy && !strcmp(why, S.swWhy));
    if (!same) {
        S.swWhy = why;
        if (S.swLogs < 40) {
            S.swLogs++;
            if (why) Log("spacewarp: not warping: %s (pairs shown as without spacewarp)", why);
            else
                Log("spacewarp: warping: vectors %ux%u (format %d), depth %ux%u, game frame %.1f ms%s", mc[0].w, mc[0].h,
                    (int)mc[0].desc.Format, dc[0].w, dc[0].h, dtGame * 1000.0f,
                    mc[0].jittered == 1 ? " (the vectors are jittered: the jitter is not taken out, sub-pixel)" : "");
            if (S.swLogs == 40) Log("spacewarp: no more state lines (the 10 s stats line keeps counting)");
        }
    }
    if (why) S.swPairsNo++, S.swLastWhy = why;
    else S.swPairs++;
    return !why;
}

// Compositor, under the lock: the staging set of the shown pair when it is to be warped again for
// this headset frame (no new pair due), else -1.
int SwRewarpSet()
{
    if (g_config.spacewarp != 2 || S.swShownSet < 0 || !S.showStereo) return -1;
    if (S.interp && S.swFull && g_config.spacewarpDebug != 1) return -1;  // (its own image is up: held until the next)
    const Published& p = S.pub[S.swShownSet];
    return p.valid && p.warp && p.seq == S.shownSeq ? S.swShownSet : -1;
}

// spacewarpInterp: what the headset frame displayed at 't' shows of the pair in 'set' (game frame n): the
// image f of the way from n-1 (in set 'prev') to n, or n's own (f = 1; why: no interpolation, for that reason).
struct InterpPlan {
    float       f = 1;
    int         prev = -1;
    const char* why = nullptr;
    double      delay = 0;  // the planned one (ns)
};

// Compositor, under the lock. f comes from display times (warp::InterpAt), so the steps are even in time
// also where a headset frame is missed or a pair is late.
InterpPlan PlanInterp(int set, XrTime t)
{
    InterpPlan o;
    Published& n = S.pub[set];
    if (!n.warp) {
        o.why = n.noField ? n.noField : "no motion field";
        return o;
    }
    for (int s = 0; s < S.sets; s++)
        if (s != set && S.pub[s].valid && S.pub[s].seq + 1 == n.seq && S.pub[s].frame + 1 == n.frame) o.prev = s;
    if (g_config.spacewarpIsolate == 1) o.why = "spacewarpIsolate=1 (test: no draw)";
    else if (o.prev < 0) o.why = "the game frame before is not there (not shown as a pair, or drawn over)";
    else if (!S.pub[o.prev].warp) o.why = "the game frame before has no motion field (start, camera cut, history reset)";
    else if (S.pub[o.prev].hud != n.hud) o.why = "the HUD moved between the eyes and its own layer";
    else if (!warp::CanInterp(o.prev, set, 0, S.chainFormat) || !warp::CanInterp(o.prev, set, 1, S.chainFormat))
        o.why = "the two motion fields do not match";
    if (o.why) {
        o.prev = -1;
        return o;
    }
    const double period = S.tickPeriod > 0 ? S.tickPeriod : 1e9 / 90;
    const bool paced = n.slotSpan > 0;
    // from n-1 to n: between their slots when paced, else as measured between the camera placements
    const double span = paced ? n.slotSpan * period : (double)n.dtGame * 1e9;
    if (!paced && n.showLag < 0) {  // shown as soon as it is ready: late by more or less the same each time
        const double late = std::clamp((double)(t - n.displayTime), 0.0, 1e8);
        S.swShowLag += (S.swShowLag > 0 ? 0.1 : 1.0) * (late - S.swShowLag);
        n.showLag = S.swShowLag;
    }
    const warp::InterpStep st = warp::InterpAt((double)(t - n.displayTime) - (paced ? 0.0 : n.showLag), span,
                                               paced ? n.slotN * period : 0.0, period);
    o.f = st.f;
    o.delay = st.delay;
    if (st.own) o.prev = -1;
    return o;
}

void BeginFrame()
{
    if (!S.running || S.frameBegun) return;
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    XrSession session = S.session;
    // Let the Lua thread keep running while we block on the compositor.
    S.mtx.unlock();
    LARGE_INTEGER w0 = Now();
    XrResult r = xrWaitFrame(session, &wi, &fs);
    LARGE_INTEGER w1 = Now();
    S.mtx.lock();
    S.tWait += Seconds(w0, w1);
    S.cur.wait = Seconds(w0, w1);
    if (XR_FAILED(r)) {
        Log("xrWaitFrame failed %d", r);
        return;
    }
    S.predictedTime = fs.predictedDisplayTime;
    S.predictedPeriod = fs.predictedDisplayPeriod;
    S.shouldRender = fs.shouldRender == XR_TRUE;
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    r = xrBeginFrame(S.session, &bi);
    if (XR_FAILED(r)) {
        Log("xrBeginFrame failed %d", r);
        return;
    }
    S.frameBegun = true;

    if (S.recenterPending) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        if (XR_SUCCEEDED(xrLocateSpace(S.view, S.local, S.predictedTime, &loc)) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
            (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            S.recenter = YawOnly(loc.pose);
            S.recenterPending = false;
            Log("recentred at (%.2f %.2f %.2f)", S.recenter.position.x, S.recenter.position.y,
                S.recenter.position.z);
        }
    }
}

void PollEvents()
{
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (S.instance && !rm::LoaderStuck() && xrPollEvent(S.instance, &ev) == XR_SUCCESS) {
        switch (ev.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto* e = (XrEventDataSessionStateChanged*)&ev;
            if (e->session != S.session) break;  // (of a session already destroyed, e.g. by the VR mode key)
            S.sessionState = e->state;
            Log("OpenXR session state %d", e->state);
            if (e->state == XR_SESSION_STATE_VISIBLE) S.visibleAt = Now();
            if (e->state == XR_SESSION_STATE_READY && S.vrOff) {
                // switched to the flat screen meanwhile: never begun (ApplyVrMode ends it)
            } else if (e->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (XR_SUCCEEDED(xrBeginSession(S.session, &bi))) {
                    S.running = true;
                    S.sessionRunAt = Now();
                    if (g_config.runtimeCentre) {
                        // the centre stays what it is: the runtime's at the first start, the current one after a flat switch
                        if (!S.centreLogged) Log("recentre: using the runtime's centre (SteamVR seated position)");
                        S.centreLogged = true;
                    } else {
                        Log("recentre: runtimeCentre=0, recentring to the head (old behaviour)");
                        S.recenterPending = true;
                    }
                    snprintf(S.status, sizeof(S.status), "running");
                }
            } else if (e->state == XR_SESSION_STATE_STOPPING) {
                ctl::CancelInput();  // no frames, so no controller input, until it runs again
                if (S.frameBegun) {
                    XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
                    fe.displayTime = S.predictedTime;
                    fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    xrEndFrame(S.session, &fe);
                    S.frameBegun = false;
                }
                xrEndSession(S.session);
                S.running = false;
                snprintf(S.status, sizeof(S.status), "headset idle");
            } else if (e->state == XR_SESSION_STATE_EXITING || e->state == XR_SESSION_STATE_LOSS_PENDING) {
                const bool ours = S.exitAt.QuadPart != 0;  // the VR mode key ended it (not the runtime)
                S.exitAt.QuadPart = 0;
                DestroySession();
                snprintf(S.status, sizeof(S.status), S.vrOff ? "off (flat screen)" : "session ended");
                // switched back to VR while it was ending: a new session at once
                S.nextInitAttempt = ours ? 0 : S.presentCount + 600;
                if (ours) Log("VR mode: OpenXR session ended%s", S.vrOff ? ", flat screen" : "");
            }
            break;
        }
        case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
            DestroySession();
            if (!rm::LoaderStuck()) xrDestroyInstance(S.instance);  // (else kept, leaked: see DestroySession)
            S.instance = XR_NULL_HANDLE;
            S.apiVersion = 0;
            S.hasCylinder = false;
            S.hasRenderModels = false;
            S.nextInitAttempt = S.presentCount + 600;
            break;
        case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
            if (((XrEventDataReferenceSpaceChangePending*)&ev)->referenceSpaceType != XR_REFERENCE_SPACE_TYPE_LOCAL) break;
            if (g_config.runtimeCentre) {
                // the user reset the seated position in SteamVR: that is the new centre
                S.recenter = XrPosef{{0, 0, 0, 1}, {0, 0, 0}};
                S.recenterPending = false;
                S.hudYawSet = false;
                Log("recentre: the runtime's centre changed; using it (SteamVR seated position)");
            } else {
                S.recenterPending = true;
            }
            break;
        case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
            ctl::OnProfileChanged(S.session);
            break;
        case XR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT:
            S.viewsChanged = true;  // (read again at the next Present: UpdateVrSize)
            Log("OpenXR: the runtime reports new recommended view sizes (views changed event)");
            break;
        case XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT:
            rm::Refresh();  // (queued by xrSyncActions: the controller models to enumerate again)
            break;
        default:
            break;
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// Copies the backbuffer into one image of 'chain'. Returns false if nothing was submitted.
enum class Mirror { None, Save, Restore };

bool EnsureMirror(ID3D12Resource* bb)
{
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    if (S.mirror) {
        D3D12_RESOURCE_DESC md = S.mirror->GetDesc();
        if (md.Width == bd.Width && md.Height == bd.Height && md.Format == bd.Format) return true;
        if (WaitGpuIdle()) S.mirror->Release();  // else leaked: queued copies may still use it
        S.mirror = nullptr;
        S.mirrorValid = false;
    }
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd = bd;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    rd.MipLevels = 1;
    rd.DepthOrArraySize = 1;
    rd.SampleDesc = {1, 0};
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (FAILED(S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&S.mirror)))) {
        S.mirror = nullptr;
        return false;
    }
    S.mirrorValid = false;
    return true;
}

void RecordMirror(ID3D12Resource* bb, Mirror mode)
{
    if (mode == Mirror::None || !S.mirror) return;
    if (mode == Mirror::Restore && !S.mirrorValid) return;
    bool save = mode == Mirror::Save;
    D3D12_RESOURCE_BARRIER b[2] = {};
    for (auto& x : b) {
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    }
    // the mirror rests in COPY_DEST between uses
    b[0].Transition.pResource = bb;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b[0].Transition.StateAfter = save ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.pResource = S.mirror;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    S.cl->ResourceBarrier(save ? 1 : 2, b);
    if (save)
        S.cl->CopyResource(S.mirror, bb);
    else
        S.cl->CopyResource(bb, S.mirror);
    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    S.cl->ResourceBarrier(save ? 1 : 2, b);
    if (save) S.mirrorValid = true;
}

// A HUD part's rectangle (HudRects) in pixels of a w x h overlay image: the same for its panel and
// for the cut-out in the centre panel's copy, so no pixel is on both or on neither.
struct HudPx { int32_t x0, y0, x1, y1; };
HudPx HudPartPixels(const HudRects& rects, int i, UINT w, UINT h)
{
    // rounded, so two rectangles sharing an edge share it in pixels too (no row or column on both)
    const float* r = rects.r[i];
    return {std::clamp((int32_t)lroundf(r[0] * (float)w), 0, (int32_t)w), std::clamp((int32_t)lroundf(r[1] * (float)h), 0, (int32_t)h),
            std::clamp((int32_t)lroundf(r[2] * (float)w), 0, (int32_t)w), std::clamp((int32_t)lroundf(r[3] * (float)h), 0, (int32_t)h)};
}
// a part with pixels gets its panel and its cut-out; one without has neither
bool HudPxShown(const HudPx& p) { return p.x1 > p.x0 && p.y1 > p.y0; }

// hud: 'bb' is the engine's UI overlay texture, already in a pixel-shader-readable state (the
// engine tracks its state: it is left as it is). hudMask (split HUD): the chain holds the overlay
// twice, one below the other: as it is, then with the mask's rectangles cut out.
bool CopyToChain(Chain& chain, ID3D12Resource* bb, DXGI_FORMAT bbFormat, bool sampleMarker = false,
                 Mirror mirror = Mirror::None, const CursorDraw* cursor = nullptr, UINT srcX = 0, UINT srcW = 0,
                 bool hud = false, const HudMask* hudMask = nullptr)
{
    // Async mode draws into the chain's staging texture and never calls OpenXR here: on some
    // runtimes (Quest via Steam Link) swapchain calls block until the next headset refresh, which
    // would pace the game to the headset. The compositor thread copies staging -> swapchain.
    // Sync mode writes the swapchain image directly.
    uint32_t idx = 0;
    if (!S.async) {
        LARGE_INTEGER a0 = Now();
        bool writable = AcquireWritable(chain, idx);
        S.tChainWait += Seconds(a0, Now());
        if (!writable) return false;
    }

    int a = S.allocIndex;
    S.allocIndex = (S.allocIndex + 1) % kAllocs;
    if (!WaitFence(S.fence, S.allocFence[a], S.fenceEvent)) {
        if (!S.async) HoldImage(chain, idx);  // unwritten: never release it
        return false;
    }
    S.alloc[a]->Reset();
    S.cl->Reset(S.alloc[a], nullptr);

    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    int markerSlot = -1;
    if (!hud && sampleMarker && S.readback && S.sampleCount < 8 && IsCalibFormat(bbFormat)) {
        markerSlot = S.nextSlot;
        S.nextSlot = (S.nextSlot + 1) % 8;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        S.cl->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = S.readback;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = (UINT64)markerSlot * kReadbackSlot;
        dst.PlacedFootprint.Footprint = {bbFormat, 1, 1, 1, 256};
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = bb;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_BOX box = {3, 3, 0, 4, 4, 1};
        S.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    if (!hud) S.cl->ResourceBarrier(1, &b);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = chain.rtvBase;
    rtv.ptr += (SIZE_T)idx * S.rtvInc;
    if (S.async) rtv = chain.stagingRtv[chain.writeSet];
    if (hud && hudMask) {
        const UINT ih = chain.h / 2;
        S.blit.Record(S.cl, bb, bbFormat, rtv, chain.w, ih, cursor, srcX, srcW, hud);
        S.blit.Record(S.cl, bb, bbFormat, rtv, chain.w, ih, cursor, srcX, srcW, hud, ih, hudMask);
    } else {
        S.blit.Record(S.cl, bb, bbFormat, rtv, chain.w, chain.h, cursor, srcX, srcW, hud);
    }

    if (!hud) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        S.cl->ResourceBarrier(1, &b);
        RecordMirror(bb, mirror);
    }
    if (FAILED(S.cl->Close())) {
        // recording failed (device lost): nothing was written
        if (!S.async) HoldImage(chain, idx);
        return false;
    }
    // Async: the compositor's copy out of this staging texture runs on its own queue; the game queue
    // waits for it on the GPU before drawing over it (never the CPU: that would pace the game)
    const int set = chain.writeSet;
    if (S.async && S.cFence && chain.stagingRead[set]) S.queue->Wait(S.cFence, chain.stagingRead[set]);
    ID3D12CommandList* lists[] = {S.cl};
    S.queue->ExecuteCommandLists(1, lists);
    S.allocFence[a] = ++S.fenceValue;
    S.queue->Signal(S.fence, S.allocFence[a]);
    if (S.async) chain.stagingWritten[set] = S.allocFence[a];
    if (markerSlot >= 0) S.samples[S.sampleCount++] = {S.presentCount, S.allocFence[a], markerSlot, bbFormat};

    if (!S.async) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(chain.handle, &ri);
    }
    return true;
}

// Frustum that the game renders for an eye given the backbuffer aspect, plus the matching
// setFovY / setProjectionOffset parameters. GIANTS builds its projection as
//   t = tan(fovY/2), w = t*aspect, left/right = 2w*offX -/+ w, bottom/top = 2t*offY -/+ t
// The frustum rendered for an eye on an image of the given aspect (width / height): the eye's field
// of view, centred when symmetricFrustum is on, widened in one direction to the image's aspect (the
// image is never stretched). t = tangents left, right, bottom, top; 'rendered' = the same as angles
// (what is submitted to OpenXR).
void FitTangents(const XrFovf& eye, float aspect, float t[4], XrFovf& rendered)
{
    float l = tanf(eye.angleLeft), r = tanf(eye.angleRight);
    float d = tanf(eye.angleDown), u = tanf(eye.angleUp);
    if (g_config.symmetricFrustum) {
        // Centred frustum enclosing the eye's field of view. Some screen-space effects rebuild
        // positions assuming a centred projection; costs some extra pixels at the edges.
        float h = std::max(r, -l), v = std::max(u, -d);
        l = -h, r = h, d = -v, u = v;
    }
    float cx = 0.5f * (r + l), cy = 0.5f * (u + d);
    float halfH = std::max(0.5f * (u - d), 0.5f * (r - l) / aspect);
    float halfW = halfH * aspect;
    t[0] = cx - halfW, t[1] = cx + halfW, t[2] = cy - halfH, t[3] = cy + halfH;
    rendered.angleLeft = atanf(t[0]);
    rendered.angleRight = atanf(t[1]);
    rendered.angleDown = atanf(t[2]);
    rendered.angleUp = atanf(t[3]);
}

// The eye's field of view, for the game window's VR size: the frustum the game renders for an eye
// (centred with symmetricFrustum) spans more than the eye's own, which the recommended size covers,
// so the same pixel density over it needs that much more. Caller holds S.mtx.
void NoteFov(const XrFovf& raw)
{
    const float l = tanf(raw.angleLeft), r = tanf(raw.angleRight), d = tanf(raw.angleDown), u = tanf(raw.angleUp);
    const float sw = g_config.symmetricFrustum ? 2.0f * std::max(r, -l) : r - l;
    const float sh = g_config.symmetricFrustum ? 2.0f * std::max(u, -d) : u - d;
    S.recScale[0] = sw / std::max(1e-4f, r - l);
    S.recScale[1] = sh / std::max(1e-4f, u - d);
    S.recScaleKnown = true;
}

// The HUD is shown on its own layer (two-plane frames with the HUD layer), not inside the eye images.
// Temporary states (latency calibration) are left out: the window size would follow them. Caller
// holds S.mtx.
bool HudOnOwnLayer()
{
    // (the engine's overlay code found, not whether this frame's overlay was: that changes in play)
    return PlanesMode() && g_config.hudLayer && HudSitesFound() && S.lag == 0;
}

// The game window's size for the headset (the runtime's recommended pixel density over the rendered
// frusta): two-plane frames both eyes side by side in one frame, else one eye per frame. The HUD drawn
// inside the eye images is laid out for the UI's shape (UiSize) and stretched over the image: then
// each eye's image gets the UI's shape, its shorter side grown (the frustum widens to it, FitTangents),
// so the HUD keeps its shape and the eye keeps at least the recommended density. Caller holds S.mtx.
void VrTargetSize(UINT& w, UINT& h)
{
    float ew = S.recW * S.recScale[0], eh = S.recH * S.recScale[1];
    UINT uw, uh;
    const bool planes = PlanesMode();
    if (!HudOnOwnLayer() && UiSize(uw, uh) && ew > 0 && eh > 0) {
        // (at most 2.4:1, e.g. an old VR size saved as the game's resolution, or a 32:9 monitor)
        const float ui = std::clamp((float)uw / (float)uh, 0.5f, 2.4f);
        if (ew / eh < ui) ew = eh * ui;
        else eh = ew / ui;
    }
    // within the runtime's largest image and D3D12's largest texture (both sides scaled alike)
    const float limW = (float)std::min(S.maxW ? S.maxW : 16384u, 16384u) / (planes ? 2.0f : 1.0f);
    const float limH = (float)std::min(S.maxH ? S.maxH : 16384u, 16384u);
    const float fit = std::min({1.0f, limW / std::max(1.0f, ew), limH / std::max(1.0f, eh)});
    w = ((UINT)(ew * fit) + 7) & ~7u;
    h = ((UINT)(eh * fit) + 7) & ~7u;
    w = std::min(w, (UINT)limW & ~7u);
    h = std::min(h, (UINT)limH & ~7u);
    if (planes) w *= 2;
}

// The image's shape over the UI's: the menus and HUD are laid out for the game's start size
// (UiSize: main.lua reads it once) and drawn stretched over whatever size the game renders at. A
// panel showing a w x h image is made that much taller per pixel, so the UI keeps its own shape.
float UiStretch(UINT w, UINT h)
{
    UINT uw, uh;
    if (!w || !h || !UiSize(uw, uh)) return 1.0f;
    return std::clamp(((float)w / (float)h) / ((float)uw / (float)uh), 0.25f, 4.0f);
}

void ComputeProjection(const XrFovf& eye, float aspect, EyeView& out, XrFovf& rendered)
{
    float l = tanf(eye.angleLeft), r = tanf(eye.angleRight);
    float d = tanf(eye.angleDown), u = tanf(eye.angleUp);
    static ULONGLONG lastLog = 0;
    if (GetTickCount64() - lastLog > 10000) {
        lastLog = GetTickCount64();
        Log("eye fov (deg): left %.1f right %.1f up %.1f down %.1f; symmetric=%d", eye.angleLeft * 57.2958f,
            eye.angleRight * 57.2958f, eye.angleUp * 57.2958f, eye.angleDown * 57.2958f, g_config.symmetricFrustum);
        if (g_config.symmetricFrustum && S.recW && S.recH) {
            // window size giving the runtime's recommended pixel density over the centred frustum
            float hw = 2.0f * std::max(r, -l) / (r - l), hh = 2.0f * std::max(u, -d) / (u - d);
            UINT w = ((UINT)(S.recW * hw) + 7) & ~7u, h = ((UINT)(S.recH * hh) + 7) & ~7u;
            Log("  recommended render size for the centred frustum: %ux%u (current %ux%u)", w, h, S.bbW, S.bbH);
        }
    }
    float t[4];
    FitTangents(eye, aspect, t, rendered);
    float halfW = 0.5f * (t[1] - t[0]), halfH = 0.5f * (t[3] - t[2]);
    out.fovY = 2.0f * atanf(halfH);
    out.offX = 0.5f * (t[1] + t[0]) / (2.0f * halfW);
    out.offY = 0.5f * (t[3] + t[2]) / (2.0f * halfH);
}

// Debug: writes the backbuffer (half resolution) to x64\fs25vr_dump_<frame>_eye<n>.bmp. Stalls the GPU.
void DumpBackbuffer(ID3D12Resource* bb, int eye)
{
    D3D12_RESOURCE_DESC d = bb->GetDesc();
    if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM && d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return;
    UINT w = (UINT)d.Width, h = d.Height;
    UINT pitch = (w * 4 + 255) & ~255u;
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)pitch * h;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buf = nullptr;
    if (FAILED(S.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&buf))))
        return;
    int a = S.allocIndex;
    S.allocIndex = (S.allocIndex + 1) % kAllocs;
    if (!WaitFence(S.fence, S.allocFence[a], S.fenceEvent)) {
        buf->Release();
        return;
    }
    S.alloc[a]->Reset();
    S.cl->Reset(S.alloc[a], nullptr);
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = bb;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    S.cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {d.Format, w, h, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    S.cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    S.cl->ResourceBarrier(1, &b);
    if (FAILED(S.cl->Close())) {  // recording failed (device lost): nothing was submitted
        buf->Release();
        return;
    }
    ID3D12CommandList* lists[] = {S.cl};
    S.queue->ExecuteCommandLists(1, lists);
    S.allocFence[a] = ++S.fenceValue;
    S.queue->Signal(S.fence, S.allocFence[a]);
    if (!WaitGpuIdle()) {
        // the copy may not have run (or may still be writing): never read the buffer or free it
        Log("dump: frame %llu eye %d skipped, GPU did not finish", (unsigned long long)S.presentCount, eye);
        return;
    }

    BYTE* p = nullptr;
    if (SUCCEEDED(buf->Map(0, nullptr, (void**)&p))) {
        UINT ow = w / 2, oh = h / 2;
        wchar_t name[MAX_PATH];
        swprintf(name, MAX_PATH, L"%sfs25vr_dump_%llu_eye%d.bmp", ModuleDir().c_str(),
                 (unsigned long long)S.presentCount, eye);
        if (FILE* f = _wfopen(name, L"wb")) {
            BITMAPFILEHEADER fh = {0x4D42, 0, 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER)};
            BITMAPINFOHEADER ih = {sizeof(ih), (LONG)ow, -(LONG)oh, 1, 32, BI_RGB};
            fh.bfSize = fh.bfOffBits + ow * oh * 4;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            std::vector<BYTE> row(ow * 4);
            bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
            for (UINT y = 0; y < oh; y++) {
                const BYTE* srow = p + (size_t)(y * 2) * pitch;
                for (UINT x = 0; x < ow; x++) {
                    const BYTE* px = srow + x * 8;
                    row[x * 4 + 0] = rgba ? px[2] : px[0];
                    row[x * 4 + 1] = px[1];
                    row[x * 4 + 2] = rgba ? px[0] : px[2];
                    row[x * 4 + 3] = 255;
                }
                fwrite(row.data(), row.size(), 1, f);
            }
            fclose(f);
            Log("dump: wrote frame %llu eye %d", (unsigned long long)S.presentCount, eye);
        }
        buf->Unmap(0, nullptr);
    }
    buf->Release();
}

// ---------------------------------------------------------------------------------------------
// two-plane stereo (displayPlanes=4)

// Normalised average of two orientations along the shortest arc.
XrQuaternionf QAverage(const XrQuaternionf& a, XrQuaternionf b)
{
    if (a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0) b = {-b.x, -b.y, -b.z, -b.w};
    XrQuaternionf q{a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
    float n = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-6f) return a;
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}

// GetView for a two-plane frame: ONE xrLocateViews gives both eyes for one display time (one head
// pose, like a stereo camera); the camera goes to the head pose between them and each display plane
// adds its eye's pose relative to it (BeginStereoFrame). Caller holds S.mtx.
bool GetHeadView(uint64_t target, EyeView& out)
{

    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = S.predictedTime + (XrTime)(S.lag + (S.async ? 1 : 0)) * S.predictedPeriod;
    // frame lock: the pair is shown exactly lockD headset frames after this frame's slot (the age
    // is measured from here, so it includes presentLag)
    const bool paced = S.lockOn && S.slot >= 0;
    const int64_t lockTarget = paced ? S.slot + S.lockD : -1;
    if (paced) li.displayTime = TickPdt(lockTarget);
    li.space = S.local;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(xrLocateViews(S.session, &li, &vs, 2, &n, views)) || n != 2) return false;
    if (!(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;

    if (g_config.debugEyeCant != 0) {
        // Test of the canted-display path on any headset: each eye turned outward about its own up
        // axis, both for rendering and in the submitted pose, so the image must still look right
        // (with less overlap). A wrong rotation convention shows as double vision.
        for (int e = 0; e < 2; e++) {
            float a = (e == 0 ? 0.5f : -0.5f) * g_config.debugEyeCant / 57.2958f;  // left eye turns left (+Y)
            views[e].pose.orientation = QMul(views[e].pose.orientation, {0, sinf(a), 0, cosf(a)});
        }
    }
    FrameRecord& rec = S.ring[target % kRing];
    rec = FrameRecord{};
    rec.frame = target;
    rec.both = true;
    rec.slot = paced ? S.slot : -1;
    rec.target = lockTarget;
    rec.displayTime = li.displayTime;
    rec.recenter = S.recenter;
    rec.placed = Now();
    for (int e = 0; e < 2; e++) {
        rec.eyePose[e] = views[e].pose;
        rec.eyeFov[e] = views[e].fov;
    }
    NoteFov(views[0].fov);  // (the window's VR size, UpdateVrSize)
    const XrVector3f& a = views[0].pose.position;
    const XrVector3f& b = views[1].pose.position;
    rec.pose.position = {0.5f * (a.x + b.x), 0.5f * (a.y + b.y), 0.5f * (a.z + b.z)};
    rec.pose.orientation = QAverage(views[0].pose.orientation, views[1].pose.orientation);

    // the camera's own field of view (anything in the engine that reads it, e.g. LOD): vertical,
    // enclosing both eyes; the planes override the projection itself
    float up = std::max(tanf(views[0].fov.angleUp), tanf(views[1].fov.angleUp));
    float down = std::max(-tanf(views[0].fov.angleDown), -tanf(views[1].fov.angleDown));
    out.fovY = 2.0f * atanf(std::max(up, down));
    out.offX = out.offY = 0;

    XrPosef p = PoseCompose(PoseInverse(S.recenter), rec.pose);
    float s = g_config.worldScale;
    out.eye = 0;
    out.pos[0] = p.position.x * s;
    out.pos[1] = p.position.y * s;
    out.pos[2] = p.position.z * s;
    out.quat[0] = p.orientation.x;
    out.quat[1] = p.orientation.y;
    out.quat[2] = p.orientation.z;
    out.quat[3] = p.orientation.w;
    out.frame = target;
    out.second = false;
    rec.headView = out;
    S.cached = out;
    S.cachedFrame = target;
    return true;
}

// The two planes' views for a committed two-plane frame: eye poses relative to the head pose, each
// eye's frustum fitted to its plane, and one culling frustum enclosing both. Caller holds S.mtx.
void BuildStereoFrame(FrameRecord& rec, uint32_t bbW, uint32_t bbH, StereoFrame& f)
{
    f = StereoFrame{};
    const uint32_t half = bbW / 2;  // equal halves side by side (an odd last column stays unused)
    const XrPosef invHead = PoseInverse(rec.pose);
    const float s = g_config.worldScale;
    XrQuaternionf rel[2];
    XrVector3f relPos[2];
    float recScale[2] = {1, 1};
    for (int e = 0; e < 2; e++) {
        StereoPlane& pl = f.plane[e];
        pl.x = e == 0 ? 0 : half;
        pl.w = half;
        pl.h = bbH;
        XrPosef r = PoseCompose(invHead, rec.eyePose[e]);
        rel[e] = r.orientation;
        relPos[e] = {r.position.x * s, r.position.y * s, r.position.z * s};
        pl.pos[0] = relPos[e].x, pl.pos[1] = relPos[e].y, pl.pos[2] = relPos[e].z;
        pl.quat[0] = r.orientation.x, pl.quat[1] = r.orientation.y;
        pl.quat[2] = r.orientation.z, pl.quat[3] = r.orientation.w;
        XrFovf rendered;
        const XrFovf& raw = rec.eyeFov[e];
        FitTangents(raw, (float)pl.w / (float)pl.h, pl.tan, rendered);
        if (e == 0) {
            // the frustum's span before fitting it to the plane / the eye's own span (which the
            // runtime's recommended size covers): independent of the current plane shape
            float l = tanf(raw.angleLeft), r = tanf(raw.angleRight), d = tanf(raw.angleDown), u = tanf(raw.angleUp);
            float sw = g_config.symmetricFrustum ? 2.0f * std::max(r, -l) : r - l;
            float sh = g_config.symmetricFrustum ? 2.0f * std::max(u, -d) : u - d;
            recScale[0] = sw / std::max(1e-4f, r - l);
            recScale[1] = sh / std::max(1e-4f, u - d);
        }
        rec.eyeFov[e] = rendered;  // submitted with the image
    }

    // Culling frustum in head axes: the tangents of every eye frustum edge (eye rotation applied),
    // then the apex moved back (+Z) until both eye positions are inside. A cone that contains a
    // point and all of that point's ray directions contains that point's whole frustum. Depth: an
    // eye's far corner (eye + far * d, d = (tx, ty, -1) rotated) lies at head depth far * -d.z plus
    // the eye's own depth, which a rotated eye makes more than far: the display hook scales the
    // culling far distance by cullFarScale and adds cullFarAdd. The near plane, measured from the
    // apex behind the eyes, is nearer than the eyes' own (conservative).
    // The near distance is scaled by the smallest such forward component: an eye's near corner lies
    // at head depth (from the apex) >= near * -d.z, as the apex is behind both eyes.
    constexpr float kMinFwd = 0.001f;  // tangent 1000
    float maxFwd = 1.0f, minFwd = 1.0f;
    float t[4] = {1e9f, -1e9f, 1e9f, -1e9f};
    for (int e = 0; e < 2; e++) {
        const float* et = f.plane[e].tan;
        for (int i = 0; i < 4; i++) {
            XrVector3f d = QRot(rel[e], {et[i & 1], et[2 + (i >> 1)], -1.0f});
            float fwd = -d.z;
            maxFwd = std::max(maxFwd, fwd);
            if (fwd < kMinFwd) {
                // an edge at or beyond ~89.9 degrees off the head's forward axis: no frustum holds
                // it (BeginStereoFrame then falls back to alternating eyes)
                f.cullClipped = true;
                fwd = kMinFwd;
            }
            minFwd = std::min(minFwd, fwd);
            t[0] = std::min(t[0], d.x / fwd), t[1] = std::max(t[1], d.x / fwd);
            t[2] = std::min(t[2], d.y / fwd), t[3] = std::max(t[3], d.y / fwd);
        }
    }
    t[0] = std::min(t[0], -0.01f), t[1] = std::max(t[1], 0.01f);
    t[2] = std::min(t[2], -0.01f), t[3] = std::max(t[3], 0.01f);
    float back = 0;
    for (int e = 0; e < 2; e++) {
        const XrVector3f& q = relPos[e];
        // forward distance from the apex (0,0,back) to q is back - q.z; need t0 <= q.x/(back-q.z) <= t1
        back = std::max(back, q.z + (q.x < 0 ? q.x / t[0] : q.x / t[1]));
        back = std::max(back, q.z + (q.y < 0 ? q.y / t[2] : q.y / t[3]));
    }
    f.cullPos[0] = 0, f.cullPos[1] = 0, f.cullPos[2] = back;
    memcpy(f.cullTan, t, sizeof(t));
    f.cullFarScale = maxFwd;
    f.cullNearScale = minFwd;
    float eyeDepth = 0;
    for (int e = 0; e < 2; e++) eyeDepth = std::max(eyeDepth, -relPos[e].z);
    f.cullFarAdd = back + eyeDepth;

    static ULONGLONG lastLog = 0;
    if (GetTickCount64() - lastLog > 10000) {
        lastLog = GetTickCount64();
        for (int e = 0; e < 2; e++) {
            const StereoPlane& pl = f.plane[e];
            float angle = 2.0f * acosf(std::min(1.0f, fabsf(pl.quat[3]))) * 57.2958f;
            Log("two-plane eye %d: offset %.1f %.1f %.1f mm, rotation %.2f deg, tangents l %.4f r %.4f b %.4f t %.4f, plane %u,0 %ux%u",
                e, pl.pos[0] * 1000, pl.pos[1] * 1000, pl.pos[2] * 1000, angle, pl.tan[0], pl.tan[1], pl.tan[2],
                pl.tan[3], pl.x, pl.w, pl.h);
        }
        Log("two-plane cull frustum: apex +%.1f mm back, tangents l %.4f r %.4f b %.4f t %.4f, near x%.4f, far x%.4f + %.1f mm",
            back * 1000, t[0], t[1], t[2], t[3], f.cullNearScale, f.cullFarScale, f.cullFarAdd * 1000);
        if (S.recW && S.recH) {
            // backbuffer giving the runtime's recommended pixel density over the rendered frusta
            UINT w = ((UINT)(S.recW * recScale[0]) + 7) & ~7u, h = ((UINT)(S.recH * recScale[1]) + 7) & ~7u;
            Log("  recommended game resolution for two planes: %ux%u (current %ux%u)", 2 * w, h, bbW, bbH);
        }
    }
}

// The runtime's recommended eye size (xrEnumerateViewConfigurationViews: needs only the system).
bool QueryRecommended(UINT& w, UINT& h)
{
    if (!S.instance || S.system == XR_NULL_SYSTEM_ID) return false;
    XrViewConfigurationView views[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t n = 0;
    if (XR_FAILED(xrEnumerateViewConfigurationViews(S.instance, S.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2,
                                                    &n, views)) || n < 1)
        return false;
    w = views[0].recommendedImageRectWidth;
    h = views[0].recommendedImageRectHeight;
    S.maxW = views[0].maxImageRectWidth;
    S.maxH = views[0].maxImageRectHeight;
    return w && h;
}

void PublishVrSize(UINT w, UINT h, bool exact)
{
    S.vrSizeW = w;
    S.vrSizeH = h;
    S.vrSizeExact = exact;
    S.vrCandW = S.vrCandH = 0;
    Log("VR window size: %ux%u from the recommended eye size %ux%u%s (displayPlanes=%d)", w, h, S.recW, S.recH,
        exact ? "" : ", an estimate until the field of view is known", g_config.displayPlanes);
    SetVrSize(w, h);
}

// Before a session (TryInit): the headset's size for the game window, published to the window
// (SetVrSize), which then makes FlatDisplayBusy wait for the engine. Nothing if no headset answers
// yet (InitSession reports it).
void PrepareVrWindow()
{
    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys = XR_NULL_SYSTEM_ID;
    if (XR_FAILED(xrGetSystem(S.instance, &sgi, &sys))) return;
    S.system = sys;
    UINT w, h;
    if (!QueryRecommended(w, h)) return;
    if (S.recW && (w != S.recW || h != S.recH))
        Log("headset resolution changed: %ux%u -> %ux%u per eye (since the last session)", S.recW, S.recH, w, h);
    S.recW = w;
    S.recH = h;
    S.viewsQueryAt = GetTickCount64();
    UINT tw, th;
    VrTargetSize(tw, th);
    if (tw != S.vrSizeW || th != S.vrSizeH || S.vrSizeExact != S.recScaleKnown) PublishVrSize(tw, th, S.recScaleKnown);
}

// Every Present while a session is open (game thread, under the state lock): the recommended size
// again every 2 s and at the runtime's views-changed event (SteamVR's resolution setting), and the
// window's VR size from it. A changed size is applied once it has been stable for 1 s with the
// session focused (the setting moves in steps, on the dashboard); the first one with the located
// field of view at once. The engine follows the window, and the swapchains follow the engine's
// size (EnsureSwapchains); upscaler.cpp WatchUpscalerTargets makes the upscaler follow too.
void UpdateVrSize()
{
    if (!S.session || S.vrOff || S.fatal || !S.recW || !S.recH) return;
    if (!S.recScaleKnown && S.running && S.local && S.predictedTime) {
        // the field of view from the session's first frames (the menus locate no views), so the
        // exact size follows the estimate at once instead of at the first VR view (a mission)
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = S.predictedTime;
        li.space = S.local;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t n = 0;
        if (XR_SUCCEEDED(xrLocateViews(S.session, &li, &vs, 2, &n, views)) && n == 2 &&
            (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
            NoteFov(views[0].fov);
    }
    const ULONGLONG now = GetTickCount64();
    if (S.viewsChanged.exchange(false) || now - S.viewsQueryAt >= 2000) {
        S.viewsQueryAt = now;
        UINT w, h;
        if (QueryRecommended(w, h) && (w != S.recW || h != S.recH)) {
            Log("headset resolution changed: %ux%u -> %ux%u per eye (during the session; views changed event %s)", S.recW,
                S.recH, w, h, S.hasViewsChange ? "enabled" : "not offered");
            S.recW = w;
            S.recH = h;
        }
    }
    UINT w, h;
    VrTargetSize(w, h);
    static bool waitLogged = false;
    if (w == S.vrSizeW && h == S.vrSizeH) {
        S.vrCandW = S.vrCandH = 0;
        waitLogged = false;
        if (S.recScaleKnown) S.vrSizeExact = true;
        return;
    }
    if (!S.vrSizeExact && S.recScaleKnown) {
        PublishVrSize(w, h, true);
        return;
    }
    if (w != S.vrCandW || h != S.vrCandH) {
        S.vrCandW = w;
        S.vrCandH = h;
        S.vrCandSince = now;
        return;
    }
    // not while the session is unfocused (SteamVR's dashboard: its resolution slider sends a stream
    // of changes): the 1 s starts once the game has the focus again
    if (S.sessionState != XR_SESSION_STATE_FOCUSED) {
        if (!waitLogged) Log("VR window size: %ux%u waits until the session is focused again (dashboard open?)", w, h);
        waitLogged = true;
        S.vrCandSince = now;
        return;
    }
    waitLogged = false;
    if (now - S.vrCandSince >= 1000) {
        Log("VR window size: %ux%u -> %ux%u (stable for 1 s)", S.vrSizeW, S.vrSizeH, w, h);
        PublishVrSize(w, h, true);
    }
}

bool TryInit()
{
    if (S.fatal || S.vrOff || !S.device || !S.queue) return false;
    if (FlatDisplayBusy()) return false;  // the window is still on its way back from the flat screen
    if (S.presentCount < S.nextInitAttempt) return false;
    S.nextInitAttempt = S.presentCount + 300;
    if (!InitGpu()) {
        Log("GPU objects could not be created");
        S.fatal = true;
        return false;
    }
    if (!S.instance && !InitInstance()) return false;
    if (!S.session) {
        // the game window goes to the headset's size first; the session waits for the engine to
        // follow (3 s at most), so its first frames already have the VR size
        PrepareVrWindow();
        if (FlatDisplayBusy()) {
            S.nextInitAttempt = 0;
            return false;
        }
    }
    if (!S.session && !InitSession()) {
        if (S.session) DestroySession();
        return false;
    }
    return true;
}

// VR mode (#10), game thread: ends the session at once (the runtime did not end it, or it never
// ran), keeping the instance. 'lock' holds S.mtx exactly once (StopCompositor releases it while the
// thread drains). False: it could not be ended safely, VR is off for the rest of the run (fatal).
bool EndSessionNow(std::unique_lock<std::recursive_mutex>& lock, const char* why)
{
    S.exitAt.QuadPart = 0;
    if (S.async && S.compAlive && !StopCompositor(lock)) {
        Log("VR is off for this session: the compositor thread did not stop (flat screen)");
        S.fatal = true;
        return false;
    }
    if (!S.session) return true;  // (ended by the compositor's events while it drained)
    ctl::CancelInput();
    if (S.frameBegun) {  // (sync: the frame begun at the last Present)
        XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
        fe.displayTime = S.predictedTime;
        fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        xrEndFrame(S.session, &fe);
        S.frameBegun = false;
    }
    if (!WaitGpuIdle()) {
        Log("VR is off for this session: the GPU did not finish the VR copies (flat screen)");
        S.fatal = true;
        return false;
    }
    DestroySession();
    snprintf(S.status, sizeof(S.status), S.vrOff ? "off (flat screen)" : "session ended");
    if (!S.vrOff) S.nextInitAttempt = 0;
    Log(S.fatal ? "VR mode: OpenXR session abandoned (%s); VR is off for this run" : "VR mode: OpenXR session destroyed (%s)", why);
    return true;
}

// VR mode (#10), game thread at Present, under the state lock: applies the mod's pending request.
// Flat: the running session is asked to exit (xrRequestExitSession; the session events end and
// destroy it, as when the runtime ends it), and no session is created until VR is switched on
// again. The instance stays. A session not running, or one the runtime does not end within 3 s,
// is ended at once. VR: a new session at this Present (TryInit).
void ApplyVrMode(std::unique_lock<std::recursive_mutex>& lock)
{
    if (!S.vrOffInit) {
        S.vrOffInit = true;
        if (!g_config.startInVr) {
            S.vrOff = true;
            snprintf(S.status, sizeof(S.status), "off (flat screen)");
            Log("VR mode: starting on the flat screen (startInVr=0); the VR mode key starts VR");
        }
    }
    const int want = S.vrWant.exchange(-1);
    if (want == 0 && !S.vrOff) {
        S.vrOff = true;
        // input is cancelled by the STOPPING handler (compositor thread) or EndSessionNow (compositor
        // stopped); controller state belongs to the compositor, so not here
        Log("VR mode: switch to the flat screen requested");
        if (S.fatal) {
            // VR is already off for good; its objects may still be in use by a stuck thread or GPU
            Log("VR mode: flat screen (VR was already off for this run)");
        } else if (!S.session) {
            snprintf(S.status, sizeof(S.status), "off (flat screen)");
            Log("VR mode: flat screen (no OpenXR session was open)");
        } else if (S.running) {
            const XrResult r = xrRequestExitSession(S.session);
            if (XR_SUCCEEDED(r)) {
                S.exitAt = Now();
                Log("VR mode: OpenXR session exit requested");
            } else {
                Log("VR mode: xrRequestExitSession failed (%d), ending the session now", r);
                EndSessionNow(lock, "exit request failed");
            }
        } else {
            EndSessionNow(lock, "it was not running");
        }
    } else if (want == 1 && S.vrOff) {
        S.vrOff = false;
        Log("VR mode: switch to VR requested");
        if (S.fatal) {
            Log("VR mode: VR cannot start again in this run (see the earlier lines); flat screen");
        } else if (!S.session) {
            S.nextInitAttempt = 0;
            snprintf(S.status, sizeof(S.status), "starting");
        }
        // (a session still ending: a new one once it has ended, see the EXITING event)
    }
    if (!S.fatal && S.session && S.exitAt.QuadPart && Seconds(S.exitAt, Now()) > 3.0) {
        Log("VR mode: the runtime did not end the session within 3 s");
        EndSessionNow(lock, "exit timed out");
    }
    // the player's flat window (flatDisplay: their display settings) once the session is gone, so no VR frame is copied
    // from a backbuffer the engine is resizing; the engine follows the window (repeats are no-ops)
    // VR on: the window at the headset's size (SetVrSize, published by TryInit before the session, which waits for it);
    // repeated every frame until the window took the request
    // VR off for the run (fatal, e.g. no GPU objects): the flat state too, even before any state was given
    if (S.fatal || (S.vrOff && !S.session)) FlatDisplay(true);
    else if (!S.vrOff) FlatDisplay(false);
}

} // namespace

namespace vr {

// Read-only GPU scheduling facts for the dashboard / slow-session diagnostics: the game queue's
// priority, hardware-accelerated GPU scheduling (HAGS) and the GPU scheduling priority class of
// this process and of SteamVR's compositor. Nothing is changed. Once per new queue.
void LogGpuScheduling(ID3D12CommandQueue* queue, ID3D12Device* dev)
{
    const D3D12_COMMAND_QUEUE_DESC qd = queue->GetDesc();
    char hags[64] = "unknown";
    char ours[32] = "unknown", comp[48] = "not running";
    // D3DKMT (gdi32), declared here: d3dkmthk.h needs the WDK's NTSTATUS setup
    struct OpenFromLuid { LUID luid; UINT hAdapter; };
    struct QueryInfo { UINT hAdapter; int type; void* data; UINT size; };
    struct CloseInfo { UINT hAdapter; };
    using PfnOpen = LONG(APIENTRY*)(OpenFromLuid*);
    using PfnQuery = LONG(APIENTRY*)(const QueryInfo*);
    using PfnClose = LONG(APIENTRY*)(const CloseInfo*);
    using PfnPrio = LONG(APIENTRY*)(HANDLE, int*);
    HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
    if (!gdi) gdi = LoadLibraryW(L"gdi32.dll");
    auto open = gdi ? (PfnOpen)GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid") : nullptr;
    auto query = gdi ? (PfnQuery)GetProcAddress(gdi, "D3DKMTQueryAdapterInfo") : nullptr;
    auto close = gdi ? (PfnClose)GetProcAddress(gdi, "D3DKMTCloseAdapter") : nullptr;
    auto prio = gdi ? (PfnPrio)GetProcAddress(gdi, "D3DKMTGetProcessSchedulingPriorityClass") : nullptr;
    if (open && query && close) {
        OpenFromLuid o{dev->GetAdapterLuid(), 0};
        if (open(&o) == 0) {
            UINT caps = 0;  // D3DKMT_WDDM_2_7_CAPS: bit 0 supported, 1 enabled, 2 enabled by default
            QueryInfo q{o.hAdapter, 70 /* KMTQAITYPE_WDDM_2_7_CAPS */, &caps, sizeof(caps)};
            const LONG st = query(&q);
            if (st == 0)
                snprintf(hags, sizeof(hags), "%s (supported %d, default %d)", caps & 2 ? "on" : "off", caps & 1,
                         (caps >> 2) & 1);
            else
                snprintf(hags, sizeof(hags), "query failed 0x%08lx", (unsigned long)st);
            CloseInfo c{o.hAdapter};
            close(&c);
        }
    }
    static const char* const kClass[] = {"idle", "below normal", "normal", "above normal", "high", "realtime"};
    auto className = [](int c) { return c >= 0 && c < 6 ? kClass[c] : "?"; };
    if (prio) {
        int c = -1;
        if (prio(GetCurrentProcess(), &c) == 0) snprintf(ours, sizeof(ours), "%s", className(c));
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
                if (_wcsicmp(pe.szExeFile, L"vrcompositor.exe") != 0) continue;
                HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, pe.th32ProcessID);
                if (!h) h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                int cc = -1;
                LONG st = h ? prio(h, &cc) : -1;
                if (h && st == 0) snprintf(comp, sizeof(comp), "%s", className(cc));
                else snprintf(comp, sizeof(comp), "unreadable (%s)", h ? "query failed" : "no access");
                if (h) CloseHandle(h);
                break;
            }
            CloseHandle(snap);
        }
    }
    Log("gpu scheduling: game queue priority %d (%s), HAGS %s; GPU priority class: game %s, vrcompositor %s; "
        "process priority 0x%lx; the bridge makes no residency calls (MakeResident/Evict)",
        qd.Priority, qd.Priority >= D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME ? "realtime"
                     : qd.Priority >= D3D12_COMMAND_QUEUE_PRIORITY_HIGH         ? "high"
                                                                                : "normal",
        hags, ours, comp, (unsigned long)GetPriorityClass(GetCurrentProcess()));
}

void OnSwapChainCreated(ID3D12CommandQueue* queue, IDXGISwapChain* swap)
{
    // called from the swap chain creation hook, never with S.mtx already held (StopCompositor
    // must be able to release it)
    std::unique_lock<std::recursive_mutex> lock(S.mtx);
    if (!queue) return;
    ID3D12Device* dev = nullptr;  // a new reference: S.device keeps one, any other is released
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return;
    const bool newDevice = S.device && S.device != dev;
    // sync mode binds the session to the game queue, and the runtime waits on that queue for our
    // copies: a new queue needs a new session too (async binds our own queue; restarted anyway)
    const bool newQueue = S.queue && S.queue != queue;
    if (newDevice || newQueue) {
        Log(newDevice ? "swap chain created on a new device; restarting VR"
                      : "swap chain created on a new queue; restarting the VR session");
        // the profiler's queries, lists and fence stay bound to the old queue (and could wait on
        // it if it hangs): it is off for the rest of the session
        prof::Disable();
        // The compositor uses the session, spaces, swapchains and its GPU objects outside the
        // state lock: it must be out of CompositorFrame before any of them goes away. The old
        // queue must then finish everything we queued on it: the allocator rings and fences are
        // reused on the new queue (same device) or released (new device), and the blitter's
        // descriptor heap is released by the next Init. If either fails, nothing is restarted and
        // every old object is kept (leaked), the stuck thread or GPU may still use it.
        if (!StopCompositor(lock) || !WaitGpuIdle()) {
            Log("VR is off for this session: the old VR session could not be shut down safely");
            S.fatal = true;
            dev->Release();  // not kept: S.device stays the old device
            return;
        }
        DestroySession();
        // (a stuck controller model loader: VR is off and the old objects are kept, see DestroySession)
        if (newDevice && !rm::LoaderStuck()) ReleaseGpuObjects();  // everything made on the old device
        S.nextInitAttempt = 0;
    }
    if (S.device == dev) {
        dev->Release();  // S.device already holds one
    } else {
        if (S.device) S.device->Release();  // only after the teardown above succeeded
        S.device = dev;  // keeps the reference from GetDevice
    }
    if (S.queue != queue) {
        if (S.queue) S.queue->Release();
        queue->AddRef();
        S.queue = queue;
        LogGpuScheduling(queue, dev);
    }
    Log("swap chain created (queue %p, device %p)", queue, dev);
    prof::Init(dev, queue);
    prof::HookQueue(queue);
    fov::OnSwapChainCreated(dev, queue);
}

void OnPresentImpl(IDXGISwapChain* swap, LARGE_INTEGER onPresentStart);

void OnPresent(IDXGISwapChain* swap)
{
    // before the state lock (SaveHudLayout takes its save mutex first, then the state lock)
    FlushHudSave();   // a controller let go of a HUD part: saved here, not inside a headset frame
    ctl::Watchdog();  // a mouse button a controller holds while the frame loop is stuck
    LARGE_INTEGER lockStart = Now();
    std::unique_lock<std::recursive_mutex> lock(S.mtx);
    // CopyToChain waits for the GPU to finish with the command allocator it reuses. That is
    // normally instant, but a GPU-bound game can make it wait for most of a frame, and the
    // compositor thread (and the Lua thread's view queries) need the state lock every frame: wait
    // here without the lock (on a reference to the fence, which a device change may release meanwhile).
    if (S.fence && !S.fatal) {  // fatal: never waits on a hung old queue again
        ID3D12Fence* fence = S.fence;
        fence->AddRef();
        UINT64 v = S.allocFence[S.allocIndex];
        lock.unlock();
        if (fence->GetCompletedValue() < v) {
            // own event (S.fenceEvent is used under the lock); WaitFence treats it only as a wakeup
            static HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev) WaitFence(fence, v, ev);  // a failure is reported again by CopyToChain
        }
        fence->Release();
        lockStart = Now();
        lock.lock();
    }
    S.tLockWait += Seconds(lockStart, Now());
    ApplyVrMode(lock);  // the VR mode key (#10): may end the session here
    LARGE_INTEGER onPresentStart = Now();
    S.cur = prof::CpuFrame{};
    S.curFrame = S.presentCount;
    UpdateMouseClip(!S.vrOff);  // flat screen: the mouse is the game's own, as without the bridge
    if (S.tFrameStart.QuadPart) {
        S.cur.game = Seconds(S.tFrameStart, onPresentStart);
        S.tGame += S.cur.game;
    }
    prof::GameWorkDone(S.curFrame);
    OnPresentImpl(swap, onPresentStart);
    prof::VrWorkDone(S.curFrame);
    S.tPresentStart = Now();
    S.cur.submit = Seconds(onPresentStart, S.tPresentStart);
    S.tSubmit += S.cur.submit;

    // foveation for the next frame, outside the state lock
    FovFrame ff = S.fovFrame;
    S.fovFrame.eyes = false;  // (set again by the next CopyFrame that routes an eye image)
    ff.gazeNote = S.gazeNote;
    lock.unlock();
    ff.gazeValid = g_config.foveation == 2 && !ff.gazeNote && ctl::Gaze(ff.gaze);
    fov::OnPresent(swap, ff);
}

// Game thread: copies the finished backbuffer into the swapchain of the eye it was rendered for
// (or onto the flat menu screen) and records the pose/frustum it was rendered with.
void CopyFrame(IDXGISwapChain* swap)
{
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(swap->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
    UINT bbIndex = sc3->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    sc3->GetBuffer(bbIndex, IID_PPV_ARGS(&bb));
    sc3->Release();
    if (!bb) return;
    D3D12_RESOURCE_DESC desc = bb->GetDesc();
    S.bbW = (UINT)desc.Width;
    S.bbH = desc.Height;

    // Each presented frame is routed by the layout it was RENDERED with (latched in the display hook),
    // never by the current mode: with presentLag > 0 a mode change reaches Present frames later.
    // A head view the engine did not render with two planes (the mod did not confirm placing the
    // camera, or the frame was not two-plane after all) is one centred image: shown flat.
    const FrameRecord& rec = S.ring[S.presentCount % kRing];
    const bool current = rec.frame == S.presentCount;
    // submitDepth: the planes' depth copies the engine recorded for this frame (taken at every Present,
    // so a copy from an earlier frame is never paired with a later image)
    depth::Capture dcap[2];
    const bool dhave[2] = {depth::Take(0, dcap[0]), depth::Take(1, dcap[1])};
    // spacewarp=2: the planes' motion vector copies for this frame (taken at every Present, like depth)
    mvec::Capture mcap[2];
    const bool mhave[2] = {S.swCan && mvec::Take(0, mcap[0]), S.swCan && mvec::Take(1, mcap[1])};
    const bool depthOn = S.async && S.hasDepth && g_config.submitDepth;
    // pairing check (one copy texture per plane: each Present should find exactly one new copy per
    // plane in use); once, and for the first frames with debugLog
    if (depthOn && (dhave[0] || dhave[1])) {
        static int pairLogs = 0;
        if (pairLogs < (g_config.debugLog ? 10 : 1)) {
            pairLogs++;
            Log("depth: present %llu takes plane 0 copy %llu (%llu new), plane 1 copy %llu (%llu new)%s",
                (unsigned long long)S.presentCount, (unsigned long long)(dhave[0] ? dcap[0].seq : 0),
                (unsigned long long)(dhave[0] ? dcap[0].since : 0), (unsigned long long)(dhave[1] ? dcap[1].seq : 0),
                (unsigned long long)(dhave[1] ? dcap[1].since : 0),
                g_config.profile ? "" : " (profile=1 also logs which queue runs the copies)");
        }
    }
    const StereoPlane* pl = rec.planes.plane;
    const bool both = current && rec.both && rec.latched && pl[0].w == S.bbW / 2 && pl[0].w > 0 &&
                      pl[1].w == pl[0].w && pl[1].x == pl[0].w && pl[0].h == S.bbH && pl[1].h == S.bbH;
    const bool stereo = current && (!rec.both || both);
    // eye swapchains: half the backbuffer for two-plane frames, all of it for alternating eyes; flat
    // frames keep whatever eye chains exist (no rebuild on every menu)
    UINT eyeW = both ? pl[0].w : stereo ? S.bbW : (PlanesMode() ? S.bbW / 2 : S.bbW);
    // foveation (fov::OnPresent): each eye's rendered frustum and its rotation relative to the head
    S.fovFrame = FovFrame{};
    if (stereo && S.bbW && S.bbH) {
        FovFrame& ff = S.fovFrame;
        ff.eyes = true;
        ff.planes = both;
        ff.eyeW = both ? pl[0].w : S.bbW;
        ff.eyeH = S.bbH;
        if (both) {
            for (int e = 0; e < 2; e++) {
                memcpy(ff.tan[e], pl[e].tan, sizeof(ff.tan[e]));
                memcpy(ff.rel[e], pl[e].quat, sizeof(ff.rel[e]));
            }
        } else {
            // alternating eyes: the latest pair of views (both eyes from one query), the head between them
            XrQuaternionf head = QAverage(S.pairViews[0].pose.orientation, S.pairViews[1].pose.orientation);
            XrQuaternionf inv{-head.x, -head.y, -head.z, head.w};
            for (int e = 0; e < 2; e++) {
                XrFovf rendered;
                FitTangents(S.pairViews[e].fov, (float)S.bbW / (float)S.bbH, ff.tan[e], rendered);
                XrQuaternionf r = QMul(inv, S.pairViews[e].pose.orientation);
                ff.rel[e][0] = r.x, ff.rel[e][1] = r.y, ff.rel[e][2] = r.z, ff.rel[e][3] = r.w;
            }
        }
    }
    if (!stereo && S.eyes[0].handle && S.eyes[0].h == S.bbH) eyeW = S.eyes[0].w;  // flat: eyes untouched
    if ((S.shouldRender || g_config.forceRender || S.async) && EnsureSwapchains(S.bbW, S.bbH, eyeW)) {
        // the game draws the OS cursor, which is not part of the backbuffer; draw one into the copy
        CursorDraw cursor;
        if (g_config.showCursor && !ctl::PointerActive() && CursorInBackbuffer(S.bbW, S.bbH, cursor.x, cursor.y)) {
            cursor.visible = true;
            cursor.unit = std::max(1.0f, (float)S.bbH / 1080.0f * 1.25f);
        }
        S.cur.shouldRender = S.shouldRender;
        S.cur.eye = stereo ? rec.eye : -1;
        S.curBoth = both;
        if (stereo && S.dumpRemaining > 0) {
            DumpBackbuffer(bb, rec.eye);
            S.dumpRemaining--;
        }
        if (both) {
            if (S.calibrating && !IsCalibFormat(desc.Format))
                FinishCalibration("backbuffer format cannot be sampled, keeping configured value");
            S.pairMask = 0;  // nothing from alternating frames carries over
            if (!S.lastWasStereo) S.eyeValid[0] = S.eyeValid[1] = false;  // stale images from before a menu
            // Both halves, then the pair is published at once (async: the compositor takes it with its
            // poses under the lock; a failed copy publishes nothing and the previous pair stays shown).
            // The cursor is drawn only into the flat menu screen: in one eye it would not fuse.
            bool ok = true;
            if (S.async) InvalidateSet(S.eyes[0].writeSet);  // drawn over now
            for (int e = 0; e < 2 && ok; e++) {
                ok = CopyToChain(S.eyes[e], bb, desc.Format, e == 0 && S.calibrating, Mirror::None, nullptr, pl[e].x, pl[e].w);
            }
            if (ok && S.async) {
                int set = S.eyes[0].writeSet;
                const float yaw[2] = {rec.yaw, rec.yaw};
                const bool hasYaw[2] = {rec.hasYaw, rec.hasYaw};
                const uint32_t gen[2] = {rec.turnGen, rec.turnGen};
                // each plane's depth (plane e is eye e), both or none
                float dn[2] = {}, df[2] = {};
                XrRect2Di dr[2] = {};
                bool dok = depthOn && dhave[0] && dhave[1];
                for (int e = 0; e < 2 && dok; e++) dok = CopyDepth(e, set, dcap[e], dn[e], df[e], dr[e]);
                // spacewarp=2: the pair's motion field (warp.h)
                float swDt = 0;
                double swDtRaw = 0;
                UINT64 swWritten = 0;
                const int64_t slotPrev = S.swPrev.slot;
                const bool sw = S.swCan && SpacewarpField(set, rec, mcap, mhave, dcap, dhave, swDt, swDtRaw, swWritten);
                if (S.interp && sw && !warp::InterpReady()) {  // (the staging sets stay)
                    S.interp = false;
                    Log("spacewarp: no textures for the interpolation: extrapolating from here on, as with spacewarpInterp=0");
                }
                PublishPair(set, rec.eyePose, rec.eyeFov, yaw, hasYaw, gen, rec.slot, rec.target, rec.hud != nullptr);
                Published& pd = S.pub[set];
                pd.depth = dok;
                pd.warp = sw;
                if (!sw && !S.swWhyPassing) S.swPlainLeft = 0;
                pd.plain = sw || (S.swCan && S.swPlainLeft > 0);
                if (sw) S.swPlainLeft = kSwPlainHold;
                else if (S.swPlainLeft > 0) S.swPlainLeft--, S.swPlainOnly++;
                pd.displayTime = rec.displayTime;
                pd.dtGame = swDt;
                pd.warpWritten = swWritten;
                pd.noField = sw ? nullptr : S.swWhy;
                if (rec.slot >= 0 && slotPrev >= 0 && rec.slot > slotPrev && rec.slot - slotPrev <= kMaxAge)
                    pd.slotSpan = (int)(rec.slot - slotPrev), pd.slotN = S.slotN;
                pd.frame = rec.frame;
                pd.dtRaw = swDtRaw;
                for (int e = 0; e < 2; e++) memcpy(pd.tan[e], rec.planes.plane[e].tan, sizeof(pd.tan[e]));
                for (int e = 0; e < 2; e++) pd.depthNear[e] = dn[e], pd.depthFar[e] = df[e], pd.depthRect[e] = dr[e];
                for (int e = 0; e < 2; e++) S.eyes[e].writeSet = (set + 1) % S.sets;  // the next pair goes into the next textures
            } else if (ok) {
                for (int e = 0; e < 2; e++) {
                    S.eyeValid[e] = true;
                    S.eyePose[e] = rec.eyePose[e];
                    S.eyeFov[e] = rec.eyeFov[e];
                    S.eyeYaw[e] = rec.yaw;
                    S.eyeHasYaw[e] = rec.hasYaw;
                    S.eyeGen[e] = rec.turnGen;
                }
            }
            // The HUD the engine left out of the eyes (CaptureHud), onto its own layer. The overlay
            // texture is pooled: it holds this frame's UI until the next frame draws its own (later
            // on this queue), so it is copied now. A failed copy keeps the previous HUD image.
            // (The pair is published first: it may show for a headset frame with the previous HUD.)
            if (rec.hud) {
                D3D12_RESOURCE_DESC hd = rec.hud->GetDesc();
                DXGI_FORMAT f = hd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : hd.Format;
                if (EnsureHudChain((UINT)hd.Width, hd.Height, rec.hudRects.split ? 2 : 1)) {
                    // never draw over the HUD the compositor copies next (a newer one may still be
                    // queued on the GPU); else over the older one
                    const int keep = PickHudSet();
                    const int hs = keep >= 0 ? keep ^ 1 : (S.hudSeq[0] <= S.hudSeq[1] ? 0 : 1);
                    S.hud.writeSet = hs;
                    S.hudSeq[hs] = 0;  // drawn over now (the compositor copies the other one meanwhile)
                    // the mouse pointer (a dialog that takes the mouse while the view stays stereo, e.g.
                    // the NPC conversation): drawn into the HUD image where the game's own pointer is,
                    // so it is on the panel showing that part of the UI. The overlay has the game
                    // window's layout, so the window position maps 1:1 to overlay pixels.
                    CursorDraw hudCursor;
                    if (g_config.showCursor && !ctl::PointerActive() && CursorInBackbuffer((UINT)hd.Width, hd.Height, hudCursor.x, hudCursor.y)) {
                        hudCursor.visible = true;
                        hudCursor.unit = std::max(1.0f, (float)hd.Height / 1080.0f * 1.25f);
                    }
                    // split: the parts on their own panels are cut out of the centre panel's copy
                    HudMask mask;
                    if (rec.hudRects.split) {
                        for (int i = 0; i < rec.hudRects.n && mask.count < kHudMaskSlots; i++) {
                            const HudPx px = HudPartPixels(rec.hudRects, i, (UINT)hd.Width, hd.Height);
                            if (!HudPxShown(px)) continue;  // (no panel either)
                            float* m = mask.rect[mask.count++];
                            m[0] = (float)px.x0, m[1] = (float)px.y0, m[2] = (float)px.x1, m[3] = (float)px.y1;
                        }
                    }
                    if (CopyToChain(S.hud, rec.hud, f, false, Mirror::None, &hudCursor, 0, 0, true,
                                    rec.hudRects.split ? &mask : nullptr)) {
                        S.hudSeq[hs] = ++S.hudSeqNext;
                        S.hudSetRects[hs] = rec.hudRects;
                        if (rec.hud == S.hudRef) S.hudRefFence = S.hud.stagingWritten[hs];
                    }
                }
            } else if (S.hudWantW && !(S.hud.handle && S.hud.w == S.hudWantW && S.hudImageH == S.hudWantH &&
                                         S.hudCopies == S.hudWantCopies)) {
                EnsureHudChain(S.hudWantW, S.hudWantH, S.hudWantCopies);  // CaptureHud waits for it: the HUD stays in the eyes until then
            }
            S.mirrorValid = false;
        } else if (stereo) {
            if (S.calibrating && !IsCalibFormat(desc.Format))
                FinishCalibration("backbuffer format cannot be sampled, keeping configured value");
            Mirror m = EnsureMirror(bb) ? (rec.eye == 0 ? Mirror::Save : Mirror::Restore) : Mirror::None;
            if (!S.lastWasStereo) {  // stale images from before a menu
                S.eyeValid[rec.eye ^ 1] = false;
                if (S.async) S.eyeValid[rec.eye] = false;  // replaced only when a whole pair is ready
                S.pairMask = 0;
            }
            const bool closer = rec.second;  // completes a pair (as decided when its view was made)
            if (S.async && !closer) {  // a new pair starts
                S.pairMask = 0;
                S.pairLiveGen = rec.liveGen;
                S.pairDepth[0] = S.pairDepth[1] = false;
            }
            if (S.async) InvalidateSet(S.eyes[rec.eye].writeSet);  // drawn over now
            if (CopyToChain(S.eyes[rec.eye], bb, desc.Format, S.calibrating, m, &cursor)) {
                if (S.async) {  // the compositor submits complete pairs (and sets eyeValid/eyePose)
                    S.pairMask |= 1 << rec.eye;
                    S.pairPose[rec.eye] = rec.pose;
                    S.pairFov[rec.eye] = rec.fov;
                    S.pairYaw[rec.eye] = rec.yaw;
                    S.pairHasYaw[rec.eye] = rec.hasYaw;
                    S.pairGen[rec.eye] = rec.turnGen;
                    // this frame's depth (one plane: plane 0) goes with this eye
                    const int de = rec.eye;
                    S.pairDepth[de] = depthOn && dhave[0] &&
                                      CopyDepth(de, S.eyes[de].writeSet, dcap[0], S.pairDepthNear[de], S.pairDepthFar[de],
                                                S.pairDepthRect[de]);
                    if (closer) {
                        // not a pair whose eyes were rendered with different live settings (dropped:
                        // the previous pair stays up one frame longer)
                        if (S.pairMask == 3 && S.pairLiveGen == rec.liveGen) {
                            int set = S.eyes[rec.eye].writeSet;
                            PublishPair(set, S.pairPose, S.pairFov, S.pairYaw, S.pairHasYaw, S.pairGen, -1, -1, false);
                            Published& pd = S.pub[set];
                            pd.depth = S.pairDepth[0] && S.pairDepth[1];
                            for (int e = 0; e < 2; e++)
                                pd.depthNear[e] = S.pairDepthNear[e], pd.depthFar[e] = S.pairDepthFar[e],
                                pd.depthRect[e] = S.pairDepthRect[e];
                            for (int e = 0; e < 2; e++) S.eyes[e].writeSet = (set + 1) % S.sets;  // the next pair goes into the next textures
                        }
                        S.pairMask = 0;
                    }
                } else {
                    S.eyeValid[rec.eye] = true;
                    S.eyePose[rec.eye] = rec.pose;
                    S.eyeFov[rec.eye] = rec.fov;
                    S.eyeYaw[rec.eye] = rec.yaw;
                    S.eyeHasYaw[rec.eye] = rec.hasYaw;
                    S.eyeGen[rec.eye] = rec.turnGen;
                }
            }
        } else if (CopyToChain(S.quad, bb, desc.Format, false, Mirror::None, &cursor)) {
            if (S.async)
                S.quad.staged = true;
            else
                S.quadValid = true;
        }
        S.showStereo = stereo;
        S.lastWasStereo = stereo;
        if (!stereo) S.mirrorValid = false;
        if (g_config.debugLog)
            Log("present %llu: %s eye %d", S.presentCount, both ? "two-plane" : stereo ? "stereo" : "flat",
                stereo && !both ? rec.eye : -1);
    }
    bb->Release();
}

// curvedPanels: cylinder layers when the runtime has them (S.hasCylinder), flat quads otherwise
bool CurvedPanels() { return S.hasCylinder && g_config.curvedPanels; }

// The menu screen in front of the recentred position: a flat quad menuDistance ahead, or
// (curvedPanels) a cylinder of that radius around the recentred position, so every point is at that
// distance. The cylinder spans menuSize degrees, like the flat panel; its height follows the image's
// aspect at the same metres per pixel along the arc.
XrCompositionLayerBaseHeader* MenuLayer(XrSpace local, XrCompositionLayerQuad& quad, XrCompositionLayerCylinderKHR& cyl)
{
    constexpr float kDeg = 3.14159265f / 180.0f;
    const XrSwapchainSubImage sub{S.quad.handle, {{0, 0}, {(int32_t)S.quad.w, (int32_t)S.quad.h}}, 0};
    if (CurvedPanels()) {
        cyl = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
        cyl.space = local;
        cyl.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        cyl.subImage = sub;
        cyl.pose = S.recenter;  // the cylinder's axis; its image is centred straight ahead (-z)
        cyl.radius = g_config.menuDistance;
        cyl.centralAngle = g_config.menuSize * kDeg;
        cyl.aspectRatio = (float)S.quad.w / (float)S.quad.h / UiStretch(S.quad.w, S.quad.h);  // (the shape of the UI)
        return (XrCompositionLayerBaseHeader*)&cyl;
    }
    XrPosef offset{{0, 0, 0, 1}, {0, 0, -g_config.menuDistance}};
    quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.space = local;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage = sub;
    quad.pose = PoseCompose(S.recenter, offset);
    quad.size = {g_config.menuWidth, g_config.menuWidth * (float)S.quad.h / (float)S.quad.w * UiStretch(S.quad.w, S.quad.h)};
    return (XrCompositionLayerBaseHeader*)&quad;
}

// Ends the current OpenXR frame with the newest images: both eyes (each with its own render pose)
// while the game shows the 3D view, otherwise the flat menu screen.
void SubmitFrame()
{
    std::vector<XrCompositionLayerBaseHeader*> layers;
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR cyl{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    if (S.shouldRender || g_config.forceRender) {
        if (S.showStereo && S.eyeValid[0] && S.eyeValid[1]) {
            LARGE_INTEGER now = Now();
            for (int e = 0; e < 2; e++) {
                pv[e].pose = TurnCorrectedPose(e, now);
                pv[e].fov = S.eyeFov[e];
                pv[e].subImage.swapchain = S.eyes[e].handle;
                pv[e].subImage.imageRect = {{0, 0}, {(int32_t)S.eyes[e].w, (int32_t)S.eyes[e].h}};
            }
            proj.space = S.local;
            proj.viewCount = 2;
            proj.views = pv;
            layers.push_back((XrCompositionLayerBaseHeader*)&proj);
        } else if (!S.showStereo && S.quadValid && S.quad.handle) {
            layers.push_back(MenuLayer(S.local, quad, cyl));
        }
    }
    XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
    fe.displayTime = S.predictedTime;
    fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fe.layerCount = (uint32_t)layers.size();
    fe.layers = layers.data();
    XrResult r = xrEndFrame(S.session, &fe);
    if (XR_FAILED(r)) Log("xrEndFrame failed %d", r);
    S.frameBegun = false;
    S.compFrames++;
}

// Compositor thread, WITHOUT the state lock: makes its command objects on first use and waits until
// the GPU is done with the allocator RecordStagingCopies uses next (normally instant; a GPU-bound
// game can make it wait, which must not block the game thread on the lock). The compositor objects
// are only touched by this thread, or with it stopped (device change), so no lock is needed.
bool PrepareStagingCopies(ID3D12Device* device)
{
    if (!S.cList) {
        for (auto& a : S.cAlloc)
            if (!a && FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
                return false;
        if (!S.cFence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&S.cFence)))) return false;
        if (!S.cEvent) S.cEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!S.cEvent) return false;
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, S.cAlloc[0], nullptr,
                                             IID_PPV_ARGS(&S.cList))))
            return false;
        S.cList->Close();
    }
    return WaitFence(S.cFence, S.cAllocFence[S.cIndex], S.cEvent);
}

// Compositor thread: copies each marked staging texture into its acquired swapchain image. Only
// after PrepareStagingCopies succeeded. Runs on the compositor's own queue, called with the state
// lock held: the copy GPU-waits for the game-queue draws into the staging textures it reads, and
// records its own fence value on them before the game thread can draw into them again (CopyToChain
// makes the game queue wait for it).
constexpr int kChains = 6;  // compositor copies: both eyes, the menu quad, the HUD, both eyes' depth

// spacewarp=2: warpF[e] > 0 draws eye e warped by that many game frames (warp.h) instead of the copy;
// warpWait: the game-queue fence value of its motion field. prevSet >= 0: warpF[e] of the way from the pair
// in that set to the one in set[e] instead (RecordInterp; warpWait covers both fields). dump (null: none): the eyes' pair, for the
// screenshot key's warp dump (its images and fields are filled in here).
int RecordStagingCopies(Chain* chains[kChains], const bool copy[kChains], const uint32_t idx[kChains],
                        const int set[kChains], const float* warpF = nullptr, UINT64 warpWait = 0, bool debugView = false,
                        shot::WarpFrame* dump = nullptr, int prevSet = -1)
{
    int a = S.cIndex;
    S.cIndex = (S.cIndex + 1) % 3;
    S.cAlloc[a]->Reset();
    S.cList->Reset(S.cAlloc[a], nullptr);
    int n = 0;
    UINT64 written = 0;
    bool timing = false, warped = false, ended = false;
    int timer = -1;
    // the screenshot key: the images as submitted (left, right, HUD, menu screen) and which eyes were warped
    ID3D12Resource* shotImg[4] = {};
    bool shotWarped[2] = {};
    constexpr int kShotOf[kChains] = {0, 1, 3, 2, -1, -1};
    for (int i = 0; i < kChains; i++) {
        if (!copy[i]) continue;
        written = std::max(written, chains[i]->stagingWritten[set[i]]);
        ID3D12Resource* img = chains[i]->images[idx[i]];
        ID3D12Resource* src = chains[i]->staging[set[i]];
        if (i < 2 && warpF && warpF[i] > 0) {
            // a draw into the image (handed out as a render target); a failed one falls back to the copy
            if (!timing) timer = warp::TimerBegin(warp::kComp, S.cList), timing = true;
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = chains[i]->rtvBase;
            rtv.ptr += (SIZE_T)idx[i] * S.rtvInc;
            const bool drawn =
                prevSet >= 0 ? warp::RecordInterp(S.cList, prevSet, set[i], i, chains[i]->staging[prevSet], src, S.chainFormat, rtv,
                                                  chains[i]->w, chains[i]->h, warpF[i], debugView)
                             : warp::RecordWarp(S.cList, set[i], i, src, S.chainFormat, rtv, chains[i]->w, chains[i]->h, warpF[i], debugView);
            if (drawn) {
                if (prevSet >= 0) written = std::max(written, chains[i]->stagingWritten[prevSet]);
                written = std::max(written, warpWait);
                warped = true;
                shotImg[i] = img, shotWarped[i] = true;
                n++;
                if (i == 1 || !copy[1]) warp::TimerEnd(warp::kComp, S.cList, timer), timing = false, ended = true;
                continue;
            }
        }
        const bool dep = chains[i]->isDepth;
        D3D12_RESOURCE_BARRIER b[2] = {};
        for (auto& x : b) {
            x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        }
        // swapchain images are handed out in RENDER_TARGET (colour) or DEPTH_WRITE (depth); depth
        // staging textures rest in COPY_SOURCE already
        b[0].Transition.pResource = img;
        b[0].Transition.StateBefore = dep ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        b[1].Transition.pResource = src;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const UINT nb = dep ? 1 : 2;
        S.cList->ResourceBarrier(nb, b);
        S.cList->CopyResource(img, src);
        std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
        std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
        S.cList->ResourceBarrier(nb, b);
        if (kShotOf[i] >= 0) shotImg[kShotOf[i]] = img;
        n++;
    }
    if (timing) warp::TimerEnd(warp::kComp, S.cList, timer), ended = true;  // (a warp fell back to the copy)
    if (shot::Recording()) {
        auto take = [&](int e, int from, warpdump::Pair& pair, ID3D12Resource** srcs, ID3D12Resource** fields) {
            warp::FieldView v;
            if (!shotImg[e] || !warp::GetField(from, e, v)) return false;
            srcs[e] = chains[e]->staging[from];
            fields[e] = v.tex;
            warpdump::Eye& y = pair.eye[e];
            y.useW = v.useW, y.useH = v.useH;
            y.texW = v.w, y.texH = v.h;
            return true;
        };
        for (int e = 0; e < 2 && dump; e++)
            if (dump->pair.seq && (!take(e, set[e], dump->pair, dump->src, dump->field) ||
                                   (prevSet >= 0 && !take(e, prevSet, dump->prev, dump->prevSrc, dump->prevField))))
                dump = nullptr;
        if (dump) written = std::max(written, warpWait);  // (a plain pair's field is read too)
        shot::Record(S.cList, shotImg, shotWarped, dump);
    }
    if (FAILED(S.cList->Close())) {  // recording failed (device lost): nothing copied
        shot::Submitted(nullptr, 0);
        return 0;
    }
    if (written) S.cQueue->Wait(S.fence, written);
    ID3D12CommandList* lists[] = {S.cList};
    S.cQueue->ExecuteCommandLists(1, lists);
    S.cAllocFence[a] = ++S.cFenceValue;
    S.cQueue->Signal(S.cFence, S.cAllocFence[a]);
    shot::Submitted(S.cFence, S.cAllocFence[a]);
    if (ended) warp::TimerSubmitted(warp::kComp, timer, S.cFence, S.cAllocFence[a]);
    if (warped) S.swFrames++;
    for (int i = 0; i < kChains; i++)
        if (copy[i]) {
            chains[i]->stagingRead[set[i]] = S.cAllocFence[a];
            if (i < 2 && prevSet >= 0) chains[i]->stagingRead[prevSet] = S.cAllocFence[a];
        }
    return n;
}

// Async mode, one headset frame. The OpenXR frame calls (which can block for most of a headset
// frame inside the runtime) are made WITHOUT the state lock: the game thread takes that lock
// several times per frame (Present, eye-pose queries from Lua) and must never queue behind the
// runtime. Only the frame data is copied under the lock; swapchain access is serialised with the
// game thread's copies by the small chain lock.
// HUD panels (hudLayer): layers showing parts of the one HUD swapchain. Poses are relative to the
// HUD's base (the recentred position, its lazy-follow heading, or the head), sizes in metres.
struct HudPanelQuad {
    XrPosef     pose;   // a cylinder's: its axis at the pivot, its image centred along -z
    XrExtent2Df size;   // a cylinder's: arc length x height
    XrRect2Di   rect;   // in the HUD swapchain
    float       angle;  // a cylinder segment's central angle (radius hudDistance)
    bool        cylinder;
    int         part;   // the HUD part whose placement it uses
};
constexpr int kMaxHudQuads = 1 + kMaxHudParts;  // the centre panel + the parts

// Under the state lock. Not split: the whole image as one panel. Split: the centre panel shows the
// second copy (the parts cut out), each part's panel its rectangle of the first. At zero yaw/pitch
// and scale 1 every panel is exactly where its part of the image is on the flat HUD panel; a panel's
// yaw/pitch turns it around the pivot (hudHeight above the base), so it keeps its distance (one
// angular content size for all: hudSize spans the whole image's width at the flat panel's centre).
// Its scale grows it away from its anchor: the side of its rectangle nearest the screen edge it sits
// at (the middle for a centred one), where the game anchors it too, so a part that grows (more
// input help lines) keeps its anchored edge in place.
// curved (curvedPanels): the centre panel is a cylinder of radius hudDistance around the pivot,
// spanning hudSize. The part panels stay flat, each touching that cylinder at its centre (where its
// part of the image is on the cylinder, same metres per pixel vertically) and widened to span its
// arc's angle: at zero yaw/pitch their side edges meet the centre panel's picture exactly in angle,
// and their top and bottom edges within a fraction of a degree, so no visible seam.
// The centre panel comes first: a moved part panel is drawn over it.
int BuildHudPanels(UINT w, UINT h, const HudRects& rects, bool curved, HudPanelQuad* out)
{
    if (!w || !h) return 0;
    constexpr float kDeg = 3.14159265f / 180.0f;
    const float d = g_config.hudDistance;
    // metres per pixel: across the flat panel, or along the cylinder's arc
    const float m = (curved ? d * g_config.hudSize * kDeg : g_config.hudWidth) / (float)w;
    const float my = m * UiStretch(w, h);  // metres per pixel down: the UI keeps its own shape
    int n = 0;
    // r: the rectangle in the image; srcY: the copy's first row in the swapchain
    auto place = [&](int id, const HudPx& r, int32_t srcY, bool band) {
        const HudPart* part = id >= 0 && id < (int)S.hudParts.size() ? &S.hudParts[id] : nullptr;
        const float yaw = (part ? part->yaw : 0.0f) * kDeg;      // + = right
        const float pitch = (part ? part->pitch : 0.0f) * kDeg;  // + = up
        const float scale = part ? part->scale : 1.0f;
        const XrQuaternionf q = QMul(XrQuaternionf{0, sinf(-yaw * 0.5f), 0, cosf(-yaw * 0.5f)},
                                     XrQuaternionf{sinf(pitch * 0.5f), 0, 0, cosf(pitch * 0.5f)});
        // the anchor in each axis: the rectangle's side towards the image edge its centre is near
        // (within the middle third: its centre)
        auto anchor = [](float lo, float hi, float size) {
            const float c = (lo + hi) * 0.5f;
            return c < size / 3.0f ? lo : c > size * 2.0f / 3.0f ? hi : c;
        };
        const float ax = anchor((float)r.x0, (float)r.x1, (float)w), ay = anchor((float)r.y0, (float)r.y1, (float)h);
        const float px = ax + ((float)(r.x0 + r.x1) * 0.5f - ax) * scale;
        const float py = ay + ((float)(r.y0 + r.y1) * 0.5f - ay) * scale;
        // the (scaled) rectangle's centre on the flat panel (or the cylinder), from the pivot
        const float cx = (px - (float)w * 0.5f) * m;
        const float cy = ((float)h * 0.5f - py) * my;
        HudPanelQuad& o = out[n++];
        o.part = id;
        o.size = {(float)(r.x1 - r.x0) * m * scale, (float)(r.y1 - r.y0) * my * scale};
        o.rect = {{r.x0, srcY + r.y0}, {r.x1 - r.x0, r.y1 - r.y0}};
        o.angle = 0;
        o.cylinder = false;
        if (!curved) {
            const XrVector3f c = QRot(q, {cx, cy, -d});
            o.pose = {q, {c.x, g_config.hudHeight + c.y, c.z}};
            return;
        }
        // on the cylinder a horizontal offset is an angle around its axis (+ = right)
        const float a = cx / d;
        const XrQuaternionf qa = QMul(q, XrQuaternionf{0, sinf(-a * 0.5f), 0, cosf(-a * 0.5f)});
        const XrVector3f c = QRot(qa, {0, cy, band ? 0.0f : -d});
        o.pose = {qa, {c.x, g_config.hudHeight + c.y, c.z}};
        if (band) {
            o.angle = std::min(o.size.width / d, 2.0f * 3.14159265f);
            o.cylinder = true;
        } else {
            // a flat panel as wide (seen from the axis) as its arc on the cylinder: its edges meet
            // the centre panel's picture in angle
            o.size.width = 2.0f * d * tanf(std::min(o.size.width / d * 0.5f, 80.0f * kDeg));
        }
    };
    const HudPx whole{0, 0, (int32_t)w, (int32_t)h};
    if (!rects.split) {
        place(vr::kHudCentrePart, whole, 0, true);
        return n;
    }
    place(vr::kHudCentrePart, whole, (int32_t)h, true);
    for (int i = 0; i < rects.n && i < kMaxHudParts; i++) {
        const HudPx r = HudPartPixels(rects, i, w, h);
        if (HudPxShown(r)) place(rects.id[i], r, 0, false);
    }
    return n;
}

void CompositorFrame()
{
    XrSession session;
    XrSpace local, view;
    bool wantRecenter;
    int hudFollow;  // one value for the whole frame (the settings screen can change it live)
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        if (!S.running) return;
        session = S.session;
        local = S.local;
        view = S.view;
        wantRecenter = S.recenterPending;
        hudFollow = g_config.hudFollow;
    }

    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    LARGE_INTEGER w0 = Now();
    XrResult r = xrWaitFrame(session, &wi, &fs);
    LARGE_INTEGER w1 = Now();
    if (XR_FAILED(r)) {
        Log("xrWaitFrame failed %d", r);
        ctl::CancelInput();  // (no Interact this frame: let go of what a controller holds)
        Sleep(5);
        return;
    }
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    r = xrBeginFrame(session, &bi);
    if (XR_FAILED(r)) {
        Log("xrBeginFrame failed %d", r);
        ctl::CancelInput();
        return;
    }
    LARGE_INTEGER b1 = Now();
    // the controllers' actions and poses at this frame's display time (their own state, no lock)
    ctl::Sync(session, local, view, fs.predictedDisplayTime);
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    bool recentred = wantRecenter && XR_SUCCEEDED(xrLocateSpace(view, local, fs.predictedDisplayTime, &loc)) &&
                     (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                     (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    // the head's heading for a HUD panel that turns after it (hudFollow=2)
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    const bool headOk = g_config.hudLayer && hudFollow == 2 &&  // hudLayer: restart only
                        XR_SUCCEEDED(xrLocateSpace(view, local, fs.predictedDisplayTime, &head)) &&
                        (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);

    // 1. which chains have a new image from the game? Mark the chains in use so the game thread
    //    does not rebuild them until this frame has been submitted.
    Chain* chains[kChains] = {&S.eyes[0], &S.eyes[1], &S.quad, &S.hud, &S.depthChain[0], &S.depthChain[1]};
    bool copy[kChains] = {};
    ID3D12Device* device;
    int64_t tick;
    DXGI_FORMAT chainFormat;
    uint32_t recW, recH;
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        S.compUsingChains = true;
        device = S.device;  // changes only with this thread stopped
        chainFormat = S.chainFormat;
        recW = S.recW, recH = S.recH;
        tick = AdvanceTick(fs.predictedDisplayTime, w1);
        const int pp = PickPair(tick);
        const bool pair = pp >= 0;
        // spacewarp=2: with no new pair due, the shown pair is warped again to this headset frame
        const bool eyeImages = pair || SwRewarpSet() >= 0;
        for (int i = 0; i < 2; i++) copy[i] = eyeImages && chains[i]->handle && chains[i]->staging[S.sets - 1];
        // the pair's depth, when it has some (submitDepth)
        // (not for a pair that is warped: its depth is not submitted)
        for (int i = 4; i < 6; i++)
            copy[i] = pair && S.pub[pp].depth && !S.pub[pp].plain && chains[i]->handle && chains[i]->staging[S.sets - 1];
        copy[2] = chains[2]->staged && chains[2]->handle && chains[2]->staging[0];
        copy[3] = chains[3]->handle && chains[3]->staging[1] && PickHudSet() >= 0;
    }

    // 2. get free swapchain images (may block on some runtimes - this thread only, never the game)
    LARGE_INTEGER a0 = Now();
    uint32_t idx[kChains] = {};
    for (int i = 0; i < kChains; i++) {
        if (!copy[i]) continue;
        // HUD: 1 ms, it is not worth delaying the eyes for (tried again next headset frame)
        // HUD and depth: 1 ms, they are not worth delaying the eyes for (the HUD is tried again next
        // headset frame; a pair whose depth is not writable is shown without depth)
        if (!AcquireWritable(*chains[i], idx[i], i >= 3 ? 1000000 : 100000000)) copy[i] = false;
    }
    // a stereo pair is copied only when both eyes are writable (no mixing of two pairs); an eye
    // whose image is ready alone keeps it for the next frame
    if (copy[0] != copy[1])
        for (int e = 0; e < 2; e++)
            if (copy[e]) HoldImage(*chains[e], idx[e]), copy[e] = false;
    // depth only with the pair's eye images, and for both eyes or neither
    if (!copy[0] || copy[4] != copy[5])
        for (int i = 4; i < 6; i++)
            if (copy[i]) HoldImage(*chains[i], idx[i]), copy[i] = false;
    ctl::Acquire(device, session, chainFormat, recW, recH);  // the controllers' layer image, if any is drawn
    // the GPU wait for the copy's command allocator, before taking the lock in step 3
    const bool canRecord = (copy[0] || copy[1] || copy[2] || copy[3]) && PrepareStagingCopies(device);
    LARGE_INTEGER a1 = Now();

    // 3. under the lock (so the game cannot overwrite a staging texture before the copy executes):
    //    copy staging -> swapchain image, take over the pose it was rendered with, build the layers
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView pv[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                              {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerDepthInfoKHR depthInfo[2] = {{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR},
                                                   {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR}};
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR cyl{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerQuad hudQuads[kMaxHudQuads];
    for (XrCompositionLayerQuad& q : hudQuads) q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR hudCyls[kMaxHudQuads];
    for (XrCompositionLayerCylinderKHR& c : hudCyls) c = {XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    XrCompositionLayerBaseHeader* layers[1 + kMaxHudQuads + 2];  // eyes or menu, HUD panels, controllers
    uint32_t layerCount = 0;
    uint64_t gen;
    int copied = 0;
    bool written[kChains] = {};
    bool rewarp = false;  // spacewarp=2: the eye images are the shown pair warped again
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        // the pair to show, picked again: the game may have published another since step 1 (into
        // the other staging textures) or started drawing over the one picked then; it is read
        // together with its poses here under the lock
        const int ps = PickPair(tick);
        ctl::BeginPanels();  // the panels submitted below, for the controllers' rays
        // the HUD texture picked again too: the game may have started drawing over it since step 1
        const int hs = PickHudSet();
        const bool pd = ps >= 0 && S.pub[ps].depth && !S.pub[ps].plain;
        // the eye images' set: the new pair's, else (spacewarp=2) the shown pair's, warped again
        const int rw = ps < 0 ? SwRewarpSet() : -1;
        rewarp = rw >= 0;
        const int es = rewarp ? rw : ps;
        // spacewarp=2: extrapolated from the time the pair was rendered for to this headset frame's
        // (in game frames; at its own headset frame, nothing: the plain copy)
        // Both eyes warped or neither (never one eye extrapolated and the other not); a held pair that
        // cannot be warped is not copied again (its images stay up). spacewarpDebug=1: every headset
        // frame of a warped pair shows its field (warp.h)
        float warpF[2] = {};
        UINT64 warpWait = 0;
        bool eyesOk = true;
        shot::WarpFrame shotWarp;
        bool haveShotWarp = false;
        const bool swDebug = g_config.spacewarpDebug == 1;
        // the screenshot key's warp dump: the pair's header
        auto shotPair = [](const Published& wp, warpdump::Pair& d) {
            d.frame = wp.frame;
            d.seq = wp.seq;
            d.displayTime = wp.displayTime;
            d.dtGame = wp.dtGame;
            d.dtRaw = wp.dtRaw;
            for (int e = 0; e < 2; e++) {
                const XrPosef& o = wp.pose[e];
                const float pose[7] = {o.orientation.x, o.orientation.y, o.orientation.z, o.orientation.w,
                                       o.position.x,    o.position.y,    o.position.z};
                memcpy(d.eye[e].pose, pose, sizeof(pose));
                memcpy(d.eye[e].tan, wp.tan[e], sizeof(d.eye[e].tan));
            }
        };
        // spacewarpInterp: between the pair before and this one, seen from this one's eyes (its pose is
        // submitted), or this one's own image by the plain copy; both eyes alike. (spacewarpDebug=1 draws
        // the field by the path below)
        const bool interp = S.interp && !swDebug;
        InterpPlan plan;
        if (interp && es >= 0) {
            plan = PlanInterp(es, fs.predictedDisplayTime);
            const Published& wp = S.pub[es];
            warpWait = wp.warpWritten;
            if (plan.prev >= 0) {
                warpF[0] = warpF[1] = plan.f;
                warpWait = std::max(warpWait, S.pub[plan.prev].warpWritten);
            }
            if (shot::Recording()) {
                haveShotWarp = true;
                shotWarp.displayTime = fs.predictedDisplayTime;
                shotWarp.interp = true;
                shotWarp.f[0] = shotWarp.f[1] = plan.f;
                if (wp.warp) shotPair(wp, shotWarp.pair);
                if (plan.prev >= 0) shotPair(S.pub[plan.prev], shotWarp.prev);
            }
        } else if (es >= 0 && S.pub[es].warp) {
            const Published& wp = S.pub[es];
            const bool can = warp::CanWarp(es, 0, S.chainFormat) && warp::CanWarp(es, 1, S.chainFormat);
            const double dt = std::clamp((double)(fs.predictedDisplayTime - wp.displayTime) * 1e-9, 0.0, kSwMaxExtrap);
            const float f = std::min((float)(dt / wp.dtGame), kSwMaxF);
            // (spacewarpIsolate=1, a test: the field is made at Present, but the eyes are plain copies)
            if (can && (f > 0.01f || swDebug) && g_config.spacewarpIsolate != 1)
                warpF[0] = warpF[1] = std::max(f, 0.001f);
            warpWait = wp.warpWritten;
            if (can && shot::Recording()) {
                haveShotWarp = true;
                shotWarp.displayTime = fs.predictedDisplayTime;
                shotWarp.debug = swDebug;
                shotPair(wp, shotWarp.pair);
                for (int e = 0; e < 2; e++) shotWarp.f[e] = warpF[e];
            }
            if (!can) {
                S.swCannot++;
                if (rewarp) eyesOk = false;
            }
            static bool debugLogged = false;
            if (swDebug && !debugLogged) {
                debugLogged = true;
                Log("spacewarp: spacewarpDebug=1: the eyes show the motion field instead of the warped image (red = "
                    "sideways, green = up/down motion per game frame relative to the head, full at 1/50 of the view; black = none)");
            }
        }
        bool record[kChains] = {copy[0] && es >= 0 && eyesOk, copy[1] && es >= 0 && eyesOk, copy[2], copy[3] && hs >= 0,
                                copy[4] && pd, copy[5] && pd};
        const int set[kChains] = {std::max(es, 0), std::max(es, 0), 0, std::max(hs, 0), std::max(ps, 0), std::max(ps, 0)};
        if (canRecord) copied = RecordStagingCopies(chains, record, idx, set, warpF, warpWait, swDebug,
                                                    haveShotWarp ? &shotWarp : nullptr, plan.prev);
        // nothing recorded (GPU wait gave up, or no pair to show after all): the images stay
        // checked out unwritten (step 4) and the previous images and poses stay in use
        for (int i = 0; i < kChains; i++) written[i] = record[i] && copied > 0;
        if (rewarp && (written[0] || written[1]) && (!interp || plan.prev >= 0)) S.swRewarps++;
        if ((written[0] || written[1]) && !rewarp) {
            const Published& p = S.pub[ps];
            for (int e = 0; e < 2; e++) {
                S.eyePose[e] = p.pose[e];
                S.eyeFov[e] = p.fov[e];
                S.eyeYaw[e] = p.yaw[e];
                S.eyeHasYaw[e] = p.hasYaw[e];
                S.eyeGen[e] = p.gen[e];
                S.eyeValid[e] = true;
                S.depthNear[e] = p.depthNear[e];
                S.depthFar[e] = p.depthFar[e];
                S.depthRect[e] = p.depthRect[e];
            }
            S.depthValid = written[4] && written[5];  // (else this pair shows without depth)
            S.eyeHud = p.hud;
            for (const Published& o : S.pub)  // still-valid older paced pairs it overtakes are never shown
                if (&o != &p && o.valid && o.slot >= 0 && o.seq > S.shownSeq && o.seq < p.seq) {
                    S.winDropped++;
                    S.statDropped++;
                }
            if (p.slot >= 0) LockSample(p, tick);
            S.shownSeq = p.seq;
            S.swShownSet = ps;
            S.eyeWarp = p.plain;
        }
        if (S.interp && (written[0] || written[1])) {
            S.swFull = interp && plan.prev < 0;
            S.swPlainWhy = plan.why;
        }
        if (interp && S.showStereo && S.eyeValid[0] && S.eyeValid[1]) {  // what this headset frame shows
            const bool wrote = written[0] || written[1];
            if (wrote && plan.prev >= 0) S.inInterp++, S.inDelaySum += plan.delay;
            else if (S.swPlainWhy) S.inPlain++, S.inWhy = S.swPlainWhy;
            else (wrote ? S.inReal : S.inHeld)++;
        }
        LockControl(tick);
        if (written[2]) {
            S.quadValid = true;
            chains[2]->staged = false;
        }
        if (written[3]) {
            S.hudValid = true;
            S.hudShownSeq = S.hudSeq[hs];
            S.hudShownRects = S.hudSetRects[hs];
        }
        gen = S.chainGen;
        S.predictedTime = fs.predictedDisplayTime;
        S.predictedPeriod = fs.predictedDisplayPeriod;
        S.shouldRender = fs.shouldRender == XR_TRUE;
        S.tWait += Seconds(w0, w1);
        S.compFrames++;
        if (recentred) {
            S.recenter = YawOnly(loc.pose);
            S.recenterPending = false;
            S.hudYawSet = false;  // the HUD panel goes back in front
            Log("recentred at (%.2f %.2f %.2f)", S.recenter.position.x, S.recenter.position.y, S.recenter.position.z);
        }
        if (S.shouldRender || g_config.forceRender) {
            if (S.showStereo && S.eyeValid[0] && S.eyeValid[1]) {
                // the heading at this headset frame (xrWaitFrame returned at its start)
                if (S.eyeWarp) S.statTurnWarped++;
                for (int e = 0; e < 2; e++) {
                    // spacewarp: the warp moved the world already; the runtime corrects head motion only
                    pv[e].pose = S.eyeWarp ? S.eyePose[e] : TurnCorrectedPose(e, w1);
                    pv[e].fov = S.eyeFov[e];
                    pv[e].subImage.swapchain = S.eyes[e].handle;
                    pv[e].subImage.imageRect = {{0, 0}, {(int32_t)S.eyes[e].w, (int32_t)S.eyes[e].h}};
                }
                // submitDepth: each eye's depth (the scene depth at its own size, the DLSS input: its
                // rectangle maps onto the whole eye image)
                // not while the session is only VISIBLE (the SteamVR dashboard is up): with depth layers
                // the dashboard all but froze the game and itself (2026-11-29: xrEndFrame 250-320 ms, game
                // GPU frames of seconds); the dashboard needs no positional reprojection of the scene
                const bool depthFocused = S.sessionState == XR_SESSION_STATE_FOCUSED;
                if (S.depthValid && !depthFocused) {
                    static bool pausedLogged = false;
                    if (!pausedLogged)
                        Log("depth: not submitted while the session is not focused (SteamVR dashboard); resumes when it is");
                    pausedLogged = true;
                }
                // spacewarp: the depth is the unwarped image's (the runtime would pull the warped pixels
                // back): not submitted while warping
                if (S.depthValid && S.eyeWarp) {
                    static bool warpLogged = false;
                    if (!warpLogged) Log("spacewarp: depth not submitted with warped pairs (it matches the unwarped image)");
                    warpLogged = true;
                }
                if (S.depthValid && depthFocused && !S.eyeWarp && S.depthChain[0].handle && S.depthChain[1].handle) {
                    for (int e = 0; e < 2; e++) {
                        XrCompositionLayerDepthInfoKHR& d = depthInfo[e];
                        d.subImage.swapchain = S.depthChain[e].handle;
                        d.subImage.imageRect = S.depthRect[e];
                        d.subImage.imageArrayIndex = 0;
                        d.minDepth = 0.0f;
                        d.maxDepth = 1.0f;
                        d.nearZ = S.depthNear[e];
                        d.farZ = S.depthFar[e];
                        pv[e].next = &d;
                    }
                    if (!S.depthSubmitLogged) {
                        S.depthSubmitLogged = true;
                        Log("depth submitted: first projection layer with depth (%dx%d and %dx%d, nearZ %.3f farZ %.3f m)",
                            S.depthRect[0].extent.width, S.depthRect[0].extent.height, S.depthRect[1].extent.width,
                            S.depthRect[1].extent.height, S.depthNear[0], S.depthFar[0]);
                    }
                }
                proj.space = local;
                proj.viewCount = 2;
                proj.views = pv;
                layers[layerCount++] = (XrCompositionLayerBaseHeader*)&proj;
                if (S.eyeHud && S.hudValid && S.hud.handle && S.hud.w > 0 && S.hudImageH > 0) {
                    // The UI is laid out for the whole window's aspect (the overlay texture's size),
                    // not one eye image's. hudFollow: on the head (view space), else fixed in front
                    // of the recentred position like the menu screen; 2: that, turned after the head.
                    const bool follow = hudFollow == 1 && view != XR_NULL_HANDLE;
                    XrPosef base = S.recenter;
                    // (a frame without a valid head pose keeps the panel where it is)
                    if (hudFollow == 2 && S.hudYawSet && !headOk)
                        base.orientation = {0, sinf(S.hudYaw * 0.5f), 0, cosf(S.hudYaw * 0.5f)};
                    if (hudFollow == 2 && headOk) {
                        const XrVector3f f = QRot(head.pose.orientation, {0, 0, -1});
                        const float headYaw = atan2f(-f.x, -f.z);
                        if (!S.hudYawSet) {
                            const XrVector3f rf = QRot(S.recenter.orientation, {0, 0, -1});
                            S.hudYaw = atan2f(-rf.x, -rf.z);
                            S.hudYawSet = true;
                            S.hudTurning = false;
                        }
                        const float d = (float)WrapAngle(headYaw - S.hudYaw);
                        constexpr float kDeg = 3.14159265f / 180.0f;
                        if (fabsf(d) > g_config.hudFollowAngle * kDeg) S.hudTurning = true;
                        if (S.hudTurning) {
                            // eases in front of the head over ~0.3 s (time constant 0.12 s)
                            const float dt = std::clamp((float)fs.predictedDisplayPeriod * 1e-9f, 0.001f, 0.05f);
                            S.hudYaw = (float)WrapAngle(S.hudYaw + d * std::min(1.0f, dt / 0.12f));
                            if (fabsf(d) < 2.0f * kDeg) S.hudTurning = false;
                        }
                        base.orientation = {0, sinf(S.hudYaw * 0.5f), 0, cosf(S.hudYaw * 0.5f)};
                    }
                    // the HUD panels (one, or the centre panel and the parts' panels), all from the
                    // one HUD swapchain, placed around the HUD's base pose. (CaptureHud left room for
                    // them all within the runtime's layer limit: a part cut out of the centre panel's
                    // copy is never left without its panel.)
                    HudPanelQuad panels[kMaxHudQuads];
                    const int n = std::min(BuildHudPanels(S.hud.w, S.hudImageH, S.hudShownRects, CurvedPanels(), panels),
                                           (int)S.maxLayers - (int)layerCount - ctl::LayersReserved(S.maxLayers));
                    // the controllers point at them in local space (on the head: from the head pose)
                    XrPosef headPose;
                    const bool panelsKnown = !follow || ctl::HeadPose(headPose);
                    const XrPosef hudBase = follow && panelsKnown ? headPose : base;
                    ctl::SetHudFrame(panelsKnown, hudBase, g_config.hudHeight);
                    for (int i = 0; panelsKnown && i < n; i++) {
                        const XrRect2Di& rc = panels[i].rect;
                        ctl::Panel cp;
                        cp.pose = PoseCompose(hudBase, panels[i].pose);
                        cp.w = panels[i].size.width;
                        cp.h = panels[i].size.height;
                        cp.cylinder = panels[i].cylinder;
                        cp.radius = g_config.hudDistance;
                        cp.angle = panels[i].angle;
                        cp.aspect = panels[i].size.width / std::max(panels[i].size.height, 1e-6f);  // (the arc's, for a cylinder)
                        cp.part = panels[i].part;
                        cp.centre = S.hudShownRects.split && i == 0;
                        cp.u0 = (float)rc.offset.x / (float)S.hud.w;
                        cp.v0 = (float)(rc.offset.y % (int32_t)S.hudImageH) / (float)S.hudImageH;
                        cp.u1 = cp.u0 + (float)rc.extent.width / (float)S.hud.w;
                        cp.v1 = cp.v0 + (float)rc.extent.height / (float)S.hudImageH;
                        ctl::AddPanel(cp);
                    }
                    for (int i = 0; i < n; i++) {
                        if (panels[i].cylinder) {  // a cylinder segment: same space and pose as a quad
                            XrCompositionLayerCylinderKHR& c = hudCyls[i];
                            c.space = follow ? view : local;
                            c.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                            c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                            c.subImage.swapchain = S.hud.handle;
                            c.subImage.imageRect = panels[i].rect;
                            c.pose = follow ? panels[i].pose : PoseCompose(base, panels[i].pose);
                            c.radius = g_config.hudDistance;
                            c.centralAngle = panels[i].angle;
                            c.aspectRatio = panels[i].size.width / std::max(panels[i].size.height, 1e-6f);  // arc / height
                            layers[layerCount++] = (XrCompositionLayerBaseHeader*)&c;
                            continue;
                        }
                        XrCompositionLayerQuad& q = hudQuads[i];
                        q.space = follow ? view : local;
                        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                        q.subImage.swapchain = S.hud.handle;
                        q.subImage.imageRect = panels[i].rect;
                        q.pose = follow ? panels[i].pose : PoseCompose(base, panels[i].pose);
                        q.size = panels[i].size;
                        layers[layerCount++] = (XrCompositionLayerBaseHeader*)&q;
                    }
                }
            } else if (!S.showStereo && S.quadValid && S.quad.handle) {
                layers[layerCount++] = MenuLayer(local, quad, cyl);
                ctl::Panel cp;  // the whole game window, as submitted
                if (layers[layerCount - 1]->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                    cp.pose = cyl.pose;
                    cp.cylinder = true;
                    cp.radius = cyl.radius;
                    cp.angle = cyl.centralAngle;
                    cp.aspect = cyl.aspectRatio;
                } else {
                    cp.pose = quad.pose;
                    cp.w = quad.size.width;
                    cp.h = quad.size.height;
                }
                ctl::AddPanel(cp);
            }
        }
    }

    // the controllers: pointing (cursor, clicks, HUD part moves; no lock held), then their layer,
    // drawn last over every panel
    // switching to the flat screen (also when VR is off for good): the session drains until STOPPING with no
    // pointing, and nothing a controller holds stays pressed
    if (S.vrOff) ctl::CancelInput();
    else ctl::Interact(std::clamp((float)fs.predictedDisplayPeriod * 1e-9f, 0.001f, 0.05f));
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        const uint32_t cap = std::min<uint32_t>(S.maxLayers, (uint32_t)(sizeof(layers) / sizeof(layers[0])));
        ctl::LayersReserved(S.maxLayers);  // refreshes the reservation Render's quad branch checks (the menu has no HUD pass)
        if ((S.shouldRender || g_config.forceRender) && layerCount < cap)
            layerCount += ctl::Render(S.cQueue, local, layers + layerCount, cap - layerCount);
    }

    // 4. hand the images back (the runtime waits on the queue for the copies) and end the frame
    for (int i = 0; i < kChains; i++)
        if (written[i]) {
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(chains[i]->handle, &ri);
        } else if (copy[i]) {
            HoldImage(*chains[i], idx[i]);  // nothing recorded: keep showing the previous image
        }
    ctl::Release();
    XrFrameEndInfo fe{XR_TYPE_FRAME_END_INFO};
    fe.displayTime = fs.predictedDisplayTime;
    fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    LARGE_INTEGER e0 = Now();
    {
        std::lock_guard<std::mutex> chainLock(S.chainMtx);
        fe.layerCount = gen == S.chainGen ? layerCount : 0;  // swapchains rebuilt since the snapshot
        fe.layers = layers;
        r = xrEndFrame(session, &fe);
    }
    LARGE_INTEGER e1 = Now();
    if (XR_FAILED(r)) Log("xrEndFrame failed %d", r);

    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    S.compUsingChains = false;
    // compositor timing (log summary every 10 s; per-frame CSV with profile=1)
    double tw = Seconds(w0, w1), tb = Seconds(w1, b1), ta = Seconds(a0, a1), te = Seconds(e0, e1);
    S.cWait += tw;
    S.cBegin += tb;
    S.cAcquire += ta;
    S.cEnd += te;
    S.cWaitTot += tw;
    S.cEndTot += te;
    if (!rewarp) S.cEyeImages += (copy[0] ? 1 : 0) + (copy[1] ? 1 : 0);
    if (g_config.profile) {
        if (!S.compCsv) {
            S.compCsv = _wfopen((ModuleDir() + L"fs25vr_compositor.csv").c_str(), L"w");
            if (S.compCsv)
                fprintf(S.compCsv, "headset_frame,wait_frame_ms,begin_frame_ms,acquire_images_ms,end_frame_ms,"
                                   "left_new,right_new,menu_new,layers,should_render\n");
        }
        if (S.compCsv) {
            fprintf(S.compCsv, "%llu,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%u,%d\n", (unsigned long long)S.compTotal, tw * 1000,
                    tb * 1000, ta * 1000, te * 1000, copy[0], copy[1], copy[2], (unsigned)fe.layerCount,
                    S.shouldRender);
            if ((S.compTotal % 90) == 0) fflush(S.compCsv);
        }
    }
    S.compTotal++;
    (void)copied;
}

// Async mode: the OpenXR frame loop runs here at the headset's rate, independent of the game.
bool QueryVram(double& useMb, double& budgetMb, double& sharedMb);
void LogGpuScheduling(ID3D12CommandQueue* queue, ID3D12Device* dev);

// Diagnostics periods: 0 = the session not focused (the SteamVR dashboard, or VISIBLE at a session
// start), 1 = a session's first 30 s. Running line every 2 s, summary at the end. Compositor
// thread (it keeps running while the game thread stalls), state lock held.
struct DiagPeriod {
    bool          on = false;
    LARGE_INTEGER t0{}, tLine{};
    // running totals at the start and at the last line
    uint64_t      games0 = 0, gamesL = 0, comp0 = 0, compL = 0;
    double        wait0 = 0, waitL = 0, end0 = 0, endL = 0, held0 = 0, heldL = 0;
    prof::Totals  gpu0{}, gpuL{};
    double        maxFrame = 0, maxFrameL = 0;  // longest game frame (s): period / since the last line (game thread)
    double        engage = -1;                  // s from VISIBLE to the pacing cap (-1: not engaged)
};
DiagPeriod g_diag[2];
const char* const kDiagName[2] = {"dashboard", "session start"};

void DiagLine(DiagPeriod& p, int which, const char* head, double sec, uint64_t games, double maxFrame, uint64_t comp,
              double wait, double end, double held, const prof::Totals& gpu, const prof::Totals& gpuFrom,
              double openFrame)
{
    char gpuText[96] = "GPU n/a (profile=0)";
    if (prof::Enabled()) {
        const uint64_t n = gpu.samples - gpuFrom.samples;
        if (n)
            snprintf(gpuText, sizeof(gpuText), "GPU game %.1f ms, VR copy %.2f ms per frame (%llu timed)",
                     (gpu.gpuFrame - gpuFrom.gpuFrame) / n, (gpu.gpuVr - gpuFrom.gpuVr) / n, (unsigned long long)n);
        else
            snprintf(gpuText, sizeof(gpuText), "GPU no frame timed");
    }
    char engage[64];
    if (which != 0) snprintf(engage, sizeof(engage), "%s", S.sessionState == XR_SESSION_STATE_FOCUSED ? "focused" : "not focused");
    else if (p.engage >= 0) snprintf(engage, sizeof(engage), "pacing engaged after %.0f ms", p.engage * 1000);
    else snprintf(engage, sizeof(engage), "pacing %s", g_config.dashboardFps > 0 ? "not engaged" : "off (dashboardFps=0)");
    double use = 0, budget = 0, shared = 0;
    const bool vram = QueryVram(use, budget, shared);
    const double cn = (double)std::max<uint64_t>(1, comp);
    Log("diag %s %s %.1f s: game %llu frames (%.1f/s, avg %.0f ms, longest %.0f ms, current %.0f ms), %s; "
        "headset %.1f fps, xrWaitFrame %.1f ms, xrEndFrame %.1f ms; %s; held %.0f%%; vram %.0f/%.0f MB (%.0f%%)%s",
        kDiagName[which], head, sec, (unsigned long long)games, sec > 0 ? games / sec : 0.0,
        games ? sec / games * 1000 : 0.0, maxFrame * 1000, openFrame * 1000, gpuText, sec > 0 ? comp / sec : 0.0,
        wait / cn * 1000, end / cn * 1000, engage, sec > 0 ? 100.0 * held / sec : 0.0, use, budget,
        budget > 0 ? 100.0 * use / budget : 0.0, vram ? "" : " (no query)");
}

void DiagUpdate(const prof::Totals& gpu, bool stopping)
{
    const LARGE_INTEGER now = Now();
    const bool live = !stopping && S.session && S.running && !S.vrOff && !S.fatal;
    const double held = S.tHeldTot + (S.holdSince.QuadPart ? Seconds(S.holdSince, now) : 0.0);
    const bool want[2] = {live && S.sessionState == XR_SESSION_STATE_VISIBLE,
                          live && S.sessionRunAt.QuadPart && Seconds(S.sessionRunAt, now) < 30.0};
    const double openFrame = S.lastPostPresent.QuadPart ? Seconds(S.lastPostPresent, now) : 0.0;
    for (int i = 0; i < 2; i++) {
        DiagPeriod& p = g_diag[i];
        if (want[i] && !p.on) {
            p = DiagPeriod{};
            p.on = true;
            p.t0 = p.tLine = i == 1 ? S.sessionRunAt : S.visibleAt.QuadPart ? S.visibleAt : now;
            p.games0 = p.gamesL = S.gameFramesTot;
            p.comp0 = p.compL = S.compTotal;
            p.wait0 = p.waitL = S.cWaitTot;
            p.end0 = p.endL = S.cEndTot;
            p.held0 = p.heldL = held;
            p.gpu0 = p.gpuL = gpu;
            continue;
        }
        if (!p.on) continue;
        if (i == 0 && p.engage < 0 && S.dashFps && S.dashEngagedAt.QuadPart >= p.t0.QuadPart)
            p.engage = Seconds(p.t0, S.dashEngagedAt);
        if (!want[i]) {
            const char* why = !live ? "ended (VR stopped)" : i == 0 ? "closed after" : "summary, first";
            DiagLine(p, i, why, Seconds(p.t0, now), S.gameFramesTot - p.games0, std::max(p.maxFrame, openFrame),
                     S.compTotal - p.comp0, S.cWaitTot - p.wait0, S.cEndTot - p.end0, held - p.held0, gpu, p.gpu0,
                     openFrame);
            p.on = false;
            if (i == 1) {
                S.sessionRunAt.QuadPart = 0;  // once per session
                int chains = 0;
                for (const Chain* c : {&S.eyes[0], &S.eyes[1], &S.quad, &S.hud, &S.depthChain[0], &S.depthChain[1]})
                    chains += c->handle != XR_NULL_HANDLE;
                Log("diag session start: render %ux%u, eye swapchains %ux%u, %d OpenXR swapchains", S.bbW, S.bbH,
                    S.eyes[0].w, S.eyes[0].h, chains);
                S.schedLogPending = true;  // (SteamVR's compositor runs now; logged outside the lock)
            }
            continue;
        }
        // every 2 s for the first 20 s of a period, then every 30 s (a dashboard left open for long)
        if (Seconds(p.tLine, now) >= (Seconds(p.t0, now) < 20.0 ? 2.0 : 30.0)) {
            char head[32];
            snprintf(head, sizeof(head), "+%.0f s, last", Seconds(p.t0, now));
            DiagLine(p, i, head, Seconds(p.tLine, now), S.gameFramesTot - p.gamesL, std::max(p.maxFrameL, openFrame),
                     S.compTotal - p.compL, S.cWaitTot - p.waitL, S.cEndTot - p.endL, held - p.heldL, gpu, p.gpuL,
                     openFrame);
            p.tLine = now;
            p.gamesL = S.gameFramesTot;
            p.compL = S.compTotal;
            p.waitL = S.cWaitTot;
            p.endL = S.cEndTot;
            p.heldL = held;
            p.gpuL = gpu;
            p.maxFrameL = 0;
        }
    }
}

// Game thread, state lock held, after each game Present: the game frame time for the periods.
void DiagGameFrame(LARGE_INTEGER now)
{
    if (S.lastPostPresent.QuadPart) {
        const double d = Seconds(S.lastPostPresent, now);
        for (DiagPeriod& p : g_diag)
            if (p.on) p.maxFrame = std::max(p.maxFrame, d), p.maxFrameL = std::max(p.maxFrameL, d);
    }
    S.lastPostPresent = now;
    S.gameFramesTot++;
}

void CompositorLoop()
{
    Log("compositor thread started");
    while (S.compRun) {
        bool running;
        ID3D12CommandQueue* schedQueue = nullptr;
        ID3D12Device* schedDevice = nullptr;
        // (outside the state lock: the profiler's own lock is never taken inside it)
        const prof::Totals gpu = prof::Enabled() ? prof::GetTotals() : prof::Totals{};
        {
            std::lock_guard<std::recursive_mutex> lock(S.mtx);
            PollEvents();
            DiagUpdate(gpu, false);
            if (S.schedLogPending && S.queue && S.device) {
                schedQueue = S.queue, schedDevice = S.device;
                schedQueue->AddRef(), schedDevice->AddRef();
            }
            S.schedLogPending = false;
            if (!S.session) {
                if (schedQueue) schedQueue->Release(), schedDevice->Release();
                break;
            }
            running = S.running;
        }
        if (schedQueue) {  // a process snapshot: not with the game waiting on the lock
            LogGpuScheduling(schedQueue, schedDevice);
            schedQueue->Release(), schedDevice->Release();
        }
        if (!running) {
            Sleep(10);
            continue;
        }
        CompositorFrame();
    }
    const prof::Totals gpu = prof::Enabled() ? prof::GetTotals() : prof::Totals{};
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    DiagUpdate(gpu, true);  // open periods end here (a restarted compositor starts new ones)
    S.compAlive = false;
    S.compStopped.notify_all();
    Log("compositor thread stopped");
}

void StartCompositor()
{
    if (!S.async || S.compAlive) return;
    S.compRun = true;
    S.compAlive = true;
    std::thread(CompositorLoop).detach();  // lives until the session ends (or the process exits)
}

void OnPresentImpl(IDXGISwapChain* swap, LARGE_INTEGER onPresentStart)
{
    // e.g. a device change that could not stop the compositor: the old GPU objects must not be
    // used with the new device's backbuffers
    if (S.fatal) return;
    // no compositor thread (flat screen, or before the first session): the instance's events are
    // read here, so a lost instance (the runtime quit) is noticed and made again
    if (S.async && !S.compAlive && S.instance) PollEvents();
    UpdateVrSize();  // the headset's size for the game window (SteamVR's resolution setting)
    if (!S.session) {
        if (TryInit()) StartCompositor();
    }
    if (S.async) {
        if (S.session && !S.compAlive) StartCompositor();
        if (!S.running) return;
        ProcessSamples();
        CopyFrame(swap);
        return;
    }
    PollEvents();
    if (S.running && !S.frameBegun) BeginFrame();
    if (!S.running || !S.frameBegun) return;
    ProcessSamples();
    CopyFrame(swap);
    SubmitFrame();
}

void LogVram(const char* when);
void LogStats()
{
    S.statPresents++;
    if (S.cur.eye >= 0) S.statStereo++;
    if (S.cur.eye >= 0 && S.curBoth) S.statBoth++;
    S.curBoth = false;
    LARGE_INTEGER t = Now();
    if (S.statLastPresent.QuadPart) S.statWorstFrame = std::max(S.statWorstFrame, Seconds(S.statLastPresent, t));
    S.statLastPresent = t;
    ULONGLONG now = GetTickCount64();
    if (!S.statStart) S.statStart = now;
    if (now - S.statStart < 10000) return;
    double sec = (now - S.statStart) / 1000.0;
    double n = (double)std::max<uint64_t>(1, S.statPresents);
    // a two-plane frame updates both eyes, an alternating one only its own eye
    double eyeUpdates = (S.statBoth + (S.statStereo - S.statBoth) / 2.0) / sec;
    Log("frame rate: %.1f fps, slowest frame %.1f ms (%.1f stereo frames/s, %.1f of them both eyes = %.1f updates per eye/s), render %ux%u%s",
        S.statPresents / sec, S.statWorstFrame * 1000, S.statStereo / sec, S.statBoth / sec, eyeUpdates, S.bbW, S.bbH,
        S.shouldRender ? "" : " [headset not rendering]");
    Log("  per frame CPU: game %.1f ms, VR submit %.1f ms, Present %.1f ms, waiting for headset %.1f ms%s",
        S.tGame / n * 1000, S.tSubmit / n * 1000, S.tPresent / n * 1000, S.async ? 0.0 : S.tWait / n * 1000,
        S.async ? " (async: headset paced separately)" : "");
    Log("  game thread waits: state lock %.2f ms, free headset image %.2f ms per frame", S.tLockWait / n * 1000,
        S.tChainWait / n * 1000);
    if (S.async) {
        double cn = (double)std::max<uint64_t>(1, S.compFrames);
        Log("  compositor: %.1f headset frames/s, %.1f new eye images/s; per headset frame: wait %.1f ms, "
            "begin %.2f ms, image acquire %.2f ms, end %.2f ms",
            S.compFrames / sec, S.cEyeImages / sec, S.cWait / cn * 1000, S.cBegin / cn * 1000,
            S.cAcquire / cn * 1000, S.cEnd / cn * 1000);
        if (S.statStereo > S.statBoth)
            Log("  stereo pairs straddling a headset frame (both eyes from one head pose): %.0f%%",
                100.0 * S.statPairsAligned / std::max(1.0, (S.statStereo - S.statBoth) / 2.0));
        if (S.statStereo && g_config.turnReprojection) {
            if (S.statTurnWarped)  // (spacewarp: those frames bypass TurnCorrectedPose; the warp moved the world)
                Log("  turn correction: off for warped frames (%llu headset frames); largest on the others %.1f deg",
                    (unsigned long long)S.statTurnWarped, S.statTurnMax * 57.2958);
            else
                Log("  turn correction: largest %.1f deg (%s)", S.statTurnMax * 57.2958,
                    S.turnCount ? "mod reports the camera heading" : "no heading from the mod");
        }
        S.statTurnWarped = 0;
        if (S.swCan) {  // (silent in a session that cannot warp)
            const warp::Stats ws = warp::TakeStats();
            Log("  spacewarp: %llu pairs warped, %llu not (last reason: %s; %llu of them still submitted plain); %llu headset "
                "frames warped (%llu of them a held pair again; %llu not possible); game frame %.1f ms measured, display "
                "times %.1f ms apart; GPU: field pass %.3f ms per pair, warp %.3f ms per headset frame (both eyes)%s",
                (unsigned long long)S.swPairs, (unsigned long long)S.swPairsNo, S.swLastWhy ? S.swLastWhy : "-",
                (unsigned long long)S.swPlainOnly, (unsigned long long)S.swFrames, (unsigned long long)S.swRewarps,
                (unsigned long long)S.swCannot, S.swDtN ? S.swDtSum / S.swDtN * 1000.0 : 0.0,
                S.swDtN ? S.swDispSum / S.swDtN * 1000.0 : 0.0, ws.fields ? ws.fieldMs / ws.fields : 0.0,
                ws.warps ? ws.warpMs / ws.warps : 0.0, g_config.spacewarpDebug == 1 ? "; DEBUG VIEW (spacewarpDebug=1)" : "");
            if (S.interp) {
                const uint64_t all = S.inInterp + S.inReal + S.inHeld + S.inPlain;
                Log("  spacewarp interpolation: %llu headset frames: %llu interpolated, %llu the real game frame, %llu held (the next one "
                    "late), %llu plain (last reason: %s); shown %.1f ms later for it; GPU %.3f ms per headset frame (%.3f ms per interpolated one, both eyes)",
                    (unsigned long long)all, (unsigned long long)S.inInterp, (unsigned long long)S.inReal, (unsigned long long)S.inHeld,
                    (unsigned long long)S.inPlain, S.inWhy ? S.inWhy : "-", S.inInterp ? S.inDelaySum / S.inInterp / 1e6 : 0.0,
                    ws.warps && all ? ws.warpMs / ws.warps * S.inInterp / all : 0.0, ws.warps ? ws.warpMs / ws.warps : 0.0);
                S.inInterp = S.inReal = S.inHeld = S.inPlain = 0;
                S.inWhy = nullptr;
                S.inDelaySum = 0;
            }
            if (ws.px) {
                const double px = (double)ws.px;
                Log("  spacewarp splat (every 256th display pixel, %llu sampled): moved %.1f%%, a surface blended at its "
                    "edge %.2f%%, holes filled from the background %.2f%%, nothing found (the pixel's own source) %.3f%%",
                    (unsigned long long)ws.px, 100.0 * ws.moving / px, 100.0 * ws.edges / px, 100.0 * ws.holes / px,
                    100.0 * ws.own / px);
            }
            S.swPairs = S.swPairsNo = S.swFrames = S.swRewarps = S.swPlainOnly = S.swCannot = S.swDtN = 0;
            S.swDtSum = S.swDispSum = 0;
            S.swLastWhy = nullptr;
        }
        S.statPairsAligned = 0;
        S.statTurnMax = 0;
        if (S.statLockFrames) {
            const double hz = S.tickPeriod > 0 ? 1e9 / S.tickPeriod : 0;
            Log("  frame lock: %.1f fps (every %d headset frames at %.1f Hz), %s; "
                "pairs on time %llu, late %llu, dropped %llu; game overran its slot %llu times; paced %.1f ms per frame%s",
                hz / S.lockN, S.lockN, hz, AgeText().c_str(), (unsigned long long)S.statOnTime,
                (unsigned long long)S.statLate, (unsigned long long)S.statDropped, (unsigned long long)S.statOverrun,
                S.tLockSleep / n * 1000, S.dashFps ? " [SteamVR dashboard open: capped, N above is the normal one]" : "");
        }
        S.statOnTime = S.statLate = S.statDropped = S.statOverrun = S.statLockFrames = 0;
        S.tLockSleep = 0;
        S.compFrames = 0;
        S.cWait = S.cBegin = S.cAcquire = S.cEnd = 0;
        S.cEyeImages = 0;
    }
    if (prof::Enabled()) {
        prof::Summary g = prof::TakeSummary();
        Log("  per frame GPU: game %.2f ms (left eye %.2f, right eye %.2f), VR copy %.2f ms; main loop CPU left %.2f / right %.2f ms",
            g.gpuFrame, g.gpuFrameL, g.gpuFrameR, g.gpuVr, g.runFrameL, g.runFrameR);
    }
    LogVram(nullptr);
    S.statPresents = S.statStereo = S.statBoth = 0;
    S.statWorstFrame = 0;
    S.tGame = S.tWait = S.tSubmit = S.tPresent = S.tLockWait = S.tChainWait = 0;
    S.statStart = now;
}

void PostPresentLocked();

// The GPU's local (dedicated) memory: what the game process uses against the budget Windows gives it
// (usage above the budget = paging, multi-second stalls). Logged with the 10 s stats and when the
// SteamVR dashboard opens or closes. Game thread.
// Any thread (the compositor's diagnostics too).
bool QueryVram(double& useMb, double& budgetMb, double& sharedMb)
{
    static std::mutex m;
    static IDXGIAdapter3* adapter = nullptr;
    static bool failed = false;
    std::lock_guard<std::mutex> lock(m);
    if (!adapter && !failed && S.device) {
        IDXGIFactory4* f = nullptr;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
            if (FAILED(f->EnumAdapterByLuid(S.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)))) adapter = nullptr;
            f->Release();
        }
        if (!adapter) {
            failed = true;
            Log("vram: no adapter query (IDXGIAdapter3)");
        }
    }
    if (!adapter) return false;
    DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
    if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) return false;
    if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared))) shared = {};
    const double mb = 1.0 / (1024.0 * 1024.0);
    useMb = local.CurrentUsage * mb;
    budgetMb = local.Budget * mb;
    sharedMb = shared.CurrentUsage * mb;
    return true;
}

void LogVram(const char* when)
{
    double use = 0, budget = 0, shared = 0;
    if (!QueryVram(use, budget, shared)) return;
    Log("  vram%s%s: game uses %.0f of a %.0f MB budget (%.0f%%)%s; shared %.0f MB", when ? " " : "", when ? when : "",
        use, budget, budget > 0 ? 100.0 * use / budget : 0.0, use > budget ? " OVER BUDGET: paging" : "", shared);
}

// The SteamVR dashboard is open (session VISIBLE: shown, but without input focus): the game's frame
// rate is capped to dashboardFps so the GPU has room for the dashboard (both lagged badly while the
// game took all of it, 2026-11-29); the compositor keeps showing the newest pair at the headset
// rate. Async submission only: in sync mode the game thread itself waits in xrWaitFrame. Game
// thread, state lock held. Returns the cap (0: none) and logs each change.
int DashboardFps()
{
    const int fps = g_config.dashboardFps > 0 && S.async && S.running && !S.vrOff && !S.fatal &&
                            S.sessionState == XR_SESSION_STATE_VISIBLE
                        ? g_config.dashboardFps
                        : 0;
    if (fps != S.dashFps) {
        if (fps) {
            S.dashEngagedAt = Now();
            Log("dashboard: game paced to %d fps while the SteamVR dashboard is open (%.0f ms after it went VISIBLE)", fps,
                S.visibleAt.QuadPart ? Seconds(S.visibleAt, S.dashEngagedAt) * 1000 : -1.0);
            LogVram("at dashboard open");
        } else {
            Log("dashboard: closed, normal pacing");
            LogVram("at dashboard close");
            // the frame lock goes on with the N and controller state it had: only the window that
            // spans the throttled frames is not evidence
            ResetWindow(S.tick);
            S.probeGrace = true;
        }
        S.dashFps = fps;
    }
    return fps;
}

// Frame lock (game thread, right after Present, state lock held): the next game frame starts just
// after headset frame slot + N begins (or, after an overrun, just after the next headset frame
// that has not begun yet). Returns the QPC time to sleep until (0: not paced). With the dashboard
// open (DashboardFps) N is at least the headset frames per capped game frame, and the controller
// learns nothing from those frames; without the frame lock the game sleeps to 1 / cap after the
// start of its last frame.
// dashboardHold experiment: the dashboard is open (session VISIBLE) and the compositor thread keeps
// the headset fed with the last images. State lock held.
bool HoldWanted()
{
    return g_config.dashboardHold > 0 && S.async && S.compAlive && S.compRun && S.session && S.running && !S.vrOff && S.vrWant.load() != 0 &&
           !S.fatal && S.sessionState == XR_SESSION_STATE_VISIBLE;
}

LONGLONG NextSlot(bool stereo)
{
    const bool want = FrameLockWanted(stereo);
    if (want != S.lockOn) {
        Log("frame lock %s", want ? "on" : g_config.frameLock == 0 ? "off" : "paused (two-plane stereo frames only)");
        S.lockOn = want;
    }
    const int dash = DashboardFps();
    const bool held = HoldWanted();  // dashboardHold: no evidence either
    if (!want) {
        S.slot = -1;
        if (!dash || !S.tFrameStart.QuadPart) return 0;
        const LONGLONG wake = S.tFrameStart.QuadPart + (LONGLONG)(1e9 / dash * QpcPerNs());
        return wake > Now().QuadPart ? wake : 0;
    }
    int lockN = S.lockN;
    if (dash) lockN = std::max(lockN, (int)std::ceil(1e9 / S.tickPeriod / dash - 0.01));
    const double perTick = S.tickPeriod * QpcPerNs();
    const LONGLONG phase = (LONGLONG)(1e6 * QpcPerNs());  // 1 ms after the compositor's xrWaitFrame returns
    const LONGLONG now = Now().QuadPart;
    int64_t t = S.slot >= 0 ? S.slot + lockN : S.tick + 1;
    if (t > S.tick + 2 * lockN + 2) t = S.tick + 1;  // stale (e.g. the clock restarted)
    if (TickQpc(t) + phase < now) {
        if (S.slot >= 0) {
            if (!dash && !held) S.winOverruns++;
            S.statOverrun++;
        }
        int64_t ahead = (int64_t)std::ceil((double)(now - phase - S.tickQpc.QuadPart) / perTick);
        t = S.tick + std::max<int64_t>(0, ahead);
    }
    S.slot = t;
    S.slotN = lockN;
    if (!dash && !held) S.winFrames++;
    S.statLockFrames++;
    return TickQpc(t) + phase;
}

void SleepUntil(LONGLONG qpc)
{
    static HANDLE timer = [] {
        HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                          TIMER_ALL_ACCESS);
        return h ? h : CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }();
    LONGLONG left = qpc - Now().QuadPart;
    if (left <= 0) return;
    double ns = std::min((double)left / QpcPerNs(), 100e6);  // never more than 100 ms
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(ns / 100);  // relative, 100 ns units
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, 200);
            return;
        }
    }
    Sleep(std::max<DWORD>(1, (DWORD)(ns / 1e6)));
}

// Game thread, no lock held: with dashboardHold, holds the game after its Present (so it queues no
// new GPU work) until the session is focused again, VR stops, or dashboardHold seconds pass (then
// this frame and the next go on: a pair with alternating eyes). Never longer than 4 s (the key's
// limit): the game's window would count as hung at 5 s without its messages.
void HoldForDashboard()
{
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        if (!HoldWanted()) {
            S.holdLogged = false;
            S.holdPass = 0;
            return;
        }
        if (S.holdPass > 0) {
            S.holdPass--;
            return;
        }
        if (!S.holdLogged) {
            Log("dashboard: game held after Present (dashboardHold=%d: one game frame pair every %d s)",
                g_config.dashboardHold, g_config.dashboardHold);
            S.holdLogged = true;
        }
    }
    const LARGE_INTEGER h0 = Now();
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        S.holdSince = h0;
    }
    const double limit = std::clamp(g_config.dashboardHold, 1, 3);
    const char* why = nullptr;  // (null: timed out)
    while (true) {
        Sleep(5);
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        if (!HoldWanted()) {
            why = S.sessionState == XR_SESSION_STATE_FOCUSED ? "focused" : "VR stopped or not visible";
            break;
        }
        if (Seconds(h0, Now()) >= limit) {
            S.holdPass = 1;
            break;
        }
    }
    const LARGE_INTEGER h1 = Now();
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    S.tHeldTot += Seconds(h0, h1);
    S.holdSince.QuadPart = 0;
    S.slot = -1;  // the frame lock's slot is long past: start again
    if (why) {
        Log("dashboard: hold released (%s) after %.0f ms", why, Seconds(h0, h1) * 1000);
        S.holdLogged = false;
        if (!S.dashFps) {  // (with dashboardFps DashboardFps does this when the dashboard closes)
            ResetWindow(S.tick);
            S.probeGrace = true;
        }
    }
}

void OnPostPresent()
{
    LONGLONG wake = 0;
    bool hold = false;
    {
        LARGE_INTEGER lockStart = Now();
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        S.tLockWait += Seconds(lockStart, Now());
        DiagGameFrame(lockStart);
        const bool stereo = S.cur.eye >= 0 && S.curBoth;  // the frame just presented (LogStats resets it)
        PostPresentLocked();
        wake = NextSlot(stereo);
        hold = HoldWanted();
        if (!hold) S.holdLogged = false, S.holdPass = 0;
        if (!wake && !hold) {
            S.tFrameStart = Now();
            return;
        }
    }
    // paced: wait without the state lock (the compositor and the mod's view queries need it)
    LARGE_INTEGER s0 = Now();
    for (int i = 0; wake && i < 8 && Now().QuadPart < wake; i++) SleepUntil(wake);
    LARGE_INTEGER s1 = Now();
    if (hold) HoldForDashboard();  // (its time is not pacing: diag lines report it as held)
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    S.tLockSleep += Seconds(s0, s1);
    S.tFrameStart = hold ? Now() : s1;
}

void PostPresentLocked()
{
    if (S.tPresentStart.QuadPart) {
        S.cur.present = Seconds(S.tPresentStart, Now());
        S.tPresent += S.cur.present;
    }
    S.tPresentStart.QuadPart = 0;
    S.presentCount++;
    S.cur.wait = 0;
    if (S.running && !S.async) BeginFrame();
    prof::EndFrame(S.curFrame, S.cur);
    LogStats();
    if ((S.presentCount % 60) == 0) {
        std::wstring trigger = ModuleDir() + L"fs25vr_dump.txt";
        if (GetFileAttributesW(trigger.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(trigger.c_str());
            S.dumpRemaining = 4;
            Log("dump: saving the next 4 stereo frames");
        }
    }
}

void OnResizeBuffers()
{
    fov::OnResizeBuffers();  // (its swap chain buffers are looked up again at the next Present)
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (!S.fatal) WaitGpuIdle();  // after a failed device switch the old queue may be hung
}

bool IsRunning()
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    return S.running && !S.fatal && !S.vrOff;
}

bool SetVrWanted(bool on)
{
    S.vrWant = on ? 1 : 0;  // (applied at the next Present)
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    return !S.fatal;
}

bool VrWanted()
{
    const int want = S.vrWant;
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (S.fatal) return false;
    return want >= 0 ? want == 1 : !S.vrOff;
}

bool GetView(EyeView& out)
{
    LARGE_INTEGER lockStart = Now();
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    S.tLockWait += Seconds(lockStart, Now());
    if (!S.running || S.vrOff || S.bbW == 0) return false;
    uint64_t target = S.presentCount + (uint64_t)S.lag;
    if (S.cachedFrame == target) {
        out = S.cached;
        return true;
    }

    // A view asked again for the same frame (cache reset in between, e.g. the mode changed) after
    // the engine already rendered or rejected it as a two-plane frame: the record must stay as
    // rendered, so the same head pose is returned whatever the mode is now.
    const FrameRecord& used = S.ring[target % kRing];
    if (used.frame == target && used.both && (used.latched || used.rejected)) {
        out = used.headView;
        S.cached = out;
        S.cachedFrame = target;
        return true;
    }
    if (PlanesMode()) return GetHeadView(target, out);

    int eye = EyeOfFrame(target);
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = S.predictedTime + (XrTime)(S.lag + (S.async ? 1 : 0)) * S.predictedPeriod;
    // Both eyes of a pair are shown together, so both come from ONE view query, like a stereo
    // camera: the same display time and the same tracking sample, i.e. exactly one head pose.
    // Querying per eye gives two slightly different head poses (and, when a headset frame starts
    // between the two renders, display times a whole headset frame apart); streaming runtimes that
    // reproject with a single head pose then show the other eye jittering.
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    if (S.async && IsSecondOfPair(target) && S.pairViewFrame == target - 1) {
        views[0] = S.pairViews[0];
        views[1] = S.pairViews[1];
        if (li.displayTime != S.pairTime) S.statPairsAligned++;
    } else {
        li.space = S.local;
        XrViewState vs{XR_TYPE_VIEW_STATE};
        uint32_t n = 0;
        if (XR_FAILED(xrLocateViews(S.session, &li, &vs, 2, &n, views)) || n != 2) return false;
        if (!(vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
        S.pairViews[0] = views[0];
        S.pairViews[1] = views[1];
        S.pairTime = li.displayTime;
        NoteFov(views[0].fov);  // (the window's VR size, UpdateVrSize)
        S.pairViewFrame = target;
    }

    FrameRecord& rec = S.ring[target % kRing];
    rec.frame = target;
    rec.eye = eye;
    rec.pose = views[eye].pose;
    rec.hasYaw = false;  // set by SetTurn once the mod has placed the camera
    rec.both = rec.committed = rec.latched = false;
    rec.second = IsSecondOfPair(target);
    rec.liveGen = S.liveGen;
    ComputeProjection(views[eye].fov, (float)S.bbW / (float)S.bbH, out, rec.fov);

    XrPosef p = PoseCompose(PoseInverse(S.recenter), views[eye].pose);
    float s = g_config.worldScale;
    out.eye = eye;
    out.pos[0] = p.position.x * s;
    out.pos[1] = p.position.y * s;
    out.pos[2] = p.position.z * s;
    out.quat[0] = p.orientation.x;
    out.quat[1] = p.orientation.y;
    out.quat[2] = p.orientation.z;
    out.quat[3] = p.orientation.w;
    out.frame = target;
    out.second = rec.second;
    S.cached = out;
    S.cachedFrame = target;
    return true;
}

bool BeginStereoFrame(uint32_t bbW, uint32_t bbH, StereoFrame& out)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (!S.running || S.vrOff || !PlanesMode() || bbW < 2 || bbH == 0) return false;
    // the view the mod placed the camera for this frame (GetView's target)
    uint64_t target = S.presentCount + (uint64_t)S.lag;
    FrameRecord& rec = S.ring[target % kRing];
    if (rec.frame != target || !rec.both || !rec.committed || rec.rejected) return false;
    if (!rec.latched) {
        BuildStereoFrame(rec, bbW, bbH, rec.planes);
        if (rec.planes.cullClipped) {
            S.planesUnfit = true;
            rec.rejected = true;
            Log("two-plane: an eye view reaches 90 degrees or more off the head axis, which one culling frustum cannot hold; eyes alternate");
            return false;
        }
        rec.latched = true;
    } else if (rec.planes.plane[0].w != bbW / 2 || rec.planes.plane[0].h != bbH) {
        // a second render with another backbuffer size in the same frame renders mono: this
        // frame is then not shown as a pair (for good: later renders do not re-arm it)
        rec.latched = false;
        rec.rejected = true;
        return false;
    }
    out = rec.planes;
    return true;
}

// ---------------------------------------------------------------------------------------------
// HUD parts (hudSplit): the Lua mod reports where each part drew this frame (SetHudElementRect);
// CaptureHud turns that into the panels of the frame's HUD image (UpdateHudParts).

namespace {

constexpr float kHudGridX = 1.0f / 480.0f, kHudGridY = 1.0f / 270.0f;  // 4 pixels at 1920 x 1080
constexpr double kHudHold = 1.0;         // seconds a part keeps its panel after it last drew
constexpr double kHudShrinkWindow = 1.0; // seconds of reports a panel shrinks to fit (it grows at once)
constexpr float kHudMaxArea = 0.25f;     // a part drawing over more of the screen stays on the centre panel
constexpr float kHudLeaveArea = 0.225f;  // ... until it draws under this (no flipping at the limit)

void RectUnion(float* a, const float* b)
{
    a[0] = std::min(a[0], b[0]), a[1] = std::min(a[1], b[1]);
    a[2] = std::max(a[2], b[2]), a[3] = std::max(a[3], b[3]);
}

bool RectsOverlap(const float* a, const float* b)
{
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}

// Under the state lock: the saved placements, once (the profile folder is known by then)
void LoadHudRegistry()
{
    if (S.hudLayoutLoaded) return;
    S.hudLayoutLoaded = true;
    const bool found = LoadHudLayout(S.hudLayout);
    Log("HUD layout: %zu saved panel placement%s%s", S.hudLayout.size(), S.hudLayout.size() == 1 ? "" : "s",
        found ? "" : " (no hudLayout.xml)");
    S.hudParts.clear();
    S.hudParts.push_back({});
    S.hudParts[vr::kHudCentrePart].key = "centre";
    for (const HudLayoutEntry& e : S.hudLayout)
        if (e.key == "centre") {
            HudPart& c = S.hudParts[vr::kHudCentrePart];
            c.yaw = std::clamp(e.yaw, -180.0f, 180.0f), c.pitch = std::clamp(e.pitch, -90.0f, 90.0f);
            c.scale = std::clamp(e.scale, 0.2f, 5.0f);
        }
}

// Under the state lock, once per frame: this frame's HUD parts. Each report is padded and rounded
// outwards to a 4-pixel grid; a panel grows at once to what its part draws (nothing is cut off) and
// shrinks once per window to what it drew in that window (no size flicker); a part that stopped
// drawing keeps its panel for kHudHold (no popping). Overlapping parts share the first one's panel
// (no pixel on two panels), and when there are more than the layer limit allows, the smallest stay
// on the centre panel (never cut out without a panel of their own).
HudRects UpdateHudParts()
{
    if (S.hudPartsFrame == S.presentCount) return S.hudPartsNow;
    S.hudPartsFrame = S.presentCount;
    const LARGE_INTEGER now = Now();
    HudRects out;
    // (a runtime that refused the split HUD's double-height swapchain for this overlay: one panel)
    // (and the saved centre placement applies with the split off too)
    LoadHudRegistry();
    out.split = g_config.hudSplit && !((S.hudFailMask & 2) && S.hudFailW == S.hudWantW && S.hudFailH == S.hudWantH);
    struct Group { int id; float r[4]; uint64_t members; };
    Group g[vr::kMaxHudPartKeys];
    int ng = 0;
    for (int id = 1; id < (int)S.hudParts.size() && id < vr::kMaxHudPartKeys; id++) {
        HudPart& p = S.hudParts[id];
        const bool drawn = p.rawFrame == S.presentCount;
        float r[4] = {};
        if (drawn) {
            r[0] = std::max(0.0f, floorf(p.raw[0] / kHudGridX - 1.0f) * kHudGridX);
            r[1] = std::max(0.0f, floorf(p.raw[1] / kHudGridY - 1.0f) * kHudGridY);
            r[2] = std::min(1.0f, ceilf(p.raw[2] / kHudGridX + 1.0f) * kHudGridX);
            r[3] = std::min(1.0f, ceilf(p.raw[3] / kHudGridY + 1.0f) * kHudGridY);
            const float a = (r[2] - r[0]) * (r[3] - r[1]);
            const bool tooLarge = a > (p.tooLarge ? kHudLeaveArea : kHudMaxArea);
            if (tooLarge && !p.tooLarge &&
                (p.tooLargeLogged.QuadPart == 0 || Seconds(p.tooLargeLogged, now) > 10.0)) {
                p.tooLargeLogged = now;
                Log("HUD part %d: %s draws over %.0f%% of the screen, on the centre panel", id, p.key.c_str(), a * 100.0f);
            }
            if (r[2] > r[0] && r[3] > r[1]) p.tooLarge = tooLarge;
            if (tooLarge || r[2] <= r[0] || r[3] <= r[1]) {
                p.shown = p.accValid = p.groupLarge = false;  // all of it on the centre panel, at once
                continue;
            }
            if (!p.shown) {
                std::copy(r, r + 4, p.rect);
                p.shown = true;
            } else {
                RectUnion(p.rect, r);
            }
            if (!p.accValid) {
                std::copy(r, r + 4, p.acc);
                p.accValid = true;
                p.accStart = now;
            } else {
                RectUnion(p.acc, r);
            }
            p.lastSeen = now;
        }
        if (!p.shown) continue;
        if (!drawn && Seconds(p.lastSeen, now) > kHudHold) {
            p.shown = p.accValid = p.groupLarge = false;
            continue;
        }
        if (p.accValid && Seconds(p.accStart, now) >= kHudShrinkWindow) {
            std::copy(p.acc, p.acc + 4, p.rect);
            p.accValid = false;  // the next report starts the next window
        }
        g[ng].id = id;
        g[ng].members = 1ull << id;
        std::copy(p.rect, p.rect + 4, g[ng].r);
        ng++;
    }
    // overlapping parts: one panel (the lower id's placement), until none overlap
    for (bool merged = true; merged;) {
        merged = false;
        for (int a = 0; a < ng && !merged; a++)
            for (int b = a + 1; b < ng && !merged; b++)
                if (RectsOverlap(g[a].r, g[b].r)) {
                    RectUnion(g[a].r, g[b].r);
                    g[a].id = std::min(g[a].id, g[b].id);
                    g[a].members |= g[b].members;
                    g[b] = g[--ng];
                    merged = true;
                }
    }
    auto area = [](const Group& x) { return (x.r[2] - x.r[0]) * (x.r[3] - x.r[1]); };
    // merged (or held) into a large part of the screen: on the centre panel too
    // (a group left there for its size comes back under kHudLeaveArea, as a single part does: no flipping)
    const int nparts = std::min((int)S.hudParts.size(), vr::kMaxHudPartKeys);
    uint64_t inGroup = 0;
    for (int i = 0; i < ng; i++) inGroup |= g[i].members;
    for (int id = 1; id < nparts; id++)
        if (!((inGroup >> id) & 1)) S.hudParts[id].groupLarge = false;  // (a part that left starts afresh)
    for (int i = 0; i < ng;) {
        bool wasLarge = false;
        for (int id = 1; id < nparts; id++)
            wasLarge = wasLarge || (((g[i].members >> id) & 1) && S.hudParts[id].groupLarge);
        const bool large = area(g[i]) > (wasLarge ? kHudLeaveArea : kHudMaxArea);
        for (int id = 1; id < nparts; id++)
            if ((g[i].members >> id) & 1) S.hudParts[id].groupLarge = large;
        if (large) g[i] = g[--ng];
        else i++;
    }
    // the layer limit: the projection layer, the centre panel, the parts (largest first) and the
    // controllers' layer
    const int limit = std::clamp((int)S.maxLayers - 2 - ctl::LayersReserved(S.maxLayers), 0, kMaxHudParts);
    if (ng > limit) {
        std::sort(g, g + ng, [&](const Group& a, const Group& b) { return area(a) > area(b); });
        ng = limit;
    }
    std::sort(g, g + ng, [](const Group& a, const Group& b) { return a.id < b.id; });
    if (out.split) {
        out.n = ng;
        for (int i = 0; i < ng; i++) {
            out.id[i] = g[i].id;
            std::copy(g[i].r, g[i].r + 4, out.r[i]);
        }
    }
    // a line when the panels change (at most every 2 s)
    bool changed = out.n != S.hudPartsNow.n || out.split != S.hudPartsNow.split;
    for (int i = 0; i < out.n && !changed; i++)
        changed = out.id[i] != S.hudPartsNow.id[i] || !std::equal(out.r[i], out.r[i] + 4, S.hudPartsNow.r[i]);
    if (changed && (S.hudPartsLogged.QuadPart == 0 || Seconds(S.hudPartsLogged, now) > 2.0)) {
        S.hudPartsLogged = now;
        std::string line;
        for (int i = 0; i < out.n && line.size() < 1600; i++) {
            char item[192];
            snprintf(item, sizeof(item), " %s [%.3f %.3f %.3f %.3f]", S.hudParts[out.id[i]].key.c_str(), out.r[i][0],
                     out.r[i][1], out.r[i][2], out.r[i][3]);
            line += item;
        }
        Log("HUD panels: %d part%s besides the centre panel%s%s", out.n, out.n == 1 ? "" : "s", out.n ? ":" : "", line.c_str());
    }
    S.hudPartsNow = out;
    return out;
}

} // namespace

bool CaptureHud(ID3D12Resource* overlay, uint32_t state)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    // the HUD parts the Lua mod reported while this frame's HUD was drawn: they go with this overlay
    const HudRects rects = UpdateHudParts();
    const UINT copies = rects.split ? 2 : 1;
    // async only (the compositor shows it); presentLag 0: the overlay is reused by the next frame,
    // so it must be copied at this frame's own Present; the latency marker is drawn into the overlay
    if (!g_config.hudLayer || !overlay || !S.running || !S.async || S.lag != 0) {
        HudNote("not captured (off, not running, sync mode or presentLag > 0)");
        return false;
    }
    if (S.calibrating && S.readback) {
        HudNote("not captured during latency calibration");
        return false;
    }
    const uint64_t target = S.presentCount;
    FrameRecord& rec = S.ring[target % kRing];
    if (rec.frame != target || !rec.latched || rec.rejected) {
        HudNote("not captured: the frame record is not a latched two-plane frame");
        return false;
    }
    if (rec.hud == overlay) return true;
    static bool warned = false;
    if (!(state & D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) {
        if (!warned) warned = true, Log("HUD layer: overlay texture in state 0x%X (not shader-readable); HUD stays in the eye images", state);
        return false;
    }
    const D3D12_RESOURCE_DESC d = overlay->GetDesc();
    const bool formatOk = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                          d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || d.Width < 64 || d.Height < 64 ||
        d.Width > 16384 || d.Height > 16384 || !formatOk) {
        if (!warned) warned = true, Log("HUD layer: unexpected overlay texture (dimension %d, %llux%u, format %d, %u samples); HUD stays in the eye images",
                                        d.Dimension, (unsigned long long)d.Width, d.Height, d.Format, d.SampleDesc.Count);
        S.hudUnsupported = true;  // (Lua then hides the HUD in VR by default again)
        return false;
    }
    S.hudUnsupported = false;
    if ((UINT)d.Width == S.hudFailW && d.Height == S.hudFailH && (S.hudFailMask & copies)) {
        S.hudWantW = (UINT)d.Width, S.hudWantH = d.Height, S.hudWantCopies = copies;  // (UpdateHudParts then falls back for this size)
        return false;
    }
    // stripped only once a HUD swapchain of this size exists (Present builds it when asked here),
    // so a stripped frame always has somewhere to go
    if (!S.hud.handle || S.hud.w != (UINT)d.Width || S.hudImageH != d.Height || S.hudCopies != copies) {
        S.hudWantW = (UINT)d.Width, S.hudWantH = d.Height, S.hudWantCopies = copies;
        HudNote("not captured yet: waiting for the HUD swapchain");
        return false;
    }
    S.hudWantW = (UINT)d.Width, S.hudWantH = d.Height, S.hudWantCopies = copies;  // (no stale rebuild request)
    HudNote("captured");
    ReleaseHudRefs(false);
    if (overlay != S.hudRef) {
        if (!S.hudRef && S.hudRetired.empty())
            Log("HUD layer: overlay %llux%u format %d state 0x%X, shown on its own layer", (unsigned long long)d.Width, d.Height, d.Format, state);
        overlay->AddRef();
        if (S.hudRef) S.hudRetired.push_back({S.hudRef, S.hudRefFence});  // until its last copy has run
        S.hudRef = overlay;
        S.hudRefFence = 0;
    }
    rec.hud = overlay;
    rec.hudRects = rects;
    return true;
}

int HudPartId(const std::string& key)
{
    if (key.empty()) return -1;
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    LoadHudRegistry();
    for (int i = 0; i < (int)S.hudParts.size(); i++)
        if (S.hudParts[i].key == key) return i;
    if ((int)S.hudParts.size() >= kMaxHudPartKeys) {
        static bool warned = false;
        if (!warned) warned = true, Log("HUD parts: more than %d, '%s' and later ones stay on the centre panel", kMaxHudPartKeys - 1, key.c_str());
        return -1;
    }
    HudPart p;
    p.key = key;
    bool saved = false;
    for (const HudLayoutEntry& e : S.hudLayout)
        if (e.key == key) {
            p.yaw = std::clamp(e.yaw, -180.0f, 180.0f), p.pitch = std::clamp(e.pitch, -90.0f, 90.0f);
            p.scale = std::clamp(e.scale, 0.2f, 5.0f);
            saved = true;
        }
    S.hudParts.push_back(p);
    const int id = (int)S.hudParts.size() - 1;
    if (saved)
        Log("HUD part %d: %s (saved placement: %.1f deg right, %.1f deg up, scale %.2f)", id, key.c_str(), p.yaw, p.pitch, p.scale);
    else
        Log("HUD part %d: %s", id, key.c_str());
    return id;
}

void SetHudElementRect(int id, float x, float y, float w, float h)
{
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h) || w <= 0 || h <= 0) return;
    // game screen coordinates (origin bottom left) -> overlay fractions (origin top left)
    const float r[4] = {std::clamp(x, 0.0f, 1.0f), std::clamp(1.0f - (y + h), 0.0f, 1.0f), std::clamp(x + w, 0.0f, 1.0f),
                        std::clamp(1.0f - y, 0.0f, 1.0f)};
    if (r[2] <= r[0] || r[3] <= r[1]) return;  // off screen
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (id <= kHudCentrePart || id >= (int)S.hudParts.size()) return;
    HudPart& p = S.hudParts[id];
    // the frame the main thread is drawing (CaptureHud's); several reports in it add up
    if (p.rawFrame == S.presentCount) {
        RectUnion(p.raw, r);
    } else {
        std::copy(r, r + 4, p.raw);
        p.rawFrame = S.presentCount;
    }
}

bool HudPlacement(int id, float& yaw, float& pitch, float& scale)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    LoadHudRegistry();
    if (id < 0 || id >= (int)S.hudParts.size()) return false;
    const HudPart& p = S.hudParts[id];
    yaw = p.yaw, pitch = p.pitch, scale = p.scale;
    return true;
}

bool SetHudPlacement(int id, float yaw, float pitch, float scale)
{
    if (!std::isfinite(yaw) || !std::isfinite(pitch) || !std::isfinite(scale)) return false;
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    LoadHudRegistry();
    if (id < 0 || id >= (int)S.hudParts.size()) return false;
    HudPart& p = S.hudParts[id];
    p.yaw = std::clamp(yaw, -180.0f, 180.0f);
    p.pitch = std::clamp(pitch, -90.0f, 90.0f);
    p.scale = std::clamp(scale, 0.2f, 5.0f);
    for (HudLayoutEntry& e : S.hudLayout)
        if (e.key == p.key) {
            e.yaw = p.yaw, e.pitch = p.pitch, e.scale = p.scale;
            return true;
        }
    S.hudLayout.push_back({p.key, p.yaw, p.pitch, p.scale});
    return true;
}

// Lock order: g_hudSaveMtx first, then S.mtx; never the other way round (nothing calls SaveHudLayout
// with S.mtx held; the compositor asks for a save with RequestHudSave and the game thread does it).
static std::mutex g_hudSaveMtx;
static std::atomic<bool> g_hudSavePending{false};

bool SaveHudLayout()
{
    // Saves from the main thread (settings screen, reset) and the deferred controller save never
    // overlap or land out of order (g_hudSaveMtx); the state lock is held only for the snapshot, so
    // the file write never stalls the compositor.
    std::lock_guard<std::mutex> save(g_hudSaveMtx);
    std::vector<HudLayoutEntry> entries;
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        LoadHudRegistry();
        entries = S.hudLayout;
    }
    const bool ok = WriteHudLayout(entries);
    if (ok)
        Log("HUD layout saved (%zu panel placement%s)", entries.size(), entries.size() == 1 ? "" : "s");
    else
        Log("HUD layout: could not save hudLayout.xml (error %lu)", GetLastError());
    return ok;
}

void RequestHudSave() { g_hudSavePending = true; }

void FlushHudSave()
{
    if (g_hudSavePending.exchange(false)) SaveHudLayout();
}

bool ResetHudLayout()
{
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        LoadHudRegistry();
        for (HudPart& p : S.hudParts) p.yaw = p.pitch = 0, p.scale = 1;
        S.hudLayout.clear();
    }
    Log("HUD layout reset: every panel back to its spot on the flat HUD");
    return SaveHudLayout();
}

bool HudCaptureAllowed()
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    return g_config.hudLayer && S.async && S.lag == 0 && !(S.calibrating && S.readback) && !S.hudUnsupported &&
           !(S.hudFailW && S.hudFailW == S.hudWantW && S.hudFailH == S.hudWantH && (S.hudFailMask & S.hudWantCopies));
}

void CommitView(uint64_t frame)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    FrameRecord& rec = S.ring[frame % kRing];
    if (rec.frame == frame && rec.both) rec.committed = true;
}

void SetStereoBlocked(bool blocked)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (blocked == S.stereoBlocked) return;
    S.stereoBlocked = blocked;
    S.cachedFrame = ~0ull;  // the next view is of the other kind
    Log("two-plane stereo %s", blocked ? "blocked by the mod (upscaler or frame generation on): eyes alternate" : "allowed again");
}

bool StereoPlanesWanted()
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    return S.running && !S.vrOff && PlanesMode();
}

void SetSymmetricFrustum(bool on)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    g_config.symmetricFrustum = on;
    S.cachedFrame = ~0ull;
    Log("symmetric frustum %s", on ? "on" : "off");
}

void ApplyLiveConfig(const std::function<bool()>& store, int effects)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (!store()) return;
    if (effects & kLiveView) {  // worldScale, eye pairing, projection: the next view is built anew,
        S.cachedFrame = ~0ull;  // and a pair half rendered with the old values is not published
        S.liveGen++;
    }
    if (effects & kLiveHud) S.hudYawSet = false;     // hudFollow: the panel starts again in front
    if (effects & kLiveLock) LockReset();            // frameLock: the controller starts from the new N
}

void SetTurn(double renderYaw, double liveYaw, double key, int context)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (!S.running) return;
    // the live heading, unwrapped against the previous sample
    bool second = !PlanesMode() && S.cachedFrame != ~0ull && S.ring[S.cachedFrame % kRing].frame == S.cachedFrame &&
                  S.ring[S.cachedFrame % kRing].second;
    if (S.turnCount > 0) {
        const TurnSample& prev = S.turn[S.turnCount - 1];
        double yaw = prev.yaw + WrapAngle(liveYaw - prev.yaw);
        if (key != S.turnKey || fabs(yaw - prev.yaw) > 0.5) {  // new camera or a cut
            S.turnCount = 0;
            S.turnGen++;
        } else if (second && liveYaw == S.turnLastRaw) {
            // The simulation is frozen on this frame, so a vehicle's heading repeats. Leave it out:
            // repeated values make the history a staircase and the fitted turn rate wobble.
        } else {
            if (S.turnCount == kTurnSamples) {
                memmove(S.turn, S.turn + 1, sizeof(TurnSample) * (kTurnSamples - 1));
                S.turnCount--;
            }
            S.turn[S.turnCount++] = {Now(), yaw};
        }
    }
    if (S.turnCount == 0) S.turn[S.turnCount++] = {Now(), WrapAngle(liveYaw)};
    S.turnKey = key;
    S.turnLastRaw = liveYaw;

    // The heading this frame's image is rendered with. The correction is exact for the world but
    // also turns whatever moves with the camera anchor (a cab's interior, the vehicle under an
    // orbiting camera), so by default it is applied on foot only (turnReprojection=1).
    bool allowed = g_config.turnReprojection >= 2 || (g_config.turnReprojection == 1 && context == 1);
    if (S.cachedFrame != ~0ull) {
        FrameRecord& rec = S.ring[S.cachedFrame % kRing];
        if (rec.frame == S.cachedFrame) {
            rec.yaw = (float)WrapAngle(renderYaw);
            rec.hasYaw = allowed;
            rec.turnGen = S.turnGen;
        }
    }
}

void RequestRecenter(bool automatic)
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    // the mod's start-up recentre: not with the runtime's centre (only the user's own Left Alt + R recentres)
    if (automatic && g_config.runtimeCentre) return;
    if (!S.running) return;  // (Left Alt + R on the flat screen: nothing to recentre, and VR keeps its centre)
    Log("recentre: to the head%s", automatic ? " (game start)" : "");
    S.recenterPending = true;
}

bool NextFrameIsSecondEye()
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    if (!S.running || S.vrOff || !S.lastWasStereo || PlanesMode()) return false;  // two planes: no frozen frames
    uint64_t next = S.presentCount + (uint64_t)S.lag;
    return IsSecondOfPair(next);
}

bool RequestScreenshot(std::string& msg)
{
    // the images' descriptions under the state lock; shot::Start (folder, thread) without it, so the
    // compositor never waits for the file system
    ID3D12Device* device = nullptr;
    shot::Target eyes[2], hud, quad;
    shot::WarpTargets wt;
    bool stereo = false, haveWarp = false;
    const char* why = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(S.mtx);
        if (!S.session || !S.running || !S.device || S.vrOff) why = "VR is not running";
        else if (!S.async || !S.compAlive) why = "needs asyncSubmit=1 (the compositor thread)";
        auto target = [](const Chain& c) {
            shot::Target t;
            if (c.handle && !c.images.empty() && c.images[0]) {
                t.desc = c.images[0]->GetDesc();
                t.format = S.chainFormat;
            }
            return t;
        };
        if (!why) {
            eyes[0] = target(S.eyes[0]), eyes[1] = target(S.eyes[1]), hud = target(S.hud), quad = target(S.quad);
            stereo = S.showStereo;
            // the warp dump: the images and fields of a pair that has a field (the sets' are alike)
            for (int s = 0; s < S.sets && !haveWarp; s++) {
                warp::FieldView v[2];
                if (!S.pub[s].warp || !S.eyes[0].staging[s] || !S.eyes[1].staging[s] || !warp::GetField(s, 0, v[0]) ||
                    !warp::GetField(s, 1, v[1]))
                    continue;
                haveWarp = true;
                wt.format = S.chainFormat;
                wt.maxWarp = v[0].maxWarp;
                wt.worldScale = g_config.worldScale > 0 ? g_config.worldScale : 1.0f;
                wt.fieldW = std::max(v[0].useW, v[1].useW), wt.fieldH = std::max(v[0].useH, v[1].useH);
                for (int e = 0; e < 2; e++) {
                    wt.src[e] = S.eyes[e].staging[s]->GetDesc();
                    wt.field[e] = v[e].tex->GetDesc();
                }
            }
            device = S.device;
            device->AddRef();  // (a device change may release it meanwhile)
        }
    }
    if (why) {
        msg = why;
        Log("screenshot: not taken: %s", why);
        return false;
    }
    const bool ok = shot::Start(device, stereo, eyes, hud, quad, g_config.screenshotFrames, haveWarp ? &wt : nullptr, msg);
    device->Release();
    if (!ok) {
        Log("screenshot: not taken: %s", msg.c_str());
        return false;
    }
    return true;
}

bool IsCalibrating()
{
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    return S.running && !S.vrOff && S.calibrating && S.readback != nullptr;
}

// S.status is rewritten (under the lock) by the compositor thread's event handling: hand out a
// copy taken under the lock, so the caller never sees a half-written string. Called only when
// the mod asks, not per frame.
const char* Status()
{
    thread_local char copy[sizeof(S.status)];
    std::lock_guard<std::recursive_mutex> lock(S.mtx);
    memcpy(copy, S.status, sizeof(copy));
    copy[sizeof(copy) - 1] = 0;
    return copy;
}

} // namespace vr
