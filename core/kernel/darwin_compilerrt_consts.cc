// Pure C++20 Apple Compiler-RT, C++ ABI Allocators, CoreGraphics Geometry &
// ImageDestination Helpers, and Authentic iOS Framework Extern Constants.
// - Zero third-party dependencies, -fno-exceptions -fno-rtti, zero Bionic macro collisions.
// - Exports extern "C" void* bir_resolve_compilerrt_and_consts_symbol(const char* sym).
#include "bir/objc.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <string>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#if defined(__linux__) && defined(__aarch64__)
// Apple ARM64 Darwin ___chkstk_darwin ABI:
//   Input:  x9 = frame allocation size in bytes (must be preserved for caller's `sub sp, sp, x9`)
//   Effect: probes stack pages downwards in 4 KiB steps down to [sp - x9] without clobbering GPRs.
__asm__(
    ".text\n"
    ".global bir_chkstk_darwin\n"
    ".type bir_chkstk_darwin, %function\n"
    ".p2align 4\n"
    "bir_chkstk_darwin:\n"
    "    cbz     x9, .Lbir_chkstk_ret\n"
    "    stp     x10, x11, [sp, #-16]!\n"
    "    add     x10, sp, #16\n"
    "    mov     x11, x9\n"
    ".Lbir_chkstk_loop:\n"
    "    cmp     x11, #4096\n"
    "    b.ls    .Lbir_chkstk_last\n"
    "    sub     x10, x10, #4096\n"
    "    ldr     xzr, [x10]\n"
    "    sub     x11, x11, #4096\n"
    "    b       .Lbir_chkstk_loop\n"
    ".Lbir_chkstk_last:\n"
    "    sub     x10, x10, x11\n"
    "    ldr     xzr, [x10]\n"
    "    ldp     x10, x11, [sp], #16\n"
    ".Lbir_chkstk_ret:\n"
    "    ret\n"
    ".size bir_chkstk_darwin, .-bir_chkstk_darwin\n"
);

extern "C" void bir_chkstk_darwin();
#endif

