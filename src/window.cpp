#include "window.h"
#include "config.h"
#include "log.h"
#include <windowsx.h>
#include <algorithm>
#include <atomic>

namespace {

HWND    g_hwnd = nullptr;        // window being fitted (only set when it is shrunk)
HWND    g_gameHwnd = nullptr;    // the game's swap chain window, always known
bool    g_gameClip = false;      // the game has its own cursor clip active (mouse look)
bool    g_weClipped = false;
UINT    g_vw = 0, g_vh = 0;   // client size the engine believes it has (= render size)
double  g_scale = 1.0;        // real client size / virtual client size
WNDPROC g_origProc = nullptr;
bool    g_applying = false;

using PFN_GetClientRect = BOOL(WINAPI*)(HWND, LPRECT);
using PFN_ScreenToClient = BOOL(WINAPI*)(HWND, LPPOINT);
using PFN_ClientToScreen = BOOL(WINAPI*)(HWND, LPPOINT);
using PFN_SetWindowPos = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
using PFN_GetWindowRect = BOOL(WINAPI*)(HWND, LPRECT);
using PFN_GetMonitorInfoW = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using PFN_SetWindowsHookExW = HHOOK(WINAPI*)(int, HOOKPROC, HINSTANCE, DWORD);
using PFN_GetMonitorInfoA = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);

PFN_GetClientRect  o_GetClientRect = nullptr;
PFN_ScreenToClient o_ScreenToClient = nullptr;
PFN_ClientToScreen o_ClientToScreen = nullptr;
PFN_SetWindowPos   o_SetWindowPos = nullptr;
PFN_GetWindowRect  o_GetWindowRect = nullptr;
PFN_GetMonitorInfoW o_GetMonitorInfoW = nullptr;
PFN_GetMonitorInfoA o_GetMonitorInfoA = nullptr;
PFN_SetWindowsHookExW o_SetWindowsHookExW = nullptr;
BOOL(WINAPI* o_SetCursorPos)(int, int) = nullptr;
BOOL(WINAPI* o_ClipCursor)(const RECT*) = nullptr;
// The o_ pointers are never cleared once set: a slot whose restore failed (or a thread already
// inside a hook) keeps calling through them. Whether the full set is installed is this flag; the
// hooks only change results once FitWindow has run, which needs it.
bool g_hooksInstalled = false;
HOOKPROC g_engineCallWndProc = nullptr;
HOOKPROC g_engineCallWndRetProc = nullptr;
SIZE               g_frame = {0, 0};  // border + caption around the client area
SIZE               g_realOuter = {0, 0};  // window size we keep the real window at
HWND               g_procHwnd = nullptr;  // window whose procedure is ours (WndProc)

// Flat screen window (flatWindow, #10). While VR is off the window gets the player's flat state
// (borderless full screen or a window filling the work area) and the engine follows it: in its
// windowed mode it resizes its swap chain to the client size SDL reports (SDL_WINDOWEVENT_RESIZED,
// D3D12RenderWindow rva 0x2402B0), and EngineApplication::render reads the render size and the 3D
// aspect from that size every frame. The switch back to VR restores the style, the rectangle and
// the fit state saved here, which brings the engine back to the VR render size the same way.
// Applied on the window's own thread (a posted message), where SDL's messages run.
struct FlatSaved {
    HWND   hwnd = nullptr;
    LONG   style = 0, exStyle = 0;
    RECT   rect{};             // real outer rectangle
    SIZE   client{};           // real client size
    bool   active = false;     // the fit translation was on (render size larger than the window)
    UINT   vw = 0, vh = 0;
    SIZE   frame{}, realOuter{};
    double scale = 1.0;
};
UINT                   g_flatMsg = 0;          // registered message: wParam 1 flat, 0 VR
// the window that has the flat state (null: none): no fit translation and no re-fit for it; a
// window the game creates meanwhile gets the normal fit
std::atomic<HWND>      g_flatHwnd{nullptr};
bool                   g_restorePending = false;  // restore deferred while minimised (window thread)
std::atomic<bool>      g_flatWant{false};      // last state requested (any thread)
FlatSaved              g_saved;                // window thread only
bool                   g_sizing = false;       // our own resize is in progress (window thread)
SIZE                   g_applyOuter = {0, 0};  // its outer size (WM_GETMINMAXINFO lets it through)
// switch back to VR: the size the engine must come back to; the session waits for it (FlatDisplayBusy)
std::atomic<UINT>      g_restoreW{0}, g_restoreH{0};
std::atomic<ULONGLONG> g_restoreUntil{0};      // GetTickCount64 deadline, 0 = nothing pending

