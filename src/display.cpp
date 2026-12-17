// Experimental: the engine's multi-plane display path (fs25vr.ini displayPlanes).
//
// EngineApplication::render asks the display manager for this frame's IDisplay
// (GetDisplay(manager, device, aspect)). With no HMD driver registered, that is the manager's
// cached DisplayMonitor: one plane, the whole backbuffer. SceneRender then renders every plane the
// display reports (numPlanes, planeActive), each with its own view (head pose * eye offset),
// frustum, viewport origin and size, and its own TAA / exposure / sky history.
//
// We hook GetDisplay and hand the engine a wrapper instead of the monitor:
//  - The wrapper is a copy of the monitor's 0x40-byte layout with our vtable in front: the
//    engine's own code may read fields directly, so bytes +0x08..+0x3F are refreshed from the real
//    monitor every frame (and we log if the engine ever writes to them). The real object follows
//    at +0x40, beyond anything the monitor has.
//  - The wrapper is a static object: the engine keeps the display pointer in its per-plane state
//    between frames, so it must stay valid. The real monitor stays owned by the display manager,
//    which deletes and recreates it when the window or aspect changes; we pick up the new one on
//    the next GetDisplay. A destructor call on the wrapper is logged and ignored (it never owned
//    the real monitor).
//  - Every slot forwards to the real monitor. Slots whose signature was checked in the dump are
//    typed and logged decoded; the rest forward six integer arguments unchanged.
//
// Mode 4 (headset): on frames where the VR mod placed the camera at the head pose, two planes side
// by side, one per eye. The engine builds each plane's view in ViewSetup(camera, display, plane, ...)
// (rva 0x40C240) as camera * T(+0x70 headPos) * R(+0x78 headRot) * T(+0x80(plane) eyeOffset), then
// asks +0x58 for the frustum. +0x70/+0x78 carry no plane argument, so ViewSetup is hooked too: around
// each call we know which view is being built and the head slots return that eye's whole pose
// relative to the head (rotation included, for canted displays), +0x58 that eye's tangents.
// ViewSetup has two callers: the per-plane view builder (rva 0x40C5C0: eye views, and the plane-0
// main view) and SceneUpdate (rva 0x40E420), which builds the frustum for the one scene-wide culling
// pass; that call gets a frustum enclosing both eyes. The engine also builds one view enclosing all
// planes from their eyeOffset and frustum slots outside ViewSetup (rva 0x40C6F0, from SceneRender
// and the environment probe): there +0x80 returns each eye's position and +0x58 the both-eyes
// tangents. Other frames stay one plane (menus, mod off).
//
// Mode 4 also hooks the per-view mirror render setup (rva 0x76E8B0) so camera monitors (custom
// reflection cameras) use one region of the reflection target in both planes; see Hook_ReflSetup.
//
// RVAs below are for the Steam build with link stamp 6ae078f7 and only document the analysis:
// everything is found by pattern or RTTI at run time.
#include "display.h"
#include "config.h"
#include "hooks.h"
#include "log.h"
#include "passprofile.h"
#include "window.h"
#include "xr.h"

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#ifdef _MSC_VER
#include <intrin.h>
#define RETURN_ADDRESS() _ReturnAddress()
#else
#define RETURN_ADDRESS() __builtin_return_address(0)
#endif

