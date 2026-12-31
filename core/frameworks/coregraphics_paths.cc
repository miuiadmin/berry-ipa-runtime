// CoreGraphics 矢量路径、粗线光栅化、偶奇扫描线多边形填充、多色标线性渐变与 UIBezierPath 实现
#include "bir/objc.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {

// 由 coregraphics.cc 提供，避免重复定义 BirCGContext 内部布局
bool cg_context_get_surface(void* ctx,
                            uint8_t*& data,
                            int& w,
                            int& h,
                            uint32_t& stride,
                            uint32_t& fill_rgba);

namespace {

constexpr double kMathPi = 3.14159265358979323846;
constexpr double kMathHalfPi = 1.57079632679489661923;
constexpr uint32_t kGradientDrawsBeforeStart = 1u << 0;
constexpr uint32_t kGradientDrawsAfterEnd = 1u << 1;

struct PathPoint {
    double x = 0.0;
    double y = 0.0;
};

struct PathSubpath {
    std::vector<PathPoint> points;
    bool closed = false;
};

struct PathGeometry {
    std::vector<PathSubpath> subpaths;

    void clear() { subpaths.clear(); }

    void move_to(double x, double y) {
        PathSubpath sp;
        sp.points.push_back({x, y});
        sp.closed = false;
        subpaths.push_back(std::move(sp));
    }

    void line_to(double x, double y) {
        if (subpaths.empty()) {
            move_to(x, y);
            return;
        }
        if (subpaths.back().closed) {
            const PathPoint origin = subpaths.back().points.empty()
                                         ? PathPoint{x, y}
                                         : subpaths.back().points.front();
            PathSubpath sp;
            sp.points.push_back(origin);
            sp.points.push_back({x, y});
            sp.closed = false;
            subpaths.push_back(std::move(sp));
            return;
        }
        subpaths.back().points.push_back({x, y});
    }

    void close_subpath() {
        if (subpaths.empty()) return;
        if (!subpaths.back().points.empty()) {
            subpaths.back().closed = true;
        }
    }

    void add_rect(double x, double y, double w, double h) {
        PathSubpath sp;
        sp.points.reserve(4);
        sp.points.push_back({x, y});
        sp.points.push_back({x + w, y});
        sp.points.push_back({x + w, y + h});
        sp.points.push_back({x, y + h});
        sp.closed = true;
        subpaths.push_back(std::move(sp));
    }

    void add_rounded_rect(double x, double y, double w, double h, double corner_radius) {
        double rx0 = x;
        double ry0 = y;
        double rw = w;
        double rh = h;
        if (rw < 0.0) {
            rx0 += rw;
            rw = -rw;
        }
        if (rh < 0.0) {
            ry0 += rh;
            rh = -rh;
        }

        double rad = corner_radius;
        if (rad < 0.0 || std::isnan(rad)) rad = 0.0;
        const double max_rad = (rw < rh ? rw : rh) * 0.5;
        if (rad > max_rad) rad = max_rad;

        if (rad <= 1e-6) {
            add_rect(rx0, ry0, rw, rh);
            return;
        }

        constexpr int kCornerSteps = 6;
        PathSubpath sp;
        sp.points.reserve(static_cast<size_t>(4 * (kCornerSteps + 1)));

        auto append_arc = [&](double cx, double cy, double a0, double a1) {
            for (int step = 0; step <= kCornerSteps; ++step) {
                const double frac = static_cast<double>(step) / static_cast<double>(kCornerSteps);
                const double angle = a0 + (a1 - a0) * frac;
                sp.points.push_back({cx + rad * std::cos(angle), cy + rad * std::sin(angle)});
            }
        };

        append_arc(rx0 + rw - rad, ry0 + rad, -kMathHalfPi, 0.0);
        append_arc(rx0 + rw - rad, ry0 + rh - rad, 0.0, kMathHalfPi);
        append_arc(rx0 + rad, ry0 + rh - rad, kMathHalfPi, kMathPi);
        append_arc(rx0 + rad, ry0 + rad, kMathPi, kMathPi + kMathHalfPi);

        sp.closed = true;
        subpaths.push_back(std::move(sp));
    }

