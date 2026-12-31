// QuartzCore 60Hz 三次贝塞尔插值动画引擎、嵌套事务栈与 UIView 几何/层级扩展：
// CABasicAnimation / CAMediaTimingFunction / CATransaction / bir::coreanimation_step(dt) 与
// UIView +animateWithDuration: / 图层动画 / frame / hidden / alpha / tag / subview 层级操作。
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {

namespace {

struct BirBasicAnimationObj {
    ObjcObject hdr{};
    std::string key_path;
    void* from_value = nullptr;
    void* to_value = nullptr;
    void* timing_function = nullptr;
    double duration = 0.25;
};

struct BirTimingFunctionObj {
    ObjcObject hdr{};
    std::string name;
    float c1x = 0.0f;
    float c1y = 0.0f;
    float c2x = 1.0f;
    float c2y = 1.0f;
};

struct TransactionFrame {
    double duration = 0.25;
    bool disable_actions = false;
    void* completion_block = nullptr;
};

enum class AnimProp {
    None = 0,
    CornerRadius,
    Opacity,
    PositionX,
    PositionY,
    BoundsWidth,
    BoundsHeight,
};

struct ActiveTween {
    BirViewObj* view = nullptr;
    std::string key;
    AnimProp prop = AnimProp::None;
    double from_val = 0.0;
    double to_val = 0.0;
    double duration = 0.25;
    double elapsed = 0.0;
    double c1x = 0.0;
    double c1y = 0.0;
    double c2x = 1.0;
    double c2y = 1.0;
};

struct ViewExtraState {
    double alpha = 1.0;
    bool hidden = false;
    int64_t tag = 0;
    BirViewObj* superview = nullptr;
    uint8_t base_bg_alpha = 0xFFu;
    uint8_t last_written_bg_alpha = 0xFFu;
    bool bg_alpha_tracked = false;
    uint8_t base_text_alpha = 0xFFu;
    uint8_t last_written_text_alpha = 0xFFu;
    bool text_alpha_tracked = false;
};

// 与 core/objc/blocks.cc 中 Apple BlockLayout 保持完全一致的内存前缀布局
struct RawVoidBlock {
    void* isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void*);
};

struct RawBoolBlock {
    void* isa;
    int32_t flags;
    int32_t reserved;
    void (*invoke)(void*, int);
};

constexpr double kDefaultTransactionDuration = 0.25;

ObjcClass* g_basic_anim_cls = nullptr;
ObjcClass* g_timing_fn_cls = nullptr;
ObjcClass* g_transaction_cls = nullptr;

std::mutex g_tx_mu;
double g_root_tx_duration = kDefaultTransactionDuration;
bool g_root_disable_actions = false;
std::vector<TransactionFrame> g_tx_stack;

std::mutex g_anim_mu;
std::vector<ActiveTween> g_active_anims;
std::unordered_map<const BirViewObj*, ViewExtraState> g_view_states;
uint64_t g_anon_anim_seq = 0;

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

void* copy_apple_block(void* blk) {
    if (!blk) return nullptr;
    auto copy_fn = reinterpret_cast<void* (*)(const void*)>(bir_resolve_blocks_symbol("_Block_copy"));
    return copy_fn ? copy_fn(blk) : blk;
}

void release_apple_block(void* blk) {
    if (!blk) return;
    auto rel_fn = reinterpret_cast<void (*)(const void*)>(bir_resolve_blocks_symbol("_Block_release"));
    if (rel_fn) rel_fn(blk);
}

void invoke_apple_block_void(void* blk) {
    if (!blk) return;
    auto* b = static_cast<RawVoidBlock*>(blk);
    if (b->invoke) {
        b->invoke(b);
    }
}

void invoke_apple_block_bool(void* blk, int finished) {
    if (!blk) return;
    auto* b = static_cast<RawBoolBlock*>(blk);
    if (b->invoke) {
        b->invoke(b, finished);
    }
}

void mark_uikit_dirty_if_key_window() {
    if (BirViewObj* win = uikit_get_key_window()) {
        uikit_set_key_window(win);
    }
}

double current_tx_duration_locked() {
    return g_tx_stack.empty() ? g_root_tx_duration : g_tx_stack.back().duration;
}

bool current_tx_disable_actions_locked() {
    return g_tx_stack.empty() ? g_root_disable_actions : g_tx_stack.back().disable_actions;
}

AnimProp parse_anim_key_path(const std::string& kp) {
    if (kp == "cornerRadius") return AnimProp::CornerRadius;
    if (kp == "opacity") return AnimProp::Opacity;
    if (kp == "position.x") return AnimProp::PositionX;
    if (kp == "position.y") return AnimProp::PositionY;
    if (kp == "bounds.size.width") return AnimProp::BoundsWidth;
    if (kp == "bounds.size.height") return AnimProp::BoundsHeight;
    return AnimProp::None;
}

bool extract_nsnumber_double(void* obj, double& out) {
    if (!obj) return false;
    if (void* imp = bir_objc_lookup_imp(obj, "doubleValue")) {
        out = reinterpret_cast<double (*)(void*, const char*)>(imp)(obj, "doubleValue");
        return true;
    }
    if (void* imp = bir_objc_lookup_imp(obj, "floatValue")) {
        out = static_cast<double>(reinterpret_cast<float (*)(void*, const char*)>(imp)(obj, "floatValue"));
        return true;
    }
    if (void* imp = bir_objc_lookup_imp(obj, "intValue")) {
        out = static_cast<double>(reinterpret_cast<int32_t (*)(void*, const char*)>(imp)(obj, "intValue"));
        return true;
    }
    return false;
}

// 求解标准 CoreAnimation / CSS 三次贝塞尔曲线 B_x(u) = t_norm -> B_y(u)
double eval_cubic_bezier(double t_norm, double c1x, double c1y, double c2x, double c2y) {
    if (t_norm <= 0.0) return 0.0;
    if (t_norm >= 1.0) return 1.0;
    if (c1x < 0.0) c1x = 0.0;
    if (c1x > 1.0) c1x = 1.0;
    if (c2x < 0.0) c2x = 0.0;
    if (c2x > 1.0) c2x = 1.0;
    if (std::fabs(c1x - c1y) < 1e-7 && std::fabs(c2x - c2y) < 1e-7) {
        return t_norm;
    }

    const double cx = 3.0 * c1x;
    const double bx = 3.0 * (c2x - c1x) - cx;
    const double ax = 1.0 - cx - bx;

    const double cy = 3.0 * c1y;
    const double by = 3.0 * (c2y - c1y) - cy;
    const double ay = 1.0 - cy - by;

    auto sample_x = [&](double u) -> double { return ((ax * u + bx) * u + cx) * u; };
    auto sample_y = [&](double u) -> double { return ((ay * u + by) * u + cy) * u; };
    auto sample_dx = [&](double u) -> double { return (3.0 * ax * u + 2.0 * bx) * u + cx; };

    double u_param = t_norm;
    for (int iter = 0; iter < 8; ++iter) {
        const double err = sample_x(u_param) - t_norm;
        if (std::fabs(err) < 1e-7) {
            return sample_y(u_param);
        }
        const double deriv = sample_dx(u_param);
        if (std::fabs(deriv) < 1e-7) break;
        u_param -= err / deriv;
        if (u_param < 0.0) u_param = 0.0;
        else if (u_param > 1.0) u_param = 1.0;
    }

    double lo = 0.0;
    double hi = 1.0;
    u_param = t_norm;
    for (int iter = 0; iter < 24; ++iter) {
        const double x_val = sample_x(u_param);
        if (std::fabs(x_val - t_norm) < 1e-7) break;
        if (x_val < t_norm) lo = u_param;
        else hi = u_param;
        u_param = 0.5 * (lo + hi);
    }
    return sample_y(u_param);
}

void sync_base_alphas_locked(const BirViewObj* v, ViewExtraState& st, bool allow_zero_bg_as_opaque) {
    const uint8_t cur_bg_a = static_cast<uint8_t>((v->bg_rgba >> 24) & 0xFFu);
    if (!st.bg_alpha_tracked || cur_bg_a != st.last_written_bg_alpha) {
        st.base_bg_alpha = (allow_zero_bg_as_opaque && !st.bg_alpha_tracked && cur_bg_a == 0u)
                               ? 0xFFu
                               : cur_bg_a;
    }
    const uint8_t cur_txt_a = static_cast<uint8_t>((v->text_rgba >> 24) & 0xFFu);
    if (!st.text_alpha_tracked || cur_txt_a != st.last_written_text_alpha) {
        st.base_text_alpha = cur_txt_a;
    }
}

void apply_view_visibility_locked(BirViewObj* v, ViewExtraState& st) {
    double eff = st.hidden ? 0.0 : st.alpha;
    if (eff < 0.0) eff = 0.0;
    if (eff > 1.0) eff = 1.0;

    int bg_a_i = static_cast<int>(static_cast<double>(st.base_bg_alpha) * eff + 0.5);
    if (bg_a_i < 0) bg_a_i = 0;
    if (bg_a_i > 255) bg_a_i = 255;
    const uint8_t bg_a = static_cast<uint8_t>(bg_a_i);
    v->bg_rgba = (v->bg_rgba & 0x00FFFFFFu) | (static_cast<uint32_t>(bg_a) << 24);
    st.last_written_bg_alpha = bg_a;
    st.bg_alpha_tracked = true;

    int txt_a_i = static_cast<int>(static_cast<double>(st.base_text_alpha) * eff + 0.5);
    if (txt_a_i < 0) txt_a_i = 0;
    if (txt_a_i > 255) txt_a_i = 255;
    const uint8_t txt_a = static_cast<uint8_t>(txt_a_i);
    v->text_rgba = (v->text_rgba & 0x00FFFFFFu) | (static_cast<uint32_t>(txt_a) << 24);
    st.last_written_text_alpha = txt_a;
    st.text_alpha_tracked = true;
}

double read_view_prop_locked(const BirViewObj* v, AnimProp prop) {
    if (!v) return 0.0;
    switch (prop) {
        case AnimProp::CornerRadius:
            return static_cast<double>(v->corner_radius);
        case AnimProp::Opacity: {
            auto it = g_view_states.find(v);
            if (it != g_view_states.end()) return it->second.alpha;
            return static_cast<double>((v->bg_rgba >> 24) & 0xFFu) / 255.0;
        }
        case AnimProp::PositionX:
            return v->frame.x;
        case AnimProp::PositionY:
            return v->frame.y;
        case AnimProp::BoundsWidth:
            return v->frame.w;
        case AnimProp::BoundsHeight:
            return v->frame.h;
        case AnimProp::None:
            return 0.0;
    }
    return 0.0;
}

void apply_view_prop_locked(BirViewObj* v, AnimProp prop, double val) {
    if (!v) return;
    switch (prop) {
        case AnimProp::CornerRadius:
            v->corner_radius = static_cast<float>(val < 0.0 ? 0.0 : val);
            break;
        case AnimProp::Opacity: {
            double clamped = val;
            if (clamped < 0.0) clamped = 0.0;
            if (clamped > 1.0) clamped = 1.0;
            ViewExtraState& st = g_view_states[v];
            sync_base_alphas_locked(v, st, true);
            st.alpha = clamped;
            apply_view_visibility_locked(v, st);
            break;
        }
        case AnimProp::PositionX:
            v->frame.x = val;
            break;
        case AnimProp::PositionY:
            v->frame.y = val;
            break;
        case AnimProp::BoundsWidth:
            v->frame.w = val < 0.0 ? 0.0 : val;
            break;
        case AnimProp::BoundsHeight:
            v->frame.h = val < 0.0 ? 0.0 : val;
            break;
        case AnimProp::None:
            break;
    }
}

void erase_child_from_vec(std::vector<BirViewObj*>& subs, const BirViewObj* child) {
    subs.erase(std::remove(subs.begin(), subs.end(), child), subs.end());
}

BirViewObj* find_parent_in_tree_locked(BirViewObj* root,
                                       const BirViewObj* target,
                                       std::unordered_set<const BirViewObj*>& visited) {
    if (!root || !target || !visited.insert(root).second) return nullptr;
    for (BirViewObj* child : root->subviews) {
        if (child == target) return root;
        if (BirViewObj* found = find_parent_in_tree_locked(child, target, visited)) {
            return found;
        }
    }
    return nullptr;
}

BirViewObj* find_view_with_tag_locked(BirViewObj* root,
                                      int64_t target_tag,
                                      std::unordered_set<const BirViewObj*>& visited) {
    if (!root || !visited.insert(root).second) return nullptr;
    auto it = g_view_states.find(root);
    const int64_t cur_tag = (it != g_view_states.end()) ? it->second.tag : 0;
    if (cur_tag == target_tag) return root;
    for (BirViewObj* child : root->subviews) {
        if (BirViewObj* found = find_view_with_tag_locked(child, target_tag, visited)) {
            return found;
        }
    }
    return nullptr;
}

// ---- CABasicAnimation ----
void* imp_BasicAnim_alloc(void* cls, const char*) {
    auto* a = new BirBasicAnimationObj();
    a->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_basic_anim_cls;
    a->hdr.refcount = 1;
    return a;
}

void* imp_BasicAnim_new(void* cls, const char*) {
    return imp_BasicAnim_alloc(cls, "alloc");
}

void* imp_BasicAnim_animation(void* cls, const char*) {
    return imp_BasicAnim_alloc(cls, "alloc");
}

void* imp_BasicAnim_withKeyPath(void* cls, const char*, void* ns_key_path) {
    auto* a = static_cast<BirBasicAnimationObj*>(imp_BasicAnim_alloc(cls, "alloc"));
    a->key_path = nsstring_to_cstr(ns_key_path);
    return a;
}

void* imp_BasicAnim_keyPath(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirBasicAnimationObj*>(self)->key_path : "");
}

