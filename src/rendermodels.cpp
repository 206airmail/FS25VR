// Runtime controller models (#40): see rendermodels.h.
//
// Flow (XR_EXT_render_model, XR_EXT_interaction_render_model): after an xrSyncActions that queued
// XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT (or a profile change), enumerate the
// interaction render model IDs; for each new ID create the render model, read its properties (the
// asset's cache UUID, the number of animatable nodes) and create its space. Each asset UUID loads
// once, on a thread of its own: create the asset, copy its glTF binary and the animatable nodes'
// names, destroy it, parse the GLB (cgltf), decode the textures (WIC) and build their mips. The
// compositor uploads it once (default heap buffers and textures) on its queue. Each frame: the hand
// each model belongs to (xrGetRenderModelPoseTopLevelUserPathEXT), the model space located at the
// display time (drawn while its pose is valid) and the node states (pose
// relative to the parent, replacing the asset's own transform; not visible hides the subtree).

#include "rendermodels.h"
#include "config.h"
#include "log.h"

#include <d3dcompiler.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#define CGLTF_IMPLEMENTATION
#include "third_party/cgltf.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace {

// ---------------------------------------------------------------------------------------------
// Math: 3x4 row-major affine matrices (rotation/scale | translation)

struct M34 {
    float m[3][4];
};

M34 Identity()
{
    M34 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = 1;
    return r;
}

M34 Mul(const M34& a, const M34& b)
{
    M34 r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (j == 3 ? a.m[i][3] : 0.0f);
    return r;
}

M34 FromPose(const XrPosef& p)
{
    const float x = p.orientation.x, y = p.orientation.y, z = p.orientation.z, w = p.orientation.w;
    M34 r;
    r.m[0][0] = 1 - 2 * (y * y + z * z), r.m[0][1] = 2 * (x * y - w * z), r.m[0][2] = 2 * (x * z + w * y);
    r.m[1][0] = 2 * (x * y + w * z), r.m[1][1] = 1 - 2 * (x * x + z * z), r.m[1][2] = 2 * (y * z - w * x);
    r.m[2][0] = 2 * (x * z - w * y), r.m[2][1] = 2 * (y * z + w * x), r.m[2][2] = 1 - 2 * (x * x + y * y);
    r.m[0][3] = p.position.x, r.m[1][3] = p.position.y, r.m[2][3] = p.position.z;
    return r;
}

// a glTF (column-major 4x4) matrix
M34 FromColumns(const float c[16])
{
    M34 r;
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 4; col++) r.m[row][col] = c[col * 4 + row];
    return r;
}

double Ms(LARGE_INTEGER a, LARGE_INTEGER b)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
}

LARGE_INTEGER Now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t;
}

std::string UuidText(const XrUuidEXT& u)
{
    char s[33];
    for (int i = 0; i < 16; i++) snprintf(s + i * 2, 3, "%02x", u.data[i]);
    return s;
}

// ---------------------------------------------------------------------------------------------
// State

struct Fn {
    PFN_xrCreateRenderModelEXT                  create = nullptr;
    PFN_xrDestroyRenderModelEXT                 destroy = nullptr;
    PFN_xrGetRenderModelPropertiesEXT           props = nullptr;
    PFN_xrCreateRenderModelSpaceEXT             space = nullptr;
    PFN_xrCreateRenderModelAssetEXT             createAsset = nullptr;
    PFN_xrDestroyRenderModelAssetEXT            destroyAsset = nullptr;
    PFN_xrGetRenderModelAssetDataEXT            assetData = nullptr;
    PFN_xrGetRenderModelAssetPropertiesEXT      assetProps = nullptr;
    PFN_xrGetRenderModelStateEXT                state = nullptr;
    PFN_xrEnumerateInteractionRenderModelIdsEXT enumerate = nullptr;
    PFN_xrGetRenderModelPoseTopLevelUserPathEXT topLevel = nullptr;
};

struct Vertex {
    float p[3], n[3], uv[2], c[4];
};
struct Prim {
    uint32_t first = 0, count = 0;  // into the index buffer (absolute vertex indices)
    int      material = -1;
};
struct Node {
    int parent = -1;  // in the scene (-1: a root)
    int mesh = -1;
    int primFirst = 0, primCount = 0;
    M34 local = Identity();
};
struct Material {
    float base[4] = {1, 1, 1, 1};
    float emissive[3] = {0, 0, 0};
    int   image = -1;      // into Asset::images (-1: untextured)
    float cutoff = -1.0f;  // alpha below it is discarded (-1: opaque)
};
struct Image {
    uint32_t w = 0, h = 0, mips = 0;
    std::vector<uint8_t> rgba;  // every mip level, largest first, tightly packed
};

enum : int { kLoading = 0, kParsed = 1, kReady = 2, kFailed = 3 };

struct Asset {
    XrUuidEXT        uuid{};
    std::atomic<int> state{kLoading};
    std::atomic<bool> cancel{false};
    std::atomic<bool> inXr{false};  // its loader is (or is about to be) inside an OpenXR call
    // written by the loader before state = kParsed, read only by the compositor after it
    std::vector<Vertex>   verts;
    std::vector<uint32_t> idx;
    std::vector<Prim>     prims;
    std::vector<Node>     nodes;
    std::vector<int>      order;   // scene nodes, parents before children
    std::vector<int>      animOf;  // per node: its animatable node index (-1: none)
    std::vector<Material> mats;
    std::vector<Image>    images;
    uint32_t              animCount = 0;
    // GPU (compositor)
    ID3D12Resource*              vb = nullptr;
    ID3D12Resource*              ib = nullptr;
    D3D12_VERTEX_BUFFER_VIEW     vbv{};
    D3D12_INDEX_BUFFER_VIEW      ibv{};
    std::vector<ID3D12Resource*> tex;
    std::vector<int>             slot;  // per image: its SRV slot (0: the null descriptor)

    void DropGpu()
    {
        if (vb) vb->Release();
        if (ib) ib->Release();
        vb = ib = nullptr;
        for (ID3D12Resource*& t : tex)
            if (t) t->Release();
        tex.clear();
        slot.clear();
    }
};

struct Model {
    XrRenderModelIdEXT id = XR_NULL_RENDER_MODEL_ID_EXT;
    XrRenderModelEXT   handle = XR_NULL_HANDLE;
    XrSpace            space = XR_NULL_HANDLE;
    XrUuidEXT          uuid{};
    uint32_t           animCount = 0;
    int                hand = -1;
    bool               failed = false;
    std::shared_ptr<Asset> asset;
    bool               located = false;  // this frame (drawn)
    uint64_t           locatedFrame = 0;  // the last frame it was (0: never)
    std::vector<XrRenderModelNodeStateEXT> states;
    std::vector<M34>     world;  // per node, local space (this frame)
    std::vector<uint8_t> vis;
    XrVector3f         origin{};
};

struct State {
    bool       enabled = false;
    XrInstance instance = XR_NULL_HANDLE;
    XrSession  session = XR_NULL_HANDLE;
    XrPath     hands[2] = {XR_NULL_PATH, XR_NULL_PATH};
    Fn         fn;
    std::vector<Model> models;
    uint64_t   frame = 0;
    bool       handsDirty = true;
    XrRenderModelIdEXT logged[2] = {~0ull, ~0ull};  // the model each hand was last logged with (0: mesh)
    bool       loggedNone = false;
} R;

std::atomic<bool> g_refresh{false};
// assets by UUID (kept across sessions while the device lives)
std::vector<std::shared_ptr<Asset>> g_cache;
std::vector<std::pair<HANDLE, std::shared_ptr<Asset>>> g_threads;

