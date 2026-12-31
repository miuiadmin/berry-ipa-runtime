// QuartzCore 动画引擎扩展与 UIView 块动画桥接：
// CABasicAnimation / CAMediaTimingFunction / CATransaction（嵌套事务栈）与
// UIView +animateWithDuration:animations: / +animateWithDuration:animations:completion:（Apple Block ABI）。
#include "bir/objc.h"

#include <stdint.h>

#include <mutex>
#include <string>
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
    if (tf->name == "linear") {
        tf->c1x = 0.0f; tf->c1y = 0.0f; tf->c2x = 1.0f; tf->c2y = 1.0f;
    } else if (tf->name == "easeIn") {
        tf->c1x = 0.42f; tf->c1y = 0.0f; tf->c2x = 1.0f; tf->c2y = 1.0f;
    } else if (tf->name == "easeOut") {
        tf->c1x = 0.0f; tf->c1y = 0.0f; tf->c2x = 0.58f; tf->c2y = 1.0f;
    } else if (tf->name == "easeInEaseOut") {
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

} // namespace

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
}

} // namespace bir