    uint64_t point_count() const {
        uint64_t total = 0;
        for (const auto& sp : subpaths) {
            total += static_cast<uint64_t>(sp.points.size());
        }
        return total;
    }
};

struct ContextPathState {
    PathGeometry path;
    uint32_t stroke_rgba = 0xFF000000u;
    double line_width = 1.0;
};

struct GradientStop {
    double loc = 0.0;
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    double a = 1.0;
};

struct BirCGGradient {
    std::vector<GradientStop> stops;
};

struct BirBezierPathObj {
    ObjcObject hdr{};
    PathGeometry path;
    double line_width = 1.0;
};

struct PixelOffset {
    int dx = 0;
    int dy = 0;
};

struct PolygonEdge {
    PathPoint p0;
    PathPoint p1;
};

std::mutex g_path_mu;
std::unordered_map<void*, ContextPathState> g_ctx_paths;
ObjcClass* g_bezier_path_cls = nullptr;

inline uint32_t clamp_channel(double f) {
    if (std::isnan(f)) return 0u;
    const int val = static_cast<int>(f * 255.0 + 0.5);
    if (val < 0) return 0u;
    if (val > 255) return 255u;
    return static_cast<uint32_t>(val);
}

inline uint32_t pack_rgba(double r, double g, double b, double a) {
    return clamp_channel(r) |
           (clamp_channel(g) << 8) |
           (clamp_channel(b) << 16) |
           (clamp_channel(a) << 24);
}

inline uint32_t blend_src_over(uint32_t dst, uint32_t src) {
    const uint32_t sa = (src >> 24) & 0xFFu;
    if (sa == 255u) return src;
    if (sa == 0u) return dst;
    const uint32_t inv = 255u - sa;
    const uint32_t rr = (((src & 0xFFu) * sa) + ((dst & 0xFFu) * inv)) / 255u;
    const uint32_t gg = ((((src >> 8) & 0xFFu) * sa) + (((dst >> 8) & 0xFFu) * inv)) / 255u;
    const uint32_t bb = ((((src >> 16) & 0xFFu) * sa) + (((dst >> 16) & 0xFFu) * inv)) / 255u;
    const uint32_t aa = sa + ((((dst >> 24) & 0xFFu) * inv) / 255u);
    return (rr & 0xFFu) | ((gg & 0xFFu) << 8) | ((bb & 0xFFu) << 16) | ((aa & 0xFFu) << 24);
}

bool clip_segment_liang_barsky(double& x0,
                               double& y0,
                               double& x1,
                               double& y1,
                               double min_x,
                               double min_y,
                               double max_x,
                               double max_y) {
    const double dx = x1 - x0;
    const double dy = y1 - y0;
    double t0 = 0.0;
    double t1 = 1.0;

    auto clip_bound = [&](double p, double q) -> bool {
        if (std::fabs(p) < 1e-12) {
            return q >= 0.0;
        }
        const double ratio = q / p;
        if (p < 0.0) {
            if (ratio > t1) return false;
            if (ratio > t0) t0 = ratio;
        } else {
            if (ratio < t0) return false;
            if (ratio < t1) t1 = ratio;
        }
        return true;
    };

    if (!clip_bound(-dx, x0 - min_x)) return false;
    if (!clip_bound(dx, max_x - x0)) return false;
    if (!clip_bound(-dy, y0 - min_y)) return false;
    if (!clip_bound(dy, max_y - y0)) return false;

    const double nx0 = x0 + t0 * dx;
    const double ny0 = y0 + t0 * dy;
    const double nx1 = x0 + t1 * dx;
    const double ny1 = y0 + t1 * dy;
    x0 = nx0;
    y0 = ny0;
    x1 = nx1;
    y1 = ny1;
    return true;
}

void rasterize_stroke(uint8_t* data,
                      int width,
                      int height,
                      uint32_t stride,
                      const PathGeometry& path,
                      uint32_t stroke_rgba,
                      double line_width) {
    if (!data || width <= 0 || height <= 0 || line_width <= 0.0) return;
    if (((stroke_rgba >> 24) & 0xFFu) == 0u) return;

    std::vector<PolygonEdge> segments;
    double min_x = 0.0;
    double min_y = 0.0;
    double max_x = 0.0;
    double max_y = 0.0;
    bool has_bounds = false;

    auto expand_bounds = [&](const PathPoint& pt) {
        if (!has_bounds) {
            min_x = max_x = pt.x;
            min_y = max_y = pt.y;
            has_bounds = true;
        } else {
            if (pt.x < min_x) min_x = pt.x;
            if (pt.x > max_x) max_x = pt.x;
            if (pt.y < min_y) min_y = pt.y;
            if (pt.y > max_y) max_y = pt.y;
        }
    };

    for (const auto& sp : path.subpaths) {
        if (sp.points.size() < 2) continue;
        for (size_t idx = 0; idx + 1 < sp.points.size(); ++idx) {
            segments.push_back({sp.points[idx], sp.points[idx + 1]});
            expand_bounds(sp.points[idx]);
            expand_bounds(sp.points[idx + 1]);
        }
        if (sp.closed && sp.points.size() >= 2) {
            segments.push_back({sp.points.back(), sp.points.front()});
        }
    }

    if (segments.empty() || !has_bounds) return;

    std::vector<PixelOffset> brush;
    int pad = 1;
    if (line_width <= 1.0) {
        brush.push_back({0, 0});
        pad = 1;
    } else {
        const double radius = line_width * 0.5;
        const int ri = static_cast<int>(std::ceil(radius));
        const double r2 = radius * radius;
        brush.reserve(static_cast<size_t>((2 * ri + 1) * (2 * ri + 1)));
        for (int oy = -ri; oy <= ri; ++oy) {
            for (int ox = -ri; ox <= ri; ++ox) {
                const double dist2 = static_cast<double>(ox * ox + oy * oy);
                if (dist2 <= r2) {
                    brush.push_back({ox, oy});
                }
            }
        }
        if (brush.empty()) brush.push_back({0, 0});
        pad = ri + 1;
    }

    int bx0 = static_cast<int>(std::floor(min_x)) - pad;
    int by0 = static_cast<int>(std::floor(min_y)) - pad;
    int bx1 = static_cast<int>(std::ceil(max_x)) + pad + 1;
    int by1 = static_cast<int>(std::ceil(max_y)) + pad + 1;
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > width) bx1 = width;
    if (by1 > height) by1 = height;
    if (bx0 >= bx1 || by0 >= by1) return;

