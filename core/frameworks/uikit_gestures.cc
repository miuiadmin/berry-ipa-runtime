// UIKit 手势识别器与 UIScrollView 实时拖拽滚动引擎洁净室实现：
// UIGestureRecognizer / UITapGestureRecognizer / UIPanGestureRecognizer / UISwipeGestureRecognizer、
// UIView -addGestureRecognizer: / -removeGestureRecognizer:、UIScrollView contentSize / contentOffset / delegate
// 与 uikit_dispatch_touch_event(phase, x, y) 完整触摸生命周期派发。
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

namespace {

constexpr int kTouchPhaseBegan     = 0;
constexpr int kTouchPhaseMoved     = 1;
constexpr int kTouchPhaseEnded     = 2;
constexpr int kTouchPhaseCancelled = 3;

constexpr int64_t kGestureStatePossible  = 0;
constexpr int64_t kGestureStateBegan     = 1;
constexpr int64_t kGestureStateChanged   = 2;
constexpr int64_t kGestureStateEnded     = 3;
constexpr int64_t kGestureStateCancelled = 4;
constexpr int64_t kGestureStateFailed    = 5;

constexpr uint64_t kSwipeDirRight = 1ull << 0;
constexpr uint64_t kSwipeDirLeft  = 1ull << 1;
constexpr uint64_t kSwipeDirUp    = 1ull << 2;
constexpr uint64_t kSwipeDirDown  = 1ull << 3;

constexpr double kTapMaxDistancePx   = 16.0;
constexpr double kSwipeMinDistancePx = 40.0;

// ABI 与 Darwin ARM64 / x86_64 的 CGPoint / CGSize 完全一致（2 个 double，按 HFA/XMM 返回）
struct CGPointCompat {
    double x = 0.0;
    double y = 0.0;
};

struct CGSizeCompat {
    double width = 0.0;
    double height = 0.0;
};

static_assert(sizeof(CGPointCompat) == 16 && sizeof(CGSizeCompat) == 16,
              "CGPointCompat and CGSizeCompat must match 64-bit Darwin ABI");

enum class GestureKind {
    Base = 0,
    Tap,
    Pan,
    Swipe,
};

struct GestureTargetAction {
    void* target = nullptr;
    std::string action;
};

struct GestureState {
    GestureKind kind = GestureKind::Base;
    BirViewObj* view = nullptr;
    std::vector<GestureTargetAction> targets;
    int64_t state = kGestureStatePossible;
    bool enabled = true;

    // 触摸坐标与平移追踪（窗口坐标系）
    double touch_start_x = 0.0;
    double touch_start_y = 0.0;
    double touch_last_x = 0.0;
    double touch_last_y = 0.0;
    double translation_x = 0.0;
    double translation_y = 0.0;
    double velocity_x = 0.0;
    double velocity_y = 0.0;