bool IsFlat(HWND h) { return h && h == g_flatHwnd.load(); }
bool Active(HWND h) { return h && h == g_hwnd && g_scale < 0.999 && !IsFlat(h); }

void ApplyFlat(HWND hwnd, bool flat);

LPARAM ScaleMouseLParam(LPARAM lp)
{
    int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
    x = (int)(x / g_scale + 0.5);
    y = (int)(y / g_scale + 0.5);
    return MAKELPARAM((short)x, (short)y);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (g_flatMsg && msg == g_flatMsg) {
        ApplyFlat(hwnd, wp != 0);
        return 0;
    }
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED && g_restorePending && g_flatMsg) {
        g_restorePending = false;  // one post (ApplyFlat sets it again if still minimised)
        PostMessageW(hwnd, g_flatMsg, 0, 0);  // the deferred VR restore (ApplyFlat)
    }
    if (msg == WM_GETMINMAXINFO && g_sizing && !Active(hwnd)) {
        // SDL holds a window it did not make resizable at its current size: let our resize through
        LRESULT r = CallWindowProcW(g_origProc, hwnd, msg, wp, lp);
        auto* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize = {160, 120};
        mm->ptMaxTrackSize.x = std::max(mm->ptMaxTrackSize.x, g_applyOuter.cx);
        mm->ptMaxTrackSize.y = std::max(mm->ptMaxTrackSize.y, g_applyOuter.cy);
        return r;
    }
    if (Active(hwnd)) {
        switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) lp = MAKELPARAM(g_vw, g_vh);
            break;
        case WM_GETMINMAXINFO: {
            // the engine claims a minimum size of the full render size, which Windows enforces
            LRESULT r = CallWindowProcW(g_origProc, hwnd, msg, wp, lp);
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = {160, 120};
            mm->ptMaxTrackSize.x = std::max({mm->ptMaxTrackSize.x, g_realOuter.cx, g_sizing ? g_applyOuter.cx : 0L});
            mm->ptMaxTrackSize.y = std::max({mm->ptMaxTrackSize.y, g_realOuter.cy, g_sizing ? g_applyOuter.cy : 0L});
            return r;
        }
        case WM_WINDOWPOSCHANGING: {
            // let the engine see its request, then hold the real window at the fitted size
            auto* pos = (WINDOWPOS*)lp;
            LRESULT r = CallWindowProcW(g_origProc, hwnd, msg, wp, lp);
            if (!(pos->flags & SWP_NOSIZE) && !IsIconic(hwnd) && !IsZoomed(hwnd)) {
                pos->cx = g_realOuter.cx;
                pos->cy = g_realOuter.cy;
            }
            return r;
        }
        case WM_WINDOWPOSCHANGED: {
            // report the full-size window; DefWindowProc derives WM_SIZE from this copy
            WINDOWPOS wpos = *(WINDOWPOS*)lp;
            if (!(wpos.flags & SWP_NOSIZE)) {
                wpos.cx = (int)g_vw + g_frame.cx;
                wpos.cy = (int)g_vh + g_frame.cy;
            }
            return CallWindowProcW(g_origProc, hwnd, msg, wp, (LPARAM)&wpos);
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
        case WM_MOUSEHOVER:
            lp = ScaleMouseLParam(lp);
            break;
        default:
            break;
        }
    }
    return CallWindowProcW(g_origProc, hwnd, msg, wp, lp);
}

BOOL WINAPI Hook_GetClientRect(HWND h, LPRECT r)
{
    BOOL ok = o_GetClientRect(h, r);
    if (ok && Active(h)) *r = {0, 0, (LONG)g_vw, (LONG)g_vh};
    return ok;
}

BOOL WINAPI Hook_GetWindowRect(HWND h, LPRECT r)
{
    BOOL ok = o_GetWindowRect(h, r);
    if (ok && Active(h)) {
        r->right = r->left + (LONG)g_vw + g_frame.cx;
        r->bottom = r->top + (LONG)g_vh + g_frame.cy;
    }
    return ok;
}

