#include "config.h"
#include "log.h"
#include <windows.h>
#include <algorithm>
#include <string>

Config g_config;

static float ReadFloat(const wchar_t* file, const wchar_t* key, float def)
{
    wchar_t buf[64];
    GetPrivateProfileStringW(L"vr", key, L"", buf, 64, file);
    return buf[0] ? (float)_wtof(buf) : def;
}

static int ReadInt(const wchar_t* file, const wchar_t* key, int def)
{
    return (int)GetPrivateProfileIntW(L"vr", key, def, file);
}

void LoadConfig()
{
    std::wstring path = ModuleDir() + L"fs25vr.ini";
    const wchar_t* f = path.c_str();
    g_config.enabled      = ReadInt(f, L"enabled", 1) != 0;
    g_config.forceNoVsync = ReadInt(f, L"forceNoVsync", 1) != 0;
    g_config.presentLag   = ReadInt(f, L"presentLag", 0);
    g_config.worldScale   = ReadFloat(f, L"worldScale", 1.0f);
    g_config.menuDistance = ReadFloat(f, L"menuDistance", 2.0f);
    g_config.menuWidth    = ReadFloat(f, L"menuWidth", 2.6f);
    g_config.hudLayer     = ReadInt(f, L"hudLayer", 1) != 0;
    g_config.hudFollow    = std::clamp(ReadInt(f, L"hudFollow", 2), 0, 2);
    g_config.hudFollowAngle = std::clamp(ReadFloat(f, L"hudFollowAngle", 40.0f), 5.0f, 170.0f);
    g_config.hudDistance  = std::clamp(ReadFloat(f, L"hudDistance", 1.2f), 0.2f, 20.0f);
    g_config.hudWidth     = std::clamp(ReadFloat(f, L"hudWidth", 1.4f), 0.1f, 40.0f);
    g_config.hudHeight    = std::clamp(ReadFloat(f, L"hudHeight", -0.1f), -10.0f, 10.0f);
    g_config.fitWindow    = ReadInt(f, L"fitWindow", 1) != 0;
    g_config.syncEyes     = ReadInt(f, L"syncEyes", 1) != 0;
    g_config.syncPhase    = ReadInt(f, L"syncPhase", 0);
    g_config.eyeOrder     = ReadInt(f, L"eyeOrder", 0) & 1;
    g_config.symmetricFrustum = ReadInt(f, L"symmetricFrustum", 1) != 0;
    g_config.clipMouse    = ReadInt(f, L"clipMouse", 1) != 0;
    g_config.showCursor   = ReadInt(f, L"showCursor", 1) != 0;
    g_config.asyncSubmit  = ReadInt(f, L"asyncSubmit", 1) != 0;
    g_config.turnReprojection = std::clamp(ReadInt(f, L"turnReprojection", 1), 0, 2);
    g_config.profile      = ReadInt(f, L"profile", 0) != 0;
    g_config.forceRender  = ReadInt(f, L"forceRender", 0) != 0;
    g_config.displayPlanes = std::clamp(ReadInt(f, L"displayPlanes", 0), 0, 4);
    g_config.dlssStereo   = std::clamp(ReadInt(f, L"dlssStereo", 2), 0, 2);
    {
        wchar_t lockBuf[16];
        GetPrivateProfileStringW(L"vr", L"frameLock", L"auto", lockBuf, 16, f);
        g_config.frameLock = _wcsicmp(lockBuf, L"auto") == 0 ? -1 : std::clamp(_wtoi(lockBuf), 0, 6);
    }
    g_config.debugEyeCant =std::clamp(ReadFloat(f, L"debugEyeCant", 0.0f), -30.0f, 30.0f);
    g_config.deferPatches = ReadInt(f, L"deferPatches", 0) != 0;
    g_config.debugLog     = ReadInt(f, L"debugLog", 0) != 0;
    if (g_config.worldScale <= 0.01f) g_config.worldScale = 1.0f;
    Log("config: hudLayer=%d hudFollow=%d (%.0f deg) hud=%.2fm away, %.2fm wide, %.2fm up", g_config.hudLayer,
        g_config.hudFollow, g_config.hudFollowAngle, g_config.hudDistance, g_config.hudWidth, g_config.hudHeight);

    Log("config: enabled=%d forceNoVsync=%d presentLag=%d worldScale=%.2f menu=%.1fm/%.1fm fitWindow=%d syncEyes=%d/%d eyeOrder=%d symmetric=%d async=%d turn=%d displayPlanes=%d dlssStereo=%d frameLock=%d eyeCant=%.1f debug=%d",
        g_config.enabled, g_config.forceNoVsync, g_config.presentLag, g_config.worldScale,
        g_config.menuDistance, g_config.menuWidth, g_config.fitWindow, g_config.syncEyes, g_config.syncPhase,
        g_config.eyeOrder, g_config.symmetricFrustum, g_config.asyncSubmit, g_config.turnReprojection, g_config.displayPlanes, g_config.dlssStereo, g_config.frameLock, g_config.debugEyeCant, g_config.debugLog);
}
