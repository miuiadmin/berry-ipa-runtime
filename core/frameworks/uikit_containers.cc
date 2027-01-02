// UIKit 容器与基础交互控件洁净室实现：
// UITabBarItem / UITabBarController（多子控制器切换 + 根视图热替换 + viewDidLoad 触发）、
// UICollectionViewFlowLayout / UICollectionViewCell / UICollectionView（真实多列网格排版 + 复用池 + 点击选中路由）、
// UISegmentedControl / UISlider（[min, max] 边界钳位）/ UIProgressView（[0.0, 1.0] 边界钳位）。
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {

namespace {

constexpr uint32_t make_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFFu) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

constexpr uint32_t kCollectionBgRgba    = make_rgba(0x0F, 0x17, 0x2A, 0xFF); // Slate-900
constexpr uint32_t kCellBgRgba          = make_rgba(0x1E, 0x29, 0x3B, 0xFF); // Slate-800
constexpr uint32_t kSegTrackRgba        = make_rgba(0x1E, 0x29, 0x3B, 0xFF);
constexpr uint32_t kSegSelectedRgba     = make_rgba(0x3B, 0x82, 0xF6, 0xFF); // Blue-500
constexpr uint32_t kSliderTrackRgba     = make_rgba(0x33, 0x41, 0x55, 0xFF); // Slate-700
constexpr uint32_t kSliderFillRgba      = make_rgba(0x3B, 0x82, 0xF6, 0xFF); // Blue-500
constexpr uint32_t kSliderThumbRgba     = make_rgba(0xFF, 0xFF, 0xFF, 0xFF);
constexpr uint32_t kProgressTrackRgba   = make_rgba(0x33, 0x41, 0x55, 0xFF);
constexpr uint32_t kProgressFillRgba    = make_rgba(0x10, 0xB9, 0x81, 0xFF); // Emerald-500
constexpr uint32_t kWhiteTextRgba       = make_rgba(0xFF, 0xFF, 0xFF, 0xFF);
constexpr uint32_t kMutedTextRgba       = make_rgba(0xCB, 0xD5, 0xE1, 0xFF);
constexpr uint32_t kTransparentRgba     = 0x00000000u;

constexpr double kDefaultItemWidth      = 50.0;
constexpr double kDefaultItemHeight     = 50.0;
constexpr double kDefaultLineSpacing    = 10.0;
constexpr double kDefaultInterSpacing   = 10.0;

// 与 Darwin 64 位 ABI 的 CGSize 完全一致（2 个 double，按 HFA/XMM 返回）
struct CGSizeCompat {
    double width = 0.0;
    double height = 0.0;
};

static_assert(sizeof(CGSizeCompat) == 16, "CGSizeCompat must match 64-bit Darwin CGSize ABI");

// 与 uikit.cc ViewControllerObj 保持完全一致的内存布局前缀，兼容 UIViewController 继承方法
struct TabBarVCBase {
    ObjcObject hdr;
    BirViewObj* view = nullptr;
    bool loaded = false;
};

struct TabBarItemState {
    std::string title;
    void* image = nullptr;
    int64_t tag = 0;
    std::string badge_value;
};

struct TabBarControllerState {
    std::vector<void*> view_controllers;
    uint64_t selected_index = 0;
};

struct FlowLayoutState {
    double item_w = kDefaultItemWidth;
    double item_h = kDefaultItemHeight;
    double min_line_spacing = kDefaultLineSpacing;
    double min_interitem_spacing = kDefaultInterSpacing;
    double inset_top = 0.0;
    double inset_left = 0.0;
    double inset_bottom = 0.0;
    double inset_right = 0.0;
    int64_t scroll_direction = 0; // 0 = Vertical, 1 = Horizontal
};

struct CollectionCellState {
    std::string reuse_identifier;
    bool selected = false;
    bool highlighted = false;
};

struct CollectionItemEntry {
    int64_t section = 0;
    int64_t item = 0;
    double x = 0.0;
    double y = 0.0;
    double w = kDefaultItemWidth;
    double h = kDefaultItemHeight;
    BirViewObj* cell = nullptr;
};

struct CollectionCellBinding {
    BirViewObj* collection_view = nullptr;
    int64_t section = 0;
    int64_t item = 0;
};

struct CollectionViewState {
    void* layout = nullptr;
    void* data_source = nullptr;
    void* delegate = nullptr;
    std::unordered_map<std::string, ObjcClass*> registered_classes;
    std::unordered_map<std::string, std::vector<BirViewObj*>> reuse_pool;
    std::vector<int64_t> section_item_counts;
    std::vector<CollectionItemEntry> items;
    int64_t selected_section = -1;
    int64_t selected_item = -1;
};

struct SegmentedControlState {
    std::vector<std::string> titles;
    int64_t selected_index = -1; // UISegmentedControlNoSegment
};

struct SliderState {
    float min_val = 0.0f;
    float max_val = 1.0f;
    float cur_val = 0.0f;
    bool continuous = true;
    BirViewObj* fill_view = nullptr;
    BirViewObj* thumb_view = nullptr;
};

struct ProgressViewState {
    float progress = 0.0f;
    int64_t style = 0;
    BirViewObj* fill_view = nullptr;
};

std::mutex g_containers_mu;
std::unordered_map<const void*, TabBarItemState> g_tab_item_states;
std::unordered_map<const void*, void*> g_vc_tab_items;
std::unordered_map<const void*, TabBarControllerState> g_tab_ctrl_states;
std::unordered_map<const void*, FlowLayoutState> g_flow_layout_states;
std::unordered_map<const BirViewObj*, CollectionCellState> g_cv_cell_states;
std::unordered_map<const BirViewObj*, CollectionViewState> g_cv_states;
std::unordered_map<const BirViewObj*, CollectionCellBinding> g_cv_cell_bindings;
std::unordered_set<const BirViewObj*> g_cv_wired_cells;
std::unordered_map<const BirViewObj*, SegmentedControlState> g_seg_states;
std::unordered_map<const BirViewObj*, SliderState> g_slider_states;
std::unordered_map<const BirViewObj*, ProgressViewState> g_progress_states;

ObjcClass* g_tab_item_cls = nullptr;
ObjcClass* g_tab_ctrl_cls = nullptr;
ObjcClass* g_flow_layout_cls = nullptr;
ObjcClass* g_cv_cell_cls = nullptr;
ObjcClass* g_cv_cls = nullptr;
ObjcClass* g_seg_cls = nullptr;
ObjcClass* g_slider_cls = nullptr;
ObjcClass* g_progress_cls = nullptr;
ObjcObject* g_cv_tap_router = nullptr;

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = get_cls("NSString");
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

void* make_nsarray_from_vec(const std::vector<void*>& items) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (!add_imp) return arr;
    auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
    for (void* elem : items) {
        if (elem) add_fn(arr, "addObject:", elem);
    }
    return arr;
}

std::vector<void*> read_nsarray_elements(void* ns_array) {
    std::vector<void*> out;
    if (!ns_array) return out;
    void* count_imp = bir_objc_lookup_imp(ns_array, "count");
    void* at_imp = bir_objc_lookup_imp(ns_array, "objectAtIndex:");
    if (!count_imp || !at_imp) return out;
    uint64_t n = reinterpret_cast<uint64_t (*)(void*, const char*)>(count_imp)(ns_array, "count");
    auto at_fn = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(at_imp);
    out.reserve(static_cast<size_t>(n));
    for (uint64_t i = 0; i < n; ++i) {
        out.push_back(at_fn(ns_array, "objectAtIndex:", i));
    }
    return out;
}

void* make_item_index_path(int64_t item_idx, int64_t section_idx) {
    ObjcClass* ip_cls = get_cls("NSIndexPath");
    if (!ip_cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(ip_cls, "indexPathForItem:inSection:")) {
        return reinterpret_cast<void* (*)(void*, const char*, int64_t, int64_t)>(imp)(
            ip_cls, "indexPathForItem:inSection:", item_idx, section_idx);
    }
    if (void* imp = bir_objc_lookup_imp(ip_cls, "indexPathForRow:inSection:")) {
        return reinterpret_cast<void* (*)(void*, const char*, int64_t, int64_t)>(imp)(
            ip_cls, "indexPathForRow:inSection:", item_idx, section_idx);
    }
    return nullptr;
}

bool read_item_index_path(void* ip, int64_t& out_item, int64_t& out_section) {
    if (!ip) return false;
    void* item_imp = bir_objc_lookup_imp(ip, "item");
    if (!item_imp) item_imp = bir_objc_lookup_imp(ip, "row");
    void* sec_imp = bir_objc_lookup_imp(ip, "section");
    if (!item_imp || !sec_imp) return false;
    out_item = reinterpret_cast<int64_t (*)(void*, const char*)>(item_imp)(ip, "item");
    out_section = reinterpret_cast<int64_t (*)(void*, const char*)>(sec_imp)(ip, "section");
    return true;
}

void mark_uikit_dirty() {
    uikit_set_key_window(uikit_get_key_window());
}

