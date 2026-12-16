// DLSS in two-plane mode (see upscaler.h).
//
// Static RE (Steam build link stamp 6ae078f7; RVAs only document the analysis, code is found by
// pattern at run time):
//  - Upscaler dispatcher (rva 0x426640) (mgr, cmd, chain, color, 7 stack arguments): called by each
//    plane's post-FX chain (rva 0x611400, chain passed in r8); picks DLSS (rva 0x421BC0) when the
//    settings at mgr+0x200 ask for it. The chain's plane index is at chain+0x1B30.
//  - DLSS goes through Streamline. The SL wrapper at mgr+0x3C8 holds one sl::ViewportHandle at
//    +0x130 (a BaseStructure of 0x20 bytes, then the uint32 value at +0x150), always 0. Every SL
//    call of a DLSS evaluate (slDLSSSetOptions, slSetTagForFrame, slSetConstants,
//    slEvaluateFeature) reads that handle at the time of the call.
//  - Streamline keeps a DLSS feature (history) per viewport: writing 1 into the handle for the
//    duration of plane 1's dispatch gives plane 1 its own. slFreeResources(DLSS, viewport 0)
//    (resolution / quality change, shutdown) is followed by a free of viewport 1.
//  - The engine fetches the SL entry points at run time into pointer slots in its data; we find
//    each slot by its value (the export's address) and swap in a counting wrapper.

#include "upscaler.h"
#include "config.h"
#include "depth.h"
#include "display.h"
#include "engineview.h"
#include "hooks.h"
#include "log.h"
#include "mvec.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

constexpr uint32_t kChainPlane = 0x1B30;   // chain: plane index
constexpr uint32_t kMgrSettings = 0x200;   // mgr: settings (+0xA4 DLSS quality)
constexpr uint32_t kMgrRenderSize = 0x244; // mgr: render (input) width, height
constexpr uint32_t kMgrSlWrapper = 0x3C8;  // mgr: Streamline wrapper
constexpr uint32_t kWrapViewport = 0x150;  // wrapper: viewport handle value
constexpr uint32_t kHandleValue = 0x20;    // sl::ViewportHandle: value after the BaseStructure
constexpr uint32_t kHandleSize = 0x28;
constexpr uint32_t kFeatureDLSS = 0;

using PFN_Dispatch = uintptr_t (*)(BYTE*, void*, BYTE*, void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                                   uintptr_t, uintptr_t, uintptr_t);
PFN_Dispatch o_Dispatch = nullptr;
bool g_installed = false;
int g_mode = 0;
// layout check on the first dispatch with an SL wrapper: 0 = not yet, 1 = ok, -1 = unexpected (engine unchanged)
std::atomic<int> g_layout{0};
// dispatches may come from render-graph worker threads: they share the engine's one viewport
// handle, so the whole hook body (override, original call, restore) and every DLSS free (which
// reads the handle too) are serialized; recursive in case the engine frees inside a dispatch
std::recursive_mutex g_dispatchLock;
std::atomic<bool> g_freeReady{false};  // slFreeResources wrapped: viewport 1 may be used

// statistics, bucket 0/1 = viewport, 2 = other viewport value
struct Stat {
    std::atomic<uint32_t> calls[3];
    std::atomic<uint32_t> errors[3];
    std::atomic<int> lastError[3];
};
enum { kEval, kConst, kTag, kOptions, kFree, kStats };
const char* kStatNames[kStats] = {"evaluate", "constants", "tags", "options", "free"};
Stat g_stat[kStats];
std::atomic<uint32_t> g_dispatch[3];
std::atomic<ULONGLONG> g_lastDispatch{0};  // GetTickCount64 of the last upscaler dispatch (foveation)
std::atomic<uint32_t> g_errorsLogged{0};
std::atomic<uint32_t> g_gaps{0};
std::atomic<bool> g_vp1Used{false};
thread_local int t_viewport = -1;  // viewport set by our dispatch hook while the original runs (-1: none)
thread_local int t_plane = -1;     // display plane being upscaled while the original runs (-1: none), for depth.cpp

uint32_t Bucket(uint32_t v) { return v < 2 ? v : 2; }