    // Tap / Swipe / Pan 子类配置与瞬时标记
    int64_t number_of_taps_required = 1;
    int64_t number_of_touches_required = 1;
    uint64_t swipe_direction = kSwipeDirRight;
    bool pan_started = false;
    bool fired_in_gesture = false;
};

struct ScrollViewState {
    double content_w = 0.0;
    double content_h = 0.0;
    bool has_explicit_content_size = false;
    double offset_x = 0.0;
    double offset_y = 0.0;
    void* delegate = nullptr;
    bool scroll_enabled = true;
};

struct HitNode {
    BirViewObj* view = nullptr;
    int origin_x = 0;
    int origin_y = 0;
};

struct ActiveTouchSession {
    bool active = false;
    int start_x = 0;
    int start_y = 0;
    int last_x = 0;
    int last_y = 0;
    double max_dist_sq = 0.0;
    bool did_scroll = false;
    BirViewObj* active_scroll_view = nullptr;
    std::vector<void*> active_recognizers;
};

struct ActionDispatchItem {
    void* recognizer = nullptr;
    std::vector<GestureTargetAction> targets;
};

std::mutex g_gesture_mu;
std::unordered_map<const void*, GestureState> g_gesture_states;
std::unordered_map<const BirViewObj*, std::vector<void*>> g_view_gestures;
std::unordered_map<const BirViewObj*, ScrollViewState> g_scroll_states;
ActiveTouchSession g_touch{};

ObjcClass* g_gesture_cls = nullptr;
ObjcClass* g_tap_cls = nullptr;
ObjcClass* g_pan_cls = nullptr;
ObjcClass* g_swipe_cls = nullptr;
ObjcClass* g_uiview_cls = nullptr;
ObjcClass* g_scrollview_cls = nullptr;
ObjcClass* g_tableview_cls = nullptr;

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

bool is_kind_of_class(const void* obj, const ObjcClass* target_cls) {
    if (!obj || !target_cls) return false;
    const auto* hdr = static_cast<const ObjcObject*>(obj);
    for (const ObjcClass* c = hdr->isa; c; c = c->superclass) {
        if (c == target_cls) return true;
    }
    return false;
}

GestureKind detect_gesture_kind(const void* obj) {
    if (is_kind_of_class(obj, g_tap_cls)) return GestureKind::Tap;
    if (is_kind_of_class(obj, g_pan_cls)) return GestureKind::Pan;
    if (is_kind_of_class(obj, g_swipe_cls)) return GestureKind::Swipe;
    return GestureKind::Base;
}

GestureState& get_or_init_gesture_locked(const void* rec) {
    auto it = g_gesture_states.find(rec);
    if (it != g_gesture_states.end()) return it->second;
    auto& st = g_gesture_states[rec];
    st.kind = detect_gesture_kind(rec);
    return st;
}

void mark_uikit_dirty() {
    uikit_set_key_window(uikit_get_key_window());
}

bool is_view_hidden(const BirViewObj* v) {
    if (!v) return true;
    void* obj = const_cast<BirViewObj*>(v);
    if (void* imp = bir_objc_lookup_imp(obj, "isHidden")) {
        return reinterpret_cast<int (*)(void*, const char*)>(imp)(obj, "isHidden") != 0;
    }
    return false;
}

bool find_hit_chain(BirViewObj* v, int tx, int ty, int ox, int oy, std::vector<HitNode>& chain) {
    if (!v || is_view_hidden(v)) return false;
    int left = ox + static_cast<int>(v->frame.x);
    int top = oy + static_cast<int>(v->frame.y);
    int right = left + static_cast<int>(v->frame.w);
    int bottom = top + static_cast<int>(v->frame.h);
    if (tx < left || tx >= right || ty < top || ty >= bottom) return false;

    chain.push_back(HitNode{v, left, top});
    // 子视图逆序（最上层）优先命中
    for (auto it = v->subviews.rbegin(); it != v->subviews.rend(); ++it) {
        if (find_hit_chain(*it, tx, ty, left, top, chain)) {
            return true;
        }
    }
    return true;
}

bool find_view_origin(const BirViewObj* cur, const BirViewObj* target, double ox, double oy,
                      double& out_x, double& out_y) {
    if (!cur || !target) return false;
    double vx = ox + cur->frame.x;
    double vy = oy + cur->frame.y;
    if (cur == target) {
        out_x = vx;
        out_y = vy;
        return true;
    }
    for (const BirViewObj* sub : cur->subviews) {
        if (find_view_origin(sub, target, vx, vy, out_x, out_y)) return true;
    }
    return false;
}

void fire_dispatch_items(const std::vector<ActionDispatchItem>& items) {
    for (const auto& item : items) {
        for (const auto& ta : item.targets) {
            if (!ta.target || ta.action.empty()) continue;
            if (void* imp = bir_objc_lookup_imp(ta.target, ta.action.c_str())) {
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(
                    ta.target, ta.action.c_str(), item.recognizer);
            }
        }
    }
}

uint64_t detect_swipe_direction(double dx, double dy) {
    double adx = std::fabs(dx);
    double ady = std::fabs(dy);
    if (adx >= ady && adx > kSwipeMinDistancePx) {
        return (dx > 0.0) ? kSwipeDirRight : kSwipeDirLeft;
    }
    if (ady > adx && ady > kSwipeMinDistancePx) {
        return (dy < 0.0) ? kSwipeDirUp : kSwipeDirDown;
    }
    return 0ull;
}

void* resolve_scroll_delegate(BirViewObj* sv, void* stored_delegate) {
    if (stored_delegate) return stored_delegate;
    if (!sv) return nullptr;
    if (void* del_imp = bir_objc_lookup_imp(sv, "delegate")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(del_imp)(sv, "delegate");
    }
    return nullptr;
}

void notify_scroll_delegate(BirViewObj* sv, void* stored_delegate) {
    void* del = resolve_scroll_delegate(sv, stored_delegate);
    if (!del) return;
    if (void* imp = bir_objc_lookup_imp(del, "scrollViewDidScroll:")) {
        reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(del, "scrollViewDidScroll:", sv);
    }
}

double effective_scroll_content_width_locked(const BirViewObj* sv, const ScrollViewState& st) {
    if (st.has_explicit_content_size) return st.content_w;
    if (st.content_w > 0.0) return st.content_w;
    return sv ? sv->frame.w : 0.0;
}

double effective_scroll_content_height_locked(const BirViewObj* sv, const ScrollViewState& st) {
    if (st.has_explicit_content_size) return st.content_h;
    if (st.content_h > 0.0) return st.content_h;
    if (sv && g_tableview_cls && is_kind_of_class(sv, g_tableview_cls)) {
        double max_bottom = 0.0;
        for (const BirViewObj* sub : sv->subviews) {
            if (!sub) continue;
            double unshifted_bottom = (sub->frame.y + st.offset_y) + sub->frame.h;
            if (unshifted_bottom > max_bottom) max_bottom = unshifted_bottom;
        }
        return max_bottom;
    }
    return 0.0;
}

// 在拖拽增量下更新 UIScrollView 的 contentOffset、平移直接子视图并通知 delegate
bool apply_scroll_drag(BirViewObj* sv, int step_dx, int step_dy) {
    if (!sv || (step_dx == 0 && step_dy == 0)) return false;

    void* stored_delegate = nullptr;
    bool moved = false;
    {
        std::lock_guard<std::mutex> lk(g_gesture_mu);
        auto& st = g_scroll_states[sv];
        if (!st.scroll_enabled) return false;

        double eff_w = effective_scroll_content_width_locked(sv, st);
        double eff_h = effective_scroll_content_height_locked(sv, st);
        double max_x = std::max(0.0, eff_w - sv->frame.w);
        double max_y = std::max(0.0, eff_h - sv->frame.h);

        // 手指向上/向左拖拽（delta < 0）使 contentOffset 增大，子视图向同方向平移
        double next_x = std::clamp(st.offset_x - static_cast<double>(step_dx), 0.0, max_x);
        double next_y = std::clamp(st.offset_y - static_cast<double>(step_dy), 0.0, max_y);
        double applied_dx = next_x - st.offset_x;
        double applied_dy = next_y - st.offset_y;

        if (applied_dx != 0.0 || applied_dy != 0.0) {
            st.offset_x = next_x;
            st.offset_y = next_y;
            for (BirViewObj* sub : sv->subviews) {
                if (!sub) continue;
                sub->frame.x -= applied_dx;
                sub->frame.y -= applied_dy;
            }
            stored_delegate = st.delegate;
            moved = true;
        }
    }

    if (moved) {
        notify_scroll_delegate(sv, stored_delegate);
        mark_uikit_dirty();
    }
    return moved;
}

void imp_Gesture_noop_int(void*, const char*, int) {}
void imp_Gesture_noop_ptr(void*, const char*, void*) {}
int imp_Gesture_int0(void*, const char*) { return 0; }
int imp_Gesture_int1(void*, const char*) { return 1; }
void* imp_Gesture_ptr0(void*, const char*) { return nullptr; }
// ---- UIGestureRecognizer ----
void* imp_Gesture_alloc(void* cls, const char*) {
    return objc_alloc_object(static_cast<ObjcClass*>(cls));
}

void* imp_Gesture_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    (void)get_or_init_gesture_locked(self);
    return self;
}