BirViewObj* alloc_plain_subview(const char* class_name) {
    ObjcClass* cls = get_cls(class_name);
    if (!cls) {
        auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
        auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
        auto* view  = objc_register_builtin_class("UIView", resp);
        cls = (std::string(class_name) == "UILabel")
                  ? objc_register_builtin_class("UILabel", view)
                  : view;
    }
    return static_cast<BirViewObj*>(objc_alloc_object(cls));
}

// ---- UIViewController tabBarItem 扩展 ----
void imp_VC_setTabBarItem(void* self, const char*, void* item) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_vc_tab_items[self] = item;
}

void* imp_VC_tabBarItem(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_vc_tab_items.find(self);
    return (it != g_vc_tab_items.end()) ? it->second : nullptr;
}

// ---- UITabBarItem ----
void* imp_TabBarItem_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_tab_item_cls;
    return objc_alloc_object(c);
}

void* imp_TabBarItem_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_tab_item_states[self];
    return self;
}

void* imp_TabBarItem_new(void* cls, const char*) {
    void* obj = imp_TabBarItem_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_TabBarItem_init(obj, "init");
}

void* imp_TabBarItem_initWithTitleImageTag(void* self, const char*, void* ns_title, void* image, int64_t tag) {
    if (!self) return nullptr;
    std::string title_str = ns_title ? nsstring_to_cstr(ns_title) : "";
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_tab_item_states[self];
        st.title = std::move(title_str);
        st.image = image;
        st.tag = tag;
    }
    return self;
}

void* imp_TabBarItem_title(void* self, const char*) {
    if (!self) return make_nsstring("");
    std::string title_str;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_tab_item_states.find(self);
        if (it != g_tab_item_states.end()) title_str = it->second.title;
    }
    return make_nsstring(title_str);
}

void imp_TabBarItem_setTitle(void* self, const char*, void* ns_title) {
    if (!self) return;
    std::string title_str = ns_title ? nsstring_to_cstr(ns_title) : "";
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_tab_item_states[self].title = std::move(title_str);
}

void* imp_TabBarItem_image(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_tab_item_states.find(self);
    return (it != g_tab_item_states.end()) ? it->second.image : nullptr;
}

void imp_TabBarItem_setImage(void* self, const char*, void* image) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_tab_item_states[self].image = image;
}

int64_t imp_TabBarItem_tag(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_tab_item_states.find(self);
    return (it != g_tab_item_states.end()) ? it->second.tag : 0;
}

void imp_TabBarItem_setTag(void* self, const char*, int64_t tag) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_tab_item_states[self].tag = tag;
}

void* imp_TabBarItem_badgeValue(void* self, const char*) {
    if (!self) return nullptr;
    std::string badge;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_tab_item_states.find(self);
        if (it == g_tab_item_states.end() || it->second.badge_value.empty()) return nullptr;
        badge = it->second.badge_value;
    }
    return make_nsstring(badge);
}

void imp_TabBarItem_setBadgeValue(void* self, const char*, void* ns_badge) {
    if (!self) return;
    std::string badge = ns_badge ? nsstring_to_cstr(ns_badge) : "";
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_tab_item_states[self].badge_value = std::move(badge);
}

// ---- UITabBarController ----
void* imp_TabBarCtrl_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_tab_ctrl_cls;
    size_t extra = c ? c->extra_bytes : 0u;
    auto* vc = static_cast<TabBarVCBase*>(calloc(1, sizeof(TabBarVCBase) + extra));
    if (!vc) return nullptr;
    vc->hdr.isa = c;
    vc->hdr.refcount = 1;
    vc->hdr.kind = 0;
    vc->view = nullptr;
    vc->loaded = false;
    return vc;
}

void* imp_TabBarCtrl_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_tab_ctrl_states[self];
    return self;
}

void* imp_TabBarCtrl_new(void* cls, const char*) {
    void* obj = imp_TabBarCtrl_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_TabBarCtrl_init(obj, "init");
}

void sync_tab_bar_displayed_child(void* self) {
    if (!self) return;

    void* selected_vc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_tab_ctrl_states.find(self);
        if (it != g_tab_ctrl_states.end() &&
            it->second.selected_index < it->second.view_controllers.size()) {
            selected_vc = it->second.view_controllers[static_cast<size_t>(it->second.selected_index)];
        }
    }

    // 在无锁状态下确保 UITabBarController 根视图已加载，并触发目标子控制器 -view（含 loadView & viewDidLoad）
    BirViewObj* root_view = nullptr;
    if (void* get_root_imp = bir_objc_lookup_imp(self, "view")) {
        root_view = static_cast<BirViewObj*>(
            reinterpret_cast<void* (*)(void*, const char*)>(get_root_imp)(self, "view"));
    } else {
        root_view = static_cast<TabBarVCBase*>(self)->view;
    }

    BirViewObj* child_view = nullptr;
    if (selected_vc) {
        if (void* get_child_imp = bir_objc_lookup_imp(selected_vc, "view")) {
            child_view = static_cast<BirViewObj*>(
                reinterpret_cast<void* (*)(void*, const char*)>(get_child_imp)(selected_vc, "view"));
        }
    }

    if (root_view) {
        root_view->subviews.clear();
        if (child_view) {
            root_view->subviews.push_back(child_view);
        }
    }
    mark_uikit_dirty();
}

void set_tab_view_controllers_impl(void* self, void* ns_array) {
    if (!self) return;
    std::vector<void*> list = read_nsarray_elements(ns_array);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_tab_ctrl_states[self];
        st.view_controllers = std::move(list);
        if (st.view_controllers.empty() || st.selected_index >= st.view_controllers.size()) {
            st.selected_index = 0;
        }
    }
    sync_tab_bar_displayed_child(self);
}

void imp_TabBarCtrl_setViewControllers(void* self, const char*, void* ns_array) {
    set_tab_view_controllers_impl(self, ns_array);
}

void imp_TabBarCtrl_setViewControllersAnimated(void* self, const char*, void* ns_array, int) {
    set_tab_view_controllers_impl(self, ns_array);
}

void* imp_TabBarCtrl_viewControllers(void* self, const char*) {
    std::vector<void*> snapshot;
    if (self) {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_tab_ctrl_states.find(self);
        if (it != g_tab_ctrl_states.end()) snapshot = it->second.view_controllers;
    }
    return make_nsarray_from_vec(snapshot);
}

uint64_t imp_TabBarCtrl_selectedIndex(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_tab_ctrl_states.find(self);
    return (it != g_tab_ctrl_states.end()) ? it->second.selected_index : 0;
}

void imp_TabBarCtrl_setSelectedIndex(void* self, const char*, uint64_t idx) {
    if (!self) return;
    bool valid = false;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_tab_ctrl_states[self];
        if (idx < st.view_controllers.size()) {
            st.selected_index = idx;
            valid = true;
        }
    }
    if (valid) {
        sync_tab_bar_displayed_child(self);
    }
}

void* imp_TabBarCtrl_selectedViewController(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_tab_ctrl_states.find(self);
    if (it == g_tab_ctrl_states.end()) return nullptr;
    if (it->second.selected_index >= it->second.view_controllers.size()) return nullptr;
    return it->second.view_controllers[static_cast<size_t>(it->second.selected_index)];
}

void imp_TabBarCtrl_setSelectedViewController(void* self, const char*, void* vc) {
    if (!self || !vc) return;
    uint64_t found_idx = 0;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_tab_ctrl_states.find(self);
        if (it != g_tab_ctrl_states.end()) {
            for (size_t i = 0; i < it->second.view_controllers.size(); ++i) {
                if (it->second.view_controllers[i] == vc) {
                    found_idx = static_cast<uint64_t>(i);
                    found = true;
                    break;
                }
            }
        }
    }
    if (found) {
        imp_TabBarCtrl_setSelectedIndex(self, "setSelectedIndex:", found_idx);
    }
}

// ---- UICollectionViewFlowLayout ----
void* imp_FlowLayout_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_flow_layout_cls;
    return objc_alloc_object(c);
}

void* imp_FlowLayout_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_flow_layout_states[self];
    return self;
}

void* imp_FlowLayout_new(void* cls, const char*) {
    void* obj = imp_FlowLayout_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_FlowLayout_init(obj, "init");
}

void imp_FlowLayout_setItemSize(void* self, const char*, double w, double h) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto& st = g_flow_layout_states[self];
    st.item_w = (w > 0.0) ? w : kDefaultItemWidth;
    st.item_h = (h > 0.0) ? h : kDefaultItemHeight;
}

CGSizeCompat imp_FlowLayout_itemSize(void* self, const char*) {
    if (!self) return CGSizeCompat{kDefaultItemWidth, kDefaultItemHeight};
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    if (it == g_flow_layout_states.end()) return CGSizeCompat{kDefaultItemWidth, kDefaultItemHeight};
    return CGSizeCompat{it->second.item_w, it->second.item_h};
}