// Message hooks see messages before the window procedure, so translate WM_SIZE for them as well.
LRESULT CALLBACK WrapCallWndProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && lp) {
        CWPSTRUCT c = *(CWPSTRUCT*)lp;
        if (c.message == WM_SIZE && Active(c.hwnd) && c.wParam != SIZE_MINIMIZED) {
            c.lParam = MAKELPARAM(g_vw, g_vh);
            return g_engineCallWndProc(code, wp, (LPARAM)&c);
        }
    }
    return g_engineCallWndProc(code, wp, lp);
}

LRESULT CALLBACK WrapCallWndRetProc(int code, WPARAM wp, LPARAM lp)
{
    if (code >= 0 && lp) {
        CWPRETSTRUCT c = *(CWPRETSTRUCT*)lp;
        if (c.message == WM_SIZE && Active(c.hwnd) && c.wParam != SIZE_MINIMIZED) {
            c.lParam = MAKELPARAM(g_vw, g_vh);
            return g_engineCallWndRetProc(code, wp, (LPARAM)&c);
        }
    }
    return g_engineCallWndRetProc(code, wp, lp);
}

HHOOK WINAPI Hook_SetWindowsHookExW(int id, HOOKPROC proc, HINSTANCE mod, DWORD thread)
{
    Log("engine SetWindowsHookExW id=%d thread=%lu", id, thread);
    if (id == WH_CALLWNDPROC && proc) {
        g_engineCallWndProc = proc;
        proc = WrapCallWndProc;
    } else if (id == WH_CALLWNDPROCRET && proc) {
        g_engineCallWndRetProc = proc;
        proc = WrapCallWndRetProc;
    }
    return o_SetWindowsHookExW(id, proc, mod, thread);
}

// The engine clamps its render size to the monitor's work area; report one that fits the full size.
void EnlargeMonitor(LPMONITORINFO mi)
{
    if (!g_hwnd || g_scale >= 0.999 || IsFlat(g_hwnd) || !mi) return;  // (flat: the real monitor)
    LONG needW = (LONG)g_vw + g_frame.cx, needH = (LONG)g_vh + g_frame.cy;
    for (RECT* r : {&mi->rcWork, &mi->rcMonitor}) {
        if (r->right - r->left < needW) r->right = r->left + needW;
        if (r->bottom - r->top < needH) r->bottom = r->top + needH;
    }
}

BOOL WINAPI Hook_GetMonitorInfoW(HMONITOR m, LPMONITORINFO mi)
{
    BOOL ok = o_GetMonitorInfoW(m, mi);
    if (ok) EnlargeMonitor(mi);
    return ok;
}

BOOL WINAPI Hook_GetMonitorInfoA(HMONITOR m, LPMONITORINFO mi)
{
    BOOL ok = o_GetMonitorInfoA(m, mi);
    if (ok) EnlargeMonitor(mi);
    return ok;
}

BOOL WINAPI Hook_ScreenToClient(HWND h, LPPOINT p)
{
    BOOL ok = o_ScreenToClient(h, p);
    if (ok && Active(h)) {
        p->x = (LONG)(p->x / g_scale + 0.5);
        p->y = (LONG)(p->y / g_scale + 0.5);
    }
    return ok;
}

// Deliberately NOT scaled: SDL measures the window as ClientToScreen(GetClientRect corners), so
// an unscaled mapping keeps it at the full render size. Cursor warps and clip rectangles that SDL
// derives from it are mapped back into the real window in SetCursorPos/ClipCursor below.
BOOL WINAPI Hook_ClientToScreen(HWND h, LPPOINT p)
{
    return o_ClientToScreen(h, p);
}

POINT RealOrigin()
{
    POINT o = {0, 0};
    o_ClientToScreen(g_hwnd, &o);
    return o;
}

POINT VirtualScreenToReal(POINT p)
{
    POINT o = RealOrigin();
    return {o.x + (LONG)((p.x - o.x) * g_scale + 0.5), o.y + (LONG)((p.y - o.y) * g_scale + 0.5)};
}

std::atomic<unsigned> g_gameWarps{0};

BOOL WINAPI Hook_SetCursorPos(int x, int y)
{
    g_gameWarps++;
    if (Active(g_hwnd)) {
        POINT r = VirtualScreenToReal({x, y});
        x = r.x;
        y = r.y;
    }
    return o_SetCursorPos(x, y);
}