// ---------------------------------------------------------------------------------------------
// Loading (loader thread)

struct Job {
    std::shared_ptr<Asset> asset;
    XrSession session = XR_NULL_HANDLE;
    Fn        fn;
    uint32_t  animCount = 0;
};

bool Fail(Asset& a, const char* what, long code)
{
    Log("render models: asset %s: %s (%ld); its hands use the built-in mesh", UuidText(a.uuid).c_str(), what, code);
    return false;
}

// sRGB <-> linear for the mip chain (box filter in linear light)
float g_toLinear[256];
uint8_t g_toSrgb[4096];
void FillSrgbTables()
{
    for (int i = 0; i < 256; i++) {
        const float c = i / 255.0f;
        g_toLinear[i] = c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    }
    for (int i = 0; i < 4096; i++) {
        const float l = i / 4095.0f;
        const float c = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1 / 2.4f) - 0.055f;
        g_toSrgb[i] = (uint8_t)std::clamp((int)lroundf(c * 255.0f), 0, 255);
    }
}
void InitSrgbTables()
{
    static std::once_flag once;  // (loaders run at the same time)
    std::call_once(once, FillSrgbTables);
}

bool Decode(IWICImagingFactory* wic, const uint8_t* data, size_t size, Image& out)
{
    if (!wic || !data || !size || size > 0x7fffffff) return false;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    UINT w = 0, h = 0;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(data), (DWORD)size);
    if (SUCCEEDED(hr)) hr = wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &dec);
    if (SUCCEEDED(hr)) hr = dec->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr))
        hr = conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                              WICBitmapPaletteTypeCustom);
    if (SUCCEEDED(hr)) hr = conv->GetSize(&w, &h);
    if (SUCCEEDED(hr) && (w == 0 || h == 0 || w > 8192 || h > 8192)) hr = E_FAIL;
    // the mip chain: (4/3 of the base level at most)
    uint32_t mips = 1;
    size_t total = 0;
    for (uint32_t mw = w, mh = h;; mips++) {
        total += (size_t)mw * mh * 4;
        if (mw == 1 && mh == 1) break;
        mw = std::max(mw / 2, 1u), mh = std::max(mh / 2, 1u);
    }
    if (SUCCEEDED(hr)) {
        try {
            out.rgba.resize(total);
        } catch (...) {
            hr = E_OUTOFMEMORY;
        }
    }
    if (SUCCEEDED(hr)) hr = conv->CopyPixels(nullptr, w * 4, w * h * 4, out.rgba.data());
    for (IUnknown* u : {(IUnknown*)conv, (IUnknown*)frame, (IUnknown*)dec, (IUnknown*)stream})
        if (u) u->Release();
    if (FAILED(hr)) {
        out.rgba.clear();
        return false;
    }
    out.w = w, out.h = h, out.mips = mips;
    // each level from the one above: 2x2 boxes (clamped at odd edges), colour in linear light
    InitSrgbTables();
    size_t srcOff = 0;
    for (uint32_t m = 1, sw = w, sh = h; m < mips; m++) {
        const uint32_t dw = std::max(sw / 2, 1u), dh = std::max(sh / 2, 1u);
        const size_t dstOff = srcOff + (size_t)sw * sh * 4;
        const uint8_t* s = out.rgba.data() + srcOff;
        uint8_t* d = out.rgba.data() + dstOff;
        for (uint32_t y = 0; y < dh; y++)
            for (uint32_t x = 0; x < dw; x++) {
                const uint32_t x0 = std::min(x * 2, sw - 1), x1 = std::min(x * 2 + 1, sw - 1);
                const uint32_t y0 = std::min(y * 2, sh - 1), y1 = std::min(y * 2 + 1, sh - 1);
                const uint8_t* p[4] = {s + ((size_t)y0 * sw + x0) * 4, s + ((size_t)y0 * sw + x1) * 4,
                                       s + ((size_t)y1 * sw + x0) * 4, s + ((size_t)y1 * sw + x1) * 4};
                uint8_t* o = d + ((size_t)y * dw + x) * 4;
                for (int c = 0; c < 3; c++) {
                    const float l = (g_toLinear[p[0][c]] + g_toLinear[p[1][c]] + g_toLinear[p[2][c]] + g_toLinear[p[3][c]]) * 0.25f;
                    o[c] = g_toSrgb[std::clamp((int)(l * 4095.0f + 0.5f), 0, 4095)];
                }
                o[3] = (uint8_t)((p[0][3] + p[1][3] + p[2][3] + p[3][3] + 2) / 4);
            }
        srcOff = dstOff;
        sw = dw, sh = dh;
    }
    return true;
}

cgltf_result NoFiles(const cgltf_memory_options*, const cgltf_file_options*, const char*, cgltf_size*, void**)
{
    return cgltf_result_file_not_found;  // the asset is self-contained (GLB); never read the disk
}