double imp_FlowLayout_itemWidth(void* self, const char*) {
    if (!self) return kDefaultItemWidth;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    return (it != g_flow_layout_states.end()) ? it->second.item_w : kDefaultItemWidth;
}

double imp_FlowLayout_itemHeight(void* self, const char*) {
    if (!self) return kDefaultItemHeight;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    return (it != g_flow_layout_states.end()) ? it->second.item_h : kDefaultItemHeight;
}

void imp_FlowLayout_setMinLineSpacing(void* self, const char*, double spacing) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_flow_layout_states[self].min_line_spacing = (spacing >= 0.0) ? spacing : 0.0;
}

double imp_FlowLayout_minLineSpacing(void* self, const char*) {
    if (!self) return kDefaultLineSpacing;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    return (it != g_flow_layout_states.end()) ? it->second.min_line_spacing : kDefaultLineSpacing;
}

void imp_FlowLayout_setMinInteritemSpacing(void* self, const char*, double spacing) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_flow_layout_states[self].min_interitem_spacing = (spacing >= 0.0) ? spacing : 0.0;
}

double imp_FlowLayout_minInteritemSpacing(void* self, const char*) {
    if (!self) return kDefaultInterSpacing;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    return (it != g_flow_layout_states.end()) ? it->second.min_interitem_spacing : kDefaultInterSpacing;
}

void imp_FlowLayout_setSectionInset(void* self, const char*, double top, double left, double bottom, double right) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto& st = g_flow_layout_states[self];
    st.inset_top = (top >= 0.0) ? top : 0.0;
    st.inset_left = (left >= 0.0) ? left : 0.0;
    st.inset_bottom = (bottom >= 0.0) ? bottom : 0.0;
    st.inset_right = (right >= 0.0) ? right : 0.0;
}

void imp_FlowLayout_setScrollDirection(void* self, const char*, int64_t dir) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_flow_layout_states[self].scroll_direction = (dir != 0) ? 1 : 0;
}

int64_t imp_FlowLayout_scrollDirection(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_flow_layout_states.find(self);
    return (it != g_flow_layout_states.end()) ? it->second.scroll_direction : 0;
}

FlowLayoutState resolve_flow_layout_snapshot(void* layout_obj) {
    FlowLayoutState snap{};
    if (!layout_obj) return snap;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_flow_layout_states.find(layout_obj);
        if (it != g_flow_layout_states.end()) {
            snap = it->second;
            found = true;
        }
    }
    if (!found) {
        if (void* imp = bir_objc_lookup_imp(layout_obj, "itemWidth")) {
            double w = reinterpret_cast<double (*)(void*, const char*)>(imp)(layout_obj, "itemWidth");
            if (w > 0.0) snap.item_w = w;
        }
        if (void* imp = bir_objc_lookup_imp(layout_obj, "itemHeight")) {
            double h = reinterpret_cast<double (*)(void*, const char*)>(imp)(layout_obj, "itemHeight");
            if (h > 0.0) snap.item_h = h;
        }
        if (void* imp = bir_objc_lookup_imp(layout_obj, "minimumLineSpacing")) {
            double ls = reinterpret_cast<double (*)(void*, const char*)>(imp)(layout_obj, "minimumLineSpacing");
            if (ls >= 0.0) snap.min_line_spacing = ls;
        }
        if (void* imp = bir_objc_lookup_imp(layout_obj, "minimumInteritemSpacing")) {
            double is = reinterpret_cast<double (*)(void*, const char*)>(imp)(layout_obj, "minimumInteritemSpacing");
            if (is >= 0.0) snap.min_interitem_spacing = is;
        }
    }
    if (snap.item_w <= 0.0) snap.item_w = kDefaultItemWidth;
    if (snap.item_h <= 0.0) snap.item_h = kDefaultItemHeight;
    if (snap.min_line_spacing < 0.0) snap.min_line_spacing = 0.0;
    if (snap.min_interitem_spacing < 0.0) snap.min_interitem_spacing = 0.0;
    return snap;
}

// ---- UICollectionViewCell ----
void* imp_CVCell_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cv_cell_cls;
    v->hdr.kind = 3;
    v->frame = {0.0, 0.0, kDefaultItemWidth, kDefaultItemHeight};
    v->bg_rgba = kCellBgRgba;
    return v;
}

void* imp_CVCell_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_cv_cell_states[static_cast<BirViewObj*>(self)];
    return self;
}

void* imp_CVCell_new(void* cls, const char*) {
    void* obj = imp_CVCell_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_CVCell_init(obj, "init");
}

void* imp_CVCell_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        (void)g_cv_cell_states[v];
    }
    return v;
}

void* imp_CVCell_contentView(void* self, const char*) {
    return self;
}

void* imp_CVCell_reuseIdentifier(void* self, const char*) {
    if (!self) return make_nsstring("");
    std::string ident;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_cv_cell_states.find(static_cast<BirViewObj*>(self));
        if (it != g_cv_cell_states.end()) ident = it->second.reuse_identifier;
    }
    return make_nsstring(ident);
}

void imp_CVCell_prepareForReuse(void*, const char*) {}

void imp_CVCell_setSelected(void* self, const char*, int selected) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_cv_cell_states[static_cast<BirViewObj*>(self)].selected = (selected != 0);
}

int imp_CVCell_isSelected(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_cell_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cv_cell_states.end() && it->second.selected) ? 1 : 0;
}

void imp_CVCell_setHighlighted(void* self, const char*, int highlighted) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_cv_cell_states[static_cast<BirViewObj*>(self)].highlighted = (highlighted != 0);
}

int imp_CVCell_isHighlighted(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_cell_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cv_cell_states.end() && it->second.highlighted) ? 1 : 0;
}

// ---- UICollectionView ----
void wire_collection_cell_tap(BirViewObj* cell) {
    if (!cell || !g_cv_tap_router) return;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        if (!g_cv_wired_cells.insert(cell).second) return;
    }
    ObjcClass* ctrl_cls = get_cls("UIControl");
    if (!ctrl_cls) return;
    ObjcObject probe{};
    probe.isa = ctrl_cls;
    if (void* add_imp = bir_objc_lookup_imp(&probe, "addTarget:action:forControlEvents:")) {
        reinterpret_cast<void (*)(void*, const char*, void*, const char*, uint64_t)>(add_imp)(
            cell, "addTarget:action:forControlEvents:",
            g_cv_tap_router, "_birCollectionCellTapped:", 64 /* UIControlEventTouchUpInside */);
    }
}

void dispatch_collection_selection(BirViewObj* cv, int64_t item_idx, int64_t section_idx) {
    if (!cv) return;
    void* del = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_cv_states[cv];
        st.selected_section = section_idx;
        st.selected_item = item_idx;
        for (const auto& entry : st.items) {
            if (!entry.cell) continue;
            auto cit = g_cv_cell_states.find(entry.cell);
            if (cit != g_cv_cell_states.end()) {
                cit->second.selected = (entry.section == section_idx && entry.item == item_idx);
            }
        }
        del = st.delegate;
    }

    if (del) {
        if (void* did_sel = bir_objc_lookup_imp(del, "collectionView:didSelectItemAtIndexPath:")) {
            void* ip = make_item_index_path(item_idx, section_idx);
            reinterpret_cast<void (*)(void*, const char*, void*, void*)>(did_sel)(
                del, "collectionView:didSelectItemAtIndexPath:", cv, ip);
        }
    }
    mark_uikit_dirty();
}

void imp_CVTapRouter_cellTapped(void*, const char*, void* sender_cell) {
    if (!sender_cell) return;
    auto* cell = static_cast<BirViewObj*>(sender_cell);
    CollectionCellBinding binding{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_cv_cell_bindings.find(cell);
        if (it != g_cv_cell_bindings.end() && it->second.collection_view != nullptr) {
            binding = it->second;
            found = true;
        }
    }
    if (found) {
        dispatch_collection_selection(binding.collection_view, binding.item, binding.section);
    }
}

void* imp_CV_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cv_cls;
    v->hdr.kind = 3;
    v->bg_rgba = kCollectionBgRgba;
    return v;
}

void* imp_CV_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_cv_states[static_cast<BirViewObj*>(self)];
    return self;
}

void* imp_CV_new(void* cls, const char*) {
    void* obj = imp_CV_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_CV_init(obj, "init");
}

void* imp_CV_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        (void)g_cv_states[v];
    }
    return v;
}

void* imp_CV_initWithFrameLayout(
    void* self, const char*, double x, double y, double w, double h, void* layout) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        g_cv_states[v].layout = layout;
    }
    return v;
}

void* imp_CV_collectionViewLayout(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cv_states.end()) ? it->second.layout : nullptr;
}

void imp_CV_setCollectionViewLayout(void* self, const char*, void* layout) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_cv_states[static_cast<BirViewObj*>(self)].layout = layout;
}

void imp_CV_setDataSource(void* self, const char*, void* ds) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_cv_states[static_cast<BirViewObj*>(self)].data_source = ds;
}

void* imp_CV_dataSource(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cv_states.end()) ? it->second.data_source : nullptr;
}