    const int bw = bx1 - bx0;
    const int bh = by1 - by0;
    std::vector<uint8_t> coverage(static_cast<size_t>(bw) * static_cast<size_t>(bh), 0u);

    const double clip_x0 = static_cast<double>(bx0 - pad);
    const double clip_y0 = static_cast<double>(by0 - pad);
    const double clip_x1 = static_cast<double>(bx1 + pad);
    const double clip_y1 = static_cast<double>(by1 + pad);

    auto stamp_brush = [&](int cx, int cy) {
        for (const auto& off : brush) {
            const int px = cx + off.dx;
            const int py = cy + off.dy;
            if (px >= bx0 && px < bx1 && py >= by0 && py < by1) {
                coverage[static_cast<size_t>(py - by0) * static_cast<size_t>(bw) +
                         static_cast<size_t>(px - bx0)] = 1u;
            }
        }
    };

    for (const auto& seg : segments) {
        double x0 = seg.p0.x;
        double y0 = seg.p0.y;
        double x1 = seg.p1.x;
        double y1 = seg.p1.y;
        if (!clip_segment_liang_barsky(x0, y0, x1, y1, clip_x0, clip_y0, clip_x1, clip_y1)) {
            continue;
        }

        int ix0 = static_cast<int>(std::llround(x0));
        int iy0 = static_cast<int>(std::llround(y0));
        const int ix1 = static_cast<int>(std::llround(x1));
        const int iy1 = static_cast<int>(std::llround(y1));

        const int dx = std::abs(ix1 - ix0);
        const int step_x = (ix0 < ix1) ? 1 : -1;
        const int dy = -std::abs(iy1 - iy0);
        const int step_y = (iy0 < iy1) ? 1 : -1;
        int err = dx + dy;

        for (;;) {
            stamp_brush(ix0, iy0);
            if (ix0 == ix1 && iy0 == iy1) break;
            const int e2 = 2 * err;
            if (e2 >= dy) {
                err += dy;
                ix0 += step_x;
            }
            if (e2 <= dx) {
                err += dx;
                iy0 += step_y;
            }
        }
    }

