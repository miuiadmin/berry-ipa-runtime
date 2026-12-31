// OpenGL ES 2.0/3.0 + EAGLContext 洁净室混合兼容桥接：
// 实现线程局部 EAGLContext 上下文管理、默认软件 RGBA8 帧缓冲、FBO/RBO/VBO/纹理/着色器程序状态机，
// 以及支持 VBO 与客户端顶点指针的 NDC 填充三角形软光栅与 glReadPixels 像素回读。
#include "bir/objc.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 零头文件 OpenGL ES 2.0 / 3.0 C ABI 类型与常量（严格对齐 Khronos gl2.h / gl3.h）
// ============================================================================
using GLenum     = uint32_t;
using GLboolean  = uint8_t;
using GLbitfield = uint32_t;
using GLbyte     = int8_t;
using GLshort    = int16_t;
using GLint      = int32_t;
using GLsizei    = int32_t;
using GLubyte    = uint8_t;
using GLushort   = uint16_t;
using GLuint     = uint32_t;
using GLfloat    = float;
using GLclampf   = float;
using GLintptr   = intptr_t;
using GLsizeiptr = ptrdiff_t;
using GLchar     = char;

constexpr GLenum kGlNoError                     = 0x0000u;
constexpr GLenum kGlInvalidEnum                 = 0x0500u;
constexpr GLenum kGlInvalidValue                = 0x0501u;
constexpr GLenum kGlInvalidOperation            = 0x0502u;
constexpr GLenum kGlOutOfMemory                 = 0x0505u;

constexpr GLbitfield kGlDepthBufferBit          = 0x00000100u;
constexpr GLbitfield kGlStencilBufferBit        = 0x00000400u;
constexpr GLbitfield kGlColorBufferBit          = 0x00004000u;

constexpr GLenum kGlPoints                      = 0x0000u;
constexpr GLenum kGlLines                       = 0x0001u;
constexpr GLenum kGlLineLoop                    = 0x0002u;
constexpr GLenum kGlLineStrip                   = 0x0003u;
constexpr GLenum kGlTriangles                   = 0x0004u;
constexpr GLenum kGlTriangleStrip               = 0x0005u;
constexpr GLenum kGlTriangleFan                 = 0x0006u;

constexpr GLenum kGlZero                        = 0x0000u;
constexpr GLenum kGlOne                         = 0x0001u;
constexpr GLenum kGlSrcColor                    = 0x0300u;
constexpr GLenum kGlOneMinusSrcColor            = 0x0301u;
constexpr GLenum kGlSrcAlpha                    = 0x0302u;
constexpr GLenum kGlOneMinusSrcAlpha            = 0x0303u;
constexpr GLenum kGlDstAlpha                    = 0x0304u;
constexpr GLenum kGlOneMinusDstAlpha            = 0x0305u;
constexpr GLenum kGlDstColor                    = 0x0306u;
constexpr GLenum kGlOneMinusDstColor            = 0x0307u;

constexpr GLenum kGlCullFace                    = 0x0B44u;
constexpr GLenum kGlDepthTest                   = 0x0B71u;
constexpr GLenum kGlBlend                       = 0x0BE2u;
constexpr GLenum kGlScissorTest                 = 0x0C11u;

constexpr GLenum kGlMaxTextureSize              = 0x0D33u;
constexpr GLenum kGlViewportEnum                = 0x0BA2u;
constexpr GLenum kGlTexture2D                   = 0x0DE1u;

constexpr GLenum kGlByte                        = 0x1400u;
constexpr GLenum kGlUnsignedByte                = 0x1401u;
constexpr GLenum kGlShort                       = 0x1402u;
constexpr GLenum kGlUnsignedShort               = 0x1403u;
constexpr GLenum kGlInt                         = 0x1404u;
constexpr GLenum kGlUnsignedInt                 = 0x1405u;
constexpr GLenum kGlFloat                       = 0x1406u;

constexpr GLenum kGlAlpha                       = 0x1906u;
constexpr GLenum kGlRgb                         = 0x1907u;
constexpr GLenum kGlRgba                        = 0x1908u;
constexpr GLenum kGlLuminance                   = 0x1909u;
constexpr GLenum kGlLuminanceAlpha              = 0x190Au;
constexpr GLenum kGlBgraExt                     = 0x80E1u;

constexpr GLenum kGlVendor                      = 0x1F00u;
constexpr GLenum kGlRenderer                    = 0x1F01u;
constexpr GLenum kGlVersion                     = 0x1F02u;
constexpr GLenum kGlExtensions                  = 0x1F03u;
constexpr GLenum kGlShadingLanguageVersion      = 0x8B8Cu;

constexpr GLenum kGlTexture0                    = 0x84C0u;
constexpr GLenum kGlArrayBuffer                 = 0x8892u;
constexpr GLenum kGlElementArrayBuffer          = 0x8893u;

constexpr GLenum kGlFragmentShader              = 0x8B30u;
constexpr GLenum kGlVertexShader                = 0x8B31u;
constexpr GLenum kGlShaderType                  = 0x8B4Fu;
constexpr GLenum kGlDeleteStatus                = 0x8B80u;
constexpr GLenum kGlCompileStatus               = 0x8B81u;
constexpr GLenum kGlLinkStatus                  = 0x8B82u;
constexpr GLenum kGlValidateStatus              = 0x8B83u;
constexpr GLenum kGlInfoLogLength               = 0x8B84u;
constexpr GLenum kGlAttachedShaders             = 0x8B85u;
constexpr GLenum kGlActiveUniforms              = 0x8B86u;
constexpr GLenum kGlShaderSourceLength          = 0x8B88u;
constexpr GLenum kGlActiveAttributes            = 0x8B89u;

constexpr GLenum kGlReadFramebuffer             = 0x8CA8u;
constexpr GLenum kGlDrawFramebuffer             = 0x8CA9u;
constexpr GLenum kGlFramebufferComplete         = 0x8CD5u;
constexpr GLenum kGlColorAttachment0            = 0x8CE0u;
constexpr GLenum kGlDepthAttachment             = 0x8D00u;
constexpr GLenum kGlStencilAttachment           = 0x8D20u;
constexpr GLenum kGlFramebuffer                 = 0x8D40u;
constexpr GLenum kGlRenderbuffer                = 0x8D41u;
constexpr GLenum kGlFramebufferBinding          = 0x8CA6u;
constexpr GLenum kGlRenderbufferBinding         = 0x8CA7u;
constexpr GLenum kGlCurrentProgram              = 0x8B8Du;
constexpr GLenum kGlArrayBufferBinding          = 0x8894u;
constexpr GLenum kGlMaxVertexAttribsEnum        = 0x8869u;

constexpr uint32_t kDefaultFbWidth              = 256u;
constexpr uint32_t kDefaultFbHeight             = 256u;
constexpr uint32_t kMaxSurfaceDim               = 4096u;
constexpr uint32_t kMaxVertexAttribs            = 16u;
constexpr uint32_t kMaxTextureUnits             = 32u;

// ============================================================================
// 软件渲染表面与 OpenGL ES 对象状态
// ============================================================================
struct GlSurface {
    uint32_t width = kDefaultFbWidth;
    uint32_t height = kDefaultFbHeight;
    std::vector<uint8_t> rgba;
    std::vector<float> depth;

    void init(uint32_t w, uint32_t h) {
        width = std::min(w, kMaxSurfaceDim);
        height = std::min(h, kMaxSurfaceDim);
        const size_t px_count = static_cast<size_t>(width) * static_cast<size_t>(height);
        rgba.assign(px_count * 4u, 0u);
        depth.assign(px_count, 1.0f);
    }

    void ensure_size(uint32_t need_w, uint32_t need_h) {
        const uint32_t tw = std::min(std::max(width, need_w), kMaxSurfaceDim);
        const uint32_t th = std::min(std::max(height, need_h), kMaxSurfaceDim);
        const size_t expected_rgba = static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u;
        if (tw == width && th == height && rgba.size() == expected_rgba) {
            if (depth.size() != static_cast<size_t>(tw) * static_cast<size_t>(th)) {
                depth.assign(static_cast<size_t>(tw) * static_cast<size_t>(th), 1.0f);
            }
            return;
        }
        std::vector<uint8_t> new_rgba(expected_rgba, 0u);
        std::vector<float> new_depth(static_cast<size_t>(tw) * static_cast<size_t>(th), 1.0f);
        if (!rgba.empty() && width > 0u && height > 0u) {
            const uint32_t copy_w = std::min(width, tw);
            const uint32_t copy_h = std::min(height, th);
            for (uint32_t y = 0u; y < copy_h; ++y) {
                const size_t src_row = static_cast<size_t>(y) * static_cast<size_t>(width);
                const size_t dst_row = static_cast<size_t>(y) * static_cast<size_t>(tw);
                memcpy(new_rgba.data() + dst_row * 4u,
                       rgba.data() + src_row * 4u,
                       static_cast<size_t>(copy_w) * 4u);
                if (depth.size() >= (src_row + copy_w)) {
                    memcpy(new_depth.data() + dst_row,
                           depth.data() + src_row,
                           static_cast<size_t>(copy_w) * sizeof(float));
                }
            }
        }
        width = tw;
        height = th;
        rgba = std::move(new_rgba);
        depth = std::move(new_depth);
    }
};

struct GlBufferObj {
    std::vector<uint8_t> data;
    GLenum usage = 0u;
};

struct GlRenderbufferObj {
    GLenum internal_format = kGlRgba;
    GlSurface surface;
};

struct GlFramebufferObj {
    GLuint color_rb = 0u;
    GLuint depth_rb = 0u;
    GLuint stencil_rb = 0u;
    GLuint color_tex = 0u;
    GlSurface fallback_surface;
};

struct GlTextureObj {
    GLenum target = kGlTexture2D;
    GLenum internal_format = kGlRgba;
    GlSurface surface;
    std::unordered_map<GLenum, GLint> params;
};