void imp_CV_setDelegate(void* self, const char*, void* del) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_cv_states[static_cast<BirViewObj*>(self)].delegate = del;
}

void* imp_CV_delegate(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cv_states.end()) ? it->second.delegate : nullptr;
}

void imp_CV_registerClass(void* self, const char*, void* cell_cls, void* ns_ident) {
    if (!self || !ns_ident) return;
    std::string ident = nsstring_to_cstr(ns_ident);
    if (ident.empty()) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto& reg = g_cv_states[static_cast<BirViewObj*>(self)].registered_classes;
    if (cell_cls) {
        reg[ident] = static_cast<ObjcClass*>(cell_cls);
    } else {
        reg.erase(ident);
    }
}

void* instantiate_collection_cell(ObjcClass* cell_cls, const std::string& ident, double item_w, double item_h) {
    if (!cell_cls) return nullptr;
    void* obj = nullptr;
    if (void* alloc_imp = bir_objc_lookup_imp(cell_cls, "alloc")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(cell_cls, "alloc");
    } else {
        obj = objc_alloc_object(cell_cls);
    }
    if (!obj) return nullptr;

    if (void* init_frame = bir_objc_lookup_imp(obj, "initWithFrame:")) {
        obj = reinterpret_cast<void* (*)(void*, const char*, double, double, double, double)>(init_frame)(
            obj, "initWithFrame:", 0.0, 0.0, item_w, item_h);
    } else if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }

    if (obj) {
        auto* cell = static_cast<BirViewObj*>(obj);
        std::lock_guard<std::mutex> lk(g_containers_mu);
        g_cv_cell_states[cell].reuse_identifier = ident;
    }
    return obj;
}

void* imp_CV_dequeueForIndexPath(void* self, const char*, void* ns_ident, void*) {
    if (!self || !ns_ident) return nullptr;
    auto* cv = static_cast<BirViewObj*>(self);
    std::string ident = nsstring_to_cstr(ns_ident);

    BirViewObj* recycled = nullptr;
    ObjcClass* reg_cls = nullptr;
    void* layout_obj = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_cv_states[cv];
        layout_obj = st.layout;
        auto pit = st.reuse_pool.find(ident);
        if (pit != st.reuse_pool.end() && !pit->second.empty()) {
            recycled = pit->second.back();
            pit->second.pop_back();
        } else {
            auto rit = st.registered_classes.find(ident);
            if (rit != st.registered_classes.end()) {
                reg_cls = rit->second;
            }
        }
    }

    if (recycled) {
        if (void* prep = bir_objc_lookup_imp(recycled, "prepareForReuse")) {
            reinterpret_cast<void (*)(void*, const char*)>(prep)(recycled, "prepareForReuse");
        }
        return recycled;
    }

    FlowLayoutState fl = resolve_flow_layout_snapshot(layout_obj);
    ObjcClass* target_cls = reg_cls ? reg_cls : g_cv_cell_cls;
    return instantiate_collection_cell(target_cls, ident, fl.item_w, fl.item_h);
}

void imp_CV_reloadData(void* self, const char*) {
    if (!self) return;
    auto* cv = static_cast<BirViewObj*>(self);

    void* ds = nullptr;
    void* layout_obj = nullptr;

    // 1) 回收已有可复用 cell 并清空旧元数据与点击绑定
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_cv_states[cv];
        ds = st.data_source;
        layout_obj = st.layout;

        for (auto it = st.items.rbegin(); it != st.items.rend(); ++it) {
            BirViewObj* old_cell = it->cell;
            if (!old_cell) continue;
            auto bit = g_cv_cell_bindings.find(old_cell);
            if (bit != g_cv_cell_bindings.end() && bit->second.collection_view == cv) {
                g_cv_cell_bindings.erase(bit);
            }
            auto cit = g_cv_cell_states.find(old_cell);
            if (cit != g_cv_cell_states.end() && !cit->second.reuse_identifier.empty()) {
                auto& bucket = st.reuse_pool[cit->second.reuse_identifier];
                bool already_pooled = false;
                for (const auto* c : bucket) {
                    if (c == old_cell) {
                        already_pooled = true;
                        break;
                    }
                }
                if (!already_pooled) bucket.push_back(old_cell);
            }
        }
        st.items.clear();
        st.section_item_counts.clear();
        st.selected_section = -1;
        st.selected_item = -1;
    }

    cv->subviews.clear();

    if (!ds) {
        mark_uikit_dirty();
        return;
    }

    // 2) 查询分区数（未实现 numberOfSectionsInCollectionView: 时默认 1）
    int64_t num_sections = 1;
    if (void* sec_imp = bir_objc_lookup_imp(ds, "numberOfSectionsInCollectionView:")) {
        num_sections = reinterpret_cast<int64_t (*)(void*, const char*, void*)>(sec_imp)(
            ds, "numberOfSectionsInCollectionView:", cv);
    }
    if (num_sections <= 0) {
        mark_uikit_dirty();
        return;
    }

    void* items_imp = bir_objc_lookup_imp(ds, "collectionView:numberOfItemsInSection:");
    void* cell_imp = bir_objc_lookup_imp(ds, "collectionView:cellForItemAtIndexPath:");
    if (!items_imp || !cell_imp) {
        mark_uikit_dirty();
        return;
    }

    auto items_fn = reinterpret_cast<int64_t (*)(void*, const char*, void*, int64_t)>(items_imp);
    auto cell_fn = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(cell_imp);

    FlowLayoutState fl = resolve_flow_layout_snapshot(layout_obj);
    double cv_w = (cv->frame.w > 0.0) ? cv->frame.w : 1080.0;
    double cv_h = (cv->frame.h > 0.0) ? cv->frame.h : 2400.0;

    std::vector<int64_t> sec_counts;
    sec_counts.reserve(static_cast<size_t>(num_sections));
    std::vector<CollectionItemEntry> built_items;

    double content_w = cv_w;
    double content_h = cv_h;

    if (fl.scroll_direction == 0) {
        // 纵向滚动：按容器可用宽度自动计算每行列数，多列网格换行排布
        double avail_w = cv_w - fl.inset_left - fl.inset_right;
        int64_t cols = 1;
        if (avail_w >= fl.item_w) {
            double step_x = fl.item_w + fl.min_interitem_spacing;
            if (step_x > 0.0) {
                cols = static_cast<int64_t>(std::floor((avail_w + fl.min_interitem_spacing + 1e-9) / step_x));
            }
            if (cols < 1) cols = 1;
        }

        double cur_y = 0.0;
        for (int64_t sec = 0; sec < num_sections; ++sec) {
            int64_t num_items = items_fn(ds, "collectionView:numberOfItemsInSection:", cv, sec);
            if (num_items < 0) num_items = 0;
            sec_counts.push_back(num_items);

            cur_y += fl.inset_top;
            for (int64_t idx = 0; idx < num_items; ++idx) {
                void* ip = make_item_index_path(idx, sec);
                void* cell_ptr = cell_fn(ds, "collectionView:cellForItemAtIndexPath:", cv, ip);
                if (!cell_ptr) continue;

                int64_t col = idx % cols;
                int64_t row = idx / cols;
                double cx = fl.inset_left + static_cast<double>(col) * (fl.item_w + fl.min_interitem_spacing);
                double cy = cur_y + static_cast<double>(row) * (fl.item_h + fl.min_line_spacing);

                auto* cell = static_cast<BirViewObj*>(cell_ptr);
                cell->frame = {cx, cy, fl.item_w, fl.item_h};

                {
                    std::lock_guard<std::mutex> lk(g_containers_mu);
                    g_cv_cell_bindings[cell] = CollectionCellBinding{cv, sec, idx};
                }

                cv->subviews.push_back(cell);
                wire_collection_cell_tap(cell);
                built_items.push_back(CollectionItemEntry{sec, idx, cx, cy, fl.item_w, fl.item_h, cell});
            }

            if (num_items > 0) {
                int64_t num_rows = (num_items + cols - 1) / cols;
                cur_y += static_cast<double>(num_rows) * fl.item_h +
                         static_cast<double>(num_rows - 1) * fl.min_line_spacing;
            }
            cur_y += fl.inset_bottom;
            if (sec + 1 < num_sections && num_items > 0) {
                cur_y += fl.min_line_spacing;
            }
        }
        content_h = cur_y;
    } else {
        // 横向滚动：按容器可用高度计算每列行数，多行横向换列排布
        double avail_h = cv_h - fl.inset_top - fl.inset_bottom;
        int64_t rows = 1;
        if (avail_h >= fl.item_h) {
            double step_y = fl.item_h + fl.min_interitem_spacing;
            if (step_y > 0.0) {
                rows = static_cast<int64_t>(std::floor((avail_h + fl.min_interitem_spacing + 1e-9) / step_y));
            }
            if (rows < 1) rows = 1;
        }

        double cur_x = 0.0;
        for (int64_t sec = 0; sec < num_sections; ++sec) {
            int64_t num_items = items_fn(ds, "collectionView:numberOfItemsInSection:", cv, sec);
            if (num_items < 0) num_items = 0;
            sec_counts.push_back(num_items);

            cur_x += fl.inset_left;
            for (int64_t idx = 0; idx < num_items; ++idx) {
                void* ip = make_item_index_path(idx, sec);
                void* cell_ptr = cell_fn(ds, "collectionView:cellForItemAtIndexPath:", cv, ip);
                if (!cell_ptr) continue;

                int64_t row = idx % rows;
                int64_t col = idx / rows;
                double cx = cur_x + static_cast<double>(col) * (fl.item_w + fl.min_line_spacing);
                double cy = fl.inset_top + static_cast<double>(row) * (fl.item_h + fl.min_interitem_spacing);

                auto* cell = static_cast<BirViewObj*>(cell_ptr);
                cell->frame = {cx, cy, fl.item_w, fl.item_h};

                {
                    std::lock_guard<std::mutex> lk(g_containers_mu);
                    g_cv_cell_bindings[cell] = CollectionCellBinding{cv, sec, idx};
                }

                cv->subviews.push_back(cell);
                wire_collection_cell_tap(cell);
                built_items.push_back(CollectionItemEntry{sec, idx, cx, cy, fl.item_w, fl.item_h, cell});
            }

            if (num_items > 0) {
                int64_t num_cols = (num_items + rows - 1) / rows;
                cur_x += static_cast<double>(num_cols) * fl.item_w +
                         static_cast<double>(num_cols - 1) * fl.min_line_spacing;
            }
            cur_x += fl.inset_right;
            if (sec + 1 < num_sections && num_items > 0) {
                cur_x += fl.min_line_spacing;
            }
        }
        content_w = cur_x;
    }

    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_cv_states[cv];
        st.section_item_counts = std::move(sec_counts);
        st.items = std::move(built_items);
    }

    if (void* set_cs_imp = bir_objc_lookup_imp(cv, "setContentSize:")) {
        reinterpret_cast<void (*)(void*, const char*, double, double)>(set_cs_imp)(
            cv, "setContentSize:", content_w, content_h);
    }

    mark_uikit_dirty();
}

