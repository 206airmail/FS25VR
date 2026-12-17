#include "config.h"
#include "log.h"
#include "foveation.h"
#include "xr.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

Config g_config;

// Settings come from two files:
//  - Player settings: <game profile>\modSettings\FS25_VR\settings.xml (the game's per-mod settings
//    folder, where the mod's own settings screen will write too). Created on the first start from
//    fs25vr.ini (or the defaults); from then on it wins over fs25vr.ini for these keys.
//  - Debug / expert keys, and the profile folder override: x64\fs25vr.ini only.
// The bridge reads both once, at load time, before the game's Lua runs. The settings screen's Save
// then applies the live player keys (Key::live) at once through ApplySetting; the others need a restart.

namespace {

enum Kind { kBool, kInt, kParity, kFloat, kLock };  // kParity: 0/1 from any integer's odd/even

struct Key {
    const wchar_t* name;
    Kind kind;
    void* ptr;
    float lo, hi;
    bool player;  // in settings.xml (else fs25vr.ini only)
    int live = 0; // player keys: kLive = ApplySetting may change it while the game runs, plus vr::kLive* effects
    bool legacy = false;  // old player key: still read (fs25vr.ini, settings.xml) to migrate, never written or offered
};

constexpr int kLive = 1;       // the vr::kLive* bits are higher
constexpr int kLiveSize = 16;  // a menu / HUD size or distance: the derived widths are recomputed

Config& C = g_config;
const Key kKeys[] = {
    // player settings
    {L"worldScale", kFloat, &C.worldScale, 0.02f, 100.0f, true, kLive | vr::kLiveView},
    {L"menuDistance", kFloat, &C.menuDistance, 0.2f, 20.0f, true, kLive | kLiveSize},
    {L"menuSize", kFloat, &C.menuSize, 5.0f, 170.0f, true, kLive | kLiveSize},
    {L"menuWidth", kFloat, &C.menuWidth, 0.1f, 40.0f, true, 0, true},  // old: menuSize when that is not set
    {L"hudLayer", kBool, &C.hudLayer, 0, 1, true},
    {L"hudFollow", kInt, &C.hudFollow, 0, 2, true, kLive | vr::kLiveHud},
    {L"hudFollowAngle", kFloat, &C.hudFollowAngle, 5.0f, 170.0f, true, kLive},
    {L"hudDistance", kFloat, &C.hudDistance, 0.2f, 20.0f, true, kLive | kLiveSize},
    {L"hudSize", kFloat, &C.hudSize, 5.0f, 170.0f, true, kLive | kLiveSize},
    {L"hudWidth", kFloat, &C.hudWidth, 0.1f, 40.0f, true, 0, true},  // old: hudSize when that is not set
    {L"hudHeight", kFloat, &C.hudHeight, -10.0f, 10.0f, true, kLive},
    {L"hudSplit", kBool, &C.hudSplit, 0, 1, true, kLive},
    {L"curvedPanels", kBool, &C.curvedPanels, 0, 1, true, kLive},
    {L"fitWindow", kBool, &C.fitWindow, 0, 1, true},
    {L"syncEyes", kBool, &C.syncEyes, 0, 1, true},
    {L"syncPhase", kParity, &C.syncPhase, 0, 1, true, kLive | vr::kLiveView},
    {L"eyeOrder", kParity, &C.eyeOrder, 0, 1, true, kLive | vr::kLiveView},
    {L"symmetricFrustum", kBool, &C.symmetricFrustum, 0, 1, true, kLive | vr::kLiveView},
    {L"clipMouse", kBool, &C.clipMouse, 0, 1, true, kLive},
    {L"showCursor", kBool, &C.showCursor, 0, 1, true, kLive},
    {L"turnReprojection", kInt, &C.turnReprojection, 0, 2, true, kLive},
    {L"displayPlanes", kInt, &C.displayPlanes, 0, 4, true},
    {L"dlssStereo", kInt, &C.dlssStereo, 0, 2, true},
    {L"frameLock", kLock, &C.frameLock, 0, 6, true, kLive | vr::kLiveLock},
    {L"dashboardFps", kInt, &C.dashboardFps, 0, 90, true, kLive},  // read per game frame
    {L"foveation", kInt, &C.foveation, 0, 2, true, kLive},
    {L"foveationInner", kFloat, &C.foveationInner, 0.1f, 2.0f, true, kLive},
    {L"foveationOuter", kFloat, &C.foveationOuter, 0.1f, 3.0f, true, kLive},
    {L"foveationRate", kInt, &C.foveationRate, 1, 2, true, kLive},
    {L"foveationDepthOnly", kBool, &C.foveationDepthOnly, 0, 1, true, kLive},  // read per pass
    {L"enabled", kBool, &C.enabled, 0, 1, false},
    {L"forceNoVsync", kBool, &C.forceNoVsync, 0, 1, false},
    {L"presentLag", kInt, &C.presentLag, 0, 64, false},  // xr.cpp clamps to its ring
    {L"asyncSubmit", kBool, &C.asyncSubmit, 0, 1, true},
    {L"controllers", kBool, &C.controllers, 0, 1, true},
    {L"showControllers", kBool, &C.showControllers, 0, 1, true},
    {L"pointerLayer", kInt, &C.pointerLayer, 0, 1, true},
    {L"controllerModel", kBool, &C.controllerModel, 0, 1, true},
    {L"submitDepth", kBool, &C.submitDepth, 0, 1, true},
    {L"spacewarp", kInt, &C.spacewarp, 0, 2, true},  // #17 phase 2 (restart: the session sets up the warp); 1 = test (set by hand, not offered)
    {L"runtimeCentre", kBool, &C.runtimeCentre, 0, 1, true, kLive},
    {L"startInVr", kBool, &C.startInVr, 0, 1, true},
    {L"flatDisplay", kInt, &C.flatDisplay, 0, 2, true, kLive},  // read at each VR / flat switch
    {L"profile", kBool, &C.profile, 0, 1, false},
    {L"passProfile", kBool, &C.passProfile, 0, 1, false},  // expert, ini only (restart)
    {L"forceRender", kBool, &C.forceRender, 0, 1, false},
    {L"debugEyeCant", kFloat, &C.debugEyeCant, -30.0f, 30.0f, false},
    {L"deferPatches", kBool, &C.deferPatches, 0, 1, false},
    {L"debugLog", kBool, &C.debugLog, 0, 1, true, kLive},
    {L"dashboardHold", kInt, &C.dashboardHold, 0, 3, false},  // experiment; read per game frame
    {L"spacewarpDebug", kInt, &C.spacewarpDebug, 0, 1, false},  // expert, ini only; read per headset frame
    {L"spacewarpIsolate", kInt, &C.spacewarpIsolate, 0, 2, false},  // expert test, ini only; read per pair / headset frame
    {L"spacewarpInterp", kBool, &C.spacewarpInterp, 0, 1, false},  // expert, ini only; read when the session starts
    {L"screenshotFrames", kInt, &C.screenshotFrames, 1, 16, false},  // expert, ini only; read at each screenshot key
    {L"shadowPlaneFix", kBool, &C.shadowPlaneFix, 0, 1, false},  // expert, ini only (restart)
    {L"dlssPreset", kInt, &C.dlssPreset, 0, 13, false},  // expert, ini only (restart); checked in LoadConfig
    {L"aoProjectionFix", kBool, &C.aoProjectionFix, 0, 1, false},  // expert, ini only (restart)
    {L"depthOfField", kBool, &C.depthOfField, 0, 1, false},  // expert, ini only (restart)
    {L"lensFlare", kBool, &C.lensFlare, 0, 1, false},  // expert, ini only (restart)
};

// Keys of older versions that are gone (no effect now): skipped without a warning. The four fixed
// HUD panels' placements (#22) became per-part placements in hudLayout.xml (#24).
const wchar_t* const kRetired[] = {L"hudHelpYaw", L"hudHelpPitch", L"hudMapYaw", L"hudMapPitch", L"hudVehicleYaw",
                                   L"hudVehiclePitch", L"hudInfoYaw", L"hudInfoPitch", L"hudCentreYaw", L"hudCentrePitch",
                                   L"flatWindow"};

bool Retired(const std::wstring& name)
{
    for (const wchar_t* r : kRetired)
        if (_wcsicmp(r, name.c_str()) == 0) return true;
    return false;
}

std::wstring Trim(std::wstring s)
{
    size_t a = s.find_first_not_of(L" \t\r\n"), b = s.find_last_not_of(L" \t\r\n");
    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
}

// Stores a finite number into dst (the key's type) as the key's kind converts it.
void Store(const Key& k, void* dst, double v)
{
    switch (k.kind) {
    case kBool: *(bool*)dst = v != 0; break;
    case kParity: *(int*)dst = (int)(std::fmod(std::trunc(std::fabs(v)), 2.0)); break;  // as the old '& 1'
    case kInt:
    case kLock: *(int*)dst = (int)std::clamp(std::trunc(v), (double)k.lo, (double)k.hi); break;  // clamp, then convert
    case kFloat: *(float*)dst = (float)std::clamp(v, (double)k.lo, (double)k.hi); break;
    }
}

// Sets the key from text; false (value unchanged) if the text is not a value of its kind.
bool Parse(const Key& k, const std::wstring& raw)
{
    std::wstring t = raw;
    size_t comment = t.find_first_of(L";#");  // "1 ; note"
    if (comment != std::wstring::npos) t.resize(comment);
    t = Trim(t);
    if (t.empty()) return false;
    if (k.kind == kLock && _wcsicmp(t.c_str(), L"auto") == 0) {
        *(int*)k.ptr = -1;
        return true;
    }
    if (k.kind == kBool && (_wcsicmp(t.c_str(), L"true") == 0 || _wcsicmp(t.c_str(), L"false") == 0)) {
        *(bool*)k.ptr = _wcsicmp(t.c_str(), L"true") == 0;
        return true;
    }
    wchar_t* end = nullptr;
    double v = wcstod(t.c_str(), &end);
    if (end == t.c_str() || Trim(end).size() || !std::isfinite(v)) return false;
    Store(k, k.ptr, v);
    return true;
}

std::wstring Format(const Key& k)
{
    wchar_t buf[32];
    switch (k.kind) {
    case kBool: return *(bool*)k.ptr ? L"1" : L"0";
    case kInt:
    case kParity: swprintf(buf, 32, L"%d", *(int*)k.ptr); return buf;
    case kLock: if (*(int*)k.ptr < 0) return L"auto"; swprintf(buf, 32, L"%d", *(int*)k.ptr); return buf;
    case kFloat: {
        // the shortest decimal that reads back as the same float (1.2 not 1.20000005, 40.0 not 4e+01)
        float f = *(float*)k.ptr;
        bool exact = false;
        for (int digits = 1; digits <= 7 && !exact; digits++) {
            swprintf(buf, 32, L"%.*f", digits, f);
            exact = wcstof(buf, nullptr) == f;
        }
        if (!exact) swprintf(buf, 32, L"%.9g", f);
        break;
    }
    }
    std::wstring s = buf;
    if (s.find_first_of(L".eEn") == std::wstring::npos) s += L".0";  // 2 -> 2.0
    return s;
}

std::string g_settingsPath;                                    // SettingsPath()
std::wstring g_profileFolder;                                  // ProfileFolder()
std::vector<std::pair<std::string, std::string>> g_startSettings;  // StartSettings()

std::string Utf8(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// Registry string value, environment variables expanded ("%USERPROFILE%\Documents"); empty if missing.
// Runs inside DllMain: the proxy imports advapi32 statically, so the loader has initialized it before
// our DllMain (the documented hazard is calling it before advapi32 is initialized); on Windows 8+
// the registry functions live in kernelbase, which is always initialized first.
std::wstring RegString(const wchar_t* subkey, const wchar_t* name)
{
    wchar_t raw[MAX_PATH];
    DWORD size = sizeof(raw);
    if (RegGetValueW(HKEY_CURRENT_USER, subkey, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, raw,
                     &size) != ERROR_SUCCESS)
        return L"";
    wchar_t expanded[MAX_PATH];
    DWORD n = ExpandEnvironmentStringsW(raw, expanded, MAX_PATH);
    return n && n <= MAX_PATH ? Trim(expanded) : L"";
}

bool IsDir(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring g_profileDir;     // the folder in use (with trailing backslash)
bool g_profileOverride = false;

// The game's profile folder (getUserProfileAppPath): <Documents>\My Games\FarmingSimulator2025\.
// Documents comes from the registry, where Windows records where the folder is (moved with
// Properties > Location, OneDrive backup, folder redirection); the shell API is not used here
// because this runs inside DllMain (CheckProfileDir compares with it later). Candidates in order:
// User Shell Folders, the legacy Shell Folders, %USERPROFILE%\Documents; the first one that has
// the game's folder wins, else the first one. fs25vr.ini profileDir=... overrides all of them.
std::wstring ProfileDir(const wchar_t* ini)
{
    wchar_t buf[MAX_PATH];
    GetPrivateProfileStringW(L"vr", L"profileDir", L"", buf, MAX_PATH, ini);
    std::wstring dir = Trim(buf);
    g_profileOverride = !dir.empty();
    if (dir.empty()) {
        const wchar_t* kExplorer = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\";
        std::vector<std::wstring> docs = {RegString((std::wstring(kExplorer) + L"User Shell Folders").c_str(), L"Personal"),
                                          RegString((std::wstring(kExplorer) + L"Shell Folders").c_str(), L"Personal")};
        wchar_t home[MAX_PATH];
        DWORD homeLen = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
        if (homeLen && homeLen < MAX_PATH) docs.push_back(std::wstring(home) + L"\\Documents");
        for (const std::wstring& d : docs) {
            if (d.empty()) continue;
            std::wstring candidate = d + L"\\My Games\\FarmingSimulator2025";
            if (dir.empty()) dir = candidate;  // first candidate, in case none exists yet
            if (IsDir(candidate)) {
                dir = candidate;
                break;
            }
        }
        if (dir.empty()) return L"";
    }
    if (dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
    g_profileDir = dir;
    return dir;
}

// Attribute 'name' of one XML tag (single or double quotes, spaces around '=' allowed); empty if missing.
std::string Attr(const std::string& tag, const char* name)
{
    std::string n = std::string(" ") + name;
    for (size_t p = 0; (p = tag.find(n, p)) != std::string::npos; p += n.size()) {
        size_t q = p + n.size();
        while (q < tag.size() && tag[q] == ' ') q++;
        if (q >= tag.size() || tag[q] != '=') continue;  // e.g. " keyboard=" for " key"
        q++;
        while (q < tag.size() && tag[q] == ' ') q++;
        if (q < tag.size() && (tag[q] == '"' || tag[q] == '\'')) {
            size_t e = tag.find(tag[q], q + 1);
            if (e != std::string::npos) return tag.substr(q + 1, e - q - 1);
        }
    }
    return "";
}

// Reads <setting key="..." value="..."/> entries. False if the file does not exist.
bool ReadSettings(const std::wstring& path, std::vector<std::pair<std::wstring, std::wstring>>& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string text;
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, n);
    fclose(f);
    for (size_t c; (c = text.find("<!--")) != std::string::npos;) {  // drop comments (and commented-out settings)
        size_t e = text.find("-->", c + 4);
        text.erase(c, e == std::string::npos ? std::string::npos : e + 3 - c);
    }
    for (size_t p = 0; (p = text.find("<setting", p)) != std::string::npos;) {
        size_t e = text.find('>', p);
        if (e == std::string::npos) break;
        char next = p + 8 < text.size() ? text[p + 8] : '>';
        if (next != ' ' && next != '\t' && next != '\r' && next != '\n' && next != '/') {  // <settingBackup ...>
            p = e;
            continue;
        }
        std::string tag = text.substr(p, e - p);
        for (char& c : tag)
            if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        std::string key = Attr(tag, "key");
        if (!key.empty()) out.emplace_back(Widen(key), Widen(Attr(tag, "value")));
        p = e;
    }
    return true;
}

bool WriteSettings(const std::wstring& dir, const std::wstring& path)
{
    CreateDirectoryW(dir.substr(0, dir.size() - 1 - wcslen(L"FS25_VR")).c_str(), nullptr);  // modSettings
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = fputs("<?xml version=\"1.0\" encoding=\"utf-8\" standalone=\"no\" ?>\r\n"
                    "<!-- fs25vr player settings, read by the bridge when the game starts (restart to apply).\r\n"
                    "     Keys as in the README's fs25vr.ini table. Created from fs25vr.ini on the first start. -->\r\n"
                    "<fs25vr version=\"1\">\r\n", f) >= 0;
    for (const Key& k : kKeys)
        if (k.player && !k.legacy) ok = ok && fprintf(f, "    <setting key=\"%ls\" value=\"%ls\" />\r\n", k.name, Format(k).c_str()) > 0;
    ok = ok && fputs("</fs25vr>\r\n", f) >= 0 && fflush(f) == 0 && !ferror(f);
    ok = (fclose(f) == 0) && ok;  // a half-written file is deleted below, never renamed into place
    // never replaces a settings.xml that appeared meanwhile (no MOVEFILE_REPLACE_EXISTING)
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), 0);
    if (!ok) {
        DWORD err = GetLastError();
        DeleteFileW(tmp.c_str());
        SetLastError(err);
    }
    return ok;
}

// Menu screen and HUD panel size: an angle (menuSize, hudSize); the width in metres follows from it
// and the distance. Older versions had a width instead (menuWidth, hudWidth). The size comes from
// the most important file that sets the size or the old width (settings.xml over fs25vr.ini; in one
// file the size over the width). From an old width, or with neither set but the distance changed,
// the size is the angle that width had at that distance: no visible change after an update.
struct SizeKeys {
    const float* size;
    const float* width;
    const float* distance;
    int  rank = 0;           // 0 = neither set; file * 2 - 1 = that file's width, file * 2 = its size
    bool distanceSet = false;
};
SizeKeys g_sizes[2] = {{&C.menuSize, &C.menuWidth, &C.menuDistance}, {&C.hudSize, &C.hudWidth, &C.hudDistance}};

// a key was read from file 1 (fs25vr.ini) or 2 (settings.xml)
void NoteSizeKey(const Key& k, int file)
{
    for (SizeKeys& s : g_sizes) {
        int rank = k.ptr == s.size ? file * 2 : k.ptr == s.width ? file * 2 - 1 : 0;
        if (rank && rank >= s.rank) s.rank = rank;
        if (k.ptr == s.distance) s.distanceSet = true;
    }
}

const Key* KeyOf(const float* p)
{
    for (const Key& k : kKeys)
        if (k.ptr == p) return &k;
    return nullptr;
}

// Once (a second call does nothing): before a new settings.xml is written, else after reading it.
void MigrateSizes()
{
    constexpr double kDeg = 180.0 / 3.14159265358979;
    for (SizeKeys& s : g_sizes) {
        const bool fromWidth = s.rank ? (s.rank & 1) != 0 : s.distanceSet;
        if (!fromWidth) continue;
        const Key* size = KeyOf(s.size);
        const Key* width = KeyOf(s.width);
        double deg = 2.0 * atan((double)*s.width / (2.0 * (double)*s.distance)) * kDeg;
        Store(*size, size->ptr, std::round(deg * 10.0) / 10.0);  // 0.1 degree: a readable value, < 0.2 % off
        Log("config: %ls=%ls (from %ls=%ls %ls; %ls is an old key, used only while %ls is not set)", size->name,
            Format(*size).c_str(), width->name, Format(*width).c_str(), s.rank ? L"at that distance" : L"(default) at the set distance",
            width->name, size->name);
        s.rank = 100;  // the size is set now
    }
}

const Key* Find(const std::wstring& name)
{
    for (const Key& k : kKeys)
        if (_wcsicmp(k.name, name.c_str()) == 0) return &k;
    return nullptr;
}

} // namespace

