// 洁净室 SwiftUI -> UIKit 视图树桥接 + $s7SwiftUI 符号解析：
// 注册 ObjC UIHostingController / _UIHostingView，提供 SwiftUI 基础视图构造器
// （Text / Color / Image / Stack）、视图修饰符（padding / cornerRadius / opacity /
// foregroundColor / frame）以及 SwiftUI mangled 符号的静态表 + 结构模式回退解析。
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// 第一部分：ObjC 类查找与 SwiftUI 桥接类
// ============================================================================

using ObjcGetClassFn = void* (*)(const char*);

ObjcClass* swiftui_objc_get_class(const char* name) {
    if (!name) return nullptr;
    static ObjcGetClassFn fn = nullptr;
    if (!fn) fn = reinterpret_cast<ObjcGetClassFn>(bir_resolve_objc_symbol("objc_getClass"));
    if (!fn) return nullptr;
    return static_cast<ObjcClass*>(fn(name));
}

ObjcClass* swiftui_ensure_class_recursive(const char* name, const char* super_name) {
    if (!name) return nullptr;
    if (ObjcClass* existing = swiftui_objc_get_class(name)) return existing;
    ObjcClass* super = nullptr;
    if (super_name) super = swiftui_ensure_class_recursive(super_name, nullptr);
    return objc_register_builtin_class(name, super);
}

ObjcClass* swiftui_ensure_class(const char* name) {
    if (!name) return nullptr;
    if (ObjcClass* existing = swiftui_objc_get_class(name)) return existing;
    if (strcmp(name, "NSObject") == 0) return objc_register_builtin_class("NSObject", nullptr);
    if (strcmp(name, "UIResponder") == 0) return swiftui_ensure_class_recursive("UIResponder", "NSObject");
    if (strcmp(name, "UIView") == 0) return swiftui_ensure_class_recursive("UIView", "UIResponder");
    if (strcmp(name, "UIViewController") == 0) return swiftui_ensure_class_recursive("UIViewController", "UIResponder");
    if (strcmp(name, "UILabel") == 0 || strcmp(name, "UIImageView") == 0)
        return swiftui_ensure_class_recursive(name, "UIView");
    return swiftui_ensure_class_recursive(name, "NSObject");
}

// 与 uikit.cc 的 ViewControllerObj 布局严格一致（hdr + view + loaded）
struct HostingControllerObj {
    ObjcObject hdr;
    BirViewObj* view = nullptr;
    bool loaded = false;
};

ObjcClass* g_uihosting_controller_class = nullptr;
ObjcClass* g_uihosting_view_class = nullptr;

BirViewObj* swiftui_alloc_hosting_view(ObjcClass* cls) {
    if (!cls) return nullptr;
    auto* v = new BirViewObj();
    v->hdr.isa = cls;
    v->hdr.kind = 3;
    return v;
}

void* swiftui_imp_hc_alloc(void* cls_ptr, const char*) {
    if (!cls_ptr) return nullptr;
    auto* vc = new HostingControllerObj();
    vc->hdr.isa = static_cast<ObjcClass*>(cls_ptr);
    return vc;
}

void* swiftui_imp_hc_init_with_root_view(void* self, const char*, void* root_view) {
    if (!self) return nullptr;
    auto* vc = static_cast<HostingControllerObj*>(self);
    vc->view = static_cast<BirViewObj*>(root_view);
    return self;
}

void* swiftui_imp_hc_view(void* self, const char*) {
    if (!self) return nullptr;
    auto* vc = static_cast<HostingControllerObj*>(self);
    if (!vc->view) {
        if (g_uihosting_view_class) {
            vc->view = swiftui_alloc_hosting_view(g_uihosting_view_class);
        } else if (ObjcClass* view_cls = swiftui_ensure_class("UIView")) {
            vc->view = static_cast<BirViewObj*>(objc_alloc_object(view_cls));
        }
    }
    vc->loaded = true;
    return vc->view;
}

void* swiftui_imp_hosting_view_alloc(void* cls_ptr, const char*) {
    if (!cls_ptr) return nullptr;
    return swiftui_alloc_hosting_view(static_cast<ObjcClass*>(cls_ptr));
}