int64_t imp_CV_numberOfSections(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    if (it == g_cv_states.end()) return 0;
    return static_cast<int64_t>(it->second.section_item_counts.size());
}

int64_t imp_CV_numberOfItemsInSection(void* self, const char*, int64_t section) {
    if (!self || section < 0) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    if (it == g_cv_states.end()) return 0;
    size_t idx = static_cast<size_t>(section);
    return (idx < it->second.section_item_counts.size()) ? it->second.section_item_counts[idx] : 0;
}

void* imp_CV_cellForItem(void* self, const char*, void* index_path) {
    if (!self || !index_path) return nullptr;
    int64_t item = 0, sec = 0;
    if (!read_item_index_path(index_path, item, sec)) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
    if (it == g_cv_states.end()) return nullptr;
    for (const auto& entry : it->second.items) {
        if (entry.section == sec && entry.item == item) return entry.cell;
    }
    return nullptr;
}

void* imp_CV_indexPathsForSelectedItems(void* self, const char*) {
    std::vector<void*> ips;
    if (self) {
        int64_t item = -1, sec = -1;
        {
            std::lock_guard<std::mutex> lk(g_containers_mu);
            auto it = g_cv_states.find(static_cast<BirViewObj*>(self));
            if (it != g_cv_states.end() && it->second.selected_item >= 0) {
                item = it->second.selected_item;
                sec = it->second.selected_section;
            }
        }
        if (item >= 0) {
            if (void* ip = make_item_index_path(item, sec)) ips.push_back(ip);
        }
    }
    return make_nsarray_from_vec(ips);
}

void imp_CV_selectItem(void* self, const char*, void* index_path, int, uint64_t) {
    if (!self || !index_path) return;
    int64_t item = 0, sec = 0;
    if (!read_item_index_path(index_path, item, sec)) return;
    auto* cv = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_cv_states[cv];
        st.selected_section = sec;
        st.selected_item = item;
        for (const auto& entry : st.items) {
            if (!entry.cell) continue;
            auto cit = g_cv_cell_states.find(entry.cell);
            if (cit != g_cv_cell_states.end()) {
                cit->second.selected = (entry.section == sec && entry.item == item);
            }
        }
    }
    mark_uikit_dirty();
}

void imp_CV_deselectItem(void* self, const char*, void* index_path, int) {
    if (!self || !index_path) return;
    int64_t item = 0, sec = 0;
    if (!read_item_index_path(index_path, item, sec)) return;
    auto* cv = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_cv_states.find(cv);
        if (it == g_cv_states.end()) return;
        if (it->second.selected_section == sec && it->second.selected_item == item) {
            it->second.selected_section = -1;
            it->second.selected_item = -1;
        }
        for (const auto& entry : it->second.items) {
            if (entry.section == sec && entry.item == item && entry.cell) {
                auto cit = g_cv_cell_states.find(entry.cell);
                if (cit != g_cv_cell_states.end()) cit->second.selected = false;
            }
        }
    }
    mark_uikit_dirty();
}

// ---- UISegmentedControl ----
void rebuild_segmented_visuals_locked(BirViewObj* v, const SegmentedControlState& st) {
    if (!v) return;
    v->subviews.clear();
    const size_t n = st.titles.size();
    if (n == 0) return;

    double w = (v->frame.w > 0.0) ? v->frame.w : 240.0;
    double h = (v->frame.h > 0.0) ? v->frame.h : 36.0;
    double seg_w = w / static_cast<double>(n);

    for (size_t i = 0; i < n; ++i) {
        BirViewObj* lbl = alloc_plain_subview("UILabel");
        if (!lbl) continue;
        bool is_sel = (st.selected_index >= 0 && static_cast<size_t>(st.selected_index) == i);
        lbl->frame = {static_cast<double>(i) * seg_w, 0.0, seg_w, h};
        lbl->bg_rgba = is_sel ? kSegSelectedRgba : kTransparentRgba;
        lbl->text_rgba = is_sel ? kWhiteTextRgba : kMutedTextRgba;
        lbl->corner_radius = is_sel ? v->corner_radius : 0.0f;
        lbl->text = st.titles[i];
        v->subviews.push_back(lbl);
    }
}

void* imp_Seg_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_seg_cls;
    v->hdr.kind = 3;
    v->frame = {0.0, 0.0, 240.0, 36.0};
    v->bg_rgba = kSegTrackRgba;
    v->corner_radius = 8.0f;
    return v;
}

void* imp_Seg_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    (void)g_seg_states[static_cast<BirViewObj*>(self)];
    return self;
}

void* imp_Seg_new(void* cls, const char*) {
    void* obj = imp_Seg_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_Seg_init(obj, "init");
}

void* imp_Seg_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        rebuild_segmented_visuals_locked(v, g_seg_states[v]);
    }
    mark_uikit_dirty();
    return v;
}

void imp_Seg_setFrame(void* self, const char*, double x, double y, double w, double h) {
    (void)imp_Seg_initWithFrame(self, "setFrame:", x, y, w, h);
}

void* imp_Seg_initWithItems(void* self, const char*, void* ns_items) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    std::vector<void*> raw = read_nsarray_elements(ns_items);
    std::vector<std::string> titles;
    titles.reserve(raw.size());
    for (void* elem : raw) {
        titles.emplace_back(elem ? nsstring_to_cstr(elem) : "");
    }
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_seg_states[v];
        st.titles = std::move(titles);
        st.selected_index = -1;
        rebuild_segmented_visuals_locked(v, st);
    }
    mark_uikit_dirty();
    return v;
}

int64_t imp_Seg_selectedSegmentIndex(void* self, const char*) {
    if (!self) return -1;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_seg_states.find(static_cast<BirViewObj*>(self));
    return (it != g_seg_states.end()) ? it->second.selected_index : -1;
}

void imp_Seg_setSelectedSegmentIndex(void* self, const char*, int64_t idx) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_seg_states[v];
        if (idx < 0) {
            st.selected_index = -1;
        } else if (static_cast<size_t>(idx) < st.titles.size()) {
            st.selected_index = idx;
        }
        rebuild_segmented_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

uint64_t imp_Seg_numberOfSegments(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_seg_states.find(static_cast<BirViewObj*>(self));
    return (it != g_seg_states.end()) ? static_cast<uint64_t>(it->second.titles.size()) : 0;
}

void* imp_Seg_titleForSegmentAtIndex(void* self, const char*, uint64_t idx) {
    if (!self) return nullptr;
    std::string title;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto it = g_seg_states.find(static_cast<BirViewObj*>(self));
        if (it == g_seg_states.end() || idx >= it->second.titles.size()) return nullptr;
        title = it->second.titles[static_cast<size_t>(idx)];
    }
    return make_nsstring(title);
}

void imp_Seg_setTitleForSegment(void* self, const char*, void* ns_title, uint64_t idx) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    std::string title = ns_title ? nsstring_to_cstr(ns_title) : "";
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_seg_states[v];
        if (idx >= st.titles.size()) return;
        st.titles[static_cast<size_t>(idx)] = std::move(title);
        rebuild_segmented_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

