// Per-pass GPU profile (passProfile=1). Static RE, rvas of build 6b03781c:
//  - The engine has its own GPU profiler: 59 named scopes ("Z Pre Pass", "Shading Pass", "DLSS", ...).
//    Its begin (0x122D60) and end (0x122F30, also inlined) call two virtual functions of the render context
//    they record into: +0xE0 (context, name) and +0xE8 (context). They are debug markers; a few more places
//    call them directly ("Filter Passes", ...). In the D3D12 context's vtable (0xF90F98) both slots hold
//    the same empty function, so replacing the two pointers sees every scope with the context it records into,
//    on any thread, without changing code.
//  - The context holds its open ID3D12GraphicsCommandList at +0xFB8, null until something is recorded. Its
//    timestamp function (+0x138, 0x238450) opens the list first and returns at once if the query object's
//    field +8 is not 0: called with such an object it only opens the list.
//  - The pass state renderer (0x636AD0; state = pass element + 0x630) renders one view: hooked to know
//    which display plane (or other view) a scope belongs to. Scopes outside it (shadow maps, sky, probes,
//    ...) are not tied to a plane.
// Timestamps go to a ring of per-frame slots. A slot is resolved on the game queue kResolveDelay presents
// later (its lists, also those of a compute queue, were submitted long before) and read when a fence says
// so. Nothing waits: a frame whose slot is still busy is not measured.
#include "passprofile.h"
#include "config.h"
#include "display.h"
#include "hooks.h"
#include "log.h"
#include "profile.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace passprof {
namespace {

constexpr uint32_t kSlots = 10;           // frames in flight
constexpr uint32_t kResolveDelay = 3;     // presents between a frame's end and its resolve
constexpr uint32_t kScopes = 2048;        // per frame
constexpr uint32_t kQueries = kScopes * 2 + 1;  // per frame: begin and end of each scope, frame end
constexpr uint32_t kStateOffset = 0x630;  // pass state in a pass element
constexpr double   kLogSeconds = 10.0;
constexpr int      kTop = 25;

struct Scope {
    char     name[44];
    char     view[20];            // "plane 0", ..., "" = outside a view
    bool     inner;               // begun inside another scope of its context (compute; else from the times)
    UINT64   last;                // begin time this entry had when it was read before
    bool     compute;
    std::atomic<bool> done;       // both timestamps recorded
};

struct Slot {
    std::atomic<uint32_t> count{0};
    uint64_t frame = 0;           // EndFrame count when it ended
    enum { kFree, kRecording, kEnded, kResolved } state = kFree;
    uint32_t resolved = 0;        // scopes in the readback buffer
    UINT64   fence = 0;           // resolve submitted with this value
    Scope*   scopes = nullptr;
    ID3D12CommandAllocator*    alloc = nullptr;  // for the list submitted at this frame's end
    ID3D12GraphicsCommandList* list = nullptr;
    UINT64   allocFence = 0;
};

// A begun scope of this thread. slot null = not measured (kept so that the ends still match).
struct Open { void* ctx; Slot* slot; uint32_t index; uint64_t frame; };

struct Agg {
    double total = 0, cur = 0;
    uint64_t calls = 0;
    std::vector<float> frames;    // ms of each frame it ran in
    bool compute = false, nested = false, view = false, touched = false;
};

std::atomic<bool>     g_hooked{false};
std::atomic<bool>     g_ready{false};
std::atomic<Slot*>    g_cur{nullptr};
std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_overflow{0}, g_noList{0}, g_copy{0};
std::mutex            g_mtx;              // everything below, EndFrame / Init / Disable
bool                  g_bound = false;
ID3D12CommandQueue*   g_queue = nullptr;
ID3D12QueryHeap*      g_heap = nullptr;
ID3D12Resource*       g_readback = nullptr;
ID3D12Fence*          g_fence = nullptr;
UINT64                g_fenceValue = 0, g_freq = 0;
Slot                  g_slots[kSlots];
UINT64                g_lastFrameEnd = 0;
uint64_t              g_lastFrameRead = 0;

std::map<std::string, Agg> g_agg;
uint64_t              g_frames = 0, g_skipped = 0, g_bad = 0;
double                g_sumCovered = 0, g_sumSpan = 0, g_sumAsync = 0;
prof::Totals          g_prof0;
LARGE_INTEGER         g_logStart = {};
int                   g_planeWindows = 0;  // tables logged since two planes were first seen

uint32_t g_listOff = 0;
using PFN_Timestamp = void (*)(void* ctx, void* query);
using PFN_RenderState = void (*)(BYTE* state, void* node, void* a3, uint8_t recorded);
PFN_RenderState g_oRenderState = nullptr;
const BYTE* g_settings = nullptr;         // the engine's scalability settings

struct PassName { const void* elem; char name[20]; };
std::vector<PassName> g_names;
SRWLOCK g_namesLock = SRWLOCK_INIT;
std::atomic<int> g_dumpPasses{-1};        // -1 not yet, n = frames left whose pass lists are logged

thread_local std::vector<Open> t_open;
thread_local char t_view[20] = "";

uint64_t Rva(const void* p) { return (uint64_t)((const BYTE*)p - (const BYTE*)GetModuleHandleW(nullptr)); }

template <size_t N> void Copy(char (&d)[N], const char* s) { strncpy_s(d, s ? s : "", _TRUNCATE); }

// The context's open command list; opens one the way the engine's own timestamps do.
ID3D12GraphicsCommandList* List(BYTE* ctx)
{
    auto list = *(ID3D12GraphicsCommandList**)(ctx + g_listOff);
    if (!list) {
        alignas(8) BYTE skip[0x40] = {};  // query object: +8 not 0 = record nothing
        skip[8] = 1;
        ((PFN_Timestamp)(*(void***)ctx)[0x138 / 8])(ctx, skip);
        list = *(ID3D12GraphicsCommandList**)(ctx + g_listOff);
    }
    return list;
}

UINT QueryBase(const Slot* s) { return (UINT)(s - g_slots) * kQueries; }

void Hook_Push(BYTE* ctx, const char* name)
{
    if (!g_ready.load(std::memory_order_acquire)) return;
    const uint64_t frame = g_frame.load(std::memory_order_relaxed);
    // scopes that never ended (early outs of the engine, or the profiler was off) don't pile up
    if (!t_open.empty() && t_open.front().frame + 2 < frame)
        t_open.erase(std::remove_if(t_open.begin(), t_open.end(), [&](const Open& p) { return p.frame + 2 < frame; }),
                     t_open.end());
    Open o = {ctx, nullptr, 0, frame};
    Slot* s = g_cur.load(std::memory_order_acquire);
    ID3D12GraphicsCommandList* list = s ? List(ctx) : nullptr;
    if (s && !list) g_noList++;
    if (list) {
        const D3D12_COMMAND_LIST_TYPE type = list->GetType();
        if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) {
            g_copy++;  // copy queues need a query heap of their own
        } else {
            const uint32_t i = s->count.fetch_add(1, std::memory_order_relaxed);
            if (i >= kScopes) {
                g_overflow++;
            } else {
                Scope& sc = s->scopes[i];
                sc.done.store(false, std::memory_order_relaxed);
                Copy(sc.name, name);
                Copy(sc.view, t_view);
                sc.compute = type == D3D12_COMMAND_LIST_TYPE_COMPUTE;
                sc.inner = false;
                for (const Open& p : t_open) sc.inner |= p.ctx == ctx && p.frame == frame;
                list->EndQuery(g_heap, D3D12_QUERY_TYPE_TIMESTAMP, QueryBase(s) + i * 2);
                o.slot = s;
                o.index = i;
            }
        }
    }
    t_open.push_back(o);
}