void LoadConfig()
{
    std::wstring iniPath = ModuleDir() + L"fs25vr.ini";
    const wchar_t* ini = iniPath.c_str();
    // fs25vr.ini first (all keys: the expert ones, and the starting values for a new settings.xml)
    for (const Key& k : kKeys) {
        wchar_t buf[64];
        GetPrivateProfileStringW(L"vr", k.name, L"", buf, 64, ini);
        if (buf[0] && Parse(k, buf)) NoteSizeKey(k, 1);
        else if (buf[0]) Log("config: fs25vr.ini %ls=%ls is not a valid value; kept %ls", k.name, buf, Format(k).c_str());
    }
    bool iniFlatWindow2 = false;  // flatDisplay=2 came from fs25vr.ini's retired flatWindow=2
    {
        // the retired flatWindow's 2 (a window filling the work area) is flatDisplay's 2 (its 1, borderless,
        // is what flatDisplay=0 gives a full screen / borderless game)
        wchar_t fd[64], fw[64];
        GetPrivateProfileStringW(L"vr", L"flatDisplay", L"", fd, 64, ini);
        GetPrivateProfileStringW(L"vr", L"flatWindow", L"", fw, 64, ini);
        if (!fd[0] && Trim(fw) == L"2") {
            C.flatDisplay = 2;
            iniFlatWindow2 = true;
            Log("config: fs25vr.ini flatWindow=2 (retired) taken as flatDisplay=2");
        }
    }

    std::wstring profile = ProfileDir(ini);
    g_profileFolder = profile;
    if (profile.empty()) {
        Log("config: game profile folder not found; player settings from fs25vr.ini only");
    } else {
        std::wstring dir = profile + L"modSettings\\FS25_VR\\";
        std::wstring path = dir + L"settings.xml";
        g_settingsPath = Utf8(path);
        std::replace(g_settingsPath.begin(), g_settingsPath.end(), '\\', '/');
        std::vector<std::pair<std::wstring, std::wstring>> entries;
        if (ReadSettings(path, entries)) {
            int applied = 0;
            bool flatDisplaySet = false, flatWindow2 = false, flatWindowOther = false;  // (the retired flatWindow, as above)
            for (auto& [name, value] : entries) {
                const Key* k = Find(name);
                if (!k && _wcsicmp(name.c_str(), L"flatWindow") == 0) (Trim(value) == L"2" ? flatWindow2 : flatWindowOther) = true;
                if (k && k->ptr == &C.flatDisplay) flatDisplaySet = true;
                if (!k && Retired(name)) continue;
                if (!k || !k->player) {
                    Log("config: settings.xml: %ls '%ls' ignored", k ? L"not a player setting (set it in fs25vr.ini):" : L"unknown key", name.c_str());
                    continue;
                }
                std::wstring before = Format(*k);
                if (!Parse(*k, value)) {
                    Log("config: settings.xml %ls=\"%ls\" is not a valid value; kept %ls", name.c_str(), value.c_str(), before.c_str());
                    continue;
                }
                wchar_t iniValue[64];
                GetPrivateProfileStringW(L"vr", k->name, L"", iniValue, 64, ini);
                if (iniValue[0] && Format(*k) != before)
                    Log("config: %ls=%ls from settings.xml (fs25vr.ini's %ls is ignored: player settings live in settings.xml)",
                        k->name, Format(*k).c_str(), iniValue);
                NoteSizeKey(*k, 2);
                applied++;
            }
            if (flatWindow2 && !flatDisplaySet) {
                C.flatDisplay = 2;
                Log("config: settings.xml flatWindow=2 (retired) taken as flatDisplay=2");
            } else if (flatWindowOther && !flatDisplaySet && iniFlatWindow2) {
                // the player's later settings.xml flatWindow (0/1) overrides fs25vr.ini's migrated flatWindow=2
                C.flatDisplay = 0;
                Log("config: settings.xml flatWindow (retired, not 2) taken as flatDisplay=0");
            }
            Log("config: player settings from %ls (%d keys)", path.c_str(), applied);
        } else if (DWORD err = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
                   err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
            // it exists (or cannot be checked) but could not be read: never overwrite it
            Log("config: could not read %ls (error %lu); player settings from fs25vr.ini this time", path.c_str(), err);
        } else {
            MigrateSizes();  // the new file gets the size an old width in fs25vr.ini had
            if (WriteSettings(dir, path))
                Log("config: created %ls from fs25vr.ini (player settings live there from now on)", path.c_str());
            else
                Log("config: could not create %ls (error %lu); player settings from fs25vr.ini", path.c_str(), GetLastError());
        }
    }

    MigrateSizes();
    DeriveWidths();

    g_startSettings.clear();
    for (const Key& k : kKeys)
        if (k.player && !k.legacy) g_startSettings.emplace_back(Utf8(k.name), Utf8(Format(k)));

    Log("config: hudLayer=%d hudFollow=%d (%.0f deg) hud=%.2fm away, %.1f deg = %.2fm wide, %.2fm up", C.hudLayer, C.hudFollow,
        C.hudFollowAngle, C.hudDistance, C.hudSize, C.hudWidth, C.hudHeight);
    if (const int p = C.dlssPreset; p != 0 && p != 5 && p != 6 && p < 10) {  // presets that are gone or mean the default
        Log("config: dlssPreset=%d is no usable preset (5, 6, 10 to 13); left to the game", p);
        C.dlssPreset = 0;
    }
    Log("config: dlssPreset=%d aoProjectionFix=%d depthOfField=%d lensFlare=%d", C.dlssPreset, C.aoProjectionFix,
        C.depthOfField, C.lensFlare);
    Log("config: menu screen %.2fm away, %.1f deg = %.2fm wide", C.menuDistance, C.menuSize, C.menuWidth);
    Log("config: enabled=%d forceNoVsync=%d presentLag=%d worldScale=%.2f menu=%.1fm/%.1fm fitWindow=%d syncEyes=%d/%d eyeOrder=%d symmetric=%d async=%d turn=%d displayPlanes=%d dlssStereo=%d frameLock=%d dashboardFps=%d dashboardHold=%d spacewarp=%d spacewarpInterp=%d eyeCant=%.1f debug=%d",
        C.enabled, C.forceNoVsync, C.presentLag, C.worldScale, C.menuDistance, C.menuWidth, C.fitWindow, C.syncEyes,
        C.syncPhase, C.eyeOrder, C.symmetricFrustum, C.asyncSubmit, C.turnReprojection, C.displayPlanes, C.dlssStereo,
        C.frameLock, C.dashboardFps, C.dashboardHold, C.spacewarp, C.spacewarpInterp, C.debugEyeCant, C.debugLog);
}