void* swiftui_imp_hosting_view_init_with_frame(void* self, const char*, double x, double y, double w, double h) {
    if (self) static_cast<BirViewObj*>(self)->frame = {x, y, w, h};
    return self;
}

// ============================================================================
// 第二部分：SwiftUI 基础视图 / 颜色值 / 跟踪表
// ============================================================================

// Swift 小对象值布局：{metadata, r, g, b, a}（40 字节）
struct SwiftUIColorValue {
    const void* metadata;
    double r;
    double g;
    double b;
    double a;
};

alignas(64) uint64_t g_swiftui_color_metadata[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};

SwiftUIColorValue g_swiftui_color_black{&g_swiftui_color_metadata[0], 0.0, 0.0, 0.0, 1.0};
SwiftUIColorValue g_swiftui_color_blue{&g_swiftui_color_metadata[0], 0.0, 0.47843137254901963, 1.0, 1.0};
SwiftUIColorValue g_swiftui_color_red{&g_swiftui_color_metadata[0], 1.0, 0.0, 0.0, 1.0};
SwiftUIColorValue g_swiftui_color_green{&g_swiftui_color_metadata[0], 0.0, 0.7803921568627451, 0.0, 1.0};
SwiftUIColorValue g_swiftui_color_white{&g_swiftui_color_metadata[0], 1.0, 1.0, 1.0, 1.0};
SwiftUIColorValue g_swiftui_color_gray{&g_swiftui_color_metadata[0], 0.5568627450980392, 0.5568627450980392, 0.5568627450980392, 1.0};
SwiftUIColorValue g_swiftui_color_clear{&g_swiftui_color_metadata[0], 0.0, 0.0, 0.0, 0.0};
SwiftUIColorValue g_swiftui_color_primary{&g_swiftui_color_metadata[0], 1.0, 1.0, 1.0, 1.0};
SwiftUIColorValue g_swiftui_color_secondary{&g_swiftui_color_metadata[0], 0.6, 0.6, 0.6, 1.0};
SwiftUIColorValue g_swiftui_color_accent{&g_swiftui_color_metadata[0], 0.0, 0.47843137254901963, 1.0, 1.0};

// Color 静态属性 getter（Swift 静态 var getter 返回稳定颜色值指针）
void* swiftui_color_get_black() { return &g_swiftui_color_black; }
void* swiftui_color_get_blue() { return &g_swiftui_color_blue; }
void* swiftui_color_get_red() { return &g_swiftui_color_red; }
void* swiftui_color_get_green() { return &g_swiftui_color_green; }
void* swiftui_color_get_white() { return &g_swiftui_color_white; }
void* swiftui_color_get_gray() { return &g_swiftui_color_gray; }
void* swiftui_color_get_clear() { return &g_swiftui_color_clear; }
void* swiftui_color_get_primary() { return &g_swiftui_color_primary; }
void* swiftui_color_get_secondary() { return &g_swiftui_color_secondary; }
void* swiftui_color_get_accent() { return &g_swiftui_color_accent; }

// 通用 View modifier 恒等 thunk：返回第一个参数 x0 不变
void* swiftui_view_modifier_identity_thunk(void* x0) { return x0; }

std::vector<BirViewObj*> g_swiftui_tracked_views;