BOOL WINAPI Hook_ClipCursor(const RECT* rc)
{
    g_gameClip = rc != nullptr;
    if (rc && Active(g_hwnd)) {
        POINT a = VirtualScreenToReal({rc->left, rc->top});
        POINT b = VirtualScreenToReal({rc->right, rc->bottom});
        RECT r = {a.x, a.y, b.x, b.y};
        return o_ClipCursor(&r);
    }
    return o_ClipCursor(rc);
}

// Border + caption size of the window around its client area.
SIZE FrameSize(HWND h)
{
    RECT wr, cr;
    GetWindowRect(h, &wr);
    o_GetClientRect(h, &cr);
    return {(wr.right - wr.left) - cr.right, (wr.bottom - wr.top) - cr.bottom};
}

BOOL WINAPI Hook_SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags)
{
    if (IsFlat(h)) {
        // flat window: the engine sizing or centring its window for the VR render size (e.g. while
        // it starts with startInVr=0) would undo it; the VR rectangle comes back with the switch to VR.
        // (Only the engine's calls come here, through its imports: our own resizes do not. Needs
        // fitWindow=1, which installs this hook.)
        Log("engine SetWindowPos -> %d,%d %dx%d flags 0x%x: kept at the flat window", x, y, cx, cy, flags);
        flags |= SWP_NOSIZE | SWP_NOMOVE;
    }
    if (Active(h) && !g_applying) {
        SIZE f = FrameSize(h);
        if (!(flags & SWP_NOSIZE)) {
            // the engine sizes its window for the full render size; keep it fitted to the screen
            cx = (int)((cx - f.cx) * g_scale + 0.5) + f.cx;
            cy = (int)((cy - f.cy) * g_scale + 0.5) + f.cy;
        }
        if (!(flags & SWP_NOMOVE)) {
            // the engine centres the window for the size it believes in, which pushes the real
            // (smaller) window off screen; keep the real window inside the work area
            int w = cx, hgt = cy;
            if (flags & SWP_NOSIZE) {
                RECT wr;
                GetWindowRect(h, &wr);
                w = wr.right - wr.left;
                hgt = wr.bottom - wr.top;
            }
            MONITORINFO mi{sizeof(mi)};
            o_GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
            x = std::max((int)mi.rcWork.left, std::min(x, (int)mi.rcWork.right - w));
            y = std::max((int)mi.rcWork.top, std::min(y, (int)mi.rcWork.bottom - hgt));
        }
    }
    if (h == g_hwnd) Log("engine SetWindowPos -> %d,%d %dx%d flags 0x%x", x, y, cx, cy, flags);
    return o_SetWindowPos(h, after, x, y, cx, cy, flags);
}

// The game executable's import address table slot for dll!func, or null if it does not import it
// by name.
void** FindIatSlot(const char* dll, const char* func)
{
    auto base = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((char*)(base + imp->Name), dll) != 0) continue;
        auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        auto addrs = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            if (strcmp((char*)ibn->Name, func) == 0) return (void**)&addrs->u1.Function;
        }
    }
    return nullptr;
}

// False if the slot could not be written, or was written but its page protection not restored
// (the caller checks the slot's value to tell the two apart).
bool WriteSlot(void** slot, void* value)
{
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *slot = value;
    return VirtualProtect(slot, sizeof(void*), old, &old) != FALSE;
}

} // namespace