namespace {

constexpr int    kSlots = 24;          // IDisplay vtable slots (+0x00..+0xB8)
constexpr size_t kMonitorSize = 0x40;  // operator new size in GetDisplay (rva 0xF5B40)
constexpr int    kVerboseFrames = 3;   // frames with every call logged after activation
constexpr float  kHalfIpd = 0.032f;    // metres, mode 2

struct Wrapper {
    void** vtbl;
    BYTE   body[kMonitorSize - 8];  // mirror of DisplayMonitor +0x08..+0x3F
    void*  real;                    // +0x40: the engine's DisplayMonitor
};

using PFN_GetDisplay = void* (*)(void* manager, void* device, float aspect);
PFN_GetDisplay o_GetDisplay = nullptr;

int     g_mode = 0;
bool    g_installed = false;
bool    g_active = false;          // at least one frame wrapped
Wrapper g_wrap{};
BYTE    g_lastBody[kMonitorSize - 8];
// entry 0 is the RTTI locator (copied from the real vtable's [-1], for typeid/dynamic_cast)
void*   g_vtblStore[kSlots + 1];
void**  g_vtbl = g_vtblStore + 1;
void**  g_monitorVt = nullptr;     // DisplayMonitor vtable, verified by RTTI
void**  g_rejectedVt = nullptr;    // last vtable that was not a DisplayMonitor
float   g_clearColor[4] = {};      // the monitor's own backbuffer clear colour (mode 2)
DWORD   g_thread = 0;
bool    g_threadWarned = false, g_writeWarned = false, g_dtorWarned = false;

// mode 4
using PFN_ViewSetup = void (*)(void* camera, void* display, uint32_t plane, float aspect, void* a5, void* a6,
                               void* a7, void* a8);
PFN_ViewSetup o_ViewSetup = nullptr;
void*       g_viewRet = nullptr;     // return address of the call in the per-plane view builder
void*       g_cullRet = nullptr;     // return address of the call in SceneUpdate (culling frustum)
bool        g_stereo = false;        // this frame renders two planes (latched in GetDisplay)
StereoFrame g_sf{};
constexpr int kCtxNone = -1, kCtxCull = 2;
int         g_ctx = kCtxNone;        // view being built: plane 0/1, the culling frustum, or none
uint32_t    g_stereoFrames = 0;      // two-plane frames since activation
uint32_t    g_transitions = 0;       // 1 <-> 2 plane switches logged
bool        g_detail = false;        // log every slot call of this frame (first two-plane frames)

uint32_t  g_frame = 0;             // frames wrapped since activation
uint32_t  g_counts[kSlots] = {};   // calls since the last summary
uint32_t  g_summaryFrames = 0;
ULONGLONG g_summaryStart = 0;

BYTE* ImageBase() { return (BYTE*)GetModuleHandleW(nullptr); }

unsigned long long Rva(const void* p) { return (unsigned long long)((const BYTE*)p - ImageBase()); }

bool Readable(const void* p, size_t n)
{
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (const BYTE*)p + n <= (const BYTE*)mbi.BaseAddress + mbi.RegionSize;
}

bool Writable(const void* p, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!Readable(p, n) || !VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    return (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0;
}

bool InImage(const void* p, size_t n)
{
    auto base = ImageBase();
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    return (const BYTE*)p >= base && (const BYTE*)p + n <= base + nt->OptionalHeader.SizeOfImage && Readable(p, n);
}

void TextSection(BYTE*& start, size_t& size)
{
    auto base = ImageBase();
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    start = nullptr;
    size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
        if (memcmp(sec->Name, ".text", 5) == 0) start = base + sec->VirtualAddress, size = sec->Misc.VirtualSize;
}

BYTE* FindPattern(const char* pattern)
{
    BYTE* start;
    size_t size;
    TextSection(start, size);
    std::vector<int> bytes;
    for (const char* c = pattern; *c;) {
        if (*c == ' ') { c++; continue; }
        if (*c == '?') { bytes.push_back(-1); c += (c[1] == '?') ? 2 : 1; continue; }
        bytes.push_back((int)strtoul(c, nullptr, 16));
        c += 2;
    }
    BYTE* found = nullptr;
    for (BYTE* p = start; p && p + bytes.size() <= start + size; p++) {
        size_t i = 0;
        while (i < bytes.size() && (bytes[i] < 0 || p[i] == bytes[i])) i++;
        if (i == bytes.size()) {
            if (found) return nullptr;  // ambiguous
            found = p;
        }
    }
    return found;
}

// vtable[-1] -> complete object locator -> type descriptor name (MSVC x64 RTTI, image-relative).
bool IsDisplayMonitorVtable(void** vt)
{
    if (!InImage(vt - 1, 8)) return false;
    auto col = (const BYTE*)vt[-1];
    if (!InImage(col, 0x18) || *(const uint32_t*)col != 1) return false;
    auto td = ImageBase() + *(const uint32_t*)(col + 0x0C);
    static const char kName[] = ".?AVDisplayMonitor@@";
    return InImage(td, 0x10 + sizeof(kName)) && memcmp(td + 0x10, kName, sizeof(kName)) == 0;
}

// ---------------------------------------------------------------------------------------------
// Slots

void** RealVt() { return *(void***)g_wrap.real; }
bool   Verbose() { return g_frame <= kVerboseFrames || g_detail; }
// two planes this frame: always in modes 2/3, on VR frames in mode 4
bool   TwoPlanes() { return g_mode == 2 || g_mode == 3 || (g_mode == 4 && g_stereo); }
bool   InView() { return g_mode == 4 && g_stereo && g_ctx != kCtxNone; }
const StereoPlane& Plane(uint32_t plane) { return g_sf.plane[plane < 2 ? plane : 0]; }

void Count(int slot)
{
    g_counts[slot]++;
    if (GetCurrentThreadId() != g_thread && !g_threadWarned) {
        g_threadWarned = true;
        Log("display: WARNING slot +0x%02X called from thread %lu (GetDisplay ran on %lu)", slot * 8,
            GetCurrentThreadId(), g_thread);
    }
}

// Slots whose signature is not verified: forward rcx..r9 and two stack arguments unchanged.
// (Float arguments in xmm1-3 would not be forwarded; no DisplayMonitor implementation of these
// slots reads any, see the slot table in InstallDisplayPlanes.)
using GenFn = uintptr_t (*)(void*, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
template <int N>
uintptr_t Gen(Wrapper* w, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f)
{
    // counted after the call: Count may log, which could clobber xmm1-3 before they are forwarded
    uintptr_t r = ((GenFn)RealVt()[N])(w->real, a, b, c, d, e, f);
    Count(N);
    if (Verbose())
        Log("display +0x%02X(%llx, %llx, %llx) -> %llx", N * 8, (unsigned long long)a, (unsigned long long)b,
            (unsigned long long)c, (unsigned long long)r);
    return r;
}

// +0x00 scalar deleting destructor (rva 0x16C040: frees 0x40 bytes when flags & 1)
void* S_Dtor(Wrapper* w, uint32_t flags)
{
    Count(0);
    if (!g_dtorWarned) {
        g_dtorWarned = true;
        Log("display: engine called the destructor on the wrapper (flags %u); ignored, the real monitor stays with the display manager", flags);
    }
    return w;
}

// +0x38 numPlanes (rva 0x144730 returns 1)
uint32_t S_NumPlanes(Wrapper* w)
{
    Count(7);
    uint32_t r = ((uint32_t (*)(void*))RealVt()[7])(w->real);
    uint32_t out = TwoPlanes() ? 2 : r;
    if (Verbose()) Log("display +0x38 numPlanes() -> %u (real %u)", out, r);
    return out;
}

// +0x40 planeActive(plane) (rva 0x91A80 returns true)
bool S_PlaneActive(Wrapper* w, uint32_t plane)
{
    Count(8);
    bool r = ((bool (*)(void*, uint32_t))RealVt()[8])(w->real, plane);
    if (Verbose()) Log("display +0x40 planeActive(%u) -> %d", plane, r);
    return r;
}

// HUD layer (hudLayer=1). The overlay composite (rva 0x3EA780: manager, device, display, plane, ...)
// asks +0x48 whether to blend the UI overlay texture (manager+0x4848, "textureOverlayTexture") into
// the plane, else it blends the manager's 1x1 black texture (transmittance 1: no UI). At that call
// rsi holds the manager (it reads [rsi+0x4A5D] just before); the slot's stub passes rsi along.
// Engine texture object (D3D12TextureObject): type int at +0x10; ID3D12Resource at [[+0x98]+0x40]
// (type 4: [[[+0xA0]+0x28]+0x38]); current D3D12 state (per subresource) at [[+0x78]].
// A second composite (rva 0x6155B0, the per-view path 0x60F110 takes with post-processing on) asks
// +0x48 too and then reads [rbx+0x4848] (rbx = manager); on 0 it binds the view's own fallback
// texture ([rsi+0x2380]) instead of the overlay.
void*    g_hudRet = nullptr;       // return address of the 0x3EA780 +0x48 call (manager in rsi)
void*    g_hudRet2 = nullptr;      // return address of the 0x6155B0 +0x48 call (manager in rbx)
// Overlay begin (rva 0x3EA280) sets the overlay's aspect (manager+0x4A58, used for rotated
// elements: the speedometer's tick segments, minimap icons, clock hands, rotated text) to the
// overlay texture's w/h, then to +0x68(plane, 0) of the first plane whose +0x48 is non-zero. On the
// HUD layer the panel shows the overlay at the UI's shape (the game's start size, UiSize; see
// UiStretch in xr.cpp), not the texture's (the window's) nor an eye's: +0x48 answers as it is there
// and the +0x68 call that follows a non-zero answer (g_aspectSetRet) answers the UI's w/h (the
// panel's shape as long as UiStretch is within its clamp, i.e. any sane window). Without that call site
// (or the UI size) +0x48 answers 0 so the texture's w/h stays. Decided before the frame's capture:
// on a frame where the capture then fails (first frame, overlay resize) the HUD goes into the eye
// images with the UI's aspect for rotated elements (accepted: such frames are rare).
void*    g_aspectRet = nullptr;    // return address of that +0x48 call (rva 0x3EA6BD)
void*    g_aspectSetRet = nullptr; // return address of the +0x68 call after it (rva 0x3EA6DC)
bool     g_uiAspectNext = false;   // that +0x68 call answers the UI's aspect
uint32_t g_overlayOff = 0;         // manager offset of the overlay texture pointer
uint32_t g_hudFrame = ~0u;         // g_frame the result below is for (both planes ask)
bool     g_hudStrip = false;
bool     g_hudWarned = false;
bool     g_hudFound = true;        // the last overlay lookup worked (or none was made yet)

bool IsD3D12Object(void* p)
{
    void* vt = *(void**)p;
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)vt, &m) || !m)
        return false;
    wchar_t name[MAX_PATH];
    DWORD n = GetModuleFileNameW(m, name, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    const wchar_t* base = wcsrchr(name, L'\\');
    base = base ? base + 1 : name;
    return _wcsnicmp(base, L"d3d12", 5) == 0;  // d3d12.dll, d3d12core.dll, d3d12SDKLayers.dll
}

// The overlay's resource and state from the manager; false if anything does not look as expected.
// (No C++ objects here: __try.)
bool ReadOverlay(const BYTE* mgr, ID3D12Resource*& res, uint32_t& state)
{
    __try {
        const BYTE* tex = *(BYTE* const*)(mgr + g_overlayOff);
        if (!tex) return false;
        void* r;
        if (*(const int*)(tex + 0x10) != 4)
            r = *(void* const*)(*(BYTE* const*)(tex + 0x98) + 0x40);
        else
            r = *(void* const*)(*(BYTE* const*)(*(BYTE* const*)(tex + 0xA0) + 0x28) + 0x38);
        const uint32_t* st = *(const uint32_t* const*)(tex + 0x78);
        if (!r || !st || !IsD3D12Object(r)) return false;
        state = *st;
        res = (ID3D12Resource*)r;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// True: the bridge shows this frame's overlay on its own layer; the eyes get none.
bool StripHud(const BYTE* mgr)
{
    if (g_hudFrame == g_frame) return g_hudStrip;
    g_hudFrame = g_frame;
    g_hudStrip = false;
    ID3D12Resource* res = nullptr;
    uint32_t state = 0;
    g_hudFound = ReadOverlay(mgr, res, state);
    if (!g_hudFound) {
        if (!g_hudWarned) g_hudWarned = true, Log("HUD layer: the overlay texture was not found (game version changed?); HUD stays in the eye images");
        return false;
    }
    ID3D12Resource* checked = nullptr;
    if (FAILED(res->QueryInterface(IID_PPV_ARGS(&checked))) || !checked) {
        if (!g_hudWarned) g_hudWarned = true, Log("HUD layer: the overlay object is not an ID3D12Resource; HUD stays in the eye images");
        return false;
    }
    checked->Release();  // the engine keeps it alive; CaptureHud takes its own reference
    g_hudStrip = vr::CaptureHud(res, state);
    return g_hudStrip;
}

// +0x48 composite wanted(plane) (rva 0x16BF30: [this+0x18] == 0). 'rsi', 'rbx': the caller's (stub).
int S_Composite(Wrapper* w, uint32_t plane, uintptr_t rsi, uintptr_t rbx)
{
    Count(9);
    int r = ((int (*)(void*, uint32_t))RealVt()[9])(w->real, plane);
    void* ret = RETURN_ADDRESS();
    uintptr_t mgr = 0;
    if (g_hudRet && ret == g_hudRet) mgr = rsi;
    else if (g_hudRet2 && ret == g_hudRet2) mgr = rbx;
    static int seen = 0;
    if (mgr && g_stereo && !(seen & (ret == g_hudRet ? 1 : 2))) {
        seen |= ret == g_hudRet ? 1 : 2;
        Log("HUD layer: overlay composite exe+%llx asks for plane %u (real %d, manager %p)", Rva(ret), plane, r, (void*)mgr);
    }
    if (mgr && g_mode == 4 && g_stereo && plane < 2 && r && StripHud((const BYTE*)mgr))
        r = 0;
    if (g_aspectRet && ret == g_aspectRet) {
        g_uiAspectNext = false;
        if (g_mode == 4 && g_stereo && r && vr::HudCaptureAllowed()) {
            UINT uw = 0, uh = 0;
            const bool ui = g_aspectSetRet && UiSize(uw, uh) && uw && uh;
            static int logged = -1;
            if (logged != (int)ui) {
                logged = (int)ui;
                if (ui) Log("HUD layer: overlay aspect set to the UI's %ux%u (%.4f), the HUD panel's shape", uw, uh, (float)uw / (float)uh);
                else Log("HUD layer: overlay aspect kept at the overlay texture's (window) aspect");
            }
            if (ui) g_uiAspectNext = true;
            else r = 0;
        }
    }
    if (Verbose()) Log("display +0x48 composite(%u) -> %d", plane, r);
    return r;
}

// mov r8, rsi; mov r9, rbx; jmp [rip+0] -> S_Composite (the slot's own arguments stay in rcx/rdx)
void* MakeCompositeStub()
{
    BYTE* p = (BYTE*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) return nullptr;
    static const BYTE kCode[] = {0x49, 0x89, 0xF0, 0x49, 0x89, 0xD9, 0xFF, 0x25, 0, 0, 0, 0};
    memcpy(p, kCode, sizeof(kCode));
    void* target = (void*)S_Composite;
    memcpy(p + sizeof(kCode), &target, 8);
    DWORD old;
    if (!VirtualProtect(p, 64, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), p, 64);
    return p;
}

// +0x50 mode(plane): tail call to window->vt+0x18 (rva 0x16BF80); SceneUpdate treats 5/6/7 specially
int S_Mode(Wrapper* w, uint32_t plane)
{
    Count(10);
    int r = ((int (*)(void*, uint32_t))RealVt()[10])(w->real, plane);
    if (Verbose()) Log("display +0x50 mode(%u) -> %d", plane, r);
    return r;
}

// +0x58 frustum override(plane, &isOrtho, &left, &right, &bottom, &top); no-op in the monitor.
// Argument order from the caller 0x40C240 (which pre-fills the engine's own tangents).
void S_Frustum(Wrapper* w, uint32_t plane, bool* ortho, float* l, float* r, float* b, float* t)
{
    Count(11);
    ((void (*)(void*, uint32_t, bool*, float*, float*, float*, float*))RealVt()[11])(w->real, plane, ortho, l, r, b, t);
    if (!(ortho && l && r && b && t)) return;
    if (InView() && !*ortho) {
        const float* tan = g_ctx == kCtxCull ? g_sf.cullTan : g_sf.plane[g_ctx].tan;
        if (Verbose())
            Log("display +0x58 frustum(%u, view %d): engine l=%.4f r=%.4f b=%.4f t=%.4f -> l=%.4f r=%.4f b=%.4f t=%.4f",
                plane, g_ctx, *l, *r, *b, *t, tan[0], tan[1], tan[2], tan[3]);
        *l = tan[0], *r = tan[1], *b = tan[2], *t = tan[3];
        return;
    }
    if (g_mode == 4 && g_stereo && g_ctx == kCtxNone && plane < 2 && !*ortho) {
        // Outside ViewSetup: the engine's enclosing view over all planes (rva 0x40C6F0, from
        // SceneRender and the environment probe) combines each plane's eyeOffset with this
        // frustum. The both-eyes culling tangents (head axes) are wider than either eye, so the
        // combined view holds both eyes, canted ones too.
        const float* tan = g_sf.cullTan;
        if (Verbose())
            Log("display +0x58 frustum(%u, enclosing view): engine l=%.4f r=%.4f b=%.4f t=%.4f -> l=%.4f r=%.4f b=%.4f t=%.4f",
                plane, *l, *r, *b, *t, tan[0], tan[1], tan[2], tan[3]);
        *l = tan[0], *r = tan[1], *b = tan[2], *t = tan[3];
        return;
    }
    if (Verbose()) Log("display +0x58 frustum(%u) ortho=%d l=%.4f r=%.4f b=%.4f t=%.4f", plane, *ortho, *l, *r, *b, *t);
}

// +0x60 viewport origin(plane, &x, &y); no-op in the monitor (caller pre-fills 0,0; SceneRender).
// SceneRender stores it as the view viewport origin (view+0x434/0x438, next to the render size at
// +0x42C/0x430), and each plane renders into its own plane-sized targets, so a nonzero origin
// probably moves the plane's image off its own target. Mode 2 therefore keeps (0,0) and places
// the planes side by side only in the composite (+0xA8); mode 3 also returns (w/2, 0) here.
void S_Origin(Wrapper* w, uint32_t plane, uint32_t* x, uint32_t* y)
{
    Count(12);
    ((void (*)(void*, uint32_t, uint32_t*, uint32_t*))RealVt()[12])(w->real, plane, x, y);
    if (g_mode == 3 && x && y) {
        uint32_t width = ((uint32_t (*)(void*, uint32_t))RealVt()[18])(w->real, 0);
        *x = plane == 1 ? width / 2 : 0;
        *y = 0;
    }
    if (Verbose() && x && y) Log("display +0x60 origin(%u) -> %u, %u", plane, *x, *y);
}

// +0x68 aspect(plane, flag) -> float (rva 0x1EFFE0 returns [this+0x10])
float S_Aspect(Wrapper* w, uint32_t plane, uintptr_t flag)
{
    Count(13);
    float r = ((float (*)(void*, uint32_t, uintptr_t))RealVt()[13])(w->real, plane, flag);
    float out = r;
    UINT uw = 0, uh = 0;
    const bool uiAspect = g_aspectSetRet && RETURN_ADDRESS() == g_aspectSetRet && g_uiAspectNext;
    if (uiAspect) g_uiAspectNext = false;
    if (uiAspect && UiSize(uw, uh) && uw && uh)
        out = (float)uw / (float)uh;  // the overlay's aspect on the HUD layer (see S_Composite)
    else if (g_mode == 4 && g_stereo)
        out = (float)Plane(plane).w / (float)Plane(plane).h;
    else if (TwoPlanes())
        out = r * 0.5f;
    if (Verbose()) Log("display +0x68 aspect(%u, %u) -> %.4f (real %.4f)", plane, (unsigned)(flag & 0xFF), out, r);
    return out;
}

// +0x70 head position(&vec3) (rva 0x1EFF80 writes 0)
void S_HeadPos(Wrapper* w, float* out)
{
    Count(14);
    ((void (*)(void*, float*))RealVt()[14])(w->real, out);
    if (InView() && out) out[0] = out[1] = out[2] = 0;  // the view's whole pose goes into +0x78
    if (Verbose() && out) Log("display +0x70 headPos -> %.4f %.4f %.4f", out[0], out[1], out[2]);
}

// +0x78 head rotation(&mat4) (rva 0x1EFF90 writes identity)
void S_HeadRot(Wrapper* w, float* out)
{
    Count(15);
    ((void (*)(void*, float*))RealVt()[15])(w->real, out);
    if (InView() && out) {
        // The view's pose relative to the camera (head) as one rigid transform. The engine's 4x4
        // matrices keep the translation in elements 12..14 (rva 0x165180 builds its T matrices so),
        // i.e. out[4*i + j] = R[j][i] for the column-vector rotation matrix R.
        float q[4] = {0, 0, 0, 1};
        const float* pos = g_sf.cullPos;
        if (g_ctx != kCtxCull) memcpy(q, g_sf.plane[g_ctx].quat, sizeof(q)), pos = g_sf.plane[g_ctx].pos;
        float x = q[0], y = q[1], z = q[2], qw = q[3];
        float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * qw), 2 * (x * z + y * qw)},
                         {2 * (x * y + z * qw), 1 - 2 * (x * x + z * z), 2 * (y * z - x * qw)},
                         {2 * (x * z - y * qw), 2 * (y * z + x * qw), 1 - 2 * (x * x + y * y)}};
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) out[4 * i + j] = R[j][i];
            out[4 * i + 3] = 0;
        }
        out[12] = pos[0], out[13] = pos[1], out[14] = pos[2], out[15] = 1;
    }
    if (Verbose() && out)
        Log("display +0x78 headRot -> diag %.3f %.3f %.3f %.3f, row3 %.3f %.3f %.3f", out[0], out[5], out[10], out[15],
            out[12], out[13], out[14]);
}