void Hook_Pop(BYTE* ctx)
{
    if (t_open.empty()) return;
    size_t i = t_open.size();
    while (i > 0 && t_open[i - 1].ctx != ctx) i--;
    if (!i) return;
    const Open o = t_open[i - 1];
    t_open.erase(t_open.begin() + (i - 1));
    // the frame ended inside the scope: its slot may be in use again
    if (!o.slot || !g_ready.load(std::memory_order_acquire) || g_cur.load(std::memory_order_acquire) != o.slot ||
        g_frame.load(std::memory_order_relaxed) != o.frame)
        return;
    ID3D12GraphicsCommandList* list = List(ctx);
    if (!list) return;
    Scope& sc = o.slot->scopes[o.index];
    if ((list->GetType() == D3D12_COMMAND_LIST_TYPE_COMPUTE) != sc.compute) return;
    list->EndQuery(g_heap, D3D12_QUERY_TYPE_TIMESTAMP, QueryBase(o.slot) + o.index * 2 + 1);
    sc.done.store(true, std::memory_order_release);
}

// One view's sub-passes in the order they are rendered: helps to tell what "Z Pre Pass #2" is (one without
// shapes has no scope, so the numbers can be lower than the position here).
void DumpPass(const BYTE* state, bool recorded)
{
    const BYTE* b = *(const BYTE* const*)(state + 0x38);
    const BYTE* e = *(const BYTE* const*)(state + 0x40);
    Log("pass profile: view '%s' renders %d sub-passes%s:", t_view, b ? (int)((e - b) / 0x390) : 0,
        recorded ? " (recorded on several threads)" : "");
    int n = 0;
    for (; b && b < e && n < 48; b += 0x390, n++) {
        const int kind = *(const int*)b;
        if (kind != 0 && kind != 1) {  // no shapes: shadow mask, resolves, ...
            Log("  %2d: step %d", n, kind);
            continue;
        }
        const char* name = *(const uint64_t*)(b + 0x168) > 15 ? *(const char* const*)(b + 0x150) : (const char*)(b + 0x150);
        Log("  %2d: step %d, queue type %d, engine scope %d, '%.60s'", n, kind, *(const int*)(b + 0x44),
            *(const int*)(b + 0x148), name ? name : "");
    }
}

