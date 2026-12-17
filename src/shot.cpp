// VR screenshots: see shot.h.
//
// Threads: Start runs on the Lua thread, Record / Submitted on the compositor thread (inside its
// copy list's recording, under the bridge's state lock), the worker on its own thread. They share
// only the state below, under g_m (held briefly; the worker never holds it while it waits for the
// GPU or encodes, and never takes the bridge's state lock, so there is no lock order to keep).
#include "shot.h"
#include "config.h"
#include "log.h"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace shot {
namespace {

enum Phase { kIdle, kPreparing, kArmed, kDone };
enum Kind { kPicture, kWarpSource, kWarpField };

struct Slot {
    Kind                               kind = kPicture;
    D3D12_RESOURCE_DESC                desc{};  // the image it takes (a copy only from an image like it)
    DXGI_FORMAT                        format = DXGI_FORMAT_UNKNOWN;  // colour format (sRGB or linear)
    ID3D12Resource*                    buf = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64                             total = 0;
    std::wstring                       name;  // file name, set when recorded
    ID3D12Fence*                       fence = nullptr;  // (a reference) the copy is done at value
    UINT64                             value = 0;
    UINT                               useW = 0, useH = 0;  // kWarpField: the part recorded
    int                                pair = -1;           // kWarpSource, kWarpField
};

struct Job {
    ID3D12Device*     device = nullptr;  // (a reference)
    bool              stereo = true;
    int               frames = 0;
    std::wstring      dir;  // with trailing backslash
    std::string       dirUtf8;
    std::vector<Slot> slots;  // stereo: frame k's eye e at 2k + e, then the HUD (hudSlot); menu: frame k at k
    int               hudSlot = -1;
    int               warped = 0, plain = 0;  // eye frames of each kind recorded
    // the warp dump (shot.h): pair p's left / right source, left / right field at warpSlot + 4p ..
    int               warpSlot = -1, maxPairs = 0;
    int               tail = 0;          // headset frames seen after the burst's last
    bool              pairUnfit = false;  // logged: a pair of other sizes was left out
    bool              pairSeen = false;  // a frame of the burst came from a warped pair
    warpdump::Dump    dump;
    std::vector<int>  pairSaved;  // files written of each pair
};

std::mutex              g_m;
std::condition_variable g_cv;
Phase                   g_phase = kIdle;
Job*                    g_job = nullptr;   // while armed / done (the worker owns it)
int                     g_taken = 0;       // frames recorded (submitted or in the open list)
bool                    g_hudTaken = false;
int                     g_pairOpen = 0;       // warp pairs the open list holds (an interpolated frame: up to two)
bool                    g_frameOpen = false;  // the open list holds a frame (not only the HUD)
std::vector<int>        g_open;            // slots recorded into the list not yet submitted
std::deque<int>         g_ready;           // submitted slots, for the worker
ULONGLONG               g_lastFrame = 0;   // tick of the last recorded frame (or of arming)
std::atomic<bool>       g_recording{false};
std::atomic<bool>       g_hasOpen{false};

constexpr int kMaxPairs = 3;     // game pairs dumped for the warp replay
constexpr int kTailFrames = 16;  // headset frames after the burst in which the last of them may come
constexpr ULONGLONG kIdleTimeoutMs = 3000;  // no frame to record for this long: the burst ends

std::string Utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const char* a)
{
    std::wstring w;
    while (*a) w += (wchar_t)(unsigned char)*a++;
    return w;
}

bool Supported(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM ||
           f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

bool Fits(const Slot& s, const D3D12_RESOURCE_DESC& d)
{
    return s.buf && d.Width == s.desc.Width && d.Height == s.desc.Height && d.Format == s.desc.Format &&
           d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.SampleDesc.Count == 1;
}

void CopyInto(ID3D12GraphicsCommandList* cl, ID3D12Resource* img, const Slot& s,
              D3D12_RESOURCE_STATES rest = D3D12_RESOURCE_STATE_RENDER_TARGET)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = img;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = rest;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cl->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = s.buf;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = s.fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = img;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    const D3D12_BOX used = {0, 0, 0, s.useW, s.useH, 1};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, s.kind == kWarpField ? &used : nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
}