// +0x80 eye offset(plane, &vec3) (rva 0x1EFFD0 writes 0). With identity head rotation it is in the
// camera's local frame (0x40C240 -> 0x165180: T(headPos) R(headRot) T(eyeOffset)); +X = right.
void S_EyeOffset(Wrapper* w, uint32_t plane, float* out)
{
    Count(16);
    ((void (*)(void*, uint32_t, float*))RealVt()[16])(w->real, plane, out);
    if ((g_mode == 2 || g_mode == 3) && out && plane < 2) out[0] += plane == 0 ? -kHalfIpd : kHalfIpd;
    // Mode 4 outside ViewSetup (the enclosing view, rva 0x40C6F0): the eye's position relative to
    // the head. Inside ViewSetup it stays 0, since the whole eye pose is in +0x78 there.
    if (g_mode == 4 && g_stereo && g_ctx == kCtxNone && out && plane < 2) memcpy(out, Plane(plane).pos, 3 * sizeof(float));
    if (Verbose() && out) Log("display +0x80 eyeOffset(%u) -> %.4f %.4f %.4f", plane, out[0], out[1], out[2]);
}

// +0x90 width(plane) (rva 0x16BF40 returns [this+8]); +0x98 height(plane) (rva 0x16BF50, [this+0xC])
uint32_t S_Width(Wrapper* w, uint32_t plane)
{
    Count(18);
    uint32_t r = ((uint32_t (*)(void*, uint32_t))RealVt()[18])(w->real, plane);
    uint32_t out = r;
    if (g_mode == 4 && g_stereo)
        out = Plane(plane).w;
    else if (TwoPlanes())
        out = r / 2;
    if (Verbose()) Log("display +0x90 width(%u) -> %u (real %u)", plane, out, r);
    return out;
}