struct GlShaderObj {
    GLenum type = 0u;
    std::string source;
    bool compiled = false;
    bool deleted = false;
};

struct GlVec4 {
    float v[4] = {1.0f, 1.0f, 1.0f, 1.0f};
};

struct GlProgramObj {
    std::vector<GLuint> attached_shaders;
    bool linked = false;
    bool deleted = false;

    std::unordered_map<std::string, GLint> uniform_locs;
    std::unordered_map<GLint, std::string> uniform_names;
    GLint next_uniform_loc = 0;

    std::unordered_map<std::string, GLint> attrib_locs;
    GLint next_attrib_loc = 0;

    std::unordered_map<GLint, GlVec4> vec4_uniforms;
    std::unordered_map<GLint, GLint> int_uniforms;
    bool has_color_uniform = false;
    bool has_named_color_uniform = false;
    GlVec4 active_color{};
};

struct GlVertexAttrib {
    bool enabled = false;
    GLint size = 4;
    GLenum type = kGlFloat;
    GLboolean normalized = 0u;
    GLsizei stride = 0;
    const void* pointer = nullptr;
    GLuint vbo = 0u;
};

struct EaglContextState {
    uint64_t api = 2u;
    uint32_t present_count = 0u;
    GLenum last_error = kGlNoError;

    // 视口与裁剪状态
    GLint viewport_x = 0;
    GLint viewport_y = 0;
    GLsizei viewport_w = static_cast<GLsizei>(kDefaultFbWidth);
    GLsizei viewport_h = static_cast<GLsizei>(kDefaultFbHeight);

    GLint scissor_x = 0;
    GLint scissor_y = 0;
    GLsizei scissor_w = static_cast<GLsizei>(kDefaultFbWidth);
    GLsizei scissor_h = static_cast<GLsizei>(kDefaultFbHeight);
    bool scissor_set = false;

    // 清屏与混合状态
    float clear_r = 0.0f;
    float clear_g = 0.0f;
    float clear_b = 0.0f;
    float clear_a = 0.0f;
    float clear_depth = 1.0f;
    bool depth_mask = true;

    bool blend_enabled = false;
    bool depth_test_enabled = false;
    bool scissor_test_enabled = false;
    bool cull_face_enabled = false;
    GLenum blend_src = kGlOne;
    GLenum blend_dst = kGlZero;
    std::unordered_map<GLenum, bool> caps;

    // 默认帧缓冲
    GlSurface default_fb;

    // 对象绑定状态
    GLuint bound_array_buffer = 0u;
    GLuint bound_element_buffer = 0u;
    GLuint bound_draw_fbo = 0u;
    GLuint bound_read_fbo = 0u;
    GLuint bound_rbo = 0u;
    uint32_t active_texture_unit = 0u;
    GLuint bound_textures_2d[kMaxTextureUnits]{};
    GLuint current_program = 0u;

    // 无程序绑定时的回退 Uniform 颜色
    bool fallback_has_color = false;
    GlVec4 fallback_color{};

    // 顶点属性数组
    GlVertexAttrib attribs[kMaxVertexAttribs]{};

    // 资源表与句柄生成器
    GLuint next_buffer_id = 1u;
    GLuint next_fbo_id = 1u;
    GLuint next_rbo_id = 1u;
    GLuint next_tex_id = 1u;
    GLuint next_shader_id = 1u;
    GLuint next_program_id = 1u;

    std::unordered_map<GLuint, GlBufferObj> buffers;
    std::unordered_map<GLuint, GlFramebufferObj> framebuffers;
    std::unordered_map<GLuint, GlRenderbufferObj> renderbuffers;
    std::unordered_map<GLuint, GlTextureObj> textures;
    std::unordered_map<GLuint, GlShaderObj> shaders;
    std::unordered_map<GLuint, GlProgramObj> programs;

    EaglContextState() {
        default_fb.init(kDefaultFbWidth, kDefaultFbHeight);
    }
};

// ============================================================================
// 全局 EAGLContext 注册表与线程局部当前上下文
// ============================================================================
ObjcClass* g_eagl_context_cls = nullptr;
std::mutex g_eagl_mu;
std::unordered_map<void*, std::unique_ptr<EaglContextState>> g_eagl_states;
thread_local void* g_tls_current_eagl_ctx = nullptr;

EaglContextState* lookup_context_state(void* obj) {
    if (!obj) return nullptr;
    std::lock_guard<std::mutex> lock(g_eagl_mu);
    auto it = g_eagl_states.find(obj);
    return (it != g_eagl_states.end()) ? it->second.get() : nullptr;
}

EaglContextState* reset_context_state(void* obj, uint64_t api) {
    if (!obj) return nullptr;
    std::lock_guard<std::mutex> lock(g_eagl_mu);
    auto st = std::make_unique<EaglContextState>();
    st->api = (api == 3u) ? 3u : ((api == 1u) ? 1u : 2u);
    EaglContextState* raw = st.get();
    g_eagl_states[obj] = std::move(st);
    return raw;
}

EaglContextState* current_ctx() {
    return lookup_context_state(g_tls_current_eagl_ctx);
}

void set_gl_error(EaglContextState* ctx, GLenum err) {
    if (ctx && ctx->last_error == kGlNoError) {
        ctx->last_error = err;
    }
}

float clamp_unit(float v) {
    if (!(v > 0.0f)) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return v;
}

uint8_t float_to_u8(float v) {
    const float c = clamp_unit(v);
    return static_cast<uint8_t>(c * 255.0f + 0.5f);
}

bool contains_color_hint(const std::string& name) {
    std::string lower;
    lower.reserve(name.size());
    for (char ch : name) {
        if (ch >= 'A' && ch <= 'Z') {
            lower.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            lower.push_back(ch);
        }
    }
    return lower.find("color") != std::string::npos ||
           lower.find("colour") != std::string::npos ||
           lower.find("tint") != std::string::npos ||
           lower.find("rgba") != std::string::npos;
}

GlSurface* active_surface_for_fbo(EaglContextState* ctx, GLuint fbo_id) {
    if (!ctx) return nullptr;
    if (fbo_id == 0u) return &ctx->default_fb;
    auto fit = ctx->framebuffers.find(fbo_id);
    if (fit == ctx->framebuffers.end()) return &ctx->default_fb;
    GlFramebufferObj& fb = fit->second;
    if (fb.color_rb != 0u) {
        auto rit = ctx->renderbuffers.find(fb.color_rb);
        if (rit != ctx->renderbuffers.end()) {
            if (rit->second.surface.rgba.empty()) {
                rit->second.surface.init(kDefaultFbWidth, kDefaultFbHeight);
            }
            return &rit->second.surface;
        }
    }
    if (fb.color_tex != 0u) {
        auto tit = ctx->textures.find(fb.color_tex);
        if (tit != ctx->textures.end() && tit->second.surface.width > 0u &&
            tit->second.surface.height > 0u && !tit->second.surface.rgba.empty()) {
            return &tit->second.surface;
        }
    }
    if (fb.fallback_surface.rgba.empty()) {
        fb.fallback_surface.init(kDefaultFbWidth, kDefaultFbHeight);
    }
    return &fb.fallback_surface;
}

void ensure_surface_covers_viewport(EaglContextState* ctx, GlSurface* surf) {
    if (!ctx || !surf) return;
    if (ctx->viewport_w <= 0 || ctx->viewport_h <= 0) return;
    const int64_t right = static_cast<int64_t>(ctx->viewport_x) + static_cast<int64_t>(ctx->viewport_w);
    const int64_t top   = static_cast<int64_t>(ctx->viewport_y) + static_cast<int64_t>(ctx->viewport_h);
    if (right > 0 && top > 0) {
        const uint32_t need_w = static_cast<uint32_t>(std::min<int64_t>(right, kMaxSurfaceDim));
        const uint32_t need_h = static_cast<uint32_t>(std::min<int64_t>(top, kMaxSurfaceDim));
        surf->ensure_size(need_w, need_h);
    }
}

void compute_blend_factor(GLenum factor, const float src[4], const float dst[4], float out[4]) {
    switch (factor) {
        case kGlZero:
            out[0] = out[1] = out[2] = out[3] = 0.0f;
            break;
        case kGlOne:
            out[0] = out[1] = out[2] = out[3] = 1.0f;
            break;
        case kGlSrcColor:
            out[0] = src[0]; out[1] = src[1]; out[2] = src[2]; out[3] = src[3];
            break;
        case kGlOneMinusSrcColor:
            out[0] = 1.0f - src[0]; out[1] = 1.0f - src[1];
            out[2] = 1.0f - src[2]; out[3] = 1.0f - src[3];
            break;
        case kGlDstColor:
            out[0] = dst[0]; out[1] = dst[1]; out[2] = dst[2]; out[3] = dst[3];
            break;
        case kGlOneMinusDstColor:
            out[0] = 1.0f - dst[0]; out[1] = 1.0f - dst[1];
            out[2] = 1.0f - dst[2]; out[3] = 1.0f - dst[3];
            break;
        case kGlSrcAlpha:
            out[0] = out[1] = out[2] = out[3] = src[3];
            break;
        case kGlOneMinusSrcAlpha:
            out[0] = out[1] = out[2] = out[3] = 1.0f - src[3];
            break;
        case kGlDstAlpha:
            out[0] = out[1] = out[2] = out[3] = dst[3];
            break;
        case kGlOneMinusDstAlpha:
            out[0] = out[1] = out[2] = out[3] = 1.0f - dst[3];
            break;
        default:
            out[0] = out[1] = out[2] = out[3] = 1.0f;
            break;
    }
}

size_t gl_type_byte_size(GLenum type) {
    switch (type) {
        case kGlByte:
        case kGlUnsignedByte:  return 1u;
        case kGlShort:
        case kGlUnsignedShort: return 2u;
        case kGlInt:
        case kGlUnsignedInt:
        case kGlFloat:         return 4u;
        default:               return 4u;
    }
}