// The headset frame's game pair for the warp dump: its index in the dump, copied now if it is new
// (-1: not taken). Under g_m.
int RecordPair(ID3D12GraphicsCommandList* cl, Job& j, const warpdump::Pair& pair, ID3D12Resource* const src[2],
               ID3D12Resource* const field[2])
{
    if (!pair.seq) return -1;  // (no motion field: nothing to replay)
    std::vector<warpdump::Pair>& pairs = j.dump.pairs;
    for (const warpdump::Pair& p : pairs)
        if (p.seq == pair.seq) return p.index;
    const int n = (int)pairs.size();
    if (n >= j.maxPairs) return -1;
    Slot* s = &j.slots[j.warpSlot + 4 * n];
    for (int e = 0; e < 2; e++) {
        const warpdump::Eye& y = pair.eye[e];
        const Slot& f = s[2 + e];
        if (!src[e] || !field[e] || !Fits(s[e], src[e]->GetDesc()) || !f.buf || !y.useW || !y.useH ||
            y.useW > f.desc.Width || y.useH > f.desc.Height || field[e]->GetDesc().Format != f.desc.Format) {
            if (!j.pairUnfit)
                Log("screenshot: warp dump: a game pair of other sizes than at the key press is left out (field %ux%u, then up to %llux%u)",
                    y.useW, y.useH, (unsigned long long)f.desc.Width, f.desc.Height);
            j.pairUnfit = true;
            return -1;
        }
    }
    warpdump::Pair p = pair;
    p.index = n;
    for (int e = 0; e < 2; e++) {
        p.eye[e].w = (uint32_t)s[e].desc.Width, p.eye[e].h = s[e].desc.Height;
        s[e].name = warpdump::SrcName(n, e);
        CopyInto(cl, src[e], s[e]);
        s[2 + e].name = warpdump::FieldName(n, e);
        s[2 + e].useW = p.eye[e].useW, s[2 + e].useH = p.eye[e].useH;
        CopyInto(cl, field[e], s[2 + e], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    for (int i = 0; i < 4; i++) g_open.push_back(j.warpSlot + 4 * n + i);
    pairs.push_back(p);
    g_pairOpen++;
    return n;
}

// Worker: waits for the slot's copy, converts and writes it.
bool Save(Job& j, Slot& s, IWICImagingFactory* wic, HANDLE ev)
{
    const char* why = nullptr;
    HRESULT hr = S_OK;
    if (s.fence->GetCompletedValue() < s.value) {
        if (FAILED(s.fence->SetEventOnCompletion(s.value, ev)) || WaitForSingleObject(ev, 5000) != WAIT_OBJECT_0) {
            why = "the GPU copy did not finish";
            s.buf = nullptr;  // left alive on purpose: the copy into it may still run (released, it would be a GPU use-after-free)
        }
    }
    void* p = nullptr;
    D3D12_RANGE read{0, (SIZE_T)s.total};
    if (!why && FAILED(hr = s.buf->Map(0, &read, &p))) why = "the readback could not be mapped";
    if (!why && s.kind == kWarpField) {
        if (!warpdump::WriteField(j.dir + s.name, (const uint8_t*)p + s.fp.Offset, s.fp.Footprint.RowPitch, s.useW, s.useH))
            why = "the file could not be written";
        D3D12_RANGE none{0, 0};
        s.buf->Unmap(0, &none);
    } else if (!why) {
        // 24-bit, sRGB-encoded (the HUD's premultiplied colour is its picture over black); a warp
        // source as stored
        std::vector<uint8_t> px;
        UINT stride = 0;
        warpdump::ToBgr24((const uint8_t*)p + s.fp.Offset, s.fp.Footprint.RowPitch, (UINT)s.desc.Width, s.desc.Height,
                          warpdump::IsBgra(s.format), s.kind == kPicture && !warpdump::IsSrgb(s.format), px, stride);
        D3D12_RANGE none{0, 0};
        s.buf->Unmap(0, &none);
        if (!wic) why = "WIC is not available";
        else if (FAILED(hr = warpdump::WritePng(wic, j.dir + s.name, (UINT)s.desc.Width, s.desc.Height, stride, px)))
            why = "the PNG could not be written";
    }
    if (why) Log("screenshot: %s not saved: %s (hr 0x%08x)", Utf8(s.name).c_str(), why, (unsigned)hr);
    return !why;
}

void Worker(Job* j)
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* wic = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) wic = nullptr;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    // the readback buffers (system memory), before recording starts: the compositor only records copies
    const char* why = wic ? (ev ? nullptr : "no event") : "WIC is not available";
    UINT64 bytes = 0;
    for (Slot& s : j->slots) {
        if (why) break;
        UINT rows = 0;
        UINT64 rowBytes = 0;
        j->device->GetCopyableFootprints(&s.desc, 0, 1, 0, &s.fp, &rows, &rowBytes, &s.total);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = s.total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(j->device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                      nullptr, IID_PPV_ARGS(&s.buf)))) {
            s.buf = nullptr;
            if (s.kind != kPicture) {  // the pictures without the warp dump
                Log("screenshot: no warp dump: its readback buffers could not be made (out of memory?)");
                j->maxPairs = 0;
                for (Slot& t : j->slots)
                    if (t.kind != kPicture && t.buf) {
                        bytes -= t.total;
                        t.buf->Release();
                        t.buf = nullptr;
                    }
                break;
            }
            why = "the readback buffers could not be made (out of memory?)";
        }
        bytes += s.total;
    }

    int saved = 0, frames = 0;
    if (!why) {
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_job = j;
            g_phase = kArmed;
            g_lastFrame = GetTickCount64();
            g_recording = true;
        }
        for (;;) {
            int si = -1;
            {
                std::unique_lock<std::mutex> lock(g_m);
                g_cv.wait_for(lock, std::chrono::milliseconds(200), [] { return !g_ready.empty(); });
                if (!g_ready.empty()) {
                    si = g_ready.front();
                    g_ready.pop_front();
                } else {
                    if (g_phase == kArmed && GetTickCount64() - g_lastFrame > kIdleTimeoutMs) {
                        g_phase = kDone;
                        g_recording = false;
                        Log("screenshot: no headset frame to capture for %u s; ending the burst", (unsigned)(kIdleTimeoutMs / 1000));
                    }
                    if (g_phase == kDone && g_open.empty()) {
                        frames = g_taken;
                        break;
                    }
                    continue;
                }
            }
            Slot& s = j->slots[si];
            if (!Save(*j, s, wic, ev)) continue;
            if (s.kind == kPicture) saved++;
            else j->pairSaved[s.pair]++;
        }
    }
    // the warp dump's header, with the pairs all files of which are there (nothing more is recorded now)
    warpdump::Dump& d = j->dump;
    if (!d.pairs.empty()) {
        auto lost = [&](int pair) { return pair < 0 || j->pairSaved[pair] != 4; };
        for (warpdump::Frame& f : d.frames) {
            if (lost(f.pair)) f.pair = -1;
            if (lost(f.prev)) f.prev = -1;
        }
        d.pairs.erase(std::remove_if(d.pairs.begin(), d.pairs.end(), [&](const warpdump::Pair& p) { return lost(p.index); }),
                      d.pairs.end());
        if (!d.pairs.empty() && warpdump::WriteHeader(j->dir, d))
            Log("screenshot: warp dump of %d game pairs (game frames %llu..%llu) with it: warp.txt, pair*_src.png, pair*_field.f16",
                (int)d.pairs.size(), (unsigned long long)d.pairs.front().frame, (unsigned long long)d.pairs.back().frame);
        else
            Log("screenshot: the warp dump could not be written");
    }
    if (!saved) RemoveDirectoryW(j->dir.c_str());  // (only if empty: nothing was written)
    if (why) Log("screenshot: not taken: %s", why);
    else
        Log("screenshot: %d PNG files in %s (%d of %d frames: %d warped, %d plain; %.0f MB readback)", saved,
            j->dirUtf8.c_str(), frames, j->frames, j->warped, j->plain, bytes / 1048576.0);

    for (Slot& s : j->slots) {
        if (s.buf) s.buf->Release();
        if (s.fence) s.fence->Release();
    }
    if (ev) CloseHandle(ev);
    if (wic) wic->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    {
        std::lock_guard<std::mutex> lock(g_m);
        g_job = nullptr;
        g_taken = 0;
        g_hudTaken = false;
        g_frameOpen = false, g_pairOpen = 0;
        g_ready.clear();
        g_phase = kIdle;
        g_recording = false;
    }
    j->device->Release();
    delete j;
}

} // namespace

