// CoreGraphics + QuartzCore 2D 光栅化器：
// 支持 Porter-Duff SrcOver Alpha 混合、圆角矩形裁剪、内建 5x7 矢量/点阵字体渲染与标准 CGContext C API。
#include "bir/objc.h"
#include "bir/asm_sym.h"
#include "bir/diag.h"

#include <math.h>
#include <stdint.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <unordered_map>
#include <string>

namespace bir {

struct BirCGContext {
    uint8_t* data = nullptr;
    bool owns_data = false;
    int width = 0, height = 0;
    uint32_t stride = 0;
    uint32_t fill_rgba = 0xFFFFFFFFu;
    struct State { float tx = 0.f, ty = 0.f, sx = 1.f, sy = 1.f; uint32_t fill = 0xFFFFFFFFu; };
    State cur{};
    std::vector<State> stack;
};

namespace {

inline uint32_t blend_src_over(uint32_t dst, uint32_t src) {
    uint32_t sa = (src >> 24) & 0xffu;
    if (sa == 255u) return src;
    if (sa == 0u) return dst;
    uint32_t inv = 255u - sa;
    uint32_t r = (((src & 0xffu) * sa) + ((dst & 0xffu) * inv)) / 255u;
    uint32_t g = ((((src >> 8) & 0xffu) * sa) + (((dst >> 8) & 0xffu) * inv)) / 255u;
    uint32_t b = ((((src >> 16) & 0xffu) * sa) + (((dst >> 16) & 0xffu) * inv)) / 255u;
    uint32_t a = sa + ((((dst >> 24) & 0xffu) * inv) / 255u);
    return (r & 0xffu) | ((g & 0xffu) << 8) | ((b & 0xffu) << 16) | ((a & 0xffu) << 24);
}

void fill_rounded_rect(
    uint8_t* px, uint32_t stride, int W, int H, int x0, int y0, int rw, int rh, float radius, uint32_t rgba) {
    if (!px || rw <= 0 || rh <= 0) return;
    float r = radius;
    if (r < 0.f) r = 0.f;
    float max_r = (float)(rw < rh ? rw : rh) * 0.5f;
    if (r > max_r) r = max_r;

    int cx0 = x0 < 0 ? 0 : x0;
    int cy0 = y0 < 0 ? 0 : y0;
    int cx1 = (x0 + rw > W) ? W : (x0 + rw);
    int cy1 = (y0 + rh > H) ? H : (y0 + rh);

    for (int y = cy0; y < cy1; y++) {
        auto* row = reinterpret_cast<uint32_t*>(px + (size_t)y * stride);
        float ly = (float)(y - y0) + 0.5f;
        for (int x = cx0; x < cx1; x++) {
            if (r > 0.5f) {
                float lx = (float)(x - x0) + 0.5f;
                float dx = 0.f, dy = 0.f;
                if (lx < r) dx = r - lx;
                else if (lx > rw - r) dx = lx - (rw - r);
                if (ly < r) dy = r - ly;
                else if (ly > rh - r) dy = ly - (rh - r);
                if (dx * dx + dy * dy > r * r) continue;
            }
            row[x] = blend_src_over(row[x], rgba);
        }
    }
}

// 内建精简 5x7 ASCII 点阵字体（确保 UILabel / UIButton 无需外部 TTF 即可清晰渲染文字）
const uint8_t* glyph_5x7(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    static const uint8_t kBlank[7] = {0,0,0,0,0,0,0};
    static const uint8_t kDot[7]   = {0,0,0,0,0,12,12};
    static const uint8_t kDash[7]  = {0,0,0,31,0,0,0};
    static const uint8_t kDigits[10][7] = {
        {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,6,8,16,31},{30,1,1,14,1,1,30},
        {2,6,10,18,31,2,2},{31,16,30,1,1,17,14},{14,16,30,17,17,17,14},{31,1,2,4,8,8,8},
        {14,17,17,14,17,17,14},{14,17,17,15,1,2,12}
    };
    static const uint8_t kLetters[26][7] = {
        {14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{14,17,16,16,16,17,14},{28,18,17,17,17,18,28},
        {31,16,16,30,16,16,31},{31,16,16,30,16,16,16},{14,17,16,23,17,17,15},{17,17,17,31,17,17,17},
        {14,4,4,4,4,4,14},{7,2,2,2,18,18,12},{17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
        {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},{14,17,17,17,17,17,14},{30,17,17,30,16,16,16},
        {14,17,17,17,21,18,13},{30,17,17,30,20,18,17},{15,16,16,14,1,1,30},{31,4,4,4,4,4,4},
        {17,17,17,17,17,17,14},{17,17,17,17,17,10,4},{17,17,17,21,21,27,17},{17,17,10,4,10,17,17},
        {17,17,10,4,4,4,4},{31,1,2,4,8,16,31}
    };
    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    if (c >= 'A' && c <= 'Z') return kLetters[c - 'A'];
    if (c == '.') return kDot;
    if (c == '-') return kDash;
    return kBlank;
}

void draw_bitmap_text(
    uint8_t* px, uint32_t stride, int W, int H, int x, int y, const std::string& text, int scale, uint32_t rgba) {
    if (!px || text.empty() || scale < 1) return;
    int cx = x;
    for (char ch : text) {
        const uint8_t* g = glyph_5x7(ch);
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if ((g[row] & (1u << (4 - col))) == 0) continue;
                fill_rounded_rect(px, stride, W, H, cx + col * scale, y + row * scale, scale, scale, 0.f, rgba);
            }
        }
        cx += 6 * scale;
    }
}

void* cg_ColorSpaceCreateDeviceRGB() { return reinterpret_cast<void*>(0xC601); }
void  cg_ColorSpaceRelease(void*) {}

void* cg_BitmapContextCreate(void* data, size_t w, size_t h, size_t, size_t bytesPerRow, void*, uint32_t) {
    auto* ctx = new BirCGContext();
    ctx->width = (int)w;
    ctx->height = (int)h;
    ctx->stride = bytesPerRow ? (uint32_t)bytesPerRow : (uint32_t)(w * 4u);
    if (data) {
        ctx->data = static_cast<uint8_t*>(data);
        ctx->owns_data = false;
    } else {
        ctx->data = static_cast<uint8_t*>(calloc(1, (size_t)ctx->stride * h));
        ctx->owns_data = true;
    }
    return ctx;
}

void cg_ContextRelease(void* c) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    if (ctx->owns_data) free(ctx->data);
    delete ctx;
}

void cg_SetRGBFillColor(void* c, double r, double g, double b, double a) {
    if (!c) return;
    auto ch = [](double f) -> uint32_t {
        int v = (int)(f * 255.0 + 0.5);
        return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    auto* ctx = static_cast<BirCGContext*>(c);
    ctx->cur.fill = ch(r) | (ch(g) << 8) | (ch(b) << 16) | (ch(a) << 24);
    ctx->fill_rgba = ctx->cur.fill;
}

void cg_FillRect(void* c, double x, double y, double w, double h) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    int rx = (int)(x * ctx->cur.sx + ctx->cur.tx);
    int ry = (int)(y * ctx->cur.sy + ctx->cur.ty);
    int rw = (int)(w * ctx->cur.sx);
    int rh = (int)(h * ctx->cur.sy);
    fill_rounded_rect(ctx->data, ctx->stride, ctx->width, ctx->height, rx, ry, rw, rh, 0.f, ctx->cur.fill);
}

void cg_FillEllipseInRect(void* c, double x, double y, double w, double h) {
    if (!c || w <= 0 || h <= 0) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    double cx = (x + w * 0.5) * ctx->cur.sx + ctx->cur.tx;
    double cy = (y + h * 0.5) * ctx->cur.sy + ctx->cur.ty;
    double rx = (w * 0.5) * ctx->cur.sx;
    double ry = (h * 0.5) * ctx->cur.sy;
    int y0 = (int)floor(cy - ry), y1 = (int)ceil(cy + ry);
    int x0 = (int)floor(cx - rx), x1 = (int)ceil(cx + rx);
    if (y0 < 0) y0 = 0; if (y1 > ctx->height) y1 = ctx->height;
    if (x0 < 0) x0 = 0; if (x1 > ctx->width) x1 = ctx->width;
    for (int py = y0; py < y1; py++) {
        auto* row = reinterpret_cast<uint32_t*>(ctx->data + (size_t)py * ctx->stride);
        double dy = ((py + 0.5) - cy) / ry;
        for (int px = x0; px < x1; px++) {
            double dx = ((px + 0.5) - cx) / rx;
            if (dx * dx + dy * dy <= 1.0) row[px] = blend_src_over(row[px], ctx->cur.fill);
        }
    }
}

void cg_SaveGState(void* c) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    ctx->stack.push_back(ctx->cur);
}