float decode_attrib_component(const uint8_t* ptr, GLenum type, GLboolean normalized) {
    switch (type) {
        case kGlFloat: {
            float v = 0.0f;
            memcpy(&v, ptr, sizeof(float));
            return v;
        }
        case kGlByte: {
            int8_t v = 0;
            memcpy(&v, ptr, sizeof(int8_t));
            return normalized ? std::max(-1.0f, static_cast<float>(v) / 127.0f) : static_cast<float>(v);
        }
        case kGlUnsignedByte: {
            uint8_t v = *ptr;
            return normalized ? (static_cast<float>(v) / 255.0f) : static_cast<float>(v);
        }
        case kGlShort: {
            int16_t v = 0;
            memcpy(&v, ptr, sizeof(int16_t));
            return normalized ? std::max(-1.0f, static_cast<float>(v) / 32767.0f) : static_cast<float>(v);
        }
        case kGlUnsignedShort: {
            uint16_t v = 0;
            memcpy(&v, ptr, sizeof(uint16_t));
            return normalized ? (static_cast<float>(v) / 65535.0f) : static_cast<float>(v);
        }
        case kGlInt: {
            int32_t v = 0;
            memcpy(&v, ptr, sizeof(int32_t));
            return static_cast<float>(v);
        }
        case kGlUnsignedInt: {
            uint32_t v = 0;
            memcpy(&v, ptr, sizeof(uint32_t));
            return static_cast<float>(v);
        }
        default:
            return 0.0f;
    }
}

struct NdcVertex {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

bool fetch_ndc_vertex(const EaglContextState* ctx, const GlVertexAttrib& attr,
                      uint32_t vert_idx, NdcVertex& out) {
    if (!ctx || attr.size < 2 || attr.size > 4) return false;
    const size_t comp_bytes = gl_type_byte_size(attr.type);
    const size_t elem_bytes = static_cast<size_t>(attr.size) * comp_bytes;
    const size_t stride_bytes = (attr.stride > 0) ? static_cast<size_t>(attr.stride) : elem_bytes;

    const uint8_t* elem_ptr = nullptr;
    if (attr.vbo != 0u) {
        auto bit = ctx->buffers.find(attr.vbo);
        if (bit == ctx->buffers.end()) return false;
        const auto& storage = bit->second.data;
        const size_t base_off = reinterpret_cast<uintptr_t>(attr.pointer);
        const size_t byte_off = base_off + static_cast<size_t>(vert_idx) * stride_bytes;
        if (byte_off > storage.size() || elem_bytes > storage.size() - byte_off) {
            return false;
        }
        elem_ptr = storage.data() + byte_off;
    } else {
        if (!attr.pointer) return false;
        const auto* base = static_cast<const uint8_t*>(attr.pointer);
        elem_ptr = base + static_cast<size_t>(vert_idx) * stride_bytes;
    }

    float vals[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    for (GLint c = 0; c < attr.size; ++c) {
        vals[c] = decode_attrib_component(elem_ptr + static_cast<size_t>(c) * comp_bytes,
                                          attr.type, attr.normalized);
    }
    if (attr.size == 4 && std::isfinite(vals[3]) && std::fabs(vals[3]) > 1e-6f) {
        vals[0] /= vals[3];
        vals[1] /= vals[3];
        vals[2] /= vals[3];
    }
    if (!std::isfinite(vals[0]) || !std::isfinite(vals[1]) || !std::isfinite(vals[2])) {
        return false;
    }
    if (std::fabs(vals[0]) > 1e4f || std::fabs(vals[1]) > 1e4f) {
        return false;
    }
    out.x = vals[0];
    out.y = vals[1];
    out.z = vals[2];
    return true;
}

float edge_fn(float ax, float ay, float bx, float by, float px, float py) {
    return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

void get_active_draw_color(const EaglContextState* ctx, float out_rgba[4]) {
    out_rgba[0] = 1.0f;
    out_rgba[1] = 1.0f;
    out_rgba[2] = 1.0f;
    out_rgba[3] = 1.0f;
    if (!ctx) return;

    if (ctx->current_program != 0u) {
        auto pit = ctx->programs.find(ctx->current_program);
        if (pit != ctx->programs.end() && pit->second.has_color_uniform) {
            for (int i = 0; i < 4; ++i) {
                out_rgba[i] = clamp_unit(pit->second.active_color.v[i]);
            }
            return;
        }
    }
    if (ctx->fallback_has_color) {
        for (int i = 0; i < 4; ++i) {
            out_rgba[i] = clamp_unit(ctx->fallback_color.v[i]);
        }
    }
}

void rasterize_triangle(EaglContextState* ctx, GlSurface* surf,
                        NdcVertex a, NdcVertex b, NdcVertex c,
                        const float color[4]) {
    if (!ctx || !surf || surf->width == 0u || surf->height == 0u || surf->rgba.empty()) return;
    if (ctx->viewport_w <= 0 || ctx->viewport_h <= 0) return;

    const float vx = static_cast<float>(ctx->viewport_x);
    const float vy = static_cast<float>(ctx->viewport_y);
    const float vw = static_cast<float>(ctx->viewport_w);
    const float vh = static_cast<float>(ctx->viewport_h);

    auto ndc_to_window = [vx, vy, vw, vh](NdcVertex& v) {
        v.x = vx + (v.x * 0.5f + 0.5f) * vw;
        v.y = vy + (v.y * 0.5f + 0.5f) * vh;
        v.z = v.z * 0.5f + 0.5f;
    };
    ndc_to_window(a);
    ndc_to_window(b);
    ndc_to_window(c);

    float area = edge_fn(a.x, a.y, b.x, b.y, c.x, c.y);
    if (std::fabs(area) < 1e-6f) return;
    if (area < 0.0f) {
        std::swap(b, c);
        area = -area;
    }
    const float inv_area = 1.0f / area;

    const int W = static_cast<int>(surf->width);
    const int H = static_cast<int>(surf->height);

    int clip_minx = std::max(0, ctx->viewport_x);
    int clip_miny = std::max(0, ctx->viewport_y);
    int clip_maxx = std::min(W - 1, ctx->viewport_x + ctx->viewport_w - 1);
    int clip_maxy = std::min(H - 1, ctx->viewport_y + ctx->viewport_h - 1);
    if (ctx->scissor_test_enabled && ctx->scissor_set) {
        clip_minx = std::max(clip_minx, ctx->scissor_x);
        clip_miny = std::max(clip_miny, ctx->scissor_y);
        clip_maxx = std::min(clip_maxx, ctx->scissor_x + ctx->scissor_w - 1);
        clip_maxy = std::min(clip_maxy, ctx->scissor_y + ctx->scissor_h - 1);
    }
    if (clip_minx > clip_maxx || clip_miny > clip_maxy) return;

    const float fminx = std::min(a.x, std::min(b.x, c.x));
    const float fminy = std::min(a.y, std::min(b.y, c.y));
    const float fmaxx = std::max(a.x, std::max(b.x, c.x));
    const float fmaxy = std::max(a.y, std::max(b.y, c.y));

    const int minx = std::max(clip_minx, static_cast<int>(std::floor(fminx)));
    const int miny = std::max(clip_miny, static_cast<int>(std::floor(fminy)));
    const int maxx = std::min(clip_maxx, static_cast<int>(std::ceil(fmaxx)));
    const int maxy = std::min(clip_maxy, static_cast<int>(std::ceil(fmaxy)));
    if (minx > maxx || miny > maxy) return;

    const uint8_t cr = float_to_u8(color[0]);
    const uint8_t cg = float_to_u8(color[1]);
    const uint8_t cb = float_to_u8(color[2]);
    const uint8_t ca = float_to_u8(color[3]);
    const bool use_blend = ctx->blend_enabled;
    const bool use_depth = ctx->depth_test_enabled &&
                           (surf->depth.size() == static_cast<size_t>(W) * static_cast<size_t>(H));

    uint8_t* px_buf = surf->rgba.data();
    float* z_buf = use_depth ? surf->depth.data() : nullptr;

    for (int py = miny; py <= maxy; ++py) {
        const float sy = static_cast<float>(py) + 0.5f;
        for (int px = minx; px <= maxx; ++px) {
            const float sx = static_cast<float>(px) + 0.5f;
            const float w0 = edge_fn(b.x, b.y, c.x, c.y, sx, sy);
            const float w1 = edge_fn(c.x, c.y, a.x, a.y, sx, sy);
            const float w2 = edge_fn(a.x, a.y, b.x, b.y, sx, sy);
            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                const size_t pixel_idx = static_cast<size_t>(py) * static_cast<size_t>(W) +
                                         static_cast<size_t>(px);
                if (use_depth) {
                    const float z = (w0 * a.z + w1 * b.z + w2 * c.z) * inv_area;
                    if (z > z_buf[pixel_idx]) continue;
                    if (ctx->depth_mask) z_buf[pixel_idx] = z;
                }
                const size_t byte_idx = pixel_idx * 4u;
                if (use_blend) {
                    const float dst[4] = {
                        static_cast<float>(px_buf[byte_idx + 0u]) / 255.0f,
                        static_cast<float>(px_buf[byte_idx + 1u]) / 255.0f,
                        static_cast<float>(px_buf[byte_idx + 2u]) / 255.0f,
                        static_cast<float>(px_buf[byte_idx + 3u]) / 255.0f
                    };
                    float sf[4]{};
                    float df[4]{};
                    compute_blend_factor(ctx->blend_src, color, dst, sf);
                    compute_blend_factor(ctx->blend_dst, color, dst, df);
                    px_buf[byte_idx + 0u] = float_to_u8(color[0] * sf[0] + dst[0] * df[0]);
                    px_buf[byte_idx + 1u] = float_to_u8(color[1] * sf[1] + dst[1] * df[1]);
                    px_buf[byte_idx + 2u] = float_to_u8(color[2] * sf[2] + dst[2] * df[2]);
                    px_buf[byte_idx + 3u] = float_to_u8(color[3] * sf[3] + dst[3] * df[3]);
                } else {
                    px_buf[byte_idx + 0u] = cr;
                    px_buf[byte_idx + 1u] = cg;
                    px_buf[byte_idx + 2u] = cb;
                    px_buf[byte_idx + 3u] = ca;
                }
            }
        }
    }
}

const GlVertexAttrib* find_position_attrib(const EaglContextState* ctx) {
    if (!ctx) return nullptr;
    if (ctx->attribs[0].enabled && ctx->attribs[0].size >= 2) {
        return &ctx->attribs[0];
    }
    for (uint32_t i = 1u; i < kMaxVertexAttribs; ++i) {
        if (ctx->attribs[i].enabled && ctx->attribs[i].size >= 2) {
            return &ctx->attribs[i];
        }
    }
    return nullptr;
}

// ============================================================================
// EAGLContext Objective-C 方法实现
// ============================================================================
void* imp_EAGLContext_init(void* self, const char*) {
    if (!self) return nullptr;
    reset_context_state(self, 2u);
    return self;
}

void* imp_EAGLContext_initWithAPI(void* self, const char*, uint64_t api) {
    if (!self) return nullptr;
    reset_context_state(self, api);
    return self;
}

void* imp_EAGLContext_initWithAPISharegroup(void* self, const char*, uint64_t api, void*) {
    if (!self) return nullptr;
    reset_context_state(self, api);
    return self;
}

int imp_EAGLContext_setCurrentContext(void*, const char*, void* ctx) {
    g_tls_current_eagl_ctx = ctx;
    return 1;
}

void* imp_EAGLContext_currentContext(void*, const char*) {
    return g_tls_current_eagl_ctx;
}

uint64_t imp_EAGLContext_API(void* self, const char*) {
    auto* st = lookup_context_state(self);
    return st ? st->api : 0u;
}

int imp_EAGLContext_presentRenderbuffer(void* self, const char*, uint64_t) {
    auto* st = lookup_context_state(self);
    if (st) {
        st->present_count++;
    }
    return 1;
}

int imp_EAGLContext_renderbufferStorageFromDrawable(void*, const char*, uint64_t, void*) {
    return 1;
}

void* imp_EAGLContext_sharegroup(void*, const char*) {
    return nullptr;
}

// ============================================================================
// OpenGL ES 2.0 / 3.0 C API 实现
// ============================================================================

// ---- State & Framebuffer ----
void gles_glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (width < 0 || height < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    ctx->viewport_x = x;
    ctx->viewport_y = y;
    ctx->viewport_w = width;
    ctx->viewport_h = height;
    GlSurface* surf = active_surface_for_fbo(ctx, ctx->bound_draw_fbo);
    ensure_surface_covers_viewport(ctx, surf);
}

void gles_glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (width < 0 || height < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    ctx->scissor_x = x;
    ctx->scissor_y = y;
    ctx->scissor_w = width;
    ctx->scissor_h = height;
    ctx->scissor_set = true;
}

void gles_glClearColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->clear_r = clamp_unit(red);
    ctx->clear_g = clamp_unit(green);
    ctx->clear_b = clamp_unit(blue);
    ctx->clear_a = clamp_unit(alpha);
}

void gles_glClearDepthf(GLclampf depth) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->clear_depth = clamp_unit(depth);
}

