// Static RE, rvas of build 6b03781c.
//
// XeGTAO. Its constants are filled by rva 0x769860(cb, w, h, settings, projection): NDCToViewMul
// (cb+0x20) = (2/m00, -2/m11), NDCToViewAdd (cb+0x28) = (-1/m00, 1/m11). That is XeGTAO's sample
// code for a centred projection. For the engine's matrix (row vectors, w = -z, m20 = (r+l)/(r-l),
// m21 = (t+b)/(t-b)) a pixel's view position over its depth is
//   x = (2u - 1 + m20) / m00,  y = (1 - 2v + m21) / m11
// so the add part lacks (m20/m00, m21/m11). Both call sites (prefilter and main pass) pass the
// view's projection. Link-time code generation: the callers keep a pointer in r10 across the call,
// so no C++ function may run in there. The fix is a stub of SSE instructions, entered from the
// middle of the function (rva 0x769934, where rcx = cb and rax = projection still hold and xmm0 and
// rax are dead afterwards). With a centred projection it adds nothing. The older SAO (SSAO quality
// below XeGTAO) has the same assumption and is not corrected.
//
// Depth of field and lens flare. The post-processing chain's per-frame setup, rva 0x609660(chain,
// ..., config, name), gets the quality levels in a config block passed by value (the function writes
// to it itself): +0x60 depth of field, +0x44 lens flare, 0 = off (+0x5C next to them is bloom). It
// compares them with the chain's (+0x2924, +0x2928) and rebuilds what depends on them on a change, as
// after a change in the settings (depth of field: all render targets of the chain, a short hitch when
// VR starts or stops). So the block is changed, for the display planes' chains ("Primary") only, and
// the player's settings stay untouched. (The chain's own fields must not be changed behind its back:
// its shaders and buffers are built for them.)

#include "engineview.h"
#include "config.h"
#include "display.h"
#include "hooks.h"
#include "log.h"
#include "xr.h"

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

std::atomic<bool> g_vr{false};

unsigned long long Rva(const void* p) { return (unsigned long long)((const BYTE*)p - (BYTE*)GetModuleHandleW(nullptr)); }

bool InstallAoFix(bool final)
{
    // from mov rax,[rsp+40h] (the projection) to the 14 bytes replaced: mov eax,[r9+8]; mov [rcx+38h],eax;
    // mov eax,[r9+10h]; mov [rcx+3Ch],eax
    constexpr size_t kPatch = 0x769934 - 0x769896, kPatchSize = 14;
    BYTE* p = FindTextPattern(
        "48 8B 44 24 40 F3 0F 5E E8 66 41 0F 6E C0 0F 5B C0 F3 0F 11 69 08 F3 0F 5E C8 F3 0F 11 49 0C F3 0F 10 50 38 "
        "F3 0F 10 48 28 0F 28 F2 0F 28 C1 0F 57 F4 F3 0F 59 C2 0F 2F 05 ?? ?? ?? ?? 76 03 0F 57 CC F3 0F 11 49 14 "
        "0F 28 D3 F3 0F 11 71 10 F3 0F 5E 10 F3 0F 5E 58 14 F3 0F 11 51 18 0F 28 CA F3 0F 58 CA F3 0F 11 59 1C "
        "F3 0F 11 59 2C 0F 28 C3 F3 0F 59 05 ?? ?? ?? ?? 0F 57 D4 F3 0F 11 51 28 F3 0F 11 49 20 F3 0F 11 41 24 "
        "F3 0F 59 41 0C F3 0F 59 CD F3 0F 11 41 34 F3 0F 11 49 30 41 8B 41 08 89 41 38 41 8B 41 10 89 41 3C");
    if (!p) {
        if (final) Log("engine view: XeGTAO constants not found (game version changed?); ambient occlusion needs symmetricFrustum=1");
        return false;
    }
    p += kPatch;
    static const BYTE kFix[] = {
        0xF3, 0x0F, 0x10, 0x40, 0x20,  // movss xmm0,[rax+20h]   m20
        0xF3, 0x0F, 0x59, 0x41, 0x18,  // mulss xmm0,[rcx+18h]   * 1/m00
        0xF3, 0x0F, 0x58, 0x41, 0x28,  // addss xmm0,[rcx+28h]
        0xF3, 0x0F, 0x11, 0x41, 0x28,  // movss [rcx+28h],xmm0   NDCToViewAdd.x
        0xF3, 0x0F, 0x10, 0x40, 0x24,  // movss xmm0,[rax+24h]   m21
        0xF3, 0x0F, 0x59, 0x41, 0x1C,  // mulss xmm0,[rcx+1Ch]   * 1/m11
        0xF3, 0x0F, 0x58, 0x41, 0x2C,  // addss xmm0,[rcx+2Ch]
        0xF3, 0x0F, 0x11, 0x41, 0x2C,  // movss [rcx+2Ch],xmm0   NDCToViewAdd.y
    };
    BYTE jmp[14] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0] ; dq target (no register changes)
    BYTE* stub = (BYTE*)VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!stub) return false;
    memcpy(stub, kFix, sizeof(kFix));
    memcpy(stub + sizeof(kFix), p, kPatchSize);
    BYTE* back = p + kPatchSize;
    memcpy(jmp + 6, &back, 8);
    memcpy(stub + sizeof(kFix) + kPatchSize, jmp, sizeof(jmp));
    DWORD old;
    bool ok = VirtualProtect(stub, 4096, PAGE_EXECUTE_READ, &old) && VirtualProtect(p, kPatchSize, PAGE_EXECUTE_READWRITE, &old);
    if (ok) {
        FlushInstructionCache(GetCurrentProcess(), stub, 4096);
        memcpy(jmp + 6, &stub, 8);
        memcpy(p, jmp, sizeof(jmp));
        VirtualProtect(p, kPatchSize, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, kPatchSize);
    } else {
        VirtualFree(stub, 0, MEM_RELEASE);
    }
    Log("engine view: XeGTAO projection fix at exe+%llx %s (it matters with symmetricFrustum=0)", Rva(p), ok ? "installed" : "FAILED");
    return ok;
}