namespace bir {

// Provided by core/frameworks/coregraphics.cc (avoids duplicating BirCGContext internals).
bool cg_context_get_surface(void* ctx,
                            uint8_t*& data,
                            int& w,
                            int& h,
                            uint32_t& stride,
                            uint32_t& fill_rgba);

namespace {

// ============================================================================
// Shared Foundation / CoreGraphics ABI Layouts
// ============================================================================

struct BirDataObj {
    ObjcObject hdr;
    std::vector<uint8_t> bytes;
};

struct BirDictObj {
    ObjcObject hdr;
    std::unordered_map<std::string, void*> kv;
};

struct BirNumberObj {
    ObjcObject hdr;
    double val = 0.0;
};

struct CGPoint {
    double x;
    double y;
};

struct CGSize {
    double width;
    double height;
};

struct CGRect {
    CGPoint origin;
    CGSize size;
};

struct CGAffineTransform {
    double a;
    double b;
    double c;
    double d;
    double tx;
    double ty;
};

static_assert(sizeof(CGPoint) == 16, "CGPoint ABI size must be 16 bytes");
static_assert(sizeof(CGSize) == 16, "CGSize ABI size must be 16 bytes");
static_assert(sizeof(CGRect) == 32, "CGRect ABI size must be 32 bytes");
static_assert(sizeof(CGAffineTransform) == 48, "CGAffineTransform ABI size must be 48 bytes");

struct PathPoint {
    double x;
    double y;
};

constexpr uint32_t kCGPathMagic = 0x43475054u;     // 'CGPT'
constexpr uint32_t kImageDestMagic = 0x494D4744u;  // 'IMGD'
constexpr int32_t kImmortalRefCount = 1000000;
constexpr double kMathPi = 3.14159265358979323846;
constexpr double kMathHalfPi = 1.57079632679489661923;
constexpr size_t kMaxCFDataReserve = 64u * 1024u * 1024u;

// Trivially destructible single-allocation POD structs so CFRelease -> free() is 100% leak-free.
struct BirCGPath {
    ObjcObject hdr;
    uint32_t magic;
    uint32_t point_count;
    uint8_t closed;
    uint8_t reserved[7];
};

struct BirImageDestination {
    ObjcObject hdr;
    uint32_t magic;
    uint32_t is_jpeg;
    double quality;
    void* target_data;
    void* image;
    uint8_t finalized;
    uint8_t reserved[7];
};

static_assert(sizeof(BirCGPath) >= sizeof(ObjcObject),
              "BirCGPath must begin with ObjcObject header");
static_assert(std::is_trivially_destructible_v<BirCGPath>,
              "BirCGPath must be trivially destructible for CFRelease");
static_assert(sizeof(BirImageDestination) >= sizeof(ObjcObject),
              "BirImageDestination must begin with ObjcObject header");
static_assert(std::is_trivially_destructible_v<BirImageDestination>,
              "BirImageDestination must be trivially destructible for CFRelease");

ObjcClass* lookup_objc_class(const char* name) {
    if (!name) return nullptr;
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_live_nsstring(const char* utf8, bool immortal) {
    ObjcClass* str_cls = lookup_objc_class("NSString");
    auto* s = new BirStringObj();
    s->hdr.isa = str_cls;
    s->hdr.refcount = immortal ? kImmortalRefCount : 1;
    s->hdr.kind = 1u;
    s->text = utf8 ? utf8 : "";
    return s;
}

void* make_nsnumber_int(int32_t v) {
    if (ObjcClass* num_cls = lookup_objc_class("NSNumber")) {
        if (void* imp = bir_objc_lookup_imp(num_cls, "numberWithInt:")) {
            return reinterpret_cast<void* (*)(void*, const char*, int32_t)>(imp)(
                num_cls, "numberWithInt:", v);
        }
        auto* n = new BirNumberObj();
        n->hdr.isa = num_cls;
        n->hdr.refcount = 1;
        n->hdr.kind = 0u;
        n->val = static_cast<double>(v);
        return n;
    }
    auto* n = new BirNumberObj();
    n->hdr.isa = nullptr;
    n->hdr.refcount = 1;
    n->hdr.kind = 0u;
    n->val = static_cast<double>(v);
    return n;
}

bool read_numeric_value(void* obj, double& out_val) {
    if (!obj) return false;
    if (void* imp = bir_objc_lookup_imp(obj, "doubleValue")) {
        out_val = reinterpret_cast<double (*)(void*, const char*)>(imp)(obj, "doubleValue");
        return !std::isnan(out_val);
    }
    if (void* imp = bir_objc_lookup_imp(obj, "intValue")) {
        out_val = static_cast<double>(
            reinterpret_cast<int32_t (*)(void*, const char*)>(imp)(obj, "intValue"));
        return true;
    }
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->isa && h->isa->name == "NSNumber") {
        out_val = static_cast<const BirNumberObj*>(obj)->val;
        return !std::isnan(out_val);
    }
    return false;
}

void* lookup_dict_value_by_cstr(void* dict, const char* key_cstr) {
    if (!dict || !key_cstr) return nullptr;
    BirStringObj tmp_key{{lookup_objc_class("NSString"), kImmortalRefCount, 1u}, key_cstr};
    if (void* imp = bir_objc_lookup_imp(dict, "objectForKey:")) {
        return reinterpret_cast<void* (*)(void*, const char*, void*)>(imp)(
            dict, "objectForKey:", &tmp_key);
    }
    if (auto fn = reinterpret_cast<const void* (*)(const void*, const void*)>(
            bir_resolve_cf_symbol("CFDictionaryGetValue"))) {
        return const_cast<void*>(fn(dict, &tmp_key));
    }
    const auto& kv = static_cast<const BirDictObj*>(dict)->kv;
    auto it = kv.find(key_cstr);
    return (it != kv.end()) ? it->second : nullptr;
}

bool ascii_contains_icase(const char* haystack, const char* needle) {
    if (!haystack || !needle || !needle[0]) return false;
    const size_t nlen = std::strlen(needle);
    for (const char* p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0') {
            unsigned char ca = static_cast<unsigned char>(p[i]);
            unsigned char cb = static_cast<unsigned char>(needle[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
            if (ca != cb) break;
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

// ============================================================================
// 1. Entropy, Compiler-RT & C++ ABI Essentials
// ============================================================================

std::atomic<uint64_t> g_prng_counter{0x9E3779B97F4A7C15ull};

void fill_random_bytes_fallback(uint8_t* dst, size_t count) {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t state = static_cast<uint64_t>(ts.tv_sec) * 0x9E3779B97F4A7C15ull ^
                     static_cast<uint64_t>(ts.tv_nsec) ^
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dst)) ^
                     static_cast<uint64_t>(getpid()) ^
                     g_prng_counter.fetch_add(0xBF58476D1CE4E5B9ull, std::memory_order_relaxed);
    if (state == 0ull) state = 0xD1B54A32D192ED03ull;

    size_t offset = 0u;
    while (offset < count) {
        state += 0x9E3779B97F4A7C15ull;
        uint64_t z = state;
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
        z = z ^ (z >> 31u);
        const size_t chunk = std::min(count - offset, sizeof(z));
        std::memcpy(dst + offset, &z, chunk);
        offset += chunk;
    }
}

bool read_urandom_exact(uint8_t* dst, size_t count) {
    if (count == 0u) return true;
    if (!dst) return false;
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int fd = open("/dev/urandom", flags);
    if (fd < 0) return false;

    size_t filled = 0u;
    while (filled < count) {
        const ssize_t n = read(fd, dst + filled, count - filled);
        if (n > 0) {
            filled += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        close(fd);
        return false;
    }
    close(fd);
    return true;
}

#if !(defined(__linux__) && defined(__aarch64__))
void bir_chkstk_darwin_host_stub() {}
#endif

uintptr_t g_stack_chk_guard = 0;
std::once_flag g_stack_chk_guard_once;

void* get_stack_chk_guard_ptr() {
    std::call_once(g_stack_chk_guard_once, []() {
        uintptr_t canary = 0;
        if (!read_urandom_exact(reinterpret_cast<uint8_t*>(&canary), sizeof(canary))) {
            fill_random_bytes_fallback(reinterpret_cast<uint8_t*>(&canary), sizeof(canary));
        }
        if (canary == 0) {
            canary = static_cast<uintptr_t>(0x595E9FBD94FDA766ull);
        }
        g_stack_chk_guard = canary;
    });
    return &g_stack_chk_guard;
}

[[noreturn]] void bir_stack_chk_fail() {
    std::fprintf(stderr, "[bir] fatal: stack smashing detected (__stack_chk_fail)\n");
    std::fflush(stderr);
    std::abort();
}

void* bir_operator_new(size_t size) {
    return std::malloc(size == 0u ? 1u : size);
}

void bir_operator_delete(void* ptr) {
    std::free(ptr);
}

void* bir_operator_new_array(size_t size) {
    return std::malloc(size == 0u ? 1u : size);
}

void bir_operator_delete_array(void* ptr) {
    std::free(ptr);
}

__extension__ using bir_u128 = __uint128_t;
__extension__ using bir_i128 = __int128_t;

bir_u128 bir_udivti3(bir_u128 a, bir_u128 b) {
    if (b == 0) return 0;
    return a / b;
}

bir_u128 bir_umodti3(bir_u128 a, bir_u128 b) {
    if (b == 0) return 0;
    return a % b;
}

bir_i128 bir_divti3(bir_i128 a, bir_i128 b) {
    if (b == 0) return 0;
    const bir_i128 kMinI128 = static_cast<bir_i128>(static_cast<bir_u128>(1) << 127u);
    if (a == kMinI128 && b == -1) return kMinI128;
    return a / b;
}

bir_i128 bir_modti3(bir_i128 a, bir_i128 b) {
    if (b == 0) return 0;
    const bir_i128 kMinI128 = static_cast<bir_i128>(static_cast<bir_u128>(1) << 127u);
    if (a == kMinI128 && b == -1) return 0;
    return a % b;
}

int32_t bir_availability_version_check(uint32_t, const void*) {
    return 1;
}

int32_t bir_SecRandomCopyBytes(void*, size_t count, void* bytes) {
    if (count == 0u) return 0;
    if (!bytes) return -50; // errSecParam
    auto* dst = static_cast<uint8_t*>(bytes);
    if (!read_urandom_exact(dst, count)) {
        fill_random_bytes_fallback(dst, count);
    }
    return 0; // errSecSuccess
}

int32_t bir_AudioServicesDisposeSystemSoundID(uint32_t) {
    return 0; // kAudioServicesNoError
}

void* bir_CFDataCreateMutable(void*, int64_t capacity) {
    if (capacity < 0) return nullptr;
    auto* d = new BirDataObj();
    ObjcClass* cls = lookup_objc_class("NSMutableData");
    if (!cls) cls = lookup_objc_class("NSData");
    d->hdr.isa = cls;
    d->hdr.refcount = 1;
    d->hdr.kind = 0u;
    if (capacity > 0) {
        const size_t cap = std::min(static_cast<size_t>(capacity), kMaxCFDataReserve);
        d->bytes.reserve(cap);
    }
    return d;
}

// ============================================================================
// 2. CoreGraphics Geometry, Paths, Context & ImageDestination Helpers
// ============================================================================

inline CGRect make_cgrect_null() {
    const double inf = std::numeric_limits<double>::infinity();
    return CGRect{{inf, inf}, {0.0, 0.0}};
}

bool cg_CGRectIsNull(CGRect rect) {
    if (std::isnan(rect.origin.x) || std::isnan(rect.origin.y)) return true;
    if (std::isinf(rect.origin.x) && rect.origin.x > 0.0) return true;
    if (std::isinf(rect.origin.y) && rect.origin.y > 0.0) return true;
    return false;
}

bool cg_CGRectIsEmpty(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return true;
    return (rect.size.width == 0.0) || (rect.size.height == 0.0);
}

CGRect cg_CGRectStandardize(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return make_cgrect_null();
    if (rect.size.width < 0.0) {
        rect.origin.x += rect.size.width;
        rect.size.width = -rect.size.width;
    }
    if (rect.size.height < 0.0) {
        rect.origin.y += rect.size.height;
        rect.size.height = -rect.size.height;
    }
    return rect;
}

double cg_CGRectGetWidth(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return 0.0;
    return std::fabs(rect.size.width);
}

double cg_CGRectGetHeight(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return 0.0;
    return std::fabs(rect.size.height);
}

double cg_CGRectGetMinX(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return std::numeric_limits<double>::infinity();
    return cg_CGRectStandardize(rect).origin.x;
}

double cg_CGRectGetMinY(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return std::numeric_limits<double>::infinity();
    return cg_CGRectStandardize(rect).origin.y;
}

double cg_CGRectGetMaxX(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return std::numeric_limits<double>::infinity();
    const CGRect s = cg_CGRectStandardize(rect);
    return s.origin.x + s.size.width;
}

double cg_CGRectGetMaxY(CGRect rect) {
    if (cg_CGRectIsNull(rect)) return std::numeric_limits<double>::infinity();
    const CGRect s = cg_CGRectStandardize(rect);
    return s.origin.y + s.size.height;
}

bool cg_CGRectEqualToRect(CGRect rect1, CGRect rect2) {
    const bool n1 = cg_CGRectIsNull(rect1);
    const bool n2 = cg_CGRectIsNull(rect2);
    if (n1 || n2) return n1 && n2;
    const CGRect s1 = cg_CGRectStandardize(rect1);
    const CGRect s2 = cg_CGRectStandardize(rect2);
    return s1.origin.x == s2.origin.x &&
           s1.origin.y == s2.origin.y &&
           s1.size.width == s2.size.width &&
           s1.size.height == s2.size.height;
}

CGRect cg_CGRectOffset(CGRect rect, double dx, double dy) {
    if (cg_CGRectIsNull(rect)) return make_cgrect_null();
    rect.origin.x += dx;
    rect.origin.y += dy;
    return rect;
}

PathPoint apply_transform(double x, double y, const CGAffineTransform* m) {
    if (!m) return PathPoint{x, y};
    return PathPoint{
        x * m->a + y * m->c + m->tx,
        x * m->b + y * m->d + m->ty,
    };
}

void* cg_CGPathCreateWithRoundedRect(CGRect rect,
                                     double corner_width,
                                     double corner_height,
                                     const CGAffineTransform* transform) {
    if (cg_CGRectIsNull(rect)) return nullptr;
    const CGRect s = cg_CGRectStandardize(rect);
    const double x0 = s.origin.x;
    const double y0 = s.origin.y;
    const double w = s.size.width;
    const double h = s.size.height;

    double rx = (corner_width > 0.0 && !std::isnan(corner_width)) ? corner_width : 0.0;
    double ry = (corner_height > 0.0 && !std::isnan(corner_height)) ? corner_height : 0.0;
    if (rx > w * 0.5) rx = w * 0.5;
    if (ry > h * 0.5) ry = h * 0.5;

    std::vector<PathPoint> pts;
    if (rx <= 1e-6 && ry <= 1e-6) {
        pts.reserve(4u);
        pts.push_back(apply_transform(x0, y0, transform));
        pts.push_back(apply_transform(x0 + w, y0, transform));
        pts.push_back(apply_transform(x0 + w, y0 + h, transform));
        pts.push_back(apply_transform(x0, y0 + h, transform));
    } else {
        constexpr int kSteps = 6;
        pts.reserve(static_cast<size_t>(4 * (kSteps + 1)));
        auto append_arc = [&](double cx, double cy, double a0, double a1) {
            for (int step = 0; step <= kSteps; ++step) {
                const double frac = static_cast<double>(step) / static_cast<double>(kSteps);
                const double ang = a0 + (a1 - a0) * frac;
                pts.push_back(apply_transform(cx + rx * std::cos(ang),
                                              cy + ry * std::sin(ang),
                                              transform));
            }
        };
        append_arc(x0 + w - rx, y0 + ry, -kMathHalfPi, 0.0);
        append_arc(x0 + w - rx, y0 + h - ry, 0.0, kMathHalfPi);
        append_arc(x0 + rx, y0 + h - ry, kMathHalfPi, kMathPi);
        append_arc(x0 + rx, y0 + ry, kMathPi, kMathPi + kMathHalfPi);
    }

    const size_t total_bytes = sizeof(BirCGPath) + pts.size() * sizeof(PathPoint);
    auto* path = static_cast<BirCGPath*>(std::calloc(1u, total_bytes));
    if (!path) return nullptr;
    path->hdr.isa = nullptr;
    path->hdr.refcount = 1;
    path->hdr.kind = 0u;
    path->magic = kCGPathMagic;
    path->point_count = static_cast<uint32_t>(pts.size());
    path->closed = 1u;
    if (!pts.empty()) {
        std::memcpy(reinterpret_cast<uint8_t*>(path + 1),
                    pts.data(),
                    pts.size() * sizeof(PathPoint));
    }
    return path;
}

void cg_CGContextAddPath(void* ctx, const void* raw_path) {
    if (!ctx || !raw_path) return;
    const auto* path = static_cast<const BirCGPath*>(raw_path);
    if (path->magic != kCGPathMagic || path->point_count == 0u) return;

    auto move_to = reinterpret_cast<void (*)(void*, double, double)>(
        bir_resolve_cg_paths_symbol("CGContextMoveToPoint"));
    auto line_to = reinterpret_cast<void (*)(void*, double, double)>(
        bir_resolve_cg_paths_symbol("CGContextAddLineToPoint"));
    auto close_path = reinterpret_cast<void (*)(void*)>(
        bir_resolve_cg_paths_symbol("CGContextClosePath"));
    if (!move_to || !line_to) return;

    const auto* pts = reinterpret_cast<const PathPoint*>(path + 1);
    move_to(ctx, pts[0].x, pts[0].y);
    for (uint32_t i = 1u; i < path->point_count; ++i) {
        line_to(ctx, pts[i].x, pts[i].y);
    }
    if (path->closed != 0u && close_path) {
        close_path(ctx);
    }
}

std::mutex g_transparency_mu;
std::unordered_map<void*, uint32_t> g_transparency_depth;

void cg_CGContextBeginTransparencyLayer(void* ctx, void*) {
    if (!ctx) return;
    if (auto save_fn = reinterpret_cast<void (*)(void*)>(
            bir_resolve_cg_symbol("CGContextSaveGState"))) {
        save_fn(ctx);
    }
    std::lock_guard<std::mutex> lk(g_transparency_mu);
    ++g_transparency_depth[ctx];
}

void cg_CGContextEndTransparencyLayer(void* ctx) {
    if (!ctx) return;
    bool should_restore = false;
    {
        std::lock_guard<std::mutex> lk(g_transparency_mu);
        auto it = g_transparency_depth.find(ctx);
        if (it != g_transparency_depth.end() && it->second > 0u) {
            --it->second;
            if (it->second == 0u) {
                g_transparency_depth.erase(it);
            }
            should_restore = true;
        }
    }
    if (should_restore) {
        if (auto restore_fn = reinterpret_cast<void (*)(void*)>(
                bir_resolve_cg_symbol("CGContextRestoreGState"))) {
            restore_fn(ctx);
        }
    }
}

void cg_CGContextSetStrokeColorWithColor(void* ctx, void* cg_color) {
    if (!ctx || !cg_color) return;
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    double a = 1.0;
    const auto* c = static_cast<const BirColorObj*>(cg_color);
    if (c->hdr.kind == 2u ||
        (c->hdr.isa && (c->hdr.isa->name == "UIColor" || c->hdr.isa->name == "CGColor"))) {
        r = static_cast<double>(c->r);
        g = static_cast<double>(c->g);
        b = static_cast<double>(c->b);
        a = static_cast<double>(c->a);
    }
    if (auto set_stroke = reinterpret_cast<void (*)(void*, double, double, double, double)>(
            bir_resolve_cg_paths_symbol("CGContextSetRGBStrokeColor"))) {
        set_stroke(ctx, r, g, b, a);
    }
}

void* cg_CGBitmapContextCreateImage(void* ctx) {
    if (!ctx) return nullptr;
    uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    uint32_t stride = 0u;
    uint32_t fill_rgba = 0u;
    if (!cg_context_get_surface(ctx, data, width, height, stride, fill_rgba)) {
        return nullptr;
    }
    if (!data || width <= 0 || height <= 0) return nullptr;

    const size_t w = static_cast<size_t>(width);
    const size_t h = static_cast<size_t>(height);
    const size_t row_bytes = w * 4u;
    if (stride < row_bytes) return nullptr;

    auto* img = new BirImageObj();
    img->hdr.isa = lookup_objc_class("UIImage");
    img->hdr.refcount = 1;
    img->hdr.kind = 0u;
    img->width = width;
    img->height = height;
    img->rgba.resize(h * row_bytes, 0u);
    for (size_t y = 0u; y < h; ++y) {
        std::memcpy(img->rgba.data() + y * row_bytes,
                    data + y * static_cast<size_t>(stride),
                    row_bytes);
    }
    return img;
}

void* cg_CGImageCreateWithImageInRect(void* raw_image, CGRect rect) {
    if (!raw_image || cg_CGRectIsNull(rect) || cg_CGRectIsEmpty(rect)) return nullptr;
    const auto* src = static_cast<const BirImageObj*>(raw_image);
    if (src->width <= 0 || src->height <= 0) return nullptr;

    const CGRect s = cg_CGRectStandardize(rect);
    const int x0 = std::max(0, static_cast<int>(std::floor(s.origin.x)));
    const int y0 = std::max(0, static_cast<int>(std::floor(s.origin.y)));
    const int x1 = std::min(src->width, static_cast<int>(std::ceil(s.origin.x + s.size.width)));
    const int y1 = std::min(src->height, static_cast<int>(std::ceil(s.origin.y + s.size.height)));
    if (x1 <= x0 || y1 <= y0) return nullptr;

    const int dst_w = x1 - x0;
    const int dst_h = y1 - y0;
    auto* dst = new BirImageObj();
    dst->hdr.isa = lookup_objc_class("UIImage");
    dst->hdr.refcount = 1;
    dst->hdr.kind = 0u;
    dst->width = dst_w;
    dst->height = dst_h;
    dst->rgba.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u, 0u);

    const size_t src_row_bytes = static_cast<size_t>(src->width) * 4u;
    const size_t dst_row_bytes = static_cast<size_t>(dst_w) * 4u;
    for (int row = 0; row < dst_h; ++row) {
        const size_t src_off = static_cast<size_t>(y0 + row) * src_row_bytes +
                               static_cast<size_t>(x0) * 4u;
        if (src_off < src->rgba.size()) {
            const size_t copy_n = std::min(dst_row_bytes, src->rgba.size() - src_off);
            std::memcpy(dst->rgba.data() + static_cast<size_t>(row) * dst_row_bytes,
                        src->rgba.data() + src_off,
                        copy_n);
        }
    }
    return dst;
}

void* cg_CGImageSourceCopyPropertiesAtIndex(void* isrc, size_t idx, void*) {
    if (!isrc) return nullptr;
    auto create_img = reinterpret_cast<void* (*)(void*, size_t, void*)>(
        bir_resolve_imageio_symbol("CGImageSourceCreateImageAtIndex"));
    auto release_img = reinterpret_cast<void (*)(void*)>(
        bir_resolve_imageio_symbol("CGImageRelease"));
    if (!create_img) return nullptr;

    void* img_ptr = create_img(isrc, idx, nullptr);
    if (!img_ptr) return nullptr;
    const auto* img = static_cast<const BirImageObj*>(img_ptr);
    const int32_t w = img->width;
    const int32_t h = img->height;
    if (release_img) {
        release_img(img_ptr);
    }

    BirDictObj* dict = nullptr;
    if (auto create_dict = reinterpret_cast<void* (*)(void*, int64_t, const void*, const void*)>(
            bir_resolve_cf_symbol("CFDictionaryCreateMutable"))) {
        dict = static_cast<BirDictObj*>(create_dict(nullptr, 0, nullptr, nullptr));
    }
    if (!dict) {
        dict = new BirDictObj();
        ObjcClass* dict_cls = lookup_objc_class("NSMutableDictionary");
        if (!dict_cls) dict_cls = lookup_objc_class("NSDictionary");
        dict->hdr.isa = dict_cls;
        dict->hdr.refcount = 1;
        dict->hdr.kind = 5u;
    }

    dict->kv["PixelWidth"] = make_nsnumber_int(w);
    dict->kv["PixelHeight"] = make_nsnumber_int(h);
    dict->kv["Orientation"] = make_nsnumber_int(1);
    dict->kv["Depth"] = make_nsnumber_int(8);
    dict->kv["DPIWidth"] = make_nsnumber_int(72);
    dict->kv["DPIHeight"] = make_nsnumber_int(72);
    return dict;
}

void* cg_CGImageSourceCreateThumbnailAtIndex(void* isrc, size_t idx, void* options) {
    if (!isrc) return nullptr;
    auto create_img = reinterpret_cast<void* (*)(void*, size_t, void*)>(
        bir_resolve_imageio_symbol("CGImageSourceCreateImageAtIndex"));
    auto release_img = reinterpret_cast<void (*)(void*)>(
        bir_resolve_imageio_symbol("CGImageRelease"));
    if (!create_img) return nullptr;

    void* img_ptr = create_img(isrc, idx, nullptr);
    if (!img_ptr) return nullptr;

    auto* src = static_cast<BirImageObj*>(img_ptr);
    if (src->width <= 0 || src->height <= 0) {
        return src;
    }

    double max_px = 0.0;
    if (options) {
        void* val = lookup_dict_value_by_cstr(options, "kCGImageSourceThumbnailMaxPixelSize");
        if (!val) val = lookup_dict_value_by_cstr(options, "ThumbnailMaxPixelSize");
        read_numeric_value(val, max_px);
    }

    const int max_dim = std::max(src->width, src->height);
    if (max_px < 1.0 || static_cast<double>(max_dim) <= max_px) {
        return src;
    }

    const double scale = max_px / static_cast<double>(max_dim);
    const int dst_w = std::max(1, static_cast<int>(std::llround(static_cast<double>(src->width) * scale)));
    const int dst_h = std::max(1, static_cast<int>(std::llround(static_cast<double>(src->height) * scale)));

    auto* thumb = new BirImageObj();
    thumb->hdr.isa = lookup_objc_class("UIImage");
    thumb->hdr.refcount = 1;
    thumb->hdr.kind = 0u;
    thumb->width = dst_w;
    thumb->height = dst_h;
    thumb->rgba.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u, 0u);

    const size_t sw = static_cast<size_t>(src->width);
    const size_t sh = static_cast<size_t>(src->height);
    const size_t expected_src = sw * sh * 4u;
    if (src->rgba.size() >= expected_src) {
        for (int y = 0; y < dst_h; ++y) {
            const double sy = (static_cast<double>(y) + 0.5) * static_cast<double>(src->height) /
                                  static_cast<double>(dst_h) -
                              0.5;
            const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, src->height - 1);
            const int y1 = std::clamp(y0 + 1, 0, src->height - 1);
            const double wy = std::clamp(sy - static_cast<double>(y0), 0.0, 1.0);

            for (int x = 0; x < dst_w; ++x) {
                const double sx = (static_cast<double>(x) + 0.5) * static_cast<double>(src->width) /
                                      static_cast<double>(dst_w) -
                                  0.5;
                const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, src->width - 1);
                const int x1 = std::clamp(x0 + 1, 0, src->width - 1);
                const double wx = std::clamp(sx - static_cast<double>(x0), 0.0, 1.0);

                const size_t p00 = (static_cast<size_t>(y0) * sw + static_cast<size_t>(x0)) * 4u;
                const size_t p10 = (static_cast<size_t>(y0) * sw + static_cast<size_t>(x1)) * 4u;
                const size_t p01 = (static_cast<size_t>(y1) * sw + static_cast<size_t>(x0)) * 4u;
                const size_t p11 = (static_cast<size_t>(y1) * sw + static_cast<size_t>(x1)) * 4u;
                const size_t dst_off =
                    (static_cast<size_t>(y) * static_cast<size_t>(dst_w) + static_cast<size_t>(x)) * 4u;

                for (size_t ch = 0u; ch < 4u; ++ch) {
                    const double top = static_cast<double>(src->rgba[p00 + ch]) * (1.0 - wx) +
                                       static_cast<double>(src->rgba[p10 + ch]) * wx;
                    const double bot = static_cast<double>(src->rgba[p01 + ch]) * (1.0 - wx) +
                                       static_cast<double>(src->rgba[p11 + ch]) * wx;
                    const int v = static_cast<int>(std::llround(top * (1.0 - wy) + bot * wy));
                    thumb->rgba[dst_off + ch] = static_cast<uint8_t>(std::clamp(v, 0, 255));
                }
            }
        }
    }