void cg_RestoreGState(void* c) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    if (!ctx->stack.empty()) { ctx->cur = ctx->stack.back(); ctx->stack.pop_back(); }
}

void cg_TranslateCTM(void* c, double tx, double ty) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    ctx->cur.tx += (float)tx;
    ctx->cur.ty += (float)ty;
}

void cg_ScaleCTM(void* c, double sx, double sy) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    ctx->cur.sx *= (float)sx;
    ctx->cur.sy *= (float)sy;
}

} // namespace

extern "C" void bir_cg_ContextGetCTM_impl(void* c, void* out) {
    double m[6] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0};
    if (c && out) {
        auto* ctx = static_cast<bir::BirCGContext*>(c);
        m[0] = ctx->cur.sx;
        m[1] = 0.0;
        m[2] = 0.0;
        m[3] = ctx->cur.sy;
        m[4] = ctx->cur.tx;
        m[5] = ctx->cur.ty;
    }
    if (out) memcpy(out, m, sizeof(m));
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void bir_cg_ContextGetCTM_entry() {
    __asm__ volatile("mov x1, x8\n\t"
                     "b " BIR_ASM_SYM("bir_cg_ContextGetCTM_impl") "\n\t");
}
#else
extern "C" void bir_cg_ContextGetCTM_entry(void* c, void* out) {
    bir_cg_ContextGetCTM_impl(c, out);
}
#endif

bool cg_context_get_surface(void* ctx,
                            uint8_t*& data,
                            int& w,
                            int& h,
                            uint32_t& stride,
                            uint32_t& fill_rgba) {
    if (!ctx) return false;
    auto* c = static_cast<BirCGContext*>(ctx);
    if (!c->data || c->width <= 0 || c->height <= 0) return false;
    data = c->data;
    w = c->width;
    h = c->height;
    stride = c->stride;
    fill_rgba = c->cur.fill;
    return true;
}

namespace {
struct MetalLayerState {
    double contents_scale = 3.0;
    double drawable_w = 1080.0, drawable_h = 2400.0;
    void* device = nullptr;
    bool presents_with_transaction = false;
    bool framebuffer_only = true;
    std::vector<void*> sublayers;
};
std::unordered_map<const void*, MetalLayerState> g_metal_layers;
void imp_ML_setDrawableSize(void* self, const char*, double w, double h) {
    if (self) { auto& st = g_metal_layers[self]; st.drawable_w = w; st.drawable_h = h; }
}
struct CGSizeHFA2 { double w, h; };
CGSizeHFA2 imp_ML_drawableSize(void* self, const char*) {
    auto it = g_metal_layers.find(self);
    if (it == g_metal_layers.end()) return {1080.0, 2400.0};
    return {it->second.drawable_w, it->second.drawable_h};
}
void imp_ML_setContentsScale(void* self, const char*, double scale) {
    if (self) g_metal_layers[self].contents_scale = scale;
}
double imp_ML_contentsScale(void* self, const char*) {
    auto it = g_metal_layers.find(self);
    return it == g_metal_layers.end() ? 3.0 : it->second.contents_scale;
}
void imp_ML_setDevice(void* self, const char*, void* dev) {
    if (self) g_metal_layers[self].device = dev;
}
void* imp_ML_device(void* self, const char*) {
    auto it = g_metal_layers.find(self);
    return it == g_metal_layers.end() ? nullptr : it->second.device;
}
void imp_ML_setBool(void* self, const char* sel, int v) {
    if (!self) return;
    auto& st = g_metal_layers[self];
    if (std::string(sel).find("PresentsWithTransaction") != std::string::npos) st.presents_with_transaction = v != 0;
    else st.framebuffer_only = v != 0;
}
int imp_ML_getBool(void* self, const char* sel) {
    auto it = g_metal_layers.find(self);
    if (it == g_metal_layers.end()) return 0;
    if (std::string(sel).find("PresentsWithTransaction") != std::string::npos)
        return it->second.presents_with_transaction ? 1 : 0;
    return it->second.framebuffer_only ? 1 : 0;
}
void imp_ML_noop(void*, const char*) {}
void imp_ML_noopInt(void*, const char*, int) {}
void imp_ML_noopDouble(void*, const char*, double) {}
void* imp_ML_nextDrawable(void*, const char*) { return nullptr; }
void imp_ML_addSublayer(void* self, const char*, void* layer) {
    if (self && layer) g_metal_layers[self].sublayers.push_back(layer);
}
void* imp_ML_sublayers(void* self, const char*) {
    auto it = g_metal_layers.find(self);
    if (it == g_metal_layers.end()) return nullptr;
    return nullptr;
}
} // namespace

