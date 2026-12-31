// CoreGraphics + QuartzCore 2D 视图树软件合成画布（后续对接 Skia / Vulkan 加速）
#include "bir/objc.h"

namespace bir {

void register_coregraphics_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    objc_register_builtin_class("CALayer", nsObj);
}

void cg_paint_view_tree(uint8_t* px, uint32_t stride, int W, int H, const BirViewObj* v, int ox, int oy) {
    if (!v || !px) return;
    int x0 = ox + (int)v->frame.x;
    int y0 = oy + (int)v->frame.y;
    int x1 = x0 + (int)v->frame.w;
    int y1 = y0 + (int)v->frame.h;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (int y = y0; y < y1; y++) {
        auto* row = reinterpret_cast<uint32_t*>(px + (size_t)y * stride);
        for (int x = x0; x < x1; x++) row[x] = v->bg_rgba;
    }
    for (const auto* child : v->subviews) cg_paint_view_tree(px, stride, W, H, child, x0, y0);
}

} // namespace bir
