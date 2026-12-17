#pragma once
#include <windows.h>
#include <dxgiformat.h>
#include <wincodec.h>

#include <cstdint>
#include <string>
#include <vector>

// The spacewarp dump of a screenshot burst (shot.cpp writes it, tests/warptest.cpp -replay reads it):
// per captured game pair and eye the motion field and the source image the warp sampled, and per
// headset frame which pair was warped by how much. Files and format: docs/spacewarp.md, "Replay".
namespace warpdump {

struct Eye {
    uint32_t useW = 0, useH = 0;  // the field's extent in use (texels): what the field file holds
    uint32_t texW = 0, texH = 0;  // the field texture's size
    uint32_t w = 0, h = 0;        // the source image's size (and the warp target's)
    float    pose[7] = {};        // raw LOCAL-space eye pose it was rendered from: orientation x y z w, position x y z (m)
    float    tan[4] = {};         // its projection tangents: left, right, bottom, top
};

struct Pair {
    int      index = -1;       // its number in the file names
    uint64_t frame = 0;        // game frame number (consecutive pairs: + 1)
    uint64_t seq = 0;          // publication order
    int64_t  displayTime = 0;  // the XrTime it was rendered for (ns)
    double   dtGame = 0;       // the game frame interval f is in units of (s; smoothed)
    double   dtRaw = 0;        // the measured interval from the previous game frame to this one (s)
    Eye      eye[2];
};

struct Frame {
    int     number = 0;       // frame<number>_* of the burst
    int     pair = -1;        // index of its pair (-1: none in the dump)
    int64_t displayTime = 0;  // the headset frame's predicted display time (XrTime, ns)
    bool    debug = false;    // spacewarpDebug=1: the field as colour
    bool    warped[2] = {};   // else the plain copy of the source
    float   f[2] = {};        // extrapolation in game frames (0: plain)
    // spacewarpInterp=1: f of the way from pair 'prev' to 'pair' (f = 1, prev -1: the plain copy of 'pair')
    bool    interp = false;
    int     prev = -1;
};

struct Dump {
    DXGI_FORMAT        format = DXGI_FORMAT_UNKNOWN;  // the source's and the warp target's
    float              maxWarp = 0;                   // the warp's limit (warp.cpp kMaxWarp)
    float              worldScale = 0;                // game units per metre (0: not in the file)
    std::vector<Pair>  pairs;
    std::vector<Frame> frames;
};

std::wstring SrcName(int pair, int eye);
std::wstring FieldName(int pair, int eye);
std::wstring FrameName(int number, int eye, bool warped);

bool IsBgra(DXGI_FORMAT f);
bool IsSrgb(DXGI_FORMAT f);

// Rows of 4-byte pixels (bgra or rgba) -> 24-bit BGR rows (stride: 4-byte aligned), alpha dropped.
// encode: linear values to sRGB-encoded ones (a UNORM swapchain is shown as linear light).
void ToBgr24(const uint8_t* rows, size_t pitch, uint32_t w, uint32_t h, bool bgra, bool encode, std::vector<uint8_t>& out,
             uint32_t& stride);
// 24-bit BGR PNG.
HRESULT WritePng(IWICImagingFactory* wic, const std::wstring& path, uint32_t w, uint32_t h, uint32_t stride,
                 std::vector<uint8_t>& px);
HRESULT ReadPng(IWICImagingFactory* wic, const std::wstring& path, uint32_t& w, uint32_t& h, uint32_t& stride,
                std::vector<uint8_t>& px);
// The field: w x h texels of 4 halves, rows tightly packed.
bool WriteField(const std::wstring& path, const uint8_t* rows, size_t pitch, uint32_t w, uint32_t h);
bool ReadField(const std::wstring& path, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
// The text header, warp.txt in 'dir' (with trailing backslash).
bool WriteHeader(const std::wstring& dir, const Dump& d);
bool ReadHeader(const std::wstring& dir, Dump& d);

} // namespace warpdump