bool Start(ID3D12Device* device, bool stereo, const Target eyes[2], const Target& hud, const Target& menu, int frames,
           const WarpTargets* warp, std::string& msg)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_phase != kIdle) {
        msg = "the previous screenshot is still being taken";
        return false;
    }
    if (!device) {
        msg = "no device";
        return false;
    }
    const Target* need[2] = {stereo ? &eyes[0] : &menu, stereo ? &eyes[1] : &menu};
    for (const Target* t : need)
        if (!t->desc.Width || !Supported(t->format)) {
            msg = t->desc.Width ? "unsupported swapchain format" : "no image to capture yet";
            return false;
        }
    // <profile>\fs25vr_shots\<yyyyMMdd-HHmmss>\ (the game's x64 folder without a profile folder)
    std::wstring base = ProfileFolder().empty() ? ModuleDir() : ProfileFolder();
    base += L"fs25vr_shots\\";
    CreateDirectoryW(base.c_str(), nullptr);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond);
    std::wstring dir;
    for (int i = 1; i <= 9 && dir.empty(); i++) {
        std::wstring d = base + Widen(stamp);
        if (i > 1) d += L"-" + std::to_wstring(i);
        if (CreateDirectoryW(d.c_str(), nullptr)) dir = d + L"\\";
        else if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (dir.empty()) {
        msg = "the folder could not be made in " + Utf8(base);
        return false;
    }

    Job* j = new Job;
    j->device = device;
    device->AddRef();
    j->stereo = stereo;
    j->frames = std::min(std::max(frames, 1), 16);
    j->dir = dir;
    j->dirUtf8 = Utf8(dir);
    auto slot = [](const Target& t) {
        Slot s;
        s.desc = t.desc;
        s.format = t.format;
        return s;
    };
    for (int k = 0; k < j->frames; k++) {
        if (stereo) {
            j->slots.push_back(slot(eyes[0]));
            j->slots.push_back(slot(eyes[1]));
        } else {
            j->slots.push_back(slot(menu));
        }
    }
    if (stereo && hud.desc.Width && Supported(hud.format)) {
        j->hudSlot = (int)j->slots.size();
        j->slots.push_back(slot(hud));
    }
    if (stereo && warp && Supported(warp->format)) {
        // the field files are raw: a pair less when a burst would come near 400 MB (DLAA)
        const UINT64 fields = 2ull * 8 * warp->fieldW * warp->fieldH;
        j->maxPairs = kMaxPairs * fields > 200000000 ? kMaxPairs - 1 : kMaxPairs;
        j->pairSaved.assign(j->maxPairs, 0);
        j->warpSlot = (int)j->slots.size();
        j->dump.format = warp->format;
        j->dump.maxWarp = warp->maxWarp;
        j->dump.worldScale = warp->worldScale;
        for (int p = 0; p < j->maxPairs; p++)
            for (int i = 0; i < 4; i++) {
                Slot s;
                s.kind = i < 2 ? kWarpSource : kWarpField;
                s.pair = p;
                s.desc = i < 2 ? warp->src[i] : warp->field[i - 2];
                s.format = warp->format;
                if (i >= 2) s.desc.Width = warp->fieldW, s.desc.Height = warp->fieldH;
                j->slots.push_back(s);
            }
    }
    // (the worker owns j from here; it takes g_m, held here until this returns, before it frees j)
    const std::string where = j->dirUtf8;
    const int n = j->frames;
    try {
        std::thread(Worker, j).detach();
    } catch (...) {
        device->Release();
        delete j;
        msg = "no worker thread";
        return false;
    }
    g_phase = kPreparing;
    msg = where;
    Log("screenshot: capturing the next %d headset frames (%s) into %s", n, stereo ? "both eyes" : "menu screen",
        where.c_str());
    return true;
}

