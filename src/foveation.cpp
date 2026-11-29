#include "foveation.h"
#include "config.h"
#include "log.h"
#include "profile.h"
#include "upscaler.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

// See foveation.h for what is foveated and why. Threads: the descriptor, binding and viewport hooks
// run on any thread that records the game's command lists (render-graph workers), the queue hook on
// any thread that submits; everything else runs on the render thread (swap chain creation, Present).
// The hooks read descriptor views (under an SRW lock), the published shading-rate images and a few
// atomics, and keep per-command-list state in a lock-free table (a list is recorded by one thread
// at a time, so its entry needs no lock).

namespace {

// vtable slots (Windows SDK 10.0.26100 d3d12.h: ID3D12DeviceVtbl, ID3D12GraphicsCommandList5Vtbl,
// ID3D12CommandQueueVtbl, ID3D12DescriptorHeapVtbl)
constexpr int kDevCreateDescriptorHeap = 14, kDevCreateRtv = 20, kDevCreateDsv = 21, kDevCopyDescriptors = 23,
              kDevCopyDescriptorsSimple = 24;
constexpr int kListRSSetViewports = 21, kListOMSetRenderTargets = 46, kListBeginRenderPass = 68,
              kListRSSetShadingRate = 77, kListRSSetShadingRateImage = 78;
constexpr int kQueueExecuteCommandLists = 10;
constexpr int kHeapRelease = 2;

using PFN_CreateDescriptorHeap = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using PFN_CreateRtv = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                               D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CreateDsv = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                               D3D12_CPU_DESCRIPTOR_HANDLE);
using PFN_CopyDescriptors = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                     UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                     D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_CopyDescriptorsSimple = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*,
                                                        BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_BeginRenderPass = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT,
                                                     const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
                                                     const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
using PFN_RSSetShadingRate = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, D3D12_SHADING_RATE,
                                                      const D3D12_SHADING_RATE_COMBINER*);
using PFN_RSSetShadingRateImage = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList5*, ID3D12Resource*);
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
using PFN_HeapRelease = ULONG(STDMETHODCALLTYPE*)(ID3D12DescriptorHeap*);

PFN_CreateDescriptorHeap  o_CreateDescriptorHeap = nullptr;
PFN_CreateRtv             o_CreateRtv = nullptr;
PFN_CreateDsv             o_CreateDsv = nullptr;
PFN_CopyDescriptors       o_CopyDescriptors = nullptr;
PFN_CopyDescriptorsSimple o_CopyDescriptorsSimple = nullptr;
PFN_RSSetViewports        o_RSSetViewports = nullptr;
PFN_OMSetRenderTargets    o_OMSetRenderTargets = nullptr;
PFN_BeginRenderPass       o_BeginRenderPass = nullptr;
PFN_RSSetShadingRate      o_RSSetShadingRate = nullptr;
PFN_RSSetShadingRateImage o_RSSetShadingRateImage = nullptr;
PFN_ExecuteCommandLists   o_ExecuteCommandLists = nullptr;
PFN_HeapRelease           o_HeapRelease = nullptr;

// ---------------------------------------------------------------------------------------------
// Shared state read by the hooks

std::atomic<bool>     g_on{false};       // this frame's scene passes are foveated
std::atomic<bool>     g_applied{false};  // a rate image was ever bound: lists that had one get it reset
std::atomic<bool>     g_stopped{false};  // hands off for the rest of the run (the game's own VRS, another queue, new device)
std::atomic<bool>     g_upscaler{false}; // DLSS is upscaling: only the smaller of two scene sizes is foveated
std::atomic<uint32_t> g_frameNo{1};      // +1 per Present while hooked (stamps)
std::atomic<float>    g_aspect{1.0f};    // one eye image's w / h
std::atomic<UINT>     g_eyeW{0};
std::atomic<ID3D12CommandQueue*> g_hookQueue{nullptr};  // the queue the rate images are written on
constexpr int kMaxBackbuffers = 8;
std::atomic<ID3D12Resource*> g_backbuffer[kMaxBackbuffers] = {};
std::atomic<uint32_t> g_passes{0};       // foveated binds since the last stats line

// Turns foveation off for the run from any thread (one log line); the hooks leave rendering alone.
void Stop(const char* why)
{
    if (g_stopped.exchange(true)) return;
    g_on.store(false, std::memory_order_release);
    Log("foveation: %s; foveation off for this run, rendering unchanged", why);
}

// Log-once filter: true the first time a key is seen. Lock-free once seen; at most 64 keys.
struct SeenSet {
    std::atomic<uint64_t> key[64];
    std::atomic<int>      n{0};
    std::mutex            mtx;
};
SeenSet g_seen, g_seenTargets;  // (the targets' diagnostic lines have a budget of their own)

template <class... T>
uint64_t Key(T... v)
{
    uint64_t h = 0xcbf29ce484222325ull;
    ((h = (h ^ (uint64_t)v) * 0x100000001b3ull, h ^= h >> 29), ...);
    return h | 1;
}