void Hook_RenderState(BYTE* state, void* node, void* a3, uint8_t recorded)
{
    if (!g_ready.load(std::memory_order_acquire)) return g_oRenderState(state, node, a3, recorded);
    char before[20];
    Copy(before, t_view);
    Copy(t_view, "other view");
    AcquireSRWLockShared(&g_namesLock);
    for (const PassName& p : g_names)
        if (p.elem == state - kStateOffset) Copy(t_view, p.name);
    ReleaseSRWLockShared(&g_namesLock);
    if (g_dumpPasses.load(std::memory_order_relaxed) == 1) DumpPass(state, recorded != 0);
    g_oRenderState(state, node, a3, recorded);
    Copy(t_view, before);
}

bool SetPointer(void** slot, void* value)
{
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

double Ms(UINT64 ticks) { return (double)ticks * 1000.0 / (double)g_freq; }

void Reset()
{
    g_agg.clear();
    g_frames = g_skipped = g_bad = 0;
    g_sumCovered = g_sumSpan = g_sumAsync = 0;
    g_overflow = g_noList = g_copy = 0;
    g_prof0 = prof::GetTotals();
    QueryPerformanceCounter(&g_logStart);
}

// What is fixed for the session: shadow map settings, what runs per plane and what once.
void LogInfo()
{
    if (g_settings)
        Log("pass profile: engine shadowMapSize %d, shadow map scale %.2f (cascades / shadow lights: the number of "
            "'Shadow Map Renderer' passes per frame below)", *(const int*)(g_settings + 0x240), *(const float*)(g_settings + 0x234));
    else
        Log("pass profile: shadow map settings not found");
    std::string once, plane, other;
    for (const auto& [key, a] : g_agg) {
        if (a.nested) continue;
        char b[96];
        snprintf(b, sizeof(b), "%s%s (%.1f)", a.compute ? "async " : "", key.c_str(), (double)a.calls / (double)g_frames);
        std::string& s = !a.view ? once : key.find("plane ") != std::string::npos ? plane : other;
        s += (s.empty() ? "" : "; ") + std::string(b);
    }
    // (Log cuts long lines)
    const char* titles[] = {"outside a view", "per display plane", "in other views"};
    const std::string* lists[] = {&once, &plane, &other};
    for (int i = 0; i < 3; i++)
        for (size_t p = 0; p < lists[i]->size(); p += 400)
            Log("pass profile: %s (passes per frame): %.400s", titles[i], lists[i]->c_str() + p);
}

double Percentile95(Agg& a)
{
    std::sort(a.frames.begin(), a.frames.end());
    const int64_t zeros = (int64_t)(g_frames - a.frames.size());  // frames without it count as 0
    const int64_t i = (int64_t)(0.95 * (double)(g_frames - 1) + 0.5) - zeros;
    return i < 0 || a.frames.empty() ? 0.0 : a.frames[(size_t)i];
}

void LogWindow()
{
    if (!g_frames) {
        Log("pass profile: no frame measured in the last 10 s (%llu skipped)", (unsigned long long)g_skipped);
        return;
    }
    const double n = (double)g_frames;
    std::vector<std::pair<const std::string*, Agg*>> v;
    double sum = 0;
    for (auto& [key, a] : g_agg) {
        v.push_back({&key, &a});
        if (!a.nested && !a.compute) sum += a.total / n;
    }
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second->total > y.second->total; });
    const double span = g_sumSpan / n, covered = g_sumCovered / n;
    Log("pass profile: %llu frames: frame %.2f ms (first pass to Present), passes %.2f ms, not in any pass %.2f ms, async compute %.2f ms (overlaps, not in the sum)",
        (unsigned long long)g_frames, span, sum, span - covered, g_sumAsync / n);
    const prof::Totals t = prof::GetTotals();
    if (t.samples > g_prof0.samples) {
        const double game = (t.gpuFrame - g_prof0.gpuFrame) / (double)(t.samples - g_prof0.samples);
        Log("pass profile: whole game GPU frame (profile=1) %.2f ms, of it not in any pass %.2f ms", game, game - covered);
    }
    Log("pass profile:   avg ms  p95 ms  /frame  pass (* = inside another pass, not in the sum; #n = n-th of that name in the view this frame, steps without shapes are not counted; passes recorded on other threads are summed)");
    for (int i = 0; i < (int)v.size() && i < kTop; i++) {
        Agg& a = *v[i].second;
        Log("pass profile:  %7.3f %7.3f %7.1f  %s%s%s", a.total / n, Percentile95(a), (double)a.calls / n,
            a.compute ? "async " : "", v[i].first->c_str(), a.nested ? " *" : "");
    }
    const uint64_t over = g_overflow, noList = g_noList, copy = g_copy;
    if (g_skipped || g_bad || over || noList || copy)
        Log("pass profile: not measured: %llu frames (results still pending), %llu passes over the limit of %u per frame, "
            "%llu on copy queues, %llu without a command list, %llu with unusable times",
            (unsigned long long)g_skipped, (unsigned long long)over, kScopes, (unsigned long long)copy,
            (unsigned long long)noList, (unsigned long long)g_bad);
}

