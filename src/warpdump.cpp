// The spacewarp dump's files: see warpdump.h.
#include "warpdump.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace warpdump {
namespace {

// Linear 8-bit value -> sRGB-encoded 8-bit value.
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

const wchar_t* EyeName(int eye)
{
    return eye ? L"_right" : L"_left";
}

} // namespace

std::wstring SrcName(int pair, int eye)
{
    return L"pair" + std::to_wstring(pair) + EyeName(eye) + L"_src.png";
}

std::wstring FieldName(int pair, int eye)
{
    return L"pair" + std::to_wstring(pair) + EyeName(eye) + L"_field.f16";
}

std::wstring FrameName(int number, int eye, bool warped)
{
    return L"frame" + std::to_wstring(number) + EyeName(eye) + (warped ? L"_warped.png" : L"_plain.png");
}

bool IsBgra(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

bool IsSrgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

void ToBgr24(const uint8_t* rows, size_t pitch, uint32_t w, uint32_t h, bool bgra, bool encode, std::vector<uint8_t>& out,
             uint32_t& stride)
{
    const uint8_t* lut = encode ? LinearToSrgb() : nullptr;
    stride = (w * 3 + 3) & ~3u;
    out.resize((size_t)stride * h);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* src = rows + y * pitch;
        uint8_t* dst = out.data() + (size_t)y * stride;
        for (uint32_t x = 0; x < w; x++, src += 4, dst += 3) {
            uint8_t r = bgra ? src[2] : src[0], g = src[1], b = bgra ? src[0] : src[2];
            if (lut) r = lut[r], g = lut[g], b = lut[b];
            dst[0] = b, dst[1] = g, dst[2] = r;
        }
    }
}

HRESULT WritePng(IWICImagingFactory* wic, const std::wstring& path, uint32_t w, uint32_t h, uint32_t stride,
                 std::vector<uint8_t>& px)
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

HRESULT ReadPng(IWICImagingFactory* wic, const std::wstring& path, uint32_t& w, uint32_t& h, uint32_t& stride,
                std::vector<uint8_t>& px)
{
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    WICPixelFormatGUID fmt{};
    UINT fw = 0, fh = 0;
    HRESULT hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = frame->GetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat24bppBGR) hr = E_FAIL;
    if (SUCCEEDED(hr)) hr = frame->GetSize(&fw, &fh);
    if (SUCCEEDED(hr)) {
        w = fw, h = fh;
        stride = (w * 3 + 3) & ~3u;
        px.resize((size_t)stride * h);
        hr = frame->CopyPixels(nullptr, stride, (UINT)px.size(), px.data());
    }
    if (frame) frame->Release();
    if (dec) dec->Release();
    return hr;
}

bool WriteField(const std::wstring& path, const uint8_t* rows, size_t pitch, uint32_t w, uint32_t h)
{
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return false;
    bool ok = true;
    for (uint32_t y = 0; y < h && ok; y++) ok = fwrite(rows + y * pitch, 8, w, f) == w;
    return fclose(f) == 0 && ok;
}

bool ReadField(const std::wstring& path, uint32_t w, uint32_t h, std::vector<uint8_t>& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    out.resize((size_t)w * h * 8);
    const bool ok = fread(out.data(), 8, (size_t)w * h, f) == (size_t)w * h && fgetc(f) == EOF;
    fclose(f);
    return ok;
}