void imp_Seg_insertSegment(void* self, const char*, void* ns_title, uint64_t idx, int) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    std::string title = ns_title ? nsstring_to_cstr(ns_title) : "";
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_seg_states[v];
        size_t pos = (idx > st.titles.size()) ? st.titles.size() : static_cast<size_t>(idx);
        st.titles.insert(st.titles.begin() + static_cast<ptrdiff_t>(pos), std::move(title));
        if (st.selected_index >= 0 && static_cast<size_t>(st.selected_index) >= pos) {
            st.selected_index += 1;
        }
        rebuild_segmented_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

void imp_Seg_removeAllSegments(void* self, const char*) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_seg_states[v];
        st.titles.clear();
        st.selected_index = -1;
        rebuild_segmented_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

// ---- UISlider ----
void sync_slider_visuals_locked(BirViewObj* v, SliderState& st) {
    if (!v) return;
    if (!st.fill_view) {
        st.fill_view = alloc_plain_subview("UIView");
        if (st.fill_view) {
            st.fill_view->bg_rgba = kSliderFillRgba;
            v->subviews.push_back(st.fill_view);
        }
    }
    if (!st.thumb_view) {
        st.thumb_view = alloc_plain_subview("UIView");
        if (st.thumb_view) {
            st.thumb_view->bg_rgba = kSliderThumbRgba;
            v->subviews.push_back(st.thumb_view);
        }
    }

    double w = (v->frame.w > 0.0) ? v->frame.w : 240.0;
    double h = (v->frame.h > 0.0) ? v->frame.h : 32.0;
    double span = static_cast<double>(st.max_val) - static_cast<double>(st.min_val);
    double ratio = (span > 0.0)
                       ? std::clamp((static_cast<double>(st.cur_val) - static_cast<double>(st.min_val)) / span, 0.0, 1.0)
                       : 0.0;

    double track_h = std::min(h, 6.0);
    double track_y = (h - track_h) * 0.5;
    double fill_w = w * ratio;

    if (st.fill_view) {
        st.fill_view->frame = {0.0, track_y, fill_w, track_h};
        st.fill_view->corner_radius = static_cast<float>(track_h * 0.5);
    }
    if (st.thumb_view) {
        double thumb_d = std::clamp(h * 0.8, 12.0, 28.0);
        double thumb_x = std::clamp(fill_w - thumb_d * 0.5, 0.0, std::max(0.0, w - thumb_d));
        double thumb_y = (h - thumb_d) * 0.5;
        st.thumb_view->frame = {thumb_x, thumb_y, thumb_d, thumb_d};
        st.thumb_view->corner_radius = static_cast<float>(thumb_d * 0.5);
    }
}

void* imp_Slider_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_slider_cls;
    v->hdr.kind = 3;
    v->frame = {0.0, 0.0, 240.0, 32.0};
    v->bg_rgba = kSliderTrackRgba;
    v->corner_radius = 4.0f;
    return v;
}

void* imp_Slider_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        sync_slider_visuals_locked(v, g_slider_states[v]);
    }
    return v;
}

void* imp_Slider_new(void* cls, const char*) {
    void* obj = imp_Slider_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_Slider_init(obj, "init");
}

void* imp_Slider_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        sync_slider_visuals_locked(v, g_slider_states[v]);
    }
    mark_uikit_dirty();
    return v;
}

void imp_Slider_setFrame(void* self, const char*, double x, double y, double w, double h) {
    (void)imp_Slider_initWithFrame(self, "setFrame:", x, y, w, h);
}

void imp_Slider_setMinValue(void* self, const char*, float val) {
    if (!self || std::isnan(val)) return;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_slider_states[v];
        st.min_val = val;
        if (st.max_val < st.min_val) st.max_val = st.min_val;
        st.cur_val = std::clamp(st.cur_val, st.min_val, st.max_val);
        sync_slider_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

float imp_Slider_minValue(void* self, const char*) {
    if (!self) return 0.0f;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_slider_states.find(static_cast<BirViewObj*>(self));
    return (it != g_slider_states.end()) ? it->second.min_val : 0.0f;
}

void imp_Slider_setMaxValue(void* self, const char*, float val) {
    if (!self || std::isnan(val)) return;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_slider_states[v];
        st.max_val = val;
        if (st.min_val > st.max_val) st.min_val = st.max_val;
        st.cur_val = std::clamp(st.cur_val, st.min_val, st.max_val);
        sync_slider_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

float imp_Slider_maxValue(void* self, const char*) {
    if (!self) return 1.0f;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_slider_states.find(static_cast<BirViewObj*>(self));
    return (it != g_slider_states.end()) ? it->second.max_val : 1.0f;
}

void set_slider_value_impl(void* self, float val) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_slider_states[v];
        float raw = std::isnan(val) ? st.min_val : val;
        st.cur_val = std::clamp(raw, st.min_val, st.max_val);
        sync_slider_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

void imp_Slider_setValue(void* self, const char*, float val) {
    set_slider_value_impl(self, val);
}

void imp_Slider_setValueAnimated(void* self, const char*, float val, int) {
    set_slider_value_impl(self, val);
}

float imp_Slider_value(void* self, const char*) {
    if (!self) return 0.0f;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_slider_states.find(static_cast<BirViewObj*>(self));
    return (it != g_slider_states.end()) ? it->second.cur_val : 0.0f;
}

void imp_Slider_setContinuous(void* self, const char*, int cont) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_slider_states[static_cast<BirViewObj*>(self)].continuous = (cont != 0);
}

int imp_Slider_isContinuous(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_slider_states.find(static_cast<BirViewObj*>(self));
    return (it == g_slider_states.end() || it->second.continuous) ? 1 : 0;
}

// ---- UIProgressView ----
void sync_progress_visuals_locked(BirViewObj* v, ProgressViewState& st) {
    if (!v) return;
    if (!st.fill_view) {
        st.fill_view = alloc_plain_subview("UIView");
        if (st.fill_view) {
            st.fill_view->bg_rgba = kProgressFillRgba;
            v->subviews.push_back(st.fill_view);
        }
    }
    double w = (v->frame.w > 0.0) ? v->frame.w : 240.0;
    double h = (v->frame.h > 0.0) ? v->frame.h : 6.0;
    double fill_w = w * static_cast<double>(st.progress);
    if (st.fill_view) {
        st.fill_view->frame = {0.0, 0.0, fill_w, h};
        st.fill_view->corner_radius = static_cast<float>(h * 0.5);
    }
}

void* imp_Progress_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_progress_cls;
    v->hdr.kind = 3;
    v->frame = {0.0, 0.0, 240.0, 6.0};
    v->bg_rgba = kProgressTrackRgba;
    v->corner_radius = 3.0f;
    return v;
}

void* imp_Progress_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        sync_progress_visuals_locked(v, g_progress_states[v]);
    }
    return v;
}

void* imp_Progress_new(void* cls, const char*) {
    void* obj = imp_Progress_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_Progress_init(obj, "init");
}

void* imp_Progress_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    v->corner_radius = (h > 0.0) ? static_cast<float>(h * 0.5) : 3.0f;
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        sync_progress_visuals_locked(v, g_progress_states[v]);
    }
    mark_uikit_dirty();
    return v;
}

void imp_Progress_setFrame(void* self, const char*, double x, double y, double w, double h) {
    (void)imp_Progress_initWithFrame(self, "setFrame:", x, y, w, h);
}

void* imp_Progress_initWithStyle(void* self, const char*, int64_t style) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_progress_states[v];
        st.style = style;
        sync_progress_visuals_locked(v, st);
    }
    return v;
}

void set_progress_impl(void* self, float p) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    float clamped = std::isnan(p) ? 0.0f : std::clamp(p, 0.0f, 1.0f);
    {
        std::lock_guard<std::mutex> lk(g_containers_mu);
        auto& st = g_progress_states[v];
        st.progress = clamped;
        sync_progress_visuals_locked(v, st);
    }
    mark_uikit_dirty();
}

void imp_Progress_setProgress(void* self, const char*, float p) {
    set_progress_impl(self, p);
}

void imp_Progress_setProgressAnimated(void* self, const char*, float p, int) {
    set_progress_impl(self, p);
}

float imp_Progress_progress(void* self, const char*) {
    if (!self) return 0.0f;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_progress_states.find(static_cast<BirViewObj*>(self));
    return (it != g_progress_states.end()) ? it->second.progress : 0.0f;
}

void imp_Progress_setStyle(void* self, const char*, int64_t style) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    g_progress_states[static_cast<BirViewObj*>(self)].style = style;
}

int64_t imp_Progress_style(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_containers_mu);
    auto it = g_progress_states.find(static_cast<BirViewObj*>(self));
    return (it != g_progress_states.end()) ? it->second.style : 0;
}

} // namespace

static void* imp_UIViewController_init_generic(void* self, const char*, ...) {
    return self;
}