void ReadSlot(Slot& s)
{
    const SIZE_T base = (SIZE_T)QueryBase(&s) * 8;
    D3D12_RANGE range = {base, base + kQueries * 8}, none = {0, 0};
    void* map = nullptr;
    if (FAILED(g_readback->Map(0, &range, &map))) return;
    const UINT64* t = (const UINT64*)((const BYTE*)map + base);
    const UINT64 end = t[kScopes * 2];
    // a slot skipped in between: this frame's start is then only known from its first pass
    const UINT64 prevEnd = g_lastFrameRead + 1 == s.frame ? g_lastFrameEnd : 0;
    struct Item { UINT64 a, b; const Scope* sc; uint32_t index; std::string name; };
    std::vector<Item> items;
    std::map<std::string, uint32_t> seen;
    for (uint32_t i = 0; i < s.resolved; i++) {
        Scope& sc = s.scopes[i];
        // the same scope several times in a view: numbered in recording order, also if one is dropped below
        std::string name = sc.name;
        if (sc.view[0]) {
            const uint32_t k = ++seen[std::string(sc.view) + name];
            if (k > 1) name += " #" + std::to_string(k);
        }
        if (!sc.done.load(std::memory_order_acquire)) continue;
        const UINT64 t0 = t[i * 2], t1 = t[i * 2 + 1];
        const bool stale = t0 == sc.last;  // never executed: the ring's older value
        sc.last = t0;
        // (a compute queue's times are taken as they are: its clock may differ)
        if (!t0 || stale || t1 < t0 || Ms(t1 - t0) > 1000.0 || (!sc.compute && (t1 > end || t0 < g_lastFrameEnd))) {
            g_bad++;
            continue;
        }
        items.push_back({t0, t1, &sc, i, std::move(name)});
    }
    // Nesting from the times: work recorded on other threads and contexts runs inside a scope of the render
    // thread. Outer scopes first; the view of an inner one without a view is that of the outermost scope around it.
    std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) {
        if (x.a != y.a) return x.a < y.a;
        const bool emptyX = x.b == x.a, emptyY = y.b == y.a;  // an empty pass right before a longer one: not inside it
        if (emptyX != emptyY) return emptyX;
        return x.b != y.b ? x.b > y.b : x.index < y.index;
    });
    UINT64 first = 0, at = 0;
    double covered = 0, async = 0;
    const Item* outer = nullptr;  // the last graphics scope that is not inside another
    for (const Item& it : items) {
        const Scope& sc = *it.sc;
        const double ms = Ms(it.b - it.a);
        const bool nested = sc.compute ? sc.inner : outer && it.a < outer->b && it.b <= outer->b;
        const char* view = sc.view[0] || sc.compute || !nested ? sc.view : outer->sc->view;
        std::string key = std::string(view) + (view[0] ? ": " : "") + it.name;
        if (sc.compute) key += " [compute]";
        if (nested) key += " [nested]";
        Agg& g = g_agg[key];
        g.compute = sc.compute;
        g.nested = nested;
        g.view = view[0] != 0;
        g.calls++;
        g.cur += ms;
        g.touched = true;
        if (nested) continue;
        if (sc.compute) {
            async += ms;
            continue;
        }
        outer = &it;
        if (!first) first = it.a;
        if (it.b > at) covered += Ms(it.b - (it.a > at ? it.a : at)), at = it.b;
    }
    g_readback->Unmap(0, &none);
    for (auto& [key, g] : g_agg)
        if (g.touched) {
            g.total += g.cur;
            g.frames.push_back((float)g.cur);
            g.cur = 0;
            g.touched = false;
        }
    const UINT64 start = first > prevEnd ? first : prevEnd;
    g_sumSpan += first && end > start ? Ms(end - start) : 0.0;
    g_sumCovered += covered;
    g_sumAsync += async;
    g_frames++;
    g_lastFrameEnd = end;
    g_lastFrameRead = s.frame;
}