void register_coregraphics_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* layer = objc_register_builtin_class("CALayer", nsObj);
    objc_add_instance_method(layer, "setDrawableSize:", reinterpret_cast<void*>(imp_ML_setDrawableSize));
    objc_add_instance_method(layer, "drawableSize", reinterpret_cast<void*>(imp_ML_drawableSize));
    objc_add_instance_method(layer, "setContentsScale:", reinterpret_cast<void*>(imp_ML_setContentsScale));
    objc_add_instance_method(layer, "contentsScale", reinterpret_cast<void*>(imp_ML_contentsScale));
    objc_add_instance_method(layer, "setDevice:", reinterpret_cast<void*>(imp_ML_setDevice));
    objc_add_instance_method(layer, "device", reinterpret_cast<void*>(imp_ML_device));
    objc_add_instance_method(layer, "setPresentsWithTransaction:", reinterpret_cast<void*>(imp_ML_setBool));
    objc_add_instance_method(layer, "presentsWithTransaction", reinterpret_cast<void*>(imp_ML_getBool));
    objc_add_instance_method(layer, "setFramebufferOnly:", reinterpret_cast<void*>(imp_ML_setBool));
    objc_add_instance_method(layer, "framebufferOnly", reinterpret_cast<void*>(imp_ML_getBool));
    objc_add_instance_method(layer, "nextDrawable", reinterpret_cast<void*>(imp_ML_nextDrawable));
    objc_add_instance_method(layer, "addSublayer:", reinterpret_cast<void*>(imp_ML_addSublayer));
    objc_add_instance_method(layer, "sublayers", reinterpret_cast<void*>(imp_ML_sublayers));
    objc_add_instance_method(layer, "setContents:", reinterpret_cast<void*>(imp_ML_noop));
    objc_add_instance_method(layer, "contents", reinterpret_cast<void*>(imp_ML_nextDrawable));
    objc_add_instance_method(layer, "setBackgroundColor:", reinterpret_cast<void*>(imp_ML_noop));
    objc_add_instance_method(layer, "backgroundColor", reinterpret_cast<void*>(imp_ML_nextDrawable));
    objc_add_instance_method(layer, "setOpaque:", reinterpret_cast<void*>(imp_ML_noopInt));
    objc_add_instance_method(layer, "isOpaque", reinterpret_cast<void*>(imp_ML_getBool));
    objc_add_instance_method(layer, "setMasksToBounds:", reinterpret_cast<void*>(imp_ML_noopInt));
    objc_add_instance_method(layer, "masksToBounds", reinterpret_cast<void*>(imp_ML_getBool));
    objc_add_instance_method(layer, "setCornerRadius:", reinterpret_cast<void*>(imp_ML_noopDouble));
    objc_add_instance_method(layer, "cornerRadius", reinterpret_cast<void*>(imp_ML_contentsScale));
    objc_add_instance_method(layer, "setNeedsDisplay", reinterpret_cast<void*>(imp_ML_noop));
    objc_add_instance_method(layer, "display", reinterpret_cast<void*>(imp_ML_noop));
    objc_add_instance_method(layer, "setAllowsNextDrawableTimeout:", reinterpret_cast<void*>(imp_ML_noopInt));
    objc_add_instance_method(layer, "setMaximumDrawableCount:", reinterpret_cast<void*>(imp_ML_noopDouble));
    auto* metal_layer = objc_register_builtin_class("CAMetalLayer", layer);
    (void)metal_layer;
}

void cg_paint_view_tree(uint8_t* px, uint32_t stride, int W, int H, const BirViewObj* v, int ox, int oy) {
    if (!v || !px) return;
    {
        const uintptr_t* vv = reinterpret_cast<const uintptr_t*>(&v->subviews);
        const uintptr_t rb = vv[0], re = vv[1], rc = vv[2];
        bool ok = (rb == 0u && re == 0u && rc == 0u);
        if (!ok) {
            ok = rb >= 0x10000u && (rb & 7u) == 0u && re >= rb &&
                 ((re - rb) & 7u) == 0u && re - rb <= 8192u * sizeof(void*) &&
                 rc >= re && ((rc - re) & 7u) == 0u;
        }
        if (!ok) {
            bir_diag_log(BIR_DIAG_WARN, "cg", "paint-bad-vec v=%p vec=%p/%p/%p ra=%p",
                         v, (void*)rb, (void*)re, (void*)rc,
                         __builtin_return_address(0));
            return;
        }
    }
    int x0 = ox + (int)v->frame.x;
    int y0 = oy + (int)v->frame.y;
    int vw = (int)v->frame.w, vh = (int)v->frame.h;
    fill_rounded_rect(px, stride, W, H, x0, y0, vw, vh, v->corner_radius, v->bg_rgba);
    if (v->image && v->image->width > 0 && v->image->height > 0 && !v->image->rgba.empty() && vw > 0 && vh > 0) {
        int cx0 = x0 < 0 ? 0 : x0, cy0 = y0 < 0 ? 0 : y0;
        int cx1 = (x0 + vw > W) ? W : (x0 + vw), cy1 = (y0 + vh > H) ? H : (y0 + vh);
        for (int y = cy0; y < cy1; y++) {
            int sy = ((y - y0) * v->image->height) / vh;
            auto* row = reinterpret_cast<uint32_t*>(px + (size_t)y * stride);
            const uint8_t* srow = v->image->rgba.data() + (size_t)sy * (size_t)v->image->width * 4u;
            for (int x = cx0; x < cx1; x++) {
                int sx = ((x - x0) * v->image->width) / vw;
                const uint8_t* sp = srow + (size_t)sx * 4u;
                uint32_t rgba = (uint32_t)sp[0] | ((uint32_t)sp[1] << 8) | ((uint32_t)sp[2] << 16) | ((uint32_t)sp[3] << 24);
                row[x] = blend_src_over(row[x], rgba);
            }
        }
    }
    if (!v->text.empty()) {
        int sc = (v->frame.h >= 48) ? 3 : 2;
        int ty = y0 + ((int)v->frame.h - 7 * sc) / 2;
        draw_bitmap_text(px, stride, W, H, x0 + 12, ty < y0 ? y0 : ty, v->text, sc, v->text_rgba);
    }
    {
        const uintptr_t* vv = reinterpret_cast<const uintptr_t*>(&v->subviews);
        const uintptr_t rb = vv[0], re = vv[1];
        const size_t n = rb ? static_cast<size_t>((re - rb) / sizeof(void*)) : 0u;
        for (size_t ci = 0; ci < n; ++ci) {
            const auto* child = reinterpret_cast<BirViewObj* const*>(rb)[ci];
            const uintptr_t cb = reinterpret_cast<uintptr_t>(child);
            if (cb < 0x10000u || (cb & 7u) != 0u) {
                bir_diag_log(BIR_DIAG_WARN, "cg", "paint-bad-child parent=%p child=%p n=%zu",
                             v, child, n);
                continue;
            }
            cg_paint_view_tree(px, stride, W, H, child, x0, y0);
        }
    }
}

} // namespace bir

namespace {
alignas(16) double g_cg_point_zero[2] = {0.0, 0.0};
alignas(16) double g_cg_size_zero[2] = {0.0, 0.0};
alignas(16) double g_cg_rect_zero[4] = {0.0, 0.0, 0.0, 0.0};
alignas(16) double g_cg_rect_null[4] = {
    __builtin_huge_val(), __builtin_huge_val(), 0.0, 0.0};
} // namespace