// The GLB into the asset's CPU data. names: the animatable nodes, in node state order.
bool Parse(Asset& a, const std::vector<uint8_t>& glb, const std::vector<XrRenderModelAssetNodePropertiesEXT>& names,
           uint32_t& meshCount)
{
    cgltf_options opt{};
    opt.type = cgltf_file_type_glb;
    opt.file.read = NoFiles;
    cgltf_data* d = nullptr;
    cgltf_result cr = cgltf_parse(&opt, glb.data(), glb.size(), &d);
    if (cr == cgltf_result_success) cr = cgltf_load_buffers(&opt, d, nullptr);
    if (cr == cgltf_result_success) cr = cgltf_validate(d);
    if (cr != cgltf_result_success) {
        if (d) cgltf_free(d);
        return Fail(a, "the glTF binary could not be parsed (cgltf result)", (long)cr);
    }
    meshCount = (uint32_t)d->meshes_count;
    bool ok = true;
    try {
        // materials
        a.mats.resize(d->materials_count);
        unsigned emissiveTex = 0;
        std::vector<int> imageSlot(d->images_count, -2);  // -2: not decoded yet, -1: failed
        IWICImagingFactory* wic = nullptr;
        HRESULT whr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        if (FAILED(whr)) Log("render models: WIC unavailable (hr 0x%08x); models untextured", (unsigned)whr);
        for (size_t i = 0; i < d->materials_count && !a.cancel; i++) {
            const cgltf_material& m = d->materials[i];
            Material& o = a.mats[i];
            if (m.has_pbr_metallic_roughness) {
                std::copy(m.pbr_metallic_roughness.base_color_factor, m.pbr_metallic_roughness.base_color_factor + 4, o.base);
                const cgltf_texture* t = m.pbr_metallic_roughness.base_color_texture.texture;
                if (t && t->image) {
                    const size_t ii = cgltf_image_index(d, t->image);
                    if (imageSlot[ii] == -2) {
                        imageSlot[ii] = -1;
                        const cgltf_buffer_view* bv = t->image->buffer_view;
                        const uint8_t* p = bv ? cgltf_buffer_view_data(bv) : nullptr;
                        Image img;
                        if (p && Decode(wic, p, bv->size, img)) {
                            imageSlot[ii] = (int)a.images.size();
                            a.images.push_back(std::move(img));
                        } else {
                            Log("render models: asset %s: texture %zu could not be decoded (%s); that material is untextured",
                                UuidText(a.uuid).c_str(), ii, bv ? (t->image->mime_type ? t->image->mime_type : "?") : "not embedded");
                        }
                    }
                    o.image = imageSlot[ii];
                }
            }
            // emissive is factor x emissiveTexture: without that texture sampled, a factor meant to
            // scale it would light the whole material, so such a material gets no emission
            if (!m.emissive_texture.texture) std::copy(m.emissive_factor, m.emissive_factor + 3, o.emissive);
            else if (m.emissive_factor[0] + m.emissive_factor[1] + m.emissive_factor[2] > 0) emissiveTex++;
            if (m.has_emissive_strength)
                for (float& e : o.emissive) e *= m.emissive_strength.emissive_strength;
            if (m.alpha_mode == cgltf_alpha_mode_mask) o.cutoff = m.alpha_cutoff;
            else if (m.alpha_mode == cgltf_alpha_mode_blend) o.cutoff = 0.1f;  // (not blended: cut out what is nearly clear)
        }
        if (wic) wic->Release();
        if (emissiveTex)
            Log("render models: asset %s: %u materials have an emissive texture (not drawn: no emission for them)",
                UuidText(a.uuid).c_str(), emissiveTex);

        // meshes: every triangle primitive, its vertices and indices appended
        std::vector<std::pair<int, int>> meshPrims(d->meshes_count, {0, 0});
        std::vector<float> tmp;
        for (size_t mi = 0; mi < d->meshes_count && !a.cancel; mi++) {
            const cgltf_mesh& mesh = d->meshes[mi];
            meshPrims[mi].first = (int)a.prims.size();
            for (size_t pi = 0; pi < mesh.primitives_count; pi++) {
                const cgltf_primitive& pr = mesh.primitives[pi];
                if (pr.type != cgltf_primitive_type_triangles) continue;
                const cgltf_accessor *pos = nullptr, *nrm = nullptr, *uv = nullptr, *col = nullptr;
                for (size_t ai = 0; ai < pr.attributes_count; ai++) {
                    const cgltf_attribute& at = pr.attributes[ai];
                    if (at.type == cgltf_attribute_type_position) pos = at.data;
                    else if (at.type == cgltf_attribute_type_normal) nrm = at.data;
                    else if (at.type == cgltf_attribute_type_texcoord && at.index == 0) uv = at.data;
                    else if (at.type == cgltf_attribute_type_color && at.index == 0) col = at.data;
                }
                if (!pos || pos->type != cgltf_type_vec3 || !pos->count) continue;
                const size_t n = pos->count, base = a.verts.size();
                if (base + n > 4000000) throw std::length_error("too many vertices");
                a.verts.resize(base + n);
                for (size_t v = 0; v < n; v++) {
                    Vertex& o = a.verts[base + v];
                    o = {};
                    o.c[0] = o.c[1] = o.c[2] = o.c[3] = 1;
                }
                auto unpack = [&](const cgltf_accessor* acc, size_t comps, auto put) {
                    if (!acc || acc->count != n) return false;
                    const size_t nc = cgltf_num_components(acc->type);
                    if (nc < comps && !(comps == 4 && nc == 3)) return false;
                    tmp.resize(n * nc);
                    if (cgltf_accessor_unpack_floats(acc, tmp.data(), tmp.size()) != tmp.size()) return false;
                    for (size_t v = 0; v < n; v++) put(a.verts[base + v], &tmp[v * nc], nc);
                    return true;
                };
                if (!unpack(pos, 3, [](Vertex& o, const float* f, size_t) { std::copy(f, f + 3, o.p); })) {
                    a.verts.resize(base);
                    continue;
                }
                const bool haveNormals =
                    nrm && nrm->type == cgltf_type_vec3 && unpack(nrm, 3, [](Vertex& o, const float* f, size_t) { std::copy(f, f + 3, o.n); });
                if (uv && uv->type == cgltf_type_vec2) unpack(uv, 2, [](Vertex& o, const float* f, size_t) { std::copy(f, f + 2, o.uv); });
                if (col && (col->type == cgltf_type_vec3 || col->type == cgltf_type_vec4)) unpack(col, 4, [](Vertex& o, const float* f, size_t nc) { std::copy(f, f + nc, o.c); });
                Prim p;
                p.first = (uint32_t)a.idx.size();
                p.material = pr.material ? (int)cgltf_material_index(d, pr.material) : -1;
                if (pr.indices) {
                    const size_t ic = pr.indices->count - pr.indices->count % 3;
                    std::vector<uint32_t> ind(ic);
                    bool inRange = !ic || cgltf_accessor_unpack_indices(pr.indices, ind.data(), 4, ic) == ic;
                    for (uint32_t& i : ind) {
                        if (i >= n) inRange = false;
                        i += (uint32_t)base;
                    }
                    if (!inRange) {  // (cgltf_validate checks this too)
                        a.verts.resize(base);
                        continue;
                    }
                    a.idx.insert(a.idx.end(), ind.begin(), ind.end());
                } else {
                    for (size_t i = 0; i < n - n % 3; i++) a.idx.push_back((uint32_t)(base + i));
                }
                p.count = (uint32_t)(a.idx.size() - p.first);
                if (!p.count) {
                    a.verts.resize(base);
                    continue;
                }
                if (!haveNormals) {  // smooth normals from the triangles
                    for (uint32_t t = p.first; t + 3 <= p.first + p.count; t += 3) {
                        Vertex &v0 = a.verts[a.idx[t]], &v1 = a.verts[a.idx[t + 1]], &v2 = a.verts[a.idx[t + 2]];
                        const float e1[3] = {v1.p[0] - v0.p[0], v1.p[1] - v0.p[1], v1.p[2] - v0.p[2]};
                        const float e2[3] = {v2.p[0] - v0.p[0], v2.p[1] - v0.p[1], v2.p[2] - v0.p[2]};
                        const float c[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                        for (Vertex* v : {&v0, &v1, &v2])
                            for (int k = 0; k < 3; k++) v->n[k] += c[k];
                    }
                    for (size_t v = base; v < base + n; v++) {
                        float* nn = a.verts[v].n;
                        const float l = sqrtf(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]);
                        if (l > 1e-12f) nn[0] /= l, nn[1] /= l, nn[2] /= l;
                        else nn[0] = 0, nn[1] = 1, nn[2] = 0;
                    }
                }
                a.prims.push_back(p);
            }
            meshPrims[mi].second = (int)a.prims.size() - meshPrims[mi].first;
        }

        // nodes: the scene's tree (the default scene; else the first; else every root node)
        a.nodes.resize(d->nodes_count);
        a.animOf.assign(d->nodes_count, -1);
        for (size_t i = 0; i < d->nodes_count; i++) {
            const cgltf_node& nd = d->nodes[i];
            Node& o = a.nodes[i];
            float mtx[16];
            cgltf_node_transform_local(&nd, mtx);
            o.local = FromColumns(mtx);
            if (nd.mesh) {
                o.mesh = (int)cgltf_mesh_index(d, nd.mesh);
                o.primFirst = meshPrims[o.mesh].first;
                o.primCount = meshPrims[o.mesh].second;
            }
        }
        const cgltf_scene* scene = d->scene ? d->scene : d->scenes_count ? &d->scenes[0] : nullptr;
        std::vector<int> stack;
        std::vector<uint8_t> seen(d->nodes_count, 0);
        auto addRoot = [&](const cgltf_node* nd) { stack.push_back((int)cgltf_node_index(d, nd)); };
        if (scene) {
            for (size_t i = scene->nodes_count; i-- > 0;) addRoot(scene->nodes[i]);
        } else {
            for (size_t i = d->nodes_count; i-- > 0;)
                if (!d->nodes[i].parent) addRoot(&d->nodes[i]);
        }
        for (int s : stack) a.nodes[s].parent = -1;
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            if (seen[i]) continue;  // (a malformed graph: visit each node once)
            seen[i] = 1;
            a.order.push_back(i);
            const cgltf_node& nd = d->nodes[i];
            for (size_t c = nd.children_count; c-- > 0;) {
                const int ci = (int)cgltf_node_index(d, nd.children[c]);
                if (seen[ci]) continue;
                a.nodes[ci].parent = i;
                stack.push_back(ci);
            }
        }
        // the animatable nodes by name
        a.animCount = (uint32_t)names.size();
        uint32_t found = 0;
        for (uint32_t k = 0; k < names.size(); k++) {
            char name[XR_MAX_RENDER_MODEL_ASSET_NODE_NAME_SIZE_EXT + 1] = {};
            memcpy(name, names[k].uniqueName, XR_MAX_RENDER_MODEL_ASSET_NODE_NAME_SIZE_EXT);
            for (size_t i = 0; i < d->nodes_count; i++)
                if (d->nodes[i].name && strcmp(d->nodes[i].name, name) == 0) {
                    a.animOf[i] = (int)k;
                    found++;
                    break;
                }
        }
        if (found != names.size())
            Log("render models: asset %s: %u of %zu animatable nodes found by name (the rest stay as in the asset)",
                UuidText(a.uuid).c_str(), found, names.size());
    } catch (...) {
        ok = Fail(a, "the glTF data is too large or malformed", 0);
    }
    cgltf_free(d);
    if (ok && a.prims.empty()) ok = Fail(a, "no triangle meshes in the asset", 0);
    return ok;
}