int SettingIdCount()
{
    return (int)std::size(kKeys);
}

const char* PlayerKeyName(int id)
{
    static std::vector<std::string> names;  // main thread (Lua) only
    if (names.empty())
        for (const Key& k : kKeys) names.push_back(Utf8(k.name));
    return id >= 0 && id < (int)std::size(kKeys) && kKeys[id].player && !kKeys[id].legacy ? names[id].c_str() : nullptr;
}

bool PlayerKeyLive(int id)
{
    return id >= 0 && id < (int)std::size(kKeys) && kKeys[id].player && (kKeys[id].live & kLive);
}

bool ApplySetting(int id, double value)
{
    if (!PlayerKeyLive(id) || !std::isfinite(value)) return false;
    const Key& k = kKeys[id];
    union { bool b; int i; float f; } v{};
    if (k.kind == kLock && value == -1)
        v.i = -1;  // auto (other negatives clamp to 0, as in settings.xml)
    else
        Store(k, &v, value);
    // under the state lock (the headset thread and the game thread read these under it; the few
    // lock-free readers on the render thread read one aligned scalar: old or new, never torn)
    bool changed = false;
    vr::ApplyLiveConfig([&] {
        switch (k.kind) {
        case kBool: changed = *(bool*)k.ptr != v.b; *(bool*)k.ptr = v.b; break;
        case kFloat: changed = *(float*)k.ptr != v.f; *(float*)k.ptr = v.f; break;
        default: changed = *(int*)k.ptr != v.i; *(int*)k.ptr = v.i; break;
        }
        if (changed && (k.live & kLiveSize)) DeriveWidths();  // the widths the headset thread reads, under the same lock
        return changed;
    }, k.live);
    if (changed) Log("config: live %ls=%ls", k.name, Format(k).c_str());
    // foveation: stored (the bridge acts on it once it can), but turning it on from 0 or switching
    // to eye-tracked takes a restart: "not applied" lists it under the restart note on the screen
    if (k.ptr == &C.foveation && fov::NeedsRestart(v.i)) return false;
    return true;
}

