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
#include "hooks.h"
#include "log.h"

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
    int r = o_slEvaluateFeature(feature, frame, inputs, n, cmd);
    // the engine passes its viewport as an input; the value is ours while our dispatch runs
    if (feature == kFeatureDLSS) Record(kEval, t_viewport >= 0 ? (uint32_t)t_viewport : 2, r);
    return r;
}

int W_slSetConstants(const void* values, const void* frame, const void* viewport)
{
    depth::OnConstants(t_plane, values);
    int r = o_slSetConstants(values, frame, viewport);
    Record(kConst, HandleValue(viewport), r);
    return r;
}

int W_slSetTagForFrame(const void* frame, const void* viewport, const void* tags, uint32_t n, void* cmd)
{
    depth::OnTags(t_plane, tags, n, cmd);
    int r = o_slSetTagForFrame(frame, viewport, tags, n, cmd);
    Record(kTag, HandleValue(viewport), r);
    return r;
}

int W_slDLSSSetOptions(const void* viewport, const void* options)
{
    int r = o_slDLSSSetOptions(viewport, options);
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