uint32_t S_Height(Wrapper* w, uint32_t plane)
{
    Count(19);
    uint32_t r = ((uint32_t (*)(void*, uint32_t))RealVt()[19])(w->real, plane);
    uint32_t out = g_mode == 4 && g_stereo ? Plane(plane).h : r;
    if (Verbose()) Log("display +0x98 height(%u) -> %u (real %u)", plane, out, r);
    return out;
}

// +0xA8 bind plane target(device, plane, clear) (rva 0x16C070):
//   cmd = device->vt+0x148(); cmd->vt+0x20(cmd, clear, &clearColor, 0, 1, x=0, y=0, w, h)
// cmd->vt+0x20 is D3D12CommandBuffer rva 0x235280: binds the backbuffer, clears it with the colour
// only when clear == 1, sets viewport and scissor to (x, y, w, h). Engine callers pass clear = 0.
using PFN_BeginPass = uintptr_t (*)(void* cmd, uint32_t clear, const float* color, uintptr_t, uintptr_t,
                                    uint32_t x, uint32_t y, uint32_t w, uint32_t h);
uintptr_t S_Bind(Wrapper* w, void* device, uint32_t plane, uint32_t clear)
{
    Count(21);
    if (TwoPlanes() && device && *(void***)device) {
        auto getCmd = (void* (*)(void*))(*(void***)device)[0x148 / 8];
        void* cmd = getCmd ? getCmd(device) : nullptr;
        if (cmd && *(void***)cmd) {
            uint32_t width = ((uint32_t (*)(void*, uint32_t))RealVt()[18])(w->real, 0);
            uint32_t height = ((uint32_t (*)(void*, uint32_t))RealVt()[19])(w->real, 0);
            uint32_t pw = width / 2, ph = height, x = plane == 1 ? pw : 0;
            if (g_mode == 4) x = Plane(plane).x, pw = Plane(plane).w, ph = Plane(plane).h;
            uint32_t c = plane == 0 ? clear : 0;  // the second plane must not clear the first
            uintptr_t r = ((PFN_BeginPass)(*(void***)cmd)[0x20 / 8])(cmd, c, g_clearColor, 0, 1, x, 0, pw, ph);
            if (Verbose()) Log("display +0xA8 bind(%u, clear %u) -> viewport %u,0 %ux%u (cmd %p)", plane, c, x, pw, ph, cmd);
            return r;
        }
        static int noCmdLogs = 0;
        if (noCmdLogs < 5) noCmdLogs++, Log("display: +0xA8 no command buffer (device %p); forwarding", device);
    }
    uintptr_t r = ((uintptr_t (*)(void*, void*, uint32_t, uint32_t))RealVt()[21])(w->real, device, plane, clear);
    if (Verbose()) Log("display +0xA8 bind(device %p, plane %u, clear %u) -> %llx", device, plane, clear, (unsigned long long)r);
    return r;
}

// ViewSetup(camera, display, plane, aspect, ...) (rva 0x40C240), mode 4: tells the slots which view
// the engine is building while it reads the head pose and frustum.
void Hook_ViewSetup(void* camera, void* display, uint32_t plane, float aspect, void* a5, void* a6, void* a7, void* a8)
{
    void* ret = RETURN_ADDRESS();
    int saved = g_ctx;
    g_ctx = kCtxNone;
    if (display == &g_wrap && g_stereo) {
        if (ret == g_cullRet)
            g_ctx = kCtxCull;
        else if (ret == g_viewRet && plane < 2)
            g_ctx = (int)plane;
    }
    // a5/a6 point to the near/far distances (floats in the caller's frame, rva 0x40C240 reads
    // *a5/*a6 for the projection; SceneUpdate then culls with the same far value). SceneUpdate caps
    // its culling far below the camera's far in mono too; the bound is applied to that capped value.
    if (g_ctx == kCtxCull && a5) *(float*)a5 *= g_sf.cullNearScale;
    if (g_ctx == kCtxCull && a6) *(float*)a6 = *(float*)a6 * g_sf.cullFarScale + g_sf.cullFarAdd;
    if (g_detail)
        Log("display: ViewSetup(plane %u) from %s -> view %d (near %.3f far %.1f)", plane,
            ret == g_cullRet ? "SceneUpdate (culling)" : ret == g_viewRet ? "the view builder" : "elsewhere", g_ctx,
            a5 ? *(float*)a5 : 0.0f, a6 ? *(float*)a6 : 0.0f);
    o_ViewSetup(camera, display, plane, aspect, a5, a6, a7, a8);
    g_ctx = saved;
}

// Camera monitors (mirrors with a custom camera, setReflectionMapCustomCamera; e.g. the Daimler
// pack's EnterableCameraMirrors), issue #26. The render graph execute (rva 0x5EC660) first sets up
// every view, then records the draws. For each view with mirrors it gathers the visible ones
// (rva 0x76DFA0: entries of 0x68 bytes in ctx+0x20..+0x28; +0x1C..+0x28 the mirror's screen rect,
// normalised, +0x2C its area, +0x44 the camera aspect, +0x60 the custom camera node, null for a
// plain mirror) and sets up their renders (rva 0x76E8B0, hooked): each entry is rendered into the
// view's own reflection target at its rect (a custom camera fits its whole picture into the rect,
// rva 0x76F4E0), and the rect is written into the mirror's material (+0x240 offset, +0x244 size).
// mirrorShader.xml samples a custom camera's picture at uvOffset + meshUV * uvSize from that
// material value. The material value is one per mirror, not per view, so with two planes both eyes
// read the rect of the plane set up last, while the other eye's target holds the picture at its own
// rect: that eye showed a shifted, cut-off picture next to dark target. Plain mirrors sample by
// screen position and do not use the region.
// On two-plane frames the first view that sets up a custom camera fixes that camera's rect for the
// frame; later views render it at the same rect, so every target holds the picture where the
// material points. Plain mirrors and one-plane frames are untouched. The setup puts overlapping
// rects on separate targets (at most 8 per view), so a shared rect that would newly overlap another
// entry of the later view is not applied (that monitor stays as before in that eye rather than
// costing a target).
using PFN_ReflSetup = void (*)(BYTE* ctx, uintptr_t size, uintptr_t a3, uintptr_t a4, uintptr_t a5);
PFN_ReflSetup o_ReflSetup = nullptr;
constexpr size_t kReflEntry = 0x68;  // gathered mirror entry
constexpr size_t kReflMax = 64;     // entries per view accepted (the setup sorts, then uses 16)
constexpr int    kCamRects = 64;     // cached cameras per frame (a view has at most kReflMax)
struct CamRect {
    const void* cam;
    float       aspect;
    float       rect[5];  // entry +0x1C..+0x2C: rect and area
};
CamRect  g_camRects[kCamRects];
int      g_camRectCount = 0;
uint32_t g_camRectFrame = ~0u;  // g_frame the table is for
uint32_t g_camRectLogs = 0;
uint32_t g_camRectSkipLogs = 0;

