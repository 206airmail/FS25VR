#include "window.h"
#include "config.h"
#include "log.h"
#include "hooks.h"
#include <windowsx.h>
#include <algorithm>
#include <atomic>
#include <cwctype>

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

// Display states (#10 follow-up). The engine follows its window's size only in its windowed mode
// (SDL_WINDOWEVENT_RESIZED -> ResizeBuffers, D3D12RenderWindow rva 0x2402B0; EngineApplication::render
// reads the render size and the 3D aspect from the window every frame), so the bridge makes it create
// its window windowed whatever the player's fullscreenMode (ForceWindowedStart) and gives the window
// each state itself: VR = a window at the headset's size (SetVrSize; shrunk into the work area with
// the fit translation when larger); flat = the player's display settings (game.xml: their resolution;
// full screen / borderless: borderless on the monitor) or flatDisplay's choice. Applied on the window's
// own thread (a posted message), where SDL's messages run; the engine then resizes its swap chain.
struct PlayerDisplay {
    int  mode = -1;  // game.xml fullscreenMode: 0 windowed, 1 windowed_fullscreen, 2 exclusive; -1 not read
    UINT w = 0, h = 0;
};
PlayerDisplay          g_player;               // read once, at the first swap chain
UINT                   g_uiW = 0, g_uiH = 0;   // the first swap chain's size: what the UI is laid out for
HWND                   g_baseHwnd = nullptr;   // the window whose created style is known
LONG                   g_baseStyle = 0, g_baseEx = 0;  // its style as the engine made it
bool                   g_baseWindowed = false; // that style is a window (the engine is in its windowed mode)
std::atomic<UINT>      g_engW{0}, g_engH{0};   // the swap chain's size, as the engine last made it
UINT                   g_flatMsg = 0;          // registered message: wParam 1 VR, 0 flat
// the window whose state the bridge sets (null: none yet): no re-fit by FitWindow, and the engine's
// own SetWindowPos calls keep it as it is
std::atomic<HWND>      g_managed{nullptr};
bool                   g_applyPending = false; // a state deferred while minimised (window thread)
std::atomic<int>       g_want{-1};             // last state requested (any thread): 1 VR, 0 flat, -1 none
std::atomic<uint64_t>  g_vrSize{0};            // the headset's window size, w << 32 | h (0: not known yet)
int                    g_applied = -1;         // window thread: the state applied, and its client size
UINT                   g_appliedW = 0, g_appliedH = 0;
bool                   g_sizing = false;       // our own resize is in progress (window thread)
SIZE                   g_applyOuter = {0, 0};  // its outer size (WM_GETMINMAXINFO lets it through)
// VR: the size the engine must come to; the session waits for it (FlatDisplayBusy)
std::atomic<UINT>      g_restoreW{0}, g_restoreH{0};
std::atomic<ULONGLONG> g_restoreUntil{0};      // GetTickCount64 deadline, 0 = nothing pending

bool IsManaged(HWND h) { return h && h == g_managed.load(); }
bool Active(HWND h) { return h && h == g_hwnd && g_scale < 0.999; }