void* imp_Gesture_new(void* cls, const char*) {
    void* obj = imp_Gesture_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_Gesture_init(obj, "init");
}

void* imp_Gesture_initWithTarget(void* self, const char*, void* target, const char* action) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto& st = get_or_init_gesture_locked(self);
    st.targets.clear();
    if (target && action && action[0] != '\0') {
        st.targets.push_back(GestureTargetAction{target, action});
    }
    return self;
}

void imp_Gesture_addTarget(void* self, const char*, void* target, const char* action) {
    if (!self || !target || !action || action[0] == '\0') return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto& st = get_or_init_gesture_locked(self);
    for (const auto& ta : st.targets) {
        if (ta.target == target && ta.action == action) return;
    }
    st.targets.push_back(GestureTargetAction{target, action});
}

void imp_Gesture_removeTarget(void* self, const char*, void* target, const char* action) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_gesture_states.find(self);
    if (it == g_gesture_states.end()) return;
    auto& vec = it->second.targets;
    vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const GestureTargetAction& ta) {
                  bool target_match = (target == nullptr || ta.target == target);
                  bool action_match = (action == nullptr || action[0] == '\0' || ta.action == action);
                  return target_match && action_match;
              }),
              vec.end());
}

int64_t imp_Gesture_state(void* self, const char*) {
    if (!self) return kGestureStatePossible;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).state;
}

void imp_Gesture_setState(void* self, const char*, int64_t state) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    get_or_init_gesture_locked(self).state = state;
}

void imp_Gesture_setEnabled(void* self, const char*, int enabled) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    get_or_init_gesture_locked(self).enabled = (enabled != 0);
}

int imp_Gesture_isEnabled(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).enabled ? 1 : 0;
}

void* imp_Gesture_view(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).view;
}

CGPointCompat imp_Gesture_locationInView(void* self, const char*, void* view_ptr) {
    if (!self) return CGPointCompat{0.0, 0.0};
    double wx = 0.0;
    double wy = 0.0;
    {
        std::lock_guard<std::mutex> lk(g_gesture_mu);
        const auto& st = get_or_init_gesture_locked(self);
        wx = st.touch_last_x;
        wy = st.touch_last_y;
    }
    if (!view_ptr) return CGPointCompat{wx, wy};

    const auto* target = static_cast<const BirViewObj*>(view_ptr);
    double vx = 0.0;
    double vy = 0.0;
    if (const BirViewObj* root = uikit_get_key_window();
        root && find_view_origin(root, target, 0.0, 0.0, vx, vy)) {
        return CGPointCompat{wx - vx, wy - vy};
    }
    return CGPointCompat{wx - target->frame.x, wy - target->frame.y};
}

double imp_Gesture_locationX(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).touch_last_x;
}

double imp_Gesture_locationY(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).touch_last_y;
}