    if (release_img) {
        release_img(src);
    }
    return thumb;
}

void* cg_CGImageDestinationCreateWithData(void* cf_mutable_data,
                                          void* uti_type,
                                          size_t,
                                          void*) {
    if (!cf_mutable_data) return nullptr;
    auto* dest = static_cast<BirImageDestination*>(std::calloc(1u, sizeof(BirImageDestination)));
    if (!dest) return nullptr;

    dest->hdr.isa = nullptr;
    dest->hdr.refcount = 1;
    dest->hdr.kind = 0u;
    dest->magic = kImageDestMagic;
    dest->quality = 0.85;
    dest->target_data = cf_mutable_data;
    dest->image = nullptr;
    dest->finalized = 0u;

    const char* uti_cstr = uti_type ? nsstring_to_cstr(uti_type) : "";
    dest->is_jpeg = (ascii_contains_icase(uti_cstr, "jpeg") ||
                     ascii_contains_icase(uti_cstr, "jpg"))
                        ? 1u
                        : 0u;
    return dest;
}

void cg_CGImageDestinationAddImage(void* raw_dest, void* cg_image, void* properties) {
    if (!raw_dest || !cg_image) return;
    auto* dest = static_cast<BirImageDestination*>(raw_dest);
    if (dest->magic != kImageDestMagic || dest->finalized != 0u) return;

    if (properties) {
        double q = 0.0;
        void* val = lookup_dict_value_by_cstr(properties,
                                              "kCGImageDestinationLossyCompressionQuality");
        if (read_numeric_value(val, q)) {
            dest->quality = std::clamp(q, 0.01, 1.0);
        }
    }

    auto retain_img = reinterpret_cast<void* (*)(void*)>(
        bir_resolve_imageio_symbol("CGImageRetain"));
    auto release_img = reinterpret_cast<void (*)(void*)>(
        bir_resolve_imageio_symbol("CGImageRelease"));

    if (dest->image && release_img) {
        release_img(dest->image);
    }
    dest->image = retain_img ? retain_img(cg_image) : cg_image;
}

bool cg_CGImageDestinationFinalize(void* raw_dest) {
    if (!raw_dest) return false;
    auto* dest = static_cast<BirImageDestination*>(raw_dest);
    if (dest->magic != kImageDestMagic || dest->finalized != 0u ||
        !dest->target_data || !dest->image) {
        return false;
    }

    void* encoded_nsdata = nullptr;
    if (dest->is_jpeg != 0u) {
        if (auto jpeg_fn = reinterpret_cast<void* (*)(void*, double)>(
                bir_resolve_imageio_symbol("UIImageJPEGRepresentation"))) {
            encoded_nsdata = jpeg_fn(dest->image, dest->quality);
        }
    } else {
        if (auto png_fn = reinterpret_cast<void* (*)(void*)>(
                bir_resolve_imageio_symbol("UIImagePNGRepresentation"))) {
            encoded_nsdata = png_fn(dest->image);
        }
    }

    auto release_img = reinterpret_cast<void (*)(void*)>(
        bir_resolve_imageio_symbol("CGImageRelease"));
    if (dest->image && release_img) {
        release_img(dest->image);
    }
    dest->image = nullptr;
    dest->finalized = 1u;

    if (!encoded_nsdata) return false;

    const auto* src_data = static_cast<const BirDataObj*>(encoded_nsdata);
    auto* dst_data = static_cast<BirDataObj*>(dest->target_data);
    dst_data->bytes.assign(src_data->bytes.begin(), src_data->bytes.end());
    delete static_cast<BirDataObj*>(encoded_nsdata);
    return !dst_data->bytes.empty();
}

thread_local std::vector<void*> tl_uigraphics_stack;

void* ui_UIGraphicsGetCurrentContext() {
    if (tl_uigraphics_stack.empty()) return nullptr;
    return tl_uigraphics_stack.back();
}

// ============================================================================
// 3. Authentic iOS Framework Extern NSString* & UIFontWeight* Globals
// ============================================================================

std::mutex g_const_nsstring_mu;

void* resolve_const_nsstring(void*& slot, const char* literal) {
    std::lock_guard<std::mutex> lk(g_const_nsstring_mu);
    ObjcClass* str_cls = lookup_objc_class("NSString");
    if (!slot) {
        slot = make_live_nsstring(literal, true);
    } else if (str_cls) {
        auto* s = static_cast<BirStringObj*>(slot);
        if (!s->hdr.isa) {
            s->hdr.isa = str_cls;
        }
    }
    return &slot;
}

// Foundation constants
void* g_NSCocoaErrorDomain = nullptr;
void* g_NSLocalizedDescriptionKey = nullptr;
void* g_NSURLFileSizeKey = nullptr;
void* g_NSURLContentAccessDateKey = nullptr;
void* g_NSURLTotalFileAllocatedSizeKey = nullptr;

// UIKit constants
void* g_UIApplicationDidEnterBackgroundNotification = nullptr;
void* g_UIApplicationWillEnterForegroundNotification = nullptr;
void* g_UIApplicationDidBecomeActiveNotification = nullptr;
void* g_UICollectionElementKindSectionHeader = nullptr;
void* g_UICollectionElementKindSectionFooter = nullptr;
void* g_UIImagePickerControllerOriginalImage = nullptr;
void* g_UIFontTextStyleBody = nullptr;
void* g_UIFontDescriptorFeatureSettingsAttribute = nullptr;
void* g_UIFontDescriptorTraitsAttribute = nullptr;
void* g_UIFontFeatureSelectorIdentifierKey = nullptr;
void* g_UIFontFeatureTypeIdentifierKey = nullptr;
void* g_UIFontDescriptorSystemDesignDefault = nullptr;
void* g_UIFontDescriptorSystemDesignMonospaced = nullptr;
void* g_UIFontDescriptorSystemDesignRounded = nullptr;
void* g_UIFontDescriptorSystemDesignSerif = nullptr;

// AVFoundation constants
void* g_AVMediaTypeVideo = nullptr;
void* g_AVLayerVideoGravityResizeAspectFill = nullptr;
void* g_AVMetadataObjectTypeQRCode = nullptr;

// CoreImage constants
void* g_CIDetectorTypeQRCode = nullptr;
void* g_CIDetectorAccuracy = nullptr;
void* g_CIDetectorAccuracyHigh = nullptr;

// NetworkExtension constants
void* g_NEVPNConfigurationChangeNotification = nullptr;
void* g_NEVPNStatusDidChangeNotification = nullptr;

// UIKit UIFontWeight CGFloat (double) constants
double g_UIFontWeightRegular = 0.0;
double g_UIFontWeightMedium = 0.23;
double g_UIFontWeightSemibold = 0.3;
double g_UIFontWeightBold = 0.4;
double g_UIFontWeightThin = -0.6;
double g_UIFontWeightLight = -0.4;
double g_UIFontWeightHeavy = 0.56;
double g_UIFontWidthCondensed = -0.2;
double g_UIFontWidthCompressed = -0.3;
double g_UIFontWidthExpanded = 0.2;
double g_UIFontWeightTrait = 0.0;
double g_UIFontWidthTrait = 0.0;

// ============================================================================
// 4. Symbol Dispatch
// ============================================================================

void* resolve_exact(const char* s) {
    // Compiler-RT & C++ ABI essentials
    if (std::strcmp(s, "__chkstk_darwin") == 0) {
#if defined(__linux__) && defined(__aarch64__)
        return reinterpret_cast<void*>(bir_chkstk_darwin);
#else
        return reinterpret_cast<void*>(bir_chkstk_darwin_host_stub);
#endif
    }
    if (std::strcmp(s, "__stack_chk_guard") == 0) return get_stack_chk_guard_ptr();
    if (std::strcmp(s, "__stack_chk_fail") == 0) return reinterpret_cast<void*>(bir_stack_chk_fail);

    if (std::strcmp(s, "_Znwm") == 0) return reinterpret_cast<void*>(bir_operator_new);
    if (std::strcmp(s, "_ZdlPv") == 0) return reinterpret_cast<void*>(bir_operator_delete);
    if (std::strcmp(s, "_Znam") == 0) return reinterpret_cast<void*>(bir_operator_new_array);
    if (std::strcmp(s, "_ZdaPv") == 0) return reinterpret_cast<void*>(bir_operator_delete_array);

    if (std::strcmp(s, "__udivti3") == 0) return reinterpret_cast<void*>(bir_udivti3);
    if (std::strcmp(s, "__umodti3") == 0) return reinterpret_cast<void*>(bir_umodti3);
    if (std::strcmp(s, "__divti3") == 0) return reinterpret_cast<void*>(bir_divti3);
    if (std::strcmp(s, "__modti3") == 0) return reinterpret_cast<void*>(bir_modti3);

    if (std::strcmp(s, "_availability_version_check") == 0)
        return reinterpret_cast<void*>(bir_availability_version_check);
    if (std::strcmp(s, "SecRandomCopyBytes") == 0)
        return reinterpret_cast<void*>(bir_SecRandomCopyBytes);
    if (std::strcmp(s, "AudioServicesDisposeSystemSoundID") == 0)
        return reinterpret_cast<void*>(bir_AudioServicesDisposeSystemSoundID);
    if (std::strcmp(s, "CFDataCreateMutable") == 0)
        return reinterpret_cast<void*>(bir_CFDataCreateMutable);

    // CoreGraphics Geometry helpers
    if (std::strcmp(s, "CGRectGetWidth") == 0) return reinterpret_cast<void*>(cg_CGRectGetWidth);
    if (std::strcmp(s, "CGRectGetHeight") == 0) return reinterpret_cast<void*>(cg_CGRectGetHeight);
    if (std::strcmp(s, "CGRectGetMinX") == 0) return reinterpret_cast<void*>(cg_CGRectGetMinX);
    if (std::strcmp(s, "CGRectGetMinY") == 0) return reinterpret_cast<void*>(cg_CGRectGetMinY);
    if (std::strcmp(s, "CGRectGetMaxX") == 0) return reinterpret_cast<void*>(cg_CGRectGetMaxX);
    if (std::strcmp(s, "CGRectGetMaxY") == 0) return reinterpret_cast<void*>(cg_CGRectGetMaxY);
    if (std::strcmp(s, "CGRectEqualToRect") == 0) return reinterpret_cast<void*>(cg_CGRectEqualToRect);
    if (std::strcmp(s, "CGRectOffset") == 0) return reinterpret_cast<void*>(cg_CGRectOffset);
    if (std::strcmp(s, "CGRectStandardize") == 0) return reinterpret_cast<void*>(cg_CGRectStandardize);
    if (std::strcmp(s, "CGRectIsEmpty") == 0) return reinterpret_cast<void*>(cg_CGRectIsEmpty);
    if (std::strcmp(s, "CGRectIsNull") == 0) return reinterpret_cast<void*>(cg_CGRectIsNull);

    // CoreGraphics Paths, Context & ImageIO helpers
    if (std::strcmp(s, "CGPathCreateWithRoundedRect") == 0)
        return reinterpret_cast<void*>(cg_CGPathCreateWithRoundedRect);
    if (std::strcmp(s, "CGContextAddPath") == 0)
        return reinterpret_cast<void*>(cg_CGContextAddPath);
    if (std::strcmp(s, "CGContextBeginTransparencyLayer") == 0)
        return reinterpret_cast<void*>(cg_CGContextBeginTransparencyLayer);
    if (std::strcmp(s, "CGContextEndTransparencyLayer") == 0)
        return reinterpret_cast<void*>(cg_CGContextEndTransparencyLayer);
    if (std::strcmp(s, "CGContextSetStrokeColorWithColor") == 0)
        return reinterpret_cast<void*>(cg_CGContextSetStrokeColorWithColor);
    if (std::strcmp(s, "CGBitmapContextCreateImage") == 0)
        return reinterpret_cast<void*>(cg_CGBitmapContextCreateImage);
    if (std::strcmp(s, "CGImageCreateWithImageInRect") == 0)
        return reinterpret_cast<void*>(cg_CGImageCreateWithImageInRect);
    if (std::strcmp(s, "CGImageSourceCopyPropertiesAtIndex") == 0)
        return reinterpret_cast<void*>(cg_CGImageSourceCopyPropertiesAtIndex);
    if (std::strcmp(s, "CGImageSourceCreateThumbnailAtIndex") == 0)
        return reinterpret_cast<void*>(cg_CGImageSourceCreateThumbnailAtIndex);
    if (std::strcmp(s, "CGImageDestinationCreateWithData") == 0)
        return reinterpret_cast<void*>(cg_CGImageDestinationCreateWithData);
    if (std::strcmp(s, "CGImageDestinationAddImage") == 0)
        return reinterpret_cast<void*>(cg_CGImageDestinationAddImage);
    if (std::strcmp(s, "CGImageDestinationFinalize") == 0)
        return reinterpret_cast<void*>(cg_CGImageDestinationFinalize);
    if (std::strcmp(s, "UIGraphicsGetCurrentContext") == 0)
        return reinterpret_cast<void*>(ui_UIGraphicsGetCurrentContext);

    // Authentic iOS Framework Extern NSString* Constants (&g_const_ptr)
    if (std::strcmp(s, "NSCocoaErrorDomain") == 0)
        return resolve_const_nsstring(g_NSCocoaErrorDomain, "NSCocoaErrorDomain");
    if (std::strcmp(s, "NSLocalizedDescriptionKey") == 0)
        return resolve_const_nsstring(g_NSLocalizedDescriptionKey, "NSLocalizedDescription");
    if (std::strcmp(s, "NSURLFileSizeKey") == 0)
        return resolve_const_nsstring(g_NSURLFileSizeKey, "NSURLFileSizeKey");
    if (std::strcmp(s, "NSURLContentAccessDateKey") == 0)
        return resolve_const_nsstring(g_NSURLContentAccessDateKey, "NSURLContentAccessDateKey");
    if (std::strcmp(s, "NSURLTotalFileAllocatedSizeKey") == 0)
        return resolve_const_nsstring(g_NSURLTotalFileAllocatedSizeKey,
                                      "NSURLTotalFileAllocatedSizeKey");

    if (std::strcmp(s, "UIApplicationDidEnterBackgroundNotification") == 0)
        return resolve_const_nsstring(g_UIApplicationDidEnterBackgroundNotification,
                                      "UIApplicationDidEnterBackgroundNotification");
    if (std::strcmp(s, "UIApplicationWillEnterForegroundNotification") == 0)
        return resolve_const_nsstring(g_UIApplicationWillEnterForegroundNotification,
                                      "UIApplicationWillEnterForegroundNotification");
    if (std::strcmp(s, "UIApplicationDidBecomeActiveNotification") == 0)
        return resolve_const_nsstring(g_UIApplicationDidBecomeActiveNotification,
                                      "UIApplicationDidBecomeActiveNotification");
    if (std::strcmp(s, "UICollectionElementKindSectionHeader") == 0)
        return resolve_const_nsstring(g_UICollectionElementKindSectionHeader,
                                      "UICollectionElementKindSectionHeader");
    if (std::strcmp(s, "UICollectionElementKindSectionFooter") == 0)
        return resolve_const_nsstring(g_UICollectionElementKindSectionFooter,
                                      "UICollectionElementKindSectionFooter");
    if (std::strcmp(s, "UIImagePickerControllerOriginalImage") == 0)
        return resolve_const_nsstring(g_UIImagePickerControllerOriginalImage,
                                      "UIImagePickerControllerOriginalImage");

    if (std::strcmp(s, "AVMediaTypeVideo") == 0)
        return resolve_const_nsstring(g_AVMediaTypeVideo, "vide");
    if (std::strcmp(s, "AVLayerVideoGravityResizeAspectFill") == 0)
        return resolve_const_nsstring(g_AVLayerVideoGravityResizeAspectFill,
                                      "AVLayerVideoGravityResizeAspectFill");
    if (std::strcmp(s, "AVMetadataObjectTypeQRCode") == 0)
        return resolve_const_nsstring(g_AVMetadataObjectTypeQRCode, "org.iso.QRCode");

    if (std::strcmp(s, "CIDetectorTypeQRCode") == 0)
        return resolve_const_nsstring(g_CIDetectorTypeQRCode, "CIDetectorTypeQRCode");
    if (std::strcmp(s, "CIDetectorAccuracy") == 0)
        return resolve_const_nsstring(g_CIDetectorAccuracy, "CIDetectorAccuracy");
    if (std::strcmp(s, "CIDetectorAccuracyHigh") == 0)
        return resolve_const_nsstring(g_CIDetectorAccuracyHigh, "CIDetectorAccuracyHigh");

    if (std::strcmp(s, "NEVPNConfigurationChangeNotification") == 0)
        return resolve_const_nsstring(g_NEVPNConfigurationChangeNotification,
                                      "com.apple.networkextension.app-configuration-changed");
    if (std::strcmp(s, "NEVPNStatusDidChangeNotification") == 0)
        return resolve_const_nsstring(g_NEVPNStatusDidChangeNotification,
                                      "com.apple.networkextension.statuschanged");

    // UIFontWeight double constants
    if (std::strcmp(s, "UIFontWeightRegular") == 0) return &g_UIFontWeightRegular;
    if (std::strcmp(s, "UIFontWeightMedium") == 0) return &g_UIFontWeightMedium;
    if (std::strcmp(s, "UIFontWeightSemibold") == 0) return &g_UIFontWeightSemibold;
    if (std::strcmp(s, "UIFontWeightBold") == 0) return &g_UIFontWeightBold;
    if (std::strcmp(s, "UIFontWeightThin") == 0) return &g_UIFontWeightThin;
    if (std::strcmp(s, "UIFontWeightLight") == 0) return &g_UIFontWeightLight;
    if (std::strcmp(s, "UIFontWeightHeavy") == 0) return &g_UIFontWeightHeavy;
    if (std::strcmp(s, "UIFontWidthCondensed") == 0) return &g_UIFontWidthCondensed;
    if (std::strcmp(s, "UIFontWidthCompressed") == 0) return &g_UIFontWidthCompressed;
    if (std::strcmp(s, "UIFontWidthExpanded") == 0) return &g_UIFontWidthExpanded;
    if (std::strcmp(s, "UIFontWeightTrait") == 0) return &g_UIFontWeightTrait;
    if (std::strcmp(s, "UIFontWidthTrait") == 0) return &g_UIFontWidthTrait;
    if (std::strcmp(s, "UIFontTextStyleBody") == 0)
        return resolve_const_nsstring(g_UIFontTextStyleBody, "UIFontTextStyleBody");
    if (std::strcmp(s, "UIFontDescriptorFeatureSettingsAttribute") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorFeatureSettingsAttribute,
                                      "UIFontDescriptorFeatureSettingsAttribute");
    if (std::strcmp(s, "UIFontDescriptorTraitsAttribute") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorTraitsAttribute,
                                      "UIFontDescriptorTraitsAttribute");
    if (std::strcmp(s, "UIFontFeatureSelectorIdentifierKey") == 0)
        return resolve_const_nsstring(g_UIFontFeatureSelectorIdentifierKey,
                                      "UIFontFeatureSelectorIdentifierKey");
    if (std::strcmp(s, "UIFontFeatureTypeIdentifierKey") == 0)
        return resolve_const_nsstring(g_UIFontFeatureTypeIdentifierKey,
                                      "UIFontFeatureTypeIdentifierKey");
    if (std::strcmp(s, "UIFontDescriptorSystemDesignDefault") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorSystemDesignDefault,
                                      "UIFontDescriptorSystemDesignDefault");
    if (std::strcmp(s, "UIFontDescriptorSystemDesignMonospaced") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorSystemDesignMonospaced,
                                      "UIFontDescriptorSystemDesignMonospaced");
    if (std::strcmp(s, "UIFontDescriptorSystemDesignRounded") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorSystemDesignRounded,
                                      "UIFontDescriptorSystemDesignRounded");
    if (std::strcmp(s, "UIFontDescriptorSystemDesignSerif") == 0)
        return resolve_const_nsstring(g_UIFontDescriptorSystemDesignSerif,
                                      "UIFontDescriptorSystemDesignSerif");

    return nullptr;
}

} // namespace
} // namespace bir

extern "C" void* bir_resolve_compilerrt_and_consts_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;
    if (void* p = bir::resolve_exact(sym)) return p;
    if (sym[0] == '_') return bir::resolve_exact(sym + 1);
    return nullptr;
}