// Entry rects (+0x1C x0, +0x20 x1, +0x24 y1, +0x28 y0, normalised) intersect.
bool RectsOverlap(const float* a, const float* b)
{
    auto lo = [](float p, float q) { return p < q ? p : q; };
    auto hi = [](float p, float q) { return p < q ? q : p; };
    return lo(a[0], a[1]) < hi(b[0], b[1]) && lo(b[0], b[1]) < hi(a[0], a[1]) &&
           lo(a[2], a[3]) < hi(b[2], b[3]) && lo(b[2], b[3]) < hi(a[2], a[3]);
}

void Hook_ReflSetup(BYTE* ctx, uintptr_t size, uintptr_t a3, uintptr_t a4, uintptr_t a5)
{
    if (g_mode == 4 && g_stereo && Readable(ctx, 0x30)) {
        if (g_camRectFrame != g_frame) g_camRectFrame = g_frame, g_camRectCount = 0;
        BYTE* begin = *(BYTE**)(ctx + 0x20);
        BYTE* end = *(BYTE**)(ctx + 0x28);
        size_t bytes = begin && end > begin ? (size_t)(end - begin) : 0;
        if (bytes && bytes % kReflEntry == 0 && bytes <= kReflMax * kReflEntry && Writable(begin, bytes)) {
            for (BYTE* e = begin; e < end; e += kReflEntry) {
                const void* cam = *(void* const*)(e + 0x60);
                if (!cam) continue;
                float aspect = *(const float*)(e + 0x44);
                float* rect = (float*)(e + 0x1C);
                // the gather merges a view's entries with the same camera and aspect into one
                // (their rects united), so this is the engine's own key
                CamRect* known = nullptr;
                for (int i = 0; i < g_camRectCount; i++)
                    if (g_camRects[i].cam == cam && g_camRects[i].aspect == aspect) known = &g_camRects[i];
                bool clash = false;
                if (known) {
                    for (BYTE* o = begin; o < end && !clash; o += kReflEntry) {
                        const float* other = (const float*)(o + 0x1C);
                        clash = o != e && RectsOverlap(known->rect, other) && !RectsOverlap(rect, other);
                    }
                    if (clash && g_camRectSkipLogs < 8) {
                        g_camRectSkipLogs++;
                        Log("display: camera monitor %p (frame %u): shared rect would overlap another mirror, kept view rect",
                            cam, g_frame);
                    }
                }
                if (known && !clash) {
                    if (g_camRectLogs < 8 && memcmp(rect, known->rect, sizeof(known->rect)) != 0) {
                        g_camRectLogs++;
                        Log("display: camera monitor %p (frame %u): view rect %.3f %.3f %.3f %.3f -> shared rect %.3f %.3f %.3f %.3f",
                            cam, g_frame, rect[0], rect[1], rect[2], rect[3], known->rect[0], known->rect[1],
                            known->rect[2], known->rect[3]);
                    }
                    memcpy(rect, known->rect, sizeof(known->rect));
                } else if (!known && g_camRectCount < kCamRects) {
                    CamRect& c = g_camRects[g_camRectCount++];
                    c.cam = cam;
                    c.aspect = aspect;
                    memcpy(c.rect, rect, sizeof(c.rect));
                }
            }
        }
    }
    o_ReflSetup(ctx, size, a3, a4, a5);
}


void BuildVtable()
{
    g_vtbl[0] = (void*)S_Dtor;
    g_vtbl[1] = (void*)Gen<1>;    // +0x08 returns false
    g_vtbl[2] = (void*)Gen<2>;    // +0x10 returns false
    g_vtbl[3] = (void*)Gen<3>;    // +0x18 returns true
    g_vtbl[4] = (void*)Gen<4>;    // +0x20 begin frame(device), no-op
    g_vtbl[5] = (void*)Gen<5>;    // +0x28 end frame(device), no-op
    g_vtbl[6] = (void*)Gen<6>;    // +0x30 hidden-return-pointer call to window->vt+0x28
    g_vtbl[7] = (void*)S_NumPlanes;
    g_vtbl[8] = (void*)S_PlaneActive;
    static void* compositeStub = MakeCompositeStub();
    if (!compositeStub) g_hudRet = g_hudRet2 = g_aspectRet = g_aspectSetRet = nullptr;  // the slot's extra arguments are then garbage: never read
    g_vtbl[9] = compositeStub ? compositeStub : (void*)S_Composite;
    g_vtbl[10] = (void*)S_Mode;
    g_vtbl[11] = (void*)S_Frustum;
    g_vtbl[12] = (void*)S_Origin;
    g_vtbl[13] = (void*)S_Aspect;
    g_vtbl[14] = (void*)S_HeadPos;
    g_vtbl[15] = (void*)S_HeadRot;
    g_vtbl[16] = (void*)S_EyeOffset;
    g_vtbl[17] = (void*)Gen<17>;  // +0x88 no-op
    g_vtbl[18] = (void*)S_Width;
    g_vtbl[19] = (void*)S_Height;
    g_vtbl[20] = (void*)Gen<20>;  // +0xA0 no-op
    g_vtbl[21] = (void*)S_Bind;
    g_vtbl[22] = (void*)Gen<22>;  // +0xB0 end pass(device, plane): cmd->vt+0x28
    g_vtbl[23] = (void*)Gen<23>;  // +0xB8 returns 0 (compared with a per-view target in 0x60F110)
    g_wrap.vtbl = g_vtbl;
}

// ---------------------------------------------------------------------------------------------

void LogSummary(ULONGLONG now)
{
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "display: %u frames in %.1fs, calls/frame:", g_summaryFrames,
                     (now - g_summaryStart) / 1000.0);
    for (int i = 0; i < kSlots && n > 0 && n < (int)sizeof(buf) - 24; i++)
        if (g_counts[i]) n += snprintf(buf + n, sizeof(buf) - n, " +0x%02X=%.2f", i * 8, (double)g_counts[i] / g_summaryFrames);
    Log("%s", buf);
    memset(g_counts, 0, sizeof(g_counts));
    g_summaryFrames = 0;
    g_summaryStart = now;
}

void LogUpscalerModules()
{
    static const wchar_t* kModules[] = {L"nvngx_dlss.dll", L"sl.dlss.dll", L"sl.dlss_g.dll", L"nvngx_dlssg.dll",
                                        L"libxess.dll", L"amd_fidelityfx_dx12.dll", L"ffx_fsr3upscaler_x64.dll"};
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "display: upscaler libraries loaded:");
    bool any = false;
    for (auto m : kModules)
        if (GetModuleHandleW(m)) {
            n += snprintf(buf + n, sizeof(buf) - n, " %ls", m);
            any = true;
        }
    Log("%s%s (loaded is not the same as active; the engine's upscaler is plane-0-only, set DLSS/FSR/XeSS off for mode 2)",
        buf, any ? "" : " none");
}

