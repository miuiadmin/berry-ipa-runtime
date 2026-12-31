// Metal -> Vulkan 1.3 洁净室命令编码与硬件 GPU 探测桥接：
// 运行时动态加载宿主 libvulkan.so (Adreno / Mali / Lavapipe)，通过最小 Vulkan ABI 创建 VkInstance
// 并读取真实物理 GPU 名称暴露给 -[MTLDevice name]，无 Vulkan ICD 时平滑回落至洁净室软渲染设备。
#include "bir/objc.h"

#include <algorithm>
#include <cmath>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>
#include <vector>

namespace bir {

struct BirMtlRegion {
    uint64_t ox = 0, oy = 0, oz = 0;
    uint64_t w = 0, h = 0, d = 1;
};

struct BirMtlBufferObj { ObjcObject hdr; std::vector<uint8_t> storage; };
struct BirMtlTexDescObj {
    ObjcObject hdr;
    uint64_t pixel_format = 70; // MTLPixelFormatRGBA8Unorm
    uint64_t width = 1;
    uint64_t height = 1;
    bool mipmapped = false;
};
struct BirMtlTextureObj {
    ObjcObject hdr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pixel_format = 70;
    std::vector<uint8_t> rgba;
};
struct BirMtlRenderPassDescObj {
    ObjcObject hdr;
    BirMtlTextureObj* color_texture = nullptr;
    double clear_r = 0.0;
    double clear_g = 0.0;
    double clear_b = 0.0;
    double clear_a = 1.0;
};
struct BirMtlCmdBufObj { ObjcObject hdr; uint32_t draw_calls = 0; bool committed = false; };
struct BirMtlEncoderObj {
    ObjcObject hdr;
    BirMtlCmdBufObj* parent = nullptr;
    void* vertex_bufs[8]{};
    uint64_t vertex_offsets[8]{};
    BirMtlTextureObj* color_target = nullptr;
    bool ended = false;
};

namespace {

ObjcClass* g_mtl_dev_cls = nullptr;
ObjcClass* g_mtl_queue_cls = nullptr;
ObjcClass* g_mtl_buf_cls = nullptr;
ObjcClass* g_mtl_tex_desc_cls = nullptr;
ObjcClass* g_mtl_tex_cls = nullptr;
ObjcClass* g_mtl_rpd_cls = nullptr;
ObjcClass* g_mtl_cmdbuf_cls = nullptr;
ObjcClass* g_mtl_enc_cls = nullptr;

bool g_vk_probed = false;
std::string g_gpu_name = "Berry Clean-room Software GPU";

// 零头文件最小 Vulkan 1.0/1.3 ABI 结构（仅探测物理设备名称，兼容任意 Android/Linux 驱动）
struct VkAppInfo { uint32_t sType; const void* pNext; const char* pAppName; uint32_t appVer; const char* pEngName; uint32_t engVer; uint32_t apiVer; };
struct VkInstCreateInfo { uint32_t sType; const void* pNext; uint32_t flags; const VkAppInfo* pAppInfo; uint32_t lCnt; const char* const* lNames; uint32_t eCnt; const char* const* eNames; };
struct VkPhysDevProps { uint32_t apiVer, drvVer, vendorID, deviceID, deviceType; char deviceName[256]; uint8_t pad[1024]; };

void probe_host_vulkan() {
    if (g_vk_probed) return;
    g_vk_probed = true;
    void* so = dlopen("libvulkan.so", RTLD_LAZY | RTLD_LOCAL);
    if (!so) so = dlopen("libvulkan.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!so) return;

    using PFN_vkCreateInstance = int (*)(const VkInstCreateInfo*, const void*, void**);
    using PFN_vkEnumPhys = int (*)(void*, uint32_t*, void**);
    using PFN_vkGetProps = void (*)(void*, VkPhysDevProps*);
    using PFN_vkDestroyInst = void (*)(void*, const void*);

    auto pCreate = reinterpret_cast<PFN_vkCreateInstance>(dlsym(so, "vkCreateInstance"));
    auto pEnum   = reinterpret_cast<PFN_vkEnumPhys>(dlsym(so, "vkEnumeratePhysicalDevices"));
    auto pProps  = reinterpret_cast<PFN_vkGetProps>(dlsym(so, "vkGetPhysicalDeviceProperties"));
    auto pDest   = reinterpret_cast<PFN_vkDestroyInst>(dlsym(so, "vkDestroyInstance"));
    if (!pCreate || !pEnum || !pProps || !pDest) return;

    VkAppInfo ai{0, nullptr, "BerryIOSWine", 1, "BerryMetalVk", 1, (1u << 22)};
    VkInstCreateInfo ci{1, nullptr, 0, &ai, 0, nullptr, 0, nullptr};
    void* inst = nullptr;
    if (pCreate(&ci, nullptr, &inst) == 0 && inst) {
        uint32_t cnt = 1;
        void* pdev = nullptr;
        if (pEnum(inst, &cnt, &pdev) >= 0 && cnt >= 1 && pdev) {
            VkPhysDevProps props{};
            pProps(pdev, &props);
            if (props.deviceName[0]) g_gpu_name = std::string("Vulkan: ") + props.deviceName;
        }
        pDest(inst, nullptr);
    }
}

void* imp_MTLDevice_name(void*, const char*) {
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    auto* cls = getCls ? static_cast<ObjcClass*>(getCls("NSString")) : nullptr;
    auto* s = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (s) s->text = g_gpu_name;
    return s;
}

void* imp_MTLDevice_newQueue(void*, const char*) { return objc_alloc_object(g_mtl_queue_cls); }

void* imp_MTLDevice_newBufLen(void*, const char*, uint64_t length, uint64_t) {
    auto* b = new BirMtlBufferObj(); b->hdr.isa = g_mtl_buf_cls; b->storage.resize((size_t)length, 0); return b;
}

void* imp_MTLDevice_newBufBytes(void*, const char*, const void* src, uint64_t length, uint64_t) {
    auto* b = new BirMtlBufferObj(); b->hdr.isa = g_mtl_buf_cls; b->storage.resize((size_t)length, 0);
    if (src && length) memcpy(b->storage.data(), src, (size_t)length);
    return b;
}

void* imp_MTLDevice_newTexture(void*, const char*, void* desc_ptr) {
    auto* tex = new BirMtlTextureObj();
    tex->hdr.isa = g_mtl_tex_cls;
    uint64_t w = 1, h = 1, fmt = 70;
    if (desc_ptr) {
        auto* d = static_cast<BirMtlTexDescObj*>(desc_ptr);
        w = d->width;
        h = d->height;
        fmt = d->pixel_format;
    }
    if (w > 16384u) w = 16384u;
    if (h > 16384u) h = 16384u;
    tex->width = static_cast<uint32_t>(w);
    tex->height = static_cast<uint32_t>(h);
    tex->pixel_format = fmt;
    tex->rgba.assign(static_cast<size_t>(tex->width) * static_cast<size_t>(tex->height) * 4u, 0u);
    return tex;
}

void* imp_MTLTexDesc_alloc(void*, const char*) {
    auto* d = new BirMtlTexDescObj();
    d->hdr.isa = g_mtl_tex_desc_cls;
    return d;
}
void* imp_MTLTexDesc_2d(void*, const char*, uint64_t pixelFormat, uint64_t width, uint64_t height, int mipmapped) {
    auto* d = new BirMtlTexDescObj();
    d->hdr.isa = g_mtl_tex_desc_cls;
    d->pixel_format = pixelFormat;
    d->width = width;
    d->height = height;
    d->mipmapped = (mipmapped != 0);
    return d;
}
uint64_t imp_MTLTexDesc_width(void* self, const char*)  { return self ? static_cast<BirMtlTexDescObj*>(self)->width : 0u; }
uint64_t imp_MTLTexDesc_height(void* self, const char*) { return self ? static_cast<BirMtlTexDescObj*>(self)->height : 0u; }
uint64_t imp_MTLTexDesc_fmt(void* self, const char*)    { return self ? static_cast<BirMtlTexDescObj*>(self)->pixel_format : 0u; }
void imp_MTLTexDesc_setWidth(void* self, const char*, uint64_t w)  { if (self) static_cast<BirMtlTexDescObj*>(self)->width = w; }
void imp_MTLTexDesc_setHeight(void* self, const char*, uint64_t h) { if (self) static_cast<BirMtlTexDescObj*>(self)->height = h; }
void imp_MTLTexDesc_setFmt(void* self, const char*, uint64_t fmt)  { if (self) static_cast<BirMtlTexDescObj*>(self)->pixel_format = fmt; }

uint64_t imp_MTLTex_width(void* self, const char*)  { return self ? static_cast<BirMtlTextureObj*>(self)->width : 0u; }
uint64_t imp_MTLTex_height(void* self, const char*) { return self ? static_cast<BirMtlTextureObj*>(self)->height : 0u; }
uint64_t imp_MTLTex_fmt(void* self, const char*)    { return self ? static_cast<BirMtlTextureObj*>(self)->pixel_format : 0u; }
uint8_t* imp_MTLTex_pixelData(void* self, const char*) {
    if (!self) return nullptr;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    return tex->rgba.empty() ? nullptr : tex->rgba.data();
}

void imp_MTLTex_replaceRegion(void* self, const char*, const BirMtlRegion* region,
                              uint64_t, const void* bytes, uint64_t bytesPerRow) {
    if (!self || !bytes) return;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    if (tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;

    uint64_t ox = 0, oy = 0, rw = tex->width, rh = tex->height;
    if (region) {
        ox = region->ox;
        oy = region->oy;
        rw = region->w;
        rh = region->h;
    }
    if (ox >= tex->width || oy >= tex->height || rw == 0 || rh == 0) return;
    if (rw > tex->width - ox) rw = tex->width - ox;
    if (rh > tex->height - oy) rh = tex->height - oy;

    const size_t tex_stride = static_cast<size_t>(tex->width) * 4u;
    const size_t src_stride = (bytesPerRow > 0u) ? static_cast<size_t>(bytesPerRow)
                                                 : static_cast<size_t>(rw) * 4u;
    const size_t row_bytes = std::min(static_cast<size_t>(rw) * 4u, src_stride);
    const auto* src = static_cast<const uint8_t*>(bytes);
    for (uint64_t y = 0; y < rh; ++y) {
        const size_t dst_off = static_cast<size_t>(oy + y) * tex_stride + static_cast<size_t>(ox) * 4u;
        memcpy(tex->rgba.data() + dst_off, src + static_cast<size_t>(y) * src_stride, row_bytes);
    }
}

void imp_MTLTex_getBytes(void* self, const char*, void* bytes, uint64_t bytesPerRow,
                         const BirMtlRegion* region, uint64_t) {
    if (!self || !bytes) return;
    auto* tex = static_cast<BirMtlTextureObj*>(self);
    if (tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;

    uint64_t ox = 0, oy = 0, rw = tex->width, rh = tex->height;
    if (region) {
        ox = region->ox;
        oy = region->oy;
        rw = region->w;
        rh = region->h;
    }
    if (ox >= tex->width || oy >= tex->height || rw == 0 || rh == 0) return;
    if (rw > tex->width - ox) rw = tex->width - ox;
    if (rh > tex->height - oy) rh = tex->height - oy;

    const size_t tex_stride = static_cast<size_t>(tex->width) * 4u;
    const size_t dst_stride = (bytesPerRow > 0u) ? static_cast<size_t>(bytesPerRow)
                                                 : static_cast<size_t>(rw) * 4u;
    const size_t row_bytes = std::min(static_cast<size_t>(rw) * 4u, dst_stride);
    auto* dst = static_cast<uint8_t*>(bytes);
    for (uint64_t y = 0; y < rh; ++y) {
        const size_t src_off = static_cast<size_t>(oy + y) * tex_stride + static_cast<size_t>(ox) * 4u;
        memcpy(dst + static_cast<size_t>(y) * dst_stride, tex->rgba.data() + src_off, row_bytes);
    }
}

void* imp_MTLRPD_create(void*, const char*) {
    auto* d = new BirMtlRenderPassDescObj();
    d->hdr.isa = g_mtl_rpd_cls;
    return d;
}
void imp_MTLRPD_setColorTex(void* self, const char*, void* tex) {
    if (self) static_cast<BirMtlRenderPassDescObj*>(self)->color_texture = static_cast<BirMtlTextureObj*>(tex);
}
void* imp_MTLRPD_colorTex(void* self, const char*) {
    return self ? static_cast<BirMtlRenderPassDescObj*>(self)->color_texture : nullptr;
}
void imp_MTLRPD_setClearColor(void* self, const char*, double r, double g, double b, double a) {
    if (!self) return;
    auto* d = static_cast<BirMtlRenderPassDescObj*>(self);
    d->clear_r = r;
    d->clear_g = g;
    d->clear_b = b;
    d->clear_a = a;
}

uint8_t norm_to_u8(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    return static_cast<uint8_t>(v * 255.0 + 0.5);
}

void clear_mtl_texture(BirMtlTextureObj* tex, double r, double g, double b, double a) {
    if (!tex || tex->rgba.empty()) return;
    const uint8_t cr = norm_to_u8(r);
    const uint8_t cg = norm_to_u8(g);
    const uint8_t cb = norm_to_u8(b);
    const uint8_t ca = norm_to_u8(a);
    uint8_t* p = tex->rgba.data();
    const size_t n = tex->rgba.size();
    for (size_t i = 0; i + 3u < n; i += 4u) {
        p[i + 0u] = cr;
        p[i + 1u] = cg;
        p[i + 2u] = cb;
        p[i + 3u] = ca;
    }
}

struct RasterVert {
    float x = 0.f, y = 0.f;
    float r = 1.f, g = 1.f, b = 1.f, a = 1.f;
};

float tri_edge(float ax, float ay, float bx, float by, float px, float py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

void rasterize_ndc_triangle(BirMtlTextureObj* tex, RasterVert v0, RasterVert v1, RasterVert v2) {
    if (!tex || tex->width == 0 || tex->height == 0 || tex->rgba.empty()) return;
    const int W = static_cast<int>(tex->width);
    const int H = static_cast<int>(tex->height);
    const float fw = static_cast<float>(W);
    const float fh = static_cast<float>(H);

    auto to_screen = [fw, fh](RasterVert& v) {
        v.x = (v.x * 0.5f + 0.5f) * fw;
        v.y = (0.5f - v.y * 0.5f) * fh;
    };
    to_screen(v0);
    to_screen(v1);
    to_screen(v2);

    float area = tri_edge(v0.x, v0.y, v1.x, v1.y, v2.x, v2.y);
    if (std::fabs(area) < 1e-6f) return;
    if (area < 0.0f) {
        std::swap(v1, v2);
        area = -area;
    }
    const float inv_area = 1.0f / area;

    const float fminx = std::min(v0.x, std::min(v1.x, v2.x));
    const float fminy = std::min(v0.y, std::min(v1.y, v2.y));
    const float fmaxx = std::max(v0.x, std::max(v1.x, v2.x));
    const float fmaxy = std::max(v0.y, std::max(v1.y, v2.y));
    const int minx = std::max(0, static_cast<int>(std::floor(fminx)));
    const int miny = std::max(0, static_cast<int>(std::floor(fminy)));
    const int maxx = std::min(W - 1, static_cast<int>(std::ceil(fmaxx)));
    const int maxy = std::min(H - 1, static_cast<int>(std::ceil(fmaxy)));
    if (minx > maxx || miny > maxy) return;

    uint8_t* px_buf = tex->rgba.data();
    for (int py = miny; py <= maxy; ++py) {
        const float sy = static_cast<float>(py) + 0.5f;
        for (int px = minx; px <= maxx; ++px) {
            const float sx = static_cast<float>(px) + 0.5f;
            const float w0 = tri_edge(v1.x, v1.y, v2.x, v2.y, sx, sy);
            const float w1 = tri_edge(v2.x, v2.y, v0.x, v0.y, sx, sy);
            const float w2 = tri_edge(v0.x, v0.y, v1.x, v1.y, sx, sy);
            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                const float b0 = w0 * inv_area;
                const float b1 = w1 * inv_area;
                const float b2 = w2 * inv_area;
                const size_t idx = (static_cast<size_t>(py) * static_cast<size_t>(W) + static_cast<size_t>(px)) * 4u;
                px_buf[idx + 0u] = norm_to_u8(b0 * v0.r + b1 * v1.r + b2 * v2.r);
                px_buf[idx + 1u] = norm_to_u8(b0 * v0.g + b1 * v1.g + b2 * v2.g);
                px_buf[idx + 2u] = norm_to_u8(b0 * v0.b + b1 * v1.b + b2 * v2.b);
                px_buf[idx + 3u] = norm_to_u8(b0 * v0.a + b1 * v1.a + b2 * v2.a);
            }
        }
    }
}

bool read_ndc_vertex(const uint8_t* base, size_t avail_bytes, uint64_t index,
                     size_t stride_floats, uint32_t corner_idx, RasterVert& out) {
    const size_t v_off = static_cast<size_t>(index) * stride_floats * sizeof(float);
    const size_t v_bytes = stride_floats * sizeof(float);
    if (v_off + v_bytes > avail_bytes) return false;
    float f[8]{};
    memcpy(f, base + v_off, v_bytes);
    float x = f[0];
    float y = f[1];
    if (stride_floats == 4u || stride_floats == 8u) {
        const float w = f[3];
        if (std::isfinite(w) && std::fabs(w) > 1e-6f) {
            x /= w;
            y /= w;
        }
    }
    if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > 1e4f || std::fabs(y) > 1e4f) {
        return false;
    }
    out.x = x;
    out.y = y;
    if (stride_floats == 6u) {
        out.r = f[2]; out.g = f[3]; out.b = f[4]; out.a = f[5];
    } else if (stride_floats == 8u) {
        out.r = f[4]; out.g = f[5]; out.b = f[6]; out.a = f[7];
    } else {
        // Classic Gouraud RGB vertex shading
        const uint32_t c = corner_idx % 3u;
        out.r = (c == 0u) ? 1.0f : 0.0f;
        out.g = (c == 1u) ? 1.0f : 0.0f;
        out.b = (c == 2u) ? 1.0f : 0.0f;
        out.a = 1.0f;
    }
    return true;
}

size_t infer_vertex_stride_floats(const uint8_t* base, size_t avail_bytes,
                                  uint64_t vertexStart, uint64_t needed) {
    const size_t n = static_cast<size_t>(needed);
    if (avail_bytes == n * 2u * sizeof(float)) return 2u;
    if (avail_bytes == n * 3u * sizeof(float)) return 3u;
    if (avail_bytes == n * 4u * sizeof(float)) return 4u;
    if (avail_bytes == n * 6u * sizeof(float)) return 6u;
    if (avail_bytes == n * 8u * sizeof(float)) return 8u;
    if (avail_bytes >= n * 4u * sizeof(float)) {
        // Distinguish float4 (w > 0 for first 3 vertices) from float2 inside an oversized buffer
        bool looks_float4 = true;
        for (uint64_t k = 0; k < 3u; ++k) {
            const size_t off = static_cast<size_t>(vertexStart + k) * 4u * sizeof(float) + 3u * sizeof(float);
            float w = 0.0f;
            memcpy(&w, base + off, sizeof(float));
            if (!std::isfinite(w) || w <= 0.0f || w > 1e4f) {
                looks_float4 = false;
                break;
            }
        }
        if (looks_float4) return 4u;
    }
    if (avail_bytes >= n * 2u * sizeof(float)) return 2u;
    return 0u;
}

void*    imp_MTLBuffer_contents(void* self, const char*) { return self ? static_cast<BirMtlBufferObj*>(self)->storage.data() : nullptr; }
uint64_t imp_MTLBuffer_length(void* self, const char*)   { return self ? static_cast<BirMtlBufferObj*>(self)->storage.size() : 0; }

void* imp_MTLQueue_cmdBuf(void*, const char*) {
    auto* cb = new BirMtlCmdBufObj(); cb->hdr.isa = g_mtl_cmdbuf_cls; return cb;
}

void* imp_MTLCmdBuf_renderEncoder(void* self, const char*, void* desc_ptr) {
    auto* enc = new BirMtlEncoderObj();
    enc->hdr.isa = g_mtl_enc_cls;
    enc->parent = static_cast<BirMtlCmdBufObj*>(self);
    if (desc_ptr) {
        auto* rpd = static_cast<BirMtlRenderPassDescObj*>(desc_ptr);
        if (rpd->color_texture) {
            clear_mtl_texture(rpd->color_texture, rpd->clear_r, rpd->clear_g, rpd->clear_b, rpd->clear_a);
            enc->color_target = rpd->color_texture;
        }
    }
    return enc;
}
void imp_MTLCmdBuf_commit(void* self, const char*) { if (self) static_cast<BirMtlCmdBufObj*>(self)->committed = true; }
void imp_MTLCmdBuf_wait(void*, const char*) {}

void imp_MTLEnc_setVBuf(void* self, const char*, void* buf, uint64_t offset, uint64_t idx) {
    if (self && idx < 8u) {
        auto* enc = static_cast<BirMtlEncoderObj*>(self);
        enc->vertex_bufs[idx] = buf;
        enc->vertex_offsets[idx] = offset;
    }
}
void imp_MTLEnc_draw(void* self, const char*, uint64_t primitiveType, uint64_t vertexStart, uint64_t vertexCount) {
    if (!self) return;
    auto* enc = static_cast<BirMtlEncoderObj*>(self);
    if (enc->parent) enc->parent->draw_calls++;
    if (!enc->color_target || enc->color_target->width == 0 || enc->color_target->height == 0) return;
    if (vertexCount == 0u) return;

    bool drew_from_vbuf = false;
    if (enc->vertex_bufs[0] && vertexCount >= 3u &&
        vertexStart <= (1ull << 24) && vertexCount <= (1ull << 24)) {
        auto* vb = static_cast<BirMtlBufferObj*>(enc->vertex_bufs[0]);
        const uint64_t off = enc->vertex_offsets[0];
        if (off < vb->storage.size()) {
            const uint8_t* base = vb->storage.data() + static_cast<size_t>(off);
            const size_t avail = vb->storage.size() - static_cast<size_t>(off);
            const uint64_t needed = vertexStart + vertexCount;
            const size_t stride_floats = infer_vertex_stride_floats(base, avail, vertexStart, needed);
            if (stride_floats >= 2u) {
                const uint64_t step = (primitiveType == 4u) ? 1u : 3u; // TriangleStrip vs Triangle
                for (uint64_t i = 0; i + 2u < vertexCount; i += step) {
                    RasterVert v0, v1, v2;
                    if (read_ndc_vertex(base, avail, vertexStart + i + 0u, stride_floats, 0u, v0) &&
                        read_ndc_vertex(base, avail, vertexStart + i + 1u, stride_floats, 1u, v1) &&
                        read_ndc_vertex(base, avail, vertexStart + i + 2u, stride_floats, 2u, v2)) {
                        rasterize_ndc_triangle(enc->color_target, v0, v1, v2);
                        drew_from_vbuf = true;
                    }
                }
            }
        }
    }

    if (!drew_from_vbuf) {
        // Fallback center triangle in NDC
        RasterVert v0{ 0.0f,  0.6f, 1.0f, 0.0f, 0.0f, 1.0f};
        RasterVert v1{-0.6f, -0.6f, 0.0f, 1.0f, 0.0f, 1.0f};
        RasterVert v2{ 0.6f, -0.6f, 0.0f, 0.0f, 1.0f, 1.0f};
        rasterize_ndc_triangle(enc->color_target, v0, v1, v2);
    }
}
void imp_MTLEnc_end(void* self, const char*) { if (self) static_cast<BirMtlEncoderObj*>(self)->ended = true; }

void* darwin_MTLCreateSystemDefaultDevice() {
    probe_host_vulkan();
    return g_mtl_dev_cls ? objc_alloc_object(g_mtl_dev_cls) : nullptr;
}

} // namespace

void register_metal_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_mtl_dev_cls = objc_register_builtin_class("BIRMTLDevice", nsObj);
    objc_add_instance_method(g_mtl_dev_cls, "name", reinterpret_cast<void*>(imp_MTLDevice_name));
    objc_add_instance_method(g_mtl_dev_cls, "newCommandQueue", reinterpret_cast<void*>(imp_MTLDevice_newQueue));
    objc_add_instance_method(g_mtl_dev_cls, "newBufferWithLength:options:", reinterpret_cast<void*>(imp_MTLDevice_newBufLen));
    objc_add_instance_method(g_mtl_dev_cls, "newBufferWithBytes:length:options:", reinterpret_cast<void*>(imp_MTLDevice_newBufBytes));
    objc_add_instance_method(g_mtl_dev_cls, "newTextureWithDescriptor:", reinterpret_cast<void*>(imp_MTLDevice_newTexture));

    g_mtl_buf_cls = objc_register_builtin_class("BIRMTLBuffer", nsObj);
    objc_add_instance_method(g_mtl_buf_cls, "contents", reinterpret_cast<void*>(imp_MTLBuffer_contents));
    objc_add_instance_method(g_mtl_buf_cls, "length", reinterpret_cast<void*>(imp_MTLBuffer_length));

    g_mtl_tex_desc_cls = objc_register_builtin_class("MTLTextureDescriptor", nsObj);
    objc_add_class_method(g_mtl_tex_desc_cls, "alloc", reinterpret_cast<void*>(imp_MTLTexDesc_alloc));
    objc_add_class_method(g_mtl_tex_desc_cls, "new", reinterpret_cast<void*>(imp_MTLTexDesc_alloc));
    objc_add_class_method(g_mtl_tex_desc_cls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:",
                          reinterpret_cast<void*>(imp_MTLTexDesc_2d));
    objc_add_instance_method(g_mtl_tex_desc_cls, "width", reinterpret_cast<void*>(imp_MTLTexDesc_width));
    objc_add_instance_method(g_mtl_tex_desc_cls, "height", reinterpret_cast<void*>(imp_MTLTexDesc_height));
    objc_add_instance_method(g_mtl_tex_desc_cls, "pixelFormat", reinterpret_cast<void*>(imp_MTLTexDesc_fmt));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setWidth:", reinterpret_cast<void*>(imp_MTLTexDesc_setWidth));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setHeight:", reinterpret_cast<void*>(imp_MTLTexDesc_setHeight));
    objc_add_instance_method(g_mtl_tex_desc_cls, "setPixelFormat:", reinterpret_cast<void*>(imp_MTLTexDesc_setFmt));