double swiftui_clamp_unit(double v) {
    if (!(v >= 0.0)) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

uint32_t swiftui_scale_alpha(uint32_t color, double factor) {
    const uint32_t a = (color >> 24) & 0xFFu;
    double scaled = static_cast<double>(a) * factor;
    if (!(scaled > 0.0)) scaled = 0.0;
    if (scaled > 255.0) scaled = 255.0;
    uint32_t na = static_cast<uint32_t>(scaled + 0.5);
    if (na > 255u) na = 255u;
    return (color & 0x00FFFFFFu) | (na << 24);
}

// ============================================================================
// 第三部分：SwiftUI 符号解析静态表与缓存
// ============================================================================

struct SwiftUIBlock {
    alignas(64) uint64_t words[8] = {};
};

// 具体符号的静态类型描述符（首字 0x200 = struct kind）
alignas(64) uint64_t g_swiftui_desc_color_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_text_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_vstack_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_hstack_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_image_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_button_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_list_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_scrollview_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_anyview_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_binding_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
alignas(64) uint64_t g_swiftui_desc_state_vn[8] = {0x200u, 0, 0, 0, 0, 0, 0, 0};
// UIHostingController 类元数据描述符（首字 0x0 = class kind）
alignas(64) uint64_t g_swiftui_desc_hosting_cm[8] = {0, 0, 0, 0, 0, 0, 0, 0};

struct SwiftUIBlockCache {
    std::mutex mu;
    std::unordered_map<std::string, void*> blocks;
};

SwiftUIBlockCache& swiftui_block_cache() {
    static SwiftUIBlockCache cache;
    return cache;
}

void* swiftui_cached_block(const std::string& key, uint64_t first_word) {
    SwiftUIBlockCache& cache = swiftui_block_cache();
    std::lock_guard<std::mutex> lock(cache.mu);
    auto it = cache.blocks.find(key);
    if (it != cache.blocks.end()) return it->second;
    auto* block = new SwiftUIBlock{};
    block->words[0] = first_word;
    void* ptr = static_cast<void*>(block);
    cache.blocks.emplace(key, ptr);
    return ptr;
}

bool swiftui_ends_with(const std::string& s, const char* suffix) {
    if (!suffix) return false;
    const size_t n = strlen(suffix);
    if (n == 0 || s.size() < n) return false;
    return s.compare(s.size() - n, n, suffix) == 0;
}

} // namespace

// ============================================================================
// 第四部分：公开桥接 API
// ============================================================================

void register_swiftui_bridge_classes() {
    ObjcClass* vc_cls = swiftui_ensure_class("UIViewController");
    ObjcClass* view_cls = swiftui_ensure_class("UIView");

    const size_t hc_extra = sizeof(HostingControllerObj) > sizeof(ObjcObject)
                                ? sizeof(HostingControllerObj) - sizeof(ObjcObject)
                                : 0;
    ObjcClass* hc = objc_register_builtin_class("UIHostingController", vc_cls, hc_extra);
    if (hc->extra_bytes < hc_extra) hc->extra_bytes = hc_extra;
    g_uihosting_controller_class = hc;
    objc_add_class_method(hc, "alloc", reinterpret_cast<void*>(swiftui_imp_hc_alloc));
    objc_add_instance_method(hc, "initWithRootView:", reinterpret_cast<void*>(swiftui_imp_hc_init_with_root_view));
    objc_add_instance_method(hc, "view", reinterpret_cast<void*>(swiftui_imp_hc_view));

    const size_t hv_extra = sizeof(BirViewObj) > sizeof(ObjcObject)
                                ? sizeof(BirViewObj) - sizeof(ObjcObject)
                                : 0;
    ObjcClass* hv = objc_register_builtin_class("_UIHostingView", view_cls, hv_extra);
    if (hv->extra_bytes < hv_extra) hv->extra_bytes = hv_extra;
    g_uihosting_view_class = hv;
    objc_add_class_method(hv, "alloc", reinterpret_cast<void*>(swiftui_imp_hosting_view_alloc));
    objc_add_class_method(hv, "new", reinterpret_cast<void*>(swiftui_imp_hosting_view_alloc));
    objc_add_instance_method(hv, "initWithFrame:", reinterpret_cast<void*>(swiftui_imp_hosting_view_init_with_frame));
}

void* swiftui_make_text(const char* utf8) {
    ObjcClass* cls = swiftui_ensure_class("UILabel");
    if (!cls) return nullptr;
    void* raw = objc_alloc_object(cls);
    if (!raw) return nullptr;
    auto* v = static_cast<BirViewObj*>(raw);
    v->text = utf8 ? utf8 : "";
    double width = static_cast<double>(v->text.size()) * 12.0 + 16.0;
    if (width < 32.0) width = 32.0;
    v->frame = {0.0, 0.0, width, 32.0};
    g_swiftui_tracked_views.push_back(v);
    return v;
}

void* swiftui_make_color(double r, double g, double b, double a) {
    auto* c = new SwiftUIColorValue{};
    c->metadata = &g_swiftui_color_metadata[0];
    c->r = swiftui_clamp_unit(r);
    c->g = swiftui_clamp_unit(g);
    c->b = swiftui_clamp_unit(b);
    c->a = swiftui_clamp_unit(a);
    return c;
}