void* Hook_GetDisplay(void* manager, void* device, float aspect)
{
    void* d = o_GetDisplay(manager, device, aspect);
    if (!d) {
        static bool logged = false;
        if (!logged) Log("display: GetDisplay returned null; not wrapping");
        logged = true;
        return d;
    }
    void** vt = *(void***)d;
    if (vt != g_monitorVt) {
        if (vt == g_rejectedVt) return d;
        if (!IsDisplayMonitorVtable(vt)) {
            g_rejectedVt = vt;
            Log("display: frame display %p (vtable exe+%llx) is not a DisplayMonitor (HMD driver active?); passing it through unwrapped",
                d, Rva(vt));
            return d;
        }
        if (g_monitorVt) Log("display: DisplayMonitor vtable changed to exe+%llx", Rva(vt));
        g_monitorVt = vt;
        g_vtblStore[0] = vt[-1];
        Log("display: DisplayMonitor vtable exe+%llx (RTTI)", Rva(vt));
        if (g_mode >= 2) {
            // the monitor's clear colour: movdqa xmm0, [rip+disp32] at +0x19 of its +0xA8 slot
            auto bind = (const BYTE*)vt[21];
            if (InImage(bind, 0x21) && memcmp(bind + 0x19, "\x66\x0F\x6F\x05", 4) == 0) {
                auto color = bind + 0x21 + *(const int32_t*)(bind + 0x1D);
                if (InImage(color, 16)) memcpy(g_clearColor, color, 16);
            } else {
                Log("display: clear colour not found in +0xA8 (exe+%llx); using black", Rva(bind));
            }
            Log("display: clear colour %.3f %.3f %.3f %.3f", g_clearColor[0], g_clearColor[1], g_clearColor[2], g_clearColor[3]);
        }
    }

    if (!g_active) {
        g_active = true;
        g_thread = GetCurrentThreadId();
        g_summaryStart = GetTickCount64();
        LogUpscalerModules();
    }
    if (g_wrap.real && !g_writeWarned && memcmp(g_wrap.body, g_lastBody, sizeof(g_lastBody)) != 0) {
        g_writeWarned = true;
        for (size_t i = 0; i < sizeof(g_lastBody); i++)
            if (g_wrap.body[i] != g_lastBody[i]) {
                Log("display: WARNING the engine wrote into the wrapper (first change at +0x%02zX: %02X -> %02X); such writes do not reach the real monitor",
                    i + 8, g_lastBody[i], g_wrap.body[i]);
                break;
            }
    }
    if (d != g_wrap.real) {
        auto m = (const BYTE*)d;
        Log("display: wrapping DisplayMonitor %p (mode %d): %ux%u aspect %.4f, window %p, +0x18=%u",
            d, g_mode, *(const uint32_t*)(m + 8), *(const uint32_t*)(m + 0xC), *(const float*)(m + 0x10),
            *(void* const*)(m + 0x38), m[0x18]);
    }
    memcpy(g_wrap.body, (const BYTE*)d + 8, sizeof(g_wrap.body));
    memcpy(g_lastBody, g_wrap.body, sizeof(g_lastBody));
    g_wrap.real = d;

    g_frame++;
    g_summaryFrames++;
    if (g_mode == 4) {
        // decided once per frame, before SceneUpdate sizes the per-plane state from numPlanes
        bool was = g_stereo;
        uint32_t bw = ((uint32_t (*)(void*, uint32_t))RealVt()[18])(d, 0);
        uint32_t bh = ((uint32_t (*)(void*, uint32_t))RealVt()[19])(d, 0);
        g_stereo = vr::BeginStereoFrame(bw, bh, g_sf);
        g_detail = g_stereo && g_stereoFrames < 2;  // every slot call of the first two-plane frames
        if (g_stereo) g_stereoFrames++;
        if (g_stereo != was && g_transitions < 20) {
            g_transitions++;
            Log("display: frame %u: %s", g_frame,
                g_stereo ? "two planes (VR view)" : "one plane (no VR view this frame)");
        }
    }
    if (Verbose()) Log("display: --- frame %u: GetDisplay(manager %p, device %p, aspect %.4f) -> %p", g_frame, manager, device, aspect, d);
    ULONGLONG now = GetTickCount64();
    if (now - g_summaryStart >= 10000) LogSummary(now);
    return &g_wrap;
}

} // namespace

int DisplayPlanesActive() { return g_active ? g_mode : 0; }

BYTE* FindTextPattern(const char* pattern) { return FindPattern(pattern); }

bool HudLayerAvailable() { return g_installed && g_mode == 4 && g_hudRet != nullptr && g_hudFound; }
bool HudSitesFound() { return g_installed && g_mode == 4 && g_hudRet != nullptr; }

// Copies the first n bytes of fn (whole instructions, no rip-relative operands) and a jump back.
void* MakeTrampoline(BYTE* fn, size_t n)
{
    BYTE* tramp = (BYTE*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!tramp) return nullptr;
    memcpy(tramp, fn, n);
    BYTE jmp[14] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0] ; dq target
    BYTE* back = fn + n;
    memcpy(jmp + 6, &back, 8);
    memcpy(tramp + n, jmp, sizeof(jmp));
    DWORD old;
    if (!VirtualProtect(tramp, 64, PAGE_EXECUTE_READ, &old)) return nullptr;
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    return tramp;
}

// ViewSetup and its two call sites (mode 4). Returns the function or null (logged when 'log').
BYTE* FindViewSetup(bool log)
{
    // the per-plane view builder (rva 0x40C5C0): reads near/far (+0x154/+0x158) and calls ViewSetup at +0x67
    BYTE* builder = FindPattern(
        "4C 8B DC 53 48 81 EC C0 00 00 00 F3 0F 10 82 54 01 00 00 48 8B D9 F3 0F 10 8A 58 01 00 00");
    if (!builder || builder[0x67] != 0xE8) {
        if (log) Log("display planes: view builder not found (game version changed?)");
        return nullptr;
    }
    BYTE* viewCall = builder + 0x67;
    BYTE* fn = viewCall + 5 + *(const int32_t*)(viewCall + 1);
    // push rbp/rbx/rsi/rdi/r12/r14/r15; lea rbp,[rsp-80h] (16 bytes, relocated by the hook)
    static const BYTE kPrologue[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
                                     0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0x80};
    if (!InImage(fn - 1, sizeof(kPrologue) + 1) || fn[-1] != 0xCC || memcmp(fn, kPrologue, sizeof(kPrologue)) != 0) {
        if (log) Log("display planes: unknown ViewSetup prologue at exe+%llx", Rva(fn));
        return nullptr;
    }
    // every direct call: the builder's and SceneUpdate's (movaps xmm3,xmm4; xor r8d,r8d (plane 0); mov rdx,r12)
    static const BYTE kCullSite[] = {0x0F, 0x28, 0xDC, 0x45, 0x33, 0xC0, 0x49, 0x8B, 0xD4};
    BYTE* start;
    size_t size;
    TextSection(start, size);
    int calls = 0;
    BYTE* cullCall = nullptr;
    for (BYTE* q = start + sizeof(kCullSite); q + 5 <= start + size; q++) {
        if (*q != 0xE8 || q + 5 + *(const int32_t*)(q + 1) != fn) continue;
        calls++;
        if (q != viewCall && memcmp(q - sizeof(kCullSite), kCullSite, sizeof(kCullSite)) == 0) cullCall = q;
    }
    if (calls != 2 || !cullCall) {
        if (log) Log("display planes: ViewSetup exe+%llx has %d direct calls (expected 2: view builder + SceneUpdate%s)",
                     Rva(fn), calls, cullCall ? "" : ", SceneUpdate's not found");
        return nullptr;
    }
    g_viewRet = viewCall + 5;
    g_cullRet = cullCall + 5;
    Log("display planes: ViewSetup exe+%llx, called from exe+%llx (views) and exe+%llx (culling)", Rva(fn),
        Rva(viewCall), Rva(cullCall));
    return fn;
}

// HUD layer: the overlay composite's +0x48 call and the overlay texture's manager offset (mode 4).
void FindHudSites()
{
    if (!g_config.hudLayer) {
        Log("HUD layer: off (hudLayer=0)");
        return;
    }
    // overlay begin (rva 0x3EA280): mov [rdi+off],rax (the new overlay texture); then the aspect
    // xorps; mov rcx,r14; cvtsi2ss x2; divss; movss [rdi+4A58h],xmm1
    BYTE* begin = FindPattern("48 89 87 ?? ?? 00 00 0F 57 C0 49 8B CE F3 49 0F 2A CF F3 49 0F 2A C4 F3 0F 5E C8 F3 0F 11 8F");
    // composite (rva 0x3EA780): cmp byte [rsi+4A5Dh],0; cmovne ebx,eax; mov rax,[r14]; add rbx,rcx;
    // mov rcx,r14; call [rax+48h]  (r14 = display, rsi = manager)
    BYTE* call = FindPattern("80 BE ?? ?? 00 00 00 0F 45 D8 49 8B 06 48 03 D9 49 8B CE FF 50 48");
    if (!begin || !call) {
        Log("HUD layer: engine overlay code not found (game version changed?); HUD stays in the eye images");
        return;
    }
    g_overlayOff = *(const uint32_t*)(begin + 3);
    g_hudRet = call + 22;
    // begin + 35: mov rax,[r14]; call [rax+38h]; test eax,eax; je; mov rax,[r14]; mov edx,ebx;
    // mov rcx,r14; call [rax+48h]  (the aspect loop's first +0x48 query)
    static const BYTE kAspectLoop[] = {0x49, 0x8B, 0x06, 0xFF, 0x50, 0x38, 0x85, 0xC0, 0x74};
    static const BYTE kAspectCall[] = {0x49, 0x8B, 0x06, 0x8B, 0xD3, 0x49, 0x8B, 0xCE, 0xFF, 0x50, 0x48};
    // after it: mov r9,[r14]; mov rcx,r14; test eax,eax; jne +0Ch; (inc ebx; call [r9+38h]; cmp ebx,eax;
    // jb; jmp); xor r8d,r8d; mov edx,ebx; call [r9+68h]; movss [rdi+4A58h],xmm0
    static const BYTE kAspectHead[] = {0x4D, 0x8B, 0x0E, 0x49, 0x8B, 0xCE, 0x85, 0xC0, 0x75, 0x0C};
    static const BYTE kAspectSet[] = {0x45, 0x33, 0xC0, 0x8B, 0xD3, 0x41, 0xFF, 0x51, 0x68, 0xF3, 0x0F, 0x11, 0x87};
    if (memcmp(begin + 35, kAspectLoop, sizeof(kAspectLoop)) == 0 && memcmp(begin + 45, kAspectCall, sizeof(kAspectCall)) == 0) {
        g_aspectRet = begin + 56;
        if (memcmp(begin + 56, kAspectHead, sizeof(kAspectHead)) == 0 && memcmp(begin + 78, kAspectSet, sizeof(kAspectSet)) == 0 &&
            *(const uint32_t*)(begin + 91) == *(const uint32_t*)(begin + 31))  // the same aspect field
            g_aspectSetRet = begin + 87;
        else
            Log("HUD layer: overlay aspect store not found; rotated HUD elements may look squeezed on the panel");
    } else
        Log("HUD layer: overlay aspect query not found; rotated HUD elements may look stretched on the panel");
    // 0x6155B0: mov r9,[rsi+1B20h]; mov rbx,rax (the manager getter's result); test r9,r9; je;
    // mov rcx,[r9]; mov edx,[rsi+1B30h]; mov r8,[rcx+48h]; mov rcx,r9; call r8; test eax,eax; je;
    // mov rax,[rbx+off]
    BYTE* call2 = FindPattern("4C 8B 8E ?? ?? 00 00 48 8B D8 4D 85 C9 74 ?? 49 8B 09 8B 96 ?? ?? 00 00 4C 8B 41 48 "
                              "49 8B C9 41 FF D0 85 C0 74 ?? 48 8B 83 ?? ?? 00 00");
    if (call2 && *(const uint32_t*)(call2 + 41) == g_overlayOff)
        g_hudRet2 = call2 + 34;
    else
        Log("HUD layer: post-processing composite not found; with post-processing on the HUD stays in the eye images");
    Log("HUD layer: overlay texture at manager+0x%X, composite queries return to exe+%llx and exe+%llx, aspect query to exe+%llx (store exe+%llx)",
        g_overlayOff, Rva(g_hudRet), g_hudRet2 ? Rva(g_hudRet2) : 0ull, g_aspectRet ? Rva(g_aspectRet) : 0ull,
        g_aspectSetRet ? Rva(g_aspectSetRet) : 0ull);
}