using PFN_PostSetup = uintptr_t (*)(BYTE*, void*, void*, void*, void*, BYTE*, const char*);
PFN_PostSetup o_PostSetup = nullptr;
constexpr uint32_t kCfgLensFlare = 0x44, kCfgDof = 0x60;

uintptr_t Hook_PostSetup(BYTE* chain, void* a2, void* a3, void* a4, void* a5, BYTE* cfg, const char* name)
{
    if (cfg && name && strcmp(name, "Primary") == 0 && g_vr.load(std::memory_order_relaxed)) {
        auto dof = (uint32_t*)(cfg + kCfgDof), flare = (uint32_t*)(cfg + kCfgLensFlare);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true))
            Log("engine view: post-processing in VR: depth of field quality %u -> %u, lens flare quality %u -> %u", *dof,
                g_config.depthOfField ? *dof : 0, *flare, g_config.lensFlare ? *flare : 0);
        if (!g_config.depthOfField) *dof = 0;
        if (!g_config.lensFlare) *flare = 0;
    }
    return o_PostSetup(chain, a2, a3, a4, a5, cfg, name);
}

bool InstallPostEffects(bool final)
{
    // mov [rsp+18h],rbx; mov [rsp+20h],r9; push rbp/rsi/rdi/r12/r13/r14/r15; lea rbp,[rsp-100h]; sub rsp,200h
    BYTE* fn = FindTextPattern("48 89 5C 24 18 4C 89 4C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 00 FF FF FF "
                               "48 81 EC 00 02 00 00");
    // mov eax,[r12+44h]; cmp [r15+2928h],eax and mov r8d,[r12+60h]; cmp r8d,[r15+2924h]
    static const BYTE kFlare[] = {0x41, 0x8B, 0x44, 0x24, 0x44, 0x41, 0x39, 0x87, 0x28, 0x29, 0x00, 0x00};
    static const BYTE kDof[] = {0x45, 0x8B, 0x44, 0x24, 0x60, 0x45, 0x3B, 0x87, 0x24, 0x29, 0x00, 0x00};
    // mov r12,[rbp+168h] (the 6th argument: config); mov rax,[rbp+170h] (the 7th: name)
    static const BYTE kArgs[] = {0x4C, 0x8B, 0xA5, 0x68, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x85, 0x70, 0x01, 0x00, 0x00};
    if (!fn || fn[-1] != 0xCC || memcmp(fn + 0x3E, kArgs, sizeof(kArgs)) != 0 ||
        memcmp(fn + 0x1986, kFlare, sizeof(kFlare)) != 0 || memcmp(fn + 0x19AE, kDof, sizeof(kDof)) != 0) {
        if (final) Log("engine view: post-processing setup not found (game version changed?); depth of field and lens flare as in the game's settings");
        return false;
    }
    void* tramp = MakeTrampoline(fn, 12);  // the two movs, push rbp, push rsi
    if (!tramp) return false;
    o_PostSetup = (PFN_PostSetup)tramp;
    const bool ok = WriteJump(fn, (void*)Hook_PostSetup);
    Log("engine view: post-processing setup at exe+%llx hooked %s (in VR: depthOfField=%d lensFlare=%d)", Rva(fn),
        ok ? "ok" : "FAILED", g_config.depthOfField, g_config.lensFlare);
    return ok;
}

} // namespace

void InstallEngineView(bool final)
{
    if (!final && g_config.deferPatches) return;
    static bool ao = false, post = false;
    if (!ao && g_config.aoProjectionFix) ao = InstallAoFix(final);
    if (!post && (!g_config.depthOfField || !g_config.lensFlare)) post = InstallPostEffects(final);
}

void UpdateEngineView() { g_vr.store(vr::IsRunning(), std::memory_order_relaxed); }

bool EngineViewVr() { return g_vr.load(std::memory_order_relaxed); }