void Record(int stat, uint32_t viewport, int result)
{
    uint32_t b = Bucket(viewport);
    g_stat[stat].calls[b].fetch_add(1, std::memory_order_relaxed);
    if (result == 0) return;
    g_stat[stat].errors[b].fetch_add(1, std::memory_order_relaxed);
    g_stat[stat].lastError[b].store(result, std::memory_order_relaxed);
    if (g_errorsLogged.fetch_add(1) < 16)
        Log("dlss: %s on viewport %u returned sl::Result %d", kStatNames[stat], viewport, result);
}

uint32_t HandleValue(const void* handle) { return handle ? *(const uint32_t*)((const BYTE*)handle + kHandleValue) : 0; }

// --- Streamline pointer-slot wrappers --------------------------------------------------------

using PFN_slEvaluateFeature = int (*)(uint32_t, const void*, const void**, uint32_t, void*);
using PFN_slSetConstants = int (*)(const void*, const void*, const void*);
using PFN_slSetTagForFrame = int (*)(const void*, const void*, const void*, uint32_t, void*);
using PFN_slFreeResources = int (*)(uint32_t, const void*);
using PFN_slDLSSSetOptions = int (*)(const void*, const void*);
using PFN_slGetFeatureFunction = int (*)(uint32_t, const char*, void*&);
PFN_slEvaluateFeature o_slEvaluateFeature = nullptr;
PFN_slSetConstants o_slSetConstants = nullptr;
PFN_slSetTagForFrame o_slSetTagForFrame = nullptr;
PFN_slFreeResources o_slFreeResources = nullptr;
PFN_slDLSSSetOptions o_slDLSSSetOptions = nullptr;

int W_slEvaluateFeature(uint32_t feature, const void* frame, const void** inputs, uint32_t n, void* cmd)
{
    // the scene depth for the headset runtime is copied before DLSS runs (in the state its tag gives)
    if (feature == kFeatureDLSS) depth::OnEvaluate(t_plane, inputs, n, cmd);
    if (feature == kFeatureDLSS) mvec::OnEvaluate(t_plane, inputs, n, cmd);  // spacewarp=1 or 2
    int r = o_slEvaluateFeature(feature, frame, inputs, n, cmd);
    // the engine passes its viewport as an input; the value is ours while our dispatch runs
    if (feature == kFeatureDLSS) Record(kEval, t_viewport >= 0 ? (uint32_t)t_viewport : 2, r);
    return r;
}

int W_slSetConstants(const void* values, const void* frame, const void* viewport)
{
    depth::OnConstants(t_plane, values);
    mvec::OnConstants(t_plane, values);
    int r = o_slSetConstants(values, frame, viewport);
    Record(kConst, HandleValue(viewport), r);
    return r;
}

int W_slSetTagForFrame(const void* frame, const void* viewport, const void* tags, uint32_t n, void* cmd)
{
    depth::OnTags(t_plane, tags, n, cmd);
    mvec::OnTags(t_plane, tags, n, cmd);
    int r = o_slSetTagForFrame(frame, viewport, tags, n, cmd);
    Record(kTag, HandleValue(viewport), r);
    return r;
}

// dlssPreset: the engine leaves every preset in sl::DLSSOptions at 0 (NVIDIA's default for the mode;
// the struct is built at rva 0x423240). Streamline recreates the DLSS feature when a preset changes.
// Public header sl_dlss.h, structVersion 3: BaseStructure (next, type GUID, version) 0x20 bytes,
// mode +0x20, six presets (DLAA .. ultra quality) +0x3C..+0x53, size 0x58.
constexpr size_t kOptionsSize = 0x58, kOptionsPresets = 0x3C, kOptionsPresetCount = 6;

const void* WithPreset(const void* options, BYTE (&copy)[kOptionsSize])
{
    static const uint32_t kType[4] = {0x6AC826E4, 0x41014C61, 0x8D632DA9, 0xB8571042};
    static std::atomic<int> logged{0};  // 1: preset set, 2: unknown struct
    const int preset = g_config.dlssPreset;
    if (preset <= 0 || !options || !EngineViewVr()) return options;
    if (memcmp((const BYTE*)options + 8, kType, sizeof(kType)) != 0 || *(const uint64_t*)((const BYTE*)options + 0x18) != 3) {
        if (logged.exchange(2) != 2) Log("dlss: unknown options structure (Streamline version changed?); dlssPreset ignored");
        return options;
    }
    memcpy(copy, options, kOptionsSize);
    auto presets = (uint32_t*)(copy + kOptionsPresets);
    if (logged.exchange(1) != 1)
        Log("dlss: preset %c in VR (dlssPreset=%d; the game asked for %u at DLAA, %u at Quality, 0 = NVIDIA's default)",
            'A' + preset - 1, preset, presets[0], presets[1]);
    for (size_t i = 0; i < kOptionsPresetCount; i++) presets[i] = (uint32_t)preset;
    return copy;
}