// ---------------------------------------------------------------------------------------------
// Light data per pass (mode 4). Right eye: sun shadows of the wrong shape (PCSS) or the whole eye
// shadowed (hard shadows). Static RE (rvas: current build 6b03781c / old build 6ae078f7):
//  - Each lit culling view (main camera, mirror, environment map) owns a light data object at +0x968
//    (light grid; the sun's shadow cascade matrices at +0x8..+0x408 that the shadow mask's Prepare
//    (0x469090 / 0x467440) and the lighting read). The graph execute refreshes it each frame.
//  - AddPass (0x5EDEC0 / 0x5EC190) takes the frame's next pooled pass element and stores the culling
//    view in it (+0x8), but the element's light data pointer (+0x650) is only set by its constructor:
//    it stays that of the view the element was FIRST created for. The engine relies on the n-th lit
//    pass of a frame always belonging to the n-th culling view. With two planes both eye passes use
//    culling view 0, so when a mirror or environment map created the second element earlier (flat
//    screen, before VR was switched on), the right eye is shaded with that view's light data.
// The hook sets the pointer from the pass's own culling view, what the constructor does for a new
// element. Not only for two-plane frames: elements created by those go to mirrors after a switch
// back to flat. shadowPlaneFix=0 only logs the mismatch.
//  - The pointer also OWNS the light data: the pass state's destructor (0x6335B0 / 0x6317C0, for every
//    pooled element when the graph goes) frees it; the culling view never does. So the hook remembers
//    which object each element owns (the one it was constructed with) and the destructor hook puts that
//    back. An element the engine constructed with an object another element owns already (e.g. both made by
//    two-plane frames) owns none: the engine alone would free that object twice.
using PFN_AddPass = BYTE* (*)(void* graph, void* node, uint64_t id, uint64_t flags, void* jitter, uint64_t a6,
                              const char* name, void* cull);
using PFN_PassStateDtor = void (*)(BYTE* state);
static PFN_AddPass o_AddPass = nullptr;
static PFN_PassStateDtor o_PassStateDtor = nullptr;
static uint32_t g_passLightOff = 0;  // light data pointer in a pass element (0x650)
static uint32_t g_cullLightOff = 0;  // light data pointer in a culling view (0x968)
constexpr uint32_t kStateLight = 0x20;  // light data pointer in the pass state (element +0x630)
struct PassOwner { void** slot; void* owned; };  // an element's light data pointer, the object it must free
static std::vector<PassOwner> g_passOwners;
static SRWLOCK g_passOwnersLock = SRWLOCK_INIT;

// Called before the slot is changed for the first time: what it holds is the constructor's object.
static void NotePassOwner(void** slot)
{
    AcquireSRWLockExclusive(&g_passOwnersLock);
    void* owned = *slot;
    bool known = false;
    for (const PassOwner& o : g_passOwners) {
        if (o.slot == slot) known = true;
        if (o.owned == *slot) owned = nullptr;  // another element frees it
    }
    if (!known) g_passOwners.push_back({slot, owned});
    ReleaseSRWLockExclusive(&g_passOwnersLock);
}

static void Hook_PassStateDtor(BYTE* state)
{
    void** slot = (void**)(state + kStateLight);
    AcquireSRWLockExclusive(&g_passOwnersLock);
    for (size_t i = 0; i < g_passOwners.size(); i++)
        if (g_passOwners[i].slot == slot) {
            *slot = g_passOwners[i].owned;  // null: the destructor skips it
            g_passOwners.erase(g_passOwners.begin() + i);
            break;
        }
    ReleaseSRWLockExclusive(&g_passOwnersLock);
    o_PassStateDtor(state);
}

static BYTE* Hook_AddPass(void* graph, void* node, uint64_t id, uint64_t flags, void* jitter, uint64_t a6,
                          const char* name, void* cull)
{
    BYTE* view = o_AddPass(graph, node, id, flags, jitter, a6, name, cull);
    BYTE* elem = view - 0x20;
    if (g_config.passProfile) passprof::NotePass(elem, (uint32_t)id, name);
    BYTE* owner = *(BYTE**)(elem + 8);  // the culling view the engine found in this frame's list, or null
    if (!owner) return view;
    void* own = *(void**)(owner + g_cullLightOff);
    void** slot = (void**)(elem + g_passLightOff);
    void* had = *slot;
    bool stale = own && had != own;
    if (own && g_config.shadowPlaneFix) {
        NotePassOwner(slot);  // every lit element, so a later one made with the same object is recognised
        *slot = own;
    }

    // every pass of the first two-plane frames, then the first corrections (frames are built on one thread)
    static uint32_t lastFrame = ~0u, frames = 0, staleLines = 0;
    if (g_stereo && lastFrame != g_frame && frames < 4) lastFrame = g_frame, frames++;
    bool first = g_stereo && lastFrame == g_frame && frames <= 3;
    if (first || (stale && staleLines < 10)) {
        if (!first) staleLines++;
        Log("shadow: frame %u (%s) pass %x '%.40s': culling view %p, light data %p, its view's %p: %s", g_frame,
            g_stereo ? "two planes" : "one plane", (uint32_t)id, name ? name : "", owner, had, own,
            !stale ? "ok" : g_config.shadowPlaneFix ? "STALE, corrected" : "STALE, left as is (shadowPlaneFix=0)");
    }
    return view;
}