// ---- UITapGestureRecognizer ----
void imp_Tap_setNumberOfTapsRequired(void* self, const char*, int64_t taps) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    get_or_init_gesture_locked(self).number_of_taps_required = (taps > 0) ? taps : 1;
}

int64_t imp_Tap_numberOfTapsRequired(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).number_of_taps_required;
}

void imp_Tap_setNumberOfTouchesRequired(void* self, const char*, int64_t touches) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    get_or_init_gesture_locked(self).number_of_touches_required = (touches > 0) ? touches : 1;
}

int64_t imp_Tap_numberOfTouchesRequired(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).number_of_touches_required;
}

// ---- UIPanGestureRecognizer ----
CGPointCompat imp_Pan_translationInView(void* self, const char*, void*) {
    if (!self) return CGPointCompat{0.0, 0.0};
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    const auto& st = get_or_init_gesture_locked(self);
    return CGPointCompat{st.translation_x, st.translation_y};
}

void imp_Pan_setTranslationInView(void* self, const char*, double tx, double ty, void*) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto& st = get_or_init_gesture_locked(self);
    st.translation_x = tx;
    st.translation_y = ty;
}

double imp_Pan_translationX(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).translation_x;
}

double imp_Pan_translationY(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).translation_y;
}

CGPointCompat imp_Pan_velocityInView(void* self, const char*, void*) {
    if (!self) return CGPointCompat{0.0, 0.0};
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    const auto& st = get_or_init_gesture_locked(self);
    return CGPointCompat{st.velocity_x, st.velocity_y};
}

// ---- UISwipeGestureRecognizer ----
void imp_Swipe_setDirection(void* self, const char*, uint64_t direction) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    get_or_init_gesture_locked(self).swipe_direction = direction;
}

uint64_t imp_Swipe_direction(void* self, const char*) {
    if (!self) return kSwipeDirRight;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    return get_or_init_gesture_locked(self).swipe_direction;
}

// ---- UIView 手势附着扩展 ----
void imp_UIView_addGestureRecognizer(void* self, const char*, void* recognizer) {
    if (!self || !recognizer) return;
    auto* view = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto& st = get_or_init_gesture_locked(recognizer);
    if (st.view && st.view != view) {
        auto old_it = g_view_gestures.find(st.view);
        if (old_it != g_view_gestures.end()) {
            auto& vec = old_it->second;
            vec.erase(std::remove(vec.begin(), vec.end(), recognizer), vec.end());
        }
    }
    st.view = view;
    auto& list = g_view_gestures[view];
    if (std::find(list.begin(), list.end(), recognizer) == list.end()) {
        list.push_back(recognizer);
    }
}

void imp_UIView_removeGestureRecognizer(void* self, const char*, void* recognizer) {
    if (!self || !recognizer) return;
    auto* view = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_view_gestures.find(view);
    if (it != g_view_gestures.end()) {
        auto& vec = it->second;
        vec.erase(std::remove(vec.begin(), vec.end(), recognizer), vec.end());
    }
    auto git = g_gesture_states.find(recognizer);
    if (git != g_gesture_states.end() && git->second.view == view) {
        git->second.view = nullptr;
    }
}

void* imp_UIView_gestureRecognizers(void* self, const char*) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!self || !arr) return arr;

    std::vector<void*> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_gesture_mu);
        auto it = g_view_gestures.find(static_cast<BirViewObj*>(self));
        if (it != g_view_gestures.end()) snapshot = it->second;
    }
    if (void* add_imp = bir_objc_lookup_imp(arr, "addObject:")) {
        auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
        for (void* rec : snapshot) {
            add_fn(arr, "addObject:", rec);
        }
    }
    return arr;
}

// ---- UIScrollView 增强实现 ----
void imp_UIScrollView_setContentSize(void* self, const char*, double w, double h) {
    if (!self) return;
    auto* sv = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_gesture_mu);
        auto& st = g_scroll_states[sv];
        st.content_w = (w > 0.0) ? w : 0.0;
        st.content_h = (h > 0.0) ? h : 0.0;
        st.has_explicit_content_size = true;
    }
    mark_uikit_dirty();
}

CGSizeCompat imp_UIScrollView_contentSize(void* self, const char*) {
    if (!self) return CGSizeCompat{0.0, 0.0};
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    if (it == g_scroll_states.end()) return CGSizeCompat{0.0, 0.0};
    return CGSizeCompat{it->second.content_w, it->second.content_h};
}

double imp_UIScrollView_contentWidth(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it != g_scroll_states.end()) ? it->second.content_w : 0.0;
}

double imp_UIScrollView_contentHeight(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it != g_scroll_states.end()) ? it->second.content_h : 0.0;
}

void set_scroll_content_offset_impl(BirViewObj* sv, double x, double y) {
    if (!sv) return;
    void* stored_delegate = nullptr;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_gesture_mu);
        auto& st = g_scroll_states[sv];
        double applied_dx = x - st.offset_x;
        double applied_dy = y - st.offset_y;
        st.offset_x = x;
        st.offset_y = y;
        if (applied_dx != 0.0 || applied_dy != 0.0) {
            for (BirViewObj* sub : sv->subviews) {
                if (!sub) continue;
                sub->frame.x -= applied_dx;
                sub->frame.y -= applied_dy;
            }
            stored_delegate = st.delegate;
            changed = true;
        }
    }
    if (changed) {
        notify_scroll_delegate(sv, stored_delegate);
        mark_uikit_dirty();
    }
}