bool InstallWindowHooks()
{
    if (!g_config.fitWindow) return false;
    struct ImportHook {
        const char* func;
        void*       hook;
        void**      original;
        void**      slot;
        void*       prev;         // slot value before this call (restored if the install fails)
    };
    ImportHook hooks[] = {
        {"GetClientRect", (void*)Hook_GetClientRect, (void**)&o_GetClientRect},
        {"ScreenToClient", (void*)Hook_ScreenToClient, (void**)&o_ScreenToClient},
        {"ClientToScreen", (void*)Hook_ClientToScreen, (void**)&o_ClientToScreen},
        {"SetWindowPos", (void*)Hook_SetWindowPos, (void**)&o_SetWindowPos},
        {"GetWindowRect", (void*)Hook_GetWindowRect, (void**)&o_GetWindowRect},
        {"GetMonitorInfoW", (void*)Hook_GetMonitorInfoW, (void**)&o_GetMonitorInfoW},
        {"GetMonitorInfoA", (void*)Hook_GetMonitorInfoA, (void**)&o_GetMonitorInfoA},
        {"SetWindowsHookExW", (void*)Hook_SetWindowsHookExW, (void**)&o_SetWindowsHookExW},
        {"SetCursorPos", (void*)Hook_SetCursorPos, (void**)&o_SetCursorPos},
        {"ClipCursor", (void*)Hook_ClipCursor, (void**)&o_ClipCursor},
    };
    // All or nothing: the hooks and FitWindow call each other's originals (SetWindowPos uses
    // o_GetMonitorInfoW), so FitWindow runs only with g_hooksInstalled. Every slot is found before
    // any is written.
    bool found = true;
    for (auto& h : hooks) {
        h.slot = FindIatSlot("user32.dll", h.func);
        if (!h.slot) {
            Log("window fit hooks: the game does not import user32!%s", h.func);
            found = false;
        }
    }
    if (!found) {
        Log("window fit hooks FAILED (none installed)");
        return false;
    }
    size_t done = 0;
    for (; done < sizeof(hooks) / sizeof(hooks[0]); done++) {
        ImportHook& h = hooks[done];
        h.prev = *h.slot;
        if (h.prev == h.hook) continue;  // already hooked (safe to call again)
        // keep the first original when re-applied over a wrapper that replaced our hook; set
        // before the slot is written, so the hook never sees it null
        if (!*h.original) *h.original = h.prev;
        if (!WriteSlot(h.slot, h.hook)) {
            Log("window fit hooks: could not patch user32!%s (error %lu)", h.func, GetLastError());
            break;
        }
    }
    const size_t count = sizeof(hooks) / sizeof(hooks[0]);
    if (done < count) {
        // undo the slots this call wrote (including the failed one, if the write happened and only
        // the protection restore failed), back to what they held before it
        bool restored = true;
        for (size_t i = 0; i <= done && i < count; i++) {
            ImportHook& h = hooks[i];
            if (h.prev == h.hook || *h.slot == h.prev) continue;
            if (!WriteSlot(h.slot, h.prev) && *h.slot != h.prev) {
                // still hooked: harmless, the hook calls the (kept) original while not installed
                Log("window fit hooks: could not restore user32!%s (error %lu)", h.func, GetLastError());
                restored = false;
            }
        }
        Log("window fit hooks FAILED (%s)", restored ? "none installed" : "some slots stay hooked, inactive");
        return false;
    }
    g_hooksInstalled = true;
    Log("window fit hooks installed");
    return true;
}

namespace {

void EnsureSubclass(HWND hwnd)
{
    if (hwnd == g_procHwnd) return;
    WNDPROC cur = (WNDPROC)GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    if (cur == WndProc) {  // (already ours: never chain to ourselves)
        g_procHwnd = hwnd;
        return;
    }
    g_origProc = cur;  // set before WndProc can run on it
    SetLastError(0);
    if (!SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)WndProc) && GetLastError()) {
        static int failLogs = 0;
        if (failLogs < 5) {
            failLogs++;
            Log("window: subclassing the game window failed (%lu)", GetLastError());
        }
        return;
    }
    g_procHwnd = hwnd;
}

bool Windowed(LONG style) { return (style & WS_CAPTION) || (style & WS_THICKFRAME) || (style & WS_BORDER); }

// Our own resize (our module's imports: never the translated sizes), past SDL's size limits.
BOOL ResizeTo(HWND hwnd, const RECT& r)
{
    g_sizing = true;
    g_applyOuter = {r.right - r.left, r.bottom - r.top};
    BOOL ok = SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                           SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    g_sizing = false;
    return ok;
}