void DeriveWidths()
{
    constexpr float kRad = 3.14159265f / 180.0f;
    C.menuWidth = 2.0f * C.menuDistance * tanf(C.menuSize * 0.5f * kRad);
    C.hudWidth = 2.0f * C.hudDistance * tanf(C.hudSize * 0.5f * kRad);
}

namespace {

std::wstring HudLayoutPath()
{
    return g_profileDir.empty() ? L"" : g_profileDir + L"modSettings\\FS25_VR\\hudLayout.xml";
}

std::string XmlEscape(const std::string& v)
{
    std::string o;
    for (char c : v) {
        switch (c) {
        case '&': o += "&amp;"; break;
        case '<': o += "&lt;"; break;
        case '>': o += "&gt;"; break;
        case '"': o += "&quot;"; break;
        case '\'': o += "&apos;"; break;
        default: o += c;
        }
    }
    return o;
}

std::string XmlUnescape(std::string v)
{
    static const char* const kEnt[][2] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}};
    for (const auto& e : kEnt)
        for (size_t p = 0; (p = v.find(e[0], p)) != std::string::npos; p += strlen(e[1])) v.replace(p, strlen(e[0]), e[1]);
    return v;
}

} // namespace

// <panel key="..." yaw="..." pitch="..." scale="..."/> entries (an entry with a value that is not a
// finite number is skipped)
bool LoadHudLayout(std::vector<HudLayoutEntry>& out)
{
    const std::wstring path = HudLayoutPath();
    FILE* f = path.empty() ? nullptr : _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::string text;
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, n);
    fclose(f);
    for (size_t p = 0; (p = text.find("<panel", p)) != std::string::npos;) {
        size_t e = text.find('>', p);
        if (e == std::string::npos) break;
        std::string tag = text.substr(p, e - p);
        for (char& c : tag)
            if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        p = e;
        HudLayoutEntry entry;
        entry.key = XmlUnescape(Attr(tag, "key"));
        const std::string yaw = Attr(tag, "yaw"), pitch = Attr(tag, "pitch"), scale = Attr(tag, "scale");
        entry.yaw = yaw.empty() ? 0.0f : (float)atof(yaw.c_str());
        entry.pitch = pitch.empty() ? 0.0f : (float)atof(pitch.c_str());
        entry.scale = scale.empty() ? 1.0f : (float)atof(scale.c_str());
        if (entry.key.empty() || !std::isfinite(entry.yaw) || !std::isfinite(entry.pitch) || !std::isfinite(entry.scale)) continue;
        // a key twice (hand-edited): the first entry wins, as SetHudPlacement updates the first
        bool dup = false;
        for (const HudLayoutEntry& o : out) dup = dup || o.key == entry.key;
        if (dup) continue;
        out.push_back(entry);
    }
    return true;
}