void imp_BasicAnim_setKeyPath(void* self, const char*, void* ns_key_path) {
    if (self) static_cast<BirBasicAnimationObj*>(self)->key_path = nsstring_to_cstr(ns_key_path);
}

void imp_BasicAnim_setFromValue(void* self, const char*, void* val) {
    if (self) static_cast<BirBasicAnimationObj*>(self)->from_value = val;
}

void* imp_BasicAnim_fromValue(void* self, const char*) {
    return self ? static_cast<BirBasicAnimationObj*>(self)->from_value : nullptr;
}

void imp_BasicAnim_setToValue(void* self, const char*, void* val) {
    if (self) static_cast<BirBasicAnimationObj*>(self)->to_value = val;
}

void* imp_BasicAnim_toValue(void* self, const char*) {
    return self ? static_cast<BirBasicAnimationObj*>(self)->to_value : nullptr;
}

void imp_BasicAnim_setDuration(void* self, const char*, double dur) {
    if (self) static_cast<BirBasicAnimationObj*>(self)->duration = dur;
}

double imp_BasicAnim_duration(void* self, const char*) {
    return self ? static_cast<BirBasicAnimationObj*>(self)->duration : 0.0;
}

void imp_BasicAnim_setTimingFunction(void* self, const char*, void* tf) {
    if (self) static_cast<BirBasicAnimationObj*>(self)->timing_function = tf;
}