void gles_glDepthMask(GLboolean flag) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->depth_mask = (flag != 0u);
}

void gles_glClear(GLbitfield mask) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    GlSurface* surf = active_surface_for_fbo(ctx, ctx->bound_draw_fbo);
    if (!surf) return;
    ensure_surface_covers_viewport(ctx, surf);
    if (surf->width == 0u || surf->height == 0u) return;

    const int W = static_cast<int>(surf->width);
    const int H = static_cast<int>(surf->height);
    int minx = 0, miny = 0, maxx = W - 1, maxy = H - 1;
    if (ctx->scissor_test_enabled && ctx->scissor_set) {
        minx = std::max(0, ctx->scissor_x);
        miny = std::max(0, ctx->scissor_y);
        maxx = std::min(W - 1, ctx->scissor_x + ctx->scissor_w - 1);
        maxy = std::min(H - 1, ctx->scissor_y + ctx->scissor_h - 1);
        if (minx > maxx || miny > maxy) return;
    }

    if ((mask & kGlColorBufferBit) != 0u) {
        const uint8_t cr = float_to_u8(ctx->clear_r);
        const uint8_t cg = float_to_u8(ctx->clear_g);
        const uint8_t cb = float_to_u8(ctx->clear_b);
        const uint8_t ca = float_to_u8(ctx->clear_a);
        uint8_t* p = surf->rgba.data();
        if (minx == 0 && miny == 0 && maxx == W - 1 && maxy == H - 1) {
            const size_t n = surf->rgba.size();
            for (size_t i = 0u; i + 3u < n; i += 4u) {
                p[i + 0u] = cr;
                p[i + 1u] = cg;
                p[i + 2u] = cb;
                p[i + 3u] = ca;
            }
        } else {
            for (int py = miny; py <= maxy; ++py) {
                for (int px = minx; px <= maxx; ++px) {
                    const size_t idx = (static_cast<size_t>(py) * static_cast<size_t>(W) +
                                        static_cast<size_t>(px)) * 4u;
                    p[idx + 0u] = cr;
                    p[idx + 1u] = cg;
                    p[idx + 2u] = cb;
                    p[idx + 3u] = ca;
                }
            }
        }
    }

    if ((mask & kGlDepthBufferBit) != 0u && ctx->depth_mask) {
        if (surf->depth.size() != static_cast<size_t>(W) * static_cast<size_t>(H)) {
            surf->depth.assign(static_cast<size_t>(W) * static_cast<size_t>(H), ctx->clear_depth);
        } else if (minx == 0 && miny == 0 && maxx == W - 1 && maxy == H - 1) {
            std::fill(surf->depth.begin(), surf->depth.end(), ctx->clear_depth);
        } else {
            for (int py = miny; py <= maxy; ++py) {
                for (int px = minx; px <= maxx; ++px) {
                    surf->depth[static_cast<size_t>(py) * static_cast<size_t>(W) +
                                static_cast<size_t>(px)] = ctx->clear_depth;
                }
            }
        }
    }
    (void)kGlStencilBufferBit;
}

void gles_glEnable(GLenum cap) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->caps[cap] = true;
    if (cap == kGlBlend) ctx->blend_enabled = true;
    else if (cap == kGlDepthTest) ctx->depth_test_enabled = true;
    else if (cap == kGlScissorTest) ctx->scissor_test_enabled = true;
    else if (cap == kGlCullFace) ctx->cull_face_enabled = true;
}

void gles_glDisable(GLenum cap) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->caps[cap] = false;
    if (cap == kGlBlend) ctx->blend_enabled = false;
    else if (cap == kGlDepthTest) ctx->depth_test_enabled = false;
    else if (cap == kGlScissorTest) ctx->scissor_test_enabled = false;
    else if (cap == kGlCullFace) ctx->cull_face_enabled = false;
}

void gles_glBlendFunc(GLenum sfactor, GLenum dfactor) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    ctx->blend_src = sfactor;
    ctx->blend_dst = dfactor;
}

GLenum gles_glGetError() {
    auto* ctx = current_ctx();
    if (!ctx) return kGlNoError;
    const GLenum err = ctx->last_error;
    ctx->last_error = kGlNoError;
    return err;
}

const GLubyte* gles_glGetString(GLenum name) {
    switch (name) {
        case kGlVendor:
            return reinterpret_cast<const GLubyte*>("Berry iOS Wine");
        case kGlRenderer:
            return reinterpret_cast<const GLubyte*>("Berry GLES 3.0");
        case kGlVersion:
            return reinterpret_cast<const GLubyte*>("OpenGL ES 3.0 Berry");
        case kGlShadingLanguageVersion:
            return reinterpret_cast<const GLubyte*>("OpenGL ES GLSL ES 3.00 Berry");
        case kGlExtensions:
            return reinterpret_cast<const GLubyte*>("GL_OES_rgb8_rgba8");
        default:
            set_gl_error(current_ctx(), kGlInvalidEnum);
            return nullptr;
    }
}

void gles_glGetIntegerv(GLenum pname, GLint* data) {
    if (!data) return;
    auto* ctx = current_ctx();
    switch (pname) {
        case kGlMaxTextureSize:
            *data = static_cast<GLint>(kMaxSurfaceDim);
            break;
        case kGlMaxVertexAttribsEnum:
            *data = static_cast<GLint>(kMaxVertexAttribs);
            break;
        case kGlViewportEnum:
            if (ctx) {
                data[0] = ctx->viewport_x;
                data[1] = ctx->viewport_y;
                data[2] = ctx->viewport_w;
                data[3] = ctx->viewport_h;
            }
            break;
        case kGlFramebufferBinding:
            *data = ctx ? static_cast<GLint>(ctx->bound_draw_fbo) : 0;
            break;
        case kGlRenderbufferBinding:
            *data = ctx ? static_cast<GLint>(ctx->bound_rbo) : 0;
            break;
        case kGlCurrentProgram:
            *data = ctx ? static_cast<GLint>(ctx->current_program) : 0;
            break;
        case kGlArrayBufferBinding:
            *data = ctx ? static_cast<GLint>(ctx->bound_array_buffer) : 0;
            break;
        default:
            *data = 0;
            break;
    }
}

void gles_glPixelStorei(GLenum, GLint) {}
void gles_glFinish() {}
void gles_glFlush() {}