void imp_UIScrollView_setContentOffset(void* self, const char*, double x, double y) {
    set_scroll_content_offset_impl(static_cast<BirViewObj*>(self), x, y);
}

void imp_UIScrollView_setContentOffsetAnimated(void* self, const char*, double x, double y, int) {
    set_scroll_content_offset_impl(static_cast<BirViewObj*>(self), x, y);
}

CGPointCompat imp_UIScrollView_contentOffset(void* self, const char*) {
    if (!self) return CGPointCompat{0.0, 0.0};
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    if (it == g_scroll_states.end()) return CGPointCompat{0.0, 0.0};
    return CGPointCompat{it->second.offset_x, it->second.offset_y};
}

double imp_UIScrollView_contentOffsetX(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it != g_scroll_states.end()) ? it->second.offset_x : 0.0;
}

double imp_UIScrollView_contentOffsetY(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it != g_scroll_states.end()) ? it->second.offset_y : 0.0;
}

void imp_UIScrollView_setDelegate(void* self, const char*, void* del) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    g_scroll_states[static_cast<BirViewObj*>(self)].delegate = del;
}

void* imp_UIScrollView_delegate(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it != g_scroll_states.end()) ? it->second.delegate : nullptr;
}

void imp_UIScrollView_setScrollEnabled(void* self, const char*, int enabled) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    g_scroll_states[static_cast<BirViewObj*>(self)].scroll_enabled = (enabled != 0);
}

int imp_UIScrollView_isScrollEnabled(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_gesture_mu);
    auto it = g_scroll_states.find(static_cast<BirViewObj*>(self));
    return (it == g_scroll_states.end() || it->second.scroll_enabled) ? 1 : 0;
}

} // namespace