    for (int py = by0; py < by1; ++py) {
        auto* row = reinterpret_cast<uint32_t*>(data + static_cast<size_t>(py) * stride);
        const uint8_t* cov_row =
            coverage.data() + static_cast<size_t>(py - by0) * static_cast<size_t>(bw);
        for (int px = bx0; px < bx1; ++px) {
            if (cov_row[px - bx0] != 0u) {
                row[px] = blend_src_over(row[px], stroke_rgba);
            }
        }
    }
}

void rasterize_fill_even_odd(uint8_t* data,
                             int width,
                             int height,
                             uint32_t stride,
                             const PathGeometry& path,
                             uint32_t fill_rgba) {
    if (!data || width <= 0 || height <= 0) return;
    if (((fill_rgba >> 24) & 0xFFu) == 0u) return;

    std::vector<PolygonEdge> edges;
    double min_y = 0.0;
    double max_y = 0.0;
    bool has_edges = false;

    for (const auto& sp : path.subpaths) {
        const size_t n = sp.points.size();
        if (n < 3) continue;
        for (size_t idx = 0; idx < n; ++idx) {
            const PathPoint& a = sp.points[idx];
            const PathPoint& b = sp.points[(idx + 1u) % n];
            if (a.y == b.y) continue;
            edges.push_back({a, b});
            const double lo = (a.y < b.y) ? a.y : b.y;
            const double hi = (a.y > b.y) ? a.y : b.y;
            if (!has_edges) {
                min_y = lo;
                max_y = hi;
                has_edges = true;
            } else {
                if (lo < min_y) min_y = lo;
                if (hi > max_y) max_y = hi;
            }
        }
    }

    if (!has_edges) return;

    int y_start = static_cast<int>(std::floor(min_y));
    int y_end = static_cast<int>(std::ceil(max_y));
    if (y_start < 0) y_start = 0;
    if (y_end > height) y_end = height;
    if (y_start >= y_end) return;

    std::vector<double> x_hits;
    x_hits.reserve(edges.size());

    for (int py = y_start; py < y_end; ++py) {
        const double scan_y = static_cast<double>(py) + 0.5;
        x_hits.clear();

        for (const auto& edge : edges) {
            const double y0 = edge.p0.y;
            const double y1 = edge.p1.y;
            if ((y0 <= scan_y && y1 > scan_y) || (y1 <= scan_y && y0 > scan_y)) {
                const double t = (scan_y - y0) / (y1 - y0);
                const double ix = edge.p0.x + t * (edge.p1.x - edge.p0.x);
                x_hits.push_back(ix);
            }
        }

        if (x_hits.size() < 2) continue;
        std::sort(x_hits.begin(), x_hits.end());

        auto* row = reinterpret_cast<uint32_t*>(data + static_cast<size_t>(py) * stride);
        for (size_t pair = 0; pair + 1 < x_hits.size(); pair += 2) {
            int px0 = static_cast<int>(std::ceil(x_hits[pair] - 0.5));
            int px1 = static_cast<int>(std::ceil(x_hits[pair + 1] - 0.5));
            if (px0 < 0) px0 = 0;
            if (px1 > width) px1 = width;
            for (int px = px0; px < px1; ++px) {
                row[px] = blend_src_over(row[px], fill_rgba);
            }
        }
    }
}

uint32_t sample_gradient(const std::vector<GradientStop>& stops, double t) {
    if (stops.empty()) return 0u;
    if (stops.size() == 1 || t <= stops.front().loc) {
        const auto& s = stops.front();
        return pack_rgba(s.r, s.g, s.b, s.a);
    }
    if (t >= stops.back().loc) {
        const auto& s = stops.back();
        return pack_rgba(s.r, s.g, s.b, s.a);
    }

    for (size_t idx = 0; idx + 1 < stops.size(); ++idx) {
        const auto& s0 = stops[idx];
        const auto& s1 = stops[idx + 1];
        if (t >= s0.loc && t <= s1.loc) {
            const double span = s1.loc - s0.loc;
            if (span <= 1e-12) {
                return pack_rgba(s1.r, s1.g, s1.b, s1.a);
            }
            const double u = (t - s0.loc) / span;
            const double rr = s0.r + (s1.r - s0.r) * u;
            const double gg = s0.g + (s1.g - s0.g) * u;
            const double bb = s0.b + (s1.b - s0.b) * u;
            const double aa = s0.a + (s1.a - s0.a) * u;
            return pack_rgba(rr, gg, bb, aa);
        }
    }

    const auto& last = stops.back();
    return pack_rgba(last.r, last.g, last.b, last.a);
}