void gles_glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                       GLenum format, GLenum type, void* pixels) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (width < 0 || height < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!pixels || width == 0 || height == 0) return;

    GlSurface* surf = active_surface_for_fbo(ctx, ctx->bound_read_fbo);
    if (!surf || surf->rgba.empty()) return;

    const int W = static_cast<int>(surf->width);
    const int H = static_cast<int>(surf->height);
    auto* dst = static_cast<uint8_t*>(pixels);
    const uint8_t* src = surf->rgba.data();

    // RGBA8 快速路径
    if (format == kGlRgba && type == kGlUnsignedByte) {
        const size_t dst_row_bytes = static_cast<size_t>(width) * 4u;
        for (GLsizei row = 0; row < height; ++row) {
            const int sy = y + row;
            uint8_t* dst_row = dst + static_cast<size_t>(row) * dst_row_bytes;
            if (sy < 0 || sy >= H) {
                memset(dst_row, 0, dst_row_bytes);
                continue;
            }
            if (x >= 0 && x + width <= W) {
                const size_t src_off = (static_cast<size_t>(sy) * static_cast<size_t>(W) +
                                        static_cast<size_t>(x)) * 4u;
                memcpy(dst_row, src + src_off, dst_row_bytes);
            } else {
                for (GLsizei col = 0; col < width; ++col) {
                    const int sx = x + col;
                    uint8_t* out_px = dst_row + static_cast<size_t>(col) * 4u;
                    if (sx >= 0 && sx < W) {
                        const size_t src_off = (static_cast<size_t>(sy) * static_cast<size_t>(W) +
                                                static_cast<size_t>(sx)) * 4u;
                        memcpy(out_px, src + src_off, 4u);
                    } else {
                        memset(out_px, 0, 4u);
                    }
                }
            }
        }
        return;
    }

    // 其他常见格式回读（RGB / BGRA / ALPHA）
    const size_t comps = (format == kGlRgb) ? 3u : ((format == kGlAlpha) ? 1u : 4u);
    for (GLsizei row = 0; row < height; ++row) {
        const int sy = y + row;
        for (GLsizei col = 0; col < width; ++col) {
            const int sx = x + col;
            uint8_t rgba_px[4] = {0u, 0u, 0u, 0u};
            if (sx >= 0 && sx < W && sy >= 0 && sy < H) {
                const size_t src_off = (static_cast<size_t>(sy) * static_cast<size_t>(W) +
                                        static_cast<size_t>(sx)) * 4u;
                memcpy(rgba_px, src + src_off, 4u);
            }
            uint8_t* out_px = dst + (static_cast<size_t>(row) * static_cast<size_t>(width) +
                                     static_cast<size_t>(col)) * comps;
            if (format == kGlRgb) {
                out_px[0] = rgba_px[0];
                out_px[1] = rgba_px[1];
                out_px[2] = rgba_px[2];
            } else if (format == kGlBgraExt) {
                out_px[0] = rgba_px[2];
                out_px[1] = rgba_px[1];
                out_px[2] = rgba_px[0];
                out_px[3] = rgba_px[3];
            } else if (format == kGlAlpha) {
                out_px[0] = rgba_px[3];
            } else {
                memcpy(out_px, rgba_px, 4u);
            }
        }
    }
}

// ---- Buffers ----
void gles_glGenBuffers(GLsizei n, GLuint* buffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!buffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = ctx->next_buffer_id++;
        ctx->buffers[id] = GlBufferObj{};
        buffers[i] = id;
    }
}

void gles_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!buffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = buffers[i];
        if (id == 0u) continue;
        ctx->buffers.erase(id);
        if (ctx->bound_array_buffer == id) ctx->bound_array_buffer = 0u;
        if (ctx->bound_element_buffer == id) ctx->bound_element_buffer = 0u;
        for (uint32_t a = 0u; a < kMaxVertexAttribs; ++a) {
            if (ctx->attribs[a].vbo == id) ctx->attribs[a].vbo = 0u;
        }
    }
}

void gles_glBindBuffer(GLenum target, GLuint buffer) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (buffer != 0u && ctx->buffers.find(buffer) == ctx->buffers.end()) {
        ctx->buffers[buffer] = GlBufferObj{};
    }
    if (target == kGlArrayBuffer) {
        ctx->bound_array_buffer = buffer;
    } else if (target == kGlElementArrayBuffer) {
        ctx->bound_element_buffer = buffer;
    } else {
        set_gl_error(ctx, kGlInvalidEnum);
    }
}

GLuint bound_buffer_for_target(const EaglContextState* ctx, GLenum target, bool& valid_target) {
    valid_target = true;
    if (target == kGlArrayBuffer) return ctx->bound_array_buffer;
    if (target == kGlElementArrayBuffer) return ctx->bound_element_buffer;
    valid_target = false;
    return 0u;
}

void gles_glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (size < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    bool valid_target = false;
    const GLuint id = bound_buffer_for_target(ctx, target, valid_target);
    if (!valid_target) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    if (id == 0u) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto& buf = ctx->buffers[id];
    buf.usage = usage;
    buf.data.assign(static_cast<size_t>(size), 0u);
    if (data && size > 0) {
        memcpy(buf.data.data(), data, static_cast<size_t>(size));
    }
}

void gles_glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (offset < 0 || size < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    bool valid_target = false;
    const GLuint id = bound_buffer_for_target(ctx, target, valid_target);
    if (!valid_target) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    if (id == 0u) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto bit = ctx->buffers.find(id);
    if (bit == ctx->buffers.end()) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto& storage = bit->second.data;
    const size_t uoff = static_cast<size_t>(offset);
    const size_t usize = static_cast<size_t>(size);
    if (uoff > storage.size() || usize > storage.size() - uoff) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (data && usize > 0u) {
        memcpy(storage.data() + uoff, data, usize);
    }
}

// ---- Framebuffers & Renderbuffers ----
void gles_glGenFramebuffers(GLsizei n, GLuint* framebuffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!framebuffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = ctx->next_fbo_id++;
        GlFramebufferObj fb;
        fb.fallback_surface.init(kDefaultFbWidth, kDefaultFbHeight);
        ctx->framebuffers[id] = std::move(fb);
        framebuffers[i] = id;
    }
}

void gles_glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!framebuffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = framebuffers[i];
        if (id == 0u) continue;
        ctx->framebuffers.erase(id);
        if (ctx->bound_draw_fbo == id) ctx->bound_draw_fbo = 0u;
        if (ctx->bound_read_fbo == id) ctx->bound_read_fbo = 0u;
    }
}

void gles_glBindFramebuffer(GLenum target, GLuint framebuffer) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (framebuffer != 0u && ctx->framebuffers.find(framebuffer) == ctx->framebuffers.end()) {
        GlFramebufferObj fb;
        fb.fallback_surface.init(kDefaultFbWidth, kDefaultFbHeight);
        ctx->framebuffers[framebuffer] = std::move(fb);
    }
    if (target == kGlFramebuffer) {
        ctx->bound_draw_fbo = framebuffer;
        ctx->bound_read_fbo = framebuffer;
    } else if (target == kGlDrawFramebuffer) {
        ctx->bound_draw_fbo = framebuffer;
    } else if (target == kGlReadFramebuffer) {
        ctx->bound_read_fbo = framebuffer;
    } else {
        set_gl_error(ctx, kGlInvalidEnum);
    }
}

void gles_glGenRenderbuffers(GLsizei n, GLuint* renderbuffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!renderbuffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = ctx->next_rbo_id++;
        GlRenderbufferObj rb;
        rb.surface.init(kDefaultFbWidth, kDefaultFbHeight);
        ctx->renderbuffers[id] = std::move(rb);
        renderbuffers[i] = id;
    }
}

void gles_glDeleteRenderbuffers(GLsizei n, const GLuint* renderbuffers) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!renderbuffers || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = renderbuffers[i];
        if (id == 0u) continue;
        ctx->renderbuffers.erase(id);
        if (ctx->bound_rbo == id) ctx->bound_rbo = 0u;
    }
}

void gles_glBindRenderbuffer(GLenum target, GLuint renderbuffer) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (target != kGlRenderbuffer) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    if (renderbuffer != 0u && ctx->renderbuffers.find(renderbuffer) == ctx->renderbuffers.end()) {
        GlRenderbufferObj rb;
        rb.surface.init(kDefaultFbWidth, kDefaultFbHeight);
        ctx->renderbuffers[renderbuffer] = std::move(rb);
    }
    ctx->bound_rbo = renderbuffer;
}

void gles_glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (target != kGlRenderbuffer) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    if (width < 0 || height < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (ctx->bound_rbo == 0u) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto& rb = ctx->renderbuffers[ctx->bound_rbo];
    rb.internal_format = internalformat;
    rb.surface.init(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
}

void gles_glFramebufferRenderbuffer(GLenum target, GLenum attachment,
                                    GLenum renderbuffertarget, GLuint renderbuffer) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (target != kGlFramebuffer && target != kGlDrawFramebuffer && target != kGlReadFramebuffer) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    if (renderbuffer != 0u && renderbuffertarget != kGlRenderbuffer) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    const GLuint fbo_id = (target == kGlReadFramebuffer) ? ctx->bound_read_fbo : ctx->bound_draw_fbo;
    if (fbo_id == 0u) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto& fb = ctx->framebuffers[fbo_id];
    if (attachment == kGlColorAttachment0) fb.color_rb = renderbuffer;
    else if (attachment == kGlDepthAttachment) fb.depth_rb = renderbuffer;
    else if (attachment == kGlStencilAttachment) fb.stencil_rb = renderbuffer;
}

void gles_glFramebufferTexture2D(GLenum target, GLenum attachment,
                                 GLenum, GLuint texture, GLint) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    const GLuint fbo_id = (target == kGlReadFramebuffer) ? ctx->bound_read_fbo : ctx->bound_draw_fbo;
    if (fbo_id == 0u) {
        set_gl_error(ctx, kGlInvalidOperation);
        return;
    }
    auto& fb = ctx->framebuffers[fbo_id];
    if (attachment == kGlColorAttachment0) fb.color_tex = texture;
}

GLenum gles_glCheckFramebufferStatus(GLenum target) {
    auto* ctx = current_ctx();
    if (!ctx) return kGlFramebufferComplete;
    if (target != kGlFramebuffer && target != kGlDrawFramebuffer && target != kGlReadFramebuffer) {
        set_gl_error(ctx, kGlInvalidEnum);
        return 0u;
    }
    return kGlFramebufferComplete;
}