void* swiftui_make_image(const char* system_name) {
    ObjcClass* cls = swiftui_ensure_class("UIImageView");
    if (!cls) return nullptr;
    void* raw = objc_alloc_object(cls);
    if (!raw) return nullptr;
    auto* v = static_cast<BirViewObj*>(raw);
    v->text = system_name ? system_name : "";
    v->frame = {0.0, 0.0, 64.0, 64.0};
    g_swiftui_tracked_views.push_back(v);
    return v;
}

void* swiftui_make_stack(bool vertical, void* child_a, void* child_b) {
    ObjcClass* cls = swiftui_ensure_class("UIView");
    if (!cls) return nullptr;
    void* raw = objc_alloc_object(cls);
    if (!raw) return nullptr;
    auto* container = static_cast<BirViewObj*>(raw);
    if (child_a) container->subviews.push_back(static_cast<BirViewObj*>(child_a));
    if (child_b) container->subviews.push_back(static_cast<BirViewObj*>(child_b));

    const double spacing = 8.0;
    double cursor = 0.0;
    double cross = 0.0;
    const size_t n = container->subviews.size();
    for (size_t i = 0; i < n; ++i) {
        BirViewObj* child = container->subviews[i];
        if (!child) continue;
        if (vertical) {
            child->frame.x = 0.0;
            child->frame.y = cursor;
            cursor += child->frame.h;
            if (child->frame.w > cross) cross = child->frame.w;
        } else {
            child->frame.y = 0.0;
            child->frame.x = cursor;
            cursor += child->frame.w;
            if (child->frame.h > cross) cross = child->frame.h;
        }
        if (i + 1 < n) cursor += spacing;
    }
    if (vertical) {
        container->frame = {0.0, 0.0, cross, cursor};
    } else {
        container->frame = {0.0, 0.0, cursor, cross};
    }
    g_swiftui_tracked_views.push_back(container);
    return container;
}

void swiftui_apply_modifier(void* view, const char* modifier, double v1, double v2) {
    if (!view || !modifier) return;
    auto* v = static_cast<BirViewObj*>(view);
    if (strcmp(modifier, "padding") == 0) {
        v->frame.x -= v1;
        v->frame.y -= v1;
        v->frame.w += 2.0 * v1;
        v->frame.h += 2.0 * v1;
    } else if (strcmp(modifier, "cornerRadius") == 0) {
        v->corner_radius = static_cast<float>(v1);
    } else if (strcmp(modifier, "opacity") == 0) {
        const double f = swiftui_clamp_unit(v1);
        v->bg_rgba = swiftui_scale_alpha(v->bg_rgba, f);
        v->text_rgba = swiftui_scale_alpha(v->text_rgba, f);
    } else if (strcmp(modifier, "foregroundColor") == 0) {
        // v1 为打包 RGBA（0xRRGGBBAA），写入 text_rgba
        uint32_t packed = 0;
        if (v1 >= 4294967295.0) {
            packed = 0xFFFFFFFFu;
        } else if (v1 > 0.0) {
            packed = static_cast<uint32_t>(v1);
        }
        v->text_rgba = packed;
    } else if (strcmp(modifier, "frame") == 0) {
        if (v1 > 0.0) v->frame.w = v1;
        if (v2 > 0.0) v->frame.h = v2;
    }
    // 未知修饰符：安全空操作
}

int swiftui_view_count() { return static_cast<int>(g_swiftui_tracked_views.size()); }

void swiftui_reset() { g_swiftui_tracked_views.clear(); }

} // namespace bir

// ============================================================================
// 第五部分：$s7SwiftUI mangled 符号解析
// ============================================================================