bool FirstTime(uint64_t key, SeenSet& set = g_seen)
{
    int n = set.n.load(std::memory_order_acquire);
    for (int i = 0; i < n; i++)
        if (set.key[i].load(std::memory_order_relaxed) == key) return false;
    if (n == (int)std::size(set.key)) return false;
    std::lock_guard<std::mutex> lock(set.mtx);
    n = set.n.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++)
        if (set.key[i].load(std::memory_order_relaxed) == key) return false;
    if (n == (int)std::size(set.key)) return false;
    set.key[n].store(key, std::memory_order_relaxed);
    set.n.store(n + 1, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Descriptor views: what each RTV / DSV descriptor (by CPU address) shows. A view's resource
// pointer is only compared, never used. Views of a descriptor heap go when the heap is released
// (or when a new heap is made at its addresses).

struct View {
    ID3D12Resource* res = nullptr;
    UINT            w = 0, h = 0;
    DXGI_FORMAT     fmt = DXGI_FORMAT_UNKNOWN;
    bool            plain = false;  // a 2D (or 2D multisampled) view of a resource with one mip and one slice
};
struct Heap {
    bool   rtv;
    SIZE_T start;
    UINT   n;
};
SRWLOCK g_viewLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, View> g_rtv, g_dsv;
std::unordered_map<void*, Heap>  g_heaps;  // live RTV / DSV heaps made since the hooks went in
UINT g_rtvInc = 0, g_dsvInc = 0;

bool Describe(ID3D12Resource* res, DXGI_FORMAT viewFmt, UINT mip, bool plainView, View& v)
{
    D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
    v.res = res;
    v.w = std::max<UINT>(1, (UINT)(d.Width >> mip));
    v.h = std::max<UINT>(1, d.Height >> mip);
    v.fmt = viewFmt != DXGI_FORMAT_UNKNOWN ? viewFmt : d.Format;
    v.plain = plainView && d.DepthOrArraySize == 1 && d.MipLevels == 1;
    return true;
}

void Store(std::unordered_map<SIZE_T, View>& m, SIZE_T at, bool ok, const View& v)
{
    AcquireSRWLockExclusive(&g_viewLock);
    if (ok) m[at] = v;
    else m.erase(at);
    ReleaseSRWLockExclusive(&g_viewLock);
}

// (under the exclusive lock)
void EraseRange(std::unordered_map<SIZE_T, View>& m, SIZE_T start, UINT n, UINT inc)
{
    if (!inc || !n || m.empty()) return;
    const SIZE_T end = start + (SIZE_T)n * inc;
    if (m.size() < n) {
        for (auto it = m.begin(); it != m.end();)
            it = it->first >= start && it->first < end ? m.erase(it) : std::next(it);
    } else {
        for (UINT i = 0; i < n; i++) m.erase(start + (SIZE_T)i * inc);
    }
}

void STDMETHODCALLTYPE Hook_CreateRtv(ID3D12Device* self, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    o_CreateRtv(self, res, desc, at);
    View v;
    bool ok = false;
    if (res) {
        UINT mip = 0;
        bool tex2d = true, plain = true;  // (no desc: the resource's own shape)
        if (desc) {
            switch (desc->ViewDimension) {
            case D3D12_RTV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
            case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: mip = desc->Texture2DArray.MipSlice, plain = false; break;
            case D3D12_RTV_DIMENSION_TEXTURE2DMS: break;
            case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: plain = false; break;
            default: tex2d = false; break;
            }
        }
        ok = tex2d && Describe(res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, mip, plain, v);
    }
    Store(g_rtv, at.ptr, ok, v);
}

void STDMETHODCALLTYPE Hook_CreateDsv(ID3D12Device* self, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE at)
{
    o_CreateDsv(self, res, desc, at);
    View v;
    bool ok = false;
    if (res) {
        UINT mip = 0;
        bool tex2d = true, plain = true;
        if (desc) {
            switch (desc->ViewDimension) {
            case D3D12_DSV_DIMENSION_TEXTURE2D: mip = desc->Texture2D.MipSlice; break;
            case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: mip = desc->Texture2DArray.MipSlice, plain = false; break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMS: break;
            case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: plain = false; break;
            default: tex2d = false; break;
            }
        }
        ok = tex2d && Describe(res, desc ? desc->Format : DXGI_FORMAT_UNKNOWN, mip, plain, v);
    }
    Store(g_dsv, at.ptr, ok, v);
}

// descriptor copies carry their view along (dst = src, or nothing if src is unknown)
void CopyViews(D3D12_DESCRIPTOR_HEAP_TYPE type, SIZE_T dst, SIZE_T src, UINT n)
{
    std::unordered_map<SIZE_T, View>* m = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? &g_rtv
                                          : type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV ? &g_dsv : nullptr;
    if (!m || !n) return;
    const UINT inc = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? g_rtvInc : g_dsvInc;
    AcquireSRWLockExclusive(&g_viewLock);
    for (UINT i = 0; i < n; i++) {
        auto it = m->find(src + (SIZE_T)i * inc);
        if (it != m->end()) {
            View v = it->second;  // (the insert below may rehash)
            (*m)[dst + (SIZE_T)i * inc] = v;
        } else {
            m->erase(dst + (SIZE_T)i * inc);
        }
    }
    ReleaseSRWLockExclusive(&g_viewLock);
}

void STDMETHODCALLTYPE Hook_CopyDescriptorsSimple(ID3D12Device* self, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptorsSimple(self, n, dst, src, type);
    CopyViews(type, dst.ptr, src.ptr, n);
}

void STDMETHODCALLTYPE Hook_CopyDescriptors(ID3D12Device* self, UINT nDst, const D3D12_CPU_DESCRIPTOR_HANDLE* dst,
                                            const UINT* dstSizes, UINT nSrc, const D3D12_CPU_DESCRIPTOR_HANDLE* src,
                                            const UINT* srcSizes, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDescriptors(self, nDst, dst, dstSizes, nSrc, src, srcSizes, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    // both lists describe the same sequence of descriptors, cut into ranges differently
    UINT di = 0, dOff = 0, si = 0, sOff = 0;
    while (di < nDst && si < nSrc) {
        const UINT dLen = dstSizes ? dstSizes[di] : 1, sLen = srcSizes ? srcSizes[si] : 1;
        if (dOff >= dLen) { di++, dOff = 0; continue; }
        if (sOff >= sLen) { si++, sOff = 0; continue; }
        const UINT n = std::min(dLen - dOff, sLen - sOff);
        const UINT inc = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV ? g_rtvInc : g_dsvInc;
        CopyViews(type, dst[di].ptr + (SIZE_T)dOff * inc, src[si].ptr + (SIZE_T)sOff * inc, n);
        dOff += n, sOff += n;
    }
}

HRESULT STDMETHODCALLTYPE Hook_CreateDescriptorHeap(ID3D12Device* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid,
                                                    void** out)
{
    const HRESULT hr = o_CreateDescriptorHeap(self, desc, riid, out);
    if (FAILED(hr) || !desc || !out || !*out || !IsEqualGUID(riid, __uuidof(ID3D12DescriptorHeap))) return hr;
    if (desc->Type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV && desc->Type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return hr;
    auto* heap = static_cast<ID3D12DescriptorHeap*>(*out);
    const bool rtv = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    const SIZE_T start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
    AcquireSRWLockExclusive(&g_viewLock);
    // views left at these addresses by a heap released before the hooks saw it
    EraseRange(rtv ? g_rtv : g_dsv, start, desc->NumDescriptors, rtv ? g_rtvInc : g_dsvInc);
    g_heaps[heap] = {rtv, start, desc->NumDescriptors};
    ReleaseSRWLockExclusive(&g_viewLock);
    return hr;
}

// Release of descriptor heaps: a released RTV / DSV heap's views go. (The pointer is only a key
// after the release. A heap made at the same address by another thread in the instant between
// the release and the lock below would lose its record: its views then stay until overwritten.)
ULONG STDMETHODCALLTYPE Hook_HeapRelease(ID3D12DescriptorHeap* self)
{
    const ULONG c = o_HeapRelease(self);
    if (c) return c;
    AcquireSRWLockExclusive(&g_viewLock);
    auto it = g_heaps.find(self);
    if (it != g_heaps.end()) {
        const Heap h = it->second;
        g_heaps.erase(it);
        const UINT inc = h.rtv ? g_rtvInc : g_dsvInc;
        const SIZE_T end = h.start + (SIZE_T)h.n * inc;
        // (a live heap at these addresses made since has cleared them and owns them now)
        bool reused = false;
        for (const auto& o : g_heaps)
            if (o.second.rtv == h.rtv && o.second.start < end && h.start < o.second.start + (SIZE_T)o.second.n * inc)
                reused = true;
        if (!reused) EraseRange(h.rtv ? g_rtv : g_dsv, h.start, h.n, inc);
    }
    ReleaseSRWLockExclusive(&g_viewLock);
    return c;
}

// ---------------------------------------------------------------------------------------------
// Shading-rate images: one per scene target size, each with kTex textures: the hooks bind the
// published one (cur), the render thread rewrites one the GPU no longer reads and publishes it, so
// a texture being read is never written (no wait on the previous frame). Images, and their
// textures, are never released while the game runs (recorded command lists may reference them);
// a size not used for a while gives its slot to a new size and is kept, unused (a few KB).

constexpr int      kMaxImages = 4;      // sizes at a time
constexpr int      kTex = 3;            // textures per size
constexpr int      kRing = 3;           // command allocators in flight
constexpr int      kMaxCreated = 24;    // sizes over the run (the replaced ones are kept)
constexpr uint32_t kIdleFrames = 90;    // an image not bound for this long is not refreshed
constexpr uint32_t kRetireFrames = 600; // ... nor kept for its size when a new size needs a slot
constexpr uint32_t kActiveFrames = 120; // a size seen this recently is in use (DLSS input vs output)

struct Pattern {
    int cx[2], cy[2];        // foveation centres in half tiles
    int inner, outer, rate;  // radii x 1000, rate level
    bool operator==(const Pattern& o) const { return !memcmp(this, &o, sizeof(*this)); }
};

struct Image {
    UINT w = 0, h = 0;               // the targets it is for (pixels)
    UINT tw = 0, th = 0;             // its own size (tiles)
    UINT pitch = 0, region = 0;
    ID3D12Resource* tex[kTex] = {};
    ID3D12Resource* upload = nullptr;  // one region per texture
    uint8_t*        mapped = nullptr;
    std::atomic<int>      cur{-1};          // the texture the hooks bind (-1: none written yet)
    std::atomic<uint32_t> lastUsed{0};      // g_frameNo when a pass last got it
    std::atomic<uint32_t> lastMatched{0};   // g_frameNo when a scene pass of this size was last seen
    // render thread
    UINT64 freeAt[kTex] = {};        // fence value after which texture j is no longer read (0: never published)
    bool   source[kTex] = {};        // texture j is in SHADING_RATE_SOURCE
    bool   hasLast = false;
    Pattern last{};
    std::vector<uint8_t> shown, next;  // the published texture's tiles, the new pattern's
};

std::atomic<Image*>   g_img[kMaxImages] = {};
std::atomic<uint64_t> g_want{0};  // a target size the hooks met without an image: (w << 32) | h

Image* FindImage(UINT w, UINT h)
{
    for (auto& slot : g_img) {
        Image* im = slot.load(std::memory_order_acquire);
        if (im && im->w == w && im->h == h) return im;
    }
    return nullptr;
}

// With DLSS upscaling, a scene-shaped size bigger than another one in use is the upscaler's output
// side (post-processing that binds a depth buffer): left at full rate.
bool SmallerInUse(const Image* im, uint32_t now)
{
    if (!g_upscaler.load(std::memory_order_relaxed)) return false;
    // only a size about the output's (eye image) width is that side: another size bigger than the
    // input may be the real input
    const UINT eyeW = g_eyeW.load(std::memory_order_relaxed);
    if (!eyeW || im->w * 100 < eyeW * 95 || im->w * 100 > eyeW * 105) return false;
    for (auto& slot : g_img) {
        const Image* o = slot.load(std::memory_order_acquire);
        if (!o || o == im || (uint64_t)o->w * o->h >= (uint64_t)im->w * im->h) continue;
        const uint32_t seen = o->lastMatched.load(std::memory_order_relaxed);
        if (seen && now - seen < kActiveFrames) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------
// Per command list state (lock-free open addressing; entries of lists unused for kRetireFrames are
// reused). Only lists that bound a scene pass get one.

struct ListState {
    std::atomic<ID3D12GraphicsCommandList*> key{nullptr};
    std::atomic<uint32_t> stamp{0};
    std::atomic<bool>     used{false};  // got a rate image since its last ExecuteCommandLists (read by the submitter)
    // the recording thread's
    Image*         cand = nullptr;      // the bound targets' rate image (nullptr: not a scene pass)
    UINT           tw = 0, th = 0;      // their size
    bool           applied = false;     // our rate image is set on the list
    bool           vpKnown = false, vpSame = false;  // vpSame: all viewports equal the first
    UINT           vn = 0;
    D3D12_VIEWPORT vp{};
    bool           pending = false;     // a scene pass was bound with a viewport that does not cover it
};
constexpr int kLists = 2048, kProbe = 16;
ListState g_lists[kLists];

// the viewports a list set before it got an entry (the recording thread's)
thread_local ID3D12GraphicsCommandList* t_vpList = nullptr;
thread_local D3D12_VIEWPORT t_vp{};
thread_local UINT t_vn = 0;
thread_local bool t_vpSame = false;

size_t ListSlot(const void* p)
{
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return (size_t)x & (kLists - 1);
}

// A slot being claimed holds this key (not a list's): skipped by FindList and AddList until the
// entry's stamp is fresh and the list's key goes in.
ID3D12GraphicsCommandList* const kClaiming = (ID3D12GraphicsCommandList*)(uintptr_t)1;

ListState* FindList(const void* cl)
{
    const size_t h = ListSlot(cl);
    for (int i = 0; i < kProbe; i++) {
        ListState& s = g_lists[(h + i) & (kLists - 1)];
        const void* k = s.key.load(std::memory_order_acquire);
        if (k == cl) return &s;
        if (!k) return nullptr;  // (entries are never emptied: the chain ends here)
    }
    return nullptr;
}

ListState* Claim(ListState& s, uint32_t now, ID3D12GraphicsCommandList* cl)
{
    s.stamp.store(now, std::memory_order_relaxed);
    s.used.store(false, std::memory_order_relaxed);
    s.cand = nullptr;
    s.tw = s.th = 0;
    s.applied = s.vpKnown = s.vpSame = s.pending = false;
    s.vn = 0;
    s.key.store(cl, std::memory_order_release);  // (from the claiming key: now it is a list's entry)
    return &s;
}

ListState* AddList(ID3D12GraphicsCommandList* cl)
{
    const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
    const size_t h = ListSlot(cl);
    for (int attempt = 0; attempt < 4; attempt++) {
        ListState* stale = nullptr;
        bool raced = false;
        for (int i = 0; i < kProbe; i++) {
            ListState& s = g_lists[(h + i) & (kLists - 1)];
            ID3D12GraphicsCommandList* k = s.key.load(std::memory_order_acquire);
            if (k == cl) return &s;
            if (k == kClaiming) continue;
            if (!k) {
                if (s.key.compare_exchange_strong(k, kClaiming, std::memory_order_acq_rel)) return Claim(s, now, cl);
                raced = true;  // another list took it: look again
                break;
            }
            if (!stale && now - s.stamp.load(std::memory_order_relaxed) > kRetireFrames) stale = &s;
        }
        if (raced) continue;
        if (stale) {
            ID3D12GraphicsCommandList* k = stale->key.load(std::memory_order_acquire);
            if (now - stale->stamp.load(std::memory_order_relaxed) > kRetireFrames &&
                k != kClaiming && stale->key.compare_exchange_strong(k, kClaiming, std::memory_order_acq_rel))
                return Claim(*stale, now, cl);
            continue;
        }
        break;
    }
    if (FirstTime(Key(7)))
        Log("foveation: too many command lists record scene passes at once (table full); some passes stay at full rate");
    return nullptr;
}

bool Covers(const ListState& s)
{
    return s.vpKnown && s.vpSame && fabsf(s.vp.TopLeftX) < 0.5f && fabsf(s.vp.TopLeftY) < 0.5f &&
           fabsf(s.vp.Width - (float)s.tw) < 1.0f && fabsf(s.vp.Height - (float)s.th) < 1.0f;
}

// Our own rate calls go to the original functions: the hooked ones watch for the game's.
void SetImage(ID3D12GraphicsCommandList* cl, ListState& s, Image* im)
{
    const int j = im->cur.load(std::memory_order_acquire);
    if (j < 0) return;
    auto* cl5 = reinterpret_cast<ID3D12GraphicsCommandList5*>(cl);  // (same object and vtable: checked at install)
    // The image alone decides: base rate 1x1; combiner 0 PASSTHROUGH keeps the base (per-primitive
    // rates ignored: the game sets none, a game that uses VRS itself turns foveation off); combiner 1
    // MAX of 1x1 and the image's rate is the image's rate.
    static const D3D12_SHADING_RATE_COMBINER kComb[2] = {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                                                         D3D12_SHADING_RATE_COMBINER_MAX};
    o_RSSetShadingRate(cl5, D3D12_SHADING_RATE_1X1, kComb);
    o_RSSetShadingRateImage(cl5, im->tex[j]);
    s.applied = true;
    s.used.store(true, std::memory_order_relaxed);
    const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
    if (im->lastUsed.load(std::memory_order_relaxed) != now) im->lastUsed.store(now, std::memory_order_relaxed);
    g_applied.store(true, std::memory_order_relaxed);
}

void ClearImage(ID3D12GraphicsCommandList* cl, ListState& s)
{
    if (!s.applied) return;
    auto* cl5 = reinterpret_cast<ID3D12GraphicsCommandList5*>(cl);
    o_RSSetShadingRateImage(cl5, nullptr);
    o_RSSetShadingRate(cl5, D3D12_SHADING_RATE_1X1, nullptr);
    s.applied = false;
}

// The rate image goes on while the bound scene pass's viewport covers its target. A pass bound with
// a viewport that does not is logged at the list's next bind if no covering viewport came between.
void Decide(ID3D12GraphicsCommandList* cl, ListState& s, Image* im, bool fromBind)
{
    if (im && g_on.load(std::memory_order_relaxed) && Covers(s)) {
        SetImage(cl, s, im);
        s.pending = false;
    } else {
        ClearImage(cl, s);
        if (fromBind) s.pending = im && s.vpKnown;
    }
}

void LogPending(ListState& s)
{
    if (!s.pending) return;
    s.pending = false;
    if (!s.cand) return;
    if (FirstTime(Key(4, s.tw, s.th, (int64_t)s.vp.Width, (int64_t)s.vp.Height, (int64_t)s.vp.TopLeftX, s.vn)))
        Log("foveation: %ux%u scene targets drawn with a %.0fx%.0f viewport at (%.0f, %.0f)%s: those passes stay at full rate",
            s.tw, s.th, s.vp.Width, s.vp.Height, s.vp.TopLeftX, s.vp.TopLeftY, s.vn > 1 && !s.vpSame ? " (several viewports)" : "");
}

// ---------------------------------------------------------------------------------------------
// Which binds are scene passes

bool IsSrgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB ||
           f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC2_UNORM_SRGB || f == DXGI_FORMAT_BC3_UNORM_SRGB ||
           f == DXGI_FORMAT_BC7_UNORM_SRGB;
}

// single-channel colour targets: shadow / depth-like maps, not a scene colour target
bool IsSingleChannel(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R32_FLOAT || f == DXGI_FORMAT_R16_FLOAT || f == DXGI_FORMAT_R16_UNORM ||
           f == DXGI_FORMAT_R8_UNORM || f == DXGI_FORMAT_R32_UINT || f == DXGI_FORMAT_R16_UINT || f == DXGI_FORMAT_R8_UINT;
}

bool IsBackbuffer(ID3D12Resource* r)
{
    for (auto& b : g_backbuffer)
        if (b.load(std::memory_order_relaxed) == r) return true;
    return false;
}

// why: nullptr = foveated, else why a colour target with a same-size depth buffer stays at full rate
void NoteTarget(const View& rt, const View& ds, UINT n, const char* why)
{
    if (!FirstTime(Key(why ? 1 : 0, rt.w, rt.h, n, rt.fmt, ds.fmt, (uintptr_t)why), g_seenTargets)) return;
    if (!why)
        Log("foveation: shading-rate image applied to %ux%u scene targets (%u colour target%s, format %d, depth format %d)",
            rt.w, rt.h, n, n == 1 ? "" : "s", (int)rt.fmt, (int)ds.fmt);
    else
        Log("foveation: %ux%u targets with depth stay at full rate (%s; %u colour target%s, format %d, depth format %d)",
            rt.w, rt.h, why, n, n == 1 ? "" : "s", (int)rt.fmt, (int)ds.fmt);
}

// A depth-only bind of a size a scene pass has (a depth prepass): the same rates, so alpha-tested
// geometry discards the same coarse pixels in the prepass and in the colour pass (foveationDepthOnly).
Image* DepthOnlyImage(const View& ds, uint32_t now)
{
    if (!ds.plain) return nullptr;
    Image* im = FindImage(ds.w, ds.h);  // (sizes only a colour + depth scene pass asks for)
    if (!im || SmallerInUse(im, now) || im->cur.load(std::memory_order_acquire) < 0) return nullptr;
    const bool on = g_config.foveationDepthOnly;
    if (FirstTime(Key(on ? 2 : 3, ds.w, ds.h, ds.fmt)))
        Log(on ? "foveation: depth-only %ux%u passes (depth format %d: a depth prepass) get the shading-rate image too"
               : "foveation: depth-only %ux%u passes (depth format %d: a depth prepass) stay at full rate (foveationDepthOnly=0)",
            ds.w, ds.h, (int)ds.fmt);
    return on ? im : nullptr;
}

// The rate image for a bind, or nullptr (full rate); w, h: the targets' size.
Image* SceneImage(const D3D12_CPU_DESCRIPTOR_HANDLE* rt0, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv, UINT& w, UINT& h)
{
    if (!dsv) return nullptr;
    View rt, ds;
    bool haveRt = false, haveDs = false;
    AcquireSRWLockShared(&g_viewLock);
    auto b = g_dsv.find(dsv->ptr);
    if (b != g_dsv.end()) ds = b->second, haveDs = true;
    if (haveDs && n && rt0) {
        auto a = g_rtv.find(rt0->ptr);
        if (a != g_rtv.end()) rt = a->second, haveRt = true;
    }
    ReleaseSRWLockShared(&g_viewLock);
    if (!haveDs) return nullptr;
    const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
    w = ds.w, h = ds.h;
    if (!n || !rt0) return DepthOnlyImage(ds, now);
    if (!haveRt || rt.w != ds.w || rt.h != ds.h) return nullptr;
    const UINT eyeW = g_eyeW.load(std::memory_order_relaxed);
    const float aspect = g_aspect.load(std::memory_order_relaxed);
    const char* why = !rt.plain || !ds.plain                              ? "array, mip or multi-slice target"
                      : IsSrgb(rt.fmt)                                     ? "sRGB view"
                      : IsSingleChannel(rt.fmt)                            ? "single-channel format"
                      : IsBackbuffer(rt.res)                               ? "swap chain buffer"
                      : !eyeW || rt.w * 4 < eyeW || rt.w * 100 > eyeW * 205 ? "not eye-image sized"
                      : fabsf((float)rt.w / (float)rt.h / aspect - 1.0f) > 0.02f ? "not the eye image's shape"
                                                                           : nullptr;
    if (why) {
        NoteTarget(rt, ds, n, why);
        return nullptr;
    }
    Image* im = FindImage(rt.w, rt.h);
    if (!im) {
        uint64_t none = 0;
        g_want.compare_exchange_strong(none, ((uint64_t)rt.w << 32) | rt.h);
        return nullptr;
    }
    if (im->lastMatched.load(std::memory_order_relaxed) != now) im->lastMatched.store(now, std::memory_order_relaxed);
    if (SmallerInUse(im, now)) {
        NoteTarget(rt, ds, n, "DLSS is upscaling and a smaller scene size is in use: the upscaler's output side");
        return nullptr;
    }
    if (im->cur.load(std::memory_order_acquire) < 0) return nullptr;  // being made
    NoteTarget(rt, ds, n, nullptr);
    return im;
}

// After the game's bind: sets the rate image for a scene pass, resets it on a list that had one.
void Bind(ID3D12GraphicsCommandList* cl, const D3D12_CPU_DESCRIPTOR_HANDLE* rt0, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    if (g_stopped.load(std::memory_order_relaxed)) {  // hands off, but a list that has our image loses it
        if (g_applied.load(std::memory_order_relaxed))
            if (ListState* s = FindList(cl)) s->cand = nullptr, ClearImage(cl, *s);
        return;
    }
    const bool on = g_on.load(std::memory_order_acquire);
    if (!on && !g_applied.load(std::memory_order_relaxed)) return;
    UINT w = 0, h = 0;
    Image* im = on ? SceneImage(rt0, n, dsv, w, h) : nullptr;
    ListState* s = FindList(cl);
    if (!im) {
        if (s) {  // (lists without an entry never had a rate image)
            LogPending(*s);
            s->cand = nullptr;
            ClearImage(cl, *s);
        }
        return;
    }
    if (!s) {
        if (cl->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;  // (bundles inherit the caller's rates)
        s = AddList(cl);
        if (!s) return;
        if (t_vpList == cl) s->vpKnown = t_vn != 0, s->vpSame = t_vpSame, s->vn = t_vn, s->vp = t_vp;
    } else {
        const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
        if (s->stamp.load(std::memory_order_relaxed) != now) {
            s->stamp.store(now, std::memory_order_relaxed);
            s->used.store(false, std::memory_order_relaxed);  // (a flag from an earlier frame's recording)
        }
        LogPending(*s);
    }
    s->cand = im, s->tw = w, s->th = h;
    Decide(cl, *s, im, true);
    if (s->applied) g_passes.fetch_add(1, std::memory_order_relaxed);
}

void STDMETHODCALLTYPE Hook_OMSetRenderTargets(ID3D12GraphicsCommandList* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts,
                                               BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    o_OMSetRenderTargets(self, n, rts, single, dsv);
    Bind(self, n && rts ? &rts[0] : nullptr, n, dsv);  // (single range or not: rts[0] is target 0)
}

void STDMETHODCALLTYPE Hook_BeginRenderPass(ID3D12GraphicsCommandList4* self, UINT n,
                                            const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
                                            const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags)
{
    o_BeginRenderPass(self, n, rts, ds, flags);
    // Rates are set after the begin, inside the pass: a resuming pass must follow its suspended
    // part with no commands in between.
    if (g_on.load(std::memory_order_relaxed) && FirstTime(Key(5)))
        Log("foveation: the game uses D3D12 render passes (first BeginRenderPass: %u targets, flags 0x%x); rates are set inside them",
            n, (unsigned)flags);
    // a depth buffer the pass does not touch is not bound
    const bool depth = ds && !(ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS &&
                               ds->StencilBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS);
    Bind(reinterpret_cast<ID3D12GraphicsCommandList*>(self), n && rts ? &rts[0].cpuDescriptor : nullptr, n,
         depth ? &ds->cpuDescriptor : nullptr);
}

void STDMETHODCALLTYPE Hook_RSSetViewports(ID3D12GraphicsCommandList* self, UINT n, const D3D12_VIEWPORT* vps)
{
    o_RSSetViewports(self, n, vps);
    if (g_stopped.load(std::memory_order_relaxed)) {
        if (g_applied.load(std::memory_order_relaxed))
            if (ListState* s = FindList(self)) s->cand = nullptr, ClearImage(self, *s);
        return;
    }
    if (!g_on.load(std::memory_order_relaxed) && !g_applied.load(std::memory_order_relaxed)) return;
    const bool known = n && vps;
    bool same = known;
    for (UINT i = 1; same && i < n; i++) same = !memcmp(&vps[i], &vps[0], sizeof(*vps));
    ListState* s = FindList(self);
    if (!s) {
        t_vpList = self, t_vn = known ? n : 0, t_vpSame = same;
        if (known) t_vp = vps[0];
        return;
    }
    s->vpKnown = known, s->vpSame = same, s->vn = known ? n : 0;
    if (known) s->vp = vps[0];
    if (Image* im = s->cand) Decide(self, *s, im, false);
}

// The game's own variable rate shading: left to the game (our calls go to the originals).
void STDMETHODCALLTYPE Hook_RSSetShadingRate(ID3D12GraphicsCommandList5* self, D3D12_SHADING_RATE rate,
                                             const D3D12_SHADING_RATE_COMBINER* comb)
{
    o_RSSetShadingRate(self, rate, comb);
    if (rate != D3D12_SHADING_RATE_1X1 ||
        (comb && (comb[0] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH || comb[1] != D3D12_SHADING_RATE_COMBINER_PASSTHROUGH))) {
        if (ListState* s = FindList(self)) s->applied = false;  // (the game owns this list's rates now: no clearing)
        Stop("the game sets variable rate shading itself (RSSetShadingRate)");
    }
}

void STDMETHODCALLTYPE Hook_RSSetShadingRateImage(ID3D12GraphicsCommandList5* self, ID3D12Resource* image)
{
    o_RSSetShadingRateImage(self, image);
    if (image) {
        if (ListState* s = FindList(self)) s->applied = false;
        Stop("the game sets a shading-rate image itself (RSSetShadingRateImage)");
    }
}

// The rate images are written on the swap chain's queue, ordered with the scene passes there; a
// list that used one running on another queue would read it unordered with those writes.
void STDMETHODCALLTYPE Hook_ExecuteCommandLists(ID3D12CommandQueue* self, UINT n, ID3D12CommandList* const* lists)
{
    if (lists && g_applied.load(std::memory_order_relaxed) && !g_stopped.load(std::memory_order_relaxed)) {
        ID3D12CommandQueue* main = g_hookQueue.load(std::memory_order_acquire);
        for (UINT i = 0; i < n; i++) {
            ListState* s = lists[i] ? FindList(lists[i]) : nullptr;  // (the same object pointer as its graphics list)
            if (s && s->used.load(std::memory_order_relaxed) && s->used.exchange(false, std::memory_order_relaxed) &&
                self != main && lists[i]->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                Stop("a command list with a scene pass ran on another queue than the swap chain's (the rate images are "
                     "written on that one)");
                break;
            }
        }
    }
    o_ExecuteCommandLists(self, n, lists);
}

// Writes the original before the hook goes in (another thread may call the hook at once).
bool Patch(void** vt, int slot, void* hook, void** original)
{
    void** at = &vt[slot];
    if (*at == hook) return true;
    DWORD old;
    if (!VirtualProtect(at, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *original = *at;
    InterlockedExchangePointer(at, hook);  // (a full barrier: the original is visible first)
    VirtualProtect(at, sizeof(void*), old, &old);
    return true;
}

// ---------------------------------------------------------------------------------------------
// Render thread

ID3D12Device*              g_device = nullptr;
ID3D12CommandQueue*        g_queue = nullptr;
ID3D12CommandAllocator*    g_alloc[kRing] = {};
UINT64                     g_allocFence[kRing] = {};
int                        g_ringIndex = 0;
ID3D12GraphicsCommandList* g_list = nullptr;
ID3D12Fence*               g_fence = nullptr;
UINT64                     g_fenceValue = 0;  // signalled once per foveated Present
UINT                       g_tile = 0;
bool                       g_extraRates = false;
bool                       g_checked = false;      // OnSwapChainCreated ran once
bool                       g_installed = false;    // hooks in place
bool                       g_failed = false;       // off for the rest of the run
bool                       g_unsupportedNoted = false;  // (the "no tier 2" line was logged)
bool                       g_unsupported = false;  // the GPU cannot (a restart would not help)
int                        g_startMode = 0;        // foveation at the first swap chain
bool                       g_restartNoted = false;
int                        g_created = 0;          // images made this run
IDXGISwapChain*            g_bbSwap = nullptr;     // the swap chain g_backbuffer holds the buffers of
std::atomic<bool>          g_bbDirty{true};        // look the swap chain buffers up again

void Fail(const char* what, HRESULT hr)
{
    if (g_failed) return;
    g_failed = true;
    g_on = false;
    Log("foveation: %s failed (0x%08lx); foveation off for this run, rendering unchanged", what, (unsigned long)hr);
}

void FreeImage(Image* im)  // (one never published)
{
    for (ID3D12Resource* t : im->tex)
        if (t) t->Release();
    if (im->upload) im->upload->Release();
    delete im;
}

void CreateImage(UINT w, UINT h)
{
    if (FindImage(w, h)) return;  // (asked for twice)
    const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
    int slot = -1;
    for (int i = 0; i < kMaxImages && slot < 0; i++)
        if (!g_img[i].load(std::memory_order_relaxed)) slot = i;
    Image* replaced = nullptr;
    if (slot < 0) {
        // the size unused the longest, if unused for kRetireFrames
        uint32_t idle = kRetireFrames;
        for (int i = 0; i < kMaxImages; i++) {
            Image* o = g_img[i].load(std::memory_order_relaxed);
            const uint32_t seen = std::max(o->lastUsed.load(std::memory_order_relaxed), o->lastMatched.load(std::memory_order_relaxed));
            if (now - seen > idle) idle = now - seen, slot = i;
        }
        if (slot < 0) {
            if (FirstTime(Key(8, w, h)))
                Log("foveation: more than %d scene target sizes in use; %ux%u stays at full rate", kMaxImages, w, h);
            return;
        }
        replaced = g_img[slot].load(std::memory_order_relaxed);
    }
    if (g_created >= kMaxCreated) {
        if (FirstTime(Key(9)))
            Log("foveation: %d scene target sizes this run (the render size keeps changing?); new sizes stay at full rate", g_created);
        return;
    }
    Image* im = new (std::nothrow) Image;
    if (!im) return Fail("allocating a shading-rate image", E_OUTOFMEMORY);
    im->w = w, im->h = h;
    im->tw = (w + g_tile - 1) / g_tile, im->th = (h + g_tile - 1) / g_tile;
    im->pitch = (im->tw + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    im->region = (im->pitch * im->th + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = im->tw, rd.Height = im->th, rd.DepthOrArraySize = 1, rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8_UINT;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    HRESULT hr = S_OK;
    for (int j = 0; j < kTex && SUCCEEDED(hr); j++) {
        hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&im->tex[j]));
        if (SUCCEEDED(hr)) im->tex[j]->SetName(L"fs25vr foveation rate image");
    }
    if (FAILED(hr)) return FreeImage(im), Fail("creating the shading-rate image", hr);
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = (UINT64)im->region * kTex, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                           IID_PPV_ARGS(&im->upload));
    if (FAILED(hr)) return FreeImage(im), Fail("creating the shading-rate upload buffer", hr);
    D3D12_RANGE none{0, 0};
    hr = im->upload->Map(0, &none, (void**)&im->mapped);
    if (FAILED(hr)) return FreeImage(im), Fail("mapping the shading-rate upload buffer", hr);
    im->shown.assign((size_t)im->pitch * im->th, 0);
    im->next.assign((size_t)im->pitch * im->th, 0);
    g_created++;
    g_img[slot].store(im, std::memory_order_release);  // (nothing published: the hooks leave this size alone)
    if (replaced)
        Log("foveation: shading-rate image %ux%u (tile %u px) for %ux%u scene targets, in place of the unused %ux%u one",
            im->tw, im->th, g_tile, w, h, replaced->w, replaced->h);
    else
        Log("foveation: shading-rate image %ux%u (tile %u px) for %ux%u scene targets", im->tw, im->th, g_tile, w, h);
}

// D3D12_SHADING_RATE for a distance r (in half image heights) from the nearest foveation centre
uint8_t RateAt(float r, const Pattern& p)
{
    if (r * 1000.0f < (float)p.inner) return D3D12_SHADING_RATE_1X1;
    if (r * 1000.0f < (float)p.outer) return p.rate >= 2 ? D3D12_SHADING_RATE_2X2 : D3D12_SHADING_RATE_2X1;
    if (p.rate >= 2) return g_extraRates ? D3D12_SHADING_RATE_4X4 : D3D12_SHADING_RATE_2X2;
    return D3D12_SHADING_RATE_2X2;
}

void Fill(const Image& im, const Pattern& p, uint8_t* dst)
{
    const float aspect = (float)im.w / (float)im.h;
    const float tile = (float)g_tile;
    for (UINT y = 0; y < im.th; y++) {
        uint8_t* row = dst + (size_t)y * im.pitch;
        for (UINT x = 0; x < im.tw; x++) {
            float best = 1e9f;
            for (int e = 0; e < 2; e++) {
                // centres are in half tiles of this image's grid
                float dx = ((float)x + 0.5f - p.cx[e] / 2.0f) * tile / (float)im.w * aspect;
                float dy = ((float)y + 0.5f - p.cy[e] / 2.0f) * tile / (float)im.h;
                best = std::min(best, 2.0f * sqrtf(dx * dx + dy * dy));
            }
            row[x] = RateAt(best, p);
        }
    }
}

// Writes the images whose tiles changed (centres u, v as fractions of the image) into a texture the
// GPU no longer reads and publishes it; OnPresent signals g_fenceValue + 1 after this.
void Update(const float cu[2], const float cv[2])
{
    const int k = g_ringIndex;
    const UINT64 done = g_fence->GetCompletedValue();
    if (done < g_allocFence[k]) return;  // the GPU is behind: keep the current patterns
    const uint32_t now = g_frameNo.load(std::memory_order_relaxed);
    bool recording = false;
    struct Pub { Image* im; int j; } pub[kMaxImages];
    int nPub = 0;
    for (auto& slot : g_img) {
        Image* im = slot.load(std::memory_order_relaxed);
        if (!im) continue;
        const int cur = im->cur.load(std::memory_order_relaxed);
        // not bound lately: refreshed when it is again (one frame late)
        if (cur >= 0 && now - im->lastUsed.load(std::memory_order_relaxed) > kIdleFrames) continue;
        Pattern p{};
        for (int e = 0; e < 2; e++) {
            p.cx[e] = (int)lroundf(std::clamp(cu[e], 0.0f, 1.0f) * (float)im->w / (float)g_tile * 2.0f);
            p.cy[e] = (int)lroundf(std::clamp(cv[e], 0.0f, 1.0f) * (float)im->h / (float)g_tile * 2.0f);
        }
        p.inner = (int)lroundf(g_config.foveationInner * 1000.0f);
        p.outer = std::max(p.inner, (int)lroundf(g_config.foveationOuter * 1000.0f));
        p.rate = g_config.foveationRate;
        if (im->hasLast && im->last == p) continue;
        Fill(*im, p, im->next.data());
        if (cur >= 0 && im->next == im->shown) {  // the same tiles: nothing to write
            im->last = p, im->hasLast = true;
            continue;
        }
        int j = -1;
        for (int t = 0; t < kTex && j < 0; t++)
            if (t != cur && done >= im->freeAt[t]) j = t;
        if (j < 0) continue;  // all still read: next frame
        if (!recording) {
            HRESULT hr = g_alloc[k]->Reset();
            if (SUCCEEDED(hr)) hr = g_list->Reset(g_alloc[k], nullptr);
            if (FAILED(hr)) return Fail("resetting the shading-rate command list", hr);
            recording = true;
        }
        memcpy(im->mapped + (size_t)im->region * j, im->next.data(), im->next.size());
        D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        b.Transition.pResource = im->tex[j];
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (im->source[j]) {  // (not read since freeAt: no wait on scene work)
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            g_list->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dst{im->tex[j], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{im->upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint.Offset = (UINT64)im->region * j;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UINT, im->tw, im->th, 1, im->pitch};
        g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
        g_list->ResourceBarrier(1, &b);
        im->source[j] = true;
        im->last = p, im->hasLast = true;
        im->shown.swap(im->next);
        pub[nPub++] = {im, j};
    }
    if (!recording) return;
    HRESULT hr = g_list->Close();
    if (FAILED(hr)) return Fail("closing the shading-rate command list", hr);
    // On the game queue after this frame's work, before the next frame's: passes recorded from
    // now on bind the new texture and run after the copy (queue order).
    ID3D12CommandList* lists[] = {g_list};
    prof::MarkOurs(true);  // (not the game's work: no GPU start timestamp before it)
    g_queue->ExecuteCommandLists(1, lists);
    prof::MarkOurs(false);
    g_allocFence[k] = g_fenceValue + 1;
    g_ringIndex = (k + 1) % kRing;
    for (int i = 0; i < nPub; i++) {
        const int old = pub[i].im->cur.exchange(pub[i].j, std::memory_order_acq_rel);
        // lists recorded until now may still read the old one: free after the next frame's signal too
        if (old >= 0) pub[i].im->freeAt[old] = g_fenceValue + 2;
    }
}

// The point (u, v: fractions of the image, origin top left) an eye's direction d (eye axes, -z
// forward) lands on in its rendered frustum t (l, r, b, t); false if it is not in front.
bool Project(const float t[4], float dx, float dy, float dz, float& u, float& v)
{
    if (-dz < 0.2f || t[1] <= t[0] || t[3] <= t[2]) return false;
    const float tx = dx / -dz, ty = dy / -dz;
    u = (tx - t[0]) / (t[1] - t[0]);
    v = (t[3] - ty) / (t[3] - t[2]);
    return std::isfinite(u) && std::isfinite(v);
}

// v rotated by the inverse of the unit quaternion q (x, y, z, w)
void RotateInverse(const float q[4], const float v[3], float out[3])
{
    const float x = -q[0], y = -q[1], z = -q[2], w = q[3];
    // t = 2 * cross(q.xyz, v); out = v + w * t + cross(q.xyz, t)
    const float tx = 2 * (y * v[2] - z * v[1]), ty = 2 * (z * v[0] - x * v[2]), tz = 2 * (x * v[1] - y * v[0]);
    out[0] = v[0] + w * tx + (y * tz - z * ty);
    out[1] = v[1] + w * ty + (z * tx - x * tz);
    out[2] = v[2] + w * tz + (x * ty - y * tx);
}

const char* ModeName(int m)
{
    return m == 2 ? "eye-tracked" : m == 1 ? "fixed" : "off";
}

void RefreshBackbuffers(IDXGISwapChain* swap)
{
    DXGI_SWAP_CHAIN_DESC sd{};
    UINT nb = 0;
    if (swap && SUCCEEDED(swap->GetDesc(&sd))) nb = std::min<UINT>(sd.BufferCount, kMaxBackbuffers);
    for (UINT i = 0; i < kMaxBackbuffers; i++) {
        ID3D12Resource* r = nullptr;
        if (i < nb && FAILED(swap->GetBuffer(i, IID_PPV_ARGS(&r)))) r = nullptr;
        g_backbuffer[i].store(r, std::memory_order_relaxed);
        if (r) r->Release();  // (compared only)
    }
    g_bbSwap = swap;
}

} // namespace

namespace fov {

void OnSwapChainCreated(ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (!device || !queue) return;
    g_bbDirty = true;
    if (g_checked) {
        if (!g_installed || g_failed) return;
        if (device != g_device) {
            g_failed = true;
            g_applied = false;  // (the old device's lists are gone: nothing to reset)
            Stop("the game made a new D3D12 device (until the game restarts)");
        } else if (queue != g_queue) {
            queue->AddRef();
            g_queue->Release();  // (our fence values stay monotonic across queues)
            g_queue = queue;
            g_hookQueue.store(queue, std::memory_order_release);
        }
        return;
    }
    g_checked = true;
    g_startMode = g_config.foveation;
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
    HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6));
    if (FAILED(hr)) o6 = {};
    Log("foveation: GPU variable rate shading tier %d, shading-rate tile %u px, 2x4/4x2/4x4 rates %s",
        (int)o6.VariableShadingRateTier, o6.ShadingRateImageTileSize, o6.AdditionalShadingRatesSupported ? "yes" : "no");
    if (o6.VariableShadingRateTier < D3D12_VARIABLE_SHADING_RATE_TIER_2 || !o6.ShadingRateImageTileSize) {
        g_unsupported = true;
        if (g_config.foveation) {
            g_unsupportedNoted = true;
            Log("foveation: off: needs variable rate shading tier 2 (a shading-rate image), the GPU or driver has tier %d",
                (int)o6.VariableShadingRateTier);
        }
        return;
    }
    if (!g_config.foveation) {
        Log("foveation: off (foveation=0): nothing hooked");
        return;
    }
    g_tile = o6.ShadingRateImageTileSize;
    g_extraRates = o6.AdditionalShadingRatesSupported != FALSE;

    for (int i = 0; i < kRing; i++) {
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc[i]));
        if (FAILED(hr)) return Fail("creating a command allocator", hr);
    }
    ID3D12GraphicsCommandList* list = nullptr;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr)) return Fail("creating the command list", hr);
    list->Close();
    ID3D12GraphicsCommandList5* list5 = nullptr;
    hr = list->QueryInterface(IID_PPV_ARGS(&list5));
    if (FAILED(hr) || !list5) {
        list->Release();
        return Fail("ID3D12GraphicsCommandList5 (variable rate shading)", hr);
    }
    const bool sameObject = (void*)list5 == (void*)list && *(void***)list5 == *(void***)list;
    list5->Release();
    if (!sameObject) {
        list->Release();
        Log("foveation: off: the command list's interfaces are laid out unexpectedly (a wrapper?); rendering unchanged");
        g_failed = true;
        return;
    }
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));
    if (FAILED(hr)) {
        list->Release();
        return Fail("creating the fence", hr);
    }
    // the descriptor heaps' vtable (for their release), if RTV and DSV heaps share one
    void** hvt = nullptr;
    {
        ID3D12DescriptorHeap *rh = nullptr, *dh = nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        const bool okR = SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rh)));
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        const bool okD = SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dh)));
        if (okR && okD && *(void***)rh == *(void***)dh) hvt = *(void***)rh;
        if (rh) rh->Release();
        if (dh) dh->Release();
        if (!hvt) Log("foveation: descriptor heap releases are not tracked (RTV and DSV heaps differ); views of released heaps stay listed");
    }
    g_list = list;
    g_rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_dsvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    device->AddRef();
    queue->AddRef();
    g_device = device;
    g_queue = queue;
    g_hookQueue.store(queue, std::memory_order_release);

    // the hooks that only watch or reset first, the binding hooks last (each calls its original)
    void** dvt = *(void***)device;
    void** lvt = *(void***)list;
    void** qvt = *(void***)queue;
    bool ok = Patch(lvt, kListRSSetShadingRate, (void*)Hook_RSSetShadingRate, (void**)&o_RSSetShadingRate) &&
              Patch(lvt, kListRSSetShadingRateImage, (void*)Hook_RSSetShadingRateImage, (void**)&o_RSSetShadingRateImage) &&
              Patch(qvt, kQueueExecuteCommandLists, (void*)Hook_ExecuteCommandLists, (void**)&o_ExecuteCommandLists) &&
              Patch(lvt, kListRSSetViewports, (void*)Hook_RSSetViewports, (void**)&o_RSSetViewports);
    if (ok && hvt)
        ok = Patch(hvt, kHeapRelease, (void*)Hook_HeapRelease, (void**)&o_HeapRelease) &&
             Patch(dvt, kDevCreateDescriptorHeap, (void*)Hook_CreateDescriptorHeap, (void**)&o_CreateDescriptorHeap);
    ok = ok && Patch(dvt, kDevCreateRtv, (void*)Hook_CreateRtv, (void**)&o_CreateRtv) &&
         Patch(dvt, kDevCreateDsv, (void*)Hook_CreateDsv, (void**)&o_CreateDsv) &&
         Patch(dvt, kDevCopyDescriptors, (void*)Hook_CopyDescriptors, (void**)&o_CopyDescriptors) &&
         Patch(dvt, kDevCopyDescriptorsSimple, (void*)Hook_CopyDescriptorsSimple, (void**)&o_CopyDescriptorsSimple) &&
         Patch(lvt, kListOMSetRenderTargets, (void*)Hook_OMSetRenderTargets, (void**)&o_OMSetRenderTargets) &&
         Patch(lvt, kListBeginRenderPass, (void*)Hook_BeginRenderPass, (void**)&o_BeginRenderPass);
    if (!ok) {
        // a slot that did get patched keeps working (each hook calls through to the original)
        g_failed = true;
        Log("foveation: off: could not hook the D3D12 device / command list; rendering unchanged");
        return;
    }
    g_installed = true;
    Log("foveation: hooked render-target binding (tile %u px); requested mode %s (foveation=%d), inner %.2f, outer %.2f, rate %d, "
        "depth-only passes %s",
        g_tile, ModeName(g_config.foveation), g_config.foveation, g_config.foveationInner, g_config.foveationOuter,
        g_config.foveationRate, g_config.foveationDepthOnly ? "foveated" : "full rate (foveationDepthOnly=0)");
}