bool Busy()
{
    std::lock_guard<std::mutex> lock(g_m);
    return g_phase != kIdle;
}

bool Recording()
{
    return g_recording.load();
}

void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* const img[4], const bool warped[2], const WarpFrame* warp)
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_phase != kArmed || !g_job || g_frameOpen || g_pairOpen) return;
    Job& j = *g_job;
    const int k = g_taken;
    const bool burst = k < j.frames;  // else only the warp dump's last pairs are missing
    bool frame = false;
    if (burst && j.stereo) {
        Slot& l = j.slots[2 * k];
        Slot& r = j.slots[2 * k + 1];
        if (img[0] && img[1] && Fits(l, img[0]->GetDesc()) && Fits(r, img[1]->GetDesc())) {
            l.name = warpdump::FrameName(k + 1, 0, warped[0]);
            r.name = warpdump::FrameName(k + 1, 1, warped[1]);
            CopyInto(cl, img[0], l);
            CopyInto(cl, img[1], r);
            g_open.push_back(2 * k);
            g_open.push_back(2 * k + 1);
            frame = true;
            (warped[0] || warped[1] ? j.warped : j.plain)++;
        }
        if (img[2] && j.hudSlot >= 0 && !g_hudTaken && Fits(j.slots[j.hudSlot], img[2]->GetDesc())) {
            Slot& h = j.slots[j.hudSlot];
            h.name = L"hud.png";
            CopyInto(cl, img[2], h);
            g_open.push_back(j.hudSlot);
            g_hudTaken = true;
        }
    } else if (burst && img[3] && Fits(j.slots[k], img[3]->GetDesc())) {
        j.slots[k].name = L"frame" + std::to_wstring(k + 1) + L"_menu.png";
        CopyInto(cl, img[3], j.slots[k]);
        g_open.push_back(k);
        frame = true;
    }
    // (a pair is copied with the first headset frame of the burst, or after it, that comes from it)
    if (warp && j.maxPairs && (frame || !burst)) {
        // (an interpolated frame's older pair first: the pairs stay in order)
        const int prev = frame && warp->interp ? RecordPair(cl, j, warp->prev, warp->prevSrc, warp->prevField) : -1;
        const int pair = RecordPair(cl, j, warp->pair, warp->src, warp->field);
        if (frame) {
            warpdump::Frame f;
            f.number = k + 1;
            f.pair = pair;
            f.displayTime = warp->displayTime;
            f.debug = warp->debug;
            for (int e = 0; e < 2; e++) f.warped[e] = warped[e], f.f[e] = warped[e] || warp->interp ? warp->f[e] : 0;
            f.interp = warp->interp;
            f.prev = prev;
            j.dump.frames.push_back(f);
            if (warp->pair.seq) j.pairSeen = true;
        }
    }
    if (frame) {
        g_taken++;
        g_frameOpen = true;
        g_lastFrame = GetTickCount64();
    }
    if (!burst) j.tail++;
    if (g_taken >= j.frames && (!j.pairSeen || (int)j.dump.pairs.size() >= j.maxPairs || j.tail >= kTailFrames)) {
        g_phase = kDone;
        g_recording = false;
    }
    if (!g_open.empty()) g_hasOpen = true;
}