int W_slDLSSSetOptions(const void* viewport, const void* options)
{
    alignas(8) BYTE copy[kOptionsSize];
    int r = o_slDLSSSetOptions(viewport, WithPreset(options, copy));
    Record(kOptions, HandleValue(viewport), r);
    return r;
}

int W_slFreeResources(uint32_t feature, const void* viewport)
{
    std::lock_guard<std::recursive_mutex> lock(g_dispatchLock);
    int r = o_slFreeResources(feature, viewport);
    uint32_t v = HandleValue(viewport);
    Record(kFree, v, r);
    if (feature == kFeatureDLSS && v == 1 && viewport && t_viewport == 1) {
        // freed inside plane 1's dispatch through the shared handle (our override): that freed
        // viewport 1, so free the engine's own viewport 0 as well. g_vp1Used stays set: the rest of
        // this dispatch recreates viewport 1 (at worst one extra free of viewport 1 later)
        BYTE copy[kHandleSize];
        memcpy(copy, viewport, kHandleSize);
        *(uint32_t*)(copy + kHandleValue) = 0;
        int r0 = o_slFreeResources(feature, copy);
        Record(kFree, 0, r0);
        Log("dlss: DLSS freed during plane 1's dispatch: viewport 1 (sl::Result %d) and viewport 0 (sl::Result %d)", r, r0);
        return r0;
    }
    if (feature == kFeatureDLSS && v == 0 && viewport && g_vp1Used.load()) {
        BYTE copy[kHandleSize];
        memcpy(copy, viewport, kHandleSize);
        *(uint32_t*)(copy + kHandleValue) = 1;
        int r1 = o_slFreeResources(feature, copy);
        Record(kFree, 1, r1);
        if (r1 == 0) g_vp1Used = false;  // otherwise retried on the next viewport-0 free
        Log("dlss: DLSS freed on viewport 0 (resize, quality change or shutdown): viewport 1 freed too (sl::Result %d)", r1);
    }
    return r;
}

// The one pointer-sized slot in the exe's writable sections holding 'value' (null if none or several).
void** FindSlot(void* value)
{
    if (!value) return nullptr;
    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    void** found = nullptr;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_WRITE) || (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        void** p = (void**)(base + sec->VirtualAddress);
        void** end = (void**)(base + sec->VirtualAddress + (sec->Misc.VirtualSize & ~7u));
        for (; p < end; p++) {
            if (*p != value) continue;
            if (found) return nullptr;
            found = p;
        }
    }
    return found;
}

// Swaps the slot holding 'real' for 'wrapper'. 'orig' keeps the real function.
template <class T>
bool WrapSlot(const char* name, void* real, T wrapper, T& orig)
{
    if (orig) return true;
    void** slot = FindSlot(real);
    if (!slot) return false;
    orig = (T)real;
    InterlockedExchangePointer(slot, (void*)wrapper);
    Log("dlss: %s slot at exe+%llx wrapped", name, (unsigned long long)((BYTE*)slot - (BYTE*)GetModuleHandleW(nullptr)));
    return true;
}