bool WriteHudLayout(const std::vector<HudLayoutEntry>& entries)
{
    const std::wstring path = HudLayoutPath();
    if (path.empty()) return false;
    CreateDirectoryW((g_profileDir + L"modSettings").c_str(), nullptr);
    CreateDirectoryW((g_profileDir + L"modSettings\\FS25_VR").c_str(), nullptr);
    std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    bool ok = fputs("<?xml version=\"1.0\" encoding=\"utf-8\" standalone=\"no\" ?>\r\n"
                    "<!-- fs25vr HUD layout: each HUD part's panel, turned yaw / pitch degrees (right / up) around you\r\n"
                    "     from its spot on the flat HUD, and its scale. Written by the bridge; the settings screen's\r\n"
                    "     'Reset HUD layout' puts every panel back. -->\r\n"
                    "<hudLayout version=\"1\">\r\n", f) >= 0;
    for (const HudLayoutEntry& e : entries)
        ok = ok && fprintf(f, "    <panel key=\"%s\" yaw=\"%.2f\" pitch=\"%.2f\" scale=\"%.3f\" />\r\n", XmlEscape(e.key).c_str(),
                           e.yaw, e.pitch, e.scale) > 0;
    ok = ok && fputs("</hudLayout>\r\n", f) >= 0 && fflush(f) == 0 && !ferror(f);
    ok = (fclose(f) == 0) && ok;  // a half-written file is deleted below, never moved into place
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) {
        DWORD err = GetLastError();
        DeleteFileW(tmp.c_str());
        SetLastError(err);
    }
    return ok;
}