void Load(Job& j)
{
    Asset& a = *j.asset;
    const LARGE_INTEGER t0 = Now();
    // the OpenXR part: the session's shutdown waits while it runs (inXr); cancel is checked before
    // each call, and the asset handle goes on every path out
    struct XrPhase {
        Asset& a;
        const Fn& fn;
        XrRenderModelAssetEXT h = XR_NULL_HANDLE;
        ~XrPhase()
        {
            if (h) fn.destroyAsset(h);
            a.inXr = false;
        }
    } phase{a, j.fn};
    if (a.cancel) return a.state.store(kFailed);
    XrRenderModelAssetCreateInfoEXT ci{XR_TYPE_RENDER_MODEL_ASSET_CREATE_INFO_EXT};
    ci.cacheId = a.uuid;
    XrResult r = j.fn.createAsset(j.session, &ci, &phase.h);
    if (XR_FAILED(r)) {
        phase.h = XR_NULL_HANDLE;
        return (void)Fail(a, "xrCreateRenderModelAssetEXT failed", r), a.state.store(kFailed);
    }
    std::vector<uint8_t> glb;
    std::vector<XrRenderModelAssetNodePropertiesEXT> names(j.animCount);
    XrRenderModelAssetDataGetInfoEXT gi{XR_TYPE_RENDER_MODEL_ASSET_DATA_GET_INFO_EXT};
    XrRenderModelAssetDataEXT data{XR_TYPE_RENDER_MODEL_ASSET_DATA_EXT};
    if (a.cancel) return a.state.store(kFailed);
    r = j.fn.assetData(phase.h, &gi, &data);
    const uint32_t size = data.bufferCountOutput;
    if (XR_SUCCEEDED(r) && (size < 20 || size > (256u << 20))) r = XR_ERROR_VALIDATION_FAILURE;
    if (XR_SUCCEEDED(r)) {
        try {
            glb.resize(size);
        } catch (...) {
            r = XR_ERROR_OUT_OF_MEMORY;
        }
    }
    if (XR_SUCCEEDED(r)) {
        if (a.cancel) return a.state.store(kFailed);
        data = {XR_TYPE_RENDER_MODEL_ASSET_DATA_EXT};
        data.bufferCapacityInput = size;
        data.buffer = glb.data();
        r = j.fn.assetData(phase.h, &gi, &data);
        if (XR_SUCCEEDED(r)) glb.resize(std::min<size_t>(data.bufferCountOutput, glb.size()));
    }
    const char* what = "xrGetRenderModelAssetDataEXT failed";
    if (XR_SUCCEEDED(r)) {
        if (a.cancel) return a.state.store(kFailed);
        XrRenderModelAssetPropertiesGetInfoEXT pi{XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_GET_INFO_EXT};
        XrRenderModelAssetPropertiesEXT ap{XR_TYPE_RENDER_MODEL_ASSET_PROPERTIES_EXT};
        ap.nodePropertyCount = j.animCount;
        ap.nodeProperties = names.data();
        r = j.fn.assetProps(phase.h, &pi, &ap);
        what = "xrGetRenderModelAssetPropertiesEXT failed";
    }
    j.fn.destroyAsset(phase.h);  // (the data is copied)
    phase.h = XR_NULL_HANDLE;
    a.inXr = false;  // (no OpenXR call from here on)
    if (XR_FAILED(r)) return (void)Fail(a, what, r), a.state.store(kFailed);
    if (a.cancel) return a.state.store(kFailed);
    const LARGE_INTEGER t1 = Now();
    uint32_t meshes = 0;
    if (!Parse(a, glb, names, meshes)) return a.state.store(kFailed);
    if (a.cancel) return a.state.store(kFailed);
    Log("render models: asset %s: %zu bytes, %zu nodes (%u animatable), %u meshes (%zu primitives, %zu vertices), "
        "%zu textures; fetched in %.1f ms, parsed and decoded in %.1f ms (loader thread)",
        UuidText(a.uuid).c_str(), glb.size(), a.nodes.size(), a.animCount, meshes, a.prims.size(), a.verts.size(),
        a.images.size(), Ms(t0, t1), Ms(t1, Now()));
    a.state.store(kParsed);
}

DWORD WINAPI LoaderThread(void* p)
{
    std::unique_ptr<Job> j((Job*)p);
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        Load(*j);
    } catch (...) {
        Fail(*j->asset, "loading threw", 0);
        j->asset->state.store(kFailed);
    }
    j->asset->inXr = false;
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

std::shared_ptr<Asset> FindOrLoad(const Model& m)
{
    for (const auto& a : g_cache)
        if (memcmp(a->uuid.data, m.uuid.data, 16) == 0) return a;
    auto a = std::make_shared<Asset>();
    a->uuid = m.uuid;
    a->inXr = true;  // (before the thread starts: a shutdown right after must wait for it)
    Job* j = new Job{a, R.session, R.fn, m.animCount};
    HANDLE t = CreateThread(nullptr, 0, LoaderThread, j, 0, nullptr);
    if (!t) {
        delete j;
        a->inXr = false;
        Fail(*a, "the loader thread could not be started", (long)GetLastError());
        a->state = kFailed;
    } else {
        g_threads.push_back({t, a});
    }
    g_cache.push_back(a);
    return a;
}