// Runs from the dispatch hook (Streamline is loaded and the engine's slots are filled by then);
// retries a few times for slDLSSSetOptions, which the engine fetches lazily.
void WrapStreamline()
{
    static int attempts = 0;
    static bool reported = false;
    if (o_slEvaluateFeature && o_slSetConstants && o_slSetTagForFrame && o_slFreeResources && o_slDLSSSetOptions) return;
    static uint32_t calls = 0;
    if (calls++ % 120 != 0 || attempts >= 20) return;
    attempts++;
    HMODULE sl = GetModuleHandleW(L"sl.interposer.dll");
    if (!sl) {
        if (!reported) Log("dlss: sl.interposer.dll not loaded; Streamline calls not logged");
        reported = true;
        return;
    }
    WrapSlot("slEvaluateFeature", (void*)GetProcAddress(sl, "slEvaluateFeature"), W_slEvaluateFeature, o_slEvaluateFeature);
    WrapSlot("slSetConstants", (void*)GetProcAddress(sl, "slSetConstants"), W_slSetConstants, o_slSetConstants);
    WrapSlot("slSetTagForFrame", (void*)GetProcAddress(sl, "slSetTagForFrame"), W_slSetTagForFrame, o_slSetTagForFrame);
    if (WrapSlot("slFreeResources", (void*)GetProcAddress(sl, "slFreeResources"), W_slFreeResources, o_slFreeResources))
        g_freeReady = true;
    auto getFn = (PFN_slGetFeatureFunction)GetProcAddress(sl, "slGetFeatureFunction");
    void* setOptions = nullptr;
    if (getFn && getFn(kFeatureDLSS, "slDLSSSetOptions", setOptions) == 0)
        WrapSlot("slDLSSSetOptions", setOptions, W_slDLSSSetOptions, o_slDLSSSetOptions);
    if (attempts == 20 && !reported) {
        reported = true;
        Log("dlss: Streamline slots wrapped: evaluate=%d constants=%d tags=%d free=%d options=%d", !!o_slEvaluateFeature,
            !!o_slSetConstants, !!o_slSetTagForFrame, !!o_slFreeResources, !!o_slDLSSSetOptions);
    }
}

void Summary(BYTE* mgr, int quality)
{
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (last && now - last < 5000) return;
    last = now;
    const uint32_t* size = (const uint32_t*)(mgr + kMgrRenderSize);
    char text[512];
    int n = snprintf(text, sizeof(text), "dlss: last 5 s: dispatch plane0=%u plane1=%u other=%u, DLSS quality %d, render %ux%u, plane-1 gaps %u;",
                     g_dispatch[0].exchange(0), g_dispatch[1].exchange(0), g_dispatch[2].exchange(0), quality, size[0], size[1],
                     g_gaps.exchange(0));
    for (int s = 0; s < kStats && n > 0 && n < (int)sizeof(text); s++) {
        uint32_t c0 = g_stat[s].calls[0].exchange(0), c1 = g_stat[s].calls[1].exchange(0), c2 = g_stat[s].calls[2].exchange(0);
        uint32_t e0 = g_stat[s].errors[0].exchange(0), e1 = g_stat[s].errors[1].exchange(0), e2 = g_stat[s].errors[2].exchange(0);
        n += snprintf(text + n, sizeof(text) - n, " %s %u/%u/%u", kStatNames[s], c0, c1, c2);
        if (e0 | e1 | e2)
            n += snprintf(text + n, sizeof(text) - n, " (errors %u/%u/%u, last %d/%d/%d)", e0, e1, e2,
                          g_stat[s].lastError[0].load(), g_stat[s].lastError[1].load(), g_stat[s].lastError[2].load());
    }
    Log("%s (vp0/vp1/other)", text);
}