bool uikit_dispatch_touch_event(int phase, int x, int y) {
    if (phase == kTouchPhaseBegan) {
        BirViewObj* root = uikit_get_key_window();
        if (!root) {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            g_touch = ActiveTouchSession{};
            return false;
        }

        std::vector<HitNode> chain;
        if (!find_hit_chain(root, x, y, 0, 0, chain) || chain.empty()) {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            g_touch = ActiveTouchSession{};
            return false;
        }

        std::lock_guard<std::mutex> lk(g_gesture_mu);
        g_touch = ActiveTouchSession{};
        g_touch.active = true;
        g_touch.start_x = x;
        g_touch.start_y = y;
        g_touch.last_x = x;
        g_touch.last_y = y;

        // 沿命中链自底向上收集最深层 UIScrollView 与已启用的手势识别器
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            BirViewObj* v = it->view;
            if (!g_touch.active_scroll_view && g_scrollview_cls && is_kind_of_class(v, g_scrollview_cls)) {
                g_touch.active_scroll_view = v;
            }
            auto git = g_view_gestures.find(v);
            if (git != g_view_gestures.end()) {
                for (void* rec : git->second) {
                    if (!rec) continue;
                    auto& st = get_or_init_gesture_locked(rec);
                    if (!st.enabled) continue;
                    st.state = kGestureStatePossible;
                    st.touch_start_x = static_cast<double>(x);
                    st.touch_start_y = static_cast<double>(y);
                    st.touch_last_x = static_cast<double>(x);
                    st.touch_last_y = static_cast<double>(y);
                    st.translation_x = 0.0;
                    st.translation_y = 0.0;
                    st.velocity_x = 0.0;
                    st.velocity_y = 0.0;
                    st.pan_started = false;
                    st.fired_in_gesture = false;
                    g_touch.active_recognizers.push_back(rec);
                }
            }
        }
        return true;
    }

    if (phase == kTouchPhaseMoved) {
        std::vector<ActionDispatchItem> to_fire;
        BirViewObj* scroll_view = nullptr;
        int step_dx = 0;
        int step_dy = 0;

        {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            if (!g_touch.active) return false;

            step_dx = x - g_touch.last_x;
            step_dy = y - g_touch.last_y;
            g_touch.last_x = x;
            g_touch.last_y = y;

            double total_dx = static_cast<double>(x - g_touch.start_x);
            double total_dy = static_cast<double>(y - g_touch.start_y);
            double dist_sq = total_dx * total_dx + total_dy * total_dy;
            if (dist_sq > g_touch.max_dist_sq) g_touch.max_dist_sq = dist_sq;

            scroll_view = g_touch.active_scroll_view;
            uint64_t swipe_dir = detect_swipe_direction(total_dx, total_dy);

            for (void* rec : g_touch.active_recognizers) {
                auto& st = get_or_init_gesture_locked(rec);
                if (!st.enabled) continue;
                st.touch_last_x = static_cast<double>(x);
                st.touch_last_y = static_cast<double>(y);

                if (st.kind == GestureKind::Pan) {
                    st.translation_x += static_cast<double>(step_dx);
                    st.translation_y += static_cast<double>(step_dy);
                    st.velocity_x = static_cast<double>(step_dx) / 0.016;
                    st.velocity_y = static_cast<double>(step_dy) / 0.016;
                    if (!st.pan_started) {
                        st.pan_started = true;
                        st.state = kGestureStateBegan;
                    } else {
                        st.state = kGestureStateChanged;
                    }
                    to_fire.push_back(ActionDispatchItem{rec, st.targets});
                } else if (st.kind == GestureKind::Swipe && !st.fired_in_gesture && swipe_dir != 0ull) {
                    if ((st.swipe_direction & swipe_dir) != 0ull) {
                        st.fired_in_gesture = true;
                        st.state = kGestureStateEnded;
                        to_fire.push_back(ActionDispatchItem{rec, st.targets});
                    }
                }
            }
        }

        bool handled = !to_fire.empty();
        if (handled) {
            fire_dispatch_items(to_fire);
        }

        if (scroll_view && apply_scroll_drag(scroll_view, step_dx, step_dy)) {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            if (g_touch.active && g_touch.active_scroll_view == scroll_view) {
                g_touch.did_scroll = true;
            }
            handled = true;
        }

        if (handled) mark_uikit_dirty();
        return handled;
    }

    if (phase == kTouchPhaseEnded) {
        std::vector<ActionDispatchItem> to_fire;
        BirViewObj* scroll_view = nullptr;
        int step_dx = 0;
        int step_dy = 0;
        bool is_small_drag = false;
        bool did_scroll = false;

        {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            if (!g_touch.active) return false;

            step_dx = x - g_touch.last_x;
            step_dy = y - g_touch.last_y;
            g_touch.last_x = x;
            g_touch.last_y = y;

            double total_dx = static_cast<double>(x - g_touch.start_x);
            double total_dy = static_cast<double>(y - g_touch.start_y);
            double dist_sq = total_dx * total_dx + total_dy * total_dy;
            if (dist_sq > g_touch.max_dist_sq) g_touch.max_dist_sq = dist_sq;

            is_small_drag = (g_touch.max_dist_sq < kTapMaxDistancePx * kTapMaxDistancePx);
            did_scroll = g_touch.did_scroll;
            scroll_view = g_touch.active_scroll_view;

            uint64_t swipe_dir = detect_swipe_direction(total_dx, total_dy);
            std::vector<void*> recs = std::move(g_touch.active_recognizers);
            g_touch = ActiveTouchSession{};

            for (void* rec : recs) {
                auto& st = get_or_init_gesture_locked(rec);
                if (!st.enabled) continue;
                st.touch_last_x = static_cast<double>(x);
                st.touch_last_y = static_cast<double>(y);

                if (st.kind == GestureKind::Tap) {
                    if (is_small_drag) {
                        st.fired_in_gesture = true;
                        st.state = kGestureStateEnded;
                        to_fire.push_back(ActionDispatchItem{rec, st.targets});
                    } else {
                        st.state = kGestureStateFailed;
                    }
                } else if (st.kind == GestureKind::Pan) {
                    if (st.pan_started || step_dx != 0 || step_dy != 0) {
                        st.translation_x += static_cast<double>(step_dx);
                        st.translation_y += static_cast<double>(step_dy);
                        st.velocity_x = static_cast<double>(step_dx) / 0.016;
                        st.velocity_y = static_cast<double>(step_dy) / 0.016;
                        st.state = kGestureStateEnded;
                        to_fire.push_back(ActionDispatchItem{rec, st.targets});
                    } else {
                        st.state = kGestureStateFailed;
                    }
                } else if (st.kind == GestureKind::Swipe) {
                    if (!st.fired_in_gesture) {
                        if (swipe_dir != 0ull && (st.swipe_direction & swipe_dir) != 0ull) {
                            st.fired_in_gesture = true;
                            st.state = kGestureStateEnded;
                            to_fire.push_back(ActionDispatchItem{rec, st.targets});
                        } else {
                            st.state = kGestureStateFailed;
                        }
                    }
                }
            }
        }

        bool handled = !to_fire.empty();
        if (handled) {
            fire_dispatch_items(to_fire);
        }

        if (scroll_view && !is_small_drag && (step_dx != 0 || step_dy != 0)) {
            if (apply_scroll_drag(scroll_view, step_dx, step_dy)) {
                did_scroll = true;
                handled = true;
            }
        }

        // 小幅位移（<16px）抬手时委托给 uikit_dispatch_touch，确保滚动容器内的 UIButton / UITableViewCell 正常点击
        if (is_small_drag) {
            if (uikit_dispatch_touch(x, y)) {
                handled = true;
            }
        }

        if (handled || did_scroll) mark_uikit_dirty();
        return handled || did_scroll;
    }

    if (phase == kTouchPhaseCancelled) {
        std::vector<ActionDispatchItem> to_fire;
        {
            std::lock_guard<std::mutex> lk(g_gesture_mu);
            if (!g_touch.active) return false;
            std::vector<void*> recs = std::move(g_touch.active_recognizers);
            g_touch = ActiveTouchSession{};

            for (void* rec : recs) {
                auto& st = get_or_init_gesture_locked(rec);
                if (!st.enabled) continue;
                bool notify_cancel = (st.kind == GestureKind::Pan && st.pan_started);
                st.state = kGestureStateCancelled;
                if (notify_cancel) {
                    to_fire.push_back(ActionDispatchItem{rec, st.targets});
                }
            }
        }
        if (!to_fire.empty()) {
            fire_dispatch_items(to_fire);
            mark_uikit_dirty();
        }
        return true;
    }

    return false;
}

