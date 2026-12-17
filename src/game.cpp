#include "game.h"
#include "config.h"
#include "display.h"
#include "upscaler.h"
#include "hooks.h"
#include "log.h"
#include "xr.h"

#include <windows.h>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------------------------------------
// Luau (GIANTS Engine 10 embeds Luau). Layout verified against the engine's own lua_pushnumber:
//   lua_State: +0x08 top, +0x10 base; TValue is 16 bytes, type tag at +0x0C.
struct lua_State;
using lua_CFunction = int (*)(lua_State*);
using PFN_pushcclosurek = void (*)(lua_State*, lua_CFunction, const char*, int, void*);
using PFN_setfield = void (*)(lua_State*, int, const char*);
using PFN_createtable = void (*)(lua_State*, int, int);
using PFN_pushstring = void (*)(lua_State*, const char*);

constexpr int LUA_TNIL = 0, LUA_TBOOLEAN = 1, LUA_TNUMBER = 3;

PFN_pushcclosurek lua_pushcclosurek = nullptr;
PFN_setfield      lua_setfield = nullptr;
PFN_createtable   lua_createtable = nullptr;
PFN_pushstring    lua_pushstring = nullptr;

struct TValue {
    union { double n; int b; void* p; } value;
    int extra;
    int tt;
};

TValue*& Top(lua_State* L) { return *(TValue**)((char*)L + 0x08); }
TValue*  Base(lua_State* L) { return *(TValue**)((char*)L + 0x10); }
int      GetTop(lua_State* L) { return (int)(Top(L) - Base(L)); }

void PushNumber(lua_State* L, double n)
{
    TValue* t = Top(L);
    t->value.n = n;
    t->extra = 0;
    t->tt = LUA_TNUMBER;
    Top(L) = t + 1;
}

void PushBool(lua_State* L, bool b)
{
    TValue* t = Top(L);
    t->value.p = nullptr;
    t->value.b = b ? 1 : 0;
    t->extra = 0;
    t->tt = LUA_TBOOLEAN;
    Top(L) = t + 1;
}

bool ArgBool(lua_State* L, int idx)
{
    if (idx > GetTop(L)) return false;
    const TValue& v = Base(L)[idx - 1];
    if (v.tt == LUA_TNIL) return false;
    if (v.tt == LUA_TBOOLEAN) return v.value.b != 0;
    return true;
}