uintptr_t Hook_Dispatch(BYTE* mgr, void* cmd, BYTE* chain, void* color, uintptr_t a5, uintptr_t a6, uintptr_t a7,
                        uintptr_t a8, uintptr_t a9, uintptr_t a10, uintptr_t a11)
{
    std::lock_guard<std::recursive_mutex> lock(g_dispatchLock);
    static DWORD thread = 0;
    static bool threadWarned = false;
    if (!thread) thread = GetCurrentThreadId();
    else if (thread != GetCurrentThreadId() && !threadWarned) {
        threadWarned = true;
        Log("dlss: upscaler dispatch from a second thread (%lu, first %lu): serialized", GetCurrentThreadId(), thread);
    }
    BYTE* wrap = mgr ? *(BYTE**)(mgr + kMgrSlWrapper) : nullptr;
    BYTE* settings = mgr ? *(BYTE**)(mgr + kMgrSettings) : nullptr;
    if (g_layout == 0 && wrap && settings && chain) {  // retried until the SL wrapper and settings exist
        uint32_t plane = *(const uint32_t*)(chain + kChainPlane);
        bool ok = plane < 2 && *(const uint32_t*)(wrap + kWrapViewport) == 0;
        g_layout = ok ? 1 : -1;
        Log("dlss: first upscaler dispatch: viewport %u, chain plane %u -> %s", *(const uint32_t*)(wrap + kWrapViewport), plane,
            ok ? (g_mode == 2 ? "per-eye viewports" : "shared viewport (test)") : "layout unexpected, engine unchanged");
    }
    if (g_layout != 1 || !wrap || !settings || !chain)
        return o_Dispatch(mgr, cmd, chain, color, a5, a6, a7, a8, a9, a10, a11);
    WrapStreamline();
    uint32_t plane = *(const uint32_t*)(chain + kChainPlane);
    int quality = *(const int*)(settings + 0xA4);
    g_dispatch[Bucket(plane)].fetch_add(1, std::memory_order_relaxed);
    g_lastDispatch.store(GetTickCount64(), std::memory_order_relaxed);
    // plane 1 not dispatched on the previous plane-0 frame (menu, alternating eyes): its history is old
    static uint32_t seq = 0, plane1Seq = 0;
    if (plane == 0) seq++;
    else if (plane == 1) {
        if (plane1Seq && seq != plane1Seq + 1) g_gaps.fetch_add(1, std::memory_order_relaxed);
        plane1Seq = seq;
    }
    Summary(mgr, quality);

    uint32_t* viewport = (uint32_t*)(wrap + kWrapViewport);
    const uint32_t saved = *viewport;
    // viewport 1 only with the free wrapper in place (it releases viewport 1 with viewport 0)
    uint32_t vp = (g_mode == 2 && g_freeReady && plane == 1 && saved == 0) ? 1 : saved;
    if (vp != saved) {
        *viewport = vp;
        g_vp1Used = true;
    }
    t_viewport = (int)vp;
    t_plane = plane < 2 ? (int)plane : -1;
    uintptr_t r = o_Dispatch(mgr, cmd, chain, color, a5, a6, a7, a8, a9, a10, a11);
    t_viewport = -1;
    depth::OnDispatchEnd(t_plane);
    mvec::OnDispatchEnd(t_plane);
    t_plane = -1;
    *viewport = saved;
    return r;
}

} // namespace

bool UpscalerDispatchedRecently()
{
    const ULONGLONG t = g_lastDispatch.load(std::memory_order_relaxed);
    return t && GetTickCount64() - t < 1000;
}

int DlssStereoActive()
{
    // Lua lifts the DLSS blocker only once the engine layout was checked (the first dispatch runs on
    // plane 0 while the eyes still alternate) and, for per-eye viewports, the free wrapper exists
    if (!g_installed || g_layout != 1) return 0;
    if (g_mode == 2 && !g_freeReady) return 0;
    return g_mode;
}

bool InstallUpscalerHooks(bool final)
{
    if (g_installed) return true;
    if (!final && g_config.deferPatches) return false;
    if (g_config.displayPlanes != 4 || g_config.dlssStereo <= 0) {
        static bool logged = false;
        if (final && !logged) Log("dlss: two-plane DLSS off (dlssStereo=%d, displayPlanes=%d)", g_config.dlssStereo, g_config.displayPlanes);
        if (final) logged = true;
        return false;
    }
    // mov [rsp+8],rbx; mov [rsp+10h],rbp; mov [rsp+18h],rsi; push rdi; sub rsp,70h; mov rax,[rcx+200h]
    BYTE* fn = FindTextPattern("48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 70 48 8B 81 00 02 00 00");
    if (!fn || fn[-1] != 0xCC) {
        if (final) Log("dlss: upscaler dispatcher not found (game version changed?); DLSS keeps blocking two-plane mode");
        return false;
    }
    void* tramp = MakeTrampoline(fn, 15);  // the three movs (no rip-relative operands)
    if (!tramp) return false;
    o_Dispatch = (PFN_Dispatch)tramp;
    g_mode = g_config.dlssStereo;
    g_installed = WriteJump(fn, (void*)Hook_Dispatch);
    Log("dlss: upscaler dispatcher at exe+%llx hooked %s (dlssStereo=%d: %s)",
        (unsigned long long)(fn - (BYTE*)GetModuleHandleW(nullptr)), g_installed ? "ok" : "FAILED", g_mode,
        g_mode == 2 ? "plane 1 on Streamline viewport 1" : "test, shared viewport");
    return g_installed;
}