void OnResizeBuffers()
{
    g_bbDirty = true;
}

bool NeedsRestart(int value)
{
    if (!g_checked || value == 0 || g_unsupported) return false;
    return g_startMode == 0 || (value == 2 && g_startMode != 2);
}

void OnPresent(IDXGISwapChain* swap, const FovFrame& f)
{
    if (g_installed && !g_failed && g_stopped.load(std::memory_order_relaxed)) g_failed = true;
    if (!g_installed || g_failed) {
        if (g_unsupported && g_config.foveation && !g_unsupportedNoted) {
            g_unsupportedNoted = true;
            Log("foveation: not available: the GPU has no variable rate shading tier 2 (a shading-rate image)");
        }
        if (g_checked && !g_installed && !g_failed && !g_unsupported && g_config.foveation && !g_restartNoted) {
            g_restartNoted = true;
            Log("foveation: turned on while the game runs; it starts with the next game start (rendering is hooked at startup)");
        }
        return;
    }
    g_frameNo.fetch_add(1, std::memory_order_relaxed);
    // swap chain buffers are never foveated (the scene is not drawn there, the UI may be)
    if (swap != g_bbSwap || g_bbDirty.exchange(false)) RefreshBackbuffers(swap);

    const int want = g_config.foveation;
    const bool on = want != 0 && f.eyes && f.eyeW && f.eyeH;
    if (on) {
        g_eyeW.store(f.eyeW, std::memory_order_relaxed);
        g_aspect.store((float)f.eyeW / (float)f.eyeH, std::memory_order_relaxed);
    }

    // the foveation centres: each eye's projection centre, or where its gaze lands
    static LARGE_INTEGER lastGaze{};
    static float heldU[2] = {0.5f, 0.5f}, heldV[2] = {0.5f, 0.5f};
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float cu[2] = {0.5f, 0.5f}, cv[2] = {0.5f, 0.5f}, gu[2] = {0.5f, 0.5f}, gv[2] = {0.5f, 0.5f};
    int mode = want == 2 ? 1 : want;  // in effect this frame
    bool gazeOk = want == 2 && f.gazeValid;
    for (int e = 0; e < 2; e++) {
        if (!Project(f.tan[e], 0, 0, -1, cu[e], cv[e])) cu[e] = cv[e] = 0.5f;
        float d[3];
        if (gazeOk) {
            RotateInverse(f.rel[e], f.gaze, d);
            gazeOk = Project(f.tan[e], d[0], d[1], d[2], gu[e], gv[e]);
        }
    }
    if (gazeOk) {
        mode = 2;
        lastGaze = now;
        memcpy(cu, gu, sizeof(cu));
        memcpy(cv, gv, sizeof(cv));
        memcpy(heldU, cu, sizeof(cu));
        memcpy(heldV, cv, sizeof(cv));
    } else if (want == 2 && lastGaze.QuadPart && (now.QuadPart - lastGaze.QuadPart) < freq.QuadPart / 4) {
        // a blink or a dropped sample: the last gaze for a quarter second before the fixed centre
        mode = 2;
        memcpy(cu, heldU, sizeof(cu));
        memcpy(cv, heldV, sizeof(cv));
    }

    // log the mode when it changes (gaze flicker: at most every 10 s)
    static int loggedMode = -1;
    static ULONGLONG lastModeLog = 0;
    static uint32_t frames = 0, gazeFrames = 0;
    const int shown = on ? mode : 0;
    const ULONGLONG tick = GetTickCount64();
    if (shown != loggedMode && (loggedMode < 0 || shown == 0 || loggedMode == 0 || tick - lastModeLog > 10000)) {
        if (shown == 1 && want == 2)
            Log("foveation: fixed (eye-tracked wanted: %s)", f.gazeNote ? f.gazeNote : "the gaze is not tracked right now");
        else
            Log("foveation: %s%s", ModeName(shown), on || want == 0 ? "" : " until the headset shows the game (not the menu screen)");
        loggedMode = shown;
        lastModeLog = tick;
    }
    if (on) {
        frames++;
        if (mode == 2) gazeFrames++;
    }
    static ULONGLONG lastStats = 0;
    if (tick - lastStats > 10000) {
        const uint32_t passes = g_passes.exchange(0);
        int sizes = 0;
        for (auto& slot : g_img) sizes += slot.load(std::memory_order_relaxed) != nullptr;
        if (lastStats && frames) {
            Log("foveation: last 10 s: %.1f foveated passes per frame, eye-tracked %u%% of frames, %d target size%s",
                (double)passes / frames, gazeFrames * 100 / frames, sizes, sizes == 1 ? "" : "s");
            static bool hinted = false;
            if (!passes && frames >= 300 && !hinted) {
                hinted = true;
                Log("foveation: no pass was foveated in the last 10 s: see the \"stay at full rate\" and \"viewport\" lines above; "
                    "render targets the game made before the first swap chain (where foveation hooks in) are not recognised");
            }
        }
        lastStats = tick;
        frames = gazeFrames = 0;
    }

    if (!on) {
        g_on.store(false, std::memory_order_release);
        return;
    }
    const bool upscaling = UpscalerDispatchedRecently();
    if (upscaling != g_upscaler.load(std::memory_order_relaxed)) {
        g_upscaler.store(upscaling, std::memory_order_relaxed);
        if (upscaling && FirstTime(Key(6)))
            Log("foveation: DLSS is upscaling: of two scene sizes in use only the smaller (its input) is foveated");
    }
    const uint64_t req = g_want.exchange(0);
    if (req) CreateImage((UINT)(req >> 32), (UINT)req);
    if (!g_failed) Update(cu, cv);
    if (!g_failed) {
        // once per foveated frame: frees the allocators and textures Update used (freeAt, g_allocFence)
        const HRESULT hr = g_queue->Signal(g_fence, ++g_fenceValue);
        if (FAILED(hr)) Fail("signalling the shading-rate fence", hr);
    }
    g_on.store(!g_failed && !g_stopped.load(std::memory_order_relaxed), std::memory_order_release);
}

} // namespace fov