// Window thread (posted by FlatDisplay).
void ApplyFlat(HWND hwnd, bool flat)
{
    if (flat) {
        g_restorePending = false;
        if (g_flatHwnd) return;
        g_restoreUntil = 0;  // (a restore still waited for is moot now)
        const int mode = g_config.flatWindow;
        if (mode == 0) {
            Log("flat window: flatWindow=0, the window keeps the VR render size");
            return;
        }
        if (IsIconic(hwnd)) {
            Log("flat window: the game window is minimised; left as it is");
            return;
        }
        if (!Windowed(GetWindowLongW(hwnd, GWL_STYLE))) {
            // the engine's own borderless or exclusive mode follows no resize (D3D12RenderWindow)
            Log("flat window: the game runs full screen (its display settings); left as it is");
            return;
        }
        if (IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        FlatSaved sv;
        sv.hwnd = hwnd;
        sv.style = GetWindowLongW(hwnd, GWL_STYLE);
        sv.exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
        RECT cr{};
        GetWindowRect(hwnd, &sv.rect);
        GetClientRect(hwnd, &cr);
        sv.client = {cr.right, cr.bottom};
        sv.active = Active(hwnd);
        sv.vw = g_vw;
        sv.vh = g_vh;
        sv.frame = g_frame;
        sv.realOuter = g_realOuter;
        sv.scale = g_scale;

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
            Log("flat window: no monitor information (%lu); the window is left as it is", GetLastError());
            return;
        }
        LONG newStyle = sv.style, newEx = sv.exStyle;
        RECT target = mi.rcWork;
        if (mode == 1) {
            newStyle = (sv.style & ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) | WS_POPUP;
            newEx = sv.exStyle & ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
            target = mi.rcMonitor;
        }
        g_saved = sv;
        g_flatHwnd = hwnd;  // the translation stops before the engine sees the new size
        if (newStyle != sv.style) SetWindowLongW(hwnd, GWL_STYLE, newStyle);
        if (newEx != sv.exStyle) SetWindowLongW(hwnd, GWL_EXSTYLE, newEx);
        if (!ResizeTo(hwnd, target)) {
            const DWORD err = GetLastError();
            SetWindowLongW(hwnd, GWL_STYLE, sv.style);
            SetWindowLongW(hwnd, GWL_EXSTYLE, sv.exStyle);
            g_flatHwnd = nullptr;
            ResizeTo(hwnd, sv.rect);
            Log("flat window: resizing the window failed (%lu); it keeps the VR render size", err);
            return;
        }
        GetClientRect(hwnd, &cr);
        Log("flat window: %s, client %ldx%ld at %ld,%ld (VR window client %ldx%ld%s)",
            mode == 1 ? "borderless full screen" : "window filling the work area", cr.right, cr.bottom, target.left,
            target.top, sv.client.cx, sv.client.cy, sv.active ? ", rendering larger" : "");
        return;
    }

    if (!g_flatHwnd) {
        g_restoreUntil = 0;  // nothing was changed: nothing to wait for
        return;
    }
    const FlatSaved sv = g_saved;
    if (sv.hwnd != hwnd) {
        // the game made a new window meanwhile: it got the normal fit (FitWindow) when it was made
        g_flatHwnd = nullptr;
        g_restoreUntil = 0;
        Log("flat window: the game window changed while flat; not restored");
        return;
    }
    if (IsIconic(hwnd)) {
        // restored once the window is no longer minimised (WndProc, WM_SIZE); VR waits for it
        if (!g_restorePending) Log("flat window: the game window is minimised; the VR window is restored when it is not");
        g_restorePending = true;
        g_restoreUntil = ~0ull;
        return;
    }
    g_restorePending = false;
    g_restoreUntil = GetTickCount64() + 3000;
    // the fit state first: every message the restore causes already sees the VR render size
    g_vw = sv.vw;
    g_vh = sv.vh;
    g_frame = sv.frame;
    g_realOuter = sv.realOuter;
    g_scale = sv.scale;
    g_restoreW = sv.active ? sv.vw : (UINT)sv.client.cx;
    g_restoreH = sv.active ? sv.vh : (UINT)sv.client.cy;
    g_flatHwnd = nullptr;
    SetWindowLongW(hwnd, GWL_STYLE, sv.style);
    SetWindowLongW(hwnd, GWL_EXSTYLE, sv.exStyle);
    if (!ResizeTo(hwnd, sv.rect)) {
        Log("flat window: restoring the VR window failed (%lu)", GetLastError());
        g_restoreUntil = 0;
        return;
    }
    Log("flat window: VR window restored at %ld,%ld (game size %ux%u)", sv.rect.left, sv.rect.top,
        g_restoreW.load(), g_restoreH.load());
}

} // namespace