static void InstallPassLightHook()
{
    // in AddPass, a new element: mov r8,[r15+968h] (culling view's light data); mov rdx,[rbp+8]; xor eax,eax;
    // mov [rdi],eax; mov [rdi+8],rax; mov [rdi+10h],r12d; lea rcx,[rdi+20h]; call view ctor; nop;
    // lea rcx,[rdi+630h]; mov rdx,rbp; call pass state ctor (r8 = light data -> its +0x20)
    BYTE* site = FindPattern("4D 8B 87 ?? ?? 00 00 48 8B 55 08 33 C0 89 07 48 89 47 08 44 89 67 10 48 8D 4F 20 "
                             "E8 ?? ?? ?? ?? 90 48 8D 8F ?? ?? 00 00 48 8B D5 E8 ?? ?? ?? ??");
    if (!site) {
        Log("shadow planes: render pass setup not found (game version changed?); right-eye sun shadows may be wrong");
        return;
    }
    BYTE* fn = site - 0xB7;
    BYTE* ctor = site + 48 + *(const int32_t*)(site + 44);
    // mov [rsp+8],rbx; mov [rsp+10h],rbp; mov [rsp+18h],rsi (15 bytes, relocated as is)
    static const BYTE kPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10,
                                     0x48, 0x89, 0x74, 0x24, 0x18};
    static const BYTE kStoreCull[] = {0x4C, 0x89, 0x7B, 0x08};   // mov [rbx+8],r15: +0x1E3
    // pass state dtor: mov [rsp+8],rbx; mov [rsp+10h],rsi; push rdi; sub rsp,20h (15 bytes, relocated as is);
    // mov rsi,rcx; mov rbx,[rcx+20h] (light data); test rbx,rbx; je; cmp dword [rbx+500h],0
    BYTE* dtor = FindPattern("48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F1 48 8B 59 20 48 85 DB 0F 84 ?? ?? ?? ?? "
                             "83 BB 00 05 00 00 00");
    static const BYTE kStoreLight[] = {0x49, 0x89, 0x6E, 0x20};  // mov [r14+20h],rbp: pass state ctor +0x8A
    if (!dtor || !InImage(fn, 0x200) || memcmp(fn, kPrologue, sizeof(kPrologue)) != 0 ||
        memcmp(fn + 0x1E3, kStoreCull, sizeof(kStoreCull)) != 0 || !InImage(ctor, 0x100) ||
        memcmp(ctor + 0x8A, kStoreLight, sizeof(kStoreLight)) != 0) {
        Log("shadow planes: unknown render pass setup at exe+%llx%s; right-eye sun shadows may be wrong", Rva(fn),
            dtor ? "" : " (destructor not found)");
        return;
    }
    g_cullLightOff = *(const uint32_t*)(site + 3);
    g_passLightOff = *(const uint32_t*)(site + 36) + kStateLight;
    void* tramp = MakeTrampoline(fn, sizeof(kPrologue));
    if (!tramp) return;
    if (g_config.shadowPlaneFix) {  // first: without it no pointer may be changed
        void* dtorTramp = MakeTrampoline(dtor, 15);
        if (!dtorTramp) return;
        o_PassStateDtor = (PFN_PassStateDtor)dtorTramp;
        if (!WriteJump(dtor, (void*)Hook_PassStateDtor)) {
            Log("shadow planes: pass destructor hook at exe+%llx FAILED; right-eye sun shadows may be wrong", Rva(dtor));
            return;
        }
    }
    o_AddPass = (PFN_AddPass)tramp;
    bool ok = WriteJump(fn, (void*)Hook_AddPass);
    Log("shadow planes: render pass setup exe+%llx hooked %s (light data: pass +0x%x, culling view +0x%x; shadowPlaneFix=%d)",
        Rva(fn), ok ? "ok" : "FAILED", g_passLightOff, g_cullLightOff, g_config.shadowPlaneFix ? 1 : 0);
}

// The mirror render setup (rva 0x76E8B0) from its only call, in the render graph execute
// (rva 0x5ECB05). Hooked when found; without it camera monitors stay wrong in one eye.
void InstallReflSetupHook()
{
    // mov rdx,[r13+658h]; mov eax,[rdx+42Ch]; mov [rbp+x],eax; mov eax,[rdx+430h]; mov [rbp+x],eax;
    // lea rcx,[r13+6A0h]; mov rax,[rdx+5A8h]; mov [rsp+20h],rax; mov r9d,[rbp+x]; mov r8,r12;
    // mov rdx,[rbp+x]; call setup
    BYTE* site = FindPattern("49 8B 95 ?? ?? 00 00 8B 82 2C 04 00 00 89 45 ?? 8B 82 30 04 00 00 89 45 ?? "
                             "49 8D 8D ?? ?? 00 00 48 8B 82 A8 05 00 00 48 89 44 24 20 44 8B 4D ?? 4D 8B C4 "
                             "48 8B 55 ?? E8 ?? ?? ?? ??");
    if (!site) {
        Log("display planes: mirror render setup not found (game version changed?); camera monitors may be wrong in one eye");
        return;
    }
    BYTE* call = site + 55;
    BYTE* fn = call + 5 + *(const int32_t*)(call + 1);
    // mov rax,rsp; mov [rax+10h],rdx; push rbp/rbx/rsi/rdi/r12/r13 (15 bytes, relocated as is)
    static const BYTE kPrologue[] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55, 0x53,
                                     0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
    if (!InImage(fn, sizeof(kPrologue)) || memcmp(fn, kPrologue, sizeof(kPrologue)) != 0) {
        Log("display planes: unknown mirror render setup prologue at exe+%llx; camera monitors may be wrong in one eye", Rva(fn));
        return;
    }
    void* tramp = MakeTrampoline(fn, sizeof(kPrologue));
    if (!tramp) return;
    o_ReflSetup = (PFN_ReflSetup)tramp;
    bool ok = WriteJump(fn, (void*)Hook_ReflSetup);
    Log("display planes: mirror render setup exe+%llx (called from exe+%llx) hooked %s", Rva(fn), Rva(call),
        ok ? "ok" : "FAILED");
}

bool InstallDisplayPlanes(bool final)
{
    static bool disabledLogged = false;
    if (g_installed) return true;
    if (!final && g_config.deferPatches) return false;
    if (g_config.displayPlanes <= 0) {
        if (!disabledLogged) Log("display planes: off (displayPlanes=0)");
        disabledLogged = true;
        return false;
    }
    // GetDisplay(manager, device, aspect) (rva 0xF5B40): body from "cmp qword [rcx+20h], 0" on:
    //   if (mgr->driver) { delete mgr->monitor; mgr->monitor = 0; return driver->vt+0x28(device); }
    BYTE* anchor = FindPattern(
        "48 83 79 20 00 74 ?? 48 8B 49 28 48 85 C9 74 ?? 48 8B 01 BA 01 00 00 00 FF 10 48 C7 43 28 00 00 00 00 "
        "48 8B 4B 20 48 8B 01 48 8B D7");
    if (!anchor) {
        if (final) Log("display planes: GetDisplay not found (game version changed?); engine untouched");
        return false;
    }
    // mov [rsp+10h],rbx; push rdi; sub rsp,30h; movaps [rsp+20h],xmm6 (15 bytes, no rip-relative
    // operands, relocated as is), then movaps xmm6,xmm2; mov rdi,rdx; mov rbx,rcx
    static const BYTE kPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x0F, 0x29,
                                     0x74, 0x24, 0x20, 0x0F, 0x28, 0xF2, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9};
    constexpr size_t kRelocated = 15;
    BYTE* fn = anchor - sizeof(kPrologue);
    if (memcmp(fn, kPrologue, sizeof(kPrologue)) != 0 || fn[-1] != 0xCC) {
        char hex[3 * 24 + 1] = {};
        for (int i = 0; i < 24; i++) sprintf(hex + i * 3, "%02X ", fn[i]);
        Log("display planes: unknown GetDisplay prologue at exe+%llx (%s); engine untouched", Rva(fn), hex);
        return false;
    }
    int mode = g_config.displayPlanes;
    if (mode > 4) {
        if (final) Log("display planes: unknown mode %d; engine untouched", mode);
        return false;
    }
    if (mode == 4) {
        // the headset mode needs ViewSetup too; without it the engine stays untouched (eyes alternate)
        static bool viewLogged = false;
        BYTE* view = FindViewSetup(final && !viewLogged);
        if (final) viewLogged = true;
        if (!view) {
            if (final) Log("display planes: mode 4 unavailable; engine untouched, eyes alternate");
            return false;
        }
        void* viewTramp = MakeTrampoline(view, 16);
        if (!viewTramp) return false;
        o_ViewSetup = (PFN_ViewSetup)viewTramp;
        if (!WriteJump(view, (void*)Hook_ViewSetup)) {
            Log("display planes: ViewSetup hook FAILED; engine untouched");
            return false;
        }
        FindHudSites();  // before BuildVtable
        InstallReflSetupHook();
        InstallPassLightHook();
    }
    void* tramp = MakeTrampoline(fn, kRelocated);
    if (!tramp) return false;  // (mode 4: the ViewSetup hook stays, passing through: g_stereo is never set)
    o_GetDisplay = (PFN_GetDisplay)tramp;
    g_mode = mode;
    BuildVtable();
    bool ok = WriteJump(fn, (void*)Hook_GetDisplay);
    static const char* kModeNames[] = {"", "pass-through probe", "two planes side by side", "two planes, origin offset",
                                       "headset: both eyes in one frame"};
    Log("display planes: GetDisplay at exe+%llx hooked %s (mode %d: %s)", Rva(fn), ok ? "ok" : "FAILED", g_mode,
        kModeNames[g_mode]);
    g_installed = ok;
    return ok;
}