// ---- CoreGraphics C API 实现 ----

void cg_ContextBeginPath(void* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].path.clear();
}

void cg_ContextMoveToPoint(void* ctx, double x, double y) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].path.move_to(x, y);
}

void cg_ContextAddLineToPoint(void* ctx, double x, double y) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].path.line_to(x, y);
}

void cg_ContextAddRect(void* ctx, double x, double y, double w, double h) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].path.add_rect(x, y, w, h);
}

void cg_ContextClosePath(void* ctx) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].path.close_subpath();
}

void cg_ContextSetRGBStrokeColor(void* ctx, double r, double g, double b, double a) {
    if (!ctx) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].stroke_rgba = pack_rgba(r, g, b, a);
}

void cg_ContextSetLineWidth(void* ctx, double w) {
    if (!ctx) return;
    if (std::isnan(w)) return;
    std::lock_guard<std::mutex> lk(g_path_mu);
    g_ctx_paths[ctx].line_width = (w > 0.0) ? w : 0.0;
}

void cg_ContextStrokePath(void* ctx) {
    if (!ctx) return;
    uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    uint32_t stride = 0;
    uint32_t fill_rgba = 0;
    if (!cg_context_get_surface(ctx, data, width, height, stride, fill_rgba)) return;

    PathGeometry local_path;
    uint32_t stroke_rgba = 0xFF000000u;
    double line_width = 1.0;
    {
        std::lock_guard<std::mutex> lk(g_path_mu);
        auto it = g_ctx_paths.find(ctx);
        if (it == g_ctx_paths.end()) return;
        local_path = std::move(it->second.path);
        it->second.path.clear();
        stroke_rgba = it->second.stroke_rgba;
        line_width = it->second.line_width;
    }

    rasterize_stroke(data, width, height, stride, local_path, stroke_rgba, line_width);
}

void cg_ContextFillPath(void* ctx) {
    if (!ctx) return;
    uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    uint32_t stride = 0;
    uint32_t fill_rgba = 0;
    if (!cg_context_get_surface(ctx, data, width, height, stride, fill_rgba)) return;

    PathGeometry local_path;
    {
        std::lock_guard<std::mutex> lk(g_path_mu);
        auto it = g_ctx_paths.find(ctx);
        if (it == g_ctx_paths.end()) return;
        local_path = std::move(it->second.path);
        it->second.path.clear();
    }

    rasterize_fill_even_odd(data, width, height, stride, local_path, fill_rgba);
}

void* cg_GradientCreateWithColorComponents(void*,
                                           const double* components,
                                           const double* locations,
                                           size_t count) {
    if (!components || count == 0) return nullptr;
    auto* grad = new BirCGGradient();
    grad->stops.reserve(count);

    for (size_t idx = 0; idx < count; ++idx) {
        GradientStop stop{};
        if (locations) {
            stop.loc = locations[idx];
        } else {
            stop.loc = (count == 1)
                           ? 0.0
                           : (static_cast<double>(idx) / static_cast<double>(count - 1));
        }
        stop.r = components[idx * 4u + 0u];
        stop.g = components[idx * 4u + 1u];
        stop.b = components[idx * 4u + 2u];
        stop.a = components[idx * 4u + 3u];
        grad->stops.push_back(stop);
    }

    std::stable_sort(grad->stops.begin(), grad->stops.end(),
                     [](const GradientStop& lhs, const GradientStop& rhs) {
                         return lhs.loc < rhs.loc;
                     });
    return grad;
}

void cg_GradientRelease(void* g) {
    if (!g) return;
    delete static_cast<BirCGGradient*>(g);
}