namespace bir {
namespace cgmore {

struct BirTransform { double a = 1.0, b = 0.0, c = 0.0, d = 1.0, tx = 0.0, ty = 0.0; };

struct BirCGColorValue { ObjcObject hdr; double comps[4]; int ncomp; };
struct BirCGPathValue { int magic; double x, y, w, h; bool empty; double sx, sy; };
struct BirCGDataProviderValue { std::vector<uint8_t> data; };
struct BirCGPDFPageValue { int page; };

static BirCGColorValue* new_color(double r, double g, double b, double a, int ncomp) {
    auto* c = new BirCGColorValue();
    c->hdr.kind = 2;
    ObjcClass* cls = static_cast<ObjcClass*>(objc_get_class("UIColor"));
    if (cls) c->hdr.isa = cls;
    c->comps[0] = r; c->comps[1] = g; c->comps[2] = b; c->comps[3] = a;
    c->ncomp = ncomp;
    return c;
}

static BirCGColorValue* make_color_obj(double r, double g, double b, double a) {
    return new_color(r, g, b, a, 4);
}

static void color_rgba(const void* color, double& r, double& g, double& b, double& a) {
    r = 0.0; g = 0.0; b = 0.0; a = 1.0;
    if (!color) return;
    auto* c = static_cast<const BirColorObj*>(color);
    r = static_cast<double>(c->r);
    g = static_cast<double>(c->g);
    b = static_cast<double>(c->b);
    a = static_cast<double>(c->a);
}

static void* color_create(void* space, const double* comps) {
    if (!comps) return new_color(0, 0, 0, 1, 4);
    if (space == reinterpret_cast<void*>(0xC602)) {
        const double gray = comps[0];
        return new_color(gray, gray, gray, comps[1], 2);
    }
    return new_color(comps[0], comps[1], comps[2], comps[3], 4);
}
static void* color_create_generic_rgb(double r, double g, double b, double a) {
    return new_color(r, g, b, a, 4);
}
static void* color_create_copy_with_alpha(void* color, double alpha) {
    double r, g, b, a; color_rgba(color, r, g, b, a);
    return new_color(r, g, b, alpha, 4);
}
static void* color_create_matching(void* color, void*) {
    double r, g, b, a; color_rgba(color, r, g, b, a);
    return new_color(r, g, b, a, 4);
}
static const double* color_get_components(const void* color) {
    static thread_local double comps[4];
    double r, g, b, a; color_rgba(color, r, g, b, a);
    comps[0] = r; comps[1] = g; comps[2] = b; comps[3] = a;
    return comps;
}
static size_t color_get_ncomponents(const void* color) {
    return color ? 4u : 0u;
}
static double color_get_alpha(const void* color) {
    double r, g, b, a; color_rgba(color, r, g, b, a);
    return a;
}
static bool color_equal(const void* a, const void* b) {
    double ar, ag, ab, aa, br, bg, bb, ba;
    color_rgba(a, ar, ag, ab, aa);
    color_rgba(b, br, bg, bb, ba);
    return fabs(ar - br) < 1e-6 && fabs(ag - bg) < 1e-6 &&
           fabs(ab - bb) < 1e-6 && fabs(aa - ba) < 1e-6;
}
static unsigned long color_get_type_id() { return 0x4347434fu; }
static void* color_retain(void* c) { return c; }
static void color_release(void*) {}

static void* color_space_create_gray() { return reinterpret_cast<void*>(0xC602); }
static void* color_space_create_with_name(void*) { return reinterpret_cast<void*>(0xC603); }
static size_t color_space_get_ncomponents(void* sp) {
    return sp == reinterpret_cast<void*>(0xC602) ? 1u : 4u;
}
static void* color_space_retain(void* sp) { return sp; }

static void context_set_fill_color(void* c, void* color) {
    if (!c) return;
    auto* ctx = static_cast<BirCGContext*>(c);
    double r, g, b, a; color_rgba(color, r, g, b, a);
    auto ch = [](double f) -> uint32_t {
        if (f < 0.0) f = 0.0; if (f > 1.0) f = 1.0;
        return static_cast<uint32_t>(f * 255.0 + 0.5);
    };
    ctx->cur.fill = ch(r) | (ch(g) << 8) | (ch(b) << 16) | (ch(a) << 24);
    ctx->fill_rgba = ctx->cur.fill;
}
static void context_set_stroke_color(void*, void*) {}
static void context_set_alpha(void*, double) {}
static void context_set_blend_mode(void*, int) {}
static void context_set_line_cap(void*, int) {}
static void context_set_line_join(void*, int) {}
static void context_set_line_width(void*, double) {}
static void context_set_miter_limit(void*, double) {}
static void context_set_line_dash(void* c, double phase, const double* lengths, size_t count) {
    (void)c; (void)phase; (void)lengths; (void)count;
}
static void context_set_shadow(void*, double, double, double) {}
static void context_set_shadow_with_color(void*, double, double, double, void*) {}
static void context_set_should_antialias(void*, bool) {}
static void context_set_allows_antialiasing(void*, bool) {}
static void context_set_allows_font_smoothing(void*, bool) {}
static void context_set_allows_font_subpixel_positioning(void*, bool) {}
static void context_set_allows_font_subpixel_quantization(void*, bool) {}
static void context_set_should_smooth_fonts(void*, bool) {}
static void context_set_should_subpixel_position_fonts(void*, bool) {}
static void context_set_should_subpixel_quantize_fonts(void*, bool) {}
static void context_set_interpolation_quality(void*, int) {}
static void context_set_text_drawing_mode(void*, int) {}
static void context_set_text_matrix(void*, BirTransform) {}
static BirTransform context_get_text_matrix(void*) { return BirTransform{}; }
static void context_concat_ctm(void*, BirTransform) {}
static void context_rotate_ctm(void*, double) {}
static void context_begin_path(void*) {}
static void context_move_to(void*, double, double) {}
static void context_add_line_to(void*, double, double) {}
static void context_add_curve(void*, double, double, double, double, double, double) {}
static void context_add_rect(void*, BirRect) {}
static void context_add_ellipse(void*, BirRect) {}
static void context_add_arc(void*, double, double, double, double, double, bool) {}
static void context_add_arc_to_point(void*, double, double, double, double, double) {}
static void context_close_path(void*) {}
static void context_add_path(void*, void*) {}
static void context_clip(void*) {}
static void context_clip_to_mask(void*, BirRect, void*) {}
static void context_clip_to_rect(void*, BirRect) {}
static void context_reset_clip(void*) {}
static void context_replace_stroked_path(void*) {}
static void* context_copy_path(void*) { return nullptr; }
static BirRect context_get_clip_bounding_box(void* c) {
    BirRect r{0, 0, 0, 0};
    if (c) {
        auto* ctx = static_cast<BirCGContext*>(c);
        r = BirRect{0, 0, static_cast<double>(ctx->width), static_cast<double>(ctx->height)};
    }
    return r;
}
static void context_clear_rect(void*, BirRect) {}
static void context_fill_path(void*) {}
static void context_eofill_path(void*) {}
static void context_stroke_path(void*) {}
static void context_draw_path(void*, int) {}
static void context_fill_rect(void* c, BirRect r) {
    if (c) cg_FillRect(c, r.x, r.y, r.w, r.h);
}
static void context_stroke_rect(void*, BirRect) {}
static void context_stroke_ellipse(void*, BirRect) {}
static void context_stroke_line_segments(void*, const void*, size_t) {}
static void context_draw_image(void*, BirRect, void*) {}
static void context_draw_linear_gradient(void*, void*, double, double, double, double, uint32_t) {}
static void context_draw_radial_gradient(void*, void*, BirTransform, double, double, double, double, uint32_t) {}
static void context_draw_pdf_page(void*, BirRect, void*) {}
static void context_end_page(void*) {}
static void* context_create_bitmap_with_data(void* data, size_t w, size_t h, size_t bpc,
                                             size_t bpr, void* space, uint32_t info,
                                             void (*)(void*, const void*, size_t, void*), void*) {
    return cg_BitmapContextCreate(data, w, h, bpc, bpr, space, info);
}
static size_t bitmap_get_width(void* c) { return c ? static_cast<size_t>(static_cast<BirCGContext*>(c)->width) : 0u; }
static size_t bitmap_get_height(void* c) { return c ? static_cast<size_t>(static_cast<BirCGContext*>(c)->height) : 0u; }
static void* bitmap_get_data(void* c) { return c ? static_cast<BirCGContext*>(c)->data : nullptr; }
static size_t bitmap_get_bytes_per_row(void* c) { return c ? static_cast<BirCGContext*>(c)->stride : 0u; }
static void* bitmap_get_color_space(void*) { return reinterpret_cast<void*>(0xC601); }
static size_t bitmap_get_bits_per_component(void*) { return 8u; }
static size_t bitmap_get_bits_per_pixel(void*) { return 32u; }
static uint32_t bitmap_get_bitmap_info(void*) { return 0x4001u; }

static void provider_release(void*) {}
static void* provider_create_with_data(const void* data, size_t size, void (*)(void*, const void*, size_t), void*) {
    auto* p = new BirCGDataProviderValue();
    if (data && size) p->data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
    return p;
}
static void* provider_create_with_cfdata(void* data) {
    auto* p = new BirCGDataProviderValue();
    (void)data;
    return p;
}
static void* provider_copy_data(void*) { return nullptr; }

static void* image_create(size_t w, size_t h, size_t, size_t, size_t, void*, uint32_t, void*, const void*, bool, int) {
    auto* img = new BirImageObj();
    img->hdr.isa = static_cast<ObjcClass*>(objc_get_class("UIImage"));
    img->hdr.refcount = 1;
    img->hdr.kind = 0;
    img->width = static_cast<int>(w);
    img->height = static_cast<int>(h);
    img->rgba.assign(static_cast<size_t>(img->width) * static_cast<size_t>(img->height) * 4u, 0u);
    return img;
}
static void* image_mask_create(size_t w, size_t h, size_t, size_t, size_t, void*, const void*, bool) {
    return image_create(w, h, 8, 8, w, nullptr, 0, nullptr, nullptr, false, 0);
}
static void* image_create_with_jpeg_provider(void*, size_t, size_t, size_t, size_t, void*, const void*, bool, int) {
    return nullptr;
}
static void* image_create_with_mask(void* image, void*) { return image; }
static void* image_get_data_provider(void*) { return nullptr; }
static int image_get_rendering_intent(void*) { return 0; }
static unsigned long image_get_type_id() { return 0x4347494du; }

static void* pdf_document_create(void*) { return new int(1); }
static void* pdf_document_get_page(void* doc, size_t page) {
    if (!doc) return nullptr;
    auto* p = new BirCGPDFPageValue();
    p->page = static_cast<int>(page);
    return p;
}
static BirRect pdf_page_get_box_rect(void*, int) { return BirRect{0, 0, 612, 792}; }
static BirTransform pdf_page_get_drawing_transform(void*, BirRect, int, BirTransform) { return BirTransform{}; }

static void* path_new(bool empty, BirRect r) {
    auto* p = new BirCGPathValue();
    p->magic = 0x50415448;
    p->x = r.x; p->y = r.y; p->w = r.w; p->h = r.h;
    p->empty = empty; p->sx = 1; p->sy = 1;
    return p;
}
static void* path_create_mutable() { return path_new(true, BirRect{0,0,0,0}); }
static void* path_create_with_rect(BirRect r) { return path_new(false, r); }
static void* path_create_with_rounded_rect(BirRect r, double, double, const BirTransform*) { return path_new(false, r); }
static void* path_create_with_ellipse(BirRect r) { return path_new(false, r); }
static void* path_create_mutable_copy(void* p) {
    if (!p) return path_create_mutable();
    auto* src = static_cast<BirCGPathValue*>(p);
    auto* dst = new BirCGPathValue(*src);
    return dst;
}
static void* path_create_transformed(void* p, const BirTransform* t) {
    auto* dst = static_cast<BirCGPathValue*>(path_create_mutable_copy(p));
    if (dst && t) { dst->sx *= t->a; dst->sy *= t->d; }
    return dst;
}
static void* path_create_stroked(void* p, double, int, int, double) { return path_create_mutable_copy(p); }
static void path_release(void* p) { /* leak intentionally: appended paths may be reused */ (void)p; }
static bool path_is_empty(void* p) { return !p || static_cast<BirCGPathValue*>(p)->empty; }
static void path_move_to(void* p, double x, double y) {
    if (!p) return; auto* q = static_cast<BirCGPathValue*>(p); q->empty = false; q->x = x; q->y = y;
}
static void path_add_line_to(void* p, double x, double y) {
    if (!p) return; auto* q = static_cast<BirCGPathValue*>(p); if (q->empty) { q->x = x; q->y = y; q->empty = false; }
}
static void path_add_arc(void* p, double, double, double, double, double, bool) { if (p) static_cast<BirCGPathValue*>(p)->empty = false; }
static void path_close_subpath(void*) {}
static void path_apply(void*, void*, void*) {}
static void path_apply_block(void*, void*) {}
static BirRect path_get_bounding_box(void* p) {
    if (!p) return BirRect{0,0,0,0};
    auto* q = static_cast<BirCGPathValue*>(p);
    return BirRect{q->x, q->y, q->w, q->h};
}


struct BirCATransform3D { double m[16]; };
static BirCATransform3D cat3d_identity() {
    BirCATransform3D t{};
    t.m[0] = t.m[5] = t.m[10] = t.m[15] = 1.0;
    return t;
}
static BirCATransform3D cat3d_make_translation(double tx, double ty, double tz) {
    BirCATransform3D t = cat3d_identity(); t.m[12] = tx; t.m[13] = ty; t.m[14] = tz; return t;
}
static BirCATransform3D cat3d_make_scale(double sx, double sy, double sz) {
    BirCATransform3D t{}; t.m[0] = sx; t.m[5] = sy; t.m[10] = sz; t.m[15] = 1.0; return t;
}
static BirCATransform3D cat3d_make_rotation(double angle, double x, double y, double z) {
    double len = sqrt(x*x + y*y + z*z);
    if (len < 1e-9) return cat3d_identity();
    x /= len; y /= len; z /= len;
    const double c = cos(angle), s = sin(angle), omc = 1.0 - c;
    BirCATransform3D t = cat3d_identity();
    t.m[0] = c + x*x*omc;       t.m[1] = x*y*omc + z*s; t.m[2] = x*z*omc - y*s;
    t.m[4] = y*x*omc - z*s;     t.m[5] = c + y*y*omc;   t.m[6] = y*z*omc + x*s;
    t.m[8] = z*x*omc + y*s;     t.m[9] = z*y*omc - x*s; t.m[10] = c + z*z*omc;
    return t;
}
static BirCATransform3D cat3d_from_affine(BirTransform a) {
    BirCATransform3D t = cat3d_identity();
    t.m[0] = a.a; t.m[1] = a.b; t.m[4] = a.c; t.m[5] = a.d;
    t.m[12] = a.tx; t.m[13] = a.ty;
    return t;
}
static BirTransform cat3d_to_affine(BirCATransform3D t) {
    BirTransform a;
    a.a = t.m[0]; a.b = t.m[1]; a.c = t.m[4]; a.d = t.m[5]; a.tx = t.m[12]; a.ty = t.m[13];
    return a;
}
static BirCATransform3D cat3d_concat(BirCATransform3D a, BirCATransform3D b) {
    BirCATransform3D r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double v = 0.0;
            for (int k = 0; k < 4; ++k) v += a.m[i*4 + k] * b.m[k*4 + j];
            r.m[i*4 + j] = v;
        }
    return r;
}
static BirCATransform3D cat3d_invert(BirCATransform3D t) { return t; }
static bool cat3d_is_identity(BirCATransform3D t) {
    for (int i = 0; i < 16; ++i) {
        const double expect = (i % 5 == 0) ? 1.0 : 0.0;
        if (fabs(t.m[i] - expect) > 1e-6) return false;
    }
    return true;
}
static bool cat3d_equal(BirCATransform3D a, BirCATransform3D b) {
    for (int i = 0; i < 16; ++i) if (fabs(a.m[i] - b.m[i]) > 1e-6) return false;
    return true;
}
static BirCATransform3D cat3d_translate(BirCATransform3D t, double x, double y, double z) {
    return cat3d_concat(t, cat3d_make_translation(x, y, z));
}
static BirCATransform3D cat3d_scale(BirCATransform3D t, double x, double y, double z) {
    return cat3d_concat(t, cat3d_make_scale(x, y, z));
}
static BirCATransform3D cat3d_rotate(BirCATransform3D t, double angle, double x, double y, double z) {
    return cat3d_concat(t, cat3d_make_rotation(angle, x, y, z));
}
struct BirCAFrameRateRange { float minimum = 0, maximum = 0, preferred = 0; };
static BirCAFrameRateRange g_ca_frame_rate_default{0, 0, 0};
static BirCAFrameRateRange ca_frame_rate_make(float mn, float mx, float pref) {
    BirCAFrameRateRange r; r.minimum = mn; r.maximum = mx; r.preferred = pref; return r;
}
static double ca_current_media_time() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}
static BirCATransform3D g_cat3d_identity = cat3d_identity();

} // namespace cgmore
} // namespace bir