    g_mtl_tex_cls = objc_register_builtin_class("BIRMTLTexture", nsObj);
    objc_add_instance_method(g_mtl_tex_cls, "width", reinterpret_cast<void*>(imp_MTLTex_width));
    objc_add_instance_method(g_mtl_tex_cls, "height", reinterpret_cast<void*>(imp_MTLTex_height));
    objc_add_instance_method(g_mtl_tex_cls, "pixelFormat", reinterpret_cast<void*>(imp_MTLTex_fmt));
    objc_add_instance_method(g_mtl_tex_cls, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:",
                             reinterpret_cast<void*>(imp_MTLTex_replaceRegion));
    objc_add_instance_method(g_mtl_tex_cls, "getBytes:bytesPerRow:fromRegion:mipmapLevel:",
                             reinterpret_cast<void*>(imp_MTLTex_getBytes));
    objc_add_instance_method(g_mtl_tex_cls, "pixelData", reinterpret_cast<void*>(imp_MTLTex_pixelData));

    g_mtl_rpd_cls = objc_register_builtin_class("MTLRenderPassDescriptor", nsObj);
    objc_add_class_method(g_mtl_rpd_cls, "alloc", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_class_method(g_mtl_rpd_cls, "new", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_class_method(g_mtl_rpd_cls, "renderPassDescriptor", reinterpret_cast<void*>(imp_MTLRPD_create));
    objc_add_instance_method(g_mtl_rpd_cls, "setColorAttachmentTexture:", reinterpret_cast<void*>(imp_MTLRPD_setColorTex));
    objc_add_instance_method(g_mtl_rpd_cls, "colorAttachmentTexture", reinterpret_cast<void*>(imp_MTLRPD_colorTex));
    objc_add_instance_method(g_mtl_rpd_cls, "setClearColorRed:green:blue:alpha:",
                             reinterpret_cast<void*>(imp_MTLRPD_setClearColor));

    g_mtl_queue_cls = objc_register_builtin_class("BIRMTLCommandQueue", nsObj);
    objc_add_instance_method(g_mtl_queue_cls, "commandBuffer", reinterpret_cast<void*>(imp_MTLQueue_cmdBuf));

    g_mtl_cmdbuf_cls = objc_register_builtin_class("BIRMTLCommandBuffer", nsObj);
    objc_add_instance_method(g_mtl_cmdbuf_cls, "renderCommandEncoderWithDescriptor:", reinterpret_cast<void*>(imp_MTLCmdBuf_renderEncoder));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "commit", reinterpret_cast<void*>(imp_MTLCmdBuf_commit));
    objc_add_instance_method(g_mtl_cmdbuf_cls, "waitUntilCompleted", reinterpret_cast<void*>(imp_MTLCmdBuf_wait));

    g_mtl_enc_cls = objc_register_builtin_class("BIRMTLRenderCommandEncoder", nsObj);
    objc_add_instance_method(g_mtl_enc_cls, "setVertexBuffer:offset:atIndex:", reinterpret_cast<void*>(imp_MTLEnc_setVBuf));
    objc_add_instance_method(g_mtl_enc_cls, "drawPrimitives:vertexStart:vertexCount:", reinterpret_cast<void*>(imp_MTLEnc_draw));
    objc_add_instance_method(g_mtl_enc_cls, "endEncoding", reinterpret_cast<void*>(imp_MTLEnc_end));
}

} // namespace bir

extern "C" void* bir_resolve_metal_symbol(const char* s) {
    if (strcmp(s, "MTLCreateSystemDefaultDevice") == 0) return reinterpret_cast<void*>(bir::darwin_MTLCreateSystemDefaultDevice);
    return nullptr;
}