void Fail(const char* what)
{
    g_ready = false;
    g_cur = nullptr;
    Log("pass profile: %s failed; off for the rest of the session", what);
}

} // namespace

void Install()
{
    static bool done = false;
    if (done || !g_config.passProfile) return;
    done = true;
    BYTE* mod = (BYTE*)GetModuleHandleW(nullptr);
    auto nt = (IMAGE_NT_HEADERS*)(mod + ((IMAGE_DOS_HEADER*)mod)->e_lfanew);
    BYTE *text = nullptr, *textEnd = nullptr, *rdata = nullptr, *rdataEnd = nullptr;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++) {
        BYTE* b = mod + sec->VirtualAddress;
        if (!memcmp(sec->Name, ".text\0", 6)) text = b, textEnd = b + sec->Misc.VirtualSize;
        if (!memcmp(sec->Name, ".rdata\0", 7)) rdata = b, rdataEnd = b + sec->Misc.VirtualSize;
    }
    // the D3D12 context's timestamp function: mov [rsp+8],rbx; push rdi; sub rsp,20h; mov r11,[rcx+list];
    // mov rdi,rdx; mov rbx,rcx; test r11,r11; jne +3Bh; mov rax,[rcx+0FA8h]; test rax,rax; jne
    BYTE* stamp = FindTextPattern("48 89 5C 24 08 57 48 83 EC 20 4C 8B 99 ?? ?? 00 00 48 8B FA 48 8B D9 4D 85 DB 75 3B "
                                  "48 8B 81 ?? ?? 00 00 48 85 C0 75");
    // at +50h: mov [rbx+list],rax; cmp dword [rdi+8],0; jne +7Dh (to: mov rbx,[rsp+30h]; add rsp,20h; pop rdi; ret)
    static const BYTE kSkip[] = {0x83, 0x7F, 0x08, 0x00, 0x75, 0x7D};
    static const BYTE kRet[] = {0x48, 0x8B, 0x5C, 0x24, 0x30, 0x48, 0x83, 0xC4, 0x20, 0x5F, 0xC3};
    // in the GPU scope's begin, the marker call: test ebp,ebp; je; mov rax,[r8]; mov rcx,r8; call [rax+0E0h]
    BYTE* begin = FindTextPattern("85 ED 74 ?? 49 8B 00 49 8B C8 FF 90 E0 00 00 00");
    static const BYTE kName[] = {0x49, 0x8B, 0x14, 0x0F, 0x49, 0x8D, 0x3C, 0x0F, 0x48, 0x85, 0xD2};  // mov rdx,[r15+rcx] (name)
    // the pass state renderer: mov rax,rsp; mov [rax+20h],rbx; push rbp/rsi/rdi/r12/r13/r14 (16 bytes, relocated
    // as is); push r15; lea rbp,[rax-1F8h]; sub rsp,2C0h
    BYTE* render = FindTextPattern("48 8B C4 48 89 58 20 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 08 FE FF FF "
                                   "48 81 EC C0 02 00 00");
    if (!text || !rdata || !stamp || !begin || !render || memcmp(stamp + 0x57, kSkip, sizeof(kSkip)) != 0 ||
        memcmp(stamp + 0xDA, kRet, sizeof(kRet)) != 0 || memcmp(begin - 0x11, kName, sizeof(kName)) != 0) {
        Log("pass profile: engine code not found (game version changed?: timestamp %d, scope %d, renderer %d); off",
            stamp != nullptr, begin != nullptr, render != nullptr);
        return;
    }
    g_listOff = *(const uint32_t*)(stamp + 13);
    // the one vtable that holds it at +0x138
    void** vt = nullptr;
    int found = 0;
    for (BYTE* p = rdata; p + 8 <= rdataEnd; p += 8)
        if (*(BYTE**)p == stamp) found++, vt = (void**)(p - 0x138);
    if (found != 1 || (BYTE*)vt < rdata || g_listOff != 0xFB8 || *(const uint32_t*)(stamp + 0x53) != g_listOff) {
        Log("pass profile: unknown render context (%d tables, list at +0x%x); off", found, g_listOff);
        return;
    }
    BYTE *push = (BYTE*)vt[0xE0 / 8], *pop = (BYTE*)vt[0xE8 / 8];
    const bool empty = push == pop && push >= text && push + 3 <= textEnd && (push[0] == 0xC3 || !memcmp(push, "\xC2\0\0", 3));
    if (!empty) {
        Log("pass profile: the render context's marker functions (exe+%llx, exe+%llx) are not empty; off",
            (unsigned long long)Rva(push), (unsigned long long)Rva(pop));
        return;
    }
    // in getShadowMapSize: call settings; mov ebx,[rax+240h]; call settings
    // settings ends with lea rax,[object]; add rsp,28h; ret. Only for the log.
    BYTE* get = FindTextPattern("E8 ?? ?? ?? ?? 8B 98 40 02 00 00 E8 ?? ?? ?? ??");
    if (get) {
        BYTE* fn = get + 5 + *(const int32_t*)(get + 1);
        BYTE* fn2 = get + 16 + *(const int32_t*)(get + 12);
        static const BYTE kEnd[] = {0x48, 0x83, 0xC4, 0x28, 0xC3};
        if (fn == fn2 && fn >= text && fn + 0x5F <= textEnd && !memcmp(fn + 0x53, "\x48\x8D\x05", 3) &&
            !memcmp(fn + 0x5A, kEnd, sizeof(kEnd))) {
            const BYTE* obj = fn + 0x5A + *(const int32_t*)(fn + 0x56);
            if (obj >= mod && obj + 0x400 <= mod + nt->OptionalHeader.SizeOfImage) g_settings = obj;
        }
    }
    void* tramp = MakeTrampoline(render, 16);
    if (!tramp) {
        Log("pass profile: no memory for the hook; off");
        return;
    }
    g_oRenderState = (PFN_RenderState)tramp;
    // the pointers first: they can be put back (the hooks do nothing until Init)
    if (!SetPointer(&vt[0xE8 / 8], (void*)Hook_Pop) || !SetPointer(&vt[0xE0 / 8], (void*)Hook_Push) ||
        !WriteJump(render, (void*)Hook_RenderState)) {
        SetPointer(&vt[0xE0 / 8], push);
        SetPointer(&vt[0xE8 / 8], pop);
        Log("pass profile: the engine could not be hooked; off");
        return;
    }
    g_hooked = true;
    Log("pass profile: hooked (render context table exe+%llx, pass renderer exe+%llx)", (unsigned long long)Rva(vt),
        (unsigned long long)Rva(render));
}

