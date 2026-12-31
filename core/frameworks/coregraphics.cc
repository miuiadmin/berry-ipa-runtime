// CoreGraphics + QuartzCore 2D 光栅化器：
// 支持 Porter-Duff SrcOver Alpha 混合、圆角矩形裁剪、内建 5x7 矢量/点阵字体渲染与标准 CGContext C API。
#include "bir/objc.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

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

void register_coregraphics_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    objc_register_builtin_class("CALayer", nsObj);
}

void cg_paint_view_tree(uint8_t* px, uint32_t stride, int W, int H, const BirViewObj* v, int ox, int oy) {
    if (!v || !px) return;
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
    for (const auto* child : v->subviews) cg_paint_view_tree(px, stride, W, H, child, x0, y0);
}

} // namespace bir

extern "C" void* bir_resolve_cg_symbol(const char* s) {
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
    return nullptr;
}
