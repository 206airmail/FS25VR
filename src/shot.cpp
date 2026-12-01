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
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace shot {
namespace {

enum Phase { kIdle, kPreparing, kArmed, kDone };

struct Slot {
    D3D12_RESOURCE_DESC                desc{};  // the image it takes (a copy only from an image like it)
    DXGI_FORMAT                        format = DXGI_FORMAT_UNKNOWN;  // colour format (sRGB or linear)
    ID3D12Resource*                    buf = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64                             total = 0;
    std::wstring                       name;  // file name, set when recorded
    ID3D12Fence*                       fence = nullptr;  // (a reference) the copy is done at value
    UINT64                             value = 0;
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
};

std::mutex              g_m;
std::condition_variable g_cv;
Phase                   g_phase = kIdle;
Job*                    g_job = nullptr;   // while armed / done (the worker owns it)
int                     g_taken = 0;       // frames recorded (submitted or in the open list)
bool                    g_hudTaken = false;
bool                    g_frameOpen = false;  // the open list holds a frame (not only the HUD)
std::vector<int>        g_open;            // slots recorded into the list not yet submitted
std::deque<int>         g_ready;           // submitted slots, for the worker
ULONGLONG               g_lastFrame = 0;   // tick of the last recorded frame (or of arming)
std::atomic<bool>       g_recording{false};
std::atomic<bool>       g_hasOpen{false};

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

void CopyInto(ID3D12GraphicsCommandList* cl, ID3D12Resource* img, const Slot& s)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = img;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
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
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cl->ResourceBarrier(1, &b);
}

// Linear 8-bit value -> sRGB-encoded 8-bit value (a UNORM swapchain is shown as linear light).
const uint8_t* LinearToSrgb()
{
    static uint8_t lut[256];
    static std::once_flag once;
    std::call_once(once, [] {
        for (int i = 0; i < 256; i++) {
            const double l = i / 255.0;
            const double s = l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1.0 / 2.4) - 0.055;
            lut[i] = (uint8_t)std::lround(std::min(std::max(s, 0.0), 1.0) * 255.0);
        }
    });
    return lut;
}

// The slot's mapped pixels -> 24-bit BGR rows (alpha dropped: the HUD's premultiplied colour is its
// picture over black), sRGB-encoded.
bool Convert(const Slot& s, const uint8_t* mapped, std::vector<uint8_t>& out, UINT& stride)
{
    const UINT w = (UINT)s.desc.Width, h = s.desc.Height;
    const bool bgra = s.format == DXGI_FORMAT_B8G8R8A8_UNORM || s.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const bool srgb = s.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || s.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const uint8_t* lut = srgb ? nullptr : LinearToSrgb();
    stride = (w * 3 + 3) & ~3u;
    out.resize((size_t)stride * h);
    for (UINT y = 0; y < h; y++) {
        const uint8_t* src = mapped + s.fp.Offset + (size_t)y * s.fp.Footprint.RowPitch;
        uint8_t* dst = out.data() + (size_t)y * stride;
        for (UINT x = 0; x < w; x++, src += 4, dst += 3) {
            uint8_t r = bgra ? src[2] : src[0], g = src[1], b = bgra ? src[0] : src[2];
            if (lut) r = lut[r], g = lut[g], b = lut[b];
            dst[0] = b, dst[1] = g, dst[2] = r;
        }
    }
    return true;
}

HRESULT WritePng(IWICImagingFactory* wic, const std::wstring& path, UINT w, UINT h, UINT stride, std::vector<uint8_t>& px)
{
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    IPropertyBag2* props = nullptr;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &props);
    if (SUCCEEDED(hr)) hr = frame->Initialize(props);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat24bppBGR) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = frame->WritePixels(h, stride, (UINT)px.size(), px.data());
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (props) props->Release();
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    return hr;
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
    if (!why) {
        std::vector<uint8_t> px;
        UINT stride = 0;
        Convert(s, (const uint8_t*)p, px, stride);
        D3D12_RANGE none{0, 0};
        s.buf->Unmap(0, &none);
        if (!wic) why = "WIC is not available";
        else if (FAILED(hr = WritePng(wic, j.dir + s.name, (UINT)s.desc.Width, s.desc.Height, stride, px)))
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
                                                      nullptr, IID_PPV_ARGS(&s.buf))))
            why = "the readback buffers could not be made (out of memory?)";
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
            if (Save(*j, j->slots[si], wic, ev)) saved++;
        }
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
        g_frameOpen = false;
        g_ready.clear();
        g_phase = kIdle;
        g_recording = false;
    }
    j->device->Release();
    delete j;
}

} // namespace

bool Start(ID3D12Device* device, bool stereo, const Target eyes[2], const Target& hud, const Target& menu, int frames,
           std::string& msg)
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

bool Recording()
{
    return g_recording.load();
}

void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* const img[4], const bool warped[2])
{
    std::lock_guard<std::mutex> lock(g_m);
    if (g_phase != kArmed || !g_job || g_frameOpen) return;
    Job& j = *g_job;
    const int k = g_taken;
    if (k >= j.frames) return;
    bool frame = false;
    if (j.stereo) {
        Slot& l = j.slots[2 * k];
        Slot& r = j.slots[2 * k + 1];
        if (img[0] && img[1] && Fits(l, img[0]->GetDesc()) && Fits(r, img[1]->GetDesc())) {
            const std::wstring pre = L"frame" + std::to_wstring(k + 1);
            l.name = pre + (warped[0] ? L"_left_warped.png" : L"_left_plain.png");
            r.name = pre + (warped[1] ? L"_right_warped.png" : L"_right_plain.png");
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
    } else if (img[3] && Fits(j.slots[k], img[3]->GetDesc())) {
        j.slots[k].name = L"frame" + std::to_wstring(k + 1) + L"_menu.png";
        CopyInto(cl, img[3], j.slots[k]);
        g_open.push_back(k);
        frame = true;
    }
    if (frame) {
        g_taken++;
        g_frameOpen = true;
        g_lastFrame = GetTickCount64();
        if (g_taken >= j.frames) {
            g_phase = kDone;
            g_recording = false;
        }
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
        if (!fence && g_frameOpen) {
            g_taken--;
            if (j.stereo) {
                const bool w = j.slots[2 * g_taken].name.find(L"_warped") != std::wstring::npos ||
                               j.slots[2 * g_taken + 1].name.find(L"_warped") != std::wstring::npos;
                (w ? j.warped : j.plain)--;
            }
            if (g_phase == kDone) {
                g_phase = kArmed;
                g_recording = true;
            }
        }
    }
    g_open.clear();
    g_frameOpen = false;
    g_hasOpen = false;
    g_cv.notify_one();
}

} // namespace shot