void FlatDisplay(bool flat)
{
    if (!g_flatMsg) g_flatMsg = RegisterWindowMessageW(L"FS25VR.FlatWindow");
    const bool was = g_flatWant.exchange(flat);
    if (was == flat) return;  // (VR at the start, or the same state again: nothing to change)
    HWND h = g_gameHwnd;
    if (!h || !g_flatMsg) {
        static bool logged = false;
        if (!logged) logged = true, Log("flat window: no game window yet; tried again at the next frame");
        g_flatWant = was;  // (called every frame while flat)
        return;
    }
    // the VR session waits until the engine is back at the VR size (3 s at most)
    if (!flat) {
        g_restoreW = 0;  // published by ApplyFlat once the window is restored
        g_restoreH = 0;
        g_restoreUntil = GetTickCount64() + 3000;
    }
    EnsureSubclass(h);
    if (g_procHwnd != h || !PostMessageW(h, g_flatMsg, flat ? 1 : 0, 0)) {
        static int logs = 0;
        if (logs < 5) logs++, Log("flat window: the game window could not be reached (%lu); tried again at the next frame", GetLastError());
        g_restoreUntil = 0;
        g_flatWant = was;  // (called every frame: ApplyVrMode)
    }
}

bool FlatDisplayBusy()
{
    const ULONGLONG until = g_restoreUntil;
    if (!until) return false;
    // a deferred restore whose flat window is gone or replaced: nothing will restore it
    const HWND fh = g_flatHwnd.load();
    if (fh && (!IsWindow(fh) || (g_gameHwnd && g_gameHwnd != fh))) {
        g_flatHwnd = nullptr;
        g_restoreUntil = 0;
        Log("flat window: the flat window is gone or replaced; VR starts without restoring it");
        return false;
    }
    if (GetTickCount64() < until) return true;
    g_restoreUntil = 0;
    Log("flat window: the game did not return to %ux%u within 3 s; VR starts anyway", g_restoreW.load(),
        g_restoreH.load());
    return false;
}

void FitWindow(HWND hwnd, UINT renderW, UINT renderH)
{
    if (hwnd) g_gameHwnd = hwnd;
    if (g_restoreUntil && g_restoreW && renderW == g_restoreW && renderH == g_restoreH) {
        g_restoreUntil = 0;  // (any other size: the timeout, FlatDisplayBusy)
        Log("flat window: the game is back at %ux%u", renderW, renderH);
    }
    if (IsFlat(hwnd)) return;  // the flat state: the engine follows the window, nothing to fit
    if (!g_config.fitWindow || !g_hooksInstalled || !hwnd || renderW == 0 || renderH == 0) return;
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    if (!(style & WS_CAPTION) && !(style & WS_THICKFRAME) && !(style & WS_BORDER)) {
        // borderless fullscreen: the window is the monitor, nothing to fit
        if (hwnd == g_hwnd) g_scale = 1.0;
        return;
    }

    MONITORINFO mi{sizeof(mi)};
    o_GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int workW = mi.rcWork.right - mi.rcWork.left;
    int workH = mi.rcWork.bottom - mi.rcWork.top;

    if (hwnd == g_hwnd && g_vw && renderW < g_vw && renderH < g_vh) {
        Log("ignoring resize to %ux%u (smaller than render size %ux%u)", renderW, renderH, g_vw, g_vh);
        renderW = g_vw;
        renderH = g_vh;
    }
    g_hwnd = hwnd;
    EnsureSubclass(hwnd);
    g_vw = renderW;
    g_vh = renderH;
    g_scale = 1.0;  // measure the frame with the hooks off
    SIZE f = FrameSize(hwnd);
    g_frame = f;
    double s = std::min(1.0, std::min((double)(workW - f.cx) / renderW, (double)(workH - f.cy) / renderH));
    if (s >= 0.999) {
        Log("window %ux%u fits the screen, no scaling", renderW, renderH);
        return;
    }
    int cw = (int)(renderW * s + 0.5), ch = (int)(renderH * s + 0.5);
    // arm the translation first so every message caused by the resize already sees the full size
    g_scale = (double)cw / renderW;
    g_realOuter = {cw + f.cx, ch + f.cy};
    g_applying = true;
    o_SetWindowPos(hwnd, nullptr, mi.rcWork.left + (workW - cw - f.cx) / 2, mi.rcWork.top, cw + f.cx, ch + f.cy,
                   SWP_NOZORDER | SWP_NOACTIVATE);
    g_applying = false;
    RECT wr, cr;
    GetWindowRect(hwnd, &wr);
    o_GetClientRect(hwnd, &cr);
    if (cr.right > 0) g_scale = (double)cr.right / renderW;  // use what Windows actually gave us
    Log("window shrunk to client %ldx%ld at %ld,%ld (render stays %ux%u, scale %.3f)", cr.right, cr.bottom,
        wr.left, wr.top, renderW, renderH, g_scale);
}