extern "C" void* bir_resolve_swiftui_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;

    // 可选单个前导 '_' 剥离
    const char* s = sym;
    if (s[0] == '_') ++s;
    if (!s[0]) return nullptr;

    // 仅处理 "$s7SwiftUI..." 或 "7SwiftUI..."
    const char* rest = nullptr;
    if (strncmp(s, "$s7SwiftUI", 10) == 0) {
        rest = s + 10;
    } else if (strncmp(s, "7SwiftUI", 8) == 0) {
        rest = s + 8;
    } else {
        return nullptr;
    }
    if (!rest[0]) return nullptr;

    const std::string key(rest);

    // ---- 具体符号表（优先于结构模式回退） ----
    using namespace bir;
    if (key == "5ColorV5blackACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_black);
    if (key == "5ColorV4blueACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_blue);
    if (key == "5ColorV3redACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_red);
    if (key == "5ColorV5greenACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_green);
    if (key == "5ColorV5whiteACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_white);
    if (key == "5ColorV4grayACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_gray);
    if (key == "5ColorV5clearACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_clear);
    if (key == "5ColorV7primaryACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_primary);
    if (key == "5ColorV9secondaryACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_secondary);
    if (key == "5ColorV11accentColorACvgZ") return reinterpret_cast<void*>(&swiftui_color_get_accent);

    if (key == "5ColorVN") return static_cast<void*>(g_swiftui_desc_color_vn);
    if (key == "4TextVN") return static_cast<void*>(g_swiftui_desc_text_vn);
    if (key == "8VStackVN") return static_cast<void*>(g_swiftui_desc_vstack_vn);
    if (key == "8HStackVN") return static_cast<void*>(g_swiftui_desc_hstack_vn);
    if (key == "5ImageVN") return static_cast<void*>(g_swiftui_desc_image_vn);
    if (key == "6ButtonVN") return static_cast<void*>(g_swiftui_desc_button_vn);
    if (key == "4ListVN") return static_cast<void*>(g_swiftui_desc_list_vn);
    if (key == "10ScrollViewVN") return static_cast<void*>(g_swiftui_desc_scrollview_vn);
    if (key == "11AnyViewVN") return static_cast<void*>(g_swiftui_desc_anyview_vn);
    if (key == "7BindingVN") return static_cast<void*>(g_swiftui_desc_binding_vn);
    if (key == "5StateVN") return static_cast<void*>(g_swiftui_desc_state_vn);

    if (key == "4TextVMa" || key == "5ColorVMa" || key == "8VStackVMa" ||
        key == "8HStackVMa" || key == "5ImageVMa") {
        return swiftui_cached_block(key, 0x200u);
    }

    if (key == "19UIHostingControllerC") {
        if (!g_uihosting_controller_class) register_swiftui_bridge_classes();
        return static_cast<void*>(g_uihosting_controller_class);
    }
    if (key == "19UIHostingControllerCM") return static_cast<void*>(g_swiftui_desc_hosting_cm);
    if (key == "19UIHostingControllerCMa") return swiftui_cached_block(key, 0x0u);

    // ---- 结构模式回退 ----
    if (key.find("4ViewPAAE") != std::string::npos) {
        return reinterpret_cast<void*>(&swiftui_view_modifier_identity_thunk);
    }

    if (key.find("19UIHostingControllerC") != std::string::npos) {
        if (swiftui_ends_with(key, "CM")) return static_cast<void*>(g_swiftui_desc_hosting_cm);
        if (swiftui_ends_with(key, "Ma") || swiftui_ends_with(key, "Mf") ||
            swiftui_ends_with(key, "Mm") || swiftui_ends_with(key, "Mn")) {
            return swiftui_cached_block(key, 0x0u);
        }
        if (!g_uihosting_controller_class) register_swiftui_bridge_classes();
        return static_cast<void*>(g_uihosting_controller_class);
    }

    if (swiftui_ends_with(key, "Ma") || swiftui_ends_with(key, "Mf") ||
        swiftui_ends_with(key, "Mm") || swiftui_ends_with(key, "Mn")) {
        const bool is_class_kind = key.size() >= 3 && key[key.size() - 3] == 'C';
        return swiftui_cached_block(key, is_class_kind ? 0x0u : 0x200u);
    }
    if (swiftui_ends_with(key, "WV")) return swiftui_cached_block(key, 0u);
    if (swiftui_ends_with(key, "WP") || swiftui_ends_with(key, "Mc")) return swiftui_cached_block(key, 0u);
    if (swiftui_ends_with(key, "VN")) return swiftui_cached_block(key, 0x200u);
    if (swiftui_ends_with(key, "N") && key.find('V') != std::string::npos) {
        return swiftui_cached_block(key, 0x200u);
    }

    return nullptr;
}