void ApplyState(HWND hwnd, int state);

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
        ApplyState(hwnd, (int)wp);
        return 0;
    }
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED && g_applyPending && g_flatMsg) {
        g_applyPending = false;  // one post (ApplyState sets it again if still minimised)
        const int want = g_want.load();
        if (want >= 0) PostMessageW(hwnd, g_flatMsg, (WPARAM)want, 0);  // the deferred state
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
    if (!g_hwnd || g_scale >= 0.999 || !mi) return;  // (no translation: the real monitor)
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
    if (IsManaged(h) && !(flags & SWP_NOSIZE && flags & SWP_NOMOVE)) {
        // the bridge sets this window's state (VR or flat): the engine sizing or centring it for the
        // size it believes in would undo it. (Only the engine's calls come here, through its imports:
        // our own resizes do not. Needs fitWindow=1, which installs this hook.)
        Log("engine SetWindowPos -> %d,%d %dx%d flags 0x%x: the window is kept as the bridge set it", x, y, cx, cy, flags);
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

// The player's display settings from <profile>game.xml (game.graphic.display: width, height,
// fullscreenMode), read only. The engine reads the same file; the bridge never writes it.
void ReadPlayerDisplay()
{
    // (read again at each flat state: a resolution saved in the game's menu meanwhile is followed)
    const PlayerDisplay before = g_player;
    g_player = PlayerDisplay{};
    const std::wstring& dir = ProfileFolder();
    if (dir.empty()) {
        Log("display: no profile folder; the game's display settings are not known (flat: as the game started)");
        return;
    }
    const std::wstring path = dir + L"game.xml";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        Log("display: game.xml could not be read (%lu); the game's display settings are not known", GetLastError());
        return;
    }
    std::string text;
    char buf[4096];
    DWORD got = 0;
    while (text.size() < (1u << 20) && ReadFile(f, buf, sizeof(buf), &got, nullptr) && got) text.append(buf, got);
    CloseHandle(f);
    // the first <display> element (game.xml: <game><graphic><display>)
    const size_t a = text.find("<display>"), b = a == std::string::npos ? a : text.find("</display>", a);
    if (b == std::string::npos) {
        Log("display: game.xml has no display settings");
        return;
    }
    const std::string block = text.substr(a, b - a);
    auto value = [&](const char* tag) {
        const std::string open = std::string("<") + tag + ">", close = std::string("</") + tag + ">";
        const size_t i = block.find(open);
        if (i == std::string::npos) return std::string();
        const size_t j = block.find(close, i);
        return j == std::string::npos ? std::string() : block.substr(i + open.size(), j - i - open.size());
    };
    const std::string mode = value("fullscreenMode");
    g_player.w = (UINT)strtoul(value("width").c_str(), nullptr, 10);
    g_player.h = (UINT)strtoul(value("height").c_str(), nullptr, 10);
    // as the engine reads it (rva 0x9FCF0): anything else is windowed
    g_player.mode = (_stricmp(mode.c_str(), "exclusive_fullscreen") == 0 || _stricmp(mode.c_str(), "fullscreen") == 0) ? 2
                    : _stricmp(mode.c_str(), "windowed_fullscreen") == 0                                              ? 1
                                                                                                                      : 0;
    if (g_player.mode != before.mode || g_player.w != before.w || g_player.h != before.h)
        Log("display: the game's settings (game.xml): %ux%u, fullscreenMode '%s' (%s)", g_player.w, g_player.h,
            mode.c_str(), g_player.mode == 2 ? "full screen" : g_player.mode == 1 ? "borderless" : "windowed");
}

// The flat state's window: 0 = a window at the game's resolution, 1 = borderless full screen,
// 2 = a window filling the work area.
int FlatKind()
{
    if (g_config.flatDisplay == 1) return 1;
    if (g_config.flatDisplay == 2) return 2;
    return g_player.mode > 0 ? 1 : 0;  // the game's own settings (not read: a window, as it started)
}

// Window thread (posted by FlatDisplay / SetVrSize): gives the window the state (1 VR, 0 flat). A
// failure leaves the window as it is (the game stays playable) and is logged.
void ApplyState(HWND hwnd, int state)
{
    auto noWait = [] { g_restoreUntil = 0; };
    if (!g_hooksInstalled || !g_config.fitWindow) {
        static bool logged = false;
        if (!logged) logged = true, Log("display: the window states need fitWindow=1 (and its hooks); the window is left as the game made it");
        return noWait();
    }
    if (hwnd != g_baseHwnd || !g_baseWindowed) {
        static bool loggedOther = false, loggedFull = false;
        bool& logged = hwnd != g_baseHwnd ? loggedOther : loggedFull;
        if (!logged) {
            logged = true;
            Log(hwnd != g_baseHwnd ? "display: the game window is not the one its swap chain was made for; left as it is"
                                   : "display: the game runs in its own full screen mode (it could not be started windowed, see "
                                     "\"display: windowed start\"); the window is left as it is: set the game to windowed for "
                                     "the bridge to size it");
        }
        return noWait();
    }
    if (IsIconic(hwnd)) {
        // applied once the window is no longer minimised (WndProc, WM_SIZE); VR waits for it
        if (!g_applyPending) Log("display: the game window is minimised; its %s state follows when it is not", state ? "VR" : "flat");
        g_applyPending = true;
        if (state == 1) g_restoreUntil = ~0ull;
        return;
    }
    g_applyPending = false;
    if (state == 0) g_restoreUntil = 0;  // (a VR size still waited for is moot now)
    const uint64_t vs = g_vrSize.load();
    UINT wantW = 0, wantH = 0;  // the client size the engine is given
    int kind;                   // 0 a window of wantW x wantH, 1 borderless on the monitor, 2 the work area
    if (state == 1 && vs) {
        kind = 0;
        wantW = (UINT)(vs >> 32);
        wantH = (UINT)vs;
    } else {
        if (state == 1) {
            // (TryInit publishes the size before each session: no headset answers yet; the wait, if
            // any, belongs to that size's own request and is left alone)
            static bool logged = false;
            if (!logged) logged = true, Log("display: VR wanted, the headset's size is not known yet; the game's display settings meanwhile");
        }
        ReadPlayerDisplay();
        kind = FlatKind();
        wantW = g_player.w ? g_player.w : g_uiW;
        wantH = g_player.h ? g_player.h : g_uiH;
    }
    const int applied = state == 1 && vs ? 1 : 0;  // the VR state (else the flat one)
    MONITORINFO mi{sizeof(mi)};
    if (!o_GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        Log("display: no monitor information (%lu); the window is left as it is", GetLastError());
        return noWait();
    }
    // only the frame bits change (from the window as the engine made it); visibility, minimised,
    // maximised and the rest stay as they are now
    constexpr LONG kFrame = WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_POPUP | WS_BORDER | WS_DLGFRAME;
    constexpr LONG kEdge = WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE;
    LONG style = (GetWindowLongW(hwnd, GWL_STYLE) & ~kFrame) | (g_baseStyle & kFrame);
    LONG ex = (GetWindowLongW(hwnd, GWL_EXSTYLE) & ~kEdge) | (g_baseEx & kEdge);
    if (!applied && kind == 0 && g_config.flatDisplay == 0) {
        // the game's own windowed resolution larger than the work area (with its frame), e.g. an old
        // VR size saved to game.xml: borderless on the monitor instead of a shrunk window
        RECT f0 = {0, 0, 0, 0};
        AdjustWindowRectEx(&f0, (DWORD)style, FALSE, (DWORD)ex);
        if ((LONG)wantW + (f0.right - f0.left) > mi.rcWork.right - mi.rcWork.left ||
            (LONG)wantH + (f0.bottom - f0.top) > mi.rcWork.bottom - mi.rcWork.top) {
            static UINT loggedW = 0, loggedH = 0;
            if (loggedW != wantW || loggedH != wantH)
                loggedW = wantW, loggedH = wantH,
                Log("display: the game's windowed resolution %ux%u does not fit the screen's work area: borderless full "
                    "screen instead", wantW, wantH);
            kind = 1;
        }
    }
    if (kind == 1) {
        style = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) | WS_POPUP;
        ex &= ~kEdge;
    }
    RECT fr = {0, 0, 0, 0};  // the frame around the client area in that style
    AdjustWindowRectEx(&fr, (DWORD)style, FALSE, (DWORD)ex);
    const SIZE frame = {fr.right - fr.left, fr.bottom - fr.top};
    const int workW = mi.rcWork.right - mi.rcWork.left, workH = mi.rcWork.bottom - mi.rcWork.top;
    RECT target;
    double scale = 1.0;
    if (kind == 1) {
        target = mi.rcMonitor;
        wantW = (UINT)(target.right - target.left);
        wantH = (UINT)(target.bottom - target.top);
    } else if (kind == 2) {
        target = mi.rcWork;
        wantW = (UINT)std::max(1L, (LONG)workW - frame.cx);
        wantH = (UINT)std::max(1L, (LONG)workH - frame.cy);
    } else {
        if (!wantW || !wantH) {
            Log("display: no size to give the window; left as it is");
            return noWait();
        }
        // larger than the work area: the real window is shrunk, the engine still sees wantW x wantH
        scale = std::min(1.0, std::min((double)(workW - frame.cx) / wantW, (double)(workH - frame.cy) / wantH));
        if (scale >= 0.999) scale = 1.0;
        const int cw = (int)(wantW * scale + 0.5), ch = (int)(wantH * scale + 0.5);
        const int ow = cw + frame.cx, oh = ch + frame.cy;
        const int x = mi.rcWork.left + std::max(0, (workW - ow) / 2);
        const int y = applied ? mi.rcWork.top : mi.rcWork.top + std::max(0, (workH - oh) / 2);
        target = {x, y, x + ow, y + oh};
    }
    RECT cur{};
    GetWindowRect(hwnd, &cur);
    if (applied == g_applied && wantW == g_appliedW && wantH == g_appliedH && IsManaged(hwnd) &&
        GetWindowLongW(hwnd, GWL_STYLE) == style && EqualRect(&cur, &target)) {
        // (the same state again, e.g. the VR request and the size published at one Present)
        if (applied) {
            g_restoreW = wantW;  // (Post cleared them: FitWindow ends the wait when the engine gets there)
            g_restoreH = wantH;
            if (g_engW == wantW && g_engH == wantH) g_restoreUntil = 0;
        }
        return;
    }
    if (IsZoomed(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    // the translation first: every message the resize causes already sees the new size
    g_hwnd = hwnd;
    g_vw = wantW;
    g_vh = wantH;
    g_frame = frame;
    g_realOuter = {target.right - target.left, target.bottom - target.top};
    g_scale = scale < 1.0 ? (double)(target.right - target.left - frame.cx) / wantW : 1.0;
    g_managed = hwnd;
    const LONG oldStyle = GetWindowLongW(hwnd, GWL_STYLE), oldEx = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (style != oldStyle) SetWindowLongW(hwnd, GWL_STYLE, style);
    if (ex != oldEx) SetWindowLongW(hwnd, GWL_EXSTYLE, ex);
    if (!ResizeTo(hwnd, target)) {
        const DWORD err = GetLastError();
        SetWindowLongW(hwnd, GWL_STYLE, oldStyle);
        SetWindowLongW(hwnd, GWL_EXSTYLE, oldEx);
        g_applied = -1;
        Log("display: resizing the window failed (%lu); it is left as it was", err);
        return noWait();
    }
    RECT cr{};
    o_GetClientRect(hwnd, &cr);  // (real)
    if (g_scale < 0.999) {
        if (cr.right > 0) g_scale = (double)cr.right / wantW;  // what Windows actually gave
        g_frame = FrameSize(hwnd);
        GetWindowRect(hwnd, &cur);
        g_realOuter = {cur.right - cur.left, cur.bottom - cur.top};
    } else if (cr.right > 0 && cr.bottom > 0 && ((UINT)cr.right != wantW || (UINT)cr.bottom != wantH)) {
        // (the frame came out other than estimated: the engine follows the real client size)
        wantW = (UINT)cr.right;
        wantH = (UINT)cr.bottom;
        g_vw = wantW;
        g_vh = wantH;
    }
    g_applied = applied;
    g_appliedW = wantW;
    g_appliedH = wantH;
    if (applied) {
        g_restoreW = wantW;
        g_restoreH = wantH;
        g_restoreUntil = (g_engW == wantW && g_engH == wantH) ? 0 : GetTickCount64() + 3000;
    }
    const char* what = applied     ? "VR: a window at the headset's size"
                       : kind == 1 ? "flat: borderless full screen"
                       : kind == 2 ? "flat: a window filling the work area"
                                   : "flat: a window at the game's resolution";
    Log("display: %s, game size %ux%u, window client %ldx%ld at %ld,%ld%s", what, wantW, wantH, cr.right, cr.bottom,
        target.left, target.top, g_scale < 0.999 ? " (shrunk to fit, rendering at the game size)" : "");
    if (!applied && kind == 1 && g_player.w && (g_player.w != wantW || g_player.h != wantH))
        Log("display: (the game's resolution %ux%u differs from the monitor's: borderless renders at the monitor's)",
            g_player.w, g_player.h);
}

bool Post(int state)
{
    HWND h = g_gameHwnd;
    if (!h || !g_flatMsg) return false;
    EnsureSubclass(h);
    if (g_procHwnd != h) return false;
    if (state == 1 && !g_restoreUntil && g_vrSize.load()) {
        g_restoreW = 0;  // published by ApplyState once the window has the VR size
        g_restoreH = 0;
        g_restoreUntil = GetTickCount64() + 3000;
    }
    if (PostMessageW(h, g_flatMsg, (WPARAM)state, 0)) return true;
    if (state == 1) g_restoreUntil = 0;
    return false;
}

// The engine is made to create its window in windowed mode: in the window creation (rva 0x9FCF0) the
// fullscreenMode string from the config (game.graphic.display.fullscreenMode) picks the mode, and
// 'cmovne rbx, rax' takes it over the default "" (windowed). That one instruction becomes a 4-byte
// NOP, so this read alone gets "" while the config, the settings menu and game.xml keep the player's
// value. Steam's DRM wrapper decrypts the code only once the game runs (after DllMain), and the
// window is made seconds later: a thread waits for the code and patches it before the window exists.
std::atomic<bool> g_windowSeen{false};  // the first swap chain exists (too late to patch)
std::atomic<bool> g_windowPatched{false};

// Readable committed memory (the DRM wrapper changes the protection while it decrypts).
bool Readable(const MEMORY_BASIC_INFORMATION& mbi)
{
    constexpr DWORD kRead = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return mbi.State == MEM_COMMIT && (mbi.Protect & kRead) && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

// The instruction to patch: 'count' gets how many places match (only exactly one is patched).
BYTE* FindWindowModeRead(int& count)
{
    count = 0;
    auto base = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    BYTE* text = nullptr;
    size_t size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
        if (memcmp(sec->Name, ".text", 6) == 0) text = base + sec->VirtualAddress, size = sec->Misc.VirtualSize;
    // mov rax,[rcx]; xor r8d,r8d; lea rdx,[key]; call [rax+8]; lea rbx,[""]; test rax,rax;
    // cmovne rbx,rax; lea rdx,["exclusive_fullscreen"]; mov rcx,rbx; call _stricmp
    static const int pat[] = {0x48, 0x8B, 0x01, 0x45, 0x33, 0xC0, 0x48, 0x8D, 0x15, -1, -1, -1, -1, 0xFF, 0x50, 0x08,
                              0x48, 0x8D, 0x1D, -1, -1, -1, -1, 0x48, 0x85, 0xC0, 0x48, 0x0F, 0x45, 0xD8, 0x48, 0x8D,
                              0x15, -1, -1, -1, -1, 0x48, 0x8B, 0xCB, 0xE8};
    constexpr size_t n = sizeof(pat) / sizeof(pat[0]);
    if (!text || size < n) return nullptr;
    auto str = [&](BYTE* insnEnd, const char* want) {
        BYTE* t = insnEnd + *(int32_t*)(insnEnd - 4);
        const size_t len = strlen(want) + 1;
        MEMORY_BASIC_INFORMATION mbi;
        if (t < base || t + len > base + nt->OptionalHeader.SizeOfImage || !VirtualQuery(t, &mbi, sizeof(mbi)) ||
            !Readable(mbi) || (BYTE*)mbi.BaseAddress + mbi.RegionSize < t + len)
            return false;
        return memcmp(t, want, len) == 0;
    };
    BYTE* found = nullptr;
    // only the readable parts of .text (each run of adjacent readable regions as one)
    BYTE* const end = text + size;
    for (BYTE* run = text; run < end;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(run, &mbi, sizeof(mbi))) break;
        BYTE* next = std::min(end, (BYTE*)mbi.BaseAddress + mbi.RegionSize);
        if (!Readable(mbi)) {
            run = next;
            continue;
        }
        BYTE* runEnd = next;
        while (runEnd < end && VirtualQuery(runEnd, &mbi, sizeof(mbi)) && Readable(mbi))
            runEnd = std::min(end, (BYTE*)mbi.BaseAddress + mbi.RegionSize);
        if ((size_t)(runEnd - run) >= n) {
            BYTE* const last = runEnd - n;  // the last start the whole pattern fits after
            for (BYTE* p = run; p <= last; p++) {
                p = (BYTE*)memchr(p, 0x48, (size_t)(last - p) + 1);
                if (!p) break;
                size_t i = 0;
                while (i < n && (pat[i] < 0 || p[i] == pat[i])) i++;
                if (i == n && str(p + 13, "game.graphic.display.fullscreenMode") && str(p + 23, "") &&
                    str(p + 37, "exclusive_fullscreen"))
                    count++, found = p + 26;
            }
        }
        run = runEnd;
    }
    return count == 1 ? found : nullptr;
}

// FindWindowModeRead with a fault guard (a page the wrapper makes inaccessible between the query
// and the read): nothing found this time.
BYTE* FindWindowModeReadGuarded(int& count)
{
    __try {
        return FindWindowModeRead(count);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        count = 0;
        return nullptr;
    }
}

DWORD WINAPI WindowedPatchThread(void*)
{
    const ULONGLONG start = GetTickCount64();
    DWORD foundProtect = 0;  // the found code's page protection while not yet execute/read
    int writableSeen = 0;    // polls in a row the one match stood on a writable code page
    while (GetTickCount64() - start < 120000) {
        if (g_windowSeen) {
            Log("display: windowed start: the game window was made before its code was found; the game's own mode is used");
            return 0;
        }
        // (without the real factory's hooks no swap chain reaches FitWindow, and the forced window
        // would never get a state: the player's own mode is better then)
        const int hooked = RealFactoryHooked();
        if (hooked < 0) {
            Log("display: windowed start: the dxgi factory hooks failed; the game's own mode is used");
            return 0;
        }
        int count = 0;
        BYTE* at = hooked ? FindWindowModeReadGuarded(count) : nullptr;
        if (count > 1) {
            Log("display: windowed start: the window creation code matched %d places (another game version?); the game's "
                "own mode is used", count);
            return 0;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        // patched once the wrapper is done with the page (back to execute/read), so its own
        // protection change cannot race ours; a wrapper that leaves it writable: once the one match
        // has stood there for 3 polls (its own protection then restored as it was)
        const bool queried = at && VirtualQuery(at, &mbi, sizeof(mbi)) && (BYTE*)mbi.BaseAddress + mbi.RegionSize >= at + 4;
        const bool writable = queried && (mbi.Protect == PAGE_EXECUTE_READWRITE || mbi.Protect == PAGE_EXECUTE_WRITECOPY);
        writableSeen = writable ? writableSeen + 1 : 0;
        if (queried && (mbi.Protect == PAGE_EXECUTE_READ || writableSeen >= 3)) {
            static const BYTE nop4[4] = {0x0F, 0x1F, 0x40, 0x00};
            DWORD old;
            if (g_windowSeen || !VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old)) {
                Log("display: windowed start: could not patch (%lu); the game's own mode is used", GetLastError());
                return 0;
            }
            memcpy(at, nop4, 4);
            const bool restored = VirtualProtect(at, 4, writable ? old : PAGE_EXECUTE_READ, &old) != FALSE;
            FlushInstructionCache(GetCurrentProcess(), at, 4);
            g_windowPatched = true;
            Log("display: windowed start: the game makes its window windowed (its fullscreenMode read at +%llx ignored "
                "there; the game's settings are kept), after %llu ms%s",
                (unsigned long long)(at - (BYTE*)GetModuleHandleW(nullptr)), GetTickCount64() - start,
                restored ? "" : " (its page protection could not be restored)");
            return 0;
        }
        if (at) foundProtect = mbi.Protect;
        Sleep(100);
    }
    if (foundProtect)
        Log("display: windowed start: the window creation code stayed at page protection 0x%lx (not execute/read); "
            "the game's own mode is used", foundProtect);
    else
        Log(RealFactoryHooked() == 1 ? "display: windowed start: the window creation code was not found (another game "
                                       "version?); the game's own mode is used"
                                     : "display: windowed start: the dxgi factory was not hooked within 120 s; the "
                                       "game's own mode is used");
    return 0;
}

} // namespace

void ForceWindowedStart()
{
    {
        // a dedicated server (-server / -serverWithGui) keeps its own window
        std::wstring cmd = L" ";
        cmd += GetCommandLineW();
        cmd += L" ";
        for (wchar_t& c : cmd) c = (wchar_t)towlower(c);
        if (cmd.find(L" -server ") != std::wstring::npos || cmd.find(L" -serverwithgui ") != std::wstring::npos) {
            Log("display: dedicated server (command line): the game keeps its own display mode");
            return;
        }
    }
    if (!g_config.fitWindow || !g_hooksInstalled) {
        // (without the fit hooks no state could be applied: the player's own mode is better then)
        Log(g_config.fitWindow ? "display: the window fit hooks are not installed: the game keeps its own display mode"
                               : "display: fitWindow=0: the game keeps its own display mode (no VR / flat window sizing)");
        return;
    }
    HANDLE t = CreateThread(nullptr, 0, WindowedPatchThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else Log("display: windowed start: no thread (%lu); the game's own mode is used", GetLastError());
}

void FlatDisplay(bool flat)
{
    if (!g_flatMsg) g_flatMsg = RegisterWindowMessageW(L"FS25VR.FlatWindow");
    const int want = flat ? 0 : 1;
    const int was = g_want.exchange(want);
    if (was == want) return;  // (the same state again: nothing to change)
    if (!Post(want)) {
        static int logs = 0;
        if (logs < 5) logs++, Log("display: the game window could not be reached yet; tried again at the next frame");
        g_want = was;  // (called every frame: ApplyVrMode)
    }
}

void SetVrSize(UINT w, UINT h)
{
    if (!w || !h) return;
    const uint64_t v = (uint64_t)w << 32 | h;
    if (g_vrSize.exchange(v) == v) return;
    Log("display: the headset's size for the game window: %ux%u", w, h);
    int vr = 1;
    if (g_want == 1 && !Post(1) && g_want.compare_exchange_strong(vr, -1))
        Log("display: the game window could not be reached; the VR size is tried again at the next frame");  // (FlatDisplay)
}

bool UiSize(UINT& w, UINT& h)
{
    w = g_uiW;
    h = g_uiH;
    return w && h;
}

bool FlatDisplayBusy()
{
    const ULONGLONG until = g_restoreUntil;
    if (!until) return false;
    const HWND mh = g_managed.load();
    if (mh && (!IsWindow(mh) || (g_gameHwnd && g_gameHwnd != mh))) {
        // a deferred state whose window is gone or replaced: nothing will apply it
        g_restoreUntil = 0;
        Log("display: the game window is gone or replaced; VR starts without its size");
        return false;
    }
    if (GetTickCount64() < until) return true;
    g_restoreUntil = 0;
    Log("display: the game did not come to %ux%u within 3 s; VR starts anyway", g_restoreW.load(), g_restoreH.load());
    return false;
}

void FitWindow(HWND hwnd, UINT renderW, UINT renderH)
{
    if (hwnd) g_gameHwnd = hwnd;
    g_windowSeen = true;  // (the windowed start patch is too late from here on)
    if (hwnd && !g_baseHwnd && renderW && renderH) {
        // the window as the engine made it: its style (windowed with the windowed start), and the
        // size the UI is laid out for (main.lua: getScreenModeInfo, the config's resolution)
        g_baseHwnd = hwnd;
        g_baseStyle = GetWindowLongW(hwnd, GWL_STYLE);
        g_baseEx = GetWindowLongW(hwnd, GWL_EXSTYLE);
        g_baseWindowed = Windowed(g_baseStyle);
        g_uiW = renderW;
        g_uiH = renderH;
        Log("display: the game made its window %s at %ux%u (the menus and HUD are laid out for this shape)",
            g_baseWindowed ? "windowed" : "full screen / borderless", renderW, renderH);
        if (g_windowPatched && !g_baseWindowed)
            Log("display: windowed start: the patch came too late for this window; the game's own mode is used");
        ReadPlayerDisplay();
    }
    if (renderW && renderH) g_engW = renderW, g_engH = renderH;
    if (g_restoreUntil && g_restoreW && renderW == g_restoreW && renderH == g_restoreH) {
        g_restoreUntil = 0;  // (any other size: the timeout, FlatDisplayBusy)
        Log("display: the game renders at %ux%u", renderW, renderH);
    }
    if (IsManaged(hwnd)) return;  // the bridge set the state: the engine follows the window, nothing to fit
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