void Submitted(ID3D12Fence* fence, uint64_t value)
{
    if (!g_hasOpen.load()) return;
    std::lock_guard<std::mutex> lock(g_m);
    if (g_job) {
        Job& j = *g_job;
        for (int si : g_open) {
            Slot& s = j.slots[si];
            if (fence) {
                fence->AddRef();
                s.fence = fence;
                s.value = value;
                g_ready.push_back(si);
            } else if (si == j.hudSlot) {
                g_hudTaken = false;  // not submitted: taken again with a later frame
            }
        }
        for (int i = fence ? 0 : g_pairOpen; i > 0; i--) j.dump.pairs.pop_back();
        if (!fence && g_frameOpen) {
            if (!j.dump.frames.empty() && j.dump.frames.back().number == g_taken) j.dump.frames.pop_back();
            g_taken--;
            if (j.stereo) {
                const bool w = j.slots[2 * g_taken].name.find(L"_warped") != std::wstring::npos ||
                               j.slots[2 * g_taken + 1].name.find(L"_warped") != std::wstring::npos;
                (w ? j.warped : j.plain)--;
            }
        }
        if (!fence && (g_frameOpen || g_pairOpen) && g_phase == kDone) {
            g_phase = kArmed;
            g_recording = true;
        }
    }
    g_open.clear();
    g_frameOpen = false, g_pairOpen = 0;
    g_hasOpen = false;
    g_cv.notify_one();
}

} // namespace shot