void* imp_BasicAnim_timingFunction(void* self, const char*) {
    return self ? static_cast<BirBasicAnimationObj*>(self)->timing_function : nullptr;
}

// ---- CAMediaTimingFunction ----
void* imp_TimingFn_alloc(void* cls, const char*) {
    auto* tf = new BirTimingFunctionObj();
    tf->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_timing_fn_cls;
    tf->hdr.refcount = 1;
    return tf;
}

void* imp_TimingFn_new(void* cls, const char*) {
    return imp_TimingFn_alloc(cls, "alloc");
}

void* imp_TimingFn_withName(void* cls, const char*, void* ns_name) {
    auto* tf = static_cast<BirTimingFunctionObj*>(imp_TimingFn_alloc(cls, "alloc"));
    tf->name = nsstring_to_cstr(ns_name);
    if (tf->name == "linear" || tf->name == "kCAMediaTimingFunctionLinear") {
        tf->c1x = 0.0f; tf->c1y = 0.0f; tf->c2x = 1.0f; tf->c2y = 1.0f;
    } else if (tf->name == "easeIn" || tf->name == "kCAMediaTimingFunctionEaseIn") {
        tf->c1x = 0.42f; tf->c1y = 0.0f; tf->c2x = 1.0f; tf->c2y = 1.0f;
    } else if (tf->name == "easeOut" || tf->name == "kCAMediaTimingFunctionEaseOut") {
        tf->c1x = 0.0f; tf->c1y = 0.0f; tf->c2x = 0.58f; tf->c2y = 1.0f;
    } else if (tf->name == "easeInEaseOut" || tf->name == "kCAMediaTimingFunctionEaseInEaseOut") {
        tf->c1x = 0.42f; tf->c1y = 0.0f; tf->c2x = 0.58f; tf->c2y = 1.0f;
    } else {
        // default cubic-bezier(0.25, 0.1, 0.25, 1.0)
        tf->c1x = 0.25f; tf->c1y = 0.1f; tf->c2x = 0.25f; tf->c2y = 1.0f;
    }
    return tf;
}