// ---- Textures ----
void gles_glGenTextures(GLsizei n, GLuint* textures) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!textures || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = ctx->next_tex_id++;
        GlTextureObj tex;
        tex.surface.width = 0u;
        tex.surface.height = 0u;
        ctx->textures[id] = std::move(tex);
        textures[i] = id;
    }
}

void gles_glDeleteTextures(GLsizei n, const GLuint* textures) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (n < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (!textures || n == 0) return;
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint id = textures[i];
        if (id == 0u) continue;
        ctx->textures.erase(id);
        for (uint32_t u = 0u; u < kMaxTextureUnits; ++u) {
            if (ctx->bound_textures_2d[u] == id) ctx->bound_textures_2d[u] = 0u;
        }
    }
}

void gles_glActiveTexture(GLenum texture) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (texture < kGlTexture0 || texture >= kGlTexture0 + kMaxTextureUnits) {
        set_gl_error(ctx, kGlInvalidEnum);
        return;
    }
    ctx->active_texture_unit = texture - kGlTexture0;
}

void gles_glBindTexture(GLenum target, GLuint texture) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (texture != 0u && ctx->textures.find(texture) == ctx->textures.end()) {
        GlTextureObj tex;
        tex.target = target;
        tex.surface.width = 0u;
        tex.surface.height = 0u;
        ctx->textures[texture] = std::move(tex);
    }
    if (ctx->active_texture_unit < kMaxTextureUnits) {
        ctx->bound_textures_2d[ctx->active_texture_unit] = texture;
    }
}

void upload_pixels_to_rgba(uint8_t* dst, uint32_t dst_w, uint32_t ox, uint32_t oy,
                           uint32_t rw, uint32_t rh, GLenum format, GLenum type,
                           const void* pixels) {
    if (!dst || !pixels || rw == 0u || rh == 0u) return;
    const auto* src = static_cast<const uint8_t*>(pixels);
    if (format == kGlRgba && type == kGlUnsignedByte) {
        for (uint32_t y = 0u; y < rh; ++y) {
            const size_t dst_off = (static_cast<size_t>(oy + y) * static_cast<size_t>(dst_w) +
                                    static_cast<size_t>(ox)) * 4u;
            const size_t src_off = static_cast<size_t>(y) * static_cast<size_t>(rw) * 4u;
            memcpy(dst + dst_off, src + src_off, static_cast<size_t>(rw) * 4u);
        }
        return;
    }
    for (uint32_t y = 0u; y < rh; ++y) {
        for (uint32_t x = 0u; x < rw; ++x) {
            const size_t dst_off = (static_cast<size_t>(oy + y) * static_cast<size_t>(dst_w) +
                                    static_cast<size_t>(ox + x)) * 4u;
            const size_t p_idx = static_cast<size_t>(y) * static_cast<size_t>(rw) + static_cast<size_t>(x);
            if (format == kGlRgb && type == kGlUnsignedByte) {
                dst[dst_off + 0u] = src[p_idx * 3u + 0u];
                dst[dst_off + 1u] = src[p_idx * 3u + 1u];
                dst[dst_off + 2u] = src[p_idx * 3u + 2u];
                dst[dst_off + 3u] = 255u;
            } else if (format == kGlBgraExt && type == kGlUnsignedByte) {
                dst[dst_off + 0u] = src[p_idx * 4u + 2u];
                dst[dst_off + 1u] = src[p_idx * 4u + 1u];
                dst[dst_off + 2u] = src[p_idx * 4u + 0u];
                dst[dst_off + 3u] = src[p_idx * 4u + 3u];
            } else if (format == kGlAlpha && type == kGlUnsignedByte) {
                dst[dst_off + 0u] = 0u;
                dst[dst_off + 1u] = 0u;
                dst[dst_off + 2u] = 0u;
                dst[dst_off + 3u] = src[p_idx];
            } else if (format == kGlLuminance && type == kGlUnsignedByte) {
                const uint8_t l = src[p_idx];
                dst[dst_off + 0u] = l;
                dst[dst_off + 1u] = l;
                dst[dst_off + 2u] = l;
                dst[dst_off + 3u] = 255u;
            } else if (format == kGlLuminanceAlpha && type == kGlUnsignedByte) {
                const uint8_t l = src[p_idx * 2u + 0u];
                dst[dst_off + 0u] = l;
                dst[dst_off + 1u] = l;
                dst[dst_off + 2u] = l;
                dst[dst_off + 3u] = src[p_idx * 2u + 1u];
            }
        }
    }
}

void gles_glTexImage2D(GLenum target, GLint level, GLint internalformat,
                       GLsizei width, GLsizei height, GLint border,
                       GLenum format, GLenum type, const void* pixels) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (width < 0 || height < 0 || border != 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    const GLuint tex_id = ctx->bound_textures_2d[ctx->active_texture_unit];
    if (tex_id == 0u || level != 0) return;

    auto& tex = ctx->textures[tex_id];
    tex.target = target;
    tex.internal_format = static_cast<GLenum>(internalformat);
    tex.surface.init(static_cast<uint32_t>(width), static_cast<uint32_t>(height));
    if (pixels && tex.surface.width > 0u && tex.surface.height > 0u) {
        upload_pixels_to_rgba(tex.surface.rgba.data(), tex.surface.width, 0u, 0u,
                              tex.surface.width, tex.surface.height, format, type, pixels);
    }
}

void gles_glTexSubImage2D(GLenum, GLint level, GLint xoffset, GLint yoffset,
                          GLsizei width, GLsizei height, GLenum format, GLenum type,
                          const void* pixels) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (xoffset < 0 || yoffset < 0 || width < 0 || height < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    const GLuint tex_id = ctx->bound_textures_2d[ctx->active_texture_unit];
    if (tex_id == 0u || level != 0 || !pixels) return;
    auto tit = ctx->textures.find(tex_id);
    if (tit == ctx->textures.end()) return;
    auto& surf = tit->second.surface;
    if (static_cast<uint32_t>(xoffset + width) > surf.width ||
        static_cast<uint32_t>(yoffset + height) > surf.height) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    upload_pixels_to_rgba(surf.rgba.data(), surf.width,
                          static_cast<uint32_t>(xoffset), static_cast<uint32_t>(yoffset),
                          static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                          format, type, pixels);
}

void gles_glTexParameteri(GLenum, GLenum pname, GLint param) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    const GLuint tex_id = ctx->bound_textures_2d[ctx->active_texture_unit];
    if (tex_id == 0u) return;
    ctx->textures[tex_id].params[pname] = param;
}

// ---- Shaders & Programs ----
GLuint gles_glCreateShader(GLenum type) {
    auto* ctx = current_ctx();
    if (!ctx) return 0u;
    if (type != kGlVertexShader && type != kGlFragmentShader) {
        set_gl_error(ctx, kGlInvalidEnum);
        return 0u;
    }
    const GLuint id = ctx->next_shader_id++;
    GlShaderObj sh;
    sh.type = type;
    ctx->shaders[id] = std::move(sh);
    return id;
}

void gles_glShaderSource(GLuint shader, GLsizei count,
                         const GLchar* const* string, const GLint* length) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (count < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    auto sit = ctx->shaders.find(shader);
    if (sit == ctx->shaders.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    sit->second.source.clear();
    if (!string) return;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        if (length && length[i] >= 0) {
            sit->second.source.append(string[i], static_cast<size_t>(length[i]));
        } else {
            sit->second.source.append(string[i]);
        }
    }
}

void gles_glCompileShader(GLuint shader) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    auto sit = ctx->shaders.find(shader);
    if (sit == ctx->shaders.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    sit->second.compiled = true;
}

void gles_glGetShaderiv(GLuint shader, GLenum pname, GLint* params) {
    auto* ctx = current_ctx();
    if (!ctx || !params) return;
    auto sit = ctx->shaders.find(shader);
    if (sit == ctx->shaders.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        *params = 0;
        return;
    }
    const auto& sh = sit->second;
    switch (pname) {
        case kGlCompileStatus:
            *params = 1;
            break;
        case kGlShaderType:
            *params = static_cast<GLint>(sh.type);
            break;
        case kGlDeleteStatus:
            *params = sh.deleted ? 1 : 0;
            break;
        case kGlInfoLogLength:
            *params = 0;
            break;
        case kGlShaderSourceLength:
            *params = static_cast<GLint>(sh.source.size() + 1u);
            break;
        default:
            set_gl_error(ctx, kGlInvalidEnum);
            *params = 0;
            break;
    }
}

void gles_glGetShaderInfoLog(GLuint, GLsizei bufsize, GLsizei* length, GLchar* infolog) {
    if (length) *length = 0;
    if (infolog && bufsize > 0) infolog[0] = '\0';
}

void gles_glDeleteShader(GLuint shader) {
    auto* ctx = current_ctx();
    if (!ctx || shader == 0u) return;
    ctx->shaders.erase(shader);
}

GLuint gles_glCreateProgram() {
    auto* ctx = current_ctx();
    if (!ctx) return 0u;
    const GLuint id = ctx->next_program_id++;
    ctx->programs[id] = GlProgramObj{};
    return id;
}

void gles_glAttachShader(GLuint program, GLuint shader) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end() || ctx->shaders.find(shader) == ctx->shaders.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    auto& attached = pit->second.attached_shaders;
    if (std::find(attached.begin(), attached.end(), shader) == attached.end()) {
        attached.push_back(shader);
    }
}

void gles_glLinkProgram(GLuint program) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    pit->second.linked = true;
}

void gles_glGetProgramiv(GLuint program, GLenum pname, GLint* params) {
    auto* ctx = current_ctx();
    if (!ctx || !params) return;
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        *params = 0;
        return;
    }
    const auto& prog = pit->second;
    switch (pname) {
        case kGlLinkStatus:
            *params = 1;
            break;
        case kGlValidateStatus:
            *params = 1;
            break;
        case kGlDeleteStatus:
            *params = prog.deleted ? 1 : 0;
            break;
        case kGlInfoLogLength:
            *params = 0;
            break;
        case kGlAttachedShaders:
            *params = static_cast<GLint>(prog.attached_shaders.size());
            break;
        case kGlActiveUniforms:
            *params = static_cast<GLint>(prog.uniform_locs.size());
            break;
        case kGlActiveAttributes:
            *params = static_cast<GLint>(prog.attrib_locs.size());
            break;
        default:
            set_gl_error(ctx, kGlInvalidEnum);
            *params = 0;
            break;
    }
}