bool ArgNumber(lua_State* L, int idx, double& out)
{
    if (idx > GetTop(L)) return false;
    const TValue& v = Base(L)[idx - 1];
    if (v.tt != LUA_TNUMBER) return false;
    out = v.value.n;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Lua-visible VR API

// vr.getView() -> ok, eye, px, py, pz, qx, qy, qz, qw, fovY, offX, offY, frame, second
int L_getView(lua_State* L)
{
    EyeView v;
    if (!vr::GetView(v)) {
        PushBool(L, false);
        return 1;
    }
    PushBool(L, true);
    PushNumber(L, v.eye);
    for (float f : v.pos) PushNumber(L, f);
    for (float f : v.quat) PushNumber(L, f);
    PushNumber(L, v.fovY);
    PushNumber(L, v.offX);
    PushNumber(L, v.offY);
    PushNumber(L, (double)v.frame);
    PushBool(L, v.second);
    return 14;
}

int L_isRunning(lua_State* L)
{
    PushBool(L, vr::IsRunning());
    return 1;
}

// vr.setVrEnabled(on) -> usable: VR on, or off for flat screen play (#10; applied at the next Present)
int L_setVrEnabled(lua_State* L)
{
    PushBool(L, vr::SetVrWanted(ArgBool(L, 1)));  // false: VR cannot run again in this run
    return 1;
}

int L_vrEnabled(lua_State* L)
{
    PushBool(L, vr::VrWanted());
    return 1;
}

int L_calibrating(lua_State* L)
{
    PushBool(L, vr::IsCalibrating());
    return 1;
}

int L_setSymmetric(lua_State* L)
{
    vr::SetSymmetricFrustum(ArgBool(L, 1));
    return 0;
}

int L_getSymmetric(lua_State* L)
{
    PushBool(L, g_config.symmetricFrustum);  // starts from symmetricFrustum in the ini
    return 1;
}

// vr.screenshot(): ok, message (the folder, or why not)
int L_screenshot(lua_State* L)
{
    std::string msg;
    const bool ok = vr::RequestScreenshot(msg);
    PushBool(L, ok);
    if (!lua_pushstring) return 1;
    lua_pushstring(L, msg.c_str());
    return 2;
}

int L_recenter(lua_State* L)
{
    vr::RequestRecenter(ArgBool(L, 1));  // true: the mod's start-up recentre (skipped with runtimeCentre)
    return 0;
}

// vr.setTurn(renderYaw, liveYaw, key [, context])
int L_setTurn(lua_State* L)
{
    double render, live, key, context = 3;
    if (ArgNumber(L, 1, render) && ArgNumber(L, 2, live) && ArgNumber(L, 3, key)) {
        ArgNumber(L, 4, context);
        vr::SetTurn(render, live, key, (int)context);
    }
    return 0;
}

// Experimental: the displayPlanes mode the engine is rendering with (0 = off, 2/3 = probe planes,
// 4 = headset, both eyes in one frame).
int L_displayPlanes(lua_State* L)
{
    PushNumber(L, DisplayPlanesActive());
    return 1;
}

// vr.dlssStereo(): DLSS/DLAA may stay on in two-plane mode (0 = no: block it, 1 = test with a shared
// DLSS history, 2 = each eye its own DLSS viewport). See upscaler.h.
int L_dlssStereo(lua_State* L)
{
    PushNumber(L, DlssStereoActive());
    return 1;
}

// vr.commitView(frame): the camera is placed for the view getView returned for 'frame'. In
// two-plane mode only a committed frame is rendered with both eyes (otherwise it is shown flat).
int L_commitView(lua_State* L)
{
    double frame;
    if (ArgNumber(L, 1, frame) && frame >= 0) vr::CommitView((uint64_t)frame);
    return 0;
}

// vr.setStereoBlocked(blocked): two-plane stereo cannot be used now (upscaler or frame generation
// on); getView then hands out alternating eyes. Returns whether two-plane stereo is in use.
int L_setStereoBlocked(lua_State* L)
{
    vr::SetStereoBlocked(ArgBool(L, 1));
    PushBool(L, vr::StereoPlanesWanted());
    return 1;
}

// vr.hudLayer(): the game HUD is shown on its own panel now (two-plane frames), not inside the eye
// images. Changes with the stereo mode (an upscaler blocks two-plane frames), so asked every frame.
int L_hudLayer(lua_State* L)
{
    PushBool(L, HudLayerAvailable() && vr::StereoPlanesWanted() && vr::HudCaptureAllowed());
    return 1;
}

// A part id argument: an integer >= 0
bool ArgPartId(lua_State* L, int idx, int& id)
{
    double v;
    if (!ArgNumber(L, idx, v) || !(v >= 0 && v < (double)vr::kMaxHudPartKeys) || v != (double)(int)v) return false;
    id = (int)v;
    return true;
}

// vr.hudPart(byte, byte, ...) -> id: the HUD part with this key (its bytes: the bridge cannot read a
// Lua string argument; string.byte(key, 1, -1)), registered on first use; nothing if no id is left
int L_hudPart(lua_State* L)
{
    std::string key;
    const int n = GetTop(L);
    for (int i = 1; i <= n && i <= 96; i++) {
        double b;
        if (!ArgNumber(L, i, b) || !(b >= 1 && b <= 255) || b != (double)(int)b) return 0;
        key += (char)(unsigned char)(int)b;
    }
    const int id = vr::HudPartId(key);
    if (id < 0) return 0;
    PushNumber(L, id);
    return 1;
}

// vr.setHudRect(part, x, y, w, h): where a HUD part (vr.hudPart, not 0) drew this frame, in screen
// coordinates (origin bottom left); called while it draws (vr::SetHudElementRect)
int L_setHudRect(lua_State* L)
{
    int id;
    double x, y, w, h;
    if (ArgPartId(L, 1, id) && ArgNumber(L, 2, x) && ArgNumber(L, 3, y) && ArgNumber(L, 4, w) && ArgNumber(L, 5, h))
        vr::SetHudElementRect(id, (float)x, (float)y, (float)w, (float)h);
    return 0;
}

// vr.hudPlacement(part) -> yaw, pitch (degrees right / up from its flat-HUD spot), scale; or nothing
int L_hudPlacement(lua_State* L)
{
    int id;
    float yaw, pitch, scale;
    if (!ArgPartId(L, 1, id) || !vr::HudPlacement(id, yaw, pitch, scale)) return 0;
    PushNumber(L, yaw);
    PushNumber(L, pitch);
    PushNumber(L, scale);
    return 3;
}

// vr.setHudPlacement(part, yaw, pitch[, scale]) -> ok: live, not saved; no scale: kept (vr.saveHudLayout)
int L_setHudPlacement(lua_State* L)
{
    int id;
    double yaw, pitch, scale = 1.0;
    float cy, cp, cs;
    bool args = ArgPartId(L, 1, id) && ArgNumber(L, 2, yaw) && ArgNumber(L, 3, pitch);
    if (args && GetTop(L) >= 4)
        args = ArgNumber(L, 4, scale);
    else if (args && vr::HudPlacement(id, cy, cp, cs))
        scale = cs;  // no scale given: the panel keeps its own
    PushBool(L, args && vr::SetHudPlacement(id, (float)yaw, (float)pitch, (float)scale));
    return 1;
}

// vr.saveHudLayout() -> ok: every part's placement to hudLayout.xml
int L_saveHudLayout(lua_State* L)
{
    PushBool(L, vr::SaveHudLayout());
    return 1;
}

// vr.resetHudLayout() -> ok: every part back to its flat-HUD spot, saved
int L_resetHudLayout(lua_State* L)
{
    PushBool(L, vr::ResetHudLayout());
    return 1;
}

// vr.hudSplit(): the HUD parts get their own panels (hudSplit, live)
int L_hudSplit(lua_State* L)
{
    PushBool(L, g_config.hudSplit);
    return 1;
}

int L_status(lua_State* L)
{
    if (lua_pushstring) {
        lua_pushstring(L, vr::Status());
        return 1;
    }
    return 0;
}

// vr.settingsPath() -> the settings.xml the bridge read at game start (UTF-8, forward slashes), or
// nothing if it has none (profile folder not found) or strings cannot be pushed.
int L_settingsPath(lua_State* L)
{
    const std::string& path = SettingsPath();
    if (!lua_pushstring || path.empty()) return 0;
    lua_pushstring(L, path.c_str());
    return 1;
}

// vr.startSettings() -> {key = value text} for every player key, the values the bridge started with
// (fs25vr.ini, then settings.xml), formatted as in settings.xml. Nothing if strings cannot be pushed.
// A table rather than getSetting(key): the bridge has no way to read a Lua string argument.
int L_startSettings(lua_State* L)
{
    if (!lua_pushstring) return 0;
    const auto& settings = StartSettings();
    lua_createtable(L, 0, (int)settings.size());
    for (const auto& [key, value] : settings) {
        lua_pushstring(L, value.c_str());
        lua_setfield(L, -2, key.c_str());
    }
    return 1;
}

// vr.settingIds() -> {key = id} for every player key (ids for applySetting, fixed for this run: the
// bridge cannot read a Lua string argument). vr.liveSettings() -> {key = true} for the player keys
// applySetting can change while the game runs; the others need a restart.
int L_settingIds(lua_State* L)
{
    lua_createtable(L, 0, SettingIdCount());
    for (int id = 0; id < SettingIdCount(); id++)
        if (const char* name = PlayerKeyName(id)) {
            PushNumber(L, id);
            lua_setfield(L, -2, name);
        }
    return 1;
}

int L_liveSettings(lua_State* L)
{
    lua_createtable(L, 0, SettingIdCount());
    for (int id = 0; id < SettingIdCount(); id++)
        if (PlayerKeyLive(id)) {
            PushBool(L, true);
            lua_setfield(L, -2, PlayerKeyName(id));
        }
    return 1;
}

// vr.applySetting(id, value) -> true if applied now (value: a number; bools 1/0, frameLock -1 =
// auto), false if the key needs a restart (or the id is unknown or not a whole number).
int L_applySetting(lua_State* L)
{
    double id, value;
    PushBool(L, ArgNumber(L, 1, id) && ArgNumber(L, 2, value) && id >= 0 && id < SettingIdCount() &&
                    id == (double)(int)id && ApplySetting((int)id, value));
    return 1;
}

// Replaces the engine's empty setStereoRendering binding.
// setStereoRendering(true) returns the VR API table; any other call is a no-op as before.
int Hook_setStereoRendering(lua_State* L)
{
    if (!ArgBool(L, 1)) return 0;
    static const struct { const char* name; lua_CFunction fn; } funcs[] = {
        {"getView", L_getView},
        {"isRunning", L_isRunning},
        {"setVrEnabled", L_setVrEnabled},
        {"vrEnabled", L_vrEnabled},
        {"recenter", L_recenter},
        {"screenshot", L_screenshot},
        {"calibrating", L_calibrating},
        {"setSymmetric", L_setSymmetric},
        {"getSymmetric", L_getSymmetric},
        {"setTurn", L_setTurn},
        {"status", L_status},
        {"displayPlanes", L_displayPlanes},
        {"dlssStereo", L_dlssStereo},
        {"commitView", L_commitView},
        {"setStereoBlocked", L_setStereoBlocked},
        {"hudLayer", L_hudLayer},
        {"hudPart", L_hudPart},
        {"setHudRect", L_setHudRect},
        {"hudPlacement", L_hudPlacement},
        {"setHudPlacement", L_setHudPlacement},
        {"saveHudLayout", L_saveHudLayout},
        {"resetHudLayout", L_resetHudLayout},
        {"hudSplit", L_hudSplit},
        {"settingsPath", L_settingsPath},
        {"startSettings", L_startSettings},
        {"settingIds", L_settingIds},
        {"liveSettings", L_liveSettings},
        {"applySetting", L_applySetting},
    };
    lua_createtable(L, 0, (int)std::size(funcs) + 1);
    for (auto& f : funcs) {
        lua_pushcclosurek(L, f.fn, f.name, 0, nullptr);
        lua_setfield(L, -2, f.name);
    }
    PushNumber(L, 1);  // API version
    lua_setfield(L, -2, "version");
    Log("Lua bridge handed to script (L=%p)", L);
    return 1;
}

int Hook_isHeadTrackingAvailable(lua_State* L)
{
    PushBool(L, vr::IsRunning());
    return 1;
}

// ---------------------------------------------------------------------------------------------
// Binary scanning

struct Section { BYTE* start; size_t size; bool code; };
std::vector<Section> g_sections;
Section g_text{};

bool g_drmWrapper = false;  // exe carries Steam's DRM wrapper (".bind" section)

bool FindSections()
{
    if (g_text.start) return true;
    auto base = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        Section s{base + sec->VirtualAddress, sec->Misc.VirtualSize,
                  (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0};
        g_sections.push_back(s);
        if (memcmp(sec->Name, ".text", 5) == 0) g_text = s;
        if (memcmp(sec->Name, ".bind", 5) == 0) g_drmWrapper = true;
    }
    return g_text.start != nullptr;
}

bool InText(const BYTE* p) { return p >= g_text.start && p < g_text.start + g_text.size; }

BYTE* FindString(const char* str)
{
    size_t n = strlen(str) + 1;  // include the terminator
    for (auto& s : g_sections) {
        if (s.code || s.size < n) continue;
        for (BYTE* p = s.start + 1; p + n <= s.start + s.size; p++)
            if (*p == (BYTE)str[0] && p[-1] == 0 && memcmp(p, str, n) == 0) return p;
    }
    return nullptr;
}

// "AB ?? CD" style pattern search in .text.
BYTE* FindPattern(const char* pattern)
{
    std::vector<int> bytes;
    for (const char* c = pattern; *c;) {
        if (*c == ' ') { c++; continue; }
        if (*c == '?') { bytes.push_back(-1); c += (c[1] == '?') ? 2 : 1; continue; }
        bytes.push_back((int)strtoul(c, nullptr, 16));
        c += 2;
    }
    size_t n = bytes.size();
    BYTE* found = nullptr;
    for (BYTE* p = g_text.start; p + n <= g_text.start + g_text.size; p++) {
        size_t i = 0;
        while (i < n && (bytes[i] < 0 || p[i] == bytes[i])) i++;
        if (i == n) {
            if (found) return nullptr;  // ambiguous
            found = p;
        }
    }
    return found;
}

BYTE* Rel32(BYTE* insn, int dispOffset, int insnLen)
{
    return insn + insnLen + *(int32_t*)(insn + dispOffset);
}

// The engine registers every script binding with the same sequence:
//   lea REG, [wrapper]   ; mov rdx, REG ; ... ; lea r8, [name] ; call lua_pushcclosurek
//   mov rcx, [rbx+10h] ; lea r8, [name] ; mov edx, LUA_GLOBALSINDEX ; call lua_setfield
struct Binding { BYTE* wrapper = nullptr; BYTE* pushcclosurek = nullptr; BYTE* setfield = nullptr; };

Binding FindBinding(const char* name, bool diagnose)
{
    Binding b;
    BYTE* str = FindString(name);
    if (!str) {
        if (diagnose) Log("binding '%s': name string not found", name);
        return b;
    }
    for (BYTE* p = g_text.start; p + 24 < g_text.start + g_text.size; p++) {
        if (!(p[0] == 0x4C && p[1] == 0x8D && p[2] == 0x05)) continue;  // lea r8, [rip+disp32]
        if (Rel32(p, 3, 7) != str) continue;
        // the call to lua_pushcclosurek follows, allowing a few register moves in between
        BYTE* call = nullptr;
        for (BYTE* q = p + 7; q < p + 20; q++)
            if (*q == 0xE8 && InText(Rel32(q, 1, 5))) { call = q; break; }
        if (!call) continue;
        BYTE* closure = Rel32(call, 1, 5);
        // closest preceding rip-relative lea into .text = the wrapper function
        for (BYTE* q = p - 7; q > p - 40; q--) {
            if ((q[0] == 0x48 || q[0] == 0x4C) && q[1] == 0x8D && (q[2] & 0xC7) == 0x05) {
                BYTE* t = Rel32(q, 3, 7);
                if (InText(t)) { b.wrapper = t; break; }
            }
        }
        for (BYTE* q = p + 12; q < p + 40; q++) {
            if (q[0] == 0xBA && *(int32_t*)(q + 1) == -10002 && q[5] == 0xE8) {
                b.setfield = Rel32(q + 5, 1, 5);
                break;
            }
        }
        if (b.wrapper && b.setfield) {
            b.pushcclosurek = closure;
            return b;
        }
        b = Binding{};
    }
    if (!diagnose) return b;
    Log("binding '%s': registration site not found; code around each use of the name:", name);
    // Diagnostics for unsupported game builds: every rip-relative lea that references the name,
    // with the surrounding instruction bytes, so support can be added from a log file.
    int uses = 0;
    for (BYTE* p = g_text.start + 48; p + 64 < g_text.start + g_text.size && uses < 6; p++) {
        if (!((p[0] & 0xFB) == 0x48 && p[1] == 0x8D && (p[2] & 0xC7) == 0x05)) continue;
        if (Rel32(p, 3, 7) != str) continue;
        uses++;
        char hex[3 * 96 + 1] = {};
        for (int i = 0; i < 96; i++) sprintf(hex + i * 3, "%02X ", p[i - 40]);
        Log("  use at exe+%llx (lea at byte 40): %s",
            (unsigned long long)(p - (BYTE*)GetModuleHandleW(nullptr)), hex);
    }
    if (!uses) Log("  (no code references the name)");
    return b;
}

// Identifies the game build in the log (file version, link timestamp, image size).
void LogGameBuild()
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    char version[64] = "unknown";
    DWORD dummy = 0, size = GetFileVersionInfoSizeW(path, &dummy);
    if (size) {
        std::vector<BYTE> buf(size);
        VS_FIXEDFILEINFO* fi = nullptr;
        UINT len = 0;
        if (GetFileVersionInfoW(path, 0, size, buf.data()) && VerQueryValueW(buf.data(), L"\\", (void**)&fi, &len) && fi)
            snprintf(version, sizeof(version), "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                     HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    }
    auto base = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    Log("game build: file version %s, link stamp %08lx, image size %lu", version,
        (unsigned long)nt->FileHeader.TimeDateStamp, (unsigned long)nt->OptionalHeader.SizeOfImage);
}

} // namespace

bool InstallGamePatches(bool final)
{
    static bool done = false, logged = false;
    if (done) return true;
    if (!logged) {
        logged = true;
        LogGameBuild();
    }
    if (!FindSections()) {
        Log("game: .text not found");
        return false;
    }
    // Steam's DRM wrapper keeps the game code encrypted until the game itself starts running,
    // so at load time there is nothing to find yet: try again once the game has started.
    if (!final && (g_drmWrapper || g_config.deferPatches)) {
        Log("game: exe uses Steam's DRM wrapper; engine patches are applied once the game has started");
        return false;
    }

    Binding stereo = FindBinding("setStereoRendering", final);
    Binding headTracking = FindBinding("isHeadTrackingAvailable", final);
    if (!stereo.wrapper || !headTracking.wrapper) {
        if (!final) Log("game: engine functions not found yet; trying again once the game has started");
        else Log("game patches failed: the Lua mod will report VR as unavailable");
        return false;
    }
    if (stereo.pushcclosurek != headTracking.pushcclosurek || stereo.setfield != headTracking.setfield) {
        Log("game: registration sites disagree, refusing to patch");
        return false;
    }
    lua_pushcclosurek = (PFN_pushcclosurek)stereo.pushcclosurek;
    lua_setfield = (PFN_setfield)stereo.setfield;
    lua_createtable = (PFN_createtable)FindPattern(
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 4C 8B 49 18 41 8B F0 8B EA");
    lua_pushstring = (PFN_pushstring)FindPattern(
        "48 85 D2 75 0D 48 8B 41 08 89 50 0C 48 83 41 08 10 C3 49 C7 C0 FF FF FF FF");

    BYTE* base = (BYTE*)GetModuleHandleW(nullptr);
    Log("game: pushcclosurek=+%llx setfield=+%llx createtable=+%llx pushstring=+%llx",
        (unsigned long long)((BYTE*)lua_pushcclosurek - base), (unsigned long long)((BYTE*)lua_setfield - base),
        (unsigned long long)((BYTE*)lua_createtable - base), (unsigned long long)((BYTE*)lua_pushstring - base));
    Log("game: setStereoRendering wrapper=+%llx isHeadTrackingAvailable wrapper=+%llx",
        (unsigned long long)(stereo.wrapper - base), (unsigned long long)(headTracking.wrapper - base));
    if (!lua_createtable) {
        Log("game: lua_createtable not found");
        return false;
    }

    bool ok = WriteJump(stereo.wrapper, (void*)Hook_setStereoRendering) &&
              WriteJump(headTracking.wrapper, (void*)Hook_isHeadTrackingAvailable);
    Log("game: binding patches %s", ok ? "installed" : "FAILED");
    done = ok;
    return ok;
}