// Finished loader threads' handles. shutdown: every loader is told to stop and waited for while it
// is inside an OpenXR call (they use the session; those calls are short); one that is only parsing
// touches no OpenXR object and is let go (its handle closed, it ends by itself).
void ReapThreads(bool shutdown)
{
    for (auto& [t, a] : g_threads) {
        if (!shutdown) continue;
        a->cancel = true;
        for (int waited = 0; a->inXr && WaitForSingleObject(t, 100) == WAIT_TIMEOUT;)
            if (++waited % 50 == 0) Log("render models: waiting for a loader inside an OpenXR call (%d s)", waited / 10);
    }
    for (size_t i = 0; i < g_threads.size();) {
        if (shutdown || WaitForSingleObject(g_threads[i].first, 0) == WAIT_OBJECT_0) {
            CloseHandle(g_threads[i].first);
            g_threads.erase(g_threads.begin() + i);
        } else {
            i++;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Models (compositor)

void DestroyModel(Model& m)
{
    if (m.space) xrDestroySpace(m.space);
    if (m.handle) R.fn.destroy(m.handle);
    m.space = XR_NULL_HANDLE;
    m.handle = XR_NULL_HANDLE;
}

void Disable(const char* what, XrResult r)
{
    Log("render models: %s failed (%d); the controllers use the built-in mesh for this session", what, (int)r);
    for (Model& m : R.models) DestroyModel(m);
    R.models.clear();
    R.enabled = false;
}

void Enumerate()
{
    const LARGE_INTEGER t0 = Now();
    XrInteractionRenderModelIdsEnumerateInfoEXT ei{XR_TYPE_INTERACTION_RENDER_MODEL_IDS_ENUMERATE_INFO_EXT};
    uint32_t n = 0;
    XrResult r = R.fn.enumerate(R.session, &ei, 0, &n, nullptr);
    std::vector<XrRenderModelIdEXT> ids(n);
    if (XR_SUCCEEDED(r) && n) r = R.fn.enumerate(R.session, &ei, n, &n, ids.data());
    if (XR_FAILED(r)) return Disable("xrEnumerateInteractionRenderModelIdsEXT", r);
    ids.resize(n);
    // models no longer enumerated (inactive for good) go
    for (size_t i = 0; i < R.models.size();) {
        if (std::find(ids.begin(), ids.end(), R.models[i].id) == ids.end()) {
            DestroyModel(R.models[i]);
            R.models.erase(R.models.begin() + i);
        } else {
            i++;
        }
    }
    for (XrRenderModelIdEXT id : ids) {
        if (std::any_of(R.models.begin(), R.models.end(), [&](const Model& m) { return m.id == id; })) continue;
        Model m;
        m.id = id;
        XrRenderModelCreateInfoEXT ci{XR_TYPE_RENDER_MODEL_CREATE_INFO_EXT};
        ci.renderModelId = id;  // (no glTF extensions: this extension guarantees a base asset)
        r = R.fn.create(R.session, &ci, &m.handle);
        if (XR_FAILED(r)) {
            Log("render models: model %llu: xrCreateRenderModelEXT failed (%d)", (unsigned long long)id, (int)r);
            m.handle = XR_NULL_HANDLE;
            m.failed = true;
            R.models.push_back(m);  // (remembered, so it is not tried again each refresh)
            continue;
        }
        XrRenderModelPropertiesGetInfoEXT pg{XR_TYPE_RENDER_MODEL_PROPERTIES_GET_INFO_EXT};
        XrRenderModelPropertiesEXT p{XR_TYPE_RENDER_MODEL_PROPERTIES_EXT};
        r = R.fn.props(m.handle, &pg, &p);
        if (XR_SUCCEEDED(r) && p.animatableNodeCount > 4096) r = XR_ERROR_VALIDATION_FAILURE;
        const char* what = "xrGetRenderModelPropertiesEXT";
        if (XR_SUCCEEDED(r)) {
            m.uuid = p.cacheId;
            m.animCount = p.animatableNodeCount;
            XrRenderModelSpaceCreateInfoEXT sc{XR_TYPE_RENDER_MODEL_SPACE_CREATE_INFO_EXT};
            sc.renderModel = m.handle;
            r = R.fn.space(R.session, &sc, &m.space);
            what = "xrCreateRenderModelSpaceEXT";
            if (XR_FAILED(r)) m.space = XR_NULL_HANDLE;
        }
        if (XR_FAILED(r)) {
            Log("render models: model %llu: %s failed (%d)", (unsigned long long)id, what, (int)r);
            DestroyModel(m);
            m.failed = true;
        } else {
            m.states.resize(m.animCount);
            Log("render models: model %llu: %u animatable nodes, asset %s", (unsigned long long)id, m.animCount,
                UuidText(m.uuid).c_str());
        }
        R.models.push_back(std::move(m));
    }
    Log("render models: %u enumerated (%.2f ms)", n, Ms(t0, Now()));
    if (!n && !R.loggedNone) Log("render models: none enumerated yet; the controllers use the built-in mesh until one is");
    R.loggedNone = n == 0;
    R.handsDirty = true;
}

void UpdateHands()
{
    XrInteractionRenderModelTopLevelUserPathGetInfoEXT gi{XR_TYPE_INTERACTION_RENDER_MODEL_TOP_LEVEL_USER_PATH_GET_INFO_EXT};
    gi.topLevelUserPathCount = 2;
    gi.topLevelUserPaths = R.hands;
    for (Model& m : R.models) {
        if (m.failed || !m.handle) continue;
        XrPath p = XR_NULL_PATH;
        const XrResult r = R.fn.topLevel(m.handle, &gi, &p);
        m.hand = XR_FAILED(r) ? -1 : p == R.hands[0] ? 0 : p == R.hands[1] ? 1 : -1;
    }
}

bool Usable(const Model& m) { return !m.failed && m.handle && m.space && m.asset && m.asset->state == kReady; }

void LogHands()
{
    for (int h = 0; h < 2; h++) {
        XrRenderModelIdEXT id = 0;
        for (const Model& m : R.models)
            if (m.hand == h && Usable(m)) {
                id = m.id;
                break;
            }
        if (id == R.logged[h]) continue;
        R.logged[h] = id;
        if (id) {
            const Model& m = *std::find_if(R.models.begin(), R.models.end(), [&](const Model& x) { return x.id == id; });
            Log("render models: %s hand uses runtime model %llu (asset %s)", h ? "right" : "left", (unsigned long long)id,
                UuidText(m.uuid).c_str());
        } else {
            Log("render models: %s hand uses the built-in mesh (no loaded runtime model for it)", h ? "right" : "left");
        }
    }
}

// this frame's node transforms (local space) and visibility
void Pose(Model& m, const XrPosef& pose, bool statesOk)
{
    const Asset& a = *m.asset;
    m.world.resize(a.nodes.size());
    m.vis.assign(a.nodes.size(), 0);
    const M34 root = FromPose(pose);
    for (int i : a.order) {
        const Node& n = a.nodes[i];
        const int k = a.animOf[i];
        const bool anim = statesOk && k >= 0 && (uint32_t)k < m.states.size();
        const bool parentVis = n.parent < 0 || m.vis[n.parent];
        m.vis[i] = parentVis && (!anim || m.states[k].isVisible);
        const M34 local = anim ? FromPose(m.states[k].nodePose) : n.local;
        m.world[i] = Mul(n.parent < 0 ? root : m.world[n.parent], local);
    }
}

// ---------------------------------------------------------------------------------------------
// GPU

const char* kModelShader = R"(
cbuffer C : register(b0) { float4 r0; float4 r1; float4 r2; float4 proj; float4 light; float4 base; float4 emis; float4 prm; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct VI { float3 pos : POSITION; float3 nrm : NORMAL; float2 uv : TEXCOORD0; float4 col : COLOR; };
struct VO { float4 pos : SV_Position; float3 nrm : NORMAL; float2 uv : TEXCOORD0; float4 col : COLOR; float3 v : TEXCOORD1; };
VO vs(VI i)
{
    VO o;
    float4 p = float4(i.pos, 1);
    float3 v = float3(dot(r0, p), dot(r1, p), dot(r2, p));
    o.pos = float4(proj.x * v.x + proj.y * v.z, proj.z * v.y + proj.w * v.z, -v.z - prm.y, -v.z);
    o.nrm = float3(dot(r0.xyz, i.nrm), dot(r1.xyz, i.nrm), dot(r2.xyz, i.nrm));
    o.uv = i.uv;
    o.col = i.col;
    o.v = v;
    return o;
}
// prm.x: alpha cutoff (below it: discarded; < 0 opaque), prm.y: near plane, prm.z: 1 = textured
float4 ps(VO i) : SV_Target
{
    float4 c = base * i.col;
    if (prm.z > 0.5) c *= tex.Sample(smp, i.uv);
    if (c.a < prm.x) discard;
    float3 n = normalize(i.nrm), e = normalize(-i.v), l = light.xyz;
    if (dot(n, e) < 0) n = -n;  // (double sided)
    float diff = saturate(dot(n, l));
    float spec = pow(saturate(dot(n, normalize(l + e))), 32) * 0.25;
    return float4(c.rgb * (0.3 + 0.7 * diff) + spec + emis.rgb, 1);
}
)";

struct Consts {
    float row[3][4];
    float proj[4];
    float light[4];
    float base[4];
    float emis[4];
    float prm[4];
};
constexpr UINT kConsts = sizeof(Consts) / 4;
constexpr UINT kSlots = 256;  // SRV heap: slot 0 the null descriptor

struct Staging {
    ID3D12Resource* res;
    UINT64          fence;
};

struct Gpu {
    ID3D12Device*              device = nullptr;
    DXGI_FORMAT                format = DXGI_FORMAT_UNKNOWN;
    bool                       ready = false;
    bool                       failed = false;  // (for this device: logged once)
    ID3D12RootSignature*       root = nullptr;
    ID3D12PipelineState*       pso = nullptr;
    ID3D12DescriptorHeap*      heap = nullptr;
    UINT                       inc = 0;
    UINT                       next = 1;
    ID3D12CommandAllocator*    alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence*               fence = nullptr;
    UINT64                     fenceValue = 0;
    std::vector<Staging>       staging;
} G;

template <class T> void Drop(T*& p)
{
    if (p) p->Release();
    p = nullptr;
}

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                        LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

bool MakePso(DXGI_FORMAT format)
{
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    auto compile = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) return false;
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    for (auto [entry, target, out] : {std::tuple{"vs", "vs_5_0", &vs}, std::tuple{"ps", "ps_5_0", &ps}}) {
        HRESULT hr = compile(kModelShader, strlen(kModelShader), "fs25vr_rendermodel", nullptr, nullptr, entry, target,
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err);
        if (FAILED(hr)) Log("render models: shader %s failed: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
        Drop(err);
    }
    bool ok = vs && ps;
    if (ok) {
        static const D3D12_INPUT_ELEMENT_DESC il[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = G.root;
        pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        pd.InputLayout = {il, (UINT)std::size(il)};
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.BlendState.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
        pd.SampleMask = 0xffffffff;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = format;
        pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;  // the pointer layer's depth buffer
        pd.SampleDesc.Count = 1;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        pd.DepthStencilState.StencilReadMask = pd.DepthStencilState.StencilWriteMask = 0xff;
        for (D3D12_DEPTH_STENCILOP_DESC* so : {&pd.DepthStencilState.FrontFace, &pd.DepthStencilState.BackFace}) {
            so->StencilFailOp = so->StencilDepthFailOp = so->StencilPassOp = D3D12_STENCIL_OP_KEEP;
            so->StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        }
        ok = SUCCEEDED(G.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&G.pso)));
    }
    Drop(vs);
    Drop(ps);
    return ok;
}

void DropGpuObjects()
{
    Drop(G.pso);
    Drop(G.root);
    Drop(G.heap);
    Drop(G.list);
    Drop(G.alloc);
    Drop(G.fence);
    for (Staging& s : G.staging) Drop(s.res);
    G.staging.clear();
    G.fenceValue = 0;
    G.next = 1;
    G.ready = false;
}

bool InitGpu(ID3D12Device* device, DXGI_FORMAT format)
{
    if (G.device == device && G.ready && G.format == format) return true;
    if (G.device == device && G.failed) return false;
    if (G.device != device) {  // (normally ReleaseGpu ran first)
        rm::ReleaseGpu();
        G.device = device;
    }
    if (G.ready) {  // another swapchain format: only the pipeline (the pointer pass waited for the GPU)
        Drop(G.pso);
        G.ready = false;
        G.format = format;
        if (!MakePso(format)) {
            G.failed = true;
            Log("render models: pipeline for format %d could not be made; the built-in mesh is drawn", (int)format);
            return false;
        }
        G.ready = true;
        return true;
    }
    G.failed = true;
    G.format = format;
    D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = kConsts;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss = {};
    ss.Filter = D3D12_FILTER_ANISOTROPIC;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.MaxAnisotropy = 4;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 2;
    rsd.pParameters = params;
    rsd.NumStaticSamplers = 1;
    rsd.pStaticSamplers = &ss;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob *rs = nullptr, *rsErr = nullptr;
    bool ok = SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &rsErr)) &&
              SUCCEEDED(device->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&G.root)));
    Drop(rs);
    Drop(rsErr);
    const LARGE_INTEGER tc = Now();
    ok = ok && MakePso(format);
    if (ok) Log("render models: pipeline made in %.1f ms (compositor thread, once)", Ms(tc, Now()));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSlots, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ok = ok && SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&G.heap)));
    ok = ok && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&G.alloc)));
    ok = ok && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, G.alloc, nullptr, IID_PPV_ARGS(&G.list)));
    if (ok) G.list->Close();
    ok = ok && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&G.fence)));
    if (!ok) {
        Log("render models: GPU objects could not be made; the built-in mesh is drawn");
        DropGpuObjects();
        return false;
    }
    G.inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_SHADER_RESOURCE_VIEW_DESC nd = {};  // slot 0: a null texture (untextured materials)
    nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nd.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(nullptr, &nd, G.heap->GetCPUDescriptorHandleForHeapStart());
    G.next = 1;
    G.failed = false;
    G.ready = true;
    return true;
}