void* imp_TimingFn_withControlPoints(void* cls, const char*, float c1x, float c1y, float c2x, float c2y) {
    auto* tf = static_cast<BirTimingFunctionObj*>(imp_TimingFn_alloc(cls, "alloc"));
    tf->name = "custom";
    tf->c1x = c1x;
    tf->c1y = c1y;
    tf->c2x = c2x;
    tf->c2y = c2y;
    return tf;
}

void* imp_TimingFn_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirTimingFunctionObj*>(self)->name : "");
}

// ---- CATransaction ----
void imp_CATx_begin(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_tx_mu);
    TransactionFrame frame{};
    frame.duration = current_tx_duration_locked();
    frame.disable_actions = current_tx_disable_actions_locked();
    g_tx_stack.push_back(frame);
}

void imp_CATx_commit(void*, const char*) {
    void* completion = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_tx_mu);
        if (!g_tx_stack.empty()) {
            completion = g_tx_stack.back().completion_block;
            g_tx_stack.pop_back();
        }
    }
    if (completion) {
        invoke_apple_block_void(completion);
        release_apple_block(completion);
    }
}

double imp_CATx_animationDuration(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_tx_mu);
    return current_tx_duration_locked();
}

void imp_CATx_setAnimationDuration(void*, const char*, double dur) {
    std::lock_guard<std::mutex> lk(g_tx_mu);
    if (!g_tx_stack.empty()) {
        g_tx_stack.back().duration = dur;
    } else {
        g_root_tx_duration = dur;
    }
}