void Init(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (!g_hooked) return;
    std::lock_guard<std::mutex> lock(g_mtx);
    if (g_bound) return;
    g_bound = true;
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * kQueries, 0};
    D3D12_HEAP_PROPERTIES hp = {D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)kSlots * kQueries * 8;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(queue->GetTimestampFrequency(&g_freq)) || !g_freq ||
        FAILED(device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_heap))) ||
        FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&g_readback))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        return Fail("creating the queries");
    for (Slot& s : g_slots) {
        s.scopes = new Scope[kScopes]();
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.alloc, nullptr, IID_PPV_ARGS(&s.list))))
            return Fail("creating the command lists");
        s.list->Close();
    }
    queue->AddRef();
    g_queue = queue;
    Reset();
    g_slots[0].state = Slot::kRecording;
    g_cur = &g_slots[0];
    g_ready.store(true, std::memory_order_release);
    Log("pass profile: measuring, a table every 10 s; what runs per plane and what once is listed after the first ones in VR");
}

// The objects are kept (leaked): recorded lists and the old queue may still use them.
void Disable()
{
    std::lock_guard<std::mutex> lock(g_mtx);
    g_bound = true;
    if (!g_ready) return;
    g_ready = false;
    g_cur = nullptr;
    Log("pass profile: off for the rest of the session (the game changed its D3D12 queue)");
}