const std::string& SettingsPath()
{
    return g_settingsPath;
}

const std::wstring& ProfileFolder()
{
    return g_profileFolder;
}

const std::vector<std::pair<std::string, std::string>>& StartSettings()
{
    return g_startSettings;
}

// After DllMain (the game's swap chain exists): asks the shell for the Documents folder and warns if
// the bridge's guess from the registry differs. Loaded dynamically: no shell32 import in the proxy.
void CheckProfileDir()
{
    static bool done = false;
    if (done || g_profileOverride || g_profileDir.empty()) return;
    done = true;
    HMODULE shell = LoadLibraryW(L"shell32.dll");
    HMODULE ole = LoadLibraryW(L"ole32.dll");
    using PFN_Get = HRESULT(WINAPI*)(REFGUID, DWORD, HANDLE, PWSTR*);
    using PFN_Free = void(WINAPI*)(LPVOID);
    auto get = shell ? (PFN_Get)GetProcAddress(shell, "SHGetKnownFolderPath") : nullptr;
    auto release = ole ? (PFN_Free)GetProcAddress(ole, "CoTaskMemFree") : nullptr;
    static const GUID kDocuments = {0xFDD39AD0, 0x238F, 0x46AF, {0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7}};
    PWSTR path = nullptr;
    if (get && release && SUCCEEDED(get(kDocuments, 0, nullptr, &path)) && path) {
        std::wstring shellDir = std::wstring(path) + L"\\My Games\\FarmingSimulator2025\\";
        release(path);
        if (_wcsicmp(shellDir.c_str(), g_profileDir.c_str()) != 0)
            Log("config: WARNING the game profile folder may be %ls, not %ls (the bridge's settings.xml is in the "
                "latter). If the mod's settings do not apply, set profileDir=<folder> in fs25vr.ini",
                shellDir.c_str(), g_profileDir.c_str());
        else
            Log("config: game profile folder confirmed: %ls", g_profileDir.c_str());
    }
    if (ole) FreeLibrary(ole);
    if (shell) FreeLibrary(shell);
}