// ---------------------------------------------------------------------------------------------
// Upscaler targets after a run-time window size change (any upscaler, any displayPlanes).
//
// Static RE (same build):
//  - The upscaler manager's per-frame update (rva 0x424CB0) gets the display size (plane 0's size
//    times scene+0x4A88, rounded up to 4; caller rva 0x40E420) and stores it at mgr+0x24C every
//    frame (rva 0x426557, mov [r14+24Ch],rdi). DLSS recomputes the max render size mgr+0x23C and
//    the render size mgr+0x244 every frame; XeSS (create rva 0x4220C0), FSR3 (create rva 0x423D30)
//    and DLAA write +0x23C only when they create the upscaler. The "Converted Motion Vector Target"
//    descriptor at mgr+0x360 (width/height at +0x394/+0x398, copied from +0x23C, rva
//    0x42638E..0x426434) is rebuilt only when the upscaler is recreated: a quality or mode change,
//    or the flag mgr+0x2D4 (cleared at the end of the update).
//  - DLSS evaluate (rva 0x421BC0) asks the DynamicResolutionTextureCollection (rva 0x5609E0 ->
//    0x561D90) for a texture of size mgr+0x244 with that descriptor as the "full resolution"; a
//    bigger request is clamped and logged ("requested texture of size ... but full resolution is
//    only ..."), so after a resize to a bigger window the motion vectors stay at the old size. The
//    other upscalers keep the sizes they were created with.
//  - The engine's render reset (rva 0x40C0B0, used by the setDLSSQuality / fsrQuality / xessQuality
//    console commands) sets mgr+0x2D4 = 1 (rva 0x40C1C3: scene+0x5698 = mgr). The window's own
//    resize path (D3D12RenderWindow vt+0xC0, SDL RESIZED -> ResizeBuffers) does not, and the
//    resolution setting needs a restart (SettingsModel RESOLUTION), so nothing rebuilds it.
//  - The flag is not all the reset does: it also frees scene+0x1750/0x1758/0x1760, clears the lists
//    at scene+0x1790/0x17D0, resets scene+0x1730, calls rva 0x40BE30 (destroys the per-plane
//    0x198-byte elements at scene+0x2610) and redoes the environment probe (scene+0x5380/0x1510).
//    Only the upscaler part is redone here. If "full resolution is only" still shows up after a
//    resize, look at the other callers of rva 0x5609E0 (post-FX, rva 0x60xxxx).
//  - Scene renderer: engine object (a function-static, getter rva 0x3FEF30) +0xB8 (rva 0x97796).
// Fix: with a temporal upscaler (mgr+0x214, created: +0x215), when the display size differs from
// the one it was built for, or the descriptor's size from the max render size, for 0.5 s, set
// mgr+0x2D4 as the engine's reset does; the next update recreates the upscaler at the current size
// and rebuilds the descriptor. A request counts as done once the update has cleared the flag (the
// display is then the one it was built for); while the descriptor still differs from the max render
// size it is retried, up to 3 tries per (descriptor, render size, display). No engine code is
// called or patched.