int imp_CATx_disableActions(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_tx_mu);
    return current_tx_disable_actions_locked() ? 1 : 0;
}

void imp_CATx_setDisableActions(void*, const char*, int flag) {
    std::lock_guard<std::mutex> lk(g_tx_mu);
    if (!g_tx_stack.empty()) {
        g_tx_stack.back().disable_actions = (flag != 0);
    } else {
        g_root_disable_actions = (flag != 0);
    }
}

void imp_CATx_setCompletionBlock(void*, const char*, void* blk) {
    void* old_blk = nullptr;
    void* copied = copy_apple_block(blk);
    {
        std::lock_guard<std::mutex> lk(g_tx_mu);
        if (!g_tx_stack.empty()) {
            old_blk = g_tx_stack.back().completion_block;
            g_tx_stack.back().completion_block = copied;
            copied = nullptr;
        }
    }
    if (old_blk) release_apple_block(old_blk);
    if (copied) release_apple_block(copied);
}

// ---- UIView 块动画（附着到已有 UIView 类）----
void imp_UIView_animateWithDuration(void*, const char*, double, void* animations_blk) {
    invoke_apple_block_void(animations_blk);
    mark_uikit_dirty_if_key_window();
}

void imp_UIView_animateWithDurationCompletion(void*, const char*, double,
                                              void* animations_blk, void* completion_blk) {
    invoke_apple_block_void(animations_blk);
    mark_uikit_dirty_if_key_window();
    if (completion_blk) {
        invoke_apple_block_bool(completion_blk, 1);
        mark_uikit_dirty_if_key_window();
    }
}

// ---- UIView / CALayer 动画方法（UIView -layer 返回 self）----
void imp_UIView_addAnimationForKey(void* self, const char*, void* anim_obj, void* ns_key) {
    if (!self || !anim_obj) return;
    auto* view = static_cast<BirViewObj*>(self);
    auto* anim = static_cast<BirBasicAnimationObj*>(anim_obj);

    const AnimProp prop = parse_anim_key_path(anim->key_path);
    if (prop == AnimProp::None) return;

    double parsed_from = 0.0;
    const bool has_from = extract_nsnumber_double(anim->from_value, parsed_from);
    double parsed_to = 0.0;
    const bool has_to = extract_nsnumber_double(anim->to_value, parsed_to);

    const bool has_explicit_key = (ns_key != nullptr);
    std::string key = has_explicit_key ? std::string(nsstring_to_cstr(ns_key)) : std::string();

    double c1x = 0.0;
    double c1y = 0.0;
    double c2x = 1.0;
    double c2y = 1.0;
    if (anim->timing_function) {
        auto* tf = static_cast<BirTimingFunctionObj*>(anim->timing_function);
        c1x = static_cast<double>(tf->c1x);
        c1y = static_cast<double>(tf->c1y);
        c2x = static_cast<double>(tf->c2x);
        c2y = static_cast<double>(tf->c2y);
    }

    const double dur = (anim->duration > 0.0) ? anim->duration : 0.0;

    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        if (!has_explicit_key) {
            key = "__bir_anon_" + std::to_string(++g_anon_anim_seq);
        }

        ActiveTween tw{};
        tw.view = view;
        tw.key = key;
        tw.prop = prop;
        tw.from_val = has_from ? parsed_from : read_view_prop_locked(view, prop);
        tw.to_val = has_to ? parsed_to : read_view_prop_locked(view, prop);
        tw.duration = dur;
        tw.elapsed = 0.0;
        tw.c1x = c1x;
        tw.c1y = c1y;
        tw.c2x = c2x;
        tw.c2y = c2y;

        if (has_explicit_key) {
            for (auto& existing : g_active_anims) {
                if (existing.view == view && existing.key == key) {
                    existing = tw;
                    return;
                }
            }
        }
        g_active_anims.push_back(tw);
    }
}