void VirtualSize(HWND hwnd, UINT& w, UINT& h)
{
    if (Active(hwnd)) {
        w = g_vw;
        h = g_vh;
    } else {
        w = h = 0;
    }
}

bool CursorInBackbuffer(UINT bbW, UINT bbH, float& x, float& y)
{
    if (!g_gameHwnd) return false;
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return false;
    POINT p = ci.ptScreenPos;
    if (o_ScreenToClient)
        o_ScreenToClient(g_gameHwnd, &p);  // real client pixels
    else
        ScreenToClient(g_gameHwnd, &p);
    RECT cr;
    if (o_GetClientRect)
        o_GetClientRect(g_gameHwnd, &cr);
    else
        GetClientRect(g_gameHwnd, &cr);
    if (cr.right <= 0 || cr.bottom <= 0) return false;
    if (p.x < 0 || p.y < 0 || p.x >= cr.right || p.y >= cr.bottom) return false;
    x = (float)p.x * bbW / cr.right;
    y = (float)p.y * bbH / cr.bottom;
    return true;
}

unsigned GameCursorWarps() { return g_gameWarps; }

bool PointerUsable(bool cursor)
{
    HWND h = g_gameHwnd;
    if (!h || GetForegroundWindow() != h || IsIconic(h)) return false;
    if (!cursor) return true;
    CURSORINFO ci{sizeof(ci)};
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor;
}

bool PointerMove(float fx, float fy, POINT& screen)
{
    HWND h = g_gameHwnd;
    if (!h) return false;
    RECT cr;
    if (!(o_GetClientRect ? o_GetClientRect(h, &cr) : GetClientRect(h, &cr)) || cr.right <= 0 || cr.bottom <= 0)
        return false;
    // real client pixels (the window procedure scales the mouse messages to the render size)
    POINT p = {std::clamp((LONG)(fx * cr.right), 0L, cr.right - 1), std::clamp((LONG)(fy * cr.bottom), 0L, cr.bottom - 1)};
    if (!(o_ClientToScreen ? o_ClientToScreen(h, &p) : ClientToScreen(h, &p))) return false;
    screen = p;
    return (o_SetCursorPos ? o_SetCursorPos(p.x, p.y) : SetCursorPos(p.x, p.y)) != FALSE;
}

bool PointerButton(int button, bool down)
{
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = button == 1 ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                                : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
    return SendInput(1, &in, sizeof(INPUT)) == 1;
}

void PointerKey(WORD scanCode)
{
    INPUT in[2] = {};
    for (INPUT& i : in) {
        i.type = INPUT_KEYBOARD;
        i.ki.wScan = scanCode;
        i.ki.dwFlags = KEYEVENTF_SCANCODE;
    }
    in[1].ki.dwFlags |= KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

void UpdateMouseClip(bool active)
{
    // clipMouse can be turned off while the game runs (settings screen), and VR switched off (flat
    // screen play): let go of our clip then. Read without a lock: one aligned bool, set on the main
    // thread. Only our own clip is released, never the game's (mouse look: g_gameClip, which replaced ours).
    if (!g_config.clipMouse || !active) {
        if (g_weClipped && !g_gameClip) ClipCursor(nullptr);
        g_weClipped = false;
        return;
    }
    if (!g_gameHwnd) return;
    bool focused = GetForegroundWindow() == g_gameHwnd && !IsIconic(g_gameHwnd);
    if (!focused) {
        if (g_weClipped) ClipCursor(nullptr);
        g_weClipped = false;
        return;
    }
    if (g_gameClip) {
        g_weClipped = false;  // the game's own clip (mouse look) wins
        return;
    }
    // keep the cursor inside the real client area of the game window
    RECT cr;
    if (o_GetClientRect)
        o_GetClientRect(g_gameHwnd, &cr);
    else
        GetClientRect(g_gameHwnd, &cr);
    POINT a = {0, 0}, b = {cr.right, cr.bottom};
    ::ClientToScreen(g_gameHwnd, &a);
    ::ClientToScreen(g_gameHwnd, &b);
    RECT want = {a.x, a.y, b.x, b.y};
    RECT cur;
    GetClipCursor(&cur);
    if (!g_weClipped || memcmp(&cur, &want, sizeof(RECT)) != 0) {
        ClipCursor(&want);
        g_weClipped = true;
    }
}