UINT64 Align(UINT64 v, UINT64 a) { return (v + a - 1) / a * a; }

// One parsed asset onto the GPU (recorded and submitted on 'queue'); its CPU data is freed after.
bool Upload(Asset& a, ID3D12CommandQueue* queue)
{
    const LARGE_INTEGER t0 = Now();
    ID3D12Device* dev = G.device;
    const UINT64 vbBytes = a.verts.size() * sizeof(Vertex), ibBytes = a.idx.size() * sizeof(uint32_t);
    UINT64 total = Align(vbBytes, 512) + Align(ibBytes, 512);
    const UINT64 ibOff = Align(vbBytes, 512);
    struct TexPlan {
        D3D12_RESOURCE_DESC desc;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp;
        std::vector<UINT> rows;
        std::vector<UINT64> rowBytes;
    };
    std::vector<TexPlan> plans(a.images.size());
    for (size_t i = 0; i < a.images.size(); i++) {
        const Image& im = a.images[i];
        TexPlan& p = plans[i];
        p.desc = {};
        p.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        p.desc.Width = im.w;
        p.desc.Height = im.h;
        p.desc.DepthOrArraySize = 1;
        p.desc.MipLevels = (UINT16)im.mips;
        p.desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;  // base colour is sRGB encoded
        p.desc.SampleDesc.Count = 1;
        p.fp.resize(im.mips);
        p.rows.resize(im.mips);
        p.rowBytes.resize(im.mips);
        UINT64 bytes = 0;
        dev->GetCopyableFootprints(&p.desc, 0, im.mips, total, p.fp.data(), p.rows.data(), p.rowBytes.data(), &bytes);
        total = Align(total + bytes, 512);
    }
    D3D12_HEAP_PROPERTIES up = {D3D12_HEAP_TYPE_UPLOAD}, def = {D3D12_HEAP_TYPE_DEFAULT};
    auto bufDesc = [](UINT64 n) {
        D3D12_RESOURCE_DESC d = {};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = n;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return d;
    };
    ID3D12Resource* stage = nullptr;
    uint8_t* map = nullptr;
    const D3D12_RANGE none = {0, 0};
    D3D12_RESOURCE_DESC sd = bufDesc(total), vd = bufDesc(vbBytes), id = bufDesc(ibBytes);
    HRESULT hr = dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                              IID_PPV_ARGS(&stage));
    if (SUCCEEDED(hr)) hr = stage->Map(0, &none, (void**)&map);
    if (SUCCEEDED(hr))
        hr = dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&a.vb));
    if (SUCCEEDED(hr))
        hr = dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &id, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&a.ib));
    a.tex.assign(a.images.size(), nullptr);
    a.slot.assign(a.images.size(), 0);
    for (size_t i = 0; SUCCEEDED(hr) && i < a.images.size(); i++)
        hr = dev->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &plans[i].desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&a.tex[i]));
    if (SUCCEEDED(hr)) hr = G.alloc->Reset();
    if (SUCCEEDED(hr)) hr = G.list->Reset(G.alloc, nullptr);
    if (FAILED(hr)) {
        if (map) stage->Unmap(0, nullptr);
        Drop(stage);
        a.DropGpu();
        Log("render models: asset %s: GPU upload failed (hr 0x%08x); its hands use the built-in mesh",
            UuidText(a.uuid).c_str(), (unsigned)hr);
        return false;
    }
    memcpy(map, a.verts.data(), vbBytes);
    memcpy(map + ibOff, a.idx.data(), ibBytes);
    ID3D12GraphicsCommandList* cl = G.list;
    cl->CopyBufferRegion(a.vb, 0, stage, 0, vbBytes);
    cl->CopyBufferRegion(a.ib, 0, stage, ibOff, ibBytes);
    std::vector<D3D12_RESOURCE_BARRIER> bars;
    for (size_t i = 0; i < a.images.size(); i++) {
        const Image& im = a.images[i];
        size_t src = 0;
        for (uint32_t m = 0, w = im.w, h = im.h; m < im.mips; m++) {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = plans[i].fp[m];
            for (uint32_t y = 0; y < h; y++)
                memcpy(map + fp.Offset + (size_t)y * fp.Footprint.RowPitch, im.rgba.data() + src + (size_t)y * w * 4, (size_t)w * 4);
            src += (size_t)w * h * 4;
            D3D12_TEXTURE_COPY_LOCATION dst = {}, from = {};
            dst.pResource = a.tex[i];
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = m;
            from.pResource = stage;
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = fp;
            cl->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
            w = std::max(w / 2, 1u), h = std::max(h / 2, 1u);
        }
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = a.tex[i];
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bars.push_back(b);
        if (G.next < kSlots) {
            a.slot[i] = (int)G.next++;
            D3D12_CPU_DESCRIPTOR_HANDLE h = G.heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)a.slot[i] * G.inc;
            dev->CreateShaderResourceView(a.tex[i], nullptr, h);
        }
    }
    stage->Unmap(0, nullptr);
    // (the buffers were promoted to COPY_DEST and decay back to COMMON after this submission; their
    // use as vertex / index buffers promotes them again)
    if (!bars.empty()) cl->ResourceBarrier((UINT)bars.size(), bars.data());
    hr = cl->Close();
    if (FAILED(hr)) {
        Drop(stage);
        a.DropGpu();
        Log("render models: asset %s: upload commands failed (hr 0x%08x)", UuidText(a.uuid).c_str(), (unsigned)hr);
        return false;
    }
    ID3D12CommandList* lists[] = {cl};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(G.fence, ++G.fenceValue);
    G.staging.push_back({stage, G.fenceValue});
    a.vbv = {a.vb->GetGPUVirtualAddress(), (UINT)vbBytes, (UINT)sizeof(Vertex)};
    a.ibv = {a.ib->GetGPUVirtualAddress(), (UINT)ibBytes, DXGI_FORMAT_R32_UINT};
    Log("render models: asset %s uploaded (%llu KB) in %.1f ms (compositor thread, once)", UuidText(a.uuid).c_str(),
        (unsigned long long)(total >> 10), Ms(t0, Now()));
    // the CPU copies are no longer needed (the node tree stays)
    std::vector<Vertex>().swap(a.verts);
    std::vector<uint32_t>().swap(a.idx);
    for (Image& im : a.images) std::vector<uint8_t>().swap(im.rgba);
    return true;
}

} // namespace