void NotePass(const void* elem, uint32_t id, const char* name)
{
    if (!g_hooked) return;
    PassName n = {elem, ""};
    unsigned plane;
    if (name && sscanf_s(name, "Render display plane %u", &plane) == 1) {
        snprintf(n.name, sizeof(n.name), "plane %u", plane);
        if (plane == 1 && g_dumpPasses == -1) g_dumpPasses = 2;  // the next whole frame's passes are logged
    } else if (name && name[0]) {
        Copy(n.name, name);
    } else {
        snprintf(n.name, sizeof(n.name), "view %x", id);
    }
    AcquireSRWLockExclusive(&g_namesLock);
    bool known = false;
    for (PassName& p : g_names)
        if (p.elem == elem) p = n, known = true;
    if (!known) {
        if (g_names.size() >= 256) g_names.clear();  // (elements of graphs that are gone)
        g_names.push_back(n);
    }
    ReleaseSRWLockExclusive(&g_namesLock);
}

void EndFrame()
{
    if (!g_ready) return;
    std::lock_guard<std::mutex> lock(g_mtx);
    if (!g_ready) return;
    const uint64_t frame = g_frame;
    if (g_dumpPasses > 0) g_dumpPasses--;

    const UINT64 gpuDone = g_fence->GetCompletedValue();
    if (gpuDone == UINT64_MAX) return Fail("the GPU device");  // removed

    // read what has arrived, oldest first
    for (;;) {
        Slot* oldest = nullptr;
        for (Slot& s : g_slots)
            if (s.state == Slot::kResolved && (!oldest || s.frame < oldest->frame)) oldest = &s;
        if (!oldest || oldest->fence > gpuDone) break;
        ReadSlot(*oldest);
        oldest->state = Slot::kFree;
    }

    Slot* cur = g_cur;
    g_cur = nullptr;  // scopes that begin now belong to no frame until the next slot is set
    if (cur) {
        if (cur->allocFence > gpuDone || FAILED(cur->alloc->Reset()) || FAILED(cur->list->Reset(cur->alloc, nullptr)))
            return Fail("the command list");  // (a slot is only reused after its fence: cannot be pending)
        cur->list->EndQuery(g_heap, D3D12_QUERY_TYPE_TIMESTAMP, QueryBase(cur) + kScopes * 2);
        cur->frame = frame;
        cur->state = Slot::kEnded;
        std::vector<Slot*> resolve;
        for (Slot& s : g_slots) {
            if (s.state != Slot::kEnded || s.frame + kResolveDelay > frame) continue;
            const uint32_t n = (std::min)(s.count.load(), kScopes);
            // only queries that were written: runs of finished scopes
            for (uint32_t i = 0; i < n;) {
                if (!s.scopes[i].done.load(std::memory_order_acquire)) { i++; continue; }
                uint32_t e = i;
                while (e < n && s.scopes[e].done.load(std::memory_order_acquire)) e++;
                cur->list->ResolveQueryData(g_heap, D3D12_QUERY_TYPE_TIMESTAMP, QueryBase(&s) + i * 2, (e - i) * 2,
                                            g_readback, (UINT64)(QueryBase(&s) + i * 2) * 8);
                i = e;
            }
            const UINT endQuery = QueryBase(&s) + kScopes * 2;
            cur->list->ResolveQueryData(g_heap, D3D12_QUERY_TYPE_TIMESTAMP, endQuery, 1, g_readback, (UINT64)endQuery * 8);
            s.resolved = n;
            resolve.push_back(&s);
        }
        if (FAILED(cur->list->Close())) return Fail("recording");
        ID3D12CommandList* lists[] = {cur->list};
        prof::MarkOurs(true);  // not the game's work
        g_queue->ExecuteCommandLists(1, lists);
        const HRESULT hr = g_queue->Signal(g_fence, ++g_fenceValue);
        prof::MarkOurs(false);
        if (FAILED(hr)) return Fail("the fence");
        cur->allocFence = g_fenceValue;
        for (Slot* s : resolve) s->fence = g_fenceValue, s->state = Slot::kResolved;
    }

    g_frame = frame + 1;
    // Slots still Ended need a later frame's list to be resolved; kSlots is larger than kResolveDelay + the
    // GPU's queue, so a free one normally exists. If not, this frame is skipped, not waited for.
    Slot* next = nullptr;
    for (Slot& s : g_slots)
        if (s.state == Slot::kFree && s.allocFence <= gpuDone) { next = &s; break; }
    if (next) {
        next->count = 0;
        next->state = Slot::kRecording;
        g_cur.store(next, std::memory_order_release);
    } else {
        g_skipped++;
    }

    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if ((double)(now.QuadPart - g_logStart.QuadPart) / (double)freq.QuadPart < kLogSeconds) return;
    LogWindow();
    // once, with the second table after two planes were first seen (the first may include flat frames)
    if (g_dumpPasses == 0 && g_frames >= 60 && g_planeWindows < 2 && ++g_planeWindows == 2) LogInfo();
    Reset();
}

} // namespace passprof