void imp_UIView_removeAnimationForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key) return;
    auto* view = static_cast<BirViewObj*>(self);
    const std::string key = nsstring_to_cstr(ns_key);
    std::lock_guard<std::mutex> lk(g_anim_mu);
    g_active_anims.erase(
        std::remove_if(g_active_anims.begin(), g_active_anims.end(),
                       [&](const ActiveTween& tw) { return tw.view == view && tw.key == key; }),
        g_active_anims.end());
}

void imp_UIView_removeAllAnimations(void* self, const char*) {
    if (!self) return;
    auto* view = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_anim_mu);
    g_active_anims.erase(
        std::remove_if(g_active_anims.begin(), g_active_anims.end(),
                       [&](const ActiveTween& tw) { return tw.view == view; }),
        g_active_anims.end());
}

// ---- UIView 几何、可见性、Tag 与层级方法 ----
void imp_UIView_setFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return;
    static_cast<BirViewObj*>(self)->frame = {x, y, w, h};
    mark_uikit_dirty_if_key_window();
}

double imp_UIView_cornerRadius(void* self, const char*) {
    return self ? static_cast<double>(static_cast<BirViewObj*>(self)->corner_radius) : 0.0;
}

void imp_UIView_setHidden(void* self, const char*, int hidden) {
    if (!self) return;
    auto* view = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        ViewExtraState& st = g_view_states[view];
        sync_base_alphas_locked(view, st, false);
        st.hidden = (hidden != 0);
        apply_view_visibility_locked(view, st);
    }
    mark_uikit_dirty_if_key_window();
}

int imp_UIView_isHidden(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_anim_mu);
    auto it = g_view_states.find(static_cast<BirViewObj*>(self));
    return (it != g_view_states.end() && it->second.hidden) ? 1 : 0;
}

void imp_UIView_setAlpha(void* self, const char*, double alpha) {
    if (!self) return;
    auto* view = static_cast<BirViewObj*>(self);
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        ViewExtraState& st = g_view_states[view];
        sync_base_alphas_locked(view, st, false);
        st.alpha = alpha;
        apply_view_visibility_locked(view, st);
    }
    mark_uikit_dirty_if_key_window();
}

double imp_UIView_alpha(void* self, const char*) {
    if (!self) return 1.0;
    std::lock_guard<std::mutex> lk(g_anim_mu);
    auto it = g_view_states.find(static_cast<BirViewObj*>(self));
    return (it != g_view_states.end()) ? it->second.alpha : 1.0;
}

void imp_UIView_setTag(void* self, const char*, int64_t tag) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_anim_mu);
    g_view_states[static_cast<BirViewObj*>(self)].tag = tag;
}

int64_t imp_UIView_tag(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_anim_mu);
    auto it = g_view_states.find(static_cast<BirViewObj*>(self));
    return (it != g_view_states.end()) ? it->second.tag : 0;
}

void* imp_UIView_viewWithTag(void* self, const char*, int64_t tag) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_anim_mu);
    std::unordered_set<const BirViewObj*> visited;
    return find_view_with_tag_locked(static_cast<BirViewObj*>(self), tag, visited);
}

void imp_UIView_addSubview_tracked(void* self, const char*, void* sub) {
    if (!self || !sub || self == sub) return;
    auto* parent = static_cast<BirViewObj*>(self);
    auto* child = static_cast<BirViewObj*>(sub);
    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        ViewExtraState& child_st = g_view_states[child];
        if (child_st.superview != nullptr) {
            erase_child_from_vec(child_st.superview->subviews, child);
        }
        erase_child_from_vec(parent->subviews, child);
        parent->subviews.push_back(child);
        child_st.superview = parent;
    }
    mark_uikit_dirty_if_key_window();
}

void* imp_UIView_superview(void* self, const char*) {
    if (!self) return nullptr;
    auto* child = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_anim_mu);
    auto it = g_view_states.find(child);
    if (it != g_view_states.end() && it->second.superview != nullptr) {
        return it->second.superview;
    }
    if (BirViewObj* win = uikit_get_key_window()) {
        std::unordered_set<const BirViewObj*> visited;
        return find_parent_in_tree_locked(win, child, visited);
    }
    return nullptr;
}