bool WriteHeader(const std::wstring& dir, const Dump& d)
{
    FILE* f = _wfopen((dir + L"warp.txt").c_str(), L"wb");
    if (!f) return false;
    fprintf(f, "fs25vr-warpdump 1\nformat %d\nmaxWarp %.9g\n", (int)d.format, d.maxWarp);
    if (d.worldScale > 0) fprintf(f, "worldScale %.9g\n", d.worldScale);
    for (const Pair& p : d.pairs) {
        fprintf(f, "pair %d frame %llu seq %llu displayTime %lld dtGame %.9g dtRaw %.9g\n", p.index, (unsigned long long)p.frame,
                (unsigned long long)p.seq, (long long)p.displayTime, p.dtGame, p.dtRaw);
        for (int e = 0; e < 2; e++) {
            const Eye& y = p.eye[e];
            fprintf(f, "eye %d %d use %u %u tex %u %u image %u %u pose %.9g %.9g %.9g %.9g %.9g %.9g %.9g tan %.9g %.9g %.9g %.9g\n",
                    p.index, e, y.useW, y.useH, y.texW, y.texH, y.w, y.h, y.pose[0], y.pose[1], y.pose[2], y.pose[3], y.pose[4],
                    y.pose[5], y.pose[6], y.tan[0], y.tan[1], y.tan[2], y.tan[3]);
        }
    }
    for (const Frame& r : d.frames) {
        fprintf(f, "frame %d pair %d displayTime %lld debug %d warped %d %d f %.9g %.9g", r.number, r.pair,
                (long long)r.displayTime, r.debug ? 1 : 0, r.warped[0] ? 1 : 0, r.warped[1] ? 1 : 0, r.f[0], r.f[1]);
        const bool drawn = r.warped[0] || r.warped[1];
        fprintf(f, " method %s prev %d\n", !drawn ? "plain" : r.interp ? "interpolated" : "extrapolated", r.interp ? r.prev : -1);
    }
    const bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

bool ReadHeader(const std::wstring& dir, Dump& d)
{
    d = Dump{};
    FILE* f = _wfopen((dir + L"warp.txt").c_str(), L"rb");
    if (!f) return false;
    char line[1024];
    int version = 0;
    bool ok = fgets(line, sizeof(line), f) && sscanf(line, "fs25vr-warpdump %d", &version) == 1 && version == 1;
    while (ok && fgets(line, sizeof(line), f)) {
        int i = 0, e = 0, a = 0, b = 0, c = 0;
        long long t = 0;
        if (!strncmp(line, "format ", 7)) {
            ok = sscanf(line, "format %d", &i) == 1;
            d.format = (DXGI_FORMAT)i;
        } else if (!strncmp(line, "maxWarp ", 8)) {
            ok = sscanf(line, "maxWarp %f", &d.maxWarp) == 1;
        } else if (!strncmp(line, "worldScale ", 11)) {
            ok = sscanf(line, "worldScale %f", &d.worldScale) == 1;
        } else if (!strncmp(line, "pair ", 5)) {
            Pair p;
            unsigned long long frame = 0, seq = 0;
            ok = sscanf(line, "pair %d frame %llu seq %llu displayTime %lld dtGame %lf dtRaw %lf", &p.index, &frame, &seq, &t,
                        &p.dtGame, &p.dtRaw) == 6;
            p.frame = frame, p.seq = seq, p.displayTime = t;
            d.pairs.push_back(p);
        } else if (!strncmp(line, "eye ", 4)) {
            Eye y;
            ok = sscanf(line, "eye %d %d use %u %u tex %u %u image %u %u pose %f %f %f %f %f %f %f tan %f %f %f %f", &i, &e,
                        &y.useW, &y.useH, &y.texW, &y.texH, &y.w, &y.h, &y.pose[0], &y.pose[1], &y.pose[2], &y.pose[3],
                        &y.pose[4], &y.pose[5], &y.pose[6], &y.tan[0], &y.tan[1], &y.tan[2], &y.tan[3]) == 19 &&
                 !d.pairs.empty() && i == d.pairs.back().index && (e == 0 || e == 1) && y.useW && y.useH && y.useW <= y.texW &&
                 y.useH <= y.texH && y.texW <= 16384 && y.texH <= 16384 && y.w && y.h && y.w <= 16384 && y.h <= 16384;
            if (ok) d.pairs.back().eye[e] = y;
        } else if (!strncmp(line, "frame ", 6)) {
            Frame r;
            ok = sscanf(line, "frame %d pair %d displayTime %lld debug %d warped %d %d f %f %f", &r.number, &r.pair, &t, &a, &b,
                        &c, &r.f[0], &r.f[1]) == 8;
            char method[16] = {};  // (older dumps end here: extrapolated or plain)
            const char* tail = strstr(line, " method ");
            if (ok && tail && sscanf(tail, " method %15s prev %d", method, &r.prev) == 2) r.interp = !strcmp(method, "interpolated");
            r.displayTime = t, r.debug = a != 0, r.warped[0] = b != 0, r.warped[1] = c != 0;
            d.frames.push_back(r);
        }
    }
    fclose(f);
    for (const Pair& p : d.pairs) ok = ok && p.eye[0].w && p.eye[1].w;
    return ok && d.format != DXGI_FORMAT_UNKNOWN;
}

} // namespace warpdump