void register_uikit_containers_classes() {
    auto* nsObj  = objc_register_builtin_class("NSObject", nullptr);
    auto* resp   = objc_register_builtin_class("UIResponder", nsObj);
    auto* view   = objc_register_builtin_class("UIView", resp);
    auto* scroll = objc_register_builtin_class("UIScrollView", view);
    auto* ctrl   = objc_register_builtin_class("UIControl", view);
    auto* vc     = objc_register_builtin_class("UIViewController", resp);

    // UIViewController 常见初始化方法（guest 子类 super 调用链）
    objc_add_instance_method(vc, "init", reinterpret_cast<void*>(imp_UIViewController_init_generic));
    objc_add_instance_method(vc, "initWithNibName:bundle:", reinterpret_cast<void*>(imp_UIViewController_init_generic));
    objc_add_instance_method(vc, "initWithCoder:", reinterpret_cast<void*>(imp_UIViewController_init_generic));
    // UIViewController tabBarItem 绑定扩展
    objc_add_instance_method(vc, "setTabBarItem:", reinterpret_cast<void*>(imp_VC_setTabBarItem));
    objc_add_instance_method(vc, "tabBarItem", reinterpret_cast<void*>(imp_VC_tabBarItem));

    // 单例触摸路由器：配合 uikit.cc 的 hit_test_and_fire，将 UICollectionViewCell 点击派发至 delegate
    ObjcClass* router_cls = objc_register_builtin_class("_BirCollectionTapRouter", nsObj);
    objc_add_instance_method(router_cls, "_birCollectionCellTapped:",
                             reinterpret_cast<void*>(imp_CVTapRouter_cellTapped));
    if (!g_cv_tap_router) {
        g_cv_tap_router = static_cast<ObjcObject*>(objc_alloc_object(router_cls));
        if (g_cv_tap_router) g_cv_tap_router->refcount = 1000000;
    }

    // 1. UITabBarItem
    g_tab_item_cls = objc_register_builtin_class("UITabBarItem", nsObj);
    objc_add_class_method(g_tab_item_cls, "alloc", reinterpret_cast<void*>(imp_TabBarItem_alloc));
    objc_add_class_method(g_tab_item_cls, "new", reinterpret_cast<void*>(imp_TabBarItem_new));
    objc_add_instance_method(g_tab_item_cls, "init", reinterpret_cast<void*>(imp_TabBarItem_init));
    objc_add_instance_method(g_tab_item_cls, "initWithTitle:image:tag:",
                             reinterpret_cast<void*>(imp_TabBarItem_initWithTitleImageTag));
    objc_add_instance_method(g_tab_item_cls, "title", reinterpret_cast<void*>(imp_TabBarItem_title));
    objc_add_instance_method(g_tab_item_cls, "setTitle:", reinterpret_cast<void*>(imp_TabBarItem_setTitle));
    objc_add_instance_method(g_tab_item_cls, "image", reinterpret_cast<void*>(imp_TabBarItem_image));
    objc_add_instance_method(g_tab_item_cls, "setImage:", reinterpret_cast<void*>(imp_TabBarItem_setImage));
    objc_add_instance_method(g_tab_item_cls, "tag", reinterpret_cast<void*>(imp_TabBarItem_tag));
    objc_add_instance_method(g_tab_item_cls, "setTag:", reinterpret_cast<void*>(imp_TabBarItem_setTag));
    objc_add_instance_method(g_tab_item_cls, "badgeValue", reinterpret_cast<void*>(imp_TabBarItem_badgeValue));
    objc_add_instance_method(g_tab_item_cls, "setBadgeValue:", reinterpret_cast<void*>(imp_TabBarItem_setBadgeValue));

    // 2. UITabBarController（UIViewController 子类）
    g_tab_ctrl_cls = objc_register_builtin_class("UITabBarController", vc);
    objc_add_class_method(g_tab_ctrl_cls, "alloc", reinterpret_cast<void*>(imp_TabBarCtrl_alloc));
    objc_add_class_method(g_tab_ctrl_cls, "new", reinterpret_cast<void*>(imp_TabBarCtrl_new));
    objc_add_instance_method(g_tab_ctrl_cls, "init", reinterpret_cast<void*>(imp_TabBarCtrl_init));
    objc_add_instance_method(g_tab_ctrl_cls, "setViewControllers:",
                             reinterpret_cast<void*>(imp_TabBarCtrl_setViewControllers));
    objc_add_instance_method(g_tab_ctrl_cls, "setViewControllers:animated:",
                             reinterpret_cast<void*>(imp_TabBarCtrl_setViewControllersAnimated));
    objc_add_instance_method(g_tab_ctrl_cls, "viewControllers",
                             reinterpret_cast<void*>(imp_TabBarCtrl_viewControllers));
    objc_add_instance_method(g_tab_ctrl_cls, "selectedIndex",
                             reinterpret_cast<void*>(imp_TabBarCtrl_selectedIndex));
    objc_add_instance_method(g_tab_ctrl_cls, "setSelectedIndex:",
                             reinterpret_cast<void*>(imp_TabBarCtrl_setSelectedIndex));
    objc_add_instance_method(g_tab_ctrl_cls, "selectedViewController",
                             reinterpret_cast<void*>(imp_TabBarCtrl_selectedViewController));
    objc_add_instance_method(g_tab_ctrl_cls, "setSelectedViewController:",
                             reinterpret_cast<void*>(imp_TabBarCtrl_setSelectedViewController));

    // 3. UICollectionViewFlowLayout（NSObject 子类）
    g_flow_layout_cls = objc_register_builtin_class("UICollectionViewFlowLayout", nsObj);
    objc_add_class_method(g_flow_layout_cls, "alloc", reinterpret_cast<void*>(imp_FlowLayout_alloc));
    objc_add_class_method(g_flow_layout_cls, "new", reinterpret_cast<void*>(imp_FlowLayout_new));
    objc_add_instance_method(g_flow_layout_cls, "init", reinterpret_cast<void*>(imp_FlowLayout_init));
    objc_add_instance_method(g_flow_layout_cls, "setItemSize:",
                             reinterpret_cast<void*>(imp_FlowLayout_setItemSize));
    objc_add_instance_method(g_flow_layout_cls, "itemSize",
                             reinterpret_cast<void*>(imp_FlowLayout_itemSize));
    objc_add_instance_method(g_flow_layout_cls, "itemWidth",
                             reinterpret_cast<void*>(imp_FlowLayout_itemWidth));
    objc_add_instance_method(g_flow_layout_cls, "itemHeight",
                             reinterpret_cast<void*>(imp_FlowLayout_itemHeight));
    objc_add_instance_method(g_flow_layout_cls, "setMinimumLineSpacing:",
                             reinterpret_cast<void*>(imp_FlowLayout_setMinLineSpacing));
    objc_add_instance_method(g_flow_layout_cls, "minimumLineSpacing",
                             reinterpret_cast<void*>(imp_FlowLayout_minLineSpacing));
    objc_add_instance_method(g_flow_layout_cls, "setMinimumInteritemSpacing:",
                             reinterpret_cast<void*>(imp_FlowLayout_setMinInteritemSpacing));
    objc_add_instance_method(g_flow_layout_cls, "minimumInteritemSpacing",
                             reinterpret_cast<void*>(imp_FlowLayout_minInteritemSpacing));
    objc_add_instance_method(g_flow_layout_cls, "setSectionInset:",
                             reinterpret_cast<void*>(imp_FlowLayout_setSectionInset));
    objc_add_instance_method(g_flow_layout_cls, "setScrollDirection:",
                             reinterpret_cast<void*>(imp_FlowLayout_setScrollDirection));
    objc_add_instance_method(g_flow_layout_cls, "scrollDirection",
                             reinterpret_cast<void*>(imp_FlowLayout_scrollDirection));

    // 4. UICollectionViewCell（UIView 子类）
    g_cv_cell_cls = objc_register_builtin_class("UICollectionViewCell", view);
    objc_add_class_method(g_cv_cell_cls, "alloc", reinterpret_cast<void*>(imp_CVCell_alloc));
    objc_add_class_method(g_cv_cell_cls, "new", reinterpret_cast<void*>(imp_CVCell_new));
    objc_add_instance_method(g_cv_cell_cls, "init", reinterpret_cast<void*>(imp_CVCell_init));
    objc_add_instance_method(g_cv_cell_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_CVCell_initWithFrame));
    objc_add_instance_method(g_cv_cell_cls, "contentView",
                             reinterpret_cast<void*>(imp_CVCell_contentView));
    objc_add_instance_method(g_cv_cell_cls, "reuseIdentifier",
                             reinterpret_cast<void*>(imp_CVCell_reuseIdentifier));
    objc_add_instance_method(g_cv_cell_cls, "prepareForReuse",
                             reinterpret_cast<void*>(imp_CVCell_prepareForReuse));
    objc_add_instance_method(g_cv_cell_cls, "setSelected:",
                             reinterpret_cast<void*>(imp_CVCell_setSelected));
    objc_add_instance_method(g_cv_cell_cls, "isSelected",
                             reinterpret_cast<void*>(imp_CVCell_isSelected));
    objc_add_instance_method(g_cv_cell_cls, "setHighlighted:",
                             reinterpret_cast<void*>(imp_CVCell_setHighlighted));
    objc_add_instance_method(g_cv_cell_cls, "isHighlighted",
                             reinterpret_cast<void*>(imp_CVCell_isHighlighted));

    // 5. UICollectionView（UIScrollView 子类）
    g_cv_cls = objc_register_builtin_class("UICollectionView", scroll);
    objc_add_class_method(g_cv_cls, "alloc", reinterpret_cast<void*>(imp_CV_alloc));
    objc_add_class_method(g_cv_cls, "new", reinterpret_cast<void*>(imp_CV_new));
    objc_add_instance_method(g_cv_cls, "init", reinterpret_cast<void*>(imp_CV_init));
    objc_add_instance_method(g_cv_cls, "initWithFrame:", reinterpret_cast<void*>(imp_CV_initWithFrame));
    objc_add_instance_method(g_cv_cls, "initWithFrame:collectionViewLayout:",
                             reinterpret_cast<void*>(imp_CV_initWithFrameLayout));
    objc_add_instance_method(g_cv_cls, "collectionViewLayout",
                             reinterpret_cast<void*>(imp_CV_collectionViewLayout));
    objc_add_instance_method(g_cv_cls, "setCollectionViewLayout:",
                             reinterpret_cast<void*>(imp_CV_setCollectionViewLayout));
    objc_add_instance_method(g_cv_cls, "setDataSource:", reinterpret_cast<void*>(imp_CV_setDataSource));
    objc_add_instance_method(g_cv_cls, "dataSource", reinterpret_cast<void*>(imp_CV_dataSource));
    objc_add_instance_method(g_cv_cls, "setDelegate:", reinterpret_cast<void*>(imp_CV_setDelegate));
    objc_add_instance_method(g_cv_cls, "delegate", reinterpret_cast<void*>(imp_CV_delegate));
    objc_add_instance_method(g_cv_cls, "registerClass:forCellWithReuseIdentifier:",
                             reinterpret_cast<void*>(imp_CV_registerClass));
    objc_add_instance_method(g_cv_cls, "dequeueReusableCellWithReuseIdentifier:forIndexPath:",
                             reinterpret_cast<void*>(imp_CV_dequeueForIndexPath));
    objc_add_instance_method(g_cv_cls, "reloadData", reinterpret_cast<void*>(imp_CV_reloadData));
    objc_add_instance_method(g_cv_cls, "numberOfSections", reinterpret_cast<void*>(imp_CV_numberOfSections));
    objc_add_instance_method(g_cv_cls, "numberOfItemsInSection:",
                             reinterpret_cast<void*>(imp_CV_numberOfItemsInSection));
    objc_add_instance_method(g_cv_cls, "cellForItemAtIndexPath:",
                             reinterpret_cast<void*>(imp_CV_cellForItem));
    objc_add_instance_method(g_cv_cls, "indexPathsForSelectedItems",
                             reinterpret_cast<void*>(imp_CV_indexPathsForSelectedItems));
    objc_add_instance_method(g_cv_cls, "selectItemAtIndexPath:animated:scrollPosition:",
                             reinterpret_cast<void*>(imp_CV_selectItem));
    objc_add_instance_method(g_cv_cls, "deselectItemAtIndexPath:animated:",
                             reinterpret_cast<void*>(imp_CV_deselectItem));

    // 6. UISegmentedControl（UIControl 子类）
    g_seg_cls = objc_register_builtin_class("UISegmentedControl", ctrl);
    objc_add_class_method(g_seg_cls, "alloc", reinterpret_cast<void*>(imp_Seg_alloc));
    objc_add_class_method(g_seg_cls, "new", reinterpret_cast<void*>(imp_Seg_new));
    objc_add_instance_method(g_seg_cls, "init", reinterpret_cast<void*>(imp_Seg_init));
    objc_add_instance_method(g_seg_cls, "initWithFrame:", reinterpret_cast<void*>(imp_Seg_initWithFrame));
    objc_add_instance_method(g_seg_cls, "setFrame:", reinterpret_cast<void*>(imp_Seg_setFrame));
    objc_add_instance_method(g_seg_cls, "initWithItems:", reinterpret_cast<void*>(imp_Seg_initWithItems));
    objc_add_instance_method(g_seg_cls, "selectedSegmentIndex",
                             reinterpret_cast<void*>(imp_Seg_selectedSegmentIndex));
    objc_add_instance_method(g_seg_cls, "setSelectedSegmentIndex:",
                             reinterpret_cast<void*>(imp_Seg_setSelectedSegmentIndex));
    objc_add_instance_method(g_seg_cls, "numberOfSegments",
                             reinterpret_cast<void*>(imp_Seg_numberOfSegments));
    objc_add_instance_method(g_seg_cls, "titleForSegmentAtIndex:",
                             reinterpret_cast<void*>(imp_Seg_titleForSegmentAtIndex));
    objc_add_instance_method(g_seg_cls, "setTitle:forSegmentAtIndex:",
                             reinterpret_cast<void*>(imp_Seg_setTitleForSegment));
    objc_add_instance_method(g_seg_cls, "insertSegmentWithTitle:atIndex:animated:",
                             reinterpret_cast<void*>(imp_Seg_insertSegment));
    objc_add_instance_method(g_seg_cls, "removeAllSegments",
                             reinterpret_cast<void*>(imp_Seg_removeAllSegments));

    // 7. UISlider（UIControl 子类）
    g_slider_cls = objc_register_builtin_class("UISlider", ctrl);
    objc_add_class_method(g_slider_cls, "alloc", reinterpret_cast<void*>(imp_Slider_alloc));
    objc_add_class_method(g_slider_cls, "new", reinterpret_cast<void*>(imp_Slider_new));
    objc_add_instance_method(g_slider_cls, "init", reinterpret_cast<void*>(imp_Slider_init));
    objc_add_instance_method(g_slider_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_Slider_initWithFrame));
    objc_add_instance_method(g_slider_cls, "setFrame:", reinterpret_cast<void*>(imp_Slider_setFrame));
    objc_add_instance_method(g_slider_cls, "setMinimumValue:",
                             reinterpret_cast<void*>(imp_Slider_setMinValue));
    objc_add_instance_method(g_slider_cls, "minimumValue", reinterpret_cast<void*>(imp_Slider_minValue));
    objc_add_instance_method(g_slider_cls, "setMaximumValue:",
                             reinterpret_cast<void*>(imp_Slider_setMaxValue));
    objc_add_instance_method(g_slider_cls, "maximumValue", reinterpret_cast<void*>(imp_Slider_maxValue));
    objc_add_instance_method(g_slider_cls, "setValue:", reinterpret_cast<void*>(imp_Slider_setValue));
    objc_add_instance_method(g_slider_cls, "setValue:animated:",
                             reinterpret_cast<void*>(imp_Slider_setValueAnimated));
    objc_add_instance_method(g_slider_cls, "value", reinterpret_cast<void*>(imp_Slider_value));
    objc_add_instance_method(g_slider_cls, "setContinuous:",
                             reinterpret_cast<void*>(imp_Slider_setContinuous));
    objc_add_instance_method(g_slider_cls, "isContinuous",
                             reinterpret_cast<void*>(imp_Slider_isContinuous));

    // 8. UIProgressView（UIView 子类）
    g_progress_cls = objc_register_builtin_class("UIProgressView", view);
    objc_add_class_method(g_progress_cls, "alloc", reinterpret_cast<void*>(imp_Progress_alloc));
    objc_add_class_method(g_progress_cls, "new", reinterpret_cast<void*>(imp_Progress_new));
    objc_add_instance_method(g_progress_cls, "init", reinterpret_cast<void*>(imp_Progress_init));
    objc_add_instance_method(g_progress_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_Progress_initWithFrame));
    objc_add_instance_method(g_progress_cls, "setFrame:", reinterpret_cast<void*>(imp_Progress_setFrame));
    objc_add_instance_method(g_progress_cls, "initWithProgressViewStyle:",
                             reinterpret_cast<void*>(imp_Progress_initWithStyle));
    objc_add_instance_method(g_progress_cls, "setProgress:",
                             reinterpret_cast<void*>(imp_Progress_setProgress));
    objc_add_instance_method(g_progress_cls, "setProgress:animated:",
                             reinterpret_cast<void*>(imp_Progress_setProgressAnimated));
    objc_add_instance_method(g_progress_cls, "progress", reinterpret_cast<void*>(imp_Progress_progress));
    objc_add_instance_method(g_progress_cls, "setProgressViewStyle:",
                             reinterpret_cast<void*>(imp_Progress_setStyle));
    objc_add_instance_method(g_progress_cls, "progressViewStyle",
                             reinterpret_cast<void*>(imp_Progress_style));
}

} // namespace bir