namespace rm {

uint32_t InstanceExtensions(bool (*listed)(const char*), const char* names[3])
{
    const bool rmListed = listed(XR_EXT_RENDER_MODEL_EXTENSION_NAME);
    const bool irmListed = listed(XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME);
    const bool want = g_config.controllers && g_config.showControllers && g_config.controllerModel && g_config.asyncSubmit;
    const bool on = rmListed && irmListed && want;
    static bool logged = false;  // (InitInstance runs again while no headset runtime answers)
    if (!logged)
        Log("OpenXR: controller models (XR_EXT_render_model + XR_EXT_interaction_render_model): %s",
            !(rmListed && irmListed) ? "not offered by the runtime; the built-in mesh is drawn"
            : on                     ? "offered, enabled"
            : !g_config.controllerModel ? "offered, not enabled (controllerModel=0)"
                                        : "offered, not enabled (the controllers are not drawn)");
    logged = true;
    if (!on) return 0;
    uint32_t n = 0;
    names[n++] = XR_EXT_RENDER_MODEL_EXTENSION_NAME;
    names[n++] = XR_EXT_INTERACTION_RENDER_MODEL_EXTENSION_NAME;
    if (listed(XR_EXT_UUID_EXTENSION_NAME)) names[n++] = XR_EXT_UUID_EXTENSION_NAME;  // (XrUuidEXT under OpenXR 1.0)
    return n;
}

void InitSession(XrInstance instance, XrSession session, bool enabled, const XrPath hands[2])
{
    ShutdownSession();
    if (!enabled) return;
    R.instance = instance;
    R.session = session;
    R.hands[0] = hands[0];
    R.hands[1] = hands[1];
    auto get = [&](const char* name, auto& fn) {
        PFN_xrVoidFunction f = nullptr;
        if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &f)) || !f) {
            Log("render models: %s not found; the built-in mesh is drawn", name);
            return false;
        }
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(f);
        return true;
    };
    Fn& f = R.fn;
    if (!get("xrCreateRenderModelEXT", f.create) || !get("xrDestroyRenderModelEXT", f.destroy) ||
        !get("xrGetRenderModelPropertiesEXT", f.props) || !get("xrCreateRenderModelSpaceEXT", f.space) ||
        !get("xrCreateRenderModelAssetEXT", f.createAsset) || !get("xrDestroyRenderModelAssetEXT", f.destroyAsset) ||
        !get("xrGetRenderModelAssetDataEXT", f.assetData) || !get("xrGetRenderModelAssetPropertiesEXT", f.assetProps) ||
        !get("xrGetRenderModelStateEXT", f.state) || !get("xrEnumerateInteractionRenderModelIdsEXT", f.enumerate) ||
        !get("xrGetRenderModelPoseTopLevelUserPathEXT", f.topLevel)) {
        R = State{};
        return;
    }
    R.enabled = true;
    g_refresh = true;  // (nothing is enumerated before the first xrSyncActions; Sync asks after it)
    Log("render models: on; the runtime's controller models replace the built-in mesh once loaded");
}