void cg_ContextDrawLinearGradient(void* ctx,
                                  void* gradient,
                                  double sx,
                                  double sy,
                                  double ex,
                                  double ey,
                                  uint32_t options) {
    if (!ctx || !gradient) return;
    uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    uint32_t stride = 0;
    uint32_t fill_rgba = 0;
    if (!cg_context_get_surface(ctx, data, width, height, stride, fill_rgba)) return;
    if (!data || width <= 0 || height <= 0) return;

    const auto* grad = static_cast<const BirCGGradient*>(gradient);
    if (grad->stops.empty()) return;

    const double dx = ex - sx;
    const double dy = ey - sy;
    const double len_sq = dx * dx + dy * dy;
    const bool draw_before = (options & kGradientDrawsBeforeStart) != 0u;
    const bool draw_after = (options & kGradientDrawsAfterEnd) != 0u;

    if (len_sq <= 1e-12) {
        if (!draw_before && !draw_after) return;
        const uint32_t solid =
            draw_after ? sample_gradient(grad->stops, 1.0) : sample_gradient(grad->stops, 0.0);
        for (int py = 0; py < height; ++py) {
            auto* row = reinterpret_cast<uint32_t*>(data + static_cast<size_t>(py) * stride);
            for (int px = 0; px < width; ++px) {
                row[px] = blend_src_over(row[px], solid);
            }
        }
        return;
    }

    const double inv_len_sq = 1.0 / len_sq;
    const double dt_dx = dx * inv_len_sq;
    const double dt_dy = dy * inv_len_sq;

    for (int py = 0; py < height; ++py) {
        auto* row = reinterpret_cast<uint32_t*>(data + static_cast<size_t>(py) * stride);
        const double cy = static_cast<double>(py) + 0.5;
        const double base_t = (0.5 - sx) * dt_dx + (cy - sy) * dt_dy;

        for (int px = 0; px < width; ++px) {
            double t = base_t + static_cast<double>(px) * dt_dx;
            if (t < 0.0) {
                if (!draw_before) continue;
                t = 0.0;
            } else if (t > 1.0) {
                if (!draw_after) continue;
                t = 1.0;
            }
            const uint32_t src = sample_gradient(grad->stops, t);
            row[px] = blend_src_over(row[px], src);
        }
    }
}

// ---- UIBezierPath Objective-C 方法实现 ----

void* imp_BezierPath_alloc(void* cls, const char*) {
    auto* obj = new BirBezierPathObj();
    obj->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_bezier_path_cls;
    obj->hdr.refcount = 1;
    obj->line_width = 1.0;
    return obj;
}

void* imp_BezierPath_new(void* cls, const char*) {
    return imp_BezierPath_alloc(cls, "alloc");
}

void* imp_BezierPath_bezierPath(void* cls, const char*) {
    return imp_BezierPath_alloc(cls, "alloc");
}

void* imp_BezierPath_withRect(void* cls, const char*, double x, double y, double w, double h) {
    auto* obj = static_cast<BirBezierPathObj*>(imp_BezierPath_alloc(cls, "alloc"));
    obj->path.add_rect(x, y, w, h);
    return obj;
}

void* imp_BezierPath_withRoundedRect(void* cls,
                                     const char*,
                                     double x,
                                     double y,
                                     double w,
                                     double h,
                                     double corner_radius) {
    auto* obj = static_cast<BirBezierPathObj*>(imp_BezierPath_alloc(cls, "alloc"));
    obj->path.add_rounded_rect(x, y, w, h, corner_radius);
    return obj;
}

void imp_BezierPath_moveToPoint(void* self, const char*, double x, double y) {
    if (!self) return;
    static_cast<BirBezierPathObj*>(self)->path.move_to(x, y);
}

void imp_BezierPath_addLineToPoint(void* self, const char*, double x, double y) {
    if (!self) return;
    static_cast<BirBezierPathObj*>(self)->path.line_to(x, y);
}

void imp_BezierPath_closePath(void* self, const char*) {
    if (!self) return;
    static_cast<BirBezierPathObj*>(self)->path.close_subpath();
}

void imp_BezierPath_setLineWidth(void* self, const char*, double w) {
    if (!self || std::isnan(w)) return;
    static_cast<BirBezierPathObj*>(self)->line_width = (w >= 0.0) ? w : 0.0;
}