void gles_glGetProgramInfoLog(GLuint, GLsizei bufsize, GLsizei* length, GLchar* infolog) {
    if (length) *length = 0;
    if (infolog && bufsize > 0) infolog[0] = '\0';
}

void gles_glUseProgram(GLuint program) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (program != 0u && ctx->programs.find(program) == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    ctx->current_program = program;
}

void gles_glDeleteProgram(GLuint program) {
    auto* ctx = current_ctx();
    if (!ctx || program == 0u) return;
    ctx->programs.erase(program);
    if (ctx->current_program == program) ctx->current_program = 0u;
}

void gles_glBindAttribLocation(GLuint program, GLuint attr_idx, const GLchar* name) {
    auto* ctx = current_ctx();
    if (!ctx || !name || !name[0]) return;
    if (attr_idx >= kMaxVertexAttribs) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    pit->second.attrib_locs[name] = static_cast<GLint>(attr_idx);
}

GLint gles_glGetUniformLocation(GLuint program, const GLchar* name) {
    auto* ctx = current_ctx();
    if (!ctx || !name || !name[0]) return -1;
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return -1;
    }
    auto& prog = pit->second;
    auto uit = prog.uniform_locs.find(name);
    if (uit != prog.uniform_locs.end()) return uit->second;
    const GLint loc = prog.next_uniform_loc++;
    prog.uniform_locs[name] = loc;
    prog.uniform_names[loc] = name;
    return loc;
}

GLint gles_glGetAttribLocation(GLuint program, const GLchar* name) {
    auto* ctx = current_ctx();
    if (!ctx || !name || !name[0]) return -1;
    auto pit = ctx->programs.find(program);
    if (pit == ctx->programs.end()) {
        set_gl_error(ctx, kGlInvalidValue);
        return -1;
    }
    auto& prog = pit->second;
    auto ait = prog.attrib_locs.find(name);
    if (ait != prog.attrib_locs.end()) return ait->second;
    const GLint loc = (prog.next_attrib_loc < static_cast<GLint>(kMaxVertexAttribs))
                          ? prog.next_attrib_loc++
                          : 0;
    prog.attrib_locs[name] = loc;
    return loc;
}

void gles_glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    auto* ctx = current_ctx();
    if (!ctx || location < 0) return;
    const GlVec4 val{{v0, v1, v2, v3}};
    ctx->fallback_has_color = true;
    ctx->fallback_color = val;

    if (ctx->current_program != 0u) {
        auto pit = ctx->programs.find(ctx->current_program);
        if (pit != ctx->programs.end()) {
            auto& prog = pit->second;
            prog.vec4_uniforms[location] = val;
            bool is_color_name = false;
            auto nit = prog.uniform_names.find(location);
            if (nit != prog.uniform_names.end()) {
                is_color_name = contains_color_hint(nit->second);
            }
            if (is_color_name || !prog.has_named_color_uniform) {
                prog.active_color = val;
                prog.has_color_uniform = true;
                if (is_color_name) prog.has_named_color_uniform = true;
            }
        }
    }
}

void gles_glUniform4fv(GLint location, GLsizei count, const GLfloat* value) {
    if (!value || count <= 0 || location < 0) return;
    gles_glUniform4f(location, value[0], value[1], value[2], value[3]);
}

void gles_glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2) {
    gles_glUniform4f(location, v0, v1, v2, 1.0f);
}

void gles_glUniform2f(GLint, GLfloat, GLfloat) {}
void gles_glUniform1f(GLint, GLfloat) {}
void gles_glUniformMatrix4fv(GLint, GLsizei, GLboolean, const GLfloat*) {}

void gles_glUniform1i(GLint location, GLint v0) {
    auto* ctx = current_ctx();
    if (!ctx || location < 0) return;
    if (ctx->current_program != 0u) {
        auto pit = ctx->programs.find(ctx->current_program);
        if (pit != ctx->programs.end()) {
            pit->second.int_uniforms[location] = v0;
        }
    }
}

// ---- Drawing ----
void gles_glEnableVertexAttribArray(GLuint attr_idx) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (attr_idx >= kMaxVertexAttribs) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    ctx->attribs[attr_idx].enabled = true;
}

void gles_glDisableVertexAttribArray(GLuint attr_idx) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (attr_idx >= kMaxVertexAttribs) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    ctx->attribs[attr_idx].enabled = false;
}

void gles_glVertexAttribPointer(GLuint attr_idx, GLint size, GLenum type,
                                GLboolean normalized, GLsizei stride, const void* pointer) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (attr_idx >= kMaxVertexAttribs || size < 1 || size > 4 || stride < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    auto& a = ctx->attribs[attr_idx];
    a.size = size;
    a.type = type;
    a.normalized = normalized;
    a.stride = stride;
    a.pointer = pointer;
    a.vbo = ctx->bound_array_buffer;
}