void register_uikit_gesture_classes() {
    ObjcClass* nsObj = get_cls("NSObject");
    if (!nsObj) nsObj = objc_register_builtin_class("NSObject", nullptr);

    ObjcClass* resp = get_cls("UIResponder");
    if (!resp) resp = objc_register_builtin_class("UIResponder", nsObj);

    g_uiview_cls = get_cls("UIView");
    if (!g_uiview_cls) g_uiview_cls = objc_register_builtin_class("UIView", resp);

    g_scrollview_cls = get_cls("UIScrollView");
    if (!g_scrollview_cls) g_scrollview_cls = objc_register_builtin_class("UIScrollView", g_uiview_cls);

    g_tableview_cls = get_cls("UITableView");

    // 1. UIGestureRecognizer 基类（NSObject 子类）
    g_gesture_cls = objc_register_builtin_class("UIGestureRecognizer", nsObj);
    objc_add_instance_method(g_gesture_cls, "setCancelsTouchesInView:", reinterpret_cast<void*>(imp_Gesture_noop_int));
    objc_add_instance_method(g_gesture_cls, "cancelsTouchesInView", reinterpret_cast<void*>(imp_Gesture_int0));
    objc_add_instance_method(g_gesture_cls, "setDelaysTouchesBegan:", reinterpret_cast<void*>(imp_Gesture_noop_int));
    objc_add_instance_method(g_gesture_cls, "delaysTouchesBegan", reinterpret_cast<void*>(imp_Gesture_int0));
    objc_add_instance_method(g_gesture_cls, "setDelaysTouchesEnded:", reinterpret_cast<void*>(imp_Gesture_noop_int));
    objc_add_instance_method(g_gesture_cls, "delaysTouchesEnded", reinterpret_cast<void*>(imp_Gesture_int0));
    objc_add_instance_method(g_gesture_cls, "setDelegate:", reinterpret_cast<void*>(imp_Gesture_noop_ptr));
    objc_add_instance_method(g_gesture_cls, "delegate", reinterpret_cast<void*>(imp_Gesture_ptr0));
    objc_add_instance_method(g_gesture_cls, "setEnabled:", reinterpret_cast<void*>(imp_Gesture_noop_int));
    objc_add_instance_method(g_gesture_cls, "isEnabled", reinterpret_cast<void*>(imp_Gesture_int1));
    objc_add_class_method(g_gesture_cls, "alloc", reinterpret_cast<void*>(imp_Gesture_alloc));
    objc_add_class_method(g_gesture_cls, "new", reinterpret_cast<void*>(imp_Gesture_new));
    objc_add_instance_method(g_gesture_cls, "init", reinterpret_cast<void*>(imp_Gesture_init));
    objc_add_instance_method(g_gesture_cls, "initWithTarget:action:",
                             reinterpret_cast<void*>(imp_Gesture_initWithTarget));
    objc_add_instance_method(g_gesture_cls, "addTarget:action:",
                             reinterpret_cast<void*>(imp_Gesture_addTarget));
    objc_add_instance_method(g_gesture_cls, "removeTarget:action:",
                             reinterpret_cast<void*>(imp_Gesture_removeTarget));
    objc_add_instance_method(g_gesture_cls, "state", reinterpret_cast<void*>(imp_Gesture_state));
    objc_add_instance_method(g_gesture_cls, "setState:", reinterpret_cast<void*>(imp_Gesture_setState));
    objc_add_instance_method(g_gesture_cls, "setEnabled:", reinterpret_cast<void*>(imp_Gesture_setEnabled));
    objc_add_instance_method(g_gesture_cls, "isEnabled", reinterpret_cast<void*>(imp_Gesture_isEnabled));
    objc_add_instance_method(g_gesture_cls, "enabled", reinterpret_cast<void*>(imp_Gesture_isEnabled));
    objc_add_instance_method(g_gesture_cls, "view", reinterpret_cast<void*>(imp_Gesture_view));
    objc_add_instance_method(g_gesture_cls, "locationInView:",
                             reinterpret_cast<void*>(imp_Gesture_locationInView));
    objc_add_instance_method(g_gesture_cls, "locationX", reinterpret_cast<void*>(imp_Gesture_locationX));
    objc_add_instance_method(g_gesture_cls, "locationY", reinterpret_cast<void*>(imp_Gesture_locationY));

    // 2. UITapGestureRecognizer
    g_tap_cls = objc_register_builtin_class("UITapGestureRecognizer", g_gesture_cls);
    objc_add_instance_method(g_tap_cls, "setNumberOfTapsRequired:",
                             reinterpret_cast<void*>(imp_Tap_setNumberOfTapsRequired));
    objc_add_instance_method(g_tap_cls, "numberOfTapsRequired",
                             reinterpret_cast<void*>(imp_Tap_numberOfTapsRequired));
    objc_add_instance_method(g_tap_cls, "setNumberOfTouchesRequired:",
                             reinterpret_cast<void*>(imp_Tap_setNumberOfTouchesRequired));
    objc_add_instance_method(g_tap_cls, "numberOfTouchesRequired",
                             reinterpret_cast<void*>(imp_Tap_numberOfTouchesRequired));

    // 3. UIPanGestureRecognizer
    g_pan_cls = objc_register_builtin_class("UIPanGestureRecognizer", g_gesture_cls);
    objc_add_instance_method(g_pan_cls, "translationInView:",
                             reinterpret_cast<void*>(imp_Pan_translationInView));
    objc_add_instance_method(g_pan_cls, "setTranslation:inView:",
                             reinterpret_cast<void*>(imp_Pan_setTranslationInView));
    objc_add_instance_method(g_pan_cls, "translationX", reinterpret_cast<void*>(imp_Pan_translationX));
    objc_add_instance_method(g_pan_cls, "translationY", reinterpret_cast<void*>(imp_Pan_translationY));
    objc_add_instance_method(g_pan_cls, "velocityInView:",
                             reinterpret_cast<void*>(imp_Pan_velocityInView));

    // 4. UISwipeGestureRecognizer
    g_swipe_cls = objc_register_builtin_class("UISwipeGestureRecognizer", g_gesture_cls);
    objc_add_instance_method(g_swipe_cls, "setDirection:",
                             reinterpret_cast<void*>(imp_Swipe_setDirection));
    objc_add_instance_method(g_swipe_cls, "direction",
                             reinterpret_cast<void*>(imp_Swipe_direction));
    objc_add_instance_method(g_swipe_cls, "setNumberOfTouchesRequired:",
                             reinterpret_cast<void*>(imp_Tap_setNumberOfTouchesRequired));
    objc_add_instance_method(g_swipe_cls, "numberOfTouchesRequired",
                             reinterpret_cast<void*>(imp_Tap_numberOfTouchesRequired));

    // 5. UIView 手势附着接口
    objc_add_instance_method(g_uiview_cls, "addGestureRecognizer:",
                             reinterpret_cast<void*>(imp_UIView_addGestureRecognizer));
    objc_add_instance_method(g_uiview_cls, "removeGestureRecognizer:",
                             reinterpret_cast<void*>(imp_UIView_removeGestureRecognizer));
    objc_add_instance_method(g_uiview_cls, "gestureRecognizers",
                             reinterpret_cast<void*>(imp_UIView_gestureRecognizers));

    // 6. UIScrollView 内容尺寸、滚动偏移与 delegate 增强
    objc_add_instance_method(g_scrollview_cls, "setContentSize:",
                             reinterpret_cast<void*>(imp_UIScrollView_setContentSize));
    objc_add_instance_method(g_scrollview_cls, "contentSize",
                             reinterpret_cast<void*>(imp_UIScrollView_contentSize));
    objc_add_instance_method(g_scrollview_cls, "contentWidth",
                             reinterpret_cast<void*>(imp_UIScrollView_contentWidth));
    objc_add_instance_method(g_scrollview_cls, "contentHeight",
                             reinterpret_cast<void*>(imp_UIScrollView_contentHeight));
    objc_add_instance_method(g_scrollview_cls, "setContentOffset:",
                             reinterpret_cast<void*>(imp_UIScrollView_setContentOffset));
    objc_add_instance_method(g_scrollview_cls, "setContentOffset:animated:",
                             reinterpret_cast<void*>(imp_UIScrollView_setContentOffsetAnimated));
    objc_add_instance_method(g_scrollview_cls, "contentOffset",
                             reinterpret_cast<void*>(imp_UIScrollView_contentOffset));
    objc_add_instance_method(g_scrollview_cls, "contentOffsetX",
                             reinterpret_cast<void*>(imp_UIScrollView_contentOffsetX));
    objc_add_instance_method(g_scrollview_cls, "contentOffsetY",
                             reinterpret_cast<void*>(imp_UIScrollView_contentOffsetY));
    objc_add_instance_method(g_scrollview_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_UIScrollView_setDelegate));
    objc_add_instance_method(g_scrollview_cls, "delegate",
                             reinterpret_cast<void*>(imp_UIScrollView_delegate));
    objc_add_instance_method(g_scrollview_cls, "setScrollEnabled:",
                             reinterpret_cast<void*>(imp_UIScrollView_setScrollEnabled));
    objc_add_instance_method(g_scrollview_cls, "isScrollEnabled",
                             reinterpret_cast<void*>(imp_UIScrollView_isScrollEnabled));
}

} // namespace bir