void ShutdownSession()
{
    // the loaders first (they use the session): told to stop, waited for
    for (const auto& a : g_cache)
        if (a->state == kLoading) a->cancel = true;
    ReapThreads(true);
    for (Model& m : R.models) DestroyModel(m);
    // keep what loaded (same UUID, same asset, in later sessions too); the rest is tried again
    g_cache.erase(std::remove_if(g_cache.begin(), g_cache.end(),
                                 [](const std::shared_ptr<Asset>& a) { return a->state != kParsed && a->state != kReady; }),
                  g_cache.end());
    R = State{};
}

void Refresh() { g_refresh = true; }

void Sync(XrSpace local, XrTime t)
{
    if (!R.enabled) return;
    if (g_refresh.exchange(false)) Enumerate();
    if (!R.enabled) return;
    if (!g_threads.empty()) ReapThreads(false);
    R.frame++;
    if (R.handsDirty || R.frame % 45 == 0) {  // (it changes only in xrSyncActions; cheap, but not needed every frame)
        UpdateHands();
        R.handsDirty = false;
    }
    for (Model& m : R.models) {
        m.located = false;
        if (m.failed || !m.handle || !m.space) continue;
        if (!m.asset) m.asset = FindOrLoad(m);
        if (m.asset->state == kFailed) {
            m.failed = true;  // (logged by the loader)
            continue;
        }
        if (m.asset->state != kReady) continue;
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        // (VALID, as the rays and the built-in mesh use: the spec suggests TRACKED, but then a controller
        // with inferred tracking, out of the cameras' view, would vanish while its ray still shows)
        const XrSpaceLocationFlags need = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if (XR_FAILED(xrLocateSpace(m.space, local, t, &loc)) || (loc.locationFlags & need) != need) continue;
        bool statesOk = true;
        if (m.animCount) {
            XrRenderModelStateGetInfoEXT gi{XR_TYPE_RENDER_MODEL_STATE_GET_INFO_EXT};
            gi.displayTime = t;
            XrRenderModelStateEXT st{XR_TYPE_RENDER_MODEL_STATE_EXT};
            st.nodeStateCount = m.animCount;
            st.nodeStates = m.states.data();
            statesOk = XR_SUCCEEDED(R.fn.state(m.handle, &gi, &st));
        }
        Pose(m, loc.pose, statesOk);
        m.origin = loc.pose.position;
        m.located = true;
        m.locatedFrame = R.frame;
    }
    LogHands();
}

bool HandHasModel(int hand)
{
    if (!R.enabled || !G.ready) return false;
    for (const Model& m : R.models)
        // (a model the runtime has not tracked for ~0.5 s hands the hand back to the built-in mesh,
        // so a runtime that never reports it tracked still shows a controller)
        if (m.hand == hand && Usable(m) && m.locatedFrame && R.frame - m.locatedFrame < 45) return true;
    return false;
}

bool Prepare(ID3D12Device* device, ID3D12CommandQueue* queue, DXGI_FORMAT format)
{
    if (!R.enabled || R.models.empty() || !device || !queue) return false;
    if (!InitGpu(device, format)) return false;
    const UINT64 done = G.fence->GetCompletedValue();
    for (size_t i = 0; i < G.staging.size();) {
        if (done >= G.staging[i].fence && done != UINT64_MAX) {
            Drop(G.staging[i].res);
            G.staging.erase(G.staging.begin() + i);
        } else {
            i++;
        }
    }
    // at most one upload per frame, and only once the last one is done (the allocator is reused)
    if (G.staging.empty()) {
        for (const auto& a : g_cache) {
            if (a->state != kParsed) continue;
            a->state = Upload(*a, queue) ? kReady : kFailed;
            break;
        }
    }
    return true;
}

void Draw(ID3D12GraphicsCommandList* cl, const XrPosef& eye, const float proj[4], XrVector3f eyeMid, float nearZ)
{
    if (!R.enabled || !G.ready) return;
    bool any = false;
    for (const Model& m : R.models) any = any || (m.located && m.hand >= 0 && Usable(m));
    if (!any) return;
    cl->SetGraphicsRootSignature(G.root);
    cl->SetPipelineState(G.pso);
    cl->SetDescriptorHeaps(1, &G.heap);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const M34 view = FromPose(eye);
    const D3D12_GPU_DESCRIPTOR_HANDLE heap0 = G.heap->GetGPUDescriptorHandleForHeapStart();
    for (const Model& m : R.models) {
        // (only the models held in a hand: one with no hand, e.g. put down, is not drawn, so a hand
        // never shows both a runtime model and the built-in mesh)
        if (!m.located || m.hand < 0 || !Usable(m)) continue;
        const Asset& a = *m.asset;
        // (well behind the eye: skipped)
        const float oz = view.m[2][0] * m.origin.x + view.m[2][1] * m.origin.y + view.m[2][2] * m.origin.z + view.m[2][3];
        if (oz > 0.2f) continue;
        // lit from above and the eye's side (as the built-in mesh), in eye view axes
        float l[3] = {eyeMid.x - m.origin.x, eyeMid.y - m.origin.y, eyeMid.z - m.origin.z};
        float ll = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
        if (ll < 1e-4f) l[0] = 0, l[1] = 0, l[2] = 1, ll = 1;
        for (float& c : l) c = c / ll * 0.65f;
        l[1] += 0.75f;
        ll = std::max(sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]), 1e-4f);
        float le[3];
        for (int r = 0; r < 3; r++) le[r] = (view.m[r][0] * l[0] + view.m[r][1] * l[1] + view.m[r][2] * l[2]) / ll;
        cl->IASetVertexBuffers(0, 1, &a.vbv);
        cl->IASetIndexBuffer(&a.ibv);
        for (int ni : a.order) {
            const Node& n = a.nodes[ni];
            if (!n.primCount || !m.vis[ni]) continue;
            const M34 mv = Mul(view, m.world[ni]);
            Consts k{};
            memcpy(k.row, mv.m, sizeof(k.row));
            std::copy(proj, proj + 4, k.proj);
            k.light[0] = le[0], k.light[1] = le[1], k.light[2] = le[2];
            k.prm[1] = nearZ;
            for (int pi = n.primFirst; pi < n.primFirst + n.primCount; pi++) {
                const Prim& p = a.prims[pi];
                const Material* mat = p.material >= 0 && (size_t)p.material < a.mats.size() ? &a.mats[p.material] : nullptr;
                static const Material kDefault;
                if (!mat) mat = &kDefault;
                std::copy(mat->base, mat->base + 4, k.base);
                std::copy(mat->emissive, mat->emissive + 3, k.emis);
                k.prm[0] = mat->cutoff;
                const int slot = mat->image >= 0 && (size_t)mat->image < a.slot.size() ? a.slot[mat->image] : 0;
                k.prm[2] = slot ? 1.0f : 0.0f;
                D3D12_GPU_DESCRIPTOR_HANDLE h = heap0;
                h.ptr += (UINT64)slot * G.inc;
                cl->SetGraphicsRoot32BitConstants(0, kConsts, &k, 0);
                cl->SetGraphicsRootDescriptorTable(1, h);
                cl->DrawIndexedInstanced(p.count, 1, p.first, 0, 0);
            }
        }
    }
}

void ReleaseGpu()
{
    DropGpuObjects();
    for (const auto& a : g_cache) a->DropGpu();
    // (the loaders keep their own references; whatever they finish is not in the cache any more)
    for (const auto& a : g_cache)
        if (a->state == kLoading) a->cancel = true;
    g_cache.clear();
    for (Model& m : R.models) m.asset.reset();  // (loaded again on this device, if the session lives on)
    G = Gpu{};
}

} // namespace rm