void gles_glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (first < 0 || count < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (count < 3) return;

    GlSurface* surf = active_surface_for_fbo(ctx, ctx->bound_draw_fbo);
    if (!surf) return;
    ensure_surface_covers_viewport(ctx, surf);

    const GlVertexAttrib* pos_attr = find_position_attrib(ctx);
    if (!pos_attr) return;

    float color[4]{};
    get_active_draw_color(ctx, color);

    const uint32_t ufirst = static_cast<uint32_t>(first);
    const uint32_t ucount = static_cast<uint32_t>(count);

    if (mode == kGlTriangles) {
        for (uint32_t i = 0u; i + 2u < ucount; i += 3u) {
            NdcVertex v0, v1, v2;
            if (fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 0u, v0) &&
                fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 1u, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 2u, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    } else if (mode == kGlTriangleStrip) {
        for (uint32_t i = 0u; i + 2u < ucount; ++i) {
            NdcVertex v0, v1, v2;
            if (fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 0u, v0) &&
                fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 1u, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 2u, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    } else if (mode == kGlTriangleFan) {
        NdcVertex v0;
        if (!fetch_ndc_vertex(ctx, *pos_attr, ufirst, v0)) return;
        for (uint32_t i = 1u; i + 1u < ucount; ++i) {
            NdcVertex v1, v2;
            if (fetch_ndc_vertex(ctx, *pos_attr, ufirst + i, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, ufirst + i + 1u, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    }
    (void)kGlPoints;
    (void)kGlLines;
    (void)kGlLineLoop;
    (void)kGlLineStrip;
    (void)kGlOutOfMemory;
}

bool read_element_index(const EaglContextState* ctx, GLenum type,
                        const void* indices, uint32_t elem_i, uint32_t& out_idx) {
    const size_t idx_bytes = (type == kGlUnsignedByte) ? 1u
                             : ((type == kGlUnsignedShort) ? 2u : 4u);
    const uint8_t* ptr = nullptr;
    if (ctx->bound_element_buffer != 0u) {
        auto bit = ctx->buffers.find(ctx->bound_element_buffer);
        if (bit == ctx->buffers.end()) return false;
        const auto& storage = bit->second.data;
        const size_t off = reinterpret_cast<uintptr_t>(indices) + static_cast<size_t>(elem_i) * idx_bytes;
        if (off > storage.size() || idx_bytes > storage.size() - off) return false;
        ptr = storage.data() + off;
    } else {
        if (!indices) return false;
        ptr = static_cast<const uint8_t*>(indices) + static_cast<size_t>(elem_i) * idx_bytes;
    }
    if (type == kGlUnsignedByte) {
        out_idx = *ptr;
        return true;
    }
    if (type == kGlUnsignedShort) {
        uint16_t v = 0u;
        memcpy(&v, ptr, sizeof(uint16_t));
        out_idx = v;
        return true;
    }
    if (type == kGlUnsignedInt) {
        uint32_t v = 0u;
        memcpy(&v, ptr, sizeof(uint32_t));
        out_idx = v;
        return true;
    }
    return false;
}

void gles_glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices) {
    auto* ctx = current_ctx();
    if (!ctx) return;
    if (count < 0) {
        set_gl_error(ctx, kGlInvalidValue);
        return;
    }
    if (count < 3) return;

    GlSurface* surf = active_surface_for_fbo(ctx, ctx->bound_draw_fbo);
    if (!surf) return;
    ensure_surface_covers_viewport(ctx, surf);

    const GlVertexAttrib* pos_attr = find_position_attrib(ctx);
    if (!pos_attr) return;

    float color[4]{};
    get_active_draw_color(ctx, color);

    const uint32_t ucount = static_cast<uint32_t>(count);
    if (mode == kGlTriangles) {
        for (uint32_t i = 0u; i + 2u < ucount; i += 3u) {
            uint32_t i0 = 0u, i1 = 0u, i2 = 0u;
            NdcVertex v0, v1, v2;
            if (read_element_index(ctx, type, indices, i + 0u, i0) &&
                read_element_index(ctx, type, indices, i + 1u, i1) &&
                read_element_index(ctx, type, indices, i + 2u, i2) &&
                fetch_ndc_vertex(ctx, *pos_attr, i0, v0) &&
                fetch_ndc_vertex(ctx, *pos_attr, i1, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, i2, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    } else if (mode == kGlTriangleStrip) {
        for (uint32_t i = 0u; i + 2u < ucount; ++i) {
            uint32_t i0 = 0u, i1 = 0u, i2 = 0u;
            NdcVertex v0, v1, v2;
            if (read_element_index(ctx, type, indices, i + 0u, i0) &&
                read_element_index(ctx, type, indices, i + 1u, i1) &&
                read_element_index(ctx, type, indices, i + 2u, i2) &&
                fetch_ndc_vertex(ctx, *pos_attr, i0, v0) &&
                fetch_ndc_vertex(ctx, *pos_attr, i1, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, i2, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    } else if (mode == kGlTriangleFan) {
        uint32_t i0 = 0u;
        NdcVertex v0;
        if (!read_element_index(ctx, type, indices, 0u, i0) ||
            !fetch_ndc_vertex(ctx, *pos_attr, i0, v0)) {
            return;
        }
        for (uint32_t i = 1u; i + 1u < ucount; ++i) {
            uint32_t i1 = 0u, i2 = 0u;
            NdcVertex v1, v2;
            if (read_element_index(ctx, type, indices, i, i1) &&
                read_element_index(ctx, type, indices, i + 1u, i2) &&
                fetch_ndc_vertex(ctx, *pos_attr, i1, v1) &&
                fetch_ndc_vertex(ctx, *pos_attr, i2, v2)) {
                rasterize_triangle(ctx, surf, v0, v1, v2, color);
            }
        }
    }
}

} // namespace

void register_eagl_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_eagl_context_cls = objc_register_builtin_class("EAGLContext", nsObj);
    objc_add_class_method(g_eagl_context_cls, "setCurrentContext:",
                          reinterpret_cast<void*>(imp_EAGLContext_setCurrentContext));
    objc_add_class_method(g_eagl_context_cls, "currentContext",
                          reinterpret_cast<void*>(imp_EAGLContext_currentContext));

    objc_add_instance_method(g_eagl_context_cls, "init",
                             reinterpret_cast<void*>(imp_EAGLContext_init));
    objc_add_instance_method(g_eagl_context_cls, "initWithAPI:",
                             reinterpret_cast<void*>(imp_EAGLContext_initWithAPI));
    objc_add_instance_method(g_eagl_context_cls, "initWithAPI:sharegroup:",
                             reinterpret_cast<void*>(imp_EAGLContext_initWithAPISharegroup));
    objc_add_instance_method(g_eagl_context_cls, "API",
                             reinterpret_cast<void*>(imp_EAGLContext_API));
    objc_add_instance_method(g_eagl_context_cls, "presentRenderbuffer:",
                             reinterpret_cast<void*>(imp_EAGLContext_presentRenderbuffer));
    objc_add_instance_method(g_eagl_context_cls, "renderbufferStorage:fromDrawable:",
                             reinterpret_cast<void*>(imp_EAGLContext_renderbufferStorageFromDrawable));
    objc_add_instance_method(g_eagl_context_cls, "sharegroup",
                             reinterpret_cast<void*>(imp_EAGLContext_sharegroup));
}

} // namespace bir

extern "C" void* bir_resolve_gles_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    struct SymEntry {
        const char* name;
        void* fn;
    };
    static const SymEntry kTable[] = {
        // State & Framebuffer
        {"glViewport",                  reinterpret_cast<void*>(bir::gles_glViewport)},
        {"glScissor",                   reinterpret_cast<void*>(bir::gles_glScissor)},
        {"glClearColor",                reinterpret_cast<void*>(bir::gles_glClearColor)},
        {"glClearDepthf",               reinterpret_cast<void*>(bir::gles_glClearDepthf)},
        {"glDepthMask",                 reinterpret_cast<void*>(bir::gles_glDepthMask)},
        {"glClear",                     reinterpret_cast<void*>(bir::gles_glClear)},
        {"glEnable",                    reinterpret_cast<void*>(bir::gles_glEnable)},
        {"glDisable",                   reinterpret_cast<void*>(bir::gles_glDisable)},
        {"glBlendFunc",                 reinterpret_cast<void*>(bir::gles_glBlendFunc)},
        {"glGetError",                  reinterpret_cast<void*>(bir::gles_glGetError)},
        {"glGetString",                 reinterpret_cast<void*>(bir::gles_glGetString)},
        {"glGetIntegerv",               reinterpret_cast<void*>(bir::gles_glGetIntegerv)},
        {"glPixelStorei",               reinterpret_cast<void*>(bir::gles_glPixelStorei)},
        {"glFinish",                    reinterpret_cast<void*>(bir::gles_glFinish)},
        {"glFlush",                     reinterpret_cast<void*>(bir::gles_glFlush)},
        {"glReadPixels",                reinterpret_cast<void*>(bir::gles_glReadPixels)},
        // Buffers
        {"glGenBuffers",                reinterpret_cast<void*>(bir::gles_glGenBuffers)},
        {"glDeleteBuffers",             reinterpret_cast<void*>(bir::gles_glDeleteBuffers)},
        {"glBindBuffer",                reinterpret_cast<void*>(bir::gles_glBindBuffer)},
        {"glBufferData",                reinterpret_cast<void*>(bir::gles_glBufferData)},
        {"glBufferSubData",             reinterpret_cast<void*>(bir::gles_glBufferSubData)},
        // Framebuffers / Renderbuffers
        {"glGenFramebuffers",           reinterpret_cast<void*>(bir::gles_glGenFramebuffers)},
        {"glDeleteFramebuffers",        reinterpret_cast<void*>(bir::gles_glDeleteFramebuffers)},
        {"glBindFramebuffer",           reinterpret_cast<void*>(bir::gles_glBindFramebuffer)},
        {"glGenRenderbuffers",          reinterpret_cast<void*>(bir::gles_glGenRenderbuffers)},
        {"glDeleteRenderbuffers",       reinterpret_cast<void*>(bir::gles_glDeleteRenderbuffers)},
        {"glBindRenderbuffer",          reinterpret_cast<void*>(bir::gles_glBindRenderbuffer)},
        {"glRenderbufferStorage",       reinterpret_cast<void*>(bir::gles_glRenderbufferStorage)},
        {"glFramebufferRenderbuffer",   reinterpret_cast<void*>(bir::gles_glFramebufferRenderbuffer)},
        {"glFramebufferTexture2D",      reinterpret_cast<void*>(bir::gles_glFramebufferTexture2D)},
        {"glCheckFramebufferStatus",    reinterpret_cast<void*>(bir::gles_glCheckFramebufferStatus)},
        // Textures
        {"glGenTextures",               reinterpret_cast<void*>(bir::gles_glGenTextures)},
        {"glDeleteTextures",            reinterpret_cast<void*>(bir::gles_glDeleteTextures)},
        {"glBindTexture",               reinterpret_cast<void*>(bir::gles_glBindTexture)},
        {"glTexImage2D",                reinterpret_cast<void*>(bir::gles_glTexImage2D)},
        {"glTexSubImage2D",             reinterpret_cast<void*>(bir::gles_glTexSubImage2D)},
        {"glTexParameteri",             reinterpret_cast<void*>(bir::gles_glTexParameteri)},
        {"glActiveTexture",             reinterpret_cast<void*>(bir::gles_glActiveTexture)},
        // Shaders & Programs
        {"glCreateShader",              reinterpret_cast<void*>(bir::gles_glCreateShader)},
        {"glShaderSource",              reinterpret_cast<void*>(bir::gles_glShaderSource)},
        {"glCompileShader",             reinterpret_cast<void*>(bir::gles_glCompileShader)},
        {"glGetShaderiv",               reinterpret_cast<void*>(bir::gles_glGetShaderiv)},
        {"glGetShaderInfoLog",          reinterpret_cast<void*>(bir::gles_glGetShaderInfoLog)},
        {"glDeleteShader",              reinterpret_cast<void*>(bir::gles_glDeleteShader)},
        {"glCreateProgram",             reinterpret_cast<void*>(bir::gles_glCreateProgram)},
        {"glAttachShader",              reinterpret_cast<void*>(bir::gles_glAttachShader)},
        {"glLinkProgram",               reinterpret_cast<void*>(bir::gles_glLinkProgram)},
        {"glGetProgramiv",              reinterpret_cast<void*>(bir::gles_glGetProgramiv)},
        {"glGetProgramInfoLog",         reinterpret_cast<void*>(bir::gles_glGetProgramInfoLog)},
        {"glUseProgram",                reinterpret_cast<void*>(bir::gles_glUseProgram)},
        {"glDeleteProgram",             reinterpret_cast<void*>(bir::gles_glDeleteProgram)},
        {"glBindAttribLocation",        reinterpret_cast<void*>(bir::gles_glBindAttribLocation)},
        {"glGetUniformLocation",        reinterpret_cast<void*>(bir::gles_glGetUniformLocation)},
        {"glGetAttribLocation",         reinterpret_cast<void*>(bir::gles_glGetAttribLocation)},
        {"glUniform4f",                 reinterpret_cast<void*>(bir::gles_glUniform4f)},
        {"glUniform4fv",                reinterpret_cast<void*>(bir::gles_glUniform4fv)},
        {"glUniform3f",                 reinterpret_cast<void*>(bir::gles_glUniform3f)},
        {"glUniform2f",                 reinterpret_cast<void*>(bir::gles_glUniform2f)},
        {"glUniform1f",                 reinterpret_cast<void*>(bir::gles_glUniform1f)},
        {"glUniform1i",                 reinterpret_cast<void*>(bir::gles_glUniform1i)},
        {"glUniformMatrix4fv",          reinterpret_cast<void*>(bir::gles_glUniformMatrix4fv)},
        // Drawing
        {"glEnableVertexAttribArray",   reinterpret_cast<void*>(bir::gles_glEnableVertexAttribArray)},
        {"glDisableVertexAttribArray",  reinterpret_cast<void*>(bir::gles_glDisableVertexAttribArray)},
        {"glVertexAttribPointer",       reinterpret_cast<void*>(bir::gles_glVertexAttribPointer)},
        {"glDrawArrays",                reinterpret_cast<void*>(bir::gles_glDrawArrays)},
        {"glDrawElements",              reinterpret_cast<void*>(bir::gles_glDrawElements)},
    };

    for (const auto& entry : kTable) {
        if (strcmp(s, entry.name) == 0) return entry.fn;
    }
    return nullptr;
}