void imp_UIView_removeFromSuperview(void* self, const char*) {
    if (!self) return;
    auto* child = static_cast<BirViewObj*>(self);
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        auto it = g_view_states.find(child);
        if (it != g_view_states.end() && it->second.superview != nullptr) {
            BirViewObj* parent = it->second.superview;
            const size_t before = parent->subviews.size();
            erase_child_from_vec(parent->subviews, child);
            removed = (parent->subviews.size() != before);
            it->second.superview = nullptr;
        }
        if (!removed) {
            if (BirViewObj* win = uikit_get_key_window()) {
                std::unordered_set<const BirViewObj*> visited;
                if (BirViewObj* parent = find_parent_in_tree_locked(win, child, visited)) {
                    const size_t before = parent->subviews.size();
                    erase_child_from_vec(parent->subviews, child);
                    removed = (parent->subviews.size() != before);
                }
            }
        }
    }
    if (removed) {
        mark_uikit_dirty_if_key_window();
    }
}

} // namespace

size_t coreanimation_step(double dt_sec) {
    const double dt = (dt_sec > 0.0) ? dt_sec : 0.0;
    size_t updated = 0;
    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        if (g_active_anims.empty()) return 0;

        std::vector<ActiveTween> remaining;
        remaining.reserve(g_active_anims.size());

        for (auto& tw : g_active_anims) {
            if (!tw.view) continue;
            ++updated;
            tw.elapsed += dt;

            const bool finished = (tw.duration <= 0.0) || (tw.elapsed >= tw.duration - 1e-9);
            double val = tw.to_val;
            if (!finished) {
                double t_norm = tw.elapsed / tw.duration;
                if (t_norm < 0.0) t_norm = 0.0;
                if (t_norm > 1.0) t_norm = 1.0;
                const double eased = eval_cubic_bezier(t_norm, tw.c1x, tw.c1y, tw.c2x, tw.c2y);
                val = tw.from_val + (tw.to_val - tw.from_val) * eased;
            }
            apply_view_prop_locked(tw.view, tw.prop, val);
            if (!finished) {
                remaining.push_back(tw);
            }
        }
        g_active_anims.swap(remaining);
    }
    if (updated > 0) {
        mark_uikit_dirty_if_key_window();
    }
    return updated;
}