namespace {

constexpr uint32_t kSceneMgr = 0x5698;      // scene renderer: upscaler manager
constexpr uint32_t kMgrTemporal = 0x214;    // mgr: temporal upscaler active (byte)
constexpr uint32_t kMgrUpscalerOk = 0x215;  // mgr: upscaler created (byte; 0: +0x23C is overwritten after the copy)
constexpr uint32_t kMgrMaxRender = 0x23C;   // mgr: max render width, height
constexpr uint32_t kMgrDisplay = 0x24C;     // mgr: display width, height (stored every update)
constexpr uint32_t kMgrRebuild = 0x2D4;     // mgr: recreate the upscaler at the next update (byte)
constexpr uint32_t kMgrMvDescSize = 0x394;  // mgr: converted motion vector descriptor width, height

std::atomic<BYTE*> g_engineObj{nullptr};  // the engine object (its +0xB8: scene renderer); published last
uint32_t g_objScene = 0;                  // 0xB8

// Reads the manager's sizes (false if a pointer on the way is missing or unreadable).
bool ReadMgr(BYTE*& mgr, bool& temporal, bool& flagSet, uint32_t full[2], uint32_t desc[2], uint32_t disp[2])
{
    __try {
        BYTE* scene = *(BYTE**)(g_engineObj.load(std::memory_order_acquire) + g_objScene);
        if (!scene) return false;
        mgr = *(BYTE**)(scene + kSceneMgr);
        if (!mgr) return false;
        temporal = *(volatile BYTE*)(mgr + kMgrTemporal) != 0 && *(volatile BYTE*)(mgr + kMgrUpscalerOk) != 0;
        full[0] = *(volatile uint32_t*)(mgr + kMgrMaxRender);
        full[1] = *(volatile uint32_t*)(mgr + kMgrMaxRender + 4);
        desc[0] = *(volatile uint32_t*)(mgr + kMgrMvDescSize);
        desc[1] = *(volatile uint32_t*)(mgr + kMgrMvDescSize + 4);
        disp[0] = *(volatile uint32_t*)(mgr + kMgrDisplay);
        disp[1] = *(volatile uint32_t*)(mgr + kMgrDisplay + 4);
        flagSet = *(volatile BYTE*)(mgr + kMgrRebuild) != 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

bool InstallUpscalerTargetWatch(bool final)
{
    if (g_engineObj.load()) return true;
    if (!final && g_config.deferPatches) return false;
    static bool logged = false;
    auto fail = [&](const char* what) {
        if (final && !logged) Log("upscaler targets: %s (game version changed?); not followed after a resize", what);
        if (final) logged = true;
        return false;
    };
    // render reset: mov rax,[rdi+5698h]; mov rcx,rdi; mov byte [rax+2D4h],1; call
    if (!FindTextPattern("48 8B 87 98 56 00 00 48 8B CF C6 80 D4 02 00 00 01 E8")) return fail("render reset not found");
    // descriptor rebuild: mov eax,[r14+23Ch] .. [r14+240h], later movups [r14+390h] of {-1, w, h, 1}
    BYTE* d0 = FindTextPattern("41 8B 86 3C 02 00 00 89 45 84 41 8B 86 40 02 00 00 89 45 88");
    BYTE* d1 = FindTextPattern("C7 45 80 FF FF FF FF C7 45 8C 01 00 00 00 0F 28 4D 80 41 0F 11 8E 90 03 00 00");
    if (!d0 || d1 != d0 + 0x94) return fail("motion vector descriptor code not found");
    // end of the update: cmp [r14+215h],cl; jne; mov [r14+23Ch],rdi; mov [r14+244h],rdi; mov [r14+260h],ecx;
    // then at +0x3F mov [r14+24Ch],rdi (the display size, every frame)
    static const BYTE kDispStore[] = {0x49, 0x89, 0xBE, 0x4C, 0x02, 0x00, 0x00};
    BYTE* e = FindTextPattern("38 8E 15 02 00 00 75 15 49 89 BE 3C 02 00 00 49 89 BE 44 02 00 00 41 89 8E 60 02 00 00");
    if (!e || memcmp(e + 0x3F, kDispStore, sizeof(kDispStore)) != 0) return fail("display size store not found");
    // call getter; mov rcx,[rax+0B8h]; movss xmm2,[rcx+4A88h]; movss xmm1,[rcx+4A84h]; mov byte [rcx+14F5h],1
    BYTE* site = FindTextPattern(
        "E8 ?? ?? ?? ?? 48 8B 88 B8 00 00 00 F3 0F 10 91 88 4A 00 00 F3 0F 10 89 84 4A 00 00 C6 81 F5 14 00 00 01");
    if (!site) return fail("scene renderer access not found");
    BYTE* getter = site + 5 + *(const int32_t*)(site + 1);
    // the getter returns a function-static: ... lea rax,[rip+X]; add rsp,28h; ret
    BYTE* obj = nullptr;
    for (int i = 0; i < 0x80 && !obj; i++)
        if (getter[i] == 0x48 && getter[i + 1] == 0x8D && getter[i + 2] == 0x05 && getter[i + 7] == 0x48 &&
            getter[i + 8] == 0x83 && getter[i + 9] == 0xC4 && getter[i + 10] == 0x28 && getter[i + 11] == 0xC3)
            obj = getter + i + 7 + *(const int32_t*)(getter + i + 3);
    if (!obj) return fail("engine object not found");
    g_objScene = *(const uint32_t*)(site + 8);
    g_engineObj.store(obj, std::memory_order_release);
    Log("upscaler targets: followed after resizes (engine object exe+%llx)",
        (unsigned long long)(obj - (BYTE*)GetModuleHandleW(nullptr)));
    return true;
}

void WatchUpscalerTargets()
{
    if (!g_engineObj.load(std::memory_order_acquire)) return;
    static uint32_t builtW = 0, builtH = 0;  // display size the upscaler was built for (or seen without one)
    static uint32_t lastDesc[2] = {};        // descriptor size last seen
    static uint32_t cand[4] = {};            // pending (display, max render size): must hold for 0.5 s
    static uint32_t givenUp[6] = {};         // the (descriptor, render size, display) given up on: not retried
    static ULONGLONG candSince = 0, lastTry = 0;
    static int tries = 0, offFrames = 0;
    static bool pending = false;  // our flag not consumed by an update yet
    BYTE* mgr = nullptr;
    bool temporal = false, flagSet = false;
    uint32_t full[2], desc[2], disp[2];
    if (!ReadMgr(mgr, temporal, flagSet, full, desc, disp)) {
        cand[0] = cand[1] = 0;
        return;
    }
    // no upscaler (or not created yet): one created later is created at the then current size. Two
    // Presents in a row, so the update's own +0x215 reset (if it ever runs alongside) is not taken
    // for one.
    if (!temporal || !full[0] || !full[1]) {
        if (++offFrames >= 2) {
            builtW = disp[0];
            builtH = disp[1];
            lastDesc[0] = desc[0];
            lastDesc[1] = desc[1];
            tries = 0;
            pending = false;
        }
        cand[0] = cand[1] = 0;
        return;
    }
    offFrames = 0;
    if (!builtW) {  // the first look: the upscaler there was created for this size
        builtW = disp[0];
        builtH = disp[1];
        lastDesc[0] = desc[0];
        lastDesc[1] = desc[1];
        return;
    }
    // any recreation (the engine's own, at a quality or mode change, or ours) rebuilds the descriptor
    // for the current display
    if (desc[0] != lastDesc[0] || desc[1] != lastDesc[1]) {
        lastDesc[0] = desc[0];
        lastDesc[1] = desc[1];
        builtW = disp[0];
        builtH = disp[1];
    }
    const bool mismatch = desc[0] != full[0] || desc[1] != full[1];  // DLSS: +0x23C follows, the descriptor not
    if (pending) {
        if (flagSet) return;  // the update has not run yet
        // an update ran with the flag: the upscaler was recreated for the display that update stored
        // (+0x24C, read now; the descriptor may stay: +0x23C is rounded up to 16)
        pending = false;
        builtW = disp[0];
        builtH = disp[1];
        if (!mismatch) {
            Log("upscaler targets: rebuilt; motion vector target %ux%u, render size %ux%u, display %ux%u", desc[0],
                desc[1], full[0], full[1], disp[0], disp[1]);
            cand[0] = cand[1] = 0;
            tries = 0;
        }
    }
    // XeSS, FSR3, DLAA write +0x23C only when they create the upscaler: only the display shows a resize
    const bool moved = disp[0] != builtW || disp[1] != builtH;
    if (!moved && !mismatch) {
        cand[0] = cand[1] = 0;
        tries = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (disp[0] != cand[0] || disp[1] != cand[1] || full[0] != cand[2] || full[1] != cand[3]) {
        // a new size: wait until it holds (the window moves in steps)
        cand[0] = disp[0], cand[1] = disp[1], cand[2] = full[0], cand[3] = full[1];
        candSince = now;
        tries = 0;
        return;
    }
    if (now - candSince < 500 || (tries && now - lastTry < 1000)) return;
    if (desc[0] == givenUp[0] && desc[1] == givenUp[1] && full[0] == givenUp[2] && full[1] == givenUp[3] &&
        disp[0] == givenUp[4] && disp[1] == givenUp[5])
        return;
    if (tries >= 3) {
        Log("upscaler targets: motion vector target stays %ux%u (render size %ux%u, display %ux%u); giving up",
            desc[0], desc[1], full[0], full[1], disp[0], disp[1]);
        givenUp[0] = desc[0], givenUp[1] = desc[1], givenUp[2] = full[0], givenUp[3] = full[1];
        givenUp[4] = disp[0], givenUp[5] = disp[1];
        tries = 0;
        return;
    }
    tries++;
    lastTry = now;
    Log("upscaler targets: display %ux%u (built for %ux%u), motion vector target %ux%u, render size %ux%u: "
        "upscaler rebuild requested",
        disp[0], disp[1], builtW, builtH, desc[0], desc[1], full[0], full[1]);
    __try {
        *(volatile BYTE*)(mgr + kMgrRebuild) = 1;
        pending = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