double imp_BezierPath_lineWidth(void* self, const char*) {
    if (!self) return 0.0;
    return static_cast<BirBezierPathObj*>(self)->line_width;
}

uint64_t imp_BezierPath_pointCount(void* self, const char*) {
    if (!self) return 0u;
    return static_cast<BirBezierPathObj*>(self)->path.point_count();
}

int imp_BezierPath_isEmpty(void* self, const char*) {
    if (!self) return 1;
    return (static_cast<BirBezierPathObj*>(self)->path.point_count() == 0u) ? 1 : 0;
}

void imp_BezierPath_removeAllPoints(void* self, const char*) {
    if (!self) return;
    static_cast<BirBezierPathObj*>(self)->path.clear();
}

} // namespace

void register_bezier_path_class() {
    ObjcClass* ns_obj = objc_register_builtin_class("NSObject", nullptr);
    g_bezier_path_cls = objc_register_builtin_class("UIBezierPath", ns_obj);

    objc_add_class_method(g_bezier_path_cls, "alloc",
                          reinterpret_cast<void*>(imp_BezierPath_alloc));
    objc_add_class_method(g_bezier_path_cls, "new",
                          reinterpret_cast<void*>(imp_BezierPath_new));
    objc_add_class_method(g_bezier_path_cls, "bezierPath",
                          reinterpret_cast<void*>(imp_BezierPath_bezierPath));
    objc_add_class_method(g_bezier_path_cls, "bezierPathWithRect:",
                          reinterpret_cast<void*>(imp_BezierPath_withRect));
    objc_add_class_method(g_bezier_path_cls, "bezierPathWithRoundedRect:cornerRadius:",
                          reinterpret_cast<void*>(imp_BezierPath_withRoundedRect));

    objc_add_instance_method(g_bezier_path_cls, "moveToPoint:",
                             reinterpret_cast<void*>(imp_BezierPath_moveToPoint));
    objc_add_instance_method(g_bezier_path_cls, "addLineToPoint:",
                             reinterpret_cast<void*>(imp_BezierPath_addLineToPoint));
    objc_add_instance_method(g_bezier_path_cls, "closePath",
                             reinterpret_cast<void*>(imp_BezierPath_closePath));
    objc_add_instance_method(g_bezier_path_cls, "setLineWidth:",
                             reinterpret_cast<void*>(imp_BezierPath_setLineWidth));
    objc_add_instance_method(g_bezier_path_cls, "lineWidth",
                             reinterpret_cast<void*>(imp_BezierPath_lineWidth));
    objc_add_instance_method(g_bezier_path_cls, "pointCount",
                             reinterpret_cast<void*>(imp_BezierPath_pointCount));
    objc_add_instance_method(g_bezier_path_cls, "isEmpty",
                             reinterpret_cast<void*>(imp_BezierPath_isEmpty));
    objc_add_instance_method(g_bezier_path_cls, "removeAllPoints",
                             reinterpret_cast<void*>(imp_BezierPath_removeAllPoints));
}

} // namespace bir

extern "C" void* bir_resolve_cg_paths_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (strcmp(s, "CGContextBeginPath") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextBeginPath);
    if (strcmp(s, "CGContextMoveToPoint") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextMoveToPoint);
    if (strcmp(s, "CGContextAddLineToPoint") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextAddLineToPoint);
    if (strcmp(s, "CGContextAddRect") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextAddRect);
    if (strcmp(s, "CGContextClosePath") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextClosePath);
    if (strcmp(s, "CGContextSetRGBStrokeColor") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextSetRGBStrokeColor);
    if (strcmp(s, "CGContextSetLineWidth") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextSetLineWidth);
    if (strcmp(s, "CGContextStrokePath") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextStrokePath);
    if (strcmp(s, "CGContextFillPath") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextFillPath);
    if (strcmp(s, "CGGradientCreateWithColorComponents") == 0)
        return reinterpret_cast<void*>(bir::cg_GradientCreateWithColorComponents);
    if (strcmp(s, "CGGradientRelease") == 0)
        return reinterpret_cast<void*>(bir::cg_GradientRelease);
    if (strcmp(s, "CGContextDrawLinearGradient") == 0)
        return reinterpret_cast<void*>(bir::cg_ContextDrawLinearGradient);
    return nullptr;
}