void register_quartzcore_anim_classes() {
    {
        std::vector<void*> pending_release;
        {
            std::lock_guard<std::mutex> lk(g_tx_mu);
            for (const auto& fr : g_tx_stack) {
                if (fr.completion_block) pending_release.push_back(fr.completion_block);
            }
            g_tx_stack.clear();
            g_root_tx_duration = kDefaultTransactionDuration;
            g_root_disable_actions = false;
        }
        for (void* blk : pending_release) {
            release_apple_block(blk);
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_anim_mu);
        g_active_anims.clear();
        g_view_states.clear();
        g_anon_anim_seq = 0;
    }

    ObjcClass* nsObj = objc_register_builtin_class("NSObject", nullptr);

    g_basic_anim_cls = objc_register_builtin_class("CABasicAnimation", nsObj);
    objc_add_class_method(g_basic_anim_cls, "alloc", reinterpret_cast<void*>(imp_BasicAnim_alloc));
    objc_add_class_method(g_basic_anim_cls, "new", reinterpret_cast<void*>(imp_BasicAnim_new));
    objc_add_class_method(g_basic_anim_cls, "animation", reinterpret_cast<void*>(imp_BasicAnim_animation));
    objc_add_class_method(g_basic_anim_cls, "animationWithKeyPath:",
                          reinterpret_cast<void*>(imp_BasicAnim_withKeyPath));
    objc_add_instance_method(g_basic_anim_cls, "keyPath", reinterpret_cast<void*>(imp_BasicAnim_keyPath));
    objc_add_instance_method(g_basic_anim_cls, "setKeyPath:", reinterpret_cast<void*>(imp_BasicAnim_setKeyPath));
    objc_add_instance_method(g_basic_anim_cls, "setFromValue:",
                             reinterpret_cast<void*>(imp_BasicAnim_setFromValue));
    objc_add_instance_method(g_basic_anim_cls, "fromValue", reinterpret_cast<void*>(imp_BasicAnim_fromValue));
    objc_add_instance_method(g_basic_anim_cls, "setToValue:", reinterpret_cast<void*>(imp_BasicAnim_setToValue));
    objc_add_instance_method(g_basic_anim_cls, "toValue", reinterpret_cast<void*>(imp_BasicAnim_toValue));
    objc_add_instance_method(g_basic_anim_cls, "setDuration:", reinterpret_cast<void*>(imp_BasicAnim_setDuration));
    objc_add_instance_method(g_basic_anim_cls, "duration", reinterpret_cast<void*>(imp_BasicAnim_duration));
    objc_add_instance_method(g_basic_anim_cls, "setTimingFunction:",
                             reinterpret_cast<void*>(imp_BasicAnim_setTimingFunction));
    objc_add_instance_method(g_basic_anim_cls, "timingFunction",
                             reinterpret_cast<void*>(imp_BasicAnim_timingFunction));

    g_timing_fn_cls = objc_register_builtin_class("CAMediaTimingFunction", nsObj);
    objc_add_class_method(g_timing_fn_cls, "alloc", reinterpret_cast<void*>(imp_TimingFn_alloc));
    objc_add_class_method(g_timing_fn_cls, "new", reinterpret_cast<void*>(imp_TimingFn_new));
    objc_add_class_method(g_timing_fn_cls, "functionWithName:",
                          reinterpret_cast<void*>(imp_TimingFn_withName));
    objc_add_class_method(g_timing_fn_cls, "functionWithControlPoints::::",
                          reinterpret_cast<void*>(imp_TimingFn_withControlPoints));
    objc_add_instance_method(g_timing_fn_cls, "name", reinterpret_cast<void*>(imp_TimingFn_name));

    g_transaction_cls = objc_register_builtin_class("CATransaction", nsObj);
    objc_add_class_method(g_transaction_cls, "begin", reinterpret_cast<void*>(imp_CATx_begin));
    objc_add_class_method(g_transaction_cls, "commit", reinterpret_cast<void*>(imp_CATx_commit));
    objc_add_class_method(g_transaction_cls, "animationDuration",
                          reinterpret_cast<void*>(imp_CATx_animationDuration));
    objc_add_class_method(g_transaction_cls, "setAnimationDuration:",
                          reinterpret_cast<void*>(imp_CATx_setAnimationDuration));
    objc_add_class_method(g_transaction_cls, "disableActions",
                          reinterpret_cast<void*>(imp_CATx_disableActions));
    objc_add_class_method(g_transaction_cls, "setDisableActions:",
                          reinterpret_cast<void*>(imp_CATx_setDisableActions));
    objc_add_class_method(g_transaction_cls, "setCompletionBlock:",
                          reinterpret_cast<void*>(imp_CATx_setCompletionBlock));

    ObjcClass* view_cls = get_cls("UIView");
    if (!view_cls) {
        ObjcClass* resp = objc_register_builtin_class("UIResponder", nsObj);
        view_cls = objc_register_builtin_class("UIView", resp);
    }
    objc_add_class_method(view_cls, "animateWithDuration:animations:",
                          reinterpret_cast<void*>(imp_UIView_animateWithDuration));
    objc_add_class_method(view_cls, "animateWithDuration:animations:completion:",
                          reinterpret_cast<void*>(imp_UIView_animateWithDurationCompletion));

    objc_add_instance_method(view_cls, "addAnimation:forKey:",
                             reinterpret_cast<void*>(imp_UIView_addAnimationForKey));
    objc_add_instance_method(view_cls, "removeAnimationForKey:",
                             reinterpret_cast<void*>(imp_UIView_removeAnimationForKey));
    objc_add_instance_method(view_cls, "removeAllAnimations",
                             reinterpret_cast<void*>(imp_UIView_removeAllAnimations));

    objc_add_instance_method(view_cls, "setFrame:", reinterpret_cast<void*>(imp_UIView_setFrame));
    objc_add_instance_method(view_cls, "cornerRadius", reinterpret_cast<void*>(imp_UIView_cornerRadius));
    objc_add_instance_method(view_cls, "setHidden:", reinterpret_cast<void*>(imp_UIView_setHidden));
    objc_add_instance_method(view_cls, "isHidden", reinterpret_cast<void*>(imp_UIView_isHidden));
    objc_add_instance_method(view_cls, "setAlpha:", reinterpret_cast<void*>(imp_UIView_setAlpha));
    objc_add_instance_method(view_cls, "alpha", reinterpret_cast<void*>(imp_UIView_alpha));
    objc_add_instance_method(view_cls, "setTag:", reinterpret_cast<void*>(imp_UIView_setTag));
    objc_add_instance_method(view_cls, "tag", reinterpret_cast<void*>(imp_UIView_tag));
    objc_add_instance_method(view_cls, "viewWithTag:", reinterpret_cast<void*>(imp_UIView_viewWithTag));
    objc_add_instance_method(view_cls, "addSubview:",
                             reinterpret_cast<void*>(imp_UIView_addSubview_tracked));
    objc_add_instance_method(view_cls, "superview", reinterpret_cast<void*>(imp_UIView_superview));
    objc_add_instance_method(view_cls, "removeFromSuperview",
                             reinterpret_cast<void*>(imp_UIView_removeFromSuperview));
}

} // namespace bir