extern "C" void* bir_resolve_cg_symbol(const char* s) {
    if (strcmp(s, "CGPointZero") == 0) return &g_cg_point_zero;
    if (strcmp(s, "CGSizeZero") == 0) return &g_cg_size_zero;
    if (strcmp(s, "CGRectZero") == 0) return &g_cg_rect_zero;
    if (strcmp(s, "CGRectNull") == 0) return &g_cg_rect_null;
    if (strcmp(s, "CGColorSpaceCreateDeviceRGB") == 0) return reinterpret_cast<void*>(bir::cg_ColorSpaceCreateDeviceRGB);
    if (strcmp(s, "CGColorSpaceRelease") == 0) return reinterpret_cast<void*>(bir::cg_ColorSpaceRelease);
    if (strcmp(s, "CGBitmapContextCreate") == 0) return reinterpret_cast<void*>(bir::cg_BitmapContextCreate);
    if (strcmp(s, "CGContextRelease") == 0) return reinterpret_cast<void*>(bir::cg_ContextRelease);
    if (strcmp(s, "CGContextSetRGBFillColor") == 0) return reinterpret_cast<void*>(bir::cg_SetRGBFillColor);
    if (strcmp(s, "CGContextFillRect") == 0) return reinterpret_cast<void*>(bir::cg_FillRect);
    if (strcmp(s, "CGContextFillEllipseInRect") == 0) return reinterpret_cast<void*>(bir::cg_FillEllipseInRect);
    if (strcmp(s, "CGContextSaveGState") == 0) return reinterpret_cast<void*>(bir::cg_SaveGState);
    if (strcmp(s, "CGContextRestoreGState") == 0) return reinterpret_cast<void*>(bir::cg_RestoreGState);
    if (strcmp(s, "CGContextTranslateCTM") == 0) return reinterpret_cast<void*>(bir::cg_TranslateCTM);
    if (strcmp(s, "CGContextScaleCTM") == 0) return reinterpret_cast<void*>(bir::cg_ScaleCTM);
    if (strcmp(s, "CGContextGetCTM") == 0) return reinterpret_cast<void*>(bir::bir_cg_ContextGetCTM_entry);

    if (strcmp(s, "CGColorSpaceCreateDeviceGray") == 0) return reinterpret_cast<void*>(bir::cgmore::color_space_create_gray);
    if (strcmp(s, "CGColorSpaceCreateWithName") == 0) return reinterpret_cast<void*>(bir::cgmore::color_space_create_with_name);
    if (strcmp(s, "CGColorSpaceGetNumberOfComponents") == 0) return reinterpret_cast<void*>(bir::cgmore::color_space_get_ncomponents);
    if (strcmp(s, "CGColorSpaceRetain") == 0) return reinterpret_cast<void*>(bir::cgmore::color_space_retain);
    if (strcmp(s, "CGColorCreate") == 0) return reinterpret_cast<void*>(bir::cgmore::color_create);
    if (strcmp(s, "CGColorCreateGenericRGB") == 0) return reinterpret_cast<void*>(bir::cgmore::color_create_generic_rgb);
    if (strcmp(s, "CGColorCreateCopyWithAlpha") == 0) return reinterpret_cast<void*>(bir::cgmore::color_create_copy_with_alpha);
    if (strcmp(s, "CGColorCreateCopyByMatchingToColorSpace") == 0) return reinterpret_cast<void*>(bir::cgmore::color_create_matching);
    if (strcmp(s, "CGColorGetComponents") == 0) return reinterpret_cast<void*>(bir::cgmore::color_get_components);
    if (strcmp(s, "CGColorGetNumberOfComponents") == 0) return reinterpret_cast<void*>(bir::cgmore::color_get_ncomponents);
    if (strcmp(s, "CGColorGetAlpha") == 0) return reinterpret_cast<void*>(bir::cgmore::color_get_alpha);
    if (strcmp(s, "CGColorEqualToColor") == 0) return reinterpret_cast<void*>(bir::cgmore::color_equal);
    if (strcmp(s, "CGColorGetTypeID") == 0) return reinterpret_cast<void*>(bir::cgmore::color_get_type_id);
    if (strcmp(s, "CGColorRetain") == 0) return reinterpret_cast<void*>(bir::cgmore::color_retain);
    if (strcmp(s, "CGColorRelease") == 0) return reinterpret_cast<void*>(bir::cgmore::color_release);
    if (strcmp(s, "CGContextSetFillColorWithColor") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_fill_color);
    if (strcmp(s, "CGContextSetAlpha") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_alpha);
    if (strcmp(s, "CGContextSetBlendMode") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_blend_mode);
    if (strcmp(s, "CGContextSetLineCap") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_line_cap);
    if (strcmp(s, "CGContextSetLineJoin") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_line_join);
    if (strcmp(s, "CGContextSetLineWidth") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_line_width);
    if (strcmp(s, "CGContextSetMiterLimit") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_miter_limit);
    if (strcmp(s, "CGContextSetLineDash") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_line_dash);
    if (strcmp(s, "CGContextSetShadow") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_shadow);
    if (strcmp(s, "CGContextSetShadowWithColor") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_shadow_with_color);
    if (strcmp(s, "CGContextSetShouldAntialias") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_should_antialias);
    if (strcmp(s, "CGContextSetAllowsAntialiasing") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_allows_antialiasing);
    if (strcmp(s, "CGContextSetAllowsFontSmoothing") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_allows_font_smoothing);
    if (strcmp(s, "CGContextSetAllowsFontSubpixelPositioning") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_allows_font_subpixel_positioning);
    if (strcmp(s, "CGContextSetAllowsFontSubpixelQuantization") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_allows_font_subpixel_quantization);
    if (strcmp(s, "CGContextSetShouldSmoothFonts") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_should_smooth_fonts);
    if (strcmp(s, "CGContextSetShouldSubpixelPositionFonts") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_should_subpixel_position_fonts);
    if (strcmp(s, "CGContextSetShouldSubpixelQuantizeFonts") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_should_subpixel_quantize_fonts);
    if (strcmp(s, "CGContextSetInterpolationQuality") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_interpolation_quality);
    if (strcmp(s, "CGContextSetTextDrawingMode") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_text_drawing_mode);
    if (strcmp(s, "CGContextSetTextMatrix") == 0) return reinterpret_cast<void*>(bir::cgmore::context_set_text_matrix);
    if (strcmp(s, "CGContextGetTextMatrix") == 0) return reinterpret_cast<void*>(bir::cgmore::context_get_text_matrix);
    if (strcmp(s, "CGContextConcatCTM") == 0) return reinterpret_cast<void*>(bir::cgmore::context_concat_ctm);
    if (strcmp(s, "CGContextRotateCTM") == 0) return reinterpret_cast<void*>(bir::cgmore::context_rotate_ctm);
    if (strcmp(s, "CGContextAddLineToPoint") == 0) return reinterpret_cast<void*>(bir::cgmore::context_add_line_to);
    if (strcmp(s, "CGContextAddCurveToPoint") == 0) return reinterpret_cast<void*>(bir::cgmore::context_add_curve);
    if (strcmp(s, "CGContextAddEllipseInRect") == 0) return reinterpret_cast<void*>(bir::cgmore::context_add_ellipse);
    if (strcmp(s, "CGContextAddArc") == 0) return reinterpret_cast<void*>(bir::cgmore::context_add_arc);
    if (strcmp(s, "CGContextAddArcToPoint") == 0) return reinterpret_cast<void*>(bir::cgmore::context_add_arc_to_point);
    if (strcmp(s, "CGContextClip") == 0) return reinterpret_cast<void*>(bir::cgmore::context_clip);
    if (strcmp(s, "CGContextClipToMask") == 0) return reinterpret_cast<void*>(bir::cgmore::context_clip_to_mask);
    if (strcmp(s, "CGContextClipToRect") == 0) return reinterpret_cast<void*>(bir::cgmore::context_clip_to_rect);
    if (strcmp(s, "CGContextResetClip") == 0) return reinterpret_cast<void*>(bir::cgmore::context_reset_clip);
    if (strcmp(s, "CGContextReplacePathWithStrokedPath") == 0) return reinterpret_cast<void*>(bir::cgmore::context_replace_stroked_path);
    if (strcmp(s, "CGContextCopyPath") == 0) return reinterpret_cast<void*>(bir::cgmore::context_copy_path);
    if (strcmp(s, "CGContextGetClipBoundingBox") == 0) return reinterpret_cast<void*>(bir::cgmore::context_get_clip_bounding_box);
    if (strcmp(s, "CGContextClearRect") == 0) return reinterpret_cast<void*>(bir::cgmore::context_clear_rect);
    if (strcmp(s, "CGContextEOFillPath") == 0) return reinterpret_cast<void*>(bir::cgmore::context_eofill_path);
    if (strcmp(s, "CGContextDrawPath") == 0) return reinterpret_cast<void*>(bir::cgmore::context_draw_path);
    if (strcmp(s, "CGContextStrokeRect") == 0) return reinterpret_cast<void*>(bir::cgmore::context_stroke_rect);
    if (strcmp(s, "CGContextStrokeEllipseInRect") == 0) return reinterpret_cast<void*>(bir::cgmore::context_stroke_ellipse);
    if (strcmp(s, "CGContextStrokeLineSegments") == 0) return reinterpret_cast<void*>(bir::cgmore::context_stroke_line_segments);
    if (strcmp(s, "CGContextDrawImage") == 0) return reinterpret_cast<void*>(bir::cgmore::context_draw_image);
    if (strcmp(s, "CGContextDrawRadialGradient") == 0) return reinterpret_cast<void*>(bir::cgmore::context_draw_radial_gradient);
    if (strcmp(s, "CGContextDrawPDFPage") == 0) return reinterpret_cast<void*>(bir::cgmore::context_draw_pdf_page);
    if (strcmp(s, "CGContextEndPage") == 0) return reinterpret_cast<void*>(bir::cgmore::context_end_page);
    if (strcmp(s, "CGBitmapContextCreateWithData") == 0) return reinterpret_cast<void*>(bir::cgmore::context_create_bitmap_with_data);
    if (strcmp(s, "CGBitmapContextGetWidth") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_width);
    if (strcmp(s, "CGBitmapContextGetHeight") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_height);
    if (strcmp(s, "CGBitmapContextGetData") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_data);
    if (strcmp(s, "CGBitmapContextGetBytesPerRow") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_bytes_per_row);
    if (strcmp(s, "CGBitmapContextGetColorSpace") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_color_space);
    if (strcmp(s, "CGBitmapContextGetBitsPerComponent") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_bits_per_component);
    if (strcmp(s, "CGBitmapContextGetBitsPerPixel") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_bits_per_pixel);
    if (strcmp(s, "CGBitmapContextGetBitmapInfo") == 0) return reinterpret_cast<void*>(bir::cgmore::bitmap_get_bitmap_info);
    if (strcmp(s, "CGDataProviderCreateWithData") == 0) return reinterpret_cast<void*>(bir::cgmore::provider_create_with_data);
    if (strcmp(s, "CGDataProviderCreateWithCFData") == 0) return reinterpret_cast<void*>(bir::cgmore::provider_create_with_cfdata);
    if (strcmp(s, "CGDataProviderCopyData") == 0) return reinterpret_cast<void*>(bir::cgmore::provider_copy_data);
    if (strcmp(s, "CGDataProviderRelease") == 0) return reinterpret_cast<void*>(bir::cgmore::provider_release);
    if (strcmp(s, "CGImageCreate") == 0) return reinterpret_cast<void*>(bir::cgmore::image_create);
    if (strcmp(s, "CGImageMaskCreate") == 0) return reinterpret_cast<void*>(bir::cgmore::image_mask_create);
    if (strcmp(s, "CGImageCreateWithJPEGDataProvider") == 0) return reinterpret_cast<void*>(bir::cgmore::image_create_with_jpeg_provider);
    if (strcmp(s, "CGImageCreateWithMask") == 0) return reinterpret_cast<void*>(bir::cgmore::image_create_with_mask);
    if (strcmp(s, "CGImageGetDataProvider") == 0) return reinterpret_cast<void*>(bir::cgmore::image_get_data_provider);
    if (strcmp(s, "CGImageGetRenderingIntent") == 0) return reinterpret_cast<void*>(bir::cgmore::image_get_rendering_intent);
    if (strcmp(s, "CGImageGetTypeID") == 0) return reinterpret_cast<void*>(bir::cgmore::image_get_type_id);
    if (strcmp(s, "CGPDFDocumentCreateWithProvider") == 0) return reinterpret_cast<void*>(bir::cgmore::pdf_document_create);
    if (strcmp(s, "CGPDFDocumentGetPage") == 0) return reinterpret_cast<void*>(bir::cgmore::pdf_document_get_page);
    if (strcmp(s, "CGPDFPageGetBoxRect") == 0) return reinterpret_cast<void*>(bir::cgmore::pdf_page_get_box_rect);
    if (strcmp(s, "CGPDFPageGetDrawingTransform") == 0) return reinterpret_cast<void*>(bir::cgmore::pdf_page_get_drawing_transform);
    if (strcmp(s, "CGPathCreateMutable") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_mutable);
    if (strcmp(s, "CGPathCreateWithRect") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_with_rect);
    if (strcmp(s, "CGPathCreateWithEllipseInRect") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_with_ellipse);
    if (strcmp(s, "CGPathCreateMutableCopy") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_mutable_copy);
    if (strcmp(s, "CGPathCreateCopyByTransformingPath") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_transformed);
    if (strcmp(s, "CGPathCreateCopyByStrokingPath") == 0) return reinterpret_cast<void*>(bir::cgmore::path_create_stroked);
    if (strcmp(s, "CGPathRelease") == 0) return reinterpret_cast<void*>(bir::cgmore::path_release);
    if (strcmp(s, "CGPathIsEmpty") == 0) return reinterpret_cast<void*>(bir::cgmore::path_is_empty);
    if (strcmp(s, "CGPathMoveToPoint") == 0) return reinterpret_cast<void*>(bir::cgmore::path_move_to);
    if (strcmp(s, "CGPathAddLineToPoint") == 0) return reinterpret_cast<void*>(bir::cgmore::path_add_line_to);
    if (strcmp(s, "CGPathAddArc") == 0) return reinterpret_cast<void*>(bir::cgmore::path_add_arc);
    if (strcmp(s, "CGPathCloseSubpath") == 0) return reinterpret_cast<void*>(bir::cgmore::path_close_subpath);
    if (strcmp(s, "CGPathApply") == 0) return reinterpret_cast<void*>(bir::cgmore::path_apply);
    if (strcmp(s, "CGPathApplyWithBlock") == 0) return reinterpret_cast<void*>(bir::cgmore::path_apply_block);
    if (strcmp(s, "CGPathGetBoundingBox") == 0) return reinterpret_cast<void*>(bir::cgmore::path_get_bounding_box);
    if (strcmp(s, "CGPathGetPathBoundingBox") == 0) return reinterpret_cast<void*>(bir::cgmore::path_get_bounding_box);
    if (strcmp(s, "CATransform3DIdentity") == 0) return &bir::cgmore::g_cat3d_identity;
    if (strcmp(s, "CATransform3DMakeTranslation") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_make_translation);
    if (strcmp(s, "CATransform3DMakeScale") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_make_scale);
    if (strcmp(s, "CATransform3DMakeRotation") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_make_rotation);
    if (strcmp(s, "CATransform3DMakeAffineTransform") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_from_affine);
    if (strcmp(s, "CATransform3DGetAffineTransform") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_to_affine);
    if (strcmp(s, "CATransform3DConcat") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_concat);
    if (strcmp(s, "CATransform3DInvert") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_invert);
    if (strcmp(s, "CATransform3DIsIdentity") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_is_identity);
    if (strcmp(s, "CATransform3DEqualToTransform") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_equal);
    if (strcmp(s, "CATransform3DTranslate") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_translate);
    if (strcmp(s, "CATransform3DScale") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_scale);
    if (strcmp(s, "CATransform3DRotate") == 0) return reinterpret_cast<void*>(bir::cgmore::cat3d_rotate);
    if (strcmp(s, "CAFrameRateRangeDefault") == 0) return &bir::cgmore::g_ca_frame_rate_default;
    if (strcmp(s, "CAFrameRateRangeMake") == 0) return reinterpret_cast<void*>(bir::cgmore::ca_frame_rate_make);
    if (strcmp(s, "CACurrentMediaTime") == 0) return reinterpret_cast<void*>(bir::cgmore::ca_current_media_time);
    return nullptr;
}